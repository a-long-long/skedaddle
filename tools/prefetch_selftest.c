/* skedaddle_prefetch_selftest —— 方向性预取 bbox 的纯数值验收
 *
 * 为什么要单开一个：预取的"前方多读、后方少读"全靠一个轴对齐 bbox 近似，
 * 符号/分量写反了画面照样能出来（只是预取错方向），靠看截图发现不了。
 * 这里直接对 mapset_prefetch_bbox() 做断言：
 *   · 无方向时与旧行为（四周各扩 50%）一致；
 *   · 朝北/东/南/西时，对应方向的边距必须严格大于反方向；
 *   · 前方:后方 的比例符合 ahead/behind 参数；
 *   · 全球视野下不溢出 int32、不越出合法经纬度。
 *
 * 用法：./skedaddle_prefetch_selftest   （全过打印 PREFETCH-OK）
 */
#include "map/mapset.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>

static int g_fail = 0;
#define CHECK(cond, msg) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "ASSERT-FAIL %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_fail++;                                                            \
    }                                                                        \
} while (0)

static int64_t m_north(const int32_t vb[4], const int32_t o[4]) { return (int64_t)o[2] - vb[2]; }
static int64_t m_south(const int32_t vb[4], const int32_t o[4]) { return (int64_t)vb[0] - o[0]; }
static int64_t m_east (const int32_t vb[4], const int32_t o[4]) { return (int64_t)o[3] - vb[3]; }
static int64_t m_west (const int32_t vb[4], const int32_t o[4]) { return (int64_t)vb[1] - o[1]; }

/* 北京附近一个 0.2°×0.2° 的视口（e7）。 */
static const int32_t VB[4] = {
    398000000, 116300000, 400000000, 116500000
};

static void case_no_dir_symmetric(void)
{
    MapPrefetch pf = { -1.0, 0.0, 0.5, 0.5 };
    int32_t o[4];
    mapset_prefetch_bbox(VB, &pf, o);

    /* 旧行为：m=(lat1-lat0)/2, mn=(lon1-lon0)/2，四周对称。 */
    int64_t want_lat = ((int64_t)VB[2] - VB[0]) / 2;
    int64_t want_lon = ((int64_t)VB[3] - VB[1]) / 2;
    CHECK(llabs(m_north(VB, o) - want_lat) <= 1, "无方向：北边距应为视口半高");
    CHECK(llabs(m_south(VB, o) - want_lat) <= 1, "无方向：南边距应为视口半高");
    CHECK(llabs(m_east (VB, o) - want_lon) <= 1, "无方向：东边距应为视口半宽");
    CHECK(llabs(m_west (VB, o) - want_lon) <= 1, "无方向：西边距应为视口半宽");
}

/* dir 为 0/90/180/270 时：
 *   · 前方边距应是反方向的 ahead/behind = 4 倍；
 *   · 侧向边距应约等于 side=0.5 屏（经度方向要按 cos(lat) 折算）。 */
static void case_cardinal(double dir, const char *name)
{
    MapPrefetch pf = { dir, 1.0, 0.25, 0.5 };
    int32_t o[4];
    mapset_prefetch_bbox(VB, &pf, o);

    int64_t fwd = 0, back = 0, side_a = 0, side_b = 0;
    double coslat = cos(((double)VB[0] + VB[2]) * 0.5e-7 * M_PI / 180.0);
    int64_t dlat = (int64_t)VB[2] - VB[0];
    int64_t want_lat_side = (int64_t)(dlat * 0.5);
    int64_t want_lon_side = (int64_t)(dlat * 0.5 / coslat);

    if (dir == 0.0) {
        fwd = m_north(VB, o); back = m_south(VB, o);
        side_a = m_east(VB, o); side_b = m_west(VB, o);
        CHECK(llabs(side_a - want_lon_side) <= want_lon_side / 50 + 1, name);
        CHECK(llabs(side_b - want_lon_side) <= want_lon_side / 50 + 1, name);
    } else if (dir == 90.0) {
        fwd = m_east(VB, o); back = m_west(VB, o);
        side_a = m_north(VB, o); side_b = m_south(VB, o);
        CHECK(llabs(side_a - want_lat_side) <= want_lat_side / 50 + 1, name);
        CHECK(llabs(side_b - want_lat_side) <= want_lat_side / 50 + 1, name);
    } else if (dir == 180.0) {
        fwd = m_south(VB, o); back = m_north(VB, o);
        side_a = m_east(VB, o); side_b = m_west(VB, o);
        CHECK(llabs(side_a - want_lon_side) <= want_lon_side / 50 + 1, name);
        CHECK(llabs(side_b - want_lon_side) <= want_lon_side / 50 + 1, name);
    } else {
        fwd = m_west(VB, o); back = m_east(VB, o);
        side_a = m_north(VB, o); side_b = m_south(VB, o);
        CHECK(llabs(side_a - want_lat_side) <= want_lat_side / 50 + 1, name);
        CHECK(llabs(side_b - want_lat_side) <= want_lat_side / 50 + 1, name);
    }

    CHECK(fwd > back, name);
    /* 1.0/0.25 = 4；允许 2% 的取整误差。 */
    double ratio = (double)fwd / (double)(back > 0 ? back : 1);
    CHECK(fabs(ratio - 4.0) < 0.08, name);
}

static void case_clamp_world(void)
{
    /* 全球视野：旧实现用 int32 算半宽会溢出。新实现必须夹到合法范围。 */
    const int32_t world[4] = { -900000000, -1800000000, 900000000, 1800000000 };
    MapPrefetch pf = { 45.0, 1.0, 0.25, 0.5 };
    int32_t o[4];
    mapset_prefetch_bbox(world, &pf, o);
    CHECK(o[0] >= -900000000 && o[2] <= 900000000, "纬度必须夹在 ±90°");
    CHECK(o[1] >= -1800000000 && o[3] <= 1800000000, "经度必须夹在 ±180°");
    CHECK(o[0] <= o[2] && o[1] <= o[3], "bbox 必须有序");
}

int main(void)
{
    case_no_dir_symmetric();
    case_cardinal(0.0,   "朝北：北边距应大于南边距（比例约 2:1）");
    case_cardinal(90.0,  "朝东：东边距应大于西边距（比例约 2:1）");
    case_cardinal(180.0, "朝南：南边距应大于北边距（比例约 2:1）");
    case_cardinal(270.0, "朝西：西边距应大于东边距（比例约 2:1）");
    case_clamp_world();

    if (g_fail) {
        fprintf(stderr, "PREFETCH-FAIL %d\n", g_fail);
        return 1;
    }
    printf("PREFETCH-OK 方向性预取 bbox 前后比例、对称退化、全球夹紧全部通过\n");
    return 0;
}
