#ifndef SKEDADDLE_DETAIL_POLICY_H
#define SKEDADDLE_DETAIL_POLICY_H

#include <math.h>

/* 地图细节档位（2026-12-14）。
 *
 * 口径与 ui/scale_bar.h 完全一致：取 110px 比例尺横线对应的米数，再量化到
 * 1/2/5 标准档。render 不能反向 include ui，所以这里保留同一份纯数学换算；
 * 阈值只认档位值（50km / 100km / 200km），不硬编码 zoom —— 同一 zoom 在不
 * 同纬度下的真实跨度不同，按 zoom 分级会让"50km 比例尺"显示的细节随纬度漂。
 *
 * 三档递进（读数越大，视野越广，画得越简）：
 *   200km+  只留高速/国道（cls<=0）+ 少量高级别地名
 *   100km+  主干（cls<=1）+ 省名 / 中等数量地名
 *   50km+   面/线开始出现 + 市名 / 较详地名，道路按既有 zoom 逻辑
 *   <50km   完全交给既有 zoom 逻辑（z9/z11/z13 的回归判据不受影响）
 */
typedef enum {
    SK_DETAIL_FAR  = 0,  /* >= 200km */
    SK_DETAIL_MID  = 1,  /* >= 100km */
    SK_DETAIL_NEAR = 2,  /* >= 50km  */
    SK_DETAIL_FULL = 3   /* < 50km   */
} DetailTier;

#define SK_DETAIL_SCALE_50KM   50000.0
#define SK_DETAIL_SCALE_100KM 100000.0
#define SK_DETAIL_SCALE_200KM 200000.0

/* 110px 比例尺横线对应的标准档位距离（米）。与 sk_scale_bar_dist 同算法。 */
static inline double sk_detail_scale_m(double lat, double zoom)
{
    double mpp = (40075016.686 * cos(lat * 3.14159265358979 / 180.0)) /
                 (256.0 * pow(2.0, zoom));
    if (!(mpp > 0.0)) return 0.0;
    double target = 110.0 * mpp;
    if (target <= 50.0) return 50.0;
    if (target >= 1000000.0) return 1000000.0;
    double step = pow(10.0, floor(log10(target)));
    double rem  = target / step;
    double mult = (rem < 1.5) ? 1.0
                : (rem < 3.5) ? 2.0
                : (rem < 7.5) ? 5.0 : 10.0;
    return mult * step;
}

static inline DetailTier sk_detail_tier(double scale_m)
{
    if (scale_m >= SK_DETAIL_SCALE_200KM) return SK_DETAIL_FAR;
    if (scale_m >= SK_DETAIL_SCALE_100KM) return SK_DETAIL_MID;
    if (scale_m >= SK_DETAIL_SCALE_50KM)  return SK_DETAIL_NEAR;
    return SK_DETAIL_FULL;
}

/* 道路等级上限：cls 越小等级越高（RC_MOTORWAY=0 / RC_PRIMARY=1 …）。
 * ★ 只收紧不放宽：串行路径原本 eff=1 的 50km 档不会被这里抬到 2，
 *   因此 z9 及更细的既有渲染保持逐像素不变。 */
static inline int sk_detail_road_eff_cap(double scale_m, int eff)
{
    DetailTier t = sk_detail_tier(scale_m);
    if (t == SK_DETAIL_FAR && eff > 0) return 0;
    if (t == SK_DETAIL_MID && eff > 1) return 1;
    return eff;
}

/* 地名候选数：高倍档候选在广域视口里只会互相抢避让格，适当截断。
 * 200km 留 80、100km 留 200、50km 留 600；<50km 用 zoom_policy 原值。 */
static inline int sk_detail_top_n(double scale_m, int base)
{
    DetailTier t = sk_detail_tier(scale_m);
    if (t == SK_DETAIL_FAR)  return 80;
    if (t == SK_DETAIL_MID)  return 200;
    if (t == SK_DETAIL_NEAR) return (base < 600) ? base : 600;
    return base;
}

#endif /* SKEDADDLE_DETAIL_POLICY_H */
