/* main_window_search.cpp — 搜索浮层实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的搜索相关方法：
 *   buildSearchOverlay / showSearch / hideSearch / doSearch / commitHit / closeSearch
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 *   拆的原因：main_window.cpp 已 2,228 行，搜索是最自包含的功能域之一。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_icon_button.hpp"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "utils/units.h"
#include "ui/window.h"

#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QHBoxLayout>
#include <QToolButton>
#include <QLabel>
#include <QTimer>
#include <QDateTime>
#include <QByteArray>

/* ---------------- 搜索浮层（左上角） ---------------- */

void MainWindow::buildSearchOverlay()
{
    m_searchOverlay = new QWidget(m_canvas);
    m_searchOverlay->setObjectName(QStringLiteral("searchOverlay"));
    m_searchOverlay->setAttribute(Qt::WA_TranslucentBackground);
    m_searchOverlay->setAutoFillBackground(false);

    QHBoxLayout *lay = new QHBoxLayout(m_searchOverlay);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);

    /* --- 搜索按钮（默认可见）---
     * ★ 图标是**自绘矢量**（qt_icons.cpp），不用字体符号 ——
     *   🔍 之类的 emoji/符号在字体链里没有字形，会画成方块。
     *   按钮用 IconButton：QToolButton::setIcon 的图标尺寸由 style 决定，
     *   会把图标画到按钮一角（实测只剩左上角）。 */
    IconButton *sbtn = new IconButton(Qt::IconKind::Search,
                                      trc("搜索地点或道路（Ctrl+F）"),
                                      m_searchOverlay);
    sbtn->setText(trc("搜索"));
    sbtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    /* 带文字时按内容定宽（IconButton 默认是固定 36×36 的纯图标尺寸） */
    sbtn->setFixedHeight(IconButton::kSize);
    sbtn->setFixedWidth(sbtn->fontMetrics().horizontalAdvance(trc("搜索"))
                        + IconButton::kIcon + 14 + 16);
    m_searchBtn = sbtn;
    connect(m_searchBtn, &QToolButton::clicked, this, [this]() { showSearch(); });
    lay->addWidget(m_searchBtn);

    /* --- 逆地理按钮 ---
     * 搜索/导航之外最常见的“这是哪儿”入口：对当前关注点做一次四级地址合成。
     * 结果用画布上的浮层显示，不塞进搜索框（否则会触发一次普通搜索）。 */
    QToolButton *rev = new QToolButton(m_searchOverlay);
    rev->setText(trc("逆地理"));
    rev->setToolTip(trc("逆地理编码（视口中心）"));
    rev->setToolButtonStyle(Qt::ToolButtonTextOnly);
    rev->setAutoRaise(true);
    rev->setCursor(Qt::PointingHandCursor);
    rev->setFixedHeight(IconButton::kSize);
    rev->setFixedWidth(rev->fontMetrics().horizontalAdvance(trc("逆地理")) + 16);
    rev->setObjectName(QStringLiteral("reverseButton"));
    m_revBtn = rev;
    connect(m_revBtn, &QToolButton::clicked, this, [this]() { reverseAtCenter(); });
    lay->addWidget(m_revBtn);

    /* --- 搜索输入框（默认隐藏，点按钮才显示）--- */
    m_search = new QLineEdit(m_searchOverlay);
    m_search->setPlaceholderText(trc("搜索地点、道路…（cat:医疗 tile:x,y）"));
    m_search->setClearButtonEnabled(true);
    /* 输入框浮在地图上，宽度按画布比例给：窄屏时也不能挤到画布外 */
    m_search->setFixedWidth(320);
    /* 高度与搜索按钮对齐（否则输入框比按钮矮，视觉上跳；而且高度变化会让
       浮层容器变高 ⇒ 底下的内容位移） */
    m_search->setFixedHeight(IconButton::kSize);
    m_search->hide();
    /* 原生中文输入法直接可用——这是换 Qt 最大的收益之一 */
    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &t) {
        doSearch(t);
    });
    connect(m_search, &QLineEdit::returnPressed, this, [this]() {
        if (m_a->su.n_hits > 0) commitHit(m_a->su.sel >= 0 ? m_a->su.sel : 0);
    });
    /* 点到别处去（失焦）就收起输入框 */
    connect(m_search, &QLineEdit::editingFinished, this, [this]() {
        if (!m_search->hasFocus()) hideSearch();
    });
    /* Esc 收起输入框：QLineEdit 自己不处理 Esc ⇒ 走 eventFilter
       （MainWindow::eventFilter 里监听 m_search 的 KeyPress）。 */
    m_search->installEventFilter(this);
    lay->addWidget(m_search, 1);

    /* 搜索结果浮层：弹出在搜索框正下方 */
    m_hits = new QListWidget(this);
    m_hits->setWindowFlags(Qt::Popup);
    m_hits->setFixedWidth(420);
    connect(m_hits, &QListWidget::itemClicked, this, [this](QListWidgetItem *it) {
        commitHit(it->data(Qt::UserRole).toInt());
    });

    /* 逆地理结果浮层：挂在画布上，不参与布局，避免改变搜索框/右栏几何。 */
    m_reverseLabel = new QLabel(m_canvas);
    m_reverseLabel->setObjectName(QStringLiteral("reverseLabel"));
    m_reverseLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_reverseLabel->setWordWrap(true);
    m_reverseLabel->setStyleSheet(QStringLiteral(
        "QLabel{background:rgba(20,20,20,210);color:white;"
        "padding:6px 10px;border-radius:4px;}"));
    m_reverseLabel->hide();
    m_reverseTimer = new QTimer(this);
    m_reverseTimer->setSingleShot(true);
    connect(m_reverseTimer, &QTimer::timeout, this, [this]() {
        if (m_reverseLabel) m_reverseLabel->hide();
    });

    updateSearchHint();
}

/* 点搜索按钮 → 展开输入框并聚焦 */
void MainWindow::showSearch()
{
    /* 该浮层被设成 0%（不显示）时不允许再展开 */
    if (m_a->ovl_alpha[OVL_SEARCH] <= 0) return;
    if (m_reverseLabel) m_reverseLabel->hide();
    m_searchBtn->hide();
    m_search->show();
    m_search->setFocus();
    m_search->selectAll();
    layoutOverlays();       /* 输入框出现后浮层变宽 → 重新贴位 */
}

/* 收起输入框 → 回到按钮态 */
void MainWindow::hideSearch()
{
    if (!m_search) return;
    m_search->hide();
    m_search->clear();          /* clear() 会触发 textChanged → doSearch("") 收结果 */
    m_searchBtn->show();
    QString tip = m_lastPick.isEmpty()
        ? trc("搜索地点或道路（Ctrl+F）")
        : trc("搜索地点或道路（Ctrl+F）\n最近选择：") + m_lastPick;
    if (!m_indexHint.isEmpty()) tip += QStringLiteral("\n") + m_indexHint;
    m_searchBtn->setToolTip(tip);
    layoutOverlays();       /* 输入框收起后浮层变窄 → 重新贴位 */
}

void MainWindow::doSearch(const QString &text)
{
    QByteArray t = text.toUtf8();
    closeSearch();
    if (t.trimmed().isEmpty()) return;
    int n = app_search_query(m_a, t.constData());
    if (n <= 0) return;
    m_a->su.active = 1;                  /* 让画布画结果图钉 */
    m_a->su.sel = 0;
    for (int i = 0; i < n && i < 8; i++) {
        const SearchHit *h = &m_a->su.hits[i];
        QListWidgetItem *it = new QListWidgetItem(m_hits);
        const char *u = "km";
        double v = units_big_parts(h->dist_m, units_get_system(), &u);
        it->setText(QString::fromUtf8(h->name) +
                    QString::asprintf("   %.1f %s", v, u));
        it->setData(Qt::UserRole, i);
        m_hits->addItem(it);
    }
    /* 弹在搜索框正下方（全局坐标） */
    QPoint gp = m_search->mapToGlobal(QPoint(0, m_search->height()));
    m_hits->setFixedSize(qMax(420, m_search->width()), qMin(n, 8) * 26 + 8);
    m_hits->move(gp);
    m_hits->show();
    m_a->need_redraw = 1;
}

void MainWindow::commitHit(int idx)
{
    if (idx < 0 || idx >= m_a->su.n_hits) return;
    m_a->su.sel = idx;
    m_a->view.lat = m_a->su.hits[idx].lat;
    m_a->view.lon = m_a->su.hits[idx].lon;
    if (m_a->view.zoom < 14.0) m_a->view.zoom = 15.0;
    closeSearch();
    m_a->need_redraw = 1;
    /* 记住最近选择（按钮的悬停提示里回显）。
     * ★ 这里**不**再 m_search->setText(name)：setText 会发 textChanged ⇒ 又触发
     *   一次 doSearch（白查一遍，还会让结果浮层重新弹出）；而且输入框本来就要
     *   收起，文字留在里面没意义。 */
    m_lastPick = QString::fromUtf8(m_a->su.hits[idx].name);
    /* 最近地点：只记录用户**明确点选**的结果（不是每敲一个字就记一条）。
       落盘统一在 app_persist_settings，避免每次点击都写文件。 */
    history_add(&m_a->history, m_a->su.hits[idx].name,
                m_a->su.hits[idx].lat, m_a->su.hits[idx].lon,
                m_a->su.hits[idx].kind,
                (uint64_t)QDateTime::currentSecsSinceEpoch());
    hideSearch();
}

void MainWindow::closeSearch()
{
    m_hits->clear();
    m_hits->hide();
}

void MainWindow::updateSearchHint()
{
    char hint[256] = {0};
    int has_index = app_index_hint(m_a, hint, sizeof(hint));
    m_indexHint = QString::fromUtf8(hint);
    if (m_search) {
        QString ph = trc("搜索地点、道路…（cat:医疗 tile:x,y）");
        if (has_index) ph += trc(" · 索引已挂载");
        m_search->setPlaceholderText(ph);
        m_search->setToolTip(m_indexHint);
    }
    if (m_searchBtn) {
        QString tip = m_lastPick.isEmpty()
            ? trc("搜索地点或道路（Ctrl+F）")
            : trc("搜索地点或道路（Ctrl+F）\n最近选择：") + m_lastPick;
        if (!m_indexHint.isEmpty()) tip += QStringLiteral("\n") + m_indexHint;
        m_searchBtn->setToolTip(tip);
    }
}

void MainWindow::reverseAtCenter()
{
    int rc = app_reverse_here(m_a);
    if (rc == 0) {
        showReverseResult(QString::fromUtf8(m_a->su.reverse));
    } else if (rc == 1) {
        showReverseResult(trc("附近没有地址要素"));
    } else {
        showReverseResult(trc("逆地理编码不可用（搜索库未就绪）"));
    }
}

void MainWindow::showReverseResult(const QString &text)
{
    if (!m_reverseLabel) return;
    m_reverseLabel->setText(text.isEmpty() ? trc("（空地址）") : text);
    int cw = m_canvas ? m_canvas->width() : 0;
    if (cw > 0) m_reverseLabel->setMaximumWidth(qMax(160, cw - 20));
    m_reverseLabel->adjustSize();
    if (m_searchOverlay) {
        int x = m_searchOverlay->x();
        int y = m_searchOverlay->y() + m_searchOverlay->height() + 6;
        m_reverseLabel->move(x, y);
    }
    m_reverseLabel->show();
    m_reverseLabel->raise();
    if (m_reverseTimer) m_reverseTimer->start(10000);
}
