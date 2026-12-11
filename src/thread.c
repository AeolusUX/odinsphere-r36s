/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "osrt/hle.h"
#include "osrt/module.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define THREAD_INVALID ((int32_t)0x80020005u)
#define THREAD_NO_MEMORY ((int32_t)0x80020004u)
#define THREAD_UNKNOWN ((int32_t)0x80028021u)
#define THREAD_BUSY ((int32_t)0x80028028u)
#define THREAD_CANNOT_WAIT ((int32_t)0x80028004u)
#define THREAD_TIMEOUT ((int32_t)0x80028005u)
#define LW_UNKNOWN ((int32_t)0x80028181u)
#define LW_RECURSIVE ((int32_t)0x80028182u)
#define LW_OVERFLOW ((int32_t)0x80028183u)
#define LW_UNDERFLOW ((int32_t)0x80028184u)
#define LW_BUSY ((int32_t)0x80028185u)
#define LW_NOT_OWNED ((int32_t)0x80028186u)
#define LW_WAIT_DELETED ((int32_t)0x800281c2u)

typedef struct {
    int id, running, result;
    unsigned waiters;
    size_t stack_size;
    int (*entry)(uint32_t, const void *);
    const void *process_param;
    void *arguments;
    uint32_t argument_size;
    char name[32];
} GuestThread;

static GuestThread threads[128];
static int next_id = 0x20000;
static _Thread_local int current_id = 1;
static pthread_mutex_t thread_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t thread_once = PTHREAD_ONCE_INIT;
static pthread_cond_t thread_finished;
static int thread_ready;

typedef struct {
    const void *work;
    uint64_t generation;
    pthread_t owner;
    int count, recursive;
} LwMutex;

static LwMutex lw_mutexes[256];
static uint64_t next_lw_generation = 1;

static void initialize_threads(void)
{
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes))
        return;
    if (!pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC))
        thread_ready = pthread_cond_init(&thread_finished, &attributes) == 0;
    pthread_condattr_destroy(&attributes);
}

static GuestThread *find_thread(int id)
{
    if (id <= 0)
        return NULL;
    for (size_t i = 0; i < sizeof(threads) / sizeof(threads[0]); ++i) {
        if (threads[i].id == id)
            return &threads[i];
    }
    return NULL;
}

int osrt_thread_id(void)
{
    return current_id;
}

int osrt_thread_has_workers(void)
{
    int running = 0;
    pthread_mutex_lock(&thread_lock);
    for (size_t i = 0; i < sizeof(threads) / sizeof(threads[0]); ++i) {
        if (threads[i].running) {
            running = 1;
            break;
        }
    }
    pthread_mutex_unlock(&thread_lock);
    return running;
}

static int create_thread(const char *name, int (*entry)(uint32_t, const void *),
                         int priority, unsigned stack_size, unsigned attr,
                         int affinity, const void *options)
{
    (void)priority;
    (void)attr;
    (void)affinity;
    (void)options;
    if (!name || !entry || !stack_size)
        return THREAD_INVALID;
    pthread_once(&thread_once, initialize_threads);
    if (!thread_ready)
        return THREAD_NO_MEMORY;
    int id = THREAD_NO_MEMORY;
    pthread_mutex_lock(&thread_lock);
    for (size_t i = 0; i < sizeof(threads) / sizeof(threads[0]); ++i) {
        if (threads[i].id || next_id == INT_MAX)
            continue;
        id = next_id++;
        threads[i] = (GuestThread){
            .id = id,
            .stack_size = stack_size < 0x40000u ? 0x40000u : stack_size,
            .entry = entry
        };
        snprintf(threads[i].name, sizeof(threads[i].name), "%.31s", name);
        break;
    }
    pthread_mutex_unlock(&thread_lock);
    return id;
}

static void *run_thread(void *arg)
{
    GuestThread *thread = arg;
    current_id = thread->id;
    osrt_hle_set_process_param(thread->process_param);
    int result = osrt_call_guest_thread(thread->entry, thread->argument_size,
                                       thread->arguments);
    osrt_hle_set_process_param(NULL);
    pthread_mutex_lock(&thread_lock);
    free(thread->arguments);
    thread->arguments = NULL;
    thread->result = result;
    thread->running = 0;
    pthread_cond_broadcast(&thread_finished);
    pthread_mutex_unlock(&thread_lock);
    return NULL;
}

static int start_thread(int id, uint32_t length, const void *arguments)
{
    if (length && !arguments)
        return THREAD_INVALID;
    pthread_mutex_lock(&thread_lock);
    GuestThread *thread = find_thread(id);
    int status = THREAD_UNKNOWN;
    if (!thread)
        goto done;
    status = THREAD_BUSY;
    if (thread->running || thread->waiters)
        goto done;
    status = THREAD_NO_MEMORY;
    void *copy = length ? malloc(length) : NULL;
    if (length && !copy)
        goto done;
    if (length)
        memcpy(copy, arguments, length);
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) {
        free(copy);
        goto done;
    }
    pthread_t worker;
    thread->arguments = copy;
    thread->argument_size = length;
    thread->process_param = osrt_hle_get_process_param();
    thread->running = 1;
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) ||
        pthread_attr_setstacksize(&attr, thread->stack_size) ||
        pthread_create(&worker, &attr, run_thread, thread)) {
        thread->running = 0;
        thread->arguments = NULL;
        free(copy);
    } else {
        fprintf(stderr, "Vita thread started: %s (%#x)\n", thread->name, id);
        status = 0;
    }
    pthread_attr_destroy(&attr);
done:
    pthread_mutex_unlock(&thread_lock);
    return status;
}

static uint64_t monotonic_us(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        return 0;
    return (uint64_t)time.tv_sec * 1000000u + (unsigned long)time.tv_nsec / 1000u;
}

static int wait_thread(int id, int *result, uint32_t *timeout)
{
    if (id == osrt_thread_id())
        return THREAD_CANNOT_WAIT;
    uint64_t until = timeout ? monotonic_us() + *timeout : 0;
    struct timespec deadline = {(time_t)(until / 1000000u),
                                (long)(until % 1000000u) * 1000L};
    pthread_mutex_lock(&thread_lock);
    GuestThread *thread = find_thread(id);
    int status = THREAD_UNKNOWN;
    if (thread) {
        ++thread->waiters;
        status = 0;
        while (thread->running) {
            int error = timeout ? pthread_cond_timedwait(&thread_finished, &thread_lock, &deadline)
                                : pthread_cond_wait(&thread_finished, &thread_lock);
            if (error && thread->running) {
                status = error == ETIMEDOUT ? THREAD_TIMEOUT : THREAD_CANNOT_WAIT;
                break;
            }
        }
        if (!status && result)
            *result = thread->result;
        --thread->waiters;
    }
    pthread_mutex_unlock(&thread_lock);
    if (timeout && status != THREAD_UNKNOWN) {
        uint64_t now = monotonic_us();
        *timeout = until > now ? (uint32_t)(until - now) : 0;
    }
    return status;
}

static int delete_thread(int id)
{
    pthread_mutex_lock(&thread_lock);
    GuestThread *thread = find_thread(id);
    int status = THREAD_UNKNOWN;
    if (thread) {
        status = THREAD_BUSY;
        if (!thread->running && !thread->waiters) {
            *thread = (GuestThread){0};
            status = 0;
        }
    }
    pthread_mutex_unlock(&thread_lock);
    return status;
}

/* Delay calls, counted for the perf recorder (dcrt_delay_stats in the
 * renderer's perf lines): a game frame limiter that spins on
 * sceKernelDelayThread(0) keeps a whole core busy. */
static uint32_t delay_zero, delay_short, delay_long;

void dcrt_delay_stats(uint32_t *zero, uint32_t *short_us, uint32_t *long_us)
{
    *zero = __atomic_exchange_n(&delay_zero, 0, __ATOMIC_RELAXED);
    *short_us = __atomic_exchange_n(&delay_short, 0, __ATOMIC_RELAXED);
    *long_us = __atomic_exchange_n(&delay_long, 0, __ATOMIC_RELAXED);
}

static int delay_thread(uint32_t delay)
{
    if (!delay)
        __atomic_fetch_add(&delay_zero, 1, __ATOMIC_RELAXED);
    else if (delay < 1000)
        __atomic_fetch_add(&delay_short, 1, __ATOMIC_RELAXED);
    else
        __atomic_fetch_add(&delay_long, 1, __ATOMIC_RELAXED);
    struct timespec remaining = {delay / 1000000u, (long)(delay % 1000000u) * 1000L};
    while (nanosleep(&remaining, &remaining)) {
        if (errno != EINTR)
            return THREAD_INVALID;
    }
    return 0;
}

static LwMutex *find_lw_mutex(const void *work)
{
    if (work) {
        for (size_t i = 0; i < sizeof(lw_mutexes) / sizeof(lw_mutexes[0]); ++i) {
            if (lw_mutexes[i].work == work)
                return &lw_mutexes[i];
        }
    }
    return NULL;
}

static int create_lw_mutex(void *work, const char *name, unsigned attributes,
                           int count, const void *options)
{
    (void)options;
    int recursive = (attributes & 2u) != 0;
    if (!work || !name || count < 0 || (!recursive && count > 1))
        return THREAD_INVALID;
    pthread_once(&thread_once, initialize_threads);
    if (!thread_ready)
        return THREAD_NO_MEMORY;
    int status = THREAD_INVALID;
    pthread_mutex_lock(&thread_lock);
    if (!find_lw_mutex(work)) {
        status = THREAD_NO_MEMORY;
        for (size_t i = 0; i < sizeof(lw_mutexes) / sizeof(lw_mutexes[0]); ++i) {
            if (lw_mutexes[i].work)
                continue;
            memset(work, 0, 0x20); /* Vita SceKernelLwMutexWork size */
            lw_mutexes[i] = (LwMutex){work, next_lw_generation++, pthread_self(),
                                     count, recursive};
            status = 0;
            break;
        }
    }
    pthread_mutex_unlock(&thread_lock);
    return status;
}

static int acquire_lw_mutex(void *work, int count, uint32_t *timeout, int try_only)
{
    if (count <= 0)
        return THREAD_INVALID;
    uint64_t until = timeout ? monotonic_us() + *timeout : 0;
    struct timespec deadline = {(time_t)(until / 1000000u),
                                (long)(until % 1000000u) * 1000L};
    pthread_t self = pthread_self();
    pthread_mutex_lock(&thread_lock);
    LwMutex *mutex = find_lw_mutex(work);
    int status = LW_UNKNOWN;
    if (!mutex)
        goto done;
    status = 0;
    if (!mutex->recursive && count != 1) {
        status = THREAD_INVALID;
        goto done;
    }
    uint64_t generation = mutex->generation;
    while (mutex->work == work && mutex->generation == generation &&
           mutex->count && !pthread_equal(mutex->owner, self)) {
        if (try_only) {
            status = LW_BUSY;
            break;
        }
        int error = timeout ? pthread_cond_timedwait(&thread_finished, &thread_lock, &deadline)
                            : pthread_cond_wait(&thread_finished, &thread_lock);
        if (error && mutex->count) {
            status = error == ETIMEDOUT ? THREAD_TIMEOUT : THREAD_CANNOT_WAIT;
            break;
        }
    }
    if (mutex->work != work || mutex->generation != generation) {
        status = LW_WAIT_DELETED;
    } else if (!status) {
        if (mutex->count && !mutex->recursive) {
            status = LW_RECURSIVE;
        } else if (count > INT_MAX - mutex->count) {
            status = LW_OVERFLOW;
        } else {
            mutex->count += count;
            mutex->owner = self;
        }
    }
done:
    pthread_mutex_unlock(&thread_lock);
    if (timeout && status != LW_UNKNOWN) {
        uint64_t now = monotonic_us();
        *timeout = until > now ? (uint32_t)(until - now) : 0;
    }
    return status;
}

static int lock_lw_mutex(void *work, int count, uint32_t *timeout)
{
    return acquire_lw_mutex(work, count, timeout, 0);
}

static int try_lw_mutex(void *work, int count)
{
    return acquire_lw_mutex(work, count, NULL, 1);
}

static int unlock_lw_mutex(void *work, int count)
{
    if (count <= 0)
        return THREAD_INVALID;
    pthread_mutex_lock(&thread_lock);
    LwMutex *mutex = find_lw_mutex(work);
    int status = LW_UNKNOWN;
    if (mutex) {
        if (!mutex->count || !pthread_equal(mutex->owner, pthread_self())) {
            status = LW_NOT_OWNED;
        } else if (count > mutex->count) {
            status = LW_UNDERFLOW;
        } else {
            mutex->count -= count;
            if (!mutex->count)
                pthread_cond_broadcast(&thread_finished);
            status = 0;
        }
    }
    pthread_mutex_unlock(&thread_lock);
    return status;
}

static int delete_lw_mutex(void *work)
{
    pthread_mutex_lock(&thread_lock);
    LwMutex *mutex = find_lw_mutex(work);
    if (mutex) {
        *mutex = (LwMutex){0};
        pthread_cond_broadcast(&thread_finished);
    }
    pthread_mutex_unlock(&thread_lock);
    return mutex ? 0 : LW_UNKNOWN;
}

int osrt_thread_resolve(uint32_t library, uint32_t nid, uintptr_t *address)
{
    if (library == 0xCAE9ACE6u) {
        switch (nid) {
        case 0xC5C11EE7u: *address = (uintptr_t)create_thread; return 0;
        case 0xF08DE149u: *address = (uintptr_t)start_thread; return 0;
        case 0xC54941EDu: /* Callback dispatch itself is not implemented. */
        case 0xDDB395A9u: *address = (uintptr_t)wait_thread; return 0;
        case 0xDA6EC8EFu: *address = (uintptr_t)create_lw_mutex; return 0;
        case 0x244E76D2u: *address = (uintptr_t)delete_lw_mutex; return 0;
        case 0x3148C6B6u:
        case 0x46E7BE7Bu: *address = (uintptr_t)lock_lw_mutex; return 0;
        case 0x91FA6614u: *address = (uintptr_t)unlock_lw_mutex; return 0;
        case 0xA6A2C915u: *address = (uintptr_t)try_lw_mutex; return 0;
        default: break;
        }
    } else if (library == 0x859A24B1u) {
        switch (nid) {
        case 0x1BBDE3D9u: *address = (uintptr_t)delete_thread; return 0;
        case 0x9C0180E1u:
        case 0x4B675D05u: *address = (uintptr_t)delay_thread; return 0;
        default: break;
        }
    }
    return 1;
}
