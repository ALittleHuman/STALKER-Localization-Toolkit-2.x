#pragma once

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

void apply_pair_tree_spec(QTreeWidget* view, const PairTreeSpec& spec);

// 光标是不是落在"行首那一小块"（勾选框 / 展开箭头）上：
// 只有**光标确实在这一行里、且落在那小块上**才算；离屏/自检里光标不在行上 ⇒ 视为点
// **条目身体**（否则自检没法验"单击展开"这条）。
bool click_on_indicator(QTreeWidget* view, QTreeWidgetItem* item);

}  // namespace xrkit::shell
