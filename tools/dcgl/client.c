/* SPDX-License-Identifier: GPL-3.0-or-later
 * dcgl client: a stand-in libSDL2-2.0.so.0 for 32-bit dcrt on firmware with
 * no 32-bit GPU driver (muOS on PowerVR devices). Window and GL calls go to
 * dcgl-server, a 64-bit process that owns the real window and an OpenGL ES
 * 3.x context; everything else is passed to the firmware's 32-bit SDL. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dcgl_proto.h"
#include "dcgl_ops_gen.h"

#define GL_APIENTRY
#define EXPORT __attribute__((visibility("default")))
typedef unsigned GLenum;
typedef unsigned GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef char GLchar;
typedef unsigned char GLboolean;
typedef unsigned GLbitfield;

/* ---- transport --------------------------------------------------------- */

#define BUF_BYTES (4u << 20)
static pthread_mutex_t g_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static int g_fd = -1, g_dead, g_swaps_pending;
static uint8_t *g_buf;
static size_t g_len;

static void die_quiet(const char *why)
{
    if (!g_dead)
        fprintf(stderr, "[dcgl] client: %s (%s); GL output stops\n", why, strerror(errno));
    g_dead = 1;
}

static void send_all(const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n && !g_dead) {
        ssize_t r = send(g_fd, b, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            die_quiet("server gone");
            return;
        }
        b += r;
        n -= (size_t)r;
    }
}

static void recv_all(void *p, size_t n)
{
    uint8_t *b = p;
    while (n && !g_dead) {
        ssize_t r = recv(g_fd, b, n, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            die_quiet("server gone");
            memset(b, 0, n);
            return;
        }
        b += r;
        n -= (size_t)r;
    }
    if (g_dead)
        memset(b, 0, n);
}

static uint64_t g_st_bytes, g_st_sync, g_st_frames;
static double g_st_wait;

static void flush_buf(void)
{
    g_st_bytes += g_len;
    if (g_len)
        send_all(g_buf, g_len);
    g_len = 0;
}

/* Reserve a message with `bytes` of payload and return the payload. */
static uint32_t *enc_begin(uint32_t op, uint32_t bytes)
{
    uint32_t padded = (bytes + 3) & ~3u;
    if (g_len + 8 + padded > BUF_BYTES)
        flush_buf();
    uint32_t *h = (uint32_t *)(g_buf + g_len);
    h[0] = op;
    h[1] = bytes;
    g_len += 8 + padded;
    return h + 2;
}
static void enc_end(void) {}

/* A message of `nw` header words followed by `n` bytes of data. */
static void enc_data(uint32_t op, const uint32_t *words, uint32_t nw, const void *data, size_t n)
{
    uint32_t bytes = nw * 4 + (uint32_t)n;
    uint32_t padded = (bytes + 3) & ~3u;
    if (8 + padded <= BUF_BYTES) {
        uint32_t *w = enc_begin(op, bytes);
        memcpy(w, words, nw * 4);
        if (n)
            memcpy((uint8_t *)w + nw * 4, data, n);
        return;
    }
    flush_buf();
    uint32_t h[2] = {op, bytes};
    send_all(h, 8);
    send_all(words, nw * 4);
    send_all(data, n);
    static const uint8_t zero[4];
    send_all(zero, padded - bytes);
}

static void drain_swaps(void)
{
    while (g_swaps_pending > 0) {
        uint32_t r[2];
        recv_all(r, 8);
        g_swaps_pending--;
    }
}

/* Read a reply into `out` (at most `max` bytes); returns its size. */
static uint32_t reply(void *out, uint32_t max)
{
    flush_buf();
    drain_swaps();
    g_st_sync++;
    uint32_t n = 0;
    recv_all(&n, 4);
    uint32_t keep = n < max ? n : max;
    recv_all(out, keep);
    uint8_t sink[256];
    for (uint32_t left = n - keep; left && !g_dead;) {
        uint32_t k = left < sizeof(sink) ? left : (uint32_t)sizeof(sink);
        recv_all(sink, k);
        left -= k;
    }
    return keep;
}

static uint32_t call_u32(uint32_t op, const uint32_t *w, uint32_t nw)
{
    enc_data(op, w, nw, NULL, 0);
    uint32_t r = 0;
    reply(&r, 4);
    return r;
}

#define LOCK() pthread_mutex_lock(&g_mu)
#define UNLOCK() pthread_mutex_unlock(&g_mu)

/* ---- client-side state ------------------------------------------------- */

#define MAX_ATTR 16
static struct {
    const void *ptr; /* client memory, or NULL when sourced from a buffer */
    GLint size;
    GLenum type;
    GLboolean norm;
    GLsizei stride;
} g_attr[MAX_ATTR];
static GLuint g_array_buffer;
static GLint g_unpack_align = 4, g_unpack_row, g_unpack_skip_rows, g_unpack_skip_px;
static GLint g_pack_align = 4, g_pack_row;
static struct { GLenum target; uint32_t off, len, flags; void *p; } g_map[4];

static uint32_t type_bytes(GLenum t)
{
    switch (t) {
    case 0x1400: case 0x1401: return 1;           /* BYTE, UNSIGNED_BYTE */
    case 0x1402: case 0x1403: case 0x140B: return 2; /* SHORT, USHORT, HALF_FLOAT */
    default: return 4;
    }
}

static uint32_t pixel_bytes(GLenum format, GLenum type)
{
    switch (type) {
    case 0x8033: case 0x8034: case 0x8363: return 2; /* 4444, 5551, 565 */
    case 0x8368: case 0x8C3B: case 0x8C3E: case 0x84FA: return 4;
    }
    uint32_t ch;
    switch (format) {
    case 0x1903: case 0x8D94: case 0x1909: case 0x1906: case 0x1902: ch = 1; break;
    case 0x8227: case 0x8228: case 0x190A: case 0x84F9: ch = 2; break;
    case 0x1907: case 0x8D98: ch = 3; break;
    default: ch = 4;
    }
    return ch * type_bytes(type);
}

/* Copy w x h pixels laid out by the unpack state into a packed buffer. */
static void *pack_pixels(const void *src, GLsizei w, GLsizei h, GLenum format, GLenum type, size_t *out_n)
{
    uint32_t bpp = pixel_bytes(format, type);
    size_t row = (size_t)w * bpp;
    size_t pitch = (size_t)(g_unpack_row > 0 ? g_unpack_row : w) * bpp;
    pitch = (pitch + (size_t)g_unpack_align - 1) / (size_t)g_unpack_align * (size_t)g_unpack_align;
    const uint8_t *s = (const uint8_t *)src + (size_t)g_unpack_skip_rows * pitch + (size_t)g_unpack_skip_px * bpp;
    *out_n = row * (size_t)h;
    if (pitch == row)
        return (void *)s;
    uint8_t *d = malloc(*out_n ? *out_n : 1);
    for (GLsizei y = 0; y < h; y++)
        memcpy(d + (size_t)y * row, s + (size_t)y * pitch, row);
    return d;
}

static size_t pack_size(GLsizei w, GLsizei h, GLenum format, GLenum type)
{
    uint32_t bpp = pixel_bytes(format, type);
    size_t pitch = (size_t)(g_pack_row > 0 ? g_pack_row : w) * bpp;
    pitch = (pitch + (size_t)g_pack_align - 1) / (size_t)g_pack_align * (size_t)g_pack_align;
    return h > 0 ? pitch * (size_t)(h - 1) + (size_t)w * bpp : 0;
}

#include "dcgl_client_gen.c"

/* ---- hand-written GL entry points --------------------------------------- */

static GLenum GL_APIENTRY c_glGetError(void)
{
    LOCK();
    uint32_t r = call_u32(OP_GET_ERROR, NULL, 0);
    UNLOCK();
    return r;
}

static void GL_APIENTRY c_glFinish(void)
{
    LOCK();
    call_u32(OP_FINISH, NULL, 0);
    UNLOCK();
}

static const GLubyte *GL_APIENTRY c_glGetString(GLenum name)
{
    static struct { GLenum name; char *s; } cache[16];
    LOCK();
    for (int i = 0; i < 16 && cache[i].s; i++)
        if (cache[i].name == name) {
            UNLOCK();
            return (const GLubyte *)cache[i].s;
        }
    char *buf = malloc(65536);
    uint32_t w = name;
    enc_data(OP_GET_STRING, &w, 1, NULL, 0);
    uint32_t n = reply(buf, 65535);
    buf[n] = 0;
    char *s = n ? realloc(buf, n + 1) : (free(buf), NULL);
    for (int i = 0; i < 16; i++)
        if (!cache[i].s) {
            cache[i].name = name;
            cache[i].s = s;
            break;
        }
    UNLOCK();
    return (const GLubyte *)s;
}

static void GL_APIENTRY c_glGetIntegerv(GLenum pname, GLint *v)
{
    LOCK();
    uint32_t w = pname;
    enc_data(OP_GET_INTEGERV, &w, 1, NULL, 0);
    GLint tmp[256];
    uint32_t n = reply(tmp, sizeof(tmp));
    memcpy(v, tmp, n);
    UNLOCK();
}

static void get_iv(uint32_t op, GLuint a, GLenum b, GLint *v)
{
    LOCK();
    uint32_t w[2] = {a, b};
    *v = (GLint)call_u32(op, w, 2);
    UNLOCK();
}
static void GL_APIENTRY c_glGetTexParameteriv(GLenum t, GLenum p, GLint *v) { get_iv(OP_GET_TEX_PARAMETERIV, t, p, v); }
static void GL_APIENTRY c_glGetShaderiv(GLuint s, GLenum p, GLint *v) { get_iv(OP_GET_SHADERIV, s, p, v); }
static void GL_APIENTRY c_glGetProgramiv(GLuint s, GLenum p, GLint *v) { get_iv(OP_GET_PROGRAMIV, s, p, v); }

static void get_log(uint32_t op, GLuint obj, GLsizei bufsize, GLsizei *len, GLchar *log)
{
    LOCK();
    uint32_t w[2] = {obj, (uint32_t)bufsize};
    enc_data(op, w, 2, NULL, 0);
    uint32_t n = reply(log, bufsize > 0 ? (uint32_t)bufsize - 1 : 0);
    if (bufsize > 0)
        log[n] = 0;
    if (len)
        *len = (GLsizei)n;
    UNLOCK();
}
static void GL_APIENTRY c_glGetShaderInfoLog(GLuint s, GLsizei b, GLsizei *l, GLchar *g) { get_log(OP_GET_SHADER_LOG, s, b, l, g); }
static void GL_APIENTRY c_glGetProgramInfoLog(GLuint s, GLsizei b, GLsizei *l, GLchar *g) { get_log(OP_GET_PROGRAM_LOG, s, b, l, g); }

static void GL_APIENTRY c_glGetProgramBinary(GLuint p, GLsizei bufsize, GLsizei *len, GLenum *format, void *bin)
{
    LOCK();
    uint32_t w[2] = {p, (uint32_t)bufsize};
    enc_data(OP_GET_PROGRAM_BINARY, w, 2, NULL, 0);
    flush_buf();
    drain_swaps();
    uint32_t n = 0, fmt = 0;
    recv_all(&n, 4);
    if (n >= 4) {
        recv_all(&fmt, 4);
        n -= 4;
        recv_all(bin, n); /* the server never sends more than bufsize */
    }
    if (len)
        *len = (GLsizei)n;
    if (format)
        *format = fmt;
    UNLOCK();
}

static void GL_APIENTRY c_glProgramBinary(GLuint p, GLenum format, const void *bin, GLsizei len)
{
    LOCK();
    uint32_t w[2] = {p, format};
    enc_data(OP_PROGRAM_BINARY, w, 2, bin, (size_t)len);
    UNLOCK();
}

static GLuint GL_APIENTRY c_glCreateShader(GLenum t)
{
    LOCK();
    uint32_t r = call_u32(OP_CREATE_SHADER, &t, 1);
    UNLOCK();
    return r;
}
static GLuint GL_APIENTRY c_glCreateProgram(void)
{
    LOCK();
    uint32_t r = call_u32(OP_CREATE_PROGRAM, NULL, 0);
    UNLOCK();
    return r;
}
static GLenum GL_APIENTRY c_glCheckFramebufferStatus(GLenum t)
{
    LOCK();
    uint32_t r = call_u32(OP_CHECK_FB_STATUS, &t, 1);
    UNLOCK();
    return r;
}

static void gen(uint32_t kind, GLsizei n, GLuint *out)
{
    LOCK();
    uint32_t w[2] = {kind, (uint32_t)n};
    enc_data(OP_GEN, w, 2, NULL, 0);
    reply(out, (uint32_t)n * 4);
    UNLOCK();
}
static void del(uint32_t kind, GLsizei n, const GLuint *names)
{
    LOCK();
    if (kind == GEN_BUFFERS)
        for (GLsizei i = 0; i < n; i++)
            if (names[i] == g_array_buffer)
                g_array_buffer = 0;
    uint32_t w = kind;
    enc_data(OP_DELETE, &w, 1, names, (size_t)n * 4);
    UNLOCK();
}
static void GL_APIENTRY c_glGenBuffers(GLsizei n, GLuint *b) { gen(GEN_BUFFERS, n, b); }
static void GL_APIENTRY c_glGenTextures(GLsizei n, GLuint *b) { gen(GEN_TEXTURES, n, b); }
static void GL_APIENTRY c_glGenFramebuffers(GLsizei n, GLuint *b) { gen(GEN_FRAMEBUFFERS, n, b); }
static void GL_APIENTRY c_glGenRenderbuffers(GLsizei n, GLuint *b) { gen(GEN_RENDERBUFFERS, n, b); }
static void GL_APIENTRY c_glDeleteTextures(GLsizei n, const GLuint *b) { del(GEN_TEXTURES, n, b); }
static void GL_APIENTRY c_glDeleteFramebuffers(GLsizei n, const GLuint *b) { del(GEN_FRAMEBUFFERS, n, b); }
static void GL_APIENTRY c_glDeleteRenderbuffers(GLsizei n, const GLuint *b) { del(GEN_RENDERBUFFERS, n, b); }
static void GL_APIENTRY c_glDeleteBuffers(GLsizei n, const GLuint *b) { del(GEN_BUFFERS, n, b); }

static void GL_APIENTRY c_glBindBuffer_track(GLenum t, GLuint b)
{
    LOCK();
    if (t == 0x8892)
        g_array_buffer = b;
    c_glBindBuffer(t, b);
    UNLOCK();
}

static void GL_APIENTRY c_glShaderSource(GLuint s, GLsizei count, const GLchar *const *str, const GLint *lens)
{
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++)
        total += lens && lens[i] >= 0 ? (size_t)lens[i] : strlen(str[i]);
    char *all = malloc(total + 1), *p = all;
    for (GLsizei i = 0; i < count; i++) {
        size_t n = lens && lens[i] >= 0 ? (size_t)lens[i] : strlen(str[i]);
        memcpy(p, str[i], n);
        p += n;
    }
    LOCK();
    enc_data(OP_SHADER_SOURCE, &s, 1, all, total);
    UNLOCK();
    free(all);
}

static void GL_APIENTRY c_glBindAttribLocation(GLuint p, GLuint i, const GLchar *name)
{
    LOCK();
    uint32_t w[2] = {p, i};
    enc_data(OP_BIND_ATTRIB, w, 2, name, strlen(name) + 1);
    UNLOCK();
}

/* dcrt's present looks a uniform up every frame; a round trip there makes the
 * game wait for the server to finish the whole frame. Locations only change
 * when a program is relinked or deleted. */
static struct { GLuint prog; char name[32]; GLint loc; } g_uloc[64];
static int g_nuloc;

static GLint GL_APIENTRY c_glGetUniformLocation(GLuint p, const GLchar *name)
{
    LOCK();
    for (int i = 0; i < g_nuloc; i++)
        if (g_uloc[i].prog == p && !strcmp(g_uloc[i].name, name)) {
            GLint loc = g_uloc[i].loc;
            UNLOCK();
            return loc;
        }
    enc_data(OP_UNIFORM_LOCATION, &p, 1, name, strlen(name) + 1);
    GLint r = -1;
    reply(&r, 4);
    if (g_nuloc < 64 && strlen(name) < sizeof(g_uloc[0].name)) {
        g_uloc[g_nuloc].prog = p;
        strcpy(g_uloc[g_nuloc].name, name);
        g_uloc[g_nuloc].loc = r;
        g_nuloc++;
    }
    UNLOCK();
    return r;
}

static void forget_uniforms(GLuint p)
{
    for (int i = 0; i < g_nuloc;)
        if (g_uloc[i].prog == p)
            g_uloc[i] = g_uloc[--g_nuloc];
        else
            i++;
}
static void GL_APIENTRY c_glLinkProgram_hook(GLuint p)
{
    LOCK();
    forget_uniforms(p);
    c_glLinkProgram(p);
    UNLOCK();
}
static void GL_APIENTRY c_glDeleteProgram_hook(GLuint p)
{
    LOCK();
    forget_uniforms(p);
    c_glDeleteProgram(p);
    UNLOCK();
}

static void GL_APIENTRY c_glBufferData(GLenum t, intptr_t size, const void *data, GLenum usage)
{
    LOCK();
    uint32_t w[4] = {t, (uint32_t)size, usage, data != NULL};
    enc_data(OP_BUFFER_DATA, w, 4, data, data ? (size_t)size : 0);
    UNLOCK();
}

static void GL_APIENTRY c_glBufferSubData(GLenum t, intptr_t off, intptr_t size, const void *data)
{
    LOCK();
    uint32_t w[2] = {t, (uint32_t)off};
    enc_data(OP_BUFFER_SUB_DATA, w, 2, data, (size_t)size);
    UNLOCK();
}

static void *GL_APIENTRY c_glMapBufferRange(GLenum t, intptr_t off, intptr_t len, GLbitfield flags)
{
    if (flags & 1) /* GL_MAP_READ_BIT: not supported over the bridge */
        return NULL;
    LOCK();
    void *p = NULL;
    for (int i = 0; i < 4; i++)
        if (!g_map[i].p) {
            p = malloc(len ? (size_t)len : 1);
            g_map[i].target = t;
            g_map[i].off = (uint32_t)off;
            g_map[i].len = (uint32_t)len;
            g_map[i].flags = flags;
            g_map[i].p = p;
            break;
        }
    UNLOCK();
    return p;
}

static GLboolean GL_APIENTRY c_glUnmapBuffer(GLenum t)
{
    LOCK();
    for (int i = 0; i < 4; i++)
        if (g_map[i].p && g_map[i].target == t) {
            uint32_t w[3] = {t, g_map[i].off, g_map[i].flags};
            enc_data(OP_MAP_WRITE, w, 3, g_map[i].p, g_map[i].len);
            free(g_map[i].p);
            g_map[i].p = NULL;
            break;
        }
    UNLOCK();
    return 1;
}

static void GL_APIENTRY c_glPixelStorei(GLenum p, GLint v)
{
    LOCK();
    switch (p) {
    case 0x0CF5: g_unpack_align = v > 0 ? v : 1; break;
    case 0x0CF2: g_unpack_row = v; break;
    case 0x0CF3: g_unpack_skip_rows = v; break;
    case 0x0CF4: g_unpack_skip_px = v; break;
    default:
        if (p == 0x0D05)
            g_pack_align = v > 0 ? v : 1;
        else if (p == 0x0D02)
            g_pack_row = v;
        c_glPixelStorei_fwd(p, v);
    }
    UNLOCK();
}

static void GL_APIENTRY c_glTexImage2D(GLenum t, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border,
                                       GLenum format, GLenum type, const void *px)
{
    size_t n = 0;
    void *packed = px ? pack_pixels(px, w, h, format, type, &n) : NULL;
    LOCK();
    uint32_t hdr[9] = {t, (uint32_t)level, (uint32_t)internal, (uint32_t)w, (uint32_t)h, (uint32_t)border,
                       format, type, px != NULL};
    enc_data(OP_TEX_IMAGE, hdr, 9, packed, n);
    UNLOCK();
    if (packed && packed != px)
        free(packed);
}

static void GL_APIENTRY c_glTexSubImage2D(GLenum t, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                          GLenum format, GLenum type, const void *px)
{
    size_t n = 0;
    void *packed = pack_pixels(px, w, h, format, type, &n);
    LOCK();
    uint32_t hdr[8] = {t, (uint32_t)level, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, format, type};
    enc_data(OP_TEX_SUB_IMAGE, hdr, 8, packed, n);
    UNLOCK();
    if (packed != px)
        free(packed);
}

static void GL_APIENTRY c_glCompressedTexImage2D(GLenum t, GLint level, GLenum internal, GLsizei w, GLsizei h,
                                                 GLint border, GLsizei size, const void *data)
{
    LOCK();
    uint32_t hdr[6] = {t, (uint32_t)level, internal, (uint32_t)w, (uint32_t)h, (uint32_t)border};
    enc_data(OP_COMPRESSED_TEX_IMAGE, hdr, 6, data, (size_t)size);
    UNLOCK();
}

static void GL_APIENTRY c_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *px)
{
    LOCK();
    size_t n = pack_size(w, h, format, type);
    uint32_t hdr[7] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, format, type, (uint32_t)n};
    enc_data(OP_READ_PIXELS, hdr, 7, NULL, 0);
    reply(px, (uint32_t)n);
    UNLOCK();
}

static void attr_ptr(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p, int integer)
{
    LOCK();
    if (i < MAX_ATTR) {
        g_attr[i].ptr = g_array_buffer ? NULL : p;
        g_attr[i].size = size;
        g_attr[i].type = type;
        g_attr[i].norm = norm;
        g_attr[i].stride = stride;
    }
    if (g_array_buffer || i >= MAX_ATTR) {
        if (integer)
            c_glVertexAttribIPointer_buf(i, size, type, stride, p);
        else
            c_glVertexAttribPointer_buf(i, size, type, norm, stride, p);
    }
    UNLOCK();
}
static void GL_APIENTRY c_glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void *p)
{
    attr_ptr(i, s, t, n, st, p, 0);
}
static void GL_APIENTRY c_glVertexAttribIPointer(GLuint i, GLint s, GLenum t, GLsizei st, const void *p)
{
    attr_ptr(i, s, t, 0, st, p, 1);
}

static void GL_APIENTRY c_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    LOCK();
    int any = 0;
    for (int i = 0; i < MAX_ATTR; i++)
        any |= g_attr[i].ptr != NULL;
    if (!any) {
        c_glDrawArrays_plain(mode, first, count);
        UNLOCK();
        return;
    }
    /* Client-memory vertex arrays: send the vertices with the draw. */
    size_t total = 16;
    for (int i = 0; i < MAX_ATTR; i++)
        if (g_attr[i].ptr) {
            size_t stride = g_attr[i].stride ? (size_t)g_attr[i].stride
                                             : (size_t)g_attr[i].size * type_bytes(g_attr[i].type);
            total += 24 + (((size_t)(first + count) * stride + 3) & ~(size_t)3);
        }
    uint8_t *msg = malloc(total), *p = msg;
    uint32_t *w = (uint32_t *)p;
    w[0] = mode;
    w[1] = (uint32_t)first;
    w[2] = (uint32_t)count;
    w[3] = 0;
    p += 16;
    for (int i = 0; i < MAX_ATTR; i++)
        if (g_attr[i].ptr) {
            size_t stride = g_attr[i].stride ? (size_t)g_attr[i].stride
                                             : (size_t)g_attr[i].size * type_bytes(g_attr[i].type);
            size_t n = (size_t)(first + count) * stride;
            uint32_t *a = (uint32_t *)p;
            a[0] = (uint32_t)i;
            a[1] = (uint32_t)g_attr[i].size;
            a[2] = g_attr[i].type;
            a[3] = g_attr[i].norm;
            a[4] = (uint32_t)stride;
            a[5] = (uint32_t)n;
            memcpy(p + 24, g_attr[i].ptr, n);
            p += 24 + ((n + 3) & ~(size_t)3);
            w[3]++;
        }
    enc_data(OP_DRAW_ARRAYS_CLIENT, NULL, 0, msg, (size_t)(p - msg));
    free(msg);
    UNLOCK();
}

/* ---- SDL --------------------------------------------------------------- */

typedef struct SDL_Window SDL_Window;
static void *g_sdl;
static int g_win_w, g_win_h, g_remote;
static char g_err[256];
static uint32_t g_attrs[32][2];
static int g_nattrs;
static struct SDL_Window { int dummy; } g_fake_window;

static void *real(const char *name)
{
    if (!g_sdl) {
        const char *path = getenv("DCGL_REAL_SDL");
        g_sdl = dlopen(path && *path ? path : "/usr/lib32/libSDL2-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (!g_sdl) {
            fprintf(stderr, "[dcgl] client: real SDL not found: %s\n", dlerror());
            abort();
        }
    }
    void *f = dlsym(g_sdl, name);
    if (!f) {
        fprintf(stderr, "[dcgl] client: SDL lacks %s\n", name);
        abort();
    }
    return f;
}

#define FWD(ret, name, params, args)                          \
    EXPORT ret name params                                    \
    {                                                         \
        static ret(*fn) params;                               \
        if (!fn)                                              \
            fn = (ret(*) params)real(#name);                  \
        return fn args;                                       \
    }
#define FWDV(name, params, args)                              \
    EXPORT void name params                                   \
    {                                                         \
        static void(*fn) params;                              \
        if (!fn)                                              \
            fn = (void(*) params)real(#name);                 \
        fn args;                                              \
    }

FWD(int, SDL_Init, (uint32_t f), (f))
FWD(int, SDL_InitSubSystem, (uint32_t f), (f))
FWDV(SDL_QuitSubSystem, (uint32_t f), (f))
FWD(const char *, SDL_GetCurrentVideoDriver, (void), ())
FWD(int, SDL_ShowCursor, (int t), (t))
FWD(int, SDL_PollEvent, (void *e), (e))
FWD(int, SDL_NumJoysticks, (void), ())
FWD(int, SDL_IsGameController, (int i), (i))
FWD(void *, SDL_GameControllerOpen, (int i), (i))
FWD(uint8_t, SDL_GameControllerGetButton, (void *c, int b), (c, b))
FWD(int16_t, SDL_GameControllerGetAxis, (void *c, int a), (c, a))
FWD(int, SDL_GameControllerAddMappingsFromRW, (void *rw, int f), (rw, f))
FWD(const char *, SDL_GameControllerName, (void *c), (c))
FWD(char *, SDL_GameControllerMapping, (void *c), (c))
FWDV(SDL_free, (void *p), (p))
FWD(void *, SDL_RWFromFile, (const char *f, const char *m), (f, m))
FWD(const uint8_t *, SDL_GetKeyboardState, (int *n), (n))
FWD(void *, SDL_GameControllerGetJoystick, (void *c), (c))
FWD(int, SDL_JoystickNumButtons, (void *j), (j))
FWD(uint8_t, SDL_JoystickGetButton, (void *j, int b), (j, b))
/* hle_audio.c dlopens libSDL2-2.0.so.0 too and gets this library. */
FWD(uint32_t, SDL_OpenAudioDevice, (const char *d, int c, const void *want, void *have, int ch), (d, c, want, have, ch))
FWDV(SDL_PauseAudioDevice, (uint32_t d, int p), (d, p))
FWD(int, SDL_QueueAudio, (uint32_t d, const void *b, uint32_t n), (d, b, n))
FWD(uint32_t, SDL_GetQueuedAudioSize, (uint32_t d), (d))
FWDV(SDL_CloseAudioDevice, (uint32_t d), (d))
FWD(const char *, SDL_GetCurrentAudioDriver, (void), ())

EXPORT const char *SDL_GetError(void)
{
    if (g_err[0])
        return g_err;
    static const char *(*fn)(void);
    if (!fn)
        fn = (const char *(*)(void))real("SDL_GetError");
    return fn();
}

EXPORT int SDL_GL_SetAttribute(int attr, int value)
{
    LOCK();
    for (int i = 0; i < g_nattrs; i++)
        if (g_attrs[i][0] == (uint32_t)attr) {
            g_attrs[i][1] = (uint32_t)value;
            UNLOCK();
            return 0;
        }
    if (g_nattrs < 32) {
        g_attrs[g_nattrs][0] = (uint32_t)attr;
        g_attrs[g_nattrs][1] = (uint32_t)value;
        g_nattrs++;
    }
    UNLOCK();
    return 0;
}

static char g_self_dir[512];

static int start_server(void)
{
    if (g_fd >= 0)
        return g_dead ? -1 : 0;
    Dl_info di;
    if (dladdr((void *)start_server, &di) && di.dli_fname) {
        snprintf(g_self_dir, sizeof(g_self_dir), "%s", di.dli_fname);
        char *slash = strrchr(g_self_dir, '/');
        if (slash)
            *slash = 0;
    }
    char server[600];
    const char *env = getenv("DCGL_SERVER");
    snprintf(server, sizeof(server), "%s", env && *env ? env : "");
    if (!server[0])
        snprintf(server, sizeof(server), "%s/dcgl-server", g_self_dir[0] ? g_self_dir : ".");
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv)) {
        snprintf(g_err, sizeof(g_err), "dcgl: socketpair: %s", strerror(errno));
        return -1;
    }
    int sz = 4 << 20;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    pid_t pid = fork();
    if (pid == 0) {
        dup2(sv[1], 3);
        char *argv[] = {server, "3", NULL};
        execv(server, argv);
        _exit(127);
    }
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        snprintf(g_err, sizeof(g_err), "dcgl: fork: %s", strerror(errno));
        return -1;
    }
    g_fd = sv[0];
    g_buf = malloc(BUF_BYTES);
    fprintf(stderr, "[dcgl] client: started %s (pid %d)\n", server, (int)pid);
    uint32_t v = DCGL_VERSION;
    if (call_u32(OP_HELLO, &v, 1) != DCGL_VERSION) {
        snprintf(g_err, sizeof(g_err), "dcgl: server %s did not answer", server);
        g_dead = 1;
        return -1;
    }
    return 0;
}

EXPORT SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, uint32_t flags)
{
    if (!(flags & 0x2) || getenv("DCGL_OFF")) { /* SDL_WINDOW_OPENGL */
        static SDL_Window *(*fn)(const char *, int, int, int, int, uint32_t);
        if (!fn)
            fn = (SDL_Window * (*)(const char *, int, int, int, int, uint32_t)) real("SDL_CreateWindow");
        return fn(title, x, y, w, h, flags);
    }
    LOCK();
    g_err[0] = 0;
    if (start_server()) {
        UNLOCK();
        return NULL;
    }
    for (int i = 0; i < g_nattrs; i++)
        enc_data(OP_ATTR, g_attrs[i], 2, NULL, 0);
    uint32_t wf[3] = {(uint32_t)w, (uint32_t)h, flags};
    enc_data(OP_WINDOW, wf, 3, NULL, 0);
    struct { int32_t ok, w, h; char err[200]; } r;
    memset(&r, 0, sizeof(r));
    reply(&r, sizeof(r) - 1);
    if (!r.ok) {
        snprintf(g_err, sizeof(g_err), "dcgl server: %s", r.err);
        UNLOCK();
        return NULL;
    }
    g_win_w = r.w;
    g_win_h = r.h;
    g_remote = 1;
    fprintf(stderr, "[dcgl] client: remote window %dx%d\n", r.w, r.h);
    UNLOCK();
    return &g_fake_window;
}

EXPORT void *SDL_GL_CreateContext(SDL_Window *w)
{
    if (w != &g_fake_window) {
        static void *(*fn)(SDL_Window *);
        if (!fn)
            fn = (void *(*)(SDL_Window *))real("SDL_GL_CreateContext");
        return fn(w);
    }
    return (void *)&g_fake_window; /* the server made the context with the window */
}

EXPORT int SDL_GL_MakeCurrent(SDL_Window *w, void *ctx)
{
    if (g_remote)
        return 0;
    static int (*fn)(SDL_Window *, void *);
    if (!fn)
        fn = (int (*)(SDL_Window *, void *))real("SDL_GL_MakeCurrent");
    return fn(w, ctx);
}

EXPORT int SDL_GL_SetSwapInterval(int interval)
{
    if (!g_remote) {
        static int (*fn)(int);
        if (!fn)
            fn = (int (*)(int))real("SDL_GL_SetSwapInterval");
        return fn(interval);
    }
    LOCK();
    uint32_t v = (uint32_t)interval;
    int r = (int)call_u32(OP_SWAP_INTERVAL, &v, 1);
    UNLOCK();
    return r;
}

EXPORT void SDL_GL_SwapWindow(SDL_Window *w)
{
    if (w != &g_fake_window) {
        static void (*fn)(SDL_Window *);
        if (!fn)
            fn = (void (*)(SDL_Window *))real("SDL_GL_SwapWindow");
        fn(w);
        return;
    }
    LOCK();
    /* One frame in flight: wait for the previous swap before queueing this one. */
    flush_buf();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    drain_swaps();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_st_wait += (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (++g_st_frames == 600) {
        if (getenv("DCGL_STATS"))
            fprintf(stderr, "[dcgl] client: per frame %.0f KB sent, %.1f round trips, %.1f ms waiting for the server\n",
                    (double)g_st_bytes / 600 / 1024, (double)g_st_sync / 600, g_st_wait * 1000 / 600);
        g_st_frames = g_st_bytes = g_st_sync = 0;
        g_st_wait = 0;
    }
    enc_data(OP_SWAP, NULL, 0, NULL, 0);
    flush_buf();
    g_swaps_pending++;
    UNLOCK();
}

EXPORT void SDL_GL_GetDrawableSize(SDL_Window *w, int *ww, int *hh)
{
    if (w != &g_fake_window) {
        static void (*fn)(SDL_Window *, int *, int *);
        if (!fn)
            fn = (void (*)(SDL_Window *, int *, int *))real("SDL_GL_GetDrawableSize");
        fn(w, ww, hh);
        return;
    }
    if (ww)
        *ww = g_win_w;
    if (hh)
        *hh = g_win_h;
}

EXPORT void *SDL_GL_GetProcAddress(const char *name)
{
    if (!g_remote) {
        static void *(*fn)(const char *);
        if (!fn)
            fn = (void *(*)(const char *))real("SDL_GL_GetProcAddress");
        return fn(name);
    }
    static const struct { const char *name; void *fn; } hand[] = {
        {"glGetError", (void *)c_glGetError},
        {"glFinish", (void *)c_glFinish},
        {"glGetString", (void *)c_glGetString},
        {"glGetIntegerv", (void *)c_glGetIntegerv},
        {"glGetTexParameteriv", (void *)c_glGetTexParameteriv},
        {"glGetShaderiv", (void *)c_glGetShaderiv},
        {"glGetProgramiv", (void *)c_glGetProgramiv},
        {"glGetShaderInfoLog", (void *)c_glGetShaderInfoLog},
        {"glGetProgramInfoLog", (void *)c_glGetProgramInfoLog},
        {"glGetProgramBinary", (void *)c_glGetProgramBinary},
        {"glProgramBinary", (void *)c_glProgramBinary},
        {"glCreateShader", (void *)c_glCreateShader},
        {"glCreateProgram", (void *)c_glCreateProgram},
        {"glCheckFramebufferStatus", (void *)c_glCheckFramebufferStatus},
        {"glGenBuffers", (void *)c_glGenBuffers},
        {"glGenTextures", (void *)c_glGenTextures},
        {"glGenFramebuffers", (void *)c_glGenFramebuffers},
        {"glGenRenderbuffers", (void *)c_glGenRenderbuffers},
        {"glDeleteBuffers", (void *)c_glDeleteBuffers},
        {"glDeleteTextures", (void *)c_glDeleteTextures},
        {"glDeleteFramebuffers", (void *)c_glDeleteFramebuffers},
        {"glDeleteRenderbuffers", (void *)c_glDeleteRenderbuffers},
        {"glBindBuffer", (void *)c_glBindBuffer_track},
        {"glShaderSource", (void *)c_glShaderSource},
        {"glBindAttribLocation", (void *)c_glBindAttribLocation},
        {"glGetUniformLocation", (void *)c_glGetUniformLocation},
        {"glLinkProgram", (void *)c_glLinkProgram_hook},
        {"glDeleteProgram", (void *)c_glDeleteProgram_hook},
        {"glBufferData", (void *)c_glBufferData},
        {"glBufferSubData", (void *)c_glBufferSubData},
        {"glMapBufferRange", (void *)c_glMapBufferRange},
        {"glUnmapBuffer", (void *)c_glUnmapBuffer},
        {"glPixelStorei", (void *)c_glPixelStorei},
        {"glTexImage2D", (void *)c_glTexImage2D},
        {"glTexSubImage2D", (void *)c_glTexSubImage2D},
        {"glCompressedTexImage2D", (void *)c_glCompressedTexImage2D},
        {"glReadPixels", (void *)c_glReadPixels},
        {"glVertexAttribPointer", (void *)c_glVertexAttribPointer},
        {"glVertexAttribIPointer", (void *)c_glVertexAttribIPointer},
        {"glDrawArrays", (void *)c_glDrawArrays},
    };
    for (size_t i = 0; i < sizeof(hand) / sizeof(hand[0]); i++)
        if (!strcmp(hand[i].name, name))
            return hand[i].fn;
    for (size_t i = 0; i < sizeof(k_scalar) / sizeof(k_scalar[0]); i++)
        if (!strcmp(k_scalar[i].name, name))
            return k_scalar[i].fn;
    fprintf(stderr, "[dcgl] client: no bridge for %s\n", name);
    return NULL;
}
