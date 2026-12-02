/* SPDX-License-Identifier: GPL-3.0-or-later
 * Reader for Vita executables: plain ELF or SELF with unencrypted segments.
 * Portable C: builds on any little-endian host, so the parser can be tested
 * on a PC as well as on the handheld.
 */
#ifndef DC_VITA_ELF_H
#define DC_VITA_ELF_H

#include <stddef.h>
#include <stdint.h>

#define VITA_ET_SCE_EXEC    0xFE00u /* fixed-address executable (eboot.bin) */
#define VITA_ET_SCE_RELEXEC 0xFE04u /* relocatable module (.suprx) */

typedef struct {
    uint32_t type;
    uint32_t vaddr;
    uint32_t memsz;
    uint32_t flags;
    uint32_t paddr;
    uint8_t *data;   /* decompressed file contents, filesz bytes */
    uint32_t filesz;
} VitaSegment;

typedef struct {
    char library[64];
    uint32_t library_nid;
    uint32_t num_functions;
    uint32_t num_vars;
    uint32_t *func_nids;    /* num_functions entries */
    uint32_t *func_entries; /* stub address for each function */
    uint32_t *var_nids;     /* num_vars entries */
    uint32_t *var_entries;
} VitaImportLib;

typedef struct {
    uint16_t e_type;
    uint32_t e_entry;
    char module_name[28];
    uint32_t module_info_offset; /* inside segment 0 */
    uint32_t module_start;       /* absolute address, 0 if none */
    uint32_t module_stop;        /* absolute address, 0 if none */
    uint32_t tls_start, tls_filesz, tls_memsz;
    VitaSegment *segments;
    uint32_t num_segments;
    VitaImportLib *imports;
    uint32_t num_imports;
} VitaModule;

/* Parses an in-memory file. Returns 0 on success, or a negative code and
 * writes a message to err. The module owns copies of everything it needs. */
int vita_module_parse(const uint8_t *file, size_t size, VitaModule *out,
                      char *err, size_t errlen);
int vita_module_load_file(const char *path, VitaModule *out, char *err,
                          size_t errlen);
void vita_module_free(VitaModule *m);

/* Reads len bytes at a Vita virtual address from the parsed segments.
 * Returns a pointer into segment data, or NULL if out of range. */
const uint8_t *vita_module_ptr(const VitaModule *m, uint32_t vaddr,
                               uint32_t len);

#endif
