#include "hub.h"
#include "i18n.h"
#include "release_page.h"

#include "log_box.h"
#include "plugin_ui.h"
#include "scroll_viewport.h"
#include "pages/page_base.h"
#include "pages/page_factory.h"
#include "host_update.h"

#include "xrkit/core/path.h"
#include "xrkit/core/theme.h"
#include "xrkit/core/log.h"
#include "xrkit/core/version.h"
#include "xrkit/core/plugin_update.h"
#include "xrkit/core/http.h"
#include "xrkit/engine/plugin/loader.h"
#include "xrkit/engine/plugin/host_facade.h"
#include "xrkit/engine/plugin/widget_facade.h"
#include "xrkit/engine/xml/compare.h"
#include "theme.h"

#include <exception>
#include <string>
#include <thread>

#include <QApplication>
#include <QDirIterator>
#include <QCryptographicHash>
#include <QCoreApplication>
#include <QMessageBox>
#include <QProcess>
#include <QRegularExpression>
#include <QThread>
#include <QDateTime>
#include <QDir>
#include <QDockWidget>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGroupBox>
#include <QProcess>
#include <QTimer>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QTabBar>
#include <QClipboard>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QAction>
#include <QMenu>
#include <QUrl>
#include <QMenuBar>
#include <QPushButton>
#include <QStringConverter>
#include <QTextStream>
#include <QComboBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QCloseEvent>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QWidget>

namespace plugin = xrkit::plugin;
namespace xml = xrkit::engine::xml;

namespace xrkit::shell {
namespace {

QString join_reasons(const QStringList& reasons) {
    return reasons.join(QStringLiteral("\n"));
}

}  // namespace

QString plugin_manager_launch_reason(bool previous_crashed, int plugin_errors,
                                     int auto_disabled) {
    QStringList reasons;
    if (previous_crashed) reasons << xrkit::shell::tr_zh("上次未正常退出（可能由插件导致）");
    if (plugin_errors > 0) {
        reasons << xrkit::shell::tr_zh("插件加载失败：%1 个（详见日志）").arg(plugin_errors);
    }
    if (auto_disabled > 0) {
        reasons << xrkit::shell::tr_zh("缺前置被自动禁用：%1 个").arg(auto_disabled);
    }
    return join_reasons(reasons);
}
namespace {

}  // namespace

void trace_page_event(const std::string& kind, const std::string& detail) {
    static const bool enabled = qEnvironmentVariableIsSet("XRKIT_PAGE_TRACE") &&
                                qEnvironmentVariable("XRKIT_PAGE_TRACE") == QStringLiteral("1");
    if (!enabled) return;
        append_shell_page_trace(xrkit::plugin::current_page_id(), kind, detail);
}

namespace {

void trace_page_build(const QString& page_id, const QString& event) {
        append_shell_page_trace(page_id.toStdString(), event.toStdString(), std::string());
}

QWidget* make_placeholder(const PageSpec& spec) {
    auto* widget = new QWidget;
    auto* layout = new QVBoxLayout(widget);
    auto* title = new QLabel(spec.title);
    QFont font = title->font();
    font.setPointSizeF(font.pointSizeF() + 3.0);
    font.setBold(true);
    title->setFont(font);
    auto* note = new QLabel(xrkit::shell::tr_zh("本页尚未接入"));
    note->setObjectName(QStringLiteral("page_placeholder_note"));
    note->setWordWrap(true);
    layout->addWidget(title);
    layout->addWidget(note);
    layout->addStretch(1);
    return widget;
}

}  // namespace

namespace {
QString g_log_dir;  // 空 = 用默认（exe 目录 / logs）
}  // namespace

namespace {
std::function<void(const QString&)>& page_ready_hook_storage() {
    static std::function<void(const QString&)> hook;
    return hook;
}
}  // namespace

void Hub::set_page_ready_hook(std::function<void(const QString&)> hook) {
    page_ready_hook_storage() = std::move(hook);
}

QString hub_log_dir() {
    if (!g_log_dir.isEmpty()) return g_log_dir;
    return QDir(QString::fromStdString(xrkit::core::app_dir())).filePath(QStringLiteral("logs"));
}

void set_hub_log_dir(const QString& dir) { g_log_dir = dir; }

QString unique_log_path(const QString& dir, const QString& stamp, QString* why) {
    const QString first = QDir(dir).filePath(QStringLiteral("log_%1.txt").arg(stamp));
    if (!QFile::exists(first)) return first;
    for (int n = 2; n < 10000; ++n) {
        const QString cand =
            QDir(dir).filePath(QStringLiteral("log_%1_%2.txt").arg(stamp).arg(n));
        if (!QFile::exists(cand)) {
            if (why != nullptr) {
                *why = QStringLiteral("log_%1.txt 已存在（同一秒内已落过一份），"
                                      "本次改用 log_%1_%2.txt，不复用旧文件")
                           .arg(stamp)
                           .arg(n);
            }
            return cand;
        }
    }
    // 一万个同秒同名都占满了：**不静默**，如实说出来，但仍返回第一个（宁可覆盖也不丢话）。
    if (why != nullptr) {
        *why = xrkit::shell::tr_zh("log_%1.txt 及其 9998 个序号副本都已存在，落点无法唯一化")
                   .arg(stamp);
    }
    return first;
}

Hub::Hub(QWidget* parent, const QString& plugin_dir) : QMainWindow(parent) {
    setWindowTitle(xrkit::shell::tr_zh("STALKER 汉化工具集 2.0"));
    // 插件更新后重启：启动新进程后退出当前进程；新进程启动时处理 .xrkit_update。
    plugin::set_host_restart_handler([] {
        const QString exe = QCoreApplication::applicationFilePath();
        QStringList args;
        const QStringList original = QCoreApplication::arguments().mid(1);
        for (int i = 0; i < original.size(); ++i) {
            const QString& arg = original[i];
            // 语言菜单已把选择写进 [ui] lang；旧 --lang 会覆盖它，必须在重启参数里去掉。
            if (arg == QStringLiteral("--lang")) {
                if (i + 1 < original.size()) ++i;
                continue;
            }
            if (arg.startsWith(QStringLiteral("--lang="))) continue;
            args << arg;
        }
        const bool started = QProcess::startDetached(exe, args);
        if (started) QCoreApplication::quit();
        return started;
    });
    plugin::set_host_quit_handler([] {
        QCoreApplication::quit();
        return true;
    });
    // 默认窗口尺寸过 px()（自适应入口在 main.cpp 用 adaptive_window_size 覆盖；这里只给一个
    //   不写死 96 DPI 的初始值，销掉 px-only 那条 debt）
    resize(px(1180), px(760));

    // ⑫12.1：内置两套比较模式也**注册进表** —— 与插件模式同一条通道
    for (plugin::CompareModeReg& mode : plugin::builtin_compare_modes()) {
        registry_.register_compare_mode(xml::kBuiltinPlugin, std::move(mode));
    }

    stack_ = new QStackedWidget;
    stack_->setObjectName(QStringLiteral("page_stack"));
    page_tabs_ = new QTabBar;
    page_tabs_->setObjectName(QStringLiteral("page_tabs"));
    page_tabs_->setDrawBase(false);   // 不画标签条底基线，下划线高亮交给 QSS
    page_tabs_->setExpanding(false);  // 标签不拉伸、靠左排列
    QObject::connect(page_tabs_, &QTabBar::currentChanged, stack_,
                     &QStackedWidget::setCurrentIndex);

    log_box_ = new LogBox;
    log_box_->set_persist([](const QString& block) { xrkit::core::log_block(block.toStdString()); });
    log_view_ = log_box_;  // 兼容访问器（LogBox 是 QPlainTextEdit 子类）
    log_clear_ = new QPushButton(xrkit::shell::tr_zh("清空"));
    log_clear_->setObjectName(QStringLiteral("log_clear"));
    QObject::connect(log_clear_, &QPushButton::clicked, this, [this] {
        if (log_box_ != nullptr) log_box_->clear_log();
    });
    log_panel_ = new QWidget;
    log_panel_->setObjectName(QStringLiteral("log_panel"));
    log_panel_->setMinimumHeight(xrkit::core::px(28));
    auto* log_panel_layout = new QHBoxLayout(log_panel_);
    log_panel_layout->setContentsMargins(px(8), px(4), px(8), px(4));
    log_panel_layout->setSpacing(px(6));
    log_panel_layout->addWidget(log_box_, 1);
    log_keep_ = new QPushButton(xrkit::shell::tr_zh("保留本次日志"));
    log_keep_->setObjectName(QStringLiteral("log_keep"));
    QObject::connect(log_keep_, &QPushButton::clicked, this, [this] {
        const QString src = log_file_path_;
        if (src.isEmpty() || !QFile::exists(src)) return;
        const QFileInfo info(src);
        const QString dest = info.dir().filePath(
            info.completeBaseName() + QStringLiteral("_保留.") + info.suffix());
        if (QFile::exists(dest)) QFile::remove(dest);
        if (QFile::copy(src, dest)) {
            log_line(xrkit::shell::tr_zh("已手动保留本次日志：%1")
                         .arg(QDir::toNativeSeparators(dest)));
        } else {
            log_line(xrkit::shell::tr_zh("保留日志失败（拷贝不动）：%1")
                         .arg(QDir::toNativeSeparators(dest)));
        }
    });
    auto* log_buttons = new QVBoxLayout;
    log_buttons->setObjectName(QStringLiteral("log_buttons"));
    log_buttons->setContentsMargins(0, 0, 0, 0);
    log_buttons->setSpacing(px(4));
    log_buttons->addWidget(log_keep_);
    log_buttons->addWidget(log_clear_);
    log_panel_layout->addLayout(log_buttons, 0);
    log_panel_->setVisible(false);  // 默认折叠

    {
        const QString log_dir = hub_log_dir();
        QDir().mkpath(log_dir);
        static bool session_owner_taken = false;
        const bool session_owner = !session_owner_taken;
        if (session_owner) session_owner_taken = true;
        owns_session_ = session_owner;
        const bool session_tracking =
            session_owner && qEnvironmentVariableIsEmpty("XRKIT_NO_LOG_SESSION");
        const bool session_sweep =
            session_tracking && qEnvironmentVariableIsEmpty("XRKIT_NO_LOG_SWEEP");
        const bool session_mark =
            session_tracking && qEnvironmentVariableIsEmpty("XRKIT_NO_LOG_MARK");
        const xrkit::core::SessionSweep sweep =
            session_sweep ? xrkit::core::sweep_previous_session(log_dir.toStdString())
                          : xrkit::core::SessionSweep{};
        const QString stamp =
            QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
        QString clash;
        log_file_path_ = unique_log_path(log_dir, stamp, &clash);
        xrkit::core::set_log_file(log_file_path_.toStdString());
        if (session_mark) {
            xrkit::core::mark_session_started(log_dir.toStdString(), log_file_path_.toStdString());
        }
        if (sweep.previous_crashed) {
            previous_crashed_ = true;
            log_line(xrkit::shell::tr_zh("上次没有正常退出；崩溃现场日志已保留：%1")
                         .arg(QDir::toNativeSeparators(QString::fromStdString(sweep.kept_log))));
        } else if (!sweep.removed_log.empty()) {
            log_line(xrkit::shell::tr_zh("上次正常退出，旧日志已重置（保留策略：崩溃才留）"));
        }
        if (!clash.isEmpty()) log_line(xrkit::shell::tr_zh("运行日志落点：%1").arg(clash));
        log_line(xrkit::shell::tr_zh("本次运行日志落点：%1")
                     .arg(QDir::toNativeSeparators(log_file_path_)));
        if (!log_file_active()) {
            log_line(xrkit::shell::tr_zh("日志无法落盘：%1（本次运行的日志没有保存到文件）")
                         .arg(QDir::toNativeSeparators(log_file_path_)));
        }
        const xrkit::core::PruneResult pruned =
            xrkit::core::prune_log_files(log_dir.toStdString(), 50, log_file_path_.toStdString());
        if (pruned.deleted > 0) {
            log_line(xrkit::shell::tr_zh("旧运行日志已清理 %1 份（保留最近 50 份）").arg(pruned.deleted));
        }
        if (pruned.failed > 0) {
            log_line(xrkit::shell::tr_zh("有 %1 份旧运行日志删不掉（可能被另一个实例占用）").arg(pruned.failed));
        }
    }

    log_toggle_ = new QPushButton(xrkit::shell::tr_zh("▸ 日志"));
    log_toggle_->setObjectName(QStringLiteral("log_toggle"));
    QObject::connect(log_toggle_, &QPushButton::clicked, this, [this] {
        log_expanded_ = !log_expanded_;
        if (log_panel_ != nullptr) log_panel_->setVisible(log_expanded_);
        if (log_toggle_ != nullptr) {
            log_toggle_->setText(log_expanded_ ? xrkit::shell::tr_zh("▾ 日志")
                                               : xrkit::shell::tr_zh("▸ 日志"));
        }
    });

    status_label_ = new QLabel(xrkit::shell::tr_zh("就绪"));
    status_label_->setObjectName(QStringLiteral("status_label"));

    // 「就绪」右边：版本差异 / 下载进度。只在这一行显示，不额外弹窗打扰。
    update_version_label_ = new QLabel;
    update_version_label_->setObjectName(QStringLiteral("update_version_label"));
    update_version_label_->setVisible(false);
    auto* status_row = new QWidget;
    status_row->setObjectName(QStringLiteral("status_row"));
    auto* status_row_layout = new QHBoxLayout(status_row);
    status_row_layout->setContentsMargins(px(8), px(2), px(8), px(2));
    status_row_layout->setSpacing(px(12));
    status_row_layout->addWidget(status_label_);
    status_row_layout->addWidget(update_version_label_);
    update_cancel_button_ = new QPushButton(xrkit::shell::tr_zh("取消下载"));
    update_cancel_button_->setObjectName(QStringLiteral("update_cancel_button"));
    update_cancel_button_->setVisible(false);
    update_cancel_button_->setToolTip(xrkit::shell::tr_zh("停止更新下载；已下载部分保留，下次可续传"));
    QObject::connect(update_cancel_button_, &QPushButton::clicked, this, [this] {
        if (!update_download_inflight_) return;
        if (update_download_cancel_) *update_download_cancel_ = true;
        update_cancel_button_->setEnabled(false);
        update_cancel_button_->setText(xrkit::shell::tr_zh("正在取消…"));
        if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("正在取消更新下载…"));
        log_line(xrkit::shell::tr_zh("用户请求取消更新下载"));
    });
    status_row_layout->addWidget(update_cancel_button_);
    status_row_layout->addStretch(1);

    // 整体：顶部标签条 → 内容区（吃剩余）→ 折叠日志按钮 → 日志面板 → 状态栏
    auto* central = new QWidget;
    central->setObjectName(QStringLiteral("hub_central"));
    auto* central_layout = new QVBoxLayout(central);
    central_layout->setContentsMargins(0, 0, 0, 0);
    central_layout->setSpacing(0);
    central_layout->addWidget(page_tabs_, 0);
    central_layout->addWidget(stack_, 1);
    central_layout->addWidget(log_toggle_, 0);
    central_layout->addWidget(log_panel_, 0);
    central_layout->addWidget(status_row, 0);
    setCentralWidget(central);

    // ── 菜单：主题（暗/亮，原地更新）
    QMenu* view_menu = menuBar()->addMenu(xrkit::shell::tr_zh("视图"));
    QMenu* theme_menu = view_menu->addMenu(xrkit::shell::tr_zh("主题"));
    QAction* dark = theme_menu->addAction(xrkit::shell::tr_zh("暗色主题"));
    QAction* light = theme_menu->addAction(xrkit::shell::tr_zh("亮色主题"));

    QMenu* help_menu = menuBar()->addMenu(xrkit::shell::tr_zh("帮助"));
    help_menu_ = help_menu;
    QMenu* tools_menu = menuBar()->addMenu(xrkit::shell::tr_zh("工具"));
    tools_menu_ = tools_menu;
    QAction* plugin_manager_action = tools_menu->addAction(xrkit::shell::tr_zh("插件管理器…"));
    plugin_manager_action->setObjectName(QStringLiteral("plugin_manager_action"));
    connect(plugin_manager_action, &QAction::triggered, this, [this]() {
        if (!launch_plugin_manager(xrkit::shell::tr_zh("手动打开"), true)) show_plugin_manager();
    });
    network_action_ = tools_menu->addAction(xrkit::shell::tr_zh("联网功能"));
    network_action_->setCheckable(true);
    network_action_->setChecked(network_enabled());
    connect(network_action_, &QAction::toggled, this,
            [this](bool enabled) { set_network_enabled(enabled); });
    QAction* plugin_prompt_action = tools_menu->addAction(xrkit::shell::tr_zh("插件联网时询问"));
    plugin_prompt_action->setObjectName(QStringLiteral("plugin_prompt_action"));
    plugin_prompt_action->setCheckable(true);
    plugin_prompt_action->setChecked(
        core::load_user_value("network", "plugin_prompt", "1") != "0");
    connect(plugin_prompt_action, &QAction::toggled, this, [this](bool on) {
        core::save_user_value("network", "plugin_prompt", on ? "1" : "0");
        log_line(on ? xrkit::shell::tr_zh("插件联网请求将弹窗询问（联网功能关闭时）")
                    : xrkit::shell::tr_zh("插件联网请求不再询问（联网功能关闭时直接拒绝）"));
    });
    QAction* language_action = tools_menu->addAction(xrkit::shell::tr_zh("界面语言"));
    language_action->setObjectName(QStringLiteral("ui_language_action"));
    QMenu* language_menu = new QMenu(this);
    language_action->setMenu(language_menu);
    QAction* language_zh = language_menu->addAction(xrkit::shell::tr_zh("中文"));
    QAction* language_ru = language_menu->addAction(QStringLiteral("Русский"));
    connect(language_zh, &QAction::triggered, this, [this]() {
        core::save_user_value("ui", "lang", "zh");
        plugin::host_restart();
    });
    connect(language_ru, &QAction::triggered, this, [this]() {
        core::save_user_value("ui", "lang", "ru");
        plugin::host_restart();
    });

    update_toggle_action_ = tools_menu->addAction(xrkit::shell::tr_zh("启用检测更新"));
    update_toggle_action_->setObjectName(QStringLiteral("update_toggle_action"));
    update_toggle_action_->setCheckable(true);
    update_toggle_action_->setChecked(HostUpdate::updateCheckingEnabled());
    connect(update_toggle_action_, &QAction::toggled, this, [this](bool enabled) {
        HostUpdate::setUpdateCheckingEnabled(enabled);
        sync_update_check_action(enabled);
        if (!enabled && update_download_cancel_) *update_download_cancel_ = true;
        log_line(enabled ? xrkit::shell::tr_zh("检测更新功能已开启")
                         : xrkit::shell::tr_zh("检测更新功能已关闭（不会自动检查、下载或安装更新）"));
    });
    QAction* repo_page = help_menu->addAction(xrkit::shell::tr_zh("打开仓库页"));
    update_check_action_ = help_menu->addAction(xrkit::shell::tr_zh("检测更新"));
    connect(update_check_action_, &QAction::triggered, this, [this] { check_updates(false); });
    sync_update_check_action(HostUpdate::updateCheckingEnabled());
    connect(repo_page, &QAction::triggered, this, [this] {
        const QString url = QString::fromUtf8(xrkit::shell::kRepoPageUrl);
        log_line(xrkit::shell::tr_zh("打开仓库：") + url);
        if (!QDesktopServices::openUrl(QUrl(url))) {
            const QString message = xrkit::shell::tr_zh("打不开浏览器，请手动访问：") + url;
            if (status_label_ != nullptr) status_label_->setText(message);
            log_line(message);
        }
    });

    QMenu* size_menu = view_menu->addMenu(xrkit::shell::tr_zh("界面大小"));
    {
        for (const xrkit::shell::UiSizeChoice& item : xrkit::shell::ui_size_choices()) {
            const QString label = QString::fromUtf8(item.label);
            QAction* act = size_menu->addAction(label);
            const double scale = item.scale;
            connect(act, &QAction::triggered, this, [this, scale, label] {
                QString problem;
                apply_ui_size(scale, &problem);
                log_line(problem.isEmpty()
                             ? xrkit::shell::tr_zh("界面大小已切到「%1」（缩放 %2×，已记住）")
                                   .arg(label)
                                   .arg(scale)
                             : xrkit::shell::tr_zh("界面大小已切到「%1」（缩放 %2×），但%3")
                                   .arg(label)
                                   .arg(scale)
                                   .arg(problem));
                if (!problem.isEmpty() && status_label_ != nullptr) {
                    status_label_->setText(problem);
                }
            });
        }
    }
    QObject::connect(dark, &QAction::triggered, this, [this] { apply_theme_mode(xrkit::core::ThemeMode::Dark); });
    QObject::connect(light, &QAction::triggered, this, [this] { apply_theme_mode(xrkit::core::ThemeMode::Light); });

    register_builtin_pages(pages_);
    install_qt_ui_facade([this](const std::string& line) { log_line(QString::fromStdString(line)); },
                         this);
    sync_pages();
    log_line(xrkit::shell::tr_zh("Hub 就绪：%1 个内置页").arg(builtin_page_count()));
    load_plugins(plugin_dir);
    recover_plugin_updates();
}

int Hub::page_count() const { return static_cast<int>(page_ids_.size()); }

void Hub::apply_theme_mode(xrkit::core::ThemeMode mode, QString* problem) {
    if (problem != nullptr) problem->clear();
    // ① 先落地在界面上（与改动前逐字一致：属性 + 主题 + 标题栏）
    qApp->setProperty("xrkit_theme",
                      QString::fromUtf8(xrkit::core::theme_mode_name(mode)));
    apply_theme(*qApp, mode);
    apply_dark_titlebar(this, mode);
    // ② 再记住（写 user.ltx 的 [theme] mode；**只动这一个键**）
    if (!xrkit::core::save_theme_mode(mode)) {
        if (problem != nullptr) {
            *problem = xrkit::shell::tr_zh("写不进 user.ltx 的 [theme] mode —— 下次启动会回到上次记住的主题");
        }
        log_line(xrkit::shell::tr_zh("警告: 无法写入 user.ltx，下次启动需重新选择主题"));
        return;
    }
    log_line(mode == xrkit::core::ThemeMode::Light ? xrkit::shell::tr_zh("已切到亮色主题（已记住）")
                                                   : xrkit::shell::tr_zh("已切到暗色主题（已记住）"));
}

void Hub::apply_ui_size(double scale, QString* problem) {
    if (problem != nullptr) problem->clear();
    // ① 立即生效（控件尺寸 + 字体 + 重套样式表；模式从属性里读）
    xrkit::shell::apply_ui_size(*qApp, scale);
    // ② 再记住（写 user.ltx 的 [theme] scale；**只动这一个键**）
    if (!xrkit::core::save_ui_scale(scale)) {
        if (problem != nullptr) {
            *problem = xrkit::shell::tr_zh("写不进 user.ltx 的 [theme] scale —— 下次启动会回到屏幕自适应的档位");
        }
        log_line(xrkit::shell::tr_zh("警告: 无法写入 user.ltx，下次启动需重新调整界面大小"));
        return;
    }
}

Hub::~Hub() {
    if (owns_session_ && qEnvironmentVariableIsEmpty("XRKIT_NO_LOG_SESSION") &&
        qEnvironmentVariableIsEmpty("XRKIT_NO_LOG_MARK")) {
        xrkit::core::mark_session_finished(hub_log_dir().toStdString());
    }
    clear_qt_ui_facade_log_sink(this);
    // 引擎读入口的活动注册表钩子只有**指针**：本对象一死，`registry_` 也跟着死。
    // 只在钩子确实指着**我自己这一份**时收回（两个 Hub 同时活着时不许互相踩）。
    if (plugin::active_registry() == &registry_) plugin::set_active_registry(nullptr);
}

void Hub::set_current_page(int index) {
    if (page_tabs_ == nullptr || index < 0 || index >= page_tabs_->count()) return;
    page_tabs_->setCurrentIndex(index);   // 与页栈的连接已存在 ⇒ 两处同步
    if (stack_ != nullptr) stack_->setCurrentIndex(index);
    if (stack_ == nullptr) return;
    const QString id = page_id(index);
    QWidget* stack_widget = stack_->widget(index);
    QWidget* registered = (index < static_cast<int>(page_widgets_.size()))
                              ? page_widgets_[static_cast<size_t>(index)]
                              : nullptr;
    QWidget* builder_root = page_builder_roots_.value(id, nullptr);
    QWidget* content_root = builder_root;
    if (auto* base = dynamic_cast<PageBase*>(stack_widget)) {
        if (base->body_layout() != nullptr && base->body_layout()->count() > 0) {
            QLayoutItem* item = base->body_layout()->itemAt(0);
            if (item != nullptr && item->widget() != nullptr) content_root = item->widget();
        }
    }
    const int viewports =
        stack_widget != nullptr ? stack_widget->findChildren<ScrollViewport*>().size() : -1;
    trace_page_event(
        "visible",
        QStringLiteral("page_id=%1 index=%2 stack_widget=%3 registered_widget=%4 "
                       "same_registered=%5 builder_root=%6 content_root=%7 find_viewport=%8")
            .arg(id)
            .arg(index)
            .arg(reinterpret_cast<quintptr>(stack_widget), 0, 16)
            .arg(reinterpret_cast<quintptr>(registered), 0, 16)
            .arg(stack_widget != nullptr && stack_widget == registered ? 1 : 0)
            .arg(reinterpret_cast<quintptr>(builder_root), 0, 16)
            .arg(reinterpret_cast<quintptr>(content_root), 0, 16)
            .arg(viewports)
            .toStdString());
}

QString Hub::page_title(int index) const {
    if (page_tabs_ == nullptr || index < 0 || index >= page_tabs_->count()) return QString();
    return page_tabs_->tabText(index);
}

QString Hub::page_id(int index) const {
    if (index < 0 || index >= static_cast<int>(page_ids_.size())) return QString();
    return page_ids_[static_cast<size_t>(index)];
}

QString Hub::page_owner(int index) const {
    if (index < 0 || index >= static_cast<int>(page_owners_.size())) return QString();
    return page_owners_[static_cast<size_t>(index)];
}

PageKind Hub::page_kind(int index) const {
    const QString id = page_id(index);
    if (id.isEmpty()) return PageKind::Plugin;   // 保守：未知的不许算内置页
    return pages_.page_kind(id.toStdString());
}

int Hub::page_index(const QString& id) const {
    for (size_t i = 0; i < page_ids_.size(); ++i) {
        if (page_ids_[i] == id) return static_cast<int>(i);
    }
    return -1;
}

bool Hub::switch_to_page(const QString& id) {
    const int index = page_index(id);
    if (index < 0) return false;
    set_current_page(index);
    return true;
}

PageBase* Hub::page_at(int index) const {
    if (index < 0 || index >= static_cast<int>(page_widgets_.size())) return nullptr;
    // dynamic_cast 而不是 qobject_cast：`PageBase` 刻意不带 Q_OBJECT（本模块不用 moc），
    // 而 qobject_cast 要求 Q_OBJECT。RTTI 在 MSVC 下默认开，够用。
    //（插件页可能是**裸 QWidget**（ABI 的 builder 形态）⇒ 这里如实返回 nullptr。）
    return dynamic_cast<PageBase*>(page_widgets_[static_cast<size_t>(index)]);
}

void Hub::attach_page_services(PageBase* page) {
    if (page == nullptr) return;
    PageServices services;
    services.registry = &registry_;
    services.log = [this](const QString& line) { log_line(line); };
    services.set_status = [this](const QString& text) {
        if (status_label_ != nullptr) status_label_->setText(text);
        log_line(text);
    };
    services.switch_page = [this](const QString& id) { return switch_to_page(id); };
    page->attach_services(services);
}

void Hub::drain_page_diagnostics() {
    for (const PageDiag& diag : pages_.take_diagnostics()) {
        const QString text =
            xrkit::shell::tr_zh("页注册%1：%2")
                .arg(diag.fatal ? xrkit::shell::tr_zh("被拒") : xrkit::shell::tr_zh("变化"))
                .arg(QString::fromStdString(diag.message));
        log_line(text);
        if (diag.fatal && status_label_ != nullptr) status_label_->setText(text);
    }
}

int Hub::sync_pages() {
    if (stack_ == nullptr || page_tabs_ == nullptr) return 0;
    const std::vector<const PageReg*> want = pages_.visible_sorted();

    // 当前停在哪个 id 上：重排/删除会动下标，末尾按 id 还原（"切页不因为插件装卸而乱跳"）
    const QString keep_id = stack_->currentIndex() >= 0 &&
                                    stack_->currentIndex() < static_cast<int>(page_ids_.size())
                                ? page_ids_[static_cast<size_t>(stack_->currentIndex())]
                                : QString();

    int created = 0;
    // ① 摘：已建但这一轮不再可见的页（注销 / 被替换 / 被别的注册挤掉）
    for (int i = static_cast<int>(page_ids_.size()) - 1; i >= 0; --i) {
        bool keep = false;
        for (const PageReg* reg : want) {
            if (page_ids_[static_cast<size_t>(i)] == QString::fromStdString(reg->spec.id)) {
                keep = true;
                break;
            }
        }
        if (keep) continue;
        QWidget* widget = page_widgets_[static_cast<size_t>(i)];
        if (widget != nullptr) {
            stack_->removeWidget(widget);
            widget->deleteLater();
        }
        page_tabs_->removeTab(i);
        page_ids_.erase(page_ids_.begin() + i);
        page_owners_.erase(page_owners_.begin() + i);
        page_widgets_.erase(page_widgets_.begin() + i);
    }

    // ② 补 + 排：让下标与 `want` 逐位一致（选择排序：处理到第 k 位时，前面的已经就位）
    for (int k = 0; k < static_cast<int>(want.size()); ++k) {
        const PageReg* reg = want[static_cast<size_t>(k)];
        const QString id = QString::fromStdString(reg->spec.id);
        const int at = page_index(id);
        if (at < 0) {
            auto* container = make_host_widget();
            QWidget* built = nullptr;
            const auto emit_settle = [&]() {
                          QLayout* now_layout = container->layout();
                          const auto scope_now = xrkit::plugin::current_panel_root();
                          trace_page_event(
                              "settle",
                              QStringLiteral("ret=%1 placed=%2 anything=%3 container=%4 "
                                             "layout=%5 scope=%6 same=%7 builder_root=%8 "
                                             "page_widget=%9")
                                  .arg(built != nullptr ? 1 : 0)
                                  .arg(now_layout != nullptr ? now_layout->count() : -1)
                                  .arg((built != nullptr ||
                                        (now_layout != nullptr && now_layout->count() > 0))
                                           ? 1
                                           : 0)
                                  .arg(reinterpret_cast<quintptr>(container), 0, 16)
                                  .arg(now_layout != nullptr
                                           ? QString::fromLatin1(
                                                 now_layout->metaObject()->className())
                                           : QStringLiteral("none"))
                                  .arg(reinterpret_cast<quintptr>(
                                           static_cast<void*>(scope_now)), 0, 16)
                                  .arg(scope_now == reinterpret_cast<plugin::UiHandle>(container)
                                           ? 1
                                           : 0)
                                  .arg(reinterpret_cast<quintptr>(container), 0, 16)
                                  .arg(reinterpret_cast<quintptr>(built), 0, 16)
                                  .toStdString());
            };
            std::string builder_exception;
            {
                const std::string page_key =
                    reg->spec.replaces.empty() ? reg->spec.id : reg->spec.replaces;
                trace_page_event(
                    "scope_ctor",
                    QStringLiteral("root=%1 previous=%2")
                        .arg(reinterpret_cast<quintptr>(container), 0, 16)
                        .arg(reinterpret_cast<quintptr>(static_cast<void*>(
                                 xrkit::plugin::current_panel_root())), 0, 16)
                        .toStdString());
                plugin::UiPanelScope panel_scope(container, page_key, &registry_);
                trace_page_event(
                    "scope_ctor_after",
                    QStringLiteral("current_after=%1")
                        .arg(reinterpret_cast<quintptr>(static_cast<void*>(
                                 xrkit::plugin::current_panel_root())), 0, 16)
                        .toStdString());
                const QString trace_id = QString::fromStdString(reg->spec.id);
                page_builder_roots_.insert(trace_id, container);
                trace_page_build(trace_id, QStringLiteral("build_start"));
                try {
                    built = reg->builder(container);
                    trace_page_build(trace_id, QStringLiteral("built"));
                    emit_settle();
                } catch (const std::exception& e) {
                    builder_exception = e.what() != nullptr ? e.what() : "std::exception（what() 为空）";
                    trace_page_build(trace_id, QStringLiteral("error:%1")
                                                  .arg(QString::fromStdString(builder_exception)));
                } catch (...) {
                    builder_exception = "非 std::exception 的 C++ 异常";
                    trace_page_build(trace_id, xrkit::shell::tr_zh("error:非 std::exception"));
                }

            }
            const bool builder_threw = !builder_exception.empty();
            if (builder_threw) {
                built = nullptr;   // 强制走"没造出控件"那条（占位页 + 留痕）
                log_line(QStringLiteral("插件页「%1」（%2）的 builder 抛了 C++ 异常：%3"
                                        " —— 已用占位页顶替（S-02）")
                             .arg(id)
                             .arg(QString::fromStdString(reg->owner))
                             .arg(QString::fromStdString(builder_exception)));
            }
            QWidget* widget = built != nullptr ? built : container;
            if (built != nullptr && built != container && dynamic_cast<PageBase*>(built) == nullptr) {
                auto* outer = new QVBoxLayout(container);
                outer->setContentsMargins(0, 0, 0, 0);
                outer->addWidget(built);
                widget = container;
            } else if (container != widget) {
                trace_page_event("container_delete_later",
                                 QStringLiteral("container=%1 widget=%2")
                                     .arg(reinterpret_cast<quintptr>(container), 0, 16)
                                     .arg(reinterpret_cast<quintptr>(widget), 0, 16)
                                     .toStdString());
                container->deleteLater();
            }
            QLayout* placed = widget == container ? container->layout() : nullptr;
            const bool anything_built =
                !builder_threw && (built != nullptr || (placed != nullptr && placed->count() > 0));
            if (builder_threw) {
                widget = make_placeholder(reg->spec);
                if (widget != container) container->deleteLater();
                log_line(xrkit::shell::tr_zh("页「%1」（%2）的 builder 抛异常后已用占位页顶替（S-02）")
                             .arg(id)
                             .arg(QString::fromStdString(reg->owner)));
            } else if (!anything_built) {
                widget = make_placeholder(reg->spec);
                if (widget != container) container->deleteLater();
                log_line(xrkit::shell::tr_zh("页「%1」（%2）没造出控件，已用占位页顶替")
                             .arg(id)
                             .arg(QString::fromStdString(reg->owner)));
            } else if (dynamic_cast<PageBase*>(widget) == nullptr) {
                class PluginPage final : public PageBase {
                public:
                    PluginPage(const QString& page_id, const QString& title, QWidget* content)
                        : PageBase(page_id, title, nullptr), content_(content) {
                        body_layout()->addWidget(content);
                        // 插件页不套内置页的 430 固定最小高；内容高在首次显示后按 sizeHint 定。
                        if (viewport() != nullptr) viewport()->set_min_body_height(0);
                    }

                protected:
                    void showEvent(QShowEvent* event) override {
                        PageBase::showEvent(event);
                        if (!fit_done_ && content_ != nullptr) {
                            fit_done_ = true;
                            const int hint = content_->sizeHint().height();
                            if (hint > 0) {
                                set_content_height_override(hint + xrkit::core::px(24));
                                set_content_mode(ContentMode::Fit);
                            }
                        }
                    }

                private:
                    QWidget* content_ = nullptr;
                    bool fit_done_ = false;
                };
                widget = new PluginPage(id, reg->spec.title, widget);
            }
            if (dynamic_cast<PageBase*>(widget) == nullptr) {
                widget->setObjectName(QStringLiteral("plugin_page_") + id);
            }
            widget->setWindowTitle(reg->spec.title);
            if (auto* page = dynamic_cast<PageBase*>(widget)) {
                page->set_subtitle(reg->spec.subtitle);
                attach_page_services(page);
            }
            if (page_ready_hook_storage()) page_ready_hook_storage()(id);
            stack_->insertWidget(k, widget);
            page_tabs_->insertTab(k, reg->spec.title);
            page_ids_.insert(page_ids_.begin() + k, id);
            page_owners_.insert(page_owners_.begin() + k, QString::fromStdString(reg->owner));
            page_widgets_.insert(page_widgets_.begin() + k, widget);
            ++created;
            continue;
        }
        if (at != k) {
            // 顺序变了（`order` 改了 / 有页被替换成继承槽位的新页）：搬，不重建。
            QWidget* widget = page_widgets_[static_cast<size_t>(at)];
            page_tabs_->moveTab(at, k);
            stack_->removeWidget(widget);
            stack_->insertWidget(k, widget);
            const QString id_moved = page_ids_[static_cast<size_t>(at)];
            const QString owner_moved = page_owners_[static_cast<size_t>(at)];
            page_ids_.erase(page_ids_.begin() + at);
            page_owners_.erase(page_owners_.begin() + at);
            page_widgets_.erase(page_widgets_.begin() + at);
            page_ids_.insert(page_ids_.begin() + k, id_moved);
            page_owners_.insert(page_owners_.begin() + k, owner_moved);
            page_widgets_.insert(page_widgets_.begin() + k, widget);
        }
        // 标题/副标题**以注册表为准**（重扫后文案变了要跟着走；幂等，值没变就不动）
        if (page_tabs_->tabText(k) != reg->spec.title) page_tabs_->setTabText(k, reg->spec.title);
        if (auto* page = dynamic_cast<PageBase*>(page_widgets_[static_cast<size_t>(k)])) {
            if (page->subtitle() != nullptr && page->subtitle()->text() != reg->spec.subtitle) {
                page->set_subtitle(reg->spec.subtitle);
            }
            // 机制可能在上一次同步时还没到位（例：注册表装好前后）⇒ 每次都重新交付一次。
            attach_page_services(page);
        }
    }

    plugin_pages_added_ = 0;
    for (int i = 0; i < page_count(); ++i) {
        if (page_kind(i) != PageKind::Builtin) ++plugin_pages_added_;
    }
    const int keep_index = page_index(keep_id);
    if (keep_index >= 0) {
        set_current_page(keep_index);
    } else if (!page_ids_.empty() && !keep_id.isEmpty()) {
        // 当前页**被摘掉了**（注销 / 被替换）⇒ 回到第一页，不许留在空页上。
        set_current_page(0);
    }
    {
        QStringList ids;
        for (int k = 0; k < page_count(); ++k) ids << page_id(k);
        trace_page_event("sync", QStringLiteral("registrations=%1 pages=[%2]")
                                     .arg(registry_.registration_count())
                                     .arg(ids.join(QLatin1Char(',')))
                                     .toStdString());
    }
    return created;

}

void Hub::log_line(const QString& text) {
    // 攒批写入（4.4）；用户在日志栏里看到的是它**自己的**条子（4.1）
    if (log_box_ != nullptr) log_box_->append_batched(text);
}

void Hub::set_log_file(const QString& path) {
    log_file_path_ = path;
    xrkit::core::set_log_file(path.toStdString());
}

bool Hub::log_file_active() const { return xrkit::core::log_file_active(); }

void Hub::check_updates(bool silent) {
    if (!HostUpdate::updateCheckingEnabled()) {
        if (!silent) {
            QMessageBox::information(this, xrkit::shell::tr_zh("检测更新"),
                                     QStringLiteral("检测更新功能已关闭。\n"
                                                    "可在「工具 → 启用检测更新」中重新开启。"));
        }
        return;
    }
    QString error;
    if (!HostUpdate::networkAllowed(&error)) {
        if (!silent) {
            QMessageBox::warning(this, xrkit::shell::tr_zh("检测更新"),
                                 xrkit::shell::tr_zh("联网功能已关闭。\n请在「工具 → 联网功能」中开启。"));
        }
        return;
    }
    if (update_check_inflight_ || update_download_inflight_) return;
    update_check_inflight_ = true;
    if (!silent) {
        if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("正在检查更新…"));
        log_line(xrkit::shell::tr_zh("正在检查更新…"));
    }
    // 网络请求必须在后台线程：WinHTTP 冷启动/断网时单个源就要等满超时，
    // 同步跑会把整个界面卡住（标题栏「未响应」），用户看不到任何结果。
    QPointer<Hub> self(this);
    try {
        std::thread([self, silent] {
            AppUpdateInfo info;
            QString error;
            const bool ok = HostUpdate::fetchAppInfo(&info, &error);
            if (self.isNull()) return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, info = std::move(info), error, ok, silent]() mutable {
                    if (self.isNull()) return;
                    self->update_check_inflight_ = false;
                    self->finish_update_check(info, error, ok, silent);
                },
                Qt::QueuedConnection);
        }).detach();
    } catch (const std::exception& e) {
        update_check_inflight_ = false;
        if (!silent) {
            QMessageBox::warning(this, xrkit::shell::tr_zh("检测更新"),
                                 xrkit::shell::tr_zh("无法创建更新检查线程：%1")
                                     .arg(QString::fromUtf8(e.what())));
        }
    }
}

void Hub::finish_update_check(const AppUpdateInfo& info, const QString& error, bool ok,
                              bool silent) {
    if (!ok) {
        if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("检查更新失败"));
        if (!silent) {
            QMessageBox::warning(this, xrkit::shell::tr_zh("检测更新"),
                                 xrkit::shell::tr_zh("检查失败：%1").arg(error));
        }
        return;
    }
    const QString current = QString::fromStdString(xrkit::core::version_string());
    const bool newer = HostUpdate::versionIsNewer(info.version, current);
    if (!HostUpdate::upgradeAllowed(info.version, current)) {
        if (update_version_label_ != nullptr) {
            update_version_label_->setText(
                xrkit::shell::tr_zh("当前正式版不接受测试版 %1").arg(info.version));
            update_version_label_->setVisible(true);
        }
        if (!silent) {
            QMessageBox::information(
                this, xrkit::shell::tr_zh("检测更新"),
                xrkit::shell::tr_zh("最近发布的是测试版 %1；当前是正式版，不会自动升级到测试版。")
                    .arg(info.version));
        }
        return;
    }
    if (!newer) {
        if (update_version_label_ != nullptr) {
            update_version_label_->setText(xrkit::shell::tr_zh("已是最新：%1").arg(current));
            update_version_label_->setVisible(true);
        }
        if (!silent) {
            QMessageBox::information(this, xrkit::shell::tr_zh("检测更新"),
                                     xrkit::shell::tr_zh("当前已是最新：%1").arg(current));
        }
        return;
    }
    // 版本差异固定显示在「就绪」右边；下载过程中会被进度文本覆盖。
    if (update_version_label_ != nullptr) {
        update_version_label_->setText(
            xrkit::shell::tr_zh("可更新：%1（当前 %2）").arg(info.version, current));
        update_version_label_->setVisible(true);
    }
    if (QMessageBox::question(this, xrkit::shell::tr_zh("检测更新"),
                              xrkit::shell::tr_zh("发现新版本：%1\n当前版本：%2\n\n现在下载更新？")
                                  .arg(info.version, current)) != QMessageBox::Yes) {
        return;
    }
    begin_update_download(info);
}

void Hub::sync_update_check_action(bool enabled) {
    if (update_check_action_ != nullptr) update_check_action_->setEnabled(enabled);
    if (update_toggle_action_ != nullptr && update_toggle_action_->isChecked() != enabled) {
        const QSignalBlocker blocker(update_toggle_action_);
        update_toggle_action_->setChecked(enabled);
    }
    if (!enabled && update_version_label_ != nullptr) {
        update_version_label_->clear();
        update_version_label_->setVisible(false);
    }
    if (!enabled && update_cancel_button_ != nullptr) {
        update_cancel_button_->setVisible(false);
        update_cancel_button_->setEnabled(false);
    }
}

void Hub::start_update_recovery() {
    if (!HostUpdate::updateCheckingEnabled()) {
        sync_update_check_action(false);
        return;
    }
    AppUpdatePending pending;
    if (HostUpdate::pendingAppUpdate(&pending)) {
        if (pending.ready) {
            log_line(xrkit::shell::tr_zh("发现上次已下载的更新：%1，准备安装").arg(pending.info.version));
            if (update_version_label_ != nullptr) {
                update_version_label_->setText(
                    xrkit::shell::tr_zh("更新已就绪：%1（等待重启）").arg(pending.info.version));
                update_version_label_->setVisible(true);
            }
            install_pending_update(false);
            return;
        }
        log_line(xrkit::shell::tr_zh("继续上次未完成的更新下载：%1").arg(pending.info.version));
        begin_update_download(pending.info);
        return;
    }
    check_updates(true);
}

void Hub::begin_update_download(const AppUpdateInfo& info) {
    if (!HostUpdate::updateCheckingEnabled() || update_download_inflight_) return;
    update_download_inflight_ = true;
    update_download_cancel_ = std::make_shared<std::atomic_bool>(false);
    const auto cancel = update_download_cancel_;
    if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("正在下载更新…"));
    if (update_cancel_button_ != nullptr) {
        update_cancel_button_->setText(xrkit::shell::tr_zh("取消下载"));
        update_cancel_button_->setEnabled(true);
        update_cancel_button_->setVisible(true);
    }
    if (update_version_label_ != nullptr) {
        update_version_label_->setText(xrkit::shell::tr_zh("可更新：%1（当前 %2）")
                                           .arg(info.version,
                                                QString::fromStdString(xrkit::core::version_string())));
        update_version_label_->setVisible(true);
    }
    log_line(xrkit::shell::tr_zh("开始下载更新：%1").arg(info.version));
    QPointer<Hub> self(this);
    try {
        std::thread([self, info, cancel] {
        const auto progress = [self, cancel](std::size_t bytes, std::size_t total) {
            if (*cancel) return false;
            if (!self.isNull()) {
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, bytes, total] {
                        if (!self.isNull()) self->show_update_progress(bytes, total);
                    },
                    Qt::QueuedConnection);
            }
            return !*cancel;
        };
        QString error;
        const bool ok = HostUpdate::downloadAppUpdate(info, progress, &error);
        if (self.isNull()) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, ok, error = std::move(error)]() mutable {
                if (!self.isNull()) self->finish_update_download(ok, error);
            },
            Qt::QueuedConnection);
        }).detach();
    } catch (const std::exception& e) {
        update_download_inflight_ = false;
        if (update_cancel_button_ != nullptr) update_cancel_button_->setVisible(false);
        if (update_version_label_ != nullptr) {
            update_version_label_->setText(xrkit::shell::tr_zh("无法启动更新下载"));
            update_version_label_->setVisible(true);
        }
        QMessageBox::warning(this, xrkit::shell::tr_zh("更新下载"),
                             xrkit::shell::tr_zh("无法创建下载线程：%1")
                                 .arg(QString::fromUtf8(e.what())));
    }
}

void Hub::show_update_progress(std::size_t bytes, std::size_t total) {
    if (update_version_label_ == nullptr) return;
    const auto mib = [](std::size_t value) {
        return QString::number(static_cast<double>(value) / (1024.0 * 1024.0), 'f', 1);
    };
    if (total > 0) {
        const int percent = static_cast<int>((bytes * 100) / total);
        update_version_label_->setText(xrkit::shell::tr_zh("下载更新 %1%（%2 / %3 MB）")
                                           .arg(percent)
                                           .arg(mib(bytes), mib(total)));
    } else {
        update_version_label_->setText(xrkit::shell::tr_zh("下载更新：%1 MB").arg(mib(bytes)));
    }
    update_version_label_->setVisible(true);
}

void Hub::finish_update_download(bool ok, const QString& error) {
    update_download_inflight_ = false;
    if (update_cancel_button_ != nullptr) update_cancel_button_->setVisible(false);
    if (update_closing_) return;
    if (!ok && error.contains(xrkit::shell::tr_zh("取消"))) {
        if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("更新下载已取消"));
        if (update_version_label_ != nullptr) {
            update_version_label_->setText(xrkit::shell::tr_zh("更新下载已取消"));
            update_version_label_->setVisible(true);
        }
        log_line(xrkit::shell::tr_zh("更新下载已取消；已下载部分保留"));
        return;
    }
    if (!ok) {
        if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("更新下载失败"));
        if (update_version_label_ != nullptr) {
            update_version_label_->setText(xrkit::shell::tr_zh("更新下载失败"));
            update_version_label_->setVisible(true);
        }
        QMessageBox::warning(this, xrkit::shell::tr_zh("更新下载"),
                             xrkit::shell::tr_zh("下载失败：%1").arg(error));
        return;
    }
    if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("更新已下载"));
    if (update_version_label_ != nullptr) {
        update_version_label_->setText(xrkit::shell::tr_zh("更新已下载（等待重启）"));
        update_version_label_->setVisible(true);
    }
    log_line(xrkit::shell::tr_zh("更新包已下载完成"));
    if (QMessageBox::question(this, xrkit::shell::tr_zh("更新已下载"),
                              QStringLiteral("更新包已下载完成。\n现在重启并安装更新？\n"
                                             "选择「否」则下次启动时自动安装。"),
                              QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes) {
        install_pending_update(false);
    } else {
        log_line(xrkit::shell::tr_zh("已选择稍后安装：下次启动时自动安装更新"));
    }
}

bool Hub::install_pending_update(bool prompt_restart) {
    if (!HostUpdate::updateCheckingEnabled()) return false;
    if (prompt_restart) {
        if (QMessageBox::question(this, xrkit::shell::tr_zh("安装更新"),
                                  xrkit::shell::tr_zh("现在重启并安装更新？"),
                                  QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
            return false;
        }
    }
    bool started = false;
    QString error;
    if (!HostUpdate::installPendingAppUpdate(&started, &error)) {
        QMessageBox::warning(this, xrkit::shell::tr_zh("安装更新"),
                             xrkit::shell::tr_zh("安装更新失败：%1").arg(error));
        return false;
    }
    if (!started) return false;
    if (status_label_ != nullptr) status_label_->setText(xrkit::shell::tr_zh("正在重启并安装更新…"));
    log_line(xrkit::shell::tr_zh("已启动更新器，正在退出当前进程"));
    QCoreApplication::quit();
    return true;
}

void Hub::closeEvent(QCloseEvent* event) {
    if (update_download_inflight_) {
        const auto answer = QMessageBox::question(
            this, xrkit::shell::tr_zh("更新正在下载"),
            xrkit::shell::tr_zh("更新包还在下载。\n关闭后会保留已下载的部分，下次启动时断点续传。\n确定关闭？"),
            QMessageBox::Yes | QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
        update_closing_ = true;
        if (update_download_cancel_) *update_download_cancel_ = true;
    }
    if (update_cancel_button_ != nullptr) update_cancel_button_->setVisible(false);
    QMainWindow::closeEvent(event);
}

bool Hub::network_enabled() const {
    return core::load_user_value("network", "enabled", "1") != "0";
}

void Hub::set_network_enabled(bool enabled) {
    core::save_user_value("network", "enabled", enabled ? "1" : "0");
    if (network_action_ != nullptr && network_action_->isChecked() != enabled) {
        const QSignalBlocker blocker(network_action_);
        network_action_->setChecked(enabled);
    }
    const QString message = enabled ? xrkit::shell::tr_zh("联网功能已开启")
                                    : xrkit::shell::tr_zh("联网功能已关闭（检测/下载入口将拒绝）");
    if (status_label_ != nullptr) status_label_->setText(message);
    log_line(message);
}

void Hub::render_plugin_slots() {
    for (const std::string& owner : pages_.owners()) {
        if (owner == kBuiltinPageOwner) continue;
        pages_.unregister_owner(owner);
    }
    for (const plugin::ToolReg* tool : registry_.tools_sorted()) {
        PageSpec spec;
        spec.id = tool->name;
        spec.title = QString::fromStdString(tool->title.empty() ? tool->name : tool->title);
        spec.subtitle = QString::fromStdString(tool->subtitle);
        spec.band = kPluginPageBand;
        spec.order = tool->order;
        spec.replaces = tool->replaces;
        const plugin::PanelBuilder builder = tool->builder;
        pages_.register_page(tool->plugin, spec, [this, tool, builder](QWidget* parent) -> QWidget* {
            try {
                return reinterpret_cast<QWidget*>(builder(parent));
            } catch (const std::exception& exc) {
                log_line(xrkit::shell::tr_zh("插件页构建异常：%1（%2）—— 该页跳过")
                             .arg(QString::fromStdString(tool->plugin))
                             .arg(QString::fromUtf8(exc.what())));
                return nullptr;
            } catch (...) {
                log_line(xrkit::shell::tr_zh("插件页构建异常：%1（未知异常）—— 该页跳过")
                             .arg(QString::fromStdString(tool->plugin)));
                return nullptr;
            }
        });

    sync_pages();
    drain_page_diagnostics();
    if (page_count() > 0) set_current_page(0);
    }
    sync_pages();
    drain_page_diagnostics();
    plugin_slots_rendered_ = 0;
    for (int i = 0; i < page_count(); ++i) {
        PageBase* page = page_at(i);
        if (page == nullptr) continue;
        const std::string host = page->page_id().toStdString();
        page->clear_plugin_action_buttons();
        for (const plugin::CommandReg* command :
             registry_.menu_items_for(host, "toolbar")) {
            auto* button = page->add_action(QString::fromStdString(command->label));
            button->setObjectName(QStringLiteral("plugin_") + QString::fromStdString(command->id));
            const std::string plugin = command->plugin;
            const std::string label = command->label;
            const plugin::CommandHandler handler = command->handler;
            QObject::connect(button, &QPushButton::clicked, this,
                             [this, plugin, label, handler] {
                                 // ⑫12.9：插件回调统一走 invoke（异常记账，不冒到 UI）
                                 registry_.invoke(plugin, label, handler);
                             });
            ++plugin_slots_rendered_;
            log_line(xrkit::shell::tr_zh("插件槽位：%1 → %2（%3）")
                         .arg(QString::fromStdString(host))
                         .arg(QString::fromStdString(command->label))
                         .arg(QString::fromStdString(plugin)));
        }

        page->clear_plugin_option_combos();   // 重渲染：先摘掉上一轮的登记（幂等）
        for (const plugin::OptionReg* option : registry_.options_for(host)) {
            const QString area = QString::fromStdString(option->area);
            QComboBox* combo = page->plugin_option_combo(area);
            if (combo == nullptr) {
                combo = new QComboBox(page);
                combo->setObjectName(QStringLiteral("plugin_option_") +
                                     QString::fromStdString(option->label));
                if (page->action_bar()->layout() != nullptr) {
                    page->action_bar()->layout()->addWidget(combo);
                }
                page->set_plugin_option_combo(area, combo);
            }
            for (const std::string& choice : option->choices) {
                combo->addItem(QString::fromStdString(choice));
            }
            ++plugin_slots_rendered_;
            log_line(xrkit::shell::tr_zh("插件槽位：%1 → 下拉 %2（%3）")
                         .arg(QString::fromStdString(host))
                         .arg(QString::fromStdString(option->label))
                         .arg(QString::fromStdString(option->plugin)));
        }
        for (const plugin::OptionEntryReg& entry : registry_.option_entry_regs()) {
            if (entry.host != host) continue;
            if (!plugin::when_ok(entry.when, plugin::Context{})) continue;
            const QString area = QString::fromStdString(entry.area);
            QComboBox* combo = page->plugin_option_combo(area);
            if (combo == nullptr) {
                combo = new QComboBox(page);
                combo->setObjectName(QStringLiteral("plugin_area_") + area);
                if (page->action_bar()->layout() != nullptr) {
                    page->action_bar()->layout()->addWidget(combo);
                }
                page->set_plugin_option_combo(area, combo);
            }
            combo->addItem(QString::fromStdString(entry.value));
            ++plugin_slots_rendered_;
            log_line(xrkit::shell::tr_zh("插件槽位：%1 → 下拉条目 %2（area=%3，%4）")
                         .arg(QString::fromStdString(host))
                         .arg(QString::fromStdString(entry.value))
                         .arg(area)
                         .arg(QString::fromStdString(entry.plugin)));
        }

        for (const plugin::PanelReg* panel : registry_.panels_for(host)) {
            auto* container = make_host_widget();
            QWidget* built = nullptr;
            bool panel_threw = false;
            std::string panel_exception;
            {
                plugin::UiPanelScope panel_scope(
                    container, page != nullptr ? page->page_id().toStdString()
                                               : std::string(),
                    &registry_);
                try {
                    built = reinterpret_cast<QWidget*>(panel->builder(container));
                } catch (const std::exception& exc) {
                    panel_threw = true;
                    panel_exception = exc.what() != nullptr ? exc.what() : "";
                } catch (...) {
                    panel_threw = true;
                    panel_exception = "(非 std::exception 的 C++ 异常)";
                }
            }
            if (panel_threw) {
                // 一票否决：抛在半途的 builder 可能已经往 container 里塞了半截控件
                container->deleteLater();
                log_line(xrkit::shell::tr_zh("插件面板「%1」（%2）构建异常：%3 —— 该面板跳过")
                             .arg(QString::fromStdString(panel->title))
                             .arg(QString::fromStdString(panel->plugin))
                             .arg(QString::fromStdString(panel_exception)));
                continue;
            }
            if (built != nullptr && built != container) {
                auto* outer = new QVBoxLayout(container);
                outer->setContentsMargins(0, 0, 0, 0);
                outer->addWidget(built);
            }
            QLayout* placed = container->layout();
            if (built == nullptr && (placed == nullptr || placed->count() == 0)) {
                container->deleteLater();
                log_line(xrkit::shell::tr_zh("插件面板「%1」（%2）没造出控件，已跳过")
                             .arg(QString::fromStdString(panel->title))
                             .arg(QString::fromStdString(panel->plugin)));
                continue;
            }
            QWidget* widget = container;
            widget->setObjectName(QStringLiteral("plugin_panel_") +
                                  QString::fromStdString(panel->title));
            if (page->body()->layout() == nullptr) new QVBoxLayout(page->body());
            page->body()->layout()->addWidget(widget);
            ++plugin_slots_rendered_;
            log_line(xrkit::shell::tr_zh("插件槽位：%1 → 面板 %2（%3）")
                         .arg(QString::fromStdString(host))
                         .arg(QString::fromStdString(panel->title))
                         .arg(QString::fromStdString(panel->plugin)));
        }
    }

    // ⑤ Hub 插件页（tool）：**在本函数开头**已经按 owner 注册进同一张页表并 `sync_pages()`
    //   过了（P1 起与内置页同一条路）—— 这里只把它记进日志，让"注册→消费"在日志里对得上。
    for (int i = 0; i < page_count(); ++i) {
        if (page_kind(i) == PageKind::Builtin) continue;
        ++plugin_slots_rendered_;
        log_line(xrkit::shell::tr_zh("插件页：%1（%2）").arg(page_title(i)).arg(page_owner(i)));
    }
    render_host_menu_items();
}

void Hub::recover_plugin_updates() {
    const std::string plugins_dir = plugin_dir_.toStdString();
    for (const xrkit::core::PendingPluginUpdate& item :
         xrkit::core::pending_plugin_updates(plugins_dir)) {
        bool failed = false;
        for (const xrkit::plugin::RegistrationError& error : plugin_errors_) {
            if (error.plugin.find(item.key) != std::string::npos ||
                error.message.find(item.key) != std::string::npos) {
                failed = true;
                break;
            }
        }
        xrkit::core::PluginUpdatePlan plan;
        plan.plugins_dir = plugins_dir;
        plan.target_dir = item.target;
        plan.transaction = item.transaction;
        plan.disabled_key = item.key;
        const xrkit::core::UpdateResult result =
            (!item.was_enabled || !failed)
                ? xrkit::core::plugin_update_commit(plan)
                : xrkit::core::plugin_update_rollback(plan);
        log_line(xrkit::shell::tr_zh("插件更新恢复：%1 ⇒ %2（%3）")
                     .arg(QString::fromStdString(item.key),
                          failed ? xrkit::shell::tr_zh("回滚") : xrkit::shell::tr_zh("提交"),
                          result.ok ? QStringLiteral("ok")
                                    : QString::fromStdString(result.error)));
    }
}

void Hub::render_host_menu_items() {
    for (QAction* action : plugin_host_actions_) {
        if (action != nullptr) {
            action->setVisible(false);
            action->deleteLater();
        }
    }
    plugin_host_actions_.clear();
    struct Slot {
        QMenu* menu;
        const char* location;
    };
    const Slot menu_slots[] = {{help_menu_, "help"}, {tools_menu_, "tools"}};
    for (const Slot& slot : menu_slots) {
        if (slot.menu == nullptr) continue;
        for (const plugin::CommandReg* command :
             registry_.menu_items_for("main", slot.location)) {
            auto* action = slot.menu->addAction(QString::fromStdString(command->label));
            action->setObjectName(QStringLiteral("plugin_host_") +
                                   QString::fromStdString(command->id));
            const std::string plugin = command->plugin;
            const std::string label = command->label;
            const plugin::CommandHandler handler = command->handler;
            QObject::connect(action, &QAction::triggered, this,
                             [this, plugin, label, handler] {
                                 registry_.invoke(plugin, label, handler);
                             });
            plugin_host_actions_.append(action);
            ++plugin_slots_rendered_;
            log_line(xrkit::shell::tr_zh("插件菜单：%1 → %2（%3）")
                         .arg(QString::fromUtf8(slot.location))
                         .arg(QString::fromStdString(label))
                         .arg(QString::fromStdString(plugin)));
        }
    }
}

namespace {
void dump_plugin_files(const QString& dir) {
    QFile out(QDir::temp().filePath(QStringLiteral("plugin_files.txt")));
    if (!out.open(QIODevice::Append | QIODevice::Text)) return;
    out.write(QStringLiteral("== dir=%1 ==\n").arg(dir).toUtf8());
    QDirIterator it(dir, QDir::Files, QDirIterator::NoIteratorFlags);
    while (it.hasNext()) {
        const QString path = it.next();
        const QFileInfo info(path);
        if (info.suffix().compare(QStringLiteral("py"), Qt::CaseInsensitive) != 0) continue;
        QFile f(path);
        QString digest = xrkit::shell::tr_zh("(打不开)");
        if (f.open(QIODevice::ReadOnly)) {
            QCryptographicHash hash(QCryptographicHash::Sha256);
            hash.addData(&f);
            digest = QString::fromLatin1(hash.result().toHex());
        }
        out.write(QStringLiteral("%1 size=%2 mtime=%3 sha256=%4\n")
                      .arg(info.fileName())
                      .arg(info.size())
                      .arg(info.lastModified().toString(Qt::ISODateWithMs))
                      .arg(digest)
                      .toUtf8());
    }
}
}  // namespace

void Hub::load_plugins(const QString& plugin_dir) {
    // ⑫12.4：插件注册期的非法寻址要在 **Hub 启动时可见** —— 这里做三件事：
    // ① 真去加载（失败不阻塞启动）；② 把错误逐条打进日志栏；③ 状态栏给一句汇总。
    // 无 Qt 的 UI 工厂这一版先传 nullptr（16 方法的 Qt 实现是下一步）：
    // 插件照样能注册命令/格式/下拉条目/比较模式，只是暂时造不出控件。
    const QString dir = plugin_dir.isEmpty()
                            ? QDir(xrkit::core::app_dir().c_str()).filePath(QStringLiteral("plugins"))
                            : plugin_dir;
    plugin_dir_ = dir;
    {
        const QString crash_reason = plugin_manager_launch_reason(previous_crashed_, 0, 0);
        if (!crash_reason.isEmpty()) launch_plugin_manager(crash_reason);
    }
    plugin_ui_installed_ = true;
    dump_plugin_files(dir);
    xrkit::plugin::load_all_plugins_from_dir(dir.toUtf8().toStdString(), registry_);
    plugin_errors_ = registry_.registration_errors();
    disabled_plugins_ = xrkit::plugin::disabled_python_plugins();

    for (const xrkit::plugin::RegistrationError& error : plugin_errors_) {
        log_line(xrkit::shell::tr_zh("插件问题：%1 —— %2")
                     .arg(QString::fromStdString(error.plugin))
                     .arg(QString::fromStdString(error.message)));
    }
    if (plugin_errors_.empty()) {
        plugin_notice_ = xrkit::shell::tr_zh("插件：无（目录 %1）").arg(QDir::toNativeSeparators(dir));
    } else {
        plugin_notice_ = xrkit::shell::tr_zh("插件：%1 个问题（详见日志）").arg(plugin_errors_.size());
    }
    log_line(plugin_notice_);
    if (status_label_ != nullptr && !plugin_errors_.empty()) status_label_->setText(plugin_notice_);
    if (!disabled_plugins_.empty()) {
        log_line(xrkit::shell::tr_zh("插件：%1 个因缺前置被自动禁用（详见插件管理器）")
                     .arg(disabled_plugins_.size()));
    }
    {
        const QString reason = plugin_manager_launch_reason(
            false, static_cast<int>(plugin_errors_.size()),
            static_cast<int>(disabled_plugins_.size()));
        if (!reason.isEmpty() && !launch_plugin_manager(reason) && !disabled_plugins_.empty() &&
            qEnvironmentVariableIsEmpty("XRKIT_SMOKE")) {
            QTimer::singleShot(0, this, [this]() { show_plugin_manager(); });
        }
    }
    render_plugin_slots();
}

QString Hub::plugin_manager_path() const {
    const QString env = qEnvironmentVariable("XRKIT_PLUGIN_MANAGER");
    if (!env.isEmpty() && QFileInfo::exists(env)) return env;
    const QString base = QString::fromStdString(xrkit::core::app_dir());
    const QStringList candidates = {
        base + QStringLiteral("/xrkit_plugin_manager.exe"),
        base + QStringLiteral("/tools/xrkit_plugin_manager.exe"),
        base + QStringLiteral("/../xrkit_plugin_manager.exe"),
    };
    for (const QString& path : candidates) {
        if (QFileInfo::exists(path)) return QFileInfo(path).absoluteFilePath();
    }
    return QString();
}

bool Hub::launch_plugin_manager(const QString& reason, bool force) {
    if (!force && plugin_manager_launched_) return true;
    if (!qEnvironmentVariableIsEmpty("XRKIT_PLUGIN_MANAGER_DRY_RUN")) {
        log_line(QStringLiteral("PLUGIN-MANAGER dry-run reason=%1 dir=%2")
                     .arg(reason, QDir::toNativeSeparators(plugin_dir_)));
        plugin_manager_launched_ = true;
        return true;
    }
    if (!qEnvironmentVariableIsEmpty("XRKIT_SMOKE")) return false;  // 离屏自检不弹
    if (!qEnvironmentVariableIsEmpty("XRKIT_NO_PLUGIN_MANAGER")) return false;
    const QString exe = plugin_manager_path();
    if (exe.isEmpty()) {
        log_line(xrkit::shell::tr_zh("插件管理器程序不存在（xrkit_plugin_manager.exe）—— 回退内置对话框"));
        return false;
    }
    QStringList args;
    if (!plugin_dir_.isEmpty()) args << QStringLiteral("--plugins") << plugin_dir_;
    if (!reason.isEmpty()) args << QStringLiteral("--reason") << reason;
    if (!QProcess::startDetached(exe, args)) {
        log_line(xrkit::shell::tr_zh("插件管理器启动失败：%1").arg(QDir::toNativeSeparators(exe)));
        return false;
    }
    plugin_manager_launched_ = true;
    log_line(xrkit::shell::tr_zh("已打开独立插件管理器：%1%2")
                 .arg(QDir::toNativeSeparators(exe),
                      reason.isEmpty() ? QString()
                                       : QStringLiteral("（%1）").arg(reason)));
    return true;
}

void Hub::show_plugin_manager() {
    QDialog dlg(this);
    dlg.setWindowTitle(xrkit::shell::tr_zh("插件管理器"));
    dlg.setModal(true);
    auto* layout = new QVBoxLayout(&dlg);
    if (disabled_plugins_.empty()) {
        auto* idle = new QLabel(
            xrkit::shell::tr_zh("本次启动没有被自动禁用的插件。\n已加载 Python 插件：%1 个")
                .arg(static_cast<int>(xrkit::plugin::loaded_python_plugin_count())),
            &dlg);
        idle->setWordWrap(true);
        layout->addWidget(idle);
    } else {
        auto* head = new QLabel(
            xrkit::shell::tr_zh("以下插件因缺少前置已自动禁用（本次启动不会加载）："), &dlg);
        head->setWordWrap(true);
        layout->addWidget(head);
    }

    for (const xrkit::plugin::PluginDisabledInfo& info : disabled_plugins_) {
        const QString title = QString::fromStdString(
            info.name.empty() ? info.id : info.name);
        auto* box = new QGroupBox(title, &dlg);
        auto* box_layout = new QVBoxLayout(box);
        auto* meta = new QLabel(
            xrkit::shell::tr_zh("id：%1　版本：%2　文件：%3")
                .arg(QString::fromStdString(info.id),
                     QString::fromStdString(info.version),
                     QString::fromStdString(info.owner)),
            box);
        meta->setWordWrap(true);
        box_layout->addWidget(meta);
        QStringList lines;
        for (const xrkit::plugin::PluginMissingDep& miss : info.missing) {
            lines << xrkit::shell::tr_zh("缺少前置：<b>%1</b>（要求 %2）—— %3")
                         .arg(QString::fromStdString(miss.id),
                              QString::fromStdString(miss.range),
                              QString::fromStdString(miss.detail));
        }
        auto* missing = new QLabel(lines.join(QStringLiteral("<br>")), box);
        missing->setTextFormat(Qt::RichText);
        missing->setWordWrap(true);
        box_layout->addWidget(missing);
        if (!info.repo.empty()) {
            auto* repo = new QLabel(
                xrkit::shell::tr_zh("来源：<a href=\"%1\">%1</a>")
                    .arg(QString::fromStdString(info.repo)),
                box);
            repo->setTextFormat(Qt::RichText);
            repo->setOpenExternalLinks(true);
            repo->setWordWrap(true);
            box_layout->addWidget(repo);
        }
        layout->addWidget(box);
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, &dlg);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    layout->addWidget(buttons);
    dlg.resize(xrkit::core::px(620), dlg.sizeHint().height());
    dlg.exec();
}

}  // namespace xrkit::shell
