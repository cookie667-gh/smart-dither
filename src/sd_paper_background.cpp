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

int read_tile(std::span<const uint8_t> gray, int width, int height, int stride, int left, int top) {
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
                return -1;
            }
            // Grain can make an isolated weak step. Protect strokes whose
            // weak edge continues along several pixels in the other axis.
            if ((std::abs(horizontal) >= 2 &&
                 coherent_step(row + x, row + x - 1, stride, y + 1, horizontal)) ||
                (std::abs(vertical) >= 2 &&
                 coherent_step(row + x, row + x - stride, 1, x + 1, vertical)))
                return -1;
            low = std::min(low, v);
            high = std::max(high, v);
            sum += v;
        }
    }
    if (high - low > 9) return -1;
    const int area = (right - left) * (bottom - top);
    return (sum + area / 2) / area;
}

// A side cannot qualify without two shaded corner tiles. Read only the
// evidence required so far and share it across all four orientations.
class PaperTiles {
public:
    PaperTiles(std::span<const uint8_t> gray, int width, int height, int stride, int cols, int rows)
        : gray_(gray), width_(width), height_(height), stride_(stride), cols_(cols),
          means_(static_cast<std::size_t>(cols) * rows, unread) {}

    int operator[](std::size_t index) {
        auto& mean = means_[index];
        if (mean == unread) {
            const int left = static_cast<int>(index % cols_) * tile_size;
            const int top = static_cast<int>(index / cols_) * tile_size;
            mean = read_tile(gray_, width_, height_, stride_, left, top);
        }
        return mean;
    }

private:
    static constexpr int unread = -2;
    std::span<const uint8_t> gray_;
    int width_, height_, stride_, cols_;
    std::vector<int> means_;
};

struct Gradient {
    int first, last;

    int tone(int along, int length) const {
        return (first * (length - 1 - along) + last * along + (length - 1) / 2) / (length - 1);
    }
    int darkest() const { return std::min(first, last); }
};

bool supported(PaperTiles& tiles, const Side& side, int depth, Gradient gradient) {
    std::array<int, 4> count{}, matching{};
    for (int along = 0; along < side.length(); ++along) {
        const auto band = static_cast<std::size_t>(along) * count.size() / side.length();
        ++count[band];
        const int expected = gradient.tone(along, side.length());
        matching[band] += std::abs(tiles[side.index(depth, along)] - expected) <= 3;
    }
    int supported_bands = 0;
    for (std::size_t band = 0; band < count.size(); ++band)
        supported_bands += matching[band] * 2 >= count[band];
    return supported_bands >= 3;
}

// Require paper at both ends of each strip and across three bands on the
// shaded side. A broad ramp can then pass through text in the middle.
int shading_depth(PaperTiles& tiles, const Side& side) {
    if (side.length() < 12 || side.depth() < 8) return 0;
    Gradient previous{};
    int rising_steps = 0, bright_rows = 0;
    for (int depth = 0; depth < side.depth(); ++depth) {
        const Gradient tone{tiles[side.index(depth, 0)],
                            tiles[side.index(depth, side.length() - 1)]};
        if (tone.darkest() < 0) return 0;
        if (!depth) {
            if (std::max(tone.first, tone.last) > 237) return 0;
        } else {
            const int a = tone.first - previous.first;
            const int b = tone.last - previous.last;
            if (std::min(a, b) < -1 || std::max(a, b) > 5) return 0;
            rising_steps += tone.darkest() > previous.darkest();
        }
        if (depth < 3 && !supported(tiles, side, depth, tone)) return 0;
        previous = tone;
        bright_rows = tone.darkest() >= 247 ? bright_rows + 1 : 0;
        if (bright_rows == 3 && rising_steps >= 4) return depth;
    }
    return 0;
}

struct Scanline {
    int first, last, low, high;
};

// Reconstruct the unprinted tone from two independent margins. For a
// transverse gradient, interpolate between them within quantization error.
// Only accept grain when it is visible in both margins along the shadow.
bool mark_shading(std::span<const uint8_t> gray, std::span<uint8_t> marks, uint8_t flag,
                  const Side& page, PaperTiles& tiles, const Side& grid) {
    const int depth = shading_depth(tiles, grid);
    if (!depth) return false;
    const int limit = depth * tile_size;
    const int length = page.length();
    const int slope = gray[page.index(0, length - 1)] - gray[page.index(0, 0)];
    std::vector<Scanline> reference;
    reference.reserve(limit);
    bool smooth = true, narrow = true;
    int noisy = 0;
    for (int d = 0; d < limit; ++d) {
        const int first = gray[page.index(d, 0)], last = gray[page.index(d, length - 1)];
        int low_a = first, high_a = first, low_b = last, high_b = last;
        for (int a = 1; a < tile_size; ++a) {
            const int v = gray[page.index(d, a)], u = gray[page.index(d, length - 1 - a)];
            low_a = std::min(low_a, v);
            high_a = std::max(high_a, v);
            low_b = std::min(low_b, u);
            high_b = std::max(high_b, u);
        }
        if (d && (first < reference.back().first || first > reference.back().first + 1 ||
                  last < reference.back().last || last > reference.back().last + 1)) smooth = false;
        if (slope == 0 ? std::abs(first - last) > 1 : (last - first) * slope < 0) smooth = false;
        const int low = std::min(low_a, low_b), high = std::max(high_a, high_b);
        noisy += high_a > low_a && high_b > low_b;
        narrow &= high - low <= 2;
        reference.push_back({first, last, low, high});
    }
    if (!smooth && (!narrow || noisy * 4 < limit * 3)) return false;

    // Exact agreement allows a smaller guard between lines of text. Under
    // tilt or grain keep the full tile as a buffer around any mismatch.
    const bool exact = smooth && slope == 0;
    const int guard = exact ? 2 : tile_size;
    const int rows = (length + guard - 1) / guard;
    const int cols = limit / guard;
    const int pitch = cols + 2;
    std::vector<uint8_t> valid(static_cast<std::size_t>(rows + 2) * pitch, 1);
    for (int d = 0; d < limit; ++d) {
        const auto [first, last, low, high] = reference[d];
        const int strip = page.far ? grid.depth() - 1 - (page.depth() - 1 - d) / tile_size : d / tile_size;
        for (int a = 0; a < length; ++a) {
            const int value = gray[page.index(d, a)];
            bool matches;
            if (!smooth) {
                matches = value >= low && value <= high && tiles[grid.index(strip, a / tile_size)] >= 0;
            } else if (!slope) {
                // Allow a one-level rounding difference in the buffer only.
                // The pixel we actually clear must match the brighter end.
                matches = value >= std::min(first, last) && value <= std::max(first, last);
            } else {
                const auto residual = (value - first) * static_cast<int64_t>(length - 1)
                                    - (last - first) * static_cast<int64_t>(a);
                matches = std::abs(residual) < length - 1 &&
                          (!a || (value - gray[page.index(d, a - 1)]) * slope >= 0) &&
                          (!d || value >= gray[page.index(d - 1, a)]);
            }
            if (!matches) valid[(a / guard + 1) * pitch + d / guard + 1] = 0;
        }
    }

    bool found = false;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x + 1 < cols; ++x) {
            const auto* center = valid.data() + (y + 1) * pitch + x + 1;
            const auto clear = [](const uint8_t* p) { return p[-1] & p[0] & p[1]; };
            if (!(clear(center - pitch) & clear(center) & clear(center + pitch))) continue;
            for (int d = x * guard; d < (x + 1) * guard; ++d) {
                for (int a = y * guard; a < std::min((y + 1) * guard, length); ++a) {
                    const auto pos = page.index(d, a);
                    if (exact && gray[pos] != std::max(reference[d].first, reference[d].last)) continue;
                    if (gray[pos] < 247) {
                        marks[pos] |= flag;
                        found = true;
                    }
                }
            }
        }
    }
    return found;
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
        // Include the allowed three-pixel drift in the safety margin. Ink
        // touching the paper boundary can push an individual sample inward.
        for (int inward = 0; inward < std::min(edge.inward - 5, sample.inward - 2); ++inward)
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

// A clipped corner exposes a single sloping edge from two directions. An
// interior triangle and a cut printed frame alone must not establish a sheet.
void mark_clipped_corner(std::span<const uint8_t> gray, std::span<uint8_t> marks, uint8_t flag,
                         const Side& horizontal, const Side& vertical,
                         const PaperEdge& row, const PaperEdge& col) {
    if (!same_backing_at_corner(gray, horizontal, vertical, row, col)) return;
    const auto sample = [](const PaperEdge& edge, bool far, int along) {
        const auto s = edge.samples[far ? edge.samples.size() - 1 - along : along];
        return (s.deviations || std::abs(s.backing - edge.backing) > 10) ? -1 : s.inward;
    };
    const auto top = [&](int x) { return sample(row, vertical.far, x); };
    const auto left = [&](int y) { return sample(col, horizontal.far, y); };
    // Measure both local offsets just beyond the largest accepted cut. A
    // tilted sheet can be a few pixels away from the median at the corner.
    const int x0 = left(row.inward + max_notch_depth + 8);
    const int y0 = top(col.inward + max_notch_depth + 8);
    if (std::abs(x0 - col.inward) > 5 || std::abs(y0 - row.inward) > 5) return;
    const auto extent = [](const auto& boundary, int start, int baseline) {
        for (int i = 3; i <= max_notch_depth; ++i) {
            const int v = boundary(start + i);
            if (v < 0) return 0;
            if (v <= baseline + 1) return i;
        }
        return 0;
    };
    const int w = extent(top, x0, y0), h = extent(left, y0, x0);
    if (std::min(w, h) < 20 || std::max(w, h) > 2 * std::min(w, h)) return;
    const auto straight = [](const auto& boundary, int start, int baseline, int width, int height) {
        for (int i = 3; i <= width + 5; ++i) {
            const int expected = baseline + height * std::max(0, width - i) / width;
            if (std::abs(boundary(start + i) - expected) > 4) return false;
        }
        return true;
    };
    if (!straight(top, x0, y0, w, h) || !straight(left, y0, x0, h, w)) return;

    for (int y = y0; y < y0 + h; ++y) {
        const int stop = std::min(x0 + w, left(y) - 2);
        for (int x = x0; x < stop; ++x) {
            if (y >= top(x) - 2) continue;
            const auto pos = horizontal.index(y, vertical.far ? horizontal.length() - 1 - x : x);
            if (gray[pos] == row.backing && gray[pos] == col.backing)
                marks[pos] |= flag;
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
    for (std::size_t a = 0; a < 2; ++a) {
        for (std::size_t b = 2; b < sides.size(); ++b) {
            if (confirmed[a] && confirmed[b])
                mark_clipped_corner(gray, marks, flag, sides[a], sides[b], edges[a], edges[b]);
        }
    }
    return true;
}

} // namespace

bool mark_paper_background(std::span<const uint8_t> gray, int width, int height, int stride,
                           std::span<uint8_t> marks, uint8_t flag) {
    const int cols = 1 + (width - 1) / tile_size;
    const int rows = 1 + (height - 1) / tile_size;
    if (std::min(cols, rows) < 8 || std::max(cols, rows) < 12) return false;

    PaperTiles tiles(gray, width, height, stride, cols, rows);
    bool found = false;
    for (const bool vertical : {false, true}) {
        for (const bool far : {false, true}) {
            const Side grid{cols, rows, cols, vertical, far};
            const Side page{width, height, stride, vertical, far};
            found |= mark_shading(gray, marks, flag, page, tiles, grid);
        }
    }
    const bool found_outside = mark_outside_page(gray, width, height, stride, marks, flag);
    return found || found_outside;
}

} // namespace sd
