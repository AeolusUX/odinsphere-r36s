/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osrt/hle.h"
#include "gxp.h"
#include "gles.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GXM_UNINITIALIZED ((int32_t)0x805B0000u)
#define GXM_OUT_OF_MEMORY ((int32_t)0x805B0002u)
#define GXM_INVALID_VALUE ((int32_t)0x805B0003u)
#define GXM_INVALID_POINTER ((int32_t)0x805B0004u)
#define GXM_INVALID_ALIGNMENT ((int32_t)0x805B0005u)
#define GXM_NOT_WITHIN_SCENE ((int32_t)0x805B0006u)
#define GXM_WITHIN_SCENE ((int32_t)0x805B0007u)
#define GXM_NULL_PROGRAM ((int32_t)0x805B0008u)
#define GXM_UNSUPPORTED ((int32_t)0x805B0009u)
#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

static int trace_gxm(atomic_uint *count)
{
    const char *value = getenv("OSRT_GXM_TRACE");
    return value && !strcmp(value, "1") &&
           atomic_fetch_add_explicit(count, 1, memory_order_relaxed) < 12;
}

/* The Vita ABI fixes the callback address to 32 bits. */
typedef struct {
    uint32_t flags;
    uint32_t pending_swaps;
    uint32_t display_callback;
    uint32_t callback_data_size;
    uint32_t parameter_buffer_size;
} GxmInitParams;

_Static_assert(sizeof(GxmInitParams) == 20, "Vita GXM init ABI");

static pthread_mutex_t gxm_lock = PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static GxmInitParams configuration;

typedef struct {
    uintptr_t base;
    uint32_t size, access;
    uint32_t usse_offset;
} GxmMapping;

typedef struct {
    uint32_t base, size;
} GxmGuestBuffer;

typedef struct {
    GxmGuestBuffer host, vdm, vertex, fragment, fragment_usse;
    uint32_t fragment_usse_offset;
} GxmContextParams;

_Static_assert(sizeof(GxmContextParams) == 44, "Vita GXM context ABI");

typedef struct {
    uint32_t flags;
    uint16_t width, height, scenes, multisample_mode;
    uint32_t multisample_locations;
    int32_t driver_memblock;
} GxmRenderTargetParams;

_Static_assert(sizeof(GxmRenderTargetParams) == 20, "Vita GXM render target ABI");

typedef struct GxmRenderTarget {
    GxmRenderTargetParams params;
    struct GxmRenderTarget *next;
} GxmRenderTarget;

/* Surfaces are copied by value by the guest. Keep OSRT metadata inline
 * within the 48-byte GXM color surface ABI. */
typedef struct {
    uint32_t data, width, height, stride, format, type, scale, output_size;
    uint32_t reserved[4];
} GxmColorSurface;

_Static_assert(sizeof(GxmColorSurface) == 48, "Vita GXM color surface ABI");

typedef struct {
    uint32_t words[4];
} GxmTexture;

typedef struct GxmContext {
    GxmContextParams params;
    struct GxmContext *next;
    int in_scene, vertex_uniforms_ready, fragment_uniforms_ready, viewport_disabled;
    GxmColorSurface color;
    uint32_t clip_mode, clip_min_x, clip_min_y, clip_max_x, clip_max_y;
    int viewport_set;
    float viewport_x_offset, viewport_x_scale, viewport_y_offset, viewport_y_scale;
    float viewport_z_offset, viewport_z_scale;
    uint32_t front_polygon, back_polygon, cull_mode;
    OsrtDepthStencil tests;
    uint32_t *scene_depth;
    size_t scene_depth_capacity;
    int has_depth;
    const struct GxmVertexProgram *vertex_program;
    const struct GxmFragmentProgram *fragment_program;
    const void *vertex_stream;
    GxmTexture fragment_texture;
    float vertex_uniforms[18], fragment_uniforms[4];
} GxmContext;

typedef struct {
    uint32_t format, depth_data, stencil_data;
    float background_depth;
    uint32_t stride_and_layout;
} GxmDepthSurface;

_Static_assert(sizeof(GxmTexture) == 16, "Vita GXM texture ABI");
_Static_assert(sizeof(GxmDepthSurface) == 20, "Vita GXM depth surface ABI");

typedef struct GxmSyncObject {
    struct GxmSyncObject *next;
} GxmSyncObject;

typedef struct {
    uint32_t user_data, host_alloc, host_free, buffer_alloc, buffer_free;
    GxmGuestBuffer buffer;
    uint32_t vertex_alloc, vertex_free;
    GxmGuestBuffer vertex;
    uint32_t vertex_offset;
    uint32_t fragment_alloc, fragment_free;
    GxmGuestBuffer fragment;
    uint32_t fragment_offset;
} GxmPatcherParams;

_Static_assert(sizeof(GxmPatcherParams) == 68, "Vita GXM shader patcher ABI");

typedef struct GxmPatcher {
    GxmPatcherParams params;
    struct GxmPatcher *next;
} GxmPatcher;

typedef struct GxmProgram {
    const GxmPatcher *owner;
    const void *blob;
    uint32_t size;
    struct GxmProgram *next;
} GxmProgram;

typedef OsrtGlesAttribute GxmVertexAttribute;

typedef struct {
    uint16_t stride, index_source;
} GxmVertexStream;

_Static_assert(sizeof(GxmVertexAttribute) == 8, "Vita GXM attribute ABI");
_Static_assert(sizeof(GxmVertexStream) == 4, "Vita GXM stream ABI");

typedef struct GxmVertexProgram {
    const GxmPatcher *owner;
    GxmVertexAttribute attributes[3];
    uint32_t attribute_count;
    uint32_t uniform_floats;
    GxmVertexStream stream;
    char source[GXP_SOURCE_SIZE];
    struct GxmVertexProgram *next;
} GxmVertexProgram;

typedef struct GxmFragmentProgram {
    const GxmPatcher *owner;
    uint32_t output_format, multisample, blend;
    int has_blend;
    int has_sampler;
    GxpFragmentBlend native_blend;
    uint32_t uniform_floats;
    char source[GXP_SOURCE_SIZE];
    struct GxmFragmentProgram *next;
} GxmFragmentProgram;

static GxmMapping mappings[128];
static GxmMapping vertex_usse[32], fragment_usse[32];
static uint32_t vertex_cursor, fragment_cursor;
static GxmContext *contexts;
static GxmRenderTarget *render_targets;
static GxmSyncObject *sync_objects;
static pthread_mutex_t display_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static GxmPatcher *patchers;
static GxmProgram *programs;
static GxmVertexProgram *vertex_programs;
static GxmFragmentProgram *fragment_programs;

static int32_t gxm_initialize(const GxmInitParams *params)
{
    if (!params)
        return (int32_t)0x805B0004u;
    if (params->parameter_buffer_size < 0x40000u)
        return (int32_t)0x805B0003u;
    pthread_mutex_lock(&gxm_lock);
    if (initialized) {
        pthread_mutex_unlock(&gxm_lock);
        return (int32_t)0x805B0001u;
    }
    configuration = *params;
    initialized = 1;
    fprintf(stderr, "GXM init flags=%#x pending=%u callback=%#x data=%u "
                    "parameter_buffer=%u\n",
            configuration.flags, configuration.pending_swaps,
            configuration.display_callback, configuration.callback_data_size,
            configuration.parameter_buffer_size);
    pthread_mutex_unlock(&gxm_lock);
    return 0;
}

static int32_t gxm_terminate(void)
{
    pthread_mutex_lock(&gxm_lock);
    int32_t status = initialized ? 0 : GXM_UNINITIALIZED;
    initialized = 0;
    osrt_gles_reset();
    configuration = (GxmInitParams){0};
    while (contexts) {
        GxmContext *context = contexts;
        contexts = context->next;
        free(context->scene_depth);
        free(context);
    }
    while (render_targets) {
        GxmRenderTarget *target = render_targets;
        render_targets = target->next;
        free(target);
    }
    while (sync_objects) {
        GxmSyncObject *object = sync_objects;
        sync_objects = object->next;
        free(object);
    }
    while (patchers) {
        GxmPatcher *patcher = patchers;
        patchers = patcher->next;
        free(patcher);
    }
    while (programs) {
        GxmProgram *program = programs;
        programs = program->next;
        free(program);
    }
    while (vertex_programs) {
        GxmVertexProgram *program = vertex_programs;
        vertex_programs = program->next;
        free(program);
    }
    while (fragment_programs) {
        GxmFragmentProgram *program = fragment_programs;
        fragment_programs = program->next;
        free(program);
    }
    memset(mappings, 0, sizeof(mappings));
    memset(vertex_usse, 0, sizeof(vertex_usse));
    memset(fragment_usse, 0, sizeof(fragment_usse));
    vertex_cursor = fragment_cursor = 0;
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t map_range(void *base, uint32_t size, uint32_t access,
                         GxmMapping *entries, size_t count,
                         uint32_t *cursor, uint32_t *offset)
{
    if (!base)
        return GXM_INVALID_POINTER;
    uintptr_t begin = (uintptr_t)base;
    if (!size || !access || (access & ~3u) || size > UINTPTR_MAX - begin)
        return GXM_INVALID_VALUE;
    if (osrt_hle_find_memblock(base, size) < 0)
        return GXM_INVALID_VALUE;
    uintptr_t end = begin + size;
    GxmMapping *available = NULL;
    pthread_mutex_lock(&gxm_lock);
    int32_t result = GXM_UNINITIALIZED;
    if (!initialized)
        goto done;
    for (size_t i = 0; i < count; i++) {
        GxmMapping *entry = &entries[i];
        if (!entry->size) {
            if (!available)
                available = entry;
        } else if (begin < entry->base + entry->size && entry->base < end) {
            result = GXM_INVALID_VALUE;
            goto done;
        }
    }
    result = GXM_OUT_OF_MEMORY;
    if (available && (!cursor || size <= UINT32_MAX - *cursor)) {
        *available = (GxmMapping){.base = begin, .size = size, .access = access};
        if (cursor) {
            available->usse_offset = *cursor;
            *offset = *cursor;
            *cursor += size;
        }
        result = 0;
    }
done:
    pthread_mutex_unlock(&gxm_lock);
    return result;
}

static int32_t unmap_range(void *base, GxmMapping *entries, size_t count)
{
    if (!base)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    int32_t result = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    for (size_t i = 0; initialized && i < count; i++) {
        if (entries[i].base == (uintptr_t)base) {
            entries[i] = (GxmMapping){0};
            result = 0;
            break;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return result;
}

static int32_t gxm_map_memory(void *base, uint32_t size, uint32_t access)
{
    return map_range(base, size, access, mappings, ARRAY_COUNT(mappings),
                     NULL, NULL);
}

static int32_t gxm_unmap_memory(void *base)
{
    return unmap_range(base, mappings, ARRAY_COUNT(mappings));
}

static int32_t gxm_map_usse(void *base, uint32_t size, uint32_t *offset,
                            GxmMapping *entries, size_t count, uint32_t *cursor)
{
    if (!offset)
        return GXM_INVALID_POINTER;
    if (((uintptr_t)base | size) & 0xfffu)
        return GXM_INVALID_ALIGNMENT;
    return map_range(base, size, 1, entries, count, cursor, offset);
}

static int32_t gxm_map_vertex_usse(void *base, uint32_t size, uint32_t *offset)
{
    return gxm_map_usse(base, size, offset, vertex_usse,
                        ARRAY_COUNT(vertex_usse), &vertex_cursor);
}

static int32_t gxm_map_fragment_usse(void *base, uint32_t size, uint32_t *offset)
{
    return gxm_map_usse(base, size, offset, fragment_usse,
                        ARRAY_COUNT(fragment_usse), &fragment_cursor);
}

static int32_t gxm_unmap_vertex_usse(void *base)
{
    return unmap_range(base, vertex_usse, ARRAY_COUNT(vertex_usse));
}

static int32_t gxm_unmap_fragment_usse(void *base)
{
    return unmap_range(base, fragment_usse, ARRAY_COUNT(fragment_usse));
}

/* Called with gxm_lock held. */
static const GxmMapping *find_mapping(const GxmGuestBuffer *buffer,
                                       const GxmMapping *entries, size_t count)
{
    if (!buffer->base || !buffer->size ||
        osrt_hle_find_memblock((const void *)(uintptr_t)buffer->base,
                              buffer->size) < 0)
        return NULL;
    for (size_t i = 0; i < count; i++) {
        const GxmMapping *range = &entries[i];
        if (range->size && buffer->base >= range->base) {
            uintptr_t offset = buffer->base - range->base;
            if (offset < range->size && buffer->size <= range->size - offset)
                return range;
        }
    }
    return NULL;
}

static int32_t gxm_create_context(const GxmContextParams *params,
                                  GxmContext **output)
{
    if (!params || !output || !params->host.base)
        return GXM_INVALID_POINTER;
    if (params->host.size < 2048u)
        return GXM_INVALID_VALUE;
    pthread_mutex_lock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (!initialized)
        goto done;
    status = GXM_INVALID_VALUE;
    const GxmMapping *usse = find_mapping(&params->fragment_usse, fragment_usse,
                                          ARRAY_COUNT(fragment_usse));
    if (!find_mapping(&params->vdm, mappings, ARRAY_COUNT(mappings)) ||
        !find_mapping(&params->vertex, mappings, ARRAY_COUNT(mappings)) ||
        !find_mapping(&params->fragment, mappings, ARRAY_COUNT(mappings)) ||
        !usse || params->fragment_usse_offset !=
                 usse->usse_offset + (params->fragment_usse.base - usse->base)) {
        fprintf(stderr, "GXM context ring validation failed\n");
        goto done;
    }
    status = GXM_OUT_OF_MEMORY;
    GxmContext *context = calloc(1, sizeof(*context));
    if (!context)
        goto done;
    context->params = *params;
    context->tests = (OsrtDepthStencil){.depth_func = 3, .depth_write = 1,
                                       .stencil_func = 7, .compare_mask = 255, .write_mask = 255};
    context->next = contexts;
    contexts = context;
    *output = context;
    fprintf(stderr, "GXM context host=%u vdm=%u vertex=%u fragment=%u usse=%u\n",
            params->host.size, params->vdm.size, params->vertex.size,
            params->fragment.size, params->fragment_usse.size);
    status = 0;
done:
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_destroy_context(GxmContext *context)
{
    if (!context)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmContext **link = &contexts;
    while (*link && *link != context)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link && context->in_scene) {
        status = GXM_WITHIN_SCENE;
    } else if (*link) {
        *link = context->next;
        free(context->scene_depth);
        free(context);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_create_render_target(const GxmRenderTargetParams *params,
                                        GxmRenderTarget **output)
{
    if (!params || !output)
        return GXM_INVALID_POINTER;
    /* Odin's offscreen target requests 0x2202 macrotile synchronization.
     * Draws here are synchronous, so it needs no asynchronous tile scheduling. */
    uint32_t unsupported = params->flags == 0x2202u ? 0 : params->flags & ~0x13u;
    if (!params->width || !params->height || !params->scenes ||
        params->multisample_mode > 2 || unsupported) {
        fprintf(stderr, "GXM render target rejected: %ux%u scenes=%u multisample=%u flags=%#x\n",
                params->width, params->height, params->scenes, params->multisample_mode, params->flags);
        return GXM_INVALID_VALUE;
    }
    pthread_mutex_lock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (initialized) {
        GxmRenderTarget *target = malloc(sizeof(*target));
        status = GXM_OUT_OF_MEMORY;
        if (target) {
            target->params = *params;
            target->next = render_targets;
            render_targets = target;
            *output = target;
            fprintf(stderr, "GXM render target %ux%u scenes=%u multisample=%u\n",
                    (unsigned)params->width, (unsigned)params->height,
                    (unsigned)params->scenes, (unsigned)params->multisample_mode);
            status = 0;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_destroy_render_target(GxmRenderTarget *target)
{
    if (!target)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmRenderTarget **link = &render_targets;
    while (*link && *link != target)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link) {
        *link = target->next;
        free(target);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_color_surface_init(GxmColorSurface *surface, uint32_t format,
                                      uint32_t type, uint32_t scale,
                                      uint32_t output_size, uint32_t width,
                                      uint32_t height, uint32_t stride, void *data)
{
    if (!surface || !data)
        return GXM_INVALID_POINTER;
    if (type != 0 || format != 0)
        return GXM_UNSUPPORTED;
    if (!width || !height || stride < width ||
        (uint64_t)stride * height > UINT32_MAX / 4u)
        return GXM_INVALID_VALUE;
    GxmGuestBuffer buffer = {(uint32_t)(uintptr_t)data, stride * height * 4u};
    pthread_mutex_lock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (initialized) {
        status = GXM_INVALID_VALUE;
        if (find_mapping(&buffer, mappings, ARRAY_COUNT(mappings))) {
            *surface = (GxmColorSurface){
                .data = buffer.base, .width = width, .height = height,
                .stride = stride, .format = format, .type = type,
                .scale = scale, .output_size = output_size
            };
            fprintf(stderr, "GXM color surface %ux%u stride=%u\n",
                    width, height, stride);
            status = 0;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static uint32_t gxm_color_surface_stride(const GxmColorSurface *surface)
{
    return surface ? surface->stride : 0;
}

static uint32_t gxm_color_surface_format(const GxmColorSurface *surface)
{
    return surface ? surface->format : 0;
}

static uint32_t gxm_color_surface_scale(const GxmColorSurface *surface)
{
    return surface ? surface->scale : 0;
}

static int32_t gxm_texture_init_rect(GxmTexture *texture, const void *data,
                                     uint32_t format, uint32_t width,
                                     uint32_t height, uint32_t levels,
                                     uint32_t layout)
{
    if (!texture)
        return GXM_INVALID_POINTER;
    if ((uintptr_t)data & 3u)
        return GXM_INVALID_ALIGNMENT;
    if (!width || width > 4096 || !height || height > 4096 || levels > 13)
        return GXM_INVALID_VALUE;
    if (format & ~0x9F007000u)
        return GXM_INVALID_VALUE;
    uint32_t mip_field = levels ? levels - 1u : 15u;
    /* Packed texture descriptor, including width/height minus one and the
     * format bits split across the four SDK control words. */
    *texture = (GxmTexture){{
        (format & 0x80000000u) | (mip_field << 17) | (31u << 21),
        layout | (format & 0x1F000000u) | ((width - 1u) << 12) |
            (height - 1u),
        (uint32_t)(uintptr_t)data,
        0x80000000u | ((format & 0x7000u) << 16)
    }};
    return 0;
}

static int32_t gxm_texture_init_linear(GxmTexture *texture, const void *data,
                                       uint32_t format, uint32_t width,
                                       uint32_t height, uint32_t levels)
{
    return gxm_texture_init_rect(texture, data, format, width, height, levels,
                                 0x60000000u);
}

static int32_t gxm_texture_init_tiled(GxmTexture *texture, const void *data,
                                      uint32_t format, uint32_t width,
                                      uint32_t height, uint32_t levels)
{
    return gxm_texture_init_rect(texture, data, format, width, height, levels,
                                 0x80000000u);
}

static int32_t gxm_texture_init_swizzled(GxmTexture *texture, const void *data,
                                         uint32_t format, uint32_t width,
                                         uint32_t height, uint32_t levels)
{
    if (!width || (width & (width - 1u)) || !height || (height & (height - 1u)))
        return GXM_INVALID_VALUE;
    int32_t status = gxm_texture_init_rect(texture, data, format, width, height,
                                           levels, 0);
    if (status)
        return status;
    unsigned width_exponent = 0, height_exponent = 0;
    for (uint32_t size = width; size > 1; size >>= 1)
        ++width_exponent;
    for (uint32_t size = height; size > 1; size >>= 1)
        ++height_exponent;
    texture->words[1] = (format & 0x1F000000u) | (width_exponent << 16) | height_exponent;
    return 0;
}

static int32_t gxm_texture_init_strided(GxmTexture *texture, const void *data,
                                        uint32_t format, uint32_t width,
                                        uint32_t height, uint32_t stride)
{
    if (stride & 3u)
        return GXM_INVALID_ALIGNMENT;
    if (stride < 4 || stride > 131072)
        return GXM_INVALID_VALUE;
    int32_t status = gxm_texture_init_rect(texture, data, format, width, height,
                                           0, 0xC0000000u);
    if (status)
        return status;
    uint32_t units = stride / 4u - 1u;
    texture->words[0] = (format & 0x80000000u) | (2u << 6) | (2u << 3) |
                        ((units & 7u) << 9) | (((units >> 3) & 1023u) << 17) |
                        ((units >> 13) << 1);
    return 0;
}

static int32_t set_texture_field(GxmTexture *texture, unsigned shift,
                                 uint32_t mask, uint32_t value)
{
    if (!texture)
        return GXM_INVALID_POINTER;
    if (value > mask)
        return GXM_INVALID_VALUE;
    texture->words[0] = (texture->words[0] & ~(mask << shift)) | (value << shift);
    return 0;
}

static int texture_is_strided(const GxmTexture *texture)
{
    return texture && (texture->words[1] >> 29) == 6u;
}

static int32_t gxm_texture_mag(GxmTexture *texture, uint32_t filter)
{
    return set_texture_field(texture, 12, 3, filter);
}

static int32_t gxm_texture_min(GxmTexture *texture, uint32_t filter)
{
    return texture_is_strided(texture) ? GXM_UNSUPPORTED :
           set_texture_field(texture, 10, 3, filter);
}

static int32_t gxm_texture_mip_filter(GxmTexture *texture, uint32_t filter)
{
    if (filter != 0 && filter != 0x200u)
        return GXM_INVALID_VALUE;
    return texture_is_strided(texture) ? GXM_UNSUPPORTED :
           set_texture_field(texture, 9, 1, filter >> 9);
}

static int32_t gxm_texture_mip_count(GxmTexture *texture, uint32_t levels)
{
    if (levels > 13)
        return GXM_INVALID_VALUE;
    return texture_is_strided(texture) ? GXM_UNSUPPORTED :
           set_texture_field(texture, 17, 15, levels ? levels - 1u : 15u);
}

static int32_t gxm_texture_u_mode(GxmTexture *texture, uint32_t mode)
{
    return set_texture_field(texture, 6, 7, mode);
}

static int32_t gxm_texture_v_mode(GxmTexture *texture, uint32_t mode)
{
    return set_texture_field(texture, 3, 7, mode);
}

static int32_t gxm_texture_palette(GxmTexture *texture, const void *palette)
{
    if (!texture)
        return GXM_INVALID_POINTER;
    uintptr_t address = (uintptr_t)palette;
    if (address & 63u)
        return GXM_INVALID_ALIGNMENT;
    texture->words[3] = (texture->words[3] & 0xFC000000u) | (uint32_t)(address >> 6);
    return 0;
}

static uint32_t texture_dimension(const GxmTexture *texture, unsigned shift)
{
    if (!texture)
        return 0;
    uint32_t word = texture->words[1];
    unsigned type = word >> 29;
    if (!type || type == 2u) {
        unsigned exponent_shift = shift ? 16u : 0u;
        return 1u << ((word >> exponent_shift) & 15u);
    }
    return ((word >> shift) & 0xFFFu) + 1u;
}

static uint32_t gxm_texture_width(const GxmTexture *texture)
{
    return texture_dimension(texture, 12);
}

static uint32_t gxm_texture_height(const GxmTexture *texture)
{
    return texture_dimension(texture, 0);
}

static uint32_t gxm_texture_format(const GxmTexture *texture)
{
    if (!texture)
        return 0;
    return (texture->words[0] & 0x80000000u) |
           (texture->words[1] & 0x1F000000u) |
           ((texture->words[3] >> 16) & 0x7000u);
}

static int32_t gxm_depth_surface_init(GxmDepthSurface *surface, uint32_t format,
                                      uint32_t type, uint32_t stride,
                                      void *depth, void *stencil)
{
    if (!surface || !depth)
        return GXM_INVALID_POINTER;
    if (type != 0 && type != 0x11000u)
        return GXM_INVALID_VALUE;
    if (!stride || (stride & 31u) || stride > 4096u)
        return GXM_INVALID_VALUE;
    if (format != 0x01266000u)
        return GXM_UNSUPPORTED;
    if (osrt_hle_find_memblock(depth, 4) < 0 ||
        (stencil && osrt_hle_find_memblock(stencil, 1) < 0))
        return GXM_INVALID_VALUE;
    *surface = (GxmDepthSurface){
        .format = format, .depth_data = (uint32_t)(uintptr_t)depth,
        .stencil_data = (uint32_t)(uintptr_t)stencil, .background_depth = 1.0f,
        .stride_and_layout = stride | (type ? 0x80000000u : 0)
    };
    fprintf(stderr, "GXM depth surface format=%#x stride=%u tiled=%u stencil=%d\n",
            format, stride, type != 0, stencil != NULL);
    return 0;
}

static int32_t gxm_create_sync(GxmSyncObject **output)
{
    if (!output)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (initialized) {
        GxmSyncObject *object = malloc(sizeof(*object));
        status = GXM_OUT_OF_MEMORY;
        if (object) {
            object->next = sync_objects;
            sync_objects = object;
            *output = object;
            status = 0;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_destroy_sync(GxmSyncObject *object)
{
    if (!object)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmSyncObject **link = &sync_objects;
    while (*link && *link != object)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link) {
        *link = object->next;
        free(object);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

/* The renderer will consume these pools when building shader programs. */
static int32_t gxm_create_patcher(const GxmPatcherParams *params,
                                  GxmPatcher **output)
{
    if (!params || !output)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (!initialized)
        goto done;
    status = GXM_INVALID_VALUE;
    const GxmMapping *vertex = find_mapping(&params->vertex, vertex_usse,
                                            ARRAY_COUNT(vertex_usse));
    const GxmMapping *fragment = find_mapping(&params->fragment, fragment_usse,
                                              ARRAY_COUNT(fragment_usse));
    if ((params->buffer.size &&
         !find_mapping(&params->buffer, mappings, ARRAY_COUNT(mappings))) ||
        (params->vertex.size && (!vertex || params->vertex_offset !=
                 vertex->usse_offset + (params->vertex.base - vertex->base))) ||
        (params->fragment.size && (!fragment || params->fragment_offset !=
                 fragment->usse_offset + (params->fragment.base - fragment->base)))) {
        fprintf(stderr, "GXM shader patcher pool validation failed\n");
        goto done;
    }
    status = GXM_OUT_OF_MEMORY;
    GxmPatcher *patcher = malloc(sizeof(*patcher));
    if (!patcher)
        goto done;
    patcher->params = *params;
    patcher->next = patchers;
    patchers = patcher;
    *output = patcher;
    fprintf(stderr, "GXM shader patcher buffer=%u vertex_usse=%u fragment_usse=%u\n",
            params->buffer.size, params->vertex.size, params->fragment.size);
    status = 0;
done:
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static void forget_vertex_program(GxmVertexProgram *program)
{
    for (GxmContext *ctx = contexts; ctx; ctx = ctx->next) {
        if (ctx->vertex_program == program)
            ctx->vertex_program = NULL;
    }
    free(program);
}

static void forget_fragment_program(GxmFragmentProgram *program)
{
    for (GxmContext *ctx = contexts; ctx; ctx = ctx->next) {
        if (ctx->fragment_program == program)
            ctx->fragment_program = NULL;
    }
    free(program);
}

static int32_t gxm_destroy_patcher(GxmPatcher *patcher)
{
    if (!patcher)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmPatcher **link = &patchers;
    while (*link && *link != patcher)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link) {
        *link = patcher->next;
        GxmProgram **program_link = &programs;
        while (*program_link) {
            GxmProgram *program = *program_link;
            if (program->owner == patcher) {
                *program_link = program->next;
                free(program);
            } else {
                program_link = &program->next;
            }
        }
        GxmVertexProgram **vertex_link = &vertex_programs;
        while (*vertex_link) {
            GxmVertexProgram *program = *vertex_link;
            if (program->owner == patcher) {
                *vertex_link = program->next;
                forget_vertex_program(program);
            } else {
                vertex_link = &program->next;
            }
        }
        GxmFragmentProgram **fragment_link = &fragment_programs;
        while (*fragment_link) {
            GxmFragmentProgram *program = *fragment_link;
            if (program->owner == patcher) {
                *fragment_link = program->next;
                forget_fragment_program(program);
            } else {
                fragment_link = &program->next;
            }
        }
        free(patcher);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_register_program(GxmPatcher *patcher, const void *blob,
                                    GxmProgram **output)
{
    if (!patcher || !blob || !output)
        return GXM_INVALID_POINTER;
    const uint8_t *header = blob;
    if (memcmp(header, "GXP", 4))
        return GXM_INVALID_VALUE;
    uint32_t size = (uint32_t)header[8] | ((uint32_t)header[9] << 8) |
                    ((uint32_t)header[10] << 16) | ((uint32_t)header[11] << 24);
    if (size < 12)
        return GXM_INVALID_VALUE;
    pthread_mutex_lock(&gxm_lock);
    GxmPatcher *owner = patchers;
    while (owner && owner != patcher)
        owner = owner->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (owner) {
        status = GXM_OUT_OF_MEMORY;
        GxmProgram *program = malloc(sizeof(*program));
        if (program) {
            *program = (GxmProgram){owner, blob, size, programs};
            programs = program;
            *output = program;
            fprintf(stderr, "GXM registered a %u-byte GXP program\n", size);
            status = 0;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static const void *gxm_program_from_id(const GxmProgram *id)
{
    pthread_mutex_lock(&gxm_lock);
    const GxmProgram *program = programs;
    while (program && program != id)
        program = program->next;
    const void *blob = program ? program->blob : NULL;
    pthread_mutex_unlock(&gxm_lock);
    return blob;
}

static int32_t gxm_unregister_program(GxmPatcher *patcher, GxmProgram *id)
{
    if (!patcher || !id)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmProgram **link = &programs;
    while (*link && *link != id)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link && id->owner == patcher) {
        *link = id->next;
        free(id);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static uint32_t gxp_word(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/* The parameter array offset is relative to its own header field. */
static const uint8_t *gxp_parameter_table(const GxmProgram *program,
                                           uint32_t *count)
{
    enum { COUNT_OFFSET = 36, TABLE_OFFSET = 40, PARAMETER_SIZE = 16 };
    const uint8_t *blob = program->blob;
    *count = 0;
    if (program->size < TABLE_OFFSET + 4)
        return NULL;
    uint32_t entries = gxp_word(blob + COUNT_OFFSET);
    uint32_t relative = gxp_word(blob + TABLE_OFFSET);
    if (!entries || relative < 4 || relative > program->size - TABLE_OFFSET)
        return NULL;
    uint32_t start = TABLE_OFFSET + relative;
    if (entries > (program->size - start) / PARAMETER_SIZE)
        return NULL;
    *count = entries;
    return blob + start;
}

/* The graphics path only uses binaries registered with a patcher. */
static const uint8_t *gxm_find_parameters(const void *blob, uint32_t *count)
{
    *count = 0;
    const uint8_t *table = NULL;
    pthread_mutex_lock(&gxm_lock);
    for (const GxmProgram *program = programs; program; program = program->next) {
        if (program->blob == blob) {
            table = gxp_parameter_table(program, count);
            break;
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return table;
}

static uint32_t gxm_program_parameter_count(const void *blob)
{
    uint32_t count;
    gxm_find_parameters(blob, &count);
    return count;
}

static const void *gxm_program_parameter(const void *blob, uint32_t index)
{
    uint32_t count;
    const uint8_t *table = gxm_find_parameters(blob, &count);
    return index < count ? table + (size_t)index * 16u : NULL;
}

static uint32_t gxm_parameter_resource(const uint8_t *parameter)
{
    return parameter ? gxp_word(parameter + 12) : 0;
}

static int32_t gxm_set_uniform_data_f(void *buffer, const uint8_t *parameter,
                                      uint32_t offset, uint32_t count,
                                      const float *source)
{
    if (!buffer || !parameter || !source)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    for (const GxmProgram *program = programs; program; program = program->next) {
        uint32_t entries;
        const uint8_t *table = gxp_parameter_table(program, &entries);
        uintptr_t address = (uintptr_t)parameter, start = (uintptr_t)table;
        if (!entries || address < start || address - start >= (size_t)entries * 16u ||
            (address - start) % 16u)
            continue;
        unsigned components = parameter[5] & 0xfu;
        uint32_t elements = gxp_word(parameter + 8);
        /* Default-buffer F32 scalars, vectors, and full vec4 arrays. */
        if (parameter[4] != 1 || (parameter[5] >> 4) != 14 ||
            !components || components > 4 || !elements ||
            (elements != 1 && components != 4)) {
            status = GXM_UNSUPPORTED;
            break;
        }
        if (program->size < 104)
            break;
        uint32_t capacity = gxp_word((const uint8_t *)program->blob + 100);
        uint32_t base = gxm_parameter_resource(parameter);
        if ((uint64_t)capacity * sizeof(float) > SIZE_MAX ||
            base > capacity || elements > (capacity - base) / components)
            break;
        uint32_t total = elements * components;
        if (offset > total || count > total - offset)
            break;
        memmove((float *)buffer + base + offset, source, (size_t)count * sizeof(float));
        status = 0;
        break;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int gxm_vertex_layout(const GxmProgram *program,
                              const GxmVertexAttribute *attributes,
                              uint32_t count, GxmVertexAttribute *layout)
{
    uint32_t parameter_count;
    const uint8_t *table = gxp_parameter_table(program, &parameter_count);
    if (count == 1) {
        if (parameter_count != 1 || (table[4] & 0xfu) ||
            gxm_parameter_resource(table) != 0)
            return 0;
    } else if (count == 2 || count == 3) {
        int textured = count == 3;
        if (parameter_count != (textured ? 5u : 3u))
            return 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *attribute = table + 16u * i;
            if (attribute[4] || gxm_parameter_resource(attribute) != 4u * i)
                return 0;
        }
        const uint8_t *uniform = table + 16u * count;
        if (uniform[4] != 1 || uniform[5] != 0xe4 || gxp_word(uniform + 8) != 4 ||
            gxm_parameter_resource(uniform) != 0)
            return 0;
        if (textured) {
            const uint8_t *scale = uniform + 16;
            if (scale[4] != 1 || scale[5] != 0xe2 || gxp_word(scale + 8) != 1 ||
                gxm_parameter_resource(scale) != 16)
                return 0;
        }
    } else {
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        GxmVertexAttribute attribute = attributes[i];
        unsigned index = attribute.reg / 4;
        /* The shader consumes floating point values. The stream can supply
         * floats or normalized integer data converted to float. */
        if (attribute.stream || attribute.reg % 4 || index >= count ||
            layout[index].components || attribute.format < 4 || attribute.format > 9 ||
            !attribute.components || attribute.components > 4)
            return 0;
        layout[index] = attribute;
    }
    return 1;
}

static int32_t gxm_create_vertex_program(GxmPatcher *patcher, const GxmProgram *id,
                                         const GxmVertexAttribute *attributes,
                                         uint32_t attribute_count,
                                         const GxmVertexStream *streams,
                                         uint32_t stream_count,
                                         GxmVertexProgram **output)
{
    if (!patcher || !id || !attributes || !streams || !output)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    const GxmProgram *program = programs;
    while (program && program != id)
        program = program->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (!program || program->owner != patcher)
        goto done;

    status = GXM_UNSUPPORTED;
    GxmVertexAttribute layout[3] = {0};
    if (stream_count != 1 || streams[0].index_source > 1 ||
        !gxm_vertex_layout(program, attributes, attribute_count, layout)) {
        fprintf(stderr, "GXM unsupported %u-byte vertex layout (attributes=%u streams=%u)\n",
                program->size, attribute_count, stream_count);
        goto done;
    }
    char source[GXP_SOURCE_SIZE] = {0};
    const char *reason = osrt_gxp_vertex_source(program->blob, program->size,
                                                layout[0].components, layout[1].components,
                                                layout[2].components, source);
    if (reason) {
        fprintf(stderr, "GXM unsupported %u-byte vertex GXP: %s\n",
                program->size, reason);
        goto done;
    }
    GxmVertexProgram *vertex = malloc(sizeof(*vertex));
    if (!vertex) {
        status = GXM_OUT_OF_MEMORY;
        goto done;
    }
    vertex->owner = patcher;
    memcpy(vertex->attributes, layout, sizeof(layout));
    vertex->attribute_count = attribute_count;
    vertex->uniform_floats = attribute_count == 3 ? 18 : attribute_count == 2 ? 16 : 0;
    vertex->stream = streams[0];
    memcpy(vertex->source, source, sizeof(source));
    vertex->next = vertex_programs;
    vertex_programs = vertex;
    *output = vertex;
    fprintf(stderr, "GXM translated vertex GXP (%u bytes, %u attributes):\n%s",
            program->size, vertex->attribute_count, vertex->source);
    status = 0;
done:
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_release_vertex_program(GxmPatcher *patcher, GxmVertexProgram *vertex)
{
    if (!patcher || !vertex)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmVertexProgram **link = &vertex_programs;
    while (*link && *link != vertex)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link && vertex->owner == patcher) {
        *link = vertex->next;
        forget_vertex_program(vertex);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_create_fragment_program(GxmPatcher *patcher, const GxmProgram *id,
                                           uint32_t output_format, uint32_t multisample,
                                           const uint8_t *blend, const void *vertex,
                                           GxmFragmentProgram **output)
{
    if (!patcher || !id || !output)
        return GXM_INVALID_POINTER;
    /* The renderer links the translated inputs with the vertex outputs. */
    (void)vertex;
    pthread_mutex_lock(&gxm_lock);
    const GxmProgram *program = programs;
    while (program && program != id)
        program = program->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (!program || program->owner != patcher)
        goto done;

    status = GXM_UNSUPPORTED;
    uint32_t parameter_count;
    const uint8_t *parameter = gxp_parameter_table(program, &parameter_count);
    if ((program->size >= 40 &&
         parameter_count != gxp_word((const uint8_t *)program->blob + 36)) ||
        (parameter_count &&
         (parameter_count != 1 ||
          !((parameter[4] == 1 && parameter[5] == 0xe4) || parameter[4] == 2) ||
          gxp_word(parameter + 8) != 1 || gxm_parameter_resource(parameter) != 0))) {
        fprintf(stderr, "GXM unsupported %u-byte fragment parameter layout (%u parameters)\n",
                program->size, parameter_count);
        goto done;
    }
    char source[GXP_SOURCE_SIZE] = {0};
    GxpFragmentBlend native_blend;
    const char *reason = osrt_gxp_fragment_source(program->blob, program->size,
                                                  &native_blend, source);
    if (reason) {
        fprintf(stderr, "GXM unsupported %u-byte fragment GXP: %s\n",
                program->size, reason);
        goto done;
    }
    GxmFragmentProgram *fragment = malloc(sizeof(*fragment));
    if (!fragment) {
        status = GXM_OUT_OF_MEMORY;
        goto done;
    }
    fragment->owner = patcher;
    fragment->output_format = output_format;
    fragment->multisample = multisample;
    fragment->has_blend = blend != NULL;
    fragment->has_sampler = parameter_count && parameter[4] == 2;
    fragment->blend = blend ? gxp_word(blend) : 0;
    fragment->native_blend = native_blend;
    fragment->uniform_floats = native_blend.enabled ? 0 : 4;
    memcpy(fragment->source, source, sizeof(source));
    fragment->next = fragment_programs;
    fragment_programs = fragment;
    *output = fragment;
    fprintf(stderr, "GXM translated fragment GXP (%u bytes, output=%u, multisample=%u, SOP2 blend=%s):\n%s",
            program->size, output_format, multisample,
            native_blend.enabled ? "yes" : "no", fragment->source);
    status = 0;
done:
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_release_fragment_program(GxmPatcher *patcher,
                                            GxmFragmentProgram *fragment)
{
    if (!patcher || !fragment)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmFragmentProgram **link = &fragment_programs;
    while (*link && *link != fragment)
        link = &(*link)->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (*link && fragment->owner == patcher) {
        *link = fragment->next;
        forget_fragment_program(fragment);
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static GxmContext *find_context(const GxmContext *id)
{
    GxmContext *context = contexts;
    while (context && context != id)
        context = context->next;
    return context;
}

static int mapped_range(const void *base, uint64_t bytes)
{
    if (!base || (uintptr_t)base > UINT32_MAX || !bytes || bytes > UINT32_MAX)
        return 0;
    GxmGuestBuffer range = {(uint32_t)(uintptr_t)base, (uint32_t)bytes};
    return find_mapping(&range, mappings, ARRAY_COUNT(mappings)) != NULL;
}

static int mapped_color_surface(const GxmColorSurface *surface)
{
    return surface->width && surface->height && surface->stride >= surface->width &&
           surface->stride <= INT_MAX && surface->width <= UINT16_MAX &&
           surface->height <= UINT16_MAX &&
           mapped_range((void *)(uintptr_t)surface->data,
                        (uint64_t)surface->stride * surface->height * 4u);
}

static int32_t gxm_pad_heartbeat(const GxmColorSurface *surface, const GxmSyncObject *sync)
{
    if (!surface || !sync)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    const GxmSyncObject *object = sync_objects;
    while (object && object != sync)
        object = object->next;
    /* Draws complete synchronously before the guest reaches the heartbeat. */
    int32_t status = !initialized ? GXM_UNINITIALIZED :
                     object && mapped_color_surface(surface) ? 0 : GXM_INVALID_VALUE;
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_display_queue_add(const GxmSyncObject *old_buffer,
                                     const GxmSyncObject *new_buffer, const void *data)
{
    if (!old_buffer || !new_buffer)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&display_queue_lock);
    pthread_mutex_lock(&gxm_lock);
    GxmInitParams params = configuration;
    int ready = initialized;
    int found_old = 0, found_new = 0;
    for (const GxmSyncObject *object = sync_objects; object; object = object->next) {
        found_old |= object == old_buffer;
        found_new |= object == new_buffer;
    }
    pthread_mutex_unlock(&gxm_lock);
    int32_t status = GXM_UNINITIALIZED;
    if (ready) {
        status = GXM_INVALID_VALUE;
        if (found_old && found_new && params.display_callback &&
            (data || !params.callback_data_size)) {
            void *copy = params.callback_data_size ? malloc(params.callback_data_size) : NULL;
            status = params.callback_data_size && !copy ? GXM_OUT_OF_MEMORY : 0;
            if (!status) {
                if (copy)
                    memcpy(copy, data, params.callback_data_size);
                /* The renderer finishes synchronously. Invoke the guest callback
                 * after releasing gxm_lock so it can call display APIs. */
                void (*callback)(const void *) =
                    (void (*)(const void *))(uintptr_t)params.display_callback;
                callback(copy);
                free(copy);
            }
        }
    }
    pthread_mutex_unlock(&display_queue_lock);
    return status;
}

static int32_t gxm_display_queue_finish(void)
{
    pthread_mutex_lock(&display_queue_lock);
    pthread_mutex_lock(&gxm_lock);
    int32_t status = initialized ? 0 : GXM_UNINITIALIZED;
    pthread_mutex_unlock(&gxm_lock);
    pthread_mutex_unlock(&display_queue_lock);
    return status;
}

typedef struct {
    uint32_t size, base, pitch, format, width, height;
} DisplayFrame;

int32_t osrt_display_set_frame(const void *params, uint32_t sync)
{
    const DisplayFrame *frame = params;
    if (sync > 1)
        return (int32_t)0x80290006u;
    if (!frame)
        return 0;
    if (frame->size != sizeof(*frame))
        return (int32_t)0x80290001u;
    if (frame->format != 0)
        return (int32_t)0x80290003u;
    if (!frame->width || !frame->height || frame->width > 1920 || frame->height > 1088)
        return (int32_t)0x80290005u;
    if (frame->pitch < frame->width || frame->pitch > 4096)
        return (int32_t)0x80290004u;
    const uint32_t *pixels = (const uint32_t *)(uintptr_t)frame->base;
    pthread_mutex_lock(&gxm_lock);
    int valid = frame->base && !(frame->base & 3u) &&
                mapped_range(pixels, (uint64_t)frame->pitch * frame->height * 4u);
    static atomic_uint trace_count;
    if (valid && trace_gxm(&trace_count)) {
        uint32_t first = pixels[0];
        int uniform = 1;
        for (uint32_t y = 0; uniform && y < frame->height; ++y) {
            const uint32_t *row = pixels + (size_t)y * frame->pitch;
            for (uint32_t x = 0; x < frame->width; ++x) {
                if (row[x] != first) {
                    uniform = 0;
                    break;
                }
            }
        }
        fprintf(stderr, "Display buffer accepted: %ux%u pitch=%u uniform=%d first=%#x\n",
                frame->width, frame->height, frame->pitch, uniform, first);
    }
    pthread_mutex_unlock(&gxm_lock);
    return valid ? 0 : (int32_t)0x80290002u;
}

typedef struct {
    uint32_t x_max, y_max;
} GxmValidRegion;

typedef struct {
    uint32_t address, value;
} GxmNotification;

#define REGION_CLIP_ALL UINT32_C(0x40000000)
#define REGION_CLIP_OUTSIDE UINT32_C(0x80000000)
#define REGION_CLIP_INSIDE UINT32_C(0xc0000000)

static void gxm_set_region_clip(GxmContext *id, uint32_t mode, uint32_t x_min,
                                uint32_t y_min, uint32_t x_max, uint32_t y_max)
{
    if (mode & ~REGION_CLIP_INSIDE)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context) {
        context->clip_mode = mode;
        context->clip_min_x = x_min;
        context->clip_min_y = y_min;
        context->clip_max_x = x_max;
        context->clip_max_y = y_max;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_viewport_enable(GxmContext *id, uint32_t mode)
{
    if (mode != 0 && mode != 0x00010000u)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context)
        context->viewport_disabled = mode != 0;
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_viewport(GxmContext *id, float x_offset, float x_scale,
                             float y_offset, float y_scale, float z_offset, float z_scale)
{
    if (!isfinite(x_offset) || !isfinite(x_scale) || !isfinite(y_offset) ||
        !isfinite(y_scale) || !isfinite(z_offset) || !isfinite(z_scale))
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context) {
        context->viewport_set = 1;
        context->viewport_x_offset = x_offset;
        context->viewport_x_scale = x_scale;
        context->viewport_y_offset = y_offset;
        context->viewport_y_scale = y_scale;
        context->viewport_z_offset = z_offset;
        context->viewport_z_scale = z_scale;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static void set_polygon_mode(GxmContext *id, uint32_t mode, int back)
{
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context) {
        if (back)
            context->back_polygon = mode;
        else
            context->front_polygon = mode;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_front_polygon(GxmContext *id, uint32_t mode)
{
    set_polygon_mode(id, mode, 0);
}

static void gxm_set_back_polygon(GxmContext *id, uint32_t mode)
{
    set_polygon_mode(id, mode, 1);
}

static void gxm_set_cull_mode(GxmContext *id, uint32_t mode)
{
    if (mode > 2)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context)
        context->cull_mode = mode;
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_front_depth_write(GxmContext *id, uint32_t mode)
{
    if (mode != 0 && mode != 0x00100000u)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context)
        context->tests.depth_write = mode == 0;
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_front_depth_func(GxmContext *id, uint32_t func)
{
    if (func & ~0x01c00000u)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context)
        context->tests.depth_func = (uint8_t)(func >> 22);
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_front_stencil_ref(GxmContext *id, unsigned reference)
{
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context)
        context->tests.stencil_ref = (uint8_t)reference;
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_front_stencil_func(GxmContext *id, uint32_t func, uint32_t stencil_fail,
                                       uint32_t depth_fail, uint32_t depth_pass,
                                       uint8_t compare_mask, uint8_t write_mask)
{
    if ((func & ~0x0e000000u) || stencil_fail > 7 || depth_fail > 7 || depth_pass > 7)
        return;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    if (context) {
        context->tests.stencil_func = (uint8_t)(func >> 25);
        context->tests.stencil_fail = (uint8_t)stencil_fail;
        context->tests.depth_fail = (uint8_t)depth_fail;
        context->tests.depth_pass = (uint8_t)depth_pass;
        context->tests.compare_mask = compare_mask;
        context->tests.write_mask = write_mask;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static void add_clip_rect(OsrtGlesDraw *draw, OsrtClipRect rect)
{
    if (rect.left < rect.right && rect.top < rect.bottom)
        draw->clips[draw->clip_count++] = rect;
}

static void set_draw_clip(const GxmContext *context, OsrtGlesDraw *draw)
{
    uint32_t width = context->color.width, height = context->color.height;
    uint32_t mode = context->clip_mode;
    if (mode == 0)
        return;
    draw->use_clip = 1;
    if (mode == REGION_CLIP_ALL)
        return;
    uint32_t left = context->clip_min_x < width ? context->clip_min_x : width;
    uint32_t top = context->clip_min_y < height ? context->clip_min_y : height;
    uint32_t right = context->clip_max_x < width ? context->clip_max_x + 1 : width;
    uint32_t bottom = context->clip_max_y < height ? context->clip_max_y + 1 : height;
    if (mode == REGION_CLIP_OUTSIDE) {
        add_clip_rect(draw, (OsrtClipRect){left, top, right, bottom});
    } else if (left >= right || top >= bottom) {
        add_clip_rect(draw, (OsrtClipRect){0, 0, width, height});
    } else {
        add_clip_rect(draw, (OsrtClipRect){0, 0, width, top});
        add_clip_rect(draw, (OsrtClipRect){0, bottom, width, height});
        add_clip_rect(draw, (OsrtClipRect){0, top, left, bottom});
        add_clip_rect(draw, (OsrtClipRect){right, top, width, bottom});
    }
}

static int32_t gxm_begin_scene(GxmContext *id, uint32_t flags,
                               const GxmRenderTarget *target_id, const GxmValidRegion *region,
                               const GxmSyncObject *vertex_sync, const GxmSyncObject *fragment_sync,
                               const GxmColorSurface *color, const GxmDepthSurface *depth)
{
    static atomic_uint trace_count;
    int trace = trace_gxm(&trace_count);
    if (trace)
        fprintf(stderr, "GXM begin scene flags=%#x color=%ux%u depth=%d target=%d\n", flags,
                color ? color->width : 0, color ? color->height : 0,
                depth != NULL, target_id != NULL);
    if (!id || !target_id || !color)
        return GXM_INVALID_POINTER;
    /* Draws complete synchronously. The sync handles need no GPU wait. */
    (void)vertex_sync;
    (void)fragment_sync;
    if (flags || color->format || color->type || color->scale) {
        if (trace)
            fprintf(stderr, "GXM begin scene unsupported: format=%#x type=%#x scale=%#x\n",
                    color->format, color->type, color->scale);
        return GXM_UNSUPPORTED;
    }
    if (region && (region->x_max != color->width - 1 ||
                   region->y_max != color->height - 1)) {
        if (trace)
            fprintf(stderr, "GXM scene region: max=%u,%u\n", region->x_max, region->y_max);
        return GXM_UNSUPPORTED;
    }
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    const GxmRenderTarget *target = render_targets;
    while (target && target != target_id)
        target = target->next;
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (context && target) {
        if (context->in_scene) {
            status = GXM_WITHIN_SCENE;
        } else if (target->params.multisample_mode) {
            status = GXM_UNSUPPORTED;
        } else if (color->width == target->params.width &&
                   color->height == target->params.height && mapped_color_surface(color)) {
            if (depth) {
                uint32_t stride = depth->stride_and_layout & 0xffffu;
                uint32_t height = depth->stride_and_layout >> 31 ?
                                  (color->height + 31u) & ~31u : color->height;
                uint64_t bytes = (uint64_t)stride * height * 4u;
                if (depth->format != 0x01266000u || depth->stencil_data ||
                    stride < color->width || bytes > SIZE_MAX ||
                    osrt_hle_find_memblock((void *)(uintptr_t)depth->depth_data, (size_t)bytes) < 0) {
                    status = GXM_UNSUPPORTED;
                    goto done;
                }
                /* This surface starts cleared. Keep the packed samples in host
                 * order for the duration of this scene. */
                size_t count = (size_t)color->width * color->height;
                if (count > context->scene_depth_capacity) {
                    uint32_t *samples = realloc(context->scene_depth, count * sizeof(*samples));
                    if (!samples) {
                        status = GXM_OUT_OF_MEMORY;
                        goto done;
                    }
                    context->scene_depth = samples;
                    context->scene_depth_capacity = count;
                }
                float clear = depth->background_depth;
                clear = clear > 0 ? (clear < 1 ? clear : 1) : 0;
                uint32_t packed = (uint32_t)((double)clear * 16777215.0 + 0.5);
                for (size_t i = 0; i < count; ++i)
                    context->scene_depth[i] = packed;
            }
            context->color = *color;
            context->has_depth = depth != NULL;
            context->in_scene = 1;
            context->vertex_uniforms_ready = 0;
            context->fragment_uniforms_ready = 0;
            status = 0;
        }
    }
done:
    if (trace)
        fprintf(stderr, "GXM begin scene result: %#x\n", (uint32_t)status);
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_end_scene(GxmContext *id, const GxmNotification *vertex_note,
                             const GxmNotification *fragment_note)
{
    if (!id)
        return GXM_INVALID_POINTER;
    if ((vertex_note && (!vertex_note->address || (vertex_note->address & 3u))) ||
        (fragment_note && (!fragment_note->address || (fragment_note->address & 3u))))
        return GXM_INVALID_VALUE;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (context) {
        status = context->in_scene ? 0 : GXM_NOT_WITHIN_SCENE;
        if (context->in_scene) {
            context->in_scene = 0;
            if (vertex_note)
                __atomic_store_n((uint32_t *)(uintptr_t)vertex_note->address,
                                 vertex_note->value, __ATOMIC_RELEASE);
            if (fragment_note)
                __atomic_store_n((uint32_t *)(uintptr_t)fragment_note->address,
                                 fragment_note->value, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static void gxm_finish(GxmContext *id)
{
    (void)id;
    /* Draw and readback run under this lock, so there is no deferred work. */
    pthread_mutex_lock(&gxm_lock);
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_vertex_program(GxmContext *id, const GxmVertexProgram *program)
{
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    const GxmVertexProgram *entry = vertex_programs;
    while (entry && entry != program)
        entry = entry->next;
    if (context && context->vertex_program != entry) {
        context->vertex_program = entry;
        context->vertex_uniforms_ready = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static void gxm_set_fragment_program(GxmContext *id, const GxmFragmentProgram *program)
{
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    const GxmFragmentProgram *entry = fragment_programs;
    while (entry && entry != program)
        entry = entry->next;
    if (context && context->fragment_program != entry) {
        context->fragment_program = entry;
        context->fragment_uniforms_ready = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
}

static int32_t gxm_set_vertex_stream(GxmContext *id, uint32_t stream, const void *data)
{
    if (!id || !data)
        return GXM_INVALID_POINTER;
    if (stream)
        return GXM_UNSUPPORTED;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (context) {
        context->vertex_stream = data;
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_set_fragment_texture(GxmContext *id, uint32_t unit,
                                        const GxmTexture *texture)
{
    if (!id || !texture)
        return GXM_INVALID_POINTER;
    if (unit)
        return GXM_UNSUPPORTED;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (context) {
        context->fragment_texture = *texture;
        status = 0;
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int linear_rgba_texture(const GxmTexture *texture, OsrtGlesTexture *output)
{
    if (gxm_texture_format(texture) != 0x0c000000 ||
        !texture->words[2])
        return 0;
    uint32_t layout = texture->words[1] >> 29;
    uint32_t flags = texture->words[0];
    uint32_t width = gxm_texture_width(texture), height = gxm_texture_height(texture);
    unsigned mag = (flags >> 12) & 3u, min = mag;
    unsigned u = (flags >> 6) & 7u, v = (flags >> 3) & 7u;
    uint32_t stride;
    if (layout == 3) {
        unsigned mips = (flags >> 17) & 15u;
        if (mips && mips != 15u)
            return 0;
        min = (flags >> 10) & 3u;
        stride = (width + 7u) & ~7u;
    } else if (layout == 6) {
        uint32_t pitch = ((flags >> 9) & 7u) | (((flags >> 17) & 1023u) << 3);
        pitch |= ((flags >> 1) & 3u) << 13;
        stride = pitch + 1;
    } else {
        return 0;
    }
    const void *pixels = (const void *)(uintptr_t)texture->words[2];
    if (mag > 1 || min > 1 || u > 2 || v > 2 || stride < width ||
        !mapped_range(pixels, ((uint64_t)(height - 1) * stride + width) * 4))
        return 0;
    *output = (OsrtGlesTexture){pixels, width, height, stride, min, mag, u, v};
    return 1;
}

static int32_t reserve_uniforms(GxmContext *id, void **output, int vertex)
{
    if (!id || !output)
        return GXM_INVALID_POINTER;
    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (context) {
        status = GXM_NOT_WITHIN_SCENE;
        if (context->in_scene) {
            status = GXM_NULL_PROGRAM;
            if (vertex && context->vertex_program) {
                *output = context->vertex_uniforms;
                context->vertex_uniforms_ready = 1;
                status = 0;
            } else if (!vertex && context->fragment_program) {
                *output = context->fragment_uniforms;
                context->fragment_uniforms_ready = 1;
                status = 0;
            }
        }
    }
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

static int32_t gxm_reserve_vertex_uniforms(GxmContext *id, void **output)
{
    return reserve_uniforms(id, output, 1);
}

static int32_t gxm_reserve_fragment_uniforms(GxmContext *id, void **output)
{
    return reserve_uniforms(id, output, 0);
}

static uint32_t max_index(const void *indices, unsigned index_size, uint32_t count)
{
    const uint8_t *input = indices;
    uint32_t result = 0;
    for (uint32_t i = 0; i < count; ++i, input += index_size) {
        uint32_t index = input[0] | ((uint32_t)input[1] << 8);
        if (index_size == 4)
            index |= (uint32_t)input[2] << 16 | (uint32_t)input[3] << 24;
        if (index > result)
            result = index;
    }
    return result;
}

static int32_t gxm_draw(GxmContext *id, uint32_t primitive, uint32_t index_format,
                        const void *indices, uint32_t count)
{
    static atomic_uint trace_count;
    int trace = trace_gxm(&trace_count);
    if (trace)
        fprintf(stderr, "GXM draw request: primitive=%#x index_format=%#x count=%u\n",
                primitive, index_format, count);
    if (!id || !indices)
        return GXM_INVALID_POINTER;
    unsigned mode;
    switch (primitive) {
    case 0: mode = 4; break; /* Triangles */
    case 0x0c000000: mode = 5; break; /* Triangle strip */
    case 0x10000000: mode = 6; break; /* Triangle fan */
    default: return GXM_UNSUPPORTED;
    }
    if (index_format != 0 && index_format != 0x01000000)
        return GXM_UNSUPPORTED;
    unsigned index_size = index_format ? 4 : 2;
    if ((uintptr_t)indices % index_size || count > INT_MAX / index_size)
        return GXM_INVALID_VALUE;

    pthread_mutex_lock(&gxm_lock);
    GxmContext *context = find_context(id);
    int32_t status = initialized ? GXM_INVALID_VALUE : GXM_UNINITIALIZED;
    if (!context)
        goto done;
    status = GXM_NOT_WITHIN_SCENE;
    if (!context->in_scene)
        goto done;
    status = 0;
    if (!count)
        goto done;
    const GxmVertexProgram *vertex = context->vertex_program;
    const GxmFragmentProgram *fragment = context->fragment_program;
    status = GXM_NULL_PROGRAM;
    if (!vertex || !fragment) {
        if (trace)
            fprintf(stderr, "GXM draw missing program: vertex=%d fragment=%d\n",
                    vertex != NULL, fragment != NULL);
        goto done;
    }
    status = GXM_UNSUPPORTED;
    if (context->viewport_disabled || context->front_polygon || context->back_polygon ||
        fragment->multisample ||
        fragment->output_format != 1 || (fragment->has_blend && fragment->blend != 0xfu))
        goto done;
    OsrtGlesTexture texture = {0};
    if (fragment->has_sampler && (vertex->attribute_count < 3 ||
        !linear_rgba_texture(&context->fragment_texture, &texture)))
        goto done;
    status = GXM_INVALID_VALUE;
    if ((vertex->uniform_floats && !context->vertex_uniforms_ready) ||
        (fragment->uniform_floats && !context->fragment_uniforms_ready) ||
        !mapped_color_surface(&context->color) ||
        !mapped_range(indices, (uint64_t)count * index_size))
        goto done;

    uint32_t stride = vertex->stream.stride;
    uint32_t end = 0;
    for (unsigned i = 0; i < vertex->attribute_count; ++i) {
        const GxmVertexAttribute *attribute = &vertex->attributes[i];
        unsigned size = attribute->format <= 5 ? 1 : attribute->format == 9 ? 4 : 2;
        uint32_t attribute_end = attribute->offset + attribute->components * size;
        if (attribute->offset % size || stride % size)
            goto done;
        if (attribute_end > end)
            end = attribute_end;
    }
    uint64_t vertex_bytes = (uint64_t)max_index(indices, index_size, count) * stride + end;
    if (!stride || stride < end || vertex_bytes > INT_MAX ||
        !mapped_range(context->vertex_stream, vertex_bytes))
        goto done;
    OsrtGlesDraw draw = {
        .vertex_source = vertex->source, .fragment_source = fragment->source,
        .attributes = vertex->attributes, .attribute_count = vertex->attribute_count,
        .vertex_stride = stride, .vertices = context->vertex_stream,
        .vertex_bytes = (unsigned)vertex_bytes, .indices = indices, .index_count = count,
        .index_size = index_size, .primitive = mode,
        .vertex_uniforms = context->vertex_uniforms, .vertex_floats = vertex->uniform_floats,
        .fragment_uniforms = context->fragment_uniforms, .fragment_floats = fragment->uniform_floats,
        .blend = fragment->native_blend, .texture = texture, .cull_mode = context->cull_mode
    };
    draw.depth_stencil = context->has_depth ? context->scene_depth : NULL;
    draw.tests = context->tests;
    draw.depth_offset = context->viewport_set ? context->viewport_z_offset : 0.5f;
    draw.depth_scale = context->viewport_set ? context->viewport_z_scale : 0.5f;
    set_draw_clip(context, &draw);
    const GxmColorSurface *color = &context->color;
    if (context->viewport_set) {
        draw.use_viewport = 1;
        draw.viewport_xy[0] = 2.0f * context->viewport_x_scale / color->width;
        draw.viewport_xy[1] = 2.0f * context->viewport_y_scale / color->height;
        draw.viewport_xy[2] = 2.0f * context->viewport_x_offset / color->width - 1.0f;
        draw.viewport_xy[3] = 2.0f * context->viewport_y_offset / color->height - 1.0f;
    }
    uint32_t *pixels = (uint32_t *)(uintptr_t)color->data;
    size_t center = (size_t)(color->height / 2u) * color->stride + color->width / 2u;
    uint32_t before = trace ? pixels[center] : 0;
    size_t fragments = 0;
    if (trace && context->has_depth)
        draw.software_fragments = &fragments;
    status = osrt_gles_draw(&draw, pixels, color->width, color->height,
                           color->stride) ? GXM_UNSUPPORTED : 0;
    if (trace && !status) {
        if (draw.software_fragments)
            fprintf(stderr, "GXM rendered %ux%u: %zu fragments, center %#x -> %#x\n",
                    color->width, color->height, fragments, before, pixels[center]);
        else
            fprintf(stderr, "GXM rendered %ux%u: center %#x -> %#x\n",
                    color->width, color->height, before, pixels[center]);
    }
done:
    if (trace)
        fprintf(stderr, "GXM draw result: %#x\n", (uint32_t)status);
    pthread_mutex_unlock(&gxm_lock);
    return status;
}

int osrt_gxm_resolve(uint32_t nid, uintptr_t *address)
{
    switch (nid) {
    case 0xB0F1E4ECu: *address = (uintptr_t)gxm_initialize; return 0;
    case 0xB627DE66u: *address = (uintptr_t)gxm_terminate; return 0;
    case 0xC61E34FCu: *address = (uintptr_t)gxm_map_memory; return 0;
    case 0x828C68E8u: *address = (uintptr_t)gxm_unmap_memory; return 0;
    case 0xFA437510u: *address = (uintptr_t)gxm_map_vertex_usse; return 0;
    case 0x008402C6u: *address = (uintptr_t)gxm_map_fragment_usse; return 0;
    case 0x099134F5u: *address = (uintptr_t)gxm_unmap_vertex_usse; return 0;
    case 0x80CCEDBBu: *address = (uintptr_t)gxm_unmap_fragment_usse; return 0;
    case 0xE84CE5B4u: *address = (uintptr_t)gxm_create_context; return 0;
    case 0xEDDC5FB2u: *address = (uintptr_t)gxm_destroy_context; return 0;
    case 0x207AF96Bu: *address = (uintptr_t)gxm_create_render_target; return 0;
    case 0x0B94C50Au: *address = (uintptr_t)gxm_destroy_render_target; return 0;
    case 0xED0F6E25u: *address = (uintptr_t)gxm_color_surface_init; return 0;
    case 0xF33D9980u: *address = (uintptr_t)gxm_color_surface_stride; return 0;
    case 0xF3C1C6C6u: *address = (uintptr_t)gxm_color_surface_format; return 0;
    case 0x6E3FA74Du: *address = (uintptr_t)gxm_color_surface_scale; return 0;
    case 0x6A6013E1u: *address = (uintptr_t)gxm_create_sync; return 0;
    case 0x889AE88Cu: *address = (uintptr_t)gxm_destroy_sync; return 0;
    case 0x4811AECBu: *address = (uintptr_t)gxm_texture_init_linear; return 0;
    case 0xE6F0DB27u: *address = (uintptr_t)gxm_texture_init_tiled; return 0;
    case 0xD572D547u: *address = (uintptr_t)gxm_texture_init_swizzled; return 0;
    case 0x6679BEF0u: *address = (uintptr_t)gxm_texture_init_strided; return 0;
    case 0xFA695FD7u: *address = (uintptr_t)gxm_texture_mag; return 0;
    case 0x416764E3u: *address = (uintptr_t)gxm_texture_min; return 0;
    case 0x1CA9FE0Bu: *address = (uintptr_t)gxm_texture_mip_filter; return 0;
    case 0xD2DC4643u: *address = (uintptr_t)gxm_texture_mip_count; return 0;
    case 0x4281763Eu: *address = (uintptr_t)gxm_texture_u_mode; return 0;
    case 0x126CDAA3u: *address = (uintptr_t)gxm_texture_v_mode; return 0;
    case 0xDD6AABFAu: *address = (uintptr_t)gxm_texture_palette; return 0;
    case 0x126A3EB3u: *address = (uintptr_t)gxm_texture_width; return 0;
    case 0x5420A086u: *address = (uintptr_t)gxm_texture_height; return 0;
    case 0xE868D2B3u: *address = (uintptr_t)gxm_texture_format; return 0;
    case 0xCA9D41D1u: *address = (uintptr_t)gxm_depth_surface_init; return 0;
    case 0x05032658u: *address = (uintptr_t)gxm_create_patcher; return 0;
    case 0xEAA5B100u: *address = (uintptr_t)gxm_destroy_patcher; return 0;
    case 0x2B528462u: *address = (uintptr_t)gxm_register_program; return 0;
    case 0xA949A803u: *address = (uintptr_t)gxm_program_from_id; return 0;
    case 0xF103AF8Au: *address = (uintptr_t)gxm_unregister_program; return 0;
    case 0xD5D5FCCDu: *address = (uintptr_t)gxm_program_parameter_count; return 0;
    case 0x06FF9151u: *address = (uintptr_t)gxm_program_parameter; return 0;
    case 0x5C79D59Au: *address = (uintptr_t)gxm_parameter_resource; return 0;
    case 0x65DD0C84u: *address = (uintptr_t)gxm_set_uniform_data_f; return 0;
    case 0xB7BBA6D5u: *address = (uintptr_t)gxm_create_vertex_program; return 0;
    case 0xAC1FF2DAu: *address = (uintptr_t)gxm_release_vertex_program; return 0;
    case 0x4ED2E49Du: *address = (uintptr_t)gxm_create_fragment_program; return 0;
    case 0xBE2743D1u: *address = (uintptr_t)gxm_release_fragment_program; return 0;
    case 0x8734FF4Eu: *address = (uintptr_t)gxm_begin_scene; return 0;
    case 0xFE300E2Fu: *address = (uintptr_t)gxm_end_scene; return 0;
    case 0x3D25FCE9u: *address = (uintptr_t)gxm_pad_heartbeat; return 0;
    case 0xEC5C26B5u: *address = (uintptr_t)gxm_display_queue_add; return 0;
    case 0xB98C5B0Du: *address = (uintptr_t)gxm_display_queue_finish; return 0;
    case 0x70C86868u: *address = (uintptr_t)gxm_set_region_clip; return 0;
    case 0x814F61EBu: *address = (uintptr_t)gxm_set_viewport_enable; return 0;
    case 0x3EB3380Bu: *address = (uintptr_t)gxm_set_viewport; return 0;
    case 0xFD93209Du: *address = (uintptr_t)gxm_set_front_polygon; return 0;
    case 0xF66EC6FEu: *address = (uintptr_t)gxm_set_back_polygon; return 0;
    case 0xE1CA72AEu: *address = (uintptr_t)gxm_set_cull_mode; return 0;
    case 0xF32CBF34u: *address = (uintptr_t)gxm_set_front_depth_write; return 0;
    case 0x14BD831Fu: *address = (uintptr_t)gxm_set_front_depth_func; return 0;
    case 0x8FA6FE44u: *address = (uintptr_t)gxm_set_front_stencil_ref; return 0;
    case 0xB8645A9Au: *address = (uintptr_t)gxm_set_front_stencil_func; return 0;
    case 0x31FF8ABDu: *address = (uintptr_t)gxm_set_vertex_program; return 0;
    case 0xAD2F48D9u: *address = (uintptr_t)gxm_set_fragment_program; return 0;
    case 0x895DF2E9u: *address = (uintptr_t)gxm_set_vertex_stream; return 0;
    case 0x29C34DF5u: *address = (uintptr_t)gxm_set_fragment_texture; return 0;
    case 0x97118913u: *address = (uintptr_t)gxm_reserve_vertex_uniforms; return 0;
    case 0x7B1FABB6u: *address = (uintptr_t)gxm_reserve_fragment_uniforms; return 0;
    case 0xBC059AFCu: *address = (uintptr_t)gxm_draw; return 0;
    case 0x0733D8AEu: *address = (uintptr_t)gxm_finish; return 0;
    default: return 1;
    }
}
