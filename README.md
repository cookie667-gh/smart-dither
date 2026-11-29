# smart-dither

Fast, high-quality 1-bit document binarization and structure-aware halftoning (**Python + C/OpenMP**) with native in-memory **JBIG2** and **multi-page PDF** export.

## Highlights (v7.5.0)

* **C-RLSA Segmentation:** Automatically separates crisp text from halftone/photo regions.
* **Structure-Aware Dithering (`--sa`):** Fast 1-pass *Sign-Lap-SF4* error diffusion; optional 2-pass *Constrained DBS* (`--hq`) for maximum tonal fidelity.
* **1-Bit Fast-Path:** Already binarized `0/255` pages bypass RLSA/dithering and pass through bit-identically.
* **Native JBIG2 & PDF Export:** Direct in-memory encoding via [`jbig2-tools`](https://github.com/cookie667-gh) (`jbig2_wic.dll` / `libjbig2.so`, v3.1.0+ C-API) -- single-page `.jb2`, multi-page `.jb2`, and multi-page `.pdf` with cross-page symbol dictionaries.
* **Zero-Aliasing A4 Layout (`--fit-a4`):** Centers pages `<= A4` at native DPI with white borders (zero post-dither scaling) and downscales oversized scans in 8-bit grayscale *before* dithering.
* **Parallel Batch Processing:** Enabled by default for multi-file runs (`--no-parallel` to disable).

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

Licensed under the **BSD 3-Clause License** -- see `LICENSE` for details.
