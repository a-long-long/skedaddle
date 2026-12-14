/* skedaddle_detail_policy_selftest —— 50/100/200km 细节分级的确定性判据
 *
 * 档位口径必须与 ui/scale_bar.h 完全一致：在 lat=40° 下，zoom 6/7/8 分别
 * 对应 200km / 100km / 50km 的标准档（zoom 9 ≈ 20km，已进入 FULL 档）。
 * 这里直接调 render/detail_policy.h 的生产函数，不在自测里复刻数学。
 *
 * 判据分三层：档位归类、道路等级收紧、地名候选数；再带一条负向对照 ——
 * 把 50km 错送进 200km 档时，收紧必须消失（否则阈值恒定，判据没有分辨力）。
 */

#include "render/detail_policy.h"

#include <stdio.h>
#include <math.h>

static int g_fails;

static void eqi(const char *tag, int got, int want)
{
    if (got == want) return;
    printf("MISMATCH %-24s 得到[%d] 期望[%d]\n", tag, got, want);
    g_fails++;
}

static void eqd(const char *tag, double got, double want)
{
    if (fabs(got - want) <= 1.0) return;
    printf("MISMATCH %-24s 得到[%.0f] 期望[%.0f]\n", tag, got, want);
    g_fails++;
}

int main(void)
{
    /* lat=40°：110px×mpp 恰好落在 200/100/50/20km 四档 */
    const double s200 = sk_detail_scale_m(40.0, 6.0);
    const double s100 = sk_detail_scale_m(40.0, 7.0);
    const double s50  = sk_detail_scale_m(40.0, 8.0);
    const double s20  = sk_detail_scale_m(40.0, 9.0);

    eqd("scale zoom6",  s200, 200000.0);
    eqd("scale zoom7",  s100, 100000.0);
    eqd("scale zoom8",  s50,   50000.0);
    eqd("scale zoom9",  s20,   20000.0);

    eqi("tier 200km", (int)sk_detail_tier(s200), (int)SK_DETAIL_FAR);
    eqi("tier 100km", (int)sk_detail_tier(s100), (int)SK_DETAIL_MID);
    eqi("tier 50km",  (int)sk_detail_tier(s50),  (int)SK_DETAIL_NEAR);
    eqi("tier 20km",  (int)sk_detail_tier(s20),  (int)SK_DETAIL_FULL);

    /* 道路：越广越只留高等级；50km 及以下不放宽也不收紧。 */
    eqi("road eff 200km", sk_detail_road_eff_cap(s200, 4), 0);
    eqi("road eff 100km", sk_detail_road_eff_cap(s100, 4), 1);
    eqi("road eff 50km",  sk_detail_road_eff_cap(s50,  4), 4);
    eqi("road eff 20km",  sk_detail_road_eff_cap(s20,  3), 3);

    /* 候选数：80 / 200 / 600 / zoom_policy 原值 */
    eqi("topn 200km", sk_detail_top_n(s200, 1200),  80);
    eqi("topn 100km", sk_detail_top_n(s100, 1200), 200);
    eqi("topn 50km",  sk_detail_top_n(s50,  1200), 600);
    eqi("topn 20km",  sk_detail_top_n(s20,  1200), 1200);

    /* 负向对照：50km 送进 200km 档不该被收紧；若误判则会得到 0。 */
    eqi("negative 50km", sk_detail_road_eff_cap(s50, 4), 4);

    if (g_fails) {
        printf("DETAIL-POLICY-FAIL (%d)\n", g_fails);
        return 1;
    }
    printf("DETAIL-POLICY-OK\n");
    return 0;
}
