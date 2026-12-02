/* SPDX-License-Identifier: GPL-3.0-or-later
 * Kernel: memory blocks, threads, mutexes, lightweight mutexes, event flags,
 * time. Built on pthreads and mmap.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"

/* ---- object table ------------------------------------------------------ */

enum { OBJ_FREE, OBJ_MEMBLOCK, OBJ_MUTEX, OBJ_EVENTFLAG, OBJ_THREAD };

typedef struct {
    int kind;
    char name[32];
    union {
        struct { void *base; uint32_t size; } mem;
        struct { pthread_mutex_t m; } mutex;
        struct {
            pthread_mutex_t m;
            pthread_cond_t c;
            uint32_t bits;
        } evf;
        struct {
            uint32_t entry;
            uint32_t stack_size;
            pthread_t pt;
            int started;
            int orphaned;   /* deleted while running: the thread frees itself */
            int exit_status;
            void *args;
            uint32_t arg_size;
        } th;
    } u;
} KObj;

#define MAX_OBJ 4096
#define UID_BASE 0x00010001
static KObj g_obj[MAX_OBJ];
static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;

static SceUID obj_new(int kind, const char *name)
{
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_OBJ; i++) {
        if (g_obj[i].kind == OBJ_FREE) {
            memset(&g_obj[i], 0, sizeof(g_obj[i]));
            g_obj[i].kind = kind;
            snprintf(g_obj[i].name, sizeof(g_obj[i].name), "%s",
                     name ? name : "");
            pthread_mutex_unlock(&g_obj_lock);
            return UID_BASE + 2 * i; /* odd, positive, like Vita uids */
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return (SceUID)SCE_KERNEL_ERROR_NO_MEMORY;
}

static KObj *obj_get(SceUID uid, int kind)
{
    int i = (uid - UID_BASE) / 2;
    if (uid < UID_BASE || ((uid - UID_BASE) & 1) || i >= MAX_OBJ)
        return NULL;
    return g_obj[i].kind == kind ? &g_obj[i] : NULL;
}

static void obj_free(KObj *o) { o->kind = OBJ_FREE; }

/* ---- memory blocks ----------------------------------------------------- */

static SceUID hle_sceKernelAllocMemBlock(const char *name, uint32_t type,
                                        uint32_t size, void *opt)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[dcrt] AllocMemBlock %s size %#x failed\n",
                name ? name : "", size);
        return (SceUID)SCE_KERNEL_ERROR_NO_MEMORY;
    }
    SceUID uid = obj_new(OBJ_MEMBLOCK, name);
    if (uid < 0) {
        munmap(p, size);
        return uid;
    }
    KObj *o = obj_get(uid, OBJ_MEMBLOCK);
    o->u.mem.base = p;
    o->u.mem.size = size;
    return uid;
}

static int hle_sceKernelGetMemBlockBase(SceUID uid, void **base)
{
    KObj *o = obj_get(uid, OBJ_MEMBLOCK);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    *base = o->u.mem.base;
    return SCE_OK;
}

static int hle_sceKernelFreeMemBlock(SceUID uid)
{
    pthread_mutex_lock(&g_obj_lock);
    KObj *o = obj_get(uid, OBJ_MEMBLOCK);
    if (!o) {
        pthread_mutex_unlock(&g_obj_lock);
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    }
    munmap(o->u.mem.base, o->u.mem.size);
    obj_free(o);
    pthread_mutex_unlock(&g_obj_lock);
    return SCE_OK;
}

/* The game's memory blocks right now (for dcrt's own scans; a block may be
 * freed after this returns, so read them with process_vm_readv). */
unsigned hle_memblocks(void **base, uint32_t *size, unsigned max)
{
    unsigned n = 0;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_OBJ && n < max; i++)
        if (g_obj[i].kind == OBJ_MEMBLOCK && g_obj[i].u.mem.base) {
            base[n] = g_obj[i].u.mem.base;
            size[n] = g_obj[i].u.mem.size;
            n++;
        }
    pthread_mutex_unlock(&g_obj_lock);
    return n;
}

/* ---- mutexes ----------------------------------------------------------- */

static void init_recursive(pthread_mutex_t *m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

static SceUID hle_sceKernelCreateMutex(const char *name, uint32_t attr,
                                      int init_count, void *opt)
{
    SceUID uid = obj_new(OBJ_MUTEX, name);
    if (uid < 0)
        return uid;
    KObj *o = obj_get(uid, OBJ_MUTEX);
    init_recursive(&o->u.mutex.m);
    for (int i = 0; i < init_count; i++)
        pthread_mutex_lock(&o->u.mutex.m);
    return uid;
}

static int hle_sceKernelLockMutex(SceUID uid, int count, uint32_t *timeout)
{
    KObj *o = obj_get(uid, OBJ_MUTEX);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    for (int i = 0; i < count; i++)
        pthread_mutex_lock(&o->u.mutex.m);
    return SCE_OK;
}

static int hle_sceKernelUnlockMutex(SceUID uid, int count)
{
    KObj *o = obj_get(uid, OBJ_MUTEX);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    for (int i = 0; i < count; i++)
        pthread_mutex_unlock(&o->u.mutex.m);
    return SCE_OK;
}

static int hle_sceKernelDeleteMutex(SceUID uid)
{
    KObj *o = obj_get(uid, OBJ_MUTEX);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_mutex_destroy(&o->u.mutex.m);
    obj_free(o);
    return SCE_OK;
}

/* Lightweight mutexes live in a 32-byte work area owned by the game. We keep
 * a heap pthread mutex and store its pointer in the first word. */
static int hle_sceKernelCreateLwMutex(uint32_t *work, const char *name,
                                      uint32_t attr, int init_count, void *opt)
{
    pthread_mutex_t *m = malloc(sizeof(*m));
    if (!m)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    init_recursive(m);
    for (int i = 0; i < init_count; i++)
        pthread_mutex_lock(m);
    memset(work, 0, 32);
    work[0] = (uint32_t)(uintptr_t)m;
    return SCE_OK;
}

static int hle_sceKernelLockLwMutexCB(uint32_t *work, int count,
                                      uint32_t *timeout)
{
    pthread_mutex_t *m = (pthread_mutex_t *)(uintptr_t)work[0];
    if (!m)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    for (int i = 0; i < count; i++)
        pthread_mutex_lock(m);
    return SCE_OK;
}

static int hle_sceKernelUnlockLwMutex2(uint32_t *work, int count)
{
    pthread_mutex_t *m = (pthread_mutex_t *)(uintptr_t)work[0];
    if (!m)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    for (int i = 0; i < count; i++)
        pthread_mutex_unlock(m);
    return SCE_OK;
}

static int hle_sceKernelDeleteLwMutex(uint32_t *work)
{
    pthread_mutex_t *m = (pthread_mutex_t *)(uintptr_t)work[0];
    if (m) {
        pthread_mutex_destroy(m);
        free(m);
    }
    work[0] = 0;
    return SCE_OK;
}

/* ---- event flags ------------------------------------------------------- */

#define EVF_WAITOR 1
#define EVF_WAITCLEAR 2
#define EVF_WAITCLEAR_PAT 4

static SceUID hle_sceKernelCreateEventFlag(const char *name, uint32_t attr,
                                          uint32_t init, void *opt)
{
    SceUID uid = obj_new(OBJ_EVENTFLAG, name);
    if (uid < 0)
        return uid;
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    pthread_mutex_init(&o->u.evf.m, NULL);
    pthread_cond_init(&o->u.evf.c, NULL);
    o->u.evf.bits = init;
    return uid;
}

static int evf_match(uint32_t bits, uint32_t want, uint32_t mode)
{
    return (mode & EVF_WAITOR) ? (bits & want) != 0 : (bits & want) == want;
}

static void evf_consume(KObj *o, uint32_t want, uint32_t mode)
{
    if (mode & EVF_WAITCLEAR)
        o->u.evf.bits = 0;
    else if (mode & EVF_WAITCLEAR_PAT)
        o->u.evf.bits &= ~want;
}

static int hle_sceKernelSetEventFlag(SceUID uid, uint32_t bits)
{
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_mutex_lock(&o->u.evf.m);
    o->u.evf.bits |= bits;
    pthread_cond_broadcast(&o->u.evf.c);
    pthread_mutex_unlock(&o->u.evf.m);
    return SCE_OK;
}

static int hle_sceKernelClearEventFlag(SceUID uid, uint32_t bits)
{
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_mutex_lock(&o->u.evf.m);
    o->u.evf.bits &= bits; /* Vita clears the bits that are 0 in the mask */
    pthread_mutex_unlock(&o->u.evf.m);
    return SCE_OK;
}

static int hle_sceKernelPollEventFlag(SceUID uid, uint32_t want, uint32_t mode,
                                      uint32_t *out)
{
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_mutex_lock(&o->u.evf.m);
    int ok = evf_match(o->u.evf.bits, want, mode);
    if (out)
        *out = o->u.evf.bits;
    if (ok)
        evf_consume(o, want, mode);
    pthread_mutex_unlock(&o->u.evf.m);
    return ok ? SCE_OK : SCE_KERNEL_ERROR_EVENT_COND;
}

static int hle_sceKernelWaitEventFlagCB(SceUID uid, uint32_t want,
                                        uint32_t mode, uint32_t *out,
                                        uint32_t *timeout_us)
{
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    struct timespec dl;
    if (timeout_us) {
        clock_gettime(CLOCK_REALTIME, &dl);
        uint64_t ns = (uint64_t)dl.tv_nsec + (uint64_t)*timeout_us * 1000u;
        dl.tv_sec += ns / 1000000000u;
        dl.tv_nsec = ns % 1000000000u;
    }
    pthread_mutex_lock(&o->u.evf.m);
    int rc = SCE_OK;
    while (!evf_match(o->u.evf.bits, want, mode)) {
        if (timeout_us) {
            if (pthread_cond_timedwait(&o->u.evf.c, &o->u.evf.m, &dl) ==
                ETIMEDOUT) {
                rc = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
                break;
            }
        } else {
            pthread_cond_wait(&o->u.evf.c, &o->u.evf.m);
        }
    }
    if (out)
        *out = o->u.evf.bits;
    if (rc == SCE_OK)
        evf_consume(o, want, mode);
    pthread_mutex_unlock(&o->u.evf.m);
    return rc;
}

static int hle_sceKernelDeleteEventFlag(SceUID uid)
{
    KObj *o = obj_get(uid, OBJ_EVENTFLAG);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_cond_destroy(&o->u.evf.c);
    pthread_mutex_destroy(&o->u.evf.m);
    obj_free(o);
    return SCE_OK;
}

/* ---- threads ----------------------------------------------------------- */

#define MAIN_THREAD_UID 0x40010003
static __thread SceUID t_self = MAIN_THREAD_UID;

static SceUID hle_sceKernelCreateThread(const char *name, uint32_t entry,
                                       int prio, uint32_t stack_size,
                                       uint32_t attr, int affinity, void *opt)
{
    SceUID uid = obj_new(OBJ_THREAD, name);
    if (uid < 0)
        return uid;
    KObj *o = obj_get(uid, OBJ_THREAD);
    o->u.th.entry = entry;
    o->u.th.stack_size = stack_size;
    return uid;
}

/* Runs when the thread leaves entry, including through sceKernelExitThread's
 * pthread_exit. Only an orphaned thread frees its own slot: otherwise the
 * handle still owns them and DeleteThread does it. */
static void thread_slot_cleanup(void *arg)
{
    KObj *o = arg;
    if (o->u.th.orphaned) {
        free(o->u.th.args);
        o->u.th.args = NULL;
        obj_free(o);
    }
}

static void *thread_trampoline(void *arg)
{
    KObj *o = arg;
    t_self = (SceUID)(UID_BASE + 2 * (int)(o - g_obj));
    int (*entry)(uint32_t, void *) =
        (int (*)(uint32_t, void *))(uintptr_t)o->u.th.entry;
    pthread_cleanup_push(thread_slot_cleanup, o);
    o->u.th.exit_status = entry(o->u.th.arg_size, o->u.th.args);
    pthread_cleanup_pop(1);
    return NULL;
}

static int hle_sceKernelStartThread(SceUID uid, uint32_t arg_size,
                                    const void *argp)
{
    KObj *o = obj_get(uid, OBJ_THREAD);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    /* Vita copies the argument block onto the new thread's stack. */
    o->u.th.arg_size = arg_size;
    o->u.th.args = NULL;
    if (arg_size && argp) {
        o->u.th.args = malloc(arg_size);
        memcpy(o->u.th.args, argp, arg_size);
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    size_t ss = o->u.th.stack_size < 256 * 1024 ? 256 * 1024 : o->u.th.stack_size;
    pthread_attr_setstacksize(&a, ss);
    int rc = pthread_create(&o->u.th.pt, &a, thread_trampoline, o);
    pthread_attr_destroy(&a);
    if (rc)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    o->u.th.started = 1;
    return SCE_OK;
}

static int hle_sceKernelWaitThreadEnd(SceUID uid, int *status,
                                      uint32_t *timeout)
{
    KObj *o = obj_get(uid, OBJ_THREAD);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    if (o->u.th.started) {
        pthread_join(o->u.th.pt, NULL);
        o->u.th.started = 0;
    }
    if (status)
        *status = o->u.th.exit_status;
    return o->u.th.exit_status;
}

static int hle_sceKernelExitThread(int status)
{
    if (t_self != MAIN_THREAD_UID) {
        KObj *o = obj_get(t_self, OBJ_THREAD);
        if (o)
            o->u.th.exit_status = status;
    }
    pthread_exit(NULL);
}

static int hle_sceKernelDeleteThread(SceUID uid)
{
    KObj *o = obj_get(uid, OBJ_THREAD);
    if (!o)
        return SCE_KERNEL_ERROR_UNKNOWN_UID;
    if (o->u.th.started) {
        /* Still running: the trampoline reads args and writes exit_status,
         * so freeing either here would be a use-after-free — and returning
         * the slot to the pool lets obj_new() hand it to another object
         * before that write lands. Detach it and let it clean up itself. */
        fprintf(stderr, "[dcrt] DeleteThread %d: still running, freed when it exits\n", uid);
        pthread_detach(o->u.th.pt);
        o->u.th.orphaned = 1;
        return SCE_OK;
    }
    free(o->u.th.args);
    o->u.th.args = NULL;
    obj_free(o);
    return SCE_OK;
}

static SceUID hle_sceKernelGetThreadId(void) { return t_self; }
static int hle_ok(void) { return SCE_OK; }

static int hle_sceKernelDelayThread(uint32_t us)
{
    usleep(us ? us : 1);
    return SCE_OK;
}

static uint64_t hle_sceKernelGetProcessTimeWide(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int hle_sceKernelGetThreadCpuAffinityMask2(SceUID uid) { return 0; }

const HleNamed hle_kernel_table[] = {
    HLE("SceSysmem", sceKernelAllocMemBlock),
    HLE("SceSysmem", sceKernelGetMemBlockBase),
    HLE("SceSysmem", sceKernelFreeMemBlock),
    HLE("SceLibKernel", sceKernelCreateMutex),
    HLE("SceLibKernel", sceKernelLockMutex),
    HLE("SceThreadmgr", sceKernelUnlockMutex),
    HLE("SceThreadmgr", sceKernelDeleteMutex),
    HLE("SceLibKernel", sceKernelCreateLwMutex),
    HLE("SceLibKernel", sceKernelLockLwMutexCB),
    HLE("SceLibKernel", sceKernelUnlockLwMutex2),
    HLE("SceLibKernel", sceKernelDeleteLwMutex),
    HLE("SceLibKernel", sceKernelCreateEventFlag),
    HLE("SceThreadmgr", sceKernelSetEventFlag),
    HLE("SceThreadmgr", sceKernelClearEventFlag),
    HLE("SceLibKernel", sceKernelPollEventFlag),
    HLE("SceLibKernel", sceKernelWaitEventFlagCB),
    HLE("SceThreadmgr", sceKernelDeleteEventFlag),
    HLE("SceLibKernel", sceKernelCreateThread),
    HLE("SceLibKernel", sceKernelStartThread),
    HLE("SceLibKernel", sceKernelWaitThreadEnd),
    HLE_AS("SceLibKernel", "sceKernelWaitThreadEndCB", hle_sceKernelWaitThreadEnd),
    HLE("SceThreadmgrCoredumpTime", sceKernelExitThread),
    HLE("SceThreadmgr", sceKernelDeleteThread),
    HLE("SceLibKernel", sceKernelGetThreadId),
    HLE("SceLibKernel", sceKernelGetThreadCpuAffinityMask2),
    HLE_AS("SceThreadmgr", "sceKernelChangeThreadCpuAffinityMask", hle_ok),
    HLE_AS("SceThreadmgr", "sceKernelChangeThreadPriority", hle_ok),
    HLE("SceThreadmgr", sceKernelDelayThread),
    HLE_AS("SceThreadmgr", "sceKernelDelayThreadCB", hle_sceKernelDelayThread),
    HLE("SceLibKernel", sceKernelGetProcessTimeWide),
    HLE_AS("SceProcessmgr", "sceKernelPowerTick", hle_ok),
};
const unsigned hle_kernel_count = sizeof(hle_kernel_table) / sizeof(hle_kernel_table[0]);
