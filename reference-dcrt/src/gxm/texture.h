// SPDX-License-Identifier: GPL-3.0-or-later
// Turning SceGxmTexture memory into OpenGL ES textures.
#pragma once
#include <vector>

#include <cstdint>

#include <gxm/types.h>

#include "gl.h"

namespace dcgxm {

// GL texture target for a GXM texture (2D or cube map).
GLenum texture_target(const SceGxmTexture &texture);

// Bytes of guest memory read when uploading every mip of every face.
uint32_t texture_source_size(const SceGxmTexture &texture);

// Decodes the texture from guest memory and uploads all of its levels to
// the texture object bound to texture_target(). Returns false when the
// format cannot be shown (the texture is then left as is).
bool upload_texture(const SceGxmTexture &texture, uint64_t source_hash, bool &cached_etc2);

// Lowers the calling thread's CPU priority (nice DCRT_BG_NICE, default 10;
// 0 leaves it). For background work the frame does not wait on, so the game
// and draw threads win on 4 slow cores. Threads it starts inherit it.
void lower_thread_priority();

// Background decoding of big BC1-3 textures (see gxm.cpp): whether one
// qualifies (and the bytes of guest memory it reads), the decode itself (any
// thread, from a copy of those bytes) and the upload into the bound 2D
// texture (GL thread).
bool async_candidate(const SceGxmTexture &texture, uint32_t &src_bytes, uint32_t min_side);
void async_decode(const SceGxmTexture &texture, const uint8_t *src, std::vector<uint8_t> &rgba, uint32_t &w, uint32_t &h);
void async_upload(const uint8_t *rgba, uint32_t w, uint32_t h);
uint32_t half_threshold();

// The ETC2 cache file read split from upload_texture, so it can run off the
// GL thread (settings.txt background_textures=1). etc2_load reads and checks
// the file (any thread), etc2_upload puts the blocks into the bound 2D
// texture (GL thread). etc2_cached says whether the cache folder holds a
// file for the texture, from a listing made once on a background thread:
// 1 yes, 0 no, -1 not known yet. etc2_forget drops a file that failed.
struct Etc2Blocks {
    uint32_t format = 0, width = 0, height = 0;
    std::vector<uint8_t> blocks;
};
bool etc2_load(const SceGxmTexture &texture, uint64_t source_hash, Etc2Blocks &out);
bool etc2_upload(const Etc2Blocks &in);
int etc2_cached(const SceGxmTexture &texture, uint64_t source_hash);
void etc2_forget(const SceGxmTexture &texture, uint64_t source_hash);

// Set when the driver samples S3TC (BC1-3): those textures are then
// uploaded compressed instead of decoded on the CPU.
extern bool g_s3tc;
// The scale surfaces are drawn at (gxm.cpp).
float render_scale();
// Milliseconds the last upload_texture spent decoding/unswizzling on the
// CPU and in glTexImage2D.
extern double g_upload_cpu_ms, g_upload_gl_ms;

// Sampler state and component swizzle of the bound texture object.
void apply_sampler_state(const SceGxmTexture &texture, GLenum target);
void apply_swizzle(SceGxmTextureFormat format, GLenum target);

} // namespace dcgxm
