#pragma once

#include "sd_parallel.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

namespace sd {

static inline float clipf(float v, float lo, float hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// ============================================================================
// 1. DESKEW (V4: |dy|-Projektion, 3-Tap-Glaettung, Bilineare Rotation)
// ============================================================================
static inline bool deskew_gray(
    std::vector<uint8_t>& gray, int& w, int& h, int max_bands,
    double* out_deg = nullptr, double* out_conf = nullptr
) {
    if (w < 4 || h < 4 || gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
        return false;
    }
    const int s = 4;
    const int dw = std::max(1, w / s);
    const int dh = std::max(1, h / s);
    std::vector<float> small(static_cast<size_t>(dw) * static_cast<size_t>(dh));

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            int sum = 0;
            for (int dy = 0; dy < s; ++dy) {
                const uint8_t* row = gray.data() + static_cast<size_t>(y * s + dy) * w + (x * s);
                for (int dx = 0; dx < s; ++dx) sum += row[dx];
            }
            small[static_cast<size_t>(y) * dw + x] = static_cast<float>(sum) / (s * s);
        }
    }

    const int mx = std::max(1, static_cast<int>(dw * 0.10));
    const int my = std::max(1, static_cast<int>(dh * 0.10));
    const int cw = dw - 2 * mx;
    const int ch = dh - 2 * my;
    if (cw < 32 || ch < 32) return false;

    const int eh = ch - 2;
    const int ew = cw;
    std::vector<float> dy_map(static_cast<size_t>(eh) * ew);
    double dy_sum = 0.0;

    for (int y = 0; y < eh; ++y) {
        const float* r0 = small.data() + static_cast<size_t>(my + y) * dw + mx;
        const float* r2 = small.data() + static_cast<size_t>(my + y + 2) * dw + mx;
        float* out_r = dy_map.data() + static_cast<size_t>(y) * ew;
        for (int x = 0; x < ew; ++x) {
            float v = std::fabs(r2[x] - r0[x]);
            v = clipf(v - 12.0f, 0.0f, 80.0f);
            out_r[x] = v;
            dy_sum += v;
        }
    }
    if ((dy_sum / (eh * ew)) < 0.25) return false;

    auto score_angle = [&](double deg) -> double {
        const double t = std::tan(deg * 3.14159265358979323846 / 180.0);
        const double max_shift = std::fabs((ew * 0.5) * t);
        const int pad = static_cast<int>(std::ceil(max_shift)) + 2;
        const int n_bins = eh + 2 * pad + 2;
        std::vector<double> proj(n_bins, 0.0);

        for (int y = 0; y < eh; ++y) {
            const float* row = dy_map.data() + static_cast<size_t>(y) * ew;
            for (int x = 0; x < ew; ++x) {
                float val = row[x];
                if (val <= 0.0f) continue;
                double xs = static_cast<double>(x) - (ew * 0.5);
                double yf = static_cast<double>(y) - (xs * t) + pad;
                int y0 = static_cast<int>(std::floor(yf));
                double fr = yf - y0;
                proj[y0]     += val * (1.0 - fr);
                proj[y0 + 1] += val * fr;
            }
        }
        std::vector<double> ps(n_bins - 2);
        for (size_t i = 0; i < ps.size(); ++i) {
            ps[i] = 0.25 * proj[i] + 0.50 * proj[i + 1] + 0.25 * proj[i + 2];
        }
        double diff_sq = 0.0;
        for (size_t i = 0; i + 1 < ps.size(); ++i) {
            double d = ps[i + 1] - ps[i];
            diff_sq += d * d;
        }
        return diff_sq;
    };

    double coarse_angles[25];
    double coarse_scores[25];
    int best_ci = 0;
    double max_coarse = -1.0;
    for (int i = 0; i < 25; ++i) {
        coarse_angles[i] = -6.0 + (12.0 * i / 24.0);
        coarse_scores[i] = score_angle(coarse_angles[i]);
        if (coarse_scores[i] > max_coarse) {
            max_coarse = coarse_scores[i];
            best_ci = i;
        }
    }
    double med_arr[25];
    std::memcpy(med_arr, coarse_scores, sizeof(med_arr));
    std::sort(med_arr, med_arr + 25);
    double med_score = med_arr[12] + 1e-9;

    double best_c = coarse_angles[best_ci];
    double fine_min = std::max(-6.0, best_c - 0.6);
    double fine_max = std::min(6.0, best_c + 0.6);
    double best_f = best_c;
    double max_fine = -1.0;
    for (int i = 0; i < 25; ++i) {
        double a = fine_min + ((fine_max - fine_min) * i / 24.0);
        double sc = score_angle(a);
        if (sc > max_fine) {
            max_fine = sc;
            best_f = a;
        }
    }
    double conf = max_fine / med_score;
    if (out_deg) *out_deg = best_f;
    if (out_conf) *out_conf = conf;

    if (conf < 1.80 || std::fabs(best_f) < 0.15 || std::fabs(best_f) > 5.0) {
        return false;
    }

    // score_angle uses yf = y - xs * tan(deg); positive deg tilts downward to the right,
    // so inverse-mapping must sample along +best_f to straighten the line horizontally.
    const double rad = best_f * 3.14159265358979323846 / 180.0;
    const double cos_a = std::cos(rad);
    const double sin_a = std::sin(rad);
    const double cx = w * 0.5;
    const double cy = h * 0.5;

    std::vector<uint8_t> rot(static_cast<size_t>(w) * h, 255);
    parallel_bands(max_bands, [&](int tid, int total_threads) {
        int y_start = (h * tid) / total_threads;
        int y_end   = (h * (tid + 1)) / total_threads;
        for (int y = y_start; y < y_end; ++y) {
            uint8_t* dst_row = rot.data() + static_cast<size_t>(y) * w;
            double dy_c = static_cast<double>(y) - cy;
            for (int x = 0; x < w; ++x) {
                double dx_c = static_cast<double>(x) - cx;
                double src_x = cx + dx_c * cos_a - dy_c * sin_a;
                double src_y = cy + dx_c * sin_a + dy_c * cos_a;
                if (src_x >= 0.0 && src_x < w - 1 && src_y >= 0.0 && src_y < h - 1) {
                    int x0 = static_cast<int>(src_x);
                    int y0 = static_cast<int>(src_y);
                    float fx = static_cast<float>(src_x - x0);
                    float fy = static_cast<float>(src_y - y0);
                    const uint8_t* p0 = gray.data() + static_cast<size_t>(y0) * w + x0;
                    const uint8_t* p1 = p0 + w;
                    float v = (1.0f - fx) * (1.0f - fy) * p0[0] +
                               fx         * (1.0f - fy) * p0[1] +
                              (1.0f - fx) *  fy         * p1[0] +
                               fx         *  fy         * p1[1];
                    dst_row[x] = static_cast<uint8_t>(clipf(v + 0.5f, 0.0f, 255.0f));
                }
            }
        }
    });
    gray.swap(rot);
    return true;
}

// ============================================================================
// 2. CLEAN BORDERS (V5: Lokaler Kontrast, Seedfill, Locher/Klammer, Whiteout)
// ============================================================================
static inline void sliding_max_1d_u8(const uint8_t* src, uint8_t* dst, int len, int stride, int rad, std::vector<int>& dq) {
    if (len <= 0) return;
    dq.resize(static_cast<size_t>(len));
    int head = 0, tail = 0;
    const int prime_end = std::min(len, rad);
    for (int j = 0; j < prime_end; ++j) {
        uint8_t v = src[static_cast<size_t>(j) * stride];
        while (tail > head && src[static_cast<size_t>(dq[tail - 1]) * stride] <= v) --tail;
        dq[tail++] = j;
    }
    for (int i = 0; i < len; ++i) {
        int r_idx = i + rad;
        if (r_idx < len) {
            uint8_t v = src[static_cast<size_t>(r_idx) * stride];
            while (tail > head && src[static_cast<size_t>(dq[tail - 1]) * stride] <= v) --tail;
            dq[tail++] = r_idx;
        }
        int l_bound = i - rad;
        if (head < tail && dq[head] < l_bound) ++head;
        dst[static_cast<size_t>(i) * stride] = src[static_cast<size_t>(dq[head]) * stride];
    }
}

static inline bool clean_borders_gray(
    std::vector<uint8_t>& gray, int w, int h, float dpi_x, float dpi_y, int max_bands = 1
) {
    if (w < 4 || h < 4 || gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
        return false;
    }
    const float dx = (dpi_x > 1.0f) ? dpi_x : 300.0f;
    const float dy = (dpi_y > 1.0f) ? dpi_y : dx;
    const int s = 4;
    const int dw = std::max(1, w / s);
    const int dh = std::max(1, h / s);
    const float px_mm_x = (dx / s) / 25.4f;
    const float px_mm_y = (dy / s) / 25.4f;
    const float px_mm_area = px_mm_x * px_mm_y;

    std::vector<uint8_t> s_min(static_cast<size_t>(dw) * dh);
    std::vector<uint8_t> s_mean(static_cast<size_t>(dw) * dh);

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            int mn = 255, sum = 0;
            for (int cy = 0; cy < s; ++cy) {
                const uint8_t* row = gray.data() + static_cast<size_t>(y * s + cy) * w + (x * s);
                for (int cx = 0; cx < s; ++cx) {
                    int val = row[cx];
                    if (val < mn) mn = val;
                    sum += val;
                }
            }
            s_min[static_cast<size_t>(y) * dw + x] = static_cast<uint8_t>(mn);
            s_mean[static_cast<size_t>(y) * dw + x] = static_cast<uint8_t>(sum / (s * s));
        }
    }

    const int win_x = std::max(9, static_cast<int>(std::lround(14.0f * px_mm_x))) | 1;
    const int win_y = std::max(9, static_cast<int>(std::lround(14.0f * px_mm_y))) | 1;
    const int rad_x = win_x / 2;
    const int rad_y = win_y / 2;
    const int nthr = resolve_threads(max_bands);
    std::vector<uint8_t> bg_tmp(static_cast<size_t>(dw) * dh);
    std::vector<uint8_t> local_bg(static_cast<size_t>(dw) * dh);

    parallel_for_rows(dh, nthr, [&](int y0, int y1) {
        std::vector<int> dq;
        for (int y = y0; y < y1; ++y) {
            const size_t off = static_cast<size_t>(y) * dw;
            sliding_max_1d_u8(s_mean.data() + off, bg_tmp.data() + off, dw, 1, rad_x, dq);
        }
    });
    parallel_for_rows(dw, nthr, [&](int x0, int x1) {
        std::vector<int> dq;
        for (int x = x0; x < x1; ++x) {
            sliding_max_1d_u8(bg_tmp.data() + x, local_bg.data() + x, dh, dw, rad_y, dq);
        }
    });

    std::vector<uint8_t> dark(static_cast<size_t>(dw) * dh, 0);
    std::vector<uint8_t> dark_solid(static_cast<size_t>(dw) * dh, 0);
    for (size_t i = 0; i < dark.size(); ++i) {
        int diff = static_cast<int>(local_bg[i]) - static_cast<int>(s_min[i]);
        bool d_loc = (diff > 34);
        bool d_sol = (s_mean[i] < 105);
        dark[i] = (d_loc || d_sol) ? 1 : 0;
        dark_solid[i] = d_sol ? 1 : 0;
    }

    const int sx0 = static_cast<int>(dw * 0.20), sx1 = static_cast<int>(dw * 0.80);
    const int sy0 = static_cast<int>(dh * 0.175), sy1 = static_cast<int>(dh * 0.825);

    std::vector<int32_t> lbl(static_cast<size_t>(dw) * dh, 0);
    int cur_label = 0;
    std::vector<int> q;
    q.reserve(4096);

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            size_t idx = static_cast<size_t>(y) * dw + x;
            if (dark_solid[idx] && lbl[idx] == 0) {
                cur_label++;
                lbl[idx] = cur_label;
                q.push_back(static_cast<int>(idx));
                size_t head = 0;
                bool hits_outer = false;
                bool hits_safe = false;
                while (head < q.size()) {
                    int cidx = q[head++];
                    int cy = cidx / dw, cx = cidx % dw;
                    if (cx <= 1 || cx >= dw - 2 || cy <= 1 || cy >= dh - 2) hits_outer = true;
                    if (cx >= sx0 && cx < sx1 && cy >= sy0 && cy < sy1) hits_safe = true;
                    for (int ny = std::max(0, cy - 1); ny <= std::min(dh - 1, cy + 1); ++ny) {
                        for (int nx = std::max(0, cx - 1); nx <= std::min(dw - 1, cx + 1); ++nx) {
                            size_t nidx = static_cast<size_t>(ny) * dw + nx;
                            if (dark_solid[nidx] && lbl[nidx] == 0) {
                                lbl[nidx] = cur_label;
                                q.push_back(static_cast<int>(nidx));
                            }
                        }
                    }
                }
                if (hits_outer && !hits_safe) {
                    for (int p : q) {
                        int py = p / dw, px = p % dw;
                        for (int dy_ = -2; dy_ <= 2; ++dy_) {
                            int ny = py + dy_;
                            if (ny < 0 || ny >= dh) continue;
                            for (int dx_ = -2; dx_ <= 2; ++dx_) {
                                int nx = px + dx_;
                                if (nx >= 0 && nx < dw) {
                                    if (!(nx >= sx0 && nx < sx1 && ny >= sy0 && ny < sy1)) {
                                        dark[static_cast<size_t>(ny) * dw + nx] = 0;
                                    }
                                }
                            }
                        }
                    }
                }
                q.clear();
            }
        }
    }

    std::fill(lbl.begin(), lbl.end(), 0);
    cur_label = 0;
    const float p_zone_x = 22.0f * px_mm_x;
    const float p_zone_y = 22.0f * px_mm_y;
    const float c_zone_x = 24.0f * px_mm_x;
    const float c_zone_y = 24.0f * px_mm_y;

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            size_t idx = static_cast<size_t>(y) * dw + x;
            if (dark[idx] && lbl[idx] == 0) {
                cur_label++;
                lbl[idx] = cur_label;
                q.push_back(static_cast<int>(idx));
                size_t head = 0;
                int min_x = x, max_x = x, min_y = y, max_y = y;
                while (head < q.size()) {
                    int cidx = q[head++];
                    int cy = cidx / dw, cx = cidx % dw;
                    if (cx < min_x) min_x = cx; if (cx > max_x) max_x = cx;
                    if (cy < min_y) min_y = cy; if (cy > max_y) max_y = cy;
                    for (int ny = std::max(0, cy - 1); ny <= std::min(dh - 1, cy + 1); ++ny) {
                        for (int nx = std::max(0, cx - 1); nx <= std::min(dw - 1, cx + 1); ++nx) {
                            size_t nidx = static_cast<size_t>(ny) * dw + nx;
                            if (dark[nidx] && lbl[nidx] == 0) {
                                lbl[nidx] = cur_label;
                                q.push_back(static_cast<int>(nidx));
                            }
                        }
                    }
                }
                int area = static_cast<int>(q.size());
                if (area >= 4) {
                    float cw_m = (max_x - min_x + 1) / px_mm_x;
                    float ch_m = (max_y - min_y + 1) / px_mm_y;
                    float area_mm2 = area / px_mm_area;
                    double bbox_area = static_cast<double>(max_x - min_x + 1) * static_cast<double>(max_y - min_y + 1);
                    float fill = static_cast<float>(area / bbox_area);
                    float aspect = cw_m / std::max(0.01f, ch_m);
                    float cy_rel = (min_y + max_y) * 0.5f / dh;
                    float cx_rel = (min_x + max_x) * 0.5f / dw;

                    bool in_punch_lr = ((max_x < p_zone_x) || (dw - 1 - min_x < p_zone_x)) && (cy_rel >= 0.12f && cy_rel <= 0.88f);
                    bool in_punch_top = (max_y < p_zone_y) && (cx_rel >= 0.20f && cx_rel <= 0.80f);
                    bool in_corner = ((max_x < c_zone_x && max_y < c_zone_y) ||
                                      (dw - 1 - min_x < c_zone_x && max_y < c_zone_y) ||
                                      (max_x < c_zone_x && dh - 1 - min_y < c_zone_y) ||
                                      (dw - 1 - min_x < c_zone_x && dh - 1 - min_y < c_zone_y));

                    bool is_punch = (in_punch_lr || in_punch_top) && (cw_m >= 3.5f && cw_m <= 10.5f) &&
                                    (ch_m >= 3.5f && ch_m <= 10.5f) && (aspect >= 0.60f && aspect <= 1.70f) && (fill >= 0.50f);
                    bool is_staple = in_corner && (std::max(cw_m, ch_m) >= 6.5f && std::max(cw_m, ch_m) <= 17.0f) && (area_mm2 <= 45.0f);

                    if (is_punch || is_staple) {
                        for (int p : q) dark[p] = 0;
                    }
                }
                q.clear();
            }
        }
    }

    const int kh = std::max(3, static_cast<int>(std::lround(6.0f * px_mm_x))) | 1;
    const int kv = std::max(3, static_cast<int>(std::lround(3.0f * px_mm_y))) | 1;
    const int rh = kh / 2, rv = kv / 2;

    std::vector<uint8_t> closed_h(static_cast<size_t>(dw) * dh, 0);
    for (int y = 0; y < dh; ++y) {
        int sum = 0;
        const uint8_t* row = dark.data() + static_cast<size_t>(y) * dw;
        uint8_t* out_row = closed_h.data() + static_cast<size_t>(y) * dw;
        for (int x = 0; x < std::min(dw, rh); ++x) sum += row[x];
        for (int x = 0; x < dw; ++x) {
            if (x + rh < dw) sum += row[x + rh];
            if (x - rh - 1 >= 0) sum -= row[x - rh - 1];
            out_row[x] = (sum > 0) ? 1 : 0;
        }
    }
    std::vector<uint8_t> closed(static_cast<size_t>(dw) * dh, 0);
    for (int x = 0; x < dw; ++x) {
        int sum = 0;
        for (int y = 0; y < std::min(dh, rv); ++y) sum += closed_h[static_cast<size_t>(y) * dw + x];
        for (int y = 0; y < dh; ++y) {
            if (y + rv < dh) sum += closed_h[static_cast<size_t>(y + rv) * dw + x];
            if (y - rv - 1 >= 0) sum -= closed_h[static_cast<size_t>(y - rv - 1) * dw + x];
            closed[static_cast<size_t>(y) * dw + x] = (sum > 0) ? 1 : 0;
        }
    }

    std::fill(lbl.begin(), lbl.end(), 0);
    cur_label = 0;
    const float speck_zone_x = 12.0f * px_mm_x;
    const float speck_zone_y = 12.0f * px_mm_y;
    int kx0 = dw, ky0 = dh, kx1 = 0, ky1 = 0;
    bool kept_any = false;

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            size_t idx = static_cast<size_t>(y) * dw + x;
            if (closed[idx] && lbl[idx] == 0) {
                cur_label++;
                lbl[idx] = cur_label;
                q.push_back(static_cast<int>(idx));
                size_t head = 0;
                int min_x = x, max_x = x, min_y = y, max_y = y;
                while (head < q.size()) {
                    int cidx = q[head++];
                    int cy = cidx / dw, cx = cidx % dw;
                    if (cx < min_x) min_x = cx; if (cx > max_x) max_x = cx;
                    if (cy < min_y) min_y = cy; if (cy > max_y) max_y = cy;
                    for (int ny = std::max(0, cy - 1); ny <= std::min(dh - 1, cy + 1); ++ny) {
                        for (int nx = std::max(0, cx - 1); nx <= std::min(dw - 1, cx + 1); ++nx) {
                            size_t nidx = static_cast<size_t>(ny) * dw + nx;
                            if (closed[nidx] && lbl[nidx] == 0) {
                                lbl[nidx] = cur_label;
                                q.push_back(static_cast<int>(nidx));
                            }
                        }
                    }
                }
                float cw_m = (max_x - min_x + 1) / px_mm_x;
                float ch_m = (max_y - min_y + 1) / px_mm_y;
                bool in_outer_12 = (max_x < speck_zone_x) || (dw - 1 - min_x < speck_zone_x) ||
                                  (max_y < speck_zone_y) || (dh - 1 - min_y < speck_zone_y);

                if (!(in_outer_12 && std::max(cw_m, ch_m) < 1.2f)) {
                    kept_any = true;
                    if (min_x < kx0) kx0 = min_x; if (max_x > kx1) kx1 = max_x;
                    if (min_y < ky0) ky0 = min_y; if (max_y > ky1) ky1 = max_y;
                }
                q.clear();
            }
        }
    }
    if (!kept_any) return false;

    const int pad_x = static_cast<int>(std::lround(3.5f * px_mm_x));
    const int pad_y = static_cast<int>(std::lround(3.5f * px_mm_y));
    const int bx0 = std::max(0, (kx0 - pad_x) * s);
    const int by0 = std::max(0, (ky0 - pad_y) * s);
    const int bx1 = std::min(w, (kx1 + 1 + pad_x) * s);
    const int by1 = std::min(h, (ky1 + 1 + pad_y) * s);

    double area_frac = (static_cast<double>(bx1 - bx0) * (by1 - by0)) / (static_cast<double>(w) * h);
    if (area_frac < 0.05) return false;

    for (int y = 0; y < by0; ++y) {
        std::memset(gray.data() + static_cast<size_t>(y) * w, 255, w);
    }
    for (int y = by0; y < by1; ++y) {
        uint8_t* row = gray.data() + static_cast<size_t>(y) * w;
        if (bx0 > 0) std::memset(row, 255, bx0);
        if (bx1 < w) std::memset(row + bx1, 255, w - bx1);
    }
    for (int y = by1; y < h; ++y) {
        std::memset(gray.data() + static_cast<size_t>(y) * w, 255, w);
    }
    return true;
}


// ============================================================================
// 3. CLEAN SHADOWS (Opt-in: langwelliger Schatten-Flatfield mit Detail-Guard)
// ============================================================================
static inline void sliding_min_1d_u8(
    const uint8_t* src, uint8_t* dst, int len, int stride, int rad, std::vector<int>& dq
) {
    if (len <= 0) return;
    dq.resize(static_cast<size_t>(len));
    int head = 0, tail = 0;
    const int prime_end = std::min(len, rad);
    for (int j = 0; j < prime_end; ++j) {
        uint8_t v = src[static_cast<size_t>(j) * stride];
        while (tail > head && src[static_cast<size_t>(dq[tail - 1]) * stride] >= v) --tail;
        dq[tail++] = j;
    }
    for (int i = 0; i < len; ++i) {
        int r_idx = i + rad;
        if (r_idx < len) {
            uint8_t v = src[static_cast<size_t>(r_idx) * stride];
            while (tail > head && src[static_cast<size_t>(dq[tail - 1]) * stride] >= v) --tail;
            dq[tail++] = r_idx;
        }
        int l_bound = i - rad;
        while (head < tail && dq[head] < l_bound) ++head;
        dst[static_cast<size_t>(i) * stride] = src[static_cast<size_t>(dq[head]) * stride];
    }
}

// [BROKEN] clean_shadows_gray liefert auf Testseite Scan.png aktuell 0 Diff (nicht verwenden / in Arbeit).
static inline bool clean_shadows_gray(
    std::vector<uint8_t>& gray, int w, int h, float dpi_x, float dpi_y, int max_bands = 1
) {
    if (w < 16 || h < 16 || gray.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
        return false;
    }
    const float dx = (dpi_x > 1.0f) ? dpi_x : 300.0f;
    const float dy = (dpi_y > 1.0f) ? dpi_y : dx;
    const int s = 8;
    const int dw = std::max(1, w / s);
    const int dh = std::max(1, h / s);

    std::vector<uint8_t> blk_max(static_cast<size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            uint8_t mx = 0;
            for (int cy = 0; cy < s; ++cy) {
                const uint8_t* row = gray.data() + static_cast<size_t>(y * s + cy) * w + (x * s);
                for (int cx = 0; cx < s; ++cx) {
                    if (row[cx] > mx) mx = row[cx];
                }
            }
            blk_max[static_cast<size_t>(y) * dw + x] = mx;
        }
    }

    const int rad_x = std::max(2, static_cast<int>(std::lround(15.0f * ((dx / s) / 25.4f))));
    const int rad_y = std::max(2, static_cast<int>(std::lround(15.0f * ((dy / s) / 25.4f))));

    std::vector<uint8_t> dil_h(static_cast<size_t>(dw) * dh);
    std::vector<uint8_t> dil_2d(static_cast<size_t>(dw) * dh);
    std::vector<uint8_t> clo_h(static_cast<size_t>(dw) * dh);
    std::vector<uint8_t> bg_low(static_cast<size_t>(dw) * dh);
    std::vector<int> dq;

    for (int y = 0; y < dh; ++y) {
        sliding_max_1d_u8(blk_max.data() + static_cast<size_t>(y) * dw,
                          dil_h.data() + static_cast<size_t>(y) * dw, dw, 1, rad_x, dq);
    }
    for (int x = 0; x < dw; ++x) {
        sliding_max_1d_u8(dil_h.data() + x, dil_2d.data() + x, dh, dw, rad_y, dq);
    }
    for (int y = 0; y < dh; ++y) {
        sliding_min_1d_u8(dil_2d.data() + static_cast<size_t>(y) * dw,
                          clo_h.data() + static_cast<size_t>(y) * dw, dw, 1, rad_x, dq);
    }
    for (int x = 0; x < dw; ++x) {
        sliding_min_1d_u8(clo_h.data() + x, bg_low.data() + x, dh, dw, rad_y, dq);
    }

    std::vector<float> bg_smooth(static_cast<size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y) {
        int ym = std::max(0, y - 1), yp = std::min(dh - 1, y + 1);
        for (int x = 0; x < dw; ++x) {
            int xm = std::max(0, x - 1), xp = std::min(dw - 1, x + 1);
            float sum = 4.0f * bg_low[static_cast<size_t>(y) * dw + x]
                      + 2.0f * (bg_low[static_cast<size_t>(y) * dw + xm] + bg_low[static_cast<size_t>(y) * dw + xp]
                              + bg_low[static_cast<size_t>(ym) * dw + x] + bg_low[static_cast<size_t>(yp) * dw + x])
                      + 1.0f * (bg_low[static_cast<size_t>(ym) * dw + xm] + bg_low[static_cast<size_t>(ym) * dw + xp]
                              + bg_low[static_cast<size_t>(yp) * dw + xm] + bg_low[static_cast<size_t>(yp) * dw + xp]);
            bg_smooth[static_cast<size_t>(y) * dw + x] = sum / 16.0f;
        }
    }

    int nbands = (max_bands < 1) ? 1 : max_bands;
    sd::parallel_for_rows(h, nbands, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            float fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(s) - 0.5f;
            int gy0 = std::max(0, std::min(dh - 1, static_cast<int>(std::floor(fy))));
            int gy1 = std::min(dh - 1, gy0 + 1);
            float wy = clipf(fy - static_cast<float>(gy0), 0.0f, 1.0f);

            int ym = std::max(0, y - 2);
            int yp = std::min(h - 1, y + 2);
            uint8_t* row = gray.data() + static_cast<size_t>(y) * w;

            for (int x = 0; x < w; ++x) {
                float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(s) - 0.5f;
                int gx0 = std::max(0, std::min(dw - 1, static_cast<int>(std::floor(fx))));
                int gx1 = std::min(dw - 1, gx0 + 1);
                float wx = clipf(fx - static_cast<float>(gx0), 0.0f, 1.0f);

                float b00 = bg_smooth[static_cast<size_t>(gy0) * dw + gx0];
                float b10 = bg_smooth[static_cast<size_t>(gy0) * dw + gx1];
                float b01 = bg_smooth[static_cast<size_t>(gy1) * dw + gx0];
                float b11 = bg_smooth[static_cast<size_t>(gy1) * dw + gx1];
                float bg = ((1.0f - wy) * ((1.0f - wx) * b00 + wx * b10))
                         + (wy * ((1.0f - wx) * b01 + wx * b11));

                if (bg < 190.0f) bg = 190.0f;
                if (bg >= 255.0f) continue;

                int xm = std::max(0, x - 2);
                int xp = std::min(w - 1, x + 2);
                uint8_t lmin = 255, lmax = 0;
                for (int yy = ym; yy <= yp; ++yy) {
                    const uint8_t* r2 = gray.data() + static_cast<size_t>(yy) * w;
                    for (int xx = xm; xx <= xp; ++xx) {
                        uint8_t pv = r2[xx];
                        if (pv < lmin) lmin = pv;
                        if (pv > lmax) lmax = pv;
                    }
                }
                int loc_span = static_cast<int>(lmax) - static_cast<int>(lmin);

                float guard = 1.0f;
                if (loc_span >= 44) {
                    guard = 0.0f;
                } else if (loc_span > 18) {
                    guard = 1.0f - static_cast<float>(loc_span - 18) / 26.0f;
                }

                float v = static_cast<float>(row[x]);
                float lifted = v * (255.0f / bg);
                float out_v = v + guard * (lifted - v);
                row[x] = static_cast<uint8_t>(clipf(static_cast<float>(std::lround(out_v)), 0.0f, 255.0f));
    
        }
        }
});
    return true;
}



} // namespace sd
