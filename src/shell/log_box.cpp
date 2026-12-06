#include "log_box.h"

#include <utility>

#include <QScrollBar>
#include <QStringList>
#include <QTextCursor>
#include <QTimerEvent>

namespace xrkit::shell {

LogBox::LogBox(QWidget* parent) : QPlainTextEdit(parent) {
    setObjectName(QStringLiteral("log_box"));
    setReadOnly(true);              // 程序可写，用户不可修改
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setMaximumBlockCount(0);        // 由 enforce_limit 整块截断
    setMinimumWidth(1);             // 宽度不参与布局撑开
    setMaximumWidth(QWIDGETSIZE_MAX);
}

void LogBox::append_batched(const QString& line) {
    pending_.append(line);
    if (timer_id_ == 0) timer_id_ = startTimer(batch_ms_);  // 每 80 ms 批量刷新
}

void LogBox::flush() {
    if (timer_id_ != 0) {
        killTimer(timer_id_);
        timer_id_ = 0;
    }
    if (pending_.isEmpty()) return;
    const QString text = pending_.join(QLatin1Char('\n'));
    pending_.clear();
    // 一次性插入整批文本。
    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::End);
    if (!document()->isEmpty()) cursor.insertText(QStringLiteral("\n"));
    cursor.insertText(text);
    // 先写入文档，再镜像到文件，保证界面内容与日志文件一致。
    if (persist_) persist_(text);
    // flush_count_ 在持久化之后递增，作为已落盘信号。
    ++flush_count_;
    enforce_limit();
}

void LogBox::set_persist(std::function<void(const QString&)> fn) { persist_ = std::move(fn); }

void LogBox::enforce_limit() {
    const int blocks = document()->blockCount();
    if (blocks <= line_limit_) return;
    // 4.4：超 5000 行**删到 3000 行**（整块删掉最前面的 2000 行）
    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::Start);
    for (int i = 0; i < blocks - keep_lines_; ++i) cursor.movePosition(QTextCursor::Down,
                                                                      QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    ++trim_count_;
}

void LogBox::clear_log() {
    pending_.clear();
    if (timer_id_ != 0) {
        killTimer(timer_id_);
        timer_id_ = 0;
    }
    clear();
}

void LogBox::timerEvent(QTimerEvent* event) {
    if (event->timerId() == timer_id_) {
        timer_id_ = 0;
        flush();
    }
    QPlainTextEdit::timerEvent(event);
}

}  // namespace xrkit::shell
