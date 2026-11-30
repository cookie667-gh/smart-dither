import ctypes
import os
import sys
import numpy as np

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, ROOT)
import smartdither_c

def load_core_dll():
    if os.name == "nt":
        cands = [
            os.path.join(ROOT, "build", "Release", "smartdither_core.dll"),
            os.path.join(ROOT, "build", "smartdither_core.dll"),
        ]
        loader = ctypes.CDLL
    else:
        cands = [os.path.join(ROOT, "build", "libsmartdither_core.so")]
        loader = ctypes.CDLL
    for p in cands:
        if os.path.isfile(p):
            return loader(p), p
    raise FileNotFoundError(f"smartdither_core library not found in {cands}")

def main():
    lib, path = load_core_dll()
    print("Loaded C++20 Core:", path)

    lib.sd_build_rlsa_mask.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
        ctypes.c_float, ctypes.c_int, ctypes.c_int
    ]
    lib.sd_build_rlsa_mask.restype = ctypes.c_int

    lib.sd_process_pipeline.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float,
        ctypes.c_int, ctypes.c_int, ctypes.c_int
    ]
    lib.sd_process_pipeline.restype = ctypes.c_int

    h, w = 512, 512
    img = np.tile(np.linspace(15, 245, w, dtype=np.uint8), (h, 1))
    img[40:140, 40:260] = 248
    img[60:115, 60:240:6] = 12
    img = np.ascontiguousarray(img)

    tm_h, tm_w = (h + 1) // 2, (w + 1) // 2
    tm_old = np.empty((tm_h, tm_w), dtype=np.uint8)
    tm_new = np.empty((tm_h, tm_w), dtype=np.uint8)

    smartdither_c.build_rlsa_mask(img, tm_old, w, h, 1.0, 1, 4)
    rc = lib.sd_build_rlsa_mask(img.ctypes.data, tm_new.ctypes.data, w, h, 1.0, 1, 4)
    assert rc == 0
    assert np.array_equal(tm_old, tm_new), "RLSA mask mismatch!"

    row_bytes = (w + 7) // 8
    for mode, hq, clean in [(4, 0, 0), (4, 1, 1), (0, 0, 0), (5, 0, 0)]:
        out_old = np.empty((h, row_bytes), dtype=np.uint8)
        out_new = np.empty((h, row_bytes), dtype=np.uint8)
        smartdither_c.process_pipeline(img, tm_old, out_old, w, h, tm_w, tm_h, mode, 1.0, 0.0, 1.0, 1.0, 0.6, clean, hq, 4)
        rc = lib.sd_process_pipeline(img.ctypes.data, tm_new.ctypes.data, out_new.ctypes.data, w, h, tm_w, tm_h, mode, 1.0, 0.0, 1.0, 1.0, 0.6, clean, hq, 4)
        assert rc == 0
        assert np.array_equal(out_old, out_new), f"Pipeline mismatch for mode={mode}, hq={hq}, clean={clean}"

    print("0-BIT-DIFF PASSED: C++20 Core (std::thread, /MT) == smartdither_c.pyd!")

if __name__ == "__main__":
    main()
