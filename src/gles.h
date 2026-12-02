/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_GLES_H
#define OSRT_GLES_H

#include "gxp.h"

typedef struct {
    uint16_t stream, offset;
    uint8_t format, components;
    uint16_t reg;
} OsrtGlesAttribute;

typedef struct {
    const void *pixels;
    unsigned width, height, stride;
    unsigned min_filter, mag_filter, wrap_u, wrap_v;
} OsrtGlesTexture;

typedef struct {
    unsigned left, top, right, bottom;
} OsrtClipRect;

typedef struct {
    uint8_t depth_func, depth_write;
    uint8_t stencil_func, stencil_ref, compare_mask, write_mask;
    uint8_t stencil_fail, depth_fail, depth_pass;
} OsrtDepthStencil;

typedef struct {
    const char *vertex_source, *fragment_source;
    const OsrtGlesAttribute *attributes;
    unsigned attribute_count, vertex_stride;
    const void *vertices, *indices;
    unsigned vertex_bytes, index_count;
    unsigned index_size, primitive;
    const float *vertex_uniforms, *fragment_uniforms;
    unsigned vertex_floats, fragment_floats;
    GxpFragmentBlend blend;
    OsrtGlesTexture texture;
    unsigned cull_mode;
    int use_viewport;
    float viewport_xy[4];
    int use_clip;
    unsigned clip_count;
    OsrtClipRect clips[4];
    uint32_t *depth_stencil;
    OsrtDepthStencil tests;
    float depth_offset, depth_scale;
    size_t *software_fragments;
} OsrtGlesDraw;

int osrt_gles_draw(const OsrtGlesDraw *draw, void *pixels, unsigned width,
                   unsigned height, unsigned stride);
void osrt_gles_reset(void);
int osrt_raster_draw(const OsrtGlesDraw *draw, void *pixels, unsigned width,
                     unsigned height, unsigned stride);

#endif
