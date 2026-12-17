#include "map/mapset.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <inttypes.h>

#include "map/coordkey.h"
#include "utils/geo.h"
#include "utils/mem.h"       /* sk_munmap：.nm 大 rev.bin 的 mmap 释放 */
#include "utils/plat.h"
#include "utils/sqlite_mem.h"
#include <sqlite3.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 后台任务类型：PBF 解码 / .nm 显示层（nodes+edges+names+tiles）解压。
 * 两者共用 dmap_worker 的单任务槽，避免同一省被两条路径同时写。 */
enum {
    DMAP_JOB_NONE = 0,
    DMAP_JOB_PBF  = 1,
    DMAP_JOB_NM   = 2
};

/* 显示层分 tile 的前向声明（定义在 src_close 之后） */
static int  disp_open(MapSrc *s);
static void src_free_disp(MapSrc *s);
static int  src_load_disp_tiles(MapSrc *s, const int32_t eb[4]);
static uint32_t tile_cnt_of(const NMBinFile *t, int tx, int ty);
static int  src_open_files(MapSrc *s);

/* 释放一个按需解压的 NmFile（malloc 或 mmap 二态） */
static void nmfile_release(NmFile *nf)
{
    if (!nf) return;
    if (nf->mapped && nf->mmap_base) sk_munmap(nf->mmap_base, nf->mapped_len);
    else free(nf->data);
    memset(nf, 0, sizeof(*nf));
}

/* ------------------------------------------------------------------ */
/* 单省加载                                                              */
/* ------------------------------------------------------------------ */

static int manifest_bbox(const char *dir, int32_t out[4])
{
    char p[4096];
    if (sk_path_join(p, sizeof(p), dir, "manifest.txt") != 0) return -1;
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    char line[512];
    int got = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "bbox_e7", 7) == 0) {
            int v[4];
            if (sscanf(line, "bbox_e7 %d %d %d %d", &v[0], &v[1], &v[2], &v[3]) == 4) {
                memcpy(out, v, sizeof(v));
                got = 1;
            }
            break;
        }
    }
    fclose(f);
    return got ? 0 : -1;
}

static void src_close(MapSrc *s)
{
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    if (s->osm_ids.data) nmbin_close(&s->osm_ids);
    if (s->has_restr) nmbin_close(&s->restrictions);
    /* ★ 2026-11-16 修泄漏：PBF 解码出来的显示层是 hand-malloc 缓冲（mapped=0），
     * nmbin_close 只管 mmap、下面的 memset 也不 free ⇒ 退出时整省显示层漏掉。
     * 顺序要紧：先 pbfmap_free（frees + 零化 s->dmap），再 memset 把
     * s->lines/areas/polyrefs 里那几个**同指针的副本**一并清 0，避免悬垂。 */
    if (s->dmap_from_pbf) pbfmap_free(&s->dmap);
    if (s->has_contours) {
        nmbin_close(&s->contours);
        nmbin_close(&s->contour_polyrefs);
        nmbin_close(&s->contour_pts);
    }
    if (s->has_tiles) {
        nmbin_close(&s->tiles);
        nmbin_close(&s->edgelist);
    }
    if (s->has_tiles_probe) nmbin_close(&s->tiles_probe);
    name_pool_close(&s->np);
    nmbin_close(&s->lanes);
    name_pool_close(&s->lnp);
    src_free_disp(s);     /* 回收 tile 拼接缓冲（普通省空操作） */
    free(s->area_bbox);
    free(s->line_bbox);
    free(s->contour_bbox);
    free(s->disp_idx_text); s->disp_idx_text = NULL; s->disp_idx_len = 0;
    /* 2a-2：.nm 模式——routing/contour 内存块所有权已转移给 NMBinFile，
     * nmbin_close 会 free。这里只需 nm_close 释放 mmap 句柄 + disp_toc 数组。 */
    if (s->nm) { nm_close(s->nm); free(s->nm); s->nm = NULL; }
    /* 2e：rev.bin 若没被路由消费（没建 Router），这里释放 mmap/malloc */
    nmfile_release(&s->nm_rev_file);
    memset(s, 0, sizeof(*s));
}

/* ------------------------------------------------------------------ */
/* 显示层分 tile：运行时按视口只加载相交 tile，拼接进 areas/lines/polyrefs */
/* ------------------------------------------------------------------ */

/* .nm 的 disp.idx 解压一次常驻：src_load_disp_tiles 每帧都要按视口算 tile
 * 集合签名，原来每帧都 fopen+zstd 解压同一段文本，低配机器拖动时纯浪费。 */
static char *disp_idx_text(MapSrc *s)
{
    if (s->disp_idx_text) return s->disp_idx_text;
    if (!s->nm) return NULL;
    uint8_t *buf = NULL; uint32_t sz = 0;
    if (nm_disp_decompress(s->nm, "disp.idx", &buf, &sz) != 0) return NULL;
    char *txt = (char *)realloc(buf, (size_t)sz + 1);
    if (!txt) { free(buf); return NULL; }
    txt[sz] = '\0';
    s->disp_idx_text = txt;
    s->disp_idx_len = sz;
    return txt;
}

/* 解析 disp.idx 的网格参数。成功（该省有 disp.idx 且格式合法）返回 0，
 * 并把 tile_e7/lat0/lon0/ncols/nrows 存进 s、置 has_disp_tiles=1；
 * 失败（无 disp.idx 或解析错误）返回 -1，调用方回退到整省 nmbin。
 *
 * .nm 模式（s->nm != NULL）：disp.idx 从 disp 段解压，不走文件路径。 */
static int disp_open(MapSrc *s)
{
    /* 2b：.nm 模式——disp.idx 解压后常驻，后续每帧复用 */
    char *idx_text = NULL; size_t idx_sz = 0;
    if (s->nm) {
        idx_text = disp_idx_text(s);
        if (!idx_text) return -1;
        idx_sz = s->disp_idx_len;
    }

    int got = 0;
    int64_t tile_e7 = 0, lat0 = 0, lon0 = 0;
    long ncols = 0, nrows = 0;

    if (s->nm) {
        /* 按行解析内存文本 */
        char *p = idx_text;
        char *end = idx_text + idx_sz;
        /* 逐行（\n 分隔） */
        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t linelen = nl ? (size_t)(nl - p) : (size_t)(end - p);
            /* 行内截断到 256 */
            char line[256];
            if (linelen >= sizeof(line)) linelen = sizeof(line) - 1;
            memcpy(line, p, linelen);
            line[linelen] = '\0';
            if (sscanf(line, "tile_e7 %" PRId64, &tile_e7) == 1) { p += linelen + 1; continue; }
            if (sscanf(line, "lat0 %" PRId64, &lat0) == 1) { p += linelen + 1; continue; }
            if (sscanf(line, "lon0 %" PRId64, &lon0) == 1) { p += linelen + 1; continue; }
            if (sscanf(line, "ncols %ld", &ncols) == 1) { p += linelen + 1; continue; }
            if (sscanf(line, "nrows %ld", &nrows) == 1) { p += linelen + 1; continue; }
            if (strncmp(line, "ntiles", 6) == 0) { got = 1; break; }
            p += linelen + 1;
        }
        /* 不 free：disp_idx_text 已常驻在 s 上，供 src_load_disp_tiles 复用 */
    } else {
        /* 目录模式：读 <dir>/disp.idx 文件 */
        char p[4096];
        snprintf(p, sizeof(p), "%s/disp.idx", s->dir);
        FILE *f = fopen(p, "rb");
        if (!f) return -1;
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "tile_e7 %" PRId64, &tile_e7) == 1) continue;
            if (sscanf(line, "lat0 %" PRId64, &lat0) == 1) continue;
            if (sscanf(line, "lon0 %" PRId64, &lon0) == 1) continue;
            if (sscanf(line, "ncols %ld", &ncols) == 1) continue;
            if (sscanf(line, "nrows %ld", &nrows) == 1) continue;
            if (strncmp(line, "ntiles", 6) == 0) { got = 1; break; }
        }
        fclose(f);
    }
    if (!got || ncols <= 0 || nrows <= 0 || tile_e7 <= 0) return -1;
    s->has_disp_tiles = 1;
    s->disp_tile_e7 = tile_e7;
    s->disp_lat0    = lat0;
    s->disp_lon0    = lon0;
    s->disp_ncols   = (int)ncols;
    s->disp_nrows   = (int)nrows;
    return 0;
}

/* 释放拼接缓冲（手 malloc 的 dareas/dlines/dpoly，nmbin_close 不会 free）。
 * 对无 tile 的省是空操作（dareas==NULL 且 has_disp_tiles==0），不动 has_features。
 * 整省三件套的 nmbin 读取路径已断根，无需再顾虑"误清 nmbin 管理的整省显示层"。 */
static void src_clear_disp(MapSrc *s)
{
    free(s->dareas); s->dareas = NULL; s->dea = 0;
    free(s->dlines); s->dlines = NULL; s->del = 0;
    free(s->dpoly);  s->dpoly  = NULL; s->depo = 0;
    if (s->has_disp_tiles) {
        s->areas.data = NULL; s->areas.mapped = 0;
        s->lines.data = NULL; s->lines.mapped = 0;
        s->polyrefs.data = NULL; s->polyrefs.mapped = 0;
        s->has_features = 0;
        s->disp_sig = 0;
    }
}

/* P3 tile 缓存默认上限：北京整省显示层约 20MB，32MB 足够装下并给
 * 相邻省留余量。低内存机器可用 SKEDADDLE_DTILE_CACHE_MB 调小。 */
#define SK_DTILE_CACHE_DEFAULT (32u * 1024u * 1024u)
#define SK_DTILE_MAX_ENTRIES   4096

static size_t dtile_cache_cap_bytes(void)
{
    static size_t cap = 0;
    if (cap) return cap;
    cap = SK_DTILE_CACHE_DEFAULT;
    const char *e = getenv("SKEDADDLE_DTILE_CACHE_MB");
    if (e && *e) {
        long mb = strtol(e, NULL, 10);
        if (mb > 0) cap = (size_t)mb * 1024u * 1024u;
        else if (mb == 0) cap = 0;
    }
    return cap;
}

static void dtile_free(MapDispTile *t)
{
    if (!t) return;
    free(t->areas); t->areas = NULL;
    free(t->lines); t->lines = NULL;
    free(t->poly);  t->poly  = NULL;
    t->na = t->nl = t->np = 0;
    t->bytes = 0;
}

static void src_free_disp_cache(MapSrc *s)
{
    if (!s) return;
    for (int i = 0; i < s->n_dtiles; i++) dtile_free(&s->dtiles[i]);
    free(s->dtiles); s->dtiles = NULL;
    s->n_dtiles = s->cap_dtiles = 0;
    s->dtiles_bytes = 0;
    s->dtiles_cap = 0;
}

/* 释放拼接缓冲 + tile 缓存（卸载/关闭路径）。重建拼接缓冲时只能调
 * src_clear_disp()，否则每次视口变化都把刚缓存的 tile 丢掉，P3 白做。 */
static void src_free_disp(MapSrc *s)
{
    src_clear_disp(s);
    src_free_disp_cache(s);
}

static MapDispTile *dtile_find(MapSrc *s, int c, int r)
{
    for (int i = 0; i < s->n_dtiles; i++) {
        if (s->dtiles[i].c == c && s->dtiles[i].r == r) {
            s->dtiles[i].used = ++s->dtile_clock;
            return &s->dtiles[i];
        }
    }
    return NULL;
}

/* 把刚解压的 tile 记录区复制进缓存。返回 NULL = 不缓存（超上限/OOM），
 * 调用方仍可用临时 NMBinFile 完成本次拼接。 */
static MapDispTile *dtile_store(MapSrc *s, int c, int r,
                                const NMBinFile *A, const NMBinFile *L,
                                const NMBinFile *P)
{
    size_t ba = (size_t)A->hdr.rec_count * SK_AREA_BYTES;
    size_t bl = (size_t)L->hdr.rec_count * SK_LINE_BYTES;
    size_t bp = (size_t)P->hdr.rec_count * 4;
    size_t bytes = ba + bl + bp;
    if (!s->dtiles_cap) s->dtiles_cap = dtile_cache_cap_bytes();
    if (s->dtiles_cap == 0 || bytes > s->dtiles_cap) return NULL;

    /* 先保证 entry 数组有位置，再按 LRU 腾字节。 */
    if (s->n_dtiles == s->cap_dtiles) {
        int ncap = s->cap_dtiles ? s->cap_dtiles * 2 : 64;
        MapDispTile *t = realloc(s->dtiles, (size_t)ncap * sizeof(*t));
        if (!t) return NULL;
        s->dtiles = t;
        s->cap_dtiles = ncap;
    }
    while (s->n_dtiles > 0 &&
           (s->dtiles_bytes + bytes > s->dtiles_cap ||
            s->n_dtiles >= SK_DTILE_MAX_ENTRIES)) {
        int victim = 0;
        for (int i = 1; i < s->n_dtiles; i++)
            if (s->dtiles[i].used < s->dtiles[victim].used) victim = i;
        s->dtiles_bytes -= s->dtiles[victim].bytes;
        dtile_free(&s->dtiles[victim]);
        s->dtiles[victim] = s->dtiles[--s->n_dtiles];
    }

    MapDispTile *t = &s->dtiles[s->n_dtiles];
    memset(t, 0, sizeof(*t));
    t->c = c; t->r = r; t->na = A->hdr.rec_count; t->nl = L->hdr.rec_count;
    t->np = P->hdr.rec_count;
    if (ba) {
        t->areas = malloc(ba);
        if (!t->areas) { dtile_free(t); return NULL; }
        memcpy(t->areas, A->data, ba);
    }
    if (bl) {
        t->lines = malloc(bl);
        if (!t->lines) { dtile_free(t); return NULL; }
        memcpy(t->lines, L->data, bl);
    }
    if (bp) {
        t->poly = malloc(bp);
        if (!t->poly) { dtile_free(t); return NULL; }
        memcpy(t->poly, P->data, bp);
    }
    t->bytes = bytes;
    t->used = ++s->dtile_clock;
    s->dtiles_bytes += bytes;
    s->n_dtiles++;
    return t;
}

/* 按视口 eb（含边距的 [lat0,lon0,lat1,lon1]）加载相交的显示层 tile，
 * 拼接进 s->areas/lines/polyrefs（mapped=0 的手 malloc 缓冲），
 * 使 paint_areas/paint_lines 零改动（它们直接读这三个缓冲）。
 *
 * 每个 tile 的 polyrefs 是独立段，ref_off 以本 tile 的 polyrefs 为基；
 * 拼接时把 ref_off 重基到整段 dpoly 的 u32 偏移。disp_sig 命中则跳过重建
 * （视口在已加载 tile 集合内不重做，避免每帧 churn）。返回 0 成功 / -1 失败。 */
static int src_load_disp_tiles(MapSrc *s, const int32_t eb[4])
{
    if (!s->has_disp_tiles) return -1;

    int64_t te7 = s->disp_tile_e7, la0 = s->disp_lat0, lo0 = s->disp_lon0;
    int ncols = s->disp_ncols, nrows = s->disp_nrows;

    /* 第一遍：读 disp.idx，收集与 eb 相交的 tile (c,r)，并算集合签名 */
    int cap = 16, nneed = 0;
    int32_t *need = malloc((size_t)cap * 2 * sizeof(int32_t));
    if (!need) return -1;
    uint64_t sig = 0;

    /* 2b：.nm 模式——disp.idx 已由 disp_open 解压并常驻，直接复用；
     * 目录模式——仍逐帧读文件（无 zstd，开销可忽略）。 */
    char *idx_text = NULL; size_t idx_sz = 0;
    FILE *f = NULL;
    if (s->nm) {
        idx_text = disp_idx_text(s);
        if (!idx_text) { free(need); src_clear_disp(s); return -1; }
        idx_sz = s->disp_idx_len;
    } else {
        char idxp[4096];
        snprintf(idxp, sizeof(idxp), "%s/disp.idx", s->dir);
        f = fopen(idxp, "rb");
        if (!f) { free(need); src_clear_disp(s); return -1; }
    }
    char line[256];
    int in_list = 0;
    /* 行迭代器：.nm 用内存文本，目录用 fgets */
    char *p = idx_text;
    char *end = idx_text ? idx_text + idx_sz : NULL;
    for (;;) {
        /* 取下一行 */
        if (s->nm) {
            if (p >= end) break;
            char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t linelen = nl ? (size_t)(nl - p) : (size_t)(end - p);
            if (linelen >= sizeof(line)) linelen = sizeof(line) - 1;
            memcpy(line, p, linelen);
            line[linelen] = '\0';
            size_t advance = linelen + 1;
            /* 复用下面 fgets 的解析逻辑——但这里不能 continue，要显式走解析 */
            if (strncmp(line, "ntiles", 6) == 0) { in_list = 1; p += advance; continue; }
            if (!in_list) { p += advance; continue; }
            long c, r;
            if (sscanf(line, "%ld %ld", &c, &r) != 2) { p += advance; continue; }
            if (c < 0 || r < 0 || c >= ncols || r >= nrows) { p += advance; continue; }
            int32_t tla0 = (int32_t)(la0 + (int64_t)c * te7);
            int32_t tla1 = (int32_t)(la0 + ((int64_t)c + 1) * te7);
            int32_t tlo0 = (int32_t)(lo0 + (int64_t)r * te7);
            int32_t tlo1 = (int32_t)(lo0 + ((int64_t)r + 1) * te7);
            if (tla1 < eb[0] || tlo1 < eb[1] || tla0 > eb[2] || tlo0 > eb[3]) { p += advance; continue; }
            if (nneed >= cap) {
                cap *= 2;
                int32_t *t = realloc(need, (size_t)cap * 2 * sizeof(int32_t));
                if (!t) { if (!s->nm) free(idx_text); free(need); src_clear_disp(s); return -1; }
                need = t;
            }
            need[2 * nneed] = (int32_t)c; need[2 * nneed + 1] = (int32_t)r; nneed++;
            sig ^= (((uint64_t)(unsigned)(c * 0x9E3779B1u)) << 1) ^
                   ((uint64_t)(unsigned)(r * 0x85EBCA77u));
            p += advance;
        } else {
            /* 目录模式 fgets */
            if (!fgets(line, sizeof(line), f)) break;
            if (strncmp(line, "ntiles", 6) == 0) { in_list = 1; continue; }
            if (!in_list) continue;
            long c, r;
            if (sscanf(line, "%ld %ld", &c, &r) != 2) continue;
            if (c < 0 || r < 0 || c >= ncols || r >= nrows) continue;
            int32_t tla0 = (int32_t)(la0 + (int64_t)c * te7);
            int32_t tla1 = (int32_t)(la0 + ((int64_t)c + 1) * te7);
            int32_t tlo0 = (int32_t)(lo0 + (int64_t)r * te7);
            int32_t tlo1 = (int32_t)(lo0 + ((int64_t)r + 1) * te7);
            if (tla1 < eb[0] || tlo1 < eb[1] || tla0 > eb[2] || tlo0 > eb[3]) continue;
            if (nneed >= cap) {
                cap *= 2;
                int32_t *t = realloc(need, (size_t)cap * 2 * sizeof(int32_t));
                if (!t) { fclose(f); free(need); src_clear_disp(s); return -1; }
                need = t;
            }
            need[2 * nneed] = (int32_t)c; need[2 * nneed + 1] = (int32_t)r; nneed++;
            sig ^= (((uint64_t)(unsigned)(c * 0x9E3779B1u)) << 1) ^
                   ((uint64_t)(unsigned)(r * 0x85EBCA77u));
        }
    }
    if (!s->nm) fclose(f);   /* .nm 的 idx_text 是常驻缓存，不能 free */
    sig = (sig << 32) | (uint64_t)(unsigned)nneed;

    if (nneed == 0) {
        /* 视口在省内但该处无要素：清空缓冲，保持 has_features=0 自然跳过 */
        if (s->disp_sig != (int64_t)sig) { src_clear_disp(s); s->disp_sig = (int64_t)sig; }
        free(need);
        return 0;
    }
    if (s->disp_sig == (int64_t)sig && s->dareas) {
        free(need);          /* 同一 tile 集合，缓冲仍有效，跳过重建 */
        return 0;
    }

    /* 逐 tile 打开→复制→关闭（同时最多 3 个文件 mmap，绕开 Windows 的映射句柄上限；
     * 之前一次性打开全部 tile 会在 ~168 个后耗尽句柄）。拼接缓冲随增长动态 realloc。 */
    uint8_t *da = NULL, *dl = NULL, *dp = NULL;
    size_t cap_a = 0, cap_l = 0, cap_p = 0;
    uint64_t na = 0, nl = 0, np = 0;   /* 拼接后的记录条数（最终 rec_count） */
    int fail = 0;

    for (int k = 0; k < nneed; k++) {
        int32_t c = need[2 * k], r = need[2 * k + 1];
        char pa[4096], pl[4096], pp[4096];
        /* 2b：.nm 模式 tile 文件名（无目录前缀）；目录模式走文件路径 */
        char ta[64], tl[64], tp[64];
        snprintf(ta, sizeof(ta), "t_%ld_%ld.areas", (long)c, (long)r);
        snprintf(tl, sizeof(tl), "t_%ld_%ld.lines", (long)c, (long)r);
        snprintf(tp, sizeof(tp), "t_%ld_%ld.polyrefs", (long)c, (long)r);
        if (!s->nm) {
            snprintf(pa, sizeof(pa), "%s/%s", s->dir, ta);
            snprintf(pl, sizeof(pl), "%s/%s", s->dir, tl);
            snprintf(pp, sizeof(pp), "%s/%s", s->dir, tp);
        }
        /* P3：先查 tile 缓存。命中直接 memcpy 记录区；未命中才解压，
         * 解压后尝试缓存（小 tile 全部可装下，32MB 上限按 LRU 淘汰）。 */
        NMBinFile A, L, P;
        memset(&A, 0, sizeof(A)); memset(&L, 0, sizeof(L)); memset(&P, 0, sizeof(P));
        const uint8_t *sa = NULL, *sl = NULL, *sp = NULL;
        uint64_t ka = 0, kl = 0, kp = 0;
        int tmp_loaded = 0;
        MapDispTile *ct = dtile_find(s, c, r);
        if (ct) {
            sa = ct->areas; sl = ct->lines; sp = ct->poly;
            ka = ct->na; kl = ct->nl; kp = ct->np;
        } else {
            int rc_open;
            if (s->nm) {
                /* 2b：.nm 模式——从 disp 段按需解压 tile 文件 */
                rc_open = nm_disp_load_nmbin(s->nm, ta, &A) != 0 ||
                          nm_disp_load_nmbin(s->nm, tl, &L) != 0 ||
                          nm_disp_load_nmbin(s->nm, tp, &P);
            } else {
                rc_open = nmbin_open(pa, &A) != 0 || nmbin_open(pl, &L) != 0 ||
                          nmbin_open(pp, &P);
            }
            if (rc_open) {
                nmbin_close(&A); nmbin_close(&L); nmbin_close(&P);
                fail++; continue;
            }
            tmp_loaded = 1;
            ka = A.hdr.rec_count; kl = L.hdr.rec_count; kp = P.hdr.rec_count;
            ct = dtile_store(s, c, r, &A, &L, &P);
            if (ct) {
                sa = ct->areas; sl = ct->lines; sp = ct->poly;
                ka = ct->na; kl = ct->nl; kp = ct->np;
                nmbin_close(&A); nmbin_close(&L); nmbin_close(&P);
                tmp_loaded = 0;
            } else {
                sa = A.data; sl = L.data; sp = P.data;
            }
        }

        /* polyrefs：追加到 dp（本 tile 落在偏移 np 处，areas/lines 据此重基 ref_off） */
        if (kp) {
            size_t need_p = (size_t)(np + kp) * 4;
            if (need_p > cap_p) {
                cap_p = need_p * 2 + 4096;
                uint8_t *t = realloc(dp, cap_p);
                if (!t) { if (tmp_loaded) { nmbin_close(&A); nmbin_close(&L); nmbin_close(&P); } goto oom; }
                dp = t;
            }
            memcpy(dp + (size_t)np * 4, sp, (size_t)kp * 4);
        }
        /* areas：复制并把 ref_off 重基到整段 dp（np = 本 tile polyrefs 起点） */
        if (ka) {
            size_t need_a = (size_t)(na + ka) * SK_AREA_BYTES;
            if (need_a > cap_a) {
                cap_a = need_a * 2 + 4096;
                uint8_t *t = realloc(da, cap_a);
                if (!t) { if (tmp_loaded) { nmbin_close(&A); nmbin_close(&L); nmbin_close(&P); } goto oom; }
                da = t;
            }
            uint8_t *out = da + (size_t)na * SK_AREA_BYTES;
            for (uint64_t j = 0; j < ka; j++) {
                const uint8_t *rec = sa + j * SK_AREA_BYTES;
                memcpy(out, rec, SK_AREA_BYTES);
                uint32_t ro = sk_get_u32(rec + AF_REF_OFF);
                sk_put_u32(out + AF_REF_OFF, (uint32_t)((uint64_t)np + ro));
                out += SK_AREA_BYTES;
            }
        }
        /* lines：同 areas */
        if (kl) {
            size_t need_l = (size_t)(nl + kl) * SK_LINE_BYTES;
            if (need_l > cap_l) {
                cap_l = need_l * 2 + 4096;
                uint8_t *t = realloc(dl, cap_l);
                if (!t) { if (tmp_loaded) { nmbin_close(&A); nmbin_close(&L); nmbin_close(&P); } goto oom; }
                dl = t;
            }
            uint8_t *out = dl + (size_t)nl * SK_LINE_BYTES;
            for (uint64_t j = 0; j < kl; j++) {
                const uint8_t *rec = sl + j * SK_LINE_BYTES;
                memcpy(out, rec, SK_LINE_BYTES);
                uint32_t ro = sk_get_u32(rec + LF_REF_OFF);
                sk_put_u32(out + LF_REF_OFF, (uint32_t)((uint64_t)np + ro));
                out += SK_LINE_BYTES;
            }
        }
        if (tmp_loaded) { nmbin_close(&A); nmbin_close(&L); nmbin_close(&P); }
        na += ka; nl += kl; np += kp;
    }
    free(need);

    if (fail == nneed) {            /* 全打不开：保留旧缓冲，下次再试，不闪退 */
        free(da); free(dl); free(dp);
        s->disp_sig = (int64_t)sig;
        return -1;
    }

    /* 释放旧拼接缓冲 + 懒填 bbox 缓存（多边形集合变了必须重建） */
    free(s->dareas); free(s->dlines); free(s->dpoly);
    free(s->area_bbox); s->area_bbox = NULL;
    free(s->line_bbox); s->line_bbox = NULL;

    s->dareas = da; s->dea = (size_t)na * SK_AREA_BYTES;
    s->dlines = dl; s->del = (size_t)nl * SK_LINE_BYTES;
    s->dpoly  = dp; s->depo = (size_t)np * 4;

    s->areas.data = da; s->areas.hdr.rec_count = na;
    s->areas.hdr.rec_size = SK_AREA_BYTES; s->areas.mapped = 0; s->areas.data_len = s->dea;
    s->lines.data = dl; s->lines.hdr.rec_count = nl;
    s->lines.hdr.rec_size = SK_LINE_BYTES; s->lines.mapped = 0; s->lines.data_len = s->del;
    s->polyrefs.data = dp; s->polyrefs.hdr.rec_count = np;
    s->polyrefs.hdr.rec_size = 4; s->polyrefs.mapped = 0; s->polyrefs.data_len = s->depo;
    s->has_features = (na + nl > 0) ? 1 : 0;
    s->disp_sig = (int64_t)sig;
    return 0;

oom:
    free(da); free(dl); free(dp); free(need);
    s->disp_sig = (int64_t)sig;
    return -1;
}

/* open + 结构自检：成功返回 0；打不开或 nmbin_check 失败则关闭并返回 -1，
 * 调用方据此降级（与 lanes/restrictions 的现有范本一致）。集中在这里，避免
 * 每个可选文件都重复"open 成功但没 check、拿坏数据渲染"的旧坑。 */
static int open_checked(const char *path, NMBinFile *f, char *err, size_t ec)
{
    if (nmbin_open(path, f) != 0) return -1;
    if (nmbin_check(f, err, ec) != 0) { nmbin_close(f); return -1; }
    return 0;
}

/* tiles.bin 的 payload 是：rec0={minx,miny}、rec1={nx,ny}，其后每 tile 一条。
 * nmbin_check 只验记录区长度；这里补网格语义，防止 rec_count<2 时
 * `rec_count - 2` 无符号下溢、以及 nx*ny 越界后按 tile 下标读穿映射区。 */
static int tiles_index_ok(const NMBinFile *t)
{
    if (!t || !t->data || t->hdr.rec_count < 2 ||
        t->data_len < 2 * SK_TILE_REC_BYTES) return 0;
    const uint8_t *d = t->data;
    uint32_t minx = sk_get_u32(d + TF_EDGE_OFF);
    uint32_t miny = sk_get_u32(d + TF_EDGE_CNT);
    uint32_t nx   = sk_get_u32(d + SK_TILE_REC_BYTES + TF_EDGE_OFF);
    uint32_t ny   = sk_get_u32(d + SK_TILE_REC_BYTES + TF_EDGE_CNT);
    if (nx == 0 || ny == 0) return 0;
    uint64_t z = (uint64_t)1u << SK_TILE_Z;
    if ((uint64_t)minx + nx > z || (uint64_t)miny + ny > z) return 0;
    if ((uint64_t)nx * ny > t->hdr.rec_count - 2) return 0;
    return 1;
}

/* 只打开文件、不碰身份（name/dir/bbox/dup_of/loaded 由调用方保持）。
 * 重载走这个，身份不变；首次打开由 src_open 先置身份再调它。 */

/* 2a-2：从 .nm 单文件加载省份元数据。routing 大文件不在这里解压——
 * 只保留 TOC 并读 nodes/edges 的 NAVMBIN 头（rec_count 供去重/指纹/日志），
 * 真正的 nodes/edges/restr/lanes/rev 由 src_load_routing() 在首次进省时解。
 * 这样 8 省图集启动从几十秒降到 TOC + disp.idx 的毫秒级。 */
static int src_open_from_nm(MapSrc *s, const char *nm_path)
{
    if (s->dmap_inflight) return -1;
    s->dmap_failed    = 0;
    s->unload_pending = 0;

    NmMap *nm = calloc(1, sizeof(NmMap));
    if (!nm) return -1;
    char err[256] = {0};
    if (nm_open_ex(nm_path, nm, NM_OPEN_LAZY_ROUTING | NM_OPEN_LAZY_ADDRESS,
                   err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s nm_open 失败: %s\n", s->name, err);
        free(nm);
        return -1;
    }

    /* 从路径派生目录（.nm 所在目录），s->name 由调用方先设好 */
    char *slash = strrchr(nm_path, '/');
    if (!slash) slash = strrchr(nm_path, '\\');
    if (slash) {
        size_t dirlen = (size_t)(slash - nm_path);
        if (dirlen >= sizeof(s->dir)) dirlen = sizeof(s->dir) - 1;
        memcpy(s->dir, nm_path, dirlen);
        s->dir[dirlen] = 0;
    } else {
        strncpy(s->dir, ".", sizeof(s->dir) - 1);
    }

    /* bbox 直接用 header 的（manifest 不再读） */
    s->bbox[0] = nm->bbox_s;
    s->bbox[1] = nm->bbox_w;
    s->bbox[2] = nm->bbox_n;
    s->bbox[3] = nm->bbox_e;

    /* 只读 128B 头拿 rec_count；data 仍为 NULL，loaded 保持 0。
     * detect_duplicates / router_create 指纹 / mapset_totals 都只需要这个数。 */
    NMBinHeader nh, eh;
    if (nm_routing_header(nm, "nodes.bin", &nh) != 0 ||
        nm_routing_header(nm, "edges.bin", &eh) != 0) {
        fprintf(stderr, "图集: %s .nm 缺 nodes/edges 头\n", s->name);
        nm_close(nm); free(nm);
        return -1;
    }
    s->nodes.hdr = nh;
    s->edges.hdr = eh;

    /* contour 段：beijing_contours.bin / beijing_contour_pts.bin / beijing_contour_polyrefs.bin
     * .nm 里文件名没有 <省名>_ 前缀，按 nm_contour_find 直接找。 */
    const NmFile *contours = nm_contour_find(nm, "contours.bin");
    if (!contours) contours = nm_contour_find(nm, "beijing_contours.bin");
    const NmFile *cpts = nm_contour_find(nm, "contour_pts.bin");
    if (!cpts) cpts = nm_contour_find(nm, "beijing_contour_pts.bin");
    const NmFile *cpoly = nm_contour_find(nm, "contour_polyrefs.bin");
    if (!cpoly) cpoly = nm_contour_find(nm, "beijing_contour_polyrefs.bin");

    s->has_contours = 0;
    if (contours && contours->data && cpts && cpts->data && cpoly && cpoly->data) {
        if (nm_wrap_to_nmbin((NmFile *)contours, NMBIN_KIND_CONTOURS, SK_LINE_BYTES, &s->contours) == 0 &&
            nm_wrap_to_nmbin((NmFile *)cpts, NMBIN_KIND_CONTOUR_PTS, 8, &s->contour_pts) == 0 &&
            nm_wrap_to_nmbin((NmFile *)cpoly, NMBIN_KIND_CONTOUR_POLYREFS, 4, &s->contour_polyrefs) == 0) {
            s->has_contours = 1;
        }
    }

    /* names.bin / tiles.bin / edgelist.bin 也按省延迟：它们虽在 disp 段，
     * 8 省全量解压仍要几十秒。随 routing 一起在 src_load_routing() 解开；
     * 重复省检测也在 preload_all 里等所有省都解开后再做。 */

    /* 2b：disp 段——先置 s->nm，再调 disp_open() 从 disp.idx 解压网格参数 */
    s->nm = nm;
    s->has_disp_tiles = 0;
    s->has_features = 0;
    s->has_tiles = 0;
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    memset(&s->nm_rev_file, 0, sizeof(s->nm_rev_file));

    /* 轻量探针：只解压 tiles.bin（几 KB~几百 KB），供 set_view/coverage
     * 判断"bbox 重叠但视口内其实没有该省边"的情况。edgelist 仍随 routing
     * 延迟加载；探针不参与路由/渲染。 */
    memset(&s->tiles_probe, 0, sizeof(s->tiles_probe));
    s->has_tiles_probe = 0;
    s->data_bbox_valid = 0;
    if (nm_disp_load_nmbin(nm, "tiles.bin", &s->tiles_probe) == 0) {
        if (tiles_index_ok(&s->tiles_probe)) {
            s->has_tiles_probe = 1;
            /* 自适应 tile：扫描 tiles.bin，计算有边数据 tile 的外接矩形（e7） */
            const uint8_t *td = s->tiles_probe.data;
            uint32_t tminx = sk_get_u32(td + TF_EDGE_OFF);
            uint32_t tminy = sk_get_u32(td + TF_EDGE_CNT);
            uint32_t tnx   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_OFF);
            uint32_t tny   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_CNT);
            if (tnx > 0 && tny > 0 &&
                (uint64_t)tnx * tny <= s->tiles_probe.hdr.rec_count - 2) {
                /* 找有边 tile 的 min/max tx,ty */
                int32_t min_tx = (int32_t)tnx, max_tx = -1;
                int32_t min_ty = (int32_t)tny, max_ty = -1;
                for (uint32_t ty = 0; ty < tny; ty++) {
                    for (uint32_t tx = 0; tx < tnx; tx++) {
                        size_t k = (size_t)(ty * tnx + tx);
                        uint32_t off = (2 + k) * SK_TILE_REC_BYTES;
                        size_t total_bytes = (size_t)s->tiles_probe.hdr.rec_count * s->tiles_probe.hdr.rec_size;
                        if (off + 8 > total_bytes) continue;
                        uint32_t cnt = sk_get_u32(td + off + 4);
                        if (cnt > 0) {
                            if ((int32_t)tx < min_tx) min_tx = (int32_t)tx;
                            if ((int32_t)tx > max_tx) max_tx = (int32_t)tx;
                            if ((int32_t)ty < min_ty) min_ty = (int32_t)ty;
                            if ((int32_t)ty > max_ty) max_ty = (int32_t)ty;
                        }
                    }
                }
                if (max_tx >= 0) {
                    /* tile 坐标 → 经纬度（e7）。
                     * tile (tx,ty) 的西北角墨卡托坐标 = ((tminx+tx)/Z, (tminy+ty)/Z) */
                    double Z = (double)(1u << SK_TILE_Z);
                    double wx0 = (tminx + min_tx) / Z;
                    double wy0 = (tminy + min_ty) / Z;
                    double wx1 = (tminx + max_tx + 1) / Z;
                    double wy1 = (tminy + max_ty + 1) / Z;
                    double lat0, lon0, lat1, lon1;
                    sk_mercator_inv(wx0, wy0, &lat0, &lon0);  /* 西北角 */
                    sk_mercator_inv(wx1, wy1, &lat1, &lon1);   /* 东南角 */
                    s->data_bbox[0] = (int32_t)(lat1 * 1e7);   /* s = 南 */
                    s->data_bbox[1] = (int32_t)(lon0 * 1e7);   /* w = 西 */
                    s->data_bbox[2] = (int32_t)(lat0 * 1e7);    /* n = 北 */
                    s->data_bbox[3] = (int32_t)(lon1 * 1e7);    /* e = 东 */
                    s->data_bbox_valid = 1;
                }
            }
        } else {
            nmbin_close(&s->tiles_probe);
        }
    }

    if (disp_open(s) != 0) s->has_disp_tiles = 0;

    printf("图集: %s 从 .nm 加载元数据（%u routing / %u disp / %u contour, tiles=%d）\n",
           s->name, nm->n_routing_toc, nm->n_disp, nm->n_contour, s->has_disp_tiles);
    return 0;
}

/* 显示层加载（.nm）：nodes/edges/tiles/edgelist/names 是现有数据格式下
 * 浏览渲染的最小集合——disp 的 polyrefs 指向 nodes 下标，路名 id 在 edges。
 * 只解这些，不算路必需的 rev/restrictions/lanes；后者由
 * src_load_routing_extra_nm() 在真正算路时补。
 *
 * 已经解开过直接返回；Router 存活期间 routing_refs>0 不卸载，Router 销毁后
 * set_view 可卸载并在此重开。 */
/* abort 钩子：worker 调用时传入，mapset_free 置 quit 后下一个步骤边界退出。
 * 不深入 nm_read.c 的 zstd 循环（避免破坏其他调用方），只在步骤间检查——
 * 单步最多是一个 nodes/edges 的 zstd 解压（大省 ~5-10s），可接受。 */
typedef int (*nm_abort_fn)(void *ud);

static int src_load_display_nm(MapSrc *s, nm_abort_fn abort, void *abort_ud)
{
    if (!s->nm) return -1;
    if (s->display_loaded) return 0;   /* 幂等 */
    if (s->dmap_inflight) return -1;   /* worker 在读旧映射时必须等它结束 */

    const char *tmpdir = s->nm->tmp_dir[0] ? s->nm->tmp_dir : NULL;
    NmFile nf;
    NMBinHeader saved_nodes = s->nodes.hdr;
    NMBinHeader saved_edges = s->edges.hdr;

    if (abort && abort(abort_ud)) goto fail;
    if (nm_routing_load(s->nm, "nodes.bin", &nf, tmpdir) != 0) goto fail;
    if (nm_wrap_to_nmbin_mmap(&nf, NMBIN_KIND_NODES, SK_NODE_BYTES,
                              tmpdir, &s->nodes) != 0) {
        if (nf.mapped && nf.mmap_base) sk_munmap(nf.mmap_base, nf.mapped_len);
        else free(nf.data);
        goto fail;
    }
    if (abort && abort(abort_ud)) goto fail;
    if (nm_routing_load(s->nm, "edges.bin", &nf, tmpdir) != 0) goto fail;
    if (nm_wrap_to_nmbin_mmap(&nf, NMBIN_KIND_EDGES, SK_EDGE_BYTES,
                              tmpdir, &s->edges) != 0) {
        if (nf.mapped && nf.mmap_base) sk_munmap(nf.mmap_base, nf.mapped_len);
        else free(nf.data);
        goto fail;
    }

    /* restrictions/lanes 只在算路/导航面板用，不随显示层解压。 */

    /* 路名池（disp 段）：NAVMIN payload 可能 zstd，必须先解包再给 NamePool。 */
    if (abort && abort(abort_ud)) goto fail;
    {
        uint8_t *names_buf = NULL; uint32_t names_sz = 0;
        if (nm_disp_decompress(s->nm, "names.bin", &names_buf, &names_sz) == 0) {
            NmFile nnf;
            memset(&nnf, 0, sizeof(nnf));
            nnf.data = names_buf;
            nnf.size = names_sz;
            NMBinFile nb;
            if (nm_wrap_to_nmbin(&nnf, NMBIN_KIND_NAMES, 1, &nb) == 0) {
                if (name_pool_open_mem(&s->np, nb.data, nb.data_len) != 0)
                    fprintf(stderr, "图集: %s 无路名池（不画路名标注）\n", s->name);
                nmbin_close(&nb);
            } else {
                free(names_buf);
                fprintf(stderr, "图集: %s names.bin 解包失败（不画路名标注）\n", s->name);
            }
        } else {
            fprintf(stderr, "图集: %s disp 段无 names.bin（不画路名标注）\n", s->name);
        }
    }

    /* edge tiles（disp 段）：吸附 / coverage / 重复省检测都依赖，随省一起解开。 */
    if (abort && abort(abort_ud)) goto fail;
    s->has_tiles = 0;
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    {
        NMBinFile tnb, enb;
        memset(&tnb, 0, sizeof(tnb));
        memset(&enb, 0, sizeof(enb));
        if (nm_disp_load_nmbin(s->nm, "tiles.bin", &tnb) == 0) {
            if (abort && abort(abort_ud)) {
                nmbin_close(&tnb);
                goto fail;
            }
            if (nm_disp_load_nmbin(s->nm, "edgelist.bin", &enb) == 0) {
                s->tiles = tnb;
                s->edgelist = enb;
                if (tiles_index_ok(&s->tiles)) {
                    s->has_tiles = 1;
                } else {
                    nmbin_close(&s->tiles);
                    nmbin_close(&s->edgelist);
                    memset(&s->tiles, 0, sizeof(s->tiles));
                    memset(&s->edgelist, 0, sizeof(s->edgelist));
                }
            } else {
                nmbin_close(&tnb);
            }
        }
    }

    /* rec_count 已在元数据阶段读到；wrap 后的头应当一致，保留原值防坏包改数。
     * 卸载后重开时 saved_* 已被 memset 成 0，此时用 wrap 头里的新值，不能
     * 把刚解出来的 rec_count 反向清零（否则重载后 tiles/edgelist 全空）。 */
    if (saved_nodes.rec_count) s->nodes.hdr.rec_count = saved_nodes.rec_count;
    if (saved_edges.rec_count) s->edges.hdr.rec_count = saved_edges.rec_count;
    s->display_loaded = 1;
    s->loaded = 1;
    return 0;

fail:
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    if (s->has_tiles) {
        nmbin_close(&s->tiles);
        nmbin_close(&s->edgelist);
    }
    name_pool_close(&s->np);
    memset(&s->nodes, 0, sizeof(s->nodes));
    memset(&s->edges, 0, sizeof(s->edges));
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    memset(&s->np, 0, sizeof(s->np));
    s->nodes.hdr = saved_nodes;
    s->edges.hdr = saved_edges;
    s->has_tiles = 0;
    s->display_loaded = 0;
    s->loaded = s->routing_loaded ? 1 : 0;
    return -1;
}

/* 释放一份“尚未挂到 MapSrc 上的” .nm 显示层产物（后台任务用）。
 * 不能直接 src_close：MapSrc 还带着 nm/name/dir 等身份字段，且这里的
 * nodes/edges 所有权尚未移交。 */
static void nm_display_parts_clear(MapSrc *s)
{
    if (!s) return;
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    if (s->has_tiles) {
        nmbin_close(&s->tiles);
        nmbin_close(&s->edgelist);
    }
    name_pool_close(&s->np);
    memset(&s->nodes, 0, sizeof(s->nodes));
    memset(&s->edges, 0, sizeof(s->edges));
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    memset(&s->np, 0, sizeof(s->np));
    s->has_tiles = 0;
    s->display_loaded = 0;
    s->loaded = 0;
}

/* 算路附加段（.nm）：restrictions/lanes/rev。显示层必须先就绪——rev 与
 * restrictions 都是可选的，失败不致命；rev 成功才挂到 nm_rev_file。 */
static int src_load_routing_extra_nm(MapSrc *s)
{
    if (!s->nm) return -1;
    if (s->routing_loaded) return 0;   /* 幂等 */
    if (src_load_display_nm(s, NULL, NULL) != 0) return -1;

    const char *tmpdir = s->nm->tmp_dir[0] ? s->nm->tmp_dir : NULL;
    NmFile nf;
    memset(&nf, 0, sizeof(nf));

    s->has_restr = 0;
    if (nm_routing_load(s->nm, "restrictions.bin", &nf, tmpdir) == 0) {
        if (nm_wrap_to_nmbin(&nf, NMBIN_KIND_RESTRICTIONS, 8, &s->restrictions) == 0)
            s->has_restr = 1;
        else {
            if (nf.mapped && nf.mmap_base) sk_munmap(nf.mmap_base, nf.mapped_len);
            else free(nf.data);
        }
    }

    s->has_lanes = 0;
    if (nm_routing_load(s->nm, "lanes.bin", &nf, tmpdir) == 0 &&
        nm_wrap_to_nmbin(&nf, NMBIN_KIND_LANES, 4, &s->lanes) == 0) {
        NmFile lnf;
        memset(&lnf, 0, sizeof(lnf));
        if (nm_routing_load(s->nm, "lane_names.bin", &lnf, tmpdir) == 0) {
            NMBinFile lnb;
            if (nm_wrap_to_nmbin(&lnf, NMBIN_KIND_NAMES, 1, &lnb) == 0) {
                if (name_pool_open_mem(&s->lnp, lnb.data, lnb.data_len) == 0)
                    s->has_lanes = 1;
                nmbin_close(&lnb);
            } else {
                if (lnf.mapped && lnf.mmap_base) sk_munmap(lnf.mmap_base, lnf.mapped_len);
                else free(lnf.data);
            }
        }
    } else if (nf.data || nf.mapped) {
        if (nf.mapped && nf.mmap_base) sk_munmap(nf.mmap_base, nf.mapped_len);
        else free(nf.data);
    }

    /* rev.bin：路由反向索引优先用现成表，省去 rev_build_mem 的几百 ms。
     * ★ 不再把 mmap 内容复制到 malloc：整块 NmFile 直接交给 RevIdx，
     *   8 省可省约 0.35GB 常驻内存。 */
    memset(&s->nm_rev_file, 0, sizeof(s->nm_rev_file));
    if (nm_routing_load(s->nm, "rev.bin", &nf, tmpdir) == 0)
        s->nm_rev_file = nf;

    s->routing_loaded = 1;
    s->loaded = 1;
    return 0;
}

/* 完整加载（显示 + 算路附加段）。保留旧入口给 ensure_loaded/preload_all。 */
static int src_load_routing(MapSrc *s)
{
    if (!s->nm) return -1;
    if (src_load_display_nm(s, NULL, NULL) != 0) return -1;
    return src_load_routing_extra_nm(s);
}

/* 显示层通用入口：.nm 只解显示最小集；目录模式沿用 src_open_files 全量打开。 */
static int src_load_display(MapSrc *s)
{
    if (!s) return -1;
    if (s->display_loaded) return 0;
    if (s->nm) return src_load_display_nm(s, NULL, NULL);
    return src_open_files(s);
}

/* 算路入口：先保证显示层，再补 routing 附加段。目录模式的附加段已在
 * src_open_files 中随全量打开完成，这里只需置标志。 */
static int src_load_routing_all(MapSrc *s)
{
    if (!s) return -1;
    if (s->routing_loaded) return 0;
    if (src_load_display(s) != 0) return -1;
    if (s->nm) return src_load_routing_extra_nm(s);
    s->routing_loaded = 1;
    s->loaded = 1;
    return 0;
}

static int src_open_files(MapSrc *s)
{
    /* ★ 在途解码 ⇒ worker 正在读 s->nodes：绝不能在这里换映射，也不能拆 pin。
       正常路径走不到这（loaded=1 时调用方不会重开），这是防"绕过 loaded 直调"。
       返回 -1（失败）而不是 0：返回 0 会让调用方把 loaded 置 1，可文件其实
       一个都没开——那才是更深的谎报。返回 -1 则调用方保持 loaded=0，下帧重试，
       状态永远与真实一致（2026-11-17）。真重开时 dmap_inflight 本来就是 0，
       所以这里不再无条件清零它——旧代码的 `dmap_inflight = 0` 会悄悄拆掉
       src_unload 依赖的 pin（2026-11-16）。 */
    if (s->dmap_inflight) return -1;
    s->dmap_failed    = 0;   /* 重载 = 重新尝试解码（清掉失败标记） */
    s->unload_pending = 0;

    /* .nm 省：routing 大文件按省延迟到这一刻才解压。
     * 不能走下面的目录式 nmbin_open——纯 .nm 分发目录没有 nodes.bin。 */
    if (s->nm) return src_load_routing(s);

    char p[4096];
    char err[256];

    /* 必需文件：nodes/edges。加载即校验版本与自洽性——这是此前一直欠着的
     * 加载端防线：此前 app_init 只看 magic，格式升级或半截文件会静默画错图。 */
    snprintf(p, sizeof(p), "%s/nodes.bin", s->dir);
    if (nmbin_open(p, &s->nodes) != 0) {
        fprintf(stderr, "图集: %s 打不开 %s，跳过\n", s->name, p);
        return -1;
    }
    if (nmbin_check(&s->nodes, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s nodes.bin 校验失败（%s），跳过该省\n", s->name, err);
        goto fail;
    }
    snprintf(p, sizeof(p), "%s/edges.bin", s->dir);
    if (nmbin_open(p, &s->edges) != 0) {
        fprintf(stderr, "图集: %s 打不开 %s，跳过\n", s->name, p);
        goto fail;
    }
    if (nmbin_check(&s->edges, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s edges.bin 校验失败（%s），跳过该省\n", s->name, err);
        goto fail;
    }

    /* v4：osm_ids.bin 可选（旧版无则从 nodes.bin 内嵌读，pbfmap 端已兼容） */
    snprintf(p, sizeof(p), "%s/osm_ids.bin", s->dir);
    if (nmbin_open(p, &s->osm_ids) != 0) {
        /* 旧版缓存没有 osm_ids.bin，属正常——pbfmap_decode_ex 会回退到 nodes 内嵌读 */
        memset(&s->osm_ids, 0, sizeof(s->osm_ids));
    } else if (nmbin_check(&s->osm_ids, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s osm_ids.bin 校验失败（%s），按旧版处理\n",
                s->name, err);
        nmbin_close(&s->osm_ids);
        memset(&s->osm_ids, 0, sizeof(s->osm_ids));
    }

    /* 转向限制可选：路由用，没有就当省内没有任何禁转 */
    snprintf(p, sizeof(p), "%s/restrictions.bin", s->dir);
    s->has_restr = (nmbin_open(p, &s->restrictions) == 0);
    if (s->has_restr && nmbin_check(&s->restrictions, err, sizeof(err)) != 0) {
        fprintf(stderr, "图集: %s restrictions.bin 校验失败（%s），按无限制处理\n",
                s->name, err);
        nmbin_close(&s->restrictions);
        s->has_restr = 0;
    }

    /* 显示要素来源（has_features 的填充）：
     * ★ PBF 模式（--pbf-display）：不从 nmbin 打开任何整省文件，
     *   改由 mapset_ensure_display 从 PBF 运行时解码后再置 has_features。
     * ★ 有显示层分 tile（disp.idx）的省：不从 nmbin 打开整省三件套，
     *   改为 mapset_set_view 按视口只加载相交 tile 并拼接（见 src_load_disp_tiles）。
     * ★ 整省三件套（lines/areas/polyrefs.bin）自 2026-11-03 起**不再生成**，
     *   也不再从此处 nmbin 打开——其整省 nmbin 读取路径已彻底断根
     *   （products 可整体重建，无需为历史/异常产物保留该分支）。
     *   既无 disp.idx 又非 pbf 模式的省属历史/异常产物，无显示要素。 */
    if (s->pbf_display_mode) {
        s->has_features = 0;      /* 等解码后再置 1 */
    } else if (disp_open(s) == 0) {
        s->has_features = 0;      /* 等 set_view 按视口加载 tile 后再置 1 */
    } else {
        /* 无 disp.idx、非 pbf 模式：该省没有任何显示要素（整省三件套已断根，
         * 不能从这里兜底）。属历史/异常产物，提示重建，但不致命。 */
        s->has_features = 0;
        fprintf(stderr, "图集: %s 无 disp.idx 且非 pbf 模式，无显示要素（需重建该省）\n", s->name);
    }

    /* 等高线（SRTM 生成）可选：三件套齐备才算有。与 features 平级，不依赖 disp tile。
       命名按区域：<name>_contours.bin 等；回退无前缀 contours.bin（旧/测试产物）。
       任一结构损坏（open/check 失败）都按"无等高线"降级，绝不拿坏数据渲染。 */
    s->has_contours = 1;
    char pc[4096], pp[4096], pt[4096];
    snprintf(pc, sizeof(pc), "%s/%s_contours.bin",        s->dir, s->name);
    snprintf(pp, sizeof(pp), "%s/%s_contour_polyrefs.bin", s->dir, s->name);
    snprintf(pt, sizeof(pt), "%s/%s_contour_pts.bin",      s->dir, s->name);
    if (open_checked(pc, &s->contours, err, sizeof(err)) != 0) {
        snprintf(pc, sizeof(pc), "%s/contours.bin", s->dir);
        if (open_checked(pc, &s->contours, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours && open_checked(pp, &s->contour_polyrefs, err, sizeof(err)) != 0) {
        snprintf(pp, sizeof(pp), "%s/contour_polyrefs.bin", s->dir);
        if (open_checked(pp, &s->contour_polyrefs, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours && open_checked(pt, &s->contour_pts, err, sizeof(err)) != 0) {
        snprintf(pt, sizeof(pt), "%s/contour_pts.bin", s->dir);
        if (open_checked(pt, &s->contour_pts, err, sizeof(err)) != 0) s->has_contours = 0;
    }
    if (s->has_contours)
        fprintf(stderr, "图集: %s 有等高线（%llu 条）\n", s->name,
                (unsigned long long)s->contours.hdr.rec_count);

    /* 空间索引可选：两者齐备才算有；任一结构损坏按"无索引"降级
     * （退化到全量扫描路径，画面照旧、只是慢），不再静默用坏索引。 */
    s->has_tiles = 1;
    snprintf(p, sizeof(p), "%s/tiles.bin", s->dir);
    if (open_checked(p, &s->tiles, err, sizeof(err)) != 0) {
        s->has_tiles = 0;
    } else if (!tiles_index_ok(&s->tiles)) {
        fprintf(stderr, "图集: %s tiles.bin 网格非法，按无索引处理\n", s->name);
        nmbin_close(&s->tiles);
        s->has_tiles = 0;
    }
    if (s->has_tiles) {
        snprintf(p, sizeof(p), "%s/edgelist.bin", s->dir);
        if (open_checked(p, &s->edgelist, err, sizeof(err)) != 0) s->has_tiles = 0;
    }

    /* 路名池可选 */
    snprintf(p, sizeof(p), "%s/names.bin", s->dir);
    if (name_pool_open(&s->np, p) != 0)
        fprintf(stderr, "图集: %s 无路名池（不画路名标注）\n", s->name);

    /* 车道指示可选：lanes.bin + lane_names.bin 齐备才有 */
    s->has_lanes = 1;
    snprintf(p, sizeof(p), "%s/lanes.bin", s->dir);
    if (nmbin_open(p, &s->lanes) != 0 || nmbin_check(&s->lanes, err, sizeof(err)) != 0)
        s->has_lanes = 0;
    if (s->has_lanes) {
        snprintf(p, sizeof(p), "%s/lane_names.bin", s->dir);
        if (name_pool_open(&s->lnp, p) != 0) s->has_lanes = 0;
    }

    /* 视口裁剪用的 bbox。没有 manifest（旧目录）就置全域，宁可多画。 */
    if (manifest_bbox(s->dir, s->bbox) != 0) {
        s->bbox[0] = -900000000; s->bbox[1] = -1800000000;
        s->bbox[2] =  900000000; s->bbox[3] =  1800000000;
    }
    /* 目录格式本来就是 nodes/edges/tiles/... 全量打开，显示与 routing
     * 同时就绪；.nm 已在上面的分支按需拆分。 */
    s->display_loaded = 1;
    s->routing_loaded = 1;
    s->loaded = 1;
    return 0;

fail:
    /* nmbin_close / name_pool_close 对全零结构都是安全空操作，
       逐个 close 一遍即可，不用记录哪些开过 */
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    nmbin_close(&s->restrictions);
    nmbin_close(&s->tiles);
    nmbin_close(&s->edgelist);
    name_pool_close(&s->np);
    nmbin_close(&s->lanes);
    name_pool_close(&s->lnp);
    return -1;
}

/* 首次打开：先清身份再置 name/dir，再开文件。 */
static int src_open(MapSrc *s, const char *dir, const char *name)
{
    memset(s, 0, sizeof(*s));
    s->dup_of = -1;          /* 0 是合法的"被 srcs[0] 包含"，所以空值用 -1 */
    snprintf(s->name, sizeof(s->name), "%s", name);
    snprintf(s->dir, sizeof(s->dir), "%s", dir);
    return src_open_files(s);
}

/* 卸载：关文件 + 释放缓存，但保留身份（name/dir/bbox/dup_of/loaded）。
 * 与 src_close（整体释放，mapset_free 用）不同，这里省份槽位继续存在，
 * 只是文件不再 mmap——下次 set_view 命中视口时 src_open_files 重新打开。
 *
 * 返回 1 = 真的卸了；0 = **推迟**（后台解码正在读 nodes，不能 unmap）。
 *
 * ★ 2026-11-16 修：以前返回 void，调用方（mapset_set_view）不管结果一律
 *   `s->loaded = 0`。于是"解码在途 + 视口离开"时 loaded 与真实状态相反：文件
 *   还映射着，却报"已卸载"。接下去视口一回来就 `src_open_files()` 再开一遍——
 *   nmbin_open 在已打开的映射上重开（旧映射泄漏），并且 src_open_files 里的
 *   `dmap_inflight = 0` 顺手把 pin 拆了；此后任意一次 src_unload 就会在 worker
 *   仍在读 nodes 时 munmap ⇒ 真 UAF。返回值就是契约：调用方只能按它改 loaded。 */
static int src_unload(MapSrc *s)
{
    if (s->dmap_inflight) {
        /* 后台解码中：保留 nodes 映射，解码结束（publish）后补卸。 */
        s->unload_pending = 1;
        return 0;
    }
    s->unload_pending = 0;
    nmbin_close(&s->nodes);
    nmbin_close(&s->edges);
    if (s->has_restr) nmbin_close(&s->restrictions);
    /* ★ PBF 解码出来的显示层是 malloc 缓冲，nmbin_close 只管 mmap，
     * 所以要单独 pbfmap_free（否则泄漏）。 */
    if (s->dmap_from_pbf) {
        pbfmap_free(&s->dmap);
        s->dmap_from_pbf = 0;
    }
    /* ★ 显示层分 tile 的拼接缓冲也是手 malloc（mapped=0），nmbin_close 不会释放，
     * 这里先回收；普通省 has_disp_tiles=0，src_free_disp 是空操作。 */
    src_free_disp(s);
    /* .nm 的 contour 是 NmMap 元数据段的内存视图，不属于可重开的 routing
     * 大文件；卸载时保留（否则 has_contours 仍为 1 但 data 已空）。目录模式
     * 的 contour 是独立文件，随 src_open_files 重新打开，这里正常关闭。 */
    if (s->has_contours && !s->nm) {
        nmbin_close(&s->contours);
        nmbin_close(&s->contour_polyrefs);
        nmbin_close(&s->contour_pts);
    }
    if (s->has_tiles) {
        nmbin_close(&s->tiles);
        nmbin_close(&s->edgelist);
    }
    name_pool_close(&s->np);
    nmbin_close(&s->lanes);
    name_pool_close(&s->lnp);
    nmfile_release(&s->nm_rev_file);   /* 未被 Router 接管则释放 rev 映射 */
    s->has_lanes = 0;
    free(s->area_bbox);
    free(s->line_bbox);
    free(s->contour_bbox);
    memset(&s->nodes, 0, sizeof(s->nodes));
    memset(&s->edges, 0, sizeof(s->edges));
    memset(&s->restrictions, 0, sizeof(s->restrictions));
    memset(&s->lines, 0, sizeof(s->lines));
    memset(&s->areas, 0, sizeof(s->areas));
    memset(&s->polyrefs, 0, sizeof(s->polyrefs));
    memset(&s->tiles, 0, sizeof(s->tiles));
    memset(&s->edgelist, 0, sizeof(s->edgelist));
    memset(&s->np, 0, sizeof(s->np));
    s->has_restr = 0;
    s->has_features = 0;
    s->has_tiles = 0;
    s->display_loaded = 0;
    s->routing_loaded = 0;
    s->loaded = 0;
    s->area_bbox = NULL;
    s->line_bbox = NULL;
    s->contour_bbox = NULL;
    /* name/dir/bbox/dup_of 保留 */
    return 1;
}

/* ------------------------------------------------------------------ */
/* 图集                                                                  */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* 数据包含关系检测                                                      */
/*                                                                      */
/* 各省 pbf 是同一份 OSM 数据按多边形裁出来的，地形上被包围的行政区会被      */
/* 邻省整块包含：实测北京 ⊂ 河北 100%、天津 ⊂ 河北 100%（osmid 两两求交，   */
/* 且"只加载河北"与"只加载北京"在同位置渲染出的 BMP md5 完全相同）。        */
/*                                                                      */
/* 这对路由是灾难：每个路口在两省各有一个副本，搜索状态翻倍，且同一个瓦片     */
/* 永远有 2 个省覆盖 → 每次展开都要重建缝合索引。所以加载时就把这件事认出来。*/
/*                                                                      */
/* 判据（三条都要满足，宁可漏判也别误判——误判会真的丢路）：                 */
/*   1. bbox 完全落在对方 bbox 内；2. 节点数不多于对方；                   */
/*   3. 抽样 1000 个节点，≥99% 能在对方的空间索引里找到同坐标节点。         */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* edgelist 条目读取（v1 / v2 通吃）                                    */
/*                                                                      */
/* v1（8B）只有 {node_idx, edge_idx}，取坐标要再去 nodes.bin 随机读；    */
/* v2（28B）自带两端坐标 + 节点下标。这里统一出口，下面三条路径（重复省   */
/* 检测 / 归属查询 / 瓦片遍历）都不用关心目录是哪一版。                  */
/* ------------------------------------------------------------------ */

static inline int xl_is_v2(const MapSrc *s)
{
    return s->edgelist.hdr.rec_size == SK_XL2_BYTES;
}

/* 条目 pos 的 from 端坐标键；下标越界返回 ~0（调用方据 ck 比较自然判掉） */
static uint64_t xl_from_key(const MapSrc *s, uint64_t pos)
{
    const uint8_t *xl = s->edgelist.data + pos * s->edgelist.hdr.rec_size;
    if (xl_is_v2(s))
        return coord_key_e7(sk_get_i32(xl + XL2_FROM_LAT),
                            sk_get_i32(xl + XL2_FROM_LON));
    uint32_t from = sk_get_u32(xl + XL_NODE);
    if ((uint64_t)from >= s->nodes.hdr.rec_count) return ~0ULL;
    const uint8_t *nr = s->nodes.data + (uint64_t)from * SK_NODE_BYTES;
    return coord_key_e7(sk_get_i32(nr + NF_LAT), sk_get_i32(nr + NF_LON));
}

/* 条目 pos 的 {from 节点下标, CSR 边下标}；越界返回 0 */
static int xl_entry(const MapSrc *s, uint64_t pos, uint32_t *from, uint32_t *eidx)
{
    const uint8_t *xl = s->edgelist.data + pos * s->edgelist.hdr.rec_size;
    if (xl_is_v2(s)) {
        *from = sk_get_u32(xl + XL2_NODE);
        *eidx = sk_get_u32(xl + XL2_EDGE);
    } else {
        *from = sk_get_u32(xl + XL_NODE);
        *eidx = sk_get_u32(xl + XL_EDGE);
    }
    return ((uint64_t)*from < s->nodes.hdr.rec_count &&
            (uint64_t)*eidx < s->edges.hdr.rec_count);
}

static int tile_has_coord(const MapSrc *s, int tx, int ty, uint64_t ck)
{
    if (!s->has_tiles || s->tiles.hdr.rec_count < 2 || !s->tiles.data) return 0;
    const uint8_t *td = s->tiles.data;
    uint32_t minx = sk_get_u32(td + TF_EDGE_OFF);
    uint32_t miny = sk_get_u32(td + TF_EDGE_CNT);
    uint32_t nx   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_OFF);
    uint32_t ny   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_CNT);
    if (tx < (int)minx || ty < (int)miny ||
        tx >= (int)(minx + nx) || ty >= (int)(miny + ny))
        return 0;
    if ((uint64_t)nx * ny > s->tiles.hdr.rec_count - 2) return 0;
    size_t t = ((size_t)(ty - miny) * nx) + (tx - minx);
    const uint8_t *dir = td + (2 + t) * SK_TILE_REC_BYTES;
    uint32_t off = sk_get_u32(dir + TF_EDGE_OFF);
    uint32_t cnt = sk_get_u32(dir + TF_EDGE_CNT);
    uint64_t ne = s->edgelist.hdr.rec_count;
    for (uint32_t k = 0; k < cnt; k++) {
        uint64_t pos = (uint64_t)off + k;
        if (pos >= ne) break;
        if (xl_from_key(s, pos) == ck) return 1;
    }
    return 0;
}

int mapset_detail_prov(const MapSet *ms, int32_t lat_e7, int32_t lon_e7,
                       int fallback)
{
    double wx, wy;
    sk_mercator((double)lat_e7 / 1e7, (double)lon_e7 / 1e7, &wx, &wy);
    double Z = (double)(1u << SK_TILE_Z);
    int tx = (int)(wx * Z), ty = (int)(wy * Z);
    uint64_t ck = coord_key_e7(lat_e7, lon_e7);

    for (int i = 0; i < ms->n; i++) {
        const MapSrc *s = &ms->srcs[i];
        if (!s->display_loaded) continue;      /* 该省已卸载（视口外），跳过 */
        if (s->dup_of < 0) continue;            /* 只看被包含的小省 */
        if (lat_e7 < s->bbox[0] || lon_e7 < s->bbox[1] ||
            lat_e7 > s->bbox[2] || lon_e7 > s->bbox[3])
            continue;
        if (tile_has_coord(s, tx, ty, ck)) return i;
    }
    return fallback;
}

#define DUP_SAMPLE 1000

static void detect_duplicates(MapSet *ms)
{
    for (int i = 0; i < ms->n; i++) ms->srcs[i].dup_of = -1;

    for (int i = 0; i < ms->n; i++) {
        MapSrc *a = &ms->srcs[i];
        if (!a->has_tiles) continue;
        uint64_t na = a->nodes.hdr.rec_count;
        if (na == 0) continue;
        for (int j = 0; j < ms->n; j++) {
            if (i == j) continue;
            MapSrc *b = &ms->srcs[j];
            if (!b->has_tiles) continue;
            uint64_t nb = b->nodes.hdr.rec_count;
            if (nb < na) continue;
            if (a->bbox[0] < b->bbox[0] || a->bbox[1] < b->bbox[1] ||
                a->bbox[2] > b->bbox[2] || a->bbox[3] > b->bbox[3])
                continue;                       /* bbox 不包含 */

            /* ★ 采样必须从 edgelist 取，不能从 nodes 取：瓦片索引里登记的
               是每条边的 from 节点，只作为 to 出现的节点（单行道终点等）
               根本不在索引里，拿它们采样会把命中率拉到 60% 上下，误判为
               "不包含"。路由真正关心的是有出边的路口，正好是 edgelist。 */
            uint64_t nea = a->edgelist.hdr.rec_count;
            if (nea == 0) continue;
            uint64_t stride = nea / DUP_SAMPLE;
            if (stride == 0) stride = 1;
            uint64_t tested = 0, hit = 0;
            for (uint64_t n = 0; n < nea && tested < DUP_SAMPLE; n += stride) {
                uint64_t ck = xl_from_key(a, n);
                if (ck == ~0ULL) continue;
                int32_t la = coord_key_lat(ck), lo = coord_key_lon(ck);
                double wx, wy;
                sk_mercator((double)la / 1e7, (double)lo / 1e7, &wx, &wy);
                double Z = (double)(1u << SK_TILE_Z);
                int tx = (int)(wx * Z), ty = (int)(wy * Z);
                tested++;
                if (tile_has_coord(b, tx, ty, ck)) hit++;
            }
            if (tested >= 100 && hit * 100 >= tested * 99) {
                a->dup_of = j;
                printf("图集: %s 的数据被 %s 完全包含（抽样 %llu/%llu 命中），"
                       "路由缝合时跳过其副本\n",
                       a->name, b->name,
                       (unsigned long long)hit, (unsigned long long)tested);
                break;
            }
        }
    }
}

static int mapset_add(MapSet *ms, const char *dir, const char *name)
{
    if (ms->n == ms->cap) {
        int ncap = ms->cap ? ms->cap * 2 : 8;
        MapSrc *ns = realloc(ms->srcs, (size_t)ncap * sizeof(MapSrc));
        if (!ns) return -1;
        ms->srcs = ns;
        ms->cap = ncap;
    }
    MapSrc *s = &ms->srcs[ms->n];
    if (src_open(s, dir, name) != 0) return -1;
    s->loaded = 1;

    if (ms->n == 0) {
        memcpy(ms->bbox, s->bbox, sizeof(ms->bbox));
    } else {
        if (s->bbox[0] < ms->bbox[0]) ms->bbox[0] = s->bbox[0];
        if (s->bbox[1] < ms->bbox[1]) ms->bbox[1] = s->bbox[1];
        if (s->bbox[2] > ms->bbox[2]) ms->bbox[2] = s->bbox[2];
        if (s->bbox[3] > ms->bbox[3]) ms->bbox[3] = s->bbox[3];
    }
    ms->n++;
    printf("图集: + %-12s 节点 %-10llu 边 %-10llu\n",
           s->name,
           (unsigned long long)s->nodes.hdr.rec_count,
           (unsigned long long)s->edges.hdr.rec_count);
    return 0;
}

/* 2a-2：从 .nm 文件加载一个省 */
static int mapset_add_from_nm(MapSet *ms, const char *nm_path, const char *name)
{
    if (ms->n == ms->cap) {
        int ncap = ms->cap ? ms->cap * 2 : 8;
        MapSrc *ns = realloc(ms->srcs, (size_t)ncap * sizeof(MapSrc));
        if (!ns) return -1;
        ms->srcs = ns;
        ms->cap = ncap;
    }
    MapSrc *s = &ms->srcs[ms->n];
    memset(s, 0, sizeof(*s));
    s->dup_of = -1;
    snprintf(s->name, sizeof(s->name), "%s", name);
    if (src_open_from_nm(s, nm_path) != 0) return -1;
    /* .nm 元数据已经就绪（bbox/索引/名字池），但显示/路由数据仍不解压。
     * 首次 set_view 解显示层；首次算路再补 rev/restrictions/lanes。 */
    s->loaded = 0;
    s->display_loaded = 0;
    s->routing_loaded = 0;

    if (ms->n == 0) {
        memcpy(ms->bbox, s->bbox, sizeof(ms->bbox));
    } else {
        if (s->bbox[0] < ms->bbox[0]) ms->bbox[0] = s->bbox[0];
        if (s->bbox[1] < ms->bbox[1]) ms->bbox[1] = s->bbox[1];
        if (s->bbox[2] > ms->bbox[2]) ms->bbox[2] = s->bbox[2];
        if (s->bbox[3] > ms->bbox[3]) ms->bbox[3] = s->bbox[3];
    }
    ms->n++;
    printf("图集: + %-12s 节点 %-10llu 边 %-10llu (nm)\n",
           s->name,
           (unsigned long long)s->nodes.hdr.rec_count,
           (unsigned long long)s->edges.hdr.rec_count);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* 清单模式：读 nm_index.txt（nm_pack 每次打包后增量更新），逐条加载 .nm。
 * 行格式：省名 \t 文件名 \t version \t w \t e \t s \t n \t size
 * 返回成功加载数；文件缺了的条目跳过并警告（清单是打包机视角，磁盘可能
 * 被人删了几个）。 */
static int mapset_load_from_index(MapSet *ms, const char *graph_dir,
                                  const char *idx_path)
{
    FILE *f = fopen(idx_path, "r");
    if (!f) return 0;
    char line[2048];
    int ok = 0;
    while (fgets(line, sizeof(line), f)) {
        char name[256], file[256];
        /* 清单是 nm_pack 写的制表符分隔；这里宽容起见按任意空白分列 */
        if (sscanf(line, "%255[^\t] %255s", name, file) != 2) continue;
        if (name[0] == '#') continue;
        char p[4096];
        if (sk_path_join(p, sizeof(p), graph_dir, file) != 0) continue;
        if (!sk_file_exists(p)) {
            fprintf(stderr, "图集: 清单里的 %s 不在磁盘（跳过）\n", p);
            continue;
        }
        if (mapset_add_from_nm(ms, p, name) == 0) ok++;
    }
    fclose(f);
    if (ok > 0)
        printf("图集: 按清单加载 %d 个省（%s）\n", ok, idx_path);
    return ok;
}

static int mapset_has_nm(const MapSet *ms)
{
    if (!ms) return 0;
    for (int i = 0; i < ms->n; i++)
        if (ms->srcs[i].nm) return 1;
    return 0;
}

int mapset_load(MapSet *ms, const char *graph_dir)
{
    memset(ms, 0, sizeof(*ms));

    /* PBF 显示层后台解码：建锁 + 初始空闲任务槽（job_prov=-1 表示无在途）。 */
    ms->dmap_mtx = sk_mutex_create();
    ms->routing_mtx = sk_mutex_create();
    for (int q = 0; q < MS_WORKER_CAP; q++) ms->job_prov[q] = -1;

    /* 2a-2：.nm 单文件——graph_dir 直接就是 products/maps/<省>.nm */
    char p[4096];
    size_t glen = strlen(graph_dir);
    if (glen > 3 && strcmp(graph_dir + glen - 3, ".nm") == 0 && sk_file_exists(graph_dir)) {
        /* 文件名剥掉 .nm 当省名（beijing.nm → beijing） */
        char nm_name[256];
        const char *base = sk_base_name(graph_dir);
        size_t blen = strlen(base);
        if (blen > 3 && strcmp(base + blen - 3, ".nm") == 0) {
            snprintf(nm_name, sizeof(nm_name), "%.*s", (int)(blen - 3), base);
        } else {
            snprintf(nm_name, sizeof(nm_name), "%s", base);
        }
        if (mapset_add_from_nm(ms, graph_dir, nm_name) != 0) {
            fprintf(stderr, "图集: %s 加载失败\n", graph_dir);
            return -1;
        }
        /* .nm 的 tiles/edgelist 尚未解压，重复省检测推迟到 preload_all。 */
        return 0;
    }

    /* 清单优先（nm_pack 每次打包后更新 nm_index.txt）：不扫目录试错，
     * "哪些 .nm 该加载"变成显式清单。清单缺失 / 一条都加载不了 → 回落扫描。 */
    char ip[4096];
    if (sk_path_join(ip, sizeof(ip), graph_dir, "nm_index.txt") == 0 &&
        sk_file_exists(ip)) {
        if (mapset_load_from_index(ms, graph_dir, ip) > 0) {
            printf("图集: 共 %d 个省（清单）\n", ms->n);
            return 0;
        }
        fprintf(stderr, "图集: 清单存在但加载 0 省，回落目录扫描\n");
        /* 复位：清零已挂的空壳 */
        mapset_free(ms);
        memset(ms, 0, sizeof(*ms));
        ms->dmap_mtx = sk_mutex_create();
        ms->routing_mtx = sk_mutex_create();
        for (int q = 0; q < MS_WORKER_CAP; q++) ms->job_prov[q] = -1;
    }

    /* 单省目录：下面直接有 nodes.bin */
    if (sk_path_join(p, sizeof(p), graph_dir, "nodes.bin") == 0 &&
        sk_file_exists(p)) {
        const char *nm = sk_base_name(graph_dir);
        if (mapset_add(ms, graph_dir, nm) != 0) {
            fprintf(stderr, "图集: %s 加载失败\n", graph_dir);
            return -1;
        }
        return 0;
    }

    /* 父目录：扫描含 manifest.txt 的子目录 + *.nm 文件。目录枚举顺序由文件系统决定，
       先收集名字再排序，保证加载顺序（以及日志）可复现。 */
    char **names = NULL;
    int nn = 0, cap = 0;
    SkDir *d = sk_dir_open(graph_dir);
    if (!d) {
        fprintf(stderr, "图集: 既不是省目录也没有 nodes.bin：%s\n", graph_dir);
        return -1;
    }
    const char *de;
    while ((de = sk_dir_next(d)) != NULL) {
        if (de[0] == '.') continue;
        /* 跳过 sync_maps 的过渡目录：.tmp.* 是转换中的半成品，.old.* 是已换下、
           删除失败时留下的旧产物。两者都含 manifest.txt，不排除就会被当成
           一个"省"加载进来 —— 同一份数据装两遍（内存翻倍 + 渲染重复）。 */
        if (strstr(de, ".tmp.")) continue;
        if (strstr(de, ".old.")) continue;
        if (sk_path_join(p, sizeof(p), graph_dir, de) != 0) continue;

        /* 2a-2：.nm 单文件（按文件处理，不走 manifest.txt 检测） */
        size_t dl = strlen(de);
        if (dl > 3 && strcmp(de + dl - 3, ".nm") == 0) {
            if (nn == cap) {
                cap = cap ? cap * 2 : 16;
                char **t = realloc(names, (size_t)cap * sizeof(char *));
                if (!t) break;
                names = t;
            }
            names[nn++] = sk_strdup(de);
            continue;
        }

        if (!sk_is_dir(p)) continue;
        char mf[4096];
        if (sk_path_join(mf, sizeof(mf), p, "manifest.txt") != 0) continue;
        if (!sk_file_exists(mf)) continue;    /* 没有产物指纹的不算省 */
        if (nn == cap) {
            cap = cap ? cap * 2 : 16;
            char **t = realloc(names, (size_t)cap * sizeof(char *));
            if (!t) break;
            names = t;
        }
        names[nn++] = sk_strdup(de);
    }
    sk_dir_close(d);

    if (nn == 0) {
        fprintf(stderr, "图集: %s 下没有含 manifest.txt 的省目录或 .nm 文件\n", graph_dir);
        return -1;
    }
    qsort(names, (size_t)nn, sizeof(char *), cmp_str);

    int ok = 0;
    for (int i = 0; i < nn; i++) {
        size_t nl = strlen(names[i]);
        if (sk_path_join(p, sizeof(p), graph_dir, names[i]) != 0) continue;
        if (nl > 3 && strcmp(names[i] + nl - 3, ".nm") == 0) {
            /* .nm 文件：剥掉后缀当省名 */
            char nm_name[256];
            snprintf(nm_name, sizeof(nm_name), "%.*s", (int)(nl - 3), names[i]);
            if (mapset_add_from_nm(ms, p, nm_name) == 0) ok++;
        } else {
            if (mapset_add(ms, p, names[i]) == 0) ok++;
        }
        free(names[i]);
    }
    free(names);

    if (ok == 0) {
        fprintf(stderr, "图集: %s 下一个省都没加载成功\n", graph_dir);
        return -1;
    }
    printf("图集: 共 %d 个省\n", ms->n);
    if (!mapset_has_nm(ms)) detect_duplicates(ms);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 按需加载（进省才开、离省卸载）                                        */
/*                                                                      */
/* 省份下标固定（槽位 == 省 id），卸载只关文件、保留身份，因此路由/转向里  */
/* 写进结果的 prov 下标始终有效。视口驱动的 mapset_set_view 每帧由渲染循环  */
/* 调用：把与视口（含边距）相交的省份打开、其余卸载。迭代函数跳过          */
/* !loaded，卸载的省份不会被画、也不会被查询命中。                        */
/* ------------------------------------------------------------------ */

static int bbox_overlap(const int32_t a[4], const int32_t b[4])
{
    return !(a[2] < b[0] || a[3] < b[1] || a[0] > b[2] || a[1] > b[3]);
}

/* 后台解码线程的"发布 / 派发 / worker"（定义见文件末尾 PBF 显示层节）。 */
static int  mapset_publish_display(MapSet *ms);
static void mapset_dispatch_display(MapSet *ms, int prov);
static void mapset_dispatch_nm_display(MapSet *ms, int prov);
static void dmap_worker(void *arg);

/* 按方向把视口扩成"后方少、前方多、侧向保底"的轴对齐 bbox。
 *
 * 尺度：用视口纬向跨度 dlat 当作"一屏地面距离"（与视口高度对应），
 * 方向分解成北/东两个分量后分别加到四条边上。这样"前方 1 屏"在任意
 * 航向下都表示同样的地面距离，而不是经度上被 cos(lat) 放大/缩小。
 * 无方向（dir<0 或 ahead<=0）时退回旧的对称边距语义。 */
void mapset_set_route_samples(MapSet *ms, const int32_t *latlon, int n)
{
    if (!ms) return;
    ms->route_n = 0;
    if (!latlon || n <= 0) return;
    if (n > MS_ROUTE_SAMPLES) n = MS_ROUTE_SAMPLES;
    memcpy(ms->route_samp, latlon, (size_t)n * 2 * sizeof(int32_t));
    ms->route_n = n;
}

void mapset_prefetch_bbox(const int32_t vb[4], const MapPrefetch *pf, int32_t out[4])
{
    double dlat = ((double)vb[2] - (double)vb[0]) * 1e-7;
    if (dlat <= 0.0) dlat = 1e-7;
    double midlat = ((double)vb[0] + (double)vb[2]) * 0.5e-7;
    double coslat = cos(midlat * M_PI / 180.0);
    if (coslat < 0.05) coslat = 0.05;          /* 极区保护：别把经度放大到无穷 */

    double mN, mS, mE, mW;
    if (pf && isfinite(pf->dir_deg) && pf->dir_deg >= 0.0 && pf->ahead > 0.0) {
        double rad = pf->dir_deg * M_PI / 180.0;
        double c = cos(rad), s = sin(rad);
        double a = pf->ahead, b = pf->behind, sd = pf->side;
        /* 北/南边：前进分量 + 后退分量 + 侧向分量在北向上的投影。
         * 侧向单位向量 = (东=cos, 北=-sin)，故北向投影是 |sin|。 */
        mN = dlat * (a * fmax(c, 0.0) + b * fmax(-c, 0.0) + sd * fabs(s));
        mS = dlat * (a * fmax(-c, 0.0) + b * fmax(c, 0.0) + sd * fabs(s));
        /* 东/西边：同上，但经度要除以 cos(lat) 才是同样的地面距离；
         * 侧向单位向量的东向投影是 |cos|。 */
        mE = dlat * (a * fmax(s, 0.0) + b * fmax(-s, 0.0) + sd * fabs(c)) / coslat;
        mW = dlat * (a * fmax(-s, 0.0) + b * fmax(s, 0.0) + sd * fabs(c)) / coslat;
    } else {
        double dlon = ((double)vb[3] - (double)vb[1]) * 1e-7;
        double sd = pf ? pf->side : 0.5;
        mN = mS = dlat * sd;
        mE = mW = dlon * sd;
    }

    /* 用 int64 中间量，避免缩到全球视野时 int32 溢出；再夹到合法经纬度。 */
    int64_t la0 = (int64_t)vb[0] - (int64_t)(mS * 1e7);
    int64_t lo0 = (int64_t)vb[1] - (int64_t)(mW * 1e7);
    int64_t la1 = (int64_t)vb[2] + (int64_t)(mN * 1e7);
    int64_t lo1 = (int64_t)vb[3] + (int64_t)(mE * 1e7);
    if (la0 < -900000000LL) la0 = -900000000LL;
    if (la1 >  900000000LL) la1 =  900000000LL;
    if (lo0 < -1800000000LL) lo0 = -1800000000LL;
    if (lo1 >  1800000000LL) lo1 =  1800000000LL;
    out[0] = (int32_t)la0;
    out[1] = (int32_t)lo0;
    out[2] = (int32_t)la1;
    out[3] = (int32_t)lo1;
}

/* 轻量判断：探针索引在展开视口覆盖的 Z14 tile 里是否至少有一条边。
 * 无探针返回 1（不改变旧 bbox 行为）。
 *
 * 设计原则（2026-12-13 修陕西↔四川/山西边角误判）：
 * bbox 相交本身就是"视口盖到了该省矩形范围"的强信号。探针只用于排除
 * "整省 tiles.bin 全空"的极端情况，不能对边角覆盖的省一票否决——边缘空
 * tile（省界山区/湖泊/无人区）非常常见，误排除的体验损失（该省不加载）
 * 远大于误放行的代价（多解一省几 MB 内存）。
 *
 * 因此扫描范围从"视口 clamp 后 tile"扩展为"向外再扩 2 圈 tile"（≈±0.02°），
 * 覆盖"视口边缘空 tile 旁边就是有数据 tile"的常见场景。 */
static int tiles_probe_view_has_data(const MapSrc *s, const int32_t eb[4])
{
    if (!s->has_tiles_probe || !s->tiles_probe.data ||
        s->tiles_probe.hdr.rec_count < 2) return 1;
    const uint8_t *td = s->tiles_probe.data;
    uint32_t minx = sk_get_u32(td + TF_EDGE_OFF);
    uint32_t miny = sk_get_u32(td + TF_EDGE_CNT);
    uint32_t nx   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_OFF);
    uint32_t ny   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_CNT);
    if (nx == 0 || ny == 0 ||
        (uint64_t)nx * ny > s->tiles_probe.hdr.rec_count - 2) return 1;

    double wxa, wya, wxb, wyb;
    sk_mercator((double)eb[0] / 1e7, (double)eb[1] / 1e7, &wxa, &wya);
    sk_mercator((double)eb[2] / 1e7, (double)eb[3] / 1e7, &wxb, &wyb);
    double Z = (double)(1u << SK_TILE_Z);
    int tx_lo = (int)(fmin(wxa, wxb) * Z);
    int tx_hi = (int)(fmax(wxa, wxb) * Z);
    int ty_lo = (int)(fmin(wya, wyb) * Z);
    int ty_hi = (int)(fmax(wya, wyb) * Z);

    /* 向外扩 2 圈 tile（≈±0.02°），覆盖边缘空 tile 旁边有数据的常见场景 */
    const int PAD = 2;
    tx_lo -= PAD; ty_lo -= PAD;
    tx_hi += PAD; ty_hi += PAD;

    /* clamp 到省 tile 网格范围 */
    if (tx_lo < (int)minx) tx_lo = (int)minx;
    if (ty_lo < (int)miny) ty_lo = (int)miny;
    if (tx_hi > (int)(minx + nx - 1)) tx_hi = (int)(minx + nx - 1);
    if (ty_hi > (int)(miny + ny - 1)) ty_hi = (int)(miny + ny - 1);

    for (int ty = ty_lo; ty <= ty_hi; ty++)
        for (int tx = tx_lo; tx <= tx_hi; tx++)
            if (tile_cnt_of(&s->tiles_probe, tx, ty) > 0) return 1;
    return 0;
}

/* routing_refs 的跨线程读：主线程 set_view 与算路线程的 pin/unpin 可能并发，
 * 普通 int 自增会丢更新（Android/ARM 上尤其危险），必须走同一把锁。 */
static int routing_pinned(MapSet *ms)
{
    if (!ms) return 0;
    if (!ms->routing_mtx) return ms->routing_refs > 0;
    sk_mutex_lock(ms->routing_mtx);
    int pinned = ms->routing_refs > 0;
    sk_mutex_unlock(ms->routing_mtx);
    return pinned;
}

void mapset_set_view(MapSet *ms, const int32_t vb[4])
{
    /* 旧语义：四周各扩 50%。保留给不关心方向的调用方（离屏、工具、单省演示）。 */
    MapPrefetch pf = { -1.0, 0.0, 0.5, 0.5 };
    mapset_set_view_prefetch(ms, vb, &pf);
}

void mapset_set_view_prefetch(MapSet *ms, const int32_t vb[4],
                              const MapPrefetch *pf)
{
    if (!ms || ms->n == 0) return;

    /* ---- 轨迹感知预取（2026-12-13）----
     * 记录当前视口中心（e7）到环形缓冲，拟合速度向量，
     * 按速度动态调整 ahead：速度越快，前方预取越远。
     * 速度计算：取最近 4 帧的质心位移 / 时间差。 */
    {
        int32_t c_lat = (int32_t)(((int64_t)vb[0] + vb[2]) / 2);
        int32_t c_lon = (int32_t)(((int64_t)vb[1] + vb[3]) / 2);
        uint64_t now = sk_now_ms();
        int idx = ms->traj_head;
        ms->traj_latlon[idx * 2]     = c_lat;
        ms->traj_latlon[idx * 2 + 1] = c_lon;
        ms->traj_ms[idx] = now;
        ms->traj_head = (ms->traj_head + 1) % MS_TRAJ_CAP;
        if (ms->traj_n < MS_TRAJ_CAP) ms->traj_n++;

        /* 从轨迹拟合速度，动态覆盖 pf->ahead */
        if (ms->traj_n >= 4 && pf) {
            int tail_start = (ms->traj_head - ms->traj_n + MS_TRAJ_CAP) % MS_TRAJ_CAP;
            int recent_start = (tail_start + ms->traj_n - 4 + MS_TRAJ_CAP) % MS_TRAJ_CAP;
            int first = recent_start;
            int last  = (recent_start + 3) % MS_TRAJ_CAP;
            int64_t dlat = (int64_t)ms->traj_latlon[last * 2] - (int64_t)ms->traj_latlon[first * 2];
            int64_t dlon = (int64_t)ms->traj_latlon[last * 2 + 1] - (int64_t)ms->traj_latlon[first * 2 + 1];
            uint64_t dt_ms = ms->traj_ms[last] - ms->traj_ms[first];
            if (dt_ms >= 200 && dt_ms < 5000) {
                double v_lat_deg_per_ms = (double)dlat / 1e7 / (double)dt_ms;
                double v_lon_deg_per_ms = (double)dlon / 1e7 / (double)dt_ms;
                double vb_dlat_deg = (vb[2] - vb[0]) * 1e-7;
                if (vb_dlat_deg < 0.001) vb_dlat_deg = 0.001;
                double v_screens_per_ms = fabs(v_lat_deg_per_ms) / vb_dlat_deg;
                /* 速度补偿：每 0.001 屏/ms 加 0.5 屏前方 */
                double speed_ahead = pf->ahead + v_screens_per_ms * 500.0;
                if (speed_ahead > 3.0) speed_ahead = 3.0;
                if (speed_ahead < 0.5) speed_ahead = 0.5;
                if (v_screens_per_ms > 0.0005) {
                    if (pf->dir_deg < 0.0 && (fabs(v_lat_deg_per_ms) > 1e-7 ||
                                              fabs(v_lon_deg_per_ms) > 1e-7)) {
                        double heading = atan2(v_lon_deg_per_ms, v_lat_deg_per_ms) * 180.0 / M_PI;
                        if (heading < 0) heading += 360.0;
                        MapPrefetch dyn_pf = *pf;
                        dyn_pf.dir_deg = heading;
                        dyn_pf.ahead = speed_ahead;
                        mapset_set_view_prefetch(ms, vb, &dyn_pf);
                        return;
                    }
                }
            }
        }
    }

    /* 一旦用户开始滚轮/拖动缩放，后续新进省的显示层改走后台线程。
     * 只置一次，之后即使交互态结束也保持异步，避免“松手后补一帧
     * 同步解压 8 个省 ⇒ 10 秒白屏”的老问题。 */
    if (ms->interacting) ms->async_display = 1;
    /* 把后台线程已解完的省挂上显示层。若本帧确实发布了一份结果，就
     * 不在同一帧继续派发下一省：用户可能看完这一省就关窗/拖走，立刻
     * 再启动一份几十 MB 解码只会制造“退出时还在解码”的尾巴。 */
    int published = mapset_publish_display(ms);
    /* 边距：无方向时等价于旧的"四周各扩 50%"；有方向时前方多读、后方少读。
     * 让即将滚入的相邻省/瓦片提前打开，也覆盖吸附/导航预览。 */
    int32_t eb[4];
    mapset_prefetch_bbox(vb, pf, eb);

    /* ---- 沿路线预取：把路线采样点的 bbox 合并进展开视口 ---- */
    if (ms->route_n > 0) {
        int32_t pad = (int32_t)(0.2 * 1e7);  /* 每个采样点周围 ±0.2° */
        for (int r = 0; r < ms->route_n; r++) {
            int32_t rlat = ms->route_samp[r * 2];
            int32_t rlon = ms->route_samp[r * 2 + 1];
            if (rlat - pad < eb[0]) eb[0] = rlat - pad;
            if (rlon - pad < eb[1]) eb[1] = rlon - pad;
            if (rlat + pad > eb[2]) eb[2] = rlat + pad;
            if (rlon + pad > eb[3]) eb[3] = rlon + pad;
        }
    }

    /* 记下展开视口：publish 在下一帧顶部要看"这省还在不在视口"来决定是否
     * 兑现推迟的卸载（放在循环之前，本帧的 dispatch/LRU 也用得到）。 */
    memcpy(ms->view_last, eb, sizeof(ms->view_last));

    for (int i = 0; i < ms->n; i++) {
        MapSrc *s = &ms->srcs[i];
        /* 自适应 tile：用 data_bbox（实际有边数据范围）替代省地理 bbox */
        const int32_t *use_bb = s->data_bbox_valid ? s->data_bbox : s->bbox;
        int ov = bbox_overlap(use_bb, eb);
        /* bbox 会嵌套重叠（京/津 ⊂ 冀），先用轻量 tiles.bin 探针排除
         * “bbox 盖到但视口内没有该省边”的省，别为空白区域解整省 routing。
         * ★ 2026-12-13 修：探针只在"bbox 大面积相交"时才排除——
         *   边角覆盖（重叠 < 20% 视口面积）时边缘空 tile 很常见（省界山区），
         *   误排除的体验损失远大于误放行的解码代价。 */
        if (ov && s->has_tiles_probe) {
            /* 计算 bbox 重叠面积占视口面积的比例 */
            double ov_lat0 = fmax(s->bbox[0], eb[0]);
            double ov_lat1 = fmin(s->bbox[2], eb[2]);
            double ov_lon0 = fmax(s->bbox[1], eb[1]);
            double ov_lon1 = fmin(s->bbox[3], eb[3]);
            double ov_area = (ov_lat1 - ov_lat0) * (ov_lon1 - ov_lon0);
            double vb_area = (double)(eb[2] - eb[0]) * (double)(eb[3] - eb[1]);
            double overlap_ratio = (vb_area > 0) ? ov_area / vb_area : 0;
            /* 重叠面积 < 15% 视口 = 边角覆盖，跳过探针直接放行 */
            if (overlap_ratio >= 0.15) {
                int has_data = tiles_probe_view_has_data(s, eb);
                if (!has_data) ov = 0;
            }
        }
        if (ov && !s->display_loaded) {
            /* 新进省的显示层：.nm 要解 nodes/edges（disp polyrefs 的下标空间），
             * 单省几百 ms~数秒。用户交互过之后交给后台 worker 解压，本帧先
             * 保留已就绪的省；未交互的首帧/离屏审计仍同步加载，保持基线。 */
            s->unload_pending = 0;
            if (ms->async_display && s->nm) {
                /* .nm 显示层：后台解压（nodes/edges/names/tiles），
                 * 主线程本帧先画已就绪的省。 */
                mapset_dispatch_nm_display(ms, i);
            } else if (!ms->interacting && src_load_display(s) == 0) {
                s->loaded = 1;
            }
        } else if (ov) {
            /* 视口回来了：取消上一帧记下的"待卸"（那时欠的是别人的账）。 */
            s->unload_pending = 0;
        } else if ((s->display_loaded || s->dmap_inflight) && !s->unload_pending &&
                   !routing_pinned(ms) && !ms->interacting && !ms->keep_loaded) {
            /* ★ display_loaded || dmap_inflight：PBF 异步省解码中 display_loaded=0
             * 但 dmap_inflight=1，此时视口离开也要记 unload_pending，否则 worker
             * 完成后 publish 检查 unload_pending=0 → 不补卸 → nodes 泄漏。 */
            /* ★ 只有真的卸掉了才改 loaded（2026-11-16）：解码在途时 src_unload
             *   返回 0，loaded 必须保持 1——文件确实还映射着，谎报 0 会让下一次
             *   视口进省重复 mmap 并拆掉 worker 依赖的 pin。推迟的账由
             *   mapset_publish_display 在解码结束时结算。
             * ★ P2：keep_loaded=1（高内存机器）时视口离开也不卸，省界来回
             *   拖动不再重复解压 nodes/edges/rev。 */
            if (src_unload(s)) s->loaded = 0;
        }
        /* PBF 显示层：视口进省 ⇒ 后台线程异步解码（见 dmap_worker）。
         * 不再在主线程同步解码（旧逻辑会阻塞渲染 0.6~4.4s）。解码完成前
         * 该省 has_features=0，渲染自然跳过（空白），就绪后下一帧经 publish
         * 挂上、立即显示——也就是"渐进式加载"，零卡顿。
         * ★ pbf_display_mode=1 的省走这条（含原本有 disp tile 的省——PBF
         * 显示层启用时一律由 PBF 提供显示层，不走下方 tile 同步加载；
         * 见 823 处对 !pbf_display_mode 的互斥条件）。 */
        if (ov && ms->pbf_dir[0] && s->pbf_display_mode && !published) {
            if (!s->dmap_from_pbf) {
                mapset_dispatch_display(ms, i);   /* 无任务在途才派发，异步 */
            } else {
                s->dmap_used = ++ms->dmap_clock;  /* 已就绪才刷新 LRU */
            }
        }

        /* 显示层分 tile：视口进省 ⇒ 按视口只加载相交 tile 并拼接进
         * areas/lines/polyrefs（同步、仅 mmap 视口内少量 tile，轻量不卡）。
         * 不进省（!ov）已由 src_unload 释放拼接缓冲。失败不致命：
         * 该省 has_features=0，本帧自然不画显示层。
         * ★ 互斥：pbf_display_mode=1（PBF 显示层启用）时不走 tile——否则同一省
         * 既异步解码 PBF 又同步加载 tile，双路写 s->areas/lines/has_features 会
         * 赛跑（实测 dmap_selftest 偶发 FAIL）。--pbf-display 语义即"用 PBF 不用
         * 预建显示层"，故 tile 路径在此被抑制。 */
        if (ov && s->display_loaded && s->has_disp_tiles && !s->pbf_display_mode) {
            src_load_disp_tiles(s, eb);
        }
    }

    /* publish 完成后连续派发：槽位刚释放，不等下一帧，避免视口缩小后
     * 多省排队但每帧只派一个导致部分省一直不加载。 */
    if (published) {
        for (int i = 0; i < ms->n; i++) {
            MapSrc *s = &ms->srcs[i];
            int ov = bbox_overlap(s->bbox, eb);
            if (ov && s->nm && !s->display_loaded && !s->dmap_inflight && !s->dmap_failed) {
                mapset_dispatch_nm_display(ms, i);
                break;
            }
        }
    }

    /* LRU 淘汰：驻留超上限时，把**不在视口内**且最久未用的省显示层丢掉。 */
    if (ms->pbf_dir[0] && ms->dmap_lru_cap > 0) {
        for (;;) {
            int live = 0;
            for (int i = 0; i < ms->n; i++)
                if (ms->srcs[i].dmap_from_pbf) live++;
            if (live <= ms->dmap_lru_cap) break;
            /* 找 LRU 且不在视口内的 */
            int victim = -1;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < ms->n; i++) {
                MapSrc *s = &ms->srcs[i];
                if (!s->dmap_from_pbf) continue;
                if (bbox_overlap(s->bbox, eb)) continue;   /* 视口内，不淘汰 */
                if (s->dmap_used < oldest) { oldest = s->dmap_used; victim = i; }
            }
            if (victim < 0) break;    /* 全在视口内 ⇒ 不淘汰 */
            MapSrc *s = &ms->srcs[victim];
            pbfmap_free(&s->dmap);
            memset(&s->lines, 0, sizeof(s->lines));
            memset(&s->areas, 0, sizeof(s->areas));
            memset(&s->polyrefs, 0, sizeof(s->polyrefs));
            s->has_features = 0;
            s->dmap_from_pbf = 0;
        }
    }
}

void mapset_ensure_display_loaded(MapSet *ms, int prov)
{
    if (!ms || prov < 0 || prov >= ms->n) return;
    MapSrc *s = &ms->srcs[prov];
    if (s->display_loaded) return;
    /* P1：交互期绝不在这里同步解压；调用方按“未就绪”降级即可。 */
    if (ms->interacting) return;
    if (src_load_display(s) == 0) s->loaded = 1;
}

void mapset_ensure_loaded(MapSet *ms, int prov)
{
    if (!ms || prov < 0 || prov >= ms->n) return;
    MapSrc *s = &ms->srcs[prov];
    /* 语义是“算路可用”：显示层 + rev/restrictions/lanes 全部补齐。
     * 只补显示层的是 mapset_ensure_display_loaded（供视口/coverage 使用）。 */
    if (src_load_routing_all(s) == 0) s->loaded = 1;
}

void mapset_routing_pin(MapSet *ms)
{
    if (!ms) return;
    if (!ms->routing_mtx) { ms->routing_refs++; return; }
    sk_mutex_lock(ms->routing_mtx);
    ms->routing_refs++;
    sk_mutex_unlock(ms->routing_mtx);
}

void mapset_routing_unpin(MapSet *ms)
{
    if (!ms) return;
    if (!ms->routing_mtx) {
        if (ms->routing_refs > 0) ms->routing_refs--;
        return;
    }
    sk_mutex_lock(ms->routing_mtx);
    if (ms->routing_refs > 0) ms->routing_refs--;
    sk_mutex_unlock(ms->routing_mtx);
}

void mapset_preload_all(MapSet *ms)
{
    if (!ms) return;
    /* 调用方必须已 mapset_routing_pin：worker 解压期间 UI 的 set_view
     * 不能把它们卸掉。这里只负责解压，不再自行改 pin。 */
    for (int i = 0; i < ms->n; i++) {
        MapSrc *s = &ms->srcs[i];
        /* 判据用 routing_loaded 而不是 loaded：显示层可能已由 set_view
         * 提前打开，loaded=1 但 rev/restrictions/lanes 还没补。 */
        if (!s->routing_loaded && src_load_routing_all(s) == 0)
            s->loaded = 1;
    }
    /* .nm 加载期没解 tiles/edgelist，重复省检测必须等这里全部就绪再做；
     * 目录图集在 mapset_load 已做过，这里重复调用结果相同（幂等）。 */
    detect_duplicates(ms);
}

/* ------------------------------------------------------------------ */
/* PBF 显示层：从 PBF 运行时解码 + LRU                                   */
/* ------------------------------------------------------------------ */

int mapset_enable_pbf_display(MapSet *ms, const char *pbf_dir, int lru_cap)
{
    if (!ms || !pbf_dir) return -1;
    if (!sk_is_dir(pbf_dir)) return -1;
    snprintf(ms->pbf_dir, sizeof(ms->pbf_dir), "%s", pbf_dir);
    ms->dmap_lru_cap = lru_cap > 0 ? lru_cap : 3;
    ms->dmap_clock = 0;
    /* 标记所有省走 PBF 显示层（src_open_files 据此不打开 nmbin 的
     * lines/areas/polyrefs）。已打开的省要重开一次才生效。 */
    for (int i = 0; i < ms->n; i++) {
        MapSrc *s = &ms->srcs[i];
        s->pbf_display_mode = 1;
        if (s->loaded) {
            /* 显示层（若有）是 disp tile 拼接或 PBF 解码的 hand-malloc 缓冲
             * （mapped=0），不由 nmbin_close 释放；置 0 等 PBF 解码接管。 */
            s->has_features = 0;
        }
    }
    /* 预热：立即起后台解码线程（线程空转直到派发任务）。省得首进省时才 spawn，
     * 让解码在视口进省的第一帧就已在途，进一步压低感知延迟。 */
    if (ms->dmap_mtx && !ms->dmap_worker_started) {
        for (int w = 0; w < MS_WORKER_CAP; w++)
            sk_thread_spawn(dmap_worker, ms);
        ms->dmap_worker_started = 1;
    }
    return 0;
}

int mapset_ensure_display(MapSet *ms, int prov)
{
    if (!ms || prov < 0 || prov >= ms->n) return -1;
    if (!ms->pbf_dir[0]) return -1;
    MapSrc *s = &ms->srcs[prov];
    if (s->dmap_from_pbf) return 0;      /* 已就绪 */
    /* nodes/edges 是 PBF 解码的下标空间；显示层就绪即可解码，不再要求
     * rev/restrictions/lanes 一起加载。 */
    if (!s->display_loaded && src_load_display(s) != 0) return -1;

    char pbf[4096];
    char nm[512];
    int k = snprintf(nm, sizeof(nm), "%s.osm.pbf", s->name);
    if (k <= 0 || (size_t)k >= sizeof(nm) ||
        sk_path_join(pbf, sizeof(pbf), ms->pbf_dir, nm) != 0) return -1;
    if (!sk_file_exists(pbf)) return -1;

    PbfMap m;
    if (pbfmap_decode(pbf, &s->nodes, &m, NULL, NULL) != 0) return -1;

    /* 接管缓冲：把 dmap 的三个 NMBinFile 挂到 src 上，渲染端零改动。
     * （内容与 nmbin 落盘文件逐字节相同，8 省实测。） */
    s->lines    = m.lines;
    s->areas    = m.areas;
    s->polyrefs = m.polyrefs;
    s->dmap     = m;
    s->dmap_from_pbf = 1;
    s->has_features = 1;
    s->dmap_used = ++ms->dmap_clock;
    return 0;
}

/* 取某省后台解码进度（0..100）。无在途/未启用时返回 0。
 * 读受 dmap_mtx 保护，与 worker 的进度回调串行，避免撕裂读。 */
int mapset_dmap_progress(const MapSet *ms, int prov)
{
    if (!ms || prov < 0 || prov >= ms->n) return 0;
    const MapSrc *s = &ms->srcs[prov];
    int p = 0;
    if (ms->dmap_mtx) {
        sk_mutex_lock(ms->dmap_mtx);
        p = s->dmap_progress;
        sk_mutex_unlock(ms->dmap_mtx);
    } else {
        p = s->dmap_progress;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* PBF 显示层：后台解码线程（消除同步解码对渲染的 0.6~4.4s 阻塞）       */
/* ------------------------------------------------------------------ */

/* 把 worker 已解完的省挂上显示层。只在主线程（set_view 顶部）调用。
 * 与 dmap_worker 通过 dmap_mtx 串行化，作业槽的读改写都在锁内完成。 */
static int mapset_publish_display(MapSet *ms)
{
    if (!ms->dmap_mtx) return 0;
    int any = 0;
    for (int q = 0; q < MS_WORKER_CAP; q++) {
        sk_mutex_lock(ms->dmap_mtx);
        if (!ms->job_done[q]) { sk_mutex_unlock(ms->dmap_mtx); continue; }

        int      p    = ms->job_done_prov[q];
        int      kind = ms->job_kind[q];
        PbfMap   res  = ms->job_result[q];
        MapSrc   nm;
        memset(&nm, 0, sizeof(nm));
        if (kind == DMAP_JOB_NM) nm = ms->job_nm[q];
        int      ok  = ms->job_ok[q];
        ms->job_done[q] = 0;
        ms->job_kind[q] = DMAP_JOB_NONE;
        memset(&ms->job_result[q], 0, sizeof(PbfMap));
        memset(&ms->job_nm[q], 0, sizeof(MapSrc));
        sk_mutex_unlock(ms->dmap_mtx);

    /* p 已在取槽时校验，此处仅为防御性守卫 */
    if (p < 0 || p >= ms->n) {
        if (kind == DMAP_JOB_NM) nm_display_parts_clear(&nm);
        return 1;
    }
    MapSrc *s = &ms->srcs[p];
    const int32_t *use_bb = s->data_bbox_valid ? s->data_bbox : s->bbox;
    s->dmap_inflight = 0;                          /* 解码结束，解除 pin */
    if (kind == DMAP_JOB_NM) {
        if (ok) {
            /* 产物是 nodes/edges/np/tiles/edgelist 五件套，直接挂到 src。
             * 显示层拼接缓冲仍由下一次 set_view 的 src_load_disp_tiles 生成。 */
            nm_display_parts_clear(s);
            s->nodes       = nm.nodes;
            s->edges       = nm.edges;
            s->np          = nm.np;
            s->tiles       = nm.tiles;
            s->edgelist    = nm.edgelist;
            s->has_tiles   = nm.has_tiles;
            s->display_loaded = 1;
            s->loaded      = 1;
            s->dmap_failed = 0;
            s->dmap_progress = 100;
            memset(&nm, 0, sizeof(nm));   /* 所有权已移交，不能重复 close */
        } else {
            s->dmap_failed = 1;
            nm_display_parts_clear(&nm);
        }
    } else if (ok) {
        s->lines    = res.lines;
        s->areas    = res.areas;
        s->polyrefs = res.polyrefs;
        s->dmap     = res;
        s->dmap_from_pbf = 1;
        s->has_features  = 1;
        s->dmap_progress = 100;     /* 完成 */
        s->dmap_used = ++ms->dmap_clock;
    } else {
        s->dmap_failed = 1;   /* 解码失败：不再重试，等重载（src_open_files 清标记） */
    }

    /* 结算推迟的卸载：解码期间视口离开了这省，src_unload 当时不敢 unmap
       （worker 正在读 nodes），只记了 unload_pending。现在解码结束、pin 已解除，
       补做这次卸载——否则该省的文件会一直映射到下次视口回来（假 loaded=0 时期
       更糟：直接重复 mmap）。
       用 ms->view_last 判断"还在不在视口"：publish 跑在 set_view 顶部，这里的
       view_last 是上一帧的展开视口。若这帧其实又滚回来了，最坏是多一次
       unload→下帧 src_open_files 重开，状态仍然一致（不会悬垂）。 */
    if (s->unload_pending && !bbox_overlap(use_bb, ms->view_last) &&
        !ms->keep_loaded) {
        s->unload_pending = 0;
        if (s->nm) {
            /* .nm routing 常驻，只结算显示层（理由见 mapset_set_view）。 */
            src_free_disp(s);
            s->has_features = 0;
        } else if (src_unload(s)) {
            s->loaded = 0;
        }
    }
        any = 1;
    }
    return any;
}

/* 派发一省去后台解码：仅当没有任务在途 / 待发布 / 已失败 / 已就绪时才派发。
 * 派发时置 dmap_inflight=1，让 src_unload 在解码期间保留 nodes 映射
 * （worker 要读 s->nodes 做节点下标查表）。 */
static void mapset_dispatch_display(MapSet *ms, int prov)
{
    if (prov < 0 || prov >= ms->n) return;
    if (!ms->dmap_mtx) { mapset_ensure_display(ms, prov); return; }  /* 无锁则退回同步 */
    MapSrc *s = &ms->srcs[prov];
    if (s->dmap_from_pbf || s->dmap_failed || s->dmap_inflight) return;

    sk_mutex_lock(ms->dmap_mtx);
    /* 找空闲槽位 */
    int slot = -1;
    for (int q = 0; q < MS_WORKER_CAP; q++) {
        if (ms->job_prov[q] < 0 && !ms->job_done[q]) { slot = q; break; }
    }
    if (slot < 0) { sk_mutex_unlock(ms->dmap_mtx); return; }
    ms->job_prov[slot] = prov;
    ms->job_kind[slot] = DMAP_JOB_PBF;
    s->dmap_inflight = 1;
    s->dmap_progress = 0;
    if (!ms->dmap_worker_started) {
        for (int w = 0; w < MS_WORKER_CAP; w++)
            sk_thread_spawn(dmap_worker, ms);
        ms->dmap_worker_started = 1;
    }
    sk_mutex_unlock(ms->dmap_mtx);
}

/* 派发一省 .nm 显示层到后台解压。与 PBF 解码共用单任务槽；
 * 已就绪/在途/失败则跳过。只在用户交互过（async_display=1）后调用。 */
static void mapset_dispatch_nm_display(MapSet *ms, int prov)
{
    if (prov < 0 || prov >= ms->n) return;
    if (!ms->dmap_mtx) return;
    MapSrc *s = &ms->srcs[prov];
    if (!s->nm || s->display_loaded || s->dmap_inflight || s->dmap_failed) return;

    sk_mutex_lock(ms->dmap_mtx);
    int slot = -1;
    for (int q = 0; q < MS_WORKER_CAP; q++) {
        if (ms->job_prov[q] < 0 && !ms->job_done[q]) { slot = q; break; }
    }
    if (slot < 0) { sk_mutex_unlock(ms->dmap_mtx); return; }
    ms->job_prov[slot] = prov;
    ms->job_kind[slot] = DMAP_JOB_NM;
    s->dmap_inflight = 1;
    s->dmap_progress = 0;
    if (!ms->dmap_worker_started) {
        for (int w = 0; w < MS_WORKER_CAP; w++)
            sk_thread_spawn(dmap_worker, ms);
        ms->dmap_worker_started = 1;
    }
    sk_mutex_unlock(ms->dmap_mtx);
}

/* 后台解码进度回调上下文：把 pbfmap_decode 回报的 frac 写到对应省的
 * dmap_progress（受 dmap_mtx 保护，与渲染端读取串行）。 */
typedef struct { MapSet *ms; int prov; } DmapCbCtx;

static void dmap_progress_cb(void *ud, double frac)
{
    DmapCbCtx *c = (DmapCbCtx *)ud;
    MapSet *ms = c->ms;
    MapSrc *s = &ms->srcs[c->prov];
    if (ms->dmap_mtx) sk_mutex_lock(ms->dmap_mtx);
    s->dmap_progress = (int)(frac * 100.0 + 0.5);
    if (ms->dmap_mtx) sk_mutex_unlock(ms->dmap_mtx);
}

/* 后台解码线程：轮询任务槽（无 condvar，解码本身 0.6~4.4s，4ms 轮询延迟可忽略），
 * 在锁外做耗时解码，完成后把结果放入 job_result 并置 job_done。pbfmap_decode
 * 仅用局部状态（Buf/StrPool/本地数组），无文件级可变全局 ⇒ 线程安全。
 *
 * ★ 解码带协作式中止钩子（dmap_abort_check → ms->dmap_quit）：mapset_free 置
 *   quit 后，解码在下一个 blob（毫秒级）内停下，而不是等整段跑完（大省 >10s）
 *   ——否则释放方只能"等满超时照样 free"，那是对 worker 正在读的数据做 UAF
 *   （2026-11-17 修：实测 117MB hebei 解码 >10s，dmap_selftest 判据 6 抓到
 *   +49.2MB 泄漏 + 悬空写）。 */
static int dmap_abort_check(void *ud)
{
    MapSet *ms = (MapSet *)ud;
    return ms->dmap_quit;      /* volatile 读：mapset_free 在另一线程置 1 */
}

static void dmap_worker(void *arg)
{
    MapSet *ms = (MapSet *)arg;
    for (;;) {
        sk_sleep_ms(4);
        sk_mutex_lock(ms->dmap_mtx);
        if (ms->dmap_quit) { sk_mutex_unlock(ms->dmap_mtx); break; }
        /* 找一个有任务、未完成、且未被其他 worker 认领的槽位 */
        int slot = -1, p = -1, kind = 0;
        for (int q = 0; q < MS_WORKER_CAP; q++) {
            if (ms->job_prov[q] >= 0 && !ms->job_done[q] && !ms->job_active[q]) {
                slot = q; p = ms->job_prov[q]; kind = ms->job_kind[q];
                ms->job_active[q] = 1;   /* 认领槽位，防止另一 worker 重复解码 */
                break;
            }
        }
        /* 锁内拷贝 worker 需要的省份身份字段；
         * 锁外只读这些局部值，避免主线程 src_close 释放 s->nm 后 UAF */
        int have = (slot >= 0);
        void *nm_handle = NULL;
        char  prov_name[128] = {0};
        NMBinFile *nodes_ref = NULL;
        NMBinFile *osm_ids_ref = NULL;
        if (have && p < ms->n) {
            MapSrc *s = &ms->srcs[p];
            nm_handle = s->nm;
            snprintf(prov_name, sizeof(prov_name), "%s", s->name);
            nodes_ref = &s->nodes;
            osm_ids_ref = &s->osm_ids;
        }
        sk_mutex_unlock(ms->dmap_mtx);
        if (!have) continue;

        int    ok = 0;
        PbfMap m; memset(&m, 0, sizeof(m));
        MapSrc nm; memset(&nm, 0, sizeof(nm));
        if (kind == DMAP_JOB_NM && nm_handle) {
            nm.nm = nm_handle;
            snprintf(nm.name, sizeof(nm.name), "%s", prov_name);
            ok = (src_load_display_nm(&nm, dmap_abort_check, ms) == 0);
            if (!ok) nm_display_parts_clear(&nm);
        } else if (kind == DMAP_JOB_PBF && nodes_ref && osm_ids_ref) {
            char pbf[4096], sk_[512];
            int k = snprintf(sk_, sizeof(sk_), "%s.osm.pbf", prov_name);
            if (k > 0 && (size_t)k < sizeof(sk_) &&
                sk_path_join(pbf, sizeof(pbf), ms->pbf_dir, sk_) == 0 &&
                sk_file_exists(pbf)) {
                DmapCbCtx cbctx = { ms, p };
                ok = (pbfmap_decode_ex(pbf, nodes_ref, osm_ids_ref, &m, dmap_progress_cb,
                                       &cbctx, dmap_abort_check, ms) == 0);
            }
        }

        sk_mutex_lock(ms->dmap_mtx);
        if (ms->dmap_quit) {
            pbfmap_free(&m);
            if (kind == DMAP_JOB_NM) nm_display_parts_clear(&nm);
            ms->job_prov[slot] = -1;
            ms->job_active[slot] = 0;
            sk_mutex_unlock(ms->dmap_mtx);
            break;
        }
        if (kind == DMAP_JOB_NM) ms->job_nm[slot] = nm;
        else                     ms->job_result[slot] = m;
        ms->job_kind[slot]      = kind;
        ms->job_ok[slot]        = ok;
        ms->job_done[slot]      = 1;
        ms->job_done_prov[slot] = p;
        ms->job_prov[slot]      = -1;
        ms->job_active[slot]    = 0;
        sk_mutex_unlock(ms->dmap_mtx);
    }
    /* 双 worker：每个 worker 退出时计数 +1，mapset_free 等计数 == MS_WORKER_CAP */
    sk_mutex_lock(ms->dmap_mtx);
    ms->dmap_stopped++;
    sk_mutex_unlock(ms->dmap_mtx);
}

int mapset_free(MapSet *ms)
{
    if (!ms) return 0;
    /* 先让 worker 退出，避免它读已释放的 srcs / nodes。detached 线程无法 join，
     * 故置 quit 后轮询 dmap_stopped：解码带协作式中止钩子，正常毫秒级就停；
     * 上限 ~10s 只是兜底——超时**不再继续释放**（宁可漏，不可悬），
     * 调用方拿到 -1 可稍后重试（再调一次本函数即可，worker 迟早会停）。 */
    if (ms->dmap_worker_started) {
        ms->dmap_quit = 1;
        /* 等所有 worker 退出（不是第一个）——双 worker 场景下，第一个退出后
         * 第二个可能还在 memfile_finish 里 __atomic_add_fetch，提前释放会 UAF + 泄漏。
         * NM 解压已有 abort 钩子（步骤间检查），单步最多一个 nodes/edges zstd
         * 解压（大省 ~5-10s），给 30s 兜底足够。 */
        for (int i = 0; i < 6000 && ms->dmap_stopped < MS_WORKER_CAP; i++)
            sk_sleep_ms(5);
        if (ms->dmap_stopped < MS_WORKER_CAP) return -1;
    }
    if (ms->dmap_mtx) {
        /* ★ 2026-11-16 修泄漏：worker 可能已经解完并放进 job_result，但主线程
         * 还没轮到 publish（set_view 没再被调用就退出）——这份产物同样没人管。
         * 锁已可安全获取（worker 已 stopped），直接按所有者释放。 */
        for (int q = 0; q < MS_WORKER_CAP; q++) {
            pbfmap_free(&ms->job_result[q]);
            nm_display_parts_clear(&ms->job_nm[q]);
        }
        sk_mutex_destroy(ms->dmap_mtx);
        ms->dmap_mtx = NULL;
    }
    if (ms->routing_mtx) {
        sk_mutex_destroy(ms->routing_mtx);
        ms->routing_mtx = NULL;
    }
    for (int i = 0; i < ms->n; i++)
        src_close(&ms->srcs[i]);
    free(ms->srcs);
    free(ms->addr_img);
    memset(ms, 0, sizeof(*ms));
    return 0;
}

/* ------------------------------------------------------------------ */
/* 内嵌地名库（.nm 第 4 段 address）                                      */
/*                                                                      */
/* 各省 .nm 的 address 段是 places_auto.db 同 schema 的省 bbox 子库，     */
/* id 保持全国库全局唯一 ⇒ 合并 = INSERT OR IGNORE（省界边际重叠天然去重）。*/
/* 2026-12-07：.nm 由此自包含——分发包不带 sidecar 也有地名/搜索/告警。     */
/* ------------------------------------------------------------------ */

/* 与 tools/places_build.c kSchema 一致（含 label_nearest_admin 依赖的索引） */
static const char *k_addr_schema =
    "CREATE TABLE IF NOT EXISTS place(  id     INTEGER PRIMARY KEY,"
    "                     name   TEXT    NOT NULL,"
    "                     lat    REAL    NOT NULL,"
    "                     lon    REAL    NOT NULL,"
    "                     kind   INTEGER NOT NULL,"
    "                     weight INTEGER NOT NULL,"
    "                     sub    INTEGER NOT NULL DEFAULT 0);"
    "CREATE TABLE IF NOT EXISTS gram(   gram     TEXT    NOT NULL,"
    "                     place_id INTEGER NOT NULL,"
    "                     PRIMARY KEY(gram, place_id)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS alarm(  id     INTEGER PRIMARY KEY,"
    "                     lat    REAL    NOT NULL,"
    "                     lon    REAL    NOT NULL,"
    "                     type   INTEGER NOT NULL,"
    "                     maxspeed_kmh INTEGER NOT NULL DEFAULT 0,"
    "                     direction    INTEGER NOT NULL DEFAULT 0);"
    "CREATE INDEX IF NOT EXISTS place_latlon ON place(lat,lon);"
    "CREATE INDEX IF NOT EXISTS alarm_latlon ON alarm(lat,lon);";

/* 懒合并：全部已加载省的 address 子库 → 一份全国镜像（sqlite 文件字节）。
 * 失败返回 NULL（镜像字段保持 NULL，下次重试）。
 * ★ lazy address：逐省 nm_address_load() → ATTACH → INSERT → DETACH，子库
 *   内存只活一个省；sidecar 存在时 mapset_addr_image() 根本不会被调用，也就
 *   不会解压任何 address 段。 */
static const uint8_t *addr_build_image(MapSet *ms)
{
    sqlite3 *db = NULL;
    int rc = sqlite3_open(":memory:", &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "图集: 内嵌地名库合并失败: %s\n", db ? sqlite3_errmsg(db) : "?");
        if (db) sqlite3_close(db);
        return NULL;
    }
    sqlite3_exec(db, "PRAGMA journal_mode=OFF", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA synchronous=OFF", NULL, NULL, NULL);

    char *err = NULL;
    if (sqlite3_exec(db, "BEGIN", NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "图集: 内嵌地名库 BEGIN 失败: %s\n", err ? err : "?");
        sqlite3_free(err);
        sqlite3_close(db);
        return NULL;
    }
    if (sqlite3_exec(db, k_addr_schema, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "图集: 内嵌地名库建表失败: %s\n", err ? err : "?");
        sqlite3_free(err);
        sqlite3_close(db);
        return NULL;
    }

    int n_sub = 0;
    for (int i = 0; i < ms->n; i++) {
        MapSrc *s = &ms->srcs[i];
        if (!s->nm) continue;

        NmFile nf;
        if (nm_address_load(s->nm, "places.db", &nf) != 0) continue;
        if (!nf.data || nf.size == 0) {
            nmfile_release(&nf);
            continue;
        }

        /* 子库镜像挂成只读 schema p（buffer 交 sqlite 持有）。
         * ★ deserialize 只能落在已 ATTACH 的 schema 上——先挂个 :memory:
         *   占位再替换，否则直接踩空（实测段错误）。 */
        const sqlite3_int64 sub_sz = (sqlite3_int64)nf.size;
        uint8_t *copy = sqlite3_malloc64(nf.size);
        if (!copy) {
            nmfile_release(&nf);
            continue;
        }
        memcpy(copy, nf.data, nf.size);
        nmfile_release(&nf);       /* 解压块只活到拷贝完成 */

        if (sqlite3_exec(db, "ATTACH ':memory:' AS p;", NULL, NULL, NULL) != SQLITE_OK) {
            sqlite3_free(copy);
            fprintf(stderr, "图集: ATTACH p 失败（跳过 %s 子库）\n", s->name);
            continue;
        }
        if (sqlite3_deserialize(db, "p", copy, sub_sz, sub_sz,
                                SQLITE_DESERIALIZE_FREEONCLOSE |
                                SQLITE_DESERIALIZE_READONLY) != SQLITE_OK) {
            sqlite3_free(copy);
            sqlite3_exec(db, "DETACH p", NULL, NULL, NULL);
            fprintf(stderr, "图集: %s 的内嵌子库镜像坏（跳过）\n", s->name);
            continue;
        }

        /* schema 一致 + id 全局唯一 ⇒ 三表直接 INSERT OR IGNORE */
        const char *ins_sql[3] = {
            "INSERT OR IGNORE INTO main.place SELECT * FROM p.place;",
            "INSERT OR IGNORE INTO main.gram  SELECT * FROM p.gram;",
            "INSERT OR IGNORE INTO main.alarm SELECT * FROM p.alarm;",
        };
        for (int t = 0; t < 3; t++) {
            if (sqlite3_exec(db, ins_sql[t], NULL, NULL, &err) != SQLITE_OK) {
                fprintf(stderr, "图集: 内嵌地名库并入失败（%s.%s）: %s\n",
                        s->name, t == 0 ? "place" : t == 1 ? "gram" : "alarm",
                        err ? err : "?");
                sqlite3_free(err);
                err = NULL;
            }
        }
        /* DETACH 同时关闭 p；FREEONCLOSE 释放 copy，峰值只保留一个子库。 */
        sqlite3_exec(db, "DETACH p", NULL, NULL, NULL);
        n_sub++;
    }

    if (sqlite3_exec(db, "COMMIT", NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "图集: 内嵌地名库 COMMIT 失败: %s\n", err ? err : "?");
        sqlite3_free(err);
        sqlite3_close(db);
        return NULL;
    }
    if (n_sub == 0) {
        sqlite3_close(db);
        return NULL;
    }

    /* 序列化成完整文件镜像（各消费端各自 deserialize 出独立连接，
     * 与 sidecar 的「标注+搜索双连接」约定一致） */
    sqlite3_int64 img_sz = 0;
    uint8_t *img = NULL;
    {
        unsigned char *ser = sqlite3_serialize(db, "main", &img_sz, 0);
        sqlite3_close(db);
        if (!ser || img_sz <= 0 || img_sz > 0xFFFFFFFFu) {
            if (ser) sqlite3_free(ser);
            fprintf(stderr, "图集: 内嵌地名库序列化失败\n");
            return NULL;
        }
        img = malloc((size_t)img_sz);
        if (!img) { sqlite3_free(ser); return NULL; }
        memcpy(img, ser, (size_t)img_sz);
        sqlite3_free(ser);
    }
    ms->addr_img = img;
    ms->addr_img_len = (uint32_t)img_sz;
    printf("图集: 内嵌地名库镜像 %u 字节（%d 个省子库合并）\n",
           ms->addr_img_len, n_sub);
    return img;
}

const uint8_t *mapset_addr_image(MapSet *ms, uint32_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!ms) return NULL;
    if (!ms->addr_img && addr_build_image(ms) == NULL) return NULL;
    if (out_len) *out_len = ms->addr_img_len;
    return ms->addr_img;
}

void *mapset_addr_open_image(const uint8_t *img, uint32_t len)
{
    return (void *)sk_sqlite_open_mem(img, len);
}

void mapset_totals(const MapSet *ms, uint64_t *nodes, uint64_t *edges)
{
    uint64_t n = 0, e = 0;
    for (int i = 0; i < ms->n; i++) {
        /* .nm lazy 下 loaded=0 时 hdr 也已经在元数据阶段读好；状态栏不应
         * 因为“还没进过该省”显示 0 边。 */
        n += ms->srcs[i].nodes.hdr.rec_count;
        e += ms->srcs[i].edges.hdr.rec_count;
    }
    if (nodes) *nodes = n;
    if (edges) *edges = e;
}

const char *mapset_edge_lanes(const MapSet *ms, int prov, uint32_t edge)
{
    if (!ms || prov < 0 || prov >= ms->n) return NULL;
    const MapSrc *s = &ms->srcs[prov];
    if (!s->routing_loaded || !s->has_lanes || !s->lnp.ready || !s->lanes.data) return NULL;
    if ((uint64_t)edge >= s->lanes.hdr.rec_count) return NULL;
    uint32_t sid = sk_get_u32(s->lanes.data + (size_t)edge * 4);
    if (sid == 0 || sid >= s->lnp.n) return NULL;      /* 0 = 无车道信息；n 是含 id0 的计数 */
    return s->lnp.blob + s->lnp.off[sid];
}

/* 只读 tiles.bin 目录，返回 (tx,ty) 的边条数；0 = 该格没边/格子在索引外。 */
static uint32_t tile_cnt_of(const NMBinFile *t, int tx, int ty)
{
    if (!t || !t->data || t->hdr.rec_count < 2) return 0;
    const uint8_t *td = t->data;
    uint32_t minx = sk_get_u32(td + TF_EDGE_OFF);
    uint32_t miny = sk_get_u32(td + TF_EDGE_CNT);
    uint32_t nx   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_OFF);
    uint32_t ny   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_CNT);
    if (nx == 0 || ny == 0 ||
        tx < (int)minx || ty < (int)miny ||
        tx >= (int)(minx + nx) || ty >= (int)(miny + ny))
        return 0;
    if ((uint64_t)nx * ny > t->hdr.rec_count - 2) return 0;
    size_t k = ((size_t)(ty - (int)miny) * nx) + (tx - (int)minx);
    return sk_get_u32(td + (2 + k) * SK_TILE_REC_BYTES + TF_EDGE_CNT);
}

int mapset_prov_tile_state(const MapSet *ms, int prov, int tx, int ty)
{
    if (!ms || prov < 0 || prov >= ms->n) return -1;
    const MapSrc *s = &ms->srcs[prov];
    const NMBinFile *t = NULL;
    if (s->has_tiles_probe && s->tiles_probe.data) t = &s->tiles_probe;
    else if (s->has_tiles && s->tiles.data) t = &s->tiles;
    if (!t || t->hdr.rec_count < 2) return -1;
    return tile_cnt_of(t, tx, ty) > 0 ? 1 : 0;
}

/* 按 tile 跨省查询。tiles.bin 的 payload 布局见 binfmt.h：
 * rec0={minx,miny}，rec1={nx,ny}，其后每 tile 一条 {edge_off, edge_cnt}，
 * edge_off 指向 edgelist.bin（{node_idx, edge_idx} 对，按 tile 排序）。 */
int mapset_query_tile(const MapSet *ms, int tx, int ty, MapsetTileFn fn, void *ud)
{
    if (!ms || !fn) return 0;
    int total = 0;
    for (int i = 0; i < ms->n; i++) {
        const MapSrc *s = &ms->srcs[i];
        if (!s->display_loaded || !s->has_tiles || s->tiles.hdr.rec_count < 2 ||
            !s->tiles.data) continue;

        const uint8_t *td = s->tiles.data;
        uint32_t minx = sk_get_u32(td + TF_EDGE_OFF);
        uint32_t miny = sk_get_u32(td + TF_EDGE_CNT);
        uint32_t nx   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_OFF);
        uint32_t ny   = sk_get_u32(td + SK_TILE_REC_BYTES + TF_EDGE_CNT);
        if (tx < (int)minx || ty < (int)miny ||
            tx >= (int)(minx + nx) || ty >= (int)(miny + ny))
            continue;                       /* 该省没这片 */

        size_t t = ((size_t)(ty - miny) * nx) + (tx - minx);
        uint64_t ntile_dir = s->tiles.hdr.rec_count - 2;
        if ((uint64_t)nx * ny > ntile_dir) continue;
        const uint8_t *dir = td + (2 + t) * SK_TILE_REC_BYTES;
        uint32_t off = sk_get_u32(dir + TF_EDGE_OFF);
        uint32_t cnt = sk_get_u32(dir + TF_EDGE_CNT);

        uint64_t ne = s->edgelist.hdr.rec_count;
        for (uint32_t k = 0; k < cnt; k++) {
            uint64_t pos = (uint64_t)off + k;
            if (pos >= ne) break;
            uint32_t from, eidx;
            if (!xl_entry(s, pos, &from, &eidx)) continue;
            fn(s, from, eidx, ud);
            total++;
        }
    }
    return total;
}
