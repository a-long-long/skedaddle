/* workbench_window.h — skedaddle_workbench 的主窗口。
 *
 * 这是一个**纯生产工具**的 GUI：把"下载 pbf → 转 nmbin → 生成等高线 →
 * 生成地形栅格"这条流水线从 skedaddle Qt 前端里独立出来。skedaddle
 * 本体只负责"加载已生产好的产物"，不再内嵌下载对话框。
 *
 * Task 1 阶段：空 QMainWindow 骨架，仅验证 Qt 程序能独立构建启动。
 * 后续 Task 3+ 会在主窗口里加 QTabWidget（4 个功能 Tab）。
 */
#ifndef SK_WORKBENCH_WINDOW_H
#define SK_WORKBENCH_WINDOW_H

#include <QMainWindow>

class WorkbenchWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit WorkbenchWindow(QWidget *parent = nullptr);
    ~WorkbenchWindow() override;
};

#endif
