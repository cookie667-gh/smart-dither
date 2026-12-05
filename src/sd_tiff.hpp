#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "stb_image.h"

namespace sd {

struct DecodedPage {
    std::vector<uint8_t> gray;
    int width = 0;
    int height = 0;
    float dpi_x = 0.0f;
    float dpi_y = 0.0f;
};

namespace detail {

struct TiffReader {
    const uint8_t* d = nullptr;
    size_t n = 0;
    bool le = true;

    uint16_t u16(size_t off) const {
        if (off + 2 > n) return 0;
        return le ? static_cast<uint16_t>(d[off] | (uint16_t(d[off + 1]) << 8))
                  : static_cast<uint16_t>((uint16_t(d[off]) << 8) | d[off + 1]);
    }
    uint32_t u32(size_t off) const {
        if (off + 4 > n) return 0;
        return le ? (uint32_t(d[off]) | (uint32_t(d[off + 1]) << 8) | (uint32_t(d[off + 2]) << 16) | (uint32_t(d[off + 3]) << 24))
                  : ((uint32_t(d[off]) << 24) | (uint32_t(d[off + 1]) << 16) | (uint32_t(d[off + 2]) << 8) | uint32_t(d[off + 3]));
    }
    double rational(size_t off) const {
        uint32_t num = u32(off);
        uint32_t den = u32(off + 4);
        return (den != 0) ? (static_cast<double>(num) / static_cast<double>(den)) : 0.0;
    }

    std::vector<uint32_t> read_u32_array(uint16_t type, uint32_t count, uint32_t val_off, size_t entry_val_pos) const {
        std::vector<uint32_t> out;
        if (count == 0 || count > (1u << 22)) return out;
        size_t elem_sz = (type == 3) ? 2 : (type == 4 ? 4 : (type == 1 ? 1 : 0));
        if (elem_sz == 0) return out;
        size_t pos = (count * elem_sz <= 4) ? entry_val_pos : static_cast<size_t>(val_off);
        if (pos + size_t(count) * elem_sz > n) return out;
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (type == 1) out.push_back(d[pos + i]);
            else if (type == 3) out.push_back(u16(pos + size_t(i) * 2));
            else out.push_back(u32(pos + size_t(i) * 4));
        }
        return out;
    }
};

inline bool decompress_packbits(const uint8_t* src, size_t slen, std::vector<uint8_t>& dst, size_t expected) {
    dst.clear();
    dst.reserve(expected);
    size_t i = 0;
    while (i < slen && dst.size() < expected) {
        int8_t n = static_cast<int8_t>(src[i++]);
        if (n >= 0) {
            size_t cnt = static_cast<size_t>(n) + 1;
            if (i + cnt > slen) cnt = slen - i;
            dst.insert(dst.end(), src + i, src + i + cnt);
            i += cnt;
        } else if (n != -128) {
            size_t cnt = static_cast<size_t>(1 - static_cast<int>(n));
            if (i >= slen) break;
            dst.insert(dst.end(), cnt, src[i++]);
        }
    }
    return !dst.empty();
}

// TIFF LZW (MSB-first, EarlyChange=1)
inline bool decompress_lzw(const uint8_t* src, size_t slen, std::vector<uint8_t>& dst, size_t expected) {
    dst.clear();
    dst.reserve(expected);
    constexpr int CLEAR = 256;
    constexpr int EOI   = 257;
    int prefix[4096];
    uint8_t suffix[4096];
    uint8_t stack[4096];
    int next_code = 258;
    int code_bits = 9;
    int old_code = -1;
    uint8_t first_char = 0;

    uint64_t bitbuf = 0;
    int bitcnt = 0;
    size_t pos = 0;

    auto read_code = [&]() -> int {
        while (bitcnt < code_bits && pos < slen) {
            bitbuf = (bitbuf << 8) | src[pos++];
            bitcnt += 8;
        }
        if (bitcnt < code_bits) return EOI;
        bitcnt -= code_bits;
        return static_cast<int>((bitbuf >> bitcnt) & ((1u << code_bits) - 1u));
    };

    for (;;) {
        int code = read_code();
        if (code == EOI) break;
        if (code == CLEAR) {
            code_bits = 9;
            next_code = 258;
            old_code = -1;
            continue;
        }
        if (old_code == -1) {
            if (code >= 256) return false;
            dst.push_back(static_cast<uint8_t>(code));
            old_code = code;
            first_char = static_cast<uint8_t>(code);
            continue;
        }
        int in_code = code;
        int sp = 0;
        if (code >= next_code) {
            if (code > next_code) return false;
            stack[sp++] = first_char;
            code = old_code;
        }
        while (code >= 256) {
            if (sp >= 4096 || code >= next_code) return false;
            stack[sp++] = suffix[code];
            code = prefix[code];
        }
        first_char = static_cast<uint8_t>(code);
        stack[sp++] = first_char;
        while (sp > 0 && dst.size() < expected) dst.push_back(stack[--sp]);

        if (next_code < 4096) {
            prefix[next_code] = old_code;
            suffix[next_code] = first_char;
            ++next_code;
            if (next_code == (1 << code_bits) - 1 && code_bits < 12) ++code_bits;
        }
        old_code = in_code;
        if (dst.size() >= expected) break;
    }
    return !dst.empty();
}

} // namespace detail

inline bool is_tiff_bytes(const std::vector<uint8_t>& b) {
    if (b.size() < 8) return false;
    bool le = (b[0] == 'I' && b[1] == 'I' && b[2] == 42 && b[3] == 0);
    bool be = (b[0] == 'M' && b[1] == 'M' && b[2] == 0  && b[3] == 42);
    return le || be;
}

// Dekodiert alle Seiten (Single- oder Multi-Page-TIFF) direkt in 8-Bit-Graustufen
inline bool decode_tiff_pages(const std::vector<uint8_t>& bytes, std::vector<DecodedPage>& out_pages, std::string& err) {
    if (!is_tiff_bytes(bytes)) { err = "Keine gueltige Classic-TIFF-Datei."; return false; }
    detail::TiffReader tr{ bytes.data(), bytes.size(), bytes[0] == 'I' };
    uint32_t ifd_off = tr.u32(4);
    std::unordered_set<uint32_t> visited_ifds;
    int guard = 0;

    while (ifd_off != 0 && ifd_off + 2 <= tr.n && ++guard <= 20000) {
        if (!visited_ifds.insert(ifd_off).second) {
            err = "TIFF: Zyklischer IFD-Zeiger erkannt.";
            return false;
        }
        uint16_t num_entries = tr.u16(ifd_off);
        size_t pos = static_cast<size_t>(ifd_off) + 2;
        if (pos + size_t(num_entries) * 12 + 4 > tr.n) { err = "Beschaedigter TIFF-IFD."; return false; }

        uint32_t w = 0, h = 0, rows_per_strip = 0;
        uint16_t comp = 1, photo = 1, spp = 1, planar = 1, predictor = 1, res_unit = 2;
        std::vector<uint32_t> bps, strip_offs, strip_cnts, colormap;
        double xres = 0.0, yres = 0.0;

        for (uint16_t e = 0; e < num_entries; ++e) {
            size_t ep = pos + size_t(e) * 12;
            uint16_t tag  = tr.u16(ep);
            uint16_t type = tr.u16(ep + 2);
            uint32_t cnt  = tr.u32(ep + 4);
            uint32_t voff = tr.u32(ep + 8);
            auto scalar_u32 = [&]() -> uint32_t {
                return (type == 3) ? static_cast<uint32_t>(tr.u16(ep + 8)) : voff;
            };
            switch (tag) {
                case 256: w = scalar_u32(); break;
                case 257: h = scalar_u32(); break;
                case 258: bps = tr.read_u32_array(type, cnt, voff, ep + 8); break;
                case 259: comp = static_cast<uint16_t>(scalar_u32()); break;
                case 262: photo = static_cast<uint16_t>(scalar_u32()); break;
                case 273: strip_offs = tr.read_u32_array(type, cnt, voff, ep + 8); break;
                case 277: spp = static_cast<uint16_t>(scalar_u32()); break;
                case 278: rows_per_strip = scalar_u32(); break;
                case 279: strip_cnts = tr.read_u32_array(type, cnt, voff, ep + 8); break;
                case 282: if (type == 5) xres = tr.rational(voff); break;
                case 283: if (type == 5) yres = tr.rational(voff); break;
                case 284: planar = static_cast<uint16_t>(scalar_u32()); break;
                case 296: res_unit = static_cast<uint16_t>(scalar_u32()); break;
                case 317: predictor = static_cast<uint16_t>(scalar_u32()); break;
                case 320: colormap = tr.read_u32_array(type, cnt, voff, ep + 8); break;
                default: break;
            }
        }
        ifd_off = tr.u32(pos + size_t(num_entries) * 12);

        if (w == 0 || h == 0 || strip_offs.empty() || strip_offs.size() != strip_cnts.size()) {
            err = "TIFF: Fehlende Dimensionen oder Strips (Tiled-TIFF nicht unterstuetzt).";
            return false;
        }
        if (w > static_cast<uint32_t>(INT_MAX) || h > static_cast<uint32_t>(INT_MAX) ||
            static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > (512ULL << 20)) {
            err = "TIFF: Ungueltige oder zu grosse Bilddimensionen.";
            return false;
        }
        if (spp == 0) {
            err = "TIFF: Ungueltige SamplesPerPixel (0).";
            return false;
        }
        if (planar != 1) { err = "TIFF: PlanarConfiguration != 1 nicht unterstuetzt."; return false; }
        uint32_t bit_depth = bps.empty() ? 1u : bps[0];
        if (bit_depth != 1 && bit_depth != 8) {
            err = "TIFF: Nur 1-Bit und 8-Bit pro Kanal unterstuetzt.";
            return false;
        }
        for (size_t bi = 1; bi < bps.size(); ++bi) {
            if (bps[bi] != bit_depth) {
                err = "TIFF: Unterschiedliche BitsPerSample pro Kanal nicht unterstuetzt.";
                return false;
            }
        }
        if (photo == 3 && colormap.size() < 3) {
            err = "TIFF: Beschaedigte Palette (ColorMap zu klein).";
            return false;
        }
        if (rows_per_strip == 0 || rows_per_strip > h) rows_per_strip = h;

        const size_t row_bytes = (bit_depth == 1)
            ? static_cast<size_t>((w + 7) >> 3)
            : static_cast<size_t>(w) * static_cast<size_t>(spp);

        DecodedPage pg;
        pg.width = static_cast<int>(w);
        pg.height = static_cast<int>(h);
        if (xres > 0.0 && yres > 0.0) {
            double mul = (res_unit == 3) ? 2.54 : 1.0;
            pg.dpi_x = static_cast<float>(xres * mul);
            pg.dpi_y = static_cast<float>(yres * mul);
        }
        pg.gray.resize(static_cast<size_t>(w) * static_cast<size_t>(h));

        std::vector<uint8_t> strip_raw;
        uint32_t y_cur = 0;
        for (size_t s = 0; s < strip_offs.size() && y_cur < h; ++s) {
            uint32_t rows_this = std::min(rows_per_strip, h - y_cur);
            size_t expect = static_cast<size_t>(rows_this) * row_bytes;
            size_t soff = strip_offs[s], scnt = strip_cnts[s];
            if (soff + scnt > tr.n) { err = "TIFF: Strip ausserhalb der Datei."; return false; }
            const uint8_t* sptr = tr.d + soff;

            if (comp == 1) {
                strip_raw.assign(sptr, sptr + std::min(scnt, expect));
            } else if (comp == 32773) {
                if (!detail::decompress_packbits(sptr, scnt, strip_raw, expect)) {
                    err = "TIFF: PackBits-Dekompression fehlgeschlagen."; return false;
                }
            } else if (comp == 5) {
                if (!detail::decompress_lzw(sptr, scnt, strip_raw, expect)) {
                    err = "TIFF: LZW-Dekompression fehlgeschlagen."; return false;
                }
            } else if (comp == 8 || comp == 32946) {
                if (scnt > static_cast<size_t>(INT_MAX) || expect > static_cast<size_t>(INT_MAX)) {
                    err = "TIFF: Deflate-Strip zu gross."; return false;
                }
                int zout = 0;
                char* dec = stbi_zlib_decode_malloc_guesssize_headerflag(
                    reinterpret_cast<const char*>(sptr), static_cast<int>(scnt), static_cast<int>(expect), &zout, 1);
                if (!dec || zout <= 0) {
                    if (dec) stbi_image_free(dec);
                    err = "TIFF: Deflate-Dekompression fehlgeschlagen."; return false;
                }
                strip_raw.assign(reinterpret_cast<uint8_t*>(dec), reinterpret_cast<uint8_t*>(dec) + zout);
                stbi_image_free(dec);
            } else {
                err = "TIFF: Kompression " + std::to_string(comp) + " nicht unterstuetzt (unterstuetzt: Raw/PackBits/LZW/Deflate).";
                return false;
            }
            if (strip_raw.size() < expect) strip_raw.resize(expect, 0);

            if (predictor == 2 && bit_depth == 8) {
                for (uint32_t r = 0; r < rows_this; ++r) {
                    uint8_t* row = strip_raw.data() + static_cast<size_t>(r) * row_bytes;
                    for (size_t x = spp; x < row_bytes; ++x)
                        row[x] = static_cast<uint8_t>(row[x] + row[x - spp]);
                }
            }

            // Konvertierung in 8-Bit-Graustufen (255 = Weiss, 0 = Schwarz)
            for (uint32_t r = 0; r < rows_this; ++r) {
                const uint8_t* sr = strip_raw.data() + static_cast<size_t>(r) * row_bytes;
                uint8_t* dr = pg.gray.data() + static_cast<size_t>(y_cur + r) * w;
                if (bit_depth == 1) {
                    bool white_is_zero = (photo == 0);
                    for (uint32_t x = 0; x < w; ++x) {
                        int bit = (sr[x >> 3] >> (7 - (x & 7))) & 1;
                        dr[x] = (white_is_zero ? (bit == 0) : (bit != 0)) ? 255 : 0;
                    }
                } else if (photo == 3 && !colormap.empty()) {
                    size_t n_col = colormap.size() / 3;
                    for (uint32_t x = 0; x < w; ++x) {
                        size_t idx = std::min<size_t>(sr[x * spp], n_col > 0 ? n_col - 1 : 0);
                        int R = static_cast<int>(colormap[idx] >> 8);
                        int G = static_cast<int>(colormap[n_col + idx] >> 8);
                        int B = static_cast<int>(colormap[2 * n_col + idx] >> 8);
                        dr[x] = static_cast<uint8_t>((77 * R + 150 * G + 29 * B + 128) >> 8);
                    }
                } else if (spp == 1) {
                    if (photo == 0) {
                        for (uint32_t x = 0; x < w; ++x) dr[x] = static_cast<uint8_t>(255 - sr[x]);
                    } else {
                        std::memcpy(dr, sr, w);
                    }
                } else if (spp == 2) {
                    for (uint32_t x = 0; x < w; ++x) {
                        int g = (photo == 0) ? (255 - sr[2 * x]) : sr[2 * x];
                        int a = sr[2 * x + 1];
                        dr[x] = static_cast<uint8_t>((g * a + 255 * (255 - a) + 127) / 255);
                    }
                } else if (spp == 3) {
                    for (uint32_t x = 0; x < w; ++x) {
                        dr[x] = static_cast<uint8_t>((77 * sr[3 * x] + 150 * sr[3 * x + 1] + 29 * sr[3 * x + 2] + 128) >> 8);
                    }
                } else {
                    for (uint32_t x = 0; x < w; ++x) {
                        int l = (77 * sr[spp * x] + 150 * sr[spp * x + 1] + 29 * sr[spp * x + 2] + 128) >> 8;
                        int a = sr[spp * x + 3];
                        dr[x] = static_cast<uint8_t>((l * a + 255 * (255 - a) + 127) / 255);
                    }
                }
            }
            y_cur += rows_this;
        }
        out_pages.push_back(std::move(pg));
    }
    return !out_pages.empty();
}

} // namespace sd
