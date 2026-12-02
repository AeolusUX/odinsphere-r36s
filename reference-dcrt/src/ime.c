/* SPDX-License-Identifier: GPL-3.0-or-later
 * Input methods for the on-screen keyboard: see ime.h.
 */
#include "ime.h"

#include <string.h>

#include "ime_table.h"

/* ---- Hangul ------------------------------------------------------------- */

/* Compatibility jamo U+3131..U+314E (consonants) as initial and final
 * indexes (-1 when the consonant can't be one). */
static const signed char k_cho[30] = {
    0, 1, -1, 2, -1, -1, 3, 4, 5, -1, -1, -1, -1, -1, -1, -1, 6, 7, 8, -1, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
};
static const signed char k_jong[30] = {
    1, 2, 3, 4, 5, 6, 7, -1, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, -1, 18, 19, 20, 21, 22, -1, 23, 24, 25, 26, 27,
};

#define J(c) (0x3131 + (c))
/* Two finals that make one: first, second, result (compat jamo offsets). */
static const uint8_t k_dfinal[][3] = {
    {0x00, 0x14, 0x02}, /* ㄱㅅ ㄳ */
    {0x03, 0x17, 0x04}, /* ㄴㅈ ㄵ */
    {0x03, 0x1d, 0x05}, /* ㄴㅎ ㄶ */
    {0x08, 0x00, 0x09}, /* ㄹㄱ ㄺ */
    {0x08, 0x10, 0x0a}, /* ㄹㅁ ㄻ */
    {0x08, 0x11, 0x0b}, /* ㄹㅂ ㄼ */
    {0x08, 0x14, 0x0c}, /* ㄹㅅ ㄽ */
    {0x08, 0x1b, 0x0d}, /* ㄹㅌ ㄾ */
    {0x08, 0x1c, 0x0e}, /* ㄹㅍ ㄿ */
    {0x08, 0x1d, 0x0f}, /* ㄹㅎ ㅀ */
    {0x11, 0x14, 0x13}, /* ㅂㅅ ㅄ */
};
/* Two vowels that make one (jungseong indexes). */
static const uint8_t k_dvowel[][3] = {
    {8, 0, 9},   /* ㅗㅏ ㅘ */
    {8, 1, 10},  /* ㅗㅐ ㅙ */
    {8, 20, 11}, /* ㅗㅣ ㅚ */
    {13, 4, 14}, /* ㅜㅓ ㅝ */
    {13, 5, 15}, /* ㅜㅔ ㅞ */
    {13, 20, 16}, /* ㅜㅣ ㅟ */
    {18, 20, 19}, /* ㅡㅣ ㅢ */
};

int ime_is_jamo(uint16_t c)
{
    return c >= 0x3131 && c <= 0x3163;
}

static int is_vowel(uint16_t c)
{
    return c >= 0x314f && c <= 0x3163;
}

typedef struct {
    int l, v, t; /* compat jamo offset of the initial and final (-1 none), vowel index (-1 none) */
} Syl;

static int emit(const Syl *s, uint16_t *out, int n, int max)
{
    if (n >= max)
        return n;
    if (s->l >= 0 && s->v >= 0) {
        const int t = s->t >= 0 ? k_jong[s->t] : 0;
        out[n++] = (uint16_t)(0xac00 + (k_cho[s->l] * 21 + s->v) * 28 + t);
    } else if (s->l >= 0) {
        out[n++] = (uint16_t)J(s->l);
    } else if (s->v >= 0) {
        out[n++] = (uint16_t)(0x314f + s->v);
    }
    return n;
}

int ime_hangul_compose(const uint16_t *keys, int nkeys, uint16_t *out, int max)
{
    Syl s = {-1, -1, -1};
    int n = 0;
    for (int i = 0; i < nkeys; i++) {
        const uint16_t k = keys[i];
        if (!ime_is_jamo(k))
            continue;
        if (!is_vowel(k)) {
            const int c = k - 0x3131;
            if (s.l >= 0 && s.v >= 0) {
                if (s.t < 0 && k_jong[c] >= 0) {
                    s.t = c;
                    continue;
                }
                if (s.t >= 0) {
                    int d = -1;
                    for (unsigned j = 0; j < sizeof(k_dfinal) / 3; j++)
                        if (k_dfinal[j][0] == s.t && k_dfinal[j][1] == c)
                            d = k_dfinal[j][2];
                    if (d >= 0) {
                        s.t = d;
                        continue;
                    }
                }
            }
            n = emit(&s, out, n, max);
            s = (Syl){k_cho[c] >= 0 ? c : -1, -1, -1};
            if (s.l < 0) { /* a consonant that only exists as a final */
                Syl lone = {c, -1, -1};
                n = emit(&lone, out, n, max);
            }
            continue;
        }
        const int v = k - 0x314f;
        if (s.v >= 0 && s.t < 0) {
            int d = -1;
            for (unsigned j = 0; j < sizeof(k_dvowel) / 3; j++)
                if (k_dvowel[j][0] == s.v && k_dvowel[j][1] == v)
                    d = k_dvowel[j][2];
            if (d >= 0) {
                s.v = d;
                continue;
            }
        }
        if (s.l >= 0 && s.v < 0) {
            s.v = v;
            continue;
        }
        if (s.l >= 0 && s.v >= 0 && s.t >= 0) {
            /* The final starts the next syllable (the second half of a
             * double final). */
            int keep = -1, move = s.t;
            for (unsigned j = 0; j < sizeof(k_dfinal) / 3; j++)
                if (k_dfinal[j][2] == s.t) {
                    keep = k_dfinal[j][0];
                    move = k_dfinal[j][1];
                }
            s.t = keep;
            n = emit(&s, out, n, max);
            s = (Syl){move, v, -1};
            continue;
        }
        n = emit(&s, out, n, max);
        s = (Syl){-1, v, -1};
    }
    return emit(&s, out, n, max);
}

/* ---- Zhuyin and Pinyin -------------------------------------------------- */

int ime_is_zhuyin(uint16_t c)
{
    return (c >= 0x3105 && c <= 0x3129) || ime_zhuyin_tone(c);
}

int ime_zhuyin_tone(uint16_t c)
{
    switch (c) {
    case 0x02ca: return 2; /* ˊ */
    case 0x02c7: return 3; /* ˇ */
    case 0x02cb: return 4; /* ˋ */
    case 0x02d9: return 5; /* ˙ */
    }
    return 0;
}

int ime_zhuyin_slot(uint16_t c)
{
    if (c >= 0x3105 && c <= 0x3119)
        return 0; /* ㄅ..ㄙ */
    if (c >= 0x3127 && c <= 0x3129)
        return 1; /* ㄧㄨㄩ */
    if (c >= 0x311a && c <= 0x3126)
        return 2; /* ㄚ..ㄦ */
    return -1;
}

static int copy(const ImeSyllable *s, int tone, uint16_t *out, int max)
{
    int n = 0;
    for (unsigned i = s->first; i < (unsigned)s->first + s->count && n < max; i++) {
        if (tone && k_ime_tones[i] != tone)
            continue;
        int dup = 0; /* the same character with another tone */
        for (int k = 0; k < n && !dup; k++)
            dup = out[k] == k_ime_chars[i];
        if (!dup)
            out[n++] = k_ime_chars[i];
    }
    return n;
}

int ime_lookup_zhuyin(const uint16_t zy[3], int tone, uint16_t *out, int max)
{
    for (unsigned i = 0; i < sizeof(k_ime_syllables) / sizeof(k_ime_syllables[0]); i++)
        if (!memcmp(k_ime_syllables[i].zy, zy, sizeof(k_ime_syllables[i].zy)))
            return copy(&k_ime_syllables[i], tone, out, max);
    return 0;
}

int ime_lookup_pinyin(const char *py, int tone, uint16_t *out, int max)
{
    char want[8];
    size_t n = strlen(py);
    if (n == 0 || n > 6)
        return 0;
    memcpy(want, py, n + 1);
    /* "lue" and "nue" are also written for lve and nve. */
    if ((want[0] == 'l' || want[0] == 'n') && want[1] == 'u' && want[2] == 'e' && !want[3])
        want[1] = 'v';
    for (unsigned i = 0; i < sizeof(k_ime_syllables) / sizeof(k_ime_syllables[0]); i++)
        if (!strcmp(k_ime_syllables[i].py, want))
            return copy(&k_ime_syllables[i], tone, out, max);
    return 0;
}
