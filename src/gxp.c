/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gxp.h"

#include <stdio.h>

static uint32_t word(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t instruction(const uint8_t *bytes)
{
    return word(bytes) | ((uint64_t)word(bytes + 4) << 32);
}

static unsigned bits(uint64_t value, unsigned shift, unsigned width)
{
    return (unsigned)((value >> shift) & ((1u << width) - 1u));
}

enum { VARYINGS_OFFSET = 44, CODE_OFFSET = 64, VARYINGS_SIZE = 32 };

static const uint8_t *relative_data(const uint8_t *blob, uint32_t size,
                                    uint32_t field, uint32_t length)
{
    if (field > size || size - field < 4)
        return NULL;
    uint32_t relative = word(blob + field);
    if (relative < 4 || relative > size - field ||
        length > size - field - relative)
        return NULL;
    return blob + field + relative;
}

/* V32NMAD VMUL with a primary attribute or immediate left operand.
 * The supported right operand is bank 1's FP constant 1, broadcast
 * with the YYYY swizzle. Each output register number counts two lanes. */
static int multiply_by_one(uint64_t op, unsigned components, const char **position)
{
    if (bits(op, 59, 5) != 1 || bits(op, 56, 3) ||
        bits(op, 51, 2) || bits(op, 36, 3) ||
        bits(op, 12, 3) || bits(op, 32, 2) != 1 ||
        bits(op, 30, 2) != 2 || bits(op, 6, 6) ||
        !bits(op, 48, 1) || bits(op, 28, 2) != 1 ||
        bits(op, 0, 6) != 1 || bits(op, 44, 4) != 1)
        return 0;

    static const char *const attributes[] = {"a0.x", "a0.y", "a0.z", "a0.w"};
    static const char *const constants[] = {"0.0", "1.0", "2.0", "0.5"};
    unsigned base = bits(op, 22, 6) * 2;
    unsigned mask = bits(op, 39, 4);
    unsigned swizzle = bits(op, 15, 7) | (bits(op, 34, 2) << 7) |
                       (bits(op, 50, 1) << 9) | (bits(op, 53, 2) << 10);
    for (unsigned lane = 0; lane < 4; ++lane) {
        if (!(mask & (1u << lane)))
            continue;
        unsigned channel = (swizzle >> (3 * lane)) & 7u;
        if (base + lane >= 4)
            return 0;
        if (channel >= 4)
            position[base + lane] = constants[channel - 4];
        else if (bits(op, 49, 1))
            position[base + lane] = constants[0];
        else if (channel < components)
            position[base + lane] = attributes[channel];
        else
            return 0;
    }
    return mask != 0;
}

static int moves_color(uint64_t op)
{
    /* Unconditional F32 move. The second iteration advances two lanes
     * in both banks, copying primary registers 4..7 to output 4..7. */
    return bits(op, 59, 5) == 7 && !bits(op, 56, 3) &&
           !bits(op, 49, 5) && !bits(op, 46, 2) &&
           bits(op, 44, 2) == 1 && bits(op, 40, 3) == 5 &&
           bits(op, 35, 4) == 4 && bits(op, 30, 4) == 6 &&
           bits(op, 24, 4) == 3 && bits(op, 18, 6) == 2 &&
           bits(op, 6, 6) == 2;
}

static int packs_float_vector(uint64_t op, unsigned bank, unsigned first_pair,
                              unsigned internal, unsigned mask)
{
    /* VPCK concatenates the XY pairs of its two source registers.
     * This form writes the selected F32 lanes to an internal vector. */
    return bits(op, 59, 5) == 8 && !bits(op, 56, 3) &&
           !bits(op, 44, 10) && bits(op, 38, 6) == (6u << 3 | 6u) &&
           bits(op, 34, 4) == mask && !bits(op, 32, 2) &&
           bits(op, 30, 2) == bank && bits(op, 28, 2) == bank &&
           bits(op, 21, 7) == 124 + internal && !bits(op, 18, 1) &&
           bits(op, 16, 2) == 1 && bits(op, 14, 2) == 2 &&
           bits(op, 8, 6) == first_pair && !bits(op, 7, 1) &&
           bits(op, 1, 6) == first_pair + 1 && !bits(op, 0, 1) &&
           (mask == 7 || bits(op, 19, 2) == 3);
}

static int transform_mad(uint64_t op, unsigned output_pair, unsigned *axis,
                         unsigned *uniform)
{
    /* Unconditional VMAD4. Read a broadcast lane of internal vector 0,
     * multiply by secondary attributes, and add internal vector 1. */
    if (bits(op, 59, 5) != 3 || bits(op, 56, 3) ||
        bits(op, 52, 3) != 3 || bits(op, 44, 8) != 24 ||
        bits(op, 34, 5) || bits(op, 30, 2) != 3 || bits(op, 28, 2) ||
        bits(op, 10, 4) != 4 || bits(op, 6, 4) != 4)
        return 0;
    *axis = bits(op, 18, 4);
    unsigned secondary_pair = bits(op, 0, 6);
    *uniform = secondary_pair / 2;
    if (*axis > 2 || *uniform > 3)
        return 0;
    if (output_pair < 2)
        return bits(op, 39, 4) == 3 && bits(op, 32, 2) == 1 &&
               bits(op, 22, 6) == output_pair &&
               bits(op, 14, 4) == (output_pair ? 11 : 4) &&
               secondary_pair % 2 == output_pair;
    return bits(op, 39, 4) == 15 && !bits(op, 32, 2) &&
           bits(op, 22, 6) == 61 && bits(op, 14, 4) == 4 &&
           secondary_pair % 2 == 0;
}

static const char *transform_vertex(const uint8_t *blob, uint32_t size,
                                    const uint8_t *code, uint32_t count,
                                    unsigned position_components,
                                    unsigned color_components,
                                    unsigned texture_components,
                                    char source[GXP_SOURCE_SIZE])
{
    int textured = texture_components != 0;
    unsigned uniform_floats = textured ? 18 : 16;
    const uint8_t *uniforms = relative_data(blob, size, 148, 8);
    if (!uniforms || word(blob + 144) != 1 || word(blob + 100) != uniform_floats ||
        (word(uniforms) & 0xffffu) != 14 ||
        word(uniforms + 4) != (uniform_floats << 16))
        return "vertex uniform container";
    if (count != (textured ? 10u : 9u) || position_components < 3 || color_components != 4 ||
        !moves_color(instruction(code + 8)) ||
        !packs_float_vector(instruction(code + 16), 2, 0, 0, 7) ||
        !packs_float_vector(instruction(code + 24), 3, 6, 1, 15))
        return "vertex transform inputs";
    unsigned axis[4], uniform[4];
    for (unsigned i = 0; i < 4; ++i) {
        if (!transform_mad(instruction(code + (4 + i) * 8), i < 2 ? 2 : i - 2,
                           &axis[i], &uniform[i]))
            return "vertex transform arithmetic";
    }
    if (textured) {
        /* VMUL writes output 8..9 from SA16..17 times PA8..9. */
        uint64_t op = instruction(code + 64);
        if (texture_components < 2 || bits(op, 56, 8) != 8 ||
            bits(op, 48, 7) != 36 || bits(op, 39, 9) != 131 ||
            bits(op, 36, 3) || bits(op, 28, 8) != 94 ||
            bits(op, 22, 6) != 4 || bits(op, 12, 10) != 64 ||
            bits(op, 6, 6) != 8 || bits(op, 0, 6) != 4)
            return "vertex texture scale";
    }
    static const char lane[] = "xyz";
    int length = snprintf(source, GXP_SOURCE_SIZE,
                          "#version 300 es\n"
                          "layout(location=0) in vec4 a0;\n"
                          "layout(location=1) in vec4 a1;\n"
                          "uniform vec4 u0[4];\n"
                          "uniform vec4 osrt_viewport;\n"
                          "out vec4 v_Color0;\n"
                          "%s"
                          "void main() {\n"
                          "    vec4 t = u0[3];\n"
                          "    t = a0.%c * u0[%u] + t;\n"
                          "    t = a0.%c * u0[%u] + t;\n"
                          "    vec2 xy = a0.%c * u0[%u].xy + t.xy;\n"
                          "    vec2 zw = a0.%c * u0[%u].zw + t.zw;\n"
                          "    gl_Position = vec4(xy, 2.0 * zw.x - zw.y, zw.y);\n"
                          "    gl_Position.xy = gl_Position.xy * osrt_viewport.xy + gl_Position.w * osrt_viewport.zw;\n"
                          "    v_Color0 = clamp(a1, 0.0, 1.0);\n"
                          "%s}\n",
                          textured ? "layout(location=2) in vec4 a2;\n"
                                     "uniform vec2 u1;\nout vec2 v_TexCoord0;\n" : "",
                          lane[axis[0]], uniform[0], lane[axis[1]], uniform[1],
                          lane[axis[2]], uniform[2], lane[axis[3]], uniform[3],
                          textured ? "    v_TexCoord0 = a2.xy * u1;\n" : "");
    return length < 0 || length >= GXP_SOURCE_SIZE ? "GLSL buffer" : NULL;
}

const char *osrt_gxp_vertex_source(const uint8_t *blob, uint32_t size,
                                  unsigned position_components,
                                  unsigned color_components,
                                  unsigned texture_components,
                                  char source[GXP_SOURCE_SIZE])
{
    if (size < 72 || (word(blob + 20) & 3u) ||
        word(blob + 56) != 0x10000 || word(blob + 68))
        return "vertex phases";
    const uint8_t *outputs = relative_data(blob, size, VARYINGS_OFFSET, VARYINGS_SIZE);
    if (!outputs)
        return "varyings offset";
    uint32_t count = word(blob + 60);
    uint32_t offset = word(blob + CODE_OFFSET);
    if (offset < 8 || offset > size - CODE_OFFSET || count < 3 ||
        count > (size - CODE_OFFSET - offset) / 8)
        return "primary program bounds";
    const uint8_t *code = blob + CODE_OFFSET + offset;
    /* Single-phase entry and end-of-program vertex emission. */
    if (instruction(code) != UINT64_C(0xfa44070000000000) ||
        instruction(code + (size_t)(count - 1) * 8) != UINT64_C(0xfb275000a0200000))
        return "vertex control instructions";
    /* The low 12 bits describe clip, point size, fog, and color outputs. */
    unsigned outputs_mask = word(outputs + 16) & 0xfffu;
    uint32_t texcoords = word(outputs + 20);
    if (outputs_mask == 0x800 && texcoords == (texture_components ? 1u : 0u))
        return transform_vertex(blob, size, code, count, position_components,
                                color_components, texture_components, source);
    if (outputs_mask || texcoords || color_components || texture_components)
        return "vertex outputs";

    const char *position[4] = {0};
    for (uint32_t i = 1; i < count - 1; ++i) {
        if (!multiply_by_one(instruction(code + (size_t)i * 8), position_components,
                             position))
            return "vertex arithmetic";
    }
    if (!position[0] || !position[1] || !position[2] || !position[3])
        return "incomplete position output";
    int length = snprintf(source, GXP_SOURCE_SIZE,
                          "#version 300 es\n"
                          "layout(location=0) in vec4 a0;\n"
                          "uniform vec4 osrt_viewport;\n"
                          "void main() {\n"
                          "    vec4 p = vec4(%s, %s, %s, %s);\n"
                          "    gl_Position = vec4(p.xy, 2.0 * p.z - p.w, p.w);\n"
                          "    gl_Position.xy = gl_Position.xy * osrt_viewport.xy + gl_Position.w * osrt_viewport.zw;\n"
                          "}\n",
                          position[0], position[1], position[2], position[3]);
    return length < 0 || length >= GXP_SOURCE_SIZE ? "GLSL buffer" : NULL;
}

static int packs_vertex_color(uint64_t op)
{
    /* Scaled F32-to-U8 VPCK places iterator RGBA in primary register 0. */
    return bits(op, 59, 5) == 8 && !bits(op, 56, 3) && !bits(op, 44, 11) &&
           bits(op, 38, 6) == (6u << 3) && bits(op, 34, 4) == 15 &&
           bits(op, 28, 6) == 42 && !bits(op, 21, 7) &&
           bits(op, 14, 7) == 118 && !bits(op, 7, 7) && bits(op, 0, 7) == 2;
}

static int decode_native_color_blend(uint64_t op, GxpFragmentBlend *blend)
{
    /* The first source is native color (output 0), and the second
     * source is the packed iterator. SOP subtraction is dst - src. */
    if (bits(op, 59, 5) != 16 || bits(op, 57, 2) || bits(op, 54, 1) ||
        bits(op, 48, 4) || bits(op, 44, 3) || bits(op, 28, 6) != 22 ||
        bits(op, 20, 8) || bits(op, 0, 16))
        return 0;
    unsigned rgb_op = bits(op, 18, 2), alpha_op = bits(op, 16, 2);
    unsigned dst_rgb = bits(op, 38, 3), src_rgb = bits(op, 35, 3);
    unsigned dst_alpha = bits(op, 52, 2), src_alpha = bits(op, 41, 2);
    if (rgb_op > 1 || alpha_op > 1 || dst_rgb > 4 || src_rgb > 4 ||
        dst_alpha > 2 || src_alpha > 2)
        return 0;

    /* Each selector has adjacent normal and complemented factors. */
    static const GxpBlendFactor rgb[] = {
        GXP_BLEND_ZERO, GXP_BLEND_ONE,
        GXP_BLEND_DEST_COLOR, GXP_BLEND_ONE_MINUS_DEST_COLOR,
        GXP_BLEND_SOURCE_COLOR, GXP_BLEND_ONE_MINUS_SOURCE_COLOR,
        GXP_BLEND_DEST_ALPHA, GXP_BLEND_ONE_MINUS_DEST_ALPHA,
        GXP_BLEND_SOURCE_ALPHA, GXP_BLEND_ONE_MINUS_SOURCE_ALPHA
    };
    static const GxpBlendFactor alpha[] = {
        GXP_BLEND_ZERO, GXP_BLEND_ONE,
        GXP_BLEND_DEST_ALPHA, GXP_BLEND_ONE_MINUS_DEST_ALPHA,
        GXP_BLEND_SOURCE_ALPHA, GXP_BLEND_ONE_MINUS_SOURCE_ALPHA
    };
    *blend = (GxpFragmentBlend){
        .enabled = 1,
        .rgb = {
            rgb_op ? GXP_BLEND_REVERSE_SUBTRACT : GXP_BLEND_ADD,
            rgb[2 * src_rgb + bits(op, 47, 1)],
            rgb[2 * dst_rgb + bits(op, 56, 1)]
        },
        .alpha = {
            alpha_op ? GXP_BLEND_REVERSE_SUBTRACT : GXP_BLEND_ADD,
            alpha[2 * src_alpha + bits(op, 34, 1)],
            alpha[2 * dst_alpha + bits(op, 43, 1)]
        }
    };
    return 1;
}

static int multiplies_color_and_texture(uint64_t op, unsigned texture_swizzle)
{
    /* F32 VMUL multiplies PA0..3 by internal vector 0, in XYZW order,
     * and writes the four results back to internal vector 0. */
    return bits(op, 56, 8) == 8 && bits(op, 48, 7) == 36 &&
           bits(op, 39, 5) == 15 && bits(op, 44, 4) == texture_swizzle &&
           !bits(op, 36, 3) &&
           bits(op, 28, 8) == 72 && bits(op, 22, 6) == 60 &&
           bits(op, 12, 10) == 64 && !bits(op, 6, 6) && bits(op, 0, 6) == 60;
}

static int packs_texture_color(const uint8_t *code, int *texture_alpha)
{
    uint64_t unpack = instruction(code + 16);
    uint64_t multiply = instruction(code + 24);
    uint64_t pack = instruction(code + 32);
    /* A scheduling NOP precedes the F32 texture query result. The first
     * pack copies PA4..7 to internal vector 0. The last pack scales that
     * internal vector to U8 and writes it to PA0 for SOP2. */
    if (instruction(code + 8) != UINT64_C(0xf800094000000000) ||
        bits(pack, 56, 8) != 64 || bits(pack, 44, 11) != 16 ||
        bits(pack, 38, 6) != 48 || bits(pack, 34, 4) != 15 ||
        bits(pack, 28, 6) != 34 || bits(pack, 21, 7) ||
        bits(pack, 14, 7) != 118 || bits(pack, 7, 7) != 120 ||
        bits(pack, 0, 7))
        return 0;
    if (packs_float_vector(unpack, 2, 2, 0, 15) &&
        multiplies_color_and_texture(multiply, 4)) {
        *texture_alpha = 1;
        return 1;
    }
    /* The RGB-only variant uses the XYZ1 swizzle for the texture value. */
    *texture_alpha = 0;
    return packs_float_vector(unpack, 2, 2, 0, 7) &&
           multiplies_color_and_texture(multiply, 15);
}

static const char *color_fragment(const uint8_t *blob, uint32_t size, int textured,
                                  GxpFragmentBlend *blend, char source[GXP_SOURCE_SIZE])
{
    const uint8_t *varyings = relative_data(blob, size, VARYINGS_OFFSET, VARYINGS_SIZE);
    uint32_t count = textured ? 6 : 3;
    if (!varyings || varyings[10] != 7 || varyings[11] != 4 ||
        (word(varyings + 12) & 0xffffu) != 1 ||
        word(blob + 36) != (uint32_t)textured || word(blob + 60) != count)
        return "fragment color layout";
    uint32_t varying_offset = (uint32_t)(varyings - blob);
    const uint8_t *input = relative_data(blob, size, varying_offset + 16, 16);
    if (!input)
        return "fragment iterator bounds";
    uint32_t flags = word(input);
    if ((flags & 0x4000f70fu) != (textured ? 0xa100u : 0xa00fu) ||
        (flags & 0x30100000u) != 0x100000u ||
        bits(flags, 22, 2) != 3 || bits(word(input + 8), 4, 2) != 3)
        return "fragment color iterator";
    if (textured && (word(input + 4) || bits(word(input + 8), 6, 2) != 3 ||
                     bits(word(input + 12), 4, 2) != 3))
        return "fragment texture iterator";
    if (textured) {
        const uint8_t *sampler = relative_data(blob, size, 40, 16);
        if (!sampler || sampler[4] != 2 || (sampler[7] & 0x10) ||
            word(sampler + 8) != 1 || word(sampler + 12))
            return "fragment sampler layout";
    }
    const uint8_t *code = relative_data(blob, size, CODE_OFFSET, count * 8);
    GxpFragmentBlend decoded;
    int texture_alpha = 0;
    if (!code || instruction(code) != UINT64_C(0xfa44070000000000) ||
        !(textured ? packs_texture_color(code, &texture_alpha) :
                      packs_vertex_color(instruction(code + 8))) ||
        !decode_native_color_blend(instruction(code + (count - 1) * 8), &decoded))
        return "fragment color arithmetic";

    const char *value = "v_Color0";
    if (textured)
        value = texture_alpha ? "v_Color0 * texture(s0, v_TexCoord0)" :
                                "v_Color0 * vec4(texture(s0, v_TexCoord0).rgb, 1.0)";
    int length = snprintf(source, GXP_SOURCE_SIZE,
                          "#version 300 es\n"
                          "precision highp float;\n"
                          "%s"
                          "in vec4 v_Color0;\n"
                          "layout(location=0) out vec4 color;\n"
                          "void main() {\n"
                          "    vec4 c = %s;\n"
                          "    color = round(clamp(c, 0.0, 1.0) * 255.0) / 255.0;\n"
                          "}\n",
                          textured ? "in vec2 v_TexCoord0;\nuniform sampler2D s0;\n" : "",
                          value);
    if (length < 0 || length >= GXP_SOURCE_SIZE)
        return "GLSL buffer";
    *blend = decoded;
    return NULL;
}

const char *osrt_gxp_fragment_source(const uint8_t *blob, uint32_t size,
                                    GxpFragmentBlend *blend,
                                    char source[GXP_SOURCE_SIZE])
{
    *blend = (GxpFragmentBlend){0};
    if (size < 148 || word(blob + 56) != 0x10000 || word(blob + 68))
        return "fragment phases";
    uint32_t flags = word(blob + 20) & 0x1ffffu;
    if (flags == 0x30c1 || flags == 0x38c1)
        return color_fragment(blob, size, flags == 0x38c1, blend, source);
    if (flags != 1 || word(blob + 60) != 2)
        return "fragment phases";
    const uint8_t *varyings = relative_data(blob, size, VARYINGS_OFFSET, VARYINGS_SIZE);
    if (!varyings || varyings[8] || varyings[10] != 1 || varyings[11] != 4 ||
        (word(varyings + 12) & 0xffffu))
        return "fragment inputs or output format";
    const uint8_t *container = relative_data(blob, size, 148, 8);
    if (word(blob + 144) != 1 || !container || (word(container) & 0xffffu) != 14 ||
        word(container + 4) != 0x40000 || word(blob + 100) != 4)
        return "fragment uniform container";
    const uint8_t *code = relative_data(blob, size, CODE_OFFSET, 16);
    if (!code || instruction(code) != UINT64_C(0xfa44070000000000))
        return "fragment control instructions";

    /* Unconditional, unscaled VPCK from two pairs of F32 secondary registers
     * into the four F16 color components starting in primary register zero. */
    uint64_t op = instruction(code + 8);
    if (bits(op, 59, 5) != 8 || bits(op, 56, 3) ||
        bits(op, 44, 10) || bits(op, 41, 3) != 6 || bits(op, 38, 3) != 5 ||
        bits(op, 34, 4) != 15 || bits(op, 32, 2) != 2 ||
        bits(op, 28, 4) != 15 || bits(op, 21, 7) || bits(op, 18, 1) ||
        bits(op, 8, 6) || bits(op, 1, 6) != 1)
        return "fragment arithmetic";
    static const char channel[] = "xyzw";
    int length = snprintf(source, GXP_SOURCE_SIZE,
                          "#version 300 es\n"
                          "precision highp float;\n"
                          "uniform vec4 u0;\n"
                          "layout(location=0) out vec4 color;\n"
                          "void main() {\n"
                          "    vec4 c = u0.%c%c%c%c;\n"
                          "    color = vec4(unpackHalf2x16(packHalf2x16(c.xy)),\n"
                          "                 unpackHalf2x16(packHalf2x16(c.zw)));\n"
                          "}\n",
                          channel[bits(op, 0, 1) | (bits(op, 7, 1) << 1)],
                          channel[bits(op, 16, 2)], channel[bits(op, 14, 2)],
                          channel[bits(op, 19, 2)]);
    return length < 0 || length >= GXP_SOURCE_SIZE ? "GLSL buffer" : NULL;
}
