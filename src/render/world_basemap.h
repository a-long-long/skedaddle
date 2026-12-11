#ifndef SKEDADDLE_WORLD_BASEMAP_H
#define SKEDADDLE_WORLD_BASEMAP_H

#include "map/map_view.h"
#include "render/raster.h"
#include "render/font.h"

/* ---------------------------------------------------------------------------
 * 世界底图（Natural Earth 50m）—— 参照底图的最底层
 *
 * 为什么需要它：
 *   本机只有 8 个省的路网。视口落在没有省数据的地方（日本、欧洲、远洋）时，
 *   reference_map.c 只能给出 34 个省会点和"亚洲/中国"两条固定标签——用户看得出
 *   自己在哪个省，却看不出自己在哪个大洲、哪块陆地。这里补的就是那一层：
 *   陆地色块 + 海岸线 + 国界 + 主要城市点。
 *
 * 数据从哪来（重要，别在代码里塞坐标表）：
 *   scripts/gen_world_basemap.py 把 sources/basemap/ 下的 Natural Earth shp
 *   转成 products/world_basemap.bin（约 560 KB）。产物和 products/ 其它东西一样
 *   是可重建的，不入库；sync_maps.sh 会在缺文件/源数据变了时自动重建。
 *
 * 与 OsmAnd basemap 瓦片的区别：
 *   这里不是按 zoom 分层的栅格瓦片，而是一份**单一精度**的矢量轮廓，
 *   靠绘制时的裁剪 + 城市点按 zoom 分级来适配不同比例尺。代价是放到 z12
 *   以上看海岸线会比瓦片粗；但这个层只在"完全没有路网数据可画"时出现，
 *   用户真正在看细节时它根本不会被调用（门控在 ui/window.c 的 hits==0）。
 * ------------------------------------------------------------------------- */

/* 显式指定底图文件。传 NULL / "" 恢复默认搜索链。
 * 返回 1 = 已接受（下一次绘制时加载），0 = 参数非法。 */
int world_basemap_set_path(const char *path);

/* 按图集根目录推导默认路径：依次试
 *   <graph_dir>/world_basemap.bin
 *   <graph_dir>/../world_basemap.bin        （products/graph → products）
 *   <graph_dir>/../../world_basemap.bin     （products/graph/<省>）
 * 环境变量 SKEDADDLE_WORLD_BASEMAP 始终优先；设为 "off"/"0" 可整体关闭。
 * 应用启动（app_init）时调一次即可；没调也不会崩，只是退回 cwd 相对路径。 */
void world_basemap_locate(const char *graph_dir);

/* 数据是否可用（第一次调用时尝试加载，失败只试一次并缓存结果）。 */
int world_basemap_available(void);

/* 画底图，顺序：陆地填充 → 海岸线 → 国界 → 城市点（+ 名称）。
 * show_labels=0 时只画点不画字（与全局"显示标注"开关联动）。
 * 未加载/加载失败时直接返回——调用方不用先问 available()。 */
void world_basemap_paint(Raster *rs, const MapView *v, Font *font, int show_labels);

/* 释放并允许下次重新加载（测试/换数据用）。 */
void world_basemap_free(void);

#endif /* SKEDADDLE_WORLD_BASEMAP_H */
