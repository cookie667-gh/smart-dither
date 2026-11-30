#pragma once
#include <algorithm>
#include <thread>
#include <vector>

namespace sd {

inline int resolve_threads(int max_threads) {
    int hw = static_cast<int>(std::thread::hardware_concurrency());
    if (hw < 1) hw = 1;
    if (max_threads > 0 && hw > max_threads) hw = max_threads;
    if (hw > 16) hw = 16;
    return hw;
}

template <typename Fn>
inline void parallel_for_rows(int total_rows, int nthr, Fn&& fn) {
    if (total_rows <= 0) return;
    int t = std::min(std::max(1, nthr), total_rows);
    if (t == 1) {
        fn(0, total_rows);
        return;
    }
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(t - 1));
    int chunk = (total_rows + t - 1) / t;
    for (int i = 0; i < t; ++i) {
        int y0 = i * chunk;
        int y1 = std::min(total_rows, y0 + chunk);
        if (y0 >= y1) break;
        if (i == t - 1) {
            fn(y0, y1);
        } else {
            workers.emplace_back([&fn, y0, y1]() { fn(y0, y1); });
        }
    }
    for (auto& w : workers) w.join();
}

template <typename Fn>
inline void parallel_bands(int num_bands, Fn&& fn) {
    if (num_bands <= 1) {
        fn(0, 1);
        return;
    }
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(num_bands - 1));
    for (int tid = 0; tid < num_bands - 1; ++tid) {
        workers.emplace_back([&fn, tid, num_bands]() { fn(tid, num_bands); });
    }
    fn(num_bands - 1, num_bands);
    for (auto& w : workers) w.join();
}

} // namespace sd
