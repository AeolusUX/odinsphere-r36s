/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_GXP_H
#define OSRT_GXP_H

#include <stddef.h>
#include <stdint.h>

enum { GXP_SOURCE_SIZE = 1024 };

typedef enum {
    GXP_BLEND_ZERO,
    GXP_BLEND_ONE,
    GXP_BLEND_DEST_COLOR,
    GXP_BLEND_ONE_MINUS_DEST_COLOR,
    GXP_BLEND_SOURCE_COLOR,
    GXP_BLEND_ONE_MINUS_SOURCE_COLOR,
    GXP_BLEND_DEST_ALPHA,
    GXP_BLEND_ONE_MINUS_DEST_ALPHA,
    GXP_BLEND_SOURCE_ALPHA,
    GXP_BLEND_ONE_MINUS_SOURCE_ALPHA
} GxpBlendFactor;

typedef enum {
    GXP_BLEND_ADD,
    GXP_BLEND_REVERSE_SUBTRACT
} GxpBlendOperation;

typedef struct {
    GxpBlendOperation operation;
    GxpBlendFactor source, destination;
} GxpBlendChannel;

typedef struct {
    int enabled;
    GxpBlendChannel rgb, alpha;
} GxpFragmentBlend;

const char *osrt_gxp_vertex_source(const uint8_t *blob, uint32_t size,
                                  unsigned position_components,
                                  unsigned color_components,
                                  unsigned texture_components,
                                  char source[GXP_SOURCE_SIZE]);
const char *osrt_gxp_fragment_source(const uint8_t *blob, uint32_t size,
                                    GxpFragmentBlend *blend,
                                    char source[GXP_SOURCE_SIZE]);

#endif
