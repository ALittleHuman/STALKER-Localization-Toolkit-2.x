#include "fs_page.h"
#include "../i18n.h"

#include "xrkit/core/theme.h"
#include "xrkit/core/atomic_write.h"
#include "xrkit/core/io.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/fs/squashfs.h"

#include "../drop_filter.h"
#include "../pair_tree.h"
#include "../page_ui_kit.h"
#include "../row_action_delegate.h"


#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QClipboard>
#include <QLineEdit>
#include <QMenu>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QHeaderView>
#include <QPushButton>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace xrkit::shell {
namespace {

namespace efs = xrkit::engine::fs;
// 路径判重使用 core::path_equals，忽略大小写和斜杠差异。
namespace core = xrkit::core;

QString utf8(const std::string& text) { return QString::fromStdString(text); }

// 包选择对话框使用家族通配符，覆盖 db、sq 和 xdb 文件，避免遗漏分卷或自定义后缀。
constexpr const char* kPackageDialogFilter = "包 (*.db* *.sq* *.xdb*);;所有文件 (*.*)";

// 两棵树共用 pair_tree.h 中的列装配和单击判据。
// 叶子点击行为不同：条目树点击主体切换勾选，包树只选中。

// 移除用于显示展开箭头的占位子项；添加真实子项前必须先移除它。
void drop_placeholder(QTreeWidgetItem* item) {
    if (item == nullptr) return;
    if (item->childCount() == 1 && item->child(0)->data(0, Qt::UserRole).toString().isEmpty()) {
        item->removeChild(item->child(0));
    }
}

// 包列表折叠为文件树：锚点为所有源路径的公共祖先目录。
// 同一层目录在前、文件在后，各自按名称不区分大小写排序。
struct PkgTreeNode {
    QString name;           // 单段名字（不加尾斜杠，画的时候按 `is_dir` 补）
    int source_index = -1;  // ≥0 ⇒ 源节点（对应 `sources_` 下标）；-1 ⇒ **纯分组节点**
    bool is_dir = false;
    std::vector<PkgTreeNode> children;
};

QString pkg_parent_dir(const QString& path) {
    // 所有源都是文件，取所在目录参与公共祖先计算。
    return QFileInfo(path).absolutePath();
}

QString pkg_common_ancestor(const QStringList& dirs) {
    if (dirs.isEmpty()) return QString();
    const QStringList first =
        QDir::fromNativeSeparators(dirs.front()).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    int keep = first.size();
    for (int i = 1; i < dirs.size(); ++i) {
        const QStringList parts =
            QDir::fromNativeSeparators(dirs[i]).split(QLatin1Char('/'), Qt::SkipEmptyParts);
        int n = 0;
        while (n < keep && n < parts.size() &&
               first[n].compare(parts[n], Qt::CaseInsensitive) == 0) {
            ++n;
        }
        keep = n;
    }
    return first.mid(0, keep).join(QLatin1Char('/'));
}

void pkg_sort_nodes(std::vector<PkgTreeNode>& nodes) {
    std::sort(nodes.begin(), nodes.end(), [](const PkgTreeNode& a, const PkgTreeNode& b) {
        if (a.is_dir != b.is_dir) return a.is_dir;   // 目录排在文件前
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    for (PkgTreeNode& node : nodes) pkg_sort_nodes(node.children);
}

std::vector<PkgTreeNode> pkg_build_nodes(const QStringList& paths) {
    QStringList parents;
    for (const QString& path : paths) parents << pkg_parent_dir(path);
    const QString anchor = pkg_common_ancestor(parents);
    // 所有源都直接在锚点目录下时，锚点本身不显示。
    // 有源位于子目录时，锚点作为分组节点显示。
    bool all_direct = true;
    for (const QString& parent : parents) {
        if (!anchor.isEmpty() && parent.compare(anchor, Qt::CaseInsensitive) != 0) {
            all_direct = false;
            break;
        }
    }
    // 基准目录：**都在同一层** ⇒ 以公共目录为基准 ⇒ 文件直接作根（不画那个目录）；
    // 否则 ⇒ 以公共目录的**父目录**为基准 ⇒ 公共目录自己成为根节点（分组）。
    const QString base =
        all_direct ? anchor : QFileInfo(anchor).absolutePath();
    std::vector<PkgTreeNode> roots;
    for (int i = 0; i < paths.size(); ++i) {
        QString rel = base.isEmpty()
                          ? QFileInfo(paths[i]).fileName()
                          : QDir(base).relativeFilePath(QDir::fromNativeSeparators(paths[i]));
        if (rel.isEmpty() || rel.startsWith(QStringLiteral(".."))) {
            rel = QFileInfo(paths[i]).fileName();   // 跨盘等退化情形：至少给它一个名字
        }
        const QStringList segments = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (segments.isEmpty()) continue;
        std::vector<PkgTreeNode>* level = &roots;
        for (int s = 0; s < segments.size(); ++s) {
            auto it = std::find_if(level->begin(), level->end(), [&](const PkgTreeNode& node) {
                return node.name.compare(segments[s], Qt::CaseInsensitive) == 0;
            });
            if (it == level->end()) {
                PkgTreeNode node;
                node.name = segments[s];
                level->push_back(node);
                it = level->end() - 1;
            }
            if (s + 1 == segments.size()) {
                it->source_index = i;
                it->is_dir = QFileInfo(paths[i]).isDir();   // 目录型源：不显大小、名字带 '/'
            } else {
                it->is_dir = true;                          // 中间段 ⇒ 目录
            }
            level = &it->children;
        }
    }
    pkg_sort_nodes(roots);
    return roots;
}

// 遍历包列表树里的**源节点**（纯分组节点跳过）——"找源"一律读 `data(0, Qt::UserRole)` 的
// **`sources_` 下标**，**不许再按行号**（行号＝源下标这个巧合已经被树结构打破）。
void pkg_for_each_source(QTreeWidget* list,
                         const std::function<void(QTreeWidgetItem*, int)>& fn) {
    if (list == nullptr) return;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        const int index = item->data(0, Qt::UserRole).toInt();
        if (index >= 0) fn(item, index);
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    for (int i = 0; i < list->topLevelItemCount(); ++i) walk(list->topLevelItem(i));
}

}  // namespace

bool FsPage::gate_source(QString& path, QString* error_out) {
    last_gate_error_.clear();
    if (registry_ == nullptr) return true;  // 没有注册表时不做解密检查
    const std::string in = path.toUtf8().toStdString();
    const plugin::DecryptGateResult result =
        plugin::gate_db_path(*registry_, in, decrypt_dir_.toUtf8().toStdString());
    if (!result.ok) {
        last_gate_error_ = QString::fromStdString(result.error);
        if (error_out != nullptr) *error_out = last_gate_error_;
        return false;
    }
    if (result.used_plugin) {
        // 解开了：换成解密产物，并在日志里说清"这一份是插件解出来的"
        path = QString::fromStdString(result.path);
        log_message(xrkit::shell::tr_zh("已用插件解密器解开：%1").arg(path));
    }
    return true;
}

bool FsPage::add_loose_dir(const QString& dir, QString* error) {
    std::string err;
    // 读取结构化标志区分截断和读取失败：截断仍加载并警告，读取失败则拒绝。
    engine::fs::LooseInfo loose_info;
    const auto entries = engine::fs::loose_entries(dir.toUtf8().toStdString(), err, &loose_info);
    if (!err.empty()) {
        // 目录不存在或无法读取时返回失败，不添加空源
        if (error != nullptr) *error = QString::fromStdString(err);
        log_message(xrkit::shell::tr_zh("散装层拒绝加载：%1").arg(QString::fromStdString(err)));
        return false;
    }
    if (loose_info.truncated) {
        // 截断不是失败，仍加载并记录警告
        log_message(xrkit::shell::tr_zh("散装层条目表被截断（仍加载）：%1")
                        .arg(QString::fromStdString(loose_info.truncated_reason)));
    }
    QString gated = dir;
    QString gate_error;
    if (!gate_source(gated, &gate_error)) {
        if (error != nullptr) *error = gate_error;
        log_message(xrkit::shell::tr_zh("散装层被解密闸门拒绝：%1").arg(gate_error));
        return false;
    }
    add_source(gated, entries);
    log_message(xrkit::shell::tr_zh("散装层已并入：%1（%2 个条目）")
                    .arg(gated)
                    .arg(static_cast<int>(entries.size())));
    return true;
}

void FsPage::log_message(const QString& text) {
    // 页面通过回调将日志转发给宿主。
    log_to_host(text);
}

FsPage::FsPage(QWidget* parent) : PageBase(QStringLiteral("fs"), xrkit::shell::tr_zh("文件系统"), parent) {
    // 解密产物目录使用引擎的统一口径，避免外壳与引擎目录不一致导致二次解密。
    decrypt_dir_ = QString::fromStdString(plugin::decrypt_output_dir());
    QDir().mkpath(decrypt_dir_);
    // 页面布局：包列表和条目列表各自带工具行，顶部放置格式与解包输出目录。
    // 包列表直接接收拖放，不额外创建 drop_zone 控件。
    // 包列表和条目树使用同一个 QTreeWidget 配置。
    package_list_ = new QTreeWidget;
    package_list_->setObjectName(QStringLiteral("fs_package_list"));
    package_list_->setColumnCount(3);
    package_list_->setHeaderLabels({xrkit::shell::tr_zh("包"), xrkit::shell::tr_zh("大小"), QString()});
    // 两棵树共用 apply_pair_tree_spec，名称列占满剩余宽度。
    apply_pair_tree_spec(package_list_, PairTreeSpec{
                                            {xrkit::shell::tr_zh("包"), xrkit::shell::tr_zh("大小"), QString()},
                                            {300, 90, 48},
                                            120,
                                            true});
    // 行尾移除按钮由共用委托绘制，源下标来自第 0 列 UserRole。
    // 移除操作排队到下一次事件循环，避免在 editorEvent 中重建包树。
    package_list_->setItemDelegateForColumn(
        2, new RowActionDelegate(
               2, "\u2715",
               [](const QModelIndex& index) {
                   if (!index.isValid()) return false;
                   return index.sibling(index.row(), 0).data(Qt::UserRole).toInt() >= 0;
               },
               [this](const QModelIndex& index) {
                   if (!index.isValid()) return;
                   const int source_index =
                       index.sibling(index.row(), 0).data(Qt::UserRole).toInt();
                   if (source_index < 0) return;
                   QMetaObject::invokeMethod(
                       this, [this, source_index] { remove_source_at(source_index); },
                       Qt::QueuedConnection);
               }));
    // 与条目树相同，单击节点主体时展开或折叠
    QObject::connect(package_list_, &QTreeWidget::itemClicked, this,
                     [this](QTreeWidgetItem* item, int) { on_package_item_clicked(item); });

    // ── 中：格式下拉（6.13：取值 = 内部键）+ 条目列表（虚拟化）
    format_combo_ = new QComboBox;
    format_combo_->setObjectName(QStringLiteral("fs_format_combo"));
    fill_format_combo();
    // 格式说明标签：auto 显示自动检测，其余显示格式名。
    format_hint_ = new QLabel;
    format_hint_->setObjectName(QStringLiteral("fs_format_hint"));
    QObject::connect(format_combo_, &QComboBox::currentIndexChanged, this,
                     [this](int) { format_hint_->setText(format_hint_text()); });
    format_hint_->setText(format_hint_text());

    // 条目树三列：名称、大小和来源；子节点在展开时懒建。
    // 与包列表共用装配函数，名称列占满剩余宽度。
    entry_tree_ = new QTreeWidget;
    entry_tree_->setObjectName(QStringLiteral("fs_entry_tree"));
    apply_pair_tree_spec(entry_tree_, PairTreeSpec{
                                         {xrkit::shell::tr_zh("包内条目"), xrkit::shell::tr_zh("大小"),
                                          xrkit::shell::tr_zh("来源")},
                                         {340, 110, 220},
                                         160,
                                         false});
    // 勾选/展开都回灌模型（见 on_entry_item_changed / populate_entry_children）
    QObject::connect(entry_tree_, &QTreeWidget::itemChanged, this,
                     [this](QTreeWidgetItem* item, int) { on_entry_item_changed(item); });
    QObject::connect(entry_tree_, &QTreeWidget::itemExpanded, this,
                     [this](QTreeWidgetItem* item) { populate_entry_children(item); });
    // 文件夹单击展开或折叠，文件点击条目主体切换勾选。
    QObject::connect(entry_tree_, &QTreeWidget::itemClicked, this,
                     [this](QTreeWidgetItem* item, int) { on_entry_item_clicked(item); });

    // 卡片内不放空状态说明，页面分为解包和封包两个标签。
    tabs_ = new QTabWidget;
    tabs_->setObjectName(QStringLiteral("fs_tabs"));
    auto* unpack_page = new QWidget;
    unpack_page->setObjectName(QStringLiteral("fs_unpack_page"));
    unpack_layout_ = new QVBoxLayout(unpack_page);
    unpack_layout_->setContentsMargins(0, 0, 0, 0);
    auto* pack_page = new QWidget;
    pack_page->setObjectName(QStringLiteral("fs_pack_page"));
    pack_page_layout_ = new QVBoxLayout(pack_page);
    pack_page_layout_->setContentsMargins(0, 0, 0, 0);
    tabs_->addTab(unpack_page, xrkit::shell::tr_zh("解包"));
    tabs_->addTab(pack_page, xrkit::shell::tr_zh("封包"));
    // 顶部页级行：格式选择和解包输出目录。
    auto* row_holder = new QWidget;
    auto* row = new QHBoxLayout(row_holder);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(new QLabel(xrkit::shell::tr_zh("打包/解包格式：")), 0);
    row->addWidget(format_combo_, 0);
    row->addWidget(format_hint_, 0);   // 格式说明
    row->addSpacing(xrkit::core::px(12));
    row->addWidget(new QLabel(xrkit::shell::tr_zh("解包到：")), 0);
    out_edit_ = new QLineEdit;
    out_edit_->setObjectName(QStringLiteral("fs_output_dir"));
    // 输入框不接收拖放，由整行区域处理。
    out_edit_->setPlaceholderText(xrkit::shell::tr_zh("输出目录（留空＝与包同目录）"));
    row->addWidget(out_edit_, 1);
    auto* browse_out = new QPushButton(xrkit::shell::tr_zh("选择…"));
    browse_out->setObjectName(QStringLiteral("fs_browse_output"));
    row->addWidget(browse_out, 0);
    open_out_button_ = new QPushButton(xrkit::shell::tr_zh("打开"));
    open_out_button_->setObjectName(QStringLiteral("fs_open_output"));
    row->addWidget(open_out_button_, 0);
    // 整行作为拖放区域，拖入路径填入解包输出目录。
    drop_zones_.attach_row(row_holder, this);
    unpack_layout_->addWidget(row_holder);
    // 「加包」**不在这条页级行上**：它服务的是包列表 ⇒ 归包列表工具行（见下）。

    // 包列表和条目树各自组成面板，工具行与其列表位于同一容器。
    package_pane_ = new ui::ResultPane;
    package_pane_->setObjectName(QStringLiteral("fs_package_pane"));

    entry_pane_ = new ui::ResultPane;
    entry_pane_->setObjectName(QStringLiteral("fs_entry_pane"));

    // 包列表工具行：加包、全选、加载选中、取消加载和清空。
    package_bar_ = new QWidget;
    package_bar_->setObjectName(QStringLiteral("fs_package_bar"));
    {
        auto* bar = new QHBoxLayout(package_bar_);
        bar->setContentsMargins(0, 0, 0, 0);
        bar->setSpacing(xrkit::core::px(6));
        add_button_ = new QPushButton(xrkit::shell::tr_zh("加包"));
        add_button_->setObjectName(QStringLiteral("fs_add_package"));
        bar->addWidget(add_button_, 0);
        // 全选按钮只选中包，不改变勾选状态
        select_all_button_ = new QPushButton(xrkit::shell::tr_zh("全选"));
        select_all_button_->setObjectName(QStringLiteral("fs_select_all_packages"));
        bar->addWidget(select_all_button_, 0);
        auto* load_sel = new QPushButton(xrkit::shell::tr_zh("加载选中"));
        load_sel->setObjectName(QStringLiteral("fs_load_selected"));
        bar->addWidget(load_sel, 0);
        QObject::connect(load_sel, &QPushButton::clicked, this, [this] { load_selected(); });
        auto* unload_sel = new QPushButton(xrkit::shell::tr_zh("取消加载"));
        unload_sel->setObjectName(QStringLiteral("fs_unload_selected"));
        bar->addWidget(unload_sel, 0);
        QObject::connect(unload_sel, &QPushButton::clicked, this, [this] { unload_selected(); });
        clear_button_ = new QPushButton(xrkit::shell::tr_zh("清空"));
        clear_button_->setObjectName(QStringLiteral("fs_clear_packages"));
        bar->addWidget(clear_button_, 0);
        bar->addStretch(1);
        package_count_label_ = new QLabel;
        package_count_label_->setObjectName(QStringLiteral("fs_package_count"));
        bar->addWidget(package_count_label_, 0);
    }
    package_pane_->add_header(package_bar_, 0);
    package_pane_->add_content(package_list_, 1);
    // 工具行固定高度，避免列表隐藏时布局把剩余空间分配给它。
    package_bar_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

    // 条目工具行：全选、全不选、搜索和计数
    entry_bar_ = new QWidget;
    entry_bar_->setObjectName(QStringLiteral("fs_entry_bar"));
    {
        auto* bar = new QHBoxLayout(entry_bar_);
        bar->setContentsMargins(0, 0, 0, 0);
        bar->setSpacing(xrkit::core::px(6));
        check_all_button_ = new QPushButton(xrkit::shell::tr_zh("包内全选"));
        check_all_button_->setObjectName(QStringLiteral("fs_check_all_files"));
        bar->addWidget(check_all_button_, 0);
        check_none_button_ = new QPushButton(xrkit::shell::tr_zh("包内全不选"));
        check_none_button_->setObjectName(QStringLiteral("fs_check_no_files"));
        bar->addWidget(check_none_button_, 0);
        bar->addWidget(new QLabel(xrkit::shell::tr_zh("搜索")), 0);
        search_edit_ = new QLineEdit;
        search_edit_->setObjectName(QStringLiteral("fs_search"));
        search_edit_->setPlaceholderText(xrkit::shell::tr_zh("按路径过滤（边打边筛）"));
        bar->addWidget(search_edit_, 1);
        entry_count_label_ = new QLabel;
        entry_count_label_->setObjectName(QStringLiteral("fs_entry_count"));
        bar->addWidget(entry_count_label_, 0);
    }
    entry_pane_->add_header(entry_bar_, 0);
    entry_pane_->add_content(entry_tree_, 1);
    entry_bar_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);   // 工具行固定高度

    // 包列表在左、条目树在右，两者放入水平分隔条。
    split_list_tree_ = new QSplitter(Qt::Horizontal);
    split_list_tree_->setObjectName(QStringLiteral("fs_split_list_tree"));
    split_list_tree_->setChildrenCollapsible(false);
    split_list_tree_->addWidget(package_pane_);
    split_list_tree_->addWidget(entry_pane_);
    split_list_tree_->setSizes({xrkit::core::px(340), xrkit::core::px(900)});
    unpack_layout_->addWidget(split_list_tree_, 1);

    // 封包面板：格式、输出、文件操作和待打包列表。
    {
    body_layout()->addWidget(tabs_, 1);   // 标签区占据下方工作区

        auto* pack_row_holder = new QWidget;
        auto* row = new QHBoxLayout(pack_row_holder);
        row->setContentsMargins(0, 0, 0, 0);
        row->addWidget(new QLabel(xrkit::shell::tr_zh("封包格式：")), 0);
        pack_format_combo_ = new QComboBox;
        pack_format_combo_->setObjectName(QStringLiteral("fs_pack_format"));
        for (const efs::FsFormatItem& item : efs::fs_formats()) {
            // 封包格式排除 auto，仅显示可写格式。
            if (item.is_auto) continue;
            pack_format_combo_->addItem(utf8(item.label), utf8(item.key));
        }
        row->addWidget(pack_format_combo_, 0);
        row->addWidget(new QLabel(xrkit::shell::tr_zh("封包输出：")), 0);
        pack_out_edit_ = new QLineEdit;
        pack_out_edit_->setObjectName(QStringLiteral("fs_pack_out"));
        pack_out_edit_->setPlaceholderText(xrkit::shell::tr_zh("输出文件（留空＝弹保存框）"));
        row->addWidget(pack_out_edit_, 1);
        auto* browse_pack = new QPushButton(xrkit::shell::tr_zh("选择…"));
        browse_pack->setObjectName(QStringLiteral("fs_pack_browse"));
        row->addWidget(browse_pack, 0);
        pack_button_ = new QPushButton(xrkit::shell::tr_zh("封包"));
        pack_button_->setObjectName(QStringLiteral("fs_pack"));
        row->addWidget(pack_button_, 0);
        // 整行作为拖放区域，拖入路径填入封包输出
        drop_zones_.attach_row(pack_row_holder, this);
        pack_page_layout_->addWidget(pack_row_holder);

        auto* bar = new QHBoxLayout;
        auto* add_files = new QPushButton(xrkit::shell::tr_zh("＋文件"));
        add_files->setObjectName(QStringLiteral("fs_pack_add_files"));
        bar->addWidget(add_files, 0);
        auto* add_dir = new QPushButton(xrkit::shell::tr_zh("＋目录"));
        add_dir->setObjectName(QStringLiteral("fs_pack_add_dir"));
        bar->addWidget(add_dir, 0);
        auto* rm = new QPushButton(xrkit::shell::tr_zh("移除"));
        rm->setObjectName(QStringLiteral("fs_pack_remove"));
        bar->addWidget(rm, 0);
        auto* clr = new QPushButton(xrkit::shell::tr_zh("清空"));
        clr->setObjectName(QStringLiteral("fs_pack_clear"));
        bar->addWidget(clr, 0);
        bar->addStretch(1);
        pack_count_label_ = new QLabel;
        pack_count_label_->setObjectName(QStringLiteral("fs_pack_count"));
        bar->addWidget(pack_count_label_, 0);
        pack_page_layout_->addLayout(bar);

        pack_list_ = new QListWidget;
        pack_list_->setObjectName(QStringLiteral("fs_pack_list"));
        pack_list_->setSelectionMode(QAbstractItemView::ExtendedSelection);
        pack_list_->setMinimumHeight(xrkit::core::px(90));
        pack_page_layout_->addWidget(pack_list_, 1);

        QObject::connect(add_files, &QPushButton::clicked, this, [this] {
            // 起点依次为当前值、唯一输入目录和工具所在目录
            const QStringList picked = QFileDialog::getOpenFileNames(
                this, xrkit::shell::tr_zh("选择要打进去的文件"),
                resolve_dialog_start(pack_add_files_dialog_start()),
                xrkit::shell::tr_zh("所有文件 (*.*)"));
            if (!picked.isEmpty()) add_pack_files(picked);
        });
        QObject::connect(add_dir, &QPushButton::clicked, this, [this] {
            const QString dir = QFileDialog::getExistingDirectory(
                this, xrkit::shell::tr_zh("选择要打进去的目录（递归，自动排除包文件）"),
                resolve_dialog_start(pack_add_files_dialog_start()));
            if (!dir.isEmpty()) add_pack_dir(dir);
        });
        QObject::connect(rm, &QPushButton::clicked, this, [this] { remove_pack_selected(); });
        QObject::connect(clr, &QPushButton::clicked, this, [this] { clear_pack(); });
        QObject::connect(browse_pack, &QPushButton::clicked, this, [this] {
            // 显式选择封包输出文件并回填
            const QString picked = QFileDialog::getSaveFileName(
                this, xrkit::shell::tr_zh("封包输出文件"),
                resolve_dialog_start(pack_output_dialog_start()),
                xrkit::shell::tr_zh("包 (*.db *.sqfs);;所有文件 (*.*)"));
            if (!picked.isEmpty()) pack_out_edit_->setText(QDir::toNativeSeparators(picked));
        });
        QObject::connect(pack_button_, &QPushButton::clicked, this, [this] { start_pack(); });
    }

    // 解包和封包在后台线程执行，本页任务壳不创建取消按钮。
    // 封包是原子写，解包也无法在单包中途安全停止；其它页面的取消保持原样。
    task_ = new TaskShell(this, TaskShell::CancelButton::No);
    task_->set_idle_status(xrkit::shell::tr_zh("就绪"));
    task_->set_message_handler([this](const QString& text) { log_message(text); });
    footer_layout()->addWidget(task_->panel(), 0);
    add_action_status(task_->status_label());

    QObject::connect(add_button_, &QPushButton::clicked, this, [this] {
        // 加包按钮提供选包文件和选文件夹两种模式。
        QMenu menu(this);
        QAction* pick_files = menu.addAction(xrkit::shell::tr_zh("选包文件…"));
        QAction* pick_dir = menu.addAction(xrkit::shell::tr_zh("选文件夹…"));
        QAction* chosen = menu.exec(add_button_->mapToGlobal(QPoint(0, add_button_->height())));
        if (chosen == nullptr) return;
        if (chosen == pick_dir) {
            const QString dir = QFileDialog::getExistingDirectory(
                this, xrkit::shell::tr_zh("选择要加载的文件夹"),
                resolve_dialog_start(load_package_dialog_start()));
            if (!dir.isEmpty()) add_paths({dir});   // 目录 ⇒ 散装层 + 递归找包并加载
            return;
        }
        const QStringList picked = QFileDialog::getOpenFileNames(
            this, xrkit::shell::tr_zh("选择要加载的包（可多选）"),
            resolve_dialog_start(load_package_dialog_start()),
            QString::fromUtf8(kPackageDialogFilter));
        if (!picked.isEmpty()) add_paths(picked);
    });
    QObject::connect(browse_out, &QPushButton::clicked, this, [this] {
        // 起点优先使用来源包所在目录，否则使用工具所在目录。
        const QString picked = QFileDialog::getExistingDirectory(
            this, xrkit::shell::tr_zh("选择解包输出目录"),
            resolve_dialog_start(unpack_output_dialog_start()));
        if (!picked.isEmpty()) out_edit_->setText(QDir::toNativeSeparators(picked));
    });
    QObject::connect(open_out_button_, &QPushButton::clicked, this, [this] {
        const QString dir = resolve_output_dir();
        if (!dir.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });
    // 拖放挂在既有控件上（包列表和卡片空白处）
    drop_filter_ = new FileDropFilter([this](const QStringList& paths) { add_paths(paths); }, this);
    drop_filter_->attach(package_list_);
    drop_filter_->attach(card());

    // 操作栏贴底且不进入视口，包含两个解包入口
    unpack_checked_button_ = add_action(xrkit::shell::tr_zh("解包选中"));
    unpack_checked_button_->setObjectName(QStringLiteral("fs_unpack_checked"));
    unpack_all_button_ = add_action(xrkit::shell::tr_zh("批量解包"));
    unpack_all_button_->setObjectName(QStringLiteral("fs_unpack_all"));

    // 勾选包会加载它，并勾选该包的所有条目
    QObject::connect(package_list_, &QTreeWidget::itemChanged, this,
                     [this](QTreeWidgetItem* item, int) { on_package_item_changed(item); });
    QObject::connect(select_all_button_, &QPushButton::clicked, this, [this] {
        // 全选只改变选中状态，不改变勾选状态。
        std::vector<std::string> visible;
        for (const Source& source : sources_) visible.push_back(source.key);
        selection_.select_all(visible);
        // 只选中源节点，分组节点不选中
        pkg_for_each_source(package_list_, [](QTreeWidgetItem* item, int) { item->setSelected(true); });
        refresh_counts();
    });
    QObject::connect(check_all_button_, &QPushButton::clicked, this, [this] { check_all(true); });
    QObject::connect(check_none_button_, &QPushButton::clicked, this, [this] { check_all(false); });
    QObject::connect(clear_button_, &QPushButton::clicked, this, [this] { clear_all(); });
    // 搜索输入时即时筛选
    QObject::connect(search_edit_, &QLineEdit::textChanged, this, [this] { refresh_rows(); });
    // 两个解包入口共用 extract_to
    QObject::connect(unpack_checked_button_, &QPushButton::clicked, this, [this] {
        start_unpack(true);
    });
    QObject::connect(unpack_all_button_, &QPushButton::clicked, this, [this] {
        start_unpack(false);
    });

    // 两个列表各自提供右键菜单，复用按钮的底层入口。
    package_list_->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(package_list_, &QWidget::customContextMenuRequested, this,
                     [this](const QPoint& pos) {
                         QMenu menu(this);
                         // 记录真右键路径弹出的菜单
                         last_package_context_menu_ = &menu;
                         QAction* act_load = menu.addAction(xrkit::shell::tr_zh("加载选中"));
                         QAction* act_unload = menu.addAction(xrkit::shell::tr_zh("取消加载"));
                         menu.addSeparator();
                         QAction* act_select_all = menu.addAction(xrkit::shell::tr_zh("全选"));
                         menu.addSeparator();
                         QAction* act_remove = menu.addAction(xrkit::shell::tr_zh("移除选中"));
                         QAction* act_clear = menu.addAction(xrkit::shell::tr_zh("清空"));
                         // 插件右键命令追加在原有项之后，context 每次弹菜单时重新计算
                         append_plugin_context_items(&menu, plugin_context());
                         QAction* chosen =
                             menu.exec(package_list_->viewport()->mapToGlobal(pos));
                         last_package_context_menu_ = nullptr;
                         if (chosen == nullptr) return;
                         if (chosen == act_load) load_selected();
                         else if (chosen == act_unload) unload_selected();
                         else if (chosen == act_select_all) select_all_button_->click();
                         else if (chosen == act_remove) remove_selected();
                         else if (chosen == act_clear) clear_all();
                     });
    entry_tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(entry_tree_, &QWidget::customContextMenuRequested, this,
                     [this](const QPoint& pos) {
                         QMenu menu(this);
                         QAction* act_expand = menu.addAction(xrkit::shell::tr_zh("展开一级"));
                         QAction* act_collapse = menu.addAction(xrkit::shell::tr_zh("折叠全部"));
                         menu.addSeparator();
                         QAction* act_check = menu.addAction(xrkit::shell::tr_zh("勾选选中"));
                         QAction* act_uncheck = menu.addAction(xrkit::shell::tr_zh("取消勾选选中"));
                         menu.addSeparator();
                         QAction* act_copy = menu.addAction(xrkit::shell::tr_zh("复制路径"));
                         QAction* chosen = menu.exec(entry_tree_->viewport()->mapToGlobal(pos));
                         if (chosen == nullptr) return;
                         if (chosen == act_expand || chosen == act_collapse) {
                             // 懒建树只展开顶层一级，避免一次性创建整棵树
                             const bool expand = (chosen == act_expand);
                             for (int i = 0; i < entry_tree_->topLevelItemCount(); ++i) {
                                 entry_tree_->topLevelItem(i)->setExpanded(expand);
                             }
                             return;
                         }
                         if (chosen == act_check || chosen == act_uncheck) {
                             // 通过 setCheckState 触发 itemChanged 并回灌模型
                             const Qt::CheckState state =
                                 (chosen == act_check) ? Qt::Checked : Qt::Unchecked;
                             for (QTreeWidgetItem* item : entry_tree_->selectedItems()) {
                                 if (item->flags().testFlag(Qt::ItemIsUserCheckable)) {
                                     item->setCheckState(0, state);
                                 }
                             }
                             return;
                         }
                         if (chosen == act_copy) {
                             QStringList paths;
                             for (QTreeWidgetItem* item : entry_tree_->selectedItems()) {
                                 if (!item->toolTip(0).isEmpty()) paths << item->toolTip(0);
                             }
                             if (!paths.isEmpty()) {
                                 QGuiApplication::clipboard()->setText(
                                     paths.join(QLatin1Char('\n')));
                             }
                         }
                     });

    refresh_rows();
}

QString FsPage::package_dialog_filter() { return QString::fromUtf8(kPackageDialogFilter); }

// 右键菜单的插件 context：loaded 表示是否有已加载的包，使用字符串 "1"/"0"。
plugin::Context FsPage::plugin_context() const {
    plugin::Context context;
    context["loaded"] = std::string(loaded_source_count() > 0 ? "1" : "0");
    return context;
}

void FsPage::fill_format_combo() {
    format_combo_->clear();
    for (const efs::FsFormatItem& item : efs::fs_formats()) {
        // 显示名和内部键分开保存；第一个格式为 auto。
        format_combo_->addItem(utf8(item.label), utf8(item.key));
    }
}

QString FsPage::format_hint_text() const {
    // auto 显示自动检测，其余显示格式名。
    if (format_combo_ == nullptr) return QString();
    const std::string key = format_combo_->currentData().toString().toStdString();
    if (efs::format_key_is_auto(key)) {
        return xrkit::shell::tr_zh("自动检测（不给格式：按包自洽判定；歧义时显式拒绝）");
    }
    return format_combo_->currentText();
}

std::string FsPage::current_format_key() const {
    return format_combo_->currentData().toString().toUtf8().toStdString();
}

void FsPage::add_source(const QString& source_in,
                        const std::vector<efs::EntryInfo>& entries) {
    // 加载前先经过插件解密器，拒绝时不加载并显示原因。
    QString gated = source_in;
    QString gate_error;
    if (!gate_source(gated, &gate_error)) {
        log_message(xrkit::shell::tr_zh("拒绝加载（需要解密插件）：%1").arg(gate_error));
        return;
    }
    push_source(gated, entries);
}

void FsPage::push_source(const QString& source,
                         const std::vector<efs::EntryInfo>& entries) {
    // 路径闸门已由调用方处理，这里只更新模型和界面。
    // 判重使用整条归一化路径，同路径时刷新已有来源。
    // 两条分支最后统一调用一次 apply_load_order。
    //   判据可以写成"**恰好一次**"，那才是真的锁。
    bool replaced = false;
    for (size_t i = 0; i < sources_.size(); ++i) {
        if (!core::path_equals(sources_[i].path.toUtf8().toStdString(),
                               source.toUtf8().toStdString())) {
            continue;
        }
        sources_[i].loaded = true;
        if (i < entries_.size()) entries_[i] = entries;
        replaced = true;
        break;
    }
    if (!replaced) {
        Source record;
        record.path = source;
        record.key = source.toUtf8().toStdString();
        record.loaded = true;  // 加包、拖放和散装层进来的源直接标记为已加载
        sources_.push_back(record);
        entries_.push_back(entries);
    }
    apply_load_order();        // 加包路径同样按 basename 升序排列
    rebuild_package_list();
    rebuild_tree();
}

// 加载顺序只由源 basename 决定，所有添加源的路径都调用此函数。
// sources_ 与 entries_ 必须按相同下标成对移动。
void FsPage::apply_load_order() {
    if (sources_.size() < 2) return;
    std::vector<std::string> keys;
    keys.reserve(sources_.size());
    for (const Source& source : sources_) keys.push_back(source.key);
    const std::vector<size_t> order = efs::sort_sources_by_basename(keys);
    if (order.size() != sources_.size()) return;   // 排序结果不匹配时不修改数据
    std::vector<Source> sorted_sources;
    std::vector<std::vector<efs::EntryInfo>> sorted_entries;
    sorted_sources.reserve(sources_.size());
    sorted_entries.reserve(entries_.size());
    for (size_t index : order) {
        if (index >= sources_.size() || index >= entries_.size()) return;
        sorted_sources.push_back(sources_[index]);
        sorted_entries.push_back(entries_[index]);
    }
    sources_.swap(sorted_sources);
    entries_.swap(sorted_entries);
}

int FsPage::add_paths(const QStringList& paths) {
    int loaded = 0;
    load_errors_.clear();
    for (const QString& raw : paths) {
        // 先经过插件解密闸门，拒绝时不加载并记录原因
        QString gated = raw;
        QString gate_error;
        if (!gate_source(gated, &gate_error)) {
            const QString why = xrkit::shell::tr_zh("拒绝加载（需要解密插件）：%1 —— %2")
                                    .arg(raw, gate_error);
            log_message(why);
            load_errors_ << why;
            continue;
        }
        // 右栏只显示已加载包的内容，目录本身不成为源。
        // 目录中的包加入列表并按用户操作加载。
        if (QFileInfo(gated).isDir()) {
            const int scanned = scan_dir(gated);
            // 目录中的包全部加载，右栏显示产物预览。
            if (scanned > 0) {
                int loaded_now = 0;
                const QString prefix = QDir::fromNativeSeparators(gated) + QLatin1Char('/');
                for (size_t i = 0; i < sources_.size(); ++i) {
                    if (sources_[i].loaded) continue;
                    const QString candidate = QDir::fromNativeSeparators(sources_[i].path);
                    if (!candidate.startsWith(prefix, Qt::CaseInsensitive)) continue;
                    if (load_one_source(static_cast<int>(i), nullptr)) ++loaded_now;
                }
                if (loaded_now > 0) rebuild_tree();   // 新加载的内容进入右栏预览
                // 返回值计入本次调用加载的源数量
                loaded += loaded_now;
                log_message(xrkit::shell::tr_zh("目录里的 %1 个包已加载（右栏＝产物预览，可选择性解包）")
                                .arg(loaded_now));
            } else {
                const QString why = xrkit::shell::tr_zh("这个目录里没有认得出的包：%1").arg(raw);
                log_message(why);
                load_errors_ << why;
            }
            refresh_package_checks();
            refresh_counts();
            continue;   // 目录本身不成为源
        }
        // 文件作为包加载，格式由 magic 或自洽判定，歧义时使用下拉选择。
        // 判重使用 core::path_equals，忽略斜杠和路径写法差异。
        bool already_known = false;
        for (const Source& source : sources_) {
            if (core::path_equals(source.path.toUtf8().toStdString(),
                                  gated.toUtf8().toStdString())) {
                // 命中重复时**保留最初的写法**（用户第一次看到的那一行不变），只拒绝这一次。
                already_known = true;
                break;
            }
        }
        if (already_known) {
            const QString why = xrkit::shell::tr_zh("已经在列表里，未重复添加：%1").arg(gated);
            log_message(why);
            load_errors_ << why;
            continue;
        }
        std::string error;
        std::vector<efs::EntryInfo> entries;
        // 读取每包的读取方式信息
        efs::DbReadInfo read_info;
        entries = efs::package_entries(gated.toUtf8().toStdString(),
                                       efs::format_key_to_db(current_format_key()), error,
                                       registry_, &read_info);
        if (!error.empty()) {
            // 无法识别或解开的包要显示路径和原因
            const QString why = xrkit::shell::tr_zh("加载失败：%1 —— %2").arg(raw, utf8(error));
            log_message(why);
            load_errors_ << why;
            continue;
        }
        push_source(gated, entries);
        ++loaded;
        log_message(xrkit::shell::tr_zh("已加载：%1（%2 项）")
                        .arg(raw)
                        .arg(static_cast<int>(entries.size())));
        // 仅在整包读取时输出说明
        note_package_read(xrkit::shell::tr_zh("列条目"), read_info.header_bytes, read_info.used_seek,
                          read_info.whole_file_reason, raw);
    }
    return loaded;
}

bool FsPage::note_package_read(const QString& tail, uint64_t header_bytes, bool used_seek,
                               const std::string& whole_file_reason,
                               const QString& display_path) {
    // 读取方式说明的唯一出口，按 used_seek 和理由是否为空分四种情况输出。
    if (used_seek && whole_file_reason.empty()) return false;
    if (used_seek) {
        log_message(xrkit::shell::tr_zh("%1：%2 —— 未整包读（seek 解析）：%3")
                        .arg(tail, display_path, utf8(whole_file_reason)));
        return true;
    }
    const double mb = static_cast<double>(header_bytes) / (1024.0 * 1024.0);
    const QString size_text = mb >= 1.0 ? QStringLiteral("%1 MB").arg(mb, 0, 'f', 1)
                                        : QStringLiteral("%1 KB")
                                              .arg(static_cast<double>(header_bytes) / 1024.0, 0,
                                                   'f', 1);
    const QString why = whole_file_reason.empty()
                            ? xrkit::shell::tr_zh("（没有给出理由 —— 这本身就该修：见 db.cpp 的退回点）")
                            : utf8(whole_file_reason);
    log_message(xrkit::shell::tr_zh("%1：%2 —— 整包读 %3 字节（%4）：%5")
                    .arg(tail, display_path)
                    .arg(QString::number(header_bytes), size_text, why));
    return true;
}

QString FsPage::source_at(int index) const {
    if (index < 0 || index >= static_cast<int>(sources_.size())) return QString();
    return sources_[static_cast<size_t>(index)].path;
}

void FsPage::check_all(bool checked) {
    tree_.toggle_all(checked);
    // 勾选操作不重建树，保持展开状态、item 指针和滚动位置不变。
    // 只重算目录三态模型并就地更新勾选状态。
    rebuild_dir_states();
    sync_entry_states();
    // 右栏勾选变化后同步刷新左栏包节点的三态
    refresh_package_checks();
    refresh_counts();
}

bool FsPage::entry_hint_visible() const {
    // 空状态提示已删除，此访问器始终返回 false，供自检做反向断言。
    return false;
}

void FsPage::rebuild_tree() {
    // 按 sources_ 顺序重放已加载源，后加载的源覆盖同名条目。
    // 「取消加载/移除/清空」都走它 —— 不引入"从树里局部删节点"这种第二套逻辑。
    // 重建前按路径快照勾选状态，重放后按路径恢复。
    const std::vector<std::string> checked_before = tree_.checked_paths();
    tree_ = efs::MergeTree{};
    loaded_order_.clear();
    for (size_t i = 0; i < sources_.size(); ++i) {
        const Source& source = sources_[i];
        if (!source.loaded) continue;
        efs::MergeInput input;
        input.source = source.key;
        // 右栏显示解包产物预览，条目路径必须与实际落点一致。
        // 路径布局由引擎的 preview_entries_in_layout 统一生成。
        input.entries = efs::preview_entries_in_layout(source.key, entries_[i]);
        efs::MergeTree incoming = efs::build_tree(input);
        if (tree_.sources.empty()) {
            // build_tree 已写入这个源，不要再重复添加。
            tree_ = incoming;
        } else {
            // merge 会追加对方的 sources，序号等于当前已加载源数
            tree_.merge(incoming, static_cast<int>(tree_.sources.size()));
        }
        loaded_order_.push_back(i);   // 合并树里的第 k 个源 ←→ sources_ 的第 i 个
    }
    // 所有源重放完成后回灌勾选状态。
    const int applied = tree_.apply_checked_paths(checked_before);
    (void)applied;
    refresh_counts();
    refresh_rows();
    // 勾选状态回灌后刷新左栏包节点的三态
    refresh_package_checks();
}

QString FsPage::source_path_for_index(int source_index) const {
    if (source_index < 0 || source_index >= static_cast<int>(loaded_order_.size())) return QString();
    const size_t row = loaded_order_[static_cast<size_t>(source_index)];
    if (row >= sources_.size()) return QString();
    return sources_[row].path;
}

int FsPage::loaded_index_for_source(size_t row) const {
    for (size_t i = 0; i < loaded_order_.size(); ++i) {
        if (loaded_order_[i] == row) return static_cast<int>(i);
    }
    return -1;
}

void FsPage::refresh_counts() {
    // 包计数显示总数和已加载数量
    if (package_count_label_ != nullptr) {
        int loaded = 0;
        for (const Source& source : sources_) {
            if (source.loaded) ++loaded;
        }
        package_count_label_->setText(sources_.empty()
                                          ? QString()
                                          : xrkit::shell::tr_zh("%1 个（已加载 %2）")
                                                .arg(static_cast<int>(sources_.size()))
                                                .arg(loaded));
    }
    // 条目计数只统计当前筛选后可见的文件
    if (entry_count_label_ != nullptr) {
        int files = 0;
        for (const efs::MergeNode* node : tree_.flatten()) {
            if (node->is_dir) continue;
            // 计数与树显示使用同一判据 entry_visible
            if (!entry_visible(*node)) continue;
            ++files;
        }
        entry_count_label_->setText(files == 0 ? QString() : xrkit::shell::tr_zh("%1 文件").arg(files));
    }
}

bool FsPage::row_matches(const std::string& path) const {
    // 搜索词转为小写并统一分隔符后匹配路径
    if (search_edit_ == nullptr) return true;
    const QString query = search_edit_->text().trimmed().toLower().replace(QLatin1Char('\\'),
                                                                          QLatin1Char('/'));
    if (query.isEmpty()) return true;
    return utf8(path).toLower().contains(query);
}

QString FsPage::format_size(uint64_t size) {
    // 文件大小格式化：MB、KB 或字节
    if (size >= 1048576) return QStringLiteral("%1 MB").arg(size / 1048576.0, 0, 'f', 1);
    if (size >= 1024) return QStringLiteral("%1 KB").arg(size / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(size);
}

QString FsPage::source_label_for(const efs::MergeNode* node) const {
    if (node == nullptr || node->is_dir) return QString();
    const QString path = source_path_for_index(node->source_index);
    return path.isEmpty() ? QString() : QFileInfo(path).fileName();
}

void FsPage::rebuild_dir_states() {
    // 每个目录在模型里的 (文件数, 已勾数)：勾选后刷三态用。
    // 只算**这一份源胜出**的节点（`source_index` 已在合并时定死），与"包内全选"同口径。
    dir_states_.clear();
    for (const efs::MergeNode* node : tree_.flatten()) {
        if (node->is_dir) continue;
        const QString path = utf8(node->path);
        // 文件计入每一级祖先目录，使上层目录能显示部分勾选状态。
        int slash = path.lastIndexOf(QLatin1Char('/'));
        while (slash > 0) {
            const QString dir = path.left(slash);
            QPair<int, int>& state = dir_states_[dir];
            state.first += 1;
            if (node->checked) state.second += 1;
            slash = dir.lastIndexOf(QLatin1Char('/'));
        }
    }
}

int FsPage::entry_top_level_count() const {
    return entry_tree_ != nullptr ? entry_tree_->topLevelItemCount() : 0;
}

int FsPage::loaded_entry_count() const {
    // 已加载源的条目总数，与 CLI --dump 的 entries 计数同一口径。
    int total = 0;
    for (size_t i = 0; i < sources_.size() && i < entries_.size(); ++i) {
        if (!sources_[i].loaded) continue;
        total += static_cast<int>(entries_[i].size());
    }
    return total;
}

int FsPage::entry_built_file_count() const {
    int files = 0;
    if (entry_tree_ == nullptr) return 0;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (item == nullptr) return;
        if (item->data(0, Qt::UserRole).toString().isEmpty()) return;   // 占位子项
        // UserRole+1 保存 is_dir，false 表示文件
        if (!item->data(0, Qt::UserRole + 1).toBool()) files += 1;
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    for (int i = 0; i < entry_tree_->topLevelItemCount(); ++i) walk(entry_tree_->topLevelItem(i));
    return files;
}

QTreeWidgetItem* FsPage::find_entry_item(const QString& path) const {
    if (entry_tree_ == nullptr) return nullptr;
    QTreeWidgetItem* found = nullptr;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (item == nullptr || found != nullptr) return;
        if (item->data(0, Qt::UserRole).toString() == path) {
            found = item;
            return;
        }
        for (int i = 0; i < item->childCount(); ++i) walk(item->child(i));
    };
    for (int i = 0; i < entry_tree_->topLevelItemCount() && found == nullptr; ++i) {
        walk(entry_tree_->topLevelItem(i));
    }
    return found;
}

bool FsPage::expand_entry(const QString& path) {
    QTreeWidgetItem* item = find_entry_item(path);
    if (item == nullptr) return false;
    item->setExpanded(true);
    // 程序化展开不会触发 itemExpanded，这里显式补一次懒建。
    // populate_entry_children 可重复调用。
    populate_entry_children(item);
    return true;
}

QTreeWidgetItem* FsPage::make_entry_item(const efs::MergeNode& node) {
    auto* item = new QTreeWidgetItem;
    const QString path = utf8(node.path);
    item->setData(0, Qt::UserRole, path);
    item->setData(0, Qt::UserRole + 1, node.is_dir);
    item->setText(0, utf8(node.name) + (node.is_dir ? QStringLiteral("/") : QString()));
    item->setText(1, node.is_dir ? QString() : format_size(node.size));
    item->setText(2, source_label_for(&node));
    item->setToolTip(0, path);
    // 搜索命中项加粗显示
    if (matched_paths_.contains(path)) {
        QFont matched_font = item->font(0);
        matched_font.setBold(true);
        item->setFont(0, matched_font);
    }
    if (node.is_dir) {
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        // 目录三态由模型计算，不依赖 Qt 自动三态
        QPair<int, int> state = dir_states_.value(path, {0, 0});
        item->setCheckState(0, state.first == 0 || state.second == 0
                                   ? (state.second > 0 ? Qt::Checked : Qt::Unchecked)
                                   : (state.second == state.first ? Qt::Checked
                                                                  : Qt::PartiallyChecked));
        // 使用 childIndicatorPolicy 显示展开箭头，不插入占位子项。
        if (!node.children.empty()) {
            item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
        }
    } else {
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(0, node.checked ? Qt::Checked : Qt::Unchecked);
    }
    built_items_.insert(path, item);
    return item;
}

void FsPage::populate_entry_children(QTreeWidgetItem* item) {
    if (item == nullptr || syncing_tree_) return;
    const QString path = item->data(0, Qt::UserRole).toString();
    if (path.isEmpty()) return;
    // 使用 UserRole+9 标记判断子项是否已创建
    if (item->data(0, Qt::UserRole + 9).toInt() == 1) return;
    if (item->childCount() > 0) return;
    const efs::MergeNode* node = tree_.find(path.toUtf8().toStdString());
    if (node == nullptr) return;
    syncing_tree_ = true;
    for (const efs::MergeNode& child : node->children) {
        if (!entry_visible(child)) continue;   // 只显示搜索命中和祖先链
        item->addChild(make_entry_item(child));
    }
    item->setData(0, Qt::UserRole + 9, 1);
    syncing_tree_ = false;
}

void FsPage::sync_entry_states() {
    // 按模型刷新已创建条目的三态
    syncing_tree_ = true;
    for (auto it = built_items_.begin(); it != built_items_.end(); ++it) {
        QTreeWidgetItem* item = it.value();
        if (item == nullptr) continue;
        const bool is_dir = item->data(0, Qt::UserRole + 1).toBool();
        if (is_dir) {
            const QPair<int, int> state = dir_states_.value(it.key(), {0, 0});
            item->setCheckState(0, state.second == 0 ? Qt::Unchecked
                                                     : (state.second == state.first
                                                            ? Qt::Checked
                                                            : Qt::PartiallyChecked));
        } else {
            const efs::MergeNode* node = tree_.find(it.key().toUtf8().toStdString());
            item->setCheckState(0, node != nullptr && node->checked ? Qt::Checked
                                                                   : Qt::Unchecked);
        }
    }
    syncing_tree_ = false;
}

void FsPage::on_entry_item_clicked(QTreeWidgetItem* item) {
    if (item == nullptr || syncing_tree_) return;
    const QString path = item->data(0, Qt::UserRole).toString();
    if (path.isEmpty()) return;   // 空路径不是有效条目
    const bool is_dir = item->data(0, Qt::UserRole + 1).toBool();
    // 点击勾选框时交给 Qt 处理，两棵树共用 click_on_indicator。
    const bool on_indicator = click_on_indicator(entry_tree_, item);
    if (is_dir) {
        if (!on_indicator) item->setExpanded(!item->isExpanded());   // 单击文件夹 = 展开/折叠
        return;
    }
    if (on_indicator) return;   // 勾选框自身交给 Qt
    // 点击文件条目主体切换勾选
    item->setCheckState(0, item->checkState(0) == Qt::Checked ? Qt::Unchecked : Qt::Checked);
}

void FsPage::on_package_item_clicked(QTreeWidgetItem* item) {
    // 包树与条目树共用点击判据；点击主体时展开或切换勾选。
    if (item == nullptr) return;
    if (click_on_indicator(package_list_, item)) return;
    if (item->childCount() > 0) {
        item->setExpanded(!item->isExpanded());
        return;
    }
    item->setCheckState(0, item->checkState(0) == Qt::Checked ? Qt::Unchecked : Qt::Checked);
}

void FsPage::on_entry_item_changed(QTreeWidgetItem* item) {
    if (syncing_tree_ || item == nullptr) return;
    const QString path = item->data(0, Qt::UserRole).toString();
    if (path.isEmpty()) return;
    const bool on = item->checkState(0) != Qt::Unchecked;
    // 文件和目录都通过 toggle_dir 回灌模型，再刷新界面三态。
    tree_.toggle_dir(path.toUtf8().toStdString(), on);
    rebuild_dir_states();
    sync_entry_states();
    // 右栏勾选变化后同步刷新左栏包节点三态
    refresh_package_checks();
    refresh_counts();
}

bool FsPage::entry_visible(const efs::MergeNode& node) const {
    // filter_active_ 区分未查询与查询无命中；过滤态下空集合表示零行。
    if (!filter_active_) return true;   // 真的没查询 ⇒ 不过滤
    return filter_keep_.contains(utf8(node.path));
}

void FsPage::rebuild_filter_keep() {
    filter_keep_.clear();
    matched_paths_.clear();
    filter_active_ = false;
    if (search_edit_ == nullptr) return;
    if (search_edit_->text().trimmed().isEmpty()) return;
    filter_active_ = true;   // 有查询词时进入过滤态
    // 按条目自身名称匹配，命中项记录到 matched_paths_，祖先链加入 filter_keep_。
    for (const efs::MergeNode* node : tree_.flatten()) {
        if (!name_matches(node->name)) continue;
        matched_paths_.insert(utf8(node->path));
        QString path = utf8(node->path);
        while (!path.isEmpty()) {
            filter_keep_.insert(path);
            const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
            path = slash > 0 ? path.left(slash) : QString();
        }
    }
}

bool FsPage::name_matches(const std::string& name) const {
    if (search_edit_ == nullptr) return true;
    const QString query = search_edit_->text().trimmed().toLower();
    if (query.isEmpty()) return true;
    return utf8(name).toLower().contains(query);
}

void FsPage::refresh_rows() {
    // 重建条目树；无搜索时懒建，有搜索时一次建出匹配路径链。
    if (entry_tree_ == nullptr) return;
    syncing_tree_ = true;
    entry_tree_->clear();
    built_items_.clear();
    rebuild_dir_states();
    // 计算命中项及祖先链，再按集合建树以保留层级
    rebuild_filter_keep();
    if (!filter_active_) {
        for (const efs::MergeNode& child : tree_.root.children) {
            entry_tree_->addTopLevelItem(make_entry_item(child));
        }
    } else {
        // 过滤态下空集合表示零行，树和计数都为空。
        std::function<void(const efs::MergeNode&, QTreeWidgetItem*)> walk =
            [&](const efs::MergeNode& node, QTreeWidgetItem* parent) {
                for (const efs::MergeNode& child : node.children) {
                    if (!entry_visible(child)) continue;
                    QTreeWidgetItem* item = make_entry_item(child);
                    // 先移除懒建占位项，避免空行。
                    drop_placeholder(item);
                    if (parent == nullptr) {
                        entry_tree_->addTopLevelItem(item);
                    } else {
                        parent->addChild(item);
                    }
                    walk(child, item);
                }
            };
        walk(tree_.root, nullptr);
    }
    syncing_tree_ = false;
    // 没有条目时收起整个条目面板，高度让给包列表。
    const bool has_entries = entry_tree_->topLevelItemCount() > 0;
    entry_tree_->setVisible(true);   // 树本身始终在面板内，由**面板**决定显隐
    if (entry_pane_ != nullptr) entry_pane_->setVisible(has_entries);
    refresh_counts();
}

void FsPage::build_all_descendants(const efs::MergeNode& node, QTreeWidgetItem* item) {
    // 过滤模式下一次建出该分支的可见子树
    drop_placeholder(item);   // 添加真实子项前移除占位项
    for (const efs::MergeNode& child : node.children) {
        if (!entry_visible(child)) continue;
        QTreeWidgetItem* child_item = make_entry_item(child);
        item->addChild(child_item);
        build_all_descendants(child, child_item);
    }
}
QString FsPage::output_dir() const {
    return out_edit_ != nullptr ? out_edit_->text().trimmed() : QString();
}

QStringList FsPage::source_paths() const {
    QStringList out;
    for (const Source& source : sources_) out << source.path;
    return out;
}

// 四个选择对话框的起点判据，按钮和自检共用。
DialogStart FsPage::unpack_output_dialog_start() const {
    // 起点使用来源包所在目录；没有唯一来源时使用工具目录。
    return dialog_start_for(output_dir(), source_paths(), true);
}

DialogStart FsPage::pack_output_dialog_start() const {
    // 封包输出沿用输入框中的值
    return dialog_start_for(pack_out_edit_ != nullptr ? pack_out_edit_->text() : QString(),
                            QStringList(), false);
}

DialogStart FsPage::pack_add_files_dialog_start() const {
    // 待打包列表有多个文件时使用工具目录；唯一内容时使用其所在目录。
    QStringList inputs;
    if (pack_items_.size() == 1) inputs << QString::fromStdString(pack_items_.front().source_path);
    return dialog_start_for(pack_base_dir(), inputs, false);
}

DialogStart FsPage::load_package_dialog_start() const {
    // 加包时没有可继承的输入目录，使用工具所在目录。
    return dialog_start_for(QString(), source_paths(), true);
}

QString FsPage::resolve_output_dir() {
    // 输出目录为空时由引擎推断并回填输入框。
    QString out = output_dir();
    if (out.isEmpty()) {
        const QString front = sources_.empty() ? QString() : sources_.front().path;
        out = QString::fromStdString(
            efs::resolve_output_root(front.toStdString(), QDir::currentPath().toStdString()));
        if (out_edit_ != nullptr) out_edit_->setText(QDir::toNativeSeparators(out));
    }
    return out;
}

QString FsPage::package_folder_name(const QString& package_path) {
    // 包文件夹名由引擎统一实现，页面只做转发。
    return QString::fromStdString(efs::package_folder_name(package_path.toUtf8().toStdString()));
}

efs::ExtractTreeResult FsPage::extract_job(const UnpackJob& job) {
    // 页面中唯一调用引擎导出的位置，前台和后台共用。
    efs::ExtractTreeOptions options;
    options.selection = job.kind;
    options.only = job.only;
    return efs::extract_package(job.image, job.target, options, job.db_fallback);
}

efs::ExtractTreeResult FsPage::extract_to(const QString& image_path, const QString& out_root,
                                          efs::Selection selection_kind,
                                          const std::vector<std::string>& only) {
    UnpackJob job;
    job.image = image_path.toUtf8().toStdString();
    job.target = out_root.toUtf8().toStdString();
    job.kind = selection_kind;
    job.only = only;
    job.db_fallback = efs::format_key_to_db(current_format_key());
    return extract_job(job);
}

std::vector<FsPage::UnpackJob> FsPage::plan_unpack(bool checked_only, QString* out_root) {
    // 在主线程计算解包计划，工作线程只使用这些值。
    std::vector<UnpackJob> jobs;
    const QString root = resolve_output_dir();
    if (out_root != nullptr) *out_root = root;
    const std::optional<efs::DbFormat> fallback = efs::format_key_to_db(current_format_key());
    for (size_t i = 0; i < sources_.size(); ++i) {
        if (!sources_[i].loaded) continue;
        UnpackJob job;
        job.image = sources_[i].path.toUtf8().toStdString();
        // 解包落点由引擎 unpack_target_dir 计算，顶层为包名去扩展名。
        std::vector<std::string> entry_paths;
        entry_paths.reserve(entries_[i].size());
        for (const efs::EntryInfo& entry : entries_[i]) entry_paths.push_back(entry.path);
        job.target = efs::unpack_target_dir(root.toUtf8().toStdString(),
                                            sources_[i].path.toUtf8().toStdString(), entry_paths);
        job.label = QFileInfo(sources_[i].path).fileName().toUtf8().toStdString();
        job.db_fallback = fallback;
        if (checked_only) {
            const int merged = loaded_index_for_source(i);
            for (const efs::MergeNode* node : tree_.flatten()) {
                if (node->is_dir || !node->checked) continue;
                if (node->source_index != merged) continue;
                job.only.push_back(node->path);
            }
            if (job.only.empty()) continue;   // 没有勾选文件时不排入该包
        }
        job.kind = checked_only ? efs::Selection::Listed : efs::Selection::All;
        jobs.push_back(job);
    }
    return jobs;
}

QString FsPage::run_unpack_jobs(const std::vector<UnpackJob>& jobs, const ProgressSink& progress,
                                const MessageSink& message, int* written_out) {
    // 纯执行函数：不读取控件，也不更新界面。
    // 解包不提供取消。
    int written = 0;
    int failed = 0;
    int overwritten = 0;
    QStringList per_package;
    // 解包前逐包输出落点，解包后报告被覆盖的文件和汇总计数。
    for (size_t i = 0; i < jobs.size(); ++i) {
        const QString pre = xrkit::shell::tr_zh("解包目标：%1 → %2").arg(utf8(jobs[i].label), utf8(jobs[i].target));
        per_package << pre;
        if (message) message(pre.toUtf8().toStdString());
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        const efs::ExtractTreeResult result = FsPage::extract_job(jobs[i]);
        written += static_cast<int>(result.files_written);
        failed += static_cast<int>(result.failures.size());
        // 逐条报告被覆盖的已存在文件，计数在汇总行中统计。
        for (const std::string& one_path : result.overwritten) {
            const QString one = xrkit::shell::tr_zh("覆盖：%1").arg(utf8(one_path));
            per_package << one;
            if (message) message(one.toUtf8().toStdString());
        }
        overwritten += static_cast<int>(result.overwritten_size());
        const QString line = xrkit::shell::tr_zh("%1→%2（%3 文件%4）")
                                 .arg(utf8(jobs[i].label), utf8(jobs[i].target))
                                 .arg(result.files_written)
                                 .arg(result.ok ? QString()
                                                : xrkit::shell::tr_zh("，失败：") + utf8(result.error));
        per_package << line;
        if (message) message(line.toUtf8().toStdString());
        if (progress && !jobs.empty()) {
            progress(static_cast<int>((i + 1) * 100 / jobs.size()));   // 13.7：只发 0~100
        }
    }
    if (per_package.isEmpty()) {
        if (written_out != nullptr) *written_out = 0;
        return xrkit::shell::tr_zh("没有可解的内容（先「加包」/「扫描目录」并勾选，或先加载包）");
    }
    // 写出数量通过 written_out 返回，调用方不再重复执行。
    if (written_out != nullptr) *written_out = written;
    return xrkit::shell::tr_zh("解包：%1 个文件、覆盖 %2、失败 %3\n  %4")
        .arg(written)
        .arg(overwritten)
        .arg(failed)
        .arg(per_package.join(QStringLiteral("\n  ")));
}

void FsPage::start_unpack(bool checked_only) {
    QString root;
    const std::vector<UnpackJob> jobs = plan_unpack(checked_only, &root);
    if (jobs.empty()) {
        log_message(xrkit::shell::tr_zh("解包：没有可解的内容（先「加包」/「扫描目录」并勾选，或先加载包）"));
        return;
    }
    const QString title = checked_only ? xrkit::shell::tr_zh("解包选中") : xrkit::shell::tr_zh("批量解包");
    log_message(xrkit::shell::tr_zh("%1：%2 个包 → %3").arg(title).arg(static_cast<int>(jobs.size())).arg(root));
    if (task_ == nullptr || !task_->run(title, [this, jobs](const ProgressSink& progress,
                                                             const MessageSink& message) {
            run_unpack_jobs(jobs, progress, message);
        })) {
        log_message(xrkit::shell::tr_zh("有任务在跑，稍后再试"));
    }
}

int FsPage::unpack_selected(QString* summary) {
    QString root;
    const std::vector<UnpackJob> jobs = plan_unpack(true, &root);
    // 同一批任务只执行一次，不重复调用 extract_job。
    int written = 0;
    const QString text = run_unpack_jobs(jobs, nullptr, nullptr, &written);
    if (summary != nullptr) *summary = text;
    return written;
}

int FsPage::unpack_all(QString* summary) {
    QString root;
    const std::vector<UnpackJob> jobs = plan_unpack(false, &root);
    // 与 unpack_selected 相同，只通过 run_unpack_jobs 执行。
    int written = 0;
    const QString text = run_unpack_jobs(jobs, nullptr, nullptr, &written);
    if (summary != nullptr) *summary = text;
    return written;
}

int FsPage::scan_dir(const QString& dir) {
    // 递归查找包文件并加入已知列表，不自动加载。
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) return 0;
    QStringList found;
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        if (efs::is_package_file_name(path.toUtf8().toStdString())) found << path;
    }
    found.sort(Qt::CaseInsensitive);
    int added = 0;
    for (const QString& path : found) {
        bool known = false;
        for (const Source& source : sources_) {
            // 与 add_paths 共用 core::path_equals 判重
            if (core::path_equals(source.path.toUtf8().toStdString(),
                                  path.toUtf8().toStdString())) {
                known = true;
            }
        }
        if (known) continue;
        Source record;
        record.path = path;
        record.key = path.toUtf8().toStdString();
        record.loaded = false;      // 扫描结果不自动加载
        sources_.push_back(record);
        entries_.emplace_back();
        ++added;
    }
    // 使用 apply_load_order 统一加载顺序，所有加源路径共用。
    apply_load_order();
    rebuild_package_list();
    rebuild_tree();
    log_message(xrkit::shell::tr_zh("扫描目录：新增 %1 个包，共 %2 个（未加载）")
                    .arg(added)
                    .arg(static_cast<int>(sources_.size())));
    return added;
}

void FsPage::rebuild_package_list() {
    // 包列表按目录分组为文件树。
    // 分组节点和源节点都带勾选框；源节点保存 sources_ 下标，行号不等于源下标。
    // 目录节点默认收起，勾选变化由 on_package_item_changed 处理。
    QStringList paths;
    for (const Source& source : sources_) paths << source.path;
    const std::vector<PkgTreeNode> roots = pkg_build_nodes(paths);

    rebuilding_package_list_ = true;
    // 按源下标保存选中状态，重建后恢复
    QSet<int> selected_before;
    pkg_for_each_source(package_list_, [&](QTreeWidgetItem* item, int index) {
        if (item->isSelected()) selected_before.insert(index);
    });
    package_list_->clear();
    std::function<void(const PkgTreeNode&, QTreeWidgetItem*)> add_node =
        [&](const PkgTreeNode& node, QTreeWidgetItem* parent) {
            auto* item = new QTreeWidgetItem;
            const QString label = node.is_dir ? node.name + QLatin1Char('/') : node.name;
            item->setText(2, QString());   // 委托在 col2 画 ✕
            item->setData(0, Qt::UserRole, node.source_index);
            const bool is_source = node.source_index >= 0 &&
                                   node.source_index < static_cast<int>(sources_.size());
            if (is_source) {
                const Source& source = sources_[static_cast<size_t>(node.source_index)];
                item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                item->setText(0, source.loaded
                                     ? xrkit::shell::tr_zh("%1　[已加载]").arg(label)
                                     : label);
                if (!node.is_dir) {
                    const QFileInfo info(source.path);
                    item->setText(1, format_size(static_cast<uint64_t>(info.size())));
                }
                Qt::CheckState check = Qt::Unchecked;
                if (source.loaded) {
                    int files = 0;
                    int checked = 0;
                    tree_.source_check_state(
                        loaded_index_for_source(static_cast<size_t>(node.source_index)), &files,
                        &checked);
                    check = checked == 0 ? Qt::Unchecked
                                         : (checked == files ? Qt::Checked : Qt::PartiallyChecked);
                }
                item->setCheckState(0, check);
            } else {
                // 分组节点只有名字和勾选框；勾选会连带所有源，三态由 refresh_package_checks 刷新。
                item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                item->setText(0, label);
            }
            if (parent == nullptr) {
                package_list_->addTopLevelItem(item);
            } else {
                parent->addChild(item);
            }
            for (const PkgTreeNode& child : node.children) add_node(child, item);
            // 目录节点默认收起，由用户点击箭头展开。
            (void)item;
        };
    for (const PkgTreeNode& node : roots) add_node(node, nullptr);
    rebuilding_package_list_ = false;
    pkg_for_each_source(package_list_, [&](QTreeWidgetItem* item, int index) {
        if (selected_before.contains(index)) item->setSelected(true);
    });
    refresh_counts();
}

void FsPage::remove_source_at(int source_index) {
    // 按 sources_ 下标移除源，行尾按钮和右键菜单共用。
    if (source_index < 0 || source_index >= static_cast<int>(sources_.size())) return;
    selection_.toggle(sources_[static_cast<size_t>(source_index)].key, false);
    sources_.erase(sources_.begin() + source_index);
    entries_.erase(entries_.begin() + source_index);
    rebuild_package_list();
    rebuild_tree();
}

void FsPage::on_package_item_changed(QTreeWidgetItem* item) {
    if (rebuilding_package_list_ || item == nullptr) return;   // 重建列表时不回灌勾选状态
    const int index = item->data(0, Qt::UserRole).toInt();
    const bool want = item->checkState(0) != Qt::Unchecked;
    if (index < 0) {
        // 分组节点勾选会连带它下面的所有源
        toggle_group_at(item, want);
        return;
    }
    if (index >= static_cast<int>(sources_.size())) return;
    if (!sources_[static_cast<size_t>(index)].loaded) {
        // 勾选未加载的包时先加载，再勾选整包
        if (!want) return;
        // 就地加载当前源，不重建包树，避免删除正在处理的 item。
        if (!load_one_source(index, nullptr)) {
            rebuilding_package_list_ = true;          // 加载失败时恢复为未勾选
            item->setCheckState(0, Qt::Unchecked);
            rebuilding_package_list_ = false;
            refresh_package_checks();
            return;
        }
        rebuild_tree();
        rebuilding_package_list_ = true;              // 改自己那一行（文本/勾选）时别回灌
        item->setText(0, xrkit::shell::tr_zh("%1　[已加载]").arg(QFileInfo(sources_[static_cast<size_t>(index)].path).fileName()));
        item->setCheckState(0, Qt::Checked);
        rebuilding_package_list_ = false;
    }
    const int merged = loaded_index_for_source(static_cast<size_t>(index));
    if (merged < 0) return;
    tree_.toggle_source(merged, want);
    // 有子节点的节点在勾选时连带其下所有源。
    toggle_group_at(item, want);
    // 不重建条目树，只刷新勾选状态和计数。
    rebuild_dir_states();
    sync_entry_states();
    refresh_package_checks();
    refresh_counts();
}

bool FsPage::load_one_source(int source_index, QString* error_out) {
    // 加载单个源且不重建包树，勾选框和加载选中按钮共用。
    if (source_index < 0 || source_index >= static_cast<int>(sources_.size())) return false;
    Source& source = sources_[static_cast<size_t>(source_index)];
    if (source.loaded) return true;
    QString gated = source.path;
    QString gate_error;
    if (!gate_source(gated, &gate_error)) {
        const QString why = xrkit::shell::tr_zh("拒绝加载（需要解密插件）：%1 —— %2").arg(source.path, gate_error);
        log_message(why);
        load_errors_ << why;
        if (error_out != nullptr) *error_out = why;
        return false;
    }
    std::string error;
    std::vector<efs::EntryInfo> entries;
    // 读取该源的读取方式信息
    efs::DbReadInfo read_info;
    // 保留目录分支以兼容历史或外部构造的目录型源。
    if (QFileInfo(gated).isDir()) {
        {
            // 截断使用结构化标志判断，不写入 error
            efs::LooseInfo loose_info;
            entries = efs::loose_entries(gated.toUtf8().toStdString(), error, &loose_info);
            if (loose_info.truncated) {
                log_message(xrkit::shell::tr_zh("散装层条目表被截断（仍加载）：%1")
                                .arg(QString::fromStdString(loose_info.truncated_reason)));
            }
        }
    } else {
        entries = efs::package_entries(gated.toUtf8().toStdString(),
                                       efs::format_key_to_db(current_format_key()), error,
                                       registry_, &read_info);
    }
    if (!error.empty()) {
        const QString why = xrkit::shell::tr_zh("加载失败：%1 —— %2").arg(source.path, utf8(error));
        log_message(why);
        load_errors_ << why;
        if (error_out != nullptr) *error_out = why;
        return false;
    }
    source.path = gated;
    source.key = gated.toUtf8().toStdString();
    source.loaded = true;
    entries_[static_cast<size_t>(source_index)] = std::move(entries);
    note_package_read(xrkit::shell::tr_zh("列条目"), read_info.header_bytes, read_info.used_seek,
                      read_info.whole_file_reason, gated);
    return true;
}

void FsPage::toggle_group_at(QTreeWidgetItem* group, bool on) {
    // 分组节点勾选会连带所有源，并加载未加载的源；加载失败时恢复为未勾选。
    if (group == nullptr) return;
    std::vector<QTreeWidgetItem*> nodes;
    std::vector<int> touched;
    rebuilding_package_list_ = true;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* node) {
        for (int i = 0; i < node->childCount(); ++i) {
            QTreeWidgetItem* child = node->child(i);
            const int index = child->data(0, Qt::UserRole).toInt();
            if (index >= 0 && index < static_cast<int>(sources_.size())) {
                child->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
                nodes.push_back(child);
                touched.push_back(index);
            }
            walk(child);
        }
    };
    walk(group);
    rebuilding_package_list_ = false;
    bool loaded_any = false;
    for (size_t k = 0; k < touched.size(); ++k) {
        const int index = touched[k];
        if (!sources_[static_cast<size_t>(index)].loaded) {
            if (!on) continue;                        // 取消勾选不需要加载
            if (!load_one_source(index, nullptr)) {   // 加载失败时恢复为未勾选
                rebuilding_package_list_ = true;
                nodes[k]->setCheckState(0, Qt::Unchecked);
                rebuilding_package_list_ = false;
                continue;
            }
            loaded_any = true;
        }
        const int merged = loaded_index_for_source(static_cast<size_t>(index));
        if (merged >= 0) tree_.toggle_source(merged, on);
    }
    if (loaded_any) rebuild_tree();   // 源集合变了 ⇒ 右栏（产物预览）要重放
    rebuild_dir_states();
    sync_entry_states();
    refresh_package_checks();
    refresh_counts();
}

void FsPage::refresh_package_checks() {
    // 递归刷新源节点勾选状态，并把分组节点刷成三态。
    rebuilding_package_list_ = true;
    pkg_for_each_source(package_list_, [&](QTreeWidgetItem* item, int index) {
        if (index >= static_cast<int>(sources_.size())) return;
        const bool loaded = sources_[static_cast<size_t>(index)].loaded;
        // 未加载源不根据模型覆盖勾选状态，保留用户设置的加载标记。
        if (!loaded) return;
        int files = 0;
        int checked = 0;
        tree_.source_check_state(loaded_index_for_source(static_cast<size_t>(index)), &files,
                                 &checked);
        item->setCheckState(0, checked == 0 ? Qt::Unchecked
                                            : (checked == files ? Qt::Checked
                                                                : Qt::PartiallyChecked));
    });
    // 分组节点三态统计子树中的源节点，区分全勾、部分勾选和全不勾。
    struct Tally { int total; int full; int any; };
    std::function<Tally(QTreeWidgetItem*)> tally = [&](QTreeWidgetItem* node) -> Tally {
        Tally sum{0, 0, 0};
        for (int i = 0; i < node->childCount(); ++i) {
            QTreeWidgetItem* child = node->child(i);
            if (child->data(0, Qt::UserRole).toInt() >= 0) {
                ++sum.total;
                const Qt::CheckState state = child->checkState(0);
                if (state == Qt::Checked) ++sum.full;
                if (state != Qt::Unchecked) ++sum.any;
            }
            const Tally sub = tally(child);
            sum.total += sub.total;
            sum.full += sub.full;
            sum.any += sub.any;
        }
        return sum;
    };
    std::function<void(QTreeWidgetItem*)> paint_groups = [&](QTreeWidgetItem* node) {
        for (int i = 0; i < node->childCount(); ++i) {
            QTreeWidgetItem* child = node->child(i);
            paint_groups(child);
            if (child->data(0, Qt::UserRole).toInt() >= 0) continue;   // 源节点已单独刷新
            const Tally stat = tally(child);
            if (stat.total == 0) continue;
            child->setCheckState(0, stat.any == 0 ? Qt::Unchecked
                                                  : (stat.full == stat.total ? Qt::Checked
                                                                             : Qt::PartiallyChecked));
        }
    };
    // paint_groups 只处理子孙节点，这里额外刷新顶层分组节点。
    for (int i = 0; i < package_list_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* top = package_list_->topLevelItem(i);
        paint_groups(top);
        if (top->data(0, Qt::UserRole).toInt() < 0) {   // 分组节点（源节点已单独刷过）
            const Tally stat = tally(top);
            if (stat.total > 0) {
                top->setCheckState(0, stat.any == 0
                                          ? Qt::Unchecked
                                          : (stat.full == stat.total ? Qt::Checked
                                                                     : Qt::PartiallyChecked));
            }
        }
    }
    rebuilding_package_list_ = false;
}

int FsPage::load_selected() {
    // 只加载选中的包，不修改勾选状态
    int loaded = 0;
    const QList<QTreeWidgetItem*> chosen = package_list_->selectedItems();
    for (QTreeWidgetItem* item : chosen) {
        // 读取节点上的源下标，分组节点为 -1 自动跳过
        const int row = item->data(0, Qt::UserRole).toInt();
        if (row < 0 || row >= static_cast<int>(sources_.size())) continue;
        if (sources_[static_cast<size_t>(row)].loaded) continue;
        QString gated = sources_[static_cast<size_t>(row)].path;
        QString gate_error;
        if (!gate_source(gated, &gate_error)) {
            const QString why = xrkit::shell::tr_zh("拒绝加载（需要解密插件）：%1 —— %2")
                                    .arg(sources_[static_cast<size_t>(row)].path, gate_error);
            log_message(why);
            load_errors_ << why;
            continue;
        }
        std::string error;
        std::vector<efs::EntryInfo> entries;
        // 批量加载同样输出整包读取说明
        efs::DbReadInfo read_info;
        // 与 load_one_source 相同，保留目录型源的兼容分支。
        if (QFileInfo(gated).isDir()) {
            {
            // 截断使用结构化标志判断，不写入 error
            efs::LooseInfo loose_info;
            entries = efs::loose_entries(gated.toUtf8().toStdString(), error, &loose_info);
            if (loose_info.truncated) {
                log_message(xrkit::shell::tr_zh("散装层条目表被截断（仍加载）：%1")
                                .arg(QString::fromStdString(loose_info.truncated_reason)));
            }
        }
        } else {
            entries = efs::package_entries(gated.toUtf8().toStdString(),
                                           efs::format_key_to_db(current_format_key()), error,
                                           registry_, &read_info);
        }
        if (!error.empty()) {
            const QString why = xrkit::shell::tr_zh("加载失败：%1 —— %2")
                                    .arg(sources_[static_cast<size_t>(row)].path, utf8(error));
            log_message(why);
            load_errors_ << why;
            continue;
        }
        sources_[static_cast<size_t>(row)].path = gated;
        sources_[static_cast<size_t>(row)].key = gated.toUtf8().toStdString();
        sources_[static_cast<size_t>(row)].loaded = true;
        entries_[static_cast<size_t>(row)] = std::move(entries);
        ++loaded;
        note_package_read(xrkit::shell::tr_zh("列条目"), read_info.header_bytes, read_info.used_seek,
                          read_info.whole_file_reason, gated);
    }
    rebuild_package_list();
    rebuild_tree();
    log_message(xrkit::shell::tr_zh("加载选中：%1 个（共 %2 个已加载）")
                    .arg(loaded)
                    .arg(static_cast<int>(std::count_if(
                        sources_.begin(), sources_.end(),
                        [](const Source& s) { return s.loaded; }))));
    return loaded;
}

int FsPage::unload_selected() {
    // 只修改加载状态，不改变勾选状态
    int unloaded = 0;
    for (QTreeWidgetItem* item : package_list_->selectedItems()) {
        // 读取节点上的源下标，分组节点为 -1 自动跳过
        const int row = item->data(0, Qt::UserRole).toInt();
        if (row < 0 || row >= static_cast<int>(sources_.size())) continue;
        if (!sources_[static_cast<size_t>(row)].loaded) continue;
        sources_[static_cast<size_t>(row)].loaded = false;
        ++unloaded;
    }
    rebuild_package_list();
    rebuild_tree();
    return unloaded;
}

int FsPage::remove_selected() {
    std::vector<size_t> doomed;
    for (QTreeWidgetItem* item : package_list_->selectedItems()) {
        // 读取节点上的源下标
        const int row = item->data(0, Qt::UserRole).toInt();
        if (row >= 0 && row < static_cast<int>(sources_.size())) {
            doomed.push_back(static_cast<size_t>(row));
        }
    }
    std::sort(doomed.begin(), doomed.end(), std::greater<size_t>());
    for (size_t row : doomed) {
        selection_.toggle(sources_[row].key, false);
        sources_.erase(sources_.begin() + static_cast<long>(row));
        entries_.erase(entries_.begin() + static_cast<long>(row));
    }
    rebuild_package_list();
    rebuild_tree();
    return static_cast<int>(doomed.size());
}

void FsPage::clear_all() {
    sources_.clear();
    entries_.clear();
    selection_ = efs::FsSelection{};
    package_list_->clear();
    rebuild_tree();   // 空树 + 刷计数/行
}

// 封包相关实现

QString FsPage::pack_base_dir() const {
    // 使用解包输出目录作为封包根目录。
    return output_dir();
}

int FsPage::add_pack_files(const QStringList& paths) {
    std::vector<std::string> roots;
    for (const QString& path : paths) roots.push_back(path.toUtf8().toStdString());
    const efs::PackCollectResult collected =
        efs::collect_pack_files(pack_base_dir().toUtf8().toStdString(), roots);
    int added = 0;
    for (const efs::PackFileItem& item : collected.items) {
        bool known = false;
        for (const efs::PackFileItem& have : pack_items_) {
            if (have.rel == item.rel) known = true;
        }
        if (known) continue;
        pack_items_.push_back(item);
        ++added;
    }
    refresh_pack_list();
    // 输出空目录和跳过项的数量
    log_message(QStringLiteral("＋文件：%1 个（排除包文件 %2 个，不在根之下 %3 个，"
                               "空目录跳过 %4 个 —— 它们不会出现在包里）")
                    .arg(added)
                    .arg(collected.skipped_package_files)
                    .arg(collected.skipped_outside_base)
                    .arg(collected.skipped_empty_dirs));
    return added;
}

int FsPage::add_pack_dir(const QString& dir) {
    // 使用封包根目录；为空时使用该目录的父目录，使目录本身成为包的顶层。
    QString base = pack_base_dir();
    if (base.isEmpty()) base = QFileInfo(dir).absolutePath();
    const std::vector<std::string> roots{dir.toUtf8().toStdString()};
    const efs::PackCollectResult collected =
        efs::collect_pack_files(base.toUtf8().toStdString(), roots);
    int added = 0;
    for (const efs::PackFileItem& item : collected.items) {
        bool known = false;
        for (const efs::PackFileItem& have : pack_items_) {
            if (have.rel == item.rel) known = true;
        }
        if (known) continue;
        pack_items_.push_back(item);
        ++added;
    }
    refresh_pack_list();
    log_message(QStringLiteral("＋目录：%1 个（排除包文件 %2 个，不在根之下 %3 个，"
                               "空目录跳过 %4 个 —— 它们不会出现在包里）")
                    .arg(added)
                    .arg(collected.skipped_package_files)
                    .arg(collected.skipped_outside_base)
                    .arg(collected.skipped_empty_dirs));
    return added;
}

int FsPage::remove_pack_selected() {
    QSet<QString> doomed;
    for (QListWidgetItem* item : pack_list_->selectedItems()) doomed.insert(item->text());
    if (doomed.isEmpty()) return 0;
    const int before = static_cast<int>(pack_items_.size());
    std::vector<efs::PackFileItem> keep;
    for (const efs::PackFileItem& item : pack_items_) {
        if (doomed.contains(utf8(item.rel))) continue;
        keep.push_back(item);
    }
    pack_items_.swap(keep);
    refresh_pack_list();
    return before - static_cast<int>(pack_items_.size());
}

void FsPage::clear_pack() {
    pack_items_.clear();
    refresh_pack_list();
}

void FsPage::refresh_pack_list() {
    pack_list_->clear();
    for (const efs::PackFileItem& item : pack_items_) pack_list_->addItem(utf8(item.rel));
    if (pack_count_label_ != nullptr) {
        pack_count_label_->setText(pack_items_.empty()
                                       ? QString()
                                       : xrkit::shell::tr_zh("%1 个文件")
                                             .arg(static_cast<int>(pack_items_.size())));
    }
}

QString FsPage::pack_output_basename() const {
    // 根据待打包内容的顶层名称推导输出主名
    QStringList tops;
    for (const efs::PackFileItem& item : pack_items_) {
        const QString top = utf8(item.rel).section(QLatin1Char('/'), 0, 0);
        if (!top.isEmpty() && !tops.contains(top)) tops << top;
    }
    if (tops.size() != 1) return QString();
    const QString top = tops.front();
    if (pack_items_.size() == 1 && !utf8(pack_items_.front().rel).contains(QLatin1Char('/'))) {
        return QFileInfo(top).completeBaseName();   // 单文件去除扩展名
    }
    return top;                                      // 目录保留名称
}

QString FsPage::pack_ext_for(const QString& key) {
    // 扩展名规则由引擎 efs::pack_ext_for 统一实现。
    return QString::fromStdString(efs::pack_ext_for(key.toStdString()));
}

QString FsPage::resolve_pack_target() {
    // 路径推断由引擎完成，需要用户选择时由页面弹出保存对话框。
    const std::string key = pack_format_combo_->currentData().toString().toStdString();
    const std::string base = pack_output_basename().toStdString();
    const efs::PackTarget t =
        efs::resolve_pack_target(pack_out_edit_->text().trimmed().toStdString(), base, key);
    QString out = QString::fromStdString(t.path);
    if (t.needs_frontend_dialog) {
        const QString chosen = QFileDialog::getSaveFileName(
            this, xrkit::shell::tr_zh("封包保存到"), QDir::toNativeSeparators(out),
            xrkit::shell::tr_zh("包 (*.db *.sqfs);;所有文件 (*.*)"));
        if (chosen.isEmpty()) return QString();
        out = chosen;
    }
    pack_out_edit_->setText(QDir::toNativeSeparators(out));   // 最终路径回填到输入框
    return out;
}

FsPage::PackJob FsPage::plan_pack(bool* ok, QString* why) {
    // 主线程：算输出路径（可能要弹保存框）+ 快照待打包列表与格式键 ⇒ 交给工作线程的只有值
    PackJob job;
    if (pack_items_.empty()) {
        if (ok != nullptr) *ok = false;
        if (why != nullptr) *why = xrkit::shell::tr_zh("封包：列表是空的（先「＋文件」或「＋目录」）");
        return job;
    }
    const QString out = resolve_pack_target();
    if (out.isEmpty()) {
        if (ok != nullptr) *ok = false;
        if (why != nullptr) *why = xrkit::shell::tr_zh("封包：没选输出文件，已取消");
        return job;
    }
    job.out = out.toUtf8().toStdString();
    job.key = pack_format_combo_->currentData().toString().toUtf8().toStdString();
    job.items = pack_items_;
    if (ok != nullptr) *ok = true;
    return job;
}

FsPage::PackRunResult FsPage::run_pack_job(const PackJob& job, const ProgressSink& progress,
                             const MessageSink& message) {
    // 纯执行函数：SquashFS 使用 pack_squashfs，其余格式使用 pack_db 和原子写。
    // 封包不提供取消。
    const auto say = [&message](const QString& text) {
        if (message) message(text.toUtf8().toStdString());
    };
    if (progress) progress(0);
    if (efs::format_key_is_sqfs(job.key)) {
        std::vector<efs::PackItem> items;
        items.reserve(job.items.size());
        for (const efs::PackFileItem& item : job.items) {
            efs::PackItem pack_item;
            pack_item.path = item.rel;
            pack_item.is_dir = false;
            pack_item.source_path = item.source_path;
            items.push_back(pack_item);
        }
        const efs::PackResult result = efs::pack_squashfs(job.out, items);
        if (progress) progress(100);
        if (!result.ok) return {false, xrkit::shell::tr_zh("封包失败（SquashFS）：%1").arg(utf8(result.error))};
        const QString text = xrkit::shell::tr_zh("封包完成（SquashFS）：%1 个文件、%2 字节 → %3")
                                 .arg(static_cast<int>(items.size()))
                                 .arg(result.file_size)
                                 .arg(utf8(job.out));
        say(text);
        return {true, text};
    }
    const std::optional<efs::DbFormat> fmt = efs::format_key_to_db(job.key);
    if (!fmt.has_value()) {
        return {false, xrkit::shell::tr_zh("封包：格式键 %1 既不是 DB 也不是 SquashFS").arg(utf8(job.key))};
    }
    // 读取前先统计总大小；超过 db_pack_max_bytes 时直接拒绝，不读取任何文件。
    {
        std::uintmax_t total = 0;
        for (const efs::PackFileItem& item : job.items) {
            std::error_code size_ec;
            const std::uintmax_t one =
                std::filesystem::file_size(core::path_from_utf8(item.source_path), size_ec);
            if (size_ec) {
                return {false, xrkit::shell::tr_zh("封包失败：量不出文件尺寸（%1）：%2")
                                   .arg(utf8(size_ec.message()))
                                   .arg(utf8(item.source_path))};
            }
            total += one;
        }
        const std::uint64_t pack_limit = efs::db_pack_max_bytes();
        if (total > pack_limit) {
            return {false, QStringLiteral(
                              "封包失败：待封入的字节数 %1 超过 DB 封包上限 %2"
                       "（untrusted_limits.h 的 XRKIT_DB_MAX_PACK_BYTES；环境变量 "
                              "XRKIT_DB_PACK_LIMIT 只能往小改）⇒ 一个字节都没读、不产出半成品")
                                  .arg(static_cast<qulonglong>(total))
                                  .arg(static_cast<qulonglong>(pack_limit))};
        }
    }
    std::vector<efs::DbPackItem> items;
    items.reserve(job.items.size());
    for (const efs::PackFileItem& item : job.items) {
        // 单文件读取受 512 MB 上限限制
        std::string pack_text;
        std::string read_error;
        if (!core::read_file_capped(item.source_path, pack_text, read_error)) {
            return {false, xrkit::shell::tr_zh("封包失败：%1").arg(utf8(read_error))};
        }
        efs::DbPackItem pack_item;
        pack_item.path = item.rel;
        pack_item.is_dir = false;
        pack_item.data.assign(pack_text.begin(), pack_text.end());
        items.push_back(std::move(pack_item));
    }
    std::vector<efs::DbNameRewrite> rewrites;
    // 传入 pack_err 以启用 4 GiB 窄化检查，命中时直接报错且不写盘。
    std::string pack_err;
    const std::vector<uint8_t> raw = efs::pack_db(items, *fmt, &rewrites, &pack_err);
    if (!pack_err.empty()) {
        return {false, xrkit::shell::tr_zh("封包失败（%1）").arg(utf8(pack_err))};
    }
    if (progress) progress(70);
    std::string write_error;
    if (!core::write_file_atomic(job.out, raw, true, write_error)) {
        return {false, xrkit::shell::tr_zh("封包失败（写盘）：%1").arg(utf8(write_error))};
    }
    if (progress) progress(100);
    const QString text = xrkit::shell::tr_zh("封包完成（%1）：%2 个文件、%3 字节 → %4")
                             .arg(utf8(efs::db_format_key(*fmt)))
                             .arg(static_cast<int>(items.size()))
                             .arg(raw.size())
                             .arg(utf8(job.out));
    say(text);
    // 逐条输出名字改写记录，没有改写时明确说明
    if (rewrites.empty()) {
        say(xrkit::shell::tr_zh("名字改写：无（%1 个条目名都能用 cp1251 原样写出）")
                .arg(static_cast<int>(items.size())));
    } else {
        say(QStringLiteral("警告：%1 个条目名被改写（cp1251 表示不了的字符逐码点顶替成 '?'；"
                           "包已照常产出，请核对下列名字）")
                .arg(static_cast<int>(rewrites.size())));
        for (const efs::DbNameRewrite& r : rewrites) {
            say(xrkit::shell::tr_zh("  改名：%1 → %2").arg(utf8(r.source), utf8(r.written)));
        }
    }
    return {true, text};
}

bool FsPage::run_pack(QString* summary) {
    bool ok = false;
    QString why;
    const PackJob job = plan_pack(&ok, &why);
    if (!ok) {
        if (summary != nullptr) *summary = why;
        return false;
    }
    const PackRunResult result = run_pack_job(job, nullptr, nullptr);
    if (summary != nullptr) *summary = result.message;
    return result.ok;   // 成功与否只使用显式 flag 判断
}

void FsPage::start_pack() {
    bool ok = false;
    QString why;
    const PackJob job = plan_pack(&ok, &why);
    if (!ok) {
        log_message(why);
        return;
    }
    const QString out = utf8(job.out);
    log_message(xrkit::shell::tr_zh("封包（%1）：%2 个文件 → %3")
                    .arg(utf8(job.key))
                    .arg(static_cast<int>(job.items.size()))
                    .arg(out));
    if (task_ == nullptr || !task_->run(xrkit::shell::tr_zh("封包"),
                                        [this, job](const ProgressSink& progress,
                                                    const MessageSink& message) {
                                            const PackRunResult r =
                                                run_pack_job(job, progress, message);
                                            // 失败原因通过任务壳消息通道发送，不在工作线程直接操作界面。
                                            if (!r.ok && message) {
                                                message(r.message.toUtf8().toStdString());
                                            }
                                        })) {
        log_message(xrkit::shell::tr_zh("有任务在跑，稍后再试"));
    }
}

}  // namespace xrkit::shell
