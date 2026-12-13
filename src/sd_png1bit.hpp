#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sd_image_io.hpp"
#include "sd_write_file.hpp"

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

inline constexpr std::string_view png_output_keyword = "smart-dither";

struct PngOutputInfo {
    std::optional<std::string> tag;
    bool legacy = false;
    bool complete = false;
};

// Only read the leading metadata and the end marker. The folder scan can
// recognize completed exports without decoding the image.
inline PngOutputInfo inspect_png_output(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = file.tellg();
    if (size < std::streamoff{57}) return {};

    constexpr unsigned char signature[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    constexpr unsigned char end_marker[] = {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    unsigned char header[33];
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) ||
        std::memcmp(header, signature, sizeof(signature)) != 0 ||
        header[24] != 1 || header[25] != 0) return {};

    PngOutputInfo info;
    bool legacy_layout = true, has_image_data = false;
    std::streamoff position = sizeof(header);
    while (position <= size - std::streamoff{12}) {
        unsigned char chunk[8];
        if (!file.read(reinterpret_cast<char*>(chunk), sizeof(chunk))) break;
        const auto length = (uint32_t(chunk[0]) << 24) | (uint32_t(chunk[1]) << 16) |
                            (uint32_t(chunk[2]) << 8) | uint32_t(chunk[3]);
        if (length > size - position - std::streamoff{12}) break;
        const std::string_view type(reinterpret_cast<const char*>(chunk + 4), 4);
        const auto next = position + 12 + length;
        if (type == "IDAT") {
            has_image_data = length > 0 && next <= size - std::streamoff{12};
            if (legacy_layout && position == 54 && length >= 2 && next == size - std::streamoff{12}) {
                unsigned char zlib[2];
                info.legacy = file.read(reinterpret_cast<char*>(zlib), sizeof(zlib)) &&
                              zlib[0] == 0x78 && zlib[1] == 0x5E;
            }
            break;
        }
        if (type == "pHYs" && position == 33 && length == 9) {
            unsigned char phys[9];
            legacy_layout = file.read(reinterpret_cast<char*>(phys), sizeof(phys)) && phys[8] == 1;
        } else {
            legacy_layout = false;
        }
        if (type == "tEXt" && length > png_output_keyword.size() && length <= 4096) {
            std::string payload(length, '\0');
            unsigned char crc[4];
            if (!file.read(payload.data(), length) ||
                !file.read(reinterpret_cast<char*>(crc), sizeof(crc))) break;
            if (payload.starts_with(png_output_keyword) && payload[png_output_keyword.size()] == '\0') {
                std::vector<uint8_t> checked{'t', 'E', 'X', 't'};
                checked.insert(checked.end(), payload.begin(), payload.end());
                const uint32_t expected = (uint32_t(crc[0]) << 24) | (uint32_t(crc[1]) << 16) |
                                          (uint32_t(crc[2]) << 8) | uint32_t(crc[3]);
                if (crc32_ieee(checked.data(), checked.size()) == expected)
                    info.tag = payload.substr(png_output_keyword.size() + 1);
            }
        }
        position = next;
        file.seekg(position);
    }
    if (has_image_data && (info.tag || info.legacy)) {
        unsigned char tail[sizeof(end_marker)];
        file.seekg(-static_cast<std::streamoff>(sizeof(tail)), std::ios::end);
        info.complete = file.read(reinterpret_cast<char*>(tail), sizeof(tail)) &&
                        std::memcmp(tail, end_marker, sizeof(tail)) == 0;
    }
    return info;
}

// Schreibt echtes 1-Bit-PNG (bit_depth=1, color_type=0, pHYs-DPI, zlib)
inline bool write_png_1bit(
    const std::filesystem::path& out_path,
    const uint8_t* packed_1bit,
    int width, int height,
    float dpi_x, float dpi_y, std::string_view output_tag, size_t& out_bytes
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
    const auto append_text = [&](std::string_view keyword, std::string_view value) {
        std::string payload(keyword);
        payload.push_back('\0');
        payload.append(value);
        append_png_chunk(png, "tEXt", reinterpret_cast<const uint8_t*>(payload.data()),
                         static_cast<uint32_t>(payload.size()));
    };
    append_text("Software", "smart-dither " SMARTDITHER_VERSION);
    append_text(png_output_keyword, output_tag);
    append_png_chunk(png, "IDAT", zbuf.data(), static_cast<uint32_t>(zbuf.size()));
    append_png_chunk(png, "IEND", nullptr, 0);

    if (!write_new_file(out_path, png.data(), png.size())) return false;
    out_bytes = png.size();
    return true;
}

} // namespace sd
