/* main_window_menus.cpp — 菜单系统实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的菜单相关方法：
 *   clearMenus / rebuildGridCtx / buildMenus
 *   setShowGrid / syncGridToggleUi / setDatum / updateDatumTip
 *   updateGridBtn / toggleGrid / setGridType
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "utils/datum.h"
#include "utils/units.h"
#include "settings/settings.h"
#include "ui/window.h"

#include <QMenu>
#include <QAction>
#include <QActionGroup>
#include <QMenuBar>
#include <QToolButton>
#include <QSignalBlocker>
#include <QTimer>
#include <functional>

/* ---------------- 菜单系统 ---------------- */

/* Qt 5.11 的 addAction(text, shortcut, functor) 重载需要 context 对象，
 * 为避免模板匹配问题统一走显式 QAction：addAction → setShortcut → connect */
static QAction *addAct(QMenu *m, const QString &text, QKeySequence sc,
                       MainWindow *w, std::function<void()> fn)
{
    QAction *act = m->addAction(text);
    act->setShortcut(sc);
    QObject::connect(act, &QAction::triggered, w, [fn](bool) { fn(); });
    return act;
}

void MainWindow::clearMenus()
{
    m_datumActs.clear();
    m_gridTypeActs.clear();
    m_altActs.clear();
    m_altSig = -1;
    m_altsMenu = nullptr;
    if (m_gridCtx) { delete m_gridCtx; m_gridCtx = nullptr; m_gridShowAct = nullptr; }
    if (m_menuMain) {
        menuBar()->removeAction(m_menuMain->menuAction());
        delete m_menuMain;
        m_menuMain = nullptr;
    }
    m_setMenu = nullptr;
}

void MainWindow::rebuildGridCtx()
{
    if (!m_gridCtx) m_gridCtx = new QMenu(this);
    m_gridCtx->clear();
    /* 只留网格开关：坐标系选择已收进 ☰「设置」菜单（2026-11-22 起） */
    m_gridShowAct = m_gridCtx->addAction(trc("显示坐标网"));
    m_gridShowAct->setCheckable(true);
    connect(m_gridShowAct, &QAction::triggered, this, [this]() {
        setShowGrid(!m_canvas->isGridOn());
    });
}

void MainWindow::buildMenus()
{    clearMenus();

    m_menuMain = new QMenu(trc("菜单(&M)"), this);
    addAct(m_menuMain, trc("搜索地点"),
           QKeySequence(Qt::CTRL | Qt::Key_F), this, [this]() {
               showSearch();                       /* 按钮触发式：先展开输入框 */
           });
    addAct(m_menuMain, trc("清除路线"), QKeySequence(Qt::Key_C), this,
           [this]() { app_nav_clear(m_a); m_a->need_redraw = 1; });
    addAct(m_menuMain, trc("缩放到路线"), QKeySequence(Qt::Key_F), this,
           [this]() { app_nav_fit(m_a); m_a->need_redraw = 1; });
    /* 多方案：C 核心算 4 条（最快/最短/避收费/避非铺装），Qt 前端此前没有
     * 入口（C 自绘的备选方案面板在 qt_ui=1 时被跳过）。这里做成动态子菜单，
     * 算路完成后由 refreshAltMenu() 填充。 */
    m_altsMenu = m_menuMain->addMenu(trc("备选方案"));
    m_altSig = -1;
    addAct(m_menuMain, trc("跟随车头"), QKeySequence(Qt::Key_T), this,
           [this]() { app_nav_sim_follow(m_a); });
    addAct(m_menuMain, trc("地图加工…"), QKeySequence(), this,
           [this]() { showDownloadDialog(); });
    m_menuMain->addSeparator();
    addAct(m_menuMain, trc("退出"), QKeySequence(Qt::CTRL | Qt::Key_Q), this,
           [this]() { m_a->quit = 1; close(); });
    menuBar()->addMenu(m_menuMain);
    /* ★ 取消可见菜单栏：保留 menuBar 对象以便键盘快捷键（Ctrl+F/G/N/0-4 等）
     *   仍生效，但把可见菜单栏本身隐藏（设 0 高、不可见）。全部功能收进右栏
     *   「≡主菜单」一个弹出按钮（下方把其余 5 个子菜单挂进 m_menuMain）。 */
    menuBar()->setVisible(false);
    menuBar()->setFixedHeight(0);

    QMenu *msim = new QMenu(trc("模拟导航(&S)"), this);
    addAct(msim, trc("开始 / 停止"), QKeySequence(Qt::Key_G), this,
           [this]() { app_nav_sim_toggle(m_a); });
    addAct(msim, trc("注入偏航（触发重算）"), QKeySequence(Qt::Key_N), this,
           [this]() { app_nav_sim_deviate(m_a); });
    addAct(msim, trc("加速"), QKeySequence(Qt::Key_Period), this,
           [this]() { app_nav_sim_speed(m_a, 1); });
    addAct(msim, trc("减速"), QKeySequence(Qt::Key_Comma), this,
           [this]() { app_nav_sim_speed(m_a, -1); });

    QMenu *mview = new QMenu(trc("视图(&V)"), this);
    for (int k = 0; k <= 4; k++) {
        addAct(mview, QString::asprintf(i18n_tr("道路细节 LOD %d"), k), QKeySequence(), this,
               [this, k]() { m_a->max_class = k; m_a->need_redraw = 1; });
    }
    mview->addSeparator();
    addAct(mview, trc("字号增大"), QKeySequence(Qt::Key_BracketRight), this,
           [this]() { app_set_font_size(m_a, m_a->font_size + 1); m_a->need_redraw = 1; });
    addAct(mview, trc("字号减小"), QKeySequence(Qt::Key_BracketLeft), this,
           [this]() { app_set_font_size(m_a, m_a->font_size - 1); m_a->need_redraw = 1; });
    mview->addSeparator();
    addAct(mview, trc("浮层透明度…"), QKeySequence(), this,
           [this]() { showOverlayAlphaDialog(); });

    /* 坐标系（大地基准）：切基准后经纬网与**右下角坐标读数**都按该基准呈现。
     * 2026-11-22 起挂在「设置」子菜单里（原来挂 ☰ 顶级），坐标网按钮改为纯开关后，
     * 这里是唯一的坐标系选择入口。勾选态与右栏坐标网按钮悬停提示同步。 */
    QMenu *mdatum = new QMenu(trc("坐标系(&C)"), this);
    for (int i = 0; i < DATUM_COUNT; i++) {
        QAction *act = mdatum->addAction(QString::fromUtf8(datum_label((DatumId)i)));
        act->setCheckable(true);
        act->setData(i);
        act->setChecked(m_a->datum == i);
        connect(act, &QAction::triggered, this, [this, i]() { setDatum(i); });
        m_datumActs.append(act);
    }

    /* 轨迹 / 收藏：导入 GPX、导出全部、收藏中心点。 */
    QMenu *mgpx = new QMenu(trc("轨迹(&K)"), this);
    addAct(mgpx, trc("导入 GPX…"), QKeySequence(Qt::CTRL | Qt::Key_I), this,
           [this]() { importGpx(); });
    addAct(mgpx, trc("导出全部为 GPX…"), QKeySequence(Qt::CTRL | Qt::Key_E), this,
           [this]() { exportGpx(); });
    addAct(mgpx, trc("收藏视口中心"), QKeySequence(Qt::CTRL | Qt::Key_D), this,
           [this]() { favCenter(); });
    addAct(mgpx, trc("轨迹 / 收藏面板"), QKeySequence(), this,
           [this]() { toggleTrackPanel(); });

    /* 地图信息显示 / 播报开关：原 SDL 设置面板承载的开关，#88 拆 SDL 壳后由 Qt 菜单接管。
     * 全部收进「设置」子菜单——等高线从「视图」移入、昼夜模式从主菜单移入，统一集散。
     * 均可勾选，勾选态与对应快捷键（语音=V 键、等高线=O 键、昼夜=D 键）同步。
     * 字段由 app_persist_settings 在退出时落盘，这里只切运行时值 + 请求重绘。 */
    QMenu *mset = new QMenu(trc("设置(&P)"), this);
    /* —— 地图信息显示开关（统一收进「设置」） —— */
    /* 坐标网细分刻度线：每格 5 等分，依附网格开关（网格关时不画）。 */
    {
        QAction *act = mset->addAction(trc("网格细分刻度"));
        act->setCheckable(true);
        act->setChecked(m_a->grid_subdiv);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->grid_subdiv = act->isChecked() ? 1 : 0;
            m_a->need_redraw = 1;
        });
        m_subdivAct = act;
    }
    /* 网格类型（与坐标系解耦）：经纬网 / 方里格，默认经纬网（WGS84）。
     * 两个 radio 动作，勾选态随 m_a->grid_type 同步；点击走 setGridType（持久化+重绘）。 */
    {
        QMenu *mg = mset->addMenu(trc("网格类型"));
        const char *names[2] = { "经纬网（度）", "方里格（公里）" };
        for (int i = 0; i < 2; i++) {
            QAction *act = mg->addAction(trc(names[i]));
            act->setCheckable(true);
            act->setChecked(m_a->grid_type == i);
            connect(act, &QAction::triggered, this, [this, i]() {
                setGridType(i);
                /* 同步同组另一个动作的勾选态 */
                for (QAction *a : m_gridTypeActs) a->setChecked(a->data().toInt() == m_a->grid_type);
            });
            act->setData(i);
            m_gridTypeActs.append(act);
        }
    }
    /* 坐标系（大地基准）收进「设置」：紧挨网格类型，两者共同决定网格与读数口径。 */
    mset->addMenu(mdatum);
    {
        QAction *act = mset->addAction(trc("POI 显示"));
        act->setCheckable(true);
        act->setChecked(m_a->show_poi);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->show_poi = act->isChecked() ? 1 : 0;
            m_a->need_redraw = 1;
        });
        m_poiAct = act;
    }
    {
        QAction *act = mset->addAction(trc("地名标注"));
        act->setCheckable(true);
        act->setChecked(m_a->show_labels);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->show_labels = act->isChecked() ? 1 : 0;
            m_a->need_redraw = 1;
        });
        m_labelsAct = act;
    }
    /* 等高线：从「视图」菜单移入「设置」，勾选态与 O 键同步 */
    {
        QAction *act = mset->addAction(trc("等高线"));
        act->setCheckable(true);
        act->setChecked(m_a->show_contours);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->show_contours = act->isChecked() ? 1 : 0;
            m_a->need_redraw = 1;
        });
        m_contourAct = act;
    }
    /* 地形底纹：.terr 栅格由 gen_terrain 生成，数据存在时 app_init 自动加载。
     * 以前只能默认全开/全关，用户没有开关；这里补上与 C 核心的单一入口。 */
    {
        QAction *act = mset->addAction(trc("地形底纹"));
        act->setCheckable(true);
        act->setChecked(m_a->show_terrain);
        act->setToolTip(trc("显示 hillshade/slope 地形底纹（没有地形数据时无变化）"));
        connect(act, &QAction::triggered, this, [this, act]() {
            app_set_show_terrain(m_a, act->isChecked() ? 1 : 0);
        });
        m_terrainAct = act;
    }
    mset->addSeparator();
    /* 昼夜模式：白天(手动) / 夜间(手动) / 自动(日出日落) 三态。
     * 夜间动作是"手动夜间"开关；自动动作是"按日出日落自动"开关。两者互斥组：
     * 勾自动 → 运行时按视口中心+本地时间算昼/夜（核心每帧刷新）；勾夜间 → 强制夜间。
     * 都不勾 → 白天。勾选态与 D 键、右栏昼/夜按钮同步（见 applyDayNight）。 */
    {
        QAction *act = mset->addAction(trc("夜间模式"));
        act->setCheckable(true);
        act->setChecked(m_a->day_night_mode == 1);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->day_night_mode = act->isChecked() ? 1 : 0;   /* 夜间(手动) / 白天(手动) */
            applyDayNight();
        });
        m_dayNightAct = act;

        QAction *aauto = mset->addAction(trc("自动（日出日落）"));
        aauto->setCheckable(true);
        aauto->setChecked(m_a->day_night_mode == 2);
        connect(aauto, &QAction::triggered, this, [this, aauto]() {
            /* 勾自动 → mode=2；取消自动 → 退回当前有效昼/夜的手动值 */
            m_a->day_night_mode = aauto->isChecked() ? 2
                                 : (m_a->day_night ? 1 : 0);
            applyDayNight();
        });
        m_dayNightAutoAct = aauto;
    }
    mset->addSeparator();
    /* 语音播报：与 V 键同步 */
    {
        QAction *act = mset->addAction(trc("语音播报"));
        act->setCheckable(true);
        act->setChecked(m_a->voice_on);
        connect(act, &QAction::triggered, this, [this, act]() {
            m_a->voice_on = act->isChecked() ? 1 : 0;
            m_a->need_redraw = 1;
        });
        m_voiceAct = act;
    }
    /* 出行方式（2026-11-12）：驾车 / 骑行 / 步行。
     * ★ 用 QActionGroup 管互斥，不要 setChecked 手同步 —— 那会触发 toggled
     *   递归（本项目踩过 SIGSEGV）。
     * ★ 2026-11-16：这里**只写 App 字段**，绝不 router_set_profile。Router 归
     *   算路线程独占，主线程改 opt 会与在飞的 A* 抢同一块内存（权重中途换公式）。
     *   新方式随 nav_request 的快照下发，worker 自己配置。 */
    {
        QMenu *mp = mset->addMenu(trc("出行方式"));
        QActionGroup *grp = new QActionGroup(this);
        grp->setExclusive(true);
        const char *names[3] = { "驾车", "骑行", "步行" };
        for (int i = 0; i < app_route_profile_count() && i < 3; i++) {
            QAction *act = mp->addAction(trc(names[i]));
            act->setCheckable(true);
            act->setData(i);
            act->setChecked(app_route_profile_clamp(m_a->route_profile) == i);
            grp->addAction(act);
        }
        connect(grp, &QActionGroup::triggered, this, [this](QAction *act) {
            int v = app_route_profile_clamp(act->data().toInt());
            m_a->route_profile = v;               /* Router 不在这里改：见上 */
            settings_set_int(m_a->cfg, "route_profile", v);
            app_persist_settings(m_a);
            m_a->need_redraw = 1;
            /* 已经选好起终点就按新方式重算一条（与途经点面板同一个入口）；
               没选则只改设置，下一次算路自动生效。 */
            if (m_a->pick_a.have && m_a->pick_b.have) nav_request(m_a);
        });
    }
    /* 单位制（2026-11-12）：公制 / 英制。所有距离出口读 utils/units 的全局值。 */
    {
        QMenu *mu = mset->addMenu(trc("单位制"));
        QActionGroup *grp = new QActionGroup(this);
        grp->setExclusive(true);
        const char *names[2] = { "公制（米 / 公里）", "英制（英尺 / 英里）" };
        for (int i = 0; i < 2; i++) {
            QAction *act = mu->addAction(trc(names[i]));
            act->setCheckable(true);
            act->setData(i);
            act->setChecked(m_a->unit_system == i);
            grp->addAction(act);
        }
        connect(grp, &QActionGroup::triggered, this, [this](QAction *act) {
            int v = act->data().toInt() == UNITS_IMPERIAL ? UNITS_IMPERIAL : UNITS_METRIC;
            m_a->unit_system = v;
            units_set_system(v);
            settings_set_int(m_a->cfg, "unit_system", v);
            app_persist_settings(m_a);
            m_a->need_redraw = 1;
        });
    }
    /* 最近地点（2026-11-12）：只列最近 8 条，点一条把视口移过去。
     * ★ 菜单在构造时按已载入的 history 建好；新点选的地点下次启动可见
     *   （与语言/坐标系等设置项一致，不做动态重建，避免弹菜单时删自己）。 */
    {
        QMenu *mh = mset->addMenu(trc("最近地点"));
        int n = m_a->history.n < 8 ? m_a->history.n : 8;
        if (n == 0) {
            QAction *none = mh->addAction(trc("（暂无）"));
            none->setEnabled(false);
        }
        for (int i = 0; i < n; i++) {
            char b[256];
            history_format(&m_a->history, i, b, sizeof(b));
            QAction *act = mh->addAction(QString::fromUtf8(b));
            connect(act, &QAction::triggered, this, [this, i]() {
                if (i >= m_a->history.n) return;
                m_a->view.lat = m_a->history.v[i].lat;
                m_a->view.lon = m_a->history.v[i].lon;
                m_a->need_redraw = 1;
            });
        }
        QAction *clr = mh->addAction(trc("清空历史"));
        connect(clr, &QAction::triggered, this, [this]() {
            history_clear(&m_a->history);
            history_save(&m_a->history);
            m_a->need_redraw = 1;
        });
    }
    /* 语言：在「设置」菜单里选（持久化到 settings.ini 的 lang 键）。
     * 菜单项显示各语言自称（endonym，恒定不变），勾选当前项；新增语言只改
     * i18n.c 的 g_langs 表 + lang/<code>.xml，这里自动列出，无需改 UI。 */
    {
        QMenu *mlang = mset->addMenu(trc("语言"));
        for (int i = 0; i < i18n_lang_count(); i++) {
            I18nLang id = static_cast<I18nLang>(i);
            QAction *a = mlang->addAction(QString::fromUtf8(i18n_lang_name(id)));
            a->setCheckable(true);
            a->setData(i);
            if (i == m_lang) a->setChecked(true);
        }
        connect(mlang, &QMenu::triggered, this, [this](QAction *a) {
            int v = a->data().toInt();
            settings_set_int(m_a->cfg, "lang", v);
            i18n_set_lang((I18nLang)v);
            app_persist_settings(m_a);
            m_lang = v;
            /* 延到下一事件循环再重画：此刻正在 emit 语言菜单的 triggered，
             * 直接 retranslateUi 会当场 delete 掉这个还在发信号的菜单，不安全。 */
            QTimer::singleShot(0, this, [this]() { retranslateUi(); });
        });
    }
    m_setMenu = mset;

    /* 把 5 个功能子菜单挂进「≡主菜单」弹出按钮，取消顶栏后作为唯一入口 */
    m_menuMain->addMenu(msim);
    m_menuMain->addMenu(mview);
    m_menuMain->addMenu(mgpx);
    m_menuMain->addMenu(mset);

    /* 主菜单（含各子菜单）视觉样式：半透明白底 + 圆角 + 细边框 + 悬浮高亮 +
     * 细分隔线，与浮层/比例尺同一套视觉语言（仅淡底板、文字保持清晰）。
     * 6 个 QMenu 各设一份（子菜单是独立顶层窗口，不继承父菜单的 object stylesheet）。 */
    static const char *kMenuQss =
        "QMenu{background-color:rgba(252,252,250,0.96);border:1px solid rgba(40,60,95,0.35);"
        "border-radius:10px;padding:5px;color:#1e2430;font-size:13px;}"
        "QMenu::item{padding:7px 26px 7px 12px;border-radius:6px;spacing:8px;}"
        "QMenu::item:selected{background-color:rgba(40,90,160,0.16);color:#14233b;}"
        "QMenu::item:disabled{color:rgba(120,130,145,0.6);}"
        "QMenu::separator{height:1px;background:rgba(40,60,95,0.18);margin:5px 10px;}"
        "QMenu::indicator{width:16px;height:16px;}";
    m_menuMain->setStyleSheet(kMenuQss);
    msim->setStyleSheet(kMenuQss);
    mview->setStyleSheet(kMenuQss);
    mdatum->setStyleSheet(kMenuQss);
    mgpx->setStyleSheet(kMenuQss);
    mset->setStyleSheet(kMenuQss);
    if (m_altsMenu) m_altsMenu->setStyleSheet(kMenuQss);

    /* 启动时按当前 mode 同步一次昼夜勾选态（自动模式按真实视口算初始昼/夜）。 */
    applyDayNight();
    refreshAltMenu();
}

void MainWindow::refreshAltMenu()
{
    if (!m_altsMenu) return;
    int feasible = 0;
    if (m_a->have_alts) {
        for (int k = 0; k < m_a->ralts.n; k++)
            if (m_a->ralts.err[k] == 0) feasible++;
    }
    /* 签名只包含“菜单内容会变”的量；选中项变化只同步勾选态，不重建菜单
     * （在 QAction::triggered 里 delete 自己会让 Qt 崩）。 */
    int sig = feasible * 1000 + (m_a->ralts.n & 0xff) * 10
              + (m_a->have_rr ? (int)(m_a->rr.n & 0xf) : 0);
    if (sig == m_altSig) {
        for (int i = 0; i < m_altActs.size(); i++)
            m_altActs[i]->setChecked(m_altActs[i]->data().toInt() == m_a->sel_alt);
        return;
    }
    m_altSig = sig;
    m_altsMenu->clear();
    m_altActs.clear();
    if (!m_a->have_alts || feasible == 0) {
        QAction *none = m_altsMenu->addAction(trc("（暂无，先算一条路线）"));
        none->setEnabled(false);
        return;
    }
    for (int k = 0; k < m_a->ralts.n; k++) {
        if (m_a->ralts.err[k] != 0) continue;
        const char *u = "km";
        double v = units_big_parts(m_a->ralts.total_m[k], units_get_system(), &u);
        QString text = QString::fromUtf8(m_a->ralts.tag[k])
            + QStringLiteral("  ")
            + QString::asprintf("%.1f %s · %.0f 分", v, u,
                                m_a->ralts.total_s[k] / 60.0);
        QAction *act = m_altsMenu->addAction(text);
        act->setCheckable(true);
        act->setData(k);
        act->setChecked(k == m_a->sel_alt);
        connect(act, &QAction::triggered, this, [this, k]() {
            app_nav_select_alt(m_a, k);
            for (int i = 0; i < m_altActs.size(); i++)
                m_altActs[i]->setChecked(m_altActs[i]->data().toInt() == k);
            m_a->need_redraw = 1;
        });
        m_altActs.append(act);
    }
}

/* ---------------- 坐标网 / 坐标系 ---------------- */

void MainWindow::setShowGrid(bool v)
{
    if (m_canvas) m_canvas->setShowGrid(v);
    /* ★ 三处勾选态统一在这里同步：右栏按钮（QSignalBlocker 堵 clicked 回环）、
     *   右键菜单「显示坐标网」、悬停提示。除了按钮点击外，--grid 等其它入口
     *   也走这里，不在此同步就会出现"网格明明开着、按钮/菜单却是灭的"。 */
    if (m_gridBtn) {
        QSignalBlocker blk(m_gridBtn);
        m_gridBtn->setChecked(v);
    }
    if (m_gridShowAct)
        m_gridShowAct->setChecked(v);
    updateGridBtn();
}

/* 只同步勾选态、不动运行时值：右键菜单弹出前 + 按钮创建后各用一次
 * （网格初始态可能由 --grid 等入口直接写进 canvas，绕过 setShowGrid）。 */
void MainWindow::syncGridToggleUi()
{
    const bool on = m_canvas && m_canvas->isGridOn();
    if (m_gridBtn) {
        QSignalBlocker blk(m_gridBtn);
        m_gridBtn->setChecked(on);
    }
    if (m_gridShowAct)
        m_gridShowAct->setChecked(on);
}

void MainWindow::setDatum(int id)
{
    if (id < 0 || id >= DATUM_COUNT) id = DATUM_WGS84;
    m_a->datum = id;
    updateDatumTip();
    for (QAction *a : m_datumActs)
        a->setChecked(a->data().toInt() == id);
    /* 落盘延到 app_shutdown（app_persist_settings 统一写回 settings.ini） */
    settings_set_int(m_a->cfg, "datum", id);
    m_a->need_redraw = 1;   /* 经纬网/读数立即按新基准重绘 */
}

/* 坐标网按钮的悬停提示：简洁三行，避免超出界面、也别堆砌长篇来源说明
 * （datum_note 的来龙去脉已随菜单项/坐标系说明承载，不再塞进窄按钮的提示）。
 * 网格类型（经纬网/方里格）与坐标系（大地基准）已解耦、都在 ☰「设置」菜单选；
 * 提示随 setGridType/setDatum/开关态刷新。 */
void MainWindow::updateDatumTip()
{
    if (!m_gridBtn) return;
    const DatumId id = (DatumId)(m_a ? m_a->datum : DATUM_WGS84);
    const int gt = m_a ? m_a->grid_type : GRID_GK;
    const bool on = m_canvas && m_canvas->isGridOn();
    QString tip;
    tip += trc("坐标网：%1\n")
               .arg(on ? trc("开") : trc("关"));
    tip += trc("坐标系：%1    网格：%2\n")
               .arg(QString::fromUtf8(datum_label(id)))
               .arg(gt == GRID_GK ? trc("方里格") : trc("经纬网"));
    tip += trc("点击开关 · 坐标系在「设置」菜单选择");
    m_gridBtn->setToolTip(tip);
}

/* 同步坐标网按钮：按钮只显示图标（不再写"关"或坐标系名，避免遮挡右栏）。
 * 当前坐标系 / 开关态 / 网格类型（经纬网或方里格）全部由悬停提示承载
 * （J 先生要求：按钮不显示"关"，鼠标悬停看提示即可）。 */
void MainWindow::updateGridBtn()
{
    if (!m_gridBtn) return;
    updateDatumTip();
}

/* 坐标网「显示坐标网」开关（右键菜单用）：仅**开关**网格。
 * 坐标系切换收进 ☰「设置」子菜单，网格类型与坐标系已解耦（按钮不再碰坐标系）。 */
void MainWindow::toggleGrid()
{
    if (m_canvas) m_canvas->setShowGrid(!m_canvas->isGridOn());
}

void MainWindow::setGridType(int t)
{
    if (t != GRID_LATLON && t != GRID_GK) t = GRID_GK;
    m_a->grid_type = t;
    settings_set_int(m_a->cfg, "grid_type", t);
    m_a->need_redraw = 1;
    updateGridBtn();
}
