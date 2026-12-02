/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_DCRT_GXM_H
#define OSRT_DCRT_GXM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int osrt_dcrt_gxm_selected(void);
int osrt_dcrt_gxm_resolve(uint32_t nid, uintptr_t *address);
int osrt_dcrt_audio_selected(void);
int osrt_dcrt_audio_resolve(uint32_t library_nid, uint32_t nid, uintptr_t *address);
int32_t osrt_dcrt_set_frame(const void *params, uint32_t sync);
#ifdef __cplusplus
}
#endif

#endif
