/* util.c -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#include "util.h"
#include "config.h"

#ifdef DEBUG_NXLINK

static int s_nxlinkSock = -1;

static void initNxLink(void) {
  if (R_FAILED(socketInitializeDefault()))
    return;
  s_nxlinkSock = nxlinkStdio();
  if (s_nxlinkSock < 0)
    socketExit();
}

static void deinitNxLink(void) {
  if (s_nxlinkSock >= 0) {
    close(s_nxlinkSock);
    socketExit();
    s_nxlinkSock = -1;
  }
}

void userAppInit(void) {
  initNxLink();
}

void userAppExit(void) {
  deinitNxLink();
}

#endif

#ifdef DEBUG_LOG
static FILE *s_logf = NULL;
static int  s_since_flush = 0;
static unsigned s_total_logs = 0;
static Mutex s_log_lock;
static volatile int s_force_log = 0;
#endif

void debugForceLog(int on) {
#ifdef DEBUG_LOG
  __atomic_store_n(&s_force_log, on ? 1 : 0, __ATOMIC_RELEASE);
#else
  (void)on;
#endif
}

int debugPrintf(char *text, ...) {
#ifdef DEBUG_LOG
  if (!config.debug_log && !__atomic_load_n(&s_force_log, __ATOMIC_ACQUIRE))
    return 0;
  va_list list;

  mutexLock(&s_log_lock);
  if (!s_logf) {
    s_logf = fopen(LOG_NAME, "a");
    if (s_logf) setvbuf(s_logf, NULL, _IOFBF, 0x4000);
  }
  if (s_logf) {
    va_start(list, text);
    vfprintf(s_logf, text, list);
    va_end(list);
    s_total_logs++;
    if (s_total_logs < 2500 || ++s_since_flush >= 64) { fflush(s_logf); s_since_flush = 0; }
  }
  mutexUnlock(&s_log_lock);
#else
  (void)text;
#endif
  return 0;
}

// Force the buffered log out to the SD card.
void debugFlush(void) {
#ifdef DEBUG_LOG
  if (mutexTryLock(&s_log_lock)) {
    if (s_logf) { fflush(s_logf); s_since_flush = 0; }
    mutexUnlock(&s_log_lock);
  }
#endif
}

// Official Horizon handheld 460.8 MHz GPU profile (Cpu1020MhzGpu460MhzEmc1331Mhz).
// Falls back to 384 MHz GPU (0x00020004) on older firmware if needed.
#define NX_PERF_CFG_HANDHELD_460 0x92220008u
#define NX_PERF_CFG_HANDHELD_384 0x00020004u

static u32 s_handheld_perf_cfg = NX_PERF_CFG_HANDHELD_460;

void perf_init_handheld_460(void) {
  Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, NX_PERF_CFG_HANDHELD_460);
  if (R_SUCCEEDED(rc)) {
    s_handheld_perf_cfg = NX_PERF_CFG_HANDHELD_460;
    debugPrintf("[perf] handheld GPU profile set to 460.8 MHz (0x%08x)\n", NX_PERF_CFG_HANDHELD_460);
  } else {
    Result rc2 = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, NX_PERF_CFG_HANDHELD_384);
    if (R_SUCCEEDED(rc2))
      s_handheld_perf_cfg = NX_PERF_CFG_HANDHELD_384;
    debugPrintf("[perf] handheld 460MHz rc=0x%x -> fallback 384MHz (0x%08x) rc=0x%x\n",
                (unsigned)rc, NX_PERF_CFG_HANDHELD_384, (unsigned)rc2);
  }
}

// boost the CPU to 1785MHz while loading (deduplicated)
void cpu_boost(int on) {
  static volatile int s_boost_state = -1;
  int want = on ? 1 : 0;
  int prev = __atomic_exchange_n(&s_boost_state, want, __ATOMIC_ACQ_REL);
  if (prev == want) return;
  appletSetCpuBoostMode(want ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
  if (!want) {
    /* Re-assert handheld GPU profile after exiting FastLoad mode. */
    apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, s_handheld_perf_cfg);
  }
  debugPrintf("[perf] CPU boost %s\n", want ? "ON (1785 MHz FastLoad)" : "OFF (Normal / handheld GPU)");
}

int ret0(void) { return 0; }

int retm1(void) { return -1; }

void *install_bionic_tls(void) {
  // [0x000..0x100) bionic slots (stack-guard at +40 etc.); [0x100..) holds our
  // custom pthread-key values (see imports.c). The libs have no PT_TLS, so
  // there is no native thread_local template to copy.
  void *tls = calloc(1, 0x1000);
  if (tls)
    armSetTlsRw(tls);
  return tls;
}
