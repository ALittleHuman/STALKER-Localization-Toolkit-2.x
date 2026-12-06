#pragma once
// 行尾动作委托，用于绘制行尾按钮并处理点击。
// 通过委托绘制，不使用 setItemWidget；点击在 editorEvent 中吃掉。
// 绘制与命中共用 action_rect，按钮贴行尾，可见性由调用方参数化。
// 文件系统页和门面树共用这一份实现。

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
