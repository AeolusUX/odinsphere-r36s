/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osrt/elf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* zlib's stable C ABI; kept local so the parser can build in a minimal
 * cross-toolchain image that has the runtime library but not zlib headers. */
typedef unsigned long OsrtZSize;
extern int uncompress(unsigned char *dest, OsrtZSize *dest_size,
                      const unsigned char *source, OsrtZSize source_size);

#define SCE_MAGIC 0x00454353u
#define ELF_MAGIC 0x464c457fu
#define PT_LOAD 1u
#define PT_SCE_RELA 0x60000000u
#define Z_OK 0

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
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

static int range_ok(uint64_t offset, uint64_t length, size_t total)
{
    return offset <= total && length <= (uint64_t)total - offset;
}

static const uint8_t *segment_address(const OsrtElf *elf, uint32_t address,
                                     uint32_t length)
{
    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *s = &elf->segments[i];
        uint64_t offset;
        if (s->type != PT_LOAD || !s->bytes || address < s->vaddr)
            continue;
        offset = (uint64_t)address - s->vaddr;
        if (offset <= s->filesz && length <= s->filesz - offset)
            return s->bytes + offset;
    }
    return NULL;
}

static int copy_guest_string(const OsrtElf *elf, uint32_t address, char *out,
                             size_t capacity)
{
    size_t n = 0;
    while (n + 1 < capacity) {
        const uint8_t *p = segment_address(elf, address + (uint32_t)n, 1);
        if (!p)
            return -1;
        if (!*p) {
            out[n] = 0;
            return 0;
        }
        out[n++] = (char)*p;
    }
    out[n] = 0;
    return -1;
}

static int parse_exports(OsrtElf *elf, uint8_t *info_bytes, size_t info_size,
                         uint32_t export_top, uint32_t export_end,
                         char *error, size_t error_size)
{
    uint32_t count = 0;
    if (export_top > export_end || export_end > info_size) {
        set_error(error, error_size, "module export table range is invalid");
        return -1;
    }
    for (uint32_t offset = export_top; offset < export_end;) {
        uint16_t size;
        if (export_end - offset < 2) {
            set_error(error, error_size, "truncated module export header");
            return -1;
        }
        size = get16(info_bytes + offset);
        if (size != 0x20 || size > export_end - offset) {
            set_error(error, error_size, "invalid module export size %#x", size);
            return -1;
        }
        count++;
        offset += size;
    }
    elf->exports = calloc(count ? count : 1, sizeof(*elf->exports));
    if (!elf->exports) {
        set_error(error, error_size, "out of memory for module exports");
        return -1;
    }
    elf->export_count = count;

    for (uint32_t i = 0, offset = export_top; i < count; i++, offset += 0x20) {
        const uint8_t *entry = info_bytes + offset;
        OsrtExportLibrary *lib = &elf->exports[i];
        uint32_t name = get32(entry + 20);
        uint32_t nids_address = get32(entry + 24);
        uint32_t entries_address = get32(entry + 28);
        uint64_t total_count;
        const uint8_t *nids, *entries;

        lib->function_count = get16(entry + 6);
        lib->variable_count = get16(entry + 8);
        lib->library_nid = get32(entry + 16);
        if (copy_guest_string(elf, name, lib->name, sizeof(lib->name)))
            snprintf(lib->name, sizeof(lib->name), "lib_%08X",
                     lib->library_nid);
        total_count = (uint64_t)lib->function_count + lib->variable_count;
        if (!total_count)
            continue;
        if (total_count > UINT32_MAX / 4u) {
            set_error(error, error_size, "%s export count overflows", lib->name);
            return -1;
        }
        nids = segment_address(elf, nids_address, (uint32_t)total_count * 4u);
        entries = segment_address(elf, entries_address,
                                  (uint32_t)total_count * 4u);
        if (!nids || !entries) {
            set_error(error, error_size, "%s export arrays are out of range",
                      lib->name);
            return -1;
        }
        if (lib->function_count) {
            lib->function_nids = calloc(lib->function_count, sizeof(uint32_t));
            lib->function_entries = calloc(lib->function_count,
                                           sizeof(uint32_t));
            if (!lib->function_nids || !lib->function_entries)
                goto no_memory;
            for (uint32_t j = 0; j < lib->function_count; j++) {
                lib->function_nids[j] = get32(nids + j * 4u);
                lib->function_entries[j] = get32(entries + j * 4u);
            }
        }
        if (lib->variable_count) {
            uint32_t first = lib->function_count;
            lib->variable_nids = calloc(lib->variable_count, sizeof(uint32_t));
            lib->variable_entries = calloc(lib->variable_count,
                                           sizeof(uint32_t));
            if (!lib->variable_nids || !lib->variable_entries)
                goto no_memory;
            for (uint32_t j = 0; j < lib->variable_count; j++) {
                lib->variable_nids[j] = get32(nids + (first + j) * 4u);
                lib->variable_entries[j] = get32(entries + (first + j) * 4u);
            }
        }
        continue;

no_memory:
        set_error(error, error_size, "out of memory for %s exports", lib->name);
        return -1;
    }
    return 0;
}

static int parse_imports(OsrtElf *elf, char *error, size_t error_size)
{
    const uint8_t *info;
    OsrtSegment *info_segment;
    uint32_t import_top, import_end, count = 0;
    uint32_t info_offset = elf->entry & 0x3fffffffu;
    uint16_t info_index = (uint16_t)(elf->entry >> 30);

    if (info_index >= elf->segment_count ||
        elf->segments[info_index].type != PT_LOAD ||
        info_offset > elf->segments[info_index].filesz ||
        elf->segments[info_index].filesz - info_offset < 0x5c) {
        set_error(error, error_size, "module info location is invalid");
        return -1;
    }
    elf->module_info_segment = info_index;
    elf->module_info_offset = info_offset;
    info_segment = &elf->segments[info_index];
    info = info_segment->bytes + info_offset;
    memcpy(elf->module_name, info + 4, sizeof(elf->module_name) - 1);
    elf->module_name[sizeof(elf->module_name) - 1] = 0;
    {
        uint32_t stop = get32(info + 72);
        elf->module_stop = (stop == 0 || stop == UINT32_MAX) ? 0 :
                           info_segment->vaddr + stop;
    }
    if (parse_exports(elf, info_segment->bytes, info_segment->filesz,
                      get32(info + 36), get32(info + 40), error, error_size))
        return -1;
    /* The main export carries the ARM/Thumb tag. The module-info offset
     * can omit it and can be zero for an entry at the segment base. */
    for (uint32_t i = 0; i < elf->export_count; i++) {
        const OsrtExportLibrary *lib = &elf->exports[i];
        if (lib->library_nid != 0)
            continue;
        for (uint32_t j = 0; j < lib->function_count; j++) {
            if (lib->function_nids[j] != 0x935CD196u)
                continue;
            uint32_t entry = lib->function_entries[j];
            uint32_t offset = get32(info + 68);
            if (!entry || (uint64_t)(entry & ~1u) !=
                          (uint64_t)info_segment->vaddr + (offset & ~1u) ||
                ((offset & 1u) && !(entry & 1u)) ||
                (elf->module_start && elf->module_start != entry)) {
                set_error(error, error_size, "inconsistent module_start export");
                return -1;
            }
            elf->module_start = entry;
        }
    }
    import_top = get32(info + 44);
    import_end = get32(info + 48);
    if (import_top > import_end || import_end > info_segment->filesz) {
        set_error(error, error_size, "module import table range is invalid");
        return -1;
    }
    for (uint32_t offset = import_top; offset < import_end;) {
        uint16_t size;
        if (import_end - offset < 2) {
            set_error(error, error_size, "truncated module import header");
            return -1;
        }
        size = get16(info_segment->bytes + offset);
        if ((size != 0x24 && size != 0x34) || size > import_end - offset) {
            set_error(error, error_size, "invalid module import size %#x", size);
            return -1;
        }
        count++;
        offset += size;
    }
    elf->imports = calloc(count ? count : 1, sizeof(*elf->imports));
    if (!elf->imports) {
        set_error(error, error_size, "out of memory for module imports");
        return -1;
    }
    elf->import_count = count;
    for (uint32_t i = 0, offset = import_top; i < count; i++) {
        const uint8_t *entry = info_segment->bytes + offset;
        OsrtImportLibrary *lib = &elf->imports[i];
        uint16_t size = get16(entry);
        uint32_t name, function_nids, function_entries;
        uint32_t variable_nids, variable_entries;
        const uint8_t *table;

        if (size == 0x34) {
            lib->function_count = get16(entry + 6);
            lib->variable_count = get16(entry + 8);
            lib->library_nid = get32(entry + 16);
            name = get32(entry + 20);
            function_nids = get32(entry + 28);
            function_entries = get32(entry + 32);
            variable_nids = get32(entry + 36);
            variable_entries = get32(entry + 40);
        } else {
            lib->function_count = get16(entry + 6);
            lib->variable_count = get16(entry + 8);
            lib->library_nid = get32(entry + 12);
            name = get32(entry + 16);
            function_nids = get32(entry + 20);
            function_entries = get32(entry + 24);
            variable_nids = get32(entry + 28);
            variable_entries = get32(entry + 32);
        }
        if (copy_guest_string(elf, name, lib->name, sizeof(lib->name)))
            snprintf(lib->name, sizeof(lib->name), "lib_%08X", lib->library_nid);

        if (lib->function_count) {
            table = segment_address(elf, function_nids,
                                    lib->function_count * 4u);
            if (!table) goto bad_table;
            lib->function_nids = calloc(lib->function_count, sizeof(uint32_t));
            if (!lib->function_nids) goto no_memory;
            for (uint32_t j = 0; j < lib->function_count; j++)
                lib->function_nids[j] = get32(table + j * 4u);
            table = segment_address(elf, function_entries,
                                    lib->function_count * 4u);
            if (!table) goto bad_table;
            lib->function_entries = calloc(lib->function_count,
                                           sizeof(uint32_t));
            if (!lib->function_entries) goto no_memory;
            for (uint32_t j = 0; j < lib->function_count; j++)
                lib->function_entries[j] = get32(table + j * 4u);
        }
        if (lib->variable_count) {
            table = segment_address(elf, variable_nids,
                                    lib->variable_count * 4u);
            if (!table) goto bad_table;
            lib->variable_nids = calloc(lib->variable_count, sizeof(uint32_t));
            if (!lib->variable_nids) goto no_memory;
            for (uint32_t j = 0; j < lib->variable_count; j++)
                lib->variable_nids[j] = get32(table + j * 4u);
            table = segment_address(elf, variable_entries,
                                    lib->variable_count * 4u);
            if (!table) goto bad_table;
            lib->variable_entries = calloc(lib->variable_count,
                                           sizeof(uint32_t));
            if (!lib->variable_entries) goto no_memory;
            for (uint32_t j = 0; j < lib->variable_count; j++)
                lib->variable_entries[j] = get32(table + j * 4u);
        }
        offset += size;
        continue;

bad_table:
        set_error(error, error_size, "%s import tables are out of range",
                  lib->name);
        return -1;
no_memory:
        set_error(error, error_size, "out of memory for %s imports", lib->name);
        return -1;
    }
    return 0;
}

static int unpack_segment(const uint8_t *file, size_t file_size,
                          uint64_t info_offset, const uint8_t *ph,
                          OsrtSegment *segment, char *error,
                          size_t error_size, unsigned index)
{
    uint32_t file_size_expected = get32(ph + 16);
    uint32_t memory_size = get32(ph + 20);
    uint64_t data_offset = get64(file + info_offset);
    uint64_t data_size = get64(file + info_offset + 8);
    uint64_t compression = get64(file + info_offset + 16);
    uint64_t encryption = get64(file + info_offset + 24);

    if (encryption != 2) {
        set_error(error, error_size, "segment %u is encrypted", index);
        return -1;
    }
    if (!range_ok(data_offset, data_size, file_size)) {
        set_error(error, error_size, "segment %u data is out of range", index);
        return -1;
    }

    segment->bytes = malloc(file_size_expected ? file_size_expected : 1);
    if (!segment->bytes) {
        set_error(error, error_size, "out of memory for segment %u", index);
        return -1;
    }
    segment->filesz = file_size_expected;
    segment->memsz = memory_size;

    if (compression == 2) {
        OsrtZSize actual = file_size_expected;
        int rc = uncompress(segment->bytes, &actual, file + data_offset,
                            (OsrtZSize)data_size);
        if (rc != Z_OK || actual != file_size_expected) {
            set_error(error, error_size,
                      "segment %u zlib output size mismatch (status %d)",
                      index, rc);
            free(segment->bytes);
            segment->bytes = NULL;
            return -1;
        }
    } else if (compression == 1 && data_size == file_size_expected) {
        memcpy(segment->bytes, file + data_offset, file_size_expected);
    } else {
        set_error(error, error_size,
                  "segment %u has unsupported compression %llu", index,
                  (unsigned long long)compression);
        free(segment->bytes);
        segment->bytes = NULL;
        return -1;
    }
    return 0;
}

/* Plain ELF (a decrypted eboot saved without its SCE header): the segment
 * bytes sit uncompressed at p_offset. */
static int copy_elf_segment(const uint8_t *file, size_t file_size,
                            const uint8_t *ph, OsrtSegment *segment,
                            char *error, size_t error_size, unsigned index)
{
    uint32_t offset = get32(ph + 4);
    uint32_t file_bytes = get32(ph + 16);

    if (!range_ok(offset, file_bytes, file_size)) {
        set_error(error, error_size, "segment %u data is out of range", index);
        return -1;
    }
    segment->bytes = malloc(file_bytes ? file_bytes : 1);
    if (!segment->bytes) {
        set_error(error, error_size, "out of memory for segment %u", index);
        return -1;
    }
    segment->filesz = file_bytes;
    segment->memsz = get32(ph + 20);
    memcpy(segment->bytes, file + offset, file_bytes);
    return 0;
}

void osrt_elf_free(OsrtElf *elf)
{
    if (!elf)
        return;
    for (uint16_t i = 0; i < elf->segment_count; i++)
        free(elf->segments[i].bytes);
    for (uint32_t i = 0; i < elf->export_count; i++) {
        free(elf->exports[i].function_nids);
        free(elf->exports[i].function_entries);
        free(elf->exports[i].variable_nids);
        free(elf->exports[i].variable_entries);
    }
    for (uint32_t i = 0; i < elf->import_count; i++) {
        free(elf->imports[i].function_nids);
        free(elf->imports[i].function_entries);
        free(elf->imports[i].variable_nids);
        free(elf->imports[i].variable_entries);
    }
    free(elf->imports);
    free(elf->exports);
    free(elf->segments);
    memset(elf, 0, sizeof(*elf));
}

int osrt_elf_parse_self_file(const char *path, OsrtElf *out,
                             char *error, size_t error_size)
{
    FILE *file;
    long length;
    uint8_t *bytes;
    int result;

    if (!path || !out) {
        set_error(error, error_size, "invalid SELF/ELF file arguments");
        return -1;
    }
    file = fopen(path, "rb");
    if (!file) {
        set_error(error, error_size, "could not open %s", path);
        return -1;
    }
    if (fseek(file, 0, SEEK_END) || (length = ftell(file)) <= 0 ||
        fseek(file, 0, SEEK_SET)) {
        set_error(error, error_size, "%s is invalid or unreadable", path);
        fclose(file);
        return -1;
    }
    bytes = malloc((size_t)length);
    if (!bytes || fread(bytes, 1, (size_t)length, file) != (size_t)length) {
        set_error(error, error_size, "could not read %s", path);
        free(bytes);
        fclose(file);
        return -1;
    }
    fclose(file);
    result = osrt_elf_parse_self(bytes, (size_t)length, out, error, error_size);
    free(bytes);
    return result;
}

int osrt_elf_parse_self(const uint8_t *file, size_t file_size, OsrtElf *out,
                        char *error, size_t error_size)
{
    uint64_t elf_offset, ph_offset, segment_info_offset;
    uint16_t ph_count;
    const uint8_t *header;
    int is_self;

    memset(out, 0, sizeof(*out));
    if (file_size >= 52 && get32(file) == ELF_MAGIC) {
        is_self = 0;
        elf_offset = 0;
        ph_offset = get32(file + 28);
        segment_info_offset = 0;
    } else if (file_size >= 0x60 && get32(file) == SCE_MAGIC) {
        is_self = 1;
        elf_offset = get64(file + 0x40);
        ph_offset = get64(file + 0x48);
        segment_info_offset = get64(file + 0x58);
    } else {
        set_error(error, error_size, "not a Vita SELF or ELF file");
        return -1;
    }
    if (!range_ok(elf_offset, 52, file_size) ||
        !range_ok(ph_offset, 32, file_size) ||
        (is_self && !range_ok(segment_info_offset, 32, file_size))) {
        set_error(error, error_size, "SELF header offsets are out of range");
        return -1;
    }
    header = file + elf_offset;
    if (get32(header) != ELF_MAGIC || header[4] != 1 || header[5] != 1 ||
        get16(header + 18) != 40) {
        set_error(error, error_size, "embedded ELF is not little-endian ARM32");
        return -1;
    }
    out->type = get16(header + 16);
    out->entry = get32(header + 24);
    ph_count = get16(header + 44);
    if (out->type != 0xfe04 || ph_count == 0 || ph_count > 8 ||
        !range_ok(ph_offset, (uint64_t)ph_count * 32, file_size) ||
        (is_self && !range_ok(segment_info_offset, (uint64_t)ph_count * 32,
                              file_size))) {
        set_error(error, error_size, "invalid relocatable Vita ELF table");
        return -1;
    }
    out->segments = calloc(ph_count, sizeof(*out->segments));
    if (!out->segments) {
        set_error(error, error_size, "out of memory for segment table");
        return -1;
    }
    out->segment_count = ph_count;

    for (uint16_t i = 0; i < ph_count; i++) {
        const uint8_t *ph = file + ph_offset + (uint64_t)i * 32;
        OsrtSegment *segment = &out->segments[i];
        segment->type = get32(ph);
        segment->vaddr = get32(ph + 8);
        segment->flags = get32(ph + 24);
        if (segment->type != PT_LOAD && segment->type != PT_SCE_RELA)
            continue;
        if (is_self ? unpack_segment(file, file_size,
                                     segment_info_offset + (uint64_t)i * 32,
                                     ph, segment, error, error_size, i)
                    : copy_elf_segment(file, file_size, ph, segment, error,
                                       error_size, i)) {
            osrt_elf_free(out);
            return -1;
        }
    }
    if (parse_imports(out, error, error_size)) {
        osrt_elf_free(out);
        return -1;
    }
    return 0;
}

int osrt_elf_check_file(const char *path)
{
    /* The SCE header, program headers and segment table all sit near the
     * start of the file, before any segment data. */
    uint8_t head[0x10000];
    size_t got;
    FILE *file = path ? fopen(path, "rb") : NULL;

    if (!file)
        return OSRT_FILE_UNREADABLE;
    got = fread(head, 1, sizeof(head), file);
    fclose(file);
    if (got >= 52 && get32(head) == ELF_MAGIC)
        return head[4] == 1 && head[5] == 1 && get16(head + 18) == 40 ?
               OSRT_FILE_OK : OSRT_FILE_NOT_VITA;
    if (got < 0x60 || get32(head) != SCE_MAGIC)
        return OSRT_FILE_NOT_VITA;
    {
        uint64_t elf_offset = get64(head + 0x40);
        uint64_t info_offset = get64(head + 0x58);
        uint16_t count;

        if (!range_ok(elf_offset, 52, got) ||
            get32(head + elf_offset) != ELF_MAGIC)
            return OSRT_FILE_NOT_VITA;
        count = get16(head + elf_offset + 44);
        if (!range_ok(info_offset, (uint64_t)count * 32, got))
            return OSRT_FILE_OK; /* let the full parser report it */
        for (uint16_t i = 0; i < count; i++) {
            const uint8_t *info = head + info_offset + (uint64_t)i * 32;
            /* Only segments with data carry an encryption flag. */
            if (get64(info + 8) && get64(info + 24) == 1)
                return OSRT_FILE_ENCRYPTED;
        }
    }
    return OSRT_FILE_OK;
}
