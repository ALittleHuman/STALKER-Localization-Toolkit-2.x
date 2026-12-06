#pragma once
// XML 校对页：负责目录读取、比较结果展示和导出。
// 比较算法、摘要和 CSV 渲染由 engine::xml 提供。
// 切换模式时清空结果但不重新扫描；筛选范围来自模式声明。
// 结果表为多列，选中行显示详情，双击行打开明细弹窗。
// 每条差异 ID 可单独复制。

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

// 详情栏中的单条差异 ID：来源类别和 ID 文本。
struct XmlDetailId {
    QString category;  // "仅 a" / "仅 b" / "文本不同" / "次数不同"
    QString id;
};

class XmlPage : public PageBase {
public:
    explicit XmlPage(QWidget* parent = nullptr);

    // 填充模式下拉，data 保存内部键。
    void fill_mode_combo();
    // 注入插件注册表，使插件比较模式出现在同一模式下拉中。
    void set_registry(const plugin::Registry* registry);
    // 页面通过唯一入口 attach_services 取得注册表。
    void attach_services(const PageServices& services) override;
    std::string current_mode_key() const;
    // 切换模式：重建筛选项并清空结果，不重新扫描。
    void set_mode(const QString& key);

    // 比较两个目录中的 XML 文件并返回行数。
    // should_stop 在每个文件处理前轮询；取消时只保留已完成的结果。
    int compare_dirs(const QString& dir_a, const QString& dir_b, const QString& enc_a,
                     const QString& enc_b, const std::function<bool()>& should_stop = {});
    int result_count() const { return static_cast<int>(results_.size()); }
    int visible_count() const { return static_cast<int>(visible_.size()); }
    bool last_compare_cancelled() const { return last_compare_cancelled_; }
    int last_compare_total() const { return last_compare_total_; }
    // 扫描计数只在真正读取目录时增加
    int scan_count() const { return scan_count_; }
    QString row_text(int index) const;
    QString detail_text(int index) const;  // 完整明细文本
    bool export_csv(const QString& path, const QString& generated_at);
    // 导出 XLSX 报告，包含明细、汇总和统计三张表；范围为全部比较结果。
    bool export_xlsx(const QString& path, const QString& generated_at);

    // 清除两个目录输入框。
    void clear_dirs();
    // 统计标签：一致、不一致、仅 A 和仅 B 的数量，使用文件夹名。
    QString stats_text() const;
    void refresh_stats_label();
    // 导出 CSV，生成时间取当前时间。
    bool export_csv_auto(const QString& path);

    // 明细和 ID 两项都收起时不保留高度；点击空白可以收起。
    void update_detail_sections();
    bool eventFilter(QObject* watched, QEvent* event) override;

    // 多列结果表、详情栏和双击弹窗
    QTreeWidget* result_tree() const { return result_tree_; }
    QWidget* detail_panel() const { return detail_panel_; }
    QLabel* detail_head() const { return detail_head_; }
    QPlainTextEdit* detail_view() const { return detail_view_; }
    QTreeWidget* id_list() const { return id_list_; }

    // 详情头部文本，包含状态和两侧 ID 数量。
    QString detail_head_for(int index) const;
    // 该行的差异 ID 清单，按来源汇总、去重并保持顺序。
    std::vector<XmlDetailId> detail_ids_for(int index) const;
    // 详情栏当前显示的可见行下标（-1 = 没选）。自检读它判"选中回调真的接上了"。
    int selected_visible_row() const { return selected_visible_; }
    // 程序化选中（自检用：不走鼠标也能验证"选中回调 → 详情栏"这条接线）
    void select_visible_row(int index);
    // 创建明细弹窗但不 exec，由调用方决定显示或检查内容。
    QDialog* make_detail_dialog(int index, QWidget* parent = nullptr);
    // 复制单条 ID 到剪贴板，失败时返回 false 并记录。
    bool copy_id(const QString& id);

    QComboBox* mode_combo() const { return mode_combo_; }
    QComboBox* filter_combo() const { return filter_combo_; }
    QCheckBox* align_mod_check() const { return align_check_; }
    // 检查比较期间模式、筛选、清除和导出控件是否已禁用。
    // 实现放在 .cpp，因为这里只有 QComboBox 的前向声明。
    bool compare_controls_enabled() const;
    // 编码下拉的判据来自文件内的 kEncodings 列表。
    QComboBox* enc_a_combo() const { return enc_a_combo_; }
    QLineEdit* dir_a_edit() const { return dir_a_edit_; }
    QLineEdit* dir_b_edit() const { return dir_b_edit_; }
    TaskShell* task() const { return task_; }
    QLabel* status() const { return status_; }
    QLabel* stats_label() const { return stats_label_; }
    QPushButton* clear_button() const { return clear_button_; }
    // 导出按钮，便于检查比较期间是否已禁用。
    QPushButton* export_button() const { return export_button_; }

    // 两个目录选择对话框的起点判据。
    DialogStart dir_a_dialog_start() const;
    DialogStart dir_b_dialog_start() const;

private:
    // 提取文本模式：一侧为空目录时可用，生成标准语言包。
    // 两个复选框至少勾选一个。
    void update_extract_mode();
    void run_extract();
    bool extract_mode_ = false;
    // 最近一次空侧判定的遍历错误；非空时不能视为空目录。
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
    // 当前模式的注册项，包含插件的 compare 和 detail_builder 回调。
    // 内置模式也在注册表中，compare 为空时使用内置引擎实现。
    const plugin::CompareModeReg* mode_reg() const;
    // 比较期间禁用模式和筛选控件；主线程直接调用时不禁用。
    void set_compare_controls_enabled(bool on);
    void rebuild_filter_combo();
    void refresh_rows();
    bool row_matches(const Row& row) const;
    std::string name_a() const;
    std::string name_b() const;
    // 统计一致、不一致、仅 A 和仅 B 的数量，标签和 CSV 共用。
    void count_kinds(uint64_t* consistent, uint64_t* inconsistent, uint64_t* only_a,
                     uint64_t* only_b) const;
    // 行的状态文本，结果表、CSV 和详情头共用。
    QString row_status_text(const Row& row) const;
    // 单元格文本，结果表和 CSV 共用。
    std::string cell_text(const Row& row, const engine::xml::XmlColumn& column) const;
    // 结果表列和表头由模式声明提供，列策略使用共用装配件。
    void apply_result_columns();
    // 选中行后刷新详情栏。
    void show_detail_for_item(QTreeWidgetItem* item);
    // 将差异 ID 和复制按钮填入树，详情栏和弹窗共用。
    void fill_id_tree(QTreeWidget* tree, const std::vector<XmlDetailId>& ids);
    QTreeWidgetItem* item_for_visible_row(int index) const;

    // 结果表与详情栏之间的分隔器和两个折叠按钮。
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
    // 工作线程不得读取控件，启动前快照对齐选项。
    bool align_at_task_start_ = true;
    QTreeWidget* result_tree_ = nullptr;
    QWidget* detail_panel_ = nullptr;
    QLabel* detail_head_ = nullptr;
    QPlainTextEdit* detail_view_ = nullptr;
    QTreeWidget* id_list_ = nullptr;
    TaskShell* task_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* stats_label_ = nullptr;
    // 最近一次比较中的目录遍历错误，统计标签会显示并标记结论不可信。
    QStringList last_scan_errors_;
    QPushButton* clear_button_ = nullptr;
    QPushButton* export_button_ = nullptr;   // 比较期间一起禁用
    bool last_compare_cancelled_ = false;
    int last_compare_total_ = 0;
    int selected_visible_ = -1;
    // 已应用到结果表上的"列签名"：列变了才重装表头（免得每次刷新都把用户拖过的列宽复位）
    std::string applied_columns_;
    // 上一次比较使用的两侧目录，用于统计标签显示文件夹名。
    QString compared_a_;
    QString compared_b_;
    std::vector<Row> results_;
    std::vector<int> visible_;   // results_ 的下标（当前筛选后）
    std::vector<QString> row_texts_;
    std::vector<QTreeWidgetItem*> row_items_;  // 与 visible_ 一一对应
    int scan_count_ = 0;
    const plugin::Registry* registry_ = nullptr;  // 可空（见 set_registry）
    // 启动工作线程前快照模式 key。
    QString mode_key_at_task_start_;
};

}  // namespace xrkit::shell
