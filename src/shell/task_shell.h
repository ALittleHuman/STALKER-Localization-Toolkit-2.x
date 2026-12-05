#pragma once

#include <QObject>
#include <QString>
#include <QVector>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class QLabel;
class QProgressBar;
class QPushButton;
class QWidget;

namespace xrkit::shell {

using ProgressSink = std::function<void(int)>;                  // 0~100，**原样**转发
using MessageSink = std::function<void(const std::string&)>;
using WorkerFn = std::function<void(const ProgressSink&, const MessageSink&)>;

class TaskShell : public QObject {
    Q_OBJECT

public:
    static void set_worker_finished_hook(std::function<void()> hook);
    enum class CancelButton { Yes, No };

    explicit TaskShell(QWidget* parent = nullptr, CancelButton cancel = CancelButton::Yes);
    ~TaskShell() override;

    QWidget* panel() const { return panel_; }
    QProgressBar* progress_bar() const { return bar_; }
    QLabel* status_label() const { return status_; }
    QPushButton* cancel_button() const { return cancel_; }

    void set_idle_status(const QString& text) { idle_status_ = text; }
    QString idle_status() const { return idle_status_; }
    QString status() const { return status_text_; }

    // 主线程上的消息回调（界面上"逐文件一行"的表就是靠它填的）。
    // 在工作线程里 `report_message` 之后，壳会排队回主线程再调它 —— 所以回调里
    // **可以直接碰控件**，而工作线程那边永远碰不到。
    void set_message_handler(std::function<void(const QString&)> handler);

    void set_finish_handler(std::function<void()> handler);

    // 13.1：重入闸门在**主线程同步置位**，然后才启动工作线程。重入返回 false（拒绝）。
    bool run(const QString& title, const WorkerFn& worker);
    bool running() const { return running_; }
    int rejected_count() const { return rejected_; }
    int worker_slots() const { return static_cast<int>(workers_.size()); }

    void stop_and_wait();

    void report_progress(int percent_0_100);
    void report_message(const std::string& text);
    void report_error(const std::string& text);
    void finish(const QString& final_status = QString());

    void request_cancel(const QString& reason = QString());
    bool cancel_requested() const { return cancel_requested_.load(); }
    QString cancel_reason() const;
    int cancel_requests() const { return cancel_requests_.load(); }

    void set_cancel_confirm(std::function<bool()> confirm) { cancel_confirm_ = std::move(confirm); }
    bool has_cancel_confirm() const { return cancel_confirm_ != nullptr; }

    int last_progress() const { return last_progress_; }
    // 事件序列（自检用）：p=进度 / m=消息 / e=错误 / c=取消请求 / f=结束；并记下**到达时的线程**
    struct Event {
        char kind;
        int value;
        bool on_main_thread;
    };
    QVector<Event> take_events();

private:
    void apply_progress(int percent);
    void apply_message(QString text);
    void apply_error(QString text);
    void apply_finish(QString final_status);
    void reap_finished_workers();


    QWidget* panel_ = nullptr;
    QProgressBar* bar_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* cancel_ = nullptr;

    bool running_ = false;
    int rejected_ = 0;
    int last_progress_ = 0;
    QString status_text_;
    QString prev_status_;
    QString idle_status_ = QStringLiteral("就绪");
    QString run_line_;
    QString error_text_;

    std::mutex mutex_;
    QVector<Event> events_;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers_;
    std::function<void(const QString&)> message_handler_;
    std::function<void()> finish_handler_;

    std::atomic<bool> cancel_requested_{false};
    std::atomic<int> cancel_requests_{0};
    QString cancel_reason_;
    std::function<bool()> cancel_confirm_;   // 可空：取消前确认（见 set_cancel_confirm）
};

}  // namespace xrkit::shell
