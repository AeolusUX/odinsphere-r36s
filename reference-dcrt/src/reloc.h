/* SPDX-License-Identifier: GPL-3.0-or-later
 * Vita relocation entries used by variable imports.
 */
#ifndef DC_RELOC_H
#define DC_RELOC_H

#include <stdint.h>

#include "vita_elf.h"

/* Applies the reference table of one variable import: every place in the
 * loaded module that uses the variable is patched to point at symval.
 * table is the import's var entry (header word first). Segments must still
 * be writable. Returns the number of places patched, or -1 on a malformed
 * table (message in err). */
int vita_reloc_var_import(const VitaModule *m, uint32_t table, uint32_t symval,
                          char *err, unsigned errlen);

#endif
