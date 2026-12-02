/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DC_NID_DB_H
#define DC_NID_DB_H

#include <stdint.h>

typedef struct {
    uint32_t nid;
    const char *library;
    const char *name;
} NidEntry;

extern const NidEntry nid_db[];   /* sorted by nid, then library */
extern const unsigned nid_db_count;

/* Name for a NID imported from `library`. Falls back to a match in any
 * library, then to NULL. */
const char *nid_lookup(const char *library, uint32_t nid);

/* NID of `name` in `library`; returns 0 and sets *found=0 if unknown. */
uint32_t nid_find(const char *library, const char *name, int *found);

#endif
