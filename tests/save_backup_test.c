/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test for the save folder, backups and import in src/io.c.
 * Usage: save_backup_test <empty dir> */
#include "osrt/hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int savemgr_backup(const char *kind, char *name, size_t len);

enum { FIRST = 1048576, SIZE = 1156096 };
static const char *root;
static int failures;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void mount(void)
{
    char dir[512];
    snprintf(dir, sizeof dir, "%s/save", root);
    setenv("OSRT_SAVE_DIR", dir, 1);
    CHECK(osrt_io_mount_app("eboot.bin") == 0);
}

static void save(char fill)
{
    char *data = malloc(SIZE);
    memset(data, fill, SIZE);
    CHECK(osrt_io_save_startup_file("savedata0:OS2SAVEFILE00.DAT", data, FIRST, 0, 1) == 0);
    CHECK(osrt_io_save_startup_file("savedata0:OS2SAVEFILE00.DAT", data + FIRST, SIZE - FIRST, FIRST, 0) == 0);
    free(data);
}

static char first_byte(const char *rel)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    FILE *f = fopen(path, "rb");
    int c = f ? fgetc(f) : EOF;
    if (f)
        fclose(f);
    return (char)c;
}

int main(int argc, char **argv)
{
    char name[128], path[512];
    if (argc != 2)
        return 2;
    root = argv[1];

    mount();
    CHECK(savemgr_backup("manual", name, sizeof name) != 0); /* no save yet */
    save('A');
    CHECK(first_byte("save/OS2SAVEFILE00.DAT") == 'A');
    CHECK(savemgr_backup("manual", name, sizeof name) == 0);
    snprintf(path, sizeof path, "save-backups/%s/OS2SAVEFILE00.DAT", name);
    CHECK(first_byte(path) == 'A');
    save('B'); /* the automatic backup keeps the A save */
    CHECK(first_byte("save/OS2SAVEFILE00.DAT") == 'B');
    osrt_io_reset();

    /* A save in save-import/PCSE00899/ replaces the current one once. */
    snprintf(path, sizeof path, "%s/save-import", root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/save-import/PCSE00899", root);
    mkdir(path, 0755);
    strcat(path, "/OS2SAVEFILE00.DAT");
    FILE *f = fopen(path, "wb");
    for (int i = 0; f && i < SIZE; i++)
        fputc('Z', f);
    if (f)
        fclose(f);
    mount();
    CHECK(first_byte("save/OS2SAVEFILE00.DAT") == 'Z');
    CHECK(access(path, F_OK) != 0);
    osrt_io_reset();

    /* A file that is not a save is left alone. */
    snprintf(path, sizeof path, "%s/save-import/OS2SAVEFILE00.DAT", root);
    f = fopen(path, "wb");
    if (f) {
        fputs("short", f);
        fclose(f);
    }
    mount();
    CHECK(first_byte("save/OS2SAVEFILE00.DAT") == 'Z');
    CHECK(access(path, F_OK) == 0);
    osrt_io_reset();

    if (!failures)
        puts("save backup test passed");
    return failures != 0;
}
