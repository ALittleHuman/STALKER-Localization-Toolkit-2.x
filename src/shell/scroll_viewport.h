#pragma once

#include <QWidget>

#include <functional>

class QResizeEvent;
class QScrollBar;
class QWheelEvent;

namespace xrkit::shell {

class ScrollViewport : public QWidget {
    // 1.5 的"沿父链找视口"要用 `qobject_cast`，而 Qt 的 qobject_cast 要求 Q_OBJECT
    //（AUTOMOC 已由 `qt_standard_project_setup()` 打开，加宏即可）。本类不发自定义信号。
    Q_OBJECT

public:
    enum class Fit { Content, Viewport };

    explicit ScrollViewport(QWidget* parent = nullptr);

    // 被滚控件：挂上来之后，本视口会给它（及其所有子控件）装滚轮过滤器
    void set_body(QWidget* body);
    QWidget* body() const { return body_; }

    void set_fit(Fit fit);
    Fit fit() const { return fit_; }

    void set_min_body_height(int height);
    int min_body_height() const { return min_body_height_; }

    void set_self_scrolling_body(bool on);
    bool self_scrolling_body() const { return self_scrolling_; }
    // 条子值变化时的落点（`VirtualList` 由页面接到 `set_scroll_top`）
    void set_offset_delegate(std::function<void(int)> fn);

    QScrollBar* vbar() const { return vbar_; }
    QScrollBar* hbar() const { return hbar_; }

    static bool bar_shown(const QScrollBar* bar);

    // 本视口现在**能不能滚**（= 1.2 的 `first<=0 且 last>=1` 的 Qt 等价：
    // 内容装得下 ⇒ 范围为空 ⇒ 不能滚）
    bool can_scroll_vertical() const;
    bool can_scroll_horizontal() const;

    int offset_vertical() const;
    int offset_horizontal() const;

    // 同步内容尺寸 + 重排（1.8）。任何尺寸/内容变化后调用。
    void sync_layout();

    // 滚轮处理（1.3/1.4/1.5 的合体）：从 `target` 起沿父链找第一个能滚的滚动件；
    // 命中才消费，并做 serial 认领（被抢先则撤销本次滚动）。返回是否消费。
    static bool route_wheel(QWidget* target, QWheelEvent* event);

    struct WheelDecision {
        QWidget* owner = nullptr;   // 条子的主人：`ScrollViewport*` 或 `QAbstractScrollArea*`
        QScrollBar* bar = nullptr;  // 该滚的条子（`owner == nullptr` 时无意义）
        bool block = false;         // 条子被藏起来：**能吃事件**（挡"没有条子也在滚"）但不许它自己滚
        bool handled() const { return owner != nullptr && bar != nullptr; }
    };
    static WheelDecision decide_wheel(QWidget* target, int delta_y, int delta_x);

    static bool claim_wheel(quint64 serial);
    static void reset_wheel_claims();

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void install_wheel_filter(QWidget* widget);
    void apply_fit();
    void sync_body_offset();

    QWidget* body_ = nullptr;
    QScrollBar* vbar_ = nullptr;
    QScrollBar* hbar_ = nullptr;
    Fit fit_ = Fit::Content;
    int min_body_height_ = 0;
    int body_w_ = 0;   // apply_fit 算出的"内容尺寸"（画布几何用它，别用视口尺寸覆盖）
    int body_h_ = 0;
    bool self_scrolling_ = false;
    bool offset_connected_ = false;           // 条子→画布 的那条连接只接一次
    int scroll_h_ = 0;                        // 条子量程用的"滚动高"（自带滚动时≠画布高）
    std::function<void(int)> offset_delegate_;
    bool need_v_ = false;  // 本轮算出来的"要不要条"（几何用它，**别用 isVisible()**）
    bool need_h_ = false;
    bool syncing_ = false;
};

}  // namespace xrkit::shell
