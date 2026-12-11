/* main_window_rightcol.cpp — 右栏按钮实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的 buildRightCol：右栏竖排图标按钮组
 *   （放大/缩小/定位/昼夜/坐标网/轨迹面板/途经点/卫星/外部信号/主菜单）
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_icon_button.hpp"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "map/map_view.h"
#include "ui/window.h"
#include "utils/plat.h"    /* sk_now_ms：按钮缩放也进入短暂交互态 */

#include <QWidget>
#include <QVBoxLayout>
#include <QToolButton>
#include <QMenu>
#include <QAction>

/* ---------------- 右栏竖排按钮组 ---------------- */

void MainWindow::buildRightCol()
{
    m_rightOverlay = new QWidget(m_canvas);
    m_rightOverlay->setObjectName(QStringLiteral("rightOverlay"));
    /* 透明容器：不画背景，只承载按钮 */
    m_rightOverlay->setAttribute(Qt::WA_TranslucentBackground);
    m_rightOverlay->setAutoFillBackground(false);

    QVBoxLayout *vl = new QVBoxLayout(m_rightOverlay);
    vl->setContentsMargins(0, 0, 0, 0);
    vl->setSpacing(4);

    auto bigbtn = [](Qt::IconKind kind, const QString &tip) {
        /* IconButton：自绘矢量图标（不依赖字体）+ 鼠标悬停提示。
           不用 QToolButton::setIcon：那个的图标尺寸由 style 决定，
           图标会被画到按钮一角（实测放大镜只剩左上角）。 */
        IconButton *b = new IconButton(kind, tip);
        return b;
    };

    m_zin  = bigbtn(Qt::IconKind::ZoomIn,  trc("放大"));
    m_zout = bigbtn(Qt::IconKind::ZoomOut, trc("缩小"));
    m_loc  = bigbtn(Qt::IconKind::Locate,  trc("定位到关注点"));
    m_dayBtn = bigbtn(Qt::IconKind::DayNight, trc("昼 / 夜 切换"));

    connect(m_zin, &QToolButton::clicked, this, [this]() {
        mv_zoom_at(&m_a->view, 1.0, m_a->view.w / 2, m_a->view.h / 2);
        mv_clamp_zoom(&m_a->view, 3.0, 19.0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
    });
    connect(m_zout, &QToolButton::clicked, this, [this]() {
        mv_zoom_at(&m_a->view, -1.0, m_a->view.w / 2, m_a->view.h / 2);
        mv_clamp_zoom(&m_a->view, 3.0, 19.0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
    });
    connect(m_loc, &QToolButton::clicked, this, [this]() { locate(); });
    connect(m_dayBtn, &QToolButton::clicked, this, [this]() {
        cycleDayNight();
    });

    /* 坐标网按钮：纯**开关**（2026-11-22 改）：点击只切换网格显隐，按钮可勾选
     * （亮起 = 网格开着）。坐标系（大地基准）与网格类型（经纬网/方里格）都收进
     * ☰「设置」菜单选择——上一版"左键循环坐标系"把开/关和坐标系搅在一个按钮里，
     * 想关网格得点满一圈；现在循环取消，唯一遗留入口是设置菜单（radio）。
     * 按钮只显示图标（不写"关"或坐标系名，避免遮挡右栏），状态由勾选态 +
     * 悬停提示承载。 */
    m_gridBtn = bigbtn(Qt::IconKind::Grid, trc("坐标网"));
    m_gridBtn->setCheckable(true);    /* 勾选态 = 网格开关态（setShowGrid 统一同步） */
    m_gridBtn->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_gridBtn->setFixedSize(IconButton::kSize, IconButton::kSize);
    connect(m_gridBtn, &QToolButton::clicked, this, [this]() {
        setShowGrid(!m_canvas->isGridOn());
    });
    /* 右键菜单：只留网格开关（坐标系选择已收进「设置」菜单） */
    m_gridCtx = new QMenu(this);
    m_gridShowAct = m_gridCtx->addAction(trc("显示坐标网"));
    m_gridShowAct->setCheckable(true);
    connect(m_gridShowAct, &QAction::triggered, this, [this]() {
        setShowGrid(!m_canvas->isGridOn());
    });
    m_gridBtn->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_gridBtn, &QWidget::customContextMenuRequested, this,
            [this](const QPoint &p) {
                if (!m_gridCtx) return;
                syncGridToggleUi();
                m_gridCtx->popup(m_gridBtn->mapToGlobal(p));
            });
    syncGridToggleUi();
    updateGridBtn();

    /* 轨迹 / 收藏面板开关（可勾选：亮起 = 面板开着）。
     * 和缩放/定位/昼夜那组"操作地图"的分开，与坐标网之间空一档。 */
    m_trackBtn = bigbtn(Qt::IconKind::Track, trc("轨迹 / 收藏（导入 GPX）"));
    m_trackBtn->setCheckable(true);
    connect(m_trackBtn, &QToolButton::toggled, this, [this](bool) {
        toggleTrackPanel();
    });

    /* 途经点面板开关（可勾选：亮起 = 面板开着 = 拾取模式开，点地图即加途经点）。
     * 与轨迹面板同一套路：浮层贴在右栏左边，避免遮挡地图主体。 */
    m_viaBtn = bigbtn(Qt::IconKind::Via, trc("途经点（面板开着时点地图添加）"));
    m_viaBtn->setCheckable(true);
    connect(m_viaBtn, &QToolButton::toggled, this, [this](bool) {
        toggleViaPanel();
    });

    /* 卫星天顶图按钮（可勾选：亮起 = 天顶图开着）。
     * 与坐标网/轨迹/途经点同一套路：点击切换 MapCanvas 浮层 + 持久化。
     * 数据优先接系统定位后端（HAVE_QT_POSITIONING），无源时由模拟星座兜底。 */
    m_satBtn = bigbtn(Qt::IconKind::Satellite, trc("卫星天顶图（信号强弱 / 定位状态）"));
    m_satBtn->setCheckable(true);
    connect(m_satBtn, &QToolButton::toggled, this, [this](bool) {
        toggleSatellite();
    });

    /* 外部信号接入按钮（可勾选：亮起 = 从外部 GNSS/蓝牙 GPS 接收机经
     * TCP/UDP/串口接 NMEA，作为「我的位置」并接管天顶图真实卫星）。
     * 与卫星按钮同一套路：点击开关 + 持久化（extsig_on）。 */
    m_extBtn = bigbtn(Qt::IconKind::Signal, trc("外部信号（NMEA 定位接入）"));
    m_extBtn->setCheckable(true);
    connect(m_extBtn, &QToolButton::toggled, this, [this](bool) {
        toggleExtSignal();
    });

    /* 菜单按钮：弹出与菜单栏同一份 QMenu。
       Qt 5.11 的 popup 只有 (pos, at) 两参，用 sizeHint 把菜单定位到按钮左侧，
       避免从最底钮向下弹出超出屏幕。 */
    m_menuBtn = bigbtn(Qt::IconKind::Menu, trc("主菜单"));
    connect(m_menuBtn, &QToolButton::clicked, this, [this]() {
        if (!m_menuMain) return;
        QPoint p = m_menuBtn->mapToGlobal(m_menuBtn->rect().topLeft());
        p.rx() -= m_menuMain->sizeHint().width();
        m_menuMain->popup(p);
    });

    vl->addWidget(m_zin);
    vl->addWidget(m_zout);
    vl->addSpacing(6);
    vl->addWidget(m_loc);
    vl->addWidget(m_dayBtn);
    vl->addSpacing(6);
    vl->addWidget(m_gridBtn);
    vl->addSpacing(6);
    vl->addWidget(m_trackBtn);
    vl->addWidget(m_viaBtn);
    vl->addWidget(m_satBtn);
    vl->addWidget(m_extBtn);
    vl->addWidget(m_menuBtn);

    /* 外观：底板/边框/悬停高亮全部由 IconButton::paintEvent 自绘
       （所以这里**不设样式表** —— 样式表会盖掉自绘的底板）。 */
    /* 右对齐：网格按钮带文字较宽，其余图标按钮靠右、与画布右沿对齐更整齐 */
    for (QWidget *w : m_rightOverlay->findChildren<QWidget *>())
        vl->setAlignment(w, Qt::AlignRight | Qt::AlignTop);

    m_rightOverlay->adjustSize();
    m_rightOverlay->raise();

    /* 画布尺寸变了要重新贴位置（画布是浮层的 parent） */
    m_canvas->installEventFilter(this);
    layoutOverlays();
}
