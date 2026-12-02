/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "nid_db.h"

#include <string.h>

const char *nid_lookup(const char *library, uint32_t nid)
{
    unsigned lo = 0, hi = nid_db_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (nid_db[mid].nid < nid)
            lo = mid + 1;
        else
            hi = mid;
    }
    const char *any = NULL;
    for (unsigned i = lo; i < nid_db_count && nid_db[i].nid == nid; i++) {
        if (library && strcmp(nid_db[i].library, library) == 0)
            return nid_db[i].name;
        if (!any)
            any = nid_db[i].name;
    }
    return any;
}

uint32_t nid_find(const char *library, const char *name, int *found)
{
    for (unsigned i = 0; i < nid_db_count; i++)
        if (strcmp(nid_db[i].name, name) == 0 &&
            strcmp(nid_db[i].library, library) == 0) {
            *found = 1;
            return nid_db[i].nid;
        }
    *found = 0;
    return 0;
}
