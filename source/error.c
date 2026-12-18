/* error.c -- error handler
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <switch.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "util.h"
#include "config.h"
#include "error.h"

void fatal_error(const char *fmt, ...) {
  // capture the message and mirror it to the trace log so failures that happen
  // before/instead of reaching the screen are still recoverable after the run
  char msg[1024];
  va_list list;
  va_start(list, fmt);
  vsnprintf(msg, sizeof(msg), fmt, list);
  va_end(list);
  debugPrintf("FATAL: %s\n", msg);
  FILE *lf = fopen(LOG_NAME, "a");
  if (lf) { fprintf(lf, "FATAL: %s\n", msg); fclose(lf); }

  PadState pad;
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&pad);

  consoleInit(NULL);

  printf("%s", msg);

  printf("\n\nPress A to exit.");

  consoleUpdate(NULL);

  while (appletMainLoop()) {
    padUpdate(&pad);
    const u64 keys = padGetButtonsDown(&pad);
    if (keys & HidNpadButton_A) break;
    consoleUpdate(NULL);          // also throttles to vsync, so no busy-spin
    svcSleepThread(16000000ULL);  // ~16 ms, belt-and-suspenders
  }

  consoleExit(NULL);
  exit(1);
}
