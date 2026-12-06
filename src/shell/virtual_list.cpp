#include "virtual_list.h"

#include "theme.h"

#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QResizeEvent>
#include <algorithm>

namespace xrkit::shell {

VirtualList::VirtualList(QWidget* parent) : QWidget(parent) {
    // 需要获得焦点才能接收回车激活。
    setFocusPolicy(Qt::StrongFocus);
    setObjectName(QStringLiteral("virtual_list"));
}

void VirtualList::set_row_height(int height) {
    row_height_ = std::max(1, height);
    publish_content_height();
    refresh();
}

void VirtualList::set_row_count(int total) {
    total_ = std::max(0, total);
    publish_content_height();
    refresh();
}

// 将内容高度发布为 Qt 动态属性，供外层同步滚动区域。
void VirtualList::publish_content_height() {
    setProperty("xrkit_content_height", content_height());
}

void VirtualList::set_row_text_provider(std::function<QString(int)> provider) {
    provider_ = std::move(provider);
    refresh();
}

QPair<int, int> VirtualList::visible_range(int top, int view_h, int row_h, int total) {
    if (row_h <= 0 || total <= 0) return {0, 0};
    const int first = top / row_h;                          // 10.2
    const int last = std::min(total, (top + view_h) / row_h + 2);
    return {std::max(0, first), std::max(0, last)};
}

QPair<int, int> VirtualList::visible_range() const { return range_; }

void VirtualList::set_scroll_top(int top) {
    top_ = std::max(0, top);
    refresh();
}

QString VirtualList::row_text(int row) const {
    if (row < 0 || row >= total_) return QString();
    return provider_ ? provider_(row) : QString::number(row);
}

namespace {
// 将行号按升序插入选中集合，重复项忽略。
void add_sorted(QVector<int>& rows, int row) {
    int pos = 0;
    while (pos < rows.size() && rows.at(pos) < row) ++pos;
    if (pos < rows.size() && rows.at(pos) == row) return;
    rows.insert(pos, row);
}
}  // namespace

void VirtualList::set_selected_row(int row) {
    selected_ = row;
    // 无修饰键单击时只选中一行，多选模式下同样如此。
    selection_.clear();
    if (row >= 0 && row < total_) selection_.append(row);
    anchor_ = selected_;
    refresh();
}

void VirtualList::set_multi_selection(bool on) {
    multi_ = on;
    if (!on) {
        // 退回单选，只保留当前行。
        selection_.clear();
        if (selected_ >= 0 && selected_ < total_) selection_.append(selected_);
    }
    refresh();
}

QVector<int> VirtualList::selected_rows() const {
    QVector<int> out;
    for (int row : selection_) {
        if (row >= 0 && row < total_) out.append(row);   // 忽略行数变小后的越界项
    }
    return out;
}

void VirtualList::set_selected_rows(const QVector<int>& rows) {
    selection_.clear();
    for (int row : rows) {
        if (row >= 0 && row < total_) add_sorted(selection_, row);   // 越界的不收
    }
    selected_ = selection_.isEmpty() ? -1 : selection_.first();
    anchor_ = selected_;
    refresh();
}

void VirtualList::toggle_row(int row) {
    if (row < 0 || row >= total_) return;
    if (selection_.contains(row)) {
        selection_.removeAll(row);
    } else {
        add_sorted(selection_, row);
    }
    selected_ = row;      // 当前行设为刚点击的行
    anchor_ = row;
    refresh();
}

void VirtualList::extend_to_row(int row) {
    if (row < 0 || row >= total_) return;
    const int from = anchor_ >= 0 ? anchor_ : selected_;
    if (from < 0) {
        set_selected_row(row);
        return;
    }
    const int lo = from < row ? from : row;
    const int hi = from < row ? row : from;
    selection_.clear();
    for (int r = lo; r <= hi; ++r) selection_.append(r);
    selected_ = row;      // 锚点保持为扩展前的起点
    refresh();
}

// 鼠标左键多选：行号由滚动偏移和视口内偏移计算。
void VirtualList::mousePressEvent(QMouseEvent* event) {
    if (event == nullptr || row_height_ <= 0 || total_ <= 0) {
        QWidget::mousePressEvent(event);
        return;
    }
    if (event->button() == Qt::LeftButton) {
        const int row = (top_ + static_cast<int>(event->position().y())) / row_height_;
        const int clamped = row < 0 ? 0 : (row >= total_ ? total_ - 1 : row);
        const Qt::KeyboardModifiers mods = event->modifiers();
        if (multi_ && (mods & Qt::ControlModifier)) {
            toggle_row(clamped);
        } else if (multi_ && (mods & Qt::ShiftModifier)) {
            extend_to_row(clamped);
        } else {
            set_selected_row(clamped);
        }
    }
    QWidget::mousePressEvent(event);
}


// 激活处理：双击或回车。
void VirtualList::mouseDoubleClickEvent(QMouseEvent* event) {
    if (event == nullptr) return;
    if (row_height_ > 0 && total_ > 0 && on_activate_ != nullptr) {
        // top_ 是像素偏移，先与点击位置相加再除以行高。
        const int row = (top_ + static_cast<int>(event->position().y())) / row_height_;
        const int clamped = row < 0 ? 0 : (row >= total_ ? total_ - 1 : row);
        ++activations_;
        on_activate_(clamped);
    }
    QWidget::mouseDoubleClickEvent(event);
}

void VirtualList::keyPressEvent(QKeyEvent* event) {
    if (event == nullptr) return;
    const int key = event->key();
    if ((key == Qt::Key_Return || key == Qt::Key_Enter) && on_activate_ != nullptr &&
        selected_ >= 0 && selected_ < total_) {
        ++activations_;
        on_activate_(selected_);
        return;   // 吃掉（别让它再被当成普通按键）
    }
    QWidget::keyPressEvent(event);
}

void VirtualList::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    refresh();
}

void VirtualList::refresh() {
    range_ = visible_range(top_, height(), row_height_, total_);
    const int need = std::max(0, range_.second - range_.first);
    // 行控件池：只增不减到"当前需要"为止（复用优先 —— total 变化**不**影响池子大小）
    while (widgets_.size() < need) {
        auto* label = new QLabel(this);
        label->setObjectName(QStringLiteral("virtual_row"));
        label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        label->show();
        widgets_.push_back(label);
    }
    provider_calls_ = 0;
    for (int i = 0; i < widgets_.size(); ++i) {
        QLabel* label = widgets_[i];
        if (i >= need) {
            label->hide();          // 池子里富余的行控件：藏起来，不销毁（复用）
            continue;
        }
        const int row = range_.first + i;
        label->setText(provider_ ? provider_(row) : QString::number(row));
        if (provider_) ++provider_calls_;   // 只对可见行调用文本提供器
        label->setGeometry(0, row * row_height_ - top_, width(), row_height_);
        // 选中集合中的可见行使用选中样式。
        const char* role = selection_.contains(row) ? "selected" : "surface";
        const char* hex = xrkit::core::theme_color_current(role);
        label->setStyleSheet(
            QStringLiteral("background:%1; padding-left:%2px;")
                .arg(QString::fromUtf8(hex != nullptr ? hex : "#22252c"))
                .arg(px(6)));
        label->show();
        if (i < need) ++recycle_count_;     // 复用一次（重建会体现在池子增长上）
    }
    update();
}

}  // namespace xrkit::shell
