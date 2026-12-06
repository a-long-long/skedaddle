#ifndef SKEDADDLE_GPS_AUTO_DETECTOR_H
#define SKEDADDLE_GPS_AUTO_DETECTOR_H

#include <QObject>
#include <QStringList>
#include <functional>

class QSerialPort;
class SkNmeaParser;

/* ---------------------------------------------------------------------------
 * 启动时自动探测可用的串口/蓝牙 GPS 源。
 *
 * 为什么不能"阻塞扫描"：串口打开 + 等数据每个口要 1~2 秒，机器上常有 4~8 个
 * COM 口，阻塞扫描会把启动卡住十几秒；而且同时打开多个串口会抢设备、报错。
 * 所以这里是**异步串行**的：一次只开一个候选口，读一小段时间判有没有 NMEA，
 * 有就回调、没有就关掉再试下一个，全程不阻塞事件循环。
 *
 * 判定"是 GPS 口"：打开后给它 1.2 秒喂数据，用 SkNmeaParser::feed 试解析。
 * 真实 GPS 模块每秒都在轮询输出 GGA/RMC/GSV（典型 1Hz），所以 1.2s 足够
 * 见到一句有效行；吐不出一句有效行的口一律判为非 GPS。
 *
 * 只探本地串口/蓝牙 SPP（蓝牙 SPP 在 Windows 上就是虚拟 COM 口）。
 * TCP/UDP 是主动连远端，没法"嗅探"，不在探测范围内——仍走手动配置。
 *
 * ★ 刻意不用信号槽/moc（本项目 Qt 前端的统一约定，见 nmea_source.h 注释）：
 *   结果用回调 lambda 传出，避免给这个小工具类引入 moc 处理。
 *
 * 用法（MainWindow）：
 *   auto *d = new GpsAutoDetector(this);
 *   d->onFound   = [...](const QString &dev, bool isBt){ ... 接管 ... };
 *   d->onFinished = [d](bool ok){ d->deleteLater(); };
 *   d->start();
 * ------------------------------------------------------------------------- */
class GpsAutoDetector : public QObject {
public:
    explicit GpsAutoDetector(QObject *parent = nullptr);
    ~GpsAutoDetector();

    /* 结果回调（启动前赋值）。onFound 命中时调一次；onFinished 最后收尾调一次。 */
    std::function<void(const QString &device, bool isBt)> onFound;
    std::function<void(bool ok)> onFinished;

    /* 开始异步探测。立即返回，结果走回调。 */
    void start();

private:
    void queuePorts();          /* 枚举所有候选串口，排进 m_queue */
    void tryNext();             /* 取下一个口打开探 */
    void onReadyRead();         /* 收到数据喂 parser，够一句就判命中 */
    void onTimeout();           /* 这个口读完没见有效行 → 关掉试下一个 */
    void closeCurrent();        /* 关当前口、清 parser */

    QStringList      m_queue;       /* 待探项，"COM5\tbt" / "COM3\tplain" */
    QSerialPort     *m_port = nullptr;
    SkNmeaParser    *m_parser = nullptr;
    class QTimer    *m_probeTimer = nullptr;   /* 每个候选口的探测超时 */
    QString          m_curPort;
    bool             m_curIsBt = false;
    bool             m_done = false;
    bool             m_found = false;
};

#endif
