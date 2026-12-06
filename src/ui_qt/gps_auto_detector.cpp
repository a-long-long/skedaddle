#include "gps_auto_detector.h"
#include "nmea_parser.h"

#include <QTimer>
#ifdef HAVE_QT_SERIALPORT
#include <QSerialPort>
#include <QSerialPortInfo>
#endif

/* ---------------------------------------------------------------------------
 * 启动时自动探测串口/蓝牙 GPS 的实现。
 *
 * 异步串行：tryNext() 取队列下一个口 → 打开 → 启动 1.2s 超时定时器 →
 * 收到数据就喂 parser；若 parser 已解析出至少一条有效行（m_lines>0 且 fix valid），
 * 立即判命中、回调 onFound；否则超时关掉试下一个。队列空了回调 onFinished。
 * ------------------------------------------------------------------------- */

/* 每个候选口给多久见一句有效 NMEA。真实 GPS 1Hz 输出，1.2s 足够；太长则
 * 探测总耗时随口数线性膨胀（4 口 × 1.2s ≈ 5s，可接受）。 */
#define PROBE_MS_PER_PORT 1200

GpsAutoDetector::GpsAutoDetector(QObject *parent) : QObject(parent) {}

GpsAutoDetector::~GpsAutoDetector()
{
    closeCurrent();
}

void GpsAutoDetector::start()
{
    queuePorts();
    if (m_queue.isEmpty()) {          /* 没串口可用（无 HAVE_QT_SERIALPORT 或机器无 COM 口） */
        m_done = true;
        if (onFinished) onFinished(false);
        return;
    }
    tryNext();
}

#ifdef HAVE_QT_SERIALPORT
void GpsAutoDetector::queuePorts()
{
    m_queue.clear();
    /* 先排蓝牙 SPP（用户更可能拿蓝牙 GPS 做无人值守），再排普通串口。
     * 复用 main_window_ext_signal.cpp 里同一套"蓝牙标识"判定，保持口径一致。 */
    QStringList bt, plain;
    const auto infos = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &inf : infos) {
        const QString desc = inf.description();
        const QString manu = inf.manufacturer();
        const bool isBt = desc.contains(QStringLiteral("Bluetooth"), Qt::CaseInsensitive)
                       || desc.contains(QStringLiteral("蓝牙"))
                       || manu.contains(QStringLiteral("Bluetooth"), Qt::CaseInsensitive);
        const QString tag = inf.portName() + (isBt ? "\tbt" : "\tplain");
        if (isBt) bt.append(tag); else plain.append(tag);
    }
    m_queue = bt + plain;
}
#else
void GpsAutoDetector::queuePorts() { m_queue.clear(); }
#endif

void GpsAutoDetector::tryNext()
{
#ifdef HAVE_QT_SERIALPORT
    if (m_queue.isEmpty()) {
        m_done = true;
        if (onFinished) onFinished(m_found);
        return;
    }
    /* 取下一个候选 */
    QString item = m_queue.takeFirst();
    int tab = item.indexOf('\t');
    m_curPort = tab >= 0 ? item.left(tab) : item;
    m_curIsBt = item.endsWith("\tbt");

    m_port = new QSerialPort(this);
    m_port->setPortName(m_curPort);
    m_port->setBaudRate(m_curIsBt ? 9600 : 4800);
    if (!m_port->open(QIODevice::ReadOnly)) {
        closeCurrent();               /* 打不开（被占/不存在）→ 试下一个 */
        tryNext();
        return;
    }
    m_parser = new SkNmeaParser();

    connect(m_port, &QSerialPort::readyRead, this, &GpsAutoDetector::onReadyRead);

    if (!m_probeTimer) m_probeTimer = new QTimer(this);
    m_probeTimer->setSingleShot(true);
    disconnect(m_probeTimer, nullptr, nullptr, nullptr);
    connect(m_probeTimer, &QTimer::timeout, this, &GpsAutoDetector::onTimeout);
    m_probeTimer->start(PROBE_MS_PER_PORT);
#else
    (void)0;
#endif
}

void GpsAutoDetector::onReadyRead()
{
#ifdef HAVE_QT_SERIALPORT
    if (!m_port || !m_parser) return;
    QByteArray chunk = m_port->readAll();
    /* 拆行喂 parser：NMEA 一行一句（\r\n 结尾）。逐行 feed。 */
    int start = 0;
    for (int i = 0; i < chunk.size(); i++) {
        if (chunk[i] == '\n') {
            m_parser->feed(chunk.constData() + start, (size_t)(i - start));
            start = i + 1;
        }
    }
    /* 判命中：parser 已解析出有效定位（fix valid）。这比"见过任何一行"更稳——
     * 有些口会吐垃圾字节，但吐不出合法 GGA/RMC。 */
    if (m_parser->fix().valid) {
        if (m_probeTimer) m_probeTimer->stop();
        m_found = true;
        if (onFound) onFound(m_curPort, m_curIsBt);
        closeCurrent();               /* 探测口不保留——MainWindow 会用正式 connectTo 重连 */
        m_done = true;
        if (onFinished) onFinished(true);
    }
#endif
}

void GpsAutoDetector::onTimeout()
{
    /* 这个口在 PROBE_MS_PER_PORT 内没解析出有效定位 → 关掉试下一个 */
    closeCurrent();
    tryNext();
}

void GpsAutoDetector::closeCurrent()
{
#ifdef HAVE_QT_SERIALPORT
    if (m_port) {
        m_port->disconnect();
        if (m_port->isOpen()) m_port->close();
        m_port->deleteLater();
        m_port = nullptr;
    }
#endif
    delete m_parser;
    m_parser = nullptr;
}
