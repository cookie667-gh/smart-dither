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
