# smart-dither

> [!NOTE]
> [![Latest Release](https://img.shields.io/github/v/release/cookie667-gh/smart-dither?label=Latest%20Release)](https://github.com/cookie667-gh/smart-dither/releases/latest) [![Build & Release](https://github.com/cookie667-gh/smart-dither/actions/workflows/ci.yml/badge.svg)](https://github.com/cookie667-gh/smart-dither/actions/workflows/ci.yml) [![License](https://img.shields.io/badge/License-BSD%203--Clause-blue.svg)](LICENSE) — C-RLSA segmentation, structure-aware halftoning (`--sa` / `--hq`), 1-bit fast-path & native in-memory multi-page JBIG2/PDF export.

Fast, high-quality 1-bit document binarization and structure-aware halftoning (**Python + C/OpenMP**) for **Windows x64** and **Linux x64** with native in-memory **JBIG2** and **multi-page PDF** export.

## Features

- **C-RLSA Segmentation:** Automatically separates crisp text from halftone/photo regions directly in C/OpenMP.
- **Structure-Aware Dithering (`--sa`):** Fast 1-pass *Sign-Lap-SF4* error diffusion; optional 2-pass *Constrained DBS* (`--hq`) for maximum tonal fidelity.
- **1-Bit Fast-Path:** Already binarized `0/255` pages bypass RLSA/dithering and pass through with 0-bit diff.
- **Native JBIG2 & PDF Export:** Direct in-memory encoding via [`jbig2-tools`](https://github.com/cookie667-gh/jbig2-tools) (`jbig2_wic.dll` / `libjbig2.so`, v3.1.0+ C-API) — single-page `.jb2`, multi-page `.jb2`, and multi-page `.pdf` with cross-page symbol dictionaries.
- **Zero-Aliasing A4 Layout (`--fit-a4`):** Centers pages `<= A4` at native DPI with white borders (zero post-dither scaling) and downscales oversized scans in 8-bit grayscale *before* dithering.
- **Parallel Batch Processing:** Enabled by default for multi-file runs (`--no-parallel` to disable).

## Installation & Build

```bash
pip install numpy pillow
python setup.py build_ext --inplace
```

## Usage Examples

```bash
# Single page to lossless JBIG2
python smart_dither.py page.png page.jb2 --sa --profile

# Multi-page PDF (parallel, uniform A4 without post-dither scaling)
python smart_dither.py "*.png" document.pdf --sa --fit-a4 --profile

# Multi-page standalone JBIG2
python smart_dither.py "*.png" bundle.jb2 --sa --profile

# High-quality mode (Constrained DBS) + manual DPI override
python smart_dither.py scan.png out.pdf --sa --hq --fit-a4 --dpi 300
```

## JBIG2 Library Lookup Order

1. Environment variable `JBIG2_DLL_PATH` (optional developer override)
2. Windows: `C:\Program Files\JBIG2-WIC\jbig2_wic.dll` (Linux: `/usr/local/lib/libjbig2.so`, `/usr/lib/libjbig2.so`)
3. Script directory (`jbig2_wic.dll` / `libjbig2.so`)

## License

Licensed under the **BSD 3-Clause License** — see [`LICENSE`](LICENSE) for details.
