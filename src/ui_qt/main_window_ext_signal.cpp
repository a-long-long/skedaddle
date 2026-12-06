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
#include "qt_trc.h"
#include "i18n/i18n.h"
#include "settings/settings.h"
#include "ui/window.h"

#include <QToolButton>
#include <QSignalBlocker>
#include <QDateTime>
#include <QDialog>
#include <QVBoxLayout>
#include <QFormLayout>
#include <QComboBox>
#include <QLineEdit>
#include <QLabel>
#include <QDialogButtonBox>

/* ---------------- 外部信号（NMEA）接入 ---------------- */

void MainWindow::toggleExtSignal()
{
    bool on = !m_a->ext_on;
    m_a->ext_on = on ? 1 : 0;
    settings_set_int(m_a->cfg, "extsig_on", on ? 1 : 0);
    app_persist_settings(m_a);          /* 落盘 */

    if (on) {
        int proto = settings_get_int(m_a->cfg, "extsig_proto", 0);  /* 0 TCP 1 UDP 2 串口 */
        QString host = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_host", ""));
        int     port = settings_get_int(m_a->cfg, "extsig_port", 0);
        QString dev  = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_dev", ""));
        bool haveCfg = (proto == 2) ? !dev.isEmpty() : (!host.isEmpty() && port > 0);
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
 * 真实数据由 tick() 里的 applyExtSignal() 每帧灌进 App 与天顶图模型。 */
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

/* 外部信号连接配置对话框：协议（TCP/UDP/串口）+ 地址/端口/设备/波特。
 * 确认后持久化到 extsig_* 设置并立即连接；取消则不动。 */
void MainWindow::showExtSignalDialog()
{
    QDialog dlg(this);
    dlg.setWindowTitle(trc("外部信号接入设置"));
    dlg.setMinimumWidth(380);
    auto *vl = new QVBoxLayout(&dlg);

    int proto = settings_get_int(m_a->cfg, "extsig_proto", 0);
    QString host = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_host", ""));
    int     port = settings_get_int(m_a->cfg, "extsig_port", 0);
    QString dev  = QString::fromUtf8(settings_get_str(m_a->cfg, "extsig_dev", ""));
    int     baud = settings_get_int(m_a->cfg, "extsig_baud", 4800);

    auto *form = new QFormLayout();
    auto *protoCb = new QComboBox();
    protoCb->addItems(QStringList() << trc("TCP") << trc("UDP") << trc("串口"));
    protoCb->setCurrentIndex(proto);
    auto *hostLe = new QLineEdit(host);     hostLe->setPlaceholderText(trc("主机地址（TCP/UDP）"));
    auto *portLe = new QLineEdit(port ? QString::number(port) : QString());
    portLe->setPlaceholderText(trc("端口（TCP/UDP）"));
    auto *devLe  = new QLineEdit(dev);      devLe->setPlaceholderText(trc("串口设备（如 COM3 / /dev/ttyUSB0）"));
    auto *baudLe = new QLineEdit(QString::number(baud));
    baudLe->setPlaceholderText(trc("波特率（串口）"));
    form->addRow(trc("协议"), protoCb);
    form->addRow(trc("主机"), hostLe);
    form->addRow(trc("端口"), portLe);
    form->addRow(trc("串口设备"), devLe);
    form->addRow(trc("波特率"), baudLe);
    vl->addLayout(form);

    auto *hint = new QLabel(trc("从外部 GNSS / 蓝牙 GPS 接收机接 NMEA-0183 流：\n"
                               "TCP/UDP 填接收机或转发软件（如 gpsd、OsmAnd 的 NMEA 输出）监听的地址与端口；\n"
                               "串口填本机连接的 GPS 模块设备。"));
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
    dev   = devLe->text().trimmed();
    baud  = baudLe->text().toInt();
    settings_set_int(m_a->cfg, "extsig_proto", proto);
    settings_set_str(m_a->cfg, "extsig_host", host.toUtf8().constData());
    settings_set_int(m_a->cfg, "extsig_port", port);
    settings_set_str(m_a->cfg, "extsig_dev", dev.toUtf8().constData());
    settings_set_int(m_a->cfg, "extsig_baud", baud);
    app_persist_settings(m_a);
    connectExt();
}
