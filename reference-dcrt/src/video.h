/* SPDX-License-Identifier: GPL-3.0-or-later
 * Window, presentation and controller input through SDL2 and OpenGL ES
 * (3.1 for the GXM renderer, 2.0 as a fallback that only shows frames).
 * SDL2 and the GL library are loaded at run time with dlopen, so the
 * runtime starts (headless) on systems without them, such as the test
 * runner. DCRT_HEADLESS=1 forces headless mode.
 */
#ifndef DC_VIDEO_H
#define DC_VIDEO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opens the window on first use. Returns 0 when video is available. */
int video_init(void);
int video_active(void);
/* The window's drawable size (0x0 before video_init). */
void video_window_size(int *w, int *h);

/* 1 when the GL context is OpenGL ES 3.1, which the GXM renderer needs. */
int video_gles3(void);
/* GL entry point lookup (SDL_GL_GetProcAddress); NULL without video. */
void *video_gl_proc(const char *name);
/* Makes the GL context current on the calling thread, waiting while
 * another thread holds it. Nests; 0 on success. Pair with release. */
int video_gl_acquire(void);
void video_gl_release(void);
/* Shows a GL texture holding a picture with row 0 at the top. */
void video_present_texture(unsigned tex, uint32_t width, uint32_t height);

/* Shows a Vita framebuffer: base points at width x height pixels with
 * pitch pixels per row. Only A8B8G8R8 (format 0) is handled. */
void video_present(const void *base, uint32_t pitch, uint32_t width,
                   uint32_t height, uint32_t format);
/* Presents a status screen in a process that does not handle game input. */
void video_present_status(const void *rgba, uint32_t width, uint32_t height);

/* Vita controller state: SCE_CTRL_* button bits and sticks (0..255,
 * 128 centred). Pumps window events when video is active. */
typedef struct {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;
} VideoPad;
void video_read_pad(VideoPad *pad);

/* Overlays drawn by dcrt itself (the on-screen keyboard). The input hook
 * sees each controller reading first and returns nonzero to keep it from
 * the game. The overlay hook returns a VIDEO_OVERLAY_W x VIDEO_OVERLAY_H
 * RGBA picture to lay over the frame, or NULL, and sets *dirty when the
 * picture changed. Both run with video's lock held. */
#define VIDEO_OVERLAY_W 960
#define VIDEO_OVERLAY_H 544
typedef int (*VideoInputHook)(uint32_t buttons, uint8_t lx, uint8_t ly);
typedef const uint8_t *(*VideoOverlayHook)(int *dirty);
void video_set_hooks(VideoInputHook input, VideoOverlayHook overlay);
/* Shows the last picture again (with overlays) if nothing was presented for
 * ms milliseconds; otherwise only reads the controller. */
void video_refresh_if_idle(unsigned ms);
/* Shows a one-line message (ASCII) at the bottom of the screen for 3 s. */
void video_toast(const char *msg);

#ifdef __cplusplus
}
#endif

#endif
