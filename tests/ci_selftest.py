import os
import sys
import tempfile
import numpy as np
from PIL import Image

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
import smart_dither as sd
import smartdither_c

def main():
    assert hasattr(smartdither_c, "build_rlsa_mask"), "build_rlsa_mask missing"
    assert hasattr(smartdither_c, "process_pipeline"), "process_pipeline missing"

    with tempfile.TemporaryDirectory() as tmp:
        # 1) Grayscale gradient + dark text block (--sa, --hq, --clean-edges, --fit-a4)
        gray = np.tile(np.linspace(20, 240, 256, dtype=np.uint8), (256, 1))
        gray[30:90, 30:180] = 245
        gray[45:75, 45:160:6] = 15
        p_gray = os.path.join(tmp, "gray.png")
        Image.fromarray(gray, mode="L").save(p_gray, dpi=(300, 300))

        for label, kw in [
            ("sa", dict(method="structure_aware")),
            ("hq", dict(method="structure_aware", hq_dbs=True, clean_edges=True)),
            ("a4", dict(method="structure_aware", fit_a4=True)),
        ]:
            packed, w, h, dpi, backend, _, _ = sd.dither_image_to_packed(p_gray, **kw)
            assert "C-Pipeline" in backend, f"Expected C-Pipeline for {label}, got {backend}"
            assert packed.shape == (h, (w + 7) // 8), f"Bad packed shape for {label}"

        # 2) 1-Bit Fast-Path (0-bit diff guarantee)
        bin_img = np.where((np.indices((128, 128)).sum(axis=0) % 2) == 0, 0, 255).astype(np.uint8)
        p_bin = os.path.join(tmp, "bin.png")
        Image.fromarray(bin_img, mode="L").save(p_bin, dpi=(300, 300))
        packed, w, h, _, backend, _, _ = sd.dither_image_to_packed(p_bin, method="structure_aware")
        assert backend == "1-Bit-FastPath", f"Expected 1-Bit-FastPath, got {backend}"
        unpacked = np.unpackbits(packed, axis=1, bitorder="big")[:, :w] * 255
        assert np.array_equal(unpacked, bin_img), "1-Bit-FastPath mismatch!"

    print("CI SELF-TEST PASSED (C-Kern + --sa + --hq + --fit-a4 + 1-Bit-FastPath 0-bit diff)")

if __name__ == "__main__":
    main()
