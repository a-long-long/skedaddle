/* skedaddle_nm_pack —— 把 products/graph/<省>/ 目录打包成单文件 <省>.nm
 *
 * 背景（PLAN.md §50 之后的新工作，2026-12-06）：
 *   现在一个省是几十个文件（nodes.bin / edges.bin / t_X_Y.areas ...），
 *   Windows 上同时 mmap 几百个文件会撞 168 句柄上限（PROGRESS 已踩过）。
 *   打包成单文件后：一个省 = 一个 mmap 句柄；分发只需拷 1 个文件；
 *   zstd 压缩后磁盘占用约 30%（325MB → 98MB）。
 *
 * v3 格式（2026-12-07 对照 OBF 排缺陷后修订，见 PROGRESS §二十三）：
 *
 *   ┌─ NM Header（128 字节）───────────────────────────┐
 *   │ magic   "NMAP"          4 字节                    │
 *   │ version  uint32 = 3     4 字节                    │
 *   │ nsec    uint32          section 个数               │
 *   │ bbox_w/e/s/n int32 e7  16 字节                    │
 *   │ crc32   uint32 @28 —— header 前 128B 的 CRC
 *   │        （计算时 crc 字段置 0；OBF 式打开即校验）    │
 *   │ reserved 96 字节                                        │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section 目录表（nsec × 32 字节）────────────────┐
 *   │ name[24]  char    section 名（NUL 终止）           │
 *   │ offset    uint32   段内头（nfiles）起始，文件头算起 │
 *   │ size      uint32   含内部头的整段字节数             │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section（内部布局，三段相同）───────────────────┐
 *   │ nfiles  uint32                                    │
 *   │ TOC nfiles × 12B: path_off u32 + raw_sz u32
 *   │                   + zstd_sz u32                   │
 *   │   zstd_sz==0         空文件（不占数据）            │
 *   │   zstd_sz==0xFFFFFFFF 未压缩存原文（raw_sz 字节）  │
 *   │   其它               zstd 帧（边界显式可寻，不再   │
 *   │                     让读取端 findFrame 猜）        │
 *   │ 文件名池（NUL 终止拼接，对齐 4）                   │
 *   │ 数据区：按 TOC 顺序拼接的 zstd 帧或原文            │
 *   └──────────────────────────────────────────────────┘
 *
 * 缺陷修订对照（v2 → v3）：
 *   - TOC 补 zstd_sz：读取端不再扫描猜帧边界；损坏数据不再被静默当原文复制
 *   - 目录表 offset/size 指向真实段头（v2 回写的是 zstd 数据起点，读取端只能顺序猜）
 *   - header 加 CRC32
 *   - 不再二次 slurp 全部文件（v2 为拿 size 把几 GB 重读一遍）
 *   - 默认压缩级别 19→9（耗时数量级差，压缩率差 <2%），--level 可调
 *   - .gz/.zst/.zstd 文件不再二次压缩（chunks.json.gz 双重压缩纯浪费）
 *   - ftell 超 4GB 明确报错（uint32 offset 格式上限，全国级打包会撞）
 *
 * 用法：
 *   skedaddle_nm_pack --in=products/graph/beijing --out=products/maps/beijing.nm
 *   skedaddle_nm_pack --in=... --list         # 只打印将要打包哪些文件
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <zstd.h>

#include "../src/map/nm_crc32.h"

#define NM_MAGIC   0x4E4D4150u   /* "NMAP" */
#define NM_VERSION 3u
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u     /* name[24] + offset(4) + size(4) */
#define NM_TOC_ENT       12u     /* path_off(4) + raw_sz(4) + zstd_sz(4) */
#define NM_RAW_FLAG      0xFFFFFFFFu

typedef struct {
    char     name[24];
    uint32_t offset;
    uint32_t size;
} NmSection;

/* TOC 条目（写数据时收集，最后统一回写，避免二次 slurp） */
typedef struct {
    uint32_t path_off;
    uint32_t raw_sz;
    uint32_t zstd_sz;
} NmTocEnt;

/* 递归收集目录下所有文件（平铺，记录相对路径） */
typedef struct {
    char   **paths;      /* 相对路径，如 "nodes.bin" 或 "t_5_0.areas" */
    size_t  *sizes;
    size_t   n, cap;
} FileList;

static int fl_push(FileList *fl, const char *rel, uint32_t sz)
{
    if (fl->n == fl->cap) {
        size_t ncap = fl->cap ? fl->cap * 2 : 64;
        char **np = realloc(fl->paths, ncap * sizeof(char *));
        if (!np) return -1;
        fl->paths = np;
        size_t *ns = realloc(fl->sizes, ncap * sizeof(size_t));
        if (!ns) return -1;
        fl->sizes = ns;
        fl->cap = ncap;
    }
    fl->paths[fl->n] = malloc(strlen(rel) + 1);
    if (!fl->paths[fl->n]) return -1;
    strcpy(fl->paths[fl->n], rel);
    fl->sizes[fl->n] = sz;
    fl->n++;
    return 0;
}

static int walk_dir(const char *root, const char *sub, FileList *fl)
{
    char dir[4096];
    if (sub[0])
        snprintf(dir, sizeof(dir), "%s/%s", root, sub);
    else
        snprintf(dir, sizeof(dir), "%s", root);

    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        char rel[4096];
        if (sub[0])
            snprintf(rel, sizeof(rel), "%s/%s", sub, e->d_name);
        else
            snprintf(rel, sizeof(rel), "%s", e->d_name);
        if (S_ISDIR(st.st_mode)) {
            if (walk_dir(root, rel, fl) != 0) { rc = -1; break; }
        } else if (S_ISREG(st.st_mode)) {
            if (fl_push(fl, rel, (uint32_t)st.st_size) != 0) { rc = -1; break; }
        }
    }
    closedir(d);
    return rc;
}

/* 按前缀分 section
 *   routing（热）：nodes/edges/rev/lanes/restrictions —— 算路随机读
 *   disp（冷）  ：t_X_Y.* + areas/lines/polyrefs/names/tiles/edgelist/chunks/disp.idx/manifest
 *   contour    ：文件名含 contour 的等高线
 */
static const char *section_of(const char *rel)
{
    /* 等高线 */
    if (strstr(rel, "contour") != NULL) return "contour";

    /* 显示层 tile */
    if (strncmp(rel, "t_", 2) == 0) return "disp";

    /* 显示层非 tile 数据。注意：edgelist.bin 是渲染用（按 tile 排序的边显示层），
     * 不是算路用——归 disp 压缩 */
    static const char *disp_files[] = {
        "areas.bin", "lines.bin", "polyrefs.bin", "names.bin",
        "tiles.bin", "edgelist.bin", "chunks.json", "chunks.json.gz",
        "disp.idx", "manifest.txt",
    };
    for (size_t i = 0; i < sizeof(disp_files)/sizeof(disp_files[0]); i++) {
        if (strcmp(rel, disp_files[i]) == 0) return "disp";
    }

    /* 其他全部归 routing（nodes/edges/rev/lanes/restrictions/lane_names） */
    return "routing";
}

/* 读整个文件到 malloc buffer。返回 malloc 指针（调用方 free），
 * *out_sz 拿到实际读到的字节数；失败返回 NULL。 */
static uint8_t *slurp(const char *path, uint32_t *out_sz)
{
    FILE *df = fopen(path, "rb");
    if (!df) return NULL;
    fseek(df, 0, SEEK_END);
    long fsz = ftell(df);
    fseek(df, 0, SEEK_SET);
    if (fsz < 0) { fclose(df); return NULL; }
    uint8_t *buf = malloc((size_t)fsz ? (size_t)fsz : 1);
    if (!buf) { fclose(df); return NULL; }
    uint32_t got = 0;
    while (got < (uint32_t)fsz) {
        size_t r = fread(buf + got, 1, (size_t)fsz - got, df);
        if (r == 0) break;
        got += (uint32_t)r;
    }
    fclose(df);
    /* 读不满（IO 错误）按失败处理——v2 会静默少读写出错位数据 */
    if (got != (uint32_t)fsz) { free(buf); return NULL; }
    *out_sz = got;
    return buf;
}

/* 从 manifest.txt 解析 "bbox_e7 s w n e" 一行。找不到返回 -1。 */
static int parse_bbox(const char *dir, int32_t *s, int32_t *w, int32_t *n, int32_t *e)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/manifest.txt", dir);
    FILE *mf = fopen(path, "r");
    if (!mf) return -1;
    char line[1024];
    int rc = -1;
    while (fgets(line, sizeof(line), mf)) {
        if (strncmp(line, "bbox_e7", 7) == 0) {
            int32_t a, b, c, d;
            if (sscanf(line + 7, "%d %d %d %d", &a, &b, &c, &d) == 4) {
                *s = a; *w = b; *n = c; *e = d;
                rc = 0;
            }
            break;
        }
    }
    fclose(mf);
    return rc;
}

/* 已压缩文件不再二次压缩（chunks.json.gz 双重压缩纯浪费 CPU 和体积） */
static int already_compressed(const char *rel)
{
    static const char *sfx[] = { ".gz", ".zst", ".zstd", ".xz", ".zip" };
    for (size_t i = 0; i < sizeof(sfx)/sizeof(sfx[0]); i++) {
        size_t L = strlen(rel), S = strlen(sfx[i]);
        if (L > S && strcasecmp(rel + L - S, sfx[i]) == 0) return 1;
    }
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    const char *const *sa = a, *const *sb = b;
    return strcmp(*sa, *sb);
}

/* fwrite + 出错即崩（半截 .nm 比报错更糟） */
static int wbuf(FILE *f, const void *p, size_t n)
{
    return fwrite(p, 1, n, f) == n ? 0 : -1;
}

/* 4GB 上限检查：uint32 offset 格式，超了必须明确报错而不是静默截断 */
static int over_4g(FILE *f, const char *what)
{
    long pos = ftell(f);
    if (pos > (long)0xFFFFFFF0u) {
        fprintf(stderr, "ERROR: %s 已超 4GB（.nm v3 为 uint32 偏移，单省打包上限），"
                        "全国级数据请按省拆分\n", what);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    int list_only = 0;
    int level = 9;   /* v3 默认 9：与 19 相比压缩率差 <2%，耗时差一个数量级 */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t L = strlen(a);
        if (L >= 6 && a[0]=='-' && a[1]=='-' && a[2]=='i' && a[3]=='n' && a[4]=='=') {
            in = a + 5;
        } else if (L >= 7 && a[0]=='-' && a[1]=='-' && a[2]=='o' && a[3]=='u' && a[4]=='t' && a[5]=='=') {
            out = a + 6;
        } else if (strcmp(a, "--list") == 0) {
            list_only = 1;
        } else if (L > 9 && strncmp(a, "--level=", 8) == 0) {
            level = atoi(a + 8);
            if (level < 1) level = 1;
            if (level > 19) level = 19;
        }
    }
    if (!in || (!out && !list_only)) {
        fprintf(stderr, "用法: %s --in=<省目录> --out=<输出.nm> [--list] [--level=1..19]\n", argv[0]);
        return 1;
    }

    FileList fl = {0};
    if (walk_dir(in, "", &fl) != 0) {
        fprintf(stderr, "ERROR: 扫描目录失败 %s\n", in);
        return 1;
    }
    if (fl.n == 0) {
        fprintf(stderr, "ERROR: 目录是空的 %s\n", in);
        return 1;
    }

    /* 按名字排序，让输出可复现 */
    qsort(fl.paths, fl.n, sizeof(char *), cmp_str);

    /* 分 section 统计 */
    uint32_t sz_route = 0, sz_disp = 0, sz_contour = 0;
    uint32_t n_route = 0, n_disp = 0, n_contour = 0;
    for (size_t i = 0; i < fl.n; i++) {
        const char *sec = section_of(fl.paths[i]);
        if (strcmp(sec, "disp") == 0)      { sz_disp += (uint32_t)fl.sizes[i]; n_disp++; }
        else if (strcmp(sec, "contour")==0){ sz_contour += (uint32_t)fl.sizes[i]; n_contour++; }
        else                               { sz_route += (uint32_t)fl.sizes[i]; n_route++; }
    }

    printf("=== nm_pack ===\n");
    printf("输入目录: %s（zstd level %d）\n", in, level);
    printf("  routing : %u 文件, %u 字节\n", n_route, sz_route);
    printf("  disp    : %u 文件, %u 字节\n", n_disp, sz_disp);
    printf("  contour : %u 文件, %u 字节\n", n_contour, sz_contour);
    printf("  合计    : %zu 文件\n", fl.n);

    if (list_only) {
        for (size_t i = 0; i < fl.n; i++)
            printf("    [%s] %s  %zu 字节\n",
                   section_of(fl.paths[i]), fl.paths[i], fl.sizes[i]);
        return 0;
    }

    /* 写文件 */
    FILE *f = fopen(out, "wb");
    if (!f) { perror("fopen"); return 1; }

    /* 3 个 section（顺序固定） */
    NmSection sec[3];
    memset(sec, 0, sizeof(sec));
    strcpy(sec[0].name, "routing");
    strcpy(sec[1].name, "disp");
    strcpy(sec[2].name, "contour");

    /* section 内头起始偏移 = header + 目录表 */
    for (int i = 0; i < 3; i++) sec[i].offset = 0;

    /* 写 header（v3：bbox 从 manifest 读 + CRC32） */
    uint8_t hdr[NM_HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint32_t magic = NM_MAGIC;
    uint32_t ver   = NM_VERSION;
    uint32_t nsec  = 3;
    memcpy(hdr + 0, &magic, 4);
    memcpy(hdr + 4, &ver,   4);
    memcpy(hdr + 8, &nsec,  4);
    int32_t bb_s = 0, bb_w = 0, bb_n = 0, bb_e = 0;
    if (parse_bbox(in, &bb_s, &bb_w, &bb_n, &bb_e) == 0) {
        memcpy(hdr + 12, &bb_w, 4);   /* offset 12-27: w,e,s,n */
        memcpy(hdr + 16, &bb_e, 4);
        memcpy(hdr + 20, &bb_s, 4);
        memcpy(hdr + 24, &bb_n, 4);
        printf("bbox: s=%d w=%d n=%d e=%d\n", bb_s, bb_w, bb_n, bb_e);
    } else {
        printf("WARN: 无法解析 manifest bbox_e7，bbox 留空\n");
    }
    /* CRC32：crc 字段（28..32）置 0 后对整个 header 计算 */
    uint32_t crc = nm_crc32(hdr, NM_HEADER_SIZE);
    memcpy(hdr + 28, &crc, 4);
    if (wbuf(f, hdr, sizeof(hdr)) != 0) goto write_fail;

    /* 写目录表（offset/size 先 0，写完回写） */
    for (int i = 0; i < 3; i++) {
        if (wbuf(f, &sec[i], NM_SECTION_HDR) != 0) goto write_fail;
    }

    /* 逐 section 写（单遍：数据边写边收集 TOC，写完统一回写） */
    for (int s = 0; s < 3; s++) {
        const char *want = sec[s].name;

        uint32_t nfiles = 0;
        for (size_t i = 0; i < fl.n; i++)
            if (strcmp(section_of(fl.paths[i]), want) == 0) nfiles++;

        NmTocEnt *ent = calloc(nfiles ? nfiles : 1, sizeof(NmTocEnt));
        if (!ent) { fprintf(stderr, "ERROR: OOM\n"); goto write_fail; }

        /* 目录表 offset = 段内头（nfiles）位置，size 含内部头 */
        long sec_off = ftell(f);

        /* 文件名池 path_off 预分配（与数据顺序一致） */
        uint32_t name_off = 0, idx = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            ent[idx].path_off = name_off;
            name_off += (uint32_t)strlen(fl.paths[i]) + 1;
            idx++;
        }

        /* nfiles + TOC 占位 */
        if (wbuf(f, &nfiles, 4) != 0) goto write_fail;
        long toc_base = ftell(f);
        for (uint32_t i = 0; i < nfiles; i++) {
            uint8_t z[12] = {0};
            if (wbuf(f, z, NM_TOC_ENT) != 0) goto write_fail;
        }

        /* 写文件名池 */
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            uint32_t rel_len = (uint32_t)strlen(fl.paths[i]) + 1;
            if (wbuf(f, fl.paths[i], rel_len) != 0) goto write_fail;
        }
        while ((ftell(f) & 3) != 0) fputc(0, f);

        /* 数据单遍：压缩或原文，TOC 条目现场记录 */
        uint32_t total_written = 0, total_raw = 0;
        uint32_t n_raw = 0, n_zstd = 0;
        idx = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", in, fl.paths[i]);
            uint32_t raw_sz = 0;
            uint8_t *raw = slurp(full, &raw_sz);
            if (!raw) {
                fprintf(stderr, "ERROR: 读文件失败 %s\n", full);
                goto write_fail;
            }
            ent[idx].raw_sz = raw_sz;
            total_raw += raw_sz;

            /* 空文件：不占数据区，zstd_sz=0（v2 起的约定，读取端按空处理） */
            if (raw_sz == 0) {
                ent[idx].zstd_sz = 0;
                idx++;
                continue;
            }

            int stored_raw = already_compressed(fl.paths[i]);
            if (!stored_raw && raw_sz > 0) {
                size_t dst_cap = ZSTD_compressBound(raw_sz);
                uint8_t *cbuf = malloc(dst_cap);
                if (cbuf) {
                    size_t csz = ZSTD_compress(cbuf, dst_cap, raw, raw_sz, level);
                    if (!ZSTD_isError(csz) && csz < NM_RAW_FLAG) {
                        if (wbuf(f, cbuf, csz) != 0) { free(cbuf); goto write_fail; }
                        ent[idx].zstd_sz = (uint32_t)csz;
                        total_written += (uint32_t)csz;
                        n_zstd++;
                        free(cbuf);
                        free(raw);
                        idx++;
                        continue;
                    }
                    free(cbuf);
                    /* 压缩失败退回原文，TOC 用 RAW_FLAG 明确标记（v2 靠读取端猜） */
                }
            }
            if (wbuf(f, raw, raw_sz) != 0) { free(raw); goto write_fail; }
            ent[idx].zstd_sz = NM_RAW_FLAG;
            total_written += raw_sz;
            n_raw++;
            free(raw);
            idx++;
            if (over_4g(f, want)) goto write_fail;
        }
        while ((ftell(f) & 3) != 0) fputc(0, f);

        /* 回写 TOC：path_off + raw_sz + zstd_sz */
        if (fseek(f, toc_base, SEEK_SET) != 0) goto write_fail;
        for (uint32_t i = 0; i < nfiles; i++) {
            if (wbuf(f, &ent[i], NM_TOC_ENT) != 0) goto write_fail;
        }
        if (fseek(f, 0, SEEK_END) != 0) goto write_fail;

        /* 回写 section 目录表：offset=段内头，size 含内部头（读取端直接定位）。
         * ★ 条目布局 name[24]+offset+size：必须写 +24/+28 —— v2 曾写到 +0/+4，
         *   把 section 名覆盖成数字（这就是 v2 读取端"目录表不可信，只能顺序猜"
         *   的根因，2026-12-07 排缺陷时揪出）。 */
        long end = ftell(f);
        sec[s].offset = (uint32_t)sec_off;
        sec[s].size   = (uint32_t)(end - sec_off);
        if (fseek(f, NM_HEADER_SIZE + s * NM_SECTION_HDR + 24, SEEK_SET) != 0) goto write_fail;
        if (wbuf(f, &sec[s].offset, 4) != 0) goto write_fail;
        if (wbuf(f, &sec[s].size,   4) != 0) goto write_fail;
        if (fseek(f, 0, SEEK_END) != 0) goto write_fail;

        if (total_raw > 0)
            printf("  [%s] %u 文件, 原始 %u → 写出 %u (%.0f%%)%s\n",
                   want, nfiles, total_raw, total_written,
                   100.0 * total_written / total_raw,
                   n_raw ? "（含原文存储）" : "");
        else
            printf("  [%s] 0 文件\n", want);
        free(ent);
    }

    if (fflush(f) != 0 || fclose(f) != 0) {
        fprintf(stderr, "ERROR: 写盘失败 %s\n", out);
        remove(out);   /* 半截产物不如没有 */
        return 1;
    }
    printf("输出: %s\n", out);
    printf("DONE\n");
    return 0;

write_fail:
    fprintf(stderr, "ERROR: 写文件失败，删除半截产物\n");
    fclose(f);
    remove(out);
    return 1;
}
