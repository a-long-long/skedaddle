#ifndef SKEDADDLE_ZOOM_POLICY_H
#define SKEDADDLE_ZOOM_POLICY_H

/* zoom → 视觉细节与渲染数量的唯一决策表。
 *
 * 以前这些值散在各 painter 里：POI 半径在 labels.c、路宽在 paint.c、
 * Top-N 在 SQL、路名上限根本没有。结果就是"放大后符号不变大、要素数量
 * 也不跟着比例尺走"。这里把两件事收在一张表里：
 *   detail_pct     —— 画多大（半径 / 线宽），高倍档放大；
 *   label_top_n    —— 地名候选取多少；
 *   road_label_cap —— 路名/线名最多画多少条。
 *
 * z<14 全部保持历史值（detail_pct=100、Top-N=1200、路名不设限），
 * 因此 z9/z11/z13 的确定性回归阈值不受影响。 */
typedef struct {
    int detail_pct;      /* 100 / 125 / 150 / 175 */
    int label_top_n;     /* 地名 SQL + 外部 POI 共用名额 */
    int road_label_cap;  /* 0=不画，-1=不限，>0=上限 */
} ZoomPolicy;

static inline void zoom_policy_for(double zoom, ZoomPolicy *out)
{
    if (!out) return;
    if (zoom < 14.0) {
        out->detail_pct     = 100;
        out->label_top_n    = 1200;
        out->road_label_cap = (zoom < 12.0) ? 0 : 512;
    } else if (zoom < 16.0) {
        out->detail_pct     = 125;
        out->label_top_n    = 600;
        out->road_label_cap = 768;
    } else if (zoom < 18.0) {
        out->detail_pct     = 150;
        out->label_top_n    = 800;
        out->road_label_cap = 1024;
    } else {
        out->detail_pct     = 175;
        out->label_top_n    = 1000;
        out->road_label_cap = 1536;
    }
}

/* 线宽不能无限胖：道路/路线/轨迹统一钳到 8px，保证高倍档仍像地图。 */
static inline int zoom_scaled_width(int base, int detail_pct)
{
    if (base <= 1) return 1;
    int w = (base * detail_pct + 50) / 100;
    if (w < 1) w = 1;
    if (w > 8) w = 8;
    return w;
}

/* POI 图标允许更大一点（十字/方块要分得清），但不超过 12px 半径。 */
static inline int zoom_scaled_radius(int base, int detail_pct)
{
    int r = (base * detail_pct + 50) / 100;
    if (r < 2) r = 2;
    if (r > 12) r = 12;
    return r;
}

#endif  /* SKEDADDLE_ZOOM_POLICY_H */
