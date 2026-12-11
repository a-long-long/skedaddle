#ifndef SKEDADDLE_QT_MAIN_WINDOW_H
#define SKEDADDLE_QT_MAIN_WINDOW_H

/* Qt 前端主窗口：nav-desktop 同款界面元素，全部用真控件——
 *   取消顶栏菜单栏：全部功能收进右栏「≡主菜单」一个弹出按钮（Qt 弹出菜单）。
 *   **浮在地图上的独立按钮**（不进任何工具栏）：
 *       左上角：搜索按钮（点击才展开搜索框）
 *       右上角：放大 / 缩小 / 定位 / 昼夜 / 坐标网(点击开关，坐标系在「设置」菜单选) / 轨迹 / ≡主菜单
 *   左侧步骤面板（QDockWidget + QListWidget）：转向指令列表
 * 地图画布（MapCanvas）作为 centralWidget，负责渲染与地图交互。
 *
 * ★ 没有底部状态栏：原先的 QStatusBar（经纬度/缩放/帧耗时/省与边数/导航
 *   信息 + 路线摘要）已取消。坐标信息改由画布上的浮层承担——
 *   右下角是光标/中心经纬度（drawCursorCoords），左下角是路线里程/算路
 *   状态（drawRouteInfo），视觉与比例尺一致，且 UI 自检 ⑨⑩ 扫的正是画布。
 *
 * ★ 为什么**没有顶栏**（原先有一个 QToolBar 放搜索按钮和页签）：
 *   地图 app 的惯例是"控件浮在地图上"，不占一条独立的横栏。
 *   一条常驻工具栏会挤掉地图的垂直空间，也让界面显得像桌面软件而不是导航 app。
 *   现在只有：地图（浮着按钮 + 一个「≡主菜单」弹出按钮）。底部状态栏已取消。
 *
 * ★ 两个浮层都挂在 MapCanvas 上（parent=m_canvas），随画布尺寸变化重新定位
 *   （靠 MainWindow::eventFilter 监听画布的 Resize）：
 *       m_searchOverlay —— 左上角的搜索按钮/搜索框
 *       m_rightOverlay —— 右上角的地图操作按钮
 *
 * ★ 浮层**不占布局空间**，所以"展开搜索框"既不会改变画布尺寸，也不会让
 *   右上角的按钮挪位（这两条都有 UI 自检断言）。
 */
#include <QMainWindow>
#include <QMenu>
#include <QList>
#include <QPoint>
#include <QRect>

extern "C" {
#include "ui/window.h"
}
#include "i18n/i18n.h"

class QLineEdit;
class QListWidget;
class QPushButton;
class QLabel;
class QToolButton;
class QLabel;
class QTimer;
class QToolButton;
class QWidget;
class MapCanvas;
/* DownloadDialog 已迁到 src/workbench/，skedaddle 本体不再持有其指针。 */
class SkSatelliteSource;   /* 真实卫星源（仅 HAVE_QT_POSITIONING 实例化）*/
class SkNmeaSource;        /* 外部定位信号源（NMEA over TCP/UDP/串口）*/

class MainWindow : public QMainWindow {
public:
    MainWindow(App *a, QWidget *parent = nullptr);
    ~MainWindow() override;

    void start();                        /* 启动主循环定时器（33ms 一拍） */
    /* 无人值守截图：渲染一帧 → 存 PNG（--shot=路径 用，跑在 offscreen 平台） */
    bool takeShot(const QString &path);
    /* 坐标网叠加层开关（右栏「坐标网」按钮 / --grid 用） */
    void setShowGrid(bool v);

    /* 坐标系（大地基准）切换：☰「设置」子菜单（2026-11-22 起唯一入口；坐标网按钮
     * 已改纯开关不再碰坐标系）；右栏按钮悬停提示里显示"当前坐标系"（updateDatumTip） */
    void setDatum(int id);
    void updateDatumTip();             /* 刷新坐标网按钮悬停提示里的"当前坐标系 + 网格类型" */
    void toggleGrid();                 /* 开关网格（右键菜单等入口共用；不碰坐标系） */
    void syncGridToggleUi();           /* 只同步按钮/右键菜单勾选态（不动运行时值） */
    void setGridType(int t);           /* 设置网格类型（0 经纬网 / 1 方里格），持久化 */
    void updateGridBtn();              /* 同步按钮悬停提示（图标本身不显文字） */
    void applyOverlayAlpha();          /* 把 App::ovl_alpha 作用到本前端的浮层上 */
    QString trackPanelStyle(int pct) const; /* 轨迹面板样式表：底板按 pct 淡、文字不透明 */
    void showOverlayAlphaDialog();     /*「浮层透明度…」对话框：每个浮层一根滑杆 */

    /* ---- GPX 轨迹 / 收藏 ----
     * 面板是右栏左侧的浮层（和右栏按钮同一层，不参与布局 ⇒ 不影响按钮坐标）。
     * importGpx / exportGpx 弹 QFileDialog；favCenter 收藏视口中心。 */
    void toggleTrackPanel();
    void importGpx();
    void exportGpx();
    void favCenter();
    void gpxDelTrack(int idx);     /* 删一条轨迹（库 + 内存） */
    void gpxDelFav(int idx);       /* 删一个收藏 */
    void refreshTrackPanel();      /* 轨迹/收藏列表内容与 App 同步后重画面板 */

    /* 途经点面板（右栏「途经点」按钮弹出；挂在画布上的浮层）。
     * 列表显示当前所有途经点（按经过顺序），每行可删除；底部「清空」一键清空。
     * 点击地图（在拾取模式下）新增途经点，route 重算会经过它们。 */
    void toggleViaPanel();
    void refreshViaPanel();        /* 途经点列表与 App::via[] 同步后重画面板 */

    /* MapCanvas 键盘事件转发到这里（焦点在画布上） */
    void handleKey(int key);

    /* 昼夜三态：在 白天(0)→夜间(1)→自动(2) 之间循环（D 键 / 右栏昼/夜按钮共用）。
     * applyDayNight 把 day_night_mode 换算成有效 day_night 并同步菜单勾选态。 */
    void cycleDayNight();
    void applyDayNight();

    /* 多语言：切换语言后重画所有常驻 Qt 控件文字（窗口标题/菜单/按钮/提示…）。
     * C 核心自绘部分由 i18n_tr 在每帧渲染时按当前语言取串，无需此处处理。 */
    void retranslateUi();

    /* 无头 UI 自检（--ui-test 用）：断言"搜索按钮→点击→输入框出现→Esc 收起"
     * 这条交互链，以及每个按钮都有悬停提示。
     * 全部通过返回 0，任一条不符返回非 0（并在 stderr 打印失败项）。
     * ★ 为什么要有：截图只能证明**静态**样子对，证明不了"点了真的会出现" ——
     *   这类"注释写了 ≠ 路径落实"的洞本项目踩过好几次（窗口最小化按钮）。 */
    int runUiSelfTest();

    /* 展开搜索框（--shot-search 用）：截图前调它，能看到输入框展开态的样子。
     * 不走点击事件，直接调内部方法 —— 截图要的是**确定的**展开态，
     * 而不是"点一下之后希望它恰好展开了"。 */
    void expandSearchForShot();

    /* 打开轨迹/收藏面板（--shot-track 用）：同上，截图前拿到确定的面板展开态。
     * 导入的 GPX 会先进 store（--gpx 在 main 里先跑），所以面板里就是有内容的。 */
    void openTrackPanelForShot();

    /* 无图区 → 直开下载窗 + 预选下载（--shot-nomap 用）：不问"窗有没有开、
     * 选没选中"这种靠眼睛的问题，而是把两件事变成返回值：
     *   ① 反查结果里有没有"该下哪一块"（dl_name/dl_label）；
     *   ② DownloadDialog::selectByLeaf 能不能真的命中那个叶子并选中它。
     * 返回 0 = 全对；非 0 = 有失败（调用方直接用退出码）。
     * （2026-11-13：中间的"需要下载地图"说明弹窗已去除，改为一打开
     *   DownloadDialog 就预选——原第②条弹窗文案断言随之删除。） */
    int runNoMapPromptForShot();

    /* 无头下载自检入口（历史 --dl-test）。下载对话框已迁到 skedaddle_workbench，
     * 本入口现只返回失败哨兵 DL-TEST-REMOVED，避免旧脚本把“跳过”当“通过”。
     * 真实下载链路由工作台负责；网络依赖 ⇒ 不进默认 regress。 */
    int runDownloadSelfTest(const QString &leaf);

    /* 几何读取器（UI 自检 / 截图用）：浮层贴对了地方没有，只能问几何。
     * 曾因 layoutOverlays 里用 isVisible() 判断面板显隐，导致 --shot-track
     * （窗口还没 show）时面板永远停在 (0,0) —— 这条就是钉那个 bug 的。 */
    QSize  canvasSize() const;
    QPoint rightOverlayPos() const;
    QPoint trackPanelPos() const;
    QSize  trackPanelSize() const;
    bool   trackPanelVisible() const;

    /* 途经点面板几何读取（UI 自检用，与轨迹面板同套路） */
    QPoint viaPanelPos() const;
    QSize  viaPanelSize() const;
    bool   viaPanelVisible() const;

protected:
    /* 监听画布 Resize（右栏浮层重新定位）+ 搜索框的 Esc（收起搜索框） */
    bool eventFilter(QObject *obj, QEvent *ev) override;

private:
    void buildMenus();
    void clearMenus();                    /* 清空 m_menuMain 等子菜单（语言切换后重建） */
    void refreshAltMenu();                /* 多方案结果 → 「备选方案」子菜单 */
    void rebuildGridCtx();                /* 重建「坐标网」右键菜单（多语言文本） */
    void buildSearchOverlay();            /* 左上角：搜索按钮 + 搜索框浮层 */
    void buildRightCol();
    void buildWindowDragStrip();          /* 无边框窗口：顶部透明拖动带（双击最大化） */
    void toggleWindowMaximized();         /* 铺满可用区 / 还原（不依赖 WM 状态） */
    void buildStepsDock();

    void showSearch();                   /* 点搜索按钮 → 展开输入框并聚焦 */
    void hideSearch();                   /* 收起输入框 → 回到按钮态 */
    void doSearch(const QString &text);  /* 文本变化 → 查询 → 弹结果列表 */
    void commitHit(int idx);             /* 选中某条结果：跳过去 */
    void closeSearch();
    void reverseAtCenter();              /* 逆地理：当前关注点 → 地址浮层 */
    void showReverseResult(const QString &text);
    void updateSearchHint();             /* sidecar 能力提示同步到搜索框/按钮 */
    void tick();                         /* 主循环一拍：画布 tick + UI 刷新 */
    /* 启动后探测系统区域/语言：与当前 lang 设置不一致且本 app 支持时，
     * 弹窗让用户决定是否切换；记录一次决定后不再打扰。仅交互模式（start）触发，
     * --ui-test/--shot 不调用 start，故不会在无头模式弹窗卡住。 */
    void checkSystemLanguage();
    void refreshSteps();
    void locateGpxRow(int kind, int idx); /* 双击面板某行：把视口挪到那条轨迹/收藏 */
    void locate();                       /* 定位按钮：回到关注点 */
    void layoutOverlays();               /* 两个浮层贴到画布上（画布尺寸变了要重贴） */
    void toggleSatellite();              /* 右栏「卫星」按钮：切换天顶图浮层 + 持久化 */
    void toggleExtSignal();              /* 右栏「外部信号」按钮：开/关 NMEA 信号接入 */
    void showExtSignalDialog();          /* 外部信号连接配置对话框（协议/地址/端口/串口） */
    void applyExtSignal();               /* 每帧把外部定位/卫星接入 App 与模型（信号丢失则回退） */
    void connectExt();                   /* 按 settings 读连接配置并接外部信号源（启动 / 重连用） */
    void startGpsAutoDetect();           /* 启动异步自动探测串口/蓝牙 GPS，探到就自动接（extsig_on==0 时） */

    /* ---- 下载地图（菜单「下载地图…」+ 浏览到区域外自动提示）---- */
    void showDownloadDialog();           /* 打开下载对话框（全球 Geofabrik 列表） */
    void promptDownloadOutside();        /* 浏览到已下载区域外：直接开下载窗并预选 */
    void onMapsDownloaded(const QString &name);  /* 下载+转换完成后重载图集 */

    App          *m_a;
    MapCanvas    *m_canvas;
    QWidget      *m_searchOverlay = nullptr; /* 左上角浮层容器（挂在画布上） */
    QToolButton  *m_searchBtn = nullptr; /* 「搜索」按钮（点它才出输入框） */
    QToolButton  *m_revBtn    = nullptr; /* 「逆地理」按钮：视口中心 → 地址 */
    QLineEdit    *m_search = nullptr;    /* 搜索输入框（默认隐藏） */
    QListWidget  *m_hits   = nullptr;    /* 搜索结果浮层 */
    QLabel       *m_reverseLabel = nullptr; /* 逆地理结果浮层 */
    QTimer       *m_reverseTimer = nullptr; /* 逆地理结果自动收起 */
    QString       m_indexHint;             /* sidecar 索引能力提示 */
    QListWidget  *m_steps  = nullptr;
    QTimer       *m_timer  = nullptr;
    QMenu        *m_menuMain = nullptr;  /* 右栏「菜单」按钮弹出的主菜单（同时挂在菜单栏） */
    QMenu        *m_altsMenu = nullptr;  /* 「备选方案」子菜单（算路后动态填充） */
    QList<QAction*> m_altActs;            /* 备选方案动作（与 feasible 方案一一对应） */
    int           m_altSig = -1;          /* 备选方案菜单签名（避免每帧重建） */
    QMenu        *m_setMenu  = nullptr;   /* 「设置」子菜单（地图信息显示开关集中地） */
    QWidget      *m_rightOverlay = nullptr; /* 右上角浮层容器（挂在画布上） */
    /* ---- 无边框窗口（系统标题栏由 Qt::FramelessWindowHint 去掉）----
     * ★ 2026-11-06 起不画最小化/最大化/关闭按钮：关闭走主菜单「退出」
     *   (Ctrl+Q) 或 WM 的 Alt+F4，最小化/最大化交给 WM 快捷键。
     *   只留一条**透明的顶部拖动带**（画布子控件，高 10px、零可见像素），
     *   保住鼠标拖动窗口 + 双击最大化/还原；不占布局、不是 QToolBar。
     * SKEDADDLE_FRAMELESS=0 可恢复系统标题栏（此时本浮层整体不建）。 */
    bool          m_frameless  = true;
    QWidget      *m_winStrip   = nullptr;  /* 顶部拖动带：容器自身即把手 */
    QPoint        m_winDragOff;            /* 按下时光标相对窗口左上角的偏移 */
    bool          m_winDragging = false;
    /* ★ 最大化自己实现：QWidget::showMaximized() 在 UOS/Deepin WM 上对
     *   FramelessWindowHint 窗口会把窗口置成 HIDDEN 且几何不变（实测），
     *   所以改成记下原 geometry → setGeometry(可用区) → 再还原，跨平台一致。 */
    bool          m_winMaxed    = false;
    QRect         m_winNormalGeom;
    QToolButton  *m_gridBtn = nullptr;    /* 右栏「坐标网」按钮：可勾选纯开关（2026-11-22 起），坐标系选择收进 ☰「设置」 */
    QMenu        *m_gridCtx = nullptr;     /* 坐标网按钮右键菜单（只留网格开关） */
    QAction      *m_gridShowAct = nullptr; /* 右键菜单「显示坐标网」勾选项 */
    QList<QAction*> m_datumActs;           /* ☰「设置」子菜单里的坐标系动作（与悬停提示同步） */
    QAction      *m_contourAct = nullptr;  /* 设置菜单「等高线」勾选项（与 O 键同步） */
    QAction      *m_terrainAct = nullptr;  /* 设置菜单「地形底纹」勾选项 */
    QAction      *m_dayNightAct = nullptr; /* 设置菜单「夜间模式」勾选项（与 D 键、右栏昼/夜按钮同步） */
    QAction      *m_dayNightAutoAct = nullptr; /* 设置菜单「自动（日出日落）」勾选项 */
    /* 设置菜单里的地图信息显示 / 播报开关（原 SDL 设置面板承载的开关，#88 拆 SDL 壳后由 Qt 菜单接管） */
    QAction      *m_voiceAct  = nullptr;   /* 「语音播报」（与 V 键同步） */
    QAction      *m_poiAct    = nullptr;   /* 「POI 显示」 */
    QAction      *m_labelsAct = nullptr;   /* 「地名标注」 */
    QAction      *m_subdivAct = nullptr;   /* 「网格细分刻度」（无快捷键，仅『设置』菜单切换） */
    QList<QAction*> m_gridTypeActs;        /* 「设置 ▸ 网格类型」里的 经纬网/方里格 动作（与悬停提示同步） */
    /* GPX 轨迹/收藏面板（右栏「轨迹」按钮弹出；挂在画布上的浮层） */
    QWidget      *m_trackPanel = nullptr;
    QWidget      *m_trackRows  = nullptr;   /* 滚动区里的行容器（每条轨迹/收藏一行） */
    QToolButton  *m_trackBtn   = nullptr;   /* 右栏「轨迹」按钮（可勾选，亮起=面板开） */
    bool          m_trackPanelOpen = false;  /* 轨迹面板是否"逻辑上打开"（0% 时不真的显示） */
    /* 途经点面板（右栏「途经点」按钮弹出；挂在画布上的浮层） */
    QWidget      *m_viaPanel   = nullptr;
    QWidget      *m_viaRows    = nullptr;   /* 滚动区里的行容器（每个途经点一行） */
    QToolButton  *m_viaBtn     = nullptr;   /* 右栏「途经点」按钮（可勾选，亮起=面板开/拾取模式） */
    bool          m_viaPanelOpen = false;   /* 途经点面板是否"逻辑上打开" */
    /* 常驻文字引用（retranslateUi 重设）：轨迹/途经点面板的标题、按钮、提示 */
    QLabel      *m_trackCap = nullptr;
    QPushButton *m_trackImp = nullptr;
    QPushButton *m_trackExp = nullptr;
    QPushButton *m_trackFav = nullptr;
    QLabel      *m_viaCap   = nullptr;
    QLabel      *m_viaHint  = nullptr;
    QPushButton *m_viaClr   = nullptr;
    QString       m_lastPick;            /* 最近一次选中的地点（按钮提示用） */
    int           m_step_count = -1;     /* 步骤面板增量刷新哨兵 */
    /* DownloadDialog *m_dlDlg 已随下载功能迁出而删除。 */
    bool          m_covPrompted = false; /* 区域外提示是否已弹过（回到有图才复位）*/
    QString       m_covPromptedLeaf;     /* 上次提示时建议下载的叶子（换区域可再提示） */

#ifdef HAVE_QT_POSITIONING
    SkSatelliteSource *m_satSource = nullptr;   /* 真实卫星源（平台定位后端；本机无 Positioning 时为 nullptr） */
#endif

    /* 右栏按钮（retranslateUi 需要重设悬停提示，故留引用） */
    QToolButton  *m_zin = nullptr;
    QToolButton  *m_zout = nullptr;
    QToolButton  *m_loc = nullptr;
    QToolButton  *m_dayBtn = nullptr;
    QToolButton  *m_menuBtn = nullptr;
    QToolButton  *m_satBtn = nullptr;   /* 右栏「卫星」按钮（可勾选，亮起=天顶图开） */
    QToolButton  *m_extBtn = nullptr;   /* 右栏「外部信号」按钮（可勾选，亮起=信号接入开） */
    SkNmeaSource *m_nmea = nullptr;     /* 外部定位信号源（NMEA；无连接时为 nullptr） */
    bool          m_extReal = false;    /* 当前外部信号是否处于"真实数据接管"状态（用于回退去抖） */
    int           m_gpsDetectRetries = 0;  /* 自动探测重探已轮数（探不到时每 60s 重试，达上限停） */
    int           m_lang = 0;            /* 当前语言（I18nLang 枚举值；持久化到 settings 的 lang 键） */
};

#endif
