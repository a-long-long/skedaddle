/* paint_terrain —— .terr 灰度栅格地形底纹叠加（实现）。见 paint_terrain.h 设计说明。 */
#include "render/paint_terrain.h"
#include "map/map_view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>

/* ---------------------------------------------------------------------------
 * 加载：扫描 dir 下 *.terr，读 64 字节头 + 像素，建瓦片数组。
 * ------------------------------------------------------------------------- */

static int read_terr_file(const char *path, TerrTile *t)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t hdr[64];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return -1; }
    if (memcmp(hdr, "TERR", 4) != 0) { fclose(f); return -1; }

    uint32_t kind, nlat, nlon, cell_e7;
    int32_t lat_e7, lon_e7;
    memcpy(&kind,     hdr + 8,  4);
    memcpy(&nlat,      hdr + 12, 4);
    memcpy(&nlon,      hdr + 16, 4);
    memcpy(&lat_e7,    hdr + 20, 4);
    memcpy(&lon_e7,    hdr + 24, 4);
    memcpy(&cell_e7,   hdr + 28, 4);

    int n = (int)nlat;
    if (n <= 0 || n != (int)nlon) { fclose(f); return -1; }
    size_t npix = (size_t)n * n;
    uint8_t *px = (uint8_t *)malloc(npix);
    if (!px) { fclose(f); return -1; }
    if (fread(px, 1, npix, f) != npix) { free(px); fclose(f); return -1; }
    fclose(f);

    t->kind = (int)kind;
    t->n = n;
    t->lat_e7 = lat_e7;
    t->lon_e7 = lon_e7;
    t->cell_e7 = cell_e7;
    t->px = px;
    return 0;
}

int terrain_load_dir(TerrainSet *out, const char *dir)
{
    memset(out, 0, sizeof(*out));
    out->alpha = 90;   /* 默认 35% 不透明度 */

    DIR *d = opendir(dir);
    if (!d) return -1;

    int cap = 16, cnt = 0;
    TerrTile *tiles = (TerrTile *)malloc((size_t)cap * sizeof(TerrTile));
    if (!tiles) { closedir(d); return -1; }

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t L = strlen(nm);
        if (L < 5 || strcmp(nm + L - 5, ".terr") != 0) continue;

        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", dir, nm);
        if (cnt >= cap) {
            cap *= 2;
            tiles = (TerrTile *)realloc(tiles, (size_t)cap * sizeof(TerrTile));
            if (!tiles) break;
        }
        if (read_terr_file(path, &tiles[cnt]) == 0) cnt++;
    }
    closedir(d);

    out->tiles = tiles;
    out->ntiles = cnt;
    return 0;
}

void terrain_free(TerrainSet *ts)
{
    if (!ts) return;
    for (int i = 0; i < ts->ntiles; i++) free(ts->tiles[i].px);
    free(ts->tiles);
    ts->tiles = NULL;
    ts->ntiles = 0;
}

/* ---------------------------------------------------------------------------
 * 渲染：逐瓦片 → 屏幕矩形裁剪 → 屏幕像素反投影采样 → alpha 混合。
 *
 * 对每张瓦片：
 *   1. 四角投影得屏幕坐标 → 取屏幕 bbox（粗裁剪）；
 *   2. 对 bbox 内每个屏幕像素，反投影 (lat, lon)；
 *   3. 判断是否落在瓦片经纬度范围内；
 *   4. 落在范围内 → 双线性采样灰度 → 按 kind 映射颜色 → alpha 混合。
 *
 * 这样复杂度 = O(Σ视口内瓦片的屏幕 bbox 面积)，与瓦片像素分辨率解耦。
 * ------------------------------------------------------------------------- */

/* 双线性采样瓦片灰度。lat/lon 在瓦片西南角坐标内。 */
static uint8_t sample_px(const TerrTile *t, double lat_e7_f, double lon_e7_f)
{
    /* row0=北：lat 越大 row 越小 */
    double rowf = (double)(t->lat_e7 + (t->n - 1) * (int32_t)t->cell_e7 - lat_e7_f)
                  / (double)t->cell_e7;
    double colf = (double)(lon_e7_f - t->lon_e7) / (double)t->cell_e7;
    if (rowf < 0) rowf = 0;
    if (colf < 0) colf = 0;
    int r0 = (int)rowf, c0 = (int)colf;
    int r1 = r0 + 1, c1 = c0 + 1;
    if (r0 >= t->n - 1) { r0 = r1 = t->n - 2; }
    if (c0 >= t->n - 1) { c0 = c1 = t->n - 2; }
    double tr = rowf - r0, tc = colf - c0;
    const uint8_t *px = t->px;
    double v00 = px[(size_t)r0 * t->n + c0];
    double v01 = px[(size_t)r0 * t->n + c1];
    double v10 = px[(size_t)r1 * t->n + c0];
    double v11 = px[(size_t)r1 * t->n + c1];
    double top = v00 * (1 - tc) + v01 * tc;
    double bot = v10 * (1 - tc) + v11 * tc;
    double v = top * (1 - tr) + bot * tr;
    return (uint8_t)(v + 0.5);
}

/* 灰度 → hillshade 灰阶：中性灰，r=g=b=v。 */
static void hs_color(uint8_t g, uint8_t *r, uint8_t *gg, uint8_t *b)
{
    *r = *gg = *b = g;
}

/* 灰度 → slope 色带：平=绿，中=黄，陡=红。v 越大越平。 */
static void slope_color(uint8_t g, uint8_t *r, uint8_t *gg, uint8_t *b)
{
    double t = g / 255.0;   /* 0=陡, 1=平 */
    /* 三段：陡(红)→中(黄)→平(绿) */
    if (t < 0.5) {
        double k = t / 0.5;                 /* 0..1 */
        *r = 255; *gg = (uint8_t)(k * 255); *b = 80;
    } else {
        double k = (t - 0.5) / 0.5;
        *r = (uint8_t)(255 * (1 - k)); *gg = 200; *b = 120;
    }
}

void paint_terrain(Raster *rs, const MapView *v, const TerrainSet *ts)
{
    if (!rs || !v || !ts || ts->ntiles == 0) return;

    for (int ti = 0; ti < ts->ntiles; ti++) {
        const TerrTile *t = &ts->tiles[ti];
        double sw_lat = (double)t->lat_e7 / 1e7;
        double sw_lon = (double)t->lon_e7 / 1e7;
        double ne_lat = (double)(t->lat_e7 + (t->n - 1) * (int32_t)t->cell_e7) / 1e7;
        double ne_lon = (double)(t->lon_e7 + (t->n - 1) * (int32_t)t->cell_e7) / 1e7;

        /* 四角投影 → 屏幕 bbox */
        MvProj pr;
        mv_proj_begin(v, &pr);
        int xs[4], ys[4];
        mv_proj(&pr, sw_lat, sw_lon, &xs[0], &ys[0]);
        mv_proj(&pr, sw_lat, ne_lon, &xs[1], &ys[1]);
        mv_proj(&pr, ne_lat, sw_lon, &xs[2], &ys[2]);
        mv_proj(&pr, ne_lat, ne_lon, &xs[3], &ys[3]);
        int x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0];
        for (int k = 1; k < 4; k++) {
            if (xs[k] < x0) x0 = xs[k];
            if (xs[k] > x1) x1 = xs[k];
            if (ys[k] < y0) y0 = ys[k];
            if (ys[k] > y1) y1 = ys[k];
        }
        /* 粗裁剪：屏幕 bbox 与视口求交 */
        if (x1 < 0 || y1 < 0 || x0 >= v->w || y0 >= v->h) continue;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= v->w) x1 = v->w - 1;
        if (y1 >= v->h) y1 = v->h - 1;

        /* 逐屏幕像素反投影采样 */
        int32_t sw_lat_e7 = t->lat_e7;
        int32_t ne_lat_e7 = t->lat_e7 + (t->n - 1) * (int32_t)t->cell_e7;
        int32_t sw_lon_e7 = t->lon_e7;
        int32_t ne_lon_e7 = t->lon_e7 + (t->n - 1) * (int32_t)t->cell_e7;

        for (int y = y0; y <= y1; y++) {
            for (int x = x0; x <= x1; x++) {
                double lat, lon;
                mv_unproject(v, x, y, &lat, &lon);
                int32_t la_e7 = (int32_t)(lat * 1e7);
                int32_t lo_e7 = (int32_t)(lon * 1e7);
                /* 瓦片范围内？（lat 反向：北=大） */
                if (la_e7 < sw_lat_e7 || la_e7 > ne_lat_e7) continue;
                if (lo_e7 < sw_lon_e7 || lo_e7 > ne_lon_e7) continue;

                uint8_t g = sample_px(t, (double)la_e7, (double)lo_e7);
                uint8_t r, gg, b;
                if (t->kind == 0) hs_color(g, &r, &gg, &b);
                else             slope_color(g, &r, &gg, &b);

                raster_px_rgba(rs, x, y, r, gg, b, (uint8_t)ts->alpha);
            }
        }
    }
}
