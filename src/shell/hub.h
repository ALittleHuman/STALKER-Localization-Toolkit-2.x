#pragma once
// Hub 主窗口：管理页面、插件和日志。
// 本类不使用 Q_OBJECT 和 signals，回调使用 lambda，因此不需要 moc。

#include <QList>
#include <QMainWindow>
#include <functional>
#include <QHash>
#include <QString>

#include <atomic>
#include <cstddef>
#include <memory>

#include "page_host.h"
#include "xrkit/core/theme.h"
#include "xrkit/engine/plugin/py_host.h"
#include "xrkit/engine/plugin/registry.h"

#include <vector>

class QTabBar;
class QPushButton;
class QPlainTextEdit;
class QStackedWidget;
class QLabel;
class QCloseEvent;
class QMenu;
class QAction;

namespace xrkit::shell {

struct AppUpdateInfo;

class LogBox;

// 判断是否启动独立插件管理器并返回原因；返回空字符串表示不启动。
QString plugin_manager_launch_reason(bool previous_crashed, int plugin_errors,
                                     int auto_disabled);
class PageBase;

// 日志落盘目录：默认位于 exe 目录下的 logs。
// 这是进程级设置，自检可切换到临时目录。
QString hub_log_dir();
void set_hub_log_dir(const QString& dir);

class Hub : public QMainWindow {
public:
    // plugin_dir 为空时使用 exe 旁边的 plugins 目录。
    explicit Hub(QWidget* parent = nullptr, const QString& plugin_dir = QString());
    // 析构时撤销引擎侧的注册表引用，避免悬空指针。
    ~Hub() override;

    // 页面数量、标题和顺序查询
    int page_count() const;
    QString page_title(int index) const;
    QString page_id(int index) const;
    QString page_owner(int index) const;
    // 返回页面在注册表中声明的 kind；判断内置页使用此函数。
    PageKind page_kind(int index) const;

    // 页面注册表：内置页和插件页共用同一张表。
    PageRegistry& pages() { return pages_; }
    // 将注册表中可见的页增量同步到标签条和页栈，返回新建页数。
    int sync_pages();
    // 页 id → 当前下标（没有返回 -1）/ 按 id 切页（宿主给页与插件的"页面切换"机制）
    int page_index(const QString& id) const;
    bool switch_to_page(const QString& id);

    // 插件注册表和启动错误清单
    xrkit::plugin::Registry& registry() { return registry_; }
    const std::vector<xrkit::plugin::RegistrationError>& plugin_errors() const {
        return plugin_errors_;
    }
    // 插件提示文本，非空时写入日志和状态栏
    QString plugin_notice() const { return plugin_notice_; }
    // 全局联网开关（[network] enabled；关闭后所有联网检查/下载入口必须拒绝）。
    bool network_enabled() const;
    void set_network_enabled(bool enabled);
    // silent=true：启动时的一次自动检查；无更新/失败不弹窗。
    void check_updates(bool silent = false);
    // 启动时恢复未完成的下载 / 应用已下载更新；之后才触发自动检查。
    void start_update_recovery();
    // 因缺少依赖而自动禁用的插件数量
    int disabled_plugin_count() const { return static_cast<int>(disabled_plugins_.size()); }
    // 插件加载时是否安装了外壳的 api.ui 门面
    bool plugin_ui_installed() const { return plugin_ui_installed_; }
    // 渲染插件槽位，并记录渲染数量。
    void render_plugin_slots();
    // 添加插件注册的宿主菜单项，不修改原有菜单项。
    void render_host_menu_items();
    // 启动时处理 .xrkit_update：新插件加载成功 ⇒ commit，加载出错 ⇒ rollback。
    void recover_plugin_updates();
    int plugin_slots_rendered() const { return plugin_slots_rendered_; }
    int plugin_pages_added() const { return plugin_pages_added_; }

    QTabBar* page_tabs() const { return page_tabs_; }
    QStackedWidget* stack() const { return stack_; }
    // 切页（`--shot` 抓图与自检用；标签条与页栈由既有连接同步）
    void set_current_page(int index);
    // 探针用：拿到**真实的**页对象（页框架/视口/minheight 都从它上面量，不自报）
    PageBase* page_at(int index) const;
    QPlainTextEdit* log_view() const { return log_view_; }
    QPushButton* log_clear_button() const { return log_clear_; }
    QPushButton* log_keep_button() const { return log_keep_; }
    // 当前日志文件路径，空表示未挂载日志文件。
    QString log_file_path() const { return log_file_path_; }

    // 页面装配完成钩子，只发送通知，不等待也不改变产品行为。
    static void set_page_ready_hook(std::function<void(const QString&)> hook);

    // 显式切换日志文件：先关闭当前文件，再打开新文件并同步路径。
    void set_log_file(const QString& path);
    bool log_file_active() const;
    // 合并导出。失败 ⇒ **返回 false 且 `error` 非空**（零静默：写不出去必须说得出来）。
    // 最近一次导出失败的理由（空 = 没失败过）——供自检直接读
    LogBox* log_box() const { return log_box_; }
    // 顶部标签条导航与底部可折叠日志
    QPushButton* log_toggle() const { return log_toggle_; }
    QWidget* log_panel() const { return log_panel_; }
    QLabel* status_label() const { return status_label_; }
    QLabel* update_version_label() const { return update_version_label_; }

    // 改用回调：Hub 造页时把 log_line 接进来；本类不用 Q_OBJECT。
    // 写入一行日志，批量刷新由 LogBox 负责。
    void log_line(const QString& text);

    // 加载插件并显示注册期问题，空目录表示没有插件。
    void load_plugins(const QString& plugin_dir);

    // 应用主题和界面大小并立即保存；保存失败时报告问题但界面照常切换。
    void apply_theme_mode(xrkit::core::ThemeMode mode, QString* problem = nullptr);
    void apply_ui_size(double scale, QString* problem = nullptr);

private:
    // 将页面注册诊断写入日志和状态栏，取走后清空
    void drain_page_diagnostics();
    // 给页交付宿主机制（**唯一**一处：`PageBase::attach_services`）
    void attach_page_services(PageBase* page);
    void finish_update_check(const AppUpdateInfo& info, const QString& error, bool ok, bool silent);
    void begin_update_download(const AppUpdateInfo& info);
    void finish_update_download(bool ok, const QString& error);
    void show_update_progress(std::size_t bytes, std::size_t total);
    bool install_pending_update(bool prompt_restart);
    void sync_update_check_action(bool enabled);

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    QTabBar* page_tabs_ = nullptr;
    QStackedWidget* stack_ = nullptr;
    QPlainTextEdit* log_view_ = nullptr;
    LogBox* log_box_ = nullptr;
    QPushButton* log_clear_ = nullptr;
    QPushButton* log_keep_ = nullptr;
    bool owns_session_ = false;   // 本进程第一个 Hub 负责日志会话标记   // 「保留本次日志」（用户口径：也可手动留存）
    QPushButton* log_toggle_ = nullptr;
    QWidget* log_panel_ = nullptr;
    QLabel* status_label_ = nullptr;
    bool log_expanded_ = false;
    QString log_file_path_;      // 本次运行落盘的那个文件（见 log_file_path()）
    xrkit::plugin::Registry registry_;
    std::vector<xrkit::plugin::RegistrationError> plugin_errors_;
    QString plugin_notice_;
    bool plugin_ui_installed_ = false;
    bool update_check_inflight_ = false;
    bool update_download_inflight_ = false;
    bool update_closing_ = false;
    std::shared_ptr<std::atomic_bool> update_download_cancel_;
    QLabel* update_version_label_ = nullptr;
    QPushButton* update_cancel_button_ = nullptr;
    QAction* update_check_action_ = nullptr;
    QAction* update_toggle_action_ = nullptr;
    // 启动时被自动禁用的插件及其缺失依赖。
    std::vector<xrkit::plugin::PluginDisabledInfo> disabled_plugins_;
    void show_plugin_manager();
    // 启动独立插件管理器；force 为真时每次新开，否则一次启动最多一次。
    bool launch_plugin_manager(const QString& reason, bool force = false);
    QString plugin_manager_path() const;
    QString plugin_dir_;
    QMenu* help_menu_ = nullptr;
    QMenu* tools_menu_ = nullptr;
    QList<QAction*> plugin_host_actions_;
    QAction* network_action_ = nullptr;
    bool previous_crashed_ = false;
    bool plugin_manager_launched_ = false;
    int plugin_slots_rendered_ = 0;
    int plugin_pages_added_ = 0;   // 当前**可见**的插件页数（owner != kBuiltinPageOwner）
    // 三份数组保持同长同序，标签条、页栈和这里的下标一一对应。
    PageRegistry pages_;
    std::vector<QString> page_ids_;
    std::vector<QString> page_owners_;
    std::vector<QWidget*> page_widgets_;

    // 每页 builder 收到的根容器，供诊断对照使用。
    QHash<QString, QWidget*> page_builder_roots_;
};

}  // namespace xrkit::shell
