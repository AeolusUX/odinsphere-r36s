// SPDX-License-Identifier: GPL-3.0-or-later
// GXM texture decoding and upload for OpenGL ES 3.1. The memory layout walk
// (mips, cube faces, alignment), the decoders and the swizzle tables are
// Vita3K's (renderer/src/texture/cache.cpp, renderer/src/gl/texture.cpp and
// texture_formats.cpp); the format choice is reworked for GLES, which has no
// 16-bit normalized, BGRA or RGTC/BPTC formats in core.
#include "texture.h"
#include "../video.h"
#include "etc2_cache.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <gxm/functions.h>
#include <renderer/functions.h>
#include <util/align.h>

using namespace dcgl;
using namespace renderer::texture;

namespace dcgxm {

bool g_s3tc;
double g_upload_cpu_ms, g_upload_gl_ms;

static void warn_once(SceGxmTextureBaseFormat fmt, const char *what) {
    static uint64_t seen;
    const unsigned bit = (static_cast<uint32_t>(fmt) >> 24) & 63;
    if (!(seen & (1ull << bit))) {
        seen |= 1ull << bit;
        std::fprintf(stderr, "[dcrt] gxm: texture base format %#x: %s\n",
                     static_cast<unsigned>(fmt), what);
    }
}

GLenum texture_target(const SceGxmTexture &texture) {
    const auto type = texture.texture_type();
    return (type == SCE_GXM_TEXTURE_CUBE || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY)
        ? GL_TEXTURE_CUBE_MAP
        : GL_TEXTURE_2D;
}

static uint16_t get_upload_mip(uint16_t true_mip, uint16_t width, uint16_t height) {
    const uint16_t max_mip = static_cast<uint16_t>(std::bit_width(static_cast<unsigned>(std::min(width, height))));
    return std::min(true_mip, max_mip);
}

uint32_t texture_source_size(const SceGxmTexture &texture) {
    const auto texture_type = texture.texture_type();
    const bool is_cube = (texture_type == SCE_GXM_TEXTURE_CUBE) || (texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY);
    const uint32_t width = gxm::get_width(texture);
    const uint32_t height = gxm::get_height(texture);
    const uint32_t total_mip = get_upload_mip(texture.true_mip_count(), width, height);
    if (total_mip <= 1 && !is_cube)
        return gxm::texture_size_first_mip(texture);

    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    const uint32_t bpp = gxm::bits_per_pixel(base_format);

    uint32_t face_total_count = 1;
    uint32_t face_align_bytes = 4;
    if (is_cube) {
        face_total_count = 6;
        if (texture.mip_count != 0xF) {
            const bool c1 = width >= 32 && height >= 32 && (bpp <= 8 || gxm::is_block_compressed_format(base_format));
            const bool c2 = width >= 16 && height >= 16 && (bpp == 16 || bpp == 32);
            const bool c3 = width >= 8 && height >= 8 && bpp == 64;
            if (c1 || c2 || c3)
                face_align_bytes = 2048;
        }
    }

    uint32_t layout_width = width;
    uint32_t layout_height = height;
    if (texture.mip_count != 0xF || texture_type != SCE_GXM_TEXTURE_LINEAR) {
        layout_width = next_power_of_two(width);
        layout_height = next_power_of_two(height);
    }

    auto [block_width, block_height] = gxm::get_block_size(base_format);
    const uint32_t block_size = (block_width * block_height * bpp) / 8;
    const uint32_t block_shift = std::bit_width(block_width * block_height) - 1;

    uint32_t align_width = block_width;
    uint32_t align_height = block_height;
    if (texture_type == SCE_GXM_TEXTURE_LINEAR) {
        align_width = std::max(align_width, 8U);
    } else if (texture_type == SCE_GXM_TEXTURE_TILED) {
        align_width = std::max(align_width, 32U);
        align_height = std::max(align_height, 32U);
    }

    const bool all_mips = is_cube && texture.mip_count != 0xF;
    uint32_t size = 0;
    for (uint32_t face = 0; face < face_total_count; face++) {
        uint32_t mip_width = layout_width;
        uint32_t mip_height = layout_height;
        for (uint32_t mip = 0; mip_width > 0 && mip_height > 0 && (mip < total_mip || all_mips); mip++) {
            const uint32_t nb_pixels = align(mip_width, align_width) * align(mip_height, align_height);
            size += (nb_pixels >> block_shift) * block_size;
            mip_width /= 2;
            mip_height /= 2;
        }
        size = align(size, face_align_bytes);
    }
    return size;
}

// ---- GL formats -----------------------------------------------------------

struct GlFormat {
    GLenum internal = 0, format = 0, type = 0;
    // 16-bit normalized formats have no GLES equivalent: they are turned
    // into half floats with this many components (0 = no conversion).
    int unorm16_components = 0;
    bool unorm16_signed = false;
};

static bool gl_format(SceGxmTextureBaseFormat f, GlFormat &out) {
    switch (f) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8: out = { GL_R8, GL_RED, GL_UNSIGNED_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8: out = { GL_R8_SNORM, GL_RED, GL_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8: out = { GL_RG8, GL_RG, GL_UNSIGNED_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8: out = { GL_RG8_SNORM, GL_RG, GL_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8: out = { GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8: out = { GL_RGB8_SNORM, GL_RGB, GL_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8: out = { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8: out = { GL_RGBA8_SNORM, GL_RGBA, GL_BYTE }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4: out = { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4 }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5: out = { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5 }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5: out = { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1 }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16: out = { GL_R16F, GL_RED, GL_HALF_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16: out = { GL_RG16F, GL_RG, GL_HALF_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16: out = { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32: out = { GL_R32F, GL_RED, GL_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32: out = { GL_RG32F, GL_RG, GL_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32: out = { GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32: out = { GL_R32I, GL_RED_INTEGER, GL_INT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32: out = { GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10: out = { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10: out = { GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9: out = { GL_RGB16F, GL_RGB, GL_HALF_FLOAT }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16: out = { GL_R16F, GL_RED, GL_HALF_FLOAT, 1, false }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16: out = { GL_R16F, GL_RED, GL_HALF_FLOAT, 1, true }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16: out = { GL_RG16F, GL_RG, GL_HALF_FLOAT, 2, false }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16: out = { GL_RG16F, GL_RG, GL_HALF_FLOAT, 2, true }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16: out = { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 4, false }; return true;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16: out = { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 4, true }; return true;
    default:
        return false;
    }
}

static uint16_t half_from_float(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFF;
    if (exp <= 0)
        return static_cast<uint16_t>(sign); // tiny values flush to zero
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00);
    return static_cast<uint16_t>(sign | (exp << 10) | (mant >> 13));
}

static void unorm16_to_half(std::vector<uint8_t> &dst, const void *src, size_t count, bool is_signed) {
    dst.resize(count * 2);
    auto *out = reinterpret_cast<uint16_t *>(dst.data());
    for (size_t i = 0; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, static_cast<const uint8_t *>(src) + i * 2, 2);
        float f = is_signed ? std::max(static_cast<int16_t>(v) / 32767.0f, -1.0f) : v / 65535.0f;
        out[i] = half_from_float(f);
    }
}

// Vita3K's swizzled_texture_to_linear_texture decodes a Morton index per
// texel and copies it with a variable-size memcpy, which made new character
// art take tens of milliseconds to upload on the O30S. Same layout, with
// per-column and per-row index tables and fixed-size copies.
// A growable buffer that, unlike std::vector, doesn't zero what it adds:
// the decoders overwrite all of it, and zeroing a 16 MB picture cost time.
struct Scratch {
    std::unique_ptr<uint8_t[]> p;
    size_t n = 0;
    void resize(size_t m) {
        if (m > n) {
            p.reset(new uint8_t[m]);
            n = m;
        }
    }
    uint8_t *data() { return p.get(); }
    // Large buffers go back to the system after each upload (memory is
    // tight on 1 GB devices).
    void trim() {
        if (n > (4u << 20)) {
            p.reset();
            n = 0;
        }
    }
};

template <typename T>
static void unswizzle_rows(T *dst, const T *src, uint32_t width, uint32_t height, const std::vector<uint32_t> &tx,
    const std::vector<uint32_t> &ty) {
    for (uint32_t y = 0; y < height; y++) {
        const T *s = src + ty[y];
        T *d = dst + static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; x++)
            d[x] = s[tx[x]];
    }
}

static void unswizzle_fast(uint8_t *dest, const uint8_t *src, uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp % 8 != 0 || !width || !height)
        return;
    const uint32_t bytes = bpp / 8;
    const uint32_t min = std::min(width, height);
    const uint32_t k = std::bit_width(min) - 1;
    auto spread = [](uint32_t v) {
        v &= 0xFFFF;
        v = (v | (v << 8)) & 0x00FF00FF;
        v = (v | (v << 4)) & 0x0F0F0F0F;
        v = (v | (v << 2)) & 0x33333333;
        v = (v | (v << 1)) & 0x55555555;
        return v;
    };
    std::vector<uint32_t> tx(width), ty(height);
    for (uint32_t x = 0; x < width; x++)
        tx[x] = (spread(x & (min - 1)) << 1) | (width > height ? (x >> k) << (2 * k) : 0);
    for (uint32_t y = 0; y < height; y++)
        ty[y] = spread(y & (min - 1)) | (height > width ? (y >> k) << (2 * k) : 0);
    switch (bytes) {
    case 1: unswizzle_rows(dest, src, width, height, tx, ty); break;
    case 2: unswizzle_rows(reinterpret_cast<uint16_t *>(dest), reinterpret_cast<const uint16_t *>(src), width, height, tx, ty); break;
    case 4: unswizzle_rows(reinterpret_cast<uint32_t *>(dest), reinterpret_cast<const uint32_t *>(src), width, height, tx, ty); break;
    case 8: unswizzle_rows(reinterpret_cast<uint64_t *>(dest), reinterpret_cast<const uint64_t *>(src), width, height, tx, ty); break;
    default:
        swizzled_texture_to_linear_texture(dest, src, static_cast<uint16_t>(width), static_cast<uint16_t>(height),
            static_cast<uint8_t>(bpp));
        break;
    }
}

// BC1-3 decoding fused with the block unswizzle, writing RGBA8 straight to
// the output (Vita3K resolves the Z-order into a copy first, then decodes
// through a 16-texel temporary). With half set, each 4x4 block becomes 2x2
// averaged texels: the intro's 2048x2048 character art is far larger than a
// 640x480 screen, and decoding it at full size took 300 ms or more.
static void bc_block(const uint8_t *b, int fmt, uint32_t px[16]) {
    const uint8_t *c = fmt == 1 ? b : b + 8;
    const uint32_t n0 = c[0] | (c[1] << 8), n1 = c[2] | (c[3] << 8);
    uint32_t r0 = (n0 & 0xF800) >> 8, g0 = (n0 & 0x07E0) >> 3, b0 = (n0 & 0x001F) << 3;
    uint32_t r1 = (n1 & 0xF800) >> 8, g1 = (n1 & 0x07E0) >> 3, b1 = (n1 & 0x001F) << 3;
    r0 = (r0 | (r0 >> 5)) & 0xFF; r1 = (r1 | (r1 >> 5)) & 0xFF;
    g0 = (g0 | (g0 >> 6)) & 0xFF; g1 = (g1 | (g1 >> 6)) & 0xFF;
    b0 = (b0 | (b0 >> 5)) & 0xFF; b1 = (b1 | (b1 >> 5)) & 0xFF;
    uint32_t pal[4];
    pal[0] = 0xFF000000u | (b0 << 16) | (g0 << 8) | r0;
    pal[1] = 0xFF000000u | (b1 << 16) | (g1 << 8) | r1;
    if (n0 > n1) {
        pal[2] = 0xFF000000u | (((2 * b0 + b1 + 1) / 3) << 16) | (((2 * g0 + g1 + 1) / 3) << 8) | ((2 * r0 + r1 + 1) / 3);
        pal[3] = 0xFF000000u | (((2 * b1 + b0 + 1) / 3) << 16) | (((2 * g1 + g0 + 1) / 3) << 8) | ((2 * r1 + r0 + 1) / 3);
    } else {
        pal[2] = 0xFF000000u | (((b0 + b1) / 2) << 16) | (((g0 + g1) / 2) << 8) | ((r0 + r1) / 2);
        pal[3] = 0;
    }
    const uint32_t idx = c[4] | (c[5] << 8) | (c[6] << 16) | (static_cast<uint32_t>(c[7]) << 24);
    for (int i = 0; i < 16; i++)
        px[i] = pal[(idx >> (2 * i)) & 3];
    if (fmt == 2) {
        for (int i = 0; i < 8; i++) {
            const uint32_t lo = b[i] & 0x0F, hi = b[i] >> 4;
            px[2 * i] = (px[2 * i] & 0x00FFFFFF) | ((lo | (lo << 4)) << 24);
            px[2 * i + 1] = (px[2 * i + 1] & 0x00FFFFFF) | ((hi | (hi << 4)) << 24);
        }
    } else if (fmt == 3) {
        const uint32_t a0 = b[0], a1 = b[1];
        uint32_t a[8] = { a0, a1 };
        if (a0 > a1) {
            for (int k = 1; k <= 6; k++)
                a[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
        } else {
            for (int k = 1; k <= 4; k++)
                a[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5;
            a[6] = 0;
            a[7] = 255;
        }
        const uint64_t bits = b[2] | (b[3] << 8) | (static_cast<uint64_t>(b[4]) << 16) | (static_cast<uint64_t>(b[5]) << 24)
            | (static_cast<uint64_t>(b[6]) << 32) | (static_cast<uint64_t>(b[7]) << 40);
        for (int i = 0; i < 16; i++)
            px[i] = (px[i] & 0x00FFFFFF) | (a[(bits >> (3 * i)) & 7] << 24);
    }
}

// width/height: the texture's memory layout in texels (multiples of 4).
// dest has (width >> half) x (height >> half) RGBA8 texels.
static void decode_bc_swizzled(uint8_t *dest, const uint8_t *src, uint32_t width, uint32_t height, int fmt, bool half) {
    const uint32_t bcx = width / 4, bcy = height / 4;
    if (!bcx || !bcy)
        return;
    const uint32_t bs = fmt == 1 ? 8 : 16;
    const uint32_t min = std::min(bcx, bcy);
    const uint32_t k = std::bit_width(min) - 1;
    auto spread = [](uint32_t v) {
        v &= 0xFFFF;
        v = (v | (v << 8)) & 0x00FF00FF;
        v = (v | (v << 4)) & 0x0F0F0F0F;
        v = (v | (v << 2)) & 0x33333333;
        v = (v | (v << 1)) & 0x55555555;
        return v;
    };
    std::vector<uint32_t> tx(bcx), ty(bcy);
    for (uint32_t x = 0; x < bcx; x++)
        tx[x] = (spread(x & (min - 1)) << 1) | (bcx > bcy ? (x >> k) << (2 * k) : 0);
    for (uint32_t y = 0; y < bcy; y++)
        ty[y] = spread(y & (min - 1)) | (bcy > bcx ? (y >> k) << (2 * k) : 0);
    uint32_t *out = reinterpret_cast<uint32_t *>(dest);
    const uint32_t ow = half ? width / 2 : width;
    // Large pictures are split by block rows over the CPU's cores (the
    // O30S has four slow ones; one took about 160 ms for a 2048x2048).
    auto rows = [&](uint32_t by0, uint32_t by1) {
    uint32_t px[16];
    for (uint32_t by = by0; by < by1; by++) {
        for (uint32_t bx = 0; bx < bcx; bx++) {
            bc_block(src + static_cast<size_t>(tx[bx] | ty[by]) * bs, fmt, px);
            if (!half) {
                uint32_t *o = out + static_cast<size_t>(by) * 4 * ow + bx * 4;
                for (int r = 0; r < 4; r++)
                    std::memcpy(o + static_cast<size_t>(r) * ow, px + 4 * r, 16);
            } else {
                uint32_t *o = out + static_cast<size_t>(by) * 2 * ow + bx * 2;
                for (int r = 0; r < 2; r++)
                    for (int c = 0; c < 2; c++) {
                        const uint32_t p0 = px[8 * r + 2 * c], p1 = px[8 * r + 2 * c + 1];
                        const uint32_t p2 = px[8 * r + 4 + 2 * c], p3 = px[8 * r + 4 + 2 * c + 1];
                        uint32_t v = 0;
                        for (int ch = 0; ch < 32; ch += 8)
                            v |= ((((p0 >> ch) & 0xFF) + ((p1 >> ch) & 0xFF) + ((p2 >> ch) & 0xFF) + ((p3 >> ch) & 0xFF) + 2) >> 2) << ch;
                        o[static_cast<size_t>(r) * ow + c] = v;
                    }
            }
        }
    }
    };
    static const unsigned cores = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
    if (cores > 1 && static_cast<uint64_t>(bcx) * bcy >= 16384) {
        std::thread workers[3];
        const uint32_t step = (bcy + cores - 1) / cores;
        for (unsigned t = 1; t < cores; t++)
            workers[t - 1] = std::thread(rows, std::min(bcy, t * step), std::min(bcy, (t + 1) * step));
        rows(0, std::min(bcy, step));
        for (unsigned t = 1; t < cores; t++)
            workers[t - 1].join();
    } else {
        rows(0, bcy);
    }
}

static void palette_to_rgba(uint32_t *dst, const uint8_t *src, uint32_t width, uint32_t height, const uint32_t *palette, bool p4) {
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t index;
            if (p4) {
                const uint8_t lohi = src[(y * width + x) / 2];
                index = (x & 1) ? (lohi >> 4) : (lohi & 0xF);
            } else {
                index = src[y * width + x];
            }
            dst[y * width + x] = palette[index];
        }
    }
}

// DCRT_TEX_HALF=N (default by render size, 0 off): single-level BC
// textures whose larger side is at least N are decoded at half size.
uint32_t half_threshold() {
    static const uint32_t v = [] {
        const char *e = std::getenv("DCRT_TEX_HALF");
        if (e)
            return static_cast<uint32_t>(std::strtoul(e, nullptr, 10));
        // When surfaces are drawn at half the Vita's size or less the 1024s
        // are halved too; otherwise only the 2048s.
        return render_scale() <= 0.5f ? 1024u : 2048u;
    }();
    return v;
}

bool async_candidate(const SceGxmTexture &t, uint32_t &src_bytes, uint32_t min_side) {
    const SceGxmTextureBaseFormat base = gxm::get_base_format(gxm::get_format(t));
    const int bc = base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 1 : base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 ? 2
        : base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 ? 3 : 0;
    if (!bc || g_s3tc || t.texture_type() != SCE_GXM_TEXTURE_SWIZZLED || texture_target(t) != GL_TEXTURE_2D)
        return false;
    const uint32_t w = gxm::get_width(t), h = gxm::get_height(t);
    if (std::max(w, h) < min_side || w % 8 || h % 8 || get_upload_mip(t.true_mip_count(), w, h) > 1)
        return false;
    src_bytes = (w / 4) * (h / 4) * (bc == 1 ? 8u : 16u);
    return true;
}

void async_decode(const SceGxmTexture &t, const uint8_t *src, std::vector<uint8_t> &rgba, uint32_t &w, uint32_t &h) {
    const SceGxmTextureBaseFormat base = gxm::get_base_format(gxm::get_format(t));
    const int bc = base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 1 : base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 ? 2 : 3;
    const uint32_t tw = gxm::get_width(t), th = gxm::get_height(t);
    const uint32_t hf = half_threshold();
    const bool half = hf && std::max(tw, th) >= hf;
    rgba.resize(size_t(tw >> half) * (th >> half) * 4);
    decode_bc_swizzled(rgba.data(), src, tw, th, bc, half);
    w = tw >> half;
    h = th >> half;
}

void async_upload(const uint8_t *rgba, uint32_t w, uint32_t h) {
    GlFormat glf;
    if (!gl_format(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, glf))
        return;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(glf.internal), static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0,
        glf.format, glf.type, rgba);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void lower_thread_priority() {
    static const int nice_value = [] {
        const char *e = std::getenv("DCRT_BG_NICE");
        return e && *e ? std::atoi(e) : 10;
    }();
    if (nice_value <= 0)
        return;
    // Per thread on Linux: PRIO_PROCESS with a thread id sets that thread only.
    const pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_value) != 0)
        std::fprintf(stderr, "[gxm] could not lower a background thread's priority\n");
}

// The slot format comes from dcrt's etc2-fix-v2 branch. The handheld only
// reads finished entries. Entries use a separate key for each BC format.
// Adapted from dcrt's first-exit ETC2 capture. The game can exit immediately,
// so only complete files published by the writer are offered to the encoder.
class Etc2CaptureQueue {
public:
    Etc2CaptureQueue() { std::thread([this] { run(); }).detach(); }

    void enqueue(const std::string &path, const uint8_t *rgba, size_t bytes) {
        std::lock_guard lock(mutex);
        if (staged + bytes > 32u * 1024 * 1024 || pending + bytes > 8u * 1024 * 1024 ||
            seen.size() >= 128 || !seen.emplace(path).second)
            return;
        jobs.push_back({path, {rgba, rgba + bytes}});
        staged += bytes;
        pending += bytes;
        ready.notify_one();
    }

private:
    struct Job {
        std::string path;
        std::vector<uint8_t> rgba;
    };

    void run() {
        lower_thread_priority();
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [this] { return !jobs.empty(); });
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            std::error_code error;
            if (!std::filesystem::exists(job.path, error) && !error)
                etc2_write_file(job.path, nullptr, 0, job.rgba.data(), job.rgba.size());
            std::lock_guard lock(mutex);
            pending -= job.rgba.size();
        }
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Job> jobs;
    std::unordered_set<std::string> seen;
    size_t staged = 0, pending = 0;
};

static bool read_cached_etc2(const std::string &path, uint64_t key, uint32_t width, uint32_t height,
    uint32_t &format, std::vector<uint8_t> &blocks) {
    const auto close_file = [](FILE *file) { std::fclose(file); };
    std::unique_ptr<FILE, decltype(close_file)> file(std::fopen(path.c_str(), "rb"), close_file);
    if (!file)
        return false;
    Etc2Header header{};
    if (std::fread(&header, sizeof header, 1, file.get()) != 1 ||
        std::memcmp(header.magic, "DCRTETC2", 8) || header.version != 1 || header.source_hash != key ||
        header.source_width != width || header.width != width || header.source_height != height ||
        header.height != height || header.mip_count != 1 ||
        (header.format != GL_COMPRESSED_RGB8_ETC2 && header.format != GL_COMPRESSED_RGBA8_ETC2_EAC))
        return false;
    const size_t num_blocks = size_t((width + 3) / 4) * ((height + 3) / 4);
    const size_t bytes = num_blocks * (header.format == GL_COMPRESSED_RGBA8_ETC2_EAC ? 16 : 8);
    if (header.payload_size != bytes)
        return false;
    blocks.resize(bytes);
    if (std::fread(blocks.data(), 1, bytes, file.get()) != bytes || std::fgetc(file.get()) != EOF)
        return false;
    if (etc2_checksum(blocks.data(), blocks.size()) != header.payload_hash)
        return false;
    format = header.format;
    return true;
}

static bool upload_cached_etc2(const std::string &path, uint64_t key, uint32_t width, uint32_t height) {
    uint32_t format = 0;
    std::vector<uint8_t> blocks;
    if (!read_cached_etc2(path, key, width, height, format, blocks))
        return false;
    const auto gl_start = std::chrono::steady_clock::now();
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glCompressedTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0,
        static_cast<GLsizei>(blocks.size()), blocks.data());
    const bool ok = glGetError() == GL_NO_ERROR;
    g_upload_gl_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - gl_start).count();
    return ok;
}

// The cache file name upload_texture looks for, when the texture can have
// one (the same conditions as there: single-level swizzled BC1-3 2D, not
// halved, not sampled as S3TC).
static bool etc2_cache_name(const SceGxmTexture &t, uint64_t source_hash, std::string &name, uint64_t &key,
    uint32_t &width, uint32_t &height) {
    const SceGxmTextureBaseFormat base = gxm::get_base_format(gxm::get_format(t));
    const int bc_fmt = base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 1 : base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 ? 2
        : base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 ? 3 : 0;
    if (!bc_fmt || g_s3tc || t.texture_type() != SCE_GXM_TEXTURE_SWIZZLED || t.gamma_mode ||
        texture_target(t) != GL_TEXTURE_2D)
        return false;
    width = gxm::get_width(t);
    height = gxm::get_height(t);
    if (width % 4 || height % 4 || width < 8 || height < 8 || size_t(width) * height > etc2_max_pixels ||
        get_upload_mip(t.true_mip_count(), width, height) != 1)
        return false;
    const uint32_t half_from = half_threshold();
    if (half_from && std::max(width, height) >= half_from && width % 8 == 0 && height % 8 == 0)
        return false;
    key = source_hash ^ (static_cast<uint64_t>(bc_fmt) << 60);
    char buf[96];
    std::snprintf(buf, sizeof buf, "%016llx_%ux%u_%ux%u_1_%08x.etc2", static_cast<unsigned long long>(key), width,
        height, width, height, bc_fmt != 1 ? 1u : 0u);
    name = buf;
    return true;
}

bool etc2_load(const SceGxmTexture &t, uint64_t source_hash, Etc2Blocks &out) {
    static const char *const dir = std::getenv("DCRT_ETC2_CACHE");
    std::string name;
    uint64_t key = 0;
    uint32_t w = 0, h = 0;
    if (!dir || !*dir || !etc2_cache_name(t, source_hash, name, key, w, h))
        return false;
    if (!read_cached_etc2(std::string(dir) + "/" + name, key, w, h, out.format, out.blocks)) {
        out.blocks.clear();
        return false;
    }
    out.width = w;
    out.height = h;
    return true;
}

bool etc2_upload(const Etc2Blocks &in) {
    while (glGetError() != GL_NO_ERROR) {}
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glCompressedTexImage2D(GL_TEXTURE_2D, 0, in.format, in.width, in.height, 0,
        static_cast<GLsizei>(in.blocks.size()), in.blocks.data());
    if (glGetError() != GL_NO_ERROR)
        return false;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    return true;
}

namespace {
struct Etc2Index {
    std::mutex m;
    std::unordered_set<std::string> names;
    std::atomic<bool> ready{false};
    explicit Etc2Index(const char *dir) {
        std::thread([this, d = std::string(dir)] {
            lower_thread_priority();
            std::unordered_set<std::string> found;
            std::error_code ec;
            for (std::filesystem::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec))
                found.insert(it->path().filename().string());
            {
                std::lock_guard l(m);
                names.swap(found);
            }
            ready = true;
        }).detach();
    }
};
Etc2Index *etc2_index() {
    static const char *const dir = std::getenv("DCRT_ETC2_CACHE");
    if (!dir || !*dir)
        return nullptr;
    static auto *index = new Etc2Index(dir); // lives until exit
    return index;
}
} // namespace

int etc2_cached(const SceGxmTexture &t, uint64_t source_hash) {
    std::string name;
    uint64_t key = 0;
    uint32_t w = 0, h = 0;
    Etc2Index *index = etc2_index();
    if (!index || !etc2_cache_name(t, source_hash, name, key, w, h))
        return 0;
    if (!index->ready)
        return -1;
    std::lock_guard l(index->m);
    return index->names.count(name) ? 1 : 0;
}

void etc2_forget(const SceGxmTexture &t, uint64_t source_hash) {
    std::string name;
    uint64_t key = 0;
    uint32_t w = 0, h = 0;
    Etc2Index *index = etc2_index();
    if (!index || !index->ready || !etc2_cache_name(t, source_hash, name, key, w, h))
        return;
    std::lock_guard l(index->m);
    index->names.erase(name);
}

bool upload_texture(const SceGxmTexture &gxm_texture, uint64_t source_hash, bool &cached_etc2) {
    cached_etc2 = false;
    const SceGxmTextureFormat fmt = gxm::get_format(gxm_texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(fmt);
    const auto texture_type = gxm_texture.texture_type();

    if (gxm::is_yuv_format(base_format) || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_X8U24
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6
        || is_astc_format(base_format) || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H
        || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC7) {
        warn_once(base_format, "not supported yet");
        return false;
    }

    const uint8_t *texture_data = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gxm_texture.data_addr) << 2);
    if (!texture_data)
        return false;

    const GLenum target = texture_target(gxm_texture);
    uint32_t width = gxm::get_width(gxm_texture);
    uint32_t height = gxm::get_height(gxm_texture);

    const bool is_swizzled = (texture_type == SCE_GXM_TEXTURE_SWIZZLED) || (texture_type == SCE_GXM_TEXTURE_CUBE)
        || (texture_type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY) || (texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY);
    const uint32_t total_mip = get_upload_mip(gxm_texture.true_mip_count(), width, height);
    const uint32_t face_total_count = (target == GL_TEXTURE_CUBE_MAP) ? 6 : 1;

    uint32_t face_align_bytes = 4;
    const uint32_t src_bpp = gxm::bits_per_pixel(base_format);
    if (face_total_count == 6 && gxm_texture.mip_count != 0xF) {
        const bool c1 = width >= 32 && height >= 32 && (src_bpp <= 8 || gxm::is_block_compressed_format(base_format));
        const bool c2 = width >= 16 && height >= 16 && (src_bpp == 16 || src_bpp == 32);
        const bool c3 = width >= 8 && height >= 8 && src_bpp == 64;
        if (c1 || c2 || c3)
            face_align_bytes = 2048;
    }

    uint32_t layout_width, layout_height;
    if (gxm_texture.mip_count == 0xF && texture_type == SCE_GXM_TEXTURE_LINEAR) {
        layout_width = width;
        layout_height = height;
    } else {
        layout_width = next_power_of_two(width);
        layout_height = next_power_of_two(height);
    }
    auto [block_width, block_height] = gxm::get_block_size(base_format);
    const uint32_t block_size = (block_width * block_height * src_bpp) / 8;
    const uint32_t block_shift = std::bit_width(block_width * block_height) - 1;
    uint32_t align_width = block_width;
    uint32_t align_height = block_height;
    if (texture_type == SCE_GXM_TEXTURE_LINEAR) {
        align_width = std::max(align_width, 8U);
    } else if (texture_type == SCE_GXM_TEXTURE_TILED) {
        align_width = std::max(align_width, 32U);
        align_height = std::max(align_height, 32U);
    }

    const uint32_t org_width = width, org_height = height;
    const uint32_t org_layout_width = layout_width, org_layout_height = layout_height;
    const uint32_t *palette = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(gxm_texture.palette_addr) << 6);

    static Scratch decoded, lineared;
    std::vector<uint8_t> converted;
    using clock = std::chrono::steady_clock;
    g_upload_cpu_ms = g_upload_gl_ms = 0;
    struct TrimAtExit {
        ~TrimAtExit() {
            decoded.trim();
            lineared.trim();
        }
    } trim_at_exit;
    uint32_t mip_index = 0, face = 0, total_source_so_far = 0;

    glTexParameteri(target, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, total_mip ? total_mip - 1 : 0);

    while (face < face_total_count && org_width > 0 && org_height > 0) {
        const auto cpu_t0 = clock::now();
        const void *pixels = texture_data;
        SceGxmTextureBaseFormat upload_format = base_format;
        uint32_t bpp = src_bpp;
        uint32_t memory_height = height;
        uint32_t pixels_per_stride = width;
        switch (texture_type) {
        case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
        case SCE_GXM_TEXTURE_CUBE_ARBITRARY:
            pixels_per_stride = next_power_of_two(width);
            memory_height = next_power_of_two(height);
            break;
        case SCE_GXM_TEXTURE_LINEAR_STRIDED:
            pixels_per_stride = gxm::get_stride_in_bytes(gxm_texture) / std::max(1u, (bpp + 7) / 8);
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4)
                pixels_per_stride *= 2;
            break;
        default:
            break;
        }
        pixels_per_stride = align(pixels_per_stride, align_width);
        memory_height = align(memory_height, align_height);

        // Conversions to something GLES can sample.
        switch (base_format) {
        case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
            if (!palette) {
                warn_once(base_format, "palette not set");
                return false;
            }
            decoded.resize(size_t(pixels_per_stride) * memory_height * 4);
            palette_to_rgba(reinterpret_cast<uint32_t *>(decoded.data()), static_cast<const uint8_t *>(pixels),
                pixels_per_stride, memory_height, palette, base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4);
            pixels = decoded.data();
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
            // decompression also unswizzles
            decoded.resize(size_t(pixels_per_stride) * memory_height * 4);
            decompress_compressed_texture(base_format, decoded.data(), pixels, pixels_per_stride, memory_height);
            pixels = decoded.data();
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
            decoded.resize(size_t(pixels_per_stride) * memory_height * 4);
            convert_U8U3U3U2_to_U8U8U8U8(decoded.data(), pixels, pixels_per_stride, memory_height);
            pixels = decoded.data();
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
            decoded.resize(size_t(pixels_per_stride) * memory_height * 6);
            decompress_packed_float_e5m9m9m9(base_format, decoded.data(), pixels, width, memory_height);
            pixels = decoded.data();
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
            decoded.resize(size_t(pixels_per_stride) * memory_height * 8);
            convert_u2f10f10f10_to_f16f16f16f16(decoded.data(), pixels, pixels_per_stride, memory_height, fmt);
            pixels = decoded.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
            decoded.resize(size_t(pixels_per_stride) * memory_height * 4);
            convert_f32m_to_f32(decoded.data(), pixels, pixels_per_stride, memory_height);
            pixels = decoded.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F32;
            break;
        default:
            break;
        }

        // Fused BC1-3 decode; DCRT_TEX_HALF=N (default by screen size, 0 off) halves
        // single-level textures whose larger side is at least N.
        const uint32_t half_from = half_threshold();
        const int bc_fmt = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 1
            : base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 ? 2
            : base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 ? 3 : 0;
        const bool fused = bc_fmt && is_swizzled && !g_s3tc && pixels_per_stride % 4 == 0 && memory_height % 4 == 0;
        const bool half = fused && half_from && total_mip <= 1 && face_total_count == 1
            && std::max(width, height) >= half_from && width % 8 == 0 && height % 8 == 0
            && pixels_per_stride % 8 == 0 && memory_height % 8 == 0;
        static const char *const etc2_cache = std::getenv("DCRT_ETC2_CACHE");
        static const char *const etc2_capture = std::getenv("DCRT_ETC2_CAPTURE");
        static const bool auto_capture = [] {
            const char *mode = std::getenv("DCRT_ETC2_CAPTURE_AUTO");
            return mode && std::strcmp(mode, "1") == 0;
        }();
        static const bool trace_etc2 = [] {
            const char *trace = std::getenv("DCRT_TRACE_GXM");
            return trace && *trace && std::strcmp(trace, "0") != 0;
        }();
        std::string cache_name;
        if (((etc2_cache && *etc2_cache) || (etc2_capture && *etc2_capture)) && fused && !half &&
            texture_type == SCE_GXM_TEXTURE_SWIZZLED && total_mip == 1 && !gxm_texture.gamma_mode &&
            width == pixels_per_stride && height == memory_height && width >= 8 && height >= 8 &&
            size_t(width) * height <= etc2_max_pixels) {
            const uint64_t key = source_hash ^ (static_cast<uint64_t>(bc_fmt) << 60);
            char name[96];
            std::snprintf(name, sizeof name, "%016llx_%ux%u_%ux%u_1_%08x",
                static_cast<unsigned long long>(key), width, height, width, height, bc_fmt != 1 ? 1u : 0u);
            cache_name = name;
            if (etc2_cache && *etc2_cache && upload_cached_etc2(std::string(etc2_cache) + "/" + name + ".etc2",
                    key, width, height)) {
                cached_etc2 = true;
                g_upload_cpu_ms = std::chrono::duration<double, std::milli>(clock::now() - cpu_t0).count() - g_upload_gl_ms;
                if (trace_etc2)
                    std::fprintf(stderr, "[dcrt] ETC2 cache hit %s BC%d\n", name, bc_fmt);
                return true;
            }
        }
        if (fused) {
            decoded.resize(size_t(pixels_per_stride >> half) * (memory_height >> half) * 4);
            decode_bc_swizzled(decoded.data(), static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height,
                bc_fmt, half);
            if (etc2_capture && *etc2_capture && !cache_name.empty()) {
                const std::string path = std::string(etc2_capture) + "/" + cache_name + ".rgba";
                const size_t bytes = size_t(width) * height * 4;
                if (auto_capture) {
                    try {
                        // The writer lives until the process exits.
                        static auto *queue = new Etc2CaptureQueue;
                        queue->enqueue(path, decoded.data(), bytes);
                    } catch (const std::exception &) {
                        // Cache preparation is optional under memory pressure.
                    }
                } else {
                    std::error_code error;
                    if (!std::filesystem::exists(path, error) && !error &&
                        etc2_write_file(path, nullptr, 0, decoded.data(), bytes) && trace_etc2)
                        std::fprintf(stderr, "[dcrt] ETC2 capture %s BC%d\n", cache_name.c_str(), bc_fmt);
                }
            }
            pixels = decoded.data();
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
        }

        const uint32_t bytes_per_pixel = (bpp + 7) >> 3;
        if (!fused && texture_type != SCE_GXM_TEXTURE_LINEAR && texture_type != SCE_GXM_TEXTURE_LINEAR_STRIDED && !gxm::is_pvrt_format(base_format)) {
            lineared.resize(size_t(pixels_per_stride) * memory_height * bytes_per_pixel);
            if (is_swizzled && gxm::is_bcn_format(base_format))
                resolve_z_order_compressed_texture(base_format, lineared.data(), pixels, pixels_per_stride, memory_height);
            else if (is_swizzled)
                unswizzle_fast(lineared.data(), static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, bpp);
            else
                tiled_texture_to_linear_texture(lineared.data(), static_cast<const uint8_t *>(pixels),
                    static_cast<uint16_t>(pixels_per_stride), static_cast<uint16_t>(memory_height), static_cast<uint8_t>(bpp));
            pixels = lineared.data();
        }

        // S3TC straight to the driver when it can sample it.
        GLenum s3tc = 0;
        if (g_s3tc && is_swizzled && pixels_per_stride == align(width, 4u) && memory_height >= height) {
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1) s3tc = 0x83F1; // RGBA_S3TC_DXT1
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2) s3tc = 0x83F2; // DXT3
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3) s3tc = 0x83F3; // DXT5
        }
        if (s3tc) {
            const uint32_t bs = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 8 : 16;
            const size_t bytes = size_t((width + 3) / 4) * ((height + 3) / 4) * bs;
            const GLenum upload_target = (target == GL_TEXTURE_CUBE_MAP) ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
            const auto gl_t0 = clock::now();
            g_upload_cpu_ms += std::chrono::duration<double, std::milli>(gl_t0 - cpu_t0).count();
            glCompressedTexImage2D(upload_target, static_cast<GLint>(mip_index), s3tc, static_cast<GLsizei>(std::max(width, 1u)),
                static_cast<GLsizei>(std::max(height, 1u)), 0, static_cast<GLsizei>(bytes), pixels);
            g_upload_gl_ms += std::chrono::duration<double, std::milli>(clock::now() - gl_t0).count();
        } else {
        if (!fused && gxm::is_bcn_format(base_format)) {
            const int num_comp = gxm::get_num_components(base_format);
            decoded.resize(size_t(pixels_per_stride) * memory_height * num_comp);
            decompress_compressed_texture(base_format, decoded.data(), pixels, pixels_per_stride, memory_height);
            pixels = decoded.data();
            upload_format = get_matching_decompressed_format(base_format);
        }

        GlFormat glf;
        if (!gl_format(upload_format, glf)) {
            warn_once(base_format, "no GLES format");
            return false;
        }
        const void *upload_pixels = pixels;
        if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5 && !is_u5u5u5u1(fmt)) {
            converted.resize(size_t(pixels_per_stride) * memory_height * 2);
            convert_u1u5u5u5_to_u5u5u5u1(converted.data(), pixels, pixels_per_stride, memory_height);
            upload_pixels = converted.data();
        } else if (glf.unorm16_components) {
            unorm16_to_half(converted, pixels, size_t(pixels_per_stride) * memory_height * glf.unorm16_components,
                glf.unorm16_signed);
            upload_pixels = converted.data();
        }

        const GLenum upload_target = (target == GL_TEXTURE_CUBE_MAP) ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        const auto gl_t0 = clock::now();
        g_upload_cpu_ms += std::chrono::duration<double, std::milli>(gl_t0 - cpu_t0).count();
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pixels_per_stride >> half));
        glTexImage2D(upload_target, static_cast<GLint>(mip_index), static_cast<GLint>(glf.internal),
            static_cast<GLsizei>(std::max(width >> half, 1u)), static_cast<GLsizei>(std::max(height >> half, 1u)), 0,
            glf.format, glf.type, upload_pixels);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        g_upload_gl_ms += std::chrono::duration<double, std::milli>(clock::now() - gl_t0).count();
        }

        const uint32_t nb_pixels = align(layout_width, align_width) * align(layout_height, align_height);
        const uint32_t mip_size = (nb_pixels >> block_shift) * block_size;
        texture_data += mip_size;
        total_source_so_far += mip_size;

        mip_index++;
        width /= 2;
        height /= 2;
        layout_width /= 2;
        layout_height /= 2;

        if (mip_index >= total_mip || width == 0 || height == 0) {
            if (face_total_count == 6 && gxm_texture.mip_count != 0xF) {
                while (layout_width > 0 && layout_height > 0) {
                    const uint32_t n = align(layout_width, align_width) * align(layout_height, align_height);
                    const uint32_t s = (n >> block_shift) * block_size;
                    texture_data += s;
                    total_source_so_far += s;
                    layout_width /= 2;
                    layout_height /= 2;
                }
            }
            if (mip_index < total_mip)
                glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(mip_index) - 1);
            mip_index = 0;
            face++;
            layout_width = org_layout_width;
            layout_height = org_layout_height;
            width = org_width;
            height = org_height;
            const uint32_t unaligned = total_source_so_far;
            total_source_so_far = align(total_source_so_far, face_align_bytes);
            texture_data += total_source_so_far - unaligned;
        }
    }
    return true;
}

// ---- sampler state and swizzle (Vita3K texture_formats.cpp) ---------------

static GLenum translate_wrap_mode(uint32_t src) {
    switch (src) {
    case SCE_GXM_TEXTURE_ADDR_REPEAT:
    case SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER:
        return GL_REPEAT;
    case SCE_GXM_TEXTURE_ADDR_MIRROR:
    case SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP:
        return GL_MIRRORED_REPEAT;
    default:
        return GL_CLAMP_TO_EDGE;
    }
}

static GLenum translate_minmag_filter(uint32_t src) {
    switch (src) {
    case SCE_GXM_TEXTURE_FILTER_POINT:
    case SCE_GXM_TEXTURE_FILTER_MIPMAP_POINT:
        return GL_NEAREST;
    default:
        return GL_LINEAR;
    }
}

void apply_sampler_state(const SceGxmTexture &t, GLenum target) {
    glTexParameteri(target, GL_TEXTURE_WRAP_S, static_cast<GLint>(translate_wrap_mode(t.uaddr_mode)));
    glTexParameteri(target, GL_TEXTURE_WRAP_T, static_cast<GLint>(translate_wrap_mode(t.vaddr_mode)));
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(translate_minmag_filter(t.min_filter)));
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(translate_minmag_filter(t.mag_filter)));
}

// SceGxmTextureSwizzle1Mode
static const GLint swizzle_r[4] = { GL_RED, GL_ZERO, GL_ZERO, GL_ONE };
static const GLint swizzle_000r[4] = { GL_RED, GL_ZERO, GL_ZERO, GL_ZERO };
static const GLint swizzle_111r[4] = { GL_RED, GL_ONE, GL_ONE, GL_ONE };
static const GLint swizzle_rrrr[4] = { GL_RED, GL_RED, GL_RED, GL_RED };
static const GLint swizzle_0rrr[4] = { GL_RED, GL_RED, GL_RED, GL_ZERO };
static const GLint swizzle_1rrr[4] = { GL_RED, GL_RED, GL_RED, GL_ONE };
static const GLint swizzle_r000[4] = { GL_ZERO, GL_ZERO, GL_ZERO, GL_RED };
static const GLint swizzle_r111[4] = { GL_ONE, GL_ONE, GL_ONE, GL_RED };
// SceGxmTextureSwizzle2Mode
static const GLint swizzle_gr[4] = { GL_RED, GL_GREEN, GL_ZERO, GL_ONE };
static const GLint swizzle_00gr[4] = { GL_RED, GL_GREEN, GL_ZERO, GL_ZERO };
static const GLint swizzle_grrr[4] = { GL_RED, GL_RED, GL_RED, GL_GREEN };
static const GLint swizzle_rggg[4] = { GL_GREEN, GL_GREEN, GL_GREEN, GL_RED };
static const GLint swizzle_grgr[4] = { GL_RED, GL_GREEN, GL_RED, GL_GREEN };
static const GLint swizzle_00rg[4] = { GL_GREEN, GL_RED, GL_ZERO, GL_ZERO };
// SceGxmTextureSwizzle3Mode
static const GLint swizzle_rgb[4] = { GL_BLUE, GL_GREEN, GL_RED, GL_ONE };
static const GLint swizzle_bgr[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ONE };
// SceGxmTextureSwizzle4Mode
static const GLint swizzle_abgr[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
static const GLint swizzle_argb[4] = { GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA };
static const GLint swizzle_rgba[4] = { GL_ALPHA, GL_BLUE, GL_GREEN, GL_RED };
static const GLint swizzle_bgra[4] = { GL_GREEN, GL_BLUE, GL_ALPHA, GL_RED };
static const GLint swizzle_1bgr[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ONE };
static const GLint swizzle_1rgb[4] = { GL_BLUE, GL_GREEN, GL_RED, GL_ONE };
static const GLint swizzle_1gba[4] = { GL_ALPHA, GL_BLUE, GL_GREEN, GL_ONE };
static const GLint swizzle_1abg[4] = { GL_GREEN, GL_BLUE, GL_ALPHA, GL_ONE };

static const GLint *swizzle1(uint32_t mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE1_000R: return swizzle_000r;
    case SCE_GXM_TEXTURE_SWIZZLE1_111R: return swizzle_111r;
    case SCE_GXM_TEXTURE_SWIZZLE1_RRRR: return swizzle_rrrr;
    case SCE_GXM_TEXTURE_SWIZZLE1_0RRR: return swizzle_0rrr;
    case SCE_GXM_TEXTURE_SWIZZLE1_1RRR: return swizzle_1rrr;
    case SCE_GXM_TEXTURE_SWIZZLE1_R000: return swizzle_r000;
    case SCE_GXM_TEXTURE_SWIZZLE1_R111: return swizzle_r111;
    default: return swizzle_r;
    }
}

static const GLint *swizzle2(uint32_t mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE2_00GR: return swizzle_00gr;
    case SCE_GXM_TEXTURE_SWIZZLE2_GRRR: return swizzle_grrr;
    case SCE_GXM_TEXTURE_SWIZZLE2_RGGG: return swizzle_rggg;
    case SCE_GXM_TEXTURE_SWIZZLE2_GRGR: return swizzle_grgr;
    case SCE_GXM_TEXTURE_SWIZZLE2_00RG: return swizzle_00rg;
    default: return swizzle_gr;
    }
}

static const GLint *swizzle3(uint32_t mode) {
    return mode == SCE_GXM_TEXTURE_SWIZZLE3_RGB ? swizzle_rgb : swizzle_bgr;
}

static const GLint *swizzle4(uint32_t mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE4_ARGB: return swizzle_argb;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGBA: return swizzle_rgba;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA: return swizzle_bgra;
    case SCE_GXM_TEXTURE_SWIZZLE4_1BGR: return swizzle_1bgr;
    case SCE_GXM_TEXTURE_SWIZZLE4_1RGB: return swizzle_1rgb;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1: return swizzle_1gba;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1: return swizzle_1abg;
    default: return swizzle_abgr;
    }
}

// U1U5U5U5 is uploaded as GL_UNSIGNED_SHORT_5_5_5_1, see Vita3K's
// translate_swizzle_1555.
static const GLint *swizzle_1555(uint32_t mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA:
    case SCE_GXM_TEXTURE_SWIZZLE4_ABGR:
        return swizzle_argb;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1:
    case SCE_GXM_TEXTURE_SWIZZLE4_1RGB:
        return swizzle_1bgr;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1:
    case SCE_GXM_TEXTURE_SWIZZLE4_1BGR:
        return swizzle_1rgb;
    default:
        return swizzle_abgr;
    }
}

void apply_swizzle(SceGxmTextureFormat fmt, GLenum target) {
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(fmt);
    const uint32_t mode = fmt & SCE_GXM_TEXTURE_SWIZZLE_MASK;
    const GLint *s;
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        s = swizzle1(mode);
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        s = swizzle2(mode);
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S5S5U6:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
        s = swizzle3(mode);
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
        s = swizzle_1555(mode);
        break;
    default:
        s = swizzle4(mode);
        break;
    }
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, s[0]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, s[1]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, s[2]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, s[3]);
}

} // namespace dcgxm
