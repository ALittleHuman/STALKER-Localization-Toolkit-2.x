#include "xml_page.h"
#include "../i18n.h"

#include "xrkit/core/theme.h"
#include "xrkit/core/xlsx.h"
#include "xrkit/engine/text/encoding.h"
#include "xrkit/engine/text/sniff.h"
#include "xrkit/engine/fs/overlay.h"
#include "xrkit/engine/text/langpack.h"
#include "xrkit/engine/text/extract.h"
#include "xrkit/engine/text/extract_pack.h"
#include "xrkit/engine/text/ori.h"
#include "xrkit/engine/xml/dirdiff.h"

#include "../pair_tree.h"
#include "../scroll_viewport.h"
#include "../task_shell.h"

#include <QClipboard>
#include <QTimer>
#include <QComboBox>
#include <QCoreApplication>
#include <QCheckBox>
#include <QDateTime>

#include <cstdlib>
#include <QDialog>
#include <QDir>
#include <QDirIterator>
#include <QFileDialog>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QFile>
#include <QTextStream>
#include <QMessageBox>
#include <QStringConverter>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QThread>
#include <QSplitter>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <map>
#include <set>

namespace xrkit::shell {
namespace {

// P-678：无 QApplication 时 instance() 为空 ⇒ 判空后再比线程。
bool on_main_thread() {
    const QCoreApplication* app = QCoreApplication::instance();
    return app != nullptr && QThread::currentThread() == app->thread();
}


namespace exml = xrkit::engine::xml;
namespace etxt = xrkit::engine::text;

QString utf8(const std::string& text) { return QString::fromStdString(text); }

const char* kEncodings[] = {etxt::kUtf8,    etxt::kWindows1251, etxt::kWindows1252,
                            etxt::kGbk,     etxt::kGb2312,      etxt::kLatin1};

// 相对路径 → 绝对路径（'/' 分隔，便于两侧对齐）
}  // namespace

XmlPage::XmlPage(QWidget* parent)
    : PageBase(QStringLiteral("xml"), xrkit::shell::tr_zh("文本工具"), parent) {
    // 结果表和详情区域按窗口高度铺满。
    viewport()->set_fit(ScrollViewport::Fit::Viewport);
    // 页面内不保留说明文字。
    dir_a_edit_ = new QLineEdit;
    dir_a_edit_->setObjectName(QStringLiteral("xml_dir_a"));
    dir_a_edit_->setPlaceholderText(xrkit::shell::tr_zh("文件夹 A"));
    dir_b_edit_ = new QLineEdit;
    dir_b_edit_->setObjectName(QStringLiteral("xml_dir_b"));
    dir_b_edit_->setPlaceholderText(xrkit::shell::tr_zh("文件夹 B"));

    // 目录选择起点判据来自成员函数。
    const auto dir_a_judge = [this]() { return dir_a_dialog_start(); };
    const auto dir_b_judge = [this]() { return dir_b_dialog_start(); };

    const auto dir_row = [this](const QString& label, QLineEdit* edit, QComboBox*& enc,
                                std::function<DialogStart()> judge) {
        // 整行作为拖放区域
        auto* container = new QWidget;
        auto* layout = new QHBoxLayout(container);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(new QLabel(label), 0);
        layout->addWidget(edit, 1);
        enc = new QComboBox;
        enc->addItem(QStringLiteral("auto"), QStringLiteral("auto"));
        for (const char* name : kEncodings) enc->addItem(utf8(name), utf8(name));
        layout->addWidget(enc, 0);
        auto* browse = new QPushButton(xrkit::shell::tr_zh("选择…"));
        layout->addWidget(browse, 0);
        QObject::connect(browse, &QPushButton::clicked, this, [this, edit, judge] {
            // 起点依次为当前值、唯一输入目录和工具所在目录
            const QString picked = QFileDialog::getExistingDirectory(
                this, xrkit::shell::tr_zh("选择目录"),
                resolve_dialog_start(judge ? judge() : DialogStart{}));
            if (!picked.isEmpty()) edit->setText(QDir::toNativeSeparators(picked));
        });
        drop_zones_.attach_row(container, this);
        return container;
    };
    body_layout()->addWidget(dir_row(xrkit::shell::tr_zh("文件夹 A："), dir_a_edit_, enc_a_combo_,
                                     dir_a_judge));
    // 文件夹 B ← 文件夹 A（唯一才用；A 空/多元 ⇒ 工具目录）
    body_layout()->addWidget(dir_row(xrkit::shell::tr_zh("文件夹 B："), dir_b_edit_, enc_b_combo_,
                                     dir_b_judge));

    mode_combo_ = new QComboBox;
    mode_combo_->setObjectName(QStringLiteral("xml_mode"));
    fill_mode_combo();
    filter_combo_ = new QComboBox;
    filter_combo_->setObjectName(QStringLiteral("xml_filter"));
    auto* opt_row = new QHBoxLayout;
    opt_row->addWidget(new QLabel(xrkit::shell::tr_zh("比较模式：")), 0);
    opt_row->addWidget(mode_combo_, 0);
    opt_row->addSpacing(xrkit::core::px(12));
    filter_label_ = new QLabel(xrkit::shell::tr_zh("筛选："));
    opt_row->addWidget(filter_label_, 0);
    opt_row->addWidget(filter_combo_, 0);
    opt_row->addStretch(1);
    body_layout()->addLayout(opt_row);
    rebuild_filter_combo();

    // 结果表使用模式声明的多列，列策略与文件系统页共用。
    result_tree_ = new QTreeWidget;
    result_tree_->setObjectName(QStringLiteral("xml_rows"));
    result_tree_->setRootIsDecorated(false);   // 平表：没有层级，不该画展开箭头
    // 结果表和明细栏放入竖向分栏，高度可以拖动调整。
    split_ = new QSplitter(Qt::Vertical);
    split_->setObjectName(QStringLiteral("xml_split"));
    split_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    split_->setChildrenCollapsible(false);
    split_->addWidget(result_tree_);
    body_layout()->addWidget(split_, 1);
    apply_result_columns();

    // 详情栏：上半部分显示明细文本，下半部分显示差异 ID 和复制按钮。
    detail_panel_ = new QWidget;
    detail_panel_->setObjectName(QStringLiteral("xml_detail_panel"));
    auto* detail_layout = new QVBoxLayout(detail_panel_);
    detail_layout->setContentsMargins(0, 0, 0, 0);
    detail_head_ = new QLabel;
    detail_head_->setObjectName(QStringLiteral("xml_detail_head"));
    detail_head_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    detail_view_ = new QPlainTextEdit;
    detail_view_->setObjectName(QStringLiteral("xml_detail_text"));
    detail_view_->setReadOnly(true);
    // 明细栏高度由分栏拖动决定，并提供显式收起按钮。
    {
        auto* head_row = new QHBoxLayout;
        // 详情和差异 ID 标题使用可点击的 QToolButton 展开或收起。
        auto* detail_toggle = new QToolButton;
        detail_toggle_ = detail_toggle;
        detail_toggle->setObjectName(QStringLiteral("xml_detail_toggle"));
        detail_toggle->setAutoRaise(true);
        detail_toggle->setCheckable(true);
        detail_toggle->setChecked(true);
        detail_toggle->setText(xrkit::shell::tr_zh("▾ 详情"));
        QObject::connect(detail_toggle, &QToolButton::toggled, this,
                         [this, detail_toggle](bool on) {
                             detail_toggle->setText(on ? xrkit::shell::tr_zh("▾ 详情")
                                                       : xrkit::shell::tr_zh("▸ 详情"));
                             update_detail_sections();
                         });
        head_row->addWidget(detail_toggle, 0);
        auto* collapse = new QPushButton(xrkit::shell::tr_zh("收起明细"));
        collapse->setObjectName(QStringLiteral("xml_detail_collapse"));
        QObject::connect(collapse, &QPushButton::clicked, this, [this] {
            if (result_tree_ != nullptr) {
                result_tree_->clearSelection();
                result_tree_->setCurrentItem(nullptr);
            }
            show_detail_for_item(nullptr);
        });
        head_row->addWidget(detail_head_, 1);
        // 按钮在行内垂直居中
        head_row->addWidget(collapse, 0, Qt::AlignVCenter);
        detail_layout->addLayout(head_row);
    }
    detail_layout->addWidget(detail_view_, 1);
    {
        // 「差异 id（逐条复制）」也做成可折叠（与「详情」同一交互）
        auto* id_toggle = new QToolButton;
        id_toggle_ = id_toggle;
        id_toggle->setObjectName(QStringLiteral("xml_id_toggle"));
        id_toggle->setAutoRaise(true);
        id_toggle->setCheckable(true);
        id_toggle->setChecked(true);
        id_toggle->setText(xrkit::shell::tr_zh("▾ 差异 id（逐条复制）"));
        QObject::connect(id_toggle, &QToolButton::toggled, this, [this, id_toggle](bool on) {
            id_toggle->setText(on ? xrkit::shell::tr_zh("▾ 差异 id（逐条复制）")
                                  : xrkit::shell::tr_zh("▸ 差异 id（逐条复制）"));
            update_detail_sections();
        });
        detail_layout->addWidget(id_toggle, 0, Qt::AlignLeft);
    }
    id_list_ = new QTreeWidget;
    id_list_->setObjectName(QStringLiteral("xml_id_list"));
    id_list_->setRootIsDecorated(false);
    // 高度由分栏和折叠状态控制
    // 列表结构（列/列策略）只有一份实现：`fill_id_tree` 第一次调用时装上（这里用空表触发）
    fill_id_tree(id_list_, {});
    detail_layout->addWidget(id_list_, 1);
    // 没有选中行时详情栏隐藏，不占据高度。
    // 点击明细栏空白处也能收起。
    detail_panel_->installEventFilter(this);
    detail_panel_->setVisible(false);
    split_->addWidget(detail_panel_);   // 明细栏加入分栏，高度可拖动
    split_->setStretchFactor(0, 1);
    split_->setStretchFactor(1, 0);
    split_->setMaximumHeight(QWIDGETSIZE_MAX);
    split_->setMinimumHeight(0);
    split_->installEventFilter(this);
    // 初始没有选中行，详情栏不占高度。
    split_->setSizes({1, 0});

    // 统计标签显示一致、不一致以及仅单侧的数量。
    stats_label_ = new QLabel;
    stats_label_->setObjectName(QStringLiteral("xml_stats"));
    stats_label_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    stats_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    // 统计标签增加上边距，避免贴住分栏手柄
    stats_label_->setContentsMargins(0, xrkit::core::px(6), 0, 0);
    footer_layout()->addWidget(stats_label_, 0);

    task_ = new TaskShell(this);
    // 比较/提取的进度与失败原因要进日志栏。
    task_->set_message_handler([this](const QString& text) { log_to_host(text); });
    task_->set_idle_status(xrkit::shell::tr_zh("就绪"));
    footer_layout()->addWidget(task_->panel(), 0);
    task_->panel()->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    add_action_status(task_->status_label());
    // 页面级状态标签必须有父对象并加入布局。
    status_ = new QLabel;
    status_->setObjectName(QStringLiteral("xml_status"));
    status_->setWordWrap(true);
    status_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    add_action_status(status_);

    // 切换模式时只重建筛选项并清空结果，不重新读取目录
    QObject::connect(mode_combo_, &QComboBox::currentTextChanged, this,
                     [this](const QString&) { set_mode(QString()); });
    // mod 目录对齐：把 B 侧的 mod 子目录视为 gamedata 根与 A 侧配对。
    // 普通目录不受影响。
    align_check_ = new QCheckBox(xrkit::shell::tr_zh("mod 目录对齐"));
    align_check_->setObjectName(QStringLiteral("xml_align_mod"));
    align_check_->setChecked(true);
    align_check_->setToolTip(QStringLiteral(
        "B 侧每个 mod 子目录各自当成一个 gamedata 根来与 A 对齐（<mod>/configs/x ↔ configs/x）；\n"
        "普通目录不受影响。"));
    opt_row->addSpacing(xrkit::core::px(12));
    opt_row->addWidget(align_check_, 0);

    // 提取文本模式的选项行，默认隐藏，一侧为空时显示。
    auto* checks_row = new QHBoxLayout;
    texts_check_ = new QCheckBox(xrkit::shell::tr_zh("复制语言包（文本 XML/字体/localization）"));
    texts_check_->setObjectName(QStringLiteral("xml_extract_texts"));
    texts_check_->setChecked(true);
    texts_check_->setToolTip(xrkit::shell::tr_zh("勾选=连同语言包一起复制；不勾=只抽脚本/配置里的硬编码文本"));
    rewrite_check_ = new QCheckBox(xrkit::shell::tr_zh("改写脚本/配置（写入输出）"));
    rewrite_check_->setObjectName(QStringLiteral("xml_extract_rewritten"));
    rewrite_check_->setChecked(true);
    rewrite_check_->setToolTip(xrkit::shell::tr_zh("勾选=改写后的脚本/配置写进输出；不勾=只出文本表"));
    // 复选框在上、输出目录固定为空的一侧：先选“做什么”，完整树就是输出。
    checks_row->addWidget(texts_check_, 0);
    checks_row->addWidget(rewrite_check_, 0);
    checks_row->addStretch(1);
    auto* extract_wrap = new QWidget;
    extract_wrap->setObjectName(QStringLiteral("xml_extract_row"));
    // 保持透明背景，避免深色主题下出现黑底。
    extract_wrap->setAutoFillBackground(false);
    extract_wrap->setStyleSheet(QStringLiteral("background: transparent;"));
    auto* extract_box = new QVBoxLayout(extract_wrap);
    extract_box->setContentsMargins(0, 0, 0, 0);
    extract_box->addLayout(checks_row);
    extract_wrap->setVisible(false);
    // 放在模式行和结果区之间。
    body_layout()->insertWidget(3, extract_wrap);
    // 把拉伸重新交给结果表和详情分栏。
    body_layout()->setStretchFactor(extract_wrap, 0);
    body_layout()->setStretchFactor(split_, 1);
    extract_wrap_ = extract_wrap;
    // 硬编码文本表始终生成，两个复选框独立控制语言包复制和改写输出。
    const auto refresh_extract_button = [this] {
        if (extract_button_ == nullptr) return;
        extract_button_->setEnabled(true);
    };
    QObject::connect(texts_check_, &QCheckBox::toggled, this, refresh_extract_button);
    QObject::connect(rewrite_check_, &QCheckBox::toggled, this, refresh_extract_button);
    // 路径变化 ⇒ 重新判断"是否一侧为空"
    QObject::connect(dir_a_edit_, &QLineEdit::editingFinished, this, [this] { update_extract_mode(); });
    QObject::connect(dir_b_edit_, &QLineEdit::editingFinished, this, [this] { update_extract_mode(); });
    // 浏览按钮是程序化 setText（不触发 editingFinished）⇒ 再挂 textChanged
    QObject::connect(dir_a_edit_, &QLineEdit::textChanged, this, [this](const QString&) {
        // 路径输入防抖，连续变更只扫描一次
        QTimer::singleShot(300, this, [this] { update_extract_mode(); });
    });
    QObject::connect(dir_b_edit_, &QLineEdit::textChanged, this, [this](const QString&) {
        QTimer::singleShot(300, this, [this] { update_extract_mode(); });
    });

    QObject::connect(filter_combo_, &QComboBox::currentTextChanged, this,
                     [this](const QString&) { refresh_rows(); });
    // 选中行刷新详情，双击行打开明细弹窗
    QObject::connect(result_tree_, &QTreeWidget::itemSelectionChanged, this, [this] {
        // 使用 selectedItems 判断选中状态，没有选中项时收起明细。
        const QList<QTreeWidgetItem*> selected = result_tree_->selectedItems();
        show_detail_for_item(selected.isEmpty() ? nullptr : selected.first());
    });
    QObject::connect(result_tree_, &QTreeWidget::itemDoubleClicked, this,
                     [this](QTreeWidgetItem* item, int) {
                         if (item == nullptr) return;
                         const int index = item->data(0, Qt::UserRole).toInt();
                         if (QDialog* dialog = make_detail_dialog(index, this)) dialog->show();
                     });

    extract_button_ = add_action(xrkit::shell::tr_zh("提取文本"));
    extract_button_->setObjectName(QStringLiteral("xml_extract"));
    extract_button_->setVisible(false);
    QObject::connect(extract_button_, &QPushButton::clicked, this, [this] { run_extract(); });

    auto* start = add_action(xrkit::shell::tr_zh("开始比较"));
    start->setObjectName(QStringLiteral("xml_start"));
    start_button_ = start;
    QObject::connect(start, &QPushButton::clicked, this, [this] {
        const QString a = dir_a_edit_->text().trimmed();
        const QString b = dir_b_edit_->text().trimmed();
        if (a.isEmpty() || b.isEmpty()) {
            status_->setText(xrkit::shell::tr_zh("请先选两个文件夹"));
            return;
        }
        const QString enc_a = enc_a_combo_->currentData().toString();
        const QString enc_b = enc_b_combo_->currentData().toString();
        // 启动工作线程前快照模式 key 和对齐选项，工作线程不读取控件。
        mode_key_at_task_start_ = mode_combo_->currentData().toString();
        align_at_task_start_ = align_check_ != nullptr && align_check_->isChecked();
        // 比较期间禁用模式和筛选控件，任务结束后恢复。
        set_compare_controls_enabled(false);
        // 任务壳拒绝启动时立即恢复控件
        const bool started = task_->run(xrkit::shell::tr_zh("文本工具"), [this, a, b, enc_a, enc_b](
                                                  const ProgressSink& progress,
                                                  const MessageSink& message) {
            progress(0);
            // 取消谓词读取本页任务壳的取消位
            const auto should_stop = [this]() {
                return task_ != nullptr && task_->cancel_requested();
            };
            const int count = compare_dirs(a, b, enc_a, enc_b, should_stop);
            progress(100);
            if (last_compare_cancelled_) {
                // 取消时说明已比较数量和总文件数
                message(xrkit::shell::tr_zh("已取消：在文件边界停下（已比较 %1 / 共 %2 个文件）")
                            .arg(count)
                            .arg(last_compare_total_)
                            .toUtf8().toStdString());
                return;
            }
            message(xrkit::shell::tr_zh("比较完成：%1 个文件（当前筛选后 %2 行）")
                        .arg(count)
                        .arg(visible_count())
                        .toUtf8().toStdString());
        });
        if (!started) set_compare_controls_enabled(true);
    });
    // 清除两个目录输入框
    clear_button_ = add_action(xrkit::shell::tr_zh("清除"));
    clear_button_->setObjectName(QStringLiteral("xml_clear"));
    QObject::connect(clear_button_, &QPushButton::clicked, this, [this] { clear_dirs(); });
    auto* export_button = add_action(xrkit::shell::tr_zh("导出 Excel"));
    export_button_ = export_button;   // 比较期间与其它控件一起禁用
    export_button->setObjectName(QStringLiteral("xml_export"));
    QObject::connect(export_button, &QPushButton::clicked, this, [this] {
        // 默认导出 XLSX 报告，范围是全部比较结果；CSV 仍保留给 CLI 使用。
        const QString path = QFileDialog::getSaveFileName(
            this, xrkit::shell::tr_zh("导出 Excel"), QStringLiteral("xml_compare.xlsx"),
            xrkit::shell::tr_zh("Excel 工作簿 (*.xlsx)"));
        if (path.isEmpty()) return;
        const QString done = export_xlsx(
                                   path, QDateTime::currentDateTime().toString(
                                             QStringLiteral("yyyy-MM-dd HH:mm:ss")))
                                 ? QString()
                                 : status_->text();
        if (!done.isEmpty()) status_->setText(done);
    });
    refresh_rows();
    refresh_stats_label();
}

// 只清除两个目录输入框
void XmlPage::clear_dirs() {
    if (dir_a_edit_ != nullptr) dir_a_edit_->clear();
    if (dir_b_edit_ != nullptr) dir_b_edit_->clear();
}

QString XmlPage::stats_text() const {
    uint64_t consistent = 0;
    uint64_t inconsistent = 0;
    uint64_t only_a = 0;
    uint64_t only_b = 0;
    count_kinds(&consistent, &inconsistent, &only_a, &only_b);
    // 统计文本格式：一致、不一致、仅 A、仅 B
    return xrkit::shell::tr_zh("一致 %1  |  不一致 %2  |  仅 %3 %4  |  仅 %5 %6")
        .arg(static_cast<qulonglong>(consistent))
        .arg(static_cast<qulonglong>(inconsistent))
        .arg(utf8(name_a()))
        .arg(static_cast<qulonglong>(only_a))
        .arg(utf8(name_b()))
        .arg(static_cast<qulonglong>(only_b));
}

void XmlPage::refresh_stats_label() {
    if (stats_label_ == nullptr) return;
    QString text = stats_text();
    // 将目录遍历错误附加到统计文本，并标记结论不可信。
    if (!last_scan_errors_.isEmpty()) {
        text += xrkit::shell::tr_zh("\n⚠ 目录遍历出错 %1 处 ⇒ **本次比较结论不可信**：%2")
                    .arg(last_scan_errors_.size())
                    .arg(last_scan_errors_.first());
    }
    stats_label_->setText(text);
}

// 四个计数只有这一份实现（标签与 CSV 读同一份 ⇒ 不可能分叉）
void XmlPage::count_kinds(uint64_t* consistent, uint64_t* inconsistent, uint64_t* only_a,
                          uint64_t* only_b) const {
    for (const Row& row : results_) {
        if (row.result.consistent) {
            ++*consistent;
        } else if (row.kind == "only_a") {
            ++*only_a;
        } else if (row.kind == "only_b") {
            ++*only_b;
        } else {
            ++*inconsistent;
        }
    }
}

void XmlPage::fill_mode_combo() {
    const QString keep = mode_combo_->currentData().toString();
    mode_combo_->blockSignals(true);
    mode_combo_->clear();
    if (registry_ != nullptr) {
        // ⑫12.1/12.5：内置与插件**同一张表**，按 order 升序 + 注册顺序（内置同名优先）
        for (const plugin::CompareModeReg* mode : registry_->compare_modes_for()) {
            mode_combo_->addItem(xrkit::shell::tr_zh(mode->spec.name.c_str()), utf8(mode->spec.key));
        }
    }
    if (mode_combo_->count() == 0) {
        // 没有注册表（或表是空的）⇒ 退回内置声明表：页面照样能用
        for (const exml::XmlModeSpec& spec : exml::builtin_modes()) {
            mode_combo_->addItem(xrkit::shell::tr_zh(spec.name.c_str()), utf8(spec.key));
        }
    }
    const int index = mode_combo_->findData(keep);
    if (index >= 0) mode_combo_->setCurrentIndex(index);
    mode_combo_->blockSignals(false);
}

void XmlPage::set_registry(const plugin::Registry* registry) {
    registry_ = registry;
    fill_mode_combo();   // 插件模式与内置模式出现在**同一个**下拉里
    rebuild_filter_combo();
}

// 页面服务入口，本页只需要注册表。
void XmlPage::attach_services(const PageServices& services) {
    PageBase::attach_services(services);
    set_registry(services.registry);
}

std::string XmlPage::current_mode_key() const {
    // 工作线程读取启动前的模式 key 快照，主线程直接读取下拉框。
    if (!mode_key_at_task_start_.isEmpty() &&
        !on_main_thread()) {
        return mode_key_at_task_start_.toUtf8().toStdString();
    }
    return mode_combo_->currentData().toString().toUtf8().toStdString();
}

const exml::XmlModeSpec* XmlPage::mode() const {
    // 优先从注册表解析模式声明，内置模式也在注册表中。
    // 注册表不可用时回退到内置模式表。
    const std::string key = current_mode_key();
    if (registry_ != nullptr) {
        if (const plugin::CompareModeReg* reg_mode = registry_->compare_mode(key)) {
            return &reg_mode->spec;
        }
    }
    const exml::XmlModeSpec* spec = exml::find_mode(key);
    if (spec == nullptr && !exml::builtin_modes().empty()) spec = &exml::builtin_modes().front();
    return spec;
}
// 返回当前模式的注册项；内置模式没有注册项时返回 nullptr。
// compare 和 detail_builder 回调从这里获取。
const plugin::CompareModeReg* XmlPage::mode_reg() const {
    if (registry_ == nullptr) return nullptr;
    return registry_->compare_mode(current_mode_key());
}

void XmlPage::rebuild_filter_combo() {
    const exml::XmlModeSpec* spec = mode();
    const QString keep = filter_combo_->currentData().toString();
    filter_combo_->blockSignals(true);
    filter_combo_->clear();
    if (spec != nullptr) {
        for (const exml::XmlFilter& filter : spec->filters) {
            filter_combo_->addItem(xrkit::shell::tr_zh(filter.label.c_str()),
                                   utf8(filter.label));
        }
    }
    // 保留仍有效的筛选 key，否则回到第一项
    const int index = filter_combo_->findData(keep);
    filter_combo_->setCurrentIndex(index >= 0 ? index : 0);
    filter_combo_->blockSignals(false);
}

void XmlPage::set_mode(const QString& key) {
    if (!key.isEmpty()) {
        const int index = mode_combo_->findData(key);
        if (index >= 0) mode_combo_->setCurrentIndex(index);
    }
    // 清空结果并重建筛选项，不重新读取目录
    results_.clear();
    visible_.clear();
    rebuild_filter_combo();
    refresh_rows();
    refresh_stats_label();   // 结果清空后统计标签同步归零
}

std::string XmlPage::name_a() const {
    // 使用比较开始时记录的目录名；没有比较记录时读取当前输入框。
    const QString text = !compared_a_.isEmpty()
                             ? compared_a_
                             : (dir_a_edit_ != nullptr ? dir_a_edit_->text().trimmed() : QString());
    if (text.isEmpty()) return "A";
    return QDir(text).dirName().toUtf8().toStdString();
}

std::string XmlPage::name_b() const {
    const QString text = !compared_b_.isEmpty()
                             ? compared_b_
                             : (dir_b_edit_ != nullptr ? dir_b_edit_->text().trimmed() : QString());
    if (text.isEmpty()) return "B";
    return QDir(text).dirName().toUtf8().toStdString();
}

int XmlPage::compare_dirs(const QString& dir_a, const QString& dir_b, const QString& enc_a,
                          const QString& enc_b, const std::function<bool()>& should_stop) {
    ++scan_count_;  // 仅在真正扫描目录时增加
    // 目录遍历、配对和逐文件比较由 engine/xml/dirdiff.cpp 实现。
    compared_a_ = dir_a;
    compared_b_ = dir_b;
    last_compare_cancelled_ = false;

    const exml::XmlModeSpec* spec_this_round = mode();
    const plugin::CompareModeReg* reg_this_round = mode_reg();
    exml::DirDiffOptions options;
    options.align_mod_dirs = align_at_task_start_;   // worker 只读快照
    options.dir_a = dir_a.toUtf8().toStdString();
    options.dir_b = dir_b.toUtf8().toStdString();
    options.enc_a = enc_a.toUtf8().toStdString();
    options.enc_b = enc_b.toUtf8().toStdString();
    options.mode_key = current_mode_key();
    options.should_stop = should_stop;
    if (reg_this_round != nullptr && static_cast<bool>(reg_this_round->compare)) {
        // 使用插件注册的比较回调
        options.compare = reg_this_round->compare;
    }
    const exml::DirDiffReport report = exml::compare_dirs(options);
    last_compare_total_ = report.total;
    last_compare_cancelled_ = report.cancelled;
    // 将目录遍历错误带到界面
    last_scan_errors_.clear();
    for (const std::string& e : report.errors) {
        last_scan_errors_ << QString::fromStdString(e);
    }

    results_.clear();
    for (const exml::DirDiffRow& row : report.rows) {
        Row out;
        out.result = row.result;
        out.kind = row.kind;
        results_.push_back(std::move(out));
    }
    (void)spec_this_round;

    // 工作线程通过队列连接回到主线程更新界面
    const bool on_main = on_main_thread();
    if (on_main) {
        refresh_rows();
        refresh_stats_label();
    } else {
        QMetaObject::invokeMethod(
            this,
            [this] {
                refresh_rows();
                refresh_stats_label();
                set_compare_controls_enabled(true);
                mode_key_at_task_start_.clear();
            },
            Qt::QueuedConnection);
    }
    return static_cast<int>(results_.size());
}

// 比较期间禁用模式和筛选控件，避免主线程与工作线程同时修改结果。
// 主线程直接调用比较时不禁用。
void XmlPage::set_compare_controls_enabled(bool on) {
    if (mode_combo_ != nullptr) mode_combo_->setEnabled(on);
    if (filter_combo_ != nullptr) filter_combo_->setEnabled(on);
    // 导出和清除按钮也一起禁用：导出会遍历结果，清除会影响收尾统计。
    if (export_button_ != nullptr) export_button_->setEnabled(on);
    if (clear_button_ != nullptr) clear_button_->setEnabled(on);
}

// 只读检查模式、筛选、导出和清除四个控件是否启用。
bool XmlPage::compare_controls_enabled() const {
    if (mode_combo_ == nullptr || filter_combo_ == nullptr) return true;
    if (export_button_ != nullptr && !export_button_->isEnabled()) return false;
    if (clear_button_ != nullptr && !clear_button_->isEnabled()) return false;
    return mode_combo_->isEnabled() && filter_combo_->isEnabled();
}

bool XmlPage::row_matches(const Row& row) const {
    const exml::XmlModeSpec* spec = mode();
    const std::string label = filter_combo_->currentData().toString().toUtf8().toStdString();
    if (spec == nullptr) return true;
    for (const exml::XmlFilter& filter : spec->filters) {
        if (filter.label != label) continue;
        if (filter.row_kinds.empty()) return true;
        if (std::find(filter.row_kinds.begin(), filter.row_kinds.end(), row.kind) ==
            filter.row_kinds.end()) {
            return false;
        }
        if (!filter.differ_types.empty()) {
            // 文本模式子类型：only 表示仅一侧有 ID，text 表示文本不同
            std::set<std::string> types;
            if (!row.result.only_a.empty() || !row.result.only_b.empty()) types.insert("only");
            if (!row.result.text_diff.empty()) types.insert("text");
            for (const std::string& want : filter.differ_types) {
                if (types.count(want) == 0) return false;
            }
        }
        return true;
    }
    return true;
}

// 行状态文本，结果表、CSV 和详情头共用。
QString XmlPage::row_status_text(const Row& row) const {
    if (row.kind == "same") return xrkit::shell::tr_zh("一致");
    if (row.kind == "only_a") return xrkit::shell::tr_zh("仅 %1").arg(utf8(name_a()));
    if (row.kind == "only_b") return xrkit::shell::tr_zh("仅 %1").arg(utf8(name_b()));
    return xrkit::shell::tr_zh("不一致");
}

// 单元格文本，结果表和 CSV 共用。
std::string XmlPage::cell_text(const Row& row, const exml::XmlColumn& column) const {
    const QString status = row_status_text(row);
    if (column.key == "rel") return row.result.rel;
    if (column.key == "status") {
        QString text = status;
        if (row.result.untrusted_a || row.result.untrusted_b) {
            text += xrkit::shell::tr_zh("（不可信）");
        }
        return text.toUtf8().toStdString();
    }
    if (column.key == "lines_a") return std::to_string(row.result.lines_a);
    if (column.key == "lines_b") return std::to_string(row.result.lines_b);
    if (column.key == "ids_a") return std::to_string(row.result.ids_a);
    if (column.key == "ids_b") return std::to_string(row.result.ids_b);
    if (column.key == "diff_count") {
        return std::to_string(row.result.only_a.size() + row.result.only_b.size() +
                              row.result.text_diff.size());
    }
    if (column.key == "detail") return exml::inline_detail(row.result, name_a(), name_b());
    return std::string();
}

void XmlPage::apply_result_columns() {
    if (result_tree_ == nullptr) return;
    const exml::XmlModeSpec* spec = mode();
    PairTreeSpec tree_spec;
    std::string signature;
    if (spec != nullptr) {
        for (const exml::XmlColumn& column : spec->columns) {
            tree_spec.headers << xrkit::shell::tr_zh(column.heading.c_str());
            tree_spec.widths << column.width;
            signature += column.key + "|";
        }
    }
    tree_spec.min_height = 140;
    if (signature == applied_columns_ && result_tree_->columnCount() == tree_spec.headers.size()) {
        return;  // 列没变 ⇒ 不重装（免得把用户拖过的列宽复位）
    }
    applied_columns_ = signature;
    apply_pair_tree_spec(result_tree_, tree_spec);
}

QTreeWidgetItem* XmlPage::item_for_visible_row(int index) const {
    if (index < 0 || index >= static_cast<int>(row_items_.size())) return nullptr;
    return row_items_[static_cast<size_t>(index)];
}

void XmlPage::select_visible_row(int index) {
    QTreeWidgetItem* item = item_for_visible_row(index);
    if (result_tree_ == nullptr || item == nullptr) return;
    result_tree_->setCurrentItem(item);
    show_detail_for_item(item);   // `setCurrentItem` 会发选择信号，但那一条路要过事件循环
}

void XmlPage::refresh_rows() {
    row_texts_.clear();
    visible_.clear();
    row_items_.clear();
    if (result_tree_ != nullptr) {
        result_tree_->clear();   // 行重填（列/表头由 apply_result_columns 管，不动）
    }
    apply_result_columns();
    const exml::XmlModeSpec* spec = mode();
    for (size_t i = 0; i < results_.size(); ++i) {
        const Row& row = results_[i];
        if (!row_matches(row)) continue;
        const int visible_index = static_cast<int>(visible_.size());
        visible_.push_back(static_cast<int>(i));
        // 行文本（`\t` 拼接）保留下来：它是"这一行会显示成什么"的**单一口径**，
        // 自检与日志都读它；表格则按模式声明的列画（两者同源于 cell_text）。
        QString text = row_status_text(row);
        if (row.result.untrusted_a || row.result.untrusted_b) text += xrkit::shell::tr_zh("(不可信)");
        text += QStringLiteral("\t") + utf8(row.result.rel) + QStringLiteral("\t") +
                utf8(exml::inline_detail(row.result, name_a(), name_b()));
        row_texts_.push_back(text);

        if (result_tree_ != nullptr && spec != nullptr) {
            auto* item = new QTreeWidgetItem;
            for (int col = 0; col < static_cast<int>(spec->columns.size()); ++col) {
                item->setText(col, utf8(cell_text(row, spec->columns[static_cast<size_t>(col)])));
            }
            // 可见行下标存在**第 0 列**（与 fs 的包列表同一约定：数据永远从第 0 列读）
            item->setData(0, Qt::UserRole, visible_index);
            result_tree_->addTopLevelItem(item);
            row_items_.push_back(item);
        }
    }
    if (selected_visible_ >= static_cast<int>(visible_.size())) {
        selected_visible_ = -1;
        if (detail_head_ != nullptr) detail_head_->clear();
        if (detail_view_ != nullptr) detail_view_->clear();
        if (id_list_ != nullptr) id_list_->clear();
    }
}

QString XmlPage::row_text(int index) const {
    if (index < 0 || index >= static_cast<int>(row_texts_.size())) return QString();
    return row_texts_[static_cast<size_t>(index)];
}

QString XmlPage::detail_text(int index) const {
    if (index < 0 || index >= static_cast<int>(visible_.size())) return QString();
    const Row& row = results_[static_cast<size_t>(visible_[static_cast<size_t>(index)])];
    // 仅在查看该行时生成完整明细；插件提供 detail_builder 时优先使用。
    const plugin::CompareModeReg* reg = mode_reg();
    const bool plugin_detail = reg != nullptr && static_cast<bool>(reg->detail_builder);
    const std::string text =
        plugin_detail ? reg->detail_builder(row.result, name_a(), name_b())
                      : (row.result.mode == "text"
                             ? exml::full_text_detail(row.result, name_a(), name_b())
                             : exml::full_detail(row.result, name_a(), name_b()));
    if (!row.result.warning.empty()) return utf8(row.result.warning + "\n\n" + text);
    return utf8(text);
}

// 详情头按行类别显示不同格式
QString XmlPage::detail_head_for(int index) const {
    if (index < 0 || index >= static_cast<int>(visible_.size())) return QString();
    const Row& row = results_[static_cast<size_t>(visible_[static_cast<size_t>(index)])];
    const QString rel = utf8(row.result.rel);
    const QString status = row_status_text(row);
    if (row.kind == "same") return QStringLiteral("[ %1 ] ✓ %2").arg(rel, status);
    if (row.kind == "only_a" || row.kind == "only_b") {
        return QStringLiteral("[ %1 ] %2").arg(rel, status);
    }
    return xrkit::shell::tr_zh("[ %1 ] ✗ %2  ID 数: A=%3 B=%4")
        .arg(rel, status)
        .arg(static_cast<qulonglong>(row.result.ids_a))
        .arg(static_cast<qulonglong>(row.result.ids_b));
}

// 汇总四类差异来源，去重并保持顺序。
std::vector<XmlDetailId> XmlPage::detail_ids_for(int index) const {
    std::vector<XmlDetailId> out;
    if (index < 0 || index >= static_cast<int>(visible_.size())) return out;
    const Row& row = results_[static_cast<size_t>(visible_[static_cast<size_t>(index)])];
    std::set<std::string> seen;
    const auto add = [&out, &seen](const QString& category, const std::string& value) {
        if (value.empty() || seen.count(value) != 0) return;
        seen.insert(value);
        out.push_back(XmlDetailId{category, utf8(value)});
    };
    for (const std::string& id : row.result.only_a) {
        add(xrkit::shell::tr_zh("仅 %1").arg(utf8(name_a())), id);
    }
    for (const std::string& id : row.result.only_b) {
        add(xrkit::shell::tr_zh("仅 %1").arg(utf8(name_b())), id);
    }
    for (const auto& item : row.result.text_diff) {
        add(xrkit::shell::tr_zh("文本不同"), item[0]);
    }
    for (const auto& item : row.result.count_diff) {
        add(xrkit::shell::tr_zh("次数不同"), item[0]);
    }
    return out;
}

void XmlPage::fill_id_tree(QTreeWidget* tree, const std::vector<XmlDetailId>& ids) {
    if (tree == nullptr) return;
    tree->clear();
    if (tree->columnCount() != 3) {
        // 列策略与结果表**同一份装配件**（一律 Interactive ＋ 末列吃剩余宽度）。
        // 「复制id」按钮放在**第 0 列**（窄列），中间的 id 文本吃剩余宽度 —— 按钮在行首，
        // 不会像"按钮列在末列"那样被 stretchLastSection 拉到右边、中间留一大块空白。
        apply_pair_tree_spec(tree, PairTreeSpec{QStringList{xrkit::shell::tr_zh("复制"),
                                                            xrkit::shell::tr_zh("来源"),
                                                            QStringLiteral("id")},
                                                QList<int>{96, 110, 240}, 0, false});
    }
    for (const XmlDetailId& one : ids) {
        auto* item = new QTreeWidgetItem;
        item->setText(1, one.category);
        item->setText(2, one.id);
        tree->addTopLevelItem(item);
        // 复制按钮使用短文案，完整 ID 放在 tooltip 中，并放入容器垂直居中。
        auto* copy = new QPushButton(xrkit::shell::tr_zh("复制"));
        copy->setObjectName(QStringLiteral("xml_copy_id"));
        copy->setToolTip(xrkit::shell::tr_zh("复制 id：%1").arg(one.id));
        // 按钮尺寸使用 sizeHint，并按按钮高度设置行高，避免文字被裁剪。
        copy->setFixedSize(copy->sizeHint());
        item->setSizeHint(0, QSize(copy->sizeHint().width() + xrkit::core::px(10),
                                   copy->sizeHint().height() + xrkit::core::px(6)));
        copy->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        const QString id_text = one.id;
        QObject::connect(copy, &QPushButton::clicked, this, [this, id_text] { copy_id(id_text); });
        auto* copy_holder = new QWidget;
        auto* copy_holder_layout = new QHBoxLayout(copy_holder);
        copy_holder_layout->setContentsMargins(xrkit::core::px(4), 0, xrkit::core::px(4), 0);
        copy_holder_layout->setSpacing(0);
        copy_holder_layout->addWidget(copy, 0, Qt::AlignVCenter | Qt::AlignLeft);
        tree->setItemWidget(item, 0, copy_holder);
    }
}

bool XmlPage::copy_id(const QString& id) {
    QClipboard* clip = QGuiApplication::clipboard();
    if (clip == nullptr) {
        status_->setText(xrkit::shell::tr_zh("复制失败：拿不到剪贴板"));
        return false;
    }
    clip->setText(id);
    const QString done = xrkit::shell::tr_zh("已复制 id: %1").arg(id);
    status_->setText(done);
    log_to_host(done);
    return true;
}

void XmlPage::show_detail_for_item(QTreeWidgetItem* item) {
    if (item == nullptr) {
        selected_visible_ = -1;
        if (detail_head_ != nullptr) detail_head_->clear();
        if (detail_view_ != nullptr) detail_view_->clear();
        if (id_list_ != nullptr) id_list_->clear();
        if (detail_panel_ != nullptr) {
            detail_panel_->setVisible(false);
            detail_panel_->setMaximumHeight(0);   // 隐藏时连 splitter 的预留高度一起收掉
        }
        return;
    }
    const int index = item->data(0, Qt::UserRole).toInt();
    selected_visible_ = index;
    if (detail_head_ != nullptr) detail_head_->setText(detail_head_for(index));
    // 仅在此时生成完整明细
    if (detail_view_ != nullptr) detail_view_->setPlainText(detail_text(index));
    fill_id_tree(id_list_, detail_ids_for(index));
    if (detail_panel_ != nullptr) {
        detail_panel_->setMaximumHeight(QWIDGETSIZE_MAX);
        detail_panel_->setVisible(true);  // 显示详情面板
    }
}

void XmlPage::update_detail_sections() {
    if (detail_panel_ == nullptr) return;
    const bool show_detail = detail_toggle_ == nullptr || detail_toggle_->isChecked();
    const bool show_ids = id_toggle_ == nullptr || id_toggle_->isChecked();
    if (detail_view_ != nullptr) detail_view_->setVisible(show_detail);
    if (id_list_ != nullptr) id_list_->setVisible(show_ids);
    // 两个区块都收起时压缩面板高度，任一展开时恢复可拖动。
    if (split_ == nullptr) return;
    if (!detail_panel_->isVisible()) {
        detail_panel_->setMaximumHeight(0);
        split_->setSizes({std::max(0, split_->height()), 0});
        return;
    }
    if (!show_detail && !show_ids) {
        const int collapsed = xrkit::core::px(24) * 2 + xrkit::core::px(10) + xrkit::core::px(24);
        detail_panel_->setMaximumHeight(collapsed);
        const int total = split_->height();
        split_->setSizes({std::max(0, total - collapsed), collapsed});
    } else {
        detail_panel_->setMaximumHeight(QWIDGETSIZE_MAX);
    }
}

bool XmlPage::eventFilter(QObject* watched, QEvent* event) {
    if (watched == split_ && event->type() == QEvent::Resize && detail_panel_ != nullptr &&
        !detail_panel_->isVisible()) {
        if (split_->sizes().size() != 2 || split_->sizes().at(1) != 0) {
            split_->setSizes({split_->height(), 0});
        }
    }
    // 明细栏的**空白区**（不是子控件）被点 ⇒ 等同于"取消选中"（用户要求恢复这个习惯）
    if (watched == detail_panel_ && event->type() == QEvent::MouseButtonPress) {
        if (result_tree_ != nullptr) {
            result_tree_->clearSelection();
            result_tree_->setCurrentItem(nullptr);
        }
        show_detail_for_item(nullptr);
        return true;
    }
    return PageBase::eventFilter(watched, event);
}

QDialog* XmlPage::make_detail_dialog(int index, QWidget* parent) {
    if (index < 0 || index >= static_cast<int>(visible_.size())) return nullptr;
    auto* dialog = new QDialog(parent != nullptr ? parent : this);
    dialog->setObjectName(QStringLiteral("xml_detail_dialog"));
    dialog->setWindowTitle(xrkit::shell::tr_zh("明细：%1").arg(utf8(results_[static_cast<size_t>(
        visible_[static_cast<size_t>(index)])].result.rel)));
    dialog->resize(xrkit::core::px(760), xrkit::core::px(520));
    auto* layout = new QVBoxLayout(dialog);
    auto* head = new QLabel(detail_head_for(index), dialog);
    head->setObjectName(QStringLiteral("xml_dialog_head"));
    head->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* view = new QPlainTextEdit(dialog);
    view->setObjectName(QStringLiteral("xml_dialog_text"));
    view->setReadOnly(true);
    view->setPlainText(detail_text(index));
    auto* id_title = new QLabel(xrkit::shell::tr_zh("差异 id（逐条复制）"), dialog);
    auto* ids = new QTreeWidget(dialog);
    ids->setObjectName(QStringLiteral("xml_dialog_id_list"));
    ids->setRootIsDecorated(false);
    fill_id_tree(ids, detail_ids_for(index));
    auto* close = new QPushButton(xrkit::shell::tr_zh("关闭"), dialog);
    close->setObjectName(QStringLiteral("xml_dialog_close"));
    QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::accept);
    auto* button_row = new QHBoxLayout;
    button_row->addStretch(1);
    button_row->addWidget(close, 0);
    layout->addWidget(head, 0);
    layout->addWidget(view, 1);
    layout->addWidget(id_title, 0);
    layout->addWidget(ids, 1);
    layout->addLayout(button_row);
    // 双击弹出来的那个：用完自己销毁（自检里 `deleteLater` 也不冲突）
    dialog->setAttribute(Qt::WA_DeleteOnClose, true);
    return dialog;
}

bool XmlPage::export_csv(const QString& path, const QString& generated_at) {
    // 比较进行中拒绝导出，避免与工作线程并发读写结果；拒绝原因会记录。
    if (task_ != nullptr && task_->running()) {
        status_->setText(xrkit::shell::tr_zh("比较进行中：导出已拒绝（等它结束或先取消）"));
        log_to_host(xrkit::shell::tr_zh("导出 CSV 被拒：比较任务正在跑（worker 正在改结果表）"));
        return false;
    }
    const exml::XmlModeSpec* spec = mode();
    exml::XmlCsvReport report;
    report.mode_name = spec != nullptr ? spec->name : "";
    report.folder_a = dir_a_edit_->text().trimmed().toUtf8().toStdString();
    report.folder_b = dir_b_edit_->text().trimmed().toUtf8().toStdString();
    // 统计行使用文件夹名
    report.name_a = name_a();
    report.name_b = name_b();
    report.enc_a = enc_a_combo_->currentData().toString().toUtf8().toStdString();
    report.enc_b = enc_b_combo_->currentData().toString().toUtf8().toStdString();
    report.filter_label = filter_combo_->currentText().toUtf8().toStdString();
    report.generated_at = generated_at.toUtf8().toStdString();
    if (spec != nullptr) {
        for (const exml::XmlColumn& column : spec->columns) report.columns.push_back(column.heading);
    }
    // 10.5：范围 = **当前筛选后**的行
    for (int index : visible_) {
        const Row& row = results_[static_cast<size_t>(index)];
        std::vector<std::string> cells;
        if (spec != nullptr) {
            for (const exml::XmlColumn& column : spec->columns) {
                // 与结果表共用 cell_text，保证导出内容一致。
                cells.push_back(cell_text(row, column));
            }
        }
        report.rows.push_back(std::move(cells));
    }
    // 统计标签和报表共用 count_kinds
    uint64_t consistent = 0;
    uint64_t inconsistent = 0;
    uint64_t only_a = 0;
    uint64_t only_b = 0;
    count_kinds(&consistent, &inconsistent, &only_a, &only_b);
    report.consistent = consistent;
    report.inconsistent = inconsistent;
    report.only_a = only_a;
    report.only_b = only_b;    // "实际使用编码"那行：从结果里取两侧第一个非空的实际编码
    std::string enc_a_used;
    std::string enc_b_used;
    for (const Row& row : results_) {
        if (enc_a_used.empty() && !row.result.encoding_a.empty()) enc_a_used = row.result.encoding_a;
        if (enc_b_used.empty() && !row.result.encoding_b.empty()) enc_b_used = row.result.encoding_b;
    }
    if (!enc_a_used.empty() || !enc_b_used.empty()) {
        report.encodings_used = "A=" + (enc_a_used.empty() ? "-" : enc_a_used) + " / B=" +
                                (enc_b_used.empty() ? "-" : enc_b_used);
    }
    std::string error;
    return exml::write_csv_file(path.toUtf8().toStdString(), report, error);
}

// CSV 生成时间使用当前时间。
bool XmlPage::export_xlsx(const QString& path, const QString& generated_at) {
    // 导出 XLSX，包含差异明细、每文件汇总和统计三张表，范围为全部比较结果。
    if (task_ != nullptr && task_->running()) {
        status_->setText(xrkit::shell::tr_zh("比较进行中：导出已拒绝（等它结束或先取消）"));
        log_to_host(xrkit::shell::tr_zh("导出 Excel 被拒：比较任务正在跑"));
        return false;
    }
    // 行状态文本与界面状态列共用 cell_text
    const auto row_status = [this](const Row& row) -> std::string {
        const exml::XmlModeSpec* spec = mode();
        if (spec != nullptr) {
            for (const exml::XmlColumn& column : spec->columns) {
                if (column.key == "status") return cell_text(row, column);
            }
        }
        return std::string();
    };

    std::vector<xrkit::core::XlsxSheet> sheets;

    // ── 表 1：明细（每行一个差异 id）────────────────────────────────────
    {
        xrkit::core::XlsxSheet sheet;
        sheet.name = "差异明细";
        sheet.header = {"文件（相对）", "状态", "类别", "ID", "A 次数", "B 次数", "说明"};
        sheet.widths = {56, 10, 16, 36, 8, 8, 70};
        for (int index : visible_) { (void)index; }   // 占位：范围=全部，不用 visible_
        for (const Row& row : results_) {
            const QString rel = utf8(row.result.rel);
            const std::string status = row_status(row);
            for (const std::string& id : row.result.only_a) {
                sheet.rows.push_back({xrkit::core::XlsxCell::of_text(rel.toStdString()),
                                      xrkit::core::XlsxCell::of_text(status),
                                      xrkit::core::XlsxCell::of_text("仅 A"),
                                      xrkit::core::XlsxCell::of_text(id),
                                      xrkit::core::XlsxCell::of_number(1),
                                      xrkit::core::XlsxCell::of_number(0),
                                      xrkit::core::XlsxCell::of_text("")});
            }
            for (const std::string& id : row.result.only_b) {
                sheet.rows.push_back({xrkit::core::XlsxCell::of_text(rel.toStdString()),
                                      xrkit::core::XlsxCell::of_text(status),
                                      xrkit::core::XlsxCell::of_text("仅 B"),
                                      xrkit::core::XlsxCell::of_text(id),
                                      xrkit::core::XlsxCell::of_number(0),
                                      xrkit::core::XlsxCell::of_number(1),
                                      xrkit::core::XlsxCell::of_text("")});
            }
            for (const auto& item : row.result.count_diff) {   // (id, A 次数, B 次数)
                sheet.rows.push_back(
                    {xrkit::core::XlsxCell::of_text(rel.toStdString()),
                     xrkit::core::XlsxCell::of_text(status),
                     xrkit::core::XlsxCell::of_text("次数不同"),
                     xrkit::core::XlsxCell::of_text(item[0]),
                     xrkit::core::XlsxCell::of_number(std::atof(item[1].c_str())),
                     xrkit::core::XlsxCell::of_number(std::atof(item[2].c_str())),
                     xrkit::core::XlsxCell::of_text("")});
            }
            for (const auto& item : row.result.text_diff) {   // (id, A 文本, B 文本)
                sheet.rows.push_back(
                    {xrkit::core::XlsxCell::of_text(rel.toStdString()),
                     xrkit::core::XlsxCell::of_text(status),
                     xrkit::core::XlsxCell::of_text("文本不同"),
                     xrkit::core::XlsxCell::of_text(item[0]),
                     xrkit::core::XlsxCell::of_number(1),
                     xrkit::core::XlsxCell::of_number(1),
                     xrkit::core::XlsxCell::of_text("A: " + item[1] + "  →  B: " + item[2])});
            }
        }
        sheets.push_back(std::move(sheet));
    }

    // ── 表 2：汇总（每文件一行）──────────────────────────────────────────
    {
        xrkit::core::XlsxSheet sheet;
        sheet.name = "文件汇总";
        sheet.header = {"文件（相对）",       "状态",     "差异数",   "ID 数 A", "ID 数 B",
                        "仅 A",               "仅 B",     "文本不同", "次数不同"};
        sheet.widths = {56, 10, 8, 8, 8, 8, 8, 10, 10};
        for (const Row& row : results_) {
            const size_t diffs = row.result.only_a.size() + row.result.only_b.size() +
                                 row.result.text_diff.size() + row.result.count_diff.size();
            sheet.rows.push_back(
                {xrkit::core::XlsxCell::of_text(utf8(row.result.rel).toStdString()),
                 xrkit::core::XlsxCell::of_text(row_status(row)),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(diffs)),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(row.result.ids_a)),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(row.result.ids_b)),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(row.result.only_a.size())),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(row.result.only_b.size())),
                 xrkit::core::XlsxCell::of_number(static_cast<double>(row.result.text_diff.size())),
                 xrkit::core::XlsxCell::of_number(
                     static_cast<double>(row.result.count_diff.size()))});
        }
        sheets.push_back(std::move(sheet));
    }

    // ── 表 3：统计（元数据 + 总计数）─────────────────────────────────────
    {
        xrkit::core::XlsxSheet sheet;
        sheet.name = "统计";
        sheet.header = {"项目", "值"};
        sheet.widths = {22, 110};
        uint64_t consistent = 0, inconsistent = 0, only_a = 0, only_b = 0;
        count_kinds(&consistent, &inconsistent, &only_a, &only_b);
        const exml::XmlModeSpec* spec = mode();
        std::string enc_a_used, enc_b_used;
        for (const Row& row : results_) {
            if (enc_a_used.empty() && !row.result.encoding_a.empty()) enc_a_used = row.result.encoding_a;
            if (enc_b_used.empty() && !row.result.encoding_b.empty()) enc_b_used = row.result.encoding_b;
        }
        const auto add = [&sheet](const std::string& key, const std::string& value) {
            sheet.rows.push_back({xrkit::core::XlsxCell::of_text(key),
                                  xrkit::core::XlsxCell::of_text(value)});
        };
        add("生成时间", generated_at.toStdString());
        add("比较模式", spec != nullptr ? spec->name : "");
        add("文件夹 A", dir_a_edit_->text().trimmed().toUtf8().toStdString());
        add("文件夹 B", dir_b_edit_->text().trimmed().toUtf8().toStdString());
        add("编码（A / B）",
            enc_a_combo_->currentData().toString().toUtf8().toStdString() + " / " +
                enc_b_combo_->currentData().toString().toUtf8().toStdString());
        add("实际使用编码（A / B）", enc_a_used + " / " + enc_b_used);
        add("筛选条件（仅影响界面）", filter_combo_->currentText().toUtf8().toStdString());
        add("一致", std::to_string(consistent));
        add("不一致", std::to_string(inconsistent));
        // `name_a()/name_b()` 返回的是 **std::string**（不是 QString）——直接拼
        add("仅 " + name_a(), std::to_string(only_a));
        add("仅 " + name_b(), std::to_string(only_b));
        add("比较文件数", std::to_string(results_.size()));
        add("明细行数", std::to_string(sheets.front().rows.size()));
        add("导出范围", "全部比较结果（不受界面筛选影响）");
        sheets.push_back(std::move(sheet));
    }

    std::string error;
    if (!xrkit::core::write_xlsx_file(path.toUtf8().toStdString(), sheets, &error)) {
        status_->setText(xrkit::shell::tr_zh("导出失败：%1").arg(utf8(error)));
        log_to_host(xrkit::shell::tr_zh("导出 Excel 失败：%1").arg(utf8(error)));
        return false;
    }
    const QString done = xrkit::shell::tr_zh("已导出 Excel：%1 个文件 / %2 条明细")
                             .arg(results_.size())
                             .arg(sheets.front().rows.size());
    status_->setText(done);
    log_to_host(done);
    return true;
}

bool XmlPage::export_csv_auto(const QString& path) {
    return export_csv(path, QDateTime::currentDateTime().toString(QStringLiteral(
                                "yyyy-MM-dd HH:mm:ss")));
}

// 两个目录选择对话框的起点判据
DialogStart XmlPage::dir_a_dialog_start() const {
    return dialog_start_for(dir_a_edit_->text(), QStringList(), false);
}

DialogStart XmlPage::dir_b_dialog_start() const {
    return dialog_start_for(dir_b_edit_->text(), QStringList{dir_a_edit_->text()}, false);
}

}  // namespace xrkit::shell


namespace xrkit::shell {

// 提取文本模式：两侧都填写且恰好一侧为空目录时启用。
// 空目录判定使用 fs 的遍历实现；提取模式下显示选项行并隐藏筛选和比较按钮。
void XmlPage::update_extract_mode() {
    const QString a = dir_a_edit_->text().trimmed();
    const QString b = dir_b_edit_->text().trimmed();
    bool show = false;
    if (!a.isEmpty() && !b.isEmpty()) {
        // 遍历错误必须显示在状态行，不能把未知状态当作空目录。
        struct EmptyProbe { bool ok = true; bool empty = true; QString error; };
        const auto empty_of = [](const QString& path) {
            EmptyProbe probe;
            const QFileInfo info(path);
            if (!info.exists()) return probe;                 // 还没建 ⇒ 真为空
            if (!info.isDir()) {
                probe.ok = false;
                probe.error = xrkit::shell::tr_zh("不是目录：%1").arg(path);
                return probe;
            }
            // 只判断是否存在文件即停止，避免遍历大目录阻塞界面。
            std::string walk_error;
            const bool has_file = xrkit::engine::fs::has_any_file(
                path.toUtf8().toStdString(), 1, &walk_error);
            probe.empty = !has_file;
            if (!walk_error.empty()) {
                probe.ok = false;
                probe.error = utf8(walk_error);
            }
            return probe;
        };
        const EmptyProbe pa = empty_of(a);
        const EmptyProbe pb = empty_of(b);
        walk_error_.clear();
        if (!pa.ok || !pb.ok) {
            walk_error_ = pa.ok ? pb.error : pa.error;
            if (status_ != nullptr) {
                status_->setText(xrkit::shell::tr_zh("判定失败（遍历/路径错误，不按“空目录”处理）：%1")
                                     .arg(walk_error_));
            }
            show = false;
        } else {
            show = (pa.empty != pb.empty);   // 恰好一边为空
        }
    }
    extract_mode_ = show;
    // 一侧为空时在模式下拉中添加并选中“提取文本”，恢复后移除。
    if (mode_combo_ != nullptr) {
        const int existing = mode_combo_->findData(QStringLiteral("extract"));
        mode_combo_->blockSignals(true);
        if (show && existing < 0) {
            mode_combo_->addItem(xrkit::shell::tr_zh("提取文本"), QStringLiteral("extract"));
            mode_combo_->setCurrentIndex(mode_combo_->findData(QStringLiteral("extract")));
        } else if (!show && existing >= 0) {
            mode_combo_->removeItem(existing);
            if (mode_combo_->count() > 0) mode_combo_->setCurrentIndex(0);
        }
        mode_combo_->blockSignals(false);
    }
    if (extract_wrap_ != nullptr) extract_wrap_->setVisible(show);
    if (extract_button_ != nullptr) extract_button_->setVisible(show);
    if (start_button_ != nullptr) start_button_->setVisible(!show);
    if (filter_combo_ != nullptr) filter_combo_->setVisible(!show);
    if (filter_label_ != nullptr) filter_label_->setVisible(!show);
}

void XmlPage::run_extract() {
    if (task_ != nullptr && task_->running()) {
        status_->setText(xrkit::shell::tr_zh("已有任务在跑，等它结束再提取"));
        return;
    }
    const QString a = dir_a_edit_->text().trimmed();
    const QString b = dir_b_edit_->text().trimmed();
    if (a.isEmpty() || b.isEmpty()) {
        status_->setText(xrkit::shell::tr_zh("请先选两个文件夹（一侧放源，另一侧留空当输出）"));
        return;
    }
    // worker 不许读控件 ⇒ 复选框状态在主线程快照
    const bool want_rewritten = rewrite_check_ != nullptr && rewrite_check_->isChecked();
    const bool want_texts = texts_check_ != nullptr && texts_check_->isChecked();
    set_compare_controls_enabled(false);
    const bool started = task_->run(
        xrkit::shell::tr_zh("提取文本"),
        [this, a, b, want_rewritten, want_texts](const ProgressSink& progress,
                                                 const MessageSink& message) {
            const auto should_stop = [this]() {
                return task_ != nullptr && task_->cancel_requested();
            };
            const auto post_status = [this](const QString& text) {
                QMetaObject::invokeMethod(
                    this, [this, text] { status_->setText(text); }, Qt::QueuedConnection);
            };
            progress(0);
            // ① 空判定：与比较同一份 collect_tree（遍历错误必须报，不许当成"空"）
            int walk_errors = 0;
            QString walk_error_text;
            const auto files_of = [&walk_errors, &walk_error_text](const QString& path) {
                xrkit::engine::fs::WalkReport report;
                const auto items = xrkit::engine::fs::collect_tree(
                    path.toUtf8().toStdString(), &report);
                int files = 0;
                for (const auto& item : items) {
                    if (!item.is_dir) ++files;
                }
                if (!report.errors.empty()) {
                    ++walk_errors;
                    if (walk_error_text.isEmpty()) walk_error_text = utf8(report.errors.front());
                }
                return files;
            };
            const bool a_empty = files_of(a) == 0;
            const bool b_empty = files_of(b) == 0;
            if (walk_errors > 0) {
                post_status(xrkit::shell::tr_zh("无法判定空侧：遍历有 %1 处错误（%2）")
                                .arg(walk_errors)
                                .arg(walk_error_text));
                return;
            }
            if (a_empty == b_empty) {
                post_status(xrkit::shell::tr_zh("提取要求**恰好一侧为空**（空侧当输出）；现在是%1")
                                .arg(a_empty ? xrkit::shell::tr_zh("两侧都空") : xrkit::shell::tr_zh("两侧都非空")));
                return;
            }
            const QString source = a_empty ? b : a;
            // 空的一侧就是输出根：完整树直接建在那里，不再让用户另选。
            const QString out_root = a_empty ? a : b;

            // 业务编排由引擎实现，页面只负责空侧判定和展示。
            xrkit::engine::text::ExtractPackOptions opt;
            opt.source_root = source.toUtf8().toStdString();
            opt.out_root = out_root.toUtf8().toStdString();
            opt.copy_language_pack = want_texts;
            opt.write_rewritten = want_rewritten;
            opt.should_stop = should_stop;
            opt.progress = [&progress](int pct) { progress(pct); };
            opt.message = [&message](const std::string& text) { message(text); };
            const xrkit::engine::text::ExtractPackResult result =
                xrkit::engine::text::extract_language_pack(opt);
            if (result.cancelled) {
                post_status(xrkit::shell::tr_zh("已取消：停在文件边界（%1 条已出、%2 个已改写）")
                                .arg(result.strings)
                                .arg(result.files));
                return;
            }
            if (!result.ok) {
                post_status(xrkit::shell::tr_zh("提取失败：%1").arg(utf8(result.error)));
                return;
            }
            if (result.empty) {
                post_status(result.jobs == 0
                                ? xrkit::shell::tr_zh("目录里没有 scripts/、gameplay/ 或 ui/：%1")
                                      .arg(QDir::toNativeSeparators(source))
                                : QStringLiteral("未找到可提取的源文件/文本：%1（目录名虽合法，但内容里没有"
                                                 "可提取的 .script/.ltx/.xml 文本）")
                                      .arg(QDir::toNativeSeparators(source)));
                return;
            }
            progress(100);
            post_status(QStringLiteral("语言包已生成：%1（%2 个文件、字面量 %3 条、改写 %4 个、"
                                       "无文本跳过 %5 个）")
                            .arg(QDir::toNativeSeparators(out_root))
                            .arg(result.copied)
                            .arg(result.strings)
                            .arg(result.files)
                            .arg(result.no_text));
        });
    if (!started) set_compare_controls_enabled(true);
}

}  // namespace xrkit::shell
