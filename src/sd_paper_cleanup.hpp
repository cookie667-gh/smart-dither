#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sd {

struct PaperArea {
    int x;
    int y;
    int width;
    int height;
};

// The scan and packed MSB-first output use the same pixel coordinates.
// area excludes borders added by the output layout.
// A set output bit represents white. The caller supplies a 300 dpi page.
std::vector<uint8_t> analyze_paper(std::span<const uint8_t> gray, int width, int height,
                                   PaperArea area);
std::size_t apply_paper(std::span<const uint8_t> marks, std::span<uint8_t> packed,
                        int width, int height);
std::size_t clean_paper(std::span<const uint8_t> gray, std::span<uint8_t> packed,
                        int width, int height, PaperArea area);

} // namespace sd
