#pragma once
// 拖放区域：将本地路径拖到一组输入所在的整行或卡片上。
// 判定机制在 drop_filter.h，本文件负责把区域和输入控件对接。
// 多个路径按控件创建顺序依次填入输入框，多余路径丢弃。

#include "drop_filter.h"   // 机制在本文件里（`FileDropFilter`），这里只做接线

#include <QString>
#include <QStringList>

#include <vector>

class QWidget;

namespace xrkit::shell {

class DropZones {
public:
    DropZones() = default;
    DropZones(const DropZones&) = delete;
    DropZones& operator=(const DropZones&) = delete;

    // 一个目录/文件**输入**所在的整块区域：丢进来的路径按顺序填它里面的输入框。
    //   · `container` = 整行（或整卡片）——用户要的"相应区域"；
    //   · 区域里没有可填的输入框 ⇒ 仍接住，但什么都不改（不静默改别的控件）。
    FileDropFilter* attach_row(QWidget* container, QWidget* filter_owner);

    // 自定义落地（例：FS 页丢进包列表 = 加包，不走输入框）。
    FileDropFilter* attach_zone(QWidget* container, QWidget* filter_owner,
                               FileDropFilter::Handler handler);

    // 自检用：装上的区域清单（判据是**接线**，不是"代码里有个 dropEvent"）。
    const std::vector<QWidget*>& containers() const { return containers_; }
    // 与 `containers()` **同下标**并行（自检直接拿它派发 drop，验的是真过滤器）。
    const std::vector<FileDropFilter*>& filters() const { return filters_; }
    bool is_zone(const QWidget* container) const;
    int zone_count() const { return static_cast<int>(containers_.size()); }

private:
    std::vector<QWidget*> containers_;
    std::vector<FileDropFilter*> filters_;
};

}  // namespace xrkit::shell
