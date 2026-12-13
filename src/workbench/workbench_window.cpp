/* workbench_window.cpp — 主窗口实现（4 Tab 布局 + CLI 异步运行）。
 *
 * 设计要点（参考 Qt 多线程经验）：
 * 1. 所有 CLI 走 QProcess 异步，不阻塞 UI 线程。
 * 2. runCli() 统一封装"禁用按钮 → 起进程 → 实时日志 → 结束恢复按钮"的闭环。
 * 3. 回调里用 proc 指针本身定位按钮（固化上下文），不读"当前选中项"。
 * 4. 路径约定：项目根 = workbench.exe 所在的 build_rel 的上一级（E:/skedaddle）。
 */
#include "workbench_window.h"
#include "download_dialog.h"

#include <QTabWidget>
#include <QListWidget>
#include <QTextEdit>
#include <QPushButton>
#include <QLabel>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QProcess>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QApplication>
#include <QStandardPaths>
#include <QDebug>
#include <cstdio>

/* ---------------------------------------------------------------------------
 * 工具：从 exe 路径反推项目根。
 *   skedaddle_workbench.exe 在 <repo>/build_rel/ 下
 *   ⇒ repo = exe 目录的上一级
 * ------------------------------------------------------------------------- */
static QString repoRoot()
{
    QString exe = QApplication::applicationDirPath();   /* <repo>/build_rel */
    return QDir(exe).absolutePath() + "/..";
}

/* ---------------------------------------------------------------------------
 * 构造函数：搭 4 Tab 布局
 * ------------------------------------------------------------------------- */
WorkbenchWindow::WorkbenchWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("地图加工"));
    resize(1024, 720);

    m_repo      = repoRoot();
    m_sources   = m_repo + "/sources";
    m_graphRoot = m_repo + "/products/graph";

    m_tabs = new QTabWidget(this);
    setCentralWidget(m_tabs);

    /* ====== Tab ①：下载 PBF（嵌入 DownloadDialog） ====== */
    {
        /* DownloadDialog 需要 sourcesDir / repoRoot；这里不直接嵌入它的 QDialog
         * 本体（QDialog 不能嵌到 Tab），而是给一个"启动下载窗"的按钮 + 说明。 */
        auto *page = new QWidget;
        auto *lay = new QVBoxLayout(page);
        auto *info = new QTextEdit(page);
        info->setReadOnly(true);
        info->setPlainText(tr(
            "地图下载（Geofabrik 区域树 + aria2c 多连接分块下载）\n\n"
            "点下方按钮打开下载窗。下载完成后文件会落到 sources/ 目录，\n"
            "然后到「PBF 转 .nm」Tab 一步转换为 .nm 单文件。"));
        auto *btn = new QPushButton(tr("打开下载地图窗…"), page);
        connect(btn, &QPushButton::clicked, this, [this]() {
            if (!m_dlDlg) {
                m_dlDlg = new DownloadDialog(m_sources, m_repo, this);
            }
            m_dlDlg->show();
            m_dlDlg->raise();
            m_dlDlg->activateWindow();
        });
        lay->addWidget(info, 1);
        lay->addWidget(btn, 0);
        m_tabs->addTab(page, tr("① 下载 PBF"));
    }

    /* ====== Tab ②：PBF 直接转 .nm（一步到位） ====== */
    {
        auto *page = new QWidget;
        auto *lay = new QVBoxLayout(page);

        auto *hint = new QLabel(tr("扫描 sources/ 目录下的 .osm.pbf 文件，多选后一步转换为 .nm 单文件（跳过中间目录格式）。"), page);
        m_pbfList = new QListWidget(page);
        m_pbfList->setSelectionMode(QAbstractItemView::MultiSelection);   /* 多选批量转换 */
        m_convertBtn = new QPushButton(tr("转换选中的 PBF → .nm"), page);
        m_convertLog = new QTextEdit(page);
        m_convertLog->setReadOnly(true);
        m_convertLog->setMaximumHeight(200);

        auto *row = new QHBoxLayout;
        auto *refreshBtn = new QPushButton(tr("刷新列表"), page);
        connect(refreshBtn, &QPushButton::clicked, this, &WorkbenchWindow::refreshPbfList);
        row->addWidget(refreshBtn);
        row->addStretch();

        connect(m_convertBtn, &QPushButton::clicked, this, &WorkbenchWindow::onConvertClicked);

        lay->addWidget(hint);
        lay->addLayout(row);
        lay->addWidget(m_pbfList, 1);
        lay->addWidget(m_convertBtn);
        lay->addWidget(m_convertLog);
        m_tabs->addTab(page, tr("② PBF 转 .nm"));
    }

    /* ====== Tab ③：生成等高线 ====== */
    {
        auto *page = new QWidget;
        auto *lay = new QVBoxLayout(page);

        auto *hint = new QLabel(tr(
            "对已转换的省（products/graph/<省>/）生成等高线：\n"
            "1) download_srtm.py 下载 SRTM .hgt 瓦片\n"
            "2) gen_contours.exe 从 .hgt 生成等高线"), page);
        m_graphList = new QListWidget(page);
        m_contoursBtn = new QPushButton(tr("生成选中省的等高线"), page);
        m_contoursLog = new QTextEdit(page);
        m_contoursLog->setReadOnly(true);
        m_contoursLog->setMaximumHeight(200);

        auto *row = new QHBoxLayout;
        auto *refreshBtn = new QPushButton(tr("刷新列表"), page);
        connect(refreshBtn, &QPushButton::clicked, this, &WorkbenchWindow::refreshGraphList);
        row->addWidget(refreshBtn);
        row->addStretch();

        connect(m_contoursBtn, &QPushButton::clicked, this, &WorkbenchWindow::onContoursClicked);

        lay->addWidget(hint);
        lay->addLayout(row);
        lay->addWidget(m_graphList, 1);
        lay->addWidget(m_contoursBtn);
        lay->addWidget(m_contoursLog);
        m_tabs->addTab(page, tr("③ 生成等高线"));
    }

    /* ====== Tab ④：生成地形栅格 ====== */
    {
        auto *page = new QWidget;
        auto *lay = new QVBoxLayout(page);

        auto *hint = new QLabel(tr(
            "对已转换的省生成地形栅格（hillshade + slope .terr 文件），\n"
            "落到 products/graph/<省>/terrain/，skedaddle 本体启动时自动加载。"), page);
        m_terrainBtn = new QPushButton(tr("生成选中省的地形栅格"), page);
        m_terrainLog = new QTextEdit(page);
        m_terrainLog->setReadOnly(true);
        m_terrainLog->setMaximumHeight(200);

        connect(m_terrainBtn, &QPushButton::clicked, this, &WorkbenchWindow::onTerrainClicked);

        lay->addWidget(hint);
        lay->addStretch();
        lay->addWidget(m_terrainBtn);
        lay->addWidget(m_terrainLog);
        m_tabs->addTab(page, tr("④ 生成地形栅格"));
    }

    /* 启动时扫一遍列表 */
    refreshPbfList();
    refreshGraphList();
}

WorkbenchWindow::~WorkbenchWindow()
{
    /* 进程析构时若还在跑，强杀 */
    for (QProcess *p : {m_convertProc, m_contoursProc, m_terrainProc}) {
        if (p && p->state() != QProcess::NotRunning) {
            p->kill();
            p->waitForFinished(2000);
        }
    }
}

/* ---------------------------------------------------------------------------
 * refreshPbfList：扫 sources 目录下的 .osm.pbf
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::refreshPbfList()
{
    m_pbfList->clear();
    QDir dir(m_sources);
    if (!dir.exists()) {
        m_convertLog->append(tr("⚠ sources/ 目录不存在：%1").arg(m_sources));
        return;
    }
    const auto files = dir.entryList(QStringList() << "*.osm.pbf", QDir::Files);
    for (const QString &f : files) {
        m_pbfList->addItem(f);
    }
    m_convertLog->append(tr("已扫描 sources/，发现 %1 个 .osm.pbf 文件").arg(files.size()));
}

/* ---------------------------------------------------------------------------
 * refreshGraphList：扫 products/graph 下的省目录
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::refreshGraphList()
{
    m_graphList->clear();
    QDir dir(m_graphRoot);
    if (!dir.exists()) {
        m_contoursLog->append(tr("⚠ products/graph/ 目录不存在：%1").arg(m_graphRoot));
        return;
    }
    const auto subdirs = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &d : subdirs) {
        m_graphList->addItem(d);
    }
    m_contoursLog->append(tr("已扫描 products/graph/，发现 %1 个省目录").arg(subdirs.size()));
}

/* ---------------------------------------------------------------------------
 * runCli：统一的 CLI 异步运行器
 *   onDone 非空时：进程退出码 0 → onDone(true)，否则 onDone(false)。
 *   流水线串联（如 Tab ③ 下载 SRTM 后自动跑 gen_contours）靠这个回调。
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::runCli(QProcess **proc, QPushButton *btn, QTextEdit *log,
                             const QString &program, const QStringList &args,
                             const QString &workdir,
                             std::function<void(bool success)> onDone)
{
    if (*proc && (*proc)->state() != QProcess::NotRunning) {
        log->append(tr("⚠ 已有进程在跑，请先等它结束"));
        return;
    }
    if (*proc) { delete *proc; *proc = nullptr; }

    btn->setEnabled(false);
    log->append(tr("$ %1 %2\n  (工作目录: %3)")
                .arg(program).arg(args.join(' ')).arg(workdir));

    auto *p = new QProcess(this);
    *proc = p;
    p->setWorkingDirectory(workdir);

    connect(p, &QProcess::readyReadStandardOutput, this, [p, log]() {
        log->append(QString::fromLocal8Bit(p->readAllStandardOutput()));
    });
    connect(p, &QProcess::readyReadStandardError, this, [p, log]() {
        log->append(QString::fromLocal8Bit(p->readAllStandardError()));
    });
    connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, p, proc, btn, log, onDone](int code, QProcess::ExitStatus st) {
        btn->setEnabled(true);
        const bool ok = (st != QProcess::CrashExit && code == 0);
        if (st == QProcess::CrashExit)
            log->append(tr("✗ 进程崩溃"));
        else if (code != 0)
            log->append(tr("✗ 退出码 %1").arg(code));
        else
            log->append(tr("✓ 完成"));
        log->append(QString());   /* 空行分隔 */
        *proc = nullptr;          /* 复位调用方持有的指针 */
        p->deleteLater();
        if (onDone) onDone(ok);
    });

    p->start(program, args);
}

/* ---------------------------------------------------------------------------
 * Tab ②：PBF 直接转 .nm（一步到位，多选批量）
 *   逐个处理选中的 PBF：
 *     Step 1: graph_extract.exe --out=<临时目录> <pbf>
 *     Step 2: nm_pack.exe --in=<临时目录> --out=products/maps/<省>.nm
 *     Step 3: 清理临时目录
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::onConvertClicked()
{
    auto items = m_pbfList->selectedItems();
    if (items.isEmpty()) {
        QMessageBox::warning(this, tr("未选中"), tr("请先在列表里选中一个或多个 .osm.pbf 文件"));
        return;
    }

    QStringList pbfNames;
    for (auto *item : items) pbfNames << item->text();

    m_convertLog->append(tr("选中 %1 个 PBF 文件，开始批量转换…").arg(pbfNames.size()));
    m_convertLog->append(QString());

    convertNextPbf(pbfNames, 0);
}

void WorkbenchWindow::convertNextPbf(const QStringList &pbfNames, int idx)
{
    if (idx >= pbfNames.size()) {
        m_convertLog->append(QString());
        m_convertLog->append(tr("✓ 全部 %1 个 PBF 转换完成").arg(pbfNames.size()));
        m_convertLog->append(QString());
        return;
    }

    const QString pbfName = pbfNames[idx];
    const QString pbfPath = m_sources + "/" + pbfName;

    QString province = pbfName;
    province.replace("-latest.osm.pbf", "").replace(".osm.pbf", "");
    const QString tmpDir = m_graphRoot + "/" + province + ".tmp";
    const QString nmOutDir = m_repo + "/products/maps";
    const QString nmPath = nmOutDir + "/" + province + "-latest.nm";

    QDir().mkpath(nmOutDir);

    m_convertLog->append(tr("[%1/%2] 处理：%3").arg(idx + 1).arg(pbfNames.size()).arg(pbfName));

    const QString extractProg = m_repo + "/build_rel/skedaddle_graph_extract.exe";
    QStringList extractArgs;
    extractArgs << "--out=" + tmpDir << pbfPath;

    runCli(&m_convertProc, m_convertBtn, m_convertLog, extractProg, extractArgs, m_repo,
           [this, pbfNames, idx, tmpDir, nmOutDir, nmPath, province](bool ok) {
        if (!ok) {
            m_convertLog->append(tr("✗ 提取失败，跳过 %1").arg(province));
            m_convertLog->append(QString());
            convertNextPbf(pbfNames, idx + 1);
            return;
        }

        const QString packProg = m_repo + "/build_rel/skedaddle_nm_pack.exe";
        QStringList packArgs;
        packArgs << "--in=" + tmpDir;
        packArgs << "--out=" + nmPath;
        packArgs << "--verify";

        const QString placesDb = m_repo + "/products/places_auto.db";
        if (QFile::exists(placesDb))
            packArgs << "--places=" + placesDb;

        runCli(&m_convertProc, m_convertBtn, m_convertLog, packProg, packArgs, m_repo,
               [this, pbfNames, idx, tmpDir, nmPath, province](bool packOk) {
            QDir(tmpDir).removeRecursively();

            if (!packOk) {
                m_convertLog->append(tr("✗ 打包失败，跳过 %1").arg(province));
            } else {
                m_convertLog->append(tr("✓ 完成：%1 → %2").arg(province).arg(nmPath));
            }
            m_convertLog->append(QString());
            convertNextPbf(pbfNames, idx + 1);
        });
    });
}

/* ---------------------------------------------------------------------------
 * readBboxFromManifest：从省目录的 manifest.txt 读 bbox_e7。
 *   manifest 行格式："bbox_e7   lat_min lon_min lat_max lon_max"（e7 整数）
 *   返回十进制字符串 "lat0,lon0,lat1,lon1"（6 位小数，避免精度损失）。
 *   读不到返回空字符串。
 * ------------------------------------------------------------------------- */
QString WorkbenchWindow::readBboxFromManifest(const QString &provDir)
{
    QFile mf(provDir + "/manifest.txt");
    if (!mf.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    const auto lines = QString::fromUtf8(mf.readAll()).split('\n');
    mf.close();

    for (const QString &ln : lines) {
        if (!ln.startsWith("bbox_e7")) continue;
        /* Qt6 是 Qt::SkipEmptyParts，Qt5 只有 QString::SkipEmptyParts（本机 Qt5 实测） */
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        const auto parts = ln.simplified().split(' ', Qt::SkipEmptyParts);
#else
        const auto parts = ln.simplified().split(' ', QString::SkipEmptyParts);
#endif
        /* 期望：["bbox_e7", "lat_min_e7", "lon_min_e7", "lat_max_e7", "lon_max_e7"] */
        if (parts.size() < 5) return QString();
        bool ok1, ok2, ok3, ok4;
        const int lat_min = parts[1].toInt(&ok1);
        const int lon_min = parts[2].toInt(&ok2);
        const int lat_max = parts[3].toInt(&ok3);
        const int lon_max = parts[4].toInt(&ok4);
        if (!(ok1 && ok2 && ok3 && ok4)) return QString();
        /* e7 → 十进制（6 位小数足够 SRTM 瓦片选择） */
        return QString::asprintf("%.6f,%.6f,%.6f,%.6f",
            lat_min / 1e7, lon_min / 1e7, lat_max / 1e7, lon_max / 1e7);
    }
    return QString();
}

/* ---------------------------------------------------------------------------
 * runContoursPipeline：三步流水线（SRTM→等高线→地形栅格）。
 *   bboxStr 形如 "22.0,113.0,26.0,118.0"，由调用方准备好。
 *   上下文（provDir/bbox/hgtDir/terrDir）固化在 lambda 捕获链里。
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::runContoursPipeline(const QString &province, const QString &bbox)
{
    const QString provDir  = m_graphRoot + "/" + province;
    const QString hgtDir   = provDir + "/srtm";
    const QString terrDir  = provDir + "/terrain";
    QDir().mkpath(hgtDir);
    QDir().mkpath(terrDir);

    m_contoursLog->append(tr("=== 流水线：%1（bbox=%2）===").arg(province, bbox));

    /* 第三步：gen_terrain */
    auto step3 = [this, provDir, hgtDir, terrDir]() {
        m_contoursLog->append(tr("=== 第三步：生成地形栅格 ==="));
        const QString prog = m_repo + "/build_rel/skedaddle_gen_terrain.exe";
        QStringList args;
        args << "--out-dir=" + terrDir << "--hgt-dir=" + hgtDir;
        runCli(&m_contoursProc, m_contoursBtn, m_contoursLog, prog, args, m_repo,
               [this](bool ok3) {
            if (ok3)
                m_contoursLog->append(tr("✓ 全流水线完成（下载→等高线→地形栅格）"));
            else
                m_contoursLog->append(tr("✗ 地形栅格生成失败"));
        });
    };

    /* 第二步：gen_contours */
    auto step2 = [this, provDir, hgtDir, bbox, step3]() {
        m_contoursLog->append(tr("=== 第二步：生成等高线 ==="));
        const QString prog = m_repo + "/build_rel/skedaddle_gen_contours.exe";
        QStringList args;
        args << "--out-dir=" + provDir
             << "--hgt-dir=" + hgtDir
             << "--bbox=" + bbox;
        runCli(&m_contoursProc, m_contoursBtn, m_contoursLog, prog, args, m_repo,
               [this, step3](bool ok2) {
            if (ok2) {
                m_contoursLog->append(tr("✓ 等高线生成完成，自动进入下一步"));
                step3();
            } else {
                m_contoursLog->append(tr("✗ 等高线生成失败，流水线中止"));
            }
        });
    };

    /* 第一步：下载 SRTM */
    const QString py = "python";
    QStringList args1;
    args1 << m_repo + "/tools/download_srtm.py"
          << "--bbox=" + bbox << "--out=" + hgtDir;

    runCli(&m_contoursProc, m_contoursBtn, m_contoursLog, py, args1, m_repo,
           [this, step2](bool success) {
        if (success) {
            m_contoursLog->append(tr("✓ SRTM 下载完成，自动进入下一步"));
            step2();
        } else {
            m_contoursLog->append(tr("✗ SRTM 下载失败，流水线中止"));
        }
    });
}

/* ---------------------------------------------------------------------------
 * Tab ③：生成等高线（入口）
 *   优先从 manifest.txt 自动读 bbox；读不到才弹 QInputDialog 让用户手填。
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::onContoursClicked()
{
    auto *item = m_graphList->currentItem();
    if (!item) {
        QMessageBox::warning(this, tr("未选中"), tr("请先在列表里选中一个省目录"));
        return;
    }
    const QString province = item->text();
    const QString provDir  = m_graphRoot + "/" + province;

    /* 优先自动读 manifest */
    QString bbox = readBboxFromManifest(provDir);
    if (bbox.isEmpty()) {
        /* 读不到 → 弹框让用户手填 */
        bool ok = false;
        bbox = QInputDialog::getText(this, tr("省 bbox"),
            tr("manifest 里没找到 %1 的 bbox，请手动输入（lat0,lon0,lat1,lon1）：").arg(province),
            QLineEdit::Normal, "22.0,113.0,26.0,118.0", &ok);
        if (!ok || bbox.isEmpty()) return;
    } else {
        m_contoursLog->append(tr("已从 manifest 自动读取 bbox：%1").arg(bbox));
    }

    runContoursPipeline(province, bbox);
}

/* ---------------------------------------------------------------------------
 * Tab ④：生成地形栅格
 *   调 build_rel/skedaddle_gen_terrain.exe --out-dir=<省>/terrain --hgt-dir=<省>/srtm
 * ------------------------------------------------------------------------- */
void WorkbenchWindow::onTerrainClicked()
{
    auto *item = m_graphList->currentItem();
    if (!item) {
        QMessageBox::warning(this, tr("未选中"), tr("请先在列表里选中一个省目录"));
        return;
    }
    const QString province = item->text();
    const QString provDir   = m_graphRoot + "/" + province;
    const QString hgtDir    = provDir + "/srtm";
    const QString terrDir   = provDir + "/terrain";
    QDir().mkpath(terrDir);

    const QString prog = m_repo + "/build_rel/skedaddle_gen_terrain.exe";
    QStringList args;
    args << "--out-dir=" + terrDir
         << "--hgt-dir=" + hgtDir;

    runCli(&m_terrainProc, m_terrainBtn, m_terrainLog, prog, args, m_repo);
}

/* ---------------------------------------------------------------------------
 * Tab ③：生成等高线
 * ------------------------------------------------------------------------- */
