#pragma once

#include <QStyledItemDelegate>

#include <functional>
#include <string>

namespace xrkit::shell {

class RowActionDelegate : public QStyledItemDelegate {
public:
    using VisibleFn = std::function<bool(const QModelIndex&)>;
    using ClickFn = std::function<void(const QModelIndex&)>;

    RowActionDelegate(int column, std::string mark, VisibleFn visible, ClickFn on_click);

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;
    bool editorEvent(QEvent* event, QAbstractItemModel* model,
                     const QStyleOptionViewItem& option, const QModelIndex& index) override;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;

    // 判据用：方块位置（画与命中同源）、列号、某行是否可见
    QRect action_rect(const QStyleOptionViewItem& option) const;
    int column() const { return column_; }
    bool visible_at(const QModelIndex& index) const;

private:
    int column_ = 0;
    std::string mark_;
    VisibleFn visible_;
    ClickFn on_click_;
};

}  // namespace xrkit::shell
