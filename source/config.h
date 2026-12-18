/* config.h -- global configuration and config file handling
 *
 * xdive_nx: Mega Man X DiVE (Unity 2020.3.41f1 / IL2CPP) Switch port.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __CONFIG_H__
#define __CONFIG_H__

// Newlib heap carve-out (MB). The rest of the svcSetHeapSize allocation goes to
// the .so load zone. Unity + il2cpp map ~95 MB of code plus large runtime heaps
// and streamed asset working sets, so keep newlib modest and let the engine use
// the bulk through its own allocators (which still come from malloc -> newlib).
// Tuned once we know the real footprint; see main.c heap split.
// Size (MB) reserved at the top of the heap for the loaded .so load_base images
// (the 4 modules are ~94 MB + alignment). Everything else goes to the newlib
// heap, which backs the engine's allocations (including its big main-pool mmap).
#define MEMORY_MB 112

// mmap pool: a dedicated 256MB-aligned region carved in __libnx_initheap. It is
// the real-RAM pool that backs the engine's *committed* memory (Unity reserves
// huge PROT_NONE pools but commits only a fraction via mprotect -- see the
// demand-commit allocator in imports.c) plus the few immediate (RW/file-backed)
// maps. Sized to the peak committed working set, NOT the reservations, so it can
// be far smaller than the multi-GB the engine reserves. Backed by g_mmap_arena_*.
// 64MB to match the libunity region-granularity patch (nx_patch_unity_regions,
// 256MB->64MB): post-patch the engine reserves/masks its pools at 64MB, so their
// bases must be 64MB-aligned and they pack in 64MB slots (no 192MB stranding).
// Base alignment for Unity's dynamic-heap regions: 64 MB on 36-bit AS
// (max 256 GB), 128 MB on 39-bit AS (max 512 GB). Auto-selected at boot in
// __libnx_initheap() so forwarders with 39-bit address spaces never wrap.
#define MMAP_ARENA_ALIGN   ((size_t)64 * 1024 * 1024)
#define MMAP_ARENA_RESERVE ((size_t)2048 * 1024 * 1024)
extern size_t g_mmap_big_align;   // runtime 64 MB (36-bit) or 128 MB (39-bit)
extern size_t g_total_heap_bytes; // total Switch heap reported in __libnx_initheap
extern void *g_mmap_arena_base;   // g_mmap_big_align-aligned, or NULL (memalign fallback)
extern size_t g_mmap_arena_size;

#include <stddef.h>

// ---------------------------------------------------------------------------
// Modules loaded from the SD card game folder (extracted from the APK's
// lib/arm64-v8a). libmain.so/libstub.so/libpairipcore.so are NOT used: we
// replace the Java/NativeLoader side entirely.
// ---------------------------------------------------------------------------
#define UNITY_SO_NAME   "libunity.so"
#define IL2CPP_SO_NAME  "libil2cpp.so"
#define CRI_SO_NAME     "libcri_ware_unity.so"
#define BURST_SO_NAME   "lib_burst_generated.so"

// IL2CPP data/metadata root (relative to the game dir). global-metadata.dat
// lives under <DATA_DIR>/Managed/Metadata/.
#define IL2CPP_DATA_DIR "bin/Data"

#define CONFIG_NAME "config.txt"
#define LOG_NAME    "/switch/xdive/debug.log"

// Paths handed back to the engine for Android app-storage JNI calls
// (getFilesDir/getExternalFilesDir/getPackageCodePath/...). The game uses these
// as persistentDataPath etc., concatenates them, and passes them to System.IO.
// They MUST be ABSOLUTE (leading '/') -- an "sdmc:"-prefixed value has no leading
// slash, so System.IO treats it as relative and prepends the cwd on every use,
// compounding into "sdmc:/switch/xdive/sdmc:/switch/xdive/..." on cache writes.
// The libc file shim maps /switch/... -> sdmc:/switch/... at fopen/open time.
#define XDIVE_DATA_PATH "/switch/xdive"
#define XDIVE_APK_PATH  "/switch/xdive/base.apk"
#define XDIVE_PACKAGE   "com.xdive.offline"

// Runtime-gated debug logging (config.debug_log = 0 by default for max perf;
// set `debug_log 1` in config.txt to capture debug.log). Crash dumps always write.
#define DEBUG_LOG 1

// actual screen size currently in use
extern int screen_width;
extern int screen_height;

typedef struct {
  int screen_width;   // -1 = auto (1280x720 handheld, 1920x1080 docked)
  int screen_height;
  int language;       // 0 = auto (Switch system language), 1..9 = override
  int touchscreen;    // 1 = enable handheld touchscreen, 0 = disable
  int virtual_cursor; // 0 = docked menus only, 1 = allow handheld menus too, -1 = always off
  int debug_log;      // 0 = off (default, fast), 1 = write /switch/xdive/debug.log
} Config;

extern Config config;

int read_config(const char *file);
int write_config(const char *file);

#endif
