/* SPDX-License-Identifier: GPL-3.0-or-later
 * Small system libraries: sysmodule, controller, power, clock, display,
 * app manager.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "video.h"
#include "gxm/gxm.h"

static int hle_ok(void) { return 0; }

/* ---- controller -------------------------------------------------------- */

/* DCRT_AUTOPRESS=12:cross,20.5:down,25:cross (testing without a person):
 * presses each button for 0.2 s at that many seconds after the first pad
 * read; 30:right:4 holds it for 4 s instead. Names: cross circle square
 * triangle start select up down left right l r, and sleft sright sup sdown
 * for the left stick pushed all the way. */
#define STICK_LEFT 0x80000000u
#define STICK_RIGHT 0x40000000u
#define STICK_UP 0x20000000u
#define STICK_DOWN 0x10000000u
static uint32_t autopress_buttons(uint64_t now_us)
{
    static int parsed;
    static struct { uint64_t at, hold; uint32_t bits; } ev[64];
    static int nev;
    static uint64_t t0;
    if (!parsed) {
        parsed = 1;
        t0 = now_us;
        const char *v = getenv("DCRT_AUTOPRESS");
        static const struct { const char *name; uint32_t bits; } names[] = {
            {"cross", 0x4000}, {"circle", 0x2000}, {"square", 0x8000}, {"triangle", 0x1000},
            {"start", 0x0008}, {"select", 0x0001}, {"up", 0x0010}, {"down", 0x0040},
            {"left", 0x0080}, {"right", 0x0020}, {"l", 0x0100}, {"r", 0x0200},
            {"sleft", STICK_LEFT}, {"sright", STICK_RIGHT}, {"sup", STICK_UP}, {"sdown", STICK_DOWN},
        };
        while (v && *v && nev < 64) {
            char *end;
            double secs = strtod(v, &end);
            if (end == v || *end != ':')
                break;
            const char *nm = end + 1;
            size_t len = strcspn(nm, ",:");
            for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
                if (strlen(names[i].name) == len && !strncmp(nm, names[i].name, len)) {
                    ev[nev].at = (uint64_t)(secs * 1e6);
                    ev[nev].hold = 200000;
                    ev[nev].bits = names[i].bits;
                    nev++;
                }
            v = nm + len;
            if (*v == ':') {
                const double hold = strtod(v + 1, &end);
                if (nev && hold > 0)
                    ev[nev - 1].hold = (uint64_t)(hold * 1e6);
                v = end;
                v += strcspn(v, ",");
            }
            if (*v == ',')
                v++;
        }
        if (nev)
            fprintf(stderr, "[dcrt] input: %d scripted presses\n", nev);
    }
    uint32_t b = 0;
    const uint64_t t = now_us - t0;
    for (int i = 0; i < nev; i++) {
        if (t >= ev[i].at && t < ev[i].at + ev[i].hold) {
            b |= ev[i].bits;
            static int logged[64];
            if (!logged[i]) {
                logged[i] = 1;
                fprintf(stderr, "[dcrt] input: scripted press %#06x at %.1f s\n", ev[i].bits, t / 1e6);
            }
        }
    }
    return b;
}

/* SceCtrlData is 0x20 bytes: timeStamp u64, buttons u32, lx ly rx ry. */
static int hle_sceCtrlReadBufferPositive(int port, uint8_t *pad, int count)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t stamp = (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u;
    VideoPad st;
    video_read_pad(&st);
    const uint32_t ap = autopress_buttons(stamp);
    st.buttons |= ap & 0xffffu;
    if (ap & STICK_LEFT)
        st.lx = 0;
    if (ap & STICK_RIGHT)
        st.lx = 255;
    if (ap & STICK_UP)
        st.ly = 0;
    if (ap & STICK_DOWN)
        st.ly = 255;
    for (int i = 0; i < count; i++) {
        uint8_t *d = pad + 0x20 * i;
        memset(d, 0, 0x20);
        memcpy(d, &stamp, 8);
        memcpy(d + 8, &st.buttons, 4);
        d[12] = st.lx;
        d[13] = st.ly;
        d[14] = st.rx;
        d[15] = st.ry;
    }
    return count;
}

static int hle_sceCtrlSetSamplingMode(int mode) { return 0; }

/* ---- clock ------------------------------------------------------------- */

/* Vita ticks are microseconds since 0001-01-01 UTC. */
#define UNIX_EPOCH_TICKS 62135596800000000ULL

static int hle_sceRtcGetCurrentTick(uint64_t *tick)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    *tick = UNIX_EPOCH_TICKS + (uint64_t)ts.tv_sec * 1000000u +
            (uint64_t)ts.tv_nsec / 1000u;
    return 0;
}

static int hle_sceRtcGetCurrentClockLocalTime(uint16_t *dt)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    dt[0] = (uint16_t)(tm.tm_year + 1900);
    dt[1] = (uint16_t)(tm.tm_mon + 1);
    dt[2] = (uint16_t)tm.tm_mday;
    dt[3] = (uint16_t)tm.tm_hour;
    dt[4] = (uint16_t)tm.tm_min;
    dt[5] = (uint16_t)tm.tm_sec;
    uint32_t us = (uint32_t)(ts.tv_nsec / 1000);
    memcpy(dt + 6, &us, 4);
    return 0;
}

/* ---- display ----------------------------------------------------------- */

static int hle_sceDisplayWaitVblankStart(void)
{
    /* At most one return per 60 Hz frame, timed from the last return. The
     * screen's own vsync already paces the picture; sleeping to a fixed
     * clock grid on top of it (the old way) made a frame that just missed a
     * vblank wait for a second, unrelated boundary, so scenes at 50-59 fps
     * fell to 30. DCRT_VBLANK_GRID=1 restores the grid. */
    static uint64_t last;
    static int grid = -1;
    if (grid < 0) {
        const char *g = getenv("DCRT_VBLANK_GRID");
        grid = g && g[0] == '1';
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
    const uint64_t frame = 16666667u;
    uint64_t next;
    if (grid) {
        next = (now / frame + 1) * frame;
    } else {
        next = last + frame;
        if (now + 1000000u >= next) { /* late already (1 ms slack): no wait */
            last = now;
            return 0;
        }
    }
    ts.tv_sec = next / 1000000000u;
    ts.tv_nsec = next % 1000000000u;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    last = next;
    return 0;
}

/* SceDisplayFrameBuf: size, base, pitch, pixelformat, width, height. */
static int hle_sceDisplaySetFrameBuf(const uint32_t *fb, int sync)
{
    if (fb && fb[1]) {
        const void *base = (const void *)(uintptr_t)fb[1];
        /* A surface the GXM renderer drew is shown from the GPU; anything
         * else (frames the game wrote itself) from memory. */
        if (!gxm_present_surface(base, fb[4], fb[5]))
            video_present(base, fb[2], fb[4], fb[5], fb[3]);
    }
    return 0;
}

/* ---- app manager ------------------------------------------------------- */

static int hle__sceAppMgrGetAppState(void *state, uint32_t size, uint32_t ver)
{
    memset(state, 0, size);
    return 0;
}

/* ---- touch: there is no touch panel, so reads report no touches ---- */

#define TOUCH_DATA_BYTES 144 /* SceTouchData: timeStamp, status, reportNum, 8 reports */

static int touch_read(uint32_t port, uint8_t *data, int n)
{
    if (port > 1 || !data || n <= 0)
        return (int)0x80350001; /* invalid arg */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t us = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    if (n > 64)
        n = 64;
    memset(data, 0, (size_t)n * TOUCH_DATA_BYTES);
    for (int i = 0; i < n; i++)
        memcpy(data + (size_t)i * TOUCH_DATA_BYTES, &us, sizeof(us));
    return n;
}

static int hle_sceTouchRead(uint32_t port, uint8_t *data, int n) { return touch_read(port, data, n); }
static int hle_sceTouchPeek(uint32_t port, uint8_t *data, int n) { return touch_read(port, data, n); }

/* SceTouchPanelInfo: active area and display area (min x, min y, max x,
 * max y as int16), min and max force, then reserved bytes. */
static int hle_sceTouchGetPanelInfo(uint32_t port, int16_t *info)
{
    if (port > 1 || !info)
        return (int)0x80350001;
    memset(info, 0, 48);
    const int16_t max_y = port == 0 ? 1087 : 889;
    info[0] = 0; info[1] = 0; info[2] = 1919; info[3] = max_y;
    info[4] = 0; info[5] = 0; info[6] = 1919; info[7] = max_y;
    ((uint8_t *)info)[16] = 1;
    ((uint8_t *)info)[17] = 128;
    return 0;
}

const HleNamed hle_misc_table[] = {
    HLE("SceTouch", sceTouchRead),
    HLE("SceTouch", sceTouchPeek),
    HLE("SceTouch", sceTouchGetPanelInfo),
    HLE_AS("SceTouch", "sceTouchSetSamplingState", hle_ok),
    HLE_AS("SceTouch", "sceTouchEnableTouchForce", hle_ok),
    HLE_AS("SceTouch", "sceTouchDisableTouchForce", hle_ok),
    HLE_AS("SceSysmodule", "sceSysmoduleLoadModule", hle_ok),
    HLE_AS("SceSysmodule", "sceSysmoduleUnloadModule", hle_ok),
    HLE_AS("SceSysmodule", "sceSysmoduleIsLoaded", hle_ok),
    HLE("SceCtrl", sceCtrlReadBufferPositive),
    HLE("SceCtrl", sceCtrlSetSamplingMode),
    HLE_AS("ScePower", "scePowerSetConfigurationMode", hle_ok),
    HLE("SceRtcUser", sceRtcGetCurrentTick),
    HLE("SceRtcUser", sceRtcGetCurrentClockLocalTime),
    HLE("SceDisplay", sceDisplayWaitVblankStart),
    HLE_AS("SceDisplay", "sceDisplayWaitVblankStartCB", hle_sceDisplayWaitVblankStart),
    HLE("SceDisplayUser", sceDisplaySetFrameBuf),
    HLE("SceAppMgrUser", _sceAppMgrGetAppState),
};
const unsigned hle_misc_count = sizeof(hle_misc_table) / sizeof(hle_misc_table[0]);
