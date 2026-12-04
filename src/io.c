/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "osrt/hle.h"

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint16_t year, month, day, hour, minute, second;
    uint32_t microsecond;
} IoDate;

typedef struct {
    uint32_t mode, attr;
    int64_t size;
    IoDate change, access, modification;
    uint32_t reserved[6];
} IoStat;

_Static_assert(sizeof(IoStat) == 0x58, "Vita stat ABI");

typedef struct { int id, fd; } IoFile;
static IoFile handles[128];
static pthread_mutex_t io_lock = PTHREAD_MUTEX_INITIALIZER;
static int app_root = -1, next_handle = 0x30000;
static int startup_save_fd = -1;
static int save_root = -1;
/* OSRT_SAVE_DIR as given; save-backups/ and save-import/ sit beside it. */
static char save_path[PATH_MAX];
static void import_locked(void);
static const char save_name[] = "OS2SAVEFILE00.DAT";
static const char save_temp[] = ".osrt-pending-save";
/* PCSE00899 writes its save as 1 MiB followed by a 105 KiB tail. */
enum { SAVE_FIRST_CHUNK = 1048576, SAVE_COMPLETE = 1156096, SAVE_LIMIT = 8 * 1024 * 1024 };
static int trace_io;
static atomic_uint traced_reads;

static int32_t vita_error(int error)
{
    unsigned code;
    switch (error) {
    case EPERM: code = 1; break;
    case ENOENT: code = 2; break;
    case EBADF: code = 9; break;
    case ENOMEM: code = 12; break;
    case EACCES: case ELOOP: code = 13; break;
    case EFAULT: code = 14; break;
    case ENOTDIR: code = 20; break;
    case EISDIR: code = 21; break;
    case EINVAL: code = 22; break;
    case ENFILE: code = 23; break;
    case EMFILE: code = 24; break;
    case EROFS: code = 30; break;
    case ENAMETOOLONG: code = 63; break;
    default: code = 5; break;
    }
    return (int32_t)(0x80010000u | code);
}

int osrt_io_mount_app(const char *executable_path)
{
    const char *override = getenv("OSRT_APP0");
    int use_override = override && *override;
    char *directory = strdup(use_override ? override : executable_path);
    if (!directory)
        return -1;
    char *slash = use_override ? NULL : strrchr(directory, '/');
    if (slash)
        slash[slash == directory ? 1 : 0] = '\0';
    int fd = open((use_override || slash) ? directory : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    free(directory);
    if (fd < 0)
        return -1;
    const char *save_dir = getenv("OSRT_SAVE_DIR");
    int saves = -1;
    if (save_dir && *save_dir) {
        if ((mkdir(save_dir, 0755) && errno != EEXIST) ||
            (saves = open(save_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0 ||
            flock(saves, LOCK_EX | LOCK_NB)) {
            fprintf(stderr, "OSRT save directory %s: %s\n", save_dir, strerror(errno));
            if (saves >= 0)
                close(saves);
            close(fd);
            return -1;
        }
        fprintf(stderr, "OSRT save directory: %s\n", save_dir);
    }
    pthread_mutex_lock(&io_lock);
    if (app_root >= 0)
        close(app_root);
    app_root = fd;
    if (save_root >= 0)
        close(save_root);
    save_root = saves;
    if (saves >= 0) {
        snprintf(save_path, sizeof save_path, "%s", save_dir);
        size_t n = strlen(save_path);
        while (n > 1 && save_path[n - 1] == '/')
            save_path[--n] = '\0';
        import_locked();
    }
    trace_io = getenv("OSRT_IO_TRACE") != NULL;
    pthread_mutex_unlock(&io_lock);
    return 0;
}

void osrt_io_reset(void)
{
    pthread_mutex_lock(&io_lock);
    if (app_root >= 0)
        close(app_root);
    app_root = -1;
    if (startup_save_fd >= 0)
        close(startup_save_fd);
    startup_save_fd = -1;
    if (save_root >= 0)
        close(save_root);
    save_root = -1;
    for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i) {
        if (handles[i].id)
            close(handles[i].fd);
        handles[i].id = 0;
    }
    pthread_mutex_unlock(&io_lock);
}

/* Open one component at a time and refuse symlinks and parent references. */
static int is_startup_save(const char *path)
{
    if (!path)
        return 0;
    if (!strncmp(path, "savedata0:", 10))
        path += 10;
    while (*path == '/')
        ++path;
    return !strcmp(path, save_name);
}

static int open_disk_save(void)
{
    if (save_root >= 0)
        return openat(save_root, save_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    errno = ENOENT;
    return -1;
}

static int copy_save_bytes(int output, int input, off_t length)
{
    for (off_t position = 0; position < length;) {
        ssize_t count = sendfile(output, input, &position, length - position);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count < 0 ? errno : EIO;
    }
    return 0;
}

/* Adapted from dcrt savemgr's same-directory, synced atomic replacement. */
static int publish_save(int source, off_t length)
{
    if (unlinkat(save_root, save_temp, 0) && errno != ENOENT)
        return errno;
    int fd = openat(save_root, save_temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno;
    int error = copy_save_bytes(fd, source, length);
    if (!error && fsync(fd))
        error = errno;
    if (close(fd) && !error)
        error = errno;
    if (!error && renameat(save_root, save_temp, save_root, save_name))
        error = errno;
    if (error)
        unlinkat(save_root, save_temp, 0);
    else if (fsync(save_root))
        fprintf(stderr, "OSRT save directory sync: %s\n", strerror(errno));
    return error;
}

/* Save backups and import, adapted from dcrt's savemgr.c
 * (GPL-3.0-or-later) for Odin's single save file. Backups are folders in
 * save-backups/ beside the save folder, named <kind>-<date>-<time>, each
 * holding a copy of OS2SAVEFILE00.DAT, so a backup folder can be copied
 * into save-import/ as is. */
enum { AUTO_KEEP = 10, AUTO_GAP_S = 120 };

static int sibling(const char *name, char *out, size_t len)
{
    const char *slash = strrchr(save_path, '/');
    int n;
    if (!slash)
        n = snprintf(out, len, "%s", name);
    else if (slash == save_path)
        n = snprintf(out, len, "/%s", name);
    else
        n = snprintf(out, len, "%.*s/%s", (int)(slash - save_path), save_path, name);
    return n < 0 || (size_t)n >= len ? -1 : 0;
}

static int save_size_ok(off_t size)
{
    return size >= SAVE_COMPLETE && size <= SAVE_LIMIT;
}

/* Copies the open save `source` to dir/name/OS2SAVEFILE00.DAT through a
 * hidden folder, renamed once complete. */
static int copy_save_to_folder(int source, const char *dir, const char *name)
{
    struct stat info;
    if (fstat(source, &info) || !S_ISREG(info.st_mode) || !save_size_ok(info.st_size))
        return EINVAL;
    if (mkdir(dir, 0755) && errno != EEXIST)
        return errno;
    char hidden[PATH_MAX], final[PATH_MAX], file[PATH_MAX + 32];
    if ((size_t)snprintf(hidden, sizeof hidden, "%s/.%s", dir, name) >= sizeof hidden ||
        (size_t)snprintf(final, sizeof final, "%s/%s", dir, name) >= sizeof final ||
        (size_t)snprintf(file, sizeof file, "%s/%s", hidden, save_name) >= sizeof file)
        return ENAMETOOLONG;
    if (!access(final, F_OK))
        return EEXIST;
    unlink(file);
    rmdir(hidden);
    if (mkdir(hidden, 0755))
        return errno;
    int fd = open(file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int error = fd < 0 ? errno : copy_save_bytes(fd, source, info.st_size);
    if (fd >= 0 && !error && fsync(fd))
        error = errno;
    if (fd >= 0 && close(fd) && !error)
        error = errno;
    if (!error && rename(hidden, final))
        error = errno;
    if (error) {
        unlink(file);
        rmdir(hidden);
    }
    return error;
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Deletes the oldest `prefix` backups beyond `keep` (names sort by time). */
static void prune_backups(const char *dir, const char *prefix, int keep)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    char *names[256];
    int n = 0;
    const size_t plen = strlen(prefix);
    for (struct dirent *e; (e = readdir(d)) && n < 256;)
        if (!strncmp(e->d_name, prefix, plen) && (names[n] = strdup(e->d_name)))
            n++;
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], name_cmp);
    for (int i = 0; i < n; i++) {
        if (i < n - keep) {
            char folder[PATH_MAX * 2], file[PATH_MAX * 2 + 32];
            snprintf(folder, sizeof folder, "%s/%s", dir, names[i]);
            snprintf(file, sizeof file, "%s/%s", folder, save_name);
            if ((!unlink(file) || errno == ENOENT) && !rmdir(folder))
                fprintf(stderr, "[osrt] save: removed old backup %s\n", names[i]);
        }
        free(names[i]);
    }
}

/* Backs up the save on disk; caller holds io_lock. Returns 0 and the
 * backup's name, or -1 when there is no save to back up. */
static int backup_locked(const char *kind, char *name, size_t len)
{
    char dir[PATH_MAX], base[96];
    int source = open_disk_save();
    if (source < 0)
        return -1;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(base, sizeof base, "%s-%04d-%02d-%02d-%02d%02d%02d", kind, tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    int error = sibling("save-backups", dir, sizeof dir) ? ENAMETOOLONG :
                copy_save_to_folder(source, dir, base);
    /* Two backups in the same second get -2, -3, ... */
    const size_t base_len = strlen(base);
    for (int i = 2; error == EEXIST && i < 100; i++) {
        snprintf(base + base_len, sizeof base - base_len, "-%d", i);
        lseek(source, 0, SEEK_SET);
        error = copy_save_to_folder(source, dir, base);
    }
    close(source);
    if (error) {
        fprintf(stderr, "[osrt] save: %s backup failed (%s)\n", kind, strerror(error));
        return -1;
    }
    fprintf(stderr, "[osrt] save: %s backup %s\n", kind, base);
    if (!strcmp(kind, "auto"))
        prune_backups(dir, "auto-", AUTO_KEEP);
    if (name)
        snprintf(name, len, "%s", base);
    return 0;
}

/* The automatic backup before the game overwrites its save: at most one
 * every AUTO_GAP_S seconds, the last AUTO_KEEP kept. OSRT_SAVE_BACKUPS=0
 * turns them off. Caller holds io_lock. */
static void auto_backup_locked(void)
{
    static time_t last;
    const char *v = getenv("OSRT_SAVE_BACKUPS");
    if (v && v[0] == '0')
        return;
    time_t now = time(NULL);
    if (last && now - last < AUTO_GAP_S)
        return;
    if (!backup_locked("auto", NULL, 0))
        last = now;
}

/* Select + L1 + R1 in dcrt's video.c calls this (a weak reference there). */
int savemgr_backup(const char *kind, char *name, size_t len)
{
    pthread_mutex_lock(&io_lock);
    int r = save_root >= 0 ? backup_locked(kind, name, len) : -1;
    pthread_mutex_unlock(&io_lock);
    return r;
}

/* Finds OS2SAVEFILE00.DAT in dir or up to two folders down (a backup
 * folder, or PCSE00899/ inside savegames/). Counts every match. */
static void find_import(const char *dir, int depth, char *found, size_t len, int *count)
{
    char path[PATH_MAX];
    struct stat info;
    if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, save_name) < sizeof path &&
        !lstat(path, &info) && S_ISREG(info.st_mode)) {
        if (!(*count)++)
            snprintf(found, len, "%s", path);
    }
    if (depth >= 2)
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.')
            continue;
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= sizeof path ||
            lstat(path, &info) || !S_ISDIR(info.st_mode))
            continue;
        find_import(path, depth + 1, found, len, count);
    }
    closedir(d);
}

/* At startup: a save in save-import/ replaces the current one, which is
 * backed up first. The imported file then moves into save-backups/ so the
 * import happens once. Caller holds io_lock with save_root open. */
static void import_locked(void)
{
    char dir[PATH_MAX], found[PATH_MAX] = "";
    int count = 0;
    if (sibling("save-import", dir, sizeof dir))
        return;
    mkdir(dir, 0755);
    find_import(dir, 0, found, sizeof found, &count);
    if (!count)
        return;
    if (count > 1) {
        fprintf(stderr, "[osrt] save: save-import holds %d saves, left as is\n", count);
        return;
    }
    int source = open(found, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat info;
    if (source < 0 || fstat(source, &info) || !save_size_ok(info.st_size)) {
        fprintf(stderr, "[osrt] save: %s is not an Odin Sphere save (%lld bytes), left as is\n",
                found, source < 0 ? -1LL : (long long)info.st_size);
        if (source >= 0)
            close(source);
        return;
    }
    char before[96] = "";
    backup_locked("before-import", before, sizeof before);
    int error = publish_save(source, info.st_size);
    close(source);
    if (error) {
        fprintf(stderr, "[osrt] save: import of %s failed (%s)\n", found, strerror(error));
        return;
    }
    char backups[PATH_MAX], kept[PATH_MAX + 128];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (!sibling("save-backups", backups, sizeof backups)) {
        mkdir(backups, 0755);
        snprintf(kept, sizeof kept, "%s/imported-%04d-%02d-%02d-%02d%02d%02d", backups,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        if (!mkdir(kept, 0755)) {
            strcat(kept, "/");
            strcat(kept, save_name);
            if (rename(found, kept))
                unlink(found);
        } else {
            unlink(found);
        }
    }
    fprintf(stderr, "[osrt] save: imported %s%s%s\n", found,
            *before ? "; the old save is in save-backups/" : "", before);
}

int osrt_io_save_info(uint32_t *size_kb, uint16_t date[6])
{
    pthread_mutex_lock(&io_lock);
    int fd = open_disk_save();
    pthread_mutex_unlock(&io_lock);
    if (fd < 0)
        return 0;
    struct stat info;
    int found = !fstat(fd, &info) && S_ISREG(info.st_mode) &&
                info.st_size >= SAVE_COMPLETE && info.st_size <= SAVE_LIMIT;
    close(fd);
    if (!found)
        return 0;
    *size_kb = (uint32_t)((info.st_size + 1023) / 1024);
    struct tm time;
    if (localtime_r(&info.st_mtime, &time)) {
        const uint16_t values[] = {time.tm_year + 1900, time.tm_mon + 1,
                                   time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec};
        memcpy(date, values, sizeof(values));
    }
    return 1;
}

int osrt_io_save_startup_file(const char *path, const void *data, uint32_t size,
                              int64_t offset, int truncate)
{
    if (!is_startup_save(path) || (!data && size) || offset < 0 || offset > (int64_t)SAVE_LIMIT - size)
        return vita_error(EINVAL);
    int fd = memfd_create("osrt-startup-save", MFD_CLOEXEC);
    if (fd < 0)
        return vita_error(errno);
    int error = 0;
    pthread_mutex_lock(&io_lock);
    int disk = -1;
    int source = startup_save_fd;
    if (source < 0 && (!truncate || offset)) {
        source = disk = open_disk_save();
        if (source < 0 && errno != ENOENT) {
            error = errno;
            goto done;
        }
    }
    if (source >= 0 && (!truncate || offset)) {
        struct stat info;
        if (fstat(source, &info) < 0) {
            error = errno;
            goto done;
        }
        if (!S_ISREG(info.st_mode) || info.st_size > SAVE_LIMIT) {
            error = EINVAL;
            goto done;
        }
        off_t end = truncate && offset < info.st_size ? offset : info.st_size;
        error = copy_save_bytes(fd, source, end);
        if (error)
            goto done;
    }
    for (uint32_t written = 0; written < size;) {
        ssize_t count = pwrite(fd, (const char *)data + written, size - written, offset + written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            error = count < 0 ? errno : EIO;
            goto done;
        }
        written += (uint32_t)count;
    }
    if (truncate && ftruncate(fd, offset + size) < 0) {
        error = errno;
        goto done;
    }
    struct stat updated;
    if (fstat(fd, &updated)) {
        error = errno;
        goto done;
    }
    if (save_root >= 0 && updated.st_size >= SAVE_COMPLETE &&
        !(offset == 0 && size == SAVE_FIRST_CHUNK)) {
        auto_backup_locked();
        error = publish_save(fd, updated.st_size);
        if (error)
            goto done;
        if (startup_save_fd >= 0)
            close(startup_save_fd);
        startup_save_fd = -1;
        close(fd);
        fprintf(stderr, "OSRT saved %lld bytes to disk\n", (long long)updated.st_size);
        goto done;
    }
    if (startup_save_fd >= 0)
        close(startup_save_fd);
    startup_save_fd = fd;
done:
    if (disk >= 0)
        close(disk);
    pthread_mutex_unlock(&io_lock);
    if (error)
        close(fd);
    return error ? vita_error(error) : 0;
}

static int open_guest_file(const char *path)
{
    if (path && !strncmp(path, "savedata0:", 10) && is_startup_save(path)) {
        int fd = -1;
        pthread_mutex_lock(&io_lock);
        if (startup_save_fd >= 0) {
            char host_path[48];
            snprintf(host_path, sizeof(host_path), "/proc/self/fd/%d", startup_save_fd);
            fd = open(host_path, O_RDONLY | O_CLOEXEC);
        } else {
            fd = open_disk_save();
        }
        int error = errno;
        pthread_mutex_unlock(&io_lock);
        errno = error;
        return fd;
    }
    if (!path || strncmp(path, "app0:", 5)) {
        errno = path ? ENOENT : EFAULT;
        return -1;
    }
    path += 5;
    pthread_mutex_lock(&io_lock);
    int fd = app_root >= 0 ? fcntl(app_root, F_DUPFD_CLOEXEC, 3) : -1;
    if (app_root < 0)
        errno = ENOENT;
    pthread_mutex_unlock(&io_lock);
    while (fd >= 0) {
        while (*path == '/')
            ++path;
        if (!*path)
            return fd;
        const char *end = strchr(path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        char name[256];
        int next = -1, error = EACCES;
        if (len >= sizeof(name)) {
            error = ENAMETOOLONG;
        } else if (!(len == 2 && path[0] == '.' && path[1] == '.')) {
            memcpy(name, path, len);
            name[len] = '\0';
            int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
            if (end)
                flags |= O_DIRECTORY;
            next = openat(fd, name, flags);
            error = errno;
        }
        close(fd);
        errno = error;
        if (!end || next < 0)
            return next;
        fd = next;
        path = end + 1;
    }
    return -1;
}

static int64_t close_with_result(int fd, int64_t result)
{
    int error = errno;
    close(fd);
    return result < 0 ? vita_error(error) : result;
}

static int io_open(const char *path, int flags, uint32_t mode)
{
    (void)mode;
    if (!path)
        return vita_error(EFAULT);
    if ((flags & ~0x40005000) != 1)
        return vita_error(EROFS);
    int fd = open_guest_file(path);
    if (fd < 0) {
        int error = vita_error(errno);
        fprintf(stderr, "Vita file open: %.240s (flags=%#x, result=%#x)\n",
                path, (unsigned)flags, (unsigned)error);
        return error;
    }
    struct stat info;
    if (fstat(fd, &info))
        return (int)close_with_result(fd, -1);
    if (!S_ISREG(info.st_mode)) {
        close(fd);
        return vita_error(S_ISDIR(info.st_mode) ? EISDIR : EACCES);
    }
    int id = vita_error(EMFILE);
    pthread_mutex_lock(&io_lock);
    for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i) {
        if (!handles[i].id && next_handle < INT_MAX) {
            id = next_handle++;
            handles[i] = (IoFile){id, fd};
            break;
        }
    }
    pthread_mutex_unlock(&io_lock);
    if (id < 0)
        close(fd);
    fprintf(stderr, "Vita file open: %.240s (flags=%#x, result=%#x)\n",
            path, (unsigned)flags, (unsigned)id);
    return id;
}

static int get_fd(int id, int remove)
{
    pthread_mutex_lock(&io_lock);
    int fd = -1;
    errno = EBADF;
    for (size_t i = 0; id >= 0x30000 && i < sizeof(handles) / sizeof(handles[0]); ++i) {
        if (handles[i].id == id) {
            if (remove) {
                fd = handles[i].fd;
                handles[i].id = 0;
            } else {
                fd = fcntl(handles[i].fd, F_DUPFD_CLOEXEC, 3);
            }
            break;
        }
    }
    pthread_mutex_unlock(&io_lock);
    return fd;
}

static int io_close(int id)
{
    int fd = get_fd(id, 1);
    return fd < 0 || close(fd) ? vita_error(errno) : 0;
}

static void trace_file_operation(int id, const char *operation, int64_t offset,
                                 uint32_t count, int64_t result)
{
    if (trace_io && atomic_fetch_add(&traced_reads, 1) < 64u)
        fprintf(stderr, "Vita file %s: fd=%#x offset=%lld argument=%u result=%lld\n",
                operation, (unsigned)id, (long long)offset, count, (long long)result);
}

static int io_read(int id, void *buffer, uint32_t size)
{
    if ((!buffer && size) || size > INT_MAX)
        return vita_error(EINVAL);
    if (id == STDIN_FILENO)
        return 0;
    int fd = get_fd(id, 0);
    if (fd < 0) {
        int error = vita_error(errno);
        trace_file_operation(id, "read", -1, size, error);
        return error;
    }
    ssize_t result;
    do {
        result = read(fd, buffer, size);
    } while (result < 0 && errno == EINTR);
    int status = (int)close_with_result(fd, result);
    trace_file_operation(id, "read", -1, size, status);
    return status;
}

static int io_pread(int id, void *buffer, uint32_t size, int64_t offset)
{
    if ((!buffer && size) || size > INT_MAX || offset < 0)
        return vita_error(EINVAL);
    int fd = get_fd(id, 0);
    if (fd < 0) {
        int error = vita_error(errno);
        trace_file_operation(id, "pread", offset, size, error);
        return error;
    }
    ssize_t result;
    do {
        result = pread(fd, buffer, size, offset);
    } while (result < 0 && errno == EINTR);
    int status = (int)close_with_result(fd, result);
    trace_file_operation(id, "pread", offset, size, status);
    return status;
}

static int io_write(int id, const void *buffer, uint32_t size)
{
    if (id != STDOUT_FILENO && id != STDERR_FILENO)
        return vita_error(EBADF);
    if ((!buffer && size) || size > INT_MAX)
        return vita_error(EINVAL);
    ssize_t result = write(id, buffer, size);
    return result < 0 ? vita_error(errno) : (int)result;
}

static int64_t io_seek(int id, int64_t offset, int origin)
{
    if (origin < 0 || origin > 2)
        return vita_error(EINVAL);
    int fd = get_fd(id, 0);
    int64_t result = fd < 0 ? vita_error(errno) :
                             close_with_result(fd, lseek(fd, offset, origin));
    trace_file_operation(id, "seek", offset, (uint32_t)origin, result);
    return result;
}

static IoDate io_date(struct timespec stamp)
{
    struct tm date;
    if (!gmtime_r(&stamp.tv_sec, &date))
        return (IoDate){0};
    return (IoDate){date.tm_year + 1900, date.tm_mon + 1, date.tm_mday,
                    date.tm_hour, date.tm_min, date.tm_sec, stamp.tv_nsec / 1000};
}

static int read_stat(int fd, IoStat *output)
{
    struct stat info;
    if (fd < 0)
        return vita_error(errno);
    if (fstat(fd, &info))
        return (int)close_with_result(fd, -1);
    close(fd);
    int directory = S_ISDIR(info.st_mode);
    if (!directory && !S_ISREG(info.st_mode))
        return vita_error(EACCES);
    *output = (IoStat){
        .mode = (directory ? 0010000u : 0020000u) | (info.st_mode & 0705u),
        .attr = (directory ? 0x10u : 0x20u) | (info.st_mode & 5u),
        .size = info.st_size,
        .change = io_date(info.st_ctim), .access = io_date(info.st_atim),
        .modification = io_date(info.st_mtim)
    };
    return 0;
}

static int io_stat(const char *path, IoStat *output)
{
    return output ? read_stat(open_guest_file(path), output) : vita_error(EFAULT);
}

static int io_fstat(int id, IoStat *output)
{
    return output ? read_stat(get_fd(id, 0), output) : vita_error(EFAULT);
}

static int io_remove(const char *path)
{
    return vita_error(!path ? EFAULT : strncmp(path, "app0:", 5) ? ENOENT : EROFS);
}

int osrt_io_resolve(uint32_t library, uint32_t nid, uintptr_t *address)
{
    if (library == 0xCAE9ACE6u) {
        switch (nid) {
        case 0x6C60AC61u: *address = (uintptr_t)io_open; return 0;
        case 0x52315AD7u: *address = (uintptr_t)io_pread; return 0;
        case 0x99BA173Eu: *address = (uintptr_t)io_seek; return 0;
        case 0xBCA5B623u: *address = (uintptr_t)io_stat; return 0;
        case 0x57F8CD25u: *address = (uintptr_t)io_fstat; return 0;
        case 0xE20ED0F3u: *address = (uintptr_t)io_remove; return 0;
        default: break;
        }
    } else if (library == 0xF2FF276Eu) {
        switch (nid) {
        case 0xC70B8886u: *address = (uintptr_t)io_close; return 0;
        case 0xFDB32293u: *address = (uintptr_t)io_read; return 0;
        case 0x34EFD876u: *address = (uintptr_t)io_write; return 0;
        default: break;
        }
    }
    return 1;
}
