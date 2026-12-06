#pragma once
// 滚动视口，负责滚动条显示、滚轮路由和画布布局。
// 没有可滚内容时不响应滚轮；装得下时收起滚动条。
// 同一滚轮事件只允许一个滚动条消费；滚动条由本组件创建。
// 内容尺寸变化后统一执行重排。

#include <QWidget>

#include <functional>

class QResizeEvent;
class QScrollBar;
class QWheelEvent;

namespace xrkit::shell {

class ScrollViewport : public QWidget {
    // 沿父链查找视口需要 qobject_cast，因此保留 Q_OBJECT。
    Q_OBJECT

public:
    // 弹性内容使用 Viewport，静态内容使用 Content。
    enum class Fit { Content, Viewport };

    explicit ScrollViewport(QWidget* parent = nullptr);

    // 被滚控件：挂上来之后，本视口会给它（及其所有子控件）装滚轮过滤器
    void set_body(QWidget* body);
    QWidget* body() const { return body_; }

    void set_fit(Fit fit);
    Fit fit() const { return fit_; }

    // 设置内容最小高度，不使用控件请求高度代替。
    void set_min_body_height(int height);
    int min_body_height() const { return min_body_height_; }

    // 自带滚动的画布（如 VirtualList）：画布不移动，滚动条值通过回调交给画布。
    // 滚动范围仍按 min_body_height 计算，装得下时滚动条不占位。
    void set_self_scrolling_body(bool on);
    bool self_scrolling_body() const { return self_scrolling_; }
    // 条子值变化时的落点（`VirtualList` 由页面接到 `set_scroll_top`）
    void set_offset_delegate(std::function<void(int)> fn);

    QScrollBar* vbar() const { return vbar_; }
    QScrollBar* hbar() const { return hbar_; }

    // 判断滚动条是否实际可见：未隐藏、父链可见、已映射且尺寸大于 1。
    static bool bar_shown(const QScrollBar* bar);

    // 内容超过视口时才能滚动。
    bool can_scroll_vertical() const;
    bool can_scroll_horizontal() const;

    int offset_vertical() const;
    int offset_horizontal() const;

    // 同步内容尺寸并重新布局；尺寸或内容变化后调用。
    void sync_layout();

    // 从 target 沿父链查找第一个可滚控件，并处理滚轮事件；返回是否消费。
    static bool route_wheel(QWidget* target, QWheelEvent* event);

    // 公开测试入口：只计算路由决策，不改变滚动条或画布。
    struct WheelDecision {
        QWidget* owner = nullptr;   // 条子的主人：`ScrollViewport*` 或 `QAbstractScrollArea*`
        QScrollBar* bar = nullptr;  // 该滚的条子（`owner == nullptr` 时无意义）
        bool block = false;         // 滚动条被隐藏时吃掉事件，但不执行滚动
        bool handled() const { return owner != nullptr && bar != nullptr; }
    };
    // 路由规则：离事件目标最近的可滚控件获胜。
    // 原生滚动区可滚时由它自己处理；装得下时继续向外查找。
    static WheelDecision decide_wheel(QWidget* target, int delta_y, int delta_x);

    // 同一滚轮事件只允许一个认领者；0 表示没有事件身份。
    static bool claim_wheel(quint64 serial);
    static void reset_wheel_claims();

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void install_wheel_filter(QWidget* widget);
    void apply_fit();
    // 滚动条值变化时同步画布位置；普通视口和自带滚动画布共用这一入口。
    void sync_body_offset();

    QWidget* body_ = nullptr;
    QScrollBar* vbar_ = nullptr;
    QScrollBar* hbar_ = nullptr;
    Fit fit_ = Fit::Content;
    int min_body_height_ = 0;
    int body_w_ = 0;   // apply_fit 算出的"内容尺寸"（画布几何用它，别用视口尺寸覆盖）
    int body_h_ = 0;
    // 自带滚动的画布状态
    bool self_scrolling_ = false;
    bool offset_connected_ = false;           // 条子→画布 的那条连接只接一次
    int scroll_h_ = 0;                        // 条子量程用的"滚动高"（自带滚动时≠画布高）
    std::function<void(int)> offset_delegate_;
    bool need_v_ = false;  // 本轮算出来的"要不要条"（几何用它，**别用 isVisible()**）
    bool need_h_ = false;
    bool syncing_ = false;
};

}  // namespace xrkit::shell
