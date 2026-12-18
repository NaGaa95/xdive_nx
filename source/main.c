/* main.c -- Switch entry point and Unity bootstrap for xdive_nx
 *
 * Mega Man X DiVE is a Unity 2020.3.41f1 / IL2CPP game. On Android the engine
 * is driven from com.unity3d.player.UnityPlayer (Java) through JNI. We have no
 * Java side, so this file loads libunity.so + libil2cpp.so (+ the CRI and Burst
 * libs), wires up a fake JNI environment, calls each module's JNI_OnLoad so the
 * engine registers its native methods, and then replays the native call
 * sequence UnityPlayer would have made -- finally pumping nativeRender() each
 * frame.
 *
 * The exact boot choreography is still being nailed down against the real
 * UnityPlayer behaviour (Stage 1, see PORT_NOTES.md); calls below are guarded
 * and logged so a runtime trace over nxlink can refine the order.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <malloc.h>   // memalign (OC commit-pool)
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "imports.h"
#include "jni_fake.h"
#include "saltynx_fps.h"
#include "android_native_input.h"   // Switch HID -> Unity nativeInjectEvent (touch)

extern void oc_sweep_foreign(void);  // imports.c: fence kernel mappings inside OC windows

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

// mmap arena carved out of the heap by __libnx_initheap (see config.h, imports.c)
size_t g_mmap_big_align = MMAP_ARENA_ALIGN;
size_t g_total_heap_bytes = 0;
void *g_mmap_arena_base = NULL;
size_t g_mmap_arena_size = 0;

// loaded modules
so_module unity_mod;  // libunity.so   (engine)
so_module il2cpp_mod; // libil2cpp.so  (game code)
so_module cri_mod;    // libcri_ware_unity.so (audio/video middleware)
so_module burst_mod;  // lib_burst_generated.so (Burst jobs)

// Resolved from libil2cpp right after il2cpp_init (see below); used by
// streaming_assets_path_hook to mint the StreamingAssets base string.
static void *(*il2cpp_string_new_fn)(const char *) = NULL;
static void *(*il2cpp_object_get_class_fn)(void *) = NULL;
static const char *(*il2cpp_class_get_name_fn)(void *) = NULL;

// ---------------------------------------------------------------------------
// crash handler: dump registers + a stack-scan backtrace (return addresses
// that fall inside a loaded module), mapped to module+offset. Far more useful
// than the emulator's broken unwind for the .so code.
// ---------------------------------------------------------------------------
__attribute__((aligned(16))) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

// Our own NRO (loader+shims) isn't a so_module, so frames in it printed as raw
// hex -- which hid WHICH wait primitive (sem/cond/futex) a stalled thread sits
// in. Resolve the NRO .text range via svcQueryMemory(&log_addr) so those frames
// print as "NRO + 0x<off>", mappable to a function via `nm xdive_nx.elf`.
// DIAGNOSTIC -- deletable.
static u64 g_nro_base, g_nro_size;
static int in_nro(u64 v, u64 *off) {
  if (!g_nro_base) {
    MemoryInfo mi; u32 pi;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)&in_nro)))
      { g_nro_base = mi.addr; g_nro_size = mi.size; }
  }
  if (g_nro_base && v >= g_nro_base && v < g_nro_base + g_nro_size) { *off = v - g_nro_base; return 1; }
  return 0;
}

static void log_addr(const char *tag, u64 v) {
  so_module *m = so_find_module_by_addr((void *)v);
  u64 off;
  if (m)
    debugPrintf("  %s = %.20s + 0x%lx\n", tag, m->name, (unsigned long)(v - (u64)m->load_virtbase));
  else if (in_nro(v, &off))
    debugPrintf("  %s = NRO + 0x%lx\n", tag, (unsigned long)off);
  else
    debugPrintf("  %s = %lx\n", tag, (unsigned long)v);
}

// Safe 8-byte read: verify the address is mapped+readable before deref (for the
// frame-pointer walk in start_movenext_logger, which must not fault).
static int safe_read_ptr(uintptr_t addr, uintptr_t *out) {
  if (addr & 7) return 0;
  MemoryInfo mi; u32 pi;
  if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return 0;
  if (mi.type == 0 || (mi.perm & Perm_R) == 0) return 0;            // unmapped / not readable
  if (addr + 8 > mi.addr + mi.size) return 0;
  *out = *(volatile uintptr_t *)addr;
  return 1;
}

// DIAGNOSTIC: log the FP (x29) caller chain from wherever this is called, mapping each
// return address to module+offset. Used to find WHO drives the per-frame engine reload
// (the libunity caller of nativeApplicationUnload / pauseJavaAndCallUnloadCallback). Uses
// safe_read_ptr so a bad frame can't fault. Exported for jni_fake.c. [[xdive-nx-port]]
void nx_log_caller_chain(const char *tag) {
  debugPrintf("== caller chain: %s ==\n", tag);
  uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
  for (int depth = 0; depth < 24 && fp >= 0x1000 && (fp & 7) == 0; depth++) {
    uintptr_t nextfp, lr;
    if (!safe_read_ptr(fp, &nextfp) || !safe_read_ptr(fp + 8, &lr)) break;
    char t[12]; snprintf(t, sizeof t, "  c[%d]", depth);
    log_addr(t, (u64)lr);
    if (nextfp <= fp) break;
    fp = nextfp;
  }
  // The engine reaches its JNI calls through a thin CallVoidMethodV thunk
  // (libunity 0x685db0) that saves x30 but never sets x29, so the FP walk skips the
  // real caller. Stack-scan for return addresses into libunity/il2cpp to recover the
  // function that actually decided to unload. Capped; read-guarded.
  debugPrintf("  -- stack scan (libunity/il2cpp return addrs) --\n");
  uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
  int hits = 0;
  for (int i = 0; i < 400 && hits < 24; i++) {
    uintptr_t v;
    if (!safe_read_ptr(sp + (uintptr_t)i * 8, &v)) continue;
    so_module *m = so_find_module_by_addr((void *)v);
    if (m == &unity_mod || m == &il2cpp_mod) {
      debugPrintf("    s%d = %.14s + 0x%lx\n", i, m->name,
                  (unsigned long)(v - (uintptr_t)m->load_virtbase));
      hits++;
    }
  }
}

// Decode a faulting load/store to the data address it accessed (common AArch64 forms:
// unsigned-imm, unscaled/pre/post 9-bit, and LDP/STP). Lets the crash log show the exact
// bad pointer for a data abort instead of only the PC. Returns 1 + *out on success.
static int nx_decode_fault_addr(u32 insn, ThreadExceptionDump *ctx, u64 *out) {
  u32 Rn = (insn >> 5) & 0x1F;
  u64 base = (Rn == 31) ? ctx->sp.x : ctx->cpu_gprs[Rn].x;
  if ((insn & 0x3B000000) == 0x39000000) {            // LDR/STR (unsigned immediate)
    u32 size = insn >> 30;
    *out = base + (((u64)((insn >> 10) & 0xFFF)) << size); return 1;
  }
  if ((insn & 0x3B200000) == 0x38000000) {            // LDUR/STUR + pre/post (9-bit signed)
    s64 imm = ((s64)((insn >> 12) & 0x1FF) << 55) >> 55;
    *out = base + imm; return 1;
  }
  if ((insn & 0x3A000000) == 0x28000000) {            // LDP/STP (7-bit signed, scaled)
    s64 imm = ((s64)((insn >> 15) & 0x7F) << 57) >> 57;
    *out = base + imm * (((insn >> 30) == 0) ? 4 : 8); return 1;
  }
  return 0;
}

// How many 8-byte words starting at `addr` are safe to read (i.e. lie inside one mapped,
// readable region), capped at `cap`. The all-thread watchdog dump used to blindly read 384
// words off each thread's SP; on a thread whose stack had gone away that faulted INSIDE the
// dump and killed the process mid-log (observed: log truncated at worker[15]).
static int nx_stack_words(u64 addr, int cap) {
  MemoryInfo mi; u32 pi;
  if (addr < 0x1000 || (addr & 7)) return 0;
  if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return 0;
  if (mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) return 0;
  u64 avail = (mi.addr + mi.size) - addr;
  int words = (int)(avail / 8);
  return words > cap ? cap : words;
}

// libnx keeps its per-thread bookkeeping in ThreadVars at TPIDRRO_EL0+0x1E0.
// Every newlib stdio call reaches it through __syscall_getreent(), which
// compares .magic and calls diagAbortWithResult() -> svcBreak when it differs:
// the process dies instantly with nothing written to the log.  mutexLock() and
// condvarWaitTimeout() read .handle from the same 32 bytes and svcBreak the
// same way once it goes stale.  Both were seen at once on hardware (two threads
// broke in mutexLock, two more inside this handler's first debugPrintf), so the
// crash path has to assume the TLS may already be gone.
#define NX_TV_MAGIC 0x21545624u
typedef struct { u32 magic; u32 handle; void *thread_ptr; void *reent; void *tls_tp; } NxThreadVars;
static inline NxThreadVars *nx_threadvars(void) {
  u8 *tls;
  __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tls));
  return (NxThreadVars *)(tls + 0x1E0);
}
static void *g_crash_reent;  // main thread's _reent, borrowed to report a dead TLS

void __libnx_exception_handler(ThreadExceptionDump *ctx) {
  // __nx_exception_stack is ONE process-wide buffer.  A second faulting thread
  // re-enters on the same stack and both dumps are destroyed; park everyone
  // after the first.
  static volatile int entered = 0;
  if (__atomic_exchange_n(&entered, 1, __ATOMIC_ACQ_REL))
    while (1) svcSleepThread(1000000000ULL);

  NxThreadVars *tv = nx_threadvars();
  const u32 tv_magic = tv->magic, tv_handle = tv->handle;
  const int tls_bad = (tv_magic != NX_TV_MAGIC);
  if (tls_bad && g_crash_reent) {
    // Borrow the main thread's reent so stdio survives long enough to report
    // this. We hold the guard and the process is already dead, so the aliasing
    // is safe; without it the debugPrintf below svcBreaks and we learn nothing.
    tv->magic = NX_TV_MAGIC;
    tv->reent = g_crash_reent;
  }
  debugForceLog(1);
  debugPrintf("\n!!! GUEST EXCEPTION: error_desc=0x%x\n", ctx->error_desc);
  log_addr("PC", ctx->pc.x);
  if (tls_bad) {
    const u32 *w = (const u32 *)tv;
    debugPrintf("  !!! ThreadVars CORRUPT at %p: magic=0x%08x (want 0x%08x) handle=0x%08x\n",
                (void *)tv, tv_magic, NX_TV_MAGIC, tv_handle);
    debugPrintf("      raw: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  }
  log_addr("LR", ctx->lr.x);
  debugPrintf("  SP = %lx  FP = %lx\n", (unsigned long)ctx->sp.x, (unsigned long)ctx->fp.x);
  // raw GPRs (4/line) so the faulting pointer can be recomputed offline
  for (int i = 0; i < 29; i += 4)
    debugPrintf("  x%-2d=%016lx x%-2d=%016lx x%-2d=%016lx x%-2d=%016lx\n",
                i,   (unsigned long)ctx->cpu_gprs[i].x,
                i+1, (unsigned long)(i+1<29?ctx->cpu_gprs[i+1].x:0),
                i+2, (unsigned long)(i+2<29?ctx->cpu_gprs[i+2].x:0),
                i+3, (unsigned long)(i+3<29?ctx->cpu_gprs[i+3].x:0));
  // Get the registers onto the SD card before running anything that can
  // fault again: a nested exception kills the process outright, and the
  // 16 KB stdio buffer (flushed only every 64 lines) takes the whole dump
  // with it -- that is why hardware runs end mid-line with no dump at all.
  debugFlush();
  /* If the fault occurred under GLES/Mesa, this identifies the API call and
     exact dynamic/index-buffer lifecycle leading into the driver. */
  gl_diag_dump();
  debugFlush();
  // faulting instruction + the data address it touched. PC may be in a loaded .so OR in the
  // NRO itself (switch-mesa / our shims are linked in) -- the .so-only check used to silently
  // skip the decode for exactly the Mesa faults we most need it for.
  {
    u64 noff;
    if (so_find_module_by_addr((void *)ctx->pc.x) || in_nro(ctx->pc.x, &noff)) {
      u32 insn = *(const volatile u32 *)ctx->pc.x;
      u64 fa = 0; int ok = nx_decode_fault_addr(insn, ctx, &fa);
      debugPrintf("  faulting insn = 0x%08x\n", insn);
      if (ok) {
        log_addr("  FAULT-ADDR", fa);
        debugPrintf("  FAULT-ADDR = 0x%lx\n", (unsigned long)fa);
      }
    }
  }
  for (int i = 0; i < 29; i++)
    if (so_find_module_by_addr((void *)ctx->cpu_gprs[i].x)) {
      char t[8]; snprintf(t, sizeof(t), "X%d", i);
      log_addr(t, ctx->cpu_gprs[i].x);
    }
  debugFlush();
  // stack scan: any word pointing into a module is a likely return address
  debugPrintf("  --- stack scan ---\n");
  const u64 spv = ctx->sp.x;
  {
    const int words = nx_stack_words(spv, 384);   // never read past the mapped stack
    const u64 *sp = (const u64 *)spv;
    for (int i = 0; i < words; i++) {
      so_module *m = so_find_module_by_addr((void *)sp[i]);
      if (m)
        debugPrintf("  stk[%d] = %.20s + 0x%lx\n", i, m->name, (unsigned long)(sp[i] - (u64)m->load_virtbase));
    }
  }
  debugPrintf("  --- end ---\n");
  debugFlush();
  // park the thread so the log is preserved
  while (1) svcSleepThread(1000000000ULL);
}

// ---------------------------------------------------------------------------
// hang watchdog: a soft hang leaves the engine wedged inside the first
// nativeRender with no further log output. After a grace period with no frame,
// snapshot the engine thread's CPU context + stack (svcGetThreadContext3) to
// see exactly where the managed code is stuck. Diagnostic only; deletable.
// ---------------------------------------------------------------------------
static volatile u64 g_frame = 0;
static Handle g_engine_handle = 0;
#define MAX_WD_THREADS 96
static Handle g_wd_threads[MAX_WD_THREADS];
static volatile int g_wd_count = 0;

// Keep a rolling window as well as the original first-96 list. Gameplay starts
// hundreds of short-lived Unity bundle workers; a join stall therefore targets
// a thread created long after the fixed list filled up.
#define MAX_WD_RECENT 64
typedef struct {
  volatile u64 seq;             // 0 while this ring slot is being replaced
  Handle handle;
  uintptr_t pthread_id;
  uintptr_t entry;
  uintptr_t arg;
} WdRecentThread;
static WdRecentThread g_wd_recent[MAX_WD_RECENT];
static volatile u64 g_wd_recent_next = 0;
static volatile uintptr_t g_engine_join_target = 0;

// each worker thread (mono pool, GC) registers its real handle so the watchdog
// can snapshot all of them and find which one holds the mutex the engine waits on
void watchdog_register_thread(u32 h, uintptr_t pthread_id, void *entry, void *arg) {
  int i = __sync_fetch_and_add(&g_wd_count, 1);
  if (i < MAX_WD_THREADS) g_wd_threads[i] = (Handle)h;

  const u64 seq = __atomic_add_fetch(&g_wd_recent_next, 1, __ATOMIC_RELAXED);
  WdRecentThread *r = &g_wd_recent[(seq - 1) % MAX_WD_RECENT];
  __atomic_store_n(&r->seq, 0, __ATOMIC_RELEASE);
  r->handle = (Handle)h;
  r->pthread_id = pthread_id;
  r->entry = (uintptr_t)entry;
  r->arg = (uintptr_t)arg;
  __atomic_store_n(&r->seq, seq, __ATOMIC_RELEASE);
}

// pthread_join_fake calls this on entry/return. Restrict the tracked target to
// the engine thread so unrelated worker cleanup cannot overwrite the evidence.
void watchdog_join_event(u32 owner, uintptr_t target, int entering) {
  if ((Handle)owner != g_engine_handle) return;
  if (entering) {
    __atomic_store_n(&g_engine_join_target, target, __ATOMIC_RELEASE);
  } else {
    uintptr_t expected = target;
    __atomic_compare_exchange_n(&g_engine_join_target, &expected, 0, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
}

static void dump_thread_context(const ThreadContext *ctx, int stackwords) {
  log_addr("PC", ctx->pc.x);
  log_addr("LR", ctx->lr);
  debugPrintf("  SP = %lx  FP = %lx\n", (unsigned long)ctx->sp, (unsigned long)ctx->fp);
  // X0..X2 raw: for a thread parked in svcArbitrateLock, X0 = the lock owner's
  // thread handle (tag) and X1 = the mutex address -> identifies the holder
  debugPrintf("  X0=%lx X1=%lx X2=%lx\n", (unsigned long)ctx->cpu_gprs[0].x,
              (unsigned long)ctx->cpu_gprs[1].x, (unsigned long)ctx->cpu_gprs[2].x);
  for (int i = 0; i < 29; i++)
    if (so_find_module_by_addr((void *)ctx->cpu_gprs[i].x)) {
      char t[8]; snprintf(t, sizeof(t), "X%d", i);
      log_addr(t, ctx->cpu_gprs[i].x);
    }
  // clean call chain via the frame-pointer (x29) chain: [fp]=caller fp, [fp+8]=lr.
  // Far less noisy than the raw stack scan -- this is the real backtrace.
  u64 fp = ctx->fp;
  for (int depth = 0; depth < 40 && nx_stack_words(fp, 2) >= 2; depth++) {  // guard: fp may be dead
    const u64 nextfp = ((const u64 *)fp)[0];
    const u64 lr     = ((const u64 *)fp)[1];
    so_module *m = so_find_module_by_addr((void *)lr);
    u64 noff;
    if (m)
      debugPrintf("  bt[%d] = %.20s + 0x%lx\n", depth, m->name,
                  (unsigned long)(lr - (u64)m->load_virtbase));
    else if (in_nro(lr, &noff))
      debugPrintf("  bt[%d] = NRO + 0x%lx\n", depth, (unsigned long)noff);
    else if (lr)
      debugPrintf("  bt[%d] = %lx\n", depth, (unsigned long)lr);
    if (nextfp <= fp) break; // fp must climb up the stack
    fp = nextfp;
  }
  const u64 spv = ctx->sp;
  {
    const int words = nx_stack_words(spv, stackwords);   // never read past the mapped stack
    const u64 *sp = (const u64 *)spv;
    for (int i = 0; i < words; i++) {
      so_module *m = so_find_module_by_addr((void *)sp[i]);
      u64 noff;
      if (m)
        debugPrintf("  stk[%d] = %.20s + 0x%lx\n", i, m->name,
                    (unsigned long)(sp[i] - (u64)m->load_virtbase));
      else if (in_nro(sp[i], &noff))
        debugPrintf("  stk[%d] = NRO + 0x%lx\n", i, (unsigned long)noff);
    }
  }
}

// pause a thread just long enough to snapshot it (resume before printing so the
// watchdog can't deadlock on a stdio/heap lock the thread was holding)
static void dump_handle(const char *tag, int idx, Handle h, int stackwords) {
  if (!h) return;
  ThreadContext ctx;
  Result pr = svcSetThreadActivity(h, ThreadActivity_Paused);
  Result gr = R_SUCCEEDED(pr) ? svcGetThreadContext3(&ctx, h) : pr;
  if (R_SUCCEEDED(pr)) svcSetThreadActivity(h, ThreadActivity_Runnable);
  debugPrintf("== %s[%d] handle=0x%x ==\n", tag, idx, (unsigned)h);
  if (R_FAILED(gr)) { debugPrintf("  (snapshot failed 0x%x)\n", gr); return; }
  dump_thread_context(&ctx, stackwords);
}

static void dump_engine_join_target(void) {
  const uintptr_t target = __atomic_load_n(&g_engine_join_target, __ATOMIC_ACQUIRE);
  if (!target) return;

  debugPrintf("-- engine pthread_join target=%p --\n", (void *)target);
  WdRecentThread best = {0};
  for (int i = 0; i < MAX_WD_RECENT; i++) {
    const u64 before = __atomic_load_n(&g_wd_recent[i].seq, __ATOMIC_ACQUIRE);
    if (!before || g_wd_recent[i].pthread_id != target) continue;
    WdRecentThread candidate = g_wd_recent[i];
    const u64 after = __atomic_load_n(&g_wd_recent[i].seq, __ATOMIC_ACQUIRE);
    if (before == after && candidate.seq > best.seq) best = candidate;
  }
  if (!best.seq) {
    debugPrintf("  target is older than the %d-thread recent ring\n", MAX_WD_RECENT);
    return;
  }

  debugPrintf("  registered seq=%llu handle=0x%x arg=%p\n",
              (unsigned long long)best.seq, (unsigned)best.handle, (void *)best.arg);
  log_addr("  entry", best.entry);

  // Unity's common thread trampoline keeps its callback argument/function at
  // object+0x38/+0x40. Guarded reads make this harmless for other entry types.
  uintptr_t callback_arg = 0, callback = 0;
  if (best.arg && safe_read_ptr(best.arg + 0x38, &callback_arg) &&
      safe_read_ptr(best.arg + 0x40, &callback)) {
    debugPrintf("  unity-thread callback_arg=%p\n", (void *)callback_arg);
    log_addr("  callback", callback);
  }
  dump_handle("join-target", 0, best.handle, 256);
}

// full=0: engine thread only (cheap; for periodic snapshots while PROGRESSING -- a 512-word engine
// dump + 52 paused workers per snapshot floods the SD log and truncates it, and pausing every
// loader/CRIWARE thread mid-work is disruptive). full=1: every thread (for a real frame-stall).
static void dump_all_threads_ex(const char *why, int full) {
  debugPrintf("\n!!! WATCHDOG: %s -- dumping %s\n", why, full ? "ALL threads" : "engine thread");
  dump_handle("engine", 0, g_engine_handle, full ? 512 : 64);
  if (full) dump_engine_join_target();
  if (full) {
    int n = g_wd_count; if (n > MAX_WD_THREADS) n = MAX_WD_THREADS;
    debugPrintf("-- %d worker threads --\n", n);
    for (int i = 0; i < n; i++)
      dump_handle("worker", i, g_wd_threads[i], 64);
  }
  debugPrintf("!!! WATCHDOG end\n");
}
static void dump_all_threads(const char *why) { dump_all_threads_ex(why, 1); }

// GUARANTEED state-11 unblock: set AssetsBundleManager.IsLoadManifest(+0x58) directly on the live
// singleton. The boot's state-11 gate (0xDB5F78) AND ConsolePackageManager.Init (0x13368AC) both poll
// this byte, but the manifest bundle's async load never completes on the port, so the coroutine never
// sets it (and the sync-load redirect bailed on a null bundle). Reach the instance exactly as
// get_Instance does (RGCTX static-field walk, RE-verified): .data slot 0x3C16E58 holds S -> MethodInfo*
// (*S) -> klass(+0x18) -> rgctx_data(+0xC0) -> resolvedClass(rgctx[0]) -> static_fields(+0xB8) ->
// _instance(+0). Pure fault-safe reads (no managed call), so it's safe from the watchdog thread; the
// instance is already cached by the time boot reaches state 11, so nothing is constructed. [[xdive-nx-port]]
// Reach a MonoBehaviourSingleton<T> live instance from its get_Instance .data cache slot, exactly as
// get_Instance does: slot -> S -> MethodInfo(*S) -> klass(+0x18) -> rgctx(+0xC0) -> resolvedClass([0])
// -> static_fields(+0xB8) -> _instance([0]). Pure fault-safe reads.
static void *nx_singleton_instance(uint32_t slot) {
  uintptr_t base = (uintptr_t)il2cpp_mod.load_virtbase;
  uintptr_t S = 0, mi = 0, klass = 0, rgctx = 0, rcls = 0, sflds = 0, inst = 0;
  if (!safe_read_ptr(base + slot, &S)      || !S)     return NULL;
  if (!safe_read_ptr(S, &mi)               || !mi)    return NULL;
  if (!safe_read_ptr(mi + 0x18, &klass)    || !klass) return NULL;
  if (!safe_read_ptr(klass + 0xC0, &rgctx) || !rgctx) return NULL;
  if (!safe_read_ptr(rgctx + 0x0, &rcls)   || !rcls)  return NULL;
  if (!safe_read_ptr(rcls + 0xB8, &sflds)  || !sflds) return NULL;
  if (!safe_read_ptr(sflds + 0x0, &inst)   || !inst)  return NULL;
  return (void *)inst;
}

static int safe_read_u32(uintptr_t addr, uint32_t *out) {
  uintptr_t w = 0;
  if (!safe_read_ptr(addr & ~(uintptr_t)7, &w)) return 0;
  *out = (uint32_t)((addr & 4) ? (w >> 32) : w);
  return 1;
}

static int nx_is_boot_done(void) {
  /* GOT slot 0x3BC0880 -> Method$MonoBehaviourSingleton<OrangeSceneManager>.get_Instance() */
  void *sm = nx_singleton_instance(0x3BC0880);
  if (!sm) return 0;
  uintptr_t ns = 0;
  if (!safe_read_ptr((uintptr_t)sm + 0x18, &ns) || !ns) return 0; /* NowScene */
  uint32_t len = 0;
  if (!safe_read_u32(ns + 0x10, &len) || len == 0 || len > 128) return 0;
  char name[64];
  uint32_t n = len < 63 ? len : 63;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t u = 0;
    uintptr_t a = ns + 0x14 + (uintptr_t)i * 2;
    if (!safe_read_u32(a & ~(uintptr_t)3, &u)) return 0;
    uint16_t ch = (uint16_t)((a & 2) ? (u >> 16) : (u & 0xFFFF));
    name[i] = (ch < 128) ? (char)ch : '?';
  }
  name[n] = '\0';
  return strcmp(name, "bootup") != 0 && strcmp(name, "splash") != 0 &&
         strcmp(name, "notice") != 0 && strcmp(name, "switch") != 0;
}

/* Exposed to android_native_input.c: true when inside a playable battle stage
 * (auto-switches controller from virtual cursor to full gamepad). */
int nx_is_battle_scene(void) {
  void *sm = nx_singleton_instance(0x3BC0880);
  if (sm) {
    uintptr_t w = 0;
    if (safe_read_ptr((uintptr_t)sm + 0x30, &w)) {
      if ((w >> 8) & 0xFF) return 1; /* IsBattleScene (+0x31) */
    }
  }
  /* Also check live InputManager.VirtualPadSystem (GOT slot 0x3C17630, field +0x18) */
  void *im = nx_singleton_instance(0x3C17630);
  if (im) {
    uintptr_t vpad = 0, cptr = 0;
    if (safe_read_ptr((uintptr_t)im + 0x18, &vpad) && vpad &&
        safe_read_ptr(vpad + 0x10, &cptr) && cptr)
      return 1;
  }
  return 0;
}

static AppletHookCookie g_applet_hook;
static volatile int g_focus_event = 0; /* 1=gained, -1=lost */

static void nx_applet_hook_cb(AppletHookType hook, void *param) {
  (void)param;
  if (hook == AppletHookType_OnFocusState) {
    AppletFocusState st = appletGetFocusState();
    __atomic_store_n(&g_focus_event, (st == AppletFocusState_InFocus) ? 1 : -1, __ATOMIC_RELEASE);
    if (st != AppletFocusState_InFocus) jni_prefs_flush();
  } else if (hook == AppletHookType_OnExitRequest) {
    jni_prefs_flush();
    jni_quit_requested = 1;
  } else if (hook == AppletHookType_OnOperationMode) {
    if (!nx_is_loading())
      perf_init_handheld_460();
    debugPrintf("[applet] operation mode changed -> %s (keeping %dx%d EGL surface)\n",
                appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld",
                screen_width, screen_height);
  }
}

// The boot's state-11 handler (OrangeBootup.<Start>d__1.MoveNext @0xDB5B74) is a 7-manager readiness
// BARRIER: it polls a ready-bool on each of 5 singletons (via get_Instance) and re-yields WaitForEndOfFrame
// until ALL are set. On the port these flags never flip even though the managers are functionally up (the
// data loaded) -- same class of bug as IsLoadManifest (set by an async path that never completes). NOP'ing
// the gate cbz's corrupts control flow (breaks LoadDesignsData sequencing), so instead SET each real flag
// on the live instance -- the gate then passes naturally. Gates RE'd from the handler (slot, byte offset):
//   0xDB5F78 0x3C16E58+0x58  0xDB6070 0x3C23828+0x20  0xDB614C 0x3C23828+0x21  0xDB650C 0x3C2FC10+0x22
//   0xDB6610 0x3BBF298+0x18  0xDB66E8 0x3C2FC10+0x21  0xDB67C0 0x3C16290+0x18
// Logs the manager class name (via the object's Il2CppClass at inst+0) the first time each is set so we
// know exactly what we forced (in case a truly-uninitialised manager NREs downstream). [[xdive-nx-port]]
static const struct { uint32_t slot, foff; } NX_BOOT_GATES[7] = {
  { 0x3C16E58, 0x58 }, { 0x3C23828, 0x20 }, { 0x3C23828, 0x21 }, { 0x3C2FC10, 0x22 },
  { 0x3BBF298, 0x18 }, { 0x3C2FC10, 0x21 }, { 0x3C16290, 0x18 },
};
static void *g_gate_inst[7];      // cached singleton instances (resolved once)
static const char *g_gate_name[7];
// Called EVERY FRAME (before nativeRender): the state-11 barrier polls these 7 manager ready-bools each
// frame and a manager's Update re-CLEARS its bool each frame, faster than the 2 s watchdog could re-set
// it -- so we re-assert all 7 every frame. Instances are cached (cheap: mostly 7 byte writes). Logs
// (capped) whenever a flag was found NOT already 1, so we can see WHICH manager keeps clearing it.
static void nx_force_boot_gates(void) {
  static int g_boot_done;
  static int logcap[7];
  if (g_boot_done) return;
  if (nx_is_boot_done()) {
    g_boot_done = 1;
    debugPrintf("GATE: boot scene finished, stopping gate asserts (frame %llu)\n", (unsigned long long)g_frame);
    return;
  }
  for (unsigned i = 0; i < 7; i++) {
    if (!g_gate_inst[i]) {
      g_gate_inst[i] = nx_singleton_instance(NX_BOOT_GATES[i].slot);
      if (!g_gate_inst[i]) continue;
      uintptr_t ocls = 0;
      g_gate_name[i] = (safe_read_ptr((uintptr_t)g_gate_inst[i], &ocls) && ocls && il2cpp_class_get_name_fn)
                       ? il2cpp_class_get_name_fn((void *)ocls) : "?";
    }
    volatile uint8_t *flag = (volatile uint8_t *)((uintptr_t)g_gate_inst[i] + NX_BOOT_GATES[i].foff);
    uint8_t was = *flag;
    *flag = 1;
    if (was != 1 && logcap[i] < 6) {
      debugPrintf("GATE-RESET: %s slot=0x%x +0x%x was=%u -> 1 (frame %llu)\n",
                  g_gate_name[i], NX_BOOT_GATES[i].slot, NX_BOOT_GATES[i].foff, was, (unsigned long long)g_frame);
      logcap[i]++;
    }
  }
}

static void watchdog_main(void *arg) {
  (void)arg;
  // Detect a STALL (frame count not advancing), not just "zero frames" -- the
  // engine can render a few frames and then wedge inside a later nativeRender.
  // ALSO: the game can keep RENDERING (frames advance) while a loader thread /
  // boot coroutine is wedged waiting on something that never signals (e.g. the
  // asset-bundle manifest load). A frame-stall watchdog never fires for that, so
  // also take a few PERIODIC all-thread snapshots so we can see what the loader
  // threads are blocked on. DIAGNOSTIC -- deletable.
  int boot_wait = 0;
  while (g_frame == 0) {
    svcSleepThread(1000000000ULL);
    if (config.debug_log && ++boot_wait == 14) {
      debugFlush();
      dump_all_threads("boot stalled at frame 0 for 14s");
      debugFlush();
    }
  }
  u64 last = g_frame;
  int stall = 0, dumped = 0;
  for (;;) {
    svcSleepThread(2000000000ULL); // poll every 2 s
    oc_sweep_foreign();  // fence kernel mappings that appeared inside OC windows
    if (!config.debug_log) continue; // never pause threads for stall dumps during normal play
    u64 cur = g_frame;
    if (cur != last) { last = cur; stall = 0; dumped = 0; continue; } // progressing
    if (++stall < 3 || dumped) continue;                  // dump after ~6 s stalled
    char buf[64];
    snprintf(buf, sizeof buf, "frame stalled at %llu for 6s", (unsigned long long)cur);
    dump_all_threads(buf);
    dumped = 1;
  }
}

// Drive Swappy's Choreographer vsync at ~60 Hz (jni_drive_choreographer is a
// no-op until Unity registers the FrameCallback proxy). Without this the frame
// pacer blocks in nativeRender forever waiting for a vsync we otherwise never
// deliver. Runs .so code via the JNIBridge invoke, so it needs bionic TLS.
static void choreographer_driver_main(void *arg) {
  (void)arg;
  install_bionic_tls();
  gc_register_thread((unsigned long)pthread_self(), threadGetCurHandle());
  const uint64_t kPeriodNs = 16666667ULL; // exact 60.00 Hz matching Switch display VSync
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t next_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec + kPeriodNs;
  for (;;) {
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    if (next_ns > now_ns) {
      svcSleepThread(next_ns - now_ns);
    } else if (now_ns - next_ns > 100000000ULL) {
      /* Fell >100 ms behind (e.g. Home menu sleep): resync instead of bursting callbacks. */
      next_ns = now_ns;
    }
    next_ns += kPeriodNs;
    jni_drive_choreographer();
  }
}

// separate the newlib heap from the .so load zone (same scheme as gtactw)
void __libnx_initheap(void) {
  void *addr;
  size_t size = 0, fake_heap_size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  extern char *fake_heap_start;
  extern char *fake_heap_end;

  // Layout the heap as: [newlib heap] [.so load zone] [256MB-aligned mmap arena].
  // The mmap arena backs Unity's big aligned allocator pools; carving it here
  // (instead of memalign) sidesteps a newlib malloc limit at exactly 2 GB and
  // lets us hand it back already 256MB-aligned. See imports.c for the allocator.
  // Detect 36-bit vs 39-bit Horizon address space before carving the arena.
  // Unity's 12-bit L2 region table covers 4096 * granularity:
  //   64 MB  (1<<26) -> max 256 GB (fits 36-bit processes, tightest packing)
  //   128 MB (1<<27) -> max 512 GB (required on 39-bit processes/forwarders so
  //                     heap/stack addresses > 256 GB never wrap the table!)
  const size_t MB = 1024 * 1024;
  g_total_heap_bytes = size;
  {
    u64 max_va = (u64)(uintptr_t)addr + (u64)size;
    static const InfoType kBases[4] = {
      InfoType_AslrRegionAddress, InfoType_StackRegionAddress,
      InfoType_HeapRegionAddress, InfoType_AliasRegionAddress,
    };
    static const InfoType kSizes[4] = {
      InfoType_AslrRegionSize, InfoType_StackRegionSize,
      InfoType_HeapRegionSize, InfoType_AliasRegionSize,
    };
    for (int i = 0; i < 4; i++) {
      u64 b = 0, s = 0;
      if (R_SUCCEEDED(svcGetInfo(&b, kBases[i], CUR_PROCESS_HANDLE, 0)) &&
          R_SUCCEEDED(svcGetInfo(&s, kSizes[i], CUR_PROCESS_HANDLE, 0)) && b + s > max_va)
        max_va = b + s;
    }
    g_mmap_big_align = (max_va > (1ULL << 38)) ? ((size_t)128 * MB) : ((size_t)64 * MB);
  }
  const size_t big_align = g_mmap_big_align;
  size_t so_zone   = MEMORY_MB * MB;          // .so load_base images (~94 MB used)

  // Balance newlib heap vs eager mmap arena cleanly for both 4 GB and 8 GB Switches:
  // OC handles Unity's big PROT_NONE pools (live peak ~353 MB), so the eager mmap
  // arena only holds small/immediate maps + Boehm GC slabs. Capping the eager arena
  // to 512 MB on 4 GB units leaves ~1.7+ GB free newlib heap (after the 768 MB OC
  // commit pool) for Mesa, GPU BOs, CRIWARE, and IL2CPP.
  const int is_8gb = (size >= (size_t)4608 * MB);
  const size_t newlib_floor = (is_8gb ? 2560 : 1792) * MB;
  size_t arena_sz = is_8gb ? MMAP_ARENA_RESERVE : ((size_t)512 * MB);

  if (size > so_zone + big_align + newlib_floor + 256 * MB) {
    size_t avail = size - so_zone - big_align - newlib_floor;
    if (arena_sz > avail) arena_sz = avail & ~(big_align - 1);  // clamp to RAM
    fake_heap_size = size - so_zone - arena_sz - big_align;     // newlib gets the rest (>= floor)
  } else {
    // heap too small for a dedicated arena (e.g. applet mode): skip it, the
    // mmap allocator falls back to memalign
    fake_heap_size = (size > so_zone) ? size - so_zone : size / 2;
    arena_sz = 0;
  }

  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (void *)ALIGN_MEM((uintptr_t)addr + fake_heap_size, 0x1000);
  heap_so_limit = so_zone;

  if (arena_sz) {
    g_mmap_arena_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base + so_zone, big_align);
    g_mmap_arena_size = arena_sz;
  }
}

static void check_data(void) {
  const char *files[] = {
    UNITY_SO_NAME,
    IL2CPP_SO_NAME,
    CRI_SO_NAME,
    BURST_SO_NAME,
    IL2CPP_DATA_DIR "/Managed/Metadata/global-metadata.dat",
  };
  struct stat st;
  for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++) {
    const int ok = stat(files[i], &st) == 0;
    debugPrintf("check_data: %s -> %s\n", files[i], ok ? "ok" : "MISSING");
    if (!ok) {
      fatal_error("Could not find\n%s.\nCheck your data files.", files[i]);
      break;
    }
  }
}

static void check_syscalls(void) {
  const int map = envIsSyscallHinted(0x77);
  const int unmap = envIsSyscallHinted(0x78);
  const int setperm = envIsSyscallHinted(0x73);
  const int waitaddr = envIsSyscallHinted(0x34);
  const int signaladdr = envIsSyscallHinted(0x35);
  const int handle = envGetOwnProcessHandle() != INVALID_HANDLE;
  debugPrintf("syscalls: map=%d unmap=%d setperm=%d waitaddr=%d signaladdr=%d ownhandle=%d heapoverride=%d\n",
      map, unmap, setperm, waitaddr, signaladdr, handle, envHasHeapOverride());
  if (!map)     fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!unmap)   fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!setperm) fatal_error("svcSetProcessMemoryPermission is unavailable.");
  // a missing own-process handle is not fatal: so_util falls back to the
  // current-process pseudo handle (needed for Ryujinx's direct-NRO launch).
  if (!handle)
    debugPrintf("note: no own-process handle; using CUR_PROCESS_HANDLE fallback\n");
}

static void set_screen_size(int w, int h) {
  if (w <= 0 || h <= 0 || w > 1920 || h > 1080) {
    if (appletGetOperationMode() == AppletOperationMode_Console) {
      screen_width = 1920; screen_height = 1080;
    } else {
      screen_width = 1280; screen_height = 720;
    }
  } else {
    screen_width = w; screen_height = h;
  }
  debugPrintf("screen mode: %dx%d\n", screen_width, screen_height);
}

// load a module at the next aligned offset in the .so heap, advancing the
// cursor. aborts on failure.
static void load_module(so_module *mod, const char *name, void **cursor, size_t *remaining) {
  void *base = (void *)ALIGN_MEM((uintptr_t)*cursor, 0x1000);
  size_t used = (uintptr_t)base - (uintptr_t)*cursor;
  if (used >= *remaining)
    fatal_error("Out of .so heap loading\n%s.", name);
  size_t avail = *remaining - used;
  if (so_load(mod, name, base, avail) < 0)
    fatal_error("Could not load\n%s.", name);
  *cursor = (void *)((uintptr_t)base + mod->load_size);
  *remaining = avail - mod->load_size;
  debugPrintf("loaded %s: base=%p size=%u KB\n", name, mod->load_virtbase, (unsigned)(mod->load_size / 1024));
}

// ---------------------------------------------------------------------------
// Unity native entry points (captured from RegisterNatives). Signatures follow
// the JNI calling convention: (JNIEnv*, jobject/jclass, args...). Names are the
// Java method names registered by libunity.
// ---------------------------------------------------------------------------

// signatures recovered from RegisterNatives (see PORT_NOTES §8):
//   initJni (Landroid/content/Context;)V
//   nativeRecreateGfxState (ILandroid/view/Surface;)V
//   nativeSendSurfaceChangedEvent ()V        (no surface arg!)
//   nativeRender ()Z   nativeResume ()V   nativeFocusChanged (Z)V
typedef void (*fn_void)(void *env, void *obj);
typedef int  (*fn_bool)(void *env, void *obj);            // returns jboolean
typedef void (*fn_initjni)(void *env, void *obj, void *context);
typedef void (*fn_recreate_gfx)(void *env, void *obj, int api, void *surface);
typedef void (*fn_focus)(void *env, void *obj, int focused);

static fn_initjni         initJni;
static fn_bool            nativeRender;
static fn_bool            nativePause;
static fn_void            nativeResume;
static fn_bool            nativeDone;
static fn_recreate_gfx    nativeRecreateGfxState;
static fn_void            nativeSendSurfaceChangedEvent;
static fn_focus           nativeFocusChanged;
// nativeInjectEvent(env, thiz, InputEvent[, deviceId]) -> jboolean. Recovered the
// same way as every other entry point: captured at RegisterNatives time (the boot
// log shows "nativeInjectEvent (Landroid/view/InputEvent;)Z -> 0x..."). The trailing
// int is harmless on arm64 (unused register), so a 4-arg typedef is always safe.
static nx_inject_fn       nativeInjectEvent;

static void resolve_natives(void) {
  initJni                       = jni_get_native("initJni");
  nativeSendSurfaceChangedEvent = jni_get_native("nativeSendSurfaceChangedEvent");
  nativeRender                  = jni_get_native("nativeRender");
  nativePause                   = jni_get_native("nativePause");
  nativeResume                  = jni_get_native("nativeResume");
  nativeDone                    = jni_get_native("nativeDone");
  nativeRecreateGfxState        = jni_get_native("nativeRecreateGfxState");
  nativeFocusChanged            = jni_get_native("nativeFocusChanged");
  nativeInjectEvent             = (nx_inject_fn)jni_get_native("nativeInjectEvent");
}

// ---------------------------------------------------------------------------
// locate the game data: the loader reads libunity.so & friends through
// relative paths, so we chdir into wherever they live. hbmenu/title-override
// leaves cwd at the .nro folder; Ryujinx may leave it at the SD root. Try the
// .nro's own directory (argv[0]) first, then a few well-known spots.
// ---------------------------------------------------------------------------

static int dir_has_game(const char *dir) {
  char path[544];
  struct stat st;
  snprintf(path, sizeof(path), "%s/%s", dir, UNITY_SO_NAME);
  return stat(path, &st) == 0;
}

static void enter_data_dir(int argc, char **argv) {
  if (argc > 0 && argv && argv[0]) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", argv[0]);
    char *slash = strrchr(buf, '/');
    char *bslash = strrchr(buf, '\\');
    if (bslash > slash) slash = bslash;
    if (slash) {
      *slash = 0;
      debugPrintf("argv[0] dir = %s\n", buf);
      if (dir_has_game(buf)) { chdir(buf); return; }
    }
  }
  const char *cands[] = { ".", "/switch/xdive", "switch/xdive", "/xdive", "sdmc:/switch/xdive" };
  for (unsigned i = 0; i < sizeof(cands) / sizeof(*cands); i++) {
    if (dir_has_game(cands[i])) {
      debugPrintf("data dir = %s\n", cands[i]);
      chdir(cands[i]);
      return;
    }
  }
  debugPrintf("WARNING: could not locate %s in any known dir; using cwd\n", UNITY_SO_NAME);
}

// libunity's il2cpp self-check at libunity+0x69d660 does
//   if (!build_path("il2cpp", &buf))      goto fail;   // 0x694e2c
//   if (!dlopen_and_resolve_il2cpp(buf))  goto fail;   // 0x6304f0
//   ... ; fail: AlertDialog "Error"/"Failed to load Il2CPP."  (built @0x69d674)
// The dlopen+dlsym half (0x6304f0) already succeeds here -- our dlopen returns a
// valid handle and dlsym resolves the whole il2cpp_* API globally. il2cpp is
// genuinely up (il2cpp_init returned 1). Only the path-builder (0x694e2c) fails,
// because Unity's cached native-library-dir string is empty in our environment
// (it derives from an internal "InitJni" module-registry lookup we don't drive).
// NOP the early-exit branch at +0x69d664 (`tbz w0,#0,fail`) so flow always falls
// through to the dlopen check, which passes -> the dialog never appears. Done in
// memory after relocation, before so_finalize maps the segment RX. Guarded by an
// exact-opcode check so a future libunity rebuild silently no-ops instead of
// corrupting code. (Not Ryujinx-specific; needed on real hardware too.)
#define IL2CPP_CHECK_BRANCH_OFF 0x69d664
#define IL2CPP_CHECK_BRANCH_TBZ 0x36000080u // tbz w0, #0, 0x69d674
#define AARCH64_NOP             0xd503201fu
static void patch_il2cpp_check(void) {
  // patch load_base (the RW source), NOT load_virtbase: pre-finalize the code
  // segment is mapped read-execute at load_virtbase (or not yet mapped on the
  // svcMapProcessCodeMemory path) -- only load_base is writable. so_finalize then
  // copies load_base into the executable region, carrying the patch.
  uint32_t *site = (uint32_t *)((uint8_t *)unity_mod.load_base + IL2CPP_CHECK_BRANCH_OFF);
  if (*site == IL2CPP_CHECK_BRANCH_TBZ) {
    *site = AARCH64_NOP;
    debugPrintf("patch: il2cpp-check bypass applied @ libunity+0x%x\n", IL2CPP_CHECK_BRANCH_OFF);
  } else {
    debugPrintf("patch: il2cpp-check site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// Swappy ("Optimized Frame Pacing") wedges in its JavaChoreographerThread
// constructor: a `while (!ready) pthread_cond_timedwait()` loop (libunity fn
// 0x6b14c0, wait at 0x6b15a8) spins waiting for the Android HandlerThread we can't
// run to publish its looper/queue -- the field [x19+88] that never fills. The loop
// is entered by `b 0x6b15a8` at 0x6b1598; redirect that to the post-loop
// continuation (0x6b15b8) so the constructor never enters the wait and finishes.
// The downstream per-frame vsync wait is then bounded by the 16 ms cond-wait cap
// (pthread_cond_timedwait_fake) and proceeds on timeout. One branch, reversible.
#define SWAPPY_CTORWAIT_OFF  0x6b1598
#define SWAPPY_CTORWAIT_ORIG 0x14000004u // b 0x6b15a8 (enter wait loop)
#define SWAPPY_CTORWAIT_SKIP 0x14000008u // b 0x6b15b8 (skip to post-loop)
static void patch_swappy_pacing(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)unity_mod.load_base + SWAPPY_CTORWAIT_OFF);
  if (*site == SWAPPY_CTORWAIT_ORIG) {
    *site = SWAPPY_CTORWAIT_SKIP;
    debugPrintf("patch: swappy ctor-wait skipped @ libunity+0x%x\n", SWAPPY_CTORWAIT_OFF);
  } else {
    debugPrintf("patch: swappy ctor-wait site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// THE FRAME-PUMP FIX. Java_..._nativeRender (libunity 0x6B52A0) runs the player loop
// (update/coroutines/Time + render) only if two gates pass; otherwise it bails returning 0
// WITHOUT running the loop. Gate1 @0x6B52BC: `cbnz w0,skip` where w0 = GfxContext.+264
// (a per-thread "context not ready" flag, set after a surface RECREATE during boot --
// InitResolution/Screen.SetResolution makes a 2nd EGL surface; the flag then stays stuck).
// Gate2 @0x6B52C8: `cbz w0,render`. The context is actually valid (bound on engine_main,
// 3 swaps worked), so the gate is a false negative that freezes the whole engine at frame 1
// (frameCount stuck=1, Time frozen, WaitForSeconds never elapses -> black). Force BOTH gates
// to fall through to the real render (0x69E5B8) while STILL calling the gate fns (makeCurrent
// + the gate2 fn run for their side effects; only their skip-returns are ignored). NOP gate1's
// cbnz; turn gate2's cbz into an unconditional branch to the render path. Reversible, guarded.
#define NR_GATE1_OFF  0x6B52BC
#define NR_GATE1_ORIG 0x35000080u // cbnz w0, 0x6B52CC
#define NR_GATE2_OFF  0x6B52C8
#define NR_GATE2_ORIG 0x34000100u // cbz  w0, 0x6B52E8
static void patch_native_render_gate(void) {
  uint32_t *g1 = (uint32_t *)((uint8_t *)unity_mod.load_base + NR_GATE1_OFF);
  uint32_t *g2 = (uint32_t *)((uint8_t *)unity_mod.load_base + NR_GATE2_OFF);
  if (*g1 == NR_GATE1_ORIG && *g2 == NR_GATE2_ORIG) {
    *g1 = 0xd503201fu; // nop (don't skip on gate1)
    *g2 = 0x14000008u; // b 0x6B52E8 (always reach the real render)
    debugPrintf("patch: nativeRender gates forced open @ libunity+0x%x/0x%x\n", NR_GATE1_OFF, NR_GATE2_OFF);
  } else {
    debugPrintf("patch: nativeRender gate site mismatch (0x%08x / 0x%08x) -- SKIPPED\n", *g1, *g2);
  }
}

// THE FRAME-PUMP FIX (player loop). Inside the render fn's event pump (0x69E5B8), the
// descent into the player loop (Update/Time/coroutines, via 0x69e850->0x69e894->0x69e8d8)
// is reached only when 0x546438() returns 0 (gate @0x69E7B0: `cbz w0,0x69e7cc`) AND
// [x0+341]==0 (gate @0x69E7D4: `cbz w8,0x69e850`). On frame 1 both are 0 so the player loop
// runs; afterward they're nonzero -> render-on-demand: the engine only runs a frame when
// "dirty". Our game is frozen waiting on WaitForSeconds (needs Time to advance), so it never
// dirties -> the loop never runs -> Time never advances => DEADLOCK (frameCount stuck=1,
// black). Force both branches taken every frame so the player loop runs continuously
// (0x69E858's skip-path is never taken -- 0x182A000+3048 stayed 0 -- so reaching 0x69e850 is
// enough). This is the last blocker: once the loop ticks, Time unfreezes, WaitForSeconds
// elapses, boot proceeds. Reversible, opcode-guarded.
#define PL_GATE1_OFF  0x69E7B0
#define PL_GATE1_ORIG 0x340000e0u // cbz w0, 0x69E7CC
#define PL_GATE2_OFF  0x69E7D4
#define PL_GATE2_ORIG 0x340003e8u // cbz w8, 0x69E850
static void patch_force_playerloop(void) {
  uint32_t *g1 = (uint32_t *)((uint8_t *)unity_mod.load_base + PL_GATE1_OFF);
  uint32_t *g2 = (uint32_t *)((uint8_t *)unity_mod.load_base + PL_GATE2_OFF);
  if (*g1 == PL_GATE1_ORIG && *g2 == PL_GATE2_ORIG) {
    *g1 = 0x14000007u; // b 0x69E7CC (always take the render path; ignore 0x546438 result)
    *g2 = 0x1400001fu; // b 0x69E850 (always descend into the player loop)
    debugPrintf("patch: player loop forced continuous @ libunity+0x%x/0x%x\n", PL_GATE1_OFF, PL_GATE2_OFF);
  } else {
    debugPrintf("patch: player-loop gate site mismatch (0x%08x / 0x%08x) -- SKIPPED\n", *g1, *g2);
  }
}

// THE MEMORY FIX (the 4 GB / applet-mode wall). Unity's MemoryManager reserves its
// dynamic-heap "regions" at a 256 MB (1<<28) granularity: ~4.3 GB of 256MB-aligned
// PROT_NONE pools by the title screen, never freed. On Switch every reservation is
// eagerly RAM-backed (no overcommit), so that only fits a full-memory title override
// (~5 GB arena); an applet/hbmenu launch gets ~1.5 GB and the arena runs FULL mid-
// libunity-init -> crash before any game code. vln_nx hit the same wall and solved it
// by shrinking the region granularity 256MB->64MB in-memory, which cuts the reservation
// footprint ~2.5x (to ~1.7 GB) so a stock 4 GB unit fits. Same idea here: 21 immediate-
// operand sites in the DynamicHeapAllocator / VirtualAllocator 2-level block table
// (RE-located for THIS libunity, 2020.3.41f1, cluster @0x45e000-0x464000; the region-
// base mask `& ~(gran-1)` occurs at exactly these 4 sites binary-wide, confirming the
// set is complete). Verify EVERY original word first and patch nothing on any mismatch,
// so a different libunity is left stock (256MB regions, full-memory launch still works).
// Must run after so_relocate and BEFORE init_array (the MemoryManager ctor). The arena
// alignment drops 256MB->64MB to match (config.h) so the 64MB-granular pools pack tight.
static int nx_patch_unity_regions(void) {
  static const struct { uint32_t off, from, to64, to128; } P[] = {
    {0x45e170, 0x32006fe9, 0x320067e9, 0x32006be9}, // orr w9, wzr,#0xfffffff -> #0x3ffffff / #0x7ffffff
    {0x45e178, 0x92648d36, 0x92669536, 0x92659136}, // and x22,x9,#~(256M-1)  -> #~(64M-1)  / #~(128M-1)
    {0x45efb4, 0xd35cfc33, 0xd35afc33, 0xd35bfc33}, // lsr x19,x1,#28 -> #26 / #27
    {0x45efb8, 0xd35cfd15, 0xd35afd15, 0xd35bfd15}, // lsr x21,x8,#28 -> #26 / #27
    {0x45f030, 0x320403e8, 0x320603e8, 0x320503e8}, // orr w8, wzr,#0x10000000 -> #0x4000000 / #0x8000000
    {0x45f228, 0xd35cfc2c, 0xd35afc2c, 0xd35bfc2c}, // lsr x12,x1,#28 -> #26 / #27
    {0x45f238, 0x92648c28, 0x92669428, 0x92659028}, // and x8, x1,#~(256M-1) -> #~(64M-1) / #~(128M-1)
    {0x45f240, 0xd35c9c2a, 0xd35a942a, 0xd35b982a}, // ubfx x10,x1,#0x1c,#0xc -> #0x1a / #0x1b
    {0x45f254, 0xb25c6feb, 0xb25e77eb, 0xb25d73eb}, // mov x11,#-0x1000000000 -> #-0x400000000 / #-0x800000000
    {0x45f258, 0xf2a2000b, 0xf2a0800b, 0xf2a1000b}, // movk x11,#0x1000,lsl#16 -> #0x400 / #0x800
    {0x45f294, 0xcb0a7108, 0xcb0a6908, 0xcb0a6d08}, // sub x8,x8,x10,lsl#28 -> lsl#26 / lsl#27
    {0x45f2ac, 0xd35cfc28, 0xd35afc28, 0xd35bfc28}, // lsr x8,x1,#28 -> #26 / #27
    {0x45f2c0, 0xd35c9c29, 0xd35a9429, 0xd35b9829}, // ubfx x9,x1,#0x1c,#0xc -> #0x1a / #0x1b
    {0x46099c, 0xd35cfc28, 0xd35afc28, 0xd35bfc28}, // lsr x8,x1,#28 -> #26 / #27
    {0x4609b8, 0xd35c9e89, 0xd35a9689, 0xd35b9a89}, // ubfx x9,x20,#0x1c,#0xc -> #0x1a / #0x1b
    {0x460f58, 0x320403e0, 0x320603e0, 0x320503e0}, // orr w0, wzr,#0x10000000 -> #0x4000000 / #0x8000000
    {0x4615c8, 0x32006fea, 0x320067ea, 0x32006bea}, // orr w10,wzr,#0xfffffff -> #0x3ffffff / #0x7ffffff
    {0x4615d8, 0x92648d01, 0x92669501, 0x92659101}, // and x1, x8,#~(256M-1) -> #~(64M-1) / #~(128M-1)
    {0x463450, 0x320403e9, 0x320603e9, 0x320503e9}, // orr w9, wzr,#0x10000000 -> #0x4000000 / #0x8000000
    {0x4638c0, 0x32006fea, 0x320067ea, 0x32006bea}, // orr w10,wzr,#0xfffffff -> #0x3ffffff / #0x7ffffff
    {0x4638c8, 0x92648d36, 0x92669536, 0x92659136}, // and x22,x9,#~(256M-1) -> #~(64M-1) / #~(128M-1)
  };
  const int use_128 = (g_mmap_big_align >= ((size_t)128 * 1024 * 1024));
  const int N = (int)(sizeof P / sizeof P[0]);
  for (int i = 0; i < N; i++) {
    uint32_t cur = *(volatile uint32_t *)((uint8_t *)unity_mod.load_base + P[i].off);
    if (cur != P[i].from) {
      debugPrintf("patch: region-granularity mismatch @libunity+0x%x (0x%08x != 0x%08x) -> SKIP ALL (stock 256MB regions)\n",
                  P[i].off, cur, P[i].from);
      return 0;
    }
  }
  for (int i = 0; i < N; i++)
    *(uint32_t *)((uint8_t *)unity_mod.load_base + P[i].off) = use_128 ? P[i].to128 : P[i].to64;
  debugPrintf("patch: Unity memory-region granularity 256MB->%uMB (%s, %d sites)\n",
              use_128 ? 128u : 64u, use_128 ? "39-bit AS" : "36-bit AS", N);
  return 1;
}

// Application.dataPath comes back EMPTY here: libunity's internal data-path icall
// is never populated in our environment (only persistentDataPath is, via
// getFilesDir). AssetBundleScriptableObject.GetDebugLocalPath() does
// `new DirectoryInfo(Application.dataPath)...`, and DirectoryInfo("") throws
// ArgumentException ("An empty file name is not valid"), which propagates up
// through AssetsBundleManager.Awake / OrangePlayerLocalData and kills the
// OrangeBootup.SetupEnvironment coroutine -> boot never completes. il2cpp's
// get_dataPath (0x1ebd7a8) and get_persistentDataPath (0x1ebd810) are identical
// lazy-cached icall getters with the same ABI; tail-jump the former into the
// latter so dataPath returns the valid persistent path. (Decompiled via
// Il2CppDumper; RVAs from the original libil2cpp.so. Reversible, opcode-guarded.)
#define IL2CPP_GET_DATAPATH_OFF  0x1ebd7a8
#define IL2CPP_GET_DATAPATH_ORIG 0xf81e0ff3u // str x19, [sp, #-32]!
#define IL2CPP_GET_DATAPATH_JMP  0x1400001au // b 0x1ebd810 (get_persistentDataPath, +0x68)
static void patch_datapath(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_GET_DATAPATH_OFF);
  if (*site == IL2CPP_GET_DATAPATH_ORIG) {
    *site = IL2CPP_GET_DATAPATH_JMP;
    debugPrintf("patch: get_dataPath -> get_persistentDataPath @ libil2cpp+0x%x\n", IL2CPP_GET_DATAPATH_OFF);
  } else {
    debugPrintf("patch: get_dataPath site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// Application.streamingAssetsPath drives the asset-bundle MANIFEST path
// (AssetsBundleManager.Awake builds dicDataPaths[StreamingAssetsDownloadData] from it;
// GetPath -> Combine(that, "Android.manifest")). The catch: the game reads StreamingAssets
// with UnityWebRequest (mandatory on Android, where they live inside the APK). libunity
// dispatches the request by URL SCHEME -- "file://" goes to its internal local-file reader
// (which open()s the path, hitting our fs shim), but anything else (our "sdmc:/...") is
// handed to its bundled libcurl, which rejects it: 'Curl error 1: Protocol "sdmc" not
// supported'. So the manifest read never even reaches a file open -> manifest never loads
// -> black screen. Fix: make get_streamingAssetsPath return "file:///switch/xdive" so the
// URL becomes "file:///switch/xdive/Android.manifest" -> Unity's file reader -> open() ->
// redirect_assets() normalizes it back to our device path. We can't get a "file://" string
// from a tail-jump (the other path getters return "sdmc:/..."), so install a 16-byte
// absolute-jump veneer to a native hook that mints the string via il2cpp_string_new.
// Reversible-ish (opcode-guarded); overwrites only the getter's dead prologue (br never
// returns into it). See [[xdive-nx-port]] PAD/curl notes.
void *streaming_assets_path_hook(void) {
  // Called from AssetsBundleManager.Awake (managed thread, post il2cpp_init). Boehm GC is
  // conservative and the result is used immediately by the caller, so no rooting needed.
  return il2cpp_string_new_fn ? il2cpp_string_new_fn("file:///switch/xdive") : NULL;
}
#define IL2CPP_GET_SAP_OFF  0x1ebd7dc
#define IL2CPP_GET_SAP_ORIG 0xf81e0ff3u // str x19, [sp, #-32]!
static void patch_streaming_assets(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_GET_SAP_OFF);
  if (*site != IL2CPP_GET_SAP_ORIG) {
    debugPrintf("patch: get_streamingAssetsPath site mismatch (0x%08x) -- SKIPPED\n", *site);
    return;
  }
  uint64_t hook = (uint64_t)(uintptr_t)&streaming_assets_path_hook;
  site[0] = 0x58000050u;                       // ldr  x16, [pc, #8]
  site[1] = 0xd61f0200u;                        // br   x16
  site[2] = (uint32_t)(hook & 0xffffffffu);     // .quad hook (lo)
  site[3] = (uint32_t)(hook >> 32);             //       (hi)
  debugPrintf("patch: get_streamingAssetsPath -> hook %p (returns file:///switch/xdive)\n",
              (void *)&streaming_assets_path_hook);
}

// OrangePlayerLocalData.Save() (libil2cpp 0xf03084) JsonConvert.SerializeObject's
// the freshly-created default SaveData during OrangeBootup.SetupEnvironment, and
// Newtonsoft.Json throws InvalidOperationException ("Current error context error is
// different to requested error") in our runtime. The SaveData/Setting type is
// structurally fine -- all value-type fields, the Vector2 property is [JsonIgnore],
// and the floats are 0/constants (not NaN); it serializes on Android. So this is a
// Newtonsoft-on-our-IL2CPP-runtime issue, not bad data, and the exception kills the
// boot coroutine. Until the serialization root cause is found, no-op Save() (first
// instruction -> ret) so boot completes; default settings live in memory.
// TEMPORARY: disk saving is disabled while this is in. Reversible, opcode-guarded.
// DIAGNOSTIC variant: no-op Save() but LOG it, so we know SetupEnvironment (which calls
// Save during boot) is reached -- an upstream marker for triangulating the boot stall.
// Safe wrapper for OrangePlayerLocalData.Save() (libil2cpp 0xf03084).
// Tries the real Newtonsoft.Json.JsonConvert.SerializeObject via
// il2cpp_runtime_invoke (catching any managed exception so it cannot abort
// OrangeBootup.SetupEnvironment). If serialization throws, falls back to
// writing the exact SaveData/Setting JSON in C (all 24 fields verified against
// dump.cs TypeDefIndex 11582 / 10699), then AesCrypto.Encode + PlayerPrefs.
static void nx_append_json_str(char *dst, size_t cap, size_t *pos, const char *s) {
  if (*pos < cap - 1) dst[(*pos)++] = '"';
  for (; s && *s && *pos + 2 < cap; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') { dst[(*pos)++] = '\\'; dst[(*pos)++] = (char)c; }
    else if (c >= 0x20) { dst[(*pos)++] = (char)c; }
  }
  if (*pos < cap - 1) dst[(*pos)++] = '"';
  dst[*pos] = '\0';
}
static float nx_safe_f(float v, float fallback) {
  return isfinite(v) ? v : fallback;
}

typedef struct {
  int init;
  void *(*invoke)(void *, void *, void **, void **);
  void *(*str_new)(const char *);
  void *m_pp_set_float;
  void *m_pp_set_int;
  void *m_pp_get_int;
  void *m_pp_set_str;
  void *m_pp_save;
  void *m_json_ser;
  void *m_aes_enc;
  void *m_cinput_change;
} NxIl2cppApi;
static NxIl2cppApi g_api;

static void nx_init_il2cpp_api(void) {
  if (g_api.init) return;
  g_api.init = 1;
  g_api.invoke  = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_runtime_invoke");
  g_api.str_new = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_string_new");
  void *(*dget)(void)                              = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_domain_get");
  void *(*aopen)(void *, const char *)             = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_domain_assembly_open");
  void *(*aimg)(void *)                            = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_assembly_get_image");
  void *(*cfn)(void *, const char *, const char *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_class_from_name");
  void *(*mfn)(void *, const char *, int)          = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_class_get_method_from_name");
  const void *(*gmethods)(void *, void **)         = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_class_get_methods");
  const char *(*mname)(const void *)               = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_method_get_name");
  uint32_t (*mpc)(const void *)                    = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_method_get_param_count");
  const void *(*mparam)(const void *, uint32_t)    = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_method_get_param");
  char *(*tname)(const void *)                     = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_type_get_name");
  if (!dget || !aopen || !aimg || !cfn || !mfn) return;
  void *dom = dget();
  if (!dom) return;

  void *core_a = aopen(dom, "UnityEngine.CoreModule");
  void *core_i = core_a ? aimg(core_a) : NULL;
  void *pp_c = core_i ? cfn(core_i, "UnityEngine", "PlayerPrefs") : NULL;
  if (pp_c) {
    g_api.m_pp_set_float = mfn(pp_c, "SetFloat", 2);
    g_api.m_pp_set_int   = mfn(pp_c, "SetInt", 2);
    g_api.m_pp_get_int   = mfn(pp_c, "GetInt", 2);
    g_api.m_pp_set_str   = mfn(pp_c, "SetString", 2);
    g_api.m_pp_save      = mfn(pp_c, "Save", 0);
  }

  void *js_a = aopen(dom, "Newtonsoft.Json");
  void *js_i = js_a ? aimg(js_a) : NULL;
  void *js_c = js_i ? cfn(js_i, "Newtonsoft.Json", "JsonConvert") : NULL;
  if (js_c) g_api.m_json_ser = mfn(js_c, "SerializeObject", 1);

  void *ac_a = aopen(dom, "Assembly-CSharp");
  void *ac_i = ac_a ? aimg(ac_a) : NULL;
  if (ac_i && gmethods && mname && mpc && mparam && tname) {
    void *aes_c = cfn(ac_i, "", "AesCrypto");
    if (aes_c) {
      void *it = NULL; const void *m;
      while ((m = gmethods(aes_c, &it))) {
        if (mname(m) && !strcmp(mname(m), "Encode") && mpc(m) == 1) {
          char *tn = tname(mparam(m, 0));
          if (tn && strstr(tn, "String")) { g_api.m_aes_enc = (void *)m; free(tn); break; }
          free(tn);
        }
      }
    }
    void *ci_c = cfn(ac_i, "", "cInput");
    if (ci_c) {
      void *it = NULL; const void *m;
      while ((m = gmethods(ci_c, &it))) {
        if (mname(m) && !strcmp(mname(m), "ChangeKey") && mpc(m) == 3) {
          char *t0 = tname(mparam(m, 0));
          char *t1 = tname(mparam(m, 1));
          char *t2 = tname(mparam(m, 2));
          int ok = t0 && t1 && t2 && strstr(t0, "String") && strstr(t1, "String") && strstr(t2, "String");
          free(t0); free(t1); free(t2);
          if (ok) { g_api.m_cinput_change = (void *)m; break; }
        }
      }
    }
  }
}

static void save_hook(void *this_) {
  if (!this_) return;
  uint8_t *sd = *(uint8_t **)((uint8_t *)this_ + 0x18);
  if (!sd) return;
  uint8_t *st = *(uint8_t **)(sd + 0x18);
  if (!st) return;

  nx_init_il2cpp_api();
  if (!g_api.invoke || !g_api.str_new || !g_api.m_pp_set_str || !g_api.m_pp_save) return;

  if (g_api.m_pp_set_float) {
    float se = *(float *)(st + 0x18);
    void *a[2] = { g_api.str_new("Console_SE"), &se };
    void *exc = NULL;
    g_api.invoke(g_api.m_pp_set_float, NULL, a, &exc);
  }

  void *json_str = NULL;
  if (g_api.m_json_ser) {
    void *a[1] = { sd }, *exc = NULL;
    json_str = g_api.invoke(g_api.m_json_ser, NULL, a, &exc);
    if (exc) {
      json_str = NULL;
      static int logged_exc;
      if (!logged_exc) {
        logged_exc = 1;
        const char *en = (il2cpp_object_get_class_fn && il2cpp_class_get_name_fn)
                       ? il2cpp_class_get_name_fn(il2cpp_object_get_class_fn(exc)) : "?";
        debugPrintf("SAVE: JsonConvert.SerializeObject threw %s -- using C JSON fallback\n", en);
      }
    }
  }

  if (!json_str) {
    char uid[192] = {0};
    void *uid_obj = *(void **)(sd + 0x10);
    if (uid_obj) {
      int ulen = *(volatile int *)((char *)uid_obj + 0x10);
      const unsigned short *uch = (const unsigned short *)((char *)uid_obj + 0x14);
      int j = 0;
      for (int i = 0; i < ulen && j < (int)sizeof(uid) - 1; i++) uid[j++] = (char)uch[i];
      uid[j] = 0;
    }
    char buf[1536];
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "{\"UID\":");
    if (uid_obj) nx_append_json_str(buf, sizeof(buf), &pos, uid);
    else pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "null");
    snprintf(buf + pos, sizeof(buf) - pos,
      ",\"Setting\":{"
      "\"ResolutionRate\":%.6g,\"BgmVol\":%.6g,\"SoundVol\":%.6g,\"VseVol\":%.6g,\"UITrans\":%.6g,"
      "\"DmgVisible\":%d,\"HpVisible\":%d,\"JumpClassic\":%d,\"AutoCharge\":%d,\"AutoAim\":%d,"
      "\"AimLine\":%d,\"AimFirst\":%d,\"AimManual\":%d,\"DoubleTapThrough\":%d,\"DoubleTapDash\":%d,"
      "\"ButtonTip\":%d,\"sw\":%s,\"vsync\":%s,\"fullscreen\":%s,\"scrEffect\":%d,"
      "\"SlashClassic\":%d,\"ShootClassic\":%d,\"FrameRate\":%d,\"IsNoSleep\":%s,"
      "\"WindowModeResolutionX\":%.6g,\"WindowModeResolutionY\":%.6g}}",
      nx_safe_f(*(float *)(st + 0x10), 1.0f),
      nx_safe_f(*(float *)(st + 0x14), 1.0f),
      nx_safe_f(*(float *)(st + 0x18), 1.0f),
      nx_safe_f(*(float *)(st + 0x1C), 1.0f),
      nx_safe_f(*(float *)(st + 0x20), 1.0f),
      *(int *)(st + 0x24), *(int *)(st + 0x28), *(int *)(st + 0x2C),
      *(int *)(st + 0x30), *(int *)(st + 0x34), *(int *)(st + 0x38),
      *(int *)(st + 0x3C), *(int *)(st + 0x40), *(int *)(st + 0x44),
      *(int *)(st + 0x48), *(int *)(st + 0x4C),
      (*(uint8_t *)(st + 0x50) ? "true" : "false"),
      (*(uint8_t *)(st + 0x51) ? "true" : "false"),
      (*(uint8_t *)(st + 0x52) ? "true" : "false"),
      *(int *)(st + 0x54), *(int *)(st + 0x58), *(int *)(st + 0x5C),
      *(int *)(st + 0x60),
      (*(uint8_t *)(st + 0x64) ? "true" : "false"),
      nx_safe_f(*(float *)(st + 0x68), 1280.0f),
      nx_safe_f(*(float *)(st + 0x6C), 720.0f));
    json_str = g_api.str_new(buf);
  }
  if (!json_str) return;

  void *enc = NULL;
  if (g_api.m_aes_enc) {
    void *a[1] = { json_str }, *exc = NULL;
    enc = g_api.invoke(g_api.m_aes_enc, NULL, a, &exc);
    if (exc) enc = NULL;
  } else {
    void *(*aes_enc_fn)(void *, const void *) = (void *)((uint8_t *)il2cpp_mod.load_virtbase + 0x2DC0D0C);
    enc = aes_enc_fn(json_str, NULL);
  }
  if (!enc) return;

  {
    void *a[2] = { g_api.str_new("ConsoleSaveData"), enc }, *exc = NULL;
    g_api.invoke(g_api.m_pp_set_str, NULL, a, &exc);
    if (!exc) g_api.invoke(g_api.m_pp_save, NULL, NULL, &exc);
  }
}
#define IL2CPP_SAVE_OFF  0xf03084
#define IL2CPP_SAVE_ORIG 0xa9be4ff4u // stp x20, x19, [sp, #-32]!
#define AARCH64_RET      0xd65f03c0u
static void patch_skip_save(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_SAVE_OFF);
  if (*site != IL2CPP_SAVE_ORIG) {
    debugPrintf("patch: Save() site mismatch (0x%08x) -- SKIPPED\n", *site);
    return;
  }
  uint64_t hook = (uint64_t)(uintptr_t)&save_hook;
  site[0] = 0x58000050u;                       // ldr  x16, [pc, #8]
  site[1] = 0xd61f0200u;                        // br   x16
  site[2] = (uint32_t)(hook & 0xffffffffu);
  site[3] = (uint32_t)(hook >> 32);
  debugPrintf("patch: OrangePlayerLocalData.Save() -> safe hook %p (with C JSON fallback)\n", (void *)&save_hook);
}

// Prevent OrangeWebRequestLoad.DeletePersistentFiles (called on CreateNewOne /
// Setting.OnClickBtnClearCache) from wiping staged read-only game data under
// /switch/xdive/ (which is the only copy on Switch).
#define IL2CPP_DEL_PERSIST_OFF  0x1071bc8
#define IL2CPP_DEL_PERSIST_ORIG 0xf81b0ff9u
static void patch_protect_persistent_files(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_DEL_PERSIST_OFF);
  if (*site == IL2CPP_DEL_PERSIST_ORIG) {
    *site = AARCH64_RET;
    debugPrintf("patch: DeletePersistentFiles -> ret @ libil2cpp+0x%x\n", IL2CPP_DEL_PERSIST_OFF);
  } else {
    debugPrintf("patch: DeletePersistentFiles site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// Stub GooglePlayGames.Android.AndroidClient.Authenticate so the offline build
// skips Google Play Games sign-in cleanly (no NRE; getPlayerId returns "00000").
#define IL2CPP_GPG_AUTH_OFF  0x1af2ae0
#define IL2CPP_GPG_AUTH_ORIG 0xd10183ffu
static void patch_skip_gpg_auth(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_GPG_AUTH_OFF);
  if (*site == IL2CPP_GPG_AUTH_ORIG) {
    *site = AARCH64_RET;
    debugPrintf("patch: AndroidClient.Authenticate -> ret @ libil2cpp+0x%x\n", IL2CPP_GPG_AUTH_OFF);
  } else {
    debugPrintf("patch: AndroidClient.Authenticate site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// Default Nintendo Switch gamepad bindings for cInput.
// Verified against libunity.so Table A (0x179be70, no AXIS_RX) and button
// range table (0x179bed8), plus InputManager.ManualUpdate axis signs.
// Guarded by PlayerPrefs key "nx_pad_v1" so user custom rebinds persist.
static volatile int g_cinput_ready = 0;
static volatile int g_switch_pad_applied = 0;

static void nx_apply_default_switch_bindings(void) {
  if (!g_cinput_ready || g_switch_pad_applied) return;
  nx_init_il2cpp_api();
  if (!g_api.str_new || !g_api.invoke) return;

  if (g_api.m_pp_get_int) {
    int32_t def = 0;
    void *a[2] = { g_api.str_new("nx_pad_v1"), &def }, *exc = NULL;
    void *boxed = g_api.invoke(g_api.m_pp_get_int, NULL, a, &exc);
    if (!exc && boxed && *(int32_t *)((char *)boxed + 0x10) != 0) {
      g_switch_pad_applied = 1;
      debugPrintf("[input] preserving saved Switch pad bindings (nx_pad_v1=1)\n");
      return;
    }
  }

  static const struct { const char *act, *pri, *sec; } kMap[] = {
    { "UP",          "Joy1 Axis 2-",     "Joy1 Axis 6-"     },
    { "DOWN",        "Joy1 Axis 2+",     "Joy1 Axis 6+"     },
    { "LEFT",        "Joy1 Axis 1-",     "Joy1 Axis 5-"     },
    { "RIGHT",       "Joy1 Axis 1+",     "Joy1 Axis 5+"     },
    { "AIM_UP",      "Joy1 Axis 4-",     "None"             },
    { "AIM_DOWN",    "Joy1 Axis 4+",     "None"             },
    { "AIM_LEFT",    "Joy1 Axis 3-",     "None"             },
    { "AIM_RIGHT",   "Joy1 Axis 3+",     "None"             },
    { "JUMP",        "Joystick1Button0", "None"             }, /* Switch B (South) */
    { "DASH",        "Joystick1Button1", "Joystick1Button6" }, /* Switch A (East) / ZL */
    { "SHOOT",       "Joystick1Button2", "None"             }, /* Switch Y (West) */
    { "SKILL0",      "Joystick1Button3", "None"             }, /* Switch X (North) */
    { "SELECT",      "Joystick1Button4", "None"             }, /* Switch L (Weapon) */
    { "SKILL1",      "Joystick1Button5", "None"             }, /* Switch R */
    { "FS_SKILL",    "Joystick1Button7", "None"             }, /* Switch ZR (Dive Trigger) */
    { "CHIP_SWITCH", "Joystick1Button8", "None"             }, /* Switch L3 */
    { "START",       "Joystick1Button10","None"             }, /* Switch Plus */
    { "OPTION",      "Joystick1Button11","None"             }, /* Switch Minus */
  };

  void (*change_direct)(void *, void *, void *, const void *) =
      (void *)((uint8_t *)il2cpp_mod.load_virtbase + 0x18AD778);
  int ok = 1;
  for (unsigned i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
    void *sa = g_api.str_new(kMap[i].act);
    void *sp = g_api.str_new(kMap[i].pri);
    void *ss = g_api.str_new(kMap[i].sec);
    if (!sa || !sp || !ss) { ok = 0; break; }
    if (g_api.m_cinput_change) {
      void *a[3] = { sa, sp, ss }, *exc = NULL;
      g_api.invoke(g_api.m_cinput_change, NULL, a, &exc);
      if (exc) {
        const char *en = (il2cpp_object_get_class_fn && il2cpp_class_get_name_fn)
                       ? il2cpp_class_get_name_fn(il2cpp_object_get_class_fn(exc)) : "?";
        debugPrintf("[input] cInput.ChangeKey(%s) threw %s\n", kMap[i].act, en);
        ok = 0;
      }
    } else {
      change_direct(sa, sp, ss, NULL);
    }
  }
  if (ok) {
    g_switch_pad_applied = 1;
    if (g_api.m_pp_set_int && g_api.m_pp_save) {
      int32_t one = 1;
      void *a[2] = { g_api.str_new("nx_pad_v1"), &one }, *exc = NULL;
      g_api.invoke(g_api.m_pp_set_int, NULL, a, &exc);
      if (!exc) g_api.invoke(g_api.m_pp_save, NULL, NULL, &exc);
    }
    debugPrintf("[input] applied default Switch gamepad bindings (%u actions)\n",
                (unsigned)(sizeof(kMap) / sizeof(kMap[0])));
  }
}

uint64_t g_upd_map_cont = 0;
extern void update_mapping_orig(void *this_, const void *method);
__asm__(
  ".text\n.align 2\n.global update_mapping_orig\n.type update_mapping_orig, %function\n"
  "update_mapping_orig:\n"
  "  sub  sp, sp, #0x60\n"
  "  str  d8, [sp, #16]\n"
  "  str  x25, [sp, #24]\n"
  "  stp  x24, x23, [sp, #32]\n"
  "  adrp x16, g_upd_map_cont\n"
  "  add  x16, x16, :lo12:g_upd_map_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
);
static void update_mapping_hook(void *this_, const void *method) {
  update_mapping_orig(this_, method);
  g_cinput_ready = 1;
  nx_apply_default_switch_bindings();
}

uint64_t g_rog_map_cont = 0;
extern void rog_mapping_orig(void *this_, void *joy_name, const void *method);
__asm__(
  ".text\n.align 2\n.global rog_mapping_orig\n.type rog_mapping_orig, %function\n"
  "rog_mapping_orig:\n"
  "  sub  sp, sp, #0x40\n"
  "  stp  x22, x21, [sp, #16]\n"
  "  stp  x20, x19, [sp, #32]\n"
  "  stp  x29, x30, [sp, #48]\n"
  "  adrp x16, g_rog_map_cont\n"
  "  add  x16, x16, :lo12:g_rog_map_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
);
static void rog_mapping_hook(void *this_, void *joy_name, const void *method) {
  rog_mapping_orig(this_, joy_name, method);
  if (g_cinput_ready) nx_apply_default_switch_bindings();
}

static void patch_switch_gamepad_bindings(void) {
  uint32_t *um = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x19cfc70);
  if (um[0] == 0xd10183ffu && um[1] == 0xfd000be8u &&
      um[2] == 0xf9000ff9u && um[3] == 0xa9025ff8u) {
    g_upd_map_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0x19cfc70 + 16;
    uint64_t h = (uint64_t)(uintptr_t)&update_mapping_hook;
    um[0] = 0x58000050u; um[1] = 0xd61f0200u;
    um[2] = (uint32_t)h; um[3] = (uint32_t)(h >> 32);
    debugPrintf("patch: InputManager.UpdateMapping -> Switch bindings hook @ il2cpp+0x19cfc70\n");
  } else {
    debugPrintf("patch: UpdateMapping mismatch (0x%08x) -- SKIPPED\n", um[0]);
  }
  uint32_t *rm = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x13c3b08);
  if (rm[0] == 0xd10103ffu && rm[1] == 0xa90157f6u &&
      rm[2] == 0xa9024ff4u && rm[3] == 0xa9037bfdu) {
    g_rog_map_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0x13c3b08 + 16;
    uint64_t h = (uint64_t)(uintptr_t)&rog_mapping_hook;
    rm[0] = 0x58000050u; rm[1] = 0xd61f0200u;
    rm[2] = (uint32_t)h; rm[3] = (uint32_t)(h >> 32);
    debugPrintf("patch: RogManager.UpdateDefaultJoystickMapping -> Switch bindings hook @ il2cpp+0x13c3b08\n");
  } else {
    debugPrintf("patch: RogManager mismatch (0x%08x) -- SKIPPED\n", rm[0]);
  }
}

// AssetsBundleManager.OnStartLoadManifest gates the whole content load on
// `while (!UnityEngine.Caching.ready) yield;` (manifest MoveNext: bl get_ready ;
// tbz w0,#0,<yield>). Unity's native Caching system never reports ready in our
// environment, so the coroutine spins forever -> no manifest -> no bundles -> the
// game renders black after boot with the Unity job-workers all idle. The bundles
// are read from local files (OpenReadByte -> LoadFromMemoryAsync), NOT the cache,
// so this gate is only a precondition. Force Caching::get_ready (0x1ec0628) to
// return true (mov w0,#1; ret). Reversible, opcode-guarded.
#define IL2CPP_CACHING_READY_OFF  0x1ec0628
#define IL2CPP_CACHING_READY_ORIG 0xf81e0ff3u // str x19, [sp, #-32]!
static void patch_caching_ready(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_CACHING_READY_OFF);
  if (site[0] == IL2CPP_CACHING_READY_ORIG) {
    site[0] = 0x52800020u; // mov w0, #1
    site[1] = 0xd65f03c0u; // ret
    debugPrintf("patch: Caching.ready -> true @ libil2cpp+0x%x\n", IL2CPP_CACHING_READY_OFF);
  } else {
    debugPrintf("patch: Caching.ready site mismatch (0x%08x) -- SKIPPED\n", site[0]);
  }
}

// OrangeBootup.<Start> spins `shaderVariantCollection.WarmUp(); while
// (!shaderVariantCollection.isWarmedUp) yield return null;` before it ever loads
// localization / changes to the title scene (MoveNext 0xDB6D78: bl WarmUp(0x18fdbbc);
// bl get_isWarmedUp(0x18fdb7c); tbz w0,#0,<yield>). ShaderVariantCollection.WarmUp
// precompiles every shader variant and `isWarmedUp` only flips once the GPU finishes;
// on our devkitPro Mesa/nouveau GL the native warmup never reports complete, so the
// boot coroutine spins FOREVER (renders black, all subsequent stages -- localization,
// ChangeScene, AssetsBundleManager manifest load -- never run). This was THE black-screen
// blocker, upstream of the manifest. Force ShaderVariantCollection::get_isWarmedUp
// (il2cpp icall wrapper 0x18fdb7c) to return true so the wait exits immediately; shaders
// then compile lazily on first use (possible hitches, no hang). Reversible, opcode-guarded.
// DIAGNOSTIC variant: return true AND log, so we can tell whether the boot coroutine
// actually reaches the shader-warmup spin (vs stalling upstream). Veneer -> this hook.
uint32_t is_warmed_up_hook(void) {
  static int n;
  if (n < 6) { debugPrintf("HOOK: ShaderVariantCollection.isWarmedUp call #%d -> 1\n", n); n++; }
  return 1;
}
#define IL2CPP_SHADER_WARMED_OFF  0x18fdb7c
#define IL2CPP_SHADER_WARMED_ORIG 0xa9be4ff4u // stp x20, x19, [sp, #-32]!
static void patch_shader_warmup(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_SHADER_WARMED_OFF);
  if (site[0] != IL2CPP_SHADER_WARMED_ORIG) {
    debugPrintf("patch: isWarmedUp site mismatch (0x%08x) -- SKIPPED\n", site[0]);
    return;
  }
  uint64_t hook = (uint64_t)(uintptr_t)&is_warmed_up_hook;
  site[0] = 0x58000050u;                       // ldr  x16, [pc, #8]
  site[1] = 0xd61f0200u;                        // br   x16
  site[2] = (uint32_t)(hook & 0xffffffffu);
  site[3] = (uint32_t)(hook >> 32);
  debugPrintf("patch: ShaderVariantCollection.isWarmedUp -> hook %p (true + log)\n",
              (void *)&is_warmed_up_hook);
}

// THE STATE-11 BLACK SCREEN FIX. OrangeBootup.<Start> state 11 parks on
// `while (!AssetsBundleManager.IsLoadManifest) yield` (gate @ il2cpp 0xDB5F78 reads the
// backing field @+0x58). That flag is set by AssetsBundleManager.<OnStartLoadManifest>d__37,
// but ONLY on the success branch: it reads abconfig (registry -> OK, design data loads), then
// LoadFromMemoryAsync's the `Android` UnityFS manifest bundle and does
// `LoadAsset<ReferencedUnityObjects>(MANIFEST_NAME)`; if that asset comes back null it LogErrors
// and BRANCHES PAST the `IsLoadManifest = 1` store (strb @0x11442CC) -> flag never set -> boot
// hangs black forever. In our port that LoadAsset returns null (the manifest bundle's typed asset
// doesn't resolve headless), so we force the coroutine to always take the set-flag path. The
// branch we flip (0x1144274 `tbz w0,#0,0x11442b4`) is only reached AFTER the bundle has fully
// loaded (isDone + non-null bundle guards precede it), so the forced path's Unload(bundle) is
// safe. This sets the REAL backing field, so every IsLoadManifest reader (boot gate + getter)
// sees true. Opcode-guarded, reversible. [[xdive-nx-port]]
#define IL2CPP_MANIFEST_NULLCHK_OFF  0x1144274
#define IL2CPP_MANIFEST_NULLCHK_ORIG 0x36000200u // tbz w0, #0, 0x11442b4
static void patch_manifest_flag(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + IL2CPP_MANIFEST_NULLCHK_OFF);
  if (*site == IL2CPP_MANIFEST_NULLCHK_ORIG) {
    *site = 0x14000010u; // b 0x11442b4 -- always take the "IsLoadManifest = 1" path
    debugPrintf("patch: OnStartLoadManifest force IsLoadManifest set (bypass ReferencedUnityObjects null-check) @ il2cpp+0x%x\n", IL2CPP_MANIFEST_NULLCHK_OFF);
  } else {
    debugPrintf("patch: manifest null-check site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// DETERMINISTIC MANIFEST FIX (the real state-11 black-screen cure). The `Android` manifest bundle is
// the ONLY bundle the game loads through Unity's ASYNC path (AssetBundle.LoadFromMemoryAsync); on the
// port that AsyncOperation's isDone NEVER flips (the async-load integration doesn't complete even though
// the futex/cond waiters are capped and re-poll), so AssetsBundleManager.<OnStartLoadManifest>d__37
// parks in `while(!req.isDone) yield`, never sets IsLoadManifest, and the boot hangs black. Every OTHER
// bundle loads fine because it uses the SYNCHRONOUS AssetBundle.LoadFromMemory (inline on the calling
// thread, no worker, no isDone). So convert the manifest's async load to synchronous, in-place, with 3
// opcode-guarded edits in the coroutine's MoveNext (RVAs verified byte-exact vs libil2cpp.so):
//   0x11441D0  bl LoadFromMemoryAsync(0x2E2C0D4) -> bl LoadFromMemory(0x2E2C168): returns an AssetBundle
//              instead of a CreateRequest. Both il2cpp thunks take x0=byte[] and hardcode w1(crc)=0 and
//              load their OWN cached MethodInfo (they ignore the caller's x1/x2), so the redirect is
//              arg-compatible. The result (the bundle) is stored where the request used to go (this+0x30).
//   0x11441F4  bl AsyncOperation.get_isDone(0x1EBE394) -> mov w0,#1: report "done" so the following
//              `tbz w0,#0,<yield>` falls through instead of yielding forever.
//   0x1144208  bl AssetBundleCreateRequest.get_assetBundle(0x2E2C5CC) -> nop: x0 already holds the
//              bundle (ldr x0,[this+0x30] just above); skip the request-field read. Flow then does
//              LoadAsset<AssetBundleManifest>(bundle, MANIFEST_NAME) and sets IsLoadManifest naturally.
// Fixes the manifest async load deterministically without depending on the async subsystem. [[xdive-nx-port]]
static void patch_manifest_sync_load(void) {
  struct { uint32_t off, orig, patched; const char *name; } p[] = {
    { 0x11441D0, 0x94739FC1u, 0x94739FE6u, "LoadFromMemoryAsync->LoadFromMemory(sync)" },
    { 0x11441F4, 0x9435E868u, 0x52800020u, "get_isDone->mov w0,#1" },
    { 0x1144208, 0x9473A0F1u, 0xD503201Fu, "get_assetBundle->nop" },
  };
  for (unsigned i = 0; i < 3; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + p[i].off);
    if (*site != p[i].orig) {
      debugPrintf("patch: manifest-sync site %s mismatch (0x%08x) -- ABORTED (all-or-nothing)\n", p[i].name, *site);
      return; // fail-safe: don't apply a partial redirect
    }
  }
  for (unsigned i = 0; i < 3; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + p[i].off);
    *site = p[i].patched;
    debugPrintf("patch: manifest-sync %s @ il2cpp+0x%x\n", p[i].name, p[i].off);
  }
}

// GAMEPLAY 25% loading stall. The gameplay loader AssetsBundleManager.<OnStartLoadSingleAsset>d__40
// (0x1144410) loads each per-asset bundle via the SAME broken async path as the manifest:
//   req = AssetBundle.LoadFromMemoryAsync(bytes, 0);  this->request = req;   // @0x1144CC4
//   ... (yield) ...  if (!req.isDone) yield;                                 // @0x114483C
//   bundle = req.assetBundle;                                               // @0x1144850
// On the port the async request's isDone never flips, so every one of the ~135 concurrent gameplay
// asset loads parks its coroutine forever AND leaves a live Unity async-load worker thread -> thread
// pileup + main thread stuck in the Task continuation = permanent 25% stall. The menu/boot path works
// only because it uses the SYNC LoadDesignsData path; this async path is exercised only by gameplay.
// FIX = the identical 3-edit sync-redirect proven on the manifest:
//   (1) LoadFromMemoryAsync (0x2E2C0D4) -> LoadFromMemory (0x2E2C168): now the sync call returns a fully
//       loaded AssetBundle* and stores it into this->request (this+0x58) -- inline, no worker thread.
//   (2) get_isDone (0x1EBE394) -> mov w0,#1: the tbz at 0x1144840 falls straight through (never yields).
//   (3) get_assetBundle (0x2E2C5CC) -> nop: x0 already = this->request (the AssetBundle*, reloaded by
//       the ldr x0,[x21] at 0x1144844), so skipping the getter leaves the bundle in x0 for mov x22,x0.
// Trades 135 parked async coroutines for 135 inline sync loads (slow frame, never a deadlock).
// Opcode-guarded, all-or-nothing, reversible. [[xdive-nx-port]]
static void patch_singleasset_sync_load(void) {
  struct { uint32_t off, orig, patched; const char *name; } p[] = {
    { 0x1144CC4, 0x94739D04u, 0x94739D29u, "d40 LoadFromMemoryAsync->LoadFromMemory(sync)" },
    { 0x114483C, 0x9435E6D6u, 0x52800020u, "d40 get_isDone->mov w0,#1" },
    { 0x1144850, 0x94739F5Fu, 0xD503201Fu, "d40 get_assetBundle->nop" },
  };
  for (unsigned i = 0; i < 3; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + p[i].off);
    if (*site != p[i].orig) {
      debugPrintf("patch: singleasset-sync site %s mismatch (0x%08x) -- ABORTED (all-or-nothing)\n", p[i].name, *site);
      return; // fail-safe: don't apply a partial redirect
    }
  }
  for (unsigned i = 0; i < 3; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + p[i].off);
    *site = p[i].patched;
    debugPrintf("patch: singleasset-sync %s @ il2cpp+0x%x\n", p[i].name, p[i].off);
  }
}

// FREEZE FIX (post-tutorial menu, build 04:15 HW crash). Unity's realtime reflection-probe
// tick UnityEngine.Experimental.Rendering.ScriptableRuntimeReflectionSystemWrapper.
// Internal_..._TickRealtimeProbes (0x18FD300) crashes on the port: at +0x38 it loads the
// reflection-system object x20 = this->[0x10], null-checks it (ok, non-null), then at +0x44
// loads x8 = *x20 and at +0x4c does `ldrh w9,[x8,#0x12a]` -- but x8 is a WILD pointer (the
// system is not really initialised here), so it data-aborts. The realtime-probe RENDER path
// this drives (blr x8 at +0x3ac) is also the likely source of the switch-mesa cso_set_blend
// crash the prior build hit on the same menu.
//
// The fn is NOT void: it saves x19 = x1 and its epilogue does `strb w8,[x19]` -- x1 is a
// bool OUT-PARAM ("did any probe tick"). A naive RET at entry (build 04:39) skipped that
// store, so the caller read UNINITIALISED memory -> NULL+0x28 data abort + a 204-thread
// storm + the load wedged at 25%. Instead force the fn's OWN "no reflection system" path:
// turn the `cbz x20, 0x18fd390` guard at +0x3c into an unconditional branch. That skips the
// wild deref AND the probe render (blr at +0x3ac), still writes w8=0 (false) to the out-param
// via the normal epilogue, and restores the frame. Opcode-guarded, reversible. [[xdive-nx-port]]
static void patch_reflection_probe_tick(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x18FD33C);
  if (*site != 0xB40002B4u) {  // cbz x20, 0x18fd390
    debugPrintf("patch: reflect-probe-tick site mismatch (0x%08x) -- skipped\n", *site);
    return;
  }
  *site = 0x14000015u;  // b 0x18fd390  -- always take the "no system" (returns false) path
  debugPrintf("patch: reflect-probe-tick forced skip (cbz->b 0x18fd390) @ il2cpp+0x18FD33C\n");
}

// POST-BOOT black screen (loading phase). The game reaches its LoadingUI (loading screen) but the fade-in
// tween's onComplete lambda LoadingUI.<>c__DisplayClass6_0.<ActiveUI>b__0 (0xE8EA5C) throws an NRE: it
// calls GameObject.GetComponent<ILoadingState>(go) @0xE8EAB0 on `go` (the Instantiate'd loading-BG prefab
// GameObject), which is managed-non-null but NATIVE-DEAD on the port (its bundle content never
// materialized through the broken async-load path), so GetComponent dereferences a dead native pointer
// and faults. The exception unwinds through LeanTween's LTDescr.callOnCompletes, so the loading-ready
// callback `cb` is NEVER fired and the loading->title handoff stalls = permanent black screen. FIX:
// replace the GetComponent `bl 0x1197250` at 0xE8EAB0 with `movz x0,#0`, so x0=null flows into the
// existing `cbz x0,0xE8EAEC` (0xE8EAB8) and deterministically takes the FALLBACK branch that loads
// cb=this+0x20 and tail-calls DictionaryExtender.CheckTargetToInvoke(cb) (0x2DC4AA8, null-safe) -> fires
// the callback immediately -> un-stalls the handoff. Opcode-guarded, reversible. [[xdive-nx-port]]
static void patch_loadingui_nre(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0xE8EAB0);
  if (*site == 0x940C21E8u) { // bl 0x1197250 (GameObject.GetComponent<T>)
    *site = 0xD2800000u;      // movz x0, #0 -- force result null -> fallback fires cb
    debugPrintf("patch: LoadingUI.<ActiveUI>b__0 GetComponent-on-dead-go neutralized @ il2cpp+0xE8EAB0\n");
  } else {
    debugPrintf("patch: LoadingUI NRE site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

// =====================================================================================
// EXACT LOADING-SCREEN CPU BOOST HOOKS (UIManager.OpenLoadingUI + LoadingUI.ActiveUI /
// LoadingUI.DisableUI). Turns Horizon CPU Boost (1785 MHz FastLoad) ON only while a
// loading screen is active (boot + scene/stage loads) and OFF immediately when
// CloseLoadingUI -> LoadingUI.DisableUI finishes. Also exposes nx_is_loading() so the
// virtual cursor stays suppressed during boot & loading screens.
// =====================================================================================
static volatile int g_loading_active = 1;
static volatile int g_boot_ui_seen   = 0;

int nx_is_loading(void) {
  return __atomic_load_n(&g_loading_active, __ATOMIC_ACQUIRE);
}

void nx_on_loading_begin(void) {
  __atomic_store_n(&g_loading_active, 1, __ATOMIC_RELEASE);
  cpu_boost(1);
}

void nx_on_loading_end(void) {
  __atomic_store_n(&g_loading_active, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_boot_ui_seen, 1, __ATOMIC_RELEASE);
  cpu_boost(0);
}

uint64_t g_open_loading_cont    = 0;
uint64_t g_active_loading_cont  = 0;
uint64_t g_disable_loading_cont = 0;
extern void open_loading_trampoline(void);
extern void active_loading_trampoline(void);
extern void disable_loading_trampoline(void);

__asm__(
  ".text\n"
  ".align 2\n"
  ".global open_loading_trampoline\n"
  ".type open_loading_trampoline, %function\n"
  "open_loading_trampoline:\n"
  "  sub  sp, sp, #0xd0\n"
  "  stp  x0, x1, [sp, #0x00]\n"
  "  stp  x2, x3, [sp, #0x10]\n"
  "  stp  x4, x5, [sp, #0x20]\n"
  "  stp  x6, x7, [sp, #0x30]\n"
  "  stp  q0, q1, [sp, #0x40]\n"
  "  stp  q2, q3, [sp, #0x60]\n"
  "  stp  q4, q5, [sp, #0x80]\n"
  "  stp  q6, q7, [sp, #0xa0]\n"
  "  str  x30,    [sp, #0xc0]\n"
  "  bl   nx_on_loading_begin\n"
  "  ldp  x0, x1, [sp, #0x00]\n"
  "  ldp  x2, x3, [sp, #0x10]\n"
  "  ldp  x4, x5, [sp, #0x20]\n"
  "  ldp  x6, x7, [sp, #0x30]\n"
  "  ldp  q0, q1, [sp, #0x40]\n"
  "  ldp  q2, q3, [sp, #0x60]\n"
  "  ldp  q4, q5, [sp, #0x80]\n"
  "  ldp  q6, q7, [sp, #0xa0]\n"
  "  ldr  x30,    [sp, #0xc0]\n"
  "  add  sp, sp, #0xd0\n"
  "  sub  sp, sp, #0x80\n"
  "  stp  d11, d10, [sp, #16]\n"
  "  stp  d9, d8,   [sp, #32]\n"
  "  stp  x26, x25, [sp, #48]\n"
  "  adrp x16, g_open_loading_cont\n"
  "  add  x16, x16, :lo12:g_open_loading_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
  "\n"
  ".align 2\n"
  ".global active_loading_trampoline\n"
  ".type active_loading_trampoline, %function\n"
  "active_loading_trampoline:\n"
  "  sub  sp, sp, #0xd0\n"
  "  stp  x0, x1, [sp, #0x00]\n"
  "  stp  x2, x3, [sp, #0x10]\n"
  "  stp  x4, x5, [sp, #0x20]\n"
  "  stp  x6, x7, [sp, #0x30]\n"
  "  stp  q0, q1, [sp, #0x40]\n"
  "  stp  q2, q3, [sp, #0x60]\n"
  "  stp  q4, q5, [sp, #0x80]\n"
  "  stp  q6, q7, [sp, #0xa0]\n"
  "  str  x30,    [sp, #0xc0]\n"
  "  bl   nx_on_loading_begin\n"
  "  ldp  x0, x1, [sp, #0x00]\n"
  "  ldp  x2, x3, [sp, #0x10]\n"
  "  ldp  x4, x5, [sp, #0x20]\n"
  "  ldp  x6, x7, [sp, #0x30]\n"
  "  ldp  q0, q1, [sp, #0x40]\n"
  "  ldp  q2, q3, [sp, #0x60]\n"
  "  ldp  q4, q5, [sp, #0x80]\n"
  "  ldp  q6, q7, [sp, #0xa0]\n"
  "  ldr  x30,    [sp, #0xc0]\n"
  "  add  sp, sp, #0xd0\n"
  "  str  d10, [sp, #-80]!\n"
  "  stp  d9, d8,   [sp, #16]\n"
  "  stp  x22, x21, [sp, #32]\n"
  "  stp  x20, x19, [sp, #48]\n"
  "  adrp x16, g_active_loading_cont\n"
  "  add  x16, x16, :lo12:g_active_loading_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
  "\n"
  ".align 2\n"
  ".global disable_loading_trampoline\n"
  ".type disable_loading_trampoline, %function\n"
  "disable_loading_trampoline:\n"
  "  sub  sp, sp, #0xd0\n"
  "  stp  x0, x1, [sp, #0x00]\n"
  "  stp  x2, x3, [sp, #0x10]\n"
  "  stp  x4, x5, [sp, #0x20]\n"
  "  stp  x6, x7, [sp, #0x30]\n"
  "  stp  q0, q1, [sp, #0x40]\n"
  "  stp  q2, q3, [sp, #0x60]\n"
  "  stp  q4, q5, [sp, #0x80]\n"
  "  stp  q6, q7, [sp, #0xa0]\n"
  "  str  x30,    [sp, #0xc0]\n"
  "  bl   nx_on_loading_end\n"
  "  ldp  x0, x1, [sp, #0x00]\n"
  "  ldp  x2, x3, [sp, #0x10]\n"
  "  ldp  x4, x5, [sp, #0x20]\n"
  "  ldp  x6, x7, [sp, #0x30]\n"
  "  ldp  q0, q1, [sp, #0x40]\n"
  "  ldp  q2, q3, [sp, #0x60]\n"
  "  ldp  q4, q5, [sp, #0x80]\n"
  "  ldp  q6, q7, [sp, #0xa0]\n"
  "  ldr  x30,    [sp, #0xc0]\n"
  "  add  sp, sp, #0xd0\n"
  "  str  d8, [sp, #-64]!\n"
  "  stp  x22, x21, [sp, #16]\n"
  "  stp  x20, x19, [sp, #32]\n"
  "  stp  x29, x30, [sp, #48]\n"
  "  adrp x16, g_disable_loading_cont\n"
  "  add  x16, x16, :lo12:g_disable_loading_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
);

static void patch_loading_cpu_boost(void) {
  /* UIManager.OpenLoadingUI @ 0x1165C2C */
  uint32_t *op = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x1165C2C);
  if (op[0] == 0xd10203ffu && op[1] == 0x6d012bebu &&
      op[2] == 0x6d0223e9u && op[3] == 0xa90367fau) {
    g_open_loading_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0x1165C2C + 16;
    uint64_t tr = (uint64_t)(uintptr_t)&open_loading_trampoline;
    op[0] = 0x58000050u; op[1] = 0xd61f0200u;
    op[2] = (uint32_t)tr; op[3] = (uint32_t)(tr >> 32);
    debugPrintf("patch: UIManager.OpenLoadingUI -> CPU boost ON @ il2cpp+0x1165c2c\n");
  }
  /* LoadingUI.ActiveUI @ 0x166F66C */
  uint32_t *ac = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x166F66C);
  if (ac[0] == 0xfc1b0feau && ac[1] == 0x6d0123e9u &&
      ac[2] == 0xa90257f6u && ac[3] == 0xa9034ff4u) {
    g_active_loading_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0x166F66C + 16;
    uint64_t tr = (uint64_t)(uintptr_t)&active_loading_trampoline;
    ac[0] = 0x58000050u; ac[1] = 0xd61f0200u;
    ac[2] = (uint32_t)tr; ac[3] = (uint32_t)(tr >> 32);
    debugPrintf("patch: LoadingUI.ActiveUI -> CPU boost ON @ il2cpp+0x166f66c\n");
  }
  /* LoadingUI.DisableUI @ 0x166F8F0 (also tail-called by UIManager.CloseLoadingUI) */
  uint32_t *di = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0x166F8F0);
  if (di[0] == 0xfc1c0fe8u && di[1] == 0xa90157f6u &&
      di[2] == 0xa9024ff4u && di[3] == 0xa9037bfdu) {
    g_disable_loading_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0x166F8F0 + 16;
    uint64_t tr = (uint64_t)(uintptr_t)&disable_loading_trampoline;
    di[0] = 0x58000050u; di[1] = 0xd61f0200u;
    di[2] = (uint32_t)tr; di[3] = (uint32_t)(tr >> 32);
    debugPrintf("patch: LoadingUI.DisableUI -> CPU boost OFF @ il2cpp+0x166f8f0\n");
  }
}

// After the LoadingUI handoff the game loads its FIRST scene (level2 = Capcom-logo opening) via Unity
// SceneManager.LoadSceneAsync inside OrangeSceneManager.<OnStartChangeScene>d__44 MoveNext. That coroutine
// spins on AsyncOperation.progress>=0.9 (fcmp+`b.mi 0xdbdef4` @0xDBDD28) and then AsyncOperation.isDone
// (`tbz w0,#0,0xdbdab0` @0xDBD7F4) -- the SAME Unity async family whose isDone/progress never update on
// this port (the manifest LoadFromMemoryAsync had to be sync-redirected for the same reason). The scene
// DATA loads fine (level2 + sharedassets/globalgamemanagers are read) but the coroutine waits forever on
// the never-advancing progress/isDone, so the scene never activates -> permanent black. Unity activates a
// fully-loaded scene as soon as allowSceneActivation=true regardless of the *reported* progress, so
// forcing both wait-loops to fall through lets the opening scene come up. NOP both branch instructions.
// Opcode-guarded, reversible. If this over-activates (scene not really loaded) we'll see a different
// fault and can gate it more carefully. [[xdive-nx-port]]
static void patch_scene_async_gates(void) {
  struct { uint32_t off, orig; const char *name; } g[] = {
    { 0xDBDD28, 0x54000E64u, "LoadSceneAsync progress>=0.9 (b.mi)" },
    { 0xDBD7F4, 0x360015E0u, "LoadSceneAsync isDone (tbz)" },
  };
  for (unsigned i = 0; i < 2; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + g[i].off);
    if (*site == g[i].orig) {
      *site = 0xD503201Fu; // nop -- fall through (treat progress>=0.9 / isDone==true)
      debugPrintf("patch: scene-async %s NOP'd @ il2cpp+0x%x\n", g[i].name, g[i].off);
    } else {
      debugPrintf("patch: scene-async %s site mismatch (0x%08x) -- SKIPPED\n", g[i].name, *site);
    }
  }
}

// =====================================================================================
// THE NATIVE CLOCK FIX (ZookeeperDX-style TimeManager::Update hook, ported to 2020.3).
// =====================================================================================
// Root cause of the frozen clock (== Zookeeper's headline black-screen fix): on Android,
// libunity's native TimeManager::Update(TimeManager* tm, double newTime) is driven each
// frame with a newTime sourced from the Android Choreographer vsync callback. We never
// deliver Choreographer frames, so newTime is FROZEN -> deltaTime collapses to the engine's
// 1e-5 clamp -> realtimeSinceStartup/Time.time stop advancing -> the PreloadManager never
// integrates async scene loads and every WaitForSeconds parks forever -> permanent black.
//
// We located TimeManager::Update in THIS build (libunity 2020.3.41f1) by RE:
//   entry @ libunity 0x42d8b8 -- prologue exactly matches the Zookeeper mechanism:
//     ldr  x8,[x0,#0xc8]; ldr w9,[x0,#0xd0]; ldrb w10,[x0,#0xf8]   (frameCount, aux, pause)
//     add  x8,#1; add w9,#1; str x8,[x0,#0xc8]; str w9,[x0,#0xd0]   (frameCount++, aux++)
//     cbz  w10,body                                                 (if paused -> return)
//   body computes dt = newTime - m_StartupRef(@0xe8) - elapsed(@0x70), clamps to 1e-5
//   (movk w8,#0x3727 @0x42d924), writes unscaled-delta@0x7c / elapsed@0x70 / curTime@0x60 /
//   deltaTime@0xa8 / frameCount@0xc8. Field map matches the dev-found offsets AND Zookeeper.
//   The fn is dispatched via the PlayerLoop pointer table (.data.rel.ro), so there is no
//   direct `bl` caller to patch -- we hook the entry instead.
//
// THE FIX: an arg-replacement detour. We redirect the entry to nx_time_update_detour, which
// (1) replaces the frozen newTime in d0 with a REAL monotonic time (nx_now_seconds, anchored
// so the first frame is continuous -> no Time.time jump), (2) re-executes the 4 instructions
// the 16-byte redirect stub overwrote, then (3) jumps to entry+0x10 so the ORIGINAL
// TimeManager::Update runs intact. Update now sees a real-advancing newTime and drives
// deltaTime/realtimeSinceStartup/curTime/frameCount correctly -- the clean root-cause fix.
//
// On success g_native_clock_active=1, which DISABLES the old manual frameCount/deltaTime
// nudges in the render loop (they would fight Update's own writes). If the entry opcode does
// not match (e.g. a game update shifts the offset) the patch no-ops and the loop falls back
// to exactly the previous manual-nudge behaviour -- so this can never regress the current
// boot. Reversible, opcode-guarded. [[xdive-nx-port]]
volatile int g_native_clock_active = 0;
uint64_t g_tm_update_cont = 0; // = libunity load_virtbase + 0x42d8c8 (entry + 0x10)

// Real seconds to feed as newTime. Update derives deltaTime from the FRAME-TO-FRAME
// CHANGE in newTime (deltaTime = newTime - prevNewTime, via elapsed@0x70), so only the
// per-frame increment matters, not the absolute value. We therefore ACCUMULATE precise
// frame deltas (now - last) rather than feeding the absolute clock: CLOCK_MONOTONIC on
// Switch is huge (console uptime), and `absolute + offset` arithmetic at that magnitude
// loses ~0.016 s in the double's ULP -> newTime froze and Time never advanced (the
// `off=-2147483648ms` / frozen-Time symptom in the first hardware run). Deltas are exact
// (integer tv_sec/tv_nsec subtraction) regardless of magnitude. Seed once from the engine's
// own time (m_StartupRef@0xe8 + elapsed@0x70, sanity-checked) for continuity. [[xdive-nx-port]]
double nx_now_seconds(void *tm) {
  static struct timespec last; static double newtime; static int init; static unsigned long calls;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!init) {
    init = 1;
    last = now;
    double seed = 0.0;
    if (tm) {
      double sr = *(volatile double *)((char *)tm + 0xe8);   // m_StartupRef
      double el = *(volatile double *)((char *)tm + 0x70);   // elapsed
      double s = sr + el;
      if (s == s && s > -1.0e6 && s < 1.0e6) seed = s;        // finite + sane only
    }
    newtime = seed;
    debugPrintf("nx_clock: seeded newTime=%d.%03ds (delta-accumulate) -- native clock live\n",
                (int)newtime, (int)((newtime - (double)(int)newtime) * 1000.0));
    return newtime;
  }
  double dt = (double)(now.tv_sec - last.tv_sec) + (double)(now.tv_nsec - last.tv_nsec) * 1e-9;
  last = now;
  if (dt < 0.0) dt = 0.0; else if (dt > 0.1) dt = 0.1;        // clamp like Unity maximumDeltaTime
  newtime += dt;
#ifdef DEBUG_VERBOSE
  if ((calls++ % 120) == 0)
    debugPrintf("nx_clock: newTime=%d.%03ds dt=%dus (call %lu)\n",
                (int)newtime, (int)((newtime - (double)(int)newtime) * 1000.0),
                (int)(dt * 1e6), calls);
#else
  (void)calls;
#endif
  return newtime;
}

// File-scope pure-asm detour (same pattern as start_movenext_trampoline: 'naked' is ignored
// on aarch64, so a C function's compiler prologue would corrupt this). At entry x0=tm,
// d0=frozen newTime. We save tm+lr, get the real time into d0, restore, replay the 4
// overwritten insns (0x42d8b8..0x42d8c4), then jump to entry+0x10 (0x42d8c8). d8/d9 are
// callee-saved so nx_now_seconds preserves them; the replayed `stp d9,d8` stores the
// caller's originals exactly as the untouched prologue would.
extern void nx_time_update_detour(void);
__asm__(
  ".text\n"
  ".align 2\n"
  ".global nx_time_update_detour\n"
  ".type nx_time_update_detour, %function\n"
  "nx_time_update_detour:\n"
  "  stp  x0, x30, [sp, #-0x10]!\n"   // save tm (arg) + caller return address
  "  bl   nx_now_seconds\n"           // x0=tm already in place; d0 <- real monotonic newTime
  "  ldr  x30, [sp, #8]\n"            // restore caller LR
  "  ldr  x0,  [sp], #0x10\n"         // restore tm, pop (d0 newTime survives x-loads)
  "  stp  d9, d8, [sp, #-0x30]!\n"    // replay 0x42d8b8
  "  str  x20, [sp, #0x10]\n"         // replay 0x42d8bc
  "  stp  x19, x30, [sp, #0x20]\n"    // replay 0x42d8c0
  "  ldr  x8, [x0, #0xc8]\n"          // replay 0x42d8c4 (x8 = frameCount, as the body expects)
  "  adrp x16, g_tm_update_cont\n"    // jump to entry+0x10 (0x42d8c8)
  "  add  x16, x16, :lo12:g_tm_update_cont\n"
  "  ldr  x16, [x16]\n"
  "  br   x16\n"
);
#define TM_UPDATE_OFF  0x42d8b8
#define TM_UPDATE_ORIG 0x6dbd23e9u // stp d9, d8, [sp, #-0x30]!
static void patch_timemanager_clock(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)unity_mod.load_base + TM_UPDATE_OFF);
  if (*site != TM_UPDATE_ORIG) {
    debugPrintf("patch: TimeManager::Update site mismatch (0x%08x) -- SKIPPED (manual clock nudge stays)\n", *site);
    return;
  }
  g_tm_update_cont = (uint64_t)(uintptr_t)unity_mod.load_virtbase + TM_UPDATE_OFF + 0x10;
  uint64_t det = (uint64_t)(uintptr_t)&nx_time_update_detour;
  site[0] = 0x58000050u;                       // ldr  x16, [pc, #8]
  site[1] = 0xd61f0200u;                        // br   x16
  site[2] = (uint32_t)(det & 0xffffffffu);      // .quad &nx_time_update_detour (lo)
  site[3] = (uint32_t)(det >> 32);              //                              (hi)
  g_native_clock_active = 1;
  debugPrintf("patch: TimeManager::Update clock hook installed @ libunity+0x%x -> %p (cont=%p)\n",
              TM_UPDATE_OFF, (void *)&nx_time_update_detour, (void *)g_tm_update_cont);
}

// =====================================================================================
// THE RELOAD-LOOP FIX (recovered from the run 5/6 caller-chain stack scan).
// =====================================================================================
// The boot never settled because the engine tore down + RELOADED the first scene (level0)
// every single frame -> OrangeBootup.<Start> was restarted each frame (state 0->1, never
// resumed), TimeManager::Update barely ran, black screen. Runtime backtrace
// (nx_log_caller_chain stack scan) traced the per-frame unload to:
//   nativeRender (0x6b52ec) -> player loop (0x69e890) -> 0x683f54 -> JNI thunk (0x685e10)
//   -> env->CallVoidMethodV(pauseJavaAndCallUnloadCallback)   [nativeApplicationUnload]
// The decision is libunity 0x69e858 `cbz w8, 0x69e894`: it SKIPS the application-unload block
// (0x69e85c..0x69e88c) when w8 == GetManager(1)+0x154 is 0, and RUNS it when the flag is set.
// In our headless boot that flag is set every frame (the Java UnityPlayer host would normally
// own this unload/scene-transition lifecycle, which we don't drive), so the engine unloads and
// reloads level0 forever. Force the gate to ALWAYS skip the unload block (`b 0x69e894`) so the
// first scene stays resident and the boot coroutine can actually advance. Once the engine
// reaches a steady frame, the native clock hook (patch_timemanager_clock) takes over. Opcode-
// guarded + reversible; if it ever genuinely needs to unload (real scene transition) this will
// need to be narrowed, but during boot the per-frame unload is purely pathological. [[xdive-nx-port]]
#define UNLOAD_GATE_OFF  0x69e858
#define UNLOAD_GATE_ORIG 0x340001e8u // cbz w8, 0x69e894
static void patch_suppress_unload(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)unity_mod.load_base + UNLOAD_GATE_OFF);
  if (*site == UNLOAD_GATE_ORIG) {
    *site = 0x1400000fu; // b 0x69e894 -- never run the per-frame ApplicationUnload block
    debugPrintf("patch: per-frame ApplicationUnload suppressed @ libunity+0x%x (reload-loop fix)\n", UNLOAD_GATE_OFF);
  } else {
    debugPrintf("patch: unload-gate site mismatch (0x%08x) -- SKIPPED\n", *site);
  }
}

static void nx_il2cpp_str(const void *s, char *buf, int max) {
  buf[0] = 0;
  if (!s) return;
  int len = *(const volatile int *)((const char *)s + 0x10);
  const unsigned short *ch = (const unsigned short *)((const char *)s + 0x14);
  int j = 0; if (len < 0) len = 0;
  for (int i = 0; i < len && j < max - 1; i++) buf[j++] = (char)ch[i];
  buf[j] = 0;
}

#define STK_SAVE \
  "  sub  sp, sp, #0xa0\n" \
  "  stp  x0, x1,   [sp, #0x00]\n" "  stp  x2, x3,   [sp, #0x10]\n" \
  "  stp  x4, x5,   [sp, #0x20]\n" "  stp  x6, x7,   [sp, #0x30]\n" \
  "  stp  x8, x9,   [sp, #0x40]\n" "  stp  x10, x11, [sp, #0x50]\n" \
  "  stp  x12, x13, [sp, #0x60]\n" "  stp  x14, x15, [sp, #0x70]\n" \
  "  stp  x16, x17, [sp, #0x80]\n" "  str  x30,      [sp, #0x90]\n"
#define STK_RESTORE \
  "  ldp  x0, x1,   [sp, #0x00]\n" "  ldp  x2, x3,   [sp, #0x10]\n" \
  "  ldp  x4, x5,   [sp, #0x20]\n" "  ldp  x6, x7,   [sp, #0x30]\n" \
  "  ldp  x8, x9,   [sp, #0x40]\n" "  ldp  x10, x11, [sp, #0x50]\n" \
  "  ldp  x12, x13, [sp, #0x60]\n" "  ldp  x14, x15, [sp, #0x70]\n" \
  "  ldp  x16, x17, [sp, #0x80]\n" "  ldr  x30,      [sp, #0x90]\n" \
  "  add  sp, sp, #0xa0\n"

// StageUpdate.RegisterPlayer hook: ensure OrangeConsoleCharacter._localPlayer (+0x108) = 1.
static __attribute__((used)) uint64_t g_regp_cont;
extern void regplayer_trampoline(void);
static void patch_localplayer_fix(void) {
  uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + 0xE12B84);
  if (site[0] != 0xd10203ffu) {
    debugPrintf("patch: RegisterPlayer site mismatch (0x%08x) -- SKIPPED\n", site[0]);
    return;
  }
  g_regp_cont = (uint64_t)(uintptr_t)il2cpp_mod.load_virtbase + 0xE12B84 + 16;
  uint64_t tr = (uint64_t)(uintptr_t)&regplayer_trampoline;
  site[0] = 0x58000050u; site[1] = 0xd61f0200u;
  site[2] = (uint32_t)tr; site[3] = (uint32_t)(tr >> 32);
  debugPrintf("patch: StageUpdate.RegisterPlayer -> _localPlayer fix @ il2cpp+0xe12b84\n");
}


// =====================================================================================
// WHICH CLASS IS THE PLAYER, AND IS THE ANALOG PATH EVER ENTERED?
//
// UpdateCharacterInput is virtual (Slot 88) with exactly two implementations:
//     OrangeCharacter.UpdateCharacterInput        @ 0xD02AC0  ->  "ret"  (no-op stub!)
//     OrangeConsoleCharacter.UpdateCharacterInput @ 0xEF1504  ->  ManualUpdate()
// OrangeNetCharacter does NOT override, so it inherits the stub.  If the offline port
// spawns the player as a net character, dispatch lands on `ret`, the analog stick is
// never read, and the _localPlayer gate I patched sits in code that never runs --
// which matches "not a single change" precisely.
//
// Two traces settle it in one run:
//   * StageUpdate.RegisterPlayer(tPlayer)  -> print the player's REAL class name
//   * InputManager.ManualUpdate()          -> did the analog path execute at all
// Entry-only trampolines; registers saved, prologue replayed, return to +16.
// =====================================================================================
void regplayer_logger(uint64_t x0, uint64_t x1) {
  (void)x0;
  static unsigned n;
  static void *(*get_class)(void *);
  static const char *(*get_name)(void *);
  if (!get_class) {
    get_class = (void *(*)(void *))so_find_export_global(&il2cpp_mod, "il2cpp_object_get_class");
    get_name  = (const char *(*)(void *))so_find_export_global(&il2cpp_mod, "il2cpp_class_get_name");
  }
  const char *nm = NULL;
  if (get_class && get_name && x1) {
    void *cls = get_class((void *)x1);
    if (cls) nm = get_name(cls);
  }
  unsigned lp = 0;
  if (x1 && nm && !strcmp(nm, "OrangeConsoleCharacter")) {
    volatile uint8_t *lp_ptr = (volatile uint8_t *)(x1 + 0x108);
    lp = *lp_ptr;
    if (!lp) { *lp_ptr = 1; lp = 1; debugPrintf("[player] RegisterPlayer: forced _localPlayer=1 on OrangeConsoleCharacter %p\n", (void *)x1); }
  } else if (x1 && nm && strstr(nm, "Character")) {
    lp = (unsigned)*(volatile uint8_t *)(x1 + 0x108);
  }
  ++n;
  if (n <= 16)
    debugPrintf("[player] RegisterPlayer #%u obj=%p class=%s localPlayer(+0x108)=%u\n",
                n, (void *)x1, nm ? nm : "?", lp);
}

extern void regplayer_trampoline(void);
__asm__(
  ".text\n.align 2\n.global regplayer_trampoline\n"
  ".type regplayer_trampoline, %function\n"
  "regplayer_trampoline:\n"
  STK_SAVE
  "  bl   regplayer_logger\n"          // (x0=this, x1=tPlayer still live)
  STK_RESTORE
  "  sub  sp, sp, #0x80\n"             // replay RegisterPlayer prologue (e12b84..90)
  "  str  x25, [sp, #48]\n"
  "  stp  x24, x23, [sp, #64]\n"
  "  stp  x22, x21, [sp, #80]\n"
  "  adrp x16, g_regp_cont\n  add x16, x16, :lo12:g_regp_cont\n"
  "  ldr  x16, [x16]\n  br x16\n"
);
// =====================================================================================
// THE REAL DESIGN-DATA FIX -- OpenReadString/OpenReadByte direct-read.
// =====================================================================================
// RE (this session): the design data lives in ENCRYPTED Unity bundles, loaded via the
// game's native pipeline: abconfig (bundle registry) -> AssetsBundleManager.dictBundleID
// -> GetBundleID -> AssetsLoad (decrypt bundle + extract asset + AesCrypto.Decrypt). The
// registry is filled by AssetsBundleManager.<OnStartLoadManifest> which reads the abconfig
// via `OpenReadString` (il2cpp 0xEF769C) -> `WebRequest` (0xEF757C): a file:// UnityWebRequest
// that busy-waits `while(!isDone)` then returns downloadHandler.text. On our fake-Android env
// that request opens the file but reads EMPTY -> abconfig="" -> 0 SetBundleID -> empty registry
// -> GetBundleID null -> design load falls back to feeding the raw encrypted BUNDLE to the
// AES decryptor -> CryptographicException. Fix: replace OpenReadString/OpenReadByte with a plain
// fopen+fread (strip file://). Then the registry fills and the native AssetsLoad does the rest.
// (Crypto RE-confirmed standard AES-256-CBC(key,iv); abconfig decodes to JSON. See PORT_NOTES.)
static void *(*g_arr_new)(void *, unsigned long);
static void *(*g_str_new)(const char *);
static void *g_byte_class;
static void nx_resolve_embed(void) {
  if (g_arr_new) return;
  g_arr_new = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_array_new");
  g_str_new = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_string_new");
  void *(*dget)(void)                          = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_domain_get");
  void *(*aopen)(void *, const char *)         = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_domain_assembly_open");
  void *(*aimg)(void *)                        = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_assembly_get_image");
  void *(*cfn)(void *, const char *, const char *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_class_from_name");
  if (dget && aopen && aimg && cfn) { void *d = dget(); void *a = aopen(d, "mscorlib"); void *im = a ? aimg(a) : NULL; g_byte_class = im ? cfn(im, "System", "Byte") : NULL; }
}
static const char *nx_strip_scheme(const char *p) {
  if (!strncmp(p, "file://", 7)) p += 7;         // file:///switch/... -> /switch/...
  while (p[0] == '/' && p[1] == '/') p++;
  return p;
}
void *openreadstring_hook(void *srcPath) {
  char path[400]; nx_il2cpp_str(srcPath, path, sizeof path);
  const char *p = nx_strip_scheme(path);
  FILE *f = fopen(p, "rb");
  if (!f) { debugPrintf("OpenReadString: fopen(%s) FAILED\n", p); return NULL; }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  char *buf = (sz >= 0) ? malloc((size_t)sz + 1) : NULL;
  size_t rd = buf ? fread(buf, 1, (size_t)sz, f) : 0; fclose(f);
  void *s = NULL;
  if (buf) { buf[rd] = 0; nx_resolve_embed(); if (g_str_new) s = g_str_new(buf); free(buf); }
  debugPrintf("OpenReadString(%s) -> %ld bytes direct (str=%p)\n", p, (long)rd, s);
  return s;
}
void *openreadbyte_hook(void *srcPath) {
  char path[400]; nx_il2cpp_str(srcPath, path, sizeof path);
  const char *p = nx_strip_scheme(path);
  FILE *f = fopen(p, "rb");
  if (!f) { debugPrintf("OpenReadByte: fopen(%s) FAILED\n", p); return NULL; }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  nx_resolve_embed();
  void *arr = (g_arr_new && g_byte_class && sz > 0) ? g_arr_new(g_byte_class, (unsigned long)sz) : NULL;
  size_t rd = arr ? fread((char *)arr + 0x20, 1, (size_t)sz, f) : 0; fclose(f);
  debugPrintf("OpenReadByte(%s) -> %ld bytes direct (arr=%p)\n", p, (long)rd, arr);
  return arr;
}
#define OPENREAD_GUARD 0xa9be4ff4u  // stp x20,x19,[sp,#-0x20]!
static void patch_openread(void) {
  struct { uint32_t off; void *hook; const char *nm; } H[] = {
    { 0xEF769C, (void *)&openreadstring_hook, "OpenReadString" },
    { 0xEF74F4, (void *)&openreadbyte_hook,   "OpenReadByte"   },
  };
  for (int i = 0; i < 2; i++) {
    uint32_t *site = (uint32_t *)((uint8_t *)il2cpp_mod.load_base + H[i].off);
    if (*site != OPENREAD_GUARD) { debugPrintf("patch: %s site mismatch (0x%08x) -- SKIPPED\n", H[i].nm, *site); continue; }
    uint64_t h = (uint64_t)(uintptr_t)H[i].hook;
    site[0] = 0x58000050u; site[1] = 0xd61f0200u; site[2] = (uint32_t)h; site[3] = (uint32_t)(h >> 32);
    debugPrintf("patch: %s -> direct-read hook @ il2cpp+0x%x\n", H[i].nm, H[i].off);
  }
}

// The engine lifecycle (JNI_OnLoad, the UnityPlayer boot sequence, the render
// loop) runs here on a dedicated large-stack thread spawned from main().
static void engine_main(void *arg) {
  (void)arg;
  // this thread runs .so code, so it needs its own bionic TLS (stack guard etc.)
  install_bionic_tls();
  // Register engine_main BEFORE il2cpp_init so Boehm stop-the-world can pause
  // it cleanly when a background thread triggers garbage collection.
  gc_register_thread((unsigned long)pthread_self(), threadGetCurHandle());

  jni_init();

  debugPrintf("looking up JNI_OnLoad entries...\n");
  int (*unity_JNI_OnLoad)(void *vm, void *reserved)  = (void *)so_try_find_addr_rx(&unity_mod, "JNI_OnLoad");
  debugPrintf("unity JNI_OnLoad  = %p\n", (void *)unity_JNI_OnLoad);
  int (*il2cpp_JNI_OnLoad)(void *vm, void *reserved) = (void *)so_try_find_addr_rx(&il2cpp_mod, "JNI_OnLoad");
  debugPrintf("il2cpp JNI_OnLoad = %p\n", (void *)il2cpp_JNI_OnLoad);

  if (unity_JNI_OnLoad) {
    debugPrintf("calling libunity JNI_OnLoad\n");
    unity_JNI_OnLoad(fake_vm, NULL);
  } else {
    fatal_error("libunity.so has no JNI_OnLoad");
  }
  if (il2cpp_JNI_OnLoad) {
    debugPrintf("calling libil2cpp JNI_OnLoad\n");
    il2cpp_JNI_OnLoad(fake_vm, NULL);
  }
  // libcri_ware_unity caches the JavaVM in ITS JNI_OnLoad; without this call CRIWARE
  // reports "JavaVM not found" and CRI Atom audio init fails (the game's bootstrap
  // depends on the audio subsystem coming up).
  int (*cri_JNI_OnLoad)(void *vm, void *reserved) = (void *)so_try_find_addr_rx(&cri_mod, "JNI_OnLoad");
  debugPrintf("cri JNI_OnLoad    = %p\n", (void *)cri_JNI_OnLoad);
  if (cri_JNI_OnLoad) {
    debugPrintf("calling libcri_ware_unity JNI_OnLoad\n");
    cri_JNI_OnLoad(fake_vm, NULL);
  }

  // On Android the NativeLoader/Java side starts the il2cpp managed runtime; we
  // replaced it, so kick it off ourselves. Point il2cpp at our extracted
  // global-metadata.dat (it loads <data_dir>/Metadata/global-metadata.dat) and
  // init the root domain. Without this the engine reports "Failed to load Il2CPP".
  {
    void (*il2cpp_set_data_dir)(const char *) =
        (void *)so_find_export_global(&il2cpp_mod, "il2cpp_set_data_dir");
    void *(*il2cpp_init)(const char *) =
        (void *)so_find_export_global(&il2cpp_mod, "il2cpp_init");
    if (il2cpp_set_data_dir) {
      debugPrintf("il2cpp_set_data_dir(\"%s\")\n", IL2CPP_DATA_DIR "/Managed");
      il2cpp_set_data_dir(IL2CPP_DATA_DIR "/Managed");   // bin/Data/Managed
    }
    if (il2cpp_init) {
      debugPrintf("calling il2cpp_init...\n");
      void *dom = il2cpp_init("IL2CPP Root Domain");
      debugPrintf("il2cpp_init -> %p\n", dom);
    } else {
      debugPrintf("WARNING: il2cpp_init export not found\n");
    }
    // For streaming_assets_path_hook (installed pre-finalize). Resolved here, after
    // init, so the runtime is up before the hook is first called (AssetsBundleManager.
    // Awake). Hook returns "file:///switch/xdive" -> UnityWebRequest uses Unity's local
    // file reader instead of libcurl (which rejected our "sdmc:" scheme).
    il2cpp_string_new_fn = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_string_new");
    debugPrintf("il2cpp_string_new = %p\n", (void *)il2cpp_string_new_fn);
    // Boehm GC stop-the-world with reusable thread registration, ESRCH on exited
    // threads, mmap/oc critical-section deferral, and register-root scanning.
    gc_install_reg_root_hook();
    debugPrintf("[gc] Boehm GC ENABLED (stop-the-world + register root hook active)\n");
    il2cpp_object_get_class_fn = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_object_get_class");
    il2cpp_class_get_name_fn   = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_class_get_name");
  }

  jni_dump_natives();
  resolve_natives();

  // fake Java objects handed to the native entry points
  void *context = jni_make_object("android.content.Context");
  void *surface = jni_make_object("android.view.Surface");

  // --- replay the UnityPlayer boot sequence (Stage 1) ---
  if (initJni) {
    debugPrintf("initJni\n");
    initJni(fake_env, NULL, context);
  }
  // create the gfx state off the surface; the int is the graphics-API id.
  // Unity creates its own EGL context off the ANativeWindow (our NWindow).
  if (nativeRecreateGfxState) {
    debugPrintf("nativeRecreateGfxState(0, surface)\n");
    nativeRecreateGfxState(fake_env, NULL, 0, surface);
  }
  if (nativeSendSurfaceChangedEvent) {
    debugPrintf("nativeSendSurfaceChangedEvent\n");
    nativeSendSurfaceChangedEvent(fake_env, NULL);
  }
  if (nativeFocusChanged) {
    debugPrintf("nativeFocusChanged(1)\n");
    nativeFocusChanged(fake_env, NULL, 1);
  }
  if (nativeResume) {
    debugPrintf("nativeResume\n");
    nativeResume(fake_env, NULL);
  }

  // --- touch input: wire the Switch HID panel to Unity (Stage 4) ---
  // nativeInjectEvent was recovered at RegisterNatives time (resolve_natives). Set up
  // the pad + touchscreen once; the per-frame pump lives in the render loop below.
  if (nativeInjectEvent) {
    android_native_input_init();
    debugPrintf("[input] HID wired: nativeInjectEvent=%p (touch=%d)\n",
                (void *)nativeInjectEvent, config.touchscreen);
  } else {
    debugPrintf("[input] WARNING: nativeInjectEvent is NULL\n");
  }
  appletHook(&g_applet_hook, nx_applet_hook_cb, NULL);
  saltynx_fps_init();

  int64_t (*il2cpp_gc_get_used_size)(void) =
      (void *)so_find_export_global(&il2cpp_mod, "il2cpp_gc_get_used_size");
  int64_t (*il2cpp_gc_get_heap_size)(void) =
      (void *)so_find_export_global(&il2cpp_mod, "il2cpp_gc_get_heap_size");

  if (!nativeRender)
    fatal_error("nativeRender was not registered by the engine.\n"
                "Boot sequence needs tracing (see PORT_NOTES.md).");

  // --- render loop ---
  { u64 tid = 0; svcGetThreadId(&tid, CUR_THREAD_HANDLE); debugPrintf("entering render loop [engine_main tid=%llu]\n", (unsigned long long)tid); }
  int boot_frames = 0;
  while (appletMainLoop() && !jni_quit_requested) {
    // Stage 4: pump the Switch touch panel -> Unity. Reads hidGetTouchScreenStates,
    // builds a fake android.view.MotionEvent (unity_input.c), and feeds it to the
    // recovered nativeInjectEvent. thiz is NULL to match every other native entry
    // point in this file (nativeRender/nativeResume/...). Runs before nativeRender so
    // this frame's input is visible to the engine's Update this frame.
    {
      int fe = __atomic_exchange_n(&g_focus_event, 0, __ATOMIC_ACQ_REL);
      if (fe < 0) {
        debugPrintf("[applet] focus lost -> releasing inputs & pausing\n");
        cpu_boost(0);
        if (nativeInjectEvent)
          android_native_input_release_all(nativeInjectEvent, fake_env, NULL);
        jni_prefs_flush();
        if (nativeFocusChanged) nativeFocusChanged(fake_env, NULL, 0);
        if (nativePause) nativePause(fake_env, NULL);
      } else if (fe > 0) {
        debugPrintf("[applet] focus gained -> resuming\n");
        if (nx_is_loading()) cpu_boost(1);
        if (nativeResume) nativeResume(fake_env, NULL);
        if (nativeFocusChanged) nativeFocusChanged(fake_env, NULL, 1);
      }
    }
    if (nativeInjectEvent)
      android_native_input_pump(nativeInjectEvent, fake_env, NULL);
    // 0x69E5B8 (the real render/player-loop fn) early-returns when the global flag at
    // libunity 0x182ABE8 is set. It got stuck-set after the boot surface-recreate, freezing
    // the player loop at frame 1 (frameCount=1, Time frozen, WaitForSeconds never elapses).
    // Force-clear it each frame so the loop actually runs. DIAGNOSTIC+FIX -- log its value.
    static volatile uint8_t *skip_flag;
    if (!skip_flag) skip_flag = (volatile uint8_t *)((uint8_t *)unity_mod.load_virtbase + 0x182ABE8);
    *skip_flag = 0;

    static volatile uint32_t *ondemand;
    if (!ondemand) ondemand = (volatile uint32_t *)((uint8_t *)unity_mod.load_virtbase + 0x181D748);
    *ondemand = 0;

    if (!g_native_clock_active) {
      static char *g_tm; static struct timespec g_tm_last;
      static int g_my_fc;
      if (!g_tm) {
        char *(*get_tm)(void) = (char *(*)(void))((uint8_t *)unity_mod.load_virtbase + 0x42DF74);
        char *t = get_tm();
        if (t) { g_tm = t; clock_gettime(CLOCK_MONOTONIC, &g_tm_last); }
      }
      if (g_tm) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        double dt = (double)(now.tv_sec - g_tm_last.tv_sec) + (double)(now.tv_nsec - g_tm_last.tv_nsec) / 1e9;
        g_tm_last = now;
        if (dt < 0.0) dt = 0.0; else if (dt > 0.1) dt = 0.1;
        g_my_fc++;
        *(volatile float *)(g_tm + 0xA8) = (float)dt;
        *(volatile int   *)(g_tm + 0xC8) = g_my_fc;
      }
    }

    nx_force_boot_gates();  // re-assert the 7 state-11 manager ready-bools until boot completes
    int nr = nativeRender(fake_env, NULL);
    g_frame++;

    if (nr == 0) {
      static u64 last_wake; static int tries;
      if (tries < 80 && (g_frame - last_wake) >= 30) {
        last_wake = g_frame; tries++;
        if (nativeResume) nativeResume(fake_env, NULL);
        if (nativeFocusChanged) nativeFocusChanged(fake_env, NULL, 1);
        debugPrintf("WAKE: nativeRender=0 -> re-sent resume+focus (try %d, frame %llu)\n",
                    tries, (unsigned long long)g_frame);
      }
    }

    if (boot_frames < 20) ++boot_frames;
    /* Safety fallback: LoadingUI.DisableUI normally turns off boot CPU boost once
     * the initial loading screen closes; if a boot path never triggers it, drop
     * boot boost after 1200 frames (~20s) so boost can never get stuck ON. */
    if (g_frame == 1200 && !__atomic_load_n(&g_boot_ui_seen, __ATOMIC_ACQUIRE))
      nx_on_loading_end();
    // log the first few frames, then once a second, so a captured log shows
    // whether rendering keeps flowing (vs. wedging again after frame 4)
    if (boot_frames < 5)
      debugPrintf("rendered frame %llu\n", (unsigned long long)g_frame);
    if (config.debug_log && (g_frame % 600) == 0) {
      size_t oc_live = 0, oc_pool_mb = 0, oc_recl = 0, mmap_u = 0, mmap_t = 0;
      size_t jni_live = 0, jni_freed = 0;
      unsigned long gc_susp = 0, gc_rest = 0;
      oc_get_stats(&oc_live, &oc_pool_mb, &oc_recl, &mmap_u, &mmap_t);
      jni_get_stats(&jni_live, &jni_freed);
      gc_get_stats(&gc_susp, &gc_rest);
      int64_t gc_used = il2cpp_gc_get_used_size ? (il2cpp_gc_get_used_size() >> 20) : -1;
      int64_t gc_heap = il2cpp_gc_get_heap_size ? (il2cpp_gc_get_heap_size() >> 20) : -1;
      debugPrintf("[mem] f=%llu gc=%lld/%lldMB (susp=%lu/%lu) oc=%zu/%zuMB (recl=%zuMB) mmap=%zu/%zuMB jni=%zu (freed=%zu)\n",
                  (unsigned long long)g_frame,
                  (long long)gc_used, (long long)gc_heap, gc_susp, gc_rest,
                  oc_live, oc_pool_mb, oc_recl, mmap_u, mmap_t, jni_live, jni_freed);
    }
  }

  debugPrintf("shutting down\n");
  cpu_boost(0);
  saltynx_fps_shutdown();
  appletUnhook(&g_applet_hook);
  jni_prefs_flush();
  if (nativePause) nativePause(fake_env, NULL);
  if (nativeDone)  nativeDone(fake_env, NULL);
  gc_unregister_thread((unsigned long)pthread_self());
}

// DEMAND-COMMIT (OC) arena setup. The OC arena (imports.c) serves Unity's big
// PROT_NONE reservations from stack-region address windows and aliases a shared heap
// commit-pool in on mprotect(RW) via svcMapMemory. The stack region is fragmented into
// several holes (none big enough alone), so we arm ONE window per hole and share the
// pool. Fixes the gameplay-scene OOM (Unity reserves ~2 GB but writes a fraction; a
// single 640 MB window overflowed the rest to the FULL-COMMIT arena -> OOM).
#define OC_POOL_BYTES   ((size_t)1024 * 1024 * 1024)   // shared commit-pool (memalign from newlib)
extern int oc_arena_init(void *pool, size_t pool_bytes);
extern int oc_arena_add_window(void *window, size_t window_bytes);
extern void oc_sweep_foreign(void);

// scan the stack region and arm an OC window on EVERY MMAP_ARENA_ALIGN-aligned hole
// (svcMapMemory only aliases into the stack region; virtmemFindStack refuses large
// windows, so scan directly). Reserves each via virtmem + adds it to the OC arena.
// Returns total window bytes armed (0 => none). The pool must be armed first.
static Handle g_tls_seed_handles[96];
static int    g_tls_seed_count;

static size_t oc_arm_stack_windows(void) {
  u64 sbase = 0, ssize = 0;
  svcGetInfo(&sbase, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&ssize, InfoType_StackRegionSize,    CUR_PROCESS_HANDLE, 0);
  if (!sbase || !ssize) return 0;
  u64 end = sbase + ssize, a = sbase;
  size_t total = 0; int holes = 0, mapped = 0, added = 0;
  while (a < end) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
    u64 ms = mi.addr, me = mi.addr + mi.size;
    if (me <= a) break;                                  // no-progress guard
    if (mi.type == MemType_Unmapped) {
      u64 hs = ms < sbase ? sbase : ms, he = me > end ? end : me;
      if (he > hs) {
        if (holes < 8)
          debugPrintf("[oc] stack hole %d: %p .. %p (%u MB)\n",
                      holes++, (void *)hs, (void *)he, (unsigned)((he - hs) >> 20));
        u64 aligned = (hs + (g_mmap_big_align - 1)) & ~(g_mmap_big_align - 1);
        u64 avail = (he > aligned) ? ((he - aligned) & ~(g_mmap_big_align - 1)) : 0;
        if (avail >= g_mmap_big_align) {                 // at least one aligned slot
          VirtmemReservation *rv = NULL;
          virtmemLock(); rv = virtmemAddReservation((void *)aligned, avail); virtmemUnlock();
          if (rv && oc_arena_add_window((void *)aligned, avail)) {
            total += avail; added++;
            debugPrintf("[oc] window %d: %u MB @ %p\n", added, (unsigned)(avail >> 20), (void *)aligned);
          }
        }
      }
    } else mapped++;
    a = me;
  }
  debugPrintf("[oc] stack scan: base=%p size=%u MB, %d holes, %d mapped, %d windows, %u MB total\n",
              (void *)sbase, (unsigned)(ssize >> 20), holes, mapped, added, (unsigned)(total >> 20));
  return total;
}

int main(int argc, char *argv[]) {
  cpu_boost(1);
  g_crash_reent = nx_threadvars()->reent;  // fallback reent for the crash path

  // the libs write logs to `stderr`; point our fake at the real newlib stream
  // so fprintf(stderr,...) doesn't dereference the 0x1337 placeholder
  stderr_fake = stderr;

  debugPrintf("=== xdive_nx boot (argc=%d) === [build " __DATE__ " " __TIME__ "]\n", argc);
  enter_data_dir(argc, argv);
  {
    char cwd[256] = { 0 };
    getcwd(cwd, sizeof(cwd));
    debugPrintf("cwd = %s\n", cwd);
  }

  if (read_config(CONFIG_NAME) < 0)
    write_config(CONFIG_NAME);

  perf_init_handheld_460();
  check_syscalls();
  check_data();
  set_screen_size(config.screen_width, config.screen_height);

  {
    extern char *fake_heap_start, *fake_heap_end;
    debugPrintf("newlib heap = %u MB\n", (unsigned)((fake_heap_end - fake_heap_start) / (1024 * 1024)));
  }
  debugPrintf("  .so base   = %p\n", heap_so_base);
  debugPrintf("  .so zone   = %u MB\n", (unsigned)(heap_so_limit / (1024 * 1024)));

  // --- TLS pre-seed: pin the kernel thread-TLS page pool OUTSIDE the OC windows ---
  // The kernel packs 8 thread TLS slots per 4K page and maps a NEW page (MemType 12,
  // ThreadLocal, RW) into the STACK REGION whenever the all-time concurrent-thread
  // peak grows.  Those pages ignore libnx virtmem reservations, so mid-game they
  // landed INSIDE armed OC windows: the page sat in a reserved-but-uncommitted
  // range, the later commit failed (0xd401) and was skipped, and Unity then wrote
  // straight through the still-mapped TLS page -- corrupting a live thread's
  // ThreadVars (magic/handle at TLS+0x1E0) => the recurring svcBreak-in-mutexLock
  // "User Break" crash (Aug 24 report: TLS=0x5e5a6e00; Aug 29: type=12 @ 0x45fbf000).
  // Fix: momentarily create a burst of never-started threads BEFORE the window scan,
  // forcing the kernel to allocate its whole TLS page pool NOW (the pages are then
  // mapped, so the hole scan excludes them), then close them: their slots recycle for
  // every later thread, the lifetime peak is already established, and the kernel
  // never needs to map another TLS page.  96 slots >> the game's ~45 concurrent
  // threads.  Unstarted threads need no stack of their own and cost nothing.
  {
    enum { TLS_SEED = 96 };
    static Handle tls_seed[TLS_SEED];
    static u8 tls_seed_stack[0x1000] __attribute__((aligned(0x1000)));
    int made = 0;
    for (; made < TLS_SEED; made++) {
      Result rc = svcCreateThread(&tls_seed[made], (void *)&cpu_boost /* never started */, NULL,
                                  tls_seed_stack + sizeof(tls_seed_stack), 0x3B, -2);
      if (R_FAILED(rc)) { debugPrintf("[oc] TLS pre-seed stopped at %d (rc=0x%x)" "\n", made, rc); break; }
    }
    debugPrintf("[oc] TLS pre-seed: %d thread slots pinned (TLS pages now mapped, excluded from windows)" "\n", made);
    g_tls_seed_count = made;
    for (int i = 0; i < made; i++) g_tls_seed_handles[i] = tls_seed[i];
  }

  // --- arm the stack-region demand-commit (OC) arena BEFORE the engine mmaps ---
  // Big PROT_NONE reservations then live in a cheap stack-region window and only the
  // pages Unity actually writes get physical (aliased from the pool on mprotect). Any
  // failure leaves OC disabled -> big reservations fall back to the heap arena as before.
  {
    const size_t MB = 1024 * 1024;
    size_t oc_pool_bytes = (g_total_heap_bytes >= (size_t)4608 * MB) ? ((size_t)1024 * MB)
                         : (g_total_heap_bytes >= (size_t)2400 * MB) ? ((size_t)768 * MB)
                         : ((size_t)384 * MB);
    void *pool = memalign(0x1000, oc_pool_bytes);
    if (pool && oc_arena_init(pool, oc_pool_bytes)) {
      size_t total = oc_arm_stack_windows();          // arm one window per stack hole
      if (total)
        debugPrintf("[oc] ARMED: %u MB windows (align %u MB), pool %u MB @ %p\n",
                    (unsigned)(total >> 20), (unsigned)(g_mmap_big_align >> 20),
                    (unsigned)(oc_pool_bytes >> 20), pool);
      else
        debugPrintf("[oc] DISABLED: no usable stack hole -> heap-backed arena only\n");
    } else {
      debugPrintf("[oc] DISABLED: pool=%p (%u MB) alloc failed -> heap-backed arena only\n",
                  pool, (unsigned)(oc_pool_bytes >> 20));
    }
  }

  // release the TLS pre-seed now that the window scan is done: the unstarted threads
  // are destroyed, their TLS slots go back on the kernel free-list, and every later
  // thread reuses them -- no new ThreadLocal pages can appear inside the windows.
  for (int i = 0; i < g_tls_seed_count; i++) svcCloseHandle(g_tls_seed_handles[i]);
  if (g_tls_seed_count)
    debugPrintf("[oc] TLS pre-seed: released %d slots for reuse\n", g_tls_seed_count);

  // --- load the engine + game + middleware ---
  void *cursor = heap_so_base;
  size_t remaining = heap_so_limit;
  load_module(&unity_mod,  UNITY_SO_NAME,  &cursor, &remaining);
  load_module(&il2cpp_mod, IL2CPP_SO_NAME, &cursor, &remaining);
  load_module(&cri_mod,    CRI_SO_NAME,    &cursor, &remaining);
  load_module(&burst_mod,  BURST_SO_NAME,  &cursor, &remaining);

  update_imports();

  // relocate, then resolve all (cross-module + import table)
  so_module *mods[] = { &unity_mod, &il2cpp_mod, &cri_mod, &burst_mod };
  for (unsigned i = 0; i < 4; i++)
    so_relocate(mods[i]);
  for (unsigned i = 0; i < 4; i++)
    so_resolve(mods[i], dynlib_functions, dynlib_numfunctions, 1);

  // bypass libunity's bogus "Failed to load Il2CPP" dialog -- must run while the
  // code segment is still writable (before so_finalize maps it RX)
  patch_il2cpp_check();
  patch_swappy_pacing();
  patch_native_render_gate();
  patch_force_playerloop();
  nx_patch_unity_regions();  // 256MB->64MB region granularity: makes applet/4GB launch fit (before init_array)
  patch_datapath();
  patch_streaming_assets();
  patch_skip_save();
  patch_protect_persistent_files();
  patch_skip_gpg_auth();
  patch_localplayer_fix();
  patch_switch_gamepad_bindings();
  patch_caching_ready();
  patch_shader_warmup();
  patch_loadingui_nre();
  patch_loading_cpu_boost();
  patch_scene_async_gates();
  patch_manifest_sync_load();
  patch_manifest_flag();
  patch_singleasset_sync_load();
  patch_reflection_probe_tick();
  patch_timemanager_clock();
  patch_suppress_unload();
  patch_openread();

  static const char *mod_names[] = { UNITY_SO_NAME, IL2CPP_SO_NAME, CRI_SO_NAME, BURST_SO_NAME };
  for (unsigned i = 0; i < 4; i++) {
    debugPrintf("finalize %s ...\n", mod_names[i]);
    so_finalize(mods[i]);
    debugPrintf("flush caches %s ...\n", mod_names[i]);
    so_flush_caches(mods[i]);
    debugPrintf("flush caches %s done\n", mod_names[i]);
    debugPrintf("finalize %s done\n", mod_names[i]);
  }
  // the libs read their stack-guard from TPIDR_EL0; give the main thread a
  // bionic-compatible TLS before any .so code (the init arrays) runs
  install_bionic_tls();

  // run C++ static initializers (libc++ statics live in unity/il2cpp)
  for (unsigned i = 0; i < 4; i++) {
    debugPrintf("init_array %s ...\n", mod_names[i]);
    so_execute_init_array(mods[i]);
    debugPrintf("init_array %s done\n", mod_names[i]);
  }
  for (unsigned i = 0; i < 4; i++)
    so_free_temp(mods[i]);
  debugPrintf("all modules finalized + initialized\n");

  // --- run the engine on a dedicated big-stack thread ---
  // Unity drives JNI_OnLoad/render on threads with large stacks; the libnx main
  // thread stack is too small for the engine's deep C++ render init (it
  // overflowed in libunity's allocator/std::ostream setup). Hand the whole
  // engine lifecycle to a 16 MB-stack thread and wait on it.
  Thread engine;
  // cpuid -2 = default core for this process (0~3 are explicit cores; -1 is
  // invalid here and returns InvalidCoreId on Ryujinx)
  Result trc = threadCreate(&engine, engine_main, NULL, NULL, 16 * 1024 * 1024, 0x2C, -2);
  if (R_FAILED(trc))
    fatal_error("threadCreate(engine) failed:\n%08x", trc);
  threadStart(&engine);

  // diagnostic hang watchdog (deletable): dumps the engine thread if it wedges
  g_engine_handle = engine.handle;
  Thread wd;
  if (R_SUCCEEDED(threadCreate(&wd, watchdog_main, NULL, NULL, 0x8000, 0x2C, -2)))
    threadStart(&wd);

  // drive Swappy's Choreographer vsync so the frame pacer doesn't wedge
  Thread chr;
  if (R_SUCCEEDED(threadCreate(&chr, choreographer_driver_main, NULL, NULL, 0x20000, 0x2C, -2)))
    threadStart(&chr);

  threadWaitForExit(&engine);
  threadClose(&engine);

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
