"""Regression cases for reproducible rendering and scan import."""

import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image, ImageOps, TiffImagePlugin


def test_percentiles(library):
    percentiles = library.sd_fast_percentiles_u8
    percentiles.argtypes = (
        [ctypes.c_void_p, ctypes.c_int, ctypes.c_int] + [ctypes.c_float] * 3 +
        [ctypes.POINTER(ctypes.c_float)] * 3
    )
    percentiles.restype = None

    screen = np.full((65, 101), 207, dtype=np.uint8)
    screen[::4, ::4] = 253
    white_runs = np.full((11, 13), 255, dtype=np.uint8)
    white_runs[2, 4:8] = (28, 40, 100, 160)
    white_runs[-1, -3:] = (0, 60, 127)
    for image in (screen, np.roll(screen, 1, axis=1), white_runs):
        height, width = image.shape
        sorted_pixels = np.sort(image.ravel())
        for requested in ((0.2, 2, 98), (0, 50, 100)):
            values = [ctypes.c_float() for _ in requested]
            percentiles(image.ctypes.data, width, height, *requested, *map(ctypes.byref, values))
            expected = [sorted_pixels[int(ctypes.c_float(p).value * 0.01 * (image.size - 1))]
                        for p in requested]
            assert [v.value for v in values] == expected, (image.shape, requested)


def test_print_screen(run, directory):
    # Shift the print screen by one pixel while keeping a pale feature fixed.
    # A sampled white point can make that feature disappear at one phase.
    feature = np.s_[132:166, 152:288]
    interior = np.s_[137:161, 160:280]
    for phase in (0, 1):
        gray = np.full((257, 513), 207, dtype=np.uint8)
        gray[::4, phase::4] = 253
        gray[feature] = 224
        source = directory / f"screen-{phase}.png"
        target = directory / f"screen-{phase}-out.png"
        Image.fromarray(gray).save(source, dpi=(300, 300))
        run(source, "-o", target)
        with Image.open(target) as output:
            ink = 1 - np.asarray(output)[interior].mean()
        assert 0.09 <= ink <= 0.14, (phase, ink)


def test_worker_budgets(library, source):
    pipeline = library.sd_process_pipeline
    pipeline.argtypes = (
        [ctypes.c_void_p] * 3 + [ctypes.c_int] * 5 + [ctypes.c_float] * 5 +
        [ctypes.c_int] * 3
    )
    pipeline.restype = ctypes.c_int
    height, width = source.shape
    tm_h, tm_w = (height + 1) // 2, (width + 1) // 2
    mask = np.zeros((tm_h, tm_w), dtype=np.uint8)
    mask[31:43, 13:78] = 1

    def render(mode, hq, threads):
        out = np.empty((height, (width + 7) // 8), dtype=np.uint8)
        status = pipeline(source.ctypes.data, mask.ctypes.data, out.ctypes.data,
                          width, height, tm_w, tm_h, mode, 1.0, 0.0, 1.0, 1.0,
                          0.6, 0, hq, threads)
        assert status == 0
        return out.tobytes()

    for mode, hq in ((0, 0), (1, 0), (4, 0), (4, 1), (5, 0)):
        expected = render(mode, hq, 1)
        for threads in (2, 4, 8):
            assert render(mode, hq, threads) == expected, (mode, hq, threads)


def test_batch(run, directory, source):
    image = Image.fromarray(source)
    inputs = [directory / f"source-{i}.png" for i in range(3)]
    for i, path in enumerate(inputs):
        image.crop((0, i, image.width, image.height)).save(path, dpi=(300, 300))
    for options in ((), ("--hq",)):
        label = "hq" if options else "standard"
        one = directory / f"{label}-one.png"
        batch = directory / f"{label}-batch.png"
        serial = directory / f"{label}-serial.png"
        run(inputs[0], "-o", one, *options)
        run(*inputs, "-o", batch, *options)
        run(*inputs, "-o", serial, "--no-parallel", *options)
        assert one.read_bytes() == batch.with_stem(batch.stem + "_p001").read_bytes()
        assert one.read_bytes() == serial.with_stem(serial.stem + "_p001").read_bytes()


def test_orientation(run, directory):
    # Asymmetric, binary geometry checks all orientations and catches a polarity
    # or bit-order error without depending on the dithering implementation.
    pixels = np.full((81, 129), 255, dtype=np.uint8)
    pixels[5:21, 10:17] = 0
    pixels[30:35, 38:90] = 0
    pixels[61:76, 80:87] = 0
    binary = Image.fromarray(pixels != 0)
    transforms = (None, Image.Transpose.FLIP_LEFT_RIGHT, Image.Transpose.ROTATE_180,
                  Image.Transpose.FLIP_TOP_BOTTOM, Image.Transpose.TRANSPOSE,
                  Image.Transpose.ROTATE_270, Image.Transpose.TRANSVERSE,
                  Image.Transpose.ROTATE_90)
    dpi = (200, 300)
    for orientation, transform in enumerate(transforms, start=1):
        rotation = TiffImagePlugin.ImageFileDirectory_v2()
        rotation[266] = 2
        rotation[274] = orientation
        path = directory / f"orientation-{orientation}.tif"
        target = path.with_suffix(".png")
        binary.save(path, tiffinfo=rotation, compression="tiff_lzw", dpi=dpi)
        run(path, "-o", target)
        expected = binary if transform is None else binary.transpose(transform)
        with Image.open(target) as output:
            assert np.array_equal(np.array(output), np.array(expected)), orientation
            assert np.allclose(output.info["dpi"], dpi[::-1] if orientation >= 5 else dpi, atol=0.1)

    # Align edges with JPEG blocks so the grayscale decode remains binary.
    jpeg_image = Image.new("L", (128, 80), 255)
    jpeg_image.paste(0, (8, 24, 40, 48))
    exif = Image.Exif()
    exif[274] = 6
    jpeg = directory / "phone.jpg"
    png = jpeg.with_suffix(".png")
    jpeg_image.save(jpeg, exif=exif, quality=100, dpi=dpi)
    run(jpeg, "-o", png)
    with Image.open(jpeg) as source, Image.open(png) as output:
        expected = ImageOps.exif_transpose(source)
        assert np.array_equal(np.array(output), np.array(expected) > 127)
        assert np.allclose(output.info["dpi"], dpi[::-1], atol=0.1)


def test_density(run, directory):
    image = Image.new("L", (128, 80), 255)
    image.paste(0, (8, 24, 40, 48))

    def export(source, expected_dpi, *options, suffix="", expected_size=None):
        target = directory / (source.stem + suffix + "-density.png")
        run(source, "-o", target, *options)
        with Image.open(target) as output:
            assert np.allclose(output.info["dpi"], expected_dpi, atol=0.1), (
                source, output.info["dpi"], expected_dpi
            )
            if expected_size:
                assert output.size == expected_size, (source, output.size)

    # Cover both byte orders, physical units, orientation, and conflicting JFIF.
    for endian, unit, resolutions, expected in (
        ("<", 2, (600, 400), (400, 600)),
        (">", 3, (100, 200), (508, 254)),
    ):
        exif = Image.Exif()
        exif.endian = endian
        exif[274] = 6
        exif[282], exif[283] = map(TiffImagePlugin.IFDRational, resolutions)
        exif[296] = unit
        jpeg = directory / f"exif-{unit}.jpg"
        jfif = {} if unit == 2 else {"dpi": (200, 300)}
        image.save(jpeg, exif=exif, quality=100, **jfif)
        export(jpeg, expected, expected_size=(80, 128))
        export(jpeg, (240, 240), "--dpi", "240", suffix="-override", expected_size=(80, 128))

    exif = Image.Exif()
    exif[282] = TiffImagePlugin.IFDRational(600, 1)
    exif[296] = 2
    partial = directory / "partial-exif.jpg"
    image.save(partial, exif=exif, dpi=(150, 200))
    export(partial, (150, 200))

    exif[283] = TiffImagePlugin.IFDRational(400, 1)
    png = directory / "exif-in-png.png"
    image.save(png, exif=exif)
    export(png, (600, 400))
    image.save(png, exif=exif, dpi=(240, 300))
    export(png, (240, 300), suffix="-phys")

    bmp = directory / "bitmap.bmp"
    image.save(bmp, dpi=(150, 200))
    export(bmp, (150, 200))
    image.save(bmp, dpi=(0, 0))
    export(bmp, (300, 300), suffix="-unspecified")


def test_document_order(run, directory):
    expected = []
    inputs = []
    for doc in range(2):
        pages = []
        for i in range(2):
            pixels = np.ones((29, 47), dtype=bool)
            pixels[1:12, 1:4 + (doc * 2 + i) * 5] = False
            pages.append(Image.fromarray(pixels))
            expected.append(pixels)
        # Match TIFF by signature even when its filename has another suffix.
        source = directory / f"document-{doc}.{('tif', 'bin')[doc]}"
        pages[0].save(source, format="TIFF", save_all=True, append_images=pages[1:],
                      compression="tiff_lzw", dpi=(300, 300))
        inputs.append(source)

    out = directory / "document.png"
    run(*inputs, "-o", out)
    assert len(list(directory.glob("document_p*.png"))) == len(expected)
    for i, pixels in enumerate(expected, start=1):
        with Image.open(out.with_stem(f"{out.stem}_p{i:03d}")) as im:
            assert np.array_equal(np.array(im), pixels), i


def test_paper_cleanup(run, directory):
    pixels = np.full((1315, 280), 255, dtype=np.uint8)
    y, x = np.ogrid[-20:21, -69:71]
    streaks = np.zeros_like(pixels, dtype=bool)
    for i, (center, darkness) in enumerate(zip((120, 465, 810, 1155),
                                               (95, 110, 126, 147), strict=True)):
        region = np.s_[center - 20:center + 21, :140]
        patch = 255 - darkness * np.exp(-0.5 * ((y / 5.3) ** 2 + ((x - i) / 31) ** 2))
        pixels[region] = np.rint(patch).astype(np.uint8)
        streaks[region] = True
    # Similar-sized punctuation and an isolated dot have no roller evidence.
    pixels[221:224, 210:213] = 100
    pixels[221:224, 225:228] = 110
    pixels[214:229, 215:219] = 42

    scan = directory / "paper.png"
    plain = directory / "paper-plain.png"
    cleaned = directory / "paper-cleaned.png"
    Image.fromarray(pixels).save(scan, dpi=(300, 300))
    run(scan, "-o", plain)
    run(scan, "-o", cleaned, "--clean-paper")
    with Image.open(plain) as a, Image.open(cleaned) as b:
        before, after = np.array(a), np.array(b)
    assert np.any(~before & after & streaks), "Repeating marks were retained"
    assert np.array_equal(before[~streaks], after[~streaks]), "Content outside the marks changed"
    assert not np.any(before & ~after), "Cleanup added black pixels"


def main():
    executable = Path(sys.argv[1]).resolve()
    library = ctypes.CDLL(str(Path(sys.argv[2]).resolve()))

    def run(*args):
        subprocess.run([executable, *args], check=True)

    y, x = np.indices((513, 319))
    source = (58 + ((7 * x + 3 * y) % 521) * 147 // 521).astype(np.uint8)
    test_percentiles(library)
    test_worker_budgets(library, source)
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        test_batch(run, directory, source)
        test_print_screen(run, directory)
        test_orientation(run, directory)
        test_density(run, directory)
        test_document_order(run, directory)
        test_paper_cleanup(run, directory)
    print("Page rendering, tone percentiles, orientation, DPI, TIFF order and paper cleanup regressions passed")


if __name__ == "__main__":
    main()
