#include "xrkit/core/case_fold.h"
#include "xrkit/engine/fs/extract_tree.h"
#include "xrkit/engine/plugin/registry.h"
#include "xrkit/engine/fs/link_check.h"
#include "name_check.h"

#include "xrkit/core/atomic_write.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/fs/overlay.h"   // format_key_is_sqfs 判断 SquashFS 格式
#include "xrkit/engine/fs/squashfs.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace xrkit::engine::fs {
namespace {

namespace stdfs = std::filesystem;

constexpr const char* kRejectEmpty = "条目路径为空（或不是字符串）";
constexpr const char* kRejectAbsolute = "绝对路径 / UNC，拒绝写出";
constexpr const char* kRejectDrive = "带盘符，拒绝写出";
constexpr const char* kRejectDotDot = "分段含 ..（试图逃出输出目录）";
constexpr const char* kRejectEmptySegment = "分段剥掉尾随空格/点后为空（Windows 建不出这种名字）";
constexpr const char* kRejectColon = "分段含冒号（Windows 数据流 ADS），拒绝写出";
constexpr const char* kRejectFallback = "复核后仍不在输出目录下（含跨盘）";

// Windows 会剥掉路径组件末尾的空格和点，因此先归一化名称再判断。
// 归一后为空且原串包含点时按 .. 拒绝，纯空格时按空段拒绝。
std::string strip_trailing_dots_spaces(const std::string& seg) {
    size_t end = seg.size();
    while (end > 0 && (seg[end - 1] == ' ' || seg[end - 1] == '.')) --end;
    return seg.substr(0, end);
}

// 段里有没有点（用来区分"只剩点的变体"与"纯空格"两种空段，见上）
bool has_dot(const std::string& seg) { return seg.find('.') != std::string::npos; }

// Windows 下路径比较不区分大小写，其它平台按字节比较。
bool component_equal(const std::string& a, const std::string& b) {
#ifdef _WIN32
    // 使用 Unicode 大小写折叠比较名称
    return xrkit::core::case_fold_lower(a) == xrkit::core::case_fold_lower(b);
#else
    return a == b;
#endif
}

std::vector<std::string> split_segments(const std::string& text, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

// 产物同一性键：斜杠归一，Windows 下再折叠大小写。
std::string artifact_key(const std::string& path) {
    std::string key = path;
    for (char& c : key) {
        if (c == '\\') c = '/';
    }
#ifdef _WIN32
    // 产物同一性使用 Unicode 大小写折叠
    key = xrkit::core::case_fold_lower(key);
#endif
    return key;
}

// 产物记账器：同一落点只计一次，GUI 和 CLI 共用。
// 文件与目录分开记账，路径相同但类型不同时各计一次。
class ArtifactTally {
public:
    // 首次出现的落点返回 true，重复记录返回 false。
    bool note(const char* kind, const std::string& target_path) {
        std::string key = kind;
        key += artifact_key(target_path);
        return seen_.insert(std::move(key)).second;
    }

private:
    std::set<std::string> seen_;
};

}  // namespace

size_t unique_entry_count(const std::vector<std::string>& entry_paths) {
    // 与 `ArtifactTally` **同一把尺子**（`artifact_key`）：包内路径表里"同一条路径写了多遍"
    // ⇒ 产物只有一份 ⇒ 报数只算一份。`--dump` **不**走这里（协议层要忠实报记录数）。
    std::set<std::string> seen;
    for (const std::string& p : entry_paths) seen.insert(artifact_key(p));
    return seen.size();
}

namespace {

// ⑤ 的兜底复核：joined 必须**逐组件**以 root 开头（不是字符串前缀比对 ——
// `C:\out` 与 `C:\out2` 是字符串前缀关系但不是同一棵树）。
bool is_within(const stdfs::path& root, const stdfs::path& joined) {
    std::vector<std::string> r;
    std::vector<std::string> j;
    for (const auto& part : root) r.push_back(xrkit::core::path_to_utf8(part));
    for (const auto& part : joined) j.push_back(xrkit::core::path_to_utf8(part));
    if (j.size() < r.size()) return false;
    for (size_t i = 0; i < r.size(); ++i) {
        if (!component_equal(r[i], j[i])) return false;
    }
    return true;
}

}  // namespace

// 落盘前检查真实文件系统：从输出根到落点逐段确认没有软链接或重解析点。
//
// 使用 lexically_relative 和逐段 symlink_status 检查，不解析真实路径。
// 落点本身是软链接时同样拒绝。
std::string refuse_if_link_traversed(const std::string& out_root, const std::string& target_utf8) {
    std::error_code ec;
    const stdfs::path root =
        stdfs::absolute(xrkit::core::path_from_utf8(out_root), ec).lexically_normal();
    const stdfs::path target =
        stdfs::absolute(xrkit::core::path_from_utf8(target_utf8), ec).lexically_normal();
    const stdfs::path rel = target.parent_path().lexically_relative(root);
    if (rel.empty() && target.parent_path() != root) {
        return "落盘前复核：落点父目录不在输出根下（词法复核没拦住，这里再拦一次）";
    }
    // 输出根本身也要检查是否为软链接或 junction。
    {
        std::error_code root_ec;
        const stdfs::file_status root_status = stdfs::symlink_status(root, root_ec);
        // 无法查询属性时拒绝落盘。
        const LinkProbe root_probe = probe_link(root);
        if (root_probe == LinkProbe::StatFailed) {
            return "拒绝落盘：**问不出**输出根的属性（stat 失败，且不是「不存在」）：" +
                   xrkit::core::path_to_utf8(root) + " —— 守卫不许 fail-open";
        }
        if (root_probe == LinkProbe::IsLink) {
            return "拒绝落盘：**输出根**本身是软链接/重解析点（" +
                   xrkit::core::path_to_utf8(root) + "）—— 会写到根外，本工具不跟";
        }
    }
    // 逐段拼接路径，不使用 operator/，避免带根名的段替换整条路径
    stdfs::path cur = root;
    for (const stdfs::path& part : rel) {
        const std::string name = part.generic_string();
        if (name.empty() || name == ".") continue;
        if (name == "..") {
            return "落盘前复核：落点父目录相对输出根发生了上跳（`..`）";
        }
        cur /= part;
        std::error_code seg_ec;
        const stdfs::file_status status = stdfs::symlink_status(cur, seg_ec);
        // 无法查询段属性时拒绝，不存在的段仍放行
        const LinkProbe seg_probe = probe_link(cur);
        if (seg_probe == LinkProbe::StatFailed) {
            return "拒绝落盘：**问不出**输出路径上某一段的属性（stat 失败）：" +
                   xrkit::core::path_to_utf8(cur) + " —— 守门人自己看不见，就不许放行";
        }
        if (seg_probe == LinkProbe::IsLink) {
            return "拒绝落盘：输出目录里有**软链接/重解析点**（" +
                   xrkit::core::path_to_utf8(cur) + "）—— 会写到根外，本工具不跟";
        }
        // 仅当段已存在时才要求它是目录
        if (!seg_ec && stdfs::exists(status) && !stdfs::is_directory(status)) {
            return "拒绝落盘：输出路径上有一段不是目录（" + xrkit::core::path_to_utf8(cur) + "）";
        }
    }
    std::error_code leaf_ec;
    const stdfs::file_status leaf = stdfs::symlink_status(target, leaf_ec);
    // 无法查询落点属性时拒绝
    const LinkProbe leaf_probe = probe_link(target);
    if (leaf_probe == LinkProbe::StatFailed) {
        return "拒绝落盘：**问不出**落点的属性（stat 失败）：" + xrkit::core::path_to_utf8(target) +
               " —— 守卫不许 fail-open";
    }
    if (leaf_probe == LinkProbe::IsLink) {
        return "拒绝落盘：落点本身是**软链接/重解析点**（" +
               xrkit::core::path_to_utf8(target) + "）—— 本工具不跟";
    }
    return {};
}

OutPathResult safe_out_path(const std::string& out_dir, const std::string& rel) {
    OutPathResult result;
    if (rel.empty()) {
        result.reason = kRejectEmpty;
        return result;
    }

    std::string normalized = rel;
    for (char& c : normalized) {
        if (c == '\\') c = '/';  // 先归一斜杠再判断绝对路径
    }
    if (normalized.front() == '/') {
        result.reason = kRejectAbsolute;
        return result;
    }
    if (normalized.size() >= 2 && normalized[1] == ':') {
        result.reason = kRejectDrive;
        return result;
    }

    // 拆段时丢弃空段和 .，每段先去除尾部空格和点再判断。
    std::vector<std::string> parts;
    for (const std::string& raw_seg : split_segments(normalized, '/')) {
        if (raw_seg.empty() || raw_seg == ".") continue;   // 丢弃空段和 .
        const std::string seg = strip_trailing_dots_spaces(raw_seg);
        if (seg.empty()) {
            // 只剩点时按 .. 拒绝，纯空格按空段拒绝。
            result.reason = has_dot(raw_seg) ? kRejectDotDot : kRejectEmptySegment;
            return result;
        }
        if (seg == "..") {
            result.reason = kRejectDotDot;
            return result;
        }
        // 每段都检查控制字符和 Windows 保留设备名。
        if (const std::string why = name_check::segment_reject_reason(seg); !why.empty()) {
            result.reason = why;
            return result;
        }
        if (seg == ".") continue;   // 归一后为 . 的段跳过
        // 拒绝带根名或根目录的段，避免拼接时替换输出根。
        const stdfs::path seg_path = xrkit::core::path_from_utf8(seg);
        if (seg_path.has_root_name() || seg_path.has_root_directory()) {
            result.reason = kRejectFallback;
            return result;
        }
        // 拒绝含冒号的段，避免写入 NTFS 数据流。
        if (seg.find(':') != std::string::npos) {
            result.reason = kRejectColon;
            return result;
        }
        parts.push_back(seg);
    }
    if (parts.empty()) {
        result.reason = kRejectEmpty;
        return result;
    }

    // 兜底复核：逐段拼接后确认结果仍在输出根下。
    const stdfs::path root = xrkit::core::path_from_utf8(out_dir).lexically_normal();
    std::string joined_utf8 = xrkit::core::path_to_utf8(root);
    for (const std::string& seg : parts) {
        if (!joined_utf8.empty() && joined_utf8.back() != '/') joined_utf8 += '/';
        joined_utf8 += seg;
    }
    const stdfs::path joined = xrkit::core::path_from_utf8(joined_utf8).lexically_normal();
    if (!is_within(root, joined)) {
        result.reason = kRejectFallback;
        return result;
    }

    result.ok = true;
    result.path = xrkit::core::path_to_utf8(joined);
    return result;
}

// only 选择既接受落点路径，也接受镜像内路径；路径壳算法与预览共用同一实现。
std::string pattern_shell_prefix(const std::string& image_path,
                                 const std::vector<std::string>& raw_paths) {
    const std::string kSentinelRoot = "\x01pattern-root\x02";
    const std::string target = unpack_target_dir(kSentinelRoot, image_path, raw_paths);
    if (target.size() <= kSentinelRoot.size() ||
        target.compare(0, kSentinelRoot.size(), kSentinelRoot) != 0) {
        return std::string();
    }
    std::string prefix = target.substr(kSentinelRoot.size());
    while (!prefix.empty() && (prefix.front() == '/' || prefix.front() == '\\')) {
        prefix.erase(prefix.begin());
    }
    return prefix;
}

// `want` 与某条目的**镜像内路径**是否指同一条：先按落点路径（壳 + 路径）比，再按镜像内路径比。
bool only_matches(const std::string& want, const std::string& shell, const std::string& entry_path) {
    if (want == entry_path) return true;   // 镜像内路径
    if (shell.empty()) return false;
    return want == shell + "/" + entry_path;
}

std::string ExtractTreeResult::failure_note() const {
    // 汇总失败条目，最多列出前三条。
    if (failures.empty()) return std::string();
    const uint64_t total = files_written + failures.size();
    std::string note = std::to_string(failures.size()) + "/" + std::to_string(total) + " 项失败：";
    const size_t shown = std::min<size_t>(3, failures.size());
    for (size_t i = 0; i < shown; ++i) {
        if (i != 0) note += "；";
        note += failures[i].path + "：" + failures[i].reason;
    }
    if (failures.size() > shown) note += "…";
    return note;
}

ExtractTreeResult extract_tree(const std::string& image_path, const std::string& out_root,
                               const ExtractTreeOptions& options) {
    ExtractTreeResult result;
    const auto started = std::chrono::steady_clock::now();
    const auto finish = [&result, started]() {
        result.elapsed_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - started)
                                .count();
        return result;
    };

    // 空选择不等于全部，选中模式下列表为空时直接拒绝。
    if (options.selection == Selection::Listed && options.only.empty()) {
        result.error = "选中集为空：拒绝执行（不会退化为导出全部）";
        return finish();
    }
    if (out_root.empty()) {
        result.error = "输出根为空";
        return finish();
    }

    const ListResult listed = list_entries(image_path);
    if (!listed.ok) {
        result.error = listed.error;
        return finish();
    }
    result.ok = true;  // 从这里往后：单项失败算单项，不算整批失败
    ArtifactTally tally;   // 同一落点只计一次
    // 整批只打开一次镜像并列出一次目录树。
    const ReadSessionScope read_session;

    // 选出本次要处理的条目（保持**清单顺序**：镜像列出的顺序已是路径字节序，
    // Listed 顺序则按调用方给的顺序，便于"谁失败"可复现）。
    std::vector<const Entry*> todo;
    std::string shell_prefix;
    if (options.selection == Selection::All) {
        todo.reserve(listed.entries.size());
        for (const Entry& e : listed.entries) todo.push_back(&e);
    } else {
        // `only` 的两套写法都收（见 `only_matches` 的说明）：壳算法与右栏预览同源。
        std::vector<std::string> raw_paths;
        raw_paths.reserve(listed.entries.size());
        for (const Entry& e : listed.entries) raw_paths.push_back(e.path);
        shell_prefix = pattern_shell_prefix(image_path, raw_paths);
        for (const std::string& want : options.only) {
            const Entry* found = nullptr;
            for (const Entry& e : listed.entries) {
                if (only_matches(want, shell_prefix, e.path)) {
                    found = &e;
                    break;
                }
            }
            if (found == nullptr) {
                result.failures.push_back({want, "归档里没有该条目（按落点路径与镜像内路径都比过）"});
                continue;
            }
            todo.push_back(found);
        }
    }

    for (const Entry* entry : todo) {
        // 6.7：每条都过安全路径 —— 目录项也不例外（否则 `..` 能靠"建目录"逃出去）
        const OutPathResult target = safe_out_path(out_root, entry->path);
        if (!target.ok) {
            result.failures.push_back({entry->path, target.reason});
            continue;
        }

        if (entry->is_dir) {
            // 选中模式跳过目录项，整镜像模式创建目录。
            if (options.selection == Selection::Listed) {
                ++result.skipped_dirs;
                continue;
            }
            std::error_code ec;
            // 创建目录前同样检查软链接。
            if (const std::string link_reason = refuse_if_link_traversed(out_root, target.path);
                !link_reason.empty()) {
                result.failures.push_back({entry->path, link_reason});
                continue;
            }
            stdfs::create_directories(xrkit::core::path_from_utf8(target.path), ec);
            if (ec) {
                result.failures.push_back({entry->path, "建目录失败：" + ec.message()});
                continue;
            }
            if (tally.note("d:", target.path)) ++result.dirs_created;   // 同一落点只计一次
            result.written.push_back(entry->path);
            continue;
        }

        const FileData data = read_file(image_path, entry->path);
        if (!data.ok) {
            result.failures.push_back({entry->path, data.error});
            continue;
        }
        // 空文件是合法条目，写出 0 字节并计入成功。
        std::string error;
        // 写入前检查落点路径上的软链接。
        if (const std::string link_reason = refuse_if_link_traversed(out_root, target.path);
            !link_reason.empty()) {
            result.failures.push_back({entry->path, link_reason});
            continue;
        }
        // 原子写默认使用流式哈希校验，需要时改为读回复核。
        const core::WriteVerify verify = options.verify_readback ? core::WriteVerify::Readback
                                                                : core::WriteVerify::Streamed;
        // 写之前记录落点是否已存在；写成功后才计入覆盖列表。
        std::error_code exists_ec;
        const bool had_file = stdfs::exists(core::path_from_utf8(target.path), exists_ec);
        if (!xrkit::core::write_file_atomic(target.path, data.data, options.atomic, error, verify)) {
            result.failures.push_back({entry->path, error});
            continue;
        }
        if (had_file) result.overwritten.push_back(entry->path);
        // 重复落点仍然写入，但计数只记录一次。
        if (tally.note("f:", target.path)) {
            ++result.files_written;
            result.bytes_written += data.data.size();
        } else {
            ++result.duplicate_records;
        }
        result.written.push_back(entry->path);
    }

    return finish();
}

ExtractTreeResult extract_package(const std::string& image_path, const std::string& out_root,
                                  const ExtractTreeOptions& options,
                                  std::optional<DbFormat> db_fallback) {
    // 每次引擎操作结束时清理解密临时文件。
    const xrkit::plugin::DecryptSessionScope decrypt_session_scope;
    // ① 先通过解密闸门，再读取超块判断是否为 SquashFS。
    std::string effective_image = image_path;
    {
        const xrkit::plugin::DecryptGateResult gate =
            xrkit::plugin::gate_active_read(image_path);
        if (!gate.ok) {
            ExtractTreeResult blocked;
            blocked.error = gate.error;
            return blocked;
        }
        if (gate.used_plugin && !gate.path.empty()) effective_image = gate.path;
    }
    SuperBlock super;
    std::string super_error;
    if (read_superblock(effective_image, super, super_error)) {
        return extract_tree(effective_image, out_root, options);
    }

    // ② X-Ray DB：条目表位于文件尾部
    ExtractTreeResult result;
    const auto begin = std::chrono::steady_clock::now();
    const auto finish = [&result, begin]() {
        result.elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                .count();
        return result;
    };
    if (out_root.empty()) {
        result.error = "输出根为空";
        return finish();
    }
    // 使用 seek 读取块头和尾部 HEADER，逐条目只读取对应区段。
    const DbListing listed = list_db_seek(effective_image, db_fallback);
    if (!listed.ok) {
        result.error = listed.error;
        return finish();
    }
    // 条目偏移属于 listed.read_path 指向的文件，整批只解密一次。
    const std::string& db_source = listed.read_path.empty() ? effective_image : listed.read_path;
    result.ok = true;   // 从这里开始单项失败不影响整批
    ArtifactTally tally;   // 同一落点只计一次

    const bool want_all = options.selection == Selection::All;
    // 选中模式下逐条匹配清单，未找到的记入 failures，目录项计入 skipped_dirs。
    std::vector<const DbEntry*> todo;
    std::string shell_prefix;
    if (want_all) {
        todo.reserve(listed.entries.size());
        for (const DbEntry& e : listed.entries) todo.push_back(&e);
    } else {
        // 与 SquashFS 分支相同：only 同时接受落点路径和镜像内路径。
        std::vector<std::string> raw_paths;
        raw_paths.reserve(listed.entries.size());
        for (const DbEntry& e : listed.entries) raw_paths.push_back(e.path);
        shell_prefix = pattern_shell_prefix(image_path, raw_paths);
        for (const std::string& want : options.only) {
            const DbEntry* found = nullptr;
            for (const DbEntry& e : listed.entries) {
                if (only_matches(want, shell_prefix, e.path)) {
                    found = &e;
                    break;
                }
            }
            if (found == nullptr) {
                result.failures.push_back({want, "归档里没有该条目（按落点路径与镜像内路径都比过）"});
                continue;
            }
            if (found->is_dir) {
                ++result.skipped_dirs;   // 选中目录项时跳过
                continue;
            }
            todo.push_back(found);
        }
    }

    for (const DbEntry* entry_ptr : todo) {
        const DbEntry& entry = *entry_ptr;
        const OutPathResult safe = safe_out_path(out_root, entry.path);
        if (!safe.ok) {
            result.failures.push_back({entry.path, safe.reason});
            continue;
        }
        if (entry.is_dir) {
            std::error_code ec;
            // 建目录前同样检查软链接
            if (const std::string link_reason = refuse_if_link_traversed(out_root, safe.path);
                !link_reason.empty()) {
                result.failures.push_back({entry.path, link_reason});
                continue;
            }
            stdfs::create_directories(core::path_from_utf8(safe.path), ec);
            if (ec) {
                result.failures.push_back({entry.path, "建目录失败：" + ec.message()});
                continue;
            }
            if (tally.note("d:", safe.path)) ++result.dirs_created;   // 同一落点只计一次
            continue;
        }
        const DbExtract data = extract_entry_seek(db_source, entry);
        if (!data.ok) {
            result.failures.push_back({entry.path, data.error});
            continue;
        }
        std::string write_error;
        // DB 解包分支同样检查落点软链接。
        if (const std::string link_reason = refuse_if_link_traversed(out_root, safe.path);
            !link_reason.empty()) {
            result.failures.push_back({entry.path, link_reason});
            continue;
        }
        // 与 SquashFS 分支相同：默认流式哈希校验，需要时读回。
        const core::WriteVerify verify = options.verify_readback ? core::WriteVerify::Readback
                                                                : core::WriteVerify::Streamed;
        // 写入前记录落点是否存在，与 SquashFS 分支一致。
        std::error_code exists_ec;
        const bool had_file = stdfs::exists(core::path_from_utf8(safe.path), exists_ec);
        if (!core::write_file_atomic(safe.path, data.data, options.atomic, write_error, verify)) {
            result.failures.push_back({entry.path, write_error});
            continue;
        }
        if (had_file) result.overwritten.push_back(entry.path);
        // 空文件是合法条目；重复落点仍写入，但计数只记录一次。
        if (tally.note("f:", safe.path)) {
            ++result.files_written;
            result.bytes_written += data.data.size();
        } else {
            ++result.duplicate_records;
        }
        result.written.push_back(entry.path);
    }
    return finish();
}

// 解包落点规则由 GUI 和 CLI 共用。
std::string package_folder_name(const std::string& package_path) {
    // 去掉最后一个扩展名作为包文件夹名。
    const std::string name = core::path_to_utf8(core::path_from_utf8(package_path).filename());
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return name;   // 无扩展名 / 以点开头 ⇒ 原样
    return name.substr(0, dot);
}

bool paths_carry_shell(const std::vector<std::string>& entry_paths, const std::string& shell) {
    if (entry_paths.empty() || shell.empty()) return false;   // 空表按常规处理
    // 超过一半条目带壳时判定为自带壳；裸壳目录项也计入。
    size_t shelled = 0;
    for (const std::string& p : entry_paths) {
        if (p == shell) {            // 裸壳项：那条名字正好等于壳的目录条目
            ++shelled;
            continue;
        }
        if (p.size() <= shell.size() + 1) continue;            // 得比 "shell/" 更长才算壳下的项
        if (p.compare(0, shell.size(), shell) != 0) continue;  // 第一段不是包名
        if (p[shell.size()] != '/' && p[shell.size()] != '\\') continue;
        ++shelled;
    }
    return shelled * 2 > entry_paths.size();   // 过半即判"自带壳"
}

std::string unpack_target_dir(const std::string& out_root, const std::string& package_path,
                              const std::vector<std::string>& entry_paths) {
    // 解包到当前位置：条目路径即落点，不再添加包名目录层。
    (void)package_path;
    (void)entry_paths;
    return out_root;
}

std::vector<UnpackTarget> plan_unpack_targets(
    const std::string& out_root,
    const std::vector<std::pair<std::string, std::vector<std::string>>>& sources) {
    std::vector<UnpackTarget> out;
    out.reserve(sources.size());
    for (const auto& item : sources) {
        UnpackTarget t;
        t.image = item.first;
        t.label = core::path_to_utf8(core::path_from_utf8(item.first).filename());
        t.target = unpack_target_dir(out_root, item.first, item.second);
        out.push_back(std::move(t));
    }
    return out;
}

// 解包产物预览与落点规则同源，条目路径原样返回。
std::vector<EntryInfo> preview_entries_in_layout(const std::string& package_path,
                                                 const std::vector<EntryInfo>& entries) {
    (void)package_path;
    return entries;
}

// 勾选项与包内条目的比对由 GUI 和 CLI 共用同一实现。
bool selection_matches(const std::string& package_path,
                       const std::vector<std::string>& entry_paths,
                       const std::string& want) {
    const std::string shell = pattern_shell_prefix(package_path, entry_paths);
    for (const std::string& p : entry_paths) {
        if (only_matches(want, shell, p)) return true;
    }
    return false;
}

std::string resolve_output_root(const std::string& front_source_path, const std::string& current_dir) {    // 输出根为空时使用第一个包所在目录
    if (front_source_path.empty()) return current_dir;
    const stdfs::path p = core::path_from_utf8(front_source_path);
    const stdfs::path parent = p.parent_path();
    if (parent.empty()) return current_dir;
    return core::path_to_utf8(parent);
}

std::string pack_ext_for(const std::string& format_key) {
    if (format_key_is_sqfs(format_key)) return ".sqfs";
    return "." + format_key + ".db";
}

PackTarget resolve_pack_target(const std::string& typed, const std::string& output_basename,
                               const std::string& format_key) {
    const std::string ext = pack_ext_for(format_key);
    const std::string base = output_basename.empty() ? std::string("packed") : output_basename;
    PackTarget out;
    if (typed.empty()) {
        out.path = base + ext;              // 只有文件名 ⇒ 前端弹框时用它当初始值
        out.needs_frontend_dialog = true;
        return out;
    }
    std::error_code ec;
    const stdfs::path p = core::path_from_utf8(typed);
    if (stdfs::is_directory(p, ec)) {
        out.path = core::path_to_utf8(p / core::path_from_utf8(base + ext));
        out.needs_frontend_dialog = output_basename.empty();   // 连基名都没有 ⇒ 还得让前端定
        return out;
    }
    if (p.extension().empty()) out.path = typed + ext;
    else out.path = typed;
    return out;
}

}  // namespace xrkit::engine::fs
