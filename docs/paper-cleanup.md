# Paper cleanup

`smart-dither scan.png cleaned.png --clean-paper` enables an experimental C++ postprocessing pass. The pass reads the 8-bit grayscale page and sets approved black pixels to white in the packed result after dithering and before export. Pages in a folder or multipage TIFF are processed independently.

The detector is calibrated for 300 dpi (within 2 dpi on both axes). Already-binary pages and pages resized by upscaling or A4 downscaling bypass it. If an input has no DPI metadata, the CLI's usual DPI fallback applies. The CLI reports how many black pixels it set to white.

## Detection and detail protection

- **Roller marks** need corroborating repeats and adjacent bright paper. The detector aligns their grayscale patches and protects coherent strokes extending from nearby paper into a mark. It scans both axes, including the page interior.
- **Small toner spots** must form a recurring group near a separately corroborated roller mark. Copied motifs and unsupported isolated dots are kept.
- **Standalone shadows, holes, staples, folds and larger stains** remain in the output when their tone, position or shape cannot establish that they are artifacts. The legacy `--clean-borders` and `--clean-shadows` options are separate preprocessing passes. Use `--clean-paper` alone for the protection described here.

## Text and halftone mask comparison

A separate experiment exported the RLSA milestone's text, recovered-line and halftone signals without changing its rendering. It compared each signal, their union and their intersection as additional vetoes on the existing cleanup.

The two original test scans had the same 134 and 564 changed black pixels with every variant. In 20 overlay tests, local protection preserved all 860 marked black content pixels. Of the 598 marked pixels proposed for removal, 56 had both a local and a Smart Dither veto, and 542 had only a local veto. Requiring agreement for a veto would have exposed those 542 pixels. The halftone mask covered both a simulated punch hole and a matching graphic, while leaving a pale shadow and a matching soft graphic unmarked.

The native pass uses the prototype's local protection. Text and halftone signals can corroborate a concern in diagnostics. An empty rendering mask provides no evidence that a region is blank paper.
