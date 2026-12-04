/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "osrt/hle.h"
#include "osrt/module.h"

#ifdef OSRT_DCRT_GXM
#include "dcrt_gxm.h"
#include "video.h"
#endif
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SCE_LIBC_NID 0xBE43BB07u
#define SCE_LIBKERNEL_NID 0xCAE9ACE6u
#define SCE_PROCESSMGR_NID 0x2DD91812u
#define SCE_SYSMEM_NID 0x37FE725Au
#define SCE_THREADMGR_COREDUMP_NID 0x5E8D0E22u
#define SCE_THREADMGR_NID 0x859A24B1u
#define SCE_SYSMODULE_NID 0x03FCF19Du
#define SCE_CTRL_NID 0xD197E3C7u
#define SCE_POWER_NID 0x1082DA7Fu
#define SCE_GXM_NID 0xF76B66BDu
#define SCE_APPUTIL_NID 0x48E01D74u
#define SCE_COMMON_DIALOG_NID 0xE537816Cu
#define SCE_TOUCH_NID 0x3E4F4A81u
#define SCE_RTC_USER_NID 0x6704D3C6u
#define APPUTIL_PARAMETER ((int32_t)0x80100600u)
#define APPUTIL_NOT_INITIALIZED ((int32_t)0x80100601u)
#define APPUTIL_BUSY ((int32_t)0x80100603u)
#define SCE_SYSMODULE_ULT 0x0007u
#define SYSMODULE_INVALID ((int32_t)0x805A1000u)
#define SYSMODULE_UNLOADED ((int32_t)0x805A1001u)
#define SYSMODULE_BUSY ((int32_t)0x805A10ffu)
#define HOST_FUNCTION(fn) ((uintptr_t)(void (*)(void))(fn))

static uintptr_t stack_guard = 0x6f737274u;
static _Thread_local const void *guest_process_param;
static atomic_int ult_loaded;
static atomic_int controller_mode;
static atomic_int apputil_initialized;

static int32_t coredump_register_handler(uintptr_t handler, uint32_t stack_size, void *argument)
{
    (void)handler;
    (void)stack_size;
    (void)argument;
    /* A Vita coredump callback needs a suspended guest and a separate
     * crash stack. Keep OSRT's host fault diagnostics active instead. */
    fprintf(stderr, "Vita coredump handler unavailable; using host fault diagnostics\n");
    return (int32_t)0x800A0000u;
}

static int32_t appmgr_get_state(void *output, uint32_t size, uint32_t version)
{
    (void)version;
    if (!output)
        return (int32_t)0x80802016u;
    if (size != 0x80u)
        return (int32_t)0x80802002u;
    /* Direct launch has no system events, application events, or shell overlay. */
    memset(output, 0, 0x80);
    return 0;
}

static int32_t apputil_init(void *init, void *boot)
{
    if (!init || !boot)
        return APPUTIL_PARAMETER;
    if (atomic_exchange(&apputil_initialized, 1))
        return APPUTIL_BUSY;
    /* A direct launch has no shell-supplied boot data. The caller's
     * zero-initialized structures already represent that case. */
    fprintf(stderr, "AppUtil initialized for direct launch\n");
    return 0;
}

static int32_t apputil_shutdown(void)
{
    return atomic_exchange(&apputil_initialized, 0) ? 0 : APPUTIL_NOT_INITIALIZED;
}

static int32_t apputil_save_slot_get_param(unsigned slot, void *params, void *mount_point)
{
    (void)slot;
    (void)mount_point;
    if (!atomic_load(&apputil_initialized))
        return APPUTIL_NOT_INITIALIZED;
    if (!params)
        return APPUTIL_PARAMETER;
    /* As in dcrt, fill the Vita's system-owned slot status, size and date. */
    uint32_t size_kb;
    uint16_t date[6] = {0};
    if (osrt_io_save_info(&size_kb, date)) {
        memset(params, 0, 0x34c);
        memcpy((uint8_t *)params + 0x308, &size_kb, sizeof(size_kb));
        memcpy((uint8_t *)params + 0x30c, date, sizeof(date));
        fprintf(stderr, "AppUtil save slot %u: found on disk\n", slot);
        return 0;
    }
    return (int32_t)0x80100641u;
}

static int32_t apputil_save_data(const void *slot, const void *files, unsigned count,
                                      const void *mount_point, uint32_t *required_kb)
{
    (void)mount_point;
    if (!atomic_load(&apputil_initialized))
        return APPUTIL_NOT_INITIALIZED;
    if ((!slot && !count) || (count && !files))
        return APPUTIL_PARAMETER;
    if (required_kb)
        *required_kb = 0;
    if ((getenv("OSRT_SAVE_DIR") || getenv("OSRT_SESSION_SAVE")) && count == 1) {
        const uint8_t *file = files;
        uint32_t path, data, size, mode;
        int64_t offset;
        /* Vita's 32-bit SceAppUtilSaveDataFile layout, also used by dcrt. */
        memcpy(&path, file, 4);
        memcpy(&data, file + 4, 4);
        memcpy(&size, file + 8, 4);
        memcpy(&offset, file + 0x10, 8);
        memcpy(&mode, file + 0x18, 4);
        if (mode <= 1) {
            int32_t result = osrt_io_save_startup_file((const char *)(uintptr_t)path,
                                                       (const void *)(uintptr_t)data, size, offset,
                                                       mode == 1);
            fprintf(stderr, "AppUtil save: %u bytes at %lld, mode %u, result=%#x\n",
                    size, (long long)offset, mode, (unsigned)result);
            return result;
        }
        fprintf(stderr, "AppUtil session save: unsupported mode %u, offset %lld\n",
                mode, (long long)offset);
    }
    fprintf(stderr, "AppUtil save: read-only startup runtime (%u files)\n", count);
    return (int32_t)0x8001001Eu; /* SCE_ERROR_ERRNO_EROFS */
}

enum { DIALOG_NONE, DIALOG_RUNNING, DIALOG_FINISHED };
static atomic_int save_dialog_state;

/* Complete each headless step immediately and keep the dialog running until Finish. */
static int32_t save_dialog_init(const void *params)
{
    if (!params)
        return (int32_t)0x80020402u;
    int expected = DIALOG_NONE;
    if (!atomic_compare_exchange_strong(&save_dialog_state, &expected, DIALOG_RUNNING))
        return (int32_t)0x80020401u;
    fprintf(stderr, "Save data dialog opened (headless)\n");
    return 0;
}

static int32_t save_dialog_status(void)
{
    return atomic_load(&save_dialog_state);
}

static int32_t save_dialog_term(void)
{
    int expected = DIALOG_FINISHED;
    if (atomic_compare_exchange_strong(&save_dialog_state, &expected, DIALOG_NONE))
        return 0;
    return expected == DIALOG_NONE ? (int32_t)0x80020411u : (int32_t)0x80020410u;
}

static int32_t save_dialog_complete_step(const void *params)
{
    if (!params)
        return (int32_t)0x80020402u;
    return save_dialog_status() == DIALOG_RUNNING ? 0 : (int32_t)0x80020404u;
}

static int32_t save_dialog_finish(const void *params)
{
    if (!params)
        return (int32_t)0x80020402u;
    int expected = DIALOG_RUNNING;
    if (!atomic_compare_exchange_strong(&save_dialog_state, &expected, DIALOG_FINISHED))
        return (int32_t)0x80020404u;
    fprintf(stderr, "Save data dialog finished\n");
    return 0;
}

static int32_t save_dialog_substatus(void)
{
    return save_dialog_status() == DIALOG_RUNNING ? DIALOG_FINISHED : DIALOG_NONE;
}

static atomic_int trophy_dialog_ready;

/* As in dcrt, acknowledge the setup dialog locally. Trophy services stay offline. */
static int32_t trophy_dialog_init(const void *params)
{
    if (!params)
        return (int32_t)0x80020402u;
    if (atomic_exchange(&trophy_dialog_ready, 1))
        return (int32_t)0x80020401u;
    fprintf(stderr, "Trophy setup dialog completed offline\n");
    return 0;
}

static int32_t trophy_dialog_status(void)
{
    return atomic_load(&trophy_dialog_ready) ? DIALOG_FINISHED : DIALOG_NONE;
}

static int32_t trophy_dialog_result(int32_t *result)
{
    if (!result)
        return (int32_t)0x80020402u;
    if (!atomic_load(&trophy_dialog_ready))
        return (int32_t)0x80020411u;
    *result = 0; /* Dialog completed. */
    return 0;
}

static int32_t trophy_dialog_term(void)
{
    return atomic_exchange(&trophy_dialog_ready, 0) ? 0 : (int32_t)0x80020411u;
}

static int32_t apputil_system_param_int(uint32_t id, int32_t *value)
{
    if (!value)
        return APPUTIL_PARAMETER;
    if (!atomic_load(&apputil_initialized))
        return APPUTIL_NOT_INITIALIZED;
    /* Fixed settings for the US retail boot path. */
    switch (id) {
    case 1: *value = 1; return 0; /* US English */
    case 2: *value = 1; return 0; /* Cross confirms */
    case 4: *value = 2; return 0; /* Month/day/year */
    case 5: *value = 0; return 0; /* 12-hour clock */
    case 6: *value = 0; return 0; /* UTC */
    case 7: *value = 0; return 0; /* Daylight saving off */
    default: return APPUTIL_PARAMETER;
    }
}

static int32_t power_set_configuration_mode(int mode)
{
    /* Vita power configuration has no equivalent in the dArkOS runtime. */
    (void)mode;
    return 0;
}

static int32_t ctrl_set_sampling_mode(int mode)
{
    if (mode < 0 || mode > 2)
        return (int32_t)0x80340001u;
    return atomic_exchange(&controller_mode, mode);
}

static int32_t sysmodule_load(uint16_t id)
{
    if (id == SCE_SYSMODULE_ULT) {
        atomic_store(&ult_loaded, 1);
        return 0;
    }
    fprintf(stderr, "system module %#x has no runtime provider\n", (unsigned)id);
    return id ? SYSMODULE_UNLOADED : SYSMODULE_INVALID;
}

static int32_t sysmodule_is_loaded(uint16_t id)
{
    if (!id)
        return SYSMODULE_INVALID;
    return id == SCE_SYSMODULE_ULT && atomic_load(&ult_loaded) ?
           0 : SYSMODULE_UNLOADED;
}

static int32_t sysmodule_unload(uint16_t id)
{
    int32_t status = sysmodule_is_loaded(id);
    if (status)
        return status;
    if (osrt_ult_has_threads())
        return SYSMODULE_BUSY;
    atomic_store(&ult_loaded, 0);
    return 0;
}

void osrt_hle_set_process_param(const void *parameter)
{
    guest_process_param = parameter;
}

const void *osrt_hle_get_process_param(void)
{
    return guest_process_param;
}

static const void *kernel_get_process_param(const void *args)
{
    (void)args;
    return guest_process_param;
}

static int kernel_get_stdin(void) { return STDIN_FILENO; }
static int kernel_get_stdout(void) { return STDOUT_FILENO; }
static int kernel_get_stderr(void) { return STDERR_FILENO; }

typedef struct {
    uint32_t size, attributes, alignment;
} MemBlockOptions;

typedef struct {
    void *mapping;
    size_t mapping_size;
    void *base;
    uint32_t size;
    int id;
} MemBlock;

static MemBlock memory_blocks[128];
static pthread_mutex_t memory_lock = PTHREAD_MUTEX_INITIALIZER;
static int next_block_id = 1;

static int kernel_alloc_memblock(const char *name, uint32_t type, uint32_t size,
                                 const MemBlockOptions *options)
{
    (void)name;
    /* GXM uses host memory for both main RAM and Vita graphics allocations. */
    if (!size || (type != 0x0C20D060u && type != 0x0C50D060u &&
                  type != 0x0C208060u && type != 0x09408060u))
        return -1;
    uint32_t alignment = type == 0x09408060u ? 0x40000u : 1u;
    if (options) {
        if (options->size != 0x40 || (options->attributes & ~0x00402004u))
            return -1;
        if (options->attributes & 4u) {
            uint32_t requested = options->alignment;
            if (!requested || (requested & (requested - 1u)))
                return -1;
            if (requested > alignment)
                alignment = requested;
        }
    }
    if (!alignment || (alignment & (alignment - 1u)) ||
        size > SIZE_MAX - (alignment - 1u))
        return -1;
    size_t length = (size_t)size + (alignment - 1u);
    void *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED)
        return -1;
    uintptr_t mask = alignment - 1u;
    void *base = (void *)(((uintptr_t)mapping + mask) & ~mask);
    int id = -1;
    pthread_mutex_lock(&memory_lock);
    for (size_t i = 0; i < sizeof(memory_blocks) / sizeof(memory_blocks[0]); i++) {
        if (!memory_blocks[i].id && next_block_id < INT_MAX) {
            id = next_block_id++;
            memory_blocks[i] = (MemBlock){mapping, length, base, size, id};
            break;
        }
    }
    pthread_mutex_unlock(&memory_lock);
    if (id < 0)
        munmap(mapping, length);
    return id;
}

static int kernel_access_memblock(int id, void **base)
{
    if (id <= 0)
        return -1;
    int result = -1;
    pthread_mutex_lock(&memory_lock);
    for (size_t i = 0; i < sizeof(memory_blocks) / sizeof(memory_blocks[0]); i++) {
        MemBlock *block = &memory_blocks[i];
        if (block->id != id)
            continue;
        if (base) {
            *base = block->base;
            result = 0;
        } else if (!munmap(block->mapping, block->mapping_size)) {
            *block = (MemBlock){0};
            result = 0;
        }
        break;
    }
    pthread_mutex_unlock(&memory_lock);
    return result;
}

static int kernel_get_memblock_base(int id, void **base)
{
    return base ? kernel_access_memblock(id, base) : -1;
}

static int kernel_free_memblock(int id)
{
    return kernel_access_memblock(id, NULL);
}

int osrt_hle_find_memblock(const void *address, uint32_t size)
{
    int result = -1;
    uintptr_t query = (uintptr_t)address;
    pthread_mutex_lock(&memory_lock);
    for (size_t i = 0; i < sizeof(memory_blocks) / sizeof(memory_blocks[0]); i++) {
        const MemBlock *block = &memory_blocks[i];
        uintptr_t base = (uintptr_t)block->base;
        if (block->id && query >= base && query - base < block->size &&
            size <= block->size - (query - base)) {
            result = block->id;
            break;
        }
    }
    pthread_mutex_unlock(&memory_lock);
    return result;
}

typedef struct {
    int id;
    int count;
    int recursive;
    pthread_t owner;
} StartupMutex;

static StartupMutex startup_mutexes[128];
static unsigned startup_mutex_serial = 1;
static pthread_mutex_t startup_mutex_lock = PTHREAD_MUTEX_INITIALIZER;

static int kernel_create_mutex(const char *name, uint32_t attr, int count,
                               const void *options)
{
    (void)options;
    if (!name || count < 0 || (attr & ~2u) || (count > 1 && !(attr & 2u)))
        return -1;
    int id = -1;
    pthread_mutex_lock(&startup_mutex_lock);
    for (size_t i = 0; i < sizeof(startup_mutexes) / sizeof(startup_mutexes[0]); i++) {
        if (startup_mutexes[i].id || startup_mutex_serial == INT_MAX)
            continue;
        id = (int)startup_mutex_serial++;
        startup_mutexes[i] = (StartupMutex){id, count, (attr & 2u) != 0,
                                             pthread_self()};
        break;
    }
    pthread_mutex_unlock(&startup_mutex_lock);
    return id;
}

/* Startup runs on one guest thread. A contended lock returns an error until
 * the runtime can schedule the waiting guest thread. */
static int update_mutex(int id, int delta)
{
    if (id <= 0)
        return -1;
    int status = -1;
    pthread_t self = pthread_self();
    pthread_mutex_lock(&startup_mutex_lock);
    for (size_t i = 0; i < sizeof(startup_mutexes) / sizeof(startup_mutexes[0]); i++) {
        StartupMutex *mutex = &startup_mutexes[i];
        if (mutex->id != id)
            continue;
        if (!delta && !mutex->count) {
            *mutex = (StartupMutex){0};
            status = 0;
        } else if (delta > 0 && delta <= INT_MAX - mutex->count &&
                   (mutex->recursive || delta == 1) &&
                   (!mutex->count || (mutex->recursive &&
                                      pthread_equal(mutex->owner, self)))) {
            mutex->count += delta;
            mutex->owner = self;
            status = 0;
        } else if (delta < 0 && -delta <= mutex->count &&
                   pthread_equal(mutex->owner, self)) {
            mutex->count += delta;
            status = 0;
        }
        break;
    }
    pthread_mutex_unlock(&startup_mutex_lock);
    return status;
}

static int kernel_lock_mutex(int id, int count, uint32_t *timeout)
{
    (void)timeout;
    return count > 0 ? update_mutex(id, count) : -1;
}

static int kernel_unlock_mutex(int id, int count)
{
    return count > 0 ? update_mutex(id, -count) : -1;
}

static int kernel_delete_mutex(int id)
{
    return update_mutex(id, 0);
}

static uint64_t kernel_get_process_time_wide(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return 0;
    return (uint64_t)value.tv_sec * 1000000u + (uint64_t)value.tv_nsec / 1000u;
}

static int32_t kernel_power_tick(int type)
{
    (void)type;
    /* Match dcrt's acknowledgement. The firmware owns the host idle timers. */
    return 0;
}

static void sleep_until_us(uint64_t microseconds)
{
    struct timespec target = {(time_t)(microseconds / 1000000u),
                              (long)(microseconds % 1000000u) * 1000L};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, NULL) == EINTR)
        ;
}

static int32_t rtc_get_current_tick(uint64_t *tick)
{
    struct timespec now;
    if (!tick || clock_gettime(CLOCK_REALTIME, &now))
        return (int32_t)0x80251001u;
    /* Vita measures microseconds since Gregorian year 1. */
    *tick = ((uint64_t)now.tv_sec + UINT64_C(62135596800)) * 1000000u +
            (uint64_t)now.tv_nsec / 1000u;
    return 0;
}

typedef struct {
    uint16_t year, month, day, hour, minute, second;
    uint32_t microsecond;
} RtcDateTime;

_Static_assert(sizeof(RtcDateTime) == 0x10, "Vita date-time ABI");

/* Adapted from reference-dcrt/src/hle_misc.c (GPL-3.0-or-later). */
static int32_t rtc_get_current_local_time(RtcDateTime *out)
{
    struct timespec now;
    struct tm local;
    if (!out)
        return (int32_t)0x80251001u;
    if (clock_gettime(CLOCK_REALTIME, &now) || !localtime_r(&now.tv_sec, &local))
        return (int32_t)0x80251000u;

    *out = (RtcDateTime){
        .year = (uint16_t)(local.tm_year + 1900),
        .month = (uint16_t)(local.tm_mon + 1),
        .day = (uint16_t)local.tm_mday,
        .hour = (uint16_t)local.tm_hour,
        .minute = (uint16_t)local.tm_min,
        .second = (uint16_t)local.tm_sec,
        .microsecond = (uint32_t)(now.tv_nsec / 1000),
    };
    return 0;
}

static int32_t common_dialog_update(const void *params)
{
    /* No system dialog is currently managed by the runtime. */
    return params ? (int32_t)0x80020404u : (int32_t)0x80020402u;
}

/* Keep the guest audio worker paced during boot until PCM output is wired. */
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    unsigned rate, frames;
    int volume[2];
} audio_ports[8];

static int32_t audio_route_available(int type)
{
    return type >= 0 && type <= 2 ? 1 : (int32_t)0x8026000Au;
}

static int32_t audio_open(int type, int frames, int rate, int mode)
{
    if (type < 0 || type > 2)
        return (int32_t)0x8026000Au;
    if (frames < 64 || frames > 65472 || frames % 64)
        return (int32_t)0x80260006u;
    if (mode != 0 && mode != 1)
        return (int32_t)0x80260007u;
    switch (rate) {
    case 48000: break;
    case 8000: case 11025: case 12000: case 16000:
    case 22050: case 24000: case 32000: case 44100:
        if (type != 0)
            break;
        /* fall through */
    default: return (int32_t)0x80260008u;
    }
    pthread_mutex_lock(&audio_lock);
    int32_t port = (int32_t)0x80260005u;
    for (size_t i = 0; i < sizeof(audio_ports) / sizeof(audio_ports[0]); ++i) {
        if (audio_ports[i].rate)
            continue;
        audio_ports[i].rate = (unsigned)rate;
        audio_ports[i].frames = (unsigned)frames;
        audio_ports[i].volume[0] = audio_ports[i].volume[1] = 32768;
        port = (int32_t)i;
        break;
    }
    pthread_mutex_unlock(&audio_lock);
    return port;
}

static int audio_valid_port(int port)
{
    return port >= 0 && (size_t)port < sizeof(audio_ports) / sizeof(audio_ports[0]) &&
           audio_ports[port].rate;
}

static int32_t audio_release(int port)
{
    pthread_mutex_lock(&audio_lock);
    int valid = audio_valid_port(port);
    if (valid)
        audio_ports[port].rate = 0;
    pthread_mutex_unlock(&audio_lock);
    return valid ? 0 : (int32_t)0x80260003u;
}

static int32_t audio_output(int port, const void *pcm)
{
    pthread_mutex_lock(&audio_lock);
    int valid = audio_valid_port(port);
    uint64_t duration = valid && pcm ?
        (uint64_t)audio_ports[port].frames * 1000000u / audio_ports[port].rate : 0;
    pthread_mutex_unlock(&audio_lock);
    if (duration)
        sleep_until_us(kernel_get_process_time_wide() + duration);
    return valid ? 0 : (int32_t)0x80260003u;
}

static int32_t audio_volume(int port, unsigned channels, const int *volume)
{
    if (!volume)
        return (int32_t)0x80260004u;
    if (!channels || channels & ~3u)
        return (int32_t)0x80260007u;
    pthread_mutex_lock(&audio_lock);
    int valid = audio_valid_port(port);
    if (valid) {
        unsigned index = 0;
        for (unsigned channel = 0; channel < 2; ++channel) {
            if (channels & (1u << channel))
                audio_ports[port].volume[channel] = volume[index++];
        }
    }
    pthread_mutex_unlock(&audio_lock);
    return valid ? 0 : (int32_t)0x80260003u;
}

static int display_wait_vblank(void)
{
    uint64_t now = kernel_get_process_time_wide();
#ifdef OSRT_DCRT_GXM
    /* Adapted from reference-dcrt/src/hle_misc.c (GPL-3.0-or-later).
     * SDL already syncs the swap. Pace early callers at 60 Hz without
     * making a late frame wait for a second, unrelated boundary. */
    static _Thread_local int use_relative_wait = -1;
    static _Thread_local uint64_t last_wait;
    if (use_relative_wait < 0) {
        const char *grid = getenv("DCRT_VBLANK_GRID");
        use_relative_wait = osrt_dcrt_gxm_selected() && (!grid || grid[0] != '1');
    }
    if (use_relative_wait) {
        uint64_t next = last_wait + 16667u;
        if (now + 1000u >= next) {
            last_wait = now;
        } else {
            sleep_until_us(next);
            last_wait = next;
        }
        return 0;
    }
#endif
    uint64_t next_tick = now * 60 / 1000000u + 1;
    sleep_until_us((next_tick * 1000000u + 59) / 60);
    return 0;
}

typedef struct {
    uint64_t timestamp;
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, reserved[16];
} CtrlSample;

_Static_assert(sizeof(CtrlSample) == 0x20, "Vita controller sample ABI");

/* Vita input is sampled at 60 Hz and buffered: a read returns at once when a
 * sample arrived since the reader's last one, and waits only when none did.
 * Samples sit on one absolute 60 Hz grid shared by all readers, and up to
 * OSRT_INPUT_BACKLOG (default 4) unread ones are kept, so a frame that ran
 * long, and a game that catches up with several logic steps that each read
 * input, does not wait a further 16.7 ms per read. Odin Sphere reads the
 * controller several times per frame, so the old pacing (one sample 16.7 ms
 * after the last read) held it near 20 fps. OSRT_INPUT_BACKLOG=0 restores it. */
#define INPUT_PERIOD_US 16667u
static int input_backlog(void)
{
    static int value = -1;
    if (value < 0) {
        const char *e = getenv("OSRT_INPUT_BACKLOG");
        value = e ? atoi(e) : 4;
        if (value < 0)
            value = 0;
    }
    return value;
}

/* Returns the time to wait until (0: none) and advances *consumed. */
static uint64_t input_sample_slot(uint64_t *consumed, uint64_t now)
{
    uint64_t index = now / INPUT_PERIOD_US;
    uint64_t backlog = (uint64_t)input_backlog();
    if (!*consumed || *consumed + backlog < index)
        *consumed = index - (backlog ? 1 : 0);
    if (*consumed < index) {
        ++*consumed;
        return 0;
    }
    *consumed = index + 1;
    return (index + 1) * INPUT_PERIOD_US;
}

static int ctrl_read_positive(int port, CtrlSample *output, int count)
{
    if (port != 0 || !output || count < 1 || count > 64)
        return (int32_t)0x80340001u;
    /* ReadBuffer waits for a fresh sample, unlike PeekBuffer. */
    static _Thread_local uint64_t next_sample, consumed;
    uint64_t now = kernel_get_process_time_wide();
    if (input_backlog()) {
        uint64_t until = now ? input_sample_slot(&consumed, now) : 0;
        if (until) {
            sleep_until_us(until);
            now = kernel_get_process_time_wide();
        }
    } else {
        if (now && now < next_sample) {
            sleep_until_us(next_sample);
            now = kernel_get_process_time_wide();
        }
        next_sample = now + 16667u;
    }
    output[0] = (CtrlSample){.timestamp = now, .lx = 128, .ly = 128, .rx = 128, .ry = 128};
#ifdef OSRT_DCRT_GXM
    if (osrt_dcrt_gxm_selected()) {
        VideoPad pad;
        video_read_pad(&pad);
        output[0].buttons = pad.buttons;
        output[0].lx = pad.lx;
        output[0].ly = pad.ly;
        output[0].rx = pad.rx;
        output[0].ry = pad.ry;
    }
#endif
    return 1;
}

typedef struct {
    uint64_t timestamp;
    uint32_t status, contacts;
    uint8_t reports[8][16];
} TouchSample;

_Static_assert(sizeof(TouchSample) == 0x90, "Vita touch sample ABI");
static atomic_uint touch_sampling[2];

static int32_t touch_set_sampling(uint32_t port, uint32_t state)
{
    if (port >= 2 || state > 1)
        return (int32_t)0x80350001u;
    atomic_store(&touch_sampling[port], state);
    return 0;
}

static int32_t touch_get_sampling(uint32_t port, uint32_t *state)
{
    if (port >= 2 || !state)
        return (int32_t)0x80350001u;
    *state = atomic_load(&touch_sampling[port]);
    return 0;
}

static int32_t touch_peek(uint32_t port, TouchSample *output, uint32_t count)
{
    if (port >= 2 || !output || !count)
        return (int32_t)0x80350001u;
    if (!atomic_load(&touch_sampling[port]))
        return 0;
    /* R36S has no touch panels. A fresh sample carries no contacts. */
    *output = (TouchSample){.timestamp = kernel_get_process_time_wide()};
    return 1;
}

static pthread_mutex_t touch_read_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t touch_next_sample[2];

static int32_t touch_read(uint32_t port, TouchSample *output, uint32_t count)
{
    if (port >= 2 || !output || !count)
        return (int32_t)0x80350001u;

    /* One neutral report per sample of the Vita panel's 60 Hz cadence. */
    static uint64_t touch_consumed[2];
    pthread_mutex_lock(&touch_read_lock);
    uint64_t now = kernel_get_process_time_wide();
    uint64_t sample_at;
    if (input_backlog()) {
        sample_at = input_sample_slot(&touch_consumed[port], now);
    } else {
        sample_at = touch_next_sample[port] > now ? touch_next_sample[port] : now;
        touch_next_sample[port] = sample_at + 16667u;
    }
    pthread_mutex_unlock(&touch_read_lock);

    if (sample_at > now)
        sleep_until_us(sample_at);
    *output = (TouchSample){.timestamp = kernel_get_process_time_wide()};
    return 1;
}

static int32_t touch_force(uint32_t port)
{
    return port < 2 ? 0 : (int32_t)0x80350001u;
}

typedef struct {
    int16_t active_left, active_top, active_right, active_bottom;
    int16_t display_left, display_top, display_right, display_bottom;
    uint8_t min_force, max_force;
    uint8_t reserved[30];
} TouchPanelInfo;

_Static_assert(sizeof(TouchPanelInfo) == 0x30, "Vita touch panel info ABI");

static int32_t touch_get_panel_info(uint32_t port, TouchPanelInfo *info)
{
    if (port >= 2 || !info)
        return (int32_t)0x80350001u;

    /* Use Vita touch coordinates even though the R36S has no touch input. */
    *info = (TouchPanelInfo){
        .active_top = port == 0 ? 0 : 108,
        .active_right = 1919,
        .active_bottom = port == 0 ? 1087 : 889,
        .display_right = 1919,
        .display_bottom = 1087,
        .min_force = 1,
        .max_force = 128,
    };
    return 0;
}

#define EVENT_UNKNOWN_ID ((int32_t)0x80028001u)
#define EVENT_WAIT_TIMEOUT ((int32_t)0x80028005u)
#define EVENT_WAIT_DELETE ((int32_t)0x80028006u)
#define EVENT_CONDITION ((int32_t)0x80028202u)
#define EVENT_INVALID ((int32_t)0x80020005u)
#define EVENT_NO_MEMORY ((int32_t)0x80020004u)

typedef struct {
    int id;
    uint32_t bits;
} KernelEventFlag;

static pthread_mutex_t event_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t event_once = PTHREAD_ONCE_INIT;
static pthread_cond_t event_changed;
static int event_ready;
static KernelEventFlag event_flags[128];
static int next_event_id = 0x10000;
enum { EVENT_OR = 1, EVENT_CLEAR_ALL = 2, EVENT_CLEAR_PATTERN = 4 };

static void initialize_events(void)
{
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes))
        return;
    if (!pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC))
        event_ready = pthread_cond_init(&event_changed, &attributes) == 0;
    pthread_condattr_destroy(&attributes);
}

static KernelEventFlag *find_event(int id)
{
    if (id > 0) {
        for (size_t i = 0; i < sizeof(event_flags) / sizeof(event_flags[0]); ++i) {
            if (event_flags[i].id == id)
                return &event_flags[i];
        }
    }
    return NULL;
}

static int kernel_create_event_flag(const char *name, unsigned attr, uint32_t bits,
                                    const void *options)
{
    (void)attr;
    (void)options;
    if (!name)
        return EVENT_INVALID;
    pthread_once(&event_once, initialize_events);
    if (!event_ready)
        return EVENT_NO_MEMORY;
    int id = EVENT_NO_MEMORY;
    pthread_mutex_lock(&event_lock);
    for (size_t i = 0; i < sizeof(event_flags) / sizeof(event_flags[0]); ++i) {
        if (!event_flags[i].id && next_event_id < INT_MAX) {
            id = next_event_id++;
            event_flags[i] = (KernelEventFlag){id, bits};
            break;
        }
    }
    pthread_mutex_unlock(&event_lock);
    return id;
}

static int update_event(int id, uint32_t bits, int set, int remove)
{
    pthread_mutex_lock(&event_lock);
    KernelEventFlag *event = find_event(id);
    if (event) {
        if (remove)
            event->id = 0;
        else if (set)
            event->bits |= bits;
        else
            event->bits &= bits;
        if (remove || set)
            pthread_cond_broadcast(&event_changed);
    }
    pthread_mutex_unlock(&event_lock);
    return event ? 0 : EVENT_UNKNOWN_ID;
}

static int kernel_set_event_flag(int id, uint32_t bits)
{
    return update_event(id, bits, 1, 0);
}

static int kernel_clear_event_flag(int id, uint32_t bits)
{
    return update_event(id, bits, 0, 0);
}

static int kernel_delete_event_flag(int id)
{
    return update_event(id, 0, 0, 1);
}

static int wait_event(int id, uint32_t bits, unsigned mode, uint32_t *observed,
                      uint32_t *timeout, int poll)
{
    if (!bits || (mode & ~7u) || (mode & 6u) == 6u)
        return EVENT_INVALID;
    uint64_t deadline_us = timeout ? kernel_get_process_time_wide() + *timeout : 0;
    struct timespec deadline = {(time_t)(deadline_us / 1000000u),
                                (long)(deadline_us % 1000000u) * 1000L};
    int status = EVENT_UNKNOWN_ID;
    pthread_mutex_lock(&event_lock);
    KernelEventFlag *event = find_event(id);
    if (event) {
        status = 0;
        while (event->id == id) {
            uint32_t matching = event->bits & bits;
            if ((mode & EVENT_OR) ? matching != 0 : matching == bits)
                break;
            if (poll) {
                status = EVENT_CONDITION;
                break;
            }
            int wait_result = timeout ?
                pthread_cond_timedwait(&event_changed, &event_lock, &deadline) :
                pthread_cond_wait(&event_changed, &event_lock);
            if (wait_result) {
                status = wait_result == ETIMEDOUT ? EVENT_WAIT_TIMEOUT : EVENT_INVALID;
                break;
            }
        }
        if (event->id != id) {
            status = EVENT_WAIT_DELETE;
        } else {
            if (observed)
                *observed = event->bits;
            if (!status && (mode & EVENT_CLEAR_ALL))
                event->bits = 0;
            else if (!status && (mode & EVENT_CLEAR_PATTERN))
                event->bits &= ~bits;
        }
    }
    pthread_mutex_unlock(&event_lock);
    if (timeout) {
        uint64_t now = kernel_get_process_time_wide();
        *timeout = now < deadline_us ? (uint32_t)(deadline_us - now) : 0;
    }
    return status;
}

static int kernel_poll_event_flag(int id, uint32_t bits, unsigned mode, uint32_t *observed)
{
    return wait_event(id, bits, mode, observed, NULL, 1);
}

static int kernel_wait_event_flag(int id, uint32_t bits, unsigned mode,
                                  uint32_t *observed, uint32_t *timeout)
{
    return wait_event(id, bits, mode, observed, timeout, 0);
}

/* EABI division-error callbacks return their input under the standard
 * helper ABI. This preserves the caller's defined fallback result. */
static int aeabi_idiv0(int value)
{
    return value;
}

static long long aeabi_ldiv0(long long value)
{
    return value;
}

static int kernel_noop(void)
{
    return 0;
}

static int kernel_create_lw_cond(void *work)
{
    if (work)
        memset(work, 0, 0x10);
    return 0;
}

static void *kernel_get_tls_addr(void)
{
    static _Thread_local unsigned char tls_area[4096];
    return tls_area;
}

static pthread_once_t libc_case_once = PTHREAD_ONCE_INIT;
static int16_t upper_case[257], lower_case[257];
/* Dinkumware imports the address of each table pointer and can index EOF. */
static const int16_t *upper_case_table = upper_case + 1;
static const int16_t *lower_case_table = lower_case + 1;

static void initialize_libc_case_tables(void)
{
    upper_case[0] = lower_case[0] = -1;
    for (unsigned i = 0; i <= 255; ++i) {
        upper_case[i + 1] = (int16_t)(i >= 'a' && i <= 'z' ? i - ('a' - 'A') : i);
        lower_case[i + 1] = (int16_t)(i >= 'A' && i <= 'Z' ? i + ('a' - 'A') : i);
    }
}

static int resolve_libc_variable(uint32_t nid, uintptr_t *address)
{
    switch (nid) {
    case 0x36878958u: *address = (uintptr_t)&upper_case_table; break;
    case 0xD662E07Cu: *address = (uintptr_t)&lower_case_table; break;
    default: return 1;
    }
    pthread_once(&libc_case_once, initialize_libc_case_tables);
    return 0;
}

static int resolve_libc(uint32_t import_nid, uintptr_t *address)
{
    switch (import_nid) {
    case 0x6DC1F0D8u: *address = HOST_FUNCTION(memset); return 0;
    case 0x7205BFDBu: *address = HOST_FUNCTION(memcpy); return 0;
    case 0x7747F6D7u: *address = HOST_FUNCTION(memcmp); return 0;
    case 0xAF5C218Du: *address = HOST_FUNCTION(memmove); return 0;
    case 0x8AECC873u: *address = HOST_FUNCTION(strlen); return 0;
    case 0x1B58FA3Bu: *address = HOST_FUNCTION(strcmp); return 0;
    case 0x85B924B7u: *address = HOST_FUNCTION(strcpy); return 0;
    case 0x9F87712Du: *address = HOST_FUNCTION(strncpy); return 0;
    case 0xB9336E16u: *address = HOST_FUNCTION(strchr); return 0;
    case 0xCEFDD143u: *address = HOST_FUNCTION(strrchr); return 0;
    case 0x0D5200CBu: *address = HOST_FUNCTION(strstr); return 0;
    case 0x184C4B07u: *address = HOST_FUNCTION(strcasecmp); return 0;
    case 0xAF1CA2F1u: *address = HOST_FUNCTION(strncasecmp); return 0;
    case 0x7449B359u: *address = HOST_FUNCTION(sprintf); return 0;
    case 0xA1BFF606u: *address = HOST_FUNCTION(snprintf); return 0;
    case 0xFE83F2E4u: *address = HOST_FUNCTION(vsnprintf); return 0;
    case 0xEC585241u: *address = HOST_FUNCTION(sscanf); return 0;
    case 0xA7CBE4A6u: *address = HOST_FUNCTION(qsort); return 0;
    case 0xD1BC28E7u: *address = HOST_FUNCTION(bsearch); return 0;
    case 0xC0883865u: *address = HOST_FUNCTION(rand); return 0;
    default: return 1;
    }
}

static int resolve_kernel(uint32_t import_nid, int is_variable,
                          uintptr_t *address)
{
    if (is_variable) {
        if (import_nid == 0x93B8AA67u) {
            *address = (uintptr_t)&stack_guard;
            return 0;
        }
        return 1;
    }
    switch (import_nid) {
    case 0x0FB972F9u: *address = HOST_FUNCTION(osrt_thread_id); return 0;
    case 0x1D8D7945u: *address = HOST_FUNCTION(kernel_lock_mutex); return 0;
    case 0x1FBB0FE1u: *address = HOST_FUNCTION(kernel_poll_event_flag); return 0;
    case 0x8516D040u: *address = HOST_FUNCTION(kernel_create_event_flag); return 0;
    case 0xE737B1DFu: *address = HOST_FUNCTION(kernel_wait_event_flag); return 0;
    case 0x15E2A45Du: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0x37691BF8u: *address = HOST_FUNCTION(abort); return 0;
    case 0x4373B548u: *address = HOST_FUNCTION(aeabi_idiv0); return 0;
    case 0x3AC63B9Au: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0x48C7EAE6u:
        *address = HOST_FUNCTION(kernel_create_lw_cond); return 0;
    case 0x632980D7u: *address = HOST_FUNCTION(memset); return 0;
    case 0x6D8C0F13u: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0x721F6CB3u: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0x8CBA03D5u: *address = HOST_FUNCTION(snprintf); return 0;
    case 0xB110C123u:
        *address = HOST_FUNCTION(kernel_get_process_time_wide); return 0;
    case 0xB295EB61u: *address = HOST_FUNCTION(kernel_get_tls_addr); return 0;
    case 0xC458D60Au: *address = HOST_FUNCTION(strncpy); return 0;
    case 0xE1878282u: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0xE5241A0Cu: *address = HOST_FUNCTION(kernel_noop); return 0;
    case 0xED53334Au: *address = HOST_FUNCTION(kernel_create_mutex); return 0;
    case 0xFA26BC62u: *address = HOST_FUNCTION(printf); return 0;
    case 0xFB235848u: *address = HOST_FUNCTION(aeabi_ldiv0); return 0;
    default: return 1;
    }
}

int osrt_hle_resolve_core(uint32_t library_nid, uint32_t import_nid,
                          int is_variable, uintptr_t *address,
                          void *userdata)
{
    (void)userdata;
    if (!address)
        return -1;
    if (!is_variable && library_nid == SCE_TOUCH_NID) {
        switch (import_nid) {
        case 0x1B9C5D14u: *address = HOST_FUNCTION(touch_set_sampling); return 0;
        case 0x26531526u: *address = HOST_FUNCTION(touch_get_sampling); return 0;
        case 0x10A2CA25u: *address = HOST_FUNCTION(touch_get_panel_info); return 0;
        case 0x169A1D58u: *address = HOST_FUNCTION(touch_read); return 0;
        case 0xFF082DF0u: *address = HOST_FUNCTION(touch_peek); return 0;
        case 0xB18370C2u:
        case 0x41194411u: *address = HOST_FUNCTION(touch_force); return 0;
        }
    }
    if (!is_variable && osrt_thread_resolve(library_nid, import_nid, address) == 0)
        return 0;
    if (!is_variable && osrt_io_resolve(library_nid, import_nid, address) == 0)
        return 0;
#ifdef OSRT_DCRT_GXM
    /* Resolve both libraries together so opaque NGS handles and audio ports
     * never cross between the dcrt implementation and the startup stubs. */
    if (!is_variable && (library_nid == 0xB01598D9u || library_nid == 0x438BB957u) &&
        osrt_dcrt_audio_selected())
        return osrt_dcrt_audio_resolve(library_nid, import_nid, address);
#endif
    if (library_nid == 0xB01598D9u && !is_variable)
        return osrt_ngs_resolve(import_nid, address);
    if (!is_variable && library_nid == SCE_RTC_USER_NID) {
        switch (import_nid) {
        case 0x23F79274u: *address = HOST_FUNCTION(rtc_get_current_tick); return 0;
        case 0x0572EDDCu: *address = HOST_FUNCTION(rtc_get_current_local_time); return 0;
        }
    }
    if (!is_variable && library_nid == 0xE537816Cu && import_nid == 0x90530F2Fu) {
        *address = HOST_FUNCTION(common_dialog_update);
        return 0;
    }
    if (!is_variable && library_nid == 0x438BB957u) {
        switch (import_nid) {
        case 0x5BC341E4u: *address = HOST_FUNCTION(audio_open); return 0;
        case 0x69E2E6B5u: *address = HOST_FUNCTION(audio_release); return 0;
        case 0x02DB3F5Fu: *address = HOST_FUNCTION(audio_output); return 0;
        case 0x64167F11u: *address = HOST_FUNCTION(audio_volume); return 0;
        case 0x12FB1767u: *address = HOST_FUNCTION(audio_route_available); return 0;
        default: return 1;
        }
    }
    if (library_nid == 0xA143A77Fu && import_nid == 0x031DC61Eu && !is_variable) {
        *address = HOST_FUNCTION(coredump_register_handler);
        return 0;
    }
    if (library_nid == 0xA6605D6Fu && import_nid == 0x5E86319Au && !is_variable) {
        *address = HOST_FUNCTION(appmgr_get_state);
        return 0;
    }
    if (library_nid == 0x5ED8F994u && !is_variable &&
        (import_nid == 0x5795E898u || import_nid == 0x78B41B92u)) {
        *address = HOST_FUNCTION(display_wait_vblank);
        return 0;
    }
    if (!is_variable && library_nid == 0x4FAACD11u && import_nid == 0x7A410B64u) {
#ifdef OSRT_DCRT_GXM
        if (osrt_dcrt_gxm_selected()) {
            *address = HOST_FUNCTION(osrt_dcrt_set_frame);
            return 0;
        }
#endif
        *address = HOST_FUNCTION(osrt_display_set_frame);
        return 0;
    }
    if (library_nid == OSRT_SCE_ULT_NID && !is_variable)
        return osrt_ult_resolve(import_nid, address);
    if (library_nid == SCE_GXM_NID && !is_variable) {
#ifdef OSRT_DCRT_GXM
        if (osrt_dcrt_gxm_selected())
            return osrt_dcrt_gxm_resolve(import_nid, address);
#endif
        return osrt_gxm_resolve(import_nid, address);
    }
    if (library_nid == SCE_COMMON_DIALOG_NID && !is_variable) {
        switch (import_nid) {
        case 0x9E2C02C9u: *address = HOST_FUNCTION(trophy_dialog_init); return 0;
        case 0xC3A59547u: *address = HOST_FUNCTION(trophy_dialog_status); return 0;
        case 0xE37069D5u: *address = HOST_FUNCTION(trophy_dialog_result); return 0;
        case 0xA81082DDu: *address = HOST_FUNCTION(trophy_dialog_term); return 0;
        case 0xBF5248FAu: *address = HOST_FUNCTION(save_dialog_init); return 0;
        case 0x6E258046u: *address = HOST_FUNCTION(save_dialog_status); return 0;
        case 0xBA0542CAu: *address = HOST_FUNCTION(save_dialog_substatus); return 0;
        case 0x19192C8Bu: *address = HOST_FUNCTION(save_dialog_complete_step); return 0;
        case 0x6C49924Bu: *address = HOST_FUNCTION(save_dialog_finish); return 0;
        case 0x2192A10Au: *address = HOST_FUNCTION(save_dialog_term); return 0;
        }
    }
    if (library_nid == SCE_APPUTIL_NID && !is_variable) {
        switch (import_nid) {
        case 0xDAFFE671u: *address = HOST_FUNCTION(apputil_init); return 0;
        case 0xB220B00Bu: *address = HOST_FUNCTION(apputil_shutdown); return 0;
        case 0x5DFB9CA0u: *address = HOST_FUNCTION(apputil_system_param_int); return 0;
        case 0x93F0D89Fu: *address = HOST_FUNCTION(apputil_save_slot_get_param); return 0;
        case 0x607647BAu: *address = HOST_FUNCTION(apputil_save_data); return 0;
        default: return 1;
        }
    }
    if (library_nid == SCE_POWER_NID && import_nid == 0x3CE187B6u &&
        !is_variable) {
        *address = HOST_FUNCTION(power_set_configuration_mode);
        return 0;
    }
    if (library_nid == SCE_CTRL_NID && !is_variable) {
        switch (import_nid) {
        case 0xA497B150u: *address = HOST_FUNCTION(ctrl_set_sampling_mode); return 0;
        case 0x67E7AB83u: *address = HOST_FUNCTION(ctrl_read_positive); return 0;
        default: break;
        }
    }
    if (library_nid == SCE_SYSMODULE_NID && !is_variable) {
        switch (import_nid) {
        case 0x79A0160Au: *address = HOST_FUNCTION(sysmodule_load); return 0;
        case 0x53099B7Au: *address = HOST_FUNCTION(sysmodule_is_loaded); return 0;
        case 0x31D87805u: *address = HOST_FUNCTION(sysmodule_unload); return 0;
        default: break;
        }
    }
    if (library_nid == SCE_LIBC_NID)
        return is_variable ? resolve_libc_variable(import_nid, address) :
                             resolve_libc(import_nid, address);
    if (library_nid == SCE_LIBKERNEL_NID)
        return resolve_kernel(import_nid, is_variable, address);
    if (library_nid == SCE_THREADMGR_NID && !is_variable) {
        switch (import_nid) {
        case 0x1A372EC8u: *address = HOST_FUNCTION(kernel_unlock_mutex); return 0;
        case 0x4CB87CA7u: *address = HOST_FUNCTION(kernel_clear_event_flag); return 0;
        case 0x5840162Cu: *address = HOST_FUNCTION(kernel_delete_event_flag); return 0;
        case 0xEC94DFF7u: *address = HOST_FUNCTION(kernel_set_event_flag); return 0;
        case 0xCB78710Du: *address = HOST_FUNCTION(kernel_delete_mutex); return 0;
        default: break;
        }
    }
    if (library_nid == SCE_THREADMGR_COREDUMP_NID &&
        import_nid == 0x0C8A38E1u && !is_variable) {
        *address = HOST_FUNCTION(osrt_module_exit_start_thread);
        return 0;
    }
    if (library_nid == SCE_PROCESSMGR_NID && !is_variable) {
        switch (import_nid) {
        case 0x2252890Cu: *address = HOST_FUNCTION(kernel_power_tick); return 0;
        case 0x2BE3E066u: *address = HOST_FUNCTION(kernel_get_process_param); return 0;
        case 0xC1727F59u: *address = HOST_FUNCTION(kernel_get_stdin); return 0;
        case 0xE5AA625Cu: *address = HOST_FUNCTION(kernel_get_stdout); return 0;
        case 0xFA5E3ADAu: *address = HOST_FUNCTION(kernel_get_stderr); return 0;
        default: break;
        }
    }
    if (library_nid == SCE_SYSMEM_NID && !is_variable) {
        switch (import_nid) {
        case 0xB9D5EBDEu: *address = HOST_FUNCTION(kernel_alloc_memblock); return 0;
        case 0xB8EF5818u: *address = HOST_FUNCTION(kernel_get_memblock_base); return 0;
        case 0xA91E15EEu: *address = HOST_FUNCTION(kernel_free_memblock); return 0;
        case 0xA33B99D1u: *address = HOST_FUNCTION(osrt_hle_find_memblock); return 0;
        default: break;
        }
    }
    return is_variable ? 1 : osrt_net_resolve(library_nid, import_nid, address);
}
