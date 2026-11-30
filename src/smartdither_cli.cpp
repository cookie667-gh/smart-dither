#include "smartdither_c_api.h"
#include "sd_parallel.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#undef STB_IMAGE_WRITE_IMPLEMENTATION

#include "sd_png1bit.hpp"
#include "sd_jbig2_dyn.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static double ms_since(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

static std::string to_lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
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
    for (const auto& arg : raw_args) {
        if (arg.find('*') != std::string::npos || arg.find('?') != std::string::npos) {
            fs::path p(arg);
            fs::path dir = p.has_parent_path() ? p.parent_path() : fs::current_path();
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
            if (fs::is_directory(dir)) {
                for (const auto& entry : fs::directory_iterator(dir)) {
                    if (entry.is_regular_file() && std::regex_match(entry.path().filename().string(), rx))
                        matches.push_back(entry.path());
                }
            }
            std::sort(matches.begin(), matches.end());
            out.insert(out.end(), matches.begin(), matches.end());
        } else if (fs::is_regular_file(arg)) {
            out.emplace_back(arg);
        }
    }
    return out;
}

struct Options {
    int mode = SD_METHOD_FS;
    std::string method_name = "floyd_steinberg";
    float gamma = 1.0f;
    float sharpen = 0.6f;
    float dpi_override = 0.0f;
    bool no_stretch = false;
    bool upscale_2x = false;
    bool clean_edges = false;
    bool hq_dbs = false;
    bool fit_a4 = false;
    bool fast_jb2 = false;
    bool lossy_safe = false;
    bool parallel = true;
    bool parallel_explicit = false;
    bool profile = false;
    std::string explicit_output;
    std::vector<std::string> positional;
};

struct PageResult {
    std::vector<uint8_t> packed;
    int width = 0;
    int height = 0;
    float dpi_x = 300.0f;
    float dpi_y = 300.0f;
    std::string backend;
    double ms_prep = 0.0, ms_rlsa = 0.0, ms_core = 0.0;
    bool ok = false;
    std::string err;
};

static int compute_jbig2_flags(const Options& opt) {
    if (opt.mode == SD_METHOD_BAYER4) return 8;      // HALFTONE
    if (opt.lossy_safe)               return 6;      // LOSSY_SAFE
    if (opt.fast_jb2)                 return 16;     // FAST
    return 0;                                        // BALANCED
}

static PageResult dither_one_file(const fs::path& in_path, const Options& opt, int max_bands) {
    PageResult res;
    auto t0 = Clock::now();

    std::ifstream ifs(in_path, std::ios::binary | std::ios::ate);
    if (!ifs) { res.err = "Kann Datei nicht oeffnen: " + in_path.string(); return res; }
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> file_bytes(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(file_bytes.data()), sz)) {
        res.err = "Lesefehler: " + in_path.string();
        return res;
    }

    float dx = 300.0f, dy = 300.0f;
    if (opt.dpi_override > 0.0f) {
        dx = dy = opt.dpi_override;
    } else {
        float rx = 0.0f, ry = 0.0f;
        if (sd::read_image_dpi(file_bytes, rx, ry) && rx > 0.0f && ry > 0.0f) {
            dx = rx; dy = ry;
        }
        if (opt.fit_a4 && (std::fabs(dx - 72.0f) < 1.0f || std::fabs(dx - 96.0f) < 1.0f)) {
            dx = dy = 300.0f;
        }
    }

    int info_w = 0, info_h = 0, info_comp = 0;
    bool has_alpha = stbi_info_from_memory(file_bytes.data(), static_cast<int>(file_bytes.size()), &info_w, &info_h, &info_comp)
                     && (info_comp == 2 || info_comp == 4);
    int w = 0, h = 0, comp = 0;
    int req_comp = has_alpha ? 0 : 1; // Bei Gray/RGB spart req_comp=1 67% RAM & 1 Kopie
    unsigned char* decoded = stbi_load_from_memory(file_bytes.data(), static_cast<int>(file_bytes.size()), &w, &h, &comp, req_comp);
    if (!decoded || w <= 0 || h <= 0) {
        res.err = "Bild-Dekodierung fehlgeschlagen: " + in_path.string();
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
    } else {
        for (size_t i = 0; i < npix; ++i) {
            int r = decoded[4 * i], g = decoded[4 * i + 1], b = decoded[4 * i + 2], a = decoded[4 * i + 3];
            int l = (77 * r + 150 * g + 29 * b + 128) >> 8;
            gray[i] = static_cast<uint8_t>((l * a + 255 * (255 - a) + 127) / 255);
        }
    }
    stbi_image_free(decoded);
    file_bytes.clear();
    file_bytes.shrink_to_fit();

    // Optional 2x Upscale
    if (opt.upscale_2x) {
        int nw = w * 2, nh = h * 2;
        std::vector<uint8_t> up(static_cast<size_t>(nw) * static_cast<size_t>(nh));
        stbir_resize_uint8_linear(gray.data(), w, h, w, up.data(), nw, nh, nw, STBIR_1CHANNEL);
        gray.swap(up);
        w = nw; h = nh;
        dx *= 2.0f; dy *= 2.0f;
    }

    // Optional Zero-Aliasing --fit-a4 (<= A4: 1:1 mit Weissrand; > A4: Downscale in 8-Bit vor Dithering)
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

    // 1-Bit-Fast-Path (0-Bit-Diff, kein RLSA/Dithering)
    if (!opt.clean_edges && sd_pack_1bit_if_binary(gray.data(), res.packed.data(), w, h) == 1) {
        auto t_end = Clock::now();
        res.ms_prep = ms_since(t0, t_end);
        res.backend = "1-Bit-FastPath";
        res.ok = true;
        return res;
    }

    // Kontrastspreizung via schnellem 256-Bin-Histogramm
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
    auto t_prep = Clock::now();

    // RLSA Text-Maske
    int tm_w = (w + 1) / 2, tm_h = (h + 1) / 2;
    int scale_factor = (std::max(w, h) >= 3500) ? 2 : 1;
    std::vector<uint8_t> tm_half(static_cast<size_t>(tm_w) * static_cast<size_t>(tm_h));
    sd_build_rlsa_mask(gray.data(), tm_half.data(), w, h, p_white_inv, scale_factor, max_bands);
    auto t_rlsa = Clock::now();

    // Kern-Pipeline
    sd_process_pipeline(
        gray.data(), tm_half.data(), res.packed.data(),
        w, h, tm_w, tm_h, opt.mode,
        p_white_inv, p_low_text, inv_span_text,
        opt.gamma, opt.sharpen,
        opt.clean_edges ? 1 : 0, opt.hq_dbs ? 1 : 0, max_bands
    );
    auto t_core = Clock::now();

    res.ms_prep = ms_since(t0, t_prep);
    res.ms_rlsa = ms_since(t_prep, t_rlsa);
    res.ms_core = ms_since(t_rlsa, t_core);
    res.backend = "C++20-Core";
    res.ok = true;
    return res;
}

static void print_help() {
    std::cout <<
        "smart-dither v8.0.0 (Standalone C++20 Zero-Dependency CLI)\n"
        "Usage: smart-dither <input...> [output.(png|pbm|jb2|pdf)] [options]\n\n"
        "Options:\n"
        "  --sa               Structure-Aware dithering (Sign-Lap-SF4)\n"
        "  --hq               2-pass Constrained DBS refinement (with --sa)\n"
        "  --bayer4           4x4 ordered Bayer dither (uses JBIG2 Halftone flags=8)\n"
        "  --method <name>    floyd_steinberg | burkes | ostromoukhov | zhou_fang | structure_aware | bayer4\n"
        "  --fit-a4           Center <=A4 at native DPI with white borders; downscale >A4 in 8-bit\n"
        "  --dpi <N>          Override input DPI (e.g. 300)\n"
        "  --clean-edges      Conservative 3x3 isolated pixel/pinhole cleaner\n"
        "  --gamma <G>        Gamma correction (default: 1.0)\n"
        "  --sharpen <S>      Text unsharp strength (default: 0.6)\n"
        "  --no-stretch       Disable automatic contrast stretching\n"
        "  -u, --upscale      2x upscale before dithering\n"
        "  --fast             JBIG2 fast profile (flags=16)\n"
        "  --lossy-safe       JBIG2 Xerox-safe symbol profile (flags=6)\n"
        "  --parallel         Force parallel batch processing (default for >1 files)\n"
        "  --no-parallel      Disable parallel batch processing\n"
        "  --profile          Print stage timings\n"
        "  --version          Print version\n";
}

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        else if (a == "--version") { std::cout << "smart-dither 8.0.0 (C++20 /MT)\n"; return 0; }
        else if (a == "--sa") { opt.mode = SD_METHOD_STRUCTURE_AWARE; opt.method_name = "structure_aware"; }
        else if (a == "--bayer4") { opt.mode = SD_METHOD_BAYER4; opt.method_name = "bayer4"; }
        else if (a == "--hq") opt.hq_dbs = true;
        else if (a == "--fit-a4") opt.fit_a4 = true;
        else if (a == "--clean-edges") opt.clean_edges = true;
        else if (a == "--no-stretch") opt.no_stretch = true;
        else if (a == "-u" || a == "--upscale") opt.upscale_2x = true;
        else if (a == "--fast") opt.fast_jb2 = true;
        else if (a == "--lossy-safe") opt.lossy_safe = true;
        else if (a == "--parallel") { opt.parallel = true; opt.parallel_explicit = true; }
        else if (a == "--no-parallel") { opt.parallel = false; opt.parallel_explicit = true; }
        else if (a == "--profile") opt.profile = true;
        else if ((a == "-o" || a == "--output") && i + 1 < argc) opt.explicit_output = argv[++i];
        else if (a == "--dpi" && i + 1 < argc) opt.dpi_override = std::stof(argv[++i]);
        else if (a == "--gamma" && i + 1 < argc) opt.gamma = std::stof(argv[++i]);
        else if (a == "--sharpen" && i + 1 < argc) opt.sharpen = std::stof(argv[++i]);
        else if (a == "--method" && i + 1 < argc) {
            std::string m = to_lower(argv[++i]);
            opt.method_name = m;
            if (m == "floyd_steinberg" || m == "fs") opt.mode = SD_METHOD_FS;
            else if (m == "burkes") opt.mode = SD_METHOD_BURKES;
            else if (m == "ostromoukhov") opt.mode = SD_METHOD_OSTROMOUKHOV;
            else if (m == "zhou_fang") opt.mode = SD_METHOD_ZHOU_FANG;
            else if (m == "structure_aware" || m == "sa") opt.mode = SD_METHOD_STRUCTURE_AWARE;
            else if (m == "bayer4") opt.mode = SD_METHOD_BAYER4;
            else { std::cerr << "Unbekannte Methode: " << m << "\n"; return 2; }
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "Unbekannte Option: " << a << "\n";
            return 2;
        } else {
            opt.positional.push_back(a);
        }
    }

    if (opt.positional.empty()) { print_help(); return 1; }

    // Letztes Positional-Argument ist Output, wenn es mehr als 1 Argument gibt und eine bekannte Ausgabe-Endung hat (oder nicht existiert)
    fs::path output_arg = opt.explicit_output;
    std::vector<std::string> input_specs = opt.positional;
    if (output_arg.empty() && input_specs.size() >= 2) {
        std::string last = input_specs.back();
        std::string ext = to_lower(fs::path(last).extension().string());
        if (last.find('*') == std::string::npos &&
            (ext == ".pdf" || ext == ".jb2" || ext == ".jbig2" || ext == ".pbm" || (!fs::exists(last) && ext == ".png"))) {
            output_arg = fs::path(last);
            input_specs.pop_back();
        }
    }

    auto files = expand_inputs(input_specs);
    if (files.empty()) {
        std::cerr << "Keine Eingabedateien gefunden.\n";
        return 1;
    }

    fs::path exe_dir = fs::weakly_canonical(fs::path(argv[0])).parent_path();
    sd::Jbig2Lib jb2;
    int cpus = sd::resolve_threads(0);
    bool do_parallel = (files.size() > 1) && opt.parallel;
    int bands_per_page = do_parallel ? std::max(1, cpus / static_cast<int>(std::min<size_t>(files.size(), static_cast<size_t>(cpus)))) : cpus;

    std::string out_ext = to_lower(output_arg.extension().string());
    bool is_multipage = (files.size() > 1) && (out_ext == ".pdf" || out_ext == ".jb2" || out_ext == ".jbig2");

    auto t_all0 = Clock::now();
    std::vector<PageResult> results(files.size());
    if (do_parallel) {
        std::atomic<size_t> next_idx{0};
        int nworkers = std::min<int>(cpus, static_cast<int>(files.size()));
        sd::parallel_bands(nworkers, [&](int, int) {
            for (;;) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= files.size()) break;
                results[idx] = dither_one_file(files[idx], opt, bands_per_page);
            }
        });
    } else {
        for (size_t i = 0; i < files.size(); ++i)
            results[i] = dither_one_file(files[i], opt, cpus);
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
            if (rc != 0) {
                std::cerr << "Multi-Page PDF Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1;
            }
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
            ofs.write(reinterpret_cast<const char*>(out_buf), static_cast<std::streamsize>(out_sz));
            jb2.free_buffer(out_buf);
        }
        auto t_end = Clock::now();
        std::cout << "[" << results[0].backend << " | " << opt.method_name << " | " << files.size() << " Seiten] "
                  << (out_ext == ".pdf" ? "Multi-Page-PDF" : "Multi-Page-JBIG2") << " gespeichert: "
                  << abs_out.string() << " (" << (ms_since(t_all0, t_end) / 1000.0) << " s, "
                  << (out_sz / 1024.0) << " KB)\n";
        if (opt.profile) {
            std::cout << "  Profile: Dither " << ms_since(t_all0, t_dither) << " ms | Encode+Save "
                      << ms_since(t_dither, t_end) << " ms | DLL: " << jb2.loaded_path << "\n";
        }
        return 0;
    }

    // Einzeldatei-Export
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& r = results[i];
        fs::path target = (!output_arg.empty() && files.size() == 1)
            ? output_arg
            : (files[i].parent_path() / (files[i].stem().string() + (opt.mode == SD_METHOD_STRUCTURE_AWARE ? "_sa" : "_dither") + ".png"));
        target = next_available_path(fs::absolute(target));
        std::string ext = to_lower(target.extension().string());

        auto t_sv0 = Clock::now();
        if (ext == ".png") {
            if (!sd::write_png_1bit(target, r.packed.data(), r.width, r.height, r.dpi_x, r.dpi_y)) {
                std::cerr << "PNG-Speicherfehler: " << target.string() << "\n"; return 1;
            }
        } else if (ext == ".pbm") {
            if (!sd::write_pbm_1bit(target, r.packed.data(), r.width, r.height)) {
                std::cerr << "PBM-Speicherfehler: " << target.string() << "\n"; return 1;
            }
        } else if (ext == ".jb2" || ext == ".jbig2" || ext == ".pdf") {
            if (!jb2.load(exe_dir)) {
                std::cerr << "Fehler: jbig2_wic.dll / libjbig2.so nicht gefunden.\n"; return 1;
            }
            uint8_t* out_buf = nullptr;
            size_t out_sz = 0;
            int rc = 0;
            if (ext == ".pdf") {
                if (!jb2.encode_pdf || !jb2.free_pdf_output) {
                    std::cerr << "DLL unterstuetzt jbig2_encode_pdf_1bpp nicht.\n"; return 1;
                }
                std::vector<sd::Jbig2PageInput> pg{{ r.packed.data(),
                    static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height),
                    static_cast<uint32_t>((r.width + 7) >> 3),
                    static_cast<double>(r.dpi_x), static_cast<double>(r.dpi_y) }};
                sd::Jbig2PdfOutput pdf_out{};
                rc = jb2.encode_pdf(pg.data(), 1, jb2_flags, &pdf_out);
                if (rc != 0) { std::cerr << "PDF Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1; }
                bool ok_w = sd::write_jbig2_pdf(target, pg, pdf_out, &out_sz);
                jb2.free_pdf_output(&pdf_out);
                if (!ok_w) { std::cerr << "PDF-Speicherfehler: " << target.string() << "\n"; return 1; }
            } else {
                rc = jb2.encode_1bpp(r.packed.data(),
                    static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height),
                    static_cast<uint32_t>((r.width + 7) >> 3),
                    static_cast<double>(r.dpi_x), static_cast<double>(r.dpi_y),
                    jb2_flags, &out_buf, &out_sz);
                if (rc != 0 || !out_buf || out_sz == 0) {
                    if (out_buf) jb2.free_buffer(out_buf);
                    std::cerr << "JBIG2 Encoding fehlgeschlagen (rc=" << rc << ").\n"; return 1;
                }
                std::ofstream ofs(target, std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(out_buf), static_cast<std::streamsize>(out_sz));
                jb2.free_buffer(out_buf);
            }
        } else {
            std::cerr << "Nicht unterstuetztes Ausgabeformat: " << ext << "\n"; return 1;
        }
        auto t_sv1 = Clock::now();
        double kb = static_cast<double>(fs::file_size(target)) / 1024.0;
        std::cout << "[" << r.backend << " | " << opt.method_name << "] Gespeichert: "
                  << target.string() << " (" << kb << " KB)\n";
        if (opt.profile) {
            std::cout << "  Profile: Prep " << r.ms_prep << " ms | RLSA " << r.ms_rlsa
                      << " ms | Core " << r.ms_core << " ms | Save " << ms_since(t_sv0, t_sv1) << " ms\n";
        }
    }
    return 0;
}
