/* unity_input.h -- fake android.view.MotionEvent / KeyEvent for nativeInjectEvent
 *
 * Mega Man X DiVE (Unity 2020.3.41f1 / IL2CPP) drives touch input the same way
 * every Android Unity build does: com.unity3d.player.UnityPlayer.nativeInjectEvent
 * (env, thiz, InputEvent[, deviceId]) hands the engine a Java input-event jobject,
 * which libunity then queries back through JNI. The MotionEvent getters it resolves
 * (the standard framework API) are:
 *   MotionEvent: getAction getActionMasked getActionIndex getPointerCount
 *                getPointerId getX getY getRawX getRawY getPressure getSize
 *                getOrientation getEventTime getDownTime getToolType getButtonState
 *                getFlags getHistorySize getMetaState
 *   KeyEvent:    getAction getKeyCode getRepeatCount getMetaState getUnicodeChar getFlags
 *   InputEvent:  getDeviceId getSource   (shared base; both kinds answer these)
 *
 * We hand back a stateful handle whose getters read values stashed by the
 * constructors. Injection is synchronous (the engine reads the event fully during
 * the nativeInjectEvent call) EXCEPT that libunity copies the event via
 * MotionEvent.obtain() and reads that copy across frames -- so obtain() must return
 * a *separate* copy (unity_motionevent_obtain), and a single reused handle is fine
 * for the in-call reads.
 *
 * INTEGRATION into xdive's jni_fake.c (differs from vln_nx: xdive's FakeID carries
 * only {name,sig}, NO class, and GetObjectClass(event) returns a generic "class").
 * So route by RECEIVER, not class name -- the tag on our handle is exact:
 *   CallInt/LongMethod[V]  : if (input_owns_recv(obj)) return input_dispatch_int(obj,id,va);
 *   CallFloatMethod[V]     : if (input_owns_recv(obj)) return input_dispatch_float(obj,id,va);
 *   IsInstanceOf           : if (input_owns_recv(obj)) classify via input_recv_is_motion();
 *   CallStaticObjectMethod : MotionEvent.obtain(src) -> unity_motionevent_obtain(src);
 *
 * This file is host-compilable plain C (no libnx); the per-frame HID read + inject
 * lives in android_native_input.c.
 */
#ifndef UNITY_INPUT_H
#define UNITY_INPUT_H

#include <stdarg.h>
#include <stdint.h>

#define UI_MAX_POINTERS 10

/* Android action / source / keycode constants (frameworks/native input.h) */
#define AMOTION_ACTION_DOWN          0
#define AMOTION_ACTION_UP            1
#define AMOTION_ACTION_MOVE          2
#define AMOTION_ACTION_CANCEL        3
#define AMOTION_ACTION_POINTER_DOWN  5
#define AMOTION_ACTION_POINTER_UP    6
#define AMOTION_ACTION_MASK          0xff
#define AMOTION_ACTION_PTR_IDX_SHIFT 8
#define AINPUT_SOURCE_TOUCHSCREEN    0x1002
#define AINPUT_SOURCE_KEYBOARD       0x0101
#define AMOTION_TOOL_TYPE_UNKNOWN    0
#define AMOTION_TOOL_TYPE_FINGER     1
#define AKEY_ACTION_DOWN             0
#define AKEY_ACTION_UP               1
#define AKEYCODE_BACK                4

/* ---- gamepad (controller) support -------------------------------------------
 * A physical controller is an Android InputDevice with SOURCE_GAMEPAD|JOYSTICK.
 * Buttons arrive as KeyEvents (BUTTON and DPAD keycodes, source GAMEPAD); sticks,
 * triggers and the dpad-hat arrive as JOYSTICK MotionEvents whose getAxisValue(axis)
 * the engine reads. The Switch pad is mapped to this in android_native_input.c. */
#define AINPUT_SOURCE_GAMEPAD        0x00000401
#define AINPUT_SOURCE_JOYSTICK       0x01000010
#define AINPUT_SOURCE_DPAD           0x00000201
#define GAMEPAD_DEVICE_ID            0x10   /* matches the faked InputDevice in jni_fake.c */

/* KeyEvent keycodes (android.view.KeyEvent) */
#define AKEYCODE_DPAD_UP             19
#define AKEYCODE_DPAD_DOWN           20
#define AKEYCODE_DPAD_LEFT           21
#define AKEYCODE_DPAD_RIGHT          22
#define AKEYCODE_DPAD_CENTER         23
#define AKEYCODE_BUTTON_A            96
#define AKEYCODE_BUTTON_B            97
#define AKEYCODE_BUTTON_X            99
#define AKEYCODE_BUTTON_Y            100
#define AKEYCODE_BUTTON_L1           102
#define AKEYCODE_BUTTON_R1           103
#define AKEYCODE_BUTTON_L2           104
#define AKEYCODE_BUTTON_R2           105
#define AKEYCODE_BUTTON_THUMBL       106
#define AKEYCODE_BUTTON_THUMBR       107
#define AKEYCODE_BUTTON_START        108
#define AKEYCODE_BUTTON_SELECT       109
#define AKEYCODE_BUTTON_MODE         110

/* MotionEvent joystick axes (android.view.MotionEvent AXIS_*) */
#define AMOTION_AXIS_X               0
#define AMOTION_AXIS_Y               1
#define AMOTION_AXIS_Z               11
#define AMOTION_AXIS_RX              12
#define AMOTION_AXIS_RY              13
#define AMOTION_AXIS_RZ              14
#define AMOTION_AXIS_HAT_X           15
#define AMOTION_AXIS_HAT_Y           16
#define AMOTION_AXIS_LTRIGGER        17
#define AMOTION_AXIS_RTRIGGER        18
#define AMOTION_AXIS_GAS             22
#define AMOTION_AXIS_BRAKE           23
#define UI_AXIS_MAX                  48   /* axes[] size (covers all of the above) */

/* constructors -> opaque jobject (the reused handle). action already encodes the
 * pointer index in its high byte for POINTER_DOWN/UP. */
void *unity_motionevent(int action, int count,
                        const int *ids, const float *xs, const float *ys);
void *unity_keyevent(int action, int keycode);
/* gamepad button as a KeyEvent (source GAMEPAD, device GAMEPAD_DEVICE_ID). */
void *unity_gamepad_key(int action, int keycode);
/* gamepad sticks/triggers/dpad-hat as a JOYSTICK MotionEvent (ACTION_MOVE). axes
 * is a UI_AXIS_MAX float array indexed by AMOTION_AXIS_*; the engine reads it back
 * via getAxisValue(axis). */
void *unity_gamepad_motion(const float *axes);
/* MotionEvent.obtain(src) copy factory -- returns a separate copy of src (or src
 * unchanged if it isn't one of ours). */
void *unity_motionevent_obtain(void *src);

/* dispatch hooks (called from jni_fake.c) */
int       input_owns_class(const char *cls);      /* class-name match (fallback) */
int       input_owns_recv (const void *recv);     /* true if recv is our event handle */
int       input_recv_is_motion(const void *recv); /* true if recv is a MotionEvent */
uint64_t  input_dispatch_int  (void *recv, const void *id, va_list va); /* int + long getters */
float     input_dispatch_float(void *recv, const void *id, va_list va); /* float getters */
uint64_t  input_dispatch_int_a  (void *recv, const void *id, const void *args); /* jvalue[] variant */
float     input_dispatch_float_a(void *recv, const void *id, const void *args); /* jvalue[] variant */

/* ---- touch diagnostics ---------------------------------------------------
 * The host wires input_log_fn -> debugPrintf (NULL keeps this file host-
 * compilable and silent). input_log_budget gates per-gesture spam: the host
 * resets it to N on each touch DOWN; every logged getter call decrements it.
 * This shows, for one tap, the exact ordered set of MotionEvent methods the
 * engine queries back -- i.e. whether nativeInjectEvent reached the reader at
 * all, and which getters it actually calls. */
extern int  (*input_log_fn)(char *fmt, ...);
extern int   input_log_budget;

#endif /* UNITY_INPUT_H */
