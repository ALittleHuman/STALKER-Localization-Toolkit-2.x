#pragma once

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

// 决定是否唤起独立插件管理器，并返回原因；空字符串表示不唤起。
QString plugin_manager_launch_reason(bool previous_crashed, int plugin_errors,
                                     int auto_disabled);
class PageBase;


// Hub 只负责容器、注册表和机制提供，不包含具体页面业务。
// 页面清单位于 pages/page_factory.cpp，页面通过 PageBase::attach_services() 获取服务。

// 日志落盘目录，默认为程序目录下的 logs/。
// 这是进程级设置，自检可以改为临时目录。
QString hub_log_dir();
void set_hub_log_dir(const QString& dir);

class Hub : public QMainWindow {
public:
    // `plugin_dir` 为空 ⇒ 用 exe 旁边的 `plugins/`；自检可以指定临时目录
    explicit Hub(QWidget* parent = nullptr, const QString& plugin_dir = QString());
    // 析构时收回引擎读入口使用的注册表指针，避免悬空。
    ~Hub() override;

    // 探针/自检用：核对**真实**创建的页面数、标题与顺序
    int page_count() const;
    QString page_title(int index) const;
    QString page_id(int index) const;
    QString page_owner(int index) const;
    // 页面身份由注册表显式声明的 kind 决定；判断内置页不要比较 owner 字符串。
    PageKind page_kind(int index) const;

    // 页注册表：内置页和插件页使用同一条注册路径。
    PageRegistry& pages() { return pages_; }
    // 把注册表里**可见的**页同步进标签条/页栈。**增量**：已建页**不重建**
    //（页内状态不丢：只有"缺的补、多余的摘、顺序不对的搬"）。返回本次**新建**的页数。
    int sync_pages();
    // 页 id → 当前下标（没有返回 -1）/ 按 id 切页（宿主给页与插件的"页面切换"机制）
    int page_index(const QString& id) const;
    bool switch_to_page(const QString& id);

    // 插件：注册表 + 启动时的错误清单（⑫12.4：非法寻址要**在 Hub 启动时可见**）
    xrkit::plugin::Registry& registry() { return registry_; }
    const std::vector<xrkit::plugin::RegistrationError>& plugin_errors() const {
        return plugin_errors_;
    }
    // 启动时的插件提示（读几行、非空说明有插件问题）——Hub 会把它打日志 + 写状态栏
    QString plugin_notice() const { return plugin_notice_; }
    // 全局联网开关（[network] enabled；关闭后所有联网检查/下载入口必须拒绝）。
    bool network_enabled() const;
    void set_network_enabled(bool enabled);
    // silent=true：启动时的一次自动检查；无更新/失败不弹窗。
    void check_updates(bool silent = false);
    // 启动时恢复未完成的下载 / 应用已下载更新；之后才触发自动检查。
    void start_update_recovery();
    // 启动时因缺少前置而被自动禁用的插件数。
    int disabled_plugin_count() const { return static_cast<int>(disabled_plugins_.size()); }
    // 探针：加载插件时是否把外壳的 `api.ui`（Qt 16 方法）装上了
    bool plugin_ui_installed() const { return plugin_ui_installed_; }
    // ⑫12.4/12.1：把插件槽位**渲染出来**（工具栏菜单项先做）——
    // 注册成功但没人渲染 = FAIL，所以这一步也要有计数判据
    void render_plugin_slots();
    // 插件注册的宿主菜单项（host="main", location="help"/"tools"）；只新增，不改原版项。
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
    // 导出：把内存日志和落盘详细日志合并为一份日志文件。
    // 本次运行 `core::set_log_file` 挂上的那个文件（空 = 没挂上 ⇒ 日志没有文件可查）
    QString log_file_path() const { return log_file_path_; }

    // 页面装配完成钩子。使用静态存储，因为页面在 Hub 构造期间就已创建。
    static void set_page_ready_hook(std::function<void(const QString&)> hook);

    // 显式切换日志文件：先关闭旧文件，再打开新文件，并同步查询路径。
    void set_log_file(const QString& path);
    bool log_file_active() const;
    // 合并导出。失败 ⇒ **返回 false 且 `error` 非空**（零静默：写不出去必须说得出来）。
    // 最近一次导出失败的理由（空 = 没失败过）——供自检直接读
    LogBox* log_box() const { return log_box_; }
    // 导航使用顶部标签条，日志使用底部可折叠抽屉。
    QPushButton* log_toggle() const { return log_toggle_; }
    QWidget* log_panel() const { return log_panel_; }
    QLabel* status_label() const { return status_label_; }
    QLabel* update_version_label() const { return update_version_label_; }

    void log_line(const QString& text);

    // ⑫12.4：加载插件并把注册期问题显示出来（构造末尾调一次；空目录＝没有插件）
    void load_plugins(const QString& plugin_dir);

    // 主题和界面大小修改后立即保存。
    // 保存失败时通过 problem 返回原因并写日志，界面仍然切换。
    void apply_theme_mode(xrkit::core::ThemeMode mode, QString* problem = nullptr);
    void apply_ui_size(double scale, QString* problem = nullptr);

private:
    // 页注册诊断（被拒 / 替换声明）→ 日志栏 + 状态栏（零静默；取走即清空）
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
    bool owns_session_ = false;   // 本进程第一个 Hub 负责日志会话标记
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
    // 启动时缺少前置而被禁用的插件；启动完成后在插件管理器中统一说明。
    std::vector<xrkit::plugin::PluginDisabledInfo> disabled_plugins_;
    void show_plugin_manager();
    // 独立插件管理器进程。force=true 时每次新开；否则一次启动最多一次。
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
    int plugin_pages_added_ = 0;   // 当前可见的插件页数
    // 三份数组同长同序：标签条下标、页栈下标和这里的下标必须一致。
    PageRegistry pages_;
    std::vector<QString> page_ids_;
    std::vector<QString> page_owners_;
    std::vector<QWidget*> page_widgets_;

    // 每页 builder 收到的根容器，用于诊断；
    // 不要用 stack()->widget(idx) 比较，插件页会被额外包装。
    QHash<QString, QWidget*> page_builder_roots_;
};

}  // namespace xrkit::shell
