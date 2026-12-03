/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dcrt's first-exit status screen, using fixed glyphs to run without fonts. */
#define _POSIX_C_SOURCE 200809L
#include "video.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int osrt_cache_notice(void)
{
    enum { W = VIDEO_OVERLAY_W, H = VIDEO_OVERLAY_H, SCALE = 5, STEP = 6 * SCALE };
    static const char message[] = "BUILDING TEXTURE CACHE...";
    /* Seven rows per glyph, with five pixels per row. */
    static const uint8_t glyphs[128][7] = {
        ['A'] = {14, 17, 17, 31, 17, 17, 17},
        ['B'] = {30, 17, 17, 30, 17, 17, 30},
        ['C'] = {14, 17, 16, 16, 16, 17, 14},
        ['D'] = {30, 17, 17, 17, 17, 17, 30},
        ['E'] = {31, 16, 16, 30, 16, 16, 31},
        ['G'] = {14, 17, 16, 23, 17, 17, 15},
        ['H'] = {17, 17, 17, 31, 17, 17, 17},
        ['I'] = {14, 4, 4, 4, 4, 4, 14},
        ['L'] = {16, 16, 16, 16, 16, 16, 31},
        ['N'] = {17, 25, 21, 19, 17, 17, 17},
        ['R'] = {30, 17, 17, 30, 20, 18, 17},
        ['T'] = {31, 4, 4, 4, 4, 4, 4},
        ['U'] = {17, 17, 17, 17, 17, 17, 14},
        ['X'] = {17, 17, 10, 4, 10, 17, 17},
        ['.'] = {0, 0, 0, 0, 0, 0, 4},
    };
    if (video_init() != 0) {
        fputs("[osrt] ETC2 cache notice unavailable\n", stderr);
        return 1;
    }
    uint32_t *image = calloc((size_t)W * H, sizeof(*image));
    if (!image)
        return 1;
    const int x = (W - ((sizeof(message) - 1) * STEP - SCALE)) / 2;
    const int y = (H - 7 * SCALE) / 2;
    for (size_t i = 0; message[i]; ++i) {
        const uint8_t *glyph = glyphs[(unsigned char)message[i]];
        for (int row = 0; row < 7 * SCALE; ++row) {
            uint32_t *line = image + (y + row) * W + x + i * STEP;
            for (int col = 0; col < 5 * SCALE; ++col)
                if (glyph[row / SCALE] & (16 >> (col / SCALE)))
                    line[col] = UINT32_MAX;
        }
    }
    video_present_status(image, W, H);
    free(image);
    fputs("[osrt] ETC2 cache notice presented\n", stderr);
    /* Periodic swaps keep the notice on screen after the initial KMS flip. */
    const struct timespec interval = { .tv_nsec = 100000000 };
    for (;;) {
        nanosleep(&interval, NULL);
        video_refresh_if_idle(0);
    }
}
