#pragma once

#include "page_base.h"
#include "../page_ui_kit.h"
#include "../task_shell.h"
#include "../dialog_start.h"

#include "xrkit/engine/fs/extract_tree.h"
#include "xrkit/engine/plugin/registry.h"
#include "xrkit/engine/fs/overlay.h"

#include <QHash>
#include <QSet>
#include <QPair>
#include <QString>
#include <QStringList>

#include <functional>
#include <string>
#include <utility>
#include <vector>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMenu;
class QPushButton;

class QSplitter;
class QTabWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace xrkit::shell {

namespace ui { class ResultPane; }

class FileDropFilter;

class FsPage : public PageBase {
public:
    explicit FsPage(QWidget* parent = nullptr);

    // 载入一个包（真程序里由拖放/文件对话框给路径；自检直接喂条目清单）。
    // 6.2：加载顺序按 basename 小写升序 —— 页面**不自己排**，交给模型。
    void add_source(const QString& source,
                    const std::vector<engine::fs::EntryInfo>& entries);
    bool add_loose_dir(const QString& dir, QString* error);

    int add_paths(const QStringList& paths);
    // 上一次 `add_paths` 里**每一份认不出的路径 + 理由**（自检要断言"可见失败"；
    // 界面侧同一句话也会进日志栏 —— 不留全局变量，随调用返回值走）
    QStringList load_errors() const { return load_errors_; }
    bool note_package_read(const QString& tail, uint64_t header_bytes, bool used_seek,
                           const std::string& whole_file_reason, const QString& display_path);
    // 自检用：拖放过滤器到底装在哪些控件上（判据是**接线**，见 drop_filter.h）
    FileDropFilter* drop_filter() const { return drop_filter_; }
    DialogStart unpack_output_dialog_start() const;
    DialogStart pack_output_dialog_start() const;
    DialogStart pack_add_files_dialog_start() const;
    DialogStart load_package_dialog_start() const;
    static QString package_dialog_filter();

    int source_count() const { return static_cast<int>(sources_.size()); }
    // 已加载的源数（`refresh_counts` 的"已加载 k"与自检都用它）
    int loaded_source_count() const {
        int loaded = 0;
        for (const Source& source : sources_) {
            if (source.loaded) ++loaded;
        }
        return loaded;
    }
    bool entry_hint_visible() const;
    QString source_at(int index) const;
    QStringList source_paths() const;
    int conflict_count() const { return tree_.conflict_count(); }

    // 6.3：两套状态 —— 包列表选中态归「全选/加载选中/取消加载/移除」用
    engine::fs::FsSelection& selection() { return selection_; }
    // 包内勾选态归「全选/全不选/解包」用
    void check_all(bool checked);
    int checked_file_count() const { return tree_.checked_file_count(); }

    void set_registry(const plugin::Registry* registry) {
        registry_ = registry;
        plugin::set_active_registry(registry);
    }
    bool gate_source(QString& path_in_out, QString* error_out);
    QString last_gate_error() const { return last_gate_error_; }
    void log_message(const QString& text);

    void attach_services(const PageServices& services) override {
        PageBase::attach_services(services);
        set_registry(services.registry);
    }

    engine::fs::ExtractTreeResult extract_to(const QString& image_path, const QString& out_root,
                                            engine::fs::Selection selection_kind,
                                            const std::vector<std::string>& only = {});

    QComboBox* format_combo() const { return format_combo_; }
    QLabel* format_hint() const { return format_hint_; }
    QString format_hint_text() const;
    QTreeWidget* package_list() const { return package_list_; }
    QTreeWidget* entry_tree() const { return entry_tree_; }
    QTabWidget* tabs() const { return tabs_; }   // 整页两标签（解包 / 封包）
    QSplitter* split_list_tree() const { return split_list_tree_; }
    QWidget* package_pane() const { return package_pane_; }
    QWidget* entry_pane() const { return entry_pane_; }
    QWidget* package_bar() const { return package_bar_; }
    QWidget* entry_bar() const { return entry_bar_; }
    int entry_top_level_count() const;
    int entry_built_file_count() const;
    QTreeWidgetItem* find_entry_item(const QString& path) const;
    bool expand_entry(const QString& path);
    QPushButton* add_button() const { return add_button_; }
    QLineEdit* out_edit() const { return out_edit_; }
    QLineEdit* search_edit() const { return search_edit_; }
    QLabel* entry_count_label() const { return entry_count_label_; }
    QPushButton* open_out_button() const { return open_out_button_; }
    QPushButton* clear_button() const { return clear_button_; }
    QPushButton* check_none_button() const { return check_none_button_; }
    QPushButton* unpack_checked_button() const { return unpack_checked_button_; }
    QPushButton* unpack_all_button() const { return unpack_all_button_; }

    QString resolve_output_dir();
    QString output_dir() const;
    static QString package_folder_name(const QString& package_path);

    uint64_t node_size(const QString& path) const {
        const engine::fs::MergeNode* node = tree_.find(path.toUtf8().toStdString());
        return node != nullptr ? node->size : 0;
    }
    int loaded_entry_count() const;
    int unpack_selected(QString* summary);
    int unpack_all(QString* summary);

    struct UnpackJob {
        std::string image;
        std::string target;
        engine::fs::Selection kind = engine::fs::Selection::All;
        std::vector<std::string> only;
        std::string label;
        std::optional<engine::fs::DbFormat> db_fallback;
    };
    struct PackJob {
        std::string out;
        std::string key;                                   // 内部格式键（"sqfs" / "xdb" …）
        std::vector<engine::fs::PackFileItem> items;
    };
    std::vector<UnpackJob> plan_unpack(bool checked_only, QString* out_root);
    static QString run_unpack_jobs(const std::vector<UnpackJob>& jobs,
                                   const ProgressSink& progress, const MessageSink& message,
                                   int* written_out = nullptr);
    PackJob plan_pack(bool* ok, QString* why);
    struct PackRunResult {
        bool ok = false;      // 唯一判据
        QString message;      // 给人看的（成功/失败都带，零静默）
    };
    static PackRunResult run_pack_job(const PackJob& job, const ProgressSink& progress,
                                      const MessageSink& message);
    void start_unpack(bool checked_only);   // 按钮：计划（主线程）+ task_->run
    void start_pack();
    TaskShell* task() const { return task_; }

    QMenu* last_package_context_menu() const { return last_package_context_menu_; }
    plugin::Context plugin_context() const;

    QPushButton* select_all_button() const { return select_all_button_; }
    QPushButton* check_all_button() const { return check_all_button_; }
    QComboBox* pack_format_combo() const { return pack_format_combo_; }
    QLineEdit* pack_out_edit() const { return pack_out_edit_; }
    QListWidget* pack_list() const { return pack_list_; }
    QPushButton* pack_button() const { return pack_button_; }
    QLabel* pack_count_label() const { return pack_count_label_; }
    int pack_item_count() const { return static_cast<int>(pack_items_.size()); }
    int add_pack_files(const QStringList& paths);
    int add_pack_dir(const QString& dir);
    int remove_pack_selected();
    void clear_pack();
    void refresh_pack_list();
    void on_package_item_changed(QTreeWidgetItem* item);
    void refresh_package_checks();
    void remove_source_at(int source_index);
    QString pack_base_dir() const;
    QString pack_output_basename() const;
    static QString pack_ext_for(const QString& key);
    QString resolve_pack_target();
    // 真写盘：sqfs ⇒ `pack_squashfs`；其余 ⇒ `pack_db` + 原子写
    bool run_pack(QString* summary);

    // 6.13 的判据：下拉每一项的 `data` 必须是内部键，且显示名解析不出格式
    void fill_format_combo();
    // 当前选中的格式键（内部键；"sqfs" 表示走 SquashFS 路径）
    std::string current_format_key() const;

    // 把模型的一行行刷进虚拟列表（行文本带"这一份来自哪个包"）
    void refresh_rows();

    void rebuild_tree();
    void refresh_counts();
    int scan_dir(const QString& dir);
    // 对包列表里**选中**的项：加载（解析条目进树）/ 取消加载（从树里摘掉）/ 移除 / 全部清空
    int load_selected();
    int unload_selected();
    int remove_selected();
    void clear_all();

private:
    struct Source {
        QString path;
        std::string key;
        bool loaded = false;
    };

    // 模型/界面收尾（闸门已过）：记进已知包列表 → 重建列表与合并树。
    // `add_source`（已在内存里的条目）与 `add_paths`（从磁盘列条目）**共用**这一段，
    // 所以"同名条目以后加载的为准"只有一份实现（`rebuild_tree` 里的 MergeTree 合并）。
    void push_source(const QString& source,
                     const std::vector<engine::fs::EntryInfo>& entries);
    void apply_load_order();
    bool row_matches(const std::string& path) const;
    void rebuild_package_list();
    // 合并树里的 `source_index` → 已知包路径（见 `loaded_order_` 的说明）
    QString source_path_for_index(int source_index) const;
    // ── 树（包内条目）──────────────────────────────────────────────
    static QString format_size(uint64_t size);
    QString source_label_for(const engine::fs::MergeNode* node) const;
    void rebuild_dir_states();                                 // 目录 (文件数, 已勾数)
    QTreeWidgetItem* make_entry_item(const engine::fs::MergeNode& node);
    void populate_entry_children(QTreeWidgetItem* item);       // 懒建（展开时）
    void build_all_descendants(const engine::fs::MergeNode& node, QTreeWidgetItem* item);
    void sync_entry_states();                                  // 勾选后按模型刷三态
    void on_entry_item_changed(QTreeWidgetItem* item);
    void on_entry_item_clicked(QTreeWidgetItem* item);   // 单击展开 / 单击条目勾选
    void on_package_item_clicked(QTreeWidgetItem* item);
    bool load_one_source(int source_index, QString* error_out);
    void toggle_group_at(QTreeWidgetItem* group, bool on);
    bool entry_visible(const engine::fs::MergeNode& node) const;
    bool name_matches(const std::string& name) const;
    void rebuild_filter_keep();
    // 反向：`sources_` 的下标 → 合并树里的 `source_index`（未加载返回 -1）
    int loaded_index_for_source(size_t row) const;

    engine::fs::MergeTree tree_;
    // 每个已知源解析出来的条目表（`load_selected` 之后才填；`rebuild_tree` 用它重放合并）
    std::vector<std::vector<engine::fs::EntryInfo>> entries_;
    // 合并树里的 `source_index` 是"**已加载**集合里的序号"，而界面要的是 `sources_` 的下标
    //（已知列表里还有未加载的）—— 这张表就是两者的映射，重建树时同步更新。
    std::vector<size_t> loaded_order_;
    // 任务壳（解包/封包在后台跑；13.1/13.2）
    TaskShell* task_ = nullptr;
    static engine::fs::ExtractTreeResult extract_job(const UnpackJob& job);
    engine::fs::FsSelection selection_;
    std::vector<Source> sources_;
    // 树：条目路径 → 项（懒建；只有建出来的那些在表里）
    QHash<QString, QTreeWidgetItem*> built_items_;
    // 每个**目录**在模型里的 (文件数, 已勾数) —— 勾选后按它刷新三态（一次 flatten 建全表）
    QHash<QString, QPair<int, int>> dir_states_;
    QSet<QString> filter_keep_;   // 搜索过滤要显示的路径（命中项 + 祖先链）；空 = 不过滤
    bool filter_active_ = false;
    QSet<QString> matched_paths_; // 真正**命中**搜索的路径（界面上加粗的那些）
    bool syncing_tree_ = false;
    const plugin::Registry* registry_ = nullptr;
    QString decrypt_dir_;
    QString last_gate_error_;
    QStringList load_errors_;

    QTreeWidget* package_list_ = nullptr;
    QComboBox* format_combo_ = nullptr;
    QLabel* format_hint_ = nullptr;
    QTreeWidget* entry_tree_ = nullptr;
    QTabWidget* tabs_ = nullptr;
    QSplitter* split_list_tree_ = nullptr;   // 包列表 ↔ 包内树
    ui::ResultPane* package_pane_ = nullptr;        // 包列表面板（工具行 + 列表）
    ui::ResultPane* entry_pane_ = nullptr;          // 条目树面板（工具行 + 树）
    QWidget* package_bar_ = nullptr;
    QWidget* entry_bar_ = nullptr;
    QVBoxLayout* unpack_layout_ = nullptr;
    QVBoxLayout* pack_page_layout_ = nullptr;
    QPushButton* add_button_ = nullptr;
    QLineEdit* out_edit_ = nullptr;
    QLineEdit* search_edit_ = nullptr;
    QLabel* entry_count_label_ = nullptr;
    QLabel* package_count_label_ = nullptr;
    QPushButton* open_out_button_ = nullptr;
    QPushButton* clear_button_ = nullptr;
    QPushButton* check_none_button_ = nullptr;
    QPushButton* unpack_checked_button_ = nullptr;
    QPushButton* unpack_all_button_ = nullptr;
    QComboBox* pack_format_combo_ = nullptr;
    QLineEdit* pack_out_edit_ = nullptr;
    QListWidget* pack_list_ = nullptr;
    QPushButton* pack_button_ = nullptr;
    QLabel* pack_count_label_ = nullptr;
    QMenu* last_package_context_menu_ = nullptr;
    std::vector<engine::fs::PackFileItem> pack_items_;
    bool rebuilding_package_list_ = false;   // 重建包列表时抑制 itemChanged 回灌
    FileDropFilter* drop_filter_ = nullptr;
    QPushButton* select_all_button_ = nullptr;
    QPushButton* check_all_button_ = nullptr;
};

}  // namespace xrkit::shell
