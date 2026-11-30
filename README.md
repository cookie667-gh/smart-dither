# smart-dither

**High-performance, structure-aware 1-bit document dithering and JBIG2/PDF pipeline in C++20.**

`smart-dither` converts grayscale and color document scans into crisp, archive-grade 1-bit bitmaps. It combines **RLSA text/halftone segmentation** with **Sign-Lap-SF4 structure-aware error diffusion** and optional **2-pass Constrained DBS** refinement — delivering sharp, halo-free text alongside smooth halftones.

---

## Key Features (v8.0.0)

| Feature | Details |
|---|---|
| **Standalone C++20 CLI** | Single ~720 KB binary (`smart-dither.exe` / `smart-dither`), zero Python or VC++ Redistributable required (`/MT` + `std::thread`) |
| **Structure-Aware (`--sa`)** | Fast 1-pass Sign-Lap-SF4 diffusion with isotropic edge preservation and anti-clumping |
| **High-Quality (`--hq`)** | 2-pass Constrained Direct Binary Search (DBS) with lossless row-skipping on text/white space |
| **1-Bit Fast-Path** | Automatically detects pre-binarized scans and bypasses RLSA/dithering (0-bit diff, ~10× speedup) |
| **Broad Input Support** | PNG, JPEG, BMP, TGA, PNM, **Single- & Multi-Page TIFF** (Raw, PackBits, LZW, Deflate), and **direct folder input** with natural sorting |
| **Direct Export Formats** | True 1-bit PNG (with `pHYs` DPI), Raw PBM, Single/Multi-Page `.jb2`, and Multi-Page `.pdf` (via optional `jbig2_wic.dll` / `libjbig2.so` from [jbig2-tools](https://github.com/cookie667-gh/jbig2-tools)) |
| **Lossless A4 Fitting (`--fit-a4`)** | Centers pages <= A4 at native DPI with white borders (zero moiré/aliasing); downscales oversized pages in 8-bit Catmull-Rom prior to dithering |

---

## Performance

Measured on a 38-page real-world 300 DPI grayscale scan batch (`--sa --fit-a4` -> Multi-Page JBIG2 PDF):

| Stage | Time (38 pages) | Throughput |
|---|---|---|
| Decode + A4 Fit + RLSA + C++20 Core | ~1.21 s | ~31 pages/s |
| JBIG2 Symbol/Halftone PDF Encode + Save | ~0.69 s | ~55 pages/s |
| **Total End-to-End** | **~1.91 s** | **~20 pages/s** |

---

## Quick Start (Standalone CLI)

```bash
# Single image -> true 1-bit PNG (Structure-Aware)
smart-dither scan.png out.png --sa

# Entire folder of scans -> A4 Multi-Page JBIG2 PDF
smart-dither scans/ archive.pdf --sa --fit-a4 --profile

# Multi-Page TIFF -> Multi-Page JBIG2 (.jb2)
smart-dither document.tif document.jb2 --sa --lossy-safe

# Maximum halftone fidelity (2-pass Constrained DBS)
smart-dither photo_page.png out_hq.png --sa --hq --clean-edges
```

### CLI Options

| Option | Description |
|---|---|
| `-o, --output <path>` | Explicit output file path (`.png`, `.pbm`, `.jb2`, `.pdf`) |
| `--sa` | Structure-Aware dithering (Sign-Lap-SF4) |
| `--hq` | 2-pass Constrained DBS refinement (use with `--sa`) |
| `--bayer4` | 4×4 ordered Bayer dither (automatically selects JBIG2 Halftone profile `flags=8`) |
| `--method <name>` | `floyd_steinberg`, `burkes`, `ostromoukhov`, `zhou_fang`, `structure_aware`, `bayer4` |
| `--fit-a4` | Center <= A4 with white borders; downscale > A4 in 8-bit before dithering |
| `--dpi <N>` | Override input DPI (e.g. `--dpi 300`) |
| `--clean-edges` | Conservative 3×3 isolated noise-pixel and pinhole cleaner |
| `--gamma <G>` / `--sharpen <S>` | Gamma (default `1.0`) and text unsharp strength (default `0.6`) |
| `--no-stretch` | Disable automatic histogram contrast stretching |
| `-u, --upscale` | 2× Catmull-Rom upscale prior to dithering |
| `--fast` / `--lossy-safe` | JBIG2 encoder profiles (`flags=16` Fast / `flags=6` Xerox-safe) |
| `--parallel` / `--no-parallel` | Parallel batch processing (enabled by default for >1 pages) |
| `--profile` | Print per-stage timing breakdown |

---

## JBIG2 & PDF Support

For `.jb2` and `.pdf` export, `smart-dither` dynamically loads `jbig2_wic.dll` (Windows) or `libjbig2.so` (Linux) from [jbig2-tools](https://github.com/cookie667-gh/jbig2-tools) in this order:

| Priority | Location |
|---|---|
| 1 | `JBIG2_DLL_PATH` environment variable |
| 2 | `C:\Program Files\JBIG2-WIC\jbig2_wic.dll` (Windows) or `/usr/local/lib/libjbig2.so` (Linux) |
| 3 | Same directory as the `smart-dither` binary |

PNG and PBM exports work completely standalone without any external DLL/SO.

---

## Building from Source (CMake + C++20)

No external dependencies are required (`stb_image`, `stb_image_resize2`, and `stb_image_write` are vendored in `third_party/`).

```bash
# Windows (MSVC, static /MT runtime)
cmake -B build -A x64
cmake --build build --config Release

# Linux (GCC / Clang, C++20)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Build outputs:
- `smart-dither` / `smart-dither.exe` — Standalone CLI binary
- `libsmartdither_core.so` / `smartdither_core.dll` — Shared C-API library (`include/smartdither_c_api.h`)
- `libsmartdither_core_static.a` / `smartdither_core_static.lib` — Static library

---

## License

BSD 3-Clause License — see `LICENSE` for details.
