/* SPDX-License-Identifier: GPL-3.0-or-later
 * Input methods for the on-screen keyboard (osk.c): Korean Hangul
 * composition and Chinese Zhuyin / Pinyin candidate lookup.
 */
#ifndef DC_IME_H
#define DC_IME_H

#include <stdint.h>

/* Hangul: turns a run of typed jamo (Hangul Compatibility Jamo, U+3131 to
 * U+3163, as on a 2-set Korean keyboard) into text, joining them into
 * syllables the usual way: a final consonant moves to the next syllable
 * when a vowel follows, and double vowels and final consonants combine.
 * Writes at most max characters to out and returns how many. */
int ime_hangul_compose(const uint16_t *keys, int n, uint16_t *out, int max);
/* 1 for a jamo that ime_hangul_compose takes. */
int ime_is_jamo(uint16_t c);

/* Zhuyin symbols (U+3105 to U+3129) and tone marks. */
int ime_is_zhuyin(uint16_t c);
int ime_zhuyin_tone(uint16_t c); /* 2-5 for a tone mark, else 0 */
/* Slot of a Zhuyin symbol: 0 initial, 1 medial, 2 final, -1 none. */
int ime_zhuyin_slot(uint16_t c);

/* Characters for a syllable, most common first. Zhuyin: zy holds the
 * initial, medial and final (0 for none). Pinyin: lowercase letters
 * without the tone, v for u-umlaut. tone 1-5 keeps only characters read
 * with that tone, 0 takes all. Returns the number written to out. */
int ime_lookup_zhuyin(const uint16_t zy[3], int tone, uint16_t *out, int max);
int ime_lookup_pinyin(const char *py, int tone, uint16_t *out, int max);

#endif
