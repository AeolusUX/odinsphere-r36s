// SPDX-License-Identifier: GPL-3.0-or-later
#include "gxp_glsl.h"

#include <cstdlib>
#include <cstring>
#include <exception>
#include <vector>

#include <features/state.h>
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <util/log.h>

static_assert(sizeof(DcVertexAttribute) == sizeof(SceGxmVertexAttribute));

extern "C" int dc_gxp_is_fragment(const void *gxp_program)
{
    return static_cast<const SceGxmProgram *>(gxp_program)->is_fragment() ? 1 : 0;
}

extern "C" char *dc_gxp_to_glsl(const void *gxp_program, const char *name,
                                const DcShaderHints *h)
{
    const auto &program = *static_cast<const SceGxmProgram *>(gxp_program);

    // An OpenGL ES 3 device: no shader interlock or texture barrier.
    // Framebuffer fetch (Mali, Adreno, PowerVR) lets fragment programs that
    // blend in the shader read the colour already in the surface; without it
    // they blend against black.
    FeatureState features{};
    features.direct_fragcolor = h && h->framebuffer_fetch;
    features.spirv_shader = false;
    features.support_unknown_format = false;
    features.support_rgb_attributes = true;
    features.support_scaled_attribute_formats = true;

    std::vector<SceGxmVertexAttribute> attributes;
    shader::Hints hints{};
    hints.attributes = nullptr;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
        hints.vertex_textures[i] = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        hints.fragment_textures[i] = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }
    if (h) {
        if (h->attributes && h->attribute_count) {
            attributes.resize(h->attribute_count);
            std::memcpy(attributes.data(), h->attributes,
                        h->attribute_count * sizeof(SceGxmVertexAttribute));
            hints.attributes = &attributes;
        }
        if (h->color_format)
            hints.color_format = static_cast<SceGxmColorFormat>(h->color_format);
        for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS && i < 16; i++) {
            if (h->vertex_textures[i])
                hints.vertex_textures[i] = static_cast<SceGxmTextureFormat>(h->vertex_textures[i]);
            if (h->fragment_textures[i])
                hints.fragment_textures[i] = static_cast<SceGxmTextureFormat>(h->fragment_textures[i]);
        }
    }

    try {
        shader::GeneratedShader out = shader::convert_gxp(
            program, name ? name : "gxp", features, shader::Target::GLSLOpenGL, hints);
        if (out.glsl.empty())
            return nullptr;
        return strdup(out.glsl.c_str());
    } catch (const std::exception &e) {
        LOG_ERROR("shader {} failed to translate: {}", name ? name : "gxp", e.what());
        return nullptr;
    }
}
