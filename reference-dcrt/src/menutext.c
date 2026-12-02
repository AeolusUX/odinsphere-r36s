/* SPDX-License-Identifier: GPL-3.0-or-later
 * Renames the title menu's "PlayStation Store" entry to "Exit Game" (the
 * entry itself quits, see sceAppUtilStoreBrowse in hle_net.c).
 *
 * The menu text is the game's system message sheet (SystemMsg_US.fms in
 * DRACRO.CPK), which the game unpacks into its own memory: "FMSB", u32 size,
 * u32 header size 0x20, u32 string count at +0x14, a table of one u32 per
 * string (zero in the file, filled in by the game), then the strings,
 * NUL-terminated UTF-8. Nothing on disk is changed. Once the game has read
 * the archive, a worker thread looks for the unpacked sheet in the game's
 * memory blocks a few times, with growing gaps, and edits three strings in
 * place, each only if it still holds the expected original text (k_edits):
 * the Store entry, its help text and confirmation become Exit Game, and the
 * Download Save Data entry and its texts become Import Save. The Asian
 * release (PCSH00050) has Traditional Chinese and Korean sheets with the same
 * rows; each edit applies only to its own sheet.
 * The new texts are no longer than the old. When the game has filled the
 * string table, the rest of an old string is left after the new NUL; if the
 * table is still empty (the game may count strings by walking them), the new
 * text is padded with spaces instead so the string count never changes.
 * Memory is read and written with process_vm_readv/writev, so a block freed
 * mid-scan is a failed read, not a crash. DCRT_EXIT_LABEL=0 turns it off.
 * DCRT_FMS_DUMP=<folder> also saves every message sheet found (any size,
 * any language) there as fms_<size>.bin, to add other releases' texts.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "menutext.h"

#define FMS_HEADER 0x20u
/* The sheets edited: header size field and string count. The Asian sheet's
 * last strings run past its size field, so a cut-off last string ends the
 * walk rather than rejecting the sheet. */
static const struct {
    uint32_t size, count;
} k_sheets[] = {
    {0xbbe0u, 0x57fu}, /* SystemMsg_US.fms (PCSE00019), 48,144 bytes */
    {0xd570u, 0x5feu}, /* SystemMsg_CT.fms (PCSH00050), 54,640 bytes */
    {0xfe80u, 0x5feu}, /* SystemMsg_KR.fms (PCSH00050), 65,152 bytes */
};
#define NSHEETS (sizeof(k_sheets) / sizeof(k_sheets[0]))
#define FMS_MAX (0xfe80u + FMS_HEADER) /* the size field leaves out the header */

/* Matched by text, so the strings' numbers don't matter: a string is
 * edited when it equals `from`, or, with `also` set, when it starts with
 * `from` and contains `also`. save_row: only when the Download row really
 * imports (guest_patch.c). */
#define US 0
#define CT 1
#define KR 2
static const struct {
    int sheet;
    const char *from, *also, *to;
    int save_row;
} k_edits[] = {
    {US, "PlayStation$Store", NULL, "Exit Game", 0},
    {US, "Accessing ##(PSSTORE).", NULL, "Quit to the launcher.", 0},
    {US, "Connect to ##(PSSTORE)?", NULL, "Exit the game?", 0},
    {US, "Download Save Data", NULL, "Import Save", 1},
    /* the help line under the menu */
    {US, "You can share save data between", "##(DOWNLOAD) save data from the server",
     "Load a save from the save-import folder.\nYour current save is backed up first.", 1},
    /* the box shown when the row is chosen */
    {US, "In order to share save data between", "##(DOWNLOAD) from the server",
     "Imports the save in the save-import folder.\nYour current save is backed up first.\n"
     "The game then closes; start it again to play it.",
     1},
    /* PCSH00050 (Traditional Chinese), same rows */
    {CT, "PlayStation$Store", NULL, "結束遊戲", 0},
    {CT, "連接至##(PSSTORE)。", NULL, "返回啟動器。", 0},
    {CT, "確定要連接##(PSSTORE)嗎？", NULL, "確定要結束遊戲嗎？", 0},
    {CT, "下載保存資料", NULL, "匯入保存資料", 1},
    {CT, "您可在##(PSV)", "自伺服器##(DOWNLOAD)保存資料",
     "從save-import資料夾載入保存資料。\n載入前會先備份目前的保存資料。", 1},
    {CT, "為在##(PSV)", "自伺服器##(DOWNLOAD)保存資料",
     "匯入save-import資料夾中的保存資料。\n匯入前會先備份目前的保存資料。\n之後遊戲會關閉，請重新啟動遊戲。", 1},
    /* PCSH00050 with language=korean: the save rows are in English there */
    {KR, "PlayStation$Store", NULL, "게임 종료", 0},
    {KR, "##(PSSTORE)에 접속합니다", NULL, "런처로 돌아갑니다", 0},
    {KR, "##(PSSTORE)에 접속하겠습니까?", NULL, "게임을 종료하겠습니까?", 0},
    {KR, "Download SaveData", NULL, "Import Save", 1},
    {KR, "##(PSV)・##(PS3)에서 저장 데이터를 공유할 수", "##(DOWNLOAD)합니다",
     "save-import 폴더의 저장 데이터를 불러옵니다\n먼저 현재 저장 데이터를 백업합니다", 1},
    {KR, "##(PSV)・##(PS3)에서 저장 데이터를 공유하기 위해\n서버로부터", "##(DOWNLOAD)합니다",
     "save-import 폴더의 저장 데이터를 가져옵니다\n먼저 현재 저장 데이터를 백업합니다\n"
     "그 후 게임이 종료되니 다시 시작해 주세요",
     1},
};
int guest_save_rows_active(void) __attribute__((weak));
#define NEDITS (sizeof(k_edits) / sizeof(k_edits[0]))

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_started, g_armed, g_done;
#define MAX_FDS 1024
static unsigned char g_cpk_fd[MAX_FDS];

static int enabled(void)
{
    const char *v = getenv("DCRT_EXIT_LABEL");
    const char *s = getenv("DCRT_STORE_EXIT");
    return !(v && !strcmp(v, "0")) && !(s && !strcmp(s, "0"));
}

static int read_mem(uintptr_t addr, void *out, size_t n)
{
    struct iovec local = {out, n}, remote = {(void *)addr, n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)n ? 0 : -1;
}

static int write_mem(uintptr_t addr, const void *in, size_t n)
{
    struct iovec local = {(void *)in, n}, remote = {(void *)addr, n};
    return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)n ? 0 : -1;
}

/* Checks a sheet found at `at` (a copy is in `sheet`) and edits it.
 * Returns the number of strings changed, or -1 if it isn't the sheet. */
static int edit_sheet(uintptr_t at, uint8_t *sheet)
{
    uint32_t size, header, count;
    memcpy(&size, sheet + 4, 4);
    memcpy(&header, sheet + 8, 4);
    memcpy(&count, sheet + 0x14, 4);
    unsigned kind = 0;
    while (kind < NSHEETS && (size != k_sheets[kind].size || count != k_sheets[kind].count))
        kind++;
    if (kind == NSHEETS || header != FMS_HEADER)
        return -1;
    size += FMS_HEADER; /* the size field leaves out the header */
    const uint32_t strings = FMS_HEADER + count * 4;
    const int save_rows = guest_save_rows_active && guest_save_rows_active();
    int changed = 0;
    uint32_t p = strings;
    for (unsigned i = 0; i < count && p < size; i++) {
        const uint8_t *z = memchr(sheet + p, 0, size - p);
        if (!z)
            break; /* the last string runs past the size field */
        const uint32_t next = (uint32_t)(z - sheet) + 1;
        const char *cur = (const char *)sheet + p;
        for (unsigned k = 0; k < NEDITS; k++) {
            if ((int)kind != k_edits[k].sheet || (k_edits[k].save_row && !save_rows))
                continue;
            if (k_edits[k].also ? strncmp(cur, k_edits[k].from, strlen(k_edits[k].from)) ||
                                      !strstr(cur, k_edits[k].also)
                                : strcmp(cur, k_edits[k].from) != 0)
                continue;
            const size_t old_len = strlen(cur), new_len = strlen(k_edits[k].to);
            if (new_len > old_len || old_len >= 256) {
                fprintf(stderr, "[dcrt] exit label: string %u is shorter than its new text, left as is\n", i);
                continue;
            }
            uint32_t table;
            memcpy(&table, sheet + FMS_HEADER + i * 4, 4);
            char text[256];
            memset(text, ' ', old_len);
            memcpy(text, k_edits[k].to, new_len);
            size_t n = old_len;
            if (table) { /* the game indexes by the table: a shorter string is fine */
                text[new_len] = 0;
                n = new_len + 1;
            }
            if (!write_mem(at + p, text, n))
                changed++;
        }
        p = next;
    }
    return changed;
}

/* DCRT_FMS_DUMP: saves the sheet at addr (any size) once per size. */
static void dump_sheet(uintptr_t addr)
{
    const char *dir = getenv("DCRT_FMS_DUMP");
    if (!dir || !*dir)
        return;
    uint32_t hdr[6];
    if (read_mem(addr, hdr, sizeof hdr) || hdr[2] != FMS_HEADER || hdr[1] < 0x40 || hdr[1] > (4u << 20))
        return;
    static uint32_t seen[64];
    for (unsigned i = 0; i < 64; i++) {
        if (seen[i] == hdr[1])
            return;
        if (!seen[i]) {
            seen[i] = hdr[1];
            break;
        }
    }
    const uint32_t len = hdr[1] + FMS_HEADER; /* the size field leaves out the header */
    uint8_t *b = malloc(len);
    if (b && !read_mem(addr, b, len)) {
        char path[1024];
        snprintf(path, sizeof path, "%s/fms_%u.bin", dir, hdr[1]);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(b, 1, len, f);
            fclose(f);
            fprintf(stderr, "[dcrt] exit label: saved a %u-byte sheet (%u strings) to %s\n", hdr[1], hdr[5], path);
        }
    }
    free(b);
}

/* One pass over the game's memory blocks. 1 when the sheet was found. */
static int scan_once(void)
{
    static void *base[512];
    static uint32_t size[512];
    const unsigned nb = hle_memblocks(base, size, 512);
    static uint8_t buf[(1 << 20) + 16];
    static uint8_t sheet[FMS_MAX];
    int found = 0;
    for (unsigned b = 0; b < nb; b++) {
        const uintptr_t start = (uintptr_t)base[b];
        for (uint32_t at = 0; at < size[b]; at += 1 << 20) {
            /* 16 bytes of overlap so a header across two chunks is seen. */
            size_t n = size[b] - at < (1u << 20) + 16 ? size[b] - at : (1u << 20) + 16;
            if (read_mem(start + at, buf, n))
                break;
            const uint8_t *q = buf;
            size_t left = n;
            if (getenv("DCRT_FMS_DUMP")) {
                const uint8_t *d = buf;
                size_t dl = n;
                while (dl >= 4) {
                    const uint8_t *h = memmem(d, dl, "FMSB", 4);
                    if (!h)
                        break;
                    dump_sheet(start + at + (uintptr_t)(h - buf));
                    dl -= (size_t)(h - d) + 1;
                    d = h + 1;
                }
            }
            while (left >= 8) {
                const uint8_t *hit = memmem(q, left, "FMSB", 4);
                if (!hit || left - (size_t)(hit - q) < 8)
                    break;
                uint32_t hsize;
                memcpy(&hsize, hit + 4, 4);
                unsigned kind = 0;
                while (kind < NSHEETS && hsize != k_sheets[kind].size)
                    kind++;
                if (kind == NSHEETS) {
                    left -= (size_t)(hit - q) + 1;
                    q = hit + 1;
                    continue;
                }
                const uintptr_t addr = start + at + (uintptr_t)(hit - buf);
                if (!read_mem(addr, sheet, hsize + FMS_HEADER)) {
                    const int r = edit_sheet(addr, sheet);
                    if (r >= 0) {
                        fprintf(stderr, "[dcrt] exit label: menu text at %#lx, %d strings changed\n",
                                (unsigned long)addr, r);
                        found = 1;
                    }
                }
                left -= (size_t)(hit - q) + 1;
                q = hit + 1;
            }
        }
    }
    return found;
}

static void *worker(void *arg)
{
    (void)arg;
    /* Seconds after each arming: the sheet is unpacked soon after the
     * archive read, but the first read of the archive comes early. */
    static const unsigned waits[] = {1, 2, 3, 5, 8, 12, 20, 30, 45, 60, 90, 120};
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_armed)
            pthread_cond_wait(&g_cv, &g_mu);
        g_armed = 0;
        pthread_mutex_unlock(&g_mu);
        int found = 0;
        for (unsigned w = 0; w < sizeof(waits) / sizeof(waits[0]) && !found; w++) {
            sleep(waits[w]);
            pthread_mutex_lock(&g_mu);
            const int rearmed = g_armed;
            pthread_mutex_unlock(&g_mu);
            if (rearmed)
                break; /* start the schedule again */
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            found = scan_once();
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (getenv("DCRT_TRACE_EXIT_LABEL"))
                fprintf(stderr, "[dcrt] exit label: scan %u took %.0f ms\n", w,
                        (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
        }
        if (found) {
            pthread_mutex_lock(&g_mu);
            g_done = 1;
            pthread_mutex_unlock(&g_mu);
            return NULL;
        }
    }
}

static void arm(void)
{
    pthread_mutex_lock(&g_mu);
    if (!g_done) {
        if (!g_started) {
            pthread_t t;
            if (!pthread_create(&t, NULL, worker, NULL)) {
                pthread_detach(t);
                g_started = 1;
            }
        }
        g_armed = 1;
        pthread_cond_signal(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
}

void menutext_note_open(int fd, const char *path)
{
    if (fd < 0 || fd >= MAX_FDS)
        return;
    const size_t n = path ? strlen(path) : 0;
    g_cpk_fd[fd] = n > 4 && !strcasecmp(path + n - 4, ".cpk") && enabled();
}

void menutext_note_read(int fd, int64_t offset, uint32_t size)
{
    if (fd < 0 || fd >= MAX_FDS || !g_cpk_fd[fd])
        return;
    static int first = 1;
    /* SystemMsg_US.fms sits at 0x363ea000 in the USA archive: reading it
     * restarts the schedule. Any first archive read starts it too. */
    const int64_t fms = 0x363ea000;
    if (first || (offset <= fms && offset + size > fms)) {
        first = 0;
        arm();
    }
}

int menutext_watching(int fd)
{
    return fd >= 0 && fd < MAX_FDS && g_cpk_fd[fd];
}

void menutext_note_close(int fd)
{
    if (fd >= 0 && fd < MAX_FDS)
        g_cpk_fd[fd] = 0;
}
