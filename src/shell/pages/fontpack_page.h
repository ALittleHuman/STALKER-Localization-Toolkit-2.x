#pragma once
// 汉化包生成页：调用 engine::font 完成出包，并显示字体状态和构建结果。
// 字体四态与缺字形检查由引擎判定，页面只负责展示。
// 系统字体候选、过滤和默认选择逻辑位于 font_picker。

#include "page_base.h"

#include "../dialog_start.h"
#include "../multi_combo.h"

#include "xrkit/engine/font/metrics.h"
#include "xrkit/engine/font/package.h"

#include <QString>
#include <QStringList>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

class QCheckBox;
class QComboBox;
class QDialog;
class QLabel;
class QLineEdit;
class QListWidget;
class QMenu;
class QPushButton;
class QToolButton;

namespace xrkit::shell {

class TaskShell;

class FontPackPage : public PageBase {
public:
    explicit FontPackPage(QWidget* parent = nullptr);
    // 析构时先停止并等待任务线程。
    ~FontPackPage() override;

    // 字体状态由引擎判定，页面只负责显示。
    engine::font::CjkFontCheck check_font(const QString& font_path) const;
    QString font_state_text(const QString& font_path) const;
    // 缺字形时直接拒绝，不创建输出目录。
    // 本方法只能在主线程调用，工作线程应使用 prepare/run_build。
    bool build(const QString& xml_dir, const QString& font_path, const QString& out_dir,
               QString* reason);

    // 将读取控件和引擎构建分开：
    // prepare 在主线程读取参数，run_build 在工作线程执行，apply_result 在主线程更新界面。
    struct BuildOutcome {
        bool refused = false;                 // 缺字形或检测失败，未创建目录
        bool ok = false;                      // 引擎出包成功
        bool fallback_used = false;           // 使用繁体回退
        engine::font::CjkFontCheck check;
        engine::font::PackageResult result;
        QString reason;                       // 拒绝或失败原因
    bool ixr = false;                    // IX-Ray 矢量模式使用 fonttools 助手
    int ixr_added = 0;
    int ixr_missing = 0;
    QStringList ixr_missing_cps;    // 缺失码点，格式 U+XXXX
    QStringList ixr_warnings;
    int ixr_fonts = 0;                   // 产出的字体数量
        int ixr_texts = 0;
        int ixr_copied = 0;                   // 写入产物的文本 XML 数量
    QString ixr_log;                     // 助手输出末尾，失败时显示
    // 字号补丁：基础包成功后逐档生成，任一失败则 ok=false
    int patch_count = 0;
    QStringList patch_dirs;              // 字号补丁目录
    };
    engine::font::PackageOptions prepare(const QString& xml_dir, const QString& font_path,
                                         const QString& out_dir) const;
    BuildOutcome run_build(const engine::font::PackageOptions& options) const;
    BuildOutcome run_build_one(const engine::font::PackageOptions& options) const;
    void apply_result(const BuildOutcome& outcome);

    // worker 里算完的结果 ⇒ 交给主线程收尾回调（见 TaskShell::set_finish_handler）
    void publish_outcome(std::shared_ptr<const BuildOutcome> outcome);
    std::shared_ptr<const BuildOutcome> take_pending_outcome();

    QLineEdit* xml_edit() const { return xml_edit_; }
    QLineEdit* font_edit() const { return font_edit_; }
    QLineEdit* out_edit() const { return out_edit_; }
    QLineEdit* pack_edit() const { return pack_edit_; }
    QWidget* pack_row() const { return pack_row_; }
    QComboBox* game_combo() const { return game_combo_; }
    QComboBox* lang_combo() const { return lang_combo_; }
    QLineEdit* lang_edit() const { return lang_edit_; }
    QComboBox* suffix_combo() const { return suffix_combo_; }
    QLineEdit* suffix_edit() const { return suffix_edit_; }
    MultiSelectComboBox* size_combo() const { return size_combo_; }
    QLabel* state_label() const { return state_label_; }
    QLabel* result_label() const { return result_label_; }
    TaskShell* task() const { return task_; }
    int refused_count() const { return refused_count_.load(); }

    // 字体选择器由 font_picker.h 提供，页面与 api.ui.pick_font 共用。
    // 选择字体后更新输入框、刷新状态并写入 user.ltx；失败时返回 false 和原因。
    bool apply_font_choice(const QString& path, QString* problem);
    bool remember_font(const QString& path, QString* problem);
    // 打开输出目录，目录无效或打开失败时返回原因。
    bool open_output(QString* problem);
    // 返回额外字号档位；标准档位始终生成，0 不包含在内。
    std::vector<int> size_offsets() const;
    void update_size_button_text();

    // 三个选择对话框的起点判据。
    DialogStart xml_dialog_start() const;
    DialogStart font_dialog_start() const;
    DialogStart out_dialog_start() const;

    engine::font::PackageOptions options_for(const QString& xml_dir, const QString& font_path,
                                             const QString& out_dir) const;

private:
    void refresh_state();
    void refresh_weight_controls();
    void preview_weight();
    void sync_lang_edit();      // 仅自定义语言时显示输入框
    void sync_suffix_edit();    // 仅自定义后缀时显示输入框
    // 打开字库选择器并返回对话框指针
    QDialog* open_font_picker();
    // 字体预览的两行样本文本

    QLineEdit* xml_edit_ = nullptr;
    QLineEdit* font_edit_ = nullptr;
    QLineEdit* out_edit_ = nullptr;
    QLineEdit* pack_edit_ = nullptr;     // IX-Ray 参照包（整包目录）
    QWidget* pack_row_ = nullptr;        // 那一行（位图模式下隐藏）
    QWidget* scan_row_ = nullptr;       // 「扫描参照包」那一行（IX-Ray 专属）
    QString ixr_pack_at_start_;          // 起 worker 前的快照（worker 不许读控件）
    QString ixr_text_at_start_;          // 「文本 XML」快照＝字符集来源
    QString ixr_lang_at_start_;  // 语言选择快照，供工作线程读取
    bool jsgme_at_start_ = false;
    QString jsgme_name_at_start_;
    QComboBox* game_combo_ = nullptr;
    QComboBox* weight_combo_ = nullptr;
    QLabel* weight_hint_ = nullptr;
    QPushButton* weight_preview_ = nullptr;
    QComboBox* lang_combo_ = nullptr;
    QLineEdit* lang_edit_ = nullptr;
    QComboBox* suffix_combo_ = nullptr;
    QLineEdit* suffix_edit_ = nullptr;
    MultiSelectComboBox* size_combo_ = nullptr;
    QCheckBox* cyrillic_box_ = nullptr;
    QCheckBox* jsgme_box_ = nullptr;
    QPushButton* open_out_button_ = nullptr;
    QLabel* state_label_ = nullptr;
    QLabel* result_label_ = nullptr;
    TaskShell* task_ = nullptr;
    // 拒绝计数由工作线程递增，使用原子量；run_build 为 const 成员。
    mutable std::atomic<int> refused_count_{0};
    // 工作线程结果由主线程收尾回调取走，使用互斥保护。
    mutable std::mutex outcome_mutex_;
    std::shared_ptr<const BuildOutcome> pending_outcome_;
    // 字体状态缓存，跨对话框复用，避免重复解析。
};

}  // namespace xrkit::shell
