#pragma once
// 编码转换页：收集参数、显示引擎结果、更新日志和状态栏。
// 编码判定与转换由 engine::text 实现，批处理由 engine::text::batch 实现。
// 每行的判定步骤直接使用 ConvertOutcome::step_label。
// 暂停状态由页面维护，像素尺寸统一经过 core::px()。

#include "page_base.h"

#include "../dialog_start.h"

#include "xrkit/engine/text/batch.h"
#include "xrkit/engine/text/convert.h"
#include "xrkit/engine/text/sniff.h"

#include <QString>

#include <atomic>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace xrkit::shell {

class TaskShell;
class VirtualList;
class ScrollViewport;

class ConvertPage : public PageBase {
public:
    explicit ConvertPage(QWidget* parent = nullptr);
    // 析构时撤销页面注册的编码确认器，避免回调指向已销毁对象。
    ~ConvertPage() override;

    // 同步转换一个文件（界面与自检共用同一条入口）。
    // `out_dir` 为空 ⇒ 原地（此时只有 `needs_rewrite` 为真才写盘）。
    engine::text::ConvertOutcome convert_one(const QString& source_path, const QString& out_dir,
                                             const QString& source_enc, const QString& target_enc);

    // ⑬13.6：暂停状态机在 App 这边（任务壳不管它）。
    // 工作循环每一步都调 `wait_if_paused()`；被拦住就计数（自检据此证明"真的拦住了"）。
    void set_paused(bool paused);
    bool paused() const { return paused_.load(); }
    void toggle_pause();
    // 只在"暂停中"返回 false（并记一次拦截）。自检用非阻塞模式验证语义。
    // 取消状态也能打断暂停等待。
    bool wait_if_paused(bool block);

    void add_row(const QString& text);
    void refresh_rows();

    QComboBox* source_combo() const { return source_combo_; }
    QComboBox* target_combo() const { return target_combo_; }
    QLineEdit* source_edit() const { return source_edit_; }
    QLineEdit* output_edit() const { return output_edit_; }
    VirtualList* rows() const { return rows_; }
    // 结果行列表外层的页内视口，负责滚动和几何测量。
    ScrollViewport* rows_viewport() const { return rows_viewport_; }
    // 行数变了 ⇒ 把内容高同步给那层视口（自检直接驱它，避免"只有跑完一批才生效"）
    void sync_rows_viewport() { sync_inner_scroll(); }
    TaskShell* task() const { return task_; }
    QLabel* status() const { return status_; }
    int pause_gate_hits() const { return pause_gate_hits_.load(); }

    // 批处理相关控件
    QLineEdit* ext_edit() const { return ext_edit_; }
    QCheckBox* recursive_box() const { return recursive_box_; }
    QCheckBox* backup_box() const { return backup_box_; }
    QLineEdit* exclude_edit() const { return exclude_edit_; }
    QPushButton* start_button() const { return start_button_; }
    QPushButton* pause_button() const { return pause_button_; }
    QPushButton* restore_button() const { return restore_button_; }
    QPushButton* clear_backup_button() const { return clear_backup_button_; }
    QPushButton* open_output_button() const { return open_output_button_; }
    QPushButton* export_button() const { return export_button_; }

    // 上一次批处理的**扫描台账**（"递归了几层 / 扫到多少文件 / 各自为什么被刷掉"）。
    // 零静默那条纪律要求它一定非空；自检读它，而不是把日志串反解析一遍。
    QString last_scan_text() const { return last_scan_text_; }
    // 上一次批处理的结果（导出统计与自检都读它）
    const engine::text::BatchOutcome& last_outcome() const { return last_outcome_; }
    bool stats_ready() const { return stats_ready_; }

    // 从当前界面取值（自检与导出统计共用同一份口径，不再各读一遍）
    QStringList extensions() const;
    QStringList backup_extensions() const;
    std::string current_source_encoding() const;
    std::string current_target_encoding() const;
    engine::text::BatchOptions batch_options_for(const QString& source, const QString& out_dir) const;

    // 恢复备份、清空备份、打开输出和导出统计按钮
    void run_restore();
    void run_clear_backup();
    void open_output();
    bool export_stats(const QString& path, QString* problem);
    // 跑一批（走任务壳；工作线程里**不碰任何 UI**，只回投进度/消息）
    void run_batch(const QString& source, const QString& out_dir);

    // 声明各选择对话框的起点判据。
    DialogStart source_dialog_start() const;
    DialogStart output_dialog_start() const;

private:
    void fill_encoding_combos();
    void sync_backup_enabled();       // 输出目录非空时禁用备份勾选框
    // 在主线程记录批处理结果快照
    void record_stats(const engine::text::BatchOutcome& outcome, const QString& source,
                      const QString& out_dir, const QString& source_enc, const QString& target_enc);
    void set_busy(bool busy);         // 任务运行期间禁用相关按钮

    QLineEdit* source_edit_ = nullptr;
    QLineEdit* output_edit_ = nullptr;
    QLineEdit* ext_edit_ = nullptr;
    QLineEdit* exclude_edit_ = nullptr;
    QCheckBox* recursive_box_ = nullptr;
    QCheckBox* backup_box_ = nullptr;
    QComboBox* source_combo_ = nullptr;
    QComboBox* target_combo_ = nullptr;
    QPushButton* start_button_ = nullptr;
    QPushButton* pause_button_ = nullptr;
    QPushButton* restore_button_ = nullptr;
    QPushButton* clear_backup_button_ = nullptr;
    QPushButton* open_output_button_ = nullptr;
    QPushButton* export_button_ = nullptr;
    VirtualList* rows_ = nullptr;
    // 结果区的页内视口
    ScrollViewport* rows_viewport_ = nullptr;
    TaskShell* task_ = nullptr;
    QLabel* status_ = nullptr;
    std::vector<QString> row_texts_;
    std::atomic<bool> paused_{false};
    // 暂停拦截计数由工作线程递增
    std::atomic<int> pause_gate_hits_{0};
    QString last_scan_text_;
    engine::text::BatchOutcome last_outcome_;
    // 生成 last_outcome_ 时的参数快照，导出统计读取快照而非实时界面值
    engine::text::ConvertStats stats_{};
    bool stats_ready_ = false;
};

}  // namespace xrkit::shell
