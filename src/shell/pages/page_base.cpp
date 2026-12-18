#include "page_base.h"

#include "../plugin_context_menu.h"

#include "xrkit/core/theme.h"
#include "xrkit/core/log.h"

#include "../scroll_viewport.h"

#include <QEvent>
#include <QFont>
#include <QApplication>
#include <QHBoxLayout>
#include <QFrame>
#include <QLabel>
#include <QTimer>
#include <QAction>
#include <QComboBox>
#include <QCoreApplication>
#include <QMenu>
#include <QPushButton>
#include <QThread>
#include <QVBoxLayout>

#include <algorithm>
#include <mutex>

namespace xrkit::shell {

// 430 是按 96 DPI 设计的高度，通过 px() 跟随缩放。
int page_min_h() { return xrkit::core::px(430); }

// UI 线程守卫只记录并拒绝，不代替调用方做决定。
// 返回 false 时调用方必须停止操作控件。
namespace {
std::mutex g_ui_guard_mutex;
QString g_ui_guard_last;
int g_ui_guard_count = 0;
}  // namespace

bool ui_thread_guard(const char* what) {
    QCoreApplication* app = QCoreApplication::instance();
    // 没有 QCoreApplication 时不存在 UI 线程概念，直接放行。
    if (app == nullptr || QThread::currentThread() == app->thread()) return true;
    const QString entry = QString::fromLatin1(what == nullptr ? "(未命名)" : what);
    {
        std::lock_guard<std::mutex> lock(g_ui_guard_mutex);
        g_ui_guard_last = entry;
        ++g_ui_guard_count;
    }
    // 零静默：拒绝这件事必须看得见（宿主日志栏 + 自检可断言）。
    xrkit::core::log(xrkit::core::Level::Warn,
                     "13.2 线程纪律：在工作线程里调用「" + entry.toStdString() +
                         "」（会碰控件的那条路）—— 已拒绝并记账");
    return false;
}

int ui_thread_violation_count() {
    std::lock_guard<std::mutex> lock(g_ui_guard_mutex);
    return g_ui_guard_count;
}

QString ui_thread_last_violation() {
    std::lock_guard<std::mutex> lock(g_ui_guard_mutex);
    return g_ui_guard_last;
}

void reset_ui_thread_violations() {
    std::lock_guard<std::mutex> lock(g_ui_guard_mutex);
    g_ui_guard_count = 0;
    g_ui_guard_last.clear();
}

PageBase::PageBase(const QString& page_id, const QString& title, QWidget* parent)
    : QWidget(parent), page_id_(page_id), title_(title) {
    setObjectName(QStringLiteral("page_") + page_id);
    setProperty("page_root", true);   // QSS：所有页根同一层 surface2，不再各写一份
    // 页面接受点击焦点，并在空白容器上安装事件过滤器收回焦点。
    // 点击不接收焦点的子控件时，Qt 不会自动转移焦点，因此需要显式处理。
    setFocusPolicy(Qt::ClickFocus);

    outer_ = new QVBoxLayout(this);
    // 边距和间距统一经过 px()，不再额外乘 devicePixelRatio。
    outer_->setContentsMargins(xrkit::core::px(12), xrkit::core::px(10), xrkit::core::px(12),
                               xrkit::core::px(10));
    outer_->setSpacing(xrkit::core::px(10));

    header_ = new QLabel(title_, this);
    header_->setObjectName(QStringLiteral("page_header"));
    refresh_theme_fonts();

    // 副标题：次要色、比正文略小（QSS 里 #page_subtitle 定色）
    subtitle_ = new QLabel(this);
    subtitle_->setObjectName(QStringLiteral("page_subtitle"));
    subtitle_->setWordWrap(true);
    subtitle_->setVisible(false);  // 没设文案就不占位

    // ── 5.1：每页**自己**套一层视口。fit=content（静态内容，条子由本视口造），
    //    minsize_y = page_min_h()（5.2/5.3 的具名 setter）。
    viewport_ = new ScrollViewport(this);
    viewport_->setObjectName(QStringLiteral("page_viewport"));
    viewport_->set_fit(ScrollViewport::Fit::Content);
    viewport_->set_min_body_height(page_min_h());

    body_ = new QWidget;
    body_->setObjectName(QStringLiteral("page_body"));
    // 内容区放入卡片，页面继续向 body_layout() 添加控件即可。
    card_ = new QFrame(body_);
    card_->setObjectName(QStringLiteral("card"));
    body_layout_ = new QVBoxLayout(card_);
    body_layout_->setContentsMargins(xrkit::core::px(12), xrkit::core::px(12),
                                     xrkit::core::px(12), xrkit::core::px(12));
    body_layout_->setSpacing(xrkit::core::px(6));
    auto* body_outer = new QVBoxLayout(body_);
    body_outer_ = body_outer;
    body_outer->setContentsMargins(0, 0, 0, 0);
    body_outer->addWidget(card_);
    viewport_->set_body(body_);

    // 操作栏是页面的直接子控件，位于视口外并贴底，不随内容滚动。
    action_bar_ = new QWidget(this);
    action_bar_->setObjectName(QStringLiteral("page_actions"));
    action_layout_ = new QHBoxLayout(action_bar_);
    action_layout_->setContentsMargins(0, 0, 0, 0);
    action_layout_->setSpacing(xrkit::core::px(6));
    action_layout_->addStretch(1);  // 按钮右对齐

    // 标题和副标题放在同一行，标题在左，副标题在右。
    header_row_ = new QWidget(this);
    header_row_->setObjectName(QStringLiteral("page_header_row"));
    auto* header_row_layout = new QHBoxLayout(header_row_);
    header_row_layout->setContentsMargins(0, 0, 0, 0);
    header_row_layout->setSpacing(xrkit::core::px(8));
    header_row_layout->addWidget(header_, 0);
    header_row_layout->addStretch(1);
    header_row_layout->addWidget(subtitle_, 0, Qt::AlignVCenter | Qt::AlignRight);
    outer_->addWidget(header_row_, 0);
    outer_->addWidget(viewport_, 1);  // Fill 模式下吃剩余空间
    footer_ = new QWidget(this);
    footer_->setObjectName(QStringLiteral("page_footer"));
    footer_->setAutoFillBackground(false);
    footer_->setStyleSheet(QStringLiteral("background: transparent;"));
    footer_layout_ = new QVBoxLayout(footer_);
    footer_layout_->setContentsMargins(0, 0, 0, 0);
    footer_layout_->setSpacing(xrkit::core::px(4));
    footer_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    outer_->addWidget(footer_, 0);
    outer_->addWidget(action_bar_, 0);
    // Fit 模式下用它把剩余空间推到页面底部（操作栏紧跟内容）。
    outer_->addStretch(1);
    outer_->setStretch(outer_->count() - 1, 0);

    // 在空白容器上安装事件过滤器，点击时收回焦点。
    // 输入控件自己接收事件，不会误触发这里。
    for (QWidget* blank : {static_cast<QWidget*>(header_row_), card_, body_, action_bar_,
                           static_cast<QWidget*>(viewport_)}) {
        if (blank != nullptr) blank->installEventFilter(this);
    }
}

bool PageBase::eventFilter(QObject* watched, QEvent* event) {
    // 点击空白时收回焦点，事件继续冒泡。
    if (event != nullptr && event->type() == QEvent::MouseButtonPress) {
        setFocus(Qt::MouseFocusReason);
    }
    return QWidget::eventFilter(watched, event);
}

void PageBase::set_content_mode(ContentMode mode) {
    content_mode_ = mode;
    apply_content_mode();
}

void PageBase::set_content_height_override(int height) {
    content_height_override_ = height > 0 ? height : 0;
}

void PageBase::apply_content_mode() {
    if (applying_content_mode_ || body_outer_ == nullptr || outer_ == nullptr ||
        card_ == nullptr || viewport_ == nullptr) {
        return;
    }
    applying_content_mode_ = true;

    bool fill = content_mode_ == ContentMode::Fill;
    int content_h = content_height_override_ > 0 ? content_height_override_
                                                  : card_->sizeHint().height();
    if (!fill) {
        // Fit 只在“窗口足够高、内容放得下”时生效；否则退回 Fill，保证操作栏可见。
        const int chrome = (header_row_ != nullptr ? header_row_->sizeHint().height() : 0) +
                           (action_bar_ != nullptr ? action_bar_->sizeHint().height() : 0) +
                           xrkit::core::px(10) * 2 + xrkit::core::px(10) * 2;
        fill = height() - chrome < content_h;
    }

    const int card_index = body_outer_->indexOf(card_);
    if (card_index >= 0) body_outer_->setStretch(card_index, fill ? 1 : 0);

    if (outer_->count() >= 4) {
        const int tail = outer_->count() - 1;
        outer_->setStretch(1, fill ? 1 : 0);
        outer_->setStretch(tail, fill ? 0 : 1);
    }
    viewport_->set_fit(ScrollViewport::Fit::Content);
    viewport_->setSizePolicy(QSizePolicy::Expanding,
                             fill ? QSizePolicy::Expanding : QSizePolicy::Preferred);
    // Fill：视口可缩可胀；Fit：视口按内容高，操作栏紧跟内容。
    viewport_->setMinimumHeight(fill ? 0 : content_h);
    viewport_->setMaximumHeight(fill ? QWIDGETSIZE_MAX : content_h);

    outer_->activate();
    if (viewport_->layout() != nullptr) viewport_->layout()->activate();
    applying_content_mode_ = false;
}

void PageBase::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (content_mode_ == ContentMode::Fit) {
        // 用排队调用避免在 resize 过程中改布局造成递归。
        QTimer::singleShot(0, this, [this] { apply_content_mode(); });
    }
}

void PageBase::add_action_status(QWidget* widget) {
    if (widget == nullptr || action_layout_ == nullptr) return;
    if (action_status_area_ == nullptr) {
        action_status_area_ = new QWidget(this);
        action_status_area_->setObjectName(QStringLiteral("page_action_status"));
        action_status_area_->setAutoFillBackground(false);
        action_status_area_->setStyleSheet(QStringLiteral("background: transparent;"));
        action_status_layout_ = new QHBoxLayout(action_status_area_);
        action_status_layout_->setContentsMargins(0, 0, 0, 0);
        action_status_layout_->setSpacing(xrkit::core::px(8));
        action_layout_->insertWidget(0, action_status_area_, 1);
    }
    widget->setParent(action_status_area_);
    widget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    widget->show();
    action_status_layout_->addWidget(widget, 1);
}

void PageBase::set_subtitle(const QString& text) {
    if (subtitle_ == nullptr) return;
    subtitle_->setText(text);
    subtitle_->setVisible(!text.isEmpty());
}

// 宿主向页面交付机制的唯一入口
// 默认只保存注册表和日志回调，其它机制由覆写者按需使用。
void PageBase::attach_services(const PageServices& services) {
    services_ = services;
    if (services.registry != nullptr) plugin_registry_ = services.registry;
    if (services.log) log_sink_ = services.log;
}

// 创建页内内容区的第二层视口，统一处理 fit 和最小高度。
// 页面负责提供内容控件，并在内容变化时调用 sync_inner_scroll。
ScrollViewport* PageBase::make_inner_scroll(QWidget* content, const QString& object_name) {
    if (content == nullptr) return nullptr;
    if (inner_viewport_ != nullptr) return inner_viewport_;   // 一页只造一层（幂等）
    inner_viewport_ = new ScrollViewport(this);
    inner_viewport_->setObjectName(object_name);
    inner_viewport_->set_fit(ScrollViewport::Fit::Content);
    // 先设置内容控件的父对象，再交给视口接管。
    content->setParent(inner_viewport_);
    inner_viewport_->set_body(content);
    inner_content_ = content;
    // 与页视口同一套"点空白收焦点"口径（否则点结果区空白会留焦点在输入框里闪）
    inner_viewport_->installEventFilter(this);
    sync_inner_scroll();
    return inner_viewport_;
}

void PageBase::sync_inner_scroll() {
    if (inner_viewport_ == nullptr || inner_content_ == nullptr) return;
    // 内容高度由内容控件通过 xrkit_content_height 提供，否则使用 sizeHint。
    int content_h = inner_content_->property("xrkit_content_height").toInt();
    if (content_h <= 0) content_h = inner_content_->sizeHint().height();
    if (content_h > 0) inner_viewport_->set_min_body_height(content_h);
    inner_viewport_->sync_layout();
}

QPushButton* PageBase::add_action(const QString& text) {    auto* button = new QPushButton(text, action_bar_);
    button->setObjectName(QStringLiteral("action_") + text);
    // stretch 位于 index 0，按钮必须追加到它之后才能右对齐。
    action_layout_->addWidget(button);
    return button;
}

bool PageBase::minsize_ok() const {
    return viewport_ != nullptr && viewport_->min_body_height() == page_min_h() &&
           viewport_->min_body_height() > 0;
}

// 插件槽位在页面侧的消费端：右键菜单和插件下拉取值，统一放在基类。

int PageBase::append_plugin_context_items(QMenu* menu, const plugin::Context& context) {
    // 实际追加逻辑在 plugin_context_menu.cpp，这里只转发。
    return append_registry_context_items(menu, plugin_registry_, page_id_.toStdString(), context,
                                         this);
}

// 销毁上一轮插件下拉：先从布局移除，再 deleteLater，最后清空登记表。
void PageBase::clear_plugin_option_combos() {
    for (QComboBox* combo : plugin_option_combos_) {
        if (combo == nullptr) continue;
        if (QWidget* parent = combo->parentWidget()) {
            if (QLayout* lay = parent->layout()) lay->removeWidget(combo);
        }
        combo->setParent(nullptr);
        combo->deleteLater();
    }
    plugin_option_combos_.clear();
}

// 销毁上一轮插件按钮，只处理 objectName 前缀为 plugin_ 的控件。
void PageBase::clear_plugin_action_buttons() {
    QWidget* bar = action_bar();
    if (bar == nullptr) return;
    const QList<QPushButton*> buttons = bar->findChildren<QPushButton*>();
    for (QPushButton* button : buttons) {
        if (button == nullptr) continue;
        if (!button->objectName().startsWith(QStringLiteral("plugin_"))) continue;
        if (QLayout* lay = bar->layout()) lay->removeWidget(button);
        button->setParent(nullptr);
        button->deleteLater();
    }
}

void PageBase::set_plugin_option_combo(const QString& area, QComboBox* combo) {
    plugin_option_combos_.insert(area, combo);
}

QComboBox* PageBase::plugin_option_combo(const QString& area) const {
    return plugin_option_combos_.value(area, nullptr);
}

QString PageBase::plugin_option_value(const QString& area) const {
    QComboBox* combo = plugin_option_combos_.value(area, nullptr);
    return combo != nullptr ? combo->currentText() : QString();
}

void PageBase::refresh_theme_fonts() {
    if (header_ == nullptr) return;
    QFont header_font = QApplication::font();
    if (header_font.pointSizeF() > 0.0) {
        header_font.setPointSizeF(header_font.pointSizeF() + 3.0);
    } else {
        header_font.setPixelSize(std::max(1, header_font.pixelSize() + 4));
    }
    header_font.setBold(true);
    header_->setFont(header_font);
}

void PageBase::changeEvent(QEvent* event) {
    if (event != nullptr && event->type() == QEvent::ApplicationFontChange) {
        refresh_theme_fonts();
    }
    QWidget::changeEvent(event);
}

}  // namespace xrkit::shell
