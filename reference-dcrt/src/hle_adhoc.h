/* SPDX-License-Identifier: GPL-3.0-or-later
 * Local wireless play over Wi-Fi (hle_adhoc.c). */
#ifndef DC_HLE_ADHOC_H
#define DC_HLE_ADHOC_H

#include <stdint.h>

int adhoc_enabled(void);
/* The network check dialog's param: returns 1 for an ad hoc check (and
 * connects), 0 for any other mode. */
int adhoc_netcheck_init(const void *param);
/* Whether the last ad hoc check connected. */
int adhoc_netcheck_ok(void);
/* The Linux fd behind a game socket id, or -1; *vport gets its bound vport. */
int adhoc_socket_fd(int id, uint16_t *vport);

#endif
