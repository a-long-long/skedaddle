/* main_window_via.cpp — 途经点面板实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的途经点面板相关方法：
 *   toggleViaPanel / refreshViaPanel
 *   viaPanelPos / viaPanelSize / viaPanelVisible
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "utils/units.h"
#include "ui/window.h"

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QToolButton>

/* ---------------- 途经点面板 ---------------- */

void MainWindow::toggleViaPanel()
{
    if (!m_viaPanel) {
        m_viaPanel = new QWidget(m_canvas);
        m_viaPanel->setObjectName(QStringLiteral("viaPanel"));
        /* 定宽（理由同轨迹面板：layoutOverlays 用「右栏 x - 面宽 - 6」定位，
         * 宽度一飘面板会跑到屏幕左边）。 */
        m_viaPanel->setFixedWidth(320);
        /* 面板底板用接近不透明的样式（不随浮层透明度滑杆走，免得被轨迹滑杆误关）。
         * 只淡底板、文字不透明：QLabel/QPushButton 前景写死不透明。 */
        m_viaPanel->setStyleSheet(
            "background:rgba(250,250,252,0.93);"
            "border:1px solid rgba(60,70,90,0.35);border-radius:8px;"
            "QLabel{color:rgba(26,34,51,1);}"
            "QPushButton{padding:3px 10px;background:rgba(238,241,247,0.96);"
            "border:1px solid rgba(120,130,145,0.6);border-radius:4px;"
            "color:rgba(26,34,51,1);}");
        QVBoxLayout *vl = new QVBoxLayout(m_viaPanel);
        vl->setContentsMargins(8, 8, 8, 8);
        vl->setSpacing(6);
        m_viaCap = new QLabel(trc("途经点"), m_viaPanel);
        QFont f = m_viaCap->font(); f.setBold(true); m_viaCap->setFont(f);
        vl->addWidget(m_viaCap);
        m_viaHint = new QLabel(
            trc("面板开着时，点地图即可按顺序添加途经点；路线会依次经过它们。"),
            m_viaPanel);
        m_viaHint->setWordWrap(true);
        vl->addWidget(m_viaHint);

        QScrollArea *sa = new QScrollArea(m_viaPanel);
        sa->setWidgetResizable(true);
        sa->setFrameShape(QFrame::NoFrame);
        sa->setMaximumHeight(300);
        sa->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        sa->viewport()->setAttribute(Qt::WA_TranslucentBackground, true);
        m_viaRows = new QWidget(sa);
        m_viaRows->setAttribute(Qt::WA_TranslucentBackground, true);
        QVBoxLayout *rl = new QVBoxLayout(m_viaRows);
        rl->setContentsMargins(2, 2, 2, 2);
        rl->setSpacing(2);
        sa->setWidget(m_viaRows);
        vl->addWidget(sa, 1);

        m_viaClr = new QPushButton(trc("清空"), m_viaPanel);
        connect(m_viaClr, &QPushButton::clicked, this, [this]() {
            app_nav_clear_via(m_a);
            if (m_a->pick_a.have && m_a->pick_b.have) nav_request(m_a);
            refreshViaPanel();
        });
        vl->addWidget(m_viaClr);
        m_viaPanel->hide();
    }
    /* 用 m_viaPanelOpen 记"逻辑上开没开"，不靠 isVisible()（同轨迹面板）。 */
    bool show = !m_viaPanelOpen;
    if (show) refreshViaPanel();
    m_viaPanelOpen = show;
    m_viaPanel->setVisible(show);
    if (m_canvas) m_canvas->setViaPick(show);   /* 面板开着 = 拾取模式开 */
    if (m_viaBtn) {
        QSignalBlocker blk(m_viaBtn);
        m_viaBtn->setChecked(show);
    }
    layoutOverlays();
}

void MainWindow::refreshViaPanel()
{
    if (!m_viaRows) return;
    QVBoxLayout *rl = qobject_cast<QVBoxLayout *>(m_viaRows->layout());
    if (!rl) return;
    /* 清空旧行：行是 QWidget，删它就连它的子布局/子控件一起删 */
    {
        QLayoutItem *child;
        while ((child = rl->takeAt(0)) != nullptr) {
            if (child->widget()) delete child->widget();
            delete child;
        }
    }
    const int n = app_nav_n_via(m_a);
    for (int i = 0; i < n; i++) {
        const NavPick *p = &m_a->via[i];
        QWidget *row = new QWidget(m_viaRows);
        row->setObjectName(QStringLiteral("viarow"));
        row->setProperty("viaidx", i);
        QHBoxLayout *hl = new QHBoxLayout(row);
        hl->setContentsMargins(4, 2, 4, 2);
        hl->setSpacing(6);
        QLabel *num = new QLabel(QString::number(i + 1), row);
        num->setFixedWidth(18);
        hl->addWidget(num);
        QLabel *lb = new QLabel(
            QStringLiteral("%1, %2").arg(p->lat, 0, 'f', 4).arg(p->lon, 0, 'f', 4), row);
        lb->setToolTip(trc("途经点 %1：%2, %3")
                           .arg(i + 1).arg(p->lat, 0, 'f', 5).arg(p->lon, 0, 'f', 5));
        hl->addWidget(lb, 1);
        QPushButton *del = new QPushButton(QString::fromUtf8("×"), row);
        del->setFixedWidth(24);
        del->setToolTip(QString::fromUtf8(i18n_tr("删除这个途经点")));
        connect(del, &QPushButton::clicked, this, [this, i]() {
            app_nav_del_via(m_a, i);
            if (m_a->pick_a.have && m_a->pick_b.have) nav_request(m_a);
            refreshViaPanel();
        });
        hl->addWidget(del);
        rl->addWidget(row);
    }
    if (n == 0) {
        QLabel *hint = new QLabel(
            trc("（还没有途经点：面板开着时点地图添加；也可先设好起点和终点）"),
            m_viaRows);
        hint->setObjectName(QStringLiteral("viaempty"));
        hint->setWordWrap(true);
        rl->addWidget(hint);
    }
    /* 末尾若有路线，显示全程里程（途经点模式只给单方案，全程里程即 rr.total_m）。 */
    if (m_a->have_rr && m_a->rr.n > 1) {
        /* ★ 公制分支保持原来的 trc key「全程约 %1 km」不动：i18n 按中文串查表，
           换 key 会让英文译文静默失效。英制另给一个 key。 */
        QString txt;
        if (units_get_system() == UNITS_IMPERIAL) {
            const char *u = "mi";
            txt = trc("全程约 %1 mi")
                      .arg(units_big_parts(m_a->rr.total_m, UNITS_IMPERIAL, &u), 0, 'f', 1);
        } else {
            txt = trc("全程约 %1 km").arg(m_a->rr.total_m / 1000.0, 0, 'f', 1);
        }
        QLabel *tot = new QLabel(txt, m_viaRows);
        tot->setObjectName(QStringLiteral("viatotal"));
        rl->addWidget(tot);
    }
    rl->addStretch(1);
}

QPoint MainWindow::viaPanelPos() const
{
    return m_viaPanel ? m_viaPanel->pos() : QPoint();
}
QSize MainWindow::viaPanelSize() const
{
    return m_viaPanel ? m_viaPanel->size() : QSize();
}
bool MainWindow::viaPanelVisible() const
{
    return m_viaPanel && m_viaPanel->isVisible();
}
