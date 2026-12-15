/* smartdither_core.cpp
 * All-in-One C++20 Pipeline:
 *   1) sd_build_rlsa_mask(): Single-Scratch-Block + Run-Length 4-Conn CCL + Symmetric Fast-Path Gaussian
 *   2) sd_process_pipeline(): uint8 Input, Direct Half-Res Masking, Integer-Text-De-Aliasing,
 *      Sign-Aware Laplace Bilateral SF4 (--sa), 4x4 Ordered Bayer (--bayer4, optimal for JBIG2 Halftone),
 *      FS / Burkes, Optional 2-Pass Constrained 9x9 DBS (--hq) with Lossless Row-Skip,
 *      12-Row Band Warmup & Direct 1-Bit MSB-First Packing.
 */
#include "smartdither_c_api.h"
#include "sd_parallel.hpp"
#include <atomic>
#include <climits>
#include <mutex>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <new>


static const float BAYER4[4][4] = {
    { 0.5f / 16.0f,  8.5f / 16.0f,  2.5f / 16.0f, 10.5f / 16.0f},
    {12.5f / 16.0f,  4.5f / 16.0f, 14.5f / 16.0f,  6.5f / 16.0f},
    { 3.5f / 16.0f, 11.5f / 16.0f,  1.5f / 16.0f,  9.5f / 16.0f},
    {15.5f / 16.0f,  7.5f / 16.0f, 13.5f / 16.0f,  5.5f / 16.0f}
};

static float SIGN_LUT_POS[511];
static float SIGN_LUT_NEG[511];
static float DBS_C[9][9];
static float DBS_G1D[5];

static void init_luts(void) {
    int i, d, x, dy, dx;

    for (d = -255; d <= 255; d++) {
        float dn = (float)d / 255.0f;
        float base = expf(-fabsf(dn) / 0.30f);
        float vp = base * (1.0f + 0.30f * dn);
        float vn = base * (1.0f - 0.30f * dn);
        SIGN_LUT_POS[d + 255] = (vp > 1e-4f) ? vp : 1e-4f;
        SIGN_LUT_NEG[d + 255] = (vn > 1e-4f) ? vn : 1e-4f;
    }

    float gsum = 0.0f;
    for (i = -2; i <= 2; i++) {
        float g = expf(-(float)(i * i) / (2.0f * 1.1f * 1.1f));
        DBS_G1D[i + 2] = g;
        gsum += g;
    }
    for (i = 0; i < 5; i++) DBS_G1D[i] /= gsum;

    float G2[5][5];
    for (int y = 0; y < 5; y++)
        for (x = 0; x < 5; x++)
            G2[y][x] = DBS_G1D[y] * DBS_G1D[x];

    for (dy = -4; dy <= 4; dy++) {
        for (dx = -4; dx <= 4; dx++) {
            float acc = 0.0f;
            for (int y = 0; y < 5; y++) {
                int y2 = y + dy;
                if (y2 < 0 || y2 >= 5) continue;
                for (x = 0; x < 5; x++) {
                    int x2 = x + dx;
                    if (x2 < 0 || x2 >= 5) continue;
                    acc += G2[y][x] * G2[y2][x2];
                }
            }
            DBS_C[dy + 4][dx + 4] = acc;
        }
    }
}

/* =========================================================================
 * TEIL 1: OPTIMIERTES C-RLSA (Single Scratch + Run-Length CCL + Symm. Gauss)
 * ========================================================================= */

static inline size_t align64(size_t n) {
    return (n + 63u) & ~(size_t)63u;
}

static void dilate_1d_h(const uint8_t* src, uint8_t* dst, int h, int w, int ksize, int nthr) {
    int left = ksize / 2;
    int right = ksize - 1 - left;
sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        const uint8_t* sr = src + (size_t)y * w;
        uint8_t* dr = dst + (size_t)y * w;
        int cnt = 0;
        int x;
        for (x = 0; x <= right && x < w; x++) cnt += (sr[x] != 0);
        for (x = 0; x < w; x++) {
            dr[x] = (cnt > 0) ? 1 : 0;
            int out_x = x - left;
            int in_x  = x + right + 1;
            if (out_x >= 0) cnt -= (sr[out_x] != 0);
            if (in_x < w)   cnt += (sr[in_x] != 0);
        }
    }
    });
}

static void dilate_1d_v(const uint8_t* src, uint8_t* dst, int h, int w, int ksize, int nthr) {
    int top = ksize / 2;
    int bot = ksize - 1 - top;
sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        uint8_t* dr = dst + (size_t)y * w;
        int y0 = (y - top < 0) ? 0 : (y - top);
        int y1 = (y + bot >= h) ? (h - 1) : (y + bot);
        memset(dr, 0, (size_t)w);
        for (int yy = y0; yy <= y1; yy++) {
            const uint8_t* sr = src + (size_t)yy * w;
            for (int x = 0; x < w; x++) dr[x] |= sr[x];
        }
    }
    });
}

static void erode_1d_h(const uint8_t* src, uint8_t* dst, int h, int w, int ksize, int nthr) {
    int left = ksize / 2;
    int right = ksize - 1 - left;
sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        const uint8_t* sr = src + (size_t)y * w;
        uint8_t* dr = dst + (size_t)y * w;
        int zcnt = left;
        int x;
        for (x = 0; x <= right; x++) {
            if (x >= w || sr[x] == 0) zcnt++;
        }
        for (x = 0; x < w; x++) {
            dr[x] = (zcnt == 0) ? 1 : 0;
            int out_x = x - left;
            int in_x  = x + right + 1;
            if (out_x < 0 || sr[out_x] == 0) zcnt--;
            if (in_x >= w || sr[in_x] == 0)  zcnt++;
        }
    }
    });
}

static void erode_1d_v(const uint8_t* src, uint8_t* dst, int h, int w, int ksize, int nthr) {
    int top = ksize / 2;
    int bot = ksize - 1 - top;
sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        uint8_t* dr = dst + (size_t)y * w;
        if (y - top < 0 || y + bot >= h) {
            memset(dr, 0, (size_t)w);
            continue;
        }
        memcpy(dr, src + (size_t)(y - top) * w, (size_t)w);
        for (int yy = y - top + 1; yy <= y + bot; yy++) {
            const uint8_t* sr = src + (size_t)yy * w;
            for (int x = 0; x < w; x++) dr[x] &= sr[x];
        }
    }
    });
}

static void gaussian_sep_f32_fast(const float* src, float* tmp, float* dst, int h, int w, float sigma, int nthr) {
    int rad = (int)ceilf(3.0f * sigma);
    if (rad < 1) rad = 1;
    if (rad > 64) rad = 64;
    float kern[65];
    float ksum = 1.0f;
    kern[0] = 1.0f;
    for (int k = 1; k <= rad; k++) {
        float g = expf(-(float)(k * k) / (2.0f * sigma * sigma));
        kern[k] = g;
        ksum += 2.0f * g;
    }
    for (int k = 0; k <= rad; k++) kern[k] /= ksum;

sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        const float* sr = src + (size_t)y * w;
        float* tr = tmp + (size_t)y * w;
        int x_inner_end = w - rad;
        int x;
        for (x = 0; x < rad && x < w; x++) {
            float acc = sr[x] * kern[0];
            for (int k = 1; k <= rad; k++) {
                int xl = (x - k < 0) ? 0 : (x - k);
                int xr = (x + k >= w) ? (w - 1) : (x + k);
                acc += (sr[xl] + sr[xr]) * kern[k];
            }
            tr[x] = acc;
        }
        for (x = rad; x < x_inner_end; x++) {
            float acc = sr[x] * kern[0];
            for (int k = 1; k <= rad; k++) {
                acc += (sr[x - k] + sr[x + k]) * kern[k];
            }
            tr[x] = acc;
        }
        for (x = (x_inner_end > rad ? x_inner_end : rad); x < w; x++) {
            float acc = sr[x] * kern[0];
            for (int k = 1; k <= rad; k++) {
                int xl = (x - k < 0) ? 0 : (x - k);
                int xr = (x + k >= w) ? (w - 1) : (x + k);
                acc += (sr[xl] + sr[xr]) * kern[k];
            }
            tr[x] = acc;
        }
    }
    });

sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
        float* dr = dst + (size_t)y * w;
        const float* r0 = tmp + (size_t)y * w;
        float k0 = kern[0];
        for (int x = 0; x < w; x++) dr[x] = r0[x] * k0;
        for (int k = 1; k <= rad; k++) {
            int yu = (y - k < 0) ? 0 : (y - k);
            int yd = (y + k >= h) ? (h - 1) : (y + k);
            const float* ru = tmp + (size_t)yu * w;
            const float* rd = tmp + (size_t)yd * w;
            float kk = kern[k];
            for (int x = 0; x < w; x++) {
                dr[x] += (ru[x] + rd[x]) * kk;
            }
        }
    }
    });
}

static inline int uf_find(int* parent, int i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

typedef struct {
    int x0;
    int x1;
    int lbl;
} RlRun;

static int ccl_rl(const uint8_t* bin, int32_t* labels, int h, int w, int nthr,
                  bool connect_diagonals = false) {
    const int diagonal_reach = connect_diagonals ? 1 : 0;
    if (h <= 0 || w <= 0) return 0;
    size_t max_runs_row = (size_t)w / 2 + 3;
    RlRun* prev_runs = (RlRun*)malloc(max_runs_row * sizeof(RlRun));
    RlRun* curr_runs = (RlRun*)malloc(max_runs_row * sizeof(RlRun));
    size_t max_lbl = ((size_t)h * (size_t)w) / 4 + 64;
    if (max_lbl < 1024) max_lbl = 1024;
    if (max_lbl > (size_t)INT_MAX) max_lbl = (size_t)INT_MAX;
    int* parent = (int*)malloc(max_lbl * sizeof(int));
    if (!prev_runs || !curr_runs || !parent) {
        free(prev_runs); free(curr_runs); free(parent);
        return -1;
    }

    parent[0] = 0;
    int next_lbl = 1;
    int n_prev = 0;

    for (int y = 0; y < h; y++) {
        const uint8_t* br = bin + (size_t)y * w;
        int32_t* lr = labels + (size_t)y * w;
        memset(lr, 0, (size_t)w * sizeof(int32_t));

        int n_curr = 0;
        int x = 0;
        while (x < w) {
            while (x < w && !br[x]) x++;
            if (x >= w) break;
            int x0 = x;
            while (x < w && br[x]) x++;
            curr_runs[n_curr].x0 = x0;
            curr_runs[n_curr].x1 = x;
            curr_runs[n_curr].lbl = 0;
            n_curr++;
        }

        int p = 0;
        for (int c = 0; c < n_curr; c++) {
            int cx0 = curr_runs[c].x0;
            int cx1 = curr_runs[c].x1;
            while (p < n_prev && prev_runs[p].x1 + diagonal_reach <= cx0) p++;

            int lbl = 0;
            int q = p;
            while (q < n_prev && prev_runs[q].x0 < cx1 + diagonal_reach) {
                int r_up = uf_find(parent, prev_runs[q].lbl);
                if (lbl == 0) {
                    lbl = r_up;
                } else {
                    int r_cur = uf_find(parent, lbl);
                    if (r_cur != r_up) {
                        if (r_cur < r_up) { parent[r_up] = r_cur; lbl = r_cur; }
                        else              { parent[r_cur] = r_up; lbl = r_up; }
                    }
                }
                q++;
            }
            if (lbl == 0) {
                if ((size_t)next_lbl >= max_lbl) {
                    if (max_lbl >= (size_t)INT_MAX) {
                        free(prev_runs); free(curr_runs); free(parent);
                        return -1;
                    }
                    size_t new_cap = (max_lbl > (size_t)INT_MAX / 2) ? (size_t)INT_MAX : (max_lbl * 2);
                    int* np = (int*)realloc(parent, new_cap * sizeof(int));
                    if (!np) { free(prev_runs); free(curr_runs); free(parent); return -1; }
                    parent = np;
                    max_lbl = new_cap;
                }
                parent[next_lbl] = next_lbl;
                lbl = next_lbl++;
            }
            curr_runs[c].lbl = lbl;
            for (int xx = cx0; xx < cx1; xx++) lr[xx] = lbl;
            if (q > p) p = q - 1;
        }

        RlRun* sw = prev_runs;
        prev_runs = curr_runs;
        curr_runs = sw;
        n_prev = n_curr;
    }

    int* remap = (int*)calloc((size_t)next_lbl, sizeof(int));
    if (!remap) { free(prev_runs); free(curr_runs); free(parent); return -1; }
    int num_comp = 0;
    for (int i = 1; i < next_lbl; i++) {
        int r = uf_find(parent, i);
        if (remap[r] == 0) remap[r] = ++num_comp;
        remap[i] = remap[r];
    }

    sd::parallel_for_rows(h, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            int32_t* lr = labels + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                int id = lr[x];
                if (id) lr[x] = remap[id];
            }
        }
    });

    free(remap);
    free(parent);
    free(prev_runs);
    free(curr_runs);
    return num_comp;
}

struct TextComponent {
    int left = INT_MAX, top = INT_MAX, right = -1, bottom = -1;
    int area = 0;
    int anchor_pixels = 0;
    int dark_pixels = 0;
    int ink_seed_cells = 0;
    bool plausible = false;
    bool anchor = false;
    int line_components = 0;
    int line_ink_seed_cells = 0;
    int line_seeded_components = 0;
    bool line_has_anchor = false;
    bool recover = false;
    int tone_line = 0;
    size_t tone_samples = 0;
    size_t below_gray = 0;
    size_t through_gray = 0;
    bool preserve_gray = false;
};

static bool in_same_text_line(const TextComponent& left, const TextComponent& right, int scale) {
    const int lh = left.bottom - left.top + 1;
    const int rh = right.bottom - right.top + 1;
    const int height = std::min(lh, rh);
    if (std::max(lh, rh) > 2 * height) return false;
    const int gap = right.left - left.right;
    if (gap <= 0 || gap > std::max(10 * scale, 2 * height)) return false;
    const int tolerance = std::max(scale, height / 5);
    return std::abs(left.bottom - right.bottom) <= tolerance ||
           std::abs(left.top - right.top) <= tolerance;
}

static bool belongs_to_confirmed_line(int id, const TextComponent* components,
                                      const int* parents) {
    const auto& line = components[parents[id]];
    const bool anchored = line.line_components >= 4 && line.line_has_anchor;
    // A longer line can confirm its own text evidence when subsampling missed
    // the dark strokes. Require full-resolution ink in separate components.
    const bool independently_seeded = line.line_components >= 6 &&
                                      line.line_ink_seed_cells >= 6 &&
                                      line.line_seeded_components >= 2;
    return components[id].plausible && (anchored || independently_seeded);
}

static int detached_text_mark_line(const TextComponent& mark, const TextComponent* components,
                                  const int* parents, const int32_t* labels, int w, int h,
                                  int scale) {
    const int width = mark.right - mark.left + 1;
    const int height = mark.bottom - mark.top + 1;
    if (height > 6 * scale || width > 6 * scale || mark.area < scale ||
        mark.dark_pixels < (mark.area + 3) / 4) return 0;

    // Restore dots and accents only immediately above a confirmed stem.
    const int last_y = std::min(h - 1, mark.bottom + std::max(3 * scale, height));
    const int x0 = std::max(0, mark.left - scale);
    const int x1 = std::min(w - 1, mark.right + scale);
    for (int y = mark.bottom + 1; y <= last_y; ++y) {
        const int32_t* row = labels + (size_t)y * w;
        for (int x = x0; x <= x1; ++x) {
            const int id = row[x];
            if (!id || !belongs_to_confirmed_line(id, components, parents)) continue;
            const auto& stem = components[id];
            if (stem.top > mark.bottom && stem.bottom - stem.top + 1 >= 2 * height) return parents[id];
        }
    }
    return 0;
}

static int recover_text_components(const uint8_t* image, int width, int height, float scale_inv,
                                   const float* background, const uint8_t* anchors,
                                   uint8_t* candidates, int32_t* labels, float* intensity,
                                   uint8_t* text, int scale, int threads) {
    const int h = (height + 1) / 2, w = (width + 1) / 2;
    sd::parallel_for_rows(h, threads, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* upper = image + (size_t)(2 * y) * width;
            const uint8_t* lower = image + (size_t)std::min(2 * y + 1, height - 1) * width;
            for (int x = 0; x < w; ++x) {
                const int left = 2 * x;
                const int right = std::min(left + 1, width - 1);
                const size_t i = (size_t)y * w + x;
                const int sum = upper[left] + upper[right] + lower[left] + lower[right];
                const float mean = std::min(sum * (0.25f * scale_inv), 1.0f);
                const float darkest = std::min({upper[left], upper[right], lower[left], lower[right]})
                                      * scale_inv;
                intensity[i] = mean;
                // Keep antialiased cells only when at least one source pixel
                // has enough ink for text rendering.
                const bool candidate = darkest < 0.46f && mean < 0.62f &&
                                       (mean < 0.36f || background[i] - mean > 0.12f);
                candidates[i] = candidate ? (darkest < 0.205f ? 2 : 1) : 0;
            }
        }
    });
    const int count = ccl_rl(candidates, labels, h, w, threads, true);
    if (count <= 0) return count;
    const std::unique_ptr<TextComponent[]> components(
        new (std::nothrow) TextComponent[(size_t)count + 1]);
    const std::unique_ptr<int[]> parents(new (std::nothrow) int[(size_t)count + 1]);
    if (!components || !parents) return -1;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (size_t)y * w + x;
            const int id = labels[i];
            if (!id) continue;
            auto& box = components[id];
            box.left = std::min(box.left, x);
            box.right = std::max(box.right, x);
            box.top = std::min(box.top, y);
            box.bottom = y;
            ++box.area;
            box.anchor_pixels += anchors[i] != 0;
            box.dark_pixels += intensity[i] < 0.35f;
            box.ink_seed_cells += candidates[i] == 2;
        }
    }
    for (int id = 1; id <= count; ++id) {
        auto& box = components[id];
        parents[id] = id;
        const int dx = box.right - box.left + 1;
        const int dy = box.bottom - box.top + 1;
        if (dy < 4 * scale || dy > 55 * scale || dx > 50 * scale ||
            dx > 2 * dy || box.area < 5 * scale * scale ||
            (2 * dx >= dy && 4 * (int64_t)box.area >= 3 * (int64_t)dx * dy)) continue;
        // A text line on light paper has exposed background close to the
        // glyph; dark detail inside a continuous-tone region usually doesn't.
        const int paper_reach = std::max(2 * scale, dy / 6);
        const auto has_paper = [&](int edge, int direction) {
            for (int step = 1; step <= paper_reach; ++step) {
                const int y = edge + direction * step;
                if (y < 0 || y >= h) break;
                int light = 0;
                for (int x = box.left; x <= box.right; ++x) {
                    light += intensity[(size_t)y * w + x] > 0.91f;
                }
                if (light * 2 >= dx) return true;
            }
            return false;
        };
        const bool paper_above = has_paper(box.top, -1);
        const bool paper_below = has_paper(box.bottom, 1);
        box.plausible = paper_above && paper_below;
        box.anchor = (paper_above || paper_below) &&
                     box.anchor_pixels >= (box.area + 3) / 4 &&
                     box.dark_pixels >= (box.area + 3) / 4;
    }
    // Link separate glyph candidates along each line. A candidate may have
    // no baseline text pixels of its own if the halftone pass rejected it.
    for (int y = 0; y < h; ++y) {
        const int32_t* row = labels + (size_t)y * w;
        int previous = 0;
        for (int x = 0; x < w; ++x) {
            const int id = row[x];
            if (id == 0 || id == previous) continue;
            const auto& box = components[id];
            if (!box.plausible && !box.anchor) continue;
            if (previous && in_same_text_line(components[previous], box, scale)) {
                const int left = uf_find(parents.get(), previous);
                const int right = uf_find(parents.get(), id);
                if (left != right) parents[std::max(left, right)] = std::min(left, right);
            }
            previous = id;
        }
    }
    parents[0] = 0;
    for (int id = 1; id <= count; ++id) {
        parents[id] = uf_find(parents.get(), id);
        auto& line = components[parents[id]];
        line.line_components += components[id].plausible || components[id].anchor;
        if (components[id].plausible) {
            line.line_ink_seed_cells += components[id].ink_seed_cells;
            line.line_seeded_components += components[id].ink_seed_cells != 0;
        }
        line.line_has_anchor = line.line_has_anchor || components[id].anchor;
    }
    for (int id = 1; id <= count; ++id) {
        auto& box = components[id];
        const int line = parents[id];
        const bool confirmed = belongs_to_confirmed_line(id, components.get(), parents.get());
        const int stem_line = confirmed ? 0
            : detached_text_mark_line(box, components.get(), parents.get(), labels, w, h, scale);
        box.recover = confirmed || stem_line != 0;
        box.tone_line = box.plausible && components[line].line_components >= 4 ? line : stem_line;
    }

    // Estimate stroke tone at full resolution, excluding light paper and edge
    // samples. Compare the lower quartile with the gray range using only the
    // counts at its bounds; a few very dark pixels cannot set the line's tone.
    for (int y = 0; y < h; ++y) {
        const int32_t* row = labels + static_cast<size_t>(y) * w;
        const uint8_t* upper = image + static_cast<size_t>(2 * y) * width;
        const uint8_t* lower = 2 * y + 1 < height ? upper + width : nullptr;
        for (int x = 0; x < w; ++x) {
            const int line = components[row[x]].tone_line;
            if (!line) continue;
            auto& stats = components[line];
            const auto collect = [&](uint8_t value) {
                if (value >= 180 || value * scale_inv >= 0.67f) return;
                const float tone = (value & ~3) * scale_inv;
                ++stats.tone_samples;
                stats.below_gray += tone < 0.215f;
                stats.through_gray += tone <= 0.52f;
            };
            const int left = 2 * x;
            const bool pair = left + 1 < width;
            collect(upper[left]);
            if (pair) collect(upper[left + 1]);
            if (lower) {
                collect(lower[left]);
                if (pair) collect(lower[left + 1]);
            }
        }
    }
    for (int id = 1; id <= count; ++id) {
        auto& stats = components[id];
        const size_t quartile = (stats.tone_samples + 3) / 4;
        stats.preserve_gray = stats.tone_samples >= 12 &&
                              stats.below_gray < quartile && stats.through_gray >= quartile;
    }

    // Reserve gray glyphs and their immediate edges for dithering. A glyph
    // belonging to another line keeps its own rendering decision.
    constexpr uint8_t unassigned = 0, other_line = 1, gray_line = 2;
    sd::parallel_for_rows(h, threads, [&](int y0, int y1) {
        for (size_t i = (size_t)y0 * w; i < (size_t)y1 * w; ++i) {
            const int line = components[labels[i]].tone_line;
            candidates[i] = line == 0 ? unassigned
                                      : (components[line].preserve_gray ? gray_line : other_line);
        }
    });
    sd::parallel_for_rows(h, threads, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t i = (size_t)y * w + x;
                if (components[labels[i]].recover) text[i] = 1;
                if (!text[i] || candidates[i] == other_line) continue;
                if (candidates[i] == gray_line) {
                    text[i] = 0;
                    continue;
                }
                const int left = std::max(0, x - 1);
                const int right = std::min(w - 1, x + 1);
                for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1); ++yy) {
                    if (memchr(candidates + (size_t)yy * w + left, gray_line, right - left + 1)) {
                        text[i] = 0;
                        break;
                    }
                }
            }
        }
    });
    return 0;
}

extern "C" SD_API int sd_build_rlsa_mask(const uint8_t* img_u8, uint8_t* tm_half_out, int width, int height, float p_white_inv, int scale_factor, int max_threads) {
    if (!img_u8 || !tm_half_out || width <= 0 || height <= 0) return -1;

    int nthr = sd::resolve_threads(max_threads);
    uint8_t* out_tm = tm_half_out;
    int s = (scale_factor < 1) ? 1 : scale_factor;
    int hh = (height + 1) / 2;
    int hw = (width + 1) / 2;
    int qh = (hh + 1) / 2;
    int qw = (hw + 1) / 2;
    size_t nh = (size_t)hh * hw;
    size_t nq = (size_t)qh * qw;

    size_t sz_f32_h = align64(nh * sizeof(float));
    size_t sz_i32_h = align64(nh * sizeof(int32_t));
    size_t sz_i32_q = align64(nq * sizeof(int32_t));
    size_t sz_u8_h  = align64(nh);
    size_t sz_u8_q  = align64(nq);

    size_t total_bytes = 3 * sz_f32_h + sz_i32_h + sz_i32_q + 6 * sz_u8_h + 3 * sz_u8_q;
    uint8_t* arena = (uint8_t*)malloc(total_bytes);
    if (!arena) {
        memset(out_tm, 0, nh);
        return -1;
    }

    int rc = 0;
    uint8_t* ptr = arena;
    float*   img_h    = (float*)ptr;   ptr += sz_f32_h;
    float*   local_bg = (float*)ptr;   ptr += sz_f32_h;
    float*   gauss_tm = (float*)ptr;   ptr += sz_f32_h;
    int32_t* lbl_h    = (int32_t*)ptr; ptr += sz_i32_h;
    int32_t* lbl_q    = (int32_t*)ptr; ptr += sz_i32_q;
    uint8_t* ht_h     = ptr;           ptr += sz_u8_h;
    uint8_t* body_h   = ptr;           ptr += sz_u8_h;
    uint8_t* core_h   = ptr;           ptr += sz_u8_h;
    uint8_t* char_h   = ptr;           ptr += sz_u8_h;
    uint8_t* stand_h  = ptr;           ptr += sz_u8_h;
    uint8_t* tmp_h    = ptr;           ptr += sz_u8_h;
    uint8_t* buf_q1   = ptr;           ptr += sz_u8_q;
    uint8_t* buf_q2   = ptr;           ptr += sz_u8_q;
    uint8_t* dom_q    = ptr;

    float scale_inv = p_white_inv / 255.0f;
    sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            const uint8_t* sr = img_u8 + (size_t)(y * 2) * width;
            float* dr = img_h + (size_t)y * hw;
            for (int x = 0; x < hw; x++) {
                float v = (float)sr[x * 2] * scale_inv;
                if (v > 1.0f) v = 1.0f;
                dr[x] = v;
            }
        }
    });

    for (int y = 0; y < qh; y++) {
        const float* sr = img_h + (size_t)(y * 2) * hw;
        uint8_t* mq = buf_q1 + (size_t)y * qw;
        uint8_t* dq = dom_q  + (size_t)y * qw;
        for (int x = 0; x < qw; x++) {
            float v = sr[x * 2];
            mq[x] = (v > 0.19f && v < 0.86f) ? 1 : 0;
            dq[x] = (v > 0.04f && v < 0.94f) ? 1 : 0;
        }
    }
    erode_1d_h(buf_q1, buf_q2, qh, qw, 3 * s, nthr);
    erode_1d_v(buf_q2, buf_q1, qh, qw, 3 * s, nthr);

    int n_qcomp = ccl_rl(dom_q, lbl_q, qh, qw, nthr);
    if (n_qcomp < 0) {
        memset(out_tm, 0, nh);
        free(arena);
        return -1;
    }
    memset(buf_q2, 0, nq);
    if (n_qcomp > 0) {
        uint8_t* has_seed = (uint8_t*)calloc((size_t)n_qcomp + 1, 1);
        if (!has_seed) {
            memset(out_tm, 0, nh);
            free(arena);
            return -1;
        }
        for (size_t i = 0; i < nq; i++) {
            if (buf_q1[i] && lbl_q[i]) has_seed[lbl_q[i]] = 1;
        }
        for (size_t i = 0; i < nq; i++) buf_q2[i] = has_seed[lbl_q[i]];
        free(has_seed);
    }
    dilate_1d_h(buf_q2, buf_q1, qh, qw, 4 * s, nthr);
    dilate_1d_v(buf_q1, buf_q2, qh, qw, 4 * s, nthr);

    sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            const uint8_t* sq = buf_q2 + (size_t)(y >> 1) * qw;
            uint8_t* dh = ht_h + (size_t)y * hw;
            for (int x = 0; x < hw; x++) dh[x] = sq[x >> 1];
        }
    });

    gaussian_sep_f32_fast(img_h, gauss_tm, local_bg, hh, hw, 2.5f * (float)s, nthr);

    sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            const float* ih = img_h + (size_t)y * hw;
            const float* bg = local_bg + (size_t)y * hw;
            const uint8_t* ht = ht_h + (size_t)y * hw;
            uint8_t* cr = core_h + (size_t)y * hw;
            uint8_t* br = body_h + (size_t)y * hw;
            for (int x = 0; x < hw; x++) {
                float v = ih[x];
                float b = bg[x];
                uint8_t no_ht = (ht[x] == 0) ? 1 : 0;
                // Hysterese: sicherer Textkern (cr) + weicherer Kandidat fuer zusammenhaengende Glyphen
                cr[x] = (no_ht && v < 0.22f && (b - v) > 0.08f && b > 0.32f) ? 1 : 0;
                uint8_t weak_cand = (no_ht && v < 0.34f && (b - v) > 0.05f && b > 0.28f) ? 1 : 0;
                br[x] = (no_ht && (weak_cand || (v < 0.42f && b > 0.30f))) ? 1 : 0;
            }
        }
    });

    int n_obj = ccl_rl(body_h, lbl_h, hh, hw, nthr);
    if (n_obj < 0) {
        memset(out_tm, 0, nh);
        free(arena);
        return -1;
    }
    if (n_obj == 0) {
        memset(out_tm, 0, nh);
        memset(char_h, 0, nh);
    } else {
        size_t nc = (size_t)n_obj + 1;
        uint8_t* has_core = (uint8_t*)calloc(nc, 1);
        int* areas = (int*)calloc(nc, sizeof(int));
        int* min_y = (int*)malloc(nc * sizeof(int));
        int* max_y = (int*)malloc(nc * sizeof(int));
        int* min_x = (int*)malloc(nc * sizeof(int));
        int* max_x = (int*)malloc(nc * sizeof(int));
        uint8_t* keep_c = (uint8_t*)calloc(nc, 1);
        uint8_t* keep_s = (uint8_t*)calloc(nc, 1);

        if (!has_core || !areas || !min_y || !max_y || !min_x || !max_x || !keep_c || !keep_s) {
            memset(out_tm, 0, nh);
            rc = -1;
        } else {
            for (int i = 0; i <= n_obj; i++) {
                min_y[i] = hh; max_y[i] = -1;
                min_x[i] = hw; max_x[i] = -1;
            }
            for (int y = 0; y < hh; y++) {
                const int32_t* lr = lbl_h + (size_t)y * hw;
                const uint8_t* cr = core_h + (size_t)y * hw;
                for (int x = 0; x < hw; x++) {
                    int id = lr[x];
                    if (id) {
                        areas[id]++;
                        if (cr[x]) has_core[id] = 1;
                        if (y < min_y[id]) min_y[id] = y;
                        if (y > max_y[id]) max_y[id] = y;
                        if (x < min_x[id]) min_x[id] = x;
                        if (x > max_x[id]) max_x[id] = x;
                    }
                }
            }
            int s2 = s * s;
            int min_a = 2 * s2, max_a = 3800 * s2;
            int max_dy = 90 * s, max_dx = 200 * s;
            int sa_min_a = 6 * s2, sa_max_a = 600 * s2;
            int sa_min_dy = 5 * s, sa_max_dy = 45 * s;
            int sa_min_dx = 2 * s, sa_max_dx = 45 * s;

            for (int id = 1; id <= n_obj; id++) {
                if (!has_core[id]) continue;
                int dy = max_y[id] - min_y[id] + 1;
                int dx = max_x[id] - min_x[id] + 1;
                int area = areas[id];
                if (area >= min_a && area <= max_a && dy <= max_dy && dx <= max_dx) {
                    keep_c[id] = 1;
                    if (area >= sa_min_a && area <= sa_max_a &&
                        dy >= sa_min_dy && dy <= sa_max_dy &&
                        dx >= sa_min_dx && dx <= sa_max_dx) {
                        keep_s[id] = 1;
                    }
                }
            }
            sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
                for (int y = _r0; y < _r1; ++y) {
                    const int32_t* lr = lbl_h + (size_t)y * hw;
                    uint8_t* ch = char_h + (size_t)y * hw;
                    uint8_t* st = stand_h + (size_t)y * hw;
                    for (int x = 0; x < hw; x++) {
                        int id = lr[x];
                        ch[x] = keep_c[id];
                        st[x] = keep_s[id];
                    }
                }
            });

            if (n_obj > 0) {
                uint8_t* obj_has_core = (uint8_t*)calloc((size_t)n_obj + 1, 1);
                if (obj_has_core) {
                    for (size_t i = 0; i < nh; i++) {
                        int oid = lbl_h[i];
                        if (oid && core_h[i]) obj_has_core[oid] = 1;
                    }
                    sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
                        for (int y = _r0; y < _r1; ++y) {
                            const int32_t* lr = lbl_h + (size_t)y * hw;
                            const float* ih = img_h + (size_t)y * hw;
                            const float* bg = local_bg + (size_t)y * hw;
                            const uint8_t* ht = ht_h + (size_t)y * hw;
                            uint8_t* ch = char_h + (size_t)y * hw;
                            for (int x = 0; x < hw; x++) {
                                int oid = lr[x];
                                if (!ch[x] && oid && obj_has_core[oid] && ht[x] == 0) {
                                    float v = ih[x]; float b = bg[x];
                                    if (v < 0.32f && (b - v) > 0.06f && b > 0.28f) ch[x] = 1;
                                }
                            }
                        }
                    });
                    free(obj_has_core);
                }
            }
            dilate_1d_h(char_h, tmp_h, hh, hw, 20 * s, nthr);
            dilate_1d_v(tmp_h, body_h, hh, hw, 3 * s, nthr);

            int n_w = ccl_rl(body_h, lbl_h, hh, hw, nthr);
            if (n_w < 0) {
                memset(out_tm, 0, nh);
                rc = -1;
            } else if (n_w > 0) {
                    int* aw = (int*)calloc((size_t)n_w + 1, sizeof(int));
                    int* wc = (int*)calloc((size_t)n_w + 1, sizeof(int));
                    uint8_t* vw = (uint8_t*)calloc((size_t)n_w + 1, 1);
                    if (!aw || !wc || !vw) {
                        memset(out_tm, 0, nh);
                        rc = -1;
                    } else {
                        for (size_t i = 0; i < nh; i++) {
                            int wid = lbl_h[i];
                            if (wid) {
                                aw[wid]++;
                                if (char_h[i]) wc[wid]++;
                            }
                        }
                        int min_wa = 8 * s2;
                        for (int id = 1; id <= n_w; id++) {
                            if (aw[id] >= min_wa && (wc[id] * 10 >= aw[id] * 3)) vw[id] = 1;
                        }
                        sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
                            for (int y = _r0; y < _r1; ++y) {
                                const int32_t* lr = lbl_h + (size_t)y * hw;
                                const uint8_t* ch = char_h + (size_t)y * hw;
                                const uint8_t* st = stand_h + (size_t)y * hw;
                                uint8_t* cr = core_h + (size_t)y * hw;
                                for (int x = 0; x < hw; x++) {
                                    int wid = lr[x];
                                    uint8_t word_coh = (wid && vw[wid]) ? 1 : 0;
                                    cr[x] = ((ch[x] && vw[wid]) || st[x] || word_coh) ? 1 : 0;
                                }
                            }
                        });
                    }
                    free(aw); free(wc); free(vw);
            } else {
                memcpy(core_h, stand_h, nh);
            }

            if (rc == 0) {
                dilate_1d_h(core_h, tmp_h, hh, hw, 5 * s, nthr);
                dilate_1d_v(tmp_h, out_tm, hh, hw, 5 * s, nthr);
                sd::parallel_for_rows(hh, nthr, [&](int _r0, int _r1) {
                    for (int y = _r0; y < _r1; ++y) {
                        const uint8_t* ht = ht_h + (size_t)y * hw;
                        uint8_t* om = out_tm + (size_t)y * hw;
                        for (int x = 0; x < hw; x++) {
                            const uint8_t* ch_out = char_h + (size_t)y * hw;
                            const uint8_t* st_out = stand_h + (size_t)y * hw;
                            if (ht[x] && !ch_out[x] && !st_out[x]) om[x] = 0;
                        }
                    }
                });
            }
        }
        free(has_core); free(areas); free(min_y); free(max_y);
        free(min_x); free(max_x); free(keep_c); free(keep_s);
    }
    // The original mask supplies anchors. Recovery can add individual glyphs
    // to confirmed lines even where the earlier halftone pass rejected them.
    if (rc == 0) {
        rc = recover_text_components(img_u8, width, height, scale_inv, local_bg, char_h,
                                     tmp_h, lbl_h, img_h, out_tm, s, nthr);
        if (rc != 0) memset(out_tm, 0, nh);
    }
    free(arena);
    return rc;
}


/* =========================================================================
 * TEIL 2: DITHERING + BAYER4 + TEXT-DE-ALIASING + EDGE-CLEANER + DBS
 * ========================================================================= */

static inline void unpack_row_01(const uint8_t* packed_row, uint8_t* dst, int width) {
    for (int x = 0; x < width; x++) {
        dst[x] = (packed_row[x >> 3] >> (7 - (x & 7))) & 1;
    }
}

static inline void pack_row_01(const uint8_t* src, uint8_t* packed_row, int width) {
    uint8_t byte_acc = 0;
    for (int x = 0; x < width; x++) {
        if (src[x]) byte_acc |= (uint8_t)(0x80 >> (x & 7));
        if ((x & 7) == 7 || x == width - 1) {
            packed_row[x >> 3] = byte_acc;
            byte_acc = 0;
        }
    }
}

static inline int row_has_text(const uint8_t* tm_row, int tm_w) {
    for (int i = 0; i < tm_w; i++) {
        if (tm_row[i]) return 1;
    }
    return 0;
}

static inline int local_clump_cost_u8(const uint8_t* b, int w, int y, int x) {
    int cost = 0;
    for (int yy = y - 1; yy <= y + 1; yy++) {
        const uint8_t* rm1 = b + (size_t)(yy - 1) * w;
        const uint8_t* r0  = b + (size_t)yy * w;
        const uint8_t* rp1 = b + (size_t)(yy + 1) * w;
        for (int xx = x - 1; xx <= x + 1; xx++) {
            if (r0[xx] == 0) {
                if (rm1[xx] == 0 && rp1[xx] == 0) cost += 1;
                if (r0[xx - 1] == 0 && r0[xx + 1] == 0) cost += 2;
                if (rp1[xx] == 0 && r0[xx + 1] == 0 && rp1[xx + 1] == 0) cost += 3;
            }
        }
    }
    return cost;
}

static void run_constrained_dbs_c(
    const uint8_t* img_u8, const uint8_t* tm_half, uint8_t* out_packed,
    int width, int height, int tm_w, int tm_h, const float* dither_val_lut, int logical_bands, int threads
) {
    const int row_bytes = (width + 7) >> 3;
    const size_t total = (size_t)width * height;
    uint8_t* row_active   = (uint8_t*)calloc((size_t)height, 1);
    uint8_t* row_need_ce  = (uint8_t*)calloc((size_t)height, 1);
    uint8_t* row_need_ce7 = (uint8_t*)calloc((size_t)height, 1);
    uint8_t* row_need_e0  = (uint8_t*)calloc((size_t)height, 1);
    int iter, pass;

    if (!row_active || !row_need_ce || !row_need_ce7 || !row_need_e0) {
        free(row_active); free(row_need_ce); free(row_need_ce7); free(row_need_e0);
        return;
    }

    std::atomic<int> _red_any_active{0};
    sd::parallel_for_rows((height - 6) - (5), threads, [&](int _r0, int _r1) {
        int local_active = 0;
        for (int y = (5) + _r0; y < (5) + _r1; ++y) {
            int yh = y >> 1;
            if (yh >= tm_h) yh = tm_h - 1;
            const uint8_t* tm_row = tm_half + (size_t)yh * tm_w;
            const uint8_t* ir = img_u8 + (size_t)y * width;
            for (int x = 5; x < width - 6; x++) {
                int xh = x >> 1;
                if (xh >= tm_w) xh = tm_w - 1;
                if (tm_row[xh]) continue;
                float r_val = dither_val_lut[ir[x]];
                if (r_val > 0.06f && r_val < 0.94f) {
                    row_active[y] = 1;
                    local_active = 1;
                    break;
                }
            }
        }
        if (local_active) _red_any_active.store(1, std::memory_order_relaxed);
    });
    int any_active = _red_any_active.load(std::memory_order_relaxed);

    if (!any_active) {
        free(row_active); free(row_need_ce); free(row_need_ce7); free(row_need_e0);
        return;
    }

    for (int y = 0; y < height; y++) {
        if (!row_active[y]) continue;
        int c0 = (y - 5 < 0) ? 0 : (y - 5);
        int c1 = (y + 5 >= height) ? (height - 1) : (y + 5);
        for (int yy = c0; yy <= c1; yy++) row_need_ce[yy] = 1;
        int c7_0 = (y - 7 < 0) ? 0 : (y - 7);
        int c7_1 = (y + 7 >= height) ? (height - 1) : (y + 7);
        for (int yy = c7_0; yy <= c7_1; yy++) row_need_ce7[yy] = 1;
        int e_lo = (y - 9 < 0) ? 0 : (y - 9);
        int e_hi = (y + 9 >= height) ? (height - 1) : (y + 9);
        for (int yy = e_lo; yy <= e_hi; yy++) row_need_e0[yy] = 1;
    }

    uint8_t* b = (uint8_t*)malloc(total);
    float* e0  = (float*)malloc(total * sizeof(float));
    float* tmp = (float*)malloc(total * sizeof(float));
    float* ce  = (float*)malloc(total * sizeof(float));

    if (!b || !e0 || !tmp || !ce) {
        free(b); free(e0); free(tmp); free(ce);
        free(row_active); free(row_need_ce); free(row_need_ce7); free(row_need_e0);
        return;
    }

    sd::parallel_for_rows(height, threads, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            if (!row_need_e0[y]) continue;
            uint8_t* br = b + (size_t)y * width;
            const uint8_t* ir = img_u8 + (size_t)y * width;
            float* er = e0 + (size_t)y * width;
            unpack_row_01(out_packed + (size_t)y * row_bytes, br, width);
            for (int x = 0; x < width; x++) {
                er[x] = (float)br[x] - dither_val_lut[ir[x]];
            }
        }
    });

    for (iter = 0; iter < 2; iter++) {
        const float* src = (iter == 0) ? e0 : ce;
        const uint8_t* mask_h = (iter == 0) ? row_need_e0 : row_need_ce7;
        const uint8_t* mask_v = (iter == 0) ? row_need_ce7 : row_need_ce;
        sd::parallel_for_rows(height, threads, [&](int _r0, int _r1) {
            for (int y = _r0; y < _r1; ++y) {
                if (!mask_h[y]) continue;
                const float* sr = src + (size_t)y * width;
                float* tr = tmp + (size_t)y * width;
                const auto filter = [&](int x) {
                    float acc = 0.0f;
                    for (int k = -2; k <= 2; k++)
                        acc += sr[std::clamp(x + k, 0, width - 1)] * DBS_G1D[k + 2];
                    tr[x] = acc;
                };
                for (int x = 0; x < 2; ++x) filter(x);
                for (int x = 2; x < width - 2; ++x) {
                    float acc = 0.0f;
                    for (int k = -2; k <= 2; k++) acc += sr[x + k] * DBS_G1D[k + 2];
                    tr[x] = acc;
                }
                for (int x = width - 2; x < width; ++x) filter(x);
            }
        });
        sd::parallel_for_rows(height, threads, [&](int _r0, int _r1) {
            for (int y = _r0; y < _r1; ++y) {
                if (!mask_v[y]) continue;
                float* dr = ce + (size_t)y * width;
                std::fill_n(dr, width, 0.0f);
                for (int k = -2; k <= 2; ++k) {
                    const float* sr = tmp + (size_t)std::clamp(y + k, 0, height - 1) * width;
                    const float weight = DBS_G1D[k + 2];
                    for (int x = 0; x < width; ++x) dr[x] += sr[x] * weight;
                }
            }
        });
    }

    const float c00 = DBS_C[4][4];
    const float c01 = DBS_C[4][5];
    const float base_dE = 2.0f * (c00 - c01);

    const int dbs_y0 = 5;
    const int dbs_y1 = height - 6;
    const int dbs_rows = dbs_y1 - dbs_y0;
    const int eff_bands = std::clamp(dbs_rows / 24, 1, logical_bands);
    const int n_phases = (eff_bands > 1) ? 2 : 1;

    for (pass = 0; pass < 2; pass++) {
        for (int phase = 0; phase < n_phases; ++phase) {
            sd::parallel_for_jobs(eff_bands, threads, [&](int bi) {
                int by0 = dbs_y0 + static_cast<int>(static_cast<int64_t>(bi) * dbs_rows / eff_bands);
                int by1 = dbs_y0 + static_cast<int>(static_cast<int64_t>(bi + 1) * dbs_rows / eff_bands);
                int ym  = (by0 + by1) / 2;
                int ys  = (n_phases == 1) ? by0 : ((phase == 0) ? by0 : ym);
                int ye  = (n_phases == 1) ? by1 : ((phase == 0) ? ym  : by1);

                for (int yy = ys; yy < ye; yy++) {
                    if (!row_active[yy]) continue;

                    int yh = yy >> 1;
                    if (yh >= tm_h) yh = tm_h - 1;
                    int yh_next = (yy + 1) >> 1;
                    if (yh_next >= tm_h) yh_next = tm_h - 1;
                    const uint8_t* tm_row = tm_half + (size_t)yh * tm_w;
                    const uint8_t* tm_next_row = tm_half + (size_t)yh_next * tm_w;
                    const uint8_t* ir = img_u8 + (size_t)yy * width;
                    const uint8_t* ir_next = img_u8 + (size_t)(yy + 1) * width;
                    uint8_t* br = b + (size_t)yy * width;
                    uint8_t* br_next = b + (size_t)(yy + 1) * width;

                    for (int x = 5; x < width - 6; x++) {
                        int xh = x >> 1;
                        if (xh >= tm_w) xh = tm_w - 1;
                        if (tm_row[xh]) continue;

                        float r_val = dither_val_lut[ir[x]];
                        if (r_val <= 0.06f || r_val >= 0.94f) continue;

                        uint8_t v0 = br[x];
                        uint8_t v1 = br[x + 1];
                        if (v0 != v1) {
                            int xh1 = (x + 1) >> 1;
                            if (xh1 >= tm_w) xh1 = tm_w - 1;
                            float r1 = dither_val_lut[ir[x + 1]];
                            if (!tm_row[xh1] && r1 > 0.06f && r1 < 0.94f) {
                                float a0 = (float)((int)v1 - (int)v0);
                                float dE = base_dE + 2.0f * a0 * (ce[(size_t)yy * width + x] - ce[(size_t)yy * width + x + 1]);
                                if (dE < -1e-5f) {
                                    int ok = 1;
                                    if (r_val > 0.35f && r_val < 0.85f) {
                                        int cb = local_clump_cost_u8(b, width, yy, x) + local_clump_cost_u8(b, width, yy, x + 1);
                                        br[x] = v1; br[x + 1] = v0;
                                        int ca = local_clump_cost_u8(b, width, yy, x) + local_clump_cost_u8(b, width, yy, x + 1);
                                        if (ca > cb) {
                                            br[x] = v0; br[x + 1] = v1;
                                            ok = 0;
                                        }
                                    } else {
                                        br[x] = v1; br[x + 1] = v0;
                                    }
                                    if (ok) {
                                        for (int dy = -4; dy <= 4; dy++) {
                                            float* cer = ce + (size_t)(yy + dy) * width;
                                            const float* crow = DBS_C[dy + 4];
                                            for (int dx = -4; dx <= 4; dx++) {
                                                float dv = a0 * crow[dx + 4];
                                                cer[x + dx]     += dv;
                                                cer[x + 1 + dx] -= dv;
                                            }
                                        }
                                        continue;
                                    }
                                }
                            }
                        }
                        uint8_t v2 = br_next[x];
                        if (v0 != v2) {
                            float r2 = dither_val_lut[ir_next[x]];
                            if (!tm_next_row[xh] && r2 > 0.06f && r2 < 0.94f) {
                                float a0 = (float)((int)v2 - (int)v0);
                                float dE = base_dE + 2.0f * a0 * (ce[(size_t)yy * width + x] - ce[(size_t)(yy + 1) * width + x]);
                                if (dE < -1e-5f) {
                                    int ok = 1;
                                    if (r_val > 0.35f && r_val < 0.85f) {
                                        int cb = local_clump_cost_u8(b, width, yy, x) + local_clump_cost_u8(b, width, yy + 1, x);
                                        br[x] = v2; br_next[x] = v0;
                                        int ca = local_clump_cost_u8(b, width, yy, x) + local_clump_cost_u8(b, width, yy + 1, x);
                                        if (ca > cb) {
                                            br[x] = v0; br_next[x] = v2;
                                            ok = 0;
                                        }
                                    } else {
                                        br[x] = v2; br_next[x] = v0;
                                    }
                                    if (ok) {
                                        for (int dy = -4; dy <= 4; dy++) {
                                            float* cer0 = ce + (size_t)(yy + dy) * width;
                                            float* cer1 = ce + (size_t)(yy + 1 + dy) * width;
                                            const float* crow = DBS_C[dy + 4];
                                            for (int dx = -4; dx <= 4; dx++) {
                                                float dv = a0 * crow[dx + 4];
                                                cer0[x + dx] += dv;
                                                cer1[x + dx] -= dv;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            });
        }
    }

    sd::parallel_for_rows(height, threads, [&](int _r0, int _r1) {
        for (int y = _r0; y < _r1; ++y) {
            if (!row_active[y] && (y == 0 || !row_active[y - 1])) continue;
            pack_row_01(b + (size_t)y * width, out_packed + (size_t)y * row_bytes, width);
        }
    });

    free(b); free(e0); free(tmp); free(ce);
    free(row_active); free(row_need_ce); free(row_need_ce7); free(row_need_e0);
}

// A text mask also covers the margins around glyphs. Reuse an existing
// dither dot there only when the source has evidence of a gray background.
static inline bool keep_gray_background_dot(const uint8_t* row, const uint8_t* prev,
                                            const uint8_t* next, int x, int width) {
    const int gray = row[x];
    if (gray < 180 || gray >= 245) return false;

    const int left = std::max(0, x - 1);
    const int right = std::min(width - 1, x + 1);
    const int darkest = std::min({prev[left], prev[x], prev[right], row[left],
                                  row[right], next[left], next[x], next[right]});
    if (gray - darkest <= 28) return true;
    if (gray - darkest > 95) return false;

    // Require a continuous light-gray area before letting dots approach a
    // stroke more closely. Plain paper beside an antialiased edge vetoes it.
    const int start = std::max(0, x - 20);
    const int end = std::min(width, x + 21);
    const int count = 3 * (end - start);
    int gray_count = 0;
    int near_white_count = 0;
    for (const uint8_t* scanline : {prev, row, next}) {
        for (int i = start; i < end; ++i) {
            const int sample = scanline[i];
            gray_count += sample >= 180 && sample < 245;
            near_white_count += sample >= 250;
        }
    }
    return gray_count * 100 >= 52 * count && near_white_count * 100 <= 4 * count;
}

static inline void process_row_mode(
    int mode, int width, int y, int height, int write_out,
    const uint8_t* img_row, const uint8_t* row_ym1, const uint8_t* row_yp1,
    const uint8_t* tm_row, int tm_w,
    const float* dither_val_lut,
    float* c_row, float* n_row, uint8_t* packed_row, uint8_t* deferred_dots,
    int64_t text_A, int64_t text_B, int64_t text_C
) {
    uint8_t byte_acc = 0;

    /* Mode 5: 4x4 Ordered Bayer (optimal fuer JBIG2 4x4 Halftone Encoder, kein Error-Buffer) */
    if (mode == 5) {
        if (!write_out) return;
        const float* b_row = BAYER4[y & 3];
        for (int x = 0; x < width; x++) {
            uint8_t raw_u8 = img_row[x];
            int xh = x >> 1;
            if (xh >= tm_w) xh = tm_w - 1;
            int is_white;

            if (tm_row[xh]) {
                int xm1 = (x > 0) ? (x - 1) : 0;
                int xp1 = (x + 1 < width) ? (x + 1) : (width - 1);
                int64_t sum_nb = row_ym1[xm1] + row_ym1[x] + row_ym1[xp1]
                               + img_row[xm1] + ((int64_t)raw_u8 << 2) + img_row[xp1]
                               + row_yp1[xm1] + row_yp1[x] + row_yp1[xp1];
                int64_t diff_nb = ((int64_t)raw_u8 * 12) - sum_nb;
                if (diff_nb > -72 && diff_nb < 72) {
                    is_white = ((int64_t)raw_u8 * (text_A - 12 * text_B) >= text_C);
                } else {
                    is_white = ((int64_t)raw_u8 * text_A - sum_nb * text_B >= text_C);
                }
                if (is_white && !(dither_val_lut[raw_u8] >= b_row[x & 3]) &&
                    keep_gray_background_dot(img_row, row_ym1, row_yp1, x, width)) {
                    is_white = 0;
                }
            } else {
                is_white = (dither_val_lut[raw_u8] >= b_row[x & 3]);
            }

            if (is_white) {
                byte_acc |= (uint8_t)(0x80 >> (x & 7));
            }
            if ((x & 7) == 7 || x == width - 1) {
                packed_row[x >> 3] = byte_acc;
                byte_acc = 0;
            }
        }
        return;
    }

    for (int x = 0; x < width; x++) {
        uint8_t raw_u8 = img_row[x];
        float orig = dither_val_lut[raw_u8];
        float old  = orig + c_row[x];

        float new_val = (old >= 0.5f) ? 1.0f : 0.0f;
        float err = old - new_val;

        if (mode == 0) {
            c_row[x + 1] += err * (7.0f / 16.0f);
            n_row[x - 1] += err * (3.0f / 16.0f);
            n_row[x]     += err * (5.0f / 16.0f);
            n_row[x + 1] += err * (1.0f / 16.0f);
        } else if (mode == 4) {
            if (raw_u8 >= 8 && raw_u8 <= 245 && x >= 2 && x + 1 < width && y + 1 < height) {
                const float* lut = (err >= 0.0f) ? SIGN_LUT_POS : SIGN_LUT_NEG;
                float a_r   = 9.0f * lut[(int)img_row[x + 1] - (int)raw_u8 + 255];
                float a_bl2 = 1.0f * lut[(int)row_yp1[x - 2] - (int)raw_u8 + 255];
                float a_bl1 = 1.0f * lut[(int)row_yp1[x - 1] - (int)raw_u8 + 255];
                float a_b   = 5.0f * lut[(int)row_yp1[x]     - (int)raw_u8 + 255];
                float inv_ws = err / (a_r + a_bl2 + a_bl1 + a_b);
                c_row[x + 1] += a_r   * inv_ws;
                n_row[x - 2] += a_bl2 * inv_ws;
                n_row[x - 1] += a_bl1 * inv_ws;
                n_row[x]     += a_b   * inv_ws;
            } else {
                float inv_ws = err * 0.0625f;
                c_row[x + 1] += 9.0f * inv_ws;
                n_row[x - 2] += 1.0f * inv_ws;
                n_row[x - 1] += 1.0f * inv_ws;
                n_row[x]     += 5.0f * inv_ws;
            }
        } else if (mode == 1) {
            c_row[x + 1] += err * (8.0f / 32.0f);
            c_row[x + 2] += err * (4.0f / 32.0f);
            n_row[x - 2] += err * (2.0f / 32.0f);
            n_row[x - 1] += err * (4.0f / 32.0f);
            n_row[x]     += err * (8.0f / 32.0f);
            n_row[x + 1] += err * (4.0f / 32.0f);
            n_row[x + 2] += err * (2.0f / 32.0f);
        } else {
            if (raw_u8 >= 8 && raw_u8 <= 245 && x >= 2 && x + 1 < width && y + 1 < height) {
                const float* lut = (err >= 0.0f) ? SIGN_LUT_POS : SIGN_LUT_NEG;
                float a_r   = 9.0f * lut[(int)img_row[x + 1] - (int)raw_u8 + 255];
                float a_bl2 = 1.0f * lut[(int)row_yp1[x - 2] - (int)raw_u8 + 255];
                float a_bl1 = 1.0f * lut[(int)row_yp1[x - 1] - (int)raw_u8 + 255];
                float a_b   = 5.0f * lut[(int)row_yp1[x]     - (int)raw_u8 + 255];
                float inv_ws = err / (a_r + a_bl2 + a_bl1 + a_b);
                c_row[x + 1] += a_r   * inv_ws;
                n_row[x - 2] += a_bl2 * inv_ws;
                n_row[x - 1] += a_bl1 * inv_ws;
                n_row[x]     += a_b   * inv_ws;
            } else {
                float inv_ws = err * 0.0625f;
                c_row[x + 1] += 9.0f * inv_ws;
                n_row[x - 2] += 1.0f * inv_ws;
                n_row[x - 1] += 1.0f * inv_ws;
                n_row[x]     += 5.0f * inv_ws;
            }
        }

        if (write_out) {
            int xh = x >> 1;
            if (xh >= tm_w) xh = tm_w - 1;
            int is_white;

            if (tm_row[xh]) {
                int xm1 = (x > 0) ? (x - 1) : 0;
                int xp1 = (x + 1 < width) ? (x + 1) : (width - 1);
                int64_t sum_nb = row_ym1[xm1] + row_ym1[x] + row_ym1[xp1]
                               + img_row[xm1] + ((int64_t)raw_u8 << 2) + img_row[xp1]
                               + row_yp1[xm1] + row_yp1[x] + row_yp1[xp1];
                int64_t diff_nb = ((int64_t)raw_u8 * 12) - sum_nb;
                if (diff_nb > -72 && diff_nb < 72) {
                    is_white = ((int64_t)raw_u8 * (text_A - 12 * text_B) >= text_C);
                } else {
                    is_white = ((int64_t)raw_u8 * text_A - sum_nb * text_B >= text_C);
                }
                if (is_white && new_val <= 0.5f &&
                    keep_gray_background_dot(img_row, row_ym1, row_yp1, x, width)) {
                    if (deferred_dots) {
                        deferred_dots[x >> 3] |= static_cast<uint8_t>(0x80u >> (x & 7));
                    } else {
                        is_white = 0;
                    }
                }
            } else {
                is_white = (new_val > 0.5f);
            }

            if (is_white) {
                byte_acc |= (uint8_t)(0x80 >> (x & 7));
            }
            if ((x & 7) == 7 || x == width - 1) {
                packed_row[x >> 3] = byte_acc;
                byte_acc = 0;
            }
        }
    }
}

extern "C" SD_API int sd_process_pipeline(const uint8_t* img_u8, const uint8_t* tm_half, uint8_t* out_packed, int width, int height, int tm_w, int tm_h, int mode, float p_white_inv, float p_low_text, float inv_span_text, float gamma_val, float sharpen_val, int clean_edges, int hq_dbs, int max_bands) {
    (void)clean_edges;
    if (!img_u8 || !tm_half || !out_packed || width <= 0 || height <= 0 || tm_w <= 0 || tm_h <= 0) {
        return -1;
    }

    static std::once_flag _sd_lut_once;
    std::call_once(_sd_lut_once, []() { init_luts(); });

    const int row_bytes = (width + 7) >> 3;
    const bool refine_dots = hq_dbs && mode != 5 && width > 16 && height > 16;
    const size_t packed_size = static_cast<size_t>(row_bytes) * height;
    std::unique_ptr<uint8_t, decltype(&free)> deferred_dots(nullptr, &free);
    if (refine_dots) {
        deferred_dots.reset(static_cast<uint8_t*>(calloc(packed_size, 1)));
        if (!deferred_dots) return -1;
    }

    float dither_val_lut[256];
    for (int i = 0; i < 256; i++) {
        float v = ((float)i / 255.0f) * p_white_inv;
        if (v > 1.0f) v = 1.0f;
        else if (v < 0.0f) v = 0.0f;
        if (gamma_val != 1.0f && gamma_val > 0.0f && v > 0.0f && v < 1.0f) {
            v = powf(v, gamma_val);
        }
        dither_val_lut[i] = v;
    }

    const int64_t SCALE = 65536;
    const int64_t text_A = (int64_t)llround((double)(12.0f * (1.0f + sharpen_val)) * (double)SCALE);
    const int64_t text_B = (int64_t)llround((double)sharpen_val * (double)SCALE);
    const double safe_inv_span = (inv_span_text > 1e-6f) ? (double)inv_span_text : 1.0;
    const double rhs = 12.0 * 255.0 * ((double)p_low_text + 0.48 / safe_inv_span);
    const int64_t text_C = (int64_t)llround(rhs * (double)SCALE);

    const int threads = sd::resolve_threads(max_bands);
    // Diffusion starts with a fresh error buffer per band. Keep the boundaries
    // independent of the worker budget so batch size and hardware cannot move the dots.
    const int logical_bands = std::clamp(height / 24, 1, 8);
    std::atomic<int> alloc_err{0};

    sd::parallel_for_jobs(logical_bands, threads, [&](int band_i) {
        int y_start = static_cast<int>(static_cast<int64_t>(band_i) * height / logical_bands);
        int y_end   = static_cast<int>(static_cast<int64_t>(band_i + 1) * height / logical_bands);
        int y_sim_start = (mode == 5) ? y_start : ((y_start >= 12) ? (y_start - 12) : 0);

        float* err_curr = (mode == 5) ? NULL : (float*)calloc((size_t)width + 6, sizeof(float));
        float* err_next = (mode == 5) ? NULL : (float*)calloc((size_t)width + 6, sizeof(float));
        if (mode != 5 && (!err_curr || !err_next)) {
            alloc_err.store(1, std::memory_order_relaxed);
            free(err_curr);
            free(err_next);
            return;
        }
        float* c_row = err_curr ? (err_curr + 3) : NULL;
        float* n_row = err_next ? (err_next + 3) : NULL;

        for (int y = y_sim_start; y < y_end; y++) {
            const uint8_t* img_row = img_u8 + (size_t)y * width;
            const uint8_t* row_ym1 = img_u8 + (size_t)((y > 0) ? (y - 1) : 0) * width;
            const uint8_t* row_yp1 = img_u8 + (size_t)((y + 1 < height) ? (y + 1) : (height - 1)) * width;
            uint8_t* packed_row    = out_packed + (size_t)y * row_bytes;
            int write_out          = (y >= y_start);
            uint8_t* deferred_row  = deferred_dots ? deferred_dots.get() + (size_t)y * row_bytes : nullptr;

            int yh = y >> 1;
            if (yh >= tm_h) yh = tm_h - 1;
            const uint8_t* tm_row = tm_half + (size_t)yh * tm_w;

            if (err_next) memset(err_next, 0, ((size_t)width + 6) * sizeof(float));

            switch (mode) {
                case 0:
                    process_row_mode(0, width, y, height, write_out, img_row, row_ym1, row_yp1, tm_row, tm_w, dither_val_lut, c_row, n_row, packed_row, deferred_row, text_A, text_B, text_C);
                    break;
                case 1:
                    process_row_mode(1, width, y, height, write_out, img_row, row_ym1, row_yp1, tm_row, tm_w, dither_val_lut, c_row, n_row, packed_row, deferred_row, text_A, text_B, text_C);
                    break;
                case 5:
                    process_row_mode(5, width, y, height, write_out, img_row, row_ym1, row_yp1, tm_row, tm_w, dither_val_lut, c_row, n_row, packed_row, deferred_row, text_A, text_B, text_C);
                    break;
                default:
                    process_row_mode(4, width, y, height, write_out, img_row, row_ym1, row_yp1, tm_row, tm_w, dither_val_lut, c_row, n_row, packed_row, deferred_row, text_A, text_B, text_C);
                    break;
            }

            if (err_curr && err_next) {
                float* tmp_ptr = err_curr;
                err_curr = err_next;
                err_next = tmp_ptr;
                c_row = err_curr + 3;
                n_row = err_next + 3;
            }
        }
        free(err_curr);
        free(err_next);
    });

    if (alloc_err.load(std::memory_order_relaxed)) {
        return -1;
    }

    if (refine_dots) {
        run_constrained_dbs_c(img_u8, tm_half, out_packed, width, height, tm_w, tm_h, dither_val_lut, logical_bands, threads);
        // Keep the HQ optimizer's input identical so it cannot move dots
        // or change contours in response to the background correction.
        for (size_t i = 0; i < packed_size; ++i) {
            out_packed[i] &= static_cast<uint8_t>(~deferred_dots.get()[i]);
        }
    }

    return 0;
}


extern "C" SD_API void sd_fast_percentiles_u8(
    const uint8_t* img_u8, int width, int height,
    float p1, float p2, float p3,
    float* out_v1, float* out_v2, float* out_v3
) {
    if (!img_u8 || width <= 0 || height <= 0) {
        if (out_v1) *out_v1 = 0.0f;
        if (out_v2) *out_v2 = 0.0f;
        if (out_v3) *out_v3 = 0.0f;
        return;
    }
    const size_t total = static_cast<size_t>(width) * height;
    constexpr size_t block_size = sizeof(uint64_t);
    const size_t block_end = total / block_size * block_size;
    uint64_t bins[block_size][256]{};
    uint64_t white = 0;
    for (size_t i = 0; i < block_end; i += block_size) {
        uint64_t block;
        std::memcpy(&block, img_u8 + i, sizeof(block));
        if (block == UINT64_MAX) {
            white += block_size;
        } else {
            // Independent counters avoid updating the same bin for adjacent pixels.
            ++bins[0][img_u8[i]];
            ++bins[1][img_u8[i + 1]];
            ++bins[2][img_u8[i + 2]];
            ++bins[3][img_u8[i + 3]];
            ++bins[4][img_u8[i + 4]];
            ++bins[5][img_u8[i + 5]];
            ++bins[6][img_u8[i + 6]];
            ++bins[7][img_u8[i + 7]];
        }
    }
    for (size_t i = block_end; i < total; ++i) ++bins[0][img_u8[i]];
    bins[0][255] += white;

    uint64_t hist[256]{};
    for (int value = 0; value < 256; ++value)
        for (const auto& lane : bins) hist[value] += lane[value];

    auto pick = [&](float p) -> float {
        if (total == 0) return 0.0f;
        if (p < 0.0f) p = 0.0f;
        else if (p > 100.0f) p = 100.0f;
        uint64_t target = (uint64_t)((double)p * 0.01 * (double)(total - 1));
        uint64_t acc = 0;
        for (int v = 0; v < 256; ++v) {
            acc += hist[v];
            if (acc > target) return (float)v;
        }
        return 255.0f;
    };
    if (out_v1) *out_v1 = pick(p1);
    if (out_v2) *out_v2 = pick(p2);
    if (out_v3) *out_v3 = pick(p3);
}

extern "C" SD_API int sd_pack_1bit_if_binary(
    const uint8_t* img_u8, uint8_t* out_packed, int width, int height
) {
    if (!img_u8 || !out_packed || width <= 0 || height <= 0) return 0;
    const size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0; i < n; ++i) {
        uint8_t v = img_u8[i];
        if (v != 0 && v != 255) return 0;
    }
    const int row_bytes = (width + 7) >> 3;
    for (int y = 0; y < height; ++y) {
        const uint8_t* sr = img_u8 + (size_t)y * width;
        uint8_t* dr = out_packed + (size_t)y * row_bytes;
        int x = 0;
        for (int bx = 0; bx < row_bytes; ++bx) {
            uint8_t b = 0;
            for (int bit = 0; bit < 8 && x < width; ++bit, ++x) {
                if (sr[x]) b |= (uint8_t)(0x80u >> bit);
            }
            dr[bx] = b;
        }
    }
    return 1;
}



