/* SPDX-License-Identifier: GPL-3.0-or-later
 * Redirects one function of the game's own code to a native function.
 */
#ifndef DC_GUEST_PATCH_H
#define DC_GUEST_PATCH_H

#include <stdint.h>

/* Replaces the start of the Thumb function at addr (4-byte aligned) with
 * `ldr.w pc, [pc, #0]` and the native address, so calls to it run fn (an
 * ARM function with the same arguments) instead. Patches only when the 8
 * bytes there equal `expect` (the known build of the game). 0 when done. */
int guest_hook_thumb(uint32_t addr, const uint8_t expect[8], void *fn);

/* Installs the game patches that are switched on (DCRT_STORE_ROW) in the
 * module mapped at base (size bytes). */
void guest_patch_install(uint32_t base, uint32_t size);
/* Called at the game's network check: quits when it follows YES on the
 * title menu's Exit Game entry. */
void guest_store_row_netcheck(void);
/* Nonzero when the Download Save Data row acts as Import Save (so
 * menutext.c renames it). */
int guest_save_rows_active(void);

#endif
