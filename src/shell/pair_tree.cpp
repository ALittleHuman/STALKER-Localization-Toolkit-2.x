#include "pair_tree.h"

#include "theme.h"

#include <QCursor>
#include <QHeaderView>
#include <QStyle>
#include <QTreeWidget>

namespace xrkit::shell {

void apply_pair_tree_spec(QTreeWidget* view, const PairTreeSpec& spec) {
    if (view == nullptr) return;
    view->setColumnCount(spec.headers.size());
    view->setHeaderLabels(spec.headers);
    view->setUniformRowHeights(true);        // 行高一致 ⇒ 几万行也不慢
    view->setAlternatingRowColors(false);
    // 显示根装饰，保证顶层节点有展开箭头。
    view->setRootIsDecorated(true);
    view->setExpandsOnDoubleClick(false);    // 展开只由单击条目触发展开逻辑
    view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    for (int col = 0; col < spec.headers.size(); ++col) {
        view->header()->setSectionResizeMode(col, QHeaderView::Interactive);
        if (col < spec.widths.size()) {
            view->header()->resizeSection(col, xrkit::core::px(spec.widths[col]));
        }
    }
    view->header()->setMinimumSectionSize(xrkit::core::px(48));
    // 使用末列填充剩余宽度，同时保留所有列的可拖拽调整。
    view->header()->setStretchLastSection(true);
    if (spec.min_height > 0) view->setMinimumHeight(xrkit::core::px(spec.min_height));
    view->setAcceptDrops(spec.accept_drops);
}

bool click_on_indicator(QTreeWidget* view, QTreeWidgetItem* item) {
    if (view == nullptr || view->viewport() == nullptr || item == nullptr) return false;
    const QPoint vp = view->viewport()->mapFromGlobal(QCursor::pos());
    const QRect row = view->visualItemRect(item);
    int depth = 0;
    for (QTreeWidgetItem* p = item->parent(); p != nullptr; p = p->parent()) ++depth;
    const int indent = view->indentation() * depth;
    const int indicator = view->style()->pixelMetric(QStyle::PM_IndicatorWidth) + 8;
    return row.contains(vp) && vp.x() < row.x() + indent + indicator;
}

}  // namespace xrkit::shell
