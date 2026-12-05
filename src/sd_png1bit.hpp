#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "stb_image_write.h"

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

// Liest DPI aus PNG (pHYs) oder JPEG (JFIF); Fallback: 0.0f
inline bool read_image_dpi(const std::vector<uint8_t>& file_bytes, float& dpi_x, float& dpi_y) {
    dpi_x = 0.0f;
    dpi_y = 0.0f;
    const size_t n = file_bytes.size();
    if (n < 24) return false;
    const uint8_t* d = file_bytes.data();

    // PNG pHYs Chunk
    static const uint8_t png_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(d, png_sig, 8) == 0) {
        size_t pos = 8;
        while (pos + 12 <= n) {
            uint32_t len = (uint32_t(d[pos]) << 24) | (uint32_t(d[pos + 1]) << 16) |
                           (uint32_t(d[pos + 2]) << 8) | uint32_t(d[pos + 3]);
            if (len > n - pos - 12) break;
            if (std::memcmp(d + pos + 4, "pHYs", 4) == 0 && len == 9) {
                uint32_t ppux = (uint32_t(d[pos + 8]) << 24) | (uint32_t(d[pos + 9]) << 16) |
                                (uint32_t(d[pos + 10]) << 8) | uint32_t(d[pos + 11]);
                uint32_t ppuy = (uint32_t(d[pos + 12]) << 24) | (uint32_t(d[pos + 13]) << 16) |
                                (uint32_t(d[pos + 14]) << 8) | uint32_t(d[pos + 15]);
                uint8_t unit = d[pos + 16];
                if (unit == 1 && ppux > 0 && ppuy > 0) {
                    dpi_x = static_cast<float>(ppux * 0.0254);
                    dpi_y = static_cast<float>(ppuy * 0.0254);
                    return true;
                }
                return false;
            }
            if (std::memcmp(d + pos + 4, "IDAT", 4) == 0) break;
            pos += 12 + len;
        }
        return false;
    }

    // JPEG JFIF APP0
    if (d[0] == 0xFF && d[1] == 0xD8) {
        size_t pos = 2;
        while (pos + 4 < n) {
            if (d[pos] != 0xFF) break;
            uint8_t marker = d[pos + 1];
            if (marker == 0xDA || marker == 0xD9) break;
            uint16_t seg_len = static_cast<uint16_t>((d[pos + 2] << 8) | d[pos + 3]);
            if (seg_len < 2 || pos + 2 + seg_len > n) break;
            if (marker == 0xE0 && seg_len >= 16 && std::memcmp(d + pos + 4, "JFIF\0", 5) == 0) {
                uint8_t units = d[pos + 11];
                uint16_t xd = static_cast<uint16_t>((d[pos + 12] << 8) | d[pos + 13]);
                uint16_t yd = static_cast<uint16_t>((d[pos + 14] << 8) | d[pos + 15]);
                if (units == 1 && xd > 0 && yd > 0) {
                    dpi_x = static_cast<float>(xd);
                    dpi_y = static_cast<float>(yd);
                    return true;
                } else if (units == 2 && xd > 0 && yd > 0) {
                    dpi_x = static_cast<float>(xd * 2.54);
                    dpi_y = static_cast<float>(yd * 2.54);
                    return true;
                }
            }
            pos += 2 + seg_len;
        }
    }
    return false;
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

    int zlen = 0;
    unsigned char* zbuf = stbi_zlib_compress(raw.data(), static_cast<int>(raw.size()), &zlen, 5);
    if (!zbuf || zlen <= 0) return false;

    std::vector<uint8_t> png;
    png.reserve(static_cast<size_t>(zlen) + 128);
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.insert(png.end(), sig, sig + 8);

    uint8_t ihdr[13] = {
        uint8_t((width >> 24) & 0xFF), uint8_t((width >> 16) & 0xFF), uint8_t((width >> 8) & 0xFF), uint8_t(width & 0xFF),
        uint8_t((height >> 24) & 0xFF), uint8_t((height >> 16) & 0xFF), uint8_t((height >> 8) & 0xFF), uint8_t(height & 0xFF),
        1, 0, 0, 0, 0
    };
    append_png_chunk(png, "IHDR", ihdr, 13);

    uint32_t ppm_x = static_cast<uint32_t>(std::lround((dpi_x > 0 ? dpi_x : 300.0f) / 0.0254));
    uint32_t ppm_y = static_cast<uint32_t>(std::lround((dpi_y > 0 ? dpi_y : 300.0f) / 0.0254));
    uint8_t phys[9] = {
        uint8_t((ppm_x >> 24) & 0xFF), uint8_t((ppm_x >> 16) & 0xFF), uint8_t((ppm_x >> 8) & 0xFF), uint8_t(ppm_x & 0xFF),
        uint8_t((ppm_y >> 24) & 0xFF), uint8_t((ppm_y >> 16) & 0xFF), uint8_t((ppm_y >> 8) & 0xFF), uint8_t(ppm_y & 0xFF),
        1
    };
    append_png_chunk(png, "pHYs", phys, 9);
    append_png_chunk(png, "IDAT", zbuf, static_cast<uint32_t>(zlen));
    STBIW_FREE(zbuf);
    append_png_chunk(png, "IEND", nullptr, 0);

    std::ofstream f(out_path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    f.close();
    return !f.fail();
}

/* Raw-PBM (P4) vorerst auskommentiert (kaum praktischer Nutzen, wird spaeter entfernt)
// Schreibt Raw-PBM (P4: 1 = Schwarz, 0 = Weiss -> Invertierung noetig)
inline bool write_pbm_1bit(
    const std::filesystem::path& out_path,
    const uint8_t* packed_1bit,
    int width, int height
) {
    std::ofstream f(out_path, std::ios::binary);
    if (!f) return false;
    std::string hdr = "P4\n" + std::to_string(width) + " " + std::to_string(height) + "\n";
    f.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    const int row_bytes = (width + 7) >> 3;
    std::vector<uint8_t> inv(static_cast<size_t>(row_bytes));
    const uint8_t tail_mask = (width & 7) ? static_cast<uint8_t>(0xFFu << (8 - (width & 7))) : 0xFFu;
    for (int y = 0; y < height; ++y) {
        const uint8_t* sr = packed_1bit + static_cast<size_t>(y) * row_bytes;
        for (int i = 0; i < row_bytes; ++i) inv[i] = static_cast<uint8_t>(~sr[i]);
        inv[row_bytes - 1] &= tail_mask;
        f.write(reinterpret_cast<const char*>(inv.data()), static_cast<std::streamsize>(row_bytes));
    }
    return f.good();
}
*/

} // namespace sd
