/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "osrt/module.h"
#include "osrt/hle.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static _Thread_local jmp_buf *start_return;
static _Thread_local int start_exit_status;

_Noreturn void osrt_module_exit_start_thread(int status)
{
    if (!start_return)
        abort();
    start_exit_status = status;
    longjmp(*start_return, 1);
}

static void set_error(char *out, size_t out_size, const char *fmt, ...)
{
    if (!out || !out_size)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out, out_size, fmt, ap);
    va_end(ap);
}

static uintptr_t translate_guest_address(const OsrtModuleView *module,
                                         uint32_t guest_address,
                                         int *thumb)
{
    const OsrtElf *elf = module->elf;
    const OsrtLoadedImage *loaded = module->loaded;
    uint32_t address = guest_address;
    if (thumb)
        *thumb = (int)(address & 1u);
    address &= ~1u;

    for (uint16_t i = 0; i < elf->segment_count; i++) {
        const OsrtSegment *segment = &elf->segments[i];
        uint32_t offset;
        if (segment->type != 1u || !loaded->segment_addresses[i] ||
            address < segment->vaddr)
            continue;
        offset = address - segment->vaddr;
        if (offset < segment->memsz)
            return (uintptr_t)loaded->segment_addresses[i] + offset;
    }
    return 0;
}

int osrt_module_resolve_import(uint32_t library_nid, uint32_t import_nid,
                               int is_variable, uintptr_t *address,
                               void *userdata)
{
    const OsrtModuleResolver *resolver = userdata;
    if (!resolver || !address)
        return -1;
    /* OSRT owns ULT objects when core HLE is active. Mixing those objects
     * with exports from an unstarted Vita ULT module is invalid. */
    if (library_nid == OSRT_SCE_ULT_NID &&
        resolver->fallback == osrt_hle_resolve_core)
        return resolver->fallback(library_nid, import_nid, is_variable,
                                  address, resolver->fallback_userdata);

    for (size_t i = 0; i < resolver->module_count; i++) {
        const OsrtModuleView *module = &resolver->modules[i];
        if (!module->elf || !module->loaded)
            continue;
        for (uint32_t j = 0; j < module->elf->export_count; j++) {
            const OsrtExportLibrary *lib = &module->elf->exports[j];
            if (lib->library_nid != library_nid)
                continue;
            if (!is_variable) {
                for (uint32_t k = 0; k < lib->function_count; k++) {
                    int thumb;
                    uintptr_t target;
                    if (lib->function_nids[k] != import_nid)
                        continue;
                    target = translate_guest_address(module,
                                                     lib->function_entries[k],
                                                     &thumb);
                    if (!target)
                        return -1;
                    *address = target | (uintptr_t)thumb;
                    return 0;
                }
            } else {
                for (uint32_t k = 0; k < lib->variable_count; k++) {
                    uintptr_t target;
                    if (lib->variable_nids[k] != import_nid)
                        continue;
                    target = translate_guest_address(module,
                                                     lib->variable_entries[k],
                                                     NULL);
                    if (!target)
                        return -1;
                    *address = target;
                    return 0;
                }
            }
        }
    }
    if (resolver->fallback)
        return resolver->fallback(library_nid, import_nid, is_variable,
                                  address, resolver->fallback_userdata);
    return 1;
}

int osrt_module_set_load(const char *const *paths, size_t count,
                         OsrtImportResolver fallback,
                         void *fallback_userdata, OsrtModuleSet *set,
                         char *error, size_t error_size)
{
    char detail[256];
    if (!set || !paths || !count) {
        set_error(error, error_size, "module set requires at least one path");
        return -1;
    }
    memset(set, 0, sizeof(*set));
    set->items = calloc(count, sizeof(*set->items));
    set->views = calloc(count, sizeof(*set->views));
    if (!set->items || !set->views) {
        set_error(error, error_size, "out of memory for module set");
        osrt_module_set_unload(set);
        return -1;
    }
    set->count = count;

    /* Parse first, then map all images. This makes every export available
     * before any module's imports are resolved. */
    for (size_t i = 0; i < count; i++) {
        if (!paths[i] || osrt_elf_parse_self_file(paths[i], &set->items[i].elf,
                                                 detail, sizeof(detail))) {
            if (paths[i])
                set_error(error, error_size, "%s: %s", paths[i], detail);
            else
                set_error(error, error_size, "module path is null");
            osrt_module_set_unload(set);
            return -1;
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (osrt_elf_load_relocated(&set->items[i].elf,
                                    &set->items[i].loaded,
                                    detail, sizeof(detail))) {
            set_error(error, error_size, "%s: %s", paths[i], detail);
            osrt_module_set_unload(set);
            return -1;
        }
        set->views[i].elf = &set->items[i].elf;
        set->views[i].loaded = &set->items[i].loaded;
    }

    set->resolver.modules = set->views;
    set->resolver.module_count = count;
    set->resolver.fallback = fallback;
    set->resolver.fallback_userdata = fallback_userdata;
    for (size_t i = 0; i < count; i++) {
        if (osrt_elf_bind_imports(&set->items[i].elf,
                                  &set->items[i].loaded,
                                  osrt_module_resolve_import,
                                  &set->resolver,
                                  &set->items[i].imports,
                                  detail, sizeof(detail))) {
            set_error(error, error_size, "%s imports: %s", paths[i], detail);
            osrt_module_set_unload(set);
            return -1;
        }
    }
    return 0;
}

void osrt_module_set_unload(OsrtModuleSet *set)
{
    if (!set)
        return;
    for (size_t i = 0; i < set->count; i++) {
        osrt_elf_unload(&set->items[i].loaded);
        osrt_elf_free(&set->items[i].elf);
    }
    free(set->views);
    free(set->items);
    memset(set, 0, sizeof(*set));
}

int osrt_module_call_start(const OsrtLoadedModule *module, uint32_t args,
                           const void *argp, int allow_unresolved, int *result,
                           char *error, size_t error_size)
{
    uintptr_t target = 0;
    int (*start)(uint32_t, const void *);

    if (!module || !module->elf.module_start) {
        set_error(error, error_size, "module has no module_start export");
        return -1;
    }
    if (!module->loaded.segment_addresses ||
        module->loaded.segment_count != module->elf.segment_count ||
        (!allow_unresolved && module->imports.unresolved)) {
        set_error(error, error_size, "module image or imports are not ready");
        return -1;
    }
    uint32_t entry = module->elf.module_start;
    uint32_t address = entry & ~1u;
    uint32_t width = (entry & 1u) ? 2u : 4u;
    for (uint16_t i = 0; i < module->elf.segment_count; i++) {
        const OsrtSegment *segment = &module->elf.segments[i];
        if (segment->type != 1u || !(segment->flags & 1u) ||
            !module->loaded.segment_addresses[i] || address < segment->vaddr)
            continue;
        uint32_t offset = address - segment->vaddr;
        if (!(address & (width - 1u)) && offset <= segment->filesz &&
            width <= segment->filesz - offset) {
            target = ((uintptr_t)module->loaded.segment_addresses[i] + offset) |
                     (entry & 1u);
            break;
        }
    }
    if (!target) {
        set_error(error, error_size, "module_start is outside executable code");
        return -1;
    }
    start = (int (*)(uint32_t, const void *))target;
    int status = osrt_call_guest_thread(start, args, argp);
    if (result)
        *result = status;
    return 0;
}

int osrt_call_guest_thread(int (*entry)(uint32_t, const void *),
                           uint32_t args, const void *argp)
{
    jmp_buf exit_handler;
    jmp_buf *previous_handler = start_return;
    start_return = &exit_handler;
    int status;
    if (setjmp(exit_handler) == 0) {
        status = entry(args, argp);
    } else {
        status = start_exit_status;
    }
    start_return = previous_handler;
    return status;
}
