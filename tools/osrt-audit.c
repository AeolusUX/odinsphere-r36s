/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "osrt/elf.h"
#include "osrt/hle.h"
#include "osrt/loader.h"
#include "osrt/module.h"

#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef OSRT_DCRT_GXM
int osrt_cache_notice(void);
#endif

#ifndef OSRT_VERSION
#define OSRT_VERSION "unknown"
#endif

/* settings.txt in the current (port) folder, adapted from dcrt's main.c
 * (GPL-3.0-or-later): each line key=value, # starts a comment. The keys map
 * to the DCRT_* variables of the dcrt renderer and audio, which win when
 * already set. A missing file is made with the notes below and the
 * defaults; an older file gets the notes on top, its key=value lines kept. */
static const char settings_help[] =
    "# Odin Sphere settings: one key=value per line. Lines starting with # are notes.\n"
    "#\n"
    "# performance=1          lower render resolution, faster (default)\n"
    "# performance=0          sharper picture, slower\n"
    "# background_textures=0  only big textures load in the background (default)\n"
    "# background_textures=1  every texture in the texture cache loads in the background:\n"
    "#                        fewer stutters when a new scene or area appears, but a\n"
    "#                        sprite can show up a frame or two late\n"
    "# audio_buffer=2048      bigger sound buffer if the sound crackles (or 4096)\n"
    "#\n"
    "# For bug reports: egl_check=1, trace_input=1, audio_dump=1 (see README.md)\n";

static void write_settings_help(FILE *in)
{
    FILE *out = fopen("settings.txt.tmp", "w");
    if (!out)
        return;
    fputs(settings_help, out);
    int kept = 0;
    char line[256];
    while (in && fgets(line, sizeof line, in)) {
        if (line[0] == '#' || !strchr(line, '='))
            continue;
        fputs(line, out);
        if (!strchr(line, '\n'))
            fputc('\n', out);
        kept++;
    }
    if (!kept)
        fputs("performance=1\n", out);
    if (fclose(out) == 0)
        rename("settings.txt.tmp", "settings.txt");
}

static void load_settings(void)
{
    FILE *f = fopen("settings.txt", "r");
    if (!f) {
        write_settings_help(NULL);
        f = fopen("settings.txt", "r");
        if (!f)
            return;
    }
    {
        /* Put the current notes back on top of an older file. */
        char line[256];
        int has_help = 0;
        while (fgets(line, sizeof line, f))
            if (strstr(line, "background_textures=1  every texture"))
                has_help = 1;
        rewind(f);
        if (!has_help) {
            write_settings_help(f);
            fclose(f);
            f = fopen("settings.txt", "r");
            if (!f)
                return;
        }
    }
    static const struct { const char *key, *env; } map[] = {
        {"performance", "DCRT_PERFORMANCE"}, {"egl_check", "DCRT_EGL_CHECK"},
        {"trace_input", "DCRT_TRACE_INPUT"}, {"audio_buffer", "DCRT_AUDIO_SAMPLES"},
        {"background_textures", "DCRT_ASYNC_ETC2_ALL"},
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
        fprintf(stderr, "[osrt] settings: %s=%s\n", line, v);
        if (!strcmp(line, "audio_dump")) {
            if (v[0] == '1')
                setenv("DCRT_AUDIO_DUMP", "audio.wav", 0);
            continue;
        }
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
            if (strcmp(line, map[i].key))
                continue;
            /* Flags are only set when on: an empty variable counts as set. */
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

#define PT_LOAD 1u
#define PT_SCE_RELA 0x60000000u

static unsigned read_code_count[256];
static unsigned write_code_count[256];

#define OSRT_PROBE_RETURN 0x13579bdf
#define SCE_LIBC_MEMSET_NID 0x6DC1F0D8u
#define SCE_LIBC_SNPRINTF_NID 0xA1BFF606u

static int32_t import_probe(void)
{
    return OSRT_PROBE_RETURN;
}

static uint32_t import_probe_variable;

static int resolve_probe(uint32_t library_nid, uint32_t import_nid,
                         int is_variable, uintptr_t *address, void *userdata)
{
    (void)library_nid;
    (void)import_nid;
    (void)userdata;
    *address = is_variable ? (uintptr_t)&import_probe_variable :
                             (uintptr_t)&import_probe;
    return 0;
}

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint8_t *mapped_address(const OsrtElf *elf,
                               const OsrtLoadedImage *loaded,
                               uint32_t guest_address, size_t length)
{
    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *segment = &elf->segments[i];
        uint32_t offset;
        if (segment->type != PT_LOAD || !loaded->segment_addresses[i] ||
            guest_address < segment->vaddr)
            continue;
        offset = guest_address - segment->vaddr;
        if (offset <= segment->memsz && length <= segment->memsz - offset)
            return (uint8_t *)(uintptr_t)loaded->segment_addresses[i] + offset;
    }
    return NULL;
}

static int audit_relocations(const OsrtElf *elf, unsigned segment_index)
{
    const OsrtSegment *relocations = &elf->segments[segment_index];
    size_t offset = 0;
    unsigned records = 0, short_records = 0, long_records = 0;
    unsigned bad_targets = 0, paired = 0;

    while (offset < relocations->filesz) {
        uint32_t first;
        unsigned format, patch_segment, code, companion = 0;
        uint32_t patch_offset;
        const OsrtSegment *target;

        if (relocations->filesz - offset < 4)
            return -1;
        first = word(relocations->bytes + offset);
        format = first & 15;
        patch_segment = (first >> 16) & 15;
        code = (first >> 8) & 255;
        if (patch_segment >= elf->segment_count)
            return -1;
        target = &elf->segments[patch_segment];

        if (format == 0) {
            if (relocations->filesz - offset < 12)
                return -1;
            patch_offset = word(relocations->bytes + offset + 8);
            companion = (first >> 20) & 255;
            offset += 12;
            long_records++;
        } else if (format == 1) {
            if (relocations->filesz - offset < 8)
                return -1;
            /* Vita3K's current loader decodes the short offset as ten high
             * bits plus twelve low bits; this matches the target's ranges. */
            patch_offset = ((word(relocations->bytes + offset + 4) & 0x3ffu)
                            << 12) | ((first >> 20) & 0xfffu);
            offset += 8;
            short_records++;
        } else {
            return -1;
        }

        if (target->type != PT_LOAD || !target->bytes ||
            patch_offset > target->memsz || target->memsz - patch_offset < 4)
            bad_targets++;
        read_code_count[code]++;
        if (companion) {
            write_code_count[companion]++;
            paired++;
        }
        records++;
    }

    printf("PT_SCE_RELA segment %u: %u records (%u long, %u short), "
           "%u paired records, invalid patch targets %u\n",
           segment_index, records, long_records, short_records, paired,
           bad_targets);
    return bad_targets ? -1 : 0;
}

static int read_self(const char *path, OsrtElf *elf,
                     char *error, size_t error_size)
{
    return osrt_elf_parse_self_file(path, elf, error, error_size);
}

static int inspect_file(const char *path, int map_and_relocate,
                        int list_imports, int list_import_entries,
                        int list_exports, int inspect_stub_bytes, int bind_probe,
                        int bind_libc_probe)
{
    OsrtElf elf;
    char error[256];
    int status = 0;

    if (read_self(path, &elf, error, sizeof(error))) {
        fprintf(stderr, "%s: %s\n", path, error);
        return 1;
    }
    printf("%s: ELF type %#x, %u program segments\n", path, elf.type,
           elf.segment_count);
    printf("module=%s start=%#x stop=%#x export_libraries=%u "
           "import_libraries=%u\n", elf.module_name, elf.module_start,
           elf.module_stop, elf.export_count, elf.import_count);
    if (list_exports) {
        for (uint32_t i = 0; i < elf.export_count; i++) {
            const OsrtExportLibrary *lib = &elf.exports[i];
            printf("export %s nid=%08X functions=%u variables=%u\n",
                   lib->name, lib->library_nid, lib->function_count,
                   lib->variable_count);
        }
    }
    if (list_imports) {
        for (uint32_t i = 0; i < elf.import_count; i++) {
            const OsrtImportLibrary *lib = &elf.imports[i];
            printf("import %s nid=%08X functions=%u variables=%u\n",
                   lib->name, lib->library_nid, lib->function_count,
                   lib->variable_count);
            if (list_import_entries) {
                for (uint32_t j = 0; j < lib->function_count; j++)
                    printf("  function nid=%08X stub=%08X\n",
                           lib->function_nids[j], lib->function_entries[j]);
                for (uint32_t j = 0; j < lib->variable_count; j++)
                    printf("  variable nid=%08X slot=%08X\n",
                           lib->variable_nids[j], lib->variable_entries[j]);
            }
        }
    }
    if (!list_exports) {
        for (unsigned i = 0; i < elf.segment_count; i++) {
            const OsrtSegment *segment = &elf.segments[i];
            printf("segment %u type=%#x vaddr=%#x filesz=%#x memsz=%#x flags=%#x\n",
                   i, segment->type, segment->vaddr, segment->filesz,
                   segment->memsz, segment->flags);
            if (segment->type == PT_SCE_RELA &&
                audit_relocations(&elf, i) != 0)
                status = 1;
        }
        for (unsigned i = 0; i < 256; i++) {
            if (read_code_count[i] || write_code_count[i])
                printf("relocation code %u: primary=%u companion=%u\n", i,
                       read_code_count[i], write_code_count[i]);
        }
    }
    if (map_and_relocate || inspect_stub_bytes || bind_probe ||
        bind_libc_probe) {
        OsrtLoadedImage loaded;
        if (osrt_elf_load_relocated(&elf, &loaded, error, sizeof(error))) {
            fprintf(stderr, "%s: mapping/relocation failed: %s\n", path,
                    error);
            status = 1;
        } else {
            printf("mapped guest image at %#x (%zu bytes); applied %u "
                   "relocation records\n",
                   (uint32_t)(uintptr_t)loaded.mapping, loaded.mapping_size,
                   loaded.relocation_records);
            if (inspect_stub_bytes) {
                unsigned shown = 0;
                for (uint32_t i = 0; i < elf.import_count && shown < 12; i++) {
                    const OsrtImportLibrary *lib = &elf.imports[i];
                    for (uint32_t j = 0; j < lib->function_count && shown < 12;
                         j++) {
                        uint8_t *stub = mapped_address(&elf, &loaded,
                                                      lib->function_entries[j],
                                                      12);
                        if (!stub) {
                            fprintf(stderr,
                                    "stub address %#x is outside mapped segments\n",
                                    lib->function_entries[j]);
                            status = 1;
                            continue;
                        }
                        printf("stub %s:%08X at %#x bytes=",
                               lib->name, lib->function_nids[j],
                               lib->function_entries[j]);
                        for (unsigned k = 0; k < 12; k++)
                            printf("%02X%s", stub[k], k == 11 ? "" : " ");
                        putchar('\n');
                        shown++;
                    }
                }
            }
            if (bind_probe || bind_libc_probe) {
                OsrtImportStats stats;
                uint8_t *stub = NULL;
                uint8_t *snprintf_stub = NULL;
                for (uint32_t i = 0; i < elf.import_count; i++) {
                    const OsrtImportLibrary *lib = &elf.imports[i];
                    for (uint32_t j = 0; j < lib->function_count; j++) {
                        if (!bind_libc_probe) {
                            if (!stub)
                                stub = mapped_address(
                                    &elf, &loaded, lib->function_entries[j], 12);
                            break;
                        }
                        if (lib->library_nid == 0xBE43BB07u) {
                            if (lib->function_nids[j] == SCE_LIBC_MEMSET_NID)
                                stub = mapped_address(&elf, &loaded,
                                                      lib->function_entries[j],
                                                      12);
                            if (lib->function_nids[j] == SCE_LIBC_SNPRINTF_NID)
                                snprintf_stub = mapped_address(
                                    &elf, &loaded, lib->function_entries[j], 12);
                        }
                    }
                    if (stub && !bind_libc_probe)
                        break;
                }
                OsrtImportResolver resolver = bind_libc_probe ?
                                              osrt_hle_resolve_core :
                                              resolve_probe;
                if (osrt_elf_bind_imports(&elf, &loaded, resolver, NULL,
                                          &stats, error, sizeof(error))) {
                    fprintf(stderr, "%s: import bind probe failed: %s\n",
                            path, error);
                    status = 1;
                } else if (!stub) {
                    fprintf(stderr, "%s: no function import stub to probe\n",
                            path);
                    status = 1;
                } else if (bind_libc_probe && !snprintf_stub) {
                    fprintf(stderr, "%s: no SceLibc snprintf stub to probe\n",
                            path);
                    status = 1;
                } else {
                    unsigned checked_variables = 0;
                    if (!bind_libc_probe) {
                        for (uint32_t i = 0; i < elf.import_count; i++) {
                            const OsrtImportLibrary *lib = &elf.imports[i];
                            for (uint32_t j = 0; j < lib->variable_count; j++) {
                                if (osrt_elf_verify_variable_import(&elf, &loaded,
                                        lib->variable_entries[j],
                                        (uint32_t)(uintptr_t)&import_probe_variable,
                                        error, sizeof(error))) {
                                    fprintf(stderr, "variable import check failed: %s\n", error);
                                    status = 1;
                                } else {
                                    checked_variables++;
                                }
                            }
                        }
                    }
                    if (bind_libc_probe) {
                        void *(*function)(void *, int, size_t) =
                            (void *(*)(void *, int, size_t))(uintptr_t)stub;
                        uint8_t buffer[16];
                        int (*format_function)(char *, size_t, const char *, ...) =
                            (int (*)(char *, size_t, const char *, ...))
                                (uintptr_t)snprintf_stub;
                        char formatted[16];
                        int formatted_length;
                        memset(buffer, 0, sizeof(buffer));
                        function(buffer, 0x5a, sizeof(buffer));
                        formatted_length = format_function(
                            formatted, sizeof(formatted), "%s:%d", "osrt", 42);
                        printf("libc probe bound %u functions, %u variables; "
                               "%u unresolved; memset %s, snprintf %s\n",
                               stats.functions_bound, stats.variables_bound,
                               stats.unresolved,
                               buffer[0] == 0x5a && buffer[15] == 0x5a ? "ok" :
                               "failed",
                               formatted_length == 7 &&
                                   strcmp(formatted, "osrt:42") == 0 ? "ok" :
                                   "failed");
                        if (buffer[0] != 0x5a || buffer[15] != 0x5a)
                            status = 1;
                        if (!snprintf_stub || formatted_length != 7 ||
                            strcmp(formatted, "osrt:42") != 0)
                            status = 1;
                    } else {
                        int32_t (*function)(void) =
                            (int32_t (*)(void))(uintptr_t)stub;
                        int32_t actual = function();
                        printf("probe bound %u functions, %u variables; "
                               "%u unresolved; first call returned %#x; "
                               "verified %u variable imports\n",
                               stats.functions_bound, stats.variables_bound,
                               stats.unresolved, (uint32_t)actual,
                               checked_variables);
                        if (actual != OSRT_PROBE_RETURN)
                            status = 1;
                    }
                }
            }
            osrt_elf_unload(&loaded);
        }
    }
    osrt_elf_free(&elf);
    return status;
}

static int module_bind_probe(const char *main_path, const char *module_path)
{
    OsrtElf main_elf = {0}, module_elf = {0};
    OsrtLoadedImage main_loaded = {0}, module_loaded = {0};
    OsrtModuleView modules[1];
    OsrtModuleResolver resolver;
    OsrtImportStats stats;
    char error[256];
    uint8_t *stub = NULL;
    uintptr_t target, module_start;
    uint8_t scratch[32];
    int status = 0;

    if (read_self(main_path, &main_elf, error, sizeof(error))) {
        fprintf(stderr, "%s: %s\n", main_path, error);
        return 1;
    }
    if (read_self(module_path, &module_elf, error, sizeof(error))) {
        fprintf(stderr, "%s: %s\n", module_path, error);
        osrt_elf_free(&main_elf);
        return 1;
    }
    if (osrt_elf_load_relocated(&main_elf, &main_loaded, error, sizeof(error))) {
        fprintf(stderr, "%s: %s\n", main_path, error);
        status = 1;
        goto done;
    }
    if (osrt_elf_load_relocated(&module_elf, &module_loaded,
                                error, sizeof(error))) {
        fprintf(stderr, "%s: %s\n", module_path, error);
        status = 1;
        goto done;
    }
    modules[0].elf = &module_elf;
    modules[0].loaded = &module_loaded;
    resolver.modules = modules;
    resolver.module_count = 1;
    resolver.fallback = osrt_hle_resolve_core;
    resolver.fallback_userdata = NULL;
    if (osrt_elf_bind_imports(&main_elf, &main_loaded,
                              osrt_module_resolve_import, &resolver,
                              &stats, error, sizeof(error))) {
        fprintf(stderr, "module binding failed: %s\n", error);
        status = 1;
        goto done;
    }
    for (uint32_t i = 0; i < main_elf.import_count && !stub; i++) {
        const OsrtImportLibrary *lib = &main_elf.imports[i];
        if (lib->library_nid != 0xBE43BB07u)
            continue;
        for (uint32_t j = 0; j < lib->function_count; j++) {
            if (lib->function_nids[j] == SCE_LIBC_MEMSET_NID) {
                stub = mapped_address(&main_elf, &main_loaded,
                                      lib->function_entries[j], 12);
                break;
            }
        }
    }
    if (!stub || word(stub) != 0xe51ff004u) {
        fprintf(stderr, "module resolver did not bind the SceLibc memset stub\n");
        status = 1;
        goto done;
    }
    target = word(stub + 4);
    module_start = (uintptr_t)module_loaded.mapping;
    memset(scratch, 0, sizeof(scratch));
    {
        void *(*memset_function)(void *, int, size_t) =
            (void *(*)(void *, int, size_t))(uintptr_t)stub;
        memset_function(scratch, 0x6b, sizeof(scratch));
    }
    printf("module resolver loaded %s beside %s: functions=%u variables=%u "
           "unresolved=%u; memset target=%#x in provider image=%s; "
           "Thumb call=%s\n",
           module_elf.module_name, main_elf.module_name,
           stats.functions_bound, stats.variables_bound, stats.unresolved,
           (uint32_t)target,
           target >= module_start && target - module_start <
                    module_loaded.mapping_size ? "yes" : "no",
           scratch[0] == 0x6b && scratch[31] == 0x6b ? "ok" : "failed");
    if (target < module_start || target - module_start >=
                                  module_loaded.mapping_size)
        status = 1;
    if (scratch[0] != 0x6b || scratch[31] != 0x6b)
        status = 1;

done:
    osrt_elf_unload(&module_loaded);
    osrt_elf_unload(&main_loaded);
    osrt_elf_free(&module_elf);
    osrt_elf_free(&main_elf);
    return status;
}

static int module_set_audit(const char *const *paths, size_t count,
                            int list_missing)
{
    OsrtModuleSet set;
    char error[256];
    unsigned functions = 0, variables = 0, unresolved = 0;

    if (osrt_module_set_load(paths, count, osrt_hle_resolve_core, NULL,
                             &set, error, sizeof(error))) {
        fprintf(stderr, "module set load failed: %s\n", error);
        return 1;
    }
    for (size_t i = 0; i < set.count; i++) {
        const OsrtLoadedModule *module = &set.items[i];
        printf("loaded %s exports=%u imports=%u bound_functions=%u "
               "bound_variables=%u unresolved=%u start=%#x\n",
               module->elf.module_name, module->elf.export_count,
               module->elf.import_count, module->imports.functions_bound,
               module->imports.variables_bound, module->imports.unresolved,
               module->elf.module_start);
        if (list_missing && module->imports.unresolved) {
            unsigned shown = 0;
            for (uint32_t j = 0; j < module->elf.import_count && shown < 12;
                 j++) {
                const OsrtImportLibrary *lib = &module->elf.imports[j];
                for (uint32_t k = 0; k < lib->function_count && shown < 12; k++) {
                    uintptr_t target;
                    if (osrt_module_resolve_import(lib->library_nid,
                            lib->function_nids[k], 0, &target,
                            &set.resolver) > 0) {
                        printf("  missing function %s:%08X\n", lib->name,
                               lib->function_nids[k]);
                        shown++;
                    }
                }
                for (uint32_t k = 0; k < lib->variable_count && shown < 12; k++) {
                    uintptr_t target;
                    if (osrt_module_resolve_import(lib->library_nid,
                            lib->variable_nids[k], 1, &target,
                            &set.resolver) > 0) {
                        printf("  missing variable %s:%08X\n", lib->name,
                               lib->variable_nids[k]);
                        shown++;
                    }
                }
            }
            if (module->imports.unresolved > shown)
                printf("  ... %u additional unresolved imports\n",
                       module->imports.unresolved - shown);
        }
        functions += module->imports.functions_bound;
        variables += module->imports.variables_bound;
        unresolved += module->imports.unresolved;
    }
    printf("module set mapped=%zu bound_functions=%u bound_variables=%u "
           "unresolved=%u; no module_start invoked\n",
           set.count, functions, variables, unresolved);
    osrt_module_set_unload(&set);
    return 0;
}

#if defined(__arm__)
typedef struct {
    uintptr_t pc;
    char message[192];
    size_t length;
} MissingFunction;

static MissingFunction *missing_functions;
static size_t missing_count;
static int fault_trace_enabled;

static void trace_fault(int signal_number, siginfo_t *info, void *context)
{
    const ucontext_t *registers = context;
    uintptr_t pc = registers->uc_mcontext.arm_pc;
    const char digits[] = "0123456789abcdef";
    char message[] = "startup fault PC=0x00000000 LR=0x00000000 address=0x00000000"
                     " R0=0x00000000 R1=0x00000000 R2=0x00000000 R3=0x00000000\n";
    uintptr_t values[] = {pc, registers->uc_mcontext.arm_lr,
                          (uintptr_t)info->si_addr, registers->uc_mcontext.arm_r0,
                          registers->uc_mcontext.arm_r1, registers->uc_mcontext.arm_r2,
                          registers->uc_mcontext.arm_r3};
    const size_t offsets[] = {19, 33, 52, 66, 80, 94, 108};
    if (signal_number == SIGILL) {
        for (size_t i = 0; i < missing_count; i++) {
            if (missing_functions[i].pc == pc) {
                (void)write(STDERR_FILENO, missing_functions[i].message,
                            missing_functions[i].length);
                break;
            }
        }
    }
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
        for (size_t j = 0; j < 8; j++)
            message[offsets[i] + j] = digits[(values[i] >> (28 - j * 4)) & 15u];
    (void)write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(128 + signal_number);
}

static int install_trace_fault_handlers(void)
{
    struct sigaction handler = {0};
    handler.sa_sigaction = trace_fault;
    handler.sa_flags = SA_SIGINFO;
    sigemptyset(&handler.sa_mask);
    return sigaction(SIGILL, &handler, NULL) ||
           sigaction(SIGSEGV, &handler, NULL) ||
           sigaction(SIGBUS, &handler, NULL);
}

void dc_reinstall_fault_handlers(const char *when)
{
    if (fault_trace_enabled && install_trace_fault_handlers())
        fprintf(stderr, "%s: could not restore OSRT fault diagnostics\n", when);
}
#endif

static int prepare_start_trace(OsrtModuleSet *set, char *error, size_t size)
{
#if defined(__arm__)
    size_t capacity = 0;
    for (size_t i = 0; i < set->count; i++)
        capacity += set->items[i].imports.unresolved;
    missing_functions = calloc(capacity ? capacity : 1, sizeof(*missing_functions));
    if (!missing_functions) {
        snprintf(error, size, "could not allocate the missing import inventory");
        return -1;
    }
    for (size_t i = 0; i < set->count; i++) {
        OsrtLoadedModule *module = &set->items[i];
        if (osrt_elf_trap_missing_functions(&module->elf, &module->loaded,
                                          osrt_module_resolve_import,
                                          &set->resolver, error, size))
            return -1;
        fprintf(stderr, "mapped %s at %p (guest start %#x)\n",
                module->elf.module_name, module->loaded.mapping,
                module->elf.module_start);
        for (uint32_t j = 0; j < module->elf.import_count; j++) {
            const OsrtImportLibrary *lib = &module->elf.imports[j];
            for (uint32_t k = 0; k < lib->function_count; k++) {
                uint8_t *stub = mapped_address(&module->elf, &module->loaded,
                                               lib->function_entries[k], 4);
                if (!stub || word(stub) != 0xe7f000f0u ||
                    missing_count == capacity)
                    continue;
                MissingFunction *missing = &missing_functions[missing_count++];
                missing->pc = (uintptr_t)stub;
                int length = snprintf(missing->message, sizeof(missing->message),
                                      "%s called unresolved function %s:%08X\n",
                                      module->elf.module_name, lib->name,
                                      lib->function_nids[k]);
                if (length > 0 && (size_t)length < sizeof(missing->message))
                    missing->length = (size_t)length;
            }
        }
    }
    if (!install_trace_fault_handlers()) {
        fault_trace_enabled = 1;
        return 0;
    }
    snprintf(error, size, "could not install startup fault diagnostics");
#else
    (void)set;
    snprintf(error, size, "startup tracing requires ARM Linux");
#endif
    return -1;
}

static int module_start_probe(const char *const *paths, size_t count,
                              size_t index, int trace, int enter_main)
{
    OsrtModuleSet set;
    char error[256];
    int start_result;

    if (osrt_module_set_load(paths, count, osrt_hle_resolve_core, NULL,
                             &set, error, sizeof(error))) {
        fprintf(stderr, "module set load failed: %s\n", error);
        return 1;
    }
    if (index >= set.count) {
        fprintf(stderr, "module index %zu is outside set of %zu modules\n",
                index, set.count);
        osrt_module_set_unload(&set);
        return 2;
    }
    if (enter_main && strcmp(set.items[index].elf.module_name, "SceLibc")) {
        fprintf(stderr, "boot trace expects SceLibc as the second image\n");
        osrt_module_set_unload(&set);
        return 2;
    }
    if (!trace && set.items[index].imports.unresolved) {
        fprintf(stderr, "%s has %u unresolved imports; start refused\n",
                set.items[index].elf.module_name,
                set.items[index].imports.unresolved);
        osrt_module_set_unload(&set);
        return 1;
    }
    if (trace && prepare_start_trace(&set, error, sizeof(error))) {
        fprintf(stderr, "startup trace setup failed: %s\n", error);
        osrt_module_set_unload(&set);
        return 1;
    }
    uintptr_t process_param = 0;
    OsrtModuleResolver main_exports = {.modules = set.views, .module_count = 1};
    int param_status = osrt_module_resolve_import(0, 0x70FBA1E7u, 1,
                                                  &process_param, &main_exports);
    if (param_status < 0) {
        fprintf(stderr, "executable process parameter export is invalid\n");
        osrt_module_set_unload(&set);
        return 1;
    }
    if (osrt_io_mount_app(paths[0])) {
        fprintf(stderr, "could not open the app0 directory for %s\n", paths[0]);
        osrt_module_set_unload(&set);
        return 1;
    }
    osrt_hle_set_process_param((const void *)process_param);
    fprintf(stderr, "calling module_start for %s\n", set.items[index].elf.module_name);
    if (osrt_module_call_start(&set.items[index], 0, NULL, trace, &start_result,
                               error, sizeof(error))) {
        osrt_io_reset();
        osrt_hle_set_process_param(NULL);
        fprintf(stderr, "%s start failed: %s\n",
                set.items[index].elf.module_name, error);
        osrt_module_set_unload(&set);
        return 1;
    }
    printf("module_start %s returned %#x\n", set.items[index].elf.module_name,
           (unsigned)start_result);
    fflush(stdout);
    if (enter_main && start_result == 0) {
        fprintf(stderr, "calling executable entry for %s\n", set.items[0].elf.module_name);
        if (osrt_module_call_start(&set.items[0], 0, NULL, 1, &start_result,
                                   error, sizeof(error))) {
            fprintf(stderr, "executable entry failed: %s\n", error);
            start_result = 1;
        } else {
            printf("executable entry returned %#x\n", (unsigned)start_result);
        }
    }
    osrt_hle_set_process_param(NULL);
    if (!osrt_ult_has_threads() && !osrt_thread_has_workers()) {
        osrt_io_reset();
        osrt_module_set_unload(&set);
    }
    return enter_main && start_result != 0;
}

/* --run <eboot.bin>: the executable and the five user modules from the
 * sce_module folder beside it, started as --boot-trace does. */
static int run_game(const char *eboot)
{
    static const char *const names[] = {"libc", "libface", "libfios2", "libsmart", "libult"};
    enum { COUNT = sizeof(names) / sizeof(names[0]) };
    static char storage[COUNT][4096];
    const char *paths[COUNT + 1] = {eboot};
    const char *slash = strrchr(eboot, '/');
    const int dir_len = slash ? (int)(slash - eboot) : 1;
    const char *dir = slash ? eboot : ".";
    for (size_t i = 0; i < COUNT; i++) {
        if ((size_t)snprintf(storage[i], sizeof(storage[i]), "%.*s/sce_module/%s.suprx",
                             dir_len, dir, names[i]) >= sizeof(storage[i])) {
            fprintf(stderr, "path too long: %s\n", eboot);
            return 2;
        }
        paths[i + 1] = storage[i];
    }
    /* Explain bad game files in plain words; the launcher turns these exit
     * codes into an on-screen message. */
    for (size_t i = 0; i < COUNT + 1; i++) {
        switch (osrt_elf_check_file(paths[i])) {
        case OSRT_FILE_ENCRYPTED:
            fprintf(stderr, "[osrt] game files: %s is still encrypted. "
                    "Decrypt your own copy of the game first; see the README.\n",
                    paths[i]);
            return 3;
        case OSRT_FILE_NOT_VITA:
            fprintf(stderr, "[osrt] game files: %s is not a decrypted PS Vita "
                    "program. It may be encrypted (copied straight from the "
                    "Vita) or damaged. Decrypt your own copy of the game first; "
                    "see the README.\n", paths[i]);
            return 4;
        case OSRT_FILE_UNREADABLE:
            fprintf(stderr, "[osrt] game files: cannot read %s\n", paths[i]);
            return 4;
        default:
            break;
        }
    }
    load_settings();
    return module_start_probe(paths, COUNT + 1, 1, 1, 1);
}

int main(int argc, char **argv)
{
#ifdef OSRT_DCRT_GXM
    if (argc == 2 && strcmp(argv[1], "--cache-progress") == 0)
        return osrt_cache_notice();
#endif
    fprintf(stderr, "[osrt] build %s\n", OSRT_VERSION);
    if (argc == 3 && strcmp(argv[1], "--run") == 0)
        return run_game(argv[2]);
    if (argc >= 4 && strcmp(argv[1], "--boot-trace") == 0)
        return module_start_probe((const char *const *)&argv[2],
                                  (size_t)(argc - 2), 1, 1, 1);
    if (argc >= 5 && (strcmp(argv[1], "--module-start-probe") == 0 ||
                      strcmp(argv[1], "--module-start-trace") == 0)) {
        char *end;
        unsigned long index = strtoul(argv[2], &end, 10);
        if (*argv[2] == '\0' || *end != '\0') {
            fprintf(stderr, "module index must be a decimal number\n");
            return 2;
        }
        return module_start_probe((const char *const *)&argv[3],
                                  (size_t)(argc - 3), (size_t)index,
                                  strcmp(argv[1], "--module-start-trace") == 0,
                                  0);
    }
    if (argc >= 3 && strcmp(argv[1], "--module-set") == 0)
        return module_set_audit((const char *const *)&argv[2],
                                (size_t)(argc - 2), 0);
    if (argc >= 3 && strcmp(argv[1], "--module-set-verbose") == 0)
        return module_set_audit((const char *const *)&argv[2],
                                (size_t)(argc - 2), 1);
    if (argc == 4 && strcmp(argv[1], "--module-bind-probe") == 0)
        return module_bind_probe(argv[2], argv[3]);
    int map_and_relocate = argc == 3 && strcmp(argv[1], "--map") == 0;
    int list_imports = argc == 3 && strcmp(argv[1], "--imports") == 0;
    int list_import_entries = argc == 3 &&
                              strcmp(argv[1], "--import-entries") == 0;
    int list_exports = argc == 3 && strcmp(argv[1], "--exports") == 0;
    int inspect_stub_bytes = argc == 3 &&
                             strcmp(argv[1], "--stub-bytes") == 0;
    int bind_probe = argc == 3 && strcmp(argv[1], "--bind-probe") == 0;
    int bind_libc_probe = argc == 3 &&
                          strcmp(argv[1], "--bind-libc-probe") == 0;
    const char *path = (map_and_relocate || list_imports ||
                        list_import_entries || list_exports || inspect_stub_bytes ||
                        bind_probe || bind_libc_probe) ? argv[2] :
                       (argc == 2 ? argv[1] : NULL);
    if (!path) {
        fprintf(stderr,
                "usage: %s --run <eboot.bin>   (modules from sce_module/ beside it)\n"
                "       %s [--map|--imports|--import-entries|--exports|"
                "--stub-bytes|"
                "--bind-probe|--bind-libc-probe] <decrypted-eboot.bin>\n"
                "       %s --module-set <eboot.bin> <module.suprx> [...]\n"
                "       %s --module-set-verbose <eboot.bin> "
                "<module.suprx> [...]\n"
                "       %s --module-start-probe <module-index> <eboot.bin> "
                "<module.suprx> [...]\n"
                "       %s --module-start-trace <module-index> <eboot.bin> "
                "<module.suprx> [...]\n"
                "       %s --boot-trace <eboot.bin> <libc.suprx> [module.suprx ...]\n"
                "       %s --module-bind-probe <decrypted-eboot.bin> "
                "<module.suprx>\n", argv[0], argv[0], argv[0], argv[0], argv[0],
                argv[0], argv[0], argv[0]);
        return 2;
    }
    return inspect_file(path, map_and_relocate,
                        list_imports || list_import_entries,
                        list_import_entries, list_exports, inspect_stub_bytes,
                        bind_probe, bind_libc_probe);
}
