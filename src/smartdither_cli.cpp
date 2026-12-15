#include "smartdither_c_api.h"
#include "sd_paper_cleanup.hpp"
#include "sd_parallel.hpp"
#include "sd_preprocess.hpp"

#include "sd_image_io.hpp"
#include "sd_image_orientation.hpp"

#include "sd_png1bit.hpp"
#include "sd_jbig2_dyn.hpp"
#include "sd_tiff.hpp"
#include "sd_write_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <new>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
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
           e == ".tif" || e == ".tiff";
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

static fs::path next_available_path(const fs::path& path) {
    std::error_code ec;
    for (int i = 0; i < 10000; ++i) {
        fs::path candidate = path;
        if (i > 0) {
            char suffix[16];
            std::snprintf(suffix, sizeof(suffix), "_%02d", i);
            auto filename = path.stem();
            filename += suffix;
            filename += path.extension();
            candidate = path.parent_path() / filename;
        }
        // Treat every existing entry, including a dangling symlink, as occupied.
        const auto status = fs::symlink_status(candidate, ec);
        if (status.type() == fs::file_type::not_found) return candidate;
        if (ec) break;
    }
    std::cerr << "Kein freier Ausgabepfad: " << path.string() << "\n";
    return {};
}

struct InputStatistics {
    bool profile;
    size_t reused_pages = 0;
    size_t skipped_pngs = 0;

    void skip_png(const fs::path& path, const char* reason) {
        ++skipped_pngs;
        if (profile)
            std::cout << "Als Eingabe uebersprungen: " << path.string() << " | " << reason << "\n";
    }

    void reuse(const fs::path& path, size_t count, int tiff_page = 0) {
        reused_pages += count;
        if (!profile) return;
        std::cout << "Wiederverwendet: " << path.string();
        if (tiff_page > 0) std::cout << " | TIFF-Seite " << tiff_page;
        else std::cout << " | " << count << (count == 1 ? " Seite" : " Seiten");
        std::cout << " | passende Ausgabe bereits vorhanden\n";
    }
};

static void print_summary(Clock::time_point start, size_t written_pages, uintmax_t bytes,
                          const InputStatistics& input) {
    if (input.skipped_pngs > 0)
        std::cout << "Ordnersuche: " << input.skipped_pngs
                  << (input.skipped_pngs == 1 ? " eigene PNG-Ausgabe" : " eigene PNG-Ausgaben")
                  << " als Eingabe uebersprungen.\n";
    std::cout << "Fertig in " << ms_since(start, Clock::now()) / 1000.0 << " s | "
              << written_pages << (written_pages == 1 ? " Seite" : " Seiten")
              << " neu geschrieben (" << static_cast<double>(bytes) / 1024.0 << " KiB) | "
              << input.reused_pages << (input.reused_pages == 1 ? " Seite" : " Seiten")
              << " wiederverwendet\n";
}

struct CompletedPages {
    int total = 0;
    std::set<int> written;

    bool contains(int page, int count) const {
        return total == count && written.contains(page);
    }
    bool complete() const {
        return total > 0 && written.size() == static_cast<size_t>(total);
    }
};

struct InputFile {
    fs::path path;
    std::string png_key{};
    CompletedPages completed{};
};

// Identify a source revision without decoding it. The file name distinguishes
// scans in the same folder that share a stem but have different extensions.
static std::string png_source_key(const fs::path& path, const std::string& settings) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) return {};
    const auto modified = fs::last_write_time(path, ec);
    if (ec) return {};
    std::string key = settings + ':' + std::to_string(size) + ':' +
                       std::to_string(modified.time_since_epoch().count()) + ':';
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : path.filename().u8string()) {
        key.push_back(hex[byte >> 4]);
        key.push_back(hex[byte & 0x0F]);
    }
    return key;
}

static void record_completed_page(std::map<std::string, CompletedPages>& sources, const std::string& tag) {
    const auto split = tag.rfind(':');
    if (split == std::string::npos) return; // Export with an explicit destination.
    const auto slash = tag.find('/', split + 1);
    if (slash == std::string::npos) return;
    int page = 0, total = 0;
    const auto* begin = tag.data();
    const auto* end = begin + tag.size();
    const auto first = std::from_chars(begin + split + 1, begin + slash, page);
    const auto second = std::from_chars(begin + slash + 1, end, total);
    if (first.ec != std::errc{} || first.ptr != begin + slash ||
        second.ec != std::errc{} || second.ptr != end ||
        page < 1 || page > total) return;
    auto& completed = sources[tag.substr(0, split)];
    if (completed.total == 0) completed.total = total;
    if (completed.total == total) completed.written.insert(page);
}

static bool has_legacy_source(const fs::path& path, const std::set<std::string>& stems,
                              const std::set<std::string>& tiff_stems) {
    static const std::regex output_name(R"(^(.+)_(sa|dither)(_[0-9]{2,4})?$)", std::regex::icase);
    static const std::regex page_name(R"(^(.+)_p[0-9]{3,}$)", std::regex::icase);
    const std::string name = to_lower(path.stem().string());
    std::smatch match;
    if (!std::regex_match(name, match, output_name)) return false;
    const std::string base = match[1];
    if (stems.contains(base)) return true;
    return std::regex_match(base, match, page_name) && tiff_stems.contains(match[1]);
}

static void select_directory_inputs(const std::vector<fs::path>& files, const std::string& settings,
                                    std::vector<InputFile>& out, InputStatistics& stats) {
    std::set<std::string> stems, tiff_stems;
    for (const auto& file : files) {
        const auto stem = to_lower(file.stem().string());
        stems.insert(stem);
        const auto ext = to_lower(file.extension().string());
        if (ext == ".tif" || ext == ".tiff") tiff_stems.insert(stem);
    }

    std::map<std::string, CompletedPages> completed;
    std::vector<fs::path> sources;
    for (const auto& file : files) {
        const auto info = to_lower(file.extension().string()) == ".png"
            ? sd::inspect_png_output(file) : sd::PngOutputInfo{};
        if (info.tag) {
            if (info.complete && !settings.empty()) record_completed_page(completed, *info.tag);
            stats.skip_png(file, info.complete ? "eigene PNG-Ausgabe"
                                              : "unvollstaendige eigene PNG-Ausgabe");
        } else if (info.legacy && info.complete && has_legacy_source(file, stems, tiff_stems)) {
            stats.skip_png(file, "aeltere Smart-Dither-Ausgabe (Name und PNG-Aufbau)");
        } else {
            sources.push_back(file);
        }
    }

    for (const auto& source : sources) {
        auto key = settings.empty() ? std::string{} : png_source_key(source, settings);
        const auto match = completed.find(key);
        if (match != completed.end() && match->second.complete()) {
            stats.reuse(source, match->second.written.size());
            continue;
        }
        InputFile input{source, std::move(key)};
        if (match != completed.end()) input.completed = match->second;
        out.push_back(std::move(input));
    }
}

static bool expand_inputs(const std::vector<std::string>& raw_args, const std::string& settings,
                          std::vector<InputFile>& out, InputStatistics& stats) {
    bool all_found = true;
    for (const auto& arg : raw_args) {
        const fs::path path(arg);
        std::error_code ec;
        const bool wildcard = arg.find_first_of("*?") != std::string::npos;
        const bool directory = !wildcard && fs::is_directory(path, ec);
        if (!wildcard && !directory) {
            if (fs::is_regular_file(path, ec)) {
                out.push_back({path, settings.empty() ? std::string{} : png_source_key(path, settings)});
            } else {
                std::cerr << "Fehler: Eingabe nicht gefunden oder keine regulaere Datei: " << arg << "\n";
                all_found = false;
            }
            continue;
        }

        fs::path dir = path;
        std::regex pattern;
        if (wildcard) {
            dir = path.has_parent_path() ? path.parent_path() : fs::path(".");
            std::string expression = "^";
            for (char c : path.filename().string()) {
                if (c == '*') expression += ".*";
                else if (c == '?') expression += ".";
                else {
                    if (std::strchr(".^$+()[]{}|\\", c)) expression += '\\';
                    expression += c;
                }
            }
            expression += "$";
            pattern = std::regex(expression, std::regex::icase);
        }
        std::vector<fs::path> matches;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const auto& file = it->path();
            const bool match = wildcard ? std::regex_match(file.filename().string(), pattern)
                                        : is_supported_image_ext(file);
            if (match && it->is_regular_file(ec)) matches.push_back(file);
        }
        if (ec || (wildcard && matches.empty())) {
            std::cerr << "Fehler: Eingabe kann nicht gelesen werden oder hat keine Treffer: " << arg << "\n";
            all_found = false;
            continue;
        }
        std::sort(matches.begin(), matches.end(), natural_less);
        if (directory) {
            select_directory_inputs(matches, settings, out, stats);
        } else {
            for (const auto& file : matches)
                out.push_back({file, settings.empty() ? std::string{} : png_source_key(file, settings)});
        }
    }
    return all_found;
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
    bool clean_paper = false;
    bool fast_jb2 = false;
    bool lossy_safe = false;
    bool parallel = true;
    bool profile = false;
    std::string explicit_output;
    std::vector<std::string> positional;
};

static std::string png_processing_settings(const Options& opt) {
    const uint32_t values[] = {
        static_cast<uint32_t>(opt.mode), std::bit_cast<uint32_t>(opt.gamma),
        std::bit_cast<uint32_t>(opt.sharpen), std::bit_cast<uint32_t>(opt.dpi_override),
        opt.no_stretch, opt.upscale_2x, opt.hq_dbs, opt.fit_a4, opt.deskew, opt.clean_paper
    };
    // Version the rendering key so past output can be distinguished if the
    // renderer changes in a way that affects PNG pixels.
    constexpr int renderer_version = 1;
    std::string settings = std::to_string(renderer_version);
    for (const auto value : values) settings += ':' + std::to_string(value);
    if (opt.clean_paper) settings += ":paper2";
    return settings;
}

struct PageTask {
    const InputFile* source;
    int page_index = 0;
    int total_in_file = 1;
};

struct PageResult {
    std::vector<uint8_t> packed;
    int width = 0;
    int height = 0;
    float dpi_x = 300.0f;
    float dpi_y = 300.0f;
    double ms_load = 0.0, ms_deskew = 0.0, ms_layout = 0.0, ms_binary = 0.0;
    double ms_prep = 0.0, ms_rlsa = 0.0, ms_dither = 0.0, ms_paper = 0.0;
    std::optional<double> ms_paper_analysis;
    double ms_paper_wait = 0.0;
    std::size_t paper_removed = 0;
    const char* paper_skip_reason = nullptr;
    bool binary_fast_path = false;
    bool ok = false;
    std::string err;
};

static void print_page_profile(const PageTask& task, const PageResult& page, const Options& opt,
                               std::optional<double> output_ms = std::nullopt) {
    std::cout << "  Profil: " << task.source->path.string();
    if (task.total_in_file > 1)
        std::cout << " | TIFF-Seite " << task.page_index + 1 << " von " << task.total_in_file;
    std::cout << "\n"
              << "    Laden/Dekodieren " << page.ms_load << " ms | Entzerren " << page.ms_deskew
              << " ms | Skalierung/Layout " << page.ms_layout << " ms | Binaerpruefung "
              << page.ms_binary << " ms\n"
              << "    Tonwerte " << page.ms_prep << " ms | RLSA " << page.ms_rlsa
              << (opt.hq_dbs ? " ms | Dithering+HQ " : " ms | Dithering ") << page.ms_dither << " ms";
    if (opt.clean_paper) std::cout << " | Papierbereinigung " << page.ms_paper << " ms";
    if (page.ms_paper_analysis)
        std::cout << " | Papieranalyse " << *page.ms_paper_analysis << " ms | Papierwartezeit "
                  << page.ms_paper_wait << " ms";
    if (output_ms) std::cout << " | Kodieren/Schreiben " << *output_ms << " ms";
    std::cout << "\n";
    if (page.paper_skip_reason)
        std::cout << "    Papierbereinigung uebersprungen: " << page.paper_skip_reason << "\n";
    else if (opt.clean_paper)
        std::cout << "    Papierbereinigung: " << page.paper_removed << " Pixel auf Weiss gesetzt.\n";
}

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
    const Options& opt, int max_bands
) {
    PageResult res;
    if (w <= 0 || h <= 0 || gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
        res.err = "Ungueltige Bilddimensionen.";
        return res;
    }
    float dx = (opt.dpi_override > 0.0f) ? opt.dpi_override : (raw_dx > 0.0f ? raw_dx : 300.0f);
    float dy = (opt.dpi_override > 0.0f) ? opt.dpi_override : (raw_dy > 0.0f ? raw_dy : dx);
    const bool paper_at_dpi = std::fabs(dx - 300.0f) <= 2.0f && std::fabs(dy - 300.0f) <= 2.0f;
    bool resampled = opt.upscale_2x;
    const auto near_default_dpi = [&](float standard) {
        return std::fabs(dx - standard) < 1.0f && std::fabs(dy - standard) < 1.0f;
    };
    if (opt.dpi_override <= 0.0f && opt.fit_a4 && (near_default_dpi(72.0f) || near_default_dpi(96.0f))) {
        dx = dy = 300.0f;
    }

    auto t_pre0 = Clock::now();
    if (opt.deskew) {
        sd::deskew_gray(gray, w, h, max_bands);
    }
    const auto t_pre1 = Clock::now();
    res.ms_deskew = ms_since(t_pre0, t_pre1);

    if (opt.upscale_2x) {
        int nw = w * 2, nh = h * 2;
        std::vector<uint8_t> up(static_cast<size_t>(nw) * static_cast<size_t>(nh));
        sd::resize_gray8_catmullrom(gray.data(), w, h, w, up.data(), nw, nh, nw);
        gray.swap(up);
        w = nw; h = nh;
        dx *= 2.0f; dy *= 2.0f;
    }

    sd::PaperArea paper_area{0, 0, w, h};
    if (opt.fit_a4) {
        int a4_w = static_cast<int>(std::lround(8.267716535 * dx));
        int a4_h = static_cast<int>(std::lround(11.692913386 * dy));
        if (w > a4_w || h > a4_h) {
            resampled = true;
            double sc = std::min(static_cast<double>(a4_w) / w, static_cast<double>(a4_h) / h);
            int nw = std::max(1, static_cast<int>(std::lround(w * sc)));
            int nh = std::max(1, static_cast<int>(std::lround(h * sc)));
            std::vector<uint8_t> canvas(static_cast<size_t>(a4_w) * static_cast<size_t>(a4_h), 255);
            int ox = (a4_w - nw) / 2;
            int oy = (a4_h - nh) / 2;
            sd::resize_gray8_catmullrom(gray.data(), w, h, w, canvas.data() + static_cast<size_t>(oy) * a4_w + ox, nw, nh, a4_w);
            gray.swap(canvas);
            w = a4_w; h = a4_h;
        } else if (w != a4_w || h != a4_h) {
            std::vector<uint8_t> canvas(static_cast<size_t>(a4_w) * static_cast<size_t>(a4_h), 255);
            int ox = (a4_w - w) / 2;
            int oy = (a4_h - h) / 2;
            paper_area.x = ox;
            paper_area.y = oy;
            for (int y = 0; y < h; ++y)
                std::memcpy(canvas.data() + static_cast<size_t>(oy + y) * a4_w + ox,
                            gray.data() + static_cast<size_t>(y) * w, static_cast<size_t>(w));
            gray.swap(canvas);
            w = a4_w; h = a4_h;
        }
    }

    const auto t_layout = Clock::now();
    res.ms_layout = ms_since(t_pre1, t_layout);
    const int row_bytes = (w + 7) >> 3;
    res.packed.resize(static_cast<size_t>(h) * static_cast<size_t>(row_bytes));
    res.width = w; res.height = h; res.dpi_x = dx; res.dpi_y = dy;

    const bool binary = sd_pack_1bit_if_binary(gray.data(), res.packed.data(), w, h) == 1;
    const auto t_prep0 = Clock::now();
    res.ms_binary = ms_since(t_layout, t_prep0);
    if (binary) {
        res.binary_fast_path = true;
        if (opt.clean_paper) res.paper_skip_reason = "1-Bit-Schnellpfad";
        res.ok = true;
        return res;
    }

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

    // RLSA has released its scratch data. Keep HQ's large refinement
    // buffers separate and leave at least two workers for dithering.
    const bool overlap_paper = opt.clean_paper && !resampled && paper_at_dpi &&
                               !opt.hq_dbs && max_bands > 2;
    double analysis_ms = 0.0;
    std::future<std::vector<uint8_t>> paper_task;
    if (overlap_paper) {
        try {
            paper_task = std::async(std::launch::async, [&gray, w, h, paper_area, &analysis_ms] {
                const auto start = Clock::now();
                auto marks = sd::analyze_paper(gray, w, h, paper_area);
                analysis_ms = ms_since(start, Clock::now());
                return marks;
            });
        } catch (const std::system_error&) {
            // Use the ordinary cleanup if an analysis worker cannot start.
        }
    }

    // Reserve one worker while analysis runs. The core keeps logical
    // diffusion bands independent of the worker limit.
    const bool analysis_running = paper_task.valid() &&
        paper_task.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    const int dither_workers = max_bands - static_cast<int>(analysis_running);
    if (sd_process_pipeline(
        gray.data(), tm_half.data(), res.packed.data(),
        w, h, tm_w, tm_h, opt.mode,
        p_white_inv, p_low_text, inv_span_text,
        opt.gamma, opt.sharpen,
        0, opt.hq_dbs ? 1 : 0, dither_workers
    ) != 0) {
        res.err = "Dithering-Pipeline fehlgeschlagen.";
        return res;
    }
    const auto t_dither = Clock::now();
    res.ms_dither = ms_since(t_rlsa, t_dither);
    if (opt.clean_paper) {
        if (resampled) {
            res.paper_skip_reason = "Bildgroesse wurde durch Skalierung geaendert";
        } else if (!paper_at_dpi) {
            res.paper_skip_reason = "Eingabe-DPI ausserhalb 300 +/- 2";
        } else {
            try {
                if (paper_task.valid()) {
                    const auto marks = paper_task.get();
                    const auto apply_start = Clock::now();
                    res.paper_removed = sd::apply_paper(marks, res.packed, w, h);
                    res.ms_paper_analysis = analysis_ms;
                    res.ms_paper_wait = ms_since(t_dither, apply_start);
                    // Report the duration of both stages without double-counting the wait.
                    res.ms_paper = analysis_ms + ms_since(apply_start, Clock::now());
                } else {
                    res.paper_removed = sd::clean_paper(gray, res.packed, w, h, paper_area);
                    res.ms_paper = ms_since(t_dither, Clock::now());
                }
            } catch (const std::bad_alloc&) {
                res.err = "Papierbereinigung fehlgeschlagen (Speicherfehler).";
                return res;
            }
        }
    }

    res.ms_prep = ms_since(t_prep0, t_prep1);
    res.ms_rlsa = ms_since(t_prep1, t_rlsa);
    res.ok = true;
    return res;
}

static bool is_tiff_input(const fs::path& path) {
    const std::string ext = to_lower(path.extension().string());
    if (ext == ".tif" || ext == ".tiff") return true;
    std::ifstream input(path, std::ios::binary);
    std::array<uint8_t, 8> header;
    return input.read(reinterpret_cast<char*>(header.data()), header.size()) &&
           sd::is_tiff_bytes(header);
}

static PageResult process_image(const fs::path& path, const Options& opt, int threads) {
    const auto t_load = Clock::now();
    PageResult res;
    std::vector<uint8_t> file_bytes;
    if (!read_file_bytes(path, file_bytes, res.err)) return res;

    auto metadata = sd::read_image_metadata(file_bytes);

    std::vector<uint8_t> gray;
    int w = 0, h = 0;
    std::string decode_err;
    if (!sd::decode_gray8_from_memory(file_bytes.data(), file_bytes.size(), gray, w, h, decode_err)) {
        res.err = "Bild-Dekodierung fehlgeschlagen (" + path.string() + "): " + decode_err;
        return res;
    }
    sd::orient_gray(gray, w, h, metadata.dpi_x, metadata.dpi_y, metadata.orientation);
    std::vector<uint8_t>().swap(file_bytes);

    const auto t_loaded = Clock::now();
    res = dither_gray_page(std::move(gray), w, h, metadata.dpi_x, metadata.dpi_y, opt, threads);
    res.ms_load = ms_since(t_load, t_loaded);
    return res;
}

static void print_help() {
    std::cout <<
        "smart-dither v" SMARTDITHER_VERSION " (Standalone C++20 Zero-Dependency CLI)\n"
        "Usage: smart-dither <input(s)|folder> [output.(png|jb2|pdf)] [options]\n\n"
        "Inputs: PNG, JPEG, BMP, Single- & Multi-Page TIFF (Raw/PackBits/LZW/Deflate), or folders.\n"
        "Default: Structure-Aware (Sign-Lap-SF4); --fit-a4 is automatic for PDF output.\n\n"
        "Options:\n"
        "  -o, --output <path>  Explicit output file path\n"
        "  --deskew             Straighten pages (+-5 deg, projection variance + confidence check)\n"
        "  --clean-paper        Conservatively clear corroborated paper marks (300 dpi)\n"
        "  --hq                 High-quality 2-pass Constrained DBS refinement\n"
        "  --fs                 Classic Floyd-Steinberg dithering\n"
        "  --burkes             Burkes error diffusion\n"
        "  --bayer4             4x4 ordered Bayer dither (JBIG2 Halftone flags=8)\n"
        "  --fit-a4             Center <=A4 with white borders; downscale >A4 in 8-bit (auto for PDF)\n"
        "  --no-fit             Disable automatic A4 fitting for PDF output\n"
        "  --dpi <N>            Override input DPI (e.g. 300)\n"
        "  --fast               JBIG2 fast profile (flags=16)\n"
        "  --lossy-safe         JBIG2 Xerox-safe symbol profile (flags=6)\n"
        "  --profile            Print individual stage timings and reuse/skip reasons\n"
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
        else if (a == "--version") { std::cout << "smart-dither " SMARTDITHER_VERSION " (C++20 /MT)\n"; return 0; }
        else if (a == "--sa") { opt.mode = SD_METHOD_STRUCTURE_AWARE; opt.method_name = "structure_aware"; }
        else if (a == "--hq") { opt.mode = SD_METHOD_STRUCTURE_AWARE; opt.method_name = "structure_aware"; opt.hq_dbs = true; }
        else if (a == "--fs") { opt.mode = SD_METHOD_FS; opt.method_name = "floyd_steinberg"; opt.hq_dbs = false; }
        else if (a == "--burkes") { opt.mode = SD_METHOD_BURKES; opt.method_name = "burkes"; opt.hq_dbs = false; }
        else if (a == "--bayer4") { opt.mode = SD_METHOD_BAYER4; opt.method_name = "bayer4"; opt.hq_dbs = false; }
        else if (a == "--deskew") opt.deskew = true;
        else if (a == "--clean-paper") opt.clean_paper = true;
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
        if (last.find_first_of("*?") == std::string::npos && !fs::is_directory(last, ec) &&
            (ext == ".pdf" || ext == ".jb2" || ext == ".jbig2" || (!fs::exists(last, ec) && ext == ".png"))) {
            output_arg = fs::path(last);
            input_specs.pop_back();
        }
    }

    std::string out_ext = to_lower(output_arg.extension().string());
    if (!opt.fit_a4_explicit && out_ext == ".pdf") {
        opt.fit_a4 = true;
    }

    const auto t_all0 = Clock::now();
    std::cout << std::fixed << std::setprecision(2);
    std::vector<InputFile> files;
    InputStatistics input_stats{opt.profile};
    const std::string settings = output_arg.empty() ? png_processing_settings(opt) : std::string{};
    if (!expand_inputs(input_specs, settings, files, input_stats)) return 1;
    if (opt.profile) std::cout << "Profil Eingabesuche: " << ms_since(t_all0, Clock::now()) << " ms\n";
    if (files.empty()) {
        if (input_stats.skipped_pngs > 0 || input_stats.reused_pages > 0) {
            print_summary(t_all0, 0, 0, input_stats);
            return 0;
        }
        std::cerr << "Keine Eingabedateien gefunden.\n";
        return 1;
    }

    std::vector<PageTask> tasks;
    std::vector<PageResult> results;
    const int cpus = sd::resolve_threads(0);

    auto process_pages = [&](size_t count, int max_page_workers, const auto& process_page) {
        const size_t first = results.size();
        results.resize(first + count);
        const int workers = opt.parallel ? static_cast<int>(std::min(count, static_cast<size_t>(max_page_workers))) : 1;
        const int threads = std::max(1, cpus / workers);
        std::atomic<size_t> next{0};
        sd::parallel_bands(workers, [&](int, int) {
            for (;;) {
                const size_t page = next.fetch_add(1, std::memory_order_relaxed);
                if (page >= count) break;
                try {
                    results[first + page] = process_page(page, threads);
                } catch (const std::bad_alloc&) {
                    results[first + page].err = "Nicht genug Speicher fuer diese Seite.";
                }
            }
        });
        for (size_t i = first; i < results.size(); ++i) {
            if (results[i].ok) continue;
            const auto& task = tasks[i];
            std::cerr << "Fehler (" << task.source->path.string();
            if (task.total_in_file > 1) std::cerr << ", Seite " << task.page_index + 1;
            std::cerr << "): " << results[i].err << "\n";
            return false;
        }
        return true;
    };

    auto process_images = [&](size_t first, size_t last) {
        if (first == last) return true;
        for (size_t i = first; i < last; ++i) tasks.push_back({&files[i]});
        return process_pages(last - first, cpus, [&](size_t i, int threads) {
            return process_image(files[first + i].path, opt, threads);
        });
    };

    size_t first_image = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& input = files[i];
        const auto& path = input.path;
        if (!is_tiff_input(path)) continue;
        if (!process_images(first_image, i)) return 1;
        first_image = i + 1;

        const auto t_container = Clock::now();
        std::vector<uint8_t> bytes;
        std::vector<uint32_t> offsets;
        std::string err;
        if (!read_file_bytes(path, bytes, err) || !sd::list_tiff_pages(bytes, offsets, err)) {
            std::cerr << "Fehler (" << path.string() << "): " << err << "\n";
            return 1;
        }
        if (opt.profile)
            std::cout << "Profil TIFF: " << path.string() << " | Lesen/Seitenverzeichnis "
                      << ms_since(t_container, Clock::now()) << " ms\n";
        const int page_count = static_cast<int>(offsets.size());
        std::vector<size_t> pending;
        for (int page = 0; page < page_count; ++page) {
            if (input.completed.contains(page + 1, page_count)) {
                input_stats.reuse(path, 1, page + 1);
                continue;
            }
            pending.push_back(static_cast<size_t>(page));
            tasks.push_back({&input, page, page_count});
        }
        if (pending.empty()) continue;

        // Share the compressed input. Keep at most two decoded gray pages
        // and their processing buffers in flight, even for long documents.
        if (!process_pages(pending.size(), std::min(cpus, 2), [&](size_t page, int threads) {
            const auto t_load = Clock::now();
            sd::DecodedPage decoded;
            PageResult result;
            if (!sd::decode_tiff_page(bytes, offsets[pending[page]], decoded, result.err)) return result;
            const auto t_loaded = Clock::now();
            result = dither_gray_page(std::move(decoded.gray), decoded.width, decoded.height,
                                      decoded.dpi_x, decoded.dpi_y, opt, threads);
            result.ms_load = ms_since(t_load, t_loaded);
            return result;
        })) return 1;
    }
    if (!process_images(first_image, files.size())) return 1;
    const auto exe_dir = get_executable_dir(argc > 0 ? argv[0] : nullptr);
    sd::Jbig2Lib jb2;
    const bool is_multipage = (tasks.size() > 1) &&
        (out_ext == ".pdf" || out_ext == ".jb2" || out_ext == ".jbig2");

    if (opt.clean_paper) {
        std::size_t removed = 0;
        for (const auto& page : results) removed += page.paper_removed;
        std::cout << "Papierbereinigung: " << removed << " Pixel auf Weiss gesetzt.\n";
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
        const fs::path abs_out = next_available_path(fs::absolute(output_arg));
        if (abs_out.empty()) return 1;
        const auto t_save = Clock::now();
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
            const bool saved = sd::write_new_file(abs_out, out_buf, out_sz);
            jb2.free_buffer(out_buf);
            if (!saved) {
                std::cerr << "JBIG2-Speicherfehler: " << abs_out.string() << "\n"; return 1;
            }
        }
        const auto t_saved = Clock::now();
        std::cout << "[" << opt.method_name << " | " << tasks.size() << " Seiten] "
                  << (out_ext == ".pdf" ? "Multi-Page-PDF" : "Multi-Page-JBIG2") << " gespeichert: "
                  << abs_out.string() << " (" << out_sz / 1024.0 << " KiB)\n";
        if (opt.profile) {
            for (size_t i = 0; i < tasks.size(); ++i)
                print_page_profile(tasks[i], results[i], opt);
            std::cout << "  Profil Gesamtausgabe: Kodieren/Schreiben " << ms_since(t_save, t_saved)
                      << " ms | Bibliothek: " << jb2.loaded_path << "\n";
        }
        print_summary(t_all0, tasks.size(), out_sz, input_stats);
        return 0;
    }

    uintmax_t written_bytes = 0;
    for (size_t i = 0; i < tasks.size(); ++i) {
        const auto& r = results[i];
        std::string page_sfx;
        if (output_arg.empty() ? tasks[i].total_in_file > 1 : tasks.size() > 1) {
            char pbuf[24];
            const size_t page = output_arg.empty() ? static_cast<size_t>(tasks[i].page_index + 1) : i + 1;
            std::snprintf(pbuf, sizeof(pbuf), "_p%03zu", page);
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
            target = tasks[i].source->path.parent_path() /
                (tasks[i].source->path.stem().string() + page_sfx + (opt.mode == SD_METHOD_STRUCTURE_AWARE ? "_sa" : "_dither") + ".png");
        }
        target = next_available_path(fs::absolute(target));
        if (target.empty()) return 1;
        std::string ext = to_lower(target.extension().string());

        const auto t_sv0 = Clock::now();
        size_t out_sz = 0;
        if (ext == ".png") {
            std::string tag;
            const auto& task = tasks[i];
            if (!task.source->png_key.empty()) {
                tag = task.source->png_key + ':' + std::to_string(task.page_index + 1) + '/' +
                      std::to_string(task.total_in_file);
            }
            if (!sd::write_png_1bit(target, r.packed.data(), r.width, r.height, r.dpi_x, r.dpi_y, tag, out_sz)) {
                std::cerr << "PNG-Speicherfehler: " << target.string() << "\n"; return 1;
            }
        } else if (ext == ".jb2" || ext == ".jbig2" || ext == ".pdf") {
            if (!jb2.load(exe_dir)) { std::cerr << "Fehler: jbig2_wic.dll / libjbig2.so nicht gefunden.\n"; return 1; }
            uint8_t* out_buf = nullptr;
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
                const bool saved = sd::write_new_file(target, out_buf, out_sz);
                jb2.free_buffer(out_buf);
                if (!saved) {
                    std::cerr << "JBIG2-Speicherfehler: " << target.string() << "\n"; return 1;
                }
            }
        } else {
            std::cerr << "Nicht unterstuetztes Ausgabeformat: " << ext << "\n"; return 1;
        }
        const auto t_sv1 = Clock::now();
        written_bytes += out_sz;
        std::cout << "[" << (r.binary_fast_path ? "1-Bit-FastPath | " : "")
                  << opt.method_name << "] Gespeichert: "
                  << target.string() << " (" << out_sz / 1024.0 << " KiB)\n";
        if (opt.profile) print_page_profile(tasks[i], r, opt, ms_since(t_sv0, t_sv1));
    }
    print_summary(t_all0, tasks.size(), written_bytes, input_stats);
    return 0;
}
