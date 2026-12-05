#pragma once

#include <QSize>

namespace xrkit::shell {

double ui_scale_for(double device_pixel_ratio, double physical_dpi);

double snap_ui_scale(double raw);

// 屏幕可用区 + 最小尺寸 ⇒ 默认窗口尺寸（纯函数，可单测）
QSize adaptive_window_size(const QSize& available, const QSize& min_size);

// 主窗口的最小尺寸（设计稿像素，内部过 px()）——集中在一处，别在 main 里写死
QSize app_min_window_size();

double apply_screen_ui_scale();

}  // namespace xrkit::shell
