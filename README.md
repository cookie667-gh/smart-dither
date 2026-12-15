# smart-dither

[![Latest release](https://img.shields.io/github/v/release/cookie667-gh/smart-dither?label=Release)](https://github.com/cookie667-gh/smart-dither/releases/latest)
[![Build](https://github.com/cookie667-gh/smart-dither/actions/workflows/ci.yml/badge.svg?branch=main&event=push)](https://github.com/cookie667-gh/smart-dither/actions/workflows/ci.yml)

**High-performance, structure-aware 1-bit document dithering and JBIG2/PDF pipeline in C++20.**

`smart-dither` converts grayscale and color document scans into crisp, archive-grade 1-bit bitmaps. It combines **RLSA text/halftone segmentation** with **Sign-Lap-SF4 structure-aware error diffusion** (default) and optional **2-pass Constrained DBS** (`--hq`) refinement — delivering sharp, halo-free text alongside smooth halftones.

---

## Key Features

| Feature | Details |
|---|---|
| **Standalone C++20 CLI** | Single ~720 KB binary (`smart-dither.exe` / `smart-dither`), zero Python or VC++ Redistributable required (`/MT` + `std::thread`) |
| **Structure-Aware Default** | Fast 1-pass Sign-Lap-SF4 diffusion with isotropic edge preservation and anti-clumping |
| **High-Quality (`--hq`)** | 2-pass Constrained Direct Binary Search (DBS) with lossless row-skipping on text/white space |
| **Gray Backgrounds Behind Text** | The text mask keeps strokes sharp. Where it would erase a dither dot, a local grayscale check can retain the dot on shaded backgrounds. With `--hq`, retained dots are applied after refinement. |
| **1-Bit Fast-Path** | Automatically detects pre-binarized scans and bypasses RLSA/dithering (0-bit diff, ~10× speedup) |
| **Broad Input Support** | PNG, JPEG, BMP, **Single- & Multi-Page TIFF** (Raw, PackBits, LZW, Deflate), and **direct folder input** with natural sorting |
| **Direct Export Formats** | True 1-bit PNG (with `pHYs` DPI), Single/Multi-Page `.jb2`, and Multi-Page `.pdf` (via optional `jbig2_wic.dll` / `libjbig2.so` from [jbig2-tools](https://github.com/cookie667-gh/jbig2-tools)) |
| **Deskew** | Straighten pages with `--deskew` (up to 5°) |
| **Paper Cleanup** | `--clean-paper` removes corroborated printer marks and toner groups on 300 dpi scans after dithering while protecting document detail. [Algorithm and limits](docs/paper-cleanup.md) |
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

### Repeating a folder run

A folder scan skips PNG exports marked by smart-dither, including incomplete files whose marker can still be read. For automatic per-page PNG output it reuses completed pages when the source file's name, size and modification time, the rendering settings and the renderer revision match. If an earlier run stopped partway through a TIFF, the next run produces the missing pages. A run with an explicit output destination uses the full set of source pages.

New PNG exports store the CMake project release in the PNG `Software` field. The release identifies the program version used to create the file. The renderer revision controls reuse and changes when new rendering behavior makes previous outputs incompatible. A newer release with the same renderer revision can reuse matching exports. When a new export is needed and the preferred name is occupied, the program writes a numbered copy.

Older automatic 1-bit PNG exports with the known PNG layout and a matching source name are also excluded as inputs. Running the folder once creates a new, marked export for reuse. Files passed directly as arguments can always be converted, including existing 1-bit images and smart-dither exports.

When passing several input filenames, use `-o` to identify the destination. A missing input then fails the run before any pages are written.

Every successful run reports the total elapsed time, the number of pages written and reused, and the size of the newly written output in KiB. Use `--profile` for the filenames and reasons behind reuse or skips, stage timings per page, and the encoding and writing time for the output. Page timings can overlap when pages run in parallel.

### CLI Options

| Option | Description |
|---|---|
| `-o, --output <path>` | Explicit output file path (`.png`, `.jb2`, `.pdf`) |
| `--deskew` | Straighten pages (+-5 deg, projection variance + confidence check) |
| `--clean-paper` | Experimental, content-protected cleanup of corroborated printer marks and toner groups at 300 dpi |
| `--hq` | High-quality 2-pass Constrained DBS refinement |
| `--fs` | Classic Floyd-Steinberg dithering |
| `--burkes` | Burkes error diffusion |
| `--bayer4` | 4×4 ordered Bayer dither (uses JBIG2 Halftone profile `flags=8`) |
| `--fit-a4` | Center <= A4 with white borders; downscale > A4 in 8-bit (auto for PDF) |
| `--no-fit` | Disable automatic A4 fitting for PDF output |
| `--dpi <N>` | Override input DPI (e.g. `--dpi 300`) |
| `--fast` / `--lossy-safe` | JBIG2 encoder profiles (`flags=16` Fast / `flags=6` Xerox-safe) |
| `--profile` | Report reuse and skip reasons, and timings for individual processing stages |
| `--version` / `-h, --help` | Print version or help message |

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
