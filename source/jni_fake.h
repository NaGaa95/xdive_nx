/* jni_fake.h -- fake JNI environment for Unity 2020.3 / IL2CPP
 *
 * Unity is driven from Java (com.unity3d.player.UnityPlayer) through JNI. We
 * have no Java side, so we emulate just enough of a JavaVM/JNIEnv for the
 * engine to register its native methods and resolve its upcalls. The native
 * methods Unity registers via RegisterNatives (nativeRender, nativeResume, ...)
 * are captured here so main.c can invoke them by name to drive the engine.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __JNI_FAKE_H__
#define __JNI_FAKE_H__

#include <stddef.h>
#include <stdint.h>

// passed to JNI_OnLoad and to every native entry point
extern void *fake_vm;  // JavaVM *
extern void *fake_env; // JNIEnv *

extern volatile int jni_quit_requested;

void jni_init(void);

// --- captured native methods (from RegisterNatives) ------------------------
// look up a registered native by its Java method name (e.g. "nativeRender").
// returns NULL if Unity never registered it.
void *jni_get_native(const char *name);
// number of methods captured so far (for diagnostics)
int jni_native_count(void);
// dump the captured table to the debug log
void jni_dump_natives(void);

// fire the captured Choreographer.FrameCallback.doFrame() once (vsync tick) to
// keep Swappy's frame pacer from blocking. Call ~60 Hz from a side thread.
void jni_drive_choreographer(void);

// --- fake Java object constructors -----------------------------------------
void *jni_make_string(const char *utf);
void *jni_make_string_array(int n, const char **strs);
void *jni_make_int_array(int n, const int *vals);
void *jni_make_object(const char *label);

// --- input scheme ----------------------------------------------------------
// The game hides its on-screen controls whenever a gamepad is attached, so the
// fake Switch pad is advertised only while it is the scheme in use. Touching
// the screen detaches it (game shows its touch UI); using the pad re-attaches.
void jni_set_pad_visible(int visible);
int  jni_pad_visible(void);

// Flush any dirty SharedPreferences/PlayerPrefs entries to disk immediately.
void jni_prefs_flush(void);

// Diagnostic counts of dynamically allocated vs reclaimed fake JNI objects.
void jni_get_stats(size_t *live_objs, size_t *freed_objs);

#endif
