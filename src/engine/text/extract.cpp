#include "xrkit/engine/text/extract.h"
#include "xrkit/engine/text/case_fold.h"   // ★ P17-112（01 F-10 收尾）：小写折叠跟 CPython 导出的表

#include "xrkit/core/log.h"
#include "xrkit/core/io.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/fs/overlay.h"   // ★ P17-102（02 F-14）：遍历转调 fs::collect_tree()
#include "xrkit/engine/text/encoding.h"

// ★ PCRE2 要求先定义代码单元宽度（我们只用 8-bit），否则 pcre2.h 直接 #error
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
// ★ P17-112：不再需要 <windows.h> —— 小写折叠已改为 CPython 导出的表（见 case_fold.h），
//   `LCMapStringEx` 那条「模仿 Python」的路已实测跟不上（全域 131276 个码位分歧）。
// ★★ P17-125（复审计 `P2-8`）：这里原来是一个**空的 `#if defined(_WIN32)` 块**
//   （区间内只有注释、没有代码）—— 空的平台宏是**误导**：看上去像"这里有平台分支"，
//   而实际上它什么都不控制。⇒ 删掉宏，**保留说明**（原因比形式重要）。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
        // 1.x: <(?:text|bio|title|name)(?:| [ \S]*?[^/]) *?>([^<>]*?)</(?:text|bio|title|name)>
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
        // 1.x: (?:hint|name)\s*=\s*((?:"[^"]*")|(?:'[^']*'))
        x->compile("(?:hint|name)\\s*=\\s*((?:\"[^\"]*\")|(?:'[^']*'))", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_script_permit() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // 1.x: ([Mm]essage|[Tt]ext(?!ure)|(?<![a-z])[Nn]ews(?![a-z]))
        x->compile("([Mm]essage|[Tt]ext(?!ure)|(?<![a-z])[Nn]ews(?![a-z]))", 0, err);
        return x;
    }();
    return r;
}

const Regex& re_script_sensitive() {
    static const Regex& r = *[] {
        auto* x = new Regex();
        std::string err;
        // 1.x: (exec|write|parse_names|load|(?<!de)script(?!ion)|call|set(?![Tt]ext)|
        //       open|sound|effect|abort|print|console|cmd|return)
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
        // 1.x 的 tc = A-Z_a-z\u00C0-\u00D6\u00D8-\u00F6\u00F8-\u02FF\u0370-\u037D\u037F-\u1FFF
        //                \u200C-\u200D\u2070-\u218F\u2C00-\u2FEF\u3001-\uD7FF\uF900-\uFDCF
        //                \uFDF0-\uFFFD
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

// ★★★ 2026-10-28（用户口径）：「符合文本的格式就全部提取出来」——
//   1.x 的启发式是"含西里尔/ASCII 字母才算正文"，中文正文（你好）**一条都进不来**。
//   这里补一个"自然语言字母"判定：CJK / 假名 / 谚文 / 希腊 / 拉丁扩展 都算。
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

// 只有"非 ASCII 的自然语言字母"才算"这肯定是人写的正文"（CJK/西里尔/希腊/拉丁扩展）。
// 为什么单列一个：ASCII 单token（`actor_bandit`、`hello`）在语料里绝大多数是**标识符**，
// 不能因为"含 ASCII 字母"就当正文提取——那会把 id 全抽出来（本批实测踩过）。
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


// ★★ 2026-10-28（用户口径）：长文本告警。
//   2026-11-27（用户）改口径：引擎按「单个字段」计量，工具也必须**按换行切分后逐段**
//   计码位；带换行的长文总长可以正常上去，只有单段超限才报警。
//   换行既可能是字面转义 `\n` / `\r\n`，也可能是真实换行符。
//   ★ 2026-10-28 用户追加：「>512 不需要告警」⇒ 上限从 512 抬到 1024。
constexpr size_t kLongTextLimit = 1024;   // 用户 2026-10-28：>512 不算超限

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

// ── 候选判定（1.x 同名函数）──────────────────────────────────────────
bool looks_like_id(const std::string& text) {
    // ★ 2026-10-28：含**非 ASCII 自然语言字母**（含 CJK）就不是 id。
    //   ASCII 单 token 仍按 1.x 的判据（含 `_` 或无空格 ⇒ id）。
    if (has_non_ascii_text_letter(text)) return false;
    if (text.find('_') != std::string::npos) return true;
    return text.find(' ') == std::string::npos;
}

bool looks_like_script(const std::string& text) {
    if (has_non_ascii_text_letter(text)) return false;
    if (text.find('=') != std::string::npos || text.find('@') != std::string::npos) return true;
    return re_looks_like_script_1().search(text) || re_looks_like_script_2().search(text);
}

std::vector<std::string> sorted_unique(std::vector<std::string> v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

// ── ★ 2026-11-21（用户口径 B）：Lua 片段词法 —— **先看引号，再认注释** ────────────
//
// 修前的形状（bug 来源）：`line = py_strip(re_script_comment().sub_literal(line, ""))`
// —— 正则先把 `--` 到行尾砍掉，**再**扫引号。于是 `local s = "a -- b"` 被砍成
// `local s = "a`，引号未闭合、整条字面量丢失。
//
// 本词法的规则（用户 2026-11-21 裁定）：
//   · `--` **只有在引号外**才是注释；引号里的 `--` 是普通内容；
//   · 注释里的引号是普通字符（`-- don't` 不许开串）——所以"未闭合引号"只可能出现在
//     注释里，代码区不以此为由丢内容；
//   · 支持 `--[[ ]]` / `--[=[ ]=]` 块注释与 `[[ ]]` / `[=[ ]=]` 长字符串（**可跨行**）。
//
// 扫描是**逐行 + 跨行状态**：块注释/长字符串的状态带到下一行；引号串不跨行
// （Lua 的普通字符串本就不能跨行，跨行必须用长字符串）。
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
                // 长字符串内容既不进代码区也不当字面量提取（保持 1.x 行为）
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
                    // 审计 F-040：脚本字面量必须**原样保留**（反斜杠不解码、不改写；
                    // needle 直接取源码切片）。这里只把反斜杠当作"下一个字符不结束串"。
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

// ── ★ 2026-11-21（用户口径 B）：**只在引号字面量里替换** ──────────────────────
//
// 修前 `.script`/gameplay 走裸 `replace_all`：注释里的同名文本也会被替换（用户实测）。
// 现在按行词法找出字面量区间，只在这些区间内做"整条字面量"替换 —— 注释、代码、
// 长字符串 `[[ ]]` 一个字节都不动。整条替换而不是子串替换：`old_text` 本来就带引号。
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

// ── 三分支的候选提取（1.x 同名函数）──────────────────────────────────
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
        // 1.x: sorted(line_matches, key=len, reverse=True)（稳定：等长保持集合迭代序）
        std::stable_sort(sorted_lm.begin(), sorted_lm.end(),
                         [](const std::string& a, const std::string& b) {
                             return a.size() > b.size();
                         });

        std::string sac_line = line;
        for (const std::string& lm : sorted_lm) {
            // F-227：解析器保留原始反斜杠，needle 必须用**原始字面量**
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


}  // namespace

// ── 公开接口 ─────────────────────────────────────────────────────────
std::vector<std::string> config_xml_candidates(const std::string& text) {
    std::vector<std::string> candidates;
    for (const std::string& m : re_config_tag().findall(text, 1)) {
        const std::string t = py_strip(m);
        if (!t.empty()) candidates.push_back(t);
    }
    for (const std::string& m : re_config_attr().findall(text, 1)) {
        if (m.size() > 2) candidates.push_back(m.substr(1, m.size() - 2));
    }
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
    if (s.empty()) s = "\xC2\xA0";  // U+00A0（1.x 的 '\xa0'）
    return s;
}

std::vector<std::string> split_text_at_length(const std::string& text, size_t n) {
    // ★ 逐字节切（Python 切的是字符）。这里按**码位**切，与 Python 一致。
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
    // ★★ 2026-10-10（P17-9 **先查结论**：审计 02 F-04 是**误判**，这里**不许**"修"）────────
    //   审计原文：本函数在 `full = chars / n` 之后无条件再推一段 `text.substr(offsets[full*n])`，
    //   整倍时是空串 ⇒ 与 1.x（"`text[i:i+1000]` 分块，边界整倍时不产生空尾块"）**不一致**。
    //   实测取证（`build/logs/probe_f04_decisive.py` ＋ 1.x 源码 `apps/text_extract_app.py:173`）：
    //     · 1.x 的真实现是
    //       `return [text[i*n:(i+1)*n] for i in range(len(text)//n)] + [text[(len(text)//n)*n:]]`
    //       —— **尾段也是无条件追加**，整倍时同样得到空串；
    //     · 同一份"正文恰 1000 码位"的夹具喂两边：1.x 产物 `<text>` 内层 **1002 字节、
    //       段数 2（含行尾空段）**，我们（现状）**逐字节相同**；照审计建议"修掉空尾段"之后
    //       我们变成 **1000 字节、段数 1** ⇒ `GOLDEN-TEXT-EXTRACT` 立刻判红（与 1.x 不再一致）。
    //   ⇒ 结论：**现状是对的**（与 1.x 一致），"修掉空尾段"会**打破**"产物与 1.x 逐字节一致"
    //     这条红线。本行保留"无条件推"是**有意**的。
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

// 1.x `_escape_literal_text(text, quote)`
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

// 1.x `_ltx_source_literal`：定位应被整体替掉的源片段（含引号）；定位不到返回 false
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

// Python 文本模式**写**：把 \n 翻成 os.linesep（Windows = \r\n）。
// 1.x 的 `_generate_output_file` 与 `_generate_text_xml` 都是文本模式写，
// 所以产物里是 CRLF —— 不对拍就发现不了（看代码只会以为写的是 \n）。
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
    std::string source_utf8; // ★★ P17-102：**本机路径的 UTF-8 原样**（来自 `TreeItem::source_path`）
                             //   —— 非 ASCII 路径**只许转换一次**，所以这里存的就是"那一次"的结果，
                             //   下游**不许**再用 `path_to_utf8(path_from_utf8(...))` 绕一圈
                             //   （那对非 ASCII 不是恒等，见 `collect` 里那段路标注释）。
};

// 1.x：`sorted(sp.rglob(pattern))`；PurePath 在 Windows 上按 **str(path).lower()** 比较。
// 我们按 (ASCII 小写 rel, rel 字节) 排序 —— 与 1.x 一致的前提是"路径里没有大小写折叠
// 会改变相对次序的字符"，黄金语料在测试里显式校验这一点。
// ★★ 2026-10-10（P17-10，审计 02 F-02 Medium）：**遍历出错必须上报，不许静默 break**。
//   事实（修前）：`for (...; it.increment(ec)) { if (ec) break; ... }` —— 遍历中途出错
//   （权限/被独占/路径过长/符号链接环）就**直接跳出**：不计数、不报错、`st.ok` 仍为 true，
//   调用方按 `ok` 报"完成"，而候选文件已被静默截断（`files/strings/chars` 偏小、`skipped` 也不记）。
//   这与本仓在 `charset.cpp`、`package.cpp` 已确立的「枚举出错必须报错返 false」纪律自相矛盾。
//   现在：`error` 出参带出**第一条**出错理由（含出错路径），并**整体失败**（返回空集）——
//   宁可报"这批没做"，也不给一份"看着完成、其实少了一半"的台账。
//
// ★★ P17-102（审计 `02 F-14`）：**不再自己造第三份遍历** —— 转调
//   `engine::fs::collect_tree()`（那份自带 `WalkReport` 台账，`text/batch.cpp` 已经这么做）。
//   为什么必须收口（不只是"少写几行"）：
//     · 本文件原来**又**写了一遍 `recursive_directory_iterator`（审计原话说这是"第 5 份"）；
//     · 两份实现的**出错语义**会各自漂 —— `batch.cpp` 转调之后，编码转换那条路按台账报错，
//       而本文件这条**自己那一套**：同一个"扫不动"在不同页面上给出不同形状的说法；
//     · 排序也各自实现（这里是"ASCII 小写 rel + rel 字节"，`collect_tree` 是"相对路径 UTF-8 字节序"）
//       ⇒ 候选顺序能在两条路上不一致，而"候选顺序"直接决定 `files/strings/chars/skipped` 的台账。
//   现在：**遍历与排序都只有一份**；本文件只保留"后缀白名单"这一层自己的语义。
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
        if (item.is_dir) continue;                       // 只要文件（与原来 `is_regular_file` 同）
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
        // ★ `collect_tree` 对**文件**条目总会给本机路径（`TreeItem::source_path` 只有目录为空）
        //   ⇒ 直接把它**原样**存下（它就是"那一次" UTF-8 转换的结果）。
        //   ★ 这里**不许**自己 `root / rel` 拼一遍（`rel` 是相对路径 ⇒ 会拼出"根套根"的假路径）。
        found.source_utf8 = item.source_path;
        out.push_back(std::move(found));
    }
    // ★★ **顺序仍要按本页的口径排**（P17-102 一度把这段删了 ⇒ 黄金语料立刻抓到）：
    //   `collect_tree` 的顺序是"相对路径 UTF-8 字节序"，而本页（P17-44，审计 01 F-10）的口径是
    //   **Unicode 小写折叠**后比较（1.x 的 `str(path).lower()`）—— 两者在 `Б.xml`(D0 91) 与
    //   `а.xml`(D0 B0) 上**次序不同**（字节序：Б 在前；Unicode 折：а 在前）。
    //   候选顺序决定 `files/strings/chars/skipped` 台账与 XML 里的条目次序 ⇒ 不能少这一排。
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

// ── 本批新增：.ltx 替换的**两重保护**（注释 / 词边界）────────────────────
//
// 为什么要有（逐条对照 1.x 实测，别想当然）：
//   1.x 的替换是 `text.replace(old, new)` 的**裸全局替换**（`_replace_from_text`）。
//   实测（拿 1.x `_extract_scripts` 跑合成夹具）它会把两处**不该动**的地方一起改：
//     · 注释：`; Пистолет тут в комментарии` → `; game.translate_string("…") тут …`
//       —— .ltx 的注释是给编辑器/后续维护看的，改写它只破坏语料、没有任何收益；
//     · 更长标识符的**子串**：源里 `inv_name = точто` 与 `unknown_key = точто_больше`
//       两条同时存在时，`точто` 那一次替换会把 key 切成
//       `game.translate_string("…")_больше = что-то` —— **产物已经不是合法 .ltx**。
//       （注意这不是"正文永不翻译"：命中的短值本身照样翻译，只是不再切进别人的名字里。）
//   两件事 1.x 都是**静默**做的。本批按"零静默 + 不切碎语料"处理：**跳过 + 逐条登记**。

// .ltx 里算"标识符字符"的那些：ASCII 字母数字 / '_' / Latin-1 补充区 / UTF-8 续字节。
// 判据取的是"**不是**标识符字符"当边界 —— 只有前后都是边界才允许替换，
// 这样任何没预料到的字符（CJK、标点、'^' …）都退化成"更保守"，而不是"更激进"。
bool looks_like_identifier_char(unsigned char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    if (c == '_') return true;
    if (c >= 0x80) return true;  // Latin-1 补充 + UTF-8 续字节（保守：一律算）
    return false;
}

// `pos` 处是否在**行注释**里：同一行、`pos` 之前出现过 ';'。
// （.ltx 只有行注释这一种；与 `ltx_candidates` 的 `line.split(";", 1)[0]` 同口径。）
bool in_ltx_comment(const std::string& text, size_t pos) {
    if (pos > text.size()) return false;
    const size_t line_start = (pos == 0) ? std::string::npos : text.rfind('\n', pos - 1);
    const size_t from = (line_start == std::string::npos) ? 0 : line_start + 1;
    return text.find(';', from) < pos;
}

// `text[pos .. pos+len)` 是否**紧贴**标识符字符（即它是某个更长标识符的一部分）。
// 调用方只对**裸值**用这条：带引号的字面量自带边界（引号本身就不是标识符字符）。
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

// ── 本批新增：.ltx 的**保护性替换** ─────────────────────────────────────
//
// 与 `replace_all` 的关系：**同一个替换，但跳过受保护的那些命中**（注释 / 更长标识符内部）。
// 形状刻意与 `replace_all` 逐处 find → append 保持一致，差别只有"受保护 ⇒ 原样抄过去"。
// `quoted` = 被替的源片段是带引号的字面量（自带边界，只需要防注释）。
//
// ★ 跳过的位置按**当前串**算行号，且行号必须用**替换前**的起点 —— 替换会改变长度，
//   拿替换后的坐标去算行号会指向错误的那一行（实测：第 3 行的命中被报成第 2 行）。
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
    if (lower == "gameplay") {
        out = ExtractKind::Gameplay;
        return true;
    }
    if (lower == "scripts" || lower == "script") {
        out = ExtractKind::Scripts;
        return true;
    }
    err = "请选择 scripts 或 gameplay 文件夹本身（不要选它们的上层目录）";
    return false;
}

std::string validate_request(const ExtractRequest& request) {
    std::error_code ec;
    const std::filesystem::path source = core::path_from_utf8(request.source_dir);
    if (request.source_dir.empty() || !std::filesystem::is_directory(source, ec)) {
        // 1.x 在 `run_extraction` 里 `os.path.isdir` 失败抛 FileNotFoundError
        return "源目录不存在（或不是目录）：" + request.source_dir;
    }
    if (request.target_dir.empty()) {
        // 文案逐字照 1.x：这也是"源目录始终只读"这条口径的用户可见表述
        return "请指定输出目录：改写后的源文件与文本 XML 都写入输出目录，"
               "源目录中的原文件不会被覆盖（原地覆盖后原文不可恢复，故不支持）";
    }
    ExtractKind kind = ExtractKind::Gameplay;
    std::string err;
    if (!kind_from_dir_name(request.source_dir, kind, err)) return err;

    // 7.5（照 `_plan_output_dirs` 的代码，不是照文档措辞）：
    // 真正被拒的是"**目标子目录撞上源子目录**" —— 因为 types 恒等于源目录自己的名字，
    // 所以等价于 `target/源目录名 == 源目录`，即**输出目录是源目录的父目录**。
    //（对照表 7.5 把它写成"输出目录 == 源目录"，那是简化说法：target == source 时
    //  产物落在 source/gameplay|scripts 子目录里，并不覆盖源文件，1.x 并不拒绝。）
    const std::filesystem::path target_sub =
        core::path_from_utf8(request.target_dir) / source.filename();
    if (core::path_equals(core::path_to_utf8(source), core::path_to_utf8(target_sub))) {
        return "输出目录会覆盖源目录中的原文件（且不可恢复），请另选输出目录";
    }
    return {};
}

// ★ 2026-11-10（用户实测：同一句俄文出现 ќпытный / Ћпытный / ѓетальна¤ 等残渣）：
//   `read_text_file` 的六编码链不读 XML 声明，cp1251 的字节可能先被 GB18030 解成别的
//   字符（C++ 侧与 Python 的严格性有差异）。提取 XML 时**先尊重文件自己的 encoding 声明**，
//   声明解不了再退回原来的六编码链；脚本/ltx 没有声明，仍走原链。
DecodeResult read_extract_text(const std::string& path) {
    // 2026-11-20（H5）：整文件读走上限（512 MB）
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
    // ★ 2026-11-10（用户实测）：有的 gameplay XML 声明写 windows-1251，字节其实是 UTF-8
    //   （严格 UTF-8 能解）⇒ 先按 UTF-8 解，避免把正确 UTF-8 再按 cp1251 解成
    //   `РћРїС‹С‚...` 这种二次残渣；UTF-8 解不了才看声明。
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

    // ★★ S1-1（2026-10-06 只读审计）：**入口自己验一次** 7.1/7.5 守卫。
    //
    // 修前这条路**不调** `validate_request`：守卫只在 GUI 页面（`TextPage::validate`）与
    // `--text-plan`（干跑）那两条路上 ⇒ 真跑的 `--extract-text` 直透传（plan 说"会被拒"、
    // 真跑却不拒 = 口径分叉）。后果（用户点得出来的：输出目录选成源目录的**父目录**）：
    //   · 不带 `--clean`：`dst` 恰等于源目录 ⇒ 改写产物**逐字节覆盖源文件**（原文不可恢复）；
    //   · 带 `--clean`：先 `remove_all(dst)` ⇒ **整棵源目录消失**，之后 `files=0` 还退 0。
    //
    // 位置：**任何 `remove_all` / 写盘之前**（下面 `options.clean` 那一段之前）。
    // ★ 语义只有这一份实现 —— 这里不重写比较逻辑，只把参数拼成 `ExtractRequest` 交回
    //   `validate_request`（GUI 页面 / `--text-plan` 调的也是同一个它）⇒ 三处判定同源。
    // ★ 输出根取 `xml_out_dir`（契约上就是"out 的根"）：三个前端都是
    //   `dst == xml_out_dir/(gameplay|scripts)` ⇒ 与它们各自那一次调用是**同一个判据**。
    // ★ 反向锁：`target == source`（即 `dst == source/(gameplay|scripts)`）**不许**被拒 ——
    //   1.x 口径下产物落在源目录的**子目录**里、不覆盖源文件（见 `validate_request` 的 7.5 注释）。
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
        // ★ S1-1（零静默）：`--clean` 是**破坏性**动作，落点必须留痕（修前一声不响就 remove_all）
        core::log(core::Level::Info, "文本提取 --clean：清理输出落点 " + to_utf8(dst) +
                                         "（及 " + xml_out_dir + "/" + prefix + "_" + type_dir +
                                         "_texts.xml）");
        std::filesystem::remove_all(dst, ec);
        // ★ 别再经 `Path::string()` 中转：它按 **CP_ACP** 转窄串，ACP 表示不了的字符会变 `?`
        //   （与 atomic_write 那个【中】同类）。这里直接把 path 交给 remove 的 path 重载。
        std::filesystem::remove(std::filesystem::path(core::path_from_utf8(xml_out_dir)) /
                                    (prefix + "_" + type_dir + "_texts.xml"),
                                ec);
    }

    // ★★ P17-10（02 F-02）：遍历出错 ⇒ 明确失败（理由经 `st.error` 带回调用方/CLI/页面）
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
        // ★ 2026-11-07（用户：进度条一直不动）：**每个文件边界报一次**（含跳过/取消）
        ++done_files;
        if (options.progress) options.progress(done_files, total_files);
        // ★ 2026-10-06（用户红线：取消要真停 + 留痕 + 理由可见）：**只在文件边界停** ——
        //   停下来时已写出的每个文件都是完整的（绝不写半个文件）；计数如实反映"停下前
        //   已经落盘的那部分"，由前端把 `cancelled` + 计数一起报出来（不许报成"完成"）。
        if (options.should_stop && options.should_stop()) {
            st.cancelled = true;
            break;
        }
        // 1.x 的排除：translated_* 路径段 / gameplay 额外排除 text/ 与自己的产物
        if (path_has_segment(f.rel, "translated_", true)) continue;
        if (gameplay && (path_has_segment(f.rel, "text", false) ||
                         re_self_output().search(f.rel))) {
            continue;
        }

        // ★★ P17-102（审计 `02 F-14`）踩到的坑（**留下当路标**）：
        //   `TreeItem::source_path` 是 `path_to_utf8(it->path())` 的**结果**；若再把它
        //   转回 `path` 又经 `path_to_utf8` 转出去（**多转两次**），对非 ASCII 文件名**不是恒等**
        //   —— 黄金语料的 `Б.xml`/`а.xml` 会变成 `袘.xml`/`邪.xml` ⇒ 打不开 ⇒ 每个文件都被
        //   记成 `skipped`（实测 hex：`E8 A2 98` / `E9 82 AA`）。
        //   ⇒ 非 ASCII 路径**只许转换一次**：直接用 `Found::rel_utf8`（下面那个字段），
        //     或直接用 `item.source_path`，**不再经过任何 `path_to_utf8`**。
        const std::string src_path = f.source_utf8;
        const DecodeResult dec = read_extract_text(src_path);
        if (!dec.ok) {
            st.skipped.push_back(f.rel + "：" + dec.error);
            continue;
        }

        std::vector<std::string> cands;
        std::string out_text;
        if (gameplay) {
            // 根节点为 <xml> 的 gameplay 配置不是文本表（不是 string_table）：
            // 1.x 会把它当“含 text 的 XML”改写并复制，污染输出树。
            // 这里按根节点判，不按具体文件名/项目名；其它非 string_table 夹具仍按原口径处理。
            if (xml_root_name(dec.text) == "xml") {
                ++st.no_text_files;
                continue;
            }
            const std::string whole = normalize_xml_string(dec.text, false, false);
            cands = config_xml_candidates(whole);
            out_text = whole;
        } else {
            const bool file_is_ltx = ascii_lower(f.rel.substr(f.rel.find_last_of('.'))) == ".ltx";
            cands = file_is_ltx ? ltx_candidates(dec.text) : script_candidates(dec.text);
            out_text = dec.text;
        }

        // 替换表：按（长度降序，插入序）—— 1.x `sorted(replacement, key=len, reverse=True)`
        struct Repl {
            std::string old_text;
            std::string id;
            size_t order;
        };
        std::vector<Repl> repls;
        const bool is_ltx = !gameplay && ascii_lower(f.rel.substr(f.rel.find_last_of('.'))) == ".ltx";
        for (const std::string& raw : cands) {
            // ★ 三分支的"内层文本"各不相同（1.x 原文）：
            //   gameplay：候选即内容；script：候选是**带引号字面量**，判定/入库/计数都用去引号后的；
            //   ltx：候选本来就是裸值。
            const std::string inner =
                (!gameplay && !is_ltx && raw.size() >= 2) ? raw.substr(1, raw.size() - 2) : raw;
            if (gameplay || is_ltx) {
                if (py_strip(raw).empty()) continue;
            }
            if (looks_like_id(inner)) continue;
            if (!gameplay && looks_like_script(inner)) continue;

            std::string old_text;
            if (gameplay) {
                old_text = inner;
            } else if (is_ltx) {
                if (!ltx_source_literal(out_text, inner, old_text)) {
                    st.skipped.push_back(f.rel + "：无法安全定位字面量 " + inner);
                    continue;
                }
            } else {
                // F-040：直接用源码切片（含引号、含反斜杠原样），不要再
                // escape_literal_text() 二次转义；否则 old_text 与源码对不上。
                old_text = raw;
            }
            const std::string eid = id_prefix + "_" + std::to_string(counter);
            ++counter;
            st.chars += utf8_codepoint_count(inner);
            extracted.emplace_back(eid, inner);
            {
                // 长文本记账（零静默：弹警告 + 落日志都要能指到"哪个文件、哪条 id"）
                // 2026-11-27（用户）：按换行切分后逐段计码位，总长度不限。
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
            // ★ 2026-11-10（用户）：这个文件没有抽到任何文本 ⇒ **不复制/不改写**。
            //   1.x/旧实现会把 `body = out_text` 原样写进输出（真机样例 2189 个 .ltx 里
            //   1220 个逐字节没变，却全被记成"改写"）。
            ++st.no_text_files;
            continue;
        }

        std::string body = out_text;
        // ★ 2026-11-21（用户口径 B）：**脚本**只在引号字面量里替换（注释/长字符串不动）。
        //   gameplay 是 XML（裸文本替换，保持原路径）；ltx 走 replace_all_protected。
        if (!gameplay && !is_ltx) {
            std::vector<std::pair<std::string, std::string>> pairs;
            pairs.reserve(repls.size());
            for (const Repl& r : repls) {
                pairs.emplace_back(r.old_text,
                                   "game.translate_string(\"" + r.id + "\")");
            }
            body = rewrite_literals_only(out_text, pairs, &st.repl_skipped, f.rel);
        }
        for (const Repl& r : repls) {
            if (!gameplay && !is_ltx) break;   // 脚本已经整份处理过，别再来一遍裸替换
            // ★ 本批：`.ltx` 不再走裸全局替换 —— 见 `replace_all_protected`：
            //   注释里的命中、以及落在**更长标识符内部**的命中会被**跳过并逐条登记**
            //   （零静默）。判据作用在 `body`（已经过前面几轮替换的当前文本）上，
            //   与裸替换逐轮推进的语义一致。
            if (is_ltx) {
                const bool quoted = r.old_text.size() >= 2 && r.old_text.front() == '"' &&
                                    r.old_text.back() == '"';
                body = replace_all_protected(body, r.old_text,
                                             "game.translate_string(\"" + r.id + "\")", quoted,
                                             out_text, &st.repl_skipped, f.rel);
                continue;
            }
            body = replace_all(body, r.old_text,
                               gameplay ? r.id : ("game.translate_string(\"" + r.id + "\")"));
        }
        if (repls.empty()) body = out_text;

        // ★ 两个分支的**写回编码不一样**（1.x 源码就是这么写的，别"统一"）：
        //   · gameplay：`_generate_output_file(out, text, encoding=enc)` —— 用检测到的编码；
        //   · scripts/ltx：同一个函数但**没传 encoding** ⇒ 走默认 `utf-8`。
        //   后果：scripts 侧即使源是 cp1251，产物也是 UTF-8（字节数与源不同）。
        //   这是被"整棵产物树逐字节对拍"抓出来的，只看条数/文本 XML 永远发现不了。
        const std::string out_encoding = gameplay ? dec.encoding : std::string(kUtf8);
        std::vector<uint8_t> encoded;
        if (!encode_strict(out_encoding, to_windows_newlines(body), encoded, err)) {
            // ★ S1-1（零静默）：产物做不出来也算**失败**，不许只记一条跳过就报成功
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
        // ★ 2026-11-10：多源（scripts/ + configs/scripts/）合并到同一份文本表。
        if (options.append_texts) {
            // 2026-11-20（H5）：合并旧文本表也走上限（512 MB）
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
    // ★ S1-1（零静默）：有**产物写不出去**（encode/write 失败）就**不是**成功 ——
    //   修前这里无条件 `st.ok = true`，调用方按 ok 判退码 ⇒ "产物缺失却退 0"。
    st.ok = st.error.empty() && st.write_failures == 0;
    return st;
}



// ── 2026-11-25（用户实测）：游戏根/addons 根的文本提取编排 ─────────────────────
// 低层 extract_dir 只接受 scripts/gameplay 本身；这里先发现所有子树，再逐棵调用它。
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
    // ★ D2：目录发现也转调 fs::collect_tree()（全仓库唯一遍历件）。
    //   原来这里又写了一份 recursive_directory_iterator，D2 清单立刻抓到；
    //   而且它会与 collect_tree 的错误/顺序语义各自漂。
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
        if (name != "scripts" && name != "script" && name != "gameplay") continue;
        // 同时存在 scripts/ 与 script/ 时优先标准复数目录，避免重复输出。
        if (name == "script") {
            const fs::path rel_test = core::path_from_utf8(item.path);
            if (fs::is_directory(root / rel_test.parent_path() / "scripts", ec)) continue;
        }
        // 已选 scripts/gameplay 的子树不再向下发现（与旧 disable_recursion_pending 等价）。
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
        job.kind = name == "gameplay" ? ExtractKind::Gameplay : ExtractKind::Scripts;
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
        out.error = "源目录下没有 scripts/gameplay 子目录：" + source_root;
        return out;
    }
    std::sort(jobs.begin(), jobs.end(),
              [](const Job& a, const Job& b) { return a.label < b.label; });

    // 先验证每个子树，再允许 --clean 删除任何东西。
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
        fs::create_directories(job.target, ec);
        fs::create_directories(job.xml_dir, ec);
        if (ec) {
            out.error = "无法创建输出目录：" + ec.message();
            return out;
        }
        ExtractOptions one = options;
        one.clean = false;
        one.append_texts = false;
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

// ★★ P17-112：把 path_lower 移出匿名命名空间 —— 判据要能直接考在用的那个函数。
//   （第一版判据只考 case_fold_lower，于是把 path_lower 退回 ascii_lower 照样绿。）

// ★★ 2026-10-10（P17-44，审计 01 F-10 Low）：**路径排序的大小写折叠要走 Unicode，不是只看 ASCII**。
//   事实：1.x 的排序键是 `str(path).lower()`（Python 的 Unicode 小写映射），而这里原来用
//   `ascii_lower` —— 只折 A-Z。含**西里尔大写**的路径（STALKER 语料里很常见，如 `А.xml` / `а.xml`）
//   在两条实现下**相对次序会不同** ⇒ 抽取顺序（进而生成的 ID 编号）与 1.x 不一致。
//
// ★★ 2026-10-13（P17-112，复审计 `01 F-10` 的**收尾**）：P17-44 当时用 Windows
//   `LCMapStringEx`（invariant ＋ `LCMAP_LOWERCASE`）"模仿" Python，并留了一句
//   "与 Python 的 simple lowercase 对西里尔/拉丁/希腊一致"。**本批把这句话放到全域复核**
//   （`0x20..0x2FFFF`）后**不成立**：
//     · 单字符内分歧 **131276** 个码位（`U+01C5 ǅ` / `U+0524 Ԥ` / `U+03F4 ϴ` …）；
//     · `U+0130 İ` 在 Python 下折成**两个**码位（`"i"` ＋ `U+0307`），Windows 保持不动。
//   ⇒ 模仿这条路的根因是"两边各自一套 Unicode 版本/口径"，本来就跟不上。
//   ⇒ 改为**从本机 CPython 导出表**（`tools/gen_case_fold_table.py` → `case_fold_table.inc`，
//     与 `tools/gen_encoding_tables.py` 的先例同一套做法），查找见
//     `include/xrkit/engine/text/case_fold.h`；门禁 `case-fold-table` 步**逐字节**守着表没漂。
std::string path_lower(const std::string& s) {
    return case_fold_lower(s);
}

}  // namespace xrkit::engine::text
