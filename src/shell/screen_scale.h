#pragma once
// 屏幕自适应：启动时根据当前屏幕设置全局 UI 缩放。
// 缩放真值仍由 core 管理，几何统一经过 px()。
// 缩放因子吸附到常用档位并限制在 1.0 到 2.0。
// 窗口尺寸根据屏幕可用区计算，并受最小尺寸和上限约束。

#include <QSize>

namespace xrkit::shell {

// 将原始缩放吸附到 {1.0, 1.25, 1.5, 1.75, 2.0} 并限制在 1.0 到 2.0。
// dpr 大于 1 时 Qt 已在缩放，保持 1.0；dpr 约等于 1 时按物理 DPI 放大。
double ui_scale_for(double device_pixel_ratio, double physical_dpi);

double snap_ui_scale(double raw);

// 屏幕可用区 + 最小尺寸 ⇒ 默认窗口尺寸（纯函数，可单测）
QSize adaptive_window_size(const QSize& available, const QSize& min_size);

// 主窗口的最小尺寸（设计稿像素，内部过 px()）——集中在一处，别在 main 里写死
QSize app_min_window_size();

// 按当前屏幕设置全局 ui_scale，使用 dpr 和物理 DPI。
// 只应在交互式启动路径调用；离屏自检保持确定性，不调用它。
double apply_screen_ui_scale();

}  // namespace xrkit::shell
