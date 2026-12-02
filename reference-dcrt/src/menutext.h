/* SPDX-License-Identifier: GPL-3.0-or-later
 * Renames the title menu's PlayStation Store entry to "Exit Game" in the
 * game's memory, see menutext.c. File IO reports archive opens and reads.
 */
#ifndef DC_MENUTEXT_H
#define DC_MENUTEXT_H

#include <stdint.h>

void menutext_note_open(int fd, const char *path);
void menutext_note_read(int fd, int64_t offset, uint32_t size);
/* Nonzero for an archive opened through menutext_note_open. */
int menutext_watching(int fd);
void menutext_note_close(int fd);

#endif
