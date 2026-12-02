/* SPDX-License-Identifier: GPL-3.0-or-later
 * C interface to Vita3K's GXP shader recompiler: turns a GXM program into
 * GLSL ES source for the host GPU.
 */
#ifndef DC_GXP_GLSL_H
#define DC_GXP_GLSL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Matches SceGxmVertexAttribute (8 bytes). */
typedef struct {
    uint16_t stream_index;
    uint16_t offset;
    uint8_t format;
    uint8_t component_count;
    uint16_t reg_index;
} DcVertexAttribute;

typedef struct {
    /* Vertex programs: the attribute layout given to
     * sceGxmShaderPatcherCreateVertexProgram (may be NULL). */
    const DcVertexAttribute *attributes;
    unsigned attribute_count;
    /* SceGxmColorFormat of the render target (fragment programs). */
    uint32_t color_format;
    /* SceGxmTextureFormat for each texture unit, 0 when unknown. */
    uint32_t vertex_textures[16];
    uint32_t fragment_textures[16];
    /* Nonzero when the GPU has GL_EXT_shader_framebuffer_fetch: fragment
     * programs that blend in the shader then read the current colour. */
    int framebuffer_fetch;
} DcShaderHints;

/* Returns malloc'd GLSL ES source, or NULL on failure. name is only used
 * in messages and as a header comment. */
char *dc_gxp_to_glsl(const void *gxp_program, const char *name,
                     const DcShaderHints *hints);

/* 1 when the program is a fragment program, 0 for vertex. */
int dc_gxp_is_fragment(const void *gxp_program);

#ifdef __cplusplus
}
#endif

#endif
