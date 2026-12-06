#include "xrkit/core/case_fold.h"
#include "xrkit/engine/text/sniff.h"

#include "xrkit/core/io.h"
#include "xrkit/core/path.h"
#include "xrkit/engine/text/encoding.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace xrkit::engine::text {
namespace {

// 单字节家族统计剖面。
// kSniffByteWeight[b] = log10(Q_ru(b) / Q_we(b))，仅 b >= 0x80 非零。
#include "sniff_profiles.inc"

constexpr size_t kDeclScan = 500;  // XML 声明只扫描前 500 字节

// 统计判定门槛：至少 2 个高位字节，平均对数似然比绝对值不低于 0.15。
constexpr size_t kStatMinEvidence = 2;
constexpr double kStatMargin = 0.15;
// 统计强度达到该值即视为满格。
constexpr double kStatFull = 0.90;
// 只有 XML 声明时使用的置信度。
constexpr double kDeclOnlyConfidence = 0.5;

bool starts_with(const std::vector<uint8_t>& raw, const uint8_t* sig, size_t n) {
    return raw.size() >= n && std::memcmp(raw.data(), sig, n) == 0;
}

bool ascii_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool iequal_at(const std::vector<uint8_t>& raw, size_t pos, const char* word) {
    const size_t n = std::strlen(word);
    if (pos + n > raw.size()) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = static_cast<char>(raw[pos + i]);
        c = xrkit::core::ascii_lower_char(c);
        if (c != word[i]) return false;
    }
    return true;
}

// 在前 500 字节中查找 XML 声明的 encoding 属性。
bool xml_declaration_encoding(const std::vector<uint8_t>& raw, std::string& out) {
    const size_t limit = raw.size() < kDeclScan ? raw.size() : kDeclScan;
    for (size_t i = 0; i + 5 <= limit; ++i) {
        if (!iequal_at(raw, i, "<?xml")) continue;
        // 从 <?xml 之后查找第一个 encoding 属性。
        for (size_t j = i + 5; j < limit; ++j) {
            if (raw[j] == '>') break;  // [^>]* 到此为止
            if (!iequal_at(raw, j, "encoding")) continue;
            size_t k = j + 8;
            while (k < limit && ascii_ws(raw[k])) ++k;
            if (k >= limit || raw[k] != '=') continue;
            ++k;
            while (k < limit && ascii_ws(raw[k])) ++k;
            if (k >= limit || (raw[k] != '"' && raw[k] != '\'')) continue;
            const uint8_t quote = raw[k];
            ++k;
            const size_t begin = k;
            while (k < limit && raw[k] != quote) ++k;
            if (k >= limit) break;
            out.assign(reinterpret_cast<const char*>(raw.data() + begin), k - begin);
            return true;
        }
    }
    return false;
}

// 编码名归一化。
std::string normalize_name(const std::string& in) {
    std::string s = in;
    // strip + lower（Python 的 .strip().lower()）
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) {
        --e;
    }
    s = s.substr(b, e - b);
    for (char& c : s) {
        c = xrkit::core::ascii_lower_char(c);
    }
    if (s == "cp1251" || s == "cp-1251" || s == "windows1251") return kWindows1251;
    if (s == "cp1252" || s == "cp-1252" || s == "windows1252") return kWindows1252;
    if (s == "utf8" || s == "utf-8-sig") return kUtf8;
    return s;
}

// 能按 UTF-8 严格解码且确实含多字节。
bool is_multibyte_utf8(const std::vector<uint8_t>& raw) {
    if (raw.empty()) return false;
    bool has_high = false;
    for (uint8_t b : raw) {
        if (b >= 0x80) {
            has_high = true;
            break;
        }
    }
    if (!has_high) return false;
    std::string text;
    std::string err;
    return decode_strict(kUtf8, raw.data(), raw.size(), text, err);
}

// 严格解码通过才算字节能证实该编码。
bool bytes_fit_encoding(const std::vector<uint8_t>& raw, const std::string& enc) {
    if (enc.empty()) return false;
    std::string text;
    std::string err;
    return decode_strict(enc, raw.data(), raw.size(), text, err);
}

// 单字节家族统计：比较俄语 cp1251 与西欧 cp1252 的字节级似然比。
// 正值偏向俄语，负值偏向西欧；使用高位字节的平均对数似然比作为分数。
struct SingleByteStat {
    bool decisive = false;
    std::string encoding;    // 决定性时的落点
    double score = 0.0;      // 每个高位字节的平均对数似然比
    uint64_t evidence = 0;   // 高位字节数
};

SingleByteStat single_byte_stat(const std::vector<uint8_t>& raw) {
    SingleByteStat st;
    double acc = 0.0;
    for (uint8_t b : raw) {
        if (b < 0x80) continue;
        ++st.evidence;
        acc += static_cast<double>(kSniffByteWeight[b]);
    }
    if (st.evidence == 0) return st;
    st.score = acc / static_cast<double>(st.evidence);
    if (st.evidence < kStatMinEvidence) return st;
    if (std::fabs(st.score) < kStatMargin) return st;
    if (st.score > 0.0) {
        // 俄语假设还必须**字节上成立**：cp1251 的 0x98 是未定义字节，真俄语文件不会有它。
        if (!bytes_fit_encoding(raw, kWindows1251)) return st;
        st.encoding = kWindows1251;
    } else {
        // 西欧：优先 windows-1252；含 cp1252 未定义字节（0x81/0x8D/0x8F/0x90/0x9D）时
        // 退 latin-1 —— 两者对 0xA0..0xFF 是**同一张表**，是同一个家族的宽松写法。
        st.encoding = bytes_fit_encoding(raw, kWindows1252) ? kWindows1252 : kLatin1;
    }
    st.decisive = true;
    return st;
}

// 纯 ASCII 判定：非空、全部小于 0x80、不含 0x7F，且控制字节只能是 09、0A 或 0D。
bool ascii_like(const std::vector<uint8_t>& raw) {
    if (raw.empty()) return false;
    for (uint8_t b : raw) {
        if (b >= 0x80) return false;
        if (b == 0x7F) return false;
        if (b < 0x20 && b != 0x09 && b != 0x0A && b != 0x0D) return false;
    }
    return true;
}

// 统计只适用于单字节家族；声明属于多字节家族时统计必须让路。
bool in_single_byte_family(const std::string& enc) {
    return enc == kWindows1251 || enc == kWindows1252 || enc == kLatin1;
}

}  // namespace

std::string bom_encoding(const std::vector<uint8_t>& raw) {
    // 宽字符 BOM 必须**先长后短**（utf-32 的 BOM 以 utf-16 的 BOM 开头）
    static const uint8_t kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
    if (starts_with(raw, kUtf8Bom, 3)) return kUtf8;
    static const uint8_t kUtf32Le[4] = {0xFF, 0xFE, 0x00, 0x00};
    static const uint8_t kUtf32Be[4] = {0x00, 0x00, 0xFE, 0xFF};
    static const uint8_t kUtf16Le[2] = {0xFF, 0xFE};
    static const uint8_t kUtf16Be[2] = {0xFE, 0xFF};
    if (starts_with(raw, kUtf32Le, 4) || starts_with(raw, kUtf32Be, 4)) return kUtf32;
    if (starts_with(raw, kUtf16Le, 2) || starts_with(raw, kUtf16Be, 2)) return kUtf16;
    return {};
}

const char* sniff_step_label(SniffStep step) {
    switch (step) {
        case SniffStep::Bom:
            return "BOM";
        case SniffStep::MultibyteUtf8:
            return "多字节";
        case SniffStep::Override:
            return "指定";
        case SniffStep::XmlDeclaration:
            return "声明";
        case SniffStep::Statistic:
            return "统计";
        case SniffStep::Default:
            return "默认";
    }
    return "未知";
}

std::string sniff_result_label(const SniffResult& result) {
    const std::string label = sniff_step_label(result.step);
    if (result.encoding.empty()) return label;
    return label + "(" + result.encoding + ")";
}

std::string sniff_flags_label(const SniffResult& result) {
    std::string out;
    const auto add = [&out](const char* text) {
        if (!out.empty()) out += "、";
        out += text;
    };
    if (result.low_confidence) add("低置信");
    if (result.override_decl) add("否决声明");
    return out;
}

// 生成编码判定确认文案；GUI、CLI 和插件统一使用这一份。
std::string sniff_confirm_question(const SniffResult& result, const std::string& path) {
    std::string out = "按判定结果转换这一份吗？";
    if (!path.empty()) out += "\n文件：" + path;
    out += "\n判定：" + sniff_result_label(result);
    if (!result.reason.empty()) out += "\n理由：" + result.reason;
    const std::string flags = sniff_flags_label(result);
    out += "\n标记：" + (flags.empty() ? std::string("（无）") : flags);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", result.confidence);
    out += "\n置信度：" + std::string(buf);
    return out;
}

// 置信度打分（0..1）—— 只由"不确定的那两项"决定（用户口径③）。
//   · 统计决定性 ⇒ 0.6 + 0.4 × min(1, |得分|/0.90)（实测决定性区间 |得分| ∈ [0.21, 0.91]）
//   · 只有声明   ⇒ 0.5（"大多数声明是正确的"，但没证据就不敢满）
//   · 纯 ASCII   ⇒ 1.0（字节规则，确定）
//   · 第 6 步默认 ⇒ 0.0（**纯猜**，同时置 low_confidence）
double stat_confidence(const SingleByteStat& st) {
    const double strength = std::fmin(1.0, std::fabs(st.score) / kStatFull);
    return 0.6 + 0.4 * strength;
}

// 可读的得分（±0.001，日志/理由里用；不用 std::to_string 那 6 位小数）
std::string fmt_score(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%+.3f", v);
    return buf;
}

SniffResult sniff_encoding(const std::vector<uint8_t>& raw, const std::string& override_enc) {
    SniffResult res;

    // 1. BOM 是物理事实，优先于任何猜测（**锁**）
    const std::string bom = bom_encoding(raw);
    if (!bom.empty()) {
        res.step = SniffStep::Bom;
        res.encoding = bom;
        res.reason = "BOM";
        return res;
    }

    // 2. 多字节检查（**锁**：能按 UTF-8 严格解且含 ≥0x80 ⇒ 直接按 utf-8 读）
    if (is_multibyte_utf8(raw)) {
        res.step = SniffStep::MultibyteUtf8;
        res.encoding = kUtf8;
        res.reason = "严格 UTF-8 且含多字节序列";
        return res;
    }

    // 3. 手动指定（**锁**：走到这里说明多字节证据不足，用户选择是最终裁决）
    const std::string manual = normalize_name(override_enc);
    if (!manual.empty() && manual != "auto") {
        res.step = SniffStep::Override;
        res.encoding = manual;
        res.reason = "手动指定";
        return res;
    }

    // 声明与统计共同参与判定。
    // XML 声明中的编码必须能被字节严格解码证实。
    std::string decl;
    const bool has_decl =
        xml_declaration_encoding(raw, decl) && !normalize_name(decl).empty() &&
        bytes_fit_encoding(raw, normalize_name(decl));
    const std::string decl_enc = has_decl ? normalize_name(decl) : std::string();
    res.declared_encoding = decl_enc;

    const SingleByteStat st = single_byte_stat(raw);
    res.stat_evidence = st.evidence;
    res.stat_score = st.score;
    // 短文本统计不可靠，声明与统计冲突时标记为待定，由批处理按多数编码回填。
    res.short_ambiguous =
        has_decl && in_single_byte_family(decl_enc) && st.evidence > 0 &&
        st.evidence < 8 &&
        ((st.decisive && st.encoding != decl_enc) ||
         (!st.decisive && decl_enc == kWindows1252 && st.score > 0.0));

    if (st.decisive) {
        res.confidence = stat_confidence(st);
        // 统计只对单字节家族有裁决权；其它家族由声明决定。
        const bool may_judge_decl = has_decl && in_single_byte_family(decl_enc);
        if (may_judge_decl && decl_enc == st.encoding) {
            // 声明与统计一致时采用声明。
            res.step = SniffStep::XmlDeclaration;
            res.encoding = decl_enc;
            res.reason = "XML 声明（字节已证实；统计一致 " + fmt_score(st.score) + "）";
            return res;
        }
        if (may_judge_decl) {
            // 统计否决声明时必须标记 override_decl。
            res.step = SniffStep::Statistic;
            res.encoding = st.encoding;
            res.override_decl = true;
            res.reason = "统计否决声明 " + decl_enc + " → " + st.encoding + "（逐高位字节似然比 " +
                         fmt_score(st.score) + "，证据 " + std::to_string(st.evidence) + " 字节）";
            return res;
        }
        if (has_decl) {
            // 声明属于其它家族时统计让路，声明生效。
            res.step = SniffStep::XmlDeclaration;
            res.encoding = decl_enc;
            res.confidence = kDeclOnlyConfidence;
            res.reason = "XML 声明（字节已证实；声明属别的家族，统计无权否决）";
            return res;
        }
        res.step = SniffStep::Statistic;
        res.encoding = st.encoding;
        res.reason = "单字节家族统计 " + st.encoding + "（逐高位字节似然比 " +
                     fmt_score(st.score) + "，证据 " + std::to_string(st.evidence) + " 字节）";
        return res;
    }

    // 统计无决定性时采用声明。
    if (has_decl) {
        res.step = SniffStep::XmlDeclaration;
        res.encoding = decl_enc;
        res.confidence = kDeclOnlyConfidence;
        res.reason = st.evidence == 0
                         ? "XML 声明（字节已证实；无高位字节可供统计）"
                         : "XML 声明（字节已证实；统计无决定性 " + fmt_score(st.score) +
                               "，证据 " + std::to_string(st.evidence) + " 字节）";
        return res;
    }

    // 纯 ASCII 的确定性分支。
    if (ascii_like(raw)) {
        res.step = SniffStep::Statistic;
        res.encoding = kAscii;
        res.reason = "纯 ASCII（统计探测的确定性分支）";
        return res;
    }

    // 无法确认时默认 UTF-8，并标记为低置信，仍会要求确认。
    res.step = SniffStep::Default;
    res.encoding = kUtf8;
    res.confidence = 0.0;
    res.low_confidence = true;
    res.reason = "无声明、统计无决定性 ⇒ 无法确认，默认 UTF-8（低置信：" +
                 fmt_score(st.score) + "，证据 " + std::to_string(st.evidence) + " 字节）";
    return res;
}

DecodedBytes decode_bytes(const std::vector<uint8_t>& raw, const std::string& override_enc) {
    DecodedBytes out;
    const std::string manual_name = normalize_name(override_enc);
    const bool manual = !manual_name.empty() && manual_name != "auto";

    bool had_utf8_bom = false;
    std::vector<uint8_t> body = raw;

    if (!manual) {
        // 宽字符 BOM：**剥之前先认**，并把整段字节交给对应 codec（由它自己吃掉 BOM）
        const std::string bom = bom_encoding(raw);
        if (bom == kUtf16 || bom == kUtf32) {
            std::string text;
            std::string err;
            if (decode_strict(bom, raw.data(), raw.size(), text, err)) {
                out.ok = true;
                out.text = std::move(text);
                out.used_encoding = bom;
                out.chars = utf8_codepoint_count(out.text);
                return out;
            }
        }
    }

    {
        static const uint8_t kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
        if (starts_with(body, kUtf8Bom, 3)) {
            had_utf8_bom = true;
            body.erase(body.begin(), body.begin() + 3);
        }
    }

    // 判定只计算一次；实际使用编码与判定结论必须来自同一次结果。
    const SniffResult decided = had_utf8_bom ? SniffResult{} : sniff_encoding(body, override_enc);
    const std::string declared = had_utf8_bom ? std::string(kUtf8) : decided.encoding;
    const std::string& first = declared;
    // 依次尝试既定编码，最后用 latin-1 保底。
    const char* kCandidates[] = {kWindows1251, kWindows1252, kGbk};
    std::vector<std::string> tried;
    tried.push_back(first);
    for (const char* c : kCandidates) {
        if (std::string(c) != first) tried.emplace_back(c);
    }
    for (const std::string& enc : tried) {
        std::string text;
        std::string err;
        if (decode_strict(enc, body.data(), body.size(), text, err)) {
            out.ok = true;
            out.text = std::move(text);
            out.used_encoding = enc;
            out.used_mismatch = (enc != declared);
            out.chars = utf8_codepoint_count(out.text);
            return out;
        }
    }
    // latin-1 保底；任何字节序列都能解码。
    std::string text;
    std::string err;
    decode_strict(kLatin1, body.data(), body.size(), text, err);
    out.ok = true;
    out.text = std::move(text);
    out.used_encoding = kLatin1;
    out.forced = true;
    out.used_mismatch = (declared != kLatin1);
    out.chars = utf8_codepoint_count(out.text);
    return out;
}

DecodedBytes read_text_bytes(const std::string& path, const std::string& override_enc) {
    // 整文件读取使用统一上限。
    std::string text;
    std::string read_error;
    if (!core::read_file_capped(path, text, read_error)) {
        DecodedBytes out;
        out.error = read_error;
        return out;
    }
    const std::vector<uint8_t> raw(text.begin(), text.end());
    return decode_bytes(raw, override_enc);
}

}  // namespace xrkit::engine::text
