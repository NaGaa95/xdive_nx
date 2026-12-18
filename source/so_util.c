/* so_util.c -- utils to load and hook .so modules
 *
 * Copyright (C) 2021 Andy Nguyen, fgsfds
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 *
 * Supports loading multiple modules (libopenal.so as C++ runtime donor +
 * libGame.so), an arbitrary number of PT_LOAD segments, RELR/ANDROID_RELR
 * packed relocations and cross-module symbol resolution.
 */

#include <switch.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <elf.h>

#include "config.h"
#include "so_util.h"
#include "util.h"
#include "error.h"

// not in devkitA64's elf.h
#ifndef DT_RELR
#define DT_RELR    36
#define DT_RELRSZ  35
#define DT_RELRENT 37
#endif
#define DT_ANDROID_RELR    0x6fffe000
#define DT_ANDROID_RELRSZ  0x6fffe001
#define DT_ANDROID_RELRENT 0x6fffe003

static so_module *so_list = NULL;

// Ryujinx's direct-NRO launch (and any forwarder-less start) doesn't pass the
// process handle through the homebrew ABI, so envGetOwnProcessHandle() comes
// back INVALID_HANDLE. Fall back to the current-process pseudo handle, which
// the kernel/emulator resolves to us for the code-memory SVCs.
static Handle own_proc_handle(void) {
  const Handle h = envGetOwnProcessHandle();
  return (h == INVALID_HANDLE) ? CUR_PROCESS_HANDLE : h;
}

void hook_arm64(uintptr_t addr, uintptr_t dst) {
  if (addr == 0)
    return;
  uint32_t *hook = (uint32_t *)addr;
  hook[0] = 0x58000051u; // LDR X17, #0x8
  hook[1] = 0xd61f0220u; // BR X17
  *(uint64_t *)(hook + 2) = dst;
}

void so_flush_caches(so_module *mod) {
  // in the code-memory fallback the LOAD zone has unmapped gaps between
  // segments, so flush each mapped segment instead of the whole reservation
  // (cache maintenance on an unmapped VA would fault)
  if (mod->num_code_maps > 0) {
    for (int i = 0; i < mod->num_code_maps; i++) {
      armDCacheFlush(mod->code_maps[i].dst, mod->code_maps[i].size);
      armICacheInvalidate(mod->code_maps[i].dst, mod->code_maps[i].size);
    }
    return;
  }
  armDCacheFlush(mod->load_virtbase, mod->load_size);
  armICacheInvalidate(mod->load_virtbase, mod->load_size);
}

void so_free_temp(so_module *mod) {
  free(mod->so_base);
  mod->so_base = NULL;
}

// --- BEGIN no-process-handle (Ryujinx) fallback -----------------------------
// When the loader provides no own-process handle, svcMapProcessCodeMemory +
// svcSetProcessMemoryPermission (which both need that handle) are unusable. Map
// each LOAD segment into its own code-memory object instead: writable segments
// via MapOwner (RW), executable/read-only via MapSlave (RX). Needs no process
// handle and works on HW 5.0+. Dormant on real hardware (handle is valid there).
static void so_finalize_codememory(so_module *mod) {
  // (.dynsym/.dynstr already heap-copied by so_stash_symtab before this runs)
  // svcCreateCodeMemory does NOT preserve the source bytes into the object
  // (the content must be written through a separate MapOwner view -- this is
  // exactly what libnx's jitCreate(JitType_CodeMemory) does). So for each
  // segment: create the object, map a writable owner view, copy the relocated
  // content in through it, then (for non-writable segments) drop the owner and
  // map an executable slave at the same address. A reusable scratch buffer
  // carries the content across svcCreateCodeMemory, which reprotects the source.
  size_t maxseg = 0;
  for (int i = 0; i < mod->phnum; i++) {
    const Elf64_Phdr *p = &mod->phdr[i];
    if (p->p_type != PT_LOAD || p->p_memsz == 0) continue;
    const size_t s = ALIGN_MEM((uintptr_t)p->p_vaddr + p->p_memsz, 0x1000) - ((uintptr_t)p->p_vaddr & ~0xFFFull);
    if (s > maxseg) maxseg = s;
  }
  void *scratch = memalign(0x1000, maxseg);
  if (!scratch)
    fatal_error("so_finalize: scratch alloc (%u KB) failed", (u32)(maxseg / 1024));

  mod->num_code_maps = 0;
  for (int i = 0; i < mod->phnum; i++) {
    const Elf64_Phdr *p = &mod->phdr[i]; // pristine link-time vaddrs
    if (p->p_type != PT_LOAD || p->p_memsz == 0)
      continue;
    const uintptr_t vstart = (uintptr_t)p->p_vaddr & ~0xFFFull;
    const uintptr_t vend = ALIGN_MEM((uintptr_t)p->p_vaddr + p->p_memsz, 0x1000);
    const size_t size = vend - vstart;
    void *src = (void *)((uintptr_t)mod->load_base + vstart);
    void *dst = (void *)((uintptr_t)mod->load_virtbase + vstart);
    const int writable = (p->p_flags & PF_W) != 0;

    memcpy(scratch, src, size); // save the relocated content before it's borrowed

    Handle h = 0;
    Result rc = svcCreateCodeMemory(&h, src, size);
    if (R_FAILED(rc))
      fatal_error("svcCreateCodeMemory failed (seg %d, %u KB):\n%08x", i, (u32)(size / 1024), rc);
    rc = svcControlCodeMemory(h, CodeMapOperation_MapOwner, dst, size, Perm_Rw);
    if (R_FAILED(rc))
      fatal_error("svcControlCodeMemory MapOwner failed (seg %d):\n%08x", i, rc);
    memcpy(dst, scratch, size); // write the content through the owner view
    armDCacheFlush(dst, size);

    if (!writable) {
      rc = svcControlCodeMemory(h, CodeMapOperation_UnmapOwner, dst, size, Perm_None);
      if (R_FAILED(rc))
        fatal_error("svcControlCodeMemory UnmapOwner failed (seg %d):\n%08x", i, rc);
      rc = svcControlCodeMemory(h, CodeMapOperation_MapSlave, dst, size, Perm_Rx);
      if (R_FAILED(rc))
        fatal_error("svcControlCodeMemory MapSlave failed (seg %d):\n%08x", i, rc);
    }

    if (mod->num_code_maps < (int)(sizeof(mod->code_maps) / sizeof(mod->code_maps[0]))) {
      mod->code_maps[mod->num_code_maps].handle = h;
      mod->code_maps[mod->num_code_maps].dst = dst;
      mod->code_maps[mod->num_code_maps].size = size;
      mod->code_maps[mod->num_code_maps].slave = !writable;
      mod->num_code_maps++;
    }
  }
  free(scratch);
  // (mod->syms / mod->dynstrtab already point at heap copies made above)
  debugPrintf("%s: mapped %d segments via code memory (no process handle)\n", mod->name, mod->num_code_maps);
}
// --- END no-process-handle fallback -----------------------------------------

// Both finalize paths make load_base inaccessible (svcMapProcessCodeMemory
// borrows the source pages on real HW; svcCreateCodeMemory reprotects them in
// the fallback). mod->syms/dynstrtab point into load_base, so stash heap copies
// now -- while load_base is still plain RW -- and post-finalize symbol lookups
// read those instead.
static void so_stash_symtab(so_module *mod) {
  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    const char *sh = mod->shstrtab + mod->sec_hdr[i].sh_name;
    const size_t sz = mod->sec_hdr[i].sh_size;
    void *srcsec = (void *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
    if (!strcmp(sh, ".dynsym")) {
      void *c = malloc(sz); memcpy(c, srcsec, sz); mod->syms = (Elf64_Sym *)c;
    } else if (!strcmp(sh, ".dynstr")) {
      void *c = malloc(sz); memcpy(c, srcsec, sz); mod->dynstrtab = (char *)c;
    }
  }
}

void so_finalize(so_module *mod) {
  Result rc = 0;

  debugPrintf("%s: finalize stash symbols begin\n", mod->name);
  so_stash_symtab(mod);
  debugPrintf("%s: finalize stash symbols done\n", mod->name);

  mod->num_code_maps = 0;
  // Ryujinx (and any forwarder-less launch) leaves us without a process handle;
  // the svcMapProcessCodeMemory path below needs one, so fall back. (Delete this
  // branch + so_finalize_codememory to drop the workaround on real hardware.)
  if (envGetOwnProcessHandle() == INVALID_HANDLE) {
    so_finalize_codememory(mod);
    return;
  }

  // map the entire thing as code memory
  debugPrintf("%s: MapProcessCodeMemory dst=%p src=%p size=%u KB begin\n",
              mod->name, mod->load_virtbase, mod->load_base,
              (u32)(mod->load_size / 1024));
  rc = svcMapProcessCodeMemory(own_proc_handle(),(u64)mod->load_virtbase, (u64)mod->load_base, mod->load_size);
  if (R_FAILED(rc)) fatal_error("Error: svcMapProcessCodeMemory failed:\n%08x", rc);
  debugPrintf("%s: MapProcessCodeMemory done\n", mod->name);

  // the kernel never allows W -> X transitions on code memory, so the RX
  // segments must be set first, straight from the freshly-mapped state;
  // everything else (data segments AND the alignment gaps lld leaves
  // between segments) becomes RW afterwards. build a page map to emit
  // each permission exactly once per page.
  const size_t num_pages = mod->load_size / 0x1000;
  uint8_t *is_x_page = calloc(num_pages, 1);
  if (!is_x_page) fatal_error("Error: out of memory in so_finalize");

  for (int i = 0; i < mod->phnum; i++) {
    const Elf64_Phdr *p = &mod->phdr[i];
    if (p->p_type != PT_LOAD || (p->p_flags & PF_X) != PF_X)
      continue;
    const size_t first = p->p_vaddr / 0x1000;
    const size_t last = (ALIGN_MEM(p->p_vaddr + p->p_memsz, 0x1000) / 0x1000) - 1;
    for (size_t pg = first; pg <= last && pg < num_pages; pg++)
      is_x_page[pg] = 1;
  }

  // pass 0 sets the executable runs to RX, pass 1 sets the rest to RW
  for (int want_x = 1; want_x >= 0; want_x--) {
    size_t pg = 0;
    while (pg < num_pages) {
      if (is_x_page[pg] != want_x) {
        pg++;
        continue;
      }
      size_t run_end = pg;
      while (run_end < num_pages && is_x_page[run_end] == want_x)
        run_end++;
      const u64 addr = (u64)mod->load_virtbase + pg * 0x1000;
      const u64 size = (run_end - pg) * 0x1000;
      debugPrintf("%s: SetPermission %s addr=%p size=%u KB begin\n",
                  mod->name, want_x ? "RX" : "RW", (void *)addr,
                  (u32)(size / 1024));
      rc = svcSetProcessMemoryPermission(own_proc_handle(),addr, size, want_x ? Perm_Rx : Perm_Rw);
      if (R_FAILED(rc)) fatal_error("Error: could not map %u bytes of %s memory at %p:\n%08x", (u32)size, want_x ? "RX" : "RW", (void *)addr, rc);
      debugPrintf("%s: SetPermission %s done\n",
                  mod->name, want_x ? "RX" : "RW");
      pg = run_end;
    }
  }

  free(is_x_page);
}

int so_load(so_module *mod, const char *filename, void *base, size_t max_size) {
  int res = 0;

  memset(mod, 0, sizeof(*mod));
  strncpy(mod->name, filename, sizeof(mod->name) - 1);

  FILE *fd = fopen(filename, "rb");
  if (fd == NULL)
    return -1;

  fseek(fd, 0, SEEK_END);
  mod->so_size = ftell(fd);
  fseek(fd, 0, SEEK_SET);

  mod->so_base = malloc(mod->so_size);
  if (!mod->so_base) {
    fclose(fd);
    return -2;
  }

  fread(mod->so_base, mod->so_size, 1, fd);
  fclose(fd);

  if (memcmp(mod->so_base, ELFMAG, SELFMAG) != 0) {
    res = -1;
    goto err_free_so;
  }

  mod->elf_hdr = (Elf64_Ehdr *)mod->so_base;
  mod->prog_hdr = (Elf64_Phdr *)((uintptr_t)mod->so_base + mod->elf_hdr->e_phoff);
  mod->sec_hdr = (Elf64_Shdr *)((uintptr_t)mod->so_base + mod->elf_hdr->e_shoff);
  mod->shstrtab = (char *)((uintptr_t)mod->so_base + mod->sec_hdr[mod->elf_hdr->e_shstrndx].sh_offset);

  if (mod->elf_hdr->e_phnum > SO_MAX_SEGMENTS * 2) {
    debugPrintf("so_load: %s has too many program headers (%d)\n", filename, mod->elf_hdr->e_phnum);
    res = -4;
    goto err_free_so;
  }

  // save a pristine copy of the phdrs for dl_iterate_phdr
  mod->phnum = mod->elf_hdr->e_phnum;
  memcpy(mod->phdr, mod->prog_hdr, mod->phnum * sizeof(Elf64_Phdr));

  // total size of the LOAD zone = highest vaddr+memsz of all LOAD segments
  mod->load_size = 0;
  for (int i = 0; i < mod->elf_hdr->e_phnum; i++) {
    if (mod->prog_hdr[i].p_type == PT_LOAD) {
      const size_t seg_end = mod->prog_hdr[i].p_vaddr + mod->prog_hdr[i].p_memsz;
      if (seg_end > mod->load_size)
        mod->load_size = seg_end;
    }
  }

  // align total size to page size
  mod->load_size = ALIGN_MEM(mod->load_size, 0x1000);
  if (mod->load_size > max_size) {
    res = -3;
    goto err_free_so;
  }

  mod->load_base = base;
  if (!mod->load_base) goto err_free_so;
  memset(mod->load_base, 0, mod->load_size);

  // reserve virtual memory space for the entire LOAD zone
  virtmemLock();
  mod->load_virtbase = virtmemFindCodeMemory(mod->load_size, 0x1000);
  mod->load_memrv = virtmemAddReservation(mod->load_virtbase, mod->load_size);
  virtmemUnlock();

  debugPrintf("%s: load base = %p, size = %u KB\n", filename, mod->load_virtbase, (u32)(mod->load_size / 1024));

  // copy segments to where they belong, then fix up the runtime phdrs to
  // point into the virtual address space
  for (int i = 0; i < mod->elf_hdr->e_phnum; i++) {
    Elf64_Phdr *p = &mod->prog_hdr[i];
    if (p->p_type == PT_LOAD) {
      memcpy((void *)((uintptr_t)mod->load_base + p->p_vaddr),
             (void *)((uintptr_t)mod->so_base + p->p_offset),
             p->p_filesz);
    }
    p->p_vaddr += (Elf64_Addr)mod->load_virtbase;
  }

  mod->syms = NULL;
  mod->dynstrtab = NULL;

  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".dynsym") == 0) {
      mod->syms = (Elf64_Sym *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      mod->num_syms = mod->sec_hdr[i].sh_size / sizeof(Elf64_Sym);
    } else if (strcmp(sh_name, ".dynstr") == 0) {
      mod->dynstrtab = (char *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
    }
  }

  if (mod->syms == NULL || mod->dynstrtab == NULL) {
    res = -2;
    goto err_free_load;
  }

  // register in the global module list (append, load order matters for resolution)
  mod->next = NULL;
  if (!so_list) {
    so_list = mod;
  } else {
    so_module *m = so_list;
    while (m->next) m = m->next;
    m->next = mod;
  }

  return 0;

err_free_load:
  virtmemLock();
  virtmemRemoveReservation(mod->load_memrv);
  virtmemUnlock();
err_free_so:
  free(mod->so_base);
  mod->so_base = NULL;

  return res;
}

// find a dynamic tag in the file image; returns 0 if missing
static Elf64_Xword so_dynamic_tag(so_module *mod, Elf64_Sxword tag) {
  for (int i = 0; i < mod->phnum; i++) {
    if (mod->phdr[i].p_type == PT_DYNAMIC) {
      const Elf64_Dyn *dyn = (const Elf64_Dyn *)((uintptr_t)mod->so_base + mod->phdr[i].p_offset);
      for (; dyn->d_tag != DT_NULL; dyn++)
        if (dyn->d_tag == tag)
          return dyn->d_un.d_val;
    }
  }
  return 0;
}

// RELR/ANDROID_RELR packed relative relocations (used by libGame.so);
// each location gets the load base added to the value stored in the file
static void so_process_relr(so_module *mod, const Elf64_Xword *relr, size_t relrsz) {
  uintptr_t where = 0;
  const size_t count = relrsz / sizeof(Elf64_Xword);
  for (size_t i = 0; i < count; i++) {
    const Elf64_Xword entry = relr[i];
    if ((entry & 1) == 0) {
      // even entry: address of the next relocation
      where = (uintptr_t)entry;
      *(uint64_t *)((uintptr_t)mod->load_base + where) += (uint64_t)mod->load_virtbase;
      where += 8;
    } else {
      // odd entry: bitmap for the next 63 words
      for (int bit = 1; bit < 64; bit++) {
        if (entry & (1ull << bit))
          *(uint64_t *)((uintptr_t)mod->load_base + where + (bit - 1) * 8) += (uint64_t)mod->load_virtbase;
      }
      where += 63 * 8;
    }
  }
}

int so_relocate(so_module *mod) {
  int deferred_abs64 = 0;

  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".rela.dyn") == 0 || strcmp(sh_name, ".rela.plt") == 0) {
      Elf64_Rela *rels = (Elf64_Rela *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      for (int j = 0; j < mod->sec_hdr[i].sh_size / sizeof(Elf64_Rela); j++) {
        uintptr_t *ptr = (uintptr_t *)((uintptr_t)mod->load_base + rels[j].r_offset);
        Elf64_Sym *sym = &mod->syms[ELF64_R_SYM(rels[j].r_info)];

        int type = ELF64_R_TYPE(rels[j].r_info);
        switch (type) {
          case R_AARCH64_ABS64:
            if (sym->st_shndx == SHN_UNDEF) {
              // Imported absolute relocations (notably RTTI/type_info vtable
              // references) must be resolved after all modules are loaded.
              *ptr = rels[j].r_addend;
              deferred_abs64++;
            } else {
              *ptr = (uintptr_t)mod->load_virtbase + sym->st_value + rels[j].r_addend;
            }
            break;

          case R_AARCH64_RELATIVE:
            // sometimes the value of r_addend is also at *ptr
            *ptr = (uintptr_t)mod->load_virtbase + rels[j].r_addend;
            break;

          case R_AARCH64_GLOB_DAT:
          case R_AARCH64_JUMP_SLOT:
          {
            if (sym->st_shndx != SHN_UNDEF)
              *ptr = (uintptr_t)mod->load_virtbase + sym->st_value + rels[j].r_addend;
            break;
          }

          default:
            fatal_error("Error: unknown relocation type:\n%x\n", type);
            break;
        }
      }
    }
  }

  // packed relative relocations, if present (lld emits these for newer libs)
  Elf64_Xword relr_off = so_dynamic_tag(mod, DT_RELR);
  Elf64_Xword relr_size = so_dynamic_tag(mod, DT_RELRSZ);
  if (!relr_off) {
    relr_off = so_dynamic_tag(mod, DT_ANDROID_RELR);
    relr_size = so_dynamic_tag(mod, DT_ANDROID_RELRSZ);
  }
  if (relr_off && relr_size) {
    debugPrintf("%s: processing %u bytes of RELR relocations\n", mod->name, (u32)relr_size);
    so_process_relr(mod, (const Elf64_Xword *)((uintptr_t)mod->load_base + relr_off), relr_size);
  }

  if (deferred_abs64)
    debugPrintf("%s: deferred %d ABS64 imports\n", mod->name, deferred_abs64);

  return 0;
}

// look up an exported (defined) symbol in a single module;
// returns its virtual (runtime) address or 0
static uintptr_t so_lookup_export(so_module *mod, const char *name) {
  for (int i = 0; i < mod->num_syms; i++) {
    if (mod->syms[i].st_shndx == SHN_UNDEF)
      continue;
    if (ELF64_ST_BIND(mod->syms[i].st_info) == STB_LOCAL)
      continue;
    const char *sname = mod->dynstrtab + mod->syms[i].st_name;
    if (sname[0] == name[0] && strcmp(sname, name) == 0)
      return (uintptr_t)mod->load_virtbase + mod->syms[i].st_value;
  }
  return 0;
}

static uintptr_t so_resolve_symbol(so_module *mod, DynLibFunction *funcs, int num_funcs, const char *name) {
  // The import table takes priority over module exports: the C++ runtime
  // donor (the APK's libopenal.so) exports the full OpenAL API alongside
  // its statically-linked libc++, and the AL calls must go to the native
  // openal-soft from the table. Everything not in the table (std::, __cxa_,
  // RTTI data) falls through to the donor's exports.
  for (int k = 0; k < num_funcs; k++) {
    if (strcmp(name, funcs[k].symbol) == 0)
      return funcs[k].func;
  }

  for (so_module *m = so_list; m; m = m->next) {
    if (m == mod)
      continue;
    const uintptr_t addr = so_lookup_export(m, name);
    if (addr)
      return addr;
  }

  return 0;
}

int so_resolve(so_module *mod, DynLibFunction *funcs, int num_funcs, int taint_missing_imports) {
  int missing = 0;
  int resolved_abs64 = 0;
  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".rela.dyn") == 0 || strcmp(sh_name, ".rela.plt") == 0) {
      Elf64_Rela *rels = (Elf64_Rela *)((uintptr_t)mod->load_base + mod->sec_hdr[i].sh_addr);
      for (int j = 0; j < mod->sec_hdr[i].sh_size / sizeof(Elf64_Rela); j++) {
        uintptr_t *ptr = (uintptr_t *)((uintptr_t)mod->load_base + rels[j].r_offset);
        Elf64_Sym *sym = &mod->syms[ELF64_R_SYM(rels[j].r_info)];

        int type = ELF64_R_TYPE(rels[j].r_info);
        switch (type) {
          case R_AARCH64_ABS64:
          case R_AARCH64_GLOB_DAT:
          case R_AARCH64_JUMP_SLOT:
          {
            if (sym->st_shndx == SHN_UNDEF) {
              char *name = mod->dynstrtab + sym->st_name;
              uintptr_t addr = so_resolve_symbol(mod, funcs, num_funcs, name);
              if (addr) {
                *ptr = addr + rels[j].r_addend;
                if (type == R_AARCH64_ABS64)
                  resolved_abs64++;
              } else {
                missing++;
                debugPrintf("%s: unresolved import: %s\n", mod->name, name);
                // make it crash in an obvious location for debugging
                if (taint_missing_imports)
                  *ptr = rels[j].r_offset;
              }
            }

            break;
          }

          default:
            break;
        }
      }
    }
  }

  if (missing)
    debugPrintf("%s: %d unresolved imports\n", mod->name, missing);
  if (resolved_abs64)
    debugPrintf("%s: resolved %d ABS64 imports\n", mod->name, resolved_abs64);

  return 0;
}

void so_execute_init_array(so_module *mod) {
  for (int i = 0; i < mod->elf_hdr->e_shnum; i++) {
    char *sh_name = mod->shstrtab + mod->sec_hdr[i].sh_name;
    if (strcmp(sh_name, ".init_array") == 0) {
      int (** init_array)() = (void *)((uintptr_t)mod->load_virtbase + mod->sec_hdr[i].sh_addr);
      const int n = mod->sec_hdr[i].sh_size / 8;
      debugPrintf("%s: .init_array has %d entries\n", mod->name, n);
      for (int j = 0; j < n; j++) {
        // bionic skips both the 0 and -1 placeholder slots some objects emit
        const uintptr_t fn = (uintptr_t)init_array[j];
        if (fn != 0 && fn != (uintptr_t)-1) {
          if ((j & 63) == 0)
            debugPrintf("  init[%d] off=%p\n", j, (void *)(fn - (uintptr_t)mod->load_virtbase));
          init_array[j]();
        }
      }
      debugPrintf("%s: .init_array done\n", mod->name);
    }
  }
}

uintptr_t so_find_addr(so_module *mod, const char *symbol) {
  for (int i = 0; i < mod->num_syms; i++) {
    char *name = mod->dynstrtab + mod->syms[i].st_name;
    if (strcmp(name, symbol) == 0)
      return (uintptr_t)mod->load_base + mod->syms[i].st_value;
  }

  fatal_error("Error: could not find symbol:\n%s\n", symbol);
  return 0;
}

uintptr_t so_find_addr_rx(so_module *mod, const char *symbol) {
  const uintptr_t addr = so_try_find_addr_rx(mod, symbol);
  if (!addr)
    fatal_error("Error: could not find symbol:\n%s\n", symbol);
  return addr;
}

uintptr_t so_try_find_addr_rx(so_module *mod, const char *symbol) {
  for (int i = 0; i < mod->num_syms; i++) {
    // skip undefined symbols (SHN_UNDEF): a module's IMPORTS appear in its
    // dynsym with st_value 0, which would resolve to the module base and look
    // like a real export. dlsym(glGetString) hit exactly this (the engine
    // imports GL, so it matched at libcri_ware+0 and jumped into garbage).
    if (mod->syms[i].st_shndx == 0)
      continue;
    char *name = mod->dynstrtab + mod->syms[i].st_name;
    if (strcmp(name, symbol) == 0)
      return (uintptr_t)mod->load_virtbase + mod->syms[i].st_value;
  }
  return 0;
}

DynLibFunction *so_find_import(DynLibFunction *funcs, int num_funcs, const char *name) {
  for (int i = 0; i < num_funcs; ++i)
    if (!strcmp(funcs[i].symbol, name))
      return &funcs[i];
  return NULL;
}

// --- module lookup helpers (fake dlopen/dlsym/dladdr) ----------------------

so_module *so_module_list(void) {
  return so_list;
}

so_module *so_find_module_by_name(const char *name) {
  if (!name)
    return NULL;
  for (so_module *m = so_list; m; m = m->next) {
    // accept both the bare soname ("libunity.so") and any path suffix
    if (!strcmp(m->name, name) || strstr(name, m->name))
      return m;
  }
  return NULL;
}

so_module *so_find_module_by_addr(const void *addr) {
  const uintptr_t a = (uintptr_t)addr;
  for (so_module *m = so_list; m; m = m->next) {
    const uintptr_t base = (uintptr_t)m->load_virtbase;
    if (a >= base && a < base + m->load_size)
      return m;
  }
  return NULL;
}

uintptr_t so_find_export_global(so_module *mod, const char *symbol) {
  if (mod)
    return so_try_find_addr_rx(mod, symbol);
  for (so_module *m = so_list; m; m = m->next) {
    const uintptr_t addr = so_try_find_addr_rx(m, symbol);
    if (addr)
      return addr;
  }
  return 0;
}

int so_unload(so_module *mod) {
  if (mod->load_base == NULL)
    return -1;

  if (mod->so_base) {
    // someone forgot to free the temp data
    so_free_temp(mod);
  }

  if (mod->num_code_maps > 0) {
    // code-memory fallback: unmap each segment and close its handle
    for (int i = 0; i < mod->num_code_maps; i++) {
      svcControlCodeMemory(mod->code_maps[i].handle,
          mod->code_maps[i].slave ? CodeMapOperation_UnmapSlave : CodeMapOperation_UnmapOwner,
          mod->code_maps[i].dst, mod->code_maps[i].size, Perm_None);
      svcCloseHandle(mod->code_maps[i].handle);
    }
    mod->num_code_maps = 0;
  } else {
    // remap everything as RW
    for (int i = 0; i < mod->phnum; i++) {
      const Elf64_Phdr *p = &mod->phdr[i];
      if (p->p_type != PT_LOAD || !(p->p_flags & PF_X))
        continue;
      const u64 seg_start = ((u64)mod->load_virtbase + p->p_vaddr) & ~0xFFFull;
      const u64 seg_end = ALIGN_MEM((u64)mod->load_virtbase + p->p_vaddr + p->p_memsz, 0x1000);
      svcSetProcessMemoryPermission(own_proc_handle(),seg_start, seg_end - seg_start, Perm_Rw);
    }
    // unmap everything
    svcUnmapProcessCodeMemory(own_proc_handle(),(u64)mod->load_virtbase, (u64)mod->load_base, mod->load_size);
  }

  // release virtual address range
  virtmemLock();
  virtmemRemoveReservation(mod->load_memrv);
  virtmemUnlock();

  // remove from list
  if (so_list == mod) {
    so_list = mod->next;
  } else {
    for (so_module *m = so_list; m; m = m->next) {
      if (m->next == mod) {
        m->next = mod->next;
        break;
      }
    }
  }

  return 0;
}

// matches the layout bionic/libunwind expect
struct so_dl_phdr_info {
  Elf64_Addr dlpi_addr;
  const char *dlpi_name;
  const Elf64_Phdr *dlpi_phdr;
  Elf64_Half dlpi_phnum;
};

// Render a /proc/self/maps-style listing of the loaded modules so the engine
// can locate libil2cpp's mapping when it resolves the il2cpp_* API by name.
int so_dump_maps(char *buf, int bufsz) {
  int n = 0;
  for (so_module *mod = so_list; mod && n < bufsz - 256; mod = mod->next) {
    uintptr_t start = (uintptr_t)mod->load_virtbase;
    uintptr_t end = start + mod->load_size;
    n += snprintf(buf + n, bufsz - n,
                  "%012lx-%012lx r-xp 00000000 00:01 2 /switch/xdive/%s\n",
                  (unsigned long)start, (unsigned long)end, mod->name);
  }
  return n;
}

int so_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data) {
  int ret = 0;
  static int log_n = 0;     // throttle: the native unwinder calls this constantly
  int dolog = log_n++ < 4;
  if (dolog) debugPrintf("dl_iterate_phdr: enumerating modules\n");
  for (so_module *mod = so_list; mod; mod = mod->next) {
    struct so_dl_phdr_info info;
    info.dlpi_addr = (Elf64_Addr)mod->load_virtbase;
    info.dlpi_name = mod->name;
    info.dlpi_phdr = mod->phdr; // link-time vaddrs + dlpi_addr = runtime
    info.dlpi_phnum = mod->phnum;
    if (dolog) debugPrintf("  dl_iterate_phdr: %s base=%p phnum=%d\n", mod->name, mod->load_virtbase, mod->phnum);
    ret = callback(&info, sizeof(info), data);
    if (ret)
      break;
  }
  return ret;
}
