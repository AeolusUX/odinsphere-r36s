/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Checks that a plain ELF parses the same as the SELF that wraps it, and
 * that the pre-load file check tells encrypted and foreign files apart.
 * Usage: elf_format_test <scratch dir> */
#include "osrt/elf.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, \
                                          __LINE__, #x); return 1; } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, v); put32(p + 4, v >> 32); }

enum { SEG_SIZE = 0x100, ELF_PH = 0x34, ELF_DATA = 0x60, SELF_ELF = 0x80,
       SELF_PH = 0xb4, SELF_INFO = 0xe0, SELF_DATA = 0x100 };

static int check_bytes(const char *dir, const uint8_t *bytes, size_t size)
{
    char path[512];
    FILE *file;

    snprintf(path, sizeof(path), "%s/check.bin", dir);
    file = fopen(path, "wb");
    if (!file || fwrite(bytes, 1, size, file) != size)
        return -1;
    fclose(file);
    return osrt_elf_check_file(path);
}

static void write_elf_header(uint8_t *h, uint32_t ph_offset)
{
    memcpy(h, "\x7f" "ELF\x01\x01\x01", 7);
    put16(h + 16, 0xfe04);
    put16(h + 18, 40);
    put32(h + 24, 0x20);             /* module info: segment 0, offset 0x20 */
    put32(h + 28, ph_offset);
    put16(h + 42, 32);
    put16(h + 44, 1);
}

static void write_ph(uint8_t *ph, uint32_t offset)
{
    put32(ph, 1);                    /* PT_LOAD */
    put32(ph + 4, offset);
    put32(ph + 8, 0x81000000u);
    put32(ph + 16, SEG_SIZE);
    put32(ph + 20, SEG_SIZE + 0x40);
    put32(ph + 24, 5);
}

static void write_segment(uint8_t *seg)
{
    for (int i = 0; i < SEG_SIZE; i++)
        seg[i] = (uint8_t)(i * 7);
    memset(seg + 0x20, 0, 0x5c);
    memcpy(seg + 0x24, "osrt_test", 9);
    put32(seg + 0x20 + 72, 0);       /* module_stop: none */
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    static uint8_t elf[ELF_DATA + SEG_SIZE], self[SELF_DATA + SEG_SIZE];
    OsrtElf a, b;
    char error[128];

    write_elf_header(elf, ELF_PH);
    write_ph(elf + ELF_PH, ELF_DATA);
    write_segment(elf + ELF_DATA);

    put32(self, 0x00454353u);
    put64(self + 0x40, SELF_ELF);
    put64(self + 0x48, SELF_PH);
    put64(self + 0x58, SELF_INFO);
    write_elf_header(self + SELF_ELF, ELF_PH);
    write_ph(self + SELF_PH, ELF_DATA);
    put64(self + SELF_INFO, SELF_DATA);
    put64(self + SELF_INFO + 8, SEG_SIZE);
    put64(self + SELF_INFO + 16, 1); /* not compressed */
    put64(self + SELF_INFO + 24, 2); /* not encrypted */
    write_segment(self + SELF_DATA);

    CHECK(osrt_elf_parse_self(self, sizeof(self), &a, error, sizeof(error)) == 0);
    CHECK(osrt_elf_parse_self(elf, sizeof(elf), &b, error, sizeof(error)) == 0);
    CHECK(a.type == b.type && a.entry == b.entry);
    CHECK(a.segment_count == 1 && b.segment_count == 1);
    CHECK(a.segments[0].vaddr == b.segments[0].vaddr);
    CHECK(a.segments[0].filesz == SEG_SIZE && b.segments[0].filesz == SEG_SIZE);
    CHECK(a.segments[0].memsz == b.segments[0].memsz);
    CHECK(memcmp(a.segments[0].bytes, b.segments[0].bytes, SEG_SIZE) == 0);
    CHECK(strcmp(a.module_name, "osrt_test") == 0);
    CHECK(strcmp(b.module_name, "osrt_test") == 0);
    osrt_elf_free(&a);
    osrt_elf_free(&b);

    /* A truncated ELF segment must be rejected, not read past the end. */
    CHECK(osrt_elf_parse_self(elf, sizeof(elf) - 1, &b, error, sizeof(error)) != 0);
    CHECK(osrt_elf_parse_self((const uint8_t *)"junk", 4, &b, error,
                              sizeof(error)) != 0);
    CHECK(check_bytes(dir, elf, sizeof(elf)) == OSRT_FILE_OK);
    CHECK(check_bytes(dir, self, sizeof(self)) == OSRT_FILE_OK);
    CHECK(check_bytes(dir, (const uint8_t *)"random bytes that are not a program",
                      36) == OSRT_FILE_NOT_VITA);
    elf[18] = 3;                     /* x86 ELF */
    CHECK(check_bytes(dir, elf, sizeof(elf)) == OSRT_FILE_NOT_VITA);
    put64(self + SELF_INFO + 24, 1); /* encrypted segment */
    CHECK(check_bytes(dir, self, sizeof(self)) == OSRT_FILE_ENCRYPTED);
    CHECK(osrt_elf_parse_self(self, sizeof(self), &a, error, sizeof(error)) != 0);
    CHECK(osrt_elf_check_file("/nonexistent/osrt/eboot.bin") == OSRT_FILE_UNREADABLE);
    puts("elf format test passed");
    return 0;
}
