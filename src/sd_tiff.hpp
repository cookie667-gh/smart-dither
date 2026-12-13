#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "sd_image_io.hpp"
#include "sd_image_orientation.hpp"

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
    constexpr size_t kMaxReserveBytes = 64u * 1024u * 1024u;
    const size_t safe_expected = (expected > kMaxReserveBytes) ? kMaxReserveBytes : expected;
    dst.reserve(safe_expected);
    size_t i = 0;
    while (i < slen && dst.size() < expected) {
        int8_t n = static_cast<int8_t>(src[i++]);
        if (n >= 0) {
            size_t cnt = static_cast<size_t>(n) + 1;
            if (cnt > slen - i || cnt > expected - dst.size()) return false;
            dst.insert(dst.end(), src + i, src + i + cnt);
            i += cnt;
        } else if (n != -128) {
            size_t cnt = static_cast<size_t>(1 - static_cast<int>(n));
            if (i >= slen || cnt > expected - dst.size()) return false;
            dst.insert(dst.end(), cnt, src[i++]);
        }
    }
    return dst.size() == expected;
}

// TIFF LZW (MSB-first, EarlyChange=1)
inline bool decompress_lzw(const uint8_t* src, size_t slen, std::vector<uint8_t>& dst, size_t expected) {
    dst.clear();
    constexpr size_t kMaxReserveBytes = 64u * 1024u * 1024u;
    const size_t safe_expected = (expected > kMaxReserveBytes) ? kMaxReserveBytes : expected;
    dst.reserve(safe_expected);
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
    return dst.size() == expected;
}

inline uint8_t reverse_bits(uint8_t v) {
    v = static_cast<uint8_t>((v >> 4) | (v << 4));
    v = static_cast<uint8_t>(((v & 0xCCu) >> 2) | ((v & 0x33u) << 2));
    return static_cast<uint8_t>(((v & 0xAAu) >> 1) | ((v & 0x55u) << 1));
}

inline bool read_ifd_header(const TiffReader& tr, uint32_t offset,
                            uint16_t& num_entries, size_t& pos) {
    if (offset < 8 || static_cast<size_t>(offset) >= tr.n || tr.n - offset < 6) return false;
    num_entries = tr.u16(offset);
    pos = static_cast<size_t>(offset) + 2;
    return static_cast<size_t>(num_entries) * 12 + 4 <= tr.n - pos;
}

} // namespace detail

inline bool is_tiff_bytes(std::span<const uint8_t> b) {
    if (b.size() < 8) return false;
    bool le = (b[0] == 'I' && b[1] == 'I' && b[2] == 42 && b[3] == 0);
    bool be = (b[0] == 'M' && b[1] == 'M' && b[2] == 0  && b[3] == 42);
    return le || be;
}

// Enumerate page offsets before decoding. The offset order is the document order.
inline bool list_tiff_pages(std::span<const uint8_t> bytes, std::vector<uint32_t>& offsets,
                            std::string& err) {
    if (!is_tiff_bytes(bytes)) { err = "Keine gueltige Classic-TIFF-Datei."; return false; }
    const detail::TiffReader tr{bytes.data(), bytes.size(), bytes[0] == 'I'};
    std::unordered_set<uint32_t> visited;
    for (uint32_t offset = tr.u32(4); offset != 0;) {
        if (offsets.size() >= 20000) { err = "TIFF: Zu viele Seiten."; return false; }
        if (!visited.insert(offset).second) {
            err = "TIFF: Zyklischer IFD-Zeiger erkannt.";
            return false;
        }
        uint16_t entries = 0;
        size_t pos = 0;
        if (!detail::read_ifd_header(tr, offset, entries, pos)) {
            err = "Beschaedigter TIFF-IFD.";
            return false;
        }
        offsets.push_back(offset);
        offset = tr.u32(pos + static_cast<size_t>(entries) * 12);
    }
    if (!offsets.empty()) return true;
    err = "TIFF: Keine Seiten gefunden.";
    return false;
}

inline bool decode_tiff_page(std::span<const uint8_t> bytes, uint32_t ifd_offset,
                             DecodedPage& pg, std::string& err) {
    if (!is_tiff_bytes(bytes)) { err = "Keine gueltige Classic-TIFF-Datei."; return false; }
    const detail::TiffReader tr{bytes.data(), bytes.size(), bytes[0] == 'I'};
    uint16_t num_entries = 0;
    size_t pos = 0;
    if (!detail::read_ifd_header(tr, ifd_offset, num_entries, pos)) {
        err = "Beschaedigter TIFF-IFD.";
        return false;
    }

    uint32_t w = 0, h = 0, rows_per_strip = 0;
    uint16_t comp = 1, photo = 1, spp = 1, planar = 1, predictor = 1, res_unit = 2;
    uint16_t fill_order = 1, orientation = 1;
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
            case 266: fill_order = static_cast<uint16_t>(scalar_u32()); break;
            case 273: strip_offs = tr.read_u32_array(type, cnt, voff, ep + 8); break;
            case 274: orientation = static_cast<uint16_t>(scalar_u32()); break;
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

    if (w == 0 || h == 0 || strip_offs.empty() || strip_offs.size() != strip_cnts.size()) {
        err = "TIFF: Fehlende Dimensionen oder Strips (Tiled-TIFF nicht unterstuetzt).";
        return false;
    }
    if (w > static_cast<uint32_t>(INT_MAX) || h > static_cast<uint32_t>(INT_MAX) ||
        static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > (512ULL << 20)) {
        err = "TIFF: Ungueltige oder zu grosse Bilddimensionen.";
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
    if ((fill_order != 1 && fill_order != 2) || orientation < 1 || orientation > 8) {
        err = "TIFF: Ungueltige Bitreihenfolge oder Orientierung.";
        return false;
    }
    if (predictor != 1 && !(predictor == 2 && bit_depth == 8)) {
        err = "TIFF: Nicht unterstuetzter Predictor.";
        return false;
    }
    const bool gray = photo <= 1 && (spp == 1 || (spp == 2 && bit_depth == 8));
    const bool rgb = photo == 2 && bit_depth == 8 && (spp == 3 || spp == 4);
    const bool palette = photo == 3 && spp == 1;
    if (!gray && !rgb && !palette) {
        err = "TIFF: Nicht unterstuetzte PhotometricInterpretation/Kanalzahl.";
        return false;
    }
    std::vector<uint8_t> palette_gray;
    if (palette) {
        const size_t colors = size_t{1} << bit_depth;
        if (colormap.size() != 3 * colors) {
            err = "TIFF: Ungueltige ColorMap.";
            return false;
        }
        palette_gray.resize(colors);
        for (size_t i = 0; i < colors; ++i) {
            const auto r = colormap[i] >> 8;
            const auto g = colormap[colors + i] >> 8;
            const auto b = colormap[2 * colors + i] >> 8;
            palette_gray[i] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b + 128) >> 8);
        }
    }
    if (rows_per_strip == 0 || rows_per_strip > h) rows_per_strip = h;
    if (strip_offs.size() != (h - 1) / rows_per_strip + 1) {
        err = "TIFF: Ungueltige Anzahl von Strips.";
        return false;
    }

    const size_t row_bytes = (bit_depth == 1)
        ? static_cast<size_t>((w + 7) >> 3)
        : static_cast<size_t>(w) * static_cast<size_t>(spp);

    pg.width = static_cast<int>(w);
    pg.height = static_cast<int>(h);
    pg.dpi_x = pg.dpi_y = 0.0f;
    if ((res_unit == 2 || res_unit == 3) && xres > 0.0 && yres > 0.0) {
        double mul = (res_unit == 3) ? 2.54 : 1.0;
        pg.dpi_x = static_cast<float>(xres * mul);
        pg.dpi_y = static_cast<float>(yres * mul);
    }
    pg.gray.resize(static_cast<size_t>(w) * static_cast<size_t>(h));

    std::vector<uint8_t> strip_raw, reversed;
    uint32_t y_cur = 0;
    for (size_t s = 0; s < strip_offs.size(); ++s) {
        uint32_t rows_this = std::min(rows_per_strip, h - y_cur);
        size_t expect = static_cast<size_t>(rows_this) * row_bytes;
        size_t soff = strip_offs[s], scnt = strip_cnts[s];
        if (scnt == 0 || soff > tr.n || scnt > tr.n - soff) {
            err = "TIFF: Fehlender Strip oder Strip ausserhalb der Datei.";
            return false;
        }
        const uint8_t* sptr = tr.d + soff;
        if (fill_order == 2) {
            reversed.resize(scnt);
            std::transform(sptr, sptr + scnt, reversed.begin(), detail::reverse_bits);
            sptr = reversed.data();
        }

        if (comp == 1) {
            if (scnt < expect) { err = "TIFF: Unvollstaendiger Raw-Strip."; return false; }
            strip_raw.assign(sptr, sptr + expect);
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
            if (!sd::zlib_decode_buffer(sptr, scnt, expect, strip_raw)) {
                err = "TIFF: Deflate-Dekompression fehlgeschlagen."; return false;
            }
        } else {
            err = "TIFF: Kompression " + std::to_string(comp) + " nicht unterstuetzt (unterstuetzt: Raw/PackBits/LZW/Deflate).";
            return false;
        }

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
                    dr[x] = palette ? palette_gray[bit]
                                    : ((white_is_zero ? (bit == 0) : (bit != 0)) ? 255 : 0);
                }
            } else if (palette) {
                for (uint32_t x = 0; x < w; ++x) dr[x] = palette_gray[sr[x]];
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
    orient_gray(pg.gray, pg.width, pg.height, pg.dpi_x, pg.dpi_y, orientation);
    return true;
}

} // namespace sd
