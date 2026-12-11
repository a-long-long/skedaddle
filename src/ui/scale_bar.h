#ifndef SKEDADDLE_SCALE_BAR_H
#define SKEDADDLE_SCALE_BAR_H

#include <math.h>

/* 比例尺标准档位（2026-12-11）。
 *
 * 产品口径：读数只能是下面这串 1/2/5 档位，不再出现 1.1 公里、550 米这类
 * 中间值：
 *   50m, 100m, 200m, 500m, 1km, 2km, 5km, 10km, 20km, 50km,
 *   100km, 200km, 500km, 1000km
 *
 * 横线长度固定为 SK_SCALE_BAR_PX：先算 110 * mpp 对应的实际米数，再选
 * 最接近的标准档位作为读数。档位与横线是近似对应（固定长度无法同时满足
 * 任意 mpp 与 1/2/5 整数档位）；C 自绘（chrome.c）与 Qt
 * （map_canvas.cpp）共用同一套取档逻辑。
 */
#define SK_SCALE_BAR_PX       110
#define SK_SCALE_BAR_MIN_M    50.0
#define SK_SCALE_BAR_MAX_M    1000000.0

/* 返回当前 mpp 下应显示的标准档位距离（米）。 */
static inline double sk_scale_bar_dist(double mpp)
{
    if (!(mpp > 0.0)) return 0.0;

    const double target = (double)SK_SCALE_BAR_PX * mpp;
    if (target <= SK_SCALE_BAR_MIN_M) return SK_SCALE_BAR_MIN_M;
    if (target >= SK_SCALE_BAR_MAX_M) return SK_SCALE_BAR_MAX_M;

    /* 1/2/5 档位：取最接近 target 的一档（线性中点 1.5/3.5/7.5）。 */
    const double step = pow(10.0, floor(log10(target)));
    const double rem  = target / step;
    const double mult = (rem < 1.5) ? 1.0
                      : (rem < 3.5) ? 2.0
                      : (rem < 7.5) ? 5.0
                                    : 10.0;
    return mult * step;
}

/* 横线像素长度：产品口径要求定长，缩放时只换读数。 */
static inline int sk_scale_bar_px(double mpp)
{
    return (mpp > 0.0) ? SK_SCALE_BAR_PX : 0;
}

#endif /* SKEDADDLE_SCALE_BAR_H */
