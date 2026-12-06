#pragma once
// 字形位图转 8bpp 的统一实现。
//
// 支持：
//   · MONO：每行 (width + 7) / 8 字节，最高位是最左像素，行步进用 pitch，展开为 0/255；
//   · GRAY：逐行拷贝，行步进用 pitch；
//   · 其它 pixel_mode（LCD、BGRA 等）视为不可读，不能当作空白成功。
//
// 不要改成强制轮廓加载；带内嵌位图的字体应按位图读取。

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace xrkit::engine::font {

// 该 pixel_mode 是否可读为 8bpp。
inline bool bitmap_is_readable(const FT_Bitmap& bm) {
    return bm.buffer != nullptr &&
           (bm.pixel_mode == FT_PIXEL_MODE_GRAY || bm.pixel_mode == FT_PIXEL_MODE_MONO);
}

// 读取 (x, y) 的 8bpp 值；调用方应先检查 bitmap_is_readable。
inline uint8_t bitmap_pixel_8bpp(const FT_Bitmap& bm, int x, int y) {
    const uint8_t* row = bm.buffer + static_cast<std::size_t>(y) * static_cast<std::size_t>(bm.pitch);
    if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) return row[x];
    if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
        const uint8_t byte = row[x >> 3];
        return ((byte >> (7 - (x & 7))) & 1u) != 0 ? 255 : 0;   // MSB 最左
    }
    return 0;
}

// 把位图复制为行主序紧密数组（每行 width 字节，共 height 行）。
// 返回 false 表示 pixel_mode 不可读，调用方不能当作空白成功。
inline bool bitmap_to_gray_tight(const FT_Bitmap& bm, int width, int height,
                                 std::vector<uint8_t>& out) {
    out.clear();
    if (!bitmap_is_readable(bm) || width <= 0 || height <= 0) return false;
    if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) {
        out.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        for (int r = 0; r < height; ++r) {
            const uint8_t* row =
                bm.buffer + static_cast<std::size_t>(r) * static_cast<std::size_t>(bm.pitch);
            std::copy(row, row + width, out.begin() + static_cast<std::size_t>(r) * width);
        }
        return true;
    }
    out.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int r = 0; r < height; ++r) {
        for (int x = 0; x < width; ++x) out.push_back(bitmap_pixel_8bpp(bm, x, r));
    }
    return true;
}

}  // namespace xrkit::engine::font
