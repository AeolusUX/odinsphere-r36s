/* SPDX-License-Identifier: GPL-3.0-or-later
 * SceUlt user-level threads, run as host threads. A runtime only records
 * its limits; each ulthread becomes a pthread that runs the entry and can be
 * joined. Ulthreads on a Vita are cooperative within a few worker threads;
 * code written for them also runs when they are preemptive.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"

#define ULT_ERROR_INVALID 0x80410801u /* SCE_ULT_ERROR_INVALID */
#define ULT_ERROR_BUSY 0x8041080Au    /* SCE_ULT_ERROR_BUSY (not finished yet) */

typedef struct {
    pthread_t pt;
    uint32_t entry, arg;
    int32_t status;
    int done, joined;
    pthread_mutex_t m;
    pthread_cond_t c;
} Ult;

/* The game's SceUltUlthread object is opaque storage; its first word holds
 * our record. */
static Ult *ult_of(void *ulthread)
{
    Ult *u;
    memcpy(&u, ulthread, sizeof(u));
    return u;
}

static int32_t hle_sceUltUlthreadRuntimeGetWorkAreaSize(uint32_t max_ulthreads, uint32_t workers)
{
    (void)max_ulthreads;
    (void)workers;
    return 4096;
}

static int hle__sceUltUlthreadRuntimeCreate(void *runtime, const char *name, uint32_t max_ulthreads,
                                            uint32_t workers, void *work_area, const void *opt)
{
    (void)work_area;
    (void)opt;
    if (!runtime)
        return (int)ULT_ERROR_INVALID;
    fprintf(stderr, "[dcrt] ult: runtime %s, %u ulthreads, %u workers\n", name ? name : "?", max_ulthreads, workers);
    return 0;
}

static int hle_sceUltUlthreadRuntimeDestroy(void *runtime)
{
    (void)runtime;
    return 0;
}

static void *ult_main(void *arg)
{
    Ult *u = arg;
    int32_t (*entry)(uint32_t) = (int32_t (*)(uint32_t))(uintptr_t)u->entry;
    int32_t st = entry(u->arg);
    pthread_mutex_lock(&u->m);
    u->status = st;
    u->done = 1;
    pthread_cond_broadcast(&u->c);
    pthread_mutex_unlock(&u->m);
    return NULL;
}

/* _sceUltUlthreadCreate(ulthread, name, entry, arg, context, context_size,
 * runtime, opt) */
static int hle__sceUltUlthreadCreate(void *ulthread, const char *name, uint32_t entry, uint32_t arg,
                                     void *context, uint32_t context_size, void *runtime, const void *opt)
{
    (void)context;
    (void)context_size;
    (void)runtime;
    (void)opt;
    if (!ulthread || !entry)
        return (int)ULT_ERROR_INVALID;
    Ult *u = calloc(1, sizeof(*u));
    if (!u)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    u->entry = entry;
    u->arg = arg;
    pthread_mutex_init(&u->m, NULL);
    pthread_cond_init(&u->c, NULL);
    memcpy(ulthread, &u, sizeof(u));
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 * 1024);
    int rc = pthread_create(&u->pt, &a, ult_main, u);
    pthread_attr_destroy(&a);
    if (rc) {
        free(u);
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    static unsigned logged;
    if (logged++ < 8)
        fprintf(stderr, "[dcrt] ult: ulthread %s entry %#x arg %#x\n", name ? name : "?", entry, arg);
    return 0;
}

static int ult_join(void *ulthread, int32_t *status, int wait)
{
    Ult *u = ulthread ? ult_of(ulthread) : NULL;
    if (!u)
        return (int)ULT_ERROR_INVALID;
    pthread_mutex_lock(&u->m);
    while (!u->done && wait)
        pthread_cond_wait(&u->c, &u->m);
    const int done = u->done;
    pthread_mutex_unlock(&u->m);
    if (!done)
        return (int)ULT_ERROR_BUSY;
    if (!u->joined) {
        pthread_join(u->pt, NULL);
        u->joined = 1;
    }
    if (status)
        *status = u->status;
    return 0;
}

static int hle_sceUltUlthreadJoin(void *ulthread, int32_t *status) { return ult_join(ulthread, status, 1); }
static int hle_sceUltUlthreadTryJoin(void *ulthread, int32_t *status) { return ult_join(ulthread, status, 0); }

const HleNamed hle_ult_table[] = {
    HLE("SceUlt", sceUltUlthreadRuntimeGetWorkAreaSize),
    HLE("SceUlt", _sceUltUlthreadRuntimeCreate),
    HLE("SceUlt", sceUltUlthreadRuntimeDestroy),
    HLE("SceUlt", _sceUltUlthreadCreate),
    HLE("SceUlt", sceUltUlthreadJoin),
    HLE("SceUlt", sceUltUlthreadTryJoin),
};
const unsigned hle_ult_count = sizeof(hle_ult_table) / sizeof(hle_ult_table[0]);
