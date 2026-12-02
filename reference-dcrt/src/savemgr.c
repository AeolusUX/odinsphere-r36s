/* SPDX-License-Identifier: GPL-3.0-or-later
 * Local save management, see savemgr.h. Plain C on POSIX file calls: no
 * background service and no dependencies. The save folder is small (a few
 * files), so backups are whole-folder copies.
 */
#define _GNU_SOURCE
#include "savemgr.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "zipread.h"

#define AUTO_KEEP 10        /* automatic backups kept */
#define AUTO_GAP_S 120      /* at most one automatic backup per 2 minutes */
#define MANIFEST "sce_sys/dcrt_manifest"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static time_t g_last_auto, g_last_overwrite;

static int backups_on(void)
{
    const char *v = getenv("DCRT_SAVE_BACKUPS");
    return !v || strcmp(v, "0") != 0;
}

/* The folder that holds the save folder, and the two folders next to it. */
static void sibling(const char *name, char *out, size_t len)
{
    char save[1024];
    snprintf(save, sizeof(save), "%s", hle_save_dir());
    size_t n = strlen(save);
    while (n > 1 && save[n - 1] == '/')
        save[--n] = 0;
    char *slash = strrchr(save, '/');
    if (!slash)
        snprintf(out, len, "%s", name);
    else if (slash == save)
        snprintf(out, len, "/%s", name);
    else {
        *slash = 0;
        snprintf(out, len, "%s/%s", save, name);
    }
}

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++)
                k = (k >> 1) ^ (0xEDB88320u & (0u - (k & 1u)));
            table[i] = k;
        }
        ready = 1;
    }
    c = ~c;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

static int file_crc(const char *path, uint32_t *crc, uint64_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    uint8_t buf[65536];
    uint32_t c = 0;
    uint64_t total = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        c = crc32_update(c, buf, (size_t)n);
        total += (uint64_t)n;
    }
    close(fd);
    if (n < 0)
        return -1;
    *crc = c;
    *size = total;
    return 0;
}

static int copy_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    uint8_t buf[65536];
    ssize_t n;
    int bad = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, (size_t)n) != n) {
            bad = 1;
            break;
        }
    if (n < 0)
        bad = 1;
    if (fsync(out))
        bad = 1;
    close(in);
    close(out);
    return bad ? -1 : 0;
}

/* Copies the contents of folder `from` into folder `to` (made if missing).
 * Returns the number of files copied, or -1. */
static int copy_tree(const char *from, const char *to)
{
    mkdir(to, 0755);
    DIR *d = opendir(from);
    if (!d)
        return -1;
    int files = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char a[1400], b[1400];
        snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
        snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
        struct stat st;
        if (stat(a, &st))
            continue;
        if (S_ISDIR(st.st_mode)) {
            int n = copy_tree(a, b);
            if (n < 0) {
                files = -1;
                break;
            }
            files += n;
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(a, b)) {
                files = -1;
                break;
            }
            files++;
        }
    }
    closedir(d);
    return files;
}

static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            char p[1400];
            snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
            struct stat st;
            if (!lstat(p, &st) && S_ISDIR(st.st_mode))
                remove_tree(p);
            else
                unlink(p);
        }
        closedir(d);
    }
    rmdir(path);
}

/* Regular files under `dir` (recursively), at most `limit` deep. */
static int count_files(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st))
            continue;
        if (S_ISDIR(st.st_mode) && depth < 4)
            n += count_files(p, depth + 1);
        else if (S_ISREG(st.st_mode))
            n++;
    }
    closedir(d);
    return n;
}

/* A PS Vita save's slot table, sce_sys/sdslot.dat: magic, a used flag per
 * slot at 0x200, and each slot's SceAppUtilSaveDataSlotParam (0x34C bytes)
 * in a 0x400 block from 0x400 (the layout Vita3K reads too). */
#define SDSLOT_FLAGS 0x200
#define SDSLOT_DATA 0x400
#define SDSLOT_BLOCK 0x400
#define SDSLOT_SLOTS 256
#define SLOT_PARAM 0x34C
static const uint8_t k_sdslot_magic[4] = {'S', 'D', 'S', 'L'};

static int has_sdslot(const char *dir)
{
    char p[1100];
    snprintf(p, sizeof(p), "%s/sce_sys/sdslot.dat", dir);
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    uint8_t m[4] = {0};
    const int ok = fread(m, 1, 4, f) == 4 && !memcmp(m, k_sdslot_magic, 4);
    fclose(f);
    return ok;
}

static int looks_like_save_dcrt(const char *dir)
{
    char p[1100];
    snprintf(p, sizeof(p), "%s/sce_sys", dir);
    DIR *d = opendir(p);
    int ok = 0;
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (!strncmp(e->d_name, "dcrt_slot", 9))
            ok = 1;
    if (d)
        closedir(d);
    return ok;
}

/* A save made by dcrt has at least one slot file, sce_sys/dcrt_slotN; a
 * save copied from a PS Vita (decrypted) has sce_sys/sdslot.dat. */
static int looks_like_save(const char *dir)
{
    return looks_like_save_dcrt(dir) || has_sdslot(dir);
}

/* For a PS Vita save: writes sce_sys/dcrt_slotN for each used slot in
 * sdslot.dat. Returns the number of slots, -1 on error. */
static int slots_from_sdslot(const char *dir)
{
    char p[1100];
    snprintf(p, sizeof(p), "%s/sce_sys/sdslot.dat", dir);
    FILE *f = fopen(p, "rb");
    if (!f)
        return -1;
    static uint8_t buf[SDSLOT_DATA + SDSLOT_SLOTS * SDSLOT_BLOCK];
    const size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n < SDSLOT_DATA || memcmp(buf, k_sdslot_magic, 4))
        return -1;
    int slots = 0;
    for (unsigned i = 0; i < SDSLOT_SLOTS; i++) {
        const size_t at = SDSLOT_DATA + (size_t)i * SDSLOT_BLOCK;
        if (!buf[SDSLOT_FLAGS + i] || at + SLOT_PARAM > n)
            continue;
        char out[1200];
        snprintf(out, sizeof(out), "%s/sce_sys/dcrt_slot%u", dir, i);
        if (savemgr_write_file(out, buf + at, SLOT_PARAM, 0, 1))
            return -1;
        slots++;
    }
    return slots;
}

static void stamp(char *out, size_t len)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, len, "%Y%m%d-%H%M%S", &tm);
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Deletes the oldest `prefix` backups beyond `keep` (names sort by time). */
static void prune(const char *dir, const char *prefix, int keep)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    char *names[256];
    int n = 0;
    struct dirent *e;
    const size_t pl = strlen(prefix);
    while ((e = readdir(d)) && n < 256)
        if (!strncmp(e->d_name, prefix, pl))
            names[n++] = strdup(e->d_name);
    closedir(d);
    qsort(names, (size_t)n, sizeof(names[0]), name_cmp);
    for (int i = 0; i < n; i++) {
        if (i < n - keep) {
            char p[1400];
            snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
            remove_tree(p);
            fprintf(stderr, "[dcrt] save: removed old backup %s\n", names[i]);
        }
        free(names[i]);
    }
}

/* Must hold g_mu. */
static int backup_locked(const char *kind, char *name, size_t len)
{
    const char *save = hle_save_dir();
    if (count_files(save, 0) == 0)
        return -1; /* nothing saved yet */
    char dir[1100], ts[32], final[1300], tmp[1300];
    sibling("save-backups", dir, sizeof(dir));
    mkdir(dir, 0755);
    stamp(ts, sizeof(ts));
    snprintf(final, sizeof(final), "%s/%s-%s", dir, kind, ts);
    for (int k = 2; !access(final, F_OK) && k < 100; k++)
        snprintf(final, sizeof(final), "%s/%s-%s-%d", dir, kind, ts, k);
    snprintf(tmp, sizeof(tmp), "%s/.incomplete-%s-%s", dir, kind, ts);
    remove_tree(tmp);
    /* Copied into a hidden folder, then renamed: a backup folder with its
     * final name is always complete. */
    int files = copy_tree(save, tmp);
    if (files <= 0 || rename(tmp, final)) {
        fprintf(stderr, "[dcrt] save: %s backup failed (%s)\n", kind, strerror(errno));
        remove_tree(tmp);
        return -1;
    }
    const char *base = strrchr(final, '/') + 1;
    fprintf(stderr, "[dcrt] save: %s backup %s (%d files)\n", kind, base, files);
    if (name)
        snprintf(name, len, "%s", base);
    if (!strcmp(kind, "auto"))
        prune(dir, "auto-", AUTO_KEEP);
    return 0;
}

int savemgr_backup(const char *kind, char *name, size_t len)
{
    pthread_mutex_lock(&g_mu);
    int r = backup_locked(kind, name, len);
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* ---- manifest ------------------------------------------------------------ */

typedef struct {
    FILE *out;
    int mismatches, missing, checked;
    char lines[64][1200];
    int nlines;
} ManifestCtx;

static void list_files(const char *root, const char *rel, void (*fn)(const char *, const char *, void *), void *ctx)
{
    char dir[1400];
    snprintf(dir, sizeof(dir), "%s%s%s", root, *rel ? "/" : "", rel);
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char r[1200], p[1400];
        snprintf(r, sizeof(r), "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        snprintf(p, sizeof(p), "%s/%s", root, r);
        struct stat st;
        if (stat(p, &st))
            continue;
        if (S_ISDIR(st.st_mode))
            list_files(root, r, fn, ctx);
        else if (S_ISREG(st.st_mode) && strcmp(r, MANIFEST) && strcmp(r, MANIFEST ".tmp")
                 && strncmp(e->d_name, ".dcrt-tmp", 9))
            fn(p, r, ctx);
    }
    closedir(d);
}

static void write_line(const char *path, const char *rel, void *vctx)
{
    ManifestCtx *c = vctx;
    uint32_t crc;
    uint64_t size;
    if (!file_crc(path, &crc, &size))
        fprintf(c->out, "%08x %llu %s\n", crc, (unsigned long long)size, rel);
}

/* Must hold g_mu. */
static void write_manifest_locked(void)
{
    char path[1100], tmp[1200];
    snprintf(path, sizeof(path), "%s/%s", hle_save_dir(), MANIFEST);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s/sce_sys", hle_save_dir());
    mkdir(hle_save_dir(), 0755);
    mkdir(dir, 0755);
    ManifestCtx c = {0};
    c.out = fopen(tmp, "w");
    if (!c.out)
        return;
    fprintf(c.out, "# dcrt save manifest: crc32 size path (written after each save)\n");
    list_files(hle_save_dir(), "", write_line, &c);
    fflush(c.out);
    fsync(fileno(c.out));
    fclose(c.out);
    rename(tmp, path);
}

static void count_present(const char *path, const char *rel, void *vctx)
{
    (void)path;
    ManifestCtx *c = vctx;
    for (int i = 0; i < c->nlines; i++)
        if (!strcmp(c->lines[i], rel))
            return;
    c->mismatches++; /* a file the manifest doesn't know */
    fprintf(stderr, "[dcrt] save: check: %s is new since the last save\n", rel);
}

/* 1 when the save matches its manifest, 0 when it differs, -1 when there is
 * no manifest yet. Must hold g_mu. */
static int verify_locked(void)
{
    char path[1100];
    snprintf(path, sizeof(path), "%s/%s", hle_save_dir(), MANIFEST);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    ManifestCtx c = {0};
    char line[1400];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#')
            continue;
        unsigned crc;
        unsigned long long size;
        char rel[1200];
        if (sscanf(line, "%8x %llu %1199[^\n]", &crc, &size, rel) != 3)
            continue;
        if (c.nlines < 64)
            snprintf(c.lines[c.nlines++], sizeof(c.lines[0]), "%s", rel);
        char p[2400];
        snprintf(p, sizeof(p), "%s/%s", hle_save_dir(), rel);
        uint32_t have;
        uint64_t have_size;
        c.checked++;
        if (file_crc(p, &have, &have_size)) {
            c.missing++;
            fprintf(stderr, "[dcrt] save: check: %s is missing\n", rel);
        } else if (have != crc || have_size != size) {
            c.mismatches++;
            fprintf(stderr, "[dcrt] save: check: %s differs from the last save (%llu bytes, was %llu)\n", rel,
                    (unsigned long long)have_size, size);
        }
    }
    fclose(f);
    list_files(hle_save_dir(), "", count_present, &c);
    if (c.mismatches || c.missing)
        return 0;
    fprintf(stderr, "[dcrt] save: check: %d files match the last save\n", c.checked);
    return 1;
}

/* ---- startup: import, then check ---------------------------------------- */

/* An encrypted file looks like noise: almost no zero bytes. A real save is
 * mostly structured data with plenty of them. Checks SAVE0.DAT's first
 * 64 KB. */
static int looks_encrypted(const char *dir)
{
    char p[1400];
    snprintf(p, sizeof(p), "%s/SAVE0.DAT", dir);
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    static uint8_t b[65536];
    const size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    if (n < 4096)
        return 0;
    size_t zeros = 0;
    for (size_t i = 0; i < n; i++)
        zeros += !b[i];
    return zeros * 100 < n; /* under 1% zeros; noise has about 0.4% */
}

/* A save without slot info of its own: keeps the current save's slot
 * files (the slot only holds the title and date shown in the save list). */
static int slots_from_current(const char *dir)
{
    char from[1100], to[1400];
    snprintf(from, sizeof(from), "%s/sce_sys", hle_save_dir());
    DIR *d = opendir(from);
    if (!d)
        return 0;
    snprintf(to, sizeof(to), "%s/sce_sys", dir);
    mkdir(to, 0755);
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (!strncmp(e->d_name, "dcrt_slot", 9)) {
            char a[1400], b[1500];
            snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
            snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
            n += !copy_file(a, b);
        }
    closedir(d);
    if (n)
        fprintf(stderr, "[dcrt] save: no slot table in the import, kept the current save's slot info\n");
    return n;
}

/* Unpacks each .zip in dir into dir/<name>-unzipped/, then removes it. */
static void unzip_imports(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    char zips[16][256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 16) {
        const size_t l = strlen(e->d_name);
        if (l > 4 && !strcasecmp(e->d_name + l - 4, ".zip"))
            snprintf(zips[n++], sizeof(zips[0]), "%s", e->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        char zip[1400], to[1400];
        snprintf(zip, sizeof(zip), "%s/%s", dir, zips[i]);
        snprintf(to, sizeof(to), "%s/%.*s-unzipped", dir, (int)strlen(zips[i]) - 4, zips[i]);
        remove_tree(to);
        const int files = zip_extract_all(zip, to);
        fprintf(stderr, "[dcrt] save: %s: %d files unpacked\n", zips[i], files);
        if (files > 0)
            unlink(zip);
        else
            remove_tree(to);
    }
}

/* A save folder: the port's own (sce_sys/dcrt_slotN), or one copied from a
 * PS Vita (SAVE0.DAT, with or without sce_sys/sdslot.dat). */
static int is_save_folder(const char *dir)
{
    if (looks_like_save(dir))
        return 1;
    char p[1400];
    snprintf(p, sizeof(p), "%s/SAVE0.DAT", dir);
    return access(p, F_OK) == 0;
}

/* Counts the save folders at or below dir (to depth 3); the last found
 * goes to out. */
static int find_save(const char *dir, int depth, char *out, size_t len)
{
    if (is_save_folder(dir)) {
        snprintf(out, len, "%s", dir);
        return 1;
    }
    if (depth >= 3)
        return 0;
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "sce_sys"))
            continue;
        char sub[1400];
        snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
        struct stat st;
        if (!stat(sub, &st) && S_ISDIR(st.st_mode))
            found += find_save(sub, depth + 1, out, len);
    }
    closedir(d);
    return found;
}

/* 1 imported, 0 nothing to import, -1 not imported; why gets a short reason. */
static int import_locked(char *why, size_t wlen)
{
    char dir[1100];
    sibling("save-import", dir, sizeof(dir));
    mkdir(dir, 0755);
    if (count_files(dir, 0) == 0) {
        snprintf(why, wlen, "save-import is empty");
        return 0;
    }
    /* Zip archives (a save manager's export) are unpacked first. */
    unzip_imports(dir);
    /* The save may be save-import itself or a folder inside it, up to three
     * levels down (a backup folder, PCSE00019/, savegames/PCSE00019/). */
    char src[1400];
    const int found = find_save(dir, 0, src, sizeof(src));
    if (found != 1) {
        snprintf(why, wlen, "%s", found ? "more than one save in save-import" : "no save found in save-import");
        fprintf(stderr, "[dcrt] save: save-import holds no save (%s), left as is\n",
                found ? "more than one"
                      : "no SAVE0.DAT with sce_sys/dcrt_slot or sce_sys/sdslot.dat; an encrypted Vita save "
                        "can't be read");
        return -1;
    }
    char before[256] = "";
    if (backup_locked("before-import", before, sizeof(before)) && count_files(hle_save_dir(), 0)) {
        fprintf(stderr, "[dcrt] save: import skipped, the current save could not be backed up\n");
        snprintf(why, wlen, "could not back up the current save");
        return -1;
    }
    /* Copy into a fresh folder first, then swap it in. */
    char fresh[1100], old[1100];
    snprintf(fresh, sizeof(fresh), "%s.importing", hle_save_dir());
    snprintf(old, sizeof(old), "%s.replaced", hle_save_dir());
    remove_tree(fresh);
    remove_tree(old);
    int files = copy_tree(src, fresh);
    if (files <= 0) {
        remove_tree(fresh);
        fprintf(stderr, "[dcrt] save: import failed while copying\n");
        snprintf(why, wlen, "copying failed");
        return -1;
    }
    /* A PS Vita save: turn its slot table into dcrt's slot files. */
    if (!looks_like_save_dcrt(fresh)) {
        char sd[1300];
        snprintf(sd, sizeof(sd), "%s/sce_sys/sdslot.dat", fresh);
        if ((!access(sd, F_OK) && !has_sdslot(fresh)) || looks_encrypted(fresh)) {
            remove_tree(fresh);
            fprintf(stderr, "[dcrt] save: import refused, the save looks encrypted (copied straight from a "
                            "Vita); export it decrypted with a save manager\n");
            snprintf(why, wlen, "the save is encrypted");
            return -1;
        }
        int slots = slots_from_sdslot(fresh);
        if (slots <= 0)
            slots = slots_from_current(fresh);
        if (slots <= 0) {
            remove_tree(fresh);
            fprintf(stderr, "[dcrt] save: import failed, the Vita save has no readable slot table "
                            "(sce_sys/sdslot.dat) and there is no current save to take one from\n");
            snprintf(why, wlen, "the Vita save could not be read");
            return -1;
        }
        fprintf(stderr, "[dcrt] save: PS Vita save, %d slot%s\n", slots, slots == 1 ? "" : "s");
    }
    rename(hle_save_dir(), old);
    if (rename(fresh, hle_save_dir())) {
        rename(old, hle_save_dir());
        fprintf(stderr, "[dcrt] save: import failed (%s)\n", strerror(errno));
        snprintf(why, wlen, "could not swap the save in");
        return -1;
    }
    remove_tree(old); /* kept in before-import */
    /* Empty save-import, keeping what was imported as a backup, so it isn't
     * imported again on every start. */
    char bdir[1100], ts[32], kept[1300];
    sibling("save-backups", bdir, sizeof(bdir));
    mkdir(bdir, 0755);
    stamp(ts, sizeof(ts));
    snprintf(kept, sizeof(kept), "%s/imported-%s", bdir, ts);
    copy_tree(src, kept);
    remove_tree(dir);
    mkdir(dir, 0755);
    write_manifest_locked();
    fprintf(stderr, "[dcrt] save: imported %d files from save-import%s%s\n", files, *before ? "; the old save is in " : "",
            before);
    snprintf(why, wlen, "%d files", files);
    return 1;
}

/* ---- import from the title menu ----------------------------------------- */

int savemgr_import_now(char *why, size_t len)
{
    if (!backups_on()) {
        snprintf(why, len, "save management is off");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    const int r = import_locked(why, len);
    pthread_mutex_unlock(&g_mu);
    return r;
}

void savemgr_init(void)
{
    if (!backups_on())
        return;
    pthread_mutex_lock(&g_mu);
    /* save-import is imported only from the title menu (Import Save), so
     * the player decides; a startup import would always run first, since
     * files are copied in while the game is closed. */
    char imp[1100];
    sibling("save-import", imp, sizeof(imp));
    mkdir(imp, 0755);
    if (count_files(imp, 0))
        fprintf(stderr, "[dcrt] save: save-import holds files; choose Import Save on the title menu to import them\n");
    const int v = verify_locked();
    if (v == 0) {
        /* Changed outside the game (edited, copied, or damaged): keep a copy
         * as found, then trust it from here on. */
        backup_locked("check-failed", NULL, 0);
        fprintf(stderr, "[dcrt] save: the save differs from the last one the game wrote; a copy is in "
                        "save-backups (check-failed-...). If the game can't load it, restore a backup.\n");
        write_manifest_locked();
    } else if (v < 0 && count_files(hle_save_dir(), 0)) {
        write_manifest_locked();
    }
    pthread_mutex_unlock(&g_mu);
}

void savemgr_before_save(int overwrite_slot)
{
    if (!backups_on())
        return;
    pthread_mutex_lock(&g_mu);
    const time_t now = time(NULL);
    if (overwrite_slot >= 0 && now - g_last_overwrite >= 10) {
        char kind[48];
        snprintf(kind, sizeof(kind), "before-overwrite-slot%d", overwrite_slot);
        backup_locked(kind, NULL, 0);
        g_last_overwrite = now;
    } else if (!g_last_auto || now - g_last_auto >= AUTO_GAP_S) {
        if (!backup_locked("auto", NULL, 0))
            g_last_auto = now;
    }
    pthread_mutex_unlock(&g_mu);
}

void savemgr_after_save(void)
{
    pthread_mutex_lock(&g_mu);
    write_manifest_locked();
    pthread_mutex_unlock(&g_mu);
}

/* ---- safe writes ---------------------------------------------------------- */

int savemgr_write_file(const char *path, const void *buf, size_t size, int64_t offset, int truncate)
{
    char tmp[1200];
    const char *slash = strrchr(path, '/');
    snprintf(tmp, sizeof(tmp), "%.*s/.dcrt-tmp-%s", slash ? (int)(slash - path) : 1, slash ? path : ".",
             slash ? slash + 1 : path);
    /* Start from the old file unless it is being replaced. */
    if (!truncate && !access(path, F_OK)) {
        if (copy_file(path, tmp))
            return errno ? errno : EIO;
    } else {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0)
            return errno;
        close(fd);
    }
    int fd = open(tmp, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return errno;
    int err = 0;
    if (buf && size) {
        ssize_t n = pwrite(fd, buf, size, (off_t)offset);
        if (n < 0 || (size_t)n != size)
            err = n < 0 ? errno : ENOSPC;
    }
    if (!err && fsync(fd))
        err = errno;
    close(fd);
    if (!err && rename(tmp, path))
        err = errno;
    if (err) {
        unlink(tmp);
        return err;
    }
    /* Make the rename itself durable. */
    char dir[1200];
    snprintf(dir, sizeof(dir), "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return 0;
}
