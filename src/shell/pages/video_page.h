#pragma once
// 视频转换页：向 engine::video 请求探测和转码结论并显示出来。
// 构造期不探测 ffmpeg；首次需要时才检测。
// 源文件、参考 OGM 和输出都是单文件，输出默认名由页面推导。
// 取消转码会终止进程并删除半成品；失败、取消和降级都必须显示原因。

#include "page_base.h"

#include "../dialog_start.h"

#include "xrkit/engine/video/ffmpeg.h"
#include "xrkit/engine/video/transcode.h"

#include <QString>
#include <QStringList>

#include <vector>

class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QProcess;
class QWidget;

namespace xrkit::shell {

class VideoPage : public PageBase {
public:
    // 探测目标：源文件、参考 OGM 或转换产物。
    enum class ProbeTarget { Source, Reference, Result };

    explicit VideoPage(QWidget* parent = nullptr);
    // 析构时先断开异步回调再终止进程，避免回调访问已销毁控件。
    ~VideoPage() override;

    // 探测之前显示未检测，找不到时列出尝试过的路径。
    QString status_text() const;
    engine::video::ProbeState probe_state() const { return locator_.state(); }
    // 惰性探测 ffmpeg，返回是否找到。
    bool detect();
    // 手动指定 ffmpeg 和 ffprobe 路径，并写入 user.ltx。
    bool set_manual(const QString& ffmpeg, const QString& ffprobe, QString* error);
    // 显示非阻塞的 ffmpeg 设置对话框。
    QWidget* request_setup();
    int probe_count() const { return locator_.probe_count(); }
    QPushButton* detect_button() const { return detect_button_; }

    // 三个输入行的选择起点判据。
    DialogStart source_dialog_start() const;
    DialogStart reference_dialog_start() const;
    DialogStart output_dialog_start() const;

    // 三个输入行都是单文件，拖放区域为整行。
    QLineEdit* source_edit() const { return source_edit_; }
    QLineEdit* reference_edit() const { return reference_edit_; }
    QLineEdit* output_edit() const { return output_edit_; }
    QPushButton* convert_button() const { return convert_button_; }
    QPushButton* cancel_button() const { return cancel_button_; }
    QProgressBar* progress_bar() const { return progress_; }
    QLabel* progress_label() const { return progress_text_; }
    QPlainTextEdit* info_view() const { return info_; }
    QLabel* status_label() const { return status_; }

    // 源文件或参考文件落地，启动异步探测。
    void apply_file(const QString& path, bool is_reference);
    // 应用异步探测结果。
    void apply_probe_result(const QString& path, ProbeTarget target,
                            const engine::video::MediaInfo& info, const QString& error);
    bool source_ready() const { return source_probed_; }
    // 本次探测方式：空表示 ffprobe，非空表示降级说明。
    QString probe_source_note() const { return probe_note_; }
    bool reference_ready() const { return reference_probed_; }
    // 编码器扫描是否已有结论。
    bool encoders_scanned() const { return encoders_scanned_; }
    // 单独触发编码器扫描；正常界面只在源文件落地时调用一次。
    void start_encoder_scan();

    // 输出默认名推导；选择输出使用保存文件对话框。
    QString default_output_path() const;
    void auto_output();
    void browse_output();
    // 保存文件对话框的唯一调用点，便于自检覆盖。
    virtual QString ask_save_output(const QString& start_dir, const QString& initial_name);
    // 打开文件对话框的唯一调用点，源和参考两行共用。
    virtual QString ask_open_file(const QString& title, const QString& filter,
                                  const QString& start_path);

    // 输出已存在时的确认点，默认使用 QMessageBox::question。
    // 只有 OutputConflict::Exists 会走到这里；输出与输入相同时直接拒绝。
    virtual bool confirm_overwrite(const QString& reason);

    // 视频参数面板文本
    QString info_panel_text() const;

    // 转换
    // 源未就绪、参考未就绪或正在运行时返回 false。
    bool can_transcode() const;
    void request_transcode();                       // 转换为 OGM
    void handle_stderr_text(const QString& text);   // 处理 ffmpeg stderr 进度
    QString last_stderr_tail() const;

    // 转码（原有 API；argv 一律由 `plan_transcode` 算）
    bool start_transcode(const engine::video::TranscodeRequest& request, QString* error);
    void cancel_transcode();
    bool transcode_running() const { return process_ != nullptr; }
    int progress_percent() const { return progress_percent_; }
    QString last_error() const { return last_error_; }
    QString last_cancel_message() const { return last_cancel_message_; }
    engine::video::CancelToken& cancel_token() { return cancel_token_; }

    // 跳过和降级原因记录。
    int skipped_count() const { return skip_reasons_.size(); }
    QStringList skip_reasons() const { return skip_reasons_; }
    void note_skip(const QString& reason);

protected:
    void refresh_theme_fonts() override;
    // ffmpeg 和 ffprobe 路径的唯一来源，默认使用 locator 的探测结果。
    // 这里只读取，不触发 ensure；需要探测时调用 ensure_ffmpeg。
    static QString video_filter();
    virtual engine::video::FfmpegPaths resolve_ffmpeg() const;
    engine::video::FfmpegPaths ensure_ffmpeg();
    // 找不到 ffmpeg 时列出尝试过的路径。
    virtual QString ffmpeg_search_summary() const;

private:
    void refresh_status();
    void refresh_display();
    void refresh_buttons();
    void set_running_ui(bool running);
    void start_probe(const QString& path, ProbeTarget target);
    void start_text_probe(const QString& path, ProbeTarget target, const QString& why);
    // 判断探测结果是否已过期。
    bool probe_result_is_stale(ProbeTarget target, const QString& path) const;
    void complete_encoder_scan(bool ok, const QString& reason);
    engine::video::TranscodeRequest build_request(const engine::video::FfmpegPaths& paths) const;
    QProcess* make_child_process();
    // 释放子进程对象的唯一实现：置空、断开连接并 deleteLater。
    void discard_process(QProcess*& slot);
    // 启动进程只等待短时间，随后通过 errorOccurred 处理失败，避免阻塞主线程。
    bool wait_for_start_probed(QProcess* process);

    engine::video::FfmpegLocator locator_;
    QLineEdit* source_edit_ = nullptr;
    QLineEdit* reference_edit_ = nullptr;
    QLineEdit* output_edit_ = nullptr;
    QLabel* status_ = nullptr;
    QPlainTextEdit* info_ = nullptr;
    QLabel* progress_text_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QPushButton* detect_button_ = nullptr;
    QPushButton* setup_button_ = nullptr;
    QPushButton* convert_button_ = nullptr;
    QPushButton* cancel_button_ = nullptr;
    QWidget* dialog_ = nullptr;

    // 源文件、参考和产物的探测结论，parsed 为真才算落地。
    engine::video::MediaInfo source_info_;
    engine::video::MediaInfo reference_info_;
    engine::video::MediaInfo result_info_;
    bool source_probed_ = false;
    bool reference_probed_ = false;
    QString source_probe_error_;
    QString reference_probe_error_;
    QString result_probe_error_;
    QString source_path_;
    QString reference_path_;
    QString result_path_;

    QProcess* probe_process_ = nullptr;   // 同一时刻只允许一次探测
    // ffprobe 不可用时的降级探针
    QProcess* text_probe_process_ = nullptr;
    QString text_probe_text_;
    QString probe_note_;   // 本次探测方式说明
    ProbeTarget probe_target_ = ProbeTarget::Source;
    QString probe_path_;
    QString last_source_request_;      // 同一份文本只落一次地（textChanged 一次改动可能来两趟）
    QString last_reference_request_;

    QProcess* encoder_process_ = nullptr;
    bool encoders_scanned_ = false;
    std::vector<std::string> available_encoders_;
    QString encoder_note_;                // 编码器扫描失败或降级原因

    bool pending_transcode_ = false;
    bool shutting_down_ = false;

    QProcess* process_ = nullptr;
    quint64 run_seq_ = 0;   // 每次启动转码自增，取消定时器只处理当前序号
    QString output_path_;                 // **真在写**的那个输出（取消时删的就是它）
    std::vector<char> stderr_tail_;       // ffmpeg stderr 的尾部（失败时原文带出来）
    engine::video::CancelToken cancel_token_;
    double duration_sec_ = 0.0;
    int progress_percent_ = 0;
    QString last_error_;
    QString last_cancel_message_;
    QStringList skip_reasons_;
};

}  // namespace xrkit::shell
