// 控件门面的 Qt 实现，负责句柄、回调和字符串的转换。
// 控件语义由 plugin_ui.cpp 统一实现。
// 宿主负责排版，控件自动放入父容器布局；回调盒与进程同寿。
// ask_* 对话框会阻塞，只在用户触发时执行。

#include "plugin_ui.h"
#include "i18n.h"

#include "drop_filter.h"
#include "drop_zone.h"
#include "facade_tree.h"
#include "plugin_context_menu.h"
#include "scroll_viewport.h"
#include "task_shell.h"
#include "virtual_list.h"

#include "xrkit/core/theme.h"
#include "xrkit/engine/plugin/widget_facade.h"
#include "xrkit/engine/plugin/net_prompt.h"

#include <QCheckBox>
#include <functional>
#include <QCoreApplication>
#include <QThread>
#include <QTimer>
#include <QComboBox>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QUrl>

#include "font_picker.h"
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QTabWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QSplitter>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// 除 install_qt_ui_facade 外，本文件符号均为内部实现。
namespace xrkit::shell {
namespace {

// 对话框参数的纯转换函数。
// filetypes 每行格式为“说明|模式1 模式2”，转换为 Qt 过滤串。
QStringList qt_name_filters(const std::string& filetypes) {
    QStringList out;
    if (filetypes.empty()) return out;
    // 逐条按 `\n` 切；每条形如 `<说明>|<模式1> <模式2>`（多模式用空格分隔，Qt 用空格分隔）。
    const QStringList rows = QString::fromStdString(filetypes).split(QLatin1Char('\n'),
                                                                     Qt::SkipEmptyParts);
    for (const QString& row : rows) {
        const int bar = row.indexOf(QLatin1Char('|'));
        if (bar < 0) continue;   // 跳过格式不完整的行
        const QString label = row.left(bar).trimmed();
        const QString patterns = row.mid(bar + 1).trimmed();
        if (patterns.isEmpty()) continue;
        out << QStringLiteral("%1 (%2)").arg(label, patterns);
    }
    return out;
}

// 宿主记住的上次目录，两个对话框共用；为空时使用 Qt 默认起点。
QString& last_dialog_dir() {
    static QString* instance = new QString();
    return *instance;
}

void widget_facade_remember_dir(const QString& dir) {
    if (!dir.isEmpty()) last_dialog_dir() = dir;
}

// 计算对话框起点目录：优先显式目录，其次上次目录。
QString qt_start_dir(const std::string& initialdir) {
    const QString wanted = QString::fromStdString(initialdir).trimmed();
    if (!wanted.isEmpty()) {
        if (QFileInfo(wanted).isDir()) return wanted;
        return QFileInfo(wanted).absolutePath();   // 传入文件时取其所在目录
    }
    return last_dialog_dir();
}

}  // namespace（`qt_*` 那批纯转换函数）

const stk_ui* table() { return qt_plugin_ui(); }

// 宿主侧回调盒状态，均与控件同寿。
// 拖放过滤器先安装转发 handler，回调盒中再保存实际回调。
struct MenuBox {
    std::function<void(const std::string&)> fn;
};

struct MessageBox {
    std::function<void(const std::string&)> fn;
};

struct DropBox {
    std::function<void(const std::vector<std::string>&)> handler;
    FileDropFilter* filter = nullptr;
};

std::map<void*, DropBox*>& drop_boxes() {
    static std::map<void*, DropBox*>* instance = new std::map<void*, DropBox*>();
    return *instance;
}

// 插件创建的树和列表使用独立的拖放回调表，与 drop_zone 分开登记。
std::map<void*, DropBox*>& drag_boxes() {
    static std::map<void*, DropBox*>* instance = new std::map<void*, DropBox*>();
    return *instance;
}

// 为树或列表句柄设置落下回调，传空回调表示撤销。
void set_drag_handler(plug::UiHandle handle, std::function<void(const std::vector<std::string>&)> on_drop) {
    if (handle == nullptr) return;
    auto it = drag_boxes().find(handle);
    if (it == drag_boxes().end() || it->second == nullptr) return;
    it->second->handler = std::move(on_drop);
}

// 为树或列表安装拖放过滤器：树挂在树控件上，列表挂在 VirtualList 上。
void attach_drag_drop(QWidget* target, plug::UiHandle handle) {
    if (target == nullptr || handle == nullptr) return;
    auto* box = new DropBox;   // 进程级保活
    box->filter = new FileDropFilter(
        [box](const QStringList& paths) {
            if (box->handler == nullptr) return;
            std::vector<std::string> out;
            out.reserve(static_cast<size_t>(paths.size()));
            for (const QString& path : paths) out.push_back(path.toStdString());
            box->handler(out);
        },
        target);
    box->filter->attach(target);
    drag_boxes()[handle] = box;
}

std::map<void*, TaskShell*>& task_shells() {
    static std::map<void*, TaskShell*>* instance = new std::map<void*, TaskShell*>();
    return *instance;
}

// 任务壳登记表会被工作线程读取，因此访问需要加锁。
std::mutex& task_shells_mutex() {
    static std::mutex* instance = new std::mutex();
    return *instance;
}

TaskShell* task_of(plug::UiHandle panel) {
    std::lock_guard<std::mutex> lock(task_shells_mutex());
    const auto it = task_shells().find(panel);
    return it == task_shells().end() ? nullptr : it->second;
}

// 画布句柄到视口的映射，单线程访问
std::map<void*, ScrollViewport*>& viewports() {
    static std::map<void*, ScrollViewport*>* instance = new std::map<void*, ScrollViewport*>();
    return *instance;
}

ScrollViewport* viewport_of(plug::UiHandle body) {
    const auto it = viewports().find(body);
    return it == viewports().end() ? nullptr : it->second;
}

// 安装门面的线程作为 UI 线程
std::thread::id& ui_thread_id() {
    static std::thread::id instance;
    return instance;
}

stk_widget* wrap(QWidget* widget) { return reinterpret_cast<stk_widget*>(widget); }

// 句柄活性注册表：每个发出的句柄登记 QPointer，用于判断控件是否仍然存在。
// 未登记的句柄按非空判断；已死亡条目保留，避免悬垂句柄回退为有效。
std::unordered_map<plug::UiHandle, QPointer<QWidget>>& handle_registry() {
    static std::unordered_map<plug::UiHandle, QPointer<QWidget>>* instance =
        new std::unordered_map<plug::UiHandle, QPointer<QWidget>>();
    return *instance;
}

bool handle_alive(plug::UiHandle handle) {
    if (handle == nullptr) return false;
    const auto it = handle_registry().find(handle);
    if (it == handle_registry().end()) return true;   // 未登记句柄按非空处理
    return !it->second.isNull();
}

QWidget* unwrap(plug::UiHandle handle) {
    // 已登记句柄销毁后返回 nullptr
    if (handle != nullptr) {
        const auto it = handle_registry().find(handle);
        if (it != handle_registry().end() && it->second.isNull()) return nullptr;
    }
    return reinterpret_cast<QWidget*>(handle);
}

plug::UiHandle handle_of(stk_widget* widget) {
    const plug::UiHandle handle = reinterpret_cast<plug::UiHandle>(widget);
    if (widget != nullptr) {
        handle_registry()[handle] = QPointer<QWidget>(reinterpret_cast<QWidget*>(widget));
    }
    return handle;
}

// 宿主创建的页容器也登记到句柄表，并覆盖已有条目。
void adopt_host_widget(void* widget) {
    if (widget == nullptr) return;
    const plug::UiHandle handle = reinterpret_cast<plug::UiHandle>(widget);
    handle_registry()[handle] = QPointer<QWidget>(reinterpret_cast<QWidget*>(widget));
}

QWidget* make_host_widget() {
    auto* widget = new QWidget;
    adopt_host_widget(widget);
    return widget;
}

// 当前面板根（引擎层记的）：`parent == nullptr` 时落在这里（见 ui_facade.h 口径 ③）
namespace {
std::function<void(const char*, int, const char*)>& menu_ready_hook_storage() {
    static std::function<void(const char*, int, const char*)> hook;
    return hook;
}
}  // namespace

void set_menu_ready_hook(std::function<void(const char*, int, const char*)> hook) {
    menu_ready_hook_storage() = std::move(hook);
}

void notify_menu_ready(const char* menu_id, int actions, const char* page) {
    if (menu_ready_hook_storage()) menu_ready_hook_storage()(menu_id, actions, page);
}

QWidget* resolve_parent(plug::UiHandle parent) {
    QWidget* widget = unwrap(parent);
    QWidget* resolved = widget;
    if (resolved == nullptr) resolved = unwrap(plug::current_panel_root());
    // 每次解析记录 trace，区分根地址和句柄状态。
    {
        QWidget* root = unwrap(plug::current_panel_root());
        const plug::UiHandle raw_root = plug::current_panel_root();
        bool root_in_reg = false;
        bool root_stale = false;
        if (raw_root != nullptr) {
            const auto it = handle_registry().find(raw_root);
            root_in_reg = it != handle_registry().end();
            root_stale = root_in_reg && it->second.isNull();
        }
        trace_page_event(
            "resolve",
            QStringLiteral("parent_arg=%1 resolved=%2 current_root=%3 same=%4 "
                           "thread_std=%5 root_in_reg=%6 root_stale=%7")
                .arg(reinterpret_cast<quintptr>(widget), 0, 16)
                .arg(reinterpret_cast<quintptr>(resolved), 0, 16)
                .arg(reinterpret_cast<quintptr>(root), 0, 16)
                .arg(resolved != nullptr && resolved == root ? 1 : 0)
                .arg(QString::number(std::hash<std::thread::id>{}(
                    std::this_thread::get_id())))
                .arg(root_in_reg ? 1 : 0)
                .arg(root_stale ? 1 : 0)
                .toStdString());
    }
    return resolved;
}

// 宿主负责排版，控件自动放入父容器纵向布局。
// 标签和输入框组合为 field_row，与内置页使用同一套机制。
bool is_field_input(QWidget* widget) {
    // 与 `DropZones::attach_row` 的处理器同一类：只认"能装一行文本路径"的输入框
    return qobject_cast<QLineEdit*>(widget) != nullptr;
}

void place(QWidget* parent, QWidget* child) {
    if (parent == nullptr || child == nullptr) {
        // 空父时记录 trace，区分未创建和创建后未挂载。
        const plug::UiHandle raw_root = plug::current_panel_root();
        bool root_stale = false;
        if (raw_root != nullptr) {
            const auto it = handle_registry().find(raw_root);
            root_stale = it != handle_registry().end() && it->second.isNull();
        }
        trace_page_event("place_null",
                         QStringLiteral("parent=%1 child=%2 root=%3 root_stale=%4")
                             .arg(reinterpret_cast<quintptr>(parent), 0, 16)
                             .arg(reinterpret_cast<quintptr>(child), 0, 16)
                             .arg(reinterpret_cast<quintptr>(raw_root), 0, 16)
                             .arg(root_stale ? 1 : 0)
                             .toStdString());
        return;
    }
    const int before = parent->layout() != nullptr ? parent->layout()->count() : -1;
    // 行容器（ui.row）自带 QHBoxLayout：直接横排，不要再建 QVBoxLayout（Qt 会拒绝第二个 layout）。
    if (auto* hbox = qobject_cast<QHBoxLayout*>(parent->layout())) {
        hbox->addWidget(child);
        trace_page_event(
            "place_row",
            QStringLiteral("parent=%1 before=%2 child=%3 after=%4")
                .arg(reinterpret_cast<quintptr>(parent), 0, 16)
                .arg(before)
                .arg(reinterpret_cast<quintptr>(child), 0, 16)
                .arg(hbox->count())
                .toStdString());
        return;
    }
    auto* layout = qobject_cast<QVBoxLayout*>(parent->layout());
    if (layout == nullptr) {
        layout = new QVBoxLayout(parent);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(core::px(6));
    }
    // 上一件是标签、这一件是输入框 ⇒ 两件成组为一行（顺序不变：标签在左、输入框吃剩余宽度）
    if (layout->count() > 0) {
        QLayoutItem* last = layout->itemAt(layout->count() - 1);
        QWidget* previous = last != nullptr ? last->widget() : nullptr;
        if (previous != nullptr && qobject_cast<QLabel*>(previous) != nullptr &&
            is_field_input(child) && previous->objectName() != QStringLiteral("field_row")) {
            auto* row = new QWidget;
            auto* row_layout = new QHBoxLayout(row);
            row_layout->setContentsMargins(0, 0, 0, 0);
            row_layout->setSpacing(core::px(6));
            layout->removeWidget(previous);
            row_layout->addWidget(previous);
            row_layout->addWidget(child, 1);
            DropZones zones;
            zones.attach_row(row, parent);
            layout->addWidget(row);
            return;
        }
    }
    layout->addWidget(child);
    trace_page_event(
        "place",
        QStringLiteral("parent=%1 layout=%2 before=%3 child=%4 after=%5")
            .arg(reinterpret_cast<quintptr>(parent), 0, 16)
            .arg(parent->layout() != nullptr
                     ? QString::fromLatin1(parent->layout()->metaObject()->className())
                     : QStringLiteral("none"))
            .arg(before)
            .arg(reinterpret_cast<quintptr>(child), 0, 16)
            .arg(parent->layout() != nullptr ? parent->layout()->count() : -1)
            .toStdString());
}

// 回调盒：保活 std::function，并转换为 C ABI 的函数指针加 user 指针。
struct ClickBox {
    std::function<void()> fn;
};
struct ToggleBox {
    std::function<void(bool)> fn;
};
struct ChangeBox {
    std::function<void(const std::string&)> fn;
};

template <typename T>
T* keep(std::unique_ptr<T> box) {
    // 回调盒与进程同寿，容器为静态对象以规避析构顺序问题。
    static std::vector<std::unique_ptr<T>>* kept = new std::vector<std::unique_ptr<T>>();
    kept->push_back(std::move(box));
    return kept->back().get();
}

void on_click_trampoline(void* user) {
    auto* box = static_cast<ClickBox*>(user);
    if (box != nullptr && box->fn) box->fn();
}

void on_toggle_trampoline(void* user, const char* value) {
    auto* box = static_cast<ToggleBox*>(user);
    if (box != nullptr && box->fn) box->fn(value != nullptr && std::string(value) == "1");
}

void on_change_trampoline(void* user, const char* value) {
    auto* box = static_cast<ChangeBox*>(user);
    if (box != nullptr && box->fn) box->fn(value == nullptr ? std::string() : std::string(value));
}

void on_file_trampoline(void* user, const char* path) {
    auto* box = static_cast<ChangeBox*>(user);
    if (box != nullptr && box->fn) box->fn(path == nullptr ? std::string() : std::string(path));
}

// ── 18 个方法（名字与 ui_facade.h 的字段一一对应；顺序也必须一致）──────────────
const plug::UiFacade kQtFacade = {
    /* label */
    [](plug::UiHandle parent, const std::string& text, const std::string& style) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created = table()->label(nullptr, wrap(host), text.c_str(), style.c_str());
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* button */
    [](plug::UiHandle parent, const std::string& text, std::function<void()> on_click, int width,
       const std::string& style, bool enabled) {
        QWidget* host = resolve_parent(parent);
        auto* box = keep(std::make_unique<ClickBox>(ClickBox{std::move(on_click)}));
        stk_widget* created = table()->button(nullptr, wrap(host), text.c_str(),
                                              on_click_trampoline, box, style.c_str(),
                                              enabled ? 1 : 0);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* row */
    [](plug::UiHandle parent, const std::string& side, const std::string& fill, bool expand,
       int padx, int pady) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created = table()->row(nullptr, wrap(host), side.c_str(), fill.c_str(),
                                           expand ? 1 : 0, padx, pady);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* checkbox */
    [](plug::UiHandle parent, const std::string& text, std::function<void(bool)> on_toggle) {
        QWidget* host = resolve_parent(parent);
        auto* box = keep(std::make_unique<ToggleBox>(ToggleBox{std::move(on_toggle)}));
        stk_widget* created = table()->checkbox(nullptr, wrap(host), text.c_str(),
                                                on_toggle_trampoline, box);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* entry */
    [](plug::UiHandle parent, const std::string& initial, int width, bool password) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created = table()->entry(nullptr, wrap(host), initial.c_str(), width,
                                             password ? "1" : nullptr);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* entry_on_change：输入变化 ⇒ 回调当前文本（换行不是问题，单行控件） */
    [](plug::UiHandle widget, std::function<void(const std::string&)> on_change) {
        auto* edit = qobject_cast<QLineEdit*>(unwrap(widget));
        if (edit == nullptr) return;
        // 回调盒与控件同寿，由 Qt 对象树负责收尾
        auto* box = new std::function<void(const std::string&)>(std::move(on_change));
        QObject::connect(edit, &QLineEdit::textChanged, edit,
                         [box](const QString& text) {
                             if (box != nullptr && *box) (*box)(text.toStdString());
                         });
    },
    /* text */
    [](plug::UiHandle parent, int height, int width, const std::string& wrap_mode) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created =
            table()->text(nullptr, wrap(host), height, width, wrap_mode.c_str());
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* combo */
    [](plug::UiHandle parent, const std::vector<std::string>& values,
       std::function<void(const std::string&)> on_change) {
        QWidget* host = resolve_parent(parent);
        std::vector<const char*> raw;
        raw.reserve(values.size());
        for (const std::string& value : values) raw.push_back(value.c_str());
        auto* box = keep(std::make_unique<ChangeBox>(ChangeBox{std::move(on_change)}));
        stk_widget* created =
            table()->combo(nullptr, wrap(host), raw.empty() ? nullptr : raw.data(),
                           static_cast<int>(raw.size()), on_change_trampoline, box);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* drop_box */
    [](plug::UiHandle parent, std::function<void(const std::string&)> on_file,
       const std::string& placeholder, int width) {
        QWidget* host = resolve_parent(parent);
        auto* box = keep(std::make_unique<ChangeBox>(ChangeBox{std::move(on_file)}));
        // width 按契约传入，大于 0 时设置最大宽度。
        stk_widget* created = table()->drop_box(nullptr, wrap(host), on_file_trampoline, box,
                                                placeholder.c_str(), width);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* pack */
    [](plug::UiHandle parent, plug::UiHandle child, const std::string& side,
       const std::string& fill, bool expand, int padx, int pady) {
        table()->pack(nullptr, wrap(resolve_parent(parent)), wrap(unwrap(child)), side.c_str(),
                      fill.c_str(), expand ? 1 : 0, padx, pady);
    },
    /* text_view */
    [](plug::UiHandle parent, int height, bool mono) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created = table()->text_view(nullptr, wrap(host), height, mono ? 1 : 0);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* progress：进度条（0–100） */
    [](plug::UiHandle parent) {
        QWidget* host = resolve_parent(parent);
        auto* bar = new QProgressBar;
        bar->setRange(0, 100);
        bar->setValue(0);
        place(host, bar);
        return handle_of(wrap(bar));
    },
    /* set_progress：设置进度值并夹取到 0 到 100 */
    [](plug::UiHandle widget, int percent) {
        if (auto* bar = qobject_cast<QProgressBar*>(unwrap(widget))) {
            bar->setValue(std::clamp(percent, 0, 100));
        }
    },
    /* progress_value：读回（判据用） */
    [](plug::UiHandle widget) -> int {
        if (auto* bar = qobject_cast<QProgressBar*>(unwrap(widget))) return bar->value();
        return 0;
    },
    /* set_text */
    [](plug::UiHandle widget, const std::string& text) {
        table()->set_text(nullptr, wrap(unwrap(widget)), text.c_str());
    },
    /* get_text */
    [](plug::UiHandle widget) { return qt_plugin_widget_text(wrap(unwrap(widget))); },
    /* set_enabled */
    [](plug::UiHandle widget, bool enabled) {
        table()->set_state(nullptr, wrap(unwrap(widget)), enabled ? 1 : 0);
    },
    /* combo_value：下拉当前文本（读接口，不走"改"那条路） */
    [](plug::UiHandle widget) {
        if (auto* combo = qobject_cast<QComboBox*>(unwrap(widget))) {
            return combo->currentText().toStdString();
        }
        return std::string();
    },
    /* checkbox_state：勾选框当前勾选态 */
    [](plug::UiHandle widget) {
        if (auto* check = qobject_cast<QCheckBox*>(unwrap(widget))) return check->isChecked();
        return false;
    },
    /* set_checked：写勾选态（P9b；convert 页要用"输出目录非空 ⇒ 取消勾选「备份」"） */
    [](plug::UiHandle widget, bool checked) {
        if (auto* check = qobject_cast<QCheckBox*>(unwrap(widget))) check->setChecked(checked);
    },
    /* combo_set_items：重建下拉项（第 0 项成为当前项；不触发用户回调） */
    [](plug::UiHandle widget, const std::vector<std::string>& values) {
        if (auto* combo = qobject_cast<QComboBox*>(unwrap(widget))) {
            const QSignalBlocker blocker(combo);   // 换项不是用户操作 ⇒ 不回调
            combo->clear();
            for (const std::string& value : values) {
                combo->addItem(QString::fromStdString(value));
            }
            if (combo->count() > 0) combo->setCurrentIndex(0);
        }
    },
    /* alive：已登记句柄查询 QPointer，未登记句柄按非空判断 */
    [](plug::UiHandle widget) { return handle_alive(widget); },
    /* log_append：由外壳安装的日志 sink 处理 */
    nullptr,
    /* ask_yes_no */
    [](const std::string& title, const std::string& message) {
        return table()->ask_yes_no(nullptr, title.c_str(), message.c_str()) != 0;
    },
    /* ask_open_file：使用 filetypes 过滤和 initialdir 起点打开文件选择框 */
    [](const std::string& title, const std::string& filetypes, const std::string& initialdir) {
        QFileDialog dialog(nullptr, QString::fromStdString(title));
        dialog.setFileMode(QFileDialog::ExistingFile);
        dialog.setAcceptMode(QFileDialog::AcceptOpen);
        dialog.setNameFilters(qt_name_filters(filetypes));
        dialog.setDirectory(qt_start_dir(initialdir));
        if (dialog.exec() != QDialog::Accepted) return std::string();
        const QStringList picked = dialog.selectedFiles();
        if (picked.isEmpty()) return std::string();
        widget_facade_remember_dir(QFileInfo(picked.front()).absolutePath());
        return picked.front().toStdString();
    },
    /* ask_save_file：initialfile 非空时预填绝对路径文件名 */
    [](const std::string& title, const std::string& filetypes, const std::string& initialdir,
       const std::string& initialfile) {
        QFileDialog dialog(nullptr, QString::fromStdString(title));
        dialog.setFileMode(QFileDialog::AnyFile);
        dialog.setAcceptMode(QFileDialog::AcceptSave);
        dialog.setNameFilters(qt_name_filters(filetypes));
        const QString start = qt_start_dir(initialdir);
        dialog.setDirectory(start);
        if (!initialfile.empty()) {
            dialog.selectFile(QDir(start).filePath(QString::fromStdString(initialfile)));
        }
        if (dialog.exec() != QDialog::Accepted) return std::string();
        const QStringList picked = dialog.selectedFiles();
        if (picked.isEmpty()) return std::string();
        widget_facade_remember_dir(QFileInfo(picked.front()).absolutePath());
        return picked.front().toStdString();
    },
    /* ask_directory：宿主目录选择对话框 */
    [](const std::string& title) {
        const QString picked =
            QFileDialog::getExistingDirectory(nullptr, QString::fromStdString(title));
        return picked.toStdString();
    },
    /* pick_font：使用宿主的字库选择器，非模态并回调结果 */
    [](const std::string& current, std::function<void(const std::string&)> on_picked) {
        QDialog* dialog = xrkit::shell::make_font_picker(
            nullptr, QString::fromStdString(current), nullptr,
            [on_picked](const QString& path) {
                if (on_picked) on_picked(path.toStdString());
            });
        if (dialog != nullptr) dialog->show();
    },
    /* open_path：使用系统默认方式打开路径 */
    [](const std::string& path) {
        if (path.empty()) return false;
        return QDesktopServices::openUrl(
            QUrl::fromLocalFile(QString::fromStdString(path)));
    },
    /* context_menu：宿主渲染右键菜单，选中后回调标签文本 */
    [](plug::UiHandle widget, const std::vector<std::string>& labels,
       std::function<void(const std::string&)> on_choose) {
        QWidget* target = unwrap(widget);
        if (target == nullptr) return;
        target->setContextMenuPolicy(Qt::CustomContextMenu);
        auto* box = keep(std::make_unique<MenuBox>(MenuBox{std::move(on_choose)}));
        QObject::connect(target, &QWidget::customContextMenuRequested, target,
                         [target, labels, box](const QPoint& pos) {
                             QMenu menu(target);
                             for (const std::string& label : labels) {
                                 QAction* action = menu.addAction(QString::fromStdString(label));
                                 // 连接 action 的 triggered，不依赖 exec 返回值
                                 QObject::connect(action, &QAction::triggered, target,
                                                  [box, label] {
                                                      if (box->fn) box->fn(label);
                                                  });
                             }
                             // 追加其它插件注册的右键命令，与内置页共用实现
                             append_registry_context_items(
                                 &menu, plug::current_page_registry(),
                                 plug::current_page_id(), xrkit::plugin::Context(), target);
                             trace_page_event("menu_build",
                     QStringLiteral("menu_id=context_menu actions=%1")
                         .arg(menu.actions().size())
                         .toStdString());
    const std::string ctx_page = xrkit::plugin::current_page_id();
    notify_menu_ready("context_menu", menu.actions().size(), ctx_page.c_str());
    trace_page_event("menu_ready",
                     QStringLiteral("menu_id=context_menu actions=%1 thread=%2")
                         .arg(menu.actions().size())
                         .arg(reinterpret_cast<quintptr>(QThread::currentThread()))
                         .toStdString());
    trace_page_event("menu_show",
                     QStringLiteral("menu_id=context_menu actions=%1 mode=exec")
                         .arg(menu.actions().size())
                         .toStdString());
    menu.exec(target->mapToGlobal(pos));   // 点空白关掉 ⇒ 无回调
                         });
    },
    /* copy_text：写系统剪贴板（xml 页「复制 ID」；与 C++ 页同一份实现） */
    [](const std::string& text) {
        if (QClipboard* board = QApplication::clipboard()) {
            board->setText(QString::fromStdString(text));
        }
    },
    // 重型 L2 能力：虚拟列表、日志视图、拖放目标、任务壳和线程判定。
    // L1 转发既有控件语义，L2 提供新能力，因此 L2 可以直接使用 Qt。
    // 任务壳的表内方法），宿主此前没有对外入口 ⇒ 实现在外壳这一层，且只碰宿主自己的组件。
    /* list：容器 + `VirtualList` 子件（**单列文本**；多列/三态勾选/行尾✕ 随 TreeView 批）。
       句柄＝容器本身（`pack` 用得上），列表用 objectName 找回来。 */
    [](plug::UiHandle parent, int row_height) {
        QWidget* host = resolve_parent(parent);
        auto* container = new QWidget;
        auto* view = new VirtualList(container);
        if (row_height > 0) view->set_row_height(row_height);
        auto* layout = new QVBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(view);
        // 列表创建后自动安装拖放过滤器，过滤器挂在列表控件上。
        plug::UiHandle handle = handle_of(wrap(container));
        attach_drag_drop(view, handle);
        place(host, container);
        return handle;
    },
    /* list_self_scrolling：自带滚动的长列表区，由容器、视口和 VirtualList 组成 */
    [](plug::UiHandle parent, int min_body_height) {
        QWidget* host = resolve_parent(parent);
        auto* container = new QWidget;
        auto* layout = new QVBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* viewport = new ScrollViewport(container);
        auto* view = new VirtualList;
        if (min_body_height > 0) viewport->set_min_body_height(min_body_height);
        viewport->set_body(view);                       // 画布为列表本身
        viewport->set_self_scrolling_body(true);        // 画布不移动，几何等于视口
        viewport->set_fit(ScrollViewport::Fit::Content);
        viewport->set_offset_delegate([view](int value) { view->set_scroll_top(value); });
        layout->addWidget(viewport);
        // 容器句柄同时登记视口，使 viewport_* 接口可用。
        viewports()[reinterpret_cast<void*>(container)] = viewport;
        // 自带滚动列表同样安装拖放过滤器
        plug::UiHandle handle = handle_of(wrap(container));
        attach_drag_drop(view, handle);
        place(host, container);
        return handle;
    },
    /* button_on_menu：按钮左键动作菜单，回调返回菜单项下标 */
    [](plug::UiHandle button, const std::vector<std::string>& items,
       std::function<void(int)> on_choice) {
        auto* widget = qobject_cast<QPushButton*>(unwrap(button));
        if (widget == nullptr || items.empty()) return false;
        auto* menu = new QMenu(widget);
        for (size_t i = 0; i < items.size(); ++i) {
            QAction* action = menu->addAction(QString::fromStdString(items[i]));
            const int index = static_cast<int>(i);
            QObject::connect(action, &QAction::triggered, widget, [on_choice, index]() {
                if (on_choice) on_choice(index);
            });
        }
        trace_page_event("menu_build",
                         QStringLiteral("menu_id=button_on_menu actions=%1")
                             .arg(items.size())
                             .toStdString());
        // 在菜单构建时捕获页面上下文
        const std::string menu_page = xrkit::plugin::current_page_id();
        notify_menu_ready("button_on_menu", static_cast<int>(items.size()), menu_page.c_str());
        trace_page_event("menu_ready",
                         QStringLiteral("menu_id=button_on_menu actions=%1 thread=%2")
                             .arg(items.size())
                             .arg(reinterpret_cast<quintptr>(QThread::currentThread()))
                             .toStdString());
        widget->setMenu(menu);
        trace_page_event("menu_show",
                         QStringLiteral("menu_id=button_on_menu actions=%1 mode=setMenu")
                             .arg(items.size())
                             .toStdString());
        return true;
    },
    /* list_set_row_count */
    [](plug::UiHandle list, int rows) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return;
        auto* view = container->findChild<VirtualList*>();
        if (view == nullptr) return;
        view->set_row_count(rows);
        view->refresh();
        // 自带滚动列表直接更新内部视口的内容高度
        if (auto* inner = container->findChild<ScrollViewport*>()) {
            inner->set_min_body_height(view->content_height());
            inner->sync_layout();
            return;
        }
        // 将内容高度交给最近的祖先视口，使长列表自动可滚动。
        for (QWidget* ancestor = container->parentWidget(); ancestor != nullptr;
             ancestor = ancestor->parentWidget()) {
            if (auto* viewport = qobject_cast<ScrollViewport*>(ancestor)) {
                viewport->set_min_body_height(view->content_height());
                viewport->sync_layout();
                break;
            }
        }
    },
    /* list_set_row_text：仅对可见行请求行文本 */
    [](plug::UiHandle list, std::function<std::string(int)> provider) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return;
        auto* view = container->findChild<VirtualList*>();
        if (view == nullptr) return;
        if (!provider) {
            view->set_row_text_provider(nullptr);
            return;
        }
        view->set_row_text_provider(
            [provider](int row) { return QString::fromStdString(provider(row)); });
    },
    /* list_row_text（读回：判据用；不改变池子与选中状态） */
    [](plug::UiHandle list, int row) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return std::string();
        auto* view = container->findChild<VirtualList*>();
        return view == nullptr ? std::string() : view->row_text(row).toStdString();
    },
    /* list_select_row */
    [](plug::UiHandle list, int row) {
        QWidget* container = unwrap(list);
        if (container != nullptr) {
            if (auto* view = container->findChild<VirtualList*>()) view->set_selected_row(row);
        }
    },
    /* list_selected_row */
    [](plug::UiHandle list) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return -1;
        auto* view = container->findChild<VirtualList*>();
        return view == nullptr ? -1 : view->selected_row();
    },
    /* list_set_multi：开关多选（控件下限 #2 —— 多选不许退化成单选；关掉 ⇒ 纯单选） */
    [](plug::UiHandle list, bool on) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return;
        if (auto* view = container->findChild<VirtualList*>()) view->set_multi_selection(on);
    },
    /* list_selected_rows：选中集合（升序；「移除」与判据都走它） */
    [](plug::UiHandle list) {
        std::vector<int> rows;
        QWidget* container = unwrap(list);
        if (container == nullptr) return rows;
        auto* view = container->findChild<VirtualList*>();
        if (view == nullptr) return rows;
        for (int row : view->selected_rows()) rows.push_back(row);
        return rows;
    },
    /* list_set_selected_rows：程序化设选中集合（判据/插件都用它；乱序输入按升序收下） */
    [](plug::UiHandle list, std::vector<int> rows) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return;
        auto* view = container->findChild<VirtualList*>();
        if (view == nullptr) return;
        QVector<int> wanted;
        for (int row : rows) wanted.push_back(row);
        view->set_selected_rows(wanted);
    },
    /* list_on_activate：列表激活（双击 / 回车）—— fs 页「双击包列表＝加载」 */
    [](plug::UiHandle list, std::function<void(int)> on_activate) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return;
        if (auto* view = container->findChild<VirtualList*>()) {
            view->set_on_activate(std::move(on_activate));
        }
    },
    /* list_on_drop：设置列表的拖放回调，接收路径列表 */
    [](plug::UiHandle list, std::function<void(const std::vector<std::string>&)> on_drop) {
        set_drag_handler(list, std::move(on_drop));
    },
    /* list_content_height：内容总高（＝行数×行高）—— 宿主页/视口据此撑开滚动范围 */
    [](plug::UiHandle list) {
        QWidget* container = unwrap(list);
        if (container == nullptr) return 0;
        auto* view = container->findChild<VirtualList*>();
        return view == nullptr ? 0 : view->content_height();
    },
    /* log_view：只读多行（复用 `plugin_ui.cpp` 的 text_view），行式追加在下面 */
    [](plug::UiHandle parent, int height) {
        QWidget* host = resolve_parent(parent);
        stk_widget* created = table()->text_view(nullptr, wrap(host), height, 1);
        if (auto* view = qobject_cast<QPlainTextEdit*>(unwrap(created))) view->setReadOnly(true);
        place(host, unwrap(created));
        return handle_of(created);
    },
    /* log_view_append：**一次一行**追加（不重写全文 ⇒ 不 O(n²)、不破坏选中/滚动位置） */
    [](plug::UiHandle view, const std::string& line) {
        if (auto* edit = qobject_cast<QPlainTextEdit*>(unwrap(view))) {
            edit->appendPlainText(QString::fromStdString(line));
        }
    },
    /* log_view_clear */
    [](plug::UiHandle view) {
        if (auto* edit = qobject_cast<QPlainTextEdit*>(unwrap(view))) edit->clear();
    },
    /* log_view_text */
    [](plug::UiHandle view) {
        auto* edit = qobject_cast<QPlainTextEdit*>(unwrap(view));
        return edit == nullptr ? std::string() : edit->toPlainText().toStdString();
    },
    /* drop_zone：容器 + 提示行 + 宿主拖放过滤器（**本地文件才接**，其余给禁止光标） */
    [](plug::UiHandle parent, const std::string& hint) {
        QWidget* host = resolve_parent(parent);
        auto* container = new QWidget;
        container->setObjectName(QStringLiteral("xrkit_facade_drop_zone"));
        auto* layout = new QVBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* label = new QLabel(QString::fromStdString(hint), container);
        label->setWordWrap(true);
        layout->addWidget(label);
        auto* box = new DropBox;   // 与控件同寿
        // 过滤器挂在容器上，随容器生命周期结束。
        box->filter = new FileDropFilter(
            [box](const QStringList& paths) {
                if (box->handler == nullptr) return;
                std::vector<std::string> out;
                out.reserve(static_cast<size_t>(paths.size()));
                for (const QString& path : paths) out.push_back(path.toStdString());
                box->handler(out);
            },
            container);
        box->filter->attach(container);
        drop_boxes()[reinterpret_cast<void*>(container)] = box;
        place(host, container);
        return handle_of(wrap(container));
    },
    /* drop_zone_on_drop */
    [](plug::UiHandle zone, std::function<void(const std::vector<std::string>&)> on_drop) {
        auto it = drop_boxes().find(zone);
        if (it == drop_boxes().end() || it->second == nullptr) return;
        it->second->handler = std::move(on_drop);
    },
    /* task_panel：宿主任务壳（进度 / 消息 / 失败 / 取消 / 状态栏） */
    [](plug::UiHandle parent, bool with_cancel) {
        QWidget* host = resolve_parent(parent);
        auto* shell = new TaskShell(
            host, with_cancel ? TaskShell::CancelButton::Yes : TaskShell::CancelButton::No);
        place(host, shell->panel());
        {
            std::lock_guard<std::mutex> lock(task_shells_mutex());
            task_shells()[reinterpret_cast<void*>(shell->panel())] = shell;
        }
        return handle_of(wrap(shell->panel()));
    },
    /* task_run：worker 在**工作线程**里跑，收到两个 sink（progress 0~100 / message） */
    [](plug::UiHandle panel, const std::string& title,
       std::function<void(plug::UiFacade::TaskProgress, plug::UiFacade::TaskMessage)> worker) {
        TaskShell* shell = task_of(panel);
        // task_run 失败时记录 shell_found、running_before 和 worker_null。
        if (shell == nullptr || !worker) {
            trace_page_event(
                "task_run",
                QStringLiteral("ret=0 shell_found=%1 running_before=-1 worker_null=%2")
                    .arg(shell != nullptr ? 1 : 0)
                    .arg(worker ? 0 : 1)
                    .toStdString());
            return false;
        }
        trace_page_event(
            "task_run",
            QStringLiteral("ret=? shell_found=1 running_before=%1 worker_null=0")
                .arg(shell->running() ? 1 : 0)
                .toStdString());
        const bool ok =
            shell->run(QString::fromStdString(title),
                       [worker](const ProgressSink& progress, const MessageSink& message) {
                           worker([progress](int percent) { progress(percent); },
                                  [message](const std::string& text) { message(text); });
                       });
        // 记录真实返回值
        trace_page_event(
            "task_run_result",
            QStringLiteral("ret=%1 running_after=%2").arg(ok ? 1 : 0).arg(
                shell->running() ? 1 : 0).toStdString());
        return ok;
    },
    /* task_status */
    [](plug::UiHandle panel) {
        TaskShell* shell = task_of(panel);
        return shell == nullptr ? std::string() : shell->status().toStdString();
    },
    /* task_cancel */
    [](plug::UiHandle panel) {
        if (TaskShell* shell = task_of(panel)) {
            shell->request_cancel(xrkit::shell::tr_zh("插件请求取消"));
        }
    },
    /* task_cancel_requested */
    [](plug::UiHandle panel) {
        TaskShell* shell = task_of(panel);
        return shell != nullptr && shell->cancel_requested();
    },
    /* task_on_message：消息回调排队回主线程执行，回调中可以操作控件 */
    [](plug::UiHandle panel, std::function<void(const std::string&)> handler) {
        TaskShell* shell = task_of(panel);
        if (shell == nullptr) return;
        auto* box = keep(std::make_unique<MessageBox>(MessageBox{std::move(handler)}));
        shell->set_message_handler([box](const QString& text) {
            if (box->fn) box->fn(text.toStdString());
        });
    },
    /* on_ui_thread：以 Qt 事件循环线程为 UI 线程；没有应用实例时返回 true */
    []() {
        QCoreApplication* app = QCoreApplication::instance();
        if (app == nullptr) return true;
        // 同时比较 QThread 和 std::thread::id，避免非 Qt 线程被误判为 UI 线程。
        const bool same_qthread = QThread::currentThread() == app->thread();
        const bool same_std = (ui_thread_id() == std::thread::id())
                                  ? same_qthread
                                  : (std::this_thread::get_id() == ui_thread_id());
        return same_qthread && same_std;
    },
    /* post：任意线程 → UI 线程。qApp 作为上下文：事件排队，不阻塞调用方；
       回调异常只记宿主日志，不穿越 Qt 事件循环。页面销毁后调用方需自行 alive() 检查。 */
    [](std::function<void()> fn) {
        if (!fn) return false;
        QCoreApplication* app = QCoreApplication::instance();
        if (app == nullptr) return false;
        if (QThread::currentThread() == app->thread()) {
            fn();
            return true;
        }
        QMetaObject::invokeMethod(
            app, [fn = std::move(fn)]() mutable { fn(); }, Qt::QueuedConnection);
        return true;
    },
    // 滚动视口和可分栏
    /* viewport：创建容器、ScrollViewport 和画布，句柄指向画布 */
    [](plug::UiHandle parent, int min_body_height) {
        QWidget* host = resolve_parent(parent);
        auto* container = new QWidget;
        auto* layout = new QVBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* viewport = new ScrollViewport(container);
        auto* body = new QWidget;
        viewport->set_body(body);
        viewport->set_fit(ScrollViewport::Fit::Content);
        if (min_body_height > 0) viewport->set_min_body_height(min_body_height);
        auto* body_layout = new QVBoxLayout(body);
        body_layout->setContentsMargins(0, 0, 0, 0);
        body_layout->setSpacing(core::px(6));
        layout->addWidget(viewport);
        viewports()[reinterpret_cast<void*>(body)] = viewport;
        place(host, container);
        return handle_of(wrap(body));
    },
    /* viewport_fit_content：设置静态内容适配模式 */
    [](plug::UiHandle body, bool content_fit) {
        if (ScrollViewport* viewport = viewport_of(body)) {
            viewport->set_fit(content_fit ? ScrollViewport::Fit::Content
                                          : ScrollViewport::Fit::Viewport);
            viewport->sync_layout();
        }
    },
    /* viewport_set_min_body_height */
    [](plug::UiHandle body, int min_body_height) {
        if (ScrollViewport* viewport = viewport_of(body)) {
            viewport->set_min_body_height(min_body_height);
            viewport->sync_layout();
        }
    },
    /* viewport_sync：任何尺寸/内容变化后调一次（1.8 显式整组重排） */
    [](plug::UiHandle body) {
        if (ScrollViewport* viewport = viewport_of(body)) viewport->sync_layout();
    },
    /* viewport_can_scroll */
    [](plug::UiHandle body) {
        ScrollViewport* viewport = viewport_of(body);
        return viewport != nullptr && viewport->can_scroll_vertical();
    },
    /* viewport_scroll_top */
    [](plug::UiHandle body) {
        ScrollViewport* viewport = viewport_of(body);
        return viewport == nullptr ? 0 : viewport->offset_vertical();
    },
    // 可分栏使用 QSplitter，与产品页面保持一致。
    // 拖动时不实时重排，松手后一次布局；每格上限和收起状态由格容器控制。
    /* split：创建可分栏容器 */
    [](plug::UiHandle parent, bool horizontal) {
        QWidget* host = resolve_parent(parent);
        auto* split = new QSplitter(horizontal ? Qt::Horizontal : Qt::Vertical);
        split->setObjectName(QStringLiteral("xrkit_facade_split"));
        split->setChildrenCollapsible(false);   // 收起要么显式做，要么不做（不许拖成 0）
        split->setOpaqueResize(false);          // 松手一次重排（拖的时候不实时改几何）
        place(host, split);
        return handle_of(wrap(split));
    },
    /* split_add_pane：造**新的一格容器**返回给插件（插件往它里面 pack） */
    [](plug::UiHandle split, int minsize) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        if (splitter == nullptr) return plug::kNoWidget;
        auto* cell = new QWidget;
        auto* layout = new QVBoxLayout(cell);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(core::px(6));
        if (minsize > 0) {
            if (splitter->orientation() == Qt::Horizontal) {
                cell->setMinimumWidth(minsize);
            } else {
                cell->setMinimumHeight(minsize);
            }
        }
        splitter->addWidget(cell);
        return handle_of(wrap(cell));
    },
    /* split_set_max_size：每格上限（size<=0 = 不限）——落在格容器的 max 尺寸上 */
    [](plug::UiHandle split, int index, int max_size) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        if (splitter == nullptr || index < 0 || index >= splitter->count()) return;
        QWidget* cell = splitter->widget(index);
        if (cell == nullptr) return;
        if (splitter->orientation() == Qt::Horizontal) {
            cell->setMaximumWidth(max_size > 0 ? max_size : QWIDGETSIZE_MAX);
        } else {
            cell->setMaximumHeight(max_size > 0 ? max_size : QWIDGETSIZE_MAX);
        }
    },
    /* split_set_collapsed：通过隐藏格来收起，恢复显示时还原尺寸 */
    [](plug::UiHandle split, int index, bool collapsed) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        if (splitter == nullptr || index < 0 || index >= splitter->count()) return;
        QWidget* cell = splitter->widget(index);
        if (cell == nullptr) return;
        cell->setVisible(!collapsed);
    },
    /* split_is_collapsed：使用 isHidden 判断收起状态 */
    [](plug::UiHandle split, int index) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        if (splitter == nullptr || index < 0 || index >= splitter->count()) return false;
        QWidget* cell = splitter->widget(index);
        return cell != nullptr && cell->isHidden();
    },
    /* split_pane_count */
    [](plug::UiHandle split) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        return splitter == nullptr ? 0 : splitter->count();
    },
    /* split_sash_pos：用累计尺寸计算分隔条位置，-1 表示不存在 */
    [](plug::UiHandle split, int index) {
        auto* splitter = qobject_cast<QSplitter*>(unwrap(split));
        if (splitter == nullptr || index < 0 || index + 1 >= splitter->count()) return -1;
        const QList<int> sizes = splitter->sizes();
        int pos = 0;
        for (int i = 0; i <= index && i < sizes.size(); ++i) pos += sizes.at(i);
        return pos;
    },
    // 树：多列、懒建、展开态、过滤计数和三态勾选
    // 语义全在 `facade_tree.{h,cpp}`（宿主唯一的实现），这里只做句柄与参数转换。
    /* tabs：标签页容器（fs 页「解包 / 封包」两标签） */
    [](plug::UiHandle parent) {
        QWidget* host = resolve_parent(parent);
        auto* tabs = new QTabWidget;
        tabs->setObjectName(QStringLiteral("xrkit_facade_tabs"));
        place(host, tabs);
        return handle_of(wrap(tabs));
    },
    /* tabs_add_page：加一页 ⇒ 返回**该页容器**（插件往它里面 pack） */
    [](plug::UiHandle tabs, const std::string& title) {
        auto* widget = qobject_cast<QTabWidget*>(unwrap(tabs));
        if (widget == nullptr) return plug::kNoWidget;
        auto* page = new QWidget;
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(core::px(6));
        widget->addTab(page, QString::fromStdString(title));
        return handle_of(wrap(page));
    },
    /* tabs_page_count */
    [](plug::UiHandle tabs) {
        auto* widget = qobject_cast<QTabWidget*>(unwrap(tabs));
        return widget == nullptr ? 0 : widget->count();
    },
    /* tabs_set_current：切到第 index 页（越界不动） */
    [](plug::UiHandle tabs, int index) {
        auto* widget = qobject_cast<QTabWidget*>(unwrap(tabs));
        if (widget != nullptr && index >= 0 && index < widget->count()) {
            widget->setCurrentIndex(index);
        }
    },
    /* tabs_current_index：当前页下标（-1 = 没有） */
    [](plug::UiHandle tabs) {
        auto* widget = qobject_cast<QTabWidget*>(unwrap(tabs));
        return widget == nullptr ? -1 : widget->currentIndex();
    },
    /* tree */
    [](plug::UiHandle parent, const std::vector<plug::UiFacade::TreeColumn>& columns) {
        QWidget* host = resolve_parent(parent);
        auto* tree = new FacadeTree;
        tree->set_columns(columns);
        // 树创建后自动安装拖放过滤器
        plug::UiHandle handle = handle_of(wrap(tree));
        attach_drag_drop(tree, handle);
        place(host, tree);
        return handle;
    },
    /* tree_set_columns：更新列声明和列宽 */
    [](plug::UiHandle tree, const std::vector<plug::UiFacade::TreeColumn>& columns) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_columns(columns);
        }
    },
    /* tree_set_root */
    [](plug::UiHandle tree, const std::vector<plug::UiFacade::TreeNodeSpec>& nodes) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) facade->set_root(nodes);
    },
    /* tree_set_children */
    [](plug::UiHandle tree, const std::string& parent_key,
       const std::vector<plug::UiFacade::TreeNodeSpec>& nodes) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_children(parent_key, nodes);
        }
    },
    /* tree_on_action：设置行尾动作标记和回调 */
    [](plug::UiHandle tree, const std::string& mark,
       std::function<void(const std::string&)> on_action) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_action_mark(mark);
            facade->set_on_action(std::move(on_action));
        }
    },
    /* tree_clear：清空树 */
    [](plug::UiHandle tree) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) facade->clear_all();
    },
    /* tree_row_count */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? 0 : facade->visible_row_count();
    },
    /* tree_keys */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::vector<std::string>() : facade->visible_keys();
    },
    /* tree_set_expanded */
    [](plug::UiHandle tree, const std::string& key, bool expanded) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_expanded(key, expanded);
        }
    },
    /* tree_expanded_keys */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::vector<std::string>() : facade->expanded_keys();
    },
    /* tree_set_checked */
    [](plug::UiHandle tree, const std::string& key, bool checked) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) facade->set_checked(key, checked);
    },
    /* tree_checked */
    [](plug::UiHandle tree, const std::string& key) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade != nullptr && facade->checked_of(key);
    },
    /* tree_checked_keys */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::vector<std::string>() : facade->checked_keys();
    },
    /* tree_partial_keys */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::vector<std::string>() : facade->partial_keys();
    },
    /* tree_set_filter */
    [](plug::UiHandle tree, const std::string& text) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) facade->set_filter(text);
    },
    /* tree_filter_hits */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? 0 : facade->filter_hits();
    },
    /* tree_select */
    [](plug::UiHandle tree, const std::string& key) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) facade->select_key(key);
    },
    /* tree_selected_key */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::string() : facade->selected_key();
    },
    /* tree_selected_keys：当前选中的**一组** key（按树序） */
    [](plug::UiHandle tree) {
        auto* facade = qobject_cast<FacadeTree*>(unwrap(tree));
        return facade == nullptr ? std::vector<std::string>() : facade->selected_keys();
    },
    /* tree_on_expand */
    [](plug::UiHandle tree, std::function<void(const std::string&)> on_expand) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_on_expand(std::move(on_expand));
        }
    },
    /* tree_on_check */
    [](plug::UiHandle tree, std::function<void(const std::string&, bool)> on_check) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_on_check(std::move(on_check));
        }
    },
    /* tree_on_activate */
    [](plug::UiHandle tree, std::function<void(const std::string&)> on_activate) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_on_activate(std::move(on_activate));
        }
    },
    /* tree_on_click：点行身体（宿主只报 key） */
    [](plug::UiHandle tree, std::function<void(const std::string&)> on_click) {
        if (auto* facade = qobject_cast<FacadeTree*>(unwrap(tree))) {
            facade->set_on_click(std::move(on_click));
        }
    },
    /* tree_on_drop：设置树的拖放回调，与 list_on_drop 共用实现 */
    [](plug::UiHandle tree, std::function<void(const std::vector<std::string>&)> on_drop) {
        set_drag_handler(tree, std::move(on_drop));
    },
    // 补充的三件基础原语
    /* set_visible：条件显隐 */
    [](plug::UiHandle widget, bool visible) {
        if (QWidget* target = unwrap(widget)) target->setVisible(visible);
    },
    /* destroy：删控件。只删**门面造出来的**（登记表里有）；宿主句柄一律不受理。
       先 `hide` + 从布局里摘掉，再 `deleteLater` —— 立刻不可见，但不在本轮回合里析构，
       于是"在控件自己的回调里把它删掉"也是安全的。 */
    [](plug::UiHandle widget) {
        if (widget == nullptr) return;
        if (handle_registry().find(widget) == handle_registry().end()) {
            // 宿主自有句柄（面板根）：不受理，也不能替宿主删它的东西。
            trace_page_event("destroy_refused",
                             QStringLiteral("handle=%1 reason=host_widget")
                                 .arg(reinterpret_cast<quintptr>(widget), 0, 16)
                                 .toStdString());
            return;
        }
        if (QWidget* target = unwrap(widget)) {
            target->hide();
            if (QWidget* parent = target->parentWidget()) {
                if (QLayout* layout = parent->layout()) layout->removeWidget(target);
            }
            target->deleteLater();
        }
    },
    /* timer：UI 线程定时回调（生命周期绑 parent） */
    [](plug::UiHandle parent, int interval_ms, std::function<void()> on_tick) {
        if (!on_tick) return;
        QWidget* host = resolve_parent(parent);
        QObject* owner = host != nullptr ? static_cast<QObject*>(host)
                                         : static_cast<QObject*>(qApp);
        if (owner == nullptr) return;
        auto* box = keep(std::make_unique<ClickBox>(ClickBox{std::move(on_tick)}));
        auto* timer = new QTimer(owner);
        timer->setInterval(interval_ms > 0 ? interval_ms : 50);
        QObject::connect(timer, &QTimer::timeout, timer, [box]() {
            if (box != nullptr && box->fn) box->fn();
        });
        timer->start();
    },
    /* image：图片预览（路径 → QLabel + QPixmap；等比缩放到框内，0 = 原始尺寸）。
       读不到文件 ⇒ 返回空句柄（**零静默**：调用侧据此报错，不假装成功）。 */
    [](plug::UiHandle parent, const std::string& path, int width, int height) {
        QWidget* host = resolve_parent(parent);
        const QString file = QString::fromStdString(path);
        QPixmap pixmap;
        if (file.isEmpty() || !pixmap.load(file) || pixmap.isNull()) {
            trace_page_event("image_failed",
                             QStringLiteral("path=%1 reason=load_failed").arg(file).toStdString());
            return plug::kNoWidget;
        }
        if (width > 0 || height > 0) {
            const int w = width > 0 ? width : pixmap.width();
            const int h = height > 0 ? height : pixmap.height();
            pixmap = pixmap.scaled(w, h, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        auto* label = new QLabel;
        label->setPixmap(pixmap);
        label->setAlignment(Qt::AlignCenter);
        place(host, label);
        return handle_of(wrap(label));
    },
};

plug::UiFacade& mutable_facade() {
    // 门面表本身是常量，只有 `log_append` 需要由外壳在装配时补上（它依赖 Hub）
    static plug::UiFacade instance = kQtFacade;
    return instance;
}

// 外壳装配时调一次：装门面，并把"写宿主日志栏"这条接上（`sink` 可空 ⇒ 该条不可用、调用侧记账）
namespace {
// sink 的归属：只有"装配它的那个 Hub"才允许清（见 `clear_qt_ui_facade_log_sink`）
const void* g_log_sink_owner = nullptr;
}  // namespace

bool qt_ui_facade_on_ui_thread() {
    QCoreApplication* app = QCoreApplication::instance();
    if (app == nullptr) return true;
    return QThread::currentThread() == app->thread();
}


namespace {

// BETA.270：插件在「联网功能」关闭时请求网络 → 弹窗询问。调用来自插件 worker，
// 所以必须投递回 UI 线程并阻塞等待；没有壳（owner 为空）时返回 false（拒绝）。
bool ask_network_permission_qt(const QPointer<QWidget>& anchor, const std::string& owner,
                               const std::string& url) {
    if (anchor.isNull()) return false;
    const auto show = [anchor, owner, url]() -> bool {
        QMessageBox box(anchor.data());
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(xrkit::shell::tr_zh("插件请求联网"));
        box.setText(xrkit::shell::tr_zh("插件「%1」请求访问网络：")
                        .arg(QString::fromStdString(owner)));
        box.setInformativeText(
            QString::fromStdString(url) +
            QStringLiteral("\n\n当前「联网功能」已关闭。允许这一次请求吗？\n"
                           "（同一站点 10 分钟内不再询问）"));
        box.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
        box.setDefaultButton(QMessageBox::No);
        if (auto* yes = box.button(QMessageBox::Yes)) yes->setText(xrkit::shell::tr_zh("允许"));
        if (auto* no = box.button(QMessageBox::No)) no->setText(xrkit::shell::tr_zh("拒绝"));
        QTimer::singleShot(60000, &box, [&box]() { box.done(QMessageBox::No); });
        return box.exec() == QMessageBox::Yes;
    };
    if (QThread::currentThread() == anchor->thread()) return show();
    bool answer = false;
    QMetaObject::invokeMethod(anchor.data(), [&show, &answer]() { answer = show(); },
                              Qt::BlockingQueuedConnection);
    return answer;
}

}  // namespace

void install_qt_ui_facade(std::function<void(const std::string&)> log_sink, const void* owner) {
    // 只有主线程装配时才设置日志 sink，避免多个 Hub 互相覆盖。
    QCoreApplication* app = QCoreApplication::instance();
    const bool on_main = app == nullptr || QThread::currentThread() == app->thread();
    if (on_main) {
        mutable_facade().log_append = std::move(log_sink);
        g_log_sink_owner = owner;
        // BETA.270：把"插件联网询问"接到 Qt。owner 为空（自检/无壳）时锚点空 ⇒ 一律拒绝。
        QPointer<QWidget> anchor(static_cast<QWidget*>(const_cast<void*>(owner)));
        plug::set_network_prompt([anchor](const std::string& who, const std::string& url) {
            return ask_network_permission_qt(anchor, who, url);
        });
    }
    plug::set_ui_facade(&mutable_facade());
}

void clear_qt_ui_facade_log_sink(const void* owner) {
    // 只有"当前 sink 确实是自己"时才清 —— 两个 Hub 同时活着时不许互相踩。
    if (owner != nullptr && owner == g_log_sink_owner) {
        mutable_facade().log_append = nullptr;
        g_log_sink_owner = nullptr;
    }
}

}  // namespace xrkit::shell
