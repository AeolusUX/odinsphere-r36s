/* SPDX-License-Identifier: GPL-3.0-or-later
 * Variable import relocation. The entry formats and relocation codes follow
 * Vita3K's kernel/src/relocation.cpp (GPL-2.0-or-later, Vita3K team), which
 * in turn follows vita-toolchain's sce-elf.h. Only the two formats that
 * variable imports use are handled here.
 */
#include "reloc.h"

#include <stdio.h>
#include <string.h>

enum {
    R_NONE = 0,
    R_ABS32 = 2,
    R_REL32 = 3,
    R_TARGET1 = 38,
    R_V4BX = 40,
    R_TARGET2 = 41,
    R_PREL31 = 42,
    R_MOVW_ABS_NC = 43,
    R_MOVT_ABS = 44,
    R_THM_MOVW_ABS_NC = 47,
    R_THM_MOVT_ABS = 48,
};

static uint32_t rd(uint32_t a)
{
    uint32_t v;
    memcpy(&v, (const void *)(uintptr_t)a, 4);
    return v;
}

static void wr(uint32_t a, uint32_t v) { memcpy((void *)(uintptr_t)a, &v, 4); }

static void arm_mov_abs(uint32_t p, uint16_t v)
{
    uint32_t insn = rd(p) & ~0x000F0FFFu;
    wr(p, insn | (v & 0xFFFu) | ((uint32_t)(v >> 12) << 16));
}

/* Thumb-2 MOVW/MOVT: halfword 0 holds i (bit 10) and imm4 (bits 0-3);
 * halfword 1 holds imm3 (bits 12-14) and imm8 (bits 0-7). */
static void thumb_mov_abs(uint32_t p, uint16_t v)
{
    uint16_t hw[2];
    memcpy(hw, (const void *)(uintptr_t)p, 4);
    hw[0] = (uint16_t)((hw[0] & ~0x040Fu) | ((v >> 12) & 0xF) | (((v >> 11) & 1) << 10));
    hw[1] = (uint16_t)((hw[1] & ~0x70FFu) | (v & 0xFF) | (((v >> 8) & 7) << 12));
    memcpy((void *)(uintptr_t)p, hw, 4);
}

static int apply(uint32_t code, uint32_t p, uint32_t s, uint32_t a)
{
    switch (code) {
    case R_NONE:
    case R_V4BX:
        return 0;
    case R_ABS32:
    case R_TARGET1:
        wr(p, s + a);
        return 0;
    case R_REL32:
    case R_TARGET2:
        wr(p, s + a - p);
        return 0;
    case R_PREL31:
        wr(p, (s + a - p) & 0x7FFFFFFFu);
        return 0;
    case R_MOVW_ABS_NC:
        arm_mov_abs(p, (uint16_t)(s + a));
        return 0;
    case R_MOVT_ABS:
        arm_mov_abs(p, (uint16_t)((s + a) >> 16));
        return 0;
    case R_THM_MOVW_ABS_NC:
        thumb_mov_abs(p, (uint16_t)(s + a));
        return 0;
    case R_THM_MOVT_ABS:
        thumb_mov_abs(p, (uint16_t)((s + a) >> 16));
        return 0;
    }
    return -1;
}

int vita_reloc_var_import(const VitaModule *m, uint32_t table, uint32_t symval,
                          char *err, unsigned errlen)
{
    uint32_t hdr = rd(table);
    uint32_t size = (hdr >> 4) & 0xFFFFFFu; /* includes the header */
    uint32_t pos = table + 4, end = table + (size > 4 ? size : 4);
    int patched = 0;
    while (pos < end) {
        uint32_t w0 = rd(pos);
        uint32_t fmt = w0 & 0xF, seg = (w0 >> 4) & 0xF, code = (w0 >> 8) & 0xFF;
        uint32_t offset, addend, len;
        if (fmt == 1) { /* 8 bytes: addend in the top 16 bits of word 0 */
            offset = rd(pos + 4);
            addend = w0 >> 16;
            len = 8;
        } else if (fmt == 2) { /* 12 bytes: offset, addend */
            offset = rd(pos + 4);
            addend = rd(pos + 8);
            len = 12;
        } else {
            snprintf(err, errlen, "var reference table %#x: format %u", table, fmt);
            return -1;
        }
        if (seg >= m->num_segments || offset >= m->segments[seg].memsz) {
            snprintf(err, errlen, "var reference table %#x: bad segment %u offset %#x",
                     table, seg, offset);
            return -1;
        }
        uint32_t p = m->segments[seg].vaddr + offset;
        if (apply(code, p, symval, addend)) {
            snprintf(err, errlen, "var reference table %#x: relocation code %u", table, code);
            return -1;
        }
        patched++;
        pos += len;
    }
    return patched;
}
