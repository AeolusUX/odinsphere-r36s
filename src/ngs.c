/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osrt/hle.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define NGS_INVALID ((int32_t)0x804A0002u)
#define NGS_NO_MEMORY ((int32_t)0x80020004u)
#define NGS_WRONG_STATE ((int32_t)0x804A0010u)
#define NGS_NO_PATCH ((int32_t)0x804A000Eu)
enum { SYSTEM_WORK_SIZE = 4096 };

typedef struct {
    int32_t max_racks, max_voices, granularity, sample_rate, reserved;
} NgsParams;

typedef struct {
    void *work;
    NgsParams params;
    unsigned racks, voices;
} NgsSystem;

/* Guest code treats these definitions and the system/rack/voice handles
 * as opaque. Descriptions name a definition and size its routing limits. */
typedef struct {
    const char *name;
    unsigned modules, outputs;
} VoiceDefinition;

static const VoiceDefinition template1 = {"Template1", 10, 4};
static const VoiceDefinition atrac9 = {"ATRAC9", 10, 4};
static const VoiceDefinition master = {"Master", 2, 1};
static const VoiceDefinition mixer = {"Mixer", 1, 1};
static const VoiceDefinition compressor = {"Compressor", 2, 1};
static const VoiceDefinition delay = {"Delay", 2, 1};
static const VoiceDefinition distortion = {"Distortion", 2, 1};
static const VoiceDefinition equalizer = {"Equalizer", 2, 1};
static const VoiceDefinition pitch_shift = {"Pitch shift", 2, 1};
static const VoiceDefinition reverb = {"Reverb", 2, 1};

static const VoiceDefinition *get_template1(void) { return &template1; }
static const VoiceDefinition *get_atrac9(void) { return &atrac9; }
static const VoiceDefinition *get_master(void) { return &master; }
static const VoiceDefinition *get_mixer(void) { return &mixer; }
static const VoiceDefinition *get_compressor(void) { return &compressor; }
static const VoiceDefinition *get_delay(void) { return &delay; }
static const VoiceDefinition *get_distortion(void) { return &distortion; }
static const VoiceDefinition *get_equalizer(void) { return &equalizer; }
static const VoiceDefinition *get_pitch_shift(void) { return &pitch_shift; }
static const VoiceDefinition *get_reverb(void) { return &reverb; }

typedef struct {
    const VoiceDefinition *definition;
    int32_t voices, channels, input_patches, output_patches;
    void *user_data;
} RackDescription;

typedef struct {
    void *data;
    uint32_t size;
} NgsBuffer;

enum { VOICE_ACTIVE = 1, VOICE_PAUSED = 0x20, VOICE_KEY_OFF = 0x40 };
enum { MAX_VOICE_MODULES = 10, MODULE_PARAM_BYTES = 512 };
typedef struct {
    uintptr_t function;
    void *user_data;
} ModuleCallback;

typedef struct {
    uint32_t state, updates, bypass_mask, param_locks;
    ModuleCallback callbacks[MAX_VOICE_MODULES];
    uint32_t params[MAX_VOICE_MODULES][MODULE_PARAM_BYTES / sizeof(uint32_t)];
} NgsVoice;

typedef struct {
    uint32_t state, modules, inputs, outputs, patches_per_output, updates;
} VoiceInfo;

_Static_assert(sizeof(VoiceInfo) == 24, "Vita NGS voice info ABI");

typedef struct {
    void *work;
    NgsSystem *system;
    RackDescription desc;
    NgsVoice *voices;
} NgsRack;

typedef struct {
    void *source;
    int32_t output, slot;
    void *destination;
    int32_t input;
} PatchSetup;

typedef struct { float gain[2][2]; } PatchMatrix;
typedef struct {
    int32_t output_channels, input_channels;
    PatchMatrix matrix;
} PatchInfo;
typedef struct {
    NgsRack *source, *destination;
    PatchSetup setup;
    PatchMatrix matrix;
} NgsPatch;

#if UINTPTR_MAX == UINT32_MAX
_Static_assert(sizeof(RackDescription) == 24 && sizeof(NgsBuffer) == 8, "Vita NGS ABI");
_Static_assert(sizeof(PatchSetup) == 20 && sizeof(PatchInfo) == 24, "Vita NGS patch ABI");
#endif

static pthread_mutex_t ngs_lock = PTHREAD_MUTEX_INITIALIZER;
static NgsSystem systems[8];
static NgsRack racks[8 * 64];
static NgsPatch patches[4096];

static NgsSystem *find_system(const void *handle)
{
    for (size_t i = 0; handle && i < sizeof(systems) / sizeof(systems[0]); ++i) {
        if (systems[i].work == handle)
            return &systems[i];
    }
    return NULL;
}

static NgsRack *find_rack(const void *handle)
{
    for (size_t i = 0; handle && i < sizeof(racks) / sizeof(racks[0]); ++i) {
        if (racks[i].work == handle)
            return &racks[i];
    }
    return NULL;
}

static NgsRack *find_voice_rack(const void *handle)
{
    uintptr_t address = (uintptr_t)handle;
    for (size_t i = 0; i < sizeof(racks) / sizeof(racks[0]); ++i) {
        NgsRack *rack = &racks[i];
        uintptr_t start = (uintptr_t)rack->voices;
        uintptr_t offset = address - start;
        if (start && offset < (size_t)rack->desc.voices * sizeof(NgsVoice) &&
            offset % sizeof(NgsVoice) == 0)
            return rack;
    }
    return NULL;
}

/* Keep the writable per-module buffer and descriptor ID used by dcrt.
 * The startup runtime has no mixer consuming a shadow copy. */
static int32_t voice_lock_params(void *handle, uint32_t module, uint32_t id, NgsBuffer *output)
{
    if (!output)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    int32_t result = NGS_INVALID;
    if (rack && module < rack->desc.definition->modules && module < MAX_VOICE_MODULES) {
        NgsVoice *voice = handle;
        voice->param_locks |= UINT32_C(1) << module;
        voice->params[module][0] = id;
        *output = (NgsBuffer){voice->params[module], MODULE_PARAM_BYTES};
        result = 0;
    }
    pthread_mutex_unlock(&ngs_lock);
    return result;
}

static int32_t voice_unlock_params(void *handle, uint32_t module)
{
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    int32_t result = NGS_INVALID;
    if (rack && module < rack->desc.definition->modules && module < MAX_VOICE_MODULES) {
        NgsVoice *voice = handle;
        uint32_t bit = UINT32_C(1) << module;
        result = (voice->param_locks & bit) ? 0 : NGS_WRONG_STATE;
        voice->param_locks &= ~bit;
    }
    pthread_mutex_unlock(&ngs_lock);
    return result;
}

static int32_t voice_transition(void *handle, uint32_t required, uint32_t forbidden,
                                uint32_t set, uint32_t clear)
{
    pthread_mutex_lock(&ngs_lock);
    NgsVoice *voice = handle;
    int32_t status = NGS_INVALID;
    if (find_voice_rack(handle)) {
        status = NGS_WRONG_STATE;
        if ((voice->state & required) == required && !(voice->state & forbidden)) {
            voice->state = (voice->state & ~clear) | set;
            if (set == VOICE_ACTIVE)
                voice->updates = 0;
            status = 0;
        }
    }
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int32_t voice_play(void *handle)
{
    return voice_transition(handle, 0, VOICE_ACTIVE, VOICE_ACTIVE, 0);
}

static int32_t voice_pause(void *handle)
{
    return voice_transition(handle, VOICE_ACTIVE, VOICE_PAUSED, VOICE_PAUSED, 0);
}

static int32_t voice_resume(void *handle)
{
    return voice_transition(handle, VOICE_PAUSED, 0, 0, VOICE_PAUSED);
}

static int32_t voice_key_off(void *handle)
{
    return voice_transition(handle, VOICE_ACTIVE, VOICE_KEY_OFF, VOICE_KEY_OFF, 0);
}

static int32_t voice_kill(void *handle)
{
    return voice_transition(handle, VOICE_ACTIVE, 0, 0, UINT32_MAX);
}

static int32_t voice_get_info(void *handle, VoiceInfo *info)
{
    if (!info)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    if (rack) {
        const NgsVoice *voice = handle;
        *info = (VoiceInfo){voice->state, rack->desc.definition->modules,
                           rack->desc.input_patches > 0, rack->desc.definition->outputs,
                           (uint32_t)rack->desc.output_patches, voice->updates};
    }
    pthread_mutex_unlock(&ngs_lock);
    return rack ? 0 : NGS_INVALID;
}

static int32_t system_update(void *handle)
{
    pthread_mutex_lock(&ngs_lock);
    NgsSystem *system = find_system(handle);
    if (system) {
        for (size_t i = 0; i < sizeof(racks) / sizeof(racks[0]); ++i) {
            NgsRack *rack = &racks[i];
            if (rack->system != system)
                continue;
            /* Advance control state. This path does not mix or decode PCM. */
            for (int32_t j = 0; j < rack->desc.voices; ++j) {
                NgsVoice *voice = &rack->voices[j];
                if ((voice->state & (VOICE_ACTIVE | VOICE_PAUSED)) == VOICE_ACTIVE)
                    ++voice->updates;
            }
        }
    }
    pthread_mutex_unlock(&ngs_lock);
    return system ? 0 : NGS_INVALID;
}

static int32_t voice_get_state_data(void *handle, uint32_t module, void *output,
                                    uint32_t size)
{
    if (!output)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    int32_t status = NGS_INVALID;
    if (rack && rack->desc.definition == &master && module == 1) {
        uint32_t pcm_size = (uint32_t)rack->system->params.granularity *
                            (uint32_t)rack->desc.channels * sizeof(int16_t);
        status = (int32_t)0x804A000Du;
        if (size == pcm_size) {
            /* Supply silent signed PCM until the NGS mixer is implemented. */
            memset(output, 0, pcm_size);
            status = 0;
        }
    }
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int32_t voice_set_module_callback(void *handle, uint32_t module,
                                         uintptr_t callback, void *user_data)
{
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    int valid = rack && module < rack->desc.definition->modules &&
                module < MAX_VOICE_MODULES;
    if (valid) {
        NgsVoice *voice = handle;
        voice->callbacks[module] = (ModuleCallback){callback, callback ? user_data : NULL};
    }
    pthread_mutex_unlock(&ngs_lock);
    return valid ? 0 : NGS_INVALID;
}

static int32_t voice_bypass_module(void *handle, uint32_t module, uint32_t flag)
{
    if (flag != 0 && flag != 2)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_voice_rack(handle);
    int valid = rack && module < rack->desc.definition->modules;
    if (valid) {
        NgsVoice *voice = handle;
        uint32_t bit = UINT32_C(1) << module;
        voice->bypass_mask = (voice->bypass_mask & ~bit) | (flag ? bit : 0);
    }
    pthread_mutex_unlock(&ngs_lock);
    return valid ? 0 : NGS_INVALID;
}

static int32_t required_memory(const NgsParams *params, uint32_t *size)
{
    if (!params || !size || params->max_racks < 1 || params->max_racks > 64 ||
        params->max_voices < 1 || params->max_voices > 256 ||
        params->granularity < 64 || params->granularity > 512 ||
        params->granularity % 64 || params->sample_rate != 48000 || params->reserved < 0)
        return NGS_INVALID;
    *size = SYSTEM_WORK_SIZE;
    return 0;
}

static int32_t system_init(void *work, uint32_t size, const NgsParams *params,
                           void **handle)
{
    uint32_t required;
    if (!work || ((uintptr_t)work & 15u) || !handle ||
        required_memory(params, &required) || size < required)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsSystem *available = NULL;
    for (size_t i = 0; i < sizeof(systems) / sizeof(systems[0]); ++i) {
        if (systems[i].work == work) {
            pthread_mutex_unlock(&ngs_lock);
            return NGS_INVALID;
        }
        if (!available && !systems[i].work)
            available = &systems[i];
    }
    if (available) {
        *available = (NgsSystem){.work = work, .params = *params};
        *handle = work;
        fprintf(stderr, "NGS initialized: %d racks, %d voices, %d samples per update\n",
                params->max_racks, params->max_voices, params->granularity);
    }
    pthread_mutex_unlock(&ngs_lock);
    return available ? 0 : NGS_NO_MEMORY;
}

static int32_t system_release(void *handle)
{
    if (!handle)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    int32_t status = NGS_INVALID;
    for (size_t i = 0; i < sizeof(systems) / sizeof(systems[0]); ++i) {
        if (systems[i].work == handle) {
            if (systems[i].racks) {
                status = NGS_WRONG_STATE;
                break;
            }
            systems[i] = (NgsSystem){0};
            status = 0;
            break;
        }
    }
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int valid_rack(const RackDescription *desc)
{
    if (!desc || desc->voices < 1 || desc->voices > 256 ||
        desc->channels < 1 || desc->channels > 2 ||
        desc->input_patches < 0 || desc->output_patches < 0)
        return 0;
    static const VoiceDefinition *const definitions[] = {
        &template1, &atrac9, &master, &mixer, &compressor,
        &delay, &distortion, &equalizer, &pitch_shift, &reverb
    };
    for (size_t i = 0; i < sizeof(definitions) / sizeof(definitions[0]); ++i) {
        if (definitions[i] == desc->definition)
            return 1;
    }
    return 0;
}

static uint32_t rack_bytes(const RackDescription *desc)
{
    return (64u + (uint32_t)desc->voices * (uint32_t)sizeof(NgsVoice) + 15u) & ~15u;
}

static int32_t rack_required_memory(void *system, const RackDescription *desc, uint32_t *size)
{
    if (!size || !valid_rack(desc))
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    int valid = find_system(system) != NULL;
    pthread_mutex_unlock(&ngs_lock);
    if (!valid)
        return NGS_INVALID;
    *size = rack_bytes(desc);
    return 0;
}

static int32_t rack_init(void *system_handle, const NgsBuffer *buffer,
                         const RackDescription *desc, void **result)
{
    if (!buffer || !buffer->data || ((uintptr_t)buffer->data & 15u) ||
        !result || !valid_rack(desc) || buffer->size < rack_bytes(desc))
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsSystem *system = find_system(system_handle);
    int32_t status = NGS_INVALID;
    if (system && !find_rack(buffer->data)) {
        status = NGS_NO_MEMORY;
        if (system->racks < (unsigned)system->params.max_racks &&
            (unsigned)desc->voices <= (unsigned)system->params.max_voices - system->voices) {
            for (size_t i = 0; i < sizeof(racks) / sizeof(racks[0]); ++i) {
                if (racks[i].work)
                    continue;
                NgsVoice *voices = (NgsVoice *)((uint8_t *)buffer->data + 64);
                memset(voices, 0, (size_t)desc->voices * sizeof(*voices));
                racks[i] = (NgsRack){buffer->data, system, *desc, voices};
                ++system->racks;
                system->voices += (unsigned)desc->voices;
                *result = buffer->data;
                fprintf(stderr, "NGS rack: %s, %d voice(s)\n",
                        desc->definition->name, desc->voices);
                status = 0;
                break;
            }
        }
    }
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int32_t rack_get_voice(void *handle, uint32_t index, void **output)
{
    if (!output)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_rack(handle);
    int32_t status = NGS_INVALID;
    if (rack && index < (unsigned)rack->desc.voices) {
        *output = &rack->voices[index];
        status = 0;
    }
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int32_t rack_release(void *handle, uintptr_t callback)
{
    if (callback)
        return NGS_WRONG_STATE;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *rack = find_rack(handle);
    if (rack) {
        for (size_t i = 0; i < sizeof(patches) / sizeof(patches[0]); ++i) {
            if (patches[i].source == rack || patches[i].destination == rack)
                patches[i] = (NgsPatch){0};
        }
        --rack->system->racks;
        rack->system->voices -= (unsigned)rack->desc.voices;
        *rack = (NgsRack){0};
    }
    pthread_mutex_unlock(&ngs_lock);
    return rack ? 0 : NGS_INVALID;
}

static NgsPatch *find_patch(void *handle)
{
    uintptr_t offset = (uintptr_t)handle - (uintptr_t)patches;
    if (offset >= sizeof(patches) || offset % sizeof(NgsPatch))
        return NULL;
    NgsPatch *patch = &patches[offset / sizeof(NgsPatch)];
    return patch->source ? patch : NULL;
}

static int32_t patch_connect(const PatchSetup *setup, void **result)
{
    if (!setup || !result || setup->output < 0 || setup->slot < -1 || setup->input != 0)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsRack *source = find_voice_rack(setup->source);
    NgsRack *destination = find_voice_rack(setup->destination);
    int32_t status = NGS_INVALID;
    if (!source || !destination || source->system != destination->system ||
        (unsigned)setup->output >= source->desc.definition->outputs ||
        setup->slot >= source->desc.output_patches)
        goto done;

    NgsPatch *available = NULL;
    int32_t incoming = 0;
    int32_t slot = setup->slot < 0 ? 0 : setup->slot;
    for (size_t i = 0; i < sizeof(patches) / sizeof(patches[0]); ++i) {
        NgsPatch *patch = &patches[i];
        if (!patch->source && !available)
            available = patch;
        if (patch->source && patch->setup.destination == setup->destination &&
            patch->setup.input == setup->input)
            ++incoming;
    }
    status = NGS_NO_PATCH;
    if (!available || incoming >= destination->desc.input_patches)
        goto done;
    for (; slot < source->desc.output_patches; ++slot) {
        size_t i = 0;
        for (; i < sizeof(patches) / sizeof(patches[0]); ++i) {
            const NgsPatch *patch = &patches[i];
            if (patch->source && patch->setup.source == setup->source &&
                patch->setup.output == setup->output && patch->setup.slot == slot)
                break;
        }
        if (i == sizeof(patches) / sizeof(patches[0])) {
            *available = (NgsPatch){.source = source, .destination = destination,
                                    .setup = *setup, .matrix = {{{1, 0}, {0, 1}}}};
            available->setup.slot = slot;
            *result = available;
            status = 0;
            break;
        }
        if (setup->slot >= 0)
            break;
    }
done:
    pthread_mutex_unlock(&ngs_lock);
    return status;
}

static int32_t patch_get_info(void *handle, PatchInfo *info, PatchSetup *setup)
{
    if (!info && !setup)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsPatch *patch = find_patch(handle);
    if (patch && info)
        *info = (PatchInfo){patch->source->desc.channels,
                            patch->destination->desc.channels, patch->matrix};
    if (patch && setup)
        *setup = patch->setup;
    pthread_mutex_unlock(&ngs_lock);
    return patch ? 0 : NGS_INVALID;
}

static int32_t patch_set_matrix(void *handle, const PatchMatrix *matrix)
{
    if (!matrix)
        return NGS_INVALID;
    pthread_mutex_lock(&ngs_lock);
    NgsPatch *patch = find_patch(handle);
    if (patch)
        patch->matrix = *matrix;
    pthread_mutex_unlock(&ngs_lock);
    return patch ? 0 : NGS_INVALID;
}

static int32_t patch_remove(void *handle)
{
    pthread_mutex_lock(&ngs_lock);
    NgsPatch *patch = find_patch(handle);
    if (patch)
        *patch = (NgsPatch){0};
    pthread_mutex_unlock(&ngs_lock);
    return patch ? 0 : NGS_INVALID;
}

int osrt_ngs_resolve(uint32_t nid, uintptr_t *address)
{
    switch (nid) {
    case 0x6CE8B36Fu: *address = (uintptr_t)required_memory; return 0;
    case 0xED14CF4Au: *address = (uintptr_t)system_init; return 0;
    case 0x4A25BEBCu: *address = (uintptr_t)system_release; return 0;
    case 0x684F080Cu: *address = (uintptr_t)system_update; return 0;
    case 0xE9B572B7u: *address = (uintptr_t)get_template1; return 0;
    case 0x14EF65A0u: *address = (uintptr_t)get_atrac9; return 0;
    case 0x79A121D1u: *address = (uintptr_t)get_master; return 0;
    case 0xE0AC8776u: *address = (uintptr_t)get_mixer; return 0;
    case 0x0E0ACB68u: *address = (uintptr_t)get_compressor; return 0;
    case 0x4D705E3Eu: *address = (uintptr_t)get_delay; return 0;
    case 0xAAD90DEBu: *address = (uintptr_t)get_distortion; return 0;
    case 0xF964120Eu: *address = (uintptr_t)get_equalizer; return 0;
    case 0xFBE515D4u: *address = (uintptr_t)get_pitch_shift; return 0;
    case 0x9DCF50F5u: *address = (uintptr_t)get_reverb; return 0;
    case 0x477318C0u: *address = (uintptr_t)rack_required_memory; return 0;
    case 0x0A92E4ECu: *address = (uintptr_t)rack_init; return 0;
    case 0xFE1A98E9u: *address = (uintptr_t)rack_get_voice; return 0;
    case 0xDD5CA10Bu: *address = (uintptr_t)rack_release; return 0;
    case 0xFA0A0F34u: *address = (uintptr_t)voice_play; return 0;
    case 0xD7786E99u: *address = (uintptr_t)voice_pause; return 0;
    case 0x54CFB981u: *address = (uintptr_t)voice_resume; return 0;
    case 0xBB13373Du: *address = (uintptr_t)voice_key_off; return 0;
    case 0x0E291AADu: *address = (uintptr_t)voice_kill; return 0;
    case 0x5551410Du: *address = (uintptr_t)voice_get_info; return 0;
    case 0xAB6BEF8Fu: *address = (uintptr_t)voice_lock_params; return 0;
    case 0x3D46D8A7u: *address = (uintptr_t)voice_unlock_params; return 0;
    case 0xC9B8C0B4u: *address = (uintptr_t)voice_get_state_data; return 0;
    case 0x24E909A8u: *address = (uintptr_t)voice_set_module_callback; return 0;
    case 0x9AB87E71u: *address = (uintptr_t)voice_bypass_module; return 0;
    case 0xD668B49Cu: *address = (uintptr_t)patch_connect; return 0;
    case 0x98703DBCu: *address = (uintptr_t)patch_get_info; return 0;
    case 0xA0F5402Du: *address = (uintptr_t)patch_set_matrix; return 0;
    case 0xD0C9AE5Au: *address = (uintptr_t)patch_remove; return 0;
    default: return 1;
    }
}
