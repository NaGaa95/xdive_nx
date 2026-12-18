/* so_util.h -- utils to load and hook .so modules
 *
 * Copyright (C) 2021 Andy Nguyen, fgsfds
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __SO_UTIL_H__
#define __SO_UTIL_H__

#include <stdint.h>
#include <stddef.h>
#include <elf.h>

#define ALIGN_MEM(x, align) (((x) + ((align) - 1)) & ~((align) - 1))

#define SO_MAX_SEGMENTS 8

typedef struct {
  char *symbol;
  uintptr_t func;
} DynLibFunction;

typedef struct so_module {
  struct so_module *next;
  char name[64];

  // entire LOAD zone
  void *load_base, *load_virtbase;
  size_t load_size;
  void *load_memrv; // VirtmemReservation *

  // copy of the unmodified program headers (link-time vaddrs),
  // needed for dl_iterate_phdr / exception unwinding
  Elf64_Phdr phdr[SO_MAX_SEGMENTS * 2];
  int phnum;

  // temporary file image
  void *so_base;
  size_t so_size;

  Elf64_Ehdr *elf_hdr;
  Elf64_Phdr *prog_hdr;
  Elf64_Shdr *sec_hdr;
  Elf64_Sym *syms;
  int num_syms;
  char *shstrtab;
  char *dynstrtab;

  // --- BEGIN no-process-handle (Ryujinx) fallback: code-memory mappings ---
  // Populated only when the loader gave us no own-process handle and we map the
  // segments via svcCreateCodeMemory/svcControlCodeMemory instead of
  // svcMapProcessCodeMemory. Empty (num=0) on real hardware launched via
  // hbmenu, where the normal path runs. Safe to delete with that path.
  struct {
    uint32_t handle;   // Handle to the code memory object
    void *dst;    // mapped runtime address (load_virtbase + seg)
    size_t size;  // mapped size
    int slave;    // 1 = MapSlave (RX), 0 = MapOwner (RW)
  } code_maps[SO_MAX_SEGMENTS * 2];
  int num_code_maps;
  // --- END no-process-handle fallback ---
} so_module;

void hook_arm64(uintptr_t addr, uintptr_t dst);

void so_flush_caches(so_module *mod);
void so_free_temp(so_module *mod);
int so_load(so_module *mod, const char *filename, void *base, size_t max_size);
int so_relocate(so_module *mod);
int so_resolve(so_module *mod, DynLibFunction *funcs, int num_funcs, int taint_missing_imports);
void so_execute_init_array(so_module *mod);
uintptr_t so_find_addr(so_module *mod, const char *symbol);
uintptr_t so_find_addr_rx(so_module *mod, const char *symbol);
// returns 0 instead of aborting when the symbol is missing
uintptr_t so_try_find_addr_rx(so_module *mod, const char *symbol);
DynLibFunction *so_find_import(DynLibFunction *funcs, int num_funcs, const char *name);

// module lookup helpers for the fake dlopen/dlsym/dladdr (Unity dlopens its own
// libs and il2cpp uses dladdr for stack traces / symbol resolution)
so_module *so_module_list(void);
so_module *so_find_module_by_name(const char *name);
so_module *so_find_module_by_addr(const void *addr);
// search a module's exports; if mod is NULL, search every loaded module
uintptr_t so_find_export_global(so_module *mod, const char *symbol);
void so_finalize(so_module *mod);
int so_unload(so_module *mod);

// dl_iterate_phdr() replacement operating on all loaded modules;
// required by the libunwind embedded in libc++_shared.so
int so_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data);
int so_dump_maps(char *buf, int bufsz);

#endif
