/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_ELF_H
#define OSRT_ELF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t type;
    uint32_t vaddr;
    uint32_t memsz;
    uint32_t filesz;
    uint32_t flags;
    uint8_t *bytes;
} OsrtSegment;

typedef struct {
    char name[64];
    uint32_t library_nid;
    uint32_t function_count;
    uint32_t variable_count;
    uint32_t *function_nids;
    uint32_t *function_entries;
    uint32_t *variable_nids;
    uint32_t *variable_entries;
} OsrtImportLibrary;

typedef struct {
    char name[64];
    uint32_t library_nid;
    uint32_t function_count;
    uint32_t variable_count;
    uint32_t *function_nids;
    uint32_t *function_entries;
    uint32_t *variable_nids;
    uint32_t *variable_entries;
} OsrtExportLibrary;

typedef struct {
    uint16_t type;
    uint32_t entry;
    uint16_t segment_count;
    OsrtSegment *segments;
    char module_name[28];
    uint16_t module_info_segment;
    uint32_t module_info_offset;
    uint32_t module_start;
    uint32_t module_stop;
    uint32_t export_count;
    OsrtExportLibrary *exports;
    uint32_t import_count;
    OsrtImportLibrary *imports;
} OsrtElf;

/* Parses an unencrypted Vita SELF, or the plain ELF inside one, in memory. The resulting segment data is
 * owned by `out`; release it with osrt_elf_free(). */
int osrt_elf_parse_self(const uint8_t *file, size_t file_size, OsrtElf *out,
                        char *error, size_t error_size);
int osrt_elf_parse_self_file(const char *path, OsrtElf *out,
                             char *error, size_t error_size);
void osrt_elf_free(OsrtElf *elf);

#endif
