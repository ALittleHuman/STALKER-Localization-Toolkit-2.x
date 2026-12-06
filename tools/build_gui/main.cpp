// xrkit 构建 GUI：选择版本与标记、查看下一个序号和完整版本号、触发构建。
// 构建实现全部由 CLI 动作负责，命令行与 GUI 共用同一份逻辑。
// 版本文件读写位于 xrkit::core::build_version，与 CLI 共用。

#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QGridLayout>
#include <QSplitter>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QListWidget>
#include <QProgressBar>
#include <QIcon>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>

#if defined(_WIN32)
#include <windows.h>  // CREATE_NO_WINDOW（子进程无控制台窗口）
#endif
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdio>
#include <string>

#include "screen_scale.h"
#include "log_box.h"          // shell 通用日志组件（LogBox：自带攒批/截断/只读）
#include "theme.h"            // shell 主题（与主程序同一套令牌，别自己造样式）          // shell 通用日志组件（LogBox：自带攒批/截断/只读）
#include "xrkit/core/build_version.h"

namespace {

// CLI 位置：与自己的 exe 同目录（构建 GUI 与 CLI 都在 msvc-shell/src/shell 下产出）
QString cli_path() {
    const QString dir = QCoreApplication::applicationDirPath();
    const QStringList names{"xrkit_cli.exe", "xrkit_cli"};
    for (const QString& n : names) {
        const QString p = dir + QDir::separator() + n;
        if (QFileInfo::exists(p)) return p;
    }
    // 开发期回退：仓库根的 build\msvc-release 那份
    const QString rel = dir + "/../../../../build/msvc-release/tools/cli/xrkit_cli.exe";
    return QFileInfo::exists(rel) ? QDir(rel).absolutePath() : QString();
}

}  // namespace

class BuildWindow : public QWidget {
public:
    BuildWindow(bool read_only = false) {
        read_only_ = read_only;
        setWindowTitle(QStringLiteral("xrkit 构建（2.0.0）"));
        // 使用 app_icon.ico 作为窗口图标，找不到时跳过
        {
            const QStringList icon_candidates{
                QCoreApplication::applicationDirPath() + "/app_icon.ico",
                QCoreApplication::applicationDirPath() + "/../../../assets/app_icon.ico",
                QCoreApplication::applicationDirPath() + "/../../../../assets/app_icon.ico",
            };
            for (const QString& ic : icon_candidates) {
                const QString clean = QDir::cleanPath(ic);
                if (QFileInfo::exists(clean)) {
                    setWindowIcon(QIcon(clean));
                    break;
                }
            }
        }
        auto* root_layout = new QVBoxLayout(this);
        // 顶部表单与底部日志之间使用可拖拽的竖向 QSplitter，默认下方占更多空间
        auto* splitter = new QSplitter(Qt::Vertical, this);
        splitter_ = splitter;
        auto* top_panel = new QWidget(splitter);
        auto* top_layout = new QVBoxLayout(top_panel);
        top_layout->setContentsMargins(0, 0, 0, 0);
        auto* bottom_panel = new QWidget(splitter);
        auto* bottom_layout = new QVBoxLayout(bottom_panel);
        bottom_layout->setContentsMargins(0, 0, 0, 0);
        splitter->addWidget(top_panel);
        splitter->addWidget(bottom_panel);
        splitter->setChildrenCollapsible(false);
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);

        // 顶部页标题与说明句，与主程序页面保持同一视觉语言
        {
            auto* head = new QLabel(QStringLiteral("构建"), this);
            head->setObjectName(QStringLiteral("gui_header"));
            QFont f = head->font();
            f.setPointSizeF(f.pointSizeF() + 3.0);
            f.setBold(true);
            head->setFont(f);
            subtitle_ = new QLabel(
                QStringLiteral("选版本与标记 → 点「开始构建」；成功件落在 dist\\，失败件落在 dist\\FAIL\\"),
                this);
            subtitle_->setObjectName(QStringLiteral("gui_subtitle"));
            subtitle_->setWordWrap(true);
            root_layout->addWidget(head, 0);
            root_layout->addWidget(subtitle_, 0);
        }
        root_layout->addWidget(splitter, 1);
        splitter->setSizes({xrkit::core::px(300), xrkit::core::px(400)});

        auto* box = new QGroupBox(QStringLiteral("版本与标记（唯一事实来源：version.json）"), this);
        form_box_ = box;
        // 表单采用三行两列布局：版本号与标记、序号与完整版本号并排，构建史独占一行；
        // 该布局用于满足表单区高度不超过 200px 的排版口径。
        auto* grid = new QGridLayout(box);
        form_grid_ = grid;
        grid->setContentsMargins(xrkit::core::px(8), xrkit::core::px(6), xrkit::core::px(8),
                                 xrkit::core::px(6));
        grid->setVerticalSpacing(4);
        grid->setHorizontalSpacing(8);

        combo_version_ = new QComboBox(box);   // 只允许选择，不允许手输
        combo_prerelease_ = new QComboBox(box);
        edit_index_ = new QLineEdit(box);      // 只读：下一个构建的序号
        edit_index_->setReadOnly(true);
        edit_full_ = new QLineEdit(box);       // 只读：完整版本号
        edit_full_->setReadOnly(true);
        label_store_ = new QLabel(box);

        grid->addWidget(new QLabel(QStringLiteral("版本号："), box), 0, 0);
        grid->addWidget(combo_version_, 0, 1);
        grid->addWidget(new QLabel(QStringLiteral("标记："), box), 0, 2);
        grid->addWidget(combo_prerelease_, 0, 3);
        grid->addWidget(new QLabel(QStringLiteral("序号（下一个）："), box), 1, 0);
        grid->addWidget(edit_index_, 1, 1);
        grid->addWidget(new QLabel(QStringLiteral("完整版本号："), box), 1, 2);
        grid->addWidget(edit_full_, 1, 3);
        grid->addWidget(new QLabel(QStringLiteral("构建史："), box), 2, 0);
        grid->addWidget(label_store_, 2, 1, 1, 3);
        grid->setColumnStretch(1, 1);
        grid->setColumnStretch(3, 1);
        top_layout->addWidget(box);

        auto* row = new QHBoxLayout();
        button_build_ = new QPushButton(QStringLiteral("开始构建"), this);
        // 强调色只用于当前项、主操作和进行中状态
        button_build_->setObjectName(QStringLiteral("primary"));
        button_dist_ = new QPushButton(QStringLiteral("打开 dist"), this);
        button_reload_ = new QPushButton(QStringLiteral("重新读取"), this);
        row->addWidget(button_build_);
        row->addWidget(button_dist_);
        row->addWidget(button_reload_);
        row->addStretch(1);
        top_layout->addLayout(row);

        // 构建状态：进度条（不确定态）+ 一行文字 —— "构建时进度可见"
        status_ = new QLabel(QStringLiteral("就绪"), this);
        progress_ = new QProgressBar(this);
        progress_->setRange(0, 0);          // 不确定态（CLI 目前不吐百分比，就别假装有进度）
        progress_->setVisible(false);
        progress_->setMaximumHeight(xrkit::core::px(12));
        auto* status_row = new QHBoxLayout();
        status_row->addWidget(status_);
        status_row->addWidget(progress_, 1);
        top_layout->addLayout(status_row);

        // 构建史：树里的每条记录一行；双击在资源管理器里打开产物
        // 列表使用小节标题，复用 page_subtitle 样式与主程序保持一致
        auto* hist_label = new QLabel(QStringLiteral("构建史（双击一行在资源管理器里打开产物）"), this);
        hist_label->setObjectName(QStringLiteral("page_subtitle"));
        hist_label->setProperty("gui_role", QStringLiteral("gui_history_label"));
        bottom_layout->addWidget(hist_label, 0);

        history_ = new QListWidget(this);
        history_->setMinimumHeight(xrkit::core::px(110));   // 口径：构建史 ≥ 110px（原来只有 max ⇒ 会被压没）
        history_->setMaximumHeight(xrkit::core::px(160));
        connect(history_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
            const QString path = item->data(Qt::UserRole).toString();
            if (path.isEmpty()) return;
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
        });
        bottom_layout->addWidget(history_);

        log_ = new xrkit::shell::LogBox(this);
        log_->setFont(QFont(QStringLiteral("Consolas"), 9));
        bottom_layout->addWidget(log_, 1);

        connect(combo_version_, &QComboBox::currentTextChanged, this,
                [this](const QString&) { refresh_derived(); });
        connect(combo_prerelease_, &QComboBox::currentTextChanged, this,
                [this](const QString&) { refresh_derived(); });
        connect(button_reload_, &QPushButton::clicked, this, [this] { reload(); });
        connect(button_build_, &QPushButton::clicked, this, [this] { start_build(); });
        connect(button_dist_, &QPushButton::clicked, this, [this] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(store_dir_ + "/dist"));
        });

        // 点"＋ 新建版本…"时才弹输入框（其余情况**只能选** —— 用户口径）
        connect(combo_version_, &QComboBox::activated, this, [this](int index) {
            if (combo_version_->itemText(index) != kNewVersion) return;
            bool ok = false;
            const QString v = QInputDialog::getText(this, QStringLiteral("新建版本号"),
                                                    QStringLiteral("例如 2.0.1："),
                                                    QLineEdit::Normal, QString(), &ok);
            if (ok && !v.trimmed().isEmpty()) {
                new_version_ = v.trimmed();
                reload();
            }
        });

        reload();
    }

public:
    int form_height() const { return form_box_ != nullptr ? form_box_->height() : -1; }
    QSplitter* splitter() const { return splitter_; }
    // 自检用：界面显示的序号 + 版本库路径（判据：序号口径只有一处，必须与 CLI 一致）
    QString index_text() const { return edit_index_ != nullptr ? edit_index_->text() : QString(); }
    QString store_path_text() const { return QString::fromStdString(store_path_); }
    // 排版自检访问器，供 --layout-report 判断：
    // 序号非零、版本下拉与 version.json 一致、新建版本项无乱码、标签与控件不重叠。
    bool index_shown() const {
        return edit_index_ != nullptr && !edit_index_->text().isEmpty() &&
               edit_index_->text().toInt() >= 1;
    }
    bool version_text_ok() const {
        return combo_version_ != nullptr &&
               combo_version_->currentText() == QString::fromStdString(store_.current_version);
    }
    bool new_version_item_ok() const {
        if (combo_version_ == nullptr || combo_version_->count() == 0) return false;
        return combo_version_->itemText(combo_version_->count() - 1) ==
               QString::fromUtf8(kNewVersion);
    }
    int form_grid_overlaps() const {
        if (form_grid_ == nullptr) return -1;
        const int pairs[4][2] = {{0, 0}, {0, 2}, {1, 0}, {1, 2}};
        int bad = 0;
        for (const auto& pair : pairs) {
            QLayoutItem* label = form_grid_->itemAtPosition(pair[0], pair[1]);
            QLayoutItem* widget = form_grid_->itemAtPosition(pair[0], pair[1] + 1);
            if (label == nullptr || widget == nullptr || label->widget() == nullptr ||
                widget->widget() == nullptr) {
                return -1;
            }
            if (widget->widget()->x() < label->widget()->x() + label->widget()->width()) ++bad;
        }
        return bad;
    }
    int history_height() const { return history_ != nullptr ? history_->height() : -1; }
    int log_height() const { return log_ != nullptr ? log_->height() : -1; }
    // 类外自检只能通过公开访问器读取控件尺寸
    int subtitle_height() const { return subtitle_ != nullptr ? subtitle_->height() : -1; }
    bool has_primary_button() const {
        return findChild<QPushButton*>(QStringLiteral("primary")) != nullptr;
    }

private:
    static bool logpct_le(int pct) { return pct >= 0 && pct <= 50; }
    static constexpr const char* kNewVersion = "＋ 新建版本…";

    void log_line(const QString& text) {
        // 使用通用 LogBox 的批量追加，按 80ms 合并并在超长时截断
        log_->append_batched(text);
    }

    bool load_store(std::string& err) {
        store_dir_ = QCoreApplication::applicationDirPath();
        // 往上找到仓库根（有 version.json 的那层）
        QDir d(store_dir_);
        for (int i = 0; i < 6; ++i) {
            if (QFileInfo::exists(d.filePath("version.json"))) {
                store_dir_ = d.absolutePath();
                break;
            }
            if (!d.cdUp()) break;
        }
        const QString path = store_dir_ + "/version.json";
        store_path_ = path.toUtf8().toStdString();
        if (!xrkit::core::load_version_store(store_path_, store_, err)) return false;
        return true;
    }

    void reload() {
        std::string err;
        if (!load_store(err)) {
            log_line(QStringLiteral("读 version.json 失败：%1").arg(QString::fromStdString(err)));
            return;
        }
        const QString keep_version = combo_version_->currentText();
        const QString keep_pre = combo_prerelease_->currentText();

        combo_version_->blockSignals(true);
        combo_prerelease_->blockSignals(true);
        combo_version_->clear();
        for (const std::string& v : store_.versions()) {
            combo_version_->addItem(QString::fromStdString(v));
        }
        if (!new_version_.isEmpty() && !store_.tree.count(new_version_.toStdString())) {
            combo_version_->addItem(new_version_);
        }
        combo_version_->addItem(QString::fromUtf8(kNewVersion));
        if (!keep_version.isEmpty()) {
            const int i = combo_version_->findText(keep_version);
            if (i >= 0) combo_version_->setCurrentIndex(i);
        }
        if (combo_version_->currentText().isEmpty() ||
            combo_version_->currentText() == QString::fromUtf8(kNewVersion)) {
            const int i = combo_version_->findText(QString::fromStdString(store_.current_version));
            if (i >= 0) combo_version_->setCurrentIndex(i);
        }
        combo_prerelease_->clear();
        const QString ver = current_version();
        const auto pres = store_.prereleases(ver.toStdString());
        for (const std::string& p : pres) combo_prerelease_->addItem(QString::fromStdString(p));
        if (!keep_pre.isEmpty()) {
            const int i = combo_prerelease_->findText(keep_pre);
            if (i >= 0) combo_prerelease_->setCurrentIndex(i);
        } else {
            // 默认标记必须等于 current，保证界面与 CLI 计算出的下一个序号一致
            const int i = combo_prerelease_->findText(
                QString::fromStdString(store_.current_prerelease));
            if (i >= 0) combo_prerelease_->setCurrentIndex(i);
        }
        combo_version_->blockSignals(false);
        combo_prerelease_->blockSignals(false);

        size_t history = 0;
        for (const auto& v : store_.tree) {
            for (const auto& m : v.second) history += m.second.size();
        }
        label_store_->setText(QStringLiteral("%1 个版本 / %2 条记录   （%3）")
                                  .arg(store_.tree.size())
                                  .arg(history)
                                  .arg(store_dir_ + "/version.json"));
        refresh_derived();
        refresh_history();
    }

    void refresh_history() {
        history_->clear();
        for (const auto& v : store_.tree) {
            for (const auto& m : v.second) {
                for (const auto& i : m.second) {
                    const xrkit::core::BuildRecord& rec = i.second;
                    QString text = QStringLiteral("%1 %2.%3   %4   %5")
                                       .arg(QString::fromStdString(v.first),
                                            QString::fromStdString(m.first))
                                       .arg(i.first)
                                       .arg(QString::fromStdString(rec.built),
                                            QString::fromStdString(rec.commit));
                    auto* item = new QListWidgetItem(text, history_);
                    const QString last = rec.artifacts.empty()
                                             ? QString()
                                             : QString::fromStdString(rec.artifacts.back());
                    item->setData(Qt::UserRole, last);
                    if (!last.isEmpty()) item->setToolTip(QStringLiteral("双击打开：%1").arg(last));
                }
            }
        }
    }

    QString current_version() const {
        const QString v = combo_version_->currentText();
        return v == QString::fromUtf8(kNewVersion) ? new_version_ : v;
    }

    QString current_prerelease() const { return combo_prerelease_->currentText(); }

    int next_index() const {
        if (current_version().isEmpty() || current_prerelease().isEmpty()) return 0;
        return store_.next_index(current_version().toStdString(),
                                 current_prerelease().toStdString());
    }

    // 自动保存版本与标记：调用 --version-store set，再读取输出的 next= 显示，
    // 界面不自行计算序号，保证与 CLI 一致。
    int sync_store_and_read_next(const QString& version, const QString& prerelease, bool* ok) {
        if (ok != nullptr) *ok = false;
        const QString cli = cli_path();
        if (cli.isEmpty()) return 0;
        QProcess proc;
        proc.setProcessChannelMode(QProcess::MergedChannels);
#ifdef _WIN32
        proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
            args->flags |= CREATE_NO_WINDOW;   // 不弹出控制台窗口
        });
#endif
        proc.start(cli, QStringList{QStringLiteral("--version-store"),
                                    QString::fromStdString(store_path_), QStringLiteral("set"),
                                    version, prerelease});
        if (!proc.waitForStarted(5000) || !proc.waitForFinished(20000)) return 0;
        const QString out = QString::fromUtf8(proc.readAll());
        const qsizetype at = out.indexOf(QStringLiteral("next="));
        if (at < 0) return 0;
        const QString digits = out.mid(at + 5).section(QLatin1Char(' '), 0, 0).trimmed();
        bool num_ok = false;
        const int next = digits.toInt(&num_ok);
        if (ok != nullptr) *ok = num_ok;
        return num_ok ? next : 0;
    }

    // 版本号 / 标记任一变化 ⇒ **自动保存** + 序号与完整版本号同步刷新
    void refresh_derived() {
        // 序号是本轮构建序号，从 1 起算，界面不显示 0 或空白
        int next = 0;
        bool synced = false;
        if (!current_version().isEmpty() && !current_prerelease().isEmpty()) {
            if (read_only_) {
                // 诊断模式只计算不写盘；next_index 仅读取 tree，与 CLI 结果一致
                next = next_index();
                synced = next > 0;
            } else {
                next = sync_store_and_read_next(current_version(), current_prerelease(), &synced);
            }
        }
        if (!synced) next = next_index();   // CLI 不可用时的兜底，并记录日志
        const int shown = next > 0 ? next : 1;
        edit_index_->setText(QString::number(shown));
        if (synced) {
            // 自动保存是**可见**的：只在选择真的变了时写一行（用户口径：不许静默自救）
            const QString key = current_version() + QLatin1Char(' ') + current_prerelease();
            if (key != last_saved_) {
                last_saved_ = key;
                log_line(QStringLiteral("已自动保存版本与标记：%1（本轮序号 %2）")
                             .arg(key)
                             .arg(shown));
            }
        } else {
            log_line(QStringLiteral("提示：没法调 CLI 自动保存，序号是本机算的（%1）").arg(shown));
        }
        if (next <= 0) {
            log_line(QStringLiteral("提示：version.json 里没有「%1 %2」这条，序号按 1 起算")
                         .arg(current_version(), current_prerelease()));
        }
        edit_full_->setText(QStringLiteral("%1 %2.%3")
                                .arg(current_version(), current_prerelease())
                                .arg(shown));
    }

    void start_build() {
        if (process_ != nullptr) return;
        const QString version = current_version();
        const QString pre = current_prerelease();
        const int index = next_index();
        if (version.isEmpty() || pre.isEmpty() || index <= 0) {
            QMessageBox::warning(this, QStringLiteral("参数不全"), QStringLiteral("请先选好版本号与标记"));
            return;
        }
        const QString cli = cli_path();
        if (cli.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("找不到 CLI"),
                                  QStringLiteral("找不到 xrkit_cli（构建 GUI 与 CLI 应在同一目录）"));
            return;
        }
        button_build_->setEnabled(false);
        progress_->setVisible(true);
        status_->setText(QStringLiteral("构建中… %1 %2.%3（日志在下方）").arg(version, pre)
                             .arg(index));
        log_line(QStringLiteral("== 开始构建 %1 %2.%3 ==").arg(version, pre).arg(index));
        log_line(QStringLiteral("   CLI: %1").arg(cli));

        process_ = new QProcess(this);
#ifdef _WIN32
    // 子进程为控制台程序，设置 CREATE_NO_WINDOW 避免新建控制台窗口
    process_->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
        process_->setProcessChannelMode(QProcess::MergedChannels);
        connect(process_, &QProcess::readyReadStandardOutput, this, [this] {
            const QString text = QString::fromUtf8(process_->readAllStandardOutput());
            log_line(text.trimmed());
        });
        connect(process_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this](int code, QProcess::ExitStatus) {
                    log_line(QStringLiteral("== 结束：退出码 %1 ==").arg(code));
                    progress_->setVisible(false);
                    status_->setText(code == 0 ? QStringLiteral("构建成功（产物在 dist\\）")
                                               : QStringLiteral("构建失败（版本已回退，失败件在 "
                                                                "dist\\FAIL\\）"));
                    process_->deleteLater();
                    process_ = nullptr;
                    button_build_->setEnabled(true);
                    reload();  // 成功 ⇒ 构建史 +1；失败 ⇒ 版本已回退，界面同步回真值
                });
        // GUI 必须走 release.ps1，直接调用 --build-package 会触发 CLI 版本一致性守卫
        const QString release_script =
            QFileInfo(cli).dir().filePath(QStringLiteral("../../../../scripts/release.ps1"));
        if (!QFileInfo::exists(release_script)) {
            log_line(QStringLiteral("找不到 release.ps1：%1").arg(release_script));
            status_->setText(QStringLiteral("构建失败：找不到 scripts\\release.ps1"));
            button_build_->setEnabled(true);
            delete process_;
            process_ = nullptr;
            return;
        }
        process_->start(QStringLiteral("powershell"),
                        QStringList{QStringLiteral("-NoProfile"),
                                    QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                                    QStringLiteral("-File"), release_script,
                                    QStringLiteral("-Index"), QString::number(index),
                                    QStringLiteral("-Version"), version,
                                    QStringLiteral("-Mark"), pre});
    }

    QComboBox* combo_version_ = nullptr;
    QComboBox* combo_prerelease_ = nullptr;
    QLineEdit* edit_index_ = nullptr;
    QLineEdit* edit_full_ = nullptr;
    QLabel* label_store_ = nullptr;
    QGroupBox* form_box_ = nullptr;
    QSplitter* splitter_ = nullptr;
    QString last_saved_;   // 上一次自动保存过的「版本 标记」（用来只在变化时记一行日志）
    QGridLayout* form_grid_ = nullptr;
    QLabel* subtitle_ = nullptr;   // 顶部说明句（自检断言用）
    xrkit::shell::LogBox* log_ = nullptr;
    QProgressBar* progress_ = nullptr;   // 不确定态：构建中就一直走
    QListWidget* history_ = nullptr;     // 构建史条目（双击打开产物）
    QLabel* status_ = nullptr;
    QPushButton* button_build_ = nullptr;
    QPushButton* button_dist_ = nullptr;
    QPushButton* button_reload_ = nullptr;
    QProcess* process_ = nullptr;
    QString store_dir_;
    QString new_version_;
    std::string store_path_;
    xrkit::core::VersionStore store_;
    // 诊断模式（--layout-report）不得写盘，避免改写 version.json
    bool read_only_ = false;
};

#include <QApplication>
#include <QGuiApplication>

int main(int argc, char** argv) {
    // 让 Qt 保留分数缩放；必须在构造 QApplication 之前设置，避免与 snap_ui_scale 双重取整
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
    QApplication app(argc, argv);
    // --layout-report：离屏构建窗口并测量各区高度，校验表单、构建史与日志区比例
    if (argc > 1 && std::string(argv[1]) == "--layout-report") {
        xrkit::shell::apply_theme(app, xrkit::core::ThemeMode::Dark);
        // 判据模式只读，不修改 version.json
        BuildWindow window(/*read_only=*/true);
        window.resize(xrkit::core::px(900), xrkit::core::px(700));
        window.show();
        QApplication::processEvents();
        if (window.layout() != nullptr) window.layout()->activate();
        QApplication::processEvents();
        const int total = window.height();
        const int form = window.form_height();
        const int hist = window.history_height();
        const int logh = window.log_height();
        const int log_pct = total > 0 ? logh * 100 / total : -1;
        std::printf("LAYOUT total=%d form=%d history=%d log=%d log_pct=%d%%\n", total, form, hist,
                    logh, log_pct);
        const int sub_h = window.subtitle_height();
        const bool has_primary = window.has_primary_button();
        std::printf("LAYOUT subtitle=%d primary=%d\n", sub_h, has_primary ? 1 : 0);
        // 四项排版判据：序号、版本下拉、新建项与控件重叠
        const bool index_ok = window.index_shown();
        const bool version_ok = window.version_text_ok();
        const bool new_item_ok = window.new_version_item_ok();
        const int overlaps = window.form_grid_overlaps();
        const bool splitter_ok = window.splitter() != nullptr && window.splitter()->count() == 2 &&
                                 window.splitter()->handleWidth() > 0;
        // 序号口径唯一：界面显示值必须等于 CLI 只读计算出的 next
        bool index_matches_cli = false;
        int cli_next = -1;
        {
            QProcess probe;
            probe.setProcessChannelMode(QProcess::MergedChannels);
#ifdef _WIN32
            probe.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
                args->flags |= CREATE_NO_WINDOW;
            });
#endif
            probe.start(cli_path(), QStringList{QStringLiteral("--version-store"),
                                                window.store_path_text()});
            if (probe.waitForStarted(5000) && probe.waitForFinished(20000)) {
                const QString out = QString::fromUtf8(probe.readAll());
                const qsizetype at = out.indexOf(QStringLiteral("next="));
                if (at >= 0) {
                    cli_next = out.mid(at + 5).section(QLatin1Char(' '), 0, 0).trimmed().toInt();
                    index_matches_cli = window.index_text().toInt() == cli_next;
                }
            }
        }
        std::printf("LAYOUT index=%d overlaps=%d splitter=%d version_ok=%d newitem_ok=%d "
                    "index_cli=%d/%d\n",
                    index_ok ? 1 : 0, overlaps, splitter_ok ? 1 : 0, version_ok ? 1 : 0,
                    new_item_ok ? 1 : 0, window.index_text().toInt(), cli_next);
        if (!index_matches_cli) {
            std::printf("LAYOUT 序号与 CLI 不一致（界面 %d / CLI %d）⇒ 序号口径不唯一\n",
                        window.index_text().toInt(), cli_next);
        }
        if (index_ok && version_ok && new_item_ok && overlaps == 0 && splitter_ok) {
            std::printf("LAYOUT ui=PASS\n");
        } else {
            std::printf("LAYOUT ui=FAIL（序号 %d / 重叠 %d / 分隔条 %d / 版本文本 %d / 新建项 %d）\n",
                        index_ok ? 1 : 0, overlaps, splitter_ok ? 1 : 0, version_ok ? 1 : 0,
                        new_item_ok ? 1 : 0);
        }
        const bool ok = form > 0 && form <= 200 && hist >= 110 && log_pct >= 0 && log_pct <= 50 &&
                        sub_h > 0 && has_primary && index_ok && version_ok && new_item_ok &&
                        overlaps == 0 && splitter_ok && index_matches_cli;

        // 屏幕自适应判据：临时修改全局 ui_scale，量完立即还原
        bool scale_ok = true;
        {
            const double ambient = xrkit::core::ui_scale();
            const struct {
                double scale;
                int want_px100;
            } steps[] = {{1.0, 100}, {1.25, 125}, {1.5, 150}, {2.0, 200}};
            for (const auto& st : steps) {
                xrkit::core::set_ui_scale(st.scale);
                if (xrkit::core::px(100) != st.want_px100) scale_ok = false;
            }
            xrkit::core::set_ui_scale(ambient);  // 还原
            // 缩放吸附与上下限：1.33 吸附到 1.25，下限 1.0，上限 2.0
            if (xrkit::shell::snap_ui_scale(1.33) != 1.25) scale_ok = false;
            if (xrkit::shell::snap_ui_scale(0.50) != 1.00) scale_ok = false;
            if (xrkit::shell::snap_ui_scale(3.00) != 2.00) scale_ok = false;
            // 窗口尺寸：小屏(1366x768)不溢出、大屏(2560x1440)不缩成一小块
            const QSize min_win = xrkit::shell::app_min_window_size();
            const QSize screens[] = {QSize(1366, 768), QSize(2560, 1440)};
            for (const QSize& avail : screens) {
                const QSize win = xrkit::shell::adaptive_window_size(avail, min_win);
                const bool fits = win.width() <= avail.width() && win.height() <= avail.height();
                const bool big_enough = win.width() >= min_win.width() && win.height() >= min_win.height();
                const bool not_tiny = win.width() >= avail.width() / 2;
                if (!fits || !big_enough || !not_tiny) scale_ok = false;
                std::printf("SCALE screen=%dx%d window=%dx%d min=%dx%d\n", avail.width(),
                            avail.height(), win.width(), win.height(), min_win.width(),
                            min_win.height());
            }
        }
        // 规则判据：dpr 大于 1 时不叠加缩放，dpr 约等于 1 时按物理 DPI 放大
        {
            const struct {
                double dpr;
                double pdpi;
                double want;
            } rules[] = {
                {1.50, 125.9, 1.00},  // 真机实测：150% 缩放 ⇒ Qt 已放大 ⇒ 我们保持 1.0
                {1.00, 96.0, 1.00},   // 普通屏
                {1.00, 160.0, 1.75},  // 4K 屏但系统 100% ⇒ 我们自己放大
                {1.00, 300.0, 2.00},  // 极端 ⇒ clamp 到 2.0
            };
            for (const auto& r : rules) {
                const double got = xrkit::shell::ui_scale_for(r.dpr, r.pdpi);
                if (std::abs(got - r.want) > 0.001) {
                    scale_ok = false;
                    std::printf("SCALE rule dpr=%.2f pdpi=%.1f want=%.2f got=%.2f\n", r.dpr, r.pdpi,
                                r.want, got);
                }
            }
        }
        std::printf("SCALE steps=4 %s\n", scale_ok ? "PASS" : "FAIL");
        const bool all_ok = ok && scale_ok;
        std::printf("LAYOUT %s\n", all_ok ? "PASS" : "FAIL");
        window.hide();
        return all_ok ? 0 : 1;
    }
    // 与主程序使用同一套主题，保持观感一致
    xrkit::shell::apply_theme(app, xrkit::core::ThemeMode::Dark);
    // 与主程序使用同一套自适应，按屏幕逻辑 DPI 设置 ui_scale
    xrkit::shell::apply_screen_ui_scale();
    BuildWindow window;
    xrkit::shell::apply_dark_titlebar(&window, xrkit::core::ThemeMode::Dark);
    window.resize(xrkit::core::px(760), xrkit::core::px(520));
    window.show();
    return app.exec();
}
