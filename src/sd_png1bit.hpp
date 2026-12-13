#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "sd_image_io.hpp"

namespace sd {

inline const uint32_t* crc32_table() {
    static const struct Tbl {
        uint32_t v[256];
        Tbl() {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                v[i] = c;
            }
        }
    } tbl;
    return tbl.v;
}

inline uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    const uint32_t* table = crc32_table();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

inline void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void append_png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* payload, uint32_t len) {
    append_be32(out, len);
    size_t type_pos = out.size();
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(type), reinterpret_cast<const uint8_t*>(type) + 4);
    if (len > 0 && payload)
        out.insert(out.end(), payload, payload + len);
    uint32_t crc = crc32_ieee(out.data() + type_pos, 4 + len);
    append_be32(out, crc);
}

// Schreibt echtes 1-Bit-PNG (bit_depth=1, color_type=0, pHYs-DPI, zlib)
inline bool write_png_1bit(
    const std::filesystem::path& out_path,
    const uint8_t* packed_1bit,
    int width, int height,
    float dpi_x, float dpi_y
) {
    const int row_bytes = (width + 7) >> 3;
    std::vector<uint8_t> raw(static_cast<size_t>(height) * static_cast<size_t>(row_bytes + 1));
    for (int y = 0; y < height; ++y) {
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * (row_bytes + 1);
        dst[0] = 0; // PNG Filter: None
        std::memcpy(dst + 1, packed_1bit + static_cast<size_t>(y) * row_bytes, static_cast<size_t>(row_bytes));
    }

    std::vector<uint8_t> zbuf;
    if (!sd::zlib_compress_buffer(raw.data(), raw.size(), 5, zbuf) || zbuf.empty()) return false;

    std::vector<uint8_t> png;
    png.reserve(zbuf.size() + 128);
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.insert(png.end(), sig, sig + 8);

    uint8_t ihdr[13] = {
        uint8_t((width >> 24) & 0xFF), uint8_t((width >> 16) & 0xFF), uint8_t((width >> 8) & 0xFF), uint8_t(width & 0xFF),
        uint8_t((height >> 24) & 0xFF), uint8_t((height >> 16) & 0xFF), uint8_t((height >> 8) & 0xFF), uint8_t(height & 0xFF),
        1, 0, 0, 0, 0
    };
    append_png_chunk(png, "IHDR", ihdr, 13);

    const auto to_ppm = [](float dpi) {
        const double ppm = (dpi > 0 ? dpi : 300.0f) / 0.0254;
        return static_cast<uint32_t>(std::llround(std::min(ppm, static_cast<double>(UINT32_MAX))));
    };
    const uint32_t ppm_x = to_ppm(dpi_x), ppm_y = to_ppm(dpi_y);
    uint8_t phys[9] = {
        uint8_t((ppm_x >> 24) & 0xFF), uint8_t((ppm_x >> 16) & 0xFF), uint8_t((ppm_x >> 8) & 0xFF), uint8_t(ppm_x & 0xFF),
        uint8_t((ppm_y >> 24) & 0xFF), uint8_t((ppm_y >> 16) & 0xFF), uint8_t((ppm_y >> 8) & 0xFF), uint8_t(ppm_y & 0xFF),
        1
    };
    append_png_chunk(png, "pHYs", phys, 9);
    append_png_chunk(png, "IDAT", zbuf.data(), static_cast<uint32_t>(zbuf.size()));
    append_png_chunk(png, "IEND", nullptr, 0);

    std::ofstream f(out_path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    f.close();
    return !f.fail();
}

} // namespace sd
