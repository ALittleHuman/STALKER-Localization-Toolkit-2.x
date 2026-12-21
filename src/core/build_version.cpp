// xrkit::core —— 构建版本与构建史的实现（口径见 build_version.h）。
#include "xrkit/core/build_version.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "xrkit/core/atomic_write.h"
#include "xrkit/core/path.h"

namespace xrkit::core {
namespace {

namespace stdfs = std::filesystem;

// ── 极简 JSON（只覆盖 version.json 的形状：对象 / 数组 / 字符串 / 整数）──────
// 不引第三方：这个文件是我们自己写的，schema 也由我们定；用一个够用的子集解析器
// 比拉一个大依赖更可控，也满足"core 不许 include Qt/重依赖"。
struct JVal {
    enum class Kind { Null, Int, Str, Arr, Obj } kind = Kind::Null;
    long long num = 0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;  // 保序

    const JVal* find(const std::string& key) const {
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
};

class JParser {
public:
    explicit JParser(const std::string& text) : s_(text) {}
    int depth_ = 0;   // 当前递归深度，value() 中检查上限

    bool parse(JVal& out, std::string& err) {
        skip_ws();
        if (!value(out, err)) return false;
        skip_ws();
        // JSON 结束后只允许空白；其它尾随内容一律报错并给出偏移。
        if (i_ != s_.size()) {
            err = "JSON 尾部有尾随内容（偏移 " + std::to_string(i_) + "，长度 " +
                  std::to_string(s_.size()) + "）：「" + s_.substr(i_, 24) + "」";
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t i_ = 0;

    void skip_ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' ||
                                  s_[i_] == '\n')) {
            ++i_;
        }
    }
    bool lit(const char* word) {
        const size_t n = std::char_traits<char>::length(word);
        if (s_.compare(i_, n, word) != 0) return false;
        i_ += n;
        return true;
    }
    bool str(std::string& out, std::string& err) {
        if (i_ >= s_.size() || s_[i_] != '"') {
            err = "JSON：期望字符串";
            return false;
        }
        ++i_;
        out.clear();
        while (i_ < s_.size() && s_[i_] != '"') {
            if (s_[i_] == '\\' && i_ + 1 < s_.size()) {
                ++i_;
                const char esc = s_[i_++];
                switch (esc) {
                    case 'n': out.push_back('\n'); break;
                    case 't': out.push_back('\t'); break;
                    case 'r': out.push_back('\r'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'u': {
                        // 只处理 BMP 的 \uXXXX ⇒ UTF-8（我们写出来的都是 ASCII，够用）
                        if (i_ + 4 > s_.size()) {
                            err = "JSON：\\u 转义不完整";
                            return false;
                        }
                        unsigned cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char c = s_[i_ + static_cast<size_t>(k)];
                            cp <<= 4;
                            if (c >= '0' && c <= '9') cp |= static_cast<unsigned>(c - '0');
                            else if (c >= 'a' && c <= 'f') cp |= static_cast<unsigned>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') cp |= static_cast<unsigned>(c - 'A' + 10);
                            else { err = "JSON：\\u 里有非法十六进制"; return false; }
                        }
                        i_ += 4;
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(s_[i_++]);
            }
        }
        if (i_ >= s_.size()) {
            err = "JSON：字符串没有收尾引号";
            return false;
        }
        ++i_;  // 收尾引号
        return true;
    }
    bool value(JVal& out, std::string& err) {
        skip_ws();
        if (i_ >= s_.size()) {
            err = "JSON：意外结束";
            return false;
        }
        // 限制 JSON 递归深度，避免深层嵌套耗尽线程栈；超限时返回错误。
        constexpr int kMaxJsonDepth = 64;
        if (++depth_ > kMaxJsonDepth) {
            --depth_;
            err = "JSON：嵌套层数超过上限 " + std::to_string(kMaxJsonDepth) +
                  "（拒绝深层嵌套，避免递归打穿线程栈）";
            return false;
        }
        struct DepthGuard {
            int* d;
            ~DepthGuard() { --*d; }
        } depth_guard{&depth_};
        const char c = s_[i_];
        if (c == '{') {
            ++i_;
            out.kind = JVal::Kind::Obj;
            skip_ws();
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            while (true) {
                skip_ws();
                std::string key;
                if (!str(key, err)) return false;
                skip_ws();
                if (i_ >= s_.size() || s_[i_] != ':') {
                    err = "JSON：对象里缺冒号";
                    return false;
                }
                ++i_;
                JVal v;
                if (!value(v, err)) return false;
                out.obj.emplace_back(std::move(key), std::move(v));
                skip_ws();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
                err = "JSON：对象里缺 , 或 }";
                return false;
            }
        }
        if (c == '[') {
            ++i_;
            out.kind = JVal::Kind::Arr;
            skip_ws();
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            while (true) {
                JVal v;
                if (!value(v, err)) return false;
                out.arr.push_back(std::move(v));
                skip_ws();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
                err = "JSON：数组里缺 , 或 ]";
                return false;
            }
        }
        if (c == '"') {
            out.kind = JVal::Kind::Str;
            return str(out.str, err);
        }
        if (lit("true")) { out.kind = JVal::Kind::Int; out.num = 1; return true; }
        if (lit("false")) { out.kind = JVal::Kind::Int; out.num = 0; return true; }
        if (lit("null")) { out.kind = JVal::Kind::Null; return true; }
        // 数字（只支持整数：我们的 schema 里没有小数）
        size_t j = i_;
        if (j < s_.size() && (s_[j] == '-' || s_[j] == '+')) ++j;
        const size_t digits_begin = j;
        while (j < s_.size() && std::isdigit(static_cast<unsigned char>(s_[j]))) ++j;
        if (j == digits_begin) {
            err = "JSON：无法识别的记号";
            return false;
        }
        out.kind = JVal::Kind::Int;
        // 整数超出 long long 时视为解析失败并返回错误，不抛出异常。
        try {
            out.num = std::stoll(s_.substr(i_, j - i_));
        } catch (const std::exception&) {
            err = "JSON：整数超出可表示范围";
            return false;
        }
        i_ = j;
        return true;
    }
};

std::string esc(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (const char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

bool read_text(const std::string& path, std::string& out, std::string& error) {
    std::ifstream f(path_from_utf8(path), std::ios::binary);
    if (!f) {
        error = "打不开 " + path;
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool write_text(const std::string& path, const std::string& text, std::string& error) {
    // 使用原子写保存构建历史，避免中途中断留下半截 JSON。
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    return core::write_file_atomic(path, bytes, /*atomic=*/true, error, core::WriteVerify::Streamed);
}

}  // namespace

std::vector<std::string> VersionStore::versions() const {
    std::vector<std::string> out;
    out.reserve(tree.size());
    for (const auto& kv : tree) out.push_back(kv.first);
    return out;
}

std::vector<std::string> VersionStore::prereleases(const std::string& version) const {
    std::vector<std::string> out{"ALPHA", "BETA", "RC"};  // 标准三档先给出来
    const auto it = tree.find(version);
    if (it != tree.end()) {
        for (const auto& kv : it->second) {
            if (std::find(out.begin(), out.end(), kv.first) == out.end()) out.push_back(kv.first);
        }
    }
    return out;
}

int VersionStore::next_index(const std::string& version, const std::string& prerelease) const {
    const auto v = tree.find(version);
    if (v == tree.end()) return 1;
    const auto m = v->second.find(prerelease);
    if (m == v->second.end() || m->second.empty()) return 1;
    int max_index = 0;
    for (const auto& kv : m->second) max_index = std::max(max_index, kv.first);
    return max_index + 1;
}

void VersionStore::append(const std::string& version, const std::string& prerelease, int index,
                          const BuildRecord& record) {
    tree[version][prerelease][index] = record;
}

std::string VersionStore::full_version() const {
    std::string out = current_version;
    if (!current_prerelease.empty()) {
        out += " " + current_prerelease;
        if (current_index > 0) out += "." + std::to_string(current_index);
    }
    return out;
}

std::string version_backup_path(const std::string& path) { return path + ".bak"; }

bool load_version_store(const std::string& path, VersionStore& out, std::string& error) {
    std::string text;
    if (!read_text(path, text, error)) return false;
    // 读取时去除 UTF-8 BOM，避免解析器在位置 0 报错。
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    JVal root;
    JParser parser(text);
    if (!parser.parse(root, error)) return false;
    if (root.kind != JVal::Kind::Obj) {
        error = "version.json 顶层必须是对象";
        return false;
    }
    out = VersionStore{};
    if (const JVal* bc = root.find("build_counter"); bc != nullptr && bc->kind == JVal::Kind::Int) {
        out.build_counter = static_cast<int>(bc->num);
    }
    if (const JVal* cur = root.find("current"); cur != nullptr && cur->kind == JVal::Kind::Obj) {
        if (const JVal* v = cur->find("version"); v != nullptr) out.current_version = v->str;
        if (const JVal* p = cur->find("prerelease"); p != nullptr) out.current_prerelease = p->str;
        if (const JVal* i = cur->find("index"); i != nullptr && i->kind == JVal::Kind::Int) {
            out.current_index = static_cast<int>(i->num);
        }
    }
    const JVal* tree = root.find("tree");
    if (tree != nullptr && tree->kind == JVal::Kind::Obj) {
        for (const auto& vkv : tree->obj) {
            if (vkv.second.kind != JVal::Kind::Obj) continue;
            for (const auto& mkv : vkv.second.obj) {
                if (mkv.second.kind != JVal::Kind::Obj) continue;
                for (const auto& ikv : mkv.second.obj) {
                    int index = 0;
                    try {
                        index = std::stoi(ikv.first);
                    } catch (...) {
                        continue;  // 非数字键⇒跳过（不是我们的 schema）
                    }
                    BuildRecord rec;
                    if (ikv.second.kind == JVal::Kind::Obj) {
                        if (const JVal* b = ikv.second.find("built"); b != nullptr) rec.built = b->str;
                        if (const JVal* c = ikv.second.find("commit"); c != nullptr) {
                            rec.commit = c->str;
                        }
                        if (const JVal* a = ikv.second.find("artifacts");
                            a != nullptr && a->kind == JVal::Kind::Arr) {
                            for (const JVal& item : a->arr) rec.artifacts.push_back(item.str);
                        }
                    }
                    out.tree[vkv.first][mkv.first][index] = rec;
                }
            }
        }
    }
    return true;
}

bool save_version_store(const std::string& path, const VersionStore& store, std::string& error) {
    std::ostringstream o;
    o << "{\n  \"current\": { \"version\": \"" << esc(store.current_version)
      << "\", \"prerelease\": \"" << esc(store.current_prerelease)
      << "\", \"index\": " << store.current_index << " },\n  \"build_counter\": "
      << store.build_counter << ",\n  \"tree\": {";
    bool first_v = true;
    for (const auto& vkv : store.tree) {
        o << (first_v ? "\n" : ",\n") << "    \"" << esc(vkv.first) << "\": {";
        first_v = false;
        bool first_m = true;
        for (const auto& mkv : vkv.second) {
            o << (first_m ? "\n" : ",\n") << "      \"" << esc(mkv.first) << "\": {";
            first_m = false;
            bool first_i = true;
            for (const auto& ikv : mkv.second) {
                o << (first_i ? "\n" : ",\n") << "        \"" << ikv.first << "\": { \"built\": \""
                  << esc(ikv.second.built) << "\", \"commit\": \"" << esc(ikv.second.commit)
                  << "\", \"artifacts\": [";
                for (size_t k = 0; k < ikv.second.artifacts.size(); ++k) {
                    o << (k == 0 ? "" : ", ") << "\"" << esc(ikv.second.artifacts[k]) << "\"";
                }
                o << "] }";
                first_i = false;
            }
            o << "\n      }";
        }
        o << "\n    }";
    }
    o << (store.tree.empty() ? "}\n}\n" : "\n  }\n}\n");
    return write_text(path, o.str(), error);
}

bool backup_version_store(const std::string& path, const std::string& backup_path,
                          std::string& error) {
    if (!stdfs::exists(path_from_utf8(path))) {
        error = "备份失败：源文件不存在 " + path;
        return false;
    }
    std::string text;
    if (!read_text(path, text, error)) return false;
    return write_text(backup_path, text, error);
}

bool restore_version_store(const std::string& backup_path, const std::string& path,
                           std::string& error) {
    std::string text;
    if (!read_text(backup_path, text, error)) return false;
    return write_text(path, text, error);
}

// 将版本号和构建序号写回 version.h。

namespace {

// 这些行是**唯一的**写回点（形态变了必须在这里改，且 `--check` 会红）。
constexpr const char* kMajorLine = "inline constexpr int kVersionMajor = ";
constexpr const char* kMinorLine = "inline constexpr int kVersionMinor = ";
constexpr const char* kPatchLine = "inline constexpr int kVersionPatch = ";
constexpr const char* kChannelLine = "inline constexpr const char* kChannel = ";
constexpr const char* kBuildNumberLine = "inline constexpr int kBuildNumber = ";

bool replace_value_line(std::string& text, const std::string& prefix, const std::string& value,
                        std::string& error) {
    const size_t at = text.find(prefix);
    if (at == std::string::npos) {
        error = std::string("version.h 里找不到这一行：") + prefix;
        return false;
    }
    const size_t end = text.find(';', at);
    if (end == std::string::npos) {
        error = std::string("version.h 里那一行没有分号：") + prefix;
        return false;
    }
    text.replace(at, end - at, prefix + value);
    return true;
}

}  // namespace

bool load_version_header(const std::string& path, std::string& prerelease, int& build_count,
                         std::string& error) {
    prerelease.clear();
    build_count = -1;
    std::string text;
    if (!read_text(path, text, error)) return false;

    const size_t p = text.find(kChannelLine);
    if (p == std::string::npos) {
        error = "version.h 里找不到 kChannel 赋值行";
        return false;
    }
    const size_t pq = text.find('"', p);
    const size_t pq2 = (pq == std::string::npos) ? std::string::npos : text.find('"', pq + 1);
    if (pq == std::string::npos || pq2 == std::string::npos) {
        error = "version.h 里 kChannel 的值不是引号字符串";
        return false;
    }
    prerelease = text.substr(pq + 1, pq2 - pq - 1);

    const size_t b = text.find(kBuildNumberLine);
    if (b == std::string::npos) {
        error = "version.h 里找不到 kBuildNumber 赋值行";
        return false;
    }
    const size_t bs = text.find(';', b);
    if (bs == std::string::npos) {
        error = "version.h 里 kBuildNumber 那一行没有分号";
        return false;
    }
    const std::string digits =
        text.substr(b + std::strlen(kBuildNumberLine), bs - (b + std::strlen(kBuildNumberLine)));
    try {
        size_t used = 0;
        build_count = std::stoi(digits, &used);
        if (used != digits.size()) {
            error = "version.h 里 kBuildNumber 不是纯整数：" + digits;
            return false;
        }
    } catch (const std::exception&) {
        // 解析失败转为错误返回，不抛出异常。
        error = "version.h 里 kBuildNumber 解析失败（不是整数）：" + digits;
        return false;
    }
    return true;
}

bool save_version_header(const std::string& path, const std::string& version,
                         const std::string& prerelease, int build_count, std::string& error) {
    error.clear();
    // ① 先把"要写的东西"算出来（值必须合法：序号 ≥ 0；标记串不许带引号/分号）：
    if (build_count < 0) {
        error = "序号不能为负：" + std::to_string(build_count);
        return false;
    }
    int major = 0;
    int minor = 0;
    int patch = 0;
    char tail = 0;
    if (std::sscanf(version.c_str(), "%d.%d.%d%c", &major, &minor, &patch, &tail) != 3 ||
        major < 0 || minor < 0 || patch < 0) {
        error = "版本号格式应为 x.y.z：" + version;
        return false;
    }
    for (char c : prerelease) {
        if (c == '"' || c == ';' || c == '\n' || c == '\r') {
            error = "标记串里有非法字符（引号/分号/换行）：" + prerelease;
            return false;
        }
    }
    // ② 读原文（保留其余字节原样）→ 只改版本号、通道与构建号：
    std::string text;
    if (!read_text(path, text, error)) return false;
    const std::string before = text;
    if (!replace_value_line(text, kMajorLine, std::to_string(major), error)) return false;
    if (!replace_value_line(text, kMinorLine, std::to_string(minor), error)) return false;
    if (!replace_value_line(text, kPatchLine, std::to_string(patch), error)) return false;
    if (!replace_value_line(text, kChannelLine, "\"" + prerelease + "\"", error)) return false;
    if (!replace_value_line(text, kBuildNumberLine, std::to_string(build_count), error)) return false;
    if (text == before) {
        // 写入值已经一致时视为成功，而不是错误；写后仍执行读回校验。
        std::string got_prerelease;
        int got_index = -1;
        if (!load_version_header(path, got_prerelease, got_index, error)) return false;
        if (got_prerelease != prerelease || got_index != build_count) {
            error = "version.h 已是目标值但读回不一致 —— " + path;
            return false;
        }
        return true;
    }
    // ③ **原子写**（同目录 .part → rename；半写的 version.h 会编出坏版本串）：
    const std::vector<uint8_t> bytes(text.begin(), text.end());
    if (!write_file_atomic(path, bytes, /*atomic=*/true, error)) return false;
    // ④ 写后**读回校验**（不是"我以为我写了"）：
    std::string got_prerelease;
    int got_count = -1;
    std::string check_error;
    if (!load_version_header(path, got_prerelease, got_count, check_error)) {
        error = "写回后读不回来：" + check_error;
        return false;
    }
    if (got_prerelease != prerelease || got_count != build_count) {
        error = "写回后读回的值不一致（期望 " + prerelease + "/" + std::to_string(build_count) +
                "，实测 " + got_prerelease + "/" + std::to_string(got_count) + "）";
        return false;
    }
    return true;
}

bool last_release(const VersionStore& store, std::string& version, std::string& prerelease,
                  int& index, std::string& error) {
    version.clear();
    prerelease.clear();
    index = 0;
    error.clear();
    // F-003：不能只按 index 取最大。序号在每个 version/prerelease 内单独递增，
    // 新版本从 1 开始；全局最大 index 可能属于先前版本。先比语义版本，再比预发布档位，
    // 同一档位才比 index。
    const auto version_key = [](const std::string& text) {
        std::array<int, 3> key{0, 0, 0};
        size_t pos = 0;
        for (int i = 0; i < 3; ++i) {
            size_t end = text.find('.', pos);
            const std::string part = text.substr(pos, end == std::string::npos ? end : end - pos);
            try {
                key[static_cast<size_t>(i)] = std::stoi(part);
            } catch (...) {
                key[static_cast<size_t>(i)] = 0;
            }
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        return key;
    };
    const auto marker_rank = [](const std::string& text) {
        if (text == "ALPHA") return 0;
        if (text == "BETA") return 1;
        if (text == "RC") return 2;
        if (text.empty()) return 3;
        return 2;
    };
    std::array<int, 3> best_version{0, 0, 0};
    int best_rank = -1;
    bool found = false;
    for (const auto& per_version : store.tree) {
        const auto key = version_key(per_version.first);
        for (const auto& per_marker : per_version.second) {
            const int rank = marker_rank(per_marker.first);
            for (const auto& per_index : per_marker.second) {
                bool better = !found || key > best_version;
                if (!better && key == best_version) {
                    better = rank > best_rank ||
                             (rank == best_rank && per_index.first > index);
                }
                if (better) {
                    found = true;
                    best_version = key;
                    best_rank = rank;
                    index = per_index.first;
                    version = per_version.first;
                    prerelease = per_marker.first;
                }
            }
        }
    }
    if (index <= 0) {
        error = "version.json 的 tree 里还没有任何成功发包的记录";
        return false;
    }
    return true;
}

std::string release_version_string(const std::string& version, const std::string& prerelease,
                                  int index) {
    if (prerelease.empty()) return version;
    if (index <= 0) return version + " " + prerelease;
    return version + " " + prerelease + "." + std::to_string(index);
}

}  // namespace xrkit::core
