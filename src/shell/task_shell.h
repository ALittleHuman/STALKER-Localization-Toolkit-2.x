#pragma once
// 任务壳：管理后台任务、进度、消息和取消。
// 运行标志在主线程同步置位，然后才启动工作线程。
// 工作线程不操作控件，进度和消息统一排队回主线程。
// 失败路径和收尾也在主线程执行，空闲状态有默认文案。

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
    // 工作线程完成通知钩子，不等待任务结束。
    static void set_worker_finished_hook(std::function<void()> hook);
    // 是否创建取消按钮：文件系统和汉化包页不创建，其余页面默认创建。
    // 不创建时 cancel_ 为空，相关分支自然不执行。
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

    // 主线程消息回调：report_message 会排队回主线程后调用。
    void set_message_handler(std::function<void(const QString&)> handler);

    // 主线程收尾回调：工作线程结果通过它应用到控件。
    // 回调与消息、进度使用同一队列，并在工作线程返回后执行。
    void set_finish_handler(std::function<void()> handler);

    // 重入闸门在主线程同步置位；重入时返回 false。
    bool run(const QString& title, const WorkerFn& worker);
    bool running() const { return running_; }
    int rejected_count() const { return rejected_; }
    // 当前线程槽位数量；每次 run 前回收已完成的线程。
    int worker_slots() const { return static_cast<int>(workers_.size()); }

    // 确定性收工：置取消位，等待所有工作线程结束并清空线程表。
    // 可重复调用，析构时也会执行。
    void stop_and_wait();

    // 进度值直接使用 0~100，不再做归一化。
    // 以下四个入口可从任意线程调用：主线程直接执行，其它线程排队到主线程。
    void report_progress(int percent_0_100);
    void report_message(const std::string& text);
    void report_error(const std::string& text);
    void finish(const QString& final_status = QString());

    // 取消：设置原子取消位，工作线程在循环边界轮询。
    // 取消请求会记录到事件流和状态栏，收尾时优先显示取消原因。
    void request_cancel(const QString& reason = QString());
    bool cancel_requested() const { return cancel_requested_.load(); }
    QString cancel_reason() const;
    int cancel_requests() const { return cancel_requests_.load(); }

    // 可选的取消确认钩子：返回 false 时不设置取消位，也不记录。
    void set_cancel_confirm(std::function<bool()> confirm) { cancel_confirm_ = std::move(confirm); }
    bool has_cancel_confirm() const { return cancel_confirm_ != nullptr; }

    int last_progress() const { return last_progress_; }
    // 事件序列：p 进度、m 消息、e 错误、c 取消、f 结束，并记录到达线程。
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
    // 回收已完成的工作线程，只在主线程调用。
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
    // 一个槽位包含工作线程及其完成标志。
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers_;
    std::function<void(const QString&)> message_handler_;
    std::function<void()> finish_handler_;   // 主线程收尾回调

    // 取消位由工作线程读取，因此使用原子变量；取消原因只在主线程读写。
    std::atomic<bool> cancel_requested_{false};
    std::atomic<int> cancel_requests_{0};
    QString cancel_reason_;
    std::function<bool()> cancel_confirm_;   // 可空：取消前确认（见 set_cancel_confirm）
};

}  // namespace xrkit::shell
