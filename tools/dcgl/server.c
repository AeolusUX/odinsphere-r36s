/* SPDX-License-Identifier: GPL-3.0-or-later
 * dcgl server: a 64-bit process that owns the window and an OpenGL ES 3.x
 * context through the firmware's 64-bit SDL, and runs the GL calls that
 * 32-bit dcrt streams to it over a socket (see client.c). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dcgl_proto.h"
#include "dcgl_ops_gen.h"

static int g_fd;
static double g_idle, g_swap, g_op_t[0x200];
static unsigned g_op_n[0x200];
static int g_prof;
static double now(void);

/* ---- SDL --------------------------------------------------------------- */

static void *g_sdl;
static int (*sdl_Init)(uint32_t);
static int (*sdl_SetHint)(const char *, const char *);
static int (*sdl_GL_SetAttribute)(int, int);
static void *(*sdl_CreateWindow)(const char *, int, int, int, int, uint32_t);
static void *(*sdl_GL_CreateContext)(void *);
static int (*sdl_GL_MakeCurrent)(void *, void *);
static void *(*sdl_GL_GetProcAddress)(const char *);
static int (*sdl_GL_SetSwapInterval)(int);
static void (*sdl_GL_SwapWindow)(void *);
static void (*sdl_GL_GetDrawableSize)(void *, int *, int *);
static const char *(*sdl_GetError)(void);
static void (*sdl_PumpEvents)(void);
static int (*sdl_ShowCursor)(int);
static const char *(*sdl_GetCurrentVideoDriver)(void);
static void *g_window, *g_ctx, *g_gles;

static int load_sdl(void)
{
    const char *path = getenv("DCGL_SDL64");
    const char *names[] = {path && *path ? path : "/usr/lib/libSDL2-2.0.so.0", "libSDL2-2.0.so.0", NULL};
    for (int i = 0; names[i] && !g_sdl; i++)
        g_sdl = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
    if (!g_sdl) {
        fprintf(stderr, "[dcgl] server: 64-bit SDL not found: %s\n", dlerror());
        return -1;
    }
#define L(var, name)                                                   \
    if (!(*(void **)&var = dlsym(g_sdl, name))) {                      \
        fprintf(stderr, "[dcgl] server: SDL lacks %s\n", name);        \
        return -1;                                                     \
    }
    L(sdl_Init, "SDL_Init")
    L(sdl_SetHint, "SDL_SetHint")
    L(sdl_GL_SetAttribute, "SDL_GL_SetAttribute")
    L(sdl_CreateWindow, "SDL_CreateWindow")
    L(sdl_GL_CreateContext, "SDL_GL_CreateContext")
    L(sdl_GL_MakeCurrent, "SDL_GL_MakeCurrent")
    L(sdl_GL_GetProcAddress, "SDL_GL_GetProcAddress")
    L(sdl_GL_SetSwapInterval, "SDL_GL_SetSwapInterval")
    L(sdl_GL_SwapWindow, "SDL_GL_SwapWindow")
    L(sdl_GL_GetDrawableSize, "SDL_GL_GetDrawableSize")
    L(sdl_GetError, "SDL_GetError")
    L(sdl_PumpEvents, "SDL_PumpEvents")
    L(sdl_ShowCursor, "SDL_ShowCursor")
    L(sdl_GetCurrentVideoDriver, "SDL_GetCurrentVideoDriver")
#undef L
    return 0;
}

static void *gl_proc(const char *name)
{
    void *f = sdl_GL_GetProcAddress ? sdl_GL_GetProcAddress(name) : NULL;
    if (!f && g_gles)
        f = dlsym(g_gles, name);
    if (!f) {
        fprintf(stderr, "[dcgl] server: GL lacks %s\n", name);
        exit(3);
    }
    return f;
}

/* ---- I/O --------------------------------------------------------------- */

static uint8_t g_in[1 << 20];
static size_t g_in_pos, g_in_len;

static void rd(void *p, size_t n)
{
    uint8_t *b = p;
    while (n) {
        if (g_in_pos == g_in_len) {
            if (n >= sizeof(g_in)) { /* large payload: straight into place */
                ssize_t r = read(g_fd, b, n);
                if (r < 0 && errno == EINTR)
                    continue;
                if (r <= 0)
                    exit(0);
                b += r;
                n -= (size_t)r;
                continue;
            }
            double t0 = now();
            ssize_t r = read(g_fd, g_in, sizeof(g_in));
            g_idle += now() - t0;
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                exit(0); /* dcrt went away */
            g_in_pos = 0;
            g_in_len = (size_t)r;
        }
        size_t k = g_in_len - g_in_pos < n ? g_in_len - g_in_pos : n;
        memcpy(b, g_in + g_in_pos, k);
        g_in_pos += k;
        b += k;
        n -= k;
    }
}

static void wr(const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        ssize_t r = write(g_fd, b, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            exit(0);
        b += r;
        n -= (size_t)r;
    }
}

static void reply(const void *p, uint32_t n)
{
    wr(&n, 4);
    if (n)
        wr(p, n);
}
static void reply_u32(uint32_t v) { reply(&v, 4); }

static inline float f32(uint32_t w)
{
    float f;
    memcpy(&f, &w, 4);
    return f;
}

#include "dcgl_server_gen.c"

/* ---- GL entry points used by hand-written ops --------------------------- */

#define GLF(ret, name, args) static ret (*name) args;
GLF(unsigned, glGetError, (void))
GLF(void, glFinish, (void))
GLF(const char *, glGetString, (unsigned))
GLF(void, glGetIntegerv, (unsigned, int *))
GLF(void, glGetTexParameteriv, (unsigned, unsigned, int *))
GLF(void, glGetShaderiv, (unsigned, unsigned, int *))
GLF(void, glGetProgramiv, (unsigned, unsigned, int *))
GLF(void, glGetShaderInfoLog, (unsigned, int, int *, char *))
GLF(void, glGetProgramInfoLog, (unsigned, int, int *, char *))
GLF(void, glGetProgramBinary, (unsigned, int, int *, unsigned *, void *))
GLF(void, glProgramBinary, (unsigned, unsigned, const void *, int))
GLF(unsigned, glCreateShader, (unsigned))
GLF(unsigned, glCreateProgram, (void))
GLF(unsigned, glCheckFramebufferStatus, (unsigned))
GLF(void, glGenBuffers, (int, unsigned *))
GLF(void, glGenTextures, (int, unsigned *))
GLF(void, glGenFramebuffers, (int, unsigned *))
GLF(void, glGenRenderbuffers, (int, unsigned *))
GLF(void, glDeleteBuffers, (int, const unsigned *))
GLF(void, glDeleteTextures, (int, const unsigned *))
GLF(void, glDeleteFramebuffers, (int, const unsigned *))
GLF(void, glDeleteRenderbuffers, (int, const unsigned *))
GLF(void, glShaderSource, (unsigned, int, const char *const *, const int *))
GLF(void, glBindAttribLocation, (unsigned, unsigned, const char *))
GLF(int, glGetUniformLocation, (unsigned, const char *))
GLF(void, glBufferData, (unsigned, intptr_t, const void *, unsigned))
GLF(void, glBufferSubData, (unsigned, intptr_t, intptr_t, const void *))
GLF(void *, glMapBufferRange, (unsigned, intptr_t, intptr_t, unsigned))
GLF(unsigned char, glUnmapBuffer, (unsigned))
GLF(void, glTexImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *))
GLF(void, glTexSubImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *))
GLF(void, glCompressedTexImage2D, (unsigned, int, unsigned, int, int, int, int, const void *))
GLF(void, glReadPixels, (int, int, int, int, unsigned, unsigned, void *))
GLF(void, glPixelStorei, (unsigned, int))
GLF(void, glBindBuffer, (unsigned, unsigned))
GLF(void, glVertexAttribPointer, (unsigned, int, unsigned, unsigned char, int, const void *))
GLF(void, glDrawArrays, (unsigned, int, int))
#undef GLF

static void load_gl(void)
{
#define G(name) *(void **)&name = gl_proc(#name);
    G(glGetError) G(glFinish) G(glGetString) G(glGetIntegerv) G(glGetTexParameteriv) G(glGetShaderiv)
    G(glGetProgramiv) G(glGetShaderInfoLog) G(glGetProgramInfoLog) G(glGetProgramBinary) G(glProgramBinary)
    G(glCreateShader) G(glCreateProgram) G(glCheckFramebufferStatus) G(glGenBuffers) G(glGenTextures)
    G(glGenFramebuffers) G(glGenRenderbuffers) G(glDeleteBuffers) G(glDeleteTextures) G(glDeleteFramebuffers)
    G(glDeleteRenderbuffers) G(glShaderSource) G(glBindAttribLocation) G(glGetUniformLocation) G(glBufferData)
    G(glBufferSubData) G(glMapBufferRange) G(glUnmapBuffer) G(glTexImage2D) G(glTexSubImage2D)
    G(glCompressedTexImage2D) G(glReadPixels) G(glPixelStorei) G(glBindBuffer) G(glVertexAttribPointer)
    G(glDrawArrays)
#undef G
}

#include "vbuf.inc"

/* ---- window ------------------------------------------------------------- */

static int g_attrs[32][2], g_nattrs;

static void make_window(const uint32_t *w)
{
    struct { int32_t ok, w, h; char err[200]; } r;
    memset(&r, 0, sizeof(r));
    if (!g_sdl && load_sdl()) {
        snprintf(r.err, sizeof(r.err), "64-bit SDL not found");
        reply(&r, sizeof(r));
        return;
    }
    sdl_SetHint("SDL_NO_SIGNAL_HANDLERS", "1");
    if (sdl_Init(0x20)) { /* SDL_INIT_VIDEO */
        snprintf(r.err, sizeof(r.err), "SDL_Init: %s", sdl_GetError());
        reply(&r, sizeof(r));
        return;
    }
    for (int i = 0; i < g_nattrs; i++)
        sdl_GL_SetAttribute(g_attrs[i][0], g_attrs[i][1]);
    g_window = sdl_CreateWindow("Dragon's Crown", 0x1FFF0000, 0x1FFF0000, (int)w[0], (int)w[1], w[2]);
    if (g_window)
        g_ctx = sdl_GL_CreateContext(g_window);
    if (!g_window || !g_ctx || sdl_GL_MakeCurrent(g_window, g_ctx)) {
        snprintf(r.err, sizeof(r.err), "%s", sdl_GetError());
        fprintf(stderr, "[dcgl] server: window/context failed: %s\n", r.err);
        reply(&r, sizeof(r));
        return;
    }
    sdl_ShowCursor(0);
    g_gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
    load_gl();
    glPixelStorei(0x0CF5, 1); /* the client sends tightly packed pixels */
    int dw = 0, dh = 0;
    sdl_GL_GetDrawableSize(g_window, &dw, &dh);
    fprintf(stderr, "[dcgl] server: %s window %dx%d, %s, %s\n", sdl_GetCurrentVideoDriver(), dw, dh,
            glGetString(0x1F02), glGetString(0x1F01));
    r.ok = 1;
    r.w = dw;
    r.h = dh;
    reply(&r, sizeof(r));
}

/* ---- dispatch ----------------------------------------------------------- */

static uint8_t *g_msg;
static size_t g_msg_cap;

static int integerv_count(unsigned pname)
{
    int n = 0;
    switch (pname) {
    case 0x0BA2: case 0x0C10: case 0x0C23: return 4;
    case 0x0D3A: case 0x0B70: case 0x846D: case 0x846E: return 2;
    case 0x87FF: glGetIntegerv(0x87FE, &n); return n;
    case 0x86A3: glGetIntegerv(0x86A2, &n); return n;
    default: return 1;
    }
}

static unsigned g_scratch[16];
static unsigned g_frames;
static double g_t0;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void handle(uint32_t op, uint8_t *p, uint32_t n)
{
    uint32_t *w = (uint32_t *)p;
    if (op == OP_glBindBuffer) {
        vb_bind(w[0], w[1]);
        return;
    }
    if (op == OP_glBindBufferRange) {
        vb_bind_range(w[0], w[1], w[2], (intptr_t)(int32_t)w[3], (intptr_t)(int32_t)w[4]);
        return;
    }
    if (op >= OP_SCALAR_BASE && op < OP_SCALAR_END) {
        dispatch_scalar(op, w);
        return;
    }
    switch (op) {
    case OP_HELLO:
        reply_u32(DCGL_VERSION);
        break;
    case OP_ATTR:
        if (g_nattrs < 32) {
            g_attrs[g_nattrs][0] = (int)w[0];
            g_attrs[g_nattrs][1] = (int)w[1];
            g_nattrs++;
        }
        break;
    case OP_WINDOW:
        make_window(w);
        break;
    case OP_SWAP: {
        double t0 = now();
        sdl_GL_SwapWindow(g_window);
        g_swap += now() - t0;
        sdl_PumpEvents();
        reply_u32(0);
        g_frame_no++;
        if (++g_frames % 600 == 0 && getenv("DCGL_STATS")) {
            double t = now();
            fprintf(stderr, "[dcgl] server: %.1f fps; per frame %.1f ms idle, %.1f ms in swap, %.1f ms running GL\n",
                    600.0 / (t - g_t0), g_idle * 1000 / 600, g_swap * 1000 / 600,
                    ((t - g_t0) - g_idle - g_swap) * 1000 / 600);
            if (g_prof) {
                for (int k = 0; k < 8; k++) {
                    int best = -1;
                    for (int o = 0; o < 0x200; o++)
                        if (g_op_n[o] && (best < 0 || g_op_t[o] > g_op_t[best]))
                            best = o;
                    if (best < 0)
                        break;
                    fprintf(stderr, "[dcgl] server:   op 0x%x: %.2f ms/frame, %.1f calls/frame\n", best,
                            g_op_t[best] * 1000 / 600, g_op_n[best] / 600.0);
                    g_op_n[best] = 0;
                }
                memset(g_op_t, 0, sizeof(g_op_t));
                memset(g_op_n, 0, sizeof(g_op_n));
            }
            g_t0 = t;
            g_idle = g_swap = 0;
        }
        break;
    }
    case OP_SWAP_INTERVAL:
        reply_u32((uint32_t)sdl_GL_SetSwapInterval((int)w[0]));
        break;
    case OP_FINISH:
        glFinish();
        reply_u32(0);
        break;
    case OP_GET_ERROR:
        reply_u32(glGetError());
        break;
    case OP_GET_STRING: {
        const char *s = glGetString(w[0]);
        reply(s ? s : "", s ? (uint32_t)strlen(s) : 0);
        break;
    }
    case OP_GET_INTEGERV: {
        int c = integerv_count(w[0]);
        int v[256] = {0};
        if (c > 256)
            c = 256;
        glGetIntegerv(w[0], v);
        reply(v, (uint32_t)c * 4);
        break;
    }
    case OP_GET_TEX_PARAMETERIV: {
        int v = 0;
        glGetTexParameteriv(w[0], w[1], &v);
        reply_u32((uint32_t)v);
        break;
    }
    case OP_GET_SHADERIV: {
        int v = 0;
        glGetShaderiv(w[0], w[1], &v);
        reply_u32((uint32_t)v);
        break;
    }
    case OP_GET_PROGRAMIV: {
        int v = 0;
        glGetProgramiv(w[0], w[1], &v);
        reply_u32((uint32_t)v);
        break;
    }
    case OP_GET_SHADER_LOG:
    case OP_GET_PROGRAM_LOG: {
        int size = (int)w[1] > 0 ? (int)w[1] : 1, len = 0;
        char *log = calloc(1, (size_t)size);
        (op == OP_GET_SHADER_LOG ? glGetShaderInfoLog : glGetProgramInfoLog)(w[0], size, &len, log);
        reply(log, (uint32_t)len);
        free(log);
        break;
    }
    case OP_GET_PROGRAM_BINARY: {
        int size = (int)w[1] > 0 ? (int)w[1] : 0, len = 0;
        uint8_t *b = malloc((size_t)size + 4);
        unsigned fmt = 0;
        if (size)
            glGetProgramBinary(w[0], size, &len, &fmt, b + 4);
        if (len < 0 || len > size)
            len = 0;
        memcpy(b, &fmt, 4);
        reply(b, (uint32_t)len + 4);
        free(b);
        break;
    }
    case OP_PROGRAM_BINARY:
        glProgramBinary(w[0], w[1], p + 8, (int)(n - 8));
        break;
    case OP_CREATE_SHADER:
        reply_u32(glCreateShader(w[0]));
        break;
    case OP_CREATE_PROGRAM:
        reply_u32(glCreateProgram());
        break;
    case OP_CHECK_FB_STATUS:
        reply_u32(glCheckFramebufferStatus(w[0]));
        break;
    case OP_GEN: {
        int cnt = (int)w[1];
        unsigned *names = calloc((size_t)(cnt > 0 ? cnt : 1), 4);
        switch (w[0]) {
        case GEN_BUFFERS: vb_gen(cnt, names); break;
        case GEN_TEXTURES: glGenTextures(cnt, names); break;
        case GEN_FRAMEBUFFERS: glGenFramebuffers(cnt, names); break;
        default: glGenRenderbuffers(cnt, names); break;
        }
        reply(names, (uint32_t)cnt * 4);
        free(names);
        break;
    }
    case OP_DELETE: {
        int cnt = (int)((n - 4) / 4);
        const unsigned *names = (const unsigned *)(p + 4);
        switch (w[0]) {
        case GEN_BUFFERS: vb_delete(cnt, names); break;
        case GEN_TEXTURES: glDeleteTextures(cnt, names); break;
        case GEN_FRAMEBUFFERS: glDeleteFramebuffers(cnt, names); break;
        default: glDeleteRenderbuffers(cnt, names); break;
        }
        break;
    }
    case OP_SHADER_SOURCE: {
        const char *src = (const char *)(p + 4);
        int len = (int)(n - 4);
        glShaderSource(w[0], 1, &src, &len);
        break;
    }
    case OP_BIND_ATTRIB:
        glBindAttribLocation(w[0], w[1], (const char *)(p + 8));
        break;
    case OP_UNIFORM_LOCATION:
        reply_u32((uint32_t)glGetUniformLocation(w[0], (const char *)(p + 4)));
        break;
    case OP_BUFFER_DATA:
        vb_data(w[0], w[1], w[3] ? p + 16 : NULL, w[2]);
        break;
    case OP_BUFFER_SUB_DATA:
        vb_write(w[0], w[1], p + 8, n - 8);
        break;
    case OP_MAP_WRITE:
        vb_write(w[0], w[1], p + 12, n - 12);
        break;
    case OP_TEX_IMAGE:
        glTexImage2D(w[0], (int)w[1], (int)w[2], (int)w[3], (int)w[4], (int)w[5], w[6], w[7],
                     w[8] ? p + 36 : NULL);
        break;
    case OP_TEX_SUB_IMAGE:
        glTexSubImage2D(w[0], (int)w[1], (int)w[2], (int)w[3], (int)w[4], (int)w[5], w[6], w[7], p + 32);
        break;
    case OP_COMPRESSED_TEX_IMAGE:
        glCompressedTexImage2D(w[0], (int)w[1], w[2], (int)w[3], (int)w[4], (int)w[5], (int)(n - 24), p + 24);
        break;
    case OP_READ_PIXELS: {
        uint8_t *px = calloc(1, w[6] ? w[6] : 1);
        glReadPixels((int)w[0], (int)w[1], (int)w[2], (int)w[3], w[4], w[5], px);
        reply(px, w[6]);
        free(px);
        break;
    }
    case OP_DRAW_ARRAYS_CLIENT: {
        int bound = 0;
        glGetIntegerv(0x8894, &bound); /* GL_ARRAY_BUFFER_BINDING */
        uint8_t *a = p + 16;
        for (uint32_t i = 0; i < w[3] && i < 16; i++) {
            uint32_t *h = (uint32_t *)a;
            if (!g_scratch[i])
                glGenBuffers(1, &g_scratch[i]);
            glBindBuffer(0x8892, g_scratch[i]);
            glBufferData(0x8892, (intptr_t)h[5], a + 24, 0x88E0 /* GL_STREAM_DRAW */);
            glVertexAttribPointer(h[0], (int)h[1], h[2], (unsigned char)h[3], (int)h[4], NULL);
            a += 24 + ((h[5] + 3) & ~3u);
        }
        glDrawArrays(w[0], (int)w[1], (int)w[2]);
        glBindBuffer(0x8892, (unsigned)bound);
        break;
    }
    default:
        fprintf(stderr, "[dcgl] server: unknown op 0x%x\n", op);
        exit(4);
    }
}

int main(int argc, char **argv)
{
    g_fd = argc > 1 ? atoi(argv[1]) : 3;
    /* dcrt may have pointed SDL at the 32-bit EGL; that is not ours. */
    unsetenv("SDL_VIDEO_EGL_DRIVER");
    unsetenv("SDL_VIDEO_GL_DRIVER");
    g_t0 = now();
    g_prof = getenv("DCGL_PROFILE") != NULL;
    for (;;) {
        uint32_t h[2];
        rd(h, 8);
        uint32_t padded = (h[1] + 3) & ~3u;
        if (padded > g_msg_cap) {
            g_msg_cap = padded * 2;
            g_msg = realloc(g_msg, g_msg_cap);
        }
        rd(g_msg, padded);
        if (!g_window && h[0] != OP_HELLO && h[0] != OP_ATTR && h[0] != OP_WINDOW) {
            fprintf(stderr, "[dcgl] server: op 0x%x before the window\n", h[0]);
            continue;
        }
        double t0 = g_prof ? now() : 0;
        handle(h[0], g_msg, h[1]);
        if (g_prof && h[0] < 0x200) {
            g_op_t[h[0]] += now() - t0;
            g_op_n[h[0]]++;
        }
    }
}
