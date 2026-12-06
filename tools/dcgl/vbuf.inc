/* ---- buffers ------------------------------------------------------------
 * Updating a buffer the GPU may still read costs ~0.3 ms a call on the
 * GE8300, whether mapped or with glBufferSubData. With EXT_buffer_storage,
 * each client buffer is backed by persistently mapped storage instead: data
 * is a memcpy, and glBufferData (dcrt's ring orphaning) swaps in a fresh
 * storage block, recycled a few frames later when the GPU is done with it. */

typedef void (*PFN_BufferStorageEXT)(unsigned, intptr_t, const void *, unsigned);
static PFN_BufferStorageEXT p_glBufferStorageEXT;
static int g_storage = -1;

typedef struct { unsigned real; uint8_t *ptr; uint32_t size; } VBuf;
typedef struct { unsigned real; uint8_t *ptr; uint32_t size; unsigned frame; } Spare;
static VBuf *g_vb;          /* indexed by client name */
static unsigned g_vb_cap, g_vb_next = 1;
static Spare g_spare[512];
static int g_nspare;
static struct { unsigned target, name; } g_bound[16];
static unsigned g_frame_no;

#define PERSIST_FLAGS (0x0002u | 0x0040u | 0x0080u) /* MAP_WRITE | PERSISTENT | COHERENT */

static VBuf *vb_get(unsigned name)
{
    if (!name)
        return NULL;
    if (name >= g_vb_cap) {
        unsigned cap = g_vb_cap ? g_vb_cap : 256;
        while (cap <= name)
            cap *= 2;
        g_vb = realloc(g_vb, cap * sizeof(VBuf));
        memset(g_vb + g_vb_cap, 0, (cap - g_vb_cap) * sizeof(VBuf));
        g_vb_cap = cap;
    }
    return &g_vb[name];
}

static void set_bound(unsigned target, unsigned name)
{
    int free_slot = -1;
    for (int i = 0; i < 16; i++) {
        if (g_bound[i].target == target) {
            g_bound[i].name = name;
            return;
        }
        if (!g_bound[i].target && free_slot < 0)
            free_slot = i;
    }
    if (free_slot >= 0) {
        g_bound[free_slot].target = target;
        g_bound[free_slot].name = name;
    }
}

static unsigned bound_name(unsigned target)
{
    for (int i = 0; i < 16; i++)
        if (g_bound[i].target == target)
            return g_bound[i].name;
    return 0;
}

static void retire(VBuf *v)
{
    if (!v->real)
        return;
    if (v->ptr && g_nspare < 512) {
        g_spare[g_nspare++] = (Spare){v->real, v->ptr, v->size, g_frame_no};
    } else {
        glDeleteBuffers(1, &v->real);
    }
    v->real = 0;
    v->ptr = NULL;
    v->size = 0;
}

static int storage_ok(void)
{
    if (g_storage < 0) {
        const char *ext = glGetString(0x1F03);
        p_glBufferStorageEXT = (PFN_BufferStorageEXT)(sdl_GL_GetProcAddress ? sdl_GL_GetProcAddress("glBufferStorageEXT") : NULL);
        const char *off = getenv("DCGL_PERSISTENT");
        g_storage = ext && strstr(ext, "GL_EXT_buffer_storage") && p_glBufferStorageEXT && !(off && *off == '0');
        fprintf(stderr, "[dcgl] server: buffer uploads %s\n",
                g_storage ? "into persistently mapped storage" : "with glBufferSubData");
    }
    return g_storage;
}

/* glBufferData on the buffer bound to `target`. */
static void vb_data(unsigned target, uint32_t size, const void *data, unsigned usage)
{
    unsigned name = bound_name(target);
    VBuf *v = vb_get(name);
    if (!v) {
        glBufferData(target, (intptr_t)size, data, usage);
        return;
    }
    if (!storage_ok()) {
        if (!v->real) {
            glGenBuffers(1, &v->real);
            glBindBuffer(target, v->real);
        }
        glBufferData(target, (intptr_t)size, data, usage);
        v->size = size;
        return;
    }
    retire(v);
    /* A spare of the same size the GPU is done with (4 frames old). */
    for (int i = 0; i < g_nspare; i++)
        if (g_spare[i].size == size && g_frame_no - g_spare[i].frame >= 4) {
            v->real = g_spare[i].real;
            v->ptr = g_spare[i].ptr;
            v->size = size;
            g_spare[i] = g_spare[--g_nspare];
            break;
        }
    if (!v->real) {
        /* Keep the pool bounded: drop old spares of other sizes. */
        for (int i = 0; i < g_nspare && g_nspare > 256;)
            if (g_frame_no - g_spare[i].frame >= 4) {
                glBindBuffer(target, g_spare[i].real);
                glUnmapBuffer(target);
                glDeleteBuffers(1, &g_spare[i].real);
                g_spare[i] = g_spare[--g_nspare];
            } else {
                i++;
            }
        glGenBuffers(1, &v->real);
        glBindBuffer(target, v->real);
        p_glBufferStorageEXT(target, (intptr_t)(size ? size : 4), NULL, PERSIST_FLAGS);
        v->ptr = glMapBufferRange(target, 0, (intptr_t)(size ? size : 4), PERSIST_FLAGS);
        v->size = size;
        if (!v->ptr) {
            fprintf(stderr, "[dcgl] server: persistent map failed (0x%x); using glBufferSubData\n", glGetError());
            glDeleteBuffers(1, &v->real);
            v->real = 0;
            g_storage = 0;
            glGenBuffers(1, &v->real);
            glBindBuffer(target, v->real);
            glBufferData(target, (intptr_t)size, data, usage);
            return;
        }
    }
    glBindBuffer(target, v->real);
    if (data && size)
        memcpy(v->ptr, data, size);
}

static void vb_write(unsigned target, uint32_t off, const void *data, uint32_t len)
{
    VBuf *v = vb_get(bound_name(target));
    if (v && v->ptr && (uint64_t)off + len <= v->size) {
        memcpy(v->ptr + off, data, len);
        return;
    }
    if (len)
        glBufferSubData(target, (intptr_t)off, (intptr_t)len, data);
}

static void vb_bind(unsigned target, unsigned name)
{
    VBuf *v = vb_get(name);
    if (v && !v->real)
        glGenBuffers(1, &v->real);
    set_bound(target, name);
    glBindBuffer(target, v ? v->real : 0);
}

static void (*p_glBindBufferRange)(unsigned, unsigned, unsigned, intptr_t, intptr_t);

static void vb_bind_range(unsigned target, unsigned index, unsigned name, intptr_t off, intptr_t size)
{
    VBuf *v = vb_get(name);
    if (v && !v->real)
        glGenBuffers(1, &v->real);
    if (!p_glBindBufferRange)
        *(void **)&p_glBindBufferRange = gl_proc("glBindBufferRange");
    set_bound(target, name);
    p_glBindBufferRange(target, index, v ? v->real : 0, off, size);
}

static void vb_gen(int n, unsigned *out)
{
    for (int i = 0; i < n; i++) {
        out[i] = g_vb_next++;
        vb_get(out[i]);
    }
}

static void vb_delete(int n, const unsigned *names)
{
    for (int i = 0; i < n; i++) {
        VBuf *v = vb_get(names[i]);
        if (!v)
            continue;
        for (int b = 0; b < 16; b++)
            if (g_bound[b].name == names[i])
                g_bound[b].name = 0;
        retire(v);
    }
}
