/* android_native_input.c -- Switch HID -> Unity input via nativeInjectEvent.
 *
 * Three seamless input modes:
 *   1. Handheld multi-touch: physical touchscreen passes straight through with
 *      full ACTION_POINTER_DOWN / ACTION_POINTER_UP tracking and brief per-finger
 *      dropout debounce. Touching the screen immediately detaches the virtual pad
 *      (releasing held keys and zeroing axes) and hides the virtual cursor.
 *   2. Menu / docked virtual cursor: active when using a controller outside battle
 *      (or when started docked). Left Stick moves cursor, A = tap/drag, B = Back.
 *   3. Battle gamepad: active when using a controller in battle (nx_is_battle_scene).
 *      Advertises a single "Nintendo Switch Pro Controller" InputDevice and feeds
 *      verified libunity axis/button events (matching Table A in libunity+0x179be70).
 *   * Pressing R3 toggles the virtual cursor manually (useful for battle popups,
 *     tutorials, or the virtual-pad layout editor while docked). The override
 *     resets to auto whenever entering or leaving a battle scene.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <switch.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "android_native_input.h"
#include "unity_input.h"
#include "config.h"   /* screen_width / screen_height, config.touchscreen */
#include "util.h"     /* debugPrintf */
#include "jni_fake.h" /* jni_set_pad_visible / jni_pad_visible */

extern int nx_is_battle_scene(void); /* main.c: fault-safe scene/vpad check */

#define TOUCH_FLIP_Y 0   /* Android top-left convention; Unity flips Y internally */
#define PANEL_W 1280.0f
#define PANEL_H 720.0f

/* Short dropout debounce: prevents single dropped panel samples from splitting
 * a held thumb into UP+DOWN (which re-centers VirtualAnalogStick). */
#define TOUCH_RELEASE_FRAMES 2
#define TOUCH_STALE_MAX      4

#define CURSOR_POINTER_ID    99
#define CURSOR_SPEED_PX_S    900.0f
#define STICK_DEADZONE       0.12f
#define CURSOR_DEADZONE      0.14f

typedef struct {
  int   id;
  float x;
  float y;
  int   missing;
} ActivePtr;

static PadState g_pad;
static HidTouchScreenState g_touch;
static int g_inited = 0;

/* Multi-touch state */
static ActivePtr g_ptrs[UI_MAX_POINTERS];
static int g_ptr_n = 0;
static int g_stale_ticks = 0;

/* Controller state */
static uint64_t g_prev_btn = 0;
static uint64_t g_prev_raw_btn = 0;
static float g_prev_axes[UI_AXIS_MAX];
static int g_pad_mode = 0;            /* 1 = user is driving with controller */
static int g_pad_just_attached = 0;   /* defer first event 1 frame after attach */
static int g_prev_in_battle = 0;
static int g_cursor_override = 0;
static int g_cursor_override_val = 0;

/* Virtual cursor state (shared with render thread via atomics for draw) */
static float g_cursor_x = 640.0f;
static float g_cursor_y = 360.0f;
static int   g_cursor_pos_init = 0;
static int   g_cursor_active = 0;     /* 1 = cursor mode was active last frame */
static int   g_prev_cur_a = 0;
static int   g_prev_cur_b = 0;
static int   g_cur_touch_down = 0;    /* synthetic A-button touch is down */
static struct timespec g_last_ts;
static int   g_last_ts_init = 0;

/* Atomic snapshot read by android_native_draw_cursor() on the render thread */
static volatile int g_draw_shown = 0;
static volatile int g_draw_pressed = 0;
static volatile int g_draw_x16 = 640 * 16;
static volatile int g_draw_y16 = 360 * 16;
static volatile int g_draw_w = 1280;
static volatile int g_draw_h = 720;

/* Switch pad button -> Android gamepad keycode. Face buttons map by physical
 * position (Switch A(East)->B, B(South)->A, X(North)->Y, Y(West)->X) ->
 * libunity 0x179bed8: A=0, B=1, X=2, Y=3, L1=4, R1=5, L2=6, R2=7, THUMBL=8,
 * THUMBR=9, START=10, SELECT=11.
 * D-pad is reported via AXIS_HAT_X/Y (libunity sets has_hat and ignores DPAD
 * keys when HAT axes are present in getMotionRanges, avoiding opposing-key
 * release clobbering). StickR (R3) is reserved for the cursor mode toggle. */
static const struct { uint64_t mask; int keycode; } g_btn_map[] = {
  { HidNpadButton_A,      AKEYCODE_BUTTON_B },
  { HidNpadButton_B,      AKEYCODE_BUTTON_A },
  { HidNpadButton_X,      AKEYCODE_BUTTON_Y },
  { HidNpadButton_Y,      AKEYCODE_BUTTON_X },
  { HidNpadButton_L,      AKEYCODE_BUTTON_L1 },
  { HidNpadButton_R,      AKEYCODE_BUTTON_R1 },
  { HidNpadButton_ZL,     AKEYCODE_BUTTON_L2 },
  { HidNpadButton_ZR,     AKEYCODE_BUTTON_R2 },
  { HidNpadButton_Plus,   AKEYCODE_BUTTON_START },
  { HidNpadButton_Minus,  AKEYCODE_BUTTON_SELECT },
  { HidNpadButton_StickL, AKEYCODE_BUTTON_THUMBL },
};

static float stick_norm_dz(int v, float dz) {
  float f = (float)v / 32767.0f;
  if (f >  1.0f) f =  1.0f; else if (f < -1.0f) f = -1.0f;
  float a = f < 0.0f ? -f : f;
  if (a < dz) return 0.0f;
  float scaled = (a - dz) / (1.0f - dz);
  return f < 0.0f ? -scaled : scaled;
}

static void map_touch(float px, float py, float *ox, float *oy) {
  float sx = (float)screen_width  / PANEL_W;
  float sy = (float)screen_height / PANEL_H;
  *ox = px * sx;
#if TOUCH_FLIP_Y
  *oy = (PANEL_H - py) * sy;
#else
  *oy = py * sy;
#endif
}

static void publish_cursor(int shown, int pressed) {
  __atomic_store_n(&g_draw_x16, (int)(g_cursor_x * 16.0f), __ATOMIC_RELAXED);
  __atomic_store_n(&g_draw_y16, (int)(g_cursor_y * 16.0f), __ATOMIC_RELAXED);
  __atomic_store_n(&g_draw_w, screen_width > 0 ? screen_width : 1280, __ATOMIC_RELAXED);
  __atomic_store_n(&g_draw_h, screen_height > 0 ? screen_height : 720, __ATOMIC_RELAXED);
  __atomic_store_n(&g_draw_pressed, pressed ? 1 : 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_draw_shown, shown ? 1 : 0, __ATOMIC_RELEASE);
}

static void release_gamepad(nx_inject_fn inject, void *env, void *thiz) {
  if (!jni_pad_visible()) return;
  for (unsigned i = 0; i < sizeof(g_btn_map) / sizeof(g_btn_map[0]); i++) {
    if (g_prev_btn & g_btn_map[i].mask)
      inject(env, thiz, unity_gamepad_key(AKEY_ACTION_UP, g_btn_map[i].keycode), 0);
  }
  float zeros[UI_AXIS_MAX];
  memset(zeros, 0, sizeof zeros);
  if (memcmp(g_prev_axes, zeros, sizeof zeros) != 0)
    inject(env, thiz, unity_gamepad_motion(zeros), 0);
  g_prev_btn = 0;
  memset(g_prev_axes, 0, sizeof g_prev_axes);
  g_pad_just_attached = 0;
  jni_set_pad_visible(0);
}

static void release_cursor_inputs(nx_inject_fn inject, void *env, void *thiz) {
  if (g_cur_touch_down) {
    int id = CURSOR_POINTER_ID;
    float x = g_cursor_x, y = g_cursor_y;
    inject(env, thiz, unity_motionevent(AMOTION_ACTION_UP, 1, &id, &x, &y), 0);
    g_cur_touch_down = 0;
  }
  if (g_prev_cur_b) {
    inject(env, thiz, unity_keyevent(AKEY_ACTION_UP, AKEYCODE_BACK), 0);
    g_prev_cur_b = 0;
  }
  g_prev_cur_a = 0;
}

static void emit_ptrs(nx_inject_fn inject, void *env, void *thiz, int action);

void android_native_input_release_all(nx_inject_fn inject, void *env, void *thiz) {
  if (!inject) return;
  release_gamepad(inject, env, thiz);
  release_cursor_inputs(inject, env, thiz);
  while (g_ptr_n > 1) {
    emit_ptrs(inject, env, thiz, AMOTION_ACTION_POINTER_UP | ((g_ptr_n - 1) << AMOTION_ACTION_PTR_IDX_SHIFT));
    g_ptr_n--;
  }
  if (g_ptr_n == 1) {
    emit_ptrs(inject, env, thiz, AMOTION_ACTION_UP);
    g_ptr_n = 0;
  }
  g_stale_ticks = 0;
  g_prev_raw_btn = 0;
  g_cursor_active = 0;
  publish_cursor(0, 0);
}

static void emit_ptrs(nx_inject_fn inject, void *env, void *thiz, int action) {
  int ids[UI_MAX_POINTERS];
  float xs[UI_MAX_POINTERS], ys[UI_MAX_POINTERS];
  for (int i = 0; i < g_ptr_n; i++) {
    ids[i] = g_ptrs[i].id;
    xs[i]  = g_ptrs[i].x;
    ys[i]  = g_ptrs[i].y;
  }
  inject(env, thiz, unity_motionevent(action, g_ptr_n, ids, xs, ys), 0);
}

static void remove_ptr(int idx) {
  for (int i = idx; i + 1 < g_ptr_n; i++)
    g_ptrs[i] = g_ptrs[i + 1];
  g_ptr_n--;
}

void android_native_input_init(void) {
  if (g_inited) return;
  g_inited = 1;
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&g_pad);
  hidInitializeTouchScreen();
  input_log_fn = NULL;
  g_cursor_x = (float)screen_width * 0.5f;
  g_cursor_y = (float)screen_height * 0.5f;
  g_cursor_pos_init = 1;
  debugPrintf("[input] HID pad + touchscreen initialized (screen %dx%d, touch=%d, docked=%d, vcursor=%d)\n",
              screen_width, screen_height, config.touchscreen,
              appletGetOperationMode() == AppletOperationMode_Console ? 1 : 0,
              config.virtual_cursor);
}

static float pump_dt(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!g_last_ts_init) {
    g_last_ts = now;
    g_last_ts_init = 1;
    return 1.0f / 60.0f;
  }
  double dt = (double)(now.tv_sec - g_last_ts.tv_sec) +
              (double)(now.tv_nsec - g_last_ts.tv_nsec) * 1e-9;
  g_last_ts = now;
  if (dt < 0.0) dt = 0.0;
  if (dt > 0.05) dt = 0.05;
  return (float)dt;
}

void android_native_input_pump(nx_inject_fn inject, void *env, void *thiz) {
  if (!inject) return;
  if (!g_inited) android_native_input_init();

  const float dt = pump_dt();
  padUpdate(&g_pad);
  const uint64_t btn = padGetButtons(&g_pad);
  const HidAnalogStickState ls = padGetStickPos(&g_pad, 0);
  const HidAnalogStickState rs = padGetStickPos(&g_pad, 1);

  /* ---- 1. Sample handheld touchscreen (when enabled) ---- */
  int n_touch = 0;
  if (config.touchscreen)
    n_touch = hidGetTouchScreenStates(&g_touch, 1);

  int raw_touch_now = (n_touch > 0 && g_touch.count > 0);
  if (raw_touch_now) g_stale_ticks = 0;
  else if (n_touch == 0 && g_ptr_n > 0) g_stale_ticks++;

  int touch_active = raw_touch_now || (g_ptr_n > 0 && (n_touch > 0 || g_stale_ticks <= TOUCH_STALE_MAX));

  /* ---- 2. Detect controller activity & R3 cursor toggle ---- */
  const int r3_now = (btn & HidNpadButton_StickR) ? 1 : 0;
  const int r3_was = (g_prev_raw_btn & HidNpadButton_StickR) ? 1 : 0;
  g_prev_raw_btn = btn;

  const uint64_t dpad_mask = HidNpadButton_Up | HidNpadButton_Down |
                             HidNpadButton_Left | HidNpadButton_Right;
  const uint64_t act_mask = HidNpadButton_A | HidNpadButton_B | HidNpadButton_X | HidNpadButton_Y |
                            HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR |
                            HidNpadButton_Plus | HidNpadButton_Minus |
                            HidNpadButton_StickL | HidNpadButton_StickR | dpad_mask;
  const float lsx = stick_norm_dz(ls.x, STICK_DEADZONE);
  const float lsy = stick_norm_dz(ls.y, STICK_DEADZONE);
  const float rsx = stick_norm_dz(rs.x, STICK_DEADZONE);
  const float rsy = stick_norm_dz(rs.y, STICK_DEADZONE);
  const int pad_active = ((btn & act_mask) != 0) ||
                         lsx != 0.0f || lsy != 0.0f || rsx != 0.0f || rsy != 0.0f;

  const int in_battle = nx_is_battle_scene();
  const int is_loading = nx_is_loading();
  const int is_docked = (appletGetOperationMode() == AppletOperationMode_Console);
  /* Virtual cursor is ONLY needed for touch-only menus when docked (no touchscreen).
   * Never show it during boot/loading, never auto-show it in handheld mode unless
   * explicitly enabled with `virtual_cursor 1`, and disable everywhere if `virtual_cursor -1`. */
  const int cursor_allowed = (config.virtual_cursor >= 0) && !is_loading &&
                             (is_docked || config.virtual_cursor > 0);
  if (in_battle != g_prev_in_battle) {
    g_prev_in_battle = in_battle;
    g_cursor_override = 0; /* reset to auto on battle <-> menu transition */
    release_cursor_inputs(inject, env, thiz);
    if (!in_battle) release_gamepad(inject, env, thiz);
    g_cursor_active = 0;
    publish_cursor(0, 0);
  }

  if (r3_now && !r3_was && cursor_allowed) {
    g_pad_mode = 1;
    int cur_want = g_cursor_override ? g_cursor_override_val : !in_battle;
    g_cursor_override = 1;
    g_cursor_override_val = !cur_want;
    debugPrintf("[input] R3 toggle -> %s mode (battle=%d)\n",
                g_cursor_override_val ? "CURSOR" : "GAMEPAD", in_battle);
  }

  /* ---- 3. Touch wins immediately when a finger is on the panel ---- */
  if (raw_touch_now || (touch_active && !pad_active)) {
    if (g_pad_mode) {
      g_pad_mode = 0;
      g_cursor_override = 0;
    }
    if (g_cursor_active) {
      release_cursor_inputs(inject, env, thiz);
      g_cursor_active = 0;
      publish_cursor(0, 0);
    }
    release_gamepad(inject, env, thiz);
  } else if (g_ptr_n > 0 && !touch_active) {
    /* Stale timeout expired: lift all remaining tracked fingers cleanly */
    while (g_ptr_n > 1) {
      emit_ptrs(inject, env, thiz, AMOTION_ACTION_POINTER_UP | ((g_ptr_n - 1) << AMOTION_ACTION_PTR_IDX_SHIFT));
      g_ptr_n--;
    }
    if (g_ptr_n == 1) {
      emit_ptrs(inject, env, thiz, AMOTION_ACTION_UP);
      g_ptr_n = 0;
    }
    g_stale_ticks = 0;
  }

  /* ---- 4. Pump physical multi-touch ---- */
  if (touch_active) {
    if (n_touch > 0) {
      int c = g_touch.count > UI_MAX_POINTERS ? UI_MAX_POINTERS : (int)g_touch.count;
      int new_ids[UI_MAX_POINTERS];
      float new_xs[UI_MAX_POINTERS], new_ys[UI_MAX_POINTERS];
      for (int i = 0; i < c; i++) {
        new_ids[i] = (int)g_touch.touches[i].finger_id;
        map_touch((float)g_touch.touches[i].x, (float)g_touch.touches[i].y, &new_xs[i], &new_ys[i]);
      }

      int had_down_or_up = 0;
      int moved = 0;

      /* Update existing pointers or mark missing */
      for (int i = 0; i < g_ptr_n; i++) {
        int found = -1;
        for (int j = 0; j < c; j++) {
          if (new_ids[j] == g_ptrs[i].id) { found = j; break; }
        }
        if (found >= 0) {
          if (fabsf(new_xs[found] - g_ptrs[i].x) > 0.25f ||
              fabsf(new_ys[found] - g_ptrs[i].y) > 0.25f)
            moved = 1;
          g_ptrs[i].x = new_xs[found];
          g_ptrs[i].y = new_ys[found];
          g_ptrs[i].missing = 0;
        } else {
          g_ptrs[i].missing++;
        }
      }

      /* Emit UP / POINTER_UP for pointers absent >= TOUCH_RELEASE_FRAMES */
      for (int i = 0; i < g_ptr_n; ) {
        if (g_ptrs[i].missing >= TOUCH_RELEASE_FRAMES) {
          int act = (g_ptr_n > 1)
                  ? (AMOTION_ACTION_POINTER_UP | (i << AMOTION_ACTION_PTR_IDX_SHIFT))
                  : AMOTION_ACTION_UP;
          emit_ptrs(inject, env, thiz, act);
          remove_ptr(i);
          had_down_or_up = 1;
        } else {
          i++;
        }
      }

      /* Emit DOWN / POINTER_DOWN for newly arrived fingers */
      for (int j = 0; j < c; j++) {
        int exists = 0;
        for (int i = 0; i < g_ptr_n; i++) {
          if (g_ptrs[i].id == new_ids[j]) { exists = 1; break; }
        }
        if (!exists && g_ptr_n < UI_MAX_POINTERS) {
          int idx = g_ptr_n++;
          g_ptrs[idx].id = new_ids[j];
          g_ptrs[idx].x  = new_xs[j];
          g_ptrs[idx].y  = new_ys[j];
          g_ptrs[idx].missing = 0;
          int act = (idx == 0)
                  ? AMOTION_ACTION_DOWN
                  : (AMOTION_ACTION_POINTER_DOWN | (idx << AMOTION_ACTION_PTR_IDX_SHIFT));
          emit_ptrs(inject, env, thiz, act);
          had_down_or_up = 1;
        }
      }

      /* Emit MOVE while any pointer remains held */
      if (g_ptr_n > 0 && (moved || !had_down_or_up))
        emit_ptrs(inject, env, thiz, AMOTION_ACTION_MOVE);
    } else if (g_ptr_n > 0) {
      /* Coast on last sample across brief dropout gap */
      emit_ptrs(inject, env, thiz, AMOTION_ACTION_MOVE);
    }
    return;
  }

  /* ---- 5. Controller modes (cursor vs battle gamepad) ---- */
  if (pad_active) g_pad_mode = 1;
  if (!g_pad_mode) return;

  const int want_cursor = cursor_allowed
                        ? (g_cursor_override ? g_cursor_override_val : !in_battle)
                        : 0;

  if (want_cursor) {
    release_gamepad(inject, env, thiz);
    if (!g_cursor_pos_init) {
      g_cursor_x = (float)screen_width * 0.5f;
      g_cursor_y = (float)screen_height * 0.5f;
      g_cursor_pos_init = 1;
    }
    const int a = (btn & HidNpadButton_A) ? 1 : 0;
    const int b = (btn & HidNpadButton_B) ? 1 : 0;
    if (!g_cursor_active) {
      /* Entering cursor mode: sync A/B so the activating press doesn't tap center */
      g_cursor_active = 1;
      g_prev_cur_a = a;
      g_prev_cur_b = b;
      g_cur_touch_down = 0;
    } else {
      const float cx_in = stick_norm_dz(ls.x, CURSOR_DEADZONE);
      const float cy_in = stick_norm_dz(ls.y, CURSOR_DEADZONE);
      const float scale = (float)(screen_height > 0 ? screen_height : 720) / 720.0f;
      const float speed = CURSOR_SPEED_PX_S * scale * dt;
      g_cursor_x += cx_in * speed;
      g_cursor_y -= cy_in * speed;
      if (g_cursor_x < 0.0f) g_cursor_x = 0.0f;
      if (g_cursor_y < 0.0f) g_cursor_y = 0.0f;
      if (g_cursor_x > (float)(screen_width  - 1)) g_cursor_x = (float)(screen_width  - 1);
      if (g_cursor_y > (float)(screen_height - 1)) g_cursor_y = (float)(screen_height - 1);

      int id = CURSOR_POINTER_ID;
      float x = g_cursor_x, y = g_cursor_y;
      if (a && !g_prev_cur_a) {
        inject(env, thiz, unity_motionevent(AMOTION_ACTION_DOWN, 1, &id, &x, &y), 0);
        g_cur_touch_down = 1;
      } else if (a && g_cur_touch_down) {
        inject(env, thiz, unity_motionevent(AMOTION_ACTION_MOVE, 1, &id, &x, &y), 0);
      } else if (!a && g_cur_touch_down) {
        inject(env, thiz, unity_motionevent(AMOTION_ACTION_UP, 1, &id, &x, &y), 0);
        g_cur_touch_down = 0;
      }
      g_prev_cur_a = a;

      if (b && !g_prev_cur_b)
        inject(env, thiz, unity_keyevent(AKEY_ACTION_DOWN, AKEYCODE_BACK), 0);
      else if (!b && g_prev_cur_b)
        inject(env, thiz, unity_keyevent(AKEY_ACTION_UP, AKEYCODE_BACK), 0);
      g_prev_cur_b = b;
    }
    publish_cursor(1, g_cur_touch_down);
    return;
  }

  /* Battle gamepad mode */
  if (g_cursor_active) {
    release_cursor_inputs(inject, env, thiz);
    g_cursor_active = 0;
    publish_cursor(0, 0);
  }

  if (!jni_pad_visible()) {
    g_prev_btn = 0;
    memset(g_prev_axes, 0, sizeof g_prev_axes);
    g_pad_just_attached = 1;
    jni_set_pad_visible(1);
    return; /* give Unity one tick to finish onInputDeviceAdded registration */
  }
  if (g_pad_just_attached) g_pad_just_attached = 0;

  /* Edge-triggered gamepad buttons */
  for (unsigned i = 0; i < sizeof(g_btn_map) / sizeof(g_btn_map[0]); i++) {
    int now = (btn & g_btn_map[i].mask) ? 1 : 0;
    int was = (g_prev_btn & g_btn_map[i].mask) ? 1 : 0;
    if (now != was) {
      inject(env, thiz, unity_gamepad_key(now ? AKEY_ACTION_DOWN : AKEY_ACTION_UP,
                                          g_btn_map[i].keycode), 0);
    }
  }
  g_prev_btn = btn;

  /* Sticks + D-pad hat + triggers -> JOYSTICK MotionEvent on change */
  float axes[UI_AXIS_MAX];
  memset(axes, 0, sizeof axes);
  axes[AMOTION_AXIS_X]        =  lsx;
  axes[AMOTION_AXIS_Y]        = -lsy; /* Android AXIS_Y is DOWN-positive */
  axes[AMOTION_AXIS_Z]        =  rsx;
  axes[AMOTION_AXIS_RZ]       = -rsy;
  axes[AMOTION_AXIS_HAT_X]    = ((btn & HidNpadButton_Right) ? 1.0f : 0.0f) -
                                ((btn & HidNpadButton_Left)  ? 1.0f : 0.0f);
  axes[AMOTION_AXIS_HAT_Y]    = ((btn & HidNpadButton_Down)  ? 1.0f : 0.0f) -
                                ((btn & HidNpadButton_Up)    ? 1.0f : 0.0f);
  axes[AMOTION_AXIS_LTRIGGER] = (btn & HidNpadButton_ZL) ? 1.0f : 0.0f;
  axes[AMOTION_AXIS_RTRIGGER] = (btn & HidNpadButton_ZR) ? 1.0f : 0.0f;
  if (memcmp(axes, g_prev_axes, sizeof axes) != 0) {
    inject(env, thiz, unity_gamepad_motion(axes), 0);
    memcpy(g_prev_axes, axes, sizeof axes);
  }
}

/* ==========================================================================
 * GLES3 virtual cursor overlay (called on render thread before eglSwapBuffers)
 * Uses a dedicated VAO + VBO and saves/restores all modified GL state so
 * Unity's rendering is untouched on both Mesa 20 and Mesa 26 (Zink/NVK).
 * ========================================================================== */
static GLuint cur_link(const char *vs, const char *fs) {
  GLuint v = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(v, 1, &vs, 0);
  glCompileShader(v);
  GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(f, 1, &fs, 0);
  glCompileShader(f);
  GLuint p = glCreateProgram();
  glAttachShader(p, v);
  glAttachShader(p, f);
  glLinkProgram(p);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  glDeleteShader(v);
  glDeleteShader(f);
  if (!ok) { glDeleteProgram(p); return 0; }
  return p;
}

void android_native_draw_cursor(void) {
  if (!__atomic_load_n(&g_draw_shown, __ATOMIC_ACQUIRE)) return;
  EGLContext ctx = eglGetCurrentContext();
  if (ctx == EGL_NO_CONTEXT) return;

  const float gx = (float)__atomic_load_n(&g_draw_x16, __ATOMIC_RELAXED) / 16.0f;
  const float gy = (float)__atomic_load_n(&g_draw_y16, __ATOMIC_RELAXED) / 16.0f;
  const int   gw = __atomic_load_n(&g_draw_w, __ATOMIC_RELAXED);
  const int   gh = __atomic_load_n(&g_draw_h, __ATOMIC_RELAXED);
  const int   pressed = __atomic_load_n(&g_draw_pressed, __ATOMIC_RELAXED);
  if (gw <= 0 || gh <= 0) return;

  static struct {
    EGLContext ctx;
    GLuint prog, vao, vbo;
    GLint feather, color;
    int tried;
  } c;

  if (c.ctx != ctx) {
    /* Context changed/recreated: old GL object names belong to the prior context */
    memset(&c, 0, sizeof c);
    c.ctx = ctx;
  }

  /* Save state that even lazy init (VAO/VBO bind) or draw modifies */
  GLint pprog = 0, pbuf = 0, pvao = 0, pdfbo = 0, prfbo = 0, pvp[4] = {0};
  GLint bsr = 0, bdr = 0, bsa = 0, bda = 0, ber = 0, bea = 0;
  GLboolean cmask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  const GLboolean e_bl = glIsEnabled(GL_BLEND);
  const GLboolean e_dp = glIsEnabled(GL_DEPTH_TEST);
  const GLboolean e_sc = glIsEnabled(GL_SCISSOR_TEST);
  const GLboolean e_cu = glIsEnabled(GL_CULL_FACE);
  const GLboolean e_st = glIsEnabled(GL_STENCIL_TEST);
  glGetIntegerv(GL_CURRENT_PROGRAM, &pprog);
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &pbuf);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &pvao);
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &pdfbo);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prfbo);
  glGetIntegerv(GL_VIEWPORT, pvp);
  glGetIntegerv(GL_BLEND_SRC_RGB, &bsr);
  glGetIntegerv(GL_BLEND_DST_RGB, &bdr);
  glGetIntegerv(GL_BLEND_SRC_ALPHA, &bsa);
  glGetIntegerv(GL_BLEND_DST_ALPHA, &bda);
  glGetIntegerv(GL_BLEND_EQUATION_RGB, &ber);
  glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &bea);
  glGetBooleanv(GL_COLOR_WRITEMASK, cmask);

  if (!c.tried) {
    c.tried = 1;
    c.prog = cur_link(
      "attribute vec2 aPos; attribute vec2 aLocal; varying vec2 vL;"
      "void main(){ vL=aLocal; gl_Position=vec4(aPos,0.0,1.0); }",
      "precision mediump float; varying vec2 vL; uniform float uF; uniform vec3 uC;"
      "void main(){ float d=length(vL);"
      " float a=1.0-smoothstep(1.0-uF,1.0,d);"
      " float core=1.0-smoothstep(0.68-uF,0.68+uF,d);"
      " gl_FragColor=vec4(mix(vec3(0.04,0.06,0.12),uC,core), a*0.90); }");
    if (c.prog) {
      GLint a_pos = glGetAttribLocation(c.prog, "aPos");
      GLint a_loc = glGetAttribLocation(c.prog, "aLocal");
      c.feather = glGetUniformLocation(c.prog, "uF");
      c.color   = glGetUniformLocation(c.prog, "uC");
      glGenVertexArrays(1, &c.vao);
      glGenBuffers(1, &c.vbo);
      glBindVertexArray(c.vao);
      glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
      glBufferData(GL_ARRAY_BUFFER, 4 * 4 * sizeof(GLfloat), NULL, GL_DYNAMIC_DRAW);
      if (a_pos >= 0) {
        glEnableVertexAttribArray((GLuint)a_pos);
        glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)0);
      }
      if (a_loc >= 0) {
        glEnableVertexAttribArray((GLuint)a_loc);
        glVertexAttribPointer((GLuint)a_loc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
      }
    }
  }

  if (c.prog && c.vao && c.vbo) {
    const float cx = (gx / (float)gw) * 2.0f - 1.0f;
    const float cy = 1.0f - (gy / (float)gh) * 2.0f;
    const float r  = (pressed ? 14.0f : 16.0f) * ((float)(gw > gh ? gw : gh) / 1280.0f);
    const float rx = (r / (float)gw) * 2.0f;
    const float ry = (r / (float)gh) * 2.0f;
    const GLfloat verts[16] = {
      cx - rx, cy - ry, -1.0f, -1.0f,
      cx + rx, cy - ry,  1.0f, -1.0f,
      cx - rx, cy + ry, -1.0f,  1.0f,
      cx + rx, cy + ry,  1.0f,  1.0f,
    };
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glViewport(0, 0, (GLsizei)gw, (GLsizei)gh);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(c.prog);
    glUniform1f(c.feather, 2.5f / r);
    if (pressed) glUniform3f(c.color, 0.25f, 0.82f, 1.0f);
    else         glUniform3f(c.color, 0.96f, 0.98f, 1.0f);
    glBindVertexArray(c.vao);
    glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  }

  glBindVertexArray((GLuint)pvao);
  glBindBuffer(GL_ARRAY_BUFFER, (GLuint)pbuf);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)pdfbo);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prfbo);
  glUseProgram((GLuint)pprog);
  glViewport(pvp[0], pvp[1], pvp[2], pvp[3]);
  glColorMask(cmask[0], cmask[1], cmask[2], cmask[3]);
  glBlendEquationSeparate((GLenum)ber, (GLenum)bea);
  glBlendFuncSeparate((GLenum)bsr, (GLenum)bdr, (GLenum)bsa, (GLenum)bda);
  if (!e_bl) glDisable(GL_BLEND);
  if (e_dp)  glEnable(GL_DEPTH_TEST);
  if (e_sc)  glEnable(GL_SCISSOR_TEST);
  if (e_cu)  glEnable(GL_CULL_FACE);
  if (e_st)  glEnable(GL_STENCIL_TEST);
}
