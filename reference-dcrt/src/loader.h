/* SPDX-License-Identifier: GPL-3.0-or-later
 * Maps a parsed Vita module into this 32-bit ARM process and binds its
 * imports. armhf only.
 */
#ifndef DC_LOADER_H
#define DC_LOADER_H

#include <stdint.h>

#include "vita_elf.h"

/* A native implementation of a Vita import. The Vita ABI is AAPCS with
 * hard-float VFP, the same as armhf Linux, so a plain C function with the
 * documented Vita prototype can be bound directly. */
typedef void (*HleFunc)(void);

typedef struct {
    const char *library;
    uint32_t nid;
    HleFunc fn;
} HleBinding;

/* Registers implementations; later registrations override earlier ones.
 * Variable imports use the same table: fn is then the variable's address. */
void hle_register(const HleBinding *table, unsigned count);

typedef struct {
    uint32_t base;        /* lowest mapped address */
    uint32_t size;        /* bytes reserved from base */
    unsigned bound;       /* imports bound to a native implementation */
    unsigned stubbed;     /* imports routed to the logging stub */
    unsigned vars_bound;  /* variable imports pointed at our storage */
    unsigned vars_missing; /* variable imports with no implementation */
} LoadedModule;

/* Maps segments at their Vita addresses (ET_SCE_EXEC only for now), then
 * rewrites every import stub. Returns 0 on success. */
int loader_map(const VitaModule *m, LoadedModule *out, char *err,
               unsigned errlen);

/* Returns addr with bit 0 set when the code there is Thumb. */
uint32_t loader_entry_address(uint32_t addr, const char **mode);

/* Calls module_start(args, argp) on the current thread. */
int loader_call_start(const VitaModule *m, uint32_t args, void *argp);

/* Import calls that hit no implementation are logged here. The default
 * returns 0 so execution continues; set DCRT_STRICT=1 to abort instead. */
uint32_t dc_import_dispatch(uint32_t index, uint32_t *regs);

#endif
