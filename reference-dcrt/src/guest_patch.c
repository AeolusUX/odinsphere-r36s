/* SPDX-License-Identifier: GPL-3.0-or-later
 * See guest_patch.h.
 */
#include "guest_patch.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

int guest_hook_thumb(uint32_t addr, const uint8_t expect[8], void *fn)
{
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    if (addr & 3) {
        fprintf(stderr, "[dcrt] patch %#x: not 4-byte aligned\n", addr);
        return -1;
    }
    if (memcmp(p, expect, 8)) {
        fprintf(stderr, "[dcrt] patch %#x: unexpected code, left as is (another game version?)\n", addr);
        return -1;
    }
    uint8_t *page = (uint8_t *)((uintptr_t)p & ~(uintptr_t)4095);
    const size_t len = (size_t)(p + 8 - page + 4095) & ~(size_t)4095;
    if (mprotect(page, len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        fprintf(stderr, "[dcrt] patch %#x: mprotect: %s\n", addr, strerror(errno));
        return -1;
    }
    /* ldr.w pc, [pc, #0]: Thumb-2 F8DF F000. In Thumb state pc reads as
     * the instruction's address + 4, which is the literal here. Loading pc
     * with an even address switches to ARM state, where fn runs. */
    const uint8_t code[4] = {0xDF, 0xF8, 0x00, 0xF0};
    const uint32_t target = (uint32_t)(uintptr_t)fn;
    memcpy(p, code, 4);
    memcpy(p + 4, &target, 4);
    mprotect(page, len, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)p, (char *)p + 8);
    fprintf(stderr, "[dcrt] patch %#x: now calls %p\n", addr, fn);
    return 0;
}

/* The title menu's network rows, renamed by menutext.c:
 *   PlayStation Store   -> Exit Game     quits the game
 *   Download Save Data  -> Import Save   imports save-import/ (a backup or a
 *                                        PS Vita save), then quits so the
 *                                        game starts again with it
 *   Upload Save Data    hidden (hide_upload_row)
 * Each row has a handler in the game that runs every game tick from the
 * moment the row is chosen, through its confirmation, until shortly after
 * YES, and only for that row. After YES the game starts its network check
 * (sceNetCheckDialogInit, hle_net.c), which then fails and returns to the
 * menu. So the action runs at the network check, for the row whose handler
 * ran within the last two seconds: after YES only, never on NO.
 *
 * The Store row's handler (0x812f839c) is hooked at its first instruction.
 * The Download handler doesn't start on a 4-byte boundary, so instead the
 * menu's call to it (a Thumb BL) is pointed at a small stub placed just
 * after the game's code, which jumps to a native trampoline (thunk.S).
 *
 *   DCRT_STORE_ROW unset or "confirm": Exit Game as above (default)
 *   DCRT_STORE_ROW=now     quit as soon as Exit Game is chosen, no prompt
 *   DCRT_STORE_ROW=probe   only log each Store handler call
 *   DCRT_STORE_ROW=0       leave the Store row alone
 *   DCRT_SAVE_ROWS=0       leave the Download row alone */
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "savemgr.h"

void dc_store_row_tramp(void);
void dc_download_row_tramp(void);
void dc_store_bl_tramp(void);
void dcrt_perf_summary(const char *why) __attribute__((weak));
void video_toast(const char *msg) __attribute__((weak));

/* Where the title menu code is, per release of the game. Found by lining
 * up the menu code of both builds; every place is still checked for the
 * expected bytes before it is changed. */
typedef struct {
    const char *name;
    uint32_t store_row;   /* Store row handler */
    uint32_t store_bl;    /* the menu's BL to it */
    uint32_t download_bl; /* the menu's BL to the Download row handler */
    uint32_t download_fn; /* the Download row handler */
    uint32_t upload_bl;   /* BL adding the "Upload Save Data" label */
    uint32_t upload_call; /* its target */
    uint32_t rowvec;      /* movs r1, #6: the per-row vector */
    uint32_t state_tab;   /* row -> menu state */
    uint32_t help_tab;    /* row -> help text */
} MenuSites;
static const MenuSites k_sites[] = {
    {"PCSE00019", 0x812f839c, 0x812fa526, 0x812fa4b2, 0x812f88ba, 0x812f7888, 0x813057cc, 0x812f78be, 0x812fa32a, 0x812fa3da},
    {"PCSH00050", 0x81348fca, 0x8134b140, 0x8134b0cc, 0x813494e8, 0x813484d2, 0x8135776a, 0x81348508, 0x8134af44, 0x8134aff4},
};
static const MenuSites *g_sites;
/* Where the trampolines in thunk.S continue (Thumb, so odd). */
uint32_t dc_store_row_cont, dc_store_fn_cont, dc_download_fn_cont;
/* A page after the game's code for BL stubs (8 bytes each). */
static uint8_t *g_stub_page;

enum { ROW_OFF, ROW_CONFIRM, ROW_NOW, ROW_PROBE };
enum { ROW_STORE, ROW_DOWNLOAD, NROWS };
static const char *const k_row_name[NROWS] = {"Exit Game", "Import Save"};
static int g_store_row_mode;
static int g_save_rows;
static volatile int64_t g_row_last_ms[NROWS] = {-1000000, -1000000};
/* Set once a row's action ran; cleared when the row is chosen again. */
static volatile int g_row_fired[NROWS];

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void quit(const char *where)
{
    fprintf(stderr, "[dcrt] Exit Game (%s): quitting\n", where);
    if (dcrt_perf_summary)
        dcrt_perf_summary("Exit Game");
    fflush(NULL);
    _exit(0);
}

static void note_row(int row)
{
    const int64_t ms = now_ms();
    if (g_row_last_ms[row] < ms - 2000) {
        fprintf(stderr, "[dcrt] %s chosen\n", k_row_name[row]);
        g_row_fired[row] = 0;
    }
    g_row_last_ms[row] = ms;
}

void dc_store_row_hit(const uint32_t *regs)
{
    if (g_store_row_mode == ROW_PROBE)
        fprintf(stderr, "[dcrt] store row: hit at %lld ms r0=%#x r1=%#x r2=%#x r3=%#x lr=%#x\n",
                (long long)now_ms(), regs[0], regs[1], regs[2], regs[3], regs[5]);
    note_row(ROW_STORE);
    if (g_store_row_mode == ROW_NOW)
        quit("store row");
}

void dc_menu_row_hit(int row)
{
    if (row == 2)
        note_row(ROW_DOWNLOAD);
}

static void toast(const char *msg)
{
    if (video_toast)
        video_toast(msg); /* logs it too */
    else
        fprintf(stderr, "[dcrt] message: %s\n", msg);
}

/* Off the game thread, so the menu keeps drawing (and shows the message). */
static void *import_worker(void *arg)
{
    (void)arg;
    char why[128], msg[200];
    const int r = savemgr_import_now(why, sizeof(why));
    if (r == 0) {
        toast("Put a save in the save-import folder first");
        return NULL;
    }
    if (r < 0) {
        snprintf(msg, sizeof(msg), "Not imported: %s", why);
        toast(msg);
        return NULL;
    }
    toast("Save imported. Start the game again");
    sleep(4);
    quit("import save");
    return NULL;
}

static void run_detached(void *(*fn)(void *))
{
    pthread_t t;
    if (!pthread_create(&t, NULL, fn, NULL))
        pthread_detach(t);
}

void guest_store_row_netcheck(void)
{
    const int64_t ms = now_ms();
    int row = -1;
    int64_t last = ms - 2001;
    for (int r = 0; r < NROWS; r++)
        if (!g_row_fired[r] && g_row_last_ms[r] > last) {
            last = g_row_last_ms[r];
            row = r;
        }
    if (row < 0)
        return;
    g_row_fired[row] = 1; /* one action per choice of the row */
    if (row == ROW_STORE && g_store_row_mode == ROW_CONFIRM)
        quit("confirmed");
    else if (row == ROW_DOWNLOAD && g_save_rows)
        run_detached(import_worker);
}

/* Thumb BL from site to target, as stored (two little-endian halfwords). */
static void thumb_bl(uint32_t site, uint32_t target, uint8_t out[4])
{
    const int32_t off = (int32_t)(target - (site + 4));
    const uint32_t s = (uint32_t)off >> 31 & 1, i1 = (uint32_t)off >> 23 & 1, i2 = (uint32_t)off >> 22 & 1;
    const uint32_t j1 = !(i1 ^ s), j2 = !(i2 ^ s);
    const uint16_t hi = (uint16_t)(0xF000 | s << 10 | ((uint32_t)off >> 12 & 0x3ff));
    const uint16_t lo = (uint16_t)(0xD000 | j1 << 13 | j2 << 11 | ((uint32_t)off >> 1 & 0x7ff));
    memcpy(out, &hi, 2);
    memcpy(out + 2, &lo, 2);
}

/* Points the BL at site (which must call `from`) at a new Thumb stub that
 * jumps to fn. stub is 8 bytes of writable memory, 4-byte aligned. */
static int redirect_bl(uint32_t site, uint32_t from, uint8_t *stub, void *fn)
{
    uint8_t want[4], now[4];
    thumb_bl(site, from, want);
    memcpy(now, (void *)(uintptr_t)site, 4);
    const int64_t dist = (int64_t)(uintptr_t)stub - (int64_t)site;
    if (memcmp(now, want, 4) || dist > (1 << 24) - 8 || dist < -(1 << 24)) {
        fprintf(stderr, "[dcrt] patch %#x: unexpected code, left as is\n", site);
        return -1;
    }
    static const uint8_t code[4] = {0xDF, 0xF8, 0x00, 0xF0}; /* ldr.w pc, [pc, #0] */
    const uint32_t target = (uint32_t)(uintptr_t)fn;
    memcpy(stub, code, 4);
    memcpy(stub + 4, &target, 4);
    __builtin___clear_cache((char *)stub, (char *)stub + 8);
    uint8_t bl[4];
    thumb_bl(site, (uint32_t)(uintptr_t)stub, bl);
    uint8_t *p = (uint8_t *)(uintptr_t)site;
    uint8_t *page = (uint8_t *)((uintptr_t)p & ~(uintptr_t)4095);
    const size_t len = (size_t)(p + 4 - page + 4095) & ~(size_t)4095;
    if (mprotect(page, len, PROT_READ | PROT_WRITE | PROT_EXEC))
        return -1;
    memcpy(p, bl, 4);
    mprotect(page, len, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)p, (char *)p + 4);
    fprintf(stderr, "[dcrt] patch %#x: now calls %p\n", site, fn);
    return 0;
}

static uint8_t *stub_page(uint32_t base, uint32_t size)
{
    if (!g_stub_page) {
        /* Within BL range: a page just after the game's code. */
        const uintptr_t want = ((uintptr_t)base + size + 4095) & ~(uintptr_t)4095;
        uint8_t *page = mmap((void *)want, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        g_stub_page = page == MAP_FAILED ? NULL : page;
    }
    return g_stub_page;
}

static void install_save_rows(uint32_t base, uint32_t size)
{
    const char *v = getenv("DCRT_SAVE_ROWS");
    if (v && !strcmp(v, "0"))
        return;
    uint8_t *page = stub_page(base, size);
    if (!page)
        return;
    dc_download_fn_cont = g_sites->download_fn | 1;
    g_save_rows = !redirect_bl(g_sites->download_bl, g_sites->download_fn, page, (void *)dc_download_row_tramp);
}

/* Writes n bytes at addr in the game's code. Checks nothing. */
static int poke(uint32_t addr, const uint8_t *bytes, size_t n)
{
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    uint8_t *page = (uint8_t *)((uintptr_t)p & ~(uintptr_t)4095);
    const size_t len = (size_t)(p + n - page + 4095) & ~(size_t)4095;
    if (mprotect(page, len, PROT_READ | PROT_WRITE | PROT_EXEC))
        return -1;
    memcpy(p, bytes, n);
    mprotect(page, len, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)p, (char *)p + n);
    return 0;
}

/* Hides Upload Save Data, the second title menu row (PSN cross-save, which
 * can't work here). The menu adds its rows one by one at startup and the
 * list takes its row count from them, so the cursor follows. The tables
 * that map the cursor row to the menu state and to the help text are
 * shifted up by one to match. Every place is checked first, and nothing
 * is changed unless all of them hold the expected bytes.
 * DCRT_HIDE_UPLOAD=0 keeps the row; DCRT_HIDE_UPLOAD=keep6 hides it but
 * leaves the row layout vector at 6 entries. */
static void hide_upload_row(void)
{
    const char *v = getenv("DCRT_HIDE_UPLOAD");
    if (v && !strcmp(v, "0"))
        return;
    struct {
        uint32_t addr;
        uint8_t n, from[12], to[12];
    } k[] = {
        /* bl (add the "Upload Save Data" label) -> two nops */
        {g_sites->upload_bl, 4, {0}, {0x00, 0xbf, 0x00, 0xbf}},
        /* movs r1, #6 -> #5: the per-row vector */
        {g_sites->rowvec, 2, {0x06, 0x21}, {0x05, 0x21}},
        /* row -> menu state: 2,3,4,5,6,8 -> 2,4,5,6,8 */
        {g_sites->state_tab, 12, {0x11, 0, 0x1a, 0, 0x23, 0, 0x2c, 0, 0x35, 0, 0x3e, 0},
         {0x11, 0, 0x23, 0, 0x2c, 0, 0x35, 0, 0x3e, 0, 0x3e, 0}},
        /* row -> help text: 354,355,356,357,358,360 -> 354,356,357,358,360 */
        {g_sites->help_tab, 12, {0x06, 0, 0x09, 0, 0x0c, 0, 0x0f, 0, 0x12, 0, 0x15, 0},
         {0x06, 0, 0x0c, 0, 0x0f, 0, 0x12, 0, 0x15, 0, 0x15, 0}},
    };
    thumb_bl(g_sites->upload_bl, g_sites->upload_call, k[0].from);
    const unsigned n = sizeof(k) / sizeof(k[0]);
    const int keep6 = v && !strcmp(v, "keep6");
    for (unsigned i = 0; i < n; i++)
        if (memcmp((void *)(uintptr_t)k[i].addr, k[i].from, k[i].n)) {
            fprintf(stderr, "[dcrt] patch %#x: unexpected code, Upload Save Data left in the menu\n", k[i].addr);
            return;
        }
    for (unsigned i = 0; i < n; i++)
        if (!(keep6 && k[i].addr == g_sites->rowvec) && poke(k[i].addr, k[i].to, k[i].n))
            fprintf(stderr, "[dcrt] patch %#x: could not write\n", k[i].addr);
    fprintf(stderr, "[dcrt] title menu: Upload Save Data hidden%s\n", keep6 ? " (row vector kept at 6)" : "");
}

int guest_save_rows_active(void)
{
    return g_save_rows;
}

void guest_patch_install(uint32_t base, uint32_t size)
{
    /* Only in the game itself: another executable (the synthetic test,
     * another build) may not even map these addresses. */
    g_sites = NULL;
    for (unsigned i = 0; i < sizeof(k_sites) / sizeof(k_sites[0]) && !g_sites; i++) {
        const MenuSites *t = &k_sites[i];
        if (t->upload_bl < base || (uint64_t)t->help_tab + 12 > (uint64_t)base + size)
            continue;
        /* The Store handler's first bytes and the Download BL tell the
         * releases apart. */
        uint8_t bl[4];
        thumb_bl(t->download_bl, t->download_fn, bl);
        if (!memcmp((void *)(uintptr_t)t->store_row, (const uint8_t[]){0x2d, 0xe9, 0xf0, 0x47}, 4) &&
            !memcmp((void *)(uintptr_t)t->download_bl, bl, 4))
            g_sites = t;
    }
    if (!g_sites) {
        fprintf(stderr, "[dcrt] title menu: unknown game version, menu left as is\n");
        return;
    }
    fprintf(stderr, "[dcrt] title menu: %s layout\n", g_sites->name);
    dc_store_row_cont = (g_sites->store_row + 8) | 1;
    install_save_rows(base, size);
    hide_upload_row();
    const char *v = getenv("DCRT_STORE_ROW");
    g_store_row_mode = !v || !*v || !strcmp(v, "confirm") ? ROW_CONFIRM
                       : !strcmp(v, "now")                ? ROW_NOW
                       : !strcmp(v, "probe")              ? ROW_PROBE
                                                          : ROW_OFF;
    const char *e = getenv("DCRT_STORE_EXIT");
    if (e && !strcmp(e, "0"))
        g_store_row_mode = ROW_OFF;
    if (g_store_row_mode == ROW_OFF)
        return;
    static const uint8_t k_store_row[8] = {0x2d, 0xe9, 0xf0, 0x47, 0x07, 0x1c, 0x88, 0x46};
    if (!(g_sites->store_row & 3)) {
        if (guest_hook_thumb(g_sites->store_row, k_store_row, (void *)dc_store_row_tramp))
            g_store_row_mode = ROW_OFF;
        return;
    }
    /* Not 4-byte aligned (PCSH00050), so the entry hook can't go there:
     * point the menu's call to it at a stub instead, as for Download. */
    uint8_t *page = stub_page(base, size);
    dc_store_fn_cont = g_sites->store_row | 1;
    if (!page || memcmp((void *)(uintptr_t)g_sites->store_row, k_store_row, 8) ||
        redirect_bl(g_sites->store_bl, g_sites->store_row, page + 8, (void *)dc_store_bl_tramp))
        g_store_row_mode = ROW_OFF;
}
