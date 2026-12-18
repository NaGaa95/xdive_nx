/* libc_shim.c -- bionic-compatible libc wrappers for the 2.1.131 libs
 *
 * libGame.so and libc++_shared.so are linked against bionic. Where the
 * bionic and newlib ABIs differ (struct layouts, flag values, missing
 * functions) we provide converting wrappers here; everything that matches
 * is passed straight through from imports.c.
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
#include <math.h>
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <malloc.h>
#include <wchar.h>
#include <wctype.h>
#include <time.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "libc_shim.h"

// ---------------------------------------------------------------------------
// fortify (_chk) wrappers: ignore the object-size argument
// ---------------------------------------------------------------------------

void *__memcpy_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return memcpy(dst, src, n);
}

void *__memmove_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return memmove(dst, src, n);
}

char *__strcat_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen;
  return strcat(dst, src);
}

char *__strchr_chk_fake(const char *s, int c, size_t slen) {
  (void)slen;
  return strchr(s, c);
}

char *__strcpy_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen;
  return strcpy(dst, src);
}

size_t __strlen_chk_fake(const char *s, size_t slen) {
  (void)slen;
  return strlen(s);
}

char *__strncat_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return strncat(dst, src, n);
}

char *__strncpy_chk_fake(char *dst, const char *src, size_t n, size_t dstlen) {
  (void)dstlen;
  return strncpy(dst, src, n);
}

char *__strncpy_chk2_fake(char *dst, const char *src, size_t n, size_t dstlen, size_t srclen) {
  (void)dstlen; (void)srclen;
  return strncpy(dst, src, n);
}

int __vsnprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen;
  return vsnprintf(s, maxlen, fmt, va);
}

int __vsprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen;
  return vsprintf(s, fmt, va);
}

// ---------------------------------------------------------------------------
// misc bionic functions
// ---------------------------------------------------------------------------

int __system_property_get_fake(const char *name, char *value) {
  (void)name;
  value[0] = '\0';
  return 0;
}

unsigned long getauxval_fake(unsigned long type) {
  (void)type;
  return 0;
}

int gettid_fake(void) {
  u64 thread_id = 1;
  if (R_SUCCEEDED(svcGetThreadId(&thread_id, CUR_THREAD_HANDLE)) && thread_id)
    return (int)(thread_id & 0x7fffffff);
  return 1;
}

#define ARM64_SYS_GETTID            178
#define ARM64_SYS_FUTEX             98
#define ARM64_SYS_SCHED_SETAFFINITY 122
#define ARM64_SYS_GETRANDOM         278
#define ARM64_SYS_PROCESS_VM_READV  270

// newlib has no <sys/uio.h>; bionic's struct iovec is { void*; size_t }.
struct iovec { void *iov_base; size_t iov_len; };

// How many bytes from `addr` are mapped & readable, capped at `want`. Uses
// svcQueryMemory so we never fault probing an unmapped/guard page.
static size_t mem_readable_len(uintptr_t addr, size_t want) {
  size_t got = 0;
  while (got < want) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr + got))) break;
    if (mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) break;
    uintptr_t region_end = mi.addr + mi.size;
    if (region_end <= addr + got) break; // paranoia: no forward progress
    got += region_end - (addr + got);
  }
  return got > want ? want : got;
}

// process_vm_readv(pid, local_iov, liovcnt, remote_iov, riovcnt, flags):
// same-process safe scatter read used by Android's libunwindstack to walk the
// stack during a backtrace. We copy remote->local with svcQueryMemory bounds
// checks, returning the byte count actually transferred (partial-read semantics
// the unwinder already handles). Without this every native stack trace fails,
// so exceptions log with no usable trace.
static long process_vm_readv_impl(const struct iovec *local_iov, unsigned long liovcnt,
                                  const struct iovec *remote_iov, unsigned long riovcnt) {
  if (!local_iov || !remote_iov) { errno = EFAULT; return -1; }
  long total = 0;
  unsigned long li = 0; size_t loff = 0;
  for (unsigned long ri = 0; ri < riovcnt && li < liovcnt; ri++) {
    const uint8_t *src = (const uint8_t *)remote_iov[ri].iov_base;
    size_t rem = remote_iov[ri].iov_len;
    while (rem > 0 && li < liovcnt) {
      size_t dcap = local_iov[li].iov_len - loff;
      if (dcap == 0) { li++; loff = 0; continue; }
      size_t n = rem < dcap ? rem : dcap;
      size_t safe = mem_readable_len((uintptr_t)src, n);
      if (safe == 0) return total; // hit unreadable memory: stop, report progress
      memcpy((uint8_t *)local_iov[li].iov_base + loff, src, safe);
      total += safe; src += safe; rem -= safe; loff += safe;
      if (loff == local_iov[li].iov_len) { li++; loff = 0; }
      if (safe < n) return total; // unreadable boundary mid-segment
    }
  }
  return total;
}

// Futex emulation over the process-wide-key CondVar SVCs. Wait queues are
// hashed by address, but -- critically -- FUTEX_WAKE never takes the bucket
// mutex. The previous implementation could leave Unity's main thread blocked
// forever trying to acquire that mutex at 25%.
//
// A hash bucket is shared by unrelated futex words, so waking only `val`
// arbitrary bucket waiters is incorrect: with hundreds of bundle-loader
// threads it can wake a colliding job worker instead of the requested futex.
// Wake the whole bucket and let every caller re-check its own word. A sequence
// counter also closes the lock-free signal/check race. Finite waits are split
// into 16 ms recovery slices while retaining their original total deadline;
// infinite waits return after one slice as a legal spurious wakeup.
//
// This also avoids direct use of address-arbitration SVCs 0x34/0x35: that
// experiment produced an undefined-SVC exception under the title's homebrew
// permissions during asset loading.
#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_WAIT_BITSET   9
#define FUTEX_WAKE_BITSET   10
#define FUTEX_CMD_MASK       0x7f // strip FUTEX_PRIVATE_FLAG(128)/FUTEX_CLOCK_REALTIME(256)
#define FUTEX_CLOCK_REALTIME 0x100
#define FUTEX_BUCKETS        256
#define FUTEX_RECOVERY_NS    16000000ULL

static Mutex   futex_lock[FUTEX_BUCKETS];
static CondVar futex_cond[FUTEX_BUCKETS];
static uint32_t futex_seq[FUTEX_BUCKETS];

static int futex_relative_timeout(const struct timespec *to, int op, s64 *timeout_ns) {
  if (!to) {
    *timeout_ns = -1; // Horizon's infinite timeout
    return 0;
  }
  if (to->tv_sec < 0 || to->tv_nsec < 0 || to->tv_nsec >= 1000000000L) {
    errno = EINVAL;
    return -1;
  }

  // FUTEX_WAIT uses a relative duration. FUTEX_WAIT_BITSET instead receives an
  // absolute deadline, in CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME is set.
  s64 sec = (s64)to->tv_sec;
  s64 nsec = (s64)to->tv_nsec;
  if ((op & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET) {
    struct timespec now;
    const clockid_t clock_id = (op & FUTEX_CLOCK_REALTIME)
                             ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if (clock_gettime(clock_id, &now) != 0) return -1;
    sec -= (s64)now.tv_sec;
    nsec -= (s64)now.tv_nsec;
    if (nsec < 0) {
      --sec;
      nsec += 1000000000LL;
    }
    if (sec < 0) {
      *timeout_ns = 0;
      return 0;
    }
  }

  if ((u64)sec > ((u64)INT64_MAX - (u64)nsec) / 1000000000ULL)
    *timeout_ns = INT64_MAX;
  else
    *timeout_ns = sec * 1000000000LL + nsec;
  return 0;
}

static long futex_impl(volatile int32_t *uaddr, int op, int val, const struct timespec *to) {
  const int cmd = op & FUTEX_CMD_MASK;
  if (!uaddr) {
    errno = EFAULT;
    return -1;
  }
  if (((uintptr_t)uaddr & (sizeof(*uaddr) - 1)) != 0) {
    errno = EINVAL;
    return -1;
  }

  if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
    s64 timeout_ns;
    if (futex_relative_timeout(to, op, &timeout_ns) != 0) return -1;
    const unsigned h = (unsigned)(((uintptr_t)uaddr >> 4) & (FUTEX_BUCKETS - 1));
    s64 remaining_ns = timeout_ns;

    for (;;) {
      const uint32_t seq = __atomic_load_n(&futex_seq[h], __ATOMIC_ACQUIRE);
      mutexLock(&futex_lock[h]);
      if (*uaddr != val) {
        mutexUnlock(&futex_lock[h]);
        errno = EAGAIN;
        return -1;
      }

      const u64 wait_ns = remaining_ns < 0 || remaining_ns > (s64)FUTEX_RECOVERY_NS
                        ? FUTEX_RECOVERY_NS : (u64)remaining_ns;
      Result rc = condvarWaitTimeout(&futex_cond[h], &futex_lock[h], wait_ns);
      const int word_changed = (*uaddr != val);
      mutexUnlock(&futex_lock[h]);

      // A real signal, a hash-collision wake, a changed futex word, or a wake
      // that raced just before the SVC all count as a (possibly spurious) wake.
      if (R_SUCCEEDED(rc) || word_changed ||
          __atomic_load_n(&futex_seq[h], __ATOMIC_ACQUIRE) != seq)
        return 0;

      // Preserve a finite caller deadline across recovery slices. For an
      // infinite wait, expose the 16 ms expiry as a spurious wake so the caller
      // gets to re-check its higher-level predicate.
      if (remaining_ns < 0)
        return 0;
      if (remaining_ns <= (s64)wait_ns) {
        errno = 110; /* BIONIC ETIMEDOUT (newlib is 116; bionic/il2cpp checks 110) */
        return -1;
      }
      remaining_ns -= (s64)wait_ns;
    }
  }

  if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
    if (val <= 0) return 0;
    const unsigned h = (unsigned)(((uintptr_t)uaddr >> 4) & (FUTEX_BUCKETS - 1));
    // SignalProcessWideKey does not require ownership of the mutex. Never wait
    // for this bucket: that exact wait deadlocked Unity's engine thread in the
    // previous build. Wake ALL because this is a hashed queue; waking one can
    // select an unrelated colliding futex and strand the intended waiter.
    __atomic_add_fetch(&futex_seq[h], 1, __ATOMIC_RELEASE);
    condvarWakeAll(&futex_cond[h]);
    return val; // the Horizon SVC does not expose its exact wake count
  }

  errno = ENOSYS;
  return -1;
}

long syscall_fake(long number, ...) {
  switch (number) {
    case ARM64_SYS_GETTID:
      return gettid_fake();
    case ARM64_SYS_FUTEX: {
      va_list va; va_start(va, number);
      volatile int32_t *uaddr = va_arg(va, volatile int32_t *);
      const int op  = va_arg(va, int);
      const int val = va_arg(va, int);
      const struct timespec *to = va_arg(va, const struct timespec *);
      va_end(va);
      return futex_impl(uaddr, op, val, to);
    }
    case ARM64_SYS_SCHED_SETAFFINITY:
      return 0; // affinity hints are advisory; pretend success
    case ARM64_SYS_GETRANDOM: {
      // getrandom(buf, buflen, flags): fill from the Switch CSRNG. mono falls
      // back to this when /dev/urandom is unavailable; serve it so crypto works.
      va_list va; va_start(va, number);
      void *buf = va_arg(va, void *);
      size_t buflen = va_arg(va, size_t);
      va_end(va);
      if (buf && buflen) randomGet(buf, buflen);
      return (long)buflen;
    }
    case ARM64_SYS_PROCESS_VM_READV: {
      va_list va; va_start(va, number);
      (void)va_arg(va, long);                                   // pid (self)
      const struct iovec *liov = va_arg(va, const struct iovec *);
      unsigned long liovcnt = va_arg(va, unsigned long);
      const struct iovec *riov = va_arg(va, const struct iovec *);
      unsigned long riovcnt = va_arg(va, unsigned long);
      va_end(va);
      return process_vm_readv_impl(liov, liovcnt, riov, riovcnt);
    }
  }
  debugPrintf("libc: syscall(%ld) -> ENOSYS\n", number);
  errno = ENOSYS;
  return -1;
}

void sincosf_fake(float x, float *s, float *c) {
  *s = sinf(x);
  *c = cosf(x);
}

int sched_get_priority_max_fake(int policy) {
  (void)policy;
  return 0;
}

void android_set_abort_message_fake(const char *msg) {
  debugPrintf("abort message: %s\n", msg ? msg : "(null)");
}

size_t __ctype_get_mb_cur_max_fake(void) {
  return 1;
}

int __register_atfork_fake(void) {
  return 0;
}

int __cxa_thread_atexit_impl_fake(void (*fn)(void *), void *arg, void *dso) {
  // threads never exit cleanly in this port; leak instead of running dtors
  (void)fn; (void)arg; (void)dso;
  return 0;
}

// bionic sysconf constants
#define BIONIC_SC_PAGESIZE 39
#define BIONIC_SC_PAGE_SIZE 40
#define BIONIC_SC_NPROCESSORS_CONF 96
#define BIONIC_SC_NPROCESSORS_ONLN 97
#define BIONIC_SC_PHYS_PAGES 98

long sysconf_fake(int name) {
  switch (name) {
    case BIONIC_SC_PAGESIZE:
    case BIONIC_SC_PAGE_SIZE:
      return 0x1000;
    case BIONIC_SC_NPROCESSORS_CONF:
    case BIONIC_SC_NPROCESSORS_ONLN:
      return 3;
    case BIONIC_SC_PHYS_PAGES:
      // report ~3 GB, matching a typical mid-range Android device (and the
      // Switch's own RAM). Does not affect Unity's allocator block sizes.
      return (3ll * 1024 * 1024 * 1024) / 0x1000;
    default:
      debugPrintf("libc: sysconf(%d) -> -1\n", name);
      return -1;
  }
}

long pathconf_fake(const char *path, int name) {
  (void)path; (void)name;
  return -1;
}

// ---------------------------------------------------------------------------
// open() flag translation (bionic/linux -> newlib)
// ---------------------------------------------------------------------------

#define LINUX_O_CREAT  0100
#define LINUX_O_EXCL   0200
#define LINUX_O_TRUNC  01000
#define LINUX_O_APPEND 02000
#define LINUX_O_NONBLOCK 04000

static int convert_open_flags(int flags) {
  int out = flags & 3; // O_RDONLY/O_WRONLY/O_RDWR match
  if (flags & LINUX_O_CREAT)  out |= O_CREAT;
  if (flags & LINUX_O_EXCL)   out |= O_EXCL;
  if (flags & LINUX_O_TRUNC)  out |= O_TRUNC;
  if (flags & LINUX_O_APPEND) out |= O_APPEND;
  return out;
}

// Unity addresses its data with the in-APK layout "assets/bin/Data/..." but our
// extracted data lives at "bin/Data/..." (the "assets/" prefix is dropped when
// the APK is unpacked onto the SD). Strip a leading "assets/" so the engine's
// resource probes and directory enumeration (open(dir, O_DIRECTORY) under the
// hood of opendir) resolve to our files instead of failing -> "Not enough
// storage space to install required resources."
const char *redirect_assets(const char *path) {
  if (!path)
    return path;
  // StreamingAssets are read via UnityWebRequest. We make streamingAssetsPath return
  // "file:///switch/xdive" so libunity uses its local-file reader (not libcurl, which
  // rejects "sdmc:"); that reader open()s the URL's path part. Strip a leading
  // "file://" so "file:///switch/xdive/Android.manifest" -> "/switch/xdive/Android.manifest".
  if (!strncmp(path, "file://", 7))
    path += 7;
  // Unity treats our "sdmc:/..." persistentDataPath as RELATIVE (Android absolute
  // paths start with '/'), so it prepends its own data dir, yielding e.g.
  // "assets/bin/Data/sdmc:/switch/xdive/Unity/.../config". Recover the real path
  // by cutting to the embedded device prefix. Every fs wrapper routes through
  // here, so this fixes the mangled mkdir/fopen/open/stat paths uniformly.
  const char *dev = strstr(path, "sdmc:");
  if (dev && dev != path)
    return dev;
  // A bare absolute path into our data root (from the file:// reader, or any code that
  // dropped the device prefix) needs "sdmc:" for fsdev. Map "/switch/..." ->
  // "sdmc:/switch/...". Lock-free rotating pool: the result is consumed immediately by
  // the calling fopen/open, so a small ring is collision-free across worker threads
  // (can't use __thread -- the .so code repoints TPIDR_EL0 at a bionic TLS block).
  if (!strncmp(path, "/switch/", 8)) {
    static char pool[32][640];
    static volatile uint32_t idx;
    char *b = pool[__sync_fetch_and_add(&idx, 1) & 31];
    size_t n = strlen(path);
    if (n > sizeof(pool[0]) - 6)
      n = sizeof(pool[0]) - 6;
    b[0] = 's'; b[1] = 'd'; b[2] = 'm'; b[3] = 'c'; b[4] = ':';
    memcpy(b + 5, path, n);
    b[5 + n] = 0;
    return b;
  }
  if (!strncmp(path, "assets/", 7))
    return path + 7;
  return path;
}

// fsdev cannot open() a directory (always -1), but Unity open()s its resource
// directories to probe existence/type before enumerating them with opendir().
// Hand back a synthetic descriptor for an existing directory; fstat/close below
// recognize it (high fd range, won't collide with real fds). Lock-free slot
// claim since the engine loads assets from worker threads.
#define SYNTH_DIR_FD_BASE 0x40000000
#define MAX_SYNTH_DIRS 64
static volatile int synth_dir_used[MAX_SYNTH_DIRS];

static int is_synth_dir(int fd) {
  return fd >= SYNTH_DIR_FD_BASE && fd < SYNTH_DIR_FD_BASE + MAX_SYNTH_DIRS;
}
static int synth_dir_open(void) {
  for (int i = 0; i < MAX_SYNTH_DIRS; i++)
    if (__sync_bool_compare_and_swap(&synth_dir_used[i], 0, 1))
      return SYNTH_DIR_FD_BASE + i;
  return -1;
}

// /dev/urandom and /dev/random: C#'s RNGCryptoServiceProvider (and the device-id
// / save-crypto hashing built on it) open one of these and read() entropy. fsdev
// has no such device, so open() failed -> mono threw "CryptographicException:
// Couldn't access random source" and the device-id path then faulted. Serve a
// synthetic char-device fd backed by the Switch hardware CSRNG (randomGet).
// Distinct high fd range from the synthetic dirs above so the two never collide.
#define SYNTH_RAND_FD_BASE 0x40000100
#define MAX_SYNTH_RANDS 8
static volatile int synth_rand_used[MAX_SYNTH_RANDS];

static int is_synth_rand(int fd) {
  return fd >= SYNTH_RAND_FD_BASE && fd < SYNTH_RAND_FD_BASE + MAX_SYNTH_RANDS;
}
static int synth_rand_open(void) {
  for (int i = 0; i < MAX_SYNTH_RANDS; i++)
    if (__sync_bool_compare_and_swap(&synth_rand_used[i], 0, 1))
      return SYNTH_RAND_FD_BASE + i;
  return -1;
}

// Synthetic read-only memory fds for /proc/* and /sys/* opened via open().
// Android's cpufeatures / Unity SystemInfo open /proc/cpuinfo and
// /sys/devices/system/cpu/{present,possible,online} with open(), NOT fopen().
// Without this, open() returned -1 and Unity fell back to Cores = 1!
#define SYNTH_MEM_FD_BASE 0x40000200
#define MAX_SYNTH_MEMS    16
typedef struct {
  volatile int used;
  const char *data;
  size_t len;
  size_t pos;
} SynthMemFd;
static SynthMemFd synth_mems[MAX_SYNTH_MEMS];

static const char *synthetic_proc(const char *path);

static int is_synth_mem(int fd) {
  return fd >= SYNTH_MEM_FD_BASE && fd < SYNTH_MEM_FD_BASE + MAX_SYNTH_MEMS;
}
static int synth_mem_open(const char *data) {
  for (int i = 0; i < MAX_SYNTH_MEMS; i++) {
    if (__sync_bool_compare_and_swap(&synth_mems[i].used, 0, 1)) {
      synth_mems[i].data = data;
      synth_mems[i].len  = strlen(data);
      synth_mems[i].pos  = 0;
      return SYNTH_MEM_FD_BASE + i;
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// High-speed RAM FS acceleration (dramatically cuts Core 3 Horizon FS IPCs)
//
// 1) Persistent read-only OS fds + 128 KB LRU block cache for data01/data02:
//    Unity opens/seeks/reads/closes data01 & data02 hundreds of times during
//    menus and gameplay. Keeping one persistent fd per archive + 16-32 MB of
//    128 KB cached blocks eliminates all repeated open/close IPCs and turns
//    small Unity reads into bulk transfers or instant RAM hits.
// 2) Small immutable-file RAM LRU cache (<= 512 KB, 16-32 MB budget) for
//    read-only bin/Data/* and assetpack/* files: reads the full file once in
//    a single bulk read(), then serves every repeat open/read/fstat/close from
//    RAM with zero Core 3 activity.
// ---------------------------------------------------------------------------

static int is_offline_analytics_path(const char *p) {
  if (!p) return 0;
  if (strstr(p, "/Analytics/") != NULL) return 1;
  size_t n = strlen(p);
  return (n >= 10 && !strcmp(p + n - 10, "/Analytics"));
}

#define SYNTH_ARC_FD_BASE 0x40000300
#define MAX_SYNTH_ARCS    32
#define ARC_BLK_SHIFT     17 /* 128 KB */
#define ARC_BLK_SIZE      (1u << ARC_BLK_SHIFT)
#define ARC_MAX_BLKS      256u /* 32 MB on 8 GB Switch; 128 (16 MB) on 4 GB */
#define ARC_HASH_SLOTS    1024u

typedef struct {
  const char *rpath;
  int         fd;
  int64_t     size;
  int         ready;
  Mutex       io_lock;
  uint8_t    *stage;
} ArcFile;

typedef struct {
  volatile int used;
  int          arc_id;
  int64_t      pos;
} ArcVfd;

typedef struct {
  int      arc_id;
  uint64_t blk_idx;
  uint64_t stamp;
  size_t   valid;
  uint8_t *data;
} ArcBlk;

static ArcFile  g_arcs[2] = {
  { "sdmc:/switch/xdive/data01", -1, 0, 0, 0, NULL },
  { "sdmc:/switch/xdive/data02", -1, 0, 0, 0, NULL },
};
static ArcVfd   g_arc_vfds[MAX_SYNTH_ARCS];
static ArcBlk   g_arc_blks[ARC_MAX_BLKS];
static uint32_t g_arc_blk_cap = 0;
static uint64_t g_arc_clock   = 0;
static Mutex    g_arc_cache_lock;

static int is_synth_arc(int fd) {
  return fd >= SYNTH_ARC_FD_BASE && fd < SYNTH_ARC_FD_BASE + MAX_SYNTH_ARCS;
}

static int match_archive_id(const char *rpath) {
  if (!rpath) return -1;
  if (!strcmp(rpath, "sdmc:/switch/xdive/data01") || !strcmp(rpath, "data01")) return 0;
  if (!strcmp(rpath, "sdmc:/switch/xdive/data02") || !strcmp(rpath, "data02")) return 1;
  return -1;
}

static int arc_ensure_open(int id) {
  ArcFile *a = &g_arcs[id];
  if (__atomic_load_n(&a->ready, __ATOMIC_ACQUIRE))
    return a->fd >= 0 ? 0 : -1;
  mutexLock(&a->io_lock);
  if (!a->ready) {
    int fd = open(a->rpath, O_RDONLY, 0);
    if (fd >= 0) {
      struct stat st;
      if (fstat(fd, &st) == 0 && st.st_size > 0) {
        a->fd = fd;
        a->size = (int64_t)st.st_size;
        a->stage = (uint8_t *)malloc(ARC_BLK_SIZE);
      } else {
        close(fd);
      }
    }
    __atomic_store_n(&a->ready, 1, __ATOMIC_RELEASE);
  }
  mutexUnlock(&a->io_lock);
  return a->fd >= 0 ? 0 : -1;
}

static int arc_open_vfd(int id) {
  if (arc_ensure_open(id) < 0) return -1;
  for (int i = 0; i < MAX_SYNTH_ARCS; i++) {
    if (__sync_bool_compare_and_swap(&g_arc_vfds[i].used, 0, 1)) {
      g_arc_vfds[i].arc_id = id;
      g_arc_vfds[i].pos    = 0;
      return SYNTH_ARC_FD_BASE + i;
    }
  }
  return -1;
}

static uint32_t arc_blk_limit(void) {
  if (!g_arc_blk_cap) {
    const size_t MB = 1024 * 1024;
    g_arc_blk_cap = (g_total_heap_bytes >= (size_t)4608 * MB) ? ARC_MAX_BLKS : 128u;
  }
  return g_arc_blk_cap;
}

static ssize_t arc_read_vfd(int fd, void *buf, size_t count) {
  ArcVfd *v = &g_arc_vfds[fd - SYNTH_ARC_FD_BASE];
  if (!v->used) { errno = EBADF; return -1; }
  ArcFile *a = &g_arcs[v->arc_id];
  if (v->pos >= a->size || count == 0) return 0;
  if ((int64_t)count > a->size - v->pos)
    count = (size_t)(a->size - v->pos);

  uint8_t *dst = (uint8_t *)buf;
  size_t done = 0;
  const uint32_t cap = arc_blk_limit();

  while (done < count) {
    uint64_t cur_pos = (uint64_t)(v->pos + (int64_t)done);
    uint64_t bidx    = cur_pos >> ARC_BLK_SHIFT;
    size_t   boff    = (size_t)(cur_pos & (ARC_BLK_SIZE - 1u));
    size_t   want    = count - done;
    if (want > ARC_BLK_SIZE - boff) want = ARC_BLK_SIZE - boff;

    /* 1. Fast RAM cache lookup */
    int hit = 0;
    mutexLock(&g_arc_cache_lock);
    for (uint32_t i = 0; i < cap; i++) {
      ArcBlk *b = &g_arc_blks[i];
      if (b->data && b->arc_id == v->arc_id && b->blk_idx == bidx) {
        b->stamp = ++g_arc_clock;
        size_t avail = (boff < b->valid) ? (b->valid - boff) : 0;
        if (want > avail) want = avail;
        if (want && dst) memcpy(dst + done, b->data + boff, want);
        hit = 1;
        break;
      }
    }
    mutexUnlock(&g_arc_cache_lock);
    if (hit) {
      if (want == 0) break;
      done += want;
      continue;
    }

    /* 2. Cache miss: read full 128 KB aligned block under per-archive io_lock */
    mutexLock(&a->io_lock);
    uint8_t *stg = a->stage;
    if (!stg) { mutexUnlock(&a->io_lock); break; }
    off_t blk_off = (off_t)(bidx << ARC_BLK_SHIFT);
    size_t blk_want = ARC_BLK_SIZE;
    if ((int64_t)blk_off + (int64_t)blk_want > a->size)
      blk_want = (size_t)(a->size - (int64_t)blk_off);
    size_t got = 0;
    if (lseek(a->fd, blk_off, SEEK_SET) == blk_off) {
      while (got < blk_want) {
        ssize_t r = read(a->fd, stg + got, blk_want - got);
        if (r <= 0) break;
        got += (size_t)r;
      }
    }
    size_t avail = (boff < got) ? (got - boff) : 0;
    if (want > avail) want = avail;
    if (want && dst) memcpy(dst + done, stg + boff, want);

    if (got > 0) {
      mutexLock(&g_arc_cache_lock);
      /* Check if another thread already inserted this block while we read */
      int exists = 0;
      uint32_t victim = 0;
      uint64_t best_stamp = UINT64_MAX;
      for (uint32_t i = 0; i < cap; i++) {
        ArcBlk *b = &g_arc_blks[i];
        if (b->data && b->arc_id == v->arc_id && b->blk_idx == bidx) {
          b->stamp = ++g_arc_clock;
          exists = 1;
          break;
        }
        if (!b->data) { victim = i; best_stamp = 0; break; }
        if (b->stamp < best_stamp) { best_stamp = b->stamp; victim = i; }
      }
      if (!exists) {
        ArcBlk *vb = &g_arc_blks[victim];
        if (!vb->data) vb->data = (uint8_t *)malloc(ARC_BLK_SIZE);
        if (vb->data) {
          memcpy(vb->data, stg, got);
          vb->arc_id  = v->arc_id;
          vb->blk_idx = bidx;
          vb->valid   = got;
          vb->stamp   = ++g_arc_clock;
        }
      }
      mutexUnlock(&g_arc_cache_lock);
    }
    mutexUnlock(&a->io_lock);

    if (want == 0) break;
    done += want;
  }

  v->pos += (int64_t)done;
  return (ssize_t)done;
}

static off_t arc_lseek_vfd(int fd, off_t offset, int whence) {
  ArcVfd *v = &g_arc_vfds[fd - SYNTH_ARC_FD_BASE];
  if (!v->used) { errno = EBADF; return (off_t)-1; }
  int64_t sz = g_arcs[v->arc_id].size;
  int64_t base = (whence == SEEK_CUR) ? v->pos :
                 (whence == SEEK_END) ? sz : 0;
  int64_t np = base + (int64_t)offset;
  if (np < 0) { errno = EINVAL; return (off_t)-1; }
  if (np > sz) np = sz;
  v->pos = np;
  return (off_t)np;
}

static int arc_close_vfd(int fd) {
  ArcVfd *v = &g_arc_vfds[fd - SYNTH_ARC_FD_BASE];
  __atomic_store_n(&v->used, 0, __ATOMIC_RELEASE);
  return 0;
}

// --- Small Immutable-File RAM LRU Cache (bin/Data/*, assetpack/*) ----------
#define SYNTH_FCACHE_FD_BASE 0x40000400
#define MAX_SYNTH_FCACHE_FDS 64
#define FCACHE_SLOTS         1024u
#define FCACHE_MAX_FILE      (4u * 1024u * 1024u)

typedef struct {
  char    *path;
  uint32_t hash;
  uint8_t *data;
  size_t   size;
  uint64_t stamp;
  int      refs;
} FCacheEntry;

typedef struct {
  volatile int used;
  int          entry_idx;
  size_t       pos;
} FCacheVfd;

static FCacheEntry g_fcache[FCACHE_SLOTS];
static FCacheVfd   g_fcache_vfds[MAX_SYNTH_FCACHE_FDS];
static size_t      g_fcache_bytes = 0;
static size_t      g_fcache_budget = 0;
static uint64_t    g_fcache_clock = 0;
static Mutex       g_fcache_lock;

static int is_synth_fcache(int fd) {
  return fd >= SYNTH_FCACHE_FD_BASE && fd < SYNTH_FCACHE_FD_BASE + MAX_SYNTH_FCACHE_FDS;
}

static uint32_t fcache_fnv1a(const char *s) {
  uint32_t h = 2166136261u;
  for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
  return h;
}

static int is_cacheable_immutable_path(const char *rpath) {
  if (!rpath) return 0;
  if (!strncmp(rpath, "bin/Data/", 9)) return 1;
  if (!strncmp(rpath, "sdmc:/switch/xdive/assetpack/", 29)) return 1;
  if (!strncmp(rpath, "sdmc:/switch/xdive/bin/Data/", 28)) return 1;
  return 0;
}

static int fcache_alloc_vfd(int entry_idx) {
  for (int i = 0; i < MAX_SYNTH_FCACHE_FDS; i++) {
    if (__sync_bool_compare_and_swap(&g_fcache_vfds[i].used, 0, 1)) {
      g_fcache_vfds[i].entry_idx = entry_idx;
      g_fcache_vfds[i].pos = 0;
      return SYNTH_FCACHE_FD_BASE + i;
    }
  }
  return -1;
}

static void fcache_evict_locked(size_t need_bytes) {
  if (!g_fcache_budget) {
    const size_t MB = 1024 * 1024;
    g_fcache_budget = (g_total_heap_bytes >= (size_t)4608 * MB) ? (48u * MB) : (24u * MB);
  }
  while (g_fcache_bytes + need_bytes > g_fcache_budget) {
    int victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < FCACHE_SLOTS; i++) {
      if (g_fcache[i].data && g_fcache[i].refs == 0 && g_fcache[i].stamp < oldest) {
        oldest = g_fcache[i].stamp;
        victim = (int)i;
      }
    }
    if (victim < 0) break;
    free(g_fcache[victim].data);
    free(g_fcache[victim].path);
    g_fcache_bytes -= g_fcache[victim].size;
    memset(&g_fcache[victim], 0, sizeof(g_fcache[victim]));
  }
}

static int fcache_try_open(const char *rpath, int *out_vfd) {
  *out_vfd = -1;
  uint32_t h = fcache_fnv1a(rpath);
  mutexLock(&g_fcache_lock);
  for (uint32_t i = 0; i < FCACHE_SLOTS; i++) {
    FCacheEntry *e = &g_fcache[i];
    if (e->data && e->hash == h && !strcmp(e->path, rpath)) {
      e->refs++;
      e->stamp = ++g_fcache_clock;
      int vfd = fcache_alloc_vfd((int)i);
      if (vfd < 0) e->refs--;
      mutexUnlock(&g_fcache_lock);
      if (vfd >= 0) { *out_vfd = vfd; return 1; }
      return 0;
    }
  }
  mutexUnlock(&g_fcache_lock);
  return 0;
}

static int fcache_insert_from_fd(const char *rpath, int real_fd) {
  struct stat st;
  if (fstat(real_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size <= 0 || (size_t)st.st_size > FCACHE_MAX_FILE)
    return -1;
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) return -1;
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(real_fd, buf + got, sz - got);
    if (r <= 0) break;
    got += (size_t)r;
  }
  if (got != sz) {
    free(buf);
    lseek(real_fd, 0, SEEK_SET);
    return -1;
  }

  uint32_t h = fcache_fnv1a(rpath);
  int vfd = -1;
  mutexLock(&g_fcache_lock);
  fcache_evict_locked(sz);
  int slot = -1;
  uint64_t oldest = UINT64_MAX;
  for (uint32_t i = 0; i < FCACHE_SLOTS; i++) {
    FCacheEntry *e = &g_fcache[i];
    if (e->data && e->hash == h && !strcmp(e->path, rpath)) {
      /* Raced with another thread: reuse existing entry */
      e->refs++;
      e->stamp = ++g_fcache_clock;
      vfd = fcache_alloc_vfd((int)i);
      if (vfd < 0) e->refs--;
      mutexUnlock(&g_fcache_lock);
      free(buf);
      if (vfd >= 0) close(real_fd);
      else lseek(real_fd, 0, SEEK_SET);
      return vfd;
    }
    if (!e->data) { slot = (int)i; oldest = 0; }
    else if (oldest != 0 && e->refs == 0 && e->stamp < oldest) {
      oldest = e->stamp;
      slot = (int)i;
    }
  }
  if (slot >= 0) {
    char *pdup = strdup(rpath);
    if (pdup) {
      if (g_fcache[slot].data) {
        free(g_fcache[slot].data);
        free(g_fcache[slot].path);
        g_fcache_bytes -= g_fcache[slot].size;
      }
      g_fcache[slot].path  = pdup;
      g_fcache[slot].hash  = h;
      g_fcache[slot].data  = buf;
      g_fcache[slot].size  = sz;
      g_fcache[slot].stamp = ++g_fcache_clock;
      g_fcache[slot].refs  = 1;
      g_fcache_bytes += sz;
      vfd = fcache_alloc_vfd(slot);
      if (vfd < 0) g_fcache[slot].refs = 0;
      buf = NULL; /* ownership transferred */
    }
  }
  mutexUnlock(&g_fcache_lock);
  if (buf) free(buf);
  if (vfd >= 0) {
    close(real_fd);
    return vfd;
  }
  lseek(real_fd, 0, SEEK_SET);
  return -1;
}

static ssize_t fcache_read_vfd(int fd, void *buf, size_t count) {
  FCacheVfd *v = &g_fcache_vfds[fd - SYNTH_FCACHE_FD_BASE];
  if (!v->used) { errno = EBADF; return -1; }
  FCacheEntry *e = &g_fcache[v->entry_idx];
  if (!e->data || v->pos >= e->size) return 0;
  size_t rem = e->size - v->pos;
  size_t n = count < rem ? count : rem;
  if (n && buf) memcpy(buf, e->data + v->pos, n);
  v->pos += n;
  return (ssize_t)n;
}

static off_t fcache_lseek_vfd(int fd, off_t offset, int whence) {
  FCacheVfd *v = &g_fcache_vfds[fd - SYNTH_FCACHE_FD_BASE];
  if (!v->used) { errno = EBADF; return (off_t)-1; }
  size_t sz = g_fcache[v->entry_idx].size;
  off_t base = (whence == SEEK_CUR) ? (off_t)v->pos :
               (whence == SEEK_END) ? (off_t)sz : 0;
  off_t np = base + offset;
  if (np < 0) { errno = EINVAL; return (off_t)-1; }
  if ((size_t)np > sz) np = (off_t)sz;
  v->pos = (size_t)np;
  return np;
}

static int fcache_close_vfd(int fd) {
  FCacheVfd *v = &g_fcache_vfds[fd - SYNTH_FCACHE_FD_BASE];
  mutexLock(&g_fcache_lock);
  if (v->used) {
    int eidx = v->entry_idx;
    if (eidx >= 0 && (uint32_t)eidx < FCACHE_SLOTS && g_fcache[eidx].refs > 0)
      g_fcache[eidx].refs--;
    v->used = 0;
  }
  mutexUnlock(&g_fcache_lock);
  return 0;
}

static int fcache_try_stat(const char *rpath, int64_t *out_size) {
  uint32_t h = fcache_fnv1a(rpath);
  mutexLock(&g_fcache_lock);
  for (uint32_t i = 0; i < FCACHE_SLOTS; i++) {
    FCacheEntry *e = &g_fcache[i];
    if (e->data && e->hash == h && !strcmp(e->path, rpath)) {
      *out_size = (int64_t)e->size;
      mutexUnlock(&g_fcache_lock);
      return 1;
    }
  }
  mutexUnlock(&g_fcache_lock);
  return 0;
}

int open_fake(const char *path, int flags, ...) {
  int mode = 0666;
  if (flags & LINUX_O_CREAT) {
    va_list va;
    va_start(va, flags);
    mode = va_arg(va, int);
    va_end(va);
  }
  if (is_offline_analytics_path(path)) {
    errno = EACCES;
    return -1;
  }
  // /proc/self/maps: the engine reads it to locate libil2cpp when resolving the
  // il2cpp_* API. open() needs a real fd, so materialize the synthetic listing
  // to a temp file and hand back its descriptor.
  if (path && !strcmp(path, "/proc/self/maps")) {
    static char s_proc_maps[2048];
    int len = so_dump_maps(s_proc_maps, sizeof(s_proc_maps));
    int fd = synth_mem_open(s_proc_maps);
    debugPrintf("open(/proc/self/maps) -> synthetic mem fd %d (%d bytes)\n%s", fd, len, s_proc_maps);
    return fd;
  }
  // synthetic /proc and /sys files (e.g. /proc/cpuinfo, /sys/devices/system/cpu/present)
  {
    const char *synth = synthetic_proc(path);
    if (synth) {
      int fd = synth_mem_open(synth);
      debugPrintf("open(%s) -> synthetic mem fd %d (%zu bytes)\n", path, fd, strlen(synth));
      return fd;
    }
  }
  // entropy devices: hand back a synthetic fd that read() fills from the CSRNG
  if (path && (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random"))) {
    int fd = synth_rand_open();
    debugPrintf("open(%s) -> synthetic random fd %d\n", path, fd);
    return fd;
  }
  const char *rpath = redirect_assets(path);
  const int is_rdonly = ((flags & 3) == O_RDONLY) &&
                        !(flags & (LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_APPEND));
  if (is_rdonly) {
    int arc_id = match_archive_id(rpath);
    if (arc_id >= 0) {
      int vfd = arc_open_vfd(arc_id);
      if (vfd >= 0) {
        debugPrintf("open(%s -> cached data0%d) -> vfd %d\n", path, arc_id + 1, vfd);
        return vfd;
      }
    }
    if (is_cacheable_immutable_path(rpath)) {
      int vfd = -1;
      if (fcache_try_open(rpath, &vfd)) {
        debugPrintf("open(%s -> RAM hit) -> vfd %d\n", path, vfd);
        return vfd;
      }
    }
  }
  int fd = open(rpath, convert_open_flags(flags), mode);
  if (fd >= 0 && is_rdonly && is_cacheable_immutable_path(rpath)) {
    int vfd = fcache_insert_from_fd(rpath, fd);
    if (vfd >= 0) {
      debugPrintf("open(%s -> cached) -> vfd %d\n", path, vfd);
      return vfd;
    }
  }
  if (fd < 0) {
    // fsdev rejects open() of a directory; give a synthetic dir fd if it exists
    struct stat stbuf;
    if (stat(rpath, &stbuf) == 0 && S_ISDIR(stbuf.st_mode))
      fd = synth_dir_open();
  }
  if (rpath != path)
    debugPrintf("open(%s -> %s) -> %d\n", path, rpath, fd);
  else
    debugPrintf("open(%s) -> %d\n", path, fd);
  return fd;
}

// read() is bound here (not straight to newlib) so archive block-cache,
// small-file RAM cache, entropy, and /proc+/sys fds are served transparently.
ssize_t read_fake(int fd, void *buf, size_t count) {
  if (is_synth_arc(fd))    return arc_read_vfd(fd, buf, count);
  if (is_synth_fcache(fd)) return fcache_read_vfd(fd, buf, count);
  if (is_synth_mem(fd)) {
    SynthMemFd *m = &synth_mems[fd - SYNTH_MEM_FD_BASE];
    if (!m->used || !m->data || m->pos >= m->len) return 0;
    size_t rem = m->len - m->pos;
    size_t n = count < rem ? count : rem;
    if (n && buf) memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (ssize_t)n;
  }
  if (is_synth_rand(fd)) {
    if (count) randomGet(buf, count);
    return (ssize_t)count;
  }
  return read(fd, buf, count);
}

off_t lseek_fake(int fd, off_t offset, int whence) {
  if (is_synth_arc(fd))    return arc_lseek_vfd(fd, offset, whence);
  if (is_synth_fcache(fd)) return fcache_lseek_vfd(fd, offset, whence);
  if (is_synth_mem(fd)) {
    SynthMemFd *m = &synth_mems[fd - SYNTH_MEM_FD_BASE];
    if (!m->used) { errno = EBADF; return (off_t)-1; }
    off_t base = (whence == SEEK_CUR) ? (off_t)m->pos :
                 (whence == SEEK_END) ? (off_t)m->len : 0;
    off_t np = base + offset;
    if (np < 0) { errno = EINVAL; return (off_t)-1; }
    if ((size_t)np > m->len) np = (off_t)m->len;
    m->pos = (size_t)np;
    return np;
  }
  return lseek(fd, offset, whence);
}

int close_fake(int fd) {
  if (is_synth_arc(fd))    return arc_close_vfd(fd);
  if (is_synth_fcache(fd)) return fcache_close_vfd(fd);
  if (is_synth_mem(fd)) {
    int idx = fd - SYNTH_MEM_FD_BASE;
    synth_mems[idx].data = NULL;
    synth_mems[idx].len  = 0;
    synth_mems[idx].pos  = 0;
    __atomic_store_n(&synth_mems[idx].used, 0, __ATOMIC_RELEASE);
    return 0;
  }
  if (is_synth_dir(fd)) {
    synth_dir_used[fd - SYNTH_DIR_FD_BASE] = 0;
    return 0;
  }
  if (is_synth_rand(fd)) {
    synth_rand_used[fd - SYNTH_RAND_FD_BASE] = 0;
    return 0;
  }
  return close(fd);
}

struct bionic_dirent {
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[256];
};

typedef struct {
  DIR *d;
  struct bionic_dirent ent;
} FakeDir;

void *opendir_fake(const char *path) {
  if (is_offline_analytics_path(path)) { errno = ENOENT; return NULL; }
  DIR *d = opendir(redirect_assets(path));
  if (!d) return NULL;
  FakeDir *fd = calloc(1, sizeof(*fd));
  if (!fd) { closedir(d); return NULL; }
  fd->d = d;
  return fd;
}

int openat_fake(int dirfd, const char *path, int flags, ...) {
  (void)dirfd; // assume AT_FDCWD or absolute paths
  if (is_offline_analytics_path(path)) { errno = EACCES; return -1; }
  int mode = 0666;
  if (flags & LINUX_O_CREAT) {
    va_list va;
    va_start(va, flags);
    mode = va_arg(va, int);
    va_end(va);
  }
  return open(path, convert_open_flags(flags), mode);
}

int unlinkat_fake(int dirfd, const char *path, int flags) {
  (void)dirfd; (void)flags;
  return unlink_fake(path); // route through redirect + protected-game-data guard
}

// newlib's mkdir()/rmdir() index devoptab_list[FindDevice(path)] WITHOUT checking
// for the -1 "no such device" return -- a path whose "name:" prefix isn't a
// registered device (or that carries a stray ':' newlib reads as a device name)
// dereferences devoptab_list[-1] and faults (seen: C#'s Directory.CreateDirectory
// after the device-id lookup -> data abort in mkdir). FindDevice is a linkable
// newlib symbol; validate the device resolves before handing the path to newlib.
extern int FindDevice(const char *name);

int mkdir_fake(const char *path, mode_t mode) {
  if (is_offline_analytics_path(path)) { errno = EACCES; return -1; }
  const char *rpath = redirect_assets(path);
  if (!rpath || FindDevice(rpath) < 0) {
    debugPrintf("mkdir(%s) -> skipped (unresolved device)\n", path ? path : "(null)");
    return 0; // best-effort: pretend it exists rather than crash newlib
  }
  int ret = mkdir(rpath, mode);
  debugPrintf("mkdir(%s) -> %d\n", rpath, ret);
  return ret;
}

// Protect read-only game data (and persistent prefs.bin) against destructive
// cleanup routines like OrangeWebRequestLoad.DeletePersistentDataAll /
// Setting.OnClickBtnClearCache. On Android, package0 lives inside the read-only
// APK, whereas on Switch /switch/xdive/ is the only copy.
static int nx_ends_with_ci(const char *s, const char *suf) {
  size_t ls = strlen(s), lf = strlen(suf);
  return ls >= lf && strcasecmp(s + ls - lf, suf) == 0;
}

static int nx_is_protected_game_data(const char *p) {
  if (!p) return 0;
  if (strstr(p, "/assetpack/") || nx_ends_with_ci(p, "/assetpack")) return 1;
  if (strstr(p, "/bin/Data/")  || nx_ends_with_ci(p, "/bin/Data") || nx_ends_with_ci(p, "/bin")) return 1;
  if (strstr(p, "/hca/")       || nx_ends_with_ci(p, "/hca")) return 1;
  if (nx_ends_with_ci(p, "/data01") || nx_ends_with_ci(p, "/data02")) return 1;
  if (nx_ends_with_ci(p, "/Android") || nx_ends_with_ci(p, "/Android.manifest")) return 1;
  if (nx_ends_with_ci(p, "/abconfig") || nx_ends_with_ci(p, "/prefs.bin")) return 1;
  if (nx_ends_with_ci(p, ".so") || nx_ends_with_ci(p, ".nro")) return 1;
  return 0;
}

int rmdir_fake(const char *path) {
  if (is_offline_analytics_path(path)) { errno = ENOENT; return -1; }
  const char *rpath = redirect_assets(path);
  if (!rpath || FindDevice(rpath) < 0)
    return 0;
  if (nx_is_protected_game_data(rpath)) {
    static int pl; if (pl < 8) { debugPrintf("rmdir(%s) -> PROTECTED (kept)\n", rpath); pl++; }
    return 0;
  }
  return rmdir(rpath);
}

// rename() has the same newlib hazard as mkdir/rmdir: _rename_r indexes
// devoptab_list[FindDevice(path)] and dereferences entry+96 (the device's rename
// fn) WITHOUT checking for the -1 "no device" return -> devoptab_list[-1] data
// abort. Seen as a hard crash from Unity's shader/asset cache (UnityCache temp ->
// __info rename) once boot completed. redirect_assets recovers the real "sdmc:"
// path from Unity's mangled "assets/bin/Data/sdmc:/..." form; guard both paths.
// (redirect_assets returns a pointer into its argument, so two calls don't alias.)
int rename_fake(const char *oldp, const char *newp) {
  if (is_offline_analytics_path(oldp) || is_offline_analytics_path(newp)) { errno = EACCES; return -1; }
  const char *ro = redirect_assets(oldp);
  const char *rn = redirect_assets(newp);
  if (!ro || !rn || FindDevice(ro) < 0 || FindDevice(rn) < 0) {
    debugPrintf("rename(%s -> %s) -> skipped (unresolved device)\n",
                oldp ? oldp : "(null)", newp ? newp : "(null)");
    return 0; // best-effort: never hand a deviceless path to newlib's _rename_r
  }
  int ret = rename(ro, rn);
  debugPrintf("rename(%s -> %s) -> %d\n", ro, rn, ret);
  return ret;
}

// remove() shares the hazard: newlib routes it through _unlink_r/_rmdir_r, which
// index devoptab_list[FindDevice(path)] unchecked. Same temp-file cache/save path
// as rename, so guard it identically before it can fault on a deviceless path.
int remove_fake(const char *path) {
  if (is_offline_analytics_path(path)) { errno = ENOENT; return -1; }
  const char *rpath = redirect_assets(path);
  if (!rpath || FindDevice(rpath) < 0) {
    debugPrintf("remove(%s) -> skipped (unresolved device)\n", path ? path : "(null)");
    return 0;
  }
  if (nx_is_protected_game_data(rpath)) {
    static int pl; if (pl < 8) { debugPrintf("remove(%s) -> PROTECTED (kept)\n", rpath); pl++; }
    return 0;
  }
  int ret = remove(rpath);
  debugPrintf("remove(%s) -> %d\n", rpath, ret);
  return ret;
}

// unlink(): newlib _unlink_r, same devoptab[-1] hazard. C#'s File.Delete and the
// temp-file save/cache cleanup route here; guard it like remove/rename.
int unlink_fake(const char *path) {
  if (is_offline_analytics_path(path)) { errno = ENOENT; return -1; }
  const char *rpath = redirect_assets(path);
  if (!rpath || FindDevice(rpath) < 0) {
    debugPrintf("unlink(%s) -> skipped (unresolved device)\n", path ? path : "(null)");
    return 0;
  }
  if (nx_is_protected_game_data(rpath)) {
    static int pl; if (pl < 8) { debugPrintf("unlink(%s) -> PROTECTED (read-only game data, kept)\n", rpath); pl++; }
    return 0; // pretend success; keep the file
  }
  int ret = unlink(rpath);
  debugPrintf("unlink(%s) -> %d\n", rpath, ret);
  return ret;
}

// ---------------------------------------------------------------------------
// struct stat conversion (bionic aarch64 layout)
// ---------------------------------------------------------------------------

struct bionic_timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

struct bionic_stat {
  uint64_t st_dev;
  uint64_t st_ino;
  uint32_t st_mode;
  uint32_t st_nlink;
  uint32_t st_uid;
  uint32_t st_gid;
  uint64_t st_rdev;
  uint64_t __pad1;
  int64_t st_size;
  int32_t st_blksize;
  int32_t __pad2;
  int64_t st_blocks;
  struct bionic_timespec st_atim;
  struct bionic_timespec st_mtim;
  struct bionic_timespec st_ctim;
  uint32_t __unused4;
  uint32_t __unused5;
};

static void convert_stat(const struct stat *in, struct bionic_stat *out) {
  memset(out, 0, sizeof(*out));
  out->st_dev = in->st_dev;
  out->st_ino = in->st_ino;
  out->st_mode = in->st_mode;
  out->st_nlink = in->st_nlink;
  out->st_uid = in->st_uid;
  out->st_gid = in->st_gid;
  out->st_rdev = in->st_rdev;
  out->st_size = in->st_size;
  out->st_blksize = in->st_blksize;
  out->st_blocks = in->st_blocks;
  out->st_atim.tv_sec = in->st_atime;
  out->st_mtim.tv_sec = in->st_mtime;
  out->st_ctim.tv_sec = in->st_ctime;
}

int stat_fake(const char *path, struct bionic_stat *st) {
  if (is_offline_analytics_path(path)) { errno = ENOENT; return -1; }
  const char *rpath = redirect_assets(path);
  int arc_id = match_archive_id(rpath);
  if (arc_id >= 0 && arc_ensure_open(arc_id) == 0) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = g_arcs[arc_id].size;
    st->st_blksize = ARC_BLK_SIZE;
    return 0;
  }
  if (is_cacheable_immutable_path(rpath)) {
    int64_t csz = 0;
    if (fcache_try_stat(rpath, &csz)) {
      memset(st, 0, sizeof(*st));
      st->st_mode = S_IFREG | 0444;
      st->st_nlink = 1;
      st->st_size = csz;
      st->st_blksize = 4096;
      return 0;
    }
  }
  struct stat real;
  const int ret = stat(rpath, &real);
  if (ret == 0)
    convert_stat(&real, st);
  return ret;
}

int fstat_fake(int fd, struct bionic_stat *st) {
  if (is_synth_arc(fd)) {
    ArcVfd *v = &g_arc_vfds[fd - SYNTH_ARC_FD_BASE];
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = g_arcs[v->arc_id].size;
    st->st_blksize = ARC_BLK_SIZE;
    return 0;
  }
  if (is_synth_fcache(fd)) {
    FCacheVfd *v = &g_fcache_vfds[fd - SYNTH_FCACHE_FD_BASE];
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (int64_t)g_fcache[v->entry_idx].size;
    st->st_blksize = 4096;
    return 0;
  }
  if (is_synth_mem(fd)) {
    SynthMemFd *m = &synth_mems[fd - SYNTH_MEM_FD_BASE];
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (int64_t)m->len;
    st->st_blksize = 4096;
    return 0;
  }
  if (is_synth_dir(fd)) {
    // synthetic directory descriptor (see open_fake)
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFDIR | 0755;
    st->st_nlink = 2;
    st->st_size = 4096;
    st->st_blksize = 4096;
    return 0;
  }
  if (is_synth_rand(fd)) {
    // synthetic /dev/urandom: report a character device so mono treats it as one
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0666;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    return 0;
  }
  struct stat real;
  const int ret = fstat(fd, &real);
  if (ret == 0)
    convert_stat(&real, st);
  return ret;
}

int lstat_fake(const char *path, struct bionic_stat *st) {
  return stat_fake(path, st);
}

// ---------------------------------------------------------------------------
// dirent conversion (bionic dirent64 layout)
// ---------------------------------------------------------------------------

void *readdir_fake(void *dirp) {
  FakeDir *fd = (FakeDir *)dirp;
  if (!fd || !fd->d)
    return NULL;
  struct dirent *e = readdir(fd->d);
  if (!e)
    return NULL;
  memset(&fd->ent, 0, sizeof(fd->ent));
  fd->ent.d_ino = e->d_ino;
  fd->ent.d_reclen = sizeof(fd->ent);
  fd->ent.d_type = e->d_type;
  snprintf(fd->ent.d_name, sizeof(fd->ent.d_name), "%s", e->d_name);
  return &fd->ent;
}

int closedir_fake(void *dirp) {
  FakeDir *fd = (FakeDir *)dirp;
  if (!fd) return 0;
  int r = fd->d ? closedir(fd->d) : 0;
  free(fd);
  return r;
}

// ---------------------------------------------------------------------------
// locale: ignore the locale argument and use the C locale versions
// ---------------------------------------------------------------------------

void *newlocale_fake(int mask, const char *locale, void *base) {
  (void)mask; (void)locale; (void)base;
  return (void *)1;
}

void freelocale_fake(void *loc) {
  (void)loc;
}

void *uselocale_fake(void *loc) {
  (void)loc;
  return (void *)1;
}

#define WRAP_ISW_L(fn) int fn##_l_fake(int wc, void *loc) { (void)loc; return fn(wc); }
WRAP_ISW_L(iswalpha)
WRAP_ISW_L(iswblank)
WRAP_ISW_L(iswcntrl)
WRAP_ISW_L(iswdigit)
WRAP_ISW_L(iswlower)
WRAP_ISW_L(iswprint)
WRAP_ISW_L(iswpunct)
WRAP_ISW_L(iswspace)
WRAP_ISW_L(iswupper)
WRAP_ISW_L(iswxdigit)
WRAP_ISW_L(towlower)
WRAP_ISW_L(towupper)

int strcoll_l_fake(const char *a, const char *b, void *loc) {
  (void)loc;
  return strcoll(a, b);
}

size_t strxfrm_l_fake(char *dst, const char *src, size_t n, void *loc) {
  (void)loc;
  return strxfrm(dst, src, n);
}

size_t strftime_l_fake(char *s, size_t max, const char *fmt, const void *tm, void *loc) {
  (void)loc;
  return strftime(s, max, fmt, (const struct tm *)tm);
}

long double strtold_l_fake(const char *s, char **end, void *loc) {
  (void)loc;
  return strtold(s, end);
}

long long strtoll_l_fake(const char *s, char **end, int base, void *loc) {
  (void)loc;
  return strtoll(s, end, base);
}

unsigned long long strtoull_l_fake(const char *s, char **end, int base, void *loc) {
  (void)loc;
  return strtoull(s, end, base);
}

int wcscoll_l_fake(const wchar_t *a, const wchar_t *b, void *loc) {
  (void)loc;
  return wcscoll(a, b);
}

size_t wcsxfrm_l_fake(wchar_t *dst, const wchar_t *src, size_t n, void *loc) {
  (void)loc;
  return wcsxfrm(dst, src, n);
}

size_t mbsnrtowcs_fake(wchar_t *dst, const char **src, size_t nms, size_t len, void *ps) {
  (void)ps;
  // ascii-ish naive conversion
  size_t i = 0;
  const char *s = *src;
  while (i < nms && s[i] && (!dst || i < len)) {
    if (dst) dst[i] = (unsigned char)s[i];
    i++;
  }
  if (dst && i < len) {
    dst[i] = 0;
    *src = NULL;
  }
  return i;
}

size_t wcsnrtombs_fake(char *dst, const wchar_t **src, size_t nwc, size_t len, void *ps) {
  (void)ps;
  size_t i = 0;
  const wchar_t *s = *src;
  while (i < nwc && s[i] && (!dst || i < len)) {
    if (dst) dst[i] = (char)s[i];
    i++;
  }
  if (dst && i < len) {
    dst[i] = 0;
    *src = NULL;
  }
  return i;
}

// ---------------------------------------------------------------------------
// memory
// ---------------------------------------------------------------------------

int posix_memalign_fake(void **out, size_t align, size_t size) {
  void *p = memalign(align, size);
  if (!p)
    return ENOMEM;
  *out = p;
  return 0;
}

// ---------------------------------------------------------------------------
// filesystem odds and ends
// ---------------------------------------------------------------------------

char *realpath_fake(const char *path, char *resolved) {
  if (!resolved)
    resolved = malloc(0x1000);
  strcpy(resolved, path);
  return resolved;
}

int strerror_r_fake(int err, char *buf, size_t len) {
  snprintf(buf, len, "%s", strerror(err));
  return 0;
}

// Report a large, mostly-empty filesystem. Unity checks free space before it
// "installs required resources"; a zeroed statvfs reads as 0 bytes free and pops
// a "Not enough storage space to install required resources." dialog. Advertise
// ~64 GB free (4 KB blocks) so the check passes. (bionic LP64 statvfs: f_bsize,
// f_frsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, ...)
int statvfs_fake(const char *path, void *buf) {
  (void)path;
  if (!buf) return 0;
  uint64_t *u = buf;
  memset(buf, 0, 0x70);
  u[0] = 0x1000;     // f_bsize  = 4096
  u[1] = 0x1000;     // f_frsize = 4096
  u[2] = 0x1000000;  // f_blocks = 16M blocks (64 GB)
  u[3] = 0x1000000;  // f_bfree
  u[4] = 0x1000000;  // f_bavail
  u[5] = 0x100000;   // f_files
  u[6] = 0x100000;   // f_ffree
  u[7] = 0x100000;   // f_favail
  u[10] = 255;       // f_namemax
  debugPrintf("statvfs(%s) -> 64 GB free\n", path ? path : "(null)");
  return 0;
}

// ---------------------------------------------------------------------------
// stdio over the fake bionic __sF (stdin/stdout/stderr)
// libc++_shared initializes std::cout/cerr against &__sF[1]/&__sF[2];
// these wrappers absorb accesses to those fake FILEs and forward the rest
// ---------------------------------------------------------------------------

uint8_t fake_sF[3][0x100]; // referenced by imports.c too

static int is_fake_file(const void *f) {
  const uint8_t *p = f;
  const uint8_t *base = (const uint8_t *)fake_sF;
  return p >= base && p < base + sizeof(fake_sF);
}

size_t fwrite_fake(const void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f)) {
#ifdef DEBUG_LOG
    static char buf[0x400];
    const size_t total = size * n < sizeof(buf) - 1 ? size * n : sizeof(buf) - 1;
    memcpy(buf, ptr, total);
    buf[total] = '\0';
    debugPrintf("stdio: %s", buf);
#endif
    return n;
  }
  return fwrite(ptr, size, n, f);
}

size_t fread_fake(void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f))
    return 0;
  return fread(ptr, size, n, f);
}

int fputc_fake(int c, FILE *f) {
  if (is_fake_file(f))
    return c;
  return fputc(c, f);
}

int fputs_fake(const char *s, FILE *f) {
  if (is_fake_file(f)) {
    debugPrintf("stdio: %s", s);
    return 0;
  }
  return fputs(s, f);
}

int fflush_fake(FILE *f) {
  if (is_fake_file(f) || f == NULL)
    return 0;
  return fflush(f);
}

int fclose_fake(FILE *f) {
  if (is_fake_file(f))
    return 0;
  return fclose(f);
}

int ferror_fake(FILE *f) {
  if (is_fake_file(f))
    return 0;
  return ferror(f);
}

int fileno_fake(FILE *f) {
  if (is_fake_file(f))
    return ((const uint8_t *)f - &fake_sF[0][0]) / 0x100;
  return fileno(f);
}

int fprintf_fake(FILE *f, const char *fmt, ...) {
  va_list va;
  va_start(va, fmt);
  int ret;
  if (is_fake_file(f)) {
#ifdef DEBUG_LOG
    static char buf[0x400];
    ret = vsnprintf(buf, sizeof(buf), fmt, va);
    debugPrintf("stdio: %s", buf);
#else
    ret = 0;
#endif
  } else {
    ret = vfprintf(f, fmt, va);
  }
  va_end(va);
  return ret;
}

int vfprintf_fake(FILE *f, const char *fmt, va_list va) {
  if (is_fake_file(f)) {
#ifdef DEBUG_LOG
    static char buf[0x400];
    int ret = vsnprintf(buf, sizeof(buf), fmt, va);
    debugPrintf("stdio: %s", buf);
    return ret;
#else
    return 0;
#endif
  }
  return vfprintf(f, fmt, va);
}

int fseek_fake(FILE *f, long off, int whence) {
  if (is_fake_file(f))
    return -1;
  return fseek(f, off, whence);
}

int getc_fake(FILE *f) {
  if (is_fake_file(f))
    return -1; // EOF
  return getc(f);
}

int ungetc_fake(int c, FILE *f) {
  if (is_fake_file(f))
    return -1;
  return ungetc(c, f);
}

void setbuf_fake(FILE *f, char *buf) {
  if (is_fake_file(f))
    return;
  setbuf(f, buf);
}

// ---------------------------------------------------------------------------
// AAsset emulation: read "APK assets" straight from the game directory
// ---------------------------------------------------------------------------

typedef struct {
  FILE *f;
  long size;
} Asset;

void *AAssetManager_fromJava_fake(void *env, void *mgr) {
  (void)env; (void)mgr;
  return (void *)1; // any non-NULL token
}

// fopen with a large stream buffer for the big game archives: the engine's
// LZW streams issue many small reads/seeks, and fsdev round trips dominate
// Synthetic /proc and /sys files: Unity reads /proc/meminfo (MemTotal) to size
// its memory allocators and /proc/cpuinfo to count cores; a failed read yields
// a garbage size and crashes allocator setup. Serve plausible content from
// memory. (3 GB total, 3 cores ~1.785 GHz, like the Switch.)
static const char *synthetic_proc(const char *path) {
  if (!path) return NULL;
  if (!strcmp(path, "/proc/meminfo"))
    // report ~1 GB so Unity's dynamic-heap reservation fits our mmap arena
    return "MemTotal:       1048576 kB\n"
           "MemFree:         786432 kB\n"
           "MemAvailable:    786432 kB\n"
           "Buffers:              0 kB\n"
           "Cached:               0 kB\n"
           "SwapTotal:            0 kB\n"
           "SwapFree:             0 kB\n";
  if (!strcmp(path, "/proc/cpuinfo"))
    return "processor\t: 0\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\n"
           "CPU part\t: 0xd07\nCPU revision\t: 1\n\n"
           "processor\t: 1\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\n"
           "CPU part\t: 0xd07\nCPU revision\t: 1\n\n"
           "processor\t: 2\n"
           "BogoMIPS\t: 38.40\n"
           "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\n"
           "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\n"
           "CPU part\t: 0xd07\nCPU revision\t: 1\n\n"
           "Hardware\t: ARMv8 Cortex-A57\n";
  if (strstr(path, "cpu_capacity")) return "1024\n";
  if (strstr(path, "cpuinfo_max_freq") || strstr(path, "scaling_max_freq")) return "1785000\n";
  if (strstr(path, "cpuinfo_min_freq") || strstr(path, "scaling_min_freq")) return "1020000\n";
  // CPU core range: Unity reads this to size its job system. Empty -> it defaulted to
  // 1 core (Cores=1), starving async scene loading & JobWorkers. Homebrew gets cores 0-2 (3).
  if (strstr(path, "/cpu/possible") || strstr(path, "/cpu/present") || strstr(path, "/cpu/online"))
    return "0-2\n";
  if (strstr(path, "/cpu/cpu") && strstr(path, "/online"))
    return "1\n";
  if (!strncmp(path, "/proc/", 6) || !strncmp(path, "/sys/", 5)) return ""; // empty for the rest
  return NULL;
}

FILE *fopen_fake(const char *path, const char *mode) {
  if (is_offline_analytics_path(path)) {
    errno = EACCES;
    return NULL;
  }
  const char *synth = synthetic_proc(path);
  if (synth) {
    size_t n = strlen(synth);
    static char empty_proc[1] = {0};
    FILE *mf = fmemopen(n ? (void *)synth : (void *)empty_proc, n ? n : 1, "r");
    debugPrintf("fopen(%s) -> synthetic %p\n", path, (void *)mf);
    return mf;
  }
  const char *rpath = redirect_assets(path);
  FILE *f = fopen(rpath, mode);
  debugPrintf("fopen(%s, %s) -> %p\n", path, mode, (void *)f);
  if (f && mode && strchr(mode, 'r') && !strchr(mode, '+')) {
    /* Large stdio buffer on ALL read-only streams (CRIWARE MD5 audio banks &
     * UnityShaderCache have no file extension and previously suffered 1 KB reads). */
    setvbuf(f, NULL, _IOFBF, 64 * 1024);
  }
  return f;
}

// ---------------------------------------------------------------------------
// loose-file existence index
//
// before reading anything from the .ras archives, the engine probes for a
// loose file override on disk -- thousands of probes per boot, and every
// miss is a slow FAT directory lookup on the SD card. data/ and es2/ are
// immutable game data, so we walk them once into a sorted list and answer
// the probes from memory. paths outside those trees (settings.bin etc.,
// which the game creates at runtime) always go to the filesystem.
// ---------------------------------------------------------------------------

static char **asset_index = NULL;
static int asset_index_count = 0;
static int asset_index_cap = 0;
static int asset_index_ready = 0;

static void index_add(const char *path) {
  if (asset_index_count == asset_index_cap) {
    asset_index_cap = asset_index_cap ? asset_index_cap * 2 : 1024;
    asset_index = realloc(asset_index, asset_index_cap * sizeof(char *));
  }
  char *s = strdup(path);
  for (char *p = s; *p; p++)
    *p = tolower((unsigned char)*p);
  asset_index[asset_index_count++] = s;
}

static void index_scan_dir(const char *dir) {
  DIR *d = opendir(dir);
  if (!d)
    return;
  struct dirent *e;
  char path[0x400];
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.' &&
        (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
      continue;
    snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if (e->d_type == DT_DIR)
      index_scan_dir(path);
    else
      index_add(path);
  }
  closedir(d);
}

static int index_cmp(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int index_lookup_cmp(const void *key, const void *elem) {
  return strcmp((const char *)key, *(const char *const *)elem);
}

// returns 0 only when the path is inside an indexed tree and known absent
static int index_maybe_exists(const char *path) {
  if (!asset_index_ready) {
    index_scan_dir("data");
    index_scan_dir("es2");
    if (asset_index_count)
      qsort(asset_index, asset_index_count, sizeof(char *), index_cmp);
    asset_index_ready = 1;
    debugPrintf("AAsset: indexed %d loose files\n", asset_index_count);
  }
  if (strncasecmp(path, "data/", 5) != 0 && strncasecmp(path, "es2/", 4) != 0)
    return 1;
  char lower[0x400];
  size_t i;
  for (i = 0; path[i] && i < sizeof(lower) - 1; i++)
    lower[i] = tolower((unsigned char)path[i]);
  lower[i] = '\0';
  return bsearch(lower, asset_index, asset_index_count, sizeof(char *), index_lookup_cmp) != NULL;
}

void *AAssetManager_open_fake(void *mgr, const char *path, int mode) {
  (void)mgr; (void)mode;
  if (!index_maybe_exists(path))
    return NULL;
  FILE *f = fopen(path, "rb");
  debugPrintf("AAsset: open(%s) -> %s\n", path, f ? "ok" : "MISSING");
  if (!f)
    return NULL;
  // fewer fsdev round trips for the parsers that read in small chunks
  setvbuf(f, NULL, _IOFBF, 16 * 1024);
  Asset *a = malloc(sizeof(*a));
  a->f = f;
  fseek(f, 0, SEEK_END);
  a->size = ftell(f);
  fseek(f, 0, SEEK_SET);
  return a;
}

void AAsset_close_fake(void *asset) {
  Asset *a = asset;
  if (a) {
    fclose(a->f);
    free(a);
  }
}

int AAsset_read_fake(void *asset, void *buf, size_t count) {
  Asset *a = asset;
  return a ? (int)fread(buf, 1, count, a->f) : -1;
}

long AAsset_seek_fake(void *asset, long off, int whence) {
  Asset *a = asset;
  if (!a || fseek(a->f, off, whence) < 0)
    return -1;
  return ftell(a->f);
}

int64_t AAsset_seek64_fake(void *asset, int64_t off, int whence) {
  return AAsset_seek_fake(asset, (long)off, whence);
}

long AAsset_getLength_fake(void *asset) {
  Asset *a = asset;
  return a ? a->size : 0;
}

int64_t AAsset_getLength64_fake(void *asset) {
  Asset *a = asset;
  return a ? a->size : 0;
}

long AAsset_getRemainingLength_fake(void *asset) {
  Asset *a = asset;
  return a ? a->size - ftell(a->f) : 0;
}

int64_t AAsset_getRemainingLength64_fake(void *asset) {
  Asset *a = asset;
  return a ? a->size - ftell(a->f) : 0;
}

// ---------------------------------------------------------------------------
// ANativeWindow -> NWindow mapping
// ---------------------------------------------------------------------------

void *ANativeWindow_fromSurface_fake(void *env, void *surface) {
  (void)env; (void)surface;
  NWindow *win = nwindowGetDefault();
  nwindowSetDimensions(win, screen_width, screen_height);
  debugPrintf("ANativeWindow_fromSurface -> %p (%dx%d)\n", win, screen_width, screen_height);
  return win;
}

int ANativeWindow_getWidth_fake(void *win) {
  (void)win;
  return screen_width;
}

int ANativeWindow_getHeight_fake(void *win) {
  (void)win;
  return screen_height;
}

void ANativeWindow_release_fake(void *win) {
  (void)win;
}

int ANativeWindow_setBuffersGeometry_fake(void *win, int w, int h, int format) {
  (void)format; (void)win;
  // BLACK GAMEPLAY FIX: the gameplay scene requests a 960x540 window (Unity dynamic-
  // resolution / hardware-scaling downscale), but switch-mesa reports the surface as 0x0
  // so eglQuerySurface_fix hands Unity the CONFIG size (1280x720). Actually resizing the
  // NWindow to 960x540 then makes Unity render 1280x720 into a 960x540 surface -> size
  // mismatch -> black (Unity even logs "Hardware resolution scaling not supported, falling
  // back to software scaling (blit)"). Keep the window at the config size so render ==
  // window == 1280x720 (the known-good menu path) and touch mapping (config-based) stays
  // valid. The engine trusts eglQuerySurface for the real size, not this call. [[xdive-nx-port]]
  if (w > 0 && h > 0 && (w != screen_width || h != screen_height))
    debugPrintf("ANativeWindow_setBuffersGeometry(%d, %d) -> suppressed (kept %dx%d)\n",
                w, h, screen_width, screen_height);
  else
    debugPrintf("ANativeWindow_setBuffersGeometry(%d, %d)\n", w, h);
  return 0;
}

// ---------------------------------------------------------------------------
// pthread extras: rwlocks and semaphores via pointer indirection
// (bionic types are plain structs the game allocates; we stash a pointer
// to the real object in their first bytes, like the mutex fakes)
// ---------------------------------------------------------------------------

typedef struct {
  RwLock lock;
} FakeRwLock;

static FakeRwLock *get_rwlock(void **storage) {
  if (!storage) return NULL;
  enum { RW_STATE_BUSY = 0xF17E1001u, RW_STATE_READY = 0xF17E1002u };
  for (;;) {
    uint32_t state = __atomic_load_n((uint32_t *)storage, __ATOMIC_ACQUIRE);
    if (state == RW_STATE_READY) {
      FakeRwLock *l = NULL;
      memcpy(&l, (const uint8_t *)storage + sizeof(uint32_t), sizeof(l));
      return l;
    }
    if (state == RW_STATE_BUSY) {
      svcSleepThread(100000);
      continue;
    }
    uint32_t expected = state;
    if (!__atomic_compare_exchange_n((uint32_t *)storage, &expected,
                                     RW_STATE_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      continue;
    FakeRwLock *l = calloc(1, sizeof(*l));
    if (!l) {
      __atomic_store_n((uint32_t *)storage, state, __ATOMIC_RELEASE);
      return NULL;
    }
    rwlockInit(&l->lock);
    memcpy((uint8_t *)storage + sizeof(uint32_t), &l, sizeof(l));
    __atomic_store_n((uint32_t *)storage, RW_STATE_READY, __ATOMIC_RELEASE);
    return l;
  }
}

int pthread_rwlock_rdlock_fake(void **rw) {
  FakeRwLock *l = get_rwlock(rw);
  if (!l) return ENOMEM;
  rwlockReadLock(&l->lock);
  return 0;
}

int pthread_rwlock_wrlock_fake(void **rw) {
  FakeRwLock *l = get_rwlock(rw);
  if (!l) return ENOMEM;
  rwlockWriteLock(&l->lock);
  return 0;
}

int pthread_rwlock_unlock_fake(void **rw) {
  FakeRwLock *l = get_rwlock(rw);
  if (!l) return ENOMEM;
  // libnx needs to know which way it was locked
  if (rwlockIsWriteLockHeldByCurrentThread(&l->lock))
    rwlockWriteUnlock(&l->lock);
  else
    rwlockReadUnlock(&l->lock);
  return 0;
}

typedef struct {
  Semaphore sem;
} FakeSem;

int sem_init_fake(void **s, int pshared, unsigned int value) {
  (void)pshared;
  FakeSem *fs = calloc(1, sizeof(*fs));
  semaphoreInit(&fs->sem, value);
  *s = fs;
  // GC groundwork: the Boehm GC's suspend-ack semaphore is created here; log so we
  // can identify it (sem addr=&*s, initial value, caller) for the suspend emulation.
  debugPrintf("sem_init(%p, val=%u) ra=%p\n", (void *)s, value, __builtin_return_address(0));
  return 0;
}

int sem_destroy_fake(void **s) {
  if (s && *s) {
    free(*s);
    *s = NULL;
  }
  return 0;
}

int sem_post_fake(void **s) {
  if (s && *s)
    semaphoreSignal(&((FakeSem *)*s)->sem);
  return 0;
}

int sem_wait_fake(void **s) {
  if (s && *s)
    semaphoreWait(&((FakeSem *)*s)->sem);
  return 0;
}

int sem_trywait_fake(void **s) {
  if (s && *s && semaphoreTryWait(&((FakeSem *)*s)->sem))
    return 0;
  errno = EAGAIN;
  return -1;
}

// libnx Semaphore has no native timed wait. sem_timedwait was previously ALIASED to the
// infinite sem_wait_fake, discarding the caller's deadline -- so any engine worker that
// used sem_timedwait as a "wait for work, but re-poll on timeout" primitive (the job
// scheduler / async-op integration path) could park forever on a raced post, contributing
// to the same async-never-completes black screen as the uncapped cond-wait. Poll
// semaphoreTryWait every 1 ms up to a hard cap: a real sem_post is picked up within ~1 ms,
// and with no post we return ETIMEDOUT (bounded) so the caller re-checks its predicate.
// abs_timeout is intentionally not honored precisely (no native support); the cap bounds
// every wait regardless. Do NOT reroute sem_wait_fake -- Boehm GC's stop-the-world
// suspend-ack relies on that staying an infinite wait. Mirrors the vln_nx port. [[xdive-nx-port]]
int sem_timedwait_fake(void **s, const struct timespec *abs_timeout) {
  (void)abs_timeout;
  for (int i = 0; i < 10000; i++) {         // 10000 * 100 us = 1 s hard cap
    if (sem_trywait_fake(s) == 0) return 0;
    svcSleepThread(100000ull);              // 100 us
  }
  errno = 110; /* BIONIC ETIMEDOUT (newlib is 116; Boehm GC_stop_world checks 0x6e=110) */
  return -1;
}

int sem_getvalue_fake(void **s, int *val) {
  if (s && *s)
    *val = (int)((FakeSem *)*s)->sem.count;
  else
    *val = 0;
  return 0;
}

int pthread_attr_getstacksize_fake(const void *attr, size_t *size) {
  (void)attr;
  *size = 512 * 1024;
  return 0;
}

int pthread_attr_getschedparam_fake(const void *attr, void *param) {
  (void)attr;
  memset(param, 0, 8);
  return 0;
}
