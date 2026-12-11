#ifndef SKEDADDLE_REFERENCE_MAP_H
#define SKEDADDLE_REFERENCE_MAP_H

#include "map/map_view.h"
#include "render/raster.h"
#include "render/font.h"

/* ---------------------------------------------------------------------------
 * 参照底图（basemap 回退）—— 借鉴 OsmAnd 的 basemap 思路，但适配本项目数据模型。
 *
 * 为什么需要它：
 *   本机只装了 8 个省的数据。用户把视图拖到一个**完全没有任何已下载省数据
 *   覆盖**的大范围区域（如整个湖北省上空）时，画面是一片纯背景色，只有一行
 *   状态栏文案。用户不知道自己在地图的哪个位置、旁边是哪个省。
 *
 *   OsmAnd 用"低 zoom basemap 瓦片"填这种空白；我们没有独立的低 zoom 瓦片，
 *   但我们有一张 34 省的省会坐标表。于是"回退"的实现就是：
 *   视口完全无路网数据时，回退画出**视口内各省会的点 + 省名标注**，
 *   让用户一眼看出"我在湖北，旁边是河南、湖南、陕西"。
 *
 * 与 OsmAnd 的本质区别（重要）：
 *   · 我们的 .nmbin 不按 zoom 分层，同一份路数据所有 zoom 都能画，
 *     所以不存在 OsmAnd 那种"zoom 超了降级"的问题；
 *   · 这里回退的不是"某个 zoom 层"，而是"整个没有任何路网数据的地理范围"。
 *
 * 门控：由调用方（paint_frame）在"视口内没有任何已加载省的 bbox 命中"时调用。
 *   这里不做判定——它只负责"被调用时把参照画出来"。font 为 NULL 时只画点、
 *   不画省名（自绘前端没配字体时也不至于崩）。
 * ------------------------------------------------------------------------- */

/* 画参照底图：世界底图（陆地/国界/城市）→ 省界 → 省会点 + 省名标注。
 * 用灰色（低饱和），保证它是"底"而不是"主体"——有真实路网时绝不该出现，
 * 所以色调故意做"弱参照"，让人看出"这只是个位置示意"。
 * show_labels=0 时只画几何（世界城市名与省名都不画），跟全局标注开关联动。 */
void paint_reference_map(Raster *rs, const MapView *v, Font *font, int show_labels);

/* 34 个省级行政区常量表的只读访问（地名标签层复用，不重复维护第二份省名表）。
 * 返回 0/1；name 指向静态字符串，lat/lon 为省会坐标。 */
int ref_prov_count(void);
int ref_prov_get(int i, const char **name, double *lat, double *lon);

#endif
