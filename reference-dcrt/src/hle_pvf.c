/* SPDX-License-Identifier: GPL-3.0-or-later
 * ScePvf, the Vita's font library, on FreeType with an ordinary TrueType or
 * OpenType font in place of the Vita's own fonts (which can't be shipped).
 *
 * The font is the first that loads of: DCRT_FONT, font.ttf or font.otf in
 * the current folder, then a few common system fonts, then a search of the
 * usual font folders. FreeType is opened
 * with dlopen. Without FreeType or a font every call still succeeds and
 * hands out valid handles, with blank glyphs, so the game doesn't crash.
 *
 * Structure layouts follow vita-headers' psp2/pvf.h (MIT).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "hle.h"

#define PVF_ERROR_ARG 0x80460003
#define PVF_ERROR_NOGLYPH 0x8046000F

typedef struct {
    uint32_t width64, height64;
    int32_t ascender64, descender64;
    int32_t hbx64, hby64, vbx64, vby64;
    int32_t hadv64, vadv64;
} IMetrics; /* ScePvfIGlyphMetricsInfo */

typedef struct {
    float width, height, ascender, descender, hbx, hby, vbx, vby, hadv, vadv;
} FMetrics; /* ScePvfFGlyphMetricsInfo */

typedef struct {
    uint32_t bitmap_width, bitmap_height, bitmap_pitch;
    int32_t bitmap_left, bitmap_top;
    IMetrics m;
    uint8_t reserved0[2];
    uint16_t reserved1;
} CharInfo; /* ScePvfCharInfo */

typedef struct {
    float weight;
    uint16_t family, style, substyle, language, region, country;
    uint8_t font_name[64], style_name[64], file_name[64];
    uint32_t extra, expire;
} StyleInfo; /* ScePvfFontStyleInfo */

typedef struct {
    IMetrics imax;
    FMetrics fmax;
    uint32_t num_chars;
    StyleInfo style;
    uint8_t reserved[4];
} FontInfo; /* ScePvfFontInfo */

typedef struct {
    uint32_t format; /* 0: 4 bits per pixel, low nibble first; 2: 8 bits */
    int32_t x64, y64;
    uint16_t width, height;
    uint16_t bytes_per_line;
    uint16_t reserved;
    uint32_t buffer;
} ImageBuffer; /* ScePvfUserImageBufferRec */

_Static_assert(sizeof(CharInfo) == 0x40, "ScePvfCharInfo");
_Static_assert(sizeof(StyleInfo) == 0xD8, "ScePvfFontStyleInfo");
_Static_assert(sizeof(FontInfo) == 0x130, "ScePvfFontInfo");
_Static_assert(sizeof(ImageBuffer) == 0x18, "ScePvfUserImageBufferRec");

typedef struct {
    float hres, vres, em;
} Lib;

typedef struct {
    Lib *lib;
    FT_Face face; /* NULL: blank glyphs */
    FT_Face cur;  /* the face the last glyph was rendered with */
    float hsize, vsize;
} Font;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library g_ft;
static int g_ft_state = -1;
static FT_Error (*p_FT_Init_FreeType)(FT_Library *);
static FT_Error (*p_FT_New_Face)(FT_Library, const char *, FT_Long, FT_Face *);
static FT_Error (*p_FT_Done_Face)(FT_Face);
static FT_Error (*p_FT_Set_Char_Size)(FT_Face, FT_F26Dot6, FT_F26Dot6, FT_UInt, FT_UInt);
static FT_Error (*p_FT_Load_Char)(FT_Face, FT_ULong, FT_Int32);
static FT_UInt (*p_FT_Get_Char_Index)(FT_Face, FT_ULong);

static int ft_ready(void)
{
    if (g_ft_state >= 0)
        return g_ft_state;
    g_ft_state = 0;
    void *h = dlopen("libfreetype.so.6", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "[dcrt] pvf: no FreeType (%s), text will be blank\n", dlerror());
        return 0;
    }
#define SYM(n) *(void **)&p_##n = dlsym(h, #n); if (!p_##n) return 0;
    SYM(FT_Init_FreeType) SYM(FT_New_Face) SYM(FT_Done_Face) SYM(FT_Set_Char_Size) SYM(FT_Load_Char)
    SYM(FT_Get_Char_Index)
#undef SYM
    if (p_FT_Init_FreeType(&g_ft))
        return 0;
    g_ft_state = 1;
    return 1;
}

/* Depth-limited search under dir for a *sans*.ttf that isn't bold, italic,
 * oblique, mono or CJK. */
static int find_sans(const char *dir, int depth, char *out, size_t outlen)
{
    DIR *d = depth > 0 ? opendir(dir) : NULL;
    if (!d)
        return 0;
    struct dirent *e;
    int ok = 0;
    while (!ok && (e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char path[1024];
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path)
            continue;
        const char *n = e->d_name;
        const size_t len = strlen(n);
        if (len > 4 && !strcasecmp(n + len - 4, ".ttf")) {
            if (strcasestr(n, "sans") && !strcasestr(n, "bold") && !strcasestr(n, "italic") &&
                !strcasestr(n, "oblique") && !strcasestr(n, "mono") && !strcasestr(n, "cjk")) {
                snprintf(out, outlen, "%s", path);
                ok = 1;
            }
        } else if (e->d_type == DT_DIR || e->d_type == DT_UNKNOWN) {
            ok = find_sans(path, depth - 1, out, outlen);
        }
    }
    closedir(d);
    return ok;
}

static FT_Face load_face(void)
{
    if (!ft_ready())
        return NULL;
    static const char *const paths[] = {
        "font.ttf",
        "font.otf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/opentype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf", /* LibreELEC, EmuELEC */
        "/usr/share/fonts/TTF/LiberationSans-Regular.ttf",
        "/usr/share/kodi/media/Fonts/arial.ttf",
    };
    const char *env = getenv("DCRT_FONT");
    FT_Face f = NULL;
    if (env && *env && !p_FT_New_Face(g_ft, env, 0, &f)) {
        fprintf(stderr, "[dcrt] pvf: font %s\n", env);
        return f;
    }
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
        if (!p_FT_New_Face(g_ft, paths[i], 0, &f)) {
            fprintf(stderr, "[dcrt] pvf: font %s\n", paths[i]);
            return f;
        }
    /* Systems without those files (EmuELEC): the first regular sans font in
     * the usual font folders. */
    static const char *const dirs[] = {
        "/usr/share/fonts", "/usr/share/kodi/media/Fonts", "/usr/share/emulationstation",
        "/usr/config/emulationstation", "../PortMaster",
    };
    char found[1024];
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        if (find_sans(dirs[i], 5, found, sizeof found) && !p_FT_New_Face(g_ft, found, 0, &f)) {
            fprintf(stderr, "[dcrt] pvf: font %s\n", found);
            return f;
        }
    fprintf(stderr, "[dcrt] pvf: no font found (set DCRT_FONT), text will be blank\n");
    return NULL;
}

/* The game sizes a glyph cell to the character size and puts the baseline
 * at the font's ascender, so the whole ascender-to-descender span has to
 * fit in one em, as it does in the Vita's own fonts. Desktop fonts such as
 * DejaVu span about 1.16 em, which cut off the tails of g, j, p, q and y,
 * so they are scaled down to fit. */
static void size_face(Font *f, FT_Face fc)
{
    float k = 1.f;
    const int span = (int)fc->ascender - (int)fc->descender;
    if (fc->units_per_EM && span > (int)fc->units_per_EM)
        k = (float)fc->units_per_EM / (float)span;
    p_FT_Set_Char_Size(fc, (FT_F26Dot6)lroundf(f->hsize * k * 64), (FT_F26Dot6)lroundf(f->vsize * k * 64),
                       (FT_UInt)lroundf(f->lib->hres), (FT_UInt)lroundf(f->lib->vres));
}

static void set_size(Font *f)
{
    if (f->face)
        size_face(f, f->face);
}

/* Fonts for characters the main font lacks (Chinese, Japanese, Korean in
 * the Asian release): the game's own font files in app0 (PCSH00050 ships
 * AsiaSDNRM-SONY.ttf), then system CJK fonts. Without them a desktop font
 * draws its "missing" box for every such character. */
#define MAX_FALLBACK 6
static FT_Face g_fallback[MAX_FALLBACK];
static int g_nfallback = -1;

/* Characters a system font is taken for when no font so far has them:
 * Chinese, the rarer 拼 and 鬱, Zhuyin, Korean. */
static const uint16_t k_probe[] = {0x4e2d, 0x62fc, 0x9b31, 0x3105, 0xd55c, 0x314e};

static int covered(uint16_t c)
{
    for (int k = 0; k < g_nfallback; k++)
        if (p_FT_Get_Char_Index(g_fallback[k], c))
            return 1;
    return 0;
}

static void add_fallback(const char *path, int only_if_new)
{
    FT_Face f = NULL;
    if (g_nfallback >= MAX_FALLBACK || access(path, R_OK))
        return;
    if (only_if_new) {
        size_t i = 0;
        while (i < sizeof(k_probe) / sizeof(k_probe[0]) && covered(k_probe[i]))
            i++;
        if (i == sizeof(k_probe) / sizeof(k_probe[0]))
            return; /* everything is covered already */
    }
    if (!p_FT_New_Face(g_ft, path, 0, &f)) {
        /* A variable font (Knulli's NotoSansTC-VF) opens at its lightest
         * weight: take its Regular instance so it matches the other text. */
        const long instances = f->style_flags >> 16;
        for (long i = 1; i <= instances; i++) {
            FT_Face inst = NULL;
            if (p_FT_New_Face(g_ft, path, i << 16, &inst))
                continue;
            if (inst->style_name && !strcmp(inst->style_name, "Regular")) {
                p_FT_Done_Face(f);
                f = inst;
                break;
            }
            p_FT_Done_Face(inst);
        }
        if (only_if_new) {
            int adds = 0;
            for (size_t i = 0; i < sizeof(k_probe) / sizeof(k_probe[0]) && !adds; i++)
                adds = !covered(k_probe[i]) && p_FT_Get_Char_Index(f, k_probe[i]);
            if (!adds) {
                p_FT_Done_Face(f);
                return;
            }
        }
        g_fallback[g_nfallback++] = f;
        fprintf(stderr, "[dcrt] pvf: fallback font %s (%s, %ld glyphs)\n", path, f->style_name ? f->style_name : "?",
                (long)f->num_glyphs);
    }
}

static void load_fallbacks(void)
{
    if (g_nfallback >= 0 || !ft_ready())
        return;
    g_nfallback = 0;
    const char *app0 = hle_app0_dir();
    DIR *d = app0 ? opendir(app0) : NULL;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            const size_t n = strlen(e->d_name);
            if (n > 4 && (!strcasecmp(e->d_name + n - 4, ".ttf") || !strcasecmp(e->d_name + n - 4, ".otf") ||
                          !strcasecmp(e->d_name + n - 4, ".ttc"))) {
                char path[1024];
                snprintf(path, sizeof path, "%s/%s", app0, e->d_name);
                add_fallback(path, 0);
            }
        }
        closedir(d);
    }
    /* System fonts, each only if it adds characters the fonts so far lack
     * (the game's own font has a few thousand, without Zhuyin). */
    static const char *const sys[] = {
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansTC-VF.ttf", /* Knulli */
        "/usr/share/fonts/truetype/noto/NotoSansHK-VF.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansKR-VF.ttf",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/wqy-microhei/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
        "/usr/share/fonts/truetype/droid/DroidSansFallback.ttf",
        "/usr/share/fonts/truetype/nanum/NanumGothic.ttf",
        "/usr/share/fonts/truetype/nanum/NanumGothicBold.ttf",
    };
    for (size_t i = 0; i < sizeof(sys) / sizeof(sys[0]); i++)
        add_fallback(sys[i], 1);
}

static void set_err(int32_t *err, int32_t v)
{
    if (err)
        *err = v;
}

/* ScePvfInitRec is only used for its allocator, which we don't need. */
static uint32_t hle_scePvfNewLib(const void *init, int32_t *err)
{
    Lib *l = calloc(1, sizeof(*l));
    l->hres = l->vres = 72.f;
    l->em = 72.f;
    set_err(err, 0);
    return (uint32_t)(uintptr_t)l;
}

static int hle_scePvfDoneLib(uint32_t lib)
{
    free((void *)(uintptr_t)lib);
    return 0;
}

static int hle_scePvfSetEM(uint32_t lib, float em)
{
    Lib *l = (Lib *)(uintptr_t)lib;
    if (!l)
        return (int)PVF_ERROR_ARG;
    l->em = em;
    return 0;
}

static int hle_scePvfSetResolution(uint32_t lib, float h, float v)
{
    Lib *l = (Lib *)(uintptr_t)lib;
    if (!l || h <= 0.f || v <= 0.f)
        return (int)PVF_ERROR_ARG;
    l->hres = h;
    l->vres = v;
    return 0;
}

static float hle_scePvfPixelToPointH(uint32_t lib, float pixel, int32_t *err)
{
    Lib *l = (Lib *)(uintptr_t)lib;
    set_err(err, l ? 0 : (int32_t)PVF_ERROR_ARG);
    return l ? pixel * 72.f / l->hres : 0.f;
}

static float hle_scePvfPixelToPointV(uint32_t lib, float pixel, int32_t *err)
{
    Lib *l = (Lib *)(uintptr_t)lib;
    set_err(err, l ? 0 : (int32_t)PVF_ERROR_ARG);
    return l ? pixel * 72.f / l->vres : 0.f;
}

static uint32_t open_font(uint32_t lib, int32_t *err)
{
    Lib *l = (Lib *)(uintptr_t)lib;
    if (!l) {
        /* scePvfNewLib was never called: make a library for the font. */
        l = (Lib *)(uintptr_t)hle_scePvfNewLib(NULL, NULL);
    }
    pthread_mutex_lock(&g_lock);
    Font *f = calloc(1, sizeof(*f));
    f->lib = l;
    f->face = load_face();
    f->hsize = f->vsize = 16.f;
    set_size(f);
    pthread_mutex_unlock(&g_lock);
    set_err(err, 0);
    return (uint32_t)(uintptr_t)f;
}

static uint32_t hle_scePvfOpen(uint32_t lib, int32_t index, uint32_t mode, int32_t *err)
{
    return open_font(lib, err);
}

static uint32_t hle_scePvfOpenDefaultLatinFontOnSharedMemory(uint32_t lib, int32_t *err)
{
    return open_font(lib, err);
}

/* A font file the game names (PCSH00050 opens its own Asian font this
 * way). Falls back to the default font if it can't be loaded. */
static uint32_t open_user_file(uint32_t lib, const char *path, int32_t sub, int32_t *err)
{
    char host[1024];
    FT_Face face = NULL;
    if (path && ft_ready() && !hle_map_path(path, host, sizeof host) &&
        !p_FT_New_Face(g_ft, host, sub > 0 ? sub : 0, &face))
        fprintf(stderr, "[dcrt] pvf: user font %s\n", host);
    else
        fprintf(stderr, "[dcrt] pvf: user font %s not loaded, default font instead\n", path ? path : "?");
    const uint32_t id = open_font(lib, err);
    Font *f = (Font *)(uintptr_t)id;
    if (f && face) {
        pthread_mutex_lock(&g_lock);
        if (f->face)
            p_FT_Done_Face(f->face);
        f->face = face;
        set_size(f);
        pthread_mutex_unlock(&g_lock);
    }
    return id;
}

static uint32_t hle_scePvfOpenUserFile(uint32_t lib, const char *path, uint32_t mode, int32_t *err)
{
    return open_user_file(lib, path, 0, err);
}

static uint32_t hle_scePvfOpenUserFileWithSubfontIndex(uint32_t lib, const char *path, uint32_t mode, int32_t sub,
                                                       int32_t *err)
{
    return open_user_file(lib, path, sub, err);
}

static int hle_scePvfClose(uint32_t font)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f)
        return (int)PVF_ERROR_ARG;
    pthread_mutex_lock(&g_lock);
    if (f->face)
        p_FT_Done_Face(f->face);
    free(f);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int hle_scePvfSetCharSize(uint32_t font, float h, float v)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f || h <= 0.f || v <= 0.f)
        return (int)PVF_ERROR_ARG;
    pthread_mutex_lock(&g_lock);
    f->hsize = h;
    f->vsize = v;
    set_size(f);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Pixel size of the current character size, for blank fonts. */
static float pixel_size(const Font *f) { return f->vsize * f->lib->vres / 72.f; }

static int hle_scePvfGetFontInfo(uint32_t font, FontInfo *info)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f || !info)
        return (int)PVF_ERROR_ARG;
    memset(info, 0, sizeof(*info));
    pthread_mutex_lock(&g_lock);
    IMetrics *m = &info->imax;
    if (f->face) {
        const FT_Size_Metrics *s = &f->face->size->metrics;
        m->width64 = (uint32_t)s->max_advance;
        m->height64 = (uint32_t)s->height;
        m->ascender64 = (int32_t)s->ascender;
        m->descender64 = (int32_t)s->descender;
        m->hby64 = (int32_t)s->ascender;
        m->hadv64 = (int32_t)s->max_advance;
        m->vadv64 = (int32_t)s->height;
        info->num_chars = (uint32_t)f->face->num_glyphs;
    } else {
        const int32_t px = (int32_t)lroundf(pixel_size(f) * 64);
        m->width64 = (uint32_t)px;
        m->height64 = (uint32_t)px;
        m->ascender64 = px * 4 / 5;
        m->descender64 = -px / 5;
        m->hby64 = m->ascender64;
        m->hadv64 = px;
        m->vadv64 = px;
        info->num_chars = 256;
    }
    pthread_mutex_unlock(&g_lock);
    FMetrics *fm = &info->fmax;
    fm->width = m->width64 / 64.f;
    fm->height = m->height64 / 64.f;
    fm->ascender = m->ascender64 / 64.f;
    fm->descender = m->descender64 / 64.f;
    fm->hbx = m->hbx64 / 64.f;
    fm->hby = m->hby64 / 64.f;
    fm->hadv = m->hadv64 / 64.f;
    fm->vadv = m->vadv64 / 64.f;
    info->style.weight = 1.f;
    info->style.family = 1;
    info->style.style = 1;
    info->style.language = 2;
    strcpy((char *)info->style.font_name, "dcrt");
    strcpy((char *)info->style.style_name, "Regular");
    return 0;
}

/* Renders code into the face's glyph slot. 0 when there is no such glyph. */
static int render(Font *f, uint16_t code)
{
    f->cur = NULL;
    if (f->face && (code < 0x80 || p_FT_Get_Char_Index(f->face, code))) {
        if (p_FT_Load_Char(f->face, code, FT_LOAD_RENDER))
            return 0;
        f->cur = f->face;
        return 1;
    }
    load_fallbacks();
    for (int i = 0; i < g_nfallback; i++)
        if (p_FT_Get_Char_Index(g_fallback[i], code)) {
            size_face(f, g_fallback[i]);
            if (p_FT_Load_Char(g_fallback[i], code, FT_LOAD_RENDER))
                return 0;
            f->cur = g_fallback[i];
            return 1;
        }
    return 0; /* blank, not the missing-glyph box */
}

static void char_info(Font *f, uint16_t code, CharInfo *ci)
{
    memset(ci, 0, sizeof(*ci));
    if (render(f, code)) {
        const FT_GlyphSlot g = f->cur->glyph;
        ci->bitmap_width = g->bitmap.width;
        ci->bitmap_height = g->bitmap.rows;
        ci->bitmap_pitch = g->bitmap.width;
        ci->bitmap_left = g->bitmap_left;
        ci->bitmap_top = g->bitmap_top;
        ci->m.width64 = (uint32_t)g->metrics.width;
        ci->m.height64 = (uint32_t)g->metrics.height;
        ci->m.ascender64 = (int32_t)f->cur->size->metrics.ascender;
        ci->m.descender64 = (int32_t)f->cur->size->metrics.descender;
        ci->m.hbx64 = (int32_t)g->metrics.horiBearingX;
        ci->m.hby64 = (int32_t)g->metrics.horiBearingY;
        ci->m.vbx64 = (int32_t)g->metrics.vertBearingX;
        ci->m.vby64 = (int32_t)g->metrics.vertBearingY;
        ci->m.hadv64 = (int32_t)g->metrics.horiAdvance;
        ci->m.vadv64 = (int32_t)g->metrics.vertAdvance;
    } else {
        const int32_t px = (int32_t)lroundf(pixel_size(f) * 64);
        ci->m.ascender64 = px * 4 / 5;
        ci->m.descender64 = -px / 5;
        ci->m.hadv64 = code == ' ' ? px / 3 : px / 2;
        ci->m.vadv64 = px;
    }
}

static int hle_scePvfGetCharInfo(uint32_t font, uint16_t code, CharInfo *ci)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f || !ci)
        return (int)PVF_ERROR_ARG;
    pthread_mutex_lock(&g_lock);
    char_info(f, code, ci);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int hle_scePvfGetCharImageRect(uint32_t font, uint16_t code, uint16_t *rect)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f || !rect)
        return (int)PVF_ERROR_ARG;
    CharInfo ci;
    pthread_mutex_lock(&g_lock);
    char_info(f, code, &ci);
    pthread_mutex_unlock(&g_lock);
    rect[0] = (uint16_t)ci.bitmap_width;
    rect[1] = (uint16_t)ci.bitmap_height;
    return 0;
}

/* Draws the glyph with its pen (baseline origin) at (x64, y64) / 64 in the
 * game's buffer, clipped to the buffer's rectangle. */
static int hle_scePvfGetCharGlyphImage(uint32_t font, uint16_t code, const ImageBuffer *ib)
{
    Font *f = (Font *)(uintptr_t)font;
    if (!f || !ib || !ib->buffer)
        return (int)PVF_ERROR_ARG;
    pthread_mutex_lock(&g_lock);
    if (!render(f, code)) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    const FT_Bitmap *bm = &f->cur->glyph->bitmap;
    uint8_t *dst = (uint8_t *)(uintptr_t)ib->buffer;
    {
        /* The first few glyph requests, to check the layout on devices. */
        static int logged;
        if (logged++ < 12)
            fprintf(stderr, "[dcrt] pvf: glyph %#x format %u at %d,%d (64ths) into %ux%u, %u bytes a line; bitmap %ux%u\n",
                    code, ib->format, ib->x64, ib->y64, ib->width, ib->height, ib->bytes_per_line, bm->width, bm->rows);
    }
    /* The position is the pen on the baseline (the game asks for 1.98,
     * 20.98 in a 22x22 cell), so the bitmap's corner is offset by the
     * glyph's bearings. Drawing the corner at the pen left only the top row
     * of each letter inside the cell: lines and dots. */
    const FT_GlyphSlot gs = f->cur->glyph;
    const int x0 = ((ib->x64 + 32) >> 6) + gs->bitmap_left, y0 = ((ib->y64 + 32) >> 6) - gs->bitmap_top;
    for (unsigned y = 0; y < bm->rows; y++) {
        const int dy = y0 + (int)y;
        if (dy < 0 || dy >= ib->height)
            continue;
        const uint8_t *src = bm->buffer + (size_t)y * (size_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
        for (unsigned x = 0; x < bm->width; x++) {
            const int dx = x0 + (int)x;
            if (dx < 0 || dx >= ib->width)
                continue;
            const uint8_t v = src[x];
            uint8_t *row = dst + (size_t)dy * ib->bytes_per_line;
            switch (ib->format) {
            case 0: /* DIRECT4_L: left pixel in the low nibble */
            case 1: { /* DIRECT4_R: left pixel in the high nibble */
                uint8_t *p = row + (size_t)dx / 2;
                const uint8_t n = v >> 4;
                const int high = (dx & 1) != (int)ib->format;
                if (high) {
                    if (n > (*p >> 4))
                        *p = (uint8_t)((*p & 0x0F) | (n << 4));
                } else if (n > (*p & 0x0F)) {
                    *p = (uint8_t)((*p & 0xF0) | n);
                }
                break;
            }
            case 2: { /* DIRECT8 */
                uint8_t *p = row + (size_t)dx;
                if (v > *p)
                    *p = v;
                break;
            }
            case 3: { /* DIRECT24: grey in each channel */
                uint8_t *p = row + (size_t)dx * 3;
                if (v > p[0])
                    p[0] = p[1] = p[2] = v;
                break;
            }
            default: { /* DIRECT32: grey with the coverage as alpha */
                uint8_t *p = row + (size_t)dx * 4;
                if (v > p[3])
                    p[0] = p[1] = p[2] = p[3] = v;
                break;
            }
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

const HleNamed hle_pvf_table[] = {
    HLE("ScePvf", scePvfNewLib),
    HLE("ScePvf", scePvfDoneLib),
    HLE("ScePvf", scePvfSetEM),
    HLE("ScePvf", scePvfSetResolution),
    HLE("ScePvf", scePvfPixelToPointH),
    HLE("ScePvf", scePvfPixelToPointV),
    HLE("ScePvf", scePvfOpen),
    HLE("ScePvf", scePvfOpenDefaultLatinFontOnSharedMemory),
    HLE("ScePvf", scePvfOpenUserFile),
    HLE("ScePvf", scePvfOpenUserFileWithSubfontIndex),
    HLE("ScePvf", scePvfClose),
    HLE("ScePvf", scePvfSetCharSize),
    HLE("ScePvf", scePvfGetFontInfo),
    HLE("ScePvf", scePvfGetCharInfo),
    HLE("ScePvf", scePvfGetCharImageRect),
    HLE("ScePvf", scePvfGetCharGlyphImage),
};
const unsigned hle_pvf_count = sizeof(hle_pvf_table) / sizeof(hle_pvf_table[0]);

/* ---- text for dcrt's own overlays (the on-screen keyboard) -------------- */

static FT_Face g_ui_face;
static int g_ui_tried, g_ui_px;

int pvf_ui_text(uint8_t *rgba, int w, int h, int x, int y, int px,
                const uint16_t *text, int n, uint32_t rgb)
{
    pthread_mutex_lock(&g_lock);
    if (!g_ui_tried) {
        g_ui_tried = 1;
        g_ui_face = load_face();
    }
    FT_Face f = g_ui_face;
    if (!f) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (px != g_ui_px) {
        p_FT_Set_Char_Size(f, 0, px * 64, 72, 72);
        g_ui_px = px;
    }
    int pen = x;
    for (int i = 0; i < n && text[i]; i++) {
        FT_Face use = f;
        if (text[i] >= 0x80 && !p_FT_Get_Char_Index(f, text[i])) {
            /* Not in the main font (Chinese, Japanese, Korean): use a
             * fallback font instead of drawing the missing-glyph box. */
            load_fallbacks();
            use = NULL;
            for (int k = 0; k < g_nfallback && !use; k++)
                if (p_FT_Get_Char_Index(g_fallback[k], text[i])) {
                    use = g_fallback[k];
                    p_FT_Set_Char_Size(use, 0, px * 64, 72, 72);
                }
            if (!use)
                continue;
        }
        if (p_FT_Load_Char(use, text[i], FT_LOAD_RENDER))
            continue;
        const FT_GlyphSlot g = use->glyph;
        const FT_Bitmap *bm = &g->bitmap;
        if (rgba)
            for (unsigned r = 0; r < bm->rows; r++) {
                int yy = y - g->bitmap_top + (int)r;
                if (yy < 0 || yy >= h)
                    continue;
                for (unsigned c = 0; c < bm->width; c++) {
                    int xx = pen + g->bitmap_left + (int)c;
                    if (xx < 0 || xx >= w)
                        continue;
                    unsigned a = bm->buffer[r * bm->pitch + c];
                    if (!a)
                        continue;
                    uint8_t *d = rgba + 4 * ((size_t)yy * w + xx);
                    for (int k = 0; k < 3; k++) {
                        unsigned s = (rgb >> (8 * k)) & 0xff;
                        d[k] = (uint8_t)((s * a + d[k] * (255 - a)) / 255);
                    }
                    if (a > d[3])
                        d[3] = (uint8_t)a;
                }
            }
        pen += (int)(g->advance.x >> 6);
    }
    pthread_mutex_unlock(&g_lock);
    return pen - x;
}

int pvf_ui_has(uint16_t c)
{
    pthread_mutex_lock(&g_lock);
    if (!g_ui_tried) {
        g_ui_tried = 1;
        g_ui_face = load_face();
    }
    int has = 0;
    if (g_ui_face) {
        has = p_FT_Get_Char_Index(g_ui_face, c) != 0;
        if (!has) {
            load_fallbacks();
            for (int k = 0; k < g_nfallback && !has; k++)
                has = p_FT_Get_Char_Index(g_fallback[k], c) != 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return has;
}
