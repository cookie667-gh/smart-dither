#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace sd {

struct ImageMetadata {
    float dpi_x = 0.0f;
    float dpi_y = 0.0f;
    int orientation = 1;
};

ImageMetadata read_image_metadata(std::span<const uint8_t> bytes);

bool decode_gray8_from_memory(const uint8_t* data,
                              size_t size,
                              std::vector<uint8_t>& gray,
                              int& width,
                              int& height,
                              std::string& err);

void resize_gray8_catmullrom(const uint8_t* src,
                             int src_w,
                             int src_h,
                             int src_stride,
                             uint8_t* dst,
                             int dst_w,
                             int dst_h,
                             int dst_stride);

bool zlib_compress_buffer(const uint8_t* data,
                          size_t size,
                          int quality,
                          std::vector<uint8_t>& out);

bool zlib_decode_buffer(const uint8_t* data,
                        size_t size,
                        size_t expected,
                        std::vector<uint8_t>& out);

} // namespace sd
