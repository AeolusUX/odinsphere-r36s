/* SPDX-License-Identifier: GPL-3.0-or-later
 * Local save management: automatic and manual backups, safe (atomic) save
 * writes, an integrity manifest, and import/restore from a folder. Saves stay
 * in the game's own format; backups are plain copies of the save folder.
 *
 * Folders, next to the save folder (DCRT_SAVE, e.g. ports/dragonscrown/save):
 *   save-backups/auto-YYYYMMDD-HHMMSS/    before the game saves (last 10 kept)
 *   save-backups/manual-YYYYMMDD-HHMMSS/  Select + L1 + R1 held for a second
 *   save-backups/before-overwrite-.../    before a save slot is overwritten
 *   save-backups/before-import-.../       before an import replaces the save
 *   save-import/                          put a save, a backup folder or a
 *                                         decrypted PS Vita save (folder or
 *                                         zip) here, then choose Import Save
 *                                         on the title menu
 * DCRT_SAVE_BACKUPS=0 turns the backups off.
 */
#ifndef DC_SAVEMGR_H
#define DC_SAVEMGR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* At startup, before the game runs: checks the save against its manifest
 * and logs the result (save-import/ is only imported from the menu). */
void savemgr_init(void);

/* Before the game changes its save. overwrite_slot >= 0 when an existing
 * slot gets a new slot parameter (the game overwriting a save slot). */
void savemgr_before_save(int overwrite_slot);
/* After a save call finished: rewrites the manifest. */
void savemgr_after_save(void);

/* Writes size bytes at offset into path (truncating first when truncate is
 * set) through a temporary file, fsync and rename, so a crash or power loss
 * leaves the old or the new file, never a half-written one. 0 on success,
 * else an errno value. */
int savemgr_write_file(const char *path, const void *buf, size_t size, int64_t offset, int truncate);

/* Takes a backup now; kind names it ("manual", ...). Returns 0 on success.
 * The name of the folder made goes to name (may be NULL). */
int savemgr_backup(const char *kind, char *name, size_t len);

/* Title menu "Import Save": imports save-import/ now (the
 * current save is backed up first). 1 imported, 0 save-import is empty,
 * -1 not imported; why gets a short reason. The game should be restarted
 * afterwards, since it may hold the old save in memory. */
int savemgr_import_now(char *why, size_t len);

#ifdef __cplusplus
}
#endif

#endif
