#pragma once
// 字库选择器：内置页面和插件页面共用同一个对话框。
// 列表显示字体文件名、目录和状态标记；字体分类按需执行并缓存。
// 双击列表或点击选择按钮都会触发回调。
// 预览图随内容增长，自续期定时器绑定在对话框生命周期上。

#include "dialog_start.h"

#include <QDialog>
#include <QPixmap>
#include <QString>
#include <QStringList>

#include <functional>

class QWidget;

namespace xrkit::shell {

// 系统字体候选，页面与 api.ui.pick_font 共用。
// 当前字体所在目录也作为候选，存在的目录优先。
QStringList font_candidates(const QString& keyword, const QString& current_font = QString());

// 四态标记（带缓存；判据**只有引擎那一份** —— `cjk_state_mark`）
QString font_mark_of(const QString& font_path);

// 预览样张两行（第二行带西里尔与数字）；日语字体按引擎给的替换表换成繁体字形
QString font_preview_line(const QString& font_path, int which);

// 字体预览的唯一实现，选择器和字重预览共用。
QPixmap font_preview_pixmap(const QString& font_path, const QString& line1,
                            const QString& line2, int pixel_size, int weight = 0);

// 默认字体路径：上次使用且仍存在的字体、系统 NotoSansSC、系统微软雅黑、
// 最后是 exe 旁的 NotoSansSC 或 msyh.ttf。
QString default_font_path(const QString& saved);

// 字体家族名，用于 user.ltx 的 [font] name；取不到时回落为文件名主干。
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
