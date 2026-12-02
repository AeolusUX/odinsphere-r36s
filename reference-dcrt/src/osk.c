/* SPDX-License-Identifier: GPL-3.0-or-later
 * On-screen keyboard: see osk.h. The panel is drawn into a 960x544 RGBA
 * picture (the Vita's screen size, so it scales with the game's) that
 * video.c lays over each frame while the keyboard is open.
 */
#include "osk.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ime.h"
#include "video.h"

int hle_system_language(void) __attribute__((weak));

#define OW 960
#define OH 544
#define COLS 10
#define ROWS 5 /* 4 rows of characters, then the action row */
#define MAXLEN 512

#define B_SELECT 0x0001
#define B_L 0x0100
#define B_R 0x0200
#define B_START 0x0008
#define B_UP 0x0010
#define B_RIGHT 0x0020
#define B_DOWN 0x0040
#define B_LEFT 0x0080
#define B_TRIANGLE 0x1000
#define B_CIRCLE 0x2000
#define B_CROSS 0x4000
#define B_SQUARE 0x8000

/* Layouts (UTF-8, 10 keys a row), plain and shifted. Latin and Pinyin
 * share one; Hangul is the Korean 2-set layout, Zhuyin the Taiwanese
 * standard one (tones ˊˇˋ˙ on the top row; Shift has ㄦ and punctuation). */
enum { MODE_LATIN, MODE_HANGUL, MODE_PINYIN, MODE_ZHUYIN, NMODES };
static const char *const k_layout[NMODES][2][4] = {
    {{"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.?"},
     {"!\"#&()-+=/", "QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM;_!"}},
    {{"1234567890", "ㅂㅈㄷㄱㅅㅛㅕㅑㅐㅔ", "ㅁㄴㅇㄹㅎㅗㅓㅏㅣ'", "ㅋㅌㅊㅍㅠㅜㅡ,.?"},
     {"!\"#&()-+=/", "ㅃㅉㄸㄲㅆㅛㅕㅑㅒㅖ", "ㅁㄴㅇㄹㅎㅗㅓㅏㅣ:", "ㅋㅌㅊㅍㅠㅜㅡ;_!"}},
    {{"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.?"},
     {"，。？！、：；「」…", "QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM;_!"}},
    {{"ㄅㄉˇˋㄓˊ˙ㄚㄞㄢ", "ㄆㄊㄍㄐㄔㄗㄧㄛㄟㄣ", "ㄇㄋㄎㄑㄕㄘㄨㄜㄠㄤ", "ㄈㄌㄏㄒㄖㄙㄩㄝㄡㄥ"},
     {"1234567890", "ㄦ，。？！、：；「」", "!\"#&()-+=/", "…～.,?'_@*%"}},
};
static const char *const k_mode_label[NMODES] = {"ABC", "한글", "拼音", "注音"};
static uint16_t g_keys[NMODES][2][4][COLS];
static int g_have_mode[NMODES];
/* Action row: Shift, language, Space, Delete, Done, 2 columns each. */
enum { ACT_SHIFT, ACT_MODE, ACT_SPACE, ACT_DEL, ACT_DONE, NACT };
static const int k_act_start[NACT] = {0, 2, 4, 6, 8};
static const int k_act_span[NACT] = {2, 2, 2, 2, 2};
static const char *const k_act_label[NACT] = {"Shift", "", "Space", "Delete", "Done"};
#define NCAND 10 /* candidates a page */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_open, g_state, g_shift, g_cx, g_cy, g_dirty;
static uint16_t g_title[128], g_text[MAXLEN + 1];
static uint32_t g_len, g_max;
static uint32_t g_prev, g_held_dir;
static uint64_t g_repeat_at;
static int g_select_alone, g_swallow;
static uint8_t *g_pic;
/* Input in progress, not yet part of g_text: Hangul jamo typed since the
 * last syllable break, or a Chinese syllable (Pinyin letters, or Zhuyin
 * initial / medial / final) with its tone (0 = any). */
static int g_mode = -1;
static uint16_t g_run[64];
static int g_nrun;
static char g_py[8];
static uint16_t g_zy[3];
static int g_tone;
static uint16_t g_cand[256];
static int g_ncand, g_page;
static int g_ret_cx, g_ret_cy; /* where the cursor was before it went to the candidates */

static int utf8_next(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    int c = s[0], n = 1;
    if (c >= 0xf0) { c = ((c & 7) << 18) | ((s[1] & 0x3f) << 12) | ((s[2] & 0x3f) << 6) | (s[3] & 0x3f); n = 4; }
    else if (c >= 0xe0) { c = ((c & 15) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f); n = 3; }
    else if (c >= 0xc0) { c = ((c & 31) << 6) | (s[1] & 0x3f); n = 2; }
    *p += n;
    return c;
}

static int utf16(const char *s, uint16_t *out, int max)
{
    int n = 0;
    while (*s && n < max)
        out[n++] = (uint16_t)utf8_next(&s);
    return n;
}

/* Builds the key tables once and checks which layouts the fonts can show. */
static void init_layouts(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    for (int m = 0; m < NMODES; m++)
        for (int sh = 0; sh < 2; sh++)
            for (int r = 0; r < 4; r++)
                utf16(k_layout[m][sh][r], g_keys[m][sh][r], COLS);
    g_have_mode[MODE_LATIN] = 1;
    g_have_mode[MODE_HANGUL] = pvf_ui_has(0x314e) && pvf_ui_has(0xd55c); /* ㅎ 한 */
    g_have_mode[MODE_PINYIN] = pvf_ui_has(0x4e2d) && pvf_ui_has(0x62fc); /* 中 拼 */
    g_have_mode[MODE_ZHUYIN] = g_have_mode[MODE_PINYIN] && pvf_ui_has(0x3105); /* ㄅ */
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

static int act_at(int col)
{
    for (int i = NACT - 1; i >= 0; i--)
        if (col >= k_act_start[i])
            return i;
    return 0;
}

/* ---- composition -------------------------------------------------------- */

static int composing(void)
{
    return g_nrun || g_py[0] || g_zy[0] || g_zy[1] || g_zy[2] || g_tone;
}

static int chinese(void)
{
    return g_mode == MODE_PINYIN || g_mode == MODE_ZHUYIN;
}

/* The input in progress as it is shown. */
static int comp_text(uint16_t *out, int max)
{
    int n = 0;
    if (g_mode == MODE_HANGUL)
        return ime_hangul_compose(g_run, g_nrun, out, max);
    if (g_mode == MODE_PINYIN) {
        for (int i = 0; g_py[i] && n < max; i++)
            out[n++] = g_py[i] == 'v' ? 0xfc : (uint8_t)g_py[i]; /* v shows as ü */
        if (g_tone && n < max)
            out[n++] = (uint16_t)('0' + g_tone);
        return n;
    }
    if (g_mode == MODE_ZHUYIN) {
        static const uint16_t marks[6] = {0, 0, 0x02ca, 0x02c7, 0x02cb, 0x02d9};
        for (int i = 0; i < 3 && n < max; i++)
            if (g_zy[i])
                out[n++] = g_zy[i];
        if (g_tone >= 2 && n < max)
            out[n++] = marks[g_tone];
    }
    return n;
}

static void update_cand(void)
{
    g_ncand = 0;
    g_page = 0;
    if (g_mode == MODE_PINYIN && g_py[0])
        g_ncand = ime_lookup_pinyin(g_py, g_tone, g_cand, 256);
    else if (g_mode == MODE_ZHUYIN && (g_zy[0] || g_zy[1] || g_zy[2]))
        g_ncand = ime_lookup_zhuyin(g_zy, g_tone, g_cand, 256);
    /* Only characters a font can show. */
    int k = 0;
    for (int i = 0; i < g_ncand; i++)
        if (pvf_ui_has(g_cand[i]))
            g_cand[k++] = g_cand[i];
    g_ncand = k;
    if (!g_ncand && g_cy < 0) {
        g_cy = g_ret_cy;
        g_cx = g_ret_cx;
    }
}

static void clear_comp(void)
{
    g_nrun = 0;
    g_py[0] = 0;
    g_zy[0] = g_zy[1] = g_zy[2] = 0;
    g_tone = 0;
    update_cand();
}

static void type_char(uint16_t c)
{
    if (g_len < g_max && g_len < MAXLEN)
        g_text[g_len++] = c;
}

static uint32_t room(void)
{
    const uint32_t max = g_max < MAXLEN ? g_max : MAXLEN;
    return max > g_len ? max - g_len : 0;
}

/* Puts the input in progress into the text: the Hangul syllables, or the
 * first candidate (the letters themselves when there is none). */
static void commit(void)
{
    if (!composing())
        return;
    if (chinese() && g_ncand) {
        type_char(g_cand[0]);
    } else {
        uint16_t t[64];
        int n = comp_text(t, 64);
        for (int i = 0; i < n; i++)
            type_char(t[i]);
    }
    clear_comp();
}

static void pick(int i)
{
    const int k = g_page * NCAND + i;
    if (k >= g_ncand)
        return;
    type_char(g_cand[k]);
    clear_comp();
    g_cy = g_ret_cy;
    g_cx = g_ret_cx;
}

static void delete_one(void)
{
    if (!composing()) {
        if (g_len)
            g_len--;
        return;
    }
    if (g_mode == MODE_HANGUL) {
        g_nrun--;
    } else if (g_tone) {
        g_tone = 0;
    } else if (g_mode == MODE_PINYIN) {
        g_py[strlen(g_py) - 1] = 0;
    } else {
        for (int i = 2; i >= 0; i--)
            if (g_zy[i]) {
                g_zy[i] = 0;
                break;
            }
    }
    update_cand();
}

/* A key of the layout. */
static void key(uint16_t c)
{
    if (g_mode == MODE_HANGUL && ime_is_jamo(c)) {
        if (g_nrun >= 64)
            return;
        g_run[g_nrun++] = c;
        uint16_t t[64];
        if ((uint32_t)ime_hangul_compose(g_run, g_nrun, t, 64) > room())
            g_nrun--; /* no room for another character */
        return;
    }
    if (g_mode == MODE_PINYIN && c >= 'a' && c <= 'z') {
        if (g_tone)
            commit(); /* a new syllable */
        const size_t n = strlen(g_py);
        if (n < 6 && room()) {
            g_py[n] = (char)c;
            g_py[n + 1] = 0;
            update_cand();
        }
        return;
    }
    if (g_mode == MODE_PINYIN && g_py[0] && c >= '1' && c <= '5') {
        g_tone = c - '0';
        update_cand();
        return;
    }
    if (g_mode == MODE_ZHUYIN && ime_is_zhuyin(c)) {
        const int tone = ime_zhuyin_tone(c);
        if (tone) {
            if (g_zy[0] || g_zy[1] || g_zy[2]) {
                g_tone = tone;
                update_cand();
            }
            return;
        }
        const int slot = ime_zhuyin_slot(c);
        if (g_tone)
            commit();
        if (slot >= 0 && room()) {
            g_zy[slot] = c;
            update_cand();
        }
        return;
    }
    commit();
    type_char(c);
}

static void next_mode(void)
{
    commit();
    init_layouts();
    do
        g_mode = (g_mode + 1) % NMODES;
    while (!g_have_mode[g_mode]);
    g_shift = 0;
}

/* ---- drawing ------------------------------------------------------------ */

static void fill(int x, int y, int w, int h, uint32_t rgba)
{
    for (int yy = y; yy < y + h; yy++) {
        if (yy < 0 || yy >= OH)
            continue;
        for (int xx = x; xx < x + w; xx++) {
            if (xx < 0 || xx >= OW)
                continue;
            uint8_t *d = g_pic + 4 * (yy * OW + xx);
            d[0] = rgba & 0xff;
            d[1] = (rgba >> 8) & 0xff;
            d[2] = (rgba >> 16) & 0xff;
            d[3] = rgba >> 24;
        }
    }
}

static void label(int x, int y, int w, int h, const uint16_t *t, int n, int px, uint32_t rgb)
{
    int tw = pvf_ui_text(NULL, OW, OH, 0, 0, px, t, n, rgb);
    pvf_ui_text(g_pic, OW, OH, x + (w - tw) / 2, y + (h + px * 7 / 10) / 2, px, t, n, rgb);
}

#define PX 40
#define CY 126 /* candidate row */
#define CH 48
#define PY 180
#define KW 88
#define KH 54

static void redraw(void)
{
    memset(g_pic, 0, (size_t)OW * OH * 4);
    fill(0, 0, OW, OH, 0x80000000);             /* dim the game */
    fill(PX - 12, 16, OW - 2 * PX + 24, PY + 5 * KH + 44 - 16, 0xFF302018); /* panel, opaque so the game doesn't show through */
    uint16_t t[96];
    if (g_title[0]) {
        int n = 0;
        while (n < 127 && g_title[n])
            n++;
        pvf_ui_text(g_pic, OW, OH, PX, 50, 26, g_title, n, 0xd0e8f0);
    }
    /* Text field with the input in progress underlined, and a caret. */
    uint16_t comp[64];
    const int nc = comp_text(comp, 64);
    fill(PX, 64, OW - 2 * PX, 52, 0xFF101010);
    fill(PX, 114, OW - 2 * PX, 2, 0xFF60b0e0);
    int pen = PX + 10;
    int w = pvf_ui_text(NULL, OW, OH, 0, 0, 28, g_text, (int)g_len, 0xffffff);
    int wc = nc ? pvf_ui_text(NULL, OW, OH, 0, 0, 28, comp, nc, 0xffffff) : 0;
    if (w + wc > OW - 2 * PX - 30)
        pen -= w + wc - (OW - 2 * PX - 30); /* keep the end in view */
    pvf_ui_text(g_pic, OW, OH, pen, 100, 28, g_text, (int)g_len, 0xffffff);
    if (nc) {
        pvf_ui_text(g_pic, OW, OH, pen + w, 100, 28, comp, nc, 0x80d0ff);
        fill(pen + w, 106, wc, 2, 0xFF80d0ff);
    }
    fill(pen + w + wc + 2, 72, 3, 36, 0xFFffffff);
    {
        char cnt[32];
        unsigned v = g_len + (unsigned)(g_mode == MODE_HANGUL ? nc : (composing() ? 1 : 0)), m = g_max;
        int n = 0, k = 0;
        char tmp[16];
        do tmp[k++] = (char)('0' + v % 10); while ((v /= 10));
        while (k) cnt[n++] = tmp[--k];
        cnt[n++] = '/';
        do tmp[k++] = (char)('0' + m % 10); while ((m /= 10));
        while (k) cnt[n++] = tmp[--k];
        cnt[n] = 0;
        n = utf16(cnt, t, 95);
        int cw = pvf_ui_text(NULL, OW, OH, 0, 0, 20, t, n, 0);
        pvf_ui_text(g_pic, OW, OH, OW - PX - cw, 50, 20, t, n, 0xa0a0a0);
    }
    /* Candidates (Pinyin and Zhuyin). */
    if (chinese()) {
        fill(PX, CY, OW - 2 * PX, CH, 0xFF201810);
        for (int i = 0; i < NCAND; i++) {
            const int k = g_page * NCAND + i;
            if (k >= g_ncand)
                break;
            int x = PX + i * KW;
            int sel = g_cy < 0 && g_cx == i;
            if (sel)
                fill(x + 3, CY + 3, KW - 6, CH - 6, 0xFFe0a040);
            label(x, CY, KW, CH, &g_cand[k], 1, 32, sel ? 0x101010 : 0xffffff);
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < COLS; c++) {
            int x = PX + c * KW, y = PY + r * KH;
            int sel = g_cy == r && g_cx == c;
            fill(x + 3, y + 3, KW - 6, KH - 6, sel ? 0xFFe0a040 : 0xFF484038);
            t[0] = g_keys[g_mode][g_shift][r][c];
            label(x, y, KW, KH, t, 1, 30, sel ? 0x101010 : 0xffffff);
        }
    for (int a = 0; a < NACT; a++) {
        int x = PX + k_act_start[a] * KW, y = PY + 4 * KH;
        int sel = g_cy == 4 && act_at(g_cx) == a;
        uint32_t base = a == ACT_DONE ? 0xFF407040 : (a == ACT_SHIFT && g_shift) ? 0xFF706040 : 0xFF383430;
        fill(x + 3, y + 3, k_act_span[a] * KW - 6, KH - 6, sel ? 0xFFe0a040 : base);
        int n = utf16(a == ACT_MODE ? k_mode_label[g_mode] : k_act_label[a], t, 95);
        label(x, y, k_act_span[a] * KW, KH, t, n, 26, sel ? 0x101010 : 0xffffff);
    }
    char help[96] = "A type    B delete    X space    Y shift    Start done    Select cancel";
    if (chinese()) {
        const int pages = g_ncand ? (g_ncand + NCAND - 1) / NCAND : 1;
        snprintf(help, sizeof help, "A type  B delete  X space  Y shift  L/R page %d/%d  Start done  Select cancel",
                 g_page + 1, pages);
    }
    int n = utf16(help, t, 95);
    label(PX, PY + 5 * KH + 4, OW - 2 * PX, 30, t, n, 20, 0xb0b0b0);
    g_dirty = 1;
}

/* ---- input -------------------------------------------------------------- */

static void press(void)
{
    if (g_cy < 0) {
        pick(g_cx);
        return;
    }
    if (g_cy < 4) {
        key(g_keys[g_mode][g_shift][g_cy][g_cx]);
        return;
    }
    switch (act_at(g_cx)) {
    case ACT_SHIFT: g_shift ^= 1; break;
    case ACT_MODE: next_mode(); break;
    case ACT_SPACE:
        if (chinese() && composing())
            commit(); /* the first candidate */
        else {
            commit();
            type_char(' ');
        }
        break;
    case ACT_DEL: delete_one(); break;
    case ACT_DONE: commit(); g_state = 1; break;
    }
}

static void move(uint32_t dir)
{
    if (dir & B_UP) {
        if (g_cy == 0 && g_ncand) {
            g_ret_cx = g_cx;
            g_ret_cy = g_cy;
            g_cy = -1;
            g_cx = 0; /* the most common one */
        } else {
            g_cy = g_cy <= 0 ? 4 : g_cy - 1;
        }
    }
    if (dir & B_DOWN) {
        if (g_cy == 4 && g_ncand) {
            g_ret_cx = 0;
            g_ret_cy = 0;
            g_cy = -1;
            g_cx = 0;
        } else {
            g_cy = g_cy >= 4 ? 0 : g_cy + 1;
        }
    }
    if (dir & (B_LEFT | B_RIGHT)) {
        if (g_cy < 0) {
            int on = g_ncand - g_page * NCAND;
            if (on > NCAND)
                on = NCAND;
            g_cx = (g_cx + ((dir & B_LEFT) ? on - 1 : 1)) % on;
        } else if (g_cy == 4) {
            int a = act_at(g_cx);
            a = (a + ((dir & B_LEFT) ? NACT - 1 : 1)) % NACT;
            g_cx = k_act_start[a];
        } else {
            g_cx = (g_cx + ((dir & B_LEFT) ? COLS - 1 : 1)) % COLS;
        }
    }
}

static void page(int d)
{
    const int pages = (g_ncand + NCAND - 1) / NCAND;
    if (pages < 2)
        return;
    g_page = (g_page + d + pages) % pages;
    if (g_cy < 0 && g_cx >= g_ncand - g_page * NCAND)
        g_cx = 0;
}

static int input_hook(uint32_t b, uint8_t lx, uint8_t ly)
{
    pthread_mutex_lock(&g_lock);
    /* The button that finished the keyboard (Cross on Done, Start) is kept
     * from the game until everything is released; otherwise the game saw
     * Cross still held and picked the message slot again at once. */
    if (g_swallow) {
        if (b) {
            pthread_mutex_unlock(&g_lock);
            return 1;
        }
        g_swallow = 0;
    }
    if (!g_open || g_state) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (lx < 48) b |= B_LEFT;
    if (lx > 208) b |= B_RIGHT;
    if (ly < 48) b |= B_UP;
    if (ly > 208) b |= B_DOWN;
    uint32_t down = b & ~g_prev;
    uint32_t dir = b & (B_UP | B_DOWN | B_LEFT | B_RIGHT);
    uint64_t now = now_ms();
    int changed = 0;
    if (dir != g_held_dir) {
        g_held_dir = dir;
        if (dir) {
            move(dir);
            changed = 1;
        }
        g_repeat_at = now + 300;
    } else if (dir && now >= g_repeat_at) {
        move(dir);
        changed = 1;
        g_repeat_at = now + 90;
    }
    if (down & B_CROSS) { press(); changed = 1; }
    if (down & B_CIRCLE) { delete_one(); changed = 1; }
    if (down & B_TRIANGLE) {
        if (chinese() && composing())
            commit();
        else {
            commit();
            type_char(' ');
        }
        changed = 1;
    }
    if (down & B_SQUARE) { g_shift ^= 1; changed = 1; }
    if (down & B_L) { page(-1); changed = 1; }
    if (down & B_R) { page(1); changed = 1; }
    if (down & B_START) {
        commit();
        g_state = 1;
    }
    /* Select cancels on release, unless Start joined it (that quits). */
    if (down & B_SELECT)
        g_select_alone = 1;
    if (b & B_START)
        g_select_alone = 0;
    if ((g_prev & B_SELECT) && !(b & B_SELECT) && g_select_alone)
        g_state = 2;
    g_prev = b;
    if (g_state)
        g_swallow = 1;
    if (changed && !g_state)
        redraw();
    pthread_mutex_unlock(&g_lock);
    return 1;
}

static const uint8_t *overlay_hook(int *dirty)
{
    pthread_mutex_lock(&g_lock);
    const uint8_t *p = g_open && !g_state ? g_pic : NULL;
    *dirty = g_dirty;
    g_dirty = 0;
    pthread_mutex_unlock(&g_lock);
    return p;
}

/* ---- API ---------------------------------------------------------------- */

int osk_open(const uint16_t *title, const uint16_t *text, uint32_t max)
{
    if (!video_active())
        return -1;
    init_layouts();
    pthread_mutex_lock(&g_lock);
    if (!g_pic)
        g_pic = malloc((size_t)OW * OH * 4);
    g_title[0] = 0;
    if (title) {
        int i = 0;
        for (; i < 127 && title[i]; i++)
            g_title[i] = title[i];
        g_title[i] = 0;
    }
    g_max = max ? max : MAXLEN;
    g_len = 0;
    if (text)
        while (g_len < g_max && g_len < MAXLEN && text[g_len]) {
            g_text[g_len] = text[g_len];
            g_len++;
        }
    /* The first time, start in the system language's layout (DCRT_LANG):
     * Korean -> Hangul, Chinese -> Pinyin; later the last one used. */
    if (g_mode < 0) {
        const int lang = hle_system_language ? hle_system_language() : 1;
        g_mode = lang == 9 ? MODE_HANGUL : (lang == 10 || lang == 11) ? MODE_PINYIN : MODE_LATIN;
    }
    if (!g_have_mode[g_mode])
        g_mode = MODE_LATIN;
    g_open = 1;
    g_state = 0;
    g_shift = 0;
    g_cx = 0;
    g_cy = 1;
    g_ret_cx = 0;
    g_ret_cy = 1;
    clear_comp();
    /* Buttons held when the keyboard opens (the Cross that opened it)
     * don't count until released. */
    g_prev = ~0u;
    g_held_dir = B_UP | B_DOWN | B_LEFT | B_RIGHT;
    g_select_alone = 0;
    redraw();
    pthread_mutex_unlock(&g_lock);
    video_set_hooks(input_hook, overlay_hook);
    return 0;
}

int osk_state(void)
{
    pthread_mutex_lock(&g_lock);
    int s = g_state;
    pthread_mutex_unlock(&g_lock);
    return s;
}

void osk_text(uint16_t *out, uint32_t max)
{
    pthread_mutex_lock(&g_lock);
    uint32_t n = g_len < max ? g_len : max;
    memcpy(out, g_text, n * 2);
    out[n] = 0;
    pthread_mutex_unlock(&g_lock);
}

void osk_close(void)
{
    pthread_mutex_lock(&g_lock);
    g_open = 0;
    pthread_mutex_unlock(&g_lock);
}
