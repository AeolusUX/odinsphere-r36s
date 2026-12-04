// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from dcrt's offline and first-exit RGBA-to-ETC2 encoder.
#include "etc2_cache.h"

#include <Etc.h>
#include <EtcErrorMetric.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace fs = std::filesystem;
using namespace dcgxm;

static bool encode(const fs::directory_entry &entry, const fs::path &dir, bool consume) {
    const auto stem = entry.path().stem().string();
    unsigned long long key;
    unsigned sw, sh, w, h, mips, flags;
    int end = 0;
    if (std::sscanf(stem.c_str(), "%16llx_%ux%u_%ux%u_%u_%8x%n",
            &key, &sw, &sh, &w, &h, &mips, &flags, &end) != 7 ||
        static_cast<size_t>(end) != stem.size() || mips != 1 || flags > 1 ||
        sw != w || sh != h || w < 8 || h < 8 || w % 4 || h % 4 ||
        uint64_t(w) * h > etc2_max_pixels || entry.file_size() != uint64_t(w) * h * 4)
        return false;

    const auto start = std::chrono::steady_clock::now();
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    std::ifstream file(entry.path(), std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(rgba.data()), rgba.size()) ||
        file.peek() != std::char_traits<char>::eof())
        return false;

    bool alpha = false;
    std::vector<float> pixels(rgba.size());
    for (size_t i = 0; i < rgba.size(); ++i) {
        pixels[i] = rgba[i] / 255.0f;
        if (i % 4 == 3 && rgba[i] != 255)
            alpha = true;
    }
    Etc::Image image(pixels.data(), w, h, Etc::RGBA);
    const unsigned jobs = consume ? 1 : 4;
    image.Encode(alpha ? Etc::Image::Format::RGBA8 : Etc::Image::Format::RGB8,
        Etc::RGBA, 10.0f, jobs, jobs);
    const std::unique_ptr<uint8_t[]> blocks(image.GetEncodingBits());
    const uint32_t bytes = image.GetEncodingBitsBytes();
    if (!blocks || bytes != (w / 4) * (h / 4) * (alpha ? 16u : 8u))
        return false;

    const Etc2Header header = {{'D','C','R','T','E','T','C','2'}, 1, sw, sh, w, h, 1,
        alpha ? etc2_rgba8 : etc2_rgb8, bytes, key, etc2_checksum(blocks.get(), bytes)};
    const auto output = (dir / (stem + ".etc2")).string();
    if (!etc2_write_file(output, &header, sizeof header, blocks.get(), bytes))
        return false;
    if (consume && !fs::remove(entry.path()))
        return false;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("encoded %s: %u bytes, format %#x, %.1f ms\n", stem.c_str(), bytes, header.format, ms);
    return true;
}

int prebuild_main(int argc, char **argv);

int main(int argc, char **argv) {
    // --from-game <gamedata> <cache>: build the cache from the game archives.
    if (argc >= 2 && std::string(argv[1]) == "--from-game")
        return prebuild_main(argc - 1, argv + 1);
    const bool consume = argc == 4 && std::string(argv[3]) == "--consume";
    if (argc != 3 && !consume) {
        std::fprintf(stderr, "usage: osrt-etc2-build <rgba-input-dir> <cache-output-dir> [--consume]\n");
        return 2;
    }
    try {
        fs::create_directories(argv[2]);
        std::vector<fs::directory_entry> sources;
        for (const auto &entry : fs::directory_iterator(argv[1]))
            if (entry.is_regular_file() && entry.path().extension() == ".rgba")
                sources.push_back(entry);
        unsigned count = 0, failed = 0;
        for (const auto &entry : sources) {
            if (!encode(entry, argv[2], consume)) {
                std::fprintf(stderr, "could not encode %s\n", entry.path().string().c_str());
                ++failed;
                continue;
            }
            ++count;
        }
        std::printf("%u ETC2 entries, %u failed\n", count, failed);
        return count && !failed ? 0 : 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "ETC2 cache build: %s\n", error.what());
        return 1;
    }
}
