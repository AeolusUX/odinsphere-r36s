/* SPDX-License-Identifier: GPL-3.0-or-later
 * See zipread.h. Reads the central directory at the end of the archive,
 * then each local entry; deflate goes through zlib. Archives up to 64 MB
 * and entries up to 32 MB (a Dragon's Crown save is about 2 MB).
 */
#include "zipread.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

#define MAX_ZIP (64u << 20)
#define MAX_ENTRY (32u << 20)

static uint32_t u16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }

static int safe_name(const char *n)
{
    if (!*n || n[0] == '/' || n[0] == '\\' || strchr(n, ':'))
        return 0;
    for (const char *p = n; *p; p++) {
        if (*p == '\\')
            return 0;
        if ((p == n || p[-1] == '/') && p[0] == '.' && p[1] == '.' && (p[2] == '/' || !p[2]))
            return 0;
    }
    return 1;
}

static void make_dirs(char *path)
{
    for (char *q = path + 1; *q; q++)
        if (*q == '/') {
            *q = 0;
            mkdir(path, 0755);
            *q = '/';
        }
}

int zip_extract_all(const char *zip, const char *dir)
{
    FILE *f = fopen(zip, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    if (size < 22 || (unsigned long)size > MAX_ZIP) {
        fclose(f);
        return -1;
    }
    uint8_t *z = malloc((size_t)size);
    if (!z || fseek(f, 0, SEEK_SET) || fread(z, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(z);
        return -1;
    }
    fclose(f);
    /* End of central directory: the last "PK\5\6" within 64 KB + 22. */
    long eocd = -1;
    for (long i = size - 22; i >= 0 && i >= size - 22 - 65535; i--)
        if (!memcmp(z + i, "PK\5\6", 4)) {
            eocd = i;
            break;
        }
    int files = -1;
    if (eocd < 0)
        goto out;
    const uint32_t count = u16(z + eocd + 10), cd_off = u32(z + eocd + 16);
    mkdir(dir, 0755);
    files = 0;
    uint32_t p = cd_off;
    for (uint32_t e = 0; e < count; e++) {
        if (p + 46 > (uint32_t)size || memcmp(z + p, "PK\1\2", 4)) {
            files = -1;
            break;
        }
        const uint32_t method = u16(z + p + 10), csize = u32(z + p + 20), usize = u32(z + p + 24);
        const uint32_t nlen = u16(z + p + 28), xlen = u16(z + p + 30), clen = u16(z + p + 32);
        const uint32_t local = u32(z + p + 42);
        if (p + 46 + nlen > (uint32_t)size) {
            files = -1;
            break;
        }
        char name[512];
        snprintf(name, sizeof(name), "%.*s", (int)nlen, (const char *)z + p + 46);
        p += 46 + nlen + xlen + clen;
        if (nlen && name[nlen - 1] == '/')
            continue; /* a folder */
        if (!safe_name(name) || usize > MAX_ENTRY || local + 30 > (uint32_t)size ||
            memcmp(z + local, "PK\3\4", 4)) {
            fprintf(stderr, "[dcrt] save: zip entry %s skipped\n", name);
            continue;
        }
        const uint32_t data = local + 30 + u16(z + local + 26) + u16(z + local + 28);
        if ((uint64_t)data + csize > (uint64_t)size)
            continue;
        uint8_t *out = malloc(usize ? usize : 1);
        if (!out)
            continue;
        int ok = 0;
        if (method == 0 && csize == usize) {
            memcpy(out, z + data, usize);
            ok = 1;
        } else if (method == 8) {
            z_stream s;
            memset(&s, 0, sizeof(s));
            if (inflateInit2(&s, -MAX_WBITS) == Z_OK) {
                s.next_in = z + data;
                s.avail_in = csize;
                s.next_out = out;
                s.avail_out = usize;
                const int r = inflate(&s, Z_FINISH);
                ok = (r == Z_STREAM_END || (r == Z_OK && s.avail_out == 0)) && s.total_out == usize;
                inflateEnd(&s);
            }
        }
        if (ok) {
            char path[1200];
            snprintf(path, sizeof(path), "%s/%s", dir, name);
            make_dirs(path);
            FILE *w = fopen(path, "wb");
            if (w && fwrite(out, 1, usize, w) == usize)
                files++;
            if (w)
                fclose(w);
        } else {
            fprintf(stderr, "[dcrt] save: zip entry %s could not be read\n", name);
        }
        free(out);
    }
out:
    free(z);
    return files;
}
