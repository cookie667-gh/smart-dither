#include "smartdither_c_api.h"
#include "sd_parallel.hpp"
#include "sd_preprocess.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#include "stb_image.h"
#undef STB_IMAGE_IMPLEMENTATION

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#undef STB_IMAGE_WRITE_IMPLEMENTATION

#include "sd_png1bit.hpp"
#include "sd_jbig2_dyn.hpp"
#include "sd_tiff.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static fs::path get_executable_dir(const char* argv0) {
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return fs::path(buf).parent_path();
    }
#elif defined(__linux__)
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec && !self.empty()) {
        return self.parent_path();
    }
#endif
    if (argv0 && *argv0) {
        fs::path p = fs::weakly_canonical(fs::path(argv0), ec);
        if (!ec && !p.empty()) return p.parent_path();
    }
    return fs::current_path(ec);
}

static double ms_since(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

static std::string to_lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

static bool is_supported_image_ext(const fs::path& p) {
    std::string e = to_lower(p.extension().string());
    return e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".bmp" ||
           e == ".tif" || e == ".tiff" || e == ".pbm" || e == ".pgm" || e == ".ppm" || e == ".tga";
}

static bool natural_less(const fs::path& pa, const fs::path& pb) {
    std::string a = to_lower(pa.filename().string());
    std::string b = to_lower(pb.filename().string());
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
            size_t i0 = i, j0 = j;
            while (i < a.size() && std::isdigit(static_cast<unsigned char>(a[i]))) ++i;
            while (j < b.size() && std::isdigit(static_cast<unsigned char>(b[j]))) ++j;
            std::string sa = a.substr(i0, i - i0), sb = b.substr(j0, j - j0);
            size_t za = sa.find_first_not_of('0'), zb = sb.find_first_not_of('0');
            std::string na = (za == std::string::npos) ? "0" : sa.substr(za);
            std::string nb = (zb == std::string::npos) ? "0" : sb.substr(zb);
            if (na.size() != nb.size()) return na.size() < nb.size();
            if (na != nb) return na < nb;
        } else {
            if (a[i] != b[j]) return a[i] < b[j];
            ++i; ++j;
        }
    }
    return a.size() < b.size();
}

static fs::path next_available_path(const fs::path& p) {
    if (!fs::exists(p)) return p;
    fs::path dir = p.parent_path();
    std::string stem = p.stem().string();
    std::string ext = p.extension().string();
    for (int i = 1; i < 10000; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "_%02d", i);
        fs::path cand = dir / (stem + buf + ext);
        if (!fs::exists(cand)) return cand;
    }
    return p;
}

static std::vector<fs::path> expand_inputs(const std::vector<std::string>& raw_args) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& arg : raw_args) {
        if (arg.find('*') != std::string::npos || arg.find('?') != std::string::npos) {
            fs::path p(arg);
            fs::path dir = p.has_parent_path() ? p.parent_path() : fs::current_path(ec);
            std::string pat = p.filename().string();
            std::string rx_str = "^";
            for (char c : pat) {
                if (c == '*') rx_str += ".*";
                else if (c == '?') rx_str += ".";
                else if (std::strchr(".^$+()[]{}|\\", c)) { rx_str += '\\'; rx_str += c; }
                else rx_str += c;
            }
            rx_str += "$";
            std::regex rx(rx_str, std::regex::icase);
            std::vector<fs::path> matches;
            if (fs::is_directory(dir, ec)) {
                for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                    if (entry.is_regular_file(ec) && std::regex_match(entry.path().filename().string(), rx))
                        matches.push_back(entry.path());
                }
            }
            std::sort(matches.begin(), matches.end(), natural_less);
            out.insert(out.end(), matches.begin(), matches.end());
        } else if (fs::is_directory(arg, ec)) {
            std::vector<fs::path> matches;
            for (const auto& entry : fs::directory_iterator(arg, fs::directory_options::skip_permission_denied, ec)) {
                if (entry.is_regular_file(ec) && is_supported_image_ext(entry.path()))
                    matches.push_back(entry.path());
            }
            std::sort(matches.begin(), matches.end(), natural_less);
            out.insert(out.end(), matches.begin(), matches.end());
        } else if (fs::is_regular_file(arg, ec)) {
            out.emplace_back(arg);
        } else {
            std::cerr << "Hinweis: Eingabe nicht gefunden oder kein regulaeres Bild: " << arg << "\n";
        }
    }
    return out;
}

struct Options {
    int mode = SD_METHOD_STRUCTURE_AWARE;
    std::string method_name = "structure_aware";
    float gamma = 1.0f;
    float sharpen = 0.6f;
    float dpi_override = 0.0f;
    bool no_stretch = false;
    bool upscale_2x = false;
    bool hq_dbs = false;
    bool fit_a4 = false;
    bool fit_a4_explicit = false;
    bool deskew = false;
    bool clean_borders = false;
    bool fast_jb2 = false;
    bool lossy_safe = false;
    bool parallel = true;
    bool profile = false;
    std::string explicit_output;
    std::vector<std::string> positional;
};

struct PageTask {
    fs::path source_path;
    int page_index = 0;
    int total_in_file = 1;
    sd::DecodedPage decoded;
    bool predecoded = false;
};

struct PageResult {
    std::vector<uint8_t> packed;
    int width = 0;
    int height = 0;
    float dpi_x = 300.0f;
    float dpi_y = 300.0f;
    std::string backend;
    double ms_pre = 0.0, ms_prep = 0.0, ms_rlsa = 0.0, ms_core = 0.0;
    bool ok = false;
    std::string err;
};

static int compute_jbig2_flags(const Options& opt) {
    if (opt.mode == SD_METHOD_BAYER4) return 8;
    if (opt.lossy_safe)               return 6;
    if (opt.fast_jb2)                 return 16;
    return 0;
}

static bool read_file_bytes(const fs::path& p, std::vector<uint8_t>& out, std::string& err) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) { err = "Kann Datei nicht oeffnen: " + p.string(); return false; }
    std::streamoff sz = ifs.tellg();
    if (sz <= 0 || sz > static_cast<std::streamoff>(INT_MAX)) {
        err = "Ungueltige oder zu grosse Datei: " + p.string();
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz))) {
        err = "Lesefehler: " + p.string();
        return false;
    }
    return true;
}

static PageResult dither_gray_page(
    std::vector<uint8_t> gray, int w, int h, float raw_dx, float raw_dy,
    const Options& opt, int max_bands, Clock::time_point t0
) {
    PageResult res;
    if (w <= 0 || h <= 0 || gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
        res.err = "Ungueltige Bilddimensionen.";
        return res;
    }
    float dx = (opt.dpi_override > 0.0f) ? opt.dpi_override : (raw_dx > 0.0f ? raw_dx : 300.0f);
    float dy = (opt.dpi_override > 0.0f) ? opt.dpi_override : (raw_dy > 0.0f ? raw_dy : dx);
    if (opt.dpi_override <= 0.0f && opt.fit_a4 && (std::fabs(dx - 72.0f) < 1.0f || std::fabs(dx - 96.0f) < 1.0f)) {
        dx = dy = 300.0f;
    }

    auto t_pre0 = Clock::now();
    if (opt.deskew) {
        sd::deskew_gray(gray, w, h, max_bands);
    }
    if (opt.clean_borders) {
        sd::clean_borders_gray(gray, w, h, dx, dy, max_bands);
    }
    auto t_pre1 = Clock::now();

    if (opt.upscale_2x) {
        int nw = w * 2, nh = h * 2;
        std::vector<uint8_t> up(static_cast<size_t>(nw) * static_cast<size_t>(nh));
        stbir_resize(gray.data(), w, h, w, up.data(), nw, nh, nw,
                     STBIR_1CHANNEL, STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, STBIR_FILTER_CATMULLROM);
        gray.swap(up);
        w = nw; h = nh;
        dx *= 2.0f; dy *= 2.0f;
    }

    if (opt.fit_a4) {
        int a4_w = static_cast<int>(std::lround(8.267716535 * dx));
        int a4_h = static_cast<int>(std::lround(11.692913386 * dy));
        if (w > a4_w || h > a4_h) {
            double sc = std::min(static_cast<double>(a4_w) / w, static_cast<double>(a4_h) / h);
            int nw = std::max(1, static_cast<int>(std::lround(w * sc)));
            int nh = std::max(1, static_cast<int>(std::lround(h * sc)));
            std::vector<uint8_t> canvas(static_cast<size_t>(a4_w) * static_cast<size_t>(a4_h), 255);
            int ox = (a4_w - nw) / 2;
            int oy = (a4_h - nh) / 2;
            stbir_resize(gray.data(), w, h, w,
                         canvas.data() + static_cast<size_t>(oy) * a4_w + ox, nw, nh, a4_w,
                         STBIR_1CHANNEL, STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, STBIR_FILTER_CATMULLROM);
            gray.swap(canvas);
            w = a4_w; h = a4_h;
        } else if (w != a4_w || h != a4_h) {
            std::vector<uint8_t> canvas(static_cast<size_t>(a4_w) * static_cast<size_t>(a4_h), 255);
            int ox = (a4_w - w) / 2;
            int oy = (a4_h - h) / 2;
            for (int y = 0; y < h; ++y)
                std::memcpy(canvas.data() + static_cast<size_t>(oy + y) * a4_w + ox,
                            gray.data() + static_cast<size_t>(y) * w, static_cast<size_t>(w));
            gray.swap(canvas);
            w = a4_w; h = a4_h;
        }
    }

    const int row_bytes = (w + 7) >> 3;
    res.packed.resize(static_cast<size_t>(h) * static_cast<size_t>(row_bytes));
    res.width = w; res.height = h; res.dpi_x = dx; res.dpi_y = dy;

    if (sd_pack_1bit_if_binary(gray.data(), res.packed.data(), w, h) == 1) {
        res.ms_pre = ms_since(t_pre0, t_pre1);
        res.ms_prep = ms_since(t_pre1, Clock::now());
        res.backend = "1-Bit-FastPath";
        res.ok = true;
        return res;
    }

    auto t_prep0 = Clock::now();
    float p_white_inv = 1.0f, p_low_text = 0.0f, inv_span_text = 1.0f;
    if (!opt.no_stretch) {
        float p02 = 0.0f, p2 = 0.0f, p98 = 255.0f;
        sd_fast_percentiles_u8(gray.data(), w, h, 0.2f, 2.0f, 98.0f, &p02, &p2, &p98);
        float p_white = std::max(p98, 200.0f);
        p_white_inv = 255.0f / p_white;
        p_low_text = p02 / 255.0f;
        float p_high_text = std::max(p98 / 255.0f, p_low_text + 0.1f);
        inv_span_text = 1.0f / (p_high_text - p_low_text);
    }
    auto t_prep1 = Clock::now();

    int tm_w = (w + 1) / 2, tm_h = (h + 1) / 2;
    int scale_factor = (std::max(w, h) >= 3500) ? 2 : 1;
    std::vector<uint8_t> tm_half(static_cast<size_t>(tm_w) * static_cast<size_t>(tm_h));
    if (sd_build_rlsa_mask(gray.data(), tm_half.data(), w, h, p_white_inv, scale_factor, max_bands) != 0) {
        res.err = "RLSA-Maskenerzeugung fehlgeschlagen (Speicherfehler).";
        return res;
    }
    auto t_rlsa = Clock::now();

    if (sd_process_pipeline(
        gray.data(), tm_half.data(), res.packed.data(),
        w, h, tm_w, tm_h, opt.mode,
        p_white_inv, p_low_text, inv_span_text,
        opt.gamma, opt.sharpen,
        0, opt.hq_dbs ? 1 : 0, max_bands
    ) != 0) {
        res.err = "Dithering-Pipeline fehlgeschlagen.";
        return res;
    }
    auto t_core = Clock::now();

    res.ms_pre  = ms_since(t_pre0, t_pre1);
    res.ms_prep = ms_since(t_prep0, t_prep1);
    res.ms_rlsa = ms_since(t_prep1, t_rlsa);
    res.ms_core = ms_since(t_rlsa, t_core);
    res.backend = "C++20-Core";
    res.ok = true;
    return res;
}

static PageResult process_task(PageTask& task, const Options& opt, int max_bands) {
    auto t0 = Clock::now();
    if (task.predecoded) {
        return dither_gray_page(std::move(task.decoded.gray), task.decoded.width, task.decoded.height,
                                task.decoded.dpi_x, task.decoded.dpi_y, opt, max_bands, t0);
    }
    PageResult res;
    std::vector<uint8_t> file_bytes;
    if (!read_file_bytes(task.source_path, file_bytes, res.err)) return res;

    if (sd::is_tiff_bytes(file_bytes)) {
        std::vector<sd::DecodedPage> pgs;
        if (!sd::decode_tiff_pages(file_bytes, pgs, res.err) || pgs.empty()) return res;
        file_bytes.clear(); file_bytes.shrink_to_fit();
        return dither_gray_page(std::move(pgs[0].gray), pgs[0].width, pgs[0].height,
                                pgs[0].dpi_x, pgs[0].dpi_y, opt, max_bands, t0);
    }

    float rx = 0.0f, ry = 0.0f;
    sd::read_image_dpi(file_bytes, rx, ry);

    int info_w = 0, info_h = 0, info_comp = 0;
    bool has_alpha = stbi_info_from_memory(file_bytes.data(), static_cast<int>(file_bytes.size()), &info_w, &info_h, &info_comp)
                     && (info_comp == 2 || info_comp == 4);
    int w = 0, h = 0, comp = 0;
    int req_comp = has_alpha ? 0 : 1;
    unsigned char* decoded = stbi_load_from_memory(file_bytes.data(), static_cast<int>(file_bytes.size()), &w, &h, &comp, req_comp);
    if (!decoded || w <= 0 || h <= 0) {
        res.err = "Bild-Dekodierung fehlgeschlagen: " + task.source_path.string();
        return res;
    }

    std::vector<uint8_t> gray(static_cast<size_t>(w) * static_cast<size_t>(h));
    const size_t npix = gray.size();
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
    file_bytes.clear(); file_bytes.shrink_to_fit();

    return dither_gray_page(std::move(gray), w, h, rx, ry, opt, max_bands, t0);
}

static void print_help() {
    std::cout <<
        "smart-dither v8.1.0 (Standalone C++20 Zero-Dependency CLI)\n"
        "Usage: smart-dither <input(s)|folder> [output.(png|jb2|pdf)] [options]\n\n"
        "Inputs: PNG, JPEG, BMP, TGA, PNM, Single- & Multi-Page TIFF (Raw/PackBits/LZW/Deflate), or folders.\n"
        "Default: Structure-Aware (Sign-Lap-SF4); --fit-a4 is automatic for PDF output.\n\n"
        "Options:\n"
        "  -o, --output <path>  Explicit output file path\n"
        "  --deskew             Straighten pages (+-5 deg, projection variance + confidence check)\n"
        "  --clean-borders      Clean borders, hole punches and staples (whiteout outside content box)\n"
        "  --hq                 High-quality 2-pass Constrained DBS refinement\n"
        "  --fs                 Classic Floyd-Steinberg dithering\n"
        "  --burkes             Burkes error diffusion\n"
        "  --bayer4             4x4 ordered Bayer dither (JBIG2 Halftone flags=8)\n"
        "  --fit-a4             Center <=A4 with white borders; downscale >A4 in 8-bit (auto for PDF)\n"
        "  --no-fit             Disable automatic A4 fitting for PDF output\n"
        "  --dpi <N>            Override input DPI (e.g. 300)\n"
        "  --fast               JBIG2 fast profile (flags=16)\n"
        "  --lossy-safe         JBIG2 Xerox-safe symbol profile (flags=6)\n"
        "  --profile            Print stage timings (Pre/Prep/RLSA/Core/Save)\n"
        "  --version            Print version\n"
        "  -h, --help           Show this help message\n";
}

static bool parse_float_arg(const char* s, float& out) {
    try {
        size_t idx = 0;
        std::string str(s);
        float v = std::stof(str, &idx);
        if (idx != str.size() || !std::isfinite(v)) return false;
        out = v;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        else if (a == "--version") { std::cout << "smart-dither 8.1.0 (C++20 /MT)\n"; return 0; }
        else if (a == "--sa") { opt.mode = SD_METHOD_STRUCTURE_AWARE; opt.method_name = "structure_aware"; }
        else if (a == "--hq") { opt.mode = SD_METHOD_STRUCTURE_AWARE; opt.method_name = "structure_aware"; opt.hq_dbs = true; }
        else if (a == "--fs") { opt.mode = SD_METHOD_FS; opt.method_name = "floyd_steinberg"; opt.hq_dbs = false; }
        else if (a == "--burkes") { opt.mode = SD_METHOD_BURKES; opt.method_name = "burkes"; opt.hq_dbs = false; }
        else if (a == "--bayer4") { opt.mode = SD_METHOD_BAYER4; opt.method_name = "bayer4"; opt.hq_dbs = false; }
        else if (a == "--deskew") opt.deskew = true;
        else if (a == "--clean-borders") opt.clean_borders = true;
        else if (a == "--fit-a4") { opt.fit_a4 = true; opt.fit_a4_explicit = true; }
        else if (a == "--no-fit") { opt.fit_a4 = false; opt.fit_a4_explicit = true; }
        else if (a == "--fast") opt.fast_jb2 = true;
        else if (a == "--lossy-safe") opt.lossy_safe = true;
        else if (a == "--profile") opt.profile = true;
        else if (a == "--no-parallel") opt.parallel = false;
        else if (a == "--no-stretch") opt.no_stretch = true;
        else if (a == "-u" || a == "--upscale") opt.upscale_2x = true;
        else if (a == "-o" || a == "--output") {
            if (i + 1 >= argc) { std::cerr << "Fehlender Wert fuer Option: " << a << "\n"; return 2; }
            opt.explicit_output = argv[++i];
        } else if (a == "--dpi") {
            if (i + 1 >= argc || !parse_float_arg(argv[++i], opt.dpi_override) || opt.dpi_override <= 0.0f) {
                std::cerr << "Ungueltiger Wert fuer --dpi (> 0 erwartet).\n"; return 2;
            }
        } else if (a == "--gamma") {
            if (i + 1 >= argc || !parse_float_arg(argv[++i], opt.gamma) || opt.gamma <= 0.0f) {
                std::cerr << "Ungueltiger Wert fuer --gamma (> 0 erwartet).\n"; return 2;
            }
        } else if (a == "--sharpen") {
            if (i + 1 >= argc || !parse_float_arg(argv[++i], opt.sharpen) || opt.sharpen < 0.0f) {
                std::cerr << "Ungueltiger Wert fuer --sharpen (>= 0 erwartet).\n"; return 2;
            }
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "Unbekannte Option: " << a << "\n"; return 2;
        } else {
            opt.positional.push_back(a);
        }
    }
    if (opt.positional.empty()) { print_help(); return 1; }

    fs::path output_arg = opt.explicit_output;
    std::vector<std::string> input_specs = opt.positional;
    if (output_arg.empty() && input_specs.size() >= 2) {
        std::string last = input_specs.back();
        std::string ext = to_lower(fs::path(last).extension().string());
        std::error_code ec;
        if (last.find('*') == std::string::npos && !fs::is_directory(last, ec) &&
            (ext == ".pdf" || ext == ".jb2" || ext == ".jbig2" || (!fs::exists(last, ec) && (ext == ".png" || ext == ".pbm")))) {
            output_arg = fs::path(last);
            input_specs.pop_back();
        }
    }

    std::string out_ext = to_lower(output_arg.extension().string());
    if (!opt.fit_a4_explicit && out_ext == ".pdf") {
        opt.fit_a4 = true;
    }

    auto files = expand_inputs(input_specs);
    if (files.empty()) { std::cerr << "Keine Eingabedateien gefunden.\n"; return 1; }

    auto t_all0 = Clock::now();
    std::vector<PageTask> tasks;
    tasks.reserve(files.size());
    for (const auto& f : files) {
        std::string ext = to_lower(f.extension().string());
        if (ext == ".tif" || ext == ".tiff") {
            std::vector<uint8_t> bytes;
            std::string err;
            if (!read_file_bytes(f, bytes, err)) { std::cerr << "Fehler: " << err << "\n"; return 1; }
            std::vector<sd::DecodedPage> pgs;
            if (!sd::decode_tiff_pages(bytes, pgs, err)) { std::cerr << "Fehler (" << f.filename().string() << "): " << err << "\n"; return 1; }
            int tot = static_cast<int>(pgs.size());
            for (int k = 0; k < tot; ++k) {
                PageTask t;
                t.source_path = f; t.page_index = k; t.total_in_file = tot;
                t.decoded = std::move(pgs[static_cast<size_t>(k)]);
                t.predecoded = true;
                tasks.push_back(std::move(t));
            }
        } else {
            PageTask t; t.source_path = f;
            tasks.push_back(std::move(t));
        }
    }

    fs::path exe_dir = get_executable_dir(argc > 0 ? argv[0] : nullptr);
    sd::Jbig2Lib jb2;
    int cpus = sd::resolve_threads(0);
    bool do_parallel = (tasks.size() > 1) && opt.parallel;
    int bands_per_page = do_parallel ? std::max(1, cpus / static_cast<int>(std::min<size_t>(tasks.size(), static_cast<size_t>(cpus)))) : cpus;

    bool is_multipage = (tasks.size() > 1) && (out_ext == ".pdf" || out_ext == ".jb2" || out_ext == ".jbig2");

    std::vector<PageResult> results(tasks.size());
    if (do_parallel) {
        std::atomic<size_t> next_idx{0};
        int nworkers = std::min<int>(cpus, static_cast<int>(tasks.size()));
        sd::parallel_bands(nworkers, [&](int, int) {
            for (;;) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= tasks.size()) break;
                results[idx] = process_task(tasks[idx], opt, bands_per_page);
            }
        });
    } else {
        for (size_t i = 0; i < tasks.size(); ++i)
            results[i] = process_task(tasks[i], opt, cpus);
    }
    auto t_dither = Clock::now();

    for (size_t i = 0; i < results.size(); ++i) {
        if (!results[i].ok) { std::cerr << "Fehler: " << results[i].err << "\n"; return 1; }
    }

    int jb2_flags = compute_jbig2_flags(opt);

    if (is_multipage) {
        if (!jb2.load(exe_dir)) {
            std::cerr << "Fehler: jbig2_wic.dll / libjbig2.so nicht gefunden (JBIG2_DLL_PATH oder C:\\Program Files\\JBIG2-WIC).\n";
            return 1;
        }
        std::vector<sd::Jbig2PageInput> pages(results.size());
        for (size_t i = 0; i < results.size(); ++i) {
            pages[i] = { results[i].packed.data(),
                         static_cast<uint32_t>(results[i].width),
                         static_cast<uint32_t>(results[i].height),
                         static_cast<uint32_t>((results[i].width + 7) >> 3),
                         static_cast<double>(results[i].dpi_x),
                         static_cast<double>(results[i].dpi_y) };
        }
        fs::path abs_out = next_available_path(fs::absolute(output_arg));
        size_t out_sz = 0;
        if (out_ext == ".pdf") {
            if (!jb2.encode_pdf || !jb2.free_pdf_output) {
                std::cerr << "DLL unterstuetzt jbig2_encode_pdf_1bpp nicht.\n"; return 1;
            }
            sd::Jbig2PdfOutput pdf_out{};
            int rc = jb2.encode_pdf(pages.data(), static_cast<uint32_t>(pages.size()), jb2_flags, &pdf_out);
            if (rc != 0) { std::cerr << "Multi-Page PDF Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1; }
            bool ok_w = sd::write_jbig2_pdf(abs_out, pages, pdf_out, &out_sz);
            jb2.free_pdf_output(&pdf_out);
            if (!ok_w) { std::cerr << "PDF-Speicherfehler: " << abs_out.string() << "\n"; return 1; }
        } else {
            uint8_t* out_buf = nullptr;
            int rc = jb2.encode_multipage ? jb2.encode_multipage(pages.data(), static_cast<uint32_t>(pages.size()), jb2_flags, &out_buf, &out_sz) : -99;
            if (rc != 0 || !out_buf || out_sz == 0) {
                if (out_buf) jb2.free_buffer(out_buf);
                std::cerr << "Multi-Page JBIG2 Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1;
            }
            std::ofstream ofs(abs_out, std::ios::binary);
            if (!ofs) {
                jb2.free_buffer(out_buf);
                std::cerr << "JBIG2-Speicherfehler: " << abs_out.string() << "\n"; return 1;
            }
            ofs.write(reinterpret_cast<const char*>(out_buf), static_cast<std::streamsize>(out_sz));
            ofs.close();
            jb2.free_buffer(out_buf);
            if (ofs.fail()) {
                std::cerr << "JBIG2-Speicherfehler: " << abs_out.string() << "\n"; return 1;
            }
        }
        auto t_end = Clock::now();
        std::cout << "[" << results[0].backend << " | " << opt.method_name << " | " << tasks.size() << " Seiten] "
                  << (out_ext == ".pdf" ? "Multi-Page-PDF" : "Multi-Page-JBIG2") << " gespeichert: "
                  << abs_out.string() << " (" << (ms_since(t_all0, t_end) / 1000.0) << " s, "
                  << (out_sz / 1024.0) << " KB)\n";
        if (opt.profile) {
            std::cout << "  Profile: Dither " << ms_since(t_all0, t_dither) << " ms | Encode+Save "
                      << ms_since(t_dither, t_end) << " ms | DLL: " << jb2.loaded_path << "\n";
        }
        return 0;
    }

    for (size_t i = 0; i < tasks.size(); ++i) {
        const auto& r = results[i];
        std::string page_sfx;
        if (tasks[i].total_in_file > 1 || (!output_arg.empty() && tasks.size() > 1)) {
            char pbuf[16];
            std::snprintf(pbuf, sizeof(pbuf), "_p%03zu", tasks.size() > 1 && tasks[i].total_in_file <= 1 ? (i + 1) : static_cast<size_t>(tasks[i].page_index + 1));
            page_sfx = pbuf;
        }
        fs::path target;
        if (!output_arg.empty()) {
            if (tasks.size() == 1) {
                target = output_arg;
            } else {
                std::string ext_out = output_arg.extension().string();
                if (ext_out.empty()) ext_out = ".png";
                target = output_arg.parent_path() / (output_arg.stem().string() + page_sfx + ext_out);
            }
        } else {
            target = tasks[i].source_path.parent_path() /
                (tasks[i].source_path.stem().string() + page_sfx + (opt.mode == SD_METHOD_STRUCTURE_AWARE ? "_sa" : "_dither") + ".png");
        }
        target = next_available_path(fs::absolute(target));
        std::string ext = to_lower(target.extension().string());

        auto t_sv0 = Clock::now();
        if (ext == ".png") {
            if (!sd::write_png_1bit(target, r.packed.data(), r.width, r.height, r.dpi_x, r.dpi_y)) {
                std::cerr << "PNG-Speicherfehler: " << target.string() << "\n"; return 1;
            }
        /* Raw-PBM (P4) vorerst auskommentiert (kaum praktischer Nutzen, wird spaeter entfernt):
        } else if (ext == ".pbm") {
            if (!sd::write_pbm_1bit(target, r.packed.data(), r.width, r.height)) {
                std::cerr << "PBM-Speicherfehler: " << target.string() << "\n"; return 1;
            }
        */
        } else if (ext == ".pbm") {
            std::cerr << "PBM-Ausgabe ist vorerst deaktiviert (bitte .png, .jb2 oder .pdf verwenden).\n"; return 1;
        } else if (ext == ".jb2" || ext == ".jbig2" || ext == ".pdf") {
            if (!jb2.load(exe_dir)) { std::cerr << "Fehler: jbig2_wic.dll / libjbig2.so nicht gefunden.\n"; return 1; }
            uint8_t* out_buf = nullptr;
            size_t out_sz = 0;
            if (ext == ".pdf") {
                if (!jb2.encode_pdf || !jb2.free_pdf_output) { std::cerr << "DLL unterstuetzt jbig2_encode_pdf_1bpp nicht.\n"; return 1; }
                std::vector<sd::Jbig2PageInput> pg{{ r.packed.data(),
                    static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height),
                    static_cast<uint32_t>((r.width + 7) >> 3),
                    static_cast<double>(r.dpi_x), static_cast<double>(r.dpi_y) }};
                sd::Jbig2PdfOutput pdf_out{};
                int rc = jb2.encode_pdf(pg.data(), 1, jb2_flags, &pdf_out);
                if (rc != 0) { std::cerr << "PDF Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1; }
                bool ok_w = sd::write_jbig2_pdf(target, pg, pdf_out, &out_sz);
                jb2.free_pdf_output(&pdf_out);
                if (!ok_w) { std::cerr << "PDF-Speicherfehler: " << target.string() << "\n"; return 1; }
            } else {
                int rc = jb2.encode_1bpp(r.packed.data(),
                    static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height),
                    static_cast<uint32_t>((r.width + 7) >> 3),
                    static_cast<double>(r.dpi_x), static_cast<double>(r.dpi_y),
                    jb2_flags, &out_buf, &out_sz);
                if (rc != 0 || !out_buf || out_sz == 0) {
                    if (out_buf) jb2.free_buffer(out_buf);
                    std::cerr << "JBIG2 Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1;
                }
                std::ofstream ofs(target, std::ios::binary);
                if (!ofs) {
                    jb2.free_buffer(out_buf);
                    std::cerr << "JBIG2-Speicherfehler: " << target.string() << "\n"; return 1;
                }
                ofs.write(reinterpret_cast<const char*>(out_buf), static_cast<std::streamsize>(out_sz));
                ofs.close();
                jb2.free_buffer(out_buf);
                if (ofs.fail()) {
                    std::cerr << "JBIG2-Speicherfehler: " << target.string() << "\n"; return 1;
                }
            }
        } else {
            std::cerr << "Nicht unterstuetztes Ausgabeformat: " << ext << "\n"; return 1;
        }
        auto t_sv1 = Clock::now();
        std::error_code sz_ec;
        auto fsz = fs::file_size(target, sz_ec);
        double kb = sz_ec ? 0.0 : (static_cast<double>(fsz) / 1024.0);
        std::cout << "[" << r.backend << " | " << opt.method_name << "] Gespeichert: "
                  << target.string() << " (" << kb << " KB)\n";
        if (opt.profile) {
            std::cout << "  Profile: Pre " << r.ms_pre << " ms | Prep " << r.ms_prep << " ms | RLSA " << r.ms_rlsa
                      << " ms | Core " << r.ms_core << " ms | Save " << ms_since(t_sv0, t_sv1) << " ms\n";
        }
    }
    return 0;
}
