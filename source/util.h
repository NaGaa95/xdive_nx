/* util.h -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>

int debugPrintf(char *text, ...);
void debugFlush(void);
void debugForceLog(int on);

void cpu_boost(int on);
void perf_init_handheld_460(void);
int nx_is_loading(void);

int ret0(void);
int retm1(void);

// Install a zeroed bionic-style TLS block in TPIDR_EL0 for the current thread.
// The Android libs read their stack-guard cookie (and a few slots) from
// TPIDR_EL0; libnx/newlib instead use TPIDRRO_EL0, so this doesn't disturb
// them. Must run on every thread that executes .so code (main + each spawned
// pthread). Returns the block (leaked on thread exit by design).
void *install_bionic_tls(void);

static inline void* armGetTlsRw(void) {
  void* ret;
  __asm__ ("mrs %x[data], s3_3_c13_c0_2" : [data] "=r" (ret));
  return ret;
}

static inline void armSetTlsRw(void *addr) {
  __asm__  ("msr s3_3_c13_c0_2, %0" : : "r"(addr));
}

static inline uint64_t umin(uint64_t a, uint64_t b) {
  return (a < b) ? a : b;
}

#endif
