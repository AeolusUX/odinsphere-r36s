/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_HLE_H
#define OSRT_HLE_H

#include "osrt/loader.h"

#define OSRT_SCE_ULT_NID 0x220668A5u

/* Resolves the initial host-compatible SceLibc and SceLibKernel subset by
 * NID. Unknown imports remain unavailable. */
int osrt_hle_resolve_core(uint32_t library_nid, uint32_t import_nid,
                          int is_variable, uintptr_t *address,
                          void *userdata);

/* The diagnostic sets this on the thread that enters the guest. */
void osrt_hle_set_process_param(const void *parameter);
const void *osrt_hle_get_process_param(void);
int osrt_thread_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address);
int osrt_thread_has_workers(void);
int osrt_thread_id(void);
int osrt_io_mount_app(const char *executable_path);
int osrt_io_save_info(uint32_t *size_kb, uint16_t date[6]);
int osrt_io_save_startup_file(const char *path, const void *data, uint32_t size,
                              int64_t offset, int truncate);
void osrt_io_reset(void);
int osrt_io_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address);
int osrt_ngs_resolve(uint32_t nid, uintptr_t *address);
int32_t osrt_display_set_frame(const void *params, uint32_t sync);
int osrt_ult_resolve(uint32_t nid, uintptr_t *address);
int osrt_ult_has_threads(void);
int osrt_gxm_resolve(uint32_t nid, uintptr_t *address);
int osrt_net_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address);
int osrt_hle_find_memblock(const void *address, uint32_t size);

#endif
