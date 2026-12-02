/* SPDX-License-Identifier: GPL-3.0-or-later
 * SceLibc, SceLibm and SceLibstdcxx imports. Most functions have the same
 * prototype and ABI as glibc's, so they bind straight to the host library.
 * FILE-based calls and Dinkumware internals get small wrappers.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hle.h"

static int hle_noop(void) { return 0; }

/* Static destructors run at exit on the Vita; we never unload the game, so
 * recording them is unnecessary. */
static int hle___aeabi_atexit(void *obj, void (*fn)(void *), void *dso)
{
    return 0;
}

/* Guard variables for function-local statics (Itanium/ARM C++ ABI): bit 0 of
 * the guard word marks "initialised". A global recursive lock serialises
 * concurrent initialisation. */
#include <pthread.h>
static pthread_mutex_t g_guard_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

static int hle___cxa_guard_acquire(uint32_t *g)
{
    if (*g & 1)
        return 0;
    pthread_mutex_lock(&g_guard_lock);
    if (*g & 1) {
        pthread_mutex_unlock(&g_guard_lock);
        return 0;
    }
    return 1;
}

static void hle___cxa_guard_release(uint32_t *g)
{
    *g |= 1;
    pthread_mutex_unlock(&g_guard_lock);
}

/* The game passes its own FILE pointers (for example _Stderr), which do not
 * match glibc's FILE. Everything is written to the host's stderr. */
static int hle_fprintf(void *stream, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(stderr, fmt, ap);
    va_end(ap);
    return n;
}

static void hle_abort(void)
{
    fprintf(stderr, "[dcrt] game called abort()\n");
    abort();
}

void dcrt_perf_summary(const char *why);

static void hle_exit(int code)
{
    fprintf(stderr, "[dcrt] game called exit(%d)\n", code);
    dcrt_perf_summary("game exit");
    exit(code);
}

/* Dinkumware number parsing helpers used by strtod/strtoul. */
static double hle__Stod(const char *s, char **end, long pten)
{
    double v = strtod(s, end);
    return pten ? v * pow(10.0, (double)pten) : v;
}

static unsigned long hle__Stoul(const char *s, char **end, int base)
{
    return strtoul(s, end, base);
}

/* Dinkumware math kernels. _Sinx(x, qoff, quads): qoff selects the
 * quadrant shift, so 0 gives sin and 1 gives cos. _Log(x, base): 0 natural,
 * 1 base 10, 2 base 2. (Based on the Dinkumware library's conventions;
 * check against game behaviour if values look wrong.) */
static float hle__FSinx(float x, unsigned qoff, int quads)
{
    switch (qoff & 3) {
    case 0: return sinf(x);
    case 1: return cosf(x);
    case 2: return -sinf(x);
    default: return -cosf(x);
    }
}

static double hle__Log(double x, int base)
{
    return base == 1 ? log10(x) : base == 2 ? log2(x) : log(x);
}

static float hle__FLog(float x, int base)
{
    return base == 1 ? log10f(x) : base == 2 ? log2f(x) : logf(x);
}

/* C++ runtime */
static void *hle__Znwj(uint32_t n) { return malloc(n ? n : 1); }
static void hle__ZdlPv(void *p) { free(p); }
static void hle_xerror(const char *what)
{
    fprintf(stderr, "[dcrt] C++ exception in game: %s\n", what ? what : "?");
    abort();
}

/* Dinkumware data imported by the game. _Tolotab and _Touptab are
 * pointers to case-mapping tables indexed by the character (with -1 for
 * EOF), so they point one entry into a 257-entry array. _Stderr is a FILE
 * object; the game only passes its address back to fprintf above. */
static short g_tolo[257], g_toup[257];
static const short *g_tolotab = &g_tolo[1];
static const short *g_touptab = &g_toup[1];
static uint8_t g_stderr_file[256];

static void __attribute__((constructor)) init_case_tables(void)
{
    g_tolo[0] = g_toup[0] = -1;
    for (int c = 0; c < 256; c++) {
        g_tolo[c + 1] = (short)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        g_toup[c + 1] = (short)(c >= 'a' && c <= 'z' ? c - 32 : c);
    }
}

const HleNamed hle_libc_table[] = {
    HLE_AS("SceLibc", "_Tolotab", &g_tolotab),
    HLE_AS("SceLibc", "_Touptab", &g_touptab),
    HLE_AS("SceLibc", "_Stderr", g_stderr_file),
    HLE("SceLibc", __aeabi_atexit),
    HLE_AS("SceLibc", "__cxa_atexit", hle___aeabi_atexit),
    HLE("SceLibc", __cxa_guard_acquire),
    HLE("SceLibc", __cxa_guard_release),
    HLE_AS("SceLibc", "__cxa_set_dso_handle_main", hle_noop),
    HLE_AS("SceLibc", "_sceLdTlsRegisterModuleInfo", hle_noop),
    HLE("SceLibc", abort),
    HLE("SceLibc", exit),
    HLE("SceLibc", fprintf),
    HLE("SceLibc", _Stod),
    HLE("SceLibc", _Stoul),
    HLE_AS("SceLibc", "printf", printf),
    HLE_AS("SceLibc", "snprintf", snprintf),
    HLE_AS("SceLibc", "sprintf", sprintf),
    HLE_AS("SceLibc", "vsnprintf", vsnprintf),
    HLE_AS("SceLibc", "sscanf", sscanf),
    HLE_AS("SceLibc", "memchr", memchr),
    HLE_AS("SceLibc", "memcmp", memcmp),
    HLE_AS("SceLibc", "memcpy", memcpy),
    HLE_AS("SceLibc", "memmove", memmove),
    HLE_AS("SceLibc", "memset", memset),
    HLE_AS("SceLibc", "qsort", qsort),
    HLE_AS("SceLibc", "rand", rand),
    HLE_AS("SceLibc", "srand", srand),
    HLE_AS("SceLibc", "strcasecmp", strcasecmp),
    HLE_AS("SceLibc", "strcat", strcat),
    HLE_AS("SceLibc", "strcmp", strcmp),
    HLE_AS("SceLibc", "strcpy", strcpy),
    HLE_AS("SceLibc", "strlen", strlen),
    HLE_AS("SceLibc", "strncat", strncat),
    HLE_AS("SceLibc", "strncmp", strncmp),
    HLE_AS("SceLibc", "strncasecmp", strncasecmp), /* PCSH00050 */
    HLE_AS("SceLibc", "abs", abs),                 /* PCSH00050 */
    HLE_AS("SceLibc", "strncpy", strncpy),
    HLE_AS("SceLibc", "strstr", strstr),
    HLE_AS("SceLibKernel", "sceClibMemset", memset),
    HLE("SceLibm", _FSinx),
    HLE("SceLibm", _FLog),
    HLE("SceLibm", _Log),
    HLE_AS("SceLibm", "acosf", acosf),
    HLE_AS("SceLibm", "asinf", asinf),
    HLE_AS("SceLibm", "atan2f", atan2f),
    HLE_AS("SceLibm", "ceilf", ceilf),
    HLE_AS("SceLibm", "expf", expf),
    HLE_AS("SceLibm", "fabsf", fabsf),
    HLE_AS("SceLibm", "powf", powf),
    HLE_AS("SceLibm", "sqrtf", sqrtf),
    HLE("SceLibstdcxx", _Znwj),
    HLE_AS("SceLibstdcxx", "_Znaj", hle__Znwj),
    HLE("SceLibstdcxx", _ZdlPv),
    HLE_AS("SceLibstdcxx", "_ZdaPv", hle__ZdlPv),
    HLE_AS("SceLibstdcxx", "_ZSt14_Xlength_errorPKc", hle_xerror),
    HLE_AS("SceLibstdcxx", "_ZSt14_Xout_of_rangePKc", hle_xerror),
};
const unsigned hle_libc_count = sizeof(hle_libc_table) / sizeof(hle_libc_table[0]);
