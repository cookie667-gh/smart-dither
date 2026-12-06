#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sd {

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
                         int initial_guess,
                         bool parse_header,
                         std::vector<uint8_t>& out);

} // namespace sd
