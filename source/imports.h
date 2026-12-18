/* imports.h -- .so import resolution table
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __IMPORTS_H__
#define __IMPORTS_H__

#include <stdio.h>
#include "so_util.h"

extern DynLibFunction dynlib_functions[];
extern size_t dynlib_numfunctions;
uintptr_t dynlib_find_export(const char *name);

extern FILE *stderr_fake;

void update_imports(void);

/* Recent GL buffer lifecycle + active-call snapshot, used by the fatal guest
 * exception handler. Safe to call without taking the diagnostic mutex. */
void gl_diag_dump(void);

/* Boehm GC stop-the-world thread registry + register-root hook (imports.c). */
void gc_register_thread(unsigned long pt, unsigned int h);
void gc_unregister_thread(unsigned long pt);
void gc_install_reg_root_hook(void);
void gc_get_stats(unsigned long *suspends, unsigned long *restarts);

/* Memory pool telemetry for periodic diagnostics (imports.c). */
void oc_get_stats(size_t *live_mb, size_t *pool_mb, size_t *reclaimed_mb,
                  size_t *mmap_used_mb, size_t *mmap_total_mb);

#endif
