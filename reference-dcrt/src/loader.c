/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "loader.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>

#include "nid_db.h"
#include "reloc.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

extern void dc_import_trampoline(void);
extern void dc_trace_trampoline(void);

typedef struct {
    const char *library;
    uint32_t nid;
    const char *name;
    unsigned calls;
    HleFunc fn; /* bound implementation, or NULL */
} ImportInfo;

static HleBinding *g_hle;
static unsigned g_hle_count;
static ImportInfo *g_imports;
static unsigned g_import_count;

static void set_err(char *err, unsigned errlen, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

void hle_register(const HleBinding *table, unsigned count)
{
    HleBinding *n = realloc(g_hle, (g_hle_count + count) * sizeof(*n));
    if (!n)
        abort();
    memcpy(n + g_hle_count, table, count * sizeof(*n));
    g_hle = n;
    g_hle_count += count;
}

static HleFunc hle_find(const char *library, uint32_t nid)
{
    for (unsigned i = g_hle_count; i-- > 0;)
        if (g_hle[i].nid == nid && strcmp(g_hle[i].library, library) == 0)
            return g_hle[i].fn;
    return NULL;
}

uint32_t dc_import_dispatch(uint32_t index, uint32_t *regs)
{
    const char *lib = "?", *name = "?";
    uint32_t nid = 0;
    unsigned calls = 0;
    if (index < g_import_count) {
        ImportInfo *ii = &g_imports[index];
        lib = ii->library;
        nid = ii->nid;
        name = ii->name ? ii->name : "?";
        calls = ++ii->calls;
    }
    if (calls <= 3)
        fprintf(stderr,
                "[dcrt] unimplemented %s::%s (%08X) r0=%#x r1=%#x r2=%#x r3=%#x%s\n",
                lib, name, nid, regs[0], regs[1], regs[2], regs[3],
                calls == 3 ? " (further calls not logged)" : "");
    const char *strict = getenv("DCRT_STRICT");
    if (strict && *strict == '1') {
        fprintf(stderr, "[dcrt] DCRT_STRICT set, stopping\n");
        exit(3);
    }
    return 0;
}

/* DCRT_TRACE_HLE=N logs the first N calls (default 5) of every bound
 * import before running it. dc_trace_trampoline saves the argument
 * registers, calls this, then jumps to the returned implementation. */
static unsigned g_trace_max;
static int g_route; /* bound imports go through dc_trace_dispatch */
static unsigned g_import_count;
static unsigned *g_prev_calls;

/* DCRT_HLE_STATS=1: every 10 s, list the imports the game called most
 * since the last report, to see what it is waiting on. */
static void *hle_stats_thread(void *arg)
{
    (void)arg;
    for (int round = 1;; round++) {
        sleep(10);
        unsigned top[40] = {0};
        unsigned topn[40] = {0};
        int n = 0;
        for (unsigned i = 0; i < g_import_count; i++) {
            unsigned c = __atomic_load_n(&g_imports[i].calls, __ATOMIC_RELAXED);
            unsigned d = c - g_prev_calls[i];
            g_prev_calls[i] = c;
            if (!d)
                continue;
            int at = n < 40 ? n++ : 39;
            if (at == 39 && n == 40 && d <= topn[39])
                continue;
            while (at > 0 && topn[at - 1] < d) {
                top[at] = top[at - 1];
                topn[at] = topn[at - 1];
                at--;
            }
            top[at] = i;
            topn[at] = d;
        }
        fprintf(stderr, "[dcrt] hle stats %ds: %d imports called\n", round * 10, n);
        for (int k = 0; k < n; k++) {
            const ImportInfo *ii = &g_imports[top[k]];
            fprintf(stderr, "[dcrt]   %8u %s::%s%s\n", topn[k], ii->library,
                    ii->name ? ii->name : "?", ii->fn ? "" : " (unimplemented)");
        }
    }
    return NULL;
}

/* DCRT_TRACE_LAST=1 (or any tracing): remember the last 32 import calls
 * so a crash report can list them. */
#define RECENT_CALLS 1024
static struct { uint32_t index, r[4], lr, tid; } g_recent[RECENT_CALLS];
static unsigned g_recent_at;

void dc_dump_recent_calls(void)
{
    if (!g_route)
        return;
    unsigned end = __atomic_load_n(&g_recent_at, __ATOMIC_RELAXED);
    unsigned start = end > RECENT_CALLS ? end - RECENT_CALLS : 0;
    char buf[256];
    /* The crashing thread's last 60 calls, then the last 8 of any thread. */
    if (getenv("DCRT_RECENT_ALL")) {
        unsigned from_all = end > 200 ? end - 200 : 0;
        if (from_all < start)
            from_all = start;
        for (unsigned k = from_all; k < end; k++) {
            const ImportInfo *ia = &g_imports[g_recent[k % RECENT_CALLS].index];
            int m = snprintf(buf, sizeof(buf), "[dcrt] all call %u: %s::%s r0=%#x r1=%#x r2=%#x r3=%#x lr=%#x tid %u\n",
                             k, ia->library, ia->name ? ia->name : "?", g_recent[k % RECENT_CALLS].r[0],
                             g_recent[k % RECENT_CALLS].r[1], g_recent[k % RECENT_CALLS].r[2],
                             g_recent[k % RECENT_CALLS].r[3], g_recent[k % RECENT_CALLS].lr,
                             g_recent[k % RECENT_CALLS].tid);
            if (m > 0)
                (void)!write(2, buf, (size_t)m);
        }
        return;
    }
    const uint32_t me = (uint32_t)syscall(SYS_gettid);
    unsigned mine = 0, from = start;
    for (unsigned k = end; k-- > start;)
        if (g_recent[k % RECENT_CALLS].tid == me && ++mine == 60) {
            from = k;
            break;
        }
    for (unsigned k = from; k < end; k++) {
        if (g_recent[k % RECENT_CALLS].tid != me && k + 8 < end)
            continue;
        const ImportInfo *ii = &g_imports[g_recent[k % RECENT_CALLS].index];
        int n = snprintf(buf, sizeof(buf), "[dcrt] recent call %u: %s::%s r0=%#x r1=%#x r2=%#x r3=%#x lr=%#x tid %u\n",
                         k, ii->library, ii->name ? ii->name : "?", g_recent[k % RECENT_CALLS].r[0],
                         g_recent[k % RECENT_CALLS].r[1], g_recent[k % RECENT_CALLS].r[2],
                         g_recent[k % RECENT_CALLS].r[3], g_recent[k % RECENT_CALLS].lr,
                         g_recent[k % RECENT_CALLS].tid);
        if (n > 0)
            (void)!write(2, buf, (size_t)n);
    }
}

HleFunc dc_trace_dispatch(uint32_t index, const uint32_t *regs)
{
    ImportInfo *ii = &g_imports[index];
    {
        unsigned k = __atomic_fetch_add(&g_recent_at, 1, __ATOMIC_RELAXED) % RECENT_CALLS;
        g_recent[k].index = index;
        g_recent[k].r[0] = regs[0];
        g_recent[k].r[1] = regs[1];
        g_recent[k].r[2] = regs[2];
        g_recent[k].r[3] = regs[3];
        g_recent[k].lr = regs[5];
        g_recent[k].tid = (uint32_t)syscall(SYS_gettid);
    }
    unsigned calls = __atomic_add_fetch(&ii->calls, 1, __ATOMIC_RELAXED);
    if (calls <= g_trace_max)
        fprintf(stderr, "[dcrt] call %s::%s r0=%#x r1=%#x r2=%#x r3=%#x lr=%#x%s\n",
                ii->library, ii->name ? ii->name : "?", regs[0], regs[1],
                regs[2], regs[3], regs[5],
                calls == g_trace_max ? " (further calls not logged)" : "");
    return ii->fn;
}

/* ARM-mode encodings used to rewrite a 12-byte Vita import stub as
 * movw r12, #lo; movt r12, #hi; bx r12. */
static uint32_t arm_movw_r12(uint32_t v)
{
    return 0xE300C000u | ((v & 0xF000u) << 4) | (v & 0xFFFu);
}
static uint32_t arm_movt_r12(uint32_t v)
{
    v >>= 16;
    return 0xE340C000u | ((v & 0xF000u) << 4) | (v & 0xFFFu);
}
#define ARM_BX_R12 0xE12FFF1Cu

static void write_stub(uint32_t stub_addr, uint32_t target)
{
    uint32_t *p = (uint32_t *)(uintptr_t)stub_addr;
    p[0] = arm_movw_r12(target);
    p[1] = arm_movt_r12(target);
    p[2] = ARM_BX_R12;
}

static int prot_for(uint32_t flags)
{
    int prot = 0;
    if (flags & 4) prot |= PROT_READ;
    if (flags & 2) prot |= PROT_WRITE;
    if (flags & 1) prot |= PROT_EXEC | PROT_READ;
    return prot ? prot : PROT_READ;
}

int loader_map(const VitaModule *m, LoadedModule *out, char *err,
               unsigned errlen)
{
    memset(out, 0, sizeof(*out));
    if (m->e_type != VITA_ET_SCE_EXEC) {
        set_err(err, errlen, "only fixed-address executables are supported so far");
        return -1;
    }
    /* Reserve one range covering every loadable segment. */
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < m->num_segments; i++) {
        const VitaSegment *s = &m->segments[i];
        if (s->type != 1 || !s->memsz)
            continue;
        if (s->vaddr < lo) lo = s->vaddr;
        if (s->vaddr + s->memsz > hi) hi = s->vaddr + s->memsz;
    }
    lo &= ~0xFFFu;
    hi = (hi + 0xFFFu) & ~0xFFFu;
    void *want = (void *)(uintptr_t)lo;
    void *got = mmap(want, hi - lo, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (got != MAP_FAILED && got != want) {
        /* Kernels before 4.17 ignore MAP_FIXED_NOREPLACE and treat it as a
         * hint; refuse rather than run the game at the wrong address. */
        munmap(got, hi - lo);
        got = MAP_FAILED;
        errno = EEXIST;
    }
    if (got == MAP_FAILED) {
        set_err(err, errlen, "cannot map %#x..%#x: %s", lo, hi, strerror(errno));
        return -1;
    }
    out->base = lo;
    out->size = hi - lo;
    for (uint32_t i = 0; i < m->num_segments; i++) {
        const VitaSegment *s = &m->segments[i];
        if (s->type == 1 && s->data)
            memcpy((void *)(uintptr_t)s->vaddr, s->data, s->filesz);
    }

    /* Bind imports. Unimplemented ones get a 16-byte thunk:
     *   ldr r12, [pc]      ; import index
     *   ldr pc, [pc]       ; common trampoline
     *   .word index, .word trampoline */
    unsigned total = 0;
    for (uint32_t i = 0; i < m->num_imports; i++)
        total += m->imports[i].num_functions;
    g_imports = calloc(total ? total : 1, sizeof(*g_imports));
    g_import_count = total;
    size_t thunk_bytes = ((size_t)total * 16 + 0xFFF) & ~(size_t)0xFFF;
    uint32_t *thunks = thunk_bytes
        ? mmap(NULL, thunk_bytes, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
        : NULL;
    if (!g_imports || thunks == MAP_FAILED) {
        set_err(err, errlen, "out of memory for import thunks");
        return -1;
    }
    const char *tr = getenv("DCRT_TRACE_HLE");
    if (tr && *tr) {
        g_trace_max = (unsigned)strtoul(tr, NULL, 0);
        if (!g_trace_max)
            g_trace_max = 5;
    }
    g_route = g_trace_max != 0;
    const char *st = getenv("DCRT_HLE_STATS");
    int stats = st && *st && *st != '0';
    if (stats)
        g_route = 1;
    const char *tl = getenv("DCRT_TRACE_LAST");
    if (tl && *tl && *tl != '0')
        g_route = 1;
    unsigned idx = 0;
    for (uint32_t i = 0; i < m->num_imports; i++) {
        const VitaImportLib *l = &m->imports[i];
        for (uint32_t f = 0; f < l->num_functions; f++, idx++) {
            ImportInfo *ii = &g_imports[idx];
            ii->library = l->library;
            ii->nid = l->func_nids[f];
            ii->name = nid_lookup(l->library, ii->nid);
            uint32_t stub = l->func_entries[f];
            if (stub < lo || stub + 12 > hi) {
                set_err(err, errlen, "%s stub %#x outside module", l->library, stub);
                return -1;
            }
            HleFunc fn = hle_find(l->library, ii->nid);
            ii->fn = fn;
            uint32_t target;
            if (fn && g_route) {
                uint32_t *t = thunks + 4 * idx;
                t[0] = 0xE59FC000u;
                t[1] = 0xE59FF000u;
                t[2] = idx;
                t[3] = (uint32_t)(uintptr_t)dc_trace_trampoline;
                target = (uint32_t)(uintptr_t)t;
                out->bound++;
            } else if (fn) {
                target = (uint32_t)(uintptr_t)fn;
                out->bound++;
            } else {
                uint32_t *t = thunks + 4 * idx;
                t[0] = 0xE59FC000u; /* ldr r12, [pc, #0] */
                t[1] = 0xE59FF000u; /* ldr pc, [pc, #0] */
                t[2] = idx;
                t[3] = (uint32_t)(uintptr_t)dc_import_trampoline;
                target = (uint32_t)(uintptr_t)t;
                out->stubbed++;
            }
            write_stub(stub, target);
        }
    }
    g_import_count = total;

    /* Variable imports: point every use at our storage. A variable with no
     * implementation gets a zeroed placeholder word so reads see 0 rather
     * than whatever the reference table held. */
    for (uint32_t i = 0; i < m->num_imports; i++) {
        const VitaImportLib *l = &m->imports[i];
        for (uint32_t v = 0; v < l->num_vars; v++) {
            uint32_t nid = l->var_nids[v];
            const char *name = nid_lookup(l->library, nid);
            HleFunc addr = hle_find(l->library, nid);
            if (addr) {
                out->vars_bound++;
            } else {
                static uint32_t placeholder[64];
                addr = (HleFunc)(void *)&placeholder[out->vars_missing % 64];
                out->vars_missing++;
                fprintf(stderr, "[dcrt] unimplemented variable %s::%s (%08X)\n",
                        l->library, name ? name : "?", nid);
            }
            int n = vita_reloc_var_import(m, l->var_entries[v],
                                          (uint32_t)(uintptr_t)addr, err, errlen);
            if (n < 0)
                return -1;
            if (getenv("DCRT_TRACE_HLE"))
                fprintf(stderr, "[dcrt] variable %s::%s -> %p, %d uses\n", l->library,
                        name ? name : "?", (void *)addr, n);
        }
    }

    if (thunks && mprotect(thunks, thunk_bytes, PROT_READ | PROT_EXEC)) {
        set_err(err, errlen, "mprotect thunks: %s", strerror(errno));
        return -1;
    }
    /* Apply final segment protections and make new code visible. */
    for (uint32_t i = 0; i < m->num_segments; i++) {
        const VitaSegment *s = &m->segments[i];
        if (s->type != 1 || !s->memsz)
            continue;
        uint32_t a = s->vaddr & ~0xFFFu;
        uint32_t e = (s->vaddr + s->memsz + 0xFFFu) & ~0xFFFu;
        if (mprotect((void *)(uintptr_t)a, e - a, prot_for(s->flags))) {
            set_err(err, errlen, "mprotect segment %u: %s", i, strerror(errno));
            return -1;
        }
        if (s->flags & 1)
            __builtin___clear_cache((char *)(uintptr_t)a, (char *)(uintptr_t)e);
    }
    if (thunks)
        __builtin___clear_cache((char *)thunks, (char *)thunks + thunk_bytes);
    if (stats) {
        g_prev_calls = calloc(total ? total : 1, sizeof(*g_prev_calls));
        pthread_t t;
        if (g_prev_calls && !pthread_create(&t, NULL, hle_stats_thread, NULL))
            pthread_detach(t);
    }
    return 0;
}

/* module_info stores module_start without the Thumb bit, so decide the
 * instruction set from the code itself: ARM instructions at a function
 * entry almost always use the "always" condition (top nibble 0xE), while a
 * Thumb-2 entry starts with 16-bit or 32-bit Thumb encodings.
 * DCRT_ENTRY_MODE=arm|thumb overrides the guess. */
uint32_t loader_entry_address(uint32_t addr, const char **mode)
{
    const char *force = getenv("DCRT_ENTRY_MODE");
    int thumb;
    if (addr & 1) {
        thumb = 1;
    } else if (force && strcmp(force, "arm") == 0) {
        thumb = 0;
    } else if (force && strcmp(force, "thumb") == 0) {
        thumb = 1;
    } else {
        uint32_t w0 = *(const uint32_t *)(uintptr_t)addr;
        uint32_t w1 = *(const uint32_t *)(uintptr_t)(addr + 4);
        thumb = !((w0 >> 28) == 0xE && (w1 >> 28) == 0xE);
    }
    if (mode)
        *mode = thumb ? "thumb" : "arm";
    return thumb ? (addr | 1u) : (addr & ~1u);
}

int loader_call_start(const VitaModule *m, uint32_t args, void *argp)
{
    if (!m->module_start)
        return -1;
    const char *mode;
    uint32_t entry = loader_entry_address(m->module_start, &mode);
    const uint8_t *b = (const uint8_t *)(uintptr_t)(m->module_start & ~1u);
    fprintf(stderr,
            "[dcrt] entry %#x mode=%s first bytes %02x%02x %02x%02x %02x%02x %02x%02x\n",
            entry, mode, b[1], b[0], b[3], b[2], b[5], b[4], b[7], b[6]);
    /* Calling through a pointer with bit 0 set makes blx enter Thumb. */
    int (*start)(uint32_t, void *) = (int (*)(uint32_t, void *))(uintptr_t)entry;
    return start(args, argp);
}
