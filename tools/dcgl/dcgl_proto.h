/* SPDX-License-Identifier: GPL-3.0-or-later
 * dcgl wire protocol, shared by the 32-bit client and the 64-bit server.
 * A message is [u32 op][u32 payload bytes][payload, padded to 4 bytes].
 * Calls that return something are followed by a reply from the server:
 * [u32 bytes][data]. */
#pragma once
#include <stdint.h>

#define DCGL_VERSION 1

enum {
    OP_HELLO = 1,         /* u32 version; reply: u32 version */
    OP_ATTR,              /* u32 attr, i32 value: SDL_GL_SetAttribute */
    OP_WINDOW,            /* reply: i32 ok, i32 w, i32 h, error text */
    OP_SWAP,              /* reply (deferred, read before the next swap): u32 0 */
    OP_SWAP_INTERVAL,     /* i32; reply i32 */
    OP_FINISH,            /* reply u32 0 */
    OP_GET_ERROR,         /* reply u32 */
    OP_GET_STRING,        /* u32 name; reply text */
    OP_GET_INTEGERV,      /* u32 pname; reply i32 values */
    OP_GET_TEX_PARAMETERIV, /* u32 target, u32 pname; reply i32 */
    OP_GET_SHADERIV,      /* u32 shader, u32 pname; reply i32 */
    OP_GET_PROGRAMIV,     /* u32 program, u32 pname; reply i32 */
    OP_GET_SHADER_LOG,    /* u32 shader, i32 bufsize; reply text */
    OP_GET_PROGRAM_LOG,   /* u32 program, i32 bufsize; reply text */
    OP_GET_PROGRAM_BINARY,/* u32 program, i32 bufsize; reply u32 format + bytes */
    OP_PROGRAM_BINARY,    /* u32 program, u32 format, bytes */
    OP_CREATE_SHADER,     /* u32 type; reply u32 */
    OP_CREATE_PROGRAM,    /* reply u32 */
    OP_CHECK_FB_STATUS,   /* u32 target; reply u32 */
    OP_GEN,               /* u32 kind, i32 n; reply u32 names */
    OP_DELETE,            /* u32 kind, names */
    OP_SHADER_SOURCE,     /* u32 shader, text */
    OP_BIND_ATTRIB,       /* u32 program, u32 index, name */
    OP_UNIFORM_LOCATION,  /* u32 program, name; reply i32 */
    OP_BUFFER_DATA,       /* u32 target, u32 size, u32 usage, u32 has_data, data */
    OP_BUFFER_SUB_DATA,   /* u32 target, u32 offset, data */
    OP_MAP_WRITE,         /* u32 target, u32 offset, u32 flags, data */
    OP_TEX_IMAGE,         /* u32 target, i32 level, i32 internal, i32 w, i32 h, i32 border,
                             u32 format, u32 type, u32 has_data, tightly packed data */
    OP_TEX_SUB_IMAGE,     /* u32 target, i32 level, i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, data */
    OP_COMPRESSED_TEX_IMAGE, /* u32 target, i32 level, u32 internal, i32 w, i32 h, i32 border, data */
    OP_READ_PIXELS,       /* i32 x, y, w, h, u32 format, type, u32 bytes; reply bytes */
    OP_DRAW_ARRAYS_CLIENT,/* u32 mode, i32 first, i32 count, u32 nattr,
                             per attr: u32 index, i32 size, u32 type, u32 norm, i32 stride, u32 bytes, data */
};

enum { GEN_BUFFERS, GEN_TEXTURES, GEN_FRAMEBUFFERS, GEN_RENDERBUFFERS };
