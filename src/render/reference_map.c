#include "render/reference_map.h"

#include "render/paint.h"   /* paint_marker：画省会圆点；paint_thick_line：画省界 */
#include "render/reference_boundary_data.h"   /* RB_COORDS / RB_SEGS / RB_PROV（真实省界数据） */
#include "render/world_basemap.h"             /* 全世界陆地/国界/城市（products/world_basemap.bin） */

/* ---------------------------------------------------------------------------
 * 全国 34 省级行政区的省会/首府坐标表 —— 参照底图的唯一数据源。
 *
 * 这份表与 map/coverage.c 的 CAPITAL[] 是同一组地理事实，但**刻意分开维护**：
 * coverage.c 那份是 map 层做"这是哪 / 该下哪块"反查用的（id 是下载叶子名）；
 * 这份是 render 层画"位置示意"用的（只需要省名 + 经纬度）。render 反向依赖
 * map 会破坏模块方向（render→map 是允许的，但 map 的 static 表拿不到），
 * 所以这里自带一份。两份表的坐标必须一致——改一处要同步另一处，见下方注释。
 *
 * 精度：省会坐标到 0.001°（约 100 m）就够了——参照底图只是告诉用户"大致在哪个省"，
 * 不是精确定位。港澳台按规范写全称（与 coverage.c 的 PROV_CN 口径一致）。
 * ------------------------------------------------------------------------- */
typedef struct { const char *name; double lat, lon; } RefProv;
static const RefProv REF_PROVS[] = {
    /* ── 与 coverage.c CAPITAL[] 逐行对应（坐标必须一致）── */
    { "北京",     39.905, 116.391 },
    { "天津",     39.085, 117.199 },
    { "河北",     38.042, 114.515 },
    { "山西",     37.870, 112.549 },
    { "内蒙古",   40.842, 111.749 },
    { "辽宁",     41.805, 123.431 },
    { "吉林",     43.817, 125.324 },
    { "黑龙江",   45.757, 126.642 },
    { "上海",     31.230, 121.474 },
    { "江苏",     32.060, 118.797 },
    { "浙江",     30.274, 120.155 },
    { "安徽",     31.820, 117.227 },
    { "福建",     26.074, 119.297 },
    { "江西",     28.682, 115.858 },
    { "山东",     36.651, 117.120 },
    { "河南",     34.747, 113.625 },
    { "湖北",     30.593, 114.306 },
    { "湖南",     28.228, 112.939 },
    { "广东",     23.129, 113.264 },
    { "广西",     22.817, 108.367 },
    { "海南",     20.044, 110.199 },
    { "重庆",     29.563, 106.551 },
    { "四川",     30.573, 104.066 },
    { "贵州",     26.647, 106.630 },
    { "云南",     25.038, 102.718 },
    { "西藏",     29.652,  91.132 },
    { "陕西",     34.341, 108.940 },
    { "甘肃",     36.061, 103.834 },
    { "青海",     36.617, 101.778 },
    { "宁夏",     38.487, 106.231 },
    { "新疆",     43.826,  87.617 },
    { "中国香港", 22.320, 114.173 },
    { "中国澳门", 22.199, 113.544 },
    { "中国台湾", 25.033, 121.565 },
};
#define REF_N (sizeof(REF_PROVS) / sizeof(REF_PROVS[0]))

int ref_prov_count(void)
{
    return (int)REF_N;
}

int ref_prov_get(int i, const char **name, double *lat, double *lon)
{
    if (i < 0 || (size_t)i >= REF_N) return 0;
    if (name) *name = REF_PROVS[i].name;
    if (lat)  *lat  = REF_PROVS[i].lat;
    if (lon)  *lon  = REF_PROVS[i].lon;
    return 1;
}

void paint_reference_map(Raster *rs, const MapView *v, Font *font, int show_labels)
{
    if (!rs || !v) return;

    /* ---- 世界底图：陆地色块 + 海岸线 + 国界 + 主要城市 ----
     *
     * 画在最下面：它是"底"里的"底"。数据来自 products/world_basemap.bin
     * （Natural Earth 50m，约 560 KB），缺失时这一层静默跳过，省界照常画。
     *
     * ★ 这里不做 zoom 门控：底图本身按需裁剪，缩略视图下画的是大洲轮廓，
     *   放大后画的是眼前那一小块。真正决定"要不要画"的是调用方的 hits==0。 */
    world_basemap_paint(rs, v, font, show_labels);

    MvProj pr;
    mv_proj_begin(v, &pr);

    /* ---- 省界轮廓（真实数据，来自 reference_boundary_data.h）----
     *
     * 在省会点之前画：线垫底、点浮上。颜色用弱灰蓝（120/130/140），
     * 与"位置示意"的定位一致——不能跟真实路网抢视觉。
     *
     * 画法：逐省、逐段环，把环上相邻点投影后用 paint_thick_line 连起来。
     * 环首尾是 GeoJSON 自带闭合的，不需要我们补闭合边。
     *
     * 视口裁剪：整条环的所有点若都投影到画面外（粗略用 x/y 的范围判断），
     * 整环跳过。24,950 个点 × 每视口一次投影，在 1080p 上完全吃得消。 */
    for (int s = 0; s < RB_N_SEGS; s++) {
        int base = RB_SEGS[s].base;
        int n    = RB_SEGS[s].n;
        if (n < 2) continue;

        int px = 0, py = 0, has_prev = 0;
        for (int i = 0; i < n; i++) {
            int32_t lon_e7 = RB_COORDS[(base + i) * 2];
            int32_t lat_e7 = RB_COORDS[(base + i) * 2 + 1];
            int x, y;
            mv_proj_e7(&pr, lat_e7, lon_e7, &x, &y);

            /* 粗略裁剪：点离画面太远就断开线（不连到画面外的点） */
            if (x < -20 || x > v->w + 20 || y < -20 || y > v->h + 20) {
                has_prev = 0;
                continue;
            }
            if (has_prev)
                paint_thick_line(rs, px, py, x, y, 1, 120u | (130u << 8) | (140u << 16) | (255u << 24));
            px = x; py = y; has_prev = 1;
        }
    }

    for (size_t i = 0; i < REF_N; i++) {
        const RefProv *p = &REF_PROVS[i];
        int x, y;
        mv_proj(&pr, p->lat, p->lon, &x, &y);

        /* 视口外整省跳过：连点带名都不画。省名文字约占 60px 宽、16px 高，
         * 按外扩一个文字框做粗裁剪，避免文字画到画面外一半还露个头。 */
        if (x < -80 || x > v->w + 80 || y < -40 || y > v->h + 40)
            continue;

        /* 省会圆点：3px 半径，灰蓝 */
        paint_marker(rs, x, y, 3, 130, 140, 150);

        /* 省名标注：画在点的右上方，带黑影提高可读性。 */
        if (font && show_labels) {
            int tx = x + 6, ty = y - 6;
            /* 灰蓝小字，故意弱（参照底图不能跟真实路网抢视觉） */
            font_draw(font, rs, tx, ty, p->name, 110, 120, 130, 1 /* shadow */);
        }
    }
}
