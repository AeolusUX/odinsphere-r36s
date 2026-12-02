/* SPDX-License-Identifier: GPL-3.0-or-later
 * File IO. Vita device paths are mapped onto host folders:
 *   app0:          -> DCRT_APP0 (default: current directory)
 *   savedata0:, ux0:data/ -> DCRT_SAVE (default: ./save)
 *   addcont0:      -> DCRT_ADDCONT (default: ./addcont), DLC
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "savemgr.h"
#include "menutext.h"

#define SCE_O_RDONLY 0x0001
#define SCE_O_WRONLY 0x0002
#define SCE_O_APPEND 0x0100
#define SCE_O_CREAT 0x0200
#define SCE_O_TRUNC 0x0400
#define SCE_O_EXCL 0x0800

#define SCE_S_IFDIR 0x1000
#define SCE_S_IFREG 0x2000

static int map_path(const char *vita, char *out, size_t outlen)
{
    const char *rest;
    const char *root;
    if (strncmp(vita, "app0:", 5) == 0) {
        root = hle_app0_dir();
        rest = vita + 5;
    } else if (strncmp(vita, "savedata0:", 10) == 0) {
        root = hle_save_dir();
        rest = vita + 10;
    } else if (strncmp(vita, "ux0:data/", 9) == 0) {
        root = hle_save_dir();
        rest = vita + 9;
    } else if (strncmp(vita, "addcont0:", 9) == 0) {
        const char *d = getenv("DCRT_ADDCONT");
        root = d && *d ? d : "./addcont";
        rest = vita + 9;
    } else {
        fprintf(stderr, "[dcrt] io: unmapped path %s\n", vita);
        return -1;
    }
    while (*rest == '/')
        rest++;
    if (strstr(rest, "..")) {
        fprintf(stderr, "[dcrt] io: refusing path %s\n", vita);
        return -1;
    }
    int n = snprintf(out, outlen, "%s/%s", root, rest);
    return n > 0 && (size_t)n < outlen ? 0 : -1;
}

/* Add-on content (the Voice Pack DLC). There is no licence system here:
 * the call succeeds only when the player copied that pack's folder into
 * addcont/, and otherwise answers as a Vita does for a pack it doesn't own.
 * Encrypted pack files can't be read either way. */
static int hle_sceAppUtilDrmOpen(const char *id, void *mount_point)
{
    (void)mount_point;
    char name[18] = {0};
    if (id)
        memcpy(name, id, 17);
    for (char *c = name; *c; c++)
        if (*c == '/' || *c == '.')
            *c = '_';
    const char *d = getenv("DCRT_ADDCONT");
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/%s", d && *d ? d : "./addcont", name);
    struct stat st;
    const int found = name[0] && stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
    fprintf(stderr, "[dcrt] sceAppUtilDrmOpen(%s): %s\n", name, found ? "found" : "not installed");
    return found ? 0 : (int)0x80100660; /* SCE_APPUTIL_ERROR_DRM_NO_ENTITLEMENT */
}

static int hle_sceIoOpen(const char *path, int flags, int mode)
{
    char host[1024];
    if (map_path(path, host, sizeof(host)))
        return SCE_ERRNO(ENOENT);
    int f = 0;
    int rw = flags & (SCE_O_RDONLY | SCE_O_WRONLY);
    f |= rw == (SCE_O_RDONLY | SCE_O_WRONLY) ? O_RDWR
         : rw == SCE_O_WRONLY               ? O_WRONLY
                                            : O_RDONLY;
    if (flags & SCE_O_APPEND) f |= O_APPEND;
    if (flags & SCE_O_CREAT) f |= O_CREAT;
    if (flags & SCE_O_TRUNC) f |= O_TRUNC;
    if (flags & SCE_O_EXCL) f |= O_EXCL;
    int fd = open(host, f | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (getenv("DCRT_TRACE_IO"))
            fprintf(stderr, "[dcrt] io: open %s failed: %s\n", path, strerror(errno));
        return SCE_ERRNO(errno);
    }
    if (getenv("DCRT_TRACE_IO"))
        fprintf(stderr, "[dcrt] io: open %s -> %d\n", path, fd);
    menutext_note_open(fd, path);
    return fd;
}

static int hle_sceIoClose(int fd)
{
    menutext_note_close(fd);
    return close(fd) ? SCE_ERRNO(errno) : 0;
}

static int trace_reads(void)
{
    static int left = -1;
    if (left < 0)
        left = getenv("DCRT_TRACE_IO") ? 40 : 0;
    return left > 0 ? left-- : 0;
}

static uint32_t crc32_of(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static void log_chunks(const char *what, const uint8_t *buf, size_t n)
{
    for (size_t at = 0; at < n; at += 1048576) {
        size_t len = n - at < 1048576 ? n - at : 1048576;
        const uint8_t *q = buf + at;
        fprintf(stderr, "[dcrt] io: %s +%#zx len %#zx crc %08x first %02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x\n",
                what, at, len, crc32_of(q, len), q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9],
                q[10], q[11], q[12], q[13], q[14], q[15]);
    }
}

static int hle_sceIoRead(int fd, void *buf, uint32_t size)
{
    if (menutext_watching(fd))
        menutext_note_read(fd, (int64_t)lseek(fd, 0, SEEK_CUR), size);
    ssize_t n = read(fd, buf, size);
    if (getenv("DCRT_TRACE_IO"))
    {
        fprintf(stderr, "[dcrt] io: read fd %d size %u -> %d\n", fd, size, (int)n);
        if (n >= 65536)
            log_chunks("read", buf, (size_t)n);
    }
    return n < 0 ? SCE_ERRNO(errno) : (int)n;
}

static int hle_sceIoWrite(int fd, const void *buf, uint32_t size)
{
    ssize_t n = write(fd, buf, size);
    return n < 0 ? SCE_ERRNO(errno) : (int)n;
}

static int hle_sceIoPread(int fd, void *buf, uint32_t size, int64_t off)
{
    menutext_note_read(fd, off, size);
    ssize_t n = pread(fd, buf, size, (off_t)off);
    if (trace_reads())
        fprintf(stderr, "[dcrt] io: pread fd %d size %u off %lld -> %d\n", fd, size, (long long)off, (int)n);
    return n < 0 ? SCE_ERRNO(errno) : (int)n;
}

static int64_t hle_sceIoLseek(int fd, int64_t off, int whence)
{
    off_t r = lseek(fd, (off_t)off, whence);
    return r < 0 ? (int64_t)SCE_ERRNO(errno) : (int64_t)r;
}

static int hle_ok(void) { return 0; }

/* Save data. The game's files live under savedata0: (DCRT_SAVE). Slot
 * parameters (SceAppUtilSaveDataSlotParam, 0x34C bytes) are kept as
 * savedata0:sce_sys/dcrt_slotN. A missing slot is reported as not found, as
 * on a first boot. Layouts follow vitasdk's psp2/apputil.h. */
#define SLOT_PARAM_SIZE 0x34C
#define APPUTIL_SLOT_NOT_FOUND 0x80100820 /* the game handles this as "no save yet" */

static int slot_path(unsigned slot, char *host, size_t len)
{
    char vita[64];
    snprintf(vita, sizeof(vita), "savedata0:sce_sys/dcrt_slot%u", slot);
    return map_path(vita, host, len);
}

/* For other modules (ScePvf user font files). 0 on success. */
int hle_map_path(const char *vita, char *host, size_t len)
{
    return map_path(vita, host, len);
}

/* Creates every missing parent folder of `path`. */
static void make_parents(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *q = tmp + 1; *q; q++) {
        if (*q != '/')
            continue;
        *q = 0;
        mkdir(tmp, 0755);
        *q = '/';
    }
}

static int write_slot(unsigned slot, const void *param)
{
    char host[1024];
    uint8_t buf[SLOT_PARAM_SIZE];
    if (slot_path(slot, host, sizeof(host)))
        return -1;
    memset(buf, 0, sizeof(buf));
    if (param)
        memcpy(buf, param, sizeof(buf));
    make_parents(host);
    return savemgr_write_file(host, buf, sizeof(buf), 0, 1) ? -1 : 0;
}

/* Size of the files in the save folder (not sce_sys), in KB rounded up. */
static uint32_t save_folder_kb(void)
{
    char host[1024];
    if (map_path("savedata0:", host, sizeof(host)))
        return 0;
    DIR *d = opendir(host);
    if (!d)
        return 0;
    uint64_t total = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char path[1400];
        snprintf(path, sizeof(path), "%s/%s", host, e->d_name);
        struct stat st;
        if (!stat(path, &st) && S_ISREG(st.st_mode))
            total += (uint64_t)st.st_size;
    }
    closedir(d);
    return (uint32_t)((total + 1023) / 1024);
}

static int hle_sceAppUtilSaveDataSlotGetParam(unsigned slot, void *param, const void *mount_point)
{
    char host[1024];
    (void)mount_point;
    if (slot_path(slot, host, sizeof(host)) || access(host, F_OK)) {
        fprintf(stderr, "[dcrt] apputil: slot %u param: not found\n", slot);
        return (int)APPUTIL_SLOT_NOT_FOUND;
    }
    if (param) {
        uint8_t *p = param;
        memset(p, 0, SLOT_PARAM_SIZE);
        FILE *f = fopen(host, "rb");
        if (f) {
            size_t n = fread(p, 1, SLOT_PARAM_SIZE, f);
            (void)n;
            fclose(f);
        }
        /* The system, not the game, fills these on a Vita: status 0
         * (available), sizeKB of the save folder, and the time of the
         * last save as local SceDateTime. */
        uint32_t status = 0, kb = save_folder_kb();
        memcpy(p, &status, 4);
        memcpy(p + 0x308, &kb, 4);
        struct stat st;
        if (!stat(host, &st)) {
            struct tm tm;
            localtime_r(&st.st_mtime, &tm);
            uint16_t v[6] = {(uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_mday,
                             (uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec};
            memcpy(p + 0x30C, v, 12);
            memset(p + 0x318, 0, 4);
        }
        fprintf(stderr, "[dcrt] apputil: slot %u param: found, %u KB, userParam %d\n", slot, kb,
                *(int32_t *)(p + 0x304));
    } else
        fprintf(stderr, "[dcrt] apputil: slot %u param: found\n", slot);
    return 0;
}

/* Vita paths in save calls may be relative to the mount point. */
static int save_path(const char *path, char *host, size_t len)
{
    char vita[512];
    if (!path)
        return -1;
    if (strchr(path, ':'))
        snprintf(vita, sizeof(vita), "%s", path);
    else
        snprintf(vita, sizeof(vita), "savedata0:%s", path);
    return map_path(vita, host, len);
}

/* SceAppUtilSaveDataFileSlot: id@0 slotParam@4 (0x28 bytes).
 * SceAppUtilSaveDataFile: filePath@0 buf@4 bufSize@8 offset@0x10 (int64)
 * mode@0x18 progDelta@0x1C (0x40 bytes). Mode 0 writes at the offset,
 * 1 also truncates, 2 creates a folder. */
static int hle_sceAppUtilSaveDataDataSave(const uint8_t *slot, const uint8_t *files, unsigned count,
                                          const void *mount_point, uint32_t *required_kb)
{
    (void)mount_point;
    if (required_kb)
        *required_kb = 0;
    if (slot) {
        uint32_t id;
        const void *param;
        memcpy(&id, slot, 4);
        memcpy(&param, slot + 4, 4);
        char host[1024];
        /* A new slot parameter for a slot that exists: the game is
         * overwriting that save slot, so keep a copy first. */
        const int exists = !slot_path(id, host, sizeof(host)) && !access(host, F_OK);
        savemgr_before_save(param && exists ? (int)id : -1);
        if (param || !exists) {
            if (write_slot(id, param))
                fprintf(stderr, "[dcrt] apputil: could not write slot %u\n", id);
        }
        fprintf(stderr, "[dcrt] apputil: save into slot %u (%s param), %u files\n", id, param ? "new" : "same", count);
    } else {
        savemgr_before_save(-1);
        fprintf(stderr, "[dcrt] apputil: save, no slot, %u files\n", count);
    }
    for (unsigned i = 0; files && i < count; i++) {
        const uint8_t *e = files + i * 0x40;
        const char *path;
        const void *buf;
        uint32_t size, mode;
        int64_t offset;
        memcpy(&path, e, 4);
        memcpy(&buf, e + 4, 4);
        memcpy(&size, e + 8, 4);
        memcpy(&offset, e + 0x10, 8);
        memcpy(&mode, e + 0x18, 4);
        char host[1024];
        if (save_path(path, host, sizeof(host))) {
            fprintf(stderr, "[dcrt] apputil:   bad path %s\n", path ? path : "(null)");
            return (int)0x80100600; /* SCE_APPUTIL_ERROR_PARAMETER */
        }
        make_parents(host);
        if (mode == 2) {
            mkdir(host, 0755);
            fprintf(stderr, "[dcrt] apputil:   folder %s\n", path);
            continue;
        }
        if (buf && size && getenv("DCRT_TRACE_IO")) {
            fprintf(stderr, "[dcrt] apputil:   buf %p\n", buf);
            log_chunks("save", buf, size);
        }
        /* Written to a temporary file and renamed over the old one, so a
         * crash or flat battery mid-save leaves the previous save intact. */
        const int err = savemgr_write_file(host, buf, buf ? size : 0, offset, mode == 1);
        fprintf(stderr, "[dcrt] apputil:   file %s: %u bytes at %lld, mode %u -> %s\n", path, size,
                (long long)offset, mode, err ? strerror(err) : "ok");
        if (err) {
            savemgr_after_save();
            return (int)0x80100643; /* SCE_APPUTIL_ERROR_SAVEDATA_NO_SPACE_FS */
        }
    }
    savemgr_after_save();
    return 0;
}

/* SceAppUtilSaveDataRemoveItem: dataPath@0 mode@4 (0x2C bytes). */
static int hle_sceAppUtilSaveDataDataRemove(const uint8_t *slot, const uint8_t *items, unsigned count,
                                            const void *mount_point)
{
    (void)mount_point;
    savemgr_before_save(-1);
    for (unsigned i = 0; items && i < count; i++) {
        const char *path;
        memcpy(&path, items + i * 0x2C, 4);
        char host[1024];
        if (save_path(path, host, sizeof(host)))
            continue;
        int r = unlink(host);
        if (r && errno == EISDIR)
            r = rmdir(host);
        fprintf(stderr, "[dcrt] apputil: remove %s -> %d\n", path, r);
    }
    if (slot) {
        uint32_t id;
        memcpy(&id, slot, 4);
        fprintf(stderr, "[dcrt] apputil: remove in slot %u\n", id);
    }
    savemgr_after_save();
    return 0;
}

/* Save data dialog: there is no system UI here, so a dialog finishes at
 * once and the game carries on. */
static int g_savedialog_active;
static int hle_sceSaveDataDialogInit(const void *param)
{
    (void)param;
    fprintf(stderr, "[dcrt] apputil: save data dialog opened (finishes at once)\n");
    g_savedialog_active = 1;
    return 0;
}
static int hle_sceSaveDataDialogGetStatus(void) { return g_savedialog_active ? 2 : 0; } /* FINISHED / NONE */
static int hle_sceSaveDataDialogGetSubStatus(void) { return 0; }
static int hle_sceSaveDataDialogTerm(void)
{
    g_savedialog_active = 0;
    return 0;
}

static void to_datetime(uint8_t *dst, time_t t)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    uint16_t v[6] = {(uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1),
                     (uint16_t)tm.tm_mday, (uint16_t)tm.tm_hour,
                     (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec};
    memcpy(dst, v, 12);
    memset(dst + 12, 0, 4);
}

/* SceIoStat: mode@0 attr@4 size@8 ctime@16 atime@32 mtime@48, 0x58 bytes. */
static int hle_sceIoGetstat(const char *path, uint8_t *st)
{
    char host[1024];
    struct stat s;
    if (map_path(path, host, sizeof(host)))
        return SCE_ERRNO(ENOENT);
    if (stat(host, &s))
        return SCE_ERRNO(errno);
    memset(st, 0, 0x58);
    uint32_t mode = (S_ISDIR(s.st_mode) ? SCE_S_IFDIR : SCE_S_IFREG) | 0x16D;
    int64_t size = (int64_t)s.st_size;
    memcpy(st, &mode, 4);
    memcpy(st + 8, &size, 8);
    to_datetime(st + 16, s.st_ctime);
    to_datetime(st + 32, s.st_atime);
    to_datetime(st + 48, s.st_mtime);
    return 0;
}

static int hle_sceIoRemove(const char *path)
{
    char host[1024];
    if (map_path(path, host, sizeof(host)))
        return SCE_ERRNO(ENOENT);
    return unlink(host) ? SCE_ERRNO(errno) : 0;
}

const HleNamed hle_io_table[] = {
    HLE("SceLibKernel", sceIoOpen),
    HLE("SceAppUtil", sceAppUtilSaveDataSlotGetParam),
    HLE("SceAppUtil", sceAppUtilSaveDataDataSave),
    HLE("SceAppUtil", sceAppUtilSaveDataDataRemove),
    HLE("SceCommonDialog", sceSaveDataDialogInit),
    HLE("SceCommonDialog", sceSaveDataDialogGetStatus),
    HLE("SceCommonDialog", sceSaveDataDialogGetSubStatus),
    HLE("SceCommonDialog", sceSaveDataDialogTerm),
    HLE_AS("SceCommonDialog", "sceSaveDataDialogContinue", hle_ok),
    HLE_AS("SceCommonDialog", "sceSaveDataDialogFinish", hle_ok),
    HLE("SceAppUtil", sceAppUtilDrmOpen),
    HLE_AS("SceAppUtil", "sceAppUtilDrmClose", hle_ok),
    HLE("SceIofilemgr", sceIoClose),
    HLE("SceIofilemgr", sceIoRead),
    HLE("SceIofilemgr", sceIoWrite),
    HLE("SceLibKernel", sceIoPread),
    HLE("SceLibKernel", sceIoLseek),
    HLE("SceLibKernel", sceIoGetstat),
    HLE("SceLibKernel", sceIoRemove),
};
const unsigned hle_io_count = sizeof(hle_io_table) / sizeof(hle_io_table[0]);
