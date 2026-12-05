#include "video_page.h"
#include "../i18n.h"
#include "../page_ui_kit.h"

#include "xrkit/core/path.h"
#include "xrkit/core/theme.h"
#include "xrkit/engine/video/probe_text.h"
#include "xrkit/engine/video/capabilities.h"

#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <filesystem>
#include <functional>

#if defined(_WIN32)
#include <windows.h>  // CREATE_NO_WINDOW（子进程无控制台窗口）
#endif

namespace xrkit::shell {
namespace {

QString utf8(const std::string& text) { return QString::fromStdString(text); }

// 子进程一律走这里：**同一份**实现（`CREATE_NO_WINDOW` 缺了就会弹 cmd 窗口，
// 门禁 `tests/check_no_console.py` 按文件判它）。ffprobe / `ffmpeg -encoders` / 转码都用它。
QProcess* new_child_process(QObject* parent) {
    auto* process = new QProcess(parent);
#ifdef _WIN32
    process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#else
    (void)parent;
#endif
    return process;
}

QString native(const QString& path) { return QDir::toNativeSeparators(path); }

QStringList media_lines(const QString& path, const engine::video::MediaInfo& info) {
    QStringList lines;
    lines << xrkit::shell::tr_zh("  文件: %1").arg(QFileInfo(path).fileName());
    lines << xrkit::shell::tr_zh("  大小: %1 MB").arg(info.size_mb, 0, 'f', 1);
    if (info.duration > 0) {
        const int total = static_cast<int>(info.duration);
        lines << xrkit::shell::tr_zh("  时长: %1:%2")
                     .arg(total / 60)
                     .arg(total % 60, 2, 10, QLatin1Char('0'));
    }
    if (info.has_video) {
        QString line = xrkit::shell::tr_zh("  视频: %1  %2x%3  %4fps")
                           .arg(utf8(info.video.codec))
                           .arg(info.video.width)
                           .arg(info.video.height)
                           .arg(info.video.fps, 0, 'f', 2);
        if (info.video.bitrate > 0) {
            line += QStringLiteral("  %1kbps").arg(info.video.bitrate / 1000);
        }
        lines << line;
    }
    if (info.has_audio) {
        QString line = xrkit::shell::tr_zh("  音频: %1  %2ch  %3Hz")
                           .arg(utf8(info.audio.codec))
                           .arg(info.audio.channels)
                           .arg(info.audio.sample_rate);
        if (info.audio.bitrate > 0) {
            line += QStringLiteral("  %1kbps").arg(info.audio.bitrate / 1000);
        }
        lines << line;
    }
    return lines;
}

}  // namespace

// ═══════════════════════════════════════════════════════════════════════════
// 转码进程（引擎只算 argv；起进程 / 读 stderr / 取消都在这里）
// ═══════════════════════════════════════════════════════════════════════════


void VideoPage::discard_process(QProcess*& slot) {
    QProcess* process = slot;
    slot = nullptr;
    if (process == nullptr) return;
    process->disconnect();
    process->deleteLater();
}

VideoPage::~VideoPage() {
    shutting_down_ = true;
    const auto stop = [](QProcess* process) {
        if (process == nullptr) return;
        process->disconnect();  // 先断开：kill/wait 期间绝不把 finished 派回来
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(2000);
        }
    };
    stop(probe_process_);
    stop(text_probe_process_);   // P-798：降级探针同一套收尾
    discard_process(text_probe_process_);
    stop(encoder_process_);
    if (process_ != nullptr) {
        const bool running = process_->state() != QProcess::NotRunning;
        stop(process_);
        if (running) {
            // 与「取消」同口径：不留半成品（回调已断开，这里自己删）
            cancel_token_.cancel();
            if (!output_path_.isEmpty() && QFileInfo::exists(output_path_)) {
                QFile::remove(output_path_);
            }
        }
    }
    discard_process(probe_process_);
    discard_process(encoder_process_);
    discard_process(process_);
}

bool VideoPage::start_transcode(const engine::video::TranscodeRequest& request, QString* error) {
    if (process_ != nullptr) {
        if (error != nullptr) *error = xrkit::shell::tr_zh("已经在转码中");
        return false;
    }
    cancel_token_.reset();
    progress_percent_ = 0;
    last_error_.clear();
    last_cancel_message_.clear();
    stderr_tail_.clear();
    output_path_ = native(utf8(request.output));

    {
        const engine::video::FfmpegPaths paths_now = ensure_ffmpeg();
        if (engine::video::version_rejected(paths_now.version)) {
            const QString why = xrkit::shell::tr_zh("ffmpeg 版本不受支持（8.x 及以上）：") +
                                QString::fromStdString(paths_now.version).trimmed();
            if (error != nullptr) *error = why;
            last_error_ = why;
            return false;
        }
    }

    const engine::video::TranscodePlan plan = engine::video::plan_transcode(request);
    duration_sec_ = plan.duration;
    if (plan.argv.empty()) {
        const QString why = plan.error.empty()
                                ? xrkit::shell::tr_zh("空命令行")
                                : QString::fromStdString(plan.error);
        if (error != nullptr) *error = why;
        last_error_ = why;
        return false;
    }
    QStringList args;
    for (size_t i = 1; i < plan.argv.size(); ++i) {
        args << QString::fromStdString(plan.argv[i]);
    }
    process_ = new_child_process(this);
    ++run_seq_;
    process_->setProgram(QString::fromStdString(plan.argv.front()));
    process_->setArguments(args);
    connect(process_, &QProcess::readyReadStandardError, this, [this] {
        if (shutting_down_) return;
        handle_stderr_text(QString::fromUtf8(process_->readAllStandardError()));
    });
    connect(process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (shutting_down_) return;
        // 先把进程对象收干净（口径：跑完 / 取消 / 失败都不能留孤儿进程）
        discard_process(process_);
        if (cancel_token_.cancelled()) {
            QString detail;
            if (!output_path_.isEmpty() && QFileInfo::exists(output_path_)) {
                detail = QFile::remove(output_path_)
                             ? xrkit::shell::tr_zh("，已删除半成品文件 %1").arg(output_path_)
                             : xrkit::shell::tr_zh("，但半成品文件删不掉 %1（请手动删除）")
                                   .arg(output_path_);
            } else {
                detail = xrkit::shell::tr_zh("，没有半成品文件可删");
            }
            last_error_ = xrkit::shell::tr_zh("已取消") + detail;
            last_cancel_message_ = last_error_;
            progress_percent_ = 0;
            if (progress_ != nullptr) progress_->setValue(0);
            if (progress_text_ != nullptr) progress_text_->setText(last_cancel_message_);
            log_to_host(xrkit::shell::tr_zh("视频转换：") + last_cancel_message_);
        } else if (status != QProcess::NormalExit || code != 0) {
            const QString tail = last_stderr_tail();
            last_error_ = xrkit::shell::tr_zh("ffmpeg 退出码 %1（%2）")
                              .arg(code)
                              .arg(status == QProcess::NormalExit ? xrkit::shell::tr_zh("正常退出")
                                                                  : xrkit::shell::tr_zh("异常终止"));
            if (!tail.isEmpty()) {
                last_error_ += xrkit::shell::tr_zh("；stderr 末尾：\n") + tail;
            }
            progress_percent_ = 0;
            if (progress_ != nullptr) progress_->setValue(0);
            if (progress_text_ != nullptr) {
                // 界面上留下**第一手理由**（原文在面板与日志里；不静默）
                progress_text_->setText(xrkit::shell::tr_zh("失败：ffmpeg 退出码 %1").arg(code));
            }
            log_to_host(xrkit::shell::tr_zh("视频转换失败：") + last_error_);
        } else {
            progress_percent_ = 100;
            if (progress_ != nullptr) progress_->setValue(100);
            if (progress_text_ != nullptr) {
                progress_text_->setText(
                    xrkit::shell::tr_zh("完成: %1").arg(QFileInfo(output_path_).fileName()));
            }
            log_to_host(xrkit::shell::tr_zh("视频转换完成：") + output_path_);
            start_probe(output_path_, ProbeTarget::Result);
        }
        set_running_ui(false);
        refresh_display();  // 失败原文 / 产物那一屏都要在面板上可见（不静默）
    });
    process_->start();
    connect(process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (shutting_down_ || err != QProcess::FailedToStart) return;
        last_error_ = xrkit::shell::tr_zh("启动失败：%1（进程随后才报）")
                          .arg(process_ != nullptr ? process_->errorString() : QString());
        discard_process(process_);
        if (progress_text_ != nullptr) progress_text_->setText(xrkit::shell::tr_zh("失败：") + last_error_);
        log_to_host(xrkit::shell::tr_zh("视频转换启动失败：") + last_error_);
        set_running_ui(false);
        refresh_display();
    });
    if (!wait_for_start_probed(process_)) {
        last_error_ = xrkit::shell::tr_zh("启动失败：%1（程序 %2）")
                          .arg(process_->errorString())
                          .arg(QString::fromStdString(plan.argv.front()));
        discard_process(process_);
        if (error != nullptr) *error = last_error_;
        if (progress_text_ != nullptr) progress_text_->setText(xrkit::shell::tr_zh("失败：") + last_error_);
        log_to_host(xrkit::shell::tr_zh("视频转换启动失败：") + last_error_);
        return false;
    }
    set_running_ui(true);
    if (progress_ != nullptr) progress_->setValue(0);
    if (progress_text_ != nullptr) progress_text_->setText(xrkit::shell::tr_zh("转换中… 0%"));
    return true;
}

void VideoPage::cancel_transcode() {
    cancel_token_.cancel();
    if (process_ == nullptr) {
        // 没在跑也要说出来（"点了取消但什么都没发生"最容易被当成静默失败）
        last_cancel_message_ = xrkit::shell::tr_zh("已取消：当前没有在跑的转换");
        if (progress_text_ != nullptr) progress_text_->setText(last_cancel_message_);
        return;
    }
    log_to_host(xrkit::shell::tr_zh("视频转换：用户取消"));
    process_->kill();
    QProcess* const cancelled_process = process_;
    const QString cancelled_output = output_path_;
    const quint64 cancelled_seq = run_seq_;
    QTimer::singleShot(5000, this, [this, cancelled_process, cancelled_output, cancelled_seq] {
        if (run_seq_ != cancelled_seq || process_ == nullptr || process_ != cancelled_process) return;
        discard_process(process_);
        last_error_ = xrkit::shell::tr_zh("取消超时：ffmpeg 没在 5 秒内退出（进程已放弃等待）");
        if (!cancelled_output.isEmpty() && QFileInfo::exists(cancelled_output)) {
            last_error_ += QFile::remove(cancelled_output)
                               ? xrkit::shell::tr_zh("；已删除半成品文件 %1").arg(cancelled_output)
                               : xrkit::shell::tr_zh("；但半成品文件删不掉 %1（请手动删除）")
                                     .arg(cancelled_output);
        }
        if (progress_text_ != nullptr) progress_text_->setText(xrkit::shell::tr_zh("失败：") + last_error_);
        log_to_host(xrkit::shell::tr_zh("视频转换：") + last_error_);
        set_running_ui(false);
    });
}

bool VideoPage::wait_for_start_probed(QProcess* process) {
    static constexpr int kStartProbeMs = 500;
    if (process == nullptr) return false;
    if (process->waitForStarted(kStartProbeMs)) return true;
    return process->state() != QProcess::NotRunning;
}

void VideoPage::handle_stderr_text(const QString& text) {
    const std::string raw = text.toUtf8().toStdString();
    size_t start = 0;
    while (start <= raw.size()) {
        const size_t nl = raw.find('\n', start);
        const std::string line =
            raw.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) {
            stderr_tail_.insert(stderr_tail_.end(), line.begin(), line.end());
            stderr_tail_.push_back('\n');
            const size_t limit = 4096;
            if (stderr_tail_.size() > limit) {
                stderr_tail_.erase(stderr_tail_.begin(), stderr_tail_.begin() +
                                                              (stderr_tail_.size() - limit));
            }
        }
        const engine::video::ProgressSample sample =
            engine::video::progress_from_line(line, duration_sec_);
        if (sample.matched) {
            progress_percent_ = static_cast<int>(sample.percent);
            if (progress_ != nullptr) progress_->setValue(progress_percent_);
            if (progress_text_ != nullptr) {
                progress_text_->setText(
                    xrkit::shell::tr_zh("转换中… %1%").arg(progress_percent_));
            }
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// ffprobe / ffmpeg -encoders（异步；主线程只落地结论）
// ═══════════════════════════════════════════════════════════════════════════

engine::video::FfmpegPaths VideoPage::resolve_ffmpeg() const {
    return locator_.paths();   // 纯读：不触发探测（状态行/夹具都走这条）
}

engine::video::FfmpegPaths VideoPage::ensure_ffmpeg() {
    // 夹具已给定结论（paths.found）⇒ 不再碰真实 locator（否则 ⑥b 依赖本机有 ffmpeg）
    {
        const engine::video::FfmpegPaths injected = resolve_ffmpeg();
        if (injected.found) return injected;
    }
    locator_.ensure();
    return resolve_ffmpeg();   // 纯读；不要再 ensure（否则递归）
}

QString VideoPage::ffmpeg_search_summary() const {
    const std::string config = xrkit::core::load_user_value("ffmpeg", "path");
    const QString app_dir = utf8(xrkit::core::app_dir());
    const QString local = QDir(app_dir).filePath(QStringLiteral("ffmpeg.exe"));
    return QStringLiteral("试过两处：① user.ltx [ffmpeg] path = %1；② 程序目录 %2（%3）。"
                          "按口径**不搜 PATH**。")
        .arg(config.empty() ? xrkit::shell::tr_zh("（未设置）") : utf8(config))
        .arg(native(local))
        .arg(QFileInfo::exists(local) ? xrkit::shell::tr_zh("文件在，但探测没认它")
                                      : xrkit::shell::tr_zh("不存在"));
}

QProcess* VideoPage::make_child_process() { return new_child_process(this); }

QString VideoPage::last_stderr_tail() const {
    if (stderr_tail_.empty()) return QString();
    return QString::fromUtf8(stderr_tail_.data(), static_cast<int>(stderr_tail_.size())).trimmed();
}


bool VideoPage::probe_result_is_stale(ProbeTarget target, const QString& path) const {
    QString current;
    switch (target) {
        case ProbeTarget::Source: current = source_edit_ != nullptr ? source_edit_->text().trimmed() : QString(); break;
        case ProbeTarget::Reference: current = reference_edit_ != nullptr ? reference_edit_->text().trimmed() : QString(); break;
        case ProbeTarget::Result: current = output_edit_ != nullptr ? output_edit_->text().trimmed() : QString(); break;
    }
    if (current.isEmpty()) return false;
    // 比较用规范化绝对路径：输入框里可能是 /，而输出路径是 native() 的反斜杠形式
    const QString left = QFileInfo(current).absoluteFilePath();
    const QString right = QFileInfo(path).absoluteFilePath();
    return left != right;
}

void VideoPage::start_probe(const QString& path, ProbeTarget target) {
    if (path.isEmpty()) return;
    // 共享 busy：降级探针在跑也算忙（否则快速换文件会并发两条探针）
    if (probe_process_ != nullptr || text_probe_process_ != nullptr) {
        note_skip(xrkit::shell::tr_zh("换文件 ⇒ 取消上一份参数解析（%1）").arg(native(path)));
        if (probe_process_ != nullptr) {
            probe_process_->disconnect();
            if (probe_process_->state() != QProcess::NotRunning) probe_process_->kill();
            discard_process(probe_process_);
        }
        if (text_probe_process_ != nullptr) {
            text_probe_process_->disconnect();
            if (text_probe_process_->state() != QProcess::NotRunning) text_probe_process_->kill();
            discard_process(text_probe_process_);
        }
    }
    probe_note_.clear();   // 正常路径先清掉旧的降级说明
    const engine::video::FfmpegPaths paths = ensure_ffmpeg();
    if (paths.ffprobe.empty()) {
        if (paths.found) {
            start_text_probe(path, target, xrkit::shell::tr_zh("没找到 ffprobe"));
            return;
        }
        apply_probe_result(path, target, engine::video::MediaInfo(),
                           xrkit::shell::tr_zh("没找到 ffprobe（") + ffmpeg_search_summary() +
                               QStringLiteral("；ffprobe 与 ffmpeg 可以分开放，但都要在程序目录"
                                              "或 user.ltx 里）"));
        return;
    }
    probe_target_ = target;
    probe_path_ = path;
    probe_process_ = make_child_process();
    connect(probe_process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (shutting_down_) return;
        const QString out = QString::fromUtf8(probe_process_->readAllStandardOutput());
        const QString err = QString::fromUtf8(probe_process_->readAllStandardError());
        const QString path = probe_path_;
        const ProbeTarget target = probe_target_;
        discard_process(probe_process_);
        // Result 不做过期判定：产物路径由转码决定，与输入框文本不是一回事（HA 复核）
        if (probe_result_is_stale(target, path)) return;
        if (status != QProcess::NormalExit || code != 0) {
            const QString why = xrkit::shell::tr_zh("ffprobe 返回码 %1：%2")
                                    .arg(code).arg(err.trimmed().left(120));
            if (ensure_ffmpeg().found) {
                start_text_probe(path, target, why);
            } else {
                apply_probe_result(path, target, engine::video::MediaInfo(), why);
            }
            return;
        }
        const engine::video::MediaInfo info =
            engine::video::parse_ffprobe_json(out.toUtf8().toStdString());
        if (!info.parsed) {
            const QString why = xrkit::shell::tr_zh("ffprobe 的输出不是合法 JSON（%1 字节）")
                                    .arg(out.toUtf8().size());
            if (ensure_ffmpeg().found) {
                start_text_probe(path, target, why);
            } else {
                apply_probe_result(path, target, engine::video::MediaInfo(), why);
            }
            return;
        }
        apply_probe_result(path, target, info, QString());
    });
    probe_process_->start(
        QString::fromStdString(paths.ffprobe),
        QStringList{QStringLiteral("-v"), QStringLiteral("quiet"), QStringLiteral("-print_format"),
                    QStringLiteral("json"), QStringLiteral("-show_format"),
                    QStringLiteral("-show_streams"), native(path)});
    connect(probe_process_, &QProcess::errorOccurred, this,
            [this, path, target](QProcess::ProcessError err) {
                if (shutting_down_ || err != QProcess::FailedToStart) return;
                const QString reason =
                    xrkit::shell::tr_zh("起不了 ffprobe（随后才报）：%1")
                        .arg(probe_process_ != nullptr ? probe_process_->errorString() : QString());
                discard_process(probe_process_);
                if (ensure_ffmpeg().found) {
                    start_text_probe(path, target, reason);
                } else {
                    apply_probe_result(path, target, engine::video::MediaInfo(), reason);
                }
            });
    if (!wait_for_start_probed(probe_process_)) {
        const QString reason = xrkit::shell::tr_zh("起不了 ffprobe：%1").arg(probe_process_->errorString());
        discard_process(probe_process_);
        if (ensure_ffmpeg().found) {
            start_text_probe(path, target, reason);
        } else {
            apply_probe_result(path, target, engine::video::MediaInfo(), reason);
        }
    }
}

void VideoPage::start_text_probe(const QString& path, ProbeTarget target, const QString& why) {
    const engine::video::FfmpegPaths paths = ensure_ffmpeg();
    if (text_probe_process_ != nullptr) {
        note_skip(xrkit::shell::tr_zh("上一份文件的降级探测还在跑 ⇒ 暂不解析 %1").arg(native(path)));
        return;
    }
    probe_note_ = xrkit::shell::tr_zh("ffprobe 不可用（%1）⇒ 已用 ffmpeg -i 降级").arg(why);
    text_probe_text_.clear();
    text_probe_process_ = make_child_process();
    connect(text_probe_process_, &QProcess::readyReadStandardError, this, [this] {
        if (shutting_down_) return;
        text_probe_text_ += QString::fromUtf8(text_probe_process_->readAllStandardError());
    });
    connect(text_probe_process_, &QProcess::finished, this,
            [this, path, target](int code, QProcess::ExitStatus status) {
                if (shutting_down_) return;
                if (probe_result_is_stale(target, path)) {
                    discard_process(text_probe_process_);
                    return;
                }
                text_probe_text_ += QString::fromUtf8(text_probe_process_->readAllStandardError());
                discard_process(text_probe_process_);
                Q_UNUSED(status);
                Q_UNUSED(code);
                QFileInfo file_info(path);
                const engine::video::ProbeTextResult parsed =
                    engine::video::parse_ffmpeg_i_stderr(text_probe_text_.toStdString(),
                                                         file_info.size());
                if (parsed.info.parsed) {
                    apply_probe_result(path, target, parsed.info, QString());
                    refresh_status();
                } else {
                    probe_note_ = xrkit::shell::tr_zh("降级失败：%1")
                                      .arg(QString::fromStdString(parsed.error).left(80));
                    apply_probe_result(
                        path, target, engine::video::MediaInfo(),
                        xrkit::shell::tr_zh("ffprobe 与 ffmpeg -i 都拿不到参数（%1；%2）")
                            .arg(probe_note_,
                                 QString::fromStdString(parsed.error).left(120)));
                }
            });
    connect(text_probe_process_, &QProcess::errorOccurred, this,
            [this, path, target](QProcess::ProcessError err) {
                if (shutting_down_ || err != QProcess::FailedToStart) return;
                const QString reason = xrkit::shell::tr_zh("起不了 ffmpeg（降级探测）：%1")
                                           .arg(text_probe_process_ != nullptr
                                                    ? text_probe_process_->errorString()
                                                    : QString());
                discard_process(text_probe_process_);
                apply_probe_result(path, target, engine::video::MediaInfo(), reason);
            });
    text_probe_process_->start(QString::fromStdString(paths.ffmpeg),
                               QStringList{QStringLiteral("-hide_banner"), QStringLiteral("-nostdin"),
                                           QStringLiteral("-i"), native(path)});
}

void VideoPage::start_encoder_scan() {
    if (encoder_process_ != nullptr || encoders_scanned_) return;
    const engine::video::FfmpegPaths paths = ensure_ffmpeg();
    if (!paths.found) {
        // 找不到 ffmpeg ⇒ 编码器集合只能空着；**原因要可见**（用户红线）
        complete_encoder_scan(false, xrkit::shell::tr_zh("没找到 ffmpeg，编码器表没扫：") +
                                        ffmpeg_search_summary());
        return;
    }
    encoder_process_ = make_child_process();
    connect(encoder_process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (shutting_down_) return;
        const QString out = QString::fromUtf8(encoder_process_->readAllStandardOutput());
        const QString err = QString::fromUtf8(encoder_process_->readAllStandardError());
        discard_process(encoder_process_);
        if (status != QProcess::NormalExit || code != 0) {
            complete_encoder_scan(false, xrkit::shell::tr_zh("`ffmpeg -encoders` 返回码 %1：%2")
                                            .arg(code)
                                            .arg(err.trimmed().left(200)));
            return;
        }
        available_encoders_ =
            engine::video::parse_encoder_list(out.toUtf8().toStdString());
        if (available_encoders_.empty()) {
            complete_encoder_scan(false, QStringLiteral("`ffmpeg -encoders` 里一个编码器都没解析出来"
                                                        "（输出 %1 字节）")
                                            .arg(out.toUtf8().size()));
            return;
        }
        complete_encoder_scan(true, QString());
    });
    encoder_process_->start(QString::fromStdString(paths.ffmpeg),
                            QStringList{QStringLiteral("-encoders")});
    connect(encoder_process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (shutting_down_ || err != QProcess::FailedToStart) return;
        const QString reason = xrkit::shell::tr_zh("起不了 ffmpeg（随后才报）：%1")
                                   .arg(encoder_process_ != nullptr ? encoder_process_->errorString()
                                                                    : QString());
        discard_process(encoder_process_);
        complete_encoder_scan(false, reason);
    });
    if (!wait_for_start_probed(encoder_process_)) {
        const QString reason = xrkit::shell::tr_zh("起不了 ffmpeg：%1").arg(encoder_process_->errorString());
        discard_process(encoder_process_);
        complete_encoder_scan(false, reason);
    }
}

void VideoPage::complete_encoder_scan(bool ok, const QString& reason) {
    encoders_scanned_ = true;
    encoder_note_ = ok ? QString() : reason;
    if (!ok) log_to_host(xrkit::shell::tr_zh("视频转换：编码器表不可用 —— ") + reason);
    refresh_display();
    if (pending_transcode_) {
        pending_transcode_ = false;
        request_transcode();  // 扫描完成（或确定扫不到）之后再按引擎的结论开跑
    }
}

void VideoPage::apply_file(const QString& path, bool is_reference) {
    if (path.trimmed().isEmpty()) return;
    // 同一份文件**同一个目标**已经在解析 ⇒ 不重复起进程（`QLineEdit::textChanged` 一次改动
    // 可能来两趟；重复那趟不该被记成"跳过"，那是同一件事，不是被丢掉的信息）
    const ProbeTarget wanted = is_reference ? ProbeTarget::Reference : ProbeTarget::Source;
    if (probe_process_ != nullptr && probe_path_ == path.trimmed() && probe_target_ == wanted) {
        return;
    }
    if (is_reference) {
        reference_probed_ = false;
        reference_probe_error_.clear();
    } else {
        source_probed_ = false;
        source_probe_error_.clear();
        auto_output();
    }
    start_probe(path, is_reference ? ProbeTarget::Reference : ProbeTarget::Source);
    if (!encoders_scanned_ && encoder_process_ == nullptr) start_encoder_scan();
    refresh_display();
    refresh_buttons();
}

void VideoPage::apply_probe_result(const QString& path, ProbeTarget target,
                                   const engine::video::MediaInfo& info, const QString& error) {
    const bool bad = !error.isEmpty() || !info.parsed;
    switch (target) {
        case ProbeTarget::Source:
            source_probed_ = !bad;
            if (bad) {
                source_path_.clear();
                source_probe_error_ = error.isEmpty() ? xrkit::shell::tr_zh("输出不完整") : error;
            } else {
                source_info_ = info;
                source_path_ = path;
                source_probe_error_.clear();
            }
            break;
        case ProbeTarget::Reference:
            reference_probed_ = !bad;
            if (bad) {
                reference_path_.clear();
                reference_probe_error_ = error.isEmpty() ? xrkit::shell::tr_zh("输出不完整") : error;
            } else {
                reference_info_ = info;
                reference_path_ = path;
                reference_probe_error_.clear();
            }
            break;
        case ProbeTarget::Result:
            result_path_ = path;
            result_info_ = info;
            result_probe_error_ = bad ? (error.isEmpty() ? xrkit::shell::tr_zh("输出不完整") : error)
                                      : QString();
            if (bad) {
                log_to_host(xrkit::shell::tr_zh("视频转换：产物参数没解析出来 —— ") + result_probe_error_);
            }
            break;
    }
    if (bad && target != ProbeTarget::Result) {
        const QString what = target == ProbeTarget::Source ? xrkit::shell::tr_zh("源文件")
                                                           : xrkit::shell::tr_zh("参考 OGM");
        log_to_host(xrkit::shell::tr_zh("视频转换：%1 参数解析失败 —— %2").arg(what).arg(error));
    }
    refresh_display();
    refresh_buttons();
}


QString VideoPage::default_output_path() const {
    const QString source = source_edit_->text().trimmed();
    if (source.isEmpty()) return QString();
    const QFileInfo src(source);
    const QDir source_dir = src.absoluteDir();
    const QString stem = src.completeBaseName();
    QString out = source_dir.filePath(stem + QStringLiteral(".ogm"));
    const QString reference = reference_edit_->text().trimmed();
    if (!reference.isEmpty()) {
        out = QFileInfo(reference).absoluteDir().filePath(stem + QStringLiteral(".ogm"));
        if (QDir::cleanPath(out).compare(QDir::cleanPath(QFileInfo(reference).absoluteFilePath()),
                                         Qt::CaseInsensitive) == 0) {
            out = source_dir.filePath(stem + QStringLiteral(".new.ogm"));
        }
    }
    return native(QDir::cleanPath(out));
}

void VideoPage::auto_output() {
    if (source_edit_->text().trimmed().isEmpty()) return;
    const QString out = default_output_path();
    if (!out.isEmpty() && output_edit_->text() != out) output_edit_->setText(out);
}

void VideoPage::browse_output() {
    // ① 起点 = `resolve_dialog_start`（继承上次的选择 → 唯一源所在目录 → 工具目录）
    const QString start = resolve_dialog_start(output_dialog_start());
    const QString initial = QFileInfo(default_output_path()).fileName();
    const QString picked = ask_save_output(start, initial);
    if (!picked.isEmpty()) output_edit_->setText(native(picked));
}

QString VideoPage::ask_save_output(const QString& start_dir, const QString& initial_name) {
    QString initial = start_dir;
    if (!initial_name.isEmpty()) initial = QDir(start_dir).filePath(initial_name);
    return QFileDialog::getSaveFileName(this, xrkit::shell::tr_zh("保存为 OGM"), initial,
                                        xrkit::shell::tr_zh("OGM 视频 (*.ogm)"));
}

QString VideoPage::ask_open_file(const QString& title, const QString& filter,
                                 const QString& start_path) {
    return QFileDialog::getOpenFileName(this, title, start_path, filter);
}

bool VideoPage::confirm_overwrite(const QString& reason) {
    return QMessageBox::question(this, xrkit::shell::tr_zh("确认覆盖"),
                                 reason + xrkit::shell::tr_zh("\n\n要覆盖它吗？")) == QMessageBox::Yes;
}


QString VideoPage::info_panel_text() const {
    QStringList lines;
    const QString source_text = source_edit_->text().trimmed();
    const QString reference_text = reference_edit_->text().trimmed();

    const auto block = [&lines](const QString& title, const QString& path,
                                const engine::video::MediaInfo& info, const QString& error) {
        lines << QStringLiteral("══ %1 ══").arg(title);
        if (!error.isEmpty()) {
            if (!path.isEmpty()) {
                lines << QStringLiteral("  文件: %1").arg(QFileInfo(path).fileName());
            }
            lines << xrkit::shell::tr_zh("  ⚠ 参数未探测到：%1").arg(error);
        lines << xrkit::shell::tr_zh("  支持的容器：%1").arg(utf8(engine::video::containers_text()));
        lines << xrkit::shell::tr_zh("  视频编码：%1").arg(
            utf8(engine::video::join_dot(engine::video::supported_video_codecs())));
        lines << xrkit::shell::tr_zh("  音频编码：%1").arg(
            utf8(engine::video::join_dot(engine::video::supported_audio_codecs())));
        } else {
            lines << media_lines(path, info);  // 里面已经含"文件/大小/时长/视频/音频"那几行
        }
        lines << QString();
    };

    if (!reference_text.isEmpty()) {
        if (reference_probed_) {
            block(xrkit::shell::tr_zh("参考 OGM"), reference_path_, reference_info_, QString());
        } else {
            block(xrkit::shell::tr_zh("参考 OGM"), reference_text, engine::video::MediaInfo(),
                  reference_probe_error_.isEmpty() ? xrkit::shell::tr_zh("正在解析（还没出结论）")
                                                   : reference_probe_error_);
        }
    }
    if (!source_text.isEmpty()) {
        if (source_probed_) {
            block(xrkit::shell::tr_zh("源文件"), source_path_, source_info_, QString());
        } else {
            block(xrkit::shell::tr_zh("源文件"), source_text, engine::video::MediaInfo(),
                  source_probe_error_.isEmpty() ? xrkit::shell::tr_zh("正在解析（还没出结论）")
                                                : source_probe_error_);
        }
    }

    if (source_probed_ && reference_probed_) {
        // 转换参数：**全部读引擎的结论**（`plan_transcode`），页面不再判一遍阈值/默认值
        engine::video::TranscodeRequest request;
        request.has_reference = true;
        request.reference = reference_info_;
        request.source = source_info_;
        request.available_encoders = available_encoders_;
        const engine::video::TranscodePlan plan = engine::video::plan_transcode(request);
        const engine::video::VideoStream& sv = source_info_.video;
        const engine::video::VideoStream& rv = reference_info_.video;
        const engine::video::AudioStream& sa = source_info_.audio;
        const engine::video::AudioStream& ra = reference_info_.audio;

        lines << xrkit::shell::tr_zh("══ 转换参数（匹配参考 OGM） ══");
        if (source_info_.has_video && reference_info_.has_video) {
            lines << xrkit::shell::tr_zh("  视频编码: %1 -> %2")
                         .arg(utf8(rv.codec),
             plan.video_encoder.empty() ? xrkit::shell::tr_zh("（缺 libtheora，无法产出 OGM）")
                                        : QString::fromStdString(plan.video_encoder));
            lines << xrkit::shell::tr_zh("  分辨率:   %1x%2 -> %3x%4  [%5]")
                         .arg(sv.width)
                         .arg(sv.height)
                         .arg(rv.width)
                         .arg(rv.height)
                         .arg(plan.scale_applied ? xrkit::shell::tr_zh("将缩放") : QStringLiteral("OK"));
            lines << xrkit::shell::tr_zh("  帧率:     %1 -> %2  [%3]")
                         .arg(sv.fps, 0, 'f', 2)
                         .arg(rv.fps, 0, 'f', 2)
                         .arg(plan.fps_applied ? xrkit::shell::tr_zh("将调整") : QStringLiteral("OK"));
            if (rv.bitrate > 0) {
                lines << xrkit::shell::tr_zh("  视频码率: %1 kbps（匹配参考）").arg(rv.bitrate / 1000);
            }
        }
        if (source_info_.has_audio && reference_info_.has_audio) {
            // 显示**实际会传给 ffmpeg 的值**（引擎的结论；参考为 0 时它已经回退成 48000/2/160k）
            lines << xrkit::shell::tr_zh("  音频:     采样率 %1Hz  %2ch  %3kbps")
                         .arg(plan.audio_sample_rate)
                         .arg(plan.audio_channels)
                         .arg(plan.audio_bitrate / 1000);
            lines << xrkit::shell::tr_zh("            源 %1ch -> %2ch  [%3]")
                         .arg(sa.channels)
                         .arg(plan.audio_channels)
                         .arg(sa.channels == ra.channels ? QStringLiteral("OK")
                                                         : xrkit::shell::tr_zh("将调整"));
        }
        if (plan.encoder_warning) {
            lines << xrkit::shell::tr_zh("  ⚠ 没有可用编码器表 ⇒ 回退内置 mpeg4（输出编码可能与参考不一致）");
        }
        lines << QString();
    }

    if (result_probe_error_.isEmpty() && result_info_.parsed) {
        lines << xrkit::shell::tr_zh("══ 输出文件（本次转换结果） ══");
        lines << media_lines(result_path_, result_info_);
        lines << QString();
    } else if (!result_probe_error_.isEmpty()) {
        lines << xrkit::shell::tr_zh("══ 输出文件（本次转换结果） ══");
        lines << xrkit::shell::tr_zh("  ⚠ 产物参数未探测到：%1").arg(result_probe_error_);
        lines << QString();
    }

    if (!encoder_note_.isEmpty()) {
        lines << xrkit::shell::tr_zh("  ⚠ 编码器表：%1").arg(encoder_note_);
    }
    if (!skip_reasons_.isEmpty()) {
        lines << xrkit::shell::tr_zh("══ 跳过 %1 项（逐条原因） ══").arg(skip_reasons_.size());
        for (const QString& reason : skip_reasons_) {
            lines << QStringLiteral("  · %1").arg(reason);
        }
    }
    if (!last_error_.isEmpty()) {
        lines << xrkit::shell::tr_zh("══ 最近一次转换的错误原文 ══");
        lines << QStringLiteral("  %1").arg(QString(last_error_).replace(QLatin1Char('\n'),
                                                                        QStringLiteral("\n  ")));
    }

    while (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
    if (lines.isEmpty()) return xrkit::shell::tr_zh("拖入视频文件查看参数");
    return lines.join(QLatin1Char('\n'));
}

void VideoPage::note_skip(const QString& reason) {
    skip_reasons_ << reason;
    log_to_host(xrkit::shell::tr_zh("视频转换：跳过 —— ") + reason);
}

// ═══════════════════════════════════════════════════════════════════════════
// 转换入口（「转换为 OGM」主按钮）
// ═══════════════════════════════════════════════════════════════════════════

bool VideoPage::can_transcode() const {
    return source_probed_ && reference_probed_ && process_ == nullptr;
}

engine::video::TranscodeRequest VideoPage::build_request(
    const engine::video::FfmpegPaths& paths) const {
    engine::video::TranscodeRequest request;
    request.ffmpeg = paths.ffmpeg;
    request.input = source_path_.toUtf8().toStdString();
    request.output = output_edit_->text().trimmed().toUtf8().toStdString();
    request.has_reference = true;
    request.reference = reference_info_;
    request.source = source_info_;
    request.available_encoders = available_encoders_;
    return request;
}

void VideoPage::request_transcode() {
    if (process_ != nullptr) return;
    if (!source_probed_) {
        note_skip(xrkit::shell::tr_zh("没有可用的源文件（参数没落地）⇒ 不转换"));
        refresh_display();
        return;
    }
    if (!reference_probed_) {
        note_skip(xrkit::shell::tr_zh("参考 OGM 不存在 ⇒ 不转换"));
        refresh_display();
        return;
    }
    const engine::video::FfmpegPaths paths = ensure_ffmpeg();
    if (!paths.found) {
        // 用户红线：找不到 ffmpeg 要**明确报**（含试过的路径），不能只灰着
        last_error_ = xrkit::shell::tr_zh("找不到 ffmpeg，无法转换。") + ffmpeg_search_summary();
        if (progress_text_ != nullptr) progress_text_->setText(xrkit::shell::tr_zh("失败：") + last_error_);
        log_to_host(xrkit::shell::tr_zh("视频转换：") + last_error_);
        refresh_display();
        return;
    }
    if (!encoders_scanned_) {
        pending_transcode_ = true;
        start_encoder_scan();
        if (progress_text_ != nullptr) {
            progress_text_->setText(xrkit::shell::tr_zh("正在扫描可用编码器（ffmpeg -encoders）…"));
        }
        return;
    }
    QString out = output_edit_->text().trimmed();
    if (out.isEmpty()) {
        out = default_output_path();
        output_edit_->setText(out);
    }
    if (!out.toLower().endsWith(QStringLiteral(".ogm"))) {
        out += QStringLiteral(".ogm");
        output_edit_->setText(out);
    }
    engine::video::TranscodeRequest request = build_request(paths);
    request.reference_path = reference_path_.toUtf8().toStdString();
    const engine::video::OutputConflict conflict = engine::video::check_output_conflict(request);
    if (conflict != engine::video::OutputConflict::None) {
        const QString reason = utf8(engine::video::output_conflict_reason(conflict, request));
        if (conflict == engine::video::OutputConflict::Exists && confirm_overwrite(reason)) {
            log_to_host(xrkit::shell::tr_zh("视频转换：用户确认覆盖 ") + native(out));
        } else {
            last_error_ = (conflict == engine::video::OutputConflict::Exists)
                              ? xrkit::shell::tr_zh("已取消：不覆盖已存在的输出文件 ") + native(out)
                              : reason;
            if (progress_text_ != nullptr) {
                progress_text_->setText(xrkit::shell::tr_zh("失败：") + last_error_);
            }
            log_to_host(xrkit::shell::tr_zh("视频转换：") + last_error_);
            refresh_display();
            return;
        }
    }
    log_to_host(xrkit::shell::tr_zh("视频转换：开始 %1 -> %2").arg(native(source_path_), native(out)));
    QString error;
    if (!start_transcode(request, &error)) {
        last_error_ = error;
        refresh_display();
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// 界面
// ═══════════════════════════════════════════════════════════════════════════

VideoPage::VideoPage(QWidget* parent)
    : PageBase(QStringLiteral("video"), xrkit::shell::tr_zh("视频转换"), parent) {
    const auto make_edit = [this](const QString& name, const QString& placeholder) {
        auto* edit = new QLineEdit;
        edit->setObjectName(name);
        edit->setPlaceholderText(placeholder);
        return edit;
    };
    source_edit_ = make_edit(QStringLiteral("video_source"), xrkit::shell::tr_zh("源视频文件"));
    reference_edit_ = make_edit(QStringLiteral("video_reference"), xrkit::shell::tr_zh("参考 OGM 文件"));
    output_edit_ = make_edit(QStringLiteral("video_output"), xrkit::shell::tr_zh("输出 OGM 文件"));

    const auto row = [this](const QString& label, QLineEdit* edit, std::function<void()> on_browse) {
        auto* container = ui::make_transparent_row();
        auto* layout = new QHBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(new QLabel(label), 0);
        layout->addWidget(edit, 1);
        auto* browse = new QPushButton(xrkit::shell::tr_zh("选择…"));
        layout->addWidget(browse, 0);
        QObject::connect(browse, &QPushButton::clicked, this, std::move(on_browse));
        drop_zones_.attach_row(container, this);
        return container;
    };

    body_layout()->addWidget(row(xrkit::shell::tr_zh("源文件："), source_edit_, [this] {
        const QString picked = ask_open_file(
            xrkit::shell::tr_zh("选择源视频文件"),
            video_filter(),
            resolve_dialog_start(source_dialog_start()));
        if (!picked.isEmpty()) source_edit_->setText(native(picked));
    }));
    body_layout()->addWidget(row(xrkit::shell::tr_zh("参考 OGM："), reference_edit_, [this] {
        const QString picked = ask_open_file(xrkit::shell::tr_zh("选择参考 OGM"),
                                             xrkit::shell::tr_zh("OGM 视频 (*.ogm);;所有文件 (*.*)"),
                                             resolve_dialog_start(reference_dialog_start()));
        if (!picked.isEmpty()) reference_edit_->setText(native(picked));
    }));
    body_layout()->addWidget(row(xrkit::shell::tr_zh("输出 OGM："), output_edit_,
                                 [this] { browse_output(); }));

    QObject::connect(source_edit_, &QLineEdit::textChanged, this, [this](const QString& text) {
        const QString trimmed = text.trimmed();
        if (trimmed == last_source_request_) return;
        last_source_request_ = trimmed;
        const QFileInfo info(trimmed);
        if (info.exists() && info.isFile() && trimmed != source_path_) {
            apply_file(trimmed, false);
        }
    });
    QObject::connect(reference_edit_, &QLineEdit::textChanged, this, [this](const QString& text) {
        const QString trimmed = text.trimmed();
        if (trimmed == last_reference_request_) return;
        last_reference_request_ = trimmed;
        const QFileInfo info(trimmed);
        if (info.exists() && info.isFile() && trimmed != reference_path_) {
            apply_file(trimmed, true);
        }
    });

    info_ = new QPlainTextEdit;
    info_->setObjectName(QStringLiteral("video_info"));
    info_->setReadOnly(true);
    info_->setMinimumHeight(xrkit::core::px(200));
    info_->setLineWrapMode(QPlainTextEdit::NoWrap);
    // 等宽：**在主题给的字上要 style hint**，不去另找「系统等宽字体」那类字体——
    // 离屏自检机器上 `QFontDatabase::systemFont(FixedFont)` 很容易落到没有字形的字体上
    // （实测：面板整块空白方块，甚至 QTextDocument 布局里直接崩）。
    {
        QFont mono = info_->font();
        mono.setStyleHint(QFont::Monospace);
        info_->setFont(mono);
    }
    info_->setPlainText(info_panel_text());
    auto* info_pane = new ui::ResultPane;
    info_pane->setObjectName(QStringLiteral("video_info_pane"));
    info_pane->add_content(info_, 1);
    body_layout()->addWidget(info_pane, 1);

    progress_ = new QProgressBar;
    progress_->setObjectName(QStringLiteral("video_progress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    footer_layout()->addWidget(progress_, 0);
    progress_text_ = new QLabel(xrkit::shell::tr_zh("就绪"));
    progress_text_->setObjectName(QStringLiteral("video_progress_text"));
    progress_text_->setWordWrap(true);
    footer_layout()->addWidget(progress_text_, 0);

    // 8.5：三态状态栏。构造期**不探测**（8.2）⇒ 这里显示"未检测"，不是 ✗
    status_ = new QLabel;
    status_->setObjectName(QStringLiteral("video_status"));
    status_->setWordWrap(true);
    add_action_status(status_);

    detect_button_ = add_action(xrkit::shell::tr_zh("检测 ffmpeg"));
    detect_button_->setObjectName(QStringLiteral("video_detect"));
    QObject::connect(detect_button_, &QPushButton::clicked, this, [this] {
        if (detect()) return;
        request_setup();  // 8.3：读不到就弹三按钮小窗（非阻塞）
    });
    setup_button_ = add_action(xrkit::shell::tr_zh("设置 ffmpeg"));
    setup_button_->setObjectName(QStringLiteral("video_setup"));
    QObject::connect(setup_button_, &QPushButton::clicked, this, [this] { request_setup(); });

    cancel_button_ = add_action(xrkit::shell::tr_zh("取消"));
    cancel_button_->setObjectName(QStringLiteral("video_cancel"));
    cancel_button_->setVisible(false);
    QObject::connect(cancel_button_, &QPushButton::clicked, this, [this] { cancel_transcode(); });

    convert_button_ = add_action(xrkit::shell::tr_zh("转换为 OGM"));
    convert_button_->setObjectName(QStringLiteral("video_convert"));
    convert_button_->setEnabled(false);
    QObject::connect(convert_button_, &QPushButton::clicked, this, [this] { request_transcode(); });

    ensure_ffmpeg();
    refresh_status();
    refresh_buttons();
}

QString VideoPage::video_filter() {
    QStringList patterns;
    for (const std::string& ext : engine::video::supported_containers()) {
        patterns << QStringLiteral("*.") + utf8(ext);
    }
    return xrkit::shell::tr_zh("视频文件 (%1);;所有文件 (*.*)").arg(patterns.join(QLatin1Char(' ')));
}

QString VideoPage::status_text() const {
    // 先看结论（夹具可注入）；没找到才问 locator 是"没探过"还是"真没有"
    const engine::video::FfmpegPaths resolved = resolve_ffmpeg();
    if (resolved.found) {
        QString text = QStringLiteral("✓ ffmpeg: ") + utf8(resolved.ffmpeg);
        // 内置 ffmpeg 已经可用；ffprobe 只是可选的精确探测件，不再在状态行提示。
        if (resolved.ffmpeg_from_config) text += xrkit::shell::tr_zh("（user.ltx 手动指定）");
        const QString ref = reference_edit_ != nullptr ? reference_edit_->text().trimmed() : QString();
        if (!ref.isEmpty() && !ref.endsWith(QStringLiteral(".ogm"), Qt::CaseInsensitive)) {
            text += xrkit::shell::tr_zh("（参考不是 OGM：码率匹配可能退化，将走 -q:v 7）");
        }
        return text;
    }
    switch (locator_.state()) {
        case engine::video::ProbeState::NotProbed:
            return xrkit::shell::tr_zh("未检测 ffmpeg");
        case engine::video::ProbeState::Found: {
            const engine::video::FfmpegPaths paths = resolve_ffmpeg();
            QString text = QStringLiteral("✓ ffmpeg: ") + utf8(paths.ffmpeg);
            // 同上：ffprobe 可选，不在状态行显示降级说明。
            if (paths.ffmpeg_from_config) text += xrkit::shell::tr_zh("（user.ltx 手动指定）");

            return text;
        }
        case engine::video::ProbeState::Missing:
            return xrkit::shell::tr_zh("✗ 没找到 ffmpeg（只认 user.ltx 与程序目录）—— ") +
                   ffmpeg_search_summary();
    }
    return QString();
}

void VideoPage::refresh_status() {
    if (status_ != nullptr) status_->setText(status_text());
}

void VideoPage::refresh_display() {
    if (info_ != nullptr) info_->setPlainText(info_panel_text());
}

void VideoPage::refresh_buttons() {
    if (convert_button_ != nullptr) convert_button_->setEnabled(can_transcode());
    if (cancel_button_ != nullptr) cancel_button_->setVisible(process_ != nullptr);
}

void VideoPage::set_running_ui(bool running) {
    if (convert_button_ != nullptr) convert_button_->setEnabled(!running && can_transcode());
    if (cancel_button_ != nullptr) cancel_button_->setVisible(running);
    if (detect_button_ != nullptr) detect_button_->setEnabled(!running);
    if (setup_button_ != nullptr) setup_button_->setEnabled(!running);
    if (!running) refresh_buttons();
}

bool VideoPage::detect() {
    locator_.ensure();  // 惰性：探过一次（含"没找到"）就不再探
    refresh_status();
    return locator_.state() == engine::video::ProbeState::Found;
}

bool VideoPage::set_manual(const QString& ffmpeg, const QString& ffprobe, QString* error) {
    std::string reason;
    if (!locator_.set_manual(ffmpeg.toUtf8().toStdString(), ffprobe.toUtf8().toStdString(),
                             reason)) {
        if (error != nullptr) *error = utf8(reason);
        return false;
    }
    refresh_status();
    return true;
}

QWidget* VideoPage::request_setup() {
    if (dialog_ != nullptr) {
        dialog_->show();
        dialog_->raise();
        return dialog_;
    }
    auto* dialog = new QDialog(this);
    dialog->setObjectName(QStringLiteral("video_setup_dialog"));
    dialog->setWindowTitle(xrkit::shell::tr_zh("需要 ffmpeg"));
    dialog->setModal(false);  // 8.3：**非阻塞**（不 grab、不等窗口）
    auto* layout = new QVBoxLayout(dialog);
    layout->addWidget(new QLabel(
        QStringLiteral("没找到 ffmpeg。请把 ffmpeg.exe 放到程序目录，或用「手动选择」指定 "
                       "ffmpeg.exe / ffprobe.exe 的位置。")));
    auto* buttons = new QHBoxLayout;
    auto* choose = new QPushButton(xrkit::shell::tr_zh("手动选择"));
    auto* later = new QPushButton(xrkit::shell::tr_zh("稍后"));
    buttons->addWidget(choose);
    buttons->addWidget(later);
    buttons->addStretch(1);
    layout->addLayout(buttons);
    QObject::connect(later, &QPushButton::clicked, dialog, &QWidget::hide);
    // 8.4：自动安装**只能挂在按钮上**（绝不在构造期/后台偷偷装）；按钮要**真做事**
    //（随包自带 ⇒ 指到它并重新探测；只有脚本 ⇒ 真跑脚本；都没有 ⇒ 如实报不可用）
    QObject::connect(choose, &QPushButton::clicked, this, [this, dialog] {
        const QString picked = QFileDialog::getOpenFileName(
            this, xrkit::shell::tr_zh("选择 ffmpeg.exe"), QString(), QStringLiteral("ffmpeg (ffmpeg*.exe)"));
        if (picked.isEmpty()) return;
        const QDir dir = QFileInfo(picked).absoluteDir();
        QString probe = dir.filePath(QStringLiteral("ffprobe.exe"));
        if (!QFileInfo::exists(probe)) probe.clear();  // 8.4：缺 ffprobe 如实报，不假装有
        QString error;
        if (!set_manual(picked, probe, &error) && status_ != nullptr) status_->setText(error);
        dialog->hide();
    });
    dialog_ = dialog;
    dialog->show();  // show 而不是 exec ⇒ 不阻塞
    return dialog_;
}

DialogStart VideoPage::source_dialog_start() const {
    return dialog_start_for(source_edit_->text(), QStringList(), false);
}

DialogStart VideoPage::reference_dialog_start() const {
    return dialog_start_for(reference_edit_->text(), QStringList(), false);
}

DialogStart VideoPage::output_dialog_start() const {
    // 源是**文件** ⇒ 起点＝它所在目录（唯一才用）；输出框里已有值 ⇒ **继承优先**
    DialogStart spec = dialog_start_for(QString(), QStringList{source_edit_->text()}, true);
    const QString current = output_edit_->text().trimmed();
    if (!current.isEmpty()) spec.inherited = QFileInfo(current).absolutePath();
    return spec;
}

}  // namespace xrkit::shell
