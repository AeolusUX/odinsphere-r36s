// SPDX-License-Identifier: GPL-3.0-or-later
#include "dcrt_gxm.h"

// Build the renderer from the owner's dcrt checkout. Odin's extra entry
// points below use its native object layouts and the same rendering state.
#define DCRT_LOW_END_RENDER_SCALE 0.55f
#include "gxm/gxm.cpp"

extern "C" {
#include "nid_db.h"
}

static int texture_init_strided(SceGxmTexture *texture, const void *data,
                                uint32_t format, uint32_t width, uint32_t height,
                                uint32_t stride)
{
    if (!texture || !data)
        return ERR_INVALID_POINTER;
    if (!width || !height || stride < 4 || stride > 131072 || (stride & 3u))
        return ERR_INVALID_VALUE;
    int result = texture_init(texture, data, format, width, height, 0,
                              SCE_GXM_TEXTURE_LINEAR_STRIDED);
    if (result)
        return result;
    uint32_t units = stride / 4u - 1u;
    texture->mip_filter = units & 1u;
    texture->min_filter = (units >> 1) & 3u;
    texture->mip_count = (units >> 3) & 15u;
    texture->lod_bias = (units >> 7) & 63u;
    texture->stride_hi = units >> 13;
    return 0;
}

static void set_region_clip(Context *context, SceGxmRegionClipMode mode,
                            uint32_t x_min, uint32_t y_min, uint32_t x_max, uint32_t y_max)
{
    if (!context)
        return;
    if (context->region_clip_mode == mode && context->clip_min[0] == x_min &&
        context->clip_min[1] == y_min && context->clip_max[0] == x_max &&
        context->clip_max[1] == y_max)
        return;
    batch_flush();
    context->region_clip_mode = mode;
    context->clip_min[0] = x_min;
    context->clip_min[1] = y_min;
    context->clip_max[0] = x_max;
    context->clip_max[1] = y_max;
}

static uint32_t color_scale(const ColorSurface *surface)
{
    return surface && (surface->flags & 2u) ? SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE :
                                               SCE_GXM_COLOR_SURFACE_SCALE_NONE;
}

static uint32_t color_stride(const ColorSurface *surface)
{
    return surface ? surface->strideInPixels : 0;
}

static uint32_t color_format(const ColorSurface *surface)
{
    return surface ? surface->colorFormat : 0;
}

static int draw_with_surface_trace(Context *ctx, uint32_t prim, uint32_t index_format,
                                   const void *indices, uint32_t count)
{
    if (env_flag("OSRT_GXM_TRACE") && g_frame <= 3 && ctx && ctx->target &&
        ctx->fragment_program && ctx->fragment_program->textures_used[0]) {
        const auto &texture = ctx->textures[0];
        const auto source = g_surfaces.find(texture.data_addr << 2);
        if (source != g_surfaces.end() && &source->second != ctx->target)
            GXM_LOG("OSRT surface sample: %#x descriptor %ux%u, backing %ux%u, target %ux%u\n",
                    source->first, gxm::get_width(texture), gxm::get_height(texture),
                    source->second.width, source->second.height,
                    ctx->target->width, ctx->target->height);
    }
    return hle_sceGxmDraw(ctx, prim, index_format, indices, count);
}

int osrt_dcrt_gxm_selected(void)
{
    static const bool selected = [] {
        const char *renderer = std::getenv("OSRT_RENDERER");
        return !renderer || !std::strcmp(renderer, "dcrt");
    }();
    return selected;
}

int osrt_dcrt_audio_selected(void)
{
    static const bool selected = [] {
        const char *audio = std::getenv("OSRT_AUDIO");
        return !audio || !std::strcmp(audio, "dcrt");
    }();
    return selected;
}

int osrt_dcrt_audio_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address)
{
    const bool ngs = library_nid == 0xB01598D9u;
    const char *name = nid_lookup(ngs ? "SceNgs" : "SceAudio", nid);
    if (!name)
        return 1;
    const HleNamed *table = ngs ? hle_ngs_table : hle_audio_table;
    const unsigned count = ngs ? hle_ngs_count : hle_audio_count;
    for (unsigned i = 0; i < count; ++i) {
        if (!std::strcmp(name, table[i].name)) {
            *address = reinterpret_cast<uintptr_t>(table[i].fn);
            return 0;
        }
    }
    return 1;
}

int osrt_dcrt_gxm_resolve(uint32_t nid, uintptr_t *address)
{
    switch (nid) {
    case 0xBC059AFCu: *address = reinterpret_cast<uintptr_t>(draw_with_surface_trace); return 0;
    case 0x6679BEF0u: *address = reinterpret_cast<uintptr_t>(texture_init_strided); return 0;
    case 0x70C86868u: *address = reinterpret_cast<uintptr_t>(set_region_clip); return 0;
    case 0x6E3FA74Du: *address = reinterpret_cast<uintptr_t>(color_scale); return 0;
    case 0xF33D9980u: *address = reinterpret_cast<uintptr_t>(color_stride); return 0;
    case 0xF3C1C6C6u: *address = reinterpret_cast<uintptr_t>(color_format); return 0;
    }
    const char *name = nid_lookup("SceGxm", nid);
    if (name) {
        for (unsigned i = 0; i < hle_gxm_count; ++i) {
            if (!std::strcmp(name, hle_gxm_table[i].name)) {
                *address = reinterpret_cast<uintptr_t>(hle_gxm_table[i].fn);
                return 0;
            }
        }
    }
    // Both renderers use different opaque objects and surface layouts.
    return 1;
}

int32_t osrt_dcrt_set_frame(const void *params, uint32_t sync)
{
    struct Frame {
        uint32_t size, base, pitch, format, width, height;
    };
    const auto *frame = static_cast<const Frame *>(params);
    if (sync > 1)
        return static_cast<int32_t>(0x80290006u);
    if (!frame)
        return 0;
    if (frame->size != sizeof(*frame) || !frame->base || !frame->width ||
        !frame->height || frame->pitch < frame->width ||
        frame->height > 4096 || frame->pitch > 4096)
        return static_cast<int32_t>(0x80290001u);
    if (frame->format != 0)
        return static_cast<int32_t>(0x80290003u);
    const void *base = gptr<const void>(frame->base);
    bool shown = gxm_present_surface(base, frame->width, frame->height);
    if (env_flag("OSRT_GXM_TRACE") && g_frame <= 6)
        GXM_LOG("OSRT display frame %u: %ux%u GPU surface=%d\n",
                g_frame, frame->width, frame->height, shown);
    if (!shown)
        video_present(base, frame->pitch, frame->width, frame->height, frame->format);
    return 0;
}
