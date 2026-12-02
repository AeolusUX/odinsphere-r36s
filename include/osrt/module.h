/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OSRT_MODULE_H
#define OSRT_MODULE_H

#include "osrt/loader.h"

#include <stddef.h>

typedef struct {
    const OsrtElf *elf;
    const OsrtLoadedImage *loaded;
} OsrtModuleView;

typedef struct {
    const OsrtModuleView *modules;
    size_t module_count;
    OsrtImportResolver fallback;
    void *fallback_userdata;
} OsrtModuleResolver;

typedef struct {
    OsrtElf elf;
    OsrtLoadedImage loaded;
    OsrtImportStats imports;
} OsrtLoadedModule;

typedef struct {
    OsrtLoadedModule *items;
    OsrtModuleView *views;
    size_t count;
    OsrtModuleResolver resolver;
} OsrtModuleSet;

/* Resolves a library/NID pair against the export tables of already mapped
 * modules, then optionally asks the host HLE resolver. */
int osrt_module_resolve_import(uint32_t library_nid, uint32_t import_nid,
                               int is_variable, uintptr_t *address,
                               void *userdata);

/* Parses and maps all provided modules before resolving any imports, so
 * cyclic exports between the supplied modules are visible. Unresolved NIDs
 * remain on their Vita fallback stubs and are counted per module. This does
 * not call module_start or the executable entry point. */
int osrt_module_set_load(const char *const *paths, size_t count,
                         OsrtImportResolver fallback,
                         void *fallback_userdata, OsrtModuleSet *set,
                         char *error, size_t error_size);
void osrt_module_set_unload(OsrtModuleSet *set);

/* Calls module_start(args, argp) for an already mapped module. The caller
 * must have bound the module set and chosen a module whose dependencies are
 * ready. */
int osrt_module_call_start(const OsrtLoadedModule *module, uint32_t args,
                           const void *argp, int allow_unresolved, int *result,
                           char *error, size_t error_size);
/* Ends the active module-start call with the guest thread's exit status. */
_Noreturn void osrt_module_exit_start_thread(int status);
int osrt_call_guest_thread(int (*entry)(uint32_t, const void *),
                           uint32_t args, const void *argp);

#endif
