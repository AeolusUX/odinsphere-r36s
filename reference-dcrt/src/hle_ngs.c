/* SPDX-License-Identifier: GPL-3.0-or-later
 * NGS, the Vita's voice mixing engine, in software. Behaviour follows
 * Vita3K's ngs (Copyright (C) Vita3K team).
 *
 * What is done:
 *   - racks of voices with Vita3K's module lists per voice definition,
 *   - the player module: 16-bit PCM and HE-ADPCM, mono or stereo, up to
 *     four chained or looping buffers, its callbacks (end of data, swapped
 *     buffer, looped buffer), playback frequency and scalar (linear
 *     resampling),
 *   - patches with 2x2 volume matrices, voices processed in patch order,
 *   - the master buss, whose output module state is the mixed 16-bit PCM
 *     the game reads with sceNgsVoiceGetStateData and plays itself.
 * Effects (reverb, delay, distortion, EQ, envelope, filters, ...) pass the
 * sound through unchanged. ATRAC9 voices are decoded with LibAtrac9
 * (MIT, Alex Barney), a superframe at a time.
 *
 * All objects live in our memory; handles are their addresses. One
 * recursive lock covers every call. Update runs the game's callbacks on
 * its own thread with the lock released, like Vita3K, so a callback that
 * waits on a game lock held by a thread that is calling NGS can't
 * deadlock.
 *
 * DCRT_NGS=0 turns mixing off (silence), DCRT_NGS_LOG=1 logs voice events,
 * DCRT_NGS_LIMITER=0 hard-clips the master output instead of limiting it.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hevag_table.h"
#include "hle.h"
#include "../third_party/libatrac9/libatrac9.h"

#define NGS_OK 0
#define NGS_ERROR 0x804A0001
#define NGS_ERROR_INVALID_ARG 0x804A0002
#define NGS_ERROR_INVALID_STATE 0x804A0010
#define NGS_ERROR_PATCH_NOT_AVAIL 0x804A000E

enum {
    BUSS_MASTER = 0, BUSS_COMPRESSOR, BUSS_SIDE_CHAIN_COMPRESSOR, BUSS_DELAY,
    BUSS_DISTORTION, BUSS_ENVELOPE, BUSS_EQUALIZATION, BUSS_MIXER, BUSS_PAUSER,
    BUSS_PITCH_SHIFT, BUSS_REVERB, BUSS_SAS_EMULATION, BUSS_SIMPLE, BUSS_ATRAC9,
    BUSS_SIMPLE_ATRAC9, BUSS_SCREAM, BUSS_SCREAM_ATRAC9, BUSS_NORMAL_PLAYER,
    BUSS_MAX
};

/* Module ids. */
#define M_PLAYER 0x5CE6
#define M_ATRAC9 0x5CAA
#define M_INMIX 0x5CE0
#define M_OUTPUT 0x5CE1 /* ours: Vita3K's output module has id 0 */
#define M_GENERATOR 0x5CE2
#define M_MIXER 0x5CE9
#define M_EQ 0x5CEC
#define M_ENVELOPE 0x5CE7
#define M_DISTORTION 0x5CE4
#define M_FILTER 0x5CEB
#define M_PAUSER 0x5CEA
#define M_COMPRESSOR 0x5CE3
#define M_DELAY 0x5CE5
#define M_PITCH 0x5CED
#define M_REVERB 0x5CEE

#define MAX_MODULES 10
#define MAX_OUTPUTS 4
#define PARAM_BYTES 512 /* bigger than any module's parameters */

typedef struct {
    uint32_t type;
    uint32_t output_count;
} VoiceDef;

typedef struct Voice Voice;
typedef struct Rack Rack;
typedef struct System System;

typedef struct {
    int32_t output_index;
    int32_t sub_index; /* -1: removed */
    int32_t dest_index;
    Voice *dest;
    Voice *source;
    float vol[2][2];
} Patch;

/* SceNgsPlayerParams, 84 bytes after the 8-byte descriptor. */
typedef struct {
    uint32_t buffer;
    int32_t bytes;
    int16_t loop_count;
    int16_t next;
} PlayerBuffer;

typedef struct {
    uint32_t id, size;
    PlayerBuffer buf[4];
    float frequency;
    float scalar;
    int32_t lead_in;
    int32_t limit;
    int32_t start_bytes;
    int8_t channels;
    int8_t channel_map[2];
    int8_t type; /* 0 PCM, 1 HE-ADPCM */
    int8_t res;
    int8_t start_buffer;
    int8_t pad[2];
} PlayerParams;

/* SceNgsAT9Params, 96 bytes. */
typedef struct {
    uint32_t buffer;
    int32_t bytes;
    int16_t loop_count;
    int16_t next;
    int16_t discard_start;
    int16_t discard_end;
} At9Buffer;

typedef struct {
    uint32_t id, size;
    At9Buffer buf[4];
    float frequency;
    float scalar;
    int32_t lead_in;
    int32_t limit;
    int8_t channels;
    int8_t channel_map[2];
    int8_t reserved;
    uint32_t config;
} At9Params;

/* SceNgsPlayerStates (and SceNgsAT9States, the same) */
typedef struct {
    int32_t pos;
    int32_t buffer;
    int32_t samples_since_key_on;
    int32_t bytes_since_key_on;
    int32_t samples_total;
    int32_t bytes_total;
} PlayerState;

typedef struct {
    uint32_t id;
    uint8_t params[PARAM_BYTES];  /* what the game writes */
    uint8_t shadow[PARAM_BYTES];  /* copy used while the game holds the lock */
    int locked;
    int bypassed;
    uint32_t callback, user_data;
    PlayerState pstate;
    /* player internals */
    int loops_done;
    float cur[2], prev[2];
    double frac;
    int primed;
    int16_t adpcm_out[28 * 2];
    int adpcm_have, adpcm_used;
    int32_t hist[2][4];
    /* ATRAC9 internals: decoder, one decoded superframe, and the bytes of
     * a superframe that spans two buffers */
    void *at9;
    uint32_t at9_config;
    Atrac9CodecInfo at9_info;
    int16_t *at9_pcm;
    int at9_have, at9_used, at9_ch;
    uint8_t *at9_stage;
    int at9_staged;
} Module;

enum { V_AVAILABLE, V_ACTIVE, V_FINALIZING };

struct Voice {
    Rack *rack;
    int state;
    int paused;
    int keyed_off;
    uint32_t frame_count;
    Module mod[MAX_MODULES];
    Patch **patches[MAX_OUTPUTS]; /* [output][sub] */
    float *input;  /* granularity stereo frames, mixed from patches */
    float *product; /* this update's output */
    int has_product;
    int queued;
    int order;
    uint32_t finished_cb, finished_ud;
    int16_t *master_out; /* master buss: granularity stereo s16 */
    float lim_gain;      /* master buss limiter gain, 0 = not started */
};

struct Rack {
    System *sys;
    const VoiceDef *def;
    int nmods;
    uint32_t mods[MAX_MODULES];
    int channels;
    int patches_per_output;
    int count;
    Voice *voices;
};

struct System {
    int granularity;
    int rate;
    Rack **racks;
    int nracks, cap;
};

_Static_assert(sizeof(PlayerParams) == 84, "SceNgsPlayerParams layout");
_Static_assert(sizeof(At9Params) == 96, "SceNgsAT9Params layout");

static VoiceDef g_defs[BUSS_MAX];
/* Bumped when a rack goes away; an update that sees it change after a
 * callback stops, since its voice list may point at freed voices. */
static unsigned g_generation;
static pthread_mutex_t g_lock;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_log;
static int g_off;
static int g_hardclip; /* DCRT_NGS_LIMITER=0: clip the master buss as before */

static void init_once(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_lock, &a);
    for (int i = 0; i < BUSS_MAX; i++) {
        g_defs[i].type = (uint32_t)i;
        g_defs[i].output_count = 1;
    }
    g_defs[BUSS_SIMPLE].output_count = 2;
    g_defs[BUSS_SIMPLE_ATRAC9].output_count = 2;
    g_defs[BUSS_SCREAM].output_count = 2;
    g_defs[BUSS_SCREAM_ATRAC9].output_count = 2;
    g_defs[BUSS_ATRAC9].output_count = 4;
    g_defs[BUSS_NORMAL_PLAYER].output_count = 4;
    const char *e = getenv("DCRT_NGS_LOG");
    g_log = e && *e && *e != '0';
    e = getenv("DCRT_NGS");
    g_off = e && *e == '0';
    e = getenv("DCRT_NGS_LIMITER");
    g_hardclip = e && *e == '0';
}

static void lock(void)
{
    pthread_once(&g_once, init_once);
    pthread_mutex_lock(&g_lock);
}

static void unlock(void) { pthread_mutex_unlock(&g_lock); }

/* Module lists from Vita3K's definitions.cpp. */
static int modules_for(uint32_t type, uint32_t *m)
{
    static const uint32_t player_full[] = {M_PLAYER, M_GENERATOR, M_MIXER, M_EQ, M_ENVELOPE,
                                           M_DISTORTION, M_EQ, M_EQ, M_EQ, M_EQ};
    static const uint32_t at9_full[] = {M_ATRAC9, M_GENERATOR, M_MIXER, M_EQ, M_ENVELOPE,
                                        M_DISTORTION, M_EQ, M_EQ, M_EQ, M_EQ};
    const uint32_t *src = NULL;
    int n = 0;
    uint32_t tmp[6];
    switch (type) {
    case BUSS_MASTER: tmp[0] = M_INMIX; tmp[1] = M_OUTPUT; n = 2; break;
    case BUSS_COMPRESSOR: tmp[0] = M_INMIX; tmp[1] = M_COMPRESSOR; n = 2; break;
    case BUSS_SIDE_CHAIN_COMPRESSOR: tmp[0] = M_INMIX; tmp[1] = M_INMIX; tmp[2] = M_COMPRESSOR; n = 3; break;
    case BUSS_DELAY: tmp[0] = M_INMIX; tmp[1] = M_DELAY; n = 2; break;
    case BUSS_DISTORTION: tmp[0] = M_INMIX; tmp[1] = M_DISTORTION; n = 2; break;
    case BUSS_ENVELOPE: tmp[0] = M_INMIX; tmp[1] = M_ENVELOPE; n = 2; break;
    case BUSS_EQUALIZATION: tmp[0] = M_INMIX; tmp[1] = M_EQ; n = 2; break;
    case BUSS_MIXER: tmp[0] = M_INMIX; n = 1; break;
    case BUSS_PAUSER: tmp[0] = M_INMIX; tmp[1] = M_PAUSER; n = 2; break;
    case BUSS_PITCH_SHIFT: tmp[0] = M_INMIX; tmp[1] = M_PITCH; n = 2; break;
    case BUSS_REVERB: tmp[0] = M_INMIX; tmp[1] = M_REVERB; n = 2; break;
    case BUSS_SAS_EMULATION: tmp[0] = M_PLAYER; tmp[1] = M_ENVELOPE; n = 2; break;
    case BUSS_SIMPLE:
    case BUSS_SCREAM:
        tmp[0] = M_PLAYER; tmp[1] = M_EQ; tmp[2] = M_ENVELOPE; tmp[3] = M_PAUSER;
        tmp[4] = M_FILTER; tmp[5] = M_FILTER; n = 6;
        break;
    case BUSS_SIMPLE_ATRAC9:
    case BUSS_SCREAM_ATRAC9:
        tmp[0] = M_ATRAC9; tmp[1] = M_EQ; tmp[2] = M_ENVELOPE; tmp[3] = M_PAUSER;
        tmp[4] = M_FILTER; tmp[5] = M_FILTER; n = 6;
        break;
    case BUSS_ATRAC9: src = at9_full; n = 10; break;
    case BUSS_NORMAL_PLAYER: src = player_full; n = 10; break;
    default: return 0;
    }
    memcpy(m, src ? src : tmp, (size_t)n * sizeof(uint32_t));
    return n;
}

static const VoiceDef *get_def(uint32_t ptr)
{
    const VoiceDef *d = (const VoiceDef *)(uintptr_t)ptr;
    if (d < g_defs || d >= g_defs + BUSS_MAX)
        return NULL;
    return d;
}

static const char *def_name(uint32_t t)
{
    static const char *names[BUSS_MAX] = {
        "master", "compressor", "side chain compressor", "delay", "distortion", "envelope",
        "eq", "mixer", "pauser", "pitch shift", "reverb", "sas", "simple", "atrac9",
        "simple atrac9", "scream", "scream atrac9", "player (template 1)"};
    return t < BUSS_MAX ? names[t] : "?";
}

#define VOICEDEF(fn, type) \
    static const void *hle_##fn(void) { pthread_once(&g_once, init_once); return &g_defs[type]; }
VOICEDEF(sceNgsVoiceDefGetAtrac9Voice, BUSS_ATRAC9)
VOICEDEF(sceNgsVoiceDefGetTemplate1, BUSS_NORMAL_PLAYER)
VOICEDEF(sceNgsVoiceDefGetMasterBuss, BUSS_MASTER)
VOICEDEF(sceNgsVoiceDefGetReverbBuss, BUSS_REVERB)
VOICEDEF(sceNgsVoiceDefGetDelayBuss, BUSS_DELAY)
VOICEDEF(sceNgsVoiceDefGetDistortionBuss, BUSS_DISTORTION)
VOICEDEF(sceNgsVoiceDefGetSimpleVoice, BUSS_SIMPLE)
VOICEDEF(sceNgsVoiceDefGetMixerBuss, BUSS_MIXER)
VOICEDEF(sceNgsVoiceDefGetCompressorBuss, BUSS_COMPRESSOR)
VOICEDEF(sceNgsVoiceDefGetEqBuss, BUSS_EQUALIZATION)

static int hle_ok(void) { return 0; }

/* ---- system ------------------------------------------------------------ */

/* SceNgsSystemInitParams: max_racks, max_voices, granularity, sample_rate,
 * max_modules. */
static int hle_sceNgsSystemGetRequiredMemorySize(const int32_t *p, uint32_t *size)
{
    if (!p || !size)
        return (int)NGS_ERROR_INVALID_ARG;
    static int logged;
    if (logged++ < 2)
        fprintf(stderr, "[dcrt] ngs: system params racks %d voices %d granularity %d rate %d modules %d\n",
                p[0], p[1], p[2], p[3], p[4]);
    /* CRI Atom gives NGS a fixed work area and fails its setup if the
     * system needs more than 0x1FF0 bytes. Our system lives elsewhere. */
    *size = 0x1000;
    return 0;
}

static int hle_sceNgsSystemInit(void *mem, uint32_t size, const int32_t *p, uint32_t *handle)
{
    if (!p || !handle)
        return (int)NGS_ERROR_INVALID_ARG;
    pthread_once(&g_once, init_once);
    System *s = calloc(1, sizeof(*s));
    if (!s)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    s->granularity = p[2] > 0 ? p[2] : 256;
    s->rate = p[3] > 0 ? p[3] : 48000;
    *handle = (uint32_t)(uintptr_t)s;
    return 0;
}

static void free_rack(Rack *r)
{
    for (int i = 0; i < r->count; i++) {
        Voice *v = &r->voices[i];
        for (int o = 0; o < MAX_OUTPUTS; o++) {
            if (!v->patches[o])
                continue;
            for (int k = 0; k < r->patches_per_output; k++)
                free(v->patches[o][k]);
            free(v->patches[o]);
        }
        for (int m = 0; m < r->nmods; m++) {
            if (v->mod[m].at9)
                Atrac9ReleaseHandle(v->mod[m].at9);
            free(v->mod[m].at9_pcm);
            free(v->mod[m].at9_stage);
        }
        free(v->input);
        free(v->product);
        free(v->master_out);
    }
    free(r->voices);
    free(r);
}

static void remove_rack(System *s, Rack *r)
{
    for (int i = 0; i < s->nracks; i++)
        if (s->racks[i] == r) {
            s->racks[i] = s->racks[--s->nracks];
            break;
        }
    /* Patches from other racks into this one's voices are left pointing
     * at freed voices; drop them. */
    for (int i = 0; i < s->nracks; i++) {
        Rack *o = s->racks[i];
        for (int j = 0; j < o->count; j++)
            for (int p = 0; p < MAX_OUTPUTS; p++) {
                if (!o->voices[j].patches[p])
                    continue;
                for (int k = 0; k < o->patches_per_output; k++) {
                    Patch *pt = o->voices[j].patches[p][k];
                    if (pt && pt->dest && pt->dest->rack == r) {
                        pt->sub_index = -1;
                        pt->dest = NULL;
                    }
                }
            }
    }
    free_rack(r);
}

static int hle_sceNgsSystemRelease(uint32_t sys)
{
    System *s = (System *)(uintptr_t)sys;
    if (!s)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    /* The update loop may be inside a guest callback with our pointers in
     * hand; bumping the generation is what makes it stop using them. */
    g_generation++;
    for (int i = 0; i < s->nracks; i++)
        free_rack(s->racks[i]);
    free(s->racks);
    free(s);
    unlock();
    return 0;
}

/* ---- racks and voices --------------------------------------------------- */

/* SceNgsRackDescription: definition, voice_count, channels_per_voice,
 * max_patches_per_input, patches_per_output, user_data. */
static int hle_sceNgsRackGetRequiredMemorySize(uint32_t sys, const int32_t *desc, uint32_t *size)
{
    if (!size)
        return (int)NGS_ERROR_INVALID_ARG;
    /* Racks are allocated by us; keep the game's work area small. */
    *size = 0x400;
    (void)desc;
    return 0;
}

static int hle_sceNgsRackInit(uint32_t sys, const void *buffer, const int32_t *desc, uint32_t *rack_handle)
{
    System *s = (System *)(uintptr_t)sys;
    if (!s || !desc || !rack_handle)
        return (int)NGS_ERROR_INVALID_ARG;
    const VoiceDef *def = get_def((uint32_t)desc[0]);
    if (!def)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    Rack *r = calloc(1, sizeof(*r));
    if (!r) {
        unlock();
        return SCE_KERNEL_ERROR_NO_MEMORY;
    }
    r->sys = s;
    r->def = def;
    r->nmods = modules_for(def->type, r->mods);
    r->count = desc[1] > 0 ? desc[1] : 1;
    r->channels = desc[2] == 1 ? 1 : 2;
    r->patches_per_output = desc[4] > 0 ? desc[4] : 1;
    r->voices = calloc((size_t)r->count, sizeof(Voice));
    const size_t frames = (size_t)s->granularity * 2;
    for (int i = 0; r->voices && i < r->count; i++) {
        Voice *v = &r->voices[i];
        v->rack = r;
        v->input = calloc(frames, sizeof(float));
        v->product = calloc(frames, sizeof(float));
        if (def->type == BUSS_MASTER)
            v->master_out = calloc(frames, sizeof(int16_t));
        for (uint32_t o = 0; o < def->output_count && o < MAX_OUTPUTS; o++)
            v->patches[o] = calloc((size_t)r->patches_per_output, sizeof(Patch *));
        for (int m = 0; m < r->nmods; m++)
            v->mod[m].id = r->mods[m];
    }
    if (s->nracks == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->racks = realloc(s->racks, (size_t)s->cap * sizeof(Rack *));
    }
    s->racks[s->nracks++] = r;
    unlock();
    fprintf(stderr, "[dcrt] ngs: rack of %d %s voices, %d channels, %d patches per output\n", r->count,
            def_name(def->type), r->channels, r->patches_per_output);
    *rack_handle = (uint32_t)(uintptr_t)r;
    return 0;
}

static int hle_sceNgsRackGetVoiceHandle(uint32_t rack, uint32_t index, uint32_t *voice)
{
    Rack *r = (Rack *)(uintptr_t)rack;
    if (!r || !voice || index >= (uint32_t)r->count)
        return (int)NGS_ERROR_INVALID_ARG;
    *voice = (uint32_t)(uintptr_t)&r->voices[index];
    return 0;
}

static int hle_sceNgsRackRelease(uint32_t rack, uint32_t callback)
{
    Rack *r = (Rack *)(uintptr_t)rack;
    if (!r)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    remove_rack(r->sys, r);
    g_generation++;
    unlock();
    if (callback)
        ((void (*)(uint32_t))(uintptr_t)callback)(rack);
    return 0;
}

static Voice *V(uint32_t h) { return (Voice *)(uintptr_t)h; }

static Module *module_of(Voice *v, uint32_t m)
{
    if (!v || m >= (uint32_t)v->rack->nmods)
        return NULL;
    return &v->mod[m];
}

/* What the module works from: the shadow copy while the game edits. */
static const void *params_of(Module *m) { return m->locked ? m->shadow : m->params; }

/* SceNgsBufferInfo { void *data; SceSize size; } */
static int hle_sceNgsVoiceLockParams(uint32_t voice, uint32_t module, uint32_t id, uint32_t *buffer)
{
    lock();
    Module *m = module_of(V(voice), module);
    if (!m || !buffer) {
        unlock();
        return (int)NGS_ERROR_INVALID_ARG;
    }
    if (!m->locked) {
        memcpy(m->shadow, m->params, PARAM_BYTES);
        m->locked = 1;
    }
    ((uint32_t *)m->params)[0] = id;
    buffer[0] = (uint32_t)(uintptr_t)m->params;
    buffer[1] = PARAM_BYTES;
    unlock();
    return 0;
}

static void player_check_params(Module *m)
{
    PlayerParams *p = (PlayerParams *)m->params;
    const PlayerParams *old = (const PlayerParams *)m->shadow;
    if (isnan(p->scalar) || p->scalar < 0.f || p->scalar > 10.f)
        p->scalar = (old->scalar > 0.f && old->scalar <= 10.f) ? old->scalar : 1.f;
    if (isnan(p->frequency) || p->frequency < 0.f || p->frequency > 192000.f)
        p->frequency = (old->frequency > 0.f && old->frequency <= 192000.f) ? old->frequency : 48000.f;
}

static int hle_sceNgsVoiceUnlockParams(uint32_t voice, uint32_t module)
{
    lock();
    Module *m = module_of(V(voice), module);
    if (!m) {
        unlock();
        return (int)NGS_ERROR_INVALID_ARG;
    }
    if (m->id == M_PLAYER)
        player_check_params(m);
    const int was = m->locked;
    m->locked = 0;
    unlock();
    return was ? 0 : (int)NGS_ERROR;
}

/* SceNgsModuleParamHeader { module_id; channel; } then the parameters,
 * starting with their descriptor { id; size; }. */
static int hle_sceNgsVoiceSetParamsBlock(uint32_t voice, const uint8_t *data, uint32_t size, int32_t *errors)
{
    Voice *v = V(voice);
    if (!v || !data)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    int bad = 0;
    const uint8_t *end = data + size;
    while (data + 16 <= end) {
        const uint32_t module = ((const uint32_t *)data)[0];
        const uint32_t psize = ((const uint32_t *)data)[3];
        Module *m = module_of(v, module);
        if (m && !m->locked && psize <= PARAM_BYTES)
            memcpy(m->params, data + 8, psize);
        else
            bad++;
        data += 8 + (psize ? psize : 8);
    }
    unlock();
    if (errors)
        *errors = bad;
    return bad ? (int)NGS_ERROR : 0;
}

static void player_reset(Voice *v, Module *m)
{
    const PlayerParams *p = params_of(m);
    memset(&m->pstate, 0, sizeof(m->pstate));
    m->pstate.buffer = m->id == M_ATRAC9 ? 0 : p->start_buffer;
    m->pstate.pos = m->id == M_ATRAC9 ? 0 : p->start_bytes;
    m->at9_have = m->at9_used = 0;
    m->at9_staged = 0;
    m->loops_done = 0;
    m->primed = 0;
    m->frac = 0;
    m->adpcm_have = m->adpcm_used = 0;
    memset(m->hist, 0, sizeof(m->hist));
    (void)v;
}

static int hle_sceNgsVoicePlay(uint32_t voice)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    int rc = 0;
    if (v->state != V_AVAILABLE) {
        rc = (int)NGS_ERROR;
    } else {
        v->state = V_ACTIVE;
        v->keyed_off = 0;
        for (int i = 0; i < v->rack->nmods; i++)
            if (v->mod[i].id == M_PLAYER || v->mod[i].id == M_ATRAC9)
                player_reset(v, &v->mod[i]);
        if (g_log)
            fprintf(stderr, "[dcrt] ngs: play %s voice %p\n", def_name(v->rack->def->type), (void *)v);
    }
    unlock();
    return rc;
}

static void stop_voice(Voice *v)
{
    v->state = V_AVAILABLE;
    v->keyed_off = 0;
    v->paused = 0;
}

static int hle_sceNgsVoiceKill(uint32_t voice)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    if (v->state != V_AVAILABLE)
        stop_voice(v);
    unlock();
    return 0;
}

/* Ends the voice at the next update (envelopes are not emulated). */
static int hle_sceNgsVoiceKeyOff(uint32_t voice)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    if (v->state == V_ACTIVE) {
        v->keyed_off = 1;
        v->state = V_FINALIZING;
    }
    unlock();
    return 0;
}

static int hle_sceNgsVoicePause(uint32_t voice)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    const int was = v->paused;
    v->paused = 1;
    unlock();
    return was ? (int)NGS_ERROR_INVALID_STATE : 0;
}

static int hle_sceNgsVoiceResume(uint32_t voice)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    v->paused = 0;
    unlock();
    return 0;
}

static int hle_sceNgsVoiceBypassModule(uint32_t voice, uint32_t module, uint32_t flag)
{
    lock();
    Module *m = module_of(V(voice), module);
    if (m)
        m->bypassed = flag != 0;
    unlock();
    return m ? 0 : (int)NGS_ERROR_INVALID_ARG;
}

static int hle_sceNgsVoiceSetModuleCallback(uint32_t voice, uint32_t module, uint32_t cb, uint32_t ud)
{
    lock();
    Module *m = module_of(V(voice), module);
    if (m) {
        m->callback = cb;
        m->user_data = ud;
    }
    unlock();
    return m ? 0 : (int)NGS_ERROR_INVALID_ARG;
}

static int hle_sceNgsVoiceSetFinishedCallback(uint32_t voice, uint32_t cb, uint32_t ud)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    v->finished_cb = cb;
    v->finished_ud = ud;
    unlock();
    return 0;
}

/* init_flags: 1 routing, 2 preset, 4 callbacks (0 or 7: everything). */
static int hle_sceNgsVoiceInit(uint32_t voice, const void *preset, uint32_t flags)
{
    Voice *v = V(voice);
    if (!v)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    if (v->state == V_ACTIVE) {
        unlock();
        return (int)NGS_ERROR_INVALID_STATE;
    }
    if (flags == 0 || flags == 7)
        v->state = V_AVAILABLE;
    if (flags & 1)
        for (int o = 0; o < MAX_OUTPUTS; o++)
            for (int k = 0; v->patches[o] && k < v->rack->patches_per_output; k++)
                if (v->patches[o][k])
                    v->patches[o][k]->sub_index = -1;
    if (flags & 4)
        for (int i = 0; i < v->rack->nmods; i++)
            v->mod[i].callback = 0;
    unlock();
    (void)preset;
    return 0;
}

static uint32_t voice_state_flags(const Voice *v)
{
    uint32_t s = v->state == V_ACTIVE ? 1u : v->state == V_FINALIZING ? 4u : 0u;
    if (v->paused)
        s |= 1u << 5;
    if (v->keyed_off)
        s |= 1u << 6;
    return s;
}

/* SceNgsVoiceInfo: voice_state, num_modules, num_inputs, num_outputs,
 * num_patches_per_output, update_passed. */
static int hle_sceNgsVoiceGetInfo(uint32_t voice, uint32_t *info)
{
    Voice *v = V(voice);
    if (!v || !info)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    info[0] = voice_state_flags(v);
    info[1] = (uint32_t)v->rack->nmods;
    info[2] = 1;
    info[3] = v->rack->def->output_count;
    info[4] = (uint32_t)v->rack->patches_per_output;
    info[5] = v->frame_count;
    unlock();
    return 0;
}

static int hle_sceNgsVoiceGetStateData(uint32_t voice, uint32_t module, void *mem, uint32_t size)
{
    Voice *v = V(voice);
    lock();
    Module *m = module_of(v, module);
    if (!m) {
        unlock();
        return (int)NGS_ERROR_INVALID_ARG;
    }
    if (mem) {
        memset(mem, 0, size);
        if (m->id == M_PLAYER || m->id == M_ATRAC9) {
            memcpy(mem, &m->pstate, size < sizeof(m->pstate) ? size : sizeof(m->pstate));
        } else if (m->id == M_OUTPUT && v->master_out) {
            const uint32_t n = (uint32_t)v->rack->sys->granularity * 2 * sizeof(int16_t);
            memcpy(mem, v->master_out, size < n ? size : n);
        }
    }
    unlock();
    return 0;
}

static int hle_sceNgsVoiceGetModuleBypass(uint32_t voice, uint32_t module, uint32_t *flag)
{
    lock();
    Module *m = module_of(V(voice), module);
    if (m && flag)
        *flag = m->bypassed ? 2 : 0;
    unlock();
    return m ? 0 : (int)NGS_ERROR_INVALID_ARG;
}

static int hle_sceNgsVoiceGetParamsOutOfRange(uint32_t voice, uint32_t module, char *msg)
{
    if (msg)
        msg[0] = 0;
    return 0;
}

/* ---- patches ------------------------------------------------------------ */

/* SceNgsPatchSetupInfo: source, output_index, output_subindex, dest,
 * dest_input_index. */
static int hle_sceNgsPatchCreateRouting(const uint32_t *info, uint32_t *handle)
{
    if (!info || !handle)
        return (int)NGS_ERROR_INVALID_ARG;
    Voice *src = V(info[0]), *dst = V(info[3]);
    const int out = (int)info[1];
    int sub = (int)info[2];
    if (!src || !dst)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    if (out < 0 || out >= MAX_OUTPUTS || !src->patches[out]) {
        unlock();
        return (int)NGS_ERROR;
    }
    Patch **slots = src->patches[out];
    const int n = src->rack->patches_per_output;
    if (sub == -1)
        for (int i = 0; i < n; i++)
            if (!slots[i] || slots[i]->sub_index == -1) {
                sub = i;
                break;
            }
    if (sub < 0 || sub >= n || (slots[sub] && slots[sub]->sub_index != -1)) {
        unlock();
        return (int)NGS_ERROR;
    }
    if (!slots[sub])
        slots[sub] = calloc(1, sizeof(Patch));
    Patch *p = slots[sub];
    memset(p, 0, sizeof(*p));
    p->output_index = out;
    p->sub_index = sub;
    p->dest_index = (int)info[4];
    p->dest = dst;
    p->source = src;
    unlock();
    *handle = (uint32_t)(uintptr_t)p;
    return 0;
}

static int hle_sceNgsPatchRemoveRouting(uint32_t patch)
{
    Patch *p = (Patch *)(uintptr_t)patch;
    if (!p)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    p->sub_index = -1;
    unlock();
    return 0;
}

/* SceNgsPatchAudioPropInfo { out_channels; in_channels; matrix[2][2] },
 * SceNgsPatchDeliveryInfo { source; output_index; output_subindex; dest;
 * input_index }. */
static int hle_sceNgsPatchGetInfo(uint32_t patch, uint32_t *prop, uint32_t *deli)
{
    Patch *p = (Patch *)(uintptr_t)patch;
    if (!p || !p->source || !p->dest)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    if (prop) {
        prop[0] = (uint32_t)p->source->rack->channels;
        prop[1] = (uint32_t)p->dest->rack->channels;
        memcpy(prop + 2, p->vol, sizeof(p->vol));
    }
    if (deli) {
        deli[0] = (uint32_t)(uintptr_t)p->source;
        deli[1] = (uint32_t)p->output_index;
        deli[2] = (uint32_t)p->sub_index;
        deli[3] = (uint32_t)(uintptr_t)p->dest;
        deli[4] = (uint32_t)p->dest_index;
    }
    unlock();
    return 0;
}

static int hle_sceNgsVoicePatchSetVolumesMatrix(uint32_t patch, const float *matrix)
{
    Patch *p = (Patch *)(uintptr_t)patch;
    if (!p || !matrix || p->sub_index == -1)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    memcpy(p->vol, matrix, sizeof(p->vol));
    unlock();
    return 0;
}

static int hle_sceNgsVoicePatchSetVolume(uint32_t patch, int32_t out_ch, int32_t in_ch, float vol)
{
    Patch *p = (Patch *)(uintptr_t)patch;
    if (!p || p->sub_index == -1 || out_ch < 0 || out_ch > 1 || in_ch < 0 || in_ch > 1)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    p->vol[out_ch][in_ch] = vol;
    unlock();
    return 0;
}

static int hle_sceNgsVoicePatchSetVolumes(uint32_t patch, int32_t out_ch, const float *vols, int32_t n)
{
    Patch *p = (Patch *)(uintptr_t)patch;
    if (!p || !vols || p->sub_index == -1 || out_ch < 0 || out_ch > 1)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    for (int i = 0; i < n && i < 2; i++)
        p->vol[out_ch][i] = vols[i];
    unlock();
    return 0;
}

static int hle_sceNgsVoiceGetOutputPatch(uint32_t voice, int32_t out, int32_t sub, uint32_t *patch)
{
    Voice *v = V(voice);
    if (!v || !patch || out < 0 || sub < 0 || out >= MAX_OUTPUTS || !v->patches[out] ||
        sub >= v->rack->patches_per_output)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    Patch *p = v->patches[out][sub];
    unlock();
    if (!p || p->sub_index == -1) {
        *patch = 0;
        return (int)NGS_ERROR_PATCH_NOT_AVAIL;
    }
    *patch = (uint32_t)(uintptr_t)p;
    return 0;
}

static int hle_sceNgsModuleGetNumPresets(uint32_t sys, uint32_t module, uint32_t *num)
{
    if (num)
        *num = 0;
    return 0;
}

/* ---- mixing ------------------------------------------------------------- */

enum { CB_END_OF_DATA = 0, CB_SWAPPED_BUFFER = 1, CB_LOOPED_BUFFER = 2 };

/* SceNgsCallbackInfo: voice, rack, module_id, reason, reason_2, ptr,
 * user_data. Runs the game's function on this thread. */
static void invoke(Voice *v, uint32_t cb, uint32_t ud, uint32_t module_id, uint32_t reason, uint32_t reason2,
                   uint32_t ptr)
{
    if (!cb)
        return;
    uint32_t info[7] = {(uint32_t)(uintptr_t)v, (uint32_t)(uintptr_t)v->rack, module_id, reason, reason2, ptr, ud};
    if (g_log)
        fprintf(stderr, "[dcrt] ngs: callback %#x reason %u/%u voice %p\n", cb, reason, reason2, (void *)v);
    unlock();
    ((void (*)(const uint32_t *))(uintptr_t)cb)(info);
    lock();
}

static int valid_buffer(const PlayerParams *p, int i)
{
    return i >= 0 && i < 4 && p->buf[i].buffer && p->buf[i].bytes > 0;
}

static void adpcm_decode(Module *m, const uint8_t *src, int channels)
{
    for (int ch = 0; ch < channels; ch++) {
        const uint8_t *f = src + 16 * ch;
        int coef = ((f[0] >> 4) & 0xF) | (f[1] & 0xF0);
        const int shift = 20 - (f[0] & 0xF);
        const int flag = f[1] & 0xF;
        if (coef > 127)
            coef = 0;
        int32_t *h = m->hist[ch];
        for (int j = 0; j < 28; j++) {
            int32_t s = 0;
            if (flag < 7) {
                const uint8_t nib = f[2 + j / 2];
                int n = (j & 1) ? (nib >> 4) : (nib & 0xF);
                if (n >= 8)
                    n -= 16;
                s = n << shift;
                s += (h[0] * hevag_coefs[coef][0] + h[1] * hevag_coefs[coef][1] + h[2] * hevag_coefs[coef][2] +
                      h[3] * hevag_coefs[coef][3]) >> 5;
                s >>= 8;
            }
            m->adpcm_out[j * channels + ch] = (int16_t)(s < -32768 ? -32768 : s > 32767 ? 32767 : s);
            h[3] = h[2];
            h[2] = h[1];
            h[1] = h[0];
            h[0] = s;
        }
    }
    m->adpcm_have = 28;
    m->adpcm_used = 0;
}

/* Next source frame (stereo floats). 0 when the voice has run out. */
static int player_fetch(Voice *v, Module *m, float out[2])
{
    for (int guard = 0; guard < 16; guard++) {
        const PlayerParams *p = params_of(m);
        const int ch = p->channels == 1 ? 1 : 2;
        PlayerState *st = &m->pstate;
        if (p->type == 1 && m->adpcm_used < m->adpcm_have) {
            const int16_t *s = &m->adpcm_out[m->adpcm_used++ * ch];
            out[0] = s[0] / 32768.f;
            out[1] = s[ch - 1] / 32768.f;
            return 1;
        }
        if (!valid_buffer(p, st->buffer)) {
            const int next = st->buffer >= 0 && st->buffer < 4 ? p->buf[st->buffer].next : -1;
            if (st->buffer >= 0 && valid_buffer(p, next)) {
                st->buffer = next;
                st->pos = 0;
                m->loops_done = 0;
                continue;
            }
            return 0;
        }
        const PlayerBuffer *b = &p->buf[st->buffer];
        const int frame_bytes = p->type == 1 ? 16 * ch : 2 * ch;
        if (st->pos + frame_bytes > b->bytes) {
            const int prev = st->buffer;
            st->pos = 0;
            m->loops_done++;
            if (b->loop_count != -1 && m->loops_done > b->loop_count) {
                st->buffer = b->next;
                m->loops_done = 0;
                if (!valid_buffer(p, st->buffer)) {
                    invoke(v, m->callback, m->user_data, M_PLAYER, CB_END_OF_DATA, 0, 0);
                    return 0;
                }
                invoke(v, m->callback, m->user_data, M_PLAYER, CB_SWAPPED_BUFFER, (uint32_t)prev,
                       p->buf[st->buffer].buffer);
            } else {
                invoke(v, m->callback, m->user_data, M_PLAYER, CB_LOOPED_BUFFER, (uint32_t)m->loops_done, b->buffer);
            }
            continue;
        }
        const uint8_t *src = (const uint8_t *)(uintptr_t)b->buffer + st->pos;
        st->pos += frame_bytes;
        st->bytes_since_key_on += frame_bytes;
        st->bytes_total += frame_bytes;
        if (p->type == 1) {
            adpcm_decode(m, src, ch);
            continue;
        }
        int16_t s0, s1;
        memcpy(&s0, src, 2);
        memcpy(&s1, src + 2 * (ch - 1), 2);
        out[0] = s0 / 32768.f;
        out[1] = s1 / 32768.f;
        return 1;
    }
    return 0;
}


enum { AT9_END_OF_DATA = 0, AT9_SWAPPED_BUFFER = 1, AT9_DECODE_ERROR = 3, AT9_LOOPED_BUFFER = 4 };

static int at9_valid(const At9Params *p, int i)
{
    return i >= 0 && i < 4 && p->buf[i].buffer && p->buf[i].bytes > 0;
}

/* Makes sure the decoder matches the voice's configuration. */
static int at9_setup(Module *m, uint32_t config)
{
    if (m->at9 && m->at9_config == config)
        return 1;
    if (!m->at9)
        m->at9 = Atrac9GetHandle();
    if (!m->at9)
        return 0;
    unsigned char cfg[4];
    memcpy(cfg, &config, 4);
    if (Atrac9InitDecoder(m->at9, cfg) != 0 || Atrac9GetCodecInfo(m->at9, &m->at9_info) != 0) {
        static int logged;
        if (logged++ < 4)
            fprintf(stderr, "[dcrt] ngs: atrac9 config %08x not usable\n", config);
        m->at9_config = ~config;
        return 0;
    }
    m->at9_config = config;
    m->at9_ch = m->at9_info.channels;
    free(m->at9_pcm);
    m->at9_pcm = malloc((size_t)m->at9_info.framesInSuperframe * (size_t)m->at9_info.frameSamples *
                        (size_t)m->at9_ch * sizeof(int16_t));
    free(m->at9_stage);
    m->at9_stage = malloc((size_t)m->at9_info.superframeSize);
    m->at9_have = m->at9_used = m->at9_staged = 0;
    static int logged;
    if (logged++ < 4)
        fprintf(stderr, "[dcrt] ngs: atrac9 %d channels, %d Hz, superframe %d bytes, %d frames of %d samples\n",
                m->at9_ch, m->at9_info.samplingRate, m->at9_info.superframeSize, m->at9_info.framesInSuperframe,
                m->at9_info.frameSamples);
    return m->at9_pcm && m->at9_stage;
}

/* Decodes one superframe from src into at9_pcm. */
static int at9_decode(Voice *v, Module *m, const uint8_t *src, int skip_start, int skip_end)
{
    const int fs = m->at9_info.frameSamples, ch = m->at9_ch;
    int16_t *out = m->at9_pcm;
    for (int f = 0; f < m->at9_info.framesInSuperframe; f++) {
        int used = 0;
        if (Atrac9Decode(m->at9, src, out + (size_t)f * fs * ch, &used) != 0 || used <= 0) {
            static int logged;
            if (logged++ < 8)
                fprintf(stderr, "[dcrt] ngs: atrac9 decode error in voice %p\n", (void *)v);
            memset(out, 0, (size_t)m->at9_info.framesInSuperframe * fs * ch * sizeof(int16_t));
            break;
        }
        src += used;
    }
    const int total = m->at9_info.framesInSuperframe * fs;
    m->at9_used = skip_start < total ? skip_start : total;
    m->at9_have = total - (skip_end < total ? skip_end : total);
    if (m->at9_have < m->at9_used)
        m->at9_have = m->at9_used;
    return 1;
}

/* Next source frame of an ATRAC9 voice. 0 when it has run out. */
static int at9_fetch(Voice *v, Module *m, float out[2])
{
    for (int guard = 0; guard < 16; guard++) {
        if (m->at9_used < m->at9_have) {
            const int16_t *s = &m->at9_pcm[(size_t)m->at9_used++ * m->at9_ch];
            out[0] = s[0] / 32768.f;
            out[1] = s[m->at9_ch - 1] / 32768.f;
            return 1;
        }
        const At9Params *p = params_of(m);
        PlayerState *st = &m->pstate;
        if (!at9_valid(p, st->buffer))
            return 0;
        if (!at9_setup(m, p->config))
            return 0;
        const At9Buffer *b = &p->buf[st->buffer];
        const int sf = m->at9_info.superframeSize;
        if (st->pos >= b->bytes) {
            const int prev = st->buffer;
            st->pos = 0;
            m->loops_done++;
            if (b->loop_count != -1 && m->loops_done > b->loop_count) {
                st->buffer = b->next;
                m->loops_done = 0;
                if (!at9_valid(p, st->buffer)) {
                    invoke(v, m->callback, m->user_data, M_ATRAC9, AT9_END_OF_DATA, 0, 0);
                    return 0;
                }
                invoke(v, m->callback, m->user_data, M_ATRAC9, AT9_SWAPPED_BUFFER, (uint32_t)prev,
                       p->buf[st->buffer].buffer);
            } else {
                invoke(v, m->callback, m->user_data, M_ATRAC9, AT9_LOOPED_BUFFER, (uint32_t)m->loops_done,
                       b->buffer);
            }
            continue;
        }
        const uint8_t *src = (const uint8_t *)(uintptr_t)b->buffer + st->pos;
        const int left = b->bytes - st->pos;
        /* Some games hand over whole files: skip the RIFF header. */
        if (st->pos == 0 && !m->at9_staged && left >= 12 && !memcmp(src, "RIFF", 4) && !memcmp(src + 8, "WAVE", 4)) {
            int off = 12;
            while (off + 8 <= left && memcmp(src + off, "data", 4)) {
                int32_t len;
                memcpy(&len, src + off + 4, 4);
                off += 8 + len;
            }
            st->pos = off + 8;
            continue;
        }
        if (m->at9_staged || left < sf) {
            /* A superframe that spans two buffers. */
            const int n = left < sf - m->at9_staged ? left : sf - m->at9_staged;
            memcpy(m->at9_stage + m->at9_staged, src, (size_t)n);
            m->at9_staged += n;
            st->pos += n;
            if (m->at9_staged < sf)
                continue;
            m->at9_staged = 0;
            at9_decode(v, m, m->at9_stage, 0, 0);
        } else {
            const int per = m->at9_info.framesInSuperframe * m->at9_info.frameSamples;
            const int index = st->pos / sf * per;
            const int after = (left / sf - 1) * per;
            const int skip_start = b->discard_start > index ? b->discard_start - index : 0;
            const int skip_end = b->discard_end > after ? b->discard_end - after : 0;
            at9_decode(v, m, src, skip_start, skip_end);
            st->pos += sf;
        }
        st->bytes_since_key_on += sf;
        st->bytes_total += sf;
    }
    return 0;
}

/* Fills v->product from a player or ATRAC9 module; 1 when the voice has
 * finished. gen is the generation the caller captured: a buffer callback can
 * release this rack, which frees v and m and bumps g_generation, so the
 * caller's pointers must not be used once that has happened. */
static int player_process(Voice *v, Module *m, unsigned gen)
{
    const int gran = v->rack->sys->granularity;
    const int at9 = m->id == M_ATRAC9;
    const PlayerParams *p = params_of(m);
    const At9Params *a = params_of(m);
    const float freq = at9 ? a->frequency : p->frequency;
    const float scalar = at9 ? a->scalar : p->scalar;
    int (*fetch)(Voice *, Module *, float[2]) = at9 ? at9_fetch : player_fetch;
    double step = (freq >= 1.f ? freq : (float)v->rack->sys->rate) / v->rack->sys->rate;
    if (scalar > 0.f)
        step *= scalar;
    float *o = v->product;
    int ended = 0;
    if (!m->primed) {
        if (!fetch(v, m, m->cur))
            ended = 1;
        if (gen != g_generation)
            return 1; /* the callback released the rack */
        m->prev[0] = m->cur[0];
        m->prev[1] = m->cur[1];
        m->primed = 1;
    }
    int k = 0;
    for (; k < gran && !ended; k++) {
        const float f = (float)m->frac;
        o[2 * k] = m->prev[0] + (m->cur[0] - m->prev[0]) * f;
        o[2 * k + 1] = m->prev[1] + (m->cur[1] - m->prev[1]) * f;
        m->frac += step;
        while (m->frac >= 1.0) {
            m->frac -= 1.0;
            m->prev[0] = m->cur[0];
            m->prev[1] = m->cur[1];
            if (!fetch(v, m, m->cur)) {
                ended = 1;
                k++;
                break;
            }
            if (gen != g_generation)
                return 1; /* the callback released the rack */
        }
    }
    for (; k < gran; k++)
        o[2 * k] = o[2 * k + 1] = 0.f;
    const int ch = (at9 ? a->channels : p->channels) == 1 ? 1 : 2;
    m->pstate.samples_since_key_on += gran * ch;
    m->pstate.samples_total += gran * ch;
    return ended;
}

static void deliver(Voice *src)
{
    const int gran = src->rack->sys->granularity;
    if (!src->patches[0])
        return;
    for (int k = 0; k < src->rack->patches_per_output; k++) {
        Patch *p = src->patches[0][k];
        if (!p || p->sub_index == -1 || !p->dest || !p->dest->queued)
            continue;
        float m[2][2];
        memcpy(m, p->vol, sizeof(m));
        if (src->rack->channels == 1)
            m[1][0] = m[1][1] = 0.f;
        if (p->dest->rack->channels == 1)
            m[0][1] = m[1][1] = 0.f;
        float *d = p->dest->input;
        const float *s = src->product;
        for (int i = 0; i < gran; i++) {
            float l = d[2 * i] + s[2 * i] * m[0][0] + s[2 * i + 1] * m[1][0];
            float r = d[2 * i + 1] + s[2 * i] * m[0][1] + s[2 * i + 1] * m[1][1];
            /* No clipping between busses: mixing is in float, and only the
             * master output limits (see M_OUTPUT). Clipping every buss made
             * loud moments crackle. The bound only keeps runaway values out. */
            d[2 * i] = l < -64.f ? -64.f : l > 64.f ? 64.f : l;
            d[2 * i + 1] = r < -64.f ? -64.f : r > 64.f ? 64.f : r;
        }
    }
}

static int cmp_order(const void *a, const void *b)
{
    const Voice *x = *(Voice *const *)a, *y = *(Voice *const *)b;
    return x->order - y->order;
}

/* Master buss to s16. Many loud voices at once can sum past full scale;
 * clipping that sample by sample crackles loudly. Instead a peak limiter
 * turns the whole mix down at once when it would go over, and back up over
 * about 150 ms. Quiet passages are untouched (gain 1). */
static void master_limit(Voice *v, int gran)
{
    const float ceiling = 0.97f;
    const float rate = (float)v->rack->sys->rate;
    const float release = 1.f / (0.15f * (rate > 0.f ? rate : 48000.f));
    float g = v->lim_gain > 0.f ? v->lim_gain : 1.f;
    for (int i = 0; i < gran; i++) {
        float l = v->input[2 * i], r = v->input[2 * i + 1];
        if (!g_hardclip) {
            const float al = l < 0.f ? -l : l, ar = r < 0.f ? -r : r;
            const float peak = al > ar ? al : ar;
            if (peak * g > ceiling)
                g = ceiling / peak;
            else
                g += (1.f - g) * release;
            l *= g;
            r *= g;
        }
        const float fl = l * 32768.f, fr = r * 32768.f;
        v->master_out[2 * i] = (int16_t)(fl < -32768.f ? -32768 : fl > 32767.f ? 32767 : (int)fl);
        v->master_out[2 * i + 1] = (int16_t)(fr < -32768.f ? -32768 : fr > 32767.f ? 32767 : (int)fr);
    }
    v->lim_gain = g;
}

static int hle_sceNgsSystemUpdate(uint32_t sys)
{
    System *s = (System *)(uintptr_t)sys;
    if (!s)
        return (int)NGS_ERROR_INVALID_ARG;
    lock();
    const int gran = s->granularity;
    /* Voices that run this update, in patch order: a voice goes after every
     * running voice that feeds it. */
    int n = 0;
    for (int i = 0; i < s->nracks; i++)
        n += s->racks[i]->count;
    Voice **q = malloc((size_t)(n ? n : 1) * sizeof(Voice *));
    int nq = 0;
    for (int i = 0; i < s->nracks; i++)
        for (int j = 0; j < s->racks[i]->count; j++) {
            Voice *v = &s->racks[i]->voices[j];
            v->queued = v->state != V_AVAILABLE && (!v->paused || v->state == V_FINALIZING);
            v->order = 0;
            if (v->queued)
                q[nq++] = v;
        }
    for (int pass = 0, changed = 1; changed && pass < 16; pass++) {
        changed = 0;
        for (int i = 0; i < nq; i++) {
            Voice *v = q[i];
            for (int o = 0; o < MAX_OUTPUTS; o++)
                for (int k = 0; v->patches[o] && k < v->rack->patches_per_output; k++) {
                    Patch *p = v->patches[o][k];
                    if (p && p->sub_index != -1 && p->dest && p->dest->queued && p->dest->order <= v->order) {
                        p->dest->order = v->order + 1;
                        changed = 1;
                    }
                }
        }
    }
    qsort(q, (size_t)nq, sizeof(Voice *), cmp_order);
    for (int i = 0; i < nq; i++)
        memset(q[i]->input, 0, (size_t)gran * 2 * sizeof(float));

    const unsigned gen = g_generation;
    for (int i = 0; i < nq && gen == g_generation; i++) {
        Voice *v = q[i];
        if (!v->queued)
            continue; /* stopped by a callback */
        int finished = v->state == V_FINALIZING;
        uint32_t finished_module = 0;
        v->has_product = 0;
        if (!finished && !g_off) {
            for (int m = 0; m < v->rack->nmods; m++) {
                Module *md = &v->mod[m];
                switch (md->id) {
                case M_PLAYER:
                case M_ATRAC9: {
                    const int done = player_process(v, md, gen);
                    if (gen != g_generation)
                        break; /* the callback released the rack: v is gone */
                    if (done) {
                        finished = 1;
                        finished_module = md->id;
                    }
                    v->has_product = 1;
                    break;
                }
                case M_INMIX:
                    if (m == 0) {
                        memcpy(v->product, v->input, (size_t)gran * 2 * sizeof(float));
                        v->has_product = 1;
                    }
                    break;
                case M_OUTPUT:
                    master_limit(v, gran);
                    break;
                default:
                    break; /* effects pass the sound through */
                }
                if (gen != g_generation)
                    break; /* a module callback released the rack */
            }
        } else if (v->master_out) {
            memset(v->master_out, 0, (size_t)gran * 2 * sizeof(int16_t));
        }
        if (gen != g_generation)
            break; /* v, and possibly the rest of q, are freed */
        if (finished) {
            v->keyed_off = 1;
            v->state = V_FINALIZING;
            if (g_log)
                fprintf(stderr, "[dcrt] ngs: voice %p finished\n", (void *)v);
            invoke(v, v->finished_cb, v->finished_ud, finished_module, 0, 0, 0);
            if (gen != g_generation)
                break;
            stop_voice(v);
        }
        if (gen != g_generation)
            break;
        if (v->has_product) {
            deliver(v);
            if (gen != g_generation)
                break;
        }
        v->frame_count++;
    }
    free(q);
    unlock();
    return 0;
}

const HleNamed hle_ngs_table[] = {
    HLE("SceNgs", sceNgsVoiceDefGetAtrac9Voice),
    HLE("SceNgs", sceNgsVoiceDefGetTemplate1),
    HLE("SceNgs", sceNgsVoiceDefGetMasterBuss),
    HLE("SceNgs", sceNgsVoiceDefGetReverbBuss),
    HLE("SceNgs", sceNgsVoiceDefGetDelayBuss),
    HLE("SceNgs", sceNgsVoiceDefGetDistortionBuss),
    HLE("SceNgs", sceNgsVoiceDefGetSimpleVoice),
    HLE("SceNgs", sceNgsVoiceDefGetMixerBuss),
    HLE("SceNgs", sceNgsVoiceDefGetCompressorBuss),
    HLE("SceNgs", sceNgsVoiceDefGetEqBuss),
    HLE("SceNgs", sceNgsSystemGetRequiredMemorySize),
    HLE("SceNgs", sceNgsSystemInit),
    HLE("SceNgs", sceNgsSystemRelease),
    HLE("SceNgs", sceNgsSystemUpdate),
    HLE_AS("SceNgs", "sceNgsSystemLock", hle_ok),
    HLE_AS("SceNgs", "sceNgsSystemUnlock", hle_ok),
    HLE("SceNgs", sceNgsRackGetRequiredMemorySize),
    HLE("SceNgs", sceNgsRackInit),
    HLE("SceNgs", sceNgsRackGetVoiceHandle),
    HLE("SceNgs", sceNgsRackRelease),
    HLE("SceNgs", sceNgsVoiceInit),
    HLE("SceNgs", sceNgsVoiceLockParams),
    HLE("SceNgs", sceNgsVoiceUnlockParams),
    HLE("SceNgs", sceNgsVoiceSetParamsBlock),
    HLE("SceNgs", sceNgsVoiceGetInfo),
    HLE("SceNgs", sceNgsVoiceGetStateData),
    HLE("SceNgs", sceNgsVoiceGetModuleBypass),
    HLE("SceNgs", sceNgsVoiceGetParamsOutOfRange),
    HLE("SceNgs", sceNgsVoicePlay),
    HLE("SceNgs", sceNgsVoicePause),
    HLE("SceNgs", sceNgsVoiceResume),
    HLE("SceNgs", sceNgsVoiceKeyOff),
    HLE("SceNgs", sceNgsVoiceKill),
    HLE("SceNgs", sceNgsVoiceBypassModule),
    HLE("SceNgs", sceNgsVoiceSetModuleCallback),
    HLE("SceNgs", sceNgsVoiceSetFinishedCallback),
    HLE("SceNgs", sceNgsVoicePatchSetVolumesMatrix),
    HLE("SceNgs", sceNgsVoicePatchSetVolume),
    HLE("SceNgs", sceNgsVoicePatchSetVolumes),
    HLE("SceNgs", sceNgsVoiceGetOutputPatch),
    HLE("SceNgs", sceNgsPatchCreateRouting),
    HLE("SceNgs", sceNgsPatchGetInfo),
    HLE("SceNgs", sceNgsPatchRemoveRouting),
    HLE("SceNgs", sceNgsModuleGetNumPresets),
    HLE_AS("SceNgs", "sceNgsModuleGetPreset", hle_ok),
};
const unsigned hle_ngs_count = sizeof(hle_ngs_table) / sizeof(hle_ngs_table[0]);
