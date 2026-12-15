## [Unreleased]

### Added
- Extend `--clean-paper` to broad paper shading and marks outside a confirmed sheet boundary, including open edge notches.

### Changed
- Report elapsed time, new output size, and new and reused page counts after successful CLI runs. With `--profile`, show filenames, skip and reuse reasons and separate timings for dithering and paper cleanup.

### Fixed
- Preserve dithering up to text on confirmed gray backgrounds, reducing white cutouts around text in shaded tables. Folder runs create a fresh output when only PNGs from the previous renderer are available.

## [0.8.4] - 2026-12-13

### Fixed
- Keep dithering and HQ refinement identical across single-page and batch runs, independent of the worker count.
- Apply TIFF and JPEG orientation, including matching DPI axes, and preserve the page order when exporting multiple TIFF inputs to PNG.
- Read TIFF FillOrder 2 and reject incomplete TIFF strips instead of padding damaged pages.
- Import physical resolution from JPEG EXIF and BMP headers, with PNG EXIF as a fallback for pHYs.
- Prevent folder reruns from reprocessing generated PNGs and reuse completed pages from unchanged sources.
- Keep interrupted PNG exports out of folder inputs and protect existing output paths from being overwritten.
- Fail batches with missing input files or unmatched wildcard patterns before writing any pages.
- Apply the A4 fallback for placeholder DPI only when both axes indicate the same placeholder.

### Changed
- Decode TIFF pages as needed to limit the number of grayscale pages in memory.
- Speed up the paper cleanup and HQ filters with equivalent output.
- Count full-resolution text tones by RLSA mask cell with equivalent masks.
- Calculate tone percentiles from the full grayscale histogram to avoid aliasing with periodic print screens.
- Record the producing release in PNG metadata independently of the renderer revision used for reuse.

### Removed
- Retire the legacy `--clean-borders` and `--clean-shadows` options. Corroborated marks can be treated with `--clean-paper`.

## [0.8.3]

### Added
- Native opt-in `--clean-paper` postprocessing for corroborated roller marks and small toner groups in 300 dpi grayscale scans.
- Documented the local content protection and the RLSA text and halftone mask comparison.

## [8.2.0] - 2026-12-06

### Changed
- Encapsulated stb_image, stb_image_resize2, and stb_image_write into a single translation unit (src/sd_image_io.cpp) with sd:: wrappers (decode_gray8_from_memory, esize_gray8_catmullrom, zlib_compress_buffer, zlib_decode_buffer).
- Updated sd_png1bit.hpp and sd_tiff.hpp to use sd:: wrappers instead of direct stb_* calls/macros.
- Removed unused TGA and PNM (PBM/PGM/PPM) input formats and disabled unused stb_image format decoders (STBI_NO_GIF, STBI_NO_PSD, STBI_NO_TGA, STBI_NO_PNM).
- Bumped project version to 8.2.0.
## [8.1.0] - 2026-12-01
### Added
- **--deskew**: Automatic document page straightening (+-5 deg) using vertical gradient projection variance with subpixel 3-tap smoothing and strict confidence safeguards.
- **--clean-borders**: Automatic content-box-based border cleaning (whiteout outside content box); removes dark scanning shadows, ISO hole punches, and corner staples without shifting page layout.
### Changed
- Streamlined CLI: Structure-Aware is the default; direct flags --hq, --fs, --burkes, --bayer4 replace legacy --method.
- Automatic A4 fitting (--fit-a4) for PDF output by default (--no-fit to disable).
### Removed
- Removed obsolete benchmark diffusion tables (OSTRO_LUT, ZHOU_LUT) from src/smartdither_core.cpp.
- Removed legacy hit-or-miss --clean-edges pass (0.00% measured compression gain on real scans).
# Changelog

All notable changes to `smart-dither` are documented in this file.

## [v7.5.0] - 2026-11-29

### Features
- Added native multi-page `.jb2` batch export (`jbig2_encode_multipage_1bpp`) alongside multi-page `.pdf` export.
- Added automatic **1-Bit Fast-Path** for already binarized `0/255` images (0-bit diff, ~10x faster).
- Added zero-aliasing `--fit-a4` white-border layout and `--dpi` override with dummy-DPI (72/96) safeguard.
- Added `JBIG2_DLL_PATH` environment variable override and standardized Windows/Linux library lookup (`C:\Program Files\JBIG2-WIC\jbig2_wic.dll`).
- Enabled `--parallel` batch processing by default (`--no-parallel` to disable).

### Performance & Quality
- Aligned C-API integration with `jbig2-tools` v3.1.0 (`flags` parameter & unified profiles).
- Fixed OpenMP thread oversubscription in `build_rlsa_mask` via `max_bands` and OpenMP barrier safety in `--clean-edges`.
- Refined `--clean-edges` to strict isolated noise/pinhole removal (`nb_black == 0 / == 8`) and added unsharp deadzone protection.
- Fixed RGBA/transparency handling by compositing onto white and switched `-u` 2x upscale to `LANCZOS`.
