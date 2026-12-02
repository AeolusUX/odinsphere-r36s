/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_LOADER_H
#define OSRT_LOADER_H

#include "osrt/elf.h"

typedef struct {
    void *mapping;
    size_t mapping_size;
    uint32_t *segment_addresses;
    uint16_t segment_count;
    unsigned relocation_records;
} OsrtLoadedImage;

typedef int (*OsrtImportResolver)(uint32_t library_nid, uint32_t import_nid,
                                 int is_variable, uintptr_t *address,
                                 void *userdata);

typedef struct {
    unsigned functions_bound;
    unsigned variables_bound;
    unsigned unresolved;
} OsrtImportStats;

/* Maps PT_LOAD segments into this process and applies PT_SCE_RELA records.
 * This prepares the guest image but does not execute its entry point. */
int osrt_elf_load_relocated(const OsrtElf *elf, OsrtLoadedImage *loaded,
                            char *error, size_t error_size);
/* Resolves imports using an OSRT-owned NID resolver. Return 0 from the
 * callback with a nonzero address when resolved, 1 when unavailable, or a
 * negative value to abort. Function slots are patched only when they still
 * contain the known Vita unresolved stub. */
int osrt_elf_bind_imports(const OsrtElf *elf, OsrtLoadedImage *loaded,
                          OsrtImportResolver resolver, void *userdata,
                          OsrtImportStats *stats,
                          char *error, size_t error_size);
void osrt_elf_unload(OsrtLoadedImage *loaded);
int osrt_elf_verify_variable_import(const OsrtElf *elf, const OsrtLoadedImage *loaded,
                                    uint32_t table, uint32_t target,
                                    char *error, size_t error_size);

/* Diagnostic pass after binding. Turns untouched unresolved function stubs
 * into ARM undefined instructions so the faulting PC identifies the import. */
int osrt_elf_trap_missing_functions(const OsrtElf *elf, OsrtLoadedImage *loaded,
                                    OsrtImportResolver resolver, void *userdata,
                                    char *error, size_t error_size);

#endif
