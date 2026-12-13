#pragma once

#include "sd_parallel.hpp"
#include <algorithm>
#include <cmath>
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

} // namespace sd
