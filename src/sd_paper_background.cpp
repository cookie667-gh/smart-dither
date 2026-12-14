#include "sd_paper_background.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <utility>
#include <vector>

namespace sd {
namespace {

constexpr int tile_size = 24;
constexpr int min_paper_tone = 216;
constexpr int max_local_step = 3;

struct Side {
    int width;
    int height;
    int stride;
    bool left_or_right;
    bool far;

    int length() const { return left_or_right ? height : width; }
    int depth() const { return left_or_right ? width : height; }

    std::size_t index(int inward, int along) const {
        const int offset = far ? depth() - 1 - inward : inward;
        const int x = left_or_right ? offset : along;
        const int y = left_or_right ? along : offset;
        return static_cast<std::size_t>(y) * stride + x;
    }
};

struct PaperTile {
    int mean = -1;
    int low = 0;
    int high = 255;
};

bool coherent_step(const uint8_t* current, const uint8_t* neighbor, std::ptrdiff_t stride,
                   int available, int delta) {
    const int span = std::abs(delta) == max_local_step ? 4 : 6;
    if (available < span) return false;
    for (int i = 1; i < span; ++i) {
        const auto offset = i * stride;
        if (current[-offset] - neighbor[-offset] != delta) return false;
    }
    return true;
}

PaperTile read_tile(std::span<const uint8_t> gray, int width, int height, int stride, int left, int top) {
    const int right = left + std::min(tile_size, width - left);
    const int bottom = top + std::min(tile_size, height - top);
    int low = 255, high = 0, sum = 0;
    for (int y = top; y < bottom; ++y) {
        const auto* row = gray.data() + static_cast<std::size_t>(y) * stride;
        for (int x = left; x < right; ++x) {
            const int v = row[x];
            const int horizontal = x > 0 ? v - row[x - 1] : 0;
            const int vertical = y > 0 ? v - (row - stride)[x] : 0;
            if (v < min_paper_tone || std::abs(horizontal) > max_local_step ||
                std::abs(vertical) > max_local_step) {
                return {};
            }
            // Grain can make an isolated weak step. Protect strokes whose
            // weak edge continues along several pixels in the other axis.
            if ((std::abs(horizontal) >= 2 &&
                 coherent_step(row + x, row + x - 1, stride, y + 1, horizontal)) ||
                (std::abs(vertical) >= 2 &&
                 coherent_step(row + x, row + x - stride, 1, x + 1, vertical)))
                return {};
            low = std::min(low, v);
            high = std::max(high, v);
            sum += v;
        }
    }
    if (high - low > 9) return {};
    const int area = (right - left) * (bottom - top);
    return {(sum + area / 2) / area, low, high};
}

int paper_tone(const std::vector<PaperTile>& tiles, const Side& side, int depth,
               std::vector<int>& samples) {
    // Once the first three strips established a broad shadow, matching paper
    // at both ends can carry the estimate past text in the middle.
    if (depth >= 3) {
        const int first = tiles[side.index(depth, 0)].mean;
        const int last = tiles[side.index(depth, side.length() - 1)].mean;
        if (first >= 0 && last >= 0 && std::abs(first - last) <= 2)
            return (first + last + 1) / 2;
    }
    samples.clear();
    for (int along = 0; along < side.length(); ++along) {
        const auto& tile = tiles[side.index(depth, along)];
        if (tile.mean >= 0) samples.push_back(tile.mean);
    }
    if (samples.size() * 2 < static_cast<std::size_t>(side.length())) return -1;

    const auto middle = samples.begin() + samples.size() / 2;
    std::nth_element(samples.begin(), middle, samples.end());
    const int tone = *middle;
    std::array<int, 4> count{}, matching{};
    for (int along = 0; along < side.length(); ++along) {
        const auto band = static_cast<std::size_t>(along) * count.size() / side.length();
        ++count[band];
        matching[band] += std::abs(tiles[side.index(depth, along)].mean - tone) <= 3;
    }
    int supported_bands = 0;
    for (std::size_t band = 0; band < count.size(); ++band)
        supported_bands += matching[band] * 2 >= count[band];
    return supported_bands >= 3 ? tone : -1;
}

std::vector<int> illumination_profile(const std::vector<PaperTile>& tiles, const Side& side) {
    if (side.length() < 12 || side.depth() < 8) return {};

    std::vector<int> profile, samples;
    samples.reserve(side.length());
    int rising_steps = 0, bright_rows = 0;
    for (int depth = 0; depth < side.depth(); ++depth) {
        const int tone = paper_tone(tiles, side, depth, samples);
        if (tone < 0) return {};
        // A shaded side must reach both corners in the first two strips.
        // This rejects inset artwork even when it fills most of the edge.
        if (depth < 2 && (std::abs(tiles[side.index(depth, 0)].mean - tone) > 3 ||
                          std::abs(tiles[side.index(depth, side.length() - 1)].mean - tone) > 3))
            return {};
        if (profile.empty()) {
            if (tone > 237) return {};
        } else {
            const int step = tone - profile.back();
            if (step < -1 || step > 5) return {};
            rising_steps += step > 0;
        }
        profile.push_back(tone);
        bright_rows = tone >= 247 ? bright_rows + 1 : 0;
        if (bright_rows == 3 && rising_steps >= 4) return profile;
    }
    return {};
}

bool smooth_neighborhood(const std::vector<PaperTile>& tiles, const Side& side,
                         const std::vector<int>& profile, int depth, int along) {
    // A tile and its neighbors must agree with the overall shading. A local
    // stroke or a patch of a different tone leaves a guard band around it.
    for (int d = std::max(0, depth - 1); d <= depth + 1; ++d) {
        for (int a = std::max(0, along - 1); a <= std::min(side.length() - 1, along + 1); ++a) {
            const auto& tile = tiles[side.index(d, a)];
            if (std::abs(tile.mean - profile[d]) > 2 ||
                tile.low < profile[d] - 4 || tile.high > profile[d] + 4)
                return false;
        }
    }
    return true;
}

struct EdgeSample {
    int inward = -1;
    int backing = 0;
    int deviations = 0;
};

struct PaperEdge {
    int inward = -1;
    int backing = 0;
    std::vector<EdgeSample> samples;
};

constexpr int min_edge_margin = 12;
constexpr int max_notch_depth = 72;

EdgeSample read_edge_sample(std::span<const uint8_t> gray, const Side& side, int along, int limit) {
    const int backing = gray[side.index(0, along)];
    if (backing < 30 || backing > 175) return {};
    for (int inward = 1; inward < 4; ++inward)
        if (std::abs(static_cast<int>(gray[side.index(inward, along)]) - backing) > 8) return {};

    int bright_run = 0, deviations = 0;
    constexpr int min_bright_run = 12;
    for (int inward = 4; inward <= limit; ++inward) {
        const int v = gray[side.index(inward, along)];
        if (v >= 222) {
            if (++bright_run == min_bright_run) {
                const int start = inward + 1 - min_bright_run;
                if (start >= min_edge_margin && deviations <= 2 + start / 8)
                    return {start, backing, deviations};
                return {};
            }
        } else {
            deviations += bright_run + (std::abs(v - backing) > 14);
            bright_run = 0;
        }
    }
    return {};
}

int median(std::vector<int>& values) {
    const auto middle = values.begin() + values.size() / 2;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

PaperEdge find_paper_edge(std::span<const uint8_t> gray, const Side& side) {
    PaperEdge edge;
    if (side.length() < 300 || side.depth() < 200) return edge;
    const int max_margin = std::min(120, side.depth() / 8);
    const int limit = std::min(side.depth() - 1, max_margin + max_notch_depth + 12);
    const int start = side.length() / 8;
    const int end = side.length() - start;
    std::vector<int> offsets, shades;
    edge.samples.resize(side.length());
    for (int along = 0; along < side.length(); ++along) {
        const auto sample = read_edge_sample(gray, side, along, limit);
        edge.samples[along] = sample;
        if (along >= start && along < end && sample.inward >= 0 && sample.inward <= max_margin) {
            offsets.push_back(sample.inward);
            shades.push_back(sample.backing);
        }
    }
    if (offsets.size() * 4 < static_cast<std::size_t>(end - start) * 3) return {};

    const int expected = median(offsets);
    const int backing = median(shades);
    int matching = 0;
    for (int along = start; along < end; ++along) {
        const auto sample = edge.samples[along];
        matching += std::abs(sample.inward - expected) <= 3 &&
                    std::abs(sample.backing - backing) <= 10;
    }
    if (matching * 4 < (end - start) * 3) return {};

    edge.inward = expected;
    edge.backing = backing;
    return edge;
}

bool same_backing_at_corner(std::span<const uint8_t> gray, const Side& top_or_bottom,
                            const Side& left_or_right, const PaperEdge& a, const PaperEdge& b) {
    if (a.inward < 0 || b.inward < 0 || std::abs(a.backing - b.backing) > 10) return false;
    for (int dy = 1; dy <= 5; ++dy) {
        for (int dx = 1; dx <= 5; ++dx) {
            const int x = left_or_right.far ? top_or_bottom.length() - 1 - dx : dx;
            const int v = gray[top_or_bottom.index(dy, x)];
            if (std::abs(v - a.backing) > 14 || std::abs(v - b.backing) > 14) return false;
        }
    }
    return true;
}

bool rounded_notch(const PaperEdge& edge, int begin, int end) {
    // Limit this to a small, rounded gap that opens into the measured backing.
    // A disconnected dark spot, line or interior hole has no such connection.
    const int length = end - begin;
    if (length < 16 || length > 150 || begin == 0 || end == static_cast<int>(edge.samples.size()))
        return false;
    const auto matches_edge = [&](int row) {
        const auto sample = edge.samples[row];
        return std::abs(sample.inward - edge.inward) <= 4 &&
               std::abs(sample.backing - edge.backing) <= 10;
    };
    if (!matches_edge(begin - 1) || !matches_edge(end)) return false;

    const auto offset = [&](int row) { return edge.samples[row].inward - edge.inward; };
    int peak = 0;
    for (int row = begin; row < end; ++row) {
        if (edge.samples[row].deviations > 3 || std::abs(offset(row) - offset(row - 1)) > 10)
            return false;
        peak = std::max(peak, offset(row));
    }
    if (peak < 14 || length < peak || length > 4 * peak ||
        offset(begin) * 2 > peak || offset(end - 1) * 2 > peak)
        return false;
    for (int i = 0; i < length / 2; ++i) {
        if (std::abs(offset(begin + i) - offset(end - 1 - i)) > std::max(6, peak / 4))
            return false;
    }
    return true;
}

std::vector<std::pair<int, int>> find_notches(const Side& side, const PaperEdge& edge) {
    std::vector<std::pair<int, int>> notches;
    const auto recession = [&](int along) {
        const auto sample = edge.samples[along];
        return sample.inward > edge.inward + 4 &&
               sample.inward <= edge.inward + max_notch_depth &&
               std::abs(sample.backing - edge.backing) <= 10;
    };
    for (int begin = 0; begin < side.length(); ) {
        if (!recession(begin)) {
            ++begin;
            continue;
        }
        int end = begin + 1;
        while (end < side.length() && recession(end)) ++end;
        if (rounded_notch(edge, begin, end)) notches.emplace_back(begin, end);
        begin = end;
    }
    return notches;
}

int edge_drift(const Side& side, const PaperEdge& edge) {
    const auto representative = [&](int start, int end) {
        std::vector<int> offsets;
        for (int along = start; along < end; ++along) {
            const auto sample = edge.samples[along];
            if (std::abs(sample.inward - edge.inward) <= 3 &&
                std::abs(sample.backing - edge.backing) <= 10)
                offsets.push_back(sample.inward);
        }
        return offsets.size() * 3 >= static_cast<std::size_t>(end - start) * 2
            ? median(offsets) : -1;
    };
    const int first = representative(side.length() / 8, side.length() / 3);
    const int last = representative(side.length() - side.length() / 3,
                                    side.length() - side.length() / 8);
    if (first < 0 || last < 0 || std::abs(last - first) < 2) return 0;
    return last - first;
}

void mark_exterior(std::span<const uint8_t> gray, std::span<uint8_t> marks, uint8_t flag,
                   const Side& side, const PaperEdge& edge,
                   const std::vector<std::pair<int, int>>& notches) {
    for (int along = 0; along < side.length(); ++along) {
        const auto sample = edge.samples[along];
        if (sample.inward < 0 || std::abs(sample.backing - edge.backing) > 10) continue;
        for (int inward = 0; inward < std::min(edge.inward, sample.inward) - 2; ++inward)
            marks[side.index(inward, along)] |= flag;
    }
    for (const auto& [begin, end] : notches) {
        for (int along = begin; along < end; ++along) {
            for (int inward = edge.inward - 1; inward < edge.samples[along].inward - 1; ++inward) {
                const auto pos = side.index(inward, along);
                if (std::abs(static_cast<int>(gray[pos]) - edge.backing) <= 14) marks[pos] |= flag;
            }
        }
    }
}

bool mark_outside_page(std::span<const uint8_t> gray, int width, int height, int stride,
                       std::span<uint8_t> marks, uint8_t flag) {
    const std::array<Side, 4> sides{{
        {width, height, stride, false, false}, {width, height, stride, false, true},
        {width, height, stride, true, false}, {width, height, stride, true, true}
    }};
    std::array<PaperEdge, 4> edges;
    for (std::size_t i = 0; i < sides.size(); ++i)
        edges[i] = find_paper_edge(gray, sides[i]);

    // Join edges only if their shared corner has the same dark backing.
    std::array<bool, 4> confirmed{};
    for (std::size_t a = 0; a < 2; ++a) {
        for (std::size_t b = 2; b < sides.size(); ++b) {
            if (same_backing_at_corner(gray, sides[a], sides[b], edges[a], edges[b]))
                confirmed[a] = confirmed[b] = true;
        }
    }

    if (std::count(confirmed.begin(), confirmed.end(), true) < 3) return false;

    std::array<std::vector<std::pair<int, int>>, 4> notches;
    std::array<int, 4> drift{};
    bool has_notch = false;
    for (std::size_t i = 0; i < sides.size(); ++i) {
        if (!confirmed[i]) continue;
        notches[i] = find_notches(sides[i], edges[i]);
        has_notch |= !notches[i].empty();
        drift[i] = edge_drift(sides[i], edges[i]);
    }
    // A flat rectangle could be a printed frame. Look for an opening in
    // the contour or the opposite edge shifts of a slightly tilted sheet.
    if (!has_notch && drift[0] * drift[1] >= 0 && drift[2] * drift[3] >= 0) return false;

    for (std::size_t i = 0; i < sides.size(); ++i) {
        if (confirmed[i]) mark_exterior(gray, marks, flag, sides[i], edges[i], notches[i]);
    }
    return true;
}

} // namespace

bool mark_paper_background(std::span<const uint8_t> gray, int width, int height, int stride,
                           std::span<uint8_t> marks, uint8_t flag) {
    const int cols = 1 + (width - 1) / tile_size;
    const int rows = 1 + (height - 1) / tile_size;
    if (std::min(cols, rows) < 8 || std::max(cols, rows) < 12) return false;

    std::vector<PaperTile> tiles(static_cast<std::size_t>(cols) * rows);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x)
            tiles[static_cast<std::size_t>(y) * cols + x] =
                read_tile(gray, width, height, stride, x * tile_size, y * tile_size);

    bool found = false;
    for (const bool vertical : {false, true}) {
        for (const bool far : {false, true}) {
            const Side side{cols, rows, cols, vertical, far};
            const auto profile = illumination_profile(tiles, side);
            for (int depth = 0; depth + 1 < static_cast<int>(profile.size()) && profile[depth] < 247; ++depth) {
                for (int along = 0; along < side.length(); ++along) {
                    if (!smooth_neighborhood(tiles, side, profile, depth, along)) continue;
                    const auto tile = side.index(depth, along);
                    const int top = static_cast<int>(tile / cols) * tile_size;
                    const int left = static_cast<int>(tile % cols) * tile_size;
                    const int bottom = top + std::min(tile_size, height - top);
                    const int right = left + std::min(tile_size, width - left);
                    for (int y = top; y < bottom; ++y) {
                        auto* row = marks.data() + static_cast<std::size_t>(y) * stride;
                        for (int x = left; x < right; ++x) row[x] |= flag;
                    }
                    found = true;
                }
            }
        }
    }
    const bool found_outside = mark_outside_page(gray, width, height, stride, marks, flag);
    return found || found_outside;
}

} // namespace sd
