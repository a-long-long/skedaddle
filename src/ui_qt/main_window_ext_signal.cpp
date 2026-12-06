/* main_window_ext_signal.cpp — 外部信号（NMEA）接入实现（从 main_window.cpp 拆出，2026-12-06）
 *
 * 包含 MainWindow 的外部信号相关方法：
 *   toggleExtSignal / connectExt / applyExtSignal / showExtSignalDialog
 *
 * ★ 仍在 MainWindow 类里，只是实现代码拆到独立文件。
 */
#include "main_window.h"
#include "map_canvas.h"
#include "nmea_source.h"
#include "gps_auto_detector.h"
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "settings/settings.h"
#include "ui/window.h"

#include <QToolButton>
#include <QSignalBlocker>
#include <QDateTime>
#include <QTimer>
#include <QDialog>
#include <QVBoxLayout>
#include <QFormLayout>
#include <QComboBox>
#include <QLineEdit>
#include <QLabel>
#include <QDialogButtonBox>
#ifdef HAVE_QT_SERIALPORT
#include <QSerialPortInfo>
#endif

/* ---------------- 外部信号（NMEA）接入 ---------------- */

void MainWindow::toggleExtSignal()
{
    bool on = !m_a->ext_on;
    m_a->ext_on = on ? 1 : 0;
    settings_set_int(m_a->cfg, "extsig_on", on ? 1 : 0);
    app_persist_settings(m_a);          /* 落盘 */

    if (on) {
        int proto = settings_get_int(m_a->cfg, "extsig_proto", 0);  /* 0 TCP 1 UDP 2 串口 3 蓝牙SPP */
        QString host = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_host", ""));
        int     port = settings_get_int(m_a->cfg, "extsig_port", 0);
        QString dev  = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_dev", ""));
        /* 串口/蓝牙 SPP 都需要 device；TCP/UDP 需要 host+port */
        bool needDev = (proto == 2 || proto == 3);
        bool haveCfg = needDev ? !dev.isEmpty() : (!host.isEmpty() && port > 0);
        if (haveCfg) connectExt();
        else         showExtSignalDialog();   /* 没配过 → 弹框引导 */
    } else {
        if (m_nmea) m_nmea->disconnect();
        m_a->ext_valid = 0;
        m_extReal = false;
        if (m_canvas && m_canvas->satModel())
            m_canvas->satModel()->setSimulation(true);   /* 回退模拟星座 */
    }
    m_a->need_redraw = 1;
    /* ★★ setChecked 会发 toggled → 又调回本函数 ⇒ 无限递归；用 QSignalBlocker 堵。 */
    if (m_extBtn) {
        QSignalBlocker blk(m_extBtn);
        m_extBtn->setChecked(on);
    }
}

/* 按设置里保存的协议/地址/端口/串口建立外部信号连接。
 * 真实数据由 tick() 里的 applyExtSignal() 每帧灌进 App 与天顶图模型。
 * ★ proto==3（蓝牙 SPP）映射到 PROTO_BT_SPP：内部走 SERIAL，但默认波特率 9600。 */
void MainWindow::connectExt()
{
    if (!m_nmea) m_nmea = new SkNmeaSource(this);

    int proto = settings_get_int(m_a->cfg, "extsig_proto", 0);
    QString host = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_host", ""));
    int     port = settings_get_int(m_a->cfg, "extsig_port", 0);
    QString dev  = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_dev", ""));
    int     baud = settings_get_int(m_a->cfg, "extsig_baud", 4800);

    SkNmeaSource::Proto p = (proto == 1) ? SkNmeaSource::PROTO_UDP
                       : (proto == 2) ? SkNmeaSource::PROTO_SERIAL
                       : (proto == 3) ? SkNmeaSource::PROTO_BT_SPP
                                      : SkNmeaSource::PROTO_TCP;
    m_nmea->connectTo(p, host, port, dev, baud);
    if (!m_nmea->active() && !m_nmea->errorString().isEmpty())
        qWarning("外部信号连接失败：%s", m_nmea->errorString().toUtf8().constData());
}

/* 每帧把外部定位/卫星接入 App 与天顶图模型；信号丢失（stale）则回退模拟。
 * 由 MainWindow::tick() 在 m_canvas->tick() 之后调用。 */
void MainWindow::applyExtSignal()
{
    if (!m_a->ext_on || !m_nmea) {
        if (m_a->ext_valid) {       /* 关了但 App 还记着有效 → 复位 */
            m_a->ext_valid = 0;
            m_extReal = false;
            if (m_canvas && m_canvas->satModel())
                m_canvas->satModel()->setSimulation(true);
            m_a->need_redraw = 1;
        }
        return;
    }

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_nmea->consume();               /* 清 dirty 标记（有新数据则已更新 m_fix/m_sats） */

    if (m_nmea->stale(now, 4000)) {  /* 4s 无定位刷新 → 判为信号丢失 */
        if (m_a->ext_valid) {
            m_a->ext_valid = 0;
            m_extReal = false;
            if (m_canvas && m_canvas->satModel())
                m_canvas->satModel()->setSimulation(true);   /* 回退模拟星座 */
            m_a->need_redraw = 1;
        }
        return;
    }

    const SkNmeaFix &f = m_nmea->fix();
    if (f.valid) {
        m_a->ext_lat     = f.lat;
        m_a->ext_lon     = f.lon;
        m_a->ext_alt     = f.alt_m;
        m_a->ext_speed   = f.speed_ms;
        m_a->ext_course  = f.course_deg;
        m_a->ext_fix_mode = f.mode ? f.mode : (f.quality > 0 ? 2 : 0);
        m_a->ext_nsats_used = f.nsats_used;
        m_a->ext_valid   = 1;
        /* 方向性预取：低速时 NMEA 的 course 不可靠（静止时可能给 0 或乱跳），
         * 只有确实在动才更新；停车后 TTL 过期自动退回对称视口。 */
        if (f.speed_ms > 1.0) app_set_move_dir(m_a, f.course_deg, 2);
        /* 接管天顶图：喂真实卫星，关模拟。 */
        if (m_canvas && m_canvas->satModel()) {
            m_canvas->satModel()->setRealSatellites(m_nmea->sats());
            m_canvas->satModel()->setSimulation(false);
            m_extReal = true;
        }
        m_a->need_redraw = 1;
    }
}

/* 外部信号连接配置对话框：协议（TCP/UDP/串口/蓝牙SPP）+ 地址/端口/设备/波特。
 * 确认后持久化到 extsig_* 设置并立即连接；取消则不动。
 *
 * ★ 蓝牙 SPP 不走 QtBluetooth 直连（Windows 上 SDP/RFCOMM 不稳）：
 *   用户先在 Windows「蓝牙设置」里配对 GPS 模块 → 系统自动建一个虚拟 COM 口
 *   （设备管理器里能看到）→ 这里枚举所有带"蓝牙/Bluetooth"标识的 COM 口供选择。
 *   选中后内部走 SERIAL 路径（SkNmeaSource::PROTO_BT_SPP = SERIAL + 默认 9600）。 */
void MainWindow::showExtSignalDialog()
{
    QDialog dlg(this);
    dlg.setWindowTitle(trc("外部信号接入设置"));
    dlg.setMinimumWidth(420);
    auto *vl = new QVBoxLayout(&dlg);

    int proto = settings_get_int(m_a->cfg, "extsig_proto", 0);  /* 0 TCP 1 UDP 2 串口 3 蓝牙SPP */
    QString host = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_host", ""));
    int     port = settings_get_int(m_a->cfg, "extsig_port", 0);
    QString dev  = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_dev", ""));
    int     baud = settings_get_int(m_a->cfg, "extsig_baud", 4800);

    auto *form = new QFormLayout();
    auto *protoCb = new QComboBox();
    protoCb->addItems(QStringList() << trc("TCP") << trc("UDP") << trc("串口")
                                     << trc("蓝牙 SPP"));
    protoCb->setCurrentIndex(proto);
    auto *hostLe = new QLineEdit(host);     hostLe->setPlaceholderText(trc("主机地址（TCP/UDP）"));
    auto *portLe = new QLineEdit(port ? QString::number(port) : QString());
    portLe->setPlaceholderText(trc("端口（TCP/UDP）"));
    /* 串口/蓝牙 SPP：用下拉枚举（比手填 COM 号友好）。
     * ★ 枚举 QSerialPortInfo::availablePorts()，按硬件标识过滤：
     *   - 蓝牙 SPP：含 "Bluetooth" / "蓝牙" 的（系统给配对设备建的虚拟 COM 口）
     *   - 普通串口：其余（USB/TTL/主板串口）
     * 下拉项格式："COM3 — 蓝牙 GPS-BT-01"，存的值是设备名 "COM3"。 */
    auto *devCb = new QComboBox();
    devCb->setEditable(true);   /* 允许手填（设备名不在枚举里时兜底） */
    auto *baudLe = new QLineEdit(QString::number(baud));
    baudLe->setPlaceholderText(trc("波特率（串口默认 4800，蓝牙 SPP 默认 9600）"));
    form->addRow(trc("协议"), protoCb);
    form->addRow(trc("主机"), hostLe);
    form->addRow(trc("端口"), portLe);
    form->addRow(trc("设备"), devCb);
    form->addRow(trc("波特率"), baudLe);
    vl->addLayout(form);

    /* 协议切换时刷新设备下拉：
     * - TCP/UDP：禁用设备/波特率行
     * - 串口：列出所有 COM 口
     * - 蓝牙 SPP：只列带蓝牙标识的 COM 口（没匹配项时提示去系统配对） */
    auto refreshDevList = [&](int p) {
        devCb->clear();
        bool isBt = (p == 3);
        bool isSerial = (p == 2 || p == 3);
#ifdef HAVE_QT_SERIALPORT
        const auto infos = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &inf : infos) {
            const QString desc = inf.description();
            const QString manu = inf.manufacturer();
            const QString hwid = inf.systemLocation();
            const bool bt = desc.contains(QStringLiteral("Bluetooth"), Qt::CaseInsensitive)
                         || desc.contains(QStringLiteral("蓝牙"))
                         || manu.contains(QStringLiteral("Bluetooth"), Qt::CaseInsensitive);
            if (isBt && !bt) continue;       /* 蓝牙模式：只留蓝牙设备 */
            if (!isBt && bt) continue;       /* 普通串口：排除蓝牙虚拟口（避免混淆） */
            QString label = inf.portName();
            if (!desc.isEmpty()) label += QStringLiteral(" — ") + desc;
            devCb->addItem(label, inf.portName());
        }
        if (isBt && devCb->count() == 0) {
            devCb->addItem(trc("（未发现已配对的蓝牙 GPS，请先在系统蓝牙设置里配对）"));
            devCb->setEnabled(false);
        } else {
            devCb->setEnabled(true);
        }
#else
        if (isBt) devCb->addItem(trc("（本构建未启用 Qt SerialPort，不支持串口/蓝牙）"));
        else      devCb->addItem(dev);
        devCb->setEnabled(isSerial && devCb->count() > 0);
#endif
        /* 选中之前保存的设备（按 portName 匹配） */
        if (!dev.isEmpty()) {
            int idx = devCb->findData(dev);
            if (idx >= 0) devCb->setCurrentIndex(idx);
            else          devCb->setEditText(dev);
        }
        hostLe->setEnabled(!isSerial);
        portLe->setEnabled(!isSerial);
        baudLe->setEnabled(isSerial);
    };
    refreshDevList(proto);
    connect(protoCb, QOverload<int>::of(&QComboBox::currentIndexChanged),
            &dlg, refreshDevList);

    auto *hint = new QLabel(trc("从外部 GNSS / 蓝牙 GPS 接收机接 NMEA-0183 流：\n"
                               "· TCP/UDP：填接收机或转发软件（如 gpsd、OsmAnd 的 NMEA 输出）监听的地址与端口；\n"
                               "· 串口：填本机直连的 USB/TTL GPS 模块；\n"
                               "· 蓝牙 SPP：先在系统蓝牙设置里配对 GPS 模块，再从下拉选对应的虚拟 COM 口。"));
    hint->setWordWrap(true);
    vl->addWidget(hint);

    auto *bbox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    vl->addWidget(bbox);
    connect(bbox, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bbox, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    if (dlg.exec() != QDialog::Accepted) return;

    proto = protoCb->currentIndex();
    host  = hostLe->text().trimmed();
    port  = portLe->text().toInt();
    /* 设备：优先取下拉的 data（portName），没有则取用户手填的文本 */
    dev   = devCb->currentData().toString();
    if (dev.isEmpty()) dev = devCb->currentText().trimmed();
    baud  = baudLe->text().toInt();
    settings_set_int(m_a->cfg, "extsig_proto", proto);
    settings_set_str(m_a->cfg, "extsig_host", host.toUtf8().constData());
    settings_set_int(m_a->cfg, "extsig_port", port);
    settings_set_str(m_a->cfg, "extsig_dev", dev.toUtf8().constData());
    settings_set_int(m_a->cfg, "extsig_baud", baud);
    app_persist_settings(m_a);
    connectExt();
}

/* 启动时自动探测 GPS 源：见 gps_auto_detector.h 的设计说明。
 *
 * 触发条件（调用方已保证）：extsig_on==0（用户从未手动开过外部信号）。
 * 流程：
 *   1. 异步串行扫所有串口/蓝牙 SPP，每个口开 1.2s 看有没有有效 NMEA 定位；
 *   2. 探到（onFound）→ 落盘配置（proto=串口/蓝牙SPP、dev=该口）→ 置 extsig_on=1
 *      → 正式 connectExt() 接管（探测口本身已关掉，由正式连接重开）；
 *   3. 探不到（onFinished(false)）→ 60s 后重探，最多重试 GPS_DETECT_MAX_RETRIES 轮，
 *      之后彻底静默退出（不弹窗、不报错）。
 *
 * 为什么要重探兜底：用户可能启动程序后才打开蓝牙 GPS / 插上 USB 模块。
 * 一次性探测会错过这种"后接入"场景——所以探不到就周期性再扫，直到探到或达上限。
 * 上限是防止无限后台探测打扰（用户若根本没有 GPS，不该每 60s 扫一辈子）。
 *
 * 探测器用 this 做 parent，结束时 deleteLater 自清理，MainWindow 不持有指针。 */
#define GPS_DETECT_RETRY_MS       60000   /* 探不到后多久重探 */
#define GPS_DETECT_MAX_RETRIES    3       /* 总共最多 3 轮（含首轮 = 4 次探测） */

void MainWindow::startGpsAutoDetect()
{
#ifdef HAVE_QT_SERIALPORT
    auto *det = new GpsAutoDetector(this);
    det->onFound = [this](const QString &device, bool isBt) {
        /* 落盘探测结果并正式接管；探到即停止一切后续重探（m_gpsDetectRetries 清零） */
        m_gpsDetectRetries = 0;
        settings_set_int(m_a->cfg, "extsig_proto", isBt ? 3 : 2);   /* 2 串口 / 3 蓝牙SPP */
        settings_set_str(m_a->cfg, "extsig_dev", device.toUtf8().constData());
        settings_set_int(m_a->cfg, "extsig_baud", isBt ? 9600 : 4800);
        settings_set_int(m_a->cfg, "extsig_on", 1);
        m_a->ext_on = 1;
        if (m_extBtn) {
            QSignalBlocker blk(m_extBtn);
            m_extBtn->setChecked(true);
            /* UI 反馈：自动探测到并接管了一个用户没配置过的源。
             * 项目无状态栏，最小侵入做法是把「外部信号」按钮的 tooltip 改成
             * 说明当前是哪个口、怎么来的，鼠标悬停即见；按钮点亮本身已是视觉信号。 */
            m_extBtn->setToolTip(
                QString::fromUtf8("外部信号（已自动接入：%1%2）\n"
                                   "程序启动时探测到该 %3 的 NMEA 数据并自动接管。\n"
                                   "如需更换源，右键菜单或点此按钮断开后重新配置。")
                    .arg(device,
                         isBt ? QString::fromUtf8("（蓝牙GPS）") : QString(),
                         isBt ? QString::fromUtf8("蓝牙串口") : QString::fromUtf8("串口")));
        }
        app_persist_settings(m_a);
        connectExt();
    };
    /* 按值捕获 det 指针（C++11 兼容，避免 init-capture）；this 用于排重探定时器 */
    det->onFinished = [this, det](bool ok) {
        det->deleteLater();          /* 无论探没探到，本轮探测器自清理 */
        if (ok) return;              /* 探到了（onFound 已处理接管），不用排重探 */
        /* 探不到：未达上限则 60s 后重探一轮；达上限就彻底静默退出 */
        if (m_gpsDetectRetries < GPS_DETECT_MAX_RETRIES) {
            m_gpsDetectRetries++;
            QTimer::singleShot(GPS_DETECT_RETRY_MS, this, [this]() {
                /* 重探前若用户已手动开了外部信号（extsig_on），不再抢着自动接 */
                if (!m_a->ext_on) startGpsAutoDetect();
            });
        }
    };
    det->start();
#else
    /* 本构建没启用 Qt SerialPort：没有本地串口可探，直接静默退出 */
#endif
}
