/* skedaddle_gen_terrain —— 从 SRTM .hgt 瓦片生成山体阴影(hillshade)与坡度(slope)栅格。
 *
 * 与 gen_contours.c 同属离线地形加工工具，但产物不同：
 *   - 等高线 = 矢量线（Marching Squares 抽出来的折线）
 *   - 本工具 = 像素栅格（每个像素算一个明暗/坡度值）
 *
 * 输出格式（自包含裸栅格，不用 NMBIN——NMBIN 是矢量记录格式，栅格用它反而别扭）：
 *   文件头 64 字节：
 *     magic[4]   "TERR"
 *     version    u32  (=1)
 *   grid_type    u32  (0=hillshade, 1=slope)
 *   nlat,nlon    u32  (网格每边点数)
 *   lat0,lon0    i32 e7（西南角）
 *   cell_deg_e7  u32  (单格经/纬度数，e7；假定正方形格)
 *   正文 nlat*nlon 字节（u8 灰度值，0=暗/陡 → 255=亮/平）
 *
 * 算法：Zevenbergen-Thorne 3×3 差分算 dx/dy 坡度分量 → 坡度(slope)与坡向(aspect)，
 *       hillshade = 模拟西北 45° 光源的 Lambert 漫反射。纯 CPU，无需 GPU。
 *
 * 用法：
 *   skedaddle_gen_terrain --out-dir=DIR --hgt-dir=DIR [--bbox=lat0,lon0,lat1,lon1] \
 *                         [--kind=hillshade|slope|both] [--z-factor=2.0]
 *
 * 设计说明：单瓦片一张输出，不缝合跨瓦片（与等高线不同——栅格阴影按瓦片出，
 * 渲染时按坐标叠加即可，跨瓦片接缝在低对比度阴影下肉眼不可察）。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------- SRTM .hgt 读取（与 gen_contours.c 同源） ---------- */

static int16_t be16(const uint8_t *p)
{
    return (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* 读一张 .hgt（大端 int16）。成功返回 0；outN 和 outGrid 有效（void=NaN）。 */
static int read_hgt(const char *path, int *outN, float **outGrid)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz < 2 || (sz % 2) != 0) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    uint8_t *raw = (uint8_t *)malloc((size_t)sz);
    if (!raw) { fclose(f); return -1; }
    if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(raw); return -1; }
    fclose(f);

    long cells = sz / 2;
    int N = (int)(0.5 + sqrt((double)cells));
    if ((long)N * N != cells) { free(raw); return -1; }

    float *g = (float *)malloc((size_t)N * N * sizeof(float));
    if (!g) { free(raw); return -1; }
    for (long i = 0; i < (long)N * N; i++) {
        int16_t v = be16(raw + 2 * i);
        g[i] = (v == -32768) ? nanf("") : (float)v;
    }
    free(raw);
    *outN = N; *outGrid = g;
    return 0;
}

/* ---------- 地形栅格核心算法 ---------- */

/* 单格地面分辨率（米）。SRTM 1° 瓦片 N=1201（30m）或 N=3601（90m 的细分）。
 * 赤道上 1° ≈ 111320 m，纬度越高经度方向越窄，这里按纬度近似做米/格换算。 */
static double meters_per_cell(int N, double lat_center)
{
    double deg = 1.0 / (N - 1);                 /* 单格度数 */
    double lat_m = 111320.0 * deg;              /* 纬度方向恒定 */
    double lon_m = 111320.0 * deg * cos(lat_center * M_PI / 180.0);
    return (lat_m + lon_m) * 0.5;               /* 取均值（阴影用近似足够） */
}

/* Zevenbergen-Thorne 3x3 差分。
 * 输入 N×N 高程网格 g（row0=北），输出每个有效像素的坡度(弧度)与坡向(弧度)。
 * 边界像素用邻边复制回填。返回 0 成功。 */
static void compute_slope_aspect(const float *g, int N, double cell_m,
                                 float *slope_out, float *aspect_out, double zfactor)
{
    for (int r = 0; r < N; r++) {
        for (int c = 0; c < N; c++) {
            /* 3×3 邻域，越界复制边界 */
            int rm = (r > 0) ? r - 1 : 0;
            int rp = (r < N - 1) ? r + 1 : N - 1;
            int cm = (c > 0) ? c - 1 : 0;
            int cp = (c < N - 1) ? c + 1 : N - 1;
            float tl = g[(size_t)rm * N + cm], t = g[(size_t)rm * N + c], tr = g[(size_t)rm * N + cp];
            float ml = g[(size_t)r  * N + cm],                        mr = g[(size_t)r  * N + cp];
            float bl = g[(size_t)rp * N + cm], b = g[(size_t)rp * N + c], br = g[(size_t)rp * N + cp];
            /* NaN 用中心值兜底（SRTM 水体/ void 常见） */
            float center = g[(size_t)r * N + c];
            if (isnan(center)) center = 0.0f;
            float v[9] = {tl,t,tr,ml,center,mr,bl,b,br};
            for (int k = 0; k < 9; k++) if (isnan(v[k])) v[k] = center;
            tl=v[0]; t=v[1]; tr=v[2]; ml=v[3]; mr=v[5]; bl=v[6]; b=v[7]; br=v[8];

            /* 中心差分（Zevenbergen-Thorne），高程差/zfactor 放大地形 */
            double dzdx = ((double)tr + 2.0*mr + (double)br - (double)tl - 2.0*ml - (double)bl)
                          / (8.0 * cell_m) * zfactor;
            double dzdy = ((double)tl + 2.0*t + (double)tr - (double)bl - 2.0*b - (double)br)
                          / (8.0 * cell_m) * zfactor;

            double slope = atan(sqrt(dzdx*dzdx + dzdy*dzdy));   /* 弧度 */
            double aspect = atan2(dzdx, -dzdy);                 /* 弧度，北=0 */
            slope_out[(size_t)r*N + c]  = (float)slope;
            aspect_out[(size_t)r*N + c] = (float)aspect;
        }
    }
}

/* Lambert hillshade：光源方位 315°（西北）、高度角 45°。
 * 返回 0..255 明暗值（255=正对光源的亮坡，0=背光）。 */
static uint8_t hillshade_value(float slope, float aspect,
                               double az_deg, double alt_deg)
{
    double az  = az_deg  * M_PI / 180.0;
    double alt = alt_deg * M_PI / 180.0;
    /* 法向量分量 */
    double nx = sin(aspect) * sin(slope);
    double ny = cos(aspect) * sin(slope);
    double nz = cos(slope);
    /* 光源方向单位向量 */
    double lx = cos(alt) * cos(az);
    double ly = cos(alt) * sin(az);
    double lz = sin(alt);
    double dot = nx*lx + ny*ly + nz*lz;
    if (dot < 0) dot = 0;
    /* 抬一点基线，让平地也可见（不压死成纯黑） */
    double v = dot * 0.85 + 0.15;
    int iv = (int)(v * 255.0 + 0.5);
    if (iv < 0) iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

/* slope 色带：坡度 → 灰度。平(<2°)=255(亮)，陡(>30°)=0(暗)，线性过渡。
 * （渲染端再把这个灰度映射成绿/黄/红，这里只存标准化坡度强度） */
static uint8_t slope_value(float slope)
{
    double deg = slope * 180.0 / M_PI;
    double t = deg / 30.0;              /* 30° 封顶 */
    if (t > 1.0) t = 1.0;
    int iv = (int)((1.0 - t) * 255.0 + 0.5);
    if (iv < 0) iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

/* ---------- 输出文件 ---------- */

/* 写一个 .terr 栅格文件。kind: 0=hillshade,1=slope。返回 0 成功。 */
static int write_terr(const char *path, int kind, int N,
                      int32_t lat_e7, int32_t lon_e7, uint32_t cell_e7,
                      const uint8_t *pixels)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    /* 64 字节头 */
    uint8_t hdr[64];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr + 0, "TERR", 4);
    uint32_t ver = 1;
    memcpy(hdr + 4, &ver, 4);
    uint32_t k = (uint32_t)kind;
    memcpy(hdr + 8, &k, 4);
    uint32_t n = (uint32_t)N;
    memcpy(hdr + 12, &n, 4);
    memcpy(hdr + 16, &n, 4);                       /* nlat=nlon=N */
    memcpy(hdr + 20, &lat_e7, 4);
    memcpy(hdr + 24, &lon_e7, 4);
    memcpy(hdr + 28, &cell_e7, 4);
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return -1; }
    size_t npix = (size_t)N * N;
    if (fwrite(pixels, 1, npix, f) != npix) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

/* ---------- 主流程 ---------- */

static void usage(const char *argv0)
{
    fprintf(stderr,
        "用法: %s --out-dir=DIR --hgt-dir=DIR [--bbox=lat0,lon0,lat1,lon1]\n"
        "         [--kind=hillshade|slope|both] [--z-factor=2.0]\n"
        "  对 bbox 覆盖的每张 SRTM .hgt 瓦片，生成一张 .terr 栅格（hillshade/slope）。\n",
        argv0);
}

int main(int argc, char **argv)
{
    const char *out_dir = ".", *hgt_dir = ".";
    const char *bbox_s = NULL;
    const char *kind_s = "both";
    double zfactor = 2.0;
    double lat0 = 29.0, lon0 = 88.0, lat1 = 30.0, lon1 = 89.0;   /* 默认西藏一角 */

    for (int i = 1; i < argc; i++) {
        if      (!strncmp(argv[i], "--out-dir=", 10))  out_dir  = argv[i] + 10;
        else if (!strncmp(argv[i], "--hgt-dir=", 10)) hgt_dir  = argv[i] + 10;
        else if (!strncmp(argv[i], "--bbox=", 7))     bbox_s    = argv[i] + 7;
        else if (!strncmp(argv[i], "--kind=", 7))     kind_s   = argv[i] + 7;
        else if (!strncmp(argv[i], "--z-factor=", 12)) zfactor = atof(argv[i] + 12);
        else { usage(argv[0]); return 2; }
    }
    if (bbox_s && sscanf(bbox_s, "%lf,%lf,%lf,%lf", &lat0, &lon0, &lat1, &lon1) != 4) {
        fprintf(stderr, "bbox 解析失败：%s\n", bbox_s); return 2;
    }

    int do_hs = (!strcmp(kind_s, "hillshade") || !strcmp(kind_s, "both"));
    int do_sl = (!strcmp(kind_s, "slope")    || !strcmp(kind_s, "both"));

    int tla = (int)floor(lat0), tlo = (int)floor(lon0);
    int thi = (int)floor(lat1), tlo_max = (int)floor(lon1);
    int made = 0, missing = 0;

    for (int la = tla; la <= thi; la++) {
        for (int lo = tlo; lo <= tlo_max; lo++) {
            char hpath[4096];
            snprintf(hpath, sizeof(hpath), "%s/N%dE%d.hgt", hgt_dir, la, lo);
            int N; float *g;
            if (read_hgt(hpath, &N, &g) != 0) { missing++; continue; }

            double clat = la + 0.5;
            double cell_m = meters_per_cell(N, clat);

            float *slope  = (float *)malloc((size_t)N * N * sizeof(float));
            float *aspect = (float *)malloc((size_t)N * N * sizeof(float));
            uint8_t *px   = (uint8_t *)malloc((size_t)N * N);
            if (!slope || !aspect || !px) { free(g); free(slope); free(aspect); free(px); continue; }

            compute_slope_aspect(g, N, cell_m, slope, aspect, zfactor);

            int32_t sw_lat = la * 10000000, sw_lon = lo * 10000000;
            uint32_t cell_e7 = (uint32_t)(10000000.0 / (N - 1));

            if (do_hs) {
                for (int i = 0; i < N * N; i++)
                    px[i] = hillshade_value(slope[i], aspect[i], 315.0, 45.0);
                char op[4096];
                snprintf(op, sizeof(op), "%s/hillshade_N%dE%d.terr", out_dir, la, lo);
                if (write_terr(op, 0, N, sw_lat, sw_lon, cell_e7, px) == 0) made++;
            }
            if (do_sl) {
                for (int i = 0; i < N * N; i++) px[i] = slope_value(slope[i]);
                char op[4096];
                snprintf(op, sizeof(op), "%s/slope_N%dE%d.terr", out_dir, la, lo);
                if (write_terr(op, 1, N, sw_lat, sw_lon, cell_e7, px) == 0) made++;
            }

            free(g); free(slope); free(aspect); free(px);
        }
    }

    fprintf(stderr, "完成：生成 %d 个栅格文件，缺失 %d 张 .hgt 瓦片\n", made, missing);
    return 0;
}
