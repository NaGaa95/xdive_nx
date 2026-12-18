/* unity_input.c -- fake MotionEvent / KeyEvent backing nativeInjectEvent.
 * See unity_input.h for the method surface (taken from libunity.so) and wiring.
 * Style mirrors jni_fake.c. Host-compilable plain C (no libnx).
 *
 * Ported from vln_nx/source/unity_input.c. The one xdive-specific change: the
 * FakeID mirror below matches xdive's jni_fake.c FakeID layout
 *   { uint32_t tag; char name[96]; char sig[160]; }
 * which has NO class field (vln_nx's had one) -- routing is by receiver, so the
 * class name was never needed here anyway. */

#include <string.h>
#include <time.h>
#include "unity_input.h"

/* Must match jni_fake.c's FakeID EXACTLY (offsets matter -- id is that pool
 * object). xdive's FakeID is {tag, name[96], sig[160]} with no class. */
struct FakeID { uint32_t tag; char name[96]; char sig[160]; };

enum { UI_TAG = 0x55494531 /*'UIE1'*/, KIND_MOTION, KIND_KEY };

typedef struct {
  uint32_t tag; int kind;
  int   action;                 /* raw action (masked | ptrindex<<8)        */
  int   count;
  int   ids[UI_MAX_POINTERS];
  float xs [UI_MAX_POINTERS];
  float ys [UI_MAX_POINTERS];
  int   keycode;                /* KeyEvent                                 */
  int   source;                 /* AINPUT_SOURCE_* (touchscreen/keyboard/gamepad/joystick) */
  int   device_id;              /* getDeviceId -> correlates to the faked InputDevice       */
  float axes[UI_AXIS_MAX];      /* joystick axis values (getAxisValue)                      */
  int64_t time_ms;
  int64_t down_time_ms;
} UEvent;

/* Ring of event handles: libunity's QueueInputEvent (libunity+0x6b60d8) clones
 * MotionEvents via MotionEvent.obtain(), but queues KeyEvent jobjects directly
 * without cloning and reads them asynchronously on UnityMain. A single reused
 * g_ev got overwritten whenever two buttons changed in the same frame or when a
 * joystick MotionEvent followed a KeyEvent UP (clobbering KEY_UP into MOTION ->
 * dropped multi-button presses and stuck buttons like Shoot). Give every event
 * its own immutable slot in a 256-entry atomic ring. */
#define UI_EVENT_RING_SIZE 256u
#define UI_EVENT_RING_MASK (UI_EVENT_RING_SIZE - 1u)
static UEvent   g_ev_ring[UI_EVENT_RING_SIZE];
static unsigned g_ev_ring_i;
static int64_t g_touch_down_ms;
static int64_t g_key_down_ms;

static UEvent *alloc_uevent(void) {
  UEvent *e = &g_ev_ring[__atomic_fetch_add(&g_ev_ring_i, 1, __ATOMIC_RELAXED) & UI_EVENT_RING_MASK];
  memset(e, 0, sizeof *e);
  return e;
}

/* ---- touch diagnostics (see unity_input.h) ---- */
int (*input_log_fn)(char *fmt, ...) = 0;
int   input_log_budget = 0;
#define ILOG(...) do { if (input_log_fn && input_log_budget > 0) { \
                         input_log_budget--; input_log_fn(__VA_ARGS__); } } while (0)

static int64_t now_ms(void){
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
  return (int64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}
static int  has(const char *s,const char *sub){ return strstr(s,sub)!=NULL; }

/* ---- constructors ------------------------------------------------------- */
void *unity_motionevent(int action,int count,const int *ids,const float *xs,const float *ys){
  UEvent *e=alloc_uevent();
  e->tag=UI_TAG; e->kind=KIND_MOTION; e->action=action; e->time_ms=now_ms();
  int masked = action & AMOTION_ACTION_MASK;
  if (masked == AMOTION_ACTION_DOWN || g_touch_down_ms == 0) g_touch_down_ms = e->time_ms;
  e->down_time_ms = g_touch_down_ms;
  e->source=AINPUT_SOURCE_TOUCHSCREEN; e->device_id=0;
  if (count>UI_MAX_POINTERS) count=UI_MAX_POINTERS;
  e->count=count;
  for (int i=0;i<count;i++){ e->ids[i]=ids?ids[i]:i; e->xs[i]=xs?xs[i]:0; e->ys[i]=ys?ys[i]:0; }
  return e;
}
void *unity_keyevent(int action,int keycode){
  UEvent *e=alloc_uevent();
  e->tag=UI_TAG; e->kind=KIND_KEY; e->action=action; e->keycode=keycode; e->time_ms=now_ms();
  if (action == AKEY_ACTION_DOWN || g_key_down_ms == 0) g_key_down_ms = e->time_ms;
  e->down_time_ms = g_key_down_ms;
  e->source=AINPUT_SOURCE_KEYBOARD; e->device_id=0;
  return e;
}
/* gamepad button -> KeyEvent (source GAMEPAD so the engine treats it as a controller
 * button, mapping to Input.GetKey(KeyCode.JoystickButtonN) / the game's pad reader). */
void *unity_gamepad_key(int action,int keycode){
  UEvent *e=alloc_uevent();
  e->tag=UI_TAG; e->kind=KIND_KEY; e->action=action; e->keycode=keycode; e->time_ms=now_ms();
  if (action == AKEY_ACTION_DOWN || g_key_down_ms == 0) g_key_down_ms = e->time_ms;
  e->down_time_ms = g_key_down_ms;
  /* Android tags a pad's D-pad keys with SOURCE_DPAD on top of SOURCE_GAMEPAD. */
  e->source = (keycode >= AKEYCODE_DPAD_UP && keycode <= AKEYCODE_DPAD_CENTER)
            ? (AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_DPAD) : AINPUT_SOURCE_GAMEPAD;
  e->device_id=GAMEPAD_DEVICE_ID;
  return e;
}
/* gamepad sticks/triggers/dpad-hat -> JOYSTICK MotionEvent (ACTION_MOVE). The engine
 * reads getAxisValue(AXIS_*) back; axes[] is copied whole. */
void *unity_gamepad_motion(const float *axes){
  UEvent *e=alloc_uevent();
  e->tag=UI_TAG; e->kind=KIND_MOTION; e->action=AMOTION_ACTION_MOVE; e->time_ms=now_ms();
  e->down_time_ms = e->time_ms;
  e->source=AINPUT_SOURCE_JOYSTICK; e->device_id=GAMEPAD_DEVICE_ID;
  e->count=1; e->ids[0]=0;                 /* one pointer, like the real thing */
  if (axes) for (int i=0;i<UI_AXIS_MAX;i++) e->axes[i]=axes[i];
  /* Android reports AXIS_X/AXIS_Y of a joystick event through getX/getY too. */
  e->xs[0]=e->axes[AMOTION_AXIS_X]; e->ys[0]=e->axes[AMOTION_AXIS_Y];
  return e;
}

/* MotionEvent.obtain(MotionEvent src): Android's copy factory. Return a fresh
 * ring slot copy so queued MotionEvents stay independent of the source slot. */
void *unity_motionevent_obtain(void *src){
  UEvent *s = src;
  if (!s || s->tag!=UI_TAG) return src;          /* not ours -> passthrough     */
  UEvent *d = alloc_uevent();
  *d = *s;
  return d;
}

/* ---- ownership ---------------------------------------------------------- */
int input_owns_class(const char *cls){
  return has(cls,"view/MotionEvent") || has(cls,"view/KeyEvent") ||
         has(cls,"view/InputEvent");
}
/* Route by receiver, not class name: GetObjectClass() on our event handle
 * reports a generic class, so class-name routing misses every getter the engine
 * resolves via GetObjectClass(event). The tag is unique to our UEvent handle,
 * so this is exact. */
int input_owns_recv(const void *recv){
  const UEvent *e = recv; return e && e->tag==UI_TAG;
}
/* For instanceof classification by nativeInjectEvent: true if our handle is a
 * MotionEvent (vs KeyEvent). Caller must have checked input_owns_recv first. */
int input_recv_is_motion(const void *recv){
  const UEvent *e = recv; return e && e->tag==UI_TAG && e->kind==KIND_MOTION;
}

static int sig_takes_int(const struct FakeID *id){
  return id && id->sig[0]=='(' && id->sig[1]=='I';
}
static int first_int_a(const struct FakeID *id, const void *args){
  if (!args || !sig_takes_int(id)) return 0;
  int32_t v = 0; memcpy(&v, args, sizeof v); return (int)v;
}

/* ---- int / long getters ------------------------------------------------- */
static uint64_t input_dispatch_int_core(UEvent *e, const struct FakeID *id, int arg0){
  const char *m=id->name;
  ILOG("    [in.i] %s  (sig=%s)\n", m, id->sig);
  if (!e || e->tag!=UI_TAG) return 0;

  /* shared InputEvent base */
  if (has(m,"getDeviceId"))  return (uint64_t)e->device_id;
  if (has(m,"getSource"))    return (uint64_t)e->source;
  if (has(m,"getDownTime"))  return (uint64_t)e->down_time_ms; /* long */
  if (has(m,"getEventTime")) return (uint64_t)e->time_ms;      /* long */
  if (has(m,"getMetaState")) return 0;
  if (has(m,"getFlags"))     return 0;

  if (e->kind==KIND_MOTION){
    if (has(m,"getActionMasked")) return (uint64_t)(e->action & AMOTION_ACTION_MASK);
    if (has(m,"getActionIndex"))  return (uint64_t)((e->action>>AMOTION_ACTION_PTR_IDX_SHIFT)&0xff);
    if (has(m,"getAction"))       return (uint64_t)e->action;
    if (has(m,"getPointerCount")) return (uint64_t)e->count;
    if (has(m,"getPointerId"))    return (uint64_t)((arg0>=0&&arg0<e->count)?e->ids[arg0]:0);
    if (has(m,"getToolType"))
      return (e->source==AINPUT_SOURCE_JOYSTICK) ? AMOTION_TOOL_TYPE_UNKNOWN
                                                 : AMOTION_TOOL_TYPE_FINGER;
    if (has(m,"getButtonState"))  return 0;
    if (has(m,"getHistorySize"))  return 0;     /* no batched history -> engine skips getHistorical* */
    return 0;
  }
  /* KeyEvent */
  if (has(m,"getKeyCode"))     return (uint64_t)e->keycode;
  if (has(m,"getAction"))      return (uint64_t)e->action;
  if (has(m,"getRepeatCount")) return 0;
  if (has(m,"getUnicodeChar")||has(m,"GetUnicodeChar")) return 0;
  return 0;
}

uint64_t input_dispatch_int(void *recv, const void *id_, va_list va){
  const struct FakeID *id = id_;
  int arg0 = sig_takes_int(id) ? va_arg(va, int) : 0;
  return input_dispatch_int_core(recv, id, arg0);
}
uint64_t input_dispatch_int_a(void *recv, const void *id_, const void *args){
  const struct FakeID *id = id_;
  return input_dispatch_int_core(recv, id, first_int_a(id, args));
}

/* ---- float getters ------------------------------------------------------ */
static float input_dispatch_float_core(UEvent *e, const struct FakeID *id, int arg0){
  const char *m=id->name;
  ILOG("    [in.f] %s  (sig=%s)\n", m, id->sig);
  if (!e || e->tag!=UI_TAG) return 0.0f;
  /* gamepad joystick axis: getAxisValue(int axis[, int pointer]) -- axis is the 1st int arg */
  if (has(m,"getAxisValue"))
    return (arg0>=0 && arg0<UI_AXIS_MAX) ? e->axes[arg0] : 0.0f;
  if (e->kind!=KIND_MOTION) return 0.0f;
  if (has(m,"getXPrecision") || has(m,"getYPrecision")) return 1.0f;
  int i = arg0;
  if (i<0 || i>=e->count) i=0;
  if (has(m,"getRawX")||has(m,"getX")) return e->count? e->xs[i] : 0.0f;
  if (has(m,"getRawY")||has(m,"getY")) return e->count? e->ys[i] : 0.0f;
  if (has(m,"getPressure"))   return 1.0f;
  if (has(m,"getSize"))       return 0.1f;
  if (has(m,"getOrientation"))return 0.0f;
  return 0.0f;
}

float input_dispatch_float(void *recv, const void *id_, va_list va){
  const struct FakeID *id = id_;
  int arg0 = sig_takes_int(id) ? va_arg(va, int) : 0;
  return input_dispatch_float_core(recv, id, arg0);
}
float input_dispatch_float_a(void *recv, const void *id_, const void *args){
  const struct FakeID *id = id_;
  return input_dispatch_float_core(recv, id, first_int_a(id, args));
}
