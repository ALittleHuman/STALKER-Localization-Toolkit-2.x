#include "xrkit/engine/font/charset.h"

#include "xrkit/core/path.h"
#include "xrkit/engine/font/xml_bytes.h"
#include "xrkit/engine/text/encoding.h"
#include "xrkit/engine/text/sniff.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace xrkit::engine::font {
namespace {

// 生成物（tools/gen_font_templates.py，门禁第 [13] 步 --check 锁）
#include "charset_groups.inc"  // NOLINT

// 跳过 "<" 起始的一个标签（属性值里的 '>' 不算结束）。
size_t skip_tag(const std::string& s, size_t i) {
    char quote = 0;
    for (size_t p = i + 1; p < s.size(); ++p) {
        const char c = s[p];
        if (quote != 0) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            return p + 1;
        }
    }
    return s.size();
}

void add_cp(std::set<uint32_t>& chars, uint32_t cp) {
    if (cp == '\r' || cp == '\n') return;
    if (cp < 0x20 && cp != '\t') return;
    // C1 控制区：UTF-8 续字节 0x80..0xBF 若被当成码位，会在这里变成 U+0084 等
    // “字符”，随后缺字检查报几百个根本不存在的字。真实文本不会把这些当字形。
    if (cp >= 0x80 && cp <= 0x9F) return;
    if (cp == 0x7F) return;
    if (cp >= 0xD800 && cp <= 0xDFFF) return;
    chars.insert(cp);
}

// XML 实体 → 码位；不是合法实体返回 false（调用方按原样的 '&' 处理）。
bool decode_entity(const std::string& s, size_t i, uint32_t& cp, size_t& next) {
    // s[i] == '&'
    const size_t semi = s.find(';', i + 1);
    if (semi == std::string::npos || semi - i > 12) return false;
    const std::string body = s.substr(i + 1, semi - i - 1);
    if (body == "amp") { cp = '&'; next = semi + 1; return true; }
    if (body == "lt") { cp = '<'; next = semi + 1; return true; }
    if (body == "gt") { cp = '>'; next = semi + 1; return true; }
    if (body == "quot") { cp = '"'; next = semi + 1; return true; }
    if (body == "apos") { cp = '\''; next = semi + 1; return true; }
    if (body.size() >= 2 && body[0] == '#') {
        uint32_t value = 0;
        bool hex = (body[1] == 'x' || body[1] == 'X');
        const size_t start = hex ? 2 : 1;
        if (start >= body.size()) return false;
        for (size_t k = start; k < body.size(); ++k) {
            const char c = body[k];
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (hex && c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (hex && c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit < 0) return false;
            value = value * (hex ? 16u : 10u) + static_cast<uint32_t>(digit);
            if (value > 0x10FFFF) return false;
        }
        cp = value;
        next = semi + 1;
        return true;
    }
    return false;
}

// 1.x `parse_xml_texts` 的等价：取所有**文本节点**（含 CDATA），解 XML 实体。
// ET 会对坏 XML 抛异常走另两条回退，但那两条最终拿到的也是"标签之外的那段文本"，
// 所以这里用同一个扫描器覆盖三条路径（真语料上的等价性由门禁对拍保证）。
void scan_xml_texts(const std::string& s, std::set<uint32_t>& chars) {
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '<') {
            if (s.compare(i, 4, "<!--") == 0) {
                const size_t end = s.find("-->", i + 4);
                i = (end == std::string::npos) ? s.size() : end + 3;
                continue;
            }
            if (s.compare(i, 9, "<![CDATA[") == 0) {
                const size_t end = s.find("]]>", i + 9);
                const size_t stop = (end == std::string::npos) ? s.size() : end;
                for (size_t p = i + 9; p < stop;) {
                    uint32_t cp = 0;
                    if (!text::utf8_next(reinterpret_cast<const uint8_t*>(s.data()), stop, p, cp)) {
                        break;
                    }
                    add_cp(chars, cp);
                }
                i = (end == std::string::npos) ? s.size() : end + 3;
                continue;
            }
            if (s.compare(i, 2, "<?") == 0) {
                const size_t end = s.find("?>", i + 2);
                i = (end == std::string::npos) ? s.size() : end + 2;
                continue;
            }
            i = skip_tag(s, i);
            continue;
        }
        if (s[i] == '&') {
            uint32_t cp = 0;
            size_t next = 0;
            if (decode_entity(s, i, cp, next)) {
                add_cp(chars, cp);
                i = next;
                continue;
            }
            add_cp(chars, '&');
            ++i;
            continue;
        }
        uint32_t cp = 0;
        const size_t pos = i;
        if (!text::utf8_next(reinterpret_cast<const uint8_t*>(s.data()), s.size(), i, cp)) {
            i = pos + 1;
            continue;
        }
        add_cp(chars, cp);
    }
}

void add_literal(const char* utf8, std::set<uint32_t>& chars) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(utf8);
    const size_t n = std::strlen(utf8);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        if (!text::utf8_next(p, n, i, cp)) break;
        chars.insert(cp);
    }
}

// ★★ 2026-10-07（审计补充 A1-4）：原来这里的本地 `read_all_bytes`（打不开就 `return {}`）
// 已**删除** —— 读文件只有 `read_file_bytes()` 一份实现（`xml_bytes.h`），且"打不开"必须
// 计入失败。留着两份就会再次分叉。

bool ends_with_xml(const std::string& name) {
    if (name.size() < 4) return false;
    std::string tail = name.substr(name.size() - 4);
    for (char& c : tail) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return tail == ".xml";
}

}  // namespace

std::string charset_to_lines(const std::vector<uint32_t>& chars) {
    std::string out;
    char buf[16];
    for (uint32_t cp : chars) {
        std::snprintf(buf, sizeof(buf), "%X\n", cp);
        out += buf;
    }
    return out;
}

std::vector<uint32_t> required_chars() {
    std::set<uint32_t> chars;
    add_literal(kAsciiChars, chars);
    for (uint32_t cp = kCyrillicBlockFrom; cp <= kCyrillicBlockTo; ++cp) chars.insert(cp);
    add_literal(kAnsiBridge, chars);
    return std::vector<uint32_t>(chars.begin(), chars.end());
}

void strip_japanese_kana(std::set<uint32_t>& chars) {
    for (auto it = chars.begin(); it != chars.end();) {
        const uint32_t cp = *it;
        const bool kana = (cp >= 0x3040 && cp <= 0x30FF) ||   // 平假名 + 片假名
                          (cp >= 0x31F0 && cp <= 0x31FF) ||   // 片假名扩展
                          (cp >= 0xFF66 && cp <= 0xFF9D);     // 半角片假名
        it = kana ? chars.erase(it) : std::next(it);
    }
}


// ★ 2026-11-21：找出**纯空白**的 `<text>` 条目（空格/Tab/NBSP/全角空格…）。
//   X-Ray 载入时会把可裁剪空白裁掉 ⇒ 文本变空 ⇒ `VERIFY_FAILED`。
//   这里只做"报出来"（不改写），样例带文件名与 id，便于定位。
void scan_whitespace_only(const std::string& text, const std::string& file,
                          std::vector<std::string>* out) {
    if (out == nullptr) return;
    const auto is_ws_cp = [](uint32_t cp) {
        // ★ U+00A0（NBSP）是 X-Ray 的合法占位，不是“会被裁空的普通空白”；
        //   把它算进来会在 A.R.E.A 这类原版 NBSP 文本上误报。
        return cp == 0x20 || cp == 0x09 || cp == 0x0A || cp == 0x0D ||
               cp == 0x3000 || cp == 0x2000 || cp == 0x2002 || cp == 0x2003;
    };
    size_t pos = 0;
    while ((pos = text.find("<text", pos)) != std::string::npos) {
        const size_t gt = text.find('>', pos);
        if (gt == std::string::npos) break;
        if (gt > pos && text[gt - 1] == '/') {
            std::string id;
            const size_t window = pos > 240 ? pos - 240 : 0;
            const std::string before = text.substr(window, pos - window);
            const size_t at = before.rfind("id=\"");
            if (at != std::string::npos) {
                const size_t b = at + 4;
                const size_t e = before.find('"', b);
                if (e != std::string::npos) id = before.substr(b, e - b);
            }
            out->push_back(file + "::" + (id.empty() ? "?" : id) + " []");
            pos = gt + 1;
            continue;
        }
        const size_t end = text.find("</text", gt + 1);
        if (end == std::string::npos) break;
        const std::string body = text.substr(gt + 1, end - gt - 1);
        pos = end + 1;
        // 空 body 也算纯空白（X-Ray 会把它裁成空文本）。
        // 解码成码位判断是否全空白
        bool all_ws = true;
        std::string cps;
        size_t i = 0;
        while (i < body.size() && all_ws) {
            uint32_t cp = 0;
            const unsigned char ch = static_cast<unsigned char>(body[i]);
            int extra = 0;
            if (ch < 0x80) { cp = ch; }
            else if ((ch & 0xE0) == 0xC0) { cp = ch & 0x1F; extra = 1; }
            else if ((ch & 0xF0) == 0xE0) { cp = ch & 0x0F; extra = 2; }
            else if ((ch & 0xF8) == 0xF0) { cp = ch & 0x07; extra = 3; }
            else { all_ws = false; break; }
            ++i;
            for (int k = 0; k < extra && i < body.size(); ++k, ++i) {
                cp = (cp << 6) | (static_cast<unsigned char>(body[i]) & 0x3F);
            }
            if (!is_ws_cp(cp)) { all_ws = false; break; }
            char buf[16];
            std::snprintf(buf, sizeof(buf), "U+%04X ", cp);
            cps += buf;
        }
        if (!all_ws) continue;
        // 往前找最近的 id="..."
        std::string id;
        const size_t window = pos > 240 ? pos - 240 : 0;
        const std::string before = text.substr(window, pos - window);
        const size_t at = before.rfind("id=\"");
        if (at != std::string::npos) {
            const size_t b = at + 4;
            const size_t e = before.find('"', b);
            if (e != std::string::npos) id = before.substr(b, e - b);
        }
        out->push_back(file + "::" + (id.empty() ? "?" : id) + " [" + cps + "]");
    }
}

bool extract_chars(const std::string& xml_dir, bool full_cyrillic, CharsetResult& out) {
    out = CharsetResult{};
    std::error_code ec;
    const std::filesystem::path root = core::path_from_utf8(xml_dir);
    if (!std::filesystem::is_directory(root, ec)) return false;

    std::set<uint32_t> chars;
    // ① 起始集合：ASCII/俄文基础 + 完整西里尔块 + ANSI 桥接
    add_literal(kAsciiChars, chars);
    for (uint32_t cp = kCyrillicBlockFrom; cp <= kCyrillicBlockTo; ++cp) chars.insert(cp);
    add_literal(kAnsiBridge, chars);

    // ② 递归收集 .xml（升序，确定性）
    std::vector<std::filesystem::path> files;
    // ★ A1-4 的附带面：枚举出错原来 `break` 掉整轮（**静默截断**语料）⇒ 现在明确报错。
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            out.error = "枚举 xml 目录失败：" + ec.message();
            return false;
        }
        if (!it->is_regular_file(ec)) continue;
        if (ends_with_xml(core::path_to_utf8(it->path().filename()))) files.push_back(it->path());
    }
    if (ec) {
        out.error = "枚举 xml 目录失败：" + ec.message();
        return false;
    }
    std::sort(files.begin(), files.end());

    for (const std::filesystem::path& path : files) {
        ++out.files_scanned;
        std::vector<uint8_t> raw;
        std::string read_error;
        // ★★ 2026-10-07（审计补充 A1-4）：**打不开 ≠ 空文件**。原来这里 `return {}`，
        //   而空字节在解码层必然成功 ⇒ 整份语料的字符被静默丢弃（`files_scanned++` 却
        //   `files_undecodable` 不变）。现在计入 `files_unreadable`（调用方据此拒绝出包）。
        if (!read_file_bytes(core::path_to_utf8(path), raw, read_error)) {
            ++out.files_unreadable;
            out.guessed.push_back(core::path_to_utf8(path.filename()) + "（读不出：" + read_error + "）");
            continue;
        }
        std::string text;
        std::string enc;
        bool trusted = true;
        if (!decode_xml_bytes(raw, text, enc, trusted)) {
            ++out.files_undecodable;
            continue;
        }
        if (!trusted) out.guessed.push_back(core::path_to_utf8(path.filename()));
        scan_xml_texts(text, chars);
        scan_whitespace_only(text, core::path_to_utf8(path.filename()),
                             &out.whitespace_only);
    }

    // ④' 日文层砍掉（用户 2026-09-26）：任何来源的假名都不进字符集
    strip_japanese_kana(chars);

    // ⑤ 并入生僻补集；"复刻旧包"模式再剔除丢失的西里尔
    add_literal(kFontgenExtra, chars);
    if (!full_cyrillic) {
        std::set<uint32_t> lost;
        add_literal(kLostCyrillic, lost);
        for (uint32_t cp : lost) chars.erase(cp);
    }

    out.chars.assign(chars.begin(), chars.end());
    return true;
}

}  // namespace xrkit::engine::font
