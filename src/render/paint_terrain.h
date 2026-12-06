/* paint_terrain —— 把 gen_terrain 产出的 .terr 灰度栅格作为地形底纹叠加到地图上。
 *
 * 设计（与矢量图层互补）：
 *   - 输入：一个目录里的 *.terr 瓦片（64 字节头 + u8 像素栅格，见 gen_terrain.c）。
 *   - 绘制时机：background 之后、areas/roads 之前 —— 地形是底纹，上面叠建筑道路。
 *   - 性能路径：按**屏幕像素**采样，不是按瓦片像素。
 *     视口每个屏幕像素反投影成经纬度 → 找到覆盖它的瓦片 → 双线性取该点灰度 →
 *     按灰度映射成 hillshade 灰阶 / slope 色带 → alpha 混合写到屏幕。
 *     这样复杂度 = O(视口像素)，与瓦片分辨率无关，缩放/平移都稳定。
 *
 * 内存：瓦片一次性读进 RAM（1° SRTM 瓦片 ~144KB 像素），多瓦片用动态数组。
 * 无 mmap —— 栅格小，直接读全更简单；地形瓦片总量可控（一个省几张）。
 *
 * 透明度：hillshade 用中性灰 alpha 混合（不抢真实路网视觉）；slope 用低饱和色带。
 */
#ifndef SK_PAINT_TERRAIN_H
#define SK_PAINT_TERRAIN_H

#include "render/raster.h"
#include "map/map_view.h"

/* 一张 .terr 瓦片：头 + 像素数组（调用方持有，paint_terrain_free 释放）。 */
typedef struct {
    int      kind;        /* 0=hillshade, 1=slope */
    int      n;           /* 每边点数 */
    int32_t  lat_e7, lon_e7;  /* 西南角 */
    uint32_t cell_e7;     /* 单格经/纬（e7） */
    uint8_t *px;          /* n*n 灰度像素 */
} TerrTile;

typedef struct TerrainSet TerrainSet;   /* 与 window.h 前向声明一致（同一个不透明类型） */
struct TerrainSet {
    TerrTile *tiles;
    int       ntiles;
    int       alpha;      /* 全局透明度 0..255（默认 90） */
};

/* 扫描 dir 下所有 *.terr 并加载。成功返回 0（*out 有效，调用后用 paint_terrain_free）。 */
int  terrain_load_dir(TerrainSet *out, const char *dir);
void terrain_free(TerrainSet *ts);

/* 在视口上叠加地形底纹。ts 为 NULL 或空时直接返回。 */
void paint_terrain(Raster *rs, const MapView *v, const TerrainSet *ts);

#endif
