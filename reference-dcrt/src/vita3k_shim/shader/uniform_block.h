// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for Vita3K's shader/uniform_block.h, written for dcrt: only what
// the shader recompiler reads. It describes the per-draw "render info"
// uniform buffer the translated shaders declare; src/gxm/gxm.cpp fills a
// buffer with the same layout.
#pragma once

#include <cstdint>
#include <utility>

namespace shader {

// Vertex stage. Member order and the field ids below must agree.
struct RenderVertUniformBlock {
    float viewport_flip[4];
    float viewport_flag;
    float screen_width;
    float screen_height;
    float z_offset;
    float z_scale;
};

enum VertUniformFieldId : uint32_t {
    VERT_UNIFORM_viewport_flip,
    VERT_UNIFORM_viewport_flag,
    VERT_UNIFORM_screen_width,
    VERT_UNIFORM_screen_height,
    VERT_UNIFORM_z_offset,
    VERT_UNIFORM_z_scale,
};

// Fragment stage.
struct RenderFragUniformBlock {
    float back_disabled;
    float front_disabled;
    float writing_mask;
    float use_raw_image;
    float res_multiplier;
    float is_srgb;
    float surface_lod;
    uint32_t surface_mask;
};

enum FragUniformFieldId : uint32_t {
    FRAG_UNIFORM_back_disabled,
    FRAG_UNIFORM_front_disabled,
    FRAG_UNIFORM_writing_mask,
    FRAG_UNIFORM_use_raw_image,
    FRAG_UNIFORM_res_multiplier,
    FRAG_UNIFORM_is_srgb,
    FRAG_UNIFORM_surface_lod,
    FRAG_UNIFORM_surface_mask,
};

// After the fixed block (padded to 8 bytes) come, when present: one 64-bit
// address per uniform buffer, then one (x, y) ratio per texture, then one
// (x, y) offset per texture.
template <typename Base>
struct UniformBlockExtended {
    static constexpr uint32_t base_size() {
        return (static_cast<uint32_t>(sizeof(Base)) + 7u) & ~7u;
    }
    static constexpr uint32_t get_buffer_addresses_offset(uint16_t, uint16_t) {
        return base_size();
    }
    static constexpr uint32_t get_viewport_ratio_offset(uint16_t buffers, uint16_t) {
        return base_size() + buffers * static_cast<uint32_t>(sizeof(uint64_t));
    }
    static constexpr uint32_t get_viewport_offset_offset(uint16_t buffers, uint16_t textures) {
        return get_viewport_ratio_offset(buffers, textures)
            + textures * static_cast<uint32_t>(sizeof(std::pair<float, float>));
    }
};

using RenderVertUniformBlockExtended = UniformBlockExtended<RenderVertUniformBlock>;
using RenderFragUniformBlockExtended = UniformBlockExtended<RenderFragUniformBlock>;

} // namespace shader
