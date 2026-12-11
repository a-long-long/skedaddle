#ifndef SKEDADDLE_QT_MAP_CANVAS_H
#define SKEDADDLE_QT_MAP_CANVAS_H

/* Qt 前端的地图画布。
 *
 * 分层原则（Qt 迁移的核心约束）：**C 渲染核心一行不动**。每帧仍走
 * app_render_to_buf()——它把光栅/标注/路线全部画进调用方持有的 32bpp
 * 像素缓冲；本类只负责把这块缓冲包成 QImage 贴到 QWidget 上，再用
 * QPainter 画比例尺/指北针两个地图附件。
 *
 * ★ Qt 前端**不链 SDL**：画布缓冲是自己 malloc 的 uint32_t 数组，格式固定
 *   为 0x00RRGGBB（与 QImage::Format_RGB32 的内存布局一致，小端机上就是
 *   字节序 B,G,R,X——第 4 字节不用）。app_render_to_buf 收的是
 *   (rmask,gmask,bmask,amask)，这里传 0x00FF0000/0x0000FF00/0x000000FF/
 *   0x00000000（无 alpha 通道，alpha 恒为 0）。
 *   ⚠️ 踩过的坑：RGBA8888 ⇒ 整帧黑屏（alpha=0 全透明）；RGBX8888 ⇒
 *   红蓝互换（字节序想当然）。用 RGB32 + 忽略第 4 字节最稳。
 */
#include <QWidget>
#include <QImage>
#include <functional>   /* m_onViaPicked 回调（避开 Qt 信号槽/moc） */

#include "satellite_model.h"   /* SkSatelliteModel：卫星天顶图数据层 */
#include "ui/scale_bar.h"      /* 比例尺标准档位与横线长度（C/Qt 共用） */

extern "C" {
#include "ui/window.h"      /* App / app_* / mv_* 全在这里 */
#include "utils/datum.h"    /* DatumId：drawGraticuleGK 参数 */
}

class MainWindow;

/* 网格刻度标签的画布内钳位（纯几何，供 --ui-test 断言）。
 * (ex,ey) 是线端点/标签基准位置，lw 是文字宽、asc 是字体 ascent；
 * 端点出画 ⇒ false（不画标签，否则全挤在角落叠字）；否则输出左上/基线
 * 坐标，保证文字完整落在 [0,w] × [0,h] 内。 */
bool sk_tick_label_pos(int ex, int ey, int w, int h, int lw, int asc,
                       int *lx, int *ly);

/* 网格线可见段裁剪（Liang-Barsky）：端点常在画布外（投影曲率/旋转），
 * 标签锚点取"可见段"的西端（end=0）或另一端（end=1），而不是原始端点——
 * 否则要么整段文字出画、要么出画端点全挤在角落叠字。
 * 返回 false = 线段完全不可见（不画标签）。 */
bool sk_tick_anchor(int x1, int y1, int x2, int y2, int w, int h,
                    int end, int *ax, int *ay);

/* 方里格 nice 步长（米）：与比例尺标准档位同一套 1/2/5 换算，
 * 保证网格刻度与左下角比例尺读数一致。 */
double sk_scale_dist(double mpp);

/* 方里格步长（米）：跟随 sk_scale_dist 的 nice 读数，下限 1 公里 ——
 * 比例尺 1 公里时刻度 1 公里；500m/200m/100m/50m 时不再细分，
 * 恒为 1 公里一个方格（不再出现 500m/200m 步长重复标同一公里数）。 */
double sk_gk_step_from_scale(double mpp);

class MapCanvas : public QWidget {
public:
    MapCanvas(App *a, MainWindow *mw, QWidget *parent = nullptr);
    ~MapCanvas() override;

    /* 主循环节奏：收割算路结果 / 推进模拟车头 / 按需重渲染 */
    void tick();
    /* 立即渲染一帧（渲染进自有像素缓冲并请求重绘） */
    void renderNow();

    /* 状态文本：原先喂给 Qt 状态栏，现由画布浮层 drawRouteInfo 复用 */
    QString statusText() const;
    /* 路线摘要（里程 / 时间 / 模拟进度） */
    QString summaryText() const;
    /* 无人值守截图（--shot 用）：确保渲染最新并抓取整个画布 */
    QImage grabMap();
    /* 右下角读数的那一行文本（按所选基准换算 + 基准短名前缀）。
     * 单独抽成公开方法是为了让 --ui-test 能断言"切基准确实改了读数"——
     * 直接对绘制结果做 OCR/像素比对既脆又测不到文案。 */
    QString cursorCoordsText() const;

protected:
    void paintEvent(QPaintEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

private:
    void ensureBuffer(int w, int h);
    void drawScaleBar(QPainter &p);
    void drawNoMapHint(QPainter &p); /* 拖动经过无图区时画提示条 */
    void drawCompass(QPainter &p);
    void drawGraticule(QPainter &p);             /* 坐标网格叠加层：WGS84=经纬网，其余=方里格 */
    void drawGraticuleGK(QPainter &p, DatumId id); /* 方里格（高斯公里网，非 WGS84 坐标系） */
    void drawCursorCoords(QPainter &p); /* 右下角：光标处经纬度（无光标则显示中心点） */
    void drawRouteInfo(QPainter &p);   /* 左下角：路线里程 / 算路状态（替代被取消的状态栏） */
    void drawSkyPlot(QPainter &p);     /* 右上角：卫星天顶图（方位角/仰角投影 + 信号强弱） */

public:
    /* 坐标网开关：Qt 端叠加层，C 渲染核心不参与 */
    void setShowGrid(bool v);
    bool isGridOn() const { return m_showGrid; }   /* 坐标网是否开启（右栏按钮循环切换用） */

    /* 卫星天顶图浮层开关（右栏「卫星」按钮 / --satellite 用） */
    void setShowSatellite(bool v);
    bool isSatelliteOn() const { return m_showSatellite; }
    SkSatelliteModel *satModel() const { return m_satModel; }   /* 真实源接入点（main_window 接 SkSatelliteSource） */

    App        *m_a;
    MainWindow *m_mw;

    /* 自持像素缓冲：app_render_to_buf 的目标，QImage 包住它（不复制） */
    uint32_t   *m_px = nullptr;
    int         m_px_w = 0, m_px_h = 0;
    QImage      m_img;             /* 包住 m_px，随缓冲重建 */
    bool        m_valid = false;   /* m_img 与 m_px 同步且内容可用 */
    PaintStats  m_st;
    double      m_frame_ms = 0.0;

    /* 鼠标状态 */
    bool m_panning  = false;
    bool m_rotating = false;
    int  m_pan_dx = 0;   /* 本次拖动累计位移(px)，无图区反馈用 */
    int  m_lastx = 0, m_lasty = 0;
    int  m_downx = 0, m_downy = 0;

    /* 光标位置（右下角坐标显示用）。
     * m_cursor_in=false ⇒ 没收到过鼠标移动事件 ⇒ 显示视口中心坐标。 */
    bool m_cursor_in = false;
    int  m_cursor_x = 0, m_cursor_y = 0;

    /* 指北针命中区（paintEvent 里更新，mousePress 里用） */
    QRect m_compassRect;

    /* 坐标网叠加层开关（右栏「坐标网」按钮控制） */
    bool m_showGrid = false;

    /* 卫星天顶图浮层开关（右栏「卫星」按钮控制；模拟星座兜底，可选接真实源） */
    bool m_showSatellite = false;
    SkSatelliteModel *m_satModel = nullptr;   /* 卫星数据模型（拥有，parent=this） */

    /* 途经点拾取模式：开启后左键点击地图不再设起/终点，而是添加一个途经点。
     * 由「添加途经点」按钮 toggle；m_onViaPicked 在添加后回调（刷新途经点面板）。 */
    bool m_viaPick = false;
    std::function<void(double, double)> m_onViaPicked;

    void setViaPick(bool v) { m_viaPick = v; }
    bool viaPick() const { return m_viaPick; }
};

#endif
