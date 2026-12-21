/* imports.c -- .so import resolution for Unity 2020.3 / IL2CPP
 *
 * Maps the Android symbols imported by libunity/libil2cpp/libcri_ware_unity/
 * lib_burst_generated onto Switch implementations. Symbols NOT in this table
 * (std::*, __cxa_* RTTI, il2cpp<->unity cross-refs) resolve module-to-module
 * (so_resolve_symbol). The table takes priority, so e.g. EGL/GLES land on
 * switch-mesa and the bionic libc calls land on our shims.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <errno.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <locale.h>
#include <malloc.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h> // GLES3 superset of gl2 (Unity uses GLES3; needs glGetStringi)
#include <zlib.h>
#include <switch.h>

#include "config.h"
#include "so_util.h"
#include "util.h"
#include "error.h"
#include "libc_shim.h"
#include "android_native.h"
#include "android_native_input.h"
#include "saltynx_fps.h"
#include "imports.h"

extern uintptr_t __cxa_atexit;
extern uintptr_t __stack_chk_fail;

static char *__ctype_ = (char *)&_ctype_;
static uint64_t __stack_chk_guard_fake = 0x4242424242424242;

FILE *stderr_fake = (FILE *)0x1337;

// ---------------------------------------------------------------------------
// logging
// ---------------------------------------------------------------------------

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
#ifdef DEBUG_LOG
  if (!config.debug_log) return 0;
  va_list list;
  static char string[0x1000];
  va_start(list, fmt);
  vsnprintf(string, sizeof(string), fmt, list);
  va_end(list);
  debugPrintf("%s: %s\n", tag, string);
#else
  (void)prio; (void)tag; (void)fmt;
#endif
  return 0;
}

int __android_log_write(int prio, const char *tag, const char *text) {
  (void)prio;
  debugPrintf("%s: %s\n", tag, text);
  return 0;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list va) {
#ifdef DEBUG_LOG
  if (!config.debug_log) return 0;
  static char string[0x1000];
  vsnprintf(string, sizeof(string), fmt, va);
  debugPrintf("%s: %s\n", tag, string);
#else
  (void)prio; (void)tag; (void)fmt; (void)va;
#endif
  return 0;
}

void __assert2(const char *file, int line, const char *func, const char *expr) {
  debugPrintf("assertion failed:\n%s:%d (%s): %s\n", file, line, func, expr);
  assert(0);
}

// ---------------------------------------------------------------------------
// pthread: bionic objects are smaller than newlib's, so the game allocates
// undersized storage. We treat the bionic handle as a pointer slot and stash a
// real newlib object behind it (same scheme as the gtactw/max_nx ports).
// ---------------------------------------------------------------------------

/*
 * A bionic pthread object is only guaranteed 4-byte alignment on arm64 (the
 * first hardware trace of this shim passed a mutex at ...BBC).  Storing an
 * atomic 64-bit host pointer directly in its first bytes therefore generates
 * an alignment-faulting `stlr xN, [slot]`.
 *
 * Keep a 32-bit atomic state in the naturally aligned first word and the host
 * pointer as ordinary bytes immediately after it.  READY is release-published
 * only after memcpy wrote the pointer; acquire readers may then copy it out.
 * This preserves single-winner lazy initialization without ever issuing an
 * unaligned 64-bit atomic access.  Android's LP64 mutex/cond objects have ample
 * opaque storage for this 12-byte private layout.
 */
#define FAKE_PTHREAD_STATE_BUSY  0xF17E0001u
#define FAKE_PTHREAD_STATE_READY 0xF17E0002u
#define FAKE_PTHREAD_PTR_OFFSET  sizeof(uint32_t)

static uint32_t fake_pthread_state_load(const void *slot) {
  return __atomic_load_n((const uint32_t *)slot, __ATOMIC_ACQUIRE);
}

static void fake_pthread_backing_store(void *slot, const void *backing) {
  memcpy((uint8_t *)slot + FAKE_PTHREAD_PTR_OFFSET, &backing, sizeof(backing));
}

static void *fake_pthread_backing_load(const void *slot) {
  void *backing = NULL;
  memcpy(&backing, (const uint8_t *)slot + FAKE_PTHREAD_PTR_OFFSET, sizeof(backing));
  return backing;
}

static int alloc_mutex_backing(int recursive, pthread_mutex_t **out) {
  pthread_mutex_t *m = calloc(1, sizeof(pthread_mutex_t));
  if (!m) return -1;
  // Build a genuinely recursive newlib mutex via the real attr API. The previous
  // code stamped PTHREAD_RECURSIVE_MUTEX_INITIALIZER and then called
  // pthread_mutex_init(m, NULL), which RE-INITIALIZES m as a default
  // (non-recursive) mutex -- silently clobbering the recursive type. Unity/libc++
  // create recursive mutexes and re-lock them on the same thread, so a
  // non-recursive backing self-deadlocks in svcArbitrateLock on the 2nd lock.
  int ret;
  if (recursive) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    ret = pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
  } else {
    ret = pthread_mutex_init(m, NULL);
  }
  if (ret != 0) { free(m); return -1; }
  *out = m;
  return 0;
}

int pthread_mutex_init_fake(pthread_mutex_t **uid, const int *mutexattr) {
  if (!uid) return EINVAL;
  __atomic_store_n((uint32_t *)uid, FAKE_PTHREAD_STATE_BUSY, __ATOMIC_RELEASE);
  pthread_mutex_t *m = NULL;
  const int recursive = (mutexattr && *mutexattr == 1);
  int ret = alloc_mutex_backing(recursive, &m);
  if (ret != 0) {
    __atomic_store_n((uint32_t *)uid, 0, __ATOMIC_RELEASE);
    return ret;
  }
  fake_pthread_backing_store(uid, m);
  __atomic_store_n((uint32_t *)uid, FAKE_PTHREAD_STATE_READY, __ATOMIC_RELEASE);
  return 0;
}

int pthread_mutex_destroy_fake(pthread_mutex_t **uid) {
  if (!uid) return 0;
  for (;;) {
    uint32_t state = fake_pthread_state_load(uid);
    if (state == FAKE_PTHREAD_STATE_BUSY) {
      svcSleepThread(100000);
      continue;
    }
    if (state != FAKE_PTHREAD_STATE_READY) {
      __atomic_store_n((uint32_t *)uid, 0, __ATOMIC_RELEASE);
      return 0;
    }
    uint32_t expected = FAKE_PTHREAD_STATE_READY;
    if (!__atomic_compare_exchange_n((uint32_t *)uid, &expected,
                                     FAKE_PTHREAD_STATE_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      continue;
    /* newlib's pthread_mutex_destroy only validates the mutex type; it does
     * not reject a locked mutex.  Freeing the backing here can therefore race
     * a CRI lock owner/waiter and make libnx's mutexLock break the process.
     * Keep the backing and the guest slot live.  These objects are few and
     * process-scoped; a later explicit init may install a new backing while
     * the retired one remains safely allocated for any in-flight user. */
    __atomic_store_n((uint32_t *)uid, FAKE_PTHREAD_STATE_READY,
                     __ATOMIC_RELEASE);
    static unsigned pinned_logs;
    if (__sync_fetch_and_add(&pinned_logs, 1) < 8)
      debugPrintf("[sync] mutex backing pinned on destroy @ %p\n", (void *)uid);
    return 0;
  }
}
static int ensure_mutex(pthread_mutex_t **uid, pthread_mutex_t **out) {
  // A non-private state is a bionic static initializer: 0 = normal,
  // 0x4000 = recursive, 0x8000 = errorcheck, etc.
  if (!uid) return EINVAL;
  for (;;) {
    uint32_t state = fake_pthread_state_load(uid);
    if (state == FAKE_PTHREAD_STATE_READY) {
      pthread_mutex_t *m = fake_pthread_backing_load(uid);
      if (!m) return EINVAL;
      if (out) *out = m;
      return 0;
    }
    if (state == FAKE_PTHREAD_STATE_BUSY) {
      static unsigned wait_logs;
      if (__sync_fetch_and_add(&wait_logs, 1) < 8)
        debugPrintf("[sync] waiting for lazy mutex init @ %p\n", (void *)uid);
      svcSleepThread(100000); /* 0.1 ms; initialization is normally tiny */
      continue;
    }

    uint32_t expected = state;
    if (!__atomic_compare_exchange_n((uint32_t *)uid, &expected,
                                     FAKE_PTHREAD_STATE_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      continue;

    pthread_mutex_t *m = NULL;
    const int recursive = (state == 0x4000);
    int ret = alloc_mutex_backing(recursive, &m);
    if (ret != 0) {
      __atomic_store_n((uint32_t *)uid, state, __ATOMIC_RELEASE);
      return ret;
    }
    fake_pthread_backing_store(uid, m);
    __atomic_store_n((uint32_t *)uid, FAKE_PTHREAD_STATE_READY, __ATOMIC_RELEASE);
    if (out) *out = m;
    return 0;
  }
}
int pthread_mutex_lock_fake(pthread_mutex_t **uid) {
  pthread_mutex_t *m = NULL;
  int r = ensure_mutex(uid, &m); if (r != 0) return r; return pthread_mutex_lock(m);
}
int pthread_mutex_trylock_fake(pthread_mutex_t **uid) {
  pthread_mutex_t *m = NULL;
  int r = ensure_mutex(uid, &m); if (r != 0) return r; return pthread_mutex_trylock(m);
}
int pthread_mutex_unlock_fake(pthread_mutex_t **uid) {
  pthread_mutex_t *m = NULL;
  int r = ensure_mutex(uid, &m); if (r != 0) return r; return pthread_mutex_unlock(m);
}

// bionic pthread_mutexattr_t is an int holding the type. settype MUST be real:
// Unity creates RECURSIVE mutexes (init+settype(PTHREAD_MUTEX_RECURSIVE=1)) and
// re-locks them on the same thread; a no-op settype left them NORMAL -> the
// second lock self-deadlocks in svcArbitrateLock. init zeroes (default normal);
// pthread_mutex_init_fake reads *attr==1 -> recursive.
int pthread_mutexattr_init_fake(int *attr) { if (attr) *attr = 0; return 0; }
int pthread_mutexattr_settype_fake(int *attr, int type) { if (attr) *attr = type; return 0; }

static int alloc_cond_backing(pthread_cond_t **out) {
  pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
  if (!c) return -1;
  if (pthread_cond_init(c, NULL) != 0) { free(c); return -1; }
  *out = c;
  return 0;
}

int pthread_cond_init_fake(pthread_cond_t **cnd, const int *condattr) {
  (void)condattr;
  if (!cnd) return EINVAL;
  __atomic_store_n((uint32_t *)cnd, FAKE_PTHREAD_STATE_BUSY, __ATOMIC_RELEASE);
  pthread_cond_t *c = NULL;
  int ret = alloc_cond_backing(&c);
  if (ret != 0) {
    __atomic_store_n((uint32_t *)cnd, 0, __ATOMIC_RELEASE);
    return ret;
  }
  fake_pthread_backing_store(cnd, c);
  __atomic_store_n((uint32_t *)cnd, FAKE_PTHREAD_STATE_READY, __ATOMIC_RELEASE);
  return 0;
}
// like ensure_mutex: small values are bionic static cond initializers
static int ensure_cond(pthread_cond_t **cnd, pthread_cond_t **out) {
  if (!cnd) return EINVAL;
  for (;;) {
    uint32_t state = fake_pthread_state_load(cnd);
    if (state == FAKE_PTHREAD_STATE_READY) {
      pthread_cond_t *c = fake_pthread_backing_load(cnd);
      if (!c) return EINVAL;
      if (out) *out = c;
      return 0;
    }
    if (state == FAKE_PTHREAD_STATE_BUSY) {
      static unsigned wait_logs;
      if (__sync_fetch_and_add(&wait_logs, 1) < 8)
        debugPrintf("[sync] waiting for lazy cond init @ %p\n", (void *)cnd);
      svcSleepThread(100000);
      continue;
    }

    uint32_t expected = state;
    if (!__atomic_compare_exchange_n((uint32_t *)cnd, &expected,
                                     FAKE_PTHREAD_STATE_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      continue;

    pthread_cond_t *c = NULL;
    int ret = alloc_cond_backing(&c);
    if (ret != 0) {
      __atomic_store_n((uint32_t *)cnd, state, __ATOMIC_RELEASE);
      return ret;
    }
    fake_pthread_backing_store(cnd, c);
    __atomic_store_n((uint32_t *)cnd, FAKE_PTHREAD_STATE_READY, __ATOMIC_RELEASE);
    if (out) *out = c;
    return 0;
  }
}
int pthread_cond_broadcast_fake(pthread_cond_t **cnd) {
  pthread_cond_t *c = NULL;
  int r = ensure_cond(cnd, &c); if (r != 0) return r;
  return pthread_cond_broadcast(c);
}
int pthread_cond_signal_fake(pthread_cond_t **cnd) {
  pthread_cond_t *c = NULL;
  int r = ensure_cond(cnd, &c); if (r != 0) return r;
  return pthread_cond_signal(c);
}
int pthread_cond_destroy_fake(pthread_cond_t **cnd) {
  if (!cnd) return 0;
  for (;;) {
    uint32_t state = fake_pthread_state_load(cnd);
    if (state == FAKE_PTHREAD_STATE_BUSY) {
      svcSleepThread(100000);
      continue;
    }
    if (state != FAKE_PTHREAD_STATE_READY) {
      __atomic_store_n((uint32_t *)cnd, 0, __ATOMIC_RELEASE);
      return 0;
    }
    uint32_t expected = FAKE_PTHREAD_STATE_READY;
    if (!__atomic_compare_exchange_n((uint32_t *)cnd, &expected,
                                     FAKE_PTHREAD_STATE_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      continue;
    /* newlib likewise cannot tell us whether a condition variable still has
     * waiters.  Preserve the backing so a racing signal/wakeup never touches
     * freed or recycled memory. */
    __atomic_store_n((uint32_t *)cnd, FAKE_PTHREAD_STATE_READY,
                     __ATOMIC_RELEASE);
    static unsigned pinned_logs;
    if (__sync_fetch_and_add(&pinned_logs, 1) < 8)
      debugPrintf("[sync] cond backing pinned on destroy @ %p\n", (void *)cnd);
    return 0;
  }
}
// Bound EVERY cond-wait (untimed AND timed) to at most COND_WAIT_CAP_MS.
// UNTIMED (pthread_cond_wait): Unity's engine -- the job system, GfxDevice sync, and
// crucially the PreloadManager async-load worker -- blocks the main/worker thread in a
// plain pthread_cond_wait. A raced/lost pthread_cond_signal (or a bionic static-cond
// object mismatch across signal/wait) then parks that worker FOREVER, so a queued
// AssetBundle.LoadFromMemoryAsync operation is never processed: its AsyncOperation.isDone
// never flips, AssetsBundleManager.<OnStartLoadManifest> stays in its `while(!isDone)
// yield` loop, IsLoadManifest is never set, and the boot's state-11 gate (and
// ConsolePackageManager.Init, which reads the same +0x58 byte) hang = permanent BLACK
// SCREEN. Waking every ~16 ms as a spurious wakeup lets the waiter re-check its predicate
// (POSIX-legal: correct waiters always loop on the predicate), breaking the lost-wakeup
// stall without changing correct behaviour. Mirrors the fix in the working vln_nx port.
// TIMED (pthread_cond_timedwait): libc++/Swappy compute an ABSOLUTE deadline vs
// CLOCK_MONOTONIC, but newlib/libnx may measure "now" against a different clock -- a
// mismatch turns a ~16 ms vsync wait into an effectively infinite one. Re-deriving
// now(MONOTONIC)+min(requested, CAP) bounds it regardless of clock. [[xdive-nx-port]]
#define COND_WAIT_CAP_MS 16
int pthread_cond_wait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx) {
  pthread_cond_t *c = NULL; pthread_mutex_t *m = NULL;
  int r = ensure_cond(cnd, &c); if (r != 0) return r;
  r = ensure_mutex(mtx, &m); if (r != 0) return r;
  struct timespec cap;
  clock_gettime(CLOCK_MONOTONIC, &cap);
  long add = COND_WAIT_CAP_MS * 1000000L;
  cap.tv_sec  += (cap.tv_nsec + add) / 1000000000L;
  cap.tv_nsec  = (cap.tv_nsec + add) % 1000000000L;
  r = pthread_cond_timedwait(c, m, &cap);
  return (r == ETIMEDOUT) ? 0 : r; // timeout -> report as a spurious wakeup
}
int pthread_cond_timedwait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx, const struct timespec *t) {
  pthread_cond_t *c = NULL; pthread_mutex_t *m = NULL;
  int r = ensure_cond(cnd, &c); if (r != 0) return r;
  r = ensure_mutex(mtx, &m); if (r != 0) return r;
  struct timespec now, cap;
  clock_gettime(CLOCK_MONOTONIC, &now);
  long add = COND_WAIT_CAP_MS * 1000000L;
  cap.tv_sec  = now.tv_sec + (now.tv_nsec + add) / 1000000000L;
  cap.tv_nsec = (now.tv_nsec + add) % 1000000000L;
  // honor the caller's deadline if it's sooner than our cap; else clamp to cap
  const struct timespec *use = &cap;
  if (t && (t->tv_sec < cap.tv_sec ||
            (t->tv_sec == cap.tv_sec && t->tv_nsec <= cap.tv_nsec)))
    use = t;
  return pthread_cond_timedwait(c, m, use);
}

int pthread_once_fake(volatile int *once_control, void (*init_routine)(void)) {
  if (!once_control || !init_routine) return EINVAL;
  /* bionic states: 0 = never started, 1 = running, 2 = complete. */
  for (;;) {
    int state = __atomic_load_n(once_control, __ATOMIC_ACQUIRE);
    if (state == 2)
      return 0;
    if (state == 0) {
      int expected = 0;
      if (__atomic_compare_exchange_n(once_control, &expected, 1, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        (*init_routine)();
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
        return 0;
      }
      continue;
    }
    /* A competing caller must not observe half-initialized global state. */
    static unsigned wait_logs;
    if (__sync_fetch_and_add(&wait_logs, 1) < 8)
      debugPrintf("[sync] pthread_once contention @ %p\n", (void *)once_control);
    svcSleepThread(100000);
  }
}

// every thread that runs .so code needs its own bionic TLS (stack guard etc.),
// so wrap the entry point in a trampoline that installs one first
typedef struct { void *(*fn)(void *); void *arg; } ThreadStart;

extern void watchdog_register_thread(u32 h, uintptr_t pthread_id, void *entry, void *arg); // diagnostic (main.c)
extern void watchdog_join_event(u32 owner, uintptr_t target, int entering); // diagnostic (main.c)
void gc_register_thread(unsigned long pt, u32 h); // GC stop-the-world (below)
void gc_unregister_thread(unsigned long pt);
static void gc_crit_enter(void);
static void gc_crit_exit(void);

static void *pthread_tls_trampoline(void *p) {
  ThreadStart s = *(ThreadStart *)p;
  free(p);
  void *tls = install_bionic_tls();
  u32 h = threadGetCurHandle();
  const uintptr_t pt = (uintptr_t)pthread_self();
  watchdog_register_thread(h, pt, (void *)s.fn, s.arg);
  gc_register_thread((unsigned long)pt, h); // map pthread_t -> handle for the GC
  if (config.debug_log) {
    u64 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    debugPrintf("thread start: fn=%p [tid=%llu]\n", (void *)s.fn, (unsigned long long)tid);
  }
  void *r = s.fn(s.arg);
  gc_unregister_thread((unsigned long)pt);
  debugPrintf("thread exit: fn=%p\n", (void *)s.fn);
  armSetTlsRw(NULL);
  free(tls);
  return r;
}

int pthread_create_fake(pthread_t *thread, const void *unused, void *entry, void *arg) {
  (void)unused;
  ThreadStart *s = malloc(sizeof(*s));
  if (!s)
    return -1;
  s->fn = (void *(*)(void *))entry;
  s->arg = arg;
  debugPrintf("pthread_create: entry=%p\n", entry);
  int rc = pthread_create(thread, NULL, pthread_tls_trampoline, s);
  if (rc != 0)
    free(s);
  return rc;
}

static int pthread_join_fake(pthread_t thread, void **retval) {
  const u32 owner = threadGetCurHandle();
  const uintptr_t target = (uintptr_t)thread;
  watchdog_join_event(owner, target, 1);
  int rc = pthread_join(thread, retval);
  watchdog_join_event(owner, target, 0);
  return rc;
}

// custom pthread TLS keys: the engine creates many emulated-thread_local keys
// and aborts if a create fails; newlib's key pool is too small/flaky for that.
// We implement keys over the per-thread bionic TLS block installed in
// TPIDR_EL0 (install_bionic_tls): byte range [0x100..) is an array of key
// values, [0..0x100) stays the bionic slot area. Destructors are recorded but
// not run (our threads leak their TLS block on exit, like the reference port).
#define TLS_KEY_MAX 480
#define TLS_KEY_BASE 0x100
static volatile int g_tls_key_next = 0;
static void (*g_tls_destr[TLS_KEY_MAX])(void *);

static int pthread_key_create_nx(pthread_key_t *key, void (*destr)(void *)) {
  int k = __atomic_fetch_add(&g_tls_key_next, 1, __ATOMIC_SEQ_CST);
  if (k >= TLS_KEY_MAX) {
    debugPrintf("pthread_key_create: out of keys (%d)!\n", k);
    return 11; // EAGAIN
  }
  g_tls_destr[k] = destr;
  if (key) *key = (pthread_key_t)k;
  return 0;
}

static int pthread_key_delete_nx(pthread_key_t key) { (void)key; return 0; }

static void **tls_key_slot(pthread_key_t key) {
  uint8_t *blk = armGetTlsRw();
  if (!blk || (unsigned)key >= TLS_KEY_MAX)
    return NULL;
  return (void **)(blk + TLS_KEY_BASE) + (unsigned)key;
}

static void *pthread_getspecific_nx(pthread_key_t key) {
  void **s = tls_key_slot(key);
  return s ? *s : NULL;
}

static int pthread_setspecific_nx(pthread_key_t key, const void *val) {
  void **s = tls_key_slot(key);
  if (!s) return 22; // EINVAL
  *s = (void *)val;
  return 0;
}

// il2cpp's GC needs the thread's stack bounds; give a best-effort answer.
// TODO(stage1): return the real per-thread stack for accurate GC scanning.
static int pthread_getattr_np_fake(pthread_t t, pthread_attr_t *attr) {
  (void)t;
  if (attr) memset(attr, 0, sizeof(*attr));
  return 0;
}
static int pthread_attr_getstack_fake(const pthread_attr_t *attr, void **base, size_t *size) {
  (void)attr;
  /* Exact mapped stack bounds via svcQueryMemory(SP) so Boehm GC scans all the
   * way to the real stack top without faulting past unmapped guard pages. */
  uintptr_t sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  void *sbase;
  size_t ssz;
  MemoryInfo mi;
  u32 pi;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)sp)) && mi.size) {
    sbase = (void *)(uintptr_t)mi.addr;
    ssz   = (size_t)mi.size;
  } else {
    sbase = (void *)(sp & ~0xFFFFFull);
    ssz   = 0x100000;
  }
  if (base) *base = sbase;
  if (size) *size = ssz;
  return 0;
}

// ---------------------------------------------------------------------------
// anonymous mmap arena (page-granular; supports sub-range munmap)
//
// Switch has no mmap. Unity reserves big *aligned* pools by over-mmapping (e.g.
// 512 MB) then munmapping the unaligned head/tail to keep an aligned middle. A
// plain malloc can't free sub-ranges, so we manage a dedicated arena with a
// per-page used-bitmap: mmap = find a free run of pages, munmap = clear those
// pages. il2cpp's file-backed metadata mmap is served the same way (read in).
// ---------------------------------------------------------------------------

#define MAP_FAILED_FAKE ((void *)-1)
#define MAP_ANONYMOUS_FAKE 0x20
#define MMAP_PAGE 0x1000
// Unity reserves big pools aligned to 256 MB by over-mmapping (e.g. 512 MB) then
// munmapping the unaligned head/tail. If we hand back 256 MB-aligned blocks, it
// only trims the *tail* (contiguous, reusable) and the kept pools pack tightly,
// so we don't fragment. Big requests are aligned; small ones first-fit.
//
// THRESHOLD = 256 MB (was 64 MB). debug.log run 3 proved the arena failed by
// FRAGMENTATION, not exhaustion: FULL at only 4232/5376 MB used. Cause: 64 MB
// file-backed CRIWARE mmaps were >= the old 64 MB threshold, so each went through
// the 256 MB-ALIGNED path and consumed a whole 256 MB slot -- stranding 192 MB
// apiece -- until no aligned slot was left (while ~1.1 GB sat free in those
// stranded gaps). Only Unity's genuine 256 MB-aligned pool reservations (the
// 511 MB over-maps) actually need alignment; everything smaller must first-fit so
// it packs into the gaps. So align only requests >= 256 MB; 64 MB now first-fits.
#define MMAP_BIG_ALIGN  g_mmap_big_align
#define MMAP_BIG_THRESH g_mmap_big_align

static uint8_t *mmap_arena;   // g_mmap_big_align-aligned usable base
static size_t   mmap_usable;  // usable bytes
static size_t   mmap_pages;
static uint8_t *mmap_used;    // 1 byte/page
static unsigned long g_munmap_big_count; // DIAGNOSTIC: big frees seen (set in munmap_fake)
static Mutex    mmap_lock;
static volatile int g_gc_paused_threads; /* >0 while Boehm stop-the-world holds threads paused */

static void mmap_arena_init_locked(void) {
  if (mmap_arena) return;
  if (g_mmap_arena_base) {
    // dedicated region carved in __libnx_initheap (already g_mmap_big_align-aligned)
    mmap_arena = (uint8_t *)g_mmap_arena_base;
    mmap_usable = g_mmap_arena_size;
  } else {
    // fallback (small heap / applet): keep modest so applet launches survive
    const size_t base_sz = (size_t)256 * 1024 * 1024;
    const size_t want = base_sz + MMAP_BIG_ALIGN;
    uint8_t *raw = memalign(MMAP_PAGE, want);
    if (!raw) fatal_error("mmap arena alloc (%u MB) failed", (unsigned)(want >> 20));
    mmap_arena = (uint8_t *)(((uintptr_t)raw + (MMAP_BIG_ALIGN - 1)) & ~(MMAP_BIG_ALIGN - 1));
    mmap_usable = base_sz;
  }
  mmap_pages = mmap_usable / MMAP_PAGE;
  mmap_used = calloc(mmap_pages, 1);
  if (!mmap_used) fatal_error("mmap bitmap alloc failed");
  debugPrintf("mmap arena: %u MB usable at %p (%uMB-aligned)\n",
              (unsigned)(mmap_usable >> 20), mmap_arena, (unsigned)(MMAP_BIG_ALIGN >> 20));
}

static void *mmap_arena_alloc(size_t len) {
  void *ret = NULL;
  gc_crit_enter();
  mutexLock(&mmap_lock);
  mmap_arena_init_locked();
  size_t need = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (!need) need = 1;
  if (len >= MMAP_BIG_THRESH) {
    const size_t step = MMAP_BIG_ALIGN / MMAP_PAGE;
    for (size_t i = 0; i + need <= mmap_pages; i += step) {
      size_t run = 0;
      while (run < need && !mmap_used[i + run]) run++;
      if (run == need) {
        for (size_t k = 0; k < need; k++) mmap_used[i + k] = 1;
        ret = mmap_arena + i * MMAP_PAGE;
        break;
      }
    }
  } else {
    for (size_t i = 0; i + need <= mmap_pages; ) {
      size_t run = 0;
      while (run < need && !mmap_used[i + run]) run++;
      if (run == need) {
        for (size_t k = 0; k < need; k++) mmap_used[i + k] = 1;
        ret = mmap_arena + i * MMAP_PAGE;
        break;
      }
      i += run + 1;
    }
  }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
  return ret;
}

static void mmap_arena_free(void *addr, size_t len) {
  gc_crit_enter();
  mutexLock(&mmap_lock);
  if (mmap_arena && (uint8_t *)addr >= mmap_arena) {
    size_t off = (uint8_t *)addr - mmap_arena;
    if (off < mmap_usable) {
      size_t first = off / MMAP_PAGE;
      size_t cnt = (len + MMAP_PAGE - 1) / MMAP_PAGE;
      for (size_t k = 0; k < cnt && first + k < mmap_pages; k++)
        mmap_used[first + k] = 0;
    }
  }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
}

// ---------------------------------------------------------------------------
// Stack-region DEMAND-COMMIT (OC) arena. Unity reserves ~2 GB of PROT_NONE pools
// but writes only a fraction; the Switch has no lazy paging, so backing every
// reservation physically (the heap arena above) OOMs the gameplay scene. Instead
// serve big anon PROT_NONE reservations from a large *stack-region* address window
// (cheap -- address space only, no physical) and alias a small heap commit-pool
// into the window on mprotect(RW) via svcMapMemory (which needs no kernel
// "system resource", so it works in applet mode unlike svcMapPhysicalMemory).
// Bump-allocate the pool (Unity never decommits, observed). Tried FIRST for big
// anon PROT_NONE; anything else -- and OC-window overflow -- falls through to the
// heap arena unchanged, so if OC never arms (oc_pages==0) behaviour is identical
// to before. Ported from the working ZookeeperDX_NX port. [[xdive-nx-port]]
// MULTI-WINDOW: the stack region is fragmented into several unmapped holes (svcMapMemory
// only aliases into the stack region), none big enough alone for Unity's ~2 GB of big
// reservations. A single 640 MB window overflowed constantly to the FULL-COMMIT heap
// arena, wasting physical on pages Unity reserves-but-never-writes -> gameplay OOM. So
// we arm ONE window per hole (up to OC_MAX_WIN, ~1.7 GB total) sharing one commit-pool;
// far more reserve-heavy maps get demand-committed, and only the small remainder spills
// to the eager arena. [[xdive-nx-port]]
#define OC_MAX_WIN 8
#define OC_NOSRC   0xFFFFFFFFu
static Mutex    oc_lock;
typedef struct {
  uint8_t  *base;        // MMAP_BIG_ALIGN-aligned window base
  size_t    pages;       // window size in pages
  uint8_t  *used;        // 1/page: address space reserved by an mmap
  uint8_t  *committed;   // 1/page: physically backed via svcMapMemory
  uint8_t  *foreign;     // 1/page: a KERNEL mapping lives here (thread TLS etc.) -- fenced off forever
  uint32_t *srcpg;       // 1/page: pool page index aliased here, or OC_NOSRC
} oc_window_t;
static oc_window_t oc_win[OC_MAX_WIN];
static int       oc_nwin;         // live windows (0 => OC disabled)
static uint8_t  *oc_pool;         // shared commit-pool base (heap, page-aligned)
static size_t    oc_pool_pages;   // pool capacity in pages
static size_t    oc_pool_bump;    // next never-used pool page
static uint32_t *oc_pool_next;    // free-list links per pool page (reclaim on PROT_NONE / munmap)
static uint32_t  oc_pool_freehead = OC_NOSRC;
static size_t    oc_live_pages;   // currently committed pages
static size_t    oc_reclaimed_pages; // cumulative pages returned to free list (diagnostic)

// init the shared commit-pool (a heap buffer). Windows are added separately with
// oc_arena_add_window. returns 1 on success. NON-static (called from main.c).
int oc_arena_init(void *pool, size_t pool_bytes) {
  if (!pool || !pool_bytes) return 0;
  size_t pp = pool_bytes / MMAP_PAGE;
  uint32_t *next = (uint32_t *)malloc(pp * sizeof(*next));
  if (!next) return 0;
  mutexLock(&oc_lock);
  oc_pool = (uint8_t *)pool; oc_pool_pages = pp;
  oc_pool_bump = 0; oc_pool_next = next; oc_pool_freehead = OC_NOSRC;
  oc_live_pages = 0; oc_reclaimed_pages = 0;
  mutexUnlock(&oc_lock);
  return 1;
}

// add a reserved MMAP_BIG_ALIGN-aligned stack-region window. returns 1 on success.
// NON-static (called from main.c). Call after oc_arena_init.
int oc_arena_add_window(void *window, size_t window_bytes) {
  if (!window || !window_bytes || oc_nwin >= OC_MAX_WIN) return 0;
  size_t wp = window_bytes / MMAP_PAGE;
  uint8_t  *u = (uint8_t *)calloc(wp, 1);
  uint8_t  *c = (uint8_t *)calloc(wp, 1);
  uint8_t  *f = (uint8_t *)calloc(wp, 1);
  uint32_t *s = (uint32_t *)malloc(wp * sizeof(*s));
  if (!u || !c || !f || !s) { free(u); free(c); free(f); free(s); return 0; }
  memset(s, 0xFF, wp * sizeof(*s)); /* all OC_NOSRC */
  mutexLock(&oc_lock);
  int w = oc_nwin++;
  oc_win[w].base = (uint8_t *)window; oc_win[w].pages = wp;
  oc_win[w].used = u; oc_win[w].committed = c; oc_win[w].foreign = f;
  oc_win[w].srcpg = s;
  mutexUnlock(&oc_lock);
  return 1;
}

static int oc_contains(void *addr) {
  for (int w = 0; w < oc_nwin; w++)
    if ((uint8_t *)addr >= oc_win[w].base &&
        (uint8_t *)addr < oc_win[w].base + oc_win[w].pages * MMAP_PAGE)
      return 1;
  return 0;
}

// index of the window containing addr, or -1.
static int oc_win_of(void *addr) {
  for (int w = 0; w < oc_nwin; w++)
    if ((uint8_t *)addr >= oc_win[w].base &&
        (uint8_t *)addr < oc_win[w].base + oc_win[w].pages * MMAP_PAGE)
      return w;
  return -1;
}

// Fence off every page of window w in [first, first+cnt) that the KERNEL has since
// mapped (thread TLS pages, MemType 12, land in the stack region and ignore libnx
// virtmem reservations).  A fenced page is never handed out, never committed, and
// never freed back.  Returns the number of pages newly fenced.  Caller holds oc_lock.
static size_t oc_fence_foreign(int w, size_t first, size_t cnt) {
  uint8_t *base = oc_win[w].base;
  size_t pages = oc_win[w].pages, fenced = 0;
  if (first >= pages) return 0;
  if (first + cnt > pages) cnt = pages - first;
  u64 a = (u64)(uintptr_t)(base + first * MMAP_PAGE);
  const u64 lim = (u64)(uintptr_t)(base + (first + cnt) * MMAP_PAGE);
  while (a < lim) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
    u64 re = mi.addr + mi.size; if (re <= a) break;
    if (mi.type != MemType_Unmapped) {
      u64 fs = mi.addr < (u64)(uintptr_t)base ? (u64)(uintptr_t)base : mi.addr;
      u64 fe = re > lim ? lim : re;
      size_t p0 = (size_t)((fs - (u64)(uintptr_t)base) / MMAP_PAGE);
      size_t p1 = (size_t)((fe - (u64)(uintptr_t)base + MMAP_PAGE - 1) / MMAP_PAGE);
      size_t newly = 0;
      for (size_t pp = p0; pp < p1 && pp < pages; pp++) {
        if (!oc_win[w].foreign[pp]) {
          oc_win[w].foreign[pp] = 1; oc_win[w].used[pp] = 1; fenced++; newly++;
        }
      }
      static unsigned logs;
      if (newly && logs < 24 && !__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE)) {
        logs++;
        debugPrintf("[oc] FENCED kernel mapping in window: %p..%p type=%u perm=%u (never committed, never handed out)\n",
                    (void *)mi.addr, (void *)re, (unsigned)mi.type, (unsigned)mi.perm);
      }
    }
    a = re;
  }
  return fenced;
}

// reserve address space in any OC window (caller holds oc_lock). Mirrors the heap
// arena's aligned tail-overflow so Unity's over-map nets one aligned slot. pass 1
// (full over-map fits) across ALL windows first, then pass 2 (tail slot) across all.
static void *oc_alloc_locked(size_t len, size_t *got) {
  *got = 0;
  if (!oc_nwin) return NULL;
  size_t need = (len + MMAP_PAGE - 1) / MMAP_PAGE; if (!need) need = 1;
  const size_t step = MMAP_BIG_ALIGN / MMAP_PAGE;
  size_t kept = need > step ? need - step : need;
  for (int w = 0; w < oc_nwin; w++) {                       // pass 1: full over-map fits
    uint8_t *used = oc_win[w].used; size_t pages = oc_win[w].pages;
    for (size_t i = 0; i + need <= pages; i += step) {
      size_t run = 0; while (run < need && !used[i + run]) run++;
      if (run == need) {
        if (oc_fence_foreign(w, i, need)) continue;   // kernel got here first -- pick elsewhere
        for (size_t k = 0; k < need; k++) used[i + k] = 1;
        *got = need * MMAP_PAGE; return oc_win[w].base + i * MMAP_PAGE;
      }
    }
  }
  for (int w = 0; w < oc_nwin; w++) {                       // pass 2: tail slot
    uint8_t *used = oc_win[w].used; size_t pages = oc_win[w].pages;
    for (size_t i = 0; i < pages; i += step) {
      if (i + need <= pages) continue;
      size_t avail = pages - i; if (avail < kept) continue;
      size_t run = 0; while (run < avail && !used[i + run]) run++;
      if (run == avail) {
        if (oc_fence_foreign(w, i, avail)) continue;  // kernel got here first -- pick elsewhere
        for (size_t k = 0; k < avail; k++) used[i + k] = 1;
        *got = avail * MMAP_PAGE; return oc_win[w].base + i * MMAP_PAGE;
      }
    }
  }
  return NULL;
}

// commit [addr,len): alias contiguous shared-pool runs into the reserved OC range via
// svcMapMemory (which remaps the pool source away -- we only access via the OC address).
// already-committed pages skipped. caller holds oc_lock.
//
// ROBUSTNESS (HW crash, 05:16 build): a single 16 MB svcMapMemory returned 0xd401
// (InvalidCurrentMemory) and the old code just `return`ed -- leaving the range RESERVED but
// UNBACKED, so Unity's next memset over it data-aborted (`str q0,[x26,#-0x20]!` @ 0x41ffffe0).
// Never leave a hole silently: cap each syscall to OC_COMMIT_MAX_RUN, halve-and-retry on
// failure, and if a single page still refuses, log what the kernel thinks is there
// (svcQueryMemory) and skip just that page so the rest of the range still gets backed.
#define OC_COMMIT_MAX_RUN 512   /* pages per svcMapMemory call (2 MB) */
static void oc_commit_locked(void *addr, size_t len) {
  int w = oc_win_of(addr); if (w < 0) return;
  uint8_t *base = oc_win[w].base, *committed = oc_win[w].committed;
  uint32_t *srcpg = oc_win[w].srcpg;
  size_t pages = oc_win[w].pages;
  size_t first = ((uint8_t *)addr - base) / MMAP_PAGE;
  size_t cnt   = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (first >= pages) return;
  if (first + cnt > pages) cnt = pages - first;
  uint8_t *foreignp = oc_win[w].foreign;
  size_t i = 0;
  while (i < cnt) {
    if (committed[first + i] || foreignp[first + i]) { i++; continue; }
    size_t run = 0;
    while (i + run < cnt && !committed[first + i + run] && !foreignp[first + i + run]) run++;
    if (run > OC_COMMIT_MAX_RUN) run = OC_COMMIT_MAX_RUN;

    size_t chunk = 0, src0 = 0;
    int from_bump = (oc_pool_bump < oc_pool_pages);
    if (from_bump) {
      chunk = run;
      if (oc_pool_bump + chunk > oc_pool_pages) chunk = oc_pool_pages - oc_pool_bump;
      src0 = oc_pool_bump;
    } else if (oc_pool_freehead != OC_NOSRC) {
      chunk = 1;
      src0 = oc_pool_freehead;
      while (chunk < run && src0 + chunk < oc_pool_pages &&
             oc_pool_next[src0 + chunk - 1] == src0 + chunk)
        chunk++;
    } else {
      if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
        debugPrintf("[oc] commit-pool EXHAUSTED: need %u pages (live %u/%u MB, reclaimed %u MB)\n",
                    (unsigned)run,
                    (unsigned)((oc_live_pages * MMAP_PAGE) >> 20),
                    (unsigned)((oc_pool_pages * MMAP_PAGE) >> 20),
                    (unsigned)((oc_reclaimed_pages * MMAP_PAGE) >> 20));
      return;
    }

    void *dst = base + (first + i) * MMAP_PAGE;
    void *src = oc_pool + src0 * MMAP_PAGE;
    Result rc = svcMapMemory(dst, src, (u64)chunk * MMAP_PAGE);
    while (R_FAILED(rc) && chunk > 1) {          // shrink and retry (kernel dislikes big runs here)
      chunk >>= 1;
      rc = svcMapMemory(dst, src, (u64)chunk * MMAP_PAGE);
    }
    if (R_FAILED(rc)) {                        // one page still refused -- diagnose + skip it
      if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE)) {
        MemoryInfo mi; u32 pi;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)dst)))
          debugPrintf("[oc] svcMapMemory FAIL dst=%p rc=0x%x -- kernel says addr=%p size=0x%llx type=%u perm=%u"
                      " -- page FENCED (a write-through would corrupt a live kernel object)\n",
                      dst, (unsigned)rc,
                      (void *)mi.addr, (unsigned long long)mi.size, (unsigned)mi.type, (unsigned)mi.perm);
        else
          debugPrintf("[oc] svcMapMemory FAIL dst=%p rc=0x%x (svcQueryMemory also failed) -- page FENCED\n",
                      dst, (unsigned)rc);
      }
      foreignp[first + i] = 1;                 // never retried, never handed out again
      i++; continue;                           // keep backing the remainder of the range (pool page NOT lost)
    }
    if (from_bump) oc_pool_bump += chunk;
    else           oc_pool_freehead = oc_pool_next[src0 + chunk - 1];

    memset(dst, 0, chunk * MMAP_PAGE);   // freshly committed anon must read as zero
    for (size_t k = 0; k < chunk; k++) {
      committed[first + i + k] = 1;
      srcpg[first + i + k] = (uint32_t)(src0 + k);
    }
    size_t prev_live = oc_live_pages;
    oc_live_pages += chunk;
    if (((oc_live_pages * MMAP_PAGE) >> 24) != ((prev_live * MMAP_PAGE) >> 24) &&
        !__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
      debugPrintf("[oc] committed %u MB (pool %u/%u MB, reclaimed %u MB)\n",
                  (unsigned)((oc_live_pages * MMAP_PAGE) >> 20),
                  (unsigned)((oc_pool_bump * MMAP_PAGE) >> 20),
                  (unsigned)((oc_pool_pages * MMAP_PAGE) >> 20),
                  (unsigned)((oc_reclaimed_pages * MMAP_PAGE) >> 20));
    i += chunk;
  }
}

// Decommit fully-covered committed pages of [addr,len): un-alias via svcUnmapMemory
// and return the physical pool pages to oc_pool_freehead for reuse. Contents are
// discarded (re-committing via mprotect(RW) yields zeroed pages). Holds oc_lock.
static void oc_decommit_locked(void *addr, size_t len) {
  int w = oc_win_of(addr); if (w < 0) return;
  uint8_t *base = oc_win[w].base, *committed = oc_win[w].committed;
  uint8_t *foreignp = oc_win[w].foreign;
  uint32_t *srcpg = oc_win[w].srcpg;
  size_t pages = oc_win[w].pages;
  size_t off   = (size_t)((uint8_t *)addr - base);
  size_t first = (off + MMAP_PAGE - 1) / MMAP_PAGE; /* keep partial head page */
  size_t lastx = (off + len) / MMAP_PAGE;           /* keep partial tail page */
  if (lastx > pages) lastx = pages;
  size_t i = first;
  while (i < lastx) {
    if (!committed[i] || foreignp[i] || srcpg[i] == OC_NOSRC) { i++; continue; }
    size_t run = 1;
    while (i + run < lastx && committed[i + run] && !foreignp[i + run] &&
           srcpg[i + run] == srcpg[i] + run)
      run++;
    void *dst = base + i * MMAP_PAGE;
    void *src = oc_pool + (size_t)srcpg[i] * MMAP_PAGE;
    if (R_SUCCEEDED(svcUnmapMemory(dst, src, (u64)run * MMAP_PAGE))) {
      for (size_t k = run; k-- > 0; ) {
        uint32_t s = srcpg[i + k];
        oc_pool_next[s] = oc_pool_freehead;
        oc_pool_freehead = s;
        committed[i + k] = 0;
        srcpg[i + k] = OC_NOSRC;
      }
      oc_live_pages -= run;
      oc_reclaimed_pages += run;
    }
    i += run;
  }
}

// munmap of an OC range: decommit committed pages (returning physical pool pages
// to the free list), then release non-foreign virtual slots back to the window.
static void oc_free_locked(void *addr, size_t len) {
  int w = oc_win_of(addr); if (w < 0) return;
  uint8_t *base = oc_win[w].base, *used = oc_win[w].used, *committed = oc_win[w].committed;
  size_t pages = oc_win[w].pages;
  size_t first = ((uint8_t *)addr - base) / MMAP_PAGE;
  size_t cnt   = (len + MMAP_PAGE - 1) / MMAP_PAGE;
  if (first >= pages) return;
  if (first + cnt > pages) cnt = pages - first;
  oc_decommit_locked(base + first * MMAP_PAGE, cnt * MMAP_PAGE);
  uint8_t *foreignp = oc_win[w].foreign;
  for (size_t i = 0; i < cnt; i++)
    if (!committed[first + i] && !foreignp[first + i]) used[first + i] = 0;
}

void oc_get_stats(size_t *live_mb, size_t *pool_mb, size_t *reclaimed_mb,
                  size_t *mmap_used_mb, size_t *mmap_total_mb) {
  gc_crit_enter();
  mutexLock(&oc_lock);
  if (live_mb)      *live_mb      = (oc_live_pages * MMAP_PAGE) >> 20;
  if (pool_mb)      *pool_mb      = (oc_pool_pages * MMAP_PAGE) >> 20;
  if (reclaimed_mb) *reclaimed_mb = (oc_reclaimed_pages * MMAP_PAGE) >> 20;
  mutexUnlock(&oc_lock);
  mutexLock(&mmap_lock);
  if (mmap_used_mb || mmap_total_mb) {
    size_t u = 0;
    if (mmap_used) for (size_t i = 0; i < mmap_pages; i++) u += mmap_used[i];
    if (mmap_used_mb)  *mmap_used_mb  = (u * MMAP_PAGE) >> 20;
    if (mmap_total_mb) *mmap_total_mb = mmap_usable >> 20;
  }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
}

// Periodic tripwire (watchdog thread, ~2 s): fence any kernel mapping that has
// appeared inside a window since the last sweep, and SHOUT if one sits inside a
// LIVE reservation that is not yet committed -- that is the one unfixable case
// (Unity already owns the range; its writes would silently corrupt the kernel
// object).  With the boot-time TLS pre-seed this should never fire; if it does,
// the log says so with the address and type.
void oc_sweep_foreign(void) {
  gc_crit_enter();
  mutexLock(&oc_lock);
  for (int w = 0; w < oc_nwin; w++) {
    uint8_t *base = oc_win[w].base;
    size_t pages = oc_win[w].pages;
    u64 a = (u64)(uintptr_t)base;
    const u64 lim = (u64)(uintptr_t)(base + pages * MMAP_PAGE);
    while (a < lim) {
      MemoryInfo mi; u32 pi;
      if (R_FAILED(svcQueryMemory(&mi, &pi, a))) break;
      u64 re = mi.addr + mi.size; if (re <= a) break;
      if (mi.type != MemType_Unmapped) {
        u64 fs = mi.addr < (u64)(uintptr_t)base ? (u64)(uintptr_t)base : mi.addr;
        u64 fe = re > lim ? lim : re;
        size_t p0 = (size_t)((fs - (u64)(uintptr_t)base) / MMAP_PAGE);
        size_t p1 = (size_t)((fe - (u64)(uintptr_t)base + MMAP_PAGE - 1) / MMAP_PAGE);
        for (size_t pp = p0; pp < p1 && pp < pages; pp++) {
          if (oc_win[w].foreign[pp] || oc_win[w].committed[pp]) continue;
          const int live = oc_win[w].used[pp];
          oc_win[w].foreign[pp] = 1; oc_win[w].used[pp] = 1;
          static unsigned logs;
          if (logs < 16 && !__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE)) {
            logs++;
            debugPrintf(live
              ? "[oc] SWEEP: kernel mapping INSIDE LIVE RESERVATION @ %p (type=%u) -- writes there WOULD corrupt it!\n"
              : "[oc] SWEEP: fenced kernel mapping @ %p (type=%u)\n",
              (void *)(base + pp * MMAP_PAGE), (unsigned)mi.type);
          }
        }
      }
      a = re;
    }
  }
  mutexUnlock(&oc_lock);
  gc_crit_exit();
}

// ---------------------------------------------------------------------------
// Eager mmap.  Unity reserves big pools with mmap(PROT_NONE) and commits
// sub-regions later via mprotect(RW). On Android the PROT_NONE reservation is
// free (Linux overcommit); the Switch has none, and the only on-demand backing
// primitive (svcMapMemory) is confined to the ~1 GB Stack region -- far too
// small for the engine's multi-GB of reservations (a demand-commit variant over
// svcMapMemory was tried and capped at ~2-3 pools). So we back reservations
// eagerly from a large heap-region arena sized to RAM (see __libnx_initheap):
// the arena holds the engine's reservations + GC heap + the immediate maps, and
// mprotect is a no-op (arena RAM is always mapped RW). Needs ~RAM proportional
// to what the engine reserves, hence the 8 GB unit headroom.
// ---------------------------------------------------------------------------

static void mmap_log_regions(void) {
  struct { const char *name; int a; int s; } r[] = {
    { "alias", InfoType_AliasRegionAddress, InfoType_AliasRegionSize },
    { "heap",  InfoType_HeapRegionAddress,  InfoType_HeapRegionSize  },
    { "stack", InfoType_StackRegionAddress, InfoType_StackRegionSize },
  };
  for (unsigned i = 0; i < 3; i++) {
    u64 a = 0, s = 0;
    svcGetInfo(&a, r[i].a, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&s, r[i].s, CUR_PROCESS_HANDLE, 0);
    debugPrintf("region %-5s: base=0x%lx size=%u MB\n", r[i].name,
                (unsigned long)a, (unsigned)(s >> 20));
  }
}

// Arena-full fallback (ported from vln_nx): when the fixed arena is exhausted, serve the
// map from the newlib heap (memalign) instead of returning MAP_FAILED, which the engine
// NULL-derefs. Crucially, il2cpp's exception stack-trace symbolizer re-mmaps libil2cpp.so
// + libunity.so READ-ONLY on every thrown managed exception and never unmaps them -- so
// during a burst of exceptions the arena fills and the next map aborts the process. Big
// read-only FILE maps are therefore DEDUPED: one shared pinned buffer per (length,offset)
// so the repeated ~66MB/~25MB lib maps collapse to a single copy each.
#define MMAP_FB_MAX 512
static struct { void *ptr; size_t len; size_t req_len; } g_fb[MMAP_FB_MAX];
static int g_fb_n;
#define MMAP_MAPC_N 8
static struct { size_t len; long off; void *ptr; } g_mapc[MMAP_MAPC_N];
static int g_mapc_n;
#define MMAP_DEDUP_MIN ((size_t)16 * 1024 * 1024)

static void *mmap_fallback(size_t length, int prot, int anon, int fd, long offset) {
  int ro_file = (!anon && fd >= 0);
  if (ro_file && length >= MMAP_DEDUP_MIN) {
    gc_crit_enter();
    mutexLock(&mmap_lock);
    for (int i = 0; i < g_mapc_n; i++) {
      if (g_mapc[i].len == length && g_mapc[i].off == offset) {
        void *hit = g_mapc[i].ptr;
        mutexUnlock(&mmap_lock);
        gc_crit_exit();
        return hit;
      }
    }
    mutexUnlock(&mmap_lock);
    gc_crit_exit();
  }
  size_t req_len = length;
  /* Unity alignment over-maps (e.g. 255 MB for a 128 MB-aligned pool) get an
   * already-aligned pointer from memalign(MMAP_BIG_ALIGN, ...) and immediately
   * munmap the tail. Cap the physical backing to MMAP_BIG_ALIGN to avoid
   * pinning 127 MB of wasted RAM per OC-overflowed pool on 4 GB Switches. */
  if (anon && prot == 0 && length > MMAP_BIG_ALIGN && length < 2 * MMAP_BIG_ALIGN)
    length = MMAP_BIG_ALIGN;
  size_t align = (length >= MMAP_BIG_THRESH && anon) ? MMAP_BIG_ALIGN : MMAP_PAGE;
  void *q = memalign(align, length);
  if (!q) {
    if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
      debugPrintf("mmap fallback: memalign(%u MB) FAILED (out of RAM)\n", (unsigned)(length >> 20));
    return MAP_FAILED_FAKE;
  }
  if (anon) memset(q, 0, length);
  else if (fd >= 0) {
    off_t cur = lseek_fake(fd, 0, SEEK_CUR);
    if (lseek_fake(fd, (off_t)offset, SEEK_SET) >= 0) {
      size_t done = 0; ssize_t n;
      while (done < length && (n = read_fake(fd, (char *)q + done, length - done)) > 0) done += n;
      if (done < length) memset((char *)q + done, 0, length - done);
    }
    if (cur >= 0) lseek_fake(fd, cur, SEEK_SET);
  }
  gc_crit_enter();
  mutexLock(&mmap_lock);
  if (ro_file && length >= MMAP_DEDUP_MIN) {
    for (int i = 0; i < g_mapc_n; i++) {
      if (g_mapc[i].len == length && g_mapc[i].off == offset) {
        void *hit = g_mapc[i].ptr;
        mutexUnlock(&mmap_lock);
        gc_crit_exit();
        free(q);
        return hit;
      }
    }
    if (g_mapc_n < MMAP_MAPC_N) {
      g_mapc[g_mapc_n].len = length; g_mapc[g_mapc_n].off = offset; g_mapc[g_mapc_n].ptr = q; g_mapc_n++;
      mutexUnlock(&mmap_lock);
      gc_crit_exit();
      if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
        debugPrintf("mmap fallback: pinned+deduped %u MB ro-file map @ %p\n", (unsigned)(length >> 20), q);
      return q;
    }
  }
  if (g_fb_n < MMAP_FB_MAX) { g_fb[g_fb_n].ptr = q; g_fb[g_fb_n].len = length; g_fb[g_fb_n].req_len = req_len; g_fb_n++; }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
  if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
    debugPrintf("mmap fallback: %u MB (req %u MB) -> newlib %p (anon=%d fd=%d)\n",
                (unsigned)(length >> 20), (unsigned)(req_len >> 20), q, anon, fd);
  return q;
}
static int mmap_fallback_free(void *addr, size_t len) {
  uintptr_t a = (uintptr_t)addr;
  gc_crit_enter();
  mutexLock(&mmap_lock);
  for (int i = 0; i < g_fb_n; i++) {
    uintptr_t b = (uintptr_t)g_fb[i].ptr;
    if (a == b && len >= g_fb[i].len) {
      g_fb[i] = g_fb[--g_fb_n];
      mutexUnlock(&mmap_lock);
      gc_crit_exit();
      free(addr);
      return 1;
    }
    if (a >= b && a < b + g_fb[i].req_len) {
      /* Partial/tail munmap (e.g. Unity trimming alignment over-map tail): absorb cleanly. */
      mutexUnlock(&mmap_lock);
      gc_crit_exit();
      return 1;
    }
  }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
  return 0;
}

#define MAP_FIXED_FAKE 0x10

// Boehm GC's GC_unmap / GC_remap calls mmap(addr, len, PROT_NONE|RW,
// MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS, -1, 0) and aborts if res != addr.
static int mmap_remap_fixed_existing(void *addr, size_t length, int prot, int flags) {
  if (!(flags & MAP_FIXED_FAKE) || !(flags & MAP_ANONYMOUS_FAKE) || !addr)
    return 0;
  uintptr_t a = (uintptr_t)addr;
  if ((a & (MMAP_PAGE - 1)) || length > UINTPTR_MAX - a) return 0;
  size_t pages = (length + MMAP_PAGE - 1) / MMAP_PAGE;
  if (!pages) pages = 1;

  if (oc_contains(addr)) {
    gc_crit_enter();
    mutexLock(&oc_lock);
    if (prot == 0) oc_decommit_locked(addr, length);
    else           oc_commit_locked(addr, length);
    mutexUnlock(&oc_lock);
    gc_crit_exit();
    return 1;
  }

  if (mmap_arena && (uint8_t *)addr >= mmap_arena) {
    size_t off = (size_t)((uint8_t *)addr - mmap_arena);
    size_t first = off / MMAP_PAGE;
    if (off < mmap_usable && first + pages <= mmap_pages) {
      if (prot != 0) memset(addr, 0, pages * MMAP_PAGE);
      return 1;
    }
  }

  int fallback = 0;
  gc_crit_enter();
  mutexLock(&mmap_lock);
  for (int i = 0; i < g_fb_n; i++) {
    uintptr_t b = (uintptr_t)g_fb[i].ptr;
    if (a >= b && a + pages * MMAP_PAGE <= b + g_fb[i].len) {
      fallback = 1;
      break;
    }
  }
  mutexUnlock(&mmap_lock);
  gc_crit_exit();
  if (fallback) {
    if (prot != 0) memset(addr, 0, pages * MMAP_PAGE);
    return 1;
  }

  // Fallback for any other valid writable mapping (e.g. direct malloc/memalign)
  MemoryInfo mi; u32 pi;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)a)) &&
      mi.type != MemType_Unmapped &&
      (u64)a >= mi.addr && (u64)a + (u64)pages * MMAP_PAGE <= mi.addr + mi.size) {
    if (prot != 0 && (mi.perm & Perm_W)) memset(addr, 0, pages * MMAP_PAGE);
    return 1;
  }
  return 0;
}

static void *mmap64_fake(void *addr, size_t length, int prot, int flags, int fd, int64_t offset) {
  static volatile int logged_regions = 0;
  if (!__atomic_exchange_n(&logged_regions, 1, __ATOMIC_ACQ_REL)) mmap_log_regions();
  const int anon = !!(flags & MAP_ANONYMOUS_FAKE);
  if (mmap_remap_fixed_existing(addr, length, prot, flags)) return addr;
  if ((flags & MAP_FIXED_FAKE) && anon) {
    errno = ENOMEM;
    return MAP_FAILED_FAKE;
  }
  // Big anon PROT_NONE reservation -> stack-region OC arena: cheap address space
  // now, physical aliased in on the later mprotect(RW). On a full OC window we fall
  // through to the heap-backed arena below (no behaviour change there).
  if (oc_nwin && length >= MMAP_BIG_THRESH && anon && prot == 0) {
    size_t ocres = 0;
    gc_crit_enter();
    mutexLock(&oc_lock);
    void *op = oc_alloc_locked(length, &ocres);
    mutexUnlock(&oc_lock);
    gc_crit_exit();
    if (op) {
      if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
        debugPrintf("mmap(%u MB, prot=0x0, anon=1) -> %p  [OC reserve %u MB]\n",
                    (unsigned)(length >> 20), op, (unsigned)(ocres >> 20));
      return op;   // reserved-only; committed lazily via mprotect_fake
    }
    if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
      debugPrintf("mmap: OC window full for %u MB -> heap-backed arena\n", (unsigned)(length >> 20));
  }
  void *p = mmap_arena_alloc(length);
  if (length >= MMAP_BIG_THRESH && !__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
    debugPrintf("mmap(%u MB, prot=0x%x, anon=%d) -> %p\n",
                (unsigned)(length >> 20), prot, anon, p);
  if (!p) {
    // DIAGNOSTIC: report how full the arena actually is when a request fails, so we
    // can tell exhaustion (used ~= total) from fragmentation (used << total but no
    // contiguous run). Capped so it doesn't spam the per-frame reload loop.
    static int full_logs;
    if (full_logs < 8 && !__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE)) {
      full_logs++;
      size_t used = 0;
      for (size_t i = 0; i < mmap_pages; i++) used += mmap_used[i];
      debugPrintf("mmap(%u MB): arena FULL (used %u / %u MB, %u big-frees seen) -> newlib fallback\n",
                  (unsigned)(length >> 20), (unsigned)((used * MMAP_PAGE) >> 20),
                  (unsigned)(mmap_usable >> 20), (unsigned)g_munmap_big_count);
    }
    return mmap_fallback(length, prot, anon, fd, (long)offset);
  }
  if (!anon && fd >= 0) {
    off_t cur = lseek_fake(fd, 0, SEEK_CUR);
    lseek_fake(fd, (off_t)offset, SEEK_SET);
    size_t done = 0;
    while (done < length) {
      ssize_t n = read_fake(fd, (char *)p + done, length - done);
      if (n <= 0) break;
      done += n;
    }
    lseek_fake(fd, cur, SEEK_SET);
  } else {
    memset(p, 0, length);   // anon memory must read back as zero
  }
  return p;
}

// DIAGNOSTIC: is the engine actually freeing its big pools (trim/unload), or are
// they leaking? munmap was previously unlogged, so "0 munmaps" in a trace was
// inconclusive. Count + log big frees; the count is also printed on "arena FULL".
static int munmap_fake(void *addr, size_t length) {
  if (mmap_fallback_free(addr, length)) return 0;   // newlib-fallback allocation (pinned dedup maps: no-op)
  if (oc_contains(addr)) {                   // stack-region OC reservation
    gc_crit_enter();
    mutexLock(&oc_lock);
    oc_free_locked(addr, length);
    mutexUnlock(&oc_lock);
    gc_crit_exit();
    return 0;
  }
  if (length >= MMAP_BIG_THRESH) {
    g_munmap_big_count++;
    if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE))
      debugPrintf("munmap(%u MB) @ %p (big-free #%lu)\n",
                  (unsigned)(length >> 20), addr, g_munmap_big_count);
  }
  mmap_arena_free(addr, length);
  return 0;
}

// OC ranges commit on mprotect(RW) and decommit on mprotect(PROT_NONE): un-aliasing
// released Unity heap blocks returns their physical pages to oc_pool_freehead so
// long play sessions don't exhaust the 1024 MB commit pool.
static int mprotect_fake(void *addr, size_t len, int prot) {
  if (oc_contains(addr)) {
    gc_crit_enter();
    mutexLock(&oc_lock);
    if (prot != 0) oc_commit_locked(addr, len);
    else           oc_decommit_locked(addr, len);
    mutexUnlock(&oc_lock);
    gc_crit_exit();
    return 0;
  }
  (void)addr; (void)len; (void)prot;
  return 0;
}
static int madvise_fake(void *addr, size_t len, int advice) { (void)addr; (void)len; (void)advice; return 0; }
static int getpagesize_fake(void) { return 0x1000; }

// ---------------------------------------------------------------------------
// misc bionic / syscalls
// ---------------------------------------------------------------------------

static int getpid_fake(void) { return 1; }
static int gettid_fake2(void) { return (int)(uintptr_t)pthread_self(); }
static int sched_yield_fake(void) { svcSleepThread(0); return 0; }
static int prctl_fake(int option, ...) { (void)option; return 0; }
static int sched_setaffinity_fake(int pid, size_t cpusetsize, const void *mask) { (void)pid; (void)cpusetsize; (void)mask; return 0; }
// Report a SANE 3-CPU affinity mask (matches sysconf(_SC_NPROCESSORS)=3, the Switch's
// game-available cores). The old all-0xFF mask reported hundreds of CPUs -> CPU_COUNT()
// on it made Unity's job system size JobWorkerCount = (cpus-1) at ~212 worker threads,
// which piled up and starved the gameplay-scene loader into a deadlock. [[xdive-nx-port]]
static int sched_getaffinity_fake(int pid, size_t cpusetsize, void *mask) {
  (void)pid;
  if (mask && cpusetsize) { memset(mask, 0, cpusetsize); ((unsigned char *)mask)[0] = 0x07; } // CPUs 0-2
  return 0;
}
static int __system_property_find_fake(const char *name) { (void)name; return 0; }
static int __system_property_read_fake(const void *pi, char *name, char *value) { (void)pi; if (name) name[0] = 0; if (value) value[0] = 0; return 0; }
static void __FD_SET_chk_fake(int fd, void *set, size_t setsize) { (void)setsize; if (set) FD_SET(fd, (fd_set *)set); }
static int __FD_ISSET_chk_fake(int fd, void *set, size_t setsize) { (void)setsize; return (set && FD_ISSET(fd, (fd_set *)set)) ? 1 : 0; }

static void sincosf_fake2(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }
static void sincos_fake2(double x, double *s, double *c) { *s = sin(x); *c = cos(x); }

ssize_t __read_chk(int fd, void *buf, size_t count, size_t buf_size) { (void)buf_size; return read_fake(fd, buf, count); }
ssize_t __write_chk(int fd, const void *buf, size_t count, size_t buf_size) { (void)buf_size; return write(fd, buf, count); }

// io stubs for things Switch/newlib can't do; revisited per-subsystem
static int pipe_fake(int fds[2]) { (void)fds; errno = ENOSYS; return -1; }
static int socketpair_fake(int d, int t, int p, int sv[2]) { (void)d; (void)t; (void)p; (void)sv; errno = ENOSYS; return -1; }
static int readlink_fake(const char *p, char *b, size_t s) { (void)p; (void)b; (void)s; errno = EINVAL; return -1; }
static int access_fake(const char *path, int mode) {
  (void)mode;
  struct stat st;
  return stat(redirect_assets(path), &st) == 0 ? 0 : -1;
}

// --- EGL/GL bring-up logging (stage 2 diag) --------------------------------
static EGLDisplay eglGetDisplay_log(EGLNativeDisplayType d) {
  EGLDisplay r = eglGetDisplay(d);
  debugPrintf("eglGetDisplay -> %p\n", r);
  return r;
}
static EGLBoolean eglInitialize_log(EGLDisplay d, EGLint *maj, EGLint *min) {
  EGLBoolean r = eglInitialize(d, maj, min);
  debugPrintf("eglInitialize -> %d (%d.%d) err=0x%x\n", r, maj ? *maj : -1, min ? *min : -1, eglGetError());
  return r;
}
static EGLBoolean eglChooseConfig_log(EGLDisplay d, const EGLint *a, EGLConfig *c, EGLint n, EGLint *num) {
  EGLBoolean r = eglChooseConfig(d, a, c, n, num);
  debugPrintf("eglChooseConfig -> %d num=%d err=0x%x\n", r, num ? *num : -1, eglGetError());
  return r;
}
static EGLContext eglCreateContext_log(EGLDisplay d, EGLConfig c, EGLContext s, const EGLint *a) {
  EGLContext r = eglCreateContext(d, c, s, a);
  u64 tid = 0; svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  EGLint av[8] = { EGL_NONE, 0, EGL_NONE, 0, EGL_NONE, 0, EGL_NONE, 0 };
  int n = 0;
  if (a) {
    while (n < 6 && a[n] != EGL_NONE) { av[n] = a[n]; av[n + 1] = a[n + 1]; n += 2; }
    if (n < 8) av[n] = EGL_NONE;
  }
  debugPrintf("eglCreateContext(dpy=%p cfg=%p share=%p attrs=%x,%x,%x,%x,%x,%x) -> %p err=0x%x [tid=%llu]\n",
              d, c, s, av[0], av[1], av[2], av[3], av[4], av[5], r, eglGetError(),
              (unsigned long long)tid);
  return r;
}
static volatile unsigned g_egl_surface_serial;
static EGLBoolean eglDestroyContext_log(EGLDisplay d, EGLContext c) {
  u64 tid = 0; svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  EGLBoolean r = eglDestroyContext(d, c);
  debugPrintf("eglDestroyContext(ctx=%p) -> %d err=0x%x [tid=%llu]\n",
              c, r, eglGetError(), (unsigned long long)tid);
  return r;
}
static EGLSurface eglCreateWindowSurface_log(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint *a) {
  EGLSurface r = eglCreateWindowSurface(d, c, w, a);
  if (r != EGL_NO_SURFACE)
    __atomic_add_fetch(&g_egl_surface_serial, 1, __ATOMIC_RELEASE);
  debugPrintf("eglCreateWindowSurface(win=%p) -> %p err=0x%x\n", (void *)w, r, eglGetError());
  return r;
}
static EGLBoolean eglDestroySurface_log(EGLDisplay d, EGLSurface s) {
  u64 tid = 0; svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  EGLBoolean r = eglDestroySurface(d, s);
  debugPrintf("eglDestroySurface(surf=%p) -> %d err=0x%x [tid=%llu]\n",
              s, r, eglGetError(), (unsigned long long)tid);
  return r;
}
static EGLBoolean eglMakeCurrent_log(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c) {
  EGLBoolean r = eglMakeCurrent(d, dr, rd, c);
  u64 mc_tid = 0; svcGetThreadId(&mc_tid, CUR_THREAD_HANDLE);
  debugPrintf("eglMakeCurrent(ctx=%p draw=%p) -> %d err=0x%x [tid=%llu]\n", c, dr, r, eglGetError(), (unsigned long long)mc_tid);
  return r;
}
// Did disabling Swappy skip the present? Log swaps (throttled): first few, then
// once a second, so the log shows whether the engine actually flips the surface.
// THE BLACK-SCREEN FIX (mirrors the working vln_nx port's egl_QuerySurface_log). switch-mesa reports 0x0
// for EGL_WIDTH/EGL_HEIGHT when Unity queries the window surface; the GLES device trusts that and sizes its
// default framebuffer + viewport at 0x0, so every draw executes into a zero-area region and the presented
// backbuffer stays at its black clear. Hand back the real screen size whenever mesa reports <=0. This was
// the ONLY functional EGL difference from the rendering reference port. [[xdive-nx-port]]
static EGLBoolean eglQuerySurface_fix(EGLDisplay d, EGLSurface s, EGLint attr, EGLint *val) {
  EGLBoolean r = eglQuerySurface(d, s, attr, val);
  if (val) {
    if (attr == 0x3057 /*EGL_WIDTH*/  && *val <= 0) { *val = screen_width;  r = EGL_TRUE; }
    if (attr == 0x3056 /*EGL_HEIGHT*/ && *val <= 0) { *val = screen_height; r = EGL_TRUE; }
  }
  return r;
}
// Render diagnostics around Unity's dynamic-buffer upload path.
//
// Native write maps have now preceded three independent corrupt-Mesa failures:
//   - st_bufferobj_unmap -> u_transfer_unmap_vtbl (corrupt transfer pointer)
//   - nvc0_draw_vbo / cso state lookup (corrupt driver state)
//   - _mesa_use_program (fragment Program pointer became the small value 0x3e23)
// The last one occurs after a valid frame 6956 and libnx only appears to freeze
// because its exception handler parks the render thread after the data abort.
//
// Keep invalidated, write-only Unity maps out of Mesa-owned memory.  Two CPU
// staging experiments (explicit ranges only, then the complete invalidated
// range) both stayed crash-free but produced an all-zero backbuffer after the
// gameplay surface recreation.  Both used glBufferSubData, so the amount copied
// was not the common failure: bypassing Mesa's public map/unmap lifecycle was.
//
// Version 4 returns guarded CPU memory to Unity and records its explicit flushes.
// At guest unmap it performs Mesa's public map/unmap lifecycle, but deliberately
// NEVER writes through the returned driver pointer; that pointer has now been
// proven to alias unrelated process allocations on hardware (v3 copied one UI
// vertex over Texture2D's Il2CppClass vtable).  Once the native map is closed,
// glBufferSubData uploads the guarded bytes.  The lifecycle is required for
// correct rendering after Unity recreates the gameplay surface, while the
// sub-data copy was independently stable for more than 10,000 frames.
// Only maps whose old contents are explicitly invalidated take this compatibility
// path, so ordinary partial write/read maps retain exact GLES semantics.
// Heavy GL diagnostics + guarded malloc staging are OFF by default for performance
// (can be re-enabled with -DXDIVE_USE_GLD=1 for driver-crash tracing).
// On Mesa 20 (drm_nouveau), we enable XDIVE_MESA20_SAFE_STAGE: a lean, zero-malloc,
// zero-per-draw-overhead implementation of the hardware-proven staging v4 commit
// (glMapBufferRange -> glUnmapBuffer without dereferencing the driver pointer ->
// glBufferSubData) that avoids Mesa 20's corrupt mapped-pointer bug AND preserves
// VBO/transfer dirty state across surface recreations.
// On Mesa 26 (Zink/NVK), both are OFF so Unity runs 100% direct GLES3.
#ifndef XDIVE_USE_GLD
#define XDIVE_USE_GLD 0
#endif
#ifndef XDIVE_MESA20_SAFE_STAGE
#define XDIVE_MESA20_SAFE_STAGE (!XDIVE_USE_GLD && (XDIVE_MESA_MAJOR < 26))
#endif

#if XDIVE_USE_GLD
#define GLD_STAGE_WRITE_MAPS 1
#define GLD_SHADOW_ALIGN 256u
#define GLD_SHADOW_GUARD 4096u
#define GLD_GUARD_HEAD 0xa5u
#define GLD_GUARD_TAIL 0x5au
#define GLD_FLUSH_RANGES 8u

typedef enum {
  GLD_NONE = 0,
  GLD_BIND_BUFFER,
  GLD_BUFFER_DATA,
  GLD_BUFFER_SUB_DATA,
  GLD_MAP_SHADOW,
  GLD_MAP_REAL,
  GLD_FLUSH_SHADOW,
  GLD_FLUSH_REAL,
  GLD_UNMAP_SHADOW,
  GLD_UNMAP_REAL,
  GLD_GEN_BUFFERS,
  GLD_DELETE_BUFFERS,
  GLD_BIND_VAO,
  GLD_USE_PROGRAM,
  GLD_DRAW_ARRAYS,
  GLD_DRAW_ARRAYS_INSTANCED,
  GLD_DRAW_ELEMENTS,
  GLD_DRAW_ELEMENTS_INSTANCED
} GlDiagOp;

static const char *gld_op_name(unsigned op) {
  switch ((GlDiagOp)op) {
    case GLD_BIND_BUFFER: return "BindBuffer";
    case GLD_BUFFER_DATA: return "BufferData";
    case GLD_BUFFER_SUB_DATA: return "BufferSubData";
    case GLD_MAP_SHADOW: return "MapShadow";
    case GLD_MAP_REAL: return "MapReal";
    case GLD_FLUSH_SHADOW: return "FlushShadow";
    case GLD_FLUSH_REAL: return "FlushReal";
    case GLD_UNMAP_SHADOW: return "ShadowSafeCommit";
    case GLD_UNMAP_REAL: return "UnmapReal";
    case GLD_GEN_BUFFERS: return "GenBuffers";
    case GLD_DELETE_BUFFERS: return "DeleteBuffers";
    case GLD_BIND_VAO: return "BindVertexArray";
    case GLD_USE_PROGRAM: return "UseProgram";
    case GLD_DRAW_ARRAYS: return "DrawArrays";
    case GLD_DRAW_ARRAYS_INSTANCED: return "DrawArraysInstanced";
    case GLD_DRAW_ELEMENTS: return "DrawElements";
    case GLD_DRAW_ELEMENTS_INSTANCED: return "DrawElementsInstanced";
    default: return "none";
  }
}

#define GLD_THREAD_SLOTS 16
#define GLD_CONTEXT_SLOTS 4
#define GLD_TARGET_SLOTS 12
#define GLD_VAO_SLOTS 96
#define GLD_BUFFER_SLOTS 4096
#define GLD_EVENT_SLOTS 256

typedef struct { GLenum target; GLuint buffer; } GlTargetBinding;
typedef struct { GLuint vao, ebo; } GlVaoBinding;
typedef struct {
  EGLContext ctx;
  GLuint vao;
  GLuint default_ebo;
  GlTargetBinding targets[GLD_TARGET_SLOTS];
  GlVaoBinding vaos[GLD_VAO_SLOTS];
} GlContextBindings;

typedef struct {
  GLintptr offset;
  GLsizeiptr length;
} GlFlushRange;

typedef struct {
  volatile u64 tid; /* 0 free, UINT64_MAX being initialized */
  GlContextBindings contexts[GLD_CONTEXT_SLOTS];
  volatile unsigned active_op;
  EGLContext active_ctx;
  GLenum active_target;
  GLuint active_buffer, active_vao, active_ebo;
  u64 active_a, active_b, active_ptr;
  u64 active_buffer_size;
  unsigned active_alive, active_real_mapped, active_shadow_mapped;
} GlThreadDiag;

typedef struct {
  GLuint id;
  GLsizeiptr size;
  unsigned alive;
  unsigned real_mapped;
  void *shadow;
  void *shadow_alloc;
  GLintptr map_offset;
  GLsizeiptr map_length;
  GLbitfield map_access;
  EGLContext map_context;
  u64 map_tid;
  GLintptr flush_min;
  GLintptr flush_end;
  unsigned flush_count;
  GlFlushRange flush_ranges[GLD_FLUSH_RANGES];
} GlBufferDiag;

typedef struct {
  volatile u64 seq;
  u64 tid;
  EGLContext ctx;
  unsigned op;
  GLenum target;
  GLuint buffer;
  u64 a, b, ptr;
} GlBufferEvent;

static GlThreadDiag gld_threads[GLD_THREAD_SLOTS];
static GlBufferDiag gld_buffers[GLD_BUFFER_SLOTS];
static GlBufferEvent gld_events[GLD_EVENT_SLOTS];
static volatile u64 gld_event_seq;
static Mutex gld_lock;

static u64 gld_tid(void) {
  u64 tid = 0;
  svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  return tid;
}

static GlThreadDiag *gld_thread(void) {
  const u64 tid = gld_tid();
  for (int i = 0; i < GLD_THREAD_SLOTS; i++)
    if (__atomic_load_n(&gld_threads[i].tid, __ATOMIC_ACQUIRE) == tid)
      return &gld_threads[i];
  for (int i = 0; i < GLD_THREAD_SLOTS; i++) {
    u64 expected = 0;
    if (__atomic_compare_exchange_n(&gld_threads[i].tid, &expected, UINT64_MAX,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      memset(gld_threads[i].contexts, 0, sizeof(gld_threads[i].contexts));
      gld_threads[i].active_op = GLD_NONE;
      __atomic_store_n(&gld_threads[i].tid, tid, __ATOMIC_RELEASE);
      return &gld_threads[i];
    }
  }
  /* Only the Unity render thread is expected to issue GL; retain diagnostics
     even if a pathological build exceeds the fixed diagnostic table. */
  return &gld_threads[tid % GLD_THREAD_SLOTS];
}

static GlContextBindings *gld_context(GlThreadDiag *td, EGLContext ctx) {
  for (int i = 0; i < GLD_CONTEXT_SLOTS; i++)
    if (td->contexts[i].ctx == ctx && ctx != EGL_NO_CONTEXT)
      return &td->contexts[i];
  for (int i = 0; i < GLD_CONTEXT_SLOTS; i++)
    if (td->contexts[i].ctx == EGL_NO_CONTEXT) {
      memset(&td->contexts[i], 0, sizeof(td->contexts[i]));
      td->contexts[i].ctx = ctx;
      return &td->contexts[i];
    }
  return &td->contexts[0];
}

static GlVaoBinding *gld_vao(GlContextBindings *cb, GLuint vao, bool create) {
  if (vao == 0) return NULL;
  for (int i = 0; i < GLD_VAO_SLOTS; i++)
    if (cb->vaos[i].vao == vao) return &cb->vaos[i];
  if (create)
    for (int i = 0; i < GLD_VAO_SLOTS; i++)
      if (cb->vaos[i].vao == 0) { cb->vaos[i].vao = vao; return &cb->vaos[i]; }
  return NULL;
}

static GLuint gld_bound_buffer(GlThreadDiag *td, EGLContext ctx, GLenum target) {
  GlContextBindings *cb = gld_context(td, ctx);
  if (target == GL_ELEMENT_ARRAY_BUFFER) {
    if (cb->vao == 0) return cb->default_ebo;
    GlVaoBinding *v = gld_vao(cb, cb->vao, false);
    return v ? v->ebo : 0;
  }
  for (int i = 0; i < GLD_TARGET_SLOTS; i++)
    if (cb->targets[i].target == target) return cb->targets[i].buffer;
  return 0;
}

static void gld_set_bound_buffer(GlThreadDiag *td, EGLContext ctx, GLenum target, GLuint buffer) {
  GlContextBindings *cb = gld_context(td, ctx);
  if (target == GL_ELEMENT_ARRAY_BUFFER) {
    if (cb->vao == 0) cb->default_ebo = buffer;
    else {
      GlVaoBinding *v = gld_vao(cb, cb->vao, true);
      if (v) v->ebo = buffer;
    }
    return;
  }
  for (int i = 0; i < GLD_TARGET_SLOTS; i++)
    if (cb->targets[i].target == target) { cb->targets[i].buffer = buffer; return; }
  for (int i = 0; i < GLD_TARGET_SLOTS; i++)
    if (cb->targets[i].target == 0) {
      cb->targets[i].target = target; cb->targets[i].buffer = buffer; return;
    }
}

static GlBufferDiag *gld_buffer(GLuint id, bool create) {
  if (!id) return NULL;
  unsigned h = (id * 2654435761u) & (GLD_BUFFER_SLOTS - 1);
  for (unsigned n = 0; n < GLD_BUFFER_SLOTS; n++) {
    GlBufferDiag *b = &gld_buffers[(h + n) & (GLD_BUFFER_SLOTS - 1)];
    if (b->id == id) return b;
    if (b->id == 0) {
      if (create) { b->id = id; return b; }
      return NULL;
    }
  }
  return NULL;
}

static void gld_event(unsigned op, GLenum target, GLuint buffer, u64 a, u64 b, u64 ptr) {
  u64 seq = __atomic_fetch_add(&gld_event_seq, 1, __ATOMIC_RELAXED) + 1;
  GlBufferEvent *e = &gld_events[(seq - 1) % GLD_EVENT_SLOTS];
  __atomic_store_n(&e->seq, 0, __ATOMIC_RELAXED);
  e->tid = gld_tid(); e->ctx = eglGetCurrentContext(); e->op = op;
  e->target = target; e->buffer = buffer; e->a = a; e->b = b; e->ptr = ptr;
  __atomic_store_n(&e->seq, seq, __ATOMIC_RELEASE);
}

static void gld_active_begin(unsigned op, GLenum target, GLuint buffer,
                             u64 a, u64 b, u64 ptr) {
  GlThreadDiag *td = gld_thread();
  EGLContext ctx = eglGetCurrentContext();
  GlContextBindings *cb = gld_context(td, ctx);
  GlBufferDiag *bd = gld_buffer(buffer, false); /* lockless diagnostic snapshot */
  td->active_ctx = ctx; td->active_target = target; td->active_buffer = buffer;
  td->active_vao = cb->vao;
  td->active_ebo = gld_bound_buffer(td, ctx, GL_ELEMENT_ARRAY_BUFFER);
  td->active_a = a; td->active_b = b; td->active_ptr = ptr;
  td->active_buffer_size = bd ? (u64)bd->size : 0;
  td->active_alive = bd ? bd->alive : 0;
  td->active_real_mapped = bd ? bd->real_mapped : 0;
  td->active_shadow_mapped = (bd && bd->shadow) ? 1 : 0;
  __atomic_store_n(&td->active_op, op, __ATOMIC_RELEASE);
}

static void gld_active_end(void) {
  GlThreadDiag *td = gld_thread();
  __atomic_store_n(&td->active_op, GLD_NONE, __ATOMIC_RELEASE);
}

/* Called directly by the exception handler; deliberately lock-free because a
   fault could have interrupted a GL wrapper while it owned gld_lock. */
void gl_diag_dump(void) {
  GlThreadDiag *td = gld_thread();
  unsigned op = __atomic_load_n(&td->active_op, __ATOMIC_ACQUIRE);
  debugPrintf("  --- GL buffer diagnostic ---\n");
  debugPrintf("  active=%s ctx=%p target=0x%x buffer=%u vao=%u ebo=%u a=0x%lx b=0x%lx ptr=0x%lx\n",
              gld_op_name(op), td->active_ctx, td->active_target,
              td->active_buffer, td->active_vao, td->active_ebo,
              (unsigned long)td->active_a, (unsigned long)td->active_b,
              (unsigned long)td->active_ptr);
  debugPrintf("  tracked: size=0x%lx alive=%u real_map=%u shadow_map=%u\n",
              (unsigned long)td->active_buffer_size, td->active_alive,
              td->active_real_mapped, td->active_shadow_mapped);
  u64 end = __atomic_load_n(&gld_event_seq, __ATOMIC_ACQUIRE);
  u64 first = end > 48 ? end - 47 : 1;
  for (u64 seq = first; seq <= end; seq++) {
    GlBufferEvent *e = &gld_events[(seq - 1) % GLD_EVENT_SLOTS];
    if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != seq) continue;
    debugPrintf("  gl#%lu tid=%lu ctx=%p %-18s tgt=%04x buf=%u a=%lx b=%lx p=%lx\n",
                (unsigned long)seq, (unsigned long)e->tid, e->ctx,
                gld_op_name(e->op), e->target, e->buffer,
                (unsigned long)e->a, (unsigned long)e->b, (unsigned long)e->ptr);
  }
  debugPrintf("  --- end GL diagnostic ---\n");
}

static void gl_BindBuffer_diag(GLenum target, GLuint buffer) {
  gld_active_begin(GLD_BIND_BUFFER, target, buffer, 0, 0, 0);
  glBindBuffer(target, buffer);
  gld_active_end();
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  gld_set_bound_buffer(td, ctx, target, buffer);
  if (buffer) {
    mutexLock(&gld_lock);
    GlBufferDiag *bd = gld_buffer(buffer, true); if (bd) bd->alive = 1;
    mutexUnlock(&gld_lock);
  }
}

static void gl_BufferData_diag(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint buffer = gld_bound_buffer(td, ctx, target);
  gld_active_begin(GLD_BUFFER_DATA, target, buffer, (u64)size, usage, (u64)data);
  glBufferData(target, size, data, usage);
  gld_active_end();
  mutexLock(&gld_lock);
  GlBufferDiag *bd = gld_buffer(buffer, true);
  if (bd) { bd->size = size; bd->alive = 1; }
  mutexUnlock(&gld_lock);
  gld_event(GLD_BUFFER_DATA, target, buffer, (u64)size, usage, (u64)data);
}

static void gl_BufferSubData_diag(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint buffer = gld_bound_buffer(td, ctx, target);
  gld_active_begin(GLD_BUFFER_SUB_DATA, target, buffer, (u64)offset, (u64)size, (u64)data);
  glBufferSubData(target, offset, size, data);
  gld_active_end();
  gld_event(GLD_BUFFER_SUB_DATA, target, buffer, (u64)offset, (u64)size, (u64)data);
}

static void *gl_MapBufferRange_safe(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint buffer = gld_bound_buffer(td, ctx, target);
  const GLbitfield persistent = 0x0040u, coherent = 0x0080u;
  const GLbitfield invalidate = GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT;
  bool stage = GLD_STAGE_WRITE_MAPS && buffer && length > 0 && (access & GL_MAP_WRITE_BIT) &&
               (access & invalidate) && !(access & GL_MAP_READ_BIT) &&
               !(access & (persistent | coherent)) && offset >= 0 &&
               (size_t)length <= SIZE_MAX - (2u * GLD_SHADOW_GUARD);
  if (stage) {
    const size_t alloc_size = (size_t)length + 2u * GLD_SHADOW_GUARD;
    uint8_t *raw = (uint8_t *)memalign(GLD_SHADOW_ALIGN, alloc_size);
    if (raw) {
      uint8_t *shadow = raw + GLD_SHADOW_GUARD;
      memset(raw, GLD_GUARD_HEAD, GLD_SHADOW_GUARD);
      memset(shadow, 0, (size_t)length);
      memset(shadow + length, GLD_GUARD_TAIL, GLD_SHADOW_GUARD);
      bool installed = false;
      mutexLock(&gld_lock);
      GlBufferDiag *bd = gld_buffer(buffer, true);
      const bool in_bounds = bd && bd->size > 0 &&
                             (u64)offset + (u64)length <= (u64)bd->size;
      if (in_bounds && !bd->shadow && !bd->real_mapped) {
        bd->alive = 1; bd->shadow = shadow; bd->shadow_alloc = raw;
        bd->map_offset = offset;
        bd->map_length = length; bd->map_access = access;
        bd->map_context = ctx; bd->map_tid = gld_tid(); installed = true;
        bd->flush_min = length; bd->flush_end = 0; bd->flush_count = 0;
        memset(bd->flush_ranges, 0, sizeof(bd->flush_ranges));
      }
      mutexUnlock(&gld_lock);
      if (installed) {
        static unsigned logs;
        if (__sync_fetch_and_add(&logs, 1) < 24)
          debugPrintf("[gfx] guarded staged map target=0x%x buffer=%u off=0x%lx len=0x%lx access=0x%x\n",
                      target, buffer, (unsigned long)offset, (unsigned long)length, access);
        gld_event(GLD_MAP_SHADOW, target, buffer, (u64)offset, (u64)length,
                  ((u64)access << 32) | ((u64)(uintptr_t)shadow & 0xffffffffu));
        return shadow;
      }
      free(raw);
    }
  }

  gld_active_begin(GLD_MAP_REAL, target, buffer, (u64)offset, (u64)length, access);
  void *p = glMapBufferRange(target, offset, length, access);
  gld_active_end();
  if (p) {
    mutexLock(&gld_lock);
    GlBufferDiag *bd = gld_buffer(buffer, true);
    if (bd) {
      bd->real_mapped = 1; bd->map_offset = offset; bd->map_length = length;
      bd->map_access = access; bd->map_context = ctx; bd->map_tid = gld_tid();
    }
    mutexUnlock(&gld_lock);
  }
  gld_event(GLD_MAP_REAL, target, buffer, (u64)offset, (u64)length, (u64)p);
  return p;
}

static void gl_FlushMappedBufferRange_safe(GLenum target, GLintptr offset, GLsizeiptr length) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint buffer = gld_bound_buffer(td, ctx, target);
  void *shadow = NULL; GLintptr base = 0; GLsizeiptr total = 0; bool valid = false;
  mutexLock(&gld_lock);
  GlBufferDiag *bd = gld_buffer(buffer, false);
  if (bd && bd->shadow) {
    shadow = bd->shadow; base = bd->map_offset; total = bd->map_length;
    valid = offset >= 0 && length >= 0 && offset <= total && length <= total - offset;
    if (valid) {
      if (offset < bd->flush_min) bd->flush_min = offset;
      if (offset + length > bd->flush_end) bd->flush_end = offset + length;
      if (bd->flush_count < GLD_FLUSH_RANGES) {
        bd->flush_ranges[bd->flush_count].offset = offset;
        bd->flush_ranges[bd->flush_count].length = length;
      }
      bd->flush_count++;
    }
  }
  mutexUnlock(&gld_lock);
  if (shadow && valid) {
    const void *src = (const uint8_t *)shadow + offset;
    /* Non-persistent maps cannot be consumed by a draw while still mapped.
       Defer this range and perform a controlled native commit at unmap. */
    gld_event(GLD_FLUSH_SHADOW, target, buffer, (u64)(base + offset),
              (u64)length, (u64)src);
    return;
  }
  if (shadow) {
    static unsigned bad_flush_logs;
    if (__sync_fetch_and_add(&bad_flush_logs, 1) < 16)
      debugPrintf("[gfx] WARNING invalid staged flush buffer=%u off=0x%lx len=0x%lx map_len=0x%lx\n",
                  buffer, (unsigned long)offset, (unsigned long)length,
                  (unsigned long)total);
  }
  gld_active_begin(GLD_FLUSH_REAL, target, buffer, (u64)offset, (u64)length, 0);
  glFlushMappedBufferRange(target, offset, length);
  gld_active_end();
  gld_event(GLD_FLUSH_REAL, target, buffer, (u64)offset, (u64)length, 0);
}

static GLboolean gl_UnmapBuffer_safe(GLenum target) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint buffer = gld_bound_buffer(td, ctx, target);
  void *shadow = NULL, *shadow_alloc = NULL; GLintptr offset = 0; GLsizeiptr length = 0;
  GLbitfield access = 0; EGLContext map_ctx = EGL_NO_CONTEXT; u64 map_tid = 0;
  GLintptr flush_min = 0, flush_end = 0; unsigned flush_count = 0;
  GlFlushRange flush_ranges[GLD_FLUSH_RANGES];
  memset(flush_ranges, 0, sizeof(flush_ranges));
  unsigned real_mapped = 0;
  mutexLock(&gld_lock);
  GlBufferDiag *bd = gld_buffer(buffer, false);
  if (bd) {
    shadow = bd->shadow; shadow_alloc = bd->shadow_alloc;
    offset = bd->map_offset; length = bd->map_length;
    access = bd->map_access; map_ctx = bd->map_context; map_tid = bd->map_tid;
    flush_min = bd->flush_min; flush_end = bd->flush_end; flush_count = bd->flush_count;
    memcpy(flush_ranges, bd->flush_ranges, sizeof(flush_ranges));
    real_mapped = bd->real_mapped;
    if (shadow) {
      bd->shadow = NULL; bd->shadow_alloc = NULL; bd->map_length = 0;
      bd->flush_min = 0; bd->flush_end = 0; bd->flush_count = 0;
      memset(bd->flush_ranges, 0, sizeof(bd->flush_ranges));
    }
  }
  mutexUnlock(&gld_lock);

  if (shadow) {
    if (map_ctx != ctx || map_tid != gld_tid()) {
      debugPrintf("[gfx] WARNING cross-context staged unmap buffer=%u map(ctx=%p tid=%llu) unmap(ctx=%p tid=%llu)\n",
                  buffer, map_ctx, (unsigned long long)map_tid, ctx,
                  (unsigned long long)gld_tid());
    }

    size_t head_bad = GLD_SHADOW_GUARD, tail_bad = GLD_SHADOW_GUARD;
    const uint8_t *raw = (const uint8_t *)shadow_alloc;
    if (raw) {
      for (size_t i = 0; i < GLD_SHADOW_GUARD; i++)
        if (raw[i] != GLD_GUARD_HEAD) { head_bad = i; break; }
      const uint8_t *tail = (const uint8_t *)shadow + length;
      for (size_t i = 0; i < GLD_SHADOW_GUARD; i++)
        if (tail[i] != GLD_GUARD_TAIL) { tail_bad = i; break; }
    }
    if (head_bad != GLD_SHADOW_GUARD || tail_bad != GLD_SHADOW_GUARD) {
      static unsigned guard_logs;
      unsigned hit = __sync_fetch_and_add(&guard_logs, 1);
      if (hit < 32 || (hit % 100) == 0)
        debugPrintf("[gfx] GUARD WRITE buffer=%u len=0x%lx head_bad=%s%lu tail_bad=%s%lu (hit=%u)\n",
                    buffer, (unsigned long)length,
                    head_bad == GLD_SHADOW_GUARD ? "none/" : "", (unsigned long)head_bad,
                    tail_bad == GLD_SHADOW_GUARD ? "none/" : "", (unsigned long)tail_bad,
                    hit + 1);
    }

    /* Preserve Mesa's public mapped-buffer lifecycle so its transfer and VBO
       state dirty, but never expose OR WRITE THROUGH the driver pointer.  The
       latter is essential: on hardware v3 received a pointer into unrelated
       newlib storage and copied a UI vertex over Texture2D's Il2CppClass vtable.
       After closing the native map, use the independently stable sub-data path
       for the actual copy.  Explicit maps preserve bytes outside flushed ranges. */
    GlFlushRange commits[GLD_FLUSH_RANGES];
    unsigned commit_count = 0;
    if (!(access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
      commits[0].offset = 0; commits[0].length = length; commit_count = 1;
    } else if (flush_count <= GLD_FLUSH_RANGES) {
      memcpy(commits, flush_ranges, sizeof(commits));
      commit_count = flush_count;
    } else {
      /* Pathological callers with more ranges use their bounding span. */
      commits[0].offset = flush_min;
      commits[0].length = flush_end - flush_min;
      commit_count = 1;
    }

    GLboolean result = GL_TRUE;
    const GLbitfield commit_access = GL_MAP_WRITE_BIT |
                                     GL_MAP_INVALIDATE_RANGE_BIT |
                                     GL_MAP_UNSYNCHRONIZED_BIT;
    static unsigned commit_logs;
    for (unsigned ci = 0; ci < commit_count; ci++) {
      const GLintptr rel = commits[ci].offset;
      const GLsizeiptr bytes = commits[ci].length;
      if (bytes <= 0 || rel < 0 || rel > length || bytes > length - rel)
        continue;
      const GLintptr dst_offset = offset + rel;
      const void *src = (const uint8_t *)shadow + rel;
      gld_active_begin(GLD_UNMAP_SHADOW, target, buffer, (u64)dst_offset,
                       (u64)bytes, (u64)src);
      void *dst = glMapBufferRange(target, dst_offset, bytes, commit_access);
      if (!dst) {
        result = GL_FALSE;
        gld_active_end();
        debugPrintf("[gfx] ERROR staged lifecycle map failed buffer=%u off=0x%lx len=0x%lx\n",
                    buffer, (unsigned long)dst_offset, (unsigned long)bytes);
        continue;
      }
      GLboolean unmap_ok = glUnmapBuffer(target);
      gld_active_end();
      if (!unmap_ok) {
        result = GL_FALSE;
        debugPrintf("[gfx] ERROR staged lifecycle unmap failed buffer=%u off=0x%lx len=0x%lx\n",
                    buffer, (unsigned long)dst_offset, (unsigned long)bytes);
        continue;
      }
      gld_event(GLD_UNMAP_SHADOW, target, buffer, (u64)dst_offset,
                (u64)bytes, (u64)dst);

      /* The driver pointer is diagnostic only.  glBufferSubData owns and
         validates its internal destination instead of trusting this mapping. */
      gld_active_begin(GLD_BUFFER_SUB_DATA, target, buffer, (u64)dst_offset,
                       (u64)bytes, (u64)src);
      glBufferSubData(target, dst_offset, bytes, src);
      gld_active_end();
      gld_event(GLD_BUFFER_SUB_DATA, target, buffer, (u64)dst_offset,
                (u64)bytes, (u64)src);
      unsigned log_no = __sync_fetch_and_add(&commit_logs, 1);
      if (log_no < 24)
        debugPrintf("[gfx] staged safe commit buffer=%u off=0x%lx len=0x%lx native=%p unmap=%u flushes=%u\n",
                    buffer, (unsigned long)dst_offset, (unsigned long)bytes,
                    dst, (unsigned)unmap_ok, flush_count);
    }
    free(shadow_alloc);
    return result;
  }

  if (real_mapped && (map_ctx != ctx || map_tid != gld_tid())) {
    debugPrintf("[gfx] WARNING cross-context unmap buffer=%u map(ctx=%p tid=%llu) unmap(ctx=%p tid=%llu)\n",
                buffer, map_ctx, (unsigned long long)map_tid, ctx,
                (unsigned long long)gld_tid());
  }
  gld_active_begin(GLD_UNMAP_REAL, target, buffer, 0, 0, 0);
  GLboolean r = glUnmapBuffer(target);
  gld_active_end();
  mutexLock(&gld_lock);
  bd = gld_buffer(buffer, false); if (bd) bd->real_mapped = 0;
  mutexUnlock(&gld_lock);
  gld_event(GLD_UNMAP_REAL, target, buffer, r, 0, 0);
  return r;
}

static void gl_GenBuffers_diag(GLsizei n, GLuint *buffers) {
  gld_active_begin(GLD_GEN_BUFFERS, 0, 0, n, 0, (u64)buffers);
  glGenBuffers(n, buffers);
  gld_active_end();
  mutexLock(&gld_lock);
  for (GLsizei i = 0; buffers && i < n; i++) {
    GlBufferDiag *bd = gld_buffer(buffers[i], true);
    if (bd) { GLuint id = bd->id; if (bd->shadow_alloc) free(bd->shadow_alloc);
      memset(bd, 0, sizeof(*bd)); bd->id = id; bd->alive = 1; }
  }
  mutexUnlock(&gld_lock);
  if (buffers && n > 0) gld_event(GLD_GEN_BUFFERS, 0, buffers[0], n, 0, 0);
}

static void gl_DeleteBuffers_diag(GLsizei n, const GLuint *buffers) {
  GLuint first = (buffers && n > 0) ? buffers[0] : 0;
  gld_active_begin(GLD_DELETE_BUFFERS, 0, first, n, 0, (u64)buffers);
  glDeleteBuffers(n, buffers);
  gld_active_end();
  mutexLock(&gld_lock);
  for (GLsizei i = 0; buffers && i < n; i++) {
    GlBufferDiag *bd = gld_buffer(buffers[i], false);
    if (bd) { if (bd->shadow_alloc) free(bd->shadow_alloc);
      bd->shadow = NULL; bd->shadow_alloc = NULL;
      bd->alive = 0; bd->real_mapped = 0; bd->size = 0; }
  }
  mutexUnlock(&gld_lock);
  gld_event(GLD_DELETE_BUFFERS, 0, first, n, 0, (u64)buffers);
}

static void gl_BindVertexArray_diag(GLuint array) {
  gld_active_begin(GLD_BIND_VAO, 0, 0, array, 0, 0);
  glBindVertexArray(array);
  gld_active_end();
  GlThreadDiag *td = gld_thread();
  GlContextBindings *cb = gld_context(td, eglGetCurrentContext());
  cb->vao = array; if (array) (void)gld_vao(cb, array, true);
}

// Viewport + draw-call count per presented frame.  Indexed draws retain an
// active-call record while executing inside Mesa, which is what the exception
// handler observes if nouveau faults.
static unsigned long g_draw_calls = 0;
static int g_last_vp_w = -1, g_last_vp_h = -1;
static void gl_Viewport_log(GLint x, GLint y, GLsizei w, GLsizei h) {
  static int logged = 0;
  if ((int)w != g_last_vp_w || (int)h != g_last_vp_h) {
    g_last_vp_w = (int)w; g_last_vp_h = (int)h;
    if (logged < 8) { logged++; debugPrintf("[gfx] glViewport %d,%d %dx%d\n", (int)x, (int)y, (int)w, (int)h); }
  }
  saltynx_fps_on_viewport((int)w, (int)h);
  glViewport(x, y, w, h);
}
static void gl_UseProgram_diag(GLuint program) {
  /* Keep this active across the raw Mesa call.  The latest fault occurred
     inside _mesa_use_program; if it recurs the exception dump now retains the
     public GLuint that selected the corrupted linked fragment program. */
  gld_active_begin(GLD_USE_PROGRAM, 0, 0, program, 0, 0);
  glUseProgram(program);
  gld_active_end();
}
static void gl_DrawArrays_log(GLenum m, GLint f, GLsizei c) {
  g_draw_calls++;
  saltynx_fps_on_draw();
  gld_active_begin(GLD_DRAW_ARRAYS, 0, 0, ((u64)m << 32) | (u32)f, c, 0);
  glDrawArrays(m, f, c); gld_active_end();
}
static void gl_DrawArraysInstanced_log(GLenum m, GLint f, GLsizei c, GLsizei primcount) {
  g_draw_calls++;
  saltynx_fps_on_draw();
  gld_active_begin(GLD_DRAW_ARRAYS_INSTANCED, 0, 0,
                   ((u64)m << 32) | (u32)f, c, primcount);
  glDrawArraysInstanced(m, f, c, primcount); gld_active_end();
}
static void gl_DrawElements_log(GLenum m, GLsizei c, GLenum t, const void *i) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint ebo = gld_bound_buffer(td, ctx, GL_ELEMENT_ARRAY_BUFFER);
  g_draw_calls++;
  saltynx_fps_on_draw();
  gld_active_begin(GLD_DRAW_ELEMENTS, GL_ELEMENT_ARRAY_BUFFER, ebo,
                   ((u64)m << 32) | t, c, (u64)i);
  glDrawElements(m, c, t, i); gld_active_end();
}
static void gl_DrawElementsInstanced_log(GLenum m, GLsizei c, GLenum t,
                                         const void *i, GLsizei primcount) {
  GlThreadDiag *td = gld_thread(); EGLContext ctx = eglGetCurrentContext();
  GLuint ebo = gld_bound_buffer(td, ctx, GL_ELEMENT_ARRAY_BUFFER);
  g_draw_calls++;
  saltynx_fps_on_draw();
  gld_active_begin(GLD_DRAW_ELEMENTS_INSTANCED,
                   GL_ELEMENT_ARRAY_BUFFER, ebo,
                   ((u64)m << 32) | t,
                   ((u64)(u32)primcount << 32) | (u32)c, (u64)i);
  glDrawElementsInstanced(m, c, t, i, primcount); gld_active_end();
}

static EGLBoolean eglSwapBuffers_log(EGLDisplay d, EGLSurface s) {
  static unsigned n = 0;
  static unsigned seen_surface_serial = 0;
  const unsigned surface_serial = __atomic_load_n(&g_egl_surface_serial, __ATOMIC_ACQUIRE);
  const int surface_changed = surface_serial != seen_surface_serial;
  const int snapshot = surface_changed || n < 5 || (n % 300) == 0;

  // Read a sparse 3x3 sample from the default backbuffer before the swap. This
  // is intentionally infrequent. If gameplay is visually black again, the log
  // now distinguishes an actually-black Unity backbuffer (all samples zero)
  // from a non-black image lost by the NWindow/EGL presentation path.
  GLint fbo = -1, viewport[4] = {-1, -1, -1, -1}, program = -1;
  unsigned nonblack = 0;
  unsigned rgba_or = 0;
  GLenum glerr_before = GL_NO_ERROR, glerr_after = GL_NO_ERROR;
  if (snapshot) {
    glerr_before = glGetError();
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    if (fbo == 0 && viewport[2] > 0 && viewport[3] > 0) {
      for (int gy = 1; gy <= 3; gy++) {
        for (int gx = 1; gx <= 3; gx++) {
          GLubyte px[4] = {0, 0, 0, 0};
          const GLint x = viewport[0] + (viewport[2] * gx) / 4;
          const GLint y = viewport[1] + (viewport[3] * gy) / 4;
          glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
          const unsigned rgb = (unsigned)px[0] | (unsigned)px[1] | (unsigned)px[2];
          if (rgb) nonblack++;
          rgba_or |= (unsigned)px[0] | ((unsigned)px[1] << 8) |
                     ((unsigned)px[2] << 16) | ((unsigned)px[3] << 24);
        }
      }
    }
    glerr_after = glGetError();
    seen_surface_serial = surface_serial;
  }

  android_native_draw_cursor();
  EGLBoolean r = eglSwapBuffers(d, s);
  saltynx_fps_on_swap(screen_width, screen_height);
  if (n < 5 || (n % 60) == 0) {
    EGLint w = -1, h = -1;
    eglQuerySurface_fix(d, s, 0x3057, &w); eglQuerySurface_fix(d, s, 0x3056, &h);
    debugPrintf("[gfx] swap #%u surf=%dx%d draws_this_frame=%lu -> %d err=0x%x\n", n, (int)w, (int)h, g_draw_calls, r, eglGetError());
  }
  if (snapshot) {
    debugPrintf("[gfx] backbuffer serial=%u fbo=%d vp=%d,%d %dx%d prog=%d samples_nonblack=%u/9 rgba_or=%08x glerr=%x->%x\n",
                surface_serial, (int)fbo, (int)viewport[0], (int)viewport[1],
                (int)viewport[2], (int)viewport[3], (int)program,
                nonblack, rgba_or, glerr_before, glerr_after);
  }
  g_draw_calls = 0;
  n++;
  return r;
}
#else /* !XDIVE_USE_GLD: fast direct path (Mesa 26) or lean safe staging v4 (Mesa 20) */
void gl_diag_dump(void) {
  debugPrintf("  --- GL diagnostic off (Mesa %d %s) ---\n",
              XDIVE_MESA_MAJOR, XDIVE_MESA20_SAFE_STAGE ? "lean-stage-v5" : "direct");
}

#if XDIVE_MESA20_SAFE_STAGE
/* Hardened, allocation-free Mesa 20 staging v5:
 * - Reusable 16-slot scratch pool (+ dynamic fallback if all slots busy).
 * - Tombstone-reclaimed 16384-slot buffer table (no 4096-ID exhaustion).
 * - Per-VAO GL_ELEMENT_ARRAY_BUFFER tracking + glBindBufferBase/Range +
 *   GL query fallback if a binding or size was missed.
 * - Stages ALL non-read, non-persistent write maps so raw Mesa 20
 *   glMapBufferRange pointers (which can alias live newlib heap on Mesa 20.1)
 *   are never handed to Unity. */
#define M20_BUF_SLOTS     16384u
#define M20_VAO_SLOTS     2048u
#define M20_TARGET_SLOTS  16
#define M20_SCRATCH_SLOTS 16
#define M20_FLUSH_RANGES  16u
#define M20_ID_EMPTY      0u
#define M20_ID_DELETED    0xFFFFFFFFu

typedef struct { GLintptr offset; GLsizeiptr length; } M20FlushRange;
typedef struct { GLenum target; GLuint buffer; } M20TargetBind;
typedef struct { GLuint id; GLuint ebo; } M20Vao;
typedef struct {
  uint8_t *ptr;
  size_t   cap;
  int      in_use;
} M20Scratch;
typedef struct {
  GLuint        id;
  GLsizeiptr    size;
  int           scratch_idx; /* -1 when not pool-staged */
  uint8_t      *dyn_ptr;     /* non-NULL when dynamically staged */
  GLintptr      map_offset;
  GLsizeiptr    map_length;
  GLbitfield    map_access;
  GLintptr      flush_min;
  GLintptr      flush_end;
  unsigned      flush_count;
  M20FlushRange flush_ranges[M20_FLUSH_RANGES];
} M20Buf;

static M20TargetBind m20_targets[M20_TARGET_SLOTS];
static M20Vao        m20_vaos[M20_VAO_SLOTS];
static GLuint        m20_cur_vao;
static M20Scratch    m20_scratch[M20_SCRATCH_SLOTS];
static M20Buf        m20_bufs[M20_BUF_SLOTS];
static Mutex         m20_lock;

static GLenum m20_binding_pname(GLenum target) {
  switch (target) {
    case GL_ARRAY_BUFFER:              return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER:      return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case GL_UNIFORM_BUFFER:            return GL_UNIFORM_BUFFER_BINDING;
    case GL_COPY_READ_BUFFER:          return GL_COPY_READ_BUFFER_BINDING;
    case GL_COPY_WRITE_BUFFER:         return GL_COPY_WRITE_BUFFER_BINDING;
    case GL_PIXEL_PACK_BUFFER:         return GL_PIXEL_PACK_BUFFER_BINDING;
    case GL_PIXEL_UNPACK_BUFFER:       return GL_PIXEL_UNPACK_BUFFER_BINDING;
    case GL_TRANSFORM_FEEDBACK_BUFFER: return GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
#ifdef GL_SHADER_STORAGE_BUFFER_BINDING
    case GL_SHADER_STORAGE_BUFFER:     return GL_SHADER_STORAGE_BUFFER_BINDING;
#endif
    default:                           return 0;
  }
}

static M20Vao *m20_find_vao_locked(GLuint id, bool create) {
  if (id == M20_ID_EMPTY || id == M20_ID_DELETED) return NULL;
  unsigned h = (id * 2654435761u) & (M20_VAO_SLOTS - 1u);
  M20Vao *first_tomb = NULL;
  for (unsigned n = 0; n < M20_VAO_SLOTS; n++) {
    M20Vao *v = &m20_vaos[(h + n) & (M20_VAO_SLOTS - 1u)];
    if (v->id == id) return v;
    if (v->id == M20_ID_DELETED) {
      if (!first_tomb) first_tomb = v;
      continue;
    }
    if (v->id == M20_ID_EMPTY) {
      if (!create) return NULL;
      M20Vao *dst = first_tomb ? first_tomb : v;
      dst->id = id;
      dst->ebo = 0;
      return dst;
    }
  }
  if (create && first_tomb) {
    first_tomb->id = id;
    first_tomb->ebo = 0;
    return first_tomb;
  }
  return NULL;
}

static GLuint m20_get_bound_locked(GLenum target) {
  if (target == GL_ELEMENT_ARRAY_BUFFER && m20_cur_vao != 0) {
    M20Vao *v = m20_find_vao_locked(m20_cur_vao, false);
    return v ? v->ebo : 0;
  }
  for (int i = 0; i < M20_TARGET_SLOTS; i++)
    if (m20_targets[i].target == target) return m20_targets[i].buffer;
  return 0;
}

static void m20_set_bound_locked(GLenum target, GLuint buf) {
  if (target == GL_ELEMENT_ARRAY_BUFFER && m20_cur_vao != 0) {
    M20Vao *v = m20_find_vao_locked(m20_cur_vao, true);
    if (v) v->ebo = buf;
    return;
  }
  for (int i = 0; i < M20_TARGET_SLOTS; i++)
    if (m20_targets[i].target == target) { m20_targets[i].buffer = buf; return; }
  for (int i = 0; i < M20_TARGET_SLOTS; i++)
    if (m20_targets[i].target == 0) { m20_targets[i].target = target; m20_targets[i].buffer = buf; return; }
}

static GLuint m20_get_bound_checked(GLenum target) {
  mutexLock(&m20_lock);
  GLuint buf = m20_get_bound_locked(target);
  mutexUnlock(&m20_lock);
  if (buf == 0) {
    GLenum pname = m20_binding_pname(target);
    if (pname) {
      GLint cur = 0;
      glGetIntegerv(pname, &cur);
      if (cur > 0) {
        buf = (GLuint)cur;
        mutexLock(&m20_lock);
        m20_set_bound_locked(target, buf);
        mutexUnlock(&m20_lock);
      }
    }
  }
  return buf;
}

static M20Buf *m20_find_buf_locked(GLuint id, bool create) {
  if (id == M20_ID_EMPTY || id == M20_ID_DELETED) return NULL;
  unsigned h = (id * 2654435761u) & (M20_BUF_SLOTS - 1u);
  M20Buf *first_tomb = NULL;
  for (unsigned n = 0; n < M20_BUF_SLOTS; n++) {
    M20Buf *b = &m20_bufs[(h + n) & (M20_BUF_SLOTS - 1u)];
    if (b->id == id) return b;
    if (b->id == M20_ID_DELETED) {
      if (!first_tomb) first_tomb = b;
      continue;
    }
    if (b->id == M20_ID_EMPTY) {
      if (!create) return NULL;
      M20Buf *dst = first_tomb ? first_tomb : b;
      memset(dst, 0, sizeof(*dst));
      dst->id = id;
      dst->scratch_idx = -1;
      return dst;
    }
  }
  if (create && first_tomb) {
    memset(first_tomb, 0, sizeof(*first_tomb));
    first_tomb->id = id;
    first_tomb->scratch_idx = -1;
    return first_tomb;
  }
  return NULL;
}

static int m20_acquire_scratch_locked(size_t need) {
  for (int i = 0; i < M20_SCRATCH_SLOTS; i++) {
    if (!m20_scratch[i].in_use) {
      if (m20_scratch[i].cap < need) {
        size_t ncap = (need + 4095u) & ~(size_t)4095u;
        if (ncap < 65536u) ncap = 65536u;
        uint8_t *np = (uint8_t *)realloc(m20_scratch[i].ptr, ncap);
        if (!np) return -1;
        m20_scratch[i].ptr = np;
        m20_scratch[i].cap = ncap;
      }
      m20_scratch[i].in_use = 1;
      return i;
    }
  }
  return -1;
}

static void gl_BindBuffer_m20(GLenum target, GLuint buffer) {
  glBindBuffer(target, buffer);
  mutexLock(&m20_lock);
  m20_set_bound_locked(target, buffer);
  mutexUnlock(&m20_lock);
}

static void gl_BindBufferBase_m20(GLenum target, GLuint index, GLuint buffer) {
  glBindBufferBase(target, index, buffer);
  mutexLock(&m20_lock);
  m20_set_bound_locked(target, buffer);
  mutexUnlock(&m20_lock);
}

static void gl_BindBufferRange_m20(GLenum target, GLuint index, GLuint buffer,
                                   GLintptr offset, GLsizeiptr size) {
  glBindBufferRange(target, index, buffer, offset, size);
  mutexLock(&m20_lock);
  m20_set_bound_locked(target, buffer);
  mutexUnlock(&m20_lock);
}

static void gl_BindVertexArray_m20(GLuint array) {
  glBindVertexArray(array);
  mutexLock(&m20_lock);
  m20_cur_vao = array;
  if (array != 0)
    (void)m20_find_vao_locked(array, true);
  mutexUnlock(&m20_lock);
}

static void gl_DeleteVertexArrays_m20(GLsizei n, const GLuint *arrays) {
  glDeleteVertexArrays(n, arrays);
  if (!arrays || n <= 0) return;
  mutexLock(&m20_lock);
  for (GLsizei i = 0; i < n; i++) {
    if (arrays[i] == 0) continue;
    if (m20_cur_vao == arrays[i]) m20_cur_vao = 0;
    M20Vao *v = m20_find_vao_locked(arrays[i], false);
    if (v) {
      v->id = M20_ID_DELETED;
      v->ebo = 0;
    }
  }
  mutexUnlock(&m20_lock);
}

static void gl_BufferData_m20(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
  GLuint buf = m20_get_bound_checked(target);
  glBufferData(target, size, data, usage);
  if (buf) {
    uint8_t *old_dyn = NULL;
    mutexLock(&m20_lock);
    M20Buf *b = m20_find_buf_locked(buf, true);
    if (b) {
      if (b->scratch_idx >= 0) {
        m20_scratch[b->scratch_idx].in_use = 0;
        b->scratch_idx = -1;
      }
      old_dyn = b->dyn_ptr;
      b->dyn_ptr = NULL;
      b->size = size;
    }
    mutexUnlock(&m20_lock);
    if (old_dyn) free(old_dyn);
  }
}

static void *gl_MapBufferRange_m20(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
  GLuint buf = m20_get_bound_checked(target);
  const GLbitfield persistent = 0x0040u, coherent = 0x0080u;
  if (buf && length > 0 && offset >= 0 &&
      (access & GL_MAP_WRITE_BIT) &&
      !(access & GL_MAP_READ_BIT) && !(access & (persistent | coherent))) {
    GLsizeiptr known_size = 0;
    mutexLock(&m20_lock);
    M20Buf *b0 = m20_find_buf_locked(buf, true);
    if (b0) known_size = b0->size;
    mutexUnlock(&m20_lock);
    if (known_size <= 0) {
      GLint gl_sz = 0;
      glGetBufferParameteriv(target, GL_BUFFER_SIZE, &gl_sz);
      if (gl_sz > 0) {
        known_size = (GLsizeiptr)gl_sz;
        mutexLock(&m20_lock);
        M20Buf *b1 = m20_find_buf_locked(buf, true);
        if (b1) b1->size = known_size;
        mutexUnlock(&m20_lock);
      }
    }

    void *ret = NULL;
    mutexLock(&m20_lock);
    M20Buf *b = m20_find_buf_locked(buf, true);
    if (b && b->scratch_idx < 0 && !b->dyn_ptr &&
        b->size > 0 && (u64)offset + (u64)length <= (u64)b->size) {
      int si = m20_acquire_scratch_locked((size_t)length);
      uint8_t *ptr = NULL;
      if (si >= 0) {
        ptr = m20_scratch[si].ptr;
        b->scratch_idx = si;
      } else {
        ptr = (uint8_t *)malloc((size_t)length);
        b->dyn_ptr = ptr;
      }
      if (ptr) {
        b->map_offset  = offset;
        b->map_length  = length;
        b->map_access  = access;
        b->flush_min   = length;
        b->flush_end   = 0;
        b->flush_count = 0;
        ret = ptr;
      }
    }
    mutexUnlock(&m20_lock);
    if (ret) return ret;
  }
  static unsigned raw_logs;
  if (__sync_fetch_and_add(&raw_logs, 1) < 16)
    debugPrintf("[m20] RAW glMapBufferRange fallback tgt=0x%x buf=%u off=%ld len=%ld access=0x%x\n",
                target, buf, (long)offset, (long)length, access);
  return glMapBufferRange(target, offset, length, access);
}

static void gl_FlushMappedBufferRange_m20(GLenum target, GLintptr offset, GLsizeiptr length) {
  GLuint buf = m20_get_bound_checked(target);
  int handled = 0;
  if (buf) {
    mutexLock(&m20_lock);
    M20Buf *b = m20_find_buf_locked(buf, false);
    if (b && (b->scratch_idx >= 0 || b->dyn_ptr != NULL)) {
      if (offset >= 0 && length >= 0 && offset <= b->map_length && length <= b->map_length - offset) {
        if (offset < b->flush_min) b->flush_min = offset;
        if (offset + length > b->flush_end) b->flush_end = offset + length;
        if (b->flush_count < M20_FLUSH_RANGES) {
          b->flush_ranges[b->flush_count].offset = offset;
          b->flush_ranges[b->flush_count].length = length;
        }
        b->flush_count++;
        handled = 1;
      }
    }
    mutexUnlock(&m20_lock);
  }
  if (!handled)
    glFlushMappedBufferRange(target, offset, length);
}

static GLboolean gl_UnmapBuffer_m20(GLenum target) {
  GLuint buf = m20_get_bound_checked(target);
  int si = -1;
  uint8_t *dyn_ptr = NULL;
  const uint8_t *base_ptr = NULL;
  GLintptr offset = 0, flush_min = 0, flush_end = 0;
  GLsizeiptr length = 0;
  GLbitfield access = 0;
  unsigned flush_count = 0;
  M20FlushRange ranges[M20_FLUSH_RANGES];

  if (buf) {
    mutexLock(&m20_lock);
    M20Buf *b = m20_find_buf_locked(buf, false);
    if (b && (b->scratch_idx >= 0 || b->dyn_ptr != NULL)) {
      si          = b->scratch_idx;
      dyn_ptr     = b->dyn_ptr;
      base_ptr    = (si >= 0) ? m20_scratch[si].ptr : dyn_ptr;
      offset      = b->map_offset;
      length      = b->map_length;
      access      = b->map_access;
      flush_min   = b->flush_min;
      flush_end   = b->flush_end;
      flush_count = b->flush_count;
      if (flush_count && flush_count <= M20_FLUSH_RANGES)
        memcpy(ranges, b->flush_ranges, flush_count * sizeof(ranges[0]));
      b->scratch_idx = -1;
      b->dyn_ptr     = NULL;
      b->map_length  = 0;
      b->flush_count = 0;
    }
    mutexUnlock(&m20_lock);
  }

  if (!base_ptr)
    return glUnmapBuffer(target);

  M20FlushRange commits[M20_FLUSH_RANGES];
  unsigned ncommit = 0;
  if (!(access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
    commits[0].offset = 0; commits[0].length = length; ncommit = 1;
  } else if (flush_count <= M20_FLUSH_RANGES) {
    if (flush_count) memcpy(commits, ranges, flush_count * sizeof(commits[0]));
    ncommit = flush_count;
  } else if (flush_end > flush_min) {
    commits[0].offset = flush_min; commits[0].length = flush_end - flush_min; ncommit = 1;
  }

  const GLbitfield commit_access = GL_MAP_WRITE_BIT |
                                   GL_MAP_INVALIDATE_RANGE_BIT |
                                   GL_MAP_UNSYNCHRONIZED_BIT;
  GLboolean result = GL_TRUE;
  for (unsigned ci = 0; ci < ncommit; ci++) {
    const GLintptr rel = commits[ci].offset;
    const GLsizeiptr bytes = commits[ci].length;
    if (bytes <= 0 || rel < 0 || rel > length || bytes > length - rel)
      continue;
    void *dst = glMapBufferRange(target, offset + rel, bytes, commit_access);
    if (!dst) {
      result = GL_FALSE;
      continue;
    }
    if (!glUnmapBuffer(target)) {
      result = GL_FALSE;
      continue;
    }
    glBufferSubData(target, offset + rel, bytes, base_ptr + rel);
  }

  if (si >= 0) {
    mutexLock(&m20_lock);
    m20_scratch[si].in_use = 0;
    mutexUnlock(&m20_lock);
  } else if (dyn_ptr) {
    free(dyn_ptr);
  }
  return result;
}

static void gl_DeleteBuffers_m20(GLsizei n, const GLuint *buffers) {
  glDeleteBuffers(n, buffers);
  if (!buffers || n <= 0) return;
  mutexLock(&m20_lock);
  for (GLsizei i = 0; i < n; i++) {
    GLuint id = buffers[i];
    if (id == 0) continue;
    for (int t = 0; t < M20_TARGET_SLOTS; t++)
      if (m20_targets[t].buffer == id) m20_targets[t].buffer = 0;
    if (m20_cur_vao != 0) {
      M20Vao *v = m20_find_vao_locked(m20_cur_vao, false);
      if (v && v->ebo == id) v->ebo = 0;
    }
    M20Buf *b = m20_find_buf_locked(id, false);
    if (b) {
      if (b->scratch_idx >= 0) {
        m20_scratch[b->scratch_idx].in_use = 0;
        b->scratch_idx = -1;
      }
      uint8_t *dp = b->dyn_ptr;
      b->dyn_ptr = NULL;
      b->size = 0;
      b->id = M20_ID_DELETED;
      if (dp) {
        mutexUnlock(&m20_lock);
        free(dp);
        mutexLock(&m20_lock);
      }
    }
  }
  mutexUnlock(&m20_lock);
}
#endif /* XDIVE_MESA20_SAFE_STAGE */

static void gl_Viewport_log(GLint x, GLint y, GLsizei w, GLsizei h) {
  saltynx_fps_on_viewport((int)w, (int)h);
  glViewport(x, y, w, h);
}
static void gl_DrawArrays_log(GLenum m, GLint f, GLsizei c) {
  saltynx_fps_on_draw();
  glDrawArrays(m, f, c);
}
static void gl_DrawArraysInstanced_log(GLenum m, GLint f, GLsizei c, GLsizei primcount) {
  saltynx_fps_on_draw();
  glDrawArraysInstanced(m, f, c, primcount);
}
static void gl_DrawElements_log(GLenum m, GLsizei c, GLenum t, const void *i) {
  saltynx_fps_on_draw();
  glDrawElements(m, c, t, i);
}
static void gl_DrawElementsInstanced_log(GLenum m, GLsizei c, GLenum t,
                                         const void *i, GLsizei primcount) {
  saltynx_fps_on_draw();
  glDrawElementsInstanced(m, c, t, i, primcount);
}

static EGLBoolean eglSwapBuffers_log(EGLDisplay d, EGLSurface s) {
  static unsigned n = 0;
  android_native_draw_cursor();
  EGLBoolean r = eglSwapBuffers(d, s);
  saltynx_fps_on_swap(screen_width, screen_height);
  if (n < 5) {
    EGLint w = -1, h = -1;
    eglQuerySurface_fix(d, s, 0x3057, &w);
    eglQuerySurface_fix(d, s, 0x3056, &h);
    debugPrintf("[gfx] swap #%u surf=%dx%d -> %d err=0x%x\n", n, (int)w, (int)h, r, eglGetError());
  }
  n++;
  return r;
}
#endif /* XDIVE_USE_GLD */

// EGL: Unity resolves most GL entry points at runtime through this.
// Route viewport/draw entry points through our wrappers so SaltyNX FPS &
// resolution tracking works even when Unity fetches GL pointers dynamically.
// On Mesa 20, also route dynamic buffer map/unmap through our lean staging v4.
static __eglMustCastToProperFunctionPointerType eglGetProcAddress_passthrough(const char *name) {
  if (name) {
    if (!strcmp(name, "glViewport"))              return (__eglMustCastToProperFunctionPointerType)&gl_Viewport_log;
    if (!strcmp(name, "glDrawArrays"))            return (__eglMustCastToProperFunctionPointerType)&gl_DrawArrays_log;
    if (!strcmp(name, "glDrawElements"))          return (__eglMustCastToProperFunctionPointerType)&gl_DrawElements_log;
    if (!strcmp(name, "glDrawArraysInstanced"))   return (__eglMustCastToProperFunctionPointerType)&gl_DrawArraysInstanced_log;
    if (!strcmp(name, "glDrawElementsInstanced")) return (__eglMustCastToProperFunctionPointerType)&gl_DrawElementsInstanced_log;
#if XDIVE_MESA20_SAFE_STAGE
    if (!strcmp(name, "glBindBuffer"))            return (__eglMustCastToProperFunctionPointerType)&gl_BindBuffer_m20;
    if (!strcmp(name, "glBindBufferBase"))        return (__eglMustCastToProperFunctionPointerType)&gl_BindBufferBase_m20;
    if (!strcmp(name, "glBindBufferRange"))       return (__eglMustCastToProperFunctionPointerType)&gl_BindBufferRange_m20;
    if (!strcmp(name, "glBindVertexArray"))       return (__eglMustCastToProperFunctionPointerType)&gl_BindVertexArray_m20;
    if (!strcmp(name, "glDeleteVertexArrays"))    return (__eglMustCastToProperFunctionPointerType)&gl_DeleteVertexArrays_m20;
    if (!strcmp(name, "glBufferData"))            return (__eglMustCastToProperFunctionPointerType)&gl_BufferData_m20;
    if (!strcmp(name, "glMapBufferRange"))        return (__eglMustCastToProperFunctionPointerType)&gl_MapBufferRange_m20;
    if (!strcmp(name, "glFlushMappedBufferRange"))return (__eglMustCastToProperFunctionPointerType)&gl_FlushMappedBufferRange_m20;
    if (!strcmp(name, "glUnmapBuffer"))           return (__eglMustCastToProperFunctionPointerType)&gl_UnmapBuffer_m20;
    if (!strcmp(name, "glDeleteBuffers"))         return (__eglMustCastToProperFunctionPointerType)&gl_DeleteBuffers_m20;
#endif
  }
  return eglGetProcAddress(name);
}

static const GLubyte *glGetString_log(GLenum n) {
  const GLubyte *r = glGetString(n);
  debugPrintf("glGetString(0x%x) -> %s\n", n, r ? (const char *)r : "(NULL)");
  return r;
}

// OpenSL ES: minimal silent backend (opensl_shim.c) so CRIWARE's CRI Atom engine
// inits instead of dereferencing a null engine and crashing.
extern int slCreateEngine_fake(void **pEngine, unsigned numOpt, const void *opt,
                               unsigned numItf, const void *ids, const void *req);
extern void *fake_SL_IID_ENGINE, *fake_SL_IID_PLAY, *fake_SL_IID_RECORD,
            *fake_SL_IID_VOLUME, *fake_SL_IID_BUFFERQUEUE,
            *fake_SL_IID_ANDROIDSIMPLEBUFFERQUEUE, *fake_SL_IID_ANDROIDCONFIGURATION;

// ---------------------------------------------------------------------------
// extra libc/posix the Unity libs import (most map to newlib; the exotic and
// the offline-irrelevant ones get safe stubs). The game is the *offline* build
// so the BSD socket / DNS surface can fail cleanly.
// ---------------------------------------------------------------------------

extern char **environ; // newlib provides the definition

static void *retnull(void) { return NULL; }

// --- il2cpp GC stop-the-world: real svc-based thread suspension -------------
// The Boehm GC stops the world by sigaction(handler)+pthread_kill(SIG_SUSPEND);
// the per-thread handler saves the thread's stack pointer + live CPU registers
// and sem_post's an ack the collector waits on. Signals are no-ops in our libnx
// shim, so we replicate the handler from pthread_kill_fake itself:
//   1. Maintain a lock-free reusable 256-slot pthread_t -> Handle table
//      (threads register on start and unregister on exit; engine_main registers
//      explicitly before il2cpp_init).
//   2. Defer pausing any thread inside mmap_lock/oc_lock (crit_depth > 0) so
//      the collector can never deadlock against our memory allocator locks.
//   3. Return ESRCH (3) for dead/unmanaged threads so GC_suspend_all skips
//      them instead of waiting forever on GC_suspend_ack_sem.
//   4. Capture GPRs (x0..x28, fp, lr) into g_gc_saved_regs[] and chain
//      GC_push_other_roots -> GC_push_all_eager so live managed refs held only
//      in paused CPU registers are never prematurely collected.
//   5. Check GC_need_restart_ack before posting restart ack and NEVER call
//      debugPrintf/malloc while any thread is paused.
// Offsets verified from libil2cpp.so (ROCKMAN X DiVE Offline v1.0.1):
//   GC_suspend_handler  @ 0xc402a4  | GC_suspend_all    @ 0xc404cc
//   GC_push_roots       @ 0xc3c240  | GC_push_all_eager @ 0xc3cabc
extern so_module il2cpp_mod;
#define GC_THREADS_OFF          0x3e84b78  // GC_threads[256] (open-hash by id)
#define GC_STOPCOUNT_OFF        0x3e84b58  // GC_stop_count (u64)
#define GC_ACKSEM_OFF           0x3e875e0  // GC_suspend_ack_sem (holds our FakeSem*)
#define GC_RESTART_ACK_OFF      0x3e72770  // GC_need_restart_ack (int)
#define GC_PUSH_OTHER_ROOTS_OFF 0x3e72750  // GC_push_other_roots (void (*)(void))
#define GC_PUSH_ALL_EAGER_OFF   0xc3cabc   // GC_push_all_eager(void *bot, void *top)
#define GC_SIG_SUSPEND          30
#define GC_SIG_RESTART          24
// GC_thread entry: +0 next, +8 id(pthread_t), +16 stop_info.last_stop_count, +24 stack_ptr

#define MAX_PT 256
typedef struct {
  volatile unsigned long pt; /* 0 = free, 1 = claiming, else pthread_t */
  volatile u32 h;
  volatile int crit_depth;
  volatile int paused;
} GcThreadSlot;

static GcThreadSlot g_pt_map[MAX_PT];
static uint64_t g_gc_saved_regs[MAX_PT][32];
static volatile unsigned long g_gc_suspends;
static volatile unsigned long g_gc_restarts;
static volatile unsigned long g_gc_fail_lookup;
static volatile unsigned long g_gc_fail_pause;
static volatile unsigned long g_gc_fail_ctx;

static int gc_find_slot(unsigned long pt) {
  if (pt <= 1) return -1;
  for (int i = 0; i < MAX_PT; i++) {
    if (__atomic_load_n(&g_pt_map[i].pt, __ATOMIC_ACQUIRE) == pt)
      return i;
  }
  return -1;
}

void gc_register_thread(unsigned long pt, u32 h) {
  if (pt <= 1 || !h) return;
  int idx = gc_find_slot(pt);
  if (idx >= 0) {
    __atomic_store_n(&g_pt_map[idx].h, h, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pt_map[idx].crit_depth, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pt_map[idx].paused, 0, __ATOMIC_RELEASE);
    return;
  }
  for (int i = 0; i < MAX_PT; i++) {
    unsigned long expected = 0;
    if (__atomic_compare_exchange_n(&g_pt_map[i].pt, &expected, 1ul, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      memset(g_gc_saved_regs[i], 0, sizeof(g_gc_saved_regs[i]));
      __atomic_store_n(&g_pt_map[i].h, h, __ATOMIC_RELEASE);
      __atomic_store_n(&g_pt_map[i].crit_depth, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&g_pt_map[i].paused, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&g_pt_map[i].pt, pt, __ATOMIC_RELEASE);
      return;
    }
  }
}

void gc_unregister_thread(unsigned long pt) {
  int idx = gc_find_slot(pt);
  if (idx < 0) return;
  memset(g_gc_saved_regs[idx], 0, sizeof(g_gc_saved_regs[idx]));
  __atomic_store_n(&g_pt_map[idx].h, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_pt_map[idx].crit_depth, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_pt_map[idx].paused, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_pt_map[idx].pt, 0ul, __ATOMIC_RELEASE);
}

static void gc_crit_enter(void) {
  int idx = gc_find_slot((unsigned long)pthread_self());
  if (idx >= 0)
    __atomic_add_fetch(&g_pt_map[idx].crit_depth, 1, __ATOMIC_ACQ_REL);
}

static void gc_crit_exit(void) {
  int idx = gc_find_slot((unsigned long)pthread_self());
  if (idx >= 0)
    __atomic_sub_fetch(&g_pt_map[idx].crit_depth, 1, __ATOMIC_ACQ_REL);
}

static void (*g_orig_push_other_roots)(void) = NULL;
static void nx_gc_push_other_roots(void) {
  if (g_orig_push_other_roots)
    g_orig_push_other_roots();
  uint8_t *base = (uint8_t *)il2cpp_mod.load_virtbase;
  if (base) {
    void (*push_eager)(void *, void *) = (void (*)(void *, void *))(base + GC_PUSH_ALL_EAGER_OFF);
    push_eager(g_gc_saved_regs, (uint8_t *)g_gc_saved_regs + sizeof(g_gc_saved_regs));
  }
}

void gc_install_reg_root_hook(void) {
  uint8_t *base = (uint8_t *)il2cpp_mod.load_virtbase;
  if (!base) return;
  void (**slot)(void) = (void (**)(void))(base + GC_PUSH_OTHER_ROOTS_OFF);
  if (*slot == &nx_gc_push_other_roots) return;
  g_orig_push_other_roots = *slot;
  *slot = &nx_gc_push_other_roots;
  debugPrintf("[gc] installed register-root hook (orig=%p)\n", (void *)g_orig_push_other_roots);
}

void gc_get_stats(unsigned long *suspends, unsigned long *restarts) {
  if (suspends) *suspends = __atomic_load_n(&g_gc_suspends, __ATOMIC_RELAXED);
  if (restarts) *restarts = __atomic_load_n(&g_gc_restarts, __ATOMIC_RELAXED);
}

static int sigaction_fake(int sig, const void *act, void *oact) {
  (void)sig; (void)act; (void)oact; return 0; // handlers are emulated in pthread_kill
}

// GC_lookup_thread: open-hash GC_threads by pthread id (entry +8)
static uint64_t *gc_lookup(unsigned long thr) {
  uint8_t *base = (uint8_t *)il2cpp_mod.load_virtbase;
  if (!base) return NULL;
  uint32_t a = (uint32_t)(thr >> 8) ^ (uint32_t)thr;
  uint32_t idx = (a ^ (a >> 16)) & 0xff;
  uint64_t **table = (uint64_t **)(base + GC_THREADS_OFF);
  uint64_t *e = table[idx];
  while (e && e[1] != thr) e = (uint64_t *)e[0];
  return e;
}

static int pthread_kill_fake(unsigned long thr, int sig) {
  if (sig != GC_SIG_SUSPEND && sig != GC_SIG_RESTART) return 0;
  uint8_t *base = (uint8_t *)il2cpp_mod.load_virtbase;
  if (!base) return 0;
  if (thr == (unsigned long)pthread_self()) return 0;

  uint64_t *e = gc_lookup(thr);
  if (!e) return ESRCH;                   // not GC-registered

  int slot = gc_find_slot(thr);
  u32 h = (slot >= 0) ? __atomic_load_n(&g_pt_map[slot].h, __ATOMIC_ACQUIRE) : 0;
  if (slot < 0 || !h) {
    /* Dead or unregistered thread still listed in GC_threads: GC_suspend_all
     * skips on ESRCH WITHOUT setting FINISHED, which would make GC_push_all_stacks
     * call ABORT("GC_push_all_stacks: sp not set!") if stack_ptr==0! Mark FINISHED
     * when stack_ptr has never been set so Boehm skips the dead slot cleanly. */
    if (sig == GC_SIG_SUSPEND && e[3] == 0) {
      ((volatile uint8_t *)e)[32] |= 1u;  // GC_thread->flags |= FINISHED
      __atomic_add_fetch(&g_gc_fail_lookup, 1, __ATOMIC_RELAXED);
    }
    return ESRCH;
  }

  if (sig == GC_SIG_RESTART) {
    memset(g_gc_saved_regs[slot], 0, sizeof(g_gc_saved_regs[slot]));
    if (__atomic_exchange_n(&g_pt_map[slot].paused, 0, __ATOMIC_ACQ_REL)) {
      svcSetThreadActivity(h, ThreadActivity_Runnable);
      __atomic_sub_fetch(&g_gc_paused_threads, 1, __ATOMIC_ACQ_REL);
    }
    int need_ack = *(volatile int *)(base + GC_RESTART_ACK_OFF);
    uint64_t cur = __atomic_load_n(&e[2], __ATOMIC_ACQUIRE);
    if (!(cur & 1ULL)) {
      __atomic_store_n(&e[2], cur | 1ULL, __ATOMIC_RELEASE);
      if (need_ack)
        sem_post_fake((void **)(base + GC_ACKSEM_OFF));
    }
    __atomic_add_fetch(&g_gc_restarts, 1, __ATOMIC_RELAXED);
    return 0;
  }

  /* GC_SIG_SUSPEND: pause target thread outside mmap/oc critical sections,
   * capture SP + live GPRs for conservative root scanning, and ack Boehm. */
  uint64_t sc = *(volatile uint64_t *)(base + GC_STOPCOUNT_OFF);
  uint64_t cur = __atomic_load_n(&e[2], __ATOMIC_ACQUIRE);
  if ((cur & ~1ULL) == sc && !(cur & 1ULL) && e[3] != 0) {
    /* Already stopped this cycle: GC_suspend_all increments n_live_threads on
     * return 0, so we must post ack_sem to keep sem_timedwait balanced. */
    sem_post_fake((void **)(base + GC_ACKSEM_OFF));
    return 0;
  }

  int paused_ok = 0;
  for (int tries = 0; tries < 2000; tries++) {
    Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
    if (R_FAILED(rc)) {
      if (e[3] == 0) ((volatile uint8_t *)e)[32] |= 1u;
      __atomic_add_fetch(&g_gc_fail_pause, 1, __ATOMIC_RELAXED);
      return ESRCH;                       // thread already exited
    }
    if (__atomic_load_n(&g_pt_map[slot].crit_depth, __ATOMIC_ACQUIRE) > 0 && tries < 1999) {
      svcSetThreadActivity(h, ThreadActivity_Runnable);
      svcSleepThread(50000ULL);           // 50 us: let mmap/oc lock finish
      continue;
    }
    paused_ok = 1;
    break;
  }
  if (!paused_ok) {
    if (e[3] == 0) ((volatile uint8_t *)e)[32] |= 1u;
    __atomic_add_fetch(&g_gc_fail_pause, 1, __ATOMIC_RELAXED);
    return ESRCH;
  }

  ThreadContext ctx;
  int ctx_ok = 0;
  for (int tries = 0; tries < 20; tries++) {
    memset(&ctx, 0, sizeof(ctx));
    if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h)) && ctx.sp >= 0x1000) {
      ctx_ok = 1;
      break;
    }
    svcSleepThread(50000ULL);
  }
  if (!ctx_ok) {
    /* Never leave a thread paused or with stack_ptr==0 (causes GC_abort). */
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (e[3] == 0) ((volatile uint8_t *)e)[32] |= 1u;
    __atomic_add_fetch(&g_gc_fail_ctx, 1, __ATOMIC_RELAXED);
    return ESRCH;
  }

  __atomic_store_n(&g_pt_map[slot].paused, 1, __ATOMIC_RELEASE);
  __atomic_add_fetch(&g_gc_paused_threads, 1, __ATOMIC_ACQ_REL);

  for (int r = 0; r < 29; r++)
    g_gc_saved_regs[slot][r] = ctx.cpu_gprs[r].x;
  g_gc_saved_regs[slot][29] = ctx.fp;
  g_gc_saved_regs[slot][30] = ctx.lr;
  g_gc_saved_regs[slot][31] = 0;
  e[3] = ctx.sp;                          // stop_info.stack_ptr = sp

  __atomic_store_n(&e[2], sc, __ATOMIC_RELEASE);
  sem_post_fake((void **)(base + GC_ACKSEM_OFF));
  __atomic_add_fetch(&g_gc_suspends, 1, __ATOMIC_RELAXED);
  return 0;
}

/* Diagnostic wrappers so guest abort()/exit()/_exit() or stderr writes
 * (including Boehm GC_abort messages) are always flushed to debug.log. */
extern void nx_log_caller_chain(const char *tag);

static ssize_t write_fake(int fd, const void *buf, size_t count) {
  if ((fd == 1 || fd == 2) && buf && count > 0) {
    if (!__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE)) {
      char tmp[512];
      size_t n = count < sizeof(tmp) - 1 ? count : sizeof(tmp) - 1;
      memcpy(tmp, buf, n);
      tmp[n] = '\0';
      debugPrintf("[guest fd=%d] %s%s", fd, tmp, (n > 0 && tmp[n - 1] == '\n') ? "" : "\n");
      debugFlush();
    }
    return (ssize_t)count;
  }
  return write(fd, buf, count);
}

static void abort_log(void) {
  void *ra = __builtin_return_address(0);
  if (__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE) == 0) {
    debugPrintf("!!! GUEST abort() called from %p (gc_fail: lookup=%lu pause=%lu ctx=%lu) !!!\n",
                ra, g_gc_fail_lookup, g_gc_fail_pause, g_gc_fail_ctx);
    nx_log_caller_chain("guest abort()");
    debugFlush();
  }
  abort();
}

static void exit_log(int status) {
  void *ra = __builtin_return_address(0);
  if (__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE) == 0) {
    debugPrintf("!!! GUEST exit(%d) called from %p !!!\n", status, ra);
    nx_log_caller_chain("guest exit()");
    debugFlush();
  }
  exit(status);
}

static void _exit_log(int status) {
  void *ra = __builtin_return_address(0);
  if (__atomic_load_n(&g_gc_paused_threads, __ATOMIC_ACQUIRE) == 0) {
    debugPrintf("!!! GUEST _exit(%d) called from %p !!!\n", status, ra);
    nx_log_caller_chain("guest _exit()");
    debugFlush();
  }
  _exit(status);
}

// process / ids — single-process sandbox
static int getuid_fake(void) { return 0; }
static void *getpwuid_fake(int uid) { (void)uid; return NULL; }
static int getpwuid_r_fake(int uid, void *pwd, char *buf, size_t buflen, void **result) {
  (void)uid; (void)pwd; (void)buf; (void)buflen; if (result) *result = NULL; return 0;
}
static int uname_fake(void *buf) {
  // struct utsname: 6 fixed-size char[] fields; bionic uses 65 bytes each
  if (buf) {
    char *u = buf;
    memset(u, 0, 65 * 6);
    snprintf(u + 65 * 0, 65, "Horizon");   // sysname
    snprintf(u + 65 * 1, 65, "Switch");    // nodename
    snprintf(u + 65 * 2, 65, "1.0");       // release
    snprintf(u + 65 * 3, 65, "1.0");       // version
    snprintf(u + 65 * 4, 65, "aarch64");   // machine
  }
  return 0;
}
static int gethostname_fake(char *name, size_t len) { if (name && len) snprintf(name, len, "Switch"); return 0; }

// fs -- report ~64 GB free so Unity's pre-extraction free-space check passes
// (a zeroed statfs reads as 0 free -> "Not enough storage space to install
// required resources."). bionic LP64 statfs64: f_type, f_bsize, f_blocks,
// f_bfree, f_bavail, f_files, f_ffree, f_fsid, f_namelen, f_frsize, ...
static int statfs64_fake(const char *path, void *buf) {
  (void)path;
  if (!buf) return 0;
  uint64_t *u = buf;
  memset(buf, 0, 120);
  u[1] = 0x1000;     // f_bsize  = 4096
  u[2] = 0x1000000;  // f_blocks = 16M blocks (64 GB)
  u[3] = 0x1000000;  // f_bfree
  u[4] = 0x1000000;  // f_bavail
  u[5] = 0x100000;   // f_files
  u[6] = 0x100000;   // f_ffree
  u[8] = 255;        // f_namelen
  u[9] = 0x1000;     // f_frsize = 4096
  debugPrintf("statfs64(%s) -> 64 GB free\n", path ? path : "(null)");
  return 0;
}
static int fnmatch_fake(const char *pat, const char *str, int flags) { (void)pat; (void)str; (void)flags; return 1; } // FNM_NOMATCH

// strings newlib may not export
static void *memrchr_fake(const void *s, int c, size_t n) {
  const unsigned char *p = (const unsigned char *)s + n;
  while (n--) { if (*--p == (unsigned char)c) return (void *)p; }
  return NULL;
}
static char *basename_fake(char *path) {
  if (!path || !*path) return ".";
  char *s = strrchr(path, '/');
  return s ? s + 1 : path;
}

// time
static int clock_nanosleep_fake(int clkid, int flags, const struct timespec *req, struct timespec *rem) {
  (void)clkid; (void)flags;
  return nanosleep(req, rem);
}

// BSD sockets / DNS: offline build, fail cleanly
static int sock_fail(void) { errno = ENOSYS; return -1; }

// DIAGNOSTIC: log what the game actually tries to reach, so we can tell whether
// it wants a server (and which) vs. is wedged in local-content logic. Still fail.
static int socket_log(int domain, int type, int protocol) {
  debugPrintf("NET: socket(dom=%d type=%d proto=%d) -> -1 (stubbed)\n", domain, type, protocol);
  errno = ENOSYS; return -1;
}
static int connect_log(int fd, const void *addr, unsigned len) {
  const unsigned char *a = addr;
  unsigned port = 0;
  if (a && len >= 8) port = ((unsigned)a[2] << 8) | a[3];
  debugPrintf("NET: connect(fd=%d, port=%u, ip=%u.%u.%u.%u, len=%u) -> -1 (stubbed)\n",
              fd, port, a && len>=8?a[4]:0, a && len>=8?a[5]:0, a && len>=8?a[6]:0, a && len>=8?a[7]:0, len);
  errno = ENOSYS; return -1;
}
static int getaddrinfo_log(const char *node, const char *service, const void *hints, void *res) {
  (void)hints; (void)res;
  debugPrintf("NET: getaddrinfo(host=\"%s\", svc=\"%s\") -> EAI_FAIL (stubbed)\n",
              node ? node : "(null)", service ? service : "(null)");
  return -2; // EAI_FAIL-ish
}
static void *gethostbyname_log(const char *name) {
  debugPrintf("NET: gethostbyname(\"%s\") -> null (stubbed)\n", name ? name : "(null)");
  return 0;
}
static const char *inet_ntop_fake(int af, const void *src, char *dst, unsigned int size) {
  (void)af; (void)src; if (dst && size) dst[0] = 0; return dst;
}
static int inet_pton_fake(int af, const char *src, void *dst) { (void)af; (void)src; (void)dst; return 0; }
static unsigned int inet_addr_fake(const char *cp) { (void)cp; return 0xFFFFFFFFu; } // INADDR_NONE
static const char *gai_strerror_fake(int e) { (void)e; return "unknown error"; }

static char *getenv_fake(const char *name) { return name ? getenv(name) : NULL; }
static int vprintf_fake(const char *fmt, va_list va) {
  char buf[1024];
  int r = vsnprintf(buf, sizeof(buf), fmt ? fmt : "", va);
  debugPrintf("%s", buf);
  return r;
}

// Interpose libunity's calls into the il2cpp runtime so we can see whether the
// managed runtime initializes and which metadata directory it's pointed at
// (the engine shows "Failed to load Il2CPP" if il2cpp_init fails). These forward
// to the real exports in libil2cpp.
extern so_module il2cpp_mod;
static int il2cpp_init_log(const char *name) {
  debugPrintf("=> il2cpp_init(\"%s\")\n", name ? name : "(null)");
  int (*fn)(const char *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_init");
  int r = fn ? fn(name) : -1;
  debugPrintf("<= il2cpp_init -> %d (fn=%p)\n", r, (void *)fn);
  return r;
}
static void il2cpp_set_data_dir_log(const char *dir) {
  debugPrintf("=> il2cpp_set_data_dir(\"%s\")\n", dir ? dir : "(null)");
  void (*fn)(const char *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_set_data_dir");
  if (fn) fn(dir);
}
static void il2cpp_set_config_dir_log(const char *dir) {
  debugPrintf("=> il2cpp_set_config_dir(\"%s\")\n", dir ? dir : "(null)");
  void (*fn)(const char *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_set_config_dir");
  if (fn) fn(dir);
}
static void il2cpp_set_config_utf16_log(const uint16_t *dir) {
  debugPrintf("=> il2cpp_set_config_utf16(...)\n");
  void (*fn)(const uint16_t *) = (void *)so_find_export_global(&il2cpp_mod, "il2cpp_set_config_utf16");
  if (fn) fn(dir);
}

// ---------------------------------------------------------------------------
// import table
// ---------------------------------------------------------------------------

DynLibFunction dynlib_functions[] = {
  // interpose the il2cpp runtime entry points (forward to libil2cpp; logged)
  { "il2cpp_init", (uintptr_t)&il2cpp_init_log },
  { "il2cpp_set_data_dir", (uintptr_t)&il2cpp_set_data_dir_log },
  { "il2cpp_set_config_dir", (uintptr_t)&il2cpp_set_config_dir_log },
  { "il2cpp_set_config_utf16", (uintptr_t)&il2cpp_set_config_utf16_log },
  { "__sF", (uintptr_t)&fake_sF },
  { "__cxa_atexit", (uintptr_t)&__cxa_atexit },
  { "__cxa_finalize", (uintptr_t)&ret0 },
  { "__cxa_thread_atexit_impl", (uintptr_t)&__cxa_thread_atexit_impl_fake },
  { "stderr", (uintptr_t)&stderr_fake },

  // --- Android logging ---
  { "__android_log_print", (uintptr_t)&__android_log_print },
  { "__android_log_write", (uintptr_t)&__android_log_write },
  { "__android_log_vprint", (uintptr_t)&__android_log_vprint },
  { "android_set_abort_message", (uintptr_t)&android_set_abort_message_fake },

  // --- AAsset (assets read from the SD game dir) ---
  { "AAssetManager_open", (uintptr_t)&AAssetManager_open_fake },
  { "AAssetManager_fromJava", (uintptr_t)&AAssetManager_fromJava_fake },
  { "AAsset_close", (uintptr_t)&AAsset_close_fake },
  { "AAsset_getLength64", (uintptr_t)&AAsset_getLength64_fake },
  { "AAsset_read", (uintptr_t)&AAsset_read_fake },
  { "AAsset_seek", (uintptr_t)&AAsset_seek_fake },
  { "AAsset_openFileDescriptor64", (uintptr_t)&AAsset_openFileDescriptor64_fake },

  // --- ANativeWindow -> libnx NWindow ---
  { "ANativeWindow_fromSurface", (uintptr_t)&ANativeWindow_fromSurface_fake },
  { "ANativeWindow_getWidth", (uintptr_t)&ANativeWindow_getWidth_fake },
  { "ANativeWindow_getHeight", (uintptr_t)&ANativeWindow_getHeight_fake },
  { "ANativeWindow_acquire", (uintptr_t)&ANativeWindow_acquire_fake },
  { "ANativeWindow_release", (uintptr_t)&ANativeWindow_release_fake },
  { "ANativeWindow_setBuffersGeometry", (uintptr_t)&ANativeWindow_setBuffersGeometry_fake },

  // --- ALooper / ASensor (stubbed) ---
  { "ALooper_prepare", (uintptr_t)&ALooper_prepare_fake },
  { "ALooper_forThread", (uintptr_t)&ALooper_forThread_fake },
  { "ALooper_acquire", (uintptr_t)&ALooper_acquire_fake },
  { "ALooper_release", (uintptr_t)&ALooper_release_fake },
  { "ALooper_pollAll", (uintptr_t)&ALooper_pollAll_fake },
  { "ALooper_wake", (uintptr_t)&ALooper_wake_fake },
  { "ASensorManager_getInstance", (uintptr_t)&ASensorManager_getInstance_fake },
  { "ASensorManager_getDefaultSensor", (uintptr_t)&ASensorManager_getDefaultSensor_fake },
  { "ASensorManager_getSensorList", (uintptr_t)&ASensorManager_getSensorList_fake },
  { "ASensorManager_createEventQueue", (uintptr_t)&ASensorManager_createEventQueue_fake },
  { "ASensorManager_destroyEventQueue", (uintptr_t)&ASensorManager_destroyEventQueue_fake },
  { "ASensorEventQueue_enableSensor", (uintptr_t)&ASensorEventQueue_enableSensor_fake },
  { "ASensorEventQueue_disableSensor", (uintptr_t)&ASensorEventQueue_disableSensor_fake },
  { "ASensorEventQueue_setEventRate", (uintptr_t)&ASensorEventQueue_setEventRate_fake },
  { "ASensorEventQueue_hasEvents", (uintptr_t)&ASensorEventQueue_hasEvents_fake },
  { "ASensorEventQueue_getEvents", (uintptr_t)&ASensorEventQueue_getEvents_fake },
  { "ASensor_getName", (uintptr_t)&ASensor_getName_fake },
  { "ASensor_getVendor", (uintptr_t)&ASensor_getVendor_fake },
  { "ASensor_getType", (uintptr_t)&ASensor_getType_fake },
  { "ASensor_getResolution", (uintptr_t)&ASensor_getResolution_fake },
  { "ASensor_getMinDelay", (uintptr_t)&ASensor_getMinDelay_fake },

  // --- dynamic linker over our so_modules ---
  { "dlopen", (uintptr_t)&dlopen_fake },
  { "dlclose", (uintptr_t)&dlclose_fake },
  { "dlsym", (uintptr_t)&dlsym_fake },
  { "dladdr", (uintptr_t)&dladdr_fake },
  { "dlerror", (uintptr_t)&dlerror_fake },
  { "dl_iterate_phdr", (uintptr_t)&so_dl_iterate_phdr },

  // --- EGL (switch-mesa) ---
  { "eglGetProcAddress", (uintptr_t)&eglGetProcAddress_passthrough },
  { "eglGetDisplay", (uintptr_t)&eglGetDisplay_log },
  { "eglInitialize", (uintptr_t)&eglInitialize_log },
  { "eglTerminate", (uintptr_t)&eglTerminate },
  { "eglQueryString", (uintptr_t)&eglQueryString },
  { "eglChooseConfig", (uintptr_t)&eglChooseConfig_log },
  { "eglGetConfigAttrib", (uintptr_t)&eglGetConfigAttrib },
  { "eglCreateContext", (uintptr_t)&eglCreateContext_log },
  { "eglDestroyContext", (uintptr_t)&eglDestroyContext_log },
  { "eglCreateWindowSurface", (uintptr_t)&eglCreateWindowSurface_log },
  { "eglCreatePbufferSurface", (uintptr_t)&eglCreatePbufferSurface },
  { "eglDestroySurface", (uintptr_t)&eglDestroySurface_log },
  { "eglMakeCurrent", (uintptr_t)&eglMakeCurrent_log },
  { "eglSwapBuffers", (uintptr_t)&eglSwapBuffers_log },
  { "eglSwapInterval", (uintptr_t)&eglSwapInterval },
  { "eglGetError", (uintptr_t)&eglGetError },
  { "eglGetCurrentContext", (uintptr_t)&eglGetCurrentContext },
  { "eglGetCurrentSurface", (uintptr_t)&eglGetCurrentSurface },
  { "eglQuerySurface", (uintptr_t)&eglQuerySurface_fix }, // THE FIX: 0x0 mesa report -> real screen size
  { "eglSurfaceAttrib", (uintptr_t)&eglSurfaceAttrib },

  // --- GLES2/3 (the small statically-linked set; rest via eglGetProcAddress) ---
#if XDIVE_USE_GLD
  { "glViewport", (uintptr_t)&gl_Viewport_log },
  { "glDrawArrays", (uintptr_t)&gl_DrawArrays_log },
  { "glDrawElements", (uintptr_t)&gl_DrawElements_log },
  { "glDrawArraysInstanced", (uintptr_t)&gl_DrawArraysInstanced_log },
  { "glDrawElementsInstanced", (uintptr_t)&gl_DrawElementsInstanced_log },
  { "glUseProgram", (uintptr_t)&gl_UseProgram_diag },
  { "glBindBuffer", (uintptr_t)&gl_BindBuffer_diag },
  { "glBindVertexArray", (uintptr_t)&gl_BindVertexArray_diag },
  { "glBufferData", (uintptr_t)&gl_BufferData_diag },
  { "glBufferSubData", (uintptr_t)&gl_BufferSubData_diag },
  { "glMapBufferRange", (uintptr_t)&gl_MapBufferRange_safe },
  { "glFlushMappedBufferRange", (uintptr_t)&gl_FlushMappedBufferRange_safe },
  { "glUnmapBuffer", (uintptr_t)&gl_UnmapBuffer_safe },
  { "glDeleteBuffers", (uintptr_t)&gl_DeleteBuffers_diag },
  { "glGenBuffers", (uintptr_t)&gl_GenBuffers_diag },
#elif XDIVE_MESA20_SAFE_STAGE
  { "glViewport", (uintptr_t)&gl_Viewport_log },
  { "glDrawArrays", (uintptr_t)&gl_DrawArrays_log },
  { "glDrawElements", (uintptr_t)&gl_DrawElements_log },
  { "glDrawArraysInstanced", (uintptr_t)&gl_DrawArraysInstanced_log },
  { "glDrawElementsInstanced", (uintptr_t)&gl_DrawElementsInstanced_log },
  { "glUseProgram", (uintptr_t)&glUseProgram },
  { "glBindBuffer", (uintptr_t)&gl_BindBuffer_m20 },
  { "glBindBufferBase", (uintptr_t)&gl_BindBufferBase_m20 },
  { "glBindBufferRange", (uintptr_t)&gl_BindBufferRange_m20 },
  { "glBindVertexArray", (uintptr_t)&gl_BindVertexArray_m20 },
  { "glDeleteVertexArrays", (uintptr_t)&gl_DeleteVertexArrays_m20 },
  { "glBufferData", (uintptr_t)&gl_BufferData_m20 },
  { "glBufferSubData", (uintptr_t)&glBufferSubData },
  { "glMapBufferRange", (uintptr_t)&gl_MapBufferRange_m20 },
  { "glFlushMappedBufferRange", (uintptr_t)&gl_FlushMappedBufferRange_m20 },
  { "glUnmapBuffer", (uintptr_t)&gl_UnmapBuffer_m20 },
  { "glDeleteBuffers", (uintptr_t)&gl_DeleteBuffers_m20 },
  { "glGenBuffers", (uintptr_t)&glGenBuffers },
#else
  { "glViewport", (uintptr_t)&gl_Viewport_log },
  { "glDrawArrays", (uintptr_t)&gl_DrawArrays_log },
  { "glDrawElements", (uintptr_t)&gl_DrawElements_log },
  { "glDrawArraysInstanced", (uintptr_t)&gl_DrawArraysInstanced_log },
  { "glDrawElementsInstanced", (uintptr_t)&gl_DrawElementsInstanced_log },
  { "glUseProgram", (uintptr_t)&glUseProgram },
  { "glBindBuffer", (uintptr_t)&glBindBuffer },
  { "glBindVertexArray", (uintptr_t)&glBindVertexArray },
  { "glBufferData", (uintptr_t)&glBufferData },
  { "glBufferSubData", (uintptr_t)&glBufferSubData },
  { "glMapBufferRange", (uintptr_t)&glMapBufferRange },
  { "glFlushMappedBufferRange", (uintptr_t)&glFlushMappedBufferRange },
  { "glUnmapBuffer", (uintptr_t)&glUnmapBuffer },
  { "glDeleteBuffers", (uintptr_t)&glDeleteBuffers },
  { "glGenBuffers", (uintptr_t)&glGenBuffers },
#endif
  { "glActiveTexture", (uintptr_t)&glActiveTexture },
  { "glBindTexture", (uintptr_t)&glBindTexture },
  { "glDeleteTextures", (uintptr_t)&glDeleteTextures },
  { "glGenTextures", (uintptr_t)&glGenTextures },
  { "glGetError", (uintptr_t)&glGetError },
  { "glGetIntegerv", (uintptr_t)&glGetIntegerv },
  { "glGetString", (uintptr_t)&glGetString_log },
  { "glGetStringi", (uintptr_t)&glGetStringi }, // GLES3 extension enumeration
  { "glGetTexParameteriv", (uintptr_t)&glGetTexParameteriv },
  { "glTexImage2D", (uintptr_t)&glTexImage2D },
  { "glTexParameterf", (uintptr_t)&glTexParameterf },
  { "glTexParameteri", (uintptr_t)&glTexParameteri },
  { "glTexSubImage2D", (uintptr_t)&glTexSubImage2D },

  // --- OpenSL ES (audio stage; unsupported for now) ---
  { "slCreateEngine", (uintptr_t)&slCreateEngine_fake },
  { "SL_IID_ENGINE", (uintptr_t)&fake_SL_IID_ENGINE },
  { "SL_IID_PLAY", (uintptr_t)&fake_SL_IID_PLAY },
  { "SL_IID_RECORD", (uintptr_t)&fake_SL_IID_RECORD },
  { "SL_IID_VOLUME", (uintptr_t)&fake_SL_IID_VOLUME },
  { "SL_IID_BUFFERQUEUE", (uintptr_t)&fake_SL_IID_BUFFERQUEUE },
  { "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", (uintptr_t)&fake_SL_IID_ANDROIDSIMPLEBUFFERQUEUE },
  { "SL_IID_ANDROIDCONFIGURATION", (uintptr_t)&fake_SL_IID_ANDROIDCONFIGURATION },

  // --- pthread (pointer-indirection wrappers for bionic struct sizes) ---
  { "pthread_key_create", (uintptr_t)&pthread_key_create_nx },
  { "pthread_key_delete", (uintptr_t)&pthread_key_delete_nx },
  { "pthread_getspecific", (uintptr_t)&pthread_getspecific_nx },
  { "pthread_setspecific", (uintptr_t)&pthread_setspecific_nx },
  { "pthread_cond_broadcast", (uintptr_t)&pthread_cond_broadcast_fake },
  { "pthread_cond_destroy", (uintptr_t)&pthread_cond_destroy_fake },
  { "pthread_cond_init", (uintptr_t)&pthread_cond_init_fake },
  { "pthread_cond_signal", (uintptr_t)&pthread_cond_signal_fake },
  { "pthread_cond_timedwait", (uintptr_t)&pthread_cond_timedwait_fake },
  { "pthread_cond_wait", (uintptr_t)&pthread_cond_wait_fake },
  { "pthread_create", (uintptr_t)&pthread_create_fake },
  { "pthread_join", (uintptr_t)&pthread_join_fake },
  { "pthread_detach", (uintptr_t)&pthread_detach },
  { "pthread_self", (uintptr_t)&pthread_self },
  { "pthread_equal", (uintptr_t)&pthread_equal },
  { "pthread_exit", (uintptr_t)&pthread_exit },
  { "pthread_getschedparam", (uintptr_t)&ret0 },
  { "pthread_setschedparam", (uintptr_t)&ret0 },
  { "pthread_setname_np", (uintptr_t)&ret0 },
  { "pthread_sigmask", (uintptr_t)&ret0 },
  { "pthread_kill", (uintptr_t)&pthread_kill_fake },
  { "pthread_atfork", (uintptr_t)&ret0 },
  { "pthread_getattr_np", (uintptr_t)&pthread_getattr_np_fake },
  { "pthread_attr_init", (uintptr_t)&ret0 },
  { "pthread_attr_destroy", (uintptr_t)&ret0 },
  { "pthread_attr_setdetachstate", (uintptr_t)&ret0 },
  { "pthread_attr_setschedparam", (uintptr_t)&ret0 },
  { "pthread_attr_setschedpolicy", (uintptr_t)&ret0 },
  { "pthread_attr_setstacksize", (uintptr_t)&ret0 },
  { "pthread_attr_getstack", (uintptr_t)&pthread_attr_getstack_fake },
  { "pthread_attr_getstacksize", (uintptr_t)&pthread_attr_getstacksize_fake },
  { "pthread_attr_getschedparam", (uintptr_t)&pthread_attr_getschedparam_fake },
  { "pthread_mutexattr_init", (uintptr_t)&pthread_mutexattr_init_fake },
  { "pthread_mutexattr_settype", (uintptr_t)&pthread_mutexattr_settype_fake },
  { "pthread_mutexattr_destroy", (uintptr_t)&ret0 },
  { "pthread_mutex_destroy", (uintptr_t)&pthread_mutex_destroy_fake },
  { "pthread_mutex_init", (uintptr_t)&pthread_mutex_init_fake },
  { "pthread_mutex_lock", (uintptr_t)&pthread_mutex_lock_fake },
  { "pthread_mutex_trylock", (uintptr_t)&pthread_mutex_trylock_fake },
  { "pthread_mutex_unlock", (uintptr_t)&pthread_mutex_unlock_fake },
  { "pthread_once", (uintptr_t)&pthread_once_fake },
  { "pthread_condattr_init", (uintptr_t)&ret0 },
  { "pthread_condattr_destroy", (uintptr_t)&ret0 },
  { "pthread_condattr_setclock", (uintptr_t)&ret0 },
  { "pthread_rwlock_rdlock", (uintptr_t)&pthread_rwlock_rdlock_fake },
  { "pthread_rwlock_wrlock", (uintptr_t)&pthread_rwlock_wrlock_fake },
  { "pthread_rwlock_unlock", (uintptr_t)&pthread_rwlock_unlock_fake },

  { "sem_init", (uintptr_t)&sem_init_fake },
  { "sem_destroy", (uintptr_t)&sem_destroy_fake },
  { "sem_post", (uintptr_t)&sem_post_fake },
  { "sem_wait", (uintptr_t)&sem_wait_fake },
  { "sem_trywait", (uintptr_t)&sem_trywait_fake },
  { "sem_timedwait", (uintptr_t)&sem_timedwait_fake },
  { "sem_getvalue", (uintptr_t)&sem_getvalue_fake },

  { "sched_yield", (uintptr_t)&sched_yield_fake },
  { "sched_get_priority_min", (uintptr_t)&retm1 },
  { "sched_get_priority_max", (uintptr_t)&sched_get_priority_max_fake },
  { "sched_setaffinity", (uintptr_t)&sched_setaffinity_fake },
  { "sched_getaffinity", (uintptr_t)&sched_getaffinity_fake },

  // --- memory ---
  { "malloc", (uintptr_t)&malloc },
  { "calloc", (uintptr_t)&calloc },
  { "realloc", (uintptr_t)&realloc },
  { "free", (uintptr_t)&free },
  { "memalign", (uintptr_t)&memalign },
  { "posix_memalign", (uintptr_t)&posix_memalign_fake },
  { "valloc", (uintptr_t)&valloc },
  { "malloc_usable_size", (uintptr_t)&malloc_usable_size },
  { "mmap", (uintptr_t)&mmap64_fake },
  { "mmap64", (uintptr_t)&mmap64_fake },
  { "munmap", (uintptr_t)&munmap_fake },
  { "mprotect", (uintptr_t)&mprotect_fake },
  { "madvise", (uintptr_t)&madvise_fake },
  { "getpagesize", (uintptr_t)&getpagesize_fake },

  // --- fortify wrappers ---
  { "__memcpy_chk", (uintptr_t)&__memcpy_chk_fake },
  { "__memmove_chk", (uintptr_t)&__memmove_chk_fake },
  { "__strcat_chk", (uintptr_t)&__strcat_chk_fake },
  { "__strchr_chk", (uintptr_t)&__strchr_chk_fake },
  { "__strcpy_chk", (uintptr_t)&__strcpy_chk_fake },
  { "__strlen_chk", (uintptr_t)&__strlen_chk_fake },
  { "__strncat_chk", (uintptr_t)&__strncat_chk_fake },
  { "__strncpy_chk", (uintptr_t)&__strncpy_chk_fake },
  { "__strncpy_chk2", (uintptr_t)&__strncpy_chk2_fake },
  { "__vsnprintf_chk", (uintptr_t)&__vsnprintf_chk_fake },
  { "__vsprintf_chk", (uintptr_t)&__vsprintf_chk_fake },
  { "__read_chk", (uintptr_t)&__read_chk },
  { "__write_chk", (uintptr_t)&__write_chk },
  { "__FD_SET_chk", (uintptr_t)&__FD_SET_chk_fake },
  { "__FD_ISSET_chk", (uintptr_t)&__FD_ISSET_chk_fake },

  // --- misc bionic / syscalls ---
  { "__errno", (uintptr_t)&__errno },
  { "__stack_chk_fail", (uintptr_t)&__stack_chk_fail },
  { "__stack_chk_guard", (uintptr_t)&__stack_chk_guard_fake },
  { "_ctype_", (uintptr_t)&__ctype_ },
  { "__ctype_get_mb_cur_max", (uintptr_t)&__ctype_get_mb_cur_max_fake },
  { "__register_atfork", (uintptr_t)&__register_atfork_fake },
  { "__system_property_get", (uintptr_t)&__system_property_get_fake },
  { "__system_property_find", (uintptr_t)&__system_property_find_fake },
  { "__system_property_read", (uintptr_t)&__system_property_read_fake },
  { "__assert2", (uintptr_t)&__assert2 },
  { "getauxval", (uintptr_t)&getauxval_fake },
  { "gettid", (uintptr_t)&gettid_fake2 },
  { "getpid", (uintptr_t)&getpid_fake },
  { "syscall", (uintptr_t)&syscall_fake },
  { "prctl", (uintptr_t)&prctl_fake },
  { "abort", (uintptr_t)&abort_log },
  { "exit", (uintptr_t)&exit_log },
  { "raise", (uintptr_t)&retm1 },
  { "getenv", (uintptr_t)&getenv_fake },
  { "setenv", (uintptr_t)&setenv },

  // --- math ---
  { "acos", (uintptr_t)&acos }, { "acosf", (uintptr_t)&acosf },
  { "asin", (uintptr_t)&asin }, { "asinf", (uintptr_t)&asinf },
  { "atan", (uintptr_t)&atan }, { "atanf", (uintptr_t)&atanf },
  { "atan2", (uintptr_t)&atan2 }, { "atan2f", (uintptr_t)&atan2f },
  { "cos", (uintptr_t)&cos }, { "cosf", (uintptr_t)&cosf },
  { "cosh", (uintptr_t)&cosh }, { "coshf", (uintptr_t)&coshf },
  { "sin", (uintptr_t)&sin }, { "sinf", (uintptr_t)&sinf },
  { "sinh", (uintptr_t)&sinh }, { "sinhf", (uintptr_t)&sinhf },
  { "tan", (uintptr_t)&tan }, { "tanf", (uintptr_t)&tanf },
  { "tanh", (uintptr_t)&tanh }, { "tanhf", (uintptr_t)&tanhf },
  { "exp", (uintptr_t)&exp }, { "expf", (uintptr_t)&expf },
  { "exp2", (uintptr_t)&exp2 }, { "exp2f", (uintptr_t)&exp2f },
  { "log", (uintptr_t)&log }, { "logf", (uintptr_t)&logf },
  { "log2", (uintptr_t)&log2 }, { "log2f", (uintptr_t)&log2f },
  { "log10", (uintptr_t)&log10 }, { "log10f", (uintptr_t)&log10f },
  { "pow", (uintptr_t)&pow }, { "powf", (uintptr_t)&powf },
  { "sqrt", (uintptr_t)&sqrt }, { "sqrtf", (uintptr_t)&sqrtf },
  { "cbrt", (uintptr_t)&cbrt }, { "cbrtf", (uintptr_t)&cbrtf },
  { "floor", (uintptr_t)&floor }, { "floorf", (uintptr_t)&floorf },
  { "ceil", (uintptr_t)&ceil }, { "ceilf", (uintptr_t)&ceilf },
  { "round", (uintptr_t)&round }, { "roundf", (uintptr_t)&roundf },
  { "trunc", (uintptr_t)&trunc }, { "truncf", (uintptr_t)&truncf },
  { "fmod", (uintptr_t)&fmod }, { "fmodf", (uintptr_t)&fmodf },
  { "fabs", (uintptr_t)&fabs }, { "fabsf", (uintptr_t)&fabsf },
  { "frexp", (uintptr_t)&frexp }, { "frexpf", (uintptr_t)&frexpf },
  { "ldexp", (uintptr_t)&ldexp }, { "ldexpf", (uintptr_t)&ldexpf },
  { "modf", (uintptr_t)&modf }, { "modff", (uintptr_t)&modff },
  { "hypot", (uintptr_t)&hypot }, { "hypotf", (uintptr_t)&hypotf },
  { "sincos", (uintptr_t)&sincos_fake2 }, { "sincosf", (uintptr_t)&sincosf_fake2 },

  // --- stdio ---
  { "fopen", (uintptr_t)&fopen_fake },
  { "fclose", (uintptr_t)&fclose_fake },
  { "fdopen", (uintptr_t)&fdopen },
  { "fflush", (uintptr_t)&fflush_fake },
  { "fread", (uintptr_t)&fread_fake },
  { "fwrite", (uintptr_t)&fwrite_fake },
  { "fseek", (uintptr_t)&fseek_fake },
  { "fseeko", (uintptr_t)&fseeko },
  { "ftell", (uintptr_t)&ftell },
  { "ftello", (uintptr_t)&ftello },
  { "fgetc", (uintptr_t)&fgetc },
  { "fgets", (uintptr_t)&fgets },
  { "fputc", (uintptr_t)&fputc_fake },
  { "fputs", (uintptr_t)&fputs_fake },
  { "fprintf", (uintptr_t)&fprintf_fake },
  { "vfprintf", (uintptr_t)&vfprintf_fake },
  { "fstat", (uintptr_t)&fstat_fake },
  { "ferror", (uintptr_t)&ferror_fake },
  { "feof", (uintptr_t)&feof },
  { "fileno", (uintptr_t)&fileno_fake },
  { "ftruncate", (uintptr_t)&ftruncate },
  { "setvbuf", (uintptr_t)&setvbuf },
  { "setbuf", (uintptr_t)&setbuf_fake },
  { "getc", (uintptr_t)&getc_fake },
  { "ungetc", (uintptr_t)&ungetc_fake },
  { "clearerr", (uintptr_t)&clearerr },
  { "rewind", (uintptr_t)&rewind },
  { "remove", (uintptr_t)&remove_fake },
  { "puts", (uintptr_t)&puts },
  { "putchar", (uintptr_t)&putchar },
  { "printf", (uintptr_t)&debugPrintf },
  { "snprintf", (uintptr_t)&snprintf },
  { "sprintf", (uintptr_t)&sprintf },
  { "vsnprintf", (uintptr_t)&vsnprintf },
  { "vsprintf", (uintptr_t)&vsprintf },
  { "vasprintf", (uintptr_t)&vasprintf },
  { "asprintf", (uintptr_t)&asprintf },
  { "sscanf", (uintptr_t)&sscanf },
  { "vsscanf", (uintptr_t)&vsscanf },

  // --- fs / posix io ---
  { "open", (uintptr_t)&open_fake },
  { "openat", (uintptr_t)&openat_fake },
  { "close", (uintptr_t)&close_fake },
  { "read", (uintptr_t)&read_fake },
  { "write", (uintptr_t)&write_fake },
  { "lseek", (uintptr_t)&lseek_fake },
  { "lseek64", (uintptr_t)&lseek_fake },
  { "stat", (uintptr_t)&stat_fake },
  { "lstat", (uintptr_t)&lstat_fake },
  { "fstat", (uintptr_t)&fstat_fake },
  { "access", (uintptr_t)&access_fake },
  { "mkdir", (uintptr_t)&mkdir_fake },
  { "rmdir", (uintptr_t)&rmdir_fake },
  { "rename", (uintptr_t)&rename_fake },
  { "unlink", (uintptr_t)&unlink_fake },
  { "unlinkat", (uintptr_t)&unlinkat_fake },
  { "chdir", (uintptr_t)&chdir },
  { "getcwd", (uintptr_t)&getcwd },
  { "realpath", (uintptr_t)&realpath_fake },
  { "readlink", (uintptr_t)&readlink_fake },
  { "fcntl", (uintptr_t)&ret0 },
  { "ioctl", (uintptr_t)&retm1 },
  { "dup", (uintptr_t)&dup },
  { "dup2", (uintptr_t)&dup2 },
  { "pipe", (uintptr_t)&pipe_fake },
  { "isatty", (uintptr_t)&isatty },
  { "statvfs", (uintptr_t)&statvfs_fake },
  { "sysconf", (uintptr_t)&sysconf_fake },
  { "pathconf", (uintptr_t)&pathconf_fake },
  { "opendir", (uintptr_t)&opendir_fake },
  { "closedir", (uintptr_t)&closedir_fake },
  { "readdir", (uintptr_t)&readdir_fake },
  { "readdir64", (uintptr_t)&readdir_fake },

  // --- networking stubs (revisited if the game actually needs it) ---
  { "socket", (uintptr_t)&socket_log }, // log (was retm1); shadows the later entry, so keep in sync
  { "socketpair", (uintptr_t)&socketpair_fake },
  { "poll", (uintptr_t)&retm1 },
  { "select", (uintptr_t)&retm1 },

  // --- time ---
  { "clock_gettime", (uintptr_t)&clock_gettime },
  { "gettimeofday", (uintptr_t)&gettimeofday },
  { "time", (uintptr_t)&time },
  { "mktime", (uintptr_t)&mktime },
  { "localtime", (uintptr_t)&localtime },
  { "localtime_r", (uintptr_t)&localtime_r },
  { "gmtime", (uintptr_t)&gmtime },
  { "gmtime_r", (uintptr_t)&gmtime_r },
  { "asctime", (uintptr_t)&asctime },
  { "strftime", (uintptr_t)&strftime },
  { "nanosleep", (uintptr_t)&nanosleep },
  { "usleep", (uintptr_t)&usleep },
  { "sleep", (uintptr_t)&sleep },

  // --- string / ctype ---
  { "memcmp", (uintptr_t)&memcmp },
  { "memcpy", (uintptr_t)&memcpy },
  { "memmove", (uintptr_t)&memmove },
  { "memset", (uintptr_t)&memset },
  { "memchr", (uintptr_t)&memchr },
  { "strcasecmp", (uintptr_t)&strcasecmp },
  { "strncasecmp", (uintptr_t)&strncasecmp },
  { "strcat", (uintptr_t)&strcat },
  { "strncat", (uintptr_t)&strncat },
  { "strchr", (uintptr_t)&strchr },
  { "strrchr", (uintptr_t)&strrchr },
  { "strcmp", (uintptr_t)&strcmp },
  { "strncmp", (uintptr_t)&strncmp },
  { "strcpy", (uintptr_t)&strcpy },
  { "strncpy", (uintptr_t)&strncpy },
  { "stpcpy", (uintptr_t)&stpcpy },
  { "strdup", (uintptr_t)&strdup },
  { "strndup", (uintptr_t)&strndup },
  { "strlen", (uintptr_t)&strlen },
  { "strnlen", (uintptr_t)&strnlen },
  { "strstr", (uintptr_t)&strstr },
  { "strpbrk", (uintptr_t)&strpbrk },
  { "strerror", (uintptr_t)&strerror },
  { "strerror_r", (uintptr_t)&strerror_r_fake },
  { "strtok", (uintptr_t)&strtok },
  { "strtok_r", (uintptr_t)&strtok_r },
  { "strtol", (uintptr_t)&strtol },
  { "strtoul", (uintptr_t)&strtoul },
  { "strtoll", (uintptr_t)&strtoll },
  { "strtoull", (uintptr_t)&strtoull },
  { "strtod", (uintptr_t)&strtod },
  { "strtof", (uintptr_t)&strtof },
  { "atoi", (uintptr_t)&atoi },
  { "atol", (uintptr_t)&atol },
  { "atof", (uintptr_t)&atof },
  { "isalpha", (uintptr_t)&isalpha },
  { "isdigit", (uintptr_t)&isdigit },
  { "isalnum", (uintptr_t)&isalnum },
  { "isspace", (uintptr_t)&isspace },
  { "isupper", (uintptr_t)&isupper },
  { "tolower", (uintptr_t)&tolower },
  { "toupper", (uintptr_t)&toupper },
  { "qsort", (uintptr_t)&qsort },
  { "bsearch", (uintptr_t)&bsearch },
  { "srand", (uintptr_t)&srand },
  { "rand", (uintptr_t)&rand },

  // --- wide char / locale (C locale) ---
  { "setlocale", (uintptr_t)&setlocale },
  { "localeconv", (uintptr_t)&localeconv },
  { "newlocale", (uintptr_t)&newlocale_fake },
  { "freelocale", (uintptr_t)&freelocale_fake },
  { "uselocale", (uintptr_t)&uselocale_fake },
  { "wcslen", (uintptr_t)&wcslen },
  { "wcscmp", (uintptr_t)&wcscmp },
  { "wcscpy", (uintptr_t)&wcscpy },
  { "wmemcmp", (uintptr_t)&wmemcmp },
  { "wmemcpy", (uintptr_t)&wmemcpy },
  { "wmemset", (uintptr_t)&wmemset },
  { "wmemchr", (uintptr_t)&wmemchr },
  { "wmemmove", (uintptr_t)&wmemmove },
  { "btowc", (uintptr_t)&btowc },
  { "wctob", (uintptr_t)&wctob },
  { "mbrtowc", (uintptr_t)&mbrtowc },
  { "wcrtomb", (uintptr_t)&wcrtomb },
  { "mbtowc", (uintptr_t)&mbtowc },

  { "setjmp", (uintptr_t)&setjmp },
  { "longjmp", (uintptr_t)&longjmp },

  // --- ctype (newlib) ---
  { "islower", (uintptr_t)&islower },
  { "isxdigit", (uintptr_t)&isxdigit },
  { "iscntrl", (uintptr_t)&iscntrl },
  { "isprint", (uintptr_t)&isprint },
  { "ispunct", (uintptr_t)&ispunct },
  { "isblank", (uintptr_t)&isblank },
  { "isgraph", (uintptr_t)&isgraph },

  // --- wide ctype (newlib) ---
  { "iswlower", (uintptr_t)&iswlower },
  { "iswupper", (uintptr_t)&iswupper },
  { "iswalpha", (uintptr_t)&iswalpha },
  { "iswdigit", (uintptr_t)&iswdigit },
  { "iswxdigit", (uintptr_t)&iswxdigit },
  { "iswblank", (uintptr_t)&iswblank },
  { "iswpunct", (uintptr_t)&iswpunct },
  { "iswcntrl", (uintptr_t)&iswcntrl },
  { "iswprint", (uintptr_t)&iswprint },
  { "iswspace", (uintptr_t)&iswspace },
  { "iswalnum", (uintptr_t)&iswalnum },
  { "towlower", (uintptr_t)&towlower },
  { "towupper", (uintptr_t)&towupper },
  { "iswctype", (uintptr_t)&iswctype },
  { "wctype", (uintptr_t)&wctype },

  // --- wide string / multibyte (newlib + libc_shim _l fakes) ---
  { "wcscoll", (uintptr_t)&wcscoll },
  { "wcsxfrm", (uintptr_t)&wcsxfrm },
  { "wcstol", (uintptr_t)&wcstol },
  { "wcstoul", (uintptr_t)&wcstoul },
  { "wcstoll", (uintptr_t)&wcstoll },
  { "wcstoull", (uintptr_t)&wcstoull },
  { "wcstod", (uintptr_t)&wcstod },
  { "wcstof", (uintptr_t)&wcstof },
  { "wcstold", (uintptr_t)&wcstold },
  { "swprintf", (uintptr_t)&swprintf },
  { "mbrlen", (uintptr_t)&mbrlen },
  { "mbsrtowcs", (uintptr_t)&mbsrtowcs },
  { "mbsnrtowcs", (uintptr_t)&mbsnrtowcs_fake },
  { "wcsnrtombs", (uintptr_t)&wcsnrtombs_fake },

  // --- locale-aware variants (C locale; libc_shim fakes) ---
  { "strcoll", (uintptr_t)&strcoll },
  { "strxfrm", (uintptr_t)&strxfrm },
  { "strcoll_l", (uintptr_t)&strcoll_l_fake },
  { "strxfrm_l", (uintptr_t)&strxfrm_l_fake },
  { "strtold", (uintptr_t)&strtold },
  { "strtold_l", (uintptr_t)&strtold_l_fake },
  { "strtoll_l", (uintptr_t)&strtoll_l_fake },
  { "strtoull_l", (uintptr_t)&strtoull_l_fake },
  { "wcscoll_l", (uintptr_t)&wcscoll_l_fake },
  { "wcsxfrm_l", (uintptr_t)&wcsxfrm_l_fake },

  // --- string extras ---
  { "strspn", (uintptr_t)&strspn },
  { "strcspn", (uintptr_t)&strcspn },
  { "memrchr", (uintptr_t)&memrchr_fake },
  { "strlcpy", (uintptr_t)&strlcpy },
  { "strlcat", (uintptr_t)&strlcat },
  { "basename", (uintptr_t)&basename_fake },

  // --- stdio extras ---
  { "fscanf", (uintptr_t)&fscanf },
  { "vprintf", (uintptr_t)&vprintf_fake },
  { "perror", (uintptr_t)&ret0 },

  // --- math extras (libm) ---
  { "nearbyint", (uintptr_t)&nearbyint },
  { "nearbyintf", (uintptr_t)&nearbyintf },
  { "remainder", (uintptr_t)&remainder },
  { "remainderf", (uintptr_t)&remainderf },
  { "scalbn", (uintptr_t)&scalbn },
  { "scalbnf", (uintptr_t)&scalbnf },
  { "logb", (uintptr_t)&logb },
  { "logbf", (uintptr_t)&logbf },
  { "lldiv", (uintptr_t)&lldiv },
  { "ldiv", (uintptr_t)&ldiv },
  { "div", (uintptr_t)&div },
  { "difftime", (uintptr_t)&difftime },

  // --- zlib (linked -lz) ---
  { "inflate", (uintptr_t)&inflate },
  { "inflateInit2_", (uintptr_t)&inflateInit2_ },
  { "inflateEnd", (uintptr_t)&inflateEnd },
  { "inflateReset", (uintptr_t)&inflateReset },
  { "crc32", (uintptr_t)&crc32 },
  { "adler32", (uintptr_t)&adler32 },

  // --- time extras ---
  { "clock", (uintptr_t)&clock },
  { "clock_getres", (uintptr_t)&clock_getres },
  { "clock_nanosleep", (uintptr_t)&clock_nanosleep_fake },

  // --- fs: 64-bit stat aliases + perms ---
  { "stat64", (uintptr_t)&stat_fake },
  { "fstat64", (uintptr_t)&fstat_fake },
  { "lstat64", (uintptr_t)&lstat_fake },
  { "statfs64", (uintptr_t)&statfs64_fake },
  { "truncate", (uintptr_t)&retm1 },
  { "chmod", (uintptr_t)&ret0 },
  { "fchmod", (uintptr_t)&ret0 },
  { "flock", (uintptr_t)&ret0 },
  { "utime", (uintptr_t)&ret0 },
  { "fnmatch", (uintptr_t)&fnmatch_fake },

  // --- terminal (no tty) ---
  { "tcflush", (uintptr_t)&ret0 },
  { "tcgetattr", (uintptr_t)&ret0 },
  { "tcsetattr", (uintptr_t)&ret0 },

  // --- process / signals (single-process; mostly no-ops) ---
  { "environ", (uintptr_t)&environ },
  { "_exit", (uintptr_t)&_exit_log },
  { "fork", (uintptr_t)&retm1 },
  { "waitpid", (uintptr_t)&retm1 },
  { "execl", (uintptr_t)&retm1 },
  { "kill", (uintptr_t)&ret0 },
  { "getuid", (uintptr_t)&getuid_fake },
  { "geteuid", (uintptr_t)&getuid_fake },
  { "setpriority", (uintptr_t)&ret0 },
  { "getpriority", (uintptr_t)&ret0 },
  { "getpwuid", (uintptr_t)&getpwuid_fake },
  { "getpwuid_r", (uintptr_t)&getpwuid_r_fake },
  { "uname", (uintptr_t)&uname_fake },
  { "gethostname", (uintptr_t)&gethostname_fake },
  { "unsetenv", (uintptr_t)&unsetenv },
  { "signal", (uintptr_t)&retnull },
  { "sigaction", (uintptr_t)&sigaction_fake },
  { "sigemptyset", (uintptr_t)&ret0 },
  { "sigfillset", (uintptr_t)&ret0 },
  { "sigaddset", (uintptr_t)&ret0 },
  { "sigdelset", (uintptr_t)&ret0 },
  { "sigsuspend", (uintptr_t)&retm1 },
  { "sigaltstack", (uintptr_t)&ret0 },

  // --- BSD sockets / DNS: offline build, fail cleanly ---
  { "socket", (uintptr_t)&socket_log },
  { "connect", (uintptr_t)&connect_log },
  { "bind", (uintptr_t)&sock_fail },
  { "listen", (uintptr_t)&sock_fail },
  { "accept", (uintptr_t)&sock_fail },
  { "send", (uintptr_t)&sock_fail },
  { "sendto", (uintptr_t)&sock_fail },
  { "sendmsg", (uintptr_t)&sock_fail },
  { "recv", (uintptr_t)&sock_fail },
  { "recvfrom", (uintptr_t)&sock_fail },
  { "recvmsg", (uintptr_t)&sock_fail },
  { "shutdown", (uintptr_t)&sock_fail },
  { "getsockname", (uintptr_t)&sock_fail },
  { "getpeername", (uintptr_t)&sock_fail },
  { "getsockopt", (uintptr_t)&sock_fail },
  { "setsockopt", (uintptr_t)&sock_fail },
  { "getaddrinfo", (uintptr_t)&getaddrinfo_log },
  { "freeaddrinfo", (uintptr_t)&ret0 },
  { "getnameinfo", (uintptr_t)&retm1 },
  { "gethostbyname", (uintptr_t)&gethostbyname_log },
  { "gethostbyaddr", (uintptr_t)&retnull },
  { "gai_strerror", (uintptr_t)&gai_strerror_fake },
  { "if_nametoindex", (uintptr_t)&ret0 },
  { "inet_ntop", (uintptr_t)&inet_ntop_fake },
  { "inet_pton", (uintptr_t)&inet_pton_fake },
  { "inet_addr", (uintptr_t)&inet_addr_fake },

  // --- syslog (no-op) ---
  { "openlog", (uintptr_t)&ret0 },
  { "closelog", (uintptr_t)&ret0 },
  { "syslog", (uintptr_t)&ret0 },
};

size_t dynlib_numfunctions = sizeof(dynlib_functions) / sizeof(*dynlib_functions);

// look up a symbol in the import table -- used by dlsym() for the libc/GLES/EGL
// shims the engine resolves dynamically (dlopen("libGLESv2.so") + dlsym).
uintptr_t dynlib_find_export(const char *name) {
  if (!name) return 0;
  for (size_t i = 0; i < dynlib_numfunctions; i++)
    if (dynlib_functions[i].symbol && !strcmp(dynlib_functions[i].symbol, name))
      return dynlib_functions[i].func;
  return 0;
}

void update_imports(void) {
  // hook points (filtering tweaks etc.) get wired here once we have a frame up
}
