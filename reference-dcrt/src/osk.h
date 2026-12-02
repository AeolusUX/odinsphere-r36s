/* SPDX-License-Identifier: GPL-3.0-or-later
 * dcrt's own on-screen keyboard, standing in for the Vita's system text
 * input dialog (sceImeDialog). It is drawn over the game's picture and
 * takes the controller while open: D-pad or left stick moves, Cross types,
 * Circle deletes, Triangle adds a space, Square switches case, Start
 * finishes and Select cancels. A key on the bottom row switches between
 * Latin, Hangul, Pinyin and Zhuyin (ime.c), the last three only when a
 * font has their characters; L and R turn the Chinese candidate pages.
 */
#ifndef DC_OSK_H
#define DC_OSK_H

#include <stdint.h>

/* Opens the keyboard with a title and a starting text (UTF-16, either may
 * be NULL) and room for max characters. 0 when it opened; -1 when there is
 * no screen to draw it on. */
int osk_open(const uint16_t *title, const uint16_t *text, uint32_t max);
/* 0 while open, 1 when finished with Start, 2 when cancelled. */
int osk_state(void);
/* Copies the text (NUL-terminated, at most max characters). */
void osk_text(uint16_t *out, uint32_t max);
void osk_close(void);

/* Text for overlays, from hle_pvf.c: draws text at baseline y into an RGBA
 * buffer (or only measures when rgba is NULL). Returns the width. */
int pvf_ui_text(uint8_t *rgba, int w, int h, int x, int y, int px,
                const uint16_t *text, int n, uint32_t rgb);
/* 1 when the overlay font (or a fallback font) has the character. */
int pvf_ui_has(uint16_t c);

#endif
