#pragma once
// 多列树的统一装配件，适用于支持拖列和单击展开的表格。
// 列策略：所有列使用 Interactive，最后一列拉伸填满剩余宽度。
// 不要单独将某列设为 Stretch，否则会失去拖拽能力。

#include <QList>
#include <QStringList>

class QTreeWidget;
class QTreeWidgetItem;

namespace xrkit::shell {

struct PairTreeSpec {
    QStringList headers;
    QList<int> widths;        // 每列**初始宽**（设计稿像素，内部过 px()）
    int min_height = 0;       // 0 ⇒ 不设
    bool accept_drops = false;
};

// 统一装配列、行高、多选、拖放、最小高度、根装饰和展开行为。
void apply_pair_tree_spec(QTreeWidget* view, const PairTreeSpec& spec);

// 判断光标是否落在行首的勾选框或展开箭头上。
// 光标不在行上时视为点击条目主体。
bool click_on_indicator(QTreeWidget* view, QTreeWidgetItem* item);

}  // namespace xrkit::shell
