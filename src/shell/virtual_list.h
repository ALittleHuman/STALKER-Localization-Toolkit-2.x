#pragma once

#include <QPair>
#include <QString>
#include <QVector>
#include <QWidget>
#include <functional>

class QLabel;

namespace xrkit::shell {

class VirtualList : public QWidget {
    Q_OBJECT

public:
    explicit VirtualList(QWidget* parent = nullptr);

    void set_row_height(int height);
    int row_height() const { return row_height_; }

    void set_row_count(int total);
    int row_count() const { return total_; }

    // 10.3 同族：行文本只为**视口内**的行取
    void set_row_text_provider(std::function<QString(int)> provider);
    int provider_calls() const { return provider_calls_; }

    // 取某一行"会显示成什么"（自检核对行文本用；不改变池子与选中的状态）
    QString row_text(int row) const;

    // 10.2 的范围规则（静态版便于逐组对拍）
    static QPair<int, int> visible_range(int top, int view_h, int row_h, int total);
    QPair<int, int> visible_range() const;

    void set_scroll_top(int top);
    int scroll_top() const { return top_; }

    // 真正建了控件的行数（应当 = 视口行数 + 2，而**不是** total）
    int built_count() const { return widgets_.size(); }
    int recycle_count() const { return recycle_count_; }

    void set_selected_row(int row);
    int selected_row() const { return selected_; }

    void set_multi_selection(bool on);
    bool multi_selection() const { return multi_; }
    QVector<int> selected_rows() const;                  // 升序；空集＝没选中
    void set_selected_rows(const QVector<int>& rows);    // 程序化设（乱序输入按升序收下，越界不收）
    void toggle_row(int row);                            // Ctrl+单击
    void extend_to_row(int row);                         // Shift+单击（从锚点连到这一行）

    int content_height() const { return total_ * row_height_; }
    void refresh();  // 按当前偏移/尺寸重算范围并复用行控件

    void set_on_activate(std::function<void(int)> fn) { on_activate_ = std::move(fn); }
    int activations() const { return activations_; }   // 判据用：真的回调过几次

protected:
    void resizeEvent(QResizeEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    // 把"内容总高"发布成 Qt 动态属性（外层页的 `sync_inner_scroll()` 读它当 min_body_height）
    void publish_content_height();

    int row_height_ = 20;
    int total_ = 0;
    int top_ = 0;
    int selected_ = -1;
    bool multi_ = false;
    QVector<int> selection_;
    int anchor_ = -1;
    int provider_calls_ = 0;
    int recycle_count_ = 0;
    QPair<int, int> range_ = {0, 0};
    std::function<QString(int)> provider_;
    std::function<void(int)> on_activate_;
    int activations_ = 0;
    QVector<QLabel*> widgets_;
};

}  // namespace xrkit::shell
