// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace dcgxm {

// Shared little-endian DCRTETC2 v1 file layout from dcrt.
#pragma pack(push, 1)
struct Etc2Header {
    char magic[8];
    uint32_t version, source_width, source_height, width, height, mip_count, format, payload_size;
    uint64_t source_hash;
    uint32_t payload_hash;
};
#pragma pack(pop)
static_assert(sizeof(Etc2Header) == 52);

constexpr uint32_t etc2_rgb8 = 0x9274;
constexpr uint32_t etc2_rgba8 = 0x9278;
constexpr size_t etc2_max_pixels = 1024u * 1024u;

inline uint32_t etc2_checksum(const uint8_t *bytes, size_t size) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

// Publish a complete file after closing it. Concurrent writers each use their
// own temporary file in the destination directory.
bool etc2_write_file(const std::string &path, const void *header, size_t header_size,
                     const void *data, size_t size);

} // namespace dcgxm
