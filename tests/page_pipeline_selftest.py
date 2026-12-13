"""Regression cases for reproducible rendering and scan import."""

import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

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


def test_folder_rerun(run, directory, source):
    folder = directory / "rerun"
    folder.mkdir()
    scan = folder / "scan.png"
    Image.fromarray(source).save(scan, dpi=(300, 300))
    # A legitimate 1-bit input may have the same suffix as an automatic export.
    binary = folder / "scan_sa.png"
    Image.fromarray(source < 96).save(binary, dpi=(300, 300))

    summary = run(folder)
    first = scan.with_stem("scan_sa_01")
    binary_out = binary.with_stem("scan_sa_sa")
    size = (first.stat().st_size + binary_out.stat().st_size) / 1024
    assert "Fertig in " in summary
    assert "[structure_aware] Gespeichert:" in summary
    assert "[1-Bit-FastPath | structure_aware] Gespeichert:" in summary
    assert f"2 Seiten neu geschrieben ({size:.2f} KiB) | 0 Seiten wiederverwendet" in summary
    assert "Profil" not in summary
    with Image.open(binary) as original, Image.open(binary_out) as output:
        assert np.array_equal(np.array(original), np.array(output))
    snapshot = {p.name: p.read_bytes() for p in folder.iterdir()}
    summary = run(folder)
    assert "0 Seiten neu geschrieben (0.00 KiB) | 2 Seiten wiederverwendet" in summary
    assert "Ordnersuche: 2 eigene PNG-Ausgaben" in summary
    assert "Wiederverwendet:" not in summary
    assert {p.name: p.read_bytes() for p in folder.iterdir()} == snapshot

    # An explicit export keeps both source pages and excludes the derived PNGs.
    collection = directory / "collection.png"
    run(folder, "-o", collection)
    assert sorted(p.name for p in directory.glob("collection_p*.png")) == [
        "collection_p001.png", "collection_p002.png",
    ]

    # Changed settings produce a fresh result, and the next identical run reuses it.
    run(folder, "--hq")
    updated = {p.name: p.read_bytes() for p in folder.iterdir()}
    assert len(updated) == len(snapshot) + 2
    run(folder, "--hq")
    assert {p.name: p.read_bytes() for p in folder.iterdir()} == updated
    Image.fromarray(source[:120]).save(scan, dpi=(300, 300))
    run(folder, "--hq")
    assert len(list(folder.iterdir())) == len(updated) + 1

    # The folder filter is bypassed for an explicitly selected derived image.
    explicit = directory / "reexport.png"
    profile = run(first, "-o", explicit, "--profile", "--clean-paper")
    assert f"Profil: {first}" in profile
    assert "Papierbereinigung uebersprungen: 1-Bit-Schnellpfad" in profile
    with Image.open(first) as original, Image.open(explicit) as output:
        assert np.array_equal(np.array(original), np.array(output))


def test_folder_resume(run, directory):
    folder = directory / "resume"
    folder.mkdir()
    tiff = folder / "pages.tif"
    pages = [Image.new("L", (81, 51), v) for v in (127, 141, 168)]
    pages[0].save(tiff, save_all=True, append_images=pages[1:], compression="tiff_lzw")
    run(folder)
    outputs = sorted(folder.glob("*.png"))
    assert [p.name for p in outputs] == ["pages_p001_sa.png", "pages_p002_sa.png", "pages_p003_sa.png"]
    snapshot = {p.name: p.read_bytes() for p in outputs}
    outputs[1].unlink()
    profile = run(folder, "--profile")
    size = outputs[1].stat().st_size / 1024
    assert f"1 Seite neu geschrieben ({size:.2f} KiB) | 2 Seiten wiederverwendet" in profile
    assert f"Wiederverwendet: {tiff} | TIFF-Seite 1 | passende Ausgabe bereits vorhanden" in profile
    assert f"Wiederverwendet: {tiff} | TIFF-Seite 3 | passende Ausgabe bereits vorhanden" in profile
    assert f"Als Eingabe uebersprungen: {outputs[0]} | eigene PNG-Ausgabe" in profile
    assert f"Profil TIFF: {tiff} | Lesen/Seitenverzeichnis" in profile
    assert f"Profil: {tiff} | TIFF-Seite 2 von 3" in profile
    for stage in ("Laden/Dekodieren", "Entzerren", "Skalierung/Layout", "Binaerpruefung",
                  "Tonwerte", "RLSA", "Dithering", "Kodieren/Schreiben"):
        assert f"{stage} " in profile
    assert {p.name: p.read_bytes() for p in folder.glob("*.png")} == snapshot
    profile = run(folder, "--profile")
    assert "0 Seiten neu geschrieben (0.00 KiB) | 3 Seiten wiederverwendet" in profile
    assert f"Wiederverwendet: {tiff} | 3 Seiten | passende Ausgabe bereits vorhanden" in profile
    assert {p.name: p.read_bytes() for p in folder.glob("*.png")} == snapshot


def update_png_text(path, updates):
    data = path.read_bytes()
    chunks = [data[:8]]
    offset = 8
    while offset < len(data):
        end = offset + 12 + int.from_bytes(data[offset:offset + 4], "big")
        chunk_type = data[offset + 4:offset + 8]
        key, _, _ = data[offset + 8:end - 4].partition(b"\0")
        if chunk_type == b"tEXt" and key in updates:
            value = updates[key]
            if value is not None:
                payload = key + b"\0" + value
                body = chunk_type + payload
                chunks.append(len(payload).to_bytes(4, "big") + body +
                              zlib.crc32(body).to_bytes(4, "big"))
        else:
            chunks.append(data[offset:end])
        offset = end
    path.write_bytes(b"".join(chunks))


def test_folder_release_and_interruption(executable, run, directory, source):
    folder = directory / "release-rerun"
    folder.mkdir()
    scan = folder / "scan.png"
    Image.fromarray(source).save(scan, dpi=(300, 300))
    run(folder)
    first = scan.with_stem("scan_sa")
    reported = subprocess.check_output([executable, "--version"], text=True).split()[1]
    with Image.open(first) as output:
        assert output.info["Software"] == f"smart-dither {reported}"
        key = output.info["smart-dither"]

    # A release-label change with matching rendering settings still reuses the output.
    update_png_text(first, {b"Software": b"smart-dither 0.0.0"})
    original_release = first.read_bytes()
    run(folder)
    assert sorted(p.name for p in folder.glob("*.png")) == ["scan.png", "scan_sa.png"]
    assert first.read_bytes() == original_release

    # An incompatible renderer forces a new export alongside the original.
    incompatible = b"0:" + key.split(":", 1)[1].encode("ascii")
    update_png_text(first, {b"smart-dither": incompatible})
    original_renderer = first.read_bytes()
    run(folder)
    second = scan.with_stem("scan_sa_01")
    with Image.open(second) as output:
        assert output.info["smart-dither"] == key
        assert output.info["Software"] == f"smart-dither {reported}"
    assert first.read_bytes() == original_renderer

    # Preserve the marker but remove IEND. The incomplete output is skipped
    # as a source and doesn't count as a finished page.
    truncated = second.read_bytes()[:-12]
    second.write_bytes(truncated)
    profile = run(folder, "--profile")
    assert f"Als Eingabe uebersprungen: {second} | unvollstaendige eigene PNG-Ausgabe" in profile
    assert "0 Seiten wiederverwendet" in profile
    third = scan.with_stem("scan_sa_02")
    with Image.open(third) as output:
        assert output.info["smart-dither"] == key
        output.load()
    assert first.read_bytes() == original_renderer
    assert second.read_bytes() == truncated
    run(folder)
    assert len(list(folder.glob("*.png"))) == 4


def test_legacy_folder_output(run, directory, source):
    folder = directory / "legacy"
    folder.mkdir()
    scan = folder / "legacy.png"
    Image.fromarray(source).save(scan, dpi=(300, 300))
    run(scan)
    old = folder / "legacy_sa.png"
    update_png_text(old, {b"Software": None, b"smart-dither": None})
    profile = run(folder, "--profile")
    assert f"Als Eingabe uebersprungen: {old} | aeltere Smart-Dither-Ausgabe" in profile
    assert sorted(p.name for p in folder.glob("*.png")) == [
        "legacy.png", "legacy_sa.png", "legacy_sa_01.png",
    ]
    run(folder)
    assert len(list(folder.glob("*.png"))) == 3


def test_missing_inputs(executable, directory):
    scan = directory / "present.png"
    Image.new("L", (40, 40), 128).save(scan)
    for i, missing in enumerate(("missing.png", "missing?.png", "missing-folder/*.png")):
        target = directory / f"should-not-exist-{i}.png"
        result = subprocess.run([executable, scan, directory / missing, "-o", target],
                                capture_output=True)
        assert result.returncode != 0
        assert missing.encode() in result.stderr.replace(b"\\", b"/")
        assert not list(directory.glob(f"{target.stem}*.png"))


def test_a4_density(run, directory):
    bmp = directory / "a4-density.bmp"
    image = Image.new("L", (90, 120), 255)
    for mode, dpi, options, size, expected in (
        ("anisotropic", (96, 300), (), (794, 3508), (96, 300)),
        ("placeholder", (96, 96), (), (2480, 3508), (300, 300)),
        ("override", (96, 96), ("--dpi", "96"), (794, 1123), (96, 96)),
    ):
        image.save(bmp, dpi=dpi)
        target = directory / f"a4-{mode}.png"
        run(bmp, "-o", target, "--fit-a4", *options)
        with Image.open(target) as output:
            assert output.size == size, (mode, output.size)
            assert np.allclose(output.info["dpi"], expected, atol=0.1)


def main():
    executable = Path(sys.argv[1]).resolve()
    library = ctypes.CDLL(str(Path(sys.argv[2]).resolve()))

    def run(*args):
        return subprocess.check_output([executable, *args], text=True)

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
        test_folder_rerun(run, directory, source)
        test_folder_resume(run, directory)
        test_folder_release_and_interruption(executable, run, directory, source)
        test_legacy_folder_output(run, directory, source)
        test_missing_inputs(executable, directory)
        test_a4_density(run, directory)
    print("Page rendering, tone percentiles, metadata, input validation and folder regressions passed")


if __name__ == "__main__":
    main()
