#include "xrkit/engine/font/render.h"

#include "xrkit/core/path.h"
#include "xrkit/engine/font/metrics.h"
#include "xrkit/engine/font/resample.h"

#include "bitmap_gray.h"   // MONO/GRAY 转 8bpp 的统一实现

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace xrkit::engine::font {
namespace {

// 定标样本：常用汉字和全角标点。
constexpr const char* kFitSample =
    "永你好汉化测试这说们书见风阳光束类型，。！";

constexpr int kFitExtra = 13;    // `range(size, size + 14)` ⇒ 候选 size..size+13
constexpr int kInkMargin = 4;    // 定标判据：墨迹高 ≤ cell − 4
constexpr int kTexWidths[3] = {2048, 4096, 8192};  // 1024 放不下时逐档硬扩（单图集，不分页）
constexpr int kMaxTexDimension = 8192;              // 引擎/显存上限；超过必须明确失败

// Python 的 `//` 向**下**取整，C++ 的 `/` 向零截断 —— 负数会差 1（-3//2 = -2 而 -3/2 = -1）。
int floor_div(int a, int b) {
    const int q = a / b;
    return ((a % b != 0) && ((a < 0) != (b < 0))) ? q - 1 : q;
}

// Pillow 的 `round()` 是**四舍六入五成双**；`std::nearbyint` 在默认舍入模式下同口径。
int py_round(double x) { return static_cast<int>(std::nearbyint(x)); }

// 把 UTF-8 样本串拆成码位（样本全是常规字符，不走代理对）。
std::vector<uint32_t> sample_cps() {
    std::vector<uint32_t> out;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(kFitSample);
    const size_t n = std::strlen(kFitSample);
    size_t i = 0;
    while (i < n) {
        const uint8_t b = p[i];
        uint32_t cp = 0;
        size_t len = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0) {
            cp = b & 0x1F;
            len = 2;
        } else if ((b & 0xF0) == 0xE0) {
            cp = b & 0x0F;
            len = 3;
        } else {
            cp = b & 0x07;
            len = 4;
        }
        for (size_t k = 1; k < len && i + k < n; ++k) {
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

// 一个字形在布局盒画布上的结果。
// 画布按字体布局盒计算，而不是简单使用 advance 宽和墨迹高。
// 墨迹位置由 bitmap_left、bitmap_top 和 ascent 共同决定；紧致 bbox 丢弃四周全零行列。
struct Raster {
    bool has_ink = false;   // = Pillow 的 `mb is not None`
    int32_t advance = 0;    // 26.6
    int bitmap_top = 0;
    int asc_px = 0;         // `font.getmetrics()[0]`
    int box_y0 = 0;         // 布局盒上边界
    int canvas_w = 0;
    int canvas_h = 0;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // 墨迹的紧致 bbox（画布坐标，右/下开区间）
    std::vector<uint8_t> px;
};

void measure_asc(FT_Face face, Raster& out) {
    // ascender 从 26.6 定点数转换为像素，使用四舍五入。
    out.asc_px = static_cast<int>((face->size->metrics.ascender + 32) >> 6);
}

bool reference_widths_fit(FT_Face face, int size, int S) {
    for (uint32_t cp : reference_width_codepoints()) {
        if (is_block_char(cp)) continue;
        const FT_UInt index = FT_Get_Char_Index(face, cp);
        if (index == 0 || FT_Load_Glyph(face, index, FT_LOAD_DEFAULT) != 0) continue;
        const double adv_px = static_cast<double>(face->glyph->advance.x) / 64.0;
        const int actual = std::max(1, py_round(adv_px / S) + (S > 1 ? 0 : 1));
        const int reference = rect_w_for(size, cp);
        if (reference > 0 && std::abs(reference - actual) > 1) return false;
    }
    return true;
}

// 拉取并栅格化一个字形，按 Pillow 的布局盒搭画布、算紧致 bbox。
void raster_glyph(FT_Face face, FT_UInt index, Raster& out) {
    out = Raster{};
    measure_asc(face, out);
    if (FT_Load_Glyph(face, index, FT_LOAD_DEFAULT) != 0) return;
    out.advance = face->glyph->advance.x;
    if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) return;

    const FT_Bitmap& bm = face->glyph->bitmap;
    const int rows = static_cast<int>(bm.rows);
    const int width = static_cast<int>(bm.width);
    const int left = face->glyph->bitmap_left;
    const int top = face->glyph->bitmap_top;
    out.bitmap_top = top;

    // 计算布局盒；advance 从 26.6 定点数取整像素。
    const int adv_px = static_cast<int>(out.advance >> 6);
    const int ink_left = std::min(0, left);
    const int ink_right = std::max(adv_px, left + width);
    const int ink_top = out.asc_px - top;                       // 以 ascent 线为 0、向下为正
    const int ink_top_y0 = std::min(out.asc_px, ink_top);
    const int ink_bottom = std::max(out.asc_px, ink_top + rows);

    out.box_y0 = ink_top_y0;
    out.canvas_w = ink_right - ink_left;
    out.canvas_h = ink_bottom - ink_top_y0;
    if (out.canvas_w <= 0 || out.canvas_h <= 0) return;
    out.px.assign(static_cast<size_t>(out.canvas_w) * static_cast<size_t>(out.canvas_h), 0);

    const int pen_x = left - ink_left;
    const int pen_y = ink_top - ink_top_y0;
    // 内嵌 MONO 位图也要识别；位图转换统一使用 bitmap_gray.h。
    std::vector<uint8_t> tight;
    if (bitmap_to_gray_tight(bm, width, rows, tight)) {
        for (int r = 0; r < rows; ++r) {
            const int y = pen_y + r;
            if (y < 0 || y >= out.canvas_h) continue;
            const uint8_t* src = tight.data() + static_cast<size_t>(r) * static_cast<size_t>(width);
            for (int c = 0; c < width; ++c) {
                const int x = pen_x + c;
                if (x < 0 || x >= out.canvas_w) continue;
                out.px[static_cast<size_t>(y) * static_cast<size_t>(out.canvas_w) +
                       static_cast<size_t>(x)] = src[c];
            }
        }
    }

    // 计算画布上非零像素的紧致 bbox，裁掉四周全零行和列。
    int min_x = out.canvas_w, max_x = -1, min_y = out.canvas_h, max_y = -1;
    for (int y = 0; y < out.canvas_h; ++y) {
        const uint8_t* row = out.px.data() + static_cast<size_t>(y) * out.canvas_w;
        for (int x = 0; x < out.canvas_w; ++x) {
            if (row[x] == 0) continue;
            min_x = std::min(min_x, x);
            max_x = std::max(max_x, x);
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
        }
    }
    if (max_x < 0) return;
    out.has_ink = true;
    out.x0 = min_x;
    out.y0 = min_y;
    out.x1 = max_x + 1;
    out.y1 = max_y + 1;
}

// 将渲染字号放大到字形填满格子，同时不越过格子或与相邻字相碰。
int fit_render_size(FT_Face face, int size, bool x2, bool use_reference_widths,
                    bool legacy_baseline, const std::vector<uint32_t>& chars) {
    const int S = x2 ? 2 : 1;
    const int cell_h = cell_height_for(size);
    const std::vector<uint32_t> sample = sample_cps();
    int best = size;
    for (int cand = size; cand <= size + kFitExtra; ++cand) {
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(cand * S)) != 0) break;
        Raster probe;
        measure_asc(face, probe);
        const int asc = probe.asc_px;
        const int desc = static_cast<int>((-face->size->metrics.descender + 32) >> 6);
        const int vshift = std::max(0, cell_h - floor_div(asc + desc, S));
        int measured = 0;
        bool too_big = false;
        for (uint32_t cp : sample) {
            Raster r;
            raster_glyph(face, FT_Get_Char_Index(face, cp), r);
            if (!r.has_ink) continue;  // 缺字形：跳过（不参与定标）
            ++measured;
            const int ih = (r.y1 - r.y0) / S;
            const int iw = (r.x1 - r.x0) / S;
            int raw = (use_reference_widths || is_block_char(cp)) ? rect_w_for(size, cp) : -1;
            if (raw < 0) {
                const double adv_px = static_cast<double>(r.advance) / 64.0;
                raw = std::max(1, py_round(adv_px / S) + 1);
            }
            const int rw = (raw >= 0) ? std::min(raw, cell_h) : -1;
            if (ih > cell_h - kInkMargin || (rw >= 0 && iw > rw)) {
                too_big = true;
                break;
            }
        }
        if (!too_big && !legacy_baseline) {
            int min_top = 1 << 30;
            int max_bottom = 0;
            for (uint32_t cp : chars) {
                Raster r;
                raster_glyph(face, FT_Get_Char_Index(face, cp), r);
                if (!r.has_ink) {
                    const uint32_t alt = st_fallback(cp);
                    if (alt != 0) raster_glyph(face, FT_Get_Char_Index(face, alt), r);
                }
                if (!r.has_ink) continue;
                const int ih = (r.y1 - r.y0) / S;
                const int top = floor_div(r.box_y0, S) + vshift;
                min_top = std::min(min_top, top);
                max_bottom = std::max(max_bottom, top + ih);
            }
            if (max_bottom - min_top > cell_h) {
                too_big = true;
            }
        }
        if (too_big || measured == 0) break;
        best = cand;
    }
    return best;
}

// DDS legacy 头：128 字节，无 DX10 头。
void append_dds_header(std::vector<uint8_t>& out, int w, int h, bool fmt_8888) {
    auto put32 = [&out](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };
    const uint32_t pitch = fmt_8888 ? static_cast<uint32_t>(w) * 4u : static_cast<uint32_t>(w);
    const uint32_t flags = 0x1007;
    out.push_back('D');
    out.push_back('D');
    out.push_back('S');
    out.push_back(' ');
    put32(124);                 // size
    put32(flags);               // flags
    put32(static_cast<uint32_t>(h));
    put32(static_cast<uint32_t>(w));
    put32(pitch);
    put32(0);                   // depth
    put32(0);                   // mipmap count
    out.insert(out.end(), 44, 0);
    if (fmt_8888) {             // pf: size=32, flags=0x41, fourcc=0, bits=32, RGBA masks
        put32(32);
        put32(0x41);
        put32(0);
        put32(32);
        put32(0x00FF0000);
        put32(0x0000FF00);
        put32(0x000000FF);
        put32(0xFF000000);
    } else {                    // pf: size=32, flags=0x2, fourcc=0, bits=8, alpha=0xFF
        put32(32);
        put32(0x2);
        put32(0);
        put32(8);
        put32(0);
        put32(0);
        put32(0);
        put32(0xFF);
    }
    put32(0x1000);              // caps
    out.insert(out.end(), 16, 0);
}

std::string format_ini_line(uint32_t cp, int x, int y, int x2, int y2) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%05u= %d, %d, %d, %d", cp, x, y, x2, y2);
    return std::string(buf);
}

}  // namespace

std::string to_windows_newlines(const std::string& text) {
    // Python 文本模式（`open(..., "w")`，newline=None）在 Windows 上把**每一个** `\n`
    // 翻成 `\r\n` —— 不是"已经是 CRLF 就跳过"。照同样的语义做。
    std::string out;
    out.reserve(text.size() + text.size() / 16 + 8);
    for (char c : text) {
        if (c == '\n') out.push_back('\r');
        out.push_back(c);
    }
    return out;
}

// ── 字体自检（出包前的守卫）────────────────────────────────────────────
namespace {

// 一次打开字体，复用同一个 FT_Face（逐字自检要问 3000+ 个字符，逐次开字体太浪费）。
struct FontProbe {
    FT_Library lib = nullptr;
    FT_Face face = nullptr;
    std::string native;

    FontProbe(const std::string& font_path, int pixel_size) {
        if (FT_Init_FreeType(&lib) != 0) return;
        // 与 glyph.cpp 同口径：FreeType 要"本地编码的路径"（UTF-8 → 宽字符 → UTF-8）
        native = core::path_to_utf8(core::path_from_utf8(font_path));
        if (FT_New_Face(lib, native.c_str(), 0, &face) != 0) {
            face = nullptr;
            return;
        }
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixel_size)) != 0) {
            FT_Done_Face(face);
            face = nullptr;
        }
    }
    ~FontProbe() {
        if (face != nullptr) FT_Done_Face(face);
        if (lib != nullptr) FT_Done_FreeType(lib);
    }
    bool ok() const { return face != nullptr; }
};

// 掩码画布的字节内容，行距等于画布宽度。
void mask_bytes(FT_Face face, uint32_t cp, std::vector<uint8_t>& out) {
    Raster r;
    raster_glyph(face, FT_Get_Char_Index(face, cp), r);
    out = std::move(r.px);
}

}  // namespace

std::vector<uint32_t> font_missing_chars(const std::string& font_path,
                                         const std::vector<uint32_t>& chars) {
    FontProbe probe(font_path, 24);  // 固定 24px 取样
    std::vector<uint32_t> miss;
    if (!probe.ok()) return miss;
    std::vector<uint8_t> ref;
    mask_bytes(probe.face, 0xE000, ref);

    auto is_notdef = [&](uint32_t cp) {
        std::vector<uint8_t> got;
        mask_bytes(probe.face, cp, got);
        if (got != ref) return false;
        const uint32_t alt = st_fallback(cp);
        if (alt != 0) {
            std::vector<uint8_t> alt_bytes;
            mask_bytes(probe.face, alt, alt_bytes);
            return alt_bytes == ref;
        }
        return true;
    };

    // 按类别成组抽样：**整组都是 .notdef** 才判定该类别缺失
    std::vector<std::vector<uint32_t>> groups;
    auto take = [&](auto pred, int want) {
        std::vector<uint32_t> group;
        for (uint32_t cp : chars) {
            if (!pred(cp)) continue;
            group.push_back(cp);
            if (static_cast<int>(group.size()) >= want) break;
        }
        return group;
    };
    std::vector<uint32_t> cjk = take([](uint32_t c) { return c >= 0x4E00 && c <= 0x9FFF; }, 3);
    if (cjk.empty()) cjk = take([](uint32_t c) { return c >= 0x3400 && c <= 0x4DBF; }, 3);
    if (cjk.empty()) cjk = take([](uint32_t c) { return c >= 0x3000 && c <= 0x30FF; }, 3);
    if (cjk.empty()) cjk = take([](uint32_t c) { return is_block_char(c); }, 3);
    const std::vector<uint32_t> cyr =
        take([](uint32_t c) { return c >= 0x0400 && c <= 0x04FF; }, 3);
    if (!cjk.empty()) groups.push_back(cjk);
    if (!cyr.empty()) groups.push_back(cyr);
    for (uint32_t cp : chars) {
        if (cp == 'A') {
            groups.push_back({cp});
            break;
        }
    }
    if (groups.empty()) {
        for (size_t i = 0; i < chars.size() && i < 3; ++i) groups.push_back({chars[i]});
    }
    for (const std::vector<uint32_t>& group : groups) {
        bool all_missing = true;
        for (uint32_t cp : group) {
            if (!is_notdef(cp)) {
                all_missing = false;
                break;
            }
        }
        if (all_missing) miss.insert(miss.end(), group.begin(), group.end());
    }
    return miss;
}

std::vector<uint32_t> font_unrenderable(const std::string& font_path,
                                        const std::vector<uint32_t>& chars) {
    FontProbe probe(font_path, 24);
    std::vector<uint32_t> out;
    if (!probe.ok()) return out;
    std::vector<uint8_t> ref;
    mask_bytes(probe.face, 0xE000, ref);
    for (uint32_t cp : chars) {
        std::vector<uint8_t> got;
        mask_bytes(probe.face, cp, got);
        if (got != ref) continue;  // 画得出，不缺
        const uint32_t alt = st_fallback(cp);
        if (alt != 0) {
            std::vector<uint8_t> alt_bytes;
            mask_bytes(probe.face, alt, alt_bytes);
            if (alt_bytes != ref) continue;  // 繁体顶得住，不算缺
        }
        out.push_back(cp);
    }
    return out;
}


// 可变字体设置 wght 轴，取值范围 100..900。
//   静态字体没有轴 ⇒ 直接跳过（msyhbd 之类不受影响）。
void apply_variation_weight(FT_Library lib, FT_Face face, int weight) {
    if (weight <= 0 || !FT_HAS_MULTIPLE_MASTERS(face)) return;
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) != 0 || mm == nullptr) return;
    std::vector<FT_Fixed> coords(static_cast<size_t>(mm->num_axis));
    for (FT_UInt i = 0; i < mm->num_axis; ++i) coords[i] = mm->axis[i].def;
    for (FT_UInt i = 0; i < mm->num_axis; ++i) {
        if (mm->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
            const int clamped = weight < static_cast<int>(mm->axis[i].minimum >> 16)
                                    ? static_cast<int>(mm->axis[i].minimum >> 16)
                                    : (weight > static_cast<int>(mm->axis[i].maximum >> 16)
                                           ? static_cast<int>(mm->axis[i].maximum >> 16)
                                           : weight);
            coords[i] = static_cast<FT_Fixed>(clamped) << 16;
        }
    }
    FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords.data());
    FT_Done_MM_Var(lib, mm);
}

bool render_font(const std::string& font_path, const std::vector<uint32_t>& chars,
                 int render_size, bool x2, const std::string& fmt, FontProduct& out,
                 int weight, bool legacy_baseline) {
    out = FontProduct{};
    if (chars.empty()) {
        out.error = "字符集为空";
        return false;
    }
    if (fmt != "8888" && fmt != "A8") {
        out.error = "未知 DDS 格式：" + fmt;
        return false;
    }
    // 先检查 render_size 和 cell 高度，避免后续按 cell 高度计算网格时除零。
    // 参数非法时直接返回错误，不依赖字体能否打开。
    const int cell_h_guard = cell_height_for(render_size);
    if (render_size <= 0 || cell_h_guard <= 0 || cell_h_guard > 1024) {
        out.error = "渲染字号超出可渲染域：render_size=" + std::to_string(render_size) +
                    " ⇒ cell_h=" + std::to_string(cell_h_guard) +
                    "（要求 1 <= cell_h <= 1024，否则行带网格会除零）";
        return false;
    }

    const std::string native = core::path_to_utf8(core::path_from_utf8(font_path));
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        out.error = "FreeType 初始化失败";
        return false;
    }
    struct LibGuard {
        FT_Library l;
        ~LibGuard() { FT_Done_FreeType(l); }
    } lib_guard{lib};

    FT_Face face = nullptr;
    if (FT_New_Face(lib, native.c_str(), 0, &face) != 0) {
        out.error = "字体打不开：" + font_path;
        return false;
    }
    struct FaceGuard {
        FT_Face f;
        ~FaceGuard() { FT_Done_Face(f); }
    } face_guard{face};
    apply_variation_weight(lib, face, weight);
    const int S = x2 ? 2 : 1;  // x2 档先放大渲染，最后再降采样
    const int cell_h = cell_height_for(render_size);
    // 固定宽度表只适用于与参照字体 metrics 相符的静态字体；
    // 可变字体和字宽表失配的静态字体改用当前实例的实际 advance。
    bool use_reference_widths = false;
    int fitted = 0;
    if (FT_HAS_MULTIPLE_MASTERS(face)) {
        fitted = fit_render_size(face, render_size, x2, false, legacy_baseline, chars);
    } else if (face->num_fixed_sizes > 0) {
        // 内嵌位图 strike 的兼容路径保留旧参照宽度表。
        use_reference_widths = true;
        fitted = fit_render_size(face, render_size, x2, true, legacy_baseline, chars);
    } else {
        fitted = fit_render_size(face, render_size, x2, true, legacy_baseline, chars);
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(fitted * S)) != 0) {
            out.error = "设置渲染字号失败";
            return false;
        }
        use_reference_widths = reference_widths_fit(face, render_size, S);
        if (!use_reference_widths) {
            fitted = fit_render_size(face, render_size, x2, false, legacy_baseline, chars);
        }
    }
    out.fitted_size = fitted;
    if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(fitted * S)) != 0) {
        out.error = "设置渲染字号失败";
        return false;
    }
    Raster probe;
    measure_asc(face, probe);
    const int asc = probe.asc_px;
    const int desc = static_cast<int>((-face->size->metrics.descender + 32) >> 6);
    const int vshift = std::max(0, cell_h - floor_div(asc + desc, S));

    // 画布宽：1024 → 2048 → 4096 → 8192（单图集硬扩；不做多页/降字号）
    int tex_w = 1024;
    int slots = tex_w / cell_h;
    int rows_n = (static_cast<int>(chars.size()) + slots - 1) / slots;
    for (int candidate : kTexWidths) {
        if (rows_n * cell_h - 1 <= tex_w) break;
        tex_w = candidate;
        slots = tex_w / cell_h;
        rows_n = (static_cast<int>(chars.size()) + slots - 1) / slots;
    }
    if (rows_n * cell_h - 1 > tex_w) {
        out.error = "字库放不下这么多字符（宽 " + std::to_string(tex_w) + "）";
        return false;
    }
    const int max_y = rows_n * cell_h;
    int tex_h = 16;
    while (tex_h < std::max(1, max_y)) tex_h *= 2;
    if (tex_w > kMaxTexDimension || tex_h > kMaxTexDimension) {
        out.error = "图集尺寸超限：" + std::to_string(tex_w) + "×" + std::to_string(tex_h) +
                    "（上限 " + std::to_string(kMaxTexDimension) + "，单图集无法分页）";
        return false;
    }
    const std::uint64_t pixels = static_cast<std::uint64_t>(tex_w) *
                                 static_cast<std::uint64_t>(tex_h);
    if (pixels == 0 || pixels > static_cast<std::uint64_t>(kMaxTexDimension) *
                                   static_cast<std::uint64_t>(kMaxTexDimension)) {
        out.error = "图集像素数超限";
        return false;
    }

    std::vector<uint8_t> canvas(static_cast<size_t>(tex_w) * static_cast<size_t>(tex_h), 0);
    std::vector<std::string> ini_lines;
    ini_lines.reserve(chars.size());
    std::vector<Raster> rasters(chars.size());
    std::vector<uint32_t> used_cps(chars.size());
    int min_top = 1 << 30;
    int max_bottom = 0;
    for (size_t i = 0; i < chars.size(); ++i) {
        used_cps[i] = chars[i];
        Raster& r = rasters[i];
        raster_glyph(face, FT_Get_Char_Index(face, chars[i]), r);
        if (!r.has_ink) {
            const uint32_t alt = st_fallback(chars[i]);
            if (alt != 0) {
                Raster alt_r;
                raster_glyph(face, FT_Get_Char_Index(face, alt), alt_r);
                if (alt_r.has_ink) {
                    r = alt_r;
                    used_cps[i] = alt;
                    out.substituted.emplace_back(chars[i], alt);
                }
            }
        }
        if (!r.has_ink) continue;
        const int top = floor_div(r.box_y0, S) + vshift;
        min_top = std::min(min_top, top);
        max_bottom = std::max(max_bottom, top + (r.y1 - r.y0) / S);
    }

    // x2 的字形先按 2× 渲染再降采样；布局宽度和左侧 bearing 要用逻辑字号实测，
    // 不能把 2× 的像素 bbox 直接整除 2 —— 半像素被截掉会让部分英文字形左侧少 1px。
    std::vector<int> logical_adv(chars.size(), 0);
    std::vector<int> logical_left(chars.size(), 0);
    std::vector<int> logical_w(chars.size(), 0);
    if (S > 1 && !legacy_baseline) {
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(fitted)) != 0) {
            out.error = "设置逻辑字号失败";
            return false;
        }
        for (size_t i = 0; i < chars.size(); ++i) {
            Raster m;
            raster_glyph(face, FT_Get_Char_Index(face, used_cps[i]), m);
            if (m.advance > 0) logical_adv[i] = m.advance;
            if (m.has_ink) {
                logical_left[i] = m.x0;
                logical_w[i] = m.x1 - m.x0;
            }
        }
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(fitted * S)) != 0) {
            out.error = "恢复超采样字号失败";
            return false;
        }
    }
    const int overflow = std::max(0, max_bottom - cell_h);
    const int baseline_shift =
        legacy_baseline ? 0
                        : (min_top < 0 ? -min_top
                                       : -std::min(overflow, std::max(0, min_top)));

    for (size_t i = 0; i < chars.size(); ++i) {
        const uint32_t cp = chars[i];
        const int col = static_cast<int>(i) % slots;
        const int row = static_cast<int>(i) / slots;
        const int y = row * cell_h;

        Raster& r = rasters[i];
        const bool use_logical = S > 1 && !legacy_baseline && logical_adv[i] > 0;

        // 推进宽度：优先查表；表外使用字体 advance，最后封顶到 cell 高度。
        int raw = (use_reference_widths || is_block_char(cp))
                      ? rect_w_for(render_size, cp)
                      : -1;
        if (raw < 0) {
            const double adv_px =
                static_cast<double>(use_logical ? logical_adv[i] : r.advance) / 64.0;
            raw = std::max(1, py_round(adv_px / (use_logical ? 1 : S)) + 1);
        }
        const int rw0 = std::min(raw, cell_h);

        int gw = 0;
        int gh = 0;
        int left0 = 0;
        if (r.has_ink) {
            gh = (r.y1 - r.y0) / S;
            if (use_logical) {
                gw = logical_w[i];
                left0 = logical_left[i];
            } else {
                gw = (r.x1 - r.x0) / S;
                left0 = r.x0 / S;
            }
        }
        BoxResult box = adjudicate_box(cp, rw0, left0, gw, cell_h);
        // 小写 j 的右 bearing 本是负的；位图不能越出槽位，补 1px 右留白。
        if (!legacy_baseline && cp == 'j' && box.rw < cell_h) ++box.rw;
        const int x = col * cell_h + (cell_h - rw0) / 2 + left0 - box.pl;
        ini_lines.push_back(format_ini_line(cp, x, y, x + box.rw, y + cell_h));
        if (std::getenv("XRKIT_FONT_DEBUG") != nullptr) {
            std::fprintf(stderr,
                         "[dbg] cp=%u x2=%d rw0=%d canvas=%dx%d mb=(%d,%d,%d,%d) "
                         "gw=%d gh=%d left0=%d pl=%d rw=%d gwd=%d\n",
                         cp, S, rw0, r.canvas_w, r.canvas_h, r.x0, r.y0, r.x1, r.y1,
                         gw, gh, left0, box.pl, box.rw, box.gw_draw);
        }

        if (!r.has_ink || box.gw_draw < 1 || gh < 1) continue;

        // 裁出紧致墨迹；S>1 时按 LANCZOS 缩放到目标尺寸。
        const int ink_w = r.x1 - r.x0;
        const int ink_h = r.y1 - r.y0;
        std::vector<uint8_t> glyph(static_cast<size_t>(ink_w) * static_cast<size_t>(ink_h));
        for (int rr = 0; rr < ink_h; ++rr) {
            std::memcpy(&glyph[static_cast<size_t>(rr) * ink_w],
                        &r.px[static_cast<size_t>(r.y0 + rr) * r.canvas_w + r.x0],
                        static_cast<size_t>(ink_w));
        }
        int glyph_w = ink_w;
        int glyph_h = ink_h;
        if (S > 1 && box.gw_draw != ink_w) {
            std::vector<uint8_t> resized(static_cast<size_t>(box.gw_draw) *
                                         static_cast<size_t>(gh));
            resample_lanczos_8bpc(glyph.data(), ink_w, ink_h, resized.data(), box.gw_draw, gh);
            glyph.swap(resized);
            glyph_w = box.gw_draw;
            glyph_h = gh;
        }

        // 纵向：所有字形共用一个基线；装不下时整体上移，不能只移下伸部字形。
        int top = floor_div(r.box_y0, S) + vshift + baseline_shift;
        if (legacy_baseline && top + gh > cell_h) top -= (top + gh - cell_h);
        int src_y0 = 0;
        int keep = glyph_h;
        const int clip_top = std::max(0, -top);
        const int clip_bot = std::max(0, top + glyph_h - cell_h);
        if (clip_top != 0 || clip_bot != 0) {
            ++out.clipped;
            keep = glyph_h - clip_top - clip_bot;
            if (keep < 1) continue;
            src_y0 += clip_top;
            top += clip_top;
        }
        // S=1 且没触发裁剪时贴的是**原始**墨迹宽（`ink_draw_w` 只影响 S>1 的压宽与守卫）；
        // 发生裁剪时只保留从 clip_top 开始的 keep 行，宽度使用绘制宽度。
        const int draw_x = x + box.pl;
        const int draw_y = y + top;
        const int paste_w = (clip_top != 0 || clip_bot != 0)
                                ? std::min(box.gw_draw, glyph_w)
                                : glyph_w;
        for (int rr = 0; rr < keep; ++rr) {
            const int dy = draw_y + rr;
            if (dy < 0 || dy >= tex_h) continue;
            const uint8_t* src = glyph.data() + static_cast<size_t>(src_y0 + rr) * glyph_w;
            uint8_t* dst = canvas.data() + static_cast<size_t>(dy) * tex_w;
            for (int cc = 0; cc < paste_w; ++cc) {
                const int dx = draw_x + cc;
                if (dx < 0 || dx >= tex_w) continue;
                dst[dx] = src[cc];
            }
        }
    }

    // ini 正文使用 LF，落盘时统一转换为 CRLF。
    out.ini = "[mb_symbol_coords]\nheight=" + std::to_string(cell_h) + "\n";
    for (const std::string& line : ini_lines) {
        out.ini += line;
        out.ini += "\n";
    }

    out.tex_w = tex_w;
    out.tex_h = tex_h;
    out.max_y = max_y;
    append_dds_header(out.dds, tex_w, tex_h, fmt == "8888");
    if (fmt == "8888") {
        out.dds.reserve(out.dds.size() + canvas.size() * 4);
        for (uint8_t v : canvas) {
            out.dds.push_back(v);
            out.dds.push_back(v);
            out.dds.push_back(v);
            out.dds.push_back(v);
        }
    } else {
        out.dds.insert(out.dds.end(), canvas.begin(), canvas.end());
    }
    return true;
}

}  // namespace xrkit::engine::font


namespace {
// 本 TU 的 UTF-8 解码（与 sample_cps 同一读法；预览文本允许任意字符）
std::vector<uint32_t> decode_utf8_text(const std::string& text) {
    std::vector<uint32_t> out;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t b = p[i];
        uint32_t cp = 0;
        size_t len = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0) {
            cp = b & 0x1F; len = 2;
        } else if ((b & 0xF0) == 0xE0) {
            cp = b & 0x0F; len = 3;
        } else {
            cp = b & 0x07; len = 4;
        }
        for (size_t k = 1; k < len && i + k < n; ++k) cp = (cp << 6) | (p[i + k] & 0x3F);
        out.push_back(cp);
        i += len;
    }
    return out;
}
}  // namespace

namespace xrkit::engine::font {

// 文本样张与预览，复用本文件的 raster_glyph。
FontVariationInfo font_variation_info(const std::string& font_path) {
    FontVariationInfo out;
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        out.error = "FreeType 起不来";
        return out;
    }
    struct LibGuard {
        FT_Library lib;
        ~LibGuard() { if (lib) FT_Done_FreeType(lib); }
    } guard{lib};
    FT_Face face = nullptr;
    // FreeType 使用本机路径；不要直接把 UTF-8 路径传给 c_str。
    const std::string native = core::path_to_utf8(core::path_from_utf8(font_path));
    if (FT_New_Face(lib, native.c_str(), 0, &face) != 0) {
        out.error = "字体打不开";
        return out;
    }
    struct FaceGuard {
        FT_Face face;
        ~FaceGuard() { if (face) FT_Done_Face(face); }
    } face_guard{face};
    out.ok = true;
    if (!FT_HAS_MULTIPLE_MASTERS(face)) return out;
    out.variable = true;
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) != 0 || mm == nullptr) {
        out.error = "读不到可变字体轴";
        return out;
    }
    for (FT_UInt i = 0; i < mm->num_axis; ++i) {
        if (mm->axis[i].tag != FT_MAKE_TAG('w', 'g', 'h', 't')) continue;
        out.has_wght = true;
        out.wght_min = static_cast<int>(mm->axis[i].minimum >> 16);
        out.wght_default = static_cast<int>(mm->axis[i].def >> 16);
        out.wght_max = static_cast<int>(mm->axis[i].maximum >> 16);
        break;
    }
    FT_Done_MM_Var(lib, mm);
    return out;
}

TextSample render_text_sample(const std::string& font_path, const std::string& utf8_text,
                              int pixel_size, const std::string& out_ppm, int weight) {
    TextSample out;
    if (pixel_size <= 4) {
        out.error = "字号太小";
        return out;
    }
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        out.error = "FreeType 起不来";
        return out;
    }
    struct LibGuard {
        FT_Library lib;
        ~LibGuard() { if (lib) FT_Done_FreeType(lib); }
    } guard{lib};
    FT_Face face = nullptr;
    const std::string native = core::path_to_utf8(core::path_from_utf8(font_path));
    if (FT_New_Face(lib, native.c_str(), 0, &face) != 0) {
        out.error = "字体打不开";
        return out;
    }
    struct FaceGuard {
        FT_Face face;
        ~FaceGuard() { if (face) FT_Done_Face(face); }
    } face_guard{face};
    apply_variation_weight(lib, face, weight);
    if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixel_size)) != 0) {
        out.error = "字号设置失败";
        return out;
    }

    // 先量：一次遍历拿宽度与缺字
    std::vector<uint32_t> cps = decode_utf8_text(utf8_text);
    struct Cell { uint32_t cp; int advance; int pen_x; };
    std::vector<Cell> cells;
    int pen = 0;
    Raster probe;
    measure_asc(face, probe);
    const int asc = probe.asc_px;
    const int desc = static_cast<int>((face->size->metrics.descender + 32) >> 6);
    for (uint32_t cp : cps) {
        FT_UInt index = FT_Get_Char_Index(face, cp);
        Raster r;
        raster_glyph(face, index, r);
        // 只有字体中不存在该码位（index == 0）才算缺字；空格没有墨迹不算缺字。
        if (index == 0) {
            ++out.missing;
            // 记录具体缺失码位，去重并保持出现顺序。
            if (std::find(out.missing_chars.begin(), out.missing_chars.end(), cp) ==
                out.missing_chars.end()) {
                out.missing_chars.push_back(cp);
            }
        }
        int advance = r.advance >> 6;
        if (advance <= 0) advance = pixel_size / 2 + 1;
        cells.push_back({cp, advance, pen});
        pen += advance;
    }
    const int pad = 6;
    out.width = pen + pad * 2;
    out.height = (asc - desc) + pad * 2;
    if (out.width <= pad * 2 || out.height <= pad * 2) {
        out.error = "空文本";
        return out;
    }
    std::vector<uint8_t> canvas(static_cast<size_t>(out.width) * out.height * 3, 0x10);

    for (const Cell& cell : cells) {
        Raster r;
        raster_glyph(face, FT_Get_Char_Index(face, cell.cp), r);
        if (!r.has_ink) continue;
        // 墨迹画布顶部相对 ascent 线向下偏移 box_y0，按同一基线放置。
        const int pen_y = pad + r.box_y0;
        for (int y = 0; y < r.canvas_h; ++y) {
            const uint8_t* row = r.px.data() + static_cast<size_t>(y) * r.canvas_w;
            const int ty = pen_y + y;
            if (ty < 0 || ty >= out.height) continue;
            for (int x = 0; x < r.canvas_w; ++x) {
                const int tx = pad + cell.pen_x + x;
                if (tx < 0 || tx >= out.width) continue;
                const uint8_t a = row[x];
                if (a == 0) continue;
                uint8_t* dst = canvas.data() + (static_cast<size_t>(ty) * out.width + tx) * 3;
                for (int ch = 0; ch < 3; ++ch) {
                    dst[ch] = static_cast<uint8_t>((dst[ch] * (255 - a) + 235 * a) / 255);
                }
            }
        }
    }

    std::ofstream file(core::path_from_utf8(out_ppm), std::ios::binary | std::ios::trunc);
    if (!file) {
        out.error = "写不出文件";
        return out;
    }
    file << "P6\n" << out.width << " " << out.height << "\n255\n";
    file.write(reinterpret_cast<const char*>(canvas.data()),
               static_cast<std::streamsize>(canvas.size()));
    out.ok = static_cast<bool>(file);
    if (!out.ok) out.error = "写入失败";
    return out;
}
}  // namespace xrkit::engine::font
