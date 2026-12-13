#include "sd_image_io.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_GIF
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_PNM
#include "stb_image.h"
#undef STB_IMAGE_IMPLEMENTATION

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#undef STB_IMAGE_WRITE_IMPLEMENTATION

#include <climits>
#include <cstring>

namespace sd {

namespace {

int read_exif_orientation(std::span<const uint8_t> exif) {
    if (exif.size() < 8) return 1;
    const bool little = exif[0] == 'I' && exif[1] == 'I';
    if (!little && !(exif[0] == 'M' && exif[1] == 'M')) return 1;
    const auto u16 = [&](size_t p) {
        return little ? (exif[p] | (exif[p + 1] << 8)) : ((exif[p] << 8) | exif[p + 1]);
    };
    const auto u32 = [&](size_t p) {
        const auto first = static_cast<uint32_t>(u16(p));
        const auto second = static_cast<uint32_t>(u16(p + 2));
        return little ? first | (second << 16) : (first << 16) | second;
    };
    if (u16(2) != 42) return 1;
    const size_t ifd_offset = u32(4);
    if (ifd_offset < 8 || ifd_offset > exif.size() - 2) return 1;
    const size_t entries = u16(ifd_offset);
    const size_t start = ifd_offset + 2;
    if (entries > (exif.size() - start) / 12) return 1;
    for (size_t i = 0; i < entries; ++i) {
        const size_t entry = start + i * 12;
        if (u16(entry) == 274 && u16(entry + 2) == 3 && u32(entry + 4) == 1) {
            const int orientation = u16(entry + 8);
            return orientation >= 1 && orientation <= 8 ? orientation : 1;
        }
    }
    return 1;
}

} // namespace

int read_jpeg_orientation(std::span<const uint8_t> bytes) {
    if (bytes.size() < 2 || bytes[0] != 0xFF || bytes[1] != 0xD8) return 1;
    size_t pos = 2;
    while (pos < bytes.size() && bytes[pos++] == 0xFF) {
        while (pos < bytes.size() && bytes[pos] == 0xFF) ++pos;
        if (pos == bytes.size()) break;
        const uint8_t marker = bytes[pos++];
        if (marker == 0xDA || marker == 0xD9) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (bytes.size() - pos < 2) break;
        const size_t length = (bytes[pos] << 8) | bytes[pos + 1];
        if (length < 2 || length > bytes.size() - pos) break;
        if (marker == 0xE1 && length >= 8 && std::memcmp(bytes.data() + pos + 2, "Exif\0\0", 6) == 0)
            return read_exif_orientation(bytes.subspan(pos + 8, length - 8));
        pos += length;
    }
    return 1;
}

bool decode_gray8_from_memory(const uint8_t* data,
                              size_t size,
                              std::vector<uint8_t>& gray,
                              int& width,
                              int& height,
                              std::string& err) {
    gray.clear();
    width = 0;
    height = 0;
    err.clear();

    if (!data || size == 0) {
        err = "Leerer Bildpuffer.";
        return false;
    }
    if (size > static_cast<size_t>(INT_MAX)) {
        err = "Bilddatei zu gross fuer Decoder.";
        return false;
    }

    int info_w = 0, info_h = 0, info_comp = 0;
    bool has_alpha = stbi_info_from_memory(data, static_cast<int>(size), &info_w, &info_h, &info_comp)
                     && (info_comp == 2 || info_comp == 4);

    int w = 0, h = 0, comp = 0;
    int req_comp = has_alpha ? 0 : 1;
    unsigned char* decoded = stbi_load_from_memory(
        data, static_cast<int>(size), &w, &h, &comp, req_comp);
    if (!decoded || w <= 0 || h <= 0) {
        if (decoded) stbi_image_free(decoded);
        const char* reason = stbi_failure_reason();
        err = (reason && *reason) ? reason : "Bild-Dekodierung fehlgeschlagen.";
        return false;
    }

    const size_t npix = static_cast<size_t>(w) * static_cast<size_t>(h);
    gray.resize(npix);

    if (req_comp == 1 || comp == 1) {
        std::memcpy(gray.data(), decoded, npix);
    } else if (comp == 2) {
        for (size_t i = 0; i < npix; ++i) {
            int g = decoded[2 * i], a = decoded[2 * i + 1];
            gray[i] = static_cast<uint8_t>((g * a + 255 * (255 - a) + 127) / 255);
        }
    } else if (comp == 3) {
        for (size_t i = 0; i < npix; ++i) {
            int r = decoded[3 * i], g = decoded[3 * i + 1], b = decoded[3 * i + 2];
            gray[i] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b + 128) >> 8);
        }
    } else {
        for (size_t i = 0; i < npix; ++i) {
            int r = decoded[4 * i], g = decoded[4 * i + 1], b = decoded[4 * i + 2], a = decoded[4 * i + 3];
            int l = (77 * r + 150 * g + 29 * b + 128) >> 8;
            gray[i] = static_cast<uint8_t>((l * a + 255 * (255 - a) + 127) / 255);
        }
    }

    stbi_image_free(decoded);
    width = w;
    height = h;
    return true;
}

void resize_gray8_catmullrom(const uint8_t* src,
                             int src_w,
                             int src_h,
                             int src_stride,
                             uint8_t* dst,
                             int dst_w,
                             int dst_h,
                             int dst_stride) {
    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;
    stbir_resize(src, src_w, src_h, src_stride,
                 dst, dst_w, dst_h, dst_stride,
                 STBIR_1CHANNEL, STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, STBIR_FILTER_CATMULLROM);
}

bool zlib_compress_buffer(const uint8_t* data,
                          size_t size,
                          int quality,
                          std::vector<uint8_t>& out) {
    out.clear();
    if (!data || size == 0 || size > static_cast<size_t>(INT_MAX)) return false;

    int zlen = 0;
    unsigned char* zbuf = stbi_zlib_compress(
        const_cast<unsigned char*>(data), static_cast<int>(size), &zlen, quality);
    if (!zbuf || zlen <= 0) {
        if (zbuf) STBIW_FREE(zbuf);
        return false;
    }

    out.assign(zbuf, zbuf + static_cast<size_t>(zlen));
    STBIW_FREE(zbuf);
    return true;
}

bool zlib_decode_buffer(const uint8_t* data,
                        size_t size,
                        size_t expected,
                        std::vector<uint8_t>& out) {
    if (!data || size == 0 || size > static_cast<size_t>(INT_MAX) ||
        expected == 0 || expected > static_cast<size_t>(INT_MAX)) return false;
    out.resize(expected);
    const int decoded = stbi_zlib_decode_buffer(
        reinterpret_cast<char*>(out.data()), static_cast<int>(expected),
        reinterpret_cast<const char*>(data), static_cast<int>(size));
    return decoded == static_cast<int>(expected);
}

} // namespace sd
