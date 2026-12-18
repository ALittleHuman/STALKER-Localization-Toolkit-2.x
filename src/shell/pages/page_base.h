#pragma once

#include <functional>
#include "../drop_zone.h"
// 页面基类：提供页面滚动视口、卡片、操作栏和页脚。
// 每页使用 ScrollViewport 包裹内容，最小高度由 page_min_h() 提供。
// 操作栏固定在视口外并贴底，窗口缩到最小高度时仍然可见。

#include "xrkit/engine/plugin/registry.h"

#include <QHash>
#include <QString>
#include <QWidget>

class QComboBox;
class QHBoxLayout;
class QLabel;
class QMenu;
class QPushButton;
class QResizeEvent;
class QVBoxLayout;

namespace xrkit::shell {

class ScrollViewport;

// 页面最小高度，使用函数以跟随缩放变化。
int page_min_h();

// UI 线程守卫：工作线程不得操作控件。
// UI 线程调用返回 true；其它线程记录违规并返回 false，调用方必须放弃操作。
bool ui_thread_guard(const char* what);
int ui_thread_violation_count();
QString ui_thread_last_violation();
void reset_ui_thread_violations();

// 宿主提供给页面的机制入口，页面只借用，不持有所有权。
struct PageServices {
    plugin::Registry* registry = nullptr;             // 插件注册表（context / option_entry / 解密闸门）
    std::function<void(const QString&)> log;          // 日志栏（Hub::log_line）
    std::function<void(const QString&)> set_status;   // 状态栏文字
    std::function<bool(const QString&)> switch_page;  // 按页 id 切页（导航请求）
};

class PageBase : public QWidget {
public:
    PageBase(const QString& page_id, const QString& title, QWidget* parent = nullptr);

    QString page_id() const { return page_id_; }
    QString page_title() const { return title_; }

    QVBoxLayout* outer_layout() const { return outer_; }
    // Fill 模式让内容填满视口；Fit 模式按内容高度布局。
    enum class ContentMode { Fill, Fit };
    void set_content_mode(ContentMode mode);
    ContentMode content_mode() const { return content_mode_; }
    // 插件页用：Fit 计算时优先用调用方给的内容高（插件包装层的 sizeHint 不可靠）。
    void set_content_height_override(int height);
    // Fit 模式在窗口不足时自动退回 Fill，保证操作栏可见。
    void apply_content_mode();
    QLabel* header() const { return header_; }
    // 页面副标题和内容卡片。
    QLabel* subtitle() const { return subtitle_; }
    // 标题与副标题合并在同一行
    QWidget* header_row() const { return header_row_; }
    QWidget* card() const { return card_; }
    void set_subtitle(const QString& text);

    // 页面通过回调向宿主日志栏写入内容，不使用元对象按名称调用。
    void set_log_sink(std::function<void(const QString&)> sink) { log_sink_ = std::move(sink); }
    void log_to_host(const QString& text) const { if (log_sink_) log_sink_(text); }

    // 页面创建后由宿主注入服务；需要更多机制的页面覆写此函数。
    virtual void attach_services(const PageServices& services);
    const PageServices& services() const { return services_; }
    ScrollViewport* viewport() const { return viewport_; }
    QWidget* body() const { return body_; }
    QVBoxLayout* body_layout() const { return body_layout_; }
    QWidget* action_bar() const { return action_bar_; }
    QHBoxLayout* action_layout() const { return action_layout_; }
    // 页脚：统计/任务进度/状态统一放这里，各页不再自己往 body 末尾塞。
    QWidget* footer() const { return footer_; }
    QVBoxLayout* footer_layout() const { return footer_layout_; }
    // 把“就绪/状态”标签移到操作栏同一行左侧：和右侧按钮同高，footer 不再被状态行撑高。
    void add_action_status(QWidget* widget);

    // 页内内容区视口，由基类创建，各页面只登记内容控件。
    ScrollViewport* make_inner_scroll(QWidget* content, const QString& object_name);
    ScrollViewport* inner_scroll() const { return inner_viewport_; }
    QWidget* inner_scroll_content() const { return inner_content_; }
    // 将内容控件声明的内容高度同步给页内视口。
    void sync_inner_scroll();

    // 往操作栏里加一个按钮（右对齐；操作栏贴底且不进视口）
    QPushButton* add_action(const QString& text);

    // 检查页面视口是否按 page_min_h() 设置了最小高度。
    bool minsize_ok() const;

    // 拖放区域登记簿，所有页面共用基类中的这一份。
    DropZones& drop_zones() { return drop_zones_; }
    const DropZones& drop_zones() const { return drop_zones_; }

    // 插件槽位在页面侧的入口：右键菜单和下拉条目的消费端都在页面。
    // 注册表由宿主注入，页面只借用。
    void set_plugin_registry(plugin::Registry* registry) { plugin_registry_ = registry; }
    plugin::Registry* plugin_registry() const { return plugin_registry_; }

    // 将本页的插件右键命令追加到菜单，顺序为原有项、分隔符、插件项。
    // 返回追加数量；没有插件项时不添加分隔符。
    // context 每次弹出时重新计算，回调通过 Registry::invoke 执行。
    int append_plugin_context_items(QMenu* menu, const plugin::Context& context);

    // 插件下拉登记到页面，按 area 保存控件并读取当前值。
    void set_plugin_option_combo(const QString& area, QComboBox* combo);
    QComboBox* plugin_option_combo(const QString& area) const;
    // 该 area 插件下拉的**当前值**（空串 = 这页没有该 area 的插件下拉）
    QString plugin_option_value(const QString& area) const;
    // 重渲染前销毁上一轮插件下拉，并清空登记表。
    void clear_plugin_option_combos();
    // 重渲染前销毁上一轮插件按钮，只处理 objectName 前缀为 plugin_ 的按钮。
    void clear_plugin_action_buttons();

    // ② 点页面空白 ⇒ 把输入框焦点收回页面（用户真机："点空白并不能取消，还是一闪一闪"）
    bool eventFilter(QObject* watched, QEvent* event) override;

protected:
    // 页面自己缓存的字体（标题/等宽等）必须在应用字体变化时重新套用，
    // 否则切主题/界面大小后这些控件仍停在旧值，看起来像“要重启才生效”。
    void changeEvent(QEvent* event) override;
    virtual void refresh_theme_fonts();
    // 拖放区域登记簿的唯一实例
    DropZones drop_zones_;

private:
    std::function<void(const QString&)> log_sink_;   // 宿主注入的日志回调
    PageServices services_;                          // 宿主交付的页面服务
    // 插件槽位在页面侧的两项登记
    plugin::Registry* plugin_registry_ = nullptr;          // Hub 注入（借用，不持有）
    QHash<QString, QComboBox*> plugin_option_combos_;      // area → 插件下拉（取值入口）
    QString page_id_;
    QString title_;
    QVBoxLayout* outer_ = nullptr;
    QLabel* header_ = nullptr;
    QWidget* header_row_ = nullptr;  // 标题与说明同一行（真机反馈：别叠薄行）
    QLabel* subtitle_ = nullptr;
    QWidget* card_ = nullptr;
    ScrollViewport* viewport_ = nullptr;
    // 页内第二层视口，可选，由 make_inner_scroll 创建
    ScrollViewport* inner_viewport_ = nullptr;
    QWidget* inner_content_ = nullptr;
    QWidget* body_ = nullptr;
    QVBoxLayout* body_outer_ = nullptr;
    ContentMode content_mode_ = ContentMode::Fill;
    bool applying_content_mode_ = false;
    int content_height_override_ = 0;
    void resizeEvent(QResizeEvent* event) override;
    QVBoxLayout* body_layout_ = nullptr;
    QWidget* action_bar_ = nullptr;
    QHBoxLayout* action_layout_ = nullptr;
    QWidget* footer_ = nullptr;
    QVBoxLayout* footer_layout_ = nullptr;
    QWidget* action_status_area_ = nullptr;
    QHBoxLayout* action_status_layout_ = nullptr;
};

}  // namespace xrkit::shell
