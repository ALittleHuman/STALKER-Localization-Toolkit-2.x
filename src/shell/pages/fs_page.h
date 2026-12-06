#pragma once
// 文件系统页：显示包与条目模型，将用户操作转换为引擎调用。
// 合并、路径判定和导出均由 engine::fs 实现。
// 包列表选中与条目勾选使用两套状态；拖放直接注册在既有控件上；
// 解包统一通过 extract_to 入口；格式下拉的值使用内部键。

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

    // 加载一个包及其条目；排序由模型按 basename 小写升序处理。
    void add_source(const QString& source,
                    const std::vector<engine::fs::EntryInfo>& entries);
    // 将磁盘目录作为散装层加载，条目由 loose_entries 生成并使用同一合并逻辑。
    bool add_loose_dir(const QString& dir, QString* error);

    // 从磁盘路径加载包或散装目录，按钮和拖放共用此入口。
    // 先经过插件解密闸门，再根据路径类型读取条目；失败时记录原因并返回加载数量。
    int add_paths(const QStringList& paths);
    // 上一次 add_paths 中无法加载的路径和原因。
    QStringList load_errors() const { return load_errors_; }
    // 记录整包读取的说明；使用 seek 时不输出，返回是否写入日志。
    bool note_package_read(const QString& tail, uint64_t header_bytes, bool used_seek,
                           const std::string& whole_file_reason, const QString& display_path);
    // 自检用：拖放过滤器到底装在哪些控件上（判据是**接线**，见 drop_filter.h）
    FileDropFilter* drop_filter() const { return drop_filter_; }
    // 各选择对话框的起点判据。
    DialogStart unpack_output_dialog_start() const;
    DialogStart pack_output_dialog_start() const;
    DialogStart pack_add_files_dialog_start() const;
    DialogStart load_package_dialog_start() const;
    // 加包对话框使用家族通配符，覆盖 db、sq 和 xdb 文件。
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
    // 空状态提示已移除，此访问器恒为 false，供自检做反向断言。
    bool entry_hint_visible() const;
    QString source_at(int index) const;
    // 所有已知源的路径，供对话框起点判据使用。
    QStringList source_paths() const;
    int conflict_count() const { return tree_.conflict_count(); }

    // 6.3：两套状态 —— 包列表选中态归「全选/加载选中/取消加载/移除」用
    engine::fs::FsSelection& selection() { return selection_; }
    // 包内勾选态归「全选/全不选/解包」用
    void check_all(bool checked);
    int checked_file_count() const { return tree_.checked_file_count(); }

    // 唯一的导出入口，选中集和批量共用同一套计数。
    // 加载前先询问插件解密器：未命中则放行，解开后使用产物路径，失败则拒绝并显示原因。
    void set_registry(const plugin::Registry* registry) {
        registry_ = registry;
        // 将注册表同步给引擎，使外壳和引擎使用同一解密闸门。
        plugin::set_active_registry(registry);
    }
    bool gate_source(QString& path_in_out, QString* error_out);
    QString last_gate_error() const { return last_gate_error_; }
    void log_message(const QString& text);

    // 页面服务入口，本页只需要注册表用于解密闸门。
    void attach_services(const PageServices& services) override {
        PageBase::attach_services(services);
        set_registry(services.registry);
    }

    engine::fs::ExtractTreeResult extract_to(const QString& image_path, const QString& out_root,
                                            engine::fs::Selection selection_kind,
                                            const std::vector<std::string>& only = {});

    QComboBox* format_combo() const { return format_combo_; }
    // 格式说明标签，随所选格式变化。
    QLabel* format_hint() const { return format_hint_; }
    QString format_hint_text() const;
    // 包列表使用与条目树相同的 QTreeWidget，包含包名、大小和行尾按钮列。
    QTreeWidget* package_list() const { return package_list_; }
    // 条目区显示为树：支持懒建子节点、三态勾选、大小列和来源包列。
    QTreeWidget* entry_tree() const { return entry_tree_; }
    QTabWidget* tabs() const { return tabs_; }   // 整页两标签（解包 / 封包）
    QSplitter* split_list_tree() const { return split_list_tree_; }
    // 包列表和条目树各自组成面板，工具行与其服务的列表位于同一父控件。
    QWidget* package_pane() const { return package_pane_; }
    QWidget* entry_pane() const { return entry_pane_; }
    QWidget* package_bar() const { return package_bar_; }
    QWidget* entry_bar() const { return entry_bar_; }
    int entry_top_level_count() const;
    int entry_built_file_count() const;
    QTreeWidgetItem* find_entry_item(const QString& path) const;
    bool expand_entry(const QString& path);
    QPushButton* add_button() const { return add_button_; }
    // 文件系统页的常用控件访问器。
    QLineEdit* out_edit() const { return out_edit_; }
    QLineEdit* search_edit() const { return search_edit_; }
    QLabel* entry_count_label() const { return entry_count_label_; }
    QPushButton* open_out_button() const { return open_out_button_; }
    // 文件夹模式通过 add_paths 递归查找并加载包。
    QPushButton* clear_button() const { return clear_button_; }
    QPushButton* check_none_button() const { return check_none_button_; }
    QPushButton* unpack_checked_button() const { return unpack_checked_button_; }
    QPushButton* unpack_all_button() const { return unpack_all_button_; }

    // 解包输出根目录：为空时根据第一个源推断并回填输入框。
    QString resolve_output_dir();
    QString output_dir() const;
    // 从包文件名推导所在文件夹名。
    static QString package_folder_name(const QString& package_path);

    // 解包：按所属包分组导出到输出目录下的包名子目录，返回写出的文件数。
    // 不进行模态确认，界面按钮与自检共用。
    // 返回合并树中某个条目的大小，0 表示目录或不存在。
    uint64_t node_size(const QString& path) const {
        const engine::fs::MergeNode* node = tree_.find(path.toUtf8().toStdString());
        return node != nullptr ? node->size : 0;
    }
    // 已加载源列出的条目总数，与 CLI --dump 的 entries 计数一致。
    int loaded_entry_count() const;
    int unpack_selected(QString* summary);
    int unpack_all(QString* summary);

    // 解包和封包通过任务壳执行：主线程生成作业计划，工作线程只调用引擎。
    // 界面按钮和自检共用同一个执行函数。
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
    // 封包和解包不提供取消：封包需要原子写入，解包也不在包边界停止。
    // 本页任务壳不创建取消按钮；执行入口不再接收停止谓词。
    // 执行只有这一条路径，written_out 用于返回写出数量，可为空。
    static QString run_unpack_jobs(const std::vector<UnpackJob>& jobs,
                                   const ProgressSink& progress, const MessageSink& message,
                                   int* written_out = nullptr);
    PackJob plan_pack(bool* ok, QString* why);
// 封包结果使用显式的 ok 标志判断成败，不依赖消息前缀。
    struct PackRunResult {
        bool ok = false;      // 唯一判据
        QString message;      // 给人看的（成功/失败都带，零静默）
    };
    static PackRunResult run_pack_job(const PackJob& job, const ProgressSink& progress,
                                      const MessageSink& message);
    void start_unpack(bool checked_only);   // 按钮：计划（主线程）+ task_->run
    void start_pack();
    TaskShell* task() const { return task_; }

    // 包列表的右键菜单：插件命令追加在原有项之后。
    QMenu* last_package_context_menu() const { return last_package_context_menu_; }
    // 右键菜单的插件 context，包含 loaded 状态。
    plugin::Context plugin_context() const;

    QPushButton* select_all_button() const { return select_all_button_; }
    QPushButton* check_all_button() const { return check_all_button_; }
    // 封包面板控件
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
    // 包列表勾选状态处理
    void on_package_item_changed(QTreeWidgetItem* item);
    void refresh_package_checks();
    // 移除源，参数是节点保存的 sources_ 下标而不是行号。
    void remove_source_at(int source_index);
    // 封包根目录，使用解包目标目录。
    QString pack_base_dir() const;
    // 推导封包输出主名。
    QString pack_output_basename() const;
    // 不同格式的产物扩展名：sqfs 使用 .sqfs，其余使用 .内部键.db。
    static QString pack_ext_for(const QString& key);
    // 确定封包目标路径并回填输出框。
    QString resolve_pack_target();
    // 真写盘：sqfs ⇒ `pack_squashfs`；其余 ⇒ `pack_db` + 原子写
    bool run_pack(QString* summary);

    // 格式下拉每一项的 data 使用内部键。
    void fill_format_combo();
    // 当前选中的格式键（内部键；"sqfs" 表示走 SquashFS 路径）
    std::string current_format_key() const;

    // 把模型的一行行刷进虚拟列表（行文本带"这一份来自哪个包"）
    void refresh_rows();

    // sources_ 保存已知包及其加载状态，合并树只由已加载的包按顺序重建。
    void rebuild_tree();
    void refresh_counts();
    // 递归扫描目录中的包文件并加入已知列表，不自动加载，返回新增数量。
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
        bool loaded = false;   // 是否已解析条目并加入合并树
    };

    // 闸门通过后记录来源并重建列表与合并树；add_source 和 add_paths 共用此段。
    void push_source(const QString& source,
                     const std::vector<engine::fs::EntryInfo>& entries);
    // 按 basename 小写升序重排来源，保证加载顺序统一。
    void apply_load_order();
    bool row_matches(const std::string& path) const;
    void rebuild_package_list();
    // 合并树来源下标对应的已知包路径
    QString source_path_for_index(int source_index) const;
    // 树和条目相关实现
    static QString format_size(uint64_t size);                 // 文件大小格式化
    QString source_label_for(const engine::fs::MergeNode* node) const;
    void rebuild_dir_states();                                 // 目录 (文件数, 已勾数)
    QTreeWidgetItem* make_entry_item(const engine::fs::MergeNode& node);
    void populate_entry_children(QTreeWidgetItem* item);       // 懒建（展开时）
    void build_all_descendants(const engine::fs::MergeNode& node, QTreeWidgetItem* item);
    void sync_entry_states();                                  // 勾选后按模型刷三态
    void on_entry_item_changed(QTreeWidgetItem* item);
    void on_entry_item_clicked(QTreeWidgetItem* item);   // 单击展开 / 单击条目勾选
    // 包树和条目树共用 click_on_indicator 判据。
    void on_package_item_clicked(QTreeWidgetItem* item);
    // 勾选槽中不能重建包树，只做就地加载；分组节点勾选会连带其所有源。
    bool load_one_source(int source_index, QString* error_out);
    void toggle_group_at(QTreeWidgetItem* group, bool on);
    bool entry_visible(const engine::fs::MergeNode& node) const;
    // 搜索按条目自身名称匹配，命中项加粗，祖先链保留以维持层级。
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
    // 唯一调用引擎导出的地方
    // 静态：只吃 UnpackJob 的值（工作线程与自检都能直接调，不需要页面对象）
    static engine::fs::ExtractTreeResult extract_job(const UnpackJob& job);
    engine::fs::FsSelection selection_;
    std::vector<Source> sources_;
    // 树：条目路径 → 项（懒建；只有建出来的那些在表里）
    QHash<QString, QTreeWidgetItem*> built_items_;
    // 每个**目录**在模型里的 (文件数, 已勾数) —— 勾选后按它刷新三态（一次 flatten 建全表）
    QHash<QString, QPair<int, int>> dir_states_;
    QSet<QString> filter_keep_;   // 搜索过滤要显示的路径（命中项 + 祖先链）；空 = 不过滤
    // 过滤状态与“集合为空”分开；只有 filter_active_ 为真时才处于过滤态。
    bool filter_active_ = false;
    QSet<QString> matched_paths_; // 搜索命中的路径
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
    // 真右键路径上弹出的菜单，只在 menu.exec 期间有效
    QMenu* last_package_context_menu_ = nullptr;
    std::vector<engine::fs::PackFileItem> pack_items_;
    bool rebuilding_package_list_ = false;   // 重建包列表时抑制 itemChanged 回灌
    FileDropFilter* drop_filter_ = nullptr;
    QPushButton* select_all_button_ = nullptr;
    QPushButton* check_all_button_ = nullptr;
};

}  // namespace xrkit::shell
