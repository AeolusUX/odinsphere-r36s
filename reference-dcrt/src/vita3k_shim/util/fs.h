// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for Vita3K's util/fs.h: just what the shader recompiler uses.
#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace fs_utils {
inline fs::path utf8_to_path(const std::string &s) { return fs::path(s); }

template <typename T>
bool read_data(const fs::path &path, std::vector<T> &out)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        return false;
    out.resize(static_cast<size_t>(f.tellg()) / sizeof(T));
    f.seekg(0);
    return static_cast<bool>(f.read(reinterpret_cast<char *>(out.data()), out.size() * sizeof(T)));
}
} // namespace fs_utils
