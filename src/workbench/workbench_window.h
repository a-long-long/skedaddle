/* workbench_window.h — skedaddle_workbench 的主窗口（5 Tab 布局）。
 *
 * 5 个 Tab：
 *   ① 下载 PBF     —— 嵌入迁移来的 DownloadDialog
 *   ② PBF 转 NMBin —— 列 sources 目录下的 .osm.pbf，按钮调 graph_extract.exe
 *   ③ 生成等高线   —— 列 products/graph 下的省目录，按钮调 download_srtm.py + gen_contours.exe
 *   ④ 生成地形栅格 —— 同上，按钮调 gen_terrain.exe
 *   ⑤ 打包成 .nm   —— 列 products/graph 下的省目录，按钮调 nm_pack.exe
 *
 * 所有 CLI 调用走 QProcess 异步（不阻塞 UI 线程）；按钮点击后禁用、
 * 进程结束后恢复（状态闭环，参考 Qt 多线程经验教训）。
 */
#ifndef SK_WORKBENCH_WINDOW_H
#define SK_WORKBENCH_WINDOW_H

#include <QMainWindow>
#include <functional>

class QTabWidget;
class QListWidget;
class QTextEdit;
class QPushButton;
class QProcess;
class DownloadDialog;

class WorkbenchWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit WorkbenchWindow(QWidget *parent = nullptr);
    ~WorkbenchWindow() override;

private slots:
    /* ---- Tab ②：PBF 转 NMBin ---- */
    void onConvertClicked();
    /* ---- Tab ③：生成等高线 ---- */
    void onContoursClicked();
    /* ---- Tab ④：生成地形栅格 ---- */
    void onTerrainClicked();
    /* ---- Tab ⑤：打包成 .nm ---- */
    void onPackClicked();

private:
    /* 统一的 CLI 异步运行器：禁用按钮、起进程、实时日志、结束恢复按钮。
     * onDone 可选：进程退出码为 0 时调 onDone(true)，否则 onDone(false)。
     * 用于多步流水线自动串联（如：下载 SRTM 成功后自动跑 gen_contours）。 */
    void runCli(QProcess **proc, QPushButton *btn, QTextEdit *log,
                const QString &program, const QStringList &args,
                const QString &workdir,
                std::function<void(bool success)> onDone = nullptr);

    /* 扫描 sources 目录下的 .osm.pbf 文件，填到 listWidget。 */
    void refreshPbfList();
    /* 扫描 products/graph 下的省目录，填到 listWidget。 */
    void refreshGraphList();

    /* 从省目录的 manifest.txt 读 bbox_e7，转成 "lat0,lon0,lat1,lon1" 十进制字符串。
     * 读不到（文件不存在 / 字段缺失）返回空字符串。 */
    QString readBboxFromManifest(const QString &provDir);

    /* 启动 Tab ③ 的三步流水线（SRTM→等高线→地形栅格）。
     * bboxStr 形如 "22.0,113.0,26.0,118.0"；由调用方负责准备好。 */
    void runContoursPipeline(const QString &province, const QString &bboxStr);

    /* ---- UI 组件 ---- */
    QTabWidget   *m_tabs      = nullptr;
    DownloadDialog *m_dlDlg   = nullptr;   /* Tab ①：下载对话框（懒创建） */

    /* Tab ② */
    QListWidget  *m_pbfList  = nullptr;
    QPushButton   *m_convertBtn = nullptr;
    QTextEdit     *m_convertLog = nullptr;
    QProcess      *m_convertProc = nullptr;

    /* Tab ③ */
    QListWidget   *m_graphList  = nullptr;
    QPushButton   *m_contoursBtn = nullptr;
    QTextEdit     *m_contoursLog = nullptr;
    QProcess      *m_contoursProc = nullptr;

    /* Tab ④ */
    QPushButton   *m_terrainBtn  = nullptr;
    QTextEdit     *m_terrainLog  = nullptr;
    QProcess      *m_terrainProc = nullptr;

    /* Tab ⑤ */
    QListWidget   *m_packList    = nullptr;
    QPushButton   *m_packBtn     = nullptr;
    QTextEdit     *m_packLog     = nullptr;
    QProcess      *m_packProc    = nullptr;

    /* ---- 路径约定 ---- */
    QString m_repo;      /* 项目根（含 sources/ products/ tools/ scripts/） */
    QString m_sources;   /* repo/sources */
    QString m_graphRoot; /* repo/products/graph */
};

#endif
