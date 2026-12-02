/* SPDX-License-Identifier: GPL-3.0-or-later
 * dcrt: Dragon's Crown Vita runtime, phase 1.
 *   dcrt [--run] <eboot.bin>
 * Without --run it maps the executable, binds imports and reports. With --run
 * it calls module_start; every system call the game makes is logged until
 * real implementations replace the stubs.
 */
#define _GNU_SOURCE
#include <sys/utsname.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "savemgr.h"
#include "guest_patch.h"
#include "hle.h"
#include "loader.h"
#include "vita_elf.h"

void dcrt_perf_summary(const char *why);

static int g_crash_dump;

/* Hex dump of [p, p+len) as 16-byte lines tagged with their address. */
static void dump_mem(const char *tag, unsigned long addr, unsigned long len)
{
    char buf[128];
    for (unsigned long a = addr; a < addr + len; a += 16) {
        const unsigned char *p = (const unsigned char *)a;
        int n = snprintf(buf, sizeof(buf), "[dcrt] %s %08lx:", tag, a);
        for (int i = 0; i < 16 && n > 0 && n < (int)sizeof(buf) - 4; i++)
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %02x", p[i]);
        if (n > 0 && n < (int)sizeof(buf) - 1) {
            buf[n++] = '\n';
            (void)!write(2, buf, (size_t)n);
        }
    }
}

/* Dumps 32 bytes at each register that points at readable memory. write()
 * to /dev/null fails with EFAULT instead of faulting, which makes it a safe
 * probe inside a signal handler. */
static int g_null_fd = -1;

static void dump_reg_targets(const mcontext_t *mc)
{
    const unsigned long r[13] = {mc->arm_r0, mc->arm_r1, mc->arm_r2,
                                 mc->arm_r3, mc->arm_r4, mc->arm_r5,
                                 mc->arm_r6, mc->arm_r7, mc->arm_r8,
                                 mc->arm_r9, mc->arm_r10, mc->arm_fp,
                                 mc->arm_ip};
    char tag[8];
    for (int i = 0; i < 13; i++) {
        if (r[i] < 0x10000 || g_null_fd < 0)
            continue;
        if (write(g_null_fd, (const void *)r[i], 32) != 32)
            continue;
        snprintf(tag, sizeof(tag), "*r%d", i);
        dump_mem(tag, r[i], 32);
    }
}

/* Prints where the game faulted, so a crash on the device can be traced
 * back to an address in the loaded image (0x81000000 + offset). With
 * DCRT_CRASH_DUMP=1 it also dumps the code before pc and the stack. */
static void on_fault(int sig, siginfo_t *si, void *ctx)
{
    const ucontext_t *uc = ctx;
    const mcontext_t *mc = &uc->uc_mcontext;
    int thumb = (mc->arm_cpsr >> 5) & 1;
    char buf[320];
    int n = snprintf(buf, sizeof(buf),
                     "[dcrt] signal %d (%s) pc=%#lx mode=%s lr=%#lx sp=%#lx "
                     "fault_addr=%#lx r0=%#lx r1=%#lx r2=%#lx r3=%#lx r12=%#lx\n",
                     sig, strsignal(sig), mc->arm_pc, thumb ? "thumb" : "arm",
                     mc->arm_lr, mc->arm_sp, (unsigned long)si->si_addr,
                     mc->arm_r0, mc->arm_r1, mc->arm_r2, mc->arm_r3, mc->arm_ip);
    if (n > 0)
        (void)!write(2, buf, (size_t)n);
    n = snprintf(buf, sizeof(buf),
                 "[dcrt] r4=%#lx r5=%#lx r6=%#lx r7=%#lx r8=%#lx r9=%#lx "
                 "r10=%#lx r11=%#lx\n",
                 mc->arm_r4, mc->arm_r5, mc->arm_r6, mc->arm_r7, mc->arm_r8,
                 mc->arm_r9, mc->arm_r10, mc->arm_fp);
    if (n > 0)
        (void)!write(2, buf, (size_t)n);
    /* Outside the game image: name the library and symbol for pc and lr,
     * and list return addresses into the game found on the stack. */
    if (mc->arm_pc < 0x81000000ul || mc->arm_pc >= 0x82000000ul) {
        const unsigned long where[2] = { mc->arm_pc, mc->arm_lr };
        for (int k = 0; k < 2; k++) {
            Dl_info di;
            if (dladdr((void *)where[k], &di) && di.dli_fname) {
                n = snprintf(buf, sizeof(buf), "[dcrt] %s %#lx is in %s (base %p) %s+%#lx\n", k ? "lr" : "pc",
                             where[k], di.dli_fname, di.dli_fbase, di.dli_sname ? di.dli_sname : "?",
                             di.dli_saddr ? where[k] - (unsigned long)di.dli_saddr : 0ul);
                if (n > 0)
                    (void)!write(2, buf, (size_t)n);
            }
        }
        const unsigned long *sp = (const unsigned long *)(mc->arm_sp & ~3ul);
        int found = 0;
        for (int i = 0; i < 1024 && found < 12; i++) {
            const unsigned long v = sp[i];
            if (v >= 0x81000000ul && v < 0x82000000ul) {
                n = snprintf(buf, sizeof(buf), "[dcrt] stack +%#x: game address %#lx (image offset %#lx)\n",
                             i * 4, v, (v & ~1ul) - 0x81000000ul);
                if (n > 0)
                    (void)!write(2, buf, (size_t)n);
                found++;
            }
        }
    }
    if (mc->arm_pc >= 0x81000000ul && mc->arm_pc < 0x82000000ul) {
        const unsigned char *p = (const unsigned char *)(mc->arm_pc & ~1ul);
        n = snprintf(buf, sizeof(buf),
                     "[dcrt] code at pc: %02x%02x %02x%02x %02x%02x %02x%02x "
                     "(image offset %#lx)\n",
                     p[1], p[0], p[3], p[2], p[5], p[4], p[7], p[6],
                     (mc->arm_pc & ~1ul) - 0x81000000ul);
        if (n > 0)
            (void)!write(2, buf, (size_t)n);
        if (g_crash_dump) {
            unsigned long pc = mc->arm_pc & ~15ul;
            dump_mem("code", pc - 0x200, 0x240);
            if (mc->arm_lr >= 0x81000000ul && mc->arm_lr < 0x82000000ul) {
                unsigned long lr = mc->arm_lr & ~15ul;
                dump_mem("caller code", lr - 0x180, 0x1a0);
            }
        }
    }
    {
        extern void dc_dump_recent_calls(void);
        n = snprintf(buf, sizeof(buf), "[dcrt] crashing thread %ld\n", (long)syscall(SYS_gettid));
        if (n > 0)
            (void)!write(2, buf, (size_t)n);
        dc_dump_recent_calls();
    }
    /* DCRT_PEEK=addr,addr...: print the C strings at those addresses. */
    {
        const char *pk = getenv("DCRT_PEEK");
        while (pk && *pk) {
            char *end;
            unsigned long a = strtoul(pk, &end, 16);
            if (end == pk)
                break;
            if (a >= 0x81000000ul && a < 0x82000000ul) {
                const char *str = (const char *)a;
                size_t len = strnlen(str, 200);
                n = snprintf(buf, sizeof(buf), "[dcrt] peek %#lx: \"%.*s\"\n", a, (int)len, str);
                if (n > 0)
                    (void)!write(2, buf, (size_t)n);
            }
            pk = *end ? end + 1 : end;
        }
    }
    /* DCRT_PEEK_RANGE=start,len: every printable string of 4+ chars in
     * that part of the game image, with its address. */
    {
        const char *pr = getenv("DCRT_PEEK_RANGE");
        if (pr) {
            char *end;
            unsigned long a = strtoul(pr, &end, 16), len = *end ? strtoul(end + 1, NULL, 16) : 0;
            if (a >= 0x81000000ul && a + len <= 0x82000000ul && len <= 0x10000) {
                const unsigned char *p = (const unsigned char *)a;
                unsigned long i = 0;
                while (i < len) {
                    unsigned long j = i;
                    while (j < len && p[j] >= 0x20 && p[j] < 0x7f)
                        j++;
                    if (j - i >= 4 && (j == len || p[j] == 0)) {
                        n = snprintf(buf, sizeof(buf), "[dcrt] str %#lx: \"%.*s\"\n", a + i, (int)(j - i > 200 ? 200 : j - i),
                                     (const char *)p + i);
                        if (n > 0)
                            (void)!write(2, buf, (size_t)n);
                    }
                    i = j + 1;
                }
            }
        }
    }
    /* DCRT_DUMP=addr:len,addr:len: hex dump of those parts of the game
     * image (code to disassemble while debugging). */
    {
        const char *dp = getenv("DCRT_DUMP");
        while (dp && *dp) {
            char *end;
            unsigned long a = strtoul(dp, &end, 16), len = 0x100;
            if (end == dp)
                break;
            if (*end == ':')
                len = strtoul(end + 1, &end, 16);
            if (a >= 0x81000000ul && a + len <= 0x82000000ul && len <= 0x1000)
                dump_mem("code", a & ~15ul, len);
            dp = *end ? end + 1 : end;
        }
    }
    if (g_crash_dump) {
        dump_reg_targets(mc);
        if (mc->arm_sp)
            dump_mem("stack", mc->arm_sp & ~15ul, 0x100);
    }
    dcrt_perf_summary("crash");
    _exit(128 + sig);
}

static void install_fault_handlers(void)
{
    const char *d = getenv("DCRT_CRASH_DUMP");
    g_crash_dump = d && *d == '1';
    if (g_crash_dump)
        g_null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
}

/* Libraries loaded later (the GL driver, SDL) may put their own SIGSEGV
 * handler in front of ours; it re-raises the signal, and the report then
 * shows that raise instead of the real fault. Called again once video is up:
 * names any handler it replaces and puts ours back. */
static void on_quit_signal(int sig)
{
    static const char msg[] = "[dcrt] quit signal\n";
    (void)!write(2, msg, sizeof(msg) - 1);
    /* Not async-signal-safe, but the process ends right after; a summary
     * is worth the small risk. */
    dcrt_perf_summary(sig == SIGTERM ? "SIGTERM" : "SIGINT");
    _exit(sig == SIGTERM ? 0 : 128 + sig);
}

void dc_reinstall_fault_handlers(const char *when)
{
    static const int sigs[] = { SIGILL, SIGSEGV, SIGBUS, SIGTRAP };
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        struct sigaction old;
        if (sigaction(sigs[i], NULL, &old))
            continue;
        void *h = (old.sa_flags & SA_SIGINFO) ? (void *)old.sa_sigaction : (void *)old.sa_handler;
        if (h == (void *)on_fault)
            continue;
        Dl_info di;
        const char *lib = "?", *sym = "?";
        if (h && h != (void *)SIG_DFL && h != (void *)SIG_IGN && dladdr(h, &di)) {
            lib = di.dli_fname ? di.dli_fname : "?";
            sym = di.dli_sname ? di.dli_sname : "?";
        }
        fprintf(stderr, "[dcrt] %s: signal %d handler %p (%s %s) replaced by dcrt's\n", when, sigs[i], h, lib, sym);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO;
        sigaction(sigs[i], &sa, NULL);
    }
    /* SIGTERM/SIGINT (a launcher or timeout stopping the game): leave at
     * once. SDL's own handler only queues a quit event, which is not read
     * while a frame is stuck, and exit() hung in library cleanup. */
    signal(SIGTERM, on_quit_signal);
    signal(SIGINT, on_quit_signal);
}

#ifndef DCRT_VERSION
#define DCRT_VERSION "unknown"
#endif

/* One block at startup with what a bug report needs. */
static void print_system_info(void)
{
    char model[128] = "?";
    FILE *f = fopen("/proc/device-tree/model", "r");
    if (f) {
        size_t n = fread(model, 1, sizeof(model) - 1, f);
        model[n] = 0;
        fclose(f);
    }
    struct utsname u;
    if (uname(&u))
        memset(&u, 0, sizeof(u));
    long total = -1, avail = -1;
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "MemTotal:", 9))
                total = atol(line + 9);
            else if (!strncmp(line, "MemAvailable:", 13))
                avail = atol(line + 13);
        }
        fclose(f);
    }
    fprintf(stderr, "[dcrt] build %s\n", DCRT_VERSION);
    fprintf(stderr, "[dcrt] system: %s; kernel %s %s; %ld CPUs; RAM %ld MB, %ld MB available\n", model,
            u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN), total / 1024, avail / 1024);
}

/* settings.txt in the current (port) folder: each line key=value, # starts
 * a comment. The keys map to the DCRT_* variables, which win when set. A
 * missing file is created with the defaults. */
static void load_settings(void)
{
    FILE *f = fopen("settings.txt", "r");
    if (!f) {
        f = fopen("settings.txt", "w");
        if (f) {
            fputs("# performance=1: lower render resolution, faster (default)\n"
                  "# performance=0: sharper, slower\n"
                  "performance=1\n", f);
            fclose(f);
        }
        return;
    }
    static const struct { const char *key, *env; } map[] = {
        {"performance", "DCRT_PERFORMANCE"}, {"egl_check", "DCRT_EGL_CHECK"},
        {"language", "DCRT_LANG"},           {"trace_input", "DCRT_TRACE_INPUT"},
        {"audio_buffer", "DCRT_AUDIO_SAMPLES"},
    };
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        const char *v = eq + 1;
        if (!*v)
            continue;
        fprintf(stderr, "[dcrt] settings: %s=%s\n", line, v);
        if (!strcmp(line, "audio_dump")) {
            if (v[0] == '1')
                setenv("DCRT_AUDIO_DUMP", "audio.wav", 0);
            continue;
        }
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
            if (strcmp(line, map[i].key))
                continue;
            /* Flags are only set when on: an empty DCRT_TRACE_INPUT counts as set. */
            if (!strcmp(map[i].key, "trace_input") || !strcmp(map[i].key, "egl_check")) {
                if (v[0] == '1')
                    setenv(map[i].env, "1", 0);
            } else {
                setenv(map[i].env, v, 0);
            }
        }
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    install_fault_handlers();
    print_system_info();
    int run = 0;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--run") == 0)
            run = 1;
        else
            path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "usage: %s [--run] <eboot.bin>\n", argv[0]);
        return 2;
    }
    VitaModule m;
    char err[256];
    if (vita_module_load_file(path, &m, err, sizeof(err))) {
        fprintf(stderr, "[dcrt] %s\n", err);
        return 1;
    }
    hle_register_all();
    LoadedModule lm;
    if (loader_map(&m, &lm, err, sizeof(err))) {
        fprintf(stderr, "[dcrt] %s\n", err);
        return 1;
    }
    printf("[dcrt] mapped %s at %#x (+%#x), imports bound=%u stubbed=%u, "
           "variables bound=%u missing=%u\n",
           m.module_name, lm.base, lm.size, lm.bound, lm.stubbed, lm.vars_bound,
           lm.vars_missing);
    if (!run)
        return 0;
    load_settings();
    guest_patch_install(lm.base, lm.size);
    savemgr_init(); /* import from save-import/, check the save */
    printf("[dcrt] calling module_start at %#x\n", m.module_start);
    fflush(stdout);
    int rc = loader_call_start(&m, 0, NULL);
    printf("[dcrt] module_start returned %d\n", rc);
    return 0;
}
