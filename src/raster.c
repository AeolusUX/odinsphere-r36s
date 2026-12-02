/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gles.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float x, y, depth, inv_w, color[4];
} RasterVertex;

static float saturate(float x)
{
    return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f;
}

static uint8_t unorm8(float x)
{
    return (uint8_t)(saturate(x) * 255.0f + 0.5f);
}

static uint32_t read_index(const OsrtGlesDraw *draw, unsigned i)
{
    const uint8_t *p = (const uint8_t *)draw->indices + (size_t)i * draw->index_size;
    uint32_t index = p[0] | ((uint32_t)p[1] << 8);
    if (draw->index_size == 4)
        index |= (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    return index;
}

static int vertex_at(const OsrtGlesDraw *draw, unsigned i, unsigned width,
                     unsigned height, RasterVertex *out)
{
    uint64_t offset = (uint64_t)read_index(draw, i) * draw->vertex_stride;
    if (offset > draw->vertex_bytes)
        return 0;
    const uint8_t *vertex = (const uint8_t *)draw->vertices + (size_t)offset;
    const OsrtGlesAttribute *position = &draw->attributes[0];
    float p[4] = {0, 0, 1, 1};
    if (position->offset + position->components * sizeof(float) > draw->vertex_bytes - offset)
        return 0;
    memcpy(p, vertex + position->offset, position->components * sizeof(float));
    float x = p[0], y = p[1], z = 1, w = 1;
    if (draw->vertex_floats) {
        const float *uniform = draw->vertex_uniforms;
        float clip[4];
        for (unsigned c = 0; c < 4; ++c) {
            float t = p[2] * uniform[8 + c] + uniform[12 + c];
            t = p[1] * uniform[4 + c] + t;
            clip[c] = p[0] * uniform[c] + t;
        }
        x = clip[0];
        y = clip[1];
        z = clip[2];
        w = clip[3];
    }
    /* This fallback accepts screen-edge clipping. It does not split
     * primitives that cross a homogeneous near, far, or eye plane. */
    if (!isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(w) ||
        w <= 0 || z < 0 || z > w)
        return 0;
    out->inv_w = 1.0f / w;
    out->depth = draw->depth_offset + (2.0f * z * out->inv_w - 1.0f) * draw->depth_scale;
    if (draw->use_viewport) {
        x = x * draw->viewport_xy[0] + w * draw->viewport_xy[2];
        y = y * draw->viewport_xy[1] + w * draw->viewport_xy[3];
    }
    out->x = (x * out->inv_w * 0.5f + 0.5f) * width;
    out->y = (y * out->inv_w * 0.5f + 0.5f) * height;
    if (!isfinite(out->x) || !isfinite(out->y) || !isfinite(out->inv_w))
        return 0;
    if (draw->attribute_count == 2) {
        const OsrtGlesAttribute *color = &draw->attributes[1];
        unsigned bytes = color->format == 9 ? 16 : 4;
        if (color->offset + bytes > draw->vertex_bytes - offset)
            return 0;
        const uint8_t *input = vertex + color->offset;
        if (color->format == 9) {
            memcpy(out->color, input, bytes);
            for (unsigned c = 0; c < 4; ++c)
                out->color[c] = saturate(out->color[c]);
        } else {
            for (unsigned c = 0; c < 4; ++c)
                out->color[c] = input[c] / 255.0f;
        }
    } else {
        memset(out->color, 0, sizeof(out->color));
    }
    return 1;
}

static float factor(GxpBlendFactor f, unsigned c, const float *src, const float *dst)
{
    switch (f) {
    case GXP_BLEND_ZERO: return 0;
    case GXP_BLEND_ONE: return 1;
    case GXP_BLEND_DEST_COLOR: return dst[c];
    case GXP_BLEND_ONE_MINUS_DEST_COLOR: return 1 - dst[c];
    case GXP_BLEND_SOURCE_COLOR: return src[c];
    case GXP_BLEND_ONE_MINUS_SOURCE_COLOR: return 1 - src[c];
    case GXP_BLEND_DEST_ALPHA: return dst[3];
    case GXP_BLEND_ONE_MINUS_DEST_ALPHA: return 1 - dst[3];
    case GXP_BLEND_SOURCE_ALPHA: return src[3];
    case GXP_BLEND_ONE_MINUS_SOURCE_ALPHA: return 1 - src[3];
    }
    return 0;
}

static float edge(RasterVertex a, RasterVertex b, float x, float y)
{
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

static int covers(float edge_value, RasterVertex a, RasterVertex b)
{
    return edge_value > 0 || (edge_value == 0 &&
           (a.y > b.y || (a.y == b.y && a.x < b.x)));
}

static unsigned pixel_limit(float coordinate, unsigned limit)
{
    return coordinate <= 0 ? 0 : coordinate >= limit ? limit : (unsigned)coordinate;
}

static int pixel_visible(const OsrtGlesDraw *draw, unsigned x, unsigned y)
{
    if (!draw->use_clip)
        return 1;
    for (unsigned i = 0; i < draw->clip_count; ++i) {
        const OsrtClipRect *rect = &draw->clips[i];
        if (x >= rect->left && x < rect->right && y >= rect->top && y < rect->bottom)
            return 1;
    }
    return 0;
}

static int compare(unsigned func, uint32_t incoming, uint32_t stored)
{
    switch (func) {
    case 0: return 0;
    case 1: return incoming < stored;
    case 2: return incoming == stored;
    case 3: return incoming <= stored;
    case 4: return incoming > stored;
    case 5: return incoming != stored;
    case 6: return incoming >= stored;
    case 7: return 1;
    default: return 0;
    }
}

static uint8_t stencil_value(unsigned op, uint8_t value, uint8_t reference)
{
    switch (op) {
    case 1: return 0;
    case 2: return reference;
    case 3: return value < 255 ? value + 1 : 255;
    case 4: return value > 0 ? value - 1 : 0;
    case 5: return (uint8_t)~value;
    case 6: return (uint8_t)(value + 1);
    case 7: return (uint8_t)(value - 1);
    default: return value;
    }
}

static int test_fragment(const OsrtDepthStencil *tests, uint32_t *sample, float depth)
{
    uint32_t stored = *sample & 0xffffffu;
    uint8_t stencil = (uint8_t)(*sample >> 24);
    uint32_t incoming = (uint32_t)((double)saturate(depth) * 16777215.0 + 0.5);
    int stencil_pass = compare(tests->stencil_func, tests->stencil_ref & tests->compare_mask,
                               stencil & tests->compare_mask);
    int depth_pass = stencil_pass && compare(tests->depth_func, incoming, stored);
    unsigned op = !stencil_pass ? tests->stencil_fail :
                  depth_pass ? tests->depth_pass : tests->depth_fail;
    uint8_t updated = stencil_value(op, stencil, tests->stencil_ref);
    stencil = (stencil & ~tests->write_mask) | (updated & tests->write_mask);
    if (depth_pass && tests->depth_write)
        stored = incoming;
    *sample = ((uint32_t)stencil << 24) | stored;
    return depth_pass;
}

static void triangle(const OsrtGlesDraw *draw, RasterVertex a, RasterVertex b,
                     RasterVertex c, uint8_t *pixels, unsigned width,
                     unsigned height, unsigned stride)
{
    float area = edge(a, b, c.x, c.y);
    if (!isfinite(area) || area == 0)
        return;
    if ((draw->cull_mode == 1 && area > 0) || (draw->cull_mode == 2 && area < 0))
        return;
    if (area < 0) {
        RasterVertex swap = b;
        b = c;
        c = swap;
        area = -area;
    }
    #define MIN(a, b) ((a) < (b) ? (a) : (b))
    #define MAX(a, b) ((a) > (b) ? (a) : (b))
    unsigned x0 = pixel_limit(MIN(a.x, MIN(b.x, c.x)), width);
    unsigned y0 = pixel_limit(MIN(a.y, MIN(b.y, c.y)), height);
    unsigned x1 = pixel_limit(MAX(a.x, MAX(b.x, c.x)) + 1, width);
    unsigned y1 = pixel_limit(MAX(a.y, MAX(b.y, c.y)) + 1, height);
    #undef MIN
    #undef MAX
    for (unsigned y = y0; y < y1; ++y) {
        for (unsigned x = x0; x < x1; ++x) {
            if (!pixel_visible(draw, x, y))
                continue;
            float u = edge(b, c, x + 0.5f, y + 0.5f);
            float v = edge(c, a, x + 0.5f, y + 0.5f);
            float w = edge(a, b, x + 0.5f, y + 0.5f);
            if (!covers(u,b,c) || !covers(v,c,a) || !covers(w,a,b))
                continue;
            if (draw->depth_stencil &&
                !test_fragment(&draw->tests, &draw->depth_stencil[(size_t)y * width + x],
                               (u * a.depth + v * b.depth + w * c.depth) / area))
                continue;
            uint8_t *pixel = pixels + ((size_t)y * stride + x) * 4;
            if (!draw->blend.enabled) {
                for (unsigned k = 0; k < 4; ++k)
                    pixel[k] = unorm8(draw->fragment_uniforms[k]);
                if (draw->software_fragments)
                    ++*draw->software_fragments;
                continue;
            }
            u *= a.inv_w;
            v *= b.inv_w;
            w *= c.inv_w;
            float total = u + v + w;
            if (!isfinite(total) || total <= 0)
                continue;
            if (draw->software_fragments)
                ++*draw->software_fragments;
            float src[4], dst[4];
            for (unsigned k = 0; k < 4; ++k) {
                src[k] = unorm8((u * a.color[k] + v * b.color[k] + w * c.color[k]) / total) / 255.0f;
                dst[k] = pixel[k] / 255.0f;
            }
            for (unsigned k = 0; k < 4; ++k) {
                GxpBlendChannel blend = k == 3 ? draw->blend.alpha : draw->blend.rgb;
                float s = src[k] * factor(blend.source, k, src, dst);
                float d = dst[k] * factor(blend.destination, k, src, dst);
                pixel[k] = unorm8(blend.operation == GXP_BLEND_ADD ? d + s : d - s);
            }
        }
    }
}

int osrt_raster_draw(const OsrtGlesDraw *draw, void *pixels, unsigned width,
                     unsigned height, unsigned stride)
{
    if (!pixels || !width || !height || stride < width ||
        (uint64_t)stride * height > SIZE_MAX / 4u ||
        !draw->attributes || !draw->vertices || !draw->indices ||
        (draw->index_size != 2 && draw->index_size != 4))
        return -1;
    int colored = draw->attribute_count == 2 && draw->vertex_floats == 16 &&
                  draw->fragment_floats == 0 && draw->blend.enabled &&
                  draw->attributes[1].components == 4 &&
                  (draw->attributes[1].format == 4 || draw->attributes[1].format == 9);
    int solid = draw->attribute_count == 1 && draw->vertex_floats == 0 &&
                draw->fragment_floats == 4 && !draw->blend.enabled;
    if ((!colored && !solid) || draw->texture.pixels ||
        (draw->primitive < 4 || draw->primitive > 6) ||
        draw->attributes[0].format != 9 ||
        draw->attributes[0].components < (colored ? 3u : 2u) ||
        draw->attributes[0].components > 4 ||
        (colored && !draw->vertex_uniforms) || (solid && !draw->fragment_uniforms)) {
        fprintf(stderr, "GXM software draw requires a supported untextured triangle program\n");
        return -1;
    }
    size_t count = draw->index_count;
    if (draw->primitive == 4)
        count -= count % 3u;
    if (count < 3)
        return 0;
    if (count > SIZE_MAX / sizeof(RasterVertex))
        return -1;
    RasterVertex *vertices = malloc(count * sizeof(*vertices));
    if (!vertices)
        return -1;
    for (size_t i = 0; i < count; ++i) {
        if (!vertex_at(draw, (unsigned)i, width, height, &vertices[i])) {
            fprintf(stderr, "GXM software draw has an unsupported vertex or clip plane\n");
            free(vertices);
            return -1;
        }
    }
    size_t step = draw->primitive == 4 ? 3 : 1;
    for (size_t i = 0; i + 2 < count; i += step) {
        size_t first = draw->primitive == 6 ? 0 : i;
        size_t second = i + 1;
        if (draw->primitive == 5 && (i & 1u)) {
            first = i + 1;
            second = i;
        }
        triangle(draw, vertices[first], vertices[second], vertices[i + 2],
                 pixels, width, height, stride);
    }
    free(vertices);
    return 0;
}
