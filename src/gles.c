/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gles.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EGL_API(X) \
    X(void *, GetDisplay, (void *)) \
    X(int, GetError, (void)) \
    X(unsigned, Initialize, (void *, int *, int *)) \
    X(unsigned, BindAPI, (unsigned)) \
    X(unsigned, ChooseConfig, (void *, const int *, void **, int, int *)) \
    X(void *, CreatePbufferSurface, (void *, void *, const int *)) \
    X(void *, CreateContext, (void *, void *, void *, const int *)) \
    X(unsigned, MakeCurrent, (void *, void *, void *, void *)) \
    X(unsigned, DestroyContext, (void *, void *)) \
    X(unsigned, DestroySurface, (void *, void *)) \
    X(unsigned, Terminate, (void *))

#define GL_API(X) \
    X(unsigned, CreateShader, (unsigned)) \
    X(void, ShaderSource, (unsigned, int, const char *const *, const int *)) \
    X(void, CompileShader, (unsigned)) \
    X(void, GetShaderiv, (unsigned, unsigned, int *)) \
    X(void, GetShaderInfoLog, (unsigned, int, int *, char *)) \
    X(void, DeleteShader, (unsigned)) \
    X(unsigned, CreateProgram, (void)) \
    X(void, AttachShader, (unsigned, unsigned)) \
    X(void, LinkProgram, (unsigned)) \
    X(void, GetProgramiv, (unsigned, unsigned, int *)) \
    X(void, GetProgramInfoLog, (unsigned, int, int *, char *)) \
    X(void, DeleteProgram, (unsigned)) \
    X(void, UseProgram, (unsigned)) \
    X(int, GetUniformLocation, (unsigned, const char *)) \
    X(void, Uniform1i, (int, int)) \
    X(void, Uniform2fv, (int, int, const float *)) \
    X(void, Uniform4fv, (int, int, const float *)) \
    X(void, GenTextures, (int, unsigned *)) \
    X(void, ActiveTexture, (unsigned)) \
    X(void, BindTexture, (unsigned, unsigned)) \
    X(void, TexParameteri, (unsigned, unsigned, int)) \
    X(void, TexImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *)) \
    X(void, GenFramebuffers, (int, unsigned *)) \
    X(void, BindFramebuffer, (unsigned, unsigned)) \
    X(void, FramebufferTexture2D, (unsigned, unsigned, unsigned, unsigned, int)) \
    X(unsigned, CheckFramebufferStatus, (unsigned)) \
    X(void, GenBuffers, (int, unsigned *)) \
    X(void, BindBuffer, (unsigned, unsigned)) \
    X(void, BufferData, (unsigned, ptrdiff_t, const void *, unsigned)) \
    X(void, EnableVertexAttribArray, (unsigned)) \
    X(void, DisableVertexAttribArray, (unsigned)) \
    X(void, VertexAttribPointer, (unsigned, int, unsigned, uint8_t, int, const void *)) \
    X(void, Viewport, (int, int, int, int)) \
    X(void, Scissor, (int, int, int, int)) \
    X(void, CullFace, (unsigned)) \
    X(void, Enable, (unsigned)) \
    X(void, Disable, (unsigned)) \
    X(void, BlendEquationSeparate, (unsigned, unsigned)) \
    X(void, BlendFuncSeparate, (unsigned, unsigned, unsigned, unsigned)) \
    X(void, DrawElements, (unsigned, int, unsigned, const void *)) \
    X(void, PixelStorei, (unsigned, int)) \
    X(void, ReadPixels, (int, int, int, int, unsigned, unsigned, void *)) \
    X(unsigned, GetError, (void))

static struct {
    void *egl_library, *gles_library;
#define EGL_SLOT(result, name, args) result (*egl##name) args;
#define GL_SLOT(result, name, args) result (*gl##name) args;
    EGL_API(EGL_SLOT)
    GL_API(GL_SLOT)
#undef EGL_SLOT
#undef GL_SLOT
    void *display, *surface, *context;
    int attempted, ready;
    unsigned buffers[2], framebuffer, textures[2], program;
    char vertex_source[GXP_SOURCE_SIZE], fragment_source[GXP_SOURCE_SIZE];
} gpu;

enum {
    GL_RGBA = 0x1908, GL_RGBA8 = 0x8058,
    GL_UNSIGNED_BYTE = 0x1401, GL_UNSIGNED_SHORT = 0x1403, GL_UNSIGNED_INT = 0x1405,
    GL_FRAMEBUFFER = 0x8d40, GL_TEXTURE_2D = 0x0de1, GL_COLOR_ATTACHMENT0 = 0x8ce0,
    GL_FRAMEBUFFER_COMPLETE = 0x8cd5, GL_ARRAY_BUFFER = 0x8892,
    GL_ELEMENT_ARRAY_BUFFER = 0x8893, GL_STREAM_DRAW = 0x88e0,
    GL_PACK_ROW_LENGTH = 0x0d02, GL_UNPACK_ROW_LENGTH = 0x0cf2,
    GL_BLEND = 0x0be2, GL_SCISSOR_TEST = 0x0c11, GL_CULL_FACE = 0x0b44,
    GL_FRONT = 0x0404, GL_BACK = 0x0405,
    GL_FUNC_ADD = 0x8006, GL_FUNC_REVERSE_SUBTRACT = 0x800b
};

void osrt_gles_reset(void)
{
    if (gpu.context)
        gpu.eglDestroyContext(gpu.display, gpu.context);
    if (gpu.surface)
        gpu.eglDestroySurface(gpu.display, gpu.surface);
    if (gpu.display)
        gpu.eglTerminate(gpu.display);
    if (gpu.gles_library)
        dlclose(gpu.gles_library);
    if (gpu.egl_library)
        dlclose(gpu.egl_library);
    memset(&gpu, 0, sizeof(gpu));
}

static int initialize(void)
{
    if (gpu.attempted)
        return gpu.ready;
    const char *step = "load libEGL.so.1";
    unsigned error;
    gpu.egl_library = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!gpu.egl_library)
        goto fail;
    step = "load libGLESv2.so.2";
    gpu.gles_library = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!gpu.gles_library)
        goto fail;
#define EGL_LOAD(result, name, args) \
    gpu.egl##name = (result (*) args)dlsym(gpu.egl_library, "egl" #name); \
    if (!gpu.egl##name) { step = "resolve egl" #name; goto fail; }
#define GL_LOAD(result, name, args) \
    gpu.gl##name = (result (*) args)dlsym(gpu.gles_library, "gl" #name); \
    if (!gpu.gl##name) { step = "resolve gl" #name; goto fail; }
    EGL_API(EGL_LOAD)
    GL_API(GL_LOAD)
#undef EGL_LOAD
#undef GL_LOAD
    /* Use EGL's surfaceless platform when available, then the normal platform
     * selected by the launcher. Never acquire DRM master here. */
    void *(*platform)(unsigned, void *, const intptr_t *) =
        (void *(*)(unsigned, void *, const intptr_t *))
        dlsym(gpu.egl_library, "eglGetPlatformDisplay");
    void *display = platform ? platform(0x31dd, NULL, NULL) : NULL;
    step = "initialize the surfaceless or default EGL display";
    if (!display || !gpu.eglInitialize(display, NULL, NULL)) {
        display = gpu.eglGetDisplay(NULL);
        if (!display || !gpu.eglInitialize(display, NULL, NULL))
            goto fail;
    }
    gpu.display = display;
    step = "bind the OpenGL ES API";
    if (!gpu.eglBindAPI(0x30a0))
        goto fail;
    const int config_attrs[] = {0x3033, 1, 0x3040, 0x40, 0x3038};
    const int context_attrs[] = {0x3098, 3, 0x3038};
    const int surface_attrs[] = {0x3057, 1, 0x3056, 1, 0x3038};
    void *config;
    int configs = 0;
    step = "choose an EGL configuration for GLES 3";
    if (!gpu.eglChooseConfig(display, config_attrs, &config, 1, &configs) || configs != 1)
        goto fail;
    step = "create an EGL pixel buffer";
    gpu.surface = gpu.eglCreatePbufferSurface(display, config, surface_attrs);
    if (!gpu.surface)
        goto fail;
    step = "create a GLES 3 context";
    gpu.context = gpu.eglCreateContext(display, config, NULL, context_attrs);
    if (!gpu.context)
        goto fail;
    step = "activate the GLES 3 context";
    if (!gpu.eglMakeCurrent(display, gpu.surface, gpu.surface, gpu.context))
        goto fail;
    gpu.glGenBuffers(2, gpu.buffers);
    gpu.glGenFramebuffers(1, &gpu.framebuffer);
    gpu.glGenTextures(2, gpu.textures);
    gpu.eglMakeCurrent(display, NULL, NULL, NULL);
    gpu.attempted = 1;
    gpu.ready = 1;
    return 1;
fail:
    error = gpu.eglGetError ? (unsigned)gpu.eglGetError() : 0x3000u;
    if (error != 0x3000u)
        fprintf(stderr, "GXM EGL setup failed at %s (EGL error %#x)\n",
                step, error);
    else
        fprintf(stderr, "GXM EGL setup failed at %s\n", step);
    osrt_gles_reset();
    gpu.attempted = 1;
    return 0;
}

static unsigned compile(unsigned type, const char *source)
{
    unsigned shader = gpu.glCreateShader(type);
    int ok = 0;
    gpu.glShaderSource(shader, 1, &source, NULL);
    gpu.glCompileShader(shader);
    gpu.glGetShaderiv(shader, 0x8b81, &ok);
    if (!ok) {
        char message[512] = {0};
        gpu.glGetShaderInfoLog(shader, sizeof(message), NULL, message);
        fprintf(stderr, "GXM GLSL compilation failed: %s\n", message);
        gpu.glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static int select_program(const OsrtGlesDraw *draw)
{
    if (gpu.program && !strcmp(gpu.vertex_source, draw->vertex_source) &&
        !strcmp(gpu.fragment_source, draw->fragment_source))
        return 1;
    unsigned vertex = compile(0x8b31, draw->vertex_source);
    unsigned fragment = compile(0x8b30, draw->fragment_source);
    unsigned program = 0;
    int linked = 0;
    if (vertex && fragment) {
        program = gpu.glCreateProgram();
        gpu.glAttachShader(program, vertex);
        gpu.glAttachShader(program, fragment);
        gpu.glLinkProgram(program);
        gpu.glGetProgramiv(program, 0x8b82, &linked);
        if (!linked) {
            char message[512] = {0};
            gpu.glGetProgramInfoLog(program, sizeof(message), NULL, message);
            fprintf(stderr, "GXM GLSL linking failed: %s\n", message);
        }
    }
    if (vertex)
        gpu.glDeleteShader(vertex);
    if (fragment)
        gpu.glDeleteShader(fragment);
    if (!linked) {
        if (program)
            gpu.glDeleteProgram(program);
        return 0;
    }
    if (gpu.program)
        gpu.glDeleteProgram(gpu.program);
    gpu.program = program;
    snprintf(gpu.vertex_source, sizeof(gpu.vertex_source), "%s", draw->vertex_source);
    snprintf(gpu.fragment_source, sizeof(gpu.fragment_source), "%s", draw->fragment_source);
    return 1;
}

static void set_blend(const GxpFragmentBlend *blend)
{
    static const unsigned factors[] = {0, 1, 0x306, 0x307, 0x300, 0x301,
                                       0x304, 0x305, 0x302, 0x303};
    if (!blend->enabled) {
        gpu.glDisable(GL_BLEND);
        return;
    }
    gpu.glEnable(GL_BLEND);
    gpu.glBlendEquationSeparate(
        blend->rgb.operation == GXP_BLEND_ADD ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT,
        blend->alpha.operation == GXP_BLEND_ADD ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
    gpu.glBlendFuncSeparate(factors[blend->rgb.source], factors[blend->rgb.destination],
                            factors[blend->alpha.source], factors[blend->alpha.destination]);
}

static void upload_texture(const OsrtGlesTexture *texture)
{
    static const int filters[] = {0x2600, 0x2601};
    static const int wraps[] = {0x2901, 0x8370, 0x812f};
    gpu.glActiveTexture(0x84c0);
    gpu.glBindTexture(GL_TEXTURE_2D, gpu.textures[1]);
    gpu.glTexParameteri(GL_TEXTURE_2D, 0x2801, filters[texture->min_filter]);
    gpu.glTexParameteri(GL_TEXTURE_2D, 0x2800, filters[texture->mag_filter]);
    gpu.glTexParameteri(GL_TEXTURE_2D, 0x2802, wraps[texture->wrap_u]);
    gpu.glTexParameteri(GL_TEXTURE_2D, 0x2803, wraps[texture->wrap_v]);
    gpu.glPixelStorei(GL_UNPACK_ROW_LENGTH, texture->stride);
    gpu.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texture->width, texture->height,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, texture->pixels);
    gpu.glUniform1i(gpu.glGetUniformLocation(gpu.program, "s0"), 0);
}

int osrt_gles_draw(const OsrtGlesDraw *draw, void *pixels, unsigned width,
                   unsigned height, unsigned stride)
{
    const char *renderer = getenv("OSRT_RENDERER");
    if (draw->depth_stencil || (renderer && !strcmp(renderer, "software")))
        return osrt_raster_draw(draw, pixels, width, height, stride);
    if (!initialize() || !gpu.eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context))
        return osrt_raster_draw(draw, pixels, width, height, stride);
    int status = -1;
    if (!select_program(draw))
        goto done;
    gpu.glBindTexture(GL_TEXTURE_2D, gpu.textures[0]);
    gpu.glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
    gpu.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, pixels);
    gpu.glBindFramebuffer(GL_FRAMEBUFFER, gpu.framebuffer);
    gpu.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               gpu.textures[0], 0);
    if (gpu.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        goto done;
    gpu.glViewport(0, 0, width, height);
    gpu.glUseProgram(gpu.program);
    static const float identity_viewport[] = {1, 1, 0, 0};
    gpu.glUniform4fv(gpu.glGetUniformLocation(gpu.program, "osrt_viewport"), 1,
                     draw->use_viewport ? draw->viewport_xy : identity_viewport);
    int uniform = gpu.glGetUniformLocation(gpu.program, "u0");
    if (draw->vertex_floats >= 16)
        gpu.glUniform4fv(uniform, 4, draw->vertex_uniforms);
    else if (draw->fragment_floats == 4)
        gpu.glUniform4fv(uniform, 1, draw->fragment_uniforms);
    if (draw->vertex_floats == 18)
        gpu.glUniform2fv(gpu.glGetUniformLocation(gpu.program, "u1"), 1,
                         draw->vertex_uniforms + 16);
    if (draw->texture.pixels)
        upload_texture(&draw->texture);
    set_blend(&draw->blend);
    if (draw->cull_mode) {
        gpu.glEnable(GL_CULL_FACE);
        gpu.glCullFace(draw->cull_mode == 1 ? GL_FRONT : GL_BACK);
    } else {
        gpu.glDisable(GL_CULL_FACE);
    }
    gpu.glBindBuffer(GL_ARRAY_BUFFER, gpu.buffers[0]);
    gpu.glBufferData(GL_ARRAY_BUFFER, draw->vertex_bytes, draw->vertices, GL_STREAM_DRAW);
    static const unsigned types[] = {0x1401, 0x1400, 0x1403, 0x1402, 0x140b, 0x1406};
    for (unsigned i = 0; i < draw->attribute_count; ++i) {
        const OsrtGlesAttribute *attr = &draw->attributes[i];
        gpu.glEnableVertexAttribArray(i);
        gpu.glVertexAttribPointer(i, attr->components, types[attr->format - 4],
                                  attr->format <= 7, draw->vertex_stride,
                                  (const void *)(uintptr_t)attr->offset);
    }
    gpu.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.buffers[1]);
    gpu.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (ptrdiff_t)draw->index_count * draw->index_size,
                     draw->indices, GL_STREAM_DRAW);
    unsigned index_type = draw->index_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
    if (draw->use_clip) {
        gpu.glEnable(GL_SCISSOR_TEST);
        for (unsigned i = 0; i < draw->clip_count; ++i) {
            const OsrtClipRect *rect = &draw->clips[i];
            gpu.glScissor(rect->left, rect->top, rect->right - rect->left,
                          rect->bottom - rect->top);
            gpu.glDrawElements(draw->primitive, draw->index_count, index_type, NULL);
        }
        gpu.glDisable(GL_SCISSOR_TEST);
    } else {
        gpu.glDrawElements(draw->primitive, draw->index_count, index_type, NULL);
    }
    for (unsigned i = 0; i < draw->attribute_count; ++i)
        gpu.glDisableVertexAttribArray(i);
    unsigned error = gpu.glGetError();
    if (error) {
        fprintf(stderr, "GXM GLES draw failed: %#x\n", error);
        goto done;
    }
    gpu.glPixelStorei(GL_PACK_ROW_LENGTH, stride);
    gpu.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    status = gpu.glGetError() ? -1 : 0;
done:
    gpu.eglMakeCurrent(gpu.display, NULL, NULL, NULL);
    return status;
}
