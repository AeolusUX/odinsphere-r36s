/* SPDX-License-Identifier: GPL-3.0-or-later
 * A small .zip reader (stored and deflate entries), for save imports.
 */
#ifndef DC_ZIPREAD_H
#define DC_ZIPREAD_H

/* Extracts every file of the archive at zip into the folder dir (created).
 * Entries with absolute paths or ".." are refused. Returns the number of
 * files written, or -1 when the archive can't be read. */
int zip_extract_all(const char *zip, const char *dir);

#endif
