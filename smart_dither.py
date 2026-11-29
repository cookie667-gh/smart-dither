# smart_dither.py
# Version: v7.5.0
# Description: Zero-SciPy-Startup Python Wrapper & Fallback for Smart Dither
#              with Optimized C RLSA, Sign-Aware Laplace Bilateral SF4 (--sa),
#              4x4 Ordered Bayer (--bayer4, for JBIG2 Halftone), Optional Constrained 9x9 DBS (--hq),
#              Direct Single/Multi-Page PDF Export (.pdf, no Ghostscript) & LossySafe (--lossy-safe)
#              via jbig2_wic.dll / libjbig2.so (jbig2-tools v3.1.0 C-API), PNG Level 5 & Profiling.

import sys
import os
import glob
import argparse
import time
import shutil
import subprocess
import tempfile
import traceback
import ctypes
import threading
import numpy as np
from PIL import Image

C_VERSION_TAG = "v7.4"
try:
    import smartdither_c
    _doc = getattr(smartdither_c.process_pipeline, "__doc__", "") or ""
    HAS_C_BACKEND = hasattr(smartdither_c, "process_pipeline") and (C_VERSION_TAG in _doc)
    HAS_C_RLSA = hasattr(smartdither_c, "build_rlsa_mask") and HAS_C_BACKEND
    OLD_C_BACKEND = hasattr(smartdither_c, "process_pipeline") and not HAS_C_BACKEND
except ImportError:
    HAS_C_BACKEND = False
    HAS_C_RLSA = False
    OLD_C_BACKEND = False

KNOWN_SUFFIXES = (
    "_fs", "_burkes", "_ostromoukhov", "_zhou_fang", "_structure_aware",
    "_sa", "_bayer4", "_hq", "_600dpi",
)
VALID_EXTENSIONS = (".png", ".jpg", ".jpeg", ".tif", ".tiff", ".bmp", ".webp")
METHOD_IDS = {
    "fs": 0,
    "burkes": 1,
    "ostromoukhov": 2,
    "zhou_fang": 3,
    "structure_aware": 4,
    "bayer4": 5,
}
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

# jbig2-tools v3.1.0 C-API Flags (include/jbig2_c_api.h)
JBIG2_PROFILE_BALANCED   = 0
JBIG2_FLAG_AT_TUNING     = 1
JBIG2_FLAG_SYMBOL        = 2
JBIG2_FLAG_LOSSY_SAFE    = 4
JBIG2_PROFILE_LOSSY_SAFE = 6
JBIG2_FLAG_HALFTONE      = 8
JBIG2_FLAG_FAST          = 16


class Jbig2PageInput(ctypes.Structure):
    _fields_ = [
        ("pixels", ctypes.c_void_p),
        ("width",  ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("stride", ctypes.c_uint32),
        ("dpi_x",  ctypes.c_double),
        ("dpi_y",  ctypes.c_double),
    ]


class Jbig2PdfOutput(ctypes.Structure):
    _fields_ = [
        ("globals_buf",  ctypes.c_void_p),
        ("globals_size", ctypes.c_size_t),
        ("page_count",   ctypes.c_uint32),
        ("page_bufs",    ctypes.POINTER(ctypes.c_void_p)),
        ("page_sizes",   ctypes.POINTER(ctypes.c_size_t)),
    ]


# Einmalig gecachte jbig2_wic.dll / libjbig2.so (thread-safe fuer --parallel)
_JBIG2_DLL_LOCK = threading.Lock()
_JBIG2_DLL_LOADED = False
_JBIG2_DLL = None
_JBIG2_DLL_PATH = None

# Lazy-initialisierte Python-Fallback-LUTs (nur bei -p noetig)
_PY_LUTS = None


def _get_py_luts():
    global _PY_LUTS
    if _PY_LUTS is not None:
        return _PY_LUTS

    ostro_levels = (0, 32, 64, 96, 128, 160, 192, 224, 255)
    ostro_w = (
        (13.0, 0.0, 5.0), (13.0, 1.0, 5.0), (11.0, 2.0, 5.0),
        (7.0, 3.0, 5.0),  (7.0, 4.0, 5.0),  (7.0, 3.0, 5.0),
        (11.0, 2.0, 5.0), (13.0, 1.0, 5.0), (13.0, 0.0, 5.0),
    )
    ostro_lut = np.zeros((256, 3), dtype=np.float32)
    zhou_lut = np.zeros((256, 3), dtype=np.float32)

    for v in range(256):
        idx = 0
        for i in range(8):
            if ostro_levels[i] <= v <= ostro_levels[i + 1]:
                idx = i
                break
        t = (v - ostro_levels[idx]) / float(ostro_levels[idx + 1] - ostro_levels[idx])
        w0 = (1.0 - t) * ostro_w[idx][0] + t * ostro_w[idx + 1][0]
        w1 = (1.0 - t) * ostro_w[idx][1] + t * ostro_w[idx + 1][1]
        w2 = (1.0 - t) * ostro_w[idx][2] + t * ostro_w[idx + 1][2]
        s = w0 + w1 + w2
        if s < 1e-5:
            s = 1.0
        ostro_lut[v, 0] = w0 / s
        ostro_lut[v, 1] = w1 / s
        ostro_lut[v, 2] = w2 / s

        b = v / 255.0
        zw0 = 7.0 - 1.5 * b
        zw1 = 3.0 + 1.5 * b
        zw2 = 5.0
        zs = zw0 + zw1 + zw2
        zhou_lut[v, 0] = zw0 / zs
        zhou_lut[v, 1] = zw1 / zs
        zhou_lut[v, 2] = zw2 / zs

    sign_pos = [max(1e-4, float(np.exp(-abs(d) / (255.0 * 0.30)) * (1.0 + 0.30 * (d / 255.0)))) for d in range(-255, 256)]
    sign_neg = [max(1e-4, float(np.exp(-abs(d) / (255.0 * 0.30)) * (1.0 - 0.30 * (d / 255.0)))) for d in range(-255, 256)]
    _PY_LUTS = (ostro_lut, zhou_lut, sign_pos, sign_neg)
    return _PY_LUTS


def _get_jbig2_dll():
    """Laedt jbig2_wic.dll (Windows) bzw. libjbig2.so (Linux) genau einmal."""
    global _JBIG2_DLL_LOADED, _JBIG2_DLL, _JBIG2_DLL_PATH
    if _JBIG2_DLL_LOADED:
        return _JBIG2_DLL, _JBIG2_DLL_PATH

    with _JBIG2_DLL_LOCK:
        if _JBIG2_DLL_LOADED:
            return _JBIG2_DLL, _JBIG2_DLL_PATH

        env_dll = os.environ.get("JBIG2_DLL_PATH", "").strip()
        if os.name == "nt":
            candidates = [
                r"C:\Program Files\JBIG2-WIC\jbig2_wic.dll",
                os.path.join(SCRIPT_DIR, "jbig2_wic.dll"),
            ]
            loader = ctypes.WinDLL
        else:
            candidates = [
                os.path.join(SCRIPT_DIR, "libjbig2.so"),
                "/usr/local/lib/libjbig2.so",
                "/usr/lib/libjbig2.so",
            ]
            loader = ctypes.CDLL
        if env_dll:
            candidates.insert(0, env_dll)

        for cand in candidates:
            if os.path.isfile(cand):
                try:
                    dll = loader(cand)
                    dll.jbig2_encode_1bpp.argtypes = [
                        ctypes.c_void_p,
                        ctypes.c_uint32,
                        ctypes.c_uint32,
                        ctypes.c_uint32,
                        ctypes.c_double,
                        ctypes.c_double,
                        ctypes.c_int,
                        ctypes.POINTER(ctypes.c_void_p),
                        ctypes.POINTER(ctypes.c_size_t),
                    ]
                    dll.jbig2_encode_1bpp.restype = ctypes.c_int

                    dll.jbig2_free_buffer.argtypes = [ctypes.c_void_p]
                    dll.jbig2_free_buffer.restype = None

                    if hasattr(dll, "jbig2_encode_multipage_1bpp"):
                        dll.jbig2_encode_multipage_1bpp.argtypes = [
                            ctypes.POINTER(Jbig2PageInput),
                            ctypes.c_uint32,
                            ctypes.c_int,
                            ctypes.POINTER(ctypes.c_void_p),
                            ctypes.POINTER(ctypes.c_size_t),
                        ]
                        dll.jbig2_encode_multipage_1bpp.restype = ctypes.c_int

                    if hasattr(dll, "jbig2_encode_pdf_1bpp") and hasattr(dll, "jbig2_free_pdf_output"):
                        dll.jbig2_encode_pdf_1bpp.argtypes = [
                            ctypes.POINTER(Jbig2PageInput),
                            ctypes.c_uint32,
                            ctypes.c_int,
                            ctypes.POINTER(Jbig2PdfOutput),
                        ]
                        dll.jbig2_encode_pdf_1bpp.restype = ctypes.c_int

                        dll.jbig2_free_pdf_output.argtypes = [ctypes.POINTER(Jbig2PdfOutput)]
                        dll.jbig2_free_pdf_output.restype = None

                    _JBIG2_DLL = dll
                    _JBIG2_DLL_PATH = cand
                    break
                except (OSError, AttributeError):
                    continue

        _JBIG2_DLL_LOADED = True
        return _JBIG2_DLL, _JBIG2_DLL_PATH


def _as_zero_copy_ptr(buf):
    """Liefert (c_void_p, keepalive_ref) ohne unnoetige Datenkopie fuer ndarray/bytearray/bytes/memoryview."""
    if isinstance(buf, np.ndarray):
        arr = np.ascontiguousarray(buf, dtype=np.uint8)
        return ctypes.c_void_p(arr.ctypes.data), arr
    if isinstance(buf, bytearray):
        c_arr = (ctypes.c_uint8 * len(buf)).from_buffer(buf)
        return ctypes.cast(c_arr, ctypes.c_void_p), c_arr
    if isinstance(buf, memoryview):
        if not buf.readonly:
            c_arr = (ctypes.c_uint8 * buf.nbytes).from_buffer(buf)
            return ctypes.cast(c_arr, ctypes.c_void_p), c_arr
        raw = buf.tobytes()
        return ctypes.cast(ctypes.c_char_p(raw), ctypes.c_void_p), raw
    if isinstance(buf, bytes):
        return ctypes.cast(ctypes.c_char_p(buf), ctypes.c_void_p), buf
    raw = bytes(buf)
    return ctypes.cast(ctypes.c_char_p(raw), ctypes.c_void_p), raw


def _find_tool(name):
    candidates = [name, f"{name}.exe"] if os.name == "nt" and not name.lower().endswith(".exe") else [name]
    for cand in candidates:
        local_path = os.path.join(SCRIPT_DIR, cand)
        if os.path.isfile(local_path):
            return local_path
    return shutil.which(name)


def _next_available_path(path):
    if not os.path.exists(path):
        return path
    base, ext = os.path.splitext(path)
    idx = 1
    while True:
        cand = f"{base}_{idx:02d}{ext}"
        if not os.path.exists(cand):
            return cand
        idx += 1


def sanitize_path(p):
    if not p:
        return p
    cleaned = p.strip().strip('"').strip("'")
    return "".join(c for c in cleaned if ord(c) >= 32)


def fast_percentiles_u8(img_u8, p1=1.5, p2=97.5, p3=99.5):
    sample = img_u8[::4, ::4].ravel()
    hist = np.bincount(sample, minlength=256)
    cdf = np.cumsum(hist)
    total = int(cdf[-1])
    if total == 0:
        return 0.0, 1.0, 1.0
    v1 = float(np.searchsorted(cdf, total * (p1 / 100.0))) / 255.0
    v2 = float(np.searchsorted(cdf, total * (p2 / 100.0))) / 255.0
    v3 = float(np.searchsorted(cdf, total * (p3 / 100.0))) / 255.0
    return v1, v2, v3


def build_rlsa_text_mask_half_py(img_u8, p_white_inv, scale_factor=1):
    from scipy.ndimage import (
        label,
        find_objects,
        binary_dilation,
        binary_erosion,
        gaussian_filter,
    )

    def _sep_dil(mask, size):
        h_dil = binary_dilation(mask, structure=np.ones((1, size), dtype=bool))
        return binary_dilation(h_dil, structure=np.ones((size, 1), dtype=bool))

    def _sep_ero(mask, size):
        h_ero = binary_erosion(mask, structure=np.ones((1, size), dtype=bool))
        return binary_erosion(h_ero, structure=np.ones((size, 1), dtype=bool))

    def _seeded(seed_mask, domain_mask):
        labeled, num_comp = label(domain_mask)
        if num_comp == 0:
            return np.zeros(domain_mask.shape, dtype=bool)
        has_seed = np.zeros(num_comp + 1, dtype=bool)
        has_seed[labeled[seed_mask]] = True
        has_seed[0] = False
        return has_seed[labeled]

    s = scale_factor
    img_h = (img_u8[::2, ::2].astype(np.float32) * (p_white_inv / 255.0)).clip(0.0, 1.0)
    hh, hw = img_h.shape

    img_q = img_h[::2, ::2]
    mid_q = (img_q > 0.19) & (img_q < 0.86)
    ht_cores = _sep_ero(mid_q, 3 * s)
    ht_regions = _seeded(ht_cores, (img_q > 0.04) & (img_q < 0.94))
    ht_zones_q = _sep_dil(ht_regions, 4 * s)
    ht_context_h = np.repeat(np.repeat(ht_zones_q, 2, axis=0), 2, axis=1)[:hh, :hw]

    local_bg_h = gaussian_filter(img_h, sigma=2.5 * s)
    dark_stroke_core = (
        (img_h < 0.18)
        & ((local_bg_h - img_h) > 0.10)
        & (local_bg_h > 0.35)
        & (~ht_context_h)
    )
    stroke_body = (img_h < 0.55) & (~ht_context_h)

    labeled_obj, num_obj = label(stroke_body)
    if num_obj == 0:
        return np.zeros((hh, hw), dtype=np.uint8)

    has_core = np.zeros(num_obj + 1, dtype=bool)
    has_core[labeled_obj[dark_stroke_core]] = True
    has_core[0] = False

    slices_obj = find_objects(labeled_obj)
    areas_obj = np.bincount(labeled_obj.ravel())
    keep_char = np.zeros(num_obj + 1, dtype=bool)
    keep_standalone = np.zeros(num_obj + 1, dtype=bool)

    s2 = s * s
    min_a, max_a = 2 * s2, 3800 * s2
    max_dy, max_dx = 90 * s, 200 * s
    sa_min_a, sa_max_a = 6 * s2, 600 * s2
    sa_min_dy, sa_max_dy = 5 * s, 45 * s
    sa_min_dx, sa_max_dx = 2 * s, 45 * s

    for idx in np.flatnonzero(has_core):
        sl = slices_obj[idx - 1]
        if sl is not None:
            dy = sl[0].stop - sl[0].start
            dx = sl[1].stop - sl[1].start
            area = areas_obj[idx]
            if min_a <= area <= max_a and dy <= max_dy and dx <= max_dx:
                keep_char[idx] = True
                if sa_min_a <= area <= sa_max_a and sa_min_dy <= dy <= sa_max_dy and sa_min_dx <= dx <= sa_max_dx:
                    keep_standalone[idx] = True

    char_h = keep_char[labeled_obj]
    standalone_h = keep_standalone[labeled_obj]

    rlsa_words = binary_dilation(char_h, structure=np.ones((1, 20 * s), dtype=bool))
    rlsa_words = binary_dilation(rlsa_words, structure=np.ones((3 * s, 1), dtype=bool))

    labeled_w, num_w = label(rlsa_words)
    if num_w > 0:
        areas_w = np.bincount(labeled_w.ravel())
        valid_words = areas_w >= (8 * s2)
        valid_words[0] = False
        word_zones_h = valid_words[labeled_w]
    else:
        word_zones_h = np.zeros((hh, hw), dtype=bool)

    validated_h = (char_h & word_zones_h) | standalone_h
    shield_h = _sep_dil(validated_h, 5 * s)
    shield_h[ht_context_h] = False
    return np.ascontiguousarray(shield_h, dtype=np.uint8)


def _process_sign_lap_sf4_py(img_u8, out_arr, width, height, dither_lut):
    _, _, lp, ln = _get_py_luts()
    c_row = [0.0] * (width + 6)
    d_lut = dither_lut.tolist()
    rows = img_u8.tolist()

    for y in range(height):
        row = rows[y]
        row1 = rows[y + 1] if y + 1 < height else row
        n_row = [0.0] * (width + 6)
        out_y = out_arr[y]
        for x in range(width):
            u = row[x]
            old = d_lut[u] + c_row[x + 3]
            nv = 1.0 if old >= 0.5 else 0.0
            err = old - nv
            if 8 <= u <= 245 and 2 <= x < width - 1 and y < height - 1:
                lut = lp if err >= 0.0 else ln
                a_r   = 9.0 * lut[row[x + 1]  - u + 255]
                a_bl2 = 1.0 * lut[row1[x - 2] - u + 255]
                a_bl1 = 1.0 * lut[row1[x - 1] - u + 255]
                a_b   = 5.0 * lut[row1[x]     - u + 255]
                inv_ws = err / (a_r + a_bl2 + a_bl1 + a_b)
                c_row[x + 4] += a_r   * inv_ws
                n_row[x + 1] += a_bl2 * inv_ws
                n_row[x + 2] += a_bl1 * inv_ws
                n_row[x + 3] += a_b   * inv_ws
            else:
                inv_ws = err * 0.0625
                c_row[x + 4] += 9.0 * inv_ws
                n_row[x + 1] += 1.0 * inv_ws
                n_row[x + 2] += 1.0 * inv_ws
                n_row[x + 3] += 5.0 * inv_ws
            out_y[x] = 255 if nv > 0.5 else 0
        c_row = n_row


def _local_clump_cost_py(b, y, x):
    cost = 0
    for yy in range(y - 1, y + 2):
        for xx in range(x - 1, x + 2):
            if b[yy, xx] == 0:
                if b[yy - 1, xx] == 0 and b[yy + 1, xx] == 0:
                    cost += 1
                if b[yy, xx - 1] == 0 and b[yy, xx + 1] == 0:
                    cost += 2
                if b[yy + 1, xx] == 0 and b[yy, xx + 1] == 0 and b[yy + 1, xx + 1] == 0:
                    cost += 3
    return cost


def _run_constrained_dbs_py(img_u8, tm_half, out_arr, dither_lut):
    from scipy.ndimage import convolve
    from scipy.signal import correlate2d

    h, w = out_arr.shape
    tm_h, tm_w = tm_half.shape
    if h <= 16 or w <= 16:
        return
    ref = dither_lut[img_u8]
    b = (out_arr > 0).astype(np.uint8)
    ax = np.arange(-2, 3, dtype=np.float32)
    xx, yy = np.meshgrid(ax, ax)
    G = np.exp(-(xx**2 + yy**2) / (2.0 * 1.1**2))
    G /= np.sum(G)
    C = correlate2d(G, G, mode="full")
    cr = 4
    c00 = float(C[cr, cr])
    c01 = float(C[cr, cr + 1])
    base_dE = 2.0 * (c00 - c01)
    ce = convolve(b.astype(np.float32) - ref, C, mode="reflect")

    for _ in range(2):
        for y in range(5, h - 6):
            yh = min(y >> 1, tm_h - 1)
            for x in range(5, w - 6):
                if tm_half[yh, min(x >> 1, tm_w - 1)]:
                    continue
                r_val = float(ref[y, x])
                if not (0.06 < r_val < 0.94):
                    continue
                v0 = int(b[y, x])
                v1 = int(b[y, x + 1])
                if v0 != v1 and (0.06 < ref[y, x + 1] < 0.94):
                    a0 = float(v1 - v0)
                    if base_dE + 2.0 * a0 * (ce[y, x] - ce[y, x + 1]) < -1e-5:
                        ok = True
                        if 0.35 < r_val < 0.85:
                            cb = _local_clump_cost_py(b, y, x) + _local_clump_cost_py(b, y, x + 1)
                            b[y, x], b[y, x + 1] = v1, v0
                            if _local_clump_cost_py(b, y, x) + _local_clump_cost_py(b, y, x + 1) > cb:
                                b[y, x], b[y, x + 1] = v0, v1
                                ok = False
                        else:
                            b[y, x], b[y, x + 1] = v1, v0
                        if ok:
                            ce[y-cr:y+cr+1, x-cr:x+cr+1]     += a0 * C
                            ce[y-cr:y+cr+1, x+1-cr:x+1+cr+1] -= a0 * C
                            continue
                v2 = int(b[y + 1, x])
                if v0 != v2 and (0.06 < ref[y + 1, x] < 0.94):
                    a0 = float(v2 - v0)
                    if base_dE + 2.0 * a0 * (ce[y, x] - ce[y + 1, x]) < -1e-5:
                        ok = True
                        if 0.35 < r_val < 0.85:
                            cb = _local_clump_cost_py(b, y, x) + _local_clump_cost_py(b, y + 1, x)
                            b[y, x], b[y + 1, x] = v2, v0
                            if _local_clump_cost_py(b, y, x) + _local_clump_cost_py(b, y + 1, x) > cb:
                                b[y, x], b[y + 1, x] = v0, v2
                                ok = False
                        else:
                            b[y, x], b[y + 1, x] = v2, v0
                        if ok:
                            ce[y-cr:y+cr+1, x-cr:x+cr+1]     += a0 * C
                            ce[y+1-cr:y+1+cr+1, x-cr:x+cr+1] -= a0 * C
    out_arr[:] = b * 255


def _apply_layer_b_text_py(img_u8, tm_half, out_arr, p_low_text, inv_span_text, sharpen_val):
    if not np.any(tm_half):
        return

    h, w = img_u8.shape
    tm_h, tm_w = tm_half.shape
    strip_h = 256
    xh_idx = np.minimum(np.arange(w, dtype=np.intp) >> 1, tm_w - 1)

    scale = 65536
    text_A = int(round(12.0 * (1.0 + sharpen_val) * scale))
    text_B = int(round(sharpen_val * scale))
    text_C = int(round(12.0 * 255.0 * (p_low_text + 0.48 / inv_span_text) * scale))

    for ys in range(0, h, strip_h):
        ye = min(ys + strip_h, h)
        yh_slice = np.minimum(np.arange(ys, ye, dtype=np.intp) >> 1, tm_h - 1)
        tm_sub = tm_half[yh_slice]
        if not np.any(tm_sub):
            continue

        y_pad_top = ys - 1 if ys > 0 else 0
        y_pad_bot = ye if ye < h else h - 1

        core_rows = img_u8[ys:ye]
        v_pad = np.vstack((img_u8[y_pad_top : y_pad_top + 1], core_rows, img_u8[y_pad_bot : y_pad_bot + 1]))
        padded = np.pad(v_pad, ((0, 0), (1, 1)), mode="edge").astype(np.int64)

        sum_nb = (
            padded[:-2, :-2] + padded[:-2, 1:-1] + padded[:-2, 2:]
            + padded[1:-1, :-2] + (padded[1:-1, 1:-1] << 2) + padded[1:-1, 2:]
            + padded[2:, :-2] + padded[2:, 1:-1] + padded[2:, 2:]
        )

        lhs = core_rows.astype(np.int64) * text_A - sum_nb * text_B
        text_bin = np.where(lhs >= text_C, np.uint8(255), np.uint8(0))
        tm_full_strip = tm_sub[:, xh_idx] > 0
        out_strip = out_arr[ys:ye]
        out_strip[tm_full_strip] = text_bin[tm_full_strip]


def _clean_text_edges_py(out_arr, tm_half):
    h, w = out_arr.shape
    tm_h, tm_w = tm_half.shape
    if not np.any(tm_half):
        return

    strip_h = 256
    xh_idx = np.minimum(np.arange(w, dtype=np.intp) >> 1, tm_w - 1)
    prev_bottom_row = None

    for ys in range(0, h, strip_h):
        ye = min(ys + strip_h, h)
        yh_slice = np.minimum(np.arange(ys, ye, dtype=np.intp) >> 1, tm_h - 1)
        tm_sub = tm_half[yh_slice]

        top_row = out_arr[0:1].copy() if ys == 0 else prev_bottom_row
        bot_idx = ye if ye < h else h - 1
        bot_row = out_arr[bot_idx : bot_idx + 1].copy()
        prev_bottom_row = out_arr[ye - 1 : ye].copy()

        if not np.any(tm_sub):
            continue

        core = out_arr[ys:ye]
        v_pad = np.vstack((top_row, core, bot_row))
        padded_black = np.pad((v_pad == 0).astype(np.int32), ((0, 0), (1, 1)), mode="edge")
        nb8 = (
            padded_black[:-2, :-2] + padded_black[:-2, 1:-1] + padded_black[:-2, 2:]
            + padded_black[1:-1, :-2]                        + padded_black[1:-1, 2:]
            + padded_black[2:, :-2] + padded_black[2:, 1:-1] + padded_black[2:, 2:]
        )
        is_black = padded_black[1:-1, 1:-1] == 1
        tm_full = tm_sub[:, xh_idx] > 0
        core[tm_full & is_black & (nb8 == 0)] = 255
        core[tm_full & (~is_black) & (nb8 == 8)] = 0


def process_pipeline_py(
    img_u8, tm_half, out_arr,
    width, height, tm_w, tm_h, mode,
    p_white_inv, p_low_text, inv_span_text, gamma_val, sharpen_val, hq_dbs=False
):
    h, w = height, width
    lut_idx = np.arange(256, dtype=np.float32)
    dither_lut = np.minimum(lut_idx * np.float32(p_white_inv / 255.0), np.float32(1.0))
    if gamma_val != 1.0:
        mask_g = (dither_lut > 0.0) & (dither_lut < 1.0)
        dither_lut[mask_g] = np.power(dither_lut[mask_g], np.float32(gamma_val))
    lut_idx_map = np.clip(np.floor(dither_lut * 255.0 + 0.5), 0, 255).astype(np.uint8)

    if mode == 5:
        bayer4 = (np.array([
            [ 0,  8,  2, 10],
            [12,  4, 14,  6],
            [ 3, 11,  1,  9],
            [15,  7, 13,  5],
        ], dtype=np.float32) + 0.5) / 16.0
        tiled = np.tile(bayer4, ((h + 3) // 4, (w + 3) // 4))[:h, :w]
        out_arr[:] = np.where(dither_lut[img_u8] >= tiled, np.uint8(255), np.uint8(0))
        _apply_layer_b_text_py(img_u8, tm_half, out_arr, p_low_text, inv_span_text, sharpen_val)
        return

    ostro_lut, zhou_lut, _, _ = _get_py_luts()
    if mode == 4:
        _process_sign_lap_sf4_py(img_u8, out_arr, w, h, dither_lut)
        _apply_layer_b_text_py(img_u8, tm_half, out_arr, p_low_text, inv_span_text, sharpen_val)
        if hq_dbs:
            _run_constrained_dbs_py(img_u8, tm_half, out_arr, dither_lut)
        return

    one = np.float32(1.0)
    zero = np.float32(0.0)
    half = np.float32(0.5)
    img_flat = img_u8.ravel()
    out_flat = out_arr.ravel()

    if mode == 1:
        stride = w - 3
        e0 = np.zeros(h, dtype=np.float32)
        e1 = np.zeros(h, dtype=np.float32)
        e2 = np.zeros(h, dtype=np.float32)
        e3 = np.zeros(h, dtype=np.float32)
        e4 = np.zeros(h, dtype=np.float32)
        e5 = np.zeros(h, dtype=np.float32)
        w8, w4, w2 = np.float32(8.0 / 32.0), np.float32(4.0 / 32.0), np.float32(2.0 / 32.0)

        for t in range(w + 3 * (h - 1)):
            y0 = max(0, (t - w + 3) // 3)
            y1 = min(h - 1, t // 3)
            if y0 <= y1:
                n = y1 - y0 + 1
                start_idx = t + y0 * stride
                stop_idx = start_idx + n * stride
                raw = img_flat[start_idx:stop_idx:stride]
                old = dither_lut[raw] + e0[y0 : y1 + 1]
                cond = old >= half
                err = old - np.where(cond, one, zero)
                out_flat[start_idx:stop_idx:stride] = np.where(cond, np.uint8(255), np.uint8(0))

                yd_end = y1 - 1 if y1 == h - 1 else y1
                if yd_end >= y0:
                    nd = yd_end - y0 + 1
                    ed = err[:nd]
                    x_first, x_last = t - 3 * y0, t - 3 * yd_end
                    n_bl2 = nd - 1 if x_last < 2 else nd
                    if n_bl2 > 0: e1[y0 + 1 : y0 + 1 + n_bl2] += ed[:n_bl2] * w2
                    n_bl1 = nd - 1 if x_last < 1 else nd
                    if n_bl1 > 0: e2[y0 + 1 : y0 + 1 + n_bl1] += ed[:n_bl1] * w4
                    e3[y0 + 1 : y0 + 1 + nd] += ed * w8
                    s_br1 = 1 if x_first >= (w - 1) else 0
                    if s_br1 < nd: e4[y0 + 1 + s_br1 : y0 + 1 + nd] += ed[s_br1:] * w4
                    s_br2 = 1 if x_first >= (w - 2) else 0
                    if s_br2 < nd: e5[y0 + 1 + s_br2 : y0 + 1 + nd] += ed[s_br2:] * w2

                x_top = t - 3 * y0
                s_r1 = 1 if x_top >= (w - 1) else 0
                if s_r1 < n: e1[y0 + s_r1 : y1 + 1] += err[s_r1:] * w8
                s_r2 = 1 if x_top >= (w - 2) else 0
                if s_r2 < n: e2[y0 + s_r2 : y1 + 1] += err[s_r2:] * w4

            e0.fill(zero)
            e0, e1, e2, e3, e4, e5 = e1, e2, e3, e4, e5, e0
    else:
        stride = w - 2
        e0 = np.zeros(h, dtype=np.float32)
        e1 = np.zeros(h, dtype=np.float32)
        e2 = np.zeros(h, dtype=np.float32)
        e3 = np.zeros(h, dtype=np.float32)
        w7, w3, w5, w1 = np.float32(7.0 / 16.0), np.float32(3.0 / 16.0), np.float32(5.0 / 16.0), np.float32(1.0 / 16.0)
        if mode == 2:
            lut_w0, lut_w1, lut_w2 = ostro_lut[:, 0], ostro_lut[:, 1], ostro_lut[:, 2]
        elif mode == 3:
            lut_w0, lut_w1, lut_w2 = zhou_lut[:, 0], zhou_lut[:, 1], zhou_lut[:, 2]

        for t in range(w + 2 * (h - 1)):
            y0 = max(0, (t - w + 2) >> 1)
            y1 = min(h - 1, t >> 1)
            if y0 <= y1:
                n = y1 - y0 + 1
                start_idx = t + y0 * stride
                stop_idx = start_idx + n * stride
                raw = img_flat[start_idx:stop_idx:stride]
                old = dither_lut[raw] + e0[y0 : y1 + 1]
                cond = old >= half
                err = old - np.where(cond, one, zero)
                out_flat[start_idx:stop_idx:stride] = np.where(cond, np.uint8(255), np.uint8(0))

                yd_end = y1 - 1 if y1 == h - 1 else y1
                if mode == 0:
                    if yd_end >= y0:
                        nd = yd_end - y0 + 1
                        ed = err[:nd]
                        n_bl = nd - 1 if (t - 2 * yd_end == 0) else nd
                        if n_bl > 0: e1[y0 + 1 : y0 + 1 + n_bl] += ed[:n_bl] * w3
                        e2[y0 + 1 : y0 + 1 + nd] += ed * w5
                        s_br = 1 if (t - 2 * y0 == w - 1) else 0
                        if s_br < nd: e3[y0 + 1 + s_br : y0 + 1 + nd] += ed[s_br:] * w1
                    s_r = 1 if (t - 2 * y0 == w - 1) else 0
                    if s_r < n: e1[y0 + s_r : y1 + 1] += err[s_r:] * w7
                else:
                    mapped_raw = lut_idx_map[raw]
                    if yd_end >= y0:
                        nd = yd_end - y0 + 1
                        ed = err[:nd]
                        rd = mapped_raw[:nd]
                        n_bl = nd - 1 if (t - 2 * yd_end == 0) else nd
                        if n_bl > 0: e1[y0 + 1 : y0 + 1 + n_bl] += ed[:n_bl] * lut_w1[rd[:n_bl]]
                        e2[y0 + 1 : y0 + 1 + nd] += ed * lut_w2[rd]
                    s_r = 1 if (t - 2 * y0 == w - 1) else 0
                    if s_r < n: e1[y0 + s_r : y1 + 1] += err[s_r:] * lut_w0[mapped_raw[s_r:]]

            e0.fill(zero)
            e0, e1, e2, e3 = e1, e2, e3, e0

    _apply_layer_b_text_py(img_u8, tm_half, out_arr, p_low_text, inv_span_text, sharpen_val)
    if hq_dbs:
        _run_constrained_dbs_py(img_u8, tm_half, out_arr, dither_lut)


def _save_jxl(out_img, out_packed, w, h, abs_out):
    try:
        import pillow_jxl  # noqa: F401
        out_img.convert("L").save(abs_out, format="JXL", lossless=True)
        return "pillow-jxl"
    except ImportError:
        pass
    try:
        import imagecodecs
        if hasattr(imagecodecs, "jxl_encode"):
            u8_2d = (np.unpackbits(out_packed, axis=1, bitorder="big")[:, :w] * 255).astype(np.uint8)
            encoded = imagecodecs.jxl_encode(u8_2d, lossless=True)
            with open(abs_out, "wb") as fp:
                fp.write(encoded)
            return "imagecodecs-jxl"
    except ImportError:
        pass
    cjxl_bin = _find_tool("cjxl")
    if cjxl_bin:
        with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as tmp:
            tmp_png = tmp.name
        try:
            out_img.save(tmp_png, format="PNG", compress_level=1)
            subprocess.run([cjxl_bin, tmp_png, abs_out, "-d", "0", "-e", "4", "--quiet"], check=True)
        finally:
            if os.path.exists(tmp_png):
                os.remove(tmp_png)
        return "cjxl"
    raise RuntimeError("JPEG-XL-Export benoetigt `pillow-jxl-plugin`, `imagecodecs` oder `cjxl` (im Skript-Ordner oder PATH).")


def _compute_jbig2_flags(method, lossy_safe=False, is_multipage=False):
    flags = JBIG2_PROFILE_BALANCED
    if lossy_safe:
        flags |= JBIG2_PROFILE_LOSSY_SAFE
    if method == "bayer4":
        flags |= JBIG2_FLAG_HALFTONE
    return flags


def _save_jbig2(out_packed, w, h, abs_out, target_dpi=(300.0, 300.0), flags=0):
    """In-Memory JBIG2-Export via jbig2_wic.dll / libjbig2.so (Zero-Copy) mit Fallback auf jbig2.exe."""
    dll, dll_path = _get_jbig2_dll()
    if dll is not None:
        dpi_x = float(target_dpi[0]) if target_dpi and len(target_dpi) >= 1 and target_dpi[0] else 300.0
        dpi_y = float(target_dpi[1]) if target_dpi and len(target_dpi) >= 2 and target_dpi[1] else dpi_x
        stride = (w + 7) // 8
        pix_ptr, _keepalive = _as_zero_copy_ptr(out_packed)
        out_ptr = ctypes.c_void_p(0)
        out_size = ctypes.c_size_t(0)
        try:
            rc = dll.jbig2_encode_1bpp(
                pix_ptr,
                ctypes.c_uint32(w),
                ctypes.c_uint32(h),
                ctypes.c_uint32(stride),
                ctypes.c_double(dpi_x),
                ctypes.c_double(dpi_y),
                ctypes.c_int(flags),
                ctypes.byref(out_ptr),
                ctypes.byref(out_size),
            )
            if rc != 0:
                raise RuntimeError(f"jbig2_wic.dll: Encode fehlgeschlagen (Fehlercode {rc}).")
            if not out_ptr.value or out_size.value == 0:
                raise RuntimeError("jbig2_wic.dll: Leerer Ausgabepuffer zurueckgegeben.")
            data = ctypes.string_at(out_ptr.value, out_size.value)
            with open(abs_out, "wb") as fp:
                fp.write(data)
        finally:
            if out_ptr.value:
                dll.jbig2_free_buffer(out_ptr)
        name = os.path.basename(dll_path) if dll_path else "jbig2_wic.dll"
        return f"{name} (flags={flags})" if flags else name

    jbig2_bin = _find_tool("jbig2")
    if not jbig2_bin:
        raise RuntimeError(
            "JBIG2-Export benoetigt `jbig2_wic.dll` / `libjbig2.so` oder `jbig2` im Skript-Ordner / PATH."
        )
    with tempfile.NamedTemporaryFile(suffix=".pbm", delete=False) as tmp:
        tmp_pbm = tmp.name
        tmp.write(f"P4\n{w} {h}\n".encode("ascii"))
        if isinstance(out_packed, np.ndarray):
            tmp.write(np.bitwise_not(out_packed).tobytes())
        else:
            tmp.write(bytes(b ^ 0xFF for b in out_packed))
    try:
        res = subprocess.run([jbig2_bin, tmp_pbm], check=True, stdout=subprocess.PIPE)
        with open(abs_out, "wb") as fp:
            fp.write(res.stdout)
    finally:
        if os.path.exists(tmp_pbm):
            os.remove(tmp_pbm)
    return "jbig2.exe"


def _write_jbig2_pdf_file(abs_out, pages_meta, globals_bytes, page_streams, fit_a4=False):
    """Schreibt eine 100% standardkonforme PDF-1.4-Datei mit /JBIG2Decode & /JBIG2Globals (ohne Ghostscript)."""
    objs = []  # Liste von (obj_num, bytes_content)

    # Objekt 1: Catalog, Objekt 2: Pages
    n_pages = len(page_streams)
    has_globals = bool(globals_bytes)
    globals_obj_id = 3 if has_globals else None
    next_id = 4 if has_globals else 3

    page_obj_ids = []
    page_entries = []

    for idx in range(n_pages):
        w, h, dpi_x, dpi_y = pages_meta[idx]
        if fit_a4:
            box_w, box_h = (841.8898, 595.2756) if w > h else (595.2756, 841.8898)
            draw_w = w * 72.0 / (dpi_x if dpi_x > 0 else 300.0)
            draw_h = h * 72.0 / (dpi_y if dpi_y > 0 else 300.0)
            off_x, off_y = (box_w - draw_w) * 0.5, (box_h - draw_h) * 0.5
        else:
            box_w = w * 72.0 / (dpi_x if dpi_x > 0 else 300.0)
            box_h = h * 72.0 / (dpi_y if dpi_y > 0 else 300.0)
            draw_w, draw_h, off_x, off_y = box_w, box_h, 0.0, 0.0
        p_stream = page_streams[idx]

        img_id = next_id
        cnt_id = next_id + 1
        pg_id  = next_id + 2
        next_id += 3
        page_obj_ids.append(pg_id)

        dp = f" /DecodeParms << /JBIG2Globals {globals_obj_id} 0 R >>" if has_globals else ""
        img_hdr = (
            f"<< /Type /XObject /Subtype /Image /Width {w} /Height {h} "
            f"/ColorSpace /DeviceGray /BitsPerComponent 1 /Filter /JBIG2Decode{dp} "
            f"/Length {len(p_stream)} >>\nstream\n"
        ).encode("ascii")
        img_obj = img_hdr + p_stream + b"\nendstream"

        cnt_stream = f"q {draw_w:.4f} 0 0 {draw_h:.4f} {off_x:.4f} {off_y:.4f} cm /Im0 Do Q\n".encode("ascii")
        cnt_obj = (
            f"<< /Length {len(cnt_stream)} >>\nstream\n".encode("ascii")
            + cnt_stream
            + b"endstream"
        )

        pg_obj = (
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {box_w:.4f} {box_h:.4f}] "
            f"/Resources << /XObject << /Im0 {img_id} 0 R >> >> /Contents {cnt_id} 0 R >>"
        ).encode("ascii")

        page_entries.append((img_id, img_obj))
        page_entries.append((cnt_id, cnt_obj))
        page_entries.append((pg_id, pg_obj))

    kids_str = " ".join(f"{pid} 0 R" for pid in page_obj_ids)
    objs.append((1, b"<< /Type /Catalog /Pages 2 0 R >>"))
    objs.append((2, f"<< /Type /Pages /Kids [{kids_str}] /Count {n_pages} >>".encode("ascii")))
    if has_globals:
        g_hdr = f"<< /Length {len(globals_bytes)} >>\nstream\n".encode("ascii")
        objs.append((globals_obj_id, g_hdr + globals_bytes + b"\nendstream"))
    objs.extend(page_entries)

    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for obj_id, body in objs:
        offsets[obj_id] = len(out)
        out.extend(f"{obj_id} 0 obj\n".encode("ascii"))
        out.extend(body)
        out.extend(b"\nendobj\n")

    xref_pos = len(out)
    max_id = max(offsets.keys())
    out.extend(f"xref\n0 {max_id + 1}\n".encode("ascii"))
    out.extend(b"0000000000 65535 f \n")
    for obj_id in range(1, max_id + 1):
        out.extend(f"{offsets[obj_id]:010d} 00000 n \n".encode("ascii"))
    out.extend(
        f"trailer\n<< /Size {max_id + 1} /Root 1 0 R >>\nstartxref\n{xref_pos}\n%%EOF\n".encode("ascii")
    )

    with open(abs_out, "wb") as fp:
        fp.write(out)


def _save_jbig2_multipage(pages_data, abs_out, flags=0):
    """Kodiert 1..N geditherte 1-Bit-Seiten in eine einzige Multi-Page-.jb2-Datei."""
    dll, dll_path = _get_jbig2_dll()
    if dll is None or not hasattr(dll, "jbig2_encode_multipage_1bpp"):
        raise RuntimeError(
            "Multi-Page-JBIG2 benoetigt `jbig2_wic.dll` / `libjbig2.so` mit `jbig2_encode_multipage_1bpp`."
        )
    n = len(pages_data)
    page_arr = (Jbig2PageInput * n)()
    keepalives = []
    for i, (out_packed, w, h, target_dpi) in enumerate(pages_data):
        dpi_x = float(target_dpi[0]) if target_dpi and len(target_dpi) >= 1 and target_dpi[0] else 300.0
        dpi_y = float(target_dpi[1]) if target_dpi and len(target_dpi) >= 2 and target_dpi[1] else dpi_x
        stride = (w + 7) // 8
        pix_ptr, ka = _as_zero_copy_ptr(out_packed)
        keepalives.append(ka)
        page_arr[i] = Jbig2PageInput(pix_ptr, w, h, stride, dpi_x, dpi_y)

    out_ptr = ctypes.c_void_p(0)
    out_size = ctypes.c_size_t(0)
    try:
        rc = dll.jbig2_encode_multipage_1bpp(
            page_arr,
            ctypes.c_uint32(n),
            ctypes.c_int(flags),
            ctypes.byref(out_ptr),
            ctypes.byref(out_size),
        )
        if rc != 0:
            raise RuntimeError(f"jbig2_encode_multipage_1bpp fehlgeschlagen (Fehlercode {rc}).")
        if not out_ptr.value or out_size.value == 0:
            raise RuntimeError("jbig2_encode_multipage_1bpp: Leerer Ausgabepuffer.")
        data = ctypes.string_at(out_ptr.value, out_size.value)
        with open(abs_out, "wb") as fp:
            fp.write(data)
    finally:
        if out_ptr.value:
            dll.jbig2_free_buffer(out_ptr)
    name = os.path.basename(dll_path) if dll_path else "jbig2_wic.dll"
    return f"{name} Multi-Page JB2 (flags={flags})"


def _save_pdf_pages(pages_data, abs_out, flags=0, fit_a4=False):
    """
    Kodiert 1..N geditherte 1-Bit-Seiten direkt via jbig2_encode_pdf_1bpp in ein fertiges PDF.
    pages_data: Liste aus (out_packed, w, h, target_dpi)
    """
    dll, dll_path = _get_jbig2_dll()
    if dll is None or not hasattr(dll, "jbig2_encode_pdf_1bpp"):
        raise RuntimeError(
            "Direkter PDF-Export benoetigt `jbig2_wic.dll` / `libjbig2.so` (ab jbig2-tools v3.0.1) "
            "mit `jbig2_encode_pdf_1bpp`."
        )

    n = len(pages_data)
    page_arr = (Jbig2PageInput * n)()
    keepalives = []
    pages_meta = []

    for i, (out_packed, w, h, target_dpi) in enumerate(pages_data):
        dpi_x = float(target_dpi[0]) if target_dpi and len(target_dpi) >= 1 and target_dpi[0] else 300.0
        dpi_y = float(target_dpi[1]) if target_dpi and len(target_dpi) >= 2 and target_dpi[1] else dpi_x
        stride = (w + 7) // 8
        pix_ptr, ka = _as_zero_copy_ptr(out_packed)
        keepalives.append(ka)
        page_arr[i] = Jbig2PageInput(pix_ptr, w, h, stride, dpi_x, dpi_y)
        pages_meta.append((w, h, dpi_x, dpi_y))

    pdf_out = Jbig2PdfOutput()
    try:
        rc = dll.jbig2_encode_pdf_1bpp(
            page_arr,
            ctypes.c_uint32(n),
            ctypes.c_int(flags),
            ctypes.byref(pdf_out),
        )
        if rc != 0:
            raise RuntimeError(f"jbig2_encode_pdf_1bpp fehlgeschlagen (Fehlercode {rc}).")

        globals_bytes = (
            ctypes.string_at(pdf_out.globals_buf, pdf_out.globals_size)
            if (pdf_out.globals_buf and pdf_out.globals_size > 0)
            else b""
        )
        page_streams = []
        for i in range(pdf_out.page_count):
            p_buf = pdf_out.page_bufs[i]
            p_sz = pdf_out.page_sizes[i]
            page_streams.append(ctypes.string_at(p_buf, p_sz) if (p_buf and p_sz > 0) else b"")

        _write_jbig2_pdf_file(abs_out, pages_meta, globals_bytes, page_streams, fit_a4=fit_a4)
    finally:
        dll.jbig2_free_pdf_output(ctypes.byref(pdf_out))

    name = os.path.basename(dll_path) if dll_path else "jbig2_wic.dll"
    return f"{name} PDF (flags={flags})"


def dither_image_to_packed(
    input_path, method="fs", gamma=1.0, force_python=False,
    no_stretch=False, sharpen=0.6, upscale_2x=False,
    clean_edges=False, hq_dbs=False, max_bands=16,
    fit_a4=False, dpi_override=None
):
    """Laedt, segmentiert (RLSA) und dithert ein Einzelbild in einen 1-Bit-MSB-first-Puffer."""
    t0 = time.perf_counter()
    input_path = sanitize_path(input_path)

    with Image.open(input_path) as _im:
        if dpi_override is not None and dpi_override > 0:
            orig_dpi = (float(dpi_override), float(dpi_override))
        else:
            raw_dpi = _im.info.get("dpi", (300.0, 300.0))
            if isinstance(raw_dpi, (tuple, list)) and len(raw_dpi) >= 2:
                dx, dy = float(raw_dpi[0] or 0), float(raw_dpi[1] or 0)
            elif isinstance(raw_dpi, (int, float)):
                dx, dy = float(raw_dpi), float(raw_dpi)
            else:
                dx, dy = 300.0, 300.0
            if dx <= 0 or dy <= 0:
                dx, dy = 300.0, 300.0
            elif fit_a4 and (abs(dx - 72.0) < 1.0 or abs(dx - 96.0) < 1.0):
                dx, dy = 300.0, 300.0
            orig_dpi = (dx, dy)

        if _im.mode in ("RGBA", "LA") or ("transparency" in _im.info):
            rgba = _im.convert("RGBA")
            bg = Image.new("RGBA", rgba.size, (255, 255, 255, 255))
            raw_img = Image.alpha_composite(bg, rgba).convert("L")
        elif _im.mode != "L":
            raw_img = _im.convert("L")
        else:
            raw_img = _im.copy()

    if upscale_2x:
        w0, h0 = raw_img.size
        raw_img = raw_img.resize((w0 * 2, h0 * 2), resample=Image.Resampling.LANCZOS)
        target_dpi = (int(round(orig_dpi[0] * 2)), int(round(orig_dpi[1] * 2)))
        res_tag = "600dpi"
        scale_factor = 2
    else:
        target_dpi = (int(round(orig_dpi[0])), int(round(orig_dpi[1])))
        res_tag = "300dpi"
        scale_factor = 1

    if fit_a4:
        w_cur, h_cur = raw_img.size
        mm_w, mm_h = (297.0, 210.0) if w_cur > h_cur else (210.0, 297.0)
        max_w = int(round(mm_w / 25.4 * target_dpi[0]))
        max_h = int(round(mm_h / 25.4 * target_dpi[1]))
        if w_cur > max_w or h_cur > max_h:
            sc = min(max_w / float(w_cur), max_h / float(h_cur))
            nw = max(1, int(round(w_cur * sc)))
            nh = max(1, int(round(h_cur * sc)))
            raw_img = raw_img.resize((nw, nh), resample=Image.Resampling.LANCZOS)

    img_u8 = np.ascontiguousarray(raw_img, dtype=np.uint8)
    h, w = img_u8.shape

    # 1-Bit-Fast-Path: Bereits binarisierte 0/255-Bilder bit-identisch durchreichen (kein RLSA/Dithering)
    if (not clean_edges) and bool(np.all((img_u8 == 0) | (img_u8 == 255))):
        t_prep = time.perf_counter()
        out_packed = np.ascontiguousarray(np.packbits(img_u8 > 0, axis=1, bitorder="big"))
        t_core = time.perf_counter()
        return out_packed, w, h, target_dpi, "1-Bit-FastPath", res_tag, (t0, t_prep, t_prep, t_core)

    if not no_stretch:
        p_low, p_high, p_white = fast_percentiles_u8(img_u8)
        p_low_text = min(p_low, 0.25)
        p_high_text = max(p_high, 0.80)
        inv_span_text = 1.0 / max(0.1, p_high_text - p_low_text)
        p_white_inv = 1.0 / min(1.0, max(p_white, 0.94)) if p_white > 0.88 else 1.0
    else:
        p_low_text = 0.0
        inv_span_text = 1.0
        p_white_inv = 1.0
    t_prep = time.perf_counter()

    tm_h, tm_w = (h + 1) // 2, (w + 1) // 2
    if HAS_C_RLSA and not force_python:
        tm_half = np.empty((tm_h, tm_w), dtype=np.uint8)
        smartdither_c.build_rlsa_mask(img_u8, tm_half, w, h, float(p_white_inv), int(scale_factor), int(max_bands))
    else:
        tm_half = build_rlsa_text_mask_half_py(img_u8, p_white_inv, scale_factor=scale_factor)
    t_rlsa = time.perf_counter()

    row_bytes = (w + 7) >> 3
    out_packed = np.empty((h, row_bytes), dtype=np.uint8)
    mode_id = METHOD_IDS.get(method, 0)
    clean_flag = 1 if clean_edges else 0
    hq_flag = 1 if (hq_dbs and mode_id != 5) else 0

    if HAS_C_BACKEND and not force_python:
        backend_name = "C-Pipeline-OMP"
        smartdither_c.process_pipeline(
            img_u8, tm_half, out_packed,
            w, h, tm_w, tm_h, mode_id,
            float(p_white_inv), float(p_low_text), float(inv_span_text),
            float(gamma), float(sharpen),
            clean_flag, hq_flag, int(max_bands)
        )
    else:
        backend_name = "Py-Fallback"
        out_arr = np.empty((h, w), dtype=np.uint8)
        process_pipeline_py(
            img_u8, tm_half, out_arr,
            w, h, tm_w, tm_h, mode_id,
            float(p_white_inv), float(p_low_text), float(inv_span_text),
            float(gamma), float(sharpen), hq_dbs=(hq_dbs and mode_id != 5)
        )
        if clean_edges:
            _clean_text_edges_py(out_arr, tm_half)
        out_packed[:] = np.packbits(out_arr > 0, axis=1, bitorder="big")
    t_core = time.perf_counter()

    timings = (t0, t_prep, t_rlsa, t_core)
    return out_packed, w, h, target_dpi, backend_name, res_tag, timings


def process_image(
    input_path, output_path, method="fs", gamma=1.0,
    force_python=False, no_stretch=False, sharpen=0.6,
    upscale_2x=False, clean_edges=False, hq_dbs=False,
    lossy_safe=False, fit_a4=False, dpi_override=None, profile=False, max_bands=16
):
    out_packed, w, h, target_dpi, backend_name, res_tag, (t0, t_prep, t_rlsa, t_core) = dither_image_to_packed(
        input_path, method=method, gamma=gamma, force_python=force_python,
        no_stretch=no_stretch, sharpen=sharpen, upscale_2x=upscale_2x,
        clean_edges=clean_edges, hq_dbs=hq_dbs, max_bands=max_bands,
        fit_a4=fit_a4, dpi_override=dpi_override
    )

    abs_out = os.path.abspath(sanitize_path(output_path))
    ext = os.path.splitext(abs_out)[1].lower()
    encoder_name = None

    if ext == ".pdf":
        flags = _compute_jbig2_flags(method, lossy_safe=lossy_safe, is_multipage=True)
        encoder_name = _save_pdf_pages([(out_packed, w, h, target_dpi)], abs_out, flags=flags, fit_a4=fit_a4)
    elif ext in (".jb2", ".jbig2"):
        flags = _compute_jbig2_flags(method, lossy_safe=lossy_safe, is_multipage=False)
        encoder_name = _save_jbig2(out_packed, w, h, abs_out, target_dpi=target_dpi, flags=flags)
    elif ext == ".jxl":
        out_img = Image.frombytes("1", (w, h), memoryview(out_packed))
        encoder_name = _save_jxl(out_img, out_packed, w, h, abs_out)
    else:
        out_img = Image.frombytes("1", (w, h), memoryview(out_packed))
        fmt_map = {".png": "PNG", ".tif": "TIFF", ".tiff": "TIFF", ".bmp": "BMP"}
        img_format = fmt_map.get(ext, "PNG")
        encoder_name = img_format
        with open(abs_out, "wb") as fp:
            if img_format == "PNG":
                out_img.save(fp, format="PNG", dpi=target_dpi, compress_level=5)
            elif img_format == "TIFF":
                out_img.save(fp, format="TIFF", dpi=target_dpi, compression="tiff_deflate")
            else:
                out_img.save(fp, format=img_format)
    t_save = time.perf_counter()

    dt = t_save - t0
    size_kb = os.path.getsize(abs_out) / 1024.0
    hq_tag = " | hq-dbs" if (hq_dbs and method != "bayer4") else ""
    edge_tag = " | clean_edges" if clean_edges else ""
    print(f"[{backend_name} | {method}{hq_tag} | {res_tag}{edge_tag}] Gespeichert: {abs_out} ({dt:.2f} s, {size_kb:.1f} KB)")
    if profile:
        enc_tag = f" | Encoder: {encoder_name}" if encoder_name else ""
        print(
            f"  Profile: Load+Prep {(t_prep - t0)*1000:.1f} ms | "
            f"RLSA {(t_rlsa - t_prep)*1000:.1f} ms | "
            f"Core {(t_core - t_rlsa)*1000:.1f} ms | "
            f"Save {(t_save - t_core)*1000:.1f} ms{enc_tag}"
        )


def process_image_helper(args_tuple):
    try:
        process_image(*args_tuple)
    except Exception:
        print(f"Fehler bei Datei '{args_tuple[0]}':", file=sys.stderr)
        traceback.print_exc()


def main():
    parser = argparse.ArgumentParser(
        description="Smart Dither (v7.5.0 - C-RLSA, Sign-Lap-SF4, Bayer4, --hq, --lossy-safe & Direct PDF Export)"
    )
    parser.add_argument("input", help="Eingabedatei oder Wildcard (*.png, *.*)")
    parser.add_argument("output", nargs="?", default=None, help="Ausgabedatei (.png, .tif, .bmp, .jxl, .jb2, .pdf)")
    parser.add_argument(
        "--method",
        choices=["fs", "burkes", "ostromoukhov", "zhou_fang", "structure_aware", "bayer4"],
        default="fs",
        help="Dithering-Verfahren (Standard: fs)"
    )
    parser.add_argument("--sa", action="store_true", help="Sign-Aware Laplace Bilateral SF4 (Dateikuerzel _sa)")
    parser.add_argument("--bayer4", action="store_true", help="4x4 Ordered Bayer (optimal fuer JBIG2 4x4 Halftone, Dateikuerzel _bayer4)")
    parser.add_argument("--hq", action="store_true", help="2-Pass Klumpen-geschuetztes 9x9 DBS aktivieren (Max-Quality, Dateikuerzel _hq)")
    parser.add_argument("--lossy-safe", action="store_true", help="LossySafe Symbol-Coding (flags=6, Xerox-Schutz) fuer .jb2/.pdf aktivieren")
    parser.add_argument("-u", "--upscale", action="store_true", help="2x Upscaling in voller 600-DPI-Aufloesung")
    parser.add_argument("--gamma", type=float, default=1.0, help="Gamma-Korrektur")
    parser.add_argument("--sharpen", type=float, default=0.6, help="Kanten-De-Aliasing Staerke fuer Text (Standard: 0.6)")
    parser.add_argument("--clean-edges", action="store_true", help="Konservativen 3x3-Kantenreiniger auf Textpixeln aktivieren")
    parser.add_argument("--profile", action="store_true", help="Detail-Zeitmessung (Load, RLSA, Core, Save + Encoder) ausgeben")
    parser.add_argument("-p", "--python", action="store_true", help="Python-Fallback statt C erzwingen")
    parser.add_argument("--no-stretch", action="store_true", help="Vorverarbeitung deaktivieren")
    parser.add_argument("--fit-a4", action="store_true", help="Weissrand-A4 (1:1-Pixel, Dummy-DPI 72/96->300, Graustufen-Downscale nur bei Uebergroesse)")
    parser.add_argument("--dpi", type=float, default=None, help="Eingabe-DPI manuell ueberschreiben (z.B. --dpi 300; verdoppelt sich bei -u)")
    parser.add_argument("--parallel", dest="parallel", action="store_true", default=True, help="Multi-Core Parallelverarbeitung bei Batch-Laeufen (Standard: aktiv)")
    parser.add_argument("--no-parallel", dest="parallel", action="store_false", help="Sequentielle Verarbeitung bei Batch-Laeufen erzwingen")

    args = parser.parse_args()
    if args.bayer4:
        args.method = "bayer4"
    elif args.sa:
        args.method = "structure_aware"

    if OLD_C_BACKEND and not args.python:
        print(
            "Hinweis: Gefundenes C-Modul 'smartdither_c' ist aelter als v7.4 -> nutze Python-Fallback.\n"
            "         Bitte neu kompilieren mit: python setup.py build_ext --inplace",
            file=sys.stderr,
        )

    clean_input = sanitize_path(args.input)
    raw_files = sorted(glob.glob(clean_input))
    if not raw_files and os.path.exists(clean_input):
        raw_files = [clean_input]

    if not raw_files:
        print(f"Fehler: Keine Dateien unter '{clean_input}' gefunden.", file=sys.stderr)
        sys.exit(1)

    is_batch = len(raw_files) > 1 or "*" in clean_input
    if is_batch:
        files = [
            f for f in raw_files
            if os.path.splitext(f)[1].lower() in VALID_EXTENSIONS
            and not os.path.splitext(f)[0].lower().endswith(KNOWN_SUFFIXES)
        ]
    else:
        files = raw_files

    if not files:
        print("Keine passenden Eingabebilder nach Filterung gefunden.", file=sys.stderr)
        sys.exit(1)

    cpus = os.cpu_count() or 4
    batch_bands = max(1, cpus // min(len(files), cpus)) if (args.parallel and len(files) > 1) else 16

    # Multi-Page-Sammelpfad: *.png scan.pdf oder *.png paket.jb2 (Cross-Page-Woerterbuch)
    out_arg = sanitize_path(args.output) if args.output else None
    out_ext = os.path.splitext(out_arg)[1].lower() if out_arg else ""
    if out_arg and out_ext in (".pdf", ".jb2", ".jbig2") and len(files) > 1:
        t_all = time.perf_counter()
        abs_out_mp = _next_available_path(os.path.abspath(out_arg))
        is_pdf = (out_ext == ".pdf")
        label_mp = "Multi-Page-PDF" if is_pdf else "Multi-Page-JBIG2"

        def _dither_one(infile):
            return dither_image_to_packed(
                infile, method=args.method, gamma=args.gamma, force_python=args.python,
                no_stretch=args.no_stretch, sharpen=args.sharpen, upscale_2x=args.upscale,
                clean_edges=args.clean_edges, hq_dbs=args.hq, max_bands=batch_bands, fit_a4=args.fit_a4, dpi_override=args.dpi
            )

        if args.parallel:
            from concurrent.futures import ThreadPoolExecutor
            print(f"Dithere {len(files)} Seiten parallel fuer {label_mp}...")
            with ThreadPoolExecutor(max_workers=cpus) as executor:
                results = list(executor.map(_dither_one, files))
        else:
            results = [_dither_one(f) for f in files]

        t_dither_done = time.perf_counter()
        pages_data = [(r[0], r[1], r[2], r[3]) for r in results]
        flags = _compute_jbig2_flags(args.method, lossy_safe=args.lossy_safe, is_multipage=True)
        if is_pdf:
            enc_name = _save_pdf_pages(pages_data, abs_out_mp, flags=flags, fit_a4=args.fit_a4)
        else:
            enc_name = _save_jbig2_multipage(pages_data, abs_out_mp, flags=flags)
        t_end = time.perf_counter()
        size_kb = os.path.getsize(abs_out_mp) / 1024.0
        print(
            f"[{results[0][4]} | {args.method} | {len(files)} Seiten] "
            f"{label_mp} gespeichert: {abs_out_mp} ({t_end - t_all:.2f} s, {size_kb:.1f} KB)"
        )
        if args.profile:
            print(
                f"  Profile (Multi-Page): Dither {(t_dither_done - t_all)*1000:.1f} ms | "
                f"Encode+Save {(t_end - t_dither_done)*1000:.1f} ms | Encoder: {enc_name}"
            )
        return

    tasks = []
    for infile in files:
        if is_batch or out_arg is None:
            base, ext = os.path.splitext(infile)
            method_tag = "bayer4" if args.bayer4 else ("sa" if args.sa else args.method)
            hq_part = "_hq" if (args.hq and args.method != "bayer4") else ""
            dpi_part = "_600dpi" if args.upscale else ""
            outfile = f"{base}_{method_tag}{hq_part}{dpi_part}{ext}"
        else:
            outfile = out_arg
        outfile = _next_available_path(outfile)
        tasks.append((
            infile, outfile, args.method, args.gamma,
            args.python, args.no_stretch, args.sharpen, args.upscale,
            args.clean_edges, args.hq, args.lossy_safe, args.fit_a4, args.dpi, args.profile, batch_bands
        ))

    if args.parallel and len(tasks) > 1:
        from concurrent.futures import ThreadPoolExecutor
        print(f"Starte parallele Multi-Thread-Verarbeitung von {len(tasks)} Dateien...")
        with ThreadPoolExecutor(max_workers=cpus) as executor:
            list(executor.map(process_image_helper, tasks))
    else:
        for task in tasks:
            process_image_helper(task)


if __name__ == "__main__":
    main()
