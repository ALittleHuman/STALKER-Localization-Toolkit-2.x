#include "xrkit/engine/font/glyph.h"
#include "xrkit/engine/font/metrics.h"

#include "xrkit/engine/text/encoding.h"

#include <array>
#include <set>
#include <string>
#include <vector>

namespace xrkit::engine::font {

const char* cjk_sample() {
    // 样本必须包含简体特有字，避免日文字体因共享字形被误判为中文。
    return "永你好汉化测试这说们书见风";
}

const char* cjk_state_mark(CjkFontState state) {
    switch (state) {
        case CjkFontState::Ok:
            return "✓ 中文";
        case CjkFontState::Japanese:
            return "⚠ 日语字体（缺简体→用繁体）";
        case CjkFontState::Missing:
            return "⚠ 疑似缺字形";
        case CjkFontState::Unknown:
            return "? 检测失败";
    }
    return "? 检测失败";
}

namespace {

std::vector<uint32_t> sample_codepoints() {
    std::vector<uint32_t> out;
    const std::string text = cjk_sample();
    const uint8_t* data = reinterpret_cast<const uint8_t*>(text.data());
    size_t pos = 0;
    uint32_t cp = 0;
    while (pos < text.size() && text::utf8_next(data, text.size(), pos, cp)) {
        out.push_back(cp);
    }
    return out;
}

std::string utf8_of(uint32_t cp) {
    std::string out;
    text::utf8_append(out, cp);
    return out;
}

}  // namespace

CjkFontCheck classify_cjk_font(const std::string& font_path, int pixel_size) {
    CjkFontCheck check;
    const std::vector<uint32_t> cps = sample_codepoints();
    std::set<std::array<int, 4>> boxes;
    bool saw_missing = false;

    // 一次打开字体并批量读取所有样本。
    std::vector<GlyphMaskInfo> infos;
    if (!glyph_mask_infos(font_path, pixel_size, cps, infos) || infos.size() != cps.size()) {
        check.state = CjkFontState::Unknown;
        return check;
    }
    for (size_t i = 0; i < cps.size(); ++i) {
        const GlyphMaskInfo& info = infos[i];
        if (!info.ok) {
            // 检测失败（字体打不开/渲染不了）—— 与"缺字形"**不是一回事**
            check.state = CjkFontState::Unknown;
            return check;
        }
        if (!info.has_ink) {
            // 记录缺字；随后计算可用的繁体替代字形。
            saw_missing = true;
            break;
        }
        boxes.insert({info.x0, info.y0, info.x1, info.y1});
    }

    if (saw_missing) {
        // 统计缺字，并检查字体是否画得出对应的繁体替代字形。
        std::vector<uint32_t> missing_cps;
        std::vector<uint32_t> alt_cps;
        for (size_t i = 0; i < cps.size(); ++i) {
            if (!infos[i].ok || infos[i].has_ink) continue;
            missing_cps.push_back(cps[i]);
            alt_cps.push_back(st_fallback(cps[i]));
        }
        std::vector<GlyphMaskInfo> alt_infos;
        glyph_mask_infos(font_path, pixel_size, alt_cps, alt_infos);
        for (size_t i = 0; i < missing_cps.size(); ++i) {
            const std::string simplified = utf8_of(missing_cps[i]);
            check.missing.push_back(simplified);
            if (alt_cps[i] == 0 || i >= alt_infos.size()) continue;
            const GlyphMaskInfo& alt_info = alt_infos[i];
            if (alt_info.ok && alt_info.has_ink) {
                check.fallbacks[simplified] = utf8_of(alt_cps[i]);
            }
        }
        // 只要存在可用的繁体替代字形，就判为日语字体，否则判为缺字。
        check.state = check.fallbacks.empty() ? CjkFontState::Missing : CjkFontState::Japanese;
        return check;
    }

    // 样本里每个字都画得出 ⇒ 还要看"是不是画什么都一样"（notdef 方块）
    check.state = boxes.size() > 1 ? CjkFontState::Ok : CjkFontState::Missing;
    return check;
}

}  // namespace xrkit::engine::font
