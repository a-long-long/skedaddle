/* workbench_main.cpp — skedaddle_workbench 的 Qt 入口。
 *
 * 用法：
 *   ./skedaddle_workbench                  ← 启动主窗口
 *   ./skedaddle_workbench --shot=<out.png> ← 离屏截图后退出（QT_QPA_PLATFORM=offscreen）
 *
 * 设计：与 skedaddle 的 qt_main.cpp 解耦——本程序**不链接** ui/window.h
 * （不加载地图、不渲染），只调度外部 CLI 工具（graph_extract / gen_contours /
 * gen_terrain）做生产动作。核心 C 库复用是按需链接，不是整包拉入。
 */
#include <QApplication>
#include <QImage>
#include <QTimer>
#include <cstdio>
#include <cstring>

#include "workbench_window.h"

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("skedaddle_workbench");

    /* --shot=<out.png>：离屏模式渲染一帧后退出（与 skedaddle 的 --shot 同款）。 */
    const char *shot_path = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--shot=", 7) == 0)
            shot_path = argv[i] + 7;
    }

    WorkbenchWindow w;
    w.show();

    if (shot_path) {
        /* 等事件循环跑完首次渲染后再截图。 */
        QTimer::singleShot(100, [&]() {
            QImage img = w.grab().toImage();
            if (img.save(QString::fromUtf8(shot_path)))
                fprintf(stderr, "workbench --shot: 已保存 %s\n", shot_path);
            else
                fprintf(stderr, "workbench --shot: 保存失败 %s\n", shot_path);
            QApplication::quit();
        });
    }

    return app.exec();
}
