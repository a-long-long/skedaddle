/* main_window_overlay.cpp — 浮层透明度实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的浮层透明度相关方法：
 *   trackPanelStyle / applyOverlayAlpha / showOverlayAlphaDialog
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_icon_button.hpp"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "ui/window.h"

#include <QSlider>
#include <QLabel>
#include <QPushButton>
#include <QLineEdit>
#include <QDialog>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QSignalBlocker>
#include <QAbstractButton>

/* ---------------- 浮层透明度 ---------------- */

QString MainWindow::trackPanelStyle(int pct) const
{
    const double k = pct / 100.0;
    const int bgA  = qBound(0, qRound(242 * k), 255);  /* 面板底板 */
    const int bdA  = qBound(0, qRound(60 * k), 255);   /* 面板边框 */
    const int btnA = qBound(0, qRound(238 * k), 255);  /* 按钮底板 */
    const int bbdA = qBound(0, qRound(160 * k), 255);  /* 按钮边框 */
    const int fgA  = (pct > 0) ? 255 : 0;              /* 前景：0 ⇒ 隐藏，否则不透明 */
    return QStringLiteral(
        "#trackPanel{background:rgba(250,250,252,%1);"
        "border:1px solid rgba(60,70,90,%2);border-radius:8px;}"
        "#trackPanel QScrollArea{background:transparent;border:none;}"
        "#trackPanel QLabel{color:rgba(26,34,51,%6);}"
        "#trackPanel QPushButton{padding:3px 10px;"
        "background:rgba(238,241,247,%3);"
        "border:1px solid rgba(120,130,145,%4);border-radius:4px;"
        "color:rgba(26,34,51,%6);}")
        .arg(bgA).arg(bdA).arg(btnA).arg(bbdA).arg(fgA);
}

/* ★★ 浮层透明度：**只淡底板，前景（文字 / 图标）保持清晰**。
 *   之前是把 QGraphicsOpacityEffect 挂在浮层容器上 —— 那会把图标和文字
 *   **一起**淡掉：浅色底板上的文字直接糊成灰，越设越看不清
 *   （J 先生 2026-10-25 要求"只淡底板、文字保持清晰"）。
 *   现在改成：
 *     · IconButton（搜索按钮 + 右栏 7 个）：底板/边框的 alpha 乘系数，
 *       图标与文字完全不透明（见 qt_icon_button.hpp）；
 *     · 搜索输入框 / 轨迹面板：用 QSS 的 rgba 背景按系数算 alpha，
 *       前景色保持不透明；
 *     · pct<=0 ⇒ 该浮层整体不画（底板和前景都不画）。
 *   与 C 侧 chrome.c / navdraw.c 的 ak()/afg() 是同一套规则。 */
void MainWindow::applyOverlayAlpha()
{
    const int ps = m_a->ovl_alpha[OVL_SEARCH];
    const int pr = m_a->ovl_alpha[OVL_RCOL];
    const int pt = m_a->ovl_alpha[OVL_TRACK];

    /* --- 搜索浮层：图标按钮 + 输入框 --- */
    if (m_searchBtn) {
        if (auto *ib = dynamic_cast<IconButton *>(m_searchBtn)) ib->setOverlayPct(ps);
    }
    /* 0% ⇒ 整个搜索浮层不显示（否则输入框的文字会孤零零浮在底图上） */
    if (m_searchOverlay) m_searchOverlay->setVisible(ps > 0);
    if (m_search) {
        const double k = ps / 100.0;
        const int bgA = qBound(0, qRound(255 * k), 255);
        const int bdA = qBound(0, qRound(160 * k), 255);
        const int fgA = (ps > 0) ? 255 : 0;
        m_search->setStyleSheet(
            QStringLiteral("QLineEdit{background:rgba(255,255,255,%1);"
                           "border:1px solid rgba(120,130,145,%2);border-radius:4px;"
                           "color:rgba(26,34,51,%3);"
                           "selection-background-color:#3c6edc;selection-color:#ffffff;}")
                .arg(bgA).arg(bdA).arg(fgA));
    }

    /* --- 右栏：全部 IconButton --- */
    if (m_rightOverlay) {
        for (QAbstractButton *b : m_rightOverlay->findChildren<QAbstractButton *>()) {
            if (auto *ib = dynamic_cast<IconButton *>(b)) ib->setOverlayPct(pr);
        }
    }

    /* ★ 顶部拖动带不跟随 alpha_rcol：它零可见像素，本来就不需要淡。
     *   原先的自绘窗口按钮（2026-11-06 已删除）也刻意不跟随，避免用户把
     *   右栏调到 0% 时窗口关不掉；现在退出统一走菜单「退出」/Alt+F4，
     *   与浮层透明度无关。 */

    /* --- 轨迹 / 收藏面板 --- */
    if (m_trackPanel) {
        m_trackPanel->setStyleSheet(trackPanelStyle(pt));
        m_trackPanel->setVisible(m_trackPanelOpen && pt > 0);
    }
}

/* 「浮层透明度…」对话框：每个浮层一根滑杆（0~100%，步 5），拖动即时生效。
 * 本前端不画的浮层（ovl_frontends() 里没有 OVL_FE_QT）滑杆置灰并注明
 * 「C 核心」——值照样存（换前端就生效），但不标出来用户会以为坏了。 */
void MainWindow::showOverlayAlphaDialog()
{
    QDialog dlg(this);
    dlg.setWindowTitle(trc("浮层透明度"));
    QVBoxLayout *vlay = new QVBoxLayout(&dlg);

    QList<QSlider *> sliders;
    QList<QLabel *>  vals;
    for (int i = 0; i < ovl_count(); i++) {
        const SkOverlay id = (SkOverlay)i;
        QHBoxLayout *row = new QHBoxLayout();
        QString name = QString::fromUtf8(ovl_label(id));
        const bool inQt = (ovl_frontends(id) & OVL_FE_QT) != 0;
        if (!inQt) name += trc("（C 核心）");
        QLabel *lab = new QLabel(name);
        lab->setFixedWidth(150);
        QSlider *sl = new QSlider(Qt::Horizontal);
        sl->setRange(OVL_ALPHA_MIN, OVL_ALPHA_MAX);
        sl->setSingleStep(OVL_ALPHA_STEP);
        sl->setPageStep(OVL_ALPHA_STEP);
        sl->setValue(m_a->ovl_alpha[i]);
        sl->setEnabled(inQt);
        QLabel *val = new QLabel(QString::number(m_a->ovl_alpha[i]) + QStringLiteral("%"));
        val->setFixedWidth(48);
        QPushButton *def = new QPushButton(trc("默认"));
        def->setFixedWidth(52);
        connect(sl, &QSlider::valueChanged, this, [this, id, val](int v) {
            app_ovl_alpha_set(m_a, id, v);
            applyOverlayAlpha();          /* 拖动即时预览 */
            val->setText(QString::number(m_a->ovl_alpha[id]) + QStringLiteral("%"));
        });
        connect(def, &QPushButton::clicked, this, [this, id, sl](bool) {
            app_ovl_alpha_set(m_a, id, OVL_ALPHA_DEFAULT);
            { QSignalBlocker blk(sl); sl->setValue(OVL_ALPHA_DEFAULT); }
            applyOverlayAlpha();
        });
        row->addWidget(lab); row->addWidget(sl, 1); row->addWidget(val); row->addWidget(def);
        vlay->addLayout(row);
        sliders.append(sl); vals.append(val);
    }

    QHBoxLayout *foot = new QHBoxLayout();
    QPushButton *resetAll = new QPushButton(trc("全部恢复默认（75%）"));
    QPushButton *close = new QPushButton(trc("关闭"));
    connect(resetAll, &QPushButton::clicked, this, [this, &sliders](bool) {
        app_ovl_alpha_reset(m_a);
        for (int i = 0; i < sliders.size(); i++) {
            QSignalBlocker blk(sliders[i]);
            sliders[i]->setValue(m_a->ovl_alpha[i]);
        }
        applyOverlayAlpha();
    });
    connect(close, &QPushButton::clicked, &dlg, &QDialog::accept);
    foot->addWidget(resetAll); foot->addStretch(1); foot->addWidget(close);
    vlay->addLayout(foot);

    dlg.exec();
    /* 值已经随拖动写进 App + settings（app_ovl_alpha_set 里），
     * 真正落盘由 app_persist_settings 在退出时统一做。 */
}
