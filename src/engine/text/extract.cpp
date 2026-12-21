#include "xrkit/engine/text/extract.h"
#include "xrkit/engine/text/case_fold.h"   // Unicode 小写折叠

#include "xrkit/core/log.h"
#include "xrkit/core/io.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/fs/overlay.h"   // fs::collect_tree 统一遍历
#include "xrkit/engine/text/encoding.h"

// PCRE2 需要在包含头文件前定义代码单元宽度。
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
// 小写折叠使用 CPython 导出的表，不需要 Windows API 或平台宏。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace xrkit::engine::text {
namespace {

// ── PCRE2 薄封装 ─────────────────────────────────────────────────────
class Regex {
public:
    Regex() = default;
    ~Regex() {
        if (code_ != nullptr) pcre2_code_free_8(code_);
    }
    Regex(const Regex&) = delete;
    Regex& operator=(const Regex&) = delete;

    bool compile(const char* pattern, uint32_t extra, std::string& err) {
        int errcode = 0;
        PCRE2_SIZE erroffset = 0;
        // PCRE2_UTF|PCRE2_UCP 对齐 Python re 的 Unicode 语义（\s 等）
        code_ = pcre2_compile_8(reinterpret_cast<PCRE2_SPTR>(pattern), PCRE2_ZERO_TERMINATED,
                                PCRE2_UTF | PCRE2_UCP | extra, &errcode, &erroffset, nullptr);
        if (code_ == nullptr) {
            PCRE2_UCHAR buf[256] = {};
            pcre2_get_error_message_8(errcode, buf, sizeof(buf));
            err = std::string("正则编译失败：") + reinterpret_cast<const char*>(buf) +
                  "（模式 " + pattern + "）";
            return false;
        }
        return true;
    }

    bool search(const std::string& subject) const {
        pcre2_match_data* md = pcre2_match_data_create_from_pattern_8(code_, nullptr);
        const int rc = pcre2_match_8(code_, reinterpret_cast<PCRE2_SPTR>(subject.data()),
                                     subject.size(), 0, 0, md, nullptr);
        pcre2_match_data_free_8(md);
        return rc >= 0;
    }

    // 取第 1 组（没有分组时取整段）的全部匹配，按出现顺序
    std::vector<std::string> findall(const std::string& subject, size_t group = 1) const {
        std::vector<std::string> out;
        pcre2_match_data* md = pcre2_match_data_create_from_pattern_8(code_, nullptr);
        PCRE2_SIZE offset = 0;
        while (offset <= subject.size()) {
            const int rc = pcre2_match_8(code_, reinterpret_cast<PCRE2_SPTR>(subject.data()),
                                         subject.size(), offset, 0, md, nullptr);
            if (rc < 0) break;
            PCRE2_SIZE* ov = pcre2_get_ovector_pointer_8(md);
            const size_t idx = (rc > static_cast<int>(group)) ? group : 0;
            if (ov[2 * idx] != PCRE2_UNSET) {
                out.emplace_back(subject, ov[2 * idx], ov[2 * idx + 1] - ov[2 * idx]);
            }
            offset = (ov[1] > offset) ? ov[1] : offset + 1;
        }
        pcre2_match_data_free_8(md);
        return out;
    }

    std::vector<std::pair<size_t, size_t>> findall_spans(const std::string& subject,
                                                         size_t group = 1) const {
        std::vector<std::pair<size_t, size_t>> out;
        pcre2_match_data* md = pcre2_match_data_create_from_pattern_8(code_, nullptr);
        PCRE2_SIZE offset = 0;
        while (offset <= subject.size()) {
            const int rc = pcre2_match_8(code_, reinterpret_cast<PCRE2_SPTR>(subject.data()),
                                         subject.size(), offset, 0, md, nullptr);
            if (rc < 0) break;
            PCRE2_SIZE* ov = pcre2_get_ovector_pointer_8(md);
            const size_t idx = (rc > static_cast<int>(group)) ? group : 0;
            if (ov[2 * idx] != PCRE2_UNSET) {
                out.emplace_back(static_cast<size_t>(ov[2 * idx]),
                                 static_cast<size_t>(ov[2 * idx + 1]));
            }
            offset = (ov[1] > offset) ? ov[1] : offset + 1;
        }
        pcre2_match_data_free_8(md);
        return out;
    }

    // Python `re.sub(pattern, literal, subject)` 的等价（替换串是纯字面量时）
    std::string sub_literal(const std::string& subject, const std::string& replacement) const {
        std::string out;
        pcre2_match_data* md = pcre2_match_data_create_from_pattern_8(code_, nullptr);
        PCRE2_SIZE offset = 0;
        PCRE2_SIZE copied = 0;
        while (offset <= subject.size()) {
            const int rc = pcre2_match_8(code_, reinterpret_cast<PCRE2_SPTR>(subject.data()),
                                         subject.size(), offset, 0, md, nullptr);
            if (rc < 0) break;
            PCRE2_SIZE* ov = pcre2_get_ovector_pointer_8(md);
            out.append(subject, copied, ov[0] - copied);
            out += replacement;
            copied = ov[1];
            offset = (ov[1] > offset) ? ov[1] : offset + 1;
        }
        out.append(subject, copied, subject.size() - copied);
        pcre2_match_data_free_8(md);
        return out;
    }

private:
    pcre2_code* code_ = nullptr;
};

const Regex& re_config_tag() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // 配置标签中的 text、bio、title 或 name 内容。
        x->compile("<(?:text|bio|title|name)(?:| [ \\S]*?[^/]) *?>([^<>]*?)"
                   "</(?:text|bio|title|name)>",
                   0, err);
        return x;
    }();
    return r;
}

const Regex& re_config_attr() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // hint 或 name 属性值。
        x->compile("(?:hint|name)\\s*=\\s*((?:\"[^\"]*\")|(?:'[^']*'))", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_script_permit() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // Message、Text（排除 Texture）和 News 标记。
        x->compile("([Mm]essage|[Tt]ext(?!ure)|(?<![a-z])[Nn]ews(?![a-z]))", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_script_sensitive() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // 脚本敏感调用标记：exec、write、load、script、call、set 等。
        x->compile("(exec|write|parse_names|load|(?<!de)script(?!ion)|call|set(?![Tt]ext)|"
                   "open|sound|effect|abort|print|console|cmd|return)",
                   0, err);
        return x;
    }();
    return r;
}

const Regex& re_match_sensitive() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("(\"[\\s]*return)", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_looks_like_script_1() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile(":\\d", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_looks_like_script_2() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("load\\s+~+", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_looks_like_script_3() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("[A-Za-z_][A-Za-z0-9_]*\\.[A-Za-z_][A-Za-z0-9_]*\\s*\\(", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_self_output() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("_(?:gameplay|scripts)_texts\\.xml$", PCRE2_CASELESS, err);
        return x;
    }();
    return r;
}

const Regex& re_entity_amp() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("&[\\s]+amp;", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_entity_lt() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("&[\\s]+lt;", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_entity_bare() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("&(?!ensp;|emsp;|nbsp;|lt;|gt;|amp;|quot;|copy;|reg;|trade;|times;|divide;)",
                   0, err);
        return x;
    }();
    return r;
}

const Regex& re_xml_comment() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("<!--[\\s\\S]*?-->", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_xml_decl() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        x->compile("<\\?[^>]+\\?>", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_tag_start() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // XML 名称起始字符范围。
        x->compile("<(?![A-Z_a-z\\x{00C0}-\\x{00D6}\\x{00D8}-\\x{00F6}\\x{00F8}-\\x{02FF}"
                   "\\x{0370}-\\x{037D}\\x{037F}-\\x{1FFF}\\x{200C}-\\x{200D}"
                   "\\x{2070}-\\x{218F}\\x{2C00}-\\x{2FEF}\\x{3001}-\\x{D7FF}"
                   "\\x{F900}-\\x{FDCF}\\x{FDF0}-\\x{FFFD}/])",
                   0, err);
        return x;
    }();
    return r;
}

// ── 码位级小工具（与 Python str 语义对齐）─────────────────────────────
bool is_rus_letter(uint32_t cp) {
    return (cp >= 0x0410 && cp <= 0x044F) || cp == 0x0401 || cp == 0x0451;
}

bool is_ascii_letter(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
}

// 判断自然语言字母：拉丁、西里尔、CJK、假名、谚文和希腊字母都算正文。
bool is_text_letter(uint32_t cp) {
    return is_rus_letter(cp) || is_ascii_letter(cp) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||    // CJK 统一表意
           (cp >= 0x3400 && cp <= 0x4DBF) ||    // CJK 扩展 A
           (cp >= 0xF900 && cp <= 0xFAFF) ||    // CJK 兼容
           (cp >= 0x3040 && cp <= 0x30FF) ||    // 平假名 / 片假名
           (cp >= 0xAC00 && cp <= 0xD7AF) ||    // 谚文音节
           (cp >= 0x1100 && cp <= 0x11FF) ||    // 谚文字母
           (cp >= 0x0370 && cp <= 0x03FF) ||    // 希腊
           (cp >= 0x00C0 && cp <= 0x024F);      // 拉丁扩展
}

// 只有包含非 ASCII 自然语言字母时，才视为确定的正文，避免把 ASCII 标识符当成文本。
bool has_non_ascii_text_letter(const std::string& s) {
    size_t i = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < s.size()) {
        uint32_t cp = 0;
        if (!utf8_next(p, s.size(), i, cp)) return false;
        if (cp > 0x7F && is_text_letter(cp)) return true;
    }
    return false;
}

bool has_text_letter(const std::string& s) {
    size_t i = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < s.size()) {
        uint32_t cp = 0;
        if (!utf8_next(p, s.size(), i, cp)) return false;
        if (is_text_letter(cp)) return true;
    }
    return false;
}

bool has_rus_letter(const std::string& s) {
    size_t i = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < s.size()) {
        uint32_t cp = 0;
        if (!utf8_next(p, s.size(), i, cp)) return false;
        if (is_rus_letter(cp)) return true;
    }
    return false;
}

bool word_pattern_hit(const std::string& s) {
    size_t i = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < s.size()) {
        uint32_t cp = 0;
        if (!utf8_next(p, s.size(), i, cp)) return false;
        if (is_rus_letter(cp) || is_ascii_letter(cp)) return true;
    }
    return false;
}

// Python str.strip() 的空白集合（Unicode）
bool is_py_space(uint32_t cp) {
    switch (cp) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20:
        case 0x85: case 0xA0: case 0x1680:
            return true;
        default: break;
    }
    return (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
           cp == 0x205F || cp == 0x3000;
}

std::string py_strip(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    size_t i = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    while (i < s.size()) {
        const size_t before = i;
        uint32_t cp = 0;
        if (!utf8_next(p, s.size(), i, cp) || !is_py_space(cp)) {
            i = before;
            break;
        }
        begin = i;
    }
    // 从尾部剥：按码位往回找（UTF-8 连续字节 0b10xxxxxx 跳过）
    while (end > begin) {
        size_t k = end - 1;
        while (k > 0 && (static_cast<uint8_t>(s[k]) & 0xC0) == 0x80) --k;
        uint32_t cp = 0;
        size_t j = k;
        if (!utf8_next(reinterpret_cast<const uint8_t*>(s.data()), s.size(), j, cp)) break;
        if (!is_py_space(cp)) break;
        end = k;
    }
    return s.substr(begin, end - begin);
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string ascii_lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}


// 长文本按单个字段计量：按换行切分后逐段统计码位，只有单段超限才告警。
constexpr size_t kLongTextLimit = 1024;

// 按换行把文本切成「单个字段」（字面 `\n`/`\r\n` 与真实 CR/LF 都算分隔）。
std::vector<std::string> split_text_fields(const std::string& body) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < body.size();) {
        const char c = body[i];
        if (c == '\\' && i + 1 < body.size() && (body[i + 1] == 'n' || body[i + 1] == 'r')) {
            out.push_back(cur);
            cur.clear();
            const bool was_r = body[i + 1] == 'r';
            i += 2;
            if (was_r && i + 1 < body.size() && body[i] == '\\' && body[i + 1] == 'n') i += 2;
            continue;
        }
        if (c == '\r' || c == '\n') {
            out.push_back(cur);
            cur.clear();
            if (c == '\r' && i + 1 < body.size() && body[i + 1] == '\n') ++i;
            ++i;
            continue;
        }
        cur.push_back(c);
        ++i;
    }
    out.push_back(cur);
    return out;
}

// 取字段开头 max_cp 个码位做预览。
std::string field_head_preview(const std::string& seg, size_t max_cp = 40) {
    std::string out;
    size_t cp = 0;
    for (size_t i = 0; i < seg.size() && cp < max_cp;) {
        const unsigned char ch = static_cast<unsigned char>(seg[i]);
        size_t len = 1;
        if ((ch & 0xE0) == 0xC0) len = 2;
        else if ((ch & 0xF0) == 0xE0) len = 3;
        else if ((ch & 0xF8) == 0xF0) len = 4;
        if (i + len > seg.size()) len = 1;
        out.append(seg, i, len);
        i += len;
        ++cp;
    }
    return out;
}

// 候选判定：包含非 ASCII 正文时不是 id；ASCII 单 token 中带 _ 或没有空格时视为 id。
bool looks_like_id(const std::string& text) {
    if (has_non_ascii_text_letter(text)) return false;
    if (text.find('_') != std::string::npos) return true;
    if (text.empty()) return false;
    const char last = text.back();
    if (last == '.' || last == '!' || last == '?' || last == ',' || last == ';' ||
        last == ':') {
        return false;
    }
    for (const unsigned char c : text) {
        if (std::isspace(c)) return false;
        if (!std::isalnum(c) && c != '.' && c != '-' && c != '/' && c != '\\' && c != ':' &&
            c != '@') {
            return false;
        }
    }
    return true;
}

bool looks_like_placeholder_only(const std::string& text) {
    std::string rest;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '%') {
            ++i;
            while (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) ||
                                       text[i] == '.' || text[i] == '-' || text[i] == '+' ||
                                       text[i] == '#')) {
                ++i;
            }
            if (i < text.size() && text[i] == '$') ++i;
            while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) ++i;
            if (i < text.size()) {
                const unsigned char c = static_cast<unsigned char>(text[i]);
                if (std::isalpha(c) || c == '%') ++i;
            }
            continue;
        }
        if (text[i] == '{' || text[i] == '$') {
            const char close = text[i] == '{' ? '}' : '$';
            const size_t end = text.find(close, i + 1);
            if (end != std::string::npos) {
                i = end + 1;
                continue;
            }
        }
        if (text[i] == '\\' && i + 1 < text.size()) {
            i += 2;
            continue;
        }
        rest.push_back(text[i]);
        ++i;
    }
    return !has_text_letter(rest);
}

bool looks_like_script(const std::string& text) {
    if (has_non_ascii_text_letter(text)) return false;
    if (text.find('=') != std::string::npos || text.find('@') != std::string::npos) return true;
    return re_looks_like_script_1().search(text) || re_looks_like_script_2().search(text) ||
           re_looks_like_script_3().search(text);
}

std::vector<std::string> sorted_unique(std::vector<std::string> v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

// Lua 片段词法：先识别引号，再识别注释。
// 引号内的 -- 不是注释；注释内的引号不开启字符串。
// 支持 --[[ ]] / --[=[ ]=] 块注释和 [[ ]] / [=[ ]=] 长字符串。
// 块注释和长字符串可以跨行，普通引号字符串不跨行。
struct LuaScanState {
    enum class Kind { Code, LineComment, BlockComment, LongString };
    Kind kind = Kind::Code;
    int level = 0;   // 长括号的等号个数（`[[`=0，`[=[`=1，…）
};

struct LuaSpan {
    size_t begin = 0;   // 含起始引号
    size_t end = 0;     // 闭引号之后
};

struct LuaLineScan {
    std::string code;                   // 去注释、去字面量后的代码（供敏感词判定）
    std::vector<std::string> literals;  // 本行完整闭合的引号字面量（含引号）
    std::vector<LuaSpan> literal_spans; // 同上的**区间**（改写用：只在这段里替换）
    bool unterminated = false;          // 行尾仍在引号里（代码区不该出现；记账用）
};

// `i` 处若是 `[=*[`，返回等号数；否则 -1。
int long_bracket_open(const std::string& s, size_t i) {
    if (i >= s.size() || s[i] != '[') return -1;
    size_t k = i + 1;
    while (k < s.size() && s[k] == '=') ++k;
    if (k < s.size() && s[k] == '[') return static_cast<int>(k - i - 1);
    return -1;
}

// `s[i..]` 是否以 `]=*]` 收尾（等号数必须等于 level）；成立时把 i 移到末尾之后。
bool long_bracket_close(const std::string& s, size_t& i, int level) {
    if (i >= s.size() || s[i] != ']') return false;
    size_t k = i + 1;
    int eq = 0;
    while (k < s.size() && s[k] == '=') { ++eq; ++k; }
    if (eq != level || k >= s.size() || s[k] != ']') return false;
    i = k + 1;
    return true;
}

LuaLineScan scan_lua_line(const std::string& line, LuaScanState& st) {
    LuaLineScan out;
    out.code.reserve(line.size());
    size_t i = 0;
    while (i < line.size()) {
        switch (st.kind) {
            case LuaScanState::Kind::LineComment:
                i = line.size();          // 注释到行尾；**不解析引号**
                break;
            case LuaScanState::Kind::BlockComment: {
                // 在本行里**向前找**收尾 `]=*]`（不能只在当前位置判）
                bool closed = false;
                while (i < line.size()) {
                    if (long_bracket_close(line, i, st.level)) { closed = true; break; }
                    ++i;
                }
                if (closed) {
                    st.kind = LuaScanState::Kind::Code;
                    st.level = 0;
                }
                break;
            }
            case LuaScanState::Kind::LongString: {
                // 长字符串内容不进入代码区，也不作为字面量提取。
                bool closed = false;
                while (i < line.size()) {
                    if (long_bracket_close(line, i, st.level)) { closed = true; break; }
                    ++i;
                }
                if (closed) {
                    st.kind = LuaScanState::Kind::Code;
                    st.level = 0;
                }
                break;
            }
            case LuaScanState::Kind::Code: {
                const char c = line[i];
                // ① 注释：`--`（引号外才走到这里）
                if (c == '-' && i + 1 < line.size() && line[i + 1] == '-') {
                    size_t k = i + 2;
                    const int lv = long_bracket_open(line, k);
                    if (lv >= 0) {
                        st.kind = LuaScanState::Kind::BlockComment;
                        st.level = lv;
                        i = k + static_cast<size_t>(lv) + 2;
                    } else {
                        st.kind = LuaScanState::Kind::LineComment;
                        i = line.size();
                    }
                    break;
                }
                // ② 长字符串 `[[` / `[=[`
                if (c == '[') {
                    const int lv = long_bracket_open(line, i);
                    if (lv >= 0) {
                        st.kind = LuaScanState::Kind::LongString;
                        st.level = lv;
                        i += static_cast<size_t>(lv) + 2;
                        break;
                    }
                }
                // ③ 普通字符串：本行内必须闭合
                if (c == '"' || c == '\'') {
                    const char quote = c;
                    const size_t begin = i;
                    std::string literal(1, c);
                    ++i;
                    bool closed = false;
                    // 脚本字面量原样保留，反斜杠只用于跳过下一个字符。
                    bool is_escape = false;
                    while (i < line.size()) {
                        const char ch = line[i];
                        literal.push_back(ch);
                        ++i;
                        if (is_escape) {
                            is_escape = false;
                            continue;
                        }
                        if (ch == '\\') {
                            is_escape = true;
                            continue;
                        }
                        if (ch == quote) {
                            closed = true;
                            break;
                        }
                    }
                    if (!closed) {
                        out.unterminated = true;
                        out.code.append(line, begin, std::string::npos);
                        i = line.size();
                        break;
                    }
                    out.literals.push_back(literal);
                    out.literal_spans.push_back(LuaSpan{begin, i});
                    break;
                }
                out.code.push_back(c);
                ++i;
                break;
            }
        }
    }
    // 行注释只到本行末尾：状态必须还原，否则下一行会被整行当注释（本批实测踩过）
    if (st.kind == LuaScanState::Kind::LineComment) {
        st.kind = LuaScanState::Kind::Code;
    }
    return out;
}

// 把整段文本按行喂给词法，收集**每一行**的结果（行号与 `text` 的行对齐）。
std::vector<LuaLineScan> scan_lua_lines(const std::string& text) {
    std::vector<LuaLineScan> lines;
    LuaScanState st;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        lines.push_back(scan_lua_line(text.substr(pos, end - pos), st));
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
    }
    return lines;
}

// 只在引号字面量区间内替换整条字符串，注释、代码和长字符串保持不变。
std::string rewrite_literals_only(const std::string& text,
                                  const std::vector<std::pair<std::string, std::string>>& repls,
                                  std::vector<std::string>* ledger, const std::string& rel) {
    std::string out;
    out.reserve(text.size());
    LuaScanState st;
    size_t pos = 0;
    size_t line_no = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        const std::string line = text.substr(pos, end - pos);
        const LuaLineScan scan = scan_lua_line(line, st);
        ++line_no;

        size_t at = 0;
        for (const LuaSpan& span : scan.literal_spans) {
            out.append(line, at, span.begin - at);   // 字面量之前的代码/注释原样
            const std::string token = line.substr(span.begin, span.end - span.begin);
            const std::string* replacement = nullptr;
            for (const auto& [needle, value] : repls) {
                if (needle == token) {
                    replacement = &value;
                    break;
                }
            }
            if (replacement != nullptr) {
                out += *replacement;
            } else {
                out += token;
            }
            at = span.end;
        }
        out.append(line, at, std::string::npos);
        if (nl == std::string::npos) break;
        out.push_back('\n');
        pos = nl + 1;
    }
    if (ledger != nullptr && out.size() == text.size()) {
        // 长度相同不代表没改；这里不记台账，真正"没替换到"由调用方的计数体现
        (void)rel;
        (void)line_no;
    }
    return out;
}

// 脚本分支的候选文本提取。
std::vector<std::string> script_texts(const std::string& text) {
    std::vector<std::string> result;
    const std::vector<LuaLineScan> scanned = scan_lua_lines(text);
    size_t pos = 0;
    for (const LuaLineScan& scan : scanned) {
        if (pos > text.size()) break;
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        std::string line = text.substr(pos, end - pos);   // 原始行（替换敏感词用）
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;

        std::set<std::string> line_matches;
        for (const std::string& literal : scan.literals) {
            if (!re_match_sensitive().search(literal) && has_text_letter(literal)) {
                line_matches.insert(literal);
            }
        }

        std::vector<std::string> sorted_lm(line_matches.begin(), line_matches.end());
        // 按长度从长到短稳定排序，长度相同时保持集合顺序。
        std::stable_sort(sorted_lm.begin(), sorted_lm.end(),
                         [](const std::string& a, const std::string& b) {
                             return a.size() > b.size();
                         });

        std::string sac_line = line;
        for (const std::string& lm : sorted_lm) {
            // 使用原始字面量作为查找串，保留反斜杠。
            const std::string needle = lm;
            std::string replaced;
            size_t from = 0;
            while (true) {
                const size_t hit = sac_line.find(needle, from);
                if (hit == std::string::npos) {
                    replaced.append(sac_line, from, std::string::npos);
                    break;
                }
                replaced.append(sac_line, from, hit - from);
                from = hit + needle.size();
            }
            sac_line = replaced;
        }

        const std::string norm = ascii_lower(sac_line);
        if (re_script_permit().search(norm)) {
            std::vector<std::string> merged = sorted_lm;
            merged.insert(merged.end(), result.begin(), result.end());
            result = merged;
        } else if (!re_script_sensitive().search(norm)) {
            std::vector<std::string> merged = sorted_lm;
            merged.insert(merged.end(), result.begin(), result.end());
            result = merged;
        }
    }
    return sorted_unique(result);
}


struct XmlValueSpan {
    size_t begin = 0;
    size_t end = 0;
    std::string text;
    bool tag_body = false;
};

std::vector<XmlValueSpan> config_xml_spans(const std::string& text) {
    std::vector<XmlValueSpan> out;
    for (const auto& span : re_config_tag().findall_spans(text, 1)) {
        const std::string raw = text.substr(span.first, span.second - span.first);
        const std::string trimmed = py_strip(raw);
        if (trimmed.empty()) continue;
        const size_t off = raw.find(trimmed);
        if (off == std::string::npos) continue;
        out.push_back({span.first + off, span.first + off + trimmed.size(), trimmed, true});
    }
    for (const auto& span : re_config_attr().findall_spans(text, 1)) {
        if (span.second - span.first > 2) {
            out.push_back({span.first + 1, span.second - 1,
                           text.substr(span.first + 1, span.second - span.first - 2), false});
        }
    }
    return out;
}

std::string replace_xml_values(const std::string& xml, const std::vector<XmlValueSpan>& spans,
                               const std::map<std::string, std::string>& ids) {
    struct Hit {
        size_t begin;
        size_t end;
        const std::string* id;
    };
    std::vector<Hit> hits;
    for (const XmlValueSpan& span : spans) {
        const auto it = ids.find(span.text);
        if (it != ids.end()) hits.push_back({span.begin, span.end, &it->second});
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        return a.begin < b.begin;
    });
    std::string out;
    size_t copied = 0;
    for (const Hit& hit : hits) {
        if (hit.begin < copied) continue;
        out.append(xml, copied, hit.begin - copied);
        out += *hit.id;
        copied = hit.end;
    }
    out.append(xml, copied, xml.size() - copied);
    return out;
}

}  // namespace

// ── 公开接口 ─────────────────────────────────────────────────────────
std::vector<std::string> config_xml_candidates(const std::string& text) {
    std::vector<std::string> candidates;
    for (const XmlValueSpan& span : config_xml_spans(text)) candidates.push_back(span.text);
    return sorted_unique(candidates);
}

std::vector<std::string> script_candidates(const std::string& text) {
    return script_texts(text);
}

std::vector<std::string> ltx_candidates(const std::string& text) {
    std::vector<std::string> cands;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        std::string line = text.substr(pos, end - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;

        // 行内 ';' 之后是注释；再 strip
        const size_t semi = line.find(';');
        if (semi != std::string::npos) line = line.substr(0, semi);
        line = py_strip(line);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = ascii_lower(py_strip(line.substr(0, eq)));
        std::string val = py_strip(line.substr(eq + 1));
        if (val.empty()) continue;
        if (key.rfind("inv_name", 0) == 0 || key == "description") {
            // val.strip('"\'')
            size_t b = 0;
            size_t e = val.size();
            while (b < e && (val[b] == '"' || val[b] == '\'')) ++b;
            while (e > b && (val[e - 1] == '"' || val[e - 1] == '\'')) --e;
            cands.push_back(val.substr(b, e - b));
        } else if (key == "title" || key == "descr") {
            std::string plain;
            // re.sub(r"\{[^}]*\}", "", val)
            size_t k = 0;
            while (k < val.size()) {
                if (val[k] == '{') {
                    const size_t close = val.find('}', k);
                    if (close != std::string::npos) {
                        k = close + 1;
                        continue;
                    }
                }
                plain.push_back(val[k]);
                ++k;
            }
            size_t p = 0;
            while (p <= plain.size()) {
                const size_t comma = plain.find(',', p);
                const size_t e2 = (comma == std::string::npos) ? plain.size() : comma;
                std::string piece = py_strip(plain.substr(p, e2 - p));
                size_t b = 0;
                size_t e = piece.size();
                while (b < e && (piece[b] == '"' || piece[b] == '\'')) ++b;
                while (e > b && (piece[e - 1] == '"' || piece[e - 1] == '\'')) --e;
                piece = piece.substr(b, e - b);
                if (!piece.empty()) cands.push_back(piece);
                if (comma == std::string::npos) break;
                p = comma + 1;
            }
        }
    }
    return sorted_unique(cands);
}

std::string xml_root_name(const std::string& text) {
    // 只用于 gameplay 分支：根节点不是 string_table 的配置 XML（例如 <xml> 配置）
    // 不是文本表，不能 normalize 成 <string_table> 后当表处理/复制。
    std::string t = text;
    if (t.size() >= 3 && static_cast<unsigned char>(t[0]) == 0xEF &&
        static_cast<unsigned char>(t[1]) == 0xBB && static_cast<unsigned char>(t[2]) == 0xBF) {
        t.erase(0, 3);
    }
    size_t i = 0;
    while (i < t.size()) {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n')) ++i;
        if (t.compare(i, 2, "<?") == 0) {
            const size_t end = t.find("?>", i + 2);
            i = end == std::string::npos ? t.size() : end + 2;
            continue;
        }
        if (t.compare(i, 4, "<!--") == 0) {
            const size_t end = t.find("-->", i + 4);
            i = end == std::string::npos ? t.size() : end + 3;
            continue;
        }
        if (t.compare(i, 9, "<!DOCTYPE") == 0 || t.compare(i, 9, "<!doctype") == 0) {
            const size_t end = t.find('>', i + 9);
            i = end == std::string::npos ? t.size() : end + 1;
            continue;
        }
        if (i < t.size() && t[i] == '<') {
            ++i;
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) ++i;
            const size_t start = i;
            while (i < t.size() && t[i] != '>' && t[i] != '/' && t[i] != ' ' && t[i] != '\\t' &&
                   t[i] != '\\r' && t[i] != '\\n') ++i;
            return ascii_lower(t.substr(start, i - start));
        }
        break;
    }
    return {};
}

std::string normalize_xml_string(const std::string& text, bool need_fix_st, bool delete_header) {
    std::string s = text;
    if (need_fix_st) delete_header = true;
    if (s.find("</") != std::string::npos) {
        while (!s.empty() && s[0] != '<') s.erase(0, 1);
    }
    s = re_entity_amp().sub_literal(s, "&amp;");
    s = re_entity_lt().sub_literal(s, "&lt;");
    s = re_entity_bare().sub_literal(s, "&amp;");
    s = re_xml_comment().sub_literal(s, "");
    if (delete_header) s = re_xml_decl().sub_literal(s, "");
    s = re_tag_start().sub_literal(s, "&lt;");
    s = py_strip(s);
    if (s.rfind("&lt;?xml", 0) == 0) s = "<" + s.substr(4);
    if (need_fix_st) {
        if (s.rfind("<string_table>", 0) != 0) {
            s = "<string_table>" + s + "</string_table>";
        }
        // re.sub(r"</string_table>[\s\S]+", "</string_table>", s)：从**第一个**闭合标签起全砍
        const std::string close = "</string_table>";
        const size_t at = s.find(close);
        if (at != std::string::npos) s = s.substr(0, at + close.size());
    }
    return s;
}

namespace {

std::string escape_xml_content(const std::string& text) {
    std::string s;
    s.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '&') {
            s += "&amp;";
        } else if (c == '"') {
            s += "&quot;";
        } else if (c == '\'') {
            s += "&apos;";
        } else if (c == '<') {
            s += "&lt;";
        } else {
            s.push_back(c);
        }
    }
    s = py_strip(s);
    if (s.empty()) s = "\xC2\xA0";  // 空文本补 NBSP
    return s;
}

std::vector<std::string> split_text_at_length(const std::string& text, size_t n) {
    // 按码位切分，而不是按字节。
    std::vector<size_t> offsets;
    {
        size_t i = 0;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(text.data());
        while (i < text.size()) {
            offsets.push_back(i);
            uint32_t cp = 0;
            if (!utf8_next(p, text.size(), i, cp)) {
                offsets.push_back(text.size());
                break;
            }
        }
        offsets.push_back(text.size());
    }
    const size_t chars = offsets.size() - 1;
    if (chars == 0) return {std::string()};
    std::vector<std::string> out;
    const size_t full = chars / n;
    for (size_t k = 0; k < full; ++k) {
        out.push_back(text.substr(offsets[k * n], offsets[(k + 1) * n] - offsets[k * n]));
    }
    // 尾段始终追加，即使长度正好整除也会产生一个空尾段；产物需要保持这一格式。
    out.push_back(text.substr(offsets[full * n]));
    return out;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

// 转义脚本文本中的反斜杠、换行和引号。
std::string escape_literal_text(const std::string& text, char quote) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '"' && quote == '"') {
            out += "\\\"";
        } else if (c == '\'' && quote == '\'') {
            out += "\\'";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// 定位需要整体替换的 ltx 源片段（含引号）；找不到时返回 false。
bool ltx_source_literal(const std::string& text, const std::string& value, std::string& out) {
    for (char qc : {'"', '\''}) {
        const std::string needle = std::string(1, qc) + value + std::string(1, qc);
        if (text.find(needle) != std::string::npos) {
            out = needle;
            return true;
        }
    }
    const size_t idx = text.find(value);
    if (idx == std::string::npos) return false;
    const char before = (idx > 0) ? text[idx - 1] : '\0';
    const char after = (idx + value.size() < text.size()) ? text[idx + value.size()] : '\0';
    if (before == '\'' || before == '"' || after == '\'' || after == '"') return false;
    out = value;
    return true;
}

// Python str.replace 的全部替换
std::string replace_all(std::string subject, const std::string& needle,
                        const std::string& replacement) {
    if (needle.empty()) return subject;
    std::string out;
    size_t from = 0;
    while (true) {
        const size_t hit = subject.find(needle, from);
        if (hit == std::string::npos) {
            out.append(subject, from, std::string::npos);
            break;
        }
        out.append(subject, from, hit - from);
        out += replacement;
        from = hit + needle.size();
    }
    return out;
}

// 将 LF 转换为 CRLF，保持产物使用 Windows 换行。
std::string to_windows_newlines(const std::string& text) {
    std::string out;
    out.reserve(text.size() + text.size() / 16);
    for (char c : text) {
        if (c == '\n') {
            out += "\r\n";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool write_bytes(const std::string& path, const std::string& data, std::string& err) {
    const std::filesystem::path fs_path = core::path_from_utf8(path);
    std::error_code ec;
    std::filesystem::create_directories(fs_path.parent_path(), ec);
    std::ofstream out(fs_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "无法写文件：" + path;
        return false;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) {
        err = "写文件失败：" + path;
        return false;
    }
    return true;
}

std::string to_utf8(const std::filesystem::path& p) {
    return core::path_to_utf8(p);
}

struct Found {
    std::string rel;         // UTF-8，'/' 分隔（相对 root）
    std::string source_utf8; // 本机路径的 UTF-8 表示，来自 TreeItem::source_path
};

// 收集候选文件：遍历统一使用 fs::collect_tree，遍历错误必须上报并使整批失败。
// 结果按 Unicode 小写路径排序，长度相同时按原始字节序排序。
// 本函数只保留后缀白名单这一层筛选。
std::vector<Found> collect(const std::filesystem::path& root, const std::vector<std::string>& exts,
                           std::string* error = nullptr) {
    std::vector<Found> out;
    xrkit::engine::fs::WalkReport walk;
    const std::vector<xrkit::engine::fs::TreeItem> items =
        xrkit::engine::fs::collect_tree(to_utf8(root), &walk);
    if (!walk.errors.empty()) {
        // 台账里每条是"路径 | 原因" —— 直接把它当出错理由（含出错路径，排障时要的就是这个）
        if (error != nullptr) {
            *error = "目录遍历出错（拒绝边跑边猜：这一批不再继续）：" + walk.errors.front() +
                     "（共 " + std::to_string(walk.errors.size()) + " 条）";
        }
        return {};
    }
    for (const xrkit::engine::fs::TreeItem& item : items) {
        if (item.is_dir) continue;                       // 只处理文件
        const size_t dot = item.path.find_last_of('.');
        std::string ext = (dot == std::string::npos) ? std::string() : item.path.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(::tolower(c)); });
        bool wanted = false;
        for (const std::string& e : exts) {
            if (ext == e) {
                wanted = true;
                break;
            }
        }
        if (!wanted) continue;
        Found found;
        found.rel = item.path;          // 已经是相对 root、'/' 分隔
        // 文件条目总带有本机路径，直接保存，不再用 root/rel 重新拼接。
        found.source_utf8 = item.source_path;
        out.push_back(std::move(found));
    }
    // 按 Unicode 小写路径排序，确保候选顺序稳定；路径相同时按原始字节序排序。
    std::sort(out.begin(), out.end(), [](const Found& a, const Found& b) {
        const std::string la = path_lower(a.rel);
        const std::string lb = path_lower(b.rel);
        if (la != lb) return la < lb;
        return a.rel < b.rel;
    });
    return out;
}

bool path_has_segment(const std::string& rel, const std::string& segment_or_prefix,
                      bool prefix_match) {
    size_t pos = 0;
    while (pos <= rel.size()) {
        const size_t slash = rel.find('/', pos);
        const std::string seg =
            rel.substr(pos, (slash == std::string::npos ? rel.size() : slash) - pos);
        if (seg == segment_or_prefix) return true;
        if (prefix_match && seg.rfind(segment_or_prefix, 0) == 0) return true;
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return false;
}

// ltx 替换的两重保护：不修改注释，不替换更长标识符内部的子串。
// 被跳过的命中会记入台账，保持可追溯。

// 标识符字符包括 ASCII 字母数字、下划线和所有非 ASCII 字节。
// 只有前后都不是标识符字符时才允许替换。
bool looks_like_identifier_char(unsigned char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    if (c == '_') return true;
    if (c >= 0x80) return true;  // Latin-1 补充 + UTF-8 续字节（保守：一律算）
    return false;
}

// 判断位置是否位于 ltx 行注释中：同一行、位置之前出现过分号。
bool in_ltx_comment(const std::string& text, size_t pos) {
    if (pos > text.size()) return false;
    const size_t line_start = (pos == 0) ? std::string::npos : text.rfind('\n', pos - 1);
    const size_t from = (line_start == std::string::npos) ? 0 : line_start + 1;
    return text.find(';', from) < pos;
}

// 判断片段前后是否紧贴标识符字符。
bool touches_identifier(const std::string& text, size_t pos, size_t len) {
    const unsigned char before = (pos > 0) ? static_cast<unsigned char>(text[pos - 1]) : 0;
    const size_t after_i = pos + len;
    const unsigned char after =
        (after_i < text.size()) ? static_cast<unsigned char>(text[after_i]) : 0;
    return looks_like_identifier_char(before) || looks_like_identifier_char(after);
}

// 该次命中的行号（1 基），台账里给用户定位用。
size_t line_number_at(const std::string& text, size_t pos) {
    size_t line = 1;
    for (size_t i = 0; i < pos && i < text.size(); ++i) {
        if (text[i] == '\n') ++line;
    }
    return line;
}

// ltx 的保护性替换：跳过注释和更长标识符内部的命中。
// 行号基于替换前的原始文本计算，避免长度变化导致定位偏移。
std::string replace_all_protected(const std::string& subject, const std::string& needle,
                                  const std::string& replacement, bool quoted,
                                  const std::string& line_ref,
                                  std::vector<std::string>* ledger, const std::string& rel) {
    if (needle.empty()) return subject;
    std::string out;
    size_t from = 0;
    while (true) {
        const size_t hit = subject.find(needle, from);
        if (hit == std::string::npos) {
            out.append(subject, from, std::string::npos);
            break;
        }
        const char* why = nullptr;
        if (in_ltx_comment(subject, hit)) {
            why = "命中在注释里";
        } else if (!quoted && touches_identifier(subject, hit, needle.size())) {
            why = "命中在更长标识符内部";
        }
        if (why != nullptr) {
            if (ledger != nullptr) {
                ledger->push_back(rel + "：" + needle + " → 未替换（" + why + "，行 " +
                                  std::to_string(line_number_at(line_ref, hit)) + "）");
            }
            out.append(subject, from, hit - from + needle.size());  // 原样抄过去
        } else {
            out.append(subject, from, hit - from);
            out += replacement;
        }
        from = hit + needle.size();
    }
    return out;
}

}  // namespace

std::string generate_text_xml_body(
    const std::vector<std::pair<std::string, std::string>>& items) {
    std::vector<std::string> lines;
    lines.emplace_back("<?xml version=\"1.0\" encoding=\"utf-8\"?>");
    lines.emplace_back("<string_table>");
    for (const auto& kv : items) {
        const std::string safe_id = escape_xml_content(kv.first);
        const std::string safe_text =
            join(split_text_at_length(escape_xml_content(kv.second), 1000), "\n");
        lines.push_back("\t<string id=\"" + safe_id + "\">");
        lines.push_back("\t\t<text>" + safe_text + "</text>");
        lines.push_back("\t</string>");
    }
    lines.emplace_back("</string_table>");
    return join(lines, "\n") + "\n";
}

bool kind_from_dir_name(const std::string& source_dir, ExtractKind& out, std::string& err) {
    std::filesystem::path p = core::path_from_utf8(source_dir);
    std::string base = to_utf8(p.filename());
    if (base.empty()) base = to_utf8(p.parent_path().filename());
    const std::string lower = ascii_lower(base);
    if (lower == "gameplay" || lower == "ui") {
        out = ExtractKind::Gameplay;
        return true;
    }
    if (lower == "scripts" || lower == "script") {
        out = ExtractKind::Scripts;
        return true;
    }
    err = "请选择 scripts、gameplay 或 ui 文件夹本身（不要选它们的上层目录）";
    return false;
}

std::string validate_request(const ExtractRequest& request) {
    std::error_code ec;
    const std::filesystem::path source = core::path_from_utf8(request.source_dir);
    if (request.source_dir.empty() || !std::filesystem::is_directory(source, ec)) {
        return "源目录不存在（或不是目录）：" + request.source_dir;
    }
    if (request.target_dir.empty()) {
        return "请指定输出目录：改写后的源文件与文本 XML 都写入输出目录，"
               "源目录中的原文件不会被覆盖（原地覆盖后原文不可恢复，故不支持）";
    }
    ExtractKind kind = ExtractKind::Gameplay;
    std::string err;
    if (!kind_from_dir_name(request.source_dir, kind, err)) return err;

    // 拒绝输出目录是源目录的父目录，否则产物会覆盖源目录中的原文件。
    // 输出目录等于源目录时，产物落在其子目录中，允许执行。
    const std::filesystem::path target_sub =
        core::path_from_utf8(request.target_dir) / source.filename();
    if (core::path_equals(core::path_to_utf8(source), core::path_to_utf8(target_sub))) {
        return "输出目录会覆盖源目录中的原文件（且不可恢复），请另选输出目录";
    }
    return {};
}

// 读取提取用文本：XML 先尝试 UTF-8 和自身声明，失败后回退六编码链；
// 脚本和 ltx 直接走六编码链。
DecodeResult read_extract_text(const std::string& path) {
    // 整文件读取使用统一上限。
    std::string raw_text;
    std::string read_error;
    if (!core::read_file_capped(path, raw_text, read_error)) {
        DecodeResult res;
        res.error = read_error;
        return res;
    }
    const std::vector<uint8_t> raw(raw_text.begin(), raw_text.end());
    const size_t head_len = std::min<size_t>(raw.size(), 512);
    const std::string head(reinterpret_cast<const char*>(raw.data()), head_len);
    const size_t bom_skip =
        (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
    // 先尝试 UTF-8，失败后再按 XML 声明解码，避免正确 UTF-8 被误按单字节解码。
    {
        std::string utf8_text;
        std::string utf8_err;
        if (decode_strict("utf-8", raw.data() + bom_skip, raw.size() - bom_skip, utf8_text,
                          utf8_err)) {
            DecodeResult res;
            res.ok = true;
            res.text = std::move(utf8_text);
            res.encoding = "utf-8";
            res.chars = utf8_codepoint_count(res.text);
            normalize_newlines(res.text);
            return res;
        }
    }
    const size_t xml = head.find("<?xml");
    if (xml != std::string::npos) {
        const size_t enc = head.find("encoding", xml);
        if (enc != std::string::npos) {
            const size_t eq = head.find('=', enc);
            if (eq != std::string::npos) {
                size_t q = eq + 1;
                while (q < head.size() && (head[q] == ' ' || head[q] == '\t')) ++q;
                if (q < head.size() && (head[q] == '"' || head[q] == '\'')) {
                    const char quote = head[q++];
                    const size_t close = head.find(quote, q);
                    if (close != std::string::npos && close > q) {
                        const std::string declared = head.substr(q, close - q);
                        const size_t skip =
                            (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB &&
                             raw[2] == 0xBF)
                                ? 3
                                : 0;
                        std::string text;
                        std::string err;
                        if (decode_strict(declared, raw.data() + skip, raw.size() - skip, text,
                                          err)) {
                            DecodeResult res;
                            res.ok = true;
                            res.text = std::move(text);
                            res.encoding = declared;
                            res.chars = utf8_codepoint_count(res.text);
                            normalize_newlines(res.text);
                            return res;
                        }
                    }
                }
            }
        }
    }
    DecodeResult res = decode_text_chain(raw);
    if (res.ok) normalize_newlines(res.text);
    return res;
}

ExtractStats extract_dir(const std::string& source_dir, const std::string& target_dir,
                         const std::string& xml_out_dir, const ExtractOptions& options) {    ExtractStats st;
    const auto t0 = std::chrono::steady_clock::now();

    std::string err;
    if (!kind_from_dir_name(source_dir, st.kind, err)) {
        st.error = err;
        return st;
    }
    const bool gameplay = (st.kind == ExtractKind::Gameplay);
    const std::string type_dir = gameplay ? "gameplay" : "scripts";
    const std::string prefix = options.prefix.empty() ? kDefaultIdPrefix : options.prefix;
    const std::string id_prefix =
        options.id_prefix.empty()
            ? ("sgtat_" + prefix + "_" + (gameplay ? "gp" : "sc") + "_0")
            : options.id_prefix;

    const std::filesystem::path src = core::path_from_utf8(source_dir);
    const std::filesystem::path dst = core::path_from_utf8(target_dir);
    std::error_code ec;
    if (!std::filesystem::is_directory(src, ec)) {
        st.error = "源目录不存在：" + source_dir;
        return st;
    }

    // 入口自己也执行一次输入/输出守卫，且必须在任何 remove_all 或写盘之前。
    // 直接调用 validate_request，保证 GUI、CLI 和干跑使用同一套判定。
    // 输出目录等于源目录时允许，因为产物落在源目录的子目录中。
    {
        ExtractRequest request;
        request.source_dir = source_dir;
        request.target_dir = xml_out_dir;
        request.prefix = options.prefix;
        const std::string guard = validate_request(request);
        if (!guard.empty()) {
            st.error = guard;
            return st;
        }
    }

    if (options.clean) {
        // --clean 是破坏性操作，清理前记录落点。
        core::log(core::Level::Info, "文本提取 --clean：清理输出落点 " + to_utf8(dst) +
                                         "（及 " + xml_out_dir + "/" + prefix + "_" + type_dir +
                                         "_texts.xml）");
        std::filesystem::remove_all(dst, ec);
        // 直接把 path 交给 remove 的 path 重载，避免 CP_ACP 窄化。
        std::filesystem::remove(std::filesystem::path(core::path_from_utf8(xml_out_dir)) /
                                    (prefix + "_" + type_dir + "_texts.xml"),
                                ec);
    }

    // 遍历出错时使整次提取失败，并返回具体理由。
    std::string scan_error;
    const std::vector<Found> files =
        collect(src, gameplay ? std::vector<std::string>{".xml"}
                              : std::vector<std::string>{".script", ".ltx"},
                &scan_error);
    if (!scan_error.empty()) {
        st.ok = false;
        st.error = scan_error;
        return st;
    }
    std::vector<std::pair<std::string, std::string>> extracted;  // (id, 原文) 保序
    uint64_t counter = 0;

    uint64_t done_files = 0;
    const uint64_t total_files = files.size();
    for (const Found& f : files) {
        // 每处理一个文件更新一次进度。
        ++done_files;
        if (options.progress) options.progress(done_files, total_files);
        // 取消只在文件边界生效，已写出的文件保持完整。
        if (options.should_stop && options.should_stop()) {
            st.cancelled = true;
            break;
        }
        // 排除 translated_* 路径段；gameplay 还排除 text 目录和自身产物。
        if (path_has_segment(f.rel, "translated_", true)) continue;
        if (gameplay && (path_has_segment(f.rel, "text", false) ||
                         re_self_output().search(f.rel))) {
            continue;
        }

        // 非 ASCII 路径只转换一次，直接使用 source_utf8，不再往返转换。
        const std::string src_path = f.source_utf8;
        const DecodeResult dec = read_extract_text(src_path);
        if (!dec.ok) {
            st.skipped.push_back(f.rel + "：" + dec.error);
            continue;
        }

        std::vector<std::string> cands;
        std::vector<XmlValueSpan> xml_spans;
        std::set<std::string> text_table_tag_values;
        std::string out_text;
        bool text_table = false;
        if (gameplay) {
            text_table = (xml_root_name(dec.text) == "string_table");
            const std::string whole = normalize_xml_string(dec.text, false, false);
            xml_spans = config_xml_spans(whole);
            cands.reserve(xml_spans.size());
            for (const XmlValueSpan& span : xml_spans) {
                cands.push_back(span.text);
                if (text_table && span.tag_body) text_table_tag_values.insert(span.text);
            }
            cands = sorted_unique(cands);
            out_text = whole;
        } else {
            const bool file_is_ltx = ascii_lower(f.rel.substr(f.rel.find_last_of('.'))) == ".ltx";
            cands = file_is_ltx ? ltx_candidates(dec.text) : script_candidates(dec.text);
            out_text = dec.text;
        }

        // 替换表按长度降序、同长度按插入顺序排列。
        struct Repl {
            std::string old_text;
            std::string id;
            size_t order;
        };
        std::vector<Repl> repls;
        const bool is_ltx = !gameplay && ascii_lower(f.rel.substr(f.rel.find_last_of('.'))) == ".ltx";
        for (const std::string& raw : cands) {
            // gameplay 候选就是内容；脚本候选是带引号字面量，需要去掉首尾引号；
            // ltx 候选是裸值。
            const std::string inner =
                (!gameplay && !is_ltx && raw.size() >= 2) ? raw.substr(1, raw.size() - 2) : raw;
            if (gameplay || is_ltx) {
                if (py_strip(raw).empty()) continue;
            }
            if (looks_like_placeholder_only(inner)) continue;
            const bool text_table_value = text_table && text_table_tag_values.count(inner) != 0;
            if (!text_table_value && looks_like_id(inner)) continue;
            if (!text_table && looks_like_script(inner)) continue;

            std::string old_text;
            if (gameplay) {
                old_text = inner;
            } else if (is_ltx) {
                if (!ltx_source_literal(out_text, inner, old_text)) {
                    st.skipped.push_back(f.rel + "：无法安全定位字面量 " + inner);
                    continue;
                }
            } else {
                // 直接使用源码切片，保留引号和反斜杠，避免二次转义。
                old_text = raw;
            }
            const std::string eid = id_prefix + "_" + std::to_string(counter);
            ++counter;
            st.chars += utf8_codepoint_count(inner);
            extracted.emplace_back(eid, inner);
            {
                // 长文本按字段统计，记录文件、id 和码位数。
                for (const std::string& fld : split_text_fields(inner)) {
                    const size_t cp = utf8_codepoint_count(fld);
                    if (cp > kLongTextLimit) {
                        st.long_texts.push_back(f.rel + "|" + eid + "|" + std::to_string(cp) +
                                                "超临界" + std::to_string(kLongTextLimit) +
                                                "|" + field_head_preview(fld) + "…");
                    }
                }
            }
            repls.push_back(Repl{old_text, eid, repls.size()});
        }

        std::stable_sort(repls.begin(), repls.end(), [](const Repl& a, const Repl& b) {
            if (a.old_text.size() != b.old_text.size()) return a.old_text.size() > b.old_text.size();
            return a.order < b.order;
        });
        if (repls.empty()) {
            // 没有提取到任何文本时不复制也不改写该文件。
            ++st.no_text_files;
            continue;
        }

        std::string body = out_text;
        if (gameplay) {
            // XML 只替换命中的文本值区间，不能把短 ASCII 字替换进标签名。
            std::map<std::string, std::string> ids;
            for (const Repl& r : repls) ids.emplace(r.old_text, r.id);
            body = replace_xml_values(out_text, xml_spans, ids);
        } else if (!is_ltx) {
            std::vector<std::pair<std::string, std::string>> pairs;
            pairs.reserve(repls.size());
            for (const Repl& r : repls) {
                pairs.emplace_back(r.old_text,
                                   "game.translate_string(\"" + r.id + "\")");
            }
            body = rewrite_literals_only(out_text, pairs, &st.repl_skipped, f.rel);
        } else {
            for (const Repl& r : repls) {
                // ltx 使用保护性替换：跳过注释和更长标识符内部的命中，并记录到台账。
                const bool quoted = r.old_text.size() >= 2 && r.old_text.front() == '"' &&
                                    r.old_text.back() == '"';
                body = replace_all_protected(body, r.old_text,
                                             "game.translate_string(\"" + r.id + "\")", quoted,
                                             out_text, &st.repl_skipped, f.rel);
            }
        }

        // gameplay 使用检测到的编码写回；脚本和 ltx 始终写 UTF-8。
        const std::string out_encoding = gameplay ? dec.encoding : std::string(kUtf8);
        std::vector<uint8_t> encoded;
        if (!encode_strict(out_encoding, to_windows_newlines(body), encoded, err)) {
            // 产物编码失败计入失败，不能只跳过并报告成功。
            st.skipped.push_back(f.rel + "：" + err);
            ++st.write_failures;
            if (st.error.empty()) st.error = "产物写不出去（" + f.rel + "）：" + err;
            continue;
        }
        std::filesystem::path out_path = dst / core::path_from_utf8(f.rel);
        if (!write_bytes(to_utf8(out_path), std::string(encoded.begin(), encoded.end()), err)) {
            st.skipped.push_back(f.rel + "：" + err);
            ++st.write_failures;
            if (st.error.empty()) st.error = "产物写不出去（" + f.rel + "）：" + err;
            continue;
        }
        ++st.files;
    }

    // 取消时**照样**写这一份文本 XML：内容是"停下来之前已经提取出来的那部分"，
    // 与已经写出的改写文件**自洽**（不会出现"文件在、XML 里没有"的错位）；
    // "这是部分结果"由前端按 `cancelled` + 计数如实报出（见 ExtractStats::cancelled）。
    if (!extracted.empty()) {
        const std::string name = prefix + "_" + type_dir + "_texts.xml";
        std::string body = to_windows_newlines(generate_text_xml_body(extracted));
        const std::filesystem::path xml_path =
            std::filesystem::path(core::path_from_utf8(xml_out_dir)) / core::path_from_utf8(name);
        // 多个来源（scripts 与 configs/scripts）合并到同一份文本表。
        if (options.append_texts) {
            // 合并已有文本表同样使用统一读取上限。
            std::string existing;
            std::string merge_error;
            if (core::read_file_capped(core::path_to_utf8(xml_path), existing, merge_error)) {
                const std::string open_tag = "<string_table>";
                const std::string close_tag = "</string_table>";
                const std::size_t old_close = existing.rfind(close_tag);
                const std::size_t new_open = body.find(open_tag);
                const std::size_t new_close = body.rfind(close_tag);
                if (old_close != std::string::npos && new_open != std::string::npos &&
                    new_close != std::string::npos) {
                    existing.insert(old_close,
                                    body.substr(new_open + open_tag.size(),
                                                new_close - (new_open + open_tag.size())));
                    body = existing;
                }
            }
        }
        if (!write_bytes(to_utf8(xml_path), body, err)) {
            st.error = err;
            return st;
        }
        st.texts_xml_name = name;
    }
    st.strings = extracted.size();

    const auto t1 = std::chrono::steady_clock::now();
    st.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    // 只要有编码或写入失败，本次提取就不算成功。
    st.ok = st.error.empty() && st.write_failures == 0;
    return st;
}



// 游戏根/addons 根的文本提取编排。
// 低层 extract_dir 只接受 scripts/gameplay/ui 本身；这里先发现子树，再逐棵调用。
std::string text_table_dir(const std::string& game_root, const std::string& cfg_name,
                           const std::string& lang) {
    const std::string safe_lang = lang.empty() ? "rus" : lang;
    const std::string base = game_root;
    return base + "/" + cfg_name + "/text/" + safe_lang;
}

ExtractRootStats extract_root(const std::string& source_root, const std::string& target_root,
                              const ExtractOptions& options) {
    namespace fs = std::filesystem;
    ExtractRootStats out;
    const auto t0 = std::chrono::steady_clock::now();
    const fs::path root = core::path_from_utf8(source_root);
    const fs::path out_root = core::path_from_utf8(target_root);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        out.error = "源目录不存在（或不是目录）：" + source_root;
        return out;
    }
    if (target_root.empty()) {
        out.error = "请指定输出目录";
        return out;
    }
    const auto is_within = [](const fs::path& child, const fs::path& parent) {
        std::error_code ec;
        const fs::path rel = fs::relative(child, parent, ec);
        if (ec || rel.empty()) return false;
        const std::string first = rel.begin()->string();
        return first != "..";
    };
    if (core::path_equals(core::path_to_utf8(root), core::path_to_utf8(out_root)) ||
        is_within(out_root, root) || is_within(root, out_root)) {
        out.error = "输出目录不能等于/包含/位于源目录内（会覆盖源文件或递归扫描到产物）";
        return out;
    }

    struct Job {
        fs::path source;
        fs::path target;
        fs::path xml_dir;
        std::string label;
        ExtractKind kind{};
    };
    std::vector<Job> jobs;
    // 目录发现统一使用 fs::collect_tree。
    xrkit::engine::fs::WalkReport walk;
    const std::vector<xrkit::engine::fs::TreeItem> items =
        xrkit::engine::fs::collect_tree(source_root, &walk);
    if (!walk.errors.empty()) {
        out.error = "扫描源目录失败：" + walk.errors.front();
        return out;
    }
    std::vector<std::string> chosen;
    for (const auto& item : items) {
        if (!item.is_dir) continue;
        const std::string name = ascii_lower(core::path_to_utf8(
            core::path_from_utf8(item.path).filename()));
        if (path_has_segment(ascii_lower(item.path), "text", false)) continue;
        if (name != "scripts" && name != "script" && name != "gameplay" && name != "ui") continue;
        if (name == "ui") {
            const std::string parent = ascii_lower(core::path_to_utf8(
                core::path_from_utf8(item.path).parent_path().filename()));
            if (parent != "configs" && parent != "config") continue;
        }
        // 同时存在 scripts/ 与 script/ 时优先标准复数目录，避免重复输出。
        if (name == "script") {
            const fs::path rel_test = core::path_from_utf8(item.path);
            if (fs::is_directory(root / rel_test.parent_path() / "scripts", ec)) continue;
        }
        // 已选中的 scripts/gameplay/ui 子树不再继续向下发现。
        bool nested = false;
        for (const std::string& parent : chosen) {
            if (item.path.size() > parent.size() &&
                item.path.compare(0, parent.size(), parent) == 0 &&
                item.path[parent.size()] == '/') {
                nested = true;
                break;
            }
        }
        if (nested) continue;
        Job job;
        job.source = root / core::path_from_utf8(item.path);
        job.kind = (name == "gameplay" || name == "ui") ? ExtractKind::Gameplay
                                                       : ExtractKind::Scripts;
        const fs::path rel = core::path_from_utf8(item.path);
        // 只做输入兼容：输出保留源目录名，别擅自补 s/改名。
        job.target = out_root / rel;
        job.label = item.path;
        // 文本表必须落在引擎会扫描的 gamedata/configs/text/<lang>/。
        // rel 形如 <addon>/gamedata/scripts 或 gamedata/scripts；保留 addon 前缀。
        fs::path base = out_root;
        for (const fs::path& part : rel.parent_path()) {
            if (ascii_lower(core::path_to_utf8(part)) == "gamedata") break;
            base /= part;
        }
        std::string lang = options.lang.empty() ? "rus" : options.lang;
        for (char& ch : lang) {
            if (ch == '/' || ch == '\\') ch = '_';
        }
        // 文本表目录跟随源包的 config/configs 命名，不能一律补 s。
        std::string cfg_name = "configs";
        {
            bool after_gamedata = false;
            for (const fs::path& part : rel) {
                const std::string part_name = ascii_lower(core::path_to_utf8(part));
                if (after_gamedata && (part_name == "config" || part_name == "configs")) {
                    cfg_name = part_name;
                    break;
                }
                if (part_name == "gamedata") after_gamedata = true;
            }
        }
        job.xml_dir = core::path_from_utf8(text_table_dir(
            core::path_to_utf8(base / "gamedata"), cfg_name, lang));
        jobs.push_back(std::move(job));
        chosen.push_back(item.path);
    }
    if (jobs.empty()) {
        out.error = "源目录下没有 scripts/gameplay/ui 子目录：" + source_root;
        return out;
    }
    std::sort(jobs.begin(), jobs.end(),
              [](const Job& a, const Job& b) { return a.label < b.label; });

    // 先验证每个子树，再允许 --clean 删除任何东西。
    std::set<std::string> text_dirs;
    for (const Job& job : jobs) {
        ExtractRequest request;
        request.source_dir = core::path_to_utf8(job.source);
        request.target_dir = core::path_to_utf8(job.xml_dir);
        request.prefix = options.prefix;
        const std::string reason = validate_request(request);
        if (!reason.empty()) {
            out.error = "子树 " + job.label + "：" + reason;
            return out;
        }
    }
    if (options.clean) {
        fs::remove_all(out_root, ec);
        if (ec) {
            out.error = "无法清理输出目录：" + ec.message();
            return out;
        }
    }

    for (const Job& job : jobs) {
        if (options.should_stop && options.should_stop()) {
            out.cancelled = true;
            out.error = "已取消：停在文件边界";
            break;
        }
        ExtractOptions one = options;
        one.clean = false;
        one.append_texts = !text_dirs.insert(core::path_to_utf8(job.xml_dir)).second;
        uint32_t hash = 2166136261u;
        for (unsigned char ch : job.label) {
            hash ^= ch;
            hash *= 16777619u;
        }
        char hash_hex[16] = {};
        std::snprintf(hash_hex, sizeof(hash_hex), "%08X", hash);
        const std::string kind = job.kind == ExtractKind::Gameplay ? "gp" : "sc";
        one.id_prefix = (options.id_prefix.empty()
                             ? ("sgtat_" + options.prefix + "_" + kind + "_")
                             : (options.id_prefix + "_")) +
                        hash_hex;
        const ExtractStats st = extract_dir(core::path_to_utf8(job.source),
                                            core::path_to_utf8(job.target),
                                            core::path_to_utf8(job.xml_dir), one);
        ++out.jobs;
        if (!st.ok) {
            out.error = "子树 " + job.label + "：" + st.error;
            return out;
        }
        if (st.cancelled) {
            out.cancelled = true;
            out.error = "已取消：停在文件边界";
            break;
        }
        out.files += st.files;
        out.strings += st.strings;
        out.chars += st.chars;
        out.no_text_files += st.no_text_files;
        out.write_failures += st.write_failures;
        for (const std::string& s : st.skipped) out.skipped.push_back(job.label + "：" + s);
        for (const std::string& s : st.repl_skipped)
            out.repl_skipped.push_back(job.label + "：" + s);
        for (const std::string& s : st.long_texts)
            out.long_texts.push_back(job.label + "：" + s);
        if (!st.texts_xml_name.empty()) {
            out.texts.push_back(core::path_to_utf8(fs::relative(job.xml_dir / st.texts_xml_name,
                                                                out_root, ec)));
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    out.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    out.ok = true;
    out.empty = (out.files == 0 && out.strings == 0);
    return out;
}

// 路径排序使用 Unicode 小写折叠，而不只是 ASCII，确保西里尔等路径的排序稳定。
std::string path_lower(const std::string& s) {
    return case_fold_lower(s);
}

}  // namespace xrkit::engine::text
