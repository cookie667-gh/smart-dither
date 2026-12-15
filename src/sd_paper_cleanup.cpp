#include "sd_paper_cleanup.hpp"
#include "sd_paper_background.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sd {
namespace {

using Mask = std::vector<uint8_t>;
using Patch = std::vector<float>;

constexpr int tile_width = 140;
constexpr int patch_radius = 22;
constexpr int patch_height = 2 * patch_radius + 1;
constexpr int patch_area = tile_width * patch_height;
constexpr int repeats = 4;
constexpr int min_pitch = 300;
constexpr int alignment_shift = 4;
constexpr int collar_rows = 8;
constexpr int bright_threshold = 240;
constexpr double min_bright_in_collar = .91 * (collar_rows * tile_width);
constexpr int sharp_delta = 34;
constexpr double max_sharp_in_row = .20 * tile_width;
constexpr int max_profile_density = 65;

enum Mark : uint8_t { roller = 1, protect = 2, halo = 4, toner = 8, background = 16 };

struct View {
    int width;
    int height;
    bool transpose = false;
    bool reverse = false;

    int rows() const { return transpose ? width : height; }
    int cols() const { return transpose ? height : width; }

    std::size_t at(int row, int col) const {
        if (reverse) row = rows() - 1 - row;
        if (transpose) std::swap(row, col);
        return static_cast<std::size_t>(row) * width + col;
    }
};

struct Run {
    int first;
    int end;
    int length() const { return end - first; }
    int center() const { return (first + end) / 2; }
};

using Runs = std::array<Run, repeats>;

template <typename Count>
std::vector<Run> row_runs(const std::vector<Count>& counts, int radius, int threshold,
                          int min_length, int max_length) {
    std::vector<Run> runs;
    const int rows = static_cast<int>(counts.size());
    Run active{0, 0};
    const auto finish = [&] {
        if (active.length() >= min_length && active.length() <= max_length)
            runs.push_back(active);
    };
    // Merge the neighborhoods of rows that reach the threshold.
    for (int row = 0; row < rows; ++row) {
        if (counts[row] < threshold) continue;
        const int first = std::max(0, row - radius);
        const int end = row + std::min(rows - row, radius + 1);
        if (first > active.end) {
            finish();
            active.first = first;
        }
        active.end = end;
    }
    finish();
    return runs;
}

template <class Callback>
void periodic_sequences(const std::vector<double>& positions, const Callback& visit) {
    for (std::size_t a = 0; a + 3 < positions.size(); ++a) {
        for (std::size_t d = a + 3; d < positions.size(); ++d) {
            const double pitch = (positions[d] - positions[a]) / 3;
            if (pitch < min_pitch) continue;
            std::array<std::size_t, repeats> group{a, 0, 0, d};
            bool valid = true;
            for (int k = 1; k < 3; ++k) {
                const double expected = positions[a] + k * pitch;
                const auto next = std::lower_bound(positions.begin() + a, positions.begin() + d + 1, expected);
                auto nearest = next;
                if (expected - *(next - 1) <= *next - expected) --nearest;
                if (std::abs(*nearest - expected) > 6) {
                    valid = false;
                    break;
                }
                group[k] = static_cast<std::size_t>(nearest - positions.begin());
            }
            if (valid) visit(group, pitch);
        }
    }
}

int patch_index(int y, int x) { return y * tile_width + x; }

// Half-sample symmetry, matching the neighborhood at the original page edge.
int reflect(int i, int length) {
    if (i < 0) return -i - 1;
    if (i >= length) return 2 * length - i - 1;
    return i;
}

std::vector<double> gaussian_kernel(double sigma) {
    const int radius = static_cast<int>(4 * sigma + .5);
    std::vector<double> weights(static_cast<std::size_t>(2 * radius + 1));
    for (int i = -radius; i <= radius; ++i)
        weights[i + radius] = std::exp(-.5 * i * i / (sigma * sigma));
    const double sum = std::accumulate(weights.begin(), weights.end(), 0.0);
    for (auto& weight : weights) weight /= sum;
    return weights;
}

struct Gaussian {
    std::vector<double> vertical;
    std::vector<double> horizontal;

    Gaussian(double y, double x) : vertical(gaussian_kernel(y)), horizontal(gaussian_kernel(x)) {}

    Patch operator()(const Patch& patch, const Patch* one_row_earlier = nullptr) const {
        Patch result(patch_area);
        const int ry = static_cast<int>(vertical.size()) / 2;
        const int rx = static_cast<int>(horizontal.size()) / 2;
        // A patch starting one row earlier has identical results wherever
        // both vertical kernels lie entirely inside their patch boundaries.
        const int reuse_end = patch_height - ry - 1;
        for (int y = 0; y < patch_height; ++y) {
            if (one_row_earlier && y >= ry && y < reuse_end) {
                std::copy_n(one_row_earlier->data() + patch_index(y + 1, 0), tile_width,
                            result.data() + patch_index(y, 0));
                continue;
            }
            std::array<float, tile_width> row{};
            std::array<double, tile_width> sums{};
            for (int d = -ry; d <= ry; ++d) {
                const float* source = patch.data() + patch_index(reflect(y + d, patch_height), 0);
                const double weight = vertical[d + ry];
                for (int x = 0; x < tile_width; ++x)
                    sums[x] += weight * source[x];
            }
            for (int x = 0; x < tile_width; ++x)
                row[x] = static_cast<float>(sums[x]);
            sums.fill(0);
            for (int d = -rx; d <= rx; ++d) {
                const double weight = horizontal[d + rx];
                for (int x = 0; x < rx; ++x)
                    sums[x] += weight * row[reflect(x + d, tile_width)];
                for (int x = rx; x < tile_width - rx; ++x)
                    sums[x] += weight * row[x + d];
                for (int x = tile_width - rx; x < tile_width; ++x)
                    sums[x] += weight * row[reflect(x + d, tile_width)];
            }
            for (int x = 0; x < tile_width; ++x)
                result[patch_index(y, x)] = static_cast<float>(sums[x]);
        }
        return result;
    }
};

template <class Compare>
Patch extremum(const Patch& patch, int radius, Compare select) {
    Patch mid = patch;
    for (int y = 0; y < patch_height; ++y) {
        for (int d = -radius; d <= radius; ++d) {
            for (int x = std::max(0, -d); x < tile_width - std::max(0, d); ++x) {
                const int i = patch_index(y, x);
                mid[i] = select(mid[i], patch[i + d]);
            }
        }
    }
    Patch result = mid;
    for (int y = 0; y < patch_height; ++y) {
        for (int yy = std::max(0, y - radius); yy <= std::min(patch_height - 1, y + radius); ++yy) {
            for (int x = 0; x < tile_width; ++x) {
                const int i = patch_index(y, x);
                result[i] = select(result[i], mid[patch_index(yy, x)]);
            }
        }
    }
    return result;
}

Mask dilate(Mask mask, int radius) {
    // The input is a binary mask. Repeating an edge row leaves its OR unchanged.
    Mask next(patch_area);
    for (int step = 0; step < radius; ++step) {
        for (int y = 0; y < patch_height; ++y) {
            const auto* row = mask.data() + patch_index(y, 0);
            const auto* above = mask.data() + patch_index(std::max(0, y - 1), 0);
            const auto* below = mask.data() + patch_index(std::min(patch_height - 1, y + 1), 0);
            auto* out = next.data() + patch_index(y, 0);
            out[0] = row[0] | row[1] | above[0] | below[0];
            for (int x = 1; x + 1 < tile_width; ++x)
                out[x] = row[x - 1] | row[x] | row[x + 1] | above[x] | below[x];
            constexpr int last = tile_width - 1;
            out[last] = row[last - 1] | row[last] | above[last] | below[last];
        }
        mask.swap(next);
    }
    return mask;
}

struct Point { int y; int x; };

Mask coherent_strokes(const Patch& patch) {
    static const Gaussian smooth_filter(.65, .65);
    const auto smooth = smooth_filter(patch);
    Mask protect_stroke(patch_area);
    constexpr Point directions[]{{3, 0}, {3, -1}, {3, 1}, {2, -2}, {2, 2}, {1, -3}, {1, 3}, {0, 3}};
    for (const auto [dy, dx] : directions) {
        Mask strong(patch_area);
        const int edge = std::abs(dx);
        for (int y = 0; y < patch_height; ++y) {
            const auto* center = smooth.data() + patch_index(y, 0);
            const auto* near = smooth.data() + patch_index(std::max(0, y - dy), 0);
            const auto* far = smooth.data() + patch_index(std::min(patch_height - 1, y + dy), 0);
            auto* values = strong.data() + patch_index(y, 0);
            const auto set_edge = [&](int x) {
                values[x] = std::min(near[std::clamp(x - dx, 0, tile_width - 1)],
                                     far[std::clamp(x + dx, 0, tile_width - 1)]) - center[x] > 7;
            };
            for (int x = 0; x < edge; ++x) set_edge(x);
            for (int x = edge; x < tile_width - edge; ++x)
                values[x] = std::min(near[x - dx], far[x + dx]) - center[x] > 7;
            for (int x = tile_width - edge; x < tile_width; ++x) set_edge(x);
        }
        const double length = std::max(std::abs(dy), std::abs(dx));
        std::array<Point, 9> line{};
        for (int t = -4; t <= 4; ++t)
            line[t + 4] = {static_cast<int>(std::nearbyint(t * dx / length)),
                           static_cast<int>(std::nearbyint(-t * dy / length))};
        for (int y = 0; y < patch_height; ++y) {
            std::array<uint8_t, tile_width> hits{};
            for (const auto [off_y, off_x] : line) {
                const int yy = y + off_y;
                if (yy < 0 || yy >= patch_height) continue;
                const auto* row = strong.data() + patch_index(yy, 0);
                for (int x = std::max(0, -off_x); x < tile_width - std::max(0, off_x); ++x)
                    hits[x] += row[x + off_x];
            }
            for (int x = 0; x < tile_width; ++x) {
                if (hits[x] < 7) continue;
                for (const auto [off_y, off_x] : line) {
                    const int yy = y + off_y, xx = x + off_x;
                    if (yy < 0 || yy >= patch_height || xx < 0 || xx >= tile_width) continue;
                    protect_stroke[patch_index(yy, xx)] = 1;
                }
            }
        }
    }
    return protect_stroke;
}

Mask paper_connected_strokes(const Patch& patch, const Patch& blurred, const Mask& match) {
    const auto ridge = coherent_strokes(patch);
    const auto matched_neighborhood = dilate(match, 4);
    Mask connected(patch_area);
    std::vector<int> queue;
    for (int i = 0; i < patch_area; ++i) {
        if (!ridge[i] || connected[i] || matched_neighborhood[i] || blurred[i] <= 213) continue;
        queue.clear();
        queue.push_back(i);
        connected[i] = 1;
        for (std::size_t j = 0; j < queue.size(); ++j) {
            const int pos = queue[j], x = pos % tile_width;
            const auto append = [&](int p) {
                if (ridge[p] && !connected[p]) {
                    connected[p] = 1;
                    queue.push_back(p);
                }
            };
            if (x > 0) append(pos - 1);
            if (x + 1 < tile_width) append(pos + 1);
            if (pos >= tile_width) append(pos - tile_width);
            if (pos + tile_width < patch_area) append(pos + tile_width);
        }
    }
    return dilate(std::move(connected), 4);
}

struct AlignedPatches {
    std::array<Patch, repeats> pixels;
    std::array<int, repeats> first_row;
};

using AlignmentCache = std::unordered_map<int, Patch>;
// The cache holds at most about 6 MiB per active page and is local to one strip/direction.
constexpr std::size_t max_cached_alignment_patches = 256;

AlignedPatches align_patches(std::span<const uint8_t> gray, const View& view, int left,
                             const Runs& events, AlignmentCache& alignment_cache) {
    static const Gaussian alignment(1.3, 3);
    const auto extract = [&](int first) {
        Patch patch(patch_area);
        for (int y = 0; y < patch_height; ++y)
            for (int x = 0; x < tile_width; ++x)
                patch[patch_index(y, x)] = gray[view.at(first + y, left + x)];
        return patch;
    };

    const auto blurred_at = [&](int first, Patch& scratch) -> const Patch& {
        const auto cached = alignment_cache.find(first);
        if (cached != alignment_cache.end()) return cached->second;
        const auto previous = alignment_cache.find(first - 1);
        const auto* earlier = previous == alignment_cache.end() ? nullptr : &previous->second;
        auto blurred = alignment(extract(first), earlier);
        if (alignment_cache.size() < max_cached_alignment_patches)
            return alignment_cache.emplace(first, std::move(blurred)).first->second;
        scratch = std::move(blurred);
        return scratch;
    };
    Patch reference_scratch, candidate_scratch;
    AlignedPatches out;
    out.first_row[0] = events[0].center() - patch_radius;
    const auto& reference = blurred_at(out.first_row[0], reference_scratch);
    for (int k = 1; k < repeats; ++k) {
        const int center = events[k].center() - patch_radius;
        out.first_row[k] = center;
        double best = std::numeric_limits<double>::infinity();
        for (int shift = -alignment_shift; shift <= alignment_shift; ++shift) {
            const int first = center + shift;
            if (first < 0 || first > view.rows() - patch_height) continue;
            const auto& blurred = blurred_at(first, candidate_scratch);
            double cost = 0;
            for (int i = 0; i < patch_area; ++i) cost += std::abs(blurred[i] - reference[i]);
            if (cost < best) {
                best = cost;
                out.first_row[k] = first;
            }
        }
    }
    for (int k = 0; k < repeats; ++k)
        out.pixels[k] = extract(out.first_row[k]);
    return out;
}

Patch align_peer(const Patch& patch, const Patch& target, const Patch& profile) {
    int best_y = 0, best_x = 0;
    double best = std::numeric_limits<double>::infinity();
    constexpr int inner_area = (patch_height - 10) * (tile_width - 20);
    // Try the unshifted peer first. Partial sums are lower bounds because
    // all terms are nonnegative. Preserve lexicographic ties explicitly.
    const auto evaluate = [&](int dy, int dx) {
        const double penalty = .065 * (std::abs(dy) + std::abs(dx));
        // The fixed-point partial sums are exact. Each term rounds down,
        // so monotonic addition bounds the original floating-point sum.
        constexpr int scale = 4096;
        // Allow one extra level for rounding in the normalized Gaussian.
        static_assert(static_cast<int64_t>(inner_area) * (max_profile_density + 1) * scale <=
                      std::numeric_limits<int>::max());
        if (dy || dx) {
            int lower_bound = 0;
            for (int y = 5; y < patch_height - 5; ++y) {
                for (int x = 10; x < tile_width - 10; ++x) {
                    const float difference = std::abs(target[patch_index(y, x)] -
                                                      profile[patch_index(y - dy, x - dx)]);
                    lower_bound += static_cast<int>(difference * scale);
                }
                if (static_cast<double>(lower_bound) / scale / inner_area + penalty > best) return;
            }
        }
        double cost = 0;
        for (int y = 5; y < patch_height - 5; ++y) {
            for (int x = 10; x < tile_width - 10; ++x)
                cost += std::abs(target[patch_index(y, x)] - profile[patch_index(y - dy, x - dx)]);
            if (cost / inner_area + penalty > best) return;
        }
        cost = cost / inner_area + penalty;
        if (cost < best || (cost == best && std::pair{dy, dx} < std::pair{best_y, best_x})) {
            best = cost;
            best_y = dy;
            best_x = dx;
        }
    };
    evaluate(0, 0);
    for (int dy = -4; dy <= 4; ++dy)
        for (int dx = -8; dx <= 8; ++dx)
            if (dy || dx) evaluate(dy, dx);
    Patch shifted(patch_area, 255);
    for (int y = std::max(0, best_y); y < std::min(patch_height, patch_height + best_y); ++y)
        for (int x = std::max(0, best_x); x < std::min(tile_width, tile_width + best_x); ++x)
            shifted[patch_index(y, x)] = patch[patch_index(y - best_y, x - best_x)];
    return shifted;
}

bool plausible_streaks(const std::array<Patch, repeats>& patches, const Mask& support, int area) {
    constexpr int collar_size = collar_rows * tile_width;
    for (int k = 0; k < repeats; ++k) {
        const auto& patch = patches[k];
        const auto bright = [](float p) { return p >= bright_threshold; };
        if (std::count_if(patch.begin(), patch.begin() + collar_size, bright) < min_bright_in_collar ||
            std::count_if(patch.end() - collar_size, patch.end(), bright) < min_bright_in_collar)
            return false;
        for (int y = 1; y < patch_height; ++y) {
            int sharp = 0;
            for (int x = 0; x < tile_width; ++x)
                sharp += std::abs(patch[patch_index(y, x)] - patch[patch_index(y - 1, x)]) > sharp_delta;
            if (sharp > max_sharp_in_row) return false;
        }
        for (int j = k + 1; j < repeats; ++j) {
            double difference = 0;
            for (int i = 0; i < patch_area; ++i)
                if (support[i]) difference += std::abs(patch[i] - patches[j][i]);
            if (difference < 7.0 * area) return false;
        }
    }
    return true;
}

void mark_target(const AlignedPatches& aligned, const std::array<Patch, repeats>& blurred,
                 const std::array<Patch, repeats>& profiles, const Mask& support,
                 const Mask& halo_support, const View& view, int left, int target, Mask& marks) {
    static const Gaussian diffuse(1.3, 2.2);
    static const Gaussian local_mean(1.4, 1.4);
    const auto& patch = aligned.pixels[target];
    std::array<Patch, repeats - 1> peers_blurred, peers_minimum, peers_residual;
    const auto minimum = [](float a, float b) { return std::min(a, b); };
    const auto maximum = [](float a, float b) { return std::max(a, b); };
    for (int k = 0, j = 0; k < repeats; ++k) {
        if (k == target) continue;
        const auto peer = align_peer(aligned.pixels[k], profiles[target], profiles[k]);
        peers_blurred[j] = diffuse(peer);
        peers_minimum[j] = extremum(peer, 2, minimum);
        auto residual = local_mean(peer);
        for (int i = 0; i < patch_area; ++i) residual[i] -= peer[i];
        peers_residual[j++] = extremum(residual, 2, maximum);
    }

    auto residual = local_mean(patch);
    Patch abs_residual(patch_area);
    for (int i = 0; i < patch_area; ++i) {
        residual[i] -= patch[i];
        abs_residual[i] = std::abs(residual[i]);
    }
    const auto high_detail = extremum(abs_residual, 3, maximum);
    Mask match(patch_area), unexplained(patch_area);
    for (int i = 0; i < patch_area; ++i) {
        int similar = 0, dark = 0, sharp = 0;
        for (int j = 0; j < repeats - 1; ++j) {
            similar += peers_blurred[j][i] < 222;
            dark += peers_minimum[j][i] <= patch[i] + 14;
            sharp += peers_residual[j][i] >= residual[i] - 7;
        }
        const bool hard = residual[i] > 26 && sharp < 2;
        match[i] = support[i] && blurred[target][i] < 229 && similar >= 2;
        unexplained[i] = support[i] && patch[i] < 235 && (dark < 2 || hard);
    }

    // Strokes reaching into the mark from paper remain protected, including
    // locally matching pixels. Text/halftone rendering masks were evaluated
    // separately; their absence does not establish empty paper.
    const auto veto = dilate(std::move(unexplained), 5);
    const auto stroke = paper_connected_strokes(patch, blurred[target], match);
    for (int y = 0; y < patch_height; ++y) {
        for (int x = 0; x < tile_width; ++x) {
            const int i = patch_index(y, x);
            auto& flag = marks[view.at(aligned.first_row[target] + y, left + x)];
            if (match[i] && patch[i] < 235) flag |= roller;
            if (veto[i] || stroke[i]) flag |= protect;
            if (halo_support[i] && patch[i] >= 220 && patch[i] < 253 && high_detail[i] <= 8 &&
                std::abs(patch[i] - blurred[target][i]) <= 8)
                flag |= halo;
        }
    }
}

void compare_streaks(std::span<const uint8_t> gray, const View& view, int left,
                     const Runs& events, AlignmentCache& alignment_cache, Mask& marks) {
    static const Gaussian diffuse(1.3, 2.2);
    static const Gaussian profile(2, 5);
    const auto aligned = align_patches(gray, view, left, events, alignment_cache);
    std::array<Patch, repeats> blurred, profiles;
    for (int k = 0; k < repeats; ++k) blurred[k] = diffuse(aligned.pixels[k]);

    Mask support(patch_area), similar_tone(patch_area);
    int area = 0;
    for (int i = 0; i < patch_area; ++i) {
        int dark = 0, medium = 0;
        for (const auto& patch : blurred) {
            dark += patch[i] < 217;
            medium += patch[i] >= 217 && patch[i] < 246;
        }
        support[i] = dark >= 3;
        similar_tone[i] = medium >= 3;
        area += support[i];
    }
    if (area < 150 || !plausible_streaks(aligned.pixels, support, area)) return;

    // Most pages produce no plausible matches. Defer the full-page mask
    // until this direction has something to record, including vetoes.
    if (marks.empty()) marks.resize(gray.size());
    auto halo_support = dilate(support, 5);
    for (int i = 0; i < patch_area; ++i)
        halo_support[i] = halo_support[i] && !support[i] && similar_tone[i];
    const auto expanded = dilate(std::move(support), 4);
    for (int k = 0; k < repeats; ++k) {
        auto density = aligned.pixels[k];
        for (float& value : density) value = std::clamp(250 - value, 0.0f, static_cast<float>(max_profile_density));
        profiles[k] = profile(density);
    }
    for (int k = 0; k < repeats; ++k)
        mark_target(aligned, blurred, profiles, expanded, halo_support, view, left, k, marks);
}

void find_streaks(std::span<const uint8_t> gray, const View& view, int left,
                  const std::vector<uint8_t>& dark, const std::vector<int>& bright_prefix,
                  Mask& marks) {
    const int last = view.rows() - patch_height;
    const auto has_bright_collars = [&](int first) {
        const int end = first + patch_height;
        return bright_prefix[first + collar_rows] - bright_prefix[first] >= min_bright_in_collar &&
               bright_prefix[end] - bright_prefix[end - collar_rows] >= min_bright_in_collar;
    };
    auto runs = row_runs(dark, 4, 35, 9, 38);
    std::erase_if(runs, [&](Run run) {
        const int first = run.center() - patch_radius;
        if (first < 0 || first > last) return true;
        for (int start = std::max(0, first - alignment_shift);
             start <= std::min(last, first + alignment_shift); ++start) {
            if (has_bright_collars(start)) return false;
        }
        return true;
    });
    std::vector<double> starts;
    for (auto run : runs) starts.push_back(run.first);
    AlignmentCache alignment_cache;
    std::vector<int8_t> raw_windows, sharp_rows;
    const auto raw_window_ok = [&](int first) {
        auto& cached = raw_windows[first];
        if (cached >= 0) return cached != 0;
        const int end = first + patch_height;
        if (!has_bright_collars(first)) {
            cached = 0;
            return false;
        }
        for (int y = first + 1; y < end; ++y) {
            auto& bad_row = sharp_rows[y];
            if (bad_row < 0) {
                int sharp = 0;
                for (int x = left; x < left + tile_width; ++x) {
                    const int previous = gray[view.at(y - 1, x)];
                    const int pixel = gray[view.at(y, x)];
                    sharp += std::abs(pixel - previous) > sharp_delta;
                    if (sharp > max_sharp_in_row) break;
                }
                bad_row = sharp > max_sharp_in_row;
            }
            if (bad_row) {
                cached = 0;
                return false;
            }
        }
        cached = 1;
        return true;
    };
    periodic_sequences(starts, [&](const auto& group, double) {
        const Runs events{runs[group[0]], runs[group[1]], runs[group[2]], runs[group[3]]};
        if (raw_windows.empty()) {
            raw_windows.resize(static_cast<std::size_t>(last) + 1, -1);
            sharp_rows.resize(view.rows(), -1);
        }
        // The reference is fixed. A peer can use any offset in the usual alignment search.
        // Keep the full alignment search when each peer has a window that could pass.
        if (!raw_window_ok(events[0].center() - patch_radius)) return;
        for (int k = 1; k < repeats; ++k) {
            const int center = events[k].center() - patch_radius;
            bool plausible = false;
            for (int first = std::max(0, center - alignment_shift);
                 first <= std::min(last, center + alignment_shift); ++first) {
                if (raw_window_ok(first)) {
                    plausible = true;
                    break;
                }
            }
            if (!plausible) return;
        }
        compare_streaks(gray, view, left, events, alignment_cache, marks);
    });
}

void scan_streaks(std::span<const uint8_t> gray, int width, int height, bool transpose,
                  Mask& forward, Mask& backward) {
    const View view{width, height, transpose, false};
    const View reversed{width, height, transpose, true};
    const int rows = view.rows();
    if (view.cols() < tile_width || rows < 3 * min_pitch + 1) return;
    std::set<int> columns;
    const int last = view.cols() - tile_width;
    for (int col = 0; col <= last; col += 105) {
        columns.insert(col);
        columns.insert(last - col);
    }

    static_assert(tile_width <= std::numeric_limits<uint8_t>::max());
    std::vector<uint8_t> dark(rows), bright(rows), reverse_dark(rows);
    std::vector<int> bright_prefix(static_cast<std::size_t>(rows) + 1);
    std::vector<int> reverse_bright_prefix(static_cast<std::size_t>(rows) + 1);
    for (int left : columns) {
        if (view.transpose) {
            // Sum across original rows while reading each row in storage order.
            std::fill(dark.begin(), dark.end(), 0);
            std::fill(bright.begin(), bright.end(), 0);
            for (int col = left; col < left + tile_width; ++col) {
                const auto* row = gray.data() + static_cast<std::size_t>(col) * view.width;
                for (int y = 0; y < rows; ++y) {
                    const auto pixel = row[y];
                    dark[y] += pixel < 180;
                    bright[y] += pixel >= bright_threshold;
                }
            }
        } else {
            for (int y = 0; y < rows; ++y) {
                const auto* row = gray.data() + static_cast<std::size_t>(y) * view.width;
                int d = 0, b = 0;
                for (int x = left; x < left + tile_width; ++x) {
                    d += row[x] < 180;
                    b += row[x] >= bright_threshold;
                }
                dark[y] = d;
                bright[y] = b;
            }
        }
        // Both views use the same counts, traversed in opposite directions.
        for (int y = 0; y < rows; ++y) {
            bright_prefix[y + 1] = bright_prefix[y] + bright[y];
            reverse_dark[y] = dark[rows - 1 - y];
            reverse_bright_prefix[y + 1] = reverse_bright_prefix[y] + bright[rows - 1 - y];
        }
        find_streaks(gray, view, left, dark, bright_prefix, forward);
        find_streaks(gray, reversed, left, reverse_dark, reverse_bright_prefix, backward);
    }
}

struct Pitch {
    bool horizontal;
    double step;
    double phase;
};

std::vector<Pitch> printer_pitches(const Mask& marks, int width, int height) {
    // Accumulate both directions while the row is hot in cache.
    std::vector<int> rows(height), columns(width);
    for (int y = 0; y < height; ++y) {
        const auto* row = marks.data() + static_cast<std::size_t>(y) * width;
        int sum = 0;
        for (int x = 0; x < width; ++x) {
            const int hit = (row[x] & roller) != 0;
            sum += hit;
            columns[x] += hit;
        }
        rows[y] = sum;
    }

    std::vector<Pitch> pitches;
    for (bool horizontal : {false, true}) {
        const auto& counts = horizontal ? columns : rows;
        std::vector<double> centers;
        for (auto run : row_runs(counts, 5, 12, 8, 54))
            centers.push_back((run.first + run.end - 1) / 2.0);
        periodic_sequences(centers, [&](const auto& group, double pitch) {
            pitches.push_back({horizontal, pitch, centers[group[0]]});
        });
    }
    return pitches;
}

struct Position { double y; double x; };

struct Spot {
    Point origin;
    int width;
    int height;
    int area;
    Position center;
    std::bitset<121> shape;
};

std::vector<Spot> toner_spots(std::span<const uint8_t> gray, const Mask& marks,
                              int width, int height) {
    // Flood whole horizontal runs. The isolation check only needs to know
    // whether a neighbor belongs to a large component.
    enum : uint8_t { unseen, small, large };
    Mask labels(marks.size());
    struct Span { int y, left, right; };
    std::vector<Span> spans;
    std::vector<Spot> candidates;
    for (int start = 0; start < static_cast<int>(gray.size()); ++start) {
        if (gray[start] >= 225 || labels[start]) continue;
        int top = start / width, bottom = top, left = start % width, right = left;
        int sum_y = 0, sum_x = 0, area = 0;
        bool dark = false, blocked = false;
        spans.clear();
        const auto add_run = [&](int y, int x) {
            const int row = y * width;
            int lo = x, hi = x;
            while (lo && gray[row + lo - 1] < 225) --lo;
            while (hi + 1 < width && gray[row + hi + 1] < 225) ++hi;
            spans.push_back({y, lo, hi});
            std::fill_n(labels.data() + row + lo, hi - lo + 1, small);
            area += hi - lo + 1;
            return hi;
        };
        start = top * width + add_run(top, left);
        for (std::size_t j = 0; j < spans.size(); ++j) {
            const auto run = spans[j];
            for (int y : {run.y - 1, run.y + 1}) {
                if (y < 0 || y >= height) continue;
                for (int x = std::max(0, run.left - 1); x <= std::min(width - 1, run.right + 1); ++x) {
                    const int pos = y * width + x;
                    if (gray[pos] < 225 && !labels[pos]) x = add_run(y, x);
                }
            }
        }
        if (area > 65) {
            for (auto run : spans)
                std::fill_n(labels.data() + run.y * width + run.left, run.right - run.left + 1, large);
            continue;
        }
        for (auto run : spans) {
            bottom = std::max(bottom, run.y);
            left = std::min(left, run.left);
            right = std::max(right, run.right);
            for (int x = run.left; x <= run.right; ++x) {
                const int pos = run.y * width + x;
                sum_y += run.y;
                sum_x += x;
                dark = dark || gray[pos] <= 180;
                blocked = blocked || (marks[pos] & protect);
            }
        }
        if (area < 4 || !dark || blocked) continue;
        const int w = right - left + 1, h = bottom - top + 1;
        if (std::max(w, h) > 11 || std::max(w, h) > 3 * std::min(w, h)) continue;
        Spot spot{{top, left}, w, h, area,
                  {sum_y / static_cast<double>(area), sum_x / static_cast<double>(area)}, {}};
        for (auto run : spans)
            for (int x = run.left; x <= run.right; ++x)
                spot.shape.set((run.y - top) * 11 + x - left);
        candidates.push_back(spot);
    }

    std::vector<Spot> isolated;
    constexpr int pad = 13;
    for (const auto& spot : candidates) {
        const auto [y, x] = spot.origin;
        if (y < pad || x < pad || y + spot.height + pad > height || x + spot.width + pad > width)
            continue;
        int bright = 0;
        bool adjacent_content = false;
        for (int yy = y - pad; yy < y + spot.height + pad && !adjacent_content; ++yy) {
            for (int xx = x - pad; xx < x + spot.width + pad; ++xx) {
                const int pos = yy * width + xx;
                // The component itself is already known to be small.
                if (labels[pos] == large) {
                    adjacent_content = true;
                    break;
                }
                bright += gray[pos] >= 242;
            }
        }
        if (!adjacent_content && bright >= .91 * (spot.height + 2 * pad) * (spot.width + 2 * pad))
            isolated.push_back(spot);
    }
    return isolated;
}

class PositionIndex {
public:
    explicit PositionIndex(const std::vector<Position>& positions)
        : positions_(positions), by_y_(positions.size()) {
        std::iota(by_y_.begin(), by_y_.end(), std::size_t{0});
        std::stable_sort(by_y_.begin(), by_y_.end(), [&](auto a, auto b) {
            return positions_[a].y < positions_[b].y;
        });
    }

    template <class Action>
    void near(Position point, double radius, Action action) const {
        auto it = std::lower_bound(by_y_.begin(), by_y_.end(), point.y - radius,
                                   [&](auto i, double y) { return positions_[i].y < y; });
        for (; it != by_y_.end() && positions_[*it].y <= point.y + radius; ++it) {
            const double dy = positions_[*it].y - point.y, dx = positions_[*it].x - point.x;
            const double distance = dy * dy + dx * dx;
            if (distance <= radius * radius) action(*it, distance);
        }
    }

    std::size_t nearest(Position point, double radius) const {
        double best = radius * radius;
        std::size_t index = positions_.size();
        near(point, radius, [&](auto candidate, double distance) {
            if (distance < best || (distance == best && index != positions_.size() && candidate < index)) {
                index = candidate;
                best = distance;
            }
        });
        return index;
    }

private:
    const std::vector<Position>& positions_;
    std::vector<std::size_t> by_y_;
};

struct Track {
    std::array<std::size_t, repeats> spots;
    bool horizontal;
};

bool varied_shapes(const std::vector<Spot>& spots, const std::array<std::size_t, repeats>& ids) {
    int unique = 0, smallest = 65, largest = 0;
    for (int k = 0; k < repeats; ++k) {
        const auto& spot = spots[ids[k]];
        smallest = std::min(smallest, spot.area);
        largest = std::max(largest, spot.area);
        bool duplicate = false;
        for (int j = 0; j < k; ++j) {
            const auto& peer = spots[ids[j]];
            duplicate = duplicate || (peer.width == spot.width && peer.height == spot.height &&
                                      peer.shape == spot.shape);
        }
        unique += !duplicate;
    }
    return unique >= 3 && largest <= 2.8 * smallest;
}

std::vector<Track> toner_tracks(const std::vector<Spot>& spots, const std::vector<Pitch>& pitches) {
    std::vector<Track> tracks;
    if (spots.size() < repeats) return tracks;
    std::vector<Position> centers;
    for (const auto& spot : spots) centers.push_back(spot.center);
    const PositionIndex index(centers);
    std::set<std::array<std::size_t, repeats>> seen;
    for (const auto& pitch : pitches) {
        for (const auto center : centers) {
            const double coordinate = pitch.horizontal ? center.x : center.y;
            if (std::abs(std::remainder(coordinate - pitch.phase, pitch.step)) > 68) continue;
            std::array<std::size_t, repeats> ids{};
            for (int k = 0; k < repeats; ++k) {
                const Position expected{center.y + (pitch.horizontal ? 0 : k * pitch.step),
                                        center.x + (pitch.horizontal ? k * pitch.step : 0)};
                ids[k] = index.nearest(expected, 4.5);
            }
            if (std::find(ids.begin(), ids.end(), spots.size()) != ids.end()) continue;
            if (seen.insert(ids).second && varied_shapes(spots, ids))
                tracks.push_back({ids, pitch.horizontal});
        }
    }
    return tracks;
}

bool nearby_roller(const Mask& marks, int width, int height, Position center, bool horizontal) {
    const int y = static_cast<int>(std::nearbyint(center.y));
    const int x = static_cast<int>(std::nearbyint(center.x));
    const int dy = horizontal ? 24 : 68, dx = horizontal ? 68 : 24;
    int matches = 0;
    for (int yy = std::max(0, y - dy); yy <= std::min(height - 1, y + dy); ++yy)
        for (int xx = std::max(0, x - dx); xx <= std::min(width - 1, x + dx); ++xx)
            if ((marks[static_cast<std::size_t>(yy) * width + xx] & (roller | protect)) == roller &&
                ++matches >= 15) return true;
    return false;
}

bool has_layout_copy(const std::vector<Position>& centers, const PositionIndex& index,
                     Position center, const std::vector<Position>& offsets, bool horizontal) {
    for (const auto peer : centers) {
        const double along = horizontal ? peer.x - center.x : peer.y - center.y;
        const double across = horizontal ? peer.y - center.y : peer.x - center.x;
        if (std::abs(along) > 8 || std::abs(across) < 36) continue;
        if (std::all_of(offsets.begin(), offsets.end(), [&](Position offset) {
                return index.nearest({peer.y + offset.y, peer.x + offset.x}, 2.5) != centers.size();
            }))
            return true;
    }
    return false;
}

void mark_toner(Mask& marks, std::span<const uint8_t> gray, int width, int height) {
    const auto pitches = printer_pitches(marks, width, height);
    if (pitches.empty()) return;
    const auto spots = toner_spots(gray, marks, width, height);
    const auto tracks = toner_tracks(spots, pitches);
    for (bool horizontal : {false, true}) {
        std::vector<const Track*> candidates;
        std::vector<Position> centers;
        Mask supported;
        for (const auto& track : tracks) {
            if (track.horizontal != horizontal) continue;
            candidates.push_back(&track);
            centers.push_back(spots[track.spots.front()].center);
            int confirmations = 0;
            for (auto spot : track.spots)
                confirmations += nearby_roller(marks, width, height, spots[spot].center, horizontal);
            supported.push_back(confirmations >= 3);
        }
        if (centers.size() < 3) continue;
        const PositionIndex index(centers);
        for (std::size_t i = 0; i < centers.size(); ++i) {
            if (!supported[i]) continue;
            const auto center = centers[i];
            std::vector<std::size_t> neighbors;
            std::vector<Position> offsets;
            index.near(center, 27, [&](std::size_t j, double) {
                if (supported[j]) {
                    neighbors.push_back(j);
                    offsets.push_back({centers[j].y - center.y, centers[j].x - center.x});
                }
            });
            if (neighbors.size() < 3) continue;
            double noncollinear = 0;
            for (const auto a : offsets)
                for (const auto b : offsets)
                    noncollinear = std::max(noncollinear, std::abs(a.y * b.x - a.x * b.y));
            // A line of dots or a copied motif could be a printed detail.
            if (noncollinear < 55 || has_layout_copy(centers, index, center, offsets, horizontal)) continue;
            for (auto j : neighbors) {
                for (auto id : candidates[j]->spots) {
                    const auto& spot = spots[id];
                    for (int y = 0; y < spot.height; ++y) {
                        const auto row = static_cast<std::size_t>(spot.origin.y + y) * width;
                        for (int x = 0; x < spot.width; ++x)
                            if (spot.shape.test(y * 11 + x)) marks[row + spot.origin.x + x] |= toner;
                    }
                }
            }
        }
    }
}

} // namespace

std::vector<uint8_t> analyze_paper(std::span<const uint8_t> gray, int width, int height,
                                   PaperArea area) {
    if (width <= 0 || height <= 0 || area.x < 0 || area.y < 0 ||
        area.width <= 0 || area.height <= 0 || area.width > width - area.x ||
        area.height > height - area.y)
        return {};
    const auto pixels = static_cast<std::size_t>(width) * height;
    if (pixels > static_cast<std::size_t>(std::numeric_limits<int>::max()) || gray.size() != pixels)
        return {};

    Mask marks(pixels);
    int periodic_marks = 0;
    if (std::max(width, height) > 3 * min_pitch) {
        Mask forward, backward;
        for (bool transpose : {false, true}) {
            forward.clear();
            backward.clear();
            scan_streaks(gray, width, height, transpose, forward, backward);
            if (forward.empty() && backward.empty()) continue;
            // A one-sided match can still veto a different detector.
            forward.resize(pixels);
            backward.resize(pixels);
            for (std::size_t i = 0; i < pixels; ++i) {
                const int confirmed = (forward[i] & backward[i]) & (roller | halo);
                marks[i] |= confirmed;
                periodic_marks |= confirmed;
                marks[i] |= (forward[i] | backward[i]) & protect;
            }
        }
    }
    if (periodic_marks & roller) mark_toner(marks, gray, width, height);
    const auto offset = static_cast<std::size_t>(area.y) * width + area.x;
    const bool found_background = mark_paper_background(gray.subspan(offset), area.width, area.height,
                                                        width, std::span(marks).subspan(offset), background);
    if (!periodic_marks && !found_background) return {};
    return marks;
}

std::size_t apply_paper(std::span<const uint8_t> marks, std::span<uint8_t> packed,
                        int width, int height) {
    if (width <= 0 || height <= 0 || marks.size() != static_cast<std::size_t>(width) * height)
        return 0;
    const auto row_bytes = (static_cast<std::size_t>(width) + 7) / 8;
    if (packed.size() < row_bytes * height) return 0;

    // Apply the content veto after all detectors have marked their candidates.
    std::size_t cleared = 0;
    for (int y = 0; y < height; ++y) {
        const auto source_row = static_cast<std::size_t>(y) * width;
        const auto output_row = static_cast<std::size_t>(y) * row_bytes;
        for (std::size_t x = 0; x < static_cast<std::size_t>(width); x += 8) {
            auto& byte = packed[output_row + x / 8];
            if (byte == 0xff) continue;
            const auto count = std::min<std::size_t>(8, width - x);
            const auto* flags = marks.data() + source_row + x;
            if (count == 8) {
                uint64_t group;
                std::memcpy(&group, flags, sizeof(group));
                if (!group) continue;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (!(flags[i] & (roller | halo | toner | background)) || (flags[i] & protect))
                    continue;
                const auto bit = static_cast<uint8_t>(0x80u >> i);
                if (!(byte & bit)) {
                    byte |= bit;
                    ++cleared;
                }
            }
        }
    }
    return cleared;
}

std::size_t clean_paper(std::span<const uint8_t> gray, std::span<uint8_t> packed,
                        int width, int height, PaperArea area) {
    if (width <= 0 || height <= 0 ||
        packed.size() < (static_cast<std::size_t>(width) + 7) / 8 * height)
        return 0;
    return apply_paper(analyze_paper(gray, width, height, area), packed, width, height);
}

} // namespace sd
