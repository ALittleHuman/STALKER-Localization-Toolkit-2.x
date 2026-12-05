#pragma once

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
    ~FontPackPage() override;

    // 11.8：字体状态（**唯一判据**在引擎里；页面只是显示）
    engine::font::CjkFontCheck check_font(const QString& font_path) const;
    QString font_state_text(const QString& font_path) const;
    bool build(const QString& xml_dir, const QString& font_path, const QString& out_dir,
               QString* reason);

    struct BuildOutcome {
        bool refused = false;                 // 11.9：缺字形/检测失败 ⇒ 拒绝（没建任何目录）
        bool ok = false;                      // 引擎出包成功
        bool fallback_used = false;           // 走了繁体回退（界面要加一句"已按繁体回退生成"）
        engine::font::CjkFontCheck check;
        engine::font::PackageResult result;
        QString reason;                       // 拒绝/失败的理由（原样来自引擎与状态标记）
    bool ixr = false;                    // IX-Ray（矢量）走外部 fonttools 助手
    int ixr_added = 0;
    int ixr_missing = 0;
    QStringList ixr_missing_cps;    // U+XXXX（弹窗/状态里点名）
    int ixr_fonts = 0;                   // 产出的字体个数（报告里每个字体一条）
        int ixr_texts = 0;
        int ixr_copied = 0;                   // 写进产物的文本 XML 个数
    QString ixr_log;                     // 助手输出尾巴（失败时贴出来）
    int patch_count = 0;
    QStringList patch_dirs;              // `<out>/_patches/font±N`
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

    bool apply_font_choice(const QString& path, QString* problem);
    bool remember_font(const QString& path, QString* problem);
    bool open_output(QString* problem);
    std::vector<int> size_offsets() const;
    void update_size_button_text();

    DialogStart xml_dialog_start() const;
    DialogStart font_dialog_start() const;
    DialogStart out_dialog_start() const;

    engine::font::PackageOptions options_for(const QString& xml_dir, const QString& font_path,
                                             const QString& out_dir) const;

private:
    void refresh_state();
    void refresh_weight_controls();
    void preview_weight();
    void sync_lang_edit();
    void sync_suffix_edit();
    // 弹出字库选择器（宿主唯一一份）并返回它 —— 自检要驱动它（双击＝选择）
    QDialog* open_font_picker();

    QLineEdit* xml_edit_ = nullptr;
    QLineEdit* font_edit_ = nullptr;
    QLineEdit* out_edit_ = nullptr;
    QLineEdit* pack_edit_ = nullptr;     // IX-Ray 参照包（整包目录）
    QWidget* pack_row_ = nullptr;        // 那一行（位图模式下隐藏）
    QWidget* scan_row_ = nullptr;       // 「扫描参照包」那一行（IX-Ray 专属）
    QString ixr_pack_at_start_;          // 起 worker 前的快照（worker 不许读控件）
    QString ixr_text_at_start_;          // 「文本 XML」快照＝字符集来源
    QString ixr_lang_at_start_;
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
    QPushButton* open_out_button_ = nullptr;
    QLabel* state_label_ = nullptr;
    QLabel* result_label_ = nullptr;
    TaskShell* task_ = nullptr;
    mutable std::atomic<int> refused_count_{0};
    // worker 算完的结果 ⇒ 主线程收尾回调取走（互斥保护；只在 worker 与主线程各一处访问）
    mutable std::mutex outcome_mutex_;
    std::shared_ptr<const BuildOutcome> pending_outcome_;
};

}  // namespace xrkit::shell
