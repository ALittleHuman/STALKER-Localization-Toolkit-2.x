#include "xrkit/core/theme.h"
#include "xrkit/core/io.h"

#include "xrkit/core/atomic_write.h"   // M-shell-2 / H-02：设置文件走原子写
#include "xrkit/core/log.h"             // H-02：迁移与失败都要留痕（零静默）
#include "xrkit/core/path.h"

#include <filesystem>
#include <mutex>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace xrkit::core {
namespace {

// 生成物（tools/gen_theme_tables.py，门禁 [13] 的 `--check` 锁）
#include "theme_tables.inc"  // NOLINT

constexpr int kRoleCount = static_cast<int>(sizeof(kThemeRoles) / sizeof(kThemeRoles[0]));
constexpr int kFontCount = static_cast<int>(sizeof(kThemeFonts) / sizeof(kThemeFonts[0]));
constexpr int kBgRoleCount = static_cast<int>(sizeof(kBgRoles) / sizeof(kBgRoles[0]));

ThemeMode g_mode = ThemeMode::Dark;

// 2.x 配色覆盖，只影响界面表现。
// 不要直接修改生成的 theme_tables.inc；覆盖值集中在这里。
struct ColorOverride {
    const char* role;
    const char* dark;
    const char* light;
};
constexpr ColorOverride kOverrides[] = {
    {"bg", "#1e2124", "#f4f5f7"},
    {"surface", "#26292d", "#ffffff"},
    {"surface2", "#2b2f33", "#eef0f3"},
    {"border", "#3a3f45", "#d8dce1"},
    {"accent", "#4c9ed9", "#2b6cb0"},
    {"accent_hover", "#63b0e6", "#3a7cc0"},
    {"text", "#e8eaed", "#1f2328"},
    {"text_dim", "#a8b0b8", "#5a636b"},
    {"text_bright", "#ffffff", "#000000"},
    {"entry_bg", "#23262a", "#ffffff"},
    {"selected", "#31363b", "#dce7f5"},
    {"scroll_border", "#3a3f45", "#cdd3da"},
    {"sash", "#2f3338", "#e3e6ea"},
    {"sash_light", "#4c9ed9", "#2b6cb0"},
    {"red", "#d9534f", "#c0392b"},
    {"green", "#5cb85c", "#2f8f46"},
    {"yellow", "#e5c07b", "#9a7b1f"},
    {"orange", "#e08b4a", "#c46a1f"},
};

const char* override_color(ThemeMode mode, const char* role) {
    if (role == nullptr) return nullptr;
    for (const ColorOverride& o : kOverrides) {
        if (std::strcmp(o.role, role) == 0) {
            return (mode == ThemeMode::Light) ? o.light : o.dark;
        }
    }
    return nullptr;
}
double g_ui_scale = 1.0;

std::string trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

}  // namespace

// ── 令牌 ───────────────────────────────────────────────────────────────

int theme_role_count() { return kRoleCount; }

const char* theme_role(int index) {
    if (index < 0 || index >= kRoleCount) return nullptr;
    return kThemeRoles[index];
}

const char* theme_color(ThemeMode mode, const char* role) {
    if (role == nullptr) return nullptr;
    // 先查覆盖表，未覆盖时再使用生成表。
    if (const char* over = override_color(mode, role); over != nullptr) return over;
    for (int i = 0; i < kRoleCount; ++i) {
        if (std::strcmp(kThemeRoles[i], role) != 0) continue;
        return (mode == ThemeMode::Light) ? kThemeLight[i] : kThemeDark[i];
    }
    return nullptr;
}

ThemeMode theme_mode() { return g_mode; }
void set_theme_mode(ThemeMode mode) { g_mode = mode; }

const char* theme_mode_name(ThemeMode mode) {
    return (mode == ThemeMode::Light) ? "light" : "dark";
}

bool theme_mode_from_name(const std::string& name, ThemeMode& out) {
    const std::string lower = [&name] {
        std::string s = name;
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }();
    if (lower == "dark") {
        out = ThemeMode::Dark;
        return true;
    }
    if (lower == "light") {
        out = ThemeMode::Light;
        return true;
    }
    return false;
}

const char* theme_color_current(const char* role) { return theme_color(g_mode, role); }

int theme_bg_role_count() { return kBgRoleCount; }
const char* theme_bg_role(int index) {
    if (index < 0 || index >= kBgRoleCount) return nullptr;
    return kBgRoles[index];
}

int theme_font_count() { return kFontCount; }
const ThemeFontSpec& theme_font(int index) {
    static const ThemeFontSpec kFallback{"font", "Segoe UI", 12, false};
    if (index < 0 || index >= kFontCount) return kFallback;
    // 生成表里的行结构名是 `ThemeFontRow`（避开与公开头同名的"不明确符号"）
    static thread_local ThemeFontSpec row;
    row = ThemeFontSpec{kThemeFonts[index].role, kThemeFonts[index].family,
                        kThemeFonts[index].size, kThemeFonts[index].bold != 0};
    return row;
}

// ── HiDPI ─────────────────────────────────────────────────────────────

void set_ui_scale(double value) { g_ui_scale = (value > 0.0) ? value : 1.0; }
double ui_scale() { return g_ui_scale; }

int px(int value) {
    // 按界面缩放转换像素，使用四舍六入五成双。
    const double scaled = static_cast<double>(value) * g_ui_scale;
    return static_cast<int>(std::nearbyint(scaled));
}

// ── user.ltx ──────────────────────────────────────────────────────────

LtxData parse_ltx(const std::string& text) {
    LtxData data;
    std::string section;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t end = text.find('\n', pos);
        const std::string raw =
            text.substr(pos, (end == std::string::npos) ? std::string::npos : end - pos);
        pos = (end == std::string::npos) ? text.size() + 1 : end + 1;

        const std::string line = trim(raw);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            if (std::find(data.sections.begin(), data.sections.end(), section) ==
                data.sections.end()) {
                data.sections.push_back(section);
                data.items.emplace_back();
            }
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        if (std::find(data.sections.begin(), data.sections.end(), section) ==
            data.sections.end()) {
            data.sections.push_back(section);
            data.items.emplace_back();
        }
        const size_t index =
            static_cast<size_t>(std::find(data.sections.begin(), data.sections.end(), section) -
                                data.sections.begin());
        auto& bucket = data.items[index];
        bool replaced = false;
        for (auto& kv : bucket) {
            if (kv.first == key) {
                kv.second = value;
                replaced = true;
                break;
            }
        }
        if (!replaced) bucket.emplace_back(key, value);
    }
    return data;
}

std::string render_ltx(const LtxData& data) {
    std::string out;
    bool first = true;
    for (size_t i = 0; i < data.sections.size(); ++i) {
        if (!first) out += "\n\n";
        first = false;
        out += "[" + data.sections[i] + "]\n";
        bool first_item = true;
        for (const auto& kv : data.items[i]) {
            if (!first_item) out += "\n";
            first_item = false;
            out += kv.first + " = " + kv.second;
        }
    }
    if (!first) out += "\n";
    return out;
}

std::string app_dir() {
#if defined(_WIN32)
    // 获取 exe 路径时逐步扩大缓冲区；返回长度为 0 或等于缓冲区大小都可能表示被截断。
    DWORD size = MAX_PATH;
    while (size <= 32768) {
        std::wstring buffer(static_cast<size_t>(size), L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), size);
        if (n > 0 && n < size) {
            buffer.resize(static_cast<size_t>(n));
            std::filesystem::path exe(buffer);
            return path_to_utf8(exe.parent_path());
        }
        size *= 2;
    }
#endif
    return ".";
}

std::string user_ltx_path() {
#if defined(_WIN32)
    const std::string dir = app_dir();
    if (dir != ".") return path_to_utf8(path_from_utf8(dir) / L"xrkit_user.ltx");
#endif
    return "xrkit_user.ltx";
}

// 设置文件使用 xrkit_user.ltx，避免覆盖游戏自己的 user.ltx。
// 历史 user.ltx 只在新文件不存在且包含本工具写入的键时迁移一次；
// 迁移使用原子写，历史文件不删除也不修改。
std::string legacy_user_ltx_path() {
#if defined(_WIN32)
    const std::string dir = app_dir();
    if (dir != ".") return path_to_utf8(path_from_utf8(dir) / L"user.ltx");
#endif
    return "user.ltx";
}

namespace {

bool user_file_exists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path_from_utf8(path), ec);
}

// 历史文件包含本工具写入的键时才视为可迁移配置。
bool has_our_keys(const LtxData& data) {
    for (size_t i = 0; i < data.sections.size(); ++i) {
        const std::string& section = data.sections[i];
        for (const auto& kv : data.items[i]) {
            if (section == kPrefSection && (kv.first == "mode" || kv.first == "scale")) return true;
            if (section == "ffmpeg" && (kv.first == "path" || kv.first == "probe")) return true;
        }
    }
    return false;
}

}  // namespace

int migrate_legacy_user_config() {
    const std::string target = user_ltx_path();
    const std::string legacy = legacy_user_ltx_path();
    if (user_file_exists(target)) return 0;      // 新文件已存在
    if (!user_file_exists(legacy)) return 0;     // 没有历史文件
    // 读取历史文件时使用统一上限，读取失败按没有该文件处理。
    std::string text;
    std::string read_error;
    if (!read_file_capped(legacy, text, read_error)) {
        log(Level::Warn, "历史 user.ltx 未迁移：" + read_error);
        return 0;
    }
    const LtxData data = parse_ltx(text);
    if (!has_our_keys(data)) return 0;   // 不含本工具写入的键时不迁移
    std::string error;
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    // 第三个参数是 atomic，不是 overwrite。
    if (!write_file_atomic(target, bytes, /*atomic=*/true, error)) {
        log(Level::Warn, "历史 user.ltx 未能迁移到 " + target + "：" + error);
        return -1;
    }
    int sections = 0;
    for (const std::string& section : data.sections) {
        if (section == kPrefSection || section == "ffmpeg") ++sections;
    }
    log(Level::Info, "从历史 user.ltx 迁移了 " + std::to_string(sections) +
                         " 个段到 " + target + "（原文件未改动）");
    return sections;
}

namespace {

struct UserConfigCache {
    std::mutex mutex;
    std::string key;
    LtxData data;
    bool valid = false;
};

UserConfigCache& user_config_cache() {
    static UserConfigCache cache;
    return cache;
}

// key = 路径 + 大小 + mtime：文件被外部改过（换机器 / 手工编辑 / 迁移）⇒ key 变 ⇒ 重读。
std::string user_config_key(const std::string& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return path + "|missing";
    const auto stamp = std::filesystem::last_write_time(path, ec);
    if (ec) return path + "|" + std::to_string(size);
    return path + "|" + std::to_string(size) + "|" +
           std::to_string(static_cast<long long>(stamp.time_since_epoch().count()));
}

void invalidate_user_config_cache() {
    UserConfigCache& cache = user_config_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    cache.valid = false;
    cache.key.clear();
}

}  // namespace

LtxData load_user_config() {
    // 每个进程首次读取设置时尝试迁移历史 user.ltx。
    static const int kMigrated = migrate_legacy_user_config();
    (void)kMigrated;
    const std::string path = user_ltx_path();
    const std::string key = user_config_key(path);
    // 按路径、大小和修改时间缓存设置，写设置时显式失效。
    {
        UserConfigCache& cache = user_config_cache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.valid && cache.key == key) return cache.data;
    }
    // 读取设置文件使用统一上限；失败时回落默认并记录原因。
    std::string text;
    std::string read_error;
    LtxData parsed;
    if (!read_file_capped(path, text, read_error)) {
        log(Level::Warn, "读 user.ltx 失败：" + read_error);
    } else {
        parsed = parse_ltx(text);
    }
    {
        UserConfigCache& cache = user_config_cache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        cache.key = key;
        cache.data = parsed;
        cache.valid = true;
    }
    return parsed;
}

std::string load_user_value(const std::string& section, const std::string& key,
                            const std::string& fallback) {
    const LtxData data = load_user_config();
    for (size_t i = 0; i < data.sections.size(); ++i) {
        if (data.sections[i] != section) continue;
        for (const auto& kv : data.items[i]) {
            if (kv.first == key) return kv.second;
        }
    }
    return fallback;
}

bool save_user_values(const std::string& section,
                      const std::vector<std::pair<std::string, std::string>>& values) {
    LtxData data = load_user_config();
    size_t index = static_cast<size_t>(
        std::find(data.sections.begin(), data.sections.end(), section) - data.sections.begin());
    if (index >= data.sections.size()) {
        data.sections.push_back(section);
        data.items.emplace_back();
    }
    for (const auto& kv : values) {
        auto& bucket = data.items[index];
        bool replaced = false;
        for (auto& item : bucket) {
            if (item.first == kv.first) {
                item.second = kv.second;
                replaced = true;
                break;
            }
        }
        if (!replaced) bucket.push_back(kv);
    }
    // 设置使用原子写：同目录 .part、写后校验、同盘 rename；失败时返回 false。
    // 写回会丢失原文件中的注释和空行，这是既定行为。
    const std::string text = to_windows_newlines(render_ltx(data));
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    std::string error;
    const bool written = write_file_atomic(user_ltx_path(), bytes, /*atomic=*/true, error,
                                          WriteVerify::Streamed);
    if (written) invalidate_user_config_cache();   // 下一次读一定重解析（防 mtime 粒度不够）
    return written;
}

bool save_user_value(const std::string& section, const std::string& key,
                     const std::string& value) {
    return save_user_values(section, {{key, value}});
}

// ── 用户偏好：主题 / 界面大小（键名与读写形态见 core/theme.h 的说明）──

ThemeMode load_theme_mode(ThemeMode fallback) {
    const std::string raw = load_user_value(kPrefSection, kPrefModeKey, "");
    ThemeMode mode = fallback;
    if (theme_mode_from_name(raw, mode)) return mode;
    return fallback;   // 缺键/垃圾值 ⇒ 默认（口径：**不改默认值**）
}

bool save_theme_mode(ThemeMode mode) {
    return save_user_value(kPrefSection, kPrefModeKey, theme_mode_name(mode));
}

double load_ui_scale(double fallback) {
    const std::string raw = trim(load_user_value(kPrefSection, kPrefScaleKey, ""));
    if (raw.empty()) return fallback;
    // 只认十进制浮点（`strtod` 的 `end` 必须走到串尾 ⇒ "1.1abc" 不算）
    char* end = nullptr;
    const double value = std::strtod(raw.c_str(), &end);
    if (end == nullptr || *end != '\0') return fallback;
    if (!(value > 0.0)) return fallback;
    // 界面缩放必须是有限正数且不超过 4.0，否则按无效值回落到默认。
    constexpr double kMaxUiScale = 4.0;
    if (!std::isfinite(value) || value > kMaxUiScale) return fallback;
    return value;
}

bool save_ui_scale(double scale) {
    if (!(scale > 0.0)) return false;
    // 十进制、最多 4 位小数、去掉尾随 0（`1.1` 而不是 `1.1000`）—— 只影响可读性
    std::string text = std::to_string(scale);
    const size_t dot = text.find('.');
    if (dot != std::string::npos) {
        while (!text.empty() && text.back() == '0') text.pop_back();
        if (!text.empty() && text.back() == '.') text.pop_back();
    }
    if (text.empty()) text = "1";
    return save_user_value(kPrefSection, kPrefScaleKey, text);
}

std::string to_windows_newlines(const std::string& text) {
    std::string out;
    out.reserve(text.size() + text.size() / 16 + 8);
    for (char c : text) {
        if (c == '\n') out.push_back('\r');
        out.push_back(c);
    }
    return out;
}

}  // namespace xrkit::core
