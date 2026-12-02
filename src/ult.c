/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "osrt/hle.h"

#include <pthread.h>
#include <stdlib.h>

#define ULT_INVALID ((int32_t)0x80410801u)
#define ULT_BUSY ((int32_t)0x8041080au)
#define ULT_NO_MEMORY ((int32_t)0x80020004u)
#define ULT_MAX_THREADS 128u

typedef struct UltRuntime {
    const void *object;
    uint32_t limit, active;
    struct UltRuntime *next;
} UltRuntime;

typedef struct UltThread {
    const void *object;
    UltRuntime *runtime;
    int32_t (*entry)(uint32_t);
    uint32_t argument;
    pthread_t thread;
    int32_t result;
    int joining;
    struct UltThread *next;
} UltThread;

static pthread_mutex_t ult_lock = PTHREAD_MUTEX_INITIALIZER;
static UltRuntime *runtimes;
static UltThread *threads;
static unsigned thread_count;

static int32_t ult_work_size(uint32_t capacity, uint32_t workers)
{
    if (!capacity || capacity > ULT_MAX_THREADS || !workers)
        return ULT_INVALID;
    /* Guest storage is opaque. OSRT keeps its thread state separately. */
    return 4096;
}

static int32_t ult_runtime_create(void *object, const char *name,
                                   uint32_t capacity, uint32_t workers,
                                   void *work, const void *options)
{
    (void)name;
    (void)options;
    if (!object || !work || ult_work_size(capacity, workers) < 0)
        return ULT_INVALID;
    UltRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime)
        return ULT_NO_MEMORY;
    runtime->object = object;
    runtime->limit = capacity;
    pthread_mutex_lock(&ult_lock);
    for (UltRuntime *existing = runtimes; existing; existing = existing->next) {
        if (existing->object == object) {
            pthread_mutex_unlock(&ult_lock);
            free(runtime);
            return ULT_INVALID;
        }
    }
    runtime->next = runtimes;
    runtimes = runtime;
    pthread_mutex_unlock(&ult_lock);
    return 0;
}

static int32_t ult_runtime_destroy(void *object)
{
    pthread_mutex_lock(&ult_lock);
    UltRuntime **link = &runtimes;
    while (*link && (*link)->object != object)
        link = &(*link)->next;
    UltRuntime *runtime = *link;
    if (!runtime || runtime->active) {
        pthread_mutex_unlock(&ult_lock);
        return runtime ? ULT_BUSY : ULT_INVALID;
    }
    *link = runtime->next;
    pthread_mutex_unlock(&ult_lock);
    free(runtime);
    return 0;
}

static void *ult_worker(void *argument)
{
    UltThread *worker = argument;
    worker->result = worker->entry(worker->argument);
    return NULL;
}

static int32_t ult_thread_create(void *object, const char *name,
                                  int32_t (*entry)(uint32_t), uint32_t argument,
                                  void *context, uint32_t context_size,
                                  void *runtime_object, const void *options)
{
    (void)name;
    (void)context;
    (void)context_size;
    (void)options;
    if (!object || !entry || !runtime_object)
        return ULT_INVALID;
    UltThread *worker = calloc(1, sizeof(*worker));
    if (!worker)
        return ULT_NO_MEMORY;
    worker->object = object;
    worker->entry = entry;
    worker->argument = argument;
    int32_t status = ULT_INVALID;
    pthread_mutex_lock(&ult_lock);
    UltRuntime *runtime = runtimes;
    while (runtime && runtime->object != runtime_object)
        runtime = runtime->next;
    if (!runtime)
        goto done;
    for (UltThread *existing = threads; existing; existing = existing->next)
        if (existing->object == object)
            goto done;
    status = ULT_BUSY;
    if (runtime->active == runtime->limit || thread_count == ULT_MAX_THREADS)
        goto done;
    worker->runtime = runtime;
    if (pthread_create(&worker->thread, NULL, ult_worker, worker)) {
        status = ULT_NO_MEMORY;
        goto done;
    }
    worker->next = threads;
    threads = worker;
    runtime->active++;
    thread_count++;
    status = 0;
done:
    pthread_mutex_unlock(&ult_lock);
    if (status)
        free(worker);
    return status;
}

static int32_t ult_join(void *object, int32_t *result, int wait)
{
    pthread_mutex_lock(&ult_lock);
    UltThread *worker = threads;
    while (worker && worker->object != object)
        worker = worker->next;
    if (!worker || worker->joining || pthread_equal(worker->thread, pthread_self())) {
        pthread_mutex_unlock(&ult_lock);
        return worker ? ULT_BUSY : ULT_INVALID;
    }
    worker->joining = 1;
    pthread_mutex_unlock(&ult_lock);

    int error = wait ? pthread_join(worker->thread, NULL) :
                       pthread_tryjoin_np(worker->thread, NULL);
    pthread_mutex_lock(&ult_lock);
    if (error) {
        worker->joining = 0;
        pthread_mutex_unlock(&ult_lock);
        return ULT_BUSY;
    }
    UltThread **link = &threads;
    while (*link != worker)
        link = &(*link)->next;
    *link = worker->next;
    worker->runtime->active--;
    thread_count--;
    pthread_mutex_unlock(&ult_lock);
    if (result)
        *result = worker->result;
    free(worker);
    return 0;
}

static int32_t ult_thread_join(void *object, int32_t *result)
{
    return ult_join(object, result, 1);
}

static int32_t ult_thread_try_join(void *object, int32_t *result)
{
    return ult_join(object, result, 0);
}

int osrt_ult_has_threads(void)
{
    pthread_mutex_lock(&ult_lock);
    int active = thread_count != 0;
    pthread_mutex_unlock(&ult_lock);
    return active;
}

int osrt_ult_resolve(uint32_t nid, uintptr_t *address)
{
    switch (nid) {
    case 0x5435C586u: *address = (uintptr_t)ult_work_size; return 0;
    case 0x86DDA3AEu: *address = (uintptr_t)ult_runtime_create; return 0;
    case 0x4E9A745Cu: *address = (uintptr_t)ult_runtime_destroy; return 0;
    case 0xB1290375u: *address = (uintptr_t)ult_thread_create; return 0;
    case 0x63483381u: *address = (uintptr_t)ult_thread_join; return 0;
    case 0xB4CF88ACu: *address = (uintptr_t)ult_thread_try_join; return 0;
    default: return 1;
    }
}
