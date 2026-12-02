/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native implementations of Vita system calls, registered by name. Names
 * are resolved to NIDs through the vita-headers database at startup, so a
 * typo shows up as a warning instead of a silent miss.
 */
#ifndef DC_HLE_H
#define DC_HLE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *library;
    const char *name;
    void (*fn)(void);
} HleNamed;

#define HLE(lib, func) {lib, #func, (void (*)(void))hle_##func}
#define HLE_AS(lib, name, impl) {lib, name, (void (*)(void))(impl)}

extern const HleNamed hle_kernel_table[];
extern const unsigned hle_kernel_count;
extern const HleNamed hle_libc_table[];
extern const unsigned hle_libc_count;
extern const HleNamed hle_io_table[];
extern const unsigned hle_io_count;
extern const HleNamed hle_misc_table[];
extern const unsigned hle_misc_count;
extern const HleNamed hle_ngs_table[];
extern const unsigned hle_ngs_count;
extern const HleNamed hle_ult_table[];
extern const unsigned hle_ult_count;
extern const HleNamed hle_audio_table[];
extern const unsigned hle_audio_count;
extern const HleNamed hle_pvf_table[];
extern const unsigned hle_pvf_count;
extern const HleNamed hle_gxm_table[];
extern const unsigned hle_gxm_count;
extern const HleNamed hle_net_table[];
extern const unsigned hle_net_count;
extern const HleNamed hle_adhoc_table[];
extern const unsigned hle_adhoc_count;

void hle_register_all(void);

/* Vita kernel object ids. */
typedef int32_t SceUID;

#define SCE_OK 0
#define SCE_KERNEL_ERROR_UNKNOWN_UID 0x80028001
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT 0x80028005
#define SCE_KERNEL_ERROR_EVENT_COND 0x80028202
#define SCE_KERNEL_ERROR_NO_MEMORY 0x80020004
/* File errors are 0x80010000 | errno. */
#define SCE_ERRNO(e) ((int)(0x80010000u | (unsigned)(e)))

/* Host directory that stands in for app0: (the game folder). */
const char *hle_app0_dir(void);
int hle_map_path(const char *vita, char *host, size_t len);
/* Host directory for savedata0: and ux0:data. */
const char *hle_save_dir(void);
/* Snapshot of the game's memory blocks (hle_kernel.c). */
unsigned hle_memblocks(void **base, uint32_t *size, unsigned max);

#endif
