// xrkit::engine::text —— 编码转换页的批处理层实现（口径与出处见 batch.h 的头注释）。
//
// 这里刻意**没有**任何 `recursive_directory_iterator`：目录遍历全部转调
// `engine::fs::collect_tree()`（仓库里已有的那一份，自带 `WalkReport` 台账）。

#include "xrkit/engine/text/batch.h"

#include "xrkit/core/path.h"
#include "xrkit/engine/fs/overlay.h"
#include "xrkit/engine/text/convert.h"
#include "xrkit/engine/text/encoding.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace xrkit::engine::text {
namespace {

namespace stdfs = std::filesystem;
namespace efs = xrkit::engine::fs;

char lower_ascii_char(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lower_ascii(const std::string& text) {
    std::string out = text;
    for (char& c : out) c = lower_ascii_char(c);
    return out;
}

bool ends_with_ci(const std::string& text, const std::string& tail) {
    if (tail.size() > text.size()) return false;
    const size_t off = text.size() - tail.size();
    for (size_t i = 0; i < tail.size(); ++i) {
        if (lower_ascii_char(text[off + i]) != lower_ascii_char(tail[i])) return false;
    }
    return true;
}

std::string basename_of(const std::string& rel) {
    const size_t slash = rel.find_last_of("/\\");
    return slash == std::string::npos ? rel : rel.substr(slash + 1);
}

std::string dirname_of(const std::string& rel) {
    const size_t slash = rel.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : rel.substr(0, slash);
}

int depth_of(const std::string& rel) {
    int depth = 1;
    for (char c : rel) {
        if (c == '/' || c == '\\') ++depth;
    }
    return depth;
}

// 相对路径中是否包含指定段名。
bool has_segment(const std::string& rel, const std::string& segment) {
    if (segment.empty()) return false;
    size_t pos = 0;
    while (pos <= rel.size()) {
        const size_t slash = rel.find_first_of("/\\", pos);
        const std::string seg =
            rel.substr(pos, (slash == std::string::npos ? rel.size() : slash) - pos);
        if (seg == segment) return true;
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return false;
}

std::vector<std::string> split_patterns(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t comma = text.find(',', pos);
        std::string item =
            text.substr(pos, (comma == std::string::npos ? text.size() : comma) - pos);
        // 去除首尾空白，空项丢弃。
        const size_t b = item.find_first_not_of(" \t\r\n");
        const size_t e = item.find_last_not_of(" \t\r\n");
        item = (b == std::string::npos) ? std::string() : item.substr(b, e - b + 1);
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return out;
}

// 路径拼接统一使用 /，在 Windows 上同样有效。
std::string join_path(const std::string& dir, const std::string& rel) {
    if (dir.empty()) return rel;
    std::string out = dir;
    const char last = out.back();
    if (last != '/' && last != '\\') out.push_back('/');
    std::string tail = rel;
    for (char& c : tail) {
        if (c == '\\') c = '/';
    }
    return out + tail;
}

// fnmatch 风格通配符匹配（*、?、[seq]），大小写不敏感。
bool fnmatch_ci(const std::string& pat, size_t pi, const std::string& text, size_t ti) {
    while (pi < pat.size()) {
        const char pc = pat[pi];
        if (pc == '*') {
            while (pi < pat.size() && pat[pi] == '*') ++pi;
            if (pi == pat.size()) return true;
            for (size_t k = ti;; ++k) {
                if (fnmatch_ci(pat, pi, text, k)) return true;
                if (k >= text.size()) return false;
            }
        }
        if (pc == '?') {
            if (ti >= text.size()) return false;
            ++pi;
            ++ti;
            continue;
        }
        if (pc == '[') {
            if (ti >= text.size()) return false;
            size_t k = pi + 1;
            bool negate = false;
            if (k < pat.size() && (pat[k] == '!' || pat[k] == '^')) {
                negate = true;
                ++k;
            }
            bool hit = false;
            bool first = true;
            while (k < pat.size() && (pat[k] != ']' || first)) {
                first = false;
                if (k + 2 < pat.size() && pat[k + 1] == '-' && pat[k + 2] != ']') {
                    if (text[ti] >= pat[k] && text[ti] <= pat[k + 2]) hit = true;
                    k += 3;
                } else {
                    if (text[ti] == pat[k]) hit = true;
                    ++k;
                }
            }
            if (k >= pat.size()) {
                // 未闭合的 [ 按字面量处理。
                if (text[ti] != pc) return false;
                ++pi;
                ++ti;
                continue;
            }
            ++k;  // 跳过 ']'
            if (hit == negate) return false;
            pi = k;
            ++ti;
            continue;
        }
        if (ti >= text.size() || pc != text[ti]) return false;
        ++pi;
        ++ti;
    }
    return ti == text.size();
}

bool hard_match(const std::string& pattern, const std::string& text) {
    return fnmatch_ci(lower_ascii(pattern), 0, lower_ascii(text), 0);
}

double seconds_since(const std::chrono::steady_clock::time_point& start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

bool glob_match(const std::string& pattern, const std::string& text) {
    // 空模式不匹配任何内容。
    if (pattern.empty()) return false;
    return hard_match(pattern, text);
}

bool is_excluded(const std::string& rel_path, const std::string& file_name,
                 const std::string& patterns) {
    const std::vector<std::string> pats = split_patterns(patterns);
    if (pats.empty()) return false;
    std::string rel_bs = rel_path;
    for (char& c : rel_bs) {
        if (c == '/') c = '\\';
    }
    for (const std::string& pattern : pats) {
        if (hard_match(pattern, file_name)) return true;
        if (hard_match(pattern, rel_path)) return true;
        if (rel_bs != rel_path && hard_match(pattern, rel_bs)) return true;
        // 去掉 * 后按大小写敏感的子串匹配，同时尝试两种分隔符。
        std::string stripped;
        for (char c : pattern) {
            if (c != '*') stripped.push_back(c);
        }
        if (!stripped.empty() &&
            (rel_path.find(stripped) != std::string::npos ||
             rel_bs.find(stripped) != std::string::npos)) {
            return true;
        }
    }
    return false;
}

std::vector<CollectedFile> collect_files(const std::string& root, const CollectOptions& opt,
                                        CollectReport* report) {
    std::vector<CollectedFile> out;
    if (report != nullptr) *report = CollectReport{};

    efs::WalkReport walk;
    const std::vector<efs::TreeItem> items = efs::collect_tree(root, &walk);
    if (report != nullptr) {
        report->depth = walk.max_depth;
        report->dirs = walk.dirs;
        report->files_seen = walk.files;
        report->errors = walk.errors;
    }

    for (const efs::TreeItem& item : items) {
        if (item.is_dir) continue;
        const std::string rel = item.path;
        const std::string name = basename_of(rel);
        const int depth = depth_of(rel);
        // 备份目录内的文件和 .bak 文件先跳过，再判断递归深度。
        if (has_segment(dirname_of(rel), opt.backup_dirname) ||
            ends_with_ci(name, opt.backup_suffix)) {
            if (report != nullptr) ++report->skipped_backup;
            continue;
        }
        // 非递归模式只处理根目录下的文件。
        if (!opt.recursive && depth > 1) {
            if (report != nullptr) ++report->skipped_depth;
            continue;
        }
        // ④ 后缀白名单
        if (!opt.extensions.empty()) {
            bool wanted = false;
            for (const std::string& ext : opt.extensions) {
                if (ends_with_ci(name, ext)) {
                    wanted = true;
                    break;
                }
            }
            if (!wanted) {
                if (report != nullptr) ++report->skipped_ext;
                continue;
            }
        }
        // ⑤ 排除模式
        if (is_excluded(rel, name, opt.exclude_patterns)) {
            if (report != nullptr) {
                ++report->skipped_excluded;
                report->excluded.push_back(rel);
            }
            continue;
        }
        out.push_back(CollectedFile{rel, item.source_path});
    }
    if (report != nullptr) report->selected = static_cast<int>(out.size());
    return out;
}

std::string backup_path_for(const std::string& original, const std::string& source_root,
                           const std::string& backup_dirname, const std::string& backup_suffix,
                           std::string* error) {
    if (error != nullptr) error->clear();
    if (source_root.empty()) {
        if (error != nullptr) *error = "未选择源目录";
        return {};
    }
    const stdfs::path root = xrkit::core::path_from_utf8(source_root);
    const stdfs::path orig = xrkit::core::path_from_utf8(original);
    std::error_code ec;
    stdfs::path rel = stdfs::relative(orig, root, ec);
    std::string rel_text;
    if (ec) {
        ec.clear();
        rel_text = xrkit::core::path_to_utf8(orig.filename());
    } else {
        rel_text = xrkit::core::path_to_utf8(rel);
    }
    // 相对路径为空或以 .. 开头时退回文件名。
    if (rel_text.empty() || rel_text.rfind("..", 0) == 0) {
        rel_text = xrkit::core::path_to_utf8(orig.filename());
    }
    if (rel_text.empty()) {
        if (error != nullptr) *error = "算不出相对路径：" + original;
        return {};
    }
    return join_path(join_path(source_root, backup_dirname), rel_text) + backup_suffix;
}

BackupOutcome backup_file(const std::string& original, const std::string& source_root,
                          const std::string& backup_dirname, const std::string& backup_suffix) {
    BackupOutcome out;
    std::string error;
    out.path = backup_path_for(original, source_root, backup_dirname, backup_suffix, &error);
    if (out.path.empty()) {
        out.error = error.empty() ? "算不出备份路径" : error;
        return out;
    }
    const stdfs::path target = xrkit::core::path_from_utf8(out.path);
    std::error_code ec;
    if (stdfs::exists(target, ec)) {
        out.ok = true;
        out.existed = true;  // 已有备份不覆盖
        out.bytes = stdfs::file_size(target, ec);
        return out;
    }
    ec.clear();
    stdfs::create_directories(target.parent_path(), ec);
    if (ec) {
        out.error = "建备份目录失败：" + ec.message();
        return out;
    }
    ec.clear();
    stdfs::copy_file(xrkit::core::path_from_utf8(original), target, stdfs::copy_options::none, ec);
    if (ec) {
        out.error = "复制失败：" + ec.message();
        return out;
    }
    ec.clear();
    out.bytes = stdfs::file_size(target, ec);
    out.ok = true;
    return out;
}

namespace {

std::string backup_root_of(const BackupTaskOptions& opt) {
    return join_path(opt.source_root, opt.backup_dirname);
}

// 列可恢复/可清空的 .bak（后缀白名单与页面的"扩展名"框同源）。
std::vector<std::pair<std::string, std::string>> list_bak_files(const BackupTaskOptions& opt,
                                                               int* depth,
                                                               std::vector<std::string>* errors) {
    std::vector<std::pair<std::string, std::string>> out;  // {本机路径, 相对备份根的路径}
    const std::string backup_root = backup_root_of(opt);
    efs::WalkReport walk;
    const std::vector<efs::TreeItem> items = efs::collect_tree(backup_root, &walk);
    if (depth != nullptr) *depth = walk.max_depth;
    if (errors != nullptr) *errors = walk.errors;
    for (const efs::TreeItem& item : items) {
        if (item.is_dir) continue;
        if (!opt.recursive && depth_of(item.path) > 1) continue;
        bool wanted = false;
        for (const std::string& ext : opt.extensions) {
            if (ends_with_ci(item.path, ext + opt.backup_suffix)) {
                wanted = true;
                break;
            }
        }
        if (!wanted) continue;
        out.emplace_back(item.source_path, item.path);
    }
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });
    return out;
}

}  // namespace

BackupTaskResult restore_backups(const BackupTaskOptions& opt, const BatchHooks& hooks) {
    BackupTaskResult result;
    auto say = [&hooks](const std::string& text) {
        if (hooks.message) hooks.message(text);
    };
    if (opt.source_root.empty()) {
        result.errors.push_back("未选择源目录");
        say("[恢复失败] 未选择源目录");
        return result;
    }
    const std::string backup_root = backup_root_of(opt);
    std::error_code ec;
    if (!stdfs::is_directory(xrkit::core::path_from_utf8(backup_root), ec)) {
        // 未找到 backup 目录时明确报告。
        result.dir_missing = true;
        say("未找到 backup 目录：" + backup_root);
        return result;
    }
    if (opt.extensions.empty()) {
        result.errors.push_back("请输入文件扩展名，例如 .xml,.txt");
        say("[恢复失败] 请输入文件扩展名，例如 .xml,.txt");
        return result;
    }
    const auto files = list_bak_files(opt, &result.depth, &result.errors);
    for (const std::string& e : result.errors) say("[遍历] " + e);
    result.total = static_cast<int>(files.size());
    if (result.total == 0) {
        say("未找到 .bak 备份文件");
        return result;
    }
    if (hooks.progress) hooks.progress(0, result.total);
    for (const auto& [bak, rel] : files) {
        if (hooks.should_stop && hooks.should_stop()) {
            result.cancelled = true;
            result.stop_reason = "已取消：在文件边界停下（已恢复 " + std::to_string(result.ok) +
                                 " / 共 " + std::to_string(result.total) + " 个，失败 " +
                                 std::to_string(result.failed) + " 个）";
            say(result.stop_reason);
            break;
        }
        if (hooks.gate && !hooks.gate()) {
            result.cancelled = true;
            result.stop_reason = "已取消：在文件边界停下（已恢复 " + std::to_string(result.ok) +
                                 " / 共 " + std::to_string(result.total) + " 个）";
            say(result.stop_reason);
            break;
        }
        BackupItemResult item;
        item.bak = bak;
        // 去掉 .bak 后缀，还原原文件路径。
        std::string inner = rel;
        if (ends_with_ci(inner, opt.backup_suffix)) {
            inner = inner.substr(0, inner.size() - opt.backup_suffix.size());
        }
        item.target = join_path(opt.source_root, inner);
        std::error_code local_ec;
        if (!stdfs::exists(xrkit::core::path_from_utf8(item.target), local_ec)) {
            item.error = "原文件不存在：" + item.target;
            ++result.failed;
            say("[恢复失败] " + basename_of(bak) + " | " + item.error);
            result.items.push_back(std::move(item));
            continue;
        }
        local_ec.clear();
        stdfs::copy_file(xrkit::core::path_from_utf8(bak), xrkit::core::path_from_utf8(item.target),
                         stdfs::copy_options::overwrite_existing, local_ec);
        if (local_ec) {
            item.error = "复制失败：" + local_ec.message();
            ++result.failed;
            say("[恢复失败] " + basename_of(bak) + " | " + item.error);
        } else {
            item.ok = true;
            ++result.ok;
            say("[恢复] " + basename_of(bak) + " → " + item.target);
        }
        result.items.push_back(std::move(item));
        if (hooks.progress) hooks.progress(result.ok + result.failed, result.total);
    }
    if (!result.cancelled) {
        say("恢复结束：成功 " + std::to_string(result.ok) + " / 失败 " +
            std::to_string(result.failed) + " / 候选 " + std::to_string(result.total));
    }
    return result;
}

BackupTaskResult clear_backups(const BackupTaskOptions& opt, const BatchHooks& hooks) {
    BackupTaskResult result;
    auto say = [&hooks](const std::string& text) {
        if (hooks.message) hooks.message(text);
    };
    if (opt.source_root.empty()) {
        result.errors.push_back("未选择源目录");
        say("[清空失败] 未选择源目录");
        return result;
    }
    const std::string backup_root = backup_root_of(opt);
    std::error_code ec;
    if (!stdfs::is_directory(xrkit::core::path_from_utf8(backup_root), ec)) {
        result.dir_missing = true;
        say("未找到 backup 目录：" + backup_root);
        return result;
    }
    if (opt.extensions.empty()) {
        result.errors.push_back("请输入文件扩展名，例如 .xml,.txt");
        say("[清空失败] 请输入文件扩展名，例如 .xml,.txt");
        return result;
    }
    const auto files = list_bak_files(opt, &result.depth, &result.errors);
    for (const std::string& e : result.errors) say("[遍历] " + e);
    result.total = static_cast<int>(files.size());
    if (result.total == 0) {
        say("未找到 .bak 备份文件");
        return result;
    }
    for (const auto& [bak, rel] : files) {
        if (hooks.should_stop && hooks.should_stop()) {
            result.cancelled = true;
            result.stop_reason = "已取消：在文件边界停下（已删除 " + std::to_string(result.ok) +
                                 " / 共 " + std::to_string(result.total) + " 个，失败 " +
                                 std::to_string(result.failed) + " 个）";
            say(result.stop_reason);
            break;
        }
        if (hooks.gate && !hooks.gate()) {
            result.cancelled = true;
            result.stop_reason = "已取消：在文件边界停下（已删除 " + std::to_string(result.ok) +
                                 " / 共 " + std::to_string(result.total) + " 个）";
            say(result.stop_reason);
            break;
        }
        BackupItemResult item;
        item.bak = bak;
        std::error_code local_ec;
        const bool removed = stdfs::remove(xrkit::core::path_from_utf8(bak), local_ec);
        if (local_ec || !removed) {
            item.error = local_ec ? ("删除失败：" + local_ec.message()) : "删除失败：文件不存在";
            ++result.failed;
            say("[删除失败] " + basename_of(bak) + " | " + item.error);
        } else {
            item.ok = true;
            ++result.ok;
            say("[删除备份] " + basename_of(bak) + " → " + bak);
        }
        result.items.push_back(std::move(item));
        if (hooks.progress) hooks.progress(result.ok + result.failed, result.total);
    }
    if (!result.cancelled) {
        say("清空结束：成功 " + std::to_string(result.ok) + " / 失败 " +
            std::to_string(result.failed) + " / 候选 " + std::to_string(result.total));
    }
    return result;
}

std::string format_duration(double seconds) {
    if (seconds < 0) seconds = 0;
    long long total = static_cast<long long>(seconds);
    const long long days = total / 86400;
    total %= 86400;
    const long long hours = total / 3600;
    const long long minutes = (total % 3600) / 60;
    const long long secs = total % 60;
    char buf[64];
    // 时间格式：H:MM:SS；跨天时附加 “N day,” 前缀。
    if (days > 0) {
        std::snprintf(buf, sizeof(buf), "%lld day%s, %lld:%02lld:%02lld", days,
                      days == 1 ? "" : "s", hours, minutes, secs);
    } else {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", hours, minutes, secs);
    }
    return buf;
}

bool write_stats_csv(const std::string& path, const ConvertStats& stats, std::string* error) {
    std::ofstream out(xrkit::core::path_from_utf8(path), std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error != nullptr) *error = "写不出文件：" + path;
        return false;
    }
    // CSV 使用 UTF-8 BOM。
    static const char kBom[] = "\xEF\xBB\xBF";
    out.write(kBom, 3);
    out << "编码转换统计报告\n";
    out << "生成时间," << stats.generated_at << "\n";
    out << "源目录/文件," << stats.source << "\n";
    out << "处理模式," << (stats.single_file ? "单个文件" : "文件夹") << "\n";
    out << "输出目录," << (stats.output_dir.empty() ? "原地转换" : stats.output_dir) << "\n";
    out << "源编码," << stats.source_enc << "\n";
    out << "目标编码," << stats.target_enc << "\n";
    out << "候选文件数," << stats.candidates << "\n";
    out << "已处理," << stats.processed << "\n";
    out << "成功转换," << stats.success << "\n";
    out << "跳过文件," << stats.skipped << "\n";
    out << "失败文件," << stats.failed << "\n";
    out << "耗时," << stats.duration << "\n";
    out.flush();
    if (!out) {
        if (error != nullptr) *error = "写入中途失败：" + path;
        return false;
    }
    if (error != nullptr) error->clear();
    return true;
}

BatchOutcome convert_batch(const BatchOptions& opt, const BatchHooks& hooks) {
    BatchOutcome out;
    const auto started = std::chrono::steady_clock::now();
    auto say = [&hooks](const std::string& text) {
        if (hooks.message) hooks.message(text);
    };

    const stdfs::path src_path = xrkit::core::path_from_utf8(opt.source);
    std::error_code ec;
    const bool is_file = stdfs::is_regular_file(src_path, ec);
    ec.clear();
    const bool is_dir = !is_file && stdfs::is_directory(src_path, ec);

    std::vector<CollectedFile> files;
    if (is_file) {
        out.single_file = true;
        out.collect.depth = 1;
        out.collect.files_seen = 1;
        const std::string name = xrkit::core::path_to_utf8(src_path.filename());
        if (is_excluded(name, name, opt.exclude_patterns)) {
            ++out.collect.skipped_excluded;
            out.collect.excluded.push_back(name);
            say("[排除] " + name + "（命中排除模式）");
        } else {
            // 单文件路径也要转为绝对路径，否则备份根取父目录时可能为空。
            std::error_code abs_ec;
            const stdfs::path abs_src = stdfs::absolute(src_path, abs_ec);
            const std::string full = abs_ec
                                        ? opt.source
                                        : xrkit::core::path_to_utf8(abs_src);
            files.push_back(CollectedFile{name, full});
            out.collect.selected = 1;
        }
    } else if (is_dir) {
        CollectOptions co;
        co.extensions = opt.extensions;
        co.recursive = opt.recursive;
        co.exclude_patterns = opt.exclude_patterns;
        co.backup_dirname = opt.backup_dirname;
        co.backup_suffix = opt.backup_suffix;
        files = collect_files(opt.source, co, &out.collect);
    } else {
        out.collect.errors.push_back(opt.source + " | 既不是文件也不是目录");
        say("[错误] 源路径既不是文件也不是目录：" + opt.source);
        out.duration = format_duration(seconds_since(started));
        out.exit_code = 2;
        return out;
    }

    // 扫描台账：递归深度、扫描数量以及每类跳过原因。
    std::string scan = out.single_file
                           ? "扫描：单个文件"
                           : ("扫描：递归 " + std::to_string(out.collect.depth) + " 层，目录 " +
                              std::to_string(out.collect.dirs) + " 个，文件 " +
                              std::to_string(out.collect.files_seen) + " 个");
    scan += " ⇒ 选中 " + std::to_string(out.collect.selected);
    scan += "，后缀不符 " + std::to_string(out.collect.skipped_ext);
    scan += "，命中排除 " + std::to_string(out.collect.skipped_excluded);
    scan += "，备份区跳过 " + std::to_string(out.collect.skipped_backup);
    if (out.collect.skipped_depth > 0) {
        scan += "，只扫顶层挡掉 " + std::to_string(out.collect.skipped_depth);
    }
    if (!out.collect.errors.empty()) {
        scan += "，遍历错误 " + std::to_string(out.collect.errors.size());
    }
    say(scan);
    for (const std::string& e : out.collect.errors) say("[遍历] " + e);
    for (const std::string& e : out.collect.excluded) say("[排除] " + e);

    out.candidates = static_cast<int>(files.size());
    if (hooks.progress) hooks.progress(0, out.candidates);
    if (files.empty()) {
        say("没找到可转换的文件");
        out.duration = format_duration(seconds_since(started));
        out.exit_code = out.collect.errors.empty() ? 0 : 1;
        return out;
    }

    std::vector<CollectedFile> deferred_files;
    std::map<std::string, int> single_counts;
    const auto is_single_byte_encoding = [](const std::string& e) {
        return e == "windows-1251" || e == "windows-1252" || e == "latin-1" ||
               e == "iso-8859-1";
    };

    // 短文本且声明/统计冲突的文件先挂起，整批结束后按同字节编码多数回填；
    // 没有单字节证据时使用 UTF-8。
    const auto process_file = [&](const CollectedFile& file, const std::string& forced_enc,
                                  bool resolving) -> bool {
        if (hooks.should_stop && hooks.should_stop()) {
            out.cancelled = true;
            out.stop_reason = "已取消：在文件边界停下（已处理 " + std::to_string(out.processed) +
                              " / " + std::to_string(out.candidates) + " 个文件，失败 " +
                              std::to_string(out.failed) + " 个；已转换的产物都已完整落盘）";
            say(out.stop_reason);
            return true;
        }
        if (hooks.gate && !hooks.gate()) {
            out.cancelled = true;
            out.stop_reason = "已取消：在文件边界停下（已处理 " + std::to_string(out.processed) +
                              " / " + std::to_string(out.candidates) + " 个文件）";
            say(out.stop_reason);
            return true;
        }
        const std::string name = basename_of(file.rel);

        // 原地转换且启用备份时，在写盘前逐文件备份。
        if (opt.output_dir.empty() && opt.backup) {
            // 单文件模式下备份根使用文件所在目录，而不是文件路径本身。
            const std::string backup_root =
                out.single_file
                    ? xrkit::core::path_to_utf8(
                          xrkit::core::path_from_utf8(file.full).parent_path())
                    : opt.source;
            const BackupOutcome b =
                backup_file(file.full, backup_root, opt.backup_dirname, opt.backup_suffix);
            if (!b.ok) {
                ++out.backup_failed;
                say("[备份失败] " + name + " | " + b.error);
            } else if (b.existed) {
                ++out.backup_existed;
                say("[备份跳过] " + name + " 已存在备份文件：" + b.path);
            } else {
                ++out.backed_up;
                say("[备份] " + name + " → " + b.path);
            }
        }

        std::string target;
        if (!opt.output_dir.empty()) {
            target = join_path(opt.output_dir, file.rel);
            const stdfs::path parent = xrkit::core::path_from_utf8(target).parent_path();
            std::error_code mk;
            stdfs::create_directories(parent, mk);
            if (mk) {
                ++out.failed;
                ++out.processed;
                say("[失败] " + name + " | 建输出目录失败：" + mk.message());
                return false;
            }
        }

        ConvertOptions co;
        co.source_encoding = forced_enc.empty() ? opt.source_encoding : forced_enc;
        co.target_encoding = opt.target_encoding;
        co.to_output_dir = !opt.output_dir.empty();
        const ConvertOutcome r = convert_file(file.full, target, co);

        if (r.defer_encoding && !resolving) {
            deferred_files.push_back(file);
            ++out.deferred;
            ++out.processed;
            say("[延迟] " + name + " | 短文本且声明/统计冲突，先跳过，整批结束后按多数编码回填");
            if (hooks.progress) hooks.progress(out.processed, out.candidates);
            return false;
        }
        if (r.defer_encoding && resolving) {
            ++out.failed;
            say("[失败] " + name + " | 回填后仍无法判定编码");
            return false;
        }
        if (r.user_cancelled) {
            out.cancelled = true;
            out.stop_reason = "已取消：你在编码确认里点了取消（已处理 " +
                              std::to_string(out.processed) + " / " +
                              std::to_string(out.candidates) + " 个文件；**后面的一个都没转**）";
            say(out.stop_reason);
            return true;
        }
        if (r.needs_confirm) {
            out.needs_confirm = true;
            out.confirm_path = file.full;
            out.confirm_question = r.confirm_question;
            out.confirm_diagnostics = r.confirm_diagnostics;
            say("[需要确认] " + name + " | " + r.step_label +
                "（没有窗口可弹 ⇒ 已停下，未转换任何文件）");
            out.stop_reason = "需要用户确认编码：" + name;
            return true;
        }
        if (!r.ok) {
            ++out.failed;
        } else if (r.skipped) {
            ++out.skipped;
        } else {
            ++out.success;
        }
        if (!resolving && r.ok && !r.source_encoding.empty() &&
            is_single_byte_encoding(r.source_encoding)) {
            ++single_counts[r.source_encoding];
        }
        if (r.low_confidence) ++out.low_confidence;
        if (r.override_decl) ++out.override_decl;
        if (r.used_mismatch) ++out.used_mismatch;
        std::string line = name + " | " + r.step_label;
        if (!r.flags_label.empty()) line += " | " + r.flags_label;
        if (r.skipped) line += " | 已是目标编码";
        line += " → " + opt.target_encoding;
        if (!r.ok) line += " | 失败：" + r.error;
        if (resolving) line += " | 回填=" + forced_enc;
        say(line);
        if (!resolving) ++out.processed;
        if (hooks.progress) hooks.progress(out.processed, out.candidates);
        return false;
    };

    for (const CollectedFile& file : files) {
        if (process_file(file, std::string(), false)) break;
    }

    if (!deferred_files.empty() && !out.cancelled) {
        std::string chosen;
        int best = 0;
        for (const auto& kv : single_counts) {
            if (kv.second > best ||
                (kv.second == best && kv.first == "windows-1251" && chosen != "windows-1251")) {
                best = kv.second;
                chosen = kv.first;
            }
        }
        // 没有单字节多数样本时默认 UTF-8，不使用 windows-1251。
        if (chosen.empty()) chosen = "utf-8";
        out.deferred_encoding = chosen;
        say("延迟判定：" + std::to_string(deferred_files.size()) +
            " 个短文件；整批同字节编码多数=" +
            (best > 0 ? chosen : std::string("无单字节样本 ⇒ 无法确认，默认 UTF-8")) +
            " ⇒ 统一按 " + chosen + " 回填");
        for (const CollectedFile& file : deferred_files) {
            if (process_file(file, chosen, true)) break;
        }
    } else if (!deferred_files.empty() && out.cancelled) {
        say("延迟判定：已取消，仍有 " + std::to_string(deferred_files.size()) +
            " 个短文件未回填");
    }

    out.duration = format_duration(seconds_since(started));
    // 转换统计块；日志和导出的 CSV 共用同一组字段。
    say("候选文件总数：" + std::to_string(out.candidates));
    say("本次已处理：" + std::to_string(out.processed));
    say("成功转换：" + std::to_string(out.success));
    say("跳过文件：" + std::to_string(out.skipped));
    say("失败文件：" + std::to_string(out.failed));
    // 汇总低置信、否决声明和实际编码不一致的数量。
    say("低置信判定：" + std::to_string(out.low_confidence) + "（纯猜/无证据，逐条见上方标记）");
    say("统计否决声明：" + std::to_string(out.override_decl));
    say("判定≠实际使用编码：" + std::to_string(out.used_mismatch));
    if (opt.output_dir.empty() && opt.backup) {
        say("备份：新增 " + std::to_string(out.backed_up) + " / 已有 " +
            std::to_string(out.backup_existed) + " / 失败 " + std::to_string(out.backup_failed));
    }
    say("总耗时：" + out.duration);

    // 部分失败返回非零；需要用户确认时单独返回退出码 3，与失败区分。
    const bool bad = out.failed > 0 || out.backup_failed > 0 || !out.collect.errors.empty();
    out.exit_code = out.needs_confirm ? 3 : (bad ? 1 : 0);
    if (!bad && !out.cancelled && !out.needs_confirm) say("全部完成");
    return out;
}

}  // namespace xrkit::engine::text
