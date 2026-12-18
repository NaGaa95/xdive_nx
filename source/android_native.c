/* android_native.c -- Android NDK shims Unity needs beyond libc/EGL
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <EGL/egl.h> // eglGetProcAddress (resolve the full GLES API for dlsym)

#include "util.h"
#include "so_util.h"
#include "android_native.h"
#include "imports.h"

// ---------------------------------------------------------------------------
// ANativeWindow extra
// ---------------------------------------------------------------------------

void *ANativeWindow_acquire_fake(void *win) {
  return win; // single shared NWindow; refcounting is a no-op
}

int AAsset_openFileDescriptor64_fake(void *asset, int64_t *start, int64_t *len) {
  // Unity uses this to mmap assets directly; we serve assets through
  // AAsset_read instead, so report "not an fd-backed asset"
  (void)asset;
  if (start) *start = 0;
  if (len) *len = 0;
  return -1;
}

// ---------------------------------------------------------------------------
// ALooper -- Unity's render/event threads call this; a single opaque token is
// enough because we never deliver real fd events (input comes via JNI).
// ---------------------------------------------------------------------------

static int fake_looper_token;

void *ALooper_prepare_fake(int opts) {
  (void)opts;
  return &fake_looper_token;
}

void *ALooper_forThread_fake(void) {
  return &fake_looper_token;
}

void ALooper_acquire_fake(void *looper) { (void)looper; }
void ALooper_release_fake(void *looper) { (void)looper; }

int ALooper_pollAll_fake(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
  (void)timeoutMillis;
  if (outFd) *outFd = 0;
  if (outEvents) *outEvents = 0;
  if (outData) *outData = NULL;
  return -3; // ALOOPER_POLL_TIMEOUT: nothing to report
}

void ALooper_wake_fake(void *looper) { (void)looper; }

// ---------------------------------------------------------------------------
// ASensor -- no physical sensors; report "no default sensor" everywhere so the
// engine falls back to a zero accelerometer.
// ---------------------------------------------------------------------------

static int fake_sensor_mgr;

void *ASensorManager_getInstance_fake(void) { return &fake_sensor_mgr; }
void *ASensorManager_getDefaultSensor_fake(void *mgr, int type) { (void)mgr; (void)type; return NULL; }
int   ASensorManager_getSensorList_fake(void *mgr, void ***list) { (void)mgr; if (list) *list = NULL; return 0; }
void *ASensorManager_createEventQueue_fake(void *mgr, void *looper, int ident, void *cb, void *data) {
  (void)mgr; (void)looper; (void)ident; (void)cb; (void)data; return NULL;
}
int   ASensorManager_destroyEventQueue_fake(void *mgr, void *queue) { (void)mgr; (void)queue; return 0; }
int   ASensorEventQueue_enableSensor_fake(void *queue, void *sensor) { (void)queue; (void)sensor; return -1; }
int   ASensorEventQueue_disableSensor_fake(void *queue, void *sensor) { (void)queue; (void)sensor; return -1; }
int   ASensorEventQueue_setEventRate_fake(void *queue, void *sensor, int32_t usec) { (void)queue; (void)sensor; (void)usec; return -1; }
int   ASensorEventQueue_hasEvents_fake(void *queue) { (void)queue; return 0; }
int   ASensorEventQueue_getEvents_fake(void *queue, void *events, size_t count) { (void)queue; (void)events; (void)count; return 0; }
const char *ASensor_getName_fake(void *sensor) { (void)sensor; return "none"; }
const char *ASensor_getVendor_fake(void *sensor) { (void)sensor; return "none"; }
int   ASensor_getType_fake(void *sensor) { (void)sensor; return 0; }
float ASensor_getResolution_fake(void *sensor) { (void)sensor; return 0.0f; }
int   ASensor_getMinDelay_fake(void *sensor) { (void)sensor; return 0; }

// ---------------------------------------------------------------------------
// dynamic linker over the loaded so_modules
// ---------------------------------------------------------------------------

#define RTLD_DEFAULT ((void *)0)
#define DLOPEN_GLOBAL ((void *)-1) // sentinel handle = "search every module"

void *dlopen_fake(const char *filename, int flag) {
  (void)flag;
  if (!filename)
    return DLOPEN_GLOBAL; // dlopen(NULL) = handle to the global scope
  so_module *m = so_find_module_by_name(filename);
  debugPrintf("dlopen(%s) -> %p\n", filename, (void *)m);
  // Returning a non-NULL handle even when we don't have the module keeps the
  // engine's "is this lib present?" probes happy; dlsym just won't find syms.
  return m ? (void *)m : DLOPEN_GLOBAL;
}

int dlclose_fake(void *handle) {
  (void)handle;
  return 0;
}

void *dlsym_fake(void *handle, const char *symbol) {
  so_module *mod = NULL;
  if (handle && handle != DLOPEN_GLOBAL && handle != RTLD_DEFAULT)
    mod = (so_module *)handle;
  uintptr_t addr = so_find_export_global(mod, symbol);
  // Only trust the export search if it points into a real loaded module:
  // so_find_export_global returns a bogus value for symbols a module merely
  // IMPORTS (e.g. glGetString). For those, fall back to our import table, which
  // holds the real libc/GLES/EGL shims -- the engine dlopen()s libGLESv2.so and
  // dlsym()s glGetString/glGetIntegerv then CALLS them, so a wrong address here
  // is a guaranteed crash (PC jumps into garbage, as it did at libGLESv2 load).
  if (addr && so_find_module_by_addr((void *)addr)) {
    debugPrintf("dlsym(%s) -> %p\n", symbol, (void *)addr);
    return (void *)addr;
  }
  uintptr_t shim = dynlib_find_export(symbol);
  if (shim) {
    debugPrintf("dlsym(%s) -> %p [shim]\n", symbol, (void *)shim);
    return (void *)shim;
  }
  // The engine dlopen()s libGLESv2.so and dlsym()s the WHOLE GLES API (~150
  // entry points), not just the few in our static import table. Hand those to
  // mesa's eglGetProcAddress, which resolves every core + extension GL function.
  if (!strncmp(symbol, "gl", 2) || !strncmp(symbol, "egl", 3)) {
    void *p = (void *)eglGetProcAddress(symbol);
    if (p) {
      debugPrintf("dlsym(%s) -> %p [egl]\n", symbol, p);
      return p;
    }
  }
  // genuinely unresolved: return NULL (not the bogus export-search value) so the
  // engine sees "missing" rather than calling into garbage
  debugPrintf("dlsym(%s) -> NULL [missing]\n", symbol);
  return NULL;
}

// matches bionic's Dl_info layout
typedef struct {
  const char *dli_fname;
  void *dli_fbase;
  const char *dli_sname;
  void *dli_saddr;
} Dl_info_fake;

int dladdr_fake(const void *addr, void *info) {
  Dl_info_fake *di = info;
  if (!di)
    return 0;
  so_module *m = so_find_module_by_addr(addr);
  if (!m) {
    memset(di, 0, sizeof(*di));
    return 0;
  }
  di->dli_fname = m->name;
  di->dli_fbase = m->load_virtbase;
  di->dli_sname = NULL; // nearest-symbol resolution not implemented
  di->dli_saddr = NULL;
  return 1;
}

char *dlerror_fake(void) {
  return NULL;
}
