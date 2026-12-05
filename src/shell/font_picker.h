#pragma once

#include "dialog_start.h"

#include <QDialog>
#include <QPixmap>
#include <QString>
#include <QStringList>

#include <functional>

class QWidget;

namespace xrkit::shell {

QStringList font_candidates(const QString& keyword, const QString& current_font = QString());

// 四态标记（带缓存；判据**只有引擎那一份** —— `cjk_state_mark`）
QString font_mark_of(const QString& font_path);

// 预览样张两行（第二行带西里尔与数字）；日语字体按引擎给的替换表换成繁体字形
QString font_preview_line(const QString& font_path, int which);

// **字体预览的唯一实现**：选择器与字重预览共用。`line2` 为空时只画一行；
// `weight>0` 时用 Qt 可变字体轴（与字体选择器同一套 QFont 观感）。
QPixmap font_preview_pixmap(const QString& font_path, const QString& line1,
                            const QString& line2, int pixel_size, int weight = 0);

QString default_font_path(const QString& saved);

// 字体**家族名**（如 `NotoSansSC`）：给 `user.ltx` 的 `[font] name` 用。
// 取不到（字体打不开 / 没有家族信息）⇒ 回落到文件名主干（**绝不返回空串**）。
QString font_family_name(const QString& font_path);

// **宿主唯一的字库选择器**（非模态）。`current` 用于预选；用户确认 ⇒ `on_picked(路径)`；
// 需要报账的问题（写 user.ltx 失败等）由调用方在 `on_picked` 里处理，`on_problem` 可空。
// `start_judge`＝「浏览其他目录…」的起点判据：页面传自己那份（`font_dialog_start`）；
// 插件那条路没有页面输入框 ⇒ 传 nullptr（这里按"当前字体路径"算，口径同 `dialog_start.h`）。
QDialog* make_font_picker(QWidget* parent, const QString& current,
                          std::function<DialogStart()> start_judge,
                          std::function<void(const QString&)> on_picked,
                          std::function<void(const QString&)> on_problem = nullptr);

}  // namespace xrkit::shell
