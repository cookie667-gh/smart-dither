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
                         int initial_guess,
                         bool parse_header,
                         std::vector<uint8_t>& out) {
    out.clear();
    if (!data || size == 0 || size > static_cast<size_t>(INT_MAX)) return false;

    int out_len = 0;
    char* dec = stbi_zlib_decode_malloc_guesssize_headerflag(
        reinterpret_cast<const char*>(data),
        static_cast<int>(size),
        initial_guess > 0 ? initial_guess : 4096,
        &out_len,
        parse_header ? 1 : 0);
    if (!dec || out_len <= 0) {
        if (dec) stbi_image_free(dec);
        return false;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(dec);
    out.assign(p, p + static_cast<size_t>(out_len));
    stbi_image_free(dec);
    return true;
}

} // namespace sd
