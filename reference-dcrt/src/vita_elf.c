/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "vita_elf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define SCE_MAGIC 0x00454353u /* "SCE\0" */
#define ELF_MAGIC 0x464C457Fu /* "\x7fELF" */

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    if (!err || !errlen)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}
static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

const uint8_t *vita_module_ptr(const VitaModule *m, uint32_t vaddr,
                               uint32_t len)
{
    for (uint32_t i = 0; i < m->num_segments; i++) {
        const VitaSegment *s = &m->segments[i];
        if (!s->data || vaddr < s->vaddr)
            continue;
        uint64_t off = (uint64_t)vaddr - s->vaddr;
        if (off + len <= s->filesz)
            return s->data + off;
    }
    return NULL;
}

static int inflate_segment(const uint8_t *src, size_t srclen, uint8_t **out,
                           uint32_t *outlen, uint32_t expected)
{
    uLongf dlen = expected ? expected : (uLongf)srclen * 4;
    for (int attempt = 0; attempt < 6; attempt++) {
        uint8_t *buf = malloc(dlen ? dlen : 1);
        if (!buf)
            return -1;
        uLongf got = dlen;
        int rc = uncompress(buf, &got, src, (uLong)srclen);
        if (rc == Z_OK) {
            *out = buf;
            *outlen = (uint32_t)got;
            return 0;
        }
        free(buf);
        if (rc != Z_BUF_ERROR)
            return -1;
        dlen *= 2;
    }
    return -1;
}

static int parse_imports(VitaModule *m, char *err, size_t errlen)
{
    const VitaSegment *s0 = &m->segments[0];
    const uint8_t *mi = s0->data + m->module_info_offset;
    uint32_t top = rd32(mi + 44), end = rd32(mi + 48);
    if (top > end || end > s0->filesz) {
        set_err(err, errlen, "import table %#x..%#x outside segment 0", top, end);
        return -1;
    }
    /* First pass: count. */
    uint32_t count = 0;
    for (uint32_t off = top; off < end;) {
        uint16_t size = rd16(s0->data + off);
        if (size != 0x24 && size != 0x34) {
            set_err(err, errlen, "unknown import entry size %#x at %#x", size, off);
            return -1;
        }
        count++;
        off += size;
    }
    m->imports = calloc(count ? count : 1, sizeof(*m->imports));
    if (!m->imports)
        return -1;
    m->num_imports = count;

    uint32_t idx = 0;
    for (uint32_t off = top; off < end; idx++) {
        const uint8_t *e = s0->data + off;
        uint16_t size = rd16(e);
        VitaImportLib *lib = &m->imports[idx];
        uint32_t name_va, fnt, fet, vnt, vet;
        lib->num_functions = rd16(e + 6);
        lib->num_vars = rd16(e + 8);
        if (size == 0x34) {
            lib->library_nid = rd32(e + 16);
            name_va = rd32(e + 20);
            fnt = rd32(e + 28);
            fet = rd32(e + 32);
            vnt = rd32(e + 36);
            vet = rd32(e + 40);
        } else {
            lib->library_nid = rd32(e + 12);
            name_va = rd32(e + 16);
            fnt = rd32(e + 20);
            fet = rd32(e + 24);
            vnt = rd32(e + 28);
            vet = rd32(e + 32);
        }
        const uint8_t *name = vita_module_ptr(m, name_va, 1);
        if (name) {
            size_t n = 0;
            while (n + 1 < sizeof(lib->library) &&
                   vita_module_ptr(m, name_va + (uint32_t)n, 1) && name[n])
                n++;
            memcpy(lib->library, name, n);
        } else {
            snprintf(lib->library, sizeof(lib->library), "lib_%08X",
                     lib->library_nid);
        }
        uint32_t nf = lib->num_functions, nv = lib->num_vars;
        lib->func_nids = calloc(nf + 1, 4);
        lib->func_entries = calloc(nf + 1, 4);
        lib->var_nids = calloc(nv + 1, 4);
        lib->var_entries = calloc(nv + 1, 4);
        if (!lib->func_nids || !lib->func_entries || !lib->var_nids ||
            !lib->var_entries)
            return -1;
        const uint8_t *pn = nf ? vita_module_ptr(m, fnt, nf * 4) : NULL;
        const uint8_t *pe = nf ? vita_module_ptr(m, fet, nf * 4) : NULL;
        if (nf && (!pn || !pe)) {
            set_err(err, errlen, "%s: function tables out of range", lib->library);
            return -1;
        }
        for (uint32_t i = 0; i < nf; i++) {
            lib->func_nids[i] = rd32(pn + 4 * i);
            lib->func_entries[i] = rd32(pe + 4 * i);
        }
        const uint8_t *vn = nv ? vita_module_ptr(m, vnt, nv * 4) : NULL;
        const uint8_t *ve = nv ? vita_module_ptr(m, vet, nv * 4) : NULL;
        for (uint32_t i = 0; i < nv && vn && ve; i++) {
            lib->var_nids[i] = rd32(vn + 4 * i);
            lib->var_entries[i] = rd32(ve + 4 * i);
        }
        off += size;
    }
    return 0;
}

int vita_module_parse(const uint8_t *file, size_t size, VitaModule *out,
                      char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    if (size < 0x60) {
        set_err(err, errlen, "file too small");
        return -1;
    }
    int is_self = rd32(file) == SCE_MAGIC;
    uint64_t elf_off = 0, phdr_off, seginfo_off = 0;
    if (is_self) {
        elf_off = rd64(file + 0x40);
        phdr_off = rd64(file + 0x48);
        seginfo_off = rd64(file + 0x58);
    } else if (rd32(file) == ELF_MAGIC) {
        phdr_off = rd32(file + 28);
    } else {
        set_err(err, errlen, "not a SELF or ELF file");
        return -1;
    }
    if (elf_off + 52 > size || rd32(file + elf_off) != ELF_MAGIC) {
        set_err(err, errlen, "ELF header not found");
        return -1;
    }
    const uint8_t *eh = file + elf_off;
    if (eh[4] != 1 || eh[5] != 1 || rd16(eh + 18) != 40) {
        set_err(err, errlen, "not a 32-bit little-endian ARM ELF");
        return -1;
    }
    out->e_type = rd16(eh + 16);
    out->e_entry = rd32(eh + 24);
    uint16_t phnum = rd16(eh + 44);
    if (!is_self)
        phdr_off = rd32(eh + 28);
    if (phdr_off + (uint64_t)phnum * 32 > size || phnum == 0) {
        set_err(err, errlen, "program headers out of range");
        return -1;
    }
    out->segments = calloc(phnum, sizeof(VitaSegment));
    if (!out->segments)
        return -1;
    out->num_segments = phnum;

    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = file + phdr_off + 32u * i;
        VitaSegment *s = &out->segments[i];
        s->type = rd32(ph);
        uint32_t p_offset = rd32(ph + 4);
        s->vaddr = rd32(ph + 8);
        s->paddr = rd32(ph + 12);
        uint32_t filesz = rd32(ph + 16);
        s->memsz = rd32(ph + 20);
        s->flags = rd32(ph + 24);
        if (s->type != 1 /* PT_LOAD */ || filesz == 0)
            continue;
        const uint8_t *src;
        uint64_t srclen;
        int compressed = 0;
        if (is_self) {
            const uint8_t *si = file + seginfo_off + 32u * i;
            if (seginfo_off + 32u * (i + 1u) > size) {
                set_err(err, errlen, "segment info out of range");
                return -1;
            }
            uint64_t off = rd64(si), len = rd64(si + 8);
            compressed = rd64(si + 16) == 2;
            if (rd64(si + 24) != 2) {
                set_err(err, errlen,
                        "segment %u is encrypted; decrypt the game first", i);
                return -2;
            }
            src = file + off;
            srclen = len;
            if (off + len > size) {
                set_err(err, errlen, "segment %u out of range", i);
                return -1;
            }
        } else {
            if ((uint64_t)p_offset + filesz > size) {
                set_err(err, errlen, "segment %u out of range", i);
                return -1;
            }
            src = file + p_offset;
            srclen = filesz;
        }
        if (compressed) {
            if (inflate_segment(src, (size_t)srclen, &s->data, &s->filesz,
                                filesz)) {
                set_err(err, errlen, "segment %u: zlib error", i);
                return -1;
            }
        } else {
            s->data = malloc(srclen ? (size_t)srclen : 1);
            if (!s->data)
                return -1;
            memcpy(s->data, src, (size_t)srclen);
            s->filesz = (uint32_t)srclen;
        }
    }

    VitaSegment *s0 = &out->segments[0];
    if (!s0->data) {
        set_err(err, errlen, "segment 0 is empty");
        return -1;
    }
    /* Both executable types keep the module info offset in e_entry's low
     * 30 bits; the top bits name the segment, which is 0 for game code. */
    out->module_info_offset = out->e_entry & 0x3FFFFFFFu;
    if ((out->e_entry >> 30) != 0 ||
        out->module_info_offset + 0x5C > s0->filesz) {
        set_err(err, errlen, "module info offset %#x invalid", out->e_entry);
        return -1;
    }
    const uint8_t *mi = s0->data + out->module_info_offset;
    memcpy(out->module_name, mi + 4, 27);
    out->tls_start = rd32(mi + 56);
    out->tls_filesz = rd32(mi + 60);
    out->tls_memsz = rd32(mi + 64);
    uint32_t start = rd32(mi + 68), stop = rd32(mi + 72);
    out->module_start = start == 0xFFFFFFFFu ? 0 : s0->vaddr + start;
    out->module_stop = stop == 0xFFFFFFFFu ? 0 : s0->vaddr + stop;
    return parse_imports(out, err, errlen);
}

int vita_module_load_file(const char *path, VitaModule *out, char *err,
                          size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        set_err(err, errlen, "cannot open %s", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > (256L << 20)) {
        fclose(f);
        set_err(err, errlen, "%s: unexpected size", path);
        return -1;
    }
    uint8_t *buf = malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        set_err(err, errlen, "%s: read failed", path);
        return -1;
    }
    fclose(f);
    int rc = vita_module_parse(buf, (size_t)len, out, err, errlen);
    free(buf);
    if (rc)
        vita_module_free(out);
    return rc;
}

void vita_module_free(VitaModule *m)
{
    for (uint32_t i = 0; i < m->num_segments; i++)
        free(m->segments[i].data);
    for (uint32_t i = 0; i < m->num_imports; i++) {
        free(m->imports[i].func_nids);
        free(m->imports[i].func_entries);
        free(m->imports[i].var_nids);
        free(m->imports[i].var_entries);
    }
    free(m->segments);
    free(m->imports);
    memset(m, 0, sizeof(*m));
}
