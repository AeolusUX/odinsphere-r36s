/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osrt/hle.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

#define NET_NOT_INITIALIZED ((int32_t)0x804101c8u)
#define NET_BUSY ((int32_t)0x80410110u)
#define NET_INVALID ((int32_t)0x80410116u)
#define NETCTL_NOT_INITIALIZED ((int32_t)0x80412101u)
#define NETCTL_ALREADY_INITIALIZED ((int32_t)0x80412102u)
#define NETCTL_CALLBACK_MAX ((int32_t)0x80412103u)
#define NETCTL_ID_NOT_FOUND ((int32_t)0x80412104u)
#define NETCTL_INVALID_ID ((int32_t)0x80412105u)
#define NETCTL_INVALID_POINTER ((int32_t)0x80412107u)
#define NETCTL_NOT_CONNECTED ((int32_t)0x80412108u)
#define NP_ALREADY_INITIALIZED ((int32_t)0x80550001u)
#define NP_NOT_INITIALIZED ((int32_t)0x80550502u)
#define NP_INVALID ((int32_t)0x80550503u)
#define NP_ID_UNAVAILABLE ((int32_t)0x80550509u)

enum { NP_SIGNED_OUT = 1 };

typedef struct {
    uint32_t memory;
    int32_t size, flags;
} NetInitParams;

static atomic_int net_initialized, netctl_initialized;
static pthread_mutex_t netctl_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned inet_callbacks, adhoc_callbacks;
enum { NETCTL_CALLBACK_COUNT = 8 };

typedef void (*NpStateCallback)(int32_t state, int32_t result, void *arg);
static pthread_mutex_t np_lock = PTHREAD_MUTEX_INITIALIZER;
static int np_initialized, np_callback_pending;
static NpStateCallback np_callback;
static void *np_callback_arg;

static int32_t net_init(const NetInitParams *params)
{
    if (!params || !params->memory || params->size < 0x4000 || params->flags)
        return NET_INVALID;
    if (atomic_exchange(&net_initialized, 1))
        return NET_BUSY;
    fprintf(stderr, "SceNet initialized in offline mode\n");
    return 0;
}

static int32_t net_term(void)
{
    return atomic_exchange(&net_initialized, 0) ? 0 : NET_NOT_INITIALIZED;
}

static const char *net_inet_ntop(int family, const void *src, char *dst, uint32_t size)
{
    return family == 2 && src && dst && size ? inet_ntop(AF_INET, src, dst, size) : NULL;
}

static int32_t netctl_init(void)
{
    pthread_mutex_lock(&netctl_lock);
    int was_initialized = atomic_exchange(&netctl_initialized, 1);
    pthread_mutex_unlock(&netctl_lock);
    return was_initialized ? NETCTL_ALREADY_INITIALIZED : 0;
}

static void netctl_term(void)
{
    pthread_mutex_lock(&netctl_lock);
    inet_callbacks = 0;
    adhoc_callbacks = 0;
    atomic_store(&netctl_initialized, 0);
    pthread_mutex_unlock(&netctl_lock);
}

static int32_t netctl_check_callback(void)
{
    /* Offline mode has no network transitions to deliver. */
    return atomic_load(&netctl_initialized) ? 0 : NETCTL_NOT_INITIALIZED;
}

static int32_t netctl_get_state(int32_t *state)
{
    if (!state)
        return NETCTL_INVALID_POINTER;
    int32_t status = netctl_check_callback();
    if (!status)
        *state = 0; /* Disconnected. */
    return status;
}

static int32_t netctl_disconnected(void)
{
    return atomic_load(&netctl_initialized) ? NETCTL_NOT_CONNECTED : NETCTL_NOT_INITIALIZED;
}

static int32_t netctl_get_address(void *address)
{
    return address ? netctl_disconnected() : NETCTL_INVALID_POINTER;
}

static int32_t netctl_get_info(int code, void *info)
{
    (void)code;
    return info ? netctl_disconnected() : NETCTL_INVALID_POINTER;
}

static int32_t netctl_register(unsigned *slots, uintptr_t callback, int32_t *id)
{
    if (!id || !callback)
        return NETCTL_INVALID_POINTER;
    pthread_mutex_lock(&netctl_lock);
    int32_t status = NETCTL_NOT_INITIALIZED;
    if (atomic_load(&netctl_initialized)) {
        status = NETCTL_CALLBACK_MAX;
        for (int32_t slot = 0; slot < NETCTL_CALLBACK_COUNT; ++slot) {
            unsigned bit = 1u << slot;
            if (*slots & bit)
                continue;
            *slots |= bit;
            *id = slot;
            status = 0;
            break;
        }
    }
    pthread_mutex_unlock(&netctl_lock);
    return status;
}

static int32_t netctl_unregister(unsigned *slots, int32_t id)
{
    if (id < 0 || id >= NETCTL_CALLBACK_COUNT)
        return NETCTL_INVALID_ID;
    unsigned bit = 1u << id;
    pthread_mutex_lock(&netctl_lock);
    int32_t status = NETCTL_NOT_INITIALIZED;
    if (atomic_load(&netctl_initialized)) {
        status = (*slots & bit) ? 0 : NETCTL_ID_NOT_FOUND;
        *slots &= ~bit;
    }
    pthread_mutex_unlock(&netctl_lock);
    return status;
}

static int32_t netctl_inet_register(uintptr_t callback, void *arg, int32_t *id)
{
    (void)arg;
    return netctl_register(&inet_callbacks, callback, id);
}

static int32_t netctl_adhoc_register(uintptr_t callback, void *arg, int32_t *id)
{
    (void)arg;
    return netctl_register(&adhoc_callbacks, callback, id);
}

static int32_t netctl_inet_unregister(int32_t id)
{
    return netctl_unregister(&inet_callbacks, id);
}

static int32_t netctl_adhoc_unregister(int32_t id)
{
    return netctl_unregister(&adhoc_callbacks, id);
}

static int32_t np_init(const void *communication_config, void *reserved)
{
    (void)communication_config;
    (void)reserved;
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? NP_ALREADY_INITIALIZED : 0;
    np_initialized = 1;
    pthread_mutex_unlock(&np_lock);
    if (!status)
        fprintf(stderr, "SceNp initialized in signed-out state\n");
    return status;
}

static void np_term(void)
{
    pthread_mutex_lock(&np_lock);
    np_initialized = 0;
    np_callback_pending = 0;
    np_callback = NULL;
    np_callback_arg = NULL;
    pthread_mutex_unlock(&np_lock);
}

static int32_t np_get_state(int32_t *state)
{
    if (!state)
        return NP_INVALID;
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? 0 : NP_NOT_INITIALIZED;
    if (!status)
        *state = NP_SIGNED_OUT;
    pthread_mutex_unlock(&np_lock);
    return status;
}

static int32_t np_get_id(void *id)
{
    if (!id)
        return NP_INVALID;
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? NP_ID_UNAVAILABLE : NP_NOT_INITIALIZED;
    pthread_mutex_unlock(&np_lock);
    return status;
}

static int32_t np_register_callback(NpStateCallback callback, void *arg)
{
    if (!callback)
        return NP_INVALID;
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? 0 : NP_NOT_INITIALIZED;
    if (!status) {
        np_callback = callback;
        np_callback_arg = arg;
        np_callback_pending = 1;
    }
    pthread_mutex_unlock(&np_lock);
    return status;
}

static int32_t np_unregister_callback(void)
{
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? 0 : NP_NOT_INITIALIZED;
    np_callback = NULL;
    np_callback_arg = NULL;
    np_callback_pending = 0;
    pthread_mutex_unlock(&np_lock);
    return status;
}

static int32_t np_check_callback(void)
{
    pthread_mutex_lock(&np_lock);
    int32_t status = np_initialized ? 0 : NP_NOT_INITIALIZED;
    NpStateCallback callback = np_callback_pending ? np_callback : NULL;
    void *arg = np_callback_arg;
    np_callback_pending = 0;
    pthread_mutex_unlock(&np_lock);
    if (callback)
        callback(NP_SIGNED_OUT, 0, arg);
    return status;
}

static int32_t offline_service_lifecycle(void)
{
    /* These startup imports have no online work to perform in an offline
     * session. SceNpManager remains signed out and provides no account ID. */
    return 0;
}

static int32_t trophy_disabled(void)
{
    return (int32_t)0x80551601u; /* SCE_NP_TROPHY_ERROR_NOT_INITIALIZED */
}

int osrt_net_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address)
{
    if (library_nid == 0x6BF8B2A2u) {
        switch (nid) {
        case 0xEB03E265u: *address = (uintptr_t)net_init; return 0;
        case 0xEA3CC286u: *address = (uintptr_t)net_term; return 0;
        case 0x98839B74u: *address = (uintptr_t)net_inet_ntop; return 0;
        default: return 1;
        }
    }
    if (library_nid == 0xC6083AE1u) {
        switch (nid) {
        case 0x495CA1DBu: *address = (uintptr_t)netctl_init; return 0;
        case 0xCD188648u: *address = (uintptr_t)netctl_term; return 0;
        case 0x0961A561u:
        case 0x6D26AC68u: *address = (uintptr_t)netctl_get_state; return 0;
        case 0x7118C99Du: *address = (uintptr_t)netctl_get_address; return 0;
        case 0xB26D07F3u: *address = (uintptr_t)netctl_get_info; return 0;
        case 0xDFFC3ED4u: *address = (uintptr_t)netctl_check_callback; return 0;
        case 0xED43B79Au: *address = (uintptr_t)netctl_disconnected; return 0;
        case 0xEAEE6185u: *address = (uintptr_t)netctl_inet_register; return 0;
        case 0xFFA9D594u: *address = (uintptr_t)netctl_adhoc_register; return 0;
        case 0xD0C3BF3Fu: *address = (uintptr_t)netctl_inet_unregister; return 0;
        case 0xA4471E10u: *address = (uintptr_t)netctl_adhoc_unregister; return 0;
        default: return 1;
        }
    }
    if (library_nid == 0xD8835093u) {
        switch (nid) {
        case 0x04D9F484u: *address = (uintptr_t)np_init; return 0;
        case 0x19E40AE1u: *address = (uintptr_t)np_term; return 0;
        case 0x3B0AE9A9u: *address = (uintptr_t)np_check_callback; return 0;
        case 0x3C94B4B4u: *address = (uintptr_t)np_get_id; return 0;
        case 0x44239C35u: *address = (uintptr_t)np_register_callback; return 0;
        case 0x54060DF6u: *address = (uintptr_t)np_get_state; return 0;
        case 0xD9E6E56Cu: *address = (uintptr_t)np_unregister_callback; return 0;
        default: return 1;
        }
    }
    if (library_nid == 0x4332C10Du) {
        switch (nid) {
        case 0x34516838u: /* Init */
        case 0x4EBC6977u: /* CreateHandle */
        case 0x56F5CBA5u: /* DestroyContext */
        case 0xB397AA24u: /* UnlockTrophy */
        case 0xBFE0F28Fu: /* Term */
        case 0xC49FD33Fu: /* CreateContext */
        case 0xC8D2A4DEu: /* GetTrophyUnlockState */
        case 0xFF142071u: /* DestroyHandle */
            *address = (uintptr_t)trophy_disabled;
            return 0;
        default: return 1;
        }
    }
    static const struct {
        uint32_t library, init, term;
    } offline_startup[] = {
        {0xECB62224u, 0x441D8B4Eu, 0x6093B689u}, /* NP Auth */
        {0x7B47D9CFu, 0x9246A673u, 0x0158B61Bu}, /* NP Lookup */
        {0x605BA760u, 0xEFB91A99u, 0x389BCB3Bu}, /* NP Basic */
        {0x7106F303u, 0xEBB1FE74u, 0x0124641Cu}, /* NP Matching2 */
        {0xAE84BDEAu, 0xB2141F8Du, 0x7EDC33B3u}, /* NP title storage */
        {0xCAF5F2E9u, 0x3C733316u, 0x03CE6E3Au}, /* SSL */
        {0xE8F15CDEu, 0x214926D9u, 0xC9076666u}  /* HTTP */
    };
    for (size_t i = 0; i < sizeof(offline_startup) / sizeof(offline_startup[0]); ++i) {
        if (library_nid != offline_startup[i].library)
            continue;
        if (nid == offline_startup[i].init || nid == offline_startup[i].term) {
            *address = (uintptr_t)offline_service_lifecycle;
            return 0;
        }
        break;
    }
    return 1;
}
