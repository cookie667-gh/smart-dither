#pragma once
#include <algorithm>
#include <cstddef>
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
    std::vector<std::jthread> workers;
    workers.reserve(static_cast<size_t>(t - 1));
    for (int i = 0; i < t - 1; ++i) {
        int y0 = static_cast<int>((static_cast<long long>(total_rows) * i) / t);
        int y1 = static_cast<int>((static_cast<long long>(total_rows) * (i + 1)) / t);
        if (y0 < y1) {
            workers.emplace_back([&fn, y0, y1]() { fn(y0, y1); });
        }
    }
    int main_y0 = static_cast<int>((static_cast<long long>(total_rows) * (t - 1)) / t);
    if (main_y0 < total_rows) {
        fn(main_y0, total_rows);
    }
}

template <typename Fn>
inline void parallel_for_jobs(int jobs, int threads, Fn&& fn) {
    parallel_for_rows(jobs, threads, [&](int first, int last) {
        for (int job = first; job < last; ++job) fn(job);
    });
}

template <typename Fn>
inline void parallel_bands(int num_bands, Fn&& fn) {
    if (num_bands <= 1) {
        fn(0, 1);
        return;
    }
    std::vector<std::jthread> workers;
    workers.reserve(static_cast<size_t>(num_bands - 1));
    for (int tid = 0; tid < num_bands - 1; ++tid) {
        workers.emplace_back([&fn, tid, num_bands]() { fn(tid, num_bands); });
    }
    fn(num_bands - 1, num_bands);
}

} // namespace sd
