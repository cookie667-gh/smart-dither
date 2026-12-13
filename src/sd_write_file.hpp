#pragma once

#include <cstddef>
#include <cstdio>
#include <filesystem>

namespace sd {

inline bool write_new_file(const std::filesystem::path& path, const void* data, std::size_t size) {
#ifdef _WIN32
    std::FILE* file = _wfopen(path.c_str(), L"wbx");
#else
    std::FILE* file = std::fopen(path.c_str(), "wbx");
#endif
    if (!file) return false;

    const bool written = std::fwrite(data, 1, size, file) == size;
    const bool closed = std::fclose(file) == 0;
    if (written && closed) return true;

    std::error_code ec;
    std::filesystem::remove(path, ec);
    return false;
}

} // namespace sd
