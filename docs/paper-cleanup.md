# Paper cleanup

`smart-dither scan.png -o cleaned.png --clean-paper` enables an experimental C++ postprocessing pass. The pass reads the 8-bit grayscale page and sets approved black pixels to white in the packed result after dithering and before export. Pages in a folder or multipage TIFF are processed independently.

The detector is calibrated for 300 dpi (within 2 dpi on both axes). Already-binary pages and pages resized by upscaling or A4 downscaling bypass it. The background check uses the scan area when A4 fitting only adds borders. If an input has no DPI metadata, the CLI's usual DPI fallback applies. The CLI reports how many black pixels it set to white.

## Detection and detail protection

- **Paper shading** is eligible for correction when a smooth tone change extends along a broad part of a page side and leads into brighter paper. The first three strips need supporting paper across at least three quarters of the side (at least half the tiles in each of three bands). Both ends of each successive strip must lead into brighter paper. The detector checks the original grayscale scanline at each depth. A uniform ramp permits a smaller buffer between text lines. Even a one-level deviation from the brighter reference stays in the output. For a crosswise gradient it checks the interpolated tone and the direction of local changes. For grain it requires a narrow range observed at both margins. These less certain cases retain a full 24-pixel tile as a buffer.
- **Marks outside the sheet** can be cleared when several visible edges and a shared dark scanner background establish the paper boundary. An open, rounded notch at the edge can be cleared where it matches that background. An exposed, clipped corner also needs independently confirmed sheet geometry, two consistent sloping boundary measurements and pixels matching the backing tone. A rectangular frame or a bevel alone is ambiguous and stays in the output.
- **Roller marks** need corroborating repeats and adjacent bright paper. The detector aligns their grayscale patches and protects coherent strokes extending from nearby paper into a mark. It scans both axes, including the page interior.
- **Small toner spots** must form a recurring group near a separately corroborated roller mark. Copied motifs and unsupported isolated dots are kept.

An isolated stain or hole within the sheet, a staple, a sharp crease, or a shadow over printed content can still be ambiguous. These areas remain unless one of the conditions above establishes a removable paper or print artifact. The pass changes the packed 1-bit result and leaves grayscale samples intact.

A very faint detail within the measured paper grain or a printed shape indistinguishable from exposed scanner backing can still be ambiguous. A local darkening superimposed on a broad gradient can reduce coverage. Check important documents against the source.

Folder runs use `paper2` for `--clean-paper` and regenerate older cleaned pages alongside the existing files. The reuse key for ordinary rendering still matches existing exports.


## Text and halftone mask comparison

A separate experiment exported the RLSA milestone's text, recovered-line and halftone signals without changing its rendering. It compared each signal, their union and their intersection as additional vetoes on the existing cleanup.

The two original test scans had the same 134 and 564 changed black pixels with every variant. In 20 overlay tests, local protection preserved all 860 marked black content pixels. Of the 598 marked pixels proposed for removal, 56 had both a local and a Smart Dither veto, and 542 had only a local veto. Requiring agreement for a veto would have exposed those 542 pixels. The halftone mask covered both a simulated punch hole and a matching graphic, while leaving a pale shadow and a matching soft graphic unmarked.

The native pass uses the prototype's local protection. Text and halftone signals can corroborate a concern in diagnostics. An empty rendering mask provides no evidence that a region is blank paper.
