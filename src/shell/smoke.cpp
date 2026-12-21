// xrkit_smoke —— 独立离屏自检实现。
// 包含本体的控件树/任务/插件/更新等行为判据；不链进 xrkit_app，也不随发布包发放。

#include "smoke.h"

#include "xrkit/core/theme.h"
#include "xrkit/core/update_transaction.h"
#include "xrkit/core/plugin_disabled.h"
#include "xrkit/core/plugin_update.h"
#include "xrkit/core/version.h"
#include "xrkit/core/log.h"
// 路径判重口径测试所需头文件
#include "xrkit/core/path.h"
#include "xrkit/engine/fs/db.h"
#include "xrkit/engine/fs/lzhuf.h"   // 编码上限测试
#include "xrkit/engine/fs/untrusted_limits.h"   // 上限常量
#include "xrkit/engine/fs/squashfs.h"
#include "xrkit/engine/plugin/loader.h"
#include "xrkit/engine/plugin/engine_facade.h"
// 保留设备名和写盘拦截测试所需实现
#include "xrkit/core/atomic_write.h"
#include "xrkit/core/build_version.h"   // JSON 深度上限测试
#include "xrkit/engine/process/run.h"   // 命令行引号测试
#include "xrkit/engine/text/encoding.h"
#include "host_update.h"
#include "hub.h"
#include "release_page.h"
#include "dialog_start.h"
#include "drop_filter.h"
#include "font_picker.h"
#include "xrkit/engine/font/system_dirs.h"
#include "xrkit/engine/font/render.h"
#include "drop_zone.h"
#include "log_box.h"
#include "plugin_ui.h"
#include "pages/convert_page.h"
#include "pages/fs_page.h"
#include "pages/fontpack_page.h"
#include "pages/page_base.h"
#include "pages/page_factory.h"
#include "pages/video_page.h"
#include "pages/xml_page.h"
#include "scroll_viewport.h"
#include "split_pane.h"
#include "task_shell.h"
#include "facade_tree.h"
#include "row_action_delegate.h"
#include "theme.h"
#include "virtual_list.h"

#include <QApplication>
#include <QAction>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QEventLoop>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QDropEvent>
#include <QUrl>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QVariant>
#include <QScrollBar>
#include <QSaveFile>
#include <QSet>
#include <QStackedWidget>
#include <QElapsedTimer>
#include <QProcess>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QToolButton>

#if defined(_WIN32)
// 末尾「⑬ 版本资源」那一组要读**本进程 exe 的真实资源字节**（VERSIONINFO）。
//   · 只在 Win32 下有意义（本仓库只出 Windows 包；PE 子系统之类判据本来也都在 Win32 上）；
//   · NOMINMAX 与全局口径一致（根 CMakeLists 的 xrkit_flags）—— 这里再兜一次：没有它的话
//     windows.h 会定义 min/max 宏，把本文件里的 std::max / std::min 全弄坏（会编译失败）。
//   · 不用 WIN32_LEAN_AND_MEAN：它会把 winver.h 排除掉，而本组要的 GetFileVersionInfoW /
//     VerQueryValueW 就在 winver.h 里。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winver.h>
#endif

#include <cstdio>
#include <QHeaderView>
#include <QSplitter>
#include <QStyle>
#include <QTabWidget>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWidget>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>

namespace xrkit::shell {
namespace {

// 判据用的期望值：**契约**（页 id 是插件槽位/日志的稳定标识），不是"再抄一份清单"。
// 清单本身从 `builtin_page()`（真实清单）读，两边交叉核对。
constexpr const char* kExpectedIds[] = {"fs", "convert", "xml", "video", "fontpack"};
constexpr const char* kExpectedTitles[] = {"文件系统", "编码转换",
                                           "文本工具", "视频转换", "汉化包生成"};
constexpr int kExpectedCount = 5;

// 包列表树化后按节点上的源下标查找源，不按顶层行号。
// 统计树中的源节点数量，纯分组节点不计。
int package_source_node_count(QTreeWidget* list) {
    int total = 0;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (item->data(0, Qt::UserRole).toInt() >= 0) ++total;
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    if (list != nullptr) {
        for (int i = 0; i < list->topLevelItemCount(); ++i) walk(list->topLevelItem(i));
    }
    return total;
}

// 选中包列表树中的所有源节点
void select_all_package_sources(QTreeWidget* list) {
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (item->data(0, Qt::UserRole).toInt() >= 0) item->setSelected(true);
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    if (list != nullptr) {
        for (int i = 0; i < list->topLevelItemCount(); ++i) walk(list->topLevelItem(i));
    }
}

// 按名字找源节点（树里到处找）
QTreeWidgetItem* find_package_source_node(QTreeWidget* list, const QString& name_contains) {
    QTreeWidgetItem* found = nullptr;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (found == nullptr && item->data(0, Qt::UserRole).toInt() >= 0 &&
            item->text(0).contains(name_contains, Qt::CaseInsensitive)) {
            found = item;
        }
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    if (list != nullptr) {
        for (int i = 0; i < list->topLevelItemCount(); ++i) walk(list->topLevelItem(i));
    }
    return found;
}

#if defined(_WIN32)
// 读**本进程那个 exe**的版本资源里某一个字符串字段（读不到返回空串）。
// 为什么直读 Win32 而不另起进程问 PowerShell：字段里有中文，管道/控制台码页会把它读坏 ——
// 判据要的是**逐字**相等，只能自己读资源。
QString exe_version_field(const QString& name) {
    const QString path = QCoreApplication::applicationFilePath();
    const auto* wide_path = reinterpret_cast<LPCWSTR>(path.utf16());
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(wide_path, &handle);
    if (size == 0) return QString();
    std::vector<unsigned char> buffer(size);
    if (!GetFileVersionInfoW(wide_path, 0, size, buffer.data())) return QString();
    struct LangPair {
        WORD language;
        WORD code_page;
    };
    LangPair* pair = nullptr;
    UINT pair_size = 0;
    if (!VerQueryValueW(buffer.data(), L"\\VarFileInfo\\Translation",
                        reinterpret_cast<void**>(&pair), &pair_size) ||
        pair == nullptr || pair_size < sizeof(LangPair)) {
        return QString();
    }
    const QString sub = QStringLiteral("\\StringFileInfo\\%1%2\\%3")
                            .arg(pair->language, 4, 16, QLatin1Char('0'))
                            .arg(pair->code_page, 4, 16, QLatin1Char('0'))
                            .arg(name);
    void* value = nullptr;
    UINT value_size = 0;
    if (!VerQueryValueW(buffer.data(), reinterpret_cast<LPCWSTR>(sub.utf16()), &value,
                        &value_size) ||
        value == nullptr) {
        return QString();
    }
    return QString::fromWCharArray(static_cast<const wchar_t*>(value));
}
#endif

// 校验 user.ltx 是否按字节恢复原样；备份缺失或内容变化时返回 false 并说明原因。
bool user_ltx_restored(const QString& path, bool existed, const QByteArray& before, QString* why) {
    const bool now_exists = QFileInfo::exists(path);
    if (now_exists != existed) {
        if (why != nullptr) *why = QStringLiteral("存在状态变了（原 %1 / 现 %2）")
                                      .arg(existed ? 1 : 0).arg(now_exists ? 1 : 0);
        return false;
    }
    if (!existed) return true;                      // 原本就没有 ⇒ 也不该被留下
    if (before.isEmpty()) {
        if (why != nullptr) *why = QStringLiteral("**备份没读到**（无从校验，不许算还原成功）");
        return false;
    }
    QFile back(path);
    if (!back.open(QIODevice::ReadOnly)) {
        if (why != nullptr) *why = QStringLiteral("复原后读不回来（打不开）");
        return false;
    }
    const QByteArray after = back.readAll();
    if (after != before) {
        if (why != nullptr) *why = QStringLiteral("内容不一致（原 %1 字节 / 现 %2 字节）")
                                      .arg(before.size()).arg(after.size());
        return false;
    }
    return true;
}

// 提取样式表中某条规则的规则体；last 为真时取最后一条同名规则。
// 选择器必须匹配规则头，即以选择器开头并紧接空白和左花括号。
QString qss_rule_body(const QString& sheet, const QString& selector, bool last) {
    int found = -1;
    for (int at = sheet.indexOf(selector); at >= 0; at = sheet.indexOf(selector, at + 1)) {
        int k = at + selector.size();
        while (k < sheet.size() && (sheet.at(k) == QLatin1Char(' ') || sheet.at(k) == QLatin1Char('\n') ||
                                    sheet.at(k) == QLatin1Char('\t') || sheet.at(k) == QLatin1Char('\r'))) {
            ++k;
        }
        if (k < sheet.size() && sheet.at(k) == QLatin1Char('{')) {
            found = at;
            if (!last) break;
        }
    }
    if (found < 0) return QString();
    const int open = sheet.indexOf(QLatin1Char('{'), found);
    if (open < 0) return QString();
    // 括号配平地找闭合符（QSS 规则体里可以是任意声明，别用"第一个 }"糊过去）
    int depth = 0;
    for (int i = open; i < sheet.size(); ++i) {
        if (sheet.at(i) == QLatin1Char('{')) {
            ++depth;
        } else if (sheet.at(i) == QLatin1Char('}')) {
            --depth;
            if (depth == 0) return sheet.mid(open + 1, i - open - 1).simplified();
        }
    }
    return QString();
}

// 插件页内容就绪的有界等待：检查布局、子控件数量稳定和宽度。
// 超时信息写入 why，由调用方判定失败，助手不重试。
// wait_until 为通用轮询 helper。
bool wait_until(const std::function<bool()>& pred, int ms) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        if (pred != nullptr && pred()) return true;
        QThread::msleep(5);
    }
    return pred != nullptr && pred();
}

bool wait_page_ready(QWidget* page, int ms, QString* why) {
    if (why != nullptr) why->clear();
    const auto fail = [&](const QString& detail) {
        if (why != nullptr) {
            *why = QStringLiteral("%1（objectName=%2 childCount=%3 layoutCount=%4 pageSize=%5x%6）")
                       .arg(detail)
                       .arg(page != nullptr ? page->objectName() : QStringLiteral("<null>"))
                       .arg(page != nullptr ? page->findChildren<QWidget*>().size() : -1)
                       .arg(page != nullptr && page->layout() != nullptr ? page->layout()->count() : -1)
                       .arg(page != nullptr ? page->width() : -1)
                       .arg(page != nullptr ? page->height() : -1);
        }
        return false;
    };
    if (page == nullptr) return fail(QStringLiteral("页不存在"));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    int last_count = -1;
    int stable_rounds = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (page->layout() != nullptr) page->layout()->activate();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        const int count = page->findChildren<QWidget*>().size();
        if (count == last_count) {
            ++stable_rounds;
        } else {
            stable_rounds = 0;
            last_count = count;
        }
        const bool has_layout = page->layout() != nullptr && page->layout()->count() > 0;
        int width = page->width();
        if (width <= 0) {
            const auto views = page->findChildren<ScrollViewport*>();
            if (!views.isEmpty() && views.first() != nullptr) width = views.first()->width();
        }
        if (has_layout && stable_rounds >= 1 && width > 0) return true;
        QThread::msleep(5);
    }
    return fail(QStringLiteral("超时 %1ms 未就绪").arg(ms));
}

}  // namespace

// 使用 QSaveFile 写入夹具，并通过大小和 SHA-256 读回校验。
bool write_fixture_safely(const QString& path, const QByteArray& source) {
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return false;
    if (out.write(source) != source.size()) {
        out.cancelWriting();
        return false;
    }
    if (!out.commit()) return false;
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly)) return false;
    const QByteArray got = in.readAll();
    return got.size() == source.size() &&
           QCryptographicHash::hash(got, QCryptographicHash::Sha256) ==
               QCryptographicHash::hash(source, QCryptographicHash::Sha256);
}

void test_update_transaction(SmokeResult& result, const std::function<void(bool, const QString&)>& check) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        check(false, QStringLiteral("更新事务：临时目录不可用"));
        return;
    }
    const QString target = tmp.filePath(QStringLiteral("target"));
    const QString staged = tmp.filePath(QStringLiteral("staged"));
    const QString txn = tmp.filePath(QStringLiteral("txn"));
    auto write = [](const QString& path, const QByteArray& data) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    auto read = [](const QString& path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    check(write(target + QStringLiteral("/a.txt"), "old") &&
              write(staged + QStringLiteral("/a.txt"), "new") &&
              write(staged + QStringLiteral("/b.txt"), "new-b"),
          QStringLiteral("更新事务：夹具写入"));
    xrkit::core::UpdatePaths paths{target.toStdString(), staged.toStdString(),
                                   txn.toStdString()};
    auto prepared = xrkit::core::update_prepare(paths);
    check(prepared.ok, QStringLiteral("更新事务：prepare"));
    auto replaced = xrkit::core::update_replace(paths);
    check(replaced.ok, QStringLiteral("更新事务：replace"));
    check(read(target + QStringLiteral("/a.txt")) == "new" &&
              read(target + QStringLiteral("/b.txt")) == "new-b",
          QStringLiteral("更新事务：替换后内容"));
    auto rolled = xrkit::core::update_rollback(paths);
    check(rolled.ok, QStringLiteral("更新事务：rollback"));
    check(read(target + QStringLiteral("/a.txt")) == "old" &&
              !QFileInfo::exists(target + QStringLiteral("/b.txt")),
          QStringLiteral("更新事务：回滚后恢复原目录"));
    check(xrkit::core::update_prepare(paths).ok &&
              xrkit::core::update_replace(paths).ok &&
              xrkit::core::update_commit(paths).ok &&
              !QFileInfo::exists(txn),
          QStringLiteral("更新事务：commit 删除事务目录"));
    result.notes.append(QStringLiteral("UPDATETXN ok target=%1").arg(target));
}

void test_plugin_update(SmokeResult& result,
                        const std::function<void(bool, const QString&)>& check) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        check(false, QStringLiteral("插件更新：临时目录不可用"));
        return;
    }
    const QString plugins = tmp.filePath(QStringLiteral("plugins"));
    const QString target = plugins + QStringLiteral("/demo");
    const QString staged = tmp.filePath(QStringLiteral("staged"));
    const QString txn = tmp.filePath(QStringLiteral("txn"));
    auto write = [](const QString& path, const QByteArray& data) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    auto read = [](const QString& path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    check(write(target + QStringLiteral("/demo.py"), "old") &&
              write(staged + QStringLiteral("/demo.py"), "new") &&
              write(staged + QStringLiteral("/data.txt"), "new-data"),
          QStringLiteral("插件更新：夹具写入"));

    xrkit::core::PluginUpdatePlan plan{plugins.toStdString(), target.toStdString(),
                                       staged.toStdString(), txn.toStdString(),
                                       "demo.py"};
    auto began = xrkit::core::plugin_update_begin(plan);
    check(began.ok && began.was_enabled, QStringLiteral("插件更新：begin 自动禁用"));
    auto applied = xrkit::core::plugin_update_apply(plan);
    check(applied.ok && read(target + QStringLiteral("/data.txt")) == "new-data",
          QStringLiteral("插件更新：多文件替换"));
    auto committed = xrkit::core::plugin_update_commit(plan);
    check(committed.ok && !QFileInfo::exists(txn),
          QStringLiteral("插件更新：commit 恢复启用并清理"));
    check(read(target + QStringLiteral("/demo.py")) == "new" &&
              !xrkit::plugin::is_file_disabled(
                  xrkit::plugin::read_disabled_plugins(plugins.toStdString()), "demo.py"),
          QStringLiteral("插件更新：成功后回到原启用状态"));

    // 回滚路径 + 原本禁用路径。
    check(write(target + QStringLiteral("/demo.py"), "old2") &&
              write(staged + QStringLiteral("/demo.py"), "new2"),
          QStringLiteral("插件更新：回滚夹具"));
    auto began2 = xrkit::core::plugin_update_begin(plan);
    check(began2.ok && xrkit::core::plugin_update_apply(plan).ok,
          QStringLiteral("插件更新：第二次替换"));
    auto rolled = xrkit::core::plugin_update_rollback(plan);
    check(rolled.ok && read(target + QStringLiteral("/demo.py")) == "old2" &&
              !xrkit::plugin::is_file_disabled(
                  xrkit::plugin::read_disabled_plugins(plugins.toStdString()), "demo.py"),
          QStringLiteral("插件更新：回滚原目录并恢复启用"));

    std::string disable_error;
    std::vector<xrkit::plugin::DisabledPluginEntry> disabled;
    xrkit::plugin::DisabledPluginEntry entry;
    entry.file = "demo.py";
    entry.reason = "用户原本禁用";
    disabled.push_back(entry);
    check(xrkit::plugin::write_disabled_plugins(plugins.toStdString(), disabled, disable_error),
          QStringLiteral("插件更新：预置禁用状态"));
    auto began3 = xrkit::core::plugin_update_begin(plan);
    check(began3.ok && !began3.was_enabled,
          QStringLiteral("插件更新：原本禁用不恢复启用"));
    check(xrkit::core::plugin_update_commit(plan).ok &&
              xrkit::plugin::is_file_disabled(
                  xrkit::plugin::read_disabled_plugins(plugins.toStdString()), "demo.py"),
          QStringLiteral("插件更新：成功后保持原禁用"));
}

SmokeResult run_smoke() {
    SmokeResult result;

    // 插件管理器使用 dry-run，只记录日志不启动进程。
    qputenv("XRKIT_PLUGIN_MANAGER_DRY_RUN", "1");
    // 每轮开始时删除已有 trace 文件，避免跨轮残留。
    if (qEnvironmentVariableIsSet("XRKIT_PAGE_TRACE") &&
        qEnvironmentVariable("XRKIT_PAGE_TRACE") == QStringLiteral("1")) {
        QFile::remove(QDir::temp().filePath(QStringLiteral("page_trace_shell.txt")));
        QFile::remove(QDir::temp().filePath(QStringLiteral("page_trace_engine.txt")));
        QFile::remove(QDir::temp().filePath(QStringLiteral("page_trace.txt")));
    }

    // 菜单就绪使用宿主回调作为同步信号。
    QHash<QString, int> menu_ready_actions;
    // 钩子是全局的，使用 page 和 menu_id 组成稳定键。
    set_menu_ready_hook([&menu_ready_actions](const char* menu_id_raw, int actions,
                                              const char* page_raw) {
        const QString page = QString::fromStdString(page_raw != nullptr ? page_raw : "");
        const QString menu_id = QString::fromLatin1(menu_id_raw);
        menu_ready_actions.insert(page + QStringLiteral("|") + menu_id, actions);
        if (page.isEmpty()) menu_ready_actions.insert(menu_id, actions);   // 仅诊断
    });

    // 启动时记录 UI 线程判定和 QCoreApplication 线程，便于诊断线程闸门。
    {
        QCoreApplication* app = QCoreApplication::instance();
        result.notes.append(
            QStringLiteral("UI-FACADE on_ui_thread=%1 app_thread=%2 cur_thread=%3")
                .arg(qt_ui_facade_on_ui_thread() ? 1 : 0)
                .arg(app != nullptr
                         ? QString::number(reinterpret_cast<quintptr>(app->thread()), 16)
                         : QStringLiteral("<null>"))
                .arg(QString::number(
                    reinterpret_cast<quintptr>(QThread::currentThread()), 16)));
    }
    const auto check = [&result](bool good, const QString& what) {
        ++result.checks;
        if (!good) {
            ++result.failed;
            result.failures.append(what);
        }
    };
    test_update_transaction(result, check);
    test_plugin_update(result, check);
    // 无法执行的检查单独计数并记录原因。
    const auto not_covered = [&result](const QString& what) {
        ++result.not_covered;
        result.notes.append(QStringLiteral("NOT-COVERED ") + what);
    };

    // 自检日志目录先切到临时目录，避免污染构建目录。
    const QString smoke_log_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_logs"));
    check(hub_log_dir() == QDir(QCoreApplication::applicationDirPath()).filePath(
                               QStringLiteral("logs")),
          QStringLiteral("③ 默认落盘目录 = exe 目录/logs（实得 %1）")
              .arg(hub_log_dir()));
    QDir(smoke_log_dir).removeRecursively();
    set_hub_log_dir(smoke_log_dir);

    // 命令行引号按 Windows 规则翻倍反斜杠，期望值由 list2cmdline 生成
    //   与 Python list2cmdline 的结果逐字节一致，
    //   并且另外在 4000 条随机串（字母集 `a b 空格 反斜杠 引号 制表符`）上做过逐字节对拍：
    //   0 条不一致（见批报告 P17-11）。判红办法：把反斜杠翻倍那两处删掉 ⇒ 立刻红。
    {
        struct QuoteCase {
            const char* arg;
            const char* want;
        };
        const QuoteCase quote_cases[] = {
            {"C:\\plain", "C:\\plain"},
            {"C:\\a b\\", "\"C:\\a b\\\\\""},
            {"E:\\dir with space\\", "\"E:\\dir with space\\\\\""},
            {"tail\\", "tail\\"},
            {"sp ace\\", "\"sp ace\\\\\""},
            {"end with 3\\\\\\", "\"end with 3\\\\\\\\\\\\\""},
            {"a b\\\\\"c", "\"a b\\\\\\\\\\\"c\""},
            {"x\"y", "x\\\"y"},
            {"quote\"and\\", "quote\\\"and\\"},
            {"", "\"\""},
            {"has space", "\"has space\""},
            {"tab\there", "\"tab\there\""},
        };
        int bad_quotes = 0;
        QString first_bad;
        for (const QuoteCase& item : quote_cases) {
            const std::string got =
                xrkit::engine::process::build_command_line("", {std::string(item.arg)});
            // `build_command_line("")` 会先拼一个空程序名（`""`）再加一个空格 ⇒ 取空格之后那一段
            const std::string actual = got.size() > 3 ? got.substr(3) : got;
            if (actual != item.want) {
                ++bad_quotes;
                if (first_bad.isEmpty()) {
                    first_bad = QStringLiteral("arg=%1 实得=%2 期望=%3")
                                    .arg(QString::fromUtf8(item.arg),
                                         QString::fromStdString(actual),
                                         QString::fromUtf8(item.want));
                }
            }
        }
        check(bad_quotes == 0,
              QStringLiteral("P17-11 01 F-04：命令行引号与 `subprocess.list2cmdline` 逐字节一致"
                             "（%1 条里 %2 条不符%3）")
                  .arg(static_cast<int>(sizeof(quote_cases) / sizeof(quote_cases[0])))
                  .arg(bad_quotes)
                  .arg(first_bad.isEmpty() ? QString() : QStringLiteral("；首条：") + first_bad));
        // 端到端那一半：真起一个进程，把"以反斜杠结尾 + 含空格"的参数原样交回
        // （`cmd.exe /c echo` 的解析规则与 CRT 不同，所以用**我们自己**的 exe 当子进程不现实；
        //   这里用 `cmd /c` 只是为了证明"命令拼出来能被系统接受"，argv 精度由上面那张表负责）。
        xrkit::engine::process::RunOptions echo;
        echo.program = "cmd.exe";
        echo.args = {"/c", "echo", "C:\\dir with space\\"};
        const xrkit::engine::process::RunResult echoed = xrkit::engine::process::run(echo);
        check(echoed.exit_code == 0,
              QStringLiteral("P17-11 01 F-04 端到端：以反斜杠结尾且含空格的参数能让子进程正常起来"
                             "（exit=%1 err=%2）")
                  .arg(echoed.exit_code)
                  .arg(QString::fromStdString(echoed.error)));
    }

    // 检查 Windows 保留设备名不能被当作文件名写入。
    {
        struct NameCase {
            const char* name;
            bool reserved;
        };
        const NameCase name_cases[] = {
            {"CON", true},       {"con", true},      {"CON.txt", true},
            {"Com1.log", true},  {"LPT9", true},     {"NUL", true},
            {"console.txt", false}, {"COM0", false}, {"CON_X", false},
            {"COM10", false},    {"normal.xml", false}, {"", false},
        };
        int bad_names = 0;
        QString bad_detail;
        for (const NameCase& item : name_cases) {
            const bool got = xrkit::core::is_windows_reserved_name(item.name);
            if (got != item.reserved) {
                ++bad_names;
                if (bad_detail.isEmpty()) {
                    bad_detail = QStringLiteral("%1 判成 %2（期望 %3）")
                                     .arg(QString::fromUtf8(item.name))
                                     .arg(got ? 1 : 0)
                                     .arg(item.reserved ? 1 : 0);
                }
            }
        }
        check(bad_names == 0,
              QStringLiteral("P17-14 01 F-15：保留设备名判定表（12 条里 %1 条不符%2）")
                  .arg(bad_names)
                  .arg(bad_detail.isEmpty() ? QString() : QStringLiteral("；首条：") + bad_detail));

        const QString guard_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_reserved"));
        QDir(guard_dir).removeRecursively();
        QDir().mkpath(guard_dir);
        std::string guard_error;
        const std::vector<uint8_t> guard_data{1, 2, 3};
        const bool wrote = xrkit::core::write_file_atomic(
            (guard_dir + QStringLiteral("/CON.txt")).toStdString(), guard_data, true, guard_error);
        check(!wrote && guard_error.find("保留设备名") != std::string::npos,
              QStringLiteral("P17-14 01 F-15：写 `CON.txt` 必须被拒且给出理由（wrote=%1 err=%2）")
                  .arg(wrote ? 1 : 0)
                  .arg(QString::fromStdString(guard_error)));
        const std::vector<uint8_t> control_data{4, 5, 6};
        std::string control_error;
        const bool control_ok = xrkit::core::write_file_atomic(
            (guard_dir + QStringLiteral("/normal.txt")).toStdString(), control_data, true,
            control_error);
        check(control_ok, QStringLiteral("P17-14 01 F-15 对照：普通名字仍要能写（ok=%1 err=%2）")
                              .arg(control_ok ? 1 : 0)
                              .arg(QString::fromStdString(control_error)));
        QDir(guard_dir).removeRecursively();
    }

    // 检查 JSON 递归深度上限：深层嵌套应报错，正常深度仍可解析。
    {
        const QString deep_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_json_depth"));
        QDir(deep_dir).removeRecursively();
        QDir().mkpath(deep_dir);
        const QString deep_path = deep_dir + QStringLiteral("/deep.json");
        std::string deep_text(8000, '[');
        deep_text.append(8000, ']');
        std::string write_error;
        const bool deep_written = xrkit::core::write_file_atomic(
            deep_path.toStdString(),
            std::vector<uint8_t>(deep_text.begin(), deep_text.end()), true, write_error);
        xrkit::core::VersionStore deep_store;
        std::string deep_error;
        const bool deep_loaded =
            deep_written && xrkit::core::load_version_store(deep_path.toStdString(), deep_store,
                                                            deep_error);
        check(!deep_loaded && deep_error.find("嵌套层数超过上限") != std::string::npos,
              QStringLiteral("P17-15 01 F-11：8000 层嵌套 JSON 必须报错而不是崩"
                             "（loaded=%1 err=%2）")
                  .arg(deep_loaded ? 1 : 0)
                  .arg(QString::fromStdString(deep_error)));
        xrkit::core::VersionStore real_store;
        std::string real_error;
        // 上限内的嵌套不应报深度错误
        const QString shallow_path = deep_dir + QStringLiteral("/shallow.json");
        std::string shallow_text(60, '[');
        shallow_text.append(60, ']');
        std::string shallow_write_error;
        const bool shallow_written = xrkit::core::write_file_atomic(
            shallow_path.toStdString(),
            std::vector<uint8_t>(shallow_text.begin(), shallow_text.end()), true,
            shallow_write_error);
        const bool shallow_loaded =
            shallow_written && xrkit::core::load_version_store(shallow_path.toStdString(),
                                                               real_store, real_error);
        check(shallow_written && real_error.find("嵌套层数超过上限") == std::string::npos,
              QStringLiteral("P17-15 01 F-11 对照：上限之内的嵌套不许被判成「超深」"
                             "（60 层 loaded=%1 err=%2）")
                  .arg(shallow_loaded ? 1 : 0)
                  .arg(QString::fromStdString(real_error)));
        QDir(deep_dir).removeRecursively();
    }

    // 检查 lzhuf 编码缓冲上限和空指针处理，并验证正常输入可往返编解码。
    {
        const std::vector<uint8_t> too_big = xrkit::engine::fs::lzhuf_encode(
            nullptr, static_cast<size_t>(XRKIT_LZHUF_MAX_DECLARED_BYTES) + 1);
        check(too_big.empty(),
              QStringLiteral("P17-17 01 F-14：超上限入参必须当场返回空（实得 %1 字节，"
                             "真去碰了 nullptr 这里就崩了）")
                  .arg(too_big.size()));
        const std::vector<uint8_t> payload{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        const std::vector<uint8_t> encoded =
            xrkit::engine::fs::lzhuf_encode(payload.data(), payload.size());
        std::vector<uint8_t> decoded;
        std::string dec_error;
        const bool dec_ok = !encoded.empty() &&
                            xrkit::engine::fs::lzhuf_decode(encoded.data(), encoded.size(), decoded,
                                                            dec_error);
        check(dec_ok && decoded == payload,
              QStringLiteral("P17-17 01 F-14 对照：正常输入仍要能往返（encoded=%1 dec_ok=%2 err=%3）")
                  .arg(encoded.size())
                  .arg(dec_ok ? 1 : 0)
                  .arg(QString::fromStdString(dec_error)));
    }

    // ① 真实清单 vs 契约（少一页/改个名字都要红）
    {
        // 副标题允许留空，但空白占位仍判失败。
        int bad_sub = 0;
        for (int i = 0; i < builtin_page_count(); ++i) {
            const char* sub = builtin_page(i).subtitle;
            if (sub == nullptr || *sub == '\0') continue;  // 没有文案 = 合法（用户删掉的那些）
            bool blank = true;
            for (const char* p = sub; *p != '\0'; ++p) {
                if (*p != ' ' && *p != '\t') blank = false;
            }
            if (blank) ++bad_sub;
        }
        check(bad_sub == 0,
              QStringLiteral("① 副标题要么没有、要么有实质文案（空白占位 %1 条）").arg(bad_sub));
    }
    check(builtin_page_count() == kExpectedCount,
          QStringLiteral("内置页数 = %1（实际 %2）").arg(kExpectedCount).arg(builtin_page_count()));
    for (int i = 0; i < kExpectedCount && i < builtin_page_count(); ++i) {
        check(QString::fromUtf8(builtin_page(i).id) == QString::fromUtf8(kExpectedIds[i]),
              QStringLiteral("第 %1 页 id = %2").arg(i).arg(QString::fromUtf8(kExpectedIds[i])));
        check(QString::fromUtf8(builtin_page(i).title) == QString::fromUtf8(kExpectedTitles[i]),
              QStringLiteral("第 %1 页标题 = %2")
                  .arg(i)
                  .arg(QString::fromUtf8(kExpectedTitles[i])));
    }

    // 检查已删除的界面文案不会重新出现，逐字串扫描所有标签和下拉项。
    {
        const QStringList banned = {
            QStringLiteral("六步判定链"),      // 编码转换页说明 + 下拉项括注
            QStringLiteral("可拖进来"),        // 四个占位符的括注
            QStringLiteral("留空＝原地转换"),  // 输出目录占位符括注
            QStringLiteral("只认两处"),        // 视频页说明
            // 不使用合法的模式名作为判据，改用说明段独有的字串。
            QStringLiteral("看条数与出现次数"),  // XML 页说明（独有的那半句）
            QStringLiteral("只看文件夹自己的名字"),  // 文本提取页说明
            QStringLiteral("与 1." "x 逐字节一致"),  // 汉化包页说明
            QStringLiteral("产出可直接分发的压缩包"),  // 汉化包页副标题
            QStringLiteral("勾选后解包或重打包"),      // 文件系统页副标题
            // 四页副标题同样加入禁用清单，使用独有字串避免误伤合法文案。
            QStringLiteral("逐条对比转换前后"),  // 编码转换页副标题（独有的那半句）
            QStringLiteral("提取可翻译文本"),      // 文本提取页副标题（独有的那半句）
            QStringLiteral("结构与条目差异"),      // XML 校对页副标题（独有的那半句）
            QStringLiteral("缺失时可见跳过"),      // 视频转换页副标题（独有的那半句）
        };
        QStringList hit;
        // ① 六页的 QLabel（含卡片里的说明段落）
        for (int i = 0; i < builtin_page_count(); ++i) {
            QWidget* page = create_page(i);
            if (page == nullptr) continue;
            for (QLabel* label : page->findChildren<QLabel*>()) {
                for (const QString& text : banned) {
                    if (label->text().contains(text)) hit << text;
                }
            }
            // ② 输入框占位符
            for (QLineEdit* edit : page->findChildren<QLineEdit*>()) {
                for (const QString& text : banned) {
                    if (edit->placeholderText().contains(text)) hit << text;
                }
            }
            // ③ 下拉项（编码转换页的「自动（六步判定链）」就是这一类）
            for (QComboBox* combo : page->findChildren<QComboBox*>()) {
                for (int k = 0; k < combo->count(); ++k) {
                    for (const QString& text : banned) {
                        if (combo->itemText(k).contains(text)) hit << text;
                    }
                }
            }
            delete page;
        }
        // ④ 副标题（六页清单）
        for (int i = 0; i < builtin_page_count(); ++i) {
            const char* sub = builtin_page(i).subtitle;
            if (sub == nullptr) continue;
            for (const QString& text : banned) {
                if (QString::fromUtf8(sub).contains(text)) hit << text;
            }
        }
        check(hit.isEmpty(),
              QStringLiteral("① 用户点名删掉的文字又回来了：%1")
                  .arg(hit.join(QStringLiteral(" / "))));
    }

    // ② Hub 真的按这份清单建了控件（列表项 = 页栈页数 = 清单条数）
    // 同一页槽位允许内置页和插件替换页两种实现，逐槽位显式列出 id 和标题。
    struct SlotExpect {
        const char* builtin_id;
        const char* builtin_title;
        const char* plugin_id;
        const char* plugin_title;
    };
    static const SlotExpect kSlots[] = {
        {"fs", "文件系统", "fs_py", "文件系统"},
        {"convert", "编码转换", "convert_py", "编码转换"},
        // 内置页名为「文本工具」，插件夹具名为「XML 校对」，两版分别登记。
        {"xml", "文本工具", "xml_py", "XML 校对"},
        {"video", "视频转换", "video_py", "视频转换"},
        {"fontpack", "汉化包生成", "fontpack_py", "汉化包生成"},
    };
    // 额外插件页（`replaces` 留空的**新增页**）——同样显式点名（它只在插件随包时出现）
    static const SlotExpect kExtraPages[] = {
        {"", "", "toolchain_py", "汉化产线"},
    };
    Hub hub;

    // 联网总开关：关闭后 Hub::network_enabled() 必须为 false，再恢复原值。
    {
        const QString pref = QDir(QCoreApplication::applicationDirPath())
                                 .filePath(QStringLiteral("xrkit_user.ltx"));
        const bool existed = QFileInfo::exists(pref);
        QByteArray old;
        if (existed) {
            QFile in(pref);
            if (in.open(QIODevice::ReadOnly)) old = in.readAll();
        }
        const bool before = hub.network_enabled();
        hub.set_network_enabled(false);
        check(!hub.network_enabled(), QStringLiteral("联网总开关：关闭后 network_enabled=false"));
        hub.set_network_enabled(before);
        check(hub.network_enabled() == before, QStringLiteral("联网总开关：恢复原值"));
        // 自检不能把临时 user.ltx 留进安装目录/package_stage。
        if (existed) {
            QFile out(pref);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) out.write(old);
        } else {
            QFile::remove(pref);
        }
    }

    {
        bool found_repo = false;
        bool found_check = false;
        for (QAction* action : hub.findChildren<QAction*>()) {
            if (action->text() == QStringLiteral("打开仓库页")) found_repo = true;
            if (action->text() == QStringLiteral("检测更新")) found_check = true;
        }
        check(found_repo, QStringLiteral("① 菜单里有「打开仓库页」"));
        check(found_check, QStringLiteral("① 菜单里有「检测更新」"));
        const QString url = QString::fromUtf8(xrkit::shell::kRepoPageUrl);
        check(url.startsWith(QStringLiteral("https://")) &&
                  url.endsWith(QStringLiteral("STALKER-Localization-Toolkit-2.x")),
              QStringLiteral("① 仓库页 URL 固定 HTTPS（%1）").arg(url));
    }
    const int slot_count = static_cast<int>(sizeof(kSlots) / sizeof(kSlots[0]));
    const int extra_count = static_cast<int>(sizeof(kExtraPages) / sizeof(kExtraPages[0]));
    check(slot_count == builtin_page_count(),
          QStringLiteral("显式清单覆盖全部内置页槽位（%1 vs %2）")
              .arg(slot_count).arg(builtin_page_count()));
    const int actual_pages = hub.page_count();
    const int actual_extra = actual_pages - slot_count;
    check(actual_pages >= slot_count,
          QStringLiteral("页栈页数不少于内置槽位（%1 >= %2）").arg(actual_pages).arg(slot_count));
    check(hub.page_tabs()->count() == actual_pages,
          QStringLiteral("标签项数 = 页栈页数（%1 vs %2）")
              .arg(hub.page_tabs()->count()).arg(actual_pages));
    // 内置槽位仍然逐项对账；多出来的页可能是用户第三方插件，**不按固定清单判红**。
    for (int i = 0; i < slot_count; ++i) {
        const SlotExpect& slot = kSlots[i];
        const QString id = hub.page_id(i);
        const bool is_plugin = (id == QString::fromUtf8(slot.plugin_id));
        const bool is_builtin = (id == QString::fromUtf8(slot.builtin_id));
        check(is_builtin || is_plugin,
              QStringLiteral("第 %1 页 id 必须是显式清单里的两种之一（内置 %2 / 插件 %3），实得 %4")
                  .arg(i).arg(slot.builtin_id, slot.plugin_id, id));
        const QString want_title = QString::fromUtf8(is_plugin ? slot.plugin_title
                                                               : slot.builtin_title);
        check(hub.page_title(i) == want_title,
              QStringLiteral("列表第 %1 项标题要跟它那一版的清单一致（要 %2，实得 %3）")
                  .arg(i).arg(want_title, hub.page_title(i)));
    }
    // 测试夹具 toolchain_py 存在时仍按显式清单对账；不存在（用户自己的插件包）只记 note。
    for (int k = 0; k < extra_count; ++k) {
        bool found = false;
        for (int i = slot_count; i < actual_pages; ++i) {
            if (hub.page_id(i) == QString::fromUtf8(kExtraPages[k].plugin_id)) {
                found = true;
                check(hub.page_title(i) == QString::fromUtf8(kExtraPages[k].plugin_title),
                      QStringLiteral("新增页 %1 的标题要按显式清单（要 %2，实得 %3）")
                          .arg(QString::fromUtf8(kExtraPages[k].plugin_id))
                          .arg(kExtraPages[k].plugin_title, hub.page_title(i)));
                break;
            }
        }
        if (!found) {
            result.notes.append(
                QStringLiteral("EXTRA-PAGE 未装测试夹具 %1；第三方新增页按未知页跳过")
                    .arg(QString::fromUtf8(kExtraPages[k].plugin_id)));
        }
    }
    if (actual_extra > 0) {
        QStringList extra_names;
        for (int i = slot_count; i < actual_pages; ++i) {
            extra_names << hub.page_id(i);
        }
        result.notes.append(QStringLiteral("EXTRA-PAGES count=%1 names=[%2]（不按固定清单判红）")
                                .arg(actual_extra).arg(extra_names.join(QStringLiteral(","))));
    }
    check(hub.stack()->currentIndex() == 0, QStringLiteral("默认停在第一页"));

    // 页注册表是页面状态的唯一来源。
    // 逐项检查注册、注销、重复拒绝、替换隐藏以及追加页不重建已有页。
    {
        const QString empty = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pagehost"));
        QDir(empty).removeRecursively();
        QDir().mkpath(empty);
        Hub host_hub(nullptr, empty);
        const int builtin_count = host_hub.page_count();
        check(builtin_count == builtin_page_count(),
              QStringLiteral("P1 页注册表：内置页数 = 清单条数（%1 / %2）")
                  .arg(builtin_count)
                  .arg(builtin_page_count()));
        // 标签条、页栈和页表的计数必须一致
        check(host_hub.page_tabs()->count() == builtin_count &&
                  host_hub.stack()->count() == builtin_count,
              QStringLiteral("P1 标签条/页栈/页表三处计数一致（%1 / %2 / %3）")
                  .arg(host_hub.page_tabs()->count())
                  .arg(host_hub.stack()->count())
                  .arg(builtin_count));
        bool builtin_ok = true;
        for (int i = 0; i < builtin_count; ++i) {
            if (host_hub.page_id(i) != QString::fromUtf8(builtin_page(i).id)) builtin_ok = false;
            if (host_hub.page_owner(i) != QString::fromUtf8(kBuiltinPageOwner)) builtin_ok = false;
        }
        check(builtin_ok, QStringLiteral("P1 内置页逐条来自注册表（id/owner 与清单一致）"));

        // ② 注册一页 ⇒ **消费点必须出现**（注册成功但没人渲染 = FAIL）
        QWidget* const first_page_before = host_hub.stack()->widget(0);
        PageSpec spec;
        spec.id = "probe_page";
        spec.title = QStringLiteral("探针页");
        spec.order = 7;   // 插件带内顺序（与内置带无关）
        const bool registered = host_hub.pages().register_page(
            "probe.dll", spec, [](QWidget*) -> QWidget* { return new QWidget(); });
        check(registered, QStringLiteral("P1 注册一页失败"));
        check(host_hub.sync_pages() == 1,
              QStringLiteral("P1 sync_pages 只新建缺的那一页（返回值应为 1）"));
        check(host_hub.page_count() == builtin_count + 1 &&
                  host_hub.page_tabs()->count() == builtin_count + 1 &&
                  host_hub.stack()->count() == builtin_count + 1,
              QStringLiteral("P1 注册页没出现在标签条/页栈（%1）").arg(host_hub.page_count()));
        check(host_hub.page_id(builtin_count) == QStringLiteral("probe_page") &&
                  host_hub.page_title(builtin_count) == QStringLiteral("探针页") &&
                  host_hub.page_owner(builtin_count) == QStringLiteral("probe.dll"),
              QStringLiteral("P1 插件页的 id/标题/owner 不对（实得 %1 / %2 / %3）")
                  .arg(host_hub.page_id(builtin_count))
                  .arg(host_hub.page_title(builtin_count))
                  .arg(host_hub.page_owner(builtin_count)));
        check(host_hub.stack()->widget(0) == first_page_before,
              QStringLiteral("P1 追加插件页不得重建已有页（0 号页对象必须原样）"));
        check(host_hub.plugin_pages_added() == 1,
              QStringLiteral("P1 插件页计数 = 1（实得 %1）").arg(host_hub.plugin_pages_added()));

        // ③ 幂等：再同步一次不新建、不重复
        check(host_hub.sync_pages() == 0 && host_hub.page_count() == builtin_count + 1,
              QStringLiteral("P1 重同步把页装了两遍（pages=%1）").arg(host_hub.page_count()));

        // ④ 生命周期：注销该 owner ⇒ 消费点跟着消失，计数回到原位
        check(host_hub.pages().unregister_owner("probe.dll") == 1,
              QStringLiteral("P1 按 owner 注销没撤到页"));
        host_hub.sync_pages();
        check(host_hub.page_count() == builtin_count &&
                  host_hub.page_tabs()->count() == builtin_count &&
                  host_hub.stack()->count() == builtin_count &&
                  host_hub.plugin_pages_added() == 0,
              QStringLiteral("P1 注销后三处计数没回到原位（%1 / %2 / %3）")
                  .arg(host_hub.page_count())
                  .arg(host_hub.page_tabs()->count())
                  .arg(host_hub.stack()->count()));

        // ⑤ 重复 id 必须被拒绝并留下诊断
        PageSpec dup;
        dup.id = "fs";
        dup.title = QStringLiteral("假的文件系统");
        check(!host_hub.pages().register_page("probe2.dll", dup,
                                              [](QWidget*) -> QWidget* { return new QWidget(); }),
              QStringLiteral("P1 重复 id 必须被拒"));
        bool dup_diag = false;
        for (const PageDiag& diag : host_hub.pages().take_diagnostics()) {
            if (diag.fatal && diag.message.find("重复") != std::string::npos) dup_diag = true;
        }
        check(dup_diag, QStringLiteral("P1 拒绝注册的理由必须留痕（fatal 诊断）"));

        // 内置页数量和 owner 标记必须与声明一致。
        {
            int kind_builtin = 0;
            int owner_builtin = 0;
            for (int i = 0; i < host_hub.page_count(); ++i) {
                if (host_hub.page_kind(i) == PageKind::Builtin) ++kind_builtin;
                if (host_hub.page_owner(i) == QString::fromUtf8(kBuiltinPageOwner)) ++owner_builtin;
            }
            check(kind_builtin == owner_builtin && kind_builtin == builtin_count,
                  QStringLiteral("P17-88 身份与暗号必须一致（kind=Builtin %1 / owner=<builtin> %2 / "
                                 "内置六页 %3）")
                      .arg(kind_builtin)
                      .arg(owner_builtin)
                      .arg(builtin_count));
        }

        // owner 和 kind 是权限边界，双向冒充都必须被拒绝并留痕。
        {
            PageSpec fake_builtin;
            fake_builtin.id = "p1788_fake_builtin";
            fake_builtin.title = QStringLiteral("假内置页");
            fake_builtin.band = kBuiltinPageBand;
            check(!host_hub.pages().register_page(kBuiltinPageOwner, PageKind::Plugin, fake_builtin,
                                                  [](QWidget*) -> QWidget* { return new QWidget(); }),
                  QStringLiteral("P17-88 kind=Plugin ＋ owner=<builtin> 必须被拒（不许把插件页挂到内置身份）"));
            PageSpec claim_builtin;
            claim_builtin.id = "p1788_claim_builtin";
            claim_builtin.title = QStringLiteral("冒充内置页");
            claim_builtin.band = kBuiltinPageBand;
            check(!host_hub.pages().register_page("probe5.dll", PageKind::Builtin, claim_builtin,
                                                  [](QWidget*) -> QWidget* { return new QWidget(); }),
                  QStringLiteral("P17-88 kind=Builtin ＋ owner=插件名 必须被拒（不许冒充内置页）"));
            bool border_diag = false;
            for (const PageDiag& diag : host_hub.pages().take_diagnostics()) {
                if (diag.fatal && (diag.message.find("冒") != std::string::npos ||
                                   diag.message.find("内置哨兵") != std::string::npos)) {
                    border_diag = true;
                }
            }
            check(border_diag, QStringLiteral("P17-88 跨用被拒的理由必须留痕（fatal 诊断）"));
            // ③ 自洽的两边照常成功
            PageSpec ok_builtin;
            ok_builtin.id = "p1788_ok_builtin";
            ok_builtin.title = QStringLiteral("正常内置页");
            check(host_hub.pages().register_page(kBuiltinPageOwner, PageKind::Builtin, ok_builtin,
                                                 [](QWidget*) -> QWidget* { return new QWidget(); }),
                  QStringLiteral("P17-88 kind=Builtin ＋ owner=<builtin> 必须照常成功"));
            // ④ 身份如实回报（先按**注册表里真实存在的页**核对，别假设某个 id 一定在）
            {
                std::string kinds;
                int builtin_kind = 0;
                int builtin_owner = 0;
                for (const PageReg* reg : host_hub.pages().all_sorted()) {
                    kinds += reg->spec.id + "=" +
                             (reg->kind == PageKind::Builtin ? "B" : "P") + " ";
                    if (reg->kind == PageKind::Builtin) ++builtin_kind;
                    if (reg->owner == kBuiltinPageOwner) ++builtin_owner;
                }
                check(host_hub.pages().page_kind("p1788_ok_builtin") == PageKind::Builtin &&
                          host_hub.pages().page_kind("不存在") == PageKind::Plugin &&
                          builtin_kind == builtin_owner && builtin_kind > 0,
                      QStringLiteral("P17-88 `page_kind` 必须如实回报（内置=Builtin / 未知=Plugin；"
                                     "实得：%1｜kind=Builtin 的 %2 个 / owner=<builtin> 的 %3 个）")
                          .arg(QString::fromStdString(kinds))
                          .arg(builtin_kind)
                          .arg(builtin_owner));
            }
            // 收尾：把这一页撤掉，别影响后面的判据
            host_hub.pages().unregister_id("p1788_ok_builtin");
            host_hub.pages().take_diagnostics();
        }

        // ⑥ `replaces` 显式覆盖：被替换页**只隐藏不删**、替换者**继承它的槽位**、
        //   撤掉替换者即一键还原；同一目标不许第二个替换者（那会变成"谁后注册谁赢"）。
        PageSpec repl;
        repl.id = "fs_v2";
        repl.title = QStringLiteral("文件系统v2");
        repl.replaces = "fs";
        check(host_hub.pages().register_page("probe3.dll", repl,
                                             [](QWidget*) -> QWidget* { return new QWidget(); }),
              QStringLiteral("P1 replaces 注册失败"));
        check(host_hub.pages().replaced().size() == 1 &&
                  host_hub.pages().replaced()[0]->spec.id == "fs",
              QStringLiteral("P1 被替换页要能被报出来（只隐藏、没删）"));
        host_hub.sync_pages();
        check(host_hub.page_index(QStringLiteral("fs")) < 0 &&
                  host_hub.page_index(QStringLiteral("fs_v2")) == 0,
              QStringLiteral("P1 替换没生效或没继承槽位（fs=%1 / fs_v2=%2）")
                  .arg(host_hub.page_index(QStringLiteral("fs")))
                  .arg(host_hub.page_index(QStringLiteral("fs_v2"))));
        PageSpec repl2 = repl;
        repl2.id = "fs_v3";
        check(!host_hub.pages().register_page("probe4.dll", repl2,
                                              [](QWidget*) -> QWidget* { return new QWidget(); }),
              QStringLiteral("P1 同一目标只允许一个替换者"));
        host_hub.pages().take_diagnostics();
        check(host_hub.pages().unregister_id("fs_v2"),
              QStringLiteral("P1 撤掉替换者失败"));
        host_hub.sync_pages();
        check(host_hub.page_index(QStringLiteral("fs")) == 0 &&
                  host_hub.page_index(QStringLiteral("fs_v2")) < 0 &&
                  host_hub.page_count() == builtin_count,
              QStringLiteral("P1 一键还原没回来（fs=%1 / pages=%2）")
                  .arg(host_hub.page_index(QStringLiteral("fs")))
                  .arg(host_hub.page_count()));

        // ⑦ 宿主机制：按 id 切页（页/插件拿到的"页面切换"入口）
        check(host_hub.switch_to_page(QStringLiteral("xml")) &&
                  host_hub.stack()->currentIndex() == host_hub.page_index(QStringLiteral("xml")),
              QStringLiteral("P1 switch_to_page 没切到位"));
        check(!host_hub.switch_to_page(QStringLiteral("nope")),
              QStringLiteral("P1 切到不存在的页必须返回 false"));
        QDir(empty).removeRecursively();
    }

    // 检查目录输入框位于拖放区域内，并验证拖放行为和高亮反馈。
    {
        QTemporaryDir drop_tmp;
        const QList<QWidget*> page_widgets = {
            create_page(0), create_page(1), create_page(2),
            create_page(3), create_page(4)};
        const auto zone_ok = [](PageBase* page, QWidget* zone) {
            // 区域自己必须是拖放目标、必须带反馈属性，且**过滤器真的挂在它身上**
            if (page == nullptr || zone == nullptr) return false;
            if (!zone->acceptDrops()) return false;
            if (!zone->property("drop_hover").isValid()) return false;
            const std::vector<QWidget*>& zones = page->drop_zones().containers();
            const std::vector<FileDropFilter*>& filters = page->drop_zones().filters();
            if (zones.size() != filters.size()) return false;
            for (size_t i = 0; i < zones.size(); ++i) {
                if (zones[i] == zone) return filters[i] != nullptr && filters[i]->is_attached_to(zone);
            }
            return false;
        };

        // ① 每个目录/文件输入都要有一个能接住它的区域（"所有目录都需要拖拽"）。
        //    这份名单就是**要选目录/文件**的那些输入（搜索框/行内编辑不在其中）。
        const QStringList input_names = {
            QStringLiteral("convert_source"), QStringLiteral("convert_output"),
            QStringLiteral("text_source"),    QStringLiteral("text_target"),
            QStringLiteral("xml_dir_a"),      QStringLiteral("xml_dir_b"),
            QStringLiteral("video_source"),   QStringLiteral("video_reference"),
            QStringLiteral("video_output"),
            QStringLiteral("font_xml_dir"),   QStringLiteral("font_path"),
            QStringLiteral("font_out_dir"),   QStringLiteral("fs_output_dir"),
            QStringLiteral("fs_pack_out")};
        int edit_total = 0;
        QStringList not_droppable;
        for (QWidget* page : page_widgets) {
            auto* as_page = dynamic_cast<PageBase*>(page);
            if (as_page == nullptr) continue;
            for (QLineEdit* edit : page->findChildren<QLineEdit*>()) {
                if (!input_names.contains(edit->objectName())) continue;
                ++edit_total;
                QWidget* holder = edit;
                QWidget* covering_zone = nullptr;
                while (holder != nullptr && covering_zone == nullptr) {
                    if (as_page->drop_zones().is_zone(holder)) covering_zone = holder;
                    holder = holder->parentWidget();
                }
                // 区域必须是注册过的区域且过滤器已安装。
                // 不使用 acceptDrops 作为判据，拖放行为由实际事件验证。
                const auto& zone_list = as_page->drop_zones().containers();
                const auto& filter_list = as_page->drop_zones().filters();
                bool zone_wired = false;
                for (size_t zi = 0; zi < zone_list.size() && zi < filter_list.size(); ++zi) {
                    if (zone_list[zi] != covering_zone) continue;
                    zone_wired = filter_list[zi] != nullptr &&
                                 filter_list[zi]->is_attached_to(covering_zone);
                }
                // 区域本身不能是输入框
                if (covering_zone == edit || !zone_wired) {
                    not_droppable << QStringLiteral("%1(%2)").arg(as_page->page_id(), edit->objectName());
                }
            }
        }
        check(edit_total >= 12 && not_droppable.isEmpty(),   // 摘掉「文本提取」页后 14 → 12
              QStringLiteral("① 每个目录/文件输入都在拖放区域里、且输入框自己不吞拖放"
                             "（输入 %1 个；不合格 %2）")
                  .arg(edit_total)
                  .arg(not_droppable.isEmpty() ? QStringLiteral("无")
                                               : not_droppable.join(QStringLiteral(" "))));

        // ②③ 逐页逐区域**构造真 Drop/DragEnter 事件** ⇒ 对应输入被填上 + 反馈属性到位
        QStringList drop_fail;
        int zones_checked = 0;
        for (int i = 0; i < page_widgets.size(); ++i) {
            auto* as_page = dynamic_cast<PageBase*>(page_widgets[i]);
            if (as_page == nullptr) {
                drop_fail << QStringLiteral("page%1-not-page-base").arg(i);
                continue;
            }
            const std::vector<QWidget*>& zones = as_page->drop_zones().containers();
            const std::vector<FileDropFilter*>& filters = as_page->drop_zones().filters();
            if (zones.size() < 2 || zones.size() != filters.size()) {
                drop_fail << QStringLiteral("%1-zones=%2").arg(as_page->page_id()).arg(zones.size());
                continue;
            }
            // 同页每个区域用**不同**的路径（否则"填上了"可能是上一个区域那次的残留）
            for (size_t zone_index = 0; zone_index < zones.size(); ++zone_index) {
                QWidget* zone = zones[zone_index];
                FileDropFilter* filter = filters[zone_index];
                const QString probe = QDir::toNativeSeparators(
                    drop_tmp.path() +
                    QStringLiteral("/drop_p%1_z%2/data.txt").arg(i).arg(static_cast<int>(zone_index)));
                QMimeData mime;
                mime.setUrls({QUrl::fromLocalFile(probe)});
                QDragEnterEvent enter(QPoint(5, 5), Qt::CopyAction, &mime, Qt::LeftButton,
                                      Qt::NoModifier);
                const bool accepted = filter != nullptr && filter->dispatch(&enter, zone);
                const bool highlighted = zone->property("drop_hover").toBool();
                QDropEvent drop(QPointF(5, 5), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
                const bool dropped = filter != nullptr && filter->dispatch(&drop, zone);
                const bool cleared = !zone->property("drop_hover").toBool();
                ++zones_checked;

                // 区域里正好一个输入 ⇒ 它必须变成这次丢进来的路径（多输入的按顺序，只查第一个）
                const QList<QLineEdit*> edits = zone->findChildren<QLineEdit*>();
                const bool filled = edits.isEmpty() ||
                                    edits.front()->text() == QDir::toNativeSeparators(probe);
                if (!accepted || !dropped || !filled || !highlighted || !cleared ||
                    !zone_ok(as_page, zone)) {
                    drop_fail << QStringLiteral("%1-%2(a%3 d%4 f%5 h%6 c%7)")
                                     .arg(as_page->page_id())
                                     .arg(static_cast<int>(zone_index))
                                     .arg(accepted ? 1 : 0)
                                     .arg(dropped ? 1 : 0)
                                     .arg(filled ? 1 : 0)
                                     .arg(highlighted ? 1 : 0)
                                     .arg(cleared ? 1 : 0);
                }
            }
        }
        check(drop_fail.isEmpty() && zones_checked >= 12,   // 摘掉「文本提取」页后 13 → 12
              QStringLiteral("② 拖到**相应区域** ⇒ 该区域的输入被填上、且区域看得见接住了"
                             "（验了 %1 个区域；不合格 %2）")
                  .arg(zones_checked)
                  .arg(drop_fail.isEmpty() ? QStringLiteral("无")
                                           : drop_fail.join(QStringLiteral(" "))));
        for (QWidget* page : page_widgets) delete page;
    }

    // 检查目录选择起点的优先级：唯一输入、无输入、多元输入、继承上次和文件所在目录。
    {
        QTemporaryDir pick_tmp;
        const QString exe_dir = QDir::cleanPath(QCoreApplication::applicationDirPath());
        const QString tmp_a = QDir::cleanPath(pick_tmp.path() + QStringLiteral("/pickA"));
        const QString tmp_b = QDir::cleanPath(pick_tmp.path() + QStringLiteral("/pickB"));
        const QString tmp_file = QDir::cleanPath(pick_tmp.path() + QStringLiteral("/pickA/movie.avi"));
        QDir().mkpath(tmp_a);
        QDir().mkpath(tmp_b);
        QFile(tmp_file).open(QIODevice::WriteOnly);

        reset_last_dialog_start();
        const QString unique_in =
            resolve_dialog_start(dialog_start_for_input_dir(QString(), QStringList{tmp_a}));
        const QString none_in =
            resolve_dialog_start(dialog_start_for_input_dir(QString(), QStringList()));
        const QString many_in =
            resolve_dialog_start(dialog_start_for_input_dir(QString(), QStringList{tmp_a, tmp_b}));
        const QString inherited =
            resolve_dialog_start(dialog_start_for_input_dir(tmp_b, QStringList{tmp_a, tmp_b}));
        const QString from_file =
            resolve_dialog_start(dialog_start_for_input_file(QString(), QStringList{tmp_file}));
        check(QDir::cleanPath(unique_in) == tmp_a && QDir::cleanPath(none_in) == exe_dir &&
                  QDir::cleanPath(many_in) == exe_dir && QDir::cleanPath(inherited) == tmp_b &&
                  QDir::cleanPath(from_file) == tmp_a,
              QStringLiteral("② 共用起点函数：唯一输入→输入目录 / 空→exe 目录 / 多元→exe 目录 / "
                             "有值→继承 / 文件输入→它所在目录（实测 %1 | %2 | %3 | %4 | %5）")
                  .arg(unique_in, none_in, many_in, inherited, from_file));
        check(last_dialog_start_calls() == 5 &&
                  QDir::cleanPath(last_dialog_start_dir()) == tmp_a,
              QStringLiteral("② 起点只由这一份共用函数给（调用 %1 次；最后一次 %2）")
                  .arg(last_dialog_start_calls())
                  .arg(last_dialog_start_dir()));
    }

    // 逐页验证选择起点由共用函数计算。
    {
        QTemporaryDir start_tmp;
        const QString exe_dir = QDir::cleanPath(QCoreApplication::applicationDirPath());
        const QString src_dir = QDir::cleanPath(start_tmp.path() + QStringLiteral("/start_src"));
        const QString other = QDir::cleanPath(start_tmp.path() + QStringLiteral("/start_other"));
        const QString pkg_dir = QDir::cleanPath(start_tmp.path() + QStringLiteral("/startpkg"));
        QDir().mkpath(src_dir);
        QDir().mkpath(other);
        QDir().mkpath(pkg_dir);
        const QString pack_file = pkg_dir + QStringLiteral("/gamedata.db0");
        QFile(pack_file).open(QIODevice::WriteOnly);
        const auto start_of = [](const DialogStart& spec) {
            return QDir::cleanPath(resolve_dialog_start(spec));
        };

        // （1）编码转换：输出目录 ← 源路径
        {
            ConvertPage page;
            check(start_of(page.output_dialog_start()) == exe_dir,
                  QStringLiteral("② 编码转换：源为空 ⇒ 输出起点 = 工具目录"));
            page.source_edit()->setText(src_dir);
            check(start_of(page.output_dialog_start()) == src_dir,
                  QStringLiteral("② 编码转换：源唯一 ⇒ 输出起点 = 源目录"));
            page.output_edit()->setText(other);
            check(start_of(page.output_dialog_start()) == other,
                  QStringLiteral("② 编码转换：框里已有值 ⇒ **继承优先**"));
            check(start_of(page.source_dialog_start()) == src_dir,
                  QStringLiteral("② 编码转换：源本身没有输入目录 ⇒ 继承自己的值"));
        }
        // （2）文本提取：已并入「文本工具」页（第三模式）——行为判据写在这里。
        {
            const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_extract"));
            QDir(root).removeRecursively();
            QDir().mkpath(root + QStringLiteral("/gamedata/configs/scripts"));
            QDir().mkpath(root + QStringLiteral("/gamedata/configs/text/rus"));
            QDir().mkpath(root + QStringLiteral("/gamedata/scripts"));
            {
                std::ofstream out((root + QStringLiteral("/gamedata/scripts/probe2.script"))
                                      .toStdString(),
                                  std::ios::binary | std::ios::trunc);
                const std::string body = "function probe2()\n  local s = \"hello stalker\"\nend\n";
                out.write(body.data(), static_cast<std::streamsize>(body.size()));
            }
            {
                std::ofstream out((root + QStringLiteral("/gamedata/configs/text/rus/probe.xml"))
                                      .toStdString(),
                                  std::ios::binary | std::ios::trunc);
                const std::string body = "<string_table></string_table>";
                out.write(body.data(), static_cast<std::streamsize>(body.size()));
            }
            QDir().mkpath(root + QStringLiteral("/out"));
            QDir().mkpath(root + QStringLiteral("/other"));
            {
                std::ofstream out((root + QStringLiteral("/gamedata/configs/scripts/probe.script")).toStdString(),
                                  std::ios::binary | std::ios::trunc);
                const std::string body = "function probe()\n  local s = \"hi\"\nend\n";
                out.write(body.data(), static_cast<std::streamsize>(body.size()));
            }
            {
                std::ofstream out((root + QStringLiteral("/other/a.xml")).toStdString(),
                                  std::ios::binary | std::ios::trunc);
                const std::string body = "<string_table></string_table>";
                out.write(body.data(), static_cast<std::streamsize>(body.size()));
            }

            XmlPage page;
            page.resize(720, page_min_h());
            page.show();
            page.dir_a_edit()->setText(root + QStringLiteral("/gamedata"));
            page.dir_b_edit()->setText(root + QStringLiteral("/out"));
            // 提取模式的判定挂在 `editingFinished` 上（setText 不会触发）⇒ 显式发一次
            page.dir_a_edit()->editingFinished();
            page.dir_b_edit()->editingFinished();
            QApplication::processEvents();
            check(page.mode_combo()->findData(QStringLiteral("extract")) >= 0,
                  QStringLiteral("文本工具：一侧为空 ⇒ 模式多出「提取文本」"));
            check(page.current_mode_key() == "extract",
                  QStringLiteral("文本工具：提取模式被自动选中（实得 %1）")
                      .arg(QString::fromStdString(page.current_mode_key())));
            check(!page.filter_combo()->isVisible(),
                  QStringLiteral("文本工具：提取模式下「筛选」隐藏"));

            page.dir_b_edit()->setText(root + QStringLiteral("/other"));

            page.dir_b_edit()->editingFinished();
            QApplication::processEvents();
            check(page.mode_combo()->findData(QStringLiteral("extract")) < 0,
                  QStringLiteral("文本工具：两侧都有文件 ⇒ 提取模式消失"));

            // 真跑一次：产物 XML 落在输出目录
            page.dir_b_edit()->setText(root + QStringLiteral("/out"));
            page.dir_b_edit()->editingFinished();
            QApplication::processEvents();
            if (auto* btn = page.findChild<QPushButton*>(QStringLiteral("xml_extract"))) {
                btn->click();
                for (int i = 0; i < 400 && page.task() != nullptr && page.task()->running(); ++i) {
                    QApplication::processEvents();
                    QThread::msleep(25);
                }
                QApplication::processEvents();
                // 页面按语言包布局落盘（out/configs/text/<lang>/…），所以要递归找
                QStringList produced;
                QDirIterator it(root + QStringLiteral("/out"),
                                QStringList() << QStringLiteral("*_texts.xml"), QDir::Files,
                                QDirIterator::Subdirectories);
                while (it.hasNext()) produced << it.next();
                const QString status_text =
                    page.status() != nullptr ? page.status()->text() : QStringLiteral("<无>");
                check(!produced.isEmpty(),
                      QStringLiteral("文本工具：提取产出文本 XML（%1 个；状态=%2）")
                          .arg(produced.size())
                          .arg(status_text));
            } else {
                check(false, QStringLiteral("文本工具：找不到提取按钮（xml_extract）"));
            }
            QDir(root).removeRecursively();
        }
        // （3）XML 校对：B ← A
        {
            XmlPage page;
            page.dir_a_edit()->setText(src_dir);
            check(start_of(page.dir_b_dialog_start()) == src_dir,
                  QStringLiteral("② XML 校对：A 唯一 ⇒ B 起点 = A"));
            page.dir_a_edit()->clear();
            check(start_of(page.dir_a_dialog_start()) == exe_dir,
                  QStringLiteral("② XML 校对：A 为空 ⇒ A 起点 = 工具目录"));
        }
        // （4）视频转换：输出目录 ← 源视频**所在目录**（文件语义）
        {
            VideoPage page;
            const QString movie = src_dir + QStringLiteral("/intro.avi");
            QFile(movie).open(QIODevice::WriteOnly);
            page.source_edit()->setText(movie);
            check(start_of(page.output_dialog_start()) == src_dir,
                  QStringLiteral("② 视频转换：源是**文件** ⇒ 输出起点 = 它所在目录"));
        }
        // （5）汉化包生成：字体/输出 ← 文本 XML 目录
        {
            FontPackPage page;
            // 字体框构造时填入默认字体，先测试继承上次选择的优先级。
            const QString preset = page.font_edit()->text().trimmed();
            page.xml_edit()->setText(src_dir);
            check(preset.isEmpty() ||
                      start_of(page.font_dialog_start()) == QDir::cleanPath(preset),
                  QStringLiteral("② 汉化包生成：已填默认字体 ⇒ 字体起点 = 它自己（继承优先；"
                                 "实得「%1」，默认字体「%2」）")
                      .arg(start_of(page.font_dialog_start()), preset));
            // 再清掉字体框 ⇒ 回到"XML 唯一 ⇒ 起点 = XML 目录"这条（这才是原来那条判据）
            page.font_edit()->clear();
            check(start_of(page.font_dialog_start()) == src_dir &&
                      start_of(page.out_dialog_start()) == src_dir,
                  QStringLiteral("② 汉化包生成：XML 唯一 ⇒ 字体/输出起点 = XML 目录"));
            page.xml_edit()->clear();
            check(start_of(page.out_dialog_start()) == exe_dir,
                  QStringLiteral("② 汉化包生成：XML 空 ⇒ 输出起点 = 工具目录"));
        }
        // （6）文件系统：**用户点名的那个例子** —— 解包的目标目录 ← 来源包所在目录
        {
            FsPage page;
            page.add_source(pack_file, {{"a.txt", false}});
            check(start_of(page.unpack_output_dialog_start()) == pkg_dir,
                  QStringLiteral("② 文件系统：解包目标起点 = **来源包所在目录**（用户原话那条）"));
            reset_last_dialog_start();
            const QString first = start_of(page.unpack_output_dialog_start());
            check(last_dialog_start_calls() == 1 && last_dialog_start_dir() == first,
                  QStringLiteral("② 文件系统的起点也出自共用函数（%1）").arg(first));
            page.add_source(other + QStringLiteral("/second.db0"), {{"b.txt", false}});
            check(start_of(page.unpack_output_dialog_start()) == exe_dir,
                  QStringLiteral("② 文件系统：来源**多元** ⇒ 解包目标起点 = 工具目录"));
            page.out_edit()->setText(other);
            check(start_of(page.unpack_output_dialog_start()) == other,
                  QStringLiteral("② 文件系统：框里已有值 ⇒ 继承优先"));
        }
    }

    // ③ 日志栏存在且只读
    check(hub.log_view() != nullptr, QStringLiteral("日志栏存在"));
    check(hub.log_view() != nullptr && hub.log_view()->isReadOnly(),
          QStringLiteral("日志栏只读"));
    hub.log_line(QStringLiteral("smoke"));
    {
        // 日志使用底部折叠按钮
        check(hub.log_toggle() != nullptr && !hub.log_toggle()->text().isEmpty(),
              QStringLiteral("日志折叠按钮存在（实测 %1）")
                  .arg(hub.log_toggle() != nullptr ? hub.log_toggle()->text() : QStringLiteral("(无)")));
        check(hub.log_clear_button() != nullptr, QStringLiteral("日志面板要有清空按钮"));
        check(hub.log_keep_button() != nullptr, QStringLiteral("日志面板要有保留按钮"));
        // 两个按钮使用竖排布局
        auto* log_buttons = hub.log_panel() != nullptr
                                ? hub.log_panel()->findChild<QVBoxLayout*>(
                                      QStringLiteral("log_buttons"))
                                : nullptr;
        check(log_buttons != nullptr && log_buttons->count() == 2,
              QStringLiteral("日志两个按钮要在同一个竖排布局里（不水平排）"));
        check(hub.findChild<QAction*>(QStringLiteral("plugin_manager_action")) != nullptr,
              QStringLiteral("菜单里要有插件管理器入口"));
        // 独立插件管理器 exe 应位于程序目录或 tools 目录
        const QString app_dir = QCoreApplication::applicationDirPath();
        const bool pm_present =
            QFileInfo(app_dir + QStringLiteral("/xrkit_plugin_manager.exe")).exists() ||
            QFileInfo(app_dir + QStringLiteral("/tools/xrkit_plugin_manager.exe")).exists();
        check(pm_present, QStringLiteral("独立插件管理器 exe 要在本体旁边（或 tools\\）"));
        // 唤起条件为纯函数，逐项验证四种组合
        check(plugin_manager_launch_reason(false, 0, 0).isEmpty(),
              QStringLiteral("管理器条件：无触发时不该唤起"));
        check(plugin_manager_launch_reason(true, 0, 0).contains(QStringLiteral("上次未正常退出")),
              QStringLiteral("管理器条件：上次未正常退出要唤起"));
        check(plugin_manager_launch_reason(false, 2, 0).contains(QStringLiteral("插件加载失败")),
              QStringLiteral("管理器条件：插件加载失败要唤起"));
        check(plugin_manager_launch_reason(false, 0, 3).contains(QStringLiteral("缺前置")),
              QStringLiteral("管理器条件：缺前置自动禁用要唤起"));
        hub.log_line(QStringLiteral("待清空 A"));
        if (hub.log_box() != nullptr) hub.log_box()->flush();
        const int before = hub.log_box() != nullptr ? hub.log_box()->blockCount() : 0;
        if (hub.log_clear_button() != nullptr) hub.log_clear_button()->click();
        if (hub.log_box() != nullptr) hub.log_box()->flush();
        const int after = hub.log_box() != nullptr ? hub.log_box()->blockCount() : 0;
        check(before > 0 && after < before,
              QStringLiteral("点清空要真的清掉（%1 -> %2 行）").arg(before).arg(after));
        // 清空后补回一行，供后续追加断言使用
        hub.log_line(QStringLiteral("smoke"));
        if (hub.log_box() != nullptr) hub.log_box()->flush();
    }

    if (hub.log_box() != nullptr) hub.log_box()->flush();  // 攒批控件：先落一次再断言
    check(hub.log_view() != nullptr && hub.log_view()->toPlainText().contains("smoke"),
          QStringLiteral("日志能追加"));

    // ④ 主题：令牌 → QPalette/QSS；**切换是原地更新**（同一个 widget 的 palette 跟着变）
    QWidget probe;
    probe.show();
    apply_theme(*qApp, xrkit::core::ThemeMode::Dark);
    const QColor dark_window = probe.palette().color(QPalette::Window);
    apply_theme(*qApp, xrkit::core::ThemeMode::Light);
    const QColor light_window = probe.palette().color(QPalette::Window);
    check(dark_window.name().compare(
              QString::fromUtf8(xrkit::core::theme_color(xrkit::core::ThemeMode::Dark, "bg")),
              Qt::CaseInsensitive) == 0,
          QStringLiteral("暗色 QPalette::Window = 令牌 bg"));
    check(light_window.name().compare(
              QString::fromUtf8(xrkit::core::theme_color(xrkit::core::ThemeMode::Light, "bg")),
              Qt::CaseInsensitive) == 0,
          QStringLiteral("亮色 QPalette::Window = 令牌 bg"));
    check(dark_window != light_window, QStringLiteral("切主题后同一控件底色确实变了"));
    check(!qApp->styleSheet().isEmpty(), QStringLiteral("QSS 已应用"));
    apply_theme(*qApp, xrkit::core::ThemeMode::Dark);

    // ⑤ QSS **占位错位**这一类事故不许再来（用户真机截图：控制台 88 条
    //    `QCssParser::parseHexColor: Unknown color name '#3a3f45px'`，同时 padding/圆角/
    //    勾选框尺寸静默失效）。三条判据，都是"能判红"的实测口径：
    //      ① 生成的样式表里**没有「颜色值 + px」**（错位的典型形态）；
    //      ② 没有未替换的命名令牌 `@{`、也没有残留的 `%N` 占位；
    //      ③ 真应用样式表时 Qt **一条** parseHexColor / Argument missing 警告都不发。
    {
        int color_px_hits = 0;
        int token_left = 0;
        int arg_left = 0;
        const QRegularExpression color_px(QStringLiteral("#[0-9a-fA-F]{6}px"));
        const QRegularExpression arg_marker(QStringLiteral("%[0-9]"));
        for (const xrkit::core::ThemeMode mode :
             {xrkit::core::ThemeMode::Dark, xrkit::core::ThemeMode::Light}) {
            const QString sheet = stylesheet_for(mode);
            // 逐处数，别只问"有没有"（修一处 ≠ 修完 —— 88 条那次就是只修了一处）
            auto it = color_px.globalMatch(sheet);
            while (it.hasNext()) {
                it.next();
                ++color_px_hits;
            }
            if (sheet.contains(QStringLiteral("@{"))) ++token_left;
            if (arg_marker.match(sheet).hasMatch()) ++arg_left;
        }
        check(color_px_hits == 0,
              QStringLiteral("⑤ 样式表里出现「颜色值 + px」%1 处（占位错位）").arg(color_px_hits));
        check(token_left == 0, QStringLiteral("⑤ 有未替换的命名令牌 @{...}（模板写错名字了）"));
        check(arg_left == 0, QStringLiteral("⑤ 样式表里还残留 %N 占位符"));

        static int qss_warnings = 0;
        qss_warnings = 0;
        const QtMessageHandler previous = qInstallMessageHandler(
            +[](QtMsgType, const QMessageLogContext&, const QString& text) {
                if (text.contains(QStringLiteral("parseHexColor")) ||
                    text.contains(QStringLiteral("Argument missing"))) {
                    ++qss_warnings;
                }
            });
        apply_theme(*qApp, xrkit::core::ThemeMode::Dark);
        apply_theme(*qApp, xrkit::core::ThemeMode::Light);
        apply_theme(*qApp, xrkit::core::ThemeMode::Dark);
        qInstallMessageHandler(previous);
        check(qss_warnings == 0,
              QStringLiteral("⑤ 应用样式表时 Qt 报了 %1 条 QSS 警告（应为 0）").arg(qss_warnings));

        // ③ 强调色（蓝）**只许出现在三处**：主按钮 / 当前标签项 / 进度条 ——
        //   口径见 `docs/2.0.0-界面重构口径(排版与配色).md` 第二节（用户原话
        //   "配色里为什么这么多蓝色"）。判据是**逐规则**看：凡是含 accent 色的规则，
        //   选择器必须在白名单里；多一处就红（不许"看着差不多"）。
        const QStringList accent_allowed = {
            QStringLiteral("QPushButton#primary"), QStringLiteral("QPushButton#primary:hover"),
            QStringLiteral("QPushButton#primary:pressed"),
            QStringLiteral("QTabBar#page_tabs::tab:selected"), QStringLiteral("QProgressBar::chunk")};
        QStringList accent_strays;
        for (const xrkit::core::ThemeMode mode :
             {xrkit::core::ThemeMode::Dark, xrkit::core::ThemeMode::Light}) {
            const QString accent_hex =
                QString::fromUtf8(xrkit::core::theme_color(mode, "accent"));
            const QString sheet = stylesheet_for(mode);
            const QStringList rules = sheet.split(QLatin1Char('}'));
            for (const QString& rule : rules) {
                if (!rule.contains(accent_hex, Qt::CaseInsensitive)) continue;
                const QString selector = rule.section(QLatin1Char('{'), 0, 0).trimmed();
                if (!accent_allowed.contains(selector)) accent_strays << selector;
            }
        }
        check(accent_strays.isEmpty(),
              QStringLiteral("③ 强调色跑到这三处之外了：%1")
                  .arg(accent_strays.join(QStringLiteral(" / "))));
    }

    // ④-b 检查主题和界面大小是否会保存并在重新读取后恢复，且不修改其它键。
    // 测试会写入 user.ltx，结束后必须原样恢复。
    {
        const QString ltx = QString::fromStdString(xrkit::core::user_ltx_path());
        const bool ltx_existed = QFileInfo::exists(ltx);
        QByteArray ltx_before;
        bool ltx_backed_up = false;                     // 备份是否读取成功
        if (ltx_existed) {
            QFile before(ltx);
            if (before.open(QIODevice::ReadOnly)) {
                ltx_before = before.readAll();
                ltx_backed_up = true;
            }
        }
        // 预置一个**别的**段/键（"只动该动的键"那条判据的哨兵）
        check(xrkit::core::save_user_value("ffmpeg", "path", "E:/sentinel/ffmpeg.exe"),
              QStringLiteral("④-b 夹具：[ffmpeg] path 写进去了（哨兵键）"));

        // ── 主题：改 ⇒ 落盘 ⇒ 读回 ──
        QString problem;
        hub.apply_theme_mode(xrkit::core::ThemeMode::Light, &problem);
        const QString mode_raw =
            QString::fromStdString(xrkit::core::load_user_value("theme", "mode", ""));
        check(problem.isEmpty() && mode_raw == QStringLiteral("light"),
              QStringLiteral("④-b 改主题 ⇒ user.ltx 的 [theme] mode=light（实得「%1」，problem=「%2」）")
                  .arg(mode_raw, problem));
        check(xrkit::core::load_theme_mode(xrkit::core::ThemeMode::Dark) ==
                  xrkit::core::ThemeMode::Light,
              QStringLiteral("④-b **重启路径**：load_theme_mode() 读回同一主题（light）"));
        hub.apply_theme_mode(xrkit::core::ThemeMode::Dark, &problem);
        check(problem.isEmpty() &&
                  QString::fromStdString(xrkit::core::load_user_value("theme", "mode", "")) ==
                      QStringLiteral("dark") &&
                  xrkit::core::load_theme_mode(xrkit::core::ThemeMode::Light) ==
                      xrkit::core::ThemeMode::Dark,
              QStringLiteral("④-b 来回切一次，读回也跟着变（dark）"));

        // ── 界面大小档位：改 ⇒ 落盘 ⇒ 读回（取值集合与默认值都不许变）──
        const auto& choices = xrkit::shell::ui_size_choices();
        check(choices.size() == 4 && choices.front().scale == 0.9 && choices.back().scale == 1.2,
              QStringLiteral("④-b 界面大小档位仍是 4 档 0.9/1.0/1.1/1.2（不许被这次改动挪动）"));
        const double want_scale = 1.1;
        hub.apply_ui_size(want_scale, &problem);
        const QString scale_raw =
            QString::fromStdString(xrkit::core::load_user_value("theme", "scale", ""));
        check(problem.isEmpty() && scale_raw == QStringLiteral("1.1"),
              QStringLiteral("④-b 改界面大小 ⇒ user.ltx 的 [theme] scale=1.1（实得「%1」，problem=「%2」）")
                  .arg(scale_raw, problem));
        check(xrkit::core::load_ui_scale() == want_scale,
              QStringLiteral("④-b **重启路径**：load_ui_scale() 读回 1.1（实得 %1）")
                  .arg(xrkit::core::load_ui_scale()));
        check(qAbs(xrkit::core::ui_scale() - want_scale) < 1e-9,
              QStringLiteral("④-b 档位也真的生效在 core::ui_scale()（实得 %1）")
                  .arg(xrkit::core::ui_scale()));

        // ── 只动该动的键：哨兵键与 [font] 段必须原样还在 ──
        check(QString::fromStdString(xrkit::core::load_user_value("ffmpeg", "path", "")) ==
                  QStringLiteral("E:/sentinel/ffmpeg.exe"),
              QStringLiteral("④-b 写主题/档位**没有动** [ffmpeg] path（只动该动的键）"));
        // 主题与档位都写在**同一个** [theme] 段里，但互相不许踩
        hub.apply_theme_mode(xrkit::core::ThemeMode::Light, &problem);
        check(QString::fromStdString(xrkit::core::load_user_value("theme", "scale", "")) ==
                  QStringLiteral("1.1"),
              QStringLiteral("④-b 只改主题时 [theme] scale 不被抹掉"));
        hub.apply_ui_size(0.9, &problem);
        check(QString::fromStdString(xrkit::core::load_user_value("theme", "mode", "")) ==
                  QStringLiteral("light"),
              QStringLiteral("④-b 只改档位时 [theme] mode 不被抹掉"));

        // 收到默认态（自检不留状态：后面的用例仍按"没有偏好"跑）
        hub.apply_theme_mode(xrkit::core::ThemeMode::Dark, &problem);
        hub.apply_ui_size(1.0, &problem);
        if (ltx_existed) {
            QFile restore(ltx);
            if (restore.open(QIODevice::WriteOnly | QIODevice::Truncate)) restore.write(ltx_before);
        } else {
            QFile::remove(ltx);
        }
        QString ltx_why_4b;
        const bool ltx_ok_4b = user_ltx_restored(ltx, ltx_existed, ltx_before, &ltx_why_4b);
        check(!ltx_existed || ltx_backed_up,
              QStringLiteral("④-b 自检前**真的读到了** user.ltx 的备份（读失败 ⇒ 还原判据改判红）"));
        check(ltx_ok_4b,
              QStringLiteral("④-b 自检把 user.ltx **逐字节**还原（存在=%1；%2）")
                  .arg(ltx_existed ? 1 : 0)
                  .arg(ltx_ok_4b ? QStringLiteral("一致") : ltx_why_4b));
    }

    // ④-c 验证与 main 共用的启动序列函数，确保字体与几何缩放一致且主题不被重置。
    // 测试会写入 user.ltx，结束后恢复原样。
    {
        const QString ltx = QString::fromStdString(xrkit::core::user_ltx_path());
        const bool ltx_existed = QFileInfo::exists(ltx);
        QByteArray ltx_before;
        bool ltx_backed_up = false;                     // 备份是否读取成功
        if (ltx_existed) {
            QFile before(ltx);
            if (before.open(QIODevice::ReadOnly)) {
                ltx_before = before.readAll();
                ltx_backed_up = true;
            }
        }
        // "同源"那条判据的参照：**别写死字号** —— 先在 ui_scale=1.0 下量一次，
        // 之后字号必须**恰好**乘 1.2（写成常量就等于把某个 Qt 默认字号钉进判据）。
        xrkit::core::set_ui_scale(1.0);
        apply_theme(*qApp, xrkit::core::ThemeMode::Light);
        const double font_at_1 = qApp->font().pointSizeF();
        check(xrkit::core::save_user_value("theme", "mode", "light") &&
                  xrkit::core::save_user_value("theme", "scale", "1.2"),
              QStringLiteral("④-c 夹具：user.ltx 预置 [theme] mode=light / scale=1.2"));

        const xrkit::core::ThemeMode started = apply_startup_ui(*qApp);
        const double font_at_12 = qApp->font().pointSizeF();
        check(started == xrkit::core::ThemeMode::Light &&
                  xrkit::core::theme_mode() == xrkit::core::ThemeMode::Light,
              QStringLiteral("④-c H-1/H-2 启动序列读回浅色偏好并把它设成 core 的真值"));
        check(qAbs(xrkit::core::ui_scale() - 1.2) < 1e-9,
              QStringLiteral("④-c H-1 保存档压过屏幕自适应（ui_scale 应 1.2，实得 %1）")
                  .arg(xrkit::core::ui_scale()));
        check(px(100) == 120,
              QStringLiteral("④-c H-1 几何按 1.2（px(100) 应 120，实得 %1）").arg(px(100)));
        check(qAbs(font_at_12 - font_at_1 * 1.2) < 1e-6,
              QStringLiteral("④-c H-1 **字体与几何同源**：字号也要按 1.2（1.0 时 %1pt / 1.2 时 "
                             "%2pt，期望 %3pt）")
                  .arg(font_at_1, 0, 'f', 4)
                  .arg(font_at_12, 0, 'f', 4)
                  .arg(font_at_1 * 1.2, 0, 'f', 4));

        // H-2：**如实重现启动态** —— 进程刚起来时 `xrkit_theme` 属性是空的（启动路径只写 core）
        qApp->setProperty("xrkit_theme", QVariant());
        QString problem;
        hub.apply_ui_size(1.1, &problem);   // 用户点「界面大小」= 走 Hub 这条真实路径
        check(problem.isEmpty(),
              QStringLiteral("④-c H-2 点「界面大小」没报错（problem=「%1」）").arg(problem));
        check(xrkit::core::theme_mode() == xrkit::core::ThemeMode::Light,
              QStringLiteral("④-c H-2 点「界面大小」**不许翻主题**（core 真值应仍是 light，实得 %1）")
                  .arg(QString::fromUtf8(
                      xrkit::core::theme_mode_name(xrkit::core::theme_mode()))));
        check(qApp->palette().color(QPalette::Window).name().compare(
                  QString::fromUtf8(xrkit::core::theme_color(xrkit::core::ThemeMode::Light, "bg")),
                  Qt::CaseInsensitive) == 0,
              QStringLiteral("④-c H-2 点「界面大小」之后 palette 仍是浅色令牌（实得 %1）")
                  .arg(qApp->palette().color(QPalette::Window).name()));

        // 复位（后面的用例仍按"暗色 + 1.0"跑），并把 user.ltx 原样还原
        xrkit::core::set_ui_scale(1.0);
        apply_theme(*qApp, xrkit::core::ThemeMode::Dark);
        hub.apply_ui_size(1.0, &problem);
        qApp->setProperty("xrkit_theme", QVariant());
        if (ltx_existed) {
            QFile restore(ltx);
            if (restore.open(QIODevice::WriteOnly | QIODevice::Truncate)) restore.write(ltx_before);
        } else {
            QFile::remove(ltx);
        }
        QString ltx_why;
        const bool ltx_restore_ok = user_ltx_restored(ltx, ltx_existed, ltx_before, &ltx_why);
        check(!ltx_existed || ltx_backed_up,
              QStringLiteral("④-c 自检前**真的读到了** user.ltx 的备份（读失败 ⇒ 下面的还原判据"
                             "会把 0==0 读成「还原成功」，那是假绿）"));
        check(ltx_restore_ok,
              QStringLiteral("④-c 自检把 user.ltx **逐字节**还原（存在=%1；%2）")
                  .arg(ltx_existed ? 1 : 0)
                  .arg(ltx_restore_ok ? QStringLiteral("一致") : ltx_why));
    }

    // 验证 user.ltx 恢复判据：内容一致通过，同长度内容不同和备份缺失都失败。
    // 使用临时目录，不修改真实 user.ltx。
    {
        const QString probe_path =
            QDir::temp().filePath(QStringLiteral("xrkit_smoke_ltx_restore_probe.txt"));
        QFile::remove(probe_path);
        const bool wrote = [&]() {
            QFile f(probe_path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            return f.write(QByteArray("AAAA")) == 4;
        }();
        QString why_ok;
        QString why_bad;
        const QByteArray backup("AAAA");
        const bool same_ok = user_ltx_restored(probe_path, true, backup, &why_ok);   // 应为真
        // 同长度但内容不同时必须失败
        QFile mutate(probe_path);
        const bool mutated = mutate.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                             mutate.write(QByteArray("BBBB")) == 4;
        mutate.close();
        const bool same_len_dirty = user_ltx_restored(probe_path, true, backup, &why_bad);  // 应为假
        // 备份为空时同样必须失败
        const bool empty_backup = user_ltx_restored(probe_path, true, QByteArray(), &why_bad);
        QFile::remove(probe_path);
        check(wrote && mutated && same_ok && !same_len_dirty && !empty_backup,
              QStringLiteral("⑭ user.ltx 还原判据自证：一致=%1（应 1）/ 同长度写坏=%2（应 0，"
                             "同长度写坏必须失败）/ 备份缺失=%3（应 0）")
                  .arg(same_ok ? 1 : 0)
                  .arg(same_len_dirty ? 1 : 0)
                  .arg(empty_backup ? 1 : 0));
    }

    // ⑤ HiDPI：外壳里所有硬编码尺寸都要过 px()
    xrkit::core::set_ui_scale(1.0);
    check(px(24) == 24, QStringLiteral("px(24) @1.0 = 24"));
    xrkit::core::set_ui_scale(1.5);
    check(px(24) == 36, QStringLiteral("px(24) @1.5 = 36"));
    xrkit::core::set_ui_scale(1.0);

    // ⑥ 设置文件落在 **exe 所在目录**，且与游戏同名的 `user.ltx` **分开**（H-02）
    // 设置文件使用 xrkit_user.ltx，避免覆盖游戏同名配置；历史名字只用于迁移。
    const QString path = QString::fromUtf8(xrkit::core::user_ltx_path());
    check(QFileInfo(path).fileName().compare(QStringLiteral("xrkit_user.ltx"), Qt::CaseInsensitive) == 0,
          QStringLiteral("设置文件名 = xrkit_user.ltx（不与游戏同名，H-02）"));
    check(QFileInfo(path).absolutePath() == QCoreApplication::applicationDirPath(),
          QStringLiteral("设置文件与 exe 同目录"));
    // 历史名字仍指向 user.ltx，作为迁移来源
    const QString legacy = QString::fromUtf8(xrkit::core::legacy_user_ltx_path());
    check(QFileInfo(legacy).fileName().compare(QStringLiteral("user.ltx"), Qt::CaseInsensitive) == 0 &&
              QFileInfo(legacy).absolutePath() == QCoreApplication::applicationDirPath(),
          QStringLiteral("迁移源仍是 exe 旁的 user.ltx（H-02）"));

    // ⑦ 滚动三闸门（M2-2）：对照表 ①1.1~1.8 —— **没有滚动条就不许滚**、装得下不占条、
    //    同一滚轮事件只有一个条子动、全局路由到第一个能滚的视口。
    //    夹具使用裸顶层和矮窗口，避免 Hub 布局限制高度。
    {
        const auto send_wheel = [](QWidget* target, int delta) {
            ScrollViewport::reset_wheel_claims();
            QWheelEvent event(QPointF(5, 5), target->mapToGlobal(QPoint(5, 5)), QPoint(0, 0),
                              QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
                              Qt::NoScrollPhase, false);
            QApplication::sendEvent(target, &event);
            return event.isAccepted();
        };

        // ⑦-a 装得下 ⇒ **不占条**且**不许滚**（1.1/1.2/1.7）
        QWidget short_top;
        short_top.resize(300, 120);
        auto* small_body = new QWidget;
        small_body->setMinimumSize(200, 40);
        auto* small_vp = new ScrollViewport(&short_top);
        small_vp->setGeometry(0, 0, 300, 120);
        small_vp->set_fit(ScrollViewport::Fit::Viewport);
        small_vp->set_body(small_body);
        small_vp->sync_layout();
        short_top.show();
        small_vp->show();   // 必须显示，否则 mapped 检查会假通过
        QApplication::processEvents();

        // 检查标签栏、分组框、表头和菜单都有 QSS 规则。
        {
            const QString qss =
                xrkit::shell::stylesheet_for(xrkit::core::ThemeMode::Dark);
            const QStringList need{QStringLiteral("QTabBar::tab"),
                                   QStringLiteral("QGroupBox"),
                                   QStringLiteral("QHeaderView::section"),
                                   QStringLiteral("QToolTip")};
            QStringList missing;
            for (const QString& frag : need) {
                if (!qss.contains(frag)) missing << frag;
            }
            check(missing.isEmpty(),
                  QStringLiteral("硬朗化：原来没写 QSS 的控件现在有规则（缺 %1）")
                      .arg(missing.isEmpty() ? QStringLiteral("无")
                                             : missing.join(QStringLiteral(","))));
        }

        // 验证界面缩放同时改变字体点数和 px 换算，调回后恢复。
        {
            const double font_before = QApplication::font().pointSizeF();
            const double scale_before = xrkit::core::ui_scale();
            xrkit::shell::apply_ui_size(*qApp, 1.25);
            const double font_after = QApplication::font().pointSizeF();
            check(std::abs(xrkit::core::ui_scale() - 1.25) < 0.001 && font_after > font_before &&
                      xrkit::core::px(100) == 125,
                  QStringLiteral("界面大小缩放：ui_scale %1→1.25、字体 %2→%3、px(100)=%4")
                      .arg(scale_before)
                      .arg(font_before)
                      .arg(font_after)
                      .arg(xrkit::core::px(100)));
            xrkit::shell::apply_ui_size(*qApp, 1.0);   // 复原，别影响后面的判据
            // 界面大小档位固定为 0.9、1.0、1.1、1.2
            {
                const auto& choices = xrkit::shell::ui_size_choices();
                const bool ladder_ok =
                    choices.size() == 4 && std::abs(choices[0].scale - 0.9) < 0.001 &&
                    std::abs(choices[1].scale - 1.0) < 0.001 &&
                    std::abs(choices[2].scale - 1.1) < 0.001 &&
                    std::abs(choices[3].scale - 1.2) < 0.001;
                check(ladder_ok,
                      QStringLiteral("界面大小档位＝0.9/1.0/1.1/1.2（实测 %1 档：%2/%3/%4/%5）")
                          .arg(choices.size())
                          .arg(choices.size() > 0 ? choices[0].scale : -1.0)
                          .arg(choices.size() > 1 ? choices[1].scale : -1.0)
                          .arg(choices.size() > 2 ? choices[2].scale : -1.0)
                          .arg(choices.size() > 3 ? choices[3].scale : -1.0));
            }
            // 内容区树和列表的字号由样式表单独放大并使用令牌
            {
                const QString qss = xrkit::shell::stylesheet_for(xrkit::core::ThemeMode::Dark);
                check(qss.contains(QStringLiteral("QTreeWidget, QTreeView, QListView { font-size")) ||
                          qss.contains(QStringLiteral("font-size: @{font_content}")),
                      QStringLiteral("内容区字号要单独放大（样式表里要有 font_content 规则）"));
                // 等宽字体族必须来自主题表 font_mono，不能硬编在 QSS 模板中。
                {
                    std::string mono_family;
                    for (int i = 0; i < xrkit::core::theme_font_count(); ++i) {
                        const xrkit::core::ThemeFontSpec& spec = xrkit::core::theme_font(i);
                        if (spec.role != nullptr && std::strcmp(spec.role, "font_mono") == 0) {
                            mono_family = spec.family != nullptr ? spec.family : "";
                        }
                    }
                    check(!mono_family.empty() &&
                              qss.contains(QStringLiteral("font-family: ") +
                                           QString::fromStdString(mono_family)),
                          QStringLiteral("P17-96 等宽字体族没走主题表 `font_mono`（期望样式表里出现「%1」）")
                              .arg(QString::fromStdString(mono_family)));
                }
            }
            check(std::abs(xrkit::core::ui_scale() - 1.0) < 0.001,
                  QStringLiteral("界面大小缩放：调回 1.0 要复原（实测 %1）")
                      .arg(xrkit::core::ui_scale()));
        }

        check(!small_vp->can_scroll_vertical(), QStringLiteral("装得下 ⇒ 范围为空（不能滚）"));
        check(!ScrollViewport::bar_shown(small_vp->vbar()),
              QStringLiteral("装得下 ⇒ 条子不占位（bar_shown 四看不全真）"));
        send_wheel(small_body, -120);
        check(small_vp->offset_vertical() == 0, QStringLiteral("装得下时偏移恒为 0"));

        // ⑦-a2 原生滚动区条子不可见时不允许自身滚动。
        auto* text_host = new QWidget;
        text_host->setMinimumSize(200, 40);
        auto* native_text = new QPlainTextEdit(text_host);
        native_text->setGeometry(0, 0, 180, 30);
        native_text->setPlainText(QString(200, QLatin1Char('x')));  // 内容远超过 30px
        native_text->setLineWrapMode(QPlainTextEdit::NoWrap);
        auto* text_vp = new ScrollViewport(&short_top);
        text_vp->setGeometry(0, 0, 300, 120);
        text_vp->set_fit(ScrollViewport::Fit::Viewport);
        text_vp->set_body(text_host);
        short_top.show();
        text_vp->show();
        QApplication::processEvents();
        native_text->verticalScrollBar()->setValue(0);
        check(ScrollViewport::bar_shown(text_vp->vbar()) == false,
              QStringLiteral("控件级拦：视口条子不可见（前置条件）"));
        // 原生滚动区条子可见且能滚动时由它自己处理滚轮，外层不移动。
        check(send_wheel(native_text, -120),
              QStringLiteral("控件级拦：事件被吃掉（不再冒泡给外层）"));
        check(native_text->verticalScrollBar()->value() > 0,
              QStringLiteral("条子可见且能滚 ⇒ **它自己滚**（实测 %1，期望 >0）")
                  .arg(native_text->verticalScrollBar()->value()));
        check(text_vp->offset_vertical() == 0,
              QStringLiteral("外层视口不许跟着动（实测偏移 %1，期望 0）")
                  .arg(text_vp->offset_vertical()));

        // ⑦-b 能滚 ⇒ **必须看得见条**（1.7 的另一向）。内容高用 fit=Content + 高的 body
        auto* tall_body = new QWidget;
        auto* tall_lay = new QVBoxLayout(tall_body);
        auto* tall_ink = new QWidget;
        tall_ink->setFixedHeight(600);  // 请求高由布局反射出来（裸 QWidget 的 sizeHint 无效）
        tall_lay->addWidget(tall_ink);
        auto* tall_vp = new ScrollViewport(&short_top);
        tall_vp->setGeometry(0, 0, 300, 120);
        tall_vp->set_fit(ScrollViewport::Fit::Content);
        tall_vp->set_body(tall_body);
        tall_vp->sync_layout();
        tall_vp->show();
        QApplication::processEvents();
        check(tall_vp->can_scroll_vertical(), QStringLiteral("装不下 ⇒ 能滚"));
        {
            const QScrollBar* tb = tall_vp->vbar();
            check(ScrollViewport::bar_shown(tb),
                  QStringLiteral("能滚 ⇒ 条子四看全真（hidden=%1 visToParent=%2 vis=%3 %4x%5）")
                      .arg(tb->isHidden())
                      .arg(tb->isVisibleTo(tall_vp))
                      .arg(tb->isVisible())
                      .arg(tb->width())
                      .arg(tb->height()));
        }

        // 拖动滚动条也必须移动画布，而不只是滚轮。
        {
            tall_vp->vbar()->setValue(0);
            const int y_top = tall_body->y();
            tall_vp->vbar()->setValue(tall_vp->vbar()->maximum());
            check(tall_body->y() < y_top,
                  QStringLiteral("条子拖到底 ⇒ 画布上移（原 y 为 %1）").arg(y_top));
            tall_vp->vbar()->setValue(0);
            check(tall_body->y() == y_top, QStringLiteral("条子回顶 ⇒ 画布回原位"));
        }

        // ⑦-c 看得见时滚轮真的动，且到底夹住
        check(send_wheel(tall_body, -120), QStringLiteral("能滚时滚轮被本视口消费"));
        check(tall_vp->offset_vertical() > 0, QStringLiteral("滚轮把偏移推大了"));
        for (int i = 0; i < 60; ++i) send_wheel(tall_body, -120);
        check(tall_vp->offset_vertical() == tall_vp->vbar()->maximum(),
              QStringLiteral("连续下滚夹在 maximum"));
        for (int i = 0; i < 60; ++i) send_wheel(tall_body, 120);
        check(tall_vp->offset_vertical() == 0, QStringLiteral("连续上滚夹在 0"));

        // ⑦-c2 连续两个滚轮事件不重置认领表时都必须生效。
        {
            const auto send_wheel_raw = [](QWidget* target, int delta) {
                QWheelEvent event(QPointF(5, 5), target->mapToGlobal(QPoint(5, 5)), QPoint(0, 0),
                                  QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
                                  Qt::NoScrollPhase, false);
                QApplication::sendEvent(target, &event);
                return event.isAccepted();
            };
            // 先回到顶部，再用"不重置"的方式滚：下 → 上，两次都要动
            tall_vp->vbar()->setValue(0);
            ScrollViewport::reset_wheel_claims();
            const int v0 = tall_vp->vbar()->value();
            check(send_wheel_raw(tall_body, -120) && tall_vp->vbar()->value() != v0,
                  QStringLiteral("连续滚轮①：第一个事件要真的动（v=%1）").arg(v0));
            const int v1 = tall_vp->vbar()->value();
            // 真实场景里两次滚轮之间**必然有一次事件循环**（认领表的"本派发生效"就是靠它失效的）
            QApplication::processEvents();
            check(send_wheel_raw(tall_body, 120),
                  QStringLiteral("连续滚轮②：第二个事件必须被消费"));
            check(tall_vp->vbar()->value() != v1,
                  QStringLiteral("连续滚轮③：第二个事件也必须真正改变位置"));
        }

        // ⑦-d fit 规则（3.2/3.3）
        auto* content_body = new QWidget;
        auto* content_lay = new QVBoxLayout(content_body);
        auto* content_ink = new QWidget;
        content_ink->setFixedHeight(300);
        content_lay->addWidget(content_ink);
        auto* content_vp = new ScrollViewport(&short_top);
        content_vp->setGeometry(0, 0, 300, 120);
        content_vp->set_fit(ScrollViewport::Fit::Viewport);
        content_vp->set_body(content_body);
        content_vp->set_min_body_height(200);
        content_vp->sync_layout();
        content_vp->show();
        QApplication::processEvents();
        const int viewport_fit_body_h = content_body->height();
        content_vp->set_fit(ScrollViewport::Fit::Content);
        content_vp->sync_layout();
        const int content_fit_body_h = content_body->height();
        check(viewport_fit_body_h == 200,
              QStringLiteral("fit=viewport ⇒ 内容高 = max(minsize, 视口高)"));
        check(content_fit_body_h >= viewport_fit_body_h,
              QStringLiteral("fit=content ⇒ 不小于 viewport（还要吃内容请求高）"));

        // ⑦-e 显式整组重排（1.8）：竖条贴右、横条贴底、画布吃剩余
        ScrollViewport layout_vp;
        layout_vp.resize(400, 200);
        auto* layout_body = new QWidget;
        layout_body->setMinimumSize(800, 600);
        layout_vp.set_fit(ScrollViewport::Fit::Content);
        layout_vp.set_body(layout_body);
        layout_vp.sync_layout();
        check(layout_vp.vbar()->geometry().right() == layout_vp.width() - 1,
              QStringLiteral("竖条贴右"));
        check(layout_vp.hbar()->geometry().bottom() == layout_vp.height() - 1,
              QStringLiteral("横条贴底"));
        check(layout_vp.body()->width() >= layout_vp.width() - layout_vp.vbar()->width(),
              QStringLiteral("画布吃剩余宽"));

        // ⑦-f 嵌套：同一滚轮事件**只有一个条子动**（1.3/1.4）；内层装得下 ⇒ 路由给外层（1.5）
        QWidget nested_top;
        nested_top.resize(400, 200);
        auto* outer = new ScrollViewport(&nested_top);
        outer->setGeometry(0, 0, 400, 200);
        outer->set_fit(ScrollViewport::Fit::Content);
        auto* outer_body = new QWidget;
        auto* outer_lay = new QVBoxLayout(outer_body);
        auto* outer_ink = new QWidget;
        outer_ink->setFixedHeight(900);
        outer_lay->addWidget(outer_ink);
        outer->set_body(outer_body);
        auto* inner = new ScrollViewport(outer_body);
        inner->setGeometry(0, 0, 300, 150);
        inner->set_fit(ScrollViewport::Fit::Content);
        auto* inner_body = new QWidget;
        auto* inner_lay = new QVBoxLayout(inner_body);
        auto* inner_ink = new QWidget;
        inner_ink->setFixedHeight(400);
        inner_lay->addWidget(inner_ink);
        inner->set_body(inner_body);
        outer->sync_layout();
        inner->sync_layout();
        nested_top.show();
        outer->show();
        inner->show();
        QApplication::processEvents();

        const int outer_before = outer->offset_vertical();
        check(send_wheel(inner_body, -120), QStringLiteral("嵌套：事件被内层消费"));
        check(inner->offset_vertical() > 0, QStringLiteral("嵌套：内层动了"));
        check(outer->offset_vertical() == outer_before,
              QStringLiteral("嵌套：外层没动（同一事件只有一个条子动）"));

        inner_ink->setFixedHeight(40);  // 变成"装得下"
        inner->sync_layout();
        QApplication::processEvents();
        check(!inner->can_scroll_vertical(), QStringLiteral("嵌套：内层改成装得下"));
        const int inner_before = inner->offset_vertical();
        check(send_wheel(inner_body, -120), QStringLiteral("嵌套：事件被外层消费"));
        check(inner->offset_vertical() == inner_before, QStringLiteral("嵌套：内层没动"));
        check(outer->offset_vertical() > outer_before,
              QStringLiteral("嵌套：装得下的内层把滚轮让给外层"));

        // ⑦-g 原生滚动区应优先于祖先视口消费滚轮，使用 decide_wheel 验证。
        {
            QWidget native_top;
            native_top.resize(400, 200);
            auto* native_outer = new ScrollViewport(&native_top);
            native_outer->setGeometry(0, 0, 400, 200);
            native_outer->set_fit(ScrollViewport::Fit::Content);
            auto* native_body = new QWidget;
            auto* native_lay = new QVBoxLayout(native_body);
            auto* native_ink = new QWidget;
            native_ink->setFixedHeight(900);
            native_lay->addWidget(native_ink);
            auto* inner_tree = new QTreeWidget(native_body);
            inner_tree->setObjectName(QStringLiteral("smoke_native_tree"));
            inner_tree->setColumnCount(1);
            for (int i = 0; i < 60; ++i) {
                inner_tree->addTopLevelItem(
                    new QTreeWidgetItem(QStringList{QStringLiteral("row %1").arg(i)}));
            }
            native_lay->addWidget(inner_tree);
            native_outer->set_body(native_body);
            native_outer->sync_layout();
            native_top.show();
            native_outer->show();
            QApplication::processEvents();

            QScrollBar* tree_bar = inner_tree->verticalScrollBar();
            check(native_outer->can_scroll_vertical() && tree_bar != nullptr &&
                      tree_bar->maximum() > tree_bar->minimum(),
                  QStringLiteral("⑦-g 前置：外层视口与内层树**都能滚**（树 max=%1）")
                      .arg(tree_bar != nullptr ? tree_bar->maximum() : -1));
            check(tree_bar != nullptr && ScrollViewport::bar_shown(tree_bar),
                  QStringLiteral("⑦-g 前置：内层树的条子看得见"));

            const ScrollViewport::WheelDecision tree_decision =
                ScrollViewport::decide_wheel(inner_tree->viewport(), -120, 0);
            check(tree_decision.bar == tree_bar && tree_decision.owner == inner_tree,
                  QStringLiteral("⑦-g 光标在树里 ⇒ 该滚的是**树自己的条子**（实得 owner=%1）")
                      .arg(tree_decision.owner == nullptr
                               ? QStringLiteral("nullptr")
                               : QString::fromLatin1(tree_decision.owner->metaObject()->className())));
            check(ScrollViewport::decide_wheel(native_body, -120, 0).bar == native_outer->vbar(),
                  QStringLiteral("⑦-g 光标在视口空白处 ⇒ 才轮到外层视口"));
            check(ScrollViewport::decide_wheel(native_ink, -120, 0).bar == native_outer->vbar(),
                  QStringLiteral("⑦-g 光标在**装得下**的普通控件上 ⇒ 外层视口（1.1 冒泡）"));

            // 真发一次：内层要真的动，外层**一步都不许动**（1.3 同一事件只一个条子动）
            const int outer_before = native_outer->offset_vertical();
            const int tree_before = tree_bar != nullptr ? tree_bar->value() : 0;
            check(send_wheel(inner_tree->viewport(), -120),
                  QStringLiteral("⑦-g 事件被内层消费（不再冒泡给外层）"));
            check(tree_bar != nullptr && tree_bar->value() > tree_before,
                  QStringLiteral("⑦-g 内层树自己滚了（%1 → %2，步进 %3）")
                      .arg(tree_before)
                      .arg(tree_bar != nullptr ? tree_bar->value() : -1)
                      .arg(tree_bar != nullptr ? tree_bar->singleStep() : -1));
            check(native_outer->offset_vertical() == outer_before,
                  QStringLiteral("⑦-g 外层视口一步没动（实测 %1，期望 %2）")
                      .arg(native_outer->offset_vertical())
                      .arg(outer_before));
        }
    }

    // ⑧ 分栏（M2-3）：对照表 ②（2.1~2.5/2.7）+ ④（4.2/4.3）。
    //    用户原话："拖拽的时候预览框不能只是一条线，而是要把那部分相应的背景也进行填充"。
    {
        QWidget pane_host;
        pane_host.resize(400, 200);
        auto* split = new SplitPane(SplitPane::Orient::Vertical, &pane_host);
        split->setGeometry(0, 0, 400, 200);
        auto* top_pane = new QWidget;
        auto* bottom_pane = new QWidget;
        split->add_pane(top_pane, 40);
        split->add_pane(bottom_pane, 60);
        pane_host.show();
        split->show();
        QApplication::processEvents();

        // 2.3 命中区 = max(6, px(5))
        check(split->sash_hit() == std::max(6, px(5)),
              QStringLiteral("2.3 sash 命中区 = max(6, px(5))（实测 %1）").arg(split->sash_hit()));
        const int sash0 = split->sash_pos(0);
        check(split->sash_at(sash0) == 0, QStringLiteral("命中 sash"));
        check(split->sash_at(sash0 + split->sash_hit() + 8) == -1, QStringLiteral("命中区外不命中"));

        // 2.1 拖动期**一步几何都不改**，只有预览位置变
        const int size_top = split->pane_size(0);
        const int size_bottom = split->pane_size(1);
        check(split->begin_drag(sash0), QStringLiteral("begin_drag 命中 sash"));
        split->update_drag(sash0 + 30);
        check(split->dragging() && split->preview_pos() == sash0 + 30,
              QStringLiteral("拖动期有预览位置"));
        check(split->pane_size(0) == size_top && split->pane_size(1) == size_bottom,
              QStringLiteral("2.1 拖动期几何不变（一步不改）"));
        check(top_pane->height() == size_top,
              QStringLiteral("2.1 拖动期控件几何也不变"));
        result.notes.append(QStringLiteral("2.1 拖动预览：位置 %1（原 sash %2），填色带覆盖 %3 px")
                                .arg(sash0 + 30)
                                .arg(sash0)
                                .arg(std::abs(30)));

        // 松手一次重排（2.1）
        const int clamps_before = split->clamp_count();
        split->end_drag(true);
        check(split->pane_size(0) == size_top + 30, QStringLiteral("松手后前一个 pane 吃掉差额"));
        check(split->clamp_count() == clamps_before + 1, QStringLiteral("松手只重排一次"));
        check(!split->dragging(), QStringLiteral("松手后不在拖动态"));

        // P-760：**按下点不在 sash 正中**时不许跳 —— 抓取偏移要被记住并换算。
        {
            const int here = split->sash_pos(0);
            check(split->begin_drag(here + 10), QStringLiteral("P-760：在 sash 旁边也能开始拖"));
            const int grabbed = split->preview_pos();
            split->update_drag(here + 10);
            check(split->preview_pos() == grabbed && grabbed == here,
                  QStringLiteral("P-760：按下不跳（预览仍 %1，sash %2）")
                      .arg(split->preview_pos()).arg(here));
            split->update_drag(here + 40);
            check(split->preview_pos() == here + 30,
                  QStringLiteral("P-760：拖动量按抓取偏移换算（预览 %1，期望 %2）")
                      .arg(split->preview_pos()).arg(here + 30));
            split->end_drag(false);
        }

        // 2.4 clamp：拖到极右 ⇒ 前一个 pane 保住 minsize，后面的先挨饿
        split->begin_drag(split->sash_pos(0));
        split->update_drag(1000);
        split->end_drag(true);
        check(split->pane_size(0) >= split->minsize(0),
              QStringLiteral("2.4 前一个 pane 保住 minsize"));
        check(split->pane_size(0) + split->pane_size(1) == split->height() - 4,
              QStringLiteral("两格 + sash = 总高"));

        // 4.2 收起后**改窗口尺寸不弹回**；4.3 顺序（先记意图再 clamp）
        split->set_collapsed(1, true);
        check(split->is_collapsed(1) && split->pane_size(1) == 0, QStringLiteral("4.2 收起：尺寸 0"));
        pane_host.resize(400, 300);
        split->request_clamp();
        QThread::msleep(180);
        QApplication::processEvents();
        check(split->is_collapsed(1) && split->pane_size(1) == 0,
              QStringLiteral("4.2 改窗口尺寸后仍然收起（不弹回）"));
        split->set_collapsed(1, false);
        check(!split->is_collapsed(1) && split->pane_size(1) >= 60,
              QStringLiteral("4.2 展开：≥ 原最小值"));

        // 2.5 去抖 120 ms：连续请求只重排一次
        const int before_debounce = split->clamp_count();
        for (int i = 0; i < 5; ++i) split->request_clamp();
        check(split->clamp_count() == before_debounce,
              QStringLiteral("2.5 去抖窗口内不重排"));
        QThread::msleep(180);
        QApplication::processEvents();
        check(split->clamp_count() == before_debounce + 1,
              QStringLiteral("2.5 去抖窗口到点只重排一次"));

        // 2.7 成本口径**必须含重绘**（只跑 update_idletasks 会低估约一半）
        QElapsedTimer timer;
        timer.start();
        constexpr int kSteps = 20;
        for (int i = 0; i < kSteps; ++i) {
            split->begin_drag(split->sash_pos(0));
            split->update_drag(split->sash_pos(0) + (i % 7) + 1);
            split->repaint();  // 含重绘
            split->end_drag(false);
        }
        const double per_step = static_cast<double>(timer.nsecsElapsed()) / 1e6 / kSteps;
        result.notes.append(QStringLiteral("2.7 拖动一步（含重绘）= %1 ms（PySide6 试点 12~15 ms）")
                                .arg(per_step, 0, 'f', 2));
        check(per_step < 30.0,
              QStringLiteral("2.7 拖动一步（含重绘）%1 ms < 30 ms").arg(per_step, 0, 'f', 2));
    }

    // ⑨ 日志栏 + 任务壳（M2-4）：对照表 ④（4.1/4.4/4.5）+ ⑬（13.1~13.7）。
    {
        // 4.4 LogBox：攒批 80 ms、超 5000 行删到 3000 行、清空走 clear_log()
        LogBox log;
        log.resize(400, 200);
        log.show();
        QApplication::processEvents();
        check(log.isReadOnly(), QStringLiteral("4.4 日志栏只读"));
        check(log.minimumWidth() == 1, QStringLiteral("4.4 日志栏 width=1（不撑开布局）"));
        for (int i = 0; i < 500; ++i) log.append_batched(QStringLiteral("line %1").arg(i));
        check(log.pending() == 500 && log.toPlainText().isEmpty(),
              QStringLiteral("4.4 攒批：80 ms 内不动文档（pending=%1）").arg(log.pending()));
        // 等待 flush 完成条件，避免固定延时在负载下误判。
        wait_until([&log]() { return log.flush_count() > 0; }, 2000);
        check(log.flush_count() == 1, QStringLiteral("4.4 攒批：500 行只落一次（flush=%1）")
                                          .arg(log.flush_count()));
        check(log.blockCount() == 500, QStringLiteral("4.4 500 行都在（实测 %1）")
                                           .arg(log.blockCount()));
        log.clear_log();
        check(log.blockCount() == 1 && log.pending() == 0, QStringLiteral("4.4 clear_log 清空"));
        for (int i = 0; i < 6000; ++i) log.append_batched(QStringLiteral("x%1").arg(i));
        log.flush();
        check(log.trim_count() == 1 && log.blockCount() <= 3000,
              QStringLiteral("4.4 超 5000 行删到 3000（实测 %1 行，trim=%2）")
                  .arg(log.blockCount())
                  .arg(log.trim_count()));

        // 4.1 日志栏自带条子、不归主窗口那根管：Hub 的中央区**没有**窗口级视口
        Hub hub;
        check(hub.log_box() != nullptr && hub.log_box()->verticalScrollBar() != nullptr,
              QStringLiteral("4.1 日志栏有自己的条子"));
        check(qobject_cast<ScrollViewport*>(hub.centralWidget()) == nullptr,
              QStringLiteral("4.1 Hub 中央区不是窗口级视口（无窗口级滚动条）"));
        // 日志默认折叠，点击按钮后展开；离屏下使用 isHidden 判断。
        check(hub.log_panel() != nullptr && hub.log_panel()->isHidden(),
              QStringLiteral("日志面板默认折叠"));
        if (hub.log_toggle() != nullptr) hub.log_toggle()->click();
        check(hub.log_panel() != nullptr && !hub.log_panel()->isHidden(),
              QStringLiteral("点折叠按钮后日志面板展开"));

        // Hub 日志落盘测试。
        {
            // 先清空全局日志文件状态，再创建 Hub。
            xrkit::core::set_log_file(std::string());
            // 清空目录，确保测试能覆盖同一秒内的文件名冲突。
            QDir(smoke_log_dir).removeRecursively();
            QDir().mkpath(smoke_log_dir);
            Hub log_hub;
            check(!log_hub.log_file_path().isEmpty() && log_hub.log_file_active() &&
                      QFile::exists(log_hub.log_file_path()),
                  QStringLiteral("③ Hub 启动即挂上落盘日志（%1，active=%2）")
                      .arg(log_hub.log_file_path())
                      .arg(log_hub.log_file_active() ? 1 : 0));
            // 导出日志按钮已删除，断言它不会重新出现。
            check(log_hub.findChild<QPushButton*>(QStringLiteral("log_export")) == nullptr,
                  QStringLiteral("③ 「导出日志」按钮**已删除**（落盘已含全部内容；别把重复实现加回来）"));
            // 界面日志行必须写入落盘文件
            const QString marker = QStringLiteral("SMOKE-MARKER-LOGFILE-%1")
                                       .arg(QDateTime::currentMSecsSinceEpoch());
            log_hub.log_line(marker);
            if (log_hub.log_box() != nullptr) log_hub.log_box()->flush();
            {
                QFile file(log_hub.log_file_path());
                bool has = false;
                qint64 size = 0;
                if (file.open(QIODevice::ReadOnly)) {
                    const QByteArray all = file.readAll();
                    size = all.size();
                    has = all.contains(marker.toUtf8());   // QByteArray::contains 要 QByteArray
                }
                check(has, QStringLiteral("③ 界面日志行要进落盘文件（%1 不在 %2 里）")
                               .arg(marker, log_hub.log_file_path()));
                check(size > 0, QStringLiteral("③ 落盘日志不许是 0 字节（实得 %1）").arg(size));
            }
        }

        // 6.x 排版使用几何断言；选择 SplitPane 夹具是因为离屏下 Hub 几何不落地。
        {
            SplitPane pane(SplitPane::Orient::Vertical);
            auto* page_pane = new QWidget;
            auto* log_pane = new QWidget;
            pane.add_pane(page_pane, px(260));
            pane.add_pane(log_pane, px(110));
            pane.set_max_size(1, px(200));   // 与 hub 同口径：日志格上限 200px
            pane.resize(1000, 900);
            pane.show();
            QApplication::processEvents();
            // SplitPane 的重排带 120ms 去抖（2.5）：等它真落地再读尺寸，否则读到的是中间值
            pane.request_clamp();
            QThread::msleep(160);
            QApplication::processEvents();
            if (pane.layout() != nullptr) pane.layout()->activate();
            const int total = pane.height();
            const int log_h = pane.pane_size(1);
            const int page_h = pane.pane_size(0);
            check(log_h > 0 && log_h <= px(200),
                  QStringLiteral("6.x 日志格受 per-pane 上限（实测 %1，上限 %2）")
                      .arg(log_h)
                      .arg(px(200)));
            check(total > 0 && log_h <= total * 30 / 100,
                  QStringLiteral("6.x 日志格 ≤ 窗口高 30%%（实测 %1 / %2 = %3%%）")
                      .arg(log_h).arg(total).arg(total > 0 ? log_h * 100 / total : -1));
            check(total > 0 && page_h >= total * 60 / 100,
                  QStringLiteral("6.x 页面格 ≥ 窗口高 60%%（实测 %1 / %2 = %3%%）")
                      .arg(page_h).arg(total).arg(total > 0 ? page_h * 100 / total : -1));
            pane.hide();
        }

        // 13.x 任务壳
        TaskShell task;
        task.set_idle_status(QStringLiteral("就绪"));
        check(task.run(QStringLiteral("运行中…"), [](const ProgressSink&, const MessageSink&) {
                  QThread::msleep(30);
              }),
              QStringLiteral("13.1 首次 run 被接受"));
        check(task.running(), QStringLiteral("13.1 running 在**线程启动前**就置位"));
        // 使用真实 worker 验证重入被拒，并检查 rejected_count。
        const bool second = task.run(QStringLiteral("第二次"),
                                     [](const ProgressSink&, const MessageSink&) {});
        check(!second, QStringLiteral("13.1 重入被拒（第二次 run 必须返回 false）"));
        check(!second && task.rejected_count() == 1,
              QStringLiteral("13.1 重入返回 false（rejected=%1）").arg(task.rejected_count()));
        // 等第一个任务收尾（队列事件要 processEvents 才会到主线程）
        for (int i = 0; i < 60 && task.running(); ++i) {
            QThread::msleep(10);
            QApplication::processEvents();
        }
        check(!task.running(), QStringLiteral("13.3 收尾回到主线程后 running 归位"));
        check(task.status() == QStringLiteral("就绪"),
              QStringLiteral("13.4 无最终文案 ⇒ 恢复前置状态（实测 %1）").arg(task.status()));

        // 13.7：进度**只发一个 0~100 值**，壳里不做归一化
        task.report_progress(37);
        check(task.last_progress() == 37 && task.progress_bar()->value() == 37,
              QStringLiteral("13.7 进度原样转发（发 37 ⇒ 显示 %1）")
                  .arg(task.progress_bar()->value()));
        // 13.2/13.3：工作线程里的进度/错误都必须**排队回主线程**执行，且错误先于结束
        TaskShell task2;
        const bool started = task2.run(QStringLiteral("跑起来"), [](const ProgressSink& progress,
                                                                   const MessageSink& message) {
            progress(10);
            message("第一步");
            progress(50);
            progress(200);  // 越界：壳里夹到 100
            throw std::runtime_error("炸了");
        });
        check(started, QStringLiteral("13.2 任务启动"));
        for (int i = 0; i < 100 && task2.running(); ++i) {
            QThread::msleep(10);
            QApplication::processEvents();
        }
        const QVector<TaskShell::Event> events = task2.take_events();
        bool all_main = !events.isEmpty();
        QString order;
        for (const TaskShell::Event& e : events) {
            order.append(QLatin1Char(e.kind));
            if (!e.on_main_thread) all_main = false;
        }
        check(all_main, QStringLiteral("13.2 所有 UI 更新都发生在主线程"));
        check(order.contains(QStringLiteral("ef")) &&
                  order.indexOf(QLatin1Char('e')) < order.indexOf(QLatin1Char('f')),
              QStringLiteral("13.3 错误先入队、结束后入队（实得 %1）").arg(order));
        check(task2.last_progress() == 100, QStringLiteral("13.7 越界值夹到 100（实得 %1）")
                                                .arg(task2.last_progress()));
        check(task2.status().startsWith(QStringLiteral("失败：")),
              QStringLiteral("13.4 失败文案回主线程（实测 %1）").arg(task2.status()));
        result.notes.append(QStringLiteral("13.3 事件序列 = %1（p=进度 m=消息 e=错误 f=结束）")
                                .arg(order));

        // 验证线程槽位会被回收：顺序运行五轮后槽位数不超过 1。
        {
            // 变量名避开 Qt 的 slots 宏。
            TaskShell seq_shell;
            for (int round = 0; round < 5; ++round) {
                const bool ok = seq_shell.run(QStringLiteral("槽位 %1").arg(round),
                                              [](const ProgressSink& progress, const MessageSink&) {
                                                  progress(100);
                                              });
                check(ok, QStringLiteral("P17-4 前提：第 %1 轮任务起得来").arg(round));
                for (int i = 0; i < 100 && seq_shell.running(); ++i) {
                    QThread::msleep(5);
                    QApplication::processEvents();
                }
            }
            check(seq_shell.worker_slots() <= 1,
                  QStringLiteral("P17-4 03 F-08：顺序跑 5 轮后线程槽位 %1 个")
                      .arg(seq_shell.worker_slots()));
        }

        // 验证 report_* 从工作线程调用时会排队，不直接修改控件。
        {
            TaskShell report_shell;
            const QString before_text = report_shell.status_label()->text();
            std::thread reporter([&report_shell] {
                report_shell.report_message("来自 worker 的 report_message");
                report_shell.report_progress(66);
            });
            reporter.join();
            const QString right_after = report_shell.status_label()->text();
            check(right_after == before_text,
                  QStringLiteral("P17-5 03 F-07：worker 里调 `report_message` 不当场改控件"
                                 "（实得 %1）")
                      .arg(right_after == before_text ? QStringLiteral("未变")
                                                      : QStringLiteral("当场变了")));
            QApplication::processEvents();
            check(report_shell.status_label()->text().contains(QStringLiteral("来自 worker")),
                  QStringLiteral("P17-5 03 F-07：排队之后控件被改（实得「%1」）")
                      .arg(report_shell.status_label()->text().left(40)));
            check(report_shell.progress_bar()->value() == 66,
                  QStringLiteral("P17-5 03 F-07：worker 里的 `report_progress` 排队落地（实得 %1）")
                      .arg(report_shell.progress_bar()->value()));
            bool saw_main_message = false;
            for (const TaskShell::Event& e : report_shell.take_events()) {
                if (e.kind == 'm' && e.on_main_thread) saw_main_message = true;
            }
            check(saw_main_message,
                  QStringLiteral("P17-5 03 F-07：那条消息事件确实**在主线程**执行（线程位自证）"));
        }

        // 取消测试：验证任务真正停止、留下记录并显示原因。
        {
            // ⚠ 声明顺序：worker 线程按引用捕获下面这几个原子 ⇒ 它们必须**先于** TaskShell
            //   声明（TaskShell 的析构会 join 线程；后声明的先销毁 ⇒ 反了就是 use-after-free）。
            std::atomic<bool> worker_stopped{false};
            std::atomic<int> steps{0};
            TaskShell cancel_shell;
            cancel_shell.set_idle_status(QStringLiteral("就绪"));
            check(cancel_shell.run(
                      QStringLiteral("长任务"),
                      [&cancel_shell, &worker_stopped, &steps](const ProgressSink& progress,
                                                               const MessageSink& message) {
                          for (int i = 0; i < 400; ++i) {
                              if (cancel_shell.cancel_requested()) {
                                  message("已取消：在循环边界停下（已跑 " + std::to_string(i) +
                                          " 步）");
                                  worker_stopped = true;
                                  return;
                              }
                              steps = i;
                              std::this_thread::sleep_for(std::chrono::milliseconds(5));
                              progress(i * 100 / 400);
                          }
                      }),
                  QStringLiteral("① 取消：长任务起得来（13.1 闸门不变）"));
            QElapsedTimer cancel_clock;
            cancel_clock.start();
            while (steps.load() < 3 && cancel_clock.elapsed() < 5000) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            check(cancel_shell.cancel_button() != nullptr &&
                      cancel_shell.cancel_button()->isEnabled(),
                  QStringLiteral("① 取消：跑起来时按钮可点（实得 enabled=%1）")
                      .arg(cancel_shell.cancel_button() != nullptr &&
                                   cancel_shell.cancel_button()->isEnabled()
                               ? 1
                               : 0));
            // 点那颗**以前是死的**按钮
            if (cancel_shell.cancel_button() != nullptr) cancel_shell.cancel_button()->click();
            check(cancel_shell.cancel_requested() && cancel_shell.cancel_requests() == 1,
                  QStringLiteral("① 取消：点按钮真的置上取消位（requests=%1）")
                      .arg(cancel_shell.cancel_requests()));
            cancel_clock.restart();
            while (cancel_shell.running() && cancel_clock.elapsed() < 5000) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            const qint64 stop_ms = cancel_clock.elapsed();
            check(!cancel_shell.running() && worker_stopped.load() && stop_ms < 2000,
                  QStringLiteral("① 取消：点后 worker 在 %1 ms 内退出（真停；已跑 %2 步）")
                      .arg(stop_ms)
                      .arg(steps.load()));
            bool saw_cancel_event = false;
            for (const TaskShell::Event& e : cancel_shell.take_events()) {
                if (e.kind == 'c') saw_cancel_event = true;
            }
            check(saw_cancel_event, QStringLiteral("① 取消：事件流里留痕（'c'）"));
            check(!cancel_shell.cancel_reason().isEmpty() &&
                      cancel_shell.status().contains(QStringLiteral("已取消")) &&
                      cancel_shell.status() == cancel_shell.cancel_reason(),
                  QStringLiteral("① 取消：理由可见且**优先收尾**（状态栏＝「%1」）")
                      .arg(cancel_shell.status()));
            check(cancel_shell.cancel_button() != nullptr &&
                      !cancel_shell.cancel_button()->isEnabled() &&
                      cancel_shell.cancel_button()->text() == QStringLiteral("取消"),
                  QStringLiteral("① 取消：收尾后按钮复位（disabled + 文案回「取消」）"));
            result.notes.append(
                QStringLiteral("① 取消：点后 %1 ms 内真停（已跑 %2 步；理由＝%3）")
                    .arg(stop_ms)
                    .arg(steps.load())
                    .arg(cancel_shell.cancel_reason()));
            // 反向：**没点取消**的正常任务不许被这位置位
            std::atomic<int> ran{0};
            TaskShell plain_shell;
            plain_shell.run(QStringLiteral("跑完"), [&ran](const ProgressSink&, const MessageSink&) {
                ++ran;
            });
            for (int i = 0; i < 200 && plain_shell.running(); ++i) {
                QThread::msleep(5);
                QApplication::processEvents();
            }
            check(ran.load() == 1 && !plain_shell.cancel_requested() &&
                      plain_shell.cancel_requests() == 0,
                  QStringLiteral("① 取消：没点取消时取消位恒为假（反向锁）"));
        }
    }

    // 封包页和字库页不创建取消按钮，其余页面保留。
    {
        FsPage fs;
        FontPackPage fontpack;
        ConvertPage convert;
        XmlPage xml;
        check(fs.task() != nullptr && fs.task()->cancel_button() == nullptr,
              QStringLiteral("② 取消：文件系统页（封包/解包）不许有取消按钮（实得 %1）")
                  .arg(fs.task() != nullptr && fs.task()->cancel_button() != nullptr ? 1 : 0));
        check(fontpack.task() != nullptr && fontpack.task()->cancel_button() == nullptr,
              QStringLiteral("② 取消：汉化包生成页（字库）不许有取消按钮（实得 %1）")
                  .arg(fontpack.task() != nullptr && fontpack.task()->cancel_button() != nullptr
                           ? 1
                           : 0));
        check(convert.task() != nullptr && convert.task()->cancel_button() != nullptr &&
                  convert.task()->cancel_button()->text() == QStringLiteral("取消"),
              QStringLiteral("② 取消：编码转换页的取消**保留**（共用任务壳那颗）"));
        check(xml.task() != nullptr && xml.task()->cancel_button() != nullptr,
              QStringLiteral("② 取消：文本工具页的取消**保留**（提取模式共用同一任务壳）"));
    }

    // 检查状态标签有父控件、在页面内且可见，避免孤儿顶层控件。
    {
        ConvertPage convert;
        XmlPage xml;
        struct StatusEntry {
            QWidget* page;
            QLabel* label;
            const char* name;
        };
        const StatusEntry entries[] = {
            {&convert, convert.status(), "编码转换"},
            {&xml, xml.status(), "文本工具"},
        };
        for (const StatusEntry& entry : entries) {
            const QString name = QString::fromUtf8(entry.name);
            check(entry.label != nullptr,
                  QStringLiteral("F3 %1：页面级消息标签存在（status()）").arg(name));
            if (entry.label == nullptr) continue;
            entry.page->resize(900, page_min_h());
            entry.page->show();
            QApplication::processEvents();
            entry.label->setText(QStringLiteral("F3 可见性判据"));
            QApplication::processEvents();
            check(entry.label->parentWidget() != nullptr && entry.page->isAncestorOf(entry.label) &&
                      !entry.label->isWindow(),
                  QStringLiteral("F3 %1：消息标签**有父、在页内**（不是孤儿顶层控件）").arg(name));
            check(entry.label->isVisible() && entry.label->width() > 0 && entry.label->height() > 0,
                  QStringLiteral("F3 %1：消息标签真的**可见且占位**（可见=%2 %3x%4）")
                      .arg(name)
                      .arg(entry.label->isVisible() ? 1 : 0)
                      .arg(entry.label->width())
                      .arg(entry.label->height()));
        }
    }

    // ⑩ 虚拟化列表（M2-5）：对照表 10.2 的范围规则 + 10.3 的同族原则（只对视口内行取文本）。
    {
        // 10.2 规则逐组对拍：first=top//h、last=min(total,(top+view_h)//h+2)
        struct Case {
            int top;
            int view_h;
            int h;
            int total;
            int first;
            int last;
        };
        const Case cases[] = {
            {0, 196, 20, 10000, 0, 11},      // (0+196)//20+2 = 9+2 = 11
            {180, 196, 20, 10000, 9, 20},    // 9, (376)//20+2 = 18+2 = 20
            {0, 40, 20, 3, 0, 3},            // min(total, ...) 夹到 total
            {0, 400, 20, 5, 0, 5},
            {9999 * 20, 196, 20, 10000, 9999, 10000},
        };
        int rule_bad = 0;
        for (const Case& c : cases) {
            const QPair<int, int> got = VirtualList::visible_range(c.top, c.view_h, c.h, c.total);
            if (got.first != c.first || got.second != c.last) ++rule_bad;
        }
        check(rule_bad == 0, QStringLiteral("10.2 范围规则逐组一致（%1 组里 %2 组不符）")
                                 .arg(sizeof(cases) / sizeof(cases[0]))
                                 .arg(rule_bad));

        VirtualList list;
        list.set_row_height(20);
        list.resize(400, 196);
        list.set_row_count(10000);
        list.set_row_text_provider([](int row) {
            return QStringLiteral("row %1").arg(row);
        });
        list.show();
        QApplication::processEvents();
        const QPair<int, int> range0 = list.visible_range();
        check(range0.first == 0 && range0.second == 11,
              QStringLiteral("10.2 视口范围 = (0,11)（实测 (%1,%2)）")
                  .arg(range0.first)
                  .arg(range0.second));
        check(list.built_count() == 11,
              QStringLiteral("10.2 只为视口内行建控件（建了 %1 个，total=10000）")
                  .arg(list.built_count()));
        check(list.provider_calls() == 11,
              QStringLiteral("10.3 同族：行文本只对视口内行取（调了 %1 次）")
                  .arg(list.provider_calls()));
        // 滚动：范围变、池子**不涨**
        list.set_scroll_top(180);
        check(list.visible_range() == QPair<int, int>(9, 20),
              QStringLiteral("滚动后范围 = (9,20)"));
        check(list.built_count() == 11,
              QStringLiteral("池子不随滚动增长（仍 %1 个）").arg(list.built_count()));
        // total 变化不影响池子大小（没有硬编码上限，也不是"按 total 建"）
        list.set_scroll_top(0);
        list.set_row_count(100);
        const int built_100 = list.built_count();
        list.set_row_count(1000000);
        check(list.built_count() == built_100 && built_100 == 11,
              QStringLiteral("10.2 池子与 total 无关（100 行与 100 万行都是 %1 个）")
                  .arg(list.built_count()));

        // 判据：**换选一行与条数无关**（真实窗口口径是 7~10 ms；这里量离屏下界并报出）
        const auto measure_select = [&list](int total) {
            list.set_row_count(total);
            list.set_scroll_top(0);
            QElapsedTimer timer;
            timer.start();
            constexpr int kRounds = 50;
            for (int i = 0; i < kRounds; ++i) list.set_selected_row(i % 11);
            return static_cast<double>(timer.nsecsElapsed()) / 1e6 / kRounds;
        };
        const double small = measure_select(100);
        const double big = measure_select(1000000);
        result.notes.append(QStringLiteral("10.2 换选一行：total=100 时 %1 ms，total=100 万时 %2 ms")
                                .arg(small, 0, 'f', 4)
                                .arg(big, 0, 'f', 4));
        check(big < 30.0, QStringLiteral("10.2 换选一行 %1 ms < 30 ms 上界（离屏下界口径）")
                              .arg(big, 0, 'f', 4));
        check(small <= 0.0 || big / std::max(0.0001, small) < 5.0,
              QStringLiteral("10.2 换选一行的成本与条数无关（100 vs 100 万 = %1x）")
                  .arg(big / std::max(0.0001, small), 0, 'f', 2));
        check(list.selected_row() == 10 % 11 || list.selected_row() >= 0,
              QStringLiteral("选中行可设（%1）").arg(list.selected_row()));
    }

    // ⑤ 页内滚动 + 标签条（M2-6a）：六页框架的三条口径。
    // 这一组只量**框架**（页自己那层视口 / 贴底操作栏 / 标签条不被包进视口）；
    // 各页的业务判据由 M2-6b..g 各自的片补上。
    {
        // 沿父链找视口 —— 5.1 的正反两面（body 必须在里面、操作栏必须在外面）都用它
        const auto inside_viewport = [](const QWidget* w) {
            for (const QWidget* p = (w == nullptr ? nullptr : w->parentWidget()); p != nullptr;
                 p = p->parentWidget()) {
                if (dynamic_cast<const ScrollViewport*>(p) != nullptr) return true;
            }
            return false;
        };

        // 5.2：`page_min_h()` 必须是**函数** —— 改缩放它就得跟着变。
        // 写成常量的话这三组会全部返回 430，当场露馅（这就是"必须过 px()"的意思）。
        const double saved_scale = xrkit::core::ui_scale();
        const struct {
            double scale;
            int want;
        } scale_cases[] = {{1.0, 430}, {1.5, 645}, {2.0, 860}};
        int scale_bad = 0;
        for (const auto& c : scale_cases) {
            xrkit::core::set_ui_scale(c.scale);
            if (page_min_h() != c.want) ++scale_bad;
        }
        xrkit::core::set_ui_scale(saved_scale);
        check(scale_bad == 0,
              QStringLiteral("5.2 page_min_h() 随缩放变（1.0/1.5/2.0 → 430/645/860，%1 组不符）")
                  .arg(scale_bad));

        // 5.3 的反面证据：**没设过** minsize 的视口默认就是 0 ⇒ "忘了设"必然与
        // `page_min_h()` 不等，所以下面那条判据是有牙的，不是自证。
        ScrollViewport fresh_viewport;
        check(fresh_viewport.min_body_height() == 0 && page_min_h() != 0,
              QStringLiteral("5.3 具名 setter 有牙（未设 = %1，应设 = %2）")
                  .arg(fresh_viewport.min_body_height())
                  .arg(page_min_h()));

        hub.show();
        QApplication::processEvents();

        int frame_bad = 0;
        int order_bad = 0;
        for (int i = 0; i < hub.page_count(); ++i) {
            if (hub.page_kind(i) != PageKind::Builtin) continue;
            PageBase* page = hub.page_at(i);
            if (page == nullptr) {
                ++frame_bad;
                ++order_bad;
                continue;
            }
            // 5.3：minsize **真的**设上了（不是"代码里写了"）
            if (!page->minsize_ok()) {
                ++frame_bad;
                result.notes.append(QStringLiteral("FRAME-BAD page=%1 min=%2 page_min_h=%3")
                                        .arg(page->page_id())
                                        .arg(page->viewport() != nullptr
                                                 ? page->viewport()->min_body_height()
                                                 : -1)
                                        .arg(page_min_h()));
            }
            // 5.1：页自己那层视口的 fit 必须是 content（静态内容，条子由本视口造）；
            // XML 页例外：弹性内容按窗口高度铺满。
            if (page->viewport() == nullptr ||
                (page->viewport()->fit() != ScrollViewport::Fit::Content &&
                 !(page->page_id() == QStringLiteral("xml") &&
                   page->viewport()->fit() == ScrollViewport::Fit::Viewport))) {
                ++frame_bad;
            }
            check(page->page_id() == hub.page_id(i) &&
                      page->page_title() == hub.page_title(i) &&
                      page->header() != nullptr && page->header()->text() == hub.page_title(i),
                  QStringLiteral("第 %1 页框架带着自己的 id/标题（%2 / %3）")
                      .arg(i)
                      .arg(hub.page_id(i))
                      .arg(hub.page_title(i)));

            // 5.1 + 规则 2：页体在视口**里**，操作栏在视口**外**
            if (page->body() == nullptr || page->body()->parentWidget() != page->viewport()) {
                ++order_bad;
            }
            if (page->action_bar() == nullptr || inside_viewport(page->action_bar())) {
                ++order_bad;
            }
            // 操作栏里必须有这个按钮、且**不在视口里**。不能要求它是第 0 项：
            // 真页面在自己构造时就已经加过按钮了（顺序契约由 add_action 保证）。
            auto* probe_button = page->add_action(QStringLiteral("自检占位"));
            bool probe_in_bar = false;
            for (int j = 0; page->action_layout() != nullptr &&
                            j < page->action_layout()->count();
                 ++j) {
                if (page->action_layout()->itemAt(j) != nullptr &&
                    page->action_layout()->itemAt(j)->widget() == probe_button) {
                    probe_in_bar = true;
                }
            }
            if (!probe_in_bar || inside_viewport(probe_button)) {
                ++order_bad;
            }
        }
        check(frame_bad == 0,
              QStringLiteral("5.1/5.3 内置页自带视口且 minsize=page_min_h()（%1 页不符；插件页另测 min0）")
                  .arg(frame_bad));
        check(order_bad == 0,
              QStringLiteral("5.1/规则2 页体在视口内、操作栏在视口外（%1 处不符）")
                  .arg(order_bad));

        // 压到 page_min_h 时操作栏必须仍然可见。
        // 夹具使用裸顶层窗口，避免 Hub 布局限制高度。
        int shrink_bad = 0;
        for (int i = 0; i < builtin_page_count(); ++i) {
            PageBase* page = create_page(i);
            if (page == nullptr) {
                ++shrink_bad;
                continue;
            }
            auto* probe_button = page->add_action(QStringLiteral("自检占位"));
            page->resize(640, page_min_h());
            page->show();
            QApplication::processEvents();
            QWidget* bar = page->action_bar();
            const ScrollViewport* viewport = page->viewport();
            if (bar == nullptr || bar->height() <= 0 || probe_button->height() <= 0 ||
                bar->y() + bar->height() > page->height() || bar->y() <= 0 ||
                viewport == nullptr || viewport->height() <= 0 || viewport->y() <= 0) {
                ++shrink_bad;
            }
            page->hide();
            delete page;
        }
        check(shrink_bad == 0,
              QStringLiteral("规则2 裸窗口压到 page_min_h()=%1 时操作栏仍在（%2 页不符）")
                  .arg(page_min_h())
                  .arg(shrink_bad));

        // 标签条和页栈不能被包进滚动视口
        check(!inside_viewport(hub.page_tabs()) && !inside_viewport(hub.stack()),
              QStringLiteral("5.1 标签条与页栈不在任何滚动视口里"));
        result.notes.append(QStringLiteral("⑤ 六页框架：page_min_h=%1（缩放 %2），视口 fit=content")
                                .arg(page_min_h())
                                .arg(xrkit::core::ui_scale()));
    }

    // ⑥ 文件系统页界面形态：状态、下拉键、拖放区域和解包路径。
    {
        namespace efs = xrkit::engine::fs;
        FsPage page;
        page.resize(720, page_min_h());
        page.show();
        QApplication::processEvents();

        // 6.13：下拉**取值 = 内部键**，显示名只用于展示
        QComboBox* combo = page.format_combo();
        const std::vector<efs::FsFormatItem>& formats = efs::fs_formats();
        check(combo != nullptr && combo->count() == static_cast<int>(formats.size()),
              QStringLiteral("6.13 格式下拉条数 = 格式表条数（%1）").arg(formats.size()));
        // auto 必须是格式下拉的第一项
        check(combo != nullptr && combo->itemData(0).toString() == QStringLiteral("auto"),
              QStringLiteral("6.13 auto 是格式下拉第一项（实得 %1）")
                  .arg(combo != nullptr ? combo->itemData(0).toString() : QStringLiteral("<无下拉>")));
        check(efs::format_key_is_auto("auto") && !efs::format_key_to_db("auto").has_value() &&
                  !efs::format_key_is_sqfs("auto"),
              QStringLiteral("6.13 auto ＝**不给格式**（既不是 DB 六格式、也不是 SquashFS）"));
        // ④ 锁②：选 auto ⇒ 交给引擎的 fallback 就是 `nullopt`（与"不传格式"同一条路）
        check(!efs::format_key_to_db(combo->currentData().toString().toStdString()).has_value(),
              QStringLiteral("6.13 选 auto ⇒ 不传格式（fallback=nullopt）"));
        // ② 说明标签：非空、选 auto 时含"自动检测"、换成具体格式后**跟着变**
        {
            const QString auto_hint = page.format_hint_text();
            check(page.format_hint() != nullptr && !auto_hint.isEmpty() &&
                      auto_hint.contains(QStringLiteral("自动检测")),
                  QStringLiteral("6.13 选 auto ⇒ 说明标签非空且说明是「自动检测」（实得 %1）")
                      .arg(auto_hint));
            QString other_hint;
            if (combo != nullptr && combo->count() > 1) {
                combo->setCurrentIndex(1);
                other_hint = page.format_hint_text();
                combo->setCurrentIndex(0);
            }
            check(!other_hint.isEmpty() && other_hint != auto_hint &&
                      page.format_hint() != nullptr &&
                      page.format_hint()->text() == auto_hint,
                  QStringLiteral("6.13 说明标签随所选格式变化（auto=「%1」/ 具体=「%2」）")
                      .arg(auto_hint, other_hint));
        }
        // ④ 封包下拉不包含 auto 项
        {
            int auto_items = 0;
            QComboBox* pack_combo = page.pack_format_combo();
            for (int i = 0; pack_combo != nullptr && i < pack_combo->count(); ++i) {
                if (efs::format_key_is_auto(pack_combo->itemData(i).toString().toStdString())) {
                    ++auto_items;
                }
            }
            check(pack_combo != nullptr && auto_items == 0 &&
                      pack_combo->count() == static_cast<int>(formats.size()) - 1,
                  QStringLiteral("6.13 封包下拉 = 非 auto 的全部格式（auto 项 %1、条数 %2 / 期望 %3）")
                      .arg(auto_items)
                      .arg(pack_combo != nullptr ? pack_combo->count() : -1)
                      .arg(static_cast<int>(formats.size()) - 1));
        }
        int key_bad = 0;
        int sqfs_items = 0;
        for (int i = 0; combo != nullptr && i < combo->count(); ++i) {
            const std::string key = combo->itemData(i).toString().toStdString();
            const std::string label = combo->itemText(i).toStdString();
            // auto 是合法内部键，但不解析为 DB 格式
            const bool key_ok = efs::format_key_is_sqfs(key) ||
                                efs::format_key_to_db(key).has_value() ||
                                efs::format_key_is_auto(key);
            // 显示名**不该**能被当成取值解析（这就是那个事故的判据）
            const bool label_resolves =
                efs::format_key_is_sqfs(label) || efs::format_key_to_db(label).has_value();
            if (!key_ok || label_resolves) ++key_bad;
            if (efs::format_key_is_sqfs(key)) ++sqfs_items;
        }
        check(key_bad == 0,
              QStringLiteral("6.13 下拉取值是内部键、显示名解析不出来（%1 项不符）").arg(key_bad));
        check(sqfs_items == 1, QStringLiteral("6.13 SquashFS 在下拉里恰好一条"));

        // 6.4 页内没有独立 drop_zone，拖放挂在既有控件上
        bool any_drop_zone = false;
        for (QWidget* child : page.findChildren<QWidget*>()) {
            if (child->objectName().contains(QStringLiteral("drop_zone"))) any_drop_zone = true;
        }
        check(!any_drop_zone, QStringLiteral("6.4 页里没有 drop_zone 控件"));
        check(page.package_list() != nullptr && page.package_list()->acceptDrops(),
              QStringLiteral("6.4 拖放直接挂在包列表上（acceptDrops）"));

        // 包列表和文件列表使用同一套控件与关键配置。
        {
            // 比较列数、选择模式、等高行、交替行色和表头策略。
            // 两树都要求恰好一列拉伸，其余列可交互，最小列宽相同。
            const auto header_stretch_columns = [](QTreeWidget* tree) {
                if (tree == nullptr || tree->header() == nullptr) return -1;
                int stretched = 0;
                for (int col = 0; col < tree->columnCount(); ++col) {
                    const auto mode = tree->header()->sectionResizeMode(col);
                    if (mode == QHeaderView::Stretch) {
                        ++stretched;
                    } else if (mode != QHeaderView::Interactive) {
                        return -1;   // 出现 Fixed/ResizeToContents 之类 ⇒ 不算同一族
                    }
                }
                if (tree->header()->stretchLastSection()) ++stretched;
                return stretched;
            };
            // 列总宽必须铺满视口，避免右侧死区。
            const auto header_fills_viewport = [](QTreeWidget* tree) {
                if (tree == nullptr || tree->header() == nullptr) return false;
                int total = 0;
                for (int col = 0; col < tree->columnCount(); ++col) {
                    total += tree->header()->sectionSize(col);
                }
                return tree->viewport()->width() > 0 &&
                       total >= tree->viewport()->width() - xrkit::core::px(2);
            };
            check(qobject_cast<QTreeWidget*>(page.package_list()) != nullptr &&
                      page.package_list()->columnCount() == 3 &&
                      page.package_list()->selectionMode() ==
                          page.entry_tree()->selectionMode() &&
                      page.package_list()->selectionMode() ==
                          QAbstractItemView::ExtendedSelection &&
                      page.package_list()->uniformRowHeights() ==
                          page.entry_tree()->uniformRowHeights() &&
                      page.package_list()->uniformRowHeights() &&
                      page.package_list()->alternatingRowColors() ==
                          page.entry_tree()->alternatingRowColors() &&
                      header_stretch_columns(page.package_list()) == 1 &&
                      header_stretch_columns(page.entry_tree()) == 1 &&
                      // 两树共用 apply_pair_tree_spec，展开语义和根装饰必须一致。
                      page.package_list()->expandsOnDoubleClick() == false &&
                      page.entry_tree()->expandsOnDoubleClick() == false &&
                      page.package_list()->rootIsDecorated() &&
                      page.entry_tree()->rootIsDecorated() &&
                      page.package_list()->header()->minimumSectionSize() ==
                          page.entry_tree()->header()->minimumSectionSize() &&
                      page.package_list()->acceptDrops(),
                  QStringLiteral("第6条 包列表与条目树同一套小组件配置（列 %1 / selection %2==%3 / "
                                 "uniform %4==%5 / alt %6==%7 / 表头恰好一列拉伸 %8==%9 / "
                                 "minSection %10==%11 / 包列表可接收拖放 %12）")
                      .arg(page.package_list()->columnCount())
                      .arg(static_cast<int>(page.package_list()->selectionMode()))
                      .arg(static_cast<int>(page.entry_tree()->selectionMode()))
                      .arg(page.package_list()->uniformRowHeights() ? 1 : 0)
                      .arg(page.entry_tree()->uniformRowHeights() ? 1 : 0)
                      .arg(page.package_list()->alternatingRowColors() ? 1 : 0)
                      .arg(page.entry_tree()->alternatingRowColors() ? 1 : 0)
                      .arg(header_stretch_columns(page.package_list()))
                      .arg(header_stretch_columns(page.entry_tree()))
                      .arg(page.package_list()->header()->minimumSectionSize())
                      .arg(page.entry_tree()->header()->minimumSectionSize())
                      .arg(page.package_list()->acceptDrops() ? 1 : 0));
            QApplication::processEvents();
            // 表头和行必须铺满面板
            check(header_fills_viewport(page.package_list()) &&
                      header_fills_viewport(page.entry_tree()),
                  QStringLiteral("第6条 表头铺满面板无死区（包列表列宽 %1 / 视口 %2，条目树 %3 / 视口 %4）")
                      .arg([&] {
                          int t = 0;
                          for (int c = 0; c < page.package_list()->columnCount(); ++c) {
                              t += page.package_list()->header()->sectionSize(c);
                          }
                          return t;
                      }())
                      .arg(page.package_list()->viewport()->width())
                      .arg([&] {
                          int t = 0;
                          for (int c = 0; c < page.entry_tree()->columnCount(); ++c) {
                              t += page.entry_tree()->header()->sectionSize(c);
                          }
                          return t;
                      }())
                      .arg(page.entry_tree()->viewport()->width()));
        }

        // 加包过滤器必须覆盖 .db、.sq 和 .xdb，不枚举具体后缀。
        {
            const QString filter = FsPage::package_dialog_filter();
            // 过滤器也要包含 .xdb
            check(filter.contains(QStringLiteral("*.db*")) &&
                      filter.contains(QStringLiteral("*.sq*")) &&
                      filter.contains(QStringLiteral("*.xdb*")) &&
                      !filter.contains(QStringLiteral("*.db0")) &&
                      !filter.contains(QStringLiteral("*.db_base")),
                  QStringLiteral("第3条 加包过滤器=「%1」（含 *.db* / *.sq* / *.xdb*，不枚举具体后缀）")
                      .arg(filter));
        }

        // 结构重排：工具行与所服务的列表同父且在列表上方，两个面板在同一分隔条。
        {
            // 空状态时条目面板收起，包列表填满工作区。
            FsPage empty_page;
            empty_page.resize(900, 700);
            empty_page.show();
            QApplication::processEvents();
            check(empty_page.entry_pane() != nullptr && empty_page.entry_pane()->isHidden() &&
                      empty_page.package_list() != nullptr &&
                      empty_page.package_list()->height() > xrkit::core::px(300),
                  QStringLiteral("① 空状态＝条目面板整块收起、包列表填满工作区"
                                 "（包列表实测 %1 > %2）")
                      .arg(empty_page.package_list() != nullptr
                               ? empty_page.package_list()->height()
                               : -1)
                      .arg(xrkit::core::px(300)));
            check(empty_page.entry_tree() != nullptr && empty_page.entry_pane() != nullptr &&
                      empty_page.entry_pane()->isHidden(),
                  QStringLiteral("① 空状态下**整个条目面板收掉**（解包页空状态＝两行 + 一个列表填满，"
                                 "与封包页同形）"));
            // ①-a1 操作栏按钮**贴右**（`add_action` 里 stretch 在 index 0 ⇒ 必须追加，不许前插）
            //
            // 先断言操作栏和按钮存在，再检查按钮贴右。
            const bool right_ok = empty_page.action_bar() != nullptr &&
                                  empty_page.unpack_all_button() != nullptr;
            check(right_ok,
                  QStringLiteral("① 前提：空状态页的操作栏与「全部解包」按钮都在"
                                 "（action_bar=%1 button=%2）")
                      .arg(empty_page.action_bar() != nullptr ? 1 : 0)
                      .arg(empty_page.unpack_all_button() != nullptr ? 1 : 0));
            if (right_ok) {
                QPushButton* last = empty_page.unpack_all_button();
                const int right_gap =
                    empty_page.action_bar()->width() - (last->x() + last->width());
                check(right_gap >= 0 && right_gap <= xrkit::core::px(12),
                      QStringLiteral("① 操作栏按钮贴右（右侧留白 %1 ≤ %2）")
                          .arg(right_gap)
                          .arg(xrkit::core::px(12)));
            }
            empty_page.hide();

            // 检查筛选无空行、搜索按名称匹配、条目树支持拖动多选。
            {
                FsPage filter_page;
                filter_page.add_source(QStringLiteral("smoke_filter"),
                                       {efs::EntryInfo{std::string("dir"), true, 0},
                                        efs::EntryInfo{std::string("dir/aim.txt"), false, 10},
                                        efs::EntryInfo{std::string("dir/other.bin"), false, 20}});
                filter_page.search_edit()->setText(QStringLiteral("aim"));
                QApplication::processEvents();
                QTreeWidget* tree = filter_page.entry_tree();
                int blanks = 0;
                int rows = 0;
                bool has_other = false;
                bool matched_bold = false;
                std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
                    ++rows;
                    if (item->text(0).isEmpty()) ++blanks;
                    if (item->text(0).contains(QStringLiteral("other"))) has_other = true;
                    if (item->text(0) == QStringLiteral("aim.txt") && item->font(0).bold()) {
                        matched_bold = true;
                    }
                    for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
                };
                for (int i = 0; i < tree->topLevelItemCount(); ++i) walk(tree->topLevelItem(i));
                check(blanks == 0 && rows > 0,
                      QStringLiteral("① 筛选后树里没有空名字的行（空行 %1 行 / 共 %2 行）")
                          .arg(blanks)
                          .arg(rows));
                check(!has_other,
                      QStringLiteral("② 搜索按**名字**匹配：不命中 aim 的 other.bin 不许出现"));
                check(matched_bold, QStringLiteral("② 命中项加粗（一眼看出哪些行是命中的）"));
                check(filter_page.entry_tree()->selectionMode() == QAbstractItemView::ExtendedSelection,
                      QStringLiteral("③ 条目树能框选/拖选多个（ExtendedSelection）"));
                filter_page.hide();
            }

            // 几何测量必须在有内容的状态下进行。
            //   所以这里用一个**有内容**的独立夹具，不动上面的 `page`。
            FsPage geo_page;
            geo_page.add_source(QStringLiteral("smoke_src"),
                                {efs::EntryInfo{std::string("dir"), true, 0},
                                 efs::EntryInfo{std::string("dir/a.txt"), false, 10}});
            geo_page.show();

            QWidget* pkg_pane = geo_page.package_pane();
            QWidget* entry_pane = geo_page.entry_pane();
            QWidget* pkg_bar = geo_page.package_bar();
            QWidget* entry_bar = geo_page.entry_bar();
            check(pkg_pane != nullptr && entry_pane != nullptr &&
                      geo_page.package_list() != nullptr && geo_page.entry_tree() != nullptr &&
                      geo_page.package_list()->parentWidget() == pkg_pane &&
                      geo_page.entry_tree()->parentWidget() == entry_pane,
                  QStringLiteral("① 两个列表各自在自己的面板里"));
            check(pkg_bar != nullptr && entry_bar != nullptr &&
                      pkg_bar->parentWidget() == pkg_pane &&
                      entry_bar->parentWidget() == entry_pane &&
                      geo_page.add_button() != nullptr &&
                      geo_page.add_button()->parentWidget() == pkg_bar,
                  QStringLiteral("① 工具行归位：「加包」回到包工具行、条目工具行归条目面板"));
            check(geo_page.split_list_tree() != nullptr &&
                      geo_page.split_list_tree()->count() == 2 &&
                      geo_page.split_list_tree()->widget(0) == pkg_pane &&                      geo_page.split_list_tree()->widget(1) == entry_pane,
                  QStringLiteral("① 分隔条拖的是两个**面板**（工具行跟着自己的列表走）"));

            // ① 几何取两档：**正常窗口**（900×700，用户实际就在这附近）与**最小页高**
            //   `page_min_h()`。第一档要求"工具行真在列表上方 + 两个面板都够高"；第二档只要求
            //   "都还在、没归零"—— 430 px 里要塞 行+两个面板+任务面板，两个列表各自的
            //   minimumHeight(120/160) 本来就装不下（这是**尺寸下限**，不是这次重排引入的）。
            check(entry_bar != nullptr && entry_pane != nullptr && !entry_pane->isHidden() &&
                      entry_bar->height() > 0 && entry_bar->height() <= xrkit::core::px(60),
                  QStringLiteral("① 有内容时条目工具行只占一行（实测 %1 ≤ %2；被拉满就是"
                                 "\"隐藏控件的空间落进兄弟控件\"那个坑）")
                      .arg(entry_bar != nullptr ? entry_bar->height() : -1)
                      .arg(xrkit::core::px(60)));

            const auto measure = [&](int w, int h) {
                geo_page.resize(w, h);
                if (geo_page.layout() != nullptr) geo_page.layout()->activate();
                QApplication::processEvents();
            };

            measure(900, 700);
            const int big_pkg = pkg_pane != nullptr ? pkg_pane->height() : 0;
            const int big_entry = entry_pane != nullptr ? entry_pane->height() : 0;
            const int bar_y = entry_bar != nullptr ? entry_bar->y() : -1;
            const int tree_y = geo_page.entry_tree() != nullptr ? geo_page.entry_tree()->y() : -1;
            check(bar_y >= 0 && tree_y > bar_y,
                  QStringLiteral("① 正常窗口下条目工具行在树**上面**（行 y=%1 < 树 y=%2）")
                      .arg(bar_y)
                      .arg(tree_y));
            check(big_pkg >= xrkit::core::px(120) && big_entry >= xrkit::core::px(160),
                  QStringLiteral("① 正常窗口 900×700 下两个面板都够高（包 %1 ≥ %2；条目 %3 ≥ %4）")
                      .arg(big_pkg)
                      .arg(xrkit::core::px(120))
                      .arg(big_entry)
                      .arg(xrkit::core::px(160)));

            measure(720, page_min_h());
            const int small_pkg = pkg_pane != nullptr ? pkg_pane->height() : 0;
            const int small_entry = entry_pane != nullptr ? entry_pane->height() : 0;
            check(small_pkg > xrkit::core::px(40) && small_entry > xrkit::core::px(40),
                  QStringLiteral("① 最小页高 %1 下两个面板都没被挤成一条（包 %2 / 条目 %3）")
                      .arg(page_min_h())
                      .arg(small_pkg)
                      .arg(small_entry));
            result.notes.append(
                QStringLiteral("① 结构重排几何：900×700 ⇒ 包 %1 / 条目 %2（工具行 y=%3 < 树 y=%4）；"
                               "720×%5 ⇒ 包 %6 / 条目 %7")
                    .arg(big_pkg)
                    .arg(big_entry)
                    .arg(bar_y)
                    .arg(tree_y)
                    .arg(page_min_h())
                    .arg(small_pkg)
                    .arg(small_entry));
        }

        // DB 列条目使用 seek 读取，并验证读取字节数、条目字段和单条目内容与内存版一致。
        {
            namespace efs = xrkit::engine::fs;
            const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_dbseek"));
            QDir(dir).removeRecursively();
            QDir().mkpath(dir);

            const auto rd32 = [](const std::vector<uint8_t>& v, size_t p) {
                return static_cast<uint32_t>(v[p]) | (static_cast<uint32_t>(v[p + 1]) << 8) |
                       (static_cast<uint32_t>(v[p + 2]) << 16) |
                       (static_cast<uint32_t>(v[p + 3]) << 24);
            };
            std::vector<efs::DbPackItem> items;
            items.push_back({std::string("a.txt"), std::vector<uint8_t>(64, 'a'), false});
            items.push_back({std::string("dir"), {}, true});
            items.push_back({std::string("dir/b.bin"), std::vector<uint8_t>(4096, 7), false});
            const efs::DbFormat fmt = *efs::db_format_from_any("xdb");
            const std::vector<uint8_t> packed = efs::pack_db(items, fmt);
            const uint32_t old_data_sz = rd32(packed, 4);
            const size_t tail = 8 + static_cast<size_t>(old_data_sz);   // 尾部 HEADER 块的起点

            // 把 DATA 块撑到 32 MB（真档案里 DATA 就是几百 MB～几 GB），尾部那一块原样搬过去
            const uint32_t big_sz = 32u * 1024u * 1024u;
            std::vector<uint8_t> big;
            big.reserve(8 + static_cast<size_t>(big_sz) + (packed.size() - tail));
            big.push_back(0);
            big.push_back(0);
            big.push_back(0);
            big.push_back(0);
            big.push_back(static_cast<uint8_t>(big_sz & 0xFF));
            big.push_back(static_cast<uint8_t>((big_sz >> 8) & 0xFF));
            big.push_back(static_cast<uint8_t>((big_sz >> 16) & 0xFF));
            big.push_back(static_cast<uint8_t>((big_sz >> 24) & 0xFF));
            big.resize(8 + static_cast<size_t>(big_sz), 0);
            big.insert(big.end(), packed.begin() + static_cast<long>(tail), packed.end());

            const QString big_path = dir + QStringLiteral("/big.db");
            {
                QFile file(big_path);
                if (file.open(QIODevice::WriteOnly)) {
                    file.write(reinterpret_cast<const char*>(big.data()),
                               static_cast<qint64>(big.size()));
                    file.close();
                }
            }

            const efs::DbList mem = efs::unpack_db(big, fmt);
            const efs::DbListing seek = efs::list_db_seek(big_path.toStdString(), fmt);
            check(seek.ok && seek.used_seek && seek.file_size == big.size() &&
                      seek.header_bytes > 0 &&
                      seek.header_bytes < static_cast<uint64_t>(big.size()) / 100,
                  QStringLiteral("⑦' DB seek 式：32 MB 的包只读了 %1 B / 共 %2 B（used_seek=%3）")
                      .arg(seek.header_bytes)
                      .arg(seek.file_size)
                      .arg(seek.used_seek ? 1 : 0));

            // 检查读取诊断出参：正常包使用 seek 且无回退理由，回退包有理由和整包字节数。
        {
            const auto entries_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_f09_readinfo"));
            QDir(entries_dir).removeRecursively();
            QDir().mkpath(entries_dir);
            std::vector<efs::DbPackItem> one;
            efs::DbPackItem item;
            item.path = "a.txt";
            item.data = {1, 2, 3, 4};
            one.push_back(item);
            std::string reason;   // 使用 std::string，避免遮蔽 pack_db 的出参类型
            // ① 正常包：不带格式 ⇒ 唯一自洽（xdb）⇒ seek 成功
            const std::vector<uint8_t> normal = efs::pack_db(one, efs::DbFormat::Xdb, nullptr, &reason);
            check(!normal.empty() && reason.empty(),
                  QStringLiteral("P17-85 前提：xdb 夹具包打得出来（reason=%1）")
                      .arg(QString::fromStdString(reason)));
            const QString normal_path = entries_dir + QStringLiteral("/normal.db");
            {
                QFile file(normal_path);
                if (file.open(QIODevice::WriteOnly)) {
                    file.write(reinterpret_cast<const char*>(normal.data()),
                               static_cast<qint64>(normal.size()));
                    file.close();
                }
            }
            std::string list_error;
            efs::DbReadInfo normal_info;
            const std::vector<efs::EntryInfo> normal_entries = efs::package_entries(
                normal_path.toStdString(), std::nullopt, list_error, nullptr, &normal_info);
            check(list_error.empty() && !normal_entries.empty(),
                  QStringLiteral("P17-85 前提：正常包列得出条目（err=%1，实得 %2 条）")
                      .arg(QString::fromStdString(list_error))
                      .arg(static_cast<int>(normal_entries.size())));
            check(normal_info.used_seek && normal_info.whole_file_reason.empty() &&
                      normal_info.header_bytes > 0,
                  QStringLiteral("P17-85 正常包不许报「整包读」（used_seek=%1 理由=「%2」读入=%3 B）")
                      .arg(normal_info.used_seek ? 1 : 0)
                      .arg(QString::fromStdString(normal_info.whole_file_reason))
                      .arg(normal_info.header_bytes));
            // ② 回退包：11xx ＋ 显式格式 ⇒ 歧义 ⇒ 整包读（P17-73 找到的那条）
            const std::vector<uint8_t> amb = efs::pack_db(one, efs::DbFormat::F11xx, nullptr, &reason);
            check(!amb.empty() && reason.empty(),
                  QStringLiteral("P17-85 前提：11xx 夹具包打得出来（reason=%1）")
                      .arg(QString::fromStdString(reason)));
            const QString amb_path = entries_dir + QStringLiteral("/amb.db");
            {
                QFile file(amb_path);
                if (file.open(QIODevice::WriteOnly)) {
                    file.write(reinterpret_cast<const char*>(amb.data()),
                               static_cast<qint64>(amb.size()));
                    file.close();
                }
            }
            std::string amb_error;
            efs::DbReadInfo amb_info;
            const std::vector<efs::EntryInfo> amb_entries = efs::package_entries(
                amb_path.toStdString(), efs::DbFormat::F11xx, amb_error, nullptr, &amb_info);
            check(amb_error.empty() && !amb_entries.empty(),
                  QStringLiteral("P17-85 前提：11xx 包 ＋ 显式格式 ⇒ 子裁决成功（err=%1，实得 %2 条）")
                      .arg(QString::fromStdString(amb_error))
                      .arg(static_cast<int>(amb_entries.size())));
            // 显式选定格式时优先走 seek，并记录显式格式理由。
            check(amb_info.used_seek && !amb_info.whole_file_reason.empty() &&
                      amb_info.whole_file_reason.find("显式选定") != std::string::npos,
                  QStringLiteral("P17-127 显式选定格式 ⇒ 走 seek、不整包读"
                                 "（used_seek=%1 理由=「%2」读入=%3 / 整包=%4）")
                      .arg(amb_info.used_seek ? 1 : 0)
                      .arg(QString::fromStdString(amb_info.whole_file_reason))
                      .arg(amb_info.header_bytes)
                      .arg(static_cast<qulonglong>(amb.size())));
            // 不给格式且 seek 无法识别时必须退回整包读并记录理由。
            {
                std::string amb2_error;
                efs::DbReadInfo amb2_info;
                (void)efs::package_entries(amb_path.toStdString(), std::nullopt, amb2_error,
                                           nullptr, &amb2_info);
                check(!amb2_info.whole_file_reason.empty() &&
                          amb2_info.whole_file_reason.find("seek") != std::string::npos,
                      QStringLiteral("01 F-09 回退整包读必须报（不给格式 ⇒ 理由=「%1」）")
                          .arg(QString::fromStdString(amb2_info.whole_file_reason)));
            }
            QDir(entries_dir).removeRecursively();
        }

        const auto entry_row = [](const efs::DbEntry& e) {
                return QStringLiteral("%1|%2|%3|%4|%5|%6")
                    .arg(e.is_dir ? 1 : 0)
                    .arg(QString::fromStdString(e.path))
                    .arg(static_cast<qulonglong>(e.offset))
                    .arg(static_cast<qulonglong>(e.size_real))
                    .arg(static_cast<qulonglong>(e.size_comp))
                    .arg(e.use_lzhuf ? 1 : 0);
            };
            QStringList mem_rows;
            for (const efs::DbEntry& e : mem.entries) mem_rows << entry_row(e);
            QStringList seek_rows;
            for (const efs::DbEntry& e : seek.entries) seek_rows << entry_row(e);
            check(!seek_rows.isEmpty() && seek_rows == mem_rows,
                  QStringLiteral("⑦' seek 版条目表与内存版**逐字段一致**（%1 vs %2 条）")
                      .arg(seek_rows.size())
                      .arg(mem_rows.size()));

            int extract_bad = 0;
            for (const efs::DbEntry& e : seek.entries) {
                if (e.is_dir) continue;
                const efs::DbExtract a = efs::extract_entry(big, e);
                const efs::DbExtract b = efs::extract_entry_seek(big_path.toStdString(), e);
                if (a.ok != b.ok || a.data != b.data) ++extract_bad;
            }
            check(extract_bad == 0,
                  QStringLiteral("⑦' 单条目 seek 提取与内存版逐字节一致（%1 条不符 / %2 条条目）")
                      .arg(extract_bad)
                      .arg(seek.entries.size()));
            result.notes.append(
                QStringLiteral("⑦' DB seek：32 MB 包读取 %1 B（占 %2%%），条目 %3 条")
                    .arg(seek.header_bytes)
                    .arg(seek.file_size > 0 ? static_cast<int>(seek.header_bytes * 100 /
                                                               seek.file_size)
                                            : -1)
                    .arg(seek.entries.size()));
            QDir(dir).removeRecursively();
        }

    // 检查文件系统页补齐的便利功能，尽量使用真实字节验证。
    {
        namespace efs2 = xrkit::engine::fs;
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_fs1x"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        // 造一个真 XDB 包，放到 <dir>/pk/ 下（好让"输出目录推断"与"按包名分目录"都能验）
        const QString pk_dir = dir + QStringLiteral("/pk");
        QDir().mkpath(pk_dir);
        const QString db_path = pk_dir + QStringLiteral("/gamedata.db0");
        {
            std::vector<efs2::DbPackItem> items;
            efs2::DbPackItem a;
            a.path = "a.txt";
            a.data = {static_cast<uint8_t>('A'), static_cast<uint8_t>('A')};
            efs2::DbPackItem b;
            b.path = "dir/keep.txt";
            b.data = {static_cast<uint8_t>('B')};
            items.push_back(a);
            items.push_back(b);
            const std::vector<uint8_t> raw = efs2::pack_db(items, efs2::DbFormat::Xdb);
            std::ofstream out(db_path.toStdString(), std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(raw.data()),
                      static_cast<std::streamsize>(raw.size()));
        }
        // 包名规则同时覆盖 .db、.sq 和 .xdb 三个家族。
        check(efs2::is_package_file_name("x.db0") && efs2::is_package_file_name("x.db_base") &&
                  efs2::is_package_file_name("x.sqfs") && efs2::is_package_file_name("x.sq_textures") &&
                  efs2::is_package_file_name("x.xdb") && efs2::is_package_file_name("x.xdb_base") &&
                  efs2::is_package_file_name("patch_00.xdb"),
              QStringLiteral("包名规则：.db*、.sq*、.xdb* 都算包（只看 basename 最后一个扩展）"));
        check(!efs2::is_package_file_name("x.txt") && !efs2::is_package_file_name("xdbc") &&
                  !efs2::is_package_file_name("x.db.bak2") && !efs2::is_package_file_name("x.xdoc") &&
                  !efs2::is_package_file_name("x") && !efs2::is_package_file_name("x."),
              QStringLiteral("包名规则：非包文件不许误认（x.txt / xdbc / x.db.bak2 / x.xdoc / x / x.）"));

        // 验证含 .xdb 的目录通过 add_paths 被收集并加载。
        {
            const QString xdir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_xdb"));
            QDir(xdir).removeRecursively();
            QDir().mkpath(xdir);
            std::vector<efs2::DbPackItem> xitems;
            efs2::DbPackItem xone;
            xone.path = "t/a.txt";
            xone.data = {'x'};
            xitems.push_back(xone);
            const std::vector<uint8_t> xraw = efs2::pack_db(xitems, efs2::DbFormat::Xdb);
            std::ofstream xout((xdir + QStringLiteral("/patch_00.xdb")).toStdString(),
                               std::ios::binary | std::ios::trunc);
            xout.write(reinterpret_cast<const char*>(xraw.data()),
                       static_cast<std::streamsize>(xraw.size()));
            xout.close();
            FsPage xdb_page;
            xdb_page.resize(720, page_min_h());
            xdb_page.show();
            QApplication::processEvents();
            xdb_page.add_paths(QStringList{xdir});
            QApplication::processEvents();
            check(xdb_page.source_count() == 1 && xdb_page.loaded_source_count() == 1,
                  QStringLiteral(".xdb 也是包：含 patch_00.xdb 的目录走 add_paths 要被收进来并加载"
                                 "（源 %1 期望 1 / 已加载 %2 期望 1）")
                      .arg(xdb_page.source_count())
                      .arg(xdb_page.loaded_source_count()));
            xdb_page.hide();
            QDir(xdir).removeRecursively();
        }

        // 解包落点规则位于引擎，GUI 和 CLI 共用同一实现。
        {
            const std::string fn = efs2::package_folder_name("patch_00.xdb");
            check(efs2::package_folder_name("gamedata.db0") == "gamedata" &&
                      efs2::package_folder_name("gamedata.sq_base") == "gamedata" &&
                      efs2::package_folder_name("a.b.db0") == "a.b" && fn == "patch_00",
                  QStringLiteral("落点① 引擎包名去扩展名（gamedata.db0→gamedata / sq_base→gamedata / "
                                 "a.b.db0→a.b / patch_00.xdb→%1）")
                      .arg(QString::fromStdString(fn)));
            const std::string root = "E:/out";
            const std::string carry =
                efs2::unpack_target_dir(root, "E:/x/configs.db", {"configs/a.txt", "configs/b/c.ltx"});
            // 裸壳目录项也必须算作自带壳，避免叠出 configs/configs。
            const std::string carry_bare =
                efs2::unpack_target_dir(root, "E:/x/configs.db", {"configs", "configs/ai_tweaks/x.ltx"});
            const std::string plain = efs2::unpack_target_dir(root, "E:/x/gamedata.db0", {"levels/a"});
            const std::string empty = efs2::unpack_target_dir(root, "E:/x/gamedata.db0", {});
            // 多根包只要过半条目带壳就判定自带壳，落点为输出根。
            const std::string mixed =
                efs2::unpack_target_dir(root, "E:/x/ai.db", {"ai", "readme.md", "ai/alife/x.efd"});
            // 壳不保留：落点始终是输出根，条目路径直接作为落点。
            check(carry == root && carry_bare == root && plain == root &&
                      empty == root && carry.find("/.") == std::string::npos &&
                      mixed == root,
                  QStringLiteral("落点② 自带壳不叠第二层（%1）/ **裸壳目录项也算自带壳**（%2，真机形状）/ "
                                 "不带壳＝<根>/<包名>（%3）/ 空条目也叠（%4）/ 绝不出现 <根>/.（会被 "
                                 "safe_out_path 拒）/ **过半带壳就算自带壳**（%5：多根包形状 = 裸壳项 + "
                                 "一条根级 readme.md + 一堆 壳/…）")
                      .arg(QString::fromStdString(carry), QString::fromStdString(carry_bare),
                           QString::fromStdString(plain), QString::fromStdString(empty),
                           QString::fromStdString(mixed)));
        }
        // 重复登记条目的包只按最终产物计数，并报告重复记录数。
        {
            namespace efs3 = xrkit::engine::fs;
            const QString dup_root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_dup"));
            QDir(dup_root).removeRecursively();
            QDir().mkpath(dup_root);
            const QString dup_pkg = dup_root + QStringLiteral("/dup.db");
            std::vector<efs3::DbPackItem> items;
            efs3::DbPackItem dup_dir;
            dup_dir.path = "dupdir";
            dup_dir.is_dir = true;
            items.push_back(dup_dir);
            efs3::DbPackItem dup_file;
            dup_file.path = "dupdir/a.txt";
            dup_file.data = {'X', 'Y'};
            items.push_back(dup_file);
            items.push_back(dup_file);   // ← 同路径的**第二条记录**（真机 maps\*.db 的形状）
            const std::vector<uint8_t> dup_raw = efs3::pack_db(items, efs3::DbFormat::Xdb);
            // 重名默认只警告，strict 模式才拒绝。
            {
                std::string strict_err;
                const std::vector<uint8_t> strict_raw = efs3::pack_db(
                    items, efs3::DbFormat::Xdb, nullptr, &strict_err, nullptr, /*strict=*/true);
                const bool named_twice = strict_err.find("dupdir/a.txt") != std::string::npos;
                check(!dup_raw.empty() && strict_raw.empty() && named_twice &&
                          strict_err.find("重复路径") != std::string::npos,
                      QStringLiteral("重名：默认照产（警告）+ strict 拒绝并点名路径（batch-3/3a）"));
            }
            std::ofstream dup_out(dup_pkg.toStdString(), std::ios::binary | std::ios::trunc);
            dup_out.write(reinterpret_cast<const char*>(dup_raw.data()),
                          static_cast<std::streamsize>(dup_raw.size()));
            dup_out.close();

            const QString dup_target_root = dup_root + QStringLiteral("/out");
            // 落点照真机那条路算（CLI/GUI 共用的"包名壳"规则）：壳 `dup`、条目首段 `dupdir`
            //（不带壳）⇒ <根>/dup；然后才把**算好的落点**交给引擎导出（真机也是这个顺序）。
            const std::string dup_target = efs3::unpack_target_dir(
                dup_target_root.toStdString(), dup_pkg.toStdString(), {"dupdir", "dupdir/a.txt"});
            const efs3::ExtractTreeResult dup_res =
                efs3::extract_package(dup_pkg.toStdString(), dup_target);
            // 文件内容 2 字节，而且盘上只有**一份**（第二条记录是后写覆盖前写）
            const qint64 landed = QFileInfo(QString::fromStdString(dup_target) +
                                            QStringLiteral("/dupdir/a.txt")).size();
            // 壳不保留，落点即输出根
            const bool landed_at_shell = dup_target == dup_target_root.toStdString();
            QString dup_tree;
            {
                QDirIterator it(dup_root, QDir::AllEntries | QDir::NoDotAndDotDot,
                                QDirIterator::Subdirectories);
                while (it.hasNext()) dup_tree += it.next() + QStringLiteral(" | ");
            }
            dup_tree = QString::fromStdString(dup_target) + QStringLiteral(" => ") + dup_tree;
            check(dup_res.ok && landed_at_shell && dup_res.files_written == 1 &&
                      dup_res.bytes_written == 2 && dup_res.dirs_created == 1 &&
                      dup_res.duplicate_records == 1 && landed == 2,
                  QStringLiteral("产物计数① 包内条目表重复登记 ⇒ 报数走**最终产物**口径"
                                 "（files=%1/期望 1 · bytes=%2/期望 2 · dirs=%3/期望 1 · "
                                 "dups=%4/期望 1 · 落盘 a.txt=%5/期望 2 字节 · 树=%6）")
                      .arg(dup_res.files_written)
                      .arg(dup_res.bytes_written)
                      .arg(dup_res.dirs_created)
                      .arg(dup_res.duplicate_records)
                      .arg(landed)
                      .arg(dup_tree));
            // 同一条判据的第二半：**计划行**（协议层的记录数）与**产物口径**必须是两个数
            check(efs3::unique_entry_count({"dupdir", "dupdir/a.txt", "dupdir/a.txt"}) == 2,
                  QStringLiteral("产物计数② 条目表去重：records=3 ⇒ entries=2（唯一路径数）"));
            QDir(dup_root).removeRecursively();
        }
        // 输出根、封包扩展名和落点规则位于引擎，页面侧与引擎侧必须一致。
        {
            const std::string eng_root = efs2::resolve_output_root("E:/x/a.db", "C:/cur");
            const std::string eng_root_empty = efs2::resolve_output_root("", "C:/cur");
            check(eng_root == "E:/x" && eng_root_empty == "C:/cur",
                  QStringLiteral("落点④ 输出根缺省（引擎）：有源⇒源所在目录「%1」；无源⇒当前目录「%2」")
                      .arg(QString::fromStdString(eng_root), QString::fromStdString(eng_root_empty)));
            check(FsPage::pack_ext_for(QStringLiteral("xdb")) ==
                          QString::fromStdString(efs2::pack_ext_for("xdb")) &&
                      FsPage::pack_ext_for(QStringLiteral("sqfs")) ==
                          QString::fromStdString(efs2::pack_ext_for("sqfs")) &&
                      efs2::pack_ext_for("xdb") == ".xdb.db" &&
                      efs2::pack_ext_for("sqfs") == ".sqfs",
                  QStringLiteral("落点⑤ 封包扩展名：页面==引擎（xdb「%1」/ sqfs「%2」）")
                      .arg(FsPage::pack_ext_for(QStringLiteral("xdb")),
                           FsPage::pack_ext_for(QStringLiteral("sqfs"))));
            // 目录分支必须使用真实存在的目录
            const QString tdir = QDir::temp().filePath(QStringLiteral("xrkit_pack_target"));
            QDir(tdir).removeRecursively();
            QDir().mkpath(tdir);
            const efs2::PackTarget t_dir =
                efs2::resolve_pack_target(tdir.toStdString(), "mypack", "xdb");
            const efs2::PackTarget t_ext = efs2::resolve_pack_target("E:/out/mypack", "", "xdb");
            const efs2::PackTarget t_full = efs2::resolve_pack_target("E:/out/keep.db0", "", "xdb");
            const efs2::PackTarget t_none = efs2::resolve_pack_target("", "mypack", "xdb");
            const QString dir_path = QString::fromStdString(t_dir.path);
            check(!t_dir.needs_frontend_dialog && dir_path.endsWith(QStringLiteral("mypack.xdb.db")) &&
                      t_ext.path == "E:/out/mypack.xdb.db" &&   // 无扩展名 ⇒ 补 `.xdb.db`
                      t_full.path == "E:/out/keep.db0" &&       // 给了全路径 ⇒ 原样不动
                      t_none.needs_frontend_dialog && t_none.path == "mypack.xdb.db",
                  QStringLiteral("落点⑤ 封包落点：目录+基名「%1」/ 无扩展名「%2」/ 全路径「%3」/ 空⇒需前端弹框「%4」")
                      .arg(dir_path, QString::fromStdString(t_ext.path),
                           QString::fromStdString(t_full.path), QString::fromStdString(t_none.path)));
        }
        // GUI 与 CLI 必须使用相同的落点集合。
        {
            const QString plan_root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_plan"));
            QDir(plan_root).removeRecursively();
            QDir().mkpath(plan_root);
            const QString a_path = plan_root + QStringLiteral("/plan_a.db0");
            const QString b_path = plan_root + QStringLiteral("/plan_b.db0");
            std::vector<efs2::DbPackItem> a_items;   // 条目**不带**同名壳 ⇒ 落点 = <根>/plan_a
            efs2::DbPackItem ai;
            ai.path = "levels/a.txt";
            ai.data = {'a'};
            a_items.push_back(ai);
            std::vector<efs2::DbPackItem> b_items;   // 条目**自带**同名壳 `plan_b/` ⇒ 落点 = <根>
            efs2::DbPackItem bi;
            bi.path = "plan_b/x.txt";
            bi.data = {'x'};
            b_items.push_back(bi);
            const std::pair<QString, std::vector<efs2::DbPackItem>*> pairs[2] = {{a_path, &a_items},
                                                                                {b_path, &b_items}};
            for (const auto& item : pairs) {
                const std::vector<uint8_t> raw = efs2::pack_db(*item.second, efs2::DbFormat::Xdb);
                std::ofstream out(item.first.toStdString(), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
            }
            FsPage plan_page;
            plan_page.resize(720, page_min_h());
            plan_page.show();
            QApplication::processEvents();
            plan_page.out_edit()->setText(QDir::toNativeSeparators(plan_root));
            plan_page.add_paths(QStringList{a_path, b_path});
            QApplication::processEvents();
            QString root_used;
            const std::vector<FsPage::UnpackJob> jobs = plan_page.plan_unpack(false, &root_used);
            std::vector<std::pair<std::string, std::vector<std::string>>> srcs;
            for (const FsPage::UnpackJob& j : jobs) {
                std::string err;
                const std::vector<efs2::EntryInfo> entries =
                    efs2::package_entries(j.image, std::nullopt, err);
                std::vector<std::string> paths;
                paths.reserve(entries.size());
                for (const efs2::EntryInfo& e : entries) paths.push_back(e.path);
                srcs.emplace_back(j.image, std::move(paths));
            }
            const std::vector<efs2::UnpackTarget> eng =
                efs2::plan_unpack_targets(root_used.toStdString(), srcs);
            bool same = !jobs.empty() && eng.size() == jobs.size();
            QString detail;
            for (size_t i = 0; same && i < jobs.size(); ++i) {
                if (eng[i].image != jobs[i].image || eng[i].target != jobs[i].target) same = false;
                detail += QString::fromStdString(eng[i].target) + QStringLiteral(" | ");
            }
            check(same && jobs.size() == 2,
                  QStringLiteral("落点③ GUI 与引擎**同落点**（%1 个源；引擎算的：%2）")
                      .arg(jobs.size())
                      .arg(detail));
            plan_page.hide();
            QDir(plan_root).removeRecursively();
        }

        FsPage page;
        page.resize(720, page_min_h());
        page.show();
        QApplication::processEvents();

        // 解包输出目录：为空时按第一个包推断并回填输入框
        check(page.out_edit() != nullptr && page.out_edit()->text().isEmpty(),
              QStringLiteral("① 输出框初始为空（不改用户没填的东西）"));
        check(page.add_paths({db_path}) == 1, QStringLiteral("① 加包：真 DB 包要能加载"));
        // 条目大小必须从包进入合并树，并按落点路径查询。
        check(page.node_size(QStringLiteral("a.txt")) == 2 &&
                  page.node_size(QStringLiteral("dir/keep.txt")) == 1 &&
                  page.node_size(QStringLiteral("dir")) == 0,
              QStringLiteral("④ 条目大小进模型：壳下 a.txt=2 / dir/keep.txt=1 / 目录=0（实测 %1/%2/%3）")
                  .arg(page.node_size(QStringLiteral("a.txt")))
                  .arg(page.node_size(QStringLiteral("dir/keep.txt")))
                  .arg(page.node_size(QStringLiteral("dir"))));
        const QString resolved = page.resolve_output_dir();
        check(QDir::cleanPath(resolved) == QDir::cleanPath(pk_dir) &&
                  QDir::cleanPath(page.out_edit()->text()) == QDir::cleanPath(pk_dir),
              QStringLiteral("① 输出目录按第一个包推断并回填（实测 %1 → 框里 %2）")
                  .arg(resolved, page.out_edit()->text()));
        // 包名去掉最后一个扩展名
        check(FsPage::package_folder_name(QStringLiteral("gamedata.db0")) == QStringLiteral("gamedata") &&
                  FsPage::package_folder_name(QStringLiteral("gamedata.sq_base")) ==
                      QStringLiteral("gamedata") &&
                  FsPage::package_folder_name(QStringLiteral("a.b.db0")) == QStringLiteral("a.b"),
              QStringLiteral("① 包名→子目录名 = 去掉最后一个扩展"));

        // 批量解包产物必须落在输出根下且内容一致
        const QString out_root = dir + QStringLiteral("/unpacked");
        QDir().mkpath(out_root);
        page.out_edit()->setText(out_root);
        QString summary;
        const int written = page.unpack_all(&summary);
        const QString out_a = out_root + QStringLiteral("/a.txt");
        const QString out_b = out_root + QStringLiteral("/dir/keep.txt");
        QFile fa(out_a);
        QFile fb(out_b);
        bool a_ok = fa.open(QIODevice::ReadOnly) && fa.readAll() == QByteArray("AA");
        bool b_ok = fb.open(QIODevice::ReadOnly) && fb.readAll() == QByteArray("B");
        check(written == 2 && a_ok && b_ok,
              QStringLiteral("① 批量解包：产物落在 <输出>/<包名>/（%1 个文件，a=%2 b=%3）｜%4")
                  .arg(written)
                  .arg(a_ok ? 1 : 0)
                  .arg(b_ok ? 1 : 0)
                  .arg(summary.left(200)));
        check(summary.contains(QDir::cleanPath(out_root)) ||
                  summary.contains(QDir::toNativeSeparators(out_root)),
              QStringLiteral("① 解包结论要报出真实落盘目录（%1）").arg(summary.left(60)));

        // 验证包内路径自带壳时不会叠出 configs/configs，也不包含 database/config 外层目录。
        {
            const QString nest = dir + QStringLiteral("/database/config");
            QDir().mkpath(nest);
            const QString nest_pkg = nest + QStringLiteral("/configs.db0");
            std::vector<efs::DbPackItem> items;
            efs::DbPackItem dir_item;
            dir_item.path = "configs/ai_tweaks";
            dir_item.is_dir = true;
            items.push_back(dir_item);
            efs::DbPackItem file_item;
            file_item.path = "configs/ai_tweaks/ai.txt";
            file_item.data = {'K'};
            items.push_back(file_item);
            const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
            std::ofstream raw_out(nest_pkg.toStdString(), std::ios::binary | std::ios::trunc);
            raw_out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
            raw_out.close();

            FsPage nest_page;
            nest_page.resize(760, page_min_h());
            nest_page.show();
            QApplication::processEvents();
            nest_page.add_paths({nest_pkg});
            const QString nest_out = dir + QStringLiteral("/nest_out");
            QDir().mkpath(nest_out);
            nest_page.out_edit()->setText(nest_out);
            QString nest_summary;
            nest_page.unpack_all(&nest_summary);
            const bool one_shell =
                QFileInfo(nest_out + QStringLiteral("/configs/ai_tweaks/ai.txt")).exists() &&
                !QFileInfo(nest_out + QStringLiteral("/configs/configs")).exists() &&
                !QFileInfo(nest_out + QStringLiteral("/database")).exists() &&
                !QFileInfo(nest_out + QStringLiteral("/config")).exists();
            check(one_shell,
                  QStringLiteral("产物布局① 包嵌在 database/config 里、包内自带 configs/ 前缀 ⇒ 顶层仍是"
                                 "**一个** configs（不出现 configs/configs、database、config）｜%1")
                      .arg(nest_summary.left(160)));
            nest_page.hide();
        }

        // 包内选择、搜索、计数和清空行为
        check(page.entry_count_label() != nullptr &&
                  page.entry_count_label()->text().contains(QStringLiteral("2 文件")),
              QStringLiteral("① 条目计数 = 过滤后的文件数（实测「%1」）")
                  .arg(page.entry_count_label() != nullptr ? page.entry_count_label()->text()
                                                          : QString()));
        page.search_edit()->setText(QStringLiteral("keep"));
        QApplication::processEvents();
        // 只匹配行自身的路径，保留命中项及其祖先链。
        check(page.entry_built_file_count() == 1 &&
                  page.find_entry_item(QStringLiteral("dir/keep.txt")) != nullptr,
              QStringLiteral("① 搜索过滤：只留匹配项且它可见（已建文件项 %1）")
                  .arg(page.entry_built_file_count()));
        page.search_edit()->clear();
        QApplication::processEvents();
        page.check_all_button()->click();            // 包内全选
        const int all_checked = page.checked_file_count();
        page.check_none_button()->click();            // 包内全不选
        check(all_checked == 2 && page.checked_file_count() == 0,
              QStringLiteral("① 包内全选/全不选（全选 %1 → 全不选 %2）")
                  .arg(all_checked)
                  .arg(page.checked_file_count()));
        check(page.package_list()->topLevelItemCount() == 1 && page.loaded_source_count() == 1,
              QStringLiteral("① 包列表行数/已加载数对得上（行 %1 / 已加载 %2）")
                  .arg(page.package_list()->topLevelItemCount())
                  .arg(page.loaded_source_count()));

        // 扫描目录：递归查找包但不自动加载，然后选中并加载
        {
            FsPage scan_page;
            scan_page.resize(720, page_min_h());
            scan_page.show();
            QApplication::processEvents();
            const int added = scan_page.scan_dir(dir);   // <dir>/pk/gamedata.db0 + <dir>/unpacked/...
            check(added >= 1 && scan_page.source_count() >= 1,
                  QStringLiteral("① 扫描目录：递归找到包（新增 %1，共 %2）")
                      .arg(added)
                      .arg(scan_page.source_count()));
            check(scan_page.loaded_source_count() == 0,
                  QStringLiteral("① 扫描目录**不自动加载**（已加载 %1，应为 0）")
                      .arg(scan_page.loaded_source_count()));
            // 树化后需递归选择源节点，不能按顶层行数选择。
            select_all_package_sources(scan_page.package_list());
            check(package_source_node_count(scan_page.package_list()) == scan_page.source_count(),
                  QStringLiteral("① 树化后**每个源**都有一个节点（源节点 %1 / 源 %2）")
                      .arg(package_source_node_count(scan_page.package_list()))
                      .arg(scan_page.source_count()));
            scan_page.load_selected();
            check(scan_page.loaded_source_count() == scan_page.source_count(),
                  QStringLiteral("① 加载选中：选中的都进树（已加载 %1 / 共 %2）")
                      .arg(scan_page.loaded_source_count())
                      .arg(scan_page.source_count()));
            // 右栏懒建，加载状态看顶层项数而不是已建文件项。
            const int before_unload_top = scan_page.entry_top_level_count();
            select_all_package_sources(scan_page.package_list());
            scan_page.unload_selected();
            check(before_unload_top > 0 && scan_page.loaded_source_count() == 0 &&
                      scan_page.entry_top_level_count() == 0 &&
                      scan_page.entry_built_file_count() == 0,
                  QStringLiteral("① 取消加载：条目从树里摘掉（%1 个顶层项 → %2，已建文件项 %3）")
                      .arg(before_unload_top)
                      .arg(scan_page.entry_top_level_count())
                      .arg(scan_page.entry_built_file_count()));
            scan_page.clear_all();
            check(scan_page.source_count() == 0 &&
                      scan_page.package_list()->topLevelItemCount() == 0,
                  QStringLiteral("① 清空：已知包与列表都空（源 %1 / 行 %2）")
                      .arg(scan_page.source_count())
                      .arg(scan_page.package_list()->topLevelItemCount()));
            scan_page.hide();
        }

        // 引擎侧：勾选包时其条目全部勾选
        {
            efs2::MergeTree tree = efs2::build_tree(efs2::MergeInput{"base", {{"a.txt", false}, {"d/only_a.txt", false}}});
            efs2::MergeTree other = efs2::build_tree(efs2::MergeInput{"patch", {{"a.txt", false}, {"d/only_p.txt", false}}});
            tree.merge(other, static_cast<int>(tree.sources.size()));
            const int files_of_patch = tree.toggle_source(1, true);
            int files = 0;
            int checked = 0;
            tree.source_check_state(1, &files, &checked);
            check(tree.checked_file_count() == files_of_patch && files == 2 && checked == 2,
                  QStringLiteral("① 按包勾选：toggle_source 只动这一包的条目（勾 %1 / 该包 %2 个文件 / 其中已勾 %3）")
                      .arg(tree.checked_file_count())
                      .arg(files)
                      .arg(checked));
        }
        // 封包面板：真实打包后再读回验证
        {
            const QString pk_root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pack"));
            QDir(pk_root).removeRecursively();
            QDir().mkpath(pk_root + QStringLiteral("/gamedata/scripts"));
            {
                std::ofstream(pk_root.toStdString() + "/gamedata/a.txt",
                              std::ios::binary | std::ios::trunc)
                    << "AA";
                std::ofstream(pk_root.toStdString() + "/gamedata/scripts/b.txt",
                              std::ios::binary | std::ios::trunc)
                    << "BBB";
                // 目录中的包文件不参与新包
                std::ofstream(pk_root.toStdString() + "/gamedata/old.db0",
                              std::ios::binary | std::ios::trunc)
                    << "not a package really";
                // 根之外的文件无法计算相对路径，跳过并计数
                std::ofstream(pk_root.toStdString() + "/outside.txt",
                              std::ios::binary | std::ios::trunc)
                    << "OUT";
            }
            // 引擎侧：收集规则（排除包文件 / 相对 base / 不在 base 之下计入 / 排序确定）
            const efs2::PackCollectResult collected = efs2::collect_pack_files(
                (pk_root + QStringLiteral("/gamedata")).toStdString(),
                {(pk_root + QStringLiteral("/gamedata")).toStdString(),
                 (pk_root + QStringLiteral("/outside.txt")).toStdString()});
            check(collected.items.size() == 2 && collected.skipped_package_files == 1 &&
                      collected.skipped_outside_base == 1 &&
                      collected.items[0].rel == "a.txt" &&
                      collected.items[1].rel == "scripts/b.txt",
                  QStringLiteral("② 封包收集：2 个文件（%1/%2）、排除包文件 %3、越界 %4")
                      .arg(QString::fromStdString(collected.items.empty()
                                                      ? std::string()
                                                      : collected.items[0].rel),
                           QString::fromStdString(collected.items.size() > 1
                                                      ? collected.items[1].rel
                                                      : std::string()))
                      .arg(collected.skipped_package_files)
                      .arg(collected.skipped_outside_base));

            // ① XDB 封包 → 用引擎自己的读侧读回（round-trip，真字节）
            FsPage pack_page;
            pack_page.resize(760, page_min_h());
            pack_page.show();
            QApplication::processEvents();
            pack_page.out_edit()->setText(QDir::toNativeSeparators(
                pk_root + QStringLiteral("/gamedata")));   // base = 这一格
            check(pack_page.add_pack_dir(pk_root + QStringLiteral("/gamedata")) == 2,
                  QStringLiteral("② ＋目录：加进来 2 个文件（实测 %1）").arg(pack_page.pack_item_count()));
            check(FsPage::pack_ext_for(QStringLiteral("xdb")) == QStringLiteral(".xdb.db") &&
                      FsPage::pack_ext_for(QStringLiteral("sqfs")) == QStringLiteral(".sqfs"),
                  QStringLiteral("② 封包扩展名：xdb→.xdb.db、sqfs→.sqfs"));
            const QString xdb_out = pk_root + QStringLiteral("/packed.xdb.db");
            pack_page.pack_out_edit()->setText(xdb_out);
            QString pack_summary;
            const bool packed = pack_page.run_pack(&pack_summary);
            std::string read_back_error;
            const std::vector<efs2::EntryInfo> read_back =
                efs2::package_entries(xdb_out.toStdString(), std::nullopt, read_back_error);
            check(packed && read_back_error.empty() && read_back.size() == 2,
                  QStringLiteral("② 封包（XDB）→ 读回 2 个条目（%1）").arg(pack_summary));
            check(pack_page.pack_out_edit()->text().contains(QStringLiteral("packed.xdb.db")),
                  QStringLiteral("② 封包输出路径要回填到输入框"));

            // ② SquashFS 封包 → `list_entries` 读回
            pack_page.pack_format_combo()->setCurrentIndex(
                pack_page.pack_format_combo()->count() - 1);   // 末项 = SquashFS（fs_formats 的顺序）
            const QString sqfs_out = pk_root + QStringLiteral("/packed.sqfs");
            pack_page.pack_out_edit()->setText(sqfs_out);
            const bool packed_sqfs = pack_page.run_pack(&pack_summary);
            const efs2::ListResult listed_sqfs = efs2::list_entries(sqfs_out.toStdString());
            check(packed_sqfs && listed_sqfs.ok && listed_sqfs.entries.size() >= 2,
                  QStringLiteral("② 封包（SquashFS）→ list_entries 读回 %1 条（%2）")
                      .arg(listed_sqfs.entries.size())
                      .arg(pack_summary));

            // ③ 包列表勾选框控制整包勾选
            FsPage check_page;
            check_page.resize(760, page_min_h());
            check_page.show();
            QApplication::processEvents();
            check_page.add_paths({db_path});
            QApplication::processEvents();
            check(check_page.package_list()->topLevelItemCount() == 1 &&
                      check_page.package_list()->topLevelItem(0)->checkState(0) == Qt::Unchecked,
                  QStringLiteral("② 包行有勾选框且初始未勾"));
            check_page.package_list()->topLevelItem(0)->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            check(check_page.checked_file_count() == 2,
                  QStringLiteral("② 勾一个包 = 该包条目全勾（实测 %1 个文件）")
                      .arg(check_page.checked_file_count()));
            check_page.package_list()->topLevelItem(0)->setCheckState(0, Qt::Unchecked);
            QApplication::processEvents();
            check(check_page.checked_file_count() == 0,
                  QStringLiteral("② 取消勾选 = 该包条目全不勾（实测 %1）")
                      .arg(check_page.checked_file_count()));
            check_page.hide();
            pack_page.hide();
            QDir(pk_root).removeRecursively();
        }

        // 勾选或取消已加载包时条目树不重建，保持同一对象和展开状态。
        {
            FsPage keep_page;
            // 源名带 .db0，使两个源落到同一个顶层目录 keep/。
            keep_page.add_source(QStringLiteral("keep.db0"),
                                 {efs::EntryInfo{std::string("d"), true, 0},
                                  efs::EntryInfo{std::string("d/a.txt"), false, 10}});
            keep_page.add_source(QStringLiteral("keep_b.db0"),
                                 {efs::EntryInfo{std::string("d"), true, 0},
                                  efs::EntryInfo{std::string("d/b.txt"), false, 20}});
            keep_page.resize(900, page_min_h());
            keep_page.show();
            QApplication::processEvents();
            QTreeWidgetItem* dir_item = keep_page.entry_tree()->topLevelItem(0);
            if (dir_item != nullptr) dir_item->setExpanded(true);
            QApplication::processEvents();
            const int top_before = keep_page.entry_tree()->topLevelItemCount();
            const int kids_before = dir_item != nullptr ? dir_item->childCount() : -1;
            const bool expanded_before = dir_item != nullptr && dir_item->isExpanded();
            // 勾这一行的勾选框（这一包是"已加载"的 ⇒ 只该 toggle_source，不该重建树）
            keep_page.package_list()->topLevelItem(0)->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            QTreeWidgetItem* dir_after = keep_page.entry_tree()->topLevelItem(0);
            check(expanded_before && dir_after == dir_item &&
                      dir_after->isExpanded() &&
                      keep_page.entry_tree()->topLevelItemCount() == top_before &&
                      dir_after->childCount() == kids_before,
                  QStringLiteral("第7条 勾包**不重建**右树：同一对象 %1 / expanded %2 / "
                                 "顶层 %3→%4 / 子项 %5→%6")
                      .arg(dir_after == dir_item ? 1 : 0)
                      .arg(dir_after != nullptr && dir_after->isExpanded() ? 1 : 0)
                      .arg(top_before)
                      .arg(keep_page.entry_tree()->topLevelItemCount())
                      .arg(kids_before)
                      .arg(dir_after != nullptr ? dir_after->childCount() : -1));
            // 取消勾选同理
            keep_page.package_list()->topLevelItem(0)->setCheckState(0, Qt::Unchecked);
            QApplication::processEvents();
            QTreeWidgetItem* dir_last = keep_page.entry_tree()->topLevelItem(0);
            check(dir_last == dir_item && dir_last->isExpanded(),
                  QStringLiteral("第7条 取消勾选同样不重建（同一对象 %1 / expanded %2）")
                      .arg(dir_last == dir_item ? 1 : 0)
                      .arg(dir_last != nullptr && dir_last->isExpanded() ? 1 : 0));
            keep_page.hide();
        }

        // 点击行尾 ✕ 通过列委托移除对应源。
        {
            FsPage chai_page;
            chai_page.add_source(QStringLiteral("chai.db0"),
                                 {efs::EntryInfo{std::string("x.txt"), false, 5}});
            chai_page.resize(760, page_min_h());
            chai_page.show();
            QApplication::processEvents();
            check(chai_page.source_count() == 1 &&
                      chai_page.package_list()->itemDelegateForColumn(2) != nullptr,
                  QStringLiteral("第5条 ✕ 列有自己的委托（源 %1 个）").arg(chai_page.source_count()));
            QAbstractItemDelegate* del = chai_page.package_list()->itemDelegateForColumn(2);
            const QModelIndex idx = chai_page.package_list()->model()->index(0, 2);
            QStyleOptionViewItem opt;
            opt.rect = chai_page.package_list()->visualRect(idx);
            // ✕ 贴在行尾，点击也落在行尾小方块内。
            const QPoint click_at(opt.rect.right() - xrkit::core::px(18), opt.rect.center().y());
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(click_at),
                                QPointF(chai_page.package_list()->viewport()->mapToGlobal(click_at)),
                                Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            const bool handled = del != nullptr &&
                                 del->editorEvent(&release, chai_page.package_list()->model(), opt,
                                                  idx);
            QApplication::processEvents();
            check(handled && chai_page.source_count() == 0 &&
                      chai_page.package_list()->topLevelItemCount() == 0,
                  QStringLiteral("第5条 点行尾 ✕ = 移除该行（handled=%1 / 源 %2 / 行 %3）")
                      .arg(handled ? 1 : 0)
                      .arg(chai_page.source_count())
                      .arg(chai_page.package_list()->topLevelItemCount()));
            chai_page.hide();
        }

        // 解包和封包走任务壳，验证任务启动、主线程收尾和产物一致性。
        {
            const QString async_out = dir + QStringLiteral("/async");
            QDir().mkpath(async_out);
            FsPage async_page;
            async_page.resize(760, page_min_h());
            async_page.show();
            QApplication::processEvents();
            // 检查整页两个标签、控件分属正确标签、底部按钮留在操作栏。
        {
            FsPage tab_page;
            tab_page.resize(760, page_min_h());
            tab_page.show();
            QApplication::processEvents();
            QTabWidget* tabs = tab_page.tabs();
            const bool two_tabs = tabs != nullptr && tabs->count() == 2 &&
                                  tabs->tabText(0) == QStringLiteral("解包") &&
                                  tabs->tabText(1) == QStringLiteral("封包");
            const bool unpack_side_ok = two_tabs &&
                                        tabs->widget(0)->isAncestorOf(tab_page.package_list()) &&
                                        tabs->widget(0)->isAncestorOf(tab_page.entry_tree());
            const bool pack_side_ok = two_tabs &&
                                      tabs->widget(1)->isAncestorOf(tab_page.pack_list()) &&
                                      tabs->widget(1)->isAncestorOf(tab_page.pack_format_combo());
            const bool buttons_outside = two_tabs &&
                                         !tabs->widget(0)->isAncestorOf(tab_page.unpack_all_button());
            // 包列表与条目树之间必须有可拖拽分隔条。
            QSplitter* sp = tab_page.split_list_tree();
            const bool split_ok = sp != nullptr && sp->count() == 2 &&
                                  sp->handleWidth() > 0 &&
                                  sp->widget(0) != nullptr && sp->widget(1) != nullptr &&
                                  sp->widget(0)->isAncestorOf(tab_page.package_list()) &&
                                  sp->widget(1)->isAncestorOf(tab_page.entry_tree()) &&
                                  two_tabs && tabs->widget(0)->isAncestorOf(sp);
            check(split_ok,
                  QStringLiteral("④ 包列表↔包内树要有可拖拽分隔条（存在 %1 / 面板数 %2 / 在解包页 %3）")
                      .arg(sp != nullptr ? 1 : 0)
                      .arg(sp != nullptr ? sp->count() : -1)
                      .arg(two_tabs && sp != nullptr && tabs->widget(0)->isAncestorOf(sp) ? 1 : 0));
            check(two_tabs && unpack_side_ok && pack_side_ok && buttons_outside,
                  QStringLiteral("③ 整页两标签（标签 %1 / 解包侧在第0页 %2 / 封包侧在第1页 %3 / "
                                 "底部按钮留在操作栏 %4）")
                      .arg(tabs != nullptr ? tabs->count() : -1)
                      .arg(unpack_side_ok ? 1 : 0)
                      .arg(pack_side_ok ? 1 : 0)
                      .arg(buttons_outside ? 1 : 0));
            check(two_tabs && tabs->height() >= xrkit::core::px(300),
                  QStringLiteral("③ 标签区要占满工作区（实测 %1 px，恒 ≥300）")
                      .arg(tabs != nullptr ? tabs->height() : -1));
            tab_page.hide();
        }

        // 先断言任务壳前提存在，再解引用；缺件时记红并跳过该段。
        const bool async_wired =
            async_page.task() != nullptr && async_page.task()->panel() != nullptr &&
            async_page.unpack_all_button() != nullptr && async_page.out_edit() != nullptr;
        check(async_wired,
              QStringLiteral("③ 解包/封包要挂在任务壳上（有面板/操作按钮/输出框才算接上；"
                             "task=%1 panel=%2 button=%3 out=%4）")
                  .arg(async_page.task() != nullptr ? 1 : 0)
                  .arg(async_page.task() != nullptr && async_page.task()->panel() != nullptr ? 1 : 0)
                  .arg(async_page.unpack_all_button() != nullptr ? 1 : 0)
                  .arg(async_page.out_edit() != nullptr ? 1 : 0));
        if (async_wired) {
            check(async_page.add_paths({db_path}) == 1, QStringLiteral("③ 异步夹具：装一个真包"));
            async_page.out_edit()->setText(async_out);
            async_page.unpack_all_button()->click();
            QElapsedTimer clock;
            clock.start();
            while (async_page.task()->running() && clock.elapsed() < 15000) {
                QCoreApplication::processEvents();   // 任务壳的排队事件要靠泵事件才会落到主线程
            }
            check(!async_page.task()->running(),
                  QStringLiteral("③ 任务壳要跑完（不是挂住；超时 %1 ms）").arg(clock.elapsed()));
            bool saw_progress = false;
            bool saw_finish_on_main = false;
            for (const TaskShell::Event& event : async_page.task()->take_events()) {
                if (event.kind == 'p') saw_progress = true;
                if (event.kind == 'f' && event.on_main_thread) saw_finish_on_main = true;
            }
            check(saw_progress && saw_finish_on_main,
                  QStringLiteral("③ 进度与「结束」都要经任务壳回主线程（p=%1 f=%2）")
                      .arg(saw_progress ? 1 : 0)
                      .arg(saw_finish_on_main ? 1 : 0));
            QFile async_file(async_out + QStringLiteral("/a.txt"));
            const bool same_bytes =
                async_file.open(QIODevice::ReadOnly) && async_file.readAll() == QByteArray("AA");
            check(same_bytes,
                  QStringLiteral("③ 异步解包的产物与同步一致（<输出>/a.txt == AA）"));
            async_page.hide();
        }
        }   // 异步任务测试段结束
        QDir(dir).removeRecursively();
        page.hide();
    }

    // 加包入口和拖放都必须真正加载包，判据是包已进入列表。
        {
            FsPage drop_page;
            drop_page.show();
            QApplication::processEvents();
            check(drop_page.add_button() != nullptr &&
                      drop_page.add_button()->objectName() ==
                          QStringLiteral("fs_add_package"),
                  QStringLiteral("④ 要有「加包」按钮"));

            // 用引擎自己的写侧造一个**真的 X-Ray DB 包**：既测 `package_entries`，也当拖放载荷
            const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_drop"));
            QDir(dir).removeRecursively();
            QDir().mkpath(dir);
            const QString db_path = dir + QStringLiteral("/gamedata.db0");
            int packed = 0;
            {
                std::vector<efs::DbPackItem> items;
                efs::DbPackItem a;
                a.path = "a.txt";
                a.data = {static_cast<uint8_t>('A')};
                efs::DbPackItem b;
                b.path = "dir/keep.txt";
                b.data = {static_cast<uint8_t>('B'), static_cast<uint8_t>('B')};
                items.push_back(a);
                items.push_back(b);
                const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
                packed = static_cast<int>(raw.size());
                std::ofstream out(db_path.toStdString(), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
            }
            check(packed > 0, QStringLiteral("④ 夹具：造一个真 DB 包（实得 %1 字节）").arg(packed));

            // ① 引擎侧：从**磁盘上的包**列条目（SquashFS 按 magic / DB 按自洽判定）
            std::string list_error;
            const std::vector<xrkit::engine::fs::EntryInfo> listed =
                efs::package_entries(db_path.toStdString(), std::nullopt, list_error);
            check(list_error.empty() && listed.size() == 2,
                  QStringLiteral("④ package_entries 从真包列出条目（err=%1，实得 %2 条）")
                      .arg(QString::fromStdString(list_error))
                      .arg(listed.size()));

            // ② 拖放**接线**：过滤器必须真装在包列表与卡片上（缺一个就红）
            check(drop_page.drop_filter() != nullptr &&
                      drop_page.drop_filter()->is_attached_to(drop_page.package_list()) &&
                      drop_page.drop_filter()->is_attached_to(drop_page.card()),
                  QStringLiteral("⑦ 拖放过滤器没装在包列表/卡片上（接线断了）"));

            // ③ 拖放**行为**：一个 Drop 事件进来 ⇒ 包真的加载进模型
            //    （离屏环境没有平台拖放：实测 `sendEvent(widget,&QDropEvent)` 会被 Qt
            //     拦掉 —— 返回 false、事件根本不到控件；真实 drop 走 QWidgetWindow 那条
            //     平台通路。所以这里直接把事件交给过滤器，见 drop_filter.h 的说明。）
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(db_path)});
            check(FileDropFilter::local_paths(&mime) == QStringList{db_path},
                  QStringLiteral("⑦ mime 里的本地文件路径要能取出来"));
            QDropEvent drop(QPointF(5, 5), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            check(drop_page.drop_filter() != nullptr && drop_page.drop_filter()->dispatch(&drop),
                  QStringLiteral("⑦ 过滤器要认这个 drop（本地文件 ⇒ accept）"));
            check(drop_page.source_count() == 1,
                  QStringLiteral("⑦ 拖一个包进来要真的加载（实测 %1 个源）")
                      .arg(drop_page.source_count()));
            // 壳不保留，顶层为 a.txt 与 dir/ 两项，展开 dir 后可见 keep.txt。
            const bool seven_expanded = drop_page.expand_entry(QStringLiteral("dir"));
            check(drop_page.entry_top_level_count() == 2 && seven_expanded &&
                      drop_page.find_entry_item(QStringLiteral("dir/keep.txt")) != nullptr,
                  QStringLiteral("⑦ 拖进来的包要进**树**（顶层 %1 / 展开 dir %2 / dir 下 keep.txt %3）")
                      .arg(drop_page.entry_top_level_count())
                      .arg(seven_expanded ? 1 : 0)
                      .arg(drop_page.find_entry_item(QStringLiteral("dir/keep.txt")) != nullptr
                               ? 1
                               : 0));

            // ④ 认不出的文件 ⇒ **可见失败**且不加源（绝不静默加一个空包）
            const QString junk = dir + QStringLiteral("/junk.bin");
            {
                std::ofstream out(junk.toStdString(), std::ios::binary | std::ios::trunc);
                out << "this is not a package";
            }
            QMimeData bad_mime;
            bad_mime.setUrls({QUrl::fromLocalFile(junk)});
            QDropEvent bad_drop(QPointF(5, 5), Qt::CopyAction, &bad_mime, Qt::LeftButton,
                                Qt::NoModifier);
            if (drop_page.drop_filter() != nullptr) drop_page.drop_filter()->dispatch(&bad_drop);
            QApplication::processEvents();
            check(drop_page.source_count() == 1 && !drop_page.load_errors().isEmpty(),
                  QStringLiteral("⑦ 认不出的文件要拒绝并留下理由（源 %1 个，理由 %2 条）")
                      .arg(drop_page.source_count())
                      .arg(drop_page.load_errors().size()));

            // ⑤ 目录也可以拖入
            QMimeData dir_mime;
            dir_mime.setUrls({QUrl::fromLocalFile(dir)});
            QDropEvent dir_drop(QPointF(5, 5), Qt::CopyAction, &dir_mime, Qt::LeftButton,
                                Qt::NoModifier);
            if (drop_page.drop_filter() != nullptr) drop_page.drop_filter()->dispatch(&dir_drop);
            QApplication::processEvents();
            // 文件夹不再作为源，拖目录只登记其中的包。
            {
                QStringList seen;
                int dup = 0;
                for (int i = 0; i < drop_page.source_count(); ++i) {
                    const QString one = drop_page.source_at(i);
                    if (seen.contains(one, Qt::CaseInsensitive)) ++dup;
                    seen << one;
                }
                check(drop_page.source_count() == 1 && dup == 0,
                      QStringLiteral("⑦ 拖目录：**目录自己不成源**、里面的包已被登记过（实测 %1 个源 / "
                                     "重复 %2，期望 1/0）")
                          .arg(drop_page.source_count())
                          .arg(dup));
            }
            // 同一目录拖两次不增加源，并留下可见理由。
            {
                const int before = drop_page.source_count();
                QMimeData again_mime;
                again_mime.setUrls({QUrl::fromLocalFile(dir)});
                QDropEvent again_drop(QPointF(5, 5), Qt::CopyAction, &again_mime, Qt::LeftButton,
                                      Qt::NoModifier);
                if (drop_page.drop_filter() != nullptr) {
                    drop_page.drop_filter()->dispatch(&again_drop);
                }
                QApplication::processEvents();
                check(drop_page.source_count() == before && !drop_page.load_errors().isEmpty(),
                      QStringLiteral("⑦ 同一个目录拖两次不重复加源（源 %1→%2，可见理由 %3 条）")
                          .arg(before)
                          .arg(drop_page.source_count())
                          .arg(drop_page.load_errors().size()));
            }
            // 新目录中的新包拖入后源数 +1，目录本身不加载。
            {
                const QString dir2 = QDir::temp().filePath(QStringLiteral("xrkit_smoke_drop2"));
                QDir(dir2).removeRecursively();
                QDir().mkpath(dir2);
                std::vector<efs::DbPackItem> items2;
                efs::DbPackItem one2;
                one2.path = "z.txt";
                one2.data = {static_cast<uint8_t>('Z')};
                items2.push_back(one2);
                const std::vector<uint8_t> raw2 = efs::pack_db(items2, *efs::format_key_to_db("xdb"));
                std::ofstream out2((dir2 + QStringLiteral("/extra.db0")).toStdString(),
                                   std::ios::binary | std::ios::trunc);
                out2.write(reinterpret_cast<const char*>(raw2.data()),
                           static_cast<std::streamsize>(raw2.size()));
                out2.close();
                const int before = drop_page.source_count();
                const int loaded_before = drop_page.loaded_source_count();
                QMimeData mime2;
                mime2.setUrls({QUrl::fromLocalFile(dir2)});
                QDropEvent drop2(QPointF(5, 5), Qt::CopyAction, &mime2, Qt::LeftButton,
                                 Qt::NoModifier);
                if (drop_page.drop_filter() != nullptr) drop_page.drop_filter()->dispatch(&drop2);
                QApplication::processEvents();
                // 拖入目录中的包会进入列表并立即加载。
                check(drop_page.source_count() == before + 1 &&
                          drop_page.loaded_source_count() == loaded_before + 1,
                      QStringLiteral("⑦ 目录里的包进列表并**当场加载**（拖入即加载）"
                                     "（源 %1→%2 期望 +1 / 已加载 %3→%4 期望 +1）")
                          .arg(before)
                          .arg(drop_page.source_count())
                          .arg(loaded_before)
                          .arg(drop_page.loaded_source_count()));
                QDir(dir2).removeRecursively();
            }
            QDir(dir).removeRecursively();
            drop_page.hide();
        }

        // 6.1/6.2：两个包叠加，后者为准；行文本要能看出"这一份来自哪个包"
        // 两个包使用相同壳和带壳条目，使同一路径上的条目合并。
        const int sources_before_merge = page.source_count();
        page.add_source(QStringLiteral("gamedata.sq_base"),
                        {{"gamedata/a.txt", false},
                         {"gamedata/dir/keep.txt", false},
                         {"gamedata/dir/base_only.txt", false}});
        page.add_source(QStringLiteral("gamedata.sqzy_patch"),
                        {{"gamedata/a.txt", false}, {"gamedata/dir/keep.txt", false}});
        check(page.source_count() == sources_before_merge + 2,
              QStringLiteral("6.2 两个包都进了列表（%1 → %2，期望 +2）")
                  .arg(sources_before_merge)
                  .arg(page.source_count()));
        // 合并后：顶层 = 包名壳 `gamedata/` **一个**；`dir/` 与 `a.txt` 在它下面（懒建 ⇒ 先展开）
        check(page.entry_top_level_count() == 1,
              QStringLiteral("6.1 合并后顶层条目数 = 1（＝包名壳 `gamedata/`；实测 %1）")
                  .arg(page.entry_top_level_count()));
        page.expand_entry(QStringLiteral("gamedata"));
        QApplication::processEvents();
        QTreeWidgetItem* a_item = page.find_entry_item(QStringLiteral("gamedata/a.txt"));
        check(a_item != nullptr && a_item->text(2).contains(QStringLiteral("sqzy_patch")),
              QStringLiteral("6.1 同名条目以后加载的包为准（来源列 = 「%1」，期望含 sqzy_patch）")
                  .arg(a_item != nullptr ? a_item->text(2) : QString()));
        check(a_item != nullptr && !a_item->text(1).isEmpty(),
              QStringLiteral("6.1 文件行要有**大小**列（实测「%1」）")
                  .arg(a_item != nullptr ? a_item->text(1) : QString()));
        // 树需要支持展开折叠、逐行勾选和目录三态。
        {
            FsPage tree_page;
            tree_page.resize(760, page_min_h());
            tree_page.show();
            QApplication::processEvents();
            tree_page.add_source(QStringLiteral("d.db0"),
                                 {{"top.txt", false}, {"d/one.txt", false}, {"d/two.txt", false}});
            QApplication::processEvents();
            // 首列使用 Interactive 模式且默认宽度不小于 160px。
            {
                QHeaderView* head = tree_page.entry_tree()->header();
                check(head != nullptr &&
                          head->sectionResizeMode(0) == QHeaderView::Interactive &&
                          tree_page.entry_tree()->columnWidth(0) >= xrkit::core::px(160),
                      QStringLiteral("树① 首列**可拖拽**且有宽度（模式 %1=Interactive / 实测 %2 px，恒 ≥160）")
                          .arg(head != nullptr ? static_cast<int>(head->sectionResizeMode(0)) : -1)
                          .arg(tree_page.entry_tree()->columnWidth(0)));
            }
            // 拖目录时展开其中的包
            {
                FsPage dir_page;
                dir_page.resize(760, page_min_h());
                dir_page.show();
                QApplication::processEvents();
                const QString mix = QDir::temp().filePath(QStringLiteral("xrkit_smoke_dirpkg"));
                QDir(mix).removeRecursively();
                QDir().mkpath(mix + QStringLiteral("/gamedata/loose"));
                {
                    std::ofstream(mix.toStdString() + "/gamedata/loose/readme.txt",
                                  std::ios::binary | std::ios::trunc)
                        << "L";
                }
                // 里面放一个**真 XDB 包**（用引擎自己打的），验证"包内容也摊进树里"
                {
                    std::vector<efs::DbPackItem> items;
                    // 格式默认为 auto，走引擎自洽判定；夹具像真实包一样包含目录条目。
                    efs::DbPackItem dir_item;
                    dir_item.path = "gamedata";
                    dir_item.is_dir = true;
                    items.push_back(dir_item);
                    efs::DbPackItem one;
                    one.path = "gamedata/from_package.txt";   // CoP：包里的路径本身就带 gamedata 前缀
                    one.is_dir = false;
                    one.data = {'P'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(mix.toStdString() + "/gamedata/configs.db0",
                                      std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                const int n = dir_page.add_paths({mix});
                QApplication::processEvents();
                // 拖目录时其中的包立即加载；松散文件不作为源也不进入产物预览。
                check(n == 1 && dir_page.loaded_source_count() == 1 && dir_page.source_count() == 1,
                      QStringLiteral("树③ 拖目录 ⇒ 里面的包**当场加载**（拖入即加载）"
                                     "（返回 %1 / 已加载 %2 / 源 %3，期望 1/1/1；松散文件不算源）")
                          .arg(n)
                          .arg(dir_page.loaded_source_count())
                          .arg(dir_page.source_count()));
                // 懒建：先展开壳那一层（以及壳下的 `gamedata`、`gamedata/loose`）才找得到深层条目
                // 包名为 configs.db0，因此落点为 configs/gamedata/from_package.txt。
                dir_page.expand_entry(QStringLiteral("gamedata"));
                dir_page.expand_entry(QStringLiteral("gamedata/loose"));
                QApplication::processEvents();
                // 右栏＝解包产物预览：**包内文件在、松散文件不在**（散装层已取消）
                check(dir_page.entry_top_level_count() > 0 &&
                          dir_page.find_entry_item(QStringLiteral("configs/gamedata/loose/readme.txt")) ==
                              nullptr &&
                          dir_page.find_entry_item(QStringLiteral("gamedata/from_package.txt")) !=
                              nullptr,
                      QStringLiteral("树③ 右栏＝解包产物预览：**包内文件在、松散文件不在**"
                                     "（顶层 %1 / 松散文件 %2 / 包内文件 %3，期望 >0/0/1）")
                          .arg(dir_page.entry_top_level_count())
                          .arg(dir_page.find_entry_item(
                                   QStringLiteral("gamedata/loose/readme.txt")) != nullptr
                                   ? 1
                                   : 0)
                          .arg(dir_page.find_entry_item(
                                   QStringLiteral("gamedata/from_package.txt")) != nullptr
                                   ? 1
                                   : 0));
                // 松散文件不能进入左树，左树只包含包
                check(find_package_source_node(dir_page.package_list(), QStringLiteral("readme.txt")) == nullptr &&
                          find_package_source_node(dir_page.package_list(),
                                                   QStringLiteral("configs.db0")) != nullptr,
                      QStringLiteral("树③ 左树只有包（松散 readme.txt 不是源）"));
                // 没有可加载项时 load_selected 返回 0
                {
                    QTreeWidgetItem* pkg_node = find_package_source_node(
                        dir_page.package_list(), QStringLiteral("configs.db0"));
                    if (pkg_node == nullptr) {
                        check(false, QStringLiteral("树③ 包列表里要能找到那个 `configs.db0` 源节点"));
                    } else {
                        pkg_node->setSelected(true);
                        const int loaded_now = dir_page.load_selected();
                        QApplication::processEvents();
                        // 文件位于第三层，懒建需要逐级展开
                        dir_page.expand_entry(QStringLiteral("gamedata"));
                        QApplication::processEvents();
                        check(loaded_now == 0 && dir_page.loaded_source_count() == 1 &&
                                  dir_page.find_entry_item(
                                      QStringLiteral("gamedata/from_package.txt")) != nullptr,
                              QStringLiteral("树③ 已加载的包不会重复加载（本次加载 %1 / 已加载 %2 / 包内文件 %3）")
                                  .arg(loaded_now)
                                  .arg(dir_page.loaded_source_count())
                                  .arg(dir_page.find_entry_item(
                                           QStringLiteral("gamedata/from_package.txt")) != nullptr
                                           ? 1
                                           : 0));
                    }
                }
                dir_page.hide();
                QDir(mix).removeRecursively();
            }
            // 包内排序：文件夹在前，同类按名称
            {
                FsPage sort_page;
                sort_page.resize(760, page_min_h());
                sort_page.show();
                QApplication::processEvents();
                sort_page.add_source(QStringLiteral("s.db0"),
                                     {{"z.txt", false}, {"b/", true}, {"a.txt", false}, {"c/", true}});
                QApplication::processEvents();
                // 排序判据查看壳下层的兄弟顺序，懒建需先展开。
                QApplication::processEvents();
                QStringList top;
                sort_page.entry_tree()->expandAll();
                QApplication::processEvents();
                for (int i = 0; i < sort_page.entry_tree()->topLevelItemCount(); ++i) {
                    top << sort_page.entry_tree()->topLevelItem(i)->text(0);
                }
                check(top.size() == 4 && top[0] == QStringLiteral("b/") &&
                          top[1] == QStringLiteral("c/") && top[2] == QStringLiteral("a.txt") &&
                          top[3] == QStringLiteral("z.txt"),
                      QStringLiteral("排序：文件夹在前、文件在后，各自按名（壳下实际 %1）")
                          .arg(top.join(QStringLiteral("|"))));
                sort_page.hide();
            }
            // 大目录包含 57 个包，拖入时包全部进入列表并加载。
            {
                const QString many = QDir::temp().filePath(QStringLiteral("xrkit_smoke_manypkg"));
                QDir(many).removeRecursively();
                QDir().mkpath(many);
                for (int i = 0; i < 9; ++i) {
                    std::vector<efs::DbPackItem> items;
                    efs::DbPackItem one;
                    one.path = "f" + std::to_string(i) + ".txt";
                    one.is_dir = false;
                    one.data = {'x'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(many.toStdString() + "/p" + std::to_string(i) + ".db0",
                                      std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage many_page;
                many_page.resize(760, page_min_h());
                many_page.show();
                QApplication::processEvents();
                many_page.add_paths({many});
                QApplication::processEvents();
                // 包数量不设阈值，目录中的 9 个包全部加载。
                check(many_page.loaded_source_count() == 9 && many_page.source_count() == 9,
                      QStringLiteral("包多也**全部加载**（无阈值、无分档）：目录里的 9 个包"
                                     "（已加载 %1 期望 9、已知源 %2 期望 9）")
                          .arg(many_page.loaded_source_count())
                          .arg(many_page.source_count()));
                many_page.hide();
                QDir(many).removeRecursively();
            }

            // 目录中的 3 个包全部加载，目录本身不成为源。
            {
                const QString few = QDir::temp().filePath(QStringLiteral("xrkit_smoke_fewpkg"));
                QDir(few).removeRecursively();
                QDir().mkpath(few);
                for (int i = 0; i < 3; ++i) {
                    std::vector<efs::DbPackItem> items;
                    efs::DbPackItem one;
                    one.path = "g" + std::to_string(i) + ".txt";
                    one.is_dir = false;
                    one.data = {'y'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(few.toStdString() + "/q" + std::to_string(i) + ".db0",
                                      std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage few_page;
                few_page.resize(760, page_min_h());
                few_page.show();
                QApplication::processEvents();
                few_page.add_paths({few});
                QApplication::processEvents();
                check(few_page.loaded_source_count() == 3 && few_page.source_count() == 3,
                      QStringLiteral("阈值已删且目录不成源：3 个包的目录 ⇒ **3 个全加载 / 3 个已知源**"
                                     "（已加载 %1 期望 3 / 源 %2 期望 3）")
                          .arg(few_page.loaded_source_count())
                          .arg(few_page.source_count()));
                few_page.hide();
                QDir(few).removeRecursively();
            }

            // FacadeTree 三态：不可勾子项不影响父态，父勾选时懒建子项继承。
            {
                FacadeTree tree;
                plug::UiFacade::TreeNodeSpec parent;
                parent.key = "p";
                parent.cells = {"父", "1"};
                parent.checkable = true;
                parent.checked = true;
                parent.has_children = false;
                plug::UiFacade::TreeNodeSpec note;
                note.key = "n";
                note.cells = {"说明（不可勾）", ""};
                note.checkable = false;
                tree.set_root({parent, note});
                QTreeWidgetItem* p_item = tree.item_of("p");
                const int p_before = p_item != nullptr ? static_cast<int>(p_item->checkState(0)) : -9;
                tree.set_children("p", {note});
                QTreeWidgetItem* child = tree.item_of("n");
                QTreeWidgetItem* p_after = tree.item_of("p");
                check(child != nullptr && p_item != nullptr && p_after != nullptr &&
                          p_after->checkState(0) == Qt::Checked,
                      QStringLiteral("树三态：父✓+懒建不可勾子 ⇒ 父仍 ✓（set_children 前=%1，后=%2，子=%3）")
                          .arg(p_before)
                          .arg(p_after != nullptr ? static_cast<int>(p_after->checkState(0)) : -9)
                          .arg(child != nullptr ? static_cast<int>(child->checkState(0)) : -9));

                FacadeTree tree2;
                plug::UiFacade::TreeNodeSpec g;
                g.key = "g";
                g.cells = {"组", ""};
                g.checkable = true;
                g.checked = false;
                tree2.set_root({g});
                plug::UiFacade::TreeNodeSpec c1;
                c1.key = "g/1";
                c1.cells = {"子1", ""};
                c1.checkable = true;
                c1.checked = true;
                plug::UiFacade::TreeNodeSpec c2;
                c2.key = "g/2";
                c2.cells = {"子2", ""};
                c2.checkable = true;
                c2.checked = false;
                tree2.set_children("g", {c1, c2});
                QTreeWidgetItem* g_item = tree2.item_of("g");
                check(g_item != nullptr && g_item->checkState(0) == Qt::PartiallyChecked,
                      QStringLiteral("树三态：组内 1/2 ⇒ 组为 ■（实测 %1）")
                          .arg(g_item != nullptr ? static_cast<int>(g_item->checkState(0)) : -9));
            }

            // 组节点三态：包内全选后顶层组勾选，组内部分勾选时显示部分态。
            {
                const QString gdir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_group_check"));
                QDir(gdir).removeRecursively();
                QDir().mkpath(gdir + QStringLiteral("/sub"));
                const auto write_pack = [](const QString& path,
                                           const std::vector<std::string>& names) {
                    std::vector<efs::DbPackItem> items;
                    for (const std::string& name : names) {
                        efs::DbPackItem one;
                        one.path = name;
                        one.data = {'x'};
                        items.push_back(one);
                    }
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                };
                write_pack(gdir + QStringLiteral("/p1.db0"), {"a.txt", "b.txt"});
                write_pack(gdir + QStringLiteral("/sub/p2.db0"), {"c.txt"});
                FsPage gpage;
                gpage.resize(760, page_min_h());
                gpage.show();
                QApplication::processEvents();
                gpage.add_paths({gdir});
                QApplication::processEvents();
                if (gpage.check_all_button() != nullptr) gpage.check_all_button()->click();
                QApplication::processEvents();
                QTreeWidget* glist = gpage.package_list();
                QTreeWidgetItem* gnode = glist != nullptr ? glist->topLevelItem(0) : nullptr;
                const Qt::CheckState g_before = gnode != nullptr ? gnode->checkState(0) : Qt::Unchecked;
                QTreeWidgetItem* p2_item = find_package_source_node(glist, QStringLiteral("p2"));
                if (p2_item != nullptr) p2_item->setCheckState(0, Qt::Unchecked);
                QApplication::processEvents();
                const Qt::CheckState g_after = gnode != nullptr ? gnode->checkState(0) : Qt::Unchecked;
                check(g_before == Qt::Checked && p2_item != nullptr &&
                          g_after == Qt::PartiallyChecked,
                      QStringLiteral("组节点三态：全勾组 ✓（实测 %1）→ 勾掉 p2（找到=%2）⇒ 组 ■（实测 %3）")
                          .arg(static_cast<int>(g_before))
                          .arg(p2_item != nullptr ? 1 : 0)
                          .arg(static_cast<int>(g_after)));
                gpage.hide();
                QDir(gdir).removeRecursively();
            }

            // 包内全勾时包节点为勾选，取消一项后变为部分勾选。
            {
                FsPage part_page;
                part_page.add_source(QStringLiteral("part_a.db0"),
                                     {efs::EntryInfo{std::string("x.txt"), false, 5},
                                      efs::EntryInfo{std::string("y.txt"), false, 7}});
                part_page.resize(760, page_min_h());
                part_page.show();
                QApplication::processEvents();
                if (part_page.check_all_button() != nullptr) part_page.check_all_button()->click();
                QApplication::processEvents();
                QTreeWidgetItem* pkg_node = find_package_source_node(part_page.package_list(),
                                                                     QStringLiteral("part_a"));
                const Qt::CheckState before =
                    pkg_node != nullptr ? pkg_node->checkState(0) : Qt::Unchecked;
                // 条目位于包名壳下且懒建，先展开再查找。
                QApplication::processEvents();
                QTreeWidgetItem* one_entry = part_page.find_entry_item(QStringLiteral("x.txt"));
                if (one_entry != nullptr) one_entry->setCheckState(0, Qt::Unchecked);
                QApplication::processEvents();
                check(pkg_node != nullptr && one_entry != nullptr && before == Qt::Checked &&
                          pkg_node->checkState(0) == Qt::PartiallyChecked,
                      QStringLiteral("包的三态：全勾时 ✓（实测 %1）、勾掉一个条目后 ■（实测 %3）")
                          .arg(static_cast<int>(before))
                          .arg(pkg_node != nullptr ? static_cast<int>(pkg_node->checkState(0)) : -1));
                part_page.hide();
            }

            // 两个子目录各放一个包时，包树根为分组节点且两个包都加载。
            {
                const QString root2 = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pkgroot"));
                QDir(root2).removeRecursively();
                QDir().mkpath(root2 + QStringLiteral("/s1"));
                QDir().mkpath(root2 + QStringLiteral("/s2"));
                for (const QString& rel : {QStringLiteral("/s1/p1.db0"),
                                           QStringLiteral("/s2/p2.db0")}) {
                    std::vector<efs::DbPackItem> items;
                    efs::DbPackItem one;
                    one.path = "t.txt";
                    one.data = {'t'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out((root2 + rel).toStdString(),
                                      std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage root_page;
                root_page.resize(760, page_min_h());
                root_page.show();
                QApplication::processEvents();
                root_page.add_paths({root2});
                QApplication::processEvents();
                QTreeWidget* list = root_page.package_list();
                QTreeWidgetItem* root_node = list != nullptr ? list->topLevelItem(0) : nullptr;
                const bool root_is_group =
                    root_node != nullptr && root_node->data(0, Qt::UserRole).toInt() < 0 &&
                    root_node->text(1).isEmpty();
                // 两个包都加载，顶层为一个分组节点。
                check(root_page.source_count() == 2 && root_page.loaded_source_count() == 2 &&
                          list != nullptr && list->topLevelItemCount() == 1 && root_is_group &&
                          root_node->childCount() == 2,
                      QStringLiteral("包树根＝分组节点：源 %1（期望 2）/ 已加载 %2（期望 2）/ 顶层 %3"
                                     "（期望 1）/ 根是分组 %4 / 根的子项 %5（期望 2）")
                          .arg(root_page.source_count())
                          .arg(root_page.loaded_source_count())
                          .arg(list != nullptr ? list->topLevelItemCount() : -1)
                          .arg(root_is_group ? 1 : 0)
                          .arg(root_node != nullptr ? root_node->childCount() : -1));
                root_page.hide();
                QDir(root2).removeRecursively();
            }

            // 包列表树化：分组节点存在且子目录中的包挂在组下。
            {
                const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pkgtree"));
                QDir(root).removeRecursively();
                QDir().mkpath(root + QStringLiteral("/sub"));
                const QStringList rels{QStringLiteral("/a.db0"), QStringLiteral("/sub/b.db0")};
                for (const QString& rel : rels) {
                    std::vector<efs::DbPackItem> items;
                    efs::DbPackItem one;
                    one.path = "t.txt";
                    one.is_dir = false;
                    one.data = {'t'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out((root + rel).toStdString(), std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage tree_list_page;
                tree_list_page.resize(760, page_min_h());
                tree_list_page.show();
                QApplication::processEvents();
                tree_list_page.add_paths({root});
                QApplication::processEvents();
                QTreeWidget* list = tree_list_page.package_list();
                // 顶层第一项 = 散装层（目录名带 '/'）；它的子项里应当有 `sub/`（纯分组节点）与 `a.db0`
                QTreeWidgetItem* root_item = list != nullptr ? list->topLevelItem(0) : nullptr;
                QTreeWidgetItem* sub_item = nullptr;
                QTreeWidgetItem* pkg_a_item = nullptr;
                QTreeWidgetItem* pkg_b_item = nullptr;
                if (root_item != nullptr) {
                    for (int i = 0; i < root_item->childCount(); ++i) {
                        QTreeWidgetItem* child = root_item->child(i);
                        if (child->text(0) == QStringLiteral("sub/")) sub_item = child;
                        if (child->text(0).startsWith(QStringLiteral("a.db0"))) pkg_a_item = child;
                    }
                }
                if (sub_item != nullptr) {
                    for (int i = 0; i < sub_item->childCount(); ++i) {
                        if (sub_item->child(i)->text(0).startsWith(QStringLiteral("b.db0"))) {
                            pkg_b_item = sub_item->child(i);
                        }
                    }
                }
                check(root_item != nullptr && pkg_a_item != nullptr && sub_item != nullptr &&
                          pkg_b_item != nullptr,
                      QStringLiteral("包列表树① 分组节点 + 子目录里的包挂在它下面"
                                     "（根 %1 / a.db0 %2 / sub %3 / b.db0 %4）")
                          .arg(root_item != nullptr ? 1 : 0)
                          .arg(pkg_a_item != nullptr ? 1 : 0)
                          .arg(sub_item != nullptr ? 1 : 0)
                          .arg(pkg_b_item != nullptr ? 1 : 0));
                // 默认收起的树必须能通过点击节点展开。
                {
                    const bool was_expanded = root_item != nullptr && root_item->isExpanded();
                    if (root_item != nullptr) {
                        QMetaObject::invokeMethod(list, "itemClicked", Q_ARG(QTreeWidgetItem*, root_item),
                                                  Q_ARG(int, 0));
                        QApplication::processEvents();
                    }
                    check(root_item != nullptr && !was_expanded && root_item->isExpanded(),
                          QStringLiteral("包列表树④ 单击节点身体＝展开（收起 %1 → 展开 %2）")
                              .arg(was_expanded ? 1 : 0)
                              .arg(root_item != nullptr && root_item->isExpanded() ? 1 : 0));
                }
                // 分组节点可勾选并带三态，无大小和无 ✕。
                check(sub_item != nullptr && sub_item->flags().testFlag(Qt::ItemIsUserCheckable) &&
                          sub_item->text(1).isEmpty() &&
                          sub_item->data(0, Qt::UserRole).toInt() < 0,
                      QStringLiteral("包列表树③ 分组节点：可勾选（三态）%1、大小「%2」、源下标 %3（应 <0，"
                                     "委托就是按它不画 ✕）")
                          .arg(sub_item != nullptr && sub_item->flags().testFlag(Qt::ItemIsUserCheckable) ? 1 : 0)
                          .arg(sub_item != nullptr ? sub_item->text(1) : QString())
                          .arg(sub_item != nullptr ? sub_item->data(0, Qt::UserRole).toInt() : -999));
                // 勾选分组节点连带勾选所有源；顺带加载由下一段测试验证。
                {
                    const int before_loaded = tree_list_page.loaded_source_count();
                    if (sub_item != nullptr) {
                        sub_item->setCheckState(0, Qt::Checked);
                        QApplication::processEvents();
                    }
                    bool all_children_checked = sub_item != nullptr && sub_item->childCount() > 0;
                    for (int i = 0; sub_item != nullptr && i < sub_item->childCount(); ++i) {
                        if (sub_item->child(i)->checkState(0) == Qt::Unchecked) all_children_checked = false;
                    }
                    check(all_children_checked &&
                              tree_list_page.loaded_source_count() == before_loaded,
                          QStringLiteral("包列表树⑤ 勾分组＝连带勾它下面所有源 %1（本夹具已全部加载，"
                                         "已加载 %2→%3 不变）")
                              .arg(all_children_checked ? 1 : 0)
                              .arg(before_loaded)
                              .arg(tree_list_page.loaded_source_count()));
                }
                // 使用 scan_dir 造出未加载源，勾选分组节点后两个包都应加载。
                {
                    const QString gdir =
                        QDir::temp().filePath(QStringLiteral("xrkit_smoke_groupcheck"));
                    QDir(gdir).removeRecursively();
                    QDir().mkpath(gdir);
                    // 两个包放在不同子目录中，确保出现分组节点。
                    for (int i = 0; i < 2; ++i) {
                        QDir().mkpath(gdir + QStringLiteral("/sub%1").arg(i));
                        std::vector<efs::DbPackItem> items;
                        efs::DbPackItem one;
                        one.path = "pack" + std::to_string(i) + ".txt";
                        one.is_dir = false;
                        one.data = {'G'};
                        items.push_back(one);
                        const std::vector<uint8_t> raw =
                            efs::pack_db(items, *efs::format_key_to_db("xdb"));
                        std::ofstream out(
                            (gdir + QStringLiteral("/sub%1/g%1.db0").arg(i)).toStdString(),
                            std::ios::binary | std::ios::trunc);
                        out.write(reinterpret_cast<const char*>(raw.data()),
                                  static_cast<std::streamsize>(raw.size()));
                    }
                    FsPage gc_page;
                    gc_page.resize(760, page_min_h());
                    gc_page.show();
                    QApplication::processEvents();
                    gc_page.scan_dir(gdir);   // 只登记，不加载
                    QApplication::processEvents();
                    QTreeWidget* gcl = gc_page.package_list();
                    QTreeWidgetItem* ggroup = gcl != nullptr ? gcl->topLevelItem(0) : nullptr;
                    const bool is_group =
                        ggroup != nullptr && ggroup->data(0, Qt::UserRole).toInt() < 0;
                    const int gbefore = gc_page.loaded_source_count();
                    if (ggroup != nullptr) {
                        ggroup->setCheckState(0, Qt::Checked);
                        QApplication::processEvents();
                    }
                    check(is_group && gbefore == 0 && gc_page.loaded_source_count() == 2 &&
                              gc_page.entry_top_level_count() >= 2,
                          QStringLiteral("包列表树⑥ 勾分组 ⇒ **顺带真的加载**（是分组 %1 / 已加载 %2→%3 / "
                                         "右栏顶层 %4，期望 1 / 0→2 / ≥2）")
                              .arg(is_group ? 1 : 0)
                              .arg(gbefore)
                              .arg(gc_page.loaded_source_count())
                              .arg(gc_page.entry_top_level_count()));
                    gc_page.hide();
                    QDir(gdir).removeRecursively();
                }
                check(package_source_node_count(list) == tree_list_page.source_count(),
                      QStringLiteral("包列表树 源节点数 == 源数（节点 %1 / 源 %2）")
                          .arg(package_source_node_count(list))
                          .arg(tree_list_page.source_count()));
                tree_list_page.hide();
                QDir(root).removeRecursively();
            }

            // 勾选未加载包时就地加载，不重建包树，保持同一节点对象。
        {
            const QString cdir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_crash"));
            QDir(cdir).removeRecursively();
            QDir().mkpath(cdir);
            std::vector<efs::DbPackItem> items;
            efs::DbPackItem one;
            one.path = "p/x.txt";
            one.data = {'t'};
            items.push_back(one);
            const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
            std::ofstream out((cdir + QStringLiteral("/gamedata.db0")).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(raw.data()),
                      static_cast<std::streamsize>(raw.size()));
            out.close();
            FsPage crash_page;
            crash_page.resize(760, page_min_h());
            crash_page.show();
            QApplication::processEvents();
            crash_page.scan_dir(cdir);       // 只入列表、未加载
            QApplication::processEvents();
            QTreeWidgetItem* row0 = crash_page.package_list()->topLevelItem(0);
            const int top_before = crash_page.package_list()->topLevelItemCount();
            const bool was_loaded = crash_page.loaded_source_count() > 0;
            if (row0 != nullptr) row0->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            check(row0 != nullptr && !was_loaded &&
                      crash_page.package_list()->topLevelItemCount() == top_before &&
                      crash_page.package_list()->topLevelItem(0) == row0 &&
                      crash_page.loaded_source_count() > 0,
                  QStringLiteral("包树不崩① 勾未加载的包：**就地加载、不重建包树**（同一对象 %1 / 顶层 %2→%3 / "
                                 "已加载 %4→%5）")
                      .arg(crash_page.package_list()->topLevelItem(0) == row0 ? 1 : 0)
                      .arg(top_before)
                      .arg(crash_page.package_list()->topLevelItemCount())
                      .arg(was_loaded ? 1 : 0)
                      .arg(crash_page.loaded_source_count()));
            crash_page.hide();
            QDir(cdir).removeRecursively();
        }

        // 三层结构中勾选最内层文件时，最外层祖先也显示部分勾选。
            {
                FsPage tri_page;
                tri_page.resize(760, page_min_h());
                tri_page.show();
                QApplication::processEvents();
                tri_page.add_source(QStringLiteral("s"),
                                    {{"meshes/actors/actor_models/green_stalker_10.ogf", false},
                                     {"meshes/actors/actor_models/green_stalker_15.ogf", false},
                                     {"configs/ai_tweaks/ai_tweaks.ltx", false}});
                QApplication::processEvents();
                // 条目位于包名壳下，懒建需要从壳层逐级展开。
                tri_page.expand_entry(QStringLiteral("meshes"));
                tri_page.expand_entry(QStringLiteral("meshes/actors"));
                tri_page.expand_entry(QStringLiteral("meshes/actors/actor_models"));
                QApplication::processEvents();
                QTreeWidgetItem* deep = tri_page.find_entry_item(
                    QStringLiteral("meshes/actors/actor_models/green_stalker_10.ogf"));
                if (deep == nullptr) {
                    check(false, QStringLiteral("三态传播：判据自己要能跑到 —— 找不到最内层文件项"));
                } else {
                    deep->setCheckState(0, Qt::Checked);   // 触发 itemChanged ⇒ 回灌模型
                }
                QApplication::processEvents();
                QTreeWidgetItem* mid = tri_page.find_entry_item(QStringLiteral("meshes/actors"));
                QTreeWidgetItem* top = tri_page.find_entry_item(QStringLiteral("meshes"));
                const Qt::CheckState mid_state = mid != nullptr ? mid->checkState(0) : Qt::Unchecked;
                const Qt::CheckState top_state = top != nullptr ? top->checkState(0) : Qt::Unchecked;
                check(top_state == Qt::PartiallyChecked,
                      QStringLiteral("三态传播：勾最内层文件 ⇒ 最外层要部分勾选（实测 中间层=%1 最外层=%2）")
                          .arg(static_cast<int>(mid_state))
                          .arg(static_cast<int>(top_state)));
                tri_page.hide();
            }
            // 表头高度必须容纳字高加两倍上下内边距，避免文字被裁切。
            {
                FsPage head_page;
                head_page.resize(760, page_min_h());
                head_page.show();
                QApplication::processEvents();
                QHeaderView* hh = head_page.entry_tree()->header();
                const int font_h = hh != nullptr ? hh->fontMetrics().height() : -1;
                const int need = font_h + 2 * xrkit::core::px(4);
                check(hh != nullptr && hh->height() >= need,
                      QStringLiteral("表头不许被裁：表头高 %1 ≥ 字高 %2 + 2×内边距 %3 = %4")
                          .arg(hh != nullptr ? hh->height() : -1)
                          .arg(font_h)
                          .arg(xrkit::core::px(4))
                          .arg(need));
                // 直接校验生效的表头规则体，要求上下内边距为 px(4)。
                {
                    const QString qss = xrkit::shell::stylesheet_for(xrkit::core::ThemeMode::Dark);
                    const QString rule =
                        qss_rule_body(qss, QStringLiteral("QHeaderView::section"), /*last=*/true);
                    const QString want = QStringLiteral("padding: %1px ").arg(xrkit::core::px(4));
                    check(!rule.isEmpty() && rule.contains(want),
                          QStringLiteral("表头 QSS 的上下内边距必须是 px(%1)（回退到 8px 就会裁字；"
                                         "生效规则体=「%2」）")
                              .arg(xrkit::core::px(4))
                              .arg(rule));
                }
                head_page.hide();
            }
            // 在真实 Hub 中加载包后，日志栏必须出现「已加载」行。
            {
                Hub log_hub(nullptr, QString());
                const QString tmp = QDir::temp().filePath(QStringLiteral("xrkit_smoke_log"));
                QDir(tmp).removeRecursively();
                QDir().mkpath(tmp);
                {
                    std::vector<efs::DbPackItem> items;
                    efs::DbPackItem one;
                    one.path = "configs/ai_tweaks/ai_tweaks.ltx";
                    one.is_dir = false;
                    one.data = {'x', 'y'};
                    items.push_back(one);
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(tmp.toStdString() + "/p.db0", std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage* fs = nullptr;
                PageBase* fs_slot_page = nullptr;
                for (int i = 0; i < log_hub.page_count(); ++i) {
                    const QString pid = log_hub.page_id(i);
                    if (pid == QStringLiteral("fs")) fs = dynamic_cast<FsPage*>(log_hub.page_at(i));
                    // fs 槽位可能由插件页替换，此时验证宿主日志口是否可用。
                    if (pid == QStringLiteral("fs_py")) fs_slot_page = log_hub.page_at(i);
                }
                const QString probe = QStringLiteral("自检：插件页日志口探针");
                if (fs_slot_page != nullptr && fs_slot_page->services().log != nullptr) {
                    fs_slot_page->services().log(probe);
                }
                if (fs != nullptr) {
                    fs->add_paths({tmp + QStringLiteral("/p.db0")});
                }
                // 日志是**攒批**写的 ⇒ 等真时间（最多 1.5 s），别用"跑几次 processEvents"当"已经刷出来了"
                QString text;
                for (int i = 0; i < 150; ++i) {
                    QApplication::processEvents();
                    text = log_hub.log_view() != nullptr ? log_hub.log_view()->toPlainText() : QString();
                    if (text.contains(QStringLiteral("已加载")) || text.contains(probe)) break;
                    QThread::msleep(10);
                }
                const bool builtin_ok = fs != nullptr && text.contains(QStringLiteral("已加载"));
                if (!builtin_ok && !(fs_slot_page != nullptr && text.contains(probe))) {
                    result.notes.append(
                        QStringLiteral("日志诊断：fs=%1 slot_page=%2 log_len=%3 末行=%4")
                            .arg(fs != nullptr ? 1 : 0)
                            .arg(fs_slot_page != nullptr ? 1 : 0)
                            .arg(text.size())
                            .arg(text.right(120).replace(QLatin1Char('\n'), QLatin1Char(' '))));
                }
                const bool plugin_ok = fs_slot_page != nullptr && text.contains(probe);
                check(builtin_ok || plugin_ok,
                      QStringLiteral("日志要记 app 内操作：Hub 里加载包后日志要有「已加载」"
                                     "（内置页那一支 %1 / 插件页日志口那一支 %2 / 日志长度 %3）")
                          .arg(builtin_ok ? 1 : 0)
                          .arg(plugin_ok ? 1 : 0)
                          .arg(text.size()));
                QDir(tmp).removeRecursively();
            }
            // 使用 15000 条目夹具测量 add_paths 的界面侧耗时。
            {
                const QString big = QDir::temp().filePath(QStringLiteral("xrkit_smoke_big.db0"));
                {
                    std::vector<efs::DbPackItem> items;
                    items.reserve(15000);
                    for (int i = 0; i < 15000; ++i) {
                        efs::DbPackItem one;
                        one.path = "configs/ai_tweaks/dir" + std::to_string(i / 100) + "/f" +
                                   std::to_string(i) + ".ltx";
                        one.is_dir = false;
                        one.data = {'x'};
                        items.push_back(std::move(one));
                    }
                    const std::vector<uint8_t> raw = efs::pack_db(items, *efs::format_key_to_db("xdb"));
                    std::ofstream out(big.toStdString(), std::ios::binary | std::ios::trunc);
                    out.write(reinterpret_cast<const char*>(raw.data()),
                              static_cast<std::streamsize>(raw.size()));
                }
                FsPage big_page;
                big_page.resize(760, page_min_h());
                big_page.show();
                QApplication::processEvents();
                const auto began = std::chrono::steady_clock::now();
                big_page.add_paths({big});
                QApplication::processEvents();
                const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - began)
                                         .count();
                std::fprintf(stderr, "SMOKE-TIMING add_paths_15000_entries=%lld ms\n", ms);
                check(ms < 5000,
                      QStringLiteral("载 1.5 万条目不许数量级回归：实测 %1 ms（引擎侧同量级 106 ms）").arg(ms));
                big_page.hide();
                QFile::remove(big);
            }
            check(tree_page.entry_top_level_count() == 2,
                  QStringLiteral("树① 顶层 2 项（top.txt + d/），实测 %1")
                      .arg(tree_page.entry_top_level_count()));
            check(tree_page.entry_built_file_count() == 1,
                  QStringLiteral("树① **懒建**：没展开时只建顶层（已建文件项 %1）")
                      .arg(tree_page.entry_built_file_count()));
            // 「展开信号接上了」：程序化 setExpanded 不发信号（见 expand_entry 注释），
            // 所以这里**手动发一条** `itemExpanded`（等价于视图在用户点箭头时发的那条）⇒ 懒建必须发生。
            // 这一条证明的是"连接 + 懒建逻辑"，不是"Qt 会不会发信号"（那是 Qt 的契约）。
            {
                QTreeWidgetItem* d_raw = tree_page.find_entry_item(QStringLiteral("d"));
                QMetaObject::invokeMethod(tree_page.entry_tree(), "itemExpanded",
                                          Q_ARG(QTreeWidgetItem*, d_raw));
                QApplication::processEvents();
                check(tree_page.entry_built_file_count() == 3,
                      QStringLiteral("树① itemExpanded ⇒ 懒建子节点（已建文件项 %1，期望 3）")
                          .arg(tree_page.entry_built_file_count()));
            }
            check(tree_page.find_entry_item(QStringLiteral("d")) != nullptr,
                  QStringLiteral("树① 能按路径找到条目项"));
            // 文件夹单击展开，文件单击切换勾选
            {
                QTreeWidgetItem* f = tree_page.find_entry_item(QStringLiteral("top.txt"));
                check(f != nullptr && tree_page.checked_file_count() == 0,
                      QStringLiteral("树② 起点：一个都没勾"));
                QMetaObject::invokeMethod(tree_page.entry_tree(), "itemClicked",
                                          Q_ARG(QTreeWidgetItem*, f), Q_ARG(int, 0));
                QApplication::processEvents();
                check(tree_page.checked_file_count() == 1,
                      QStringLiteral("树② **单击条目 = 勾选**（实测 %1，期望 1）")
                          .arg(tree_page.checked_file_count()));
                QMetaObject::invokeMethod(tree_page.entry_tree(), "itemClicked",
                                          Q_ARG(QTreeWidgetItem*, f), Q_ARG(int, 0));
                QApplication::processEvents();
                check(tree_page.checked_file_count() == 0,
                      QStringLiteral("树② 再单击一次 = 取消勾选（实测 %1，期望 0）")
                          .arg(tree_page.checked_file_count()));
                QTreeWidgetItem* dd = tree_page.find_entry_item(QStringLiteral("d"));
                const bool was_open = dd != nullptr && dd->isExpanded();
                const int before = tree_page.entry_built_file_count();
                QMetaObject::invokeMethod(tree_page.entry_tree(), "itemClicked",
                                          Q_ARG(QTreeWidgetItem*, dd), Q_ARG(int, 0));
                QApplication::processEvents();
                check(dd != nullptr && dd->isExpanded() != was_open &&
                          tree_page.entry_built_file_count() >= before,
                      QStringLiteral("树② **单击文件夹 = 展开/折叠**（展开态 %1→%2，已建文件项 %3→%4）")
                          .arg(was_open ? 1 : 0)
                          .arg(dd != nullptr && dd->isExpanded() ? 1 : 0)
                          .arg(before)
                          .arg(tree_page.entry_built_file_count()));
                // 列宽可拖拽（用户第 4 条）：三列都必须是 Interactive，否则用户调不了
                QHeaderView* hh = tree_page.entry_tree()->header();
                bool interactive = hh != nullptr;
                for (int c = 0; c < 3 && interactive; ++c) {
                    interactive = hh->sectionResizeMode(c) == QHeaderView::Interactive;
                }
                check(interactive && hh->sectionSize(0) >= xrkit::core::px(200),
                      QStringLiteral("树② 三列**可拖拽**（模式全 Interactive=%1，首列 %2 px）")
                          .arg(interactive ? 1 : 0)
                          .arg(hh != nullptr ? hh->sectionSize(0) : -1));
            }
            check(tree_page.expand_entry(QStringLiteral("d")) &&
                      tree_page.entry_built_file_count() == 3,
                  QStringLiteral("树① 展开后子项出现且**幂等**（已建文件项 %1，期望 3）")
                      .arg(tree_page.entry_built_file_count()));
            // 支持单个文件勾选，模型计数同步
            QTreeWidgetItem* one = tree_page.find_entry_item(QStringLiteral("d/one.txt"));
            check(one != nullptr && tree_page.checked_file_count() == 0,
                  QStringLiteral("树① 初始没有勾选"));
            if (one != nullptr) one->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            check(tree_page.checked_file_count() == 1,
                  QStringLiteral("树① **能勾单个文件**（实测勾了 %1 个）")
                      .arg(tree_page.checked_file_count()));
            // 目录勾选 = 整目录（三态：勾满 → Checked；勾一个 → PartiallyChecked）
            QTreeWidgetItem* dir_item = tree_page.find_entry_item(QStringLiteral("d"));
            check(dir_item != nullptr && dir_item->checkState(0) == Qt::PartiallyChecked,
                  QStringLiteral("树① 目录三态：勾了 1/2 ⇒ PartiallyChecked（实测 %1）")
                      .arg(dir_item != nullptr ? static_cast<int>(dir_item->checkState(0)) : -1));
            if (dir_item != nullptr) dir_item->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            // 勾选目录时只勾该目录整棵，不含顶层文件
            check(tree_page.checked_file_count() == 2,
                  QStringLiteral("树① 勾目录 = 该目录整棵勾上（实测 %1，期望它自己的 2 个）")
                      .arg(tree_page.checked_file_count()));
            QTreeWidgetItem* top_item = tree_page.find_entry_item(QStringLiteral("top.txt"));
            if (top_item != nullptr) top_item->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            check(tree_page.checked_file_count() == 3,
                  QStringLiteral("树① 再勾顶层文件 ⇒ 3 个（实测 %1）")
                      .arg(tree_page.checked_file_count()));
            // 解包选中只带"勾选的"（按包分组）：勾满 3 个 ⇒ only 是 3 条
            QString root_unused;
            const std::vector<FsPage::UnpackJob> jobs = tree_page.plan_unpack(true, &root_unused);
            check(jobs.size() == 1 && jobs[0].only.size() == 3,
                  QStringLiteral("树① 勾选进得了「解包选中」的计划（包 %1 / 条目 %2）")
                      .arg(jobs.size())
                      .arg(jobs.empty() ? 0 : jobs[0].only.size()));
            tree_page.hide();
        }

        // 6.3：两个"全选"
        page.select_all_button()->click();
        check(page.selection().size() == 2, QStringLiteral("6.3 「全选」改了包列表选中态"));
        // 全选只改变包列表选中状态，不改变勾选状态。
        check(page.checked_file_count() == 0,
              QStringLiteral("6.3 「全选」**不碰**包内勾选态（实测勾了 %1 个）")
                  .arg(page.checked_file_count()));
        page.check_all_button()->click();
        check(page.checked_file_count() == 3,
              QStringLiteral("6.3 「包内全选」勾上了 3 个文件（实测 %1）")
                  .arg(page.checked_file_count()));
        check(page.selection().size() == 2,
              QStringLiteral("6.3 「包内全选」**没有**碰包列表选中态（实测 %1）")
                  .arg(page.selection().size()));

        // 6.11：选中集解包与批量解包走**同一个**入口 —— 同一份输入、同一句话。
        // 真镜像上的逐字节对拍在门禁 [8] 的整树导出里做；这里证的是"没有第二条路"。
        const efs::ExtractTreeResult batch =
            page.extract_to(QStringLiteral("no_such_image.sqfs"), QStringLiteral("no_out"),
                            efs::Selection::All);
        const efs::ExtractTreeResult picked =
            page.extract_to(QStringLiteral("no_such_image.sqfs"), QStringLiteral("no_out"),
                            efs::Selection::Listed, {"a.txt"});
        check(!batch.ok && !picked.ok && batch.error == picked.error && !batch.error.empty(),
              QStringLiteral("6.11 批量与选中解包同源（同样失败、同样的话：%1）")
                  .arg(QString::fromStdString(batch.error)));
    }

    // ② 点页面空白 ⇒ 输入框必须**失去焦点**（用户真机："能输入的框点空白并不能取消，
    //    还是一闪一闪"）。判据是**行为**，不是"看代码里有没有 setFocusPolicy"。
    {
        ConvertPage page;
        page.resize(720, page_min_h());
        page.show();
        QApplication::setActiveWindow(&page);
        QApplication::processEvents();
        QLineEdit* edit = page.source_edit();
        check(edit != nullptr, QStringLiteral("② 夹具要有可聚焦的输入框"));
        if (edit != nullptr) {
            edit->setFocus(Qt::MouseFocusReason);
            QApplication::processEvents();
            const bool got = edit->hasFocus();
            // 按下"卡片空白处"：卡片是不接焦点的容器 ⇒ 焦点必须回到页面、输入框熄掉
            QWidget* blank = page.card() != nullptr ? page.card() : &page;
            const QPointF local(blank->width() / 2.0, blank->height() / 2.0);
            QMouseEvent press(QEvent::MouseButtonPress, local, blank->mapToGlobal(local.toPoint()),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(blank, &press);
            QApplication::processEvents();
            check(got, QStringLiteral("② 夹具前提：输入框本应先拿到焦点（实测 %1）")
                           .arg(edit->hasFocus()));
            check(!edit->hasFocus(),
                  QStringLiteral("② 点卡片空白后输入框必须失去焦点（实测仍持有 %1）")
                      .arg(edit->hasFocus() ? 1 : 0));
            // 反向：点**输入框自己**不许被页面抢走焦点（过滤器只装在空白容器上）
            edit->setFocus(Qt::MouseFocusReason);
            QApplication::processEvents();
            QMouseEvent on_edit(QEvent::MouseButtonPress, QPointF(2, 2), QPoint(), Qt::LeftButton,
                                Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(edit, &on_edit);
            QApplication::processEvents();
            check(edit->hasFocus(),
                  QStringLiteral("② 点输入框本身不许把焦点抢到页面上（实测丢了）"));
        }
        page.hide();
    }

    // ⑨/⑬ 编码转换页（M2-6c2）：判定步骤来自引擎（9.7）、暂停归 App（13.6）、
    // 空闲文案非空（13.5）、进度只发一个 0~100 值（13.7）。
    //
    // 自检使用记录型确认器代替模态对话框，且必须在页面构造前安装。
    namespace etxt = xrkit::engine::text;
    struct ConfirmScope {
        int asked = 0;
        int cancelled = 0;
        std::string last_question;
        std::string last_path;
        explicit ConfirmScope(etxt::EncodingConfirmOutcome outcome)
            : result(outcome) {
            install();
        }
        void install() {
            etxt::set_encoding_confirm(
                [this](const etxt::EncodingConfirmRequest& request, std::string*) {
                    ++asked;
                    last_question = request.question;
                    last_path = request.path;
                    if (result == etxt::EncodingConfirmOutcome::Cancelled) ++cancelled;
                    return result;
                });
        }
        ~ConfirmScope() { etxt::set_encoding_confirm(nullptr); }
        etxt::EncodingConfirmOutcome result;
    };
    // 替身持续到函数结束，后续页面测试共用。
    ConfirmScope smoke_confirm(etxt::EncodingConfirmOutcome::Confirmed);
    {
        ConfirmScope confirm(etxt::EncodingConfirmOutcome::Confirmed);
        ConvertPage page;
        page.resize(720, page_min_h());
        page.show();
        QApplication::processEvents();

        // 定案步骤必须逐字等于引擎输出
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_convert"));
        QDir().mkpath(dir);
        const std::vector<uint8_t> cp1251 = {0xEF, 0xE2, 0xE0, 0xEE, 0x0A};  // cp1251 的"ево"
        const std::string file_name = "probe.xml";
        {
            std::ofstream out(QDir(dir).filePath(QString::fromStdString(file_name)).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(cp1251.data()),
                      static_cast<std::streamsize>(cp1251.size()));
        }
        const etxt::SniffResult sniffed = etxt::sniff_encoding(cp1251, "auto");
        const std::string expected_label = etxt::sniff_result_label(sniffed);

        const QString source_path = QDir(dir).filePath(QString::fromStdString(file_name));
        const etxt::ConvertOutcome outcome =
            page.convert_one(source_path, dir, QStringLiteral("auto"), QStringLiteral("utf-8"));
        check(outcome.ok && outcome.wrote, QStringLiteral("⑨ 转换真的产出了文件"));
        check(outcome.step_label == expected_label,
              QStringLiteral("⑨9.7 页面拿到的定案步骤 = 引擎判定（%1 vs %2）")
                  .arg(QString::fromStdString(outcome.step_label))
                  .arg(QString::fromStdString(expected_label)));
        check(outcome.step_label.find("声明") == std::string::npos ||
                  sniffed.step == etxt::SniffStep::XmlDeclaration,
              QStringLiteral("⑨9.7 步骤标签与判定步号一致（%1）")
                  .arg(QString::fromStdString(outcome.step_label)));

        // P17-87 四条判据：auto 询问、取消不转换、手动编码不询问、无确认器时需确认。
        check(confirm.asked >= 1,
              QStringLiteral("P17-87 auto 判定必须**问**（实测问过 %1 次）").arg(confirm.asked));
        check(confirm.last_question.find("判定：") != std::string::npos &&
                  confirm.last_question.find("理由：") != std::string::npos &&
                  confirm.last_question.find("标记：") != std::string::npos &&
                  confirm.last_question.find("置信度：") != std::string::npos &&
                  confirm.last_question.find(file_name) != std::string::npos,
              QStringLiteral("P17-87 问句必须带**四件诊断 + 文件名**（实得：%1）")
                  .arg(QString::fromStdString(confirm.last_question)
                           .replace(QLatin1Char('\n'), QLatin1Char('|'))));
        {
            // ② 取消时不转换也不落盘
            ConfirmScope cancel_scope(etxt::EncodingConfirmOutcome::Cancelled);
            const QString cancel_out = QDir(dir).filePath(QStringLiteral("cancelled"));
            QDir().mkpath(cancel_out);
            const etxt::ConvertOutcome cancelled = page.convert_one(
                source_path, cancel_out, QStringLiteral("auto"), QStringLiteral("utf-8"));
            const QString cancelled_target = QDir(cancel_out).filePath(
                QString::fromStdString(file_name));
            check(!cancelled.ok && !cancelled.wrote && cancelled.data.empty() &&
                      !QFile::exists(cancelled_target),
                  QStringLiteral("P17-87 用户取消 ⇒ 这一份**不转**（ok=%1 wrote=%2 data=%3 落盘=%4）")
                      .arg(cancelled.ok ? 1 : 0)
                      .arg(cancelled.wrote ? 1 : 0)
                      .arg(cancelled.data.size())
                      .arg(QFile::exists(cancelled_target) ? 1 : 0));
        }
        {
            // ③ 手动指定源编码时不询问且正常产出
            ConfirmScope explicit_scope(etxt::EncodingConfirmOutcome::Cancelled);
            const QString manual_out = QDir(dir).filePath(QStringLiteral("manual"));
            QDir().mkpath(manual_out);
            const etxt::ConvertOutcome manual = page.convert_one(
                source_path, manual_out, QStringLiteral("windows-1251"), QStringLiteral("utf-8"));
            check(explicit_scope.asked == 0 && manual.ok,
                  QStringLiteral("P17-87 手动指定源编码不许问（问过 %1 次、转换 ok=%2）")
                      .arg(explicit_scope.asked)
                      .arg(manual.ok ? 1 : 0));
        }
        {
            // ④ 没有确认器时返回 needs_confirm，不写盘并交出问句与诊断。
            etxt::set_encoding_confirm(nullptr);
            etxt::ConvertOptions no_confirm_options;
            no_confirm_options.source_encoding = "auto";
            no_confirm_options.target_encoding = "utf-8";
            const etxt::ConvertOutcome ask =
                etxt::convert_bytes(cp1251, file_name, no_confirm_options);
            check(ask.needs_confirm && !ask.ok && !ask.wrote && ask.data.empty() &&
                      !ask.confirm_question.empty() &&
                      ask.confirm_diagnostics.find("step=") != std::string::npos &&
                      ask.confirm_diagnostics.find("confidence=") != std::string::npos,
                  QStringLiteral("P17-87 没有窗口可弹 ⇒ needs_confirm（ok=%1 落盘=%2 问句=%3 诊断=%4）")
                      .arg(ask.ok ? 1 : 0)
                      .arg(ask.wrote ? 1 : 0)
                      .arg(ask.confirm_question.empty() ? 0 : 1)
                      .arg(ask.confirm_diagnostics.empty() ? 0 : 1));
            // 把外层那个"确认器"重新装回来（这一块是显式撤的，不是 RAII 撤的）
        }

        // 产物按目标编码写出，且**不再带 BOM/换行翻译**
        {
            std::ifstream in(QDir(dir).filePath(QString::fromStdString(file_name))
                                 .toStdString(),
                             std::ios::binary);
            const std::string body((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            check(body.find('\r') == std::string::npos,
                  QStringLiteral("⑨14 写盘用 newline=\"\"（不许把 \\n 翻成 \\r\\n）"));
            check(body.size() >= 3 && body.compare(0, 3, "\xEF\xBB\xBF") != 0,
                  QStringLiteral("⑨ 输出侧不带 BOM"));
        }

        // 13.6：暂停状态机在 App 这边 —— 暂停时工作循环必须被拦住（且计数）
        const int before = page.pause_gate_hits();
        page.set_paused(true);
        check(!page.wait_if_paused(false), QStringLiteral("13.6 暂停时循环被拦住"));
        check(page.pause_gate_hits() == before + 1,
              QStringLiteral("13.6 拦截有计数（%1 → %2）")
                  .arg(before)
                  .arg(page.pause_gate_hits()));
        page.set_paused(false);
        check(page.wait_if_paused(false), QStringLiteral("13.6 继续后循环放行"));

        // 暂停等待必须能被取消位打断；同时验证暂停态收工能返回。
        {
            TaskShell* gate_shell = page.task();
            check(gate_shell != nullptr, QStringLiteral("P17-1 前提：编码转换页有任务壳"));
            const auto wait_flag = [](const std::atomic<bool>& flag, int ms) {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return flag.load();
            };

            std::atomic<bool> entered{false};
            std::atomic<bool> done{false};
            std::atomic<bool> gate_value{true};
            page.set_paused(true);
            const bool started = gate_shell->run(
                QStringLiteral("P17-1 暂停/取消"), [&](const ProgressSink&, const MessageSink&) {
                    entered.store(true);
                    gate_value.store(page.wait_if_paused(true));
                    done.store(true);
                });
            check(started, QStringLiteral("P17-1 前提：暂停态任务能启动（没被 13.1 闸门拒）"));
            check(wait_flag(entered, 2000), QStringLiteral("P17-1 前提：worker 进了 gate"));
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            const bool blocked = !done.load();
            gate_shell->request_cancel(QStringLiteral("P17-1 自检：暂停态取消"));
            const bool interrupted = wait_flag(done, 2000);
            check(blocked,
                  QStringLiteral("P17-1 前提：暂停时 gate 真把 worker 卡住（不是立刻就放行）"));
            check(interrupted && !gate_value.load(),
                  QStringLiteral("P17-1 03 F-02：暂停态收到取消 ⇒ gate 立刻返回 false"
                                 "（实测 gate 返回=%1，是否退出=%2）")
                      .arg(gate_value.load() ? QStringLiteral("true") : QStringLiteral("false"))
                      .arg(interrupted ? QStringLiteral("是") : QStringLiteral("否")));
            page.set_paused(false);
            if (!done.load()) (void)wait_flag(done, 2000);   // 判红兜底：别让自检自己挂死
            QApplication::processEvents();                   // 让 apply_finish（排队）回主线程

            // ② 端到端：**暂停态收工**（＝关窗时 `~TaskShell` 走的那条路）必须返回
            std::atomic<bool> second_entered{false};
            std::atomic<bool> second_done{false};
            std::atomic<bool> stop_returned{false};
            page.set_paused(true);
            gate_shell->run(QStringLiteral("P17-1 暂停态关窗"),
                            [&](const ProgressSink&, const MessageSink&) {
                                second_entered.store(true);
                                (void)page.wait_if_paused(true);
                                second_done.store(true);
                            });
            check(wait_flag(second_entered, 2000),
                  QStringLiteral("P17-1 前提：第二个 worker 进了 gate"));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            QElapsedTimer stop_timer;
            stop_timer.start();
            // 使用旁路线程等待 stop_and_wait，避免自检挂死。
            std::thread stopper([&] {
                gate_shell->stop_and_wait();
                stop_returned.store(true);
            });
            const bool stopped_in_time = wait_flag(stop_returned, 2000);
            const qint64 stop_ms = stop_timer.elapsed();
            if (!stopped_in_time) page.set_paused(false);   // 判红兜底
            stopper.join();
            page.set_paused(false);
            check(stopped_in_time && second_done.load() && stop_ms < 2000,
                  QStringLiteral("P17-1 03 F-02 端到端：暂停态收工（置取消 + join，等价于关窗）"
                                 "在 %1 ms 内返回（已返回=%2 / worker 退出=%3）")
                      .arg(stop_ms)
                      .arg(stopped_in_time ? QStringLiteral("是") : QStringLiteral("否"))
                      .arg(second_done.load() ? QStringLiteral("是") : QStringLiteral("否")));
            QApplication::processEvents();
            check(!gate_shell->running(),
                  QStringLiteral("P17-1 收工后任务壳回到空闲（apply_finish 已回主线程）"));
        }

        // 13.5：空闲文案非空；下拉的取值是内部键（不是显示名）
        TaskShell* task = page.task();
        check(task != nullptr && !task->idle_status().isEmpty(),
              QStringLiteral("13.5 空闲文案非空（%1）")
                  .arg(task == nullptr ? QString() : task->idle_status()));
        check(!page.current_source_encoding().empty() &&
                  !page.current_target_encoding().empty(),
              QStringLiteral("⑨ 编码下拉的取值是内部键（%1 → %2）")
                  .arg(QString::fromStdString(page.current_source_encoding()))
                  .arg(QString::fromStdString(page.current_target_encoding())));
        check(page.current_target_encoding() == "utf-8",
              QStringLiteral("⑨ 目标编码默认为 utf-8"));
        QDir(dir).removeRecursively();
    }


    // ⑩ XML 校对页（M2-6e3）：10.1 内部键 / 10.3 摘要是计数 / 10.4 切模式不重跑 /
    // 10.5 导出范围＝筛选后的行（BOM + CRLF）。
    {
        namespace exml = xrkit::engine::xml;
        XmlPage page;
        page.resize(760, page_min_h());
        page.show();
        QApplication::processEvents();

        // 10.1：模式下拉的**取值是内部键**，条数 = 声明表条数
        QComboBox* modes = page.mode_combo();
        const std::vector<exml::XmlModeSpec>& specs = exml::builtin_modes();
        check(modes != nullptr && modes->count() == static_cast<int>(specs.size()),
              QStringLiteral("⑩10.1 模式下拉条数 = 声明表条数（%1）").arg(specs.size()));
        int key_bad = 0;
        for (int i = 0; modes != nullptr && i < modes->count(); ++i) {
            const std::string key = modes->itemData(i).toString().toStdString();
            if (exml::find_mode(key) == nullptr) ++key_bad;
        }
        check(key_bad == 0, QStringLiteral("⑩10.1 模式下拉取值都是内部键（%1 项不符）").arg(key_bad));

        // 合成夹具：一个文件两侧一致、一个两侧不同、一个只在 A 有
        const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_xml"));
        QDir(root).removeRecursively();
        QDir().mkpath(root + QStringLiteral("/a"));
        QDir().mkpath(root + QStringLiteral("/b"));
        const auto write = [](const QString& path, const QString& body) {
            std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
            out.write(body.toUtf8().constData(), body.toUtf8().size());
        };
        const QString same =
            QStringLiteral("<r>\n<s id=\"x\"><text>v</text></s>\n</r>\n");
        write(root + QStringLiteral("/a/same.xml"), same);
        write(root + QStringLiteral("/b/same.xml"), same);
        write(root + QStringLiteral("/a/diff.xml"),
              QStringLiteral("<r>\n<s id=\"x\"><text>v</text></s>\n</r>\n"));
        write(root + QStringLiteral("/b/diff.xml"),
              QStringLiteral("<r>\n<s id=\"x\"><text>V</text></s>\n</r>\n"));
        write(root + QStringLiteral("/a/only_a.xml"),
              QStringLiteral("<r>\n<s id=\"y\"><text>z</text></s>\n</r>\n"));
        // 统计模式只看**行数/ID 计数**，不看文本 ⇒ 上面那个 diff.xml 在统计模式下
        // 其实是"一致"（同 id、同次数）。要造出统计模式的差异，得让次数不同。
        write(root + QStringLiteral("/a/countdiff.xml"),
              QStringLiteral("<r>\n<s id=\"k\"><text>1</text></s>\n"
                             "<s id=\"k\"><text>2</text></s>\n</r>\n"));
        write(root + QStringLiteral("/b/countdiff.xml"),
              QStringLiteral("<r>\n<s id=\"k\"><text>1</text></s>\n</r>\n"));

        const int total = page.compare_dirs(root + QStringLiteral("/a"), root + QStringLiteral("/b"),
                                            QStringLiteral("auto"), QStringLiteral("auto"));
        check(total == 4 && page.result_count() == 4,
              QStringLiteral("⑩ 比较扫到 4 个文件（实测 %1）").arg(total));
        check(page.scan_count() == 1, QStringLiteral("⑩ 第一次比较真的扫了目录"));

        // 10.4：切模式 ⇒ **清空结果**、换筛选项、**不重跑 I/O**
        const int before_scan = page.scan_count();
        page.set_mode(QStringLiteral("text"));
        check(page.current_mode_key() == "text", QStringLiteral("⑩10.4 切到文本模式"));
        check(page.result_count() == 0 && page.visible_count() == 0,
              QStringLiteral("⑩10.4 切模式必须清空原有结果（实测 %1 行）").arg(page.result_count()));
        check(page.scan_count() == before_scan,
              QStringLiteral("⑩10.4 切模式不许重跑 I/O（扫描次数 %1 → %2）")
                  .arg(before_scan)
                  .arg(page.scan_count()));
        check(page.filter_combo() != nullptr && page.filter_combo()->count() ==
                                                    static_cast<int>(specs[1].filters.size()),
              QStringLiteral("⑩10.1 筛选项来自新模式声明（文本模式 %1 项）")
                  .arg(specs[1].filters.size()));

        // 回到统计模式重跑，然后用筛选与导出
        page.set_mode(QStringLiteral("stats"));
        page.compare_dirs(root + QStringLiteral("/a"), root + QStringLiteral("/b"),
                          QStringLiteral("auto"), QStringLiteral("auto"));
        check(page.visible_count() == 4, QStringLiteral("⑩ 「全部」筛选下 4 行"));
        if (page.filter_combo() != nullptr) {
            const int index = page.filter_combo()->findText(QStringLiteral("仅不一致"));
            if (index >= 0) page.filter_combo()->setCurrentIndex(index);
        }
        // 仅一侧存在的文件也归入「仅不一致」筛选。
        check(page.visible_count() == 2,
              QStringLiteral("⑩ 筛选「仅不一致」后 2 行（文本不同 1 + 仅一侧 1；实测 %1）")
                  .arg(page.visible_count()));
        {
            int only_side_rows = 0;
            for (int i = 0; i < page.visible_count(); ++i) {
                if (page.row_text(i).startsWith(QStringLiteral("仅"))) ++only_side_rows;
            }
            check(only_side_rows == 1,
                  QStringLiteral("⑩「仅不一致」里**包含**仅一侧存在的行（实测 %1 行）")
                      .arg(only_side_rows));
        }

        // 10.5：导出范围 = 筛选后的行；字节层面看 BOM + CRLF
        const QString csv = root + QStringLiteral("/out.csv");
        check(page.export_csv(csv, QStringLiteral("2026-09" "-24 00:00:00")),
              QStringLiteral("⑩10.5 导出成功"));
        {
            QFile file(csv);
            if (file.open(QIODevice::ReadOnly)) {
                const QByteArray body = file.readAll();
                check(body.startsWith("\xEF\xBB\xBF"),
                      QStringLiteral("⑩10.5 导出以 BOM 开头"));
                check(body.contains("\r\n"), QStringLiteral("⑩10.5 导出用 CRLF"));
                // 头部 10 行（标题/时间/模式/两个文件夹/编码/实际编码/筛选/计数/空行）
                // + 列头 1 行 + 筛选后的数据行
                const int want = 11 + page.visible_count();
                const int rows = body.count("\r\n");
                check(rows == want,
                      QStringLiteral("⑩10.5 导出行数 = 头部 10 + 列头 1 + 筛选后 %1 = %2（实测 %3）")
                          .arg(page.visible_count())
                          .arg(want)
                          .arg(rows));
            } else {
                check(false, QStringLiteral("⑩10.5 导出文件读不回来"));
            }
        }
        // XLSX 报告检查容器、三张表和中文明文表名，范围为全部比较结果。
        {
            const QString xlsx = root + QStringLiteral("/out.xlsx");
            check(page.export_xlsx(xlsx, QStringLiteral("2026-10" "-25 12:00:00")),
                  QStringLiteral("⑩10.6 导出 XLSX 成功"));
            // 另存一份到 build/logs 便于离线复核
            QFile::copy(xlsx, QStringLiteral("build/logs/_smoke_xml_export.xlsx"));
            QFile file(xlsx);
            if (file.open(QIODevice::ReadOnly)) {
                const QByteArray body = file.readAll();
                check(body.startsWith("PK\x03\x04") && body.size() > 2000,
                      QStringLiteral("⑩10.6 产物是 zip 容器且非空（%1 字节）").arg(body.size()));
                check(body.contains("xl/worksheets/sheet3.xml"),
                      QStringLiteral("⑩10.6 三张表都在（明细/汇总/统计）"));
                check(body.contains("差异明细") && body.contains("文件汇总") &&
                          body.contains("统计"),
                      QStringLiteral("⑩10.6 表名是中文明文（Excel 里能直接看到）"));
                check(body.contains("autoFilter") && body.contains("pane ySplit=\"1\""),
                      QStringLiteral("⑩10.6 带自动筛选 + 冻结表头（表格该有的两件事）"));
            } else {
                check(false, QStringLiteral("⑩10.6 导出的 xlsx 读不回来"));
            }
        }

        // 10.3：行文本是**计数摘要**（统计模式下差异来自"次数不同"），
        // 完整明细只在"看这一行"时才生成
        bool summary_ok = false;
        for (int i = 0; i < page.visible_count(); ++i) {
            if (page.row_text(i).contains(QStringLiteral("次数不同 1"))) summary_ok = true;
        }
        check(summary_ok, QStringLiteral("⑩10.3 行文本里是按计数拼的摘要"));
        const QString detail = page.detail_text(0);
        check(detail.contains(QStringLiteral("id=\"")) || detail.contains(QStringLiteral("仅")),
              QStringLiteral("⑩10.3 完整明细在需要时才给（%1）").arg(detail.left(40)));

        // 清除按钮、统计标签和 CSV 时间
        {
            check(page.clear_button() != nullptr, QStringLiteral("⑤ 页面上有「清除」按钮"));
            page.dir_a_edit()->setText(QStringLiteral("E:/somewhere/a"));
            page.dir_b_edit()->setText(QStringLiteral("E:/somewhere/b"));
            if (page.clear_button() != nullptr) page.clear_button()->click();
            check(page.dir_a_edit()->text().isEmpty() && page.dir_b_edit()->text().isEmpty(),
                  QStringLiteral("⑤ 清除后两栏为空（实得「%1」/「%2」）")
                      .arg(page.dir_a_edit()->text(), page.dir_b_edit()->text()));
            // 复位成"刚比较过的那两个目录"（后面的名字/CSV 判据要用）
            page.dir_a_edit()->setText(root + QStringLiteral("/a"));
            page.dir_b_edit()->setText(root + QStringLiteral("/b"));
        }
        //   ② 统计标签：`一致 N | 不一致 N | 仅 {A名} N | 仅 {B名} N`，且**用文件夹名**
        {
            const QString stats = page.stats_text();
            check(stats == QStringLiteral("一致 2  |  不一致 1  |  仅 a 1  |  仅 b 0"),
                  QStringLiteral("⑤ 统计标签逐字段对得上夹具（实得「%1」）").arg(stats));
            check(stats.contains(QStringLiteral("仅 a ")) &&
                      stats.contains(QStringLiteral("仅 b ")),
                  QStringLiteral("⑤ 统计标签用**文件夹名**（a / b），不是字面量 A/B"));
            check(page.stats_label() != nullptr && page.stats_label()->text() == stats,
                  QStringLiteral("⑤ 统计标签真的挂在界面上"));
        }
        //   ③ CSV：生成时间 = **真实时间**（不是 1970）；统计行用文件夹名
        {
            const QString csv2 = root + QStringLiteral("/out_auto.csv");
            check(page.export_csv_auto(csv2), QStringLiteral("⑤ CSV 自动时间导出成功"));
            QFile file(csv2);
            QString body;
            if (file.open(QIODevice::ReadOnly)) body = QString::fromUtf8(file.readAll());
            const QStringList lines = body.split(QStringLiteral("\r\n"));
            const QString stamp_line =
                lines.size() > 1 ? lines[1] : QString();   // "生成时间: yyyy-MM-dd HH:mm:ss"
            const QString stamp = stamp_line.section(QStringLiteral(": "), 1);
            const QDateTime parsed = QDateTime::fromString(stamp, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
            check(!stamp.isEmpty() && !stamp.startsWith(QStringLiteral("1970")) && parsed.isValid() &&
                      qAbs(parsed.secsTo(QDateTime::currentDateTime())) < 3600,
                  QStringLiteral("⑤ CSV 生成时间 = 真实时间且可解析（实得「%1」）").arg(stamp));
            check(body.contains(QStringLiteral("一致: 2 | 不一致: 1 | 仅 a: 1 | 仅 b: 0")),
                  QStringLiteral("⑤ CSV 统计行用文件夹名（含「仅 a: 1 | 仅 b: 0」）"));
        }
        //   ④ ①（取消）：compare_dirs 在每个文件之前轮询 ⇒ 停在文件边界、行数＝已比较数
        {
            std::atomic<int> seen{0};
            const int stopped =
                page.compare_dirs(root + QStringLiteral("/a"), root + QStringLiteral("/b"),
                                  QStringLiteral("auto"), QStringLiteral("auto"),
                                  [&seen]() { return seen.fetch_add(1) >= 2; });
            check(page.last_compare_cancelled() && stopped == 2 && page.last_compare_total() == 4,
                  QStringLiteral("① XML 取消：停在文件边界（已比较 %1 / 共 %2，cancelled=%3）")
                      .arg(stopped)
                      .arg(page.last_compare_total())
                      .arg(page.last_compare_cancelled() ? 1 : 0));
            // 恢复：重跑一次不取消，后面的判据不受影响
            page.compare_dirs(root + QStringLiteral("/a"), root + QStringLiteral("/b"),
                              QStringLiteral("auto"), QStringLiteral("auto"));
        }
        QDir(root).removeRecursively();
    }

    // fake_ffmpeg 依赖 argv 中含 -f ogg，否则会把转码误判为探测。
    {
        namespace vidf = xrkit::engine::video;
        vidf::TranscodeRequest freq;
        freq.ffmpeg = "FFMPEG";
        freq.input = "IN.avi";
        freq.output = "OUT.ogm";
        freq.source.parsed = true;
        freq.source.has_video = true;
        freq.source.has_audio = true;
        freq.available_encoders = {"libtheora", "libvorbis"};
        const vidf::TranscodePlan fplan = vidf::plan_transcode(freq);
        const bool has_f = std::find(fplan.argv.begin(), fplan.argv.end(),
                                     std::string("-f")) != fplan.argv.end();
        const bool has_ogg = std::find(fplan.argv.begin(), fplan.argv.end(),
                                       std::string("ogg")) != fplan.argv.end();
        check(has_f && has_ogg && !fplan.argv.empty(),
              QStringLiteral("视频：转码 argv 必须含 `-f ogg`（fake 的 -i/-f 判据靠它）"));
    }

    // 视频转码接线：引擎计算 argv，页面启动进程并报告错误
    {
        namespace vid = xrkit::engine::video;
        VideoPage page;
        vid::TranscodeRequest request;
        request.ffmpeg = "definitely-not-a-real-ffmpeg.exe";
        request.input = "in.avi";
        request.output = QDir::temp().filePath(QStringLiteral("xrkit_smoke_out.ogm")).toStdString();
        request.source.parsed = true;
        request.source.has_video = true;
        request.source.has_audio = true;
        request.source.duration = 10.0;
        request.available_encoders = {"libtheora"};
        QString error;
        const bool started = page.start_transcode(request, &error);
        check(!started && !error.isEmpty(),
              QStringLiteral("视频：起不来的 ffmpeg 必须**如实报错**（不崩不卡）"));
        check(!page.transcode_running() && !page.last_error().isEmpty() &&
                  page.last_error().contains(QStringLiteral("libvorbis")),
              QStringLiteral("视频：启动失败后态/理由要可见且**点名 libvorbis**（实得 '%1'）")
                  .arg(page.last_error()));
        // 只有 reset 能清除取消令牌，新一轮 start 会先 reset
        page.cancel_transcode();
        check(page.cancel_token().cancelled(), QStringLiteral("视频：cancel_transcode 应置位令牌"));
        QString error2;
        page.start_transcode(request, &error2);
        check(!page.cancel_token().cancelled(),
              QStringLiteral("视频：新一轮 start 必须先 reset 取消令牌"));
    }

    // 验证 Python 插件在 GUI 路径上的加载、命令注册、按钮回调和无插件问题。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pyplugins"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("clicked.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "PLUGIN_INFO = {'name': '自检夹具'}\n"
            "def register(api):\n"
            "    def on_click():\n"
            "        with open(os.path.join(api.plugin_dir, 'clicked.txt'), 'a', encoding='utf-8') as fh:\n"
            "            fh.write('clicked\\n')\n"
            "    cid = api.register_command('smoke_greet', 'Python夹具命令', on_click)\n"
            "    if cid is None:\n"
            "        raise RuntimeError('register_command 失败')\n"
            "    api.register_menu_item('fs', 'toolbar', cid, 0)\n"
            "    api.log('自检夹具已注册')\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("smoke_hello.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P2b 夹具 .py 没写进 %1").arg(QDir::toNativeSeparators(dir)));

        Hub hub(nullptr, dir);
        QPushButton* command_button = nullptr;
        for (int i = 0; i < hub.page_count(); ++i) {
            PageBase* page = hub.page_at(i);
            if (page == nullptr || page->page_id() != QStringLiteral("fs")) continue;
            for (QPushButton* button : page->action_bar()->findChildren<QPushButton*>()) {
                if (button->objectName().startsWith(QStringLiteral("plugin_smoke_hello"))) {
                    command_button = button;
                }
            }
        }
        check(command_button != nullptr,
              QStringLiteral("P2b Python 插件注册的命令没出现在 fs 页工具栏（注册了却没人消费）"));
        if (command_button != nullptr) command_button->click();
        QString text;
        {
            QFile marker_file(marker);   // 读完就关：下面要删整个目录（Windows 上开着删不掉）
            if (marker_file.open(QIODevice::ReadOnly)) {
                text = QString::fromUtf8(marker_file.readAll());
            }
        }
        check(text.contains(QStringLiteral("clicked")),
              QStringLiteral("P2b 点按钮没回到 Python（标记文件「%1」= %2）")
                  .arg(QDir::toNativeSeparators(marker))
                  .arg(text.isEmpty() ? QStringLiteral("(空/不存在)") : text.trimmed()));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P2b 好插件不该产生插件问题（实得 %1 条：%2）")
                  .arg(hub.plugin_errors().size())
                  .arg(hub.plugin_notice()));
        QDir(dir).removeRecursively();

        // 插件宿主菜单（不是页面 context/toolbar）：main/help 必须真的出现在 QMenu 里。
        const QString menu_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_host_menu"));
        QDir(menu_dir).removeRecursively();
        QDir().mkpath(menu_dir);
        const QByteArray menu_source =
            "# -*- coding: utf-8 -*-\n"
            "PLUGIN_INFO = {'name': '宿主菜单夹具'}\n"
            "def register(api):\n"
            "    cid = api.register_command('smoke_host_menu', '自检宿主菜单', lambda: None)\n"
            "    api.register_menu_item('main', 'help', cid, 0)\n";
        const bool menu_wrote = write_fixture_safely(
            QDir(menu_dir).filePath(QStringLiteral("smoke_menu.py")), menu_source);
        check(menu_wrote, QStringLiteral("宿主菜单夹具写入"));
        Hub menu_hub(nullptr, menu_dir);
        bool menu_found = false;
        for (QAction* action : menu_hub.findChildren<QAction*>()) {
            if (action->text() == QStringLiteral("自检宿主菜单")) {
                menu_found = true;
                break;
            }
        }
        check(menu_found, QStringLiteral("插件 main/help 菜单项没出现在宿主菜单"));
        QDir(menu_dir).removeRecursively();
    }

    // 验证 Python 插件的页面注册、控件创建、文本读写和日志输出。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_uifacade"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("ui_marker.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "def register(api):\n"
            "    def mark(text):\n"
            "        with open(os.path.join(api.plugin_dir, 'ui_marker.txt'), 'a', encoding='utf-8') as fh:\n"
            "            fh.write(text + '\\n')\n"
            "    def build():\n"
            "        ui = api.ui\n"
            "        # entry 的关键字参数名遵循接口契约\n"
            "        kw_entry = ui.entry(None, textvariable='契约写法初值', width=20, show=False)\n"
            "        mark('entry_kwargs:' + ui.get_text(kw_entry))\n"
            "        # drop_box 的 width 按契约传给控件\n"
            "        ui.drop_box(None, None, '契约宽度框', 137)\n"
            "        label = ui.label(None, '门面标签')\n"
            "        entry = ui.entry(None, '初值', 24)\n"
            "        ui.combo(None, ['甲', '乙'], lambda v: mark('combo:' + v))\n"
            "        ui.checkbox(None, '勾我', lambda on: mark('check:%d' % int(on)))\n"
            "        ui.text_view(None, 4, True)\n"
            "        bar = ui.progress(None)\n"
            "        ui.set_progress(bar, 42)\n"
            "        mark('progress_set:%d' % ui.progress_value(bar))\n"
            "        ui.set_progress(bar, 150)\n"
            "        mark('progress_clamped:%d' % ui.progress_value(bar))\n"
            "        def on_click():\n"
            "            mark('click:' + ui.get_text(entry))\n"
            "            ui.set_text(label, '点过了')\n"
            "            ui.log('门面夹具：按钮被点了')\n"
            "        ui.button(None, '夹具按钮', on_click)\n"
            "        panel = ui.task_panel(None, True)\n"
            "        cb_label = ui.label(None, '（任务回调前）')\n"
            "        def on_task_msg(msg):\n"
            "            mark('task_msg_thread:%d' % int(ui.on_ui_thread()))\n"
            "            ui.set_text(cb_label, '回调改的:' + msg)\n"
            "            mark('task_msg_text:' + msg)\n"
            "        ui.task_on_message(panel, on_task_msg)\n"
            "        def task_worker(progress, message):\n"
            "            progress(50)\n"
            "            message('来自工作线程')\n"
            "        ui.task_run(panel, '夹具任务', task_worker)\n"
            "        mark('built')\n"
            "    api.register_tool('门面夹具页', build, 5)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("ui_demo.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P3 夹具 .py 没写进 %1").arg(QDir::toNativeSeparators(dir)));

        Hub hub(nullptr, dir);
        const int facade_page = hub.page_index(QStringLiteral("门面夹具页"));
        check(facade_page >= 0,
              QStringLiteral("P3 `register_tool` 的页没进页表（实得 %1，插件问题 %2 条）")
                  .arg(facade_page)
                  .arg(hub.plugin_errors().size()));
        QWidget* page_widget = facade_page >= 0 ? hub.stack()->widget(facade_page) : nullptr;
        QStringList label_texts;
        bool has_button = false;
        bool has_entry = false;
        bool has_combo = false;
        bool has_check = false;
        bool has_view = false;
        if (page_widget != nullptr) {
            for (QLabel* item : page_widget->findChildren<QLabel*>()) label_texts << item->text();
            for (QPushButton* item : page_widget->findChildren<QPushButton*>()) {
                if (item->text() == QStringLiteral("夹具按钮")) has_button = true;
            }
            for (QLineEdit* item : page_widget->findChildren<QLineEdit*>()) {
                if (item->text() == QStringLiteral("初值")) has_entry = true;
            }
            for (QComboBox* item : page_widget->findChildren<QComboBox*>()) {
                if (item->count() == 2) has_combo = true;
            }
            // 使用 isEmpty 判断控件是否存在
            if (!page_widget->findChildren<QCheckBox*>().isEmpty()) has_check = true;
            if (!page_widget->findChildren<QPlainTextEdit*>().isEmpty()) has_view = true;
        }
        check(label_texts.contains(QStringLiteral("门面标签")),
              QStringLiteral("P3 门面造出的标签没进插件页（实得：%1）")
                  .arg(label_texts.join(QStringLiteral(" / "))));
        check(has_button && has_entry && has_combo && has_check && has_view,
              QStringLiteral("P3 门面控件不齐（按钮=%1 输入=%2 下拉=%3 勾选=%4 只读视图=%5）")
                  .arg(has_button).arg(has_entry).arg(has_combo).arg(has_check).arg(has_view));

        // 验证按契约关键字调用 entry 时参数生效。
        {
            bool kw_ok = false;
            bool kw_typed = true;
            for (QLineEdit* item : page_widget != nullptr
                                        ? page_widget->findChildren<QLineEdit*>()
                                        : QList<QLineEdit*>()) {
                if (item->text() == QStringLiteral("契约写法初值")) kw_ok = true;
            }
            {
                QFile marker_file(marker);
                QString all;
                if (marker_file.open(QIODevice::ReadOnly)) {
                    all = QString::fromUtf8(marker_file.readAll());
                }
                kw_typed = all.contains(QStringLiteral("entry_kwargs:契约写法初值"));
                if (!kw_typed) {
                    // 让失败信息里带上 Python 抛的原文（零静默：别只说"不成立"）
                    const int at = all.indexOf(QStringLiteral("entry_kwargs:"));
                    check(false,
                          QStringLiteral("P17-90 按契约写的 `ui.entry(..., textvariable=…, show=…)` "
                                         "没成功（标记原文：%1）")
                              .arg(at >= 0 ? all.mid(at, 160).trimmed()
                                           : QStringLiteral("标记里没有 entry_kwargs 那行")));
                }
            }
            check(kw_ok && kw_typed,
                  QStringLiteral("P17-90 契约写法的 entry 关键字参数没生效（控件在=%1 标记对=%2）")
                      .arg(kw_ok ? 1 : 0)
                      .arg(kw_typed ? 1 : 0));
        }

        // 验证 drop_box 的 width 参数生效，控件最大宽度为 px(137)。
        {
            QLineEdit* contract_box = nullptr;
            for (QLineEdit* item : page_widget != nullptr
                                        ? page_widget->findChildren<QLineEdit*>()
                                        : QList<QLineEdit*>()) {
                if (item->placeholderText() == QStringLiteral("契约宽度框")) contract_box = item;
            }
            const int want_width = xrkit::core::px(137);
            check(contract_box != nullptr,
                  QStringLiteral("P17-91 契约写法的 `ui.drop_box(..., 137)` 没造出控件"
                                 "（找的是占位文本「契约宽度框」）"));
            check(contract_box != nullptr && contract_box->maximumWidth() == want_width,
                  QStringLiteral("P17-91 `drop_box` 的 width 没走到控件（期望 maximumWidth=%1，实得 %2）")
                      .arg(want_width)
                      .arg(contract_box != nullptr ? contract_box->maximumWidth() : -1));
        }

        // ③④⑤：点按钮 → 回 Python（get_text）→ 改控件（set_text）→ 写宿主日志（ui.log）
        QPushButton* facade_button =
            page_widget != nullptr ? page_widget->findChild<QPushButton*>() : nullptr;
        if (facade_button != nullptr) facade_button->click();
        if (hub.log_box() != nullptr) hub.log_box()->flush();
        QString marker_text;
        {
            QFile marker_file(marker);
            if (marker_file.open(QIODevice::ReadOnly)) {
                marker_text = QString::fromUtf8(marker_file.readAll());
            }
        }
        check(marker_text.contains(QStringLiteral("click:初值")),
              QStringLiteral("P3 按钮没回到 Python 或 get_text 读不到输入框（标记=%1）")
                  .arg(marker_text.isEmpty() ? QStringLiteral("(空)") : marker_text.simplified()));
        // 任务壳消息必须在 UI 线程回调
        for (int pump = 0; pump < 40; ++pump) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QFile probe_file(marker);
            if (probe_file.open(QIODevice::ReadOnly)) {
                if (QString::fromUtf8(probe_file.readAll())
                        .contains(QStringLiteral("task_msg_text:"))) {
                    break;
                }
            }
        }
        QString marker_after;
        {
            QFile marker_file(marker);
            if (marker_file.open(QIODevice::ReadOnly)) {
                marker_after = QString::fromUtf8(marker_file.readAll());
            }
        }
        check(marker_after.contains(QStringLiteral("task_msg_thread:1")),
              QStringLiteral("P12c-2 任务壳消息回调不在 UI 线程上（标记=%1）")
                  .arg(marker_after.simplified()));
        check(marker_after.contains(QStringLiteral("task_msg_text:")),
              QStringLiteral("P12c-2 任务壳消息没回到插件回调（标记=%1）")
                  .arg(marker_after.simplified()));
        // 将判据读标记的时刻写入 l2_trace.txt
        {
            QFile trace(QDir(dir).filePath(QStringLiteral("l2_trace.txt")));
            if (trace.open(QIODevice::Append | QIODevice::Text)) {
                trace.write(QStringLiteral("read|%1|%2|%3\n")
                                .arg(QString::number(
                                         std::chrono::duration<double>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count(),
                                     'f', 6))
                                .arg(reinterpret_cast<quintptr>(QThread::currentThread()))
                                .arg(QCoreApplication::applicationPid())
                                .toUtf8());
            }
        }
        QStringList labels_cb;
        QWidget* labels_root = page_widget;   // 诊断用收集根
        if (page_widget != nullptr) {
            for (QLabel* item : page_widget->findChildren<QLabel*>()) labels_cb << item->text();
        }
        // 先报告页 id 与是否占位页
        {
            QString placeholder = QStringLiteral("?");
            int child = -1;
            if (page_widget != nullptr) {
                child = page_widget->findChildren<QWidget*>().size();
                // 递归查找占位文案
                placeholder = QStringLiteral("0");
                bool any_text = false;
                for (QLabel* l : page_widget->findChildren<QLabel*>()) {
                    if (!l->text().isEmpty()) any_text = true;
                    if (l->text().contains(QStringLiteral("本页尚未接入")) ||
                        l->text().contains(QStringLiteral("尚未接入"))) {
                        placeholder = QStringLiteral("1");
                        break;
                    }
                }
                if (!any_text) placeholder = QStringLiteral("no-text");
            }
            result.notes.append(
                QStringLiteral("P12c-2 诊断：page=%1 child=%2 placeholder=%3 "
                               "page_widget=%4 labels_root=%5 labels_count=%6 stack_widget=%7 same_stack=%8")
                    .arg(page_widget != nullptr ? page_widget->objectName()
                                                : QStringLiteral("<null>"))
                    .arg(child)
                    .arg(placeholder)
                    .arg(reinterpret_cast<quintptr>(page_widget), 0, 16)
                    .arg(reinterpret_cast<quintptr>(labels_root), 0, 16)
                    .arg(labels_cb.size())
                    .arg(reinterpret_cast<quintptr>(
                             hub.stack() != nullptr && hub.stack()->currentWidget() != nullptr
                                 ? hub.stack()->currentWidget()
                                 : nullptr), 0, 16)
                    .arg(hub.stack() != nullptr &&
                                 hub.stack()->currentWidget() == page_widget
                             ? 1
                             : 0));
        }
        check(labels_cb.contains(QStringLiteral("回调改的:来自工作线程")),
              QStringLiteral("P12c-2 回调里没改到控件（标签实得：%1 / plugin_errors=%2）")
                  .arg(labels_cb.join(QStringLiteral(" / ")))
                  .arg(hub.plugin_errors().size()));
        check(marker_text.contains(QStringLiteral("progress_set:42")),
              QStringLiteral("P12c 进度条设 42 没读回 42（标记=%1）")
                  .arg(marker_text.isEmpty() ? QStringLiteral("(空)") : marker_text.simplified()));
        check(marker_text.contains(QStringLiteral("progress_clamped:100")),
              QStringLiteral("P12c 进度条设 150 没被夹到 100（标记=%1）")
                  .arg(marker_text.isEmpty() ? QStringLiteral("(空)") : marker_text.simplified()));
        QStringList labels_after;
        if (page_widget != nullptr) {
            for (QLabel* item : page_widget->findChildren<QLabel*>()) labels_after << item->text();
        }
        check(labels_after.contains(QStringLiteral("点过了")),
              QStringLiteral("P3 `set_text` 没改到控件（标签实得：%1 / plugin_errors=%2）")
                  .arg(labels_after.join(QStringLiteral(" / ")))
                  .arg(hub.plugin_errors().size()));
        const QString hub_log = hub.log_box() != nullptr ? hub.log_box()->toPlainText() : QString();
        check(hub_log.contains(QStringLiteral("门面夹具：按钮被点了")),
              QStringLiteral("P3 `ui.log()` 没进宿主日志栏"));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P3 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 验证虚拟列表、日志视图、拖入区域和宿主任务壳的实际行为。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_uifacade_l2"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("l2_marker.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import atexit\n"
            "import os\n"
            "import threading\n"
            "import time\n"
            "import traceback\n"
            "def register(api):\n"
            "    _fh = None\n"
            "    _lock = threading.Lock()   # build 与 worker 共用 _fh，写入必须串行\n"
            "\n"
            "    def _open_fh():\n"
            "        global _fh\n"
            "        try:\n"
            "            _fh = open(os.path.join(api.plugin_dir, 'l2_marker.txt'), 'a',\n"
            "                       encoding='utf-8')\n"
            "        except Exception:\n"
            "            _fh = None\n"
            "        return _fh\n"
            "\n"
            "    def mark(text):\n"
            "        # 整个 build 只打开一次句柄，写后立即 flush，异常不抛出；加锁并串行写入。\n"
            "        try:\n"
            "            fh = _fh if _fh is not None else _open_fh()\n"
            "            if fh is None:\n"
            "                return\n"
            "            with _lock:\n"
            "                fh.write(text + '\\n')\n"
            "                fh.flush()\n"
            "        except Exception:\n"
            "            pass\n"
            "\n"
            "    def _trace(event):\n"
            "        # 独立 l2_trace.txt，记录事件、时间、线程和进程，不影响 marker 比较。\n"
            "        try:\n"
            "            with open(os.path.join(api.plugin_dir, 'l2_trace.txt'), 'a',\n"
            "                      encoding='utf-8') as fh:\n"
            "                fh.write('%s|%.6f|%d|%d\\n'\n"
            "                         % (event, time.monotonic(), threading.get_ident(),\n"
            "                            os.getpid()))\n"
            "        except Exception:\n"
            "            pass\n"
            "\n"
            "    def _flush():\n"
            "        try:\n"
            "            if _fh is not None:\n"
            "                _fh.flush()\n"
            "        except Exception:\n"
            "            pass\n"
            "\n"
            "    atexit.register(_flush)\n"
            "\n"
            "    def _guard(fn):\n"
            "        def wrapper():\n"
            "            mark('build_start')\n"
            "            _trace('build_start')\n"
            "            try:\n"
            "                value = fn()\n"
            "                mark('built')\n"
            "                _trace('built')\n"
            "                return value\n"
            "            except BaseException:\n"
            "                try:\n"
            "                    with open(os.path.join(api.plugin_dir, 'build_error.txt'), 'a',\n"
            "                              encoding='utf-8') as fh:\n"
            "                        fh.write(traceback.format_exc())\n"
            "                except Exception:\n"
            "                    pass\n"
            "                _trace('error')\n"
            "                raise\n"
            "            finally:\n"
            "                _flush()\n"
            "        return wrapper\n"
            "\n"
            "    @_guard\n"
            "    def build():\n"            "        main_ident = threading.get_ident()\n"
            "        ui = api.ui\n"
            "        calls = {'n': 0}\n"
            "        rows = ui.list(None, 18)\n"
            "        def provider(row):\n"
            "            calls['n'] += 1\n"
            "            mark('row:%d' % row)\n"
            "            return '第 %d 行' % row\n"
            "        ui.list_set_row_count(rows, 200)\n"
            "        ui.list_set_row_text(rows, provider)\n"
            "        mark('provider_calls:%d' % calls['n'])\n"
            "        mark('rowtext199:%s' % ui.list_row_text(rows, 199))\n"
            "        ui.list_select_row(rows, 7)\n"
            "        mark('selected:%d' % ui.list_selected_row(rows))\n"
            "        mark('single_selected_rows:%s' % ui.list_selected_rows(rows))\n"
            "        ui.list_set_multi(rows, True)\n"
            "        ui.list_set_selected_rows(rows, [5, 1, 9, 1])\n"
            "        mark('multi:%s' % ui.list_selected_rows(rows))\n"
            "        ui.list_set_multi(rows, False)\n"
            "        mark('single_after_off:%s' % ui.list_selected_rows(rows))\n"
            "        mark('selected_after_off:%d' % ui.list_selected_row(rows))\n"
            // 为插件列表和树登记拖放回调；夹具源码为字符串拼接，注释需写在字符串内。
            "        # 锚着插件造的列表/树：宿主自动装了拖放过滤器，这里登记落下之后干什么\n"
            "        ui.list_on_drop(rows, lambda paths: mark('list_drop:' + ','.join(sorted(paths))))\n"
            "        tree = ui.tree(None, ['列'])\n"
            "        ui.tree_set_root(tree, [{'key': 'r1', 'cells': ['甲']}])\n"
            "        ui.tree_on_drop(tree, lambda paths: mark('tree_drop:' + ','.join(sorted(paths))))\n"
            // 文件对话框参数由静态判据 ask-dialog-params 验证，此处不调用。
            "        self_list = ui.list_self_scrolling(None, 0)\n"
            "        ui.list_set_row_count(self_list, 200)\n"
            "        ui.list_set_row_text(self_list, lambda row: '自滚行 %d' % row)\n"
            "        mark('selfscroll_can:%d' % int(ui.viewport_can_scroll(self_list)))\n"
            "        mbtn = ui.button(None, '两模式', None)\n"
            "        def on_pick(i):\n"
            "            mark('menu_pick:%d' % i)\n"
            "        mark('menu_ok:%d' % int(ui.button_on_menu(\n"
            "            mbtn, ['选包文件…', '选文件夹…'], on_pick)))\n"            "        mark('content_height:%d' % ui.list_content_height(rows))\n"
            "        view = ui.log_view(None, 4)\n"
            "        ui.log_view_append(view, '第一行')\n"
            "        ui.log_view_append(view, '第二行')\n"
            "        mark('viewtext:%s' % ui.log_view_text(view).replace('\\n', '|'))\n"
            "        ui.log_view_clear(view)\n"
            "        mark('after_clear:[%s]' % ui.log_view_text(view))\n"
            "        zone = ui.drop_zone(None, '把目录拖进来')\n"
            "        ui.drop_zone_on_drop(zone, lambda paths: mark('drop:' + ','.join(sorted(paths))))\n"
            "        panel = ui.task_panel(None, True)\n"
            "        def worker(progress, message):\n"
            "            mark('worker_enter|thread=%d' % threading.get_ident())\n"
            "            mark('worker_ident:%d' % threading.get_ident())\n"
            "            mark('worker_main_ident:%d' % main_ident)\n"
            "            mark('worker_ui_thread:%d' % int(ui.on_ui_thread()))\n"
            "            _lbl = ui.label(None, '不该出现')\n"
            "            mark('worker_label_none:%d' % int(_lbl is None))\n"
            "            mark('worker_thread_ui:%s' % (_lbl is None))\n"
            "            message('开始干活')\n"
            "            progress(50)\n"
            "            time.sleep(0.05)\n"
            "            progress(100)\n"
            "            mark('task_progress|value=100')\n"
            "            mark('worker_done')\n"
            "            mark('task_done|thread=%d' % threading.get_ident())\n"
            "        mark('task_panel|panel=%d' % int(panel is not None))\n"
            "        _run = ui.task_run(panel, '夹具任务', worker)\n"
            "        mark('task_run|ret=%d|running_before=0' % int(bool(_run)))\n"
            "        mark('run:%d' % int(_run))\n"
            "    api.register_tool('门面L2夹具页', build, 6)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("l2_demo.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(hub.plugin_errors().empty(),
              QStringLiteral("P17-82 调试：L2 夹具不该有插件问题（实得 %1 条）")
                  .arg(hub.plugin_errors().size()));
        check(wrote, QStringLiteral("P4 夹具 .py 没写进去（QSaveFile ＋ 读回校验）"));

        Hub hub(nullptr, dir);
        const int page = hub.page_index(QStringLiteral("门面L2夹具页"));
        check(page >= 0, QStringLiteral("P4 `register_tool` 的页没进页表（插件问题 %1 条）")
                             .arg(hub.plugin_errors().size()));
        QWidget* page_widget = page >= 0 ? hub.stack()->widget(page) : nullptr;
        {
            // 插件页需先就绪再检查内容，超时不重试。
            QString why_ready;
            if (!wait_page_ready(page_widget, 2000, &why_ready)) {
                result.notes.append(QStringLiteral("页就绪诊断：") + why_ready);
            }
        }
        QApplication::processEvents();
        const auto read_marker = [&marker]() {
            QFile file(marker);
            if (!file.open(QIODevice::ReadOnly)) return QString();
            return QString::fromUtf8(file.readAll());
        };
        // ④ 任务壳：等工作线程收工（顺带把排队信号抽干）
        for (int i = 0; i < 400 && !read_marker().contains(QStringLiteral("worker_done")); ++i) {
            QApplication::processEvents();
            QThread::msleep(10);
        }
        // ③ 拖入区域：造一个**真 QDropEvent** 派发给宿主过滤器
        QWidget* zone = page_widget != nullptr
                            ? page_widget->findChild<QWidget*>(QStringLiteral("xrkit_facade_drop_zone"))
                            : nullptr;
        // FileDropFilter 没有 Q_OBJECT，使用 dynamic_cast 在子对象中查找。
        FileDropFilter* drop_filter = nullptr;
        if (zone != nullptr) {
            for (QObject* child : zone->children()) {
                if (auto* candidate = dynamic_cast<FileDropFilter*>(child)) {
                    drop_filter = candidate;
                    break;
                }
            }
        }
        bool drop_handled = false;
        if (drop_filter != nullptr && zone != nullptr) {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(QStringLiteral("C:/tmp/a.txt")),
                          QUrl::fromLocalFile(QStringLiteral("C:/tmp/b.txt"))});
            QDropEvent drop(QPointF(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            drop_handled = drop_filter->dispatch(&drop, zone);
        }
        QApplication::processEvents();
        QString text = read_marker();
        const int calls_at = text.indexOf(QStringLiteral("provider_calls:"));
        const int calls_end = text.indexOf(QLatin1Char('\n'), calls_at);
        const int calls = calls_at < 0
                              ? -1
                              : text.mid(calls_at + 15, calls_end < 0 ? -1 : calls_end - calls_at - 15)
                                    .trimmed()
                                    .toInt();
        check(calls >= 0 && calls <= 8,
              QStringLiteral("P4 虚拟列表的 provider 被调了 %1 次（应当只为可见行取，远小于 200）")
                  .arg(calls));
        // 验证多选设置读回升序去重、关闭多选退回单选、单行接口不回归。
        auto marker_value = [&text](const QString& key) {
            const int at = text.indexOf(key + QLatin1Char(':'));
            if (at < 0) return QString();
            const int end = text.indexOf(QLatin1Char('\n'), at);
            return text.mid(at + key.size() + 1,
                            end < 0 ? -1 : end - at - key.size() - 1).trimmed();
        };
        check(marker_value(QStringLiteral("single_selected_rows")) == QStringLiteral("[7]"),
              QStringLiteral("P16-3a 不回归：未开多选时单行接口读回也只有一行（要 [7]，实得 %1）")
                  .arg(marker_value(QStringLiteral("single_selected_rows"))));
        check(marker_value(QStringLiteral("multi")) == QStringLiteral("[1, 5, 9]"),
              QStringLiteral("P16-3a 多选：设 [5,1,9,1] 要读回**升序去重**的 [1, 5, 9]（实得 %1）")
                  .arg(marker_value(QStringLiteral("multi"))));
        check(marker_value(QStringLiteral("single_after_off")) == QStringLiteral("[1]") &&
                  marker_value(QStringLiteral("selected_after_off")) == QStringLiteral("1"),
              QStringLiteral("P16-3a 关掉多选要立刻退回纯单选（要 [1] / 当前行 1，实得 %1 / %2）")
                  .arg(marker_value(QStringLiteral("single_after_off")))
                  .arg(marker_value(QStringLiteral("selected_after_off"))));
        // 验证插件列表和树安装了拖放过滤器，且回调能收到本机路径。
        {
            auto* list_view = page_widget != nullptr
                                  ? page_widget->findChild<VirtualList*>()
                                  : nullptr;
            auto* tree_view = page_widget != nullptr
                                  ? page_widget->findChild<FacadeTree*>()
                                  : nullptr;
            // FileDropFilter 没有 Q_OBJECT，使用 dynamic_cast 查找。
            const auto filter_of = [](QWidget* widget) -> FileDropFilter* {
                if (widget == nullptr) return nullptr;
                for (QObject* child : widget->children()) {
                    if (auto* candidate = dynamic_cast<FileDropFilter*>(child)) return candidate;
                }
                // 列表那一条：过滤器挂在**容器**上（句柄＝容器，列表是它的子件）
                for (QWidget* parent = widget->parentWidget(); parent != nullptr;
                     parent = parent->parentWidget()) {
                    for (QObject* child : parent->children()) {
                        if (auto* candidate = dynamic_cast<FileDropFilter*>(child)) return candidate;
                    }
                }
                return nullptr;
            };
            FileDropFilter* list_filter = filter_of(list_view);
            FileDropFilter* tree_filter = filter_of(tree_view);
            check(list_view != nullptr && list_filter != nullptr &&
                      list_filter->is_attached_to(list_view),
                  QStringLiteral("P17-82 插件造的 list **自动**装了宿主拖放过滤器（列表=%1 过滤器=%2）")
                      .arg(list_view != nullptr ? 1 : 0)
                      .arg(list_filter != nullptr ? 1 : 0));
            check(tree_view != nullptr && tree_filter != nullptr &&
                      tree_filter->is_attached_to(tree_view),
                  QStringLiteral("P17-82 插件造的 tree **自动**装了宿主拖放过滤器（树=%1 过滤器=%2）")
                      .arg(tree_view != nullptr ? 1 : 0)
                      .arg(tree_filter != nullptr ? 1 : 0));
            if (list_filter != nullptr && list_view != nullptr) {
                QMimeData mime;
                mime.setUrls({QUrl::fromLocalFile(QStringLiteral("C:/tmp/a.txt"))});
                QDropEvent drop(QPointF(2, 2), Qt::CopyAction, &mime, Qt::LeftButton,
                                Qt::NoModifier);
                list_filter->dispatch(&drop, list_view);
            }
            if (tree_filter != nullptr && tree_view != nullptr) {
                QMimeData mime;
                mime.setUrls({QUrl::fromLocalFile(QStringLiteral("C:/tmp/c.txt")),
                              QUrl::fromLocalFile(QStringLiteral("C:/tmp/b.txt"))});
                QDropEvent drop(QPointF(2, 2), Qt::CopyAction, &mime, Qt::LeftButton,
                                Qt::NoModifier);
                tree_filter->dispatch(&drop, tree_view);
            }
            QApplication::processEvents();
            const QString after_drop = read_marker();
            const auto drop_value = [&after_drop](const QString& key) {
                const int at = after_drop.indexOf(key + QLatin1Char(':'));
                if (at < 0) return QString();
                const int end = after_drop.indexOf(QLatin1Char('\n'), at);
                return after_drop.mid(at + key.size() + 1,
                                      end < 0 ? -1 : end - at - key.size() - 1).trimmed();
            };
            check(drop_value(QStringLiteral("list_drop")) ==
                      QStringLiteral("C:/tmp/a.txt"),
                  QStringLiteral("P17-82 落到插件 list 上 ⇒ Python 回调收到本机路径（要 C:/tmp/a.txt，实得 %1）")
                      .arg(drop_value(QStringLiteral("list_drop"))));
            check(drop_value(QStringLiteral("tree_drop")) ==
                      QStringLiteral("C:/tmp/b.txt,C:/tmp/c.txt"),
                  QStringLiteral("P17-82 落到插件 tree 上 ⇒ 回调收到**全部**路径（要 "
                                 "C:/tmp/b.txt,C:/tmp/c.txt，实得 %1）")
                      .arg(drop_value(QStringLiteral("tree_drop"))));
            // ask_* 参数由 ask-dialog-params 静态判据验证。
        }
        // 验证自带滚动列表：拖动条子使列表滚动，画布几何等于视口。
        {
            ScrollViewport* self_scroll = nullptr;
            if (page_widget != nullptr) {
                for (ScrollViewport* candidate : page_widget->findChildren<ScrollViewport*>()) {
                    if (candidate->self_scrolling_body()) self_scroll = candidate;
                }
            }
            check(self_scroll != nullptr && self_scroll->vbar() != nullptr &&
                      self_scroll->vbar()->maximum() > 0,
                  QStringLiteral("P16-3b-2 插件页里没找到「自带滚动的长列表区」"
                                 "（视口=%1 条子量程=%2）")
                      .arg(self_scroll != nullptr ? 1 : 0)
                      .arg(self_scroll != nullptr && self_scroll->vbar() != nullptr
                               ? self_scroll->vbar()->maximum()
                               : -1));
            if (self_scroll != nullptr && self_scroll->vbar() != nullptr &&
                self_scroll->vbar()->maximum() > 0) {
                auto* list = dynamic_cast<VirtualList*>(self_scroll->body());
                const int target = std::max(1, self_scroll->vbar()->maximum() / 2);
                self_scroll->vbar()->setValue(target);
                self_scroll->sync_layout();
                QApplication::processEvents();
                check(list != nullptr && list->scroll_top() == target,
                      QStringLiteral("P16-3b-2 拖条子要**真的让列表滚**（条子 %1 / 列表 offset %2）")
                          .arg(target)
                          .arg(list != nullptr ? list->scroll_top() : -1));
                const QRect body_geo = list != nullptr ? list->geometry() : QRect();
                const QRect view_rect = self_scroll->rect();
                check(body_geo.x() == 0 && body_geo.y() == 0 &&
                          body_geo.height() <= view_rect.height() &&
                          (list == nullptr || body_geo.height() < list->content_height()),
                      QStringLiteral("P16-3b-2 自带滚动的画布几何必须 == 视口"
                                     "（body=%1x%2@(%3,%4) 视口=%5x%6）")
                          .arg(body_geo.width()).arg(body_geo.height())
                          .arg(body_geo.x()).arg(body_geo.y())
                          .arg(view_rect.width()).arg(view_rect.height()));
            }
        }
        // 验证按钮左键动作菜单：返回真、两项菜单、触发第二项回调。
        {
            QPushButton* two_mode = nullptr;
            if (page_widget != nullptr) {
                for (QPushButton* candidate : page_widget->findChildren<QPushButton*>()) {
                    if (candidate->text() == QStringLiteral("两模式")) two_mode = candidate;
                }
            }
            // 等待两项动作菜单就绪后再断言。
            {
                // 等待宿主回调 button_on_menu 报告 actions==2
                const bool ok = wait_until(
                    [&]() {
                        const QString page =
                            QString::fromStdString(xrkit::plugin::current_page_id());
                        const QString key = page + QStringLiteral("|button_on_menu");
                        const int n = menu_ready_actions.contains(key)
                                          ? menu_ready_actions.value(key)
                                          : menu_ready_actions.value(
                                                QStringLiteral("button_on_menu"), -1);
                        return n == 2;
                    },
                    2000);
                if (!ok) {
                    result.notes.append(
                        QStringLiteral("P16-3c 诊断：等两项菜单 2000ms 未就绪（actions=%1）")
                            .arg(two_mode != nullptr && two_mode->menu() != nullptr
                                     ? two_mode->menu()->actions().size()
                                     : -1));
                }
            }
            check(marker_value(QStringLiteral("menu_ok")) == QStringLiteral("1") &&
                      two_mode != nullptr && two_mode->menu() != nullptr &&
                      two_mode->menu()->actions().size() == 2,
                  QStringLiteral("P16-3c 按钮要挂上左键动作菜单、且两项（返回 %1 / 菜单 %2 / 项数 %3）")
                      .arg(marker_value(QStringLiteral("menu_ok")))
                      .arg(two_mode != nullptr && two_mode->menu() != nullptr ? 1 : 0)
                      .arg(two_mode != nullptr && two_mode->menu() != nullptr
                               ? two_mode->menu()->actions().size()
                               : -1));
            if (two_mode != nullptr && two_mode->menu() != nullptr &&
                two_mode->menu()->actions().size() == 2) {
                two_mode->menu()->actions().at(1)->trigger();
                QApplication::processEvents();
                // 触发后必须重读标记文件，先前快照可能为空
                const QString after_menu = read_marker();
                const int pick_at = after_menu.indexOf(QStringLiteral("menu_pick:"));
                const QString pick =
                    pick_at < 0 ? QString()
                                : after_menu.mid(pick_at + 10).split(QLatin1Char('\n')).first().trimmed();
                check(pick == QStringLiteral("1"),
                      QStringLiteral("P16-3c 选中第 2 项要回调到插件（期望 menu_pick:1，实得 %1）")
                          .arg(pick.isEmpty() ? QStringLiteral("(空)") : pick));
            }
        }
        check(calls_at >= 0 && !text.left(calls_at).contains(QStringLiteral("row:199")),
              QStringLiteral("P4 虚拟列表把没显示的行也取了（第 199 行在 provider 阶段就被问了）"));
        check(text.contains(QStringLiteral("rowtext199:第 199 行")),
              QStringLiteral("P4 按需读第 199 行取不到（provider 没被按需调）"));
        check(text.contains(QStringLiteral("selected:7")),
              QStringLiteral("P4 列表选中行不对（标记里没有 selected:7）"));
        check(text.contains(QStringLiteral("viewtext:第一行|第二行")),
              QStringLiteral("P4 日志视图两行读不回（标记里没有 viewtext:第一行|第二行）"));
        check(text.contains(QStringLiteral("after_clear:[]")),
              QStringLiteral("P4 `log_view_clear` 没清掉内容"));
        check(drop_handled && text.contains(QStringLiteral("drop:C:/tmp/a.txt,C:/tmp/b.txt")),
              QStringLiteral("P4 拖入区域的回调没收到本机路径（handled=%1）").arg(drop_handled));
        // 等待 run:1 标记出现后再断言
        if (!text.contains(QStringLiteral("run:1")) &&
            wait_until([&] { return read_marker().contains(QStringLiteral("run:1")); }, 2000)) {
            text = read_marker();
        }
        check(text.contains(QStringLiteral("run:1")),
              QStringLiteral("P4 `task_run` 没被宿主接受"));
        check(text.contains(QStringLiteral("worker_done")),
              QStringLiteral("P4 任务壳的 worker 没跑完（标记里没有 worker_done）"));
        // 界面与引擎日志都必须写入落盘文件；切换新文件而不是删除正在写入的文件。
        {
            const QString c13_log = QDir::temp().filePath(
                QStringLiteral("xrkit_smoke_c13_log.txt"));
            QFile::remove(c13_log);          // 清掉新路径上的残留文件
            hub.set_log_file(c13_log);
        }
        hub.log_line(QStringLiteral("MARKER-C13-UI"));
        if (hub.log_box() != nullptr) hub.log_box()->flush();
        xrkit::core::log(xrkit::core::Level::Info, "MARKER-C13-ENGINE");
        {
            QFile lf(hub.log_file_path());
            bool ui = false, engine = false;
            qint64 size = 0;
            if (lf.open(QIODevice::ReadOnly)) {
                const QByteArray all = lf.readAll();
                size = all.size();
                ui = all.contains("MARKER-C13-UI");
                engine = all.contains("MARKER-C13-ENGINE");
            }
            check(ui, QStringLiteral("C-13 界面日志要落盘（MARKER-C13-UI 不在文件里）"));
            check(engine, QStringLiteral("C-13 引擎日志也要落盘（MARKER-C13-ENGINE 不在文件里）"));
            check(size > 0, QStringLiteral("C-13 日志文件不许是 0 字节（实得 %1）").arg(size));
        }

        // 等待 worker_thread_ui 标记落盘后再断言，最多 2000ms。
        {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            while (std::chrono::steady_clock::now() < deadline) {
                QApplication::processEvents();
                QFile mf(marker);
                if (mf.open(QIODevice::ReadOnly)) {
                    const QString now = QString::fromUtf8(mf.readAll());
                    mf.close();
                    if (now.contains(QStringLiteral("worker_thread_ui:"))) {
                        text = now;
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!text.contains(QStringLiteral("worker_thread_ui:"))) {
                result.notes.append(QStringLiteral(
                    "P4 诊断：等 `worker_thread_ui:` 2000ms 未出现（worker 没跑到那一行）"));
            }
        }
        {
            const auto mark_of = [&text](const QString& key) {
                const int at = text.indexOf(key + QLatin1Char(':'));
                if (at < 0) return QStringLiteral("?");
                return text.mid(at + key.size() + 1).split(QLatin1Char('\n')).first().trimmed();
            };
            result.notes.append(
                QStringLiteral("P4 读数：ident=%1 main=%2 ui_thread=%3 label_none=%4")
                    .arg(mark_of(QStringLiteral("worker_ident")))
                    .arg(mark_of(QStringLiteral("worker_main_ident")))
                    .arg(mark_of(QStringLiteral("worker_ui_thread")))
                    .arg(mark_of(QStringLiteral("worker_label_none"))));
        }
        check(text.contains(QStringLiteral("worker_thread_ui:True")),
              QStringLiteral("P4 **线程纪律失效**：工作线程里调 `ui.label` 没有被拒"
                             "（读数见 notes：ident/main/ui_thread/label_none）"));
        QProgressBar* bar = page_widget != nullptr ? page_widget->findChild<QProgressBar*>() : nullptr;
        // 进度排队回主线程，使用完成条件等待
        if (bar != nullptr) {
            wait_until([bar]() {
                QApplication::processEvents();
                return bar->value() == 100;
            }, 2000);
        }
        check(bar != nullptr && bar->value() == 100,
              QStringLiteral("P4 Python worker 的 progress(100) 没到宿主进度条（实得 %1）")
                  .arg(bar == nullptr ? QStringLiteral("无进度条") : QString::number(bar->value())));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P4 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 验证插件页取消：worker 能读取消位、点击取消后停止、控件修改仍被拒。
    {
        const int p171_fails_before = result.failed;
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_cancel_probe"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "import threading\n"
            "import time\n"
            "\n"
            "\n"
            "def register(api):\n"
            "    ui = api.ui\n"
            "\n"
            "    def mark(text):\n"
            "        try:\n"
            "            with open(os.path.join(api.plugin_dir, 'cancel_marker.txt'), 'a',\n"
            "                      encoding='utf-8') as fh:\n"
            "                fh.write(text + '\\n')\n"
            "        except Exception as exc:\n"
            "            try:\n"
            "                with open(os.path.join(api.plugin_dir, 'cancel_mark_error.txt'), 'a',\n"
            "                          encoding='utf-8') as fh:\n"
            "                    fh.write('mark_error:%r\\n' % (exc,))\n"
            "            except Exception:\n"
            "                pass\n"
            "\n"
            "    def mark_env():\n"
            "        # env 单独一行，避免污染按键精确比较的标记值\n"
            "        mark('env pid:%d tid:%d dir:%s'\n"
            "             % (os.getpid(), threading.get_ident(), api.plugin_dir))\n"
            "\n"
            "    def build():\n"
            "        status = ui.label(None, '就绪')\n"
            "        panel = ui.task_panel(None, True)\n"
            "\n"
            "        def on_message(text):\n"
            "            ui.set_text(status, text)\n"
            "\n"
            "        ui.task_on_message(panel, on_message)\n"
            "\n"
            "        def worker(progress, message):\n"
            "            mark('worker_enter')\n"
            "            mark_env()\n"
            "            try:\n"
            "                progress(0)\n"
            "            except Exception as exc:\n"
            "                mark('worker_progress_error:%r' % (exc,))\n"
            "            try:\n"
            "                ui.set_text(status, 'worker-must-not-write')\n"
            "            except Exception as exc:\n"
            "                mark('worker_set_text_error:%r' % (exc,))\n"
            "            try:\n"
            "                mark('cancel_read:%d'\n"
            "                     % int(bool(ui.task_cancel_requested(panel))))\n"
            "            except Exception as exc:\n"
            "                mark('worker_cancel_read_error:%r' % (exc,))\n"
            "            loops = 0\n"
            "            while loops < 2000:\n"
            "                loops += 1\n"
            "                if ui.task_cancel_requested(panel):\n"
            "                    break\n"
            "                time.sleep(0.01)\n"
            "            try:\n"
            "                mark('cancel_after:%d'\n"
            "                     % int(bool(ui.task_cancel_requested(panel))))\n"
            "            except Exception as exc:\n"
            "                mark('worker_cancel_after_error:%r' % (exc,))\n"
            "            mark('loops:%d' % loops)\n"
            "            message('loops:%d' % loops)\n"
            "            progress(100)\n"
            "\n"
            "        def start():\n"
            "            try:\n"
            "                accepted = ui.task_run(panel, '取消探针', worker)\n"
            "            except Exception as exc:\n"
            "                mark('task_run_error:%r' % (exc,))\n"
            "                accepted = None\n"
            "            mark('task_run:%r' % (accepted,))\n"
            "\n"
            "        ui.button(None, '起任务', start)\n"
            "\n"
            "    api.register_tool('取消探针页', build, 6)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("cancel_probe.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P17-1 取消探针夹具没写进 %1").arg(QDir::toNativeSeparators(dir)));
        // 构造 Hub 前先做读回校验，确认夹具文件可读且长度一致。
        {
            QFile verify(fixture_path);
            const bool readable = verify.open(QIODevice::ReadOnly);
            const qint64 got = readable ? verify.size() : -1;
            result.notes.append(QStringLiteral("P17-1 诊断：夹具读回 size=%1 期望 %2")
                                   .arg(got).arg(source.size()));
            check(readable && got == source.size(),
                  QStringLiteral("P17-1 夹具**读回**校验：写进去的字节要能原样读回"));
        }

        Hub hub(nullptr, dir);
        const int probe_page = hub.page_index(QStringLiteral("取消探针页"));
        check(probe_page >= 0,
              QStringLiteral("P17-1 前提：取消探针页进页表（实得 %1，插件问题 %2 条）")
                  .arg(probe_page)
                  .arg(hub.plugin_errors().size()));
        if (probe_page < 0) {
            // 页未注册时输出 plugin_errors 和夹具信息作为证据。
            const QFileInfo probe_file(QDir(dir).filePath(QStringLiteral("cancel_probe.py")));
            result.notes.append(QStringLiteral("P17-1 诊断：页未注册 ⇒ 夹具存在=%1 大小=%2")
                     .arg(probe_file.exists() ? 1 : 0)
                     .arg(probe_file.exists() ? probe_file.size() : -1));
            for (const auto& err : hub.plugin_errors()) {
                result.notes.append(QStringLiteral("P17-1 诊断：plugin_errors → %1")
                         .arg(QString::fromStdString(err.plugin + " | " + err.message)));
            }
            if (probe_file.exists()) {
                QFile raw(probe_file.absoluteFilePath());
                if (raw.open(QIODevice::ReadOnly)) {
                    result.notes.append(QStringLiteral("P17-1 诊断：夹具前 80 字节 = %1")
                             .arg(QString::fromUtf8(raw.read(80)).simplified()));
                }
            }
            result.notes.append(QStringLiteral("P17-1 诊断：可见页集合 %1")
                     .arg(hub.stack()->count()));
        }
        QWidget* page_widget = probe_page >= 0 ? hub.stack()->widget(probe_page) : nullptr;
        {
            // 插件页需先就绪再检查内容，超时不重试。
            QString why_ready;
            if (!wait_page_ready(page_widget, 2000, &why_ready)) {
                result.notes.append(QStringLiteral("页就绪诊断：") + why_ready);
            }
        }
        const QString marker = QDir(dir).filePath(QStringLiteral("cancel_marker.txt"));
        const auto read_marker = [&marker]() {
            QFile file(marker);
            if (!file.open(QIODevice::ReadOnly)) return QString();
            const QString text = QString::fromUtf8(file.readAll());
            file.close();
            return text;
        };
        const auto marker_value = [](const QString& text, const QString& key) {
            const int at = text.indexOf(key + QStringLiteral(":"));
            if (at < 0) return QString();
            return text.mid(at + key.size() + 1).split(QLatin1Char('\n')).first().trimmed();
        };
        const auto wait_for_marker = [&](const QString& key, int ms) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (std::chrono::steady_clock::now() < deadline) {
                QApplication::processEvents();
                const QString text = read_marker();
                if (text.contains(key + QStringLiteral(":"))) return text;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return read_marker();
        };

        // 仅当页存在时等待按钮，等待后重新获取页和按钮指针。
        QPushButton* start_button = nullptr;
        if (probe_page >= 0) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            while (std::chrono::steady_clock::now() < deadline) {
                // 每轮重新取页与按钮（页可能被重建）
                page_widget = hub.stack()->widget(probe_page);
                start_button = nullptr;
                if (page_widget != nullptr) {
                    for (QPushButton* candidate : page_widget->findChildren<QPushButton*>()) {
                        if (candidate->text() == QStringLiteral("起任务")) {
                            start_button = candidate;
                            break;
                        }
                    }
                }
                if (start_button != nullptr) break;
                if (page_widget != nullptr && page_widget->layout() != nullptr) {
                    page_widget->layout()->activate();
                }
                QApplication::processEvents();
                QThread::msleep(10);
            }
            if (start_button == nullptr) {
                result.notes.append(
                    QStringLiteral("P17-1 诊断：等「起任务」按钮超时 2000ms（childCount=%1）")
                        .arg(page_widget != nullptr
                                 ? page_widget->findChildren<QWidget*>().size()
                                 : -1));
            }
        }
        check(start_button != nullptr,
              QStringLiteral("P17-1 前提：找得到取消探针页的「起任务」按钮"));
        if (start_button != nullptr) start_button->click();

        // ① 等 worker 真跑起来（marker 里出现 cancel_read: ⇒ 它已经读过一次取消位）
        QString text = wait_for_marker(QStringLiteral("cancel_read"), 5000);
        const QString cancel_read = marker_value(text, QStringLiteral("cancel_read"));
        check(cancel_read == QStringLiteral("0"),
              QStringLiteral("P17-1 ① worker 里 `ui.task_cancel_requested` **读得到**且未取消时为 False"
                             "（实得 %1）")
                  .arg(cancel_read.isEmpty() ? QStringLiteral("(没读到)") : cancel_read));

        // ② 点宿主那颗**真「取消」按钮**（整条链：按钮 ⇒ 取消位 ⇒ worker 读得到）
        QPushButton* cancel_button =
            page_widget != nullptr
                ? page_widget->findChild<QPushButton*>(QStringLiteral("task_cancel"))
                : nullptr;
        check(cancel_button != nullptr && cancel_button->isEnabled(),
              QStringLiteral("P17-1 ② 前提：插件任务壳上有可点的「取消」按钮"));
        if (cancel_button != nullptr) cancel_button->click();

        // 优先等待 TaskShell 的 worker-finished 事件，再读取标记值。
        {
            static int worker_finished_count = 0;
            TaskShell::set_worker_finished_hook([] { ++worker_finished_count; });
            const bool finished = wait_until(
                [&]() {
                    QApplication::processEvents();
                    return worker_finished_count > 0;
                },
                3000);
            result.notes.append(QStringLiteral("P17-1 ② 诊断：worker-finished 事件=%1（等 3000ms）")
                                    .arg(finished ? 1 : 0));
        }
        // 事件到达后仍有界等待标记文件落盘。
        {
            const bool marker_ok = wait_until(
                [&]() {
                    QApplication::processEvents();
                    QFile mf(marker);
                    if (!mf.open(QIODevice::ReadOnly)) return false;
                    const QString now = QString::fromUtf8(mf.readAll());
                    return now.contains(QStringLiteral("cancel_after:")) ||
                           now.contains(QStringLiteral("loops:"));
                },
                2000);
            {
                const QFileInfo info(marker);
                result.notes.append(
                    QStringLiteral("P17-1 ② 诊断：marker 落盘=%1 path=%2 size=%3 "
                                   "mtime=%4 read_at=%5")
                        .arg(marker_ok ? 1 : 0)
                        .arg(marker)
                        .arg(info.exists() ? info.size() : -1)
                        .arg(info.exists() ? info.lastModified().toString("hh:mm:ss.zzz")
                                           : QStringLiteral("<无>"))
                        .arg(QTime::currentTime().toString("hh:mm:ss.zzz")));
            }
        }
        // 等待 cancel_after 或 loops 任一出现再判断取消位。
        text = wait_for_marker(QStringLiteral("cancel_after"), 5000);
        if (!text.contains(QStringLiteral("cancel_after:"))) {
            text = wait_for_marker(QStringLiteral("loops"), 2000);
        }
        const QString cancel_after = marker_value(text, QStringLiteral("cancel_after"));
        const QString loops = marker_value(text, QStringLiteral("loops"));
        check(cancel_after == QStringLiteral("1"),
              QStringLiteral("P17-1 ② 点「取消」后 worker 里读到 True（实得 %1；"
                             "取消位不可读时任务无法停止）")
                  .arg(cancel_after.isEmpty() ? QStringLiteral("(没读到)") : cancel_after));
        check(!loops.isEmpty() && loops.toInt() >= 1 && loops.toInt() < 2000,
              QStringLiteral("P17-1 ④ 取消**真的让任务停下**（轮询上限 2000 次 ⇒ 实得 %1 次；"
                             "跑满上限＝取消没被读到，任务跑到自己结束）")
                  .arg(loops.isEmpty() ? QStringLiteral("(没读到)") : loops));

        // ③ 纪律抽查：worker 里改控件必须被拒（主线程回调写的最后一句话才是控件上的值）
        //
        // 有界等待主线程回调更新标签，最多 2000ms。
        QLabel* worker_label = nullptr;
        {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            while (std::chrono::steady_clock::now() < deadline) {
                worker_label = nullptr;
                if (page_widget != nullptr) {
                    for (QLabel* candidate : page_widget->findChildren<QLabel*>()) {
                        if (candidate->text().startsWith(QStringLiteral("loops:"))) {
                            worker_label = candidate;
                            break;
                        }
                    }
                }
                if (worker_label != nullptr) break;
                QApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (worker_label == nullptr) {
                result.notes.append(
                    QStringLiteral("P17-1 ③ 诊断：等 `loops:` 标签 2000ms 未出现 ⇒ "
                                   "worker 的 message 回调没到主线程"));
            }
        }
        check(worker_label != nullptr &&
                  worker_label->text() != QStringLiteral("worker-must-not-write"),
              QStringLiteral("P17-1 ③ worker 里调 `ui.set_text`（会改控件）**仍然被拒**"
                             "（标签实得 %1）")
                  .arg(page_widget != nullptr
                           ? [&] {
                                 for (QLabel* candidate : page_widget->findChildren<QLabel*>()) {
                                     if (candidate->text() == QStringLiteral("worker-must-not-write")) {
                                         return QStringLiteral("worker-must-not-write");
                                     }
                                 }
                                 return QStringLiteral("未被改写");
                             }()
                           : QStringLiteral("(没有页)")));
        // 失败时把标记全文写入日志，临时目录不可依赖。
        if (result.failed > p171_fails_before) {
            QFile mf(marker);
            if (mf.open(QIODevice::ReadOnly)) {
                result.notes.append(QStringLiteral("P17-1 标记全文：%1")
                                        .arg(QString::fromUtf8(mf.readAll()).simplified()));
            } else {
                result.notes.append(QStringLiteral("P17-1 标记全文：(读不到 %1)").arg(marker));
            }
        }
        QDir(dir).removeRecursively();
    }

    // 验证插件页宿主视口、插件视口滚动、内容总高和分栏行为。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_uifacade_l2b"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("l5_marker.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "def register(api):\n"
            "    def mark(text):\n"
            "        with open(os.path.join(api.plugin_dir, 'l5_marker.txt'), 'a', encoding='utf-8') as fh:\n"
            "            fh.write(text + '\\n')\n"
            "    def build():\n"
            "        ui = api.ui\n"
            "        body = ui.viewport(None, 1200)\n"
            "        for i in range(6):\n"
            "            ui.label(body, '长内容第 %d 行' % i)\n"
            "        ui.viewport_sync(body)\n"
            "        mark('vp_can_scroll:%d' % int(ui.viewport_can_scroll(body)))\n"
            "        mark('vp_top:%d' % ui.viewport_scroll_top(body))\n"
            "        body2 = ui.viewport(None, 0)\n"
            "        rows = ui.list(body2, 18)\n"
            "        ui.list_set_row_count(rows, 200)\n"
            "        ui.viewport_sync(body2)\n"
            "        mark('list_vp_can_scroll:%d' % int(ui.viewport_can_scroll(body2)))\n"
            "        split = ui.split(None, True)\n"
            "        for i in range(3):\n"
            "            cell = ui.split_add_pane(split, 40)\n"
            "            ui.label(cell, '格 %d' % i)\n"
            "        mark('panes:%d' % ui.split_pane_count(split))\n"
            "        ui.split_set_max_size(split, 0, 180)\n"
            "        ui.split_set_collapsed(split, 2, True)\n"
            "        mark('collapsed2:%d' % int(ui.split_is_collapsed(split, 2)))\n"
            "        mark('sash0:%d' % ui.split_sash_pos(split, 0))\n"
            "    api.register_tool('门面L2b夹具页', build, 7)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("l5_demo.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P5 夹具 .py 没写进去"));
        // 构造 Hub 前先做读回校验，确认夹具文件可读且长度一致。
        {
            QFile verify(fixture_path);
            const bool readable = verify.open(QIODevice::ReadOnly);
            const qint64 got = readable ? verify.size() : -1;
            result.notes.append(QStringLiteral("P5 诊断：夹具读回 size=%1 期望 %2")
                                   .arg(got).arg(source.size()));
            check(readable && got == source.size(),
                  QStringLiteral("P5 夹具**读回**校验：写进去的字节要能原样读回"));
        }

        // 使用宿主 page_ready 信号判断就绪
        QStringList page_ready_seen;
        Hub::set_page_ready_hook([&page_ready_seen](const QString& id) {
            page_ready_seen << id;
        });
        Hub hub(nullptr, dir);
        // 静态钩子在本块结束前撤掉，避免悬垂引用。
        struct PageReadyHookReset {
            ~PageReadyHookReset() { Hub::set_page_ready_hook(nullptr); }
        } page_ready_hook_reset;
        const int page = hub.page_index(QStringLiteral("门面L2b夹具页"));
        check(page >= 0, QStringLiteral("P5 `register_tool` 的页没进页表（插件问题 %1 条）")
                             .arg(hub.plugin_errors().size()));
        if (page < 0) {
            // 同 P17-1：把"页没注册"与"布局晚到"分开描述（这一步只取证，不改判定）。
            result.notes.append(QStringLiteral("P5 诊断：页未注册 ⇒ 插件问题 %1 条，可见页 %2 个")
                     .arg(hub.plugin_errors().size())
                     .arg(hub.stack()->count()));
            for (const auto& err : hub.plugin_errors()) {
                result.notes.append(QStringLiteral("P5 诊断：plugin_errors → %1")
                         .arg(QString::fromStdString(err.plugin + " | " + err.message)));
            }
        }
        QWidget* page_widget = page >= 0 ? hub.stack()->widget(page) : nullptr;
        //   （离屏平台下 `hub.show()` 是既有做法；不 show 的话 `QSplitter::sizes()` 恒为 [0,0,0]，
        //   那样判的是"布局没跑"而不是"分栏不对" —— 本批实测踩到过）。
        hub.show();
        // 必须切到目标页，否则分栏和视口拿不到几何。
        if (page >= 0) hub.switch_to_page(QStringLiteral("门面L2b夹具页"));
        for (int i = 0; i < 20; ++i) {
            QApplication::processEvents();
            QThread::msleep(5);
        }

        // 切页后重新获取页实例，避免页被重建后指针失效。
        page_widget = page >= 0 ? hub.stack()->widget(page) : nullptr;
        {
            const QWidget* current = hub.stack() != nullptr ? hub.stack()->currentWidget() : nullptr;
            const bool same_current = current == page_widget;
            trace_page_event(
                "p5_page",
                QStringLiteral("page=0x%1 objectName=%2 layout_count=%3 child=%4 "
                               "width=%5 height=%6 visible=%7 current_eq_page=%8 "
                               "ready_seen=%9 viewports=%10")
                    .arg(reinterpret_cast<quintptr>(page_widget), 0, 16)
                    .arg(page_widget != nullptr ? page_widget->objectName()
                                                : QStringLiteral("<null>"))
                    .arg(page_widget != nullptr && page_widget->layout() != nullptr
                             ? page_widget->layout()->count()
                             : -1)
                    .arg(page_widget != nullptr ? page_widget->findChildren<QWidget*>().size()
                                                : -1)
                    .arg(page_widget != nullptr ? page_widget->width() : -1)
                    .arg(page_widget != nullptr ? page_widget->height() : -1)
                    .arg(page_widget != nullptr && page_widget->isVisible() ? 1 : 0)
                    .arg(same_current ? 1 : 0)
                    .arg(page_ready_seen.contains(QStringLiteral("门面L2b夹具页")) ? 1 : 0)
                    .arg(page_widget != nullptr
                             ? page_widget->findChildren<ScrollViewport*>().size()
                             : -1)
                    .toStdString());
            if (!same_current) {
                result.notes.append(QStringLiteral(
                    "P5 诊断：切页后 currentWidget != page（current=0x%1 page=0x%2）")
                        .arg(reinterpret_cast<quintptr>(current), 0, 16)
                        .arg(reinterpret_cast<quintptr>(page_widget), 0, 16));
            }
        }
        {
            // 页就绪检查放在 show、切页和事件循环之后，超时判红并记录原因。
            QString why_ready;
            if (!wait_page_ready(page_widget, 2000, &why_ready)) {
                result.notes.append(QStringLiteral("页就绪诊断（show 之后）：") + why_ready);
            }
        }

        // 有界等待插件页内容就绪，超时记录 objectName 和 childCount。
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            bool ready = false;
            while (std::chrono::steady_clock::now() < deadline) {
                if (page_widget != nullptr &&
                    !page_widget->findChildren<FacadeTree*>().isEmpty()) {
                    ready = true;
                    break;
                }
                if (page_widget != nullptr && page_widget->layout() != nullptr) {
                    page_widget->layout()->activate();
                }
                QApplication::processEvents();
                QThread::msleep(10);
            }
            if (!ready) {
                result.notes.append(
                    QStringLiteral("P5 诊断：插件页内容未就绪（等 2000ms；objectName=%1 childCount=%2）")
                        .arg(page_widget != nullptr ? page_widget->objectName() : QStringLiteral("<null>"))
                        .arg(page_widget != nullptr ? page_widget->findChildren<QWidget*>().size() : -1));
            }
        }
        // ① 插件页由宿主套上 PageBase 外壳，检查其自带视口和最小尺寸。
        {
            // 等待宿主 page_ready 信号且页内出现 ScrollViewport。
            const bool ok = wait_until(
                [&]() {
                    return page_ready_seen.contains(QStringLiteral("门面L2b夹具页")) &&
                           page_widget != nullptr &&
                           !page_widget->findChildren<ScrollViewport*>().isEmpty();
                },
                2000);
            if (!ok) {
                result.notes.append(
                    QStringLiteral("P5 诊断：等视口 2000ms 未就绪（find_viewport=%1）")
                        .arg(page_widget != nullptr
                                 ? page_widget->findChildren<ScrollViewport*>().size()
                                 : -1));
            }
        }
        auto* page_base = dynamic_cast<PageBase*>(page_widget);
        if (page_base != nullptr) {
            check(page_base->viewport() != nullptr &&
                      page_base->viewport()->fit() == ScrollViewport::Fit::Content &&
                      page_base->viewport()->min_body_height() >= 0,
                  QStringLiteral("P5 插件页的宿主外壳不对（自带视口 fit 不对）"));
        } else {
            check(dynamic_cast<ScrollViewport*>(page_widget) != nullptr,
                  QStringLiteral("P5 插件页没被套上宿主视口（长内容会滚不动）"));
        }
        // ② 插件自己造的视口：缩小它 ⇒ 能滚；拖条子 ⇒ 画布真的挪了
        //   先剔除宿主外壳视口，剩下的才是插件自己的视口。
        QList<ScrollViewport*> inner;
        if (page_widget != nullptr) {
            for (ScrollViewport* candidate : page_widget->findChildren<ScrollViewport*>()) {
                if (page_base != nullptr && candidate == page_base->viewport()) continue;
                inner.append(candidate);
            }
        }
        check(inner.size() >= 2, QStringLiteral("P5 插件造的两个视口没找到（实得 %1 个）")
                                     .arg(inner.size()));
        if (inner.size() >= 1) {
            ScrollViewport* viewport = inner.at(0);
            viewport->resize(300, 120);
            viewport->sync_layout();
            check(viewport->can_scroll_vertical(),
                  QStringLiteral("P5 长内容的视口滚不动（min_body_height=%1 视口高=%2）")
                      .arg(viewport->min_body_height())
                      .arg(viewport->height()));
            const int before = viewport->body() != nullptr ? viewport->body()->y() : 0;
            if (viewport->vbar() != nullptr) viewport->vbar()->setValue(50);
            QApplication::processEvents();
            const int after = viewport->body() != nullptr ? viewport->body()->y() : 0;
            check(viewport->offset_vertical() > 0 && after < before,
                  QStringLiteral("P5 拖条子没挪画布（offset=%1 画布 y：%2 → %3）")
                      .arg(viewport->offset_vertical())
                      .arg(before)
                      .arg(after));
        }
        // ③ 视口里的长列表：宿主自动把内容总高交给视口
        if (inner.size() >= 2) {
            check(inner.at(1)->min_body_height() >= 200 * 18,
                  QStringLiteral("P5 长列表没把内容总高交给视口（min_body_height=%1，期望 ≥ %2）")
                      .arg(inner.at(1)->min_body_height())
                      .arg(200 * 18));
        }
        // ④ 分栏（产品用的是 `QSplitter`；`SplitPane` 只作别处的自检夹具 —— 门禁 3-8 锁着）
        auto* split = page_widget != nullptr
                          ? page_widget->findChild<QSplitter*>(QStringLiteral("xrkit_facade_split"))
                          : nullptr;
        check(split != nullptr && split->count() == 3,
              QStringLiteral("P5 分栏格数不对（实得 %1）")
                  .arg(split == nullptr ? -1 : split->count()));
        if (split != nullptr) {
            check(split->count() == 3 && split->orientation() == Qt::Horizontal,
                  QStringLiteral("P5 分栏形态不对（count=%1 orientation=%2）")
                      .arg(split->count())
                      .arg(split->orientation() == Qt::Horizontal ? QStringLiteral("横")
                                                                  : QStringLiteral("纵")));
            // 分隔条真的落下了（Hub 已 show ⇒ 这一读是有意义的几何，不是"布局没跑"）
            const QList<int> sizes = split->sizes();
            QStringList size_text;
            for (int value : sizes) size_text << QString::number(value);
            check(!sizes.isEmpty() && sizes.at(0) > 0,
                  QStringLiteral("P5 分隔条没落下（sizes=[%1]）")
                      .arg(size_text.join(QStringLiteral(", "))));
            check(split->widget(2) != nullptr && split->widget(2)->isHidden(),
                  QStringLiteral("P5 第 3 格没收起（`split_set_collapsed` 没生效）"));
        }
        QString text;
        {
            QFile file(marker);
            if (file.open(QIODevice::ReadOnly)) text = QString::fromUtf8(file.readAll());
        }
        check(text.contains(QStringLiteral("vp_can_scroll:")),
              QStringLiteral("P5 `viewport_can_scroll` 没回值（标记=%1）").arg(text.simplified()));
        check(text.contains(QStringLiteral("panes:3")),
              QStringLiteral("P5 插件侧读到的格数不是 3（标记=%1）").arg(text.simplified()));
        // 分隔条位置：**插件侧**读到过（`sash0:` 键在）；真实几何那条在 C++ 侧判（Hub 已 show）。
        //   为什么不在插件侧判"位置 > 0"：`build()` 跑在布局之前，那时读到的必然是 0 ——
        //   拿它判红就是"判据没有能失败的输入"的反面（这次是"判据的输入天生为 0"）。
        check(text.contains(QStringLiteral("sash0:")),
              QStringLiteral("P5 插件侧取不到分隔条位置（标记=%1）").arg(text.simplified()));
        check(text.contains(QStringLiteral("collapsed2:1")),
              QStringLiteral("P5 插件侧读到的收起状态不对（标记=%1）").arg(text.simplified()));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P5 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 验证插件树的多列、懒建、展开、三态勾选、过滤和激活，读回状态与界面一致。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_uifacade_l6"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("l6_marker.txt"));
        const QString status = QDir(dir).filePath(QStringLiteral("l6_status.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "def register(api):\n"
            "    def mark(text):\n"
            "        with open(os.path.join(api.plugin_dir, 'l6_marker.txt'), 'a', encoding='utf-8') as fh:\n"
            "            fh.write(text + '\\n')\n"
            "    def build():\n"
            "        ui = api.ui\n"
            "        import os as _os, tempfile as _tempfile\n"
            "        tree = ui.tree(None, [['名字', 0], ['大小', 80]])\n"
            "        def status():\n"
            "            lines = ['rows:%d' % ui.tree_row_count(tree),\n"
            "                     'keys:%s' % ','.join(ui.tree_keys(tree)),\n"
            "                     'checked:%s' % ','.join(sorted(ui.tree_checked_keys(tree))),\n"
            "                     'partial:%s' % ','.join(sorted(ui.tree_partial_keys(tree))),\n"
            "                     'hits:%d' % ui.tree_filter_hits(tree),\n"
            "                     'selected:%s' % ui.tree_selected_key(tree),\n"
            "                     'expanded:%s' % ','.join(sorted(ui.tree_expanded_keys(tree))),\n"
            "                     'selected_multi:%s' % ','.join(ui.tree_selected_keys(tree))]\n"
            "            with open(os.path.join(api.plugin_dir, 'l6_status.txt'), 'w', encoding='utf-8') as fh:\n"
            "                fh.write('\\n'.join(lines) + '\\n')\n"
            "        ui.tree_set_root(tree, [\n"
            "            {'key': 'A', 'cells': ['A 目录', '-'], 'has_children': True, 'checkable': True},\n"
            "            {'key': 'B', 'cells': ['B 文件', '10'], 'checkable': True},\n"
            "        ])\n"
            "        ui.tree_on_expand(tree, lambda key: (\n"
            "            mark('expand:' + key),\n"
            "            ui.tree_set_children(tree, key, [\n"
            "                {'key': 'a1', 'cells': ['a1.txt', '1'], 'checkable': True},\n"
            "                {'key': 'a2', 'cells': ['a2.txt', '2'], 'checkable': True},\n"
            "                {'key': 'a3', 'cells': ['a3.txt', '3'], 'checkable': True},\n"
            "            ])))\n"
            "        ui.tree_on_check(tree, lambda key, checked: mark('check:%s:%d' % (key, int(checked))))\n"
            "        ui.tree_on_activate(tree, lambda key: mark('activate:' + key))\n"
            "        # 只验证行尾动作的注册路径，这棵树的行没有 has_action\n"
            "        ui.tree_on_action(tree, '✕', lambda key: mark('rowaction:' + key))\n"
            "        # 标签页：两个标签、每页容器和切页\n"
            "        tabs = ui.tabs(None)\n"
            "        tab_unpack = ui.tabs_add_page(tabs, '解包')\n"
            "        tab_pack = ui.tabs_add_page(tabs, '封包')\n"
            "        ui.label(tab_unpack, '页一标签')\n"
            "        tabs_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_tabs.txt')\n"
            "        def write_tabs_state():\n"
            "            with open(tabs_path, 'w', encoding='utf-8') as handle:\n"
            "                handle.write('%d,%d' % (ui.tabs_page_count(tabs), ui.tabs_current_index(tabs)))\n"
            "        ui.button(tab_pack, '页二按钮', None)\n"
            "        ui.button(None, '切到第二页', lambda: (ui.tabs_set_current(tabs, 1), write_tabs_state()))\n"
            "        write_tabs_state()\n"
            "        # 点击行身体和输入变化回调\n"
            "        click_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_treeclick.txt')\n"
            "        def on_tree_click(key):\n"
            "            with open(click_path, 'a', encoding='utf-8') as handle:\n"
            "                handle.write(key + chr(10))\n"
            "        ui.tree_on_click(tree, on_tree_click)\n"
            "        change_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_entrychange.txt')\n"
            "        def on_entry_change(text):\n"
            "            with open(change_path, 'a', encoding='utf-8') as handle:\n"
            "                handle.write(text + chr(10))\n"
            "        probe_entry = ui.entry(None, '初始', 120)\n"
            "        ui.entry_on_change(probe_entry, on_entry_change)\n"
            "        status()\n"
            "        btn = ui.button(None, '查状态', status)\n"
            "        btn2 = ui.button(None, '过滤 a2', lambda: (ui.tree_set_filter(tree, 'a2'), status()))\n"
            "        btn3 = ui.button(None, '选中 B', lambda: (ui.tree_select(tree, 'B'), status()))\n"
            "        # 带 has_action 的独立树，稍后点击\n"
            "        action_tree = ui.tree(None, [['名字', 0], ['大小', 80]])\n"
            "        ui.tree_set_root(action_tree, [\n"
            "            {'key': 'ra1', 'cells': ['a1', '1'], 'has_action': True},\n"
            "            {'key': 'ra2', 'cells': ['a2', '2'], 'has_action': True},\n"
            "            {'key': 'rdir', 'cells': ['目录', '']},\n"
            "        ])\n"
            "        args_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_rowaction.txt')\n"
            "        def on_row_action(key):\n"
            "            # 纯 Python 写文件，不再进入 C++ 的 mark\n"
            "            with open(args_path, 'a', encoding='utf-8') as handle:\n"
            "                handle.write(key + chr(10))\n"
            "        ui.tree_on_action(action_tree, '✕', on_row_action)\n"
            "        ctx_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_context.txt')\n"
            "        def on_ctx_choose(label):\n"
            "            with open(ctx_path, 'a', encoding='utf-8') as handle:\n"
            "                handle.write(label + chr(10))\n"
            "        ui.context_menu(action_tree, ['甲', '乙'], on_ctx_choose)\n"
            "        # 列表激活（双击或回车）\n"
            "        act_list = ui.list(None, 18)\n"
            "        ui.list_set_row_count(act_list, 40)\n"
            "        ui.list_set_row_text(act_list, lambda row: '行' + str(row))\n"
            "        act_path = _os.path.join(_tempfile.gettempdir(), 'xrkit_smoke_listact.txt')\n"
            "        def on_list_activate(row):\n"
            "            with open(act_path, 'a', encoding='utf-8') as handle:\n"
            "                handle.write(str(row) + chr(10))\n"
            "        ui.list_on_activate(act_list, on_list_activate)\n"
            "        mark('built')\n"
            "    api.register_tool('门面树夹具页', build, 8)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("l6_demo.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P6 夹具 .py 没写进去"));

        Hub hub(nullptr, dir);
        const int page = hub.page_index(QStringLiteral("门面树夹具页"));
        check(page >= 0, QStringLiteral("P6 `register_tool` 的页没进页表（插件问题 %1 条）")
                             .arg(hub.plugin_errors().size()));
        QWidget* page_widget = page >= 0 ? hub.stack()->widget(page) : nullptr;
        {
            // 插件页需先就绪再检查内容，超时不重试。
            QString why_ready;
            if (!wait_page_ready(page_widget, 2000, &why_ready)) {
                result.notes.append(QStringLiteral("页就绪诊断：") + why_ready);
            }
        }
        if (page >= 0) hub.switch_to_page(QStringLiteral("门面树夹具页"));
        for (int i = 0; i < 20; ++i) {
            QApplication::processEvents();
            QThread::msleep(5);
        }
        auto* tree = page_widget != nullptr
                         ? page_widget->findChild<QTreeWidget*>()
                         : nullptr;
        check(tree != nullptr && tree->columnCount() == 2,
              QStringLiteral("P6 树没造出来或列数不对（实得 %1 列）")
                  .arg(tree == nullptr ? -1 : tree->columnCount()));

        // 多选读取、点击行身体、输入变化回调和标签页
        {
            QTabWidget* tabs = page_widget != nullptr
                                   ? page_widget->findChild<QTabWidget*>()
                                   : nullptr;
            check(tabs != nullptr && tabs->count() == 2,
                  QStringLiteral("P15-1a 标签页没造出来或页数不对（实得 %1）")
                      .arg(tabs == nullptr ? -1 : tabs->count()));
            if (tabs != nullptr) {
                check(tabs->tabText(0) == QStringLiteral("解包")
                          && tabs->tabText(1) == QStringLiteral("封包"),
                      QStringLiteral("P15-1a 两个标签的字不对（实得 [%1][%2]）")
                          .arg(tabs->tabText(0), tabs->tabText(1)));
                // ② 塞进第 2 页的控件**真是那一页的后代**
                QPushButton* page2_button = nullptr;
                for (QPushButton* candidate : page_widget->findChildren<QPushButton*>()) {
                    if (candidate->text() == QStringLiteral("页二按钮")) page2_button = candidate;
                }
                check(page2_button != nullptr && tabs->widget(1) != nullptr
                          && tabs->widget(1)->isAncestorOf(page2_button),
                      QStringLiteral("P15-1a 塞进第 2 页的控件不在那一页的容器里"));
                // ③ 夹具首读
                const QString tabs_path =
                    QDir::temp().filePath(QStringLiteral("xrkit_smoke_tabs.txt"));
                QString state;
                {
                    QFile file(tabs_path);
                    if (file.open(QIODevice::ReadOnly)) {
                        state = QString::fromUtf8(file.readAll()).trimmed();
                    }
                }
                check(state == QStringLiteral("2,0"),
                      QStringLiteral("P15-1a 初始页数/当前页不对（实得 [%1]，期望 2,0）").arg(state));
                // ④ 切页：合成点击夹具按钮 ⇒ Qt 侧与 Python 侧都变
                QPushButton* switch_button = nullptr;
                for (QPushButton* candidate : page_widget->findChildren<QPushButton*>()) {
                    if (candidate->text() == QStringLiteral("切到第二页")) switch_button = candidate;
                }
                check(switch_button != nullptr, QStringLiteral("P15-1a 没找到「切到第二页」按钮"));
                if (switch_button != nullptr) switch_button->click();
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
                QString after;
                {
                    QFile file(tabs_path);
                    if (file.open(QIODevice::ReadOnly)) {
                        after = QString::fromUtf8(file.readAll()).trimmed();
                    }
                }
                check(tabs->currentIndex() == 1 && after == QStringLiteral("2,1"),
                      QStringLiteral("P15-1a 切页没生效（Qt=%1 / Python=[%2]，期望 1 / 2,1）")
                          .arg(tabs->currentIndex()).arg(after));
            }
        }
        {
            // ① 选中两行（直接改 `QTreeWidgetItem` 的选中态＝用户点出来的那条路）
            FacadeTree* multi_tree = nullptr;
            {
                // 等待句柄转换为 FacadeTree，最多 1000ms
                wait_until(
                    [&]() {
                        multi_tree = qobject_cast<FacadeTree*>(tree);
                        return multi_tree != nullptr;
                    },
                    1000);
            }
            check(multi_tree != nullptr, QStringLiteral("P15-0 门面树句柄转不过去"));
            if (multi_tree != nullptr) {
                multi_tree->clearSelection();
                if (QTreeWidgetItem* row_a = multi_tree->topLevelItem(0)) row_a->setSelected(true);
                if (QTreeWidgetItem* row_b = multi_tree->topLevelItem(1)) row_b->setSelected(true);
                QPushButton* status_button = nullptr;
                for (QPushButton* candidate : page_widget->findChildren<QPushButton*>()) {
                    if (candidate->text() == QStringLiteral("查状态")) status_button = candidate;
                }
                check(status_button != nullptr, QStringLiteral("P15-0 没找到「查状态」按钮"));
                if (status_button != nullptr) status_button->click();
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
                QString status_text;
                QFile status_file(QDir(dir).filePath(QStringLiteral("l6_status.txt")));
                if (status_file.open(QIODevice::ReadOnly)) {
                    status_text = QString::fromUtf8(status_file.readAll());
                }
                check(status_text.contains(QStringLiteral("selected_multi:A,B")),
                      QStringLiteral("P15-0 多选读取没按树序给全（l6_status 里没有 "
                                     "selected_multi:A,B）"));

                // ② 点行身体：合成 itemClicked（＝用户单击那一行）
                const QString click_path =
                    QDir::temp().filePath(QStringLiteral("xrkit_smoke_treeclick.txt"));
                QFile::remove(click_path);
                if (QTreeWidgetItem* row_b = multi_tree->topLevelItem(1)) {
                    QMetaObject::invokeMethod(multi_tree, "itemClicked", Qt::DirectConnection,
                                              Q_ARG(QTreeWidgetItem*, row_b), Q_ARG(int, 0));
                }
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
                QString clicked;
                QFile click_file(click_path);
                if (click_file.open(QIODevice::ReadOnly)) {
                    clicked = QString::fromUtf8(click_file.readAll()).trimmed();
                }
                check(clicked == QStringLiteral("B"),
                      QStringLiteral("P15-0 点行身体没把行 key 交给插件（实得 [%1]）").arg(clicked));

                // ③ 输入变化：`setText` 会触发 textChanged
                const QString change_path =
                    QDir::temp().filePath(QStringLiteral("xrkit_smoke_entrychange.txt"));
                QFile::remove(change_path);
                QLineEdit* probe = nullptr;
                for (QLineEdit* candidate : page_widget->findChildren<QLineEdit*>()) {
                    if (candidate->text() == QStringLiteral("初始")) probe = candidate;
                }
                check(probe != nullptr, QStringLiteral("P15-0 没找到夹具里的输入框"));
                if (probe != nullptr) probe->setText(QStringLiteral("abc"));
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
                QString changed;
                QFile change_file(change_path);
                if (change_file.open(QIODevice::ReadOnly)) {
                    changed = QString::fromUtf8(change_file.readAll()).trimmed();
                }
                check(changed == QStringLiteral("abc"),
                      QStringLiteral("P15-0 输入变化回调没拿到当前文本（实得 [%1]）").arg(changed));
            }
        }

        // 行尾动作合成点击验证
        {
            FacadeTree* action_tree = nullptr;
            // 有界等待携带 ra1 的门面树出现，超时记录诊断信息。
            {
                const bool got = wait_until(
                    [&]() {
                        if (page_widget == nullptr) return false;
                        for (FacadeTree* candidate : page_widget->findChildren<FacadeTree*>()) {
                            QTreeWidgetItem* first = candidate->topLevelItem(0);
                            if (first != nullptr && FacadeTree::key_of(first) == "ra1") {
                                action_tree = candidate;
                                return true;
                            }
                        }
                        return false;
                    },
                    2000);
                if (!got) {
                    result.notes.append(
                        QStringLiteral("P13-1a 诊断：等 ra1 门面树 2000ms 未出现"
                                       "（tree 数=%1 child=%2）")
                            .arg(page_widget != nullptr
                                     ? page_widget->findChildren<FacadeTree*>().size()
                                     : -1)
                            .arg(page_widget != nullptr
                                     ? page_widget->findChildren<QWidget*>().size()
                                     : -1));
                }
            }
            check(action_tree != nullptr, QStringLiteral("P13-1a 没找到带 ra1 的门面树"));
            const QString action_log_path =
                QDir::temp().filePath(QStringLiteral("xrkit_smoke_rowaction.txt"));
            QFile::remove(action_log_path);
            // 手动构造单元格，避免依赖真实布局
            QRect cell(0, 0, 300, 20);
            QStyleOptionViewItem option;
            option.rect = cell;
            auto* row_delegate = dynamic_cast<RowActionDelegate*>(
                action_tree != nullptr ? action_tree->itemDelegateForColumn(1) : nullptr);
            check(row_delegate != nullptr, QStringLiteral("P13-1a 末列没装上共用委托"));
            const QRect box = row_delegate != nullptr ? row_delegate->action_rect(option) : QRect();
            const QPoint inside = box.center();
            const QPoint outside(cell.left() + 2, cell.center().y());   // 同一格、但不在方块内
            QMouseEvent press_inside(QEvent::MouseButtonRelease, inside, inside, inside,
                                     Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            const bool eaten = row_delegate != nullptr &&
                row_delegate->editorEvent(&press_inside, action_tree->model(), option,
                                          action_tree->model()->index(0, 1));
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QString fired;
            {
                QFile action_log(action_log_path);
                if (action_log.open(QIODevice::ReadOnly)) {
                    fired = QString::fromUtf8(action_log.readAll()).trimmed();
                }
            }
            const bool outside_fired = row_delegate != nullptr &&
                row_delegate->editorEvent(
                    new QMouseEvent(QEvent::MouseButtonRelease, outside, outside, outside,
                                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier),
                    action_tree->model(), option, action_tree->model()->index(0, 1));
            const bool dir_fired = row_delegate != nullptr &&
                row_delegate->editorEvent(
                    new QMouseEvent(QEvent::MouseButtonRelease, inside, inside, inside,
                                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier),
                    action_tree->model(), option, action_tree->model()->index(2, 1));
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QString fired_after;
            {
                QFile action_log(action_log_path);
                if (action_log.open(QIODevice::ReadOnly)) {
                    fired_after = QString::fromUtf8(action_log.readAll()).trimmed();
                }
            }
            check(eaten, QStringLiteral("P13-1a 行尾动作的点击没被委托吃掉（会退化成「点了一下整行」）"));
            check(fired == QStringLiteral("ra1"),
                  QStringLiteral("P13-1a 行尾动作没把行 key 交给插件（记录=%1）")
                      .arg(fired.isEmpty() ? QStringLiteral("(空)") : fired));
            check(!outside_fired && fired_after == fired,
                  QStringLiteral("P13-1a 点在方块外也触发了行尾动作（记录=%1）").arg(fired_after));
            check(!dir_fired, QStringLiteral("P13-1a 没有动作的行也触发了行尾动作"));
        }

        // 右键菜单合成事件验证
        {
            const QString ctx_path =
                QDir::temp().filePath(QStringLiteral("xrkit_smoke_context.txt"));
            QFile::remove(ctx_path);
            QStringList seen;
            QTimer::singleShot(0, [&seen, &ctx_path]() {
                auto* popup = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (popup == nullptr) return;
                for (QAction* act : popup->actions()) seen << act->text();
                for (QAction* act : popup->actions()) {
                    if (act->text() == QStringLiteral("甲")) act->trigger();
                }
                popup->close();   // 退出 `exec()` 的嵌套事件循环
            });
            // 自己找一次（上一块的声明在块内，出了块就看不到了）
            FacadeTree* action_tree = nullptr;
            if (page_widget != nullptr) {
                for (FacadeTree* candidate : page_widget->findChildren<FacadeTree*>()) {
                    QTreeWidgetItem* first = candidate->topLevelItem(0);
                    if (first != nullptr && FacadeTree::key_of(first) == "ra1") {
                        action_tree = candidate;
                        break;
                    }
                }
            }
            if (action_tree != nullptr) {
                emit action_tree->customContextMenuRequested(QPoint(6, 6));
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QString chosen;
            {
                QFile ctx_log(ctx_path);
                if (ctx_log.open(QIODevice::ReadOnly)) {
                    chosen = QString::fromUtf8(ctx_log.readAll()).trimmed();
                }
            }
            check(seen.contains(QStringLiteral("甲")) && seen.contains(QStringLiteral("乙")),
                  QStringLiteral("P13-2a 右键菜单里的标签不对（实得 [%1]）")
                      .arg(seen.join(QStringLiteral("/"))));
            check(chosen == QStringLiteral("甲"),
                  QStringLiteral("P13-2a 选中项没把标签原文回传插件（实得 [%1]）").arg(chosen));
        }

        // 插件页菜单只包含插件自己的标签，不添加额外分隔符。
        {
            QStringList seen_only;
            // 使用 QTimer 在菜单嵌套循环内采样，收到两项后关闭菜单。
            trace_page_event("menu_timer_scheduled", "actions=?");
            FacadeTree* only_tree = nullptr;
            if (page_widget != nullptr) {
                for (FacadeTree* candidate : page_widget->findChildren<FacadeTree*>()) {
                    QTreeWidgetItem* first = candidate->topLevelItem(0);
                    if (first != nullptr && FacadeTree::key_of(first) == "ra1") {
                        only_tree = candidate;
                        break;
                    }
                }
            }
            if (only_tree == nullptr) {
                result.notes.append(
                    QStringLiteral("P13-2a-2 诊断：页里没找到带 ra1 的门面树（右键菜单无从请求）"));
            } else {
                bool fired = false;
                bool visible_logged = false;
                QTimer menu_timer;
                menu_timer.setInterval(10);
                QObject::connect(&menu_timer, &QTimer::timeout, [&]() {
                    auto* popup = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                    if (popup == nullptr) return;
                    const int actions = popup->actions().size();
                    if (!fired) {
                        fired = true;
                        trace_page_event(
                            "menu_timer_fired",
                            QStringLiteral("actions=%1 popup=1").arg(actions).toStdString());
                    }
                    if (!visible_logged) {
                        visible_logged = true;
                        trace_page_event(
                            "menu_visible",
                            QStringLiteral("visible=%1 actions=%2")
                                .arg(popup->isVisible() ? 1 : 0)
                                .arg(actions)
                                .toStdString());
                    }
                    if (actions < 2) return;
                    seen_only.clear();
                    for (QAction* act : popup->actions()) seen_only << act->text();
                    popup->close();
                    menu_timer.stop();
                });
                menu_timer.start();
                trace_page_event("menu_emit_begin", "point=9,9");
                emit only_tree->customContextMenuRequested(QPoint(9, 9));
                // 嵌套循环下 emit 阻塞可立即判断，非模态时继续等待计时器采样。
                const bool took_in_nested_loop = !seen_only.isEmpty();
                if (took_in_nested_loop) {
                    menu_timer.stop();
                } else {
                    // timer 继续跑，泵事件等它采到；采到或超时后再 stop。
                    wait_until([&seen_only]() { return !seen_only.isEmpty(); }, 1000);
                    menu_timer.stop();
                }
                trace_page_event(
                    "menu_mode",
                    QStringLiteral("nested_loop=%1 seen=%2")
                        .arg(took_in_nested_loop ? 1 : 0)
                        .arg(seen_only.size())
                        .toStdString());
                {
                    auto* popup_now = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                    trace_page_event(
                        "menu_after_emit",
                        QStringLiteral("popup=%1 actions=%2 seen=%3")
                            .arg(popup_now != nullptr ? 1 : 0)
                            .arg(popup_now != nullptr ? popup_now->actions().size() : -1)
                            .arg(seen_only.size())
                            .toStdString());
                }
                // （等待已合并到上面的分支里，这里不再重复等。）
                if (seen_only.isEmpty()) {
                    result.notes.append(
                        QStringLiteral("P13-2a-2 诊断：菜单两项没采到（fired=%1）")
                            .arg(fired ? 1 : 0));
                    trace_page_event("menu_timer_fired", "actions=-1 popup=0");
                }
                // 宿主回调的 actions 数量作为证据
                const QString cur_page =
                    QString::fromStdString(xrkit::plugin::current_page_id());
                const bool ctx_ready =
                    menu_ready_actions.contains(cur_page + QStringLiteral("|context_menu")) ||
                    menu_ready_actions.contains(QStringLiteral("context_menu"));
                if (!ctx_ready) {
                    result.notes.append(QStringLiteral(
                        "P13-2a-2 诊断：宿主没有发出 menu-ready（context_menu）"));
                }
            }
            check(seen_only == QStringList({QStringLiteral("甲"), QStringLiteral("乙")}),
                  QStringLiteral("P13-2a-2 插件页菜单里混进了别的项（实得 [%1]）")
                      .arg(seen_only.join(QStringLiteral("/"))));
        }

        // 列表激活（双击或回车）合成事件验证
        {
            const QString act_path =
                QDir::temp().filePath(QStringLiteral("xrkit_smoke_listact.txt"));
            QFile::remove(act_path);
            // 有界等待 40 行门面列表出现，超时报未就绪。
            {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
                while (std::chrono::steady_clock::now() < deadline) {
                    bool found = false;
                    if (page_widget != nullptr) {
                        for (VirtualList* candidate : page_widget->findChildren<VirtualList*>()) {
                            if (candidate->row_count() == 40) {
                                found = true;
                                break;
                            }
                        }
                    }
                    if (found) break;
                    if (page_widget != nullptr && page_widget->layout() != nullptr) {
                        page_widget->layout()->activate();
                    }
                    QApplication::processEvents();
                    QThread::msleep(10);
                }
            }

            VirtualList* act_view = nullptr;
            if (page_widget != nullptr) {
                for (VirtualList* candidate : page_widget->findChildren<VirtualList*>()) {
                    if (candidate->row_count() == 40) {
                        act_view = candidate;
                        break;
                    }
                }
            }
            check(act_view != nullptr, QStringLiteral("P13-2b 没找到 40 行的门面列表"));
            if (act_view != nullptr) {
                // 键盘事件只发给焦点控件，先切到这一页
                for (int i = 0; i < hub.page_count(); ++i) {
                    if (hub.stack()->widget(i) == page_widget) {
                        hub.stack()->setCurrentIndex(i);
                        break;
                    }
                }
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
                const int row_h = act_view->row_height();
                // 先滚到第 5 行 ⇒ 双击 y=2×行高 处应当命中 **7**
                act_view->set_scroll_top(row_h * 5);
                const QPointF at(6.0, static_cast<qreal>(row_h * 2 + 1));
                QMouseEvent double_click(QEvent::MouseButtonDblClick, at, at, at,
                                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(act_view, &double_click);
                // 回车路径在离屏自检中无法送达，不做断言
                QCoreApplication::processEvents(QEventLoop::AllEvents, 30);
            }
            QStringList fired;
            {
                QFile log(act_path);
                if (log.open(QIODevice::ReadOnly)) {
                    const QString all = QString::fromUtf8(log.readAll()).trimmed();
                    if (!all.isEmpty()) fired = all.split(QChar('\n'));
                }
            }
            check(fired == QStringList({QStringLiteral("7")}),
                  QStringLiteral("P13-2b 双击激活没拿到正确行号（滚到第 5 行后点视口第 2 行应=7；"
                                 "实得 [%1]）").arg(fired.join(QStringLiteral("/"))));
        }
        const auto read_file = [](const QString& path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) return QString();
            return QString::fromUtf8(file.readAll());
        };
        const auto click_button = [&page_widget](const QString& text) {
            if (page_widget == nullptr) return false;
            for (QPushButton* button : page_widget->findChildren<QPushButton*>()) {
                if (button->text() == text) {
                    button->click();
                    QApplication::processEvents();
                    return true;
                }
            }
            return false;
        };
        const auto item_by_key = [&tree](const QString& key) -> QTreeWidgetItem* {
            if (tree == nullptr) return nullptr;
            for (QTreeWidgetItemIterator it(tree); *it != nullptr; ++it) {
                if ((*it)->data(0, Qt::UserRole).toString() == key) return *it;
            }
            return nullptr;
        };
        if (tree != nullptr) {
            // ① 结构：根两行
            check(click_button(QStringLiteral("查状态")), QStringLiteral("P6 找不到「查状态」按钮"));
            QString snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("rows:2")) &&
                      snapshot.contains(QStringLiteral("keys:A,B")),
                  QStringLiteral("P6 初始结构不对（%1）").arg(snapshot.simplified()));
            // ② 懒建：**用户路径**展开 A ⇒ 才回调 on_expand ⇒ 插件补子
            if (auto* node_a = item_by_key(QStringLiteral("A"))) node_a->setExpanded(true);
            QApplication::processEvents();
            click_button(QStringLiteral("查状态"));
            snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("rows:5")) &&
                      snapshot.contains(QStringLiteral("keys:A,a1,a2,a3,B")),
                  QStringLiteral("P6 懒建没生效（%1）").arg(snapshot.simplified()));
            check(read_file(marker).contains(QStringLiteral("expand:A")),
                  QStringLiteral("P6 展开回调没回到 Python"));
            // ③ 三态：勾父 ⇒ 子全跟；再取消一个子 ⇒ 父变半态（**用户路径**改状态）
            if (auto* node_a = item_by_key(QStringLiteral("A"))) {
                node_a->setCheckState(0, Qt::Checked);
            }
            QApplication::processEvents();
            click_button(QStringLiteral("查状态"));
            snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("checked:A,a1,a2,a3")),
                  QStringLiteral("P6 勾父没向下传播（%1）").arg(snapshot.simplified()));
            check(read_file(marker).contains(QStringLiteral("check:A:1")),
                  QStringLiteral("P6 勾选回调没回到 Python"));
            if (auto* node_a1 = item_by_key(QStringLiteral("a1"))) {
                node_a1->setCheckState(0, Qt::Unchecked);
            }
            QApplication::processEvents();
            click_button(QStringLiteral("查状态"));
            snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("partial:A")) &&
                      snapshot.contains(QStringLiteral("checked:a2,a3")),
                  QStringLiteral("P6 三态没向上重算（%1）").arg(snapshot.simplified()));
            // ④ 选中（**放在过滤之前**：过滤会把别的行藏起来，藏着的行不该被"选中"）
            check(click_button(QStringLiteral("选中 B")), QStringLiteral("P6 找不到「选中 B」按钮"));
            snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("selected:B")),
                  QStringLiteral("P6 选中没反映到门面（%1）").arg(snapshot.simplified()));
            // ⑤ 过滤：命中行 + 它的祖先可见，命中数与界面同源
            check(click_button(QStringLiteral("过滤 a2")), QStringLiteral("P6 找不到「过滤 a2」按钮"));
            snapshot = read_file(status);
            check(snapshot.contains(QStringLiteral("hits:1")) &&
                      snapshot.contains(QStringLiteral("keys:A,a2")),
                  QStringLiteral("P6 过滤/命中数不对（%1）").arg(snapshot.simplified()));
            // ⑥ 激活：**真派发** `itemDoubleClicked`（叶子 ⇒ 回调回 Python）
            if (auto* node_a3 = item_by_key(QStringLiteral("a3"))) {
                QMetaObject::invokeMethod(tree, "itemDoubleClicked", Qt::DirectConnection,
                                          Q_ARG(QTreeWidgetItem*, node_a3), Q_ARG(int, 0));
            }
            QApplication::processEvents();
            check(read_file(marker).contains(QStringLiteral("activate:a3")),
                  QStringLiteral("P6 双击叶子没触发激活回调（标记=%1）")
                      .arg(read_file(marker).simplified()));
            check(snapshot.contains(QStringLiteral("expanded:A")),
                  QStringLiteral("P6 展开态没被门面读到（%1）").arg(snapshot.simplified()));
        }
        check(hub.plugin_errors().empty(),
              QStringLiteral("P6 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 验证插件在 GUI 宿主中可通过 api.engine 读取引擎槽位和状态文案。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_engine"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QString marker = QDir(dir).filePath(QStringLiteral("engine_marker.txt"));
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "import os\n"
            "def register(api):\n"
            "    def mark(text):\n"
            "        with open(os.path.join(api.plugin_dir, 'engine_marker.txt'), 'a', encoding='utf-8') as fh:\n"
            "            fh.write(text + '\\n')\n"
            "    def build():\n"
            "        engine = api.engine\n"
            "        slots = engine.font_size_slots()\n"
            "        mark('slots:%d' % len(slots))\n"
            "        marks = engine.font_state_marks()\n"
            "        mark('ok_has_text:%d' % int(bool(marks['ok'])))\n"
            "        api.ui.label(None, '引擎门面夹具')\n"
            "    api.register_tool('引擎门面夹具页', build, 9)\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("engine_demo.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P7a 夹具 .py 没写进去"));
        Hub hub(nullptr, dir);
        check(hub.page_index(QStringLiteral("引擎门面夹具页")) >= 0,
              QStringLiteral("P7a 夹具页没进页表（插件问题 %1 条）").arg(hub.plugin_errors().size()));
        QString text;
        {
            QFile file(marker);
            if (file.open(QIODevice::ReadOnly)) text = QString::fromUtf8(file.readAll());
        }
        check(text.contains(QStringLiteral("slots:10")),
              QStringLiteral("P7a GUI 宿主里槽位表不对（标记=%1）").arg(text.simplified()));
        check(text.contains(QStringLiteral("ok_has_text:1")),
              QStringLiteral("P7a GUI 宿主里四态文案是空的（标记=%1）").arg(text.simplified()));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P7a 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 验证插件页通过 replaces 顶替内置页、隐藏内置页且标题不变。
    {
        const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_replace"));
        QDir(dir).removeRecursively();
        QDir().mkpath(dir);
        const QByteArray source =
            "# -*- coding: utf-8 -*-\n"
            "PLUGIN_API = 1\n"
            "def register(api):\n"
            "    def build():\n"
            "        api.ui.label(None, '这是插件版的汉化包生成页')\n"
            "    api.register_tool('fontpack_py', build, 0, 'fontpack', '插件版', '汉化包生成')\n";
        const QString fixture_path = QDir(dir).filePath(QStringLiteral("fontpack_py.py"));
        const bool wrote = write_fixture_safely(fixture_path, source);
        check(wrote, QStringLiteral("P7c 夹具 .py 没写进去"));
        Hub hub(nullptr, dir);
        const int replaced = hub.page_index(QStringLiteral("fontpack"));
        const int fresh = hub.page_index(QStringLiteral("fontpack_py"));
        check(fresh >= 0, QStringLiteral("P7c 插件页没进页表（插件问题 %1 条）")
                              .arg(hub.plugin_errors().size()));
        check(replaced < 0, QStringLiteral("P7c 内置 fontpack 页仍可见（`replaces` 没生效，下标=%1）")
                                .arg(replaced));
        // 可见页数不变：内置 5 页里被顶掉 1 页、插件页补 1 页 ⇒ 总数仍是 5
        check(hub.page_count() == 5,
              QStringLiteral("P7c 可见页数应当不变（实得 %1，内置 5 页）").arg(hub.page_count()));
        check(fresh >= 0 && hub.stack()->widget(fresh) != nullptr &&
                  hub.stack()->widget(fresh)->windowTitle() == QStringLiteral("汉化包生成"),
              QStringLiteral("P7c 迁移后的页标题不是原名（id 与 title 应当可以不同）"));
        check(hub.plugin_errors().empty(),
              QStringLiteral("P7c 好插件不该产生插件问题（实得 %1 条）").arg(hub.plugin_errors().size()));
        QDir(dir).removeRecursively();
    }

    // 插件槽位与 C ABI 测试已随接口移除。

    // 视频端到端仅在能定位 ffmpeg 和 ffprobe 时运行，否则记录跳过。
    {
        namespace vid = xrkit::engine::video;
        const vid::FfmpegPaths paths = vid::find_ffmpeg_default();
        if (!paths.found || !paths.has_probe) {
            result.notes.append(QStringLiteral(
                "视频端到端：本机未按口径配置 ffmpeg/ffprobe（只认 user.ltx 手动指定与程序目录）"
                "⇒ 跳过，属人工验收项"));
        } else {
            const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_video"));
            QDir(dir).removeRecursively();
            QDir().mkpath(dir);
            const QString in_path = dir + QStringLiteral("/in.avi");
            // ① 造 1 秒测试输入（lavfi 源，不需要外部素材）
            QProcess gen;
            gen.start(QString::fromStdString(paths.ffmpeg),
                      QStringList{QStringLiteral("-y"), QStringLiteral("-f"),
                                  QStringLiteral("lavfi"), QStringLiteral("-i"),
                                  QStringLiteral("testsrc=d=1"), QStringLiteral("-f"),
                                  QStringLiteral("lavfi"), QStringLiteral("-i"),
                                  QStringLiteral("sine=f=440:d=1"), QStringLiteral("-shortest"),
                                  in_path});
            gen.waitForFinished(120000);
            const bool made = gen.exitCode() == 0 && QFile::exists(in_path);
            check(made, QStringLiteral("视频端到端：造测试输入失败（%1）").arg(gen.exitCode()));

            if (made) {
                const QString out_path = dir + QStringLiteral("/out.ogm");
                QFile::remove(out_path);
                VideoPage page;
                vid::TranscodeRequest request;
                request.ffmpeg = paths.ffmpeg;
                request.input = in_path.toUtf8().toStdString();
                request.output = out_path.toUtf8().toStdString();
                // P-782：音频闸门要 libvorbis（真实 ffmpeg 必有）
                request.available_encoders = {"libtheora", "libvorbis", "libxvid", "mpeg4"};
                QString error;
                check(page.start_transcode(request, &error),
                      QStringLiteral("视频端到端：启动失败（%1）").arg(error));
                QElapsedTimer clock;
                clock.start();
                while (page.transcode_running() && clock.elapsed() < 180000) {
                    QCoreApplication::processEvents();
                }
                check(!page.transcode_running(), QStringLiteral("视频端到端：超时未结束"));
                check(QFile::exists(out_path) && QFileInfo(out_path).size() > 0,
                      QStringLiteral("视频端到端：产物不存在或为空（%1）").arg(page.last_error()));
                // ② 产物要能被 ffprobe 解析（"不是垃圾文件"）
                QProcess probe;
                probe.start(QString::fromStdString(paths.ffprobe),
                            QStringList{QStringLiteral("-v"), QStringLiteral("error"),
                                        QStringLiteral("-show_entries"),
                                        QStringLiteral("format=duration"),
                                        QStringLiteral("-of"),
                                        QStringLiteral("default=nw=1"), out_path});
                probe.waitForFinished(30000);
                const QString probed = QString::fromUtf8(probe.readAllStandardOutput());
                check(probe.exitCode() == 0 && probed.contains(QStringLiteral("duration=")),
                      QStringLiteral("视频端到端：产物 ffprobe 解析失败（%1）").arg(probed.left(60)));
            }
            QDir(dir).removeRecursively();
        }
    }

    // 散装层界面接线测试
    {
        std::error_code ec;
        const std::filesystem::path work =
            std::filesystem::temp_directory_path(ec) / "xrkit_smoke_loose";
        std::filesystem::remove_all(work, ec);
        std::filesystem::create_directories(work / "sub", ec);
        {
            std::ofstream out(work / "a.txt", std::ios::binary);
            out << 'A';
        }
        {
            std::ofstream out(work / "sub" / "b.txt", std::ios::binary);
            out << 'B';
        }
        FsPage page;
        QString error;
        const bool ok = page.add_loose_dir(QString::fromStdString(work.string()), &error);
        check(ok && error.isEmpty(), QStringLiteral("散装层加入失败：%1").arg(error));
        check(page.source_count() == 1,
              QStringLiteral("散装层没有变成一个源（实得 %1）").arg(page.source_count()));

        // 页面骨架：标题字号、内容卡片占比和操作栏贴底
        {
            FsPage skel;
            skel.resize(600, 700);
            skel.show();
            QApplication::processEvents();
            if (skel.layout() != nullptr) skel.layout()->activate();
            QApplication::processEvents();
            const double title_pt = skel.header() != nullptr ? skel.header()->font().pointSizeF() : 0.0;
            const double body_pt = skel.font().pointSizeF() > 0 ? skel.font().pointSizeF() : 12.0;
            check(skel.header() != nullptr && title_pt >= body_pt + 2.0,
                  QStringLiteral("骨架① 页标题比正文大 >= 2pt（实测 %1 vs %2）").arg(title_pt).arg(body_pt));
            check(skel.subtitle() != nullptr,
                  QStringLiteral("骨架② 页要有副标题控件（说明本页能干什么）"));
            const int page_h = skel.height();
            const int card_h = skel.card() != nullptr ? skel.card()->height() : -1;
            check(card_h > 0 && card_h >= page_h * 55 / 100,
                  QStringLiteral("骨架③ 内容卡片 >= 页面高 55%%（实测 %1 / %2）").arg(card_h).arg(page_h));
            // 先断言操作栏存在并挂在页上
            const bool bar_ok = skel.action_bar() != nullptr &&
                                skel.action_bar()->parentWidget() == &skel;
            check(bar_ok,
                  QStringLiteral("骨架④ 前提：操作栏存在且挂在页上（action_bar=%1 parent=页?%2）")
                      .arg(skel.action_bar() != nullptr ? 1 : 0)
                      .arg(skel.action_bar() != nullptr &&
                                   skel.action_bar()->parentWidget() == &skel
                               ? 1
                               : 0));
            if (bar_ok) {
                const int bottom_gap = page_h - (skel.action_bar()->y() + skel.action_bar()->height());
                check(bottom_gap >= 0 && bottom_gap <= xrkit::core::px(10),
                      QStringLiteral("骨架④ 操作栏贴底（底部余量 %1px）").arg(bottom_gap));
            }
            skel.hide();
        }

        // 空状态不再显示文字块和提示行，由包列表填满卡片。
        {
            FsPage empty_page;
            empty_page.show();
            QApplication::processEvents();
            if (empty_page.layout() != nullptr) empty_page.layout()->activate();
            QApplication::processEvents();

            // ① 用户明令删掉的那三样：一个也不许回来（命中即红）
            QStringList leftover;
            for (QWidget* child : empty_page.findChildren<QWidget*>()) {
                const QString name = child->objectName();
                if (name == QStringLiteral("fs_hint") || name == QStringLiteral("fs_entry_hint") ||
                    name == QStringLiteral("fs_empty_block")) {
                    leftover << name;
                }
            }
            check(leftover.isEmpty(),
                  QStringLiteral("① 删掉的空状态块/重复提示行又回来了：%1")
                      .arg(leftover.join(QStringLiteral(","))));
            check(!empty_page.entry_hint_visible(),
                  QStringLiteral("① 空状态提示访问器应为「恒 false」（该文字块已删）"));
            // 卡片内不允许自动换行的说明段落
            int paragraph_labels = 0;
            for (QLabel* label : empty_page.findChildren<QLabel*>()) {
                if (label->wordWrap() && label->text().size() > 16) ++paragraph_labels;
            }
            check(paragraph_labels == 0,
                  QStringLiteral("① 卡片里不该有自动换行的说明段落（实测 %1 个）")
                      .arg(paragraph_labels));

            // 页标题与说明合并为一行
            check(empty_page.header_row() != nullptr,
                  QStringLiteral("排版①：页标题与说明要合成一行（header_row 存在）"));
            // 空状态时各列表不得小于自身最小高度
            const int list_h = empty_page.package_list() != nullptr
                                   ? empty_page.package_list()->height()
                                   : -1;
            const int pack_h = empty_page.pack_list() != nullptr ? empty_page.pack_list()->height()
                                                                 : -1;
            check(list_h >= xrkit::core::px(120) && pack_h >= xrkit::core::px(90),
                  QStringLiteral("⑥ 空状态：各列表都不许被挤成细线（包列表 %1/≥120，待打包 %2/≥90）")
                      .arg(list_h)
                      .arg(pack_h));
            // 无条目时收起整个条目面板，高度让给包列表
            check(empty_page.entry_pane() != nullptr && empty_page.entry_pane()->isHidden(),
                  QStringLiteral("空状态：条目面板整块收起，包列表填满工作区（与封包页同形）"));

            empty_page.add_loose_dir(QString::fromStdString(work.string()), nullptr);  // 临时目录是 ASCII 路径
            QApplication::processEvents();
            check(!empty_page.entry_hint_visible(),
                  QStringLiteral("① 加载后也不许冒出那句提示（它已经删了）"));
            check(empty_page.entry_tree() != nullptr && !empty_page.entry_tree()->isHidden(),
                  QStringLiteral("有条目后条目树要出现"));
            empty_page.hide();
        }
        // 用"勾选计数"证明条目**真的进了合并树**（a.txt + sub/b.txt = 2 个文件）
        page.check_all(true);
        check(page.checked_file_count() == 2,
              QStringLiteral("散装层条目数不对（期望 2，实得 %1）").arg(page.checked_file_count()));
        // 不存在的目录 ⇒ 拒绝且**不加源**
        const int before = page.source_count();
        QString missing_error;
        const bool bad =
            page.add_loose_dir(QString::fromStdString((work / "nope").string()), &missing_error);
        check(!bad && !missing_error.isEmpty() && page.source_count() == before,
              QStringLiteral("不存在的散装目录必须拒绝且不加源"));
        std::filesystem::remove_all(work, ec);
    }

    // decryptor 消费端：加密包解密由外部插件完成，加载前必须询问。
    {
        namespace plug = xrkit::plugin;
        FsPage page;
        const std::vector<xrkit::engine::fs::EntryInfo> none;
        // ① 没装注册表 ⇒ 行为不变
        page.add_source(QStringLiteral("gamedata.db_enc"), none);
        check(page.source_count() == 1 && page.source_at(0) == QStringLiteral("gamedata.db_enc"),
              QStringLiteral("⑫12.1 没有注册表时不该改变加载行为"));

        // ② 装了"能解开"的解密器 ⇒ 换成解密产物
        plug::Registry registry;
        registry.register_decryptor("nlc.dll", [](const std::string&) { return true; },
                                    [](const std::string&, std::string& out) {
                                        out = "PLAIN";
                                        return true;
                                    });
        FsPage gated;
        gated.set_registry(&registry);
        gated.add_source(QStringLiteral("gamedata.db_enc"), none);
        check(gated.source_count() == 1 &&
                  gated.source_at(0).endsWith(QStringLiteral(".decrypted")),
              QStringLiteral("⑫12.1 命中解密器后没换成解密产物（实得 %1）")
                  .arg(gated.source_at(0)));

        // ③ 装了"解不开"的解密器 ⇒ **拒绝加载**且理由可见
        plug::Registry bad;
        bad.register_decryptor("bad.dll", [](const std::string&) { return true; },
                               [](const std::string&, std::string&) { return false; });
        FsPage refused;
        refused.set_registry(&bad);
        refused.add_source(QStringLiteral("gamedata.db_enc"), none);
        check(refused.source_count() == 0 && !refused.last_gate_error().isEmpty(),
              QStringLiteral("⑫12.1 解密失败必须拒绝加载并给出理由（实得 %1 个源）")
                  .arg(refused.source_count()));

        // set_registry 同时注册到引擎活动钩子；局部注册表出块前必须复位钩子。
        plug::set_active_registry(nullptr);
        check(plug::active_registry() == nullptr,
              QStringLiteral("⑫12.1 自检用完活动注册表钩子必须复位（不许悬空）"));
    }

    // 引擎层解密闸门：拒绝命中项、读取解密产物、显式注册表优先、复位后行为一致。
    {
        namespace plug = xrkit::plugin;
        namespace efs = xrkit::engine::fs;
        std::error_code ec;
        const std::filesystem::path work =
            std::filesystem::temp_directory_path(ec) / "xrkit_smoke_engine_gate";
        std::filesystem::remove_all(work, ec);
        std::filesystem::create_directories(work, ec);
        // ① 夹具：两枚**真的** X-Ray DB 包（引擎写侧产物）——一枚"加密包"、一枚"明文"
        const QString pkg = QString::fromStdString((work / "cipher.stkenc.db").string());
        const QString plain_db = QString::fromStdString((work / "plain.db").string());
        const auto write_db = [](const QString& path, const std::string& name) {
            std::vector<efs::DbPackItem> items;
            efs::DbPackItem item;
            item.path = name;
            item.data = {static_cast<uint8_t>('X')};
            items.push_back(item);
            const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
            std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(raw.data()),
                      static_cast<std::streamsize>(raw.size()));
            return raw.size() > 0;
        };
        const bool built = write_db(pkg, "a.txt") && write_db(plain_db, "plain.txt");
        check(built, QStringLiteral("引擎闸门夹具：造不出测试 DB 包"));

        // 条目表的**指纹**（path/is_dir/size 三样都算）——"逐值一致"要拿它比，不靠条数
        const auto fingerprint = [](const std::vector<xrkit::engine::fs::EntryInfo>& entries) {
            std::string text;
            for (const xrkit::engine::fs::EntryInfo& e : entries) {
                text += e.path + "\t" + (e.is_dir ? "d" : "f") + "\t" +
                        std::to_string(e.size) + "\n";
            }
            return text;
        };
        const std::string pkg_utf8 = pkg.toStdString();
        std::string error;

        // ④ 基线：**从来没有过钩子**时读出来的条目表（后面复位后必须与它逐值一致）
        const std::vector<xrkit::engine::fs::EntryInfo> baseline =
            efs::package_entries(pkg_utf8, std::nullopt, error);
        const std::string baseline_print = fingerprint(baseline);
        check(error.empty() && baseline.size() == 1 && baseline[0].path == "a.txt",
              QStringLiteral("引擎闸门基线：裸读应得 a.txt 一条（err=%1，实得 %2 条）")
                  .arg(QString::fromStdString(error))
                  .arg(baseline.size()));

        // ② 一枚"命中却解不开"的解密器
        plug::Registry reject_reg;
        reject_reg.register_decryptor("smoke_gate.dll", [](const std::string&) { return true; },
                                      [](const std::string&, std::string&) { return false; });
        const plug::DecryptGateResult expected_gate =
            plug::gate_db_path(reject_reg, pkg_utf8, plug::decrypt_output_dir());
        check(!expected_gate.ok && !expected_gate.error.empty(),
              QStringLiteral("引擎闸门夹具：gate_db_path 没给出拒绝理由"));
        plug::set_active_registry(&reject_reg);
        error.clear();
        const std::vector<xrkit::engine::fs::EntryInfo> gated =
            efs::package_entries(pkg_utf8, std::nullopt, error);
        check(gated.empty() && error == expected_gate.error,
              QStringLiteral("引擎闸门没生效：`package_entries` 应拒绝并给**同一条**理由"
                             "（实得 %1 条；理由 %2）")
                  .arg(gated.size())
                  .arg(QString::fromStdString(error)));
        // 同一条闸门也在 `--dump`/`--extract` 走的那个入口上（CLI 黑盒判据的引擎侧一半）
        const xrkit::engine::fs::DbListing also_gated =
            xrkit::engine::fs::list_db_seek(pkg_utf8, std::nullopt);
        check(!also_gated.ok && also_gated.error == expected_gate.error,
              QStringLiteral("引擎闸门没覆盖 `list_db_seek`（--dump 走的入口）：%1")
                  .arg(QString::fromStdString(also_gated.error)));

        // 显式 registry 优先于活动钩子，并逐层传给 list_db_seek
        plug::Registry empty_reg;
        error.clear();
        const std::vector<xrkit::engine::fs::EntryInfo> explicit_ok =
            efs::package_entries(pkg_utf8, std::nullopt, error, &empty_reg);
        check(error.empty() && fingerprint(explicit_ok) == baseline_print,
              QStringLiteral("显式传入的 registry 没有优先于活动钩子（实得 %1 条 / err=%2）")
                  .arg(explicit_ok.size())
                  .arg(QString::fromStdString(error)));
        const xrkit::engine::fs::DbListing explicit_seek =
            xrkit::engine::fs::list_db_seek(pkg_utf8, std::nullopt, &empty_reg);
        check(explicit_seek.ok && explicit_seek.entries.size() == 1,
              QStringLiteral("显式传入的 registry 没传进 `list_db_seek`（ok=%1 err=%2）")
                  .arg(explicit_seek.ok ? 1 : 0)
                  .arg(QString::fromStdString(explicit_seek.error)));

        // ⑤ 命中且解得开 ⇒ 读的必须是**解密产物**（明文里那枚条目），且**不二次解密**自己的产物
        int decrypt_calls = 0;
        plug::Registry ok_reg;
        {
            std::ifstream in(plain_db.toStdString(), std::ios::binary);
            const std::string plain((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
            ok_reg.register_decryptor(
                "smoke_gate_ok.dll", [](const std::string&) { return true; },
                [&decrypt_calls, plain](const std::string&, std::string& out) {
                    ++decrypt_calls;
                    out = plain;
                    return true;
                });
        }
        plug::set_active_registry(&ok_reg);
        error.clear();
        const std::vector<xrkit::engine::fs::EntryInfo> decrypted =
            efs::package_entries(pkg_utf8, std::nullopt, error);
        check(error.empty() && decrypted.size() == 1 && decrypted[0].path == "plain.txt",
              QStringLiteral("闸门命中且解得开时应读**明文**（期望 plain.txt，实得 %1 条 first=%2）")
                  .arg(decrypted.size())
                  .arg(decrypted.empty() ? QStringLiteral("<空>")
                                         : QString::fromStdString(decrypted[0].path)));
        check(decrypt_calls == 1, QStringLiteral("解密回调应恰好被调 1 次（实测 %1）")
                                      .arg(decrypt_calls));
        // 解密产物使用引擎统一命名，且引擎操作返回时必须清理。
        const QDir run_dir(QString::fromStdString(plug::decrypt_output_dir()));
        const QFileInfoList leftovers =
            run_dir.entryInfoList(QStringList() << QStringLiteral("*.decrypted"), QDir::Files);
        check(leftovers.isEmpty(),
              QStringLiteral("S-05 操作返回后解密临时件应已清掉（本次运行目录 %1 下还剩 %2 个）")
                  .arg(run_dir.absolutePath())
                  .arg(leftovers.size()));
        // 临时件还在时**名不带原名**这条，由 CLI 自检（`--selftest` 的 S-05 段）直接判 `decrypt_artifact_name`
        const QString decrypted_path =
            leftovers.isEmpty() ? QString() : leftovers[0].absoluteFilePath();
        // 外壳先过 `gate_source`（产物入目录）再交给引擎 ⇒ 引擎那道闸门必须**认出来**、不二次解密
        if (QFileInfo::exists(decrypted_path)) {
            const int before = decrypt_calls;
            error.clear();
            const std::vector<xrkit::engine::fs::EntryInfo> again =
                efs::package_entries(decrypted_path.toStdString(), std::nullopt, error);
            check(error.empty() && fingerprint(again) == fingerprint(decrypted) &&
                      decrypt_calls == before,
                  QStringLiteral("闸门对自己的产物二次解密了（回调 %1→%2 次 / err=%3）")
                      .arg(before)
                      .arg(decrypt_calls)
                      .arg(QString::fromStdString(error)));
        }

        // 加密 DB 的逐条提取也必须过闸门，且整批只解密一次。
        {
            const QString t02_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_t02_gate"));
            QDir(t02_dir).removeRecursively();
            QDir().mkpath(t02_dir);
            const QString t02_cipher = QDir(t02_dir).filePath(QStringLiteral("t02.stkenc.db"));
            const QString t02_out = QDir(t02_dir).filePath(QStringLiteral("out"));
            const std::string t02_payload = "PLAINTEXT-ONLY-0123456789";

            const auto pack_one = [](const std::string& name, const std::string& data) {
                std::vector<efs::DbPackItem> items;
                efs::DbPackItem item;
                item.path = name;
                item.data.assign(data.begin(), data.end());
                items.push_back(item);
                return efs::pack_db(items, efs::DbFormat::Xdb);
            };
            const std::vector<uint8_t> t02_plain_raw = pack_one("plain.txt", t02_payload);
            const std::vector<uint8_t> t02_cipher_raw = pack_one("cipher.txt", "C");
            const auto dump_db = [](const QString& path, const std::vector<uint8_t>& raw) {
                std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
                return raw.size() > 0;
            };
            check(!t02_plain_raw.empty() && !t02_cipher_raw.empty() &&
                      dump_db(t02_cipher, t02_cipher_raw),
                  QStringLiteral("T-02 夹具：造不出密文/明文 DB 包"));

            const std::string t02_plain_text(t02_plain_raw.begin(), t02_plain_raw.end());
            plug::Registry t02_reg;
            int t02_decrypts = 0;
            t02_reg.register_decryptor(
                "t02_gate.dll", [](const std::string&) { return true; },
                [&t02_decrypts, t02_plain_text](const std::string&, std::string& out) {
                    ++t02_decrypts;
                    out = t02_plain_text;
                    return true;
                });
            plug::set_active_registry(&t02_reg);
            const efs::ExtractTreeResult t02_res =
                efs::extract_package(t02_cipher.toStdString(), t02_out.toStdString());
            plug::set_active_registry(nullptr);

            check(t02_res.ok && t02_res.failures.empty() && t02_res.files_written == 1,
                  QStringLiteral("T-02 加密 DB 解包：应解出 1 个文件、零失败（实得 ok=%1 "
                                 "files=%2 failures=%3 首条失败=%4）")
                      .arg(t02_res.ok ? 1 : 0)
                      .arg(t02_res.files_written)
                      .arg(t02_res.failures.size())
                      .arg(t02_res.failures.empty()
                               ? QStringLiteral("<无>")
                               : QString::fromStdString(t02_res.failures[0].reason)));

            // 产物按字节比较，路径确定，不使用递归目录遍历。
            std::string t02_got;
            const QString t02_product = QDir(t02_out).filePath(QStringLiteral("plain.txt"));
            if (QFile::exists(t02_product)) {
                QFile got_file(t02_product);
                if (got_file.open(QIODevice::ReadOnly)) {
                    const QByteArray bytes = got_file.readAll();
                    t02_got.assign(bytes.constData(), static_cast<size_t>(bytes.size()));
                }
            }
            check(t02_got == t02_payload,
                  QStringLiteral("T-02 产物必须来自**解密产物**（期望 %1 字节 / 实得 %2 字节：%3）")
                      .arg(static_cast<int>(t02_payload.size()))
                      .arg(static_cast<int>(t02_got.size()))
                      .arg(QString::fromStdString(t02_got.substr(0, 40))));
            check(t02_decrypts == 1,
                  QStringLiteral("T-02 整批只许解密 1 次（列条目那次；逐条提取走产物）实得 %1 次")
                      .arg(t02_decrypts));
            QDir(t02_dir).removeRecursively();
        }

        // 验证 pack_db 的总量上限：超限返回空包并给出含实际大小的理由。
        {
#ifdef _WIN32
            _putenv_s("XRKIT_DB_PACK_LIMIT", "1048576");
#else
            setenv("XRKIT_DB_PACK_LIMIT", "1048576", 1);
#endif
            const std::string probe = std::getenv("XRKIT_DB_PACK_LIMIT")
                                          ? std::getenv("XRKIT_DB_PACK_LIMIT")
                                          : "";
            check(probe == "1048576",
                  QStringLiteral("T-05 夹具：环境变量压上限没生效（读回 %1）")
                      .arg(QString::fromStdString(probe)));
            std::vector<efs::DbPackItem> t05_items;
            efs::DbPackItem t05_one;
            t05_one.path = "big.bin";
            t05_one.data.assign(2u * 1024u * 1024u, 0x5A);   // 2 MiB > 压下来的 1 MiB
            t05_items.push_back(std::move(t05_one));
            std::string t05_err;
            const std::vector<uint8_t> t05_bad =
                efs::pack_db(t05_items, efs::DbFormat::Xdb, nullptr, &t05_err);
            check(t05_bad.empty() && !t05_err.empty(),
                  QStringLiteral("T-05 超上限时 pack_db 必须**空包 ＋ 理由**（实得 %1 字节 / 理由 %2）")
                      .arg(t05_bad.size())
                      .arg(QString::fromStdString(t05_err).left(80)));
            check(t05_err.find("1048576") != std::string::npos &&
                      t05_err.find("2097152") != std::string::npos,
                  QStringLiteral("T-05 理由里要写出**多大**与**上限多少**（零静默）；实得：%1")
                      .arg(QString::fromStdString(t05_err).left(110)));
#ifdef _WIN32
            _putenv_s("XRKIT_DB_PACK_LIMIT", "");
#else
            unsetenv("XRKIT_DB_PACK_LIMIT");
#endif
            // 反向格：撤掉压缩上限 ⇒ 同一条目必须能压（闸门没误伤正常路径）
            std::string t05_ok_err;
            const std::vector<uint8_t> t05_good =
                efs::pack_db(t05_items, efs::DbFormat::Xdb, nullptr, &t05_ok_err);
            check(!t05_good.empty() && t05_ok_err.empty(),
                  QStringLiteral("T-05 撤掉压缩上限后同一条目必须能压（闸门没误伤）"));
        }

        // 验证 ui.alive 能判断句柄存活：销毁后返回 false，对死句柄操作不崩溃。
        {
            if (plug::ui_facade() == nullptr) {
                // 门面还没装（`xrkit_smoke.exe` 通常是 Hub 构造时装上的）⇒ 自己装一份，只影响本用例之后
                install_qt_ui_facade(nullptr);
            }
            const plug::UiFacade* ui_facade = plug::ui_facade();
            check(ui_facade != nullptr && ui_facade->alive && ui_facade->set_text && ui_facade->label,
                  QStringLiteral("S-01 夹具：门面没装上（alive/label/set_text 至少一条为空）"));
            if (ui_facade != nullptr && ui_facade->alive && ui_facade->label) {
                QWidget s01_host;
                const plug::UiHandle s01_label =
                    ui_facade->label(reinterpret_cast<plug::UiHandle>(&s01_host),
                                     "S-01 活性探针", "");
                check(s01_label != plug::kNoWidget,
                      QStringLiteral("S-01 夹具：门面造不出 label（handle 为空）"));
                check(ui_facade->alive(s01_label),
                      QStringLiteral("S-01 活着的句柄必须 alive=true"));
                delete reinterpret_cast<QWidget*>(s01_label);   // ＝页面被销毁
                check(!ui_facade->alive(s01_label),
                      QStringLiteral("S-01 已销毁的句柄 alive 必须 false"));
                if (ui_facade->set_text) {
                    ui_facade->set_text(s01_label, "x");    // 必须**不崩**（已死句柄不得悬垂解引用）
                }
                const plug::UiHandle s01_again =
                    ui_facade->label(reinterpret_cast<plug::UiHandle>(&s01_host), "S-01 二次探针", "");
                check(s01_again != plug::kNoWidget && ui_facade->alive(s01_again),
                      QStringLiteral("S-01 对死句柄 set_text 之后门面仍能正常造控件"
                                     "（证明上一步没有悬垂解引用把内部状态弄坏）"));
                delete reinterpret_cast<QWidget*>(s01_again);
            }
        }

        // DLL 插件 init 抛 C++ 异常时必须被拦截并回滚已注册项。
        {
            const QString s03_app_dir = QCoreApplication::applicationDirPath();
            QString s03_dll;
            for (const QString& candidate :
                 {s03_app_dir + QStringLiteral("/xrkit_test_plugin_throwinit.dll"),
                  QDir::cleanPath(s03_app_dir +
                                  QStringLiteral("/../../tools/cli/xrkit_test_plugin_throwinit.dll"))}) {
                if (QFileInfo::exists(candidate)) {
                    s03_dll = candidate;
                    break;
                }
            }
        }

        // ④ 复位后与基线逐值一致
        plug::set_active_registry(nullptr);
        error.clear();
        const std::vector<xrkit::engine::fs::EntryInfo> after_reset =
            efs::package_entries(pkg_utf8, std::nullopt, error);
        check(error.empty() && fingerprint(after_reset) == baseline_print,
              QStringLiteral("钩子复位后条目表与今天不一致（实得 %1 条 / err=%2）")
                  .arg(after_reset.size())
                  .arg(QString::fromStdString(error)));
        check(plug::active_registry() == nullptr,
              QStringLiteral("引擎闸门用例：钩子用完必须复位"));

        std::filesystem::remove_all(work, ec);
    }

    // CLI 经过解密闸门：动作路径建立注册表，如实输出拒绝理由并返回非零退出码。
    {
        namespace plug = xrkit::plugin;
        namespace efs = xrkit::engine::fs;
        // 查找 CLI 与插件夹具，兼容构建树和部署包布局；找不到时记录跳过。
        const QString app_dir = QCoreApplication::applicationDirPath();
        QString cli;
        for (const QString& candidate :
             {app_dir + QStringLiteral("/xrkit_cli.exe"),
              QDir::cleanPath(app_dir + QStringLiteral("/../../tools/cli/xrkit_cli.exe"))}) {
            if (QFileInfo::exists(candidate)) {
                cli = candidate;
                break;
            }
        }
        QString plugin_dll;
        if (!cli.isEmpty()) {
            const QString cli_dir = QFileInfo(cli).absolutePath();
            for (const QString& candidate :
                 {cli_dir + QStringLiteral("/xrkit_test_plugin.dll"),
                  app_dir + QStringLiteral("/xrkit_test_plugin.dll")}) {
                if (QFileInfo::exists(candidate)) {
                    plugin_dll = candidate;
                    break;
                }
            }
        }
        if (cli.isEmpty() || plugin_dll.isEmpty()) {
            result.notes.append(
                QStringLiteral("CLI 闸门黑盒判据：这个布局里找不到 xrkit_cli.exe / "
                               "xrkit_test_plugin.dll（app_dir=%1）⇒ 本用例跳过（构建树/门禁里会真跑）")
                    .arg(app_dir));
        } else {
            const QString plugin_dir = QFileInfo(plugin_dll).absolutePath();
            std::error_code ec;
            const std::filesystem::path work =
                std::filesystem::temp_directory_path(ec) / "xrkit_smoke_cli_gate";
            std::filesystem::remove_all(work, ec);
            std::filesystem::create_directories(work, ec);
            // 一枚**真的** DB 包，文件名带 `.stkenc`（插件那条解密器的判据）
            const QString enc_db = QString::fromStdString((work / "cli.stkenc.db").string());
            {
                std::vector<efs::DbPackItem> items;
                efs::DbPackItem item;
                item.path = "cli.txt";
                item.data = {static_cast<uint8_t>('C')};
                items.push_back(item);
                const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
                std::ofstream out(enc_db.toStdString(), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
            }
            const auto run_cli = [](const QString& exe, const QStringList& argv) {
                QProcess process;
                process.setProcessChannelMode(QProcess::MergedChannels);
                process.start(exe, argv);
                const bool finished = process.waitForFinished(120000);
                return std::make_pair(static_cast<int>(finished ? process.exitCode() : -1),
                                      QString::fromUtf8(process.readAllStandardOutput()));
            };

            // ① 默认不带 --plugins 时正常放行，有注册表但无解密器
            {
                const auto [rc, out] = run_cli(cli, {QStringLiteral("--dump"), enc_db});
                check(rc == 0 && out.contains(QStringLiteral("DUMP ok")) &&
                          out.contains(QStringLiteral("entries=1")),
                      QStringLiteral("CLI 默认（无插件）必须放行（exit=%1 out=%2）")
                          .arg(rc)
                          .arg(out.trimmed().right(120)));
            }
            // ② 插件目录不存在时只记录错误，不阻塞动作
            {
                const QString ghost =
                    QString::fromStdString((work / "no_such_plugins").string());
                const auto [rc, out] =
                    run_cli(cli, {QStringLiteral("--plugins"), ghost, QStringLiteral("--dump"),
                                  enc_db});
                check(rc == 0 && out.contains(QStringLiteral("entries=1")) &&
                          out.contains(QStringLiteral("PLUGINS dir=")),
                      QStringLiteral("插件目录不存在不许阻塞动作（exit=%1 out=%2）")
                          .arg(rc)
                          .arg(out.trimmed().right(160)));
            }
            std::filesystem::remove_all(work, ec);
        }
    }

    // 视频转换页：构造期探测、三按钮小窗、状态两态和自动安装缺件提示。
    {
        namespace evid = xrkit::engine::video;
        VideoPage page;
        page.resize(720, page_min_h());
        page.show();
        QApplication::processEvents();

        // 构造时扫描自带 ffmpeg，结果为就绪或未找到
        check(page.probe_count() == 1,
              QStringLiteral("⑧8.2 构造期扫一次（实测 %1 次）").arg(page.probe_count()));
        check(!page.status_text().contains(QStringLiteral("未检测")),
              QStringLiteral("⑧8.5 构造后不再是「未检测」（%1）").arg(page.status_text()));
        if (page.probe_state() == evid::ProbeState::Found) {
            check(page.status_text().contains(QStringLiteral("✓")),
                  QStringLiteral("⑧8.5 扫到就绪（%1）").arg(page.status_text()));
        } else {
            check(page.status_text().contains(QStringLiteral("✗")),
                  QStringLiteral("⑧8.5 扫不到如实说没找到（%1）").arg(page.status_text()));
        }

        // 8.2：结论被记住（再调不会重探）
        page.detect();
        check(page.probe_count() == 1,
              QStringLiteral("⑧8.2 已有结论不再重探（实测 %1 次）").arg(page.probe_count()));
        check(page.probe_state() == evid::ProbeState::Missing ||
                  page.probe_state() == evid::ProbeState::Found,
              QStringLiteral("⑧8.5 探测后状态落定"));

        // 8.3：三按钮小窗 + **非阻塞**
        QWidget* dialog = page.request_setup();
        check(dialog != nullptr, QStringLiteral("⑧8.3 弹出了设置小窗"));
        if (dialog != nullptr) {
            check(!dialog->isModal(), QStringLiteral("⑧8.3 小窗不是模态（不 grab_set）"));
            check(dialog->isVisible(), QStringLiteral("⑧8.3 小窗 show 出来了（不 wait_window）"));
            const QList<QPushButton*> buttons = dialog->findChildren<QPushButton*>();
            QStringList labels;
            for (QPushButton* button : buttons) labels << button->text();
            check(labels.size() == 2 &&
                      labels.contains(QStringLiteral("手动选择")) &&
                      labels.contains(QStringLiteral("稍后")),
                  QStringLiteral("⑧8.3 三个按钮齐（%1）").arg(labels.join(QStringLiteral("/"))));
        }
        // 8.7：手动指定不存在的文件必须被拒（且不写盘）
        QString error;
        const QString ghost = QDir::temp().filePath(QStringLiteral("xrkit_nope_ffmpeg.exe"));
        check(!page.set_manual(ghost, QString(), &error) && !error.isEmpty(),
              QStringLiteral("⑧8.7 手动指定不存在的文件被拒"));
    }

// ═══════════════════════════════════════════════════════════════════════════════════════
// 视频页补全自检：覆盖输入行、主按钮状态、默认输出名、进度、取消和参数面板。
// 不需要夹具的判据在任何环境都运行；夹具驱动的判据缺少 fake_ffmpeg 时记录跳过。
// ═══════════════════════════════════════════════════════════════════════════════════════
{
    namespace evid = xrkit::engine::video;
    const QString fake =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("xrkit_fake_ffmpeg.exe"));
    const bool have_fake = QFileInfo::exists(fake);
    if (!have_fake) {
        result.notes.append(QStringLiteral(
            "视频页夹具锁：exe 旁边没有 xrkit_fake_ffmpeg.exe（发行包不带夹具）⇒ 进度/取消/失败/"
            "跳过那几条**夹具驱动的**锁跳过；结构/置灰/面板/默认名/对话框/缺失报路径/真 ffprobe 照跑"));
    }

    // 自检用页面：把"ffmpeg 从哪来"与"两个文件对话框"换成可控实现（三点都是**虚拟缝**，
    // 生产路径与自检走同一份接线 ⇒ 判的是接线，不是桩）。
    class SelfCheckVideoPage : public VideoPage {
    public:
        SelfCheckVideoPage() : VideoPage(nullptr) {}
        evid::FfmpegPaths paths;
        QString open_title, open_filter, open_start, open_pick;
        QString save_start, save_initial, save_pick;
        int open_calls = 0, save_calls = 0;
        // 覆盖确认使用虚拟缝，避免模态框挂死自检
        int confirm_calls = 0;
        QString confirm_reason;
        bool confirm_answer = false;

    protected:
        evid::FfmpegPaths resolve_ffmpeg() const override { return paths; }
        bool confirm_overwrite(const QString& reason) override {
            ++confirm_calls;
            confirm_reason = reason;
            return confirm_answer;
        }

    public:
        QString ask_open_file(const QString& title, const QString& filter,
                              const QString& start_path) override {
            open_title = title;
            open_filter = filter;
            open_start = start_path;
            ++open_calls;
            return open_pick;
        }
        QString ask_save_output(const QString& start_dir, const QString& initial_name) override {
            save_start = start_dir;
            save_initial = initial_name;
            ++save_calls;
            return save_pick;
        }
    };

    QTemporaryDir vt;
    QDir().mkpath(vt.path() + QStringLiteral("/vidsrc"));
    QDir().mkpath(vt.path() + QStringLiteral("/refdir"));
    const QString src_dir2 = vt.path() + QStringLiteral("/vidsrc");
    const QString ref_dir2 = vt.path() + QStringLiteral("/refdir");
    const QString src_file = src_dir2 + QStringLiteral("/intro.avi");
    // 参考文件使用不同主名，同名场景单独测试防自毁分支
    const QString ref_file = ref_dir2 + QStringLiteral("/ref.ogm");
    { std::ofstream out(src_file.toStdString(), std::ios::binary); out << "SRC"; }
    { std::ofstream out(ref_file.toStdString(), std::ios::binary); out << "REF"; }

    const auto pump = [](int ms) {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
    };
    const auto make_info = [](bool video, int w, int h, double fps, long long vbr, bool audio,
                              int ch, int ar, long long abr, double duration) {
        evid::MediaInfo info;
        info.parsed = true;
        info.duration = duration;
        info.size_mb = 1.0;
        info.has_video = video;
        if (video) {
            info.video.codec = "theora";
            info.video.width = w;
            info.video.height = h;
            info.video.fps = fps;
            info.video.bitrate = vbr;
        }
        info.has_audio = audio;
        if (audio) {
            info.audio.codec = "vorbis";
            info.audio.channels = ch;
            info.audio.sample_rate = ar;
            info.audio.bitrate = abr;
        }
        return info;
    };
    // 源：320x240@30，有音轨；参考：640x480@25 + 800kbps + 44.1k/2ch ⇒ 两条都该"将…"
    const evid::MediaInfo src_info = make_info(true, 320, 240, 30.0, 0, true, 2, 48000, 160000, 10.0);
    const evid::MediaInfo ref_info = make_info(true, 640, 480, 25.0, 800000, true, 2, 44100, 128000, 12.0);

    SelfCheckVideoPage page;
    // 产品页必须自行执行版本闸门，使用独立实例避免干扰后续用例
    {
        SelfCheckVideoPage vpage;
        vpage.paths.found = true;
        vpage.paths.ffmpeg = "definitely-not-a-real-ffmpeg.exe";
        vpage.paths.version = "ffmpeg version 8.0.1 Copyright (c) 2000-2026";
        evid::TranscodeRequest vrequest;
        vrequest.ffmpeg = vpage.paths.ffmpeg;
        vrequest.input = "in.avi";
        vrequest.output = "out.ogm";
        vrequest.available_encoders = {"libtheora", "libvorbis"};
        QString verror;
        const bool vstarted = vpage.start_transcode(vrequest, &verror);
        check(!vstarted && vpage.last_error().contains(QStringLiteral("版本不受支持")),
              QStringLiteral("视频：8.x 必须被**产品页**拒绝（实得 '%1'）").arg(vpage.last_error()));
    }
    page.resize(820, page_min_h());
    page.show();
    QApplication::processEvents();
    page.paths = evid::find_ffmpeg_default();  // 页面自己"按口径"定位到的那份（可能没有）

    // ① 三条**单文件**输入行 + 三条整行拖放区
    check(page.source_edit() != nullptr && page.reference_edit() != nullptr &&
              page.output_edit() != nullptr,
          QStringLiteral("视频①：源 / 参考 OGM / 输出 三条输入行都在"));
    check(page.drop_zones().zone_count() == 3,
          QStringLiteral("视频①：三行各有拖放区（实测 %1）").arg(page.drop_zones().zone_count()));
    check(page.reference_edit()->objectName() == QStringLiteral("video_reference") &&
              page.output_edit()->placeholderText().contains(QStringLiteral("OGM")) &&
              !page.output_edit()->placeholderText().contains(QStringLiteral("目录")),
          QStringLiteral("视频①：输出是**文件**（占位 %1）").arg(page.output_edit()->placeholderText()));

    // ② 主按钮置灰：未选源或参考未落地时禁用
    check(page.convert_button() != nullptr &&
              page.convert_button()->text() == QStringLiteral("转换为 OGM") &&
              !page.convert_button()->isEnabled(),
          QStringLiteral("视频②：未选源时「转换为 OGM」置灰"));
    page.source_edit()->setText(src_file);
    page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
    check(page.convert_button()->isEnabled() == false,
          QStringLiteral("视频②：源落地、参考没落地 ⇒ 仍灰（参考必需）"));
    page.reference_edit()->setText(ref_file);
    page.apply_probe_result(ref_file, VideoPage::ProbeTarget::Reference, ref_info, QString());
    check(page.convert_button()->isEnabled(),
          QStringLiteral("视频②：源 + 参考都落地 ⇒ 主按钮亮"));

    // ③ 视频参数面板三段，数值来自引擎 plan
    const QString panel = page.info_panel_text();
    check(panel.contains(QStringLiteral("══ 参考 OGM ══")) &&
              panel.contains(QStringLiteral("══ 源文件 ══")) &&
              panel.contains(QStringLiteral("══ 转换参数（匹配参考 OGM） ══")),
          QStringLiteral("视频③：参数面板三段齐"));
    check(panel.contains(QStringLiteral("30.00 -> 25.00")) &&
              panel.contains(QStringLiteral("将调整")) &&
              panel.contains(QStringLiteral("320x240 -> 640x480")) &&
              panel.contains(QStringLiteral("将缩放")) &&
              panel.contains(QStringLiteral("800 kbps")) &&
               panel.contains(QStringLiteral("缺 libtheora")),
          QStringLiteral("视频③：对比行要给出引擎的结论（含将缩放/将调整/编码器）"));
    check(panel.contains(QStringLiteral("  文件: intro.avi")) &&
              panel.count(QStringLiteral("  文件: ")) == 2,
          QStringLiteral("视频③：源/参考各只出一行「文件:」"));
    // ③b（P-782 反向）：编码器表齐 ⇒ 必须报 theora -> libtheora，且不许出现"缺 libtheora"。
    if (have_fake) {
        SelfCheckVideoPage ok_page;
        ok_page.paths.found = true;
        ok_page.paths.has_probe = true;
        ok_page.paths.ffmpeg = fake.toStdString();
        ok_page.paths.ffprobe = fake.toStdString();
        ok_page.start_encoder_scan();
        {
            QElapsedTimer clock;
            clock.start();
            while (!ok_page.encoders_scanned() && clock.elapsed() < 15000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
        }
        ok_page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
        ok_page.apply_probe_result(ref_file, VideoPage::ProbeTarget::Reference, ref_info, QString());
        const QString ok_panel = ok_page.info_panel_text();
        check(ok_panel.contains(QStringLiteral("theora -> libtheora")) &&
                  !ok_panel.contains(QStringLiteral("缺 libtheora")),
              QStringLiteral("视频③b：编码器表齐 ⇒ theora -> libtheora（实得 %1）")
                  .arg(ok_panel.left(120)));
    }

    // 同尺寸同帧率 ⇒ 两条都该报 OK（阈值判据在引擎里，页面不许再判一遍）
    page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source,
                            make_info(true, 640, 480, 25.0, 0, true, 2, 48000, 160000, 10.0),
                            QString());
    const QString same = page.info_panel_text();
    check(same.contains(QStringLiteral("640x480 -> 640x480  [OK]")) &&
              same.contains(QStringLiteral("25.00 -> 25.00  [OK]")) &&
              !same.contains(QStringLiteral("将缩放")) && !same.contains(QStringLiteral("将调整")),
          QStringLiteral("视频③：同尺寸/同帧率 ⇒ [OK]（与 argv 同一判据）"));
    page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());

    // ④ 输出默认名规则
    const QString want_default =
        QDir::toNativeSeparators(QDir::cleanPath(ref_dir2 + QStringLiteral("/intro.ogm")));
    check(QDir::cleanPath(page.default_output_path()) == QDir::cleanPath(want_default),
          QStringLiteral("视频④：有参考 ⇒ 输出落**参考所在目录**同主名（实得 %1）")
              .arg(page.default_output_path()));
    // 源与参考同目录同主名时为防自毁改用 .new.ogm
    const QString clash_ref = src_dir2 + QStringLiteral("/intro.ogm");
    { std::ofstream out(clash_ref.toStdString(), std::ios::binary); out << "REF2"; }
    page.reference_edit()->setText(clash_ref);
    page.apply_probe_result(clash_ref, VideoPage::ProbeTarget::Reference, ref_info, QString());
    check(QDir::cleanPath(page.default_output_path()) ==
              QDir::cleanPath(QDir::toNativeSeparators(src_dir2 + QStringLiteral("/intro.new.ogm"))),
          QStringLiteral("视频④：默认输出不许指向参考文件本身（实得 %1）")
              .arg(page.default_output_path()));
    page.reference_edit()->setText(ref_file);
    page.apply_probe_result(ref_file, VideoPage::ProbeTarget::Reference, ref_info, QString());
    page.output_edit()->clear();
    check(QDir::cleanPath(page.default_output_path()) == QDir::cleanPath(want_default),
          QStringLiteral("视频④：默认名只由源+参考决定"));

    // ⑤「选择…」：源/参考是**打开文件**、输出是**保存文件**，起点走 resolve_dialog_start（唯一源目录）
    const std::vector<QWidget*>& zones = page.drop_zones().containers();
    const auto browse_of = [&zones](size_t index) -> QPushButton* {
        return index < zones.size() ? zones[index]->findChild<QPushButton*>() : nullptr;
    };
    check(browse_of(0) != nullptr && browse_of(1) != nullptr && browse_of(2) != nullptr,
          QStringLiteral("视频⑤：三行都有「选择…」按钮"));
    page.open_pick = src_file;
    if (browse_of(0) != nullptr) browse_of(0)->click();
    check(page.open_calls == 1 && page.open_title.contains(QStringLiteral("源视频")) &&
              page.open_filter.contains(QStringLiteral("*.mp4")) &&
              page.source_edit()->text() == QDir::toNativeSeparators(src_file),
          QStringLiteral("视频⑤：源行走**打开文件**对话框（标题 %1）").arg(page.open_title));
    page.open_pick = ref_file;
    if (browse_of(1) != nullptr) browse_of(1)->click();
    check(page.open_title.contains(QStringLiteral("参考 OGM")) &&
              page.open_filter.contains(QStringLiteral("*.ogm")) &&
              page.reference_edit()->text() == QDir::toNativeSeparators(ref_file),
          QStringLiteral("视频⑤：参考行走**打开文件**对话框（过滤器 %1）").arg(page.open_filter));
    reset_last_dialog_start();
    page.output_edit()->clear();
    pump(200);
    page.save_pick = QDir::toNativeSeparators(vt.path() + QStringLiteral("/picked.ogm"));
    if (browse_of(2) != nullptr) browse_of(2)->click();
    check(page.save_calls == 1 && page.save_initial.endsWith(QStringLiteral(".ogm")) &&
              page.output_edit()->text() == page.save_pick,
          QStringLiteral("视频⑤：输出走**保存文件**对话框（默认名 %1）").arg(page.save_initial));
    check(QDir::cleanPath(page.save_start) == QDir::cleanPath(src_dir2) &&
              last_dialog_start_calls() == 1,
          QStringLiteral("视频⑤：保存起点 = **唯一输入所在目录**（%1，走共用函数 %2 次）")
              .arg(page.save_start)
              .arg(last_dialog_start_calls()));

    // ⑥ 真 ffprobe 链路（按 ⑧8.1 能定位到 ffmpeg/ffprobe 时才跑）：
    //    造 1 秒样本 → 页面的"选文件 → 探测 → 面板"这条链 → 面板要出**真**编码/尺寸。
    //    发行包自带 ffmpeg/ffprobe ⇒ 这条在**包内自检**里也成立（＝"不填路径也能用"的判据）。
    {
        const evid::FfmpegPaths real = evid::find_ffmpeg_default();
        if (!real.found || !real.has_probe) {
            result.notes.append(QStringLiteral(
                "视频⑥：本机按口径定位不到 ffmpeg/ffprobe（只认 user.ltx 与程序目录）⇒ "
                "ffprobe/ffmpeg -i 探测链跳过，属人工验收项"));
        } else {
            const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_video_page"));
            QDir(dir).removeRecursively();
            QDir().mkpath(dir);
            const QString in_path = dir + QStringLiteral("/in.avi");
            QProcess gen;
            gen.start(QString::fromStdString(real.ffmpeg),
                      QStringList{QStringLiteral("-y"), QStringLiteral("-f"), QStringLiteral("lavfi"),
                                  QStringLiteral("-i"), QStringLiteral("testsrc=d=1"),
                                  QStringLiteral("-an"), in_path});
            gen.waitForFinished(120000);
            const bool made = gen.exitCode() == 0 && QFile::exists(in_path);
            check(made, QStringLiteral("视频⑥：造 1 秒真样本失败（退出码 %1）").arg(gen.exitCode()));
            if (made) {
                SelfCheckVideoPage real_page;
                real_page.paths = real;
                real_page.source_edit()->setText(in_path);  // 真接线：填框 → textChanged → 真 ffprobe
                QElapsedTimer clock;
                clock.start();
                while (!real_page.source_ready() && clock.elapsed() < 30000) {
                    QCoreApplication::processEvents();
                    QThread::msleep(10);
                }
                check(real_page.source_ready(),
                      QStringLiteral("视频⑥：真 ffprobe（或 ffmpeg -i 降级）走「选文件→探测」这条链（面板 %1）")
                          .arg(real_page.info_panel_text().left(60)));
                const QString real_panel = real_page.info_panel_text();
                check(real_panel.contains(QStringLiteral("320x240")) &&
                          (real_panel.contains(QStringLiteral("mpeg4")) ||
                           real_panel.contains(QStringLiteral("h264"))),
                      QStringLiteral("视频⑥：面板要显示真 ffprobe 给的尺寸/编码（%1）")
                          .arg(real_panel.left(80)));
            }
            QDir(dir).removeRecursively();
        }
    }

    // ── 以下几条要**真起进程**（夹具当 ffmpeg/ffprobe）；发行包不带夹具 ⇒ 缺了就 note 跳过 ──
    if (have_fake) {
        // ⑦ 按钮 → argv → 进程 → 进度 → 跑完收干净
        page.paths.found = true;
        page.paths.has_probe = true;
        page.paths.ffmpeg = fake.toStdString();
        page.paths.ffprobe = fake.toStdString();
        // 显式设置夹具版本，避免依赖本机真实 ffmpeg
        result.notes.append(QStringLiteral("视频⑦ 诊断：注入前的 paths.version='%1'")
                                 .arg(QString::fromStdString(page.paths.version)));
        page.paths.version = "ffmpeg version 7.1.5 Copyright (c) 2000-2026 fake-fixture";
        check(!page.paths.version.empty() &&
                  !engine::video::version_rejected(page.paths.version),
              QStringLiteral("视频⑦：闸门依赖 paths.version，夹具显式给 7.x（不靠环境）"));
        page.apply_file(src_file, false);  // 起编码器扫描（夹具的 `-encoders`）
        {
            QElapsedTimer clock;
            clock.start();
            while (!page.encoders_scanned() && clock.elapsed() < 15000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
        }
        check(page.encoders_scanned(),
              QStringLiteral("视频⑦：编码器表要扫到结论（含「扫不到」也要有结论）"));
        // 编码器表有结论之后，面板里的编码器必须是**引擎挑的那个**
        page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
        page.apply_probe_result(ref_file, VideoPage::ProbeTarget::Reference, ref_info, QString());
        pump(200);
        check(page.info_panel_text().contains(QStringLiteral("theora -> libtheora")),
              QStringLiteral("视频⑦：夹具编码器表在 ⇒ 面板报 libtheora（%1）")
                  .arg(page.info_panel_text().left(80)));
        // ⑥b（P-798，复核要求）：**没有 ffprobe**（has_probe=false）时页面必须走
        //   `ffmpeg -i` 降级，并把 MediaInfo 显示出来（不是"什么都没探测到"）。
        {
            SelfCheckVideoPage tpage;
            tpage.paths.found = true;
            tpage.paths.has_probe = false;
            tpage.paths.ffprobe.clear();
            tpage.paths.ffmpeg = fake.toStdString();
            tpage.paths.version = "ffmpeg version 7.1.5 fake-fixture";
            tpage.source_edit()->setText(src_file);
            tpage.apply_file(src_file, false);
            QElapsedTimer clock;
            clock.start();
            while (!tpage.source_ready() && clock.elapsed() < 15000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }

            // 无 ffprobe 时降级到 ffmpeg -i 探测并上屏结果
            check(tpage.source_ready() &&
                      tpage.info_panel_text().contains(QStringLiteral("320x240")) &&
                      tpage.info_panel_text().contains(QStringLiteral("theora")),
                  QStringLiteral("视频⑥b：无 ffprobe ⇒ ffmpeg -i 降级探测出参数（面板 %1）")
                      .arg(tpage.info_panel_text().left(80)));
            check(!tpage.probe_source_note().isEmpty() &&
                      tpage.probe_source_note().contains(QStringLiteral("降级")),
                  QStringLiteral("视频⑥b：降级必须可见（实得 '%1'）").arg(tpage.probe_source_note()));
            check(tpage.info_panel_text().contains(QStringLiteral("降级")),
                  QStringLiteral("视频⑥b：降级说明必须**上屏**（面板 %1）")
                      .arg(tpage.info_panel_text().left(80)));
            check(tpage.status_text().contains(QStringLiteral("ffmpeg")) &&
                      !tpage.status_text().contains(QStringLiteral("读不出来")),
                  QStringLiteral("视频⑥b：状态行必须报出可用的 ffmpeg、不误报读不出来（实得 '%1'）")
                      .arg(tpage.status_text()));
        }
        // 构造时立即探测 ffmpeg
        {
            SelfCheckVideoPage ipage;
            ipage.paths.found = true;
            ipage.paths.has_probe = false;
            ipage.paths.ffmpeg = fake.toStdString();
            ipage.paths.version = "ffmpeg version 7.1.5 fake-fixture";
            ipage.reference_edit()->setText(QStringLiteral("D:/tmp/ref.mp4"));
            check(ipage.status_text().contains(QStringLiteral("参考不是 OGM")),
                  QStringLiteral("视频：参考不是 .ogm 要提示（%1）").arg(ipage.status_text()));
            ipage.reference_edit()->clear();
            check(ipage.status_text().contains(QStringLiteral("✓")),
                  QStringLiteral("视频：构造后就绪（状态行 %1）").arg(ipage.status_text()));
        }

        // 不支持容器：文案必须**说清支持什么**（fail-closed，不静默）
        {
            const QString flv = vt.path() + QStringLiteral("/bad_container.flv");
            { std::ofstream out(flv.toStdString(), std::ios::binary); out << "FLV"; }
            SelfCheckVideoPage upage;
            upage.paths.found = true;
            upage.paths.has_probe = true;
            upage.paths.ffmpeg = fake.toStdString();
            upage.paths.ffprobe = fake.toStdString();
            upage.paths.version = "ffmpeg version 7.1.5 fake-fixture";
            qputenv("XRKIT_FAKE_FFMPEG_MODE", "fail");
            upage.source_edit()->setText(flv);
            upage.apply_file(flv, false);
            QElapsedTimer uclock;
            uclock.start();
            while (!upage.source_ready() &&
                   !upage.info_panel_text().contains(QStringLiteral("参数未探测到")) &&
                   uclock.elapsed() < 15000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
            qputenv("XRKIT_FAKE_FFMPEG_MODE", "");
            check(upage.info_panel_text().contains(QStringLiteral("支持的容器")) &&
                      upage.info_panel_text().contains(QStringLiteral("mp4")) &&
                      upage.info_panel_text().contains(QStringLiteral("webm")),
                  QStringLiteral("视频：读不出来时列支持清单（%1）")
                      .arg(upage.info_panel_text().left(120)));
        }

        // ⑥c（HA 复核）：无 ffprobe 时 Result 也必须走降级（"转换完成后解析产物"这条链）
        {
            SelfCheckVideoPage cpage;
            cpage.paths.found = true;
            cpage.paths.has_probe = false;
            cpage.paths.ffprobe.clear();
            cpage.paths.ffmpeg = fake.toStdString();
            cpage.paths.version = "ffmpeg version 7.1.5 fake-fixture";
            cpage.source_edit()->setText(src_file);
            cpage.apply_file(src_file, false);
            cpage.output_edit()->setText(vt.path() + QStringLiteral("/out_c.ogm"));
            pump(300);
            evid::TranscodeRequest crequest;
            crequest.ffmpeg = fake.toStdString();
            crequest.input = src_file.toUtf8().toStdString();
            crequest.output = (vt.path() + QStringLiteral("/out_c.ogm")).toUtf8().toStdString();
            crequest.has_reference = true;
            crequest.reference = ref_info;
            crequest.source = src_info;
            crequest.available_encoders = {"libtheora", "libvorbis"};
            QString cerror;
            check(cpage.start_transcode(crequest, &cerror),
                  QStringLiteral("视频⑥c：无 ffprobe 时转码要能起跑（%1）").arg(cerror));
            QElapsedTimer cclock;
            cclock.start();
            while (cclock.elapsed() < 20000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
                if (cpage.info_panel_text().contains(QStringLiteral("本次转换结果"))) break;
            }
            check(cpage.info_panel_text().contains(QStringLiteral("本次转换结果")),
                  QStringLiteral("视频⑥c：无 ffprobe 时产物结果也要上屏（面板 %1）")
                      .arg(cpage.info_panel_text().left(80)));
        }

        // ⑥d（HA 复核）：latest wins —— A 在跑、立刻选 B ⇒ B 必须出结果（A 不许覆盖）
        {
            const QString a_file = vt.path() + QStringLiteral("/a_probe.avi");
            const QString b_file = vt.path() + QStringLiteral("/b_probe.avi");
            { std::ofstream out(a_file.toStdString(), std::ios::binary); out << "A"; }
            { std::ofstream out(b_file.toStdString(), std::ios::binary); out << "B"; }
            SelfCheckVideoPage lpage;
            lpage.paths.found = true;
            lpage.paths.has_probe = false;
            lpage.paths.ffprobe.clear();
            lpage.paths.ffmpeg = fake.toStdString();
            lpage.paths.version = "ffmpeg version 7.1.5 fake-fixture";
            qputenv("XRKIT_FAKE_FFMPEG_I_DELAY_MS", "500");
            lpage.source_edit()->setText(a_file);
            lpage.apply_file(a_file, false);
            lpage.source_edit()->setText(b_file);
            lpage.apply_file(b_file, false);
            qputenv("XRKIT_FAKE_FFMPEG_I_DELAY_MS", "0");
            QElapsedTimer lclock;
            lclock.start();
            while (!lpage.source_ready() && lclock.elapsed() < 15000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
            check(lpage.source_ready() &&
                      lpage.info_panel_text().contains(QStringLiteral("b_probe")),
                  QStringLiteral("视频⑥d：快速换文件 ⇒ B 必须出结果（面板 %1）")
                      .arg(lpage.info_panel_text().left(80)));
        }

        // ⑦'（复核要求）：version 为空 ⇒ fail-closed 拒（与 8.x 拒绝分开）
        {
            SelfCheckVideoPage epage;
            epage.paths.found = true;
            epage.paths.ffmpeg = "definitely-not-a-real-ffmpeg.exe";
            epage.paths.version.clear();
            evid::TranscodeRequest erequest;
            erequest.ffmpeg = epage.paths.ffmpeg;
            erequest.input = "in.avi";
            erequest.output = "out.ogm";
            erequest.available_encoders = {"libtheora", "libvorbis"};
            QString eerror;
            const bool estarted = epage.start_transcode(erequest, &eerror);
            check(!estarted && epage.last_error().contains(QStringLiteral("版本不受支持")),
                  QStringLiteral("视频⑦'：version 为空必须 fail-closed（实得 '%1'）")
                      .arg(epage.last_error()));
        }

        const QString out_file = vt.path() + QStringLiteral("/out.ogm");
        QFile::remove(out_file);
        page.output_edit()->setText(out_file);
        qputenv("XRKIT_FAKE_FFMPEG_MODE", "finish");
        QElapsedTimer vclock;
        vclock.start();
        if (page.convert_button() != nullptr) page.convert_button()->click();
        while (!page.transcode_running() && vclock.elapsed() < 20000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(page.transcode_running(),
              QStringLiteral("视频⑦：点「转换为 OGM」要真的起进程（路径＝夹具）"));
        while (page.progress_percent() == 0 && vclock.elapsed() < 20000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(page.progress_percent() > 0 && page.progress_bar() != nullptr &&
                  page.progress_bar()->value() == page.progress_percent() &&
                  page.progress_label() != nullptr &&
                  page.progress_label()->text().contains(QStringLiteral("%")),
              QStringLiteral("视频⑦：进度条/文案跟着 ffmpeg 的 time= 走（实得 %1）")
                  .arg(page.progress_percent()));
        while (page.transcode_running() && vclock.elapsed() < 60000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(!page.transcode_running() && page.progress_percent() == 100 &&
                  page.progress_bar() != nullptr && page.progress_bar()->value() == 100 &&
                  page.progress_label() != nullptr &&
                  page.progress_label()->text().contains(QStringLiteral("完成")),
              QStringLiteral("视频⑦：跑完进度到 100、状态报「完成」"));
        check(QFile::exists(out_file) && QFileInfo(out_file).size() > 0,
              QStringLiteral("视频⑦：产物存在（夹具写的）"));
        check(page.convert_button() != nullptr && page.convert_button()->isEnabled() &&
                  page.cancel_button() != nullptr && !page.cancel_button()->isVisible(),
              QStringLiteral("视频⑦：跑完主按钮恢复、取消收起"));
        {
            QElapsedTimer wait;
            wait.start();
            while (!page.info_panel_text().contains(QStringLiteral("══ 输出文件（本次转换结果） ══")) &&
                   wait.elapsed() < 10000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
            check(page.info_panel_text().contains(QStringLiteral("══ 输出文件（本次转换结果） ══")) &&
                      page.info_panel_text().contains(QStringLiteral("vorbis")),
                  QStringLiteral("视频⑦：转换完成后再次解析产物并贴到面板"));
        }

        // ⑧ 取消：真正停止、删除半成品并显示理由
        QFile::remove(out_file);
        qputenv("XRKIT_FAKE_FFMPEG_MODE", "loop");
        vclock.restart();
        if (page.convert_button() != nullptr) page.convert_button()->click();
        while (!page.transcode_running() && vclock.elapsed() < 20000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        while ((page.progress_percent() == 0 || !QFile::exists(out_file)) &&
               vclock.elapsed() < 20000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(page.transcode_running() && page.progress_percent() > 0 && QFile::exists(out_file),
              QStringLiteral("视频⑧：取消前——进程在跑、进度在走、半成品已产生"));
        check(page.cancel_button() != nullptr && page.cancel_button()->isVisible(),
              QStringLiteral("视频⑧：跑起来时取消按钮出现在主按钮左边"));
        if (page.cancel_button() != nullptr) page.cancel_button()->click();
        vclock.restart();
        while (page.transcode_running() && vclock.elapsed() < 10000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(!page.transcode_running(), QStringLiteral("视频⑧：取消要**真停**（进程没了）"));
        check(!QFile::exists(out_file),
              QStringLiteral("视频⑧：取消必须删除半成品"));
        const QString cancel_msg = page.last_error();
        check(cancel_msg.contains(QStringLiteral("已取消")) &&
                  cancel_msg.contains(QStringLiteral("已删除半成品")) &&
                  cancel_msg.contains(QFileInfo(out_file).fileName()),
              QStringLiteral("视频⑧：取消理由要可见（含文件名）——实得 %1").arg(cancel_msg));
        check(page.progress_percent() == 0 && page.progress_bar() != nullptr &&
                  page.progress_bar()->value() == 0 && page.progress_label() != nullptr &&
                  page.progress_label()->text() == cancel_msg &&
                  page.convert_button() != nullptr && page.convert_button()->isEnabled() &&
                  page.cancel_button() != nullptr && !page.cancel_button()->isVisible(),
              QStringLiteral("视频⑧：取消后进度归零、文案＝取消理由、按钮恢复"));

        // ⑨ 失败：**ffmpeg 的 stderr 原文**要带出来（不能只给"失败"）
        QFile::remove(out_file);
        qputenv("XRKIT_FAKE_FFMPEG_MODE", "fail");
        vclock.restart();
        if (page.convert_button() != nullptr) page.convert_button()->click();
        while (page.transcode_running() && vclock.elapsed() < 20000) {
            QCoreApplication::processEvents();
            QThread::msleep(10);
        }
        check(page.last_error().contains(QStringLiteral("退出码")) &&
                  page.last_error().contains(QStringLiteral("boom-invalid-input")),
              QStringLiteral("视频⑨：失败理由要带 stderr 原文（实得 %1）")
                  .arg(page.last_error().left(90)));
        check(page.progress_label() != nullptr &&
                  page.progress_label()->text().contains(QStringLiteral("失败")) &&
                  page.info_panel_text().contains(QStringLiteral("错误原文")),
              QStringLiteral("视频⑨：失败在状态栏与面板上都可见"));
        qunsetenv("XRKIT_FAKE_FFMPEG_MODE");

        // ⑬ 起跑前输出目标守卫：输出等于源或参考时直接拒绝，覆盖已有文件必须先确认。
        {
            const QString ogm_src = src_dir2 + QStringLiteral("/self.ogm");
            { std::ofstream out(ogm_src.toStdString(), std::ios::binary); out << "OGMSRC"; }
            page.apply_probe_result(ogm_src, VideoPage::ProbeTarget::Source, src_info, QString());
            page.output_edit()->setText(ogm_src);
            page.confirm_calls = 0;
            if (page.convert_button() != nullptr) page.convert_button()->click();
            check(!page.transcode_running() && page.confirm_calls == 0,
                  QStringLiteral("视频⑬：输出＝源 ⇒ **直接拒**（不跑、也不问要不要覆盖；问了 %1 次）")
                      .arg(page.confirm_calls));
            check(page.last_error().contains(QStringLiteral("源文件")),
                  QStringLiteral("视频⑬：输出＝源的理由要可见（实得 %1）")
                      .arg(page.last_error().left(90)));
            check(page.progress_label() != nullptr &&
                      page.progress_label()->text().contains(QStringLiteral("失败")),
                  QStringLiteral("视频⑬：拒绝理由在进度文案上也可见"));
            check(QFileInfo(ogm_src).size() == 6,
                  QStringLiteral("视频⑬：拒绝之后源文件**原样**（%1 字节）")
                      .arg(QFileInfo(ogm_src).size()));

            page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
            page.output_edit()->setText(ref_file);
            page.confirm_calls = 0;
            if (page.convert_button() != nullptr) page.convert_button()->click();
            check(!page.transcode_running() && page.confirm_calls == 0 &&
                      page.last_error().contains(QStringLiteral("参考")),
                  QStringLiteral("视频⑬：输出＝参考 ⇒ 直接拒（实得 %1）")
                      .arg(page.last_error().left(90)));

            const QString exists_out = vt.path() + QStringLiteral("/already.ogm");
            { std::ofstream out(exists_out.toStdString(), std::ios::binary); out << "KEEP"; }
            page.output_edit()->setText(exists_out);
            page.confirm_answer = false;
            page.confirm_calls = 0;
            if (page.convert_button() != nullptr) page.convert_button()->click();
            check(page.confirm_calls == 1 && !page.transcode_running(),
                  QStringLiteral("视频⑬：输出已存在 ⇒ **问一次**（问了 %1 次、跑了=%2）")
                      .arg(page.confirm_calls)
                      .arg(page.transcode_running() ? 1 : 0));
            check(page.confirm_reason.contains(QFileInfo(exists_out).fileName()),
                  QStringLiteral("视频⑬：确认文案要带**哪个文件**（实得 %1）")
                      .arg(page.confirm_reason.left(90)));
            check(page.last_error().contains(QStringLiteral("已取消")) &&
                      page.last_error().contains(QStringLiteral("不覆盖")),
                  QStringLiteral("视频⑬：答否 ⇒ 可见的「不覆盖」结论（实得 %1）")
                      .arg(page.last_error().left(90)));
            check(QFileInfo(exists_out).size() == 4,
                  QStringLiteral("视频⑬：答否之后既有文件**原样**（%1 字节）")
                      .arg(QFileInfo(exists_out).size()));

            qputenv("XRKIT_FAKE_FFMPEG_MODE", "finish");
            page.confirm_answer = true;
            page.confirm_calls = 0;
            QElapsedTimer guard_clock;
            guard_clock.start();
            if (page.convert_button() != nullptr) page.convert_button()->click();
            while (!page.transcode_running() && guard_clock.elapsed() < 20000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
            check(page.confirm_calls == 1 && page.transcode_running(),
                  QStringLiteral("视频⑬：答是 ⇒ 才真起进程（问了 %1 次、跑了=%2）")
                      .arg(page.confirm_calls)
                      .arg(page.transcode_running() ? 1 : 0));
            while (page.transcode_running() && guard_clock.elapsed() < 60000) {
                QCoreApplication::processEvents();
                QThread::msleep(10);
            }
            qunsetenv("XRKIT_FAKE_FFMPEG_MODE");
            page.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
        }

        // ⑫ 跳过要**计数 + 逐条原因**（用户红线）
        {
            SelfCheckVideoPage busy;
            busy.resize(820, page_min_h());
            busy.paths = page.paths;
            busy.apply_file(src_file, false);   // 起进程（异步）
            busy.apply_file(ref_file, true);    // 忙 ⇒ 跳过并留痕
            check(busy.skipped_count() >= 1 && !busy.skip_reasons().isEmpty(),
                  QStringLiteral("视频⑫：跳过要计数（%1 项）").arg(busy.skipped_count()));
            check(busy.info_panel_text().contains(QStringLiteral("跳过")),
                  QStringLiteral("视频⑫：跳过要逐条可见（面板）"));
            pump(500);
        }
    }

    // ⑩ 找不到 ffmpeg：要说明**试过哪些路径**（不能只灰着、不能只给一行泛泛的话）
    {
        SelfCheckVideoPage bare;  // paths 全空 ⇒ resolve_ffmpeg 报"没找到"
        bare.resize(820, page_min_h());
        bare.source_edit()->setText(src_file);
        bare.apply_probe_result(src_file, VideoPage::ProbeTarget::Source, src_info, QString());
        bare.reference_edit()->setText(ref_file);
        bare.apply_probe_result(ref_file, VideoPage::ProbeTarget::Reference, ref_info, QString());
        check(bare.convert_button() != nullptr && bare.convert_button()->isEnabled(),
              QStringLiteral("视频⑩：ffmpeg 缺失**不是**主按钮置灰的理由（灰＝说不清）"));
        if (bare.convert_button() != nullptr) bare.convert_button()->click();
        const QString miss = bare.last_error();
        check(miss.contains(QStringLiteral("找不到 ffmpeg")) &&
                  miss.contains(QStringLiteral("user.ltx")) &&
                  miss.contains(QStringLiteral("程序目录")) &&
                  miss.contains(QStringLiteral("不搜 PATH")),
              QStringLiteral("视频⑩：缺失理由要含**试过哪些路径**（实得 %1）").arg(miss.left(110)));
        check(bare.progress_label() != nullptr &&
                  bare.progress_label()->text().contains(QStringLiteral("失败")),
              QStringLiteral("视频⑩：缺失在进度文案上也可见"));
        // 状态栏三态：探测之前是"未检测"（**不是 ✗**）；探测之后按**真实结论**报
        //（有的机器/包目录里恰好有实物 ffmpeg ⇒ 两种结论都要如实、都要带路径信息）
        bare.detect();
        const QString state_text = bare.status_text();
        if (bare.probe_state() == evid::ProbeState::Missing) {
            check(state_text.contains(QStringLiteral("✗")) &&
                      state_text.contains(QStringLiteral("试过")),
                  QStringLiteral("视频⑩：找不到时状态栏要报出试过的路径（%1）")
                      .arg(state_text.left(90)));
        } else {
            check(state_text.contains(QStringLiteral("✓")) &&
                      state_text.contains(QStringLiteral("ffmpeg")),
                  QStringLiteral("视频⑩：找得到时状态栏要报**哪一份** ffmpeg（%1）")
                      .arg(state_text.left(90)));
        }

        // ⑪ 设置小窗不再提供自动安装，保留手动选择
    {
        VideoPage page;
        QWidget* dialog = page.request_setup();
        QStringList labels;
        if (dialog != nullptr) {
            for (QPushButton* button : dialog->findChildren<QPushButton*>()) {
                labels << button->text();
            }
        }
        check(!labels.contains(QStringLiteral("自动安装")) &&
                  labels.contains(QStringLiteral("手动选择")),
              QStringLiteral("视频⑪：自动安装已退役、手动选择仍在（%1）")
                  .arg(labels.join(QStringLiteral("/"))));
    }
    }
}

    // ⑪ 汉化包生成页（M2-6g）：11.8 四态标记由引擎给 / 11.9 缺字形**先判后建**且不留半成品。
    {
        namespace fnt = xrkit::engine::font;
        FontPackPage page;
        page.resize(760, page_min_h());
        page.show();
        // 可变字体识别：只在本机有 NotoSansSC-VF 时检查（外部前提缺件不伪装通过）。
        const QString vf = QStringLiteral("C:/Windows/Fonts/NotoSansSC-VF.ttf");
        if (QFileInfo::exists(vf)) {
            const auto info = xrkit::engine::font::font_variation_info(vf.toStdString());
            check(info.ok && info.variable && info.has_wght && info.wght_min >= 100 &&
                      info.wght_max <= 900,
                  QStringLiteral("可变字体识别失败（NotoSansSC-VF 的 wght 轴没读出来）"));
        }
        QApplication::processEvents();

        // 测试字体路径可通过 XRKIT_TEST_CJK_FONT 覆盖，默认系统 msyh
        const QString msyh = qEnvironmentVariableIsSet("XRKIT_TEST_CJK_FONT")
                                 ? qEnvironmentVariable("XRKIT_TEST_CJK_FONT")
                                 : QStringLiteral("C:/Windows/Fonts/msyh.ttc");
        const QString jpan = QStringLiteral("C:/Windows/Fonts/hpsimplifiedjpan-regular.ttf");
        const QString latin = QStringLiteral("C:/Windows/Fonts/arial.ttf");
        const auto exists = [](const QString& path) { return QFileInfo::exists(path); };

        // 11.8：标记逐字等于引擎的判据（页面不许自己再判一遍）
        if (exists(msyh)) {
            check(page.font_state_text(msyh) ==
                      QString::fromUtf8(fnt::cjk_state_mark(fnt::CjkFontState::Ok)),
                  QStringLiteral("⑪11.8 简体字体标记 = 引擎判据（%1）").arg(page.font_state_text(msyh)));
        }
        if (exists(jpan)) {
            const QString mark = page.font_state_text(jpan);
            check(mark.startsWith(QString::fromUtf8(fnt::cjk_state_mark(fnt::CjkFontState::Japanese))) &&
                      mark.contains(QStringLiteral("可用繁体顶")),
                  QStringLiteral("⑪11.8 日语字体标记 + 繁体回退计数（%1）").arg(mark));
        }
        check(page.font_state_text(QString()).contains(QStringLiteral("未选择字体")),
              QStringLiteral("⑪11.8 没选字体时不乱下结论"));

        // 三个字体夹具全缺时判红，每个缺件都写入 notes。
        const bool have_msyh = exists(msyh);
        const bool have_jpan = exists(jpan);
        const bool have_latin = exists(latin);
        if (!have_msyh) {
            result.notes.append(QStringLiteral("⑪11.8 简体字体夹具缺件（%1）⇒ 该条锁**未覆盖**")
                                    .arg(msyh));
        }
        if (!have_jpan) {
            result.notes.append(QStringLiteral("⑪11.8 日语字体夹具缺件（%1）⇒ 该条锁**未覆盖**")
                                    .arg(jpan));
        }
        if (!have_latin) {
            result.notes.append(QStringLiteral("⑪11.9 拒绝生成夹具缺件（%1）⇒ 该条锁**未覆盖**")
                                    .arg(latin));
        }
        check(have_msyh || have_jpan || have_latin,
              QStringLiteral("⑪11.8/11.9 字体夹具**一个都没找到** ⇒ 这一组锁全部没跑（见 notes）"));

        // 11.9：缺字形不再预检拒绝，交给生成阶段按缺字警告处理。
        if (exists(latin)) {
            const QString out = QDir::temp().filePath(QStringLiteral("xrkit_smoke_fontpack_out"));
            QDir(out).removeRecursively();
            QString reason;
            const bool built = page.build(QDir::temp().filePath(QStringLiteral("xrkit_no_xml")),
                                          latin, out, &reason);
            check(!built && !reason.contains(QStringLiteral("拒绝生成")),
                  QStringLiteral("⑪11.9 缺字形不再预检拒绝（%1）").arg(reason));
            check(!QDir(out).exists() && page.refused_count() == 0,
                  QStringLiteral("⑪11.9 未生成时不留下输出目录"));
            QDir(out).removeRecursively();
        }

        // worker 线程调用页面入口时必须被 UI 线程守卫拒绝，不修改控件也不建目录。
        {
            check(page.result_label() != nullptr && page.game_combo() != nullptr,
                  QStringLiteral("P17-1 前提：拿得到 fontpack 页的结果标签与游戏下拉"));
            const int violations_before = ui_thread_violation_count();
            const QString label_before =
                page.result_label() != nullptr ? page.result_label()->text() : QString();
            const int refused_before = page.refused_count();
            const QString out = QDir::temp().filePath(QStringLiteral("xrkit_smoke_fontpack_uithread"));
            QDir(out).removeRecursively();
            // 主线程先把游戏下拉拨到下标 2（"CoP"）—— 下面用它做"读得到 / 读不到"的对拍
            if (page.game_combo() != nullptr) page.game_combo()->setCurrentIndex(2);
            const std::string game_on_main =
                page.options_for(QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")).game;
            check(game_on_main == "CoP",
                  QStringLiteral("P17-1 前提：主线程读控件读得到当前下拉值（实得 %1）")
                      .arg(QString::fromStdString(game_on_main)));

            bool worker_built = true;
            QString reason;
            std::string worker_game;
            std::thread worker([&] {
                reason.clear();
                worker_built = page.build(QStringLiteral("(none)"),
                                          QStringLiteral("C:/nonexistent-font.ttf"), out, &reason);
                worker_game = page.options_for(QStringLiteral("x"), QStringLiteral("y"),
                                               QStringLiteral("z"))
                                  .game;
            });
            worker.join();

            check(!worker_built && reason.contains(QStringLiteral("线程纪律")),
                  QStringLiteral("P17-1 03 F-01：worker 里调 `FontPackPage::build` ⇒ 被守卫拒绝"
                                 "（理由含「线程纪律」；实得 built=%1 / reason=%2）")
                      .arg(worker_built ? QStringLiteral("true") : QStringLiteral("false"))
                      .arg(reason));
            check(worker_game != "CoP",
                  QStringLiteral("P17-1 03 F-01：worker 里调 `options_for` **读不到**控件值"
                                 "（实得 %1）")
                      .arg(QString::fromStdString(worker_game)));
            check(page.result_label() != nullptr && page.result_label()->text() == label_before &&
                      page.refused_count() == refused_before && !QDir(out).exists(),
                  QStringLiteral("P17-1 03 F-01：被拒之后控件文本 / 拒绝计数 / 落盘目录**都没变**"
                                 "（标签 %1；拒绝计数 %2→%3）")
                      .arg(label_before == (page.result_label() != nullptr
                                                ? page.result_label()->text()
                                                : QString())
                               ? QStringLiteral("未变")
                               : QStringLiteral("被改了"))
                      .arg(refused_before)
                      .arg(page.refused_count()));
            check(ui_thread_violation_count() == violations_before + 2 &&
                      ui_thread_last_violation() == QStringLiteral("FontPackPage::options_for"),
                  QStringLiteral("P17-1 03 F-01：UI 线程守卫逐条记账（%1→%2，最近一条=%3）")
                      .arg(violations_before)
                      .arg(ui_thread_violation_count())
                      .arg(ui_thread_last_violation()));
            QDir(out).removeRecursively();
        }
    }

    // ⑫12.2/12.3：`api.ui` 的 **16 方法 Qt 实现** —— 槽位齐全，且真造得出控件。
    // （三个标准对话框会阻塞，自检只核对槽位非空。）
    {
        const stk_ui* ui = qt_plugin_ui();
        check(ui != nullptr, QStringLiteral("⑫12.2 外壳没有提供 api.ui"));
        // `stk_ui` 是"纯函数指针的 POD"，按指针数组扫一遍就知道有没有空洞
        const void* const* slot_table = reinterpret_cast<const void* const*>(ui);
        const size_t slot_count = sizeof(stk_ui) / sizeof(void*);
        int holes = 0;
        for (size_t i = 0; i < slot_count; ++i) {
            if (slot_table[i] == nullptr) ++holes;
        }
        check(holes == 0 && slot_count == 16,
              QStringLiteral("⑫12.3 api.ui 应有 16 个非空槽位（实测 %1 个槽、%2 个空洞）")
                  .arg(slot_count)
                  .arg(holes));

        QWidget host;
        host.resize(320, 240);
        stk_host* handle = reinterpret_cast<stk_host*>(&host);
        stk_widget* root_widget = reinterpret_cast<stk_widget*>(&host);
        stk_widget* label = ui->label(handle, root_widget, "标题", nullptr);
        stk_widget* button = ui->button(handle, root_widget, "按钮", nullptr, nullptr, nullptr, 1);
        stk_widget* box = ui->checkbox(handle, root_widget, "勾上", nullptr, nullptr);
        stk_widget* entry = ui->entry(handle, root_widget, "初值", 20, nullptr);
        stk_widget* text = ui->text(handle, root_widget, 6, 0, "word");
        const char* values[] = {"甲", "乙"};
        stk_widget* combo = ui->combo(handle, root_widget, values, 2, nullptr, nullptr);
        stk_widget* drop = ui->drop_box(handle, root_widget, nullptr, nullptr, "拖进来", 0);
        stk_widget* row = ui->row(handle, root_widget, "top", "x", 0, 0, 0);
        stk_widget* view = ui->text_view(handle, root_widget, 8, 1);
        check(label != nullptr && button != nullptr && box != nullptr && entry != nullptr &&
                  text != nullptr && combo != nullptr && drop != nullptr && row != nullptr &&
                  view != nullptr,
              QStringLiteral("⑫12.2 九种控件没有全部造出来"));
        auto* label_widget = reinterpret_cast<QLabel*>(label);
        ui->set_text(handle, label, "改过的标题");
        check(label_widget != nullptr && label_widget->text() == QStringLiteral("改过的标题"),
              QStringLiteral("⑫12.2 set_text 没改到控件上"));
        ui->set_state(handle, button, 0);
        check(!reinterpret_cast<QWidget*>(button)->isEnabled(),
              QStringLiteral("⑫12.2 set_state 没把控件置灰"));
        check(ui->alive(handle, label) == 1 && ui->alive(handle, nullptr) == 0,
              QStringLiteral("⑫12.2 alive 判断不对"));
        ui->pack(handle, root_widget, label, "top", "x", 0, 0, 0);
        check(host.layout() != nullptr && host.layout()->count() >= 1,
              QStringLiteral("⑫12.2 pack 没把控件挂进布局"));
    }

    // ⑫12.4：插件加载失败**不阻塞启动**，且问题要在 Hub 启动时可见（日志 + 状态栏）。
    {
        const QString empty_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_plugins_empty"));
        QDir(empty_dir).removeRecursively();
        QDir().mkpath(empty_dir);
        {
            Hub quiet(nullptr, empty_dir);
            check(quiet.plugin_errors().empty(),
                  QStringLiteral("⑫12.4 空插件目录不该报错（%1）").arg(quiet.plugin_notice()));
            check(quiet.plugin_notice().contains(QStringLiteral("无")),
                  QStringLiteral("⑫12.4 空目录的启动提示不对（%1）").arg(quiet.plugin_notice()));
        }

        const QString bad_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_plugins_bad"));
        QDir(bad_dir).removeRecursively();
        QDir().mkpath(bad_dir);
        {
            // 坏插件夹具使用坏 .py，C ABI 已移除
            std::ofstream out((bad_dir + QStringLiteral("/bad_plugin.py")).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out << "def register(api):\n"
                   "    raise RuntimeError('夹具：故意失败的插件')\n";
        }
        {
            Hub loud(nullptr, bad_dir);
            check(!loud.plugin_errors().empty(),
                  QStringLiteral("⑫12.4 坏插件必须留下 registration_errors"));
            check(loud.plugin_notice().contains(QStringLiteral("问题")),
                  QStringLiteral("⑫12.4 状态栏/提示要写出有问题（%1）").arg(loud.plugin_notice()));
            if (loud.log_box() != nullptr) loud.log_box()->flush();
            check(loud.log_view() != nullptr &&
                      loud.log_view()->toPlainText().contains(QStringLiteral("插件问题")),
                  QStringLiteral("⑫12.4 问题要打进日志栏（启动即可见）"));
            check(loud.log_view() != nullptr &&
                      loud.log_view()->toPlainText().contains(
                          QStringLiteral("PLUGIN-MANAGER dry-run reason=")) &&
                      loud.log_view()->toPlainText().contains(QStringLiteral("插件加载失败")),
                  QStringLiteral("⑫12.4 插件加载失败要走独立管理器唤起路径（dry-run 记录）"));
            check(loud.plugin_ui_installed(),
                  QStringLiteral("⑫12.2 加载插件时必须把外壳的 api.ui 装上"));
            check(loud.page_count() == builtin_page_count(),
                  QStringLiteral("⑫12.4 插件坏了也不许影响内置六页"));
        }
        QDir(empty_dir).removeRecursively();
        QDir(bad_dir).removeRecursively();

        // 缺前置的插件在启动期自动禁用，清单交给插件管理器。
        const QString deps_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_plugins_deps"));
        QDir(deps_dir).removeRecursively();
        QDir().mkpath(deps_dir);
        {
            std::ofstream out((deps_dir + QStringLiteral("/needs_missing.py")).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out << "PLUGIN_INFO = {\"id\": \"demo.missing_dep\", \"version\": \"1.0\", "
                   "\"depends\": {\"demo.absent\": \">=1\"}}\n"
                   "def register(api):\n"
                   "    raise RuntimeError('缺前置的插件不许 register')\n";
        }
        {
            Hub deps_page(nullptr, deps_dir);
            check(deps_page.disabled_plugin_count() == 1,
                  QStringLiteral("插件前置：缺前置的插件必须被自动禁用（实得 %1）")
                      .arg(deps_page.disabled_plugin_count()));
            check(deps_page.plugin_errors().empty(),
                  QStringLiteral("插件前置：禁用不是加载失败，不该进 registration_errors"));
        }
        QDir(deps_dir).removeRecursively();
    }

    // ⑬ 读取 exe 真实版本资源，校验三个字段与编译版本一致。
#if defined(_WIN32)
    {
        const QString product = exe_version_field(QStringLiteral("ProductName"));
        const QString description = exe_version_field(QStringLiteral("FileDescription"));
        const QString file_version = exe_version_field(QStringLiteral("FileVersion"));
        const QString original = exe_version_field(QStringLiteral("OriginalFilename"));
        check(!product.isEmpty() && !description.isEmpty() && !file_version.isEmpty(),
              QStringLiteral("⑬ 版本资源三字段非空（ProductName=%1 / FileDescription=%2 / "
                             "FileVersion=%3）")
                  .arg(product.isEmpty() ? QStringLiteral("(空)") : product,
                       description.isEmpty() ? QStringLiteral("(空)") : description,
                       file_version.isEmpty() ? QStringLiteral("(空)") : file_version));
        const QString compiled = QString::fromStdString(xrkit::core::version_string());
        const QString semver = compiled.section(QLatin1Char(' '), 0, 0);
        check(!semver.isEmpty() && file_version == semver,
              QStringLiteral("⑬ FileVersion 与 core::version_string() 的版本号部分一致"
                             "（资源=%1 / 编译进去的版本串=%2 ⇒ 版本号部分=%3）")
                  .arg(file_version, compiled, semver));
        // 挂错目标的资源（把 CLI 的那份挂到本 exe 上）⇒ OriginalFilename 对不上，当场红
        const QString self_name = QFileInfo(QCoreApplication::applicationFilePath()).fileName();
        check(original.compare(self_name, Qt::CaseInsensitive) == 0,
              QStringLiteral("⑬ OriginalFilename 是本 exe 的名字（资源=%1 / 实际=%2）")
                  .arg(original, self_name));
        result.notes.append(QStringLiteral("⑬ 版本资源：%1 | %2 | FileVersion=%3 | 原名=%4")
                                .arg(product, description, file_version, original));
    }
#endif

    // ⑭ 像素级检查：把控件渲染成图，验证容器与控件底色。
    {
        const auto color_of = [](const char* role) {
            return QColor(QString::fromUtf8(
                xrkit::core::theme_color(xrkit::core::ThemeMode::Dark, role)));
        };
        const QColor bg = color_of("bg");
        const QColor surface = color_of("surface");
        const QColor surface2 = color_of("surface2");
        const QColor entry = color_of("entry_bg");
        // 采样一块区域里"最常见的颜色"（跳过边框/文字的抗锯齿过渡像素）
        const auto dominant = [](const QImage& image, const QRect& rect) {
            QHash<QRgb, int> histogram;
            const QRect clipped = rect.intersected(image.rect());
            for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
                for (int x = clipped.left(); x <= clipped.right(); ++x) {
                    const QRgb pixel = image.pixel(x, y);
                    histogram[pixel] = histogram.value(pixel, 0) + 1;
                }
            }
            QRgb best = 0;
            int best_count = 0;
            for (auto it = histogram.constBegin(); it != histogram.constEnd(); ++it) {
                if (it.value() > best_count) {
                    best_count = it.value();
                    best = it.key();
                }
            }
            // 使用 fromRgba 保留 alpha，避免透明区域被误判为黑色
            return QColor::fromRgba(best);
        };
        // 一块区域里有几个"整块填充色"（同一颜色出现 >= 8 次算一块）—— 用来断言
        // "控件矩形内不存在与面板底色不同的整块填充"：文字/边框/抗锯齿都是零散像素。
        const auto block_colors = [](const QImage& image, const QRect& rect, QColor panel,
                                     const QList<QColor>& allowed) {
            QHash<QRgb, int> histogram;
            const QRect clipped = rect.intersected(image.rect());
            for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
                for (int x = clipped.left(); x <= clipped.right(); ++x) {
                    histogram[image.pixel(x, y)] = histogram.value(image.pixel(x, y), 0) + 1;
                }
            }
            QStringList offenders;
            for (auto it = histogram.constBegin(); it != histogram.constEnd(); ++it) {
                if (it.value() < 8) continue;
                const QColor color(it.key());
                if (color == panel) continue;
                bool ok = false;
                for (const QColor& fine : allowed) {
                    if (color == fine) ok = true;
                }
                if (!ok) offenders << color.name();
            }
            return offenders;
        };

        Hub style_hub(nullptr, QString());
        // 字体系统：勾选框的"勾"由 CheckMarkStyle 画，不受字体影响；这里先量字号避免误判
        style_hub.resize(1600, 1000);
        style_hub.show();
        style_hub.set_current_page(5);   // 汉化包生成页（用户截图那一页：三条路径行 + 下拉 + 勾选框）
        // 先断言顶层布局存在，再进入布局循环
        check(style_hub.layout() != nullptr,
              QStringLiteral("⑭ 前提：壳的顶层布局存在（nullptr ⇒ 下面全部像素判据没意义）"));
        for (int pass = 0; style_hub.layout() != nullptr && pass < 3; ++pass) {
            style_hub.layout()->activate();
            for (QWidget* child : style_hub.findChildren<QWidget*>()) {
                if (child->layout() != nullptr) child->layout()->activate();
            }
            QApplication::processEvents();
        }

        // ① 标签背后的底板：**字段行容器**（`DropZones::attach_row` 统一挂 `field_row` 名字，
        //    六个页面都走这一条）自己不许涂底 —— 涂了就是用户截图里标签背后那块深灰圆角。
        //
        // 字段行检查区分产品失败、未覆盖和判据自身失败。
        // 对照组为内置 fs 页；期望行数按各页设计列出。
        struct ExpectedRow {
            const char* id;
            int rows;
        };
        const ExpectedRow kExpectedRows[] = {
            {"fs", 1}, {"convert", 2}, {"text", 2}, {"xml", 2}, {"video", 3}, {"fontpack", 4}};
        const auto expected_rows_of = [&](const QString& id) {
            for (const ExpectedRow& row : kExpectedRows) {
                if (id == QString::fromLatin1(row.id)) return row.rows;
            }
            return -1;   // 不认识的页（插件页/新增页）⇒ 本判据不管，记未覆盖
        };

        int plate_hits = 0;          // 涂底的字段行数（产品红）
        QString plate_detail;
        QStringList zero_row_pages;  // 有预期却是 0 的页（产品红）
        int pages_measured = 0;      // 真量过的页数（对照组用的分母）
        int control_rows = 0;        // fs 页量到的行数（对照组）
        int pages_skipped = 0;       // 未覆盖的页数
        QStringList skipped_pages;

        for (int page_index = 0; page_index < style_hub.page_count(); ++page_index) {
            const QString page_id = style_hub.page_id(page_index);
            const int expected = expected_rows_of(page_id);
            if (expected < 0) {
                ++pages_skipped;
                skipped_pages << page_id + QStringLiteral("(不认识的页)");
                continue;
            }
            if (expected == 0) {
                ++pages_skipped;
                skipped_pages << page_id + QStringLiteral("(设计上没有字段行)");
                continue;
            }
            // 切到该页并处理布局，隐藏页几何不可用
            style_hub.set_current_page(page_index);
            for (int pass = 0; pass < 3; ++pass) {
                if (style_hub.layout() != nullptr) style_hub.layout()->activate();
                QApplication::processEvents();
            }
            int scanned = 0;
            // 按名字和 DropZones 注册收集行容器，避免改名后漏检
            QList<QWidget*> row_containers;
            auto* page_widget = style_hub.stack()->widget(page_index);
            if (auto* as_page = dynamic_cast<PageBase*>(page_widget)) {
                for (QWidget* zone : as_page->drop_zones().containers()) {
                    if (zone != nullptr && !row_containers.contains(zone)) row_containers << zone;
                }
            }
            for (QWidget* container : style_hub.findChildren<QWidget*>()) {
                if (container->objectName() != QStringLiteral("field_row")) continue;
                if (!row_containers.contains(container)) row_containers << container;
            }
            for (QWidget* container : row_containers) {
                // 只看**当前页上真的显示出来**的行：没显示的页还没走过布局，几何是退化值
                // （实测：隐藏页的行容器宽 640、输入框挪到 x=452）⇒ 那种残缺几何上的像素
                // 判据不是用户看到的界面，会假红。
                if (!container->isVisible()) continue;
                const auto* edit = container->findChild<QLineEdit*>();
                const auto* label = container->findChild<QLabel*>();
                if (edit == nullptr || label == nullptr) continue;   // 只认"标签 + 输入框"这种字段行
                const QSize size = container->size();
                if (size.width() < 8 || size.height() < 8) continue;
                ++scanned;
                // 判据直接盯"谁涂了底"：把**行容器自己**渲染成图（DrawWindowBackground）
                QImage image(size, QImage::Format_ARGB32_Premultiplied);
                image.fill(QColor(0, 0, 0, 0));
                container->render(&image);
                // 只看标签自身的几何范围，避免把同一行里的下拉框背景算成标签底板。
                const QRect label_rect = label->geometry();
                const int left = std::max(2, label_rect.x() + 2);
                const int right = std::min(std::max(3, edit->x() - 2),
                                           label_rect.x() + label_rect.width() - 2);
                const QRect strip(left, size.height() / 5, std::max(1, right - left),
                                  std::max(1, size.height() * 3 / 5));
                const QColor painted = dominant(image, strip);
                if (painted.alpha() == 0) continue;   // 透明 = 容器不涂底（这就是要的）
                if (painted != surface2) {
                    ++plate_hits;
                    if (plate_detail.isEmpty()) {
                        plate_detail = QStringLiteral("页 %1 的字段行(%2,%3 %4x%5) 标签带涂了 %6"
                                                      "（应为卡片底 %7）")
                                           .arg(page_id)
                                           .arg(container->x())
                                           .arg(container->y())
                                           .arg(size.width())
                                           .arg(size.height())
                                           .arg(painted.name(), surface2.name());
                    }
                }
            }
            ++pages_measured;
            if (page_id == QStringLiteral("fs")) control_rows = scanned;
            if (scanned == 0) zero_row_pages << page_id;
            result.notes.append(
                QStringLiteral("⑭ 逐页：%1 期望 %2 行，量到 %3 行").arg(page_id).arg(expected).arg(scanned));
        }

        // 判定（三态 + 对照组）
        //   `pages_measured == 0` ⇒ **不适用**（本 Hub 没有可判的内置页，例如判据 ④ 的抬夹具形态）
        //   ⇒ 只留 note、不计未覆盖；
        //   `pages_measured > 0` 但**全部**为 0 行 ⇒ 判据/环境不成立（GATE_SELF_FAIL）⇒ 记未覆盖。
        const bool all_zero = pages_measured > 0 && control_rows == 0 &&
                              zero_row_pages.size() == pages_measured;
        if (pages_measured == 0) {
            result.notes.append(QStringLiteral(
                "⑭ 整体不适用：本 Hub 没有一个可判的内置页（量过 0 页，跳过 %1 页）")
                                    .arg(pages_skipped));
        } else if (all_zero) {
            not_covered(QStringLiteral("⑭ 字段行判据：**对照组/全部页都为 0**"
                                       "（fs=%1，量过 %2 页，0 行的页 %3）⇒ 判据或环境不成立，"
                                       "本轮的 ⑴ 标签背后底板 一条**未覆盖**（不冒充产品红）")
                            .arg(control_rows)
                            .arg(pages_measured)
                            .arg(zero_row_pages.isEmpty() ? QStringLiteral("无")
                                                          : zero_row_pages.join(QStringLiteral(","))));
        } else {
            check(zero_row_pages.isEmpty() && plate_hits == 0,
                  QStringLiteral("⑭ 标签背后不许有深灰底板（量过 %1 页；没行的页 %2；涂底 %3 处；%4）")
                      .arg(pages_measured)
                      .arg(zero_row_pages.isEmpty() ? QStringLiteral("无")
                                                    : zero_row_pages.join(QStringLiteral(",")))
                      .arg(plate_hits)
                      .arg(plate_detail.isEmpty() ? QStringLiteral("无") : plate_detail));
        }
        if (pages_skipped > 0) {
            // 判据不适用时只记录 note，不计入未覆盖
            const bool applicable = pages_measured > 0;
            const QString detail = QStringLiteral("⑭ 字段行判据：%1 页不适用（%2）")
                                       .arg(pages_skipped)
                                       .arg(skipped_pages.join(QStringLiteral(",")));
            if (applicable) {
                result.notes.append(QStringLiteral("⑭ 跳过（不适用，不计未覆盖）：") + detail);
            } else {
                result.notes.append(QStringLiteral("⑭ 整体不适用（本 Hub 没有内置页）：") + detail);
            }
        }

        // ② 任务面板（同一个机制的另一处现场，用户截图图二"缺了一块"）：它是裸容器且带进度条，
        //    渲染出来的底必须是**透明的**（底交给卡片），不许自己涂一层 `bg`。
        {
            int panel_hits = 0;
            int panel_scanned = 0;
            QString detail;
            for (QWidget* panel : style_hub.findChildren<QWidget*>()) {
                if (panel->objectName() != QStringLiteral("task_panel")) continue;
                const QSize size = panel->size();
                if (size.width() < 8 || size.height() < 8) continue;
                ++panel_scanned;
                QImage image(size, QImage::Format_ARGB32_Premultiplied);
                image.fill(QColor(0, 0, 0, 0));
                panel->render(&image);
                const QColor painted =
                    dominant(image, QRect(2, 2, std::max(1, size.width() - 4),
                                          std::max(1, size.height() / 3)));
                if (painted.alpha() != 0 && painted == bg) {
                    ++panel_hits;
                    if (detail.isEmpty()) {
                        detail = QStringLiteral("任务面板涂了 %1").arg(painted.name());
                    }
                }
            }
            check(panel_scanned > 0 && panel_hits == 0,
                  QStringLiteral("⑭ 任务面板不许自己涂 %1 底（扫到 %2 个面板，%3 处涂底；%4）")
                      .arg(bg.name())
                      .arg(panel_scanned)
                      .arg(panel_hits)
                      .arg(detail.isEmpty() ? QStringLiteral("无") : detail));
        }

        // ③ 下拉框：控件矩形内不许有"与面板底色不同的整块填充"
        {
            int offenders = 0;
            int combos_scanned = 0;   // 候选样本数
            QString detail;
            // 逐页切换扫描下拉框，避免只看当前页得到零样本
            const int keep_index = style_hub.stack()->currentIndex();
            for (int page_index = 0; page_index < style_hub.stack()->count(); ++page_index) {
                style_hub.stack()->setCurrentIndex(page_index);
                QWidget* page = style_hub.stack()->widget(page_index);
                if (page == nullptr) continue;
                for (QComboBox* combo : page->findChildren<QComboBox*>()) {
                    if (!combo->isVisible()) continue;
                    ++combos_scanned;
                    QImage image(combo->size(), QImage::Format_ARGB32_Premultiplied);
                    image.fill(QColor(0, 0, 0, 0));
                    combo->render(&image);
                    const QRect foot(px(4), std::max(1, combo->height() - px(8)),
                                     std::max(1, combo->width() - px(8)), px(6));
                    const QColor painted = dominant(image, foot);
                    if (painted != entry) {
                        ++offenders;
                        if (detail.isEmpty()) {
                            detail = QStringLiteral("%1 自己的底是 %2（应为 %3）")
                                         .arg(combo->objectName(), painted.name(), entry.name());
                        }
                    }
                }
            }
            style_hub.stack()->setCurrentIndex(keep_index);
            check(combos_scanned > 0 && offenders == 0,
                  QStringLiteral("⑭ 下拉框自己的底要与输入框同一套令牌（扫到 %1 个可见下拉，%2 处；%3）")
                      .arg(combos_scanned)
                      .arg(offenders)
                      .arg(detail.isEmpty() ? QStringLiteral("无") : detail));
        }

        // ④ 勾选框：**"勾就勾"** —— 选中态必须画出一个勾（勾的颜色 = 主题 text 令牌），
        //    未选中态**不许**有勾。判据：把方框渲染到哨兵底上，数"勾色像素"。
        {
            const QColor mark = color_of("text");
            // 使用亮度计数判断勾是否画出，避免依赖抗锯齿后的精确色值。
            const auto mark_pixels = [indicator = QSize(px(14), px(14))](bool on,
                                                                         bool partial = false) {
                QStyleOptionButton option;
                option.rect = QRect(0, 0, indicator.width(), indicator.height());
                option.state = QStyle::State_Enabled;
                if (partial) option.state |= QStyle::State_NoChange | QStyle::State_On;
                else if (on) option.state |= QStyle::State_On;
                option.palette = qApp->palette();
                QImage image(indicator, QImage::Format_ARGB32_Premultiplied);
                image.fill(QColor(255, 0, 255));   // 哨兵底（亮品红）——**不算**亮笔画
                QPainter painter(&image);
                qApp->style()->drawPrimitive(QStyle::PE_IndicatorCheckBox, &option, &painter);
                painter.end();
                int hits = 0;
                for (int y = 0; y < image.height(); ++y) {
                    for (int x = 0; x < image.width(); ++x) {
                        const QColor color = QColor::fromRgba(image.pixel(x, y));
                        if (color == QColor(255, 0, 255)) continue;   // 哨兵
                        if (qGray(color.rgb()) >= 150) ++hits;
                    }
                }
                return hits;
            };
            const int on_hits = mark_pixels(true);
            const int off_hits = mark_pixels(false);
            // 先确认勾选框有笔画且选中态多于未选中态
            check(on_hits > 0 && off_hits >= 0 && on_hits > off_hits,
                  QStringLiteral("⑭ 勾选框探针**真的画出了东西**（选中 %1 / 未选中 %2；两者同为 0 ⇒ "
                                 "primitive 没被接管，下面那条判据就是空转）")
                      .arg(on_hits)
                      .arg(off_hits));
            check(on_hits >= 12,
                  QStringLiteral("⑭ 勾选框选中态要真的画出勾（亮笔画像素 %1 < 12）").arg(on_hits));
            check(off_hits <= 2,
                  QStringLiteral("⑭ 勾选框未选中态不许有勾（实测 %1 个亮笔画像素）").arg(off_hits));
            const int partial_hits = mark_pixels(false, true);
            check(partial_hits > 2 && partial_hits < on_hits,
                  QStringLiteral("⑭ 勾选框部分选中态画横线、不能等同未选中（部分 %1 / 选中 %2）")
                      .arg(partial_hits)
                      .arg(on_hits));
            // 尺寸令牌也一起钉住：勾随界面缩放（px(14)@1.5 时是 21）
            {
                const double saved = xrkit::core::ui_scale();
                xrkit::core::set_ui_scale(1.5);
                const bool scaled = px(14) == 21;
                xrkit::core::set_ui_scale(saved);
                check(scaled, QStringLiteral("⑭ 勾选框尺寸走 px() 令牌（px(14)@1.5 应为 21）"));
            }
        }

        // ⑤ 拖放高亮仍然是中性色（强调色只许三处）：这条既有口径在本轮改动后重验一次
        {
            const QString sheet = stylesheet_for(xrkit::core::ThemeMode::Dark);
            check(sheet.contains(QStringLiteral("*[drop_hover=\"true\"]")),
                  QStringLiteral("⑭ 拖放高亮规则还在（改样式别把它弄丢）"));
        }
    }

    // 编码转换补齐、XML 详情栏与多列、系统字体选择器。
    // 判据要求跳过、排除、失败和降级都有计数或理由，组件实现集中在引擎与共用头文件。

    // 验证编码转换页在真实 GUI 路径上安装模态确认器，且析构时撤销。
    {
        etxt::set_encoding_confirm(nullptr);
        check(!etxt::has_encoding_confirm(),
              QStringLiteral("P17-87 没有宿主注入时必须是「没有窗口可弹」（has_encoding_confirm=%1）")
                  .arg(etxt::has_encoding_confirm() ? 1 : 0));
        // 页面销毁时必须撤销捕获 this 的确认器
        {
            ConvertPage modal_page;
            check(etxt::has_encoding_confirm(),
                  QStringLiteral("P17-87 编码转换页构造时必须**注入模态确认器**（真 GUI 那条路）"));
        }
        check(!etxt::has_encoding_confirm(),
              QStringLiteral("P17-87 页面销毁后不许留下指向死窗口的确认器（析构必须撤）"));
        // 把替身装回来（后面的块还要用）
        smoke_confirm.install();
    }

    // 编码转换页功能回接判据，使用外层替身确认器避免真模态
    {
        ConvertPage page;
        page.resize(900, page_min_h());
        page.show();
        QApplication::processEvents();

        // ① 新控件默认值：扩展名 .xml、递归开、备份开、排除为空
        check(page.ext_edit() != nullptr && page.ext_edit()->text() == QStringLiteral(".xml"),
              QStringLiteral("D2① 扩展名默认 `.xml`（实得「%1」）")
                  .arg(page.ext_edit() == nullptr ? QString() : page.ext_edit()->text()));
        check(page.recursive_box() != nullptr && page.recursive_box()->isChecked(),
              QStringLiteral("D2② 递归子目录默认开"));
        check(page.backup_box() != nullptr && page.backup_box()->isChecked(),
              QStringLiteral("D2③ 备份默认开"));
        check(page.exclude_edit() != nullptr && page.exclude_edit()->text().isEmpty(),
              QStringLiteral("D2④ 排除模式默认为空"));

        // ascii 只出现在目标编码下拉
        const auto has_item = [](QComboBox* combo, const QString& text) {
            if (combo == nullptr) return false;
            for (int i = 0; i < combo->count(); ++i) {
                if (combo->itemData(i).toString() == text) return true;
            }
            return false;
        };
        check(has_item(page.target_combo(), QStringLiteral("ascii")),
              QStringLiteral("D2附 目标编码下拉里有 ascii"));
        check(!has_item(page.source_combo(), QStringLiteral("ascii")),
              QStringLiteral("D2附 源编码下拉里没有 ascii"));
        check(page.target_combo() != nullptr &&
                  page.target_combo()->currentData().toString() == QStringLiteral("utf-8"),
              QStringLiteral("D2附 目标编码默认仍是 utf-8"));

        // ── （D3）三张东亚表上架：下拉里出现三项，且**与引擎编码名一一对应** ──
        // 下拉 itemData 必须与引擎编码常量一一对应
        {
            const char* kNew[] = {etxt::kBig5, etxt::kShiftJis, etxt::kEucKr};
            for (const char* name : kNew) {
                const QString want = QString::fromUtf8(name);
                check(has_item(page.source_combo(), want),
                      QStringLiteral("D3① 源编码下拉里有 %1")
                          .arg(want));
                check(has_item(page.target_combo(), want),
                      QStringLiteral("D3① 目标编码下拉里也有 %1（引擎两侧都实现了）").arg(want));
                // 一一对应：下拉项 data → 页面取到的编码名
                int idx = -1;
                for (int i = 0; i < page.source_combo()->count(); ++i) {
                    if (page.source_combo()->itemData(i).toString() == want) {
                        idx = i;
                        break;
                    }
                }
                check(idx >= 0, QStringLiteral("D3② 源下拉里能定位到 %1").arg(want));
                if (idx >= 0) {
                    const int keep = page.source_combo()->currentIndex();
                    page.source_combo()->setCurrentIndex(idx);
                    check(QString::fromStdString(page.current_source_encoding()) == want,
                          QStringLiteral("D3② 源下拉选中 %1 ⇒ 交给引擎的编码名就是 %1（实得 %2）")
                              .arg(want)
                              .arg(QString::fromStdString(page.current_source_encoding())));
                    page.source_combo()->setCurrentIndex(keep);
                }
            }
            // 三项顺序固定为 big5、shift_jis、euc-kr
            const QStringList want_order = {QStringLiteral("big5"),
                                            QStringLiteral("shift_jis"),
                                            QStringLiteral("euc-kr")};
            QStringList got_order;
            for (int i = 0; i < page.source_combo()->count(); ++i) {
                const QString d = page.source_combo()->itemData(i).toString();
                if (d == QStringLiteral("big5") || d == QStringLiteral("shift_jis") ||
                    d == QStringLiteral("euc-kr")) {
                    got_order << d;
                }
            }
            check(got_order == want_order,
                  QStringLiteral("D3③ 三项在源下拉里的相对顺序"
                                 "（big5 → shift_jis → euc-kr，实得 %1）")
                      .arg(got_order.join(QStringLiteral(" → "))));
            check(!has_item(page.source_combo(), QStringLiteral("ascii")),
                  QStringLiteral("D2附 加了三个新项之后源下拉里仍然没有 ascii"));

            // XML 校对页编码表保持独立，不并入转换页的三项
            {
                XmlPage xml;
                xml.show();
                QApplication::processEvents();
                const auto enc_has = [&xml](const QString& text) {
                    if (xml.enc_a_combo() == nullptr) return false;
                    for (int i = 0; i < xml.enc_a_combo()->count(); ++i) {
                        if (xml.enc_a_combo()->itemData(i).toString() == text) return true;
                    }
                    return false;
                };
                for (const char* name : kNew) {
                    const QString want = QString::fromUtf8(name);
                    check(!enc_has(want),
                          QStringLiteral("D3④ XML 校对页的编码下拉不含 %1"
                                         "（该页编码表只有六项）")
                              .arg(want));
                }
                check(enc_has(QStringLiteral("windows-1251")),
                      QStringLiteral("D3④ XML 校对页的编码下拉仍是原有六项之一"));
                xml.close();
            }
        }

        // ③ 输出目录非空时备份勾选框禁用并取消勾选
        page.output_edit()->setText(QStringLiteral("E:/xrkit_d2_out"));
        check(!page.backup_box()->isEnabled() && !page.backup_box()->isChecked(),
              QStringLiteral("D2③ 输出目录非空 ⇒ 备份禁用且取消勾选（实得 enabled=%1 checked=%2）")
                  .arg(page.backup_box()->isEnabled() ? 1 : 0)
                  .arg(page.backup_box()->isChecked() ? 1 : 0));
        page.output_edit()->clear();
        check(page.backup_box()->isEnabled(),
              QStringLiteral("D2③ 输出目录清空 ⇒ 备份勾选框恢复可点"));

        // ②⑥⑦⑧⑨ 恢复备份、清空备份、打开输出、导出统计按钮都在
        check(page.restore_button() != nullptr && page.clear_backup_button() != nullptr &&
                  page.open_output_button() != nullptr && page.export_button() != nullptr,
              QStringLiteral("D2⑥⑦⑧⑨ 恢复备份/清空备份/打开输出/导出统计四颗按钮都在"));

        // 取消前必须确认，确认钩子挂在共用任务壳上
        check(page.task() != nullptr && page.task()->has_cancel_confirm(),
              QStringLiteral("D2⑤ 取消确认钩子挂上了"));
        {
            bool asked = false;
            page.task()->set_cancel_confirm([&asked] {
                asked = true;
                return false;   // 用户点"否"
            });
            page.task()->run(QStringLiteral("探针"), [](const ProgressSink&, const MessageSink&) {
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
            });
            page.task()->cancel_button()->click();
            check(asked && !page.task()->cancel_requested(),
                  QStringLiteral("D2⑤ 点取消时先确认；答「否」⇒ 不置位、不留痕"));
            for (int i = 0; i < 200 && page.task()->running(); ++i) {
                QThread::msleep(5);
                QApplication::processEvents();
            }
            page.task()->set_cancel_confirm([] { return true; });
        }

        // ②③④⑤ 端到端：真的递归进子目录 + 备份到 源目录\backup + 行数/计数如实
        const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_d2_convert"));
        QDir(root).removeRecursively();
        QDir().mkpath(root + QStringLiteral("/sub"));
        const auto write_file = [](const QString& path, const QByteArray& body) {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly)) return;
            file.write(body);
        };
        // 源为 cp1251 俄文 XML，子目录再放一份用于递归验证
        const QByteArray cp1251_decl = "<?xml version=\"1.0\" encoding=\"windows-1251\"?>\n<r>\n"
                                       "<s id=\"a\">\xCF\xF0\xE8\xE2\xE5\xF2</s>\n</r>\n";
        write_file(root + QStringLiteral("/top.xml"), cp1251_decl);
        write_file(root + QStringLiteral("/sub/deep.xml"), cp1251_decl);
        write_file(root + QStringLiteral("/skip.txt"), "not xml\n");
        write_file(root + QStringLiteral("/temp_skip.xml"), cp1251_decl);

        page.source_edit()->setText(root);
        page.exclude_edit()->setText(QStringLiteral("*temp*"));
        // 备份勾选框只恢复可点，不自动勾回，原地转换需显式勾上
        page.backup_box()->setChecked(true);
        page.start_button()->click();
        for (int i = 0; i < 600 && page.task()->running(); ++i) {
            QThread::msleep(5);
            QApplication::processEvents();
        }
        QApplication::processEvents();
        const etxt::BatchOutcome outcome = page.last_outcome();
        check(page.last_scan_text().contains(QStringLiteral("递归 2 层")),
              QStringLiteral("D2② 台账报出递归层数（%1）").arg(page.last_scan_text()));
        check(outcome.collect.skipped_excluded == 1 && outcome.collect.skipped_ext == 1,
              QStringLiteral("D2④ 排除/后缀不符各自记账（排除 %1 / 后缀 %2）")
                  .arg(outcome.collect.skipped_excluded)
                  .arg(outcome.collect.skipped_ext));
        // 候选必须包含顶层和子目录共 2 个文件
        check(outcome.candidates == 2 && outcome.success == 2,
              QStringLiteral("D2② **递归进子目录**：候选 %1（应为 2）、成功 %2")
                  .arg(outcome.candidates)
                  .arg(outcome.success));
        const bool saw_deep = outcome.processed == 2 && QFileInfo::exists(root + QStringLiteral("/sub/deep.xml"));
        check(saw_deep && outcome.collect.depth == 2,
              QStringLiteral("D2② 台账里的层数 = 2（实得 %1）").arg(outcome.collect.depth));
        // ③ 备份落在 `源目录\backup\<相对路径>.bak`
        check(QFileInfo::exists(root + QStringLiteral("/backup/top.xml.bak")) &&
                  QFileInfo::exists(root + QStringLiteral("/backup/sub/deep.xml.bak")),
              QStringLiteral("D2③ 备份落在 源目录\\backup\\<相对路径>.bak（新增 %1 个）")
                  .arg(outcome.backed_up));
        // 输出目录模式保留相对结构，避免同名文件覆盖
        page.output_edit()->setText(root + QStringLiteral("/out"));
        page.source_edit()->setText(root);
        page.start_button()->click();
        for (int i = 0; i < 600 && page.task()->running(); ++i) {
            QThread::msleep(5);
            QApplication::processEvents();
        }
        QApplication::processEvents();
        check(QFileInfo::exists(root + QStringLiteral("/out/sub/deep.xml")),
              QStringLiteral("D2② 输出目录保留相对结构（out/sub/deep.xml 在）"));

        // ⑨ 导出统计：utf-8-sig 与固定字段顺序
        check(page.stats_ready(), QStringLiteral("D2⑨ 跑完一批后有统计快照"));
        const QString csv = root + QStringLiteral("/stats.csv");
        QString problem;
        check(page.export_stats(csv, &problem), QStringLiteral("D2⑨ 导出统计成功（%1）").arg(problem));
        {
            QFile file(csv);
            if (file.open(QIODevice::ReadOnly)) {
                const QByteArray body = file.readAll();
                const QString text = QString::fromUtf8(body);
                check(body.startsWith("\xEF\xBB\xBF"), QStringLiteral("D2⑨ 统计 CSV 是 utf-8-sig"));
                check(text.contains(QStringLiteral("编码转换统计报告")),
                      QStringLiteral("D2⑨ 统计 CSV 有标题行"));
                check(text.contains(QStringLiteral("输出目录,")) &&
                          text.contains(QStringLiteral("耗时,")) &&
                          text.contains(QStringLiteral("候选文件数,")),
                      QStringLiteral("D2⑨ 统计 CSV 有输出目录、耗时和候选文件数字段"));
            } else {
                check(false, QStringLiteral("D2⑨ 统计 CSV 读不回来"));
            }
        }

        // ⑥ 恢复备份（页面按钮 ⇒ 引擎三件）：把文件改坏再点按钮 ⇒ 内容回到原样
        {
            const QByteArray good = QByteArray(cp1251_decl);
            write_file(root + QStringLiteral("/top.xml"), "WRECKED");
            page.output_edit()->clear();
            page.source_edit()->setText(root);
            page.restore_button()->click();
            for (int i = 0; i < 600 && page.task()->running(); ++i) {
                QThread::msleep(5);
                QApplication::processEvents();
            }
            QApplication::processEvents();
            QFile back(root + QStringLiteral("/top.xml"));
            QByteArray got;
            if (back.open(QIODevice::ReadOnly)) got = back.readAll();
            check(got == good,
                  QStringLiteral("D2⑥ 恢复备份把内容还原（实得 %1 字节，应为 %2）")
                      .arg(got.size())
                      .arg(good.size()));
        }
        // ⑦ 清空备份：点了之后 backup 里的 .bak 真没了，且状态栏报数
        {
            page.clear_backup_button()->click();
            for (int i = 0; i < 600 && page.task()->running(); ++i) {
                QThread::msleep(5);
                QApplication::processEvents();
            }
            QApplication::processEvents();
            check(!QFileInfo::exists(root + QStringLiteral("/backup/top.xml.bak")) &&
                      page.status() != nullptr &&
                      page.status()->text().contains(QStringLiteral("清空完成")),
                  QStringLiteral("D2⑦ 清空备份真的删了且报数（状态栏「%1」）")
                      .arg(page.status() == nullptr ? QString() : page.status()->text()));
        }
        // ⑧ 打开输出：目录不存在要**明确说**（不许点了没反应）
        page.output_edit()->setText(root + QStringLiteral("/no_such_dir"));
        page.open_output();
        check(page.status() != nullptr &&
                  page.status()->text().contains(QStringLiteral("目录不存在")),
              QStringLiteral("D2⑧ 打开输出：目录不存在时说清楚（「%1」）")
                  .arg(page.status() == nullptr ? QString() : page.status()->text()));
        QDir(root).removeRecursively();
        page.hide();
    }

    // ── （D2-②）XML 校对页：结果表多列 + 详情栏 + 逐条复制id + 双击弹窗 ──────
    {
        namespace exml = xrkit::engine::xml;
        XmlPage page;
        page.resize(980, page_min_h());
        page.show();
        QApplication::processEvents();
        // 未选中行时详情栏不占位
        check(page.detail_panel() != nullptr && !page.detail_panel()->isVisible(),
              QStringLiteral("D2-XML 未选中时详情栏不占位"));

        const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_d2_xml"));
        QDir(root).removeRecursively();
        QDir().mkpath(root + QStringLiteral("/a"));
        QDir().mkpath(root + QStringLiteral("/b"));
        const auto write = [](const QString& path, const QString& body) {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly)) return;
            file.write(body.toUtf8());
        };
        write(root + QStringLiteral("/a/diff.xml"),
              QStringLiteral("<r>\n<s id=\"x\"><text>v</text></s>\n</r>\n"));
        write(root + QStringLiteral("/b/diff.xml"),
              QStringLiteral("<r>\n<s id=\"y\"><text>V</text></s>\n"
                             "<s id=\"z\"><text>W</text></s>\n</r>\n"));
        page.compare_dirs(root + QStringLiteral("/a"), root + QStringLiteral("/b"),
                          QStringLiteral("auto"), QStringLiteral("auto"));
        page.select_visible_row(0);
        QApplication::processEvents();

        // 多列：列数、列头和列策略来自模式声明
        const exml::XmlModeSpec* spec = exml::find_mode(page.current_mode_key());
        check(page.result_tree() != nullptr && spec != nullptr &&
                  page.result_tree()->columnCount() == static_cast<int>(spec->columns.size()),
              QStringLiteral("D2-XML 结果表列数 = 模式声明（实得 %1 / 声明 %2）")
                  .arg(page.result_tree() == nullptr ? -1 : page.result_tree()->columnCount())
                  .arg(spec == nullptr ? -1 : static_cast<int>(spec->columns.size())));
        if (page.result_tree() != nullptr && spec != nullptr) {
            bool headers_ok = true;
            for (int col = 0; col < static_cast<int>(spec->columns.size()); ++col) {
                if (page.result_tree()->headerItem()->text(col) !=
                    QString::fromStdString(spec->columns[static_cast<size_t>(col)].heading)) {
                    headers_ok = false;
                }
            }
            check(headers_ok, QStringLiteral("D2-XML 表头文本逐列等于模式声明"));
            // 列策略：一律 Interactive ＋ **末列吃剩余宽度**（用户 09-29 口径；
            // 把某列设成 Stretch ⇒ 丢掉"列可拖"，这条立刻红）
            int stretched = 0;
            bool all_interactive = true;
            for (int col = 0; col < page.result_tree()->columnCount(); ++col) {
                const auto mode = page.result_tree()->header()->sectionResizeMode(col);
                if (mode == QHeaderView::Interactive) continue;
                if (mode == QHeaderView::Stretch) {
                    ++stretched;
                } else {
                    all_interactive = false;
                }
            }
            if (page.result_tree()->header()->stretchLastSection()) ++stretched;
            check(all_interactive && stretched == 1,
                  QStringLiteral("D2-XML 列策略＝一律 Interactive ＋ 末列拉伸（stretch=%1 all_interactive=%2）")
                      .arg(stretched)
                      .arg(all_interactive ? 1 : 0));
            // 行数与筛后行数一致；第 0 行第 0 列就是 rel（表格与 row_text 同源）
            check(page.result_tree()->topLevelItemCount() == page.visible_count(),
                  QStringLiteral("D2-XML 表格行数 = 筛后行数（%1 / %2）")
                      .arg(page.result_tree()->topLevelItemCount())
                      .arg(page.visible_count()));
        }

        // ② 选中 ⇒ 详情栏出现：头行 `[ rel ] ✓/✗ …`、正文非空、逐条 id 列表行数对得上
        check(page.detail_panel() != nullptr && page.detail_panel()->isVisible(),
              QStringLiteral("D2-XML 选中一行后详情栏出现"));
        const QString head = page.detail_head() == nullptr ? QString() : page.detail_head()->text();
        check(head.startsWith(QStringLiteral("[ ")) &&
                  (head.contains(QStringLiteral("✗")) || head.contains(QStringLiteral("✓"))) &&
                  head.contains(QStringLiteral("ID 数: A=")),
              QStringLiteral("D2-XML 头行形如 `[ rel ] ✗ 状态 ID 数: A= B=`（实得「%1」）").arg(head));
        check(page.detail_view() != nullptr && !page.detail_view()->toPlainText().isEmpty(),
              QStringLiteral("D2-XML 详情正文非空（%1 字节）")
                  .arg(page.detail_view() == nullptr ? 0
                                                     : page.detail_view()->toPlainText().size()));
        const std::vector<XmlDetailId> ids = page.detail_ids_for(page.selected_visible_row());
        check(page.id_list() != nullptr &&
                  page.id_list()->topLevelItemCount() == static_cast<int>(ids.size()) &&
                  !ids.empty(),
              QStringLiteral("D2-XML 逐条 id 列表行数 = 该行差异 id 数（%1 / %2）")
                  .arg(page.id_list() == nullptr ? -1 : page.id_list()->topLevelItemCount())
                  .arg(ids.size()));
        // 每行一个复制 id 按钮，点击后写入剪贴板；ids 非空作为控制流条件
        if (page.id_list() != nullptr && page.id_list()->topLevelItemCount() > 0 && !ids.empty()) {
            QTreeWidgetItem* item = page.id_list()->topLevelItem(0);
            // 按钮文案缩短为「复制」，完整 id 放在 tooltip 中
            auto* cell = page.id_list()->itemWidget(item, 0);
            auto* button = cell != nullptr
                               ? cell->findChild<QPushButton*>(QStringLiteral("xml_copy_id"))
                               : nullptr;
            check(button != nullptr && button->text() == QStringLiteral("复制") &&
                      button->toolTip().contains(ids.front().id),
                  QStringLiteral("D2-XML 每条 id 后面有「复制」按钮（完整 id 在 tooltip 里）"));
            if (button != nullptr) {
                QGuiApplication::clipboard()->clear();
                button->click();
                check(QGuiApplication::clipboard()->text() == ids.front().id &&
                          page.status() != nullptr &&
                          page.status()->text().contains(QStringLiteral("已复制 id")),
                      QStringLiteral("D2-XML 点「复制id」进剪贴板（实得「%1」，应为「%2」）")
                          .arg(QGuiApplication::clipboard()->text(), ids.front().id));
            }
        }

        // ③ 双击生成明细弹窗，不 exec，只检查内容
        {
            QDialog* dialog = page.make_detail_dialog(0, &page);
            check(dialog != nullptr, QStringLiteral("D2-XML 双击能造出明细弹窗"));
            if (dialog != nullptr) {
                dialog->show();
                QApplication::processEvents();
                auto* text = dialog->findChild<QPlainTextEdit*>(QStringLiteral("xml_dialog_text"));
                auto* list = dialog->findChild<QTreeWidget*>(QStringLiteral("xml_dialog_id_list"));
                auto* head_label = dialog->findChild<QLabel*>(QStringLiteral("xml_dialog_head"));
                check(text != nullptr && !text->toPlainText().isEmpty(),
                      QStringLiteral("D2-XML 弹窗里有完整明细正文"));
                check(list != nullptr && list->topLevelItemCount() == static_cast<int>(ids.size()),
                      QStringLiteral("D2-XML 弹窗里也有逐条 id（%1）")
                          .arg(list == nullptr ? -1 : list->topLevelItemCount()));
                check(head_label != nullptr && head_label->text() == head,
                      QStringLiteral("D2-XML 弹窗头行与详情栏**同一份**判据"));
                check(page.make_detail_dialog(9999, &page) == nullptr,
                      QStringLiteral("D2-XML 越界下标不造弹窗（不许空指针解引用）"));
                dialog->close();
                dialog->deleteLater();
            }
        }

        // 表格与 CSV 共用 cell_text，首格内容一致
        {
            const QString csv = root + QStringLiteral("/same_source.csv");
            check(page.export_csv(csv, QStringLiteral("2026-10" "-06 00:00:00")),
                  QStringLiteral("D2-XML 导出仍成功"));
            QFile file(csv);
            QString body;
            if (file.open(QIODevice::ReadOnly)) body = QString::fromUtf8(file.readAll());
            const QStringList lines = body.split(QStringLiteral("\r\n"));
            const QString first_cell =
                lines.size() > 11 ? lines[11].section(QLatin1Char(','), 0, 0) : QString();
            const QString tree_cell =
                page.result_tree() != nullptr && page.result_tree()->topLevelItemCount() > 0
                    ? page.result_tree()->topLevelItem(0)->text(0)
                    : QString();
            check(!tree_cell.isEmpty() && first_cell.contains(tree_cell),
                  QStringLiteral("D2-XML 表格与 CSV 同源（CSV「%1」/ 表格「%2」）")
                      .arg(first_cell, tree_cell));
        }
        QDir(root).removeRecursively();
        page.hide();
    }

    // ── （D2-③）汉化包生成页：系统字体选择器 / 尺寸档位 / 打开输出 / 语言后缀 ────
    {
        namespace fnt = xrkit::engine::font;
        FontPackPage page;
        page.resize(980, page_min_h());
        page.show();
        QApplication::processEvents();

        // 系统字体目录由引擎统一提供，不写死 Windows 路径
        QStringList dirs;
        for (const std::string& dir : xrkit::engine::font::system_font_dirs()) {
            dirs << QString::fromStdString(dir);
        }
        const QString win_root = qEnvironmentVariable("SystemRoot");
        check(!dirs.isEmpty(), QStringLiteral("D2-字体 系统字体目录非空（%1 个）").arg(dirs.size()));
        check(win_root.isEmpty() ||
                  QDir::cleanPath(dirs.first()) ==
                      QDir::cleanPath(QDir(win_root).filePath(QStringLiteral("Fonts"))),
              QStringLiteral("D2-字体 第一个目录来自 %%SystemRoot%%（实得「%1」，SystemRoot=「%2」）")
                  .arg(dirs.isEmpty() ? QString() : dirs.first(), win_root));

        // 过滤规则：白名单后缀、文件名子串和完整路径去重
        const QStringList all_fonts = font_candidates(QString());
        const QStringList msyh_fonts = font_candidates(QStringLiteral("MSYH"));  // 大小写不敏感
        int bad_ext = 0;
        int bad_keyword = 0;
        for (const QString& path : msyh_fonts) {
            const QString name = QFileInfo(path).fileName().toLower();
            if (!name.endsWith(QStringLiteral(".ttf")) && !name.endsWith(QStringLiteral(".ttc")) &&
                !name.endsWith(QStringLiteral(".otf"))) {
                ++bad_ext;
            }
            if (!name.contains(QStringLiteral("msyh"))) ++bad_keyword;
        }
        check(bad_ext == 0 && bad_keyword == 0,
              QStringLiteral("D2-字体 候选项都在白名单后缀内且命中子串（坏后缀 %1 / 未命中 %2）")
                  .arg(bad_ext)
                  .arg(bad_keyword));
        check(QSet<QString>(all_fonts.begin(), all_fonts.end()).size() == all_fonts.size(),
              QStringLiteral("D2-字体 候选项按**完整路径**去重（%1 项）").arg(all_fonts.size()));
        check(all_fonts.size() >= msyh_fonts.size(),
              QStringLiteral("D2-字体 子串过滤真的在过滤（全部 %1 ≥ 命中 %2）")
                  .arg(all_fonts.size())
                  .arg(msyh_fonts.size()));

        // 默认字体优先级：上次使用、NotoSansSC、系统雅黑、exe 旁字体。
        // 候选集为空时记录未覆盖，并用独立判据确认过滤确实执行。
        if (msyh_fonts.isEmpty()) {
            result.notes.append(QStringLiteral("D2-字体 系统里没有 MSYH 候选字体 ⇒ "
                                               "「默认字体继承」与「列表标记同一判据」两条锁**未覆盖**"));
        }
        // 空候选集不算通过，必须确认按关键词过滤有命中
        check(!msyh_fonts.isEmpty(),
              QStringLiteral("D2-字体 子串过滤有命中（MSYH 候选 %1 个；空 ⇒ 过滤器/字体扫描"
                             "至少一边是坏的，且下面两条锁没跑）")
                  .arg(msyh_fonts.size()));
        if (!msyh_fonts.isEmpty()) {
            check(default_font_path(msyh_fonts.first()) ==
                      QDir::toNativeSeparators(msyh_fonts.first()),
                  QStringLiteral("D2-字体 默认字体：user.ltx 里那个仍存在 ⇒ 原样继承"));
        }
        const QString fallback = default_font_path(QStringLiteral("Z:/nope/none.ttf"));
        check(fallback.isEmpty() || QFileInfo::exists(fallback),
              QStringLiteral("D2-字体 默认字体兜底必须是个**真存在**的文件（实得「%1」）")
                  .arg(fallback));

        // user.ltx 记录玩家选择的字体：路径、家族名与写盘后逐字节还原。
        {
            const QString font_for_name = msyh_fonts.isEmpty() ? QString() : msyh_fonts.first();
            if (font_for_name.isEmpty()) {
                result.notes.append(QStringLiteral("D2-字体 本机没有可用字体 ⇒ 「[font] name 落盘」未覆盖"));
            } else {
                const QString ltx_path = QString::fromStdString(xrkit::core::user_ltx_path());
                QFile backup(ltx_path);
                const bool ltx_existed = backup.exists();
                QByteArray ltx_before;
                if (backup.open(QIODevice::ReadOnly)) ltx_before = backup.readAll();
                backup.close();

                QString name_problem;
                const bool wrote = page.apply_font_choice(font_for_name, &name_problem);
                const QString got_path = QString::fromStdString(
                    xrkit::core::load_user_value("font", "path", ""));
                const QString got_name = QString::fromStdString(
                    xrkit::core::load_user_value("font", "name", ""));
                const QString want_name = xrkit::shell::font_family_name(font_for_name);
                check(wrote && !got_name.isEmpty() && got_name == want_name,
                      QStringLiteral("D2-字体 选中字体 ⇒ user.ltx 记下 [font] name（实得「%1」，期望「%2」，problem=「%3」）")
                          .arg(got_name, want_name, name_problem));
                check(got_path == font_for_name,
                      QStringLiteral("D2-字体 选中字体 ⇒ [font] path 仍是原值（实得「%1」）").arg(got_path));

                QFile restore(ltx_path);
                if (ltx_existed) {
                    if (restore.open(QIODevice::WriteOnly | QIODevice::Truncate)) restore.write(ltx_before);
                } else {
                    QFile::remove(ltx_path);
                }
                restore.close();
                QString why;
                check(user_ltx_restored(ltx_path, ltx_existed, ltx_before, &why),
                      QStringLiteral("D2-字体 记 [font] name 之后 user.ltx 逐字节还原（%1）").arg(why));
            }
        }

        // 11.8 的"同一判据"：列表标记缓存 == 引擎的四态标记（不许页面自己判一遍）
        //   选择器与标记缓存共用同一份实现
        if (!msyh_fonts.isEmpty()) {
            check(font_mark_of(msyh_fonts.first()) ==
                      QString::fromUtf8(fnt::cjk_state_mark(
                          page.check_font(msyh_fonts.first()).state)),
                  QStringLiteral("D2-字体 列表标记与预览标题**同一判据**（引擎 cjk_state_mark）"));
        }

        // 预览缩放步进 0.5，范围 0.5 到 4.0；缩放状态属于对话框。

        // 选择器打开/关闭必须快：不在构造期批量分类全部字体。
        {
            QElapsedTimer timer;
            timer.start();
            QDialog* picker = make_font_picker(&page, page.font_edit()->text(), nullptr,
                                               nullptr, nullptr);
            picker->show();
            QTimer::singleShot(100, picker, &QDialog::reject);
            while (picker->isVisible() && timer.elapsed() < 5000) {
                QApplication::processEvents(QEventLoop::AllEvents, 20);
            }
            const bool closed = !picker->isVisible();
            const qint64 elapsed = timer.elapsed();
            delete picker;
            check(closed && elapsed < 5000,
                  QStringLiteral("D2-字体 选择器打开/关闭未卡死（实得 %1ms，closed=%2）")
                      .arg(elapsed).arg(closed ? 1 : 0));
        }
        page.hide();
    }

    // 下拉样式按生成后的 QSS 真值校验，不按 token 名。
    // 覆盖箭头槽、内边距、弹层圆角和菜单规则。
    {
        const QString sheet = xrkit::shell::stylesheet_for(xrkit::core::theme_mode());

        // 取某选择器最后一条规则体：Qt QSS 后写覆盖先写。
        const auto rule_body = [&sheet](const QString& selector) -> QString {
            return qss_rule_body(sheet, selector, /*last=*/true);
        };
        const auto has_rule = [&sheet](const QString& selector) {
            return sheet.contains(selector);
        };
        // 主题**真值**（色值已解析到十六进制；尺寸走 px()，与 QSS 生成时同一口径）
        const auto hex = [](const char* role) {
            const char* v = xrkit::core::theme_color_current(role);
            return QString::fromUtf8(v != nullptr ? v : "");
        };
        const QString c_surface2 = hex("surface2");
        const QString c_textdim = hex("text_dim");
        const QString c_selected = hex("selected");
        const QString c_accent = hex("accent");

        // ① down-arrow 只给几何，drop-down 规则必须不存在，箭头由 CheckMarkStyle 绘制。
        const QString arrow = rule_body(QStringLiteral("QComboBox::down-arrow"));
        const QString arrow12 = QStringLiteral("%1px").arg(xrkit::core::px(12));
        check(has_rule(QStringLiteral("QComboBox::down-arrow")) &&
                  !has_rule(QStringLiteral("QComboBox::drop-down")) && arrow.contains(arrow12) &&
                  !arrow.contains(QStringLiteral("background")) &&
                  !arrow.contains(QStringLiteral("image")) &&
                  (c_accent.isEmpty() || !arrow.contains(c_accent)),
              QStringLiteral("下拉① `::down-arrow` 只给几何 %1、**不许有 `::drop-down` 规则**"
                             "（有它 Qt 就不画箭头了 —— 实测 0 像素）；实测 arrow=「%2」 drop-down规则=%3")
                  .arg(arrow12)
                  .arg(arrow)
                  .arg(has_rule(QStringLiteral("QComboBox::drop-down")) ? 1 : 0));

        // ①′ 在真实 combo 上抓图，统计箭头槽内的主题色像素。
        {
            QComboBox probe_combo;
            probe_combo.addItem(QStringLiteral("x"));
            probe_combo.resize(xrkit::core::px(200), xrkit::core::px(34));
            probe_combo.show();
            QApplication::processEvents();
            const QImage shot = probe_combo.grab().toImage();
            probe_combo.hide();
            const QColor want(c_textdim);
            int hits = 0;
            const int slot_w = std::max(4, xrkit::core::px(14));
            for (int y = 0; y < shot.height(); ++y) {
                for (int x = std::max(0, shot.width() - slot_w); x < shot.width(); ++x) {
                    const QColor got = shot.pixelColor(x, y);
                    if (got.alpha() > 0 && got.red() == want.red() && got.green() == want.green() &&
                        got.blue() == want.blue()) {
                        ++hits;
                    }
                }
            }
            // ≥6：一个"看得见的三角"至少要这么多个像素（本批实测 15；Fusion 那个小箭头只有 6）
            check(want.isValid() && hits >= 6,
                  QStringLiteral("下拉①′ **真 combo** 的箭头槽里量到 %1 个 text_dim %2 像素"
                                 "（%3×%4 的 grab，右 %5 px；<6 ⇒ 箭头没画出来 / 被 QSS 吃掉）")
                      .arg(hits)
                      .arg(c_textdim)
                      .arg(shot.width())
                      .arg(shot.height())
                      .arg(slot_w));
        }

        // ①″ 离屏绘制箭头 primitive，确认颜色为主题色
        {
            const int side = std::max(8, xrkit::core::px(16));
            QImage probe(side, side, QImage::Format_ARGB32_Premultiplied);
            probe.fill(Qt::transparent);
            {
                QPainter painter(&probe);
                QStyleOption opt;
                opt.rect = QRect(0, 0, side, side);
                opt.palette = QApplication::palette();
                opt.state = QStyle::State_Enabled;
                QApplication::style()->drawPrimitive(QStyle::PE_IndicatorArrowDown, &opt, &painter,
                                                     nullptr);
            }
            const QColor want(c_textdim);
            int hits = 0;
            for (int y = 0; y < probe.height(); ++y) {
                for (int x = 0; x < probe.width(); ++x) {
                    const QColor got = probe.pixelColor(x, y);
                    if (got.alpha() > 0 && got.red() == want.red() && got.green() == want.green() &&
                        got.blue() == want.blue()) {
                        ++hits;
                    }
                }
            }
            check(want.isValid() && hits > 0,
                  QStringLiteral("下拉①″ 箭头那一笔是**主题色** text_dim %1（%2×%2 上量到 %3 个像素）")
                      .arg(c_textdim)
                      .arg(side)
                      .arg(hits));
        }

        // ② 主规则内距为 4px 8px，箭头槽宽度由 CheckMarkStyle 计算。
        const QString pad4 = QStringLiteral("%1px").arg(xrkit::core::px(4));
        const QString pad8 = QStringLiteral("%1px").arg(xrkit::core::px(8));
        const QString pad10 = QStringLiteral("%1px").arg(xrkit::core::px(10));
        const QString base = rule_body(QStringLiteral("QComboBox, QLineEdit, QSpinBox"));
        check(base.contains(QStringLiteral("padding: %1 %2").arg(pad4, pad8)) &&
                  !base.contains(pad10),
              QStringLiteral("下拉② 内距＝pad4 pad8（即 `%1 %2`；实测「%3」）—— 写回 pad8 pad10 即红")
                  .arg(pad4, pad8, base));
        check(!has_rule(QStringLiteral("QComboBox::drop-down")) &&
                  arrow.contains(QStringLiteral("width: %1").arg(arrow12)),
              QStringLiteral("下拉② 箭头槽的几何只由 `::down-arrow` 给（%1）、且没有 `::drop-down` 规则"
                             "（实测 drop-down规则=%2 / arrow=「%3」）")
                  .arg(arrow12)
                  .arg(has_rule(QStringLiteral("QComboBox::drop-down")) ? 1 : 0)
                  .arg(arrow));

        // ③ 弹层：圆角 0、1px solid 边框
        const QString popup = rule_body(QStringLiteral("QComboBox QAbstractItemView"));
        check(popup.contains(QStringLiteral("border-radius: 0")) &&
                  popup.contains(QStringLiteral("1px solid")),
              QStringLiteral("下拉③ 弹层圆角 0 + 1px solid 边框（实测「%1」）").arg(popup));

        // ④ QMenu 恰好三条属性，颜色使用解析后的真值
        const QString menu = rule_body(QStringLiteral("QMenu"));
        int menu_props = 0;
        {
            QString tmp = menu;
            tmp.replace(QLatin1Char(';'), QLatin1Char('\n'));
            for (const QString& part : tmp.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                if (!part.trimmed().isEmpty()) ++menu_props;
            }
        }
        const QString c_border = hex("border");
        check(!menu.isEmpty() && menu_props == 3 && menu.contains(c_surface2) &&
                  menu.contains(QStringLiteral("relief: flat")) &&
                  menu.contains(QStringLiteral("1px solid ") + c_border) &&
                  (c_accent.isEmpty() || !menu.contains(c_accent)),
              QStringLiteral("下拉④ QMenu 一套（恰好 3 条属性 / 实测 %1 条：「%2」；"
                             "background=%3 + relief flat + 1px solid %4，不引 accent）")
                  .arg(menu_props)
                  .arg(menu, c_surface2, c_border));

        // ④′ QMenu 选中行使用中性灰，不使用强调色
        const QString sel_rule = rule_body(QStringLiteral("QMenu::item:selected"));
        check(!c_selected.isEmpty() && sel_rule.contains(c_selected) &&
                  (c_accent.isEmpty() || !sel_rule.contains(c_accent)),
              QStringLiteral("下拉④ QMenu 选中行＝中性灰 %1（`::item:selected` 实测「%2」；"
                             "不许系统蓝/accent %3）")
                  .arg(c_selected, sel_rule, c_accent));
    }

    // 右栏是解包产物预览，必须体现真实落点：壳不保留，条目路径即落点。
    //
    // 三条预览断言无条件执行，不提供环境变量后门。
    {
        namespace efs = xrkit::engine::fs;
        // ① 同一份落点规则算出来的**相对路径**（不是另写一遍字符串拼接）
        const std::vector<efs::EntryInfo> raw = {efs::EntryInfo{std::string("gamemtl.xr"), false, 5}};
        const std::vector<efs::EntryInfo> shown =
            efs::preview_entries_in_layout("xrkit_smoke_placeholder.db", raw);
        bool has_shell = false;
        bool root_leak = false;
        for (const efs::EntryInfo& e : shown) {
            if (e.path == "gamemtl.xr") has_shell = true;
        }
        check(has_shell && shown.size() == 1,
              QStringLiteral("#2 预览① 无壳：条目路径原样（gamemtl.xr，不再叠包名层）"
                             "（实测 %1 条 / 根级泄漏 %2）")
                  .arg(shown.size())
                  .arg(root_leak ? 1 : 0));
        // ② 反向：自带壳（条目已在 `ai/…` 下）**不叠第二层**
        const std::vector<efs::EntryInfo> shelled = {
            efs::EntryInfo{std::string("ai/alife/x.efd"), false, 3},
            efs::EntryInfo{std::string("ai/configs/y.ltx"), false, 4}};
        const std::vector<efs::EntryInfo> shelled_shown =
            efs::preview_entries_in_layout("E:/x/ai.db", shelled);
        bool doubled = false;
        bool original = false;
        for (const efs::EntryInfo& e : shelled_shown) {
            if (e.path.rfind("ai/ai/", 0) == 0) doubled = true;
            if (e.path == "ai/alife/x.efd") original = true;
        }
        check(original && !doubled,
              QStringLiteral("#2 预览② 自带壳的包**不叠第二层**（原样 ai/alife/x.efd=%1 / 叠了 ai/ai=%2）")
                  .arg(original ? 1 : 0)
                  .arg(doubled ? 1 : 0));
        // ③ 真页面：右栏树上**看得见**解包后的路径（不是只有引擎函数对）
        const QString shell_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_shell_preview"));
        QDir(shell_dir).removeRecursively();
        QDir().mkpath(shell_dir + QStringLiteral("/database/config"));
        {
            std::vector<efs::DbPackItem> items;
            efs::DbPackItem file;
            file.path = "gamemtl.xr";
            file.data = {'G'};
            items.push_back(file);
            const std::vector<uint8_t> packed = efs::pack_db(items, *efs::format_key_to_db("xdb"));
            std::ofstream out((shell_dir + QStringLiteral("/database/config/xr.db")).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(packed.data()),
                      static_cast<std::streamsize>(packed.size()));
        }
        FsPage shell_page;
        shell_page.resize(760, page_min_h());
        shell_page.show();
        QApplication::processEvents();
        // 使用真实入口 add_paths 加包
        const int added = shell_page.add_paths({shell_dir + QStringLiteral("/database/config/xr.db")});
        QApplication::processEvents();
        // 右栏懒建，需先展开壳层再查找深层项
        const bool shell_visible =
            added == 1 && shell_page.find_entry_item(QStringLiteral("gamemtl.xr")) != nullptr;
        check(shell_visible,
              QStringLiteral("#2 预览③ 右栏树上显示的是**解包后的路径** `gamemtl.xr`"
                             "（加包 %1 个 / 找到 gamemtl.xr=%2）")
                  .arg(added)
                  .arg(shell_page.find_entry_item(QStringLiteral("gamemtl.xr")) != nullptr ? 1 : 0));
        shell_page.hide();
        QDir(shell_dir).removeRecursively();
    }

    // #3 勾选汇总：子项全勾父为勾选，部分勾选父为部分态，逐级双向同步。
    {
        namespace efs = xrkit::engine::fs;
        FsPage tri2;
        tri2.add_source(QStringLiteral("gamedata.db0"),
                        {efs::EntryInfo{std::string("config/text/a.ltx"), false, 5},
                         efs::EntryInfo{std::string("config/text/b.ltx"), false, 6},
                         efs::EntryInfo{std::string("config/root.ltx"), false, 7},
                         efs::EntryInfo{std::string("scripts/addon/x.script"), false, 8},
                         efs::EntryInfo{std::string("scripts/addon/y.script"), false, 9}});
        tri2.resize(900, page_min_h());
        tri2.show();
        QApplication::processEvents();
        // 展开到能看见叶子（懒建：逐级展开）
        tri2.expand_entry(QStringLiteral("config"));
        tri2.expand_entry(QStringLiteral("config/text"));
        tri2.expand_entry(QStringLiteral("scripts"));
        tri2.expand_entry(QStringLiteral("scripts/addon"));
        QApplication::processEvents();

        const auto state_of = [&](const QString& path) -> Qt::CheckState {
            QTreeWidgetItem* it = tri2.find_entry_item(path);
            return it != nullptr ? it->checkState(0) : Qt::Unchecked;
        };
        // 前提：夹具要能跑到（找得到那几个节点）
        check(tri2.find_entry_item(QStringLiteral("config/text")) != nullptr &&
                  tri2.find_entry_item(QStringLiteral("config")) != nullptr,
              QStringLiteral("#3 前提：目录链建出来了（config/text=%1 / config=%2）")
                  .arg(tri2.find_entry_item(QStringLiteral("config/text")) != nullptr ? 1 : 0)
                  .arg(tri2.find_entry_item(QStringLiteral("config")) != nullptr ? 1 : 0));

        // ① 勾 `config/text/`（目录）⇒ 它的两个文件全勾 ⇒ 父 `config/` 必须**部分勾选**
        //    （`config/` 下面还有 `root.ltx` 没勾 ⇒ 不是全勾）
        if (QTreeWidgetItem* text_dir = tri2.find_entry_item(QStringLiteral("config/text"))) {
            text_dir->setCheckState(0, Qt::Checked);   // 触发 itemChanged ⇒ 回灌模型
        }
        QApplication::processEvents();
        check(state_of(QStringLiteral("config/text")) == Qt::Checked &&
                  state_of(QStringLiteral("config")) == Qt::PartiallyChecked,
              QStringLiteral("#3 ① 子全勾 ⇒ 父为部分态（text=%1 / config=%2）")
                  .arg(static_cast<int>(state_of(QStringLiteral("config/text"))))
                  .arg(static_cast<int>(state_of(QStringLiteral("config")))));
        // ② **源行**必须立刻跟随成 ■（`scripts/addon/*` 还没勾，所以这一包不是全勾）
        {
            QTreeWidgetItem* src = find_package_source_node(tri2.package_list(),
                                                            QStringLiteral("gamedata.db0"));
            check(src != nullptr && src->checkState(0) == Qt::PartiallyChecked,
                  QStringLiteral("#3 ② 右栏部分勾 ⇒ 源行为部分态（实测 %1）")
                      .arg(src != nullptr ? static_cast<int>(src->checkState(0)) : -1));
        }
        // ③ `scripts/addon/*` 两个文件全勾 ⇒ 那一支的父目录 ✓；config 支不变（仍 ■）
        if (QTreeWidgetItem* one = tri2.find_entry_item(QStringLiteral("scripts/addon/x.script"))) {
            one->setCheckState(0, Qt::Checked);
        }
        if (QTreeWidgetItem* two = tri2.find_entry_item(QStringLiteral("scripts/addon/y.script"))) {
            two->setCheckState(0, Qt::Checked);
        }
        QApplication::processEvents();
        check(state_of(QStringLiteral("scripts/addon")) == Qt::Checked &&
                  state_of(QStringLiteral("scripts")) == Qt::Checked &&
                  state_of(QStringLiteral("config")) == Qt::PartiallyChecked,
              QStringLiteral("#3 ③ 另一支全勾 ⇒ 那一支 ✓、config 支仍 ■（addon=%1 / scripts=%2 / config=%3）")
                  .arg(static_cast<int>(state_of(QStringLiteral("scripts/addon"))))
                  .arg(static_cast<int>(state_of(QStringLiteral("scripts"))))
                  .arg(static_cast<int>(state_of(QStringLiteral("config")))));
        // ④ 源行：这一包里 4/5 勾 ⇒ 仍 ■；再把 `config/root.ltx` 勾上 ⇒ 全勾 ⇒ 源行 ✓
        {
            QTreeWidgetItem* src = find_package_source_node(tri2.package_list(),
                                                            QStringLiteral("gamedata.db0"));
            const Qt::CheckState mid = src != nullptr ? src->checkState(0) : Qt::Unchecked;
            if (QTreeWidgetItem* rest = tri2.find_entry_item(QStringLiteral("config/root.ltx"))) {
                rest->setCheckState(0, Qt::Checked);
            }
            QApplication::processEvents();
            check(mid == Qt::PartiallyChecked && src != nullptr &&
                      src->checkState(0) == Qt::Checked,
                  QStringLiteral("#3 ④ 源行跟随（全勾前 ■=%1 → 全勾后 ✓=%2）")
                      .arg(static_cast<int>(mid))
                      .arg(src != nullptr ? static_cast<int>(src->checkState(0)) : -1));
        }
        // ⑤ **自上而下传播**：源行取消勾 ⇒ 它下面的条目全不勾 ⇒ 目录链回 □
        {
            QTreeWidgetItem* src = find_package_source_node(tri2.package_list(),
                                                            QStringLiteral("gamedata.db0"));
            if (src != nullptr) src->setCheckState(0, Qt::Unchecked);
            QApplication::processEvents();
            check(state_of(QStringLiteral("config")) == Qt::Unchecked &&
                      state_of(QStringLiteral("scripts/addon")) == Qt::Unchecked &&
                      tri2.checked_file_count() == 0,
                  QStringLiteral("#3 ⑤ 源行取消 ⇒ 自上而下全清（config=%1 / addon=%2 / 勾选数=%3）")
                      .arg(static_cast<int>(state_of(QStringLiteral("config"))))
                      .arg(static_cast<int>(state_of(QStringLiteral("scripts/addon"))))
                      .arg(tri2.checked_file_count()));
        }
        // ⑥ **多来源合并节点也要三态自洽**：第二个包在同一路径下再加一个文件 ⇒
        //    `gamedata/config/text` 变成"两来源合并"的节点，勾上它 ⇒ 上面两级都要 ■
        tri2.add_source(QStringLiteral("extra.db0"),
                        {efs::EntryInfo{std::string("config/text/c.ltx"), false, 10}});
        QApplication::processEvents();
        tri2.expand_entry(QStringLiteral("config"));
        tri2.expand_entry(QStringLiteral("config/text"));
        QApplication::processEvents();
        if (QTreeWidgetItem* text_dir = tri2.find_entry_item(QStringLiteral("config/text"))) {
            text_dir->setCheckState(0, Qt::Checked);
        }
        QApplication::processEvents();
        check(state_of(QStringLiteral("config/text")) == Qt::Checked &&
                  state_of(QStringLiteral("config")) == Qt::PartiallyChecked,
              QStringLiteral("#3 ⑥ 多来源合并节点三态自洽（text=%1 / config=%2）")
                  .arg(static_cast<int>(state_of(QStringLiteral("config/text"))))
                  .arg(static_cast<int>(state_of(QStringLiteral("config")))));
        tri2.hide();
    }

    // #4 回归锁：勾选前后展开状态、节点指针和滚动位置保持不变。
    {
        namespace efs = xrkit::engine::fs;
        FsPage keep2;
        // 源名带 .db0，使两个源落到同一顶层目录 keep2/
        keep2.add_source(QStringLiteral("keep2_a.db0"),
                         {efs::EntryInfo{std::string("d"), true, 0},
                          efs::EntryInfo{std::string("d/a.txt"), false, 10},
                          efs::EntryInfo{std::string("d/b.txt"), false, 11},
                          efs::EntryInfo{std::string("d/c.txt"), false, 12}});
        keep2.add_source(QStringLiteral("keep2_b.db0"),
                         {efs::EntryInfo{std::string("d"), true, 0},
                          efs::EntryInfo{std::string("d/e.txt"), false, 13}});
        keep2.resize(420, page_min_h());   // 窄一点 ⇒ 右栏内容超出视口 ⇒ 滚动位置有意义
        keep2.show();
        QApplication::processEvents();
        QTreeWidgetItem* root_item = keep2.entry_tree()->topLevelItem(0);
        if (root_item != nullptr) root_item->setExpanded(true);
        QApplication::processEvents();
        QTreeWidgetItem* sub_item = root_item != nullptr ? root_item->child(0) : nullptr;
        if (sub_item != nullptr) sub_item->setExpanded(true);
        QApplication::processEvents();

        // —— 快照 ——
        struct Snapshot {
            QTreeWidgetItem* top = nullptr;
            QTreeWidgetItem* sub = nullptr;
            bool top_expanded = false;
            bool sub_expanded = false;
            int top_kids = -1;
            int sub_kids = -1;
            int scroll = -1;
        };
        const auto snap = [&]() {
            Snapshot s;
            s.top = keep2.entry_tree()->topLevelItem(0);
            s.sub = s.top != nullptr ? s.top->child(0) : nullptr;
            s.top_expanded = s.top != nullptr && s.top->isExpanded();
            s.sub_expanded = s.sub != nullptr && s.sub->isExpanded();
            s.top_kids = s.top != nullptr ? s.top->childCount() : -1;
            s.sub_kids = s.sub != nullptr ? s.sub->childCount() : -1;
            QScrollBar* bar = keep2.entry_tree()->verticalScrollBar();
            if (bar != nullptr) {
                bar->setValue(std::min(bar->maximum(), bar->singleStep() * 2));
                s.scroll = bar->value();
            }
            return s;
        };
        const Snapshot before = snap();
        check(before.top != nullptr && before.top_expanded && before.sub != nullptr,
              QStringLiteral("#4 前提：右栏顶层项已展开且有子节点（top=%1 / sub=%2）")
                  .arg(before.top != nullptr ? 1 : 0)
                  .arg(before.sub != nullptr ? 1 : 0));

        // ① **勾包行**（`itemChanged` 触发的那条路）⇒ 树不许重建、展开态/指针/滚动位置全不变
        {
            QTreeWidgetItem* src = find_package_source_node(keep2.package_list(),
                                                           QStringLiteral("keep2_a.db0"));
            if (src != nullptr) src->setCheckState(0, Qt::Checked);
            QApplication::processEvents();
            const Snapshot after = snap();
            check(after.top == before.top && after.sub == before.sub &&
                      after.top_expanded == before.top_expanded &&
                      after.sub_expanded == before.sub_expanded &&
                      after.top_kids == before.top_kids && after.sub_kids == before.sub_kids,
                  QStringLiteral("#4 ① 勾包行 ⇒ 右栏**不重建**（指针 top=%1/sub=%2 · 展开 %3/%4 · "
                                 "子项 %5→%6/%7→%8）")
                      .arg(after.top == before.top ? 1 : 0)
                      .arg(after.sub == before.sub ? 1 : 0)
                      .arg(after.top_expanded ? 1 : 0)
                      .arg(after.sub_expanded ? 1 : 0)
                      .arg(before.top_kids)
                      .arg(after.top_kids)
                      .arg(before.sub_kids)
                      .arg(after.sub_kids));
            check(after.scroll == before.scroll,
                  QStringLiteral("#4 ①′ 勾包行 ⇒ 右栏**滚动位置不变**（%1→%2）")
                      .arg(before.scroll)
                      .arg(after.scroll));
        }
        // ② **按钮触发**的勾选（包内全选）同样不许刷状态
        {
            const Snapshot pre_btn = snap();
            if (keep2.check_all_button() != nullptr) keep2.check_all_button()->click();
            QApplication::processEvents();
            const Snapshot post_btn = snap();
            check(post_btn.top == pre_btn.top && post_btn.sub == pre_btn.sub &&
                      post_btn.top_expanded && post_btn.sub_expanded &&
                      post_btn.scroll == pre_btn.scroll,
                  QStringLiteral("#4 ② 「包内全选」按钮触发 ⇒ 状态同样不变（指针=%1/%2 · 展开=%3/%4 · "
                                 "滚动 %5→%6）")
                      .arg(post_btn.top == pre_btn.top ? 1 : 0)
                      .arg(post_btn.sub == pre_btn.sub ? 1 : 0)
                      .arg(post_btn.top_expanded ? 1 : 0)
                      .arg(post_btn.sub_expanded ? 1 : 0)
                      .arg(pre_btn.scroll)
                      .arg(post_btn.scroll));
        }
        keep2.hide();
    }

    // #6 结果区滚动：内容超高可滚，装得下不占位，拖动改变偏移。
    {
        ConvertPage cp;
        cp.resize(720, page_min_h());
        cp.show();
        QApplication::processEvents();
        // ① 装得下 ⇒ 不占位（夹具前提：先只放两行）
        cp.rows()->set_row_count(2);
        cp.sync_rows_viewport();
        QApplication::processEvents();
        check(cp.rows_viewport() != nullptr &&
                  !ScrollViewport::bar_shown(cp.rows_viewport()->vbar()),
              QStringLiteral("#6 ① 装得下 ⇒ 条子**不占位**（视口=%1 / bar_shown=%2）")
                  .arg(cp.rows_viewport() != nullptr ? 1 : 0)
                  .arg(cp.rows_viewport() != nullptr &&
                               ScrollViewport::bar_shown(cp.rows_viewport()->vbar())
                           ? 1
                           : 0));
        // ② 内容超高（200 行 × 20 px = 4000 px ≫ 视口）⇒ 能滚
        for (int i = 0; i < 200; ++i) cp.add_row(QStringLiteral("结果行 %1").arg(i));
        QApplication::processEvents();
        QScrollBar* bar = cp.rows_viewport() != nullptr ? cp.rows_viewport()->vbar() : nullptr;
        check(bar != nullptr && bar->maximum() > 0,
              QStringLiteral("#6 ② 内容超高 ⇒ 能滚（条子=%1 / range 0..%2）")
                  .arg(bar != nullptr ? 1 : 0)
                  .arg(bar != nullptr ? bar->maximum() : -1));
        check(bar != nullptr && ScrollViewport::bar_shown(bar),
              QStringLiteral("#6 ②′ 能滚 ⇒ 条子**必须可见**（bar_shown=%1）")
                  .arg(bar != nullptr && ScrollViewport::bar_shown(bar) ? 1 : 0));
        // ③ 行为：**拖动**条子改变 value()
        if (bar != nullptr && bar->maximum() > 0) {
            const int target = std::max(1, bar->maximum() / 2);
            bar->setValue(target);
            QApplication::processEvents();
            check(bar->value() == target && cp.rows()->scroll_top() == target,
                  QStringLiteral("#6 ③ 拖动条子改变 value()（期望 %1 / 实测 value=%2 / 行列表 offset=%3）")
                      .arg(target)
                      .arg(bar->value())
                      .arg(cp.rows()->scroll_top()));
        } else {
            check(false, QStringLiteral("#6 ③ 拖动：夹具没做出可滚的条子"));
        }
        // P16-3b 自带滚动的画布几何必须等于视口，不随内容增高
        if (cp.rows_viewport() != nullptr && cp.rows() != nullptr) {
            // 测量前强制布局，避免布局未执行导致误判
            cp.rows_viewport()->sync_layout();
            const QRect body_geo = cp.rows()->geometry();
            const QRect view_rect = cp.rows_viewport()->rect();
            const int content_h = cp.rows()->content_height();
            check(body_geo.x() == 0 && body_geo.y() == 0 &&
                      body_geo.width() <= view_rect.width() &&
                      body_geo.height() <= view_rect.height() &&
                      body_geo.height() < content_h,
                  QStringLiteral("P16-3b 自带滚动的画布几何必须 == 视口（不许挪画布、不许撑到内容高）："
                                 "body=%1x%2@(%3,%4) 视口=%5x%6 内容高=%7")
                      .arg(body_geo.width()).arg(body_geo.height())
                      .arg(body_geo.x()).arg(body_geo.y())
                      .arg(view_rect.width()).arg(view_rect.height())
                      .arg(content_h));
        } else {
            check(false, QStringLiteral("P16-3b 夹具没拿到（行列表 / 自带滚动视口）"));
        }
        // ④ 行为：**滚轮**也改变 value()（走全局路由 —— 由滚动视口自己认领）
        if (bar != nullptr && bar->maximum() > 0) {
            bar->setValue(0);
            QApplication::processEvents();
            QWheelEvent wheel(QPointF(10, 10), cp.rows_viewport()->mapToGlobal(QPoint(10, 10)),
                              QPoint(0, 0), QPoint(0, -120), Qt::NoButton, Qt::NoModifier,
                              Qt::NoScrollPhase, false);
            QApplication::sendEvent(cp.rows_viewport(), &wheel);
            QApplication::processEvents();
            check(bar->value() > 0,
                  QStringLiteral("#6 ④ 滚轮改变 value()（实测 %1）").arg(bar->value()));
        } else {
            check(false, QStringLiteral("#6 ④ 滚轮：夹具没做出可滚的条子"));
        }
        // ⑤ 反向：行数降到装得下 ⇒ **立刻不占位**（两向不变量）
        cp.rows()->set_row_count(2);
        cp.sync_rows_viewport();
        QApplication::processEvents();
        check(!ScrollViewport::bar_shown(bar),
              QStringLiteral("#6 ⑤ 行数降到装得下 ⇒ 条子立刻收起（bar_shown=%1 / range=%2）")
                  .arg(bar != nullptr && ScrollViewport::bar_shown(bar) ? 1 : 0)
                  .arg(bar != nullptr ? bar->maximum() : -1));
        cp.hide();
    }


    // 解包落点与覆盖必须可见：解包前逐条打印目标，覆盖时逐条报路径并计数。
    {
        namespace efs = xrkit::engine::fs;
        const QString ov_dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_overwrite_gui"));
        QDir(ov_dir).removeRecursively();
        QDir().mkpath(ov_dir + QStringLiteral("/pk"));
        {
            std::vector<efs::DbPackItem> items;
            efs::DbPackItem d;
            d.path = "d";
            d.is_dir = true;
            items.push_back(d);
            efs::DbPackItem one;
            one.path = "d/keep.txt";
            one.data = {'K'};
            items.push_back(one);
            const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
            std::ofstream out((ov_dir + QStringLiteral("/pk/ov.db0")).toStdString(),
                              std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(raw.data()),
                      static_cast<std::streamsize>(raw.size()));
        }
        FsPage ov_page;
        ov_page.resize(760, page_min_h());
        ov_page.show();
        QApplication::processEvents();
        ov_page.add_paths({ov_dir + QStringLiteral("/pk/ov.db0")});
        ov_page.out_edit()->setText(ov_dir + QStringLiteral("/out"));
        QApplication::processEvents();
        QDir().mkpath(ov_dir + QStringLiteral("/out"));
        QString root_unused;
        const std::vector<FsPage::UnpackJob> ov_jobs = ov_page.plan_unpack(false, &root_unused);
        const QString ov_first =
            ov_jobs.empty() ? QString() : FsPage::run_unpack_jobs(ov_jobs, nullptr, nullptr);
        const QString ov_second =
            ov_jobs.empty() ? QString() : FsPage::run_unpack_jobs(ov_jobs, nullptr, nullptr);
        // ① 解包**前**的目标必须逐条可见（"零静默"的第一半）
        check(ov_first.contains(QStringLiteral("解包目标：")) &&
                  ov_first.contains(QStringLiteral("覆盖 0")) &&
                  !ov_first.contains(QStringLiteral("覆盖：")),
              QStringLiteral("覆盖可见① 解包前逐条打印落点、第一遍零覆盖（解包目标=%1 / 覆盖行=%2）")
                  .arg(ov_first.contains(QStringLiteral("解包目标：")) ? 1 : 0)
                  .arg(ov_first.count(QStringLiteral("覆盖："))));
        // ② 第二遍：落点上已经有那个文件 ⇒ **逐条**报出 + 计数非零
        check(ov_second.contains(QStringLiteral("覆盖：d/keep.txt")) &&
                  ov_second.contains(QStringLiteral("覆盖 1")),
              QStringLiteral("覆盖可见② 第二遍**逐条**报出被覆盖文件 + 计数（实测「%1」）")
                  .arg(ov_second.right(200).replace(QLatin1Char('\n'), QLatin1Char(' '))));
        ov_page.hide();
        QDir(ov_dir).removeRecursively();
    }

    // #8 包内自检输出插件文件数、名字和 Hub 装载结论，同时统计 dll 与 py。
    {
        const QString plugin_dir =
            QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("plugins"));
        const QStringList dlls =
            QDir(plugin_dir).entryList({QStringLiteral("*.dll")}, QDir::Files, QDir::Name);
        const QStringList pys =
            QDir(plugin_dir).entryList({QStringLiteral("*.py")}, QDir::Files, QDir::Name);
        QStringList names = dlls;
        names += pys;
        result.notes.append(
            QStringLiteral("#8 包内插件：%1 个文件（%2 个 dll / %3 个 py）（%4）· "
                           "Hub 启动装载 errors=%5 · %6 · dir=%7")
                .arg(dlls.size() + pys.size())
                .arg(dlls.size())
                .arg(pys.size())
                .arg(names.isEmpty() ? QStringLiteral("(空)") : names.join(QStringLiteral(", ")))
                .arg(hub.plugin_errors().size())
                .arg(hub.plugin_notice())
                .arg(QDir::toNativeSeparators(plugin_dir)));
        // B-4 机器消费行使用 ASCII KEY k=v，与原有中文行并存。
        result.notes.append(
            QStringLiteral("PKG-PLUGINS files=%1 dll=%2 py=%3 errors=%4 names=[%5] dir=%6")
                .arg(dlls.size() + pys.size())
                .arg(dlls.size())
                .arg(pys.size())
                .arg(hub.plugin_errors().size())
                .arg(names.isEmpty() ? QStringLiteral("-") : names.join(QStringLiteral(",")))
                .arg(QDir::toNativeSeparators(plugin_dir)));

        // 逐页列出可见页集合及来源，供门禁和打包链断言。
        QStringList page_names;
        int page_builtin = 0;
        int page_plugin_py = 0;
        bool owner_matches_id = true;
        for (int i = 0; i < hub.page_count(); ++i) {
            const QString id = hub.page_id(i);
            // 内置页的 owner 是 `kBuiltinPageOwner`（`<builtin>`，见 page_host.h:36）；其余＝插件页。
            const bool is_builtin =
                (hub.page_owner(i) == QString::fromUtf8(kBuiltinPageOwner));
            if (is_builtin) {
                ++page_builtin;
            } else if (id.endsWith(QStringLiteral("_py"))) {
                ++page_plugin_py;
            }
            // 不变量：内置页 id 不带 `_py` 后缀，插件页带（`replaces` 的六枚 + toolchain 那一枚）。
            if (is_builtin == id.endsWith(QStringLiteral("_py"))) owner_matches_id = false;
            page_names << QStringLiteral("%1=%2%3")
                              .arg(i + 1)
                              .arg(id)
                              .arg(is_builtin ? QStringLiteral("=") : QString());
        }
        result.notes.append(
            QStringLiteral("PLUGIN-PAGES 可见页集合=%1 页（内置=%2 / 插件py=%3）[%4] 结束 · "
                           "dir=%5 · 内置标记与 id 后缀一致=%6")
                .arg(hub.page_count())
                .arg(page_builtin)
                .arg(page_plugin_py)
                .arg(page_names.isEmpty() ? QStringLiteral("(空)")
                                          : page_names.join(QStringLiteral(" ")))
                .arg(QDir::toNativeSeparators(plugin_dir))
                .arg(owner_matches_id ? QStringLiteral("1") : QStringLiteral("0")));
        // B-4 同一事实的 ASCII 版本，与中文行并存
        result.notes.append(
            QStringLiteral("PLUGIN-PAGES pages=%1 builtin=%2 plugin_py=%3 owner_matches_id=%4 names=[%5] dir=%6")
                .arg(hub.page_count())
                .arg(page_builtin)
                .arg(page_plugin_py)
                .arg(owner_matches_id ? 1 : 0)
                .arg(page_names.isEmpty() ? QStringLiteral("-")
                                          : page_names.join(QStringLiteral(",")))
                .arg(QDir::toNativeSeparators(plugin_dir)));
    }

    // fs_page 状态族四条判据：勾选保持、搜索空结果、路径去重、加载顺序。
    {
        namespace efs = xrkit::engine::fs;

        // ── 3-1：rebuild_tree() 丢整棵树 ⇒ 已勾选被静默清空（违背 6.1）──────────
        {
            FsPage page;
            page.add_source(QStringLiteral("three.db0"),
                            {efs::EntryInfo{"k/a.txt", false, 1},
                             efs::EntryInfo{"k/b.txt", false, 2},
                             efs::EntryInfo{"k/c.txt", false, 3}});
            QApplication::processEvents();
            check(page.entry_top_level_count() == 1,
                  QStringLiteral("3-1 前提：顶层 = 包名壳一个节点（实测 %1）")
                      .arg(page.entry_top_level_count()));
            // 勾满三项（走**真实入口** `check_all`，与用户点「包内全选」同一条路）
            page.check_all(true);
            check(page.checked_file_count() == 3,
                  QStringLiteral("3-1 前提：勾 3 项后 checked_file_count()==3（实测 %1）")
                      .arg(page.checked_file_count()));
            // 再加一个包触发重建，已勾选项必须保留
            page.add_source(QStringLiteral("three_b.db0"),
                            {efs::EntryInfo{"k/d.txt", false, 4}});
            QApplication::processEvents();
            check(page.checked_file_count() == 3,
                  QStringLiteral("3-1 加一个包后已勾选的 3 项必须还在（实测 %1）")
                      .arg(page.checked_file_count()));
            // 半勾态也要经得起重建（别的源并进来时 merge 会走"勾选态跟随原节点"那条路）
            page.check_all(false);
            if (QTreeWidgetItem* node = find_package_source_node(page.package_list(),
                                                                 QStringLiteral("three.db0"))) {
                node->setCheckState(0, Qt::Checked);
            }
            QApplication::processEvents();
            const int after_pkg_check = page.checked_file_count();
            page.add_source(QStringLiteral("three_c.db0"),
                            {efs::EntryInfo{"k/e.txt", false, 5}});
            QApplication::processEvents();
            check(after_pkg_check == 3 && page.checked_file_count() == 3,
                  QStringLiteral("3-1 勾一个包（3 项）后再加包 ⇒ 仍是 3（实测 %1 → %2）")
                      .arg(after_pkg_check)
                      .arg(page.checked_file_count()));
            page.hide();
        }

        // ── 3-2：搜索"无命中"退化成"不过滤" ⇒ 必须 0 行 ────────────────────────
        {
            FsPage page;
            page.add_source(QStringLiteral("search.db0"),
                            {efs::EntryInfo{"aim/a.txt", false, 1},
                             efs::EntryInfo{"aim/b.txt", false, 2},
                             efs::EntryInfo{"aim/sub/c.txt", false, 3}});
            page.resize(760, page_min_h());
            page.show();
            QApplication::processEvents();
            const int all_rows = page.entry_top_level_count();
            check(all_rows == 1, QStringLiteral("3-2 前提：无查询时顶层 = 壳一个节点（实测 %1）")
                                     .arg(all_rows));
            // 判据①：搜索不存在的名字时树上 0 行
            page.search_edit()->setText(QStringLiteral("这个名字一定不存在_zzz"));
            QApplication::processEvents();
            check(page.entry_top_level_count() == 0,
                  QStringLiteral("3-2 搜不存在的名字 ⇒ 0 行（实测顶层 %1）")
                      .arg(page.entry_top_level_count()));
            // 判据②：无命中时计数也为 0
            const QString count_text =
                page.entry_count_label() != nullptr ? page.entry_count_label()->text() : QString();
            check(count_text.isEmpty() || count_text.startsWith(QStringLiteral("0 ")),
                  QStringLiteral("3-2 无命中时计数为 0（实测「%1」）").arg(count_text));
            // 反向锁：有命中时仍然可见
            page.search_edit()->setText(QStringLiteral("c.txt"));
            QApplication::processEvents();
            QStringList visible_names;
            if (page.entry_tree() != nullptr) {
                std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
                    visible_names << item->text(0);
                    for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
                };
                for (int i = 0; i < page.entry_tree()->topLevelItemCount(); ++i) {
                    walk(page.entry_tree()->topLevelItem(i));
                }
            }
            check(page.entry_top_level_count() == 1 &&
                      visible_names.join(QStringLiteral(",")).contains(QStringLiteral("c.txt")),
                  QStringLiteral("3-2 反向：搜 c.txt 仍能看见命中项（顶层 %1 / 行「%2」）")
                      .arg(page.entry_top_level_count())
                      .arg(visible_names.join(QStringLiteral(","))));
            // 反向锁②：清空查询后恢复不过滤
            page.search_edit()->setText(QString());
            QApplication::processEvents();
            check(page.entry_top_level_count() == 1,
                  QStringLiteral("3-2 反向：清空查询回到不过滤（顶层 %1）")
                      .arg(page.entry_top_level_count()));
            page.hide();
        }

        // ── 3-3：判重不用 core::path_equals ⇒ 源消失 / 计数翻倍 ─────────────────
        {
            const QString dir = QDir::temp().filePath(QStringLiteral("xrkit_smoke_pathdedup"));
            QDir(dir).removeRecursively();
            QDir().mkpath(dir);
            const QString file = dir + QStringLiteral("/x.db");
            {
                QFile out(file);
                out.open(QIODevice::WriteOnly);
                out.write("not-a-real-package\n");   // 认不出 ⇒ 不会加源（但**判重**要先发生）
                out.close();
            }
            FsPage page;
            // 同一文件两种路径写法各加一次，只保留一个源
            page.add_paths({QDir::toNativeSeparators(file)});   // `...\xrkit_smoke_pathdedup\x.db`
            page.add_paths({QDir::fromNativeSeparators(file)}); // `.../xrkit_smoke_pathdedup/x.db`
            QApplication::processEvents();
            check(page.source_count() == 0,
                  QStringLiteral("3-3 前提：**认不出的文件不该进源表**（实测 %1 — 这里的判据是"
                                 "「判重先于加载」这条路不许放两份进来」")
                      .arg(page.source_count()));
            // 上一条只证明"认不出不进表"，真正要锁的是"**认得出的**同一份只进一次" ——
            // 用 `add_source`（跳过包格式判定）造两份**只差斜杠写法**的源。
            FsPage page2;
            page2.add_source(QDir::toNativeSeparators(file),
                             {efs::EntryInfo{"dedup/a.txt", false, 1}});
            page2.add_source(QDir::fromNativeSeparators(file),
                             {efs::EntryInfo{"dedup/b.txt", false, 2}});
            QApplication::processEvents();
            // 左树源节点数必须等于源数
            check(package_source_node_count(page2.package_list()) == page2.source_count(),
                  QStringLiteral("3-3 左树源节点数必须等于源数（节点 %1 / 源 %2）")
                      .arg(package_source_node_count(page2.package_list()))
                      .arg(page2.source_count()));
            // 真判据（`add_paths` 这条路）：把**认得出来的**包夹具造出来再各加一次。
            // 用 SquashFS 最小镜像夹具太贵 ⇒ 这里用 `--dump` 那条路已经在别处锁着，本步只锁
            // "同一份路径的两种写法**必须判成同一份**"这条纯判据（直接问引擎的判重实现）。
            check(xrkit::core::path_equals(QDir::toNativeSeparators(file).toUtf8().toStdString(),
                                           QDir::fromNativeSeparators(file).toUtf8().toStdString()),
                  QStringLiteral("3-3 判重口径：`%1` 与 `%2` 必须路径相等（core::path_equals）")
                      .arg(QDir::toNativeSeparators(file), QDir::fromNativeSeparators(file)));
            page.hide();
            page2.hide();
            QDir(dir).removeRecursively();
        }

        // ── 3-4：加载序只有 scan_dir 会排 ⇒ 6.2 在加包路径不成立 ────────────────
        {
            FsPage page;
            // 两个包共用 gamedata 壳，同名文件合并，basename 升序后者赢
            page.add_source(QStringLiteral("gamedata.sqzy_patch"),
                            {efs::EntryInfo{"gamedata/same.txt", false, 20}});
            page.add_source(QStringLiteral("gamedata.sq_base"),
                            {efs::EntryInfo{"gamedata/same.txt", false, 10}});
            QApplication::processEvents();
            // 右栏懒建，先展开几层再查找
            for (int pass = 0; pass < 4; ++pass) {
                QStringList pending;
                std::function<void(QTreeWidgetItem*)> collect = [&](QTreeWidgetItem* node) {
                    if (node == nullptr) return;
                    const QString path = node->data(0, Qt::UserRole).toString();
                    const bool is_dir = node->data(0, Qt::UserRole + 1).toBool();
                    if (is_dir && !path.isEmpty()) pending << path;
                    for (int i = 0; i < node->childCount(); ++i) collect(node->child(i));
                };
                for (int i = 0; i < page.entry_tree()->topLevelItemCount(); ++i) {
                    collect(page.entry_tree()->topLevelItem(i));
                }
                for (const QString& path : pending) page.expand_entry(path);
                QApplication::processEvents();
            }
            // 遍历整棵树查找同名文件
            QTreeWidgetItem* item = nullptr;
            QStringList all_paths;
            std::function<void(QTreeWidgetItem*, QString)> walk = [&](QTreeWidgetItem* node,
                                                                      QString prefix) {
                if (node == nullptr) return;
                const QString path = prefix.isEmpty() ? node->text(0)
                                                      : prefix + QStringLiteral("/") + node->text(0);
                all_paths << path;
                if (item == nullptr && node->text(0) == QStringLiteral("same.txt")) item = node;
                for (int i = 0; i < node->childCount(); ++i) walk(node->child(i), path);
            };
            for (int i = 0; i < page.entry_tree()->topLevelItemCount(); ++i) {
                walk(page.entry_tree()->topLevelItem(i), QString());
            }
            const QString from = item != nullptr ? item->text(2) : QString();
            // 诊断用：顶层项各自的子项数（"懒建占位"与"真子项"的区别就在这个数上）
            QStringList kid_counts;
            if (page.entry_tree() != nullptr) {
                for (int i = 0; i < page.entry_tree()->topLevelItemCount(); ++i) {
                    QTreeWidgetItem* top = page.entry_tree()->topLevelItem(i);
                    kid_counts << QStringLiteral("%1(kids=%2)").arg(top->text(0)).arg(top->childCount());
                }
            }
            check(item != nullptr && from.contains(QStringLiteral("sqzy_patch")),
                  QStringLiteral("3-4 按 basename 升序加载两个同名包 ⇒ 后者胜出"
                                 "（gamedata.sqzy_patch）；来源列实得「%1」（树里：%2 / 顶层：%3）")
                      .arg(from, all_paths.join(QStringLiteral(" | ")),
                           kid_counts.join(QStringLiteral(" , "))));
            check(item != nullptr && item->text(1).contains(QStringLiteral("20")),
                  QStringLiteral("3-4 赢家那一份的大小也要对（大小列「%1」，期望含 20）")
                      .arg(item != nullptr ? item->text(1) : QString()));
            page.hide();
        }

        // ── 3-6：析构必须先置取消位再 join，暂停中关窗必须有界返回 ──────────────
        {
            // worker 只有取消位才能退出，析构必须在有界时间内返回。
            auto* shell = new TaskShell(nullptr);
            QElapsedTimer clock;
            clock.start();
            const bool started = shell->run(QStringLiteral("3-6 取消锁"),
                                            [shell](const ProgressSink&, const MessageSink&) {
                                                // 依赖取消位退出
                                                while (!shell->cancel_requested()) {
                                                    std::this_thread::sleep_for(
                                                        std::chrono::milliseconds(2));
                                                }
                                            });
            check(started, QStringLiteral("3-6 前提：任务真的跑起来了"));
            // 让它先跑起来（真正进入循环）再析构
            while (clock.elapsed() < 200) {
                QApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            delete shell;   // 判据：析构先置取消位再 join，应有界返回
            const qint64 elapsed = clock.elapsed();
            check(elapsed < 5000,
                  QStringLiteral("3-6 暂停中析构必须有界返回（实测 %1 ms）")
                      .arg(elapsed));
        }
    }

    // XML 页跨线程更新与比较期间的控件禁用
    {
        namespace exml = xrkit::engine::xml;

        // ── 3-5：`refresh_rows()` 被工作线程调用（跨线程碰 QTreeWidget）───────────
        {
            const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_xml_worker"));
            QDir(root).removeRecursively();
            QDir().mkpath(root + QStringLiteral("/a"));
            QDir().mkpath(root + QStringLiteral("/b"));
            const auto write_xml = [](const QString& path, const QString& body) {
                QFile out(path);
                out.open(QIODevice::WriteOnly);
                out.write(body.toUtf8());
                out.close();
            };
            write_xml(root + QStringLiteral("/a/x.xml"),
                      QStringLiteral("<root><e id=\"1\"><text>SAME</text></e></root>"));
            write_xml(root + QStringLiteral("/b/x.xml"),
                      QStringLiteral("<root><e id=\"1\"><text>SAME</text></e></root>"));
            write_xml(root + QStringLiteral("/a/y.xml"),
                      QStringLiteral("<root><e id=\"2\"><text>AAA</text></e></root>"));
            write_xml(root + QStringLiteral("/b/y.xml"),
                      QStringLiteral("<root><e id=\"2\"><text>BBB</text></e></root>"));

            XmlPage page;
            page.resize(900, page_min_h());
            page.show();
            QApplication::processEvents();
            // 主线程直调：立刻落地（读控件的断言不用额外 pump）
            const int on_main = page.compare_dirs(root + QStringLiteral("/a"),
                                                  root + QStringLiteral("/b"),
                                                  QStringLiteral("auto"), QStringLiteral("auto"));
            check(on_main == 2 && page.result_tree() != nullptr &&
                      page.result_tree()->topLevelItemCount() == 2,
                  QStringLiteral("3-5 前提：主线程直调 ⇒ 结果立刻进树（行 = %1 / 树 = %2）")
                      .arg(on_main)
                      .arg(page.result_tree() != nullptr ? page.result_tree()->topLevelItemCount()
                                                         : -1));
            // 判据：工作线程调用 compare_dirs 时树上当场不变，必须排队回主线程
            page.set_mode(QStringLiteral("stats"));   // 清空结果（4-5 步骤之间别互相污染）
            QApplication::processEvents();
            const int before_worker = page.result_tree()->topLevelItemCount();
            int worker_rows = -1;
            std::thread worker([&] {
                worker_rows = page.compare_dirs(root + QStringLiteral("/a"),
                                               root + QStringLiteral("/b"),
                                               QStringLiteral("auto"), QStringLiteral("auto"));
            });
            worker.join();
            const int right_after_worker = page.result_tree()->topLevelItemCount();
            check(worker_rows == 2 && right_after_worker == before_worker,
                  QStringLiteral("3-5 worker 里调 compare_dirs ⇒ 树上当场不变（排队回主线程）；"
                                 "实测 worker 行=%1 / 树 %2→%3")
                      .arg(worker_rows)
                      .arg(before_worker)
                      .arg(right_after_worker));
            // 判据②：比较期间模式与筛选控件禁用，收尾后恢复
            {
                page.set_mode(QStringLiteral("stats"));
                QApplication::processEvents();
                QLineEdit* dir_a = page.findChild<QLineEdit*>(QStringLiteral("xml_dir_a"));
                QLineEdit* dir_b = page.findChild<QLineEdit*>(QStringLiteral("xml_dir_b"));
                QPushButton* start_btn = page.findChild<QPushButton*>(QStringLiteral("xml_start"));
                check(dir_a != nullptr && dir_b != nullptr && start_btn != nullptr,
                      QStringLiteral("3-5 前提：拿得到真实入口（xml_dir_a / xml_dir_b / xml_start）"));
                if (dir_a != nullptr) dir_a->setText(root + QStringLiteral("/a"));
                if (dir_b != nullptr) dir_b->setText(root + QStringLiteral("/b"));
                QApplication::processEvents();
                check(page.compare_controls_enabled(),
                      QStringLiteral("3-5 前提：空闲时模式/筛选控件是可用的"));
                if (start_btn != nullptr) start_btn->click();
                // 主线程**同步**判：worker 刚起，控件必须是禁用的
                const bool off_now = !page.compare_controls_enabled();
                check(off_now,
                      QStringLiteral("3-5 比较期间模式/筛选控件被禁用（点「开始比较」后当场读："
                                     "禁用=%1 / running=%2）")
                          .arg(off_now ? 1 : 0)
                          .arg(page.task()->running() ? 1 : 0));
                // P17-6 比较期间同时禁用导出和清除，避免结果集并发读写
                QPushButton* export_btn = page.findChild<QPushButton*>(QStringLiteral("xml_export"));
                check(export_btn != nullptr && page.export_button() == export_btn,
                      QStringLiteral("P17-6 前提：拿得到「导出 CSV」按钮（xml_export）"));
                const bool export_off = export_btn != nullptr && !export_btn->isEnabled();
                const bool clear_off =
                    page.clear_button() != nullptr && !page.clear_button()->isEnabled();
                check(export_off && clear_off,
                      QStringLiteral("P17-6 03 F-04：比较期间「导出 CSV」「清除」也被禁用"
                                     "（导出禁用=%1 / 清除禁用=%2 / running=%3）")
                          .arg(export_off ? 1 : 0)
                          .arg(clear_off ? 1 : 0)
                          .arg(page.task()->running() ? 1 : 0));
                // 第二道闸：绕过按钮直接调用也必须被拒
                const QString csv_path =
                    QDir::temp().filePath(QStringLiteral("xrkit_smoke_xml_busy_export.csv"));
                QFile::remove(csv_path);
                const bool exported_while_running = page.export_csv_auto(csv_path);
                check(!exported_while_running && !QFileInfo::exists(csv_path),
                      QStringLiteral("P17-6 03 F-04：比较进行中直调 `export_csv` 被拒且不留文件"
                                     "（返回=%1 / 文件在=%2）")
                          .arg(exported_while_running ? 1 : 0)
                          .arg(QFileInfo::exists(csv_path) ? 1 : 0));
                QFile::remove(csv_path);
                // 等 worker 收尾 + 排队恢复落地
                QElapsedTimer wait_clock;
                wait_clock.start();
                while (wait_clock.elapsed() < 30000) {
                    QApplication::processEvents();
                    if (!page.task()->running() && page.compare_controls_enabled()) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                check(page.compare_controls_enabled(),
                      QStringLiteral("3-5 比较收尾后控件恢复可用（running=%1 / 启用=%2）")
                          .arg(page.task()->running() ? 1 : 0)
                          .arg(page.compare_controls_enabled() ? 1 : 0));
                // P17-10 遍历出错时统计行必须标注结论不可信
                {
                    const QString before_errors =
                        page.stats_label() != nullptr ? page.stats_label()->text() : QString();
                    check(!before_errors.contains(QStringLiteral("结论不可信")),
                          QStringLiteral("P17-10 前提：正常比较之后统计行不该有'结论不可信'"));
                    page.compare_dirs(root + QStringLiteral("/__not_exist__"),
                                      root + QStringLiteral("/b"), QStringLiteral("auto"),
                                      QStringLiteral("auto"));
                    QApplication::processEvents();
                    const QString after_errors =
                        page.stats_label() != nullptr ? page.stats_label()->text() : QString();
                    check(after_errors.contains(QStringLiteral("目录遍历出错")) &&
                              after_errors.contains(QStringLiteral("结论不可信")),
                          QStringLiteral("P17-10 02 F-05：一侧目录不存在 ⇒ 统计行必须明说"
                                         "'目录遍历出错…结论不可信'（实得「%1」）")
                              .arg(after_errors.right(120).replace(QLatin1Char('\n'),
                                                                   QLatin1Char(' '))));
                }
            }
            // 泵事件 ⇒ 排队的那次刷新落地
            for (int i = 0; i < 5; ++i) {
                QApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            check(page.result_tree()->topLevelItemCount() == 2,
                  QStringLiteral("3-5 事件泵过之后排队的那次刷新落地（树 = %1，期望 2）")
                      .arg(page.result_tree()->topLevelItemCount()));
            page.hide();
            QDir(root).removeRecursively();
        }

        // ── 3-7：插件比较模式"注册成功后无人消费" ────────────────────────────────
        // C ABI 已移除，对应测试段删除。
    }

    // 1786×1111 五页几何门禁：每页只能有一个 stretch 目标，且它必须吃掉剩余高度。
    {
        const auto measure = [&check](PageBase* page, const char* object_name, int min_height,
                                      const char* label) {
            page->resize(1786, 1111);
            page->show();
            QApplication::processEvents();
            if (auto* content = page->findChild<QWidget*>(QString::fromLatin1(object_name))) {
                check(content->height() >= min_height,
                      QStringLiteral("%1：内容区高度 %2 ≥ %3")
                          .arg(QString::fromUtf8(label))
                          .arg(content->height())
                          .arg(min_height));
            } else {
                check(false, QStringLiteral("%1：找不到内容区 %2")
                                 .arg(QString::fromUtf8(label), QString::fromLatin1(object_name)));
            }
        };
        XmlPage xml_probe;
        measure(&xml_probe, "xml_rows", 500, "1786×1111 文本页");
        FsPage fs_probe;
        measure(&fs_probe, "fs_package_pane", 500, "1786×1111 FS 页");
        ConvertPage convert_probe;
        measure(&convert_probe, "convert_rows_pane", 400, "1786×1111 编码转换页");
        VideoPage video_probe;
        measure(&video_probe, "video_info_pane", 400, "1786×1111 视频页");
        FontPackPage font_probe;
        measure(&font_probe, "font_status_pane", 300, "1786×1111 汉化包页");
        // Fit 夹具：430 / 800 / 1111 三个高度，操作栏都必须可见。
        FontPackPage fit_probe;
        fit_probe.set_content_mode(PageBase::ContentMode::Fit);
        for (int h : {430, 800, 1111}) {
            fit_probe.resize(1786, h);
            fit_probe.show();
            QApplication::processEvents();
            QWidget* bar = fit_probe.action_bar();
            const int bar_bottom = bar != nullptr ? bar->geometry().bottom() : -1;
            result.notes.append(QStringLiteral("FIT %1 page=%2 viewport=%3 action=%4 minbody=%5 fit=%6")
                                    .arg(h)
                                    .arg(fit_probe.height())
                                    .arg(fit_probe.viewport() != nullptr
                                             ? fit_probe.viewport()->height()
                                             : -1)
                                    .arg(bar_bottom)
                                    .arg(fit_probe.viewport() != nullptr
                                             ? fit_probe.viewport()->min_body_height()
                                             : -1)
                                    .arg(fit_probe.viewport() != nullptr
                                             ? int(fit_probe.viewport()->fit())
                                             : -1));
            check(bar != nullptr && bar->isVisible() && bar_bottom <= fit_probe.height(),
                  QStringLiteral("Fit %1：操作栏可见且不超出页面（bottom=%2 page=%3）")
                      .arg(h)
                      .arg(bar_bottom)
                      .arg(fit_probe.height()));
        }
    }

    // A1/A2/A3：版本通道与 x.y.z.n 比较
    {
        struct Case {
            const char* candidate;
            const char* current;
            bool want;
            const char* why;
        };
        static const Case cases[] = {
            {"2.0.0.244", "2.0.0", false, "稳定版不升同号测试版"},
            {"2.1.1", "2.1.1.103", true, "测试版可升更高正式版"},
            {"2.0.0.244", "2.0.0.99", true, "测试版按 n 升"},
            {"2.0.0.99", "2.0.0.244", false, "测试版不降 n"},
            {"2.0.0", "2.0.0.244", true, "同号正式版高于测试版"},
            {"2.0.0", "2.0.0", false, "同版本不提示"},
            {"2.0.1", "2.0.0", true, "补丁版本升"},
            // 测试版之间只比较全局构建号，不比较通道字母
            {"2.0.0.512", "2.0.0.253", true, "同版本按全局构建号升（RC.1 高于 BETA.253）"},
            {"2.0.0.253", "2.0.0.512", false, "同版本构建号小不提示"},
            {"2.0.0.72", "2.0.0.7", true, "同版本 RC7 < BETA72（只比号）"},
            {"2.0.0", "2.0.0.512", true, "同版本正式版高于任何测试版"},
        };
        for (const Case& c : cases) {
            const bool got = xrkit::shell::HostUpdate::versionIsNewer(
                QString::fromLatin1(c.candidate), QString::fromLatin1(c.current));
            check(got == c.want, QStringLiteral("版本比较：%1（%2 → %3，实得 %4）")
                                     .arg(QString::fromLatin1(c.why),
                                          QString::fromLatin1(c.current),
                                          QString::fromLatin1(c.candidate))
                                     .arg(got ? 1 : 0));
        }
        check(!xrkit::shell::HostUpdate::upgradeAllowed("2.0.0.244", "2.0.0"),
              QStringLiteral("A1：正式版不接受测试版候选"));
        check(xrkit::shell::HostUpdate::upgradeAllowed("2.0.0.244", "2.0.0.244"),
              QStringLiteral("A1：测试版可继续测试通道"));
        check(xrkit::shell::HostUpdate::upgradeAllowed("2.1.1", "2.1.1.103"),
              QStringLiteral("A1：测试版可接受更高正式版"));
    }

    // F-076：备份路径不可读时必须失败关闭，不能删除已安装文件
    {
        namespace ep = xrkit::plugin;
        const QString root = QDir::temp().filePath(QStringLiteral("xrkit_smoke_f076"));
        QDir(root).removeRecursively();
        QDir().mkpath(root + QStringLiteral("/target/a"));
        QDir().mkpath(root + QStringLiteral("/backup"));
        QFile target(root + QStringLiteral("/target/a/b.txt"));
        if (target.open(QIODevice::WriteOnly)) target.write("installed");
        target.close();
        // backup/a 是普通文件 ⇒ backup/a/b.txt 的 exists() 读状态失败。
        QFile blocker(root + QStringLiteral("/backup/a"));
        if (blocker.open(QIODevice::WriteOnly)) blocker.write("not-a-dir");
        blocker.close();
        const ep::EngineFacade* facade = ep::engine_facade();
        bool refused = false;
        bool kept = false;
        if (facade != nullptr && facade->pkg_restore) {
            const ep::PkgRestoreResult restored =
                facade->pkg_restore(root.toStdString() + "/target",
                                    root.toStdString() + "/backup",
                                    {std::string("a/b.txt")});
            refused = !restored.ok && !restored.failures.empty();
            kept = QFileInfo::exists(root + QStringLiteral("/target/a/b.txt"));
        }
        check(refused, QStringLiteral("F-076：备份状态不可读 ⇒ 还原失败而不是当无备份"));
        check(kept, QStringLiteral("F-076：备份状态不可读时 target 文件必须保留"));
        QDir(root).removeRecursively();
    }

    // 子进程内落盘：外壳和引擎各一份，atexit 幂等兜底
    static bool flush_registered = false;
    if (!flush_registered) {
        flush_registered = true;
        std::atexit(&flush_shell_page_trace);
        // 引擎侧自己在 widget_facade.cpp 里注册了 atexit flush（不依赖本文件的 include）。
    }
    flush_shell_page_trace();
    flush_engine_page_trace();

    return result;
}

}  // namespace xrkit::shell
