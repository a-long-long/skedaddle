#include "render/world_basemap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * 产物格式（与 scripts/gen_world_basemap.py 严格对应，改动必须两边一起改）
 *
 *   偏移 0   WbHeader（64 字节，小端）
 *   之后依次：
 *     WbPt   land_pts[n_land_pts]            陆地环的全部顶点
 *     WbRing land_rings[n_land_rings]        每个环的 (起点顶点, 顶点数)
 *     uint32 land_poly_r0[n_land_polys + 1]  每个面的环下标区间
 *     WbPt   border_pts[n_border_pts]        国界折线顶点
 *     WbRing border_rings[n_border_rings]
 *     WbCity cities[n_cities]                12 字节/个
 *     char   names[n_name_bytes]             城市名（UTF-8，NUL 分隔）
 *
 * 为什么用"面→环"两级而不是直接存环：even-odd 填充必须知道哪些内环属于
 * 同一个面（同一个面的外环 + 湖/内海内环一起扫），否则大洲里的湖泊会被填上。
 * ------------------------------------------------------------------------- */
#define WB_MAGIC   "SKWB"
#define WB_VERSION 1
#define WB_HDR_BYTES 64

typedef struct {
    char     magic[4];
    uint32_t version, flags;
    uint32_t n_land_pts, n_land_rings, n_land_polys;
    uint32_t n_border_pts, n_border_rings;
    uint32_t n_cities, n_name_bytes;
    uint32_t reserved[6];
} WbHeader;

typedef struct { int32_t lon_e7, lat_e7; } WbPt;
typedef struct { uint32_t base, n; } WbRing;
typedef struct {
    int32_t  lon_e7, lat_e7;
    uint8_t  rank, flags;
    uint16_t name_off;
} WbCity;

/* 12 字节是脚本里 "<iiBBH" 的宽度；C 结构体会自然对齐到 12，
   但换个编译器/平台就不一定——所以下面用静态断言钉死，别让它悄悄错位。 */
typedef char wb_city_size_check[(sizeof(WbCity) == 12) ? 1 : -1];
typedef char wb_hdr_size_check[(sizeof(WbHeader) == WB_HDR_BYTES) ? 1 : -1];

/* ---- 加载状态 ---- */
static struct {
    unsigned char  *buf;        /* 整文件一次性读入，后面所有指针都指向它 */
    size_t          len;
    const WbHeader *h;
    const WbPt     *land;
    const WbRing   *land_rings;
    const uint32_t *land_poly_r0;
    const WbPt     *border;
    const WbRing   *border_rings;
    const WbCity   *cities;
    const char     *names;
    char            path[1024]; /* 实际加载成功的路径（诊断用） */
} g_wb;

static int  g_tried, g_ok, g_disabled;
static char g_cands[4][1024];
static int  g_ncand;

/* ---- 绘制用临时缓冲（按线程隔离，与 paint.c 的 fill_polygon 同一约定） ---- */
static __thread int *g_sx, *g_sy;
static __thread int  g_scr_cap;

typedef struct { int ylo, yhi, y1, y2, x1, x2; } WbEdge;
static __thread WbEdge *g_edges;
static __thread int     g_edge_cap;
static __thread int    *g_act, *g_xs;   /* 同一块容量，act 存边下标、xs 存交点 */
static __thread int     g_xs_cap;

/* ---------------------------------------------------------------------------
 * 路径解析
 * ------------------------------------------------------------------------- */
static void cand_add(const char *p)
{
    if (!p || !*p || g_ncand >= (int)(sizeof(g_cands) / sizeof(g_cands[0]))) return;
    snprintf(g_cands[g_ncand], sizeof(g_cands[0]), "%s", p);
    g_ncand++;
}

/* 把 "<dir>/../world_basemap.bin" 之类的相对写法就地规范化：
   只处理 "xxx/.." 这种相邻段，避免产物路径里出现 "products/graph/../" 让
   日志看起来像拼错了（fopen 其实也能打开，但报错信息会误导人）。 */
static void path_norm(char *s)
{
    char *p;
    while ((p = strstr(s, "/../")) != NULL) {
        char *seg = p;
        while (seg > s && seg[-1] != '/') seg--;
        if (seg == s) break;
        memmove(seg, p + 4, strlen(p + 4) + 1);
    }
    if (strstr(s, "/./")) {
        char out[1024];
        size_t w = 0;
        for (size_t i = 0; s[i] && w + 1 < sizeof(out); i++) {
            if (s[i] == '/' && s[i + 1] == '.' && s[i + 2] == '/') { i++; continue; }
            out[w++] = s[i];
        }
        out[w] = '\0';
        snprintf(s, 1024, "%s", out);
    }
}

int world_basemap_set_path(const char *path)
{
    g_ncand = 0;
    g_tried = g_ok = 0;
    world_basemap_free();
    if (!path || !*path) return 1;
    snprintf(g_cands[0], sizeof(g_cands[0]), "%s", path);
    g_ncand = 1;
    return 1;
}

void world_basemap_locate(const char *graph_dir)
{
    world_basemap_free();      /* 重复调用（换图集）时先把旧缓冲放掉 */
    g_ncand = 0;
    g_tried = 0;

    const char *env = getenv("SKEDADDLE_WORLD_BASEMAP");
    if (env && *env) {
        if (strcmp(env, "off") == 0 || strcmp(env, "0") == 0) {
            g_disabled = 1;
            return;
        }
        g_disabled = 0;
        cand_add(env);
        return;
    }
    g_disabled = 0;

    /* graph_dir 可能是 products/graph（图集根）或 products/graph/<省>（单省目录）。
       两种都可能，所以向上找三层；找到哪个用哪个。 */
    if (graph_dir && *graph_dir) {
        char d[1024];
        snprintf(d, sizeof(d), "%s", graph_dir);
        size_t n = strlen(d);
        while (n > 1 && (d[n - 1] == '/' || d[n - 1] == '\\')) d[--n] = '\0';
        for (int up = 0; up <= 2; up++) {
            char p[1024];
            snprintf(p, sizeof(p), "%s/world_basemap.bin", d);
            path_norm(p);
            cand_add(p);
            char *slash = strrchr(d, '/');
            if (!slash || slash == d) break;
            *slash = '\0';
        }
    }
    /* 兜底：cwd 相对路径（SDL 前端从仓库根启动时的常规情形） */
    cand_add("products/world_basemap.bin");
}

/* ---------------------------------------------------------------------------
 * 加载
 * ------------------------------------------------------------------------- */
static int wb_parse(unsigned char *buf, size_t len)
{
    if (len < WB_HDR_BYTES) return 0;
    WbHeader h;
    memcpy(&h, buf, sizeof(h));
    if (memcmp(h.magic, WB_MAGIC, 4) != 0) return 0;
    if (h.version != WB_VERSION) return 0;

    /* 尺寸自洽：先算期望长度再比，一次就能挡住截断/拼接/版本错位 */
    uint64_t need = WB_HDR_BYTES;
    need += (uint64_t)h.n_land_pts * sizeof(WbPt);
    need += (uint64_t)h.n_land_rings * sizeof(WbRing);
    need += ((uint64_t)h.n_land_polys + 1) * sizeof(uint32_t);
    need += (uint64_t)h.n_border_pts * sizeof(WbPt);
    need += (uint64_t)h.n_border_rings * sizeof(WbRing);
    need += (uint64_t)h.n_cities * sizeof(WbCity);
    need += h.n_name_bytes;
    if (need != (uint64_t)len) return 0;
    if (h.n_land_pts == 0 || h.n_land_rings == 0 || h.n_land_polys == 0) return 0;

    unsigned char *p = buf + WB_HDR_BYTES;
    const WbPt     *land = (const WbPt *)p;
    p += (size_t)h.n_land_pts * sizeof(WbPt);
    const WbRing   *lr = (const WbRing *)p;
    p += (size_t)h.n_land_rings * sizeof(WbRing);
    const uint32_t *pr0 = (const uint32_t *)p;
    p += ((size_t)h.n_land_polys + 1) * sizeof(uint32_t);
    const WbPt     *bd = (const WbPt *)p;
    p += (size_t)h.n_border_pts * sizeof(WbPt);
    const WbRing   *br = (const WbRing *)p;
    p += (size_t)h.n_border_rings * sizeof(WbRing);
    const WbCity   *ct = (const WbCity *)p;
    p += (size_t)h.n_cities * sizeof(WbCity);
    const char     *nm = (const char *)p;

    /* 索引越界检查：坏文件不能变成越界读（这是唯一会"看文件内容"的路径） */
    for (uint32_t i = 0; i < h.n_land_rings; i++)
        if (lr[i].n < 2 || (uint64_t)lr[i].base + lr[i].n > h.n_land_pts) return 0;
    for (uint32_t i = 0; i < h.n_border_rings; i++)
        if ((uint64_t)br[i].base + br[i].n > h.n_border_pts) return 0;
    if (pr0[0] != 0 || pr0[h.n_land_polys] != h.n_land_rings) return 0;
    for (uint32_t i = 0; i < h.n_land_polys; i++)
        if (pr0[i] > pr0[i + 1]) return 0;
    for (uint32_t i = 0; i < h.n_cities; i++) {
        if (ct[i].name_off >= h.n_name_bytes) return 0;
        /* 名字必须能在块尾之前找到 NUL，否则 font_draw 会读飞 */
        if (!memchr(nm + ct[i].name_off, '\0', h.n_name_bytes - ct[i].name_off)) return 0;
    }

    g_wb.buf = buf; g_wb.len = len; g_wb.h = (const WbHeader *)buf;
    g_wb.land = land; g_wb.land_rings = lr; g_wb.land_poly_r0 = pr0;
    g_wb.border = bd; g_wb.border_rings = br;
    g_wb.cities = ct; g_wb.names = nm;
    return 1;
}

static int wb_try_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long sz = ftell(f);
    if (sz <= WB_HDR_BYTES || sz > (32L << 20)) { fclose(f); return 0; }
    rewind(f);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz);
    if (!buf) { fclose(f); return 0; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz || !wb_parse(buf, got)) {
        free(buf);
        return 0;
    }
    snprintf(g_wb.path, sizeof(g_wb.path), "%s", path);
    return 1;
}

int world_basemap_available(void)
{
    if (g_ok) return 1;
    if (g_tried) return 0;
    g_tried = 1;
    if (g_disabled) return 0;

    if (g_ncand == 0) {
        /* 调用方没调 locate()：退回最常规的两个相对路径 */
        cand_add("products/world_basemap.bin");
        cand_add("world_basemap.bin");
    }
    for (int i = 0; i < g_ncand; i++) {
        if (wb_try_load(g_cands[i])) {
            g_ok = 1;
            return 1;
        }
    }
    /* 只提示一次，而且不当作错误：底图是可选层，没有它地图照常可用。 */
    fprintf(stderr, "提示: 世界底图缺失（试过 %d 个路径，最后一个 %s），"
                    "将只画省界与省会点\n", g_ncand, g_cands[g_ncand - 1]);
    return 0;
}

void world_basemap_free(void)
{
    free(g_wb.buf);
    memset(&g_wb, 0, sizeof(g_wb));
    g_ok = 0;
    /* g_tried 不清：调用方要重试得先 set_path()/locate()，避免每帧重开文件 */
}

/* ---------------------------------------------------------------------------
 * 光栅化
 * ------------------------------------------------------------------------- */
static int scr_reserve(int np)
{
    if (np <= g_scr_cap) return 1;
    int cap = np < 1024 ? 1024 : np;
    int *p = (int *)realloc(g_sx, (size_t)cap * 2 * sizeof(int));
    if (!p) return 0;
    g_sx = p;
    g_sy = p + cap;
    g_scr_cap = cap;
    return 1;
}

static int edge_reserve(int ne)
{
    if (ne <= g_edge_cap) return 1;
    int cap = g_edge_cap ? g_edge_cap : 1024;
    while (cap < ne) cap *= 2;
    WbEdge *p = (WbEdge *)realloc(g_edges, (size_t)cap * sizeof(WbEdge));
    if (!p) return 0;
    g_edges = p;
    g_edge_cap = cap;
    return 1;
}

static int xs_reserve(int n)
{
    if (n <= g_xs_cap) return 1;
    int cap = g_xs_cap ? g_xs_cap : 128;
    while (cap < n) cap *= 2;
    int *a = (int *)realloc(g_act, (size_t)cap * sizeof(int));
    if (!a) return 0;
    g_act = a;
    int *b = (int *)realloc(g_xs, (size_t)cap * sizeof(int));
    if (!b) return 0;
    g_xs = b;
    g_xs_cap = cap;
    return 1;
}

static int cmp_edge_ylo(const void *a, const void *b)
{
    const WbEdge *x = (const WbEdge *)a, *y = (const WbEdge *)b;
    return (x->ylo > y->ylo) - (x->ylo < y->ylo);
}

/* 一个面的 even-odd 填充：把该面的所有环（外环 + 湖泊内环）一起参与扫描线。
 * rows 夹到裁剪矩形，带视图（分带并行）下每个带只算自己那几行。 */
static void wb_fill_poly(Raster *rs, const int *sx, const int *sy,
                         const WbRing *rings, uint32_t r0, uint32_t r1,
                         uint32_t color, int seam_dx)
{
    if (r0 >= r1) return;

    int ymin = 0x7fffffff, ymax = -0x7fffffff;
    int xmin = 0x7fffffff, xmax = -0x7fffffff;
    int ne = 0;
    for (uint32_t r = r0; r < r1; r++) {
        uint32_t base = rings[r].base, n = rings[r].n;
        for (uint32_t i = 0; i < n; i++) {
            int y = sy[base + i], x = sx[base + i];
            if (y < ymin) ymin = y;
            if (y > ymax) ymax = y;
            if (x < xmin) xmin = x;
            if (x > xmax) xmax = x;
        }
        ne += (int)n;
    }
    if (ne <= 0) return;

    /* 整面在视口某一侧之外：直接跳过（大量小岛在缩略视图里都走这条） */
    int cx0 = rs->clip.x, cx1 = rs->clip.x + rs->clip.w - 1;
    int cy0 = rs->clip.y, cy1 = rs->clip.y + rs->clip.h - 1;
    if (xmax < cx0 - 1 || xmin > cx1 + 1 || ymax < cy0 - 1 || ymin > cy1 + 1)
        return;

    /* 极小面：画点即可。世界视图下几千个小岛都归这里，省掉整套扫描线。 */
    if (xmax - xmin < 2 && ymax - ymin < 2) {
        raster_point(rs, (xmin + xmax) / 2, (ymin + ymax) / 2, color);
        return;
    }

    if (!edge_reserve(ne) || !xs_reserve(ne)) return;

    int n = 0;
    for (uint32_t r = r0; r < r1; r++) {
        uint32_t base = rings[r].base, cnt = rings[r].n;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t j = (i + 1 == cnt) ? 0 : i + 1;
            int y1 = sy[base + i], y2 = sy[base + j];
            if (y1 == y2) continue;                  /* 水平边不参与相交 */
            int x1 = sx[base + i], x2 = sx[base + j];
            /* ±180 的接缝：南极洲等图层会有一条横跨整个世界的边，
               投影后是 ±scale 像素。它会把 even-odd 的奇偶性彻底打乱。 */
            long dx = (long)x2 - (long)x1;
            if (dx < 0) dx = -dx;
            if (seam_dx > 0 && dx >= seam_dx) continue;
            WbEdge *e = &g_edges[n++];
            e->y1 = y1; e->y2 = y2; e->x1 = x1; e->x2 = x2;
            e->ylo = y1 < y2 ? y1 : y2;
            e->yhi = y1 < y2 ? y2 : y1;
        }
    }
    if (n <= 0) return;

    qsort(g_edges, (size_t)n, sizeof(WbEdge), cmp_edge_ylo);

    if (ymin < cy0) ymin = cy0;
    if (ymax > cy1) ymax = cy1;
    if (ymin > ymax) return;

    int na = 0, next = 0;
    for (int y = ymin; y <= ymax; y++) {
        double yc = y + 0.5;
        while (next < n && g_edges[next].ylo <= yc) g_act[na++] = next++;
        int w = 0;
        for (int q = 0; q < na; q++)
            if (g_edges[g_act[q]].yhi > yc) g_act[w++] = g_act[q];
        na = w;
        int nx = 0;
        for (int q = 0; q < na; q++) {
            const WbEdge *e = &g_edges[g_act[q]];
            double t = (yc - (double)e->y1) / (double)(e->y2 - e->y1);
            g_xs[nx++] = (int)((double)e->x1 + t * (double)(e->x2 - e->x1) + 0.5);
        }
        for (int a = 1; a < nx; a++) {               /* 每行交点很少，插入排序 */
            int v = g_xs[a], b = a - 1;
            while (b >= 0 && g_xs[b] > v) { g_xs[b + 1] = g_xs[b]; b--; }
            g_xs[b + 1] = v;
        }
        for (int a = 0; a + 1 < nx; a += 2)
            if (g_xs[a + 1] > g_xs[a])
                raster_hspan(rs, y, g_xs[a], g_xs[a + 1], color);
    }
}

static void wb_stroke_rings(Raster *rs, const int *sx, const int *sy,
                            const WbRing *rings, uint32_t nr,
                            uint32_t color, int seam_dx)
{
    int w = rs->clip.x + rs->clip.w, h = rs->clip.y + rs->clip.h;
    for (uint32_t r = 0; r < nr; r++) {
        uint32_t base = rings[r].base, n = rings[r].n;
        if (n < 2) continue;
        int px = sx[base], py = sy[base];
        for (uint32_t i = 1; i < n; i++) {
            int x = sx[base + i], y = sy[base + i];
            long dx = (long)x - (long)px;
            if (dx < 0) dx = -dx;
            if (seam_dx > 0 && dx >= seam_dx) { px = x; py = y; continue; }
            /* 线段两端同在某条边界之外 ⇒ 不可能经过视口（凸矩形），
               直接跳过，省掉 raster_line 的裁剪开销。 */
            if ((px < -2 && x < -2) || (px > w + 2 && x > w + 2) ||
                (py < -2 && y < -2) || (py > h + 2 && y > h + 2)) {
                px = x; py = y;
                continue;
            }
            raster_line(rs, px, py, x, y, color);
            px = x; py = y;
        }
    }
}

/* 城市：按 zoom 决定画到哪个 SCALERANK（Natural Earth 的"比例尺等级"，0 最大）。
 * 阈值来自实际分布：rank0 27 个、1 41 个、2 118 个、3 336 个、4 606 个。
 * 世界视图只放 0~1 档（68 个），否则亚洲那片会糊成一团（第一版就踩了）。 */
static int city_rank_max(double zoom)
{
    if (zoom < 2.5) return 1;
    if (zoom < 4.0) return 2;
    if (zoom < 6.0) return 3;
    if (zoom < 8.0) return 4;
    return 99;
}

/* 城市名的简单避让：本帧已画文字的外接框，重叠就不画字（点照画）。
 * 为什么不用 labels.c 的网格：那套是给几百上千条地名用的，这里每帧最多
 * 几十条，线性扫一遍反而更简单、也不会跟标注层互相影响。 */
#define WB_LABEL_MAX 192
typedef struct { int x0, y0, x1, y1; } WbRect;
static __thread WbRect g_lrect[WB_LABEL_MAX];
static __thread int    g_nrect;

static int rect_free(int x0, int y0, int x1, int y1)
{
    for (int i = 0; i < g_nrect; i++) {
        const WbRect *r = &g_lrect[i];
        if (x0 < r->x1 && x1 > r->x0 && y0 < r->y1 && y1 > r->y0) return 0;
    }
    return 1;
}

static void rect_add(int x0, int y0, int x1, int y1)
{
    if (g_nrect >= WB_LABEL_MAX) return;
    g_lrect[g_nrect].x0 = x0; g_lrect[g_nrect].y0 = y0;
    g_lrect[g_nrect].x1 = x1; g_lrect[g_nrect].y1 = y1;
    g_nrect++;
}

void world_basemap_paint(Raster *rs, const MapView *v, Font *font, int show_labels)
{
    if (!rs || !v) return;
    if (!world_basemap_available()) return;

    const WbHeader *h = g_wb.h;
    MvProj pr;
    mv_proj_begin(v, &pr);

    /* seam_dx：世界宽度（像素）的一半。相邻顶点跨了 ±180 只可能是接缝，
       正常海岸线相邻点不可能差半个地球。 */
    int seam_dx = (int)(pr.scale * 0.5);
    if (seam_dx < 64) seam_dx = 64;

    /* 配色：整个层是"弱参照"，只能比背景重一点点。
       背景是 244/241/234（paint.c 的 paint_background）。 */
    const uint32_t c_land   = raster_rgb(rs, 232, 229, 219);
    const uint32_t c_coast  = raster_rgb(rs, 178, 185, 193);
    const uint32_t c_border = raster_rgb(rs, 206, 210, 216);
    const uint8_t  dot_r = 126, dot_g = 136, dot_b = 148;
    const uint8_t  txt_r = 96,  txt_g = 106, txt_b = 120;

    /* ---- 1. 陆地：先填面，再描海岸线 ---- */
    if (!scr_reserve((int)h->n_land_pts)) return;
    for (uint32_t i = 0; i < h->n_land_pts; i++)
        mv_proj_e7(&pr, g_wb.land[i].lat_e7, g_wb.land[i].lon_e7,
                   &g_sx[i], &g_sy[i]);

    for (uint32_t p = 0; p < h->n_land_polys; p++)
        wb_fill_poly(rs, g_sx, g_sy, g_wb.land_rings,
                     g_wb.land_poly_r0[p], g_wb.land_poly_r0[p + 1],
                     c_land, seam_dx);
    wb_stroke_rings(rs, g_sx, g_sy, g_wb.land_rings, h->n_land_rings,
                    c_coast, seam_dx);

    /* ---- 2. 国界（在陆地之上、城市之下）---- */
    if (h->n_border_rings && scr_reserve((int)h->n_border_pts)) {
        for (uint32_t i = 0; i < h->n_border_pts; i++)
            mv_proj_e7(&pr, g_wb.border[i].lat_e7, g_wb.border[i].lon_e7,
                       &g_sx[i], &g_sy[i]);
        wb_stroke_rings(rs, g_sx, g_sy, g_wb.border_rings, h->n_border_rings,
                        c_border, seam_dx);
    }

    /* ---- 3. 城市点（+ 名称）---- */
    int rmax = city_rank_max(v->zoom);
    int want_label = (font && show_labels && v->zoom >= 2.0);
    int up = 0, dn = 0, fh = 12;
    if (want_label) {
        font_vbox(font, &up, &dn);
        fh = up + dn;
        if (fh < 8) fh = 8;
    }
    g_nrect = 0;
    for (uint32_t i = 0; i < h->n_cities; i++) {
        const WbCity *c = &g_wb.cities[i];
        if (c->rank > rmax) continue;
        int x, y;
        mv_proj_e7(&pr, c->lat_e7, c->lon_e7, &x, &y);
        if (x < -2 || x > v->w + 2 || y < -2 || y > v->h + 2) continue;

        /* 大城画 2×2 实心块（1 px 在缩略视图里几乎看不见），小城 1 px */
        if (c->rank <= 1) {
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++)
                    raster_point(rs, x + dx, y + dy,
                                 raster_rgb(rs, dot_r, dot_g, dot_b));
        } else {
            raster_point(rs, x, y, raster_rgb(rs, dot_r, dot_g, dot_b));
        }
        if (!want_label) continue;

        const char *nm = g_wb.names + c->name_off;
        int tw = font_text_w(font, nm);
        int tx = x + 4, ty = y - fh / 2;
        if (tw <= 0 || tx + tw >= v->w - 1) continue;
        if (ty < 1) ty = 1;
        if (!rect_free(tx - 1, ty - 1, tx + tw + 1, ty + fh + 1)) continue;
        rect_add(tx - 1, ty - 1, tx + tw + 1, ty + fh + 1);
        font_draw(font, rs, tx, ty, nm, txt_r, txt_g, txt_b, 1);
    }
}
