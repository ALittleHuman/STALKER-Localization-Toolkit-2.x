#include "facade_tree.h"

#include "row_action_delegate.h"

#include "pair_tree.h"
#include "theme.h"

#include <QHeaderView>
#include <QTreeWidgetItemIterator>

#include <algorithm>

namespace xrkit::shell {

FacadeTree::FacadeTree(QWidget* parent) : QTreeWidget(parent) {
    // 宿主规范（不是"随 Qt 默认"）：等行高、根装饰、多选、双击展开、不许交替行色
    setUniformRowHeights(true);
    setRootIsDecorated(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setExpandsOnDoubleClick(true);
    setAlternatingRowColors(false);
    setMinimumHeight(core::px(120));

    // 展开 ⇒ **懒建**：宿主只回调，插件自己决定要不要填子
    connect(this, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
        if (item == nullptr || on_expand_ == nullptr) return;
        const std::string key = key_of(item);
        if (!key.empty()) on_expand_(key);
    });
    // 用户改勾选 ⇒ **向下传播**（全勾/全不勾）+ **向上重算祖先**（三态）+ 回调
    connect(this, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item, int column) {
        if (updating_ || item == nullptr || column != 0) return;
        if ((item->flags() & Qt::ItemIsUserCheckable) == 0) return;
        updating_ = true;
        const Qt::CheckState state = item->checkState(0);
        if (state == Qt::Checked || state == Qt::Unchecked) {
            // 勾选父项时同时勾选全部子孙
            std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* node) {
                for (int i = 0; i < node->childCount(); ++i) {
                    QTreeWidgetItem* child = node->child(i);
                    if ((child->flags() & Qt::ItemIsUserCheckable) != 0) {
                        child->setCheckState(0, state);
                    }
                    walk(child);
                }
            };
            walk(item);
        }
        refresh_ancestors(item->parent());
        updating_ = false;
        if (on_check_ != nullptr) {
            const std::string key = key_of(item);
            if (!key.empty()) {
                on_check_(key, item->checkState(0) == Qt::Checked);
            }
        }
    });
    // 点击行时回调 key，不改变展开或勾选状态
    connect(this, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item, int) {
        if (item == nullptr || on_click_ == nullptr) return;
        const std::string key = key_of(item);
        if (!key.empty()) on_click_(key);
    });
    // 双击**叶子** ⇒ 激活（有子的行双击是"展开"，那是 Qt 的默认，不抢）
    connect(this, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        if (item == nullptr || on_activate_ == nullptr) return;
        if (item->childCount() > 0) return;
        const std::string key = key_of(item);
        if (!key.empty()) on_activate_(key);
    });
}

void FacadeTree::set_columns(const std::vector<plug::UiFacade::TreeColumn>& columns) {
    // 将列声明转换为 PairTreeSpec，列策略由 pair_tree.cpp 统一实现。
    PairTreeSpec spec;
    spec.min_height = core::px(120);
    for (const plug::UiFacade::TreeColumn& column : columns) {
        spec.headers << QString::fromStdString(column.title);
        spec.widths << (column.width > 0 ? column.width : 0);
    }
    apply_pair_tree_spec(this, spec);
}

QTreeWidgetItem* FacadeTree::add_node(QTreeWidgetItem* parent,
                                      const plug::UiFacade::TreeNodeSpec& node) {
    auto* item = parent == nullptr ? new QTreeWidgetItem(this) : new QTreeWidgetItem(parent);
    for (size_t i = 0; i < node.cells.size(); ++i) {
        item->setText(static_cast<int>(i), QString::fromStdString(node.cells[i]));
    }
    item->setData(0, Qt::UserRole, QString::fromStdString(node.key));
    // 标记该行是否带行尾动作
    item->setData(0, Qt::UserRole + 1, node.has_action ? 1 : 0);
    // tooltip 设置逐列提示；matched 记录到 item，由呈现层决定加粗样式。
    if (!node.tooltip.empty()) {
        const QString tip = QString::fromStdString(node.tooltip);
        const int cols = std::max<int>(1, static_cast<int>(node.cells.size()));
        for (int c = 0; c < cols; ++c) item->setToolTip(c, tip);
    }
    item->setData(0, Qt::UserRole + 2, node.matched ? 1 : 0);
    if (node.has_children) {
        // 只显示展开箭头，不塞占位子项
        item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
    }
    if (node.checkable) {
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(0, node.checked ? Qt::Checked : Qt::Unchecked);
    } else {
        item->setFlags(item->flags() & ~Qt::ItemIsUserCheckable);
    }
    if (!node.key.empty()) items_[node.key] = item;
    return item;
}

void FacadeTree::set_root(const std::vector<plug::UiFacade::TreeNodeSpec>& nodes) {
    clear_all();
    for (const plug::UiFacade::TreeNodeSpec& node : nodes) add_node(nullptr, node);
    // 声明里带勾选的 ⇒ 先把祖先态算平（不然"父是勾的、子没勾"这种声明会自相矛盾）
    updating_ = true;
    // 先向下统一勾选，再向上重算三态
    for (QTreeWidgetItemIterator it(this); *it != nullptr; ++it) {
        QTreeWidgetItem* item = *it;
        if (item->checkState(0) != Qt::Checked) continue;
        std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* node) {
            for (int i = 0; i < node->childCount(); ++i) {
                QTreeWidgetItem* child = node->child(i);
                if ((child->flags() & Qt::ItemIsUserCheckable) != 0) {
                    child->setCheckState(0, Qt::Checked);
                }
                walk(child);
            }
        };
        walk(item);
    }
    for (QTreeWidgetItemIterator it(this); *it != nullptr; ++it) {
        if ((*it)->checkState(0) == Qt::Checked) refresh_ancestors((*it)->parent());
    }
    updating_ = false;
}

void FacadeTree::set_children(const std::string& parent_key,
                              const std::vector<plug::UiFacade::TreeNodeSpec>& nodes) {
    QTreeWidgetItem* parent = item_of(parent_key);
    if (parent == nullptr) return;
    updating_ = true;
    // 新子项继承父项的勾选状态。
    const Qt::CheckState inherited = parent->checkState(0);
    // 父项已勾选时才强制子项勾选，否则保留子项声明。
    const bool inherit_children = (parent->flags() & Qt::ItemIsUserCheckable) != 0 &&
                                  inherited == Qt::Checked;
    // 重复填充前先清除已有子项
    const auto children = parent->takeChildren();
    for (QTreeWidgetItem* child : children) delete child;
    for (const plug::UiFacade::TreeNodeSpec& node : nodes) {
        QTreeWidgetItem* child = add_node(parent, node);
        if (child != nullptr && inherit_children &&
            (child->flags() & Qt::ItemIsUserCheckable) != 0) {
            child->setCheckState(0, inherited);
        }
    }
    // 声明里带勾选的 ⇒ 让父辈态跟着变
    for (const plug::UiFacade::TreeNodeSpec& node : nodes) {
        QTreeWidgetItem* item = item_of(node.key);
        if (item != nullptr && item->checkState(0) == Qt::Checked) refresh_ancestors(parent);
    }
    updating_ = false;
}

void FacadeTree::clear_all() {
    updating_ = true;
    clear();
    items_.clear();
    hits_ = 0;
    filter_.clear();
    updating_ = false;
}

QTreeWidgetItem* FacadeTree::item_of(const std::string& key) const {
    const auto it = items_.find(key);
    return it == items_.end() ? nullptr : it->second;
}

std::string FacadeTree::key_of(const QTreeWidgetItem* item) {
    if (item == nullptr) return std::string();
    return item->data(0, Qt::UserRole).toString().toStdString();
}

bool FacadeTree::item_visible(const QTreeWidgetItem* item) const {
    if (item == nullptr || item->isHidden()) return false;
    for (const QTreeWidgetItem* parent = item->parent(); parent != nullptr;
         parent = parent->parent()) {
        if (parent->isHidden() || !parent->isExpanded()) return false;
    }
    return true;
}

void FacadeTree::collect_visible(QTreeWidgetItem* item, std::vector<std::string>& out) const {
    if (item == nullptr) return;
    if (item->isHidden()) return;   // 被过滤掉的分支整支跳过
    out.push_back(key_of(item));
    if (!item->isExpanded()) return;
    for (int i = 0; i < item->childCount(); ++i) collect_visible(item->child(i), out);
}

std::vector<std::string> FacadeTree::visible_keys() const {
    std::vector<std::string> out;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        collect_visible(topLevelItem(i), out);
    }
    return out;
}

int FacadeTree::visible_row_count() const {
    return static_cast<int>(visible_keys().size());
}

void FacadeTree::collect_by_state(QTreeWidgetItem* item, Qt::CheckState state,
                                  std::vector<std::string>& out) const {
    if (item == nullptr) return;
    if (item->checkState(0) == state) out.push_back(key_of(item));
    for (int i = 0; i < item->childCount(); ++i) collect_by_state(item->child(i), state, out);
}

std::vector<std::string> FacadeTree::selected_keys() const {
    // 按树序收集选中项的 key
    std::vector<std::string> out;
    for (QTreeWidgetItemIterator it(const_cast<FacadeTree*>(this)); *it != nullptr; ++it) {
        if ((*it)->isSelected()) {
            const std::string key = key_of(*it);
            if (!key.empty()) out.push_back(key);
        }
    }
    return out;
}

std::vector<std::string> FacadeTree::checked_keys() const {
    std::vector<std::string> out;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        collect_by_state(topLevelItem(i), Qt::Checked, out);
    }
    return out;
}

std::vector<std::string> FacadeTree::partial_keys() const {
    std::vector<std::string> out;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        collect_by_state(topLevelItem(i), Qt::PartiallyChecked, out);
    }
    return out;
}

std::vector<std::string> FacadeTree::expanded_keys() const {
    std::vector<std::string> out;
    for (QTreeWidgetItemIterator it(const_cast<FacadeTree*>(this)); *it != nullptr; ++it) {
        if ((*it)->isExpanded()) out.push_back(key_of(*it));
    }
    return out;
}

bool FacadeTree::checked_of(const std::string& key) const {
    QTreeWidgetItem* item = item_of(key);
    return item != nullptr && item->checkState(0) == Qt::Checked;
}

// 勾选**向下**传播 + 祖先**向上**重算（三态）
void FacadeTree::refresh_ancestors(QTreeWidgetItem* item) {
    while (item != nullptr) {
        int checked = 0;
        int partial = 0;
        int total = 0;
        // 只统计可勾选的子项
        for (int i = 0; i < item->childCount(); ++i) {
            QTreeWidgetItem* child = item->child(i);
            if ((child->flags() & Qt::ItemIsUserCheckable) == 0) continue;
            ++total;
            const Qt::CheckState state = child->checkState(0);
            if (state == Qt::Checked) ++checked;
            else if (state == Qt::PartiallyChecked) ++partial;
        }
        if (total == 0) {
            // 没子：不动它（叶子自己就是真相）
        } else if (checked == total) {
            item->setCheckState(0, Qt::Checked);
        } else if (checked == 0 && partial == 0) {
            item->setCheckState(0, Qt::Unchecked);
        } else {
            item->setCheckState(0, Qt::PartiallyChecked);
        }
        item = item->parent();
    }
}

void FacadeTree::set_checked(const std::string& key, bool checked) {
    QTreeWidgetItem* item = item_of(key);
    if (item == nullptr) return;
    updating_ = true;
    const Qt::CheckState state = checked ? Qt::Checked : Qt::Unchecked;
    if ((item->flags() & Qt::ItemIsUserCheckable) != 0) item->setCheckState(0, state);
    // 子孙跟随勾选状态
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* node) {
        for (int i = 0; i < node->childCount(); ++i) {
            QTreeWidgetItem* child = node->child(i);
            if ((child->flags() & Qt::ItemIsUserCheckable) != 0) child->setCheckState(0, state);
            walk(child);
        }
    };
    walk(item);
    refresh_ancestors(item->parent());
    updating_ = false;
}

void FacadeTree::set_expanded(const std::string& key, bool expanded) {
    if (QTreeWidgetItem* item = item_of(key)) item->setExpanded(expanded);
}

void FacadeTree::select_key(const std::string& key) {
    QTreeWidgetItem* item = item_of(key);
    if (item == nullptr) return;
    scrollToItem(item);
    item->setSelected(true);
    setCurrentItem(item);
}

std::string FacadeTree::selected_key() const {
    const QList<QTreeWidgetItem*> selected = selectedItems();
    return selected.isEmpty() ? std::string() : key_of(selected.first());
}

void FacadeTree::apply_filter_to(QTreeWidgetItem* item, const QString& needle) {
    if (item == nullptr) return;
    // 显示条件为自身命中、子孙命中或过滤串为空。
    bool self_match = needle.isEmpty();
    if (!self_match) {
        for (int column = 0; column < columnCount(); ++column) {
            if (item->text(column).contains(needle, Qt::CaseInsensitive)) {
                self_match = true;
                break;
            }
        }
    }
    // 过滤串为空时不累计命中数
    if (self_match && !needle.isEmpty()) ++hits_;
    // 自身或子孙命中时显示该行
    bool child_match = false;
    for (int i = 0; i < item->childCount(); ++i) {
        apply_filter_to(item->child(i), needle);
        if (!item->child(i)->isHidden()) child_match = true;
    }
    const bool visible = self_match || child_match || needle.isEmpty();
    item->setHidden(!visible);
}

void FacadeTree::set_filter(const std::string& text) {
    filter_ = QString::fromStdString(text);
    hits_ = 0;
    const bool empty = filter_.isEmpty();
    for (int i = 0; i < topLevelItemCount(); ++i) {
        apply_filter_to(topLevelItem(i), filter_);
    }
    (void)empty;   // 空串命中数已在 apply_filter_to 中处理
}


// 行尾动作，与文件系统页共用 RowActionDelegate
void FacadeTree::set_on_action(std::function<void(const std::string&)> fn) {
    on_action_ = std::move(fn);
    install_action_delegate();
}

void FacadeTree::set_action_mark(const std::string& mark) {
    action_mark_ = mark.empty() ? std::string("\u2715") : mark;
    install_action_delegate();
}

void FacadeTree::install_action_delegate() {
    const int columns = columnCount();
    if (columns <= 0) return;
    if (on_action_ == nullptr) return;   // 未登记回调时不绘制动作标记
    const int column = columns - 1;      // 末列贴行尾
    setItemDelegateForColumn(
        column,
        new RowActionDelegate(
            column, action_mark_,
            [](const QModelIndex& index) {
                if (!index.isValid()) return false;
                const QVariant flag = index.sibling(index.row(), 0).data(Qt::UserRole + 1);
                return flag.isValid() && flag.toInt() != 0;
            },
            [this](const QModelIndex& index) {
                const QTreeWidgetItem* item = itemFromIndex(index);
                if (item == nullptr || on_action_ == nullptr) return;
                on_action_(key_of(item));
            }));
}

}  // namespace xrkit::shell
