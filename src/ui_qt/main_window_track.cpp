/* main_window_track.cpp — 轨迹/收藏面板实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的轨迹/收藏相关方法：
 *   toggleTrackPanel / refreshTrackPanel / openTrackPanelForShot
 *   importGpx / exportGpx / favCenter / gpxDelTrack / gpxDelFav / locateGpxRow
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 *   拆的原因：main_window.cpp 已 2,228 行，轨迹面板是自包含的功能域。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "ui/window.h"

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QToolButton>
#include <QScrollArea>
#include <QFileDialog>
#include <QColor>
#include <QSignalBlocker>

/* ---------------- 轨迹/收藏面板 ---------------- */

void MainWindow::toggleTrackPanel()
{
    if (!m_trackPanel) {
        m_trackPanel = new QWidget(m_canvas);
        m_trackPanel->setObjectName(QStringLiteral("trackPanel"));
        /* 面板是按需创建的 ⇒ 建出来之后才能给它挂透明度效果
         * （applyOverlayAlpha 会按 m_a->ovl_alpha[OVL_TRACK] 设好）。 */
        /* ★ 定宽而不是最小宽：layoutOverlays 用「右栏 x - 面宽 - 6」定位，
           宽度一飘面板就跑到屏幕左边去（实测：按钮行 + wordWrap 提示的
           sizeHint 能把面板撑到 800+ px）。340 刚好放得下按钮行。 */
        m_trackPanel->setFixedWidth(340);
        /* 样式表由 trackPanelStyle(pct) 生成（底板按浮层透明度淡、文字不透明），
           这里先用当前设置里的值建一次，applyOverlayAlpha 会再刷新。 */
        m_trackPanel->setStyleSheet(trackPanelStyle(m_a->ovl_alpha[OVL_TRACK]));
        QVBoxLayout *vl = new QVBoxLayout(m_trackPanel);
        vl->setContentsMargins(8, 8, 8, 8);
        vl->setSpacing(6);
        m_trackCap = new QLabel(trc("轨迹 / 收藏"), m_trackPanel);
        QFont f = m_trackCap->font(); f.setBold(true); m_trackCap->setFont(f);
        vl->addWidget(m_trackCap);

        QScrollArea *sa = new QScrollArea(m_trackPanel);
        sa->setWidgetResizable(true);
        sa->setFrameShape(QFrame::NoFrame);
        sa->setMaximumHeight(360);
        sa->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        /* ★ 滚动区的 viewport 默认会用调色板画**不透明**底色 ⇒ 面板底板
         *   淡下去之后这一块还是实心的 ⇒ 强制透明。 */
        sa->viewport()->setAttribute(Qt::WA_TranslucentBackground, true);
        m_trackRows = new QWidget(sa);
        m_trackRows->setAttribute(Qt::WA_TranslucentBackground, true);
        QVBoxLayout *rl = new QVBoxLayout(m_trackRows);
        rl->setContentsMargins(2, 2, 2, 2);
        rl->setSpacing(2);
        sa->setWidget(m_trackRows);
        vl->addWidget(sa, 1);

        QHBoxLayout *hb = new QHBoxLayout();
        m_trackImp = new QPushButton(trc("导入 GPX…"), m_trackPanel);
        m_trackExp = new QPushButton(trc("导出全部…"), m_trackPanel);
        m_trackFav = new QPushButton(trc("收藏中心点"), m_trackPanel);
        hb->addWidget(m_trackImp); hb->addWidget(m_trackExp);
        hb->addWidget(m_trackFav);
        hb->addStretch(1);
        vl->addLayout(hb);
        connect(m_trackImp, &QPushButton::clicked, this, [this]() { importGpx(); });
        connect(m_trackExp, &QPushButton::clicked, this, [this]() { exportGpx(); });
        connect(m_trackFav, &QPushButton::clicked, this, [this]() { favCenter(); });
        m_trackPanel->hide();
    }
    /* ★ 用 m_trackPanelOpen 记"逻辑上开没开"，而不是问 isVisible()：
     *   浮层透明度设 0% 时面板**不真的显示**（底板和前景都不画），
     *   若拿 isVisible() 当状态，0% 时再点一次会以为"没开"又去开一次，
     *   开关就乱了。 */
    bool show = !m_trackPanelOpen;
    if (show) refreshTrackPanel();
    m_trackPanelOpen = show;
    m_trackPanel->setVisible(show && m_a->ovl_alpha[OVL_TRACK] > 0);
    /* ★★ 同步按钮勾选态必须**堵信号**：m_trackBtn 是 checkable，且
     *   toggled → toggleTrackPanel（见 buildRightCol）。setChecked 会发 toggled
     *   ⇒ 又调一次 toggleTrackPanel ⇒ 里面再 setChecked（状态这次真变了）⇒
     *   再发 toggled …… 无限递归，每次递归都 refreshTrackPanel 建/删一批控件，
     *   几百层后栈耗尽 ⇒ 在 RtlAllocateHeap 里 SIGSEGV。
     *   （实测：面板第一条 UI 断言就跑成死循环，gdb 里栈深几千层。）
     *   同类写法在整个 Qt 里都成立：setChecked/setValue/setCurrentIndex 前先
     *   QSignalBlocker，除非你就是想递归。 */
    if (m_trackBtn) {
        QSignalBlocker blk(m_trackBtn);
        m_trackBtn->setChecked(show);
    }
    applyOverlayAlpha();   /* 面板刚建好：按浮层透明度刷新底板 */
    layoutOverlays();   /* 面板贴到右栏左边 */
}

void MainWindow::refreshTrackPanel()
{
    if (!m_trackRows) return;
    QVBoxLayout *rl = qobject_cast<QVBoxLayout *>(m_trackRows->layout());
    if (!rl) return;
    /* 清空旧行：行是 QWidget，删它就连它的子布局/子控件一起删 */
    {
        QLayoutItem *child;
        while ((child = rl->takeAt(0)) != nullptr) {
            if (child->widget()) delete child->widget();
            delete child;
        }
    }
    const GpxStore *g = &m_a->gpx;
    auto add_row = [&](int kind, int idx, const QString &text,
                       const QString &tip, const QColor *swatch) {
        QWidget *row = new QWidget(m_trackRows);
        row->setObjectName(QStringLiteral("trkrow"));
        row->setProperty("gpxkind", kind);
        row->setProperty("gpxidx", idx);
        row->setToolTip(tip);
        QHBoxLayout *hl = new QHBoxLayout(row);
        hl->setContentsMargins(4, 2, 4, 2);
        hl->setSpacing(6);
        if (swatch) {
            QLabel *sw = new QLabel(row);
            sw->setFixedSize(12, 12);
            sw->setStyleSheet(QStringLiteral("background:rgb(%1,%2,%3);"
                                             "border:1px solid rgba(0,0,0,110);"
                                             "border-radius:2px;")
                                  .arg(swatch->red()).arg(swatch->green())
                                  .arg(swatch->blue()));
            hl->addWidget(sw);
        }
        QLabel *lb = new QLabel(text, row);
        lb->setToolTip(tip);
        hl->addWidget(lb, 1);
        /* 轨迹行（kind==0）多一个"贴合"按钮：把这条轨迹吸附到道路网（GPX 贴合路线） */
        if (kind == 0) {
            QPushButton *snap = new QPushButton(QString::fromUtf8(i18n_tr("贴合")), row);
            snap->setFixedWidth(40);
            snap->setToolTip(QString::fromUtf8(i18n_tr("把这条轨迹吸附到道路网（贴合路线）")));
            QObject::connect(snap, &QPushButton::clicked, this, [this, idx]() {
                int rc = app_gpx_snap(m_a, idx);
                if (rc == 0) refreshTrackPanel();   /* 让面板状态（如提示）刷新 */
            });
            hl->addWidget(snap);
        }
        QPushButton *del = new QPushButton(QString::fromUtf8("×"), row);
        del->setFixedWidth(24);
        del->setToolTip(QString::fromUtf8(i18n_tr("删除这一条")));
        QObject::connect(del, &QPushButton::clicked, this, [this, kind, idx]() {
            if (kind == 0) gpxDelTrack(idx); else gpxDelFav(idx);
        });
        hl->addWidget(del);
        rl->addWidget(row);
        /* 双击定位：行/色块/名字三个都装过滤器（子控件忽略鼠标事件时会向上
         * 传播到行，但显式装上更稳，不依赖传播规则） */
        row->installEventFilter(this);
        lb->installEventFilter(this);
    };
    for (int i = 0; i < g->n_trk; i++) {
        const GpxTrack *t = &g->trk[i];
        QColor c(t->r, t->g, t->b);
        add_row(0, i,
                trc("%1  (%2 点)")
                    .arg(QString::fromUtf8(t->name[0] ? t->name : i18n_tr("(未命名轨迹)")))
                    .arg(t->n),
                QString::fromUtf8(i18n_tr("双击定位到这条轨迹的起点")), &c);
    }
    for (int i = 0; i < g->n_wpt; i++) {
        const GpxWpt *w = &g->wpt[i];
        add_row(1, i,
                QString::fromUtf8("★ ") +
                    QString::fromUtf8(w->name[0] ? w->name : i18n_tr("(未命名)")),
                QString::fromUtf8(i18n_tr("双击定位到这个收藏点")), nullptr);
    }
    if (g->n_trk == 0 && g->n_wpt == 0) {
        QLabel *hint = new QLabel(
            QString::fromUtf8(i18n_tr("（还没有轨迹：点「导入 GPX…」选一个 .gpx 文件，或用 Ctrl+D 收藏视口中心）")),
            m_trackRows);
        hint->setObjectName(QStringLiteral("trkempty"));
        hint->setWordWrap(true);
        rl->addWidget(hint);
    }
    rl->addStretch(1);
}

/* 截图专用：把轨迹面板摆到展开态（--shot-track）。
 * 与 expandSearchForShot 同一思路：截图要的是**确定的**展开态。
 * 注意此时窗口还没 show()，isVisible() 一律是 false ⇒ 不能靠 toggle 的
 * "切换"语义，直接建控件 + 强制可见 + 主动贴位。 */
void MainWindow::openTrackPanelForShot()
{
    if (!m_trackPanel) toggleTrackPanel();   /* 建控件（会顺带把它显示出来） */
    refreshTrackPanel();
    m_trackPanelOpen = true;
    if (m_trackPanel) m_trackPanel->setVisible(m_a->ovl_alpha[OVL_TRACK] > 0);
    if (m_trackBtn) {
        QSignalBlocker blk(m_trackBtn);
        m_trackBtn->setChecked(true);
    }
    layoutOverlays();
}

void MainWindow::locateGpxRow(int kind, int idx)
{
    const GpxStore *g = &m_a->gpx;
    double la, lo;
    if (kind == 0) {
        if (idx < 0 || idx >= g->n_trk || g->trk[idx].n == 0) return;
        la = g->trk[idx].lat_e7[0] / 1e7;
        lo = g->trk[idx].lon_e7[0] / 1e7;
    } else {
        if (idx < 0 || idx >= g->n_wpt) return;
        la = g->wpt[idx].lat; lo = g->wpt[idx].lon;
    }
    m_a->view.lat = la; m_a->view.lon = lo;
    m_a->need_redraw = 1;
}

void MainWindow::importGpx()
{
    QString path = QFileDialog::getOpenFileName(
        this, trc("导入 GPX 文件"), QString(),
        QString(trc("GPX 轨迹") + " (*.gpx);;" + trc("所有文件") + " (*)"));
    if (path.isEmpty()) return;
    int n = app_gpx_import(m_a, path.toUtf8().constData());
    if (n < 0)
        snprintf(m_a->status, sizeof(m_a->status),
                 "GPX 导入失败：%s（解析不到 trk/rte/wpt？）",
                 path.toUtf8().constData());
    else
        snprintf(m_a->status, sizeof(m_a->status),
                 "已导入 %d 条轨迹 / 收藏若干（来自 %s）", n,
                 path.toUtf8().constData());
    refreshTrackPanel();
    if (m_trackPanel && m_trackPanel->isVisible()) layoutOverlays();
    m_a->need_redraw = 1;
}

void MainWindow::exportGpx()
{
    QString path = QFileDialog::getSaveFileName(
        this, trc("导出全部为 GPX"), QStringLiteral("skedaddle-tracks.gpx"),
        QString(trc("GPX 轨迹") + " (*.gpx);;" + trc("所有文件") + " (*)"));
    if (path.isEmpty()) return;
    if (!path.endsWith(QStringLiteral(".gpx"), Qt::CaseInsensitive))
        path += QStringLiteral(".gpx");
    app_gpx_export(m_a, path.toUtf8().constData());
}

void MainWindow::favCenter()
{
    app_fav_add(m_a, m_a->view.lat, m_a->view.lon);
    refreshTrackPanel();
    if (m_trackPanel && m_trackPanel->isVisible()) layoutOverlays();
    m_a->need_redraw = 1;
}

void MainWindow::gpxDelTrack(int idx)
{
    app_gpx_del_track(m_a, idx);
    refreshTrackPanel();
    if (m_trackPanel && m_trackPanel->isVisible()) layoutOverlays();
    m_a->need_redraw = 1;
}

void MainWindow::gpxDelFav(int idx)
{
    app_fav_del(m_a, idx);
    refreshTrackPanel();
    if (m_trackPanel && m_trackPanel->isVisible()) layoutOverlays();
    m_a->need_redraw = 1;
}
