/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "osrt/loader.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PT_LOAD 1u
#define PT_SCE_RELA 0x60000000u

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void set_error(char *out, size_t out_size, const char *fmt, ...)
{
    if (!out || !out_size)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out, out_size, fmt, ap);
    va_end(ap);
}

static int patch_thumb_mov(uint8_t *where, uint16_t immediate)
{
    uint16_t first = get16(where);
    uint16_t second = get16(where + 2);

    /* Accept only Thumb-2 MOVW/MOVT instruction encodings. */
    if ((first & 0xfbf0u) != 0xf240u && (first & 0xfbf0u) != 0xf2c0u)
        return -1;
    first = (uint16_t)((first & ~0x040fu) |
                       ((immediate >> 12) & 0x000fu) |
                       ((immediate & 0x0800u) >> 1));
    second = (uint16_t)((second & ~0x70ffu) |
                        ((immediate & 0x0700u) << 4) |
                        (immediate & 0x00ffu));
    put16(where, first);
    put16(where + 2, second);
    return 0;
}

static int patch_value(uint8_t *where, unsigned code, uint32_t value)
{
    switch (code) {
    case 0: return 0; /* R_ARM_NONE */
    case 2: /* R_ARM_ABS32 */
    case 38: /* R_ARM_TARGET1 */
        put32(where, value);
        return 0;
    case 47: return patch_thumb_mov(where, (uint16_t)value);
    case 48: return patch_thumb_mov(where, (uint16_t)(value >> 16));
    default: return -1;
    }
}

static int apply_one(const OsrtElf *elf, const OsrtLoadedImage *loaded,
                     unsigned patch_segment, uint32_t patch_offset,
                     unsigned symbol_segment, unsigned code, uint32_t addend,
                     char *error, size_t error_size)
{
    const OsrtSegment *patch;
    uint8_t *where;
    uint32_t symbol, value;

    if (patch_segment >= elf->segment_count ||
        (symbol_segment != 15 && symbol_segment >= elf->segment_count) ||
        elf->segments[patch_segment].type != PT_LOAD ||
        (symbol_segment != 15 &&
         elf->segments[symbol_segment].type != PT_LOAD)) {
        set_error(error, error_size, "relocation references non-load segment");
        return -1;
    }
    patch = &elf->segments[patch_segment];
    if (patch_offset > patch->memsz || patch->memsz - patch_offset < 4) {
        set_error(error, error_size, "relocation patch is outside segment %u",
                  patch_segment);
        return -1;
    }
    where = (uint8_t *)(uintptr_t)loaded->segment_addresses[patch_segment] +
            patch_offset;
    symbol = symbol_segment == 15 ? 0 :
             loaded->segment_addresses[symbol_segment];
    value = symbol + addend;

    if (!patch_value(where, code, value))
        return 0;
    set_error(error, error_size, "invalid relocation %u at segment %u+%#x",
              code, patch_segment, patch_offset);
    return -1;
}

static int apply_relocations(const OsrtElf *elf, OsrtLoadedImage *loaded,
                             char *error, size_t error_size)
{
    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *table = &elf->segments[i];
        size_t offset = 0;
        if (table->type != PT_SCE_RELA)
            continue;
        while (offset < table->filesz) {
            uint32_t first, addend, patch_offset;
            unsigned format, symbol_segment, patch_segment, code;
            unsigned second_code = 0, second_distance = 0;

            if (table->filesz - offset < 4) {
                set_error(error, error_size, "truncated relocation record");
                return -1;
            }
            first = get32(table->bytes + offset);
            format = first & 15;
            symbol_segment = (first >> 4) & 15;
            code = (first >> 8) & 255;
            patch_segment = (first >> 16) & 15;
            if (format == 0) {
                if (table->filesz - offset < 12) {
                    set_error(error, error_size, "truncated long relocation");
                    return -1;
                }
                second_code = (first >> 20) & 255;
                second_distance = first >> 28;
                addend = get32(table->bytes + offset + 4);
                patch_offset = get32(table->bytes + offset + 8);
                offset += 12;
            } else if (format == 1) {
                uint32_t extra;
                if (table->filesz - offset < 8) {
                    set_error(error, error_size, "truncated short relocation");
                    return -1;
                }
                extra = get32(table->bytes + offset + 4);
                patch_offset = ((extra & 0x3ffu) << 12) |
                               ((first >> 20) & 0xfffu);
                addend = extra >> 10;
                offset += 8;
            } else {
                set_error(error, error_size,
                          "unsupported relocation format %u", format);
                return -1;
            }
            if (apply_one(elf, loaded, patch_segment, patch_offset,
                          symbol_segment, code, addend, error, error_size))
                return -1;
            if (second_code) {
                uint32_t second_offset = patch_offset + second_distance * 2;
                if (apply_one(elf, loaded, patch_segment, second_offset,
                              symbol_segment, second_code, addend, error,
                              error_size))
                    return -1;
            }
            loaded->relocation_records++;
        }
    }
    return 0;
}

int osrt_elf_load_relocated(const OsrtElf *elf, OsrtLoadedImage *loaded,
                            char *error, size_t error_size)
{
    uint32_t low = UINT32_MAX;
    uint64_t high = 0;
    long page_size = sysconf(_SC_PAGESIZE);
    size_t page;

    memset(loaded, 0, sizeof(*loaded));
    if (page_size <= 0) {
        set_error(error, error_size, "could not determine page size");
        return -1;
    }
    page = (size_t)page_size;
    loaded->segment_addresses = calloc(elf->segment_count,
                                       sizeof(*loaded->segment_addresses));
    if (!loaded->segment_addresses) {
        set_error(error, error_size, "out of memory for segment map");
        return -1;
    }
    loaded->segment_count = elf->segment_count;

    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *s = &elf->segments[i];
        uint64_t end;
        if (s->type != PT_LOAD || !s->memsz)
            continue;
        if (s->memsz < s->filesz) {
            set_error(error, error_size, "segment %u memory size is too small", i);
            goto fail;
        }
        end = (uint64_t)s->vaddr + s->memsz;
        if (end > UINT32_MAX) {
            set_error(error, error_size, "segment %u address overflows", i);
            goto fail;
        }
        if (s->vaddr < low)
            low = s->vaddr;
        if (end > high)
            high = end;
    }
    if (low == UINT32_MAX || high <= low) {
        set_error(error, error_size, "ELF has no loadable memory segments");
        goto fail;
    }
    low &= ~((uint32_t)page - 1u);
    high = (high + page - 1u) & ~((uint64_t)page - 1u);
    if (high > UINT32_MAX || high - low > SIZE_MAX) {
        set_error(error, error_size, "ELF map range overflows");
        goto fail;
    }
    loaded->mapping_size = (size_t)(high - low);
    loaded->mapping = mmap((void *)(uintptr_t)low, loaded->mapping_size,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (loaded->mapping == MAP_FAILED) {
        loaded->mapping = NULL;
        set_error(error, error_size, "mmap for guest image failed");
        goto fail;
    }
    if ((uint64_t)(uintptr_t)loaded->mapping + loaded->mapping_size >
        UINT32_MAX) {
        set_error(error, error_size, "guest map is outside 32-bit address space");
        goto fail;
    }

    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *s = &elf->segments[i];
        uint8_t *destination;
        if (s->type != PT_LOAD || !s->memsz)
            continue;
        loaded->segment_addresses[i] = (uint32_t)(uintptr_t)loaded->mapping +
                                       (s->vaddr - low);
        destination = (uint8_t *)(uintptr_t)loaded->segment_addresses[i];
        memcpy(destination, s->bytes, s->filesz);
        memset(destination + s->filesz, 0, s->memsz - s->filesz);
    }
    if (apply_relocations(elf, loaded, error, error_size))
        goto fail;

    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *s = &elf->segments[i];
        uintptr_t start, end;
        int protection = 0;
        if (s->type != PT_LOAD || !s->memsz)
            continue;
        start = (uintptr_t)loaded->segment_addresses[i] & ~(page - 1u);
        end = ((uintptr_t)loaded->segment_addresses[i] + s->memsz + page - 1u) &
              ~(page - 1u);
        if (s->flags & 4) protection |= PROT_READ;
        if (s->flags & 2) protection |= PROT_WRITE;
        if (s->flags & 1) protection |= PROT_EXEC;
        if (mprotect((void *)start, end - start, protection)) {
            set_error(error, error_size, "mprotect for segment %u failed", i);
            goto fail;
        }
        if (s->flags & 1)
            __builtin___clear_cache((char *)start, (char *)end);
    }
    return 0;

fail:
    osrt_elf_unload(loaded);
    return -1;
}

static uint8_t *mapped_guest_range(const OsrtElf *elf,
                                   const OsrtLoadedImage *loaded,
                                   uint32_t address, size_t length,
                                   uint32_t *segment_index)
{
    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *segment = &elf->segments[i];
        uint32_t offset;
        if (segment->type != PT_LOAD || !loaded->segment_addresses[i] ||
            address < segment->vaddr)
            continue;
        offset = address - segment->vaddr;
        if (offset <= segment->memsz &&
            length <= (size_t)(segment->memsz - offset)) {
            if (segment_index)
                *segment_index = i;
            return (uint8_t *)(uintptr_t)loaded->segment_addresses[i] + offset;
        }
    }
    return NULL;
}

static int make_guest_range_writable(const OsrtElf *elf,
                                     const OsrtLoadedImage *loaded,
                                     uint32_t address, size_t length,
                                     uint8_t **out, uintptr_t *page_start,
                                     size_t *page_length, int *old_protection,
                                     char *error, size_t error_size)
{
    uint32_t segment_index;
    uint8_t *range = mapped_guest_range(elf, loaded, address, length,
                                        &segment_index);
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t start, end;
    const OsrtSegment *segment;
    int protection = 0;

    if (!range) {
        set_error(error, error_size, "import slot %#x is outside load segments",
                  address);
        return -1;
    }
    if (page_size <= 0) {
        set_error(error, error_size, "could not determine page size");
        return -1;
    }
    segment = &elf->segments[segment_index];
    if (segment->flags & 4) protection |= PROT_READ;
    if (segment->flags & 2) protection |= PROT_WRITE;
    if (segment->flags & 1) protection |= PROT_EXEC;
    start = (uintptr_t)range & ~((uintptr_t)page_size - 1u);
    if ((uintptr_t)range > UINTPTR_MAX - length) {
        set_error(error, error_size, "import slot range overflows");
        return -1;
    }
    end = ((uintptr_t)range + length + (uintptr_t)page_size - 1u) &
          ~((uintptr_t)page_size - 1u);
    if (mprotect((void *)start, end - start, protection | PROT_WRITE)) {
        set_error(error, error_size, "could not make import slot %#x writable",
                  address);
        return -1;
    }
    *out = range;
    *page_start = start;
    *page_length = end - start;
    *old_protection = protection;
    return 0;
}

static int restore_guest_range(uint32_t guest_address, uintptr_t page_start,
                               size_t page_length, int protection,
                               char *error, size_t error_size)
{
    if (mprotect((void *)page_start, page_length, protection)) {
        set_error(error, error_size,
                  "could not restore protection for import slot %#x",
                  guest_address);
        return -1;
    }
    return 0;
}

enum { VERIFY_REFERENCE, VALIDATE_REFERENCE, WRITE_REFERENCE };

static int variable_references(const OsrtElf *elf, const OsrtLoadedImage *loaded,
                               uint32_t address, uint32_t symbol, int operation,
                               char *error, size_t error_size)
{
    const uint8_t *table = mapped_guest_range(elf, loaded, address, 4, NULL);
    if (!table)
        goto invalid;
    /* The 24-bit byte count includes the four-byte table header. */
    uint32_t length = (get32(table) >> 4) & 0xffffffu;
    if (length < 4 || (length & 3u) ||
        !mapped_guest_range(elf, loaded, address, length, NULL))
        goto invalid;
    for (uint32_t pos = 4; pos < length;) {
        uint32_t descriptor = get32(table + pos);
        unsigned format = descriptor & 15u;
        uint32_t bytes = format == 1 ? 8 : 12;
        unsigned segment = (descriptor >> 4) & 15u;
        unsigned code = (descriptor >> 8) & 255u;
        if ((format != 1 && format != 2) || length - pos < bytes ||
            segment >= elf->segment_count)
            goto invalid;
        const OsrtSegment *destination = &elf->segments[segment];
        uint32_t offset = get32(table + pos + 4);
        uint32_t addend = format == 1 ? descriptor >> 16 : get32(table + pos + 8);
        if (destination->type != PT_LOAD || !loaded->segment_addresses[segment] ||
            offset > destination->memsz || destination->memsz - offset < 4 ||
            offset > UINT32_MAX - destination->vaddr)
            goto invalid;
        uint32_t patch_address = destination->vaddr + offset;
        if ((uint64_t)patch_address + 4 > address &&
            patch_address < (uint64_t)address + length)
            goto invalid;
        uint8_t *patch = (uint8_t *)(uintptr_t)loaded->segment_addresses[segment] + offset;
        uint8_t expected[4];
        memcpy(expected, patch, sizeof(expected));
        if (patch_value(expected, code, symbol + addend)) {
            set_error(error, error_size, "invalid variable relocation %u at %#x",
                      code, patch_address);
            return -1;
        }
        if (operation == VERIFY_REFERENCE && memcmp(expected, patch, 4)) {
            set_error(error, error_size, "variable reference at %#x has the wrong address",
                      patch_address);
            return -1;
        }
        if (operation == WRITE_REFERENCE && code) {
            uintptr_t page;
            size_t page_length;
            int protection;
            if (make_guest_range_writable(elf, loaded, patch_address, 4, &patch,
                                          &page, &page_length, &protection, error, error_size))
                return -1;
            memcpy(patch, expected, sizeof(expected));
            if (protection & PROT_EXEC)
                __builtin___clear_cache((char *)patch, (char *)patch + sizeof(expected));
            if (restore_guest_range(patch_address, page, page_length, protection,
                                    error, error_size))
                return -1;
        }
        pos += bytes;
    }
    return 0;
invalid:
    set_error(error, error_size, "malformed variable reference table at %#x", address);
    return -1;
}

int osrt_elf_verify_variable_import(const OsrtElf *elf, const OsrtLoadedImage *loaded,
                                    uint32_t table, uint32_t target,
                                    char *error, size_t error_size)
{
    return variable_references(elf, loaded, table, target, VERIFY_REFERENCE,
                               error, error_size);
}

static int bind_imports(const OsrtElf *elf, OsrtLoadedImage *loaded,
                          OsrtImportResolver resolver, void *userdata,
                          OsrtImportStats *stats, int trap_missing,
                          char *error, size_t error_size)
{
    static const uint8_t unresolved_stub[12] = {
        0x00, 0x00, 0xe0, 0xe3, 0x1e, 0xff,
        0x2f, 0xe1, 0x00, 0x00, 0xa0, 0xe1
    };
    OsrtImportStats result = {0, 0, 0};

    if (!elf || !loaded || !resolver) {
        set_error(error, error_size, "invalid import binder arguments");
        return -1;
    }
    if (sizeof(uintptr_t) != sizeof(uint32_t)) {
        set_error(error, error_size,
                  "native import binding requires a 32-bit host process");
        return -1;
    }

    for (uint32_t i = 0; i < elf->import_count; i++) {
        const OsrtImportLibrary *lib = &elf->imports[i];
        for (uint32_t j = 0; j < lib->function_count; j++) {
            uintptr_t target = 0, page_start;
            size_t page_length;
            int protection, resolve_status;
            uint8_t *stub;
            uint32_t address = lib->function_entries[j];

            resolve_status = resolver(lib->library_nid, lib->function_nids[j],
                                     0, &target, userdata);
            if (resolve_status < 0) {
                set_error(error, error_size,
                          "resolver failed for library %#x NID %#x",
                          lib->library_nid, lib->function_nids[j]);
                return -1;
            }
            int missing = resolve_status > 0 || !target;
            if (missing)
                result.unresolved++;
            if (missing != trap_missing)
                continue;
            if (target > UINT32_MAX) {
                set_error(error, error_size,
                          "function target for NID %#x exceeds ARM32",
                          lib->function_nids[j]);
                return -1;
            }
            if (make_guest_range_writable(elf, loaded, address, 12, &stub,
                                          &page_start, &page_length,
                                          &protection, error, error_size))
                return -1;
            if (memcmp(stub, unresolved_stub, sizeof(unresolved_stub)) != 0) {
                (void)restore_guest_range(address, page_start, page_length,
                                          protection, error, error_size);
                set_error(error, error_size,
                          "function stub %#x has an unknown instruction pattern",
                          address);
                return -1;
            }
            /* ARM-state absolute tail call: ldr pc,[pc,#-4], literal target,
             * then a NOP in the final word of the Vita 12-byte stub. */
            if (trap_missing) {
                put32(stub, 0xe7f000f0u); /* UDF #0 */
            } else {
                put32(stub, 0xe51ff004u);
                put32(stub + 4, (uint32_t)target);
                put32(stub + 8, 0xe1a00000u);
            }
            __builtin___clear_cache((char *)stub, (char *)stub + 12);
            if (restore_guest_range(address, page_start, page_length,
                                    protection, error, error_size))
                return -1;
            result.functions_bound++;
        }
        if (trap_missing)
            continue;
        for (uint32_t j = 0; j < lib->variable_count; j++) {
            uintptr_t target = 0;
            int resolve_status;
            uint32_t address = lib->variable_entries[j];

            resolve_status = resolver(lib->library_nid, lib->variable_nids[j],
                                     1, &target, userdata);
            if (resolve_status < 0) {
                set_error(error, error_size,
                          "resolver failed for variable library %#x NID %#x",
                          lib->library_nid, lib->variable_nids[j]);
                return -1;
            }
            if (resolve_status > 0 || !target) {
                result.unresolved++;
                continue;
            }
            if (target > UINT32_MAX || (address & 3u)) {
                set_error(error, error_size,
                          "variable import NID %#x has an invalid address",
                          lib->variable_nids[j]);
                return -1;
            }
            if (variable_references(elf, loaded, address, (uint32_t)target,
                                    VALIDATE_REFERENCE, error, error_size) ||
                variable_references(elf, loaded, address, (uint32_t)target,
                                    WRITE_REFERENCE, error, error_size))
                return -1;
            result.variables_bound++;
        }
    }
    if (stats)
        *stats = result;
    return 0;
}

int osrt_elf_bind_imports(const OsrtElf *elf, OsrtLoadedImage *loaded,
                          OsrtImportResolver resolver, void *userdata,
                          OsrtImportStats *stats, char *error, size_t error_size)
{
    return bind_imports(elf, loaded, resolver, userdata, stats, 0,
                        error, error_size);
}

int osrt_elf_trap_missing_functions(const OsrtElf *elf, OsrtLoadedImage *loaded,
                                    OsrtImportResolver resolver, void *userdata,
                                    char *error, size_t error_size)
{
    return bind_imports(elf, loaded, resolver, userdata, NULL, 1,
                        error, error_size);
}

void osrt_elf_unload(OsrtLoadedImage *loaded)
{
    if (!loaded)
        return;
    if (loaded->mapping)
        munmap(loaded->mapping, loaded->mapping_size);
    free(loaded->segment_addresses);
    memset(loaded, 0, sizeof(*loaded));
}
