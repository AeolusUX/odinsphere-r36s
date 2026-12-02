/* SPDX-License-Identifier: GPL-3.0-or-later
 * SceAudio output ports on SDL2 audio. Each Vita port becomes an SDL audio
 * device fed with SDL_QueueAudio. sceAudioOutOutput blocks like on the Vita:
 * it returns once no more than about two buffers are waiting, which also
 * paces the game's sound thread. Without an audio device the port still
 * keeps time by sleeping for one buffer's length.
 *
 * DCRT_AUDIO=0 turns real output off (timing only). DCRT_AUDIO_STATS=1
 * logs the peak and RMS level of port 0 every five seconds.
 * DCRT_AUDIO_SAMPLES=n sets the SDL device buffer (default 1024 frames),
 * DCRT_AUDIO_QUEUE_MS=n how much may wait in the queue (default 85 ms).
 * DCRT_AUDIO_DUMP=file.wav records port 0 as it is queued (up to 5 min).
 * The perf summary gets an audio line: how often the queue ran dry (SDL
 * then plays silence) and how fast the game produced sound.
 */
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <SDL.h>

#include "hle.h"

#define AUDIO_MAX_PORTS 8
#define AUDIO_VOLUME_MAX 32768
#define AUDIO_MODE_MONO 0
#define AUDIO_ERROR_INVALID_PORT 0x80260105
#define AUDIO_ERROR_PORT_FULL 0x80260107
#define AUDIO_ERROR_INVALID_SIZE 0x80260102

typedef struct {
    int used;
    int type;
    uint32_t len;   /* samples per channel in one buffer */
    uint32_t freq;
    int channels;
    int vol[2];
    SDL_AudioDeviceID dev;
    int16_t *mix;   /* one buffer after volume */
    int inflight;   /* an Output call is filling mix; release waits for 0 */
    struct timespec next; /* timing when there is no device */
} Port;

static Port g_ports[AUDIO_MAX_PORTS];

/* Port 0 statistics for the perf summary. */
static struct {
    uint64_t buffers, frames, starved, low;
    uint32_t min_ms;
    struct timespec t0, t1;
    int freq, dev_samples, queue_ms;
} g_st = {.min_ms = 0xffffffffu};
static FILE *g_dump;
static uint32_t g_dump_bytes;

static double ts_sec(struct timespec a, struct timespec b)
{
    return (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) * 1e-9;
}

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    if (!e || !*e)
        return def;
    int v = atoi(e);
    return v < lo ? lo : v > hi ? hi : v;
}

static void put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

static void dump_header(FILE *f, int freq, int ch, uint32_t data)
{
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0};
    h[22] = (uint8_t)ch;
    put32(h + 4, 36 + data);
    put32(h + 24, (uint32_t)freq);
    put32(h + 28, (uint32_t)(freq * ch * 2));
    h[32] = (uint8_t)(ch * 2);
    h[34] = 16;
    memcpy(h + 36, "data", 4);
    put32(h + 40, data);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
    fseek(f, 0, SEEK_END);
}

static void dump_write(const Port *p, const int16_t *buf, uint32_t bytes)
{
    static int tried;
    if (!tried) {
        tried = 1;
        const char *e = getenv("DCRT_AUDIO_DUMP");
        if (e && *e && (g_dump = fopen(e, "wb"))) {
            dump_header(g_dump, (int)p->freq, p->channels, 0);
            fprintf(stderr, "[dcrt] audio: recording port 0 to %s\n", e);
        }
    }
    if (!g_dump)
        return;
    if (g_dump_bytes + bytes > p->freq * (uint32_t)p->channels * 2u * 300u) {
        dump_header(g_dump, (int)p->freq, p->channels, g_dump_bytes);
        fclose(g_dump);
        g_dump = NULL;
        fprintf(stderr, "[dcrt] audio: recording done (5 min)\n");
        return;
    }
    fwrite(buf, 1, bytes, g_dump);
    g_dump_bytes += bytes;
    if ((g_dump_bytes & 0xfffff) < bytes) { /* keep the header current about every MB */
        dump_header(g_dump, (int)p->freq, p->channels, g_dump_bytes);
        fflush(g_dump);
    }
}

void dcrt_audio_summary(char *out, size_t size)
{
    out[0] = 0;
    if (!g_st.buffers || !g_st.freq)
        return;
    if (g_dump) {
        const Port *p = &g_ports[0];
        dump_header(g_dump, g_st.freq, p->channels ? p->channels : 2, g_dump_bytes);
        fflush(g_dump);
    }
    const double secs = ts_sec(g_st.t0, g_st.t1);
    snprintf(out, size,
             "[dcrt] perf audio: %d-frame device buffer, %d ms queue; sound made at %.1f%% of real time; "
             "queue ran dry %llu times, under a quarter full %llu times, lowest %u ms\n",
             g_st.dev_samples, g_st.queue_ms, secs > 0 ? 100.0 * (double)g_st.frames / (secs * g_st.freq) : 0.0,
             (unsigned long long)g_st.starved, (unsigned long long)g_st.low,
             g_st.min_ms == 0xffffffffu ? 0 : g_st.min_ms);
}
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Signalled when a port's in-flight Output call finishes. */
static pthread_cond_t g_idle = PTHREAD_COND_INITIALIZER;

static int (*p_SDL_InitSubSystem)(Uint32);
static SDL_AudioDeviceID (*p_SDL_OpenAudioDevice)(const char *, int,
                                                  const SDL_AudioSpec *,
                                                  SDL_AudioSpec *, int);
static void (*p_SDL_PauseAudioDevice)(SDL_AudioDeviceID, int);
static int (*p_SDL_QueueAudio)(SDL_AudioDeviceID, const void *, Uint32);
static Uint32 (*p_SDL_GetQueuedAudioSize)(SDL_AudioDeviceID);
static void (*p_SDL_CloseAudioDevice)(SDL_AudioDeviceID);
static const char *(*p_SDL_GetError)(void);
static const char *(*p_SDL_GetCurrentAudioDriver)(void);

/* 1 = SDL audio usable, 0 = timing only. */
static int audio_ready(void)
{
    static int state = -1;
    if (state >= 0)
        return state;
    state = 0;
    const char *e = getenv("DCRT_AUDIO");
    if (e && *e == '0') {
        fprintf(stderr, "[dcrt] audio: off (DCRT_AUDIO=0)\n");
        return state;
    }
    void *h = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "[dcrt] audio: no SDL2 (%s)\n", dlerror());
        return state;
    }
#define SYM(n) *(void **)&p_##n = dlsym(h, #n); if (!p_##n) return state;
    SYM(SDL_InitSubSystem) SYM(SDL_OpenAudioDevice) SYM(SDL_PauseAudioDevice)
    SYM(SDL_QueueAudio) SYM(SDL_GetQueuedAudioSize) SYM(SDL_CloseAudioDevice)
    SYM(SDL_GetError) SYM(SDL_GetCurrentAudioDriver)
#undef SYM
    if (p_SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[dcrt] audio: SDL audio init failed: %s\n", p_SDL_GetError());
        return state;
    }
    state = 1;
    return state;
}

static Port *get_port(int id)
{
    if (id < 0 || id >= AUDIO_MAX_PORTS || !g_ports[id].used)
        return NULL;
    return &g_ports[id];
}

/* Waits for an Output call that is filling this port's mix buffer, so the
 * caller may then free or reallocate it. g_lock must be held; the Output
 * call holds no lock while it mixes, so this cannot deadlock against it. */
static void port_wait_idle(Port *p)
{
    while (p->inflight)
        pthread_cond_wait(&g_idle, &g_lock);
}

static void output_done(Port *p)
{
    pthread_mutex_lock(&g_lock);
    if (--p->inflight == 0)
        pthread_cond_broadcast(&g_idle);
    pthread_mutex_unlock(&g_lock);
}

static void open_device(Port *p, int id)
{
    if (!audio_ready())
        return;
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq = (int)p->freq;
    want.format = AUDIO_S16SYS;
    want.channels = (Uint8)p->channels;
    /* A device buffer of a few game buffers: dArkOS mixes through dmix with
     * 1024-frame periods, and 256 frames ran it dry (crackling). */
    want.samples = (Uint16)env_int("DCRT_AUDIO_SAMPLES", 1024, 128, 8192);
    p->dev = p_SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!p->dev) {
        fprintf(stderr, "[dcrt] audio: port %d: no device: %s\n", id, p_SDL_GetError());
        return;
    }
    p_SDL_PauseAudioDevice(p->dev, 0);
    if (id == 0) {
        g_st.dev_samples = have.samples;
        g_st.freq = have.freq;
        g_st.queue_ms = env_int("DCRT_AUDIO_QUEUE_MS", 85, 20, 1000);
    }
    fprintf(stderr, "[dcrt] audio: port %d on SDL driver %s: %d Hz, %d channels, format %#x, %d samples\n", id,
            p_SDL_GetCurrentAudioDriver() ? p_SDL_GetCurrentAudioDriver() : "?", have.freq, have.channels,
            have.format, have.samples);
}

static void close_device(Port *p)
{
    if (p->dev)
        p_SDL_CloseAudioDevice(p->dev);
    p->dev = 0;
}

static int hle_sceAudioOutOpenPort(int type, int len, int freq, int mode)
{
    if (len <= 0 || len > 65472 || freq <= 0)
        return (int)AUDIO_ERROR_INVALID_SIZE;
    pthread_mutex_lock(&g_lock);
    int id = -1;
    for (int i = 0; i < AUDIO_MAX_PORTS; i++)
        if (!g_ports[i].used) {
            id = i;
            break;
        }
    if (id < 0) {
        pthread_mutex_unlock(&g_lock);
        return (int)AUDIO_ERROR_PORT_FULL;
    }
    Port *p = &g_ports[id];
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->type = type;
    p->len = (uint32_t)len;
    p->freq = (uint32_t)freq;
    p->channels = mode == AUDIO_MODE_MONO ? 1 : 2;
    p->vol[0] = p->vol[1] = AUDIO_VOLUME_MAX;
    p->mix = malloc((size_t)len * (size_t)p->channels * sizeof(int16_t));
    if (!p->mix)
        fprintf(stderr, "[dcrt] audio: port %d: no memory for the mix buffer, timing only\n", id);
    open_device(p, id);
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "[dcrt] audio: port %d open: type %d, %d samples, %d Hz, %s%s\n", id,
            type, len, freq, p->channels == 1 ? "mono" : "stereo",
            p->dev ? "" : " (timing only)");
    return id;
}

static int hle_sceAudioOutReleasePort(int id)
{
    pthread_mutex_lock(&g_lock);
    Port *p = get_port(id);
    if (p) {
        port_wait_idle(p);
        close_device(p);
        free(p->mix);
        p->mix = NULL;
        p->used = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return p ? 0 : (int)AUDIO_ERROR_INVALID_PORT;
}

static void sleep_buffer(Port *p)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ns = (long long)p->len * 1000000000ll / p->freq;
    if (p->next.tv_sec == 0 ||
        (now.tv_sec - p->next.tv_sec) * 1000000000ll + (now.tv_nsec - p->next.tv_nsec) > 4 * ns)
        p->next = now;
    long long t = p->next.tv_nsec + ns;
    p->next.tv_sec += t / 1000000000ll;
    p->next.tv_nsec = t % 1000000000ll;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &p->next, NULL);
}

static void level_stats(const Port *p, int id, const int16_t *buf)
{
    static int on = -1;
    static double sum;
    static int peak;
    static uint64_t samples, nonzero;
    if (on < 0) {
        const char *e = getenv("DCRT_AUDIO_STATS");
        on = e && *e && *e != '0';
    }
    if (!on || id != 0)
        return;
    const uint32_t n = p->len * (uint32_t)p->channels;
    for (uint32_t i = 0; i < n; i++) {
        const int v = buf[i] < 0 ? -buf[i] : buf[i];
        sum += (double)v * v;
        if (v > peak)
            peak = v;
        nonzero += v != 0;
    }
    samples += n;
    if (samples >= (uint64_t)p->freq * (uint64_t)p->channels * 5) {
        fprintf(stderr, "[dcrt] audio: port 0 level: peak %d, rms %.0f, %.1f%% non-zero samples\n", peak,
                sqrt(sum / (double)samples), 100.0 * (double)nonzero / (double)samples);
        sum = 0;
        peak = 0;
        samples = nonzero = 0;
    }
}

static int hle_sceAudioOutOutput(int id, const int16_t *buf)
{
    pthread_mutex_lock(&g_lock);
    Port *p = get_port(id);
    if (!p) {
        pthread_mutex_unlock(&g_lock);
        return (int)AUDIO_ERROR_INVALID_PORT;
    }
    if (!buf) { /* NULL waits for the previous buffer only */
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (!p->mix) { /* allocation failed at open: keep the timing only */
        pthread_mutex_unlock(&g_lock);
        sleep_buffer(p);
        return 0;
    }
    /* From here until output_done() the port may not be released or
     * reconfigured: both wait for inflight to reach 0, which is what keeps
     * p->mix, p->len, p->channels and p->dev stable while they are used. */
    p->inflight++;
    pthread_mutex_unlock(&g_lock);
    level_stats(p, id, buf);
    if (!p->dev) {
        sleep_buffer(p);
        output_done(p);
        return 0;
    }
    uint32_t n = p->len * (uint32_t)p->channels;
    for (uint32_t i = 0; i < n; i++) {
        int v = p->vol[p->channels == 1 ? 0 : (int)(i & 1)];
        p->mix[i] = (int16_t)(((int32_t)buf[i] * v) >> 15);
    }
    uint32_t bytes = n * sizeof(int16_t);
    /* Block while more than about 85 ms (4096 frames at 48 kHz) wait,
     * like the Vita's blocking output. SDL pads with silence when a device
     * buffer can't be filled, and the game's sound thread can miss its
     * turn for a while on a slow frame, so keep a good margin. */
    const int qms = id == 0 && g_st.queue_ms ? g_st.queue_ms : 85;
    const uint32_t want = (uint32_t)((uint64_t)p->freq * (uint32_t)qms / 1000u);
    const uint32_t per = (want + p->len - 1) / p->len;
    const uint32_t keep = bytes * (per > 2 ? per : 2);
    if (id == 0) {
        const uint32_t q = p_SDL_GetQueuedAudioSize(p->dev);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!g_st.buffers)
            g_st.t0 = now;
        else {
            const uint32_t ms = (uint32_t)((uint64_t)q * 1000u / ((uint64_t)p->freq * (uint32_t)p->channels * 2u));
            if (ms < g_st.min_ms)
                g_st.min_ms = ms;
            g_st.starved += q == 0;
            g_st.low += q > 0 && q < keep / 4;
        }
        g_st.t1 = now;
        g_st.buffers++;
        g_st.frames += p->len;
        dump_write(p, p->mix, bytes);
    }
    p_SDL_QueueAudio(p->dev, p->mix, bytes);
    struct timespec ts = {0, 1000000};
    while (p_SDL_GetQueuedAudioSize(p->dev) > keep)
        nanosleep(&ts, NULL);
    output_done(p);
    return 0;
}

/* flag bit 0: left (or mono), bit 1: right. */
static int hle_sceAudioOutSetVolume(int id, int flag, const int *vol)
{
    Port *p = get_port(id);
    if (!p)
        return (int)AUDIO_ERROR_INVALID_PORT;
    if (!vol)
        return 0;
    for (int c = 0; c < 2; c++)
        if (flag & (1 << c)) {
            int v = vol[c];
            p->vol[c] = v < 0 ? 0 : v > AUDIO_VOLUME_MAX ? AUDIO_VOLUME_MAX : v;
        }
    return 0;
}

static int hle_sceAudioOutSetConfig(int id, int len, int freq, int mode)
{
    /* Same limit OpenPort enforces: the mix buffer is sized from len. */
    if (len > 65472)
        return (int)AUDIO_ERROR_INVALID_SIZE;
    pthread_mutex_lock(&g_lock);
    Port *p = get_port(id);
    if (!p) {
        pthread_mutex_unlock(&g_lock);
        return (int)AUDIO_ERROR_INVALID_PORT;
    }
    /* Work out the new shape first: a failed allocation must leave the port
     * exactly as it was, or Output would use the old buffer with the new
     * length. */
    const uint32_t nlen = len > 0 ? (uint32_t)len : p->len;
    const uint32_t nfreq = freq > 0 ? (uint32_t)freq : p->freq;
    const int nch = mode >= 0 ? (mode == AUDIO_MODE_MONO ? 1 : 2) : p->channels;
    if (nlen == p->len && nfreq == p->freq && nch == p->channels) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    port_wait_idle(p);
    int16_t *mix = malloc((size_t)nlen * (size_t)nch * sizeof(int16_t));
    if (!mix) {
        fprintf(stderr, "[dcrt] audio: port %d: no memory for %u samples\n", id, nlen);
        pthread_mutex_unlock(&g_lock);
        return (int)AUDIO_ERROR_INVALID_SIZE;
    }
    free(p->mix);
    p->mix = mix;
    p->len = nlen;
    p->freq = nfreq;
    p->channels = nch;
    close_device(p);
    open_device(p, id);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* type 0: len, 1: freq, 2: mode. */
static int hle_sceAudioOutGetConfig(int id, int type)
{
    Port *p = get_port(id);
    if (!p)
        return (int)AUDIO_ERROR_INVALID_PORT;
    switch (type) {
    case 0: return (int)p->len;
    case 1: return (int)p->freq;
    case 2: return p->channels == 1 ? AUDIO_MODE_MONO : 1;
    default: return (int)AUDIO_ERROR_INVALID_SIZE;
    }
}

static int hle_sceAudioOutGetRestSample(int id)
{
    Port *p = get_port(id);
    if (!p)
        return (int)AUDIO_ERROR_INVALID_PORT;
    if (!p->dev)
        return 0;
    return (int)(p_SDL_GetQueuedAudioSize(p->dev) / ((uint32_t)p->channels * sizeof(int16_t)));
}

/* Every port type is available. */
static int hle_sceAudioOutGetAdopt(int type) { return 1; }

static int hle_ok(void) { return 0; }

const HleNamed hle_audio_table[] = {
    HLE("SceAudio", sceAudioOutOpenPort),
    HLE("SceAudio", sceAudioOutReleasePort),
    HLE("SceAudio", sceAudioOutOutput),
    HLE("SceAudio", sceAudioOutSetVolume),
    HLE("SceAudio", sceAudioOutSetConfig),
    HLE("SceAudio", sceAudioOutGetConfig),
    HLE("SceAudio", sceAudioOutGetRestSample),
    HLE("SceAudio", sceAudioOutGetAdopt),
    HLE_AS("SceAudio", "sceAudioOutSetAlcMode", hle_ok),
};
const unsigned hle_audio_count = sizeof(hle_audio_table) / sizeof(hle_audio_table[0]);
