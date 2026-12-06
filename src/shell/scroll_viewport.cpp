#include "scroll_viewport.h"

#include "theme.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QChildEvent>
#include <QEvent>
#include <QResizeEvent>
#include <QScrollBar>
#include <QDateTime>
#include <QTimer>
#include <QWheelEvent>
#include <algorithm>
#include <QWidget>

namespace xrkit::shell {
namespace {

// 沿父链查找视口时的最大层数。
constexpr int kMaxParentHops = 60;
// 没有事件身份时使用的时间窗口。
constexpr qint64 kClaimWindowMs = 60;

quint64 g_last_serial = 0;
qint64 g_last_claim_ms = 0;

// 使用 QWheelEvent 实例地址作为事件身份。
quint64 serial_of(const QWheelEvent* event) {
    return static_cast<quint64>(reinterpret_cast<quintptr>(event));
}

}  // namespace

ScrollViewport::ScrollViewport(QWidget* parent) : QWidget(parent) {
    // 滚动条只能由本组件创建。
    vbar_ = new QScrollBar(Qt::Vertical, this);
    hbar_ = new QScrollBar(Qt::Horizontal, this);
    vbar_->setObjectName(QStringLiteral("viewport_vbar"));
    hbar_->setObjectName(QStringLiteral("viewport_hbar"));
    vbar_->hide();
    hbar_->hide();
    // 滚动条值变化时同步画布；自带滚动的画布由 offset delegate 接管。
    QObject::connect(vbar_, &QScrollBar::valueChanged, this, [this](int) { sync_body_offset(); });
    QObject::connect(hbar_, &QScrollBar::valueChanged, this, [this](int) { sync_body_offset(); });
}

void ScrollViewport::sync_body_offset() {
    if (self_scrolling_ || body_ == nullptr) return;   // 自带滚动的画布：几何＝视口，偏移它自己体现
    body_->move(-hbar_->value(), -vbar_->value());
}

void ScrollViewport::install_wheel_filter(QWidget* widget) {
    if (widget == nullptr) return;
    widget->installEventFilter(this);
    for (QObject* child : widget->children()) {
        if (auto* child_widget = qobject_cast<QWidget*>(child)) install_wheel_filter(child_widget);
    }
}

void ScrollViewport::set_body(QWidget* body) {
    if (body_ == body) return;
    body_ = body;
    if (body_ != nullptr) {
        body_->setParent(this);
        // 控件级拦：给 body 及其所有子控件装过滤器（1.1）
        install_wheel_filter(body_);
    }
    sync_layout();
}

void ScrollViewport::set_fit(Fit fit) {
    fit_ = fit;
    sync_layout();
}

void ScrollViewport::set_min_body_height(int height) {
    min_body_height_ = height > 0 ? height : 0;
    sync_layout();
}

// 设置画布是否自行处理滚动。
void ScrollViewport::set_self_scrolling_body(bool on) {
    if (self_scrolling_ == on) {
        sync_layout();
        return;
    }
    self_scrolling_ = on;
    if (on && !offset_connected_) {
        offset_connected_ = true;
        // 滚动条变化时通知画布，而不是由视口移动画布。
        QObject::connect(vbar_, &QScrollBar::valueChanged, this, [this](int value) {
            if (offset_delegate_) offset_delegate_(value);
        });
    }
    sync_layout();
}

void ScrollViewport::set_offset_delegate(std::function<void(int)> fn) {
    offset_delegate_ = std::move(fn);
    // 设置委托后立即同步一次当前偏移。
    if (self_scrolling_ && offset_delegate_) offset_delegate_(vbar_->value());
}

bool ScrollViewport::bar_shown(const QScrollBar* bar) {
    if (bar == nullptr) return false;
    // ① 不是显式隐藏（`isHidden()` = 自己或祖先被 hide）
    if (bar->isHidden()) return false;
    // ② 在自己的父链里可见（= 真的被加进了布局/层级，而不是"代码里不算滚动条"）
    if (!bar->isVisibleTo(bar->parentWidget())) return false;
    // ③ 已 mapped
    if (!bar->isVisible()) return false;
    // ④ 尺寸 > 1（被压成 0/1 px 的条子等于不存在）
    return bar->width() > 1 && bar->height() > 1;
}

bool ScrollViewport::can_scroll_vertical() const {
    return vbar_ != nullptr && vbar_->maximum() > vbar_->minimum();
}

bool ScrollViewport::can_scroll_horizontal() const {
    return hbar_ != nullptr && hbar_->maximum() > hbar_->minimum();
}

int ScrollViewport::offset_vertical() const { return vbar_ != nullptr ? vbar_->value() : 0; }
int ScrollViewport::offset_horizontal() const { return hbar_ != nullptr ? hbar_->value() : 0; }

void ScrollViewport::apply_fit() {
    if (body_ == nullptr) return;
    const int bar = px(12);
    const int bar_w = need_v_ ? bar : 0;
    const int bar_h = need_h_ ? bar : 0;

    // 内容请求尺寸：优先 sizeHint，无效时退回 minimumSizeHint。
    const auto request_size = [&]() {
        QSize hint = body_->sizeHint();
        const QSize min_hint = body_->minimumSizeHint();
        if (hint.width() <= 0) hint.setWidth(min_hint.width());
        if (hint.height() <= 0) hint.setHeight(min_hint.height());
        return hint;
    };

    // 计算两遍：滚动条显隐会改变可用视口尺寸。
    const auto compute = [&](int avail_w, int avail_h) {
        const QSize req = request_size();
        if (self_scrolling_) {
            // 自带滚动的画布高度等于视口高度，滚动范围单独使用 scroll_h_。
            body_h_ = avail_h;
            scroll_h_ = std::max(min_body_height_, avail_h);
        } else if (fit_ == Fit::Content) {
            // Content 模式：内容高取请求高、最小高和视口高中的最大值。
            body_h_ = std::max({req.height(), min_body_height_, avail_h});
            scroll_h_ = body_h_;
        } else {
            // Viewport 模式：内容高取最小高和视口高的最大值，不使用请求高。
            body_h_ = std::max(min_body_height_, avail_h);
            scroll_h_ = body_h_;
        }
        body_w_ = std::max(req.width(), avail_w);
    };

    const auto avail_w = [&](bool need_v) { return std::max(0, width() - (need_v ? bar : 0)); };
    const auto avail_h = [&](bool need_h) { return std::max(0, height() - (need_h ? bar : 0)); };

    compute(std::max(0, width() - bar_w), std::max(0, height() - bar_h));
    bool need_v = scroll_h_ > avail_h(false);
    bool need_h = body_w_ > avail_w(false);
    if (need_v || need_h) {
        compute(avail_w(need_v), avail_h(need_h));
        need_v = scroll_h_ > avail_h(need_h);
        need_h = body_w_ > avail_w(need_v);
    }
    body_w_ = std::max(body_w_, avail_w(need_v));
    // 自带滚动的画布高度不得超过可用视口高度。
    body_h_ = self_scrolling_ ? avail_h(need_h) : std::max(body_h_, avail_h(need_h));

    // 装得下时隐藏滚动条，否则显示。
    need_v_ = need_v;
    need_h_ = need_h;
    vbar_->setRange(0, need_v ? scroll_h_ - avail_h(need_h) : 0);
    vbar_->setPageStep(avail_h(need_h));
    vbar_->setSingleStep(px(24));
    hbar_->setRange(0, need_h ? body_w_ - avail_w(need_v) : 0);
    hbar_->setPageStep(avail_w(need_v));
    hbar_->setSingleStep(px(24));
    if (!need_v) vbar_->setValue(0);
    if (!need_h) hbar_->setValue(0);
    vbar_->setVisible(need_v);
    hbar_->setVisible(need_h);
}

void ScrollViewport::sync_layout() {
    if (syncing_) return;  // 防重入（几何变化会再触发 resizeEvent）
    syncing_ = true;
    apply_fit();

    // 显式重排：摆放滚动条和画布。
    // 使用本轮计算的 need_v_/need_h_，不能使用 isVisible()，因为父窗口未显示时它恒为假。
    const int bar = px(12);
    const int vw = need_v_ ? bar : 0;
    const int hh = need_h_ ? bar : 0;
    const int view_w = std::max(0, width() - vw);
    const int view_h = std::max(0, height() - hh);
    if (body_ != nullptr) {
        if (self_scrolling_) {
            // 自带滚动的画布不移动，偏移由 offset delegate 处理。
            body_->setGeometry(0, 0, view_w, view_h);
        } else {
            // 画布位置 = 负偏移（等价 Tk 里 canvas 的滑动）
            body_->setGeometry(-hbar_->value(), -vbar_->value(), body_w_, body_h_);
        }
    }
    vbar_->setGeometry(view_w, 0, vw, view_h);
    hbar_->setGeometry(0, view_h, view_w, hh);
    syncing_ = false;
}

void ScrollViewport::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    sync_layout();
}

bool ScrollViewport::claim_wheel(quint64 serial) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // 事件身份使用 QWheelEvent 地址，但 Qt 可能复用地址。
    // 因此认领只在当前事件派发内有效，下一次事件循环前清除。
    if (serial != 0) {
        if (g_last_serial == serial) return false;  // 同一事件的重复认领（同一次派发内）
        g_last_serial = serial;
        g_last_claim_ms = now;
        QTimer::singleShot(0, [] { g_last_serial = 0; });  // 下次事件循环前失效
        return true;
    }
    if (now - g_last_claim_ms < kClaimWindowMs) return false;  // 没有身份信息：退回时间窗（1.3）
    g_last_claim_ms = now;
    return true;
}

void ScrollViewport::reset_wheel_claims() {
    g_last_serial = 0;
    g_last_claim_ms = 0;
}

ScrollViewport::WheelDecision ScrollViewport::decide_wheel(QWidget* target, int dy, int dx) {
    WheelDecision out;
    if (target == nullptr || (dy == 0 && dx == 0)) return out;

    // 沿父链从近到远查找第一个可滚控件，ScrollViewport 和原生滚动区一并比较。
    // 装得下的控件不拦截，继续向外查找。
    QWidget* widget = target;
    for (int hop = 0; widget != nullptr && hop <= kMaxParentHops; ++hop) {
        // ① 本组件的滚动视口
        if (auto* viewport = qobject_cast<ScrollViewport*>(widget)) {
            const bool can_v = (dy != 0) && viewport->can_scroll_vertical();
            const bool can_h = (dx != 0) && viewport->can_scroll_horizontal();
            if (can_v || can_h) {
                out.owner = viewport;
                out.bar = can_v ? viewport->vbar() : viewport->hbar();
                return out;   // 可滚动时由该视口处理
            }
            widget = widget->parentWidget();   // 装得下时继续向外查找
            continue;
        }
        // ② 原生滚动区（QPlainTextEdit / QTreeWidget / QListView …）
        if (auto* area = qobject_cast<QAbstractScrollArea*>(widget)) {
            QScrollBar* bar = (dy != 0) ? area->verticalScrollBar() : area->horizontalScrollBar();
            // 判断依据是能否滚动，而不是滚动条是否可见：
            // 装得下时继续向外；可滚但滚动条隐藏时吃掉事件但不滚动；
            // 可滚且滚动条可见时由该控件自己滚动。
            const bool can_scroll = bar != nullptr && bar->maximum() > bar->minimum();
            if (can_scroll) {
                out.owner = area;
                out.bar = bar;
                out.block = !bar_shown(bar);
                return out;
            }
            // 装得下时不拦截，继续向外查找
        }
        widget = widget->parentWidget();
    }
    return out;   // 没有可滚控件时把事件交给默认处理
}

bool ScrollViewport::route_wheel(QWidget* target, QWheelEvent* event) {
    if (target == nullptr || event == nullptr) return false;
    const int dy = event->angleDelta().y();
    const int dx = event->angleDelta().x();
    if (dy == 0 && dx == 0) return false;

    const WheelDecision decision = decide_wheel(target, dy, dx);
    if (!decision.handled()) return false;
    if (decision.block) {
        event->accept();
        return true;   // 藏条子但确实能滚：吃事件，挡自滚（1.1 控件级拦）
    }

    QScrollBar* bar = decision.bar;
    const int amount = (dy != 0) ? dy : dx;
    const int step = amount > 0 ? -1 : 1;
    const int before = bar->value();

    if (auto* viewport = qobject_cast<ScrollViewport*>(decision.owner)) {
        const int delta = px(24) * 3 * step;   // 一格滚动 3 行
        bar->setValue(before + delta);
        // 1.4：声明在**确认能滚之后**；被抢先就撤销自己刚才的滚动
        if (bar->value() != before && !claim_wheel(serial_of(event))) {
            bar->setValue(before);
            return true;   // 事件已被（别人）消费掉，别再往上滚
        }
        if (bar->value() != before) {
            // 滚动了 ⇒ 同步画布位置（**唯一一份**实现：条子 valueChanged 也走它）
            viewport->sync_body_offset();
        }
        event->accept();
        return true;
    }

    // 原生滚动区使用自己的 singleStep 作为步进，滚到边界也吃掉事件。
    const int unit = bar->singleStep() > 0 ? bar->singleStep() : 1;
    bar->setValue(before + unit * 3 * step);
    event->accept();
    return true;
}

bool ScrollViewport::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::ChildAdded) {
        // 新加进来的子控件也要被"控件级拦"覆盖（否则运行期加进去的 Text 会自己滚）
        auto* child_event = static_cast<QChildEvent*>(event);
        if (auto* child_widget = qobject_cast<QWidget*>(child_event->child())) {
            if (child_widget != vbar_ && child_widget != hbar_) {
                install_wheel_filter(child_widget);
            }
        }
        return false;
    }
    if (event->type() == QEvent::Wheel) {
        auto* wheel = static_cast<QWheelEvent*>(event);
        QWidget* target = qobject_cast<QWidget*>(watched);
        if (target == nullptr) target = this;
        if (route_wheel(target, wheel)) return true;  // 消费掉：别让 Tk/Qt 的默认绑定再滚一次
    }
    return QWidget::eventFilter(watched, event);
}

}  // namespace xrkit::shell
