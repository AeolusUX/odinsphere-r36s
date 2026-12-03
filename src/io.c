/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "osrt/hle.h"

#include <errno.h>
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
