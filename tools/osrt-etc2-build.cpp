// SPDX-License-Identifier: GPL-3.0-or-later
// Off-device adapter for the original dcrt ETC2 cache writer.
#include "texture_cache.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

// The dcrt writer uploads after saving. Off-device it only needs to write.
namespace dcgl {
PFNGLCOMPRESSEDTEXIMAGE2DPROC glCompressedTexImage2D =
    [](GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *) {};
PFNGLTEXPARAMETERIPROC glTexParameteri = [](GLenum, GLenum, GLint) {};
}

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: osrt-etc2-build <rgba-input-dir> <cache-output-dir>\n");
        return 2;
    }
    if (setenv("DCRT_TEX_CACHE", argv[2], 1) || setenv("DCRT_TRACE_GXM", "0", 1))
        return 2;

    unsigned count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(argv[1])) {
        if (!entry.is_regular_file() || entry.path().extension() != ".rgba")
            continue;
        const auto stem = entry.path().stem().string();
        unsigned long long key;
        unsigned sw, sh, w, h, mips, flags;
        int end = 0;
        if (std::sscanf(stem.c_str(), "%16llx_%ux%u_%ux%u_%u_%8x%n",
                &key, &sw, &sh, &w, &h, &mips, &flags, &end) != 7 ||
            static_cast<size_t>(end) != stem.size() || sw != w || sh != h || mips != 1 ||
            flags > 1 || w < 8 || h < 8 || static_cast<uint64_t>(w) * h > 1024 * 1024 ||
            entry.file_size() != static_cast<uint64_t>(w) * h * 4) {
            std::fprintf(stderr, "invalid ETC2 input: %s\n", stem.c_str());
            return 1;
        }

        const bool written = dcgxm::upload_etc2_cache(w, h, w, h, 1, key, false, flags == 1,
            [&](std::vector<uint8_t> &rgba) {
                std::ifstream file(entry.path(), std::ios::binary);
                rgba.resize(static_cast<size_t>(w) * h * 4);
                if (!file.read(reinterpret_cast<char *>(rgba.data()), rgba.size()))
                    rgba.clear();
            });
        if (!written || !std::filesystem::is_regular_file(std::filesystem::path(argv[2]) / (stem + ".etc2"))) {
            std::fprintf(stderr, "ETC2 cache write failed: %s\n", stem.c_str());
            return 1;
        }
        ++count;
        std::printf("encoded %s\n", stem.c_str());
        std::fflush(stdout);
    }
    std::printf("%u ETC2 entries\n", count);
    return count ? 0 : 1;
}
