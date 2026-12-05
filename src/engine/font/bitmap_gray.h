#pragma once

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace xrkit::engine::font {

// 这个 pixel_mode 能不能被本函数读成 8bpp（判据与展开逻辑**同一份**，不许两处各判一套）。
inline bool bitmap_is_readable(const FT_Bitmap& bm) {
    return bm.buffer != nullptr &&
           (bm.pixel_mode == FT_PIXEL_MODE_GRAY || bm.pixel_mode == FT_PIXEL_MODE_MONO);
}

// 取 (x, y) 处的 8bpp 值；**调用方必须先过 `bitmap_is_readable`**（不可读时返回 0 只作兜底）。
inline uint8_t bitmap_pixel_8bpp(const FT_Bitmap& bm, int x, int y) {
    const uint8_t* row = bm.buffer + static_cast<std::size_t>(y) * static_cast<std::size_t>(bm.pitch);
    if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) return row[x];
    if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
        const uint8_t byte = row[x >> 3];
        return ((byte >> (7 - (x & 7))) & 1u) != 0 ? 255 : 0;   // MSB 最左
    }
    return 0;
}

// 把整张位图铺成**行主序紧密数组**（每行 `width` 字节，共 `height` 行）。
// 返回 false ⇔ `pixel_mode` 读不了（调用方照旧"没有可读像素"，别当空白成功）。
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
