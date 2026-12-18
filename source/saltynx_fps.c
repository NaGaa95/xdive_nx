/* saltynx_fps.c -- SaltyNX / NX-FPS shared-memory FPS & resolution reporter.
 *
 * Speaks the SaltySD IPC protocol (cmd_id 6 = CheckIfSharedMemoryAvailable,
 * cmd_id 7 = GetSharedMemoryHandle, cmd_id 0 = Term) and populates the exact
 * 174-byte NxFpsSharedBlock read by Status Monitor Overlay (FPS + Resolutions).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <switch.h>

#include "saltynx_fps.h"
#include "util.h"

#define SALTYNX_FPS_MAGIC 0x465053u /* "FPS" */
#define SALTYNX_API_EGL   2u        /* 1 = NVN, 2 = EGL, 3 = Vulkan */
#define SALTYNX_SHMEM_SZ  0x1000u
#define SALTYNX_MAX_RES   8

typedef struct {
  uint16_t width;
  uint16_t height;
  uint16_t calls;
} ResolutionCall;

typedef struct {
  uint32_t MAGIC;
  uint8_t  FPS;
  float    FPSavg;
  bool     pluginActive;
  uint8_t  FPSlocked;
  uint8_t  FPSmode;
  uint8_t  ZeroSync;
  uint8_t  patchApplied;
  uint8_t  API;
  uint32_t FPSticks[10];
  uint8_t  Buffers;
  uint8_t  SetBuffers;
  uint8_t  ActiveBuffers;
  uint8_t  SetActiveBuffers;
  union {
    struct {
      uint8_t handheld : 1;
      uint8_t docked   : 1;
      uint8_t reserved : 6;
    } ds;
    uint8_t general;
  } displaySync;
  ResolutionCall renderCalls[SALTYNX_MAX_RES];
  ResolutionCall viewportCalls[SALTYNX_MAX_RES];
  bool     forceOriginalRefreshRate;
  bool     dontForce60InDocked;
  bool     forceSuspend;
  uint8_t  currentRefreshRate;
  float    readSpeedPerSecond;
  uint8_t  FPSlockedDocked;
  uint64_t frameNumber;
  int8_t   expectedSetBuffers;
} NX_PACKED NxFpsSharedBlock;

_Static_assert(sizeof(NxFpsSharedBlock) == 174, "NxFpsSharedBlock ABI size mismatch");

/* ---- SaltySD IPC (matches proven acpc_nx/angrybirdsjourney_nx protocol) ---- */
#define SALTYNX_ALLOC_SIZE 310ull

static SharedMemory g_shmem;
static int g_shmem_mapped = 0;
static uint8_t *g_shmem_page = NULL;
static volatile NxFpsSharedBlock *g_blk = NULL;
static unsigned g_attach_retry_frames = 0;

static volatile NxFpsSharedBlock *saltynx_find_block(void) {
  if (!g_shmem_page) return NULL;
  for (size_t off = 0; off + sizeof(NxFpsSharedBlock) <= SALTYNX_SHMEM_SZ; off += 4) {
    uint32_t v = 0;
    memcpy(&v, g_shmem_page + off, sizeof(v));
    if (v == SALTYNX_FPS_MAGIC)
      return (volatile NxFpsSharedBlock *)(g_shmem_page + off);
  }
  return NULL;
}

static bool saltynx_make_session_room(bool early) {
  u64 raw = 0;
  if (R_FAILED(svcGetInfo(&raw, InfoType_ResourceLimit, INVALID_HANDLE, 0)))
    return false;
  Handle limit = (Handle)raw;
  s64 cur = 0, max = 0;
  bool room = R_FAILED(svcGetResourceLimitCurrentValue(&cur, limit, LimitableResource_Sessions))
           || R_FAILED(svcGetResourceLimitLimitValue(&max, limit, LimitableResource_Sessions))
           || cur < max;
  if (!room && envIsSyscallHinted(0x7E))
    room = R_SUCCEEDED(svcSetResourceLimitLimitValue(limit, LimitableResource_Sessions, max + 4));
  svcCloseHandle(limit);
  return !room && early;
}

static int saltynx_try_attach(bool early) {
  volatile NxFpsSharedBlock *existing = saltynx_find_block();
  if (existing) {
    __atomic_store_n(&g_blk, existing, __ATOMIC_RELEASE);
    return 1;
  }

  const bool release_sm = saltynx_make_session_room(early);
  if (release_sm) smExit();

  static const char *const k_ports[2] = { "SaltySD", "InjectServ" };
  const char *connected_port = NULL;
  ptrdiff_t found_off = -1;

  for (int i = 0; i < 2; i++) {
    Handle h = INVALID_HANDLE;
    if (R_FAILED(svcConnectToNamedPort(&h, k_ports[i])))
      continue;
    Service srv;
    memset(&srv, 0, sizeof(srv));
    srv.session = h;

    if (!g_shmem_page) {
      Handle mem = INVALID_HANDLE;
      Result rc = serviceDispatch(&srv, 7,
                                  .in_send_pid = true,
                                  .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
                                  .out_handles = &mem);
      if (R_SUCCEEDED(rc) && mem != INVALID_HANDLE) {
        shmemLoadRemote(&g_shmem, mem, SALTYNX_SHMEM_SZ, Perm_Rw);
        if (R_SUCCEEDED(shmemMap(&g_shmem))) {
          g_shmem_page = (uint8_t *)shmemGetAddr(&g_shmem);
          g_shmem_mapped = 1;
        } else {
          shmemClose(&g_shmem);
        }
      }
    }

    volatile NxFpsSharedBlock *blk = saltynx_find_block();
    if (g_shmem_page && !blk) {
      u64 alloc_sz = SALTYNX_ALLOC_SIZE;
      u64 off = 0;
      if (R_SUCCEEDED(serviceDispatchInOut(&srv, 6, alloc_sz, off, .in_send_pid = true)) &&
          off <= SALTYNX_SHMEM_SZ - SALTYNX_ALLOC_SIZE && (off & 3u) == 0) {
        memset(g_shmem_page + off, 0, SALTYNX_ALLOC_SIZE);
        NxFpsSharedBlock *nb = (NxFpsSharedBlock *)(g_shmem_page + off);
        nb->API           = SALTYNX_API_EGL;
        nb->Buffers       = 2;
        nb->ActiveBuffers = 2;
        nb->pluginActive  = true;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        nb->MAGIC         = SALTYNX_FPS_MAGIC;
        blk = nb;
        found_off = (ptrdiff_t)off;
      }
    } else if (blk) {
      found_off = (ptrdiff_t)((const uint8_t *)blk - g_shmem_page);
    }

    const u64 zero = 0;
    serviceDispatchIn(&srv, 0, zero, .in_send_pid = true);
    svcCloseHandle(h);

    if (blk) {
      connected_port = k_ports[i];
      __atomic_store_n(&g_blk, blk, __ATOMIC_RELEASE);
      break;
    }
  }

  if (release_sm) smInitialize();

  if (connected_port) {
    debugPrintf("[saltynx] FPS/resolution reporting active via %s (blk=%p off=%ld size=%zu)\n",
                connected_port, (const void *)__atomic_load_n(&g_blk, __ATOMIC_RELAXED),
                (long)found_off, sizeof(NxFpsSharedBlock));
    return 1;
  }
  return 0;
}

/* ---- State (render thread owns per-frame accumulators) ---- */

static uint64_t g_tick_freq = 19200000ull;
static uint64_t g_prev_swap_tick = 0;
static uint64_t g_sec_start_tick = 0;
static uint32_t g_sec_frames = 0;
static unsigned g_tick_idx = 0;
static uint32_t g_ticks_ring[10];
static unsigned g_ticks_filled = 0;

static unsigned g_cur_fbo = 0;
static int g_cur_vp_w = 0;
static int g_cur_vp_h = 0;
static ResolutionCall g_vp_accum[SALTYNX_MAX_RES];
static ResolutionCall g_rt_accum[SALTYNX_MAX_RES];

static void accum_res(ResolutionCall *tab, int w, int h) {
  if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return;
  uint16_t uw = (uint16_t)w;
  uint16_t uh = (uint16_t)h;
  for (int i = 0; i < SALTYNX_MAX_RES; i++) {
    if (tab[i].width == uw && tab[i].height == uh) {
      if (tab[i].calls < 0xFFFEu) tab[i].calls++;
      return;
    }
    if (tab[i].calls == 0) {
      tab[i].width  = uw;
      tab[i].height = uh;
      tab[i].calls  = 1;
      return;
    }
  }
  /* Table full: replace the entry with the fewest calls only if it has 1 call
   * and the new resolution is larger (preserves main scene RTs over tiny mips). */
  int best = -1;
  uint32_t area = (uint32_t)uw * (uint32_t)uh;
  for (int i = 0; i < SALTYNX_MAX_RES; i++) {
    if (tab[i].calls <= 1 && (uint32_t)tab[i].width * (uint32_t)tab[i].height < area) {
      best = i;
      area = (uint32_t)tab[i].width * (uint32_t)tab[i].height;
    }
  }
  if (best >= 0) {
    tab[best].width  = uw;
    tab[best].height = uh;
    tab[best].calls  = 1;
  }
}

void saltynx_fps_init(void) {
  if (__atomic_load_n(&g_blk, __ATOMIC_ACQUIRE)) return;
  g_tick_freq = armGetSystemTickFreq();
  if (!g_tick_freq) g_tick_freq = 19200000ull;

  if (!saltynx_try_attach(true))
    debugPrintf("[saltynx] SaltySD/InjectServ not ready at boot (will retry periodically)\n");
}

void saltynx_fps_shutdown(void) {
  NxFpsSharedBlock *blk = (NxFpsSharedBlock *)__atomic_exchange_n(&g_blk, NULL, __ATOMIC_ACQ_REL);
  if (blk) {
    blk->FPS = 0;
    blk->FPSavg = 0.0f;
    blk->pluginActive = false;
  }
  if (g_shmem_mapped) {
    shmemClose(&g_shmem);
    g_shmem_mapped = 0;
    g_shmem_page = NULL;
  }
}

void saltynx_fps_on_viewport(int w, int h) {
  g_cur_vp_w = w;
  g_cur_vp_h = h;
  if (!__atomic_load_n(&g_blk, __ATOMIC_RELAXED)) return;
  accum_res(g_vp_accum, w, h);
}

void saltynx_fps_on_bind_fbo(unsigned fbo) {
  g_cur_fbo = fbo;
}

void saltynx_fps_on_draw(void) {
  if (!__atomic_load_n(&g_blk, __ATOMIC_RELAXED)) return;
  if (g_cur_vp_w > 0 && g_cur_vp_h > 0)
    accum_res(g_rt_accum, g_cur_vp_w, g_cur_vp_h);
}

void saltynx_fps_on_swap(int surf_w, int surf_h) {
  NxFpsSharedBlock *blk = (NxFpsSharedBlock *)__atomic_load_n(&g_blk, __ATOMIC_ACQUIRE);
  if (!blk) {
    if ((++g_attach_retry_frames % 120u) == 0u)
      saltynx_try_attach(false);
    blk = (NxFpsSharedBlock *)__atomic_load_n(&g_blk, __ATOMIC_ACQUIRE);
    if (!blk) return;
  }

  const uint64_t now = svcGetSystemTick();
  if (g_prev_swap_tick == 0) {
    g_prev_swap_tick = now;
    g_sec_start_tick = now;
    g_sec_frames = 1;
    uint32_t nominal = (uint32_t)(g_tick_freq / 60ull);
    for (int i = 0; i < 10; i++) {
      g_ticks_ring[i] = nominal;
      blk->FPSticks[i] = nominal;
    }
    g_ticks_filled = 10;
  } else {
    uint64_t dt = now - g_prev_swap_tick;
    g_prev_swap_tick = now;
    if (dt < 1000ull) dt = 1000ull;
    if (dt > g_tick_freq * 2ull) dt = g_tick_freq * 2ull;
    uint32_t dt32 = (uint32_t)dt;
    g_ticks_ring[g_tick_idx] = dt32;
    blk->FPSticks[g_tick_idx] = dt32;
    g_tick_idx = (g_tick_idx + 1u) % 10u;
    if (g_ticks_filled < 10u) g_ticks_filled++;

    uint64_t sum = 0;
    for (unsigned i = 0; i < g_ticks_filled; i++) sum += g_ticks_ring[i];
    if (sum > 0) {
      float avg = (float)((double)g_tick_freq * (double)g_ticks_filled / (double)sum);
      blk->FPSavg = avg;
      if (blk->FPS == 0)
        blk->FPS = (uint8_t)(avg > 255.0f ? 255u : (unsigned)(avg + 0.5f));
    }

    g_sec_frames++;
    if (now - g_sec_start_tick >= g_tick_freq) {
      blk->FPS = (uint8_t)(g_sec_frames > 255u ? 255u : g_sec_frames);
      g_sec_frames = 0;
      g_sec_start_tick = now;
    }
  }

  /* Publish resolution tables (if no viewport/draw hooks fired, seed with swapchain size). */
  if (g_vp_accum[0].calls == 0 && surf_w > 0 && surf_h > 0)
    accum_res(g_vp_accum, surf_w, surf_h);
  if (g_rt_accum[0].calls == 0 && surf_w > 0 && surf_h > 0)
    accum_res(g_rt_accum, surf_w, surf_h);

  /* Copy viewport + render tables; Status Monitor writes renderCalls[0].calls=0xFFFF
   * to request a refresh and waits until calls != 0xFFFF. Since accum_res caps at
   * 0xFFFE, publishing every frame answers immediately and keeps data live. */
  memcpy((void *)blk->viewportCalls, g_vp_accum, sizeof(g_vp_accum));
  memcpy((void *)blk->renderCalls,   g_rt_accum, sizeof(g_rt_accum));
  memset(g_vp_accum, 0, sizeof(g_vp_accum));
  memset(g_rt_accum, 0, sizeof(g_rt_accum));
  (void)g_cur_fbo;

  blk->frameNumber++;
  blk->pluginActive = true;
}
