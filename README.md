# smart-dither

> [!NOTE]
> [![Latest Release](https://img.shields.io/github/v/release/cookie667-gh/smart-dither?label=Latest%20Release)](https://github.com/cookie667-gh/smart-dither/releases/latest) — Single-TU stb I/O encapsulation (sd_image_io), structure-aware 1-bit dithering & JBIG2/PDF export.

![Version](https://img.shields.io/badge/version-v0.8.3-blue)

**High-performance, structure-aware 1-bit document dithering and JBIG2/PDF pipeline in C++20.**

`smart-dither` converts grayscale and color document scans into crisp, archive-grade 1-bit bitmaps. It combines **RLSA text/halftone segmentation** with **Sign-Lap-SF4 structure-aware error diffusion** (default) and optional **2-pass Constrained DBS** (`--hq`) refinement — delivering sharp, halo-free text alongside smooth halftones.

---

## Key Features (v0.8.3)

| Feature | Details |
|---|---|
| **Standalone C++20 CLI** | Single ~720 KB binary (`smart-dither.exe` / `smart-dither`), zero Python or VC++ Redistributable required (`/MT` + `std::thread`) |
| **Structure-Aware Default** | Fast 1-pass Sign-Lap-SF4 diffusion with isotropic edge preservation and anti-clumping |
| **High-Quality (`--hq`)** | 2-pass Constrained Direct Binary Search (DBS) with lossless row-skipping on text/white space |
| **1-Bit Fast-Path** | Automatically detects pre-binarized scans and bypasses RLSA/dithering (0-bit diff, ~10× speedup) |
| **Broad Input Support** | PNG, JPEG, BMP, **Single- & Multi-Page TIFF** (Raw, PackBits, LZW, Deflate), and **direct folder input** with natural sorting |
| **Direct Export Formats** | True 1-bit PNG (with `pHYs` DPI), Single/Multi-Page `.jb2`, and Multi-Page `.pdf` (via optional `jbig2_wic.dll` / `libjbig2.so` from [jbig2-tools](https://github.com/cookie667-gh/jbig2-tools)) |
| **Document Preprocessing** | `--deskew` (+-5 deg straightening) and `--clean-borders` (removes scan borders, hole punches, and corner staples) |
| **Automatic A4 PDF Fitting** | Automatically enabled for `.pdf` output (`--no-fit` to disable): centers pages <= A4 at native DPI with white borders; downscales oversized pages in 8-bit Catmull-Rom prior to dithering |

---

## Quick Start

```bash
# Single image -> true 1-bit PNG (Structure-Aware default)
smart-dither scan.png out.png

# Entire folder of scans -> A4 Multi-Page JBIG2 PDF (--fit-a4 is automatic)
smart-dither scans/ archive.pdf --profile

# Multi-Page TIFF -> Multi-Page JBIG2 (.jb2)
smart-dither document.tif document.jb2 --lossy-safe

# Maximum halftone fidelity (2-pass Constrained DBS)
smart-dither photo_page.png out_hq.png --hq
```

### CLI Options

| Option | Description |
|---|---|
| `-o, --output <path>` | Explicit output file path (`.png`, `.jb2`, `.pdf`) |
| `--deskew` | Straighten pages (+-5 deg, projection variance + confidence check) |
| `--clean-borders` | Clean borders, hole punches and staples (whiteout outside content box) |
| `--clean-paper` | Experimental, content-protected cleanup of corroborated printer marks and toner groups at 300 dpi |
| `--hq` | High-quality 2-pass Constrained DBS refinement |
| `--fs` | Classic Floyd-Steinberg dithering |
| `--burkes` | Burkes error diffusion |
| `--bayer4` | 4×4 ordered Bayer dither (uses JBIG2 Halftone profile `flags=8`) |
| `--fit-a4` | Center <= A4 with white borders; downscale > A4 in 8-bit (auto for PDF) |
| `--no-fit` | Disable automatic A4 fitting for PDF output |
| `--dpi <N>` | Override input DPI (e.g. `--dpi 300`) |
| `--fast` / `--lossy-safe` | JBIG2 encoder profiles (`flags=16` Fast / `flags=6` Xerox-safe) |
| `--profile` | Print per-stage timing breakdown |
| `--version` / `-h, --help` | Print version or help message |

---

## Paper Cleanup

```bash
smart-dither scan.png cleaned.png --clean-paper
```

The optional C++ pass analyzes the 8-bit scan and whitens approved pixels in the final 1-bit page before export. It is calibrated for grayscale pages around 300 dpi and preserves uncertain marks. [Algorithm, limits and mask comparison](docs/paper-cleanup.md)

---

## JBIG2 & PDF Support

For `.jb2` and `.pdf` export, `smart-dither` dynamically loads `jbig2_wic.dll` (Windows) or `libjbig2.so` (Linux) from [jbig2-tools](https://github.com/cookie667-gh/jbig2-tools) in this order:

| Priority | Location |
|---|---|
| 1 | `JBIG2_DLL_PATH` environment variable |
| 2 | `C:\Program Files\JBIG2-WIC\jbig2_wic.dll` (Windows) or `/usr/local/lib/libjbig2.so` (Linux) |
| 3 | Same directory as the `smart-dither` binary |

PNG exports work completely standalone without any external DLL/SO.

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

## License

BSD 3-Clause License — see `LICENSE` for details.

## Zurückgestellte Experimente

- **Eigener 8-Bit-Resize/Resample:** Der Versuchs-Code liegt in Test/test_resampler_ab.cpp. Er implementiert einen zeilenweisen Catmull-Rom-Resampler für ein 1-Kanal-8-Bit-Bild mit Float-Zwischenpuffer. Im damaligen Vergleich waren die Pixelwerte identisch zum Produktivpfad (MAE 0, MaxDiff 0), die eigene Implementierung war aber deutlich langsamer als die eingebundene stb_image_resize2-Bibliothek (sd::resize_gray8_catmullrom in src/sd_image_io.cpp). Für spätere Performance-Prüfungen aufbewahrt; derzeit kein Ersatzkandidat ohne wesentliche Optimierung.
- **--clean-shadows:** Experimentelle Schattenkorrektur, derzeit defekt beziehungsweise ohne nachweisbaren Effekt auf der Testseite. Code in src/sd_preprocess.hpp und CLI-Schalter in src/smartdither_cli.cpp; für spätere Fehleranalyse vorgemerkt, nicht als verlässliche Korrektur betrachten.
