#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace sd {

// The scan and packed MSB-first output use the same pixel coordinates.
// A set output bit represents white. The caller supplies a 300 dpi page.
std::size_t clean_paper(std::span<const uint8_t> gray, std::span<uint8_t> packed,
                        int width, int height);

} // namespace sd
