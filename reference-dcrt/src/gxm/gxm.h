/* SPDX-License-Identifier: GPL-3.0-or-later
 * GXM (the Vita GPU API) on OpenGL ES 3.1. The game's calls are recorded
 * into context state and each sceGxmDraw is issued to GL right away; every
 * colour surface the game renders to becomes a GL framebuffer, which is
 * shown directly when the game flips to it.
 */
#ifndef DC_GXM_H
#define DC_GXM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shows the colour surface at base if the renderer drew it. Returns 1 when
 * shown, 0 when the caller should show the memory instead. */
int gxm_present_surface(const void *base, uint32_t width, uint32_t height);

/* Copies the GL picture of the surface at base back to guest memory (for
 * tests and DCRT_GXM_READBACK). Returns 1 when done. */
int gxm_read_surface(const void *base);

#ifdef __cplusplus
}
#endif

#endif
