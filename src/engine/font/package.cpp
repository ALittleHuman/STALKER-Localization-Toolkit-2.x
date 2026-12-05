#include "xrkit/engine/fs/overlay.h"
#include "xrkit/engine/font/package.h"
#include "xrkit/engine/font/ixr.h"

#include "xrkit/core/io.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/font/charset.h"
#include "xrkit/engine/font/render.h"
#include "xrkit/engine/font/xml_bytes.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace xrkit::engine::font {
namespace {

// 生成物（tools/gen_font_templates.py，门禁第 [13] 步 --check 锁）
#include "ltx_templates.inc"  // NOLINT

bool write_bytes(const std::string& path, const uint8_t* data, size_t size) {
    std::ofstream f(core::path_from_utf8(path), std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

bool write_text(const std::string& path, const std::string& text) {
    return write_bytes(path, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// IX-Ray 的矢量字体不是预烘 DDS，而是引擎运行时按 FontAtlasSize 烘图集。
// 中文 3596 字 / 50px 时 4096 不够；生成器只负责把上限抬到 8192（单图集，不分页），
// 保留 engine_external.ltx 里其它段与键，仅改 [render] FontAtlasSize。
// 矢量字体没有预烘图集：字号越大、字符越多，运行时需要越大的方形图集。
// 这里只负责算“能装下”的边长（2 的幂，最小 4096，最大 8192）。
int ixr_atlas_side_for(int charset_count, int max_font_size) {
    if (charset_count <= 0) return 4096;
    const int size = std::max(8, max_font_size);
    const int cell = static_cast<int>(std::ceil(size * 1.5));
    const int per_axis = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(charset_count))));
    const long long needed = static_cast<long long>(per_axis) * cell;
    int side = 4096;
    while (side < needed && side < 8192) side *= 2;
    return side > 8192 ? 8192 : side;
}

int ixr_max_font_size_in_ltx(const std::string& text) {
    int max_size = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        std::size_t k = 0;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
        if (k < line.size() && line[k] != ';' &&
            (line.compare(k, 4, "size") == 0 || line.compare(k, 4, "SIZE") == 0)) {
            k += 4;
            while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
            if (k < line.size() && line[k] == '=') {
                ++k;
                while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
                const std::size_t start = k;
                while (k < line.size() && std::isdigit(static_cast<unsigned char>(line[k])) != 0) ++k;
                if (k > start) max_size = std::max(max_size, std::atoi(line.substr(start, k - start).c_str()));
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return max_size;
}

int ixr_charset_count_for_ref(const std::string& ref) {
    if (ref.empty()) return 0;
    namespace fs = std::filesystem;
    const fs::path root = core::path_from_utf8(ref);
    std::vector<uint32_t> merged;
    for (const fs::path& dir : {root / "gamedata" / "configs" / "text",
                                root / "gamedata" / "configs" / "ui",
                                root / "configs" / "text", root / "configs" / "ui"}) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        CharsetResult part;
        if (!extract_chars(core::path_to_utf8(dir), true, part)) continue;
        merged.insert(merged.end(), part.chars.begin(), part.chars.end());
    }
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return static_cast<int>(merged.size());
}

bool ensure_ixr_font_atlas_size(const std::string& out_dir, const std::string& ref_dir,
                                int atlas_size, std::string* error) {
    namespace fs = std::filesystem;
    const fs::path cfg = core::path_from_utf8(out_dir) / "gamedata" / "configs" /
                         "engine_external.ltx";
    std::error_code ec;
    fs::create_directories(cfg.parent_path(), ec);

    const auto read_lines = [&cfg](std::vector<std::string>& lines) {
        lines.clear();
        std::ifstream in(cfg, std::ios::binary);
        if (!in) return false;
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
        return true;
    };
    const auto has_section = [](const std::vector<std::string>& lines, const char* want) {
        for (std::string t : lines) {
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\r')) {
                t.erase(t.begin());
            }
            while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) {
                t.pop_back();
            }
            if (t.size() < 3 || t.front() != '[') continue;
            const std::size_t close = t.find(']');
            if (close == std::string::npos) continue;
            std::string name = t.substr(1, close - 1);
            for (char& ch : name) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (name == want) return true;
        }
        return false;
    };
    const auto copy_ref = [&]() -> bool {
        if (ref_dir.empty()) return false;
        const fs::path root = core::path_from_utf8(ref_dir);
        const fs::path candidates[] = {
            root / "gamedata" / "configs" / "engine_external.ltx",
            root / "gamedata" / "config" / "engine_external.ltx",
            root / "configs" / "engine_external.ltx",
            root / "config" / "engine_external.ltx",
        };
        for (const fs::path& src : candidates) {
            if (!fs::is_regular_file(src, ec)) continue;
            fs::copy_file(src, cfg, fs::copy_options::overwrite_existing, ec);
            if (!ec) return true;
        }
        return false;
    };

    std::vector<std::string> lines;
    const bool existed = read_lines(lines);
    if (!existed) {
        if (!copy_ref()) {
            if (error != nullptr) {
                *error = "参照包缺 gamedata/configs/engine_external.ltx；拒绝生成残缺文件";
            }
            return false;
        }
        read_lines(lines);
    }
    if (!has_section(lines, "general")) {
        // 旧版曾在这里直接新建一个只有 [render] 的 30 字节文件 ⇒ 引擎读不到 Platform，
        // JSGME 覆盖游戏原件后直接 FATAL。先尝试用参照包完整文件修复；修不了就拒绝。
        if (!copy_ref() || !read_lines(lines) || !has_section(lines, "general")) {
            if (error != nullptr) {
                *error = "engine_external.ltx 缺 [general]（Platform 等），参照包也没有可复制的完整文件；"
                         "拒绝写入，避免覆盖游戏原件后崩溃";
            }
            fs::remove(cfg, ec);
            return false;
        }
    }

    bool in_render = false;
    bool key_seen = false;
    std::size_t insert_at = static_cast<std::size_t>(-1);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string t = lines[i];
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\r')) {
            t.erase(t.begin());
        }
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) {
            t.pop_back();
        }
        if (!t.empty() && t.front() == '[') {
            const std::size_t close = t.find(']');
            const std::string section = close == std::string::npos
                                            ? std::string()
                                            : t.substr(1, close - 1);
            in_render = (section == "render" || section == "Render" || section == "RENDER");
            if (in_render) insert_at = i + 1;
            continue;
        }
        if (!in_render) continue;
        const std::size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = t.substr(0, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        std::string lower;
        for (char ch : key) lower.push_back(static_cast<char>(std::tolower(
            static_cast<unsigned char>(ch))));
        if (lower == "fontatlassize") {
            // 只升不降：已有更大的图集不要因为这次字号小就缩回去。
            const std::size_t v = t.find('=');
            const int old_size = v == std::string::npos
                                     ? 0
                                     : std::atoi(t.substr(v + 1).c_str());
            const int target = std::max(atlas_size, old_size);
            lines[i] = "FontAtlasSize = " + std::to_string(target);
            key_seen = true;
        }
    }
    if (!key_seen) {
        const std::string entry = "FontAtlasSize = " + std::to_string(atlas_size);
        if (insert_at != static_cast<std::size_t>(-1) && insert_at <= lines.size()) {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), entry);
        } else {
            if (!lines.empty() && !lines.back().empty()) lines.push_back(std::string());
            lines.push_back("[render]");
            lines.push_back(entry);
        }
    }
    std::ostringstream out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out << lines[i];
        if (i + 1 < lines.size()) out << "\n";
    }
    out << "\n";
    const fs::path temp = cfg.string() + ".tmp";
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    if (!file) {
        if (error != nullptr) *error = "无法写 engine_external.ltx";
        return false;
    }
    const std::string body = out.str();
    file.write(body.data(), static_cast<std::streamsize>(body.size()));
    file.flush();
    if (!file) {
        if (error != nullptr) *error = "写 engine_external.ltx 失败";
        return false;
    }
    file.close();
    fs::remove(cfg, ec);
    fs::rename(temp, cfg, ec);
    if (ec) {
        if (error != nullptr) *error = "无法落盘 engine_external.ltx：" + ec.message();
        return false;
    }
    return true;
}

// ── ★ 2026-11-21（已知问题 §7）：旧字库清理 ──────────────────────────────────
//
// 同一输出目录重复生成、改了 `--suffix` 或字号档位后，上一次的 `ui_font_*` 不会被删，
// 会被一起打进包。这里用一份清单 `<out>/_xrkit_fonts.json` 记录"本工具生成过哪些字体"：
//   · 全量重生成 ⇒ 旧清单 − 本次生成 = 陈旧，删掉并记账；
//   · patch_only（字号补丁）⇒ 只增不删（它本来就叠加在既有产物上）。
// 删除范围**双保险**：只碰 `gamedata/textures/ui/ui_font_` 开头的路径。
constexpr const char* kFontManifestName = "_xrkit_fonts.json";

// ★ 2026-11-21（用户）：清单是**临时记账**，不许落进发布目录（更别说 JSGME 摆盘后会错位）。
//   改放 `%LOCALAPPDATA%\xrkit\fontpack\<输出目录哈希>.json` —— 产物目录因此保持干净。
std::string font_manifest_path(const std::string& out_dir) {
    const char* base = std::getenv("LOCALAPPDATA");
    std::string dir = base != nullptr ? std::string(base) : std::string(".");
    dir += "\\xrkit\\fontpack";
    std::error_code dir_ec;
    std::filesystem::create_directories(core::path_from_utf8(dir), dir_ec);
    const std::string key = std::to_string(std::hash<std::string>{}(out_dir));
    return dir + "\\" + key + ".json";
}

// 旧版本把清单写在 `<out>/_xrkit_fonts.json`；生成时顺手删掉，避免残留进包。
void drop_legacy_manifest(const std::string& out_dir) {
    if (out_dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove(core::path_from_utf8(out_dir + "/" + kFontManifestName), ec);
}

std::vector<std::string> read_font_manifest(const std::string& out_dir) {
    std::vector<std::string> paths;
    std::ifstream in(core::path_from_utf8(font_manifest_path(out_dir)), std::ios::binary);
    if (!in) return paths;
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    while ((pos = body.find('"', pos)) != std::string::npos) {
        const size_t end = body.find('"', pos + 1);
        if (end == std::string::npos) break;
        paths.push_back(body.substr(pos + 1, end - pos - 1));
        pos = end + 1;
    }
    return paths;
}

void write_font_manifest(const std::string& out_dir, const std::vector<std::string>& paths) {
    std::string body = "{\n  \"files\": [\n";
    for (size_t i = 0; i < paths.size(); ++i) {
        body += "    \"" + paths[i] + "\"" + (i + 1 == paths.size() ? "" : ",") + "\n";
    }
    body += "  ]\n}\n";
    std::ofstream out(core::path_from_utf8(font_manifest_path(out_dir)),
                      std::ios::binary | std::ios::trunc);
    if (out) out.write(body.data(), static_cast<std::streamsize>(body.size()));
}

// 收集 staged 里的字体相对路径（以 `gamedata/` 开头）
std::vector<std::string> collect_staged_fonts(const std::string& staged_gd) {
    // ★ D2（同类只有一套）：递归遍历一律转调 `fs::collect_tree`，不在这里再写一份。
    std::vector<std::string> out;
    xrkit::engine::fs::WalkReport walk;
    for (const xrkit::engine::fs::TreeItem& item :
         xrkit::engine::fs::collect_tree(staged_gd, &walk)) {
        if (item.is_dir) continue;
        if (item.path.rfind("textures/ui/ui_font_", 0) != 0) continue;
        out.push_back("gamedata/" + item.path);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool is_font_rel(const std::string& rel) {
    return rel.rfind("gamedata/textures/ui/ui_font_", 0) == 0;
}

// 出包先写 <out>/gamedata.xrkit_part；成功后才合并到 gamedata/。
// 失败只删临时目录，绝不 remove_tree(最终 gamedata)（审计 F-061）。
bool commit_staged_gamedata(const std::string& staged, const std::string& final_dir,
                            std::string* error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(core::path_from_utf8(staged), ec)) {
        if (error != nullptr) *error = "临时 gamedata 不存在";
        return false;
    }
    const fs::path dst = core::path_from_utf8(final_dir);
    if (!fs::exists(dst, ec)) {
        fs::create_directories(dst.parent_path(), ec);
        fs::rename(core::path_from_utf8(staged), dst, ec);
        if (ec) {
            if (error != nullptr) *error = "提交 gamedata 失败：" + ec.message();
            return false;
        }
        return true;
    }
    // 目标已存在：只覆盖本次生成的文件，不删用户原有内容。
    fs::create_directories(dst, ec);
    if (ec) {
        if (error != nullptr) *error = "建目标 gamedata 失败：" + ec.message();
        return false;
    }
    // R-1：覆盖前先把旧文件放进 rollback；中途失败按逆序恢复，避免半更新。
    const fs::path rollback = core::path_from_utf8(staged + ".rollback");
    fs::remove_all(rollback, ec);
    fs::create_directories(rollback, ec);
    std::vector<std::pair<fs::path, fs::path>> backups;  // target -> backup
    std::vector<fs::path> created;
    std::vector<fs::path> created_dirs;
    const auto roll_back = [&]() -> bool {
        bool ok = true;
        for (auto it = backups.rbegin(); it != backups.rend(); ++it) {
            std::error_code rec;
            fs::copy_file(it->second, it->first, fs::copy_options::overwrite_existing, rec);
            if (rec) ok = false;
        }
        for (const fs::path& path : created) {
            std::error_code rec;
            fs::remove(path, rec);
            if (rec) ok = false;
        }
        for (auto it = created_dirs.rbegin(); it != created_dirs.rend(); ++it) {
            std::error_code rec;
            fs::remove(*it, rec);  // 只删空目录；非空时必须失败而不递归删用户内容
            if (rec) ok = false;
        }
        return ok;
    };
    const auto fail_after_rollback = [&](const std::string& why) {
        const bool rolled = roll_back();
        if (error != nullptr) {
            *error = why + (rolled ? "；已回滚" : "；回滚未完全成功，请检查 gamedata 与 *.rollback");
        }
        return false;
    };
    for (fs::recursive_directory_iterator it(core::path_from_utf8(staged), ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(it->path(), core::path_from_utf8(staged), ec);
        if (ec) continue;
        const fs::path target = dst / rel;
        std::error_code exists_ec;
        // ★ 2026-11-21：`is_regular_file` 在**目标还不存在**时也会置 ec（ERROR_FILE_NOT_FOUND），
        //   原来把它当"检查失败"⇒ 合并到既有 gamedata 且本次有**新文件名**（如换 --suffix）时
        //   整批回滚。这里把"文件不存在"当成正常分支（目标不存在 = 不备份、直接写）。
        const bool target_exists = fs::is_regular_file(target, exists_ec);
        if (exists_ec == std::errc::no_such_file_or_directory) exists_ec.clear();
        if (exists_ec) {
            return fail_after_rollback("提交前检查 " + core::path_to_utf8(rel.string()) +
                                       " 失败：" + exists_ec.message());
        }
        if (target_exists) {
            const fs::path backup = rollback / rel;
            fs::create_directories(backup.parent_path(), ec);
            fs::copy_file(target, backup, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                return fail_after_rollback("备份 " + core::path_to_utf8(rel.string()) +
                                           " 失败：" + ec.message());
            }
            backups.emplace_back(target, backup);
        } else {
            created.push_back(target);
        }
        {
            fs::path parent = target.parent_path();
            std::error_code dir_ec;
            while (!parent.empty() && parent != dst && !fs::exists(parent, dir_ec)) {
                created_dirs.push_back(parent);
                parent = parent.parent_path();
            }
        }
        fs::create_directories(target.parent_path(), ec);
        fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            return fail_after_rollback("覆盖 " + core::path_to_utf8(rel.string()) +
                                       " 失败：" + ec.message());
        }
    }
    if (ec) {
        return fail_after_rollback("遍历临时 gamedata 失败：" + ec.message());
    }
    fs::remove_all(rollback, ec);
    fs::remove_all(core::path_from_utf8(staged), ec);
    return true;
}

bool has_top_xml(const std::filesystem::path& dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::string ext = it->path().extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".xml") return true;
    }
    return false;
}

struct TextRootLayout {
    bool ok = false;
    std::filesystem::path text_dir;
    std::filesystem::path package_root;
    std::string error;
};

// `--text-root` 既接受包根，也接受 gamedata 根、configs 根、text/<lang> 或文本目录本身。
// 旧实现把输入直接当“只含顶层 XML 的目录”，所以指向包根时 xml=0；这里先归一化。
TextRootLayout resolve_text_root(const std::string& value, const std::string& lang) {
    namespace fs = std::filesystem;
    TextRootLayout out;
    const fs::path root = core::path_from_utf8(value);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        out.error = "译文根不存在或不是目录：" + value;
        return out;
    }

    std::vector<fs::path> candidates;
    candidates.push_back(root);
    if (!lang.empty()) {
        candidates.push_back(root / "gamedata" / "configs" / "text" / lang);
        candidates.push_back(root / "configs" / "text" / lang);
        candidates.push_back(root / "text" / lang);
        if (root.filename() == core::path_from_utf8(lang)) candidates.push_back(root);
    }
    for (const fs::path& candidate : candidates) {
        if (!fs::is_directory(candidate, ec) || !has_top_xml(candidate)) continue;
        out.ok = true;
        out.text_dir = candidate;
        // 往上找 `gamedata` 段；**必须防"到根后 parent_path() 还是自己"的死循环**
        // （`C:\` 的 parent 是 `C:\`，原来的 `while (!p.empty() && filename != "gamedata")`
        //   在译文根不在 gamedata 下时会永远转下去 —— 实测 CLU/GUI 的 font-pack 100% CPU 卡死）。
        fs::path p = candidate;
        while (!p.empty() && p.filename() != "gamedata") {
            const fs::path parent = p.parent_path();
            if (parent == p) break;   // 到根，停
            p = parent;
        }
        if (!p.empty() && p.filename() == "gamedata") out.package_root = p.parent_path();
        return out;
    }
    out.error = "译文根下找不到 XML：既不是文本目录，也没有 "
                "gamedata/configs/text/" + (lang.empty() ? std::string("<lang>") : lang) +
                "（输入：" + value + "）";
    return out;
}

int copy_tree_files(const std::filesystem::path& src, const std::filesystem::path& dst,
                    std::string* error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(src, ec)) return 0;
    int copied = 0;
    for (fs::recursive_directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(it->path(), src, ec);
        if (ec) continue;
        const fs::path target = dst / rel;
        fs::create_directories(target.parent_path(), ec);
        fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            if (error != nullptr) *error = "复制 " + core::path_to_utf8(it->path().string()) +
                                           " 失败：" + ec.message();
            return copied;
        }
        ++copied;
    }
    if (ec && error != nullptr) *error = "遍历 " + core::path_to_utf8(src.string()) +
                                         " 失败：" + ec.message();
    return copied;
}

// ★★ 2026-10-07（审计补充 A1-4）：本文件原来的本地 `read_bytes`（打不开就 `return {}`）
// 已**删除** —— 读 XML 只有 `read_file_bytes()` 一份实现（`xml_bytes.h`）。修前那条路
// 把"打不开"当成空文件，而 `decode_xml_bytes({})` 必然成功 ⇒ **写出空 XML 并记成功**。

const GameTemplate* find_game(const std::string& game) {
    for (const GameTemplate& t : kGameTemplates) {
        if (game == t.game) return &t;
    }
    return nullptr;
}

// 1.x `build_package`：`os.path.join(out_dir, "gamedata", ...)`。
std::string join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + "/" + b;
}

void remove_tree(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove_all(core::path_from_utf8(path), ec);
}

// Python 的 `str.replace`：全局替换（不是只替第一处）。
void replace_all(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

}  // namespace

std::vector<std::string> parse_segments(const std::string& ltx_text) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < ltx_text.size()) {
        std::size_t eol = ltx_text.find('\n', pos);
        if (eol == std::string::npos) eol = ltx_text.size();
        std::string line = ltx_text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        std::size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line.size() || line[i] != '[') continue;
        const std::size_t close = line.find(']', i);
        if (close == std::string::npos || close == i + 1) continue;
        out.push_back(line.substr(i + 1, close - i - 1));
    }
    return out;
}

int ref_segment_count(const std::string& pack_dir) {
    const std::filesystem::path p =
        core::path_from_utf8(pack_dir) / "gamedata" / "configs" / "fonts.ltx";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return -1;
    // 2026-11-20（H5）：整文件读走上限（512 MB）
    std::string raw_text;
    std::string read_error;
    if (!core::read_file_capped(core::path_to_utf8(p), raw_text, read_error)) return -1;
    const std::vector<uint8_t> raw(raw_text.begin(), raw_text.end());
    std::string text;
    std::string enc;
    bool trusted = false;
    if (!decode_xml_bytes(raw, text, enc, trusted)) {
        text.assign(raw.begin(), raw.end());   // 退一步：原样按字节解析（ltx 是 ASCII 结构）
    }
    return static_cast<int>(parse_segments(text).size());
}

int template_segment_count(const std::string& game) {
    const GameTemplate* t = find_game(game);
    if (t == nullptr) return -1;
    return static_cast<int>(parse_segments(t->fonts_ltx).size());
}

// ★ 2026-11-21（用户口径）：**writer 与段表来源解耦** —— `--ref <目录>` 也要能出位图包。
//   扫描三样东西：① `fonts.ltx` 原文（位图 writer 逐字节套模板，必须原样带过去）；
//   ② `localization.ltx`（有就用，没有回落到该游戏族的内置文本）；③ 证据计数（.ttf vs
//   `ui_font_*.dds`），用来在"没显式指定 writer"时判断该走矢量还是位图。
struct RefFontScan {
    bool ok = false;
    std::string error;
    std::string root;          // 参照包的 gamedata 根
    std::string cfg_dir;       // "configs" / "config"
    std::string fonts_ltx;
    std::string localization_ltx;
    std::string dds_fmt;       // 从参照包的 ui_font_*.dds 头读出来（"A8" / "8888"）
    std::string game;          // 判定出的游戏版本（SoC/ClS/CoP/IXR；判定不出为空）
    int ttf_count = 0;
    int dds_count = 0;
};

// DDS legacy 头：偏移 88 = pixelformat.dwRGBBitCount ⇒ 8=A8、32=8888（render_font 只认这两种）
std::string detect_dds_format(const std::string& dds_path) {
    std::ifstream in(core::path_from_utf8(dds_path), std::ios::binary);
    if (!in) return {};
    unsigned char head[128] = {};
    in.read(reinterpret_cast<char*>(head), sizeof(head));
    if (in.gcount() < static_cast<std::streamsize>(sizeof(head))) return {};
    if (head[0] != 'D' || head[1] != 'D' || head[2] != 'S' || head[3] != ' ') return {};
    const uint32_t bits = static_cast<uint32_t>(head[88]) |
                          (static_cast<uint32_t>(head[89]) << 8) |
                          (static_cast<uint32_t>(head[90]) << 16) |
                          (static_cast<uint32_t>(head[91]) << 24);
    if (bits == 8) return "A8";
    if (bits == 32) return "8888";
    return {};
}

RefFontScan scan_ref_font(const std::string& ref) {
    namespace fs = std::filesystem;
    RefFontScan out;
    std::error_code ec;
    const fs::path base = core::path_from_utf8(ref);
    const fs::path gd = fs::is_directory(base / "gamedata", ec) ? (base / "gamedata") : base;
    if (!fs::is_directory(gd, ec)) {
        out.error = "参照包目录不存在：" + ref;
        return out;
    }
    // ① cfg 目录：两个候选都认（1.x 的 SoC 用 `config`，ClS/CoP/IXR 用 `configs`）
    fs::path cfg;
    for (const char* name : {"configs", "config"}) {
        if (fs::is_directory(gd / name, ec)) {
            cfg = gd / name;
            out.cfg_dir = name;
            break;
        }
    }
    if (cfg.empty()) {
        out.error = "参照包缺 configs/ 或 config/：" + ref;
        return out;
    }
    // ★ 2026-11-21（用户）：**引用不是总能拿到** —— fonts.ltx 缺失/不含纹理行时，
    //   把判断留给回落链（有 --game 就用内置模板），不要在这里一刀切失败。
    std::string read_error;
    if (!core::read_file_capped(core::path_to_utf8(cfg / "fonts.ltx"), out.fonts_ltx,
                                read_error)) {
        out.fonts_ltx.clear();
    }
    // ★ 2026-11-21（A.R.E.A 实测）：扫描来的模板是**磁盘原文**（多半 CRLF）；后面写盘还会
    //   再走一次 `to_windows_newlines` ⇒ 不先归一就会出现 `\r\r\n`（产物里每行之间多空行）。
    const auto normalize_newlines = [](std::string& text) {
        std::string out;
        out.reserve(text.size());
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') continue;
                out.push_back('\n');
            } else {
                out.push_back(text[i]);
            }
        }
        text.swap(out);
    };
    normalize_newlines(out.fonts_ltx);

    // localization.ltx 可选（矢量包/精简包可能没有）
    std::string loc_error;
    if (!core::read_file_capped(core::path_to_utf8(cfg / "localization.ltx"),
                                out.localization_ltx, loc_error)) {
        out.localization_ltx.clear();
    } else {
        normalize_newlines(out.localization_ltx);
    }
    // ② 证据计数（不递归太深：fonts/<lang>/*.ttf、textures/ui/ui_font_*.dds）
    // 按**后缀**数（不是前缀）：`a.ttf` 的扩展名在结尾。
    const auto count_ext = [](const fs::path& dir, const std::string& ext) {
        // ★ D2：遍历转调 `fs::collect_tree`（不新增 recursive_directory_iterator）。
        int n = 0;
        xrkit::engine::fs::WalkReport walk;
        for (const xrkit::engine::fs::TreeItem& item :
             xrkit::engine::fs::collect_tree(core::path_to_utf8(dir), &walk)) {
            if (item.is_dir) continue;
            const std::string& name = item.path;
            if (name.size() > ext.size() &&
                name.compare(name.size() - ext.size(), ext.size(), ext) == 0) {
                ++n;
            }
        }
        return n;
    };
    const int ttf = count_ext(gd / "fonts", ".ttf");
    out.ttf_count = ttf;
    out.dds_count = 0;
    {
        std::error_code count_ec;
        const fs::path ui = gd / "textures" / "ui";
        if (fs::is_directory(ui, count_ec)) {
            // ★ 2026-11-22：不能只扫 textures/ui 的**直接子项**。A.R.E.A 的
            //   electron 等自定义字体在 textures/ui/fonts/ 下；只扫一层会看不见
            //   DDS，进而把参照包误判成“没有位图证据”。用统一遍历（D2）。
            xrkit::engine::fs::WalkReport walk;
            for (const xrkit::engine::fs::TreeItem& item :
                 xrkit::engine::fs::collect_tree(core::path_to_utf8(ui), &walk)) {
                if (item.is_dir) continue;
                std::string name = item.path;
                const size_t sep = name.find_last_of("\\/");
                if (sep != std::string::npos) name = name.substr(sep + 1);
                if (name.rfind("ui_font_", 0) == 0 && name.size() > 4 &&
                    name.compare(name.size() - 4, 4, ".dds") == 0) {
                    ++out.dds_count;
                    if (out.dds_fmt.empty()) {
                        out.dds_fmt = detect_dds_format(item.source_path);
                    }
                }
            }
        }
    }
    // ③ 游戏版本判定（扫描产物，不再让用户提前填 --game）：
    //   · 有 .ttf 且无 ui_font_*.dds ⇒ IX-Ray（矢量）
    //   · cfg 目录 `config`                  ⇒ SoC
    //   · cfg `configs` + DDS 8888           ⇒ ClS
    //   · cfg `configs` + DDS A8             ⇒ CoP
    if (out.ttf_count > 0 && out.dds_count == 0) {
        out.game = "IXR";
    } else if (out.cfg_dir == "config") {
        out.game = "SoC";
    } else if (out.cfg_dir == "configs" && out.dds_fmt == "8888") {
        out.game = "ClS";
    } else if (out.cfg_dir == "configs" && out.dds_fmt == "A8") {
        out.game = "CoP";
    }
    out.root = core::path_to_utf8(gd);
    out.ok = true;
    return out;
}

// ★ 2026-11-21（用户「段表修」）：参照包的 `fonts.ltx` 必须**整段保留**。
//   做法：逐行扫描分节；对每个"要我们生成纹理"的段：
//     · 纹理已是 `ui_font_<数字>` ⇒ 原样保留（不破坏原版映射）；
//     · 纹理名非标准 ⇒ 取**段名里的数字**当字号，生成 `ui_font_<数字>` 并改写这几个 texture 行；
//     · hud/console/stat 段（纹理在 `ui\fonts\` 下，或段名带 hud/stat）⇒ 不动。
struct RefFontsLtx {
    std::string ltx;             // 改写后的全文（段名/其它键原样）
    std::vector<int> sizes;      // 需要生成的槽位（升序去重）
    int rewritten = 0;           // 改写的 texture 行数
};

bool has_digits(const std::string& s) {
    for (char ch : s) {
        if (ch >= '0' && ch <= '9') return true;
    }
    return false;
}

int last_number_in(const std::string& s, int fallback) {
    int n = -1;
    int cur = -1;
    for (char ch : s) {
        if (ch >= '0' && ch <= '9') {
            cur = (cur < 0 ? 0 : cur * 10) + (ch - '0');
        } else if (cur >= 0) {
            n = cur;
            cur = -1;
        }
    }
    if (cur >= 0) n = cur;
    return n > 0 ? n : fallback;
}

std::string basename_of_texture(std::string v) {
    const size_t sep = v.find_last_of("\\/");
    if (sep != std::string::npos) v = v.substr(sep + 1);
    return v;
}

bool is_standard_font_texture(const std::string& base) {
    if (base.rfind("ui_font_", 0) != 0) return false;
    const std::string digits = base.substr(std::string("ui_font_").size());
    if (digits.empty()) return false;
    for (char ch : digits) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

bool is_hud_section(const std::string& name, const std::string& /*texture_value*/) {
    // ★ 2026-11-22（用户口径）：**不能按 `ui\fonts\` 路径整类排除**。
    //   electron 等自定义段和正常字体段在 fonts.ltx 里结构完全一样，必须参与生成；
    //   生成后由人复核是否要保留原贴图/英文。这里只跳过明确的 HUD/STAT 基础字体。
    return name.rfind("hud", 0) == 0 || name.rfind("stat_", 0) == 0;
}

RefFontsLtx rewrite_ref_fonts_ltx(const std::string& in) {
    RefFontsLtx out;
    out.ltx.reserve(in.size() + 64);
    size_t pos = 0;
    std::string section;
    while (pos <= in.size()) {
        const size_t nl = in.find('\n', pos);
        std::string line = in.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        const bool last_line = (nl == std::string::npos);
        pos = last_line ? in.size() + 1 : nl + 1;
        const std::string raw = line;
        // 段头：[name] 或 [name]:parent
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.erase(trimmed.begin());
        }
        if (!trimmed.empty() && trimmed.front() == '[') {
            const size_t close = trimmed.find(']');
            section = close == std::string::npos ? std::string() : trimmed.substr(1, close - 1);
        } else if (trimmed.find('=') != std::string::npos && !section.empty()) {
            std::string key = trimmed.substr(0, trimmed.find('='));
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
            std::string lower_key;
            for (char ch : key) {
                lower_key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            }
            if (lower_key.rfind("texture", 0) == 0) {
                std::string value = trimmed.substr(trimmed.find('=') + 1);
                while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                                          value.back() == '\r')) {
                    value.pop_back();
                }
                size_t b = 0;
                while (b < value.size() && (value[b] == ' ' || value[b] == '\t')) ++b;
                value.erase(0, b);
                const std::string base = basename_of_texture(value);
                if (!is_hud_section(section, value) && !is_standard_font_texture(base)) {
                    int size = last_number_in(section, 0);
                    if (size <= 0) size = last_number_in(base, 0);
                    if (size > 0) {
                        // 名字里**不带** suffix —— 引擎按 localization.ltx 的 font_prefix 自己拼
                        const std::string new_base = "ui_font_" + std::to_string(size);
                        const std::string new_value = "ui\\" + new_base;
                        line = raw.substr(0, raw.find('=') + 1);
                        // 保留 `= ` 之后的原空白量（对齐观感）
                        size_t eq = raw.find('=');
                        size_t spaces = eq + 1;
                        while (spaces < raw.size() && (raw[spaces] == ' ' || raw[spaces] == '\t')) {
                            ++spaces;
                        }
                        line = raw.substr(0, spaces) + new_value;
                        out.sizes.push_back(size);
                        ++out.rewritten;
                    }
                }
            }
        }
        out.ltx += line;
        if (!last_line) out.ltx += '\n';
    }
    // 标准 `ui_font_<数字>` 纹理同样需要生成（原样保留那些段也要有图）
    size_t sp = 0;
    while ((sp = out.ltx.find('=', sp)) != std::string::npos) {
        const size_t line_start = out.ltx.rfind('\n', sp);
        const std::string head = out.ltx.substr(line_start == std::string::npos ? 0 : line_start + 1,
                                                sp - (line_start == std::string::npos ? 0 : line_start + 1));
        std::string key;
        for (char ch : head) {
            if (ch != ' ' && ch != '\t') key.push_back(static_cast<char>(std::tolower(
                static_cast<unsigned char>(ch))));
        }
        if (key.rfind("texture", 0) == 0) {
            size_t e = out.ltx.find('\n', sp);
            std::string value = out.ltx.substr(sp + 1, (e == std::string::npos ? out.ltx.size() : e) - sp - 1);
            size_t b = 0;
            while (b < value.size() && (value[b] == ' ' || value[b] == '\t')) ++b;
            value.erase(0, b);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
                value.pop_back();
            }
            const std::string base = basename_of_texture(value);
            if (is_standard_font_texture(base)) {
                out.sizes.push_back(last_number_in(base, 0));
            }
        }
        sp += 1;
    }
    std::sort(out.sizes.begin(), out.sizes.end());
    out.sizes.erase(std::unique(out.sizes.begin(), out.sizes.end()), out.sizes.end());
    out.sizes.erase(std::remove_if(out.sizes.begin(), out.sizes.end(),
                                   [](int s) { return s <= 0; }),
                    out.sizes.end());
    return out;
}

FontPackOutcome build_font_pack(const FontPackRequest& request) {
    FontPackOutcome out;
    // ★ 2026-11-21（用户）：**扫描与生成分两步** —— 游戏版本以扫描判定为准；
    //   `--game` 只在没参照、或参照判定不出时才需要（显式给了但冲突 ⇒ 告警后按判定走）。
    std::string effective_game = request.game;
    // ① 字符集：**统一核心**（两条 writer 都用它）
    if (!request.text_root.empty()) {
        CharsetResult cs;
        if (extract_chars(request.text_root, /*full_cyrillic=*/true, cs)) {
            out.charset_count = cs.chars.size();
            // ★ 2026-11-21（A.R.E.A 实测）：抓字形的顺带把**纯空白文本**报出来 ——
            //   X-Ray 会把它裁空 ⇒ `VERIFY_FAILED ... does not has a text`（原版常用 NBSP 顶着）。
            for (const std::string& sample : cs.whitespace_only) {
                out.warnings_extra.push_back(
                    "空/纯空白文本（生成时会补 U+00A0，避免引擎裁空）：" + sample);
            }
        }
    }
    // ② 参照包扫描（**不再**"有 ref 就只能走矢量"）
    RefFontScan scan;
    if (request.use_ref) {
        scan = scan_ref_font(request.ref);
        if (!scan.ok) {
            out.error = scan.error;
            return out;
        }
        if (!scan.fonts_ltx.empty()) {
            out.segments = static_cast<int>(parse_segments(scan.fonts_ltx).size());
            out.segments_from_ref = true;
            if (out.segments <= 0) {
                out.error = "参照包 fonts.ltx 不含任何段：" + request.ref;
                return out;
            }
        } else {
            // 回落：只有拿到内置模板档才继续
            const int builtin_segments = template_segment_count(effective_game);
            if (builtin_segments < 0) {
                out.error = "参照包缺 fonts.ltx，且没有可回落的内置模板（--game 只认 "
                            "SoC/ClS/CoP）：请补 fonts.ltx 或显式给一个内置档";
                return out;
            }
            out.segments = builtin_segments;
            out.segments_from_ref = false;
        }
        if (!request.writer.empty() && request.writer != "bitmap" &&
            request.writer != "vector") {
            out.error = "未知 writer：「" + request.writer + "」（只支持 bitmap / vector）";
            return out;
        }
    } else {
        out.segments = template_segment_count(effective_game);
        if (out.segments < 0) {
            out.error = effective_game.empty()
                            ? "`--ref builtin` 必须指定 --game SoC|ClS|CoP（内置模板只有这三档）"
                            : ("未知游戏版本：" + effective_game + "（只认 SoC/ClS/CoP）");
            return out;
        }
    }
    if (!request.writer.empty() && request.writer != "bitmap" && request.writer != "vector") {
        out.error = "未知 writer：「" + request.writer + "」（只支持 bitmap / vector）";
        return out;
    }
    if (!request.use_ref && request.writer == "vector") {
        out.error = "`--ref builtin` 只有位图模板，不能配 `--writer vector`；"
                    "矢量请用 `--ref <参照包目录>`";
        return out;
    }
    if (request.use_ref && !scan.game.empty()) {
        if (!effective_game.empty() && effective_game != scan.game) {
            out.warnings_extra.push_back(
                "参照包判定为 " + scan.game + "（cfg=" + scan.cfg_dir + "，dds=" +
                scan.dds_fmt + "），与 --game " + effective_game + " 不同：按判定走");
        }
        effective_game = scan.game;
    }
    if (effective_game.empty()) {
        out.error = request.use_ref
                        ? "判定不出游戏版本（参照包证据不足）：请补 --game SoC|ClS|CoP"
                        : "`--ref builtin` 必须指定 --game SoC|ClS|CoP（内置模板只有这三档）";
        return out;
    }
    out.game = effective_game;
    // ③ writer 决策：显式优先，否则按**证据**（.ttf ⇒ 矢量；ui_font_*.dds ⇒ 位图）
    bool use_vector = false;
    if (request.use_ref) {
        if (!request.writer.empty()) {
            use_vector = (request.writer == "vector");
        } else if (scan.ttf_count > 0 && scan.dds_count == 0) {
            use_vector = true;
        } else if (scan.dds_count > 0 && scan.ttf_count == 0) {
            use_vector = false;
        } else {
            out.error = "参照包的 writer 证据冲突或缺失（" + std::to_string(scan.ttf_count) +
                        " 个 .ttf / " + std::to_string(scan.dds_count) +
                        " 个 ui_font_*.dds）：请用 --writer bitmap|vector 明确指定";
            return out;
        }
    }
    out.vector_path = use_vector;
    // ④ 分流到 writer（只有这一处）
    if (use_vector) {
        if (request.patch_only) {
            out.error = "矢量字号补丁暂不支持（IX-Ray 的字号在 fonts.ltx 的 size，需实测后再发）";
            return out;
        }
        IxrBuildOptions opt;
        opt.pack = request.ref;
        opt.font = request.font;
        opt.out = request.out;
        opt.text_root = request.text_root;
        opt.langs = request.langs.empty() ? request.lang : request.langs;
        opt.merge_glyphs = request.merge_glyphs;
        opt.force = request.force;
        opt.missing_warn = request.missing_warn;

        // ★ 2026-11-25：字符集只有 C++ `extract_chars` 一份实现。这里把最终集合写成
        //   码位文件交给 ixrgen.py；生成器不再自己扫 XML（避免“2935 vs 2974”再次分叉）。
        CharsetResult vector_cs;
        const auto add_chars = [&vector_cs](const std::string& dir) {
            if (dir.empty()) return;
            std::error_code ec;
            if (!std::filesystem::is_directory(core::path_from_utf8(dir), ec)) return;
            CharsetResult part;
            if (!extract_chars(dir, /*full_cyrillic=*/true, part)) return;
            vector_cs.chars.insert(vector_cs.chars.end(), part.chars.begin(), part.chars.end());
            std::sort(vector_cs.chars.begin(), vector_cs.chars.end());
            vector_cs.chars.erase(std::unique(vector_cs.chars.begin(), vector_cs.chars.end()),
                                  vector_cs.chars.end());
        };
        add_chars(request.text_root);
        if (request.use_ref && !request.ref.empty()) {
            add_chars((std::filesystem::path(core::path_from_utf8(request.ref)) / "gamedata" /
                       "configs" / "text").string());
            add_chars((std::filesystem::path(core::path_from_utf8(request.ref)) / "gamedata" /
                       "configs" / "ui").string());
        }
        std::string charset_path;
        if (!vector_cs.chars.empty()) {
            out.charset_count = vector_cs.chars.size();
            const std::string stamp = std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count());
            charset_path = (std::filesystem::temp_directory_path() /
                            ("xrkit_charset_" + stamp + ".txt")).string();
            write_text(charset_path, charset_to_lines(vector_cs.chars));
            opt.charset_file = charset_path;
        }
        struct CharsetFileGuard {
            std::string path;
            ~CharsetFileGuard() { if (!path.empty()) std::filesystem::remove(core::path_from_utf8(path)); }
        } charset_guard{charset_path};
        out.vector_result = ixr_build(opt);
        out.ok = out.vector_result.ok;
        if (!out.ok) out.error = out.vector_result.error;
        // 缺字账目：从 `IXRGEN {...}` 报告里取。
        // ★ 报告里**每个字体**都有 `"missing"/"missing_cps"`（第一个常常是 0），
        //   顶层汇总的 `"missing"` 在最后 ⇒ 取**最后一个** `"missing":`；缺字清单则是
        //   所有 `missing_cps` 的并集（去重）。
        if (out.ok) {
            // 矢量字号不是改 TTF，而是决定运行时要多大的方形图集：
            // 字符数 × 最大字号 ⇒ 4096/8192（只升不降）。
            int max_size = 0;
            for (const std::string& rel : {std::string("gamedata/configs/fonts.ltx"),
                                           std::string("configs/fonts.ltx")}) {
                const std::string path = join(request.ref, rel);
                std::vector<uint8_t> raw;
                std::string err;
                if (!read_file_bytes(path, raw, err)) continue;
                max_size = ixr_max_font_size_in_ltx(std::string(raw.begin(), raw.end()));
                if (max_size > 0) break;
            }
            if (max_size <= 0) max_size = 16;
            const int atlas = ixr_atlas_side_for(out.charset_count, max_size);
            std::string atlas_error;
            if (!ensure_ixr_font_atlas_size(request.out, request.ref, atlas, &atlas_error)) {
                out.ok = false;
                out.error = "IX-Ray FontAtlasSize 未写入：" + atlas_error;
            }
        }
        if (out.ok) {
            const std::string& tail = out.vector_result.stdout_tail;
            const std::size_t at = tail.rfind("\"missing\":");
            if (at != std::string::npos) {
                std::size_t i = at + 10;
                while (i < tail.size() && (tail[i] == ' ' || tail[i] == '\t')) ++i;
                int n = 0;
                while (i < tail.size() && tail[i] >= '0' && tail[i] <= '9') {
                    n = n * 10 + (tail[i] - '0');
                    ++i;
                }
                out.missing = n;
            }
            std::size_t pos = 0;
            while ((pos = tail.find("\"missing_cps\":", pos)) != std::string::npos) {
                const std::size_t open = tail.find('[', pos);
                const std::size_t close = open == std::string::npos ? std::string::npos
                                                                   : tail.find(']', open);
                if (open == std::string::npos || close == std::string::npos) break;
                std::size_t i = open + 1;
                while (i < close) {
                    const std::size_t q1 = tail.find('"', i);
                    if (q1 == std::string::npos || q1 >= close) break;
                    const std::size_t q2 = tail.find('"', q1 + 1);
                    if (q2 == std::string::npos || q2 > close) break;
                    const std::string one = tail.substr(q1 + 1, q2 - q1 - 1);
                    if (one.rfind("U+", 0) == 0 &&
                        std::find(out.missing_cps.begin(), out.missing_cps.end(), one) ==
                            out.missing_cps.end() &&
                        out.missing_cps.size() < 64) {
                        out.missing_cps.push_back(one);
                    }
                    i = q2 + 1;
                }
                pos = close + 1;
            }
        }
        return out;
    }
    PackageOptions opt;
    opt.game = request.game;
    if (request.use_ref) {
        // 有 fonts.ltx 且里面确实定义了可生成的纹理 ⇒ 才用它当模板；
        // 否则回落内置模板（并告警），否则会套一份"写不出任何字库"的模板。
        // 有 fonts.ltx 且**能推出要生成的槽位**才算可用（hud-only 那种推不出 ⇒ 回落内置）
        const bool ref_template_usable =
            !scan.fonts_ltx.empty() &&
            !rewrite_ref_fonts_ltx(scan.fonts_ltx).sizes.empty();
        if (ref_template_usable) {
            // 位图 writer 是**逐字节套模板**：段名/纹理名/空行都必须原样来自参照包。
            opt.fonts_ltx_text = scan.fonts_ltx;
            opt.localization_ltx_text = scan.localization_ltx;
            opt.cfg_dir_override = scan.cfg_dir;
        } else {
            // 回落链：拿不到引用 ⇒ 用内置模板（SoC/ClS/CoP），并明确告警
            opt.cfg_dir_override.clear();
        }
        const GameTemplate* game_tpl = find_game(effective_game);
        if (!scan.dds_fmt.empty()) {
            // 参照包自己是最硬的证据（A.R.E.A = CoP/A8）：格式按参照包，--game 只作回落
            opt.dds_fmt_override = scan.dds_fmt;
        } else if (game_tpl != nullptr) {
            opt.dds_fmt_override = game_tpl->dds_fmt;
        }
    }
    opt.lang = request.lang;
    opt.xml_dir = request.text_root;
    opt.font_path = request.font;
    opt.out_dir = request.out;
    opt.missing_warn = request.missing_warn;
    opt.require_full_cyrillic = request.require_full_cyrillic;
    opt.suffix = request.suffix;
    opt.offset = request.offset;
    opt.only_sizes = request.only_sizes;
    opt.patch_only = request.patch_only;
    opt.font_weight = request.font_weight;
    out.bitmap = build_package(opt);
    if (request.use_ref && !scan.dds_fmt.empty()) {
        const GameTemplate* game_tpl = find_game(effective_game);
        if (game_tpl != nullptr && scan.dds_fmt != game_tpl->dds_fmt) {
            out.bitmap.warnings.push_back(
                std::string("参照包的 DDS 格式是 ") + scan.dds_fmt +
                "（从 ui_font_*.dds 头读出），与 --game " + request.game + " 的 " +
                game_tpl->dds_fmt + " 不同：按**参照包**写");
        }
    }
    if (request.use_ref && !scan.fonts_ltx.empty() && opt.fonts_ltx_text.empty()) {
        // 有 ltx 但没有可生成的纹理 ⇒ 同样回落 10 档，并明确告警
        out.segments = template_segment_count(effective_game);
        out.segments_from_ref = false;
        out.bitmap.warnings.push_back(
            "参照包 fonts.ltx 里没有可生成的 `ui_font_<数字>` 纹理：纹理/段表回落到内置模板档「" +
            effective_game + "」，字号固定 10 档");
    } else if (request.use_ref && scan.fonts_ltx.empty()) {
        out.bitmap.warnings.push_back(
            "参照包没有可用的 fonts.ltx（缺文件）：纹理/段表回落到内置模板档「" +
            effective_game + "」，字号固定 10 档");
    }
    out.ok = out.bitmap.ok;
    if (!out.ok) out.error = out.bitmap.error;
    return out;
}

FontSizePatchResult build_font_size_patch(const FontSizePatchRequest& request) {
    FontSizePatchResult res;
    if (request.ref.empty()) {
        res.error = "缺参照包（fonts.ltx 来源）";
        return res;
    }
    if (request.offset == 0) {
        res.error = "offset=0 就是标准包，不需要字号补丁";
        return res;
    }
    std::string src;
    for (const std::string& candidate :
         {join(join(request.ref, "gamedata"), "configs/fonts.ltx"),
          join(request.ref, "configs/fonts.ltx")}) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(core::path_from_utf8(candidate), ec)) {
            src = candidate;
            break;
        }
    }
    if (src.empty()) {
        res.error = "参照包缺 gamedata/configs/fonts.ltx：" + request.ref;
        return res;
    }
    std::vector<uint8_t> bytes;
    std::string read_error;
    if (!read_file_bytes(src, bytes, read_error)) {
        res.error = "读不出 fonts.ltx：" + read_error;
        return res;
    }
    const std::string text(bytes.begin(), bytes.end());
    std::string out;
    out.reserve(text.size() + 64);
    int changed = 0;
    int max_new_size = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        std::size_t k = 0;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
        if (k < line.size() && line[k] != ';') {
            const std::size_t key_start = k;
            while (k < line.size() &&
                   std::isalpha(static_cast<unsigned char>(line[k])) != 0) {
                ++k;
            }
            std::string key = line.substr(key_start, k - key_start);
            for (char& c : key) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (key == "size") {
                while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
                if (k < line.size() && line[k] == '=') {
                    ++k;
                    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
                    const std::size_t num_start = k;
                    while (k < line.size() &&
                           std::isdigit(static_cast<unsigned char>(line[k])) != 0) {
                        ++k;
                    }
                    if (k > num_start) {
                        const int old_size = std::atoi(line.substr(num_start, k - num_start).c_str());
                        const int new_size = std::max(1, old_size + request.offset);
                        line.replace(num_start, k - num_start, std::to_string(new_size));
                        max_new_size = std::max(max_new_size, new_size);
                        ++changed;
                    }
                }
            }
        }
        out += line;
        if (nl == std::string::npos) break;
        out += '\n';
        pos = nl + 1;
    }
    if (changed == 0) {
        res.error = "fonts.ltx 里没有可改的 `size = N` 行：" + src;
        return res;
    }
    const std::string dest = join(join(request.out, "gamedata"), "configs/fonts.ltx");
    std::error_code ec;
    std::filesystem::create_directories(
        core::path_from_utf8(join(join(request.out, "gamedata"), "configs")), ec);
    if (ec || !write_text(dest, out)) {
        res.error = "写不出字号补丁：" + dest;
        return res;
    }
    // 字号补丁也可能把引擎图集撑爆：按参照包字符集 + 新最大字号重算。
    const int atlas = ixr_atlas_side_for(ixr_charset_count_for_ref(request.ref),
                                         max_new_size > 0 ? max_new_size : 16);
    std::string atlas_error;
    if (!ensure_ixr_font_atlas_size(request.out, request.ref, atlas, &atlas_error)) {
        res.error = "IX-Ray FontAtlasSize 未写入：" + atlas_error;
        return res;
    }
    res.ok = true;
    res.out_file = dest;
    res.sizes_changed = changed;
    return res;
}


// ★ 2026-11-21（用户口径）：**纯普通空白的文本 ⇒ 改成 U+00A0（NBSP）**。
//   X-Ray 载入时会把可裁剪空白（U+0020/U+0009）裁掉 ⇒ 文本变空 ⇒
//   `VERIFY_FAILED ... string table entry does not has a text`（A.R.E.A 的 gun_jammed 就是这样）。
//   只处理"全是 ASCII 空白"的条目；已经是 NBSP/全角空格的保持原样。返回改动的条数。
int fix_whitespace_only(std::string& text) {
    int fixed = 0;
    size_t pos = 0;
    while ((pos = text.find("<text", pos)) != std::string::npos) {
        const size_t gt = text.find('>', pos);
        if (gt == std::string::npos) break;
        // <text/> 也是空文本：展开成 <text>Â </text>。
        if (gt > pos && text[gt - 1] == '/') {
            text.replace(gt - 1, 2, ">\xC2\xA0</text>");
            ++fixed;
            pos = gt + 1;
            continue;
        }
        const size_t end = text.find("</text", gt + 1);
        if (end == std::string::npos) break;
        const size_t body_at = gt + 1;
        const size_t body_len = end - body_at;
        // 完全空的 <text></text> 与纯空格/Tab 同样处理：X-Ray 会裁成空文本。
        bool all_ascii_ws = true;
        for (size_t i = body_at; i < end && all_ascii_ws; ++i) {
            const char ch = text[i];
            if (ch != ' ' && ch != '\t') all_ascii_ws = false;
        }
        if (all_ascii_ws) {
            text.replace(body_at, body_len, "\xC2\xA0");
            ++fixed;
            pos = body_at + 2;
        } else {
            pos = end + 1;
        }
    }
    return fixed;
}


PackageResult build_package(const PackageOptions& opt) {
    namespace fs = std::filesystem;
    PackageResult res;
    // ★ 2026-11-21：模板可以是**外部传入**（从参照包扫出来的 fonts.ltx），
    //   不再只认内置 `kGameTemplates`（那样扫参照包就只剩矢量一条路）。
    const GameTemplate* builtin_game = find_game(opt.game);
    GameTemplate external_game{};
    const GameTemplate* game = builtin_game;
    if (!opt.fonts_ltx_text.empty()) {
        external_game.game = opt.game.empty() ? "ref" : opt.game.c_str();
        external_game.cfg_dir = opt.cfg_dir_override.empty() ? "configs"
                                                             : opt.cfg_dir_override.c_str();
        external_game.dds_fmt = opt.dds_fmt_override.empty() ? "8888"
                                                             : opt.dds_fmt_override.c_str();
        external_game.fonts_ltx = opt.fonts_ltx_text.c_str();
        external_game.localization_ltx =
            opt.localization_ltx_text.empty()
                ? (builtin_game != nullptr ? builtin_game->localization_ltx : "")
                : opt.localization_ltx_text.c_str();
        game = &external_game;
    }
    if (game == nullptr) {
        res.error = "未知游戏版本：" + opt.game;
        return res;
    }
    const TextRootLayout layout = resolve_text_root(opt.xml_dir, opt.lang);
    if (!layout.ok) {
        res.error = layout.error;
        return res;
    }
    const std::string xml_root = core::path_to_utf8(layout.text_dir.string());
    CharsetResult cs;
    // ★ full_cyrillic 内置：完整西里尔 + 必需字符一律纳入（不再读 opt.full_cyrillic）
    if (!extract_chars(xml_root, /*full_cyrillic=*/true, cs)) {
        res.error = cs.error.empty() ? ("xml 目录不存在：" + xml_root) : cs.error;
        return res;
    }
    // ★★ 2026-10-07（审计补充 A1-4）：**打不开的文件必须计入失败** —— 原来那种文件被当成
    //   "空文件"，于是它的字符全被静默丢掉、包照样出成功。
    if (cs.files_unreadable > 0) {
        res.error = "有 " + std::to_string(cs.files_unreadable) +
                    " 个 XML 读不出来（被占用/权限不足/路径过长），字符集会缺它们的内容 ⇒ "
                    "不出包（第一份：" +
                    (cs.guessed.empty() ? std::string("?") : cs.guessed.front()) + "）";
        return res;
    }
    if (cs.chars.empty()) {
        res.error = "xml 目录为空或没有 XML 文件";
        return res;
    }

    // ── 字体守卫（**在创建任何目录之前**）：字体画不出汉字/西里尔时，整套图集会是同一个
    //    `.notdef` 方框却照样报"完成" —— 这里直接拒绝，且不留半成品 gamedata。
    {
        const std::vector<uint32_t> miss = font_missing_chars(opt.font_path, cs.chars);
        if (!miss.empty() && !opt.missing_warn) {
            std::string list;
            for (size_t i = 0; i < miss.size() && i < 12; ++i) {
                // ★ U+XXXX 必须是十六进制（修前打印十进制，读起来像另一个码位）
                char buf[16] = {};
                std::snprintf(buf, sizeof(buf), "U+%04X", static_cast<unsigned>(miss[i]));
                list += std::string(buf) + " ";
            }
            res.error = "所选字体画不出这些字符（图集会全部变成同一个方框）：" + list +
                        "—— 请改用 msyh / simsun / simhei 等含中日韩字形的字体";
            return res;
        }
        if (!miss.empty() && opt.missing_warn) {
            // --on-missing warn：语料缺字降级为警告（抓取/预览用），但仍然**说出来**
            std::string list;
            for (std::size_t i = 0; i < miss.size() && i < 32; ++i) {
                if (i) list += ",";
                char buf[16] = {};
                std::snprintf(buf, sizeof(buf), "U+%04X", static_cast<unsigned>(miss[i]));
                list += buf;
            }
            if (miss.size() > 32) list += "…(+" + std::to_string(miss.size() - 32) + ")";
            res.warnings.push_back("MISSING used=" + std::to_string(miss.size()) +
                                   " 个语料用字在所选字体里画不出：" + list +
                                   "；已按 --on-missing warn 继续出包（这些字会显示方框）");
        }
        const std::vector<uint32_t> req = required_chars();
        const std::vector<uint32_t> req_miss = font_unrenderable(opt.font_path, req);
        if (!req_miss.empty()) {
            // ★ 2026-11-06：full_cyrillic 内置后，缺必需字形**升级为可见警告**（不回退成静默）：
            //   · 语料里真实出现的字缺了 ⇒ 上面的 `miss` 检查已经硬失败（不出包）；
            //   · 这里 `required_chars()` 是**基线全集**（ASCII/西里尔块/桥接/生僻补集）——
            //     字体不含西里尔时它必然非空，若一律硬失败，会误伤"中文语料 + 无西里尔字体"的既有产物。
            std::string list;
            for (std::size_t i = 0; i < req_miss.size() && i < 32; ++i) {
                if (i) list += ",";
                char buf[16] = {};
                std::snprintf(buf, sizeof(buf), "U+%04X", static_cast<unsigned>(req_miss[i]));
                list += buf;
            }
            if (req_miss.size() > 32) list += "…(+" + std::to_string(req_miss.size() - 32) + ")";
            if (opt.require_full_cyrillic) {
                res.error = "所选字体缺 " + std::to_string(req_miss.size()) +
                            " 个基线必需字形（西里尔/特殊字符）：" + list +
                            "。已按 --require-full-cyrillic 要求全量覆盖 ⇒ 不出包；"
                            "请换含西里尔的字体（Noto Sans / GoNotoKurrent）或用 IX-Ray 矢量包补字形";
                return res;
            }
            // 基线缺失但当前语料没用到的，不再打 warn：这类提示会被误读成
            // “字体选错了”。真正用到的字缺失已在上面的 `miss` 分支硬失败。
            // 需要全量西里尔时用 --require-full-cyrillic（缺则不出包）。
        }
    }

    // ★★ 2026-10-30（交接区"扫描一次、后面全自动"）：产物里带了 `_xrkit_profile.json`
    //   ⇒ 语言以它为准（`--ori-tree` 扫出来的证据），不许再按默认值自己猜。
    //   查找顺序：<out>/_xrkit_profile.json → <out>/../_xrkit_profile.json（out 常是 ori/gamedata）。
    //   这里只读 `"lang":"…"`；文件坏了就 warn 并保留页面给的语言（零静默）。
    std::string lang_from_profile;   // 非空 ⇒ 覆盖页面语言（证据优先）
    for (const char* candidate : {"", ".."}) {
        const std::string dir = (std::string(candidate).empty())
                                    ? opt.out_dir
                                    : join(opt.out_dir, candidate);
        const std::string prof = join(dir, "_xrkit_profile.json");
        // 2026-11-20（H5）：profile 也走上限（512 MB）
        std::string body;
        std::string read_error;
        if (!core::read_file_capped(prof, body, read_error)) continue;
        const size_t key = body.find("\"lang\":\"");
        if (key == std::string::npos) {
            res.warnings.push_back("profile 里没有 lang 字段，沿用页面语言：" + opt.lang);
            break;
        }
        const size_t begin = key + std::string("\"lang\":\"").size();
        const size_t endq = body.find('"', begin);
        if (endq == std::string::npos) break;
        const std::string from_profile = body.substr(begin, endq - begin);
        if (!from_profile.empty() && from_profile != opt.lang) {
            res.warnings.push_back("语言采用产物内 profile：" + from_profile +
                                   "（页面给的是 " + opt.lang + "）");
            lang_from_profile = from_profile;
        }
        break;
    }

    // `opt` 是 const：用局部变量承载"证据优先"的语言，后面所有用到语言的地方都用它
    const std::string lang = lang_from_profile.empty() ? opt.lang : lang_from_profile;
    res.lang = lang;

    const std::string final_gd = join(opt.out_dir, "gamedata");
    const std::string out_gd = final_gd + ".xrkit_part";
    remove_tree(out_gd);
    const std::string tex_dir = join(join(out_gd, "textures"), "ui");
    const std::string cfg_root = join(out_gd, game->cfg_dir);
    const std::string text_dir = join(join(cfg_root, "text"), lang);
    std::error_code ec;
    std::filesystem::create_directories(core::path_from_utf8(tex_dir), ec);
    if (!opt.patch_only) {
        std::filesystem::create_directories(core::path_from_utf8(text_dir), ec);
    }
    if (ec) {
        res.error = "建目录失败：" + ec.message();
        return res;
    }

    // ── 字库（任一处失败就把 gamedata 整个删掉，绝不留半成品）
    // ★ 2026-11-21（用户口径）：**有 fonts.ltx 就按它生成**（里面定义了几个字号就做几个）；
    //   没有参照 / 参照缺 fonts.ltx ⇒ 内置模板，固定 10 档。
    std::vector<FontSize> slots;
    // ★ 2026-11-21：**模板统一走改写** —— 段表整段保留；非标准纹理名按段名数字生成。
    //   ★ 2026-11-22（用户纠正）：`--suffix` 是 localization.ltx 的 `font_prefix`，
    //   **不进 fonts.ltx** —— 文件叫 `ui_font_11_chs.dds`，ltx 仍写 `ui\ui_font_11`，
    //   引擎载入时按 font_prefix 自己拼；写进 ltx 会变成 `_chs_chs`。
    const std::string template_text =
        opt.fonts_ltx_text.empty() ? std::string(game->fonts_ltx) : opt.fonts_ltx_text;
    const RefFontsLtx ref = rewrite_ref_fonts_ltx(template_text);
    std::string effective_fonts_ltx = ref.ltx;
    for (int size : ref.sizes) slots.push_back(FontSize{size, size >= 16 ? 1 : 0});
    if (ref.rewritten > 0) {
        res.warnings.push_back("fonts.ltx 有 " + std::to_string(ref.rewritten) +
                               " 行纹理引用按段名数字映射到标准字号（非标准纹理名）");
    }
    if (slots.empty()) slots.assign(std::begin(kFontSizes), std::end(kFontSizes));
    for (const FontSize& slot : slots) {
        if (!opt.only_sizes.empty() &&
            std::find(opt.only_sizes.begin(), opt.only_sizes.end(), slot.size) ==
                opt.only_sizes.end()) {
            continue;
        }
        const int render_size = slot.size + opt.offset;
        FontProduct product;
        if (!render_font(opt.font_path, cs.chars, render_size, slot.x2 != 0, game->dds_fmt,
                         product, opt.font_weight)) {
            res.error = "字号 " + std::to_string(slot.size) + " 渲染失败：" + product.error;
            remove_tree(out_gd);
            return res;
        }
        const std::string base =
            join(tex_dir, "ui_font_" + std::to_string(slot.size) + opt.suffix);
        if (!write_bytes(base + ".dds", product.dds.data(), product.dds.size())) {
            res.error = "写不出 " + base + ".dds";
            remove_tree(out_gd);
            return res;
        }
        // 1.x：`open(path, "w", encoding="ascii")` ⇒ 文本模式把 \n 翻成 \r\n
        if (!write_text(base + ".ini", to_windows_newlines(product.ini))) {
            res.error = "写不出 " + base + ".ini";
            remove_tree(out_gd);
            return res;
        }
        ++res.fonts_written;
    }

    drop_legacy_manifest(opt.out_dir);
    const std::vector<std::string> staged_fonts = collect_staged_fonts(out_gd);
    if (opt.patch_only) {
        // ★ 2026-11-10：字号补丁 = **只有字体纹理/INI**，绝不写文本、脚本、fonts.ltx。
        std::string commit_error;
        if (!commit_staged_gamedata(out_gd, final_gd, &commit_error)) {
            res.error = commit_error;
            remove_tree(out_gd);
            return res;
        }
        // 字号补丁：只增不删 —— 清单取并集
        {
            std::vector<std::string> merged = read_font_manifest(opt.out_dir);
            for (const std::string& rel : staged_fonts) {
                if (std::find(merged.begin(), merged.end(), rel) == merged.end()) {
                    merged.push_back(rel);
                }
            }
            std::sort(merged.begin(), merged.end());
            write_font_manifest(opt.out_dir, merged);
        }
        res.ok = true;
        res.out_gamedata = final_gd;
        return res;
    }

    // ── XML：只扫**顶层**（1.x `sorted(os.listdir(xml_dir))`，与 extract_chars 的递归不同），
    //    一律转无 BOM UTF-8，并把第一条声明的 encoding 改成 utf-8。
    std::vector<std::string> xmls;
    for (std::filesystem::directory_iterator it(core::path_from_utf8(xml_root), ec), end;
         it != end; it.increment(ec)) {
        // ★ A1-4 的附带面：枚举出错原来 `break`（**静默截断** XML 列表）⇒ 现在明确报错。
        if (ec) {
            res.error = "枚举 xml 目录失败：" + ec.message();
            remove_tree(out_gd);
            return res;
        }
        if (!it->is_regular_file(ec)) continue;
        std::string name = core::path_to_utf8(it->path().filename());
        if (name.size() < 4) continue;
        std::string tail = name.substr(name.size() - 4);
        for (char& c : tail) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (tail == ".xml") xmls.push_back(name);
    }
    if (ec) {
        res.error = "枚举 xml 目录失败：" + ec.message();
        remove_tree(out_gd);
        return res;
    }
    std::sort(xmls.begin(), xmls.end());
    for (const std::string& name : xmls) {
        const std::string src = join(xml_root, name);
        const std::string dst = join(text_dir, name);
        std::vector<uint8_t> raw;
        std::string read_error;
        // ★★ 2026-10-07（审计补充 A1-4）：**打不开 ≠ 空文件** —— 原来打不开时 `decode_xml_bytes({})`
        //   必然成功 ⇒ 写出一个**空 XML** 并记成功。现在明确报错并计入失败。
        if (!read_file_bytes(src, raw, read_error)) {
            res.error = "读不出 " + src + "：" + read_error;
            remove_tree(out_gd);
            return res;
        }
        std::string text;
        std::string enc;
        bool trusted = false;
        if (!decode_xml_bytes(raw, text, enc, trusted)) {
            // 1.x 在这一步有 `raw.decode("windows-1251", errors="replace")` 兜底，但那条路
            // 实际上不可达（decode_bytes 的 latin-1 保底永不失败）。这里**报错而不是静默
            // 塞原始字节** —— 原样写出去只会得到一个看着像 XML 的坏文件。
            res.error = "XML 解不出来（本实现认为 1.x 的兜底分支不可达）：" + name;
            remove_tree(out_gd);
            return res;
        }
        if (!trusted) res.warnings.push_back(name + ": " + enc);
        std::string body = rewrite_xml_declaration_encoding(text);
        res.ws_fixed += fix_whitespace_only(body);
        if (!write_text(dst, body)) {
            res.error = "写不出 " + dst;
            remove_tree(out_gd);
            return res;
        }
        ++res.xml_written;
    }

    // ── 包根模式：把 scripts / configs/gameplay 一并带进包。
    //   只认“能从文本路径反推出 gamedata 父目录”的情况；纯文本目录不猜。
    if (!layout.package_root.empty()) {
        std::string copy_error;
        const fs::path package_gamedata = layout.package_root / "gamedata";
        res.scripts_copied = copy_tree_files(package_gamedata / "scripts",
                                             core::path_from_utf8(out_gd) / "scripts",
                                             &copy_error);
        res.gameplay_copied = copy_tree_files(package_gamedata / "configs" / "gameplay",
                                              core::path_from_utf8(out_gd) / "configs" /
                                                  "gameplay",
                                              &copy_error);
        if (!copy_error.empty()) {
            res.error = copy_error;
            remove_tree(out_gd);
            return res;
        }
    }

    // ── fonts.ltx + localization.ltx
    // ★ 1.x 用 `open(..., "w", encoding="utf-8")`（**文本模式**）⇒ \n 翻成 \r\n；
    //   而 XML 那批用的是 `newline=""`（不翻译）。两者不一样，别写反了。
    std::string loc = game->localization_ltx;
    replace_all(loc, "_#LANG#", opt.suffix);
    replace_all(loc, "#LANG#", lang);
    if (!write_text(join(cfg_root, "fonts.ltx"),
                    to_windows_newlines(effective_fonts_ltx)) ||
        !write_text(join(cfg_root, "localization.ltx"), to_windows_newlines(loc))) {
        res.error = "写不出 fonts.ltx / localization.ltx";
        remove_tree(out_gd);
        return res;
    }

    std::string commit_error;
    if (!commit_staged_gamedata(out_gd, final_gd, &commit_error)) {
        res.error = commit_error;
        remove_tree(out_gd);
        return res;
    }
    {
        const std::vector<std::string> previous = read_font_manifest(opt.out_dir);
        for (const std::string& rel : previous) {
            if (!is_font_rel(rel)) continue;
            if (std::binary_search(staged_fonts.begin(), staged_fonts.end(), rel)) continue;
            std::error_code rm_ec;
            const std::string abs = final_gd + "/" + rel.substr(std::string("gamedata/").size());
            std::filesystem::remove(core::path_from_utf8(abs), rm_ec);
            if (!rm_ec) res.stale_removed.push_back(rel);
        }
        write_font_manifest(opt.out_dir, staged_fonts);
    }
    res.ok = true;
    res.out_gamedata = final_gd;
    return res;
}

}  // namespace xrkit::engine::font
