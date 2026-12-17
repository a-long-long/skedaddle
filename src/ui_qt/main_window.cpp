#include "main_window.h"
#include "map_canvas.h"
#include "qt_icons.h"
#include "qt_icon_button.hpp"
#include "utils/geo.h"    /* sk_sun_is_night：自动昼夜推算 */
#include "utils/datum.h"   /* 坐标系（大地基准）：枚举与标签 */
#include "utils/units.h"   /* 单位制：搜索结果/全程里程/覆盖提示的距离文本 */
#include "utils/plat.h"    /* sk_now_ms：缩放按钮也进入短暂交互态 */
/* ★ 分层门禁禁止 ui_qt → route / search：出行方式走 ui/window.h 的
   app_route_profile_* 门面；History / history_* 由 ui/window.h 转出。 */
#include <QActionGroup>    /* 单选菜单组：不靠 setChecked 递归同步勾选态 */
#include "settings/settings.h"  /* settings_set_int：切基准后落盘 */
/* 下载对话框已迁到 src/workbench/（skedaddle_workbench.exe）。
 * skedaddle 本体不再内嵌下载功能，浏览到无图区时只提示用户打开生产工作台。 */
#include "i18n/i18n.h"            /* 多语言：i18n_tr / i18n_set_lang / I18nLang */
#include "nmea_source.h"           /* 外部定位信号源（NMEA over TCP/UDP/串口） */
#include <QMessageBox>
#include <QProcess>      /* startDetached 拉起 workbench */
#include <QProcessEnvironment> /* 显式设 PATH 让 workbench 找到 Qt DLL */
#include <QFileInfo>      /* 检查 workbench.exe 是否存在 */
#include <QCoreApplication> /* applicationDirPath */
#include <QLocale>       /* 探测系统区域/语言（跨平台，无需 Win32 ifdef） */
#include <QTimer>
#include <QDateTime>     /* applyExtSignal 用当前时刻判 staleness */

/* 多语言便捷封装：以中文为 key，按当前语言返回串（默认中文原样返回）。 */
#include "qt_trc.h"
#include <QDir>

#include <QMenuBar>
#include <QSlider>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QComboBox>
#include <QPushButton>
#include <QMenu>
#include <QToolBar>
#include <functional>
#include <QToolButton>
#include <QAbstractButton>
#include <QApplication>
#include <QThread>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QLabel>
#include <QTimer>
#include <QDockWidget>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QByteArray>    /* qgetenv：SKEDADDLE_FRAMELESS 回退开关 */
#include <QtGlobal>      /* qgetenv / QT_VERSION_CHECK */
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
#include <QDesktopWidget>/* 手动"最大化"用 availableGeometry */
#else
#include <QGuiApplication>  /* Qt6: primaryScreen() fallback */
#include <QScreen>         /* Qt6: availableGeometry() */
#endif
#include <QImage>
#include <QDebug>
#include <cmath>
#include <QFileDialog>
#include <QPushButton>
#include <QScrollArea>
#include <QColor>


/* Qt6 把 QMouseEvent::globalPos() 标记为弃用；统一走 globalPosition().toPoint()，
 * Qt5 仍用 globalPos()。这样 Qt6 构建不再产生 -Wdeprecated-declarations。 */
static inline QPoint mouse_global_pos(const QMouseEvent *me)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return me->globalPosition().toPoint();
#else
    return me->globalPos();
#endif
}

/* ---------------- 构造 / 生命周期 ---------------- */

MainWindow::MainWindow(App *a, QWidget *parent)
    : QMainWindow(parent), m_a(a)
{
    /* 启动时从设置读取语言（持久化）：覆盖 i18n 全局默认中文，
     * 否则下面的 tick() 兜底会用 m_lang(默认0) 把全局 lang 打回中文，
     * 导致重启后英文选择丢失。 */
    /* 语言文件目录：exe 同目录下的 lang/（运行时加载 lang/en.xml 等）。
     * 必须在 i18n_set_lang 之前设置，英文模式才会优先用外部文件；
     * 未设置时 i18n 回退到相对路径 lang/，再失败则用内置 TR[] 兜底。 */
    i18n_set_lang_dir((QApplication::applicationDirPath() + "/lang").toUtf8().constData());

    m_lang = settings_get_int(m_a->cfg, "lang", 0);
    i18n_set_lang((I18nLang)m_lang);

    /* ★ 无边框窗口：去掉 WM 提供的系统标题栏（白底 "Skedaddle" + − □ ×）。
     *   地图 app 的惯例是让地图铺满窗口；标题栏那一行是纯装饰，白底还把
     *   地图切出一条硬边。右上角也不再补自绘的最小化/最大化/关闭按钮
     *   （2026-11-06 按需求去掉）：关闭走菜单「退出」/Ctrl+Q 或 Alt+F4。
     *   只留 buildWindowDragStrip() 的透明顶部拖动带，拖动/双击最大化不丢。
     *   ★ 必须在 show() 之前设：setWindowFlags 会重建 native window。
     *   ★ 可回退：SKEDADDLE_FRAMELESS=0 → 保留系统标题栏（负向对照 / 旧习惯）。 */
    m_frameless = (qgetenv("SKEDADDLE_FRAMELESS") != QByteArray("0"));
    if (m_frameless)
        setWindowFlags(windowFlags() | Qt::FramelessWindowHint);

    setWindowTitle(QStringLiteral("Skedaddle"));
    m_canvas = new MapCanvas(a, this);
    setCentralWidget(m_canvas);

    buildMenus();
    buildSearchOverlay();
    buildRightCol();
    buildWindowDragStrip();
    buildStepsDock();

    /* 卫星天顶图：从设置读初始开关态（持久化），同步按钮勾选。
     * 真实源（HAVE_QT_POSITIONING）在 start() 里接；无 Positioning 时模拟星座兜底。
     * 必须在 buildRightCol 之后（按钮此时已建）。 */
    {
        bool satOn = settings_get_int(m_a->cfg, "satellite_show", 0) != 0;
        m_canvas->setShowSatellite(satOn);
        if (m_satBtn) {
            QSignalBlocker blk(m_satBtn);
            m_satBtn->setChecked(satOn);
        }
    }

    /* 外部信号接入：从设置读初始开关态（持久化到 extsig_on）。
     * 必须在 buildRightCol 之后（按钮此时已建）。start() 里按需真正去连。 */
    {
        bool extOn = settings_get_int(m_a->cfg, "extsig_on", 0) != 0;
        m_a->ext_on = extOn ? 1 : 0;
        if (m_extBtn) {
            QSignalBlocker blk(m_extBtn);
            m_extBtn->setChecked(extOn);
        }
    }

    /* 地图点选途经点后：面板里的"刚加的那一行"立即出现（面板开着时才点得到）。 */
    m_canvas->m_onViaPicked = [this](double, double) { refreshViaPanel(); };

    /* 浮层透明度：默认 75%（App::ovl_alpha 已由 app_init 从设置读好）。
     * 每个浮层一份，**只淡底板**（图标与文字保持不透明）—— 作用在
     * IconButton 的底板 alpha 与面板/输入框的 QSS rgba 背景上。
     * 只对顶层窗口有效的 setWindowOpacity 在这里没用。 */
    applyOverlayAlpha();

    /* 两个浮层（搜索在左上、地图操作在右上）贴到画布上。
     * 必须在浮层都建好之后、resize 之前做 —— resize 会触发画布 Resize
     * → eventFilter → layoutOverlays（那时候浮层已经在了）。 */
    layoutOverlays();

    /* 初始尺寸跟随 App（命令行 --w/--h），resizeEvent 会同步回 view */
    resize(a->view.w > 0 ? a->view.w : 1280, a->view.h > 0 ? a->view.h : 800);

    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, [this]() { tick(); });
}

MainWindow::~MainWindow() = default;

void MainWindow::start()
{
    m_timer->start(33);
    m_canvas->renderNow();
    updateGridBtn();   /* 让坐标网按钮显示当前坐标系统一短名 */

    /* 接系统定位后端的卫星源：有则接管天顶图数据，无则模拟星座兜底。
     * 仅交互模式（start）触发，--ui-test / --shot 不调 start，故无头模式不会因
     * 定位后端缺失而卡住。无 Positioning 模块时整段被编译期宏吃掉。 */
#ifdef HAVE_QT_POSITIONING
    if (m_canvas && m_canvas->satModel()) {
        m_satSource = new SkSatelliteSource(m_canvas->satModel(), this);
        if (m_satSource->available()) m_satSource->start();
    }
#endif
    /* 若设置里启用了外部 NMEA 信号接入，按已存配置（协议/地址/端口/串口）
     * 自动连上；无可用配置则留待用户点按钮时弹配置框。 */
    if (m_a->ext_on) {
        connectExt();
    } else {
        /* ★ 自动探测：用户从未手动开过外部信号（extsig_on==0）时，启动后台
         *   异步扫一遍串口/蓝牙 SPP 看有没有现成 GPS。探到就自动接并落盘配置；
         *   探不到静默退出（不弹窗、不报错）。已手动配过的不打扰。
         *   为什么放这里：start() 在事件循环起来后才调，探测全程异步不阻塞 UI。 */
        startGpsAutoDetect();
    }
    /* 启动后探测系统区域/语言：在事件循环起来后再弹窗（不阻塞 start 返回）。
     * --ui-test / --shot 不调用 start，故无头模式不会弹窗卡住。 */
    QTimer::singleShot(0, this, [this]() { checkSystemLanguage(); });
}

bool MainWindow::takeShot(const QString &path)
{
    m_canvas->renderNow();
    QImage img = m_canvas->grabMap();
    if (img.isNull()) return false;
    return img.save(path);
}

/* 展开搜索框（--shot-search 用） */
void MainWindow::expandSearchForShot()
{
    m_searchBtn->hide();
    m_search->show();
    m_search->setFocus();
    layoutOverlays();
}


/* ---------------- 事件过滤器 ----------------
 *
 * 两件事：
 * ① 画布 Resize → 右栏浮层重新贴位（浮层挂在画布上，画布变了它得跟上）。
 * ② 搜索框里的 Esc → 收起输入框回到按钮态（QLineEdit 自己不处理 Esc）。
 * ③ 轨迹面板某行双击 → 把视口挪到那条轨迹/收藏。
 */
bool MainWindow::eventFilter(QObject *obj, QEvent *ev)
{
    if (m_frameless && m_winStrip && obj == m_winStrip) {
        /* 无边框窗口没有 WM 标题栏可抓，自己实现拖动/双击最大化。
         * ★ press 不吞（返回 false），否则 Qt 的隐式鼠标 grab 不成立，
         *   后续 MouseMove 不会再发到拖动带，拖动就断在第一次移动。
         * ★ 只吞"正在拖动"的 move，其余事件照常。
         * ★ Wayland 下 QWidget::move() 对顶层窗口无效（客户端不能自定位），
         *   Qt 5.15+ 才有的 startSystemMove 本机 5.11 没有；X11/XWayland 正常。
         *   这类平台可用 WM 的 Alt+拖动 兜底；关闭走菜单「退出」/Alt+F4。 */
        if (ev->type() == QEvent::MouseButtonPress ||
            ev->type() == QEvent::MouseMove     ||
            ev->type() == QEvent::MouseButtonRelease ||
            ev->type() == QEvent::MouseButtonDblClick ||
            ev->type() == QEvent::Leave) {
            QMouseEvent *me = static_cast<QMouseEvent *>(ev);
            switch (ev->type()) {
            case QEvent::MouseButtonPress:
                if (me->button() == Qt::LeftButton) {
                    m_winDragging = true;
                    m_winDragOff  = mouse_global_pos(me) - pos();
                }
                break;
            case QEvent::MouseMove:
                if (m_winDragging && (me->buttons() & Qt::LeftButton)) {
                    if (!m_winMaxed) move(mouse_global_pos(me) - m_winDragOff);
                    return true;
                }
                /* 用户已释放鼠标（release 被其他控件消费）但 dragging 未复位 */
                if (m_winDragging && !(me->buttons() & Qt::LeftButton))
                    m_winDragging = false;
                break;
            case QEvent::MouseButtonRelease:
                if (me->button() == Qt::LeftButton) m_winDragging = false;
                break;
            case QEvent::MouseButtonDblClick:
                if (me->button() == Qt::LeftButton) {
                    toggleWindowMaximized();
                    m_winDragging = false;
                    return true;
                }
                break;
            case QEvent::Leave:
                m_winDragging = false;
                break;
            default: break;
            }
        }
    } else if (obj == m_canvas && ev->type() == QEvent::Resize) {
        layoutOverlays();
    } else if (obj == m_search && ev->type() == QEvent::KeyPress) {
        QKeyEvent *ke = static_cast<QKeyEvent *>(ev);
        if (ke->key() == Qt::Key_Escape) {
            hideSearch();
            return true;                  /* 吃掉这个 Esc，别再传给画布 */
        }
    } else if (obj->isWidgetType() &&
               ev->type() == QEvent::MouseButtonDblClick &&
               obj->property("gpxkind").isValid()) {
        /* 轨迹面板某行被双击：把视口挪到那条轨迹/收藏（行上装了 gpxkind/gpxidx
         * 两个动态属性，重建面板时随之更新，不会指到已删的条目） */
        locateGpxRow(obj->property("gpxkind").toInt(),
                     obj->property("gpxidx").toInt());
        return true;
    }
    return QMainWindow::eventFilter(obj, ev);
}

/* 菜单系统实现已拆到 main_window_menus.cpp（2026-12-06） */

/* ---------------- 顶栏：搜索按钮 + 模式页签 + 路线摘要 ----------------
 *
 * ★ 搜索是**按钮触发**的，不是常驻输入框：
 *   平��只有一个「搜索」按钮浮在地图左上角，点它才在原地展开输入框（并自动聚焦）。
 *   输入框用完（Esc / 选中 / 失焦）自动收起，按钮恢复原状。
 *
 * ★ 为什么是**浮层**而不是顶栏工具条：
 *   顶栏（QToolBar）会占掉一整行，地图的垂直空间被挤掉；
 *   浮层不占布局空间，点开搜索框时画布尺寸不变 ⇒ 右上角的按钮也不会挪位。
 */

/* 搜索浮层实现已拆到 main_window_search.cpp（2026-12-06） */

/* ---------------- 右栏：浮在地图上的独立按钮 ----------------
 *
 * ★ 为什么不用 QToolBar：竖排工具栏会占掉窗口右侧一整条（还带边框背景），
 *   地图被挤窄、看起来也像"另一个面板"。改成**浮层**：一个透明容器挂在画布上，
 *   里面是几个独立按钮，贴在地图右侧，不占任何布局空间。
 *
 * ★ 为什么按钮要用 QToolButton + 样式表而不是裸 QPushButton：
 *   QToolButton 默认是"扁平方形"，加上样式表后能做成半透明圆角方块，
 *   和地图融在一起（导航 app 的常见做法）。
 */

/* 右栏按钮实现已拆到 main_window_rightcol.cpp（2026-12-06） */

/* ---------------- 无边框窗口：顶部透明拖动带 ----------------
 *
 * 系统标题栏被 FramelessWindowHint 去掉后，WM 不再给窗口提供可抓的边框。
 * 这里在画布最顶端铺一条**完全透明、高 kDragStripH** 的细带当拖动把手：
 *   · 按住拖动 → 移动窗口；双击 → 最大化 / 还原（见 eventFilter）。
 *   · 零可见像素、不占布局、不是 QToolBar（UI 自检 ⑧ 要求没有工具条）。
 *   · 与 y=margin(10) 起的搜索/右栏浮层不重叠，不吞地图按钮的点击。
 * ★ 2026-11-06 起不再画最小化/最大化/关闭按钮：关闭走主菜单「退出」
 *   (Ctrl+Q) 或 WM 的 Alt+F4，最小化/最大化交给 WM 快捷键。
 */
static const int kDragStripH = 10;      /* 顶边拖动带高度（右栏从 y=10 起，正好不重叠） */

void MainWindow::buildWindowDragStrip()
{
    if (!m_frameless || !m_canvas) return;

    m_winStrip = new QWidget(m_canvas);
    m_winStrip->setObjectName(QStringLiteral("winStrip"));
    m_winStrip->setAttribute(Qt::WA_TranslucentBackground);
    m_winStrip->setAutoFillBackground(false);
    m_winStrip->setCursor(Qt::SizeAllCursor);
    m_winStrip->setMouseTracking(true);
    m_winStrip->setToolTip(trc("按住拖动窗口（双击最大化 / 还原）"));
    m_winStrip->setGeometry(0, 0, qMax(1, m_canvas->width()), kDragStripH);
    m_winStrip->installEventFilter(this);
    m_winStrip->raise();
}

void MainWindow::toggleWindowMaximized()
{
    /* ★ 不用 showMaximized()：UOS/Deepin WM 对 FramelessWindowHint 窗口的
     *   _NET_WM_STATE_MAXIMIZED 请求会把窗口置成 HIDDEN 且几何不变（实测：
     *   点按钮后 _NET_WM_STATE=_NET_WM_STATE_HIDDEN、geometry 仍 1280x800）。
     *   自己记 geometry 再 setGeometry(可用区) 就不依赖 WM 实现，Windows/
     *   X11/Wayland 表现一致。Resize 会触发 layoutOverlays 把浮层重新贴好。 */
    if (m_winMaxed) {
        setGeometry(m_winNormalGeom);
        m_winMaxed = false;
    } else {
        if (isMaximized()) showNormal();   /* 外部 WM 已最大化时先回到普通态 */
        m_winNormalGeom = geometry();
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        QRect av = QApplication::desktop()->availableGeometry(this);
#else
        QScreen *scr = screen();  /* widget screen = Qt5 availableGeometry(this) */
        if (!scr) scr = QGuiApplication::primaryScreen();
        QRect av = scr ? scr->availableGeometry() : QRect();
#endif
        if (av.isValid() && !av.isEmpty()) setGeometry(av);
        m_winMaxed = true;
    }
}

/* 两个浮层贴到画布上：搜索在**左上**，地图操作在**右上**。
 *
 * ★ 为什么展开搜索框不会移动右上角的按钮：两个浮层都是画布的**子控件**，
 *   不参与布局 ⇒ 画布尺寸不变 ⇒ 浮层坐标不变。
 *   （上一版把搜索放在顶栏工具条里，展开输入框会让顶栏变矮 ⇒ 画布上移 ⇒
 *    右上角按钮跟着挪 12px。现在改成浮层后这个问题从根上消失了。）
 */
void MainWindow::layoutOverlays()
{
    if (!m_canvas) return;
    const int margin = 10;

    /* --- 搜索浮层：左上 --- */
    if (m_searchOverlay) {
        m_searchOverlay->adjustSize();
        int w = m_searchOverlay->width();
        int cw = m_canvas->width();
        if (cw > 0) {
            /* 宽度不许超出画布（窄窗口时收缩输入框而不是溢出） */
            if (w > cw - 2 * margin) {
                if (m_search && m_search->isVisible())
                    m_search->setFixedWidth(qMax(120, cw - 2 * margin - 8));
                m_searchOverlay->adjustSize();
                w = m_searchOverlay->width();
            }
            m_searchOverlay->move(margin, margin);
            m_searchOverlay->raise();
        }
    }

    /* --- 逆地理结果：贴在搜索浮层正下方（不参与布局） --- */
    if (m_reverseLabel && !m_reverseLabel->isHidden() && m_searchOverlay) {
        int cw = m_canvas->width();
        m_reverseLabel->setMaximumWidth(qMax(160, cw - 2 * margin));
        m_reverseLabel->adjustSize();
        m_reverseLabel->move(margin,
                             m_searchOverlay->y() + m_searchOverlay->height() + 6);
        m_reverseLabel->raise();
    }

    /* --- 无边框窗口拖动带：画布最顶端一条（透明，零可见像素） --- */
    if (m_winStrip) {
        int cw = m_canvas->width();
        if (cw > 0) m_winStrip->setGeometry(0, 0, cw, kDragStripH);
    }

    /* --- 地图操作浮层：右上贴顶（窗口按钮已去掉，不必再让开一行） --- */
    if (m_rightOverlay) {
        m_rightOverlay->adjustSize();
        int w = m_rightOverlay->width();
        int h = m_rightOverlay->height();
        int cw = m_canvas->width();
        int ch = m_canvas->height();
        if (cw <= 0 || ch <= 0) return;
        int x = cw - w - margin;
        int y = margin;
        if (y + h > ch - margin)              /* 画布太矮时兜底贴底，别溢出 */
            y = qMax(margin, ch - h - margin);
        m_rightOverlay->move(x, y);
        m_rightOverlay->raise();
    }
    /* 拖动带要在右栏之后抬一次：透明，但得留在最上层才收得到鼠标事件 */
    if (m_winStrip) m_winStrip->raise();

    /* --- 轨迹面板：右栏左边一点（贴着按钮列，不挡地图主体） ---
     * ★ 用 !isHidden() 而不是 isVisible()：isVisible() 对"父窗口还没 show()
     *   的子控件"一律返回 false（截图路径 --shot-track 正是这个时序：
     *   openTrackPanelForShot 在 win.show() 之前跑），面板就永远贴不到位、
     *   停在 (0,0)。isHidden() 只反映"自己被显式隐藏了没有"，正是我们要的。 */
    if (m_trackPanel && !m_trackPanel->isHidden() && m_rightOverlay) {
        m_trackPanel->adjustSize();
        int pw = m_trackPanel->width();
        int ph = m_trackPanel->height();
        int cw = m_canvas->width();
        int ch = m_canvas->height();
        if (cw <= 0 || ch <= 0) return;
        int x = m_rightOverlay->x() - pw - 6;
        if (x < margin) x = margin;           /* 窄窗口时压到左边沿，别溢出 */
        int y = m_rightOverlay->y();
        if (y + ph > ch - margin) y = qMax(margin, ch - ph - margin);
        m_trackPanel->move(x, y);
        m_trackPanel->raise();
    }

    /* --- 途经点面板：同样贴右栏左边（不压右栏、不越左沿、不飘在中间）--- */
    if (m_viaPanel && !m_viaPanel->isHidden() && m_rightOverlay) {
        m_viaPanel->adjustSize();
        int pw = m_viaPanel->width();
        int ph = m_viaPanel->height();
        int cw = m_canvas->width();
        int ch = m_canvas->height();
        if (cw > 0 && ch > 0) {
            int x = m_rightOverlay->x() - pw - 6;
            if (x < margin) x = margin;
            int y = m_rightOverlay->y();
            if (y + ph > ch - margin) y = qMax(margin, ch - ph - margin);
            m_viaPanel->move(x, y);
            m_viaPanel->raise();
        }
    }

    /* 最后再抬一次：任何面板在小窗口里贴底兜底时都不会盖住拖动带 */
    if (m_winStrip) m_winStrip->raise();
}

void MainWindow::locate()
{
    if (m_a->ext_valid) { m_a->view.lat = m_a->ext_lat; m_a->view.lon = m_a->ext_lon; }
    else if (m_a->sim_on) { m_a->view.lat = m_a->sim.car_lat; m_a->view.lon = m_a->sim.car_lon; }
    else if (m_a->pick_a.have) { m_a->view.lat = m_a->pick_a.lat; m_a->view.lon = m_a->pick_a.lon; }
    m_a->need_redraw = 1;
}

/* 坐标网/坐标系实现已拆到 main_window_menus.cpp（2026-12-06） */

/* 卫星天顶图按钮：切换 MapCanvas 浮层 + 持久化开关态。
 * 真实源（若有）在 start() 里已接好，这里只切显示。 */
void MainWindow::toggleSatellite()
{
    if (!m_canvas) return;
    bool on = !m_canvas->isSatelliteOn();
    m_canvas->setShowSatellite(on);
    settings_set_int(m_a->cfg, "satellite_show", on ? 1 : 0);
    app_persist_settings(m_a);          /* 落盘（与坐标网等其它持久化项一致） */
    /* ★★ setChecked 会发 toggled → 又调回本函数 ⇒ 无限递归；用 QSignalBlocker 堵。 */
    if (m_satBtn) {
        QSignalBlocker blk(m_satBtn);
        m_satBtn->setChecked(on);
    }
}

/* 外部信号（NMEA）接入实现已拆到 main_window_ext_signal.cpp（2026-12-06） */

/* 昼夜三态换算：把 day_night_mode（0 白天 / 1 夜间 / 2 自动）写成有效
 * day_night(0/1)，并同步「夜间模式」「自动」两个菜单勾选态。
 * 自动模式按视口中心经纬度 + 本地时间算日出日落；手动模式直接取设置值。
 * 核心渲染每帧也会用 app_update_daynight 刷新自动模式，这里负责"切换时立即生效"。 */
void MainWindow::applyDayNight()
{
    int eff;
    if (m_a->day_night_mode == 1)        eff = 1;
    else if (m_a->day_night_mode == 2) {
        time_t now = time(NULL);
        eff = sk_sun_is_night(m_a->view.lat, m_a->view.lon, now) ? 1 : 0;
    } else                                 eff = 0;
    m_a->day_night = eff;
    if (m_dayNightAct)     m_dayNightAct->setChecked(eff);
    if (m_dayNightAutoAct) m_dayNightAutoAct->setChecked(m_a->day_night_mode == 2);
    m_a->need_redraw = 1;
}

/* D 键 / 右栏昼/夜按钮：在 白天(0) → 夜间(1) → 自动(2) → 白天(0) 间循环。 */
void MainWindow::cycleDayNight()
{
    int m = m_a->day_night_mode;
    m = (m == 0) ? 1 : (m == 1) ? 2 : 0;
    m_a->day_night_mode = m;
    applyDayNight();
}

/* 网格类型设置已拆到 main_window_menus.cpp（2026-12-06） */

/* ---------------- 浮层透明度 ---------------- */

/* 把 App::ovl_alpha（百分比 0~100，默认 75）作用到 Qt 这边的浮层上。
 * ★★ 规则：**只淡底板，前景（文字 / 图标）保持清晰**。
 *   ★ 不用 QGraphicsOpacityEffect：它会把图标和文字**一起**淡掉
 *     （浅色底板上的文字糊成灰）。QWidget::setWindowOpacity 也不行 ——
 *     它只对顶层窗口有效，这几个浮层是画布的**子控件**，调了没效果也不报错。
 *   ★ 面板是按需创建的（toggleTrackPanel），所以那个浮层要等它建出来才有
 *     宿主 ⇒ applyOverlayAlpha 必须在面板创建后也调一次。
 * ★ 本前端没有的浮层（标题栏/顶栏/…是 C 核心自绘的）在这里不生效，值照样存。 */
/* 浮层透明度实现已拆到 main_window_overlay.cpp（2026-12-06） */

/* ---------------- GPX 轨迹 / 收藏 ---------------- */

/* 面板：右栏「轨迹」按钮弹出的浮层（挂在画布上，和右栏按钮同一层）。
 * 上半是轨迹列表（色块 + 名字 + 点数 + 删除），下半是收藏列表，底部三个动作按钮。
 * 用「一行一个 QWidget」（QLabel + QPushButton）而不是 QListWidget：条目不过几十条，
 * 行布局自己接双击/删除信号，不需要 item delegate；行容器 objectName="trkrow"，
 * UI 自检靠数它验证"面板条目与 store 一致"。
 * ★★ 末尾同步按钮勾选态必须堵信号，否则 toggled 递归（见下面 QSignalBlocker 处）。 */
/* 轨迹/收藏面板实现已拆到 main_window_track.cpp（2026-12-06） */

/* 途经点面板：右栏「途经点」按钮弹出的浮层（挂在画布上，和右栏按钮同一层）。
 * 上半是途经点列表（序号 + 坐标 + 删除），底部「清空」一键清空。
 * 面板开着时同时进入"拾取模式"：点地图即按经过顺序追加一个途经点（map_canvas
 * 的点击分支走 app_nav_add_via）。用「一行一个 QWidget」而不是 QListWidget，
 * 与轨迹面板同套路；行容器 objectName="viarow"，UI 自检靠数它验证一致性。
 * ★★ 末尾同步按钮勾选态必须堵信号，否则 toggled 递归（见 toggleTrackPanel 同样坑）。 */
/* 途经点面板实现已拆到 main_window_via.cpp（2026-12-06） */

/* 无图区 → 直开下载窗 + 预选下载的无头验收（--shot-nomap）。
 *
 * 为什么要它：浏览到无图区时直接打开「下载地图」窗并预选反查到的地区
 * （2026-11-13 起不再有中间说明弹窗），其中最容易静默失效的两处是
 *   ① 反查结果为空（coverage_locate/label_nearest_admin 没接好或没算）；
 *   ② DownloadDialog::selectByLeaf 找不到叶子（拼音/路径对不上就静默不选）。
 * 两者都不会报错、界面照样打开，只是"窗打开了却停在树根，用户还得自己翻"。
 * 所以这里把它们做成断言：失败返回非 0，进 regress 就能拦住。
 */
int MainWindow::runNoMapPromptForShot()
{
    int fails = 0;

    /* ★ 必须先主动刷一次：--shot 不跑主循环，paint_frame 没被调用过，
     *   cov_place 还是全零（实测就这么踩到：反查全 "—"，看着像反查坏了，
     *   其实是"还没算"）。这里强制重算，把"没算"和"算错"区分开。 */
    app_refresh_coverage(m_a);
    const CovPlace &pl = m_a->cov_place;

    /* 有图区跑这个自检没有意义（本来就不该开下载窗，反查也按设计留空）。
     * 明确区分"没到无图区"与"反查坏了"——否则在有图的位置跑一次就一片假 FAIL。 */
    if (m_a->cov_state != COV_NONE && m_a->cov_state != COV_BBOX_ONLY) {
        printf("nomap_reverse  跳过（当前位置有地图数据，cov_state=%d）\n",
               m_a->cov_state);
        return 0;
    }

    printf("nomap_reverse  国家=%s 省=%s%s 市=%s 区=%s 距离=%.0fkm 建议=%s\n",
           pl.country[0] ? pl.country : "—",
           pl.prov[0] ? pl.prov : "—", pl.prov_guessed ? "(推断)" : "",
           pl.city[0] ? pl.city : "—",
           pl.district[0] ? pl.district : "—",
           pl.nearest_km,
           pl.dl_label[0] ? pl.dl_label : "—");

    /* ① 反查必须给出"该下哪一块"（下载功能已迁到生产工作台，这里只验证反查本身） */
    if (!pl.dl_name[0] || !pl.dl_label[0]) {
        printf("ASSERT-FAIL    反查没给出建议下载项（dl_name/dl_label 为空）\n");
        fails++;
    } else {
        printf("nomap_reverse  反查建议下载 %s（请到生产工作台下载）\n", pl.dl_name);
    }
    /* ② 原"DownloadDialog::selectByLeaf 预选"断言已随下载对话框迁出而删除。 */
    return fails;
}



/* 调试/自检用的几何读取器 */
QSize MainWindow::canvasSize() const
{
    return m_canvas ? m_canvas->size() : QSize();
}

QPoint MainWindow::rightOverlayPos() const
{
    return m_rightOverlay ? m_rightOverlay->pos() : QPoint();
}

QPoint MainWindow::trackPanelPos() const
{
    return m_trackPanel ? m_trackPanel->pos() : QPoint();
}

QSize MainWindow::trackPanelSize() const
{
    return m_trackPanel ? m_trackPanel->size() : QSize();
}

bool MainWindow::trackPanelVisible() const
{
    return m_trackPanel && m_trackPanel->isVisible();
}

/* GPX 导入/导出/收藏/删除实现已拆到 main_window_track.cpp（2026-12-06） */

/* ---------------- 左侧步骤面板 ---------------- */

void MainWindow::buildStepsDock()
{
    m_steps = new QListWidget(this);
    QDockWidget *dock = new QDockWidget(trc("转向指令"), this);
    dock->setWidget(m_steps);
    dock->setFeatures(QDockWidget::NoDockWidgetFeatures);
    dock->setFixedWidth(280);
    addDockWidget(Qt::LeftDockWidgetArea, dock);
    dock->hide();                        /* 没路线时不占地方 */
    m_step_count = -1;
}

void MainWindow::refreshSteps()
{
    if (!m_a->have_rr || m_a->man.n == 0) {
        if (m_step_count != 0) {
            if (QDockWidget *d = qobject_cast<QDockWidget *>(m_steps->parentWidget()))
                d->hide();
            m_steps->clear();
            m_step_count = 0;
        }
        return;
    }
    if (m_a->man.n == m_step_count) return;   /* 没变化不重建 */
    m_step_count = m_a->man.n;
    m_steps->clear();
    for (int i = 0; i < m_a->man.n; i++) {
        const Maneuver *m = &m_a->man.v[i];
        if (m->type == MAN_START) continue;
        char t[128];
        maneuver_text(m, t, sizeof(t));
        m_steps->addItem(QString::fromUtf8(t));
    }
    if (QDockWidget *d = qobject_cast<QDockWidget *>(m_steps->parentWidget()))
        d->show();
}

/* ---------------- 主循环 ---------------- */

void MainWindow::tick()
{
    m_canvas->tick();                    /* 收割/推进/按需渲染 */
    applyExtSignal();                    /* 外部 NMEA 定位信号接入（每帧刷新 App 定位 + 天顶图卫星） */
    refreshSteps();
    refreshAltMenu();                    /* 多方案结果 → 「备选方案」子菜单 */

    /* 浏览到已下载区域外 → 直接打开「下载地图」窗并预选（一次性，回到有图才
     * 复位；2026-11-13 起不再先弹说明框）。用 cov_checked 把关：首帧还没真正
     * 查过覆盖时（cov_state 仍是初始 0=COV_NONE）不误开。
     * ★ 只认 COV_NONE（不在任何已下载省 bbox 内）。COV_BBOX_ONLY 是"省已下载、
     *   这块没有路"（水域/未采集）或"显示层还在解码"，此时打开下载页会误导
     *   用户去下已经有的省——coverage_hint() 自己也是这么说的。 */
    bool outside = m_a->cov_checked && m_a->cov_state == COV_NONE;
    /* 同一片无图区只提示一次；但建议下载的叶子变了（从河北外沿走到河南外沿）
     * 就再提示一次，否则用户会以为"下载页只认第一次那个省"。 */
    const QString wantLeaf = QString::fromLatin1(m_a->cov_place.dl_name);
    if (outside && (!m_covPrompted || wantLeaf != m_covPromptedLeaf)) {
        m_covPrompted = true;
        m_covPromptedLeaf = wantLeaf;
        promptDownloadOutside();
    } else if (!outside) {
        m_covPrompted = false;
        m_covPromptedLeaf.clear();
    }

    /* 外部（如 C 核心自绘设置面板 / 直接改 settings）改了语言 → 同步刷新 Qt 控件。
     * 正常路径（≡菜单「设置 ▸ 语言」）由 handler 自己走 retranslateUi；这里只兜底。 */
    if ((int)i18n_lang() != m_lang) {
        m_lang = (int)i18n_lang();
        retranslateUi();
    }
}

/* ---------------------------------------------------------------------------
 * 启动后探测系统区域/语言：若与当前 lang 设置不一致（且本 app 恰好支持该语言），
 * 弹窗让用户决定是否切换。提示本身用"目标语言"书写，保证英文用户也能读懂。
 * 一旦用户做过决定（切换 或 保持），置 lang_autodetect=1 落盘，之后不再打扰。
 * ------------------------------------------------------------------------- */
void MainWindow::checkSystemLanguage()
{
    if (settings_get_int(m_a->cfg, "lang_autodetect", 0))
        return;                     /* 已询问过，尊重上次决定 */

    const QLocale sys = QLocale::system();

    /* 仅对「本 app 已提供翻译」的系统语言弹窗；其它语言暂无翻译，不弹窗打扰。 */
    I18nLang wanted;
    switch (sys.language()) {
        case QLocale::Chinese:    wanted = I18N_ZH; break;
        case QLocale::English:    wanted = I18N_EN; break;
        case QLocale::French:     wanted = I18N_FR; break;
        case QLocale::German:     wanted = I18N_DE; break;
        case QLocale::Spanish:    wanted = I18N_ES; break;
        case QLocale::Portuguese: wanted = I18N_PT; break;
        case QLocale::Italian:    wanted = I18N_IT; break;
        case QLocale::Japanese:   wanted = I18N_JA; break;
        default:                  return;          /* 不支持的系统语言，跳过 */
    }

    /* 先记一次"已询问"：无论用户最终选什么，之后都不再弹。 */
    settings_set_int(m_a->cfg, "lang_autodetect", 1);

    const int cur = settings_get_int(m_a->cfg, "lang", 0);
    if ((int)wanted == cur) {                 /* 系统语言与设置一致，无需打扰 */
        app_persist_settings(m_a);
        return;
    }

    /* 展示用名称：语言（含区域），例如 "English (United States)" / "中文（中国）"。 */
    QString sysName = sys.nativeLanguageName();
    if (sysName.isEmpty()) sysName = sys.name();

    QString title, msg, switchTxt, keepTxt;
    switch (wanted) {
    case I18N_ZH:
        title     = QStringLiteral("语言");
        msg       = QString("检测到系统语言/区域为 %1。切换为中文？").arg(sysName);
        switchTxt = QStringLiteral("切换为中文");
        keepTxt   = QStringLiteral("保持当前语言");
        break;
    case I18N_EN:
        title     = QStringLiteral("Language");
        msg       = QString("Your system language/region is %1. Switch Skedaddle to English?").arg(sysName);
        switchTxt = QStringLiteral("Switch to English");
        keepTxt   = QStringLiteral("Keep current language");
        break;
    case I18N_FR:
        title     = QStringLiteral("Langue");
        msg       = QString("Votre langue système est %1. Utiliser le français dans Skedaddle ?").arg(sysName);
        switchTxt = QStringLiteral("Utiliser le français");
        keepTxt   = QStringLiteral("Garder la langue actuelle");
        break;
    case I18N_DE:
        title     = QStringLiteral("Sprache");
        msg       = QString("Ihre Systemsprache ist %1. Skedaddle auf Deutsch umstellen?").arg(sysName);
        switchTxt = QStringLiteral("Auf Deutsch umstellen");
        keepTxt   = QStringLiteral("Aktuelle Sprache beibehalten");
        break;
    case I18N_ES:
        title     = QStringLiteral("Idioma");
        msg       = QString("Su idioma de sistema es %1. ¿Usar español en Skedaddle?").arg(sysName);
        switchTxt = QStringLiteral("Usar español");
        keepTxt   = QStringLiteral("Mantener el idioma actual");
        break;
    case I18N_PT:
        title     = QStringLiteral("Idioma");
        msg       = QString("O seu idioma de sistema é %1. Usar português no Skedaddle?").arg(sysName);
        switchTxt = QStringLiteral("Usar português");
        keepTxt   = QStringLiteral("Manter o idioma atual");
        break;
    case I18N_IT:
        title     = QStringLiteral("Lingua");
        msg       = QString("La tua lingua di sistema è %1. Usare l'italiano in Skedaddle?").arg(sysName);
        switchTxt = QStringLiteral("Usa italiano");
        keepTxt   = QStringLiteral("Mantieni la lingua attuale");
        break;
    case I18N_JA:
        title     = QStringLiteral("言語");
        msg       = QString("システムの言語/地域は %1 です。Skedaddle を日本語に切り替えますか？").arg(sysName);
        switchTxt = QStringLiteral("日本語を使用");
        keepTxt   = QStringLiteral("現在の言語を維持");
        break;
    default:
        return;
    }

    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(title);
    box.setText(msg);
    QPushButton *switchBtn = box.addButton(switchTxt, QMessageBox::AcceptRole);
    box.addButton(keepTxt, QMessageBox::RejectRole);
    box.setDefaultButton(switchBtn);
    box.exec();

    if (box.clickedButton() == switchBtn) {
        m_lang = (int)wanted;
        settings_set_int(m_a->cfg, "lang", m_lang);
        i18n_set_lang((I18nLang)m_lang);
        retranslateUi();            /* 重建菜单/标题/按钮等常驻文字 */
    }
    app_persist_settings(m_a);      /* 落盘 lang + lang_autodetect */
}

void MainWindow::retranslateUi()
{
    i18n_set_lang((I18nLang)m_lang);   /* 与 m_lang 对齐（外部改过也以它为准） */
    setWindowTitle(QStringLiteral("Skedaddle"));

    /* 主菜单 / 各子菜单全部重建（buildMenus 内已统一走 trc）。
     * clearMenus 会删掉坐标网右键菜单，故下面 rebuildGridCtx 一并重建。 */
    buildMenus();
    rebuildGridCtx();

    /* 右栏按钮：仅图标 + 悬停提示，重设提示 */
    if (m_zin)     m_zin->setToolTip(trc("放大"));
    if (m_zout)    m_zout->setToolTip(trc("缩小"));
    if (m_loc)     m_loc->setToolTip(trc("定位到关注点"));
    if (m_dayBtn)  m_dayBtn->setToolTip(trc("昼 / 夜 切换"));
    if (m_menuBtn) m_menuBtn->setToolTip(trc("主菜单"));
    if (m_satBtn)  m_satBtn->setToolTip(trc("卫星天顶图（信号强弱 / 定位状态）"));
    if (m_extBtn)  m_extBtn->setToolTip(trc("外部信号（NMEA 定位接入）"));
    if (m_revBtn) {
        QString label = trc("逆地理");
        m_revBtn->setText(label);
        m_revBtn->setFixedWidth(m_revBtn->fontMetrics().horizontalAdvance(label) + 16);
        m_revBtn->setToolTip(trc("逆地理编码（视口中心）"));
    }
    updateSearchHint();   /* 搜索框/按钮上的 sidecar 能力提示随语言刷新 */
    updateDatumTip();   /* 坐标网按钮提示随语言刷新 */

    /* 无边框窗口顶部拖动带（只有去掉系统标题栏时才存在） */
    if (m_winStrip) m_winStrip->setToolTip(trc("按住拖动窗口（双击最大化 / 还原）"));

    /* 搜索浮层 */
    if (m_searchBtn) {
        m_searchBtn->setText(trc("搜索"));
        m_searchBtn->setFixedWidth(m_searchBtn->fontMetrics().horizontalAdvance(trc("搜索"))
                                   + IconButton::kIcon + 14 + 16);
        m_searchBtn->setToolTip(m_lastPick.isEmpty()
            ? trc("搜索地点或道路（Ctrl+F）")
            : trc("搜索地点或道路（Ctrl+F）\n最近选择：") + m_lastPick);
    }
    if (m_search) m_search->setPlaceholderText(trc("搜索地点、道路…"));

    /* 轨迹 / 收藏、途经点 面板：仅当已打开时重画（避免凭空创建隐藏面板）。
     * 静态标题/按钮用保存的引用重设，动态行由 refresh* 用 trc 重建。 */
    if (m_trackPanelOpen && m_trackPanel) {
        if (m_trackCap)  m_trackCap->setText(trc("轨迹 / 收藏"));
        if (m_trackImp)  m_trackImp->setText(trc("导入 GPX…"));
        if (m_trackExp)  m_trackExp->setText(trc("导出全部…"));
        if (m_trackFav)  m_trackFav->setText(trc("收藏中心点"));
        refreshTrackPanel();
    }
    if (m_viaPanelOpen && m_viaPanel) {
        if (m_viaCap)   m_viaCap->setText(trc("途经点"));
        if (m_viaHint)  m_viaHint->setText(trc("面板开着时，点地图即可按顺序添加途经点；路线会依次经过它们。"));
        if (m_viaClr)   m_viaClr->setText(trc("清空"));
        refreshViaPanel();
    }

    /* 转向指令侧栏标题 */
    if (m_steps) {
        if (QWidget *p = m_steps->parentWidget())
            if (QDockWidget *d = qobject_cast<QDockWidget *>(p))
                d->setWindowTitle(trc("转向指令"));
    }

    /* 下载对话框已迁出到生产工作台，skedaddle 本体无需刷新其语言。 */

    /* 语言勾选态：语言菜单在 buildMenus 里已按当前 m_lang 重建并勾选，无需此处再设。 */
}

void MainWindow::showDownloadDialog()
{
    /* 下载功能已迁到独立的 skedaddle_workbench.exe（地图加工）。
     * 用户点"地图加工…"菜单时，直接拉起 workbench 子进程（detached），
     * 父子进程分离——关掉 workbench 不影响 skedaddle 本体。
     *
     * ★ 显式设 PATH：workbench.exe 被 detached 拉起时不继承 skedaddle 的
     *   启动环境，Qt DLL / sqlite / protobuf 找不到会 crash（0xC0000135/139）。
     *   用 QProcess 对象启动（detach 后 QProcess 析构不杀子进程）。 */
    const QString exe = QCoreApplication::applicationDirPath()
                        + QStringLiteral("/skedaddle_workbench.exe");
    if (QFileInfo::exists(exe)) {
        QProcess *proc = new QProcess(this);
        proc->setProgram(exe);
        proc->setWorkingDirectory(QCoreApplication::applicationDirPath());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        /* exe 同目录优先（Qt/protobuf/sqlite/zstd DLL 都在这） */
        QString path = QCoreApplication::applicationDirPath()
                       + QStringLiteral(";") + env.value(QStringLiteral("PATH"));
        env.insert(QStringLiteral("PATH"), path);
        proc->setProcessEnvironment(env);
        proc->startDetached();
        proc->deleteLater();
    } else {
        QMessageBox::information(this,
            QString::fromUtf8("地图加工"),
            QString::fromUtf8("未找到 skedaddle_workbench.exe\n"
                              "预期位置：%1").arg(exe));
    }
}

void MainWindow::promptDownloadOutside()
{
    /* 浏览到无图区：不再直接打开下载窗（已迁出），改为提示打开生产工作台。 */
    showDownloadDialog();
}

void MainWindow::onMapsDownloaded(const QString &name)
{
    if (app_reload_maps(m_a) == 0) {
        m_a->need_redraw = 1;
        QMessageBox::information(this, QString::fromUtf8("下载完成"),
            QString::fromUtf8("已下载并加载地图：%1").arg(name));
    } else {
        QMessageBox::warning(this, QString::fromUtf8("加载失败"),
            QString::fromUtf8("地图已下载，但重新加载图集失败，请重启程序。"));
    }
}

/* ---------------- 键盘 ---------------- */

void MainWindow::handleKey(int key)
{
    switch (key) {
    case Qt::Key_Q:
        m_a->quit = 1; close();
        break;
    case Qt::Key_Escape:
        if (m_hits->isVisible())      closeSearch();
        else if (m_search->isVisible()) hideSearch();   /* 收起输入框 */
        else if (m_a->su.active) { m_a->su.active = 0; m_a->need_redraw = 1; }
        else                     { m_a->quit = 1; close(); }
        break;
    case Qt::Key_D:
        cycleDayNight();
        break;
    case Qt::Key_Equal: case Qt::Key_Plus:
        mv_zoom_at(&m_a->view, 1.0, m_a->view.w / 2, m_a->view.h / 2);
        mv_clamp_zoom(&m_a->view, 3.0, 19.0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_Minus:
        mv_zoom_at(&m_a->view, -1.0, m_a->view.w / 2, m_a->view.h / 2);
        mv_clamp_zoom(&m_a->view, 3.0, 19.0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_C:
        app_nav_clear(m_a); m_a->need_redraw = 1;
        break;
    case Qt::Key_F:
        app_nav_fit(m_a); m_a->need_redraw = 1;
        break;
    case Qt::Key_P:
        app_nav_toggle_panel(m_a);
        break;
    case Qt::Key_G:
        app_nav_sim_toggle(m_a);
        break;
    case Qt::Key_T:
        app_nav_sim_follow(m_a);
        break;
    case Qt::Key_N:
        app_nav_sim_deviate(m_a);
        break;
    case Qt::Key_Period:
        app_nav_sim_speed(m_a, 1);
        break;
    case Qt::Key_Comma:
        app_nav_sim_speed(m_a, -1);
        break;
    case Qt::Key_BracketRight:
        app_set_font_size(m_a, m_a->font_size + 1); m_a->need_redraw = 1;
        break;
    case Qt::Key_BracketLeft:
        app_set_font_size(m_a, m_a->font_size - 1); m_a->need_redraw = 1;
        break;
    case Qt::Key_Left:
        mv_pan_pixels(&m_a->view,  60, 0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_Right:
        mv_pan_pixels(&m_a->view, -60, 0);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_Up:
        mv_pan_pixels(&m_a->view, 0,  60);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_Down:
        mv_pan_pixels(&m_a->view, 0, -60);
        m_a->interacting = 1;
        m_a->interact_until_ms = sk_now_ms() + 200;
        m_a->need_redraw = 1;
        break;
    case Qt::Key_O:
        m_a->show_contours = !m_a->show_contours;
        if (m_contourAct) m_contourAct->setChecked(m_a->show_contours);
        m_a->need_redraw = 1;
        break;
    case Qt::Key_V:
        m_a->voice_on = !m_a->voice_on;
        if (m_voiceAct) m_voiceAct->setChecked(m_a->voice_on);
        m_a->need_redraw = 1;
        break;
    case Qt::Key_X:
        toggleExtSignal();   /* 外部信号接入开/关（与右栏按钮同一入口） */
        break;
    default:
        if (key >= Qt::Key_0 && key <= Qt::Key_4) {
            m_a->max_class = key - Qt::Key_0;
            m_a->need_redraw = 1;
        }
        break;
    }
}
