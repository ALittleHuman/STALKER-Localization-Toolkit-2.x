#include "xrkit/core/case_fold.h"
#include "name_check.h"
#include "xrkit/engine/fs/overlay.h"
#include "xrkit/engine/plugin/registry.h"

#include "probe_decls.h"

#include "xrkit/core/path.h"
#include "xrkit/engine/fs/squashfs.h"
// 链接和 junction 判断与解包路径共用同一实现
#include "xrkit/engine/fs/link_check.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>

namespace xrkit::engine::fs {
namespace {

namespace stdfs = std::filesystem;

std::string basename_lower(const std::string& path) {
    // 使用 path_to_utf8 保留 UTF-8 文件名
    std::string name =
        xrkit::core::path_to_utf8(xrkit::core::path_from_utf8(path).filename());
    // Unicode 大小写折叠
    return xrkit::core::case_fold_lower(name);
}

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '/' || c == '\\') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    // 丢弃点段并去除段尾的点和空格，与解包层一致
    std::vector<std::string> normalized;
    normalized.reserve(parts.size());
    for (const std::string& part : parts) {
        if (part == ".") continue;
        const std::string seg = name_check::normalize_segment(part);
        if (!seg.empty()) normalized.push_back(seg);
    }
    return normalized;
}

// 同名判断在 Windows 下折叠大小写；case_only 表示仅大小写不同。
MergeNode* child_by_name(MergeNode& parent, const std::string& name, bool* case_only) {
    if (case_only != nullptr) *case_only = false;
    for (MergeNode& child : parent.children) {
        if (child.name == name) return &child;
    }
#ifdef _WIN32
    const std::string folded = xrkit::core::case_fold_lower(name);
    for (MergeNode& child : parent.children) {
        if (xrkit::core::case_fold_lower(child.name) == folded) {
            if (case_only != nullptr) *case_only = true;
            return &child;
        }
    }
#endif
    return nullptr;
}

void sort_children(MergeNode& node) {
    // 文件夹排在文件前面，同类按名称排序。
    std::sort(node.children.begin(), node.children.end(),
              [](const MergeNode& a, const MergeNode& b) {
                  if (a.is_dir != b.is_dir) return a.is_dir;   // 文件夹在前
                  return a.name < b.name;                       // 各自按名称
              });
    for (MergeNode& child : node.children) sort_children(child);
}

void collect_checked(const MergeNode& node, int& count) {
    if (!node.is_dir) {
        if (node.checked) ++count;
        return;
    }
    for (const MergeNode& child : node.children) collect_checked(child, count);
}

void apply_toggle(MergeNode& node, bool checked) {
    node.checked = checked;
    for (MergeNode& child : node.children) apply_toggle(child, checked);
}

void flatten_into(const MergeNode& node, std::vector<const MergeNode*>& out) {
    for (const MergeNode& child : node.children) {
        out.push_back(&child);
        if (child.is_dir) flatten_into(child, out);
    }
}

}  // namespace

MergeTree build_tree(const MergeInput& input) {
    MergeTree tree;
    tree.root.is_dir = true;  // 虚拟根：它不是条目，只是挂载点（计数/遍历要靠这个标志）
    tree.sources.push_back(input.source);
    for (const EntryInfo& entry : input.entries) {
        const std::string& path = entry.path;
        const bool is_dir = entry.is_dir;
        // 6.7 的同一份"不可信输入"意识：这里只做结构，越界路径由导出那一层拒。
        const std::vector<std::string> parts = split_path(path);
        if (parts.empty()) continue;
        MergeNode* cur = &tree.root;
        std::string acc;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (!acc.empty()) acc += '/';
            acc += parts[i];
            const bool last = (i + 1 == parts.size());
            MergeNode* next = child_by_name(*cur, parts[i], nullptr);
            if (next == nullptr) {
                MergeNode fresh;
                fresh.name = parts[i];
                fresh.path = acc;
                fresh.is_dir = !last || is_dir;
                // 新建节点同样写入条目大小
                fresh.size = fresh.is_dir ? 0 : entry.size;
                fresh.source_index = 0;
                cur->children.push_back(fresh);
                next = &cur->children.back();
            } else if (last && !is_dir) {
                // 同名同路径的重复条目：**同一份源里后者为准**（与跨源规则一致）
                if (next->is_dir) {
                    next->is_dir = false;
                    next->children.clear();
                }
                next->size = entry.size;   // 更新条目大小
                next->source_index = 0;
            } else if (!last && !next->is_dir) {
                // 中间段先前被当成文件（另一份源里它是目录）：类型变化以后者为准
                next->is_dir = true;
                next->children.clear();
                next->source_index = 0;
            }
            cur = next;
        }
    }
    sort_children(tree.root);
    return tree;
}

void MergeTree::merge(const MergeTree& other, int other_source_index) {
    if (other.sources.size() == 1) {
        sources.push_back(other.sources.front());
    } else {
        sources.insert(sources.end(), other.sources.begin(), other.sources.end());
    }

    // 逐层合并：仅当两边都是目录时递归，类型不同时以新节点为准。
    const std::function<void(MergeNode&, const MergeNode&)> merge_children =
        [&](MergeNode& dst, const MergeNode& src) {
            for (const MergeNode& src_child : src.children) {
                bool case_only = false;
                MergeNode* cur = child_by_name(dst, src_child.name, &case_only);
                if (cur != nullptr && case_only) ++case_collisions_;
                if (cur != nullptr && cur->is_dir && src_child.is_dir) {
                    merge_children(*cur, src_child);
                    continue;
                }
                MergeNode copy = src_child;
                if (cur != nullptr) {
                    // 6.1：勾选态跟随**原来的节点**（用户勾过的不能因为重建树而丢）
                    copy.checked = cur->checked;
                    ++conflicts_;
                }
                copy.source_index = other_source_index;
                // 整棵子树都属于新来源
                const std::function<void(MergeNode&)> retag = [&](MergeNode& n) {
                    n.source_index = other_source_index;
                    for (MergeNode& c : n.children) retag(c);
                };
                retag(copy);
                if (cur != nullptr) {
                    *cur = copy;  // 后者为准
                } else {
                    dst.children.push_back(copy);
                }
            }
            sort_children(dst);
        };
    merge_children(root, other.root);
}

MergeNode* MergeTree::find(const std::string& path) {
    const std::vector<std::string> parts = split_path(path);
    MergeNode* cur = &root;
    for (const std::string& part : parts) {
        cur = child_by_name(*cur, part, nullptr);
        if (cur == nullptr) return nullptr;
    }
    return cur;
}

const MergeNode* MergeTree::find(const std::string& path) const {
    return const_cast<MergeTree*>(this)->find(path);
}

void MergeTree::toggle_all(bool checked) {
    for (MergeNode& child : root.children) apply_toggle(child, checked);
}

void MergeTree::toggle_dir(const std::string& path, bool checked) {
    MergeNode* node = find(path);
    if (node == nullptr) return;
    apply_toggle(*node, checked);
    // 目录自身的 checked 不参与计数（计数只看文件），但留给界面显示三态
}

int MergeTree::checked_file_count() const {
    int count = 0;
    collect_checked(root, count);
    return count;
}

// 勾选态的快照与恢复，供页面重建整棵树时保留用户勾选。
std::vector<std::string> MergeTree::checked_paths() const {
    std::vector<std::string> out;
    for (const MergeNode* node : flatten()) {
        if (node->is_dir) continue;         // 只统计文件
        if (node->checked) out.push_back(node->path);
    }
    return out;
}

int MergeTree::apply_checked_paths(const std::vector<std::string>& paths) {
    int applied = 0;
    for (const std::string& path : paths) {
        MergeNode* node = find(path);
        if (node == nullptr) continue;      // 新树中不存在该路径时跳过
        node->checked = true;
        ++applied;
    }
    return applied;
}

int MergeTree::toggle_source(int source_index, bool checked) {
    // 勾选一个源时其全部文件一起勾选
    int files = 0;
    int checked_files = 0;
    for (const MergeNode* node : flatten()) {
        if (node->source_index != source_index) continue;
        if (node->is_dir) continue;
        ++files;
    }
    // flatten 返回 const 指针，通过路径回查可变节点
    for (const MergeNode* node : flatten()) {
        if (node->source_index != source_index) continue;
        MergeNode* mutable_node = find(node->path);
        if (mutable_node == nullptr) continue;
        mutable_node->checked = checked;
        if (!mutable_node->is_dir && checked) ++checked_files;
    }
    (void)checked_files;
    return files;
}

void MergeTree::source_check_state(int source_index, int* files, int* checked_files) const {
    int total = 0;
    int on = 0;
    for (const MergeNode* node : flatten()) {
        if (node->source_index != source_index || node->is_dir) continue;
        ++total;
        if (node->checked) ++on;
    }
    if (files != nullptr) *files = total;
    if (checked_files != nullptr) *checked_files = on;
}

std::vector<const MergeNode*> MergeTree::flatten() const {
    std::vector<const MergeNode*> out;
    flatten_into(root, out);
    return out;
}

std::vector<size_t> sort_sources_by_basename(const std::vector<std::string>& paths) {
    std::vector<size_t> order(paths.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&paths](size_t a, size_t b) {
        return basename_lower(paths[a]) < basename_lower(paths[b]);
    });
    return order;
}

void FsSelection::select_all(const std::vector<std::string>& visible) {
    for (const std::string& key : visible) selected.insert(key);
}

void FsSelection::toggle(const std::string& key, bool on) {
    if (on) {
        selected.insert(key);
    } else {
        selected.erase(key);
    }
}

const std::vector<FsFormatItem>& fs_formats() {
    // 下拉顺序为 auto、六种 DB 格式和 SquashFS；值使用内部键。
    static const std::vector<FsFormatItem> items = [] {
        std::vector<FsFormatItem> out;
        out.push_back({"auto", "auto", false, true});
        const DbFormat all[] = {DbFormat::Xdb, DbFormat::Ru2947, DbFormat::Ww2947,
                                DbFormat::F2945, DbFormat::F2215, DbFormat::F11xx};
        for (DbFormat f : all) {
            out.push_back({db_format_key(f), db_format_name(f), false, false});
        }
        out.push_back({"sqfs", "SquashFS", true, false});
        return out;
    }();
    return items;
}

std::optional<DbFormat> format_key_to_db(const std::string& key) {
    // 只接受内部键，显示名不可用于解析。
    for (const FsFormatItem& item : fs_formats()) {
        if (item.is_auto || item.is_sqfs) continue;   // auto 和 sqfs 不是 DB 格式
        if (item.key == key) return db_format_from_any(key);
    }
    return std::nullopt;
}

bool format_key_is_sqfs(const std::string& key) {
    for (const FsFormatItem& item : fs_formats()) {
        if (item.is_sqfs && item.key == key) return true;
    }
    return false;
}

bool format_key_is_auto(const std::string& key) {
    for (const FsFormatItem& item : fs_formats()) {
        if (item.is_auto && item.key == key) return true;
    }
    return false;
}

namespace {
// 层数：相对路径里的 '/' 个数 + 1（root 的直接子项 = 1 层）。
int depth_of_rel(const std::string& rel) {
    int depth = 1;
    for (char c : rel) {
        if (c == '/') ++depth;
    }
    return depth;
}
}  // namespace

bool has_any_file(const std::string& root, int max_entries, std::string* error) {
    // 只判断是否存在文件，达到 max_entries 立即返回。
    std::error_code ec;
    std::vector<std::filesystem::path> stack{core::path_from_utf8(root)};
    int found = 0;
    while (!stack.empty() && found < max_entries) {
        const std::filesystem::path dir = stack.back();
        stack.pop_back();
        std::filesystem::directory_iterator it(dir, ec);
        if (ec) break;
        for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (ec) break;
            if (it->is_regular_file(ec)) {
                ++found;
                if (found >= max_entries) break;
            } else if (it->is_directory(ec)) {
                stack.push_back(it->path());
            }
        }
        if (ec) break;
    }
    if (ec && error != nullptr) *error = ec.message();
    return found > 0;
}

std::vector<TreeItem> collect_tree(const std::string& root, WalkReport* report) {
    std::vector<TreeItem> out;
    if (report != nullptr) {
        report->dirs = 0;
        report->files = 0;
        report->max_depth = 0;
        report->errors.clear();
    }
    std::error_code ec;
    const stdfs::path base = xrkit::core::path_from_utf8(root);
    if (!stdfs::is_directory(base, ec)) {
        // 目录不可读时报告错误，不静默返回空。
        if (report != nullptr) {
            report->errors.push_back(root + " | 不是可读目录" +
                                     (ec ? "（" + ec.message() + "）" : "（路径不存在或不是目录）"));
        }
        return out;
    }
    for (stdfs::recursive_directory_iterator it(base, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            // 遍历中断时报告原因
            if (report != nullptr) {
                report->errors.push_back(core::path_to_utf8(it->path()) +
                                         " | 遍历中断：" + ec.message());
            }
            break;
        }
        const stdfs::path rel = stdfs::relative(it->path(), base, ec);
        if (ec) {
            if (report != nullptr) {
                report->errors.push_back(core::path_to_utf8(it->path()) +
                                         " | 取相对路径失败：" + ec.message());
            }
            ec.clear();
            continue;
        }
        std::error_code dir_ec;
        const bool is_dir = it->is_directory(dir_ec);
        TreeItem item;
        item.path = core::path_to_utf8(rel);
        item.is_dir = is_dir;
        if (!item.is_dir) item.source_path = core::path_to_utf8(it->path());
        if (report != nullptr) {
            if (item.is_dir) {
                ++report->dirs;
            } else {
                ++report->files;
            }
            report->max_depth = std::max(report->max_depth, depth_of_rel(item.path));
        }
        out.push_back(std::move(item));
    }
    std::sort(out.begin(), out.end(),
              [](const TreeItem& a, const TreeItem& b) { return a.path < b.path; });
    return out;
}

bool is_package_file_name(const std::string& path) {
    // 识别 .db、.sq 和 .xdb 开头的包文件名。
    const std::string name = basename_lower(path);
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) return false;
    const std::string tail = name.substr(dot + 1);
    return tail.rfind("db", 0) == 0 || tail.rfind("sq", 0) == 0 || tail.rfind("xdb", 0) == 0;
}

PackCollectResult collect_pack_files(const std::string& base,
                                     const std::vector<std::string>& roots) {
    PackCollectResult out;
    std::set<std::string> have;   // 相对路径去重
    std::set<std::string> dirs;   // 扫描到的目录，用于统计空目录
    std::error_code ec;
    const stdfs::path base_path = base.empty() ? stdfs::path() : core::path_from_utf8(base);
    const auto rel_of = [&base_path](const stdfs::path& p) -> std::string {
        if (base_path.empty()) return core::path_to_utf8(p.filename());
        const stdfs::path relative = p.lexically_relative(base_path);
        const std::string text = core::path_to_utf8(relative);
        if (relative.empty() || text.rfind("..", 0) == 0) return std::string();
        return text;
    };
    for (const std::string& root : roots) {
        const stdfs::path root_path = core::path_from_utf8(root);
        std::vector<stdfs::path> files;
        if (stdfs::is_directory(root_path, ec)) {
            for (stdfs::recursive_directory_iterator it(root_path, ec), end; it != end;
                 it.increment(ec)) {
                if (ec) break;
                if (it->is_regular_file(ec)) {
                    files.push_back(it->path());
                } else if (it->is_directory(ec)) {
                    // 记录目录用于统计空目录
                    std::string rel = rel_of(it->path());
                    for (char& c : rel) {
                        if (c == '\\') c = '/';
                    }
                    if (!rel.empty()) dirs.insert(rel);
                }
            }
        } else if (stdfs::is_regular_file(root_path, ec)) {
            files.push_back(root_path);
        }
        std::sort(files.begin(), files.end());
        for (const stdfs::path& file : files) {
            if (is_package_file_name(core::path_to_utf8(file))) {
                ++out.skipped_package_files;   // 包文件不参与封包
                continue;
            }
            std::string rel = rel_of(file);
            if (rel.empty()) {
                if (base_path.empty()) continue;
                ++out.skipped_outside_base;   // 不在 base 之下，跳过并计数
                continue;
            }
            if (!have.insert(rel).second) continue;
            out.items.push_back({rel, core::path_to_utf8(file)});
        }
    }
    std::sort(out.items.begin(), out.items.end(),
              [](const PackFileItem& a, const PackFileItem& b) { return a.rel < b.rel; });

    // 统计没有任何文件的空目录，交给调用方报告。
    {
        std::set<std::string> with_files;
        for (const PackFileItem& item : out.items) {
            std::string p = item.rel;
            for (char& c : p) {
                if (c == '\\') c = '/';
            }
            for (size_t pos = p.rfind('/'); pos != std::string::npos;) {
                with_files.insert(p.substr(0, pos));
                if (pos == 0) break;
                pos = p.rfind('/', pos - 1);
            }
        }
        for (const std::string& dir : dirs) {
            if (with_files.count(dir) == 0) ++out.skipped_empty_dirs;
        }
    }
    return out;
}

std::vector<EntryInfo> loose_entries(const std::string& root, std::string& error,
                                       LooseInfo* info) {
    error.clear();
    std::vector<EntryInfo> out;
    std::error_code ec;
    const std::filesystem::path base = core::path_from_utf8(root);
    if (!std::filesystem::is_directory(base, ec)) {
        error = "散装层根目录不存在：" + root;
        return out;
    }
    // 不跟随软链接和 junction，并限制最大深度和条目数。
    constexpr int kMaxDepth = 32;        // 深度上限（正常游戏目录远小于此；到顶必是环或病态）
    constexpr size_t kMaxEntries = 200000;   // 条数上限（防"目录级炸弹"把内存吃光）
    bool truncated = false;
    int max_depth_hit = 0;
    // 递归收集：目录也算条目（与包侧同形）；每层按字节序排，保证渲染确定性
    std::vector<std::filesystem::path> dirs{base};
    std::vector<std::string> rels{""};
    std::vector<int> depths{1};
    while (!dirs.empty()) {
        const std::filesystem::path dir = dirs.back();
        const std::string rel = rels.back();
        const int depth = depths.back();
        dirs.pop_back();
        rels.pop_back();
        depths.pop_back();
        std::vector<std::string> names;
        for (std::filesystem::directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            names.push_back(core::path_to_utf8(it->path().filename()));
        }
        std::sort(names.begin(), names.end());
        for (const std::string& name : names) {
            if (out.size() >= kMaxEntries) {
                truncated = true;
                break;
            }
            const std::filesystem::path full = dir / core::path_from_utf8(name);
            const std::string child = rel.empty() ? name : rel + "/" + name;
            // 链接作为条目报告，不递归进入
            const bool linked = is_link_or_junction(full);
            const bool is_dir = !linked && std::filesystem::is_directory(full, ec);
            uint64_t size = 0;
            if (!is_dir && !linked) {
                const auto bytes = std::filesystem::file_size(full, ec);
                size = ec ? 0 : static_cast<uint64_t>(bytes);
            }
            out.emplace_back(child, is_dir, size);   // 一并输出条目大小
            if (linked) continue;                    // 不进入链接
            if (is_dir) {
                if (depth >= kMaxDepth) {            // 达到深度上限时停止并记录
                    truncated = true;
                    max_depth_hit = std::max(max_depth_hit, depth);
                    continue;
                }
                dirs.push_back(full);
                rels.push_back(child);
                depths.push_back(depth + 1);
            }
        }
    }
    std::sort(out.begin(), out.end());
    // 截断状态通过 LooseInfo::truncated 返回，error 只表示读取失败。
    if (truncated) {
        std::string reason = "条目表已截断：";
        if (out.size() >= kMaxEntries) {
            reason += "条数到上限（" + std::to_string(kMaxEntries) + " 条）";
        } else {
            reason += "目录深度到上限（" + std::to_string(kMaxDepth) + " 层，最大到 " +
                      std::to_string(max_depth_hit) + " 层）";
        }
        reason += "；链接/联接只作为条目列出、不递归进去。";
        if (info != nullptr) {
            info->truncated = true;
            info->truncated_reason = reason;
        }
    }
    return out;
}

std::vector<EntryInfo> package_entries(const std::string& path,
                                       std::optional<DbFormat> db_fallback,
                                       std::string& error,
                                       const plugin::Registry* registry,
                                       DbReadInfo* read_info) {
    // 每次引擎操作结束时清理解密临时文件。
    const xrkit::plugin::DecryptSessionScope decrypt_session_scope;
    error.clear();
    std::vector<EntryInfo> out;
    // 读取信息先清零，未填写表示没有发生整包读。
    if (read_info != nullptr) *read_info = DbReadInfo{};

    // 解密闸门由 CLI 和 GUI 共用；没有解密器时 source 等于 path。
    const plugin::DecryptGateResult gate = plugin::gate_active_read(path, registry);
    if (!gate.ok) {
        error = gate.error;   // 错误文案由调用方决定如何显示
        return out;
    }
    const std::string& source = gate.used_plugin ? gate.path : path;

    // ① 先读取 96 字节超块判断 SquashFS
    SuperBlock super;
    std::string super_error;
    if (read_superblock(source, super, super_error)) {
        // 向下传递同一份注册表，避免内层再次查询全局钩子
        const ListResult listed = list_entries(source, registry);
        if (!listed.ok) {
            error = listed.error.empty() ? std::string("读不出 SquashFS 条目表") : listed.error;
            return out;
        }
        out.reserve(listed.entries.size());
        for (const Entry& entry : listed.entries) {
            out.emplace_back(entry.path, entry.is_dir, entry.size);   // SquashFS 的 Entry.size
        }
        return out;
    }

    // ② DB 条目表位于文件尾部，使用 seek 读取块头和尾部 HEADER。
    const DbListing listed = list_db_seek(source, db_fallback, registry);
    // 输出读取诊断：HEADER 字节数、是否使用 seek 以及整包读原因。
    if (read_info != nullptr) {
        read_info->header_bytes = listed.header_bytes;
        read_info->used_seek = listed.used_seek;
        read_info->whole_file_reason = listed.whole_file_reason;
        read_info->ambiguous = listed.ambiguous;
    }
    if (!listed.ok) {
        error = listed.error;
        return out;
    }
    out.reserve(listed.entries.size());
    for (const DbEntry& entry : listed.entries) {
        out.emplace_back(entry.path, entry.is_dir, entry.size_real);   // DB 的 size_real（未压缩长度）
    }
    return out;
}

}  // namespace xrkit::engine::fs

// 模块在编探针：probe_fs 能链接成功即表示该模块已包含在二进制中。
// 返回本文件内的常量，不复用其它模块的符号。
extern "C" const char* xrkit_engine_probe_fs_tag() { return "xrkit-engine-module-fs"; }

namespace xrkit::engine {
const char* probe_fs() { return xrkit_engine_probe_fs_tag(); }
}  // namespace xrkit::engine

