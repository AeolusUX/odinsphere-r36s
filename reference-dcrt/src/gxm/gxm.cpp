// SPDX-License-Identifier: GPL-3.0-or-later
// GXM on OpenGL ES 3.1. The structure follows Vita3K's SceGxm module and its
// OpenGL renderer (modules/SceGxm/SceGxm.cpp, renderer/src/gl), reduced to a
// synchronous renderer: the game's calls update the context state and every
// sceGxmDraw goes to GL at once, on the game's render thread.
//
// The process is 32-bit, so guest pointers are host pointers. Structures
// the game owns (textures, surfaces) keep their documented 32-bit layout.
#include <chrono>
#include <thread>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <malloc.h>
#include <unordered_set>
#include <set>
#include "gxm.h"

// In hle_audio.c; weak so the desktop renderer test links without it.
extern "C" __attribute__((weak)) void dcrt_audio_summary(char *out, size_t size);
extern "C" __attribute__((weak)) void dcrt_delay_stats(uint32_t *zero, uint32_t *short_us, uint32_t *long_us);

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/usse_program_analyzer.h>
#include <util/align.h>

#include "gl.h"
#include "shader/gxp_glsl.h"
#include "texture.h"

extern "C" {
#include "hle.h"
#include "video.h"
}

using namespace dcgl;

namespace {

// ---- helpers ---------------------------------------------------------------

template <class T>
T *gptr(uint32_t address) {
    return reinterpret_cast<T *>(static_cast<uintptr_t>(address));
}

uint32_t gaddr(const void *p) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
}

bool env_flag(const char *name) {
    const char *v = std::getenv(name);
    return v && *v && *v != '0';
}

bool g_trace = env_flag("DCRT_TRACE_GXM");

#define GXM_LOG(...) std::fprintf(stderr, "[dcrt] gxm: " __VA_ARGS__)
#define GXM_TRACE(...)                                                      \
    do {                                                                    \
        if (g_trace)                                                        \
            GXM_LOG(__VA_ARGS__);                                           \
    } while (0)

// Error codes as the int the game sees.
constexpr int ERR_INVALID_VALUE = static_cast<int>(SCE_GXM_ERROR_INVALID_VALUE);
constexpr int ERR_INVALID_POINTER = static_cast<int>(SCE_GXM_ERROR_INVALID_POINTER);
constexpr int ERR_NOT_WITHIN_SCENE = static_cast<int>(SCE_GXM_ERROR_NOT_WITHIN_SCENE);
constexpr int ERR_WITHIN_SCENE = static_cast<int>(SCE_GXM_ERROR_WITHIN_SCENE);
constexpr int ERR_NULL_PROGRAM = static_cast<int>(SCE_GXM_ERROR_NULL_PROGRAM);

uint16_t half_from_float(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    const uint32_t mant = x & 0x7FFFFF;
    if (((x >> 23) & 0xFF) == 0xFF)
        return static_cast<uint16_t>(sign | 0x7C00 | (mant ? 0x200 : 0));
    if (exp <= 0) {
        if (exp < -10)
            return static_cast<uint16_t>(sign);
        const uint32_t m = (mant | 0x800000) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((m + 0x1000) >> 13));
    }
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00);
    return static_cast<uint16_t>(sign | ((exp << 10) + ((mant + 0x1000) >> 13)));
}

// ---- game-visible structures ----------------------------------------------

// Same size as the Vita's SceGxmColorSurface; the content is Vita3K's.
struct ColorSurface {
    uint32_t flags; // bit 0 disabled, bit 1 downscale, bits 2-3 gamma
    uint32_t width;
    uint32_t height;
    uint32_t strideInPixels;
    uint32_t data;
    uint32_t colorFormat;
    uint32_t surfaceType;
    uint32_t outputRegisterSize;
    SceGxmTexture backgroundTex;
};
static_assert(sizeof(ColorSurface) == 0x30);

// Vita3K's SceGxmDepthStencilSurface (20 bytes, as on the Vita).
struct DepthStencilSurface {
    uint32_t control; // bit 0 enabled, 1 force load, 2 force store, 3-10 stride, 12-31 type/format
    uint32_t depth_data;
    uint32_t stencil_data;
    float background_depth;
    uint32_t stencil_control; // bits 0-7 stencil value, 8 mask, 9 always set

    bool force_load() const { return (control >> 1) & 1; }
    bool force_store() const { return (control >> 2) & 1; }
    uint32_t type_and_format() const { return control >> 12; }
    void set_stride(uint32_t stride) {
        control = (control & ~(0xFFu << 3)) | ((((stride >> 5) - 1) & 0xFF) << 3);
    }
    void set_type(uint32_t type) {
        uint32_t tf = type_and_format() & ~0x11u;
        tf |= ((type >> 12) & 0x11) | 0x100;
        control = (control & 0xFFF) | (tf << 12);
    }
    void set_format(uint32_t format) {
        uint32_t tf = type_and_format() & ~0x7EEEu;
        tf |= (format >> 12) & 0x7EEE;
        control = (control & 0xFFF) | (tf << 12);
    }
    bool disabled() const { return (type_and_format() & 0x7EEE) == 0; }
    uint8_t stencil() const { return stencil_control & 0xFF; }
};
static_assert(sizeof(DepthStencilSurface) == 20);

struct RenderTarget {
    uint32_t width;
    uint32_t height;
};

struct Notification {
    uint32_t address;
    uint32_t value;
};

// ---- programs --------------------------------------------------------------

using UniformSizes = ::UniformBufferSizes;

struct UniformLayout {
    UniformSizes sizes{};
    UniformSizes offsets{}; // in floats, -1 when unused
    uint32_t total = 0; // floats

    void init(const SceGxmProgram &program) {
        shader::usse::get_uniform_buffer_sizes(program, sizes);
        uint32_t last = 0;
        for (size_t i = 0; i < sizes.size(); i++) {
            if (sizes[i]) {
                offsets[i] = last;
                last += align(sizes[i], 4u);
            } else {
                offsets[i] = static_cast<uint32_t>(-1);
            }
        }
        total = last;
    }
};

struct VertexProgram {
    const SceGxmProgram *program = nullptr;
    std::vector<SceGxmVertexAttribute> attributes;
    std::vector<SceGxmVertexStream> streams;
    shader::usse::AttributeInformationMap attribute_infos;
    UniformLayout uniforms;
    gxp::TextureInfo textures_used;
    GLuint shader = 0;
    bool failed = false;
    GLuint batch_shader = 0; // see vertex_shader_batched
    bool batch_failed = false;
    uint32_t batch_vecs = 0, batch_max = 0;
};

struct FragmentProgram {
    const SceGxmProgram *program = nullptr;
    bool has_blend = false;
    SceGxmBlendInfo blend{};
    UniformLayout uniforms;
    gxp::TextureInfo textures_used;
    std::unordered_map<uint64_t, GLuint> shaders; // by colour/texture formats
    int fetch_blend = 0; // blends in the shader, done by GL: 1 two-pass, 2 alpha, 3 additive, 4 subtractive
    int single_unit = -2; // the one texture unit it samples, -1 when not exactly one (-2 not yet known)
    bool mt_failed = false; // no multi-texture version
};

// ---- context ---------------------------------------------------------------

constexpr size_t UNIFORM_BYTES = 64 * 1024;

struct Context {
    alignas(16) uint8_t vertex_uniforms[UNIFORM_BYTES];
    alignas(16) uint8_t fragment_uniforms[UNIFORM_BYTES];
    const void *vertex_default = nullptr;
    const void *fragment_default = nullptr;

    VertexProgram *vertex_program = nullptr;
    FragmentProgram *fragment_program = nullptr;
    const void *stream_data[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    SceGxmTexture textures[SCE_GXM_MAX_TEXTURE_UNITS] = {};

    SceGxmCullMode cull_mode = SCE_GXM_CULL_NONE;
    SceGxmDepthFunc depth_func = SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    SceGxmDepthWriteMode depth_write = SCE_GXM_DEPTH_WRITE_ENABLED;
    SceGxmStencilFunc stencil_func = SCE_GXM_STENCIL_FUNC_ALWAYS;
    SceGxmStencilOp stencil_fail = SCE_GXM_STENCIL_OP_KEEP;
    SceGxmStencilOp depth_fail = SCE_GXM_STENCIL_OP_KEEP;
    SceGxmStencilOp depth_pass = SCE_GXM_STENCIL_OP_KEEP;
    uint8_t stencil_compare_mask = 0xFF;
    uint8_t stencil_write_mask = 0xFF;
    uint8_t stencil_ref = 0;

    SceGxmViewportMode viewport_mode = SCE_GXM_VIEWPORT_ENABLED;
    float viewport_offset[3] = {};
    float viewport_scale[3] = {};
    SceGxmRegionClipMode region_clip_mode = SCE_GXM_REGION_CLIP_NONE;
    uint32_t clip_min[2] = {};
    uint32_t clip_max[2] = {};

    bool in_scene = false;
    bool gl_held = false; // BeginScene took the GL context
    bool has_color = false;
    ColorSurface color{};
    bool has_depth = false;
    DepthStencilSurface depth{};
    struct Surface *target = nullptr;
};

// ---- GL resources ----------------------------------------------------------

bool g_gl_tried, g_gl_ok;
PFNGLINVALIDATEFRAMEBUFFERPROC g_invalidate_framebuffer;
bool g_fb_fetch; // GL_EXT_shader_framebuffer_fetch, or ARM's (g_fb_fetch_arm)
bool g_fb_fetch_arm; // only GL_ARM_shader_framebuffer_fetch: shaders are rewritten
bool g_fb_blend; // no usable fetch: in-shader blends become GL blending (ext_fetch_to_blend)

// Time spent per frame-report period, in ns, shown with DCRT_TRACE_GXM=1.
enum { PROF_DRAW, PROF_TEX_HASH, PROF_TEX_UPLOAD, PROF_SHADER, PROF_END_SCENE, PROF_PRESENT, PROF_TEX_BIND, PROF_GL_DRAW,
    PROF_PROGRAM, PROF_UNIFORMS, PROF_STATE, PROF_ATTRIBS, PROF_BATCH,
    PROF_F_PACK, PROF_F_UPLOAD, PROF_F_SETUP, PROF_F_DRAW, PROF_U_PACK, PROF_U_DRAW, PROF_KEY, PROF_COUNT };
uint64_t g_prof[PROF_COUNT];
// What happened in the current frame, for the perf recorder's hitch lines.
struct FrameEvents {
    uint32_t tex_uploads, tex_etc2, tex_async_queued, tex_async_landed;
    uint32_t glsl_translated, programs_loaded, programs_linked, surface_views;
    double decode_ms, gl_ms, etc2_ms; // texture uploads on the GL thread: CPU decode, glTex*Image, ETC2 cache
};
FrameEvents g_fev;
struct ProfTimer {
    int slot;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit ProfTimer(int s) : slot(s) {}
    ~ProfTimer() {
        g_prof[slot] += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count());
    }
};
// Adds the time since t to a slot and restarts t.
void prof_mark(int slot, std::chrono::steady_clock::time_point &t) {
    const auto now = std::chrono::steady_clock::now();
    g_prof[slot] += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t).count());
    t = now;
}
GLint g_ubo_align = 256;
uint32_t g_frame;
uint32_t g_draws, g_scenes; // since the last stats line
uint32_t g_white_draws; // plain-colour draws in textured batches (white_alias)
uint32_t g_scene_draws; // draws in the current scene

// DCRT_KMSG=1 (debugging): read new kernel log records and report Mali GPU
// job faults ("job status 0x58", "GPU fault") against whatever GL work was
// just waited for. Combined with DCRT_PER_DRAW=finish this names the draw
// that faults; with DCRT_GL_FINISH=1, the scene.
static int g_kmsg_fd = -2;
uint32_t g_kmsg_faults;
static bool kmsg_open() {
    if (g_kmsg_fd == -2) {
        g_kmsg_fd = -1;
        if (env_flag("DCRT_KMSG")) {
            g_kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (g_kmsg_fd < 0)
                std::fprintf(stderr, "[dcrt] gxm: kmsg: cannot open /dev/kmsg (errno %d)\n", errno);
            else {
                lseek(g_kmsg_fd, 0, SEEK_END);
                std::fprintf(stderr, "[dcrt] gxm: kmsg: watching for GPU faults\n");
            }
        }
    }
    return g_kmsg_fd >= 0;
}
// Returns the number of fault records read; logs each with `where`.
uint32_t kmsg_check(const char *where) {
    if (!kmsg_open())
        return 0;
    uint32_t n = 0;
    char rec[2048];
    for (;;) {
        const ssize_t got = read(g_kmsg_fd, rec, sizeof rec - 1);
        if (got < 0) {
            if (errno == EPIPE) continue; // records were overwritten; keep reading
            break; // EAGAIN: nothing new
        }
        rec[got] = 0;
        const char *msg = std::strchr(rec, ';');
        msg = msg ? msg + 1 : rec;
        if (!std::strstr(msg, "job status 0x") && !std::strstr(msg, "GPU fault"))
            continue;
        char *nl = const_cast<char *>(std::strchr(msg, '\n'));
        if (nl) *nl = 0;
        n++;
        g_kmsg_faults++;
        std::fprintf(stderr, "[dcrt] gxm: gpu-fault at %s: %s\n", where, msg);
    }
    return n;
}
extern "C" void gxm_kmsg_check(const char *where) { kmsg_check(where); }
extern "C" void dcrt_perf_summary(const char *why);
// From main.c; absent in the desktop renderer test.
extern "C" __attribute__((weak)) void dc_reinstall_fault_handlers(const char *when);
std::vector<struct Context *> g_contexts;
bool g_readback = env_flag("DCRT_GXM_READBACK");
bool g_rehash = !std::getenv("DCRT_TEX_REHASH") || env_flag("DCRT_TEX_REHASH");

// One buffer object per draw (DCRT_PACK=0: one per piece of data): the
// draw's uniforms, vertex streams and indices are packed into one CPU
// buffer and uploaded with a single glBufferData just before the draw call.
// The Mali-G31 driver spent ~0.2 ms per draw on the 6-9 buffer objects a
// draw used to make.
struct DrawPack {
    std::vector<uint8_t> data;
    GLuint buffer = 0;
    struct UboBind { GLuint binding; GLintptr offset; GLsizeiptr size; };
    std::vector<UboBind> ubo_binds; // made after the upload: ES checks the range against the size
};
DrawPack g_pack;
bool g_pack_on = !std::getenv("DCRT_PACK") || env_flag("DCRT_PACK");

struct Ring {
    GLenum target;
    size_t size;
    GLuint buffer = 0;
    size_t pos = 0;

    Ring(GLenum t, size_t s)
        : target(t)
        , size(s) {}

    GLuint last = 0; // buffer the last push wrote to
    // Pool mode (the default): every push gets its own buffer object, filled
    // once with glBufferData. The Mali driver resolves a draw's buffer
    // contents only when the render pass runs, so writing into a buffer that
    // earlier draws of the same pass use (even at other offsets) broke all
    // but one draw per pass. Buffers come back for reuse after 4 frames.
    std::vector<GLuint> free_list;
    std::vector<GLuint> in_flight[4];

    static int mode() {
        static const int m = [] {
            const char *v = std::getenv("DCRT_RING");
            if (v && !std::strcmp(v, "unsync")) return 0;
            if (v && !std::strcmp(v, "sync")) return 1;
            if (v && !std::strcmp(v, "subdata")) return 2;
            // Match the dcrt launcher on Mali when no override was supplied.
            if (!v) {
                const auto *renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
                if (renderer && std::strstr(renderer, "Mali")) {
                    GXM_LOG("Mali buffer uploads: using unsynchronized rings\n");
                    return 0;
                }
            }
            return 3;
        }();
        return m;
    }

    GLuint take_buffer() {
        GLuint b;
        if (free_list.empty()) {
            glGenBuffers(1, &b);
        } else {
            b = free_list.back();
            free_list.pop_back();
        }
        return b;
    }
    void retire(GLuint b) { in_flight[g_frame % 4].push_back(b); }

    void frame_done(uint32_t frame) {
        auto &slot = in_flight[(frame + 1) % 4];
        free_list.insert(free_list.end(), slot.begin(), slot.end());
        slot.clear();
    }

    // Copies data into a buffer; returns its offset in `last`. Leaves it bound.
    // Each draw writes a fresh range through an unsynchronized map, so the
    // driver never has to copy a buffer the GPU is still reading (with
    // glBufferSubData, Mali shadow-copies the whole buffer on every call).
    // When the buffer is full its storage is orphaned and writing restarts.
    static Ring &pack_ring();
    size_t push(const void *data, size_t bytes, size_t alignment) {
        if (mode() == 3 && g_pack_on) {
            if (!g_pack.buffer)
                g_pack.buffer = pack_ring().take_buffer(); // retired to the same ring
            const size_t at = align(g_pack.data.size(), std::max<size_t>(alignment, 4));
            g_pack.data.resize(at + std::max<size_t>(bytes, 16));
            if (bytes)
                std::memcpy(g_pack.data.data() + at, data, bytes);
            glBindBuffer(target, g_pack.buffer);
            last = g_pack.buffer;
            return at;
        }
        if (mode() == 3) {
            GLuint b;
            if (free_list.empty()) {
                glGenBuffers(1, &b);
            } else {
                b = free_list.back();
                free_list.pop_back();
            }
            glBindBuffer(target, b);
            glBufferData(target, static_cast<GLsizeiptr>(std::max<size_t>(bytes, 16)), nullptr, GL_STREAM_DRAW);
            if (bytes)
                glBufferSubData(target, 0, static_cast<GLsizeiptr>(bytes), data);
            in_flight[g_frame % 4].push_back(b);
            last = b;
            return 0;
        }
        if (!buffer) {
            glGenBuffers(1, &buffer);
            glBindBuffer(target, buffer);
            glBufferData(target, static_cast<GLsizeiptr>(size), nullptr, GL_STREAM_DRAW);
        } else {
            glBindBuffer(target, buffer);
        }
        pos = align(pos, alignment);
        if (pos + bytes > size) {
            while (bytes > size)
                size *= 2;
            glBufferData(target, static_cast<GLsizeiptr>(size), nullptr, GL_STREAM_DRAW);
            pos = 0;
        }
        if (bytes) {
            // DCRT_RING=sync maps without the unsynchronized bit and
            // DCRT_RING=subdata uses glBufferSubData, to compare drivers.
            const int m = mode();
            void *dst = m == 2 ? nullptr
                : glMapBufferRange(target, static_cast<GLintptr>(pos), static_cast<GLsizeiptr>(bytes),
                      GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | (m == 0 ? GL_MAP_UNSYNCHRONIZED_BIT : 0));
            if (dst) {
                std::memcpy(dst, data, bytes);
                glUnmapBuffer(target);
            } else {
                glBufferSubData(target, static_cast<GLintptr>(pos), static_cast<GLsizeiptr>(bytes), data);
            }
        }
        const size_t at = pos;
        pos += bytes;
        last = buffer;
        return at;
    }
};

Ring g_vertex_ring(GL_ARRAY_BUFFER, 8 << 20);
// The draw pack is retired to the vertex ring, so it must come from there:
// taken from the index or uniform ring, those rings made a new GL buffer for
// almost every draw while the vertex ring's free list grew without end.
Ring &Ring::pack_ring() { return g_vertex_ring; }
Ring g_index_ring(GL_ELEMENT_ARRAY_BUFFER, 2 << 20);
Ring g_uniform_ring(GL_UNIFORM_BUFFER, 4 << 20);

void bind_ubo(GLuint binding, GLuint buffer, size_t offset, size_t size) {
    if (g_pack_on && buffer == g_pack.buffer && buffer)
        g_pack.ubo_binds.push_back({ binding, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size) });
    else
        glBindBufferRange(GL_UNIFORM_BUFFER, binding, buffer, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size));
}

// Uploads the packed data of the coming draw (see DrawPack).
void pack_upload() {
    if (!g_pack.buffer)
        return;
    glBindBuffer(GL_COPY_WRITE_BUFFER, g_pack.buffer);
    glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(g_pack.data.size()), g_pack.data.data(),
        GL_STREAM_DRAW);
    for (const auto &u : g_pack.ubo_binds)
        glBindBufferRange(GL_UNIFORM_BUFFER, u.binding, g_pack.buffer, u.offset, u.size);
    g_pack.ubo_binds.clear();
    g_vertex_ring.retire(g_pack.buffer);
    g_pack.buffer = 0;
    g_pack.data.clear();
}

// DCRT_RES_SCALE=f renders every surface at f times its size (0.25-2).
// By default surfaces are drawn no bigger than the screen shows them: a
// 640x480 screen shows the Vita's 960x544 at 640x363, so 0.667. The GPU's
// fragment work falls with the pixel count, with little visible loss.
// Performance mode (on unless DCRT_PERFORMANCE=0) caps it at min_scale().
// At exactly 0.5 the game's tiled backgrounds show thin grid-line seams
// between tiles (seen on the RG52 Mini and Pocket AIS, gone at 0.55 and
// above). 0.55 costs about 5% fps, so the low-end chips (RK3326, H700),
// whose small screens hide the seams and which need every frame, keep 0.5.
static bool low_end_soc() {
    std::string compat;
    if (FILE *f = std::fopen("/proc/device-tree/compatible", "rb")) {
        char buf[512];
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        std::fclose(f);
        compat.assign(buf, n);
        std::replace(compat.begin(), compat.end(), '\0', ' ');
    }
    for (const char *chip : { "rk3326", "h700", "h616" })
        if (compat.find(chip) != std::string::npos)
            return true;
    return false;
}
static float min_scale() {
#ifndef DCRT_LOW_END_RENDER_SCALE
#define DCRT_LOW_END_RENDER_SCALE 0.5f
#endif
    static const float s = low_end_soc() ? DCRT_LOW_END_RENDER_SCALE : 0.55f;
    return s;
}
float res_scale() {
    static const float f = [] {
        const char *v = std::getenv("DCRT_RES_SCALE");
        if (v) {
            const float x = static_cast<float>(std::atof(v));
            return x >= 0.25f && x <= 2.0f ? x : 1.0f;
        }
        int w = 0, h = 0;
        video_window_size(&w, &h);
        if (w <= 0 || h <= 0)
            return 1.0f;
        float x = std::max(min_scale(), std::min({1.0f, w / 960.0f, h / 544.0f}));
        // Performance mode, the default: about half the Vita's size (480x272
        // on RK3326/H700 by default, 528x299 elsewhere) for more speed;
        // the art stays clean scaled up, but below that text is unreadable
        // (0.333 on 640x480 was).
        // DCRT_PERFORMANCE=0 (the launcher's performance=0 setting) keeps
        // the sharper screen-fit size.
        if (!std::getenv("DCRT_PERFORMANCE") || env_flag("DCRT_PERFORMANCE"))
            x = std::min(x, min_scale());
        GXM_LOG("surfaces drawn at %.3f of their size for a %dx%d screen\n", x, w, h);
        return x;
    }();
    return f;
}
GLint rs(float v) { return static_cast<GLint>(std::lround(v * res_scale())); }

struct Surface {
    uint32_t address = 0;
    uint32_t width = 0, height = 0, stride = 0;
    uint32_t gl_width = 0, gl_height = 0; // the GL picture, see res_scale
    uint32_t format = 0;
    GLuint fbo = 0, texture = 0, depth = 0;
    uint64_t writes = 0; // draws into it so far, for copies of it to know when they are stale
};

std::unordered_map<uint32_t, Surface> g_surfaces;
void gl_cache_reset();

GLenum color_internal_format(uint32_t color_format) {
    switch (gxm::get_base_format(static_cast<SceGxmColorFormat>(color_format))) {
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        return GL_RGB565;
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
        return GL_RGBA4;
    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
        return GL_RGB5_A1;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return GL_RGB10_A2;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
        return GL_RGBA16F;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16:
        return GL_RG16F;
    case SCE_GXM_COLOR_BASE_FORMAT_F16:
        return GL_R16F;
    case SCE_GXM_COLOR_BASE_FORMAT_F32:
        return GL_R32F;
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
        return GL_R8;
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
        return GL_RG8;
    default:
        return GL_RGBA8;
    }
}

void forget_texture_params(GLuint tex);
uint32_t g_surface_views; // copies made for surfaces sampled as larger textures

void delete_surface(Surface &s) {
    if (s.fbo)
        glDeleteFramebuffers(1, &s.fbo);
    if (s.texture) {
        forget_texture_params(s.texture);
        glDeleteTextures(1, &s.texture);
    }
    if (s.depth)
        glDeleteRenderbuffers(1, &s.depth);
    s.fbo = s.texture = s.depth = 0;
}

Surface *get_surface(uint32_t address, uint32_t width, uint32_t height, uint32_t stride, uint32_t format) {
    Surface &s = g_surfaces[address];
    if (s.fbo && s.width == width && s.height == height && s.format == format) {
        s.stride = stride;
        return &s;
    }
    delete_surface(s);
    s.address = address;
    s.width = width;
    s.height = height;
    s.stride = stride;
    s.format = format;
    s.gl_width = static_cast<uint32_t>(std::max<GLint>(1, rs(static_cast<float>(width))));
    s.gl_height = static_cast<uint32_t>(std::max<GLint>(1, rs(static_cast<float>(height))));

    GLenum internal = color_internal_format(format);
    glGenTextures(1, &s.texture);
    glBindTexture(GL_TEXTURE_2D, s.texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

    // Sized formats in GLES take a matching format/type pair.
    auto alloc = [&](GLenum in) {
        GLenum f = GL_RGBA, t = GL_UNSIGNED_BYTE;
        switch (in) {
        case GL_RGB565: f = GL_RGB; t = GL_UNSIGNED_SHORT_5_6_5; break;
        case GL_RGBA4: t = GL_UNSIGNED_SHORT_4_4_4_4; break;
        case GL_RGB5_A1: t = GL_UNSIGNED_SHORT_5_5_5_1; break;
        case GL_RGB10_A2: t = GL_UNSIGNED_INT_2_10_10_10_REV; break;
        case GL_RGBA16F: t = GL_HALF_FLOAT; break;
        case GL_RG16F: f = GL_RG; t = GL_HALF_FLOAT; break;
        case GL_R16F: f = GL_RED; t = GL_HALF_FLOAT; break;
        case GL_R32F: f = GL_RED; t = GL_FLOAT; break;
        case GL_R8: f = GL_RED; break;
        case GL_RG8: f = GL_RG; break;
        default: break;
        }
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(in), static_cast<GLsizei>(s.gl_width),
            static_cast<GLsizei>(s.gl_height), 0, f, t, nullptr);
    };
    alloc(internal);

    glGenRenderbuffers(1, &s.depth);
    glBindRenderbuffer(GL_RENDERBUFFER, s.depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(s.gl_width),
        static_cast<GLsizei>(s.gl_height));

    glGenFramebuffers(1, &s.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.texture, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s.depth);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE && internal != GL_RGBA8) {
        GXM_LOG("colour format %#x not renderable here (%#x), using RGBA8\n", format, status);
        glBindTexture(GL_TEXTURE_2D, s.texture);
        alloc(GL_RGBA8);
        status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    if (status != GL_FRAMEBUFFER_COMPLETE)
        GXM_LOG("framebuffer %ux%u incomplete: %#x\n", width, height, status);
    GXM_LOG("new colour surface %#x: %ux%u stride %u format %#x\n", address, width, height, stride, format);
    // Start from black with nothing drawn, as fresh video memory would be.
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    return &s;
}

// ---- textures --------------------------------------------------------------

struct TextureEntry {
    GLuint texture = 0;
    GLenum target = GL_TEXTURE_2D;
    uint64_t hash = 0;
    uint32_t size = 0;
    uint32_t checked_frame = ~0u;
    uint32_t used_frame = 0; // last bind, for evicting old textures
    uint64_t sample_hash = 0; // textures over 64 KB, see texture_sample_hash
    uint16_t unchanged = 0; // checks in a row that found the same contents
    bool ok = false;
    bool async_pending = false; // a background decode is under way
    bool cached_etc2 = false;
};

// Background decode of big BC textures (the 2048 character portraits took
// 100-185 ms each on the O30S, a visible hitch). A changed or new texture is
// copied and decoded on a worker thread while the frame goes on; until then a
// new texture shows nothing (transparent) and a changed one its old picture.
// Results are uploaded at the next scene start. DCRT_ASYNC_TEX=0 turns it off;
// DCRT_ASYNC_TEX_MIN=N sets the smallest side that qualifies (default 1024).
const bool g_async_tex = !std::getenv("DCRT_ASYNC_TEX") || env_flag("DCRT_ASYNC_TEX");
struct AsyncJob {
    std::array<uint32_t, 4> key;
    SceGxmTexture tex;
    uint64_t hash;
    std::vector<uint8_t> src, rgba;
    uint32_t w = 0, h = 0;
    std::chrono::steady_clock::time_point queued;
    // settings.txt background_textures=1: only read the ETC2 cache file.
    bool etc2_only = false;
    dcgxm::Etc2Blocks etc2;
};
struct AsyncTex {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::unique_ptr<AsyncJob>> todo, done;
    std::thread worker;
    bool started = false;
    uint32_t pending = 0, finished = 0, discarded = 0;
    double wait_ms = 0;
};
AsyncTex g_async;

void async_worker() {
    // Below the game and draw threads: the frame never waits on this (the
    // decode's own helper threads inherit the lower priority).
    dcgxm::lower_thread_priority();
    for (;;) {
        std::unique_ptr<AsyncJob> j;
        {
            std::unique_lock<std::mutex> l(g_async.m);
            g_async.cv.wait(l, [] { return !g_async.todo.empty(); });
            j = std::move(g_async.todo.front());
            g_async.todo.pop_front();
        }
        if (j->etc2_only)
            dcgxm::etc2_load(j->tex, j->hash, j->etc2); // empty blocks on failure
        else
            dcgxm::async_decode(j->tex, j->src.data(), j->rgba, j->w, j->h);
        j->src.clear();
        j->src.shrink_to_fit();
        std::lock_guard<std::mutex> l(g_async.m);
        g_async.done.push_back(std::move(j));
    }
}

struct KeyHash {
    size_t operator()(const std::array<uint32_t, 4> &k) const {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t w : k)
            h = (h ^ w) * 1099511628211ull;
        return static_cast<size_t>(h);
    }
};

std::unordered_map<std::array<uint32_t, 4>, TextureEntry, KeyHash> g_textures;

// GL textures not bound for DCRT_TEX_EVICT frames (default 1800, about
// 30-60 s) are deleted; they come back on their next use. Without this every
// texture the game ever showed stayed in memory (RAM grew ~10 MB a minute
// in a stage on the O30S). 0 keeps everything.
uint32_t g_tex_evicted;
void texture_evict() {
    static const uint32_t age = std::getenv("DCRT_TEX_EVICT")
        ? static_cast<uint32_t>(std::strtoul(std::getenv("DCRT_TEX_EVICT"), nullptr, 10)) : 1800u;
    if (!age || g_frame % 120 != 0 || g_frame < age)
        return;
    for (auto it = g_textures.begin(); it != g_textures.end();) {
        TextureEntry &e = it->second;
        if (!e.async_pending && g_frame - e.used_frame > age) {
            if (e.texture) {
                forget_texture_params(e.texture);
                glDeleteTextures(1, &e.texture);
            }
            it = g_textures.erase(it);
            g_tex_evicted++;
        } else {
            ++it;
        }
    }
}

uint64_t hash_memory(const void *data, size_t size) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint32_t x, y;
        std::memcpy(&x, p + i, 4);
        std::memcpy(&y, p + i + 4, 4);
        a = (a ^ x) * 0x01000193u;
        b = (b ^ y) * 0x5BD1E995u;
        a = (a << 13) | (a >> 19);
    }
    for (; i < size; i++)
        a = (a ^ p[i]) * 0x01000193u;
    return (static_cast<uint64_t>(a) << 32) | (b ^ static_cast<uint32_t>(size));
}

// Bytes hashed per stats period (TRACE_GXM): full hashes and samples.
uint64_t g_hash_full_bytes, g_hash_sample_bytes;

// Textures over 64 KB (DCRT_TEX_SAMPLE_MIN) are checked each frame by
// sampling 64-byte slices covering an eighth of them (at most 64 KB; the
// game streams whole pictures in, which this catches), with a full hash
// every 32 frames, staggered so the big textures don't all fall on one frame.
// A full check of every large texture each frame cost 20-35 ms on the O30S,
// and of every mid-size one about 7 ms in gameplay. DCRT_TEX_FULLHASH=1
// always hashes all.
uint64_t texture_sample_hash(const uint8_t *p, size_t size) {
    constexpr size_t slice = 64;
    const size_t slices = std::clamp<size_t>(size / 8 / slice, 64, 1024);
    uint64_t h = 0;
    const size_t step = size / slices;
    for (size_t i = 0; i < slices; i++)
        h = (h * 1099511628211ull) ^ hash_memory(p + i * step, slice);
    g_hash_sample_bytes += slices * slice;
    return h;
}

// Binds texture unit `unit` to the GL picture of a GXM texture.
// Sampler and swizzle state last set on each GL texture, so a bind that
// changes nothing skips the 8 glTexParameteri calls (each one makes the Mali
// driver rebuild the texture descriptor). Entries go when the texture is
// deleted, since GL reuses names. DCRT_TEX_PARAM_CACHE=0 sets them always.
std::unordered_map<GLuint, uint64_t> g_tex_params;
const bool g_tex_param_cache = !std::getenv("DCRT_TEX_PARAM_CACHE") || env_flag("DCRT_TEX_PARAM_CACHE");
uint32_t g_tex_param_sets, g_tex_param_skips; // per stats period (TRACE_GXM)

void forget_texture_params(GLuint tex) {
    g_tex_params.erase(tex);
}

void apply_texture_params(GLuint tex, const SceGxmTexture &t, SceGxmTextureFormat format, GLenum target, bool swizzle) {
    const uint64_t key = static_cast<uint64_t>(swizzle ? static_cast<uint32_t>(format) : 0u)
        | static_cast<uint64_t>(t.uaddr_mode) << 32 | static_cast<uint64_t>(t.vaddr_mode) << 36
        | static_cast<uint64_t>(t.min_filter) << 40 | static_cast<uint64_t>(t.mag_filter) << 44
        | static_cast<uint64_t>(swizzle) << 48 | 1ull << 63;
    if (g_tex_param_cache) {
        uint64_t &have = g_tex_params[tex];
        if (have == key) {
            g_tex_param_skips++;
            return;
        }
        have = key;
    }
    g_tex_param_sets++;
    dcgxm::apply_sampler_state(t, target);
    if (swizzle)
        dcgxm::apply_swizzle(format, target);
}

const bool g_surface_view = !std::getenv("DCRT_SURFACE_VIEW") || env_flag("DCRT_SURFACE_VIEW");

bool strided_surface_view(const SceGxmTexture &t, const Surface &s, uint32_t &x, uint32_t &y) {
    const uint32_t address = t.data_addr << 2;
    if (address <= s.address || !s.texture || !s.stride ||
        t.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED ||
        gxm::get_stride_in_bytes(t) != s.stride * 4 || color_internal_format(s.format) != GL_RGBA8)
        return false;
    const uint32_t pixel_offset = (address - s.address) / 4;
    x = pixel_offset % s.stride;
    y = pixel_offset / s.stride;
    return x < s.width && y < s.height && gxm::get_width(t) <= s.width - x && gxm::get_height(t) <= s.height - y;
}

struct SurfaceView {
    const Surface *surface = nullptr;
    uint32_t x = 0, y = 0;
};

SurfaceView find_sampled_surface(const SceGxmTexture &t) {
    const uint32_t address = t.data_addr << 2;
    const auto exact = g_surfaces.find(address);
    if (exact != g_surfaces.end())
        return {&exact->second, 0, 0};
    SurfaceView view;
    if (!g_surface_view)
        return view;
    for (const auto &entry : g_surfaces) {
        const Surface &s = entry.second;
        uint32_t x, y;
        if (strided_surface_view(t, s, x, y) && (!view.surface || s.address > view.surface->address))
            view = {&s, x, y};
    }
    return view;
}

struct PixelView {
    uint32_t x, y, width, height;
};

// Rounded like the drawing (rs): a 960x544 view of a 2048x1280 surface at
// 0.55 covers 528 columns, and a copy of 527 cut its last one off.
PixelView scaled_view(const SurfaceView &view, uint32_t width, uint32_t height) {
    const Surface &s = *view.surface;
    auto scale = [](uint64_t v, uint32_t gl, uint32_t full) {
        return static_cast<uint32_t>((v * gl + full / 2) / full);
    };
    return {scale(view.x, s.gl_width, s.width), scale(view.y, s.gl_height, s.height),
        std::max<uint32_t>(1, scale(width, s.gl_width, s.width)),
        std::max<uint32_t>(1, scale(height, s.gl_height, s.height))};
}

void bind_texture(GLuint unit, const SceGxmTexture &t, const Surface *current_target) {
    glActiveTexture(GL_TEXTURE0 + unit);
    // DCRT_TEX_DUMMY=1 (debugging): bind a 1x1 white RGBA8 texture instead,
    // to tell a bad texture object apart from bad sampling in the shader.
    static const bool tex_dummy = env_flag("DCRT_TEX_DUMMY");
    if (tex_dummy) {
        static GLuint dummy;
        if (!dummy) {
            const uint32_t white = 0xFFFFFFFFu;
            glGenTextures(1, &dummy);
            glBindTexture(GL_TEXTURE_2D, dummy);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        }
        glBindTexture(GL_TEXTURE_2D, dummy);
        return;
    }
    static const bool no_swizzle = env_flag("DCRT_TEX_NOSWIZZLE");
    const uint32_t address = t.data_addr << 2;
    const SceGxmTextureFormat format = gxm::get_format(t);

    // A colour surface the game drew earlier: sample the GL picture.
    const uint32_t tw = gxm::get_width(t), th = gxm::get_height(t);
    const SurfaceView view = find_sampled_surface(t);
    // A smaller view at the current target's origin goes through the copy
    // below as well: Odin Sphere copies the 960x544 corner of a 2048x1280
    // target into another corner of it (book pages, the Shadow Knight).
    // Guest memory there holds nothing, since GL drawing is not written back.
    if (view.surface && view.surface->texture &&
        (view.surface != current_target || view.x || view.y || tw != view.surface->width ||
            th != view.surface->height)) {
        const Surface &s = *view.surface;
        GLuint tex = s.texture;
        // Coordinates are normalized to the texture descriptor. Copy the
        // overlapping pixels at the same origin when its size differs from
        // the render surface, cropping a smaller view or padding a larger one.
        // DCRT_SURFACE_VIEW=0 binds the surface as is.
        // Copy an interior view of the current target before sampling it to
        // avoid a GLES framebuffer feedback loop.
        if (g_surface_view && (tw != s.width || th != s.height || view.x || view.y) &&
            color_internal_format(s.format) == GL_RGBA8) {
            struct View { GLuint tex = 0; uint32_t w = 0, h = 0; GLuint source = 0; uint64_t writes = ~0ull; };
            static std::unordered_map<uint64_t, View> view_of;
            const auto [sx, sy, vw, vh] = scaled_view(view, tw, th);
            View &v = view_of[(static_cast<uint64_t>(address) << 24) ^ (static_cast<uint64_t>(tw) << 12) ^ th];
            if (!v.tex || v.w != vw || v.h != vh) {
                if (!v.tex) {
                    glGenTextures(1, &v.tex);
                    g_surface_views++;
                    g_fev.surface_views++;
                }
                glBindTexture(GL_TEXTURE_2D, v.tex);
                std::vector<uint8_t> zero(static_cast<size_t>(vw) * vh * 4, 0);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(vw), static_cast<GLsizei>(vh), 0, GL_RGBA,
                    GL_UNSIGNED_BYTE, zero.data());
                v.w = vw;
                v.h = vh;
                v.source = 0;
                GXM_LOG("surface %#x (%ux%u) sampled as a %ux%u texture: drawn through a copy\n", address, s.width,
                    s.height, tw, th);
                if (view.x || view.y)
                    GXM_LOG("surface view origin: backing %#x, x=%u y=%u%s\n", s.address, view.x, view.y,
                        &s == current_target ? " (current target copy)" : "");
            }
            glBindTexture(GL_TEXTURE_2D, v.tex);
            // Copy again only when the surface was drawn into since.
            static const bool copy_always = env_flag("DCRT_SURFACE_VIEW_ALWAYS");
            if (copy_always || v.source != s.texture || v.writes != s.writes) {
                v.source = s.texture;
                v.writes = s.writes;
                glBindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sx, sy,
                    static_cast<GLsizei>(std::min(vw, s.gl_width - sx)),
                    static_cast<GLsizei>(std::min(vh, s.gl_height - sy)));
                glBindFramebuffer(GL_READ_FRAMEBUFFER, current_target ? current_target->fbo : 0);
            }
            tex = v.tex;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        apply_texture_params(tex, t, format, GL_TEXTURE_2D, !no_swizzle);
        return;
    }

    std::array<uint32_t, 4> key;
    std::memcpy(key.data(), &t, sizeof(key));
    const bool strided = t.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED;
    key[0] &= strided ? 0x9FFE0E06u : 0x981E0000u;
    key[2] &= 0xFFFFFFFCu;
    key[3] &= 0xF3FFFFFFu;

    TextureEntry &e = g_textures[key];
    e.used_frame = g_frame;
    const GLenum target = dcgxm::texture_target(t);
    if (e.async_pending && e.texture) {
        glBindTexture(e.target, e.texture);
        apply_texture_params(e.texture, t, format, e.target, !no_swizzle);
        return;
    }
    bool upload = false;
    if (!e.texture) {
        glGenTextures(1, &e.texture);
        e.target = target;
        e.size = dcgxm::texture_source_size(t);
        upload = true;
    }
    glBindTexture(e.target, e.texture);
    // A texture whose contents stayed the same for DCRT_TEX_STABLE checks
    // (default 120, 0 off) is then checked on every 4th frame only, spread by
    // address. Its first change after that can show up to 3 frames late.
    static const uint32_t stable_after = std::getenv("DCRT_TEX_STABLE")
        ? static_cast<uint32_t>(std::strtoul(std::getenv("DCRT_TEX_STABLE"), nullptr, 10)) : 120u;
    const bool rest = stable_after && e.unchanged >= stable_after && ((g_frame + (address >> 7)) & 3) != 0;
    if (e.checked_frame != g_frame && (upload || (g_rehash && !rest))) {
        e.checked_frame = g_frame;
        static const bool full_hash = env_flag("DCRT_TEX_FULLHASH");
        uint64_t h = e.hash;
        bool changed = upload;
        {
            ProfTimer pt(PROF_TEX_HASH);
            const uint8_t *data = gptr<const uint8_t>(address);
            static const uint32_t sample_min = std::getenv("DCRT_TEX_SAMPLE_MIN")
                ? static_cast<uint32_t>(std::strtoul(std::getenv("DCRT_TEX_SAMPLE_MIN"), nullptr, 10)) : 64u * 1024;
            const bool big = e.size > sample_min && !full_hash;
            if (big) {
                const uint64_t sh = texture_sample_hash(data, e.size);
                changed |= sh != e.sample_hash;
                e.sample_hash = sh;
            }
            if (!big || changed || ((g_frame + (address >> 7)) & 31) == 0) {
                h = hash_memory(data, e.size);
                g_hash_full_bytes += e.size;
                changed |= h != e.hash;
            }
            e.unchanged = changed ? 0 : static_cast<uint16_t>(std::min<uint32_t>(e.unchanged + 1u, 0xFFFFu));
        }
        static const uint32_t async_min = std::getenv("DCRT_ASYNC_TEX_MIN")
            ? static_cast<uint32_t>(std::strtoul(std::getenv("DCRT_ASYNC_TEX_MIN"), nullptr, 10)) : 1024u;
        uint32_t src_bytes = 0;
        const bool to_worker = changed && g_async_tex && dcgxm::async_candidate(t, src_bytes, async_min) &&
            src_bytes <= e.size;
        // settings.txt background_textures=1 (DCRT_ASYNC_ETC2_ALL=1): every
        // texture with an ETC2 cache file is read on the worker too, not only
        // the big ones. The 5-9 small reads when a scene starts (~80 ms)
        // then leave this thread, but such a texture shows a frame or two late.
        static const bool async_etc2_all = env_flag("DCRT_ASYNC_ETC2_ALL");
        const bool etc2_only = !to_worker && changed && g_async_tex && async_etc2_all &&
            target == GL_TEXTURE_2D && dcgxm::etc2_cached(t, h) == 1;
        if (to_worker || etc2_only) {
            ProfTimer pt(PROF_TEX_UPLOAD);
            e.hash = h;
            if (upload) {
                // Transparent until the decode lands, never an incomplete texture.
                const uint32_t clear = 0;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &clear);
                e.ok = true;
            }
            auto j = std::make_unique<AsyncJob>();
            j->key = key;
            j->tex = t;
            j->hash = h;
            j->etc2_only = etc2_only;
            if (!etc2_only)
                j->src.assign(gptr<const uint8_t>(address), gptr<const uint8_t>(address) + src_bytes);
            j->queued = std::chrono::steady_clock::now();
            e.async_pending = true;
            std::lock_guard<std::mutex> l(g_async.m);
            if (!g_async.started) {
                g_async.started = true;
                g_async.worker = std::thread(async_worker);
                g_async.worker.detach();
            }
            g_async.todo.push_back(std::move(j));
            g_async.pending++;
            g_fev.tex_async_queued++;
            g_async.cv.notify_one();
        } else if (changed) {
            ProfTimer pt(PROF_TEX_UPLOAD);
            e.hash = h;
            while (glGetError() != GL_NO_ERROR) {}
            const auto t0 = std::chrono::steady_clock::now();
            e.ok = dcgxm::upload_texture(t, h, e.cached_etc2);
            if (e.cached_etc2) {
                g_fev.tex_etc2++;
                g_fev.etc2_ms += dcgxm::g_upload_cpu_ms + dcgxm::g_upload_gl_ms;
            } else {
                g_fev.tex_uploads++;
                g_fev.decode_ms += dcgxm::g_upload_cpu_ms;
                g_fev.gl_ms += dcgxm::g_upload_gl_ms;
            }
            // Uploads slow enough to show as a hitch (DCRT_TRACE_GXM=1).
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            static int slow_logged;
            if (g_trace && ms >= 4.0 && slow_logged++ < 200)
                GXM_LOG("slow texture upload %.1f ms (cpu %.1f, gl %.1f): %ux%u base format %#x type %#x mips %u (frame %u)\n",
                    ms, dcgxm::g_upload_cpu_ms, dcgxm::g_upload_gl_ms, gxm::get_width(t), gxm::get_height(t), static_cast<unsigned>(gxm::get_base_format(format)),
                    static_cast<unsigned>(t.texture_type()), t.true_mip_count(), g_frame);
            if (g_trace) {
                const GLenum err = glGetError();
                GLint maxl = -1;
                glGetTexParameteriv(e.target, GL_TEXTURE_MAX_LEVEL, &maxl);
                GXM_LOG("texture %#x %ux%u format %#x type %#x mips %u (max level %d) words %08x %08x %08x %08x: %s, gl error %#x\n",
                    address, gxm::get_width(t), gxm::get_height(t), format, t.texture_type(), t.true_mip_count(), maxl,
                    reinterpret_cast<const uint32_t *>(&t)[0], reinterpret_cast<const uint32_t *>(&t)[1],
                    reinterpret_cast<const uint32_t *>(&t)[2], reinterpret_cast<const uint32_t *>(&t)[3],
                    e.ok ? "uploaded" : "failed", err);
            }
        }
    }
    apply_texture_params(e.texture, t, format, e.target, !no_swizzle);
}

// Uploads the textures the worker has decoded (GL thread, at scene start).
void async_collect() {
    if (!g_async.started)
        return;
    std::deque<std::unique_ptr<AsyncJob>> got;
    {
        std::lock_guard<std::mutex> l(g_async.m);
        got.swap(g_async.done);
    }
    if (got.empty())
        return;
    ProfTimer pt(PROF_TEX_UPLOAD);
    glActiveTexture(GL_TEXTURE0);
    for (auto &j : got) {
        auto it = g_textures.find(j->key);
        if (it == g_textures.end())
            continue;
        TextureEntry &e = it->second;
        e.async_pending = false;
        if (e.hash != j->hash) {
            // Changed again meanwhile: look at it afresh on its next use.
            e.hash = 0;
            e.checked_frame = ~0u;
            g_async.discarded++;
            continue;
        }
        glBindTexture(GL_TEXTURE_2D, e.texture);
        if (j->etc2_only) {
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = !j->etc2.blocks.empty() && dcgxm::etc2_upload(j->etc2);
            g_fev.etc2_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (!ok) {
                // Bad or missing file: upload it the usual way on its next use.
                dcgxm::etc2_forget(j->tex, j->hash);
                e.hash = 0;
                e.checked_frame = ~0u;
                g_async.discarded++;
                continue;
            }
            j->w = j->etc2.width;
            j->h = j->etc2.height;
            e.cached_etc2 = true;
        } else {
            dcgxm::async_upload(j->rgba.data(), j->w, j->h);
            e.cached_etc2 = false;
        }
        g_async.finished++;
        g_fev.tex_async_landed++;
        g_async.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - j->queued).count();
        if (g_trace)
            GXM_LOG("background texture %ux%u (to %ux%u) ready after %.0f ms (frame %u)\n", gxm::get_width(j->tex),
                gxm::get_height(j->tex), j->w, j->h,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - j->queued).count(), g_frame);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

// ---- shaders ---------------------------------------------------------------

// Vita3K's shaders read uniforms from shader storage buffers. Panfrost on
// Mali-G31 may not offer them in vertex shaders, and a uniform block with
// the same vec4 array has the same layout (std140 == std430 for vec4[]).
std::string ssbo_to_ubo(const std::string &src) {
    static const std::regex ssbo(R"(layout\(binding = (\d+), std430\) (restrict )?(readonly )?buffer )");
    return std::regex_replace(src, ssbo, "layout(binding = $1, std140) uniform ");
}

// ---- shader cache ------------------------------------------------------------
// Building shaders the first time they are used stalls the opening logos
// (about 12 fps). Two caches on disk make later boots skip that work: the
// translated GLSL of each GXM program, and the driver's linked program
// binaries. Shaders whose program binary is cached are not compiled at all;
// compile() hands out handles and link_program() loads the binary.
// DCRT_SHADER_CACHE=<dir> picks the folder (default "shadercache" in the
// working directory), DCRT_SHADER_CACHE=0 turns it off.
constexpr uint64_t SHADER_CACHE_VERSION = 1; // bump when the translator's output changes

uint64_t fnv(const void *p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

struct ShaderCache {
    bool init = false, on = false, binaries = false;
    std::string dir;
    uint64_t driver = 0;
    std::unordered_set<uint64_t> good; // sources with a cached program binary
    uint32_t loaded = 0, saved = 0, glsl_hits = 0;
};
ShaderCache g_sc;

std::string hex16(uint64_t v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

ShaderCache &shader_cache() {
    ShaderCache &c = g_sc;
    if (c.init)
        return c;
    c.init = true;
    const char *e = std::getenv("DCRT_SHADER_CACHE");
    if (e && (!std::strcmp(e, "0") || !*e))
        return c;
    c.dir = e ? e : "shadercache";
    mkdir(c.dir.c_str(), 0755);
    struct stat st;
    if (stat(c.dir.c_str(), &st) || !S_ISDIR(st.st_mode)) {
        GXM_LOG("shader cache: cannot use %s\n", c.dir.c_str());
        return c;
    }
    c.on = true;
    GLint formats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    c.binaries = formats > 0;
    std::string drv;
    for (GLenum n : {GL_VENDOR, GL_RENDERER, GL_VERSION}) {
        const char *v = reinterpret_cast<const char *>(glGetString(n));
        drv += v ? v : "?";
        drv += '|';
    }
    c.driver = fnv(drv.data(), drv.size());
    // Program binary files: p_<driver>_<vertex source>_<fragment source>.bin
    const std::string pre = "p_" + hex16(c.driver) + "_";
    if (DIR *d = opendir(c.dir.c_str())) {
        while (dirent *de = readdir(d)) {
            const std::string n = de->d_name;
            if (n.size() == pre.size() + 16 + 1 + 16 + 4 && !n.compare(0, pre.size(), pre)) {
                c.good.insert(std::strtoull(n.substr(pre.size(), 16).c_str(), nullptr, 16));
                c.good.insert(std::strtoull(n.substr(pre.size() + 17, 16).c_str(), nullptr, 16));
            }
        }
        closedir(d);
    }
    GXM_LOG("shader cache: %s, %zu cached shaders, program binaries %s\n", c.dir.c_str(), c.good.size(),
        c.binaries ? "on" : "not offered by the driver");
    return c;
}

bool read_file(const std::string &path, std::string &out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    out.clear();
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        out.append(buf, n);
    std::fclose(f);
    return true;
}

void write_file(const std::string &path, const void *data, size_t n) {
    const std::string tmp = path + ".tmp";
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f)
        return;
    const bool ok = std::fwrite(data, 1, n, f) == n;
    if (std::fclose(f) == 0 && ok)
        std::rename(tmp.c_str(), path.c_str());
    else
        std::remove(tmp.c_str());
}

// What compile() returns: a handle into this table (1-based). The GL shader
// is only created when a program has to be linked from source.
struct ShaderSrc {
    GLenum type;
    std::string src, what;
    uint64_t hash;
    GLuint gl = 0;
    bool failed = false;
};
std::vector<ShaderSrc> g_shader_src;

GLuint compile_now(GLenum type, const std::string &src, const char *what);

GLuint real_shader(ShaderSrc &e) {
    if (!e.gl && !e.failed) {
        e.gl = compile_now(e.type, e.src, e.what.c_str());
        e.failed = !e.gl;
    }
    return e.gl;
}

GLuint compile(GLenum type, const std::string &src, const char *what) {
    ShaderSrc e{type, src, what, fnv(src.data(), src.size(), fnv(&type, sizeof type)), 0, false};
    ShaderCache &c = shader_cache();
    if (!(c.on && c.binaries && c.good.count(e.hash)) && !real_shader(e))
        return 0;
    g_shader_src.push_back(std::move(e));
    return static_cast<GLuint>(g_shader_src.size());
}

GLuint compile_now(GLenum type, const std::string &src, const char *what) {
    ProfTimer pt(PROF_SHADER);
    GLuint s = glCreateShader(type);
    const char *text = src.c_str();
    glShaderSource(s, 1, &text, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        GXM_LOG("%s shader did not compile:\n%s\n", what, log);
        if (env_flag("DCRT_SHADER_DUMP"))
            std::fprintf(stderr, "%s\n", src.c_str());
        glDeleteShader(s);
        return 0;
    }
    return s;
}

std::string translate(const SceGxmProgram *program, const DcShaderHints &hints, const char *what) {
    char name[64];
    std::snprintf(name, sizeof(name), "%s_%08x", what, program->binary_guid);
    ShaderCache &c = shader_cache();
    std::string path;
    if (c.on) {
        uint64_t h = fnv(&SHADER_CACHE_VERSION, sizeof SHADER_CACHE_VERSION);
        h = fnv(program, program->size, h);
        DcShaderHints flat = hints;
        flat.attributes = nullptr;
        h = fnv(&flat, sizeof flat, h);
        if (hints.attributes)
            h = fnv(hints.attributes, sizeof(DcVertexAttribute) * hints.attribute_count, h);
        h = fnv(what, std::strlen(what), h);
        path = c.dir + "/t_" + hex16(h) + ".glsl";
        std::string cached;
        if (read_file(path, cached) && !cached.empty()) {
            c.glsl_hits++;
            if (env_flag("DCRT_SHADER_DUMP"))
                std::fprintf(stderr, "---- %s (cached)\n%s\n", name, cached.c_str());
            return cached;
        }
    }
    ProfTimer pt(PROF_SHADER);
    g_fev.glsl_translated++;
    char *glsl = dc_gxp_to_glsl(program, name, &hints);
    if (!glsl) {
        GXM_LOG("%s could not be translated\n", name);
        return {};
    }
    std::string out = ssbo_to_ubo(glsl);
    std::free(glsl);
    if (!path.empty())
        write_file(path, out.data(), out.size());
    if (env_flag("DCRT_SHADER_DUMP"))
        std::fprintf(stderr, "---- %s\n%s\n", name, out.c_str());
    return out;
}

GLuint vertex_shader(VertexProgram &vp) {
    if (vp.shader || vp.failed)
        return vp.shader;
    DcShaderHints hints{};
    hints.attributes = reinterpret_cast<const DcVertexAttribute *>(vp.attributes.data());
    hints.attribute_count = static_cast<unsigned>(vp.attributes.size());
    const std::string src = translate(vp.program, hints, "vert");
    vp.shader = src.empty() ? 0 : compile(GL_VERTEX_SHADER, src, "vertex");
    vp.failed = !vp.shader;
    return vp.shader;
}

// Rewrites a shader written for GL_EXT_shader_framebuffer_fetch (an inout
// colour output that starts as the surface's colour) for
// GL_ARM_shader_framebuffer_fetch: a plain output, set from
// gl_LastFragColorARM at the start of main().
std::string ext_fetch_to_arm(std::string src, uint32_t guid) {
    if (src.find("GL_EXT_shader_framebuffer_fetch") == std::string::npos)
        return src;
    src = std::regex_replace(src, std::regex(R"(#extension GL_EXT_shader_framebuffer_fetch : \w+)"),
        "#extension GL_ARM_shader_framebuffer_fetch : require");
    src = std::regex_replace(src, std::regex(R"(gl_LastFragData\[0\])"), "gl_LastFragColorARM");
    std::smatch m;
    static const std::regex inout(R"(layout\(location = 0\) inout ((?:\w+ )*)vec4 (\w+);)");
    if (std::regex_search(src, m, inout)) {
        const std::string name = m[2].str();
        src = m.prefix().str() + "layout(location = 0) out " + m[1].str() + "vec4 " + name + ";" + m.suffix().str();
        const size_t main_at = src.find("void main()");
        const size_t brace = main_at == std::string::npos ? main_at : src.find('{', main_at);
        if (brace != std::string::npos)
            src.insert(brace + 1, "\n    " + name + " = gl_LastFragColorARM;");
    }
    static int logged;
    if (logged++ < 4)
        GXM_LOG("frag_%08x: framebuffer fetch rewritten for GL_ARM_shader_framebuffer_fetch\n", guid);
    return src;
}

// Rewrites a shader that blends with the surface colour itself (written
// for GL_EXT_shader_framebuffer_fetch) for GL blending. The game's blends
// are result = A + B * dst with one factor B for all channels (alpha:
// B = 1 - a, additive: B = 1). The shader runs twice, with dst 0 and dst
// 128/255 (not 1, so additive blends don't clamp), which gives A and B; it outputs A with alpha 1 - B, and GL blends with
// ONE, ONE_MINUS_SRC_ALPHA. Destination alpha comes out slightly different.
// A blend whose factor differs per channel (multiply) is not exact.
// The game's two common blends, recognised in the translated code: the
// source colour is pa[0] (packed), a its alpha, and the code after the first
// read of the surface colour (outs[0] at entry) is
//   rgb = (1 - a) * dst + a * src   or   rgb = dst + a * src,
//   alpha = (1 - a) * dst.a + a * a.
// Those are exactly GL's SRC_ALPHA, ONE_MINUS_SRC_ALPHA (or ONE) blending
// with SRC_ALPHA, ONE_MINUS_SRC_ALPHA for alpha, so the shader just outputs
// the source and runs once. A third, subtractive form (dst - a * src) is
// GL's reverse subtract with the same factors as additive.
// Returns 2 (alpha), 3 (additive), 4 (subtractive) or 0.
int simple_blend(std::string &src) {
    const size_t pp = src.find("void primary_program()");
    if (pp == std::string::npos)
        return 0;
    const size_t body_end = src.find("\n}\n", pp);
    const size_t dst_read = src.find("unpack4xU8(outs[0].x)", pp);
    if (body_end == std::string::npos || dst_read == std::string::npos || dst_read > body_end)
        return 0;
    const size_t rest_at = src.rfind('\n', dst_read) + 1;
    const std::string rest = src.substr(rest_at, body_end + 1 - rest_at);
    for (const char *bad : { "texture", "pa[1]", "r[", "sa[", "internals", "discard", "idx[", "if (" })
        if (rest.find(bad) != std::string::npos)
            return 0;
    std::smatch m;
    static const std::regex alpha_def(R"(float (_\d+) = float\(unpack4xU8\(pa\[0\]\.x\)\.w\) / 255\.0;)");
    if (!std::regex_search(rest, m, alpha_def))
        return 0;
    const std::string a = m[1].str();
    const bool src_term = rest.find("+ (vec3(" + a + ") * (vec3(uvec3(") != std::string::npos;
    const std::string alpha_dst = "((1.0 - " + a + ") * (float(unpack4xU8(outs[0].x).w) / 255.0)) ";
    const bool alpha_ok = rest.find(alpha_dst + "+ (" + a + " * " + a + ")") != std::string::npos;
    // Subtractive: rgb = dst - a * src, alpha = (1 - a) * dst.a - a * a.
    const bool sub_term = rest.find("- (vec3(" + a + ") * (vec3(uvec3(") != std::string::npos;
    const bool sub_alpha = rest.find(alpha_dst + "- (" + a + " * " + a + ")") != std::string::npos;
    const bool dst_one = rest.find("vec3(1.0) - vec3(0.0)") != std::string::npos;
    int mode = 0;
    if (src_term && alpha_ok && rest.find("((vec3(1.0) - vec3(" + a + ")) * (vec3(uvec3(") != std::string::npos)
        mode = 2;
    else if (src_term && alpha_ok && dst_one)
        mode = 3;
    else if (sub_term && sub_alpha && dst_one)
        mode = 4;
    if (!mode)
        return 0;
    // Only the blend itself: 11 statements for alpha, 12 for additive.
    if (std::count(rest.begin(), rest.end(), ';') > 12)
        return 0;
    src.replace(rest_at, body_end + 1 - rest_at, "    outs[0].x = pa[0].x;\n");
    return mode;
}

std::string ext_fetch_to_blend(std::string src, uint32_t guid, int &rewritten) {
    rewritten = 0;
    if (src.find("GL_EXT_shader_framebuffer_fetch") == std::string::npos)
        return src;
    std::smatch m;
    static const std::regex inout(R"(layout\(location = 0\) inout ((?:\w+ )*)vec4 (\w+);)");
    if (!std::regex_search(src, m, inout))
        return src;
    const std::string name = m[2].str();
    src = m.prefix().str() + "layout(location = 0) out " + m[1].str() + "vec4 " + name + ";\nvec4 dc_dst;"
        + m.suffix().str();
    src = std::regex_replace(src, std::regex(R"(#extension GL_EXT_shader_framebuffer_fetch\w* : \w+\n?)"), "");
    src = std::regex_replace(src, std::regex(R"(gl_LastFragData\[0\])"), "dc_dst");
    static const bool no_simple = std::getenv("DCRT_FB_SIMPLE") && !env_flag("DCRT_FB_SIMPLE");
    if (const int simple = no_simple ? 0 : simple_blend(src)) {
        const size_t at = src.find("void main()");
        const size_t brace = at == std::string::npos ? at : src.find('{', at);
        if (brace != std::string::npos) {
            src.insert(brace + 1, "\n    " + name + " = vec4(0.0);");
            rewritten = simple;
            static int logged_simple;
            if (logged_simple++ < 8)
                GXM_LOG("frag_%08x: in-shader %s blend turned into GL blending\n", guid,
                    simple == 2 ? "alpha" : simple == 3 ? "additive" : "subtractive");
            return src;
        }
    }
    const size_t main_at = src.find("void main()");
    const size_t brace = main_at == std::string::npos ? main_at : src.find('{', main_at);
    if (brace == std::string::npos)
        return src;
    src.replace(main_at, std::string("void main()").size(), "void dc_main()");
    src.insert(src.find('{', main_at) + 1, "\n    " + name + " = dc_dst;");
    // DCRT_FB_SINGLE=1 (experiment): one pass only, taking the blend factor
    // from the shader's alpha a*a (right for plain alpha blending only).
    static const bool single = env_flag("DCRT_FB_SINGLE");
    if (single) {
        src += "\nvoid main()\n{\n    dc_dst = vec4(0.0);\n    dc_main();\n"
               "    " + name + " = vec4(" + name + ".rgb, sqrt(" + name + ".a));\n}\n";
        rewritten = 1;
        return src;
    }
    src += "\nvoid main()\n{\n"
           "    dc_dst = vec4(0.0);\n    dc_main();\n    vec4 dc_a = " + name + ";\n"
           "    dc_dst = vec4(128.0 / 255.0);\n    dc_main();\n"
           "    vec3 dc_b = clamp((" + name + ".rgb - dc_a.rgb) * (255.0 / 128.0), 0.0, 1.0);\n"
           "    " + name + " = vec4(dc_a.rgb, 1.0 - (dc_b.r + dc_b.g + dc_b.b) / 3.0);\n}\n";
    rewritten = 1;
    static int logged;
    if (logged++ < 8)
        GXM_LOG("frag_%08x: in-shader blend turned into GL blending\n", guid);
    return src;
}

std::string multitex_rewrite(const std::string &src, int unit);
GLuint fragment_shader(FragmentProgram &fp, const Context &ctx, bool multi = false, bool direct_view = false) {
    DcShaderHints hints{};
    hints.framebuffer_fetch = g_fb_fetch;
    hints.color_format = ctx.has_color ? ctx.color.colorFormat : SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    uint64_t key = 1469598103934665603ull ^ hints.color_format;
    for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
        if (fp.textures_used[i]) {
            hints.fragment_textures[i] = gxm::get_format(ctx.textures[i]);
            key = (key ^ hints.fragment_textures[i] ^ (static_cast<uint64_t>(i) << 40)) * 1099511628211ull;
        }
    }
    if (multi)
        key ^= 0x6d756c7469746578ull;
    if (direct_view)
        key ^= 0x766965775f746578ull;
    auto it = fp.shaders.find(key);
    if (it != fp.shaders.end())
        return it->second;
    std::string src = translate(fp.program, hints, "frag");
    // Debugging rewrites of the translated fragment shader, to find what in
    // the textured shaders trips the Mali DATA_INVALID_FAULT:
    // DCRT_FS_LOD=1 samples with textureLod(..., 0.0) (no derivatives),
    // DCRT_FS_NODISCARD=1 removes discard, DCRT_FS_MEDIUMP=1 makes samplers
    // mediump.
    static const bool fs_lod = env_flag("DCRT_FS_LOD");
    static const bool fs_nodiscard = env_flag("DCRT_FS_NODISCARD");
    static const bool fs_mediump = env_flag("DCRT_FS_MEDIUMP");
    // The translator's frag_init() discards front or back faces when
    // renderFragInfo asks; this renderer culls with glCullFace and leaves
    // those flags 0, so the check is dead code. On the Mali-G52 driver
    // (r1.g13p0) that discard ahead of a texture fetch makes the fragment job
    // fail with DATA_INVALID_FAULT and the whole render pass is lost (runs
    // 27-32), so it is taken out. DCRT_FS_FACE_DISCARD=1 keeps it.
    static const bool keep_face_discard = env_flag("DCRT_FS_FACE_DISCARD");
    if (!src.empty() && !keep_face_discard)
        src = std::regex_replace(src, std::regex(R"(void frag_init\(\)\s*\{[\s\S]*?\n\})"), "void frag_init()\n{\n}");
    if (!src.empty() && g_fb_fetch_arm)
        src = ext_fetch_to_arm(src, fp.program->binary_guid);
    if (!src.empty() && g_fb_blend) {
        int rewritten;
        src = ext_fetch_to_blend(src, fp.program->binary_guid, rewritten);
        if (rewritten)
            fp.fetch_blend = rewritten;
    }
    if (!src.empty()) {
        if (direct_view) {
            const size_t block = src.find("} renderFragInfo;");
            const std::string coord = "texture(fragTex_Tex, v_TexCoord0.xy)";
            const size_t sample = src.find(coord);
            if (block == std::string::npos || sample == std::string::npos || block >= sample) {
                fp.shaders.emplace(key, 0);
                return 0;
            }
            src.replace(sample, coord.size(),
                "texture(fragTex_Tex, (renderFragInfo.view_region.xy + "
                "clamp(v_TexCoord0.xy * renderFragInfo.view_region.zw, vec2(0.5), "
                "renderFragInfo.view_region.zw - vec2(0.5))) / vec2(textureSize(fragTex_Tex, 0)))");
            src.insert(block, "    highp vec4 view_region;\n");
        }
        if (fs_lod)
            src = std::regex_replace(src, std::regex(R"(\btexture\((\w+), ([^;]*)\);)"), "textureLod($1, $2, 0.0);");
        if (fs_nodiscard)
            src = std::regex_replace(src, std::regex(R"(\bdiscard;)"), "{}");
        if (fs_mediump)
            src = std::regex_replace(src, std::regex(R"(highp sampler)"), "mediump sampler");
        if ((fs_lod || fs_nodiscard || fs_mediump || src.find("gl_LastFragColorARM") != std::string::npos || src.find("dc_main") != std::string::npos) && env_flag("DCRT_SHADER_DUMP"))
            std::fprintf(stderr, "---- rewritten frag_%08x\n%s\n", fp.program->binary_guid, src.c_str());
    }
    if (multi && !src.empty()) {
        src = multitex_rewrite(src, fp.single_unit);
        if (src.empty())
            GXM_LOG("frag_%08x: no multi-texture version\n", fp.program->binary_guid);
        else if (env_flag("DCRT_SHADER_DUMP"))
            std::fprintf(stderr, "---- multi-texture frag_%08x\n%s\n", fp.program->binary_guid, src.c_str());
    }
    GLuint s = src.empty() ? 0 : compile(GL_FRAGMENT_SHADER, src, "fragment");
    if (multi && !s)
        fp.mt_failed = true;
    fp.shaders.emplace(key, s);
    return s;
}

std::unordered_map<uint64_t, GLuint> g_programs;

GLuint link_program(GLuint vs, GLuint fs) {
    const uint64_t key = (static_cast<uint64_t>(vs) << 32) | fs;
    auto it = g_programs.find(key);
    if (it != g_programs.end())
        return it->second;
    if (!vs || !fs || vs > g_shader_src.size() || fs > g_shader_src.size())
        return 0;
    ProfTimer pt(PROF_SHADER);
    ShaderSrc &v = g_shader_src[vs - 1], &f = g_shader_src[fs - 1];
    ShaderCache &c = shader_cache();
    std::string path;
    GLint ok = 0;
    GLuint p = 0;
    if (c.on && c.binaries) {
        path = c.dir + "/p_" + hex16(c.driver) + "_" + hex16(v.hash) + "_" + hex16(f.hash) + ".bin";
        std::string bin;
        if (read_file(path, bin) && bin.size() > 4) {
            uint32_t format;
            std::memcpy(&format, bin.data(), 4);
            p = glCreateProgram();
            glProgramBinary(p, format, bin.data() + 4, static_cast<GLsizei>(bin.size() - 4));
            glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (ok) {
                c.loaded++;
                g_fev.programs_loaded++;
                g_programs.emplace(key, p);
                return p;
            }
            glDeleteProgram(p);
            std::remove(path.c_str());
        }
    }
    const GLuint rv = real_shader(v), rf = real_shader(f);
    if (!rv || !rf) {
        g_programs.emplace(key, 0);
        return 0;
    }
    p = glCreateProgram();
    if (!path.empty())
        glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glAttachShader(p, rv);
    glAttachShader(p, rf);
    glLinkProgram(p);
    g_fev.programs_linked++;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        GXM_LOG("program did not link: %s\n", log);
        p = 0;
    } else if (!path.empty()) {
        GLint len = 0;
        glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
        if (len > 0) {
            std::string bin(static_cast<size_t>(len) + 4, '\0');
            GLenum format = 0;
            GLsizei got = 0;
            glGetProgramBinary(p, len, &got, &format, &bin[4]);
            if (got > 0) {
                const uint32_t f32 = format;
                std::memcpy(&bin[0], &f32, 4);
                write_file(path, bin.data(), static_cast<size_t>(got) + 4);
                c.good.insert(v.hash);
                c.good.insert(f.hash);
                c.saved++;
            }
        }
    }
    g_programs.emplace(key, p);
    return p;
}

// ---- GL state translation (Vita3K renderer/src/gl) ----------------------------

GLenum blend_func(SceGxmBlendFunc f) {
    switch (f) {
    case SCE_GXM_BLEND_FUNC_SUBTRACT: return GL_FUNC_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT: return GL_FUNC_REVERSE_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_MIN: return GL_MIN;
    case SCE_GXM_BLEND_FUNC_MAX: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

GLenum blend_factor(SceGxmBlendFactor f) {
    switch (f) {
    case SCE_GXM_BLEND_FACTOR_ZERO: return GL_ZERO;
    case SCE_GXM_BLEND_FACTOR_ONE: return GL_ONE;
    case SCE_GXM_BLEND_FACTOR_SRC_COLOR: return GL_SRC_COLOR;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA: return GL_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return GL_ONE_MINUS_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_DST_COLOR: return GL_DST_COLOR;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return GL_ONE_MINUS_DST_COLOR;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA: return GL_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return GL_ONE_MINUS_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE: return GL_SRC_ALPHA_SATURATE;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA_SATURATE: return GL_DST_ALPHA; // no GL equivalent
    default: return GL_ONE;
    }
}

// NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS: GL's order.
GLenum compare_func(uint32_t index) {
    return GL_NEVER + (index & 7);
}

GLenum stencil_op(SceGxmStencilOp op) {
    static const GLenum ops[] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return ops[op & 7];
}

GLenum primitive_mode(SceGxmPrimitiveType type) {
    switch (type) {
    case SCE_GXM_PRIMITIVE_LINES: return GL_LINES;
    case SCE_GXM_PRIMITIVE_POINTS: return GL_POINTS;
    case SCE_GXM_PRIMITIVE_TRIANGLE_STRIP: return GL_TRIANGLE_STRIP;
    case SCE_GXM_PRIMITIVE_TRIANGLE_FAN: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}

GLenum attribute_type(SceGxmAttributeFormat format) {
    switch (format) {
    case SCE_GXM_ATTRIBUTE_FORMAT_U8:
    case SCE_GXM_ATTRIBUTE_FORMAT_U8N: return GL_UNSIGNED_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_S8:
    case SCE_GXM_ATTRIBUTE_FORMAT_S8N: return GL_BYTE;
    case SCE_GXM_ATTRIBUTE_FORMAT_U16:
    case SCE_GXM_ATTRIBUTE_FORMAT_U16N: return GL_UNSIGNED_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_S16:
    case SCE_GXM_ATTRIBUTE_FORMAT_S16N: return GL_SHORT;
    case SCE_GXM_ATTRIBUTE_FORMAT_F16: return GL_HALF_FLOAT;
    case SCE_GXM_ATTRIBUTE_FORMAT_F32: return GL_FLOAT;
    case SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED: return GL_INT;
    default: return GL_UNSIGNED_BYTE;
    }
}

bool attribute_normalized(SceGxmAttributeFormat format) {
    return format == SCE_GXM_ATTRIBUTE_FORMAT_U8N || format == SCE_GXM_ATTRIBUTE_FORMAT_S8N
        || format == SCE_GXM_ATTRIBUTE_FORMAT_U16N || format == SCE_GXM_ATTRIBUTE_FORMAT_S16N;
}

// std140 blocks at bindings 2 and 3 (shader::RenderVertUniformBlock and
// RenderFragUniformBlock in Vita3K).
struct RenderVertInfo {
    float viewport_flip[4];
    float viewport_flag;
    float screen_width;
    float screen_height;
    float z_offset;
    float z_scale;
    float pad[3];
};
struct RenderFragInfo {
    float back_disabled;
    float front_disabled;
    float writing_mask;
    float use_raw_image;
    float res_multiplier;
    float is_srgb;
    float surface_lod;
    uint32_t surface_mask;
};
struct RenderFragViewInfo {
    RenderFragInfo render;
    alignas(16) float view_region[4];
};
static_assert(offsetof(RenderFragViewInfo, view_region) == 32);

// ---- GL bring-up -------------------------------------------------------------

bool gl_ready() {
    if (!g_gl_tried) {
        g_gl_tried = true;
        if (!video_gles3()) {
            GXM_LOG("no OpenGL ES 3.1: nothing will be drawn\n");
        } else if (dcgl::load(video_gl_proc)) {
            g_gl_ok = true;
            if (env_flag("DCRT_DISCARD_DEPTH")) {
                g_invalidate_framebuffer = reinterpret_cast<PFNGLINVALIDATEFRAMEBUFFERPROC>(
                    video_gl_proc("glInvalidateFramebuffer"));
                GXM_LOG("transient depth/stencil discard %s\n", g_invalidate_framebuffer ? "enabled" : "unavailable");
            }
            glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &g_ubo_align);
            GLint vssbo = 0, maxubo = 0;
            glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &vssbo);
            glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &maxubo);
            const char *ext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
            // S3TC (BC1-3) textures upload compressed when the driver can
            // sample them (DCRT_S3TC=0: always decode on the CPU).
            dcgxm::g_s3tc = ext && std::strstr(ext, "GL_EXT_texture_compression_s3tc")
                && (!std::getenv("DCRT_S3TC") || env_flag("DCRT_S3TC"));
            GXM_LOG("S3TC textures: %s\n", dcgxm::g_s3tc ? "uploaded compressed" : "decoded on the CPU");
            const char *want_fetch = std::getenv("DCRT_FB_FETCH");
            const bool fetch_off = want_fetch && want_fetch[0] == '0';
            g_fb_fetch = ext && std::strstr(ext, "GL_EXT_shader_framebuffer_fetch") && !fetch_off;
            // The Mali-G31 driver (O30S) has only ARM's version, which reads
            // gl_LastFragColorARM instead of an inout colour output.
            // ARM's fetch is correct but costs the Mali-G31 about 130 ms a
            // frame at character select, so by default in-shader blends are
            // turned into GL blending instead (DCRT_FB_FETCH=arm uses ARM's
            // fetch, DCRT_FB_FETCH=0 blends against black).
            const bool want_arm = want_fetch && !std::strcmp(want_fetch, "arm");
            if (!g_fb_fetch && ext && std::strstr(ext, "GL_ARM_shader_framebuffer_fetch") && want_arm) {
                g_fb_fetch = true;
                g_fb_fetch_arm = true;
            } else if (!g_fb_fetch && !fetch_off) {
                g_fb_fetch = true;
                g_fb_blend = true;
            }
            GXM_LOG("renderer ready (UBO align %d, max UBO %d bytes, vertex SSBOs %d, framebuffer fetch %s)\n",
                g_ubo_align, maxubo, vssbo,
                g_fb_fetch_arm ? "yes (ARM)" : g_fb_blend ? "emulated with GL blending" : g_fb_fetch ? "yes" : "no");
        }
    }
    return g_gl_ok;
}

void (*g_display_cb)(const void *);

// ---- scene and draw ------------------------------------------------------------

void set_default_region_clip_and_viewport(Context *ctx, uint32_t x_max, uint32_t y_max) {
    ctx->viewport_offset[0] = 0.5f * (1.0f + x_max);
    ctx->viewport_offset[1] = 0.5f * (1.0f + y_max);
    ctx->viewport_offset[2] = 0.5f;
    ctx->viewport_scale[0] = 0.5f * (1.0f + x_max);
    ctx->viewport_scale[1] = -0.5f * (1.0f + y_max);
    ctx->viewport_scale[2] = 0.5f;
    ctx->clip_min[0] = ctx->clip_min[1] = 0;
    ctx->clip_max[0] = x_max;
    ctx->clip_max[1] = y_max;
    ctx->region_clip_mode = SCE_GXM_REGION_CLIP_OUTSIDE;
}

void write_back(const Surface &s) {
    if (s.gl_width != s.width || s.gl_height != s.height)
        return; // drawn at another size (DCRT_RES_SCALE)
    if (gxm::get_base_format(static_cast<SceGxmColorFormat>(s.format)) != SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8)
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(s.stride));
    glReadPixels(0, 0, static_cast<GLsizei>(s.width), static_cast<GLsizei>(s.height), GL_RGBA,
        GL_UNSIGNED_BYTE, gptr<void>(s.address));
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    gl_cache_reset();
}


// ---- GL state cache --------------------------------------------------------
// draw() sets its whole state on every draw; with ~600 draws a frame the
// repeated calls cost the Mali driver time. These skip a call that would
// not change anything. Anything else that changes GL state (presenting,
// surface setup, probes) calls gl_cache_reset(). DCRT_GL_CACHE=0: off.
struct GlCache {
    int caps[5] = { -1, -1, -1, -1, -1 }; // blend, depth, stencil, scissor, cull
    GLint viewport[4] = { -1, -1, -1, -1 }, scissor[4] = { -1, -1, -1, -1 };
    GLenum blend_eq[2] = { 0, 0 }, blend_f[4] = { 0, 0, 0, 0 };
    int color_mask = -1, depth_mask = -1;
    GLenum depth_func = 0, cull = 0;
    GLuint program = ~0u, fbo = ~0u;
    GLenum st_op[3] = { 0, 0, 0 }, st_func = 0;
    GLint st_ref = -1;
    GLuint st_cmask = ~0u, st_wmask = ~0u;
    bool depth_range = false;
};
GlCache g_glc;
const bool g_gl_cache = !std::getenv("DCRT_GL_CACHE") || env_flag("DCRT_GL_CACHE");
void gl_cache_reset() { g_glc = GlCache{}; }
int cap_slot(GLenum cap) {
    switch (cap) {
    case GL_BLEND: return 0;
    case GL_DEPTH_TEST: return 1;
    case GL_STENCIL_TEST: return 2;
    case GL_SCISSOR_TEST: return 3;
    case GL_CULL_FACE: return 4;
    default: return -1;
    }
}
void c_glEnable(GLenum cap) {
    const int i = cap_slot(cap);
    if (g_gl_cache && i >= 0 && g_glc.caps[i] == 1) return;
    if (i >= 0) g_glc.caps[i] = 1;
    glEnable(cap);
}
void c_glDisable(GLenum cap) {
    const int i = cap_slot(cap);
    if (g_gl_cache && i >= 0 && g_glc.caps[i] == 0) return;
    if (i >= 0) g_glc.caps[i] = 0;
    glDisable(cap);
}
void c_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    GLint *v = g_glc.viewport;
    if (g_gl_cache && v[0] == x && v[1] == y && v[2] == w && v[3] == h) return;
    v[0] = x; v[1] = y; v[2] = w; v[3] = h;
    glViewport(x, y, w, h);
}
void c_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    GLint *v = g_glc.scissor;
    if (g_gl_cache && v[0] == x && v[1] == y && v[2] == w && v[3] == h) return;
    v[0] = x; v[1] = y; v[2] = w; v[3] = h;
    glScissor(x, y, w, h);
}
void c_glBlendEquationSeparate(GLenum a, GLenum b) {
    if (g_gl_cache && g_glc.blend_eq[0] == a && g_glc.blend_eq[1] == b) return;
    g_glc.blend_eq[0] = a; g_glc.blend_eq[1] = b;
    glBlendEquationSeparate(a, b);
}
void c_glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) {
    GLenum *f = g_glc.blend_f;
    if (g_gl_cache && f[0] == a && f[1] == b && f[2] == c && f[3] == d) return;
    f[0] = a; f[1] = b; f[2] = c; f[3] = d;
    glBlendFuncSeparate(a, b, c, d);
}
void c_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    const int m = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
    if (g_gl_cache && g_glc.color_mask == m) return;
    g_glc.color_mask = m;
    glColorMask(r, g, b, a);
}
void c_glDepthMask(GLboolean m) {
    if (g_gl_cache && g_glc.depth_mask == (m ? 1 : 0)) return;
    g_glc.depth_mask = m ? 1 : 0;
    glDepthMask(m);
}
void c_glDepthFunc(GLenum f) {
    if (g_gl_cache && g_glc.depth_func == f) return;
    g_glc.depth_func = f;
    glDepthFunc(f);
}
void c_glCullFace(GLenum f) {
    if (g_gl_cache && g_glc.cull == f) return;
    g_glc.cull = f;
    glCullFace(f);
}
void c_glUseProgram(GLuint p) {
    if (g_gl_cache && g_glc.program == p) return;
    g_glc.program = p;
    glUseProgram(p);
}
void c_glBindFramebuffer(GLenum t, GLuint f) {
    if (g_gl_cache && g_glc.fbo == f) return;
    g_glc.fbo = f;
    glBindFramebuffer(t, f);
}
void c_glDepthRangef(GLfloat n, GLfloat f) {
    if (g_gl_cache && g_glc.depth_range) return; // draw() always sets 0..1
    g_glc.depth_range = true;
    glDepthRangef(n, f);
}
void c_glStencilOpSeparate(GLenum face, GLenum a, GLenum b, GLenum c) {
    GLenum *o = g_glc.st_op;
    if (g_gl_cache && o[0] == a && o[1] == b && o[2] == c) return;
    o[0] = a; o[1] = b; o[2] = c;
    glStencilOpSeparate(face, a, b, c);
}
void c_glStencilFuncSeparate(GLenum face, GLenum f, GLint ref, GLuint mask) {
    if (g_gl_cache && g_glc.st_func == f && g_glc.st_ref == ref && g_glc.st_cmask == mask) return;
    g_glc.st_func = f; g_glc.st_ref = ref; g_glc.st_cmask = mask;
    glStencilFuncSeparate(face, f, ref, mask);
}
void c_glStencilMaskSeparate(GLenum face, GLuint mask) {
    if (g_gl_cache && g_glc.st_wmask == mask) return;
    g_glc.st_wmask = mask;
    glStencilMaskSeparate(face, mask);
}

constexpr GLuint BATCH_ID_LOCATION = 15; // see draw batching below

// Points the vertex program's attributes at the uploaded streams. With
// id_buffer, also the per-vertex draw number of a batch (BATCH_ID_LOCATION).
uint32_t enabled_attribs;
void bind_vertex_attributes(const VertexProgram &vp, const bool *has_stream, const GLuint *stream_buffer,
    const size_t *stream_offset, GLuint id_buffer, size_t id_offset) {
    uint32_t now_enabled = 0;
    for (const SceGxmVertexAttribute &a : vp.attributes) {
        auto info_it = vp.attribute_infos.find(a.regIndex);
        if (info_it == vp.attribute_infos.end() || a.streamIndex >= vp.streams.size() || !has_stream[a.streamIndex])
            continue;
        const shader::usse::AttributeInformation &info = info_it->second;
        const SceGxmVertexStream &stream = vp.streams[a.streamIndex];
        const SceGxmAttributeFormat format = static_cast<SceGxmAttributeFormat>(a.format);
        GLenum type = attribute_type(format);
        bool integral = false;
        uint32_t components = a.componentCount;
        uint32_t array_size = 1, element_size = 0;
        if (info.regformat) {
            components = info.component_count;
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8:
            case SCE_GXM_PARAMETER_TYPE_S8:
            case SCE_GXM_PARAMETER_TYPE_C10:
                type = GL_UNSIGNED_BYTE;
                break;
            case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16:
            case SCE_GXM_PARAMETER_TYPE_F16:
                type = GL_UNSIGNED_SHORT;
                break;
            default:
                type = GL_UNSIGNED_INT;
                break;
            }
            integral = true;
            if (info.gxm_type == SCE_GXM_PARAMETER_TYPE_C10)
                components = (components * 10 + 7) / 8;
            if (components > 4) {
                array_size = (components + 3) / 4;
                element_size = 4 * gxm::attribute_format_size(format);
                components = 4;
            }
        } else {
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8:
            case SCE_GXM_PARAMETER_TYPE_S8:
            case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16:
            case SCE_GXM_PARAMETER_TYPE_U32:
            case SCE_GXM_PARAMETER_TYPE_S32:
                integral = true;
                break;
            default:
                break;
            }
        }
        glBindBuffer(GL_ARRAY_BUFFER, stream_buffer[a.streamIndex]);
        for (uint32_t i = 0; i < array_size; i++) {
            const GLuint location = info.location + i;
            const void *offset = reinterpret_cast<const void *>(stream_offset[a.streamIndex] + a.offset + i * element_size);
            if (integral || format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED)
                glVertexAttribIPointer(location, static_cast<GLint>(components), type, stream.stride, offset);
            else
                glVertexAttribPointer(location, static_cast<GLint>(components), type,
                    attribute_normalized(format) ? GL_TRUE : GL_FALSE, stream.stride, offset);
            glEnableVertexAttribArray(location);
            if (location < 32)
                now_enabled |= 1u << location;
        }
    }
    if (id_buffer) {
        glBindBuffer(GL_ARRAY_BUFFER, id_buffer);
        glVertexAttribPointer(BATCH_ID_LOCATION, 1, GL_FLOAT, GL_FALSE, 4, reinterpret_cast<const void *>(id_offset));
        glEnableVertexAttribArray(BATCH_ID_LOCATION);
        now_enabled |= 1u << BATCH_ID_LOCATION;
    }
    for (GLuint i = 0; i < 32; i++) {
        if ((enabled_attribs & ~now_enabled) & (1u << i))
            glDisableVertexAttribArray(i);
    }
    enabled_attribs = now_enabled;
}


// ---- draw batching ----------------------------------------------------------
// The game draws its 2D characters as hundreds of small sprite draws a frame
// (~600 at character select), and each GL draw costs the O30S ~0.2 ms of
// CPU. Consecutive draws that differ only in their vertex data and vertex
// uniforms are merged into one GL draw: the vertex shader gets an array of
// each draw's uniforms and a per-vertex draw number (BATCH_ID_LOCATION).
// DCRT_BATCH=0 turns it off.
const bool g_batch_on = !std::getenv("DCRT_BATCH") || env_flag("DCRT_BATCH");
uint32_t g_batched_draws, g_batch_flushes; // since the last stats line
// Why draws did not join the open batch (TRACE_GXM stats).
enum { BRK_UNBATCHABLE, BRK_NONE_OPEN, BRK_VP, BRK_FULL, BRK_TARGET, BRK_FP, BRK_STATE, BRK_SURF, BRK_PRIM,
    BRK_TEX, BRK_FUNI, BRK_STREAMS, BRK_N };
const char *const g_brk_names[BRK_N] = {"unbatchable", "first", "vertex program", "full", "target",
    "fragment program", "state", "surfaces", "primitive", "textures", "fragment uniforms", "streams"};
uint32_t g_brk[BRK_N];
size_t g_key_seg[16]; // segment ends of the last batch_key
std::unordered_map<uint64_t, uint32_t> g_brk_pairs; // (reason<<56 | vp<<28 | fp) -> count

// Multi-texture batching: sprite draws with a one-texture fragment shader
// often alternate between a few textures (about 130 switches a frame in the
// intro's montage), which broke every batch. Such draws share a batch with
// up to MT_SLOTS textures, bound to spare units; each vertex carries its
// texture slot and the fragment shader picks the sampler. DCRT_MULTITEX=0
// turns it off.
const bool g_multitex = !std::getenv("DCRT_MULTITEX") || env_flag("DCRT_MULTITEX");
constexpr int MT_SLOTS = 8;
constexpr int MT_ID_SHIFT = 10; // dc_id = draw | slot << 10
// The slot of a draw that samples no texture: sampling gives white (1.0).
constexpr int MT_WHITE = MT_SLOTS;

// Fragment programs that equal another program's sampling white. Odin
// Sphere draws its plain-colour sprites (frag_e15de529: colour, then the
// game's blend) between its textured ones (frag_6f3be934: texture times
// colour, then the same blend); such a draw joins the textured batch with
// the white slot instead of breaking it. DCRT_WHITE_ALIAS=0 turns it off.
const bool g_white_alias = !std::getenv("DCRT_WHITE_ALIAS") || env_flag("DCRT_WHITE_ALIAS");
bool white_alias(const FragmentProgram &plain, const FragmentProgram &textured) {
    return g_white_alias && plain.program->binary_guid == 0xe15de529u &&
        textured.program->binary_guid == 0x6f3be934u && !plain.textures_used.any() &&
        plain.has_blend == textured.has_blend &&
        (!plain.has_blend || !std::memcmp(&plain.blend, &textured.blend, sizeof plain.blend));
}

// The units of the slots: the shader's own unit first, then spare ones.
void multitex_units(int unit, int out[MT_SLOTS]) {
    out[0] = unit;
    int n = 1;
    for (int u = 8; u < 16 && n < MT_SLOTS; u++)
        if (u != unit)
            out[n++] = u;
    for (int u = 0; u < 8 && n < MT_SLOTS; u++)
        if (u != unit)
            out[n++] = u;
}

// Rewrites a fragment shader's one sampler into MT_SLOTS samplers chosen by
// the flat dc_tex input. Empty when the shader has an unexpected shape.
std::string multitex_rewrite(const std::string &src, int unit) {
    if (unit < 0 || src.find("location = 15)") != std::string::npos)
        return {};
    std::smatch m;
    static const std::regex decl(R"(layout\(binding = (\d+)\) uniform ((?:\w+ )?)(sampler2D) (\w+);)");
    if (!std::regex_search(src, m, decl) || std::stoi(m[1].str()) != unit)
        return {};
    {
        std::string rest = m.suffix().str();
        if (std::regex_search(rest, decl)) // more than one sampler
            return {};
    }
    const std::string name = m[4].str(), prec = m[2].str();
    int units[MT_SLOTS];
    multitex_units(unit, units);
    std::string decls;
    for (int k = 0; k < MT_SLOTS; k++)
        decls += "layout(binding = " + std::to_string(units[k]) + ") uniform " + prec + "sampler2D " + name + "_"
            + std::to_string(k) + ";\n";
    decls += "layout(location = 15) flat in highp int dc_tex;\n";
    std::string head = m.prefix().str() + decls;
    std::string body = m.suffix().str();
    std::string out;
    std::set<std::string> used;
    size_t at = 0;
    for (;;) {
        const size_t n = body.find(name, at);
        if (n == std::string::npos)
            break;
        const size_t after = n + name.size();
        if (after < body.size() && (std::isalnum(static_cast<unsigned char>(body[after])) || body[after] == '_')) {
            out += body.substr(at, after - at);
            at = after;
            continue;
        }
        // The call around it: fn(name, ...).
        size_t open = n;
        while (open > 0 && body[open - 1] == ' ')
            open--;
        if (open == 0 || body[open - 1] != '(')
            return {};
        open--;
        size_t fs = open;
        while (fs > 0 && (std::isalnum(static_cast<unsigned char>(body[fs - 1])) || body[fs - 1] == '_'))
            fs--;
        if (fs == open || fs < at)
            return {};
        int depth = 0;
        size_t close = std::string::npos;
        for (size_t i = open; i < body.size(); i++) {
            if (body[i] == '(')
                depth++;
            else if (body[i] == ')' && --depth == 0) {
                close = i;
                break;
            }
        }
        if (close == std::string::npos)
            return {};
        const std::string fn = body.substr(fs, open - fs), rest = body.substr(after, close - after);
        // A helper per sampling function that branches on dc_tex: a chain
        // of ?: let the compiler sample all slots for every pixel.
        static const char *const known[] = {"texture", "textureLod", "textureGrad", "texelFetch", "textureSize",
            "textureProj", "textureProjLod"};
        if (std::find(std::begin(known), std::end(known), fn) == std::end(known))
            return {};
        used.insert(fn);
        out += body.substr(at, fs - at) + "dc_" + fn + "(" + (rest.size() > 1 && rest[0] == ',' ? rest.substr(1) : rest) + ")";
        at = close + 1;
    }
    out += body.substr(at);
    // Overloads for the sampler2D forms the translator writes.
    struct Sig { const char *fn, *ret, *params, *args; };
    static const Sig sigs[] = {
        {"texture", "vec4", "highp vec2 c", "c"},
        {"texture", "vec4", "highp vec2 c, float b", "c, b"},
        {"textureLod", "vec4", "highp vec2 c, float l", "c, l"},
        {"textureGrad", "vec4", "highp vec2 c, vec2 x, vec2 y", "c, x, y"},
        {"texelFetch", "vec4", "ivec2 c, int l", "c, l"},
        {"textureSize", "ivec2", "int l", "l"},
        {"textureProj", "vec4", "highp vec3 c", "c"},
        {"textureProj", "vec4", "highp vec4 c", "c"},
        {"textureProjLod", "vec4", "highp vec3 c, float l", "c, l"},
        {"textureProjLod", "vec4", "highp vec4 c, float l", "c, l"},
    };
    std::string helpers;
    for (const Sig &g : sigs) {
        if (!used.count(g.fn))
            continue;
        helpers += std::string(g.ret) + " dc_" + g.fn + "(" + g.params + ")\n{\n    switch (dc_tex) {\n";
        for (int k = 0; k < MT_SLOTS; k++)
            helpers += "    case " + std::to_string(k) + ": return " + g.fn + "(" + name + "_" + std::to_string(k) + ", "
                + g.args + ");\n";
        // MT_WHITE: a draw that samples no texture.
        helpers += std::string("    default: return ") + (std::string(g.ret) == "vec4" ? "vec4(1.0)"
            : std::string(g.fn) + "(" + name + "_0, " + g.args + ")") + ";\n";
        helpers += "    }\n}\n";
    }
    return head + helpers + out;
}

struct Batch {
    bool open = false;
    bool mt = false;  // multi-texture batch
    int mt_unit = 0;  // the fragment shader's own unit
    int ntex = 0;
    SceGxmTexture tex[MT_SLOTS] = {};
    std::vector<uint8_t> key;
    VertexProgram *vp = nullptr;
    FragmentProgram *fp = nullptr;
    uint32_t vecs = 0;      // vec4s of vertex uniforms per draw
    uint32_t max_draws = 0; // fits the uniform array
    uint32_t draws = 0;
    uint32_t vertices = 0;
    std::vector<uint8_t> uniforms;
    std::vector<uint8_t> streams[SCE_GXM_MAX_VERTEX_STREAMS];
    bool has_stream[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    std::vector<float> ids;
    std::vector<uint32_t> indices;
};
Batch g_batch;
std::vector<uint8_t> g_batch_blob;

// The shader with vertexData.buffer0 turned into an array over the batch.
GLuint vertex_shader_batched(VertexProgram &vp) {
    if (vp.batch_shader || vp.batch_failed)
        return vp.batch_shader;
    vp.batch_failed = true;
    DcShaderHints hints{};
    hints.attributes = reinterpret_cast<const DcVertexAttribute *>(vp.attributes.data());
    hints.attribute_count = static_cast<unsigned>(vp.attributes.size());
    std::string src = translate(vp.program, hints, "vert");
    std::smatch m;
    static const std::regex block(R"(uniform vertexDataType\s*\{\s*vec4 buffer0\[(\d+)\];\s*\} vertexData;)");
    if (src.empty() || !std::regex_search(src, m, block) || src.find("location = 15)") != std::string::npos)
        return 0;
    const uint32_t n = static_cast<uint32_t>(std::stoul(m[1].str()));
    if (!n)
        return 0;
    const uint32_t k = std::min<uint32_t>(128, 16384u / (16u * n));
    if (k < 2)
        return 0;
    src = m.prefix().str() + "uniform vertexDataType\n{\n    vec4 buffer0[" + std::to_string(n * k)
        + "];\n} vertexData;\nlayout(location = 15) in float dc_id;\nlayout(location = 15) flat out highp int dc_tex;\nint dc_base;"
        + m.suffix().str();
    src = std::regex_replace(src, std::regex(R"(vertexData\.buffer0\[)"), "vertexData.buffer0[dc_base + ");
    const size_t main_at = src.find("void main()");
    const size_t brace = main_at == std::string::npos ? main_at : src.find('{', main_at);
    if (brace == std::string::npos)
        return 0;
    src.insert(brace + 1, "\n    int dc_v = int(dc_id + 0.5);\n    dc_tex = dc_v >> " + std::to_string(MT_ID_SHIFT)
        + ";\n    dc_base = (dc_v & " + std::to_string((1 << MT_ID_SHIFT) - 1) + ") * " + std::to_string(n) + ";");
    vp.batch_shader = compile(GL_VERTEX_SHADER, src, "batched vertex");
    if (vp.batch_shader) {
        vp.batch_failed = false;
        vp.batch_vecs = n;
        vp.batch_max = k;
        GXM_LOG("vert_%08x: batched version, %u uniform vec4s, up to %u draws\n", vp.program->binary_guid, n, k);
    }
    return vp.batch_shader;
}

// Draws that can join a batch: default uniform buffer only, no instanced
// streams, and primitives that can be emitted as a triangle list.
bool batchable(const VertexProgram &vp, SceGxmPrimitiveType prim) {
    if (!g_batch_on || vp.batch_failed)
        return false;
    if (prim != SCE_GXM_PRIMITIVE_TRIANGLES && prim != SCE_GXM_PRIMITIVE_TRIANGLE_FAN)
        return false;
    const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
    if (!vp.uniforms.total || vp.uniforms.offsets[def] != 0 || align(vp.uniforms.sizes[def], 4u) != vp.uniforms.total)
        return false;
    for (const SceGxmVertexStream &st : vp.streams)
        if (gxm::is_stream_instancing(static_cast<SceGxmIndexSource>(st.indexSource)))
            return false;
    return true;
}

// Everything that must be equal for two draws to share a GL draw.
// as_fp / as_tex: the key of the draw drawn with that fragment program and a
// texture of that format instead (see white_alias).
void batch_key(const Context *ctx, const FragmentProgram &fp, SceGxmPrimitiveType prim, bool mt, std::vector<uint8_t> &key,
    FragmentProgram *as_fp = nullptr, const SceGxmTexture *as_tex = nullptr) {
    key.clear();
    auto add = [&](const void *p, size_t n) {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        key.insert(key.end(), b, b + n);
    };
    add(&ctx->target, sizeof ctx->target);
    g_key_seg[0] = key.size(); // BRK_TARGET
    add(&ctx->vertex_program, sizeof ctx->vertex_program);
    FragmentProgram *const fragment_program = as_fp ? as_fp : ctx->fragment_program;
    add(&fragment_program, sizeof fragment_program);
    g_key_seg[1] = key.size(); // BRK_FP
    add(&ctx->cull_mode, static_cast<size_t>(reinterpret_cast<const uint8_t *>(&ctx->in_scene)
        - reinterpret_cast<const uint8_t *>(&ctx->cull_mode)));
    g_key_seg[2] = key.size(); // BRK_STATE
    add(&ctx->has_color, sizeof ctx->has_color);
    add(&ctx->color, sizeof ctx->color);
    add(&ctx->has_depth, sizeof ctx->has_depth);
    add(&ctx->depth, sizeof ctx->depth);
    g_key_seg[3] = key.size(); // BRK_SURF
    add(&prim, sizeof prim);
    g_key_seg[4] = key.size(); // BRK_PRIM
    if (mt) {
        // Any texture of the same format (the shader depends on it).
        const uint32_t f = static_cast<uint32_t>(gxm::get_format(as_tex ? *as_tex : ctx->textures[fp.single_unit]))
            | 0x80000000u;
        add(&f, sizeof f);
    } else {
        for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++)
            if (fp.textures_used[i])
                add(&ctx->textures[i], sizeof ctx->textures[i]);
    }
    g_key_seg[5] = key.size(); // BRK_TEX
    const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
    if (ctx->fragment_default && fp.uniforms.offsets[def] != static_cast<uint32_t>(-1))
        add(ctx->fragment_default, std::min<size_t>(fp.uniforms.sizes[def] * 4, UNIFORM_BYTES));
    g_key_seg[6] = key.size(); // BRK_FUNI
    uint32_t mask = 0;
    for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++)
        if (ctx->stream_data[i])
            mask |= 1u << i;
    add(&mask, sizeof mask);
}

// Adds one draw's uniforms, vertices and indices to the open batch.
void batch_append(const Context *ctx, SceGxmPrimitiveType prim, SceGxmIndexFormat index_format, const void *indices,
    uint32_t index_count, int slot = 0) {
    Batch &b = g_batch;
    const VertexProgram &vp = *b.vp;
    const bool u16 = index_format == SCE_GXM_INDEX_FORMAT_U16;
    auto idx = [&](uint32_t k) -> uint32_t {
        return u16 ? static_cast<const uint16_t *>(indices)[k] : static_cast<const uint32_t *>(indices)[k];
    };
    uint32_t max_index = 0;
    for (uint32_t k = 0; k < index_count; k++)
        max_index = std::max(max_index, idx(k));
    const uint32_t vc = max_index + 1, base = b.vertices, id = b.draws;

    const size_t ubytes = static_cast<size_t>(b.vecs) * 16;
    const size_t uat = b.uniforms.size();
    b.uniforms.resize(uat + ubytes, 0);
    if (ctx->vertex_default)
        std::memcpy(b.uniforms.data() + uat, ctx->vertex_default,
            std::min<size_t>(ubytes, vp.uniforms.sizes[SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX] * 4));

    size_t need[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    for (const SceGxmVertexAttribute &a : vp.attributes) {
        if (a.streamIndex >= vp.streams.size())
            continue;
        const size_t attr_size = gxm::attribute_format_size(static_cast<SceGxmAttributeFormat>(a.format)) * a.componentCount;
        need[a.streamIndex] = std::max(need[a.streamIndex],
            a.offset + static_cast<size_t>(max_index) * vp.streams[a.streamIndex].stride + attr_size);
    }
    for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS && i < vp.streams.size(); i++) {
        if (!need[i] || !ctx->stream_data[i])
            continue;
        b.has_stream[i] = true;
        const size_t stride = vp.streams[i].stride;
        std::vector<uint8_t> &st = b.streams[i];
        const size_t at = static_cast<size_t>(base) * stride;
        st.resize(std::max(at + std::max(need[i], static_cast<size_t>(vc) * stride), st.size()), 0);
        std::memcpy(st.data() + at, ctx->stream_data[i], need[i]);
    }
    b.ids.insert(b.ids.end(), vc, static_cast<float>(id | (static_cast<uint32_t>(slot) << MT_ID_SHIFT)));
    if (prim == SCE_GXM_PRIMITIVE_TRIANGLE_FAN) {
        for (uint32_t k = 1; k + 1 < index_count; k++) {
            b.indices.push_back(base + idx(0));
            b.indices.push_back(base + idx(k));
            b.indices.push_back(base + idx(k + 1));
        }
    } else {
        for (uint32_t k = 0; k < index_count; k++)
            b.indices.push_back(base + idx(k));
    }
    b.vertices += vc;
    b.draws++;
}

void pack_upload();
// Draws the open batch with the GL state its first draw set up.
void batch_flush() {
    Batch &b = g_batch;
    if (!b.open)
        return;
    b.open = false;
    if (b.draws && !b.indices.empty()) {
        ProfTimer pt(PROF_GL_DRAW);
        auto tm = std::chrono::steady_clock::now();
        pack_upload(); // the first draw's fragment uniforms
        std::vector<uint8_t> &blob = g_batch_blob;
        blob.clear();
        auto put = [&](const void *p, size_t n, size_t al, size_t block_size = 4) {
            const size_t at = align(blob.size(), al);
            blob.resize(at, 0);
            if (n) {
                const auto *bytes = static_cast<const uint8_t *>(p);
                blob.insert(blob.end(), bytes, bytes + n);
            }
            blob.resize(at + std::max(n, block_size), 0);
            return at;
        };
        // The bound range must cover the whole uniform array of the shader.
        const size_t u_size = static_cast<size_t>(b.vecs) * 16 * b.max_draws;
        const size_t u_at = put(b.uniforms.data(), b.uniforms.size(), static_cast<size_t>(std::max(g_ubo_align, 16)),
            u_size);
        size_t s_at[SCE_GXM_MAX_VERTEX_STREAMS] = {};
        GLuint s_buf[SCE_GXM_MAX_VERTEX_STREAMS] = {};
        for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++)
            if (b.has_stream[i])
                s_at[i] = put(b.streams[i].data(), b.streams[i].size(), 16);
        const size_t id_at = put(b.ids.data(), b.ids.size() * 4, 16);
        // 16-bit indices when they fit, and the index range given to GL:
        // without it the Mali driver reads every index to find the range.
        static const bool range_draws = !std::getenv("DCRT_RANGE_DRAWS") || env_flag("DCRT_RANGE_DRAWS");
        const bool i16 = range_draws && b.vertices <= 65536;
        static std::vector<uint16_t> i16s;
        size_t i_at;
        if (i16) {
            i16s.resize(b.indices.size());
            for (size_t k = 0; k < b.indices.size(); k++)
                i16s[k] = static_cast<uint16_t>(b.indices[k]);
            i_at = put(i16s.data(), i16s.size() * 2, 16);
        } else {
            i_at = put(b.indices.data(), b.indices.size() * 4, 16);
        }
        prof_mark(PROF_F_PACK, tm);
        const GLuint buf = g_vertex_ring.take_buffer();
        glBindBuffer(GL_ARRAY_BUFFER, buf);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(blob.size()), blob.data(), GL_STREAM_DRAW);
        g_vertex_ring.retire(buf);
        prof_mark(PROF_F_UPLOAD, tm);
        for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++)
            s_buf[i] = buf;
        glBindBufferRange(GL_UNIFORM_BUFFER, 0, buf, static_cast<GLintptr>(u_at), static_cast<GLsizeiptr>(u_size));
        bind_vertex_attributes(*b.vp, b.has_stream, s_buf, s_at, buf, id_at);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
        prof_mark(PROF_F_SETUP, tm);
        if (range_draws)
            glDrawRangeElements(GL_TRIANGLES, 0, b.vertices ? b.vertices - 1 : 0, static_cast<GLsizei>(b.indices.size()),
                i16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, reinterpret_cast<const void *>(i_at));
        else
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(b.indices.size()), GL_UNSIGNED_INT,
                reinterpret_cast<const void *>(i_at));
        prof_mark(PROF_F_DRAW, tm);
        g_batched_draws += b.draws;
        g_batch_flushes++;
    }
    b.draws = b.vertices = 0;
    b.uniforms.clear();
    b.ids.clear();
    b.indices.clear();
    for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++) {
        b.streams[i].clear();
        b.has_stream[i] = false;
    }
}

int draw(Context *ctx, SceGxmPrimitiveType prim, SceGxmIndexFormat index_format, const void *indices,
    uint32_t index_count) {
    if (!ctx || !indices)
        return ERR_INVALID_POINTER;
    if (!ctx->in_scene)
        return ERR_NOT_WITHIN_SCENE;
    if (!ctx->vertex_program || !ctx->fragment_program)
        return ERR_NULL_PROGRAM;
    Surface *target = ctx->target;
    if (!target || !index_count)
        return 0;
    target->writes++;

    VertexProgram &vp = *ctx->vertex_program;
    FragmentProgram &fp = *ctx->fragment_program;
    static const bool direct_display = env_flag("DCRT_DIRECT_DISPLAY_VIEW") && g_surface_view &&
        !env_flag("DCRT_TEX_DUMMY") && !env_flag("DCRT_SIMPLE_FS") && !env_flag("DCRT_SIMPLE_VS");
    const Surface *view_source = nullptr;
    PixelView view_pixels{};
    // Odin's final pass only samples unit 0. Keep its translated shader and
    // depth/blend state, remapping the texture coordinates to the atlas view.
    if (direct_display && vp.program->binary_guid == 0xef188c6fu && fp.program->binary_guid == 0x425c6b43u &&
        target->width == 960 && target->height == 544 && fp.textures_used.count() == 1 && fp.textures_used[0]) {
        const SceGxmTexture &texture = ctx->textures[0];
        const SurfaceView view = find_sampled_surface(texture);
        if (view.surface && view.surface != target && view.surface->texture &&
            color_internal_format(view.surface->format) == GL_RGBA8 &&
            gxm::get_format(texture) == SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR &&
            texture.uaddr_mode == SCE_GXM_TEXTURE_ADDR_CLAMP && texture.vaddr_mode == SCE_GXM_TEXTURE_ADDR_CLAMP &&
            gxm::get_width(texture) == 960 && gxm::get_height(texture) == 544) {
            view_pixels = scaled_view(view, 960, 544);
            if (view_pixels.x + view_pixels.width <= view.surface->gl_width &&
                view_pixels.y + view_pixels.height <= view.surface->gl_height)
                view_source = view.surface;
        }
    }
    bool batch_ok = !view_source && batchable(vp, prim);
    if (batch_ok && g_surface_view) {
        for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
            uint32_t x, y;
            if (fp.textures_used[i] && strided_surface_view(ctx->textures[i], *target, x, y)) {
                // Earlier draws must be submitted before copying the target.
                batch_ok = false;
                break;
            }
        }
    }
    static std::vector<uint8_t> key;
    if (fp.single_unit == -2) {
        int n = 0, u = -1;
        for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++)
            if (fp.textures_used[i]) {
                n++;
                u = i;
            }
        fp.single_unit = n == 1 ? u : -1;
    }
    bool mt = batch_ok && g_multitex && fp.single_unit >= 0 && !fp.mt_failed;
    if (mt && !vertex_shader_batched(vp))
        mt = false;
    if (mt && !fragment_shader(fp, *ctx, true))
        mt = false;
    if (batch_ok) {
        {
            ProfTimer pk(PROF_KEY);
            batch_key(ctx, fp, prim, mt, key);
        }
        Batch &b = g_batch;
        if (b.open && b.vp == &vp && b.draws < b.max_draws && b.vertices + index_count < (1u << 20) && key == b.key) {
            int slot = 0;
            bool fits = true;
            if (b.mt) {
                const SceGxmTexture &t = ctx->textures[b.mt_unit];
                slot = -1;
                for (int k = 0; k < b.ntex; k++)
                    if (!std::memcmp(&b.tex[k], &t, sizeof t)) {
                        slot = k;
                        break;
                    }
                if (slot < 0 && b.ntex < MT_SLOTS) {
                    int units[MT_SLOTS];
                    multitex_units(b.mt_unit, units);
                    ProfTimer pt(PROF_TEX_BIND);
                    bind_texture(static_cast<GLuint>(units[b.ntex]), t, target);
                    b.tex[b.ntex] = t;
                    slot = b.ntex++;
                }
                fits = slot >= 0;
            }
            if (fits) {
                ProfTimer pt(PROF_BATCH);
                batch_append(ctx, prim, index_format, indices, index_count, slot);
                g_draws++;
                return 0;
            }
        }
        if (b.open && b.mt && b.vp == &vp && b.fp && b.draws < b.max_draws &&
            b.vertices + index_count < (1u << 20) && white_alias(fp, *b.fp)) {
            static std::vector<uint8_t> alias_key;
            {
                ProfTimer pk(PROF_KEY);
                batch_key(ctx, *b.fp, prim, true, alias_key, b.fp, &b.tex[0]);
            }
            if (alias_key == b.key) {
                ProfTimer pt(PROF_BATCH);
                batch_append(ctx, prim, index_format, indices, index_count, MT_WHITE);
                g_draws++;
                g_white_draws++;
                return 0;
            }
        }
        if (g_trace) {
            int r = BRK_NONE_OPEN;
            if (b.open && b.vp != &vp)
                r = BRK_VP;
            else if (b.open && (b.draws >= b.max_draws || b.vertices + index_count >= (1u << 20)))
                r = BRK_FULL;
            else if (b.open && b.mt && key == b.key)
                r = BRK_TEX; // more textures than slots
            else if (b.open) {
                r = BRK_STREAMS;
                size_t from = 0;
                for (int k = 0; k < 7; k++) {
                    const size_t to = g_key_seg[k];
                    if (to > b.key.size() || std::memcmp(key.data() + from, b.key.data() + from, to - from)) {
                        r = BRK_TARGET + k;
                        break;
                    }
                    from = to;
                }
            }
            g_brk[r]++;
            g_brk_pairs[(uint64_t(r) << 56) | (uint64_t(vp.program->binary_guid & 0xfffffff) << 28)
                | (fp.program->binary_guid & 0xfffffff)]++;
        }
    } else if (g_trace) {
        g_brk[BRK_UNBATCHABLE]++;
        g_brk_pairs[(uint64_t(BRK_UNBATCHABLE) << 56) | (uint64_t(vp.program->binary_guid & 0xfffffff) << 28)
            | (fp.program->binary_guid & 0xfffffff)]++;
    }
    batch_flush();
    auto pt_mark = std::chrono::steady_clock::now();
    GLuint vs = batch_ok ? vertex_shader_batched(vp) : 0;
    if (!vs) {
        batch_ok = false;
        vs = vertex_shader(vp);
    }
    if (!batch_ok)
        mt = false;
    GLuint fs = fragment_shader(fp, *ctx, mt, view_source != nullptr);
    if (!fs && view_source) {
        view_source = nullptr;
        fs = fragment_shader(fp, *ctx);
    }
    // DCRT_SIMPLE_FS=1|2 / DCRT_SIMPLE_VS=1 (debugging): draw the textured
    // draws with minimal hand-written shaders, to tell a fault in the
    // translated shaders apart from one in the draw's data or state.
    // FS 1 samples unit 0 times the colour; FS 2 outputs the colour only.
    static const int simple_fs = std::getenv("DCRT_SIMPLE_FS") ? std::atoi(std::getenv("DCRT_SIMPLE_FS")) : 0;
    static const bool simple_vs = env_flag("DCRT_SIMPLE_VS");
    if (fp.textures_used.any() && (simple_fs || simple_vs)) {
        static GLuint sfs[3], svs;
        if (simple_fs >= 1 && simple_fs <= 2) {
            if (!sfs[simple_fs])
                sfs[simple_fs] = compile(GL_FRAGMENT_SHADER, simple_fs == 1
                    ? "#version 310 es\nprecision highp float;\nlayout(binding = 0) uniform highp sampler2D t;\n"
                      "layout(location = 1) in vec4 v_Color0;\nlayout(location = 4) in vec4 v_TexCoord0;\n"
                      "layout(location = 0) out vec4 o;\nvoid main() { o = texture(t, v_TexCoord0.xy) * v_Color0; }\n"
                    : "#version 310 es\nprecision highp float;\nlayout(location = 1) in vec4 v_Color0;\n"
                      "layout(location = 0) out vec4 o;\nvoid main() { o = v_Color0; }\n",
                    "simple fragment");
            fs = sfs[simple_fs];
        }
        if (simple_vs) {
            if (!svs)
                svs = compile(GL_VERTEX_SHADER,
                    "#version 310 es\nlayout(location = 0) in vec4 a0;\nlayout(location = 1) in vec4 a1;\n"
                    "layout(location = 2) in vec4 a2;\nlayout(location = 1) out vec4 v_Color0;\n"
                    "layout(location = 4) out vec4 v_TexCoord0;\n"
                    "void main() { gl_Position = vec4(a0.xy / vec2(480.0, -272.0) + vec2(-1.0, 1.0), 0.0, 1.0);"
                    " v_Color0 = clamp(a1, 0.0, 1.0); v_TexCoord0 = a2; }\n",
                    "simple vertex");
            vs = svs;
        }
    }
    if (!vs || !fs)
        return 0;
    GLuint program = link_program(vs, fs);
    if (!program && view_source) {
        view_source = nullptr;
        program = link_program(vs, fragment_shader(fp, *ctx));
    }
    if (!program)
        return 0;
    c_glUseProgram(program);
    prof_mark(PROF_PROGRAM, pt_mark);
    // Presenting a frame binds the window's framebuffer; the game can queue
    // a flip while a scene is open, so always draw into the scene's surface.
    c_glBindFramebuffer(GL_FRAMEBUFFER, target->fbo);

    // Uniforms: one buffer per stage holding every uniform block, binding 0
    // (vertex) and 1 (fragment). Only the default block is fed by this game.
    auto upload_uniforms = [&](const UniformLayout &u, const void *default_buffer, GLuint binding) {
        if (!u.total)
            return;
        if (g_trace) {
            static std::unordered_map<const void *, bool> seen;
            if (!seen[&u] && seen.size() < 40)
                GXM_LOG("uniforms of %s %08x: %u bytes per draw\n", binding ? "fp" : "vp",
                    binding ? fp.program->binary_guid : vp.program->binary_guid, u.total * 4);
            seen[&u] = true;
        }
        static std::vector<uint8_t> staging;
        staging.assign(u.total * 4, 0);
        const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
        if (default_buffer && u.offsets[def] != static_cast<uint32_t>(-1))
            std::memcpy(staging.data() + u.offsets[def] * 4, default_buffer, std::min<size_t>(u.sizes[def] * 4, UNIFORM_BYTES));
        const size_t at = g_uniform_ring.push(staging.data(), staging.size(), static_cast<size_t>(g_ubo_align));
        bind_ubo(binding, g_uniform_ring.last, at, staging.size());
    };
    if (!batch_ok)
        upload_uniforms(vp.uniforms, ctx->vertex_default, 0);
    upload_uniforms(fp.uniforms, ctx->fragment_default, 1);

    // Viewport and the per-draw render information.
    RenderVertInfo vinfo{};
    vinfo.viewport_flip[0] = vinfo.viewport_flip[2] = vinfo.viewport_flip[3] = 1.0f;
    vinfo.screen_width = static_cast<float>(ctx->has_color ? ctx->color.width : target->width);
    vinfo.screen_height = static_cast<float>(ctx->has_color ? ctx->color.height : target->height);
    if (ctx->viewport_mode == SCE_GXM_VIEWPORT_ENABLED) {
        const float x_off = ctx->viewport_offset[0], y_off = ctx->viewport_offset[1];
        const float x_scale = ctx->viewport_scale[0], y_scale = ctx->viewport_scale[1];
        const float ymin = y_off + y_scale;
        const float ymax = y_off - y_scale - 1;
        vinfo.viewport_flip[1] = (ymin < ymax) ? -1.0f : 1.0f;
        vinfo.viewport_flag = 1.0f;
        vinfo.z_offset = ctx->viewport_offset[2];
        vinfo.z_scale = ctx->viewport_scale[2];
        const float w = std::abs(2 * x_scale), h = std::abs(2 * y_scale);
        c_glViewport(rs(static_cast<float>(static_cast<GLint>(x_off - std::abs(x_scale)))),
            rs(static_cast<float>(static_cast<GLint>(std::min(ymin, ymax)))), rs(w), rs(h));
    } else {
        vinfo.viewport_flip[1] = -1.0f;
        vinfo.viewport_flag = 0.0f;
        vinfo.z_offset = 0.0f;
        vinfo.z_scale = 1.0f;
        const GLsizei h = static_cast<GLsizei>(vinfo.screen_height);
        c_glViewport(0, rs(static_cast<float>(static_cast<GLint>(target->height) - h)), rs(vinfo.screen_width),
            rs(static_cast<float>(h)));
    }
    c_glDepthRangef(0.0f, 1.0f);
    RenderFragViewInfo finfo{};
    finfo.render.res_multiplier = res_scale();
    if (view_source) {
        finfo.view_region[0] = static_cast<float>(view_pixels.x);
        finfo.view_region[1] = static_cast<float>(view_pixels.y);
        finfo.view_region[2] = static_cast<float>(view_pixels.width);
        finfo.view_region[3] = static_cast<float>(view_pixels.height);
    }
    size_t at = g_uniform_ring.push(&vinfo, sizeof(vinfo), static_cast<size_t>(g_ubo_align));
    bind_ubo(2, g_uniform_ring.last, at, sizeof(vinfo));
    const size_t finfo_size = view_source ? sizeof(finfo) : sizeof(finfo.render);
    at = g_uniform_ring.push(&finfo, finfo_size, static_cast<size_t>(g_ubo_align));
    bind_ubo(3, g_uniform_ring.last, at, finfo_size);

    // Region clip.
    switch (ctx->region_clip_mode) {
    case SCE_GXM_REGION_CLIP_ALL:
        c_glEnable(GL_SCISSOR_TEST);
        c_glScissor(0, 0, 0, 0);
        break;
    case SCE_GXM_REGION_CLIP_OUTSIDE: {
        const GLint sx = static_cast<GLint>(ctx->clip_min[0]);
        const GLint sy = (vinfo.viewport_flip[1] == -1.0f) ? static_cast<GLint>(ctx->clip_min[1])
                                                           : static_cast<GLint>(target->height - ctx->clip_max[1] - 1);
        c_glEnable(GL_SCISSOR_TEST);
        c_glScissor(rs(static_cast<float>(sx)), rs(static_cast<float>(sy)),
            rs(static_cast<float>(ctx->clip_max[0] - ctx->clip_min[0] + 1)),
            rs(static_cast<float>(ctx->clip_max[1] - ctx->clip_min[1] + 1)));
        break;
    }
    default:
        c_glDisable(GL_SCISSOR_TEST);
        break;
    }

    // Culling (the y flip turns GXM's clockwise into GL's back faces).
    switch (ctx->cull_mode) {
    case SCE_GXM_CULL_CCW:
        c_glEnable(GL_CULL_FACE);
        c_glCullFace(GL_BACK);
        break;
    case SCE_GXM_CULL_CW:
        c_glEnable(GL_CULL_FACE);
        c_glCullFace(GL_FRONT);
        break;
    default:
        c_glDisable(GL_CULL_FACE);
        break;
    }

    // Depth and stencil.
    bool stencil_never = false;
    // The Vita tests depth and stencil on chip in every scene, with or
    // without a depth/stencil surface (that only adds loading and storing
    // the values), so test here too: scenes without one start from the
    // cleared buffer. The intro's caption wipes draw stencil masks in such
    // scenes; skipping the tests drew the masks as white bars and left the
    // letters uncut. DCRT_DEPTHLESS_TESTS=0 goes back to no tests there.
    static const bool depthless_tests = !std::getenv("DCRT_DEPTHLESS_TESTS") || env_flag("DCRT_DEPTHLESS_TESTS");
    const bool real_depth = ctx->has_depth && !ctx->depth.disabled();
    if (!real_depth && ctx->stencil_func != SCE_GXM_STENCIL_FUNC_ALWAYS) {
        static int logged;
        if (logged++ < 4)
            GXM_LOG("stencil used in a scene without a depth/stencil surface (func %u ref %u)%s\n",
                ctx->stencil_func >> 25, ctx->stencil_ref, depthless_tests ? "" : ", not tested");
    }
    if (real_depth || depthless_tests) {
        c_glEnable(GL_DEPTH_TEST);
        c_glDepthFunc(compare_func(ctx->depth_func >> 22));
        c_glDepthMask(ctx->depth_write == SCE_GXM_DEPTH_WRITE_ENABLED ? GL_TRUE : GL_FALSE);
        c_glEnable(GL_STENCIL_TEST);
        if (ctx->stencil_func == SCE_GXM_STENCIL_FUNC_NEVER) {
            // Games write stencil with func NEVER and a fail op (Dragon's
            // Crown's per-frame stencil reset). The Mali driver skips such
            // draws when they share a render pass with others, so write the
            // same result as an ALWAYS test that changes nothing else.
            stencil_never = true;
            const GLenum op = stencil_op(ctx->stencil_fail);
            c_glStencilOpSeparate(GL_FRONT_AND_BACK, op, op, op);
            c_glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_ALWAYS, ctx->stencil_ref, ctx->stencil_compare_mask);
            c_glDepthMask(GL_FALSE);
        } else {
            c_glStencilOpSeparate(GL_FRONT_AND_BACK, stencil_op(ctx->stencil_fail), stencil_op(ctx->depth_fail),
                stencil_op(ctx->depth_pass));
            c_glStencilFuncSeparate(GL_FRONT_AND_BACK, compare_func(ctx->stencil_func >> 25), ctx->stencil_ref,
                ctx->stencil_compare_mask);
        }
        c_glStencilMaskSeparate(GL_FRONT_AND_BACK, ctx->stencil_write_mask);
    } else {
        c_glDisable(GL_DEPTH_TEST);
        c_glDisable(GL_STENCIL_TEST);
    }

    prof_mark(PROF_UNIFORMS, pt_mark); // uniforms, viewport, clip, cull, depth/stencil
    // Blending and colour mask come from the fragment program.
    if (fp.has_blend) {
        const SceGxmBlendInfo &b = fp.blend;
        c_glColorMask((b.colorMask & SCE_GXM_COLOR_MASK_R) != 0, (b.colorMask & SCE_GXM_COLOR_MASK_G) != 0,
            (b.colorMask & SCE_GXM_COLOR_MASK_B) != 0, (b.colorMask & SCE_GXM_COLOR_MASK_A) != 0);
        if (b.colorFunc != SCE_GXM_BLEND_FUNC_NONE || b.alphaFunc != SCE_GXM_BLEND_FUNC_NONE) {
            c_glEnable(GL_BLEND);
            c_glBlendEquationSeparate(blend_func(b.colorFunc), blend_func(b.alphaFunc));
            c_glBlendFuncSeparate(blend_factor(b.colorSrc), blend_factor(b.colorDst), blend_factor(b.alphaSrc),
                blend_factor(b.alphaDst));
        } else {
            c_glDisable(GL_BLEND);
        }
    } else {
        c_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        c_glDisable(GL_BLEND);
    }
    if (fp.fetch_blend) {
        c_glEnable(GL_BLEND);
        if (fp.fetch_blend == 4)
            c_glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT);
        else
            c_glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        if (fp.fetch_blend == 2)
            c_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        else if (fp.fetch_blend == 3 || fp.fetch_blend == 4)
            c_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        else
            c_glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    if (stencil_never)
        c_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);

    // Textures: fragment units 0-15, vertex units 16-31.
    {
        ProfTimer pt(PROF_TEX_BIND);
        for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
            if (view_source && i == 0) {
                static const bool no_swizzle = env_flag("DCRT_TEX_NOSWIZZLE");
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, view_source->texture);
                apply_texture_params(view_source->texture, ctx->textures[0], gxm::get_format(ctx->textures[0]),
                    GL_TEXTURE_2D, !no_swizzle);
                static bool logged;
                if (!logged) {
                    GXM_LOG("Odin direct display view %ux%u at %u,%u\n", view_pixels.width, view_pixels.height,
                        view_pixels.x, view_pixels.y);
                    logged = true;
                }
            } else if (fp.textures_used[i]) {
                bind_texture(static_cast<GLuint>(i), ctx->textures[i], target);
            }
        }
    }

    // Vertex streams: copy what the indices reach.
    prof_mark(PROF_STATE, pt_mark); // blending and textures
    if (batch_ok) {
        // The GL state is set; the vertices and the draw come at the flush.
        Batch &b = g_batch;
        b.open = true;
        b.key = key;
        b.mt = mt;
        b.ntex = 0;
        if (mt) {
            b.mt_unit = fp.single_unit;
            b.tex[0] = ctx->textures[fp.single_unit];
            b.ntex = 1;
        }
        b.vp = &vp;
        b.fp = &fp;
        b.vecs = vp.batch_vecs;
        b.max_draws = vp.batch_max;
        batch_append(ctx, prim, index_format, indices, index_count);
        g_draws++;
        return 0;
    }
    uint32_t max_index = 0;
    if (index_format == SCE_GXM_INDEX_FORMAT_U16) {
        const uint16_t *idx = static_cast<const uint16_t *>(indices);
        max_index = *std::max_element(idx, idx + index_count);
    } else {
        const uint32_t *idx = static_cast<const uint32_t *>(indices);
        max_index = *std::max_element(idx, idx + index_count);
    }
    size_t stream_bytes[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    for (const SceGxmVertexAttribute &a : vp.attributes) {
        if (a.streamIndex >= vp.streams.size())
            continue;
        const SceGxmVertexStream &stream = vp.streams[a.streamIndex];
        const size_t attr_size = gxm::attribute_format_size(static_cast<SceGxmAttributeFormat>(a.format)) * a.componentCount;
        const bool instancing = gxm::is_stream_instancing(static_cast<SceGxmIndexSource>(stream.indexSource));
        const size_t len = a.offset + (instancing ? 0 : size_t(max_index) * stream.stride) + attr_size;
        stream_bytes[a.streamIndex] = std::max(stream_bytes[a.streamIndex], len);
    }
    size_t stream_offset[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    GLuint stream_buffer[SCE_GXM_MAX_VERTEX_STREAMS] = {};
    for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++) {
        if (stream_bytes[i] && ctx->stream_data[i]) {
            stream_offset[i] = g_vertex_ring.push(ctx->stream_data[i], stream_bytes[i], 4);
            stream_buffer[i] = g_vertex_ring.last;
        }
    }

    {
        bool has_stream[SCE_GXM_MAX_VERTEX_STREAMS];
        for (size_t i = 0; i < SCE_GXM_MAX_VERTEX_STREAMS; i++)
            has_stream[i] = ctx->stream_data[i] != nullptr;
        bind_vertex_attributes(vp, has_stream, stream_buffer, stream_offset, 0, 0);
    }
    prof_mark(PROF_ATTRIBS, pt_mark);

    // DCRT_DRAW_DUMP=N logs the inputs of the first N draws: attribute
    // layout, the first vertices as floats, indices and vertex uniforms.
    static const int dump_limit = std::getenv("DCRT_DRAW_DUMP") ? std::atoi(std::getenv("DCRT_DRAW_DUMP")) : 0;
    static int dumped;
    if (dumped < dump_limit) {
        dumped++;
        GXM_LOG("dump draw %d: prim %#x count %u index %s vp %08x, %zu attributes, %zu streams\n", dumped, prim,
            index_count, index_format == SCE_GXM_INDEX_FORMAT_U16 ? "u16" : "u32", vp.program->binary_guid,
            vp.attributes.size(), vp.streams.size());
        for (const SceGxmVertexAttribute &a : vp.attributes) {
            auto info_it = vp.attribute_infos.find(a.regIndex);
            const bool known = info_it != vp.attribute_infos.end();
            const uint32_t stride = a.streamIndex < vp.streams.size() ? vp.streams[a.streamIndex].stride : 0;
            const uint32_t isrc = a.streamIndex < vp.streams.size() ? vp.streams[a.streamIndex].indexSource : 0;
            GXM_LOG("  attr reg %u -> loc %d: stream %u offset %u format %u x%u stride %u isrc %u regformat %d type %d comps %d\n",
                a.regIndex, known ? static_cast<int>(info_it->second.location) : -1, a.streamIndex, a.offset, a.format,
                a.componentCount, stride, isrc, known ? static_cast<int>(info_it->second.regformat) : -1,
                known ? static_cast<int>(info_it->second.gxm_type) : -1, known ? static_cast<int>(info_it->second.component_count) : -1);
        }
        for (size_t i = 0; i < vp.streams.size() && i < SCE_GXM_MAX_VERTEX_STREAMS; i++) {
            if (!ctx->stream_data[i])
                continue;
            const float *f = static_cast<const float *>(ctx->stream_data[i]);
            const size_t n = std::min<size_t>(stream_bytes[i] / 4, 16);
            std::string line;
            char buf[32];
            for (size_t k = 0; k < n; k++) {
                std::snprintf(buf, sizeof buf, " %g", f[k]);
                line += buf;
            }
            GXM_LOG("  stream %zu (%zu bytes) floats:%s\n", i, stream_bytes[i], line.c_str());
        }
        {
            std::string line;
            char buf[32];
            for (uint32_t k = 0; k < std::min<uint32_t>(index_count, 12); k++) {
                std::snprintf(buf, sizeof buf, " %u",
                    index_format == SCE_GXM_INDEX_FORMAT_U16 ? static_cast<const uint16_t *>(indices)[k]
                                                             : static_cast<const uint32_t *>(indices)[k]);
                line += buf;
            }
            GXM_LOG("  indices:%s (max %u)\n", line.c_str(), max_index);
        }
        {
            std::string line;
            char buf[32];
            const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
            const float *u = static_cast<const float *>(ctx->vertex_default);
            const uint32_t n = u ? std::min<uint32_t>(vp.uniforms.sizes[def], 32) : 0;
            for (uint32_t k = 0; k < n; k++) {
                std::snprintf(buf, sizeof buf, " %g", u[k]);
                line += buf;
            }
            GXM_LOG("  vertex uniforms (default %u floats, total %u, buffer %p):%s\n", vp.uniforms.sizes[def],
                vp.uniforms.total, ctx->vertex_default, line.c_str());
        }
        {
            std::string line;
            char buf[32];
            const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
            const float *u = static_cast<const float *>(ctx->fragment_default);
            const uint32_t n = u ? std::min<uint32_t>(fp.uniforms.sizes[def], 32) : 0;
            for (uint32_t k = 0; k < n; k++) {
                std::snprintf(buf, sizeof buf, " %g", u[k]);
                line += buf;
            }
            GXM_LOG("  fragment uniforms (default %u floats, total %u, buffer %p):%s\n", fp.uniforms.sizes[def],
                fp.uniforms.total, ctx->fragment_default, line.c_str());
            GXM_LOG("  state: depth %s func %d write %d stencil func %d ref %u masks %#x/%#x cull %d blend %d"
                    " mask %#x cfunc %d afunc %d csrc %d cdst %d asrc %d adst %d colour fmt %#x\n",
                ctx->has_depth ? "yes" : "no", static_cast<int>(ctx->depth_func), static_cast<int>(ctx->depth_write),
                static_cast<int>(ctx->stencil_func), ctx->stencil_ref, ctx->stencil_compare_mask, ctx->stencil_write_mask,
                static_cast<int>(ctx->cull_mode), fp.has_blend ? 1 : 0, fp.has_blend ? fp.blend.colorMask : 0xF,
                fp.has_blend ? fp.blend.colorFunc : 0, fp.has_blend ? fp.blend.alphaFunc : 0,
                fp.has_blend ? fp.blend.colorSrc : 0, fp.has_blend ? fp.blend.colorDst : 0,
                fp.has_blend ? fp.blend.alphaSrc : 0, fp.has_blend ? fp.blend.alphaDst : 0,
                ctx->has_color ? ctx->color.colorFormat : 0);
            for (int i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
                if (!fp.textures_used[i])
                    continue;
                const uint32_t *w = reinterpret_cast<const uint32_t *>(&ctx->textures[i]);
                GXM_LOG("  texture unit %d words %08x %08x %08x %08x\n", i, w[0], w[1], w[2], w[3]);
            }
        }
    }

    // DCRT_SKIP_VP / DCRT_SKIP_FP = hex program guid, DCRT_SKIP_NEVER=1
    // (debugging): leave such draws out, to find one that faults the GPU.
    static const uint32_t skip_vp = std::getenv("DCRT_SKIP_VP") ? std::strtoul(std::getenv("DCRT_SKIP_VP"), nullptr, 16) : 0;
    static const uint32_t skip_fp = std::getenv("DCRT_SKIP_FP") ? std::strtoul(std::getenv("DCRT_SKIP_FP"), nullptr, 16) : 0;
    static const bool skip_never = env_flag("DCRT_SKIP_NEVER");
    static const uint32_t max_draws = std::getenv("DCRT_MAX_DRAWS") ? std::atoi(std::getenv("DCRT_MAX_DRAWS")) : 0;
    if (max_draws && g_scene_draws >= max_draws)
        return 0;
    static const bool skip_all = env_flag("DCRT_SKIP_ALL");
    static const bool skip_tex = env_flag("DCRT_SKIP_TEX");
    if (skip_all || (skip_tex && fp.textures_used.any())
        || (skip_vp && vp.program->binary_guid == skip_vp) || (skip_fp && fp.program->binary_guid == skip_fp)
        || (skip_never && ctx->stencil_func == SCE_GXM_STENCIL_FUNC_NEVER))
        return 0;

    g_draws++;
    size_t index_size = index_format == SCE_GXM_INDEX_FORMAT_U16 ? 2 : 4;
    GLenum mode = primitive_mode(prim);
    const void *index_data = indices;
    uint32_t count = index_count;
    // Triangle fans become triangle lists (DCRT_FANS=1 keeps them): fans are
    // the first suspect for the Mali DATA_INVALID_FAULT seen every frame.
    static const bool native_fans = env_flag("DCRT_FANS");
    static std::vector<uint32_t> fan;
    if (mode == GL_TRIANGLE_FAN && !native_fans && index_count >= 3) {
        fan.clear();
        auto at = [&](uint32_t k) -> uint32_t {
            return index_size == 2 ? static_cast<const uint16_t *>(indices)[k] : static_cast<const uint32_t *>(indices)[k];
        };
        for (uint32_t k = 1; k + 1 < index_count; k++) {
            fan.push_back(at(0));
            fan.push_back(at(k));
            fan.push_back(at(k + 1));
        }
        mode = GL_TRIANGLES;
        index_data = fan.data();
        index_size = 4;
        count = static_cast<uint32_t>(fan.size());
    }
    const size_t index_at = g_index_ring.push(index_data, index_size * count, index_size);
    // DCRT_PROBE_FRAMES=a-b with DCRT_PROBE_RECT=x,y,w,h (in 960x544 screen
    // pixels; debugging): for each draw of those frames into a full-size
    // surface, read the rectangle before and after and log the draw's state
    // when it changed pixels there. Use with DCRT_BATCH=0.
    static const struct RectProbe {
        uint32_t f0 = 1, f1 = 0;
        int x = 0, y = 0, w = 0, h = 0;
        RectProbe() {
            const char *f = std::getenv("DCRT_PROBE_FRAMES"), *r = std::getenv("DCRT_PROBE_RECT");
            if (!f || !r || std::sscanf(r, "%d,%d,%d,%d", &x, &y, &w, &h) != 4)
                return;
            unsigned a = 0, b = 0;
            if (std::sscanf(f, "%u-%u", &a, &b) == 2) { f0 = a; f1 = b; }
        }
    } rp;
    const bool rect_probe = rp.f0 <= rp.f1 && g_frame >= rp.f0 && g_frame <= rp.f1 && target
        && target->width == 960 && rp.w > 0;
    static std::vector<uint8_t> rp_before, rp_after;
    int rx = 0, ry = 0, rw = 0, rh = 0;
    if (rect_probe) {
        const float sx = static_cast<float>(target->gl_width) / target->width;
        const float sy = static_cast<float>(target->gl_height) / target->height;
        rx = static_cast<int>(rp.x * sx);
        rw = std::max(1, static_cast<int>(rp.w * sx));
        rh = std::max(1, static_cast<int>(rp.h * sy));
        // GL rows run bottom up; the surface is drawn y-flipped like the Vita.
        ry = static_cast<int>(rp.y * sy);
        rp_before.resize(static_cast<size_t>(rw) * rh * 4);
        rp_after.resize(rp_before.size());
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(rx, ry, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, rp_before.data());
    }
    {
        ProfTimer pt(PROF_GL_DRAW);
        auto tm = std::chrono::steady_clock::now();
        pack_upload();
        prof_mark(PROF_U_PACK, tm);
        static const bool range_draws = !std::getenv("DCRT_RANGE_DRAWS") || env_flag("DCRT_RANGE_DRAWS");
        if (range_draws)
            glDrawRangeElements(mode, 0, max_index, static_cast<GLsizei>(count),
                index_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, reinterpret_cast<const void *>(index_at));
        else
            glDrawElements(mode, static_cast<GLsizei>(count), index_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                reinterpret_cast<const void *>(index_at));
        prof_mark(PROF_U_DRAW, tm);
    }

    if (rect_probe) {
        glReadPixels(rx, ry, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, rp_after.data());
        uint32_t changed = 0, sum[4] = {};
        int bx0 = rw, by0 = rh, bx1 = -1, by1 = -1;
        for (int yy = 0; yy < rh; yy++)
            for (int xx = 0; xx < rw; xx++) {
                const size_t o = (static_cast<size_t>(yy) * rw + xx) * 4;
                if (std::memcmp(&rp_before[o], &rp_after[o], 4)) {
                    changed++;
                    for (int k = 0; k < 4; k++) sum[k] += rp_after[o + k];
                    bx0 = std::min(bx0, xx); by0 = std::min(by0, yy);
                    bx1 = std::max(bx1, xx); by1 = std::max(by1, yy);
                }
            }
        if (changed) {
            GXM_LOG("rect f%u d%u: surf %#x vp %08x fp %08x prim %#x n %u | changed %u avg %u,%u,%u,%u box %d,%d-%d,%d"
                    " | depth %d/%d stencil f%u ref %u m%#x/%#x ops %u/%u/%u dfunc %u dw %d | blend %d cmask %#x"
                    " %d/%d %d %d/%d %d fetch %d | tex %d %08x %08x\n",
                g_frame, g_scene_draws + 1, target->address, vp.program->binary_guid, fp.program->binary_guid, prim,
                index_count, changed, sum[0] / changed, sum[1] / changed, sum[2] / changed, sum[3] / changed, bx0, by0,
                bx1, by1, ctx->has_depth ? 1 : 0, ctx->has_depth && !ctx->depth.disabled() ? 1 : 0,
                ctx->stencil_func >> 25, ctx->stencil_ref, ctx->stencil_compare_mask, ctx->stencil_write_mask,
                static_cast<unsigned>(ctx->stencil_fail), static_cast<unsigned>(ctx->depth_fail),
                static_cast<unsigned>(ctx->depth_pass), ctx->depth_func >> 22,
                ctx->depth_write == SCE_GXM_DEPTH_WRITE_ENABLED ? 1 : 0, fp.has_blend ? 1 : 0,
                fp.has_blend ? fp.blend.colorMask : 0xF, fp.has_blend ? fp.blend.colorFunc : 0,
                fp.has_blend ? fp.blend.alphaFunc : 0, fp.has_blend ? fp.blend.colorSrc : 0,
                fp.has_blend ? fp.blend.colorDst : 0, fp.has_blend ? fp.blend.alphaSrc : 0,
                fp.has_blend ? fp.blend.alphaDst : 0, fp.fetch_blend,
                static_cast<int>(fp.textures_used.count()),
                fp.textures_used[0] ? reinterpret_cast<const uint32_t *>(&ctx->textures[0])[0] : 0u,
                fp.textures_used[0] ? reinterpret_cast<const uint32_t *>(&ctx->textures[0])[1] : 0u);
        }
    }

    // DCRT_SPLIT_PASS=1 (debugging): end the render pass after every draw
    // by reading one pixel back, to tell driver batching problems apart.
    // DCRT_SPLIT_AFTER=1,3 does the same only after those draws (counted
    // from 1 in each scene).
    static const bool split_pass = env_flag("DCRT_SPLIT_PASS");
    static const uint64_t split_after = [] {
        uint64_t bits = 0;
        const char *v = std::getenv("DCRT_SPLIT_AFTER");
        for (const char *p = v; p && *p;) {
            char *end;
            unsigned long n = std::strtoul(p, &end, 10);
            if (end == p) break;
            if (n >= 1 && n <= 64) bits |= 1ull << (n - 1);
            p = *end ? end + 1 : end;
        }
        return bits;
    }();
    ++g_scene_draws;
    // DCRT_PER_DRAW=flush|finish does glFlush/glFinish after every draw
    // instead of the one-pixel read.
    static const int per_draw = [] {
        const char *v = std::getenv("DCRT_PER_DRAW");
        if (v && !std::strcmp(v, "flush")) return 1;
        if (v && !std::strcmp(v, "finish")) return 2;
        if (v && !std::strcmp(v, "finish-tex")) return 3;
        if (v && !std::strcmp(v, "finish-notex")) return 4;
        if (v && !std::strcmp(v, "finish-stencil")) return 5;
        return 0;
    }();
    const bool uses_tex = fp.textures_used.any();
    if (per_draw == 1)
        glFlush();
    else if (per_draw == 2 || (per_draw == 3 && uses_tex) || (per_draw == 4 && !uses_tex)
        || (per_draw == 5 && (ctx->stencil_func == SCE_GXM_STENCIL_FUNC_NEVER || ctx->stencil_write_mask))) {
        glFinish();
        if (g_kmsg_fd != -1) {
            char where[256];
            std::snprintf(where, sizeof where,
                "frame %u draw %u (vp %08x fp %08x prim %#x n %u mode %#x tex %d tex0 %08x %08x stencil f%u wm %#x)",
                g_frame, g_scene_draws, vp.program->binary_guid, fp.program->binary_guid, prim, index_count, mode,
                static_cast<int>(fp.textures_used.count()),
                fp.textures_used[0] ? reinterpret_cast<const uint32_t *>(&ctx->textures[0])[1] : 0u,
                fp.textures_used[0] ? reinterpret_cast<const uint32_t *>(&ctx->textures[0])[2] : 0u,
                ctx->stencil_func >> 25, ctx->stencil_write_mask);
            kmsg_check(where);
        }
    }
    else if (split_pass || (g_scene_draws <= 64 && (split_after >> (g_scene_draws - 1)) & 1)) {
        uint8_t one[4];
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, one);
    }

    // DCRT_DRAW_PROBE=N: for every draw of frame N, read the surface back and
    // log how much of it is non-black, with the draw's stencil/blend state.
    static const long probe_frame = std::getenv("DCRT_DRAW_PROBE") ? std::atol(std::getenv("DCRT_DRAW_PROBE")) : -1;
    if (probe_frame >= 0 && g_frame == static_cast<uint32_t>(probe_frame) && target) {
        static std::vector<uint8_t> px;
        static uint32_t probe_index;
        const uint32_t w = target->gl_width, h = target->gl_height;
        px.resize(static_cast<size_t>(w) * h * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        uint32_t lit = 0, x0 = w, y0 = h, x1 = 0, y1 = 0, maxc = 0;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t *p = &px[(static_cast<size_t>(y) * w + x) * 4];
                const uint32_t c = std::max({ p[0], p[1], p[2] });
                if (c) {
                    lit++;
                    x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
                    maxc = std::max(maxc, c);
                }
            }
        const uint32_t def = SCE_GXM_DEFAULT_UNIFORM_BUFFER_CONTAINER_INDEX;
        const float *vu = static_cast<const float *>(ctx->vertex_default);
        const uint32_t nvu = vu ? vp.uniforms.sizes[def] : 0;
        GXM_LOG("probe %u: surf %#x vp %08x fp %08x prim %#x n %u | stencil f%u ref %u m%#x/%#x ops %u/%u/%u depth f%u w%d"
                " | tex0 %08x | vu[12..] %g %g %g %g alpha %g | lit %u max %u bbox %u,%u-%u,%u\n",
            ++probe_index, target->address, vp.program->binary_guid, fp.program->binary_guid, prim, index_count,
            ctx->stencil_func >> 25, ctx->stencil_ref, ctx->stencil_compare_mask, ctx->stencil_write_mask,
            static_cast<unsigned>(ctx->stencil_fail), static_cast<unsigned>(ctx->depth_fail),
            static_cast<unsigned>(ctx->depth_pass), ctx->depth_func >> 22, ctx->depth_write == SCE_GXM_DEPTH_WRITE_ENABLED,
            fp.textures_used[0] ? reinterpret_cast<const uint32_t *>(&ctx->textures[0])[2] : 0u,
            nvu > 15 ? vu[12] : 0.0f, nvu > 15 ? vu[13] : 0.0f, nvu > 15 ? vu[14] : 0.0f, nvu > 15 ? vu[15] : 0.0f,
            nvu > 21 ? vu[21] : 0.0f, lit, maxc, lit ? x0 : 0, lit ? y0 : 0, x1, y1);
    }

    if (g_trace) {
        static uint32_t traced;
        static const uint32_t limit = std::getenv("DCRT_TRACE_DRAWS") ? std::atoi(std::getenv("DCRT_TRACE_DRAWS")) : 200;
        if (traced++ < limit) {
            GXM_LOG("draw prim %#x count %u vp %08x fp %08x textures %#lx viewport %d off %.1f,%.1f scale %.1f,%.1f "
                    "clip %u,%u-%u,%u err %#x\n",
                prim, index_count, vp.program->binary_guid, fp.program->binary_guid, fp.textures_used.to_ulong(),
                static_cast<int>(ctx->viewport_mode), ctx->viewport_offset[0], ctx->viewport_offset[1],
                ctx->viewport_scale[0], ctx->viewport_scale[1], ctx->clip_min[0], ctx->clip_min[1], ctx->clip_max[0],
                ctx->clip_max[1], glGetError());
        }
    }
    return 0;
}

} // namespace

namespace dcgxm {
float render_scale() { return res_scale(); }
} // namespace dcgxm

// ============================================================================
// Exports. Names match the Vita functions with an hle_ prefix.
// ============================================================================

extern "C" {

static int hle_sceGxmInitialize(const uint32_t *params) {
    if (params)
        g_display_cb = reinterpret_cast<void (*)(const void *)>(static_cast<uintptr_t>(params[2]));
    video_init();
    return 0;
}

static int hle_ok(void) {
    return 0;
}

static int hle_sceGxmCreateContext(const void *params, Context **ctx) {
    if (!ctx)
        return ERR_INVALID_POINTER;
    *ctx = new Context();
    g_contexts.push_back(*ctx);
    return 0;
}

static int hle_sceGxmDestroyContext(Context *ctx) {
    g_contexts.erase(std::remove(g_contexts.begin(), g_contexts.end(), ctx), g_contexts.end());
    delete ctx;
    return 0;
}

static int hle_sceGxmReserveVertexDefaultUniformBuffer(Context *ctx, void **buffer) {
    if (!ctx || !buffer)
        return ERR_INVALID_POINTER;
    const bool none = ctx->vertex_program && !ctx->vertex_program->program->default_uniform_buffer_count;
    *buffer = none ? nullptr : ctx->vertex_uniforms;
    ctx->vertex_default = *buffer;
    return 0;
}

static int hle_sceGxmReserveFragmentDefaultUniformBuffer(Context *ctx, void **buffer) {
    if (!ctx || !buffer)
        return ERR_INVALID_POINTER;
    const bool none = ctx->fragment_program && !ctx->fragment_program->program->default_uniform_buffer_count;
    *buffer = none ? nullptr : ctx->fragment_uniforms;
    ctx->fragment_default = *buffer;
    return 0;
}

static int hle_sceGxmCreateRenderTarget(const SceGxmRenderTargetParams *params, RenderTarget **rt) {
    if (!params || !rt)
        return ERR_INVALID_POINTER;
    *rt = new RenderTarget{ params->width, params->height };
    return 0;
}

static int hle_sceGxmDestroyRenderTarget(RenderTarget *rt) {
    delete rt;
    return 0;
}

static int hle_sceGxmSyncObjectCreate(void **obj) {
    *obj = std::calloc(1, 16);
    return 0;
}

static int hle_free1(void *p) {
    std::free(p);
    return 0;
}

static int hle_sceGxmShaderPatcherCreate(const void *params, void **sp) {
    *sp = std::calloc(1, 64);
    return 0;
}

// The shader patcher id is the program itself.
static int hle_sceGxmShaderPatcherRegisterProgram(void *sp, const SceGxmProgram *prog, const void **id) {
    if (!prog || !id)
        return ERR_INVALID_POINTER;
    *id = prog;
    return 0;
}

static const void *hle_sceGxmShaderPatcherGetProgramFromId(const void *id) {
    return id;
}

static int hle_sceGxmShaderPatcherCreateVertexProgram(void *sp, const SceGxmProgram *program,
    const SceGxmVertexAttribute *attributes, uint32_t attribute_count, const SceGxmVertexStream *streams,
    uint32_t stream_count, VertexProgram **out) {
    if (!program || !out)
        return ERR_INVALID_POINTER;
    auto *vp = new VertexProgram();
    vp->program = program;
    if (attributes)
        vp->attributes.assign(attributes, attributes + attribute_count);
    if (streams)
        vp->streams.assign(streams, streams + stream_count);
    vp->uniforms.init(*program);
    shader::usse::get_attribute_informations(*program, vp->attribute_infos);
    if (vp->attribute_infos.empty() && program->primary_reg_count != 0) {
        for (size_t i = 0; i < vp->attributes.size(); i++)
            vp->attribute_infos.emplace(vp->attributes[i].regIndex,
                shader::usse::AttributeInformation(static_cast<uint16_t>(i), SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
    }
    vp->textures_used = gxp::get_textures_used(*program);
    *out = vp;
    return 0;
}

static int hle_sceGxmShaderPatcherCreateFragmentProgram(void *sp, const SceGxmProgram *program,
    uint32_t output_format, uint32_t multisample, const SceGxmBlendInfo *blend, const SceGxmProgram *vertex_program,
    FragmentProgram **out) {
    if (!program || !out)
        return ERR_INVALID_POINTER;
    auto *fp = new FragmentProgram();
    fp->program = program;
    if (blend) {
        fp->has_blend = true;
        fp->blend = *blend;
    }
    fp->uniforms.init(*program);
    fp->textures_used = gxp::get_textures_used(*program);
    *out = fp;
    return 0;
}

static int hle_sceGxmShaderPatcherReleaseVertexProgram(void *sp, VertexProgram *vp) {
    // GL objects are kept: the same program is usually created again.
    delete vp;
    return 0;
}

static int hle_sceGxmShaderPatcherReleaseFragmentProgram(void *sp, FragmentProgram *fp) {
    delete fp;
    return 0;
}

static uint32_t hle_sceGxmProgramGetParameterCount(const SceGxmProgram *prog) {
    return prog ? prog->parameter_count : 0;
}

static const SceGxmProgramParameter *hle_sceGxmProgramGetParameter(const SceGxmProgram *prog, uint32_t index) {
    if (!prog || index >= prog->parameter_count)
        return nullptr;
    return &prog->program_parameters()[index];
}

static uint32_t hle_sceGxmProgramParameterGetResourceIndex(const SceGxmProgramParameter *param) {
    return param ? param->resource_index : 0;
}

// Vita3K sceGxmSetUniformDataF.
static int hle_sceGxmSetUniformDataF(void *buffer, const SceGxmProgramParameter *parameter, uint32_t component_offset,
    uint32_t component_count, const float *source_data) {
    if (!buffer || !parameter || !source_data)
        return ERR_INVALID_POINTER;
    if (parameter->category != SCE_GXM_PARAMETER_CATEGORY_UNIFORM)
        return ERR_INVALID_VALUE;

    int comp_size = gxp::get_parameter_type_size(static_cast<SceGxmParameterType>(parameter->type));
    const uint8_t *source = reinterpret_cast<const uint8_t *>(source_data);
    std::vector<uint8_t> converted;
    bool is_float = false;
    auto convert = [&](auto sample) {
        using T = decltype(sample);
        converted.resize(component_count * sizeof(T));
        for (uint32_t i = 0; i < component_count; i++) {
            const T v = static_cast<T>(source_data[i]);
            std::memcpy(&converted[i * sizeof(T)], &v, sizeof(T));
        }
        source = converted.data();
    };
    switch (parameter->type) {
    case SCE_GXM_PARAMETER_TYPE_S8: convert(int8_t()); break;
    case SCE_GXM_PARAMETER_TYPE_U8: convert(uint8_t()); break;
    case SCE_GXM_PARAMETER_TYPE_U16: convert(uint16_t()); break;
    case SCE_GXM_PARAMETER_TYPE_S16: convert(int16_t()); break;
    case SCE_GXM_PARAMETER_TYPE_U32: convert(uint32_t()); break;
    case SCE_GXM_PARAMETER_TYPE_S32: convert(int32_t()); break;
    case SCE_GXM_PARAMETER_TYPE_F16:
        converted.resize(((component_count + 7) / 8) * 8 * 2);
        for (uint32_t i = 0; i < component_count; i++) {
            const uint16_t h = half_from_float(source_data[i]);
            std::memcpy(&converted[i * 2], &h, 2);
        }
        source = converted.data();
        is_float = true;
        break;
    case SCE_GXM_PARAMETER_TYPE_F32:
        is_float = true;
        break;
    default:
        return ERR_INVALID_VALUE;
    }

    uint8_t *base = static_cast<uint8_t *>(buffer) + parameter->resource_index * sizeof(float);
    if (parameter->array_size == 1 || parameter->component_count == 1) {
        if (parameter->component_count == 1)
            comp_size = 4; // scalars and scalar arrays take 32 bits each
        std::memcpy(base + component_offset * comp_size, source, component_count * comp_size);
    } else {
        const int size = parameter->component_count * comp_size;
        int align_bytes = 0;
        if (is_float) {
            if (size & 7)
                align_bytes = 8 - (size & 7);
        } else if (size & 3) {
            align_bytes = 4 - (size & 3);
        }
        const int vec_to_start = component_offset / parameter->component_count;
        const int cursor = component_offset % parameter->component_count;
        uint8_t *dest = base + vec_to_start * (size + align_bytes) + cursor * comp_size;
        int remain_in_elem = parameter->component_count - cursor;
        int left = static_cast<int>(component_count);
        while (left > 0) {
            const int n = std::min(remain_in_elem, left);
            std::memcpy(dest, source, n * comp_size);
            dest += comp_size * remain_in_elem + align_bytes;
            source += n * comp_size;
            left -= n;
            remain_in_elem = std::min<int>(4, parameter->component_count);
        }
    }
    return 0;
}

// ---- textures --------------------------------------------------------------

static int texture_init(SceGxmTexture *texture, const void *data, uint32_t tex_format, uint32_t width, uint32_t height,
    uint32_t mip_count, uint32_t texture_type) {
    if (!texture)
        return ERR_INVALID_POINTER;
    if (width > 4096 || height > 4096 || mip_count > 13)
        return ERR_INVALID_VALUE;
    std::memset(texture, 0, sizeof(*texture));
    texture->mip_count = std::min<uint32_t>(15, mip_count - 1);
    texture->format0 = (tex_format & 0x80000000) >> 31;
    texture->lod_bias = 31;
    if (texture_type == SCE_GXM_TEXTURE_SWIZZLED || texture_type == SCE_GXM_TEXTURE_CUBE) {
        texture->height_base2 = std::bit_width(height) - 1;
        texture->width_base2 = std::bit_width(width) - 1;
    } else {
        texture->height = height - 1;
        texture->width = width - 1;
    }
    texture->uaddr_mode = texture->vaddr_mode = SCE_GXM_TEXTURE_ADDR_CLAMP;
    texture->base_format = (tex_format & 0x1F000000) >> 24;
    texture->type = texture_type >> 29;
    texture->data_addr = gaddr(data) >> 2;
    texture->swizzle_format = (tex_format & 0x7000) >> 12;
    texture->normalize_mode = 1;
    texture->min_filter = SCE_GXM_TEXTURE_FILTER_POINT;
    texture->mag_filter = SCE_GXM_TEXTURE_FILTER_POINT;
    return 0;
}

#define TEXTURE_INIT(name, type)                                                                         \
    static int hle_##name(SceGxmTexture *t, const void *d, uint32_t f, uint32_t w, uint32_t h, uint32_t m) { \
        return texture_init(t, d, f, w, h, m, type);                                                     \
    }
TEXTURE_INIT(sceGxmTextureInitLinear, SCE_GXM_TEXTURE_LINEAR)
TEXTURE_INIT(sceGxmTextureInitSwizzled, SCE_GXM_TEXTURE_SWIZZLED)
TEXTURE_INIT(sceGxmTextureInitSwizzledArbitrary, SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY)
TEXTURE_INIT(sceGxmTextureInitCube, SCE_GXM_TEXTURE_CUBE)
TEXTURE_INIT(sceGxmTextureInitCubeArbitrary, SCE_GXM_TEXTURE_CUBE_ARBITRARY)
TEXTURE_INIT(sceGxmTextureInitTiled, SCE_GXM_TEXTURE_TILED)

static uint32_t hle_sceGxmTextureGetFormat(const SceGxmTexture *t) {
    return gxm::get_format(*t);
}
static uint32_t hle_sceGxmTextureGetWidth(const SceGxmTexture *t) {
    return gxm::get_width(*t);
}
static uint32_t hle_sceGxmTextureGetHeight(const SceGxmTexture *t) {
    return gxm::get_height(*t);
}
static int hle_sceGxmTextureSetMagFilter(SceGxmTexture *t, uint32_t f) {
    t->mag_filter = f;
    return 0;
}
static int hle_sceGxmTextureSetMinFilter(SceGxmTexture *t, uint32_t f) {
    // Linear-strided textures use these fields to encode their row pitch.
    if (t->texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED)
        t->min_filter = f;
    return 0;
}
static int hle_sceGxmTextureSetMipFilter(SceGxmTexture *t, uint32_t f) {
    if (t->texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED)
        t->mip_filter = f != 0;
    return 0;
}
static int hle_sceGxmTextureSetMipmapCount(SceGxmTexture *t, uint32_t count) {
    if (count > 13)
        return ERR_INVALID_VALUE;
    if (t->texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED)
        t->mip_count = std::min<uint32_t>(15, count - 1);
    return 0;
}
static int hle_sceGxmTextureSetPalette(SceGxmTexture *t, const void *palette) {
    t->palette_addr = gaddr(palette) >> 6;
    return 0;
}
static int hle_sceGxmTextureSetUAddrMode(SceGxmTexture *t, uint32_t mode) {
    t->uaddr_mode = mode;
    return 0;
}
static int hle_sceGxmTextureSetVAddrMode(SceGxmTexture *t, uint32_t mode) {
    t->vaddr_mode = mode;
    return 0;
}

// ---- surfaces --------------------------------------------------------------

static int hle_sceGxmColorSurfaceInit(ColorSurface *surface, uint32_t color_format, uint32_t surface_type,
    uint32_t scale_mode, uint32_t output_register_size, uint32_t width, uint32_t height, uint32_t stride,
    void *data) {
    if (!surface)
        return ERR_INVALID_POINTER;
    if (width == 0 || width > 4096 || height == 0 || height > 4096 || stride < width)
        return ERR_INVALID_VALUE;
    std::memset(surface, 0, sizeof(*surface));
    surface->flags = (scale_mode == SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE) ? 2 : 0;
    surface->width = width;
    surface->height = height;
    surface->strideInPixels = stride;
    surface->data = gaddr(data);
    surface->colorFormat = color_format;
    surface->surfaceType = surface_type;
    surface->outputRegisterSize = output_register_size;
    return 0;
}

static int hle_sceGxmDepthStencilSurfaceInit(DepthStencilSurface *surface, uint32_t format, uint32_t type,
    uint32_t stride, void *depth_data, void *stencil_data) {
    if (!surface)
        return ERR_INVALID_POINTER;
    if (stride == 0 || stride % 32)
        return ERR_INVALID_VALUE;
    std::memset(surface, 0, sizeof(*surface));
    surface->control = 1;
    surface->set_stride(stride);
    surface->set_type(type);
    surface->set_format(format);
    surface->depth_data = gaddr(depth_data);
    surface->stencil_data = gaddr(stencil_data);
    surface->background_depth = 1.0f;
    surface->stencil_control = (1u << 8) | (1u << 9);
    return 0;
}

// ---- scenes ----------------------------------------------------------------

static int hle_sceGxmBeginScene(Context *ctx, uint32_t flags, const RenderTarget *rt, const SceGxmValidRegion *valid,
    void *vertex_sync, void *fragment_sync, const ColorSurface *color, const DepthStencilSurface *depth) {
    batch_flush();
    if (!ctx || !rt)
        return ERR_INVALID_POINTER;
    if (ctx->in_scene)
        return ERR_WITHIN_SCENE;
    ctx->in_scene = true;
    ctx->has_color = color != nullptr;
    if (color)
        ctx->color = *color;
    ctx->has_depth = depth != nullptr;
    if (depth)
        ctx->depth = *depth;
    const uint32_t x_max = valid ? valid->xMax : rt->width - 1;
    const uint32_t y_max = valid ? valid->yMax : rt->height - 1;
    set_default_region_clip_and_viewport(ctx, x_max, y_max);

    ctx->target = nullptr;
    if (!video_active() || video_gl_acquire())
        return 0;
    ctx->gl_held = true;
    if (!gl_ready())
        return 0;
    if (color) {
        ctx->target = get_surface(color->data, color->width, color->height, color->strideInPixels, color->colorFormat);
    } else {
        // Depth-only scene: draw into a stand-in keyed by the depth buffer.
        const uint32_t key = depth ? (depth->depth_data | 1) : 1;
        ctx->target = get_surface(key, rt->width, rt->height, rt->width, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR);
    }
    async_collect();
    gl_cache_reset(); // get_surface and the clears below change state
    glBindFramebuffer(GL_FRAMEBUFFER, ctx->target->fbo);
    ctx->target->writes++;
    g_scene_draws = 0;
    // DCRT_CLEAR_COLOR=1 (debugging): start every scene from a cleared
    // colour buffer instead of loading the surface.
    static const bool clear_color = env_flag("DCRT_CLEAR_COLOR");
    if (clear_color) {
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    // A fresh depth/stencil buffer each scene unless the game asks to load it.
    if (!depth || !depth->force_load()) {
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFF);
        glClearDepthf(depth ? depth->background_depth : 1.0f);
        glClearStencil(depth ? depth->stencil() : 0);
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    gl_cache_reset();
    GXM_TRACE("begin scene %#x %ux%u\n", color ? color->data : 0, rt->width, rt->height);
    return 0;
}

static int hle_sceGxmEndScene(Context *ctx, const Notification *vertex_notify, const Notification *fragment_notify) {
    batch_flush();
    if (!ctx)
        return ERR_INVALID_POINTER;
    if (!ctx->in_scene)
        return ERR_NOT_WITHIN_SCENE;
    ProfTimer pt(PROF_END_SCENE);
    ctx->in_scene = false;
    g_scenes++;
    if (ctx->target && g_gl_ok) {
        if (g_invalidate_framebuffer && (!ctx->has_depth || (!ctx->depth.force_load() && !ctx->depth.force_store()))) {
            // The guest can keep depth/stencil across scenes by requesting
            // a load or store. Transient attachments can stay in tile memory.
            constexpr GLenum attachments[] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
            c_glBindFramebuffer(GL_FRAMEBUFFER, ctx->target->fbo);
            g_invalidate_framebuffer(GL_FRAMEBUFFER, 2, attachments);
        }
        if (g_readback)
            write_back(*ctx->target);
        static const bool finish = env_flag("DCRT_GL_FINISH");
        // Submit the scene while the game builds the next one. The override
        // lets the driver defer submission until a subsequent operation.
        static const bool scene_flush = !std::getenv("DCRT_SCENE_FLUSH") || env_flag("DCRT_SCENE_FLUSH");
        if (finish) {
            glFinish(); // debugging: wait for the scene to complete
            if (g_kmsg_fd != -1) {
                char where[96];
                std::snprintf(where, sizeof where, "frame %u end scene %#x (%u draws)", g_frame,
                    ctx->target->address, g_scene_draws);
                kmsg_check(where);
            }
        } else if (scene_flush) {
            glFlush(); // hand the scene to the GPU now
        }
    }
    if (ctx->gl_held)
        video_gl_release();
    ctx->gl_held = false;
    ctx->target = nullptr;
    // Work is complete when the call returns, so notifications fire now.
    if (vertex_notify && vertex_notify->address)
        *gptr<volatile uint32_t>(vertex_notify->address) = vertex_notify->value;
    if (fragment_notify && fragment_notify->address)
        *gptr<volatile uint32_t>(fragment_notify->address) = fragment_notify->value;
    return 0;
}

static int hle_sceGxmDraw(Context *ctx, uint32_t prim, uint32_t index_format, const void *indices, uint32_t count) {
    if (ctx && ctx->in_scene && !ctx->target)
        return 0; // no renderer: accept and drop
    ProfTimer pt(PROF_DRAW);
    return draw(ctx, static_cast<SceGxmPrimitiveType>(prim), static_cast<SceGxmIndexFormat>(index_format), indices,
        count);
}

// ---- state -----------------------------------------------------------------

static void hle_sceGxmSetVertexProgram(Context *ctx, VertexProgram *vp) {
    ctx->vertex_program = vp;
}
static void hle_sceGxmSetFragmentProgram(Context *ctx, FragmentProgram *fp) {
    ctx->fragment_program = fp;
}
static int hle_sceGxmSetVertexStream(Context *ctx, uint32_t index, const void *data) {
    if (!ctx || !data)
        return ERR_INVALID_POINTER;
    if (index >= SCE_GXM_MAX_VERTEX_STREAMS)
        return ERR_INVALID_VALUE;
    ctx->stream_data[index] = data;
    return 0;
}
static int hle_sceGxmSetFragmentTexture(Context *ctx, uint32_t index, const SceGxmTexture *texture) {
    if (!ctx || !texture)
        return ERR_INVALID_POINTER;
    if (index >= SCE_GXM_MAX_TEXTURE_UNITS)
        return ERR_INVALID_VALUE;
    ctx->textures[index] = *texture;
    return 0;
}
static void hle_sceGxmSetCullMode(Context *ctx, uint32_t mode) {
    ctx->cull_mode = static_cast<SceGxmCullMode>(mode);
}
static void hle_sceGxmSetFrontDepthFunc(Context *ctx, uint32_t func) {
    ctx->depth_func = static_cast<SceGxmDepthFunc>(func);
}
static void hle_sceGxmSetFrontDepthWriteEnable(Context *ctx, uint32_t mode) {
    ctx->depth_write = static_cast<SceGxmDepthWriteMode>(mode);
}
static void hle_sceGxmSetFrontStencilFunc(Context *ctx, uint32_t func, uint32_t stencil_fail, uint32_t depth_fail,
    uint32_t depth_pass, uint8_t compare_mask, uint8_t write_mask) {
    ctx->stencil_func = static_cast<SceGxmStencilFunc>(func);
    ctx->stencil_fail = static_cast<SceGxmStencilOp>(stencil_fail);
    ctx->depth_fail = static_cast<SceGxmStencilOp>(depth_fail);
    ctx->depth_pass = static_cast<SceGxmStencilOp>(depth_pass);
    ctx->stencil_compare_mask = compare_mask;
    ctx->stencil_write_mask = write_mask;
}
static void hle_sceGxmSetFrontStencilRef(Context *ctx, uint32_t ref) {
    ctx->stencil_ref = static_cast<uint8_t>(ref);
}
static void hle_sceGxmSetViewport(Context *ctx, float x_offset, float x_scale, float y_offset, float y_scale,
    float z_offset, float z_scale) {
    ctx->viewport_offset[0] = x_offset;
    ctx->viewport_offset[1] = y_offset;
    ctx->viewport_offset[2] = z_offset;
    ctx->viewport_scale[0] = x_scale;
    ctx->viewport_scale[1] = y_scale;
    ctx->viewport_scale[2] = z_scale;
}
static void hle_sceGxmSetViewportEnable(Context *ctx, uint32_t mode) {
    ctx->viewport_mode = static_cast<SceGxmViewportMode>(mode);
}
// Polygon modes and line width have no GLES equivalent that matters here.
static void hle_ignore_state(Context *, uint32_t) {}

// ---- always-on performance recorder ---------------------------------------
// Cheap enough to leave on: one clock read per frame, two small /proc reads
// a second. Prints a line a minute and a summary at exit
// (dcrt_perf_summary), also written to perf.txt in the working directory.
// DCRT_PERF=0 turns it off.
namespace perf {
namespace {
using clk = std::chrono::steady_clock;
const bool on = !std::getenv("DCRT_PERF") || env_flag("DCRT_PERF");
std::mutex mu;
bool started;
clk::time_point t0, last, win_t0, min_t0;
uint64_t frames;
double sum_ms, max_ms;
uint32_t hist[256]; // frame time, 1 ms buckets
uint32_t over50, over100;
// Hitches: frames at least DCRT_HITCH_MS (default 50) and twice the recent
// average. Each gets a "[dcrt] hitch" line with its time split and what
// happened in it (at most 20 lines a minute; all are counted). The cause is
// the biggest part: textures, shaders, other draw prep, present/GPU wait or
// the game itself (CPU time outside the renderer, file loads, waits).
enum { CAUSE_TEX, CAUSE_SHADER, CAUSE_PREP, CAUSE_GPU, CAUSE_GAME, CAUSE_COUNT };
const char *const cause_name[CAUSE_COUNT] = { "textures", "shaders", "draw prep", "present/GPU wait", "game" };
const double hitch_min_ms = [] {
    const char *e = std::getenv("DCRT_HITCH_MS");
    return e && *e ? std::atof(e) : 50.0;
}();
double ema_ms;
uint64_t last_tex, last_shader, last_hash;
uint32_t hitches, hitch_cause[CAUSE_COUNT], m_hitches, m_hitch_lines;
double hitch_ms_total;
// delay calls this run (see dcrt_delay_stats)
uint64_t delay_zero, delay_short, delay_long;
uint32_t win_frames;
std::vector<uint16_t> win_fps10; // fps x10 of each full 1 s window
uint64_t prep_ns, present_ns, last_prep, last_present;
// this minute
uint32_t m_frames, m_idx;
double m_ms, m_max, m_minwin = 1e9;
uint64_t m_prep, m_present;
long rss_kb, hwm_kb, avail_kb, avail_min_kb = -1, total_kb;

long proc_kb(const char *file, const char *key) {
    FILE *f = std::fopen(file, "r");
    if (!f)
        return -1;
    char line[256];
    long v = -1;
    const size_t n = std::strlen(key);
    while (std::fgets(line, sizeof line, f))
        if (!std::strncmp(line, key, n)) {
            v = std::atol(line + n);
            break;
        }
    std::fclose(f);
    return v;
}
// RSS by kind of mapping, from /proc/self/smaps (kernel 4.4 has no
// RssAnon/RssFile lines): anonymous, device (the GPU driver's /dev/mali
// mappings) and file-backed, in KB.
void smaps_rss(long &anon, long &dev, long &file) {
    anon = dev = file = 0;
    FILE *f = std::fopen("/proc/self/smaps", "r");
    if (!f)
        return;
    char line[512];
    int kind = 0; // 0 anon, 1 dev, 2 file
    while (std::fgets(line, sizeof line, f)) {
        const size_t hex = std::strspn(line, "0123456789abcdef");
        if (hex && line[hex] == '-') {
            // "start-end perms offset dev inode   path": the path is the
            // sixth field, absent for anonymous memory.
            const char *q = line;
            for (int field = 0; field < 5 && q; field++) {
                q = std::strchr(q, ' ');
                while (q && *q == ' ')
                    q++;
            }
            if (!q || !*q || *q == '\n' || *q == '[')
                kind = 0;
            else if (!std::strncmp(q, "/dev/", 5))
                kind = 1;
            else
                kind = 2;
        } else if (!std::strncmp(line, "Rss:", 4)) {
            const long kb = std::atol(line + 4);
            (kind == 0 ? anon : kind == 1 ? dev : file) += kb;
        }
    }
    std::fclose(f);
}
double tex_mb() {
    uint64_t b = 0;
    for (auto &t : g_textures)
        b += t.second.size;
    return b / 1048576.0;
}
void sample_ram() {
    rss_kb = proc_kb("/proc/self/status", "VmRSS:");
    hwm_kb = std::max(hwm_kb, proc_kb("/proc/self/status", "VmHWM:"));
    avail_kb = proc_kb("/proc/meminfo", "MemAvailable:");
    if (total_kb <= 0)
        total_kb = proc_kb("/proc/meminfo", "MemTotal:");
    if (avail_kb >= 0 && (avail_min_kb < 0 || avail_kb < avail_min_kb))
        avail_min_kb = avail_kb;
}

// After each frame's display entry. prep/present/tex/shader: the running
// totals of those profile slots (reset by the TRACE_GXM report).
void frame(uint64_t prep, uint64_t present, uint64_t tex, uint64_t shader) {
    if (!on)
        return;
    std::lock_guard<std::mutex> lk(mu);
    const auto now = clk::now();
    const uint64_t dp = prep >= last_prep ? prep - last_prep : prep;
    const uint64_t dq = present >= last_present ? present - last_present : present;
    const uint64_t dt = tex >= last_tex ? tex - last_tex : tex;
    const uint64_t ds = shader >= last_shader ? shader - last_shader : shader;
    last_prep = prep;
    last_present = present;
    last_tex = tex;
    last_shader = shader;
    const uint64_t hash_now = g_prof[PROF_TEX_HASH];
    const double hash_ms = (hash_now >= last_hash ? hash_now - last_hash : hash_now) * 1e-6;
    last_hash = hash_now;
    const FrameEvents ev = g_fev;
    g_fev = FrameEvents{};
    if (!started) {
        started = true;
        t0 = last = win_t0 = min_t0 = now;
        sample_ram();
        return;
    }
    const double ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    frames++;
    sum_ms += ms;
    max_ms = std::max(max_ms, ms);
    hist[std::min<int>(255, static_cast<int>(ms))]++;
    over50 += ms > 50;
    over100 += ms > 100;
    if (ema_ms > 0 && ms >= hitch_min_ms && ms >= 2 * ema_ms) {
        const double tex_ms = dt * 1e-6, sh_ms = ds * 1e-6, prep_ms = dp * 1e-6, gpu_ms = dq * 1e-6;
        const double part[CAUSE_COUNT] = { tex_ms, sh_ms, std::max(0.0, prep_ms - tex_ms - sh_ms), gpu_ms,
            std::max(0.0, ms - std::max(prep_ms, tex_ms + sh_ms) - gpu_ms) };
        int cause = 0;
        for (int i = 1; i < CAUSE_COUNT; i++)
            if (part[i] > part[cause])
                cause = i;
        hitches++;
        m_hitches++;
        hitch_cause[cause]++;
        hitch_ms_total += ms;
        if (m_hitch_lines < 20) {
            m_hitch_lines++;
            std::fprintf(stderr,
                "[dcrt] hitch %.0f ms (usual %.0f) at frame %u, mostly %s: textures %.1f ms (hashing %.1f, decode %.1f,"
                " GL upload %.1f ms; %u uploaded,"
                " %u from ETC2 cache in %.1f ms, %u sent to background, %u landed), shaders %.1f ms (%u translated,"
                " %u loaded, %u linked), other draw prep %.1f, present/GPU wait %.1f, game %.1f ms;"
                " %u surface views made\n",
                ms, ema_ms, g_frame, cause_name[cause], tex_ms, hash_ms, ev.decode_ms, ev.gl_ms, ev.tex_uploads, ev.tex_etc2, ev.etc2_ms, ev.tex_async_queued,
                ev.tex_async_landed, sh_ms, ev.glsl_translated, ev.programs_loaded, ev.programs_linked,
                part[CAUSE_PREP], gpu_ms, part[CAUSE_GAME], ev.surface_views);
        }
    }
    // Recent average, slow enough that one hitch barely moves it.
    ema_ms = ema_ms > 0 ? ema_ms + (std::min(ms, 4 * ema_ms) - ema_ms) * 0.05 : ms;
    prep_ns += dp;
    present_ns += dq;
    m_frames++;
    m_ms += ms;
    m_max = std::max(m_max, ms);
    m_prep += dp;
    m_present += dq;
    win_frames++;
    const double win_s = std::chrono::duration<double>(now - win_t0).count();
    if (win_s >= 1.0) {
        const double fps = win_frames / win_s;
        win_fps10.push_back(static_cast<uint16_t>(std::min(6000.0, fps * 10 + 0.5)));
        m_minwin = std::min(m_minwin, fps);
        win_frames = 0;
        win_t0 = now;
        sample_ram();
    }
    if (std::chrono::duration<double>(now - min_t0).count() >= 60.0 && m_frames) {
        const double f = 1e-6 / m_frames, avg = m_ms / m_frames;
        const double prep_ms = m_prep * f, pres_ms = m_present * f;
        std::fprintf(stderr,
            "[dcrt] perf minute %u: avg %.1f fps, slowest second %.1f fps, worst frame %.0f ms;"
            " per frame game %.1f + draw prep %.1f + present/GPU wait %.1f ms; RSS %ld MB, available %ld MB;"
            " %zu textures (%.0f MB), %u evicted, %zu surfaces\n",
            ++m_idx, 1000.0 / avg, m_minwin, m_max, std::max(0.0, avg - prep_ms - pres_ms), prep_ms, pres_ms,
            rss_kb / 1024, avail_kb / 1024, g_textures.size(), tex_mb(), g_tex_evicted, g_surfaces.size());
        {
            const double secs = std::max(1e-3, std::chrono::duration<double>(now - min_t0).count());
            uint32_t z = 0, sh = 0, lg = 0;
            if (dcrt_delay_stats)
                dcrt_delay_stats(&z, &sh, &lg);
            delay_zero += z;
            delay_short += sh;
            delay_long += lg;
            std::fprintf(stderr,
                "[dcrt] perf waits %u: %u hitches (%u logged); sceKernelDelayThread a second: %.0f of 0 us,"
                " %.0f under 1 ms, %.0f of 1 ms or more\n",
                m_idx, m_hitches, m_hitch_lines, z / secs, sh / secs, lg / secs);
            m_hitches = m_hitch_lines = 0;
        }
        // Where the memory goes, to find growth that isn't textures:
        // anonymous (heap, game memory) vs file/shared mappings (GPU driver),
        // the C heap, and the renderer's own pools and caches.
        {
long anon_kb, dev_kb, file_kb;
            smaps_rss(anon_kb, dev_kb, file_kb);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            const struct mallinfo mi = mallinfo(); // mallinfo2 needs glibc 2.33; the O30S has older
#pragma GCC diagnostic pop
            size_t pooled = 0;
            for (Ring *r : { &g_vertex_ring, &g_index_ring, &g_uniform_ring }) {
                pooled += r->free_list.size();
                for (auto &v : r->in_flight)
                    pooled += v.size();
            }
            size_t async_q;
            {
                std::lock_guard<std::mutex> l(g_async.m);
                async_q = g_async.todo.size() + g_async.done.size();
            }
            std::fprintf(stderr,
                "[dcrt] perf memory %u: anon %ld MB, device %ld MB, file %ld MB; heap in use %u MB, free %u MB,"
                " mmapped %u MB; %zu GL buffers pooled, %zu programs, %zu shader sources, %u surface views,"
                " %zu async textures queued\n",
                m_idx, anon_kb / 1024, dev_kb / 1024, file_kb / 1024, static_cast<unsigned>(mi.uordblks) >> 20,
                static_cast<unsigned>(mi.fordblks) >> 20, static_cast<unsigned>(mi.hblkhd) >> 20, pooled,
                g_programs.size(), g_shader_src.size(), g_surface_views, async_q);
        }
        m_frames = 0;
        m_ms = m_max = 0;
        m_minwin = 1e9;
        m_prep = m_present = 0;
        min_t0 = now;
    }
}

void summary(const char *why) {
    if (!on)
        return;
    std::unique_lock<std::mutex> lk(mu, std::try_to_lock); // may be called mid-frame from another thread
    static bool done;
    if (done)
        return;
    done = true;
    sample_ram();
    char out[2048];
    int n = 0;
    auto add = [&](const char *fmt, auto... a) {
        if (n < static_cast<int>(sizeof out))
            n += std::snprintf(out + n, sizeof out - n, fmt, a...);
    };
    const double secs = started ? std::chrono::duration<double>(last - t0).count() : 0;
    add("[dcrt] perf summary (%s): %.0f s, %llu frames\n", why, secs, static_cast<unsigned long long>(frames));
    if (frames) {
        std::vector<uint16_t> w = win_fps10;
        std::sort(w.begin(), w.end());
        auto wp = [&](double p) { return w.empty() ? 0.0 : w[std::min(w.size() - 1, size_t(p * w.size()))] / 10.0; };
        add("[dcrt] perf fps: avg %.1f; 1 s windows: slowest %.1f, 5%% low %.1f, median %.1f, best %.1f\n",
            frames / std::max(secs, 1e-3), wp(0), wp(0.05), wp(0.5), w.empty() ? 0.0 : w.back() / 10.0);
        auto pct = [&](double p) {
            uint64_t need = static_cast<uint64_t>(p * frames), c = 0;
            for (int i = 0; i < 256; i++)
                if ((c += hist[i]) > need)
                    return i + 1;
            return 256;
        };
        const double avg = sum_ms / frames, f = 1e-6 / frames;
        add("[dcrt] perf frame time: avg %.1f ms, 99%% under %d ms, worst %.0f ms; over 50 ms: %u, over 100 ms: %u\n",
            avg, pct(0.99), max_ms, over50, over100);
        add("[dcrt] perf per frame: game %.1f + draw prep %.1f + present/GPU wait %.1f ms\n",
            std::max(0.0, avg - prep_ns * f - present_ns * f), prep_ns * f, present_ns * f);
        add("[dcrt] perf hitches: %u (avg %.0f ms): textures %u, shaders %u, draw prep %u, present/GPU wait %u,"
            " game %u\n", hitches, hitches ? hitch_ms_total / hitches : 0.0, hitch_cause[CAUSE_TEX],
            hitch_cause[CAUSE_SHADER], hitch_cause[CAUSE_PREP], hitch_cause[CAUSE_GPU], hitch_cause[CAUSE_GAME]);
        {
            uint32_t z = 0, sh = 0, lg = 0;
            if (dcrt_delay_stats && lk.owns_lock())
                dcrt_delay_stats(&z, &sh, &lg);
            const double d = std::max(secs, 1e-3);
            add("[dcrt] perf sceKernelDelayThread a second: %.0f of 0 us, %.0f under 1 ms, %.0f of 1 ms or more\n",
                (delay_zero + z) / d, (delay_short + sh) / d, (delay_long + lg) / d);
        }
    }
    add("[dcrt] perf RAM: peak RSS %ld MB, lowest available %ld MB, total %ld MB\n", hwm_kb / 1024,
        avail_min_kb / 1024, total_kb / 1024);
    {
        char a[320] = "";
        if (dcrt_audio_summary)
            dcrt_audio_summary(a, sizeof a);
        add("%s", a);
    }
    std::fputs(out, stderr);
    if (FILE *p = std::fopen("perf.txt", "w")) {
        std::fputs(out, p);
        std::fclose(p);
    }
}
} // namespace
} // namespace perf

void dcrt_perf_summary(const char *why) { perf::summary(why); }

// ---- display ---------------------------------------------------------------

// The swap callback runs on the display queue thread on the Vita once the
// GPU is done. Drawing is already finished when this is called.
static int hle_sceGxmDisplayQueueAddEntry(void *old_buffer, void *new_buffer, const void *data) {
    batch_flush();
    // DCRT_SLOW_FRAME=ms (debugging): sleep that long every frame, to tell
    // game-timing problems from GPU ones.
    static const long slow_ms = std::getenv("DCRT_SLOW_FRAME") ? std::atol(std::getenv("DCRT_SLOW_FRAME")) : 0;
    if (slow_ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms));
    {
        static int mid_scene_logged;
        bool mid = false;
        for (Context *c : g_contexts)
            mid |= c->in_scene;
        if (mid && mid_scene_logged < 3) {
            mid_scene_logged++;
            GXM_LOG("display queue entry while a scene is open (frame %u)\n", g_frame);
        }
    }
    g_vertex_ring.frame_done(g_frame);
    g_index_ring.frame_done(g_frame);
    g_uniform_ring.frame_done(g_frame);
    texture_evict();
    g_frame++;
    perf::frame(g_prof[PROF_DRAW] + g_prof[PROF_END_SCENE], g_prof[PROF_PRESENT],
        g_prof[PROF_TEX_UPLOAD] + g_prof[PROF_TEX_HASH], g_prof[PROF_SHADER]);
    if (g_trace && (g_frame <= 3 || g_frame % 60 == 0)) {
        static auto last = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        double secs = std::chrono::duration<double>(now - last).count();
        last = now;
        kmsg_check("frame report");

        GXM_LOG("frame %u: %u scenes, %u draws since last report, %zu textures, %zu surfaces, %.1f fps, %u gpu faults seen\n",
            g_frame, g_scenes, g_draws, g_textures.size(), g_surfaces.size(),
            (g_frame > 3 && secs > 0) ? 60.0 / secs : 0.0, g_kmsg_faults);
        static const char *const etc2_cache = std::getenv("DCRT_ETC2_CACHE");
        if (etc2_cache && *etc2_cache) {
            size_t active = 0, cached = 0;
            for (const auto &[key, texture] : g_textures) {
                if (g_frame - texture.used_frame > 60)
                    continue;
                ++active;
                cached += texture.cached_etc2;
            }
            GXM_LOG("frame %u ETC2 textures used: %zu/%zu\n", g_frame, cached, active);
        }
        if (g_frame > 3) {
            const double f = 1e-6 / 60.0; // ns per 60 frames -> ms per frame
            const double frame_ms = secs * 1000.0 / 60.0;
            const double gl = (g_prof[PROF_DRAW] + g_prof[PROF_END_SCENE] + g_prof[PROF_PRESENT]) * f;
            if (g_batch_flushes)
                GXM_LOG("frame %u batching: %.0f draws a frame merged into %.0f GL draws (%.0f plain-colour)\n",
                    g_frame, g_batched_draws / 60.0, g_batch_flushes / 60.0, g_white_draws / 60.0);
            g_batched_draws = g_batch_flushes = g_white_draws = 0;
            {
                static uint32_t last_sum = 0;
                const uint32_t sum = g_sc.loaded + g_sc.saved + g_sc.glsl_hits;
                if (g_sc.on && sum != last_sum)
                    GXM_LOG("frame %u shader cache: %u programs loaded, %u saved, %u translations reused\n", g_frame,
                        g_sc.loaded, g_sc.saved, g_sc.glsl_hits);
                last_sum = sum;
            }
            {
                std::string br;
                for (int k = 0; k < BRK_N; k++)
                    if (g_brk[k])
                        br += std::string(br.empty() ? "" : ", ") + g_brk_names[k] + " " + std::to_string(g_brk[k] / 60);
                if (!br.empty())
                    GXM_LOG("frame %u batch breaks a frame: %s\n", g_frame, br.c_str());
                std::memset(g_brk, 0, sizeof g_brk);
                std::vector<std::pair<uint32_t, uint64_t>> top;
                for (auto &e : g_brk_pairs)
                    top.emplace_back(e.second, e.first);
                std::sort(top.begin(), top.end(), [](auto &a, auto &c) { return a.first > c.first; });
                std::string tl;
                for (size_t k = 0; k < top.size() && k < 6; k++) {
                    char t[96];
                    std::snprintf(t, sizeof t, "%s%s vp %07x fp %07x: %u", k ? "; " : "",
                        g_brk_names[top[k].second >> 56], unsigned(top[k].second >> 28) & 0xfffffff,
                        unsigned(top[k].second) & 0xfffffff, top[k].first / 60);
                    tl += t;
                }
                if (!tl.empty())
                    GXM_LOG("frame %u top breaks a frame: %s\n", g_frame, tl.c_str());
                g_brk_pairs.clear();
            }
            GXM_LOG("frame %u time: %.1f ms/frame = draws %.1f (textures %.1f: hash %.1f, upload %.1f; shaders %.1f;"
                    " upload+glDrawElements %.1f; program %.1f, uniforms+depth state %.1f, blend+textures %.1f,"
                    " vertex streams %.1f; batch adds %.1f) + end scene %.1f + present %.1f + game %.1f\n",
                g_frame, frame_ms, g_prof[PROF_DRAW] * f, g_prof[PROF_TEX_BIND] * f, g_prof[PROF_TEX_HASH] * f,
                g_prof[PROF_TEX_UPLOAD] * f, g_prof[PROF_SHADER] * f, g_prof[PROF_GL_DRAW] * f,
                g_prof[PROF_PROGRAM] * f, g_prof[PROF_UNIFORMS] * f, g_prof[PROF_STATE] * f, g_prof[PROF_ATTRIBS] * f,
                g_prof[PROF_BATCH] * f, g_prof[PROF_END_SCENE] * f, g_prof[PROF_PRESENT] * f, frame_ms - gl);
            GXM_LOG("frame %u texture checks: %.0f KB full hashes + %.0f KB samples a frame\n", g_frame,
                g_hash_full_bytes / 60.0 / 1024, g_hash_sample_bytes / 60.0 / 1024);
            g_hash_full_bytes = g_hash_sample_bytes = 0;
            GXM_LOG("frame %u texture params: %.1f set, %.1f skipped a frame\n", g_frame,
                g_tex_param_sets / 60.0, g_tex_param_skips / 60.0);
            g_tex_param_sets = g_tex_param_skips = 0;
            GXM_LOG("frame %u draw detail: batch flush pack %.1f, buffer upload %.1f, setup %.1f, glDrawElements %.1f;"
                    " single draws uniforms %.1f, glDrawElements %.1f; batch keys %.1f ms/frame\n",
                g_frame, g_prof[PROF_F_PACK] * f, g_prof[PROF_F_UPLOAD] * f, g_prof[PROF_F_SETUP] * f,
                g_prof[PROF_F_DRAW] * f, g_prof[PROF_U_PACK] * f, g_prof[PROF_U_DRAW] * f, g_prof[PROF_KEY] * f);
        }
        std::memset(g_prof, 0, sizeof g_prof);
        perf::last_prep = perf::last_present = 0;
        g_scenes = g_draws = 0;
    }
    if (g_display_cb)
        g_display_cb(data);
    return 0;
}

int gxm_present_surface(const void *base, uint32_t width, uint32_t height) {
    batch_flush();
    ProfTimer pt(PROF_PRESENT);
    if (g_frame <= 2 || g_frame % 300 == 0) {
        char when[32];
        std::snprintf(when, sizeof when, "frame %u", g_frame);
        if (dc_reinstall_fault_handlers)
            dc_reinstall_fault_handlers(when);
    }
    if (!g_gl_ok)
        return 0;
    auto it = g_surfaces.find(gaddr(base));
    if (it == g_surfaces.end() || !it->second.texture)
        return 0;
    // DCRT_DUMP_FRAMES=300,900 writes those presented frames to frameN.ppm
    // in the working directory, to see what the GPU drew.
    static const char *dump = std::getenv("DCRT_DUMP_FRAMES");
    // A file named dcrt_shot in the working directory asks for the next
    // frame (checked every 30 frames); it is removed once written.
    bool shot = false;
    if (g_frame % 30 == 0 && access("dcrt_shot", F_OK) == 0) {
        shot = true;
        unlink("dcrt_shot");
    }
    if (dump || shot) {
        bool want = shot;
        for (const char *p = dump ? dump : ""; *p;) {
            char *end;
            unsigned long n = std::strtoul(p, &end, 10);
            if (end == p) break;
            if (n == g_frame) want = true;
            p = *end ? end + 1 : end;
        }
        if (want && !video_gl_acquire()) {
            const Surface &s = it->second;
            std::vector<uint8_t> px(static_cast<size_t>(s.gl_width) * s.gl_height * 4);
            glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, static_cast<GLsizei>(s.gl_width), static_cast<GLsizei>(s.gl_height), GL_RGBA,
                GL_UNSIGNED_BYTE, px.data());
            char name[64];
            std::snprintf(name, sizeof name, "frame%u.ppm", g_frame);
            if (FILE *f = std::fopen(name, "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", s.gl_width, s.gl_height);
                for (size_t i = 0; i < px.size(); i += 4)
                    std::fwrite(&px[i], 1, 3, f);
                std::fclose(f);
                GXM_LOG("wrote %s (surface %#x, format %#x)\n", name, s.address, s.format);
            }
            video_gl_release();
            gl_cache_reset();
        }
    }
    if (g_kmsg_fd != -1 && !video_gl_acquire()) {
        char where[64];
        std::snprintf(where, sizeof where, "frame %u before present", g_frame);
        kmsg_check(where);
        video_gl_release();
    }
    video_present_texture(it->second.texture, std::min(width, it->second.width), std::min(height, it->second.height));
    gl_cache_reset();
    if (g_kmsg_fd != -1 && !video_gl_acquire()) {
        glFinish();
        char where[64];
        std::snprintf(where, sizeof where, "frame %u after present", g_frame);
        kmsg_check(where);
        video_gl_release();
    }
    return 1;
}

int gxm_read_surface(const void *base) {
    if (!g_gl_ok)
        return 0;
    auto it = g_surfaces.find(gaddr(base));
    if (it == g_surfaces.end() || video_gl_acquire())
        return 0;
    write_back(it->second);
    video_gl_release();
    return 1;
}

const HleNamed hle_gxm_table[] = {
    HLE("SceGxm", sceGxmInitialize),
    HLE_AS("SceGxm", "sceGxmTerminate", hle_ok),
    HLE_AS("SceGxm", "sceGxmMapMemory", hle_ok),
    HLE_AS("SceGxm", "sceGxmUnmapMemory", hle_ok),
    HLE_AS("SceGxm", "sceGxmMapVertexUsseMemory", hle_ok),
    HLE_AS("SceGxm", "sceGxmUnmapVertexUsseMemory", hle_ok),
    HLE_AS("SceGxm", "sceGxmMapFragmentUsseMemory", hle_ok),
    HLE_AS("SceGxm", "sceGxmUnmapFragmentUsseMemory", hle_ok),
    HLE("SceGxm", sceGxmCreateContext),
    HLE("SceGxm", sceGxmDestroyContext),
    HLE("SceGxm", sceGxmReserveVertexDefaultUniformBuffer),
    HLE("SceGxm", sceGxmReserveFragmentDefaultUniformBuffer),
    HLE("SceGxm", sceGxmCreateRenderTarget),
    HLE("SceGxm", sceGxmDestroyRenderTarget),
    HLE("SceGxm", sceGxmSyncObjectCreate),
    HLE_AS("SceGxm", "sceGxmSyncObjectDestroy", hle_free1),
    HLE("SceGxm", sceGxmShaderPatcherCreate),
    HLE_AS("SceGxm", "sceGxmShaderPatcherDestroy", hle_free1),
    HLE("SceGxm", sceGxmShaderPatcherRegisterProgram),
    HLE_AS("SceGxm", "sceGxmShaderPatcherUnregisterProgram", hle_ok),
    HLE("SceGxm", sceGxmShaderPatcherGetProgramFromId),
    HLE("SceGxm", sceGxmShaderPatcherCreateVertexProgram),
    HLE("SceGxm", sceGxmShaderPatcherCreateFragmentProgram),
    HLE("SceGxm", sceGxmShaderPatcherReleaseVertexProgram),
    HLE("SceGxm", sceGxmShaderPatcherReleaseFragmentProgram),
    HLE("SceGxm", sceGxmProgramGetParameterCount),
    HLE("SceGxm", sceGxmProgramGetParameter),
    HLE("SceGxm", sceGxmProgramParameterGetResourceIndex),
    HLE("SceGxm", sceGxmSetUniformDataF),
    HLE("SceGxm", sceGxmTextureInitLinear),
    HLE("SceGxm", sceGxmTextureInitSwizzled),
    HLE("SceGxm", sceGxmTextureInitSwizzledArbitrary),
    HLE("SceGxm", sceGxmTextureInitCube),
    HLE("SceGxm", sceGxmTextureInitCubeArbitrary),
    HLE("SceGxm", sceGxmTextureInitTiled),
    HLE("SceGxm", sceGxmTextureGetFormat),
    HLE("SceGxm", sceGxmTextureGetWidth),
    HLE("SceGxm", sceGxmTextureGetHeight),
    HLE("SceGxm", sceGxmTextureSetMagFilter),
    HLE("SceGxm", sceGxmTextureSetMinFilter),
    HLE("SceGxm", sceGxmTextureSetMipFilter),
    HLE("SceGxm", sceGxmTextureSetMipmapCount),
    HLE("SceGxm", sceGxmTextureSetPalette),
    HLE("SceGxm", sceGxmTextureSetUAddrMode),
    HLE("SceGxm", sceGxmTextureSetVAddrMode),
    HLE("SceGxm", sceGxmColorSurfaceInit),
    HLE("SceGxm", sceGxmDepthStencilSurfaceInit),
    HLE("SceGxm", sceGxmBeginScene),
    HLE("SceGxm", sceGxmEndScene),
    HLE("SceGxm", sceGxmDraw),
    HLE("SceGxm", sceGxmSetVertexProgram),
    HLE("SceGxm", sceGxmSetFragmentProgram),
    HLE("SceGxm", sceGxmSetVertexStream),
    HLE("SceGxm", sceGxmSetFragmentTexture),
    HLE("SceGxm", sceGxmSetCullMode),
    HLE("SceGxm", sceGxmSetFrontDepthFunc),
    HLE("SceGxm", sceGxmSetFrontDepthWriteEnable),
    HLE("SceGxm", sceGxmSetFrontStencilFunc),
    HLE("SceGxm", sceGxmSetFrontStencilRef),
    HLE("SceGxm", sceGxmSetViewport),
    HLE("SceGxm", sceGxmSetViewportEnable),
    HLE_AS("SceGxm", "sceGxmSetFrontPolygonMode", hle_ignore_state),
    HLE_AS("SceGxm", "sceGxmSetBackPolygonMode", hle_ignore_state),
    HLE_AS("SceGxm", "sceGxmSetFrontPointLineWidth", hle_ignore_state),
    HLE("SceGxm", sceGxmDisplayQueueAddEntry),
    HLE_AS("SceGxm", "sceGxmDisplayQueueFinish", hle_ok),
    HLE_AS("SceGxm", "sceGxmFinish", hle_ok),
    HLE_AS("SceGxm", "sceGxmPadHeartbeat", hle_ok),
};
const unsigned hle_gxm_count = sizeof(hle_gxm_table) / sizeof(hle_gxm_table[0]);

} // extern "C"
