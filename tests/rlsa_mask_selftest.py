"""Regression cases for hard-text masks on mixed-tone document scans."""

import ctypes
from pathlib import Path
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont


def build_mask(library, source, threads):
    height, width = source.shape
    half = np.zeros(((height + 1) // 2, (width + 1) // 2), dtype=np.uint8)
    status = library.sd_build_rlsa_mask(
        source.ctypes.data, half.ctypes.data, width, height, 1.0, 1, threads
    )
    assert status == 0, f"Mask generation failed with status {status}"
    return half.repeat(2, axis=0).repeat(2, axis=1)[:height, :width].astype(bool)


def main():
    library = ctypes.CDLL(str(Path(sys.argv[1]).resolve()))
    library.sd_build_rlsa_mask.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
        ctypes.c_float, ctypes.c_int, ctypes.c_int,
    ]
    library.sd_build_rlsa_mask.restype = ctypes.c_int
    font = ImageFont.load_default(size=35)
    page = Image.new("L", (621, 321), 255)
    draw = ImageDraw.Draw(page)

    def text_row(y, levels):
        x = 20
        spans = []
        for glyph, level in zip("DETAILED TEXT", levels, strict=True):
            draw.text((x, y), glyph, font=font, fill=level)
            end = x + font.getlength(glyph)
            spans.append(np.s_[y:y+46, int(x):int(end)])
            x = end
        return spans

    # A medium-gray initial amid dark letters and a predominantly gray heading
    # with a single confidently recognized letter near its end.
    mixed = text_row(12, [85] + [26] * 12)
    heading = text_row(75, [92] * 10 + [26] + [92] * 2)
    fallback = text_row(137, [92] * 13)
    faint = text_row(199, [155] * 13)

    # Aligned gray swatches resemble a text line by spacing and height alone.
    graphic = np.s_[270:301, 18:222]
    for i, level in enumerate((28, 93, 30, 82, 30, 91)):
        x = 20 + i * 33
        draw.rectangle((x, 274, x + 23, 295), fill=level)

    source = np.array(page)
    # Keep these dark seeds off the even-even sampling grid of the original
    # text pass. They still belong to separate full-resolution glyphs.
    for index in (0, 1, 3, 5, 6, 7, 10, 11, 12):
        rows, cols = fallback[index]
        glyph = source[rows, cols]
        yy, xx = np.where(glyph == 92)
        off_grid = ((yy + rows.start) % 2 == 1) | ((xx + cols.start) % 2 == 1)
        glyph[yy[off_grid], xx[off_grid]] = 42
    mask = build_mask(library, source, 1)
    assert np.array_equal(mask, build_mask(library, source, 4))
    for label, region in (("initial", mixed[0]), ("heading with off-grid ink", fallback[0])):
        ink = source[region] < 130
        assert np.any(ink), f"No ink in the fixture for {label}"
        coverage = mask[region][ink].mean()
        assert coverage >= 0.55, f"Incomplete mask for {label}: {coverage:.1%}"
    for region in heading:
        ink = source[region] < 130
        assert not mask[region][ink].any(), "Gray heading switched to hard binarization"
    assert not mask[graphic][source[graphic] == 93].any(), "Gray swatch promoted to text"
    assert not mask[faint[0]].any(), "Faint unconfirmed text promoted to hard binarization"
    print("RLSA text and graphics mask regressions passed")


if __name__ == "__main__":
    main()
