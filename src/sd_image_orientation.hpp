#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace sd {

// TIFF and EXIF use the same eight orientations. Normalize before any
// geometric processing, keeping physical pixel sizes on the correct axes.
inline void orient_gray(std::vector<uint8_t>& gray, int& w, int& h,
                        float& dpi_x, float& dpi_y, int orientation) {
    if (orientation < 2 || orientation > 8) return;
    if (orientation == 2) {
        for (int y = 0; y < h; ++y) {
            auto* row = gray.data() + static_cast<std::size_t>(y) * w;
            std::reverse(row, row + w);
        }
        return;
    }
    if (orientation == 3) {
        std::reverse(gray.begin(), gray.end());
        return;
    }
    if (orientation == 4) {
        for (int y = 0; y < h / 2; ++y) {
            auto* row = gray.data() + static_cast<std::size_t>(y) * w;
            std::swap_ranges(row, row + w, gray.data() + static_cast<std::size_t>(h - 1 - y) * w);
        }
        return;
    }

    std::vector<uint8_t> rotated(gray.size());
    const bool flip_x = orientation == 6 || orientation == 7;
    const bool flip_y = orientation == 7 || orientation == 8;
    for (int x = 0; x < w; ++x) {
        auto* dst = rotated.data() + static_cast<std::size_t>(flip_y ? w - 1 - x : x) * h;
        for (int y = 0; y < h; ++y)
            dst[flip_x ? h - 1 - y : y] = gray[static_cast<std::size_t>(y) * w + x];
    }
    gray.swap(rotated);
    std::swap(w, h);
    std::swap(dpi_x, dpi_y);
}

} // namespace sd
