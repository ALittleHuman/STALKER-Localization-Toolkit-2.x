#pragma once
// 日志栏控件，自带滚动区域。
// 只读，每 80 ms 批量追加；超过 5000 行时整块删除到 3000 行；清空统一调用 clear_log。

#include <QPlainTextEdit>
#include <QString>

#include <functional>

class QTimerEvent;

namespace xrkit::shell {

class LogBox : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit LogBox(QWidget* parent = nullptr);

    // 攒批追加（累计到 80 ms 才动文档一次）
    void append_batched(const QString& line);
    // 立刻落盘（收尾/异常路径用）
    void flush();

    // 将日志镜像到文件；回调跟随批处理节奏执行，收到这一批的多行文本。
    void set_persist(std::function<void(const QString&)> fn);

    // 超上限截断：> 5000 行 ⇒ 删到 3000 行（**整块删**，不是逐行丢）
    void enforce_limit();

    // 4.4：清空必须走这里
    void clear_log();

    int flush_count() const { return flush_count_; }
    int trim_count() const { return trim_count_; }
    int pending() const { return pending_.size(); }
    int line_limit() const { return line_limit_; }
    int keep_lines() const { return keep_lines_; }
    int batch_ms() const { return batch_ms_; }

protected:
    void timerEvent(QTimerEvent* event) override;

private:
    QStringList pending_;
    int timer_id_ = 0;
    int flush_count_ = 0;
    std::function<void(const QString&)> persist_;   // C-13：落盘镜像回调（可空）
    int trim_count_ = 0;
    int batch_ms_ = 80;
    int line_limit_ = 5000;
    int keep_lines_ = 3000;
};

}  // namespace xrkit::shell
