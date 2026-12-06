/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "video.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

#include <GLES2/gl2.h>
#include <SDL.h>

/* ---- dynamically loaded SDL2 ------------------------------------------ */

#define SDL_FUNCS(X)                                                        \
    X(int, SDL_Init, (Uint32))                                              \
    X(int, SDL_InitSubSystem, (Uint32))                                     \
    X(void, SDL_QuitSubSystem, (Uint32))                                    \
    X(const char *, SDL_GetError, (void))                                   \
    X(const char *, SDL_GetCurrentVideoDriver, (void))                      \
    X(SDL_Window *, SDL_CreateWindow, (const char *, int, int, int, int, Uint32)) \
    X(int, SDL_GL_SetAttribute, (SDL_GLattr, int))                          \
    X(SDL_GLContext, SDL_GL_CreateContext, (SDL_Window *))                  \
    X(int, SDL_GL_MakeCurrent, (SDL_Window *, SDL_GLContext))               \
    X(void *, SDL_GL_GetProcAddress, (const char *))                        \
    X(int, SDL_GL_SetSwapInterval, (int))                                   \
    X(void, SDL_GL_SwapWindow, (SDL_Window *))                              \
    X(void, SDL_GL_GetDrawableSize, (SDL_Window *, int *, int *))           \
    X(int, SDL_ShowCursor, (int))                                           \
    X(int, SDL_PollEvent, (SDL_Event *))                                    \
    X(int, SDL_NumJoysticks, (void))                                        \
    X(SDL_bool, SDL_IsGameController, (int))                                \
    X(SDL_GameController *, SDL_GameControllerOpen, (int))                  \
    X(Uint8, SDL_GameControllerGetButton, (SDL_GameController *, SDL_GameControllerButton)) \
    X(Sint16, SDL_GameControllerGetAxis, (SDL_GameController *, SDL_GameControllerAxis)) \
    X(int, SDL_GameControllerAddMappingsFromRW, (SDL_RWops *, int))         \
    X(const char *, SDL_GameControllerName, (SDL_GameController *))         \
    X(char *, SDL_GameControllerMapping, (SDL_GameController *))            \
    X(void, SDL_free, (void *))                                             \
    X(SDL_RWops *, SDL_RWFromFile, (const char *, const char *))            \
    X(const Uint8 *, SDL_GetKeyboardState, (int *))                        \
    X(SDL_Joystick *, SDL_GameControllerGetJoystick, (SDL_GameController *)) \
    X(int, SDL_JoystickNumButtons, (SDL_Joystick *))                        \
    X(Uint8, SDL_JoystickGetButton, (SDL_Joystick *, int))

#define X(ret, name, args) static ret(*p_##name) args;
SDL_FUNCS(X)
#undef X

#define GL_FUNCS(X)                                                         \
    X(void, glGenTextures, (GLsizei, GLuint *))                             \
    X(void, glBindTexture, (GLenum, GLuint))                                \
    X(void, glTexParameteri, (GLenum, GLenum, GLint))                       \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, glPixelStorei, (GLenum, GLint))                                 \
    X(GLuint, glCreateShader, (GLenum))                                     \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, glCompileShader, (GLuint))                                      \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                       \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))     \
    X(GLuint, glCreateProgram, (void))                                      \
    X(void, glAttachShader, (GLuint, GLuint))                               \
    X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))         \
    X(void, glLinkProgram, (GLuint))                                        \
    X(void, glUseProgram, (GLuint))                                         \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                \
    X(void, glUniform1i, (GLint, GLint))                                    \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, glEnableVertexAttribArray, (GLuint))                            \
    X(void, glBindBuffer, (GLenum, GLuint))                                 \
    X(void, glBindFramebuffer, (GLenum, GLuint))                            \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                   \
    X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))             \
    X(void, glClear, (GLbitfield))                                          \
    X(void, glDisable, (GLenum))                                            \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                         \
    X(void, glActiveTexture, (GLenum))                                      \
    X(void, glEnable, (GLenum))                                             \
    X(void, glBlendFunc, (GLenum, GLenum))                                  \
    X(void, glBlendEquation, (GLenum))                                      \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))      \
    X(const GLubyte *, glGetString, (GLenum))

#define X(ret, name, args) static ret(GL_APIENTRY *p_##name) args;
GL_FUNCS(X)
#undef X

/* ---- state ------------------------------------------------------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_tried, g_active;
static int g_status_only;
static SDL_Window *g_window;
static SDL_GLContext g_ctx;
static SDL_GameController *g_pad;
static int g_win_w, g_win_h;
static GLuint g_tex, g_prog, g_prog_ov, g_tex_ov;
static VideoInputHook g_input_hook;
static VideoOverlayHook g_overlay_hook;
/* The last picture shown, to show again when the game stops presenting
 * (while a system dialog is open). */
static GLuint g_last_tex;
static uint32_t g_last_w, g_last_h;
/* A short message at the bottom of the screen (video_toast), shown when no
 * other overlay is open. g_ov_owner: who last filled the overlay texture
 * (1 the hook, 2 the toast), so a switch uploads the picture again. */
static uint8_t *g_toast;
static int64_t g_toast_until;
static int g_toast_dirty, g_ov_owner;
static struct timespec g_last_present;
static int g_gles3;
/* The GL context can be current in one thread at a time. Users take it
 * with video_gl_acquire (it nests) and give it back with video_gl_release,
 * which also lets another thread take it. */
static pthread_mutex_t g_gl_mutex;
static int g_gl_depth;
static uint32_t g_tex_w, g_tex_h;
static VideoPad g_state = {0, 128, 128, 128, 128};

/* Present thread (DCRT_PRESENT_THREAD=0 turns it off). Showing a frame waits
 * for the GPU and the display's vertical blank, which held the game's render
 * thread for about 14 ms a frame. A second context, sharing the textures, owns
 * the window on its own thread and shows each frame while the game goes on
 * with the next one. The game's context is then made current without a
 * window surface (EGL_KHR_surfaceless_context); it only draws into
 * framebuffer objects. At most one frame waits to be shown. Each frame is
 * first copied on the GPU into one of two textures of the present thread, so
 * the game can draw into its own surface again at once. */
static int g_pt;
static void *g_egl_dpy, *g_egl_ctx;
static SDL_GLContext g_ctx2;
static unsigned (*p_eglMakeCurrent)(void *, void *, void *, void *);
static void *(GL_APIENTRY *p_glFenceSync)(GLenum, GLbitfield);
static void (GL_APIENTRY *p_glWaitSync)(void *, GLbitfield, uint64_t);
static void (GL_APIENTRY *p_glDeleteSync)(void *);
static void (GL_APIENTRY *p_glFlush)(void);
static void (GL_APIENTRY *p_glFinish)(void);
static void (GL_APIENTRY *p_glGenFramebuffers)(GLsizei, GLuint *);
static void (GL_APIENTRY *p_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
static void (GL_APIENTRY *p_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
static void (GL_APIENTRY *p_glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint *);
static GLuint g_pt_fbo[2], g_pt_tex[2];
static GLint g_pt_w[2], g_pt_h[2];
static int g_pt_next;
enum { JOB_TEXTURE = 1, JOB_PIXELS, JOB_REFRESH };
struct PresentJob {
    int kind;
    GLuint tex;
    uint32_t width, height, pitch, format;
    const void *base;
    void *fence;
};
static pthread_mutex_t g_pt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pt_cv = PTHREAD_COND_INITIALIZER;
static struct PresentJob g_job;   /* waiting, kind 0 when none */
static struct PresentJob g_shown; /* being shown, kind 0 when none */
static void present_thread_start(void);

static int load_sdl(void)
{
    const char *names[] = {"libSDL2-2.0.so.0", "libSDL2.so", NULL};
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++)
        h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "[dcrt] video: SDL2 not found (%s), running headless\n", dlerror());
        return -1;
    }
#define X(ret, name, args)                                                  \
    if (!(p_##name = (ret(*) args)dlsym(h, #name))) {                       \
        fprintf(stderr, "[dcrt] video: SDL2 lacks %s\n", #name);            \
        return -1;                                                          \
    }
    SDL_FUNCS(X)
#undef X
    /* Name the SDL library that loaded: a wrong-architecture or non-firmware
     * copy (one from PortMaster's libs, say) is a common cause of EGL crashes. */
    Dl_info di;
    if (dladdr((void *)p_SDL_Init, &di) && di.dli_fname)
        fprintf(stderr, "[dcrt] video: SDL library %s\n", di.dli_fname);
    return 0;
}

/* Why SDL could not load or start EGL. SDL's mali-fbdev backend (Knulli on
 * Allwinner H700) replaces the reason with "Can't load EGL/GL library on
 * window creation", so try the steps ourselves and print each result. Returns
 * a library path that loads when the plain soname does not, or NULL. */
static const char *egl_diagnose(void)
{
    static const char *const egls[] = {
        "libEGL.so.1", "libEGL.so", "/usr/lib32/libEGL.so.1", "/usr/lib32/libmali.so",
        "/usr/lib/arm-linux-gnueabihf/libEGL.so.1", "/usr/lib/libEGL.so.1", NULL,
    };
    static const char *const gles[] = {
        "libGLESv2.so.2", "/usr/lib32/libGLESv2.so.2", "/usr/lib32/libmali.so",
        "/usr/lib/arm-linux-gnueabihf/libGLESv2.so.2", NULL,
    };
    const char *alt = NULL;
    void *egl = NULL;
    for (int i = 0; egls[i]; i++) {
        if (egls[i][0] == '/' && access(egls[i], F_OK) != 0)
            continue;
        void *h = dlopen(egls[i], RTLD_NOW | RTLD_GLOBAL);
        fprintf(stderr, "[dcrt] video: EGL check: %s %s\n", egls[i], h ? "loads" : dlerror());
        if (h && !egl) {
            egl = h;
            if (i > 0)
                alt = egls[i];
        }
    }
    for (int i = 0; gles[i]; i++) {
        if (gles[i][0] == '/' && access(gles[i], F_OK) != 0)
            continue;
        void *h = dlopen(gles[i], RTLD_NOW | RTLD_GLOBAL);
        fprintf(stderr, "[dcrt] video: GLES check: %s %s\n", gles[i], h ? "loads" : dlerror());
    }
    if (!egl)
        return NULL;
    void *(*get_display)(void *) = (void *(*)(void *))dlsym(egl, "eglGetDisplay");
    unsigned (*init)(void *, int *, int *) =
        (unsigned (*)(void *, int *, int *))dlsym(egl, "eglInitialize");
    int (*get_error)(void) = (int (*)(void))dlsym(egl, "eglGetError");
    unsigned (*term)(void *) = (unsigned (*)(void *))dlsym(egl, "eglTerminate");
    if (!get_display || !init || !get_error) {
        fprintf(stderr, "[dcrt] video: EGL check: library lacks eglGetDisplay/eglInitialize\n");
        return alt;
    }
    void *dpy = get_display(NULL);
    int major = 0, minor = 0;
    if (!dpy) {
        fprintf(stderr, "[dcrt] video: EGL check: no default display (error 0x%x)\n", get_error());
    } else if (!init(dpy, &major, &minor)) {
        fprintf(stderr, "[dcrt] video: EGL check: eglInitialize failed (error 0x%x); "
                        "check /dev/mali0 access and the GPU driver version\n", get_error());
    } else {
        fprintf(stderr, "[dcrt] video: EGL check: EGL %d.%d initializes\n", major, minor);
        if (term)
            term(dpy);
    }
    return alt;
}

/* muOS on TrimUI devices (PowerVR, no 32-bit GPU driver) runs 32-bit ports
 * through "mugl", a 32-bit SDL/EGL front that starts a 64-bit GL server. The
 * server inherits our environment, so pointing SDL_VIDEO_EGL_DRIVER at
 * /usr/lib32 makes the 64-bit server fail ("Could not load EGL library").
 * Detect it by a mapped library path or the libraries' own text. */
static int file_has(const char *path, const char *needle)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = strlen(needle), have = 0;
    static char buf[65536];
    int found = 0;
    for (;;) {
        size_t got = fread(buf + have, 1, sizeof(buf) - have, f);
        if (!got)
            break;
        have += got;
        if (memmem(buf, have, needle, n)) {
            found = 1;
            break;
        }
        if (have >= n - 1) {
            memmove(buf, buf + have - (n - 1), n - 1);
            have = n - 1;
        }
    }
    fclose(f);
    return found;
}

static int gl_forwarder(void)
{
    const char *f = getenv("DCRT_GL_FORWARDER");
    if (f && *f)
        return *f == '1';
    FILE *m = fopen("/proc/self/maps", "r");
    char line[512];
    int hit = 0;
    while (m && !hit && fgets(line, sizeof(line), m))
        hit = strstr(line, "mugl") != NULL;
    if (m)
        fclose(m);
    Dl_info di;
    if (!hit && dladdr((void *)p_SDL_Init, &di) && di.dli_fname)
        hit = file_has(di.dli_fname, "mugl");
    /* The muOS EGL stub has no marker; the forwarder client is libGLESv2. */
    if (!hit)
        hit = file_has("/usr/lib32/libEGL.so.1", "mugl") ||
              file_has("/usr/lib32/libGLESv2.so.2", "mugl");
    return hit;
}

static SDL_Window *create_window(void)
{
    p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    p_SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    p_SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    p_SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    return p_SDL_CreateWindow("Dragon's Crown", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                              960, 544, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP);
}

static int load_gl(void)
{
#define X(ret, name, args)                                                  \
    if (!(p_##name = (ret(GL_APIENTRY *) args)p_SDL_GL_GetProcAddress(#name))) { \
        fprintf(stderr, "[dcrt] video: GL lacks %s\n", #name);              \
        return -1;                                                          \
    }
    GL_FUNCS(X)
#undef X
    return 0;
}

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &src, NULL);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "[dcrt] video: shader error: %s\n", log);
    }
    return s;
}

static const char *k_vs =
    "attribute vec2 pos;\n"
    "varying vec2 uv;\n"
    "void main() { uv = vec2(pos.x * 0.5 + 0.5, 0.5 - pos.y * 0.5);\n"
    "  gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *k_fs =
    "precision mediump float;\n"
    "varying vec2 uv;\n"
    "uniform sampler2D tex;\n"
    "void main() { gl_FragColor = vec4(texture2D(tex, uv).rgb, 1.0); }\n";
static const char *k_fs_overlay =
    "precision mediump float;\n"
    "varying vec2 uv;\n"
    "uniform sampler2D tex;\n"
    "void main() { gl_FragColor = texture2D(tex, uv); }\n";

static void open_controller(void)
{
    /* SDL's built-in mapping for some handheld pads (the O30S's GO-Super
     * Gamepad) leaves out Select and Start. PortMaster launchers pass the
     * right one in SDL_GAMECONTROLLERCONFIG; without it, read the
     * firmware's controller list. DCRT_GAMECONTROLLERDB names another. */
    const char *db = getenv("DCRT_GAMECONTROLLERDB");
    static const char *const dbs[] = {
        "/opt/inttools/gamecontrollerdb.txt",
        "/opt/system/Tools/PortMaster/gamecontrollerdb.txt",
        "/opt/tools/PortMaster/gamecontrollerdb.txt",
        "/roms/ports/PortMaster/gamecontrollerdb.txt",
        "/usr/share/sdl2/gamecontrollerdb.txt",
        NULL,
    };
    const char *env = getenv("SDL_GAMECONTROLLERCONFIG");
    for (int i = 0; !db && !(env && *env) && dbs[i]; i++)
        if (access(dbs[i], R_OK) == 0)
            db = dbs[i];
    if (db) {
        SDL_RWops *rw = p_SDL_RWFromFile(db, "rb");
        int n = rw ? p_SDL_GameControllerAddMappingsFromRW(rw, 1) : -1;
        fprintf(stderr, "[dcrt] video: %d controller mappings from %s\n", n, db);
    }
    for (int i = 0; i < p_SDL_NumJoysticks() && !g_pad; i++)
        if (p_SDL_IsGameController(i))
            g_pad = p_SDL_GameControllerOpen(i);
    if (!g_pad) {
        fprintf(stderr, "[dcrt] video: no controller found\n");
        return;
    }
    char *m = p_SDL_GameControllerMapping(g_pad);
    fprintf(stderr, "[dcrt] video: controller \"%s\", mapping %s\n", p_SDL_GameControllerName(g_pad),
            m ? m : "?");
    if (m)
        p_SDL_free(m);
}

int video_init(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_tried) {
        pthread_mutex_unlock(&g_lock);
        return g_active ? 0 : -1;
    }
    g_tried = 1;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_gl_mutex, &attr);
    const char *hl = getenv("DCRT_HEADLESS");
    if ((hl && *hl == '1') || load_sdl()) {
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    /* dcrt is 32-bit. On 64-bit firmware with a 32-bit set in /usr/lib32
     * (Knulli and muOS on H700), SDL's own EGL lookup can find the 64-bit
     * library ("wrong ELF class") or a stub it can't use, even where a plain
     * dlopen("libEGL.so.1") works (muOS), and the window then fails. Point SDL
     * at the 32-bit set whenever it is there, as the launcher used to. */
    int set_lib32 = 0, set_gl32 = 0;
    int forwarder = gl_forwarder();
    if (forwarder)
        fprintf(stderr, "[dcrt] video: 32-bit GL forwarder (mugl) found, using SDL's own EGL lookup\n");
    if (!forwarder && !getenv("SDL_VIDEO_EGL_DRIVER") &&
        access("/usr/lib32/libEGL.so.1", F_OK) == 0) {
        setenv("SDL_VIDEO_EGL_DRIVER", "/usr/lib32/libEGL.so.1", 1);
        set_lib32 = 1;
        if (!getenv("SDL_VIDEO_GL_DRIVER") && access("/usr/lib32/libGLESv2.so.2", F_OK) == 0) {
            setenv("SDL_VIDEO_GL_DRIVER", "/usr/lib32/libGLESv2.so.2", 1);
            set_gl32 = 1;
        }
    }
    if (p_SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK)) {
        fprintf(stderr, "[dcrt] video: SDL_Init failed: %s\n", p_SDL_GetError());
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    fprintf(stderr, "[dcrt] video: SDL video driver %s, EGL %s, GLES %s\n",
            p_SDL_GetCurrentVideoDriver() ? p_SDL_GetCurrentVideoDriver() : "none",
            getenv("SDL_VIDEO_EGL_DRIVER") ? getenv("SDL_VIDEO_EGL_DRIVER") : "(SDL default)",
            getenv("SDL_VIDEO_GL_DRIVER") ? getenv("SDL_VIDEO_GL_DRIVER") : "(SDL default)");
    /* DCRT_EGL_CHECK=1: try EGL ourselves before SDL does, so the log says
     * which library loads and whether EGL starts even if SDL then crashes. */
    {
        const char *ec = getenv("DCRT_EGL_CHECK");
        if (ec && *ec == '1')
            egl_diagnose();
    }
    g_window = create_window();
    if (!g_window && set_lib32) {
        /* A GL forwarder we did not detect (or a set of 32-bit libraries
         * SDL can't use by path): drop our override and let SDL look the
         * libraries up itself, on a fresh video subsystem. */
        fprintf(stderr, "[dcrt] video: window failed (%s) with /usr/lib32 EGL, "
                        "retrying with SDL's own EGL lookup\n", p_SDL_GetError());
        unsetenv("SDL_VIDEO_EGL_DRIVER");
        if (set_gl32)
            unsetenv("SDL_VIDEO_GL_DRIVER");
        p_SDL_QuitSubSystem(SDL_INIT_VIDEO);
        if (p_SDL_InitSubSystem(SDL_INIT_VIDEO) == 0)
            g_window = create_window();
    }
    if (!g_window) {
        /* Print why EGL failed; if the GPU library only loads by a full
         * path (a 32-bit one in /usr/lib32), point SDL at it and retry. */
        fprintf(stderr, "[dcrt] video: window failed (%s), video driver %s\n", p_SDL_GetError(),
                p_SDL_GetCurrentVideoDriver() ? p_SDL_GetCurrentVideoDriver() : "none");
        const char *alt = getenv("SDL_VIDEO_EGL_DRIVER") ? NULL : egl_diagnose();
        if (alt) {
            fprintf(stderr, "[dcrt] video: retrying with SDL_VIDEO_EGL_DRIVER=%s\n", alt);
            setenv("SDL_VIDEO_EGL_DRIVER", alt, 1);
            if (!getenv("SDL_VIDEO_GL_DRIVER")) {
                const char *gl = strstr(alt, "libmali") ? alt : NULL;
                if (!gl && access("/usr/lib32/libGLESv2.so.2", F_OK) == 0)
                    gl = "/usr/lib32/libGLESv2.so.2";
                if (gl)
                    setenv("SDL_VIDEO_GL_DRIVER", gl, 1);
            }
            p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
            g_window = p_SDL_CreateWindow("Dragon's Crown", SDL_WINDOWPOS_UNDEFINED,
                                          SDL_WINDOWPOS_UNDEFINED, 960, 544,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP);
        }
    }
    if (g_window) {
        g_ctx = p_SDL_GL_CreateContext(g_window);
        g_gles3 = g_ctx != NULL;
        if (!g_ctx) {
            /* No OpenGL ES 3.1: the game cannot be drawn, but frames the
             * game writes itself can still be shown. */
            fprintf(stderr, "[dcrt] video: no OpenGL ES 3.1 context (%s), trying ES 2\n",
                    p_SDL_GetError());
            p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            p_SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
            g_ctx = p_SDL_GL_CreateContext(g_window);
        }
    }
    if (!g_window || !g_ctx || load_gl()) {
        fprintf(stderr, "[dcrt] video: window/GL setup failed: %s\n", p_SDL_GetError());
        pthread_mutex_unlock(&g_lock);
        return -1;
    }
    /* With swap interval 0, SDL's KMSDRM backend queues a page flip while the
     * previous one is still pending and drops the frame (EBUSY). Sync swaps to
     * the display unless DCRT_VSYNC=0. */
    {
        const char *vs = getenv("DCRT_VSYNC");
        int interval = (vs && vs[0] == '0') ? 0 : 1;
        if (p_SDL_GL_SetSwapInterval(interval) != 0 && interval)
            fprintf(stderr, "[dcrt] video: vsync not available: %s\n", p_SDL_GetError());
        else
            fprintf(stderr, "[dcrt] video: swap interval %d\n", interval);
    }
    p_SDL_ShowCursor(0);

    g_prog = p_glCreateProgram();
    p_glAttachShader(g_prog, compile(GL_VERTEX_SHADER, k_vs));
    p_glAttachShader(g_prog, compile(GL_FRAGMENT_SHADER, k_fs));
    p_glBindAttribLocation(g_prog, 0, "pos");
    p_glLinkProgram(g_prog);
    g_prog_ov = p_glCreateProgram();
    p_glAttachShader(g_prog_ov, compile(GL_VERTEX_SHADER, k_vs));
    p_glAttachShader(g_prog_ov, compile(GL_FRAGMENT_SHADER, k_fs_overlay));
    p_glBindAttribLocation(g_prog_ov, 0, "pos");
    p_glLinkProgram(g_prog_ov);
    p_glGenTextures(1, &g_tex_ov);
    p_glBindTexture(GL_TEXTURE_2D, g_tex_ov);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VIDEO_OVERLAY_W, VIDEO_OVERLAY_H, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
    p_glGenTextures(1, &g_tex);
    p_glBindTexture(GL_TEXTURE_2D, g_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    int w, h;
    p_SDL_GL_GetDrawableSize(g_window, &w, &h);
    g_win_w = w;
    g_win_h = h;
    fprintf(stderr, "[dcrt] video: window %dx%d, %s\n", w, h,
            (const char *)p_glGetString(GL_VERSION));
    fprintf(stderr, "[dcrt] video: renderer %s\n", (const char *)p_glGetString(GL_RENDERER));
    open_controller();
    present_thread_start();
    p_SDL_GL_MakeCurrent(g_window, NULL);
    g_active = 1;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int video_active(void) { return g_active; }

void video_window_size(int *w, int *h)
{
    *w = g_win_w;
    *h = g_win_h;
}

int video_gles3(void) { return g_active && g_gles3; }

void *video_gl_proc(const char *name)
{
    return g_active ? p_SDL_GL_GetProcAddress(name) : NULL;
}

int video_gl_acquire(void)
{
    if (!g_active)
        return -1;
    pthread_mutex_lock(&g_gl_mutex);
    if (g_pt) {
        if (g_gl_depth++ == 0 && !p_eglMakeCurrent(g_egl_dpy, NULL, NULL, g_egl_ctx)) {
            fprintf(stderr, "[dcrt] video: MakeCurrent without a surface failed\n");
            g_gl_depth--;
            pthread_mutex_unlock(&g_gl_mutex);
            return -1;
        }
        return 0;
    }
    if (g_gl_depth++ == 0 && p_SDL_GL_MakeCurrent(g_window, g_ctx)) {
        fprintf(stderr, "[dcrt] video: MakeCurrent failed: %s\n", p_SDL_GetError());
        g_gl_depth--;
        pthread_mutex_unlock(&g_gl_mutex);
        return -1;
    }
    return 0;
}

void video_gl_release(void)
{
    if (--g_gl_depth == 0) {
        if (g_pt)
            p_eglMakeCurrent(g_egl_dpy, NULL, NULL, NULL);
        else
            p_SDL_GL_MakeCurrent(g_window, NULL);
    }
    pthread_mutex_unlock(&g_gl_mutex);
}

/* ---- input ------------------------------------------------------------- */

#define B_SELECT 0x0001
#define B_L3 0x0002
#define B_R3 0x0004
#define B_START 0x0008
#define B_UP 0x0010
#define B_RIGHT 0x0020
#define B_DOWN 0x0040
#define B_LEFT 0x0080
#define B_L 0x0100
#define B_R 0x0200
#define B_TRIANGLE 0x1000
#define B_CIRCLE 0x2000
#define B_CROSS 0x4000
#define B_SQUARE 0x8000

/* The performance recorder's exit summary (src/gxm/gxm.cpp). */
void dcrt_perf_summary(const char *why) __attribute__((weak));
static void perf_summary(const char *why)
{
    if (dcrt_perf_summary)
        dcrt_perf_summary(why);
}

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int pvf_ui_text(uint8_t *rgba, int w, int h, int x, int y, int px, const uint16_t *text, int n, uint32_t rgb)
    __attribute__((weak));

void video_toast(const char *msg)
{
    enum { W = VIDEO_OVERLAY_W, H = VIDEO_OVERLAY_H, BW = 640, BH = 52, PX = 24 };
    uint16_t t[96];
    int n = 0;
    for (; msg[n] && n < 95; n++)
        t[n] = (uint8_t)msg[n];
    pthread_mutex_lock(&g_lock);
    if (!g_toast)
        g_toast = malloc((size_t)W * H * 4);
    if (g_toast) {
        memset(g_toast, 0, (size_t)W * H * 4);
        const int x0 = (W - BW) / 2, y0 = H - BH - 24;
        for (int y = y0; y < y0 + BH; y++)
            for (int x = x0; x < x0 + BW; x++) {
                uint8_t *q = g_toast + ((size_t)y * W + x) * 4;
                q[0] = q[1] = q[2] = 16;
                q[3] = 200;
            }
        if (pvf_ui_text) {
            const int tw = pvf_ui_text(NULL, W, H, 0, 0, PX, t, n, 0xFFFFFF);
            pvf_ui_text(g_toast, W, H, (W - tw) / 2, y0 + (BH + PX * 7 / 10) / 2, PX, t, n, 0xFFFFFF);
        }
        g_toast_until = mono_ms() + 3000;
        g_toast_dirty = 1;
    }
    pthread_mutex_unlock(&g_lock);
    fprintf(stderr, "[dcrt] message: %s\n", msg);
}

/* Select + L1 + R1 held for a second: back up the save now. */
int savemgr_backup(const char *kind, char *name, size_t len) __attribute__((weak));
static void *manual_backup(void *arg)
{
    (void)arg;
    char name[256], msg[300];
    if (savemgr_backup && !savemgr_backup("manual", name, sizeof(name)))
        snprintf(msg, sizeof(msg), "Save backed up: %s", name);
    else
        snprintf(msg, sizeof(msg), "No save to back up yet");
    video_toast(msg);
    return NULL;
}

/* Face buttons read straight from the kernel input device, by key code, for
 * pads whose SDL mapping gets them wrong. Under Knulli the RG CubeXX and
 * RG35XX-H report right/bottom/top/left (A/B/X/Y) as BTN_SOUTH/BTN_EAST/
 * BTN_NORTH/BTN_C (304/305/307/306), as Knulli's own es_input.cfg lists them,
 * and PortMaster's mapping swaps them. DCRT_FACE_CODES=r,b,t,l
 * (key codes of the right, bottom, top and left buttons) sets them for any
 * pad; DCRT_FACE_CODES=off turns this off. */
static int g_face_fd = -2;
static int g_face_codes[4];

static int bit_set(const unsigned long *bits, int n)
{
    return (bits[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1;
}

static void face_open(const char *pad_name)
{
    g_face_fd = -1;
    const char *env = getenv("DCRT_FACE_CODES");
    if (env && strcmp(env, "off") == 0)
        return;
    int c[4];
    if (env && sscanf(env, "%d,%d,%d,%d", &c[0], &c[1], &c[2], &c[3]) == 4) {
    } else if (pad_name && (strstr(pad_name, "RG CubeXX") || strstr(pad_name, "RG35XX-H"))) {
        c[0] = BTN_SOUTH; c[1] = BTN_EAST; c[2] = BTN_NORTH; c[3] = BTN_C;
    } else {
        return;
    }
    for (int i = 0; i < 4; i++)
        if (c[i] <= 0 || c[i] >= KEY_MAX)
            return;
    for (int n = 0; n < 32; n++) {
        char path[32], name[128] = "";
        snprintf(path, sizeof(path), "/dev/input/event%d", n);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        int ok = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0;
        for (int i = 0; ok && i < 4; i++)
            ok = bit_set(keys, c[i]);
        /* With a known pad, also require its name, so a keyboard with the
         * same codes is not taken. */
        if (ok && pad_name && !env && strcmp(name, pad_name) != 0)
            ok = 0;
        if (ok) {
            memcpy(g_face_codes, c, sizeof(c));
            g_face_fd = fd;
            fprintf(stderr, "[dcrt] input: face buttons from %s (%s), codes %d %d %d %d\n",
                    path, name, c[0], c[1], c[2], c[3]);
            return;
        }
        close(fd);
    }
    fprintf(stderr, "[dcrt] input: no input device with face codes %d %d %d %d\n", c[0], c[1],
            c[2], c[3]);
}

/* The four face buttons as Vita bits, or -1 when not in use. */
static int face_read(void)
{
    if (g_face_fd < 0)
        return -1;
    struct input_event ev[32];
    while (read(g_face_fd, ev, sizeof(ev)) > 0) {
        /* only the key state matters; drain the queue */
    }
    unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = {0};
    if (ioctl(g_face_fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
        return -1;
    static const uint32_t vita[4] = {0x2000 /* Circle */, 0x4000 /* Cross */,
                                     0x1000 /* Triangle */, 0x8000 /* Square */};
    int b = 0;
    for (int i = 0; i < 4; i++)
        if (bit_set(keys, g_face_codes[i]))
            b |= (int)vita[i];
    return b;
}

static uint8_t axis8(Sint16 v) { return (uint8_t)((v + 32768) >> 8); }

/* Must run with g_lock held. */
static void pump(void)
{
    SDL_Event e;
    while (p_SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) {
            /* Quit at once: exit() ran library destructors while the game's
             * threads (audio, render) were still going, which hung or
             * crashed at shutdown. */
            fprintf(stderr, "[dcrt] video: quit requested\n");
            perf_summary("window closed");
            fflush(NULL);
            _exit(0);
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad)
            g_pad = p_SDL_GameControllerOpen(e.cdevice.which);
    }
    uint32_t b = 0;
    VideoPad s = {0, 128, 128, 128, 128};
    if (g_pad) {
        static const struct { SDL_GameControllerButton sdl; uint32_t vita; } map[] = {
            /* PortMaster's controller lists name the buttons by their
             * labels on Nintendo-style handhelds (A right, B bottom, X top,
             * Y left), so this keeps the Vita's positions: A is Circle, B
             * Cross, X Triangle, Y Square. */
            {SDL_CONTROLLER_BUTTON_A, B_CIRCLE},    {SDL_CONTROLLER_BUTTON_B, B_CROSS},
            {SDL_CONTROLLER_BUTTON_X, B_TRIANGLE},  {SDL_CONTROLLER_BUTTON_Y, B_SQUARE},
            {SDL_CONTROLLER_BUTTON_BACK, B_SELECT}, {SDL_CONTROLLER_BUTTON_START, B_START},
            {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, B_L},
            {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, B_R},
            {SDL_CONTROLLER_BUTTON_LEFTSTICK, B_L3}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, B_R3},
            {SDL_CONTROLLER_BUTTON_DPAD_UP, B_UP},  {SDL_CONTROLLER_BUTTON_DPAD_DOWN, B_DOWN},
            {SDL_CONTROLLER_BUTTON_DPAD_LEFT, B_LEFT},
            {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, B_RIGHT},
        };
        for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
            if (p_SDL_GameControllerGetButton(g_pad, map[i].sdl))
                b |= map[i].vita;
        if (g_face_fd == -2)
            face_open(p_SDL_GameControllerName(g_pad));
        int face = face_read();
        if (face >= 0)
            b = (b & ~(uint32_t)(B_CIRCLE | B_CROSS | B_TRIANGLE | B_SQUARE)) | (uint32_t)face;
        /* With DCRT_TRACE_INPUT, also print the raw joystick buttons, to
         * check a device's mapping (bN as in SDL_GAMECONTROLLERCONFIG). */
        if (getenv("DCRT_TRACE_INPUT")) {
            static uint64_t last_raw;
            uint64_t raw = 0;
            SDL_Joystick *js = p_SDL_GameControllerGetJoystick(g_pad);
            int n = js ? p_SDL_JoystickNumButtons(js) : 0;
            for (int i = 0; i < n && i < 64; i++)
                if (p_SDL_JoystickGetButton(js, i))
                    raw |= 1ull << i;
            if (raw != last_raw) {
                char list[256] = "";
                size_t len = 0;
                for (int i = 0; i < 64 && len < sizeof(list) - 6; i++)
                    if (raw & (1ull << i))
                        len += (size_t)snprintf(list + len, sizeof(list) - len, " b%d", i);
                fprintf(stderr, "[dcrt] input: raw buttons held:%s\n", raw ? list : " none");
                last_raw = raw;
            }
        }
        s.lx = axis8(p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX));
        s.ly = axis8(p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY));
        s.rx = axis8(p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTX));
        s.ry = axis8(p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTY));

        /* R2 held: the face buttons steer the right stick instead of being
         * sent as buttons. Diamond layout: top = up, bottom = down, left =
         * left, right = right; on the Nintendo-style labels the code already
         * maps, that is X = up, B = down, Y = left, A = right.
         * L2 held: the D-pad steers the left stick instead of being sent as
         * buttons. The two work independently, so both can be held at once.
         * With no button of the group pressed the physical stick is left
         * alone. */
        const int r2 = p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000;
        const int l2 = p_SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000;
        if (r2) {
            int dx = ((b & B_CIRCLE) ? 1 : 0) - ((b & B_SQUARE) ? 1 : 0);
            int dy = ((b & B_CROSS) ? 1 : 0) - ((b & B_TRIANGLE) ? 1 : 0);
            if (dx || dy) {
                s.rx = dx < 0 ? 0 : dx > 0 ? 255 : 128;
                s.ry = dy < 0 ? 0 : dy > 0 ? 255 : 128;
            }
            b &= ~(uint32_t)(B_CIRCLE | B_CROSS | B_TRIANGLE | B_SQUARE);
        }
        if (l2) {
            int dx = ((b & B_RIGHT) ? 1 : 0) - ((b & B_LEFT) ? 1 : 0);
            int dy = ((b & B_DOWN) ? 1 : 0) - ((b & B_UP) ? 1 : 0);
            if (dx || dy) {
                s.lx = dx < 0 ? 0 : dx > 0 ? 255 : 128;
                s.ly = dy < 0 ? 0 : dy > 0 ? 255 : 128;
            }
            b &= ~(uint32_t)(B_UP | B_DOWN | B_LEFT | B_RIGHT);
        }
    }
    const Uint8 *k = p_SDL_GetKeyboardState(NULL);
    if (k) {
        static const struct { SDL_Scancode sc; uint32_t vita; } keys[] = {
            {SDL_SCANCODE_X, B_CROSS},   {SDL_SCANCODE_C, B_CIRCLE},
            {SDL_SCANCODE_Z, B_SQUARE},  {SDL_SCANCODE_S, B_TRIANGLE},
            {SDL_SCANCODE_RETURN, B_START}, {SDL_SCANCODE_BACKSPACE, B_SELECT},
            {SDL_SCANCODE_Q, B_L},       {SDL_SCANCODE_W, B_R},
            {SDL_SCANCODE_UP, B_UP},     {SDL_SCANCODE_DOWN, B_DOWN},
            {SDL_SCANCODE_LEFT, B_LEFT}, {SDL_SCANCODE_RIGHT, B_RIGHT},
        };
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
            if (k[keys[i].sc])
                b |= keys[i].vita;
    }
    /* Select + Start held together quits, the usual handheld convention.
     * _exit, not exit: library destructors hang while the game's threads
     * still run. */
    if ((b & (B_SELECT | B_START)) == (B_SELECT | B_START) && getenv("DCRT_NO_QUIT_COMBO") == NULL) {
        fprintf(stderr, "[dcrt] Select+Start: quitting\n");
        perf_summary("Select+Start");
        fflush(NULL);
        _exit(0);
    }
    /* Select + L1 + R1 held for a second makes a manual save backup. The
     * game doesn't see the three while they are held together. */
    {
        static int64_t since;
        static int fired;
        const uint32_t combo = B_SELECT | B_L | B_R;
        if ((b & combo) == combo && !(b & B_START)) {
            const int64_t now = mono_ms();
            if (!since)
                since = now;
            if (!fired && now - since >= 1000) {
                fired = 1;
                pthread_t t;
                if (!pthread_create(&t, NULL, manual_backup, NULL))
                    pthread_detach(t);
            }
            b &= ~combo;
        } else {
            since = 0;
            fired = 0;
        }
    }
    /* An open overlay (the on-screen keyboard) takes the controller. */
    if (g_input_hook && g_input_hook(b, s.lx, s.ly)) {
        b = 0;
        s.lx = s.ly = s.rx = s.ry = 128;
    }
    s.buttons = b;
    if (b != g_state.buttons && getenv("DCRT_TRACE_INPUT"))
        fprintf(stderr, "[dcrt] input: buttons %#06x sticks %u %u %u %u\n", b, s.lx, s.ly,
                s.rx, s.ry);
    g_state = s;
}

void video_read_pad(VideoPad *pad)
{
    pthread_mutex_lock(&g_lock);
    if (g_active)
        pump();
    *pad = g_state;
    pthread_mutex_unlock(&g_lock);
}

/* ---- presentation ------------------------------------------------------ */

/* Draws tex (row 0 at the top of the picture) letterboxed and swaps.
 * Resets the state the GXM renderer may have left. GL acquired, g_lock
 * held. */
static void draw_and_swap(GLuint tex, uint32_t width, uint32_t height)
{
    int w, h;
    p_SDL_GL_GetDrawableSize(g_window, &w, &h);
    /* Letterbox the 960x544 image into the screen, keeping its shape. */
    int vw = w, vh = (int)((int64_t)w * height / width);
    if (vh > h) {
        vh = h;
        vw = (int)((int64_t)h * width / height);
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glDisable(GL_BLEND);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_CULL_FACE);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glViewport(0, 0, w, h);
    p_glClearColor(0, 0, 0, 1);
    p_glClear(GL_COLOR_BUFFER_BIT);
    p_glViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
    /* DCRT_VIDEO_TEST=1 paints a slowly cycling colour instead of the
     * picture, to check presentation on its own. */
    static int test = -1;
    static unsigned frame;
    if (test < 0) {
        const char *t = getenv("DCRT_VIDEO_TEST");
        test = t && *t == '1';
    }
    if (test) {
        float f = (float)(frame++ % 180) / 180.0f;
        p_glClearColor(f, 0.3f, 1.0f - f, 1);
        p_glClear(GL_COLOR_BUFFER_BIT);
    } else {
        p_glUseProgram(g_prog);
        p_glUniform1i(p_glGetUniformLocation(g_prog, "tex"), 0);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glBindBuffer(GL_ARRAY_BUFFER, 0);
        static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
        p_glEnableVertexAttribArray(0);
        p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    int dirty = 0;
    const uint8_t *ov = g_overlay_hook ? g_overlay_hook(&dirty) : NULL;
    int owner = 1;
    if (!ov && g_toast && mono_ms() < g_toast_until) {
        ov = g_toast;
        dirty = g_toast_dirty;
        g_toast_dirty = 0;
        owner = 2;
    }
    if (ov && owner != g_ov_owner)
        dirty = 1;
    if (ov)
        g_ov_owner = owner;
    if (ov) {
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, g_tex_ov);
        if (dirty) {
            /* The GXM renderer may leave a row length or an unpack buffer
             * set, which sheared the keyboard into lines. */
            p_glBindBuffer(0x88EC /* GL_PIXEL_UNPACK_BUFFER */, 0);
            p_glPixelStorei(0x0CF2 /* GL_UNPACK_ROW_LENGTH */, 0);
            p_glPixelStorei(0x0CF3 /* GL_UNPACK_SKIP_ROWS */, 0);
            p_glPixelStorei(0x0CF4 /* GL_UNPACK_SKIP_PIXELS */, 0);
            p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, VIDEO_OVERLAY_W, VIDEO_OVERLAY_H, GL_RGBA,
                              GL_UNSIGNED_BYTE, ov);
        }
        p_glUseProgram(g_prog_ov);
        p_glUniform1i(p_glGetUniformLocation(g_prog_ov, "tex"), 0);
        p_glBindBuffer(GL_ARRAY_BUFFER, 0);
        static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
        p_glEnableVertexAttribArray(0);
        p_glEnable(GL_BLEND);
        p_glBlendEquation(GL_FUNC_ADD);
        p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        p_glDisable(GL_BLEND);
    }
    g_last_tex = tex;
    g_last_w = width;
    g_last_h = height;
    clock_gettime(CLOCK_MONOTONIC, &g_last_present);
    p_SDL_GL_SwapWindow(g_window);
    if (!g_status_only)
        pump();
}

static void upload_pixels(const void *base, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format)
{
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, g_tex);
    if (width != g_tex_w || height != g_tex_h) {
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)width, (GLsizei)height, 0,
                       GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        g_tex_w = width;
        g_tex_h = height;
    }
    /* GLES 2 has no row length, so upload row by row when padded. */
    if (format == 0) {
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (pitch == width) {
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height,
                              GL_RGBA, GL_UNSIGNED_BYTE, base);
        } else {
            for (uint32_t y = 0; y < height; y++)
                p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)y, (GLsizei)width, 1, GL_RGBA,
                                  GL_UNSIGNED_BYTE, (const uint8_t *)base + 4u * pitch * y);
        }
    }
}

static void *present_main(void *arg)
{
    (void)arg;
    if (p_SDL_GL_MakeCurrent(g_window, g_ctx2))
        fprintf(stderr, "[dcrt] video: present thread MakeCurrent failed: %s\n", p_SDL_GetError());
    const char *vs = getenv("DCRT_VSYNC");
    p_SDL_GL_SetSwapInterval((vs && vs[0] == '0') ? 0 : 1);
    for (;;) {
        pthread_mutex_lock(&g_pt_lock);
        while (!g_job.kind)
            pthread_cond_wait(&g_pt_cv, &g_pt_lock);
        g_shown = g_job;
        g_job.kind = 0;
        pthread_cond_broadcast(&g_pt_cv);
        pthread_mutex_unlock(&g_pt_lock);

        const struct PresentJob *j = &g_shown;
        pthread_mutex_lock(&g_lock);
        if (j->kind == JOB_TEXTURE) {
            p_glWaitSync(j->fence, 0, 0xFFFFFFFFFFFFFFFFull);
            p_glDeleteSync(j->fence);
            draw_and_swap(j->tex, j->width, j->height);
        } else if (j->kind == JOB_PIXELS) {
            upload_pixels(j->base, j->pitch, j->width, j->height, j->format);
            draw_and_swap(g_tex, j->width, j->height);
        } else if (g_last_tex) {
            draw_and_swap(g_last_tex, g_last_w, g_last_h);
        }
        pthread_mutex_unlock(&g_lock);
        /* The picture is read before the game may draw into it again. */
        p_glFinish();

        pthread_mutex_lock(&g_pt_lock);
        g_shown.kind = 0;
        pthread_cond_broadcast(&g_pt_cv);
        pthread_mutex_unlock(&g_pt_lock);
    }
    return NULL;
}

/* Hands a job to the present thread once the one before it is shown;
 * wait: until this one is shown too. */
static void present_submit(const struct PresentJob *job, int wait)
{
    pthread_mutex_lock(&g_pt_lock);
    while (g_job.kind || g_shown.kind)
        pthread_cond_wait(&g_pt_cv, &g_pt_lock);
    g_job = *job;
    pthread_cond_broadcast(&g_pt_cv);
    while (wait && (g_job.kind || g_shown.kind))
        pthread_cond_wait(&g_pt_cv, &g_pt_lock);
    pthread_mutex_unlock(&g_pt_lock);
}

/* Copies tex into the next present texture (game context, current).
 * Returns that texture, or 0. */
static GLuint present_copy(GLuint tex)
{
    GLint w = 0, h = 0;
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1000 /* GL_TEXTURE_WIDTH */, &w);
    p_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1001 /* GL_TEXTURE_HEIGHT */, &h);
    if (w <= 0 || h <= 0)
        return 0;
    const int i = g_pt_next;
    g_pt_next ^= 1;
    if (!g_pt_fbo[0])
        p_glGenFramebuffers(2, g_pt_fbo);
    if (!g_pt_tex[i])
        p_glGenTextures(1, &g_pt_tex[i]);
    if (w != g_pt_w[i] || h != g_pt_h[i]) {
        p_glBindTexture(GL_TEXTURE_2D, g_pt_tex[i]);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        g_pt_w[i] = w;
        g_pt_h[i] = h;
    }
    p_glBindFramebuffer(0x8CA8 /* GL_READ_FRAMEBUFFER */, g_pt_fbo[0]);
    p_glFramebufferTexture2D(0x8CA8, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    p_glBindFramebuffer(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, g_pt_fbo[1]);
    p_glFramebufferTexture2D(0x8CA9, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_pt_tex[i], 0);
    p_glDisable(GL_SCISSOR_TEST);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glFramebufferTexture2D(0x8CA8, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    p_glFramebufferTexture2D(0x8CA9, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return g_pt_tex[i];
}

static void present_thread_start(void)
{
    const char *e = getenv("DCRT_PRESENT_THREAD");
    if ((e && e[0] == '0') || !g_gles3)
        return;
    /* A GL forwarder (mugl, dcgl) runs GL in another process; keep one context. */
    if (gl_forwarder()) {
        fprintf(stderr, "[dcrt] video: no present thread (GL forwarder)\n");
        return;
    }
    const char *lib = getenv("SDL_VIDEO_EGL_DRIVER");
    void *egl = dlopen(lib ? lib : "libEGL.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (!egl)
        egl = dlopen(lib ? lib : "libEGL.so.1", RTLD_NOW);
    void *(*get_display)(void) = egl ? (void *(*)(void))dlsym(egl, "eglGetCurrentDisplay") : NULL;
    void *(*get_context)(void) = egl ? (void *(*)(void))dlsym(egl, "eglGetCurrentContext") : NULL;
    const char *(*query)(void *, int) = egl ? (const char *(*)(void *, int))dlsym(egl, "eglQueryString") : NULL;
    p_eglMakeCurrent = egl ? (unsigned (*)(void *, void *, void *, void *))dlsym(egl, "eglMakeCurrent") : NULL;
    p_glFenceSync = (void *(GL_APIENTRY *)(GLenum, GLbitfield))p_SDL_GL_GetProcAddress("glFenceSync");
    p_glWaitSync = (void (GL_APIENTRY *)(void *, GLbitfield, uint64_t))p_SDL_GL_GetProcAddress("glWaitSync");
    p_glDeleteSync = (void (GL_APIENTRY *)(void *))p_SDL_GL_GetProcAddress("glDeleteSync");
    p_glFlush = (void (GL_APIENTRY *)(void))p_SDL_GL_GetProcAddress("glFlush");
    p_glFinish = (void (GL_APIENTRY *)(void))p_SDL_GL_GetProcAddress("glFinish");
    p_glGenFramebuffers = (void (GL_APIENTRY *)(GLsizei, GLuint *))p_SDL_GL_GetProcAddress("glGenFramebuffers");
    p_glFramebufferTexture2D =
        (void (GL_APIENTRY *)(GLenum, GLenum, GLenum, GLuint, GLint))p_SDL_GL_GetProcAddress("glFramebufferTexture2D");
    p_glBlitFramebuffer = (void (GL_APIENTRY *)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield,
        GLenum))p_SDL_GL_GetProcAddress("glBlitFramebuffer");
    p_glGetTexLevelParameteriv =
        (void (GL_APIENTRY *)(GLenum, GLint, GLenum, GLint *))p_SDL_GL_GetProcAddress("glGetTexLevelParameteriv");
    if (!get_display || !get_context || !query || !p_eglMakeCurrent || !p_glFenceSync || !p_glWaitSync ||
        !p_glDeleteSync || !p_glFlush || !p_glFinish || !p_glGenFramebuffers || !p_glFramebufferTexture2D ||
        !p_glBlitFramebuffer || !p_glGetTexLevelParameteriv) {
        fprintf(stderr, "[dcrt] video: no present thread (EGL or GL functions missing)\n");
        return;
    }
    g_egl_dpy = get_display();
    g_egl_ctx = get_context();
    const char *ext = g_egl_dpy ? query(g_egl_dpy, 0x3055 /* EGL_EXTENSIONS */) : NULL;
    if (!g_egl_ctx || !ext || !strstr(ext, "EGL_KHR_surfaceless_context")) {
        fprintf(stderr, "[dcrt] video: no present thread (no surfaceless contexts)\n");
        return;
    }
    p_SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    g_ctx2 = p_SDL_GL_CreateContext(g_window);
    p_SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    p_SDL_GL_MakeCurrent(g_window, NULL);
    int ok = g_ctx2 != NULL && p_eglMakeCurrent(g_egl_dpy, NULL, NULL, g_egl_ctx);
    p_eglMakeCurrent(g_egl_dpy, NULL, NULL, NULL);
    pthread_t thread;
    if (!ok || pthread_create(&thread, NULL, present_main, NULL)) {
        fprintf(stderr, "[dcrt] video: no present thread (%s)\n", g_ctx2 ? "context setup failed" : p_SDL_GetError());
        p_SDL_GL_MakeCurrent(g_window, g_ctx);
        return;
    }
    pthread_detach(thread);
    g_pt = 1;
    fprintf(stderr, "[dcrt] video: frames are shown on their own thread\n");
}

void video_present(const void *base, uint32_t pitch, uint32_t width,
                   uint32_t height, uint32_t format)
{
    if (!g_active || !base || !width || !height)
        return;
    if (g_pt) {
        const struct PresentJob job = {JOB_PIXELS, 0, width, height, pitch, format, base, NULL};
        present_submit(&job, 1);
        return;
    }
    if (video_gl_acquire())
        return;
    pthread_mutex_lock(&g_lock);
    upload_pixels(base, pitch, width, height, format);
    draw_and_swap(g_tex, width, height);
    pthread_mutex_unlock(&g_lock);
    video_gl_release();
}

void video_present_texture(unsigned tex, uint32_t width, uint32_t height)
{
    if (!g_active || !tex || !width || !height || video_gl_acquire())
        return;
    if (g_pt) {
        struct PresentJob job = {JOB_TEXTURE, present_copy(tex), width, height, 0, 0, NULL, NULL};
        job.fence = job.tex ? p_glFenceSync(0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0) : NULL;
        p_glFlush();
        video_gl_release();
        if (job.fence)
            present_submit(&job, 0);
        return;
    }
    pthread_mutex_lock(&g_lock);
    draw_and_swap(tex, width, height);
    pthread_mutex_unlock(&g_lock);
    video_gl_release();
}

void video_present_status(const void *rgba, uint32_t width, uint32_t height)
{
    g_status_only = 1;
    video_present(rgba, width, width, height, 0);
}

void video_set_hooks(VideoInputHook input, VideoOverlayHook overlay)
{
    pthread_mutex_lock(&g_lock);
    g_input_hook = input;
    g_overlay_hook = overlay;
    pthread_mutex_unlock(&g_lock);
}

void video_refresh_if_idle(unsigned ms)
{
    if (!g_active || !g_last_tex)
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t el = (int64_t)(now.tv_sec - g_last_present.tv_sec) * 1000 +
                 (now.tv_nsec - g_last_present.tv_nsec) / 1000000;
    if (el < (int64_t)ms) {
        /* Still read the controller for the overlay. */
        pthread_mutex_lock(&g_lock);
        pump();
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (g_pt) {
        const struct PresentJob job = {JOB_REFRESH, 0, 0, 0, 0, 0, NULL, NULL};
        present_submit(&job, 1);
        return;
    }
    if (video_gl_acquire())
        return;
    pthread_mutex_lock(&g_lock);
    draw_and_swap(g_last_tex, g_last_w, g_last_h);
    pthread_mutex_unlock(&g_lock);
    video_gl_release();
}
