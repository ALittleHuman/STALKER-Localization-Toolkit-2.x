#include "convert_page.h"
#include "../i18n.h"

#include "xrkit/core/theme.h"
#include "xrkit/engine/text/encodings.h"
#include "xrkit/engine/text/encoding.h"

#include "../task_shell.h"
#include "../page_ui_kit.h"
#include "../scroll_viewport.h"
#include "../virtual_list.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QThread>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdlib>
#include <memory>

namespace xrkit::shell {
namespace {

namespace etxt = xrkit::engine::text;

QString utf8(const std::string& text) { return QString::fromStdString(text); }

// 手动指定时能选的编码：**只列我们对拍过的那些**（严格解码 + 有损替换都有 golden）。
// 没对拍的编码宁可不给选，也不让人选到一个我们没验证过的行为。
//
// 扫描台账的那一行（**零静默**：递归几层、扫到多少、各自为什么被刷掉）。
// 页面只负责把它画出来，计数**全部来自引擎**（`CollectReport`），不在这里重算。
QString scan_line_of(const etxt::BatchOutcome& outcome) {
    const etxt::CollectReport& c = outcome.collect;
    if (outcome.single_file) return xrkit::shell::tr_zh("扫描：单个文件");
    QString text = xrkit::shell::tr_zh("扫描：递归 %1 层，目录 %2 个，文件 %3 个 ⇒ 选中 %4")
                       .arg(c.depth)
                       .arg(c.dirs)
                       .arg(c.files_seen)
                       .arg(c.selected);
    text += xrkit::shell::tr_zh("，后缀不符 %1").arg(c.skipped_ext);
    text += xrkit::shell::tr_zh("，命中排除 %1").arg(c.skipped_excluded);
    text += xrkit::shell::tr_zh("，备份区跳过 %1").arg(c.skipped_backup);
    if (c.skipped_depth > 0) text += xrkit::shell::tr_zh("，只扫顶层挡掉 %1").arg(c.skipped_depth);
    if (!c.errors.empty()) text += xrkit::shell::tr_zh("，遍历错误 %1").arg(c.errors.size());
    if (outcome.deferred > 0) {
        text += xrkit::shell::tr_zh("，延迟判定 %1（回填 %2）")
                    .arg(outcome.deferred)
                    .arg(outcome.deferred_encoding.empty()
                             ? QStringLiteral("-")
                             : utf8(outcome.deferred_encoding));
    }
    return text;
}

QStringList parse_extensions(const QString& text) {
    QStringList out;
    const QStringList parts = text.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        const QString item = part.trimmed().toLower();
        if (!item.isEmpty()) out << item;
    }
    return out;
}

// 一次批处理的结果盒子：**工作线程只写它，主线程只读它**（13.2：worker 不碰 UI）。
struct BatchResultBox {
    etxt::BatchOutcome outcome;
    QString source;
    QString out_dir;
    QString source_enc;
    QString target_enc;
};

void install_encoding_confirm_modal(QWidget* owner) {
    if (etxt::has_encoding_confirm()) return;
    QThread* const ui_thread = QThread::currentThread();
    etxt::set_encoding_confirm([owner, ui_thread](const etxt::EncodingConfirmRequest& request,
                                                  std::string* chosen) {
        (void)chosen;   // 「改成别的编码」留到下一批（要一个带编码下拉的对话框）；本批只问"按不按判定"
        const auto ask = [owner, &request]() {
            QMessageBox box(owner);
            box.setWindowTitle(xrkit::shell::tr_zh("编码判定确认"));
            // 问句文案来自引擎（`sniff.cpp` 的唯一一份）—— 页面**不重拼**（⑨9.7 同一条纪律）
            box.setText(QString::fromStdString(request.question));
            box.setInformativeText(xrkit::shell::tr_zh("「取消」＝这一份不转换（不会替您选择）。"));
            box.setIcon(QMessageBox::Question);
            box.setStandardButtons(QMessageBox::Ok | QMessageBox::Cancel);
            box.setDefaultButton(QMessageBox::Ok);
            box.button(QMessageBox::Ok)->setText(xrkit::shell::tr_zh("按此转换"));
            box.button(QMessageBox::Cancel)->setText(xrkit::shell::tr_zh("取消（不转）"));
            return box.exec() == QMessageBox::Ok ? etxt::EncodingConfirmOutcome::Confirmed
                                                 : etxt::EncodingConfirmOutcome::Cancelled;
        };
        if (QThread::currentThread() == ui_thread) return ask();   // 已经在主线程 ⇒ 直接弹
        etxt::EncodingConfirmOutcome answer = etxt::EncodingConfirmOutcome::Cancelled;
        const bool invoked = QMetaObject::invokeMethod(
            owner, [&ask, &answer]() { answer = ask(); }, Qt::BlockingQueuedConnection);
        // 投递失败（owner 已销毁 / 没有事件循环）⇒ 保守地按**取消**处理（不替用户选）
        if (!invoked) return etxt::EncodingConfirmOutcome::Cancelled;
        return answer;
    });
}

}  // namespace

ConvertPage::ConvertPage(QWidget* parent)
    : PageBase(QStringLiteral("convert"), xrkit::shell::tr_zh("编码转换"), parent) {
    install_encoding_confirm_modal(this);
    source_edit_ = new QLineEdit;
    source_edit_->setObjectName(QStringLiteral("convert_source"));
    source_edit_->setPlaceholderText(xrkit::shell::tr_zh("源文件或目录"));
    output_edit_ = new QLineEdit;
    output_edit_->setObjectName(QStringLiteral("convert_output"));
    output_edit_->setPlaceholderText(xrkit::shell::tr_zh("输出目录"));

    const auto source_judge = [this]() { return source_dialog_start(); };
    const auto output_judge = [this]() { return output_dialog_start(); };

    auto make_row = [this](const QString& label, QLineEdit* edit, const QString& title,
                           std::function<DialogStart()> judge) {
        auto* container = ui::make_transparent_row();
        auto* row = new QHBoxLayout(container);
        row->setContentsMargins(0, 0, 0, 0);
        row->addWidget(new QLabel(label), 0);
        row->addWidget(edit, 1);
        auto* browse = new QPushButton(xrkit::shell::tr_zh("选择…"));
        row->addWidget(browse, 0);
        QObject::connect(browse, &QPushButton::clicked, this, [this, edit, title, judge] {
            const QString picked = QFileDialog::getExistingDirectory(
                this, title, resolve_dialog_start(judge ? judge() : DialogStart{}));
            if (!picked.isEmpty()) edit->setText(QDir::toNativeSeparators(picked));
        });
        drop_zones_.attach_row(container, this);
        return container;
    };
    body_layout()->addWidget(make_row(xrkit::shell::tr_zh("源路径："), source_edit_,
                                      xrkit::shell::tr_zh("选择源目录"), source_judge));
    // 输出目录 ← 源路径（唯一才用；"输入目录多元或没有输入"由 `DialogStart` 自己判）
    body_layout()->addWidget(make_row(xrkit::shell::tr_zh("输出目录："), output_edit_,
                                      xrkit::shell::tr_zh("选择输出目录"), output_judge));

    source_combo_ = new QComboBox;
    source_combo_->setObjectName(QStringLiteral("convert_source_enc"));
    target_combo_ = new QComboBox;
    target_combo_->setObjectName(QStringLiteral("convert_target_enc"));
    fill_encoding_combos();
    auto* enc_row = new QHBoxLayout;
    enc_row->addWidget(new QLabel(xrkit::shell::tr_zh("源编码：")), 0);
    enc_row->addWidget(source_combo_, 0);
    enc_row->addSpacing(xrkit::core::px(12));
    enc_row->addWidget(new QLabel(xrkit::shell::tr_zh("目标编码：")), 0);
    enc_row->addWidget(target_combo_, 0);
    enc_row->addStretch(1);
    body_layout()->addLayout(enc_row);

    ext_edit_ = new QLineEdit;
    ext_edit_->setObjectName(QStringLiteral("convert_exts"));
    ext_edit_->setText(QStringLiteral(".xml"));
    ext_edit_->setMaximumWidth(xrkit::core::px(140));
    ext_edit_->setPlaceholderText(QStringLiteral(".xml"));
    recursive_box_ = new QCheckBox(xrkit::shell::tr_zh("递归子目录"));
    recursive_box_->setObjectName(QStringLiteral("convert_recursive"));
    recursive_box_->setChecked(true);
    backup_box_ = new QCheckBox(QStringLiteral("备份到 源目录\\backup"));
    backup_box_->setObjectName(QStringLiteral("convert_backup"));
    backup_box_->setChecked(true);
    exclude_edit_ = new QLineEdit;
    exclude_edit_->setObjectName(QStringLiteral("convert_exclude"));
    exclude_edit_->setPlaceholderText(xrkit::shell::tr_zh("排除模式（逗号分隔，如 *backup*,temp*）"));
    auto* opt_row = new QHBoxLayout;
    opt_row->addWidget(new QLabel(xrkit::shell::tr_zh("扩展名：")), 0);
    opt_row->addWidget(ext_edit_, 0);
    opt_row->addWidget(recursive_box_, 0);
    opt_row->addWidget(backup_box_, 0);
    opt_row->addSpacing(xrkit::core::px(12));
    opt_row->addWidget(new QLabel(xrkit::shell::tr_zh("排除：")), 0);
    opt_row->addWidget(exclude_edit_, 1);
    body_layout()->addLayout(opt_row);
    QObject::connect(output_edit_, &QLineEdit::textChanged, this,
                     [this](const QString&) { sync_backup_enabled(); });
    sync_backup_enabled();

    rows_ = new VirtualList;
    rows_->setObjectName(QStringLiteral("convert_rows"));
    rows_->set_row_height(xrkit::core::px(20));
    rows_->set_row_text_provider([this](int row) -> QString {
        if (row < 0 || row >= static_cast<int>(row_texts_.size())) return QString();
        return row_texts_[static_cast<size_t>(row)];
    });
    rows_viewport_ = make_inner_scroll(rows_, QStringLiteral("convert_rows_viewport"));
    auto* rows_pane = new ui::ResultPane;
    rows_pane->setObjectName(QStringLiteral("convert_rows_pane"));
    rows_pane->add_content(rows_viewport_, 1);
    body_layout()->addWidget(rows_pane, 1);
    if (rows_viewport_ != nullptr) {
        rows_viewport_->set_self_scrolling_body(true);
        rows_viewport_->set_offset_delegate([this](int value) {
            if (rows_ != nullptr) rows_->set_scroll_top(value);
        });
    }

    // ⑬13.6：任务壳负责 running/线程/失败路径/进度；**暂停是 App 自己的状态机**。
    task_ = new TaskShell(this);
    task_->set_idle_status(xrkit::shell::tr_zh("就绪"));  // ⑬13.5：空闲文案必须非空
    task_->set_message_handler([this](const QString& text) { add_row(text); });
    task_->set_cancel_confirm([this] {
        return QMessageBox::question(this, xrkit::shell::tr_zh("确认"),
                                     xrkit::shell::tr_zh("确定要取消当前转换任务吗？")) ==
               QMessageBox::Yes;
    });
    footer_layout()->addWidget(task_->panel(), 0);

    status_ = new QLabel;
    status_->setObjectName(QStringLiteral("convert_status"));
    status_->setWordWrap(true);
    add_action_status(task_->status_label());
    add_action_status(status_);

    start_button_ = add_action(xrkit::shell::tr_zh("开始转换"));
    start_button_->setObjectName(QStringLiteral("convert_start"));
    pause_button_ = add_action(xrkit::shell::tr_zh("暂停"));
    pause_button_->setObjectName(QStringLiteral("convert_pause"));
    QObject::connect(pause_button_, &QPushButton::clicked, this, [this] {
        toggle_pause();
        pause_button_->setText(paused() ? xrkit::shell::tr_zh("继续") : xrkit::shell::tr_zh("暂停"));
    });
    restore_button_ = add_action(xrkit::shell::tr_zh("恢复备份"));
    restore_button_->setObjectName(QStringLiteral("convert_restore"));
    QObject::connect(restore_button_, &QPushButton::clicked, this, [this] { run_restore(); });
    clear_backup_button_ = add_action(xrkit::shell::tr_zh("清空备份"));
    clear_backup_button_->setObjectName(QStringLiteral("convert_clear_backup"));
    QObject::connect(clear_backup_button_, &QPushButton::clicked, this,
                     [this] { run_clear_backup(); });
    open_output_button_ = add_action(xrkit::shell::tr_zh("打开输出"));
    open_output_button_->setObjectName(QStringLiteral("convert_open_out"));
    QObject::connect(open_output_button_, &QPushButton::clicked, this, [this] { open_output(); });
    export_button_ = add_action(xrkit::shell::tr_zh("导出统计"));
    export_button_->setObjectName(QStringLiteral("convert_export_stats"));
    QObject::connect(export_button_, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getSaveFileName(
            this, xrkit::shell::tr_zh("导出统计"),
            xrkit::shell::tr_zh("转换统计_%1.csv").arg(
                QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))),
            xrkit::shell::tr_zh("CSV 文件 (*.csv)"));
        if (path.isEmpty()) return;
        QString problem;
        if (!export_stats(path, &problem)) {
            status_->setText(problem);
            return;
        }
        status_->setText(xrkit::shell::tr_zh("统计已导出：%1").arg(QDir::toNativeSeparators(path)));
        log_to_host(xrkit::shell::tr_zh("统计已导出到：%1").arg(QDir::toNativeSeparators(path)));
    });

    QObject::connect(start_button_, &QPushButton::clicked, this, [this] {
        const QString source = source_edit_->text().trimmed();
        if (source.isEmpty()) {
            status_->setText(xrkit::shell::tr_zh("请先选源路径"));
            return;
        }
        const QString out_dir = output_edit_->text().trimmed();
        if (out_dir.isEmpty() &&
            (backup_box_ == nullptr || !backup_box_->isChecked())) {
            const auto answer = QMessageBox::warning(
                this, xrkit::shell::tr_zh("未备份警告"),
                QStringLiteral("输出目录为空，且没有勾选「备份到 源目录\\backup」。\n\n"
                               "这会在原文件上直接改写，且没有备份可恢复。\n"
                               "确定继续转换吗？"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                status_->setText(xrkit::shell::tr_zh("已取消：原地转换未备份"));
                return;
            }
        }
        run_batch(source, out_dir);
    });

    refresh_rows();
}

ConvertPage::~ConvertPage() { etxt::set_encoding_confirm(nullptr); }

void ConvertPage::fill_encoding_combos() {
    source_combo_->addItem(xrkit::shell::tr_zh("自动"), QStringLiteral("auto"));
    for (const std::string& name : etxt::manual_encodings()) {
        source_combo_->addItem(utf8(name), utf8(name));
        target_combo_->addItem(utf8(name), utf8(name));
    }
    for (const std::string& name : etxt::target_only_encodings()) {
        target_combo_->addItem(utf8(name), utf8(name));
    }
    target_combo_->setCurrentIndex(0);  // utf-8
}

QStringList ConvertPage::extensions() const { return parse_extensions(ext_edit_->text()); }

QStringList ConvertPage::backup_extensions() const {
    QStringList exts = extensions();
    if (exts.isEmpty()) exts << QStringLiteral(".xml");
    return exts;
}

std::string ConvertPage::current_source_encoding() const {
    return source_combo_->currentData().toString().toUtf8().toStdString();
}

std::string ConvertPage::current_target_encoding() const {
    return target_combo_->currentData().toString().toUtf8().toStdString();
}

void ConvertPage::sync_backup_enabled() {
    if (backup_box_ == nullptr || output_edit_ == nullptr) return;
    const bool in_place = output_edit_->text().trimmed().isEmpty();
    backup_box_->setEnabled(in_place);
    if (!in_place) backup_box_->setChecked(false);
}

etxt::BatchOptions ConvertPage::batch_options_for(const QString& source,
                                                  const QString& out_dir) const {
    etxt::BatchOptions options;
    options.source = source.toUtf8().toStdString();
    options.output_dir = out_dir.toUtf8().toStdString();
    const QStringList exts = extensions();
    for (const QString& ext : exts) options.extensions.push_back(ext.toStdString());
    options.recursive = recursive_box_ == nullptr ? true : recursive_box_->isChecked();
    options.backup = backup_box_ == nullptr ? false : backup_box_->isChecked();
    options.exclude_patterns = exclude_edit_ == nullptr
                                   ? std::string()
                                   : exclude_edit_->text().trimmed().toStdString();
    options.source_encoding = current_source_encoding();
    options.target_encoding = current_target_encoding();
    return options;
}

engine::text::ConvertOutcome ConvertPage::convert_one(const QString& source_path,
                                                      const QString& out_dir,
                                                      const QString& source_enc,
                                                      const QString& target_enc) {
    etxt::ConvertOptions options;
    options.source_encoding = source_enc.toUtf8().toStdString();
    options.target_encoding = target_enc.toUtf8().toStdString();
    options.to_output_dir = !out_dir.isEmpty();
    QString target;
    if (!out_dir.isEmpty()) {
        QDir dir(out_dir);
        target = dir.filePath(QFileInfo(source_path).fileName());
    }
    return etxt::convert_file(source_path.toUtf8().toStdString(), target.toUtf8().toStdString(), options);
}

void ConvertPage::set_paused(bool paused) { paused_.store(paused); }

void ConvertPage::toggle_pause() { set_paused(!paused()); }

bool ConvertPage::wait_if_paused(bool block) {
    if (!paused_.load()) return true;
    ++pause_gate_hits_;
    while (block && paused_.load()) {
        if (task_ != nullptr && task_->cancel_requested()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return !paused_.load();
}

void ConvertPage::add_row(const QString& text) {
    row_texts_.push_back(text);
    rows_->set_row_count(static_cast<int>(row_texts_.size()));
    sync_inner_scroll();
}

void ConvertPage::refresh_rows() {
    rows_->set_row_count(static_cast<int>(row_texts_.size()));
    sync_inner_scroll();
}

void ConvertPage::record_stats(const etxt::BatchOutcome& outcome, const QString& source,
                               const QString& out_dir, const QString& source_enc,
                               const QString& target_enc) {
    last_outcome_ = outcome;
    last_scan_text_ = scan_line_of(outcome);
    stats_ = etxt::ConvertStats{};
    stats_.generated_at = QDateTime::currentDateTime()
                              .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                              .toStdString();
    stats_.source = source.toStdString();
    stats_.single_file = outcome.single_file;
    stats_.output_dir = out_dir.toStdString();
    stats_.source_enc = source_enc.toStdString();
    stats_.target_enc = target_enc.toStdString();
    stats_.candidates = static_cast<uint64_t>(outcome.candidates);
    stats_.processed = static_cast<uint64_t>(outcome.processed);
    stats_.success = static_cast<uint64_t>(outcome.success);
    stats_.skipped = static_cast<uint64_t>(outcome.skipped);
    stats_.failed = static_cast<uint64_t>(outcome.failed);
    stats_.duration = outcome.duration;
    stats_ready_ = true;
    const QString qualifier = (outcome.low_confidence > 0 || outcome.override_decl > 0)
                                  ? xrkit::shell::tr_zh("（低置信 %1 / 否决声明 %2 / 判定≠实解 %3）")
                                        .arg(outcome.low_confidence)
                                        .arg(outcome.override_decl)
                                        .arg(outcome.used_mismatch)
                                  : QString();
    if (outcome.needs_confirm) {
        status_->setText(xrkit::shell::tr_zh("需要用户确认（未转换）：成功 %1 / 跳过 %2 / 失败 %3%4")
                             .arg(outcome.success)
                             .arg(outcome.skipped)
                             .arg(outcome.failed)
                             .arg(qualifier));
    } else if (outcome.cancelled) {
        status_->setText(utf8(outcome.stop_reason));
    } else if (outcome.exit_code != 0) {
        status_->setText(xrkit::shell::tr_zh("完成，但有失败：成功 %1 / 跳过 %2 / 失败 %3%4")
                             .arg(outcome.success)
                             .arg(outcome.skipped)
                             .arg(outcome.failed)
                             .arg(qualifier));
    } else {
        status_->setText(xrkit::shell::tr_zh("全部完成：成功 %1 / 跳过 %2 / 失败 %3%4")
                             .arg(outcome.success)
                             .arg(outcome.skipped)
                             .arg(outcome.failed)
                             .arg(qualifier));
    }
}

void ConvertPage::set_busy(bool busy) {
    if (start_button_ != nullptr) start_button_->setEnabled(!busy);
    if (restore_button_ != nullptr) restore_button_->setEnabled(!busy);
    if (clear_backup_button_ != nullptr) clear_backup_button_->setEnabled(!busy);
}

void ConvertPage::run_batch(const QString& source, const QString& out_dir) {
    const etxt::BatchOptions options = batch_options_for(source, out_dir);
    if (options.source.empty()) {
        status_->setText(xrkit::shell::tr_zh("请先选源路径"));
        return;
    }
    if (options.extensions.empty() && !QFileInfo(source).isFile()) {
        status_->setText(xrkit::shell::tr_zh("请输入文件扩展名，例如 .xml,.txt"));
        return;
    }
    auto box = std::make_shared<BatchResultBox>();
    box->source = source;
    box->out_dir = out_dir;
    box->source_enc = utf8(current_source_encoding());
    box->target_enc = utf8(current_target_encoding());

    set_busy(true);
    // ⑬13.2：工作线程**不许碰 UI**（连读控件都不行）—— 参数在主线程冻结成值传进去。
    const bool started = task_->run(
        xrkit::shell::tr_zh("编码转换"),
        [this, options, box](const ProgressSink& progress, const MessageSink& message) {
            etxt::BatchHooks hooks;
            hooks.should_stop = [this]() { return task_ != nullptr && task_->cancel_requested(); };
            hooks.gate = [this]() { return wait_if_paused(true); };
            hooks.message = [&message](const std::string& text) { message(text); };
            hooks.progress = [&progress](int done, int total) {
                progress(total <= 0 ? 100 : done * 100 / total);
            };
            box->outcome = etxt::convert_batch(options, hooks);
            if (!box->outcome.stop_reason.empty()) message(box->outcome.stop_reason);
            // 结果回到主线程再落到成员上（成员是 UI 侧状态，worker 不碰）
            QMetaObject::invokeMethod(
                this,
                [this, box] {
                    record_stats(box->outcome, box->source, box->out_dir, box->source_enc,
                                 box->target_enc);
                },
                Qt::QueuedConnection);
            QMetaObject::invokeMethod(this, [this] { set_busy(false); }, Qt::QueuedConnection);
        });
    if (!started) {
        set_busy(false);
        status_->setText(xrkit::shell::tr_zh("已有任务在跑，请等它结束或先取消"));
    }
}

void ConvertPage::run_restore() {
    const QString source = source_edit_->text().trimmed();
    if (source.isEmpty()) {
        status_->setText(xrkit::shell::tr_zh("请先选源目录（备份在 源目录\\backup 下）"));
        return;
    }
    const QString root = QFileInfo(source).isFile() ? QFileInfo(source).absolutePath() : source;
    etxt::BackupTaskOptions options;
    options.source_root = root.toUtf8().toStdString();
    options.recursive = recursive_box_ == nullptr ? true : recursive_box_->isChecked();
    const QStringList exts = backup_extensions();
    for (const QString& ext : exts) options.extensions.push_back(ext.toStdString());

    set_busy(true);
    const bool started = task_->run(
        xrkit::shell::tr_zh("恢复备份"),
        [this, options](const ProgressSink& progress, const MessageSink& message) {
            progress(0);
            etxt::BatchHooks hooks;
            hooks.should_stop = [this]() { return task_ != nullptr && task_->cancel_requested(); };
            hooks.gate = [this]() { return wait_if_paused(true); };
            hooks.message = [&message](const std::string& text) { message(text); };
            hooks.progress = [&progress](int done, int total) {
                progress(total <= 0 ? 100 : done * 100 / total);
            };
            const etxt::BackupTaskResult result = etxt::restore_backups(options, hooks);
            // 零静默：没有 backup 目录 / 没有 .bak / 有失败，各自说清楚（不报成"完成 0 个"）
            if (result.dir_missing) {
                message("未找到 backup 目录，无备份可恢复：" + options.source_root);
            } else if (result.total == 0) {
                message("未找到可恢复的 .bak 备份文件（扩展名：" + options.extensions.front() +
                        " 等）");
            } else if (result.cancelled) {
                message(result.stop_reason);
            } else {
                message("恢复结束：成功 " + std::to_string(result.ok) + " / 失败 " +
                        std::to_string(result.failed) + " / 候选 " +
                        std::to_string(result.total));
            }
            for (const std::string& e : result.errors) message("[恢复] " + e);
            progress(100);
            QMetaObject::invokeMethod(
                this,
                [this, result] {
                    set_busy(false);
                    if (result.dir_missing) {
                        status_->setText(xrkit::shell::tr_zh("未找到 backup 目录，无备份可恢复"));
                    } else if (result.failed > 0) {
                        status_->setText(xrkit::shell::tr_zh("恢复完成，但有失败：成功 %1 / 失败 %2")
                                             .arg(result.ok)
                                             .arg(result.failed));
                    } else {
                        status_->setText(
                            xrkit::shell::tr_zh("恢复完成：成功 %1 / 候选 %2").arg(result.ok).arg(result.total));
                    }
                },
                Qt::QueuedConnection);
        });
    if (!started) {
        set_busy(false);
        status_->setText(xrkit::shell::tr_zh("已有任务在跑，请等它结束或先取消"));
    }
}

void ConvertPage::run_clear_backup() {
    const QString source = source_edit_->text().trimmed();
    if (source.isEmpty()) {
        status_->setText(xrkit::shell::tr_zh("请先选源目录（备份在 源目录\\backup 下）"));
        return;
    }
    const QString root = QFileInfo(source).isFile() ? QFileInfo(source).absolutePath() : source;
    etxt::BackupTaskOptions options;
    options.source_root = root.toUtf8().toStdString();
    options.recursive = recursive_box_ == nullptr ? true : recursive_box_->isChecked();
    const QStringList exts = backup_extensions();
    for (const QString& ext : exts) options.extensions.push_back(ext.toStdString());

    set_busy(true);
    const bool started = task_->run(
        xrkit::shell::tr_zh("清空备份"),
        [this, options](const ProgressSink& progress, const MessageSink& message) {
            progress(0);
            etxt::BatchHooks hooks;
            hooks.should_stop = [this]() { return task_ != nullptr && task_->cancel_requested(); };
            hooks.gate = [this]() { return wait_if_paused(true); };
            hooks.message = [&message](const std::string& text) { message(text); };
            hooks.progress = [&progress](int done, int total) {
                progress(total <= 0 ? 100 : done * 100 / total);
            };
            const etxt::BackupTaskResult result = etxt::clear_backups(options, hooks);
            if (result.dir_missing) {
                message("未找到 backup 目录，无备份可清空：" + options.source_root);
            } else if (result.total == 0) {
                message("未找到可清空的 .bak 备份文件（删了 0 个）");
            } else if (result.cancelled) {
                message(result.stop_reason);
            } else {
                message("清空结束：成功 " + std::to_string(result.ok) + " / 失败 " +
                        std::to_string(result.failed) + " / 候选 " +
                        std::to_string(result.total));
            }
            for (const std::string& e : result.errors) message("[清空] " + e);
            progress(100);
            QMetaObject::invokeMethod(
                this,
                [this, result] {
                    set_busy(false);
                    if (result.dir_missing) {
                        status_->setText(xrkit::shell::tr_zh("未找到 backup 目录，无备份可清空"));
                    } else if (result.failed > 0) {
                        status_->setText(xrkit::shell::tr_zh("清空完成，但有失败：删除 %1 / 失败 %2")
                                             .arg(result.ok)
                                             .arg(result.failed));
                    } else {
                        status_->setText(xrkit::shell::tr_zh("清空完成：删除 %1 个 .bak（候选 %2）")
                                             .arg(result.ok)
                                             .arg(result.total));
                    }
                },
                Qt::QueuedConnection);
        });
    if (!started) {
        set_busy(false);
        status_->setText(xrkit::shell::tr_zh("已有任务在跑，请等它结束或先取消"));
    }
}

void ConvertPage::open_output() {
    QString dir = output_edit_->text().trimmed();
    if (dir.isEmpty()) {
        const QString src = source_edit_->text().trimmed();
        if (src.isEmpty()) {
            status_->setText(xrkit::shell::tr_zh("请先选源路径或输出目录"));
            return;
        }
        dir = QFileInfo(src).isFile() ? QFileInfo(src).absolutePath() : src;
    }
    if (!QFileInfo(dir).isDir()) {
        status_->setText(xrkit::shell::tr_zh("目录不存在：%1").arg(QDir::toNativeSeparators(dir)));
        return;
    }
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(dir))) {
        status_->setText(xrkit::shell::tr_zh("打开失败：%1（可能缺少文件管理器关联或权限不足）")
                             .arg(QDir::toNativeSeparators(dir)));
        return;
    }
    status_->setText(QStringLiteral("已打开：%1").arg(QDir::toNativeSeparators(dir)));
}

bool ConvertPage::export_stats(const QString& path, QString* problem) {
    etxt::ConvertStats stats = stats_;
    if (!stats_ready_) {
        stats = etxt::ConvertStats{};
        const QString source = source_edit_->text().trimmed();
        stats.generated_at = QDateTime::currentDateTime()
                                 .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                                 .toStdString();
        stats.source = source.toStdString();
        stats.single_file = QFileInfo(source).isFile();
        stats.output_dir = output_edit_->text().trimmed().toStdString();
        stats.source_enc = current_source_encoding();
        stats.target_enc = current_target_encoding();
        stats.duration = etxt::format_duration(0.0);
    }
    std::string error;
    if (!etxt::write_stats_csv(path.toUtf8().toStdString(), stats, &error)) {
        if (problem != nullptr) *problem = xrkit::shell::tr_zh("导出失败：") + utf8(error);
        return false;
    }
    if (problem != nullptr) problem->clear();
    return true;
}

DialogStart ConvertPage::source_dialog_start() const {
    // 源路径是**第一输入**：没有对应的输入目录 ⇒ 走到"工具自身所在文件夹"
    return dialog_start_for(source_edit_->text(), QStringList(), false);
}

DialogStart ConvertPage::output_dialog_start() const {
    // 输出目录 ← 源路径（唯一才用；空/多元 ⇒ 工具目录）
    return dialog_start_for(output_edit_->text(), QStringList{source_edit_->text()}, false);
}

}  // namespace xrkit::shell
