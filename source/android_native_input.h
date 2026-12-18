/* android_native_input.h -- Switch HID -> Unity nativeInjectEvent pump.
 *
 * Handheld: true multi-touch passthrough (DOWN / POINTER_DOWN / MOVE /
 * POINTER_UP / UP) with short per-finger dropout debounce.
 * Controller: automatic mode switching driven by nx_is_battle_scene():
 *   - Menus / non-battle: Left Stick drives a virtual cursor, A = tap/drag,
 *     B = Android Back (drawn via android_native_draw_cursor before swap).
 *   - Battle: full Switch gamepad mapped to Unity via Android InputDevice.
 *   - R3 (right stick click): manual override toggle between cursor and pad.
 *
 * libnx-dependent (not host-compilable).
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */
#ifndef __ANDROID_NATIVE_INPUT_H__
#define __ANDROID_NATIVE_INPUT_H__

#include <stdint.h>

/* recovered nativeInjectEvent: (JNIEnv* env, jobject thiz, jobject InputEvent, int) -> jboolean */
typedef uint8_t (*nx_inject_fn)(void *env, void *thiz, void *event, int deviceId);

/* one-time: configure the pad + touchscreen. Safe to call once before the loop. */
void android_native_input_init(void);

/* per-frame: read HID, build MotionEvent/KeyEvent(s), and inject them. Call once
 * per frame from the render loop before nativeRender. No-op if inject is NULL. */
void android_native_input_pump(nx_inject_fn inject, void *env, void *thiz);

/* Release all held gamepad buttons, zero axes, lift cursor/touch pointers.
 * Call when the applet loses focus (HOME button) so no input stays stuck. */
void android_native_input_release_all(nx_inject_fn inject, void *env, void *thiz);

/* Draw the virtual cursor overlay into the default backbuffer right before
 * eglSwapBuffers (called from imports.c). No-op when cursor is hidden. */
void android_native_draw_cursor(void);

#endif /* __ANDROID_NATIVE_INPUT_H__ */
