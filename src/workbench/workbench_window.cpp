/* workbench_window.cpp — 主窗口实现（Task 1 空骨架）。 */
#include "workbench_window.h"

WorkbenchWindow::WorkbenchWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("Skedaddle 地图生产工作台"));
    resize(960, 640);
}

WorkbenchWindow::~WorkbenchWindow() = default;
