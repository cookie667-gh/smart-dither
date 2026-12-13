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

constexpr double dpi_per_pixel_per_meter = 0.0254;

uint32_t read_u32(const uint8_t* p, bool little) {
    if (little) return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

ImageMetadata read_exif_metadata(std::span<const uint8_t> exif) {
    ImageMetadata metadata;
    if (exif.size() < 8) return metadata;
    const bool little = exif[0] == 'I' && exif[1] == 'I';
    if (!little && !(exif[0] == 'M' && exif[1] == 'M')) return metadata;
    const auto u16 = [&](size_t p) {
        return little ? (exif[p] | (exif[p + 1] << 8)) : ((exif[p] << 8) | exif[p + 1]);
    };
    if (u16(2) != 42) return metadata;
    const size_t ifd_offset = read_u32(exif.data() + 4, little);
    if (ifd_offset < 8 || ifd_offset > exif.size() - 2) return metadata;
    const size_t entries = u16(ifd_offset);
    const size_t start = ifd_offset + 2;
    if (entries > (exif.size() - start) / 12) return metadata;

    int unit = 2;  // EXIF/TIFF defaults to inches.
    double x_resolution = 0.0, y_resolution = 0.0;
    for (size_t i = 0; i < entries; ++i) {
        const size_t entry = start + i * 12;
        const int tag = u16(entry), type = u16(entry + 2);
        if (tag != 274 && tag != 282 && tag != 283 && tag != 296) continue;
        if (read_u32(exif.data() + entry + 4, little) != 1) continue;

        if (type == 3 && tag == 274) {
            const int orientation = u16(entry + 8);
            if (orientation >= 1 && orientation <= 8) metadata.orientation = orientation;
        } else if (type == 3 && tag == 296) {
            unit = u16(entry + 8);
        } else if (type == 5 && (tag == 282 || tag == 283)) {
            const size_t offset = read_u32(exif.data() + entry + 8, little);
            if (offset > exif.size() - 8) continue;
            const uint32_t denominator = read_u32(exif.data() + offset + 4, little);
            if (denominator == 0) continue;
            const double resolution = static_cast<double>(read_u32(exif.data() + offset, little)) / denominator;
            (tag == 282 ? x_resolution : y_resolution) = resolution;
        }
    }
    if (unit != 2 && unit != 3) return metadata;
    const double factor = unit == 3 ? 2.54 : 1.0;
    const double x_dpi = x_resolution * factor, y_dpi = y_resolution * factor;
    // Keep imported density representable in a 32-bit PNG pHYs field.
    constexpr double max_dpi = UINT32_MAX * dpi_per_pixel_per_meter;
    if (x_dpi > 0.0 && x_dpi <= max_dpi && y_dpi > 0.0 && y_dpi <= max_dpi) {
        metadata.dpi_x = static_cast<float>(x_dpi);
        metadata.dpi_y = static_cast<float>(y_dpi);
    }
    return metadata;
}

ImageMetadata read_jpeg_metadata(std::span<const uint8_t> bytes) {
    ImageMetadata jfif, exif;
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
        const auto* payload = bytes.data() + pos + 2;

        if (marker == 0xE1 && length >= 8 && std::memcmp(payload, "Exif\0\0", 6) == 0) {
            exif = read_exif_metadata(bytes.subspan(pos + 8, length - 8));
            // Use the physical EXIF resolution when both formats provide it.
            if (exif.dpi_x > 0.0f) return exif;
        } else if (marker == 0xE0 && length >= 16 && std::memcmp(payload, "JFIF\0", 5) == 0) {
            const uint8_t unit = payload[7];
            const int x = (payload[8] << 8) | payload[9];
            const int y = (payload[10] << 8) | payload[11];
            if ((unit == 1 || unit == 2) && x > 0 && y > 0) {
                const double factor = unit == 2 ? 2.54 : 1.0;
                jfif.dpi_x = static_cast<float>(x * factor);
                jfif.dpi_y = static_cast<float>(y * factor);
            }
        }
        pos += length;
    }
    jfif.orientation = exif.orientation;
    return jfif;
}

ImageMetadata read_png_metadata(std::span<const uint8_t> bytes) {
    ImageMetadata metadata;
    for (size_t pos = 8; bytes.size() - pos >= 12;) {
        const auto* chunk = bytes.data() + pos;
        const size_t length = read_u32(chunk, false);
        if (length > bytes.size() - pos - 12) break;
        if (std::memcmp(chunk + 4, "pHYs", 4) == 0 && length == 9) {
            const uint32_t x = read_u32(chunk + 8, false);
            const uint32_t y = read_u32(chunk + 12, false);
            if (chunk[16] == 1 && x != 0 && y != 0)
                return {static_cast<float>(x * dpi_per_pixel_per_meter), static_cast<float>(y * dpi_per_pixel_per_meter)};
        } else if (std::memcmp(chunk + 4, "eXIf", 4) == 0) {
            const auto exif = read_exif_metadata(bytes.subspan(pos + 8, length));
            metadata.dpi_x = exif.dpi_x;
            metadata.dpi_y = exif.dpi_y;
        } else if (std::memcmp(chunk + 4, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + length;
    }
    return metadata;
}

ImageMetadata read_bmp_metadata(std::span<const uint8_t> bytes) {
    constexpr size_t file_header = 14;
    if (bytes.size() < file_header + 40) return {};
    const uint32_t dib_size = read_u32(bytes.data() + file_header, true);
    if (dib_size < 40 || dib_size > bytes.size() - file_header) return {};
    const uint32_t x = read_u32(bytes.data() + file_header + 24, true);
    const uint32_t y = read_u32(bytes.data() + file_header + 28, true);
    // In Windows DIB headers both pixels-per-meter fields are signed 32-bit.
    if (x == 0 || y == 0 || x > 0x7fffffffu || y > 0x7fffffffu) return {};
    return {static_cast<float>(x * dpi_per_pixel_per_meter), static_cast<float>(y * dpi_per_pixel_per_meter)};
}

} // namespace

ImageMetadata read_image_metadata(std::span<const uint8_t> bytes) {
    if (bytes.size() < 2) return {};
    if (bytes[0] == 0xFF && bytes[1] == 0xD8) return read_jpeg_metadata(bytes);
    if (bytes[0] == 'B' && bytes[1] == 'M') return read_bmp_metadata(bytes);
    constexpr uint8_t png_sig[] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() >= sizeof(png_sig) && std::memcmp(bytes.data(), png_sig, sizeof(png_sig)) == 0)
        return read_png_metadata(bytes);
    return {};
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
