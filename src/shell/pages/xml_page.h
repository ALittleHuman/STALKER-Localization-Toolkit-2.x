#pragma once

#include "page_base.h"

#include "../dialog_start.h"

#include "xrkit/engine/plugin/registry.h"
#include "xrkit/engine/xml/compare.h"

#include <QString>

#include <cstdint>
#include <functional>
#include <vector>

class QCheckBox;
class QComboBox;
class QDialog;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSplitter;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace xrkit::shell {

class TaskShell;

struct XmlDetailId {
    QString category;  // "仅 a" / "仅 b" / "文本不同" / "次数不同"
    QString id;
};

class XmlPage : public PageBase {
public:
    explicit XmlPage(QWidget* parent = nullptr);

    // 10.1：模式下拉的取值来自内置声明表（data=内部键；插件模式将来走同一张表）
    void fill_mode_combo();
    // ⑫12.1：把**注册表**接进来 —— 插件注册的比较模式要出现在同一个下拉里
    //（`nullptr` = 退回只显示内置模式，页面照样能用）
    void set_registry(const plugin::Registry* registry);
    void attach_services(const PageServices& services) override;
    std::string current_mode_key() const;
    // 10.4：切模式 → 重建筛选项 + **清空结果**，不重跑 I/O
    void set_mode(const QString& key);

    // 比较两个目录（界面与自检共用）：扫两侧 *.xml，逐个比；返回行数。
    // `should_stop` 非空 ⇒ **每个文件之前**轮询它（①：取消要真停；停在文件边界 ⇒
    // 已比较的结果都是完整的）。停下时 `last_compare_cancelled()` 为真、行数是已比较数。
    int compare_dirs(const QString& dir_a, const QString& dir_b, const QString& enc_a,
                     const QString& enc_b, const std::function<bool()>& should_stop = {});
    int result_count() const { return static_cast<int>(results_.size()); }
    int visible_count() const { return static_cast<int>(visible_.size()); }
    bool last_compare_cancelled() const { return last_compare_cancelled_; }
    int last_compare_total() const { return last_compare_total_; }
    // 10.4 的判据：切模式**不许重跑 I/O** —— 这个计数只在真正扫目录时涨
    int scan_count() const { return scan_count_; }
    QString row_text(int index) const;
    QString detail_text(int index) const;
    bool export_csv(const QString& path, const QString& generated_at);
    bool export_xlsx(const QString& path, const QString& generated_at);

    void clear_dirs();
    QString stats_text() const;
    void refresh_stats_label();
    bool export_csv_auto(const QString& path);

    void update_detail_sections();
    bool eventFilter(QObject* watched, QEvent* event) override;

    QTreeWidget* result_tree() const { return result_tree_; }
    QWidget* detail_panel() const { return detail_panel_; }
    QLabel* detail_head() const { return detail_head_; }
    QPlainTextEdit* detail_view() const { return detail_view_; }
    QTreeWidget* id_list() const { return id_list_; }

    QString detail_head_for(int index) const;
    std::vector<XmlDetailId> detail_ids_for(int index) const;
    // 详情栏当前显示的可见行下标（-1 = 没选）。自检读它判"选中回调真的接上了"。
    int selected_visible_row() const { return selected_visible_; }
    // 程序化选中（自检用：不走鼠标也能验证"选中回调 → 详情栏"这条接线）
    void select_visible_row(int index);
    QDialog* make_detail_dialog(int index, QWidget* parent = nullptr);
    bool copy_id(const QString& id);

    QComboBox* mode_combo() const { return mode_combo_; }
    QComboBox* filter_combo() const { return filter_combo_; }
    QCheckBox* align_mod_check() const { return align_check_; }
    bool compare_controls_enabled() const;
    QComboBox* enc_a_combo() const { return enc_a_combo_; }
    QLineEdit* dir_a_edit() const { return dir_a_edit_; }
    QLineEdit* dir_b_edit() const { return dir_b_edit_; }
    TaskShell* task() const { return task_; }
    QLabel* status() const { return status_; }
    QLabel* stats_label() const { return stats_label_; }
    QPushButton* clear_button() const { return clear_button_; }
    QPushButton* export_button() const { return export_button_; }

    DialogStart dir_a_dialog_start() const;
    DialogStart dir_b_dialog_start() const;

private:
    void update_extract_mode();
    void run_extract();
    bool extract_mode_ = false;
    QString walk_error_;
    class QCheckBox* texts_check_ = nullptr;
    class QCheckBox* rewrite_check_ = nullptr;
    class QPushButton* extract_button_ = nullptr;
    class QWidget* extract_wrap_ = nullptr;
    class QPushButton* start_button_ = nullptr;

    struct Row {
        engine::xml::XmlCompareResult result;
        std::string kind;  // same / diff / only_a / only_b
    };

    const engine::xml::XmlModeSpec* mode() const;
    const plugin::CompareModeReg* mode_reg() const;
    void set_compare_controls_enabled(bool on);
    void rebuild_filter_combo();
    void refresh_rows();
    bool row_matches(const Row& row) const;
    std::string name_a() const;
    std::string name_b() const;
    // 四个计数（一致/不一致/仅 A/仅 B）：**只有这一份**，标签与 CSV 都读它
    void count_kinds(uint64_t* consistent, uint64_t* inconsistent, uint64_t* only_a,
                     uint64_t* only_b) const;
    // 一行的"状态"列文本（**唯一一份**：结果表 / CSV / 详情头都用它）
    QString row_status_text(const Row& row) const;
    // 一列一格（**唯一一份**：结果表与 CSV 都读它 ⇒ 表格与导出不可能分叉）
    std::string cell_text(const Row& row, const engine::xml::XmlColumn& column) const;
    void apply_result_columns();
    void show_detail_for_item(QTreeWidgetItem* item);
    // 把"逐条 id + 复制id 按钮"填进一棵树（详情栏与弹窗**共用这一份**）
    void fill_id_tree(QTreeWidget* tree, const std::vector<XmlDetailId>& ids);
    QTreeWidgetItem* item_for_visible_row(int index) const;

    QSplitter* split_ = nullptr;
    QToolButton* detail_toggle_ = nullptr;
    QToolButton* id_toggle_ = nullptr;

    QLineEdit* dir_a_edit_ = nullptr;
    QLineEdit* dir_b_edit_ = nullptr;
    QComboBox* enc_a_combo_ = nullptr;
    QComboBox* enc_b_combo_ = nullptr;
    QComboBox* mode_combo_ = nullptr;
    QComboBox* filter_combo_ = nullptr;
    class QLabel* filter_label_ = nullptr;
    QCheckBox* align_check_ = nullptr;   // mod 覆盖树对齐
    bool align_at_task_start_ = true;
    QTreeWidget* result_tree_ = nullptr;
    QWidget* detail_panel_ = nullptr;
    QLabel* detail_head_ = nullptr;
    QPlainTextEdit* detail_view_ = nullptr;
    QTreeWidget* id_list_ = nullptr;
    TaskShell* task_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* stats_label_ = nullptr;
    QStringList last_scan_errors_;
    QPushButton* clear_button_ = nullptr;
    QPushButton* export_button_ = nullptr;
    bool last_compare_cancelled_ = false;
    int last_compare_total_ = 0;
    int selected_visible_ = -1;
    // 已应用到结果表上的"列签名"：列变了才重装表头（免得每次刷新都把用户拖过的列宽复位）
    std::string applied_columns_;
    QString compared_a_;
    QString compared_b_;
    std::vector<Row> results_;
    std::vector<int> visible_;   // results_ 的下标（当前筛选后）
    std::vector<QString> row_texts_;
    std::vector<QTreeWidgetItem*> row_items_;  // 与 visible_ 一一对应
    int scan_count_ = 0;
    const plugin::Registry* registry_ = nullptr;  // 可空（见 set_registry）
    QString mode_key_at_task_start_;
};

}  // namespace xrkit::shell
