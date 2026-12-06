#pragma once
// 可分栏容器。
// 拖动时不修改几何，只绘制预览；松手后统一重排。
// 支持格子上限、最小尺寸、完全收起和重排去抖。

#include <QVector>
#include <QWidget>

class QPaintEvent;
class QResizeEvent;
class QTimerEvent;

namespace xrkit::shell {

class SplitPane : public QWidget {
    Q_OBJECT

public:
    enum class Orient { Horizontal, Vertical };

    explicit SplitPane(Orient orient, QWidget* parent = nullptr);

    int add_pane(QWidget* pane, int minsize);
    int pane_count() const { return static_cast<int>(sizes_.size()); }
    QWidget* pane(int index) const;
    int pane_size(int index) const;
    int minsize(int index) const;

    // 分隔条命中区宽度。
    int sash_hit() const;
    int sash_pos(int index) const;   // 第 index 条 sash 的当前位置（-1 = 没有）
    int sash_at(int pos) const;      // 命中测试：返回 sash 索引，没有则 -1

    // 拖动期间只更新预览，不改变几何。
    bool begin_drag(int pos);
    void update_drag(int pos);
    void end_drag(bool commit);      // commit=true ⇒ **松手一次重排**
    bool dragging() const { return dragging_; }
    int preview_pos() const { return preview_; }

    // 设置每格最大尺寸，size<=0 表示不限制；约束由容器重排时执行。
    void set_max_size(int index, int size);
    int maxsize(int index) const;

    // 收起 / 展开（4.2/4.3）
    void set_collapsed(int index, bool collapsed);
    bool is_collapsed(int index) const;

    // 2.5 去抖
    void set_clamp_debounce_ms(int ms);
    int clamp_debounce_ms() const { return debounce_ms_; }
    int clamp_count() const { return clamp_count_; }   // 自检用：合并后的 clamp 次数
    void request_clamp();                              // 触发一次（带去抖）的重排请求

protected:
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void timerEvent(QTimerEvent* event) override;

private:
    int axis_total() const;                 // 可分配空间（扣掉 sash 占位）
    void relayout();                        // 立即重排（几何落地）
    void clamp_now();                       // 让后面的 pane 先挨饿
    int sash_thickness() const;

    Orient orient_;
    QVector<QWidget*> panes_;
    QVector<int> mins_;        // 当前生效的最小值（收起时撤下）
    QVector<int> saved_mins_;  // 收起前的原最小值（4.2）
    QVector<int> maxs_;        // 每格上限（0 = 不限）
    QVector<bool> collapsed_;
    QVector<int> sizes_;       // 沿轴方向的尺寸
    bool dragging_ = false;
    int drag_sash_ = -1;
    int drag_grab_ = 0;   // P-760：按下点相对 sash 的偏移（否则松手会跳）
    int preview_ = -1;
    int debounce_ms_ = 120;
    int timer_id_ = 0;
    int clamp_count_ = 0;
};

}  // namespace xrkit::shell
