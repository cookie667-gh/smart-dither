#pragma once
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #define SD_JB2_CALL __stdcall
#else
  #include <dlfcn.h>
  #define SD_JB2_CALL
#endif

namespace sd {

struct Jbig2PageInput {
    const uint8_t* pixels;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    double dpi_x;
    double dpi_y;
};

struct Jbig2PdfOutput {
    uint8_t* globals_buf;
    size_t globals_size;
    uint32_t page_count;
    uint8_t** page_bufs;
    size_t* page_sizes;
};

struct Jbig2Lib {
    using FnEncode1   = int  (SD_JB2_CALL *)(const uint8_t*, uint32_t, uint32_t, uint32_t, double, double, int, uint8_t**, size_t*);
    using FnEncodeMP  = int  (SD_JB2_CALL *)(const Jbig2PageInput*, uint32_t, int, uint8_t**, size_t*);
    using FnEncodePDF = int  (SD_JB2_CALL *)(const Jbig2PageInput*, uint32_t, int, Jbig2PdfOutput*);
    using FnFreeBuf   = void (SD_JB2_CALL *)(void*);
    using FnFreePdf   = void (SD_JB2_CALL *)(Jbig2PdfOutput*);

    void* handle = nullptr;
    std::string loaded_path;
    FnEncode1   encode_1bpp = nullptr;
    FnEncodeMP  encode_multipage = nullptr;
    FnEncodePDF encode_pdf = nullptr;
    FnFreeBuf   free_buffer = nullptr;
    FnFreePdf   free_pdf_output = nullptr;

    Jbig2Lib() = default;
    Jbig2Lib(const Jbig2Lib&) = delete;
    Jbig2Lib& operator=(const Jbig2Lib&) = delete;
    Jbig2Lib(Jbig2Lib&& o) noexcept
        : handle(o.handle), loaded_path(std::move(o.loaded_path)),
          encode_1bpp(o.encode_1bpp), encode_multipage(o.encode_multipage),
          encode_pdf(o.encode_pdf), free_buffer(o.free_buffer), free_pdf_output(o.free_pdf_output) {
        o.handle = nullptr;
    }
    Jbig2Lib& operator=(Jbig2Lib&& o) noexcept {
        if (this != &o) {
            unload();
            handle = o.handle; loaded_path = std::move(o.loaded_path);
            encode_1bpp = o.encode_1bpp; encode_multipage = o.encode_multipage;
            encode_pdf = o.encode_pdf; free_buffer = o.free_buffer; free_pdf_output = o.free_pdf_output;
            o.handle = nullptr;
        }
        return *this;
    }
    ~Jbig2Lib() { unload(); }

    void unload() {
        if (!handle) return;
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
        handle = nullptr;
        encode_1bpp = nullptr;
        encode_multipage = nullptr;
        encode_pdf = nullptr;
        free_buffer = nullptr;
        free_pdf_output = nullptr;
    }

    bool load(const std::filesystem::path& exe_dir) {
        if (handle) return true;
        std::vector<std::filesystem::path> cands;
        if (const char* env = std::getenv("JBIG2_DLL_PATH"); env && *env)
            cands.emplace_back(env);
#ifdef _WIN32
        cands.emplace_back(R"(C:\Program Files\JBIG2-WIC\jbig2_wic.dll)");
        cands.emplace_back(exe_dir / "jbig2_wic.dll");
#else
        cands.emplace_back("/usr/local/lib/libjbig2.so");
        cands.emplace_back("/usr/lib/libjbig2.so");
        cands.emplace_back(exe_dir / "libjbig2.so");
#endif
        for (const auto& p : cands) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(p, ec)) continue;
#ifdef _WIN32
            HMODULE h = LoadLibraryW(p.c_str());
            if (!h) continue;
            auto sym = [&](const char* name) -> void* { return reinterpret_cast<void*>(GetProcAddress(h, name)); };
#else
            void* h = dlopen(p.c_str(), RTLD_LAZY);
            if (!h) continue;
            auto sym = [&](const char* name) -> void* { return dlsym(h, name); };
#endif
            auto f1 = reinterpret_cast<FnEncode1>(sym("jbig2_encode_1bpp"));
            auto ff = reinterpret_cast<FnFreeBuf>(sym("jbig2_free_buffer"));
            if (!f1 || !ff) {
#ifdef _WIN32
                FreeLibrary(h);
#else
                dlclose(h);
#endif
                continue;
            }
            handle = h;
            loaded_path = p.string();
            encode_1bpp      = f1;
            encode_multipage = reinterpret_cast<FnEncodeMP>(sym("jbig2_encode_multipage_1bpp"));
            encode_pdf       = reinterpret_cast<FnEncodePDF>(sym("jbig2_encode_pdf_1bpp"));
            free_buffer      = ff;
            free_pdf_output  = reinterpret_cast<FnFreePdf>(sym("jbig2_free_pdf_output"));
            return true;
        }
        return false;
    }
};

// Verpackt Jbig2PdfOutput (Globals + N Page-Streams) direkt in eine normkonforme PDF-1.4-Datei
inline bool write_jbig2_pdf(
    const std::filesystem::path& out_path,
    const std::vector<Jbig2PageInput>& pages,
    const Jbig2PdfOutput& pdf_out,
    size_t* out_bytes = nullptr
) {
    if (pages.empty() || pdf_out.page_count != pages.size() || !pdf_out.page_bufs || !pdf_out.page_sizes) return false;
    for (uint32_t i = 0; i < pdf_out.page_count; ++i) {
        if (!pdf_out.page_bufs[i] || pdf_out.page_sizes[i] == 0) return false;
    }
    size_t est_bytes = 2048 + pdf_out.globals_size + static_cast<size_t>(pdf_out.page_count) * 512;
    for (uint32_t i = 0; i < pdf_out.page_count; ++i) est_bytes += pdf_out.page_sizes[i];
    std::string buf;
    buf.reserve(est_bytes);

    auto fmt_pt = [](double v) -> std::string {
        int64_t scaled = static_cast<int64_t>(std::llround(v * 10000.0));
        bool neg = scaled < 0;
        uint64_t u = static_cast<uint64_t>(neg ? -scaled : scaled);
        char tmp[48];
        std::snprintf(tmp, sizeof(tmp), "%s%llu.%04llu", neg ? "-" : "",
                      static_cast<unsigned long long>(u / 10000ULL),
                      static_cast<unsigned long long>(u % 10000ULL));
        return std::string(tmp);
    };
    buf.append("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");

    const uint32_t n = pdf_out.page_count;
    const bool has_globals = (pdf_out.globals_buf != nullptr && pdf_out.globals_size > 0);
    const int globals_id = has_globals ? 3 : 0;
    const int first_page_obj = has_globals ? 4 : 3;

    // Objektnummern: 1=Catalog, 2=Pages, [3=Globals], pro Seite i: base=img, base+1=content, base+2=page
    const int total_objs = first_page_obj + static_cast<int>(n) * 3 - 1;
    std::vector<size_t> offsets(static_cast<size_t>(total_objs + 1), 0);

    auto start_obj = [&](int id) {
        offsets[static_cast<size_t>(id)] = buf.size();
        buf.append(std::to_string(id) + " 0 obj\n");
    };

    // 1: Catalog
    start_obj(1);
    buf.append("<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    // 2: Pages
    start_obj(2);
    buf.append("<< /Type /Pages /Kids [");
    for (uint32_t i = 0; i < n; ++i) {
        int page_id = first_page_obj + static_cast<int>(i) * 3 + 2;
        buf.append(std::to_string(page_id) + " 0 R ");
    }
    buf.append("] /Count " + std::to_string(n) + " >>\nendobj\n");

    // Optional 3: JBIG2Globals
    if (has_globals) {
        start_obj(globals_id);
        buf.append("<< /Length " + std::to_string(pdf_out.globals_size) + " >>\nstream\n");
        buf.append(reinterpret_cast<const char*>(pdf_out.globals_buf), pdf_out.globals_size);
        buf.append("\nendstream\nendobj\n");
    }

    char num[128];
    for (uint32_t i = 0; i < n; ++i) {
        const int img_id  = first_page_obj + static_cast<int>(i) * 3;
        const int cnt_id  = img_id + 1;
        const int page_id = img_id + 2;
        const auto& pg = pages[i];
        const double dx = (pg.dpi_x > 1.0) ? pg.dpi_x : 300.0;
        const double dy = (pg.dpi_y > 1.0) ? pg.dpi_y : dx;
        const double pt_w = static_cast<double>(pg.width)  * 72.0 / dx;
        const double pt_h = static_cast<double>(pg.height) * 72.0 / dy;

        // Image XObject
        start_obj(img_id);
        buf.append("<< /Type /XObject /Subtype /Image /Width " + std::to_string(pg.width) +
                   " /Height " + std::to_string(pg.height) +
                   " /ColorSpace /DeviceGray /BitsPerComponent 1 /Filter /JBIG2Decode");
        if (has_globals) {
            buf.append(" /DecodeParms << /JBIG2Globals " + std::to_string(globals_id) + " 0 R >>");
        }
        buf.append(" /Length " + std::to_string(pdf_out.page_sizes[i]) + " >>\nstream\n");
        if (pdf_out.page_bufs[i] && pdf_out.page_sizes[i] > 0) {
            buf.append(reinterpret_cast<const char*>(pdf_out.page_bufs[i]), pdf_out.page_sizes[i]);
        }
        buf.append("\nendstream\nendobj\n");

        // Content Stream
        std::string content = "q " + fmt_pt(pt_w) + " 0 0 " + fmt_pt(pt_h) + " 0 0 cm /Im0 Do Q\n";
        start_obj(cnt_id);
        buf.append("<< /Length " + std::to_string(content.size()) + " >>\nstream\n");
        buf.append(content);
        buf.append("endstream\nendobj\n");

        // Page
        start_obj(page_id);
        buf.append("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + fmt_pt(pt_w) + " " + fmt_pt(pt_h) + "]");
        buf.append(" /Resources << /XObject << /Im0 " + std::to_string(img_id) + " 0 R >> >> /Contents " +
                   std::to_string(cnt_id) + " 0 R >>\nendobj\n");
    }

    size_t xref_pos = buf.size();
    buf.append("xref\n0 " + std::to_string(total_objs + 1) + "\n0000000000 65535 f \n");
    for (int id = 1; id <= total_objs; ++id) {
        std::snprintf(num, sizeof(num), "%010zu 00000 n \n", offsets[static_cast<size_t>(id)]);
        buf.append(num);
    }
    buf.append("trailer\n<< /Size " + std::to_string(total_objs + 1) + " /Root 1 0 R >>\nstartxref\n" +
               std::to_string(xref_pos) + "\n%%EOF\n");

    std::ofstream ofs(out_path, std::ios::binary);
    if (!ofs) return false;
    ofs.write(buf.data(), static_cast<std::streamsize>(buf.size()));
    ofs.close();
    if (out_bytes) *out_bytes = buf.size();
    return !ofs.fail();
}

} // namespace sd
