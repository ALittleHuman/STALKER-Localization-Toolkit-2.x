#pragma once

#include <functional>
#include "../drop_zone.h"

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

// 5.2：页最小高 = `px(430)`。**函数**，不是常量（缩放变了值就得变）。
int page_min_h();

bool ui_thread_guard(const char* what);
int ui_thread_violation_count();
QString ui_thread_last_violation();
void reset_ui_thread_violations();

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
    // Fill：内容/卡片吃满视口（有真实结果区的页：fs/xml/convert/video）；
    // Fit ：卡片按内容高，操作栏紧跟内容（无结果区的页：fontpack）。
    enum class ContentMode { Fill, Fit };
    void set_content_mode(ContentMode mode);
    ContentMode content_mode() const { return content_mode_; }
    // 插件页用：Fit 计算时优先用调用方给的内容高（插件包装层的 sizeHint 不可靠）。
    void set_content_height_override(int height);
    // Fit 是“窗口足够高时按内容高”：窗口压到内容放不下时自动退回 Fill，
    // 保证操作栏永远可见（原契约）。
    void apply_content_mode();
    QLabel* header() const { return header_; }
    QLabel* subtitle() const { return subtitle_; }
    QWidget* header_row() const { return header_row_; }
    QWidget* card() const { return card_; }
    void set_subtitle(const QString& text);

    void set_log_sink(std::function<void(const QString&)> sink) { log_sink_ = std::move(sink); }
    void log_to_host(const QString& text) const { if (log_sink_) log_sink_(text); }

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

    ScrollViewport* make_inner_scroll(QWidget* content, const QString& object_name);
    ScrollViewport* inner_scroll() const { return inner_viewport_; }
    QWidget* inner_scroll_content() const { return inner_content_; }
    // 内容件（VirtualList）行数变了 ⇒ 把它**自己说的内容高**同步给视口（能滚/装得下由它决定）。
    void sync_inner_scroll();

    // 往操作栏里加一个按钮（右对齐；操作栏贴底且不进视口）
    QPushButton* add_action(const QString& text);

    // 5.3 的判据：页自己的视口是否**真的**按 `page_min_h()` 设了 minsize
    //（自检用它做"忘了设就红"的断言，而不是自己抄一份期望值）
    bool minsize_ok() const;

    DropZones& drop_zones() { return drop_zones_; }
    const DropZones& drop_zones() const { return drop_zones_; }

    void set_plugin_registry(plugin::Registry* registry) { plugin_registry_ = registry; }
    plugin::Registry* plugin_registry() const { return plugin_registry_; }

    int append_plugin_context_items(QMenu* menu, const plugin::Context& context);

    void set_plugin_option_combo(const QString& area, QComboBox* combo);
    QComboBox* plugin_option_combo(const QString& area) const;
    // 该 area 插件下拉的**当前值**（空串 = 这页没有该 area 的插件下拉）
    QString plugin_option_value(const QString& area) const;
    void clear_plugin_option_combos();
    void clear_plugin_action_buttons();

    // ② 点页面空白 ⇒ 把输入框焦点收回页面（用户真机："点空白并不能取消，还是一闪一闪"）
    bool eventFilter(QObject* watched, QEvent* event) override;

protected:
    DropZones drop_zones_;

private:
    std::function<void(const QString&)> log_sink_;
    PageServices services_;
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
