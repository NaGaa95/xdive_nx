/* android_native.h -- Android NDK shims Unity needs beyond libc/EGL
 *
 * ALooper / ASensor are stubbed (Unity polls them for the accelerometer and
 * its event loop; we feed input through nativeInjectEvent instead). dlopen/
 * dlsym/dladdr map onto the already-loaded so_modules. ANativeWindow_acquire
 * and AAsset_openFileDescriptor64 round out the set in libc_shim.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __ANDROID_NATIVE_H__
#define __ANDROID_NATIVE_H__

#include <stdint.h>

// --- ANativeWindow extras (the rest live in libc_shim) ---------------------
void *ANativeWindow_acquire_fake(void *win);

// --- AAsset extra ----------------------------------------------------------
int AAsset_openFileDescriptor64_fake(void *asset, int64_t *start, int64_t *len);

// --- ALooper (event loop) --------------------------------------------------
void *ALooper_prepare_fake(int opts);
void *ALooper_forThread_fake(void);
void ALooper_acquire_fake(void *looper);
void ALooper_release_fake(void *looper);
int ALooper_pollAll_fake(int timeoutMillis, int *outFd, int *outEvents, void **outData);
void ALooper_wake_fake(void *looper);

// --- ASensor (accelerometer; stubbed, no real sensors on Switch) -----------
void *ASensorManager_getInstance_fake(void);
void *ASensorManager_getDefaultSensor_fake(void *mgr, int type);
int   ASensorManager_getSensorList_fake(void *mgr, void ***list);
void *ASensorManager_createEventQueue_fake(void *mgr, void *looper, int ident, void *cb, void *data);
int   ASensorManager_destroyEventQueue_fake(void *mgr, void *queue);
int   ASensorEventQueue_enableSensor_fake(void *queue, void *sensor);
int   ASensorEventQueue_disableSensor_fake(void *queue, void *sensor);
int   ASensorEventQueue_setEventRate_fake(void *queue, void *sensor, int32_t usec);
int   ASensorEventQueue_hasEvents_fake(void *queue);
int   ASensorEventQueue_getEvents_fake(void *queue, void *events, size_t count);
const char *ASensor_getName_fake(void *sensor);
const char *ASensor_getVendor_fake(void *sensor);
int   ASensor_getType_fake(void *sensor);
float ASensor_getResolution_fake(void *sensor);
int   ASensor_getMinDelay_fake(void *sensor);

// --- dynamic linker over so_modules ----------------------------------------
void *dlopen_fake(const char *filename, int flag);
int   dlclose_fake(void *handle);
void *dlsym_fake(void *handle, const char *symbol);
int   dladdr_fake(const void *addr, void *info); // Dl_info *
char *dlerror_fake(void);

#endif
