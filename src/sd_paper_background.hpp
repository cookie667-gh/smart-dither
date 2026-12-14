#pragma once

#include <cstdint>
#include <span>

namespace sd {

bool mark_paper_background(std::span<const uint8_t> gray, int width, int height, int stride,
                           std::span<uint8_t> marks, uint8_t flag);

} // namespace sd
