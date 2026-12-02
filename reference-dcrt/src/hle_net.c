/* SPDX-License-Identifier: GPL-3.0-or-later
 * Offline replies for networking, PSN, trophies and common dialogs, plus
 * system settings. The internet is reported as disconnected and the user
 * as signed out of PSN, so the game skips online features. Local wireless
 * play (ad hoc) is in hle_adhoc.c. Trophy unlocks are accepted and
 * ignored for now.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/uio.h>

#include "hle.h"
#include "hle_adhoc.h"
#include "guest_patch.h"
#include "osk.h"
#include "video.h"

static int hle_ok(void) { return 0; }

/* ---- network ------------------------------------------------------------ */

#define NETCTL_STATE_DISCONNECTED 0

static int hle_sceNetCtlInetGetState(int *state)
{
    *state = NETCTL_STATE_DISCONNECTED;
    return 0;
}

static uint16_t hle_sceNetHtons(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

/* ---- PSN ---------------------------------------------------------------- */

#define NP_SERVICE_STATE_SIGNED_OUT 1

static int hle_sceNpGetServiceState(int *state)
{
    *state = NP_SERVICE_STATE_SIGNED_OUT;
    return 0;
}

/* SceNpId: online id {char data[16]; char term; char dummy[3]}, opt[8],
 * reserved[8]: 36 bytes. */
static int hle_sceNpManagerGetNpId(char *npid)
{
    memset(npid, 0, 36);
    memcpy(npid, "Player", 6);
    return 0;
}

/* The system language the game is told (SCE_SYSTEM_PARAM_LANG_*), from
 * DCRT_LANG: a name (english, japanese, korean, chinese = Traditional,
 * chinese-simplified, french, german, italian, spanish) or the number.
 * The game picks its text from it where it has more than one: the Asian
 * release (PCSH00050) shows Traditional Chinese for English and Korean for
 * Korean. Default English (US). */
int hle_system_language(void)
{
    static int lang = -1;
    if (lang >= 0)
        return lang;
    static const struct {
        const char *name;
        int id;
    } names[] = {
        {"japanese", 0}, {"english", 1}, {"french", 2}, {"spanish", 3}, {"german", 4},
        {"italian", 5}, {"korean", 9}, {"chinese", 10}, {"chinese-traditional", 10},
        {"chinese-simplified", 11},
    };
    lang = 1;
    const char *v = getenv("DCRT_LANG");
    if (v && *v) {
        char *end;
        long n = strtol(v, &end, 10);
        if (!*end && n >= 0 && n <= 20) {
            lang = (int)n;
        } else {
            unsigned i = 0;
            while (i < sizeof(names) / sizeof(names[0]) && strcasecmp(v, names[i].name))
                i++;
            if (i < sizeof(names) / sizeof(names[0]))
                lang = names[i].id;
            else
                fprintf(stderr, "[dcrt] language: '%s' not known, using English\n", v);
        }
        fprintf(stderr, "[dcrt] language: system language %d\n", lang);
    }
    return lang;
}

/* SceNpCountryCode {char data[2]; char term; char padding[1];} */
static int hle_sceNpManagerGetAccountRegion(char *country, int *language)
{
    memset(country, 0, 4);
    memcpy(country, "us", 2);
    if (language)
        *language = hle_system_language();
    return 0;
}

static int hle_sceNpManagerGetContentRatingFlag(int *restricted, int *age)
{
    if (restricted)
        *restricted = 0;
    if (age)
        *age = 0;
    return 0;
}

static int hle_sceNpManagerGetChatRestrictionFlag(int *restricted)
{
    *restricted = 0;
    return 0;
}

/* ---- trophies ----------------------------------------------------------- */

static int hle_sceNpTrophyCreateContext(int *ctx)
{
    *ctx = 1;
    return 0;
}

static int hle_sceNpTrophyCreateHandle(int *handle)
{
    *handle = 1;
    return 0;
}

/* SceNpTrophyFlagArray holds 128 bits. */
static int hle_sceNpTrophyGetTrophyUnlockState(int ctx, int handle,
                                               uint32_t *flags,
                                               uint32_t *count)
{
    if (flags)
        memset(flags, 0, 16);
    if (count)
        *count = 0;
    return 0;
}

static int hle_sceNpTrophyUnlockTrophy(int ctx, int handle, int id,
                                       int *platinum)
{
    if (platinum)
        *platinum = -1; /* no platinum unlocked */
    return 0;
}

/* ---- common dialogs ----------------------------------------------------- */

#define DIALOG_STATUS_FINISHED 2
#define DIALOG_RESULT_OK 0
#define DIALOG_RESULT_USER_CANCELED 1

static int hle_dialog_finished(void) { return DIALOG_STATUS_FINISHED; }

static int hle_sceNpTrophySetupDialogGetResult(int32_t *result)
{
    memset(result, 0, 4 + 128);
    result[0] = DIALOG_RESULT_OK;
    return 0;
}

/* The network check dialog asks the user to connect. The ad hoc check
 * succeeds when the handheld has a network address (hle_adhoc.c); any
 * other check is answered as if the user cancelled it. */
static int hle_sceNetCheckDialogGetResult(int32_t *result)
{
    result[0] = adhoc_netcheck_ok() ? DIALOG_RESULT_OK : DIALOG_RESULT_USER_CANCELED;
    return 0;
}

/* Text input dialog. dcrt draws its own on-screen keyboard over the game
 * (osk.c) in place of the Vita's. Without a screen, or with DCRT_IME_TEXT
 * set, the dialog finishes on the next poll as if Enter was pressed, with
 * the preset text, else DCRT_IME_TEXT, else a short default.
 * SceImeDialogParam: title at +40, maxTextLength at +44, initialText at
 * +48 and inputTextBuffer at +52 (all text UTF-16). */
#define IME_BUTTON_CLOSE 1
#define IME_BUTTON_ENTER 2
#define DIALOG_STATUS_RUNNING 1

static int g_ime_state; /* 0 none, 1 running, 2 finished */
static int g_ime_osk, g_ime_button;
static uint16_t *g_ime_out;
static uint32_t g_ime_max;

static int hle_sceImeDialogInit(const uint8_t *param)
{
    if (!param)
        return 0x80020003; /* invalid argument */
    const uint16_t *title =
        (const uint16_t *)(uintptr_t)*(const uint32_t *)(param + 40);
    uint32_t max = *(const uint32_t *)(param + 44);
    const uint16_t *init =
        (const uint16_t *)(uintptr_t)*(const uint32_t *)(param + 48);
    uint16_t *out = (uint16_t *)(uintptr_t)*(const uint32_t *)(param + 52);
    g_ime_out = out;
    g_ime_max = max;
    g_ime_button = IME_BUTTON_ENTER;
    const char *env = getenv("DCRT_IME_TEXT");
    g_ime_osk = !(env && *env) && out && max && osk_open(title, init, max) == 0;
    if (out && max) {
        uint32_t n = 0;
        if (init)
            for (; n < max && init[n]; n++)
                out[n] = init[n];
        if (!n && !g_ime_osk) {
            const char *s = env && *env ? env : "Good luck!";
            for (; n < max && s[n]; n++)
                out[n] = (uint8_t)s[n];
        }
        out[n < max ? n : max] = 0;
    }
    fprintf(stderr, "[dcrt] ime: text dialog opened (%s, max %u chars)\n",
            g_ime_osk ? "on-screen keyboard" : "answers at once", max);
    g_ime_state = DIALOG_STATUS_RUNNING;
    return 0;
}

static int hle_sceImeDialogGetStatus(void)
{
    if (g_ime_state != DIALOG_STATUS_RUNNING)
        return g_ime_state;
    if (!g_ime_osk) {
        g_ime_state = DIALOG_STATUS_FINISHED;
        return g_ime_state;
    }
    /* The game may stop drawing while a system dialog is up: keep the
     * keyboard on screen and the controller read. */
    video_refresh_if_idle(100);
    int st = osk_state();
    if (st) {
        if (st == 1)
            osk_text(g_ime_out, g_ime_max);
        g_ime_button = st == 1 ? IME_BUTTON_ENTER : IME_BUTTON_CLOSE;
        osk_close();
        fprintf(stderr, "[dcrt] ime: keyboard %s\n", st == 1 ? "done" : "cancelled");
        g_ime_state = DIALOG_STATUS_FINISHED;
    }
    return g_ime_state;
}

/* SceImeDialogResult {int result; int button; char reserved[28];} */
static int hle_sceImeDialogGetResult(int32_t *result)
{
    if (!result)
        return 0x80020003;
    memset(result, 0, 36);
    result[1] = g_ime_button;
    return 0;
}

static int hle_sceImeDialogTerm(void)
{
    if (g_ime_osk)
        osk_close();
    g_ime_state = 0;
    g_ime_osk = 0;
    return 0;
}

/* ---- system settings ---------------------------------------------------- */

#define PARAM_ID_LANG 1
#define PARAM_ID_ENTER_BUTTON 2
#define PARAM_ID_USERNAME 3
#define ENTER_BUTTON_CROSS 1

static int hle_sceAppUtilSystemParamGetInt(int id, int *value)
{
    switch (id) {
    case PARAM_ID_LANG: *value = hle_system_language(); break;
    case PARAM_ID_ENTER_BUTTON: *value = ENTER_BUTTON_CROSS; break;
    default: *value = 0; break;
    }
    return 0;
}

static int hle_sceAppUtilSystemParamGetString(int id, char *buf, uint32_t size)
{
    if (!buf || !size)
        return 0;
    const char *s = id == PARAM_ID_USERNAME ? "Player" : "";
    strncpy(buf, s, size - 1);
    buf[size - 1] = 0;
    return 0;
}

/* SceAppUtilAppEventParam {int type; uint8_t dat[1024];}. Type 0: none. */
static int hle_sceAppUtilReceiveAppEvent(void *param)
{
    memset(param, 0, 4 + 1024);
    return 0;
}

/* The title menu's PlayStation Store entry opens the store through
 * sceAppUtilStoreBrowse. There is no store here, so the entry exits the game
 * instead, back to the launcher: the same clean exit as Select + Start (the
 * fps summary is written, then _exit, since library destructors hang while
 * the game's threads still run). Saves are written synchronously, so none is
 * in progress at the title. DCRT_STORE_EXIT=0 keeps the old do-nothing reply. */
void dcrt_perf_summary(const char *why) __attribute__((weak));
static int hle_sceAppUtilStoreBrowse(const void *param)
{
    const char *v = getenv("DCRT_STORE_EXIT");
    if (v && !strcmp(v, "0")) {
        fprintf(stderr, "[dcrt] apputil: store browse ignored\n");
        return 0;
    }
    fprintf(stderr, "[dcrt] Exit Game (store entry): quitting\n");
    if (dcrt_perf_summary)
        dcrt_perf_summary("Exit Game");
    fflush(NULL);
    _exit(0);
    (void)param;
}

/* sceNetCheckDialogInit: the network check the title menu runs before the
 * store (and before uploading or downloading a save). DCRT_TRACE_NETCHECK=1
 * logs the game code addresses found on the stack above this call, to tell
 * the store path from the others. */
static int hle_sceNetCheckDialogInit(const void *param)
{
    if (adhoc_netcheck_init(param))
        return 0; /* local play: not one of the title menu rows */
    guest_store_row_netcheck();
    if (getenv("DCRT_TRACE_NETCHECK")) {
        uint32_t marker;
        static uint32_t words[2048];
        /* Read through process_vm_readv: past the top of the stack is a
         * failed read, not a crash. Read page by page. */
        unsigned got = 0;
        uintptr_t at = (uintptr_t)&marker;
        while (got < 2048) {
            const uintptr_t page_end = (at | 4095u) + 1;
            unsigned want = (unsigned)((page_end - at) / 4);
            if (want > 2048 - got)
                want = 2048 - got;
            struct iovec l = {words + got, want * 4}, r = {(void *)at, want * 4};
            if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) != (ssize_t)(want * 4))
                break;
            got += want;
            at += want * 4;
        }
        char line[2048];
        int n = snprintf(line, sizeof(line), "[dcrt] netcheck stack:");
        for (unsigned i = 0; i < got && n < (int)sizeof(line) - 24; i++) {
            const uint32_t w = words[i];
            if (w >= 0x81000000u && w < 0x81709000u)
                n += snprintf(line + n, sizeof(line) - n, " +%#x:%08x", i * 4, w);
        }
        fprintf(stderr, "%s\n", line);
    }
    return 0;
}

const HleNamed hle_net_table[] = {
    HLE_AS("SceNet", "sceNetInit", hle_ok),
    HLE_AS("SceNet", "sceNetTerm", hle_ok),
    HLE("SceNet", sceNetHtons),
    HLE_AS("SceNet", "sceNetNtohs", hle_sceNetHtons),
    HLE_AS("SceNetCtl", "sceNetCtlInit", hle_ok),
    HLE_AS("SceNetCtl", "sceNetCtlTerm", hle_ok),
    HLE("SceNetCtl", sceNetCtlInetGetState),
    HLE_AS("SceNpManager", "sceNpInit", hle_ok),
    HLE_AS("SceNpManager", "sceNpTerm", hle_ok),
    HLE("SceNpManager", sceNpGetServiceState),
    HLE("SceNpManager", sceNpManagerGetNpId),
    HLE("SceNpManager", sceNpManagerGetAccountRegion),
    HLE("SceNpManager", sceNpManagerGetContentRatingFlag),
    HLE("SceNpManager", sceNpManagerGetChatRestrictionFlag),
    HLE_AS("SceNpCommon", "sceNpAuthInit", hle_ok),
    HLE_AS("SceNpCommon", "sceNpAuthTerm", hle_ok),
    HLE_AS("SceNpBasic", "sceNpBasicInit", hle_ok),
    HLE_AS("SceNpBasic", "sceNpBasicTerm", hle_ok),
    HLE_AS("SceNpBasic", "sceNpBasicCheckCallback", hle_ok),
    HLE_AS("SceNpTrophy", "sceNpTrophyInit", hle_ok),
    HLE_AS("SceNpTrophy", "sceNpTrophyTerm", hle_ok),
    HLE("SceNpTrophy", sceNpTrophyCreateContext),
    HLE_AS("SceNpTrophy", "sceNpTrophyDestroyContext", hle_ok),
    HLE("SceNpTrophy", sceNpTrophyCreateHandle),
    HLE_AS("SceNpTrophy", "sceNpTrophyDestroyHandle", hle_ok),
    HLE("SceNpTrophy", sceNpTrophyGetTrophyUnlockState),
    HLE("SceNpTrophy", sceNpTrophyUnlockTrophy),
    HLE_AS("SceCommonDialog", "sceCommonDialogSetConfigParam", hle_ok),
    HLE_AS("SceCommonDialog", "sceCommonDialogUpdate", hle_ok),
    HLE_AS("SceCommonDialog", "sceNpTrophySetupDialogInit", hle_ok),
    HLE_AS("SceCommonDialog", "sceNpTrophySetupDialogGetStatus", hle_dialog_finished),
    HLE("SceCommonDialog", sceNpTrophySetupDialogGetResult),
    HLE_AS("SceCommonDialog", "sceNpTrophySetupDialogTerm", hle_ok),
    HLE("SceCommonDialog", sceNetCheckDialogInit),
    HLE_AS("SceCommonDialog", "sceNetCheckDialogGetStatus", hle_dialog_finished),
    HLE("SceCommonDialog", sceNetCheckDialogGetResult),
    HLE_AS("SceCommonDialog", "sceNetCheckDialogTerm", hle_ok),
    HLE("SceCommonDialog", sceImeDialogInit),
    HLE("SceCommonDialog", sceImeDialogGetStatus),
    HLE("SceCommonDialog", sceImeDialogGetResult),
    HLE("SceCommonDialog", sceImeDialogTerm),
    HLE_AS("SceCommonDialog", "sceImeDialogAbort", hle_sceImeDialogTerm),
    HLE_AS("SceAppUtil", "sceAppUtilInit", hle_ok),
    HLE_AS("SceAppUtil", "sceAppUtilShutdown", hle_ok),
    HLE("SceAppUtil", sceAppUtilSystemParamGetInt),
    HLE("SceAppUtil", sceAppUtilSystemParamGetString),
    HLE("SceAppUtil", sceAppUtilReceiveAppEvent),
    HLE("SceAppUtil", sceAppUtilStoreBrowse),
};
const unsigned hle_net_count = sizeof(hle_net_table) / sizeof(hle_net_table[0]);
