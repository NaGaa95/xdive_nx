/* jni_fake.c -- fake JNI environment for Unity 2020.3 / IL2CPP
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <time.h> // System.nanoTime / currentTimeMillis (CallStaticLongMethod)
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "libc_shim.h"
#include "jni_fake.h"
#include "unity_input.h"   // fake MotionEvent/KeyEvent backing nativeInjectEvent

#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

typedef uint64_t juint;

// ---------------------------------------------------------------------------
// fake object model (tagged so the engine can round-trip our handles)
// ---------------------------------------------------------------------------

enum {
  TAG_OBJECT = 0x4f424a31, // 'OBJ1'
  TAG_STRING = 0x53545231, // 'STR1'
  TAG_OBJARR = 0x4f415231, // 'OAR1'
  TAG_PRIARR = 0x50415231, // 'PAR1'
  TAG_ID     = 0x4d494431, // 'MID1'
};

// FakeObject doubles as an InputStream / Scanner: open() loads an asset's bytes
// into data[], the Scanner ctor inherits them, and next() hands them back as a
// Java String. This is how Unity reads bin/Data/boot.config on Android.
typedef struct {
  uint32_t tag;
  uint32_t lrefs;
  uint32_t grefs;
  uint8_t  immortal;
  uint8_t  data_owned;
  char label[96];
  char  *data;       // payload bytes (asset/scanner buffer), or NULL
  size_t data_len;
  size_t data_pos;   // read cursor
  uint64_t nptr;     // JNIBridge native delegate ptr (interface proxies), or 0
} FakeObject;
typedef struct {
  uint32_t tag;
  uint32_t lrefs;
  uint32_t grefs;
  uint8_t  immortal;
  uint8_t  flags;
  char *utf;
} FakeString;
typedef struct {
  uint32_t tag;
  uint32_t lrefs;
  uint32_t grefs;
  uint8_t  immortal;
  uint8_t  owns_items;
  int len;
  void **items;
} FakeObjArray;
typedef struct {
  uint32_t tag;
  uint32_t lrefs;
  uint32_t grefs;
  uint8_t  immortal;
  uint8_t  flags;
  int len;
  int elem_size;
  void *data;
} FakePriArray;
typedef struct { uint32_t tag; char name[96]; char sig[160]; } FakeID;

typedef struct {
  uint32_t tag;
  uint32_t lrefs;
  uint32_t grefs;
  uint8_t  immortal;
  uint8_t  flags;
} JniRefHdr;

volatile int jni_quit_requested = 0;

static Mutex g_jni_lock;
static Mutex g_prefs_lock;
static Mutex g_pad_lock;

/* ---- Per-thread JNI local-ref frames & refcounted reclamation -------------- */
#define JNI_MAX_THREADS 64
#define JNI_MAX_FRAMES  32
#define JNI_MAX_LOCALS  2048

typedef struct {
  volatile u64 tid; /* 0 = free, UINT64_MAX = claiming */
  int frame_depth;
  int frame_base[JNI_MAX_FRAMES];
  int local_count;
  void *locals[JNI_MAX_LOCALS];
} JniThreadState;

static JniThreadState g_jni_threads[JNI_MAX_THREADS];
static volatile size_t g_jni_live_objs;
static volatile size_t g_jni_freed_objs;

void jni_get_stats(size_t *live_objs, size_t *freed_objs) {
  if (live_objs)  *live_objs  = __atomic_load_n(&g_jni_live_objs,  __ATOMIC_RELAXED);
  if (freed_objs) *freed_objs = __atomic_load_n(&g_jni_freed_objs, __ATOMIC_RELAXED);
}

static JniThreadState *jni_thread_state(int create) {
  u64 tid = 0;
  svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  if (!tid) return NULL;
  for (int i = 0; i < JNI_MAX_THREADS; i++) {
    if (__atomic_load_n(&g_jni_threads[i].tid, __ATOMIC_ACQUIRE) == tid)
      return &g_jni_threads[i];
  }
  if (!create) return NULL;
  for (int i = 0; i < JNI_MAX_THREADS; i++) {
    u64 exp = 0;
    if (__atomic_compare_exchange_n(&g_jni_threads[i].tid, &exp, UINT64_MAX,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      g_jni_threads[i].frame_depth = 0;
      g_jni_threads[i].local_count = 0;
      __atomic_store_n(&g_jni_threads[i].tid, tid, __ATOMIC_RELEASE);
      return &g_jni_threads[i];
    }
  }
  return NULL;
}

static int jni_is_dynamic_ref(void *obj) {
  if (!obj || input_owns_recv(obj)) return 0;
  JniRefHdr *h = (JniRefHdr *)obj;
  if (h->tag != TAG_OBJECT && h->tag != TAG_STRING &&
      h->tag != TAG_OBJARR && h->tag != TAG_PRIARR)
    return 0;
  return !h->immortal;
}

static void jni_drop_local(void *obj);

static void jni_free_ref(void *obj) {
  JniRefHdr *h = (JniRefHdr *)obj;
  uint32_t tag = h->tag;
  h->tag = 0;
  if (tag == TAG_OBJECT) {
    FakeObject *o = (FakeObject *)obj;
    if (o->data_owned && o->data) free(o->data);
    if (!strcmp(o->label, "java/util/Map$Entry") && o->nptr)
      jni_drop_local((void *)(uintptr_t)o->nptr);
    free(o);
  } else if (tag == TAG_STRING) {
    FakeString *s = (FakeString *)obj;
    free(s->utf);
    free(s);
  } else if (tag == TAG_OBJARR) {
    FakeObjArray *a = (FakeObjArray *)obj;
    if (a->owns_items && a->items) {
      for (int i = 0; i < a->len; i++)
        jni_drop_local(a->items[i]);
    }
    free(a->items);
    free(a);
  } else if (tag == TAG_PRIARR) {
    FakePriArray *a = (FakePriArray *)obj;
    free(a->data);
    free(a);
  }
  __atomic_sub_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&g_jni_freed_objs, 1, __ATOMIC_RELAXED);
}

static void jni_drop_local(void *obj) {
  if (!jni_is_dynamic_ref(obj)) return;
  JniRefHdr *h = (JniRefHdr *)obj;
  uint32_t prev = __atomic_load_n(&h->lrefs, __ATOMIC_ACQUIRE);
  while (prev > 0) {
    if (__atomic_compare_exchange_n(&h->lrefs, &prev, prev - 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      if (prev == 1 && __atomic_load_n(&h->grefs, __ATOMIC_ACQUIRE) == 0)
        jni_free_ref(obj);
      return;
    }
  }
}

static void jni_push_frame_slot(void *obj) {
  if (!jni_is_dynamic_ref(obj)) return;
  JniThreadState *ts = jni_thread_state(0);
  if (ts && ts->frame_depth > 0 && ts->local_count < JNI_MAX_LOCALS)
    ts->locals[ts->local_count++] = obj;
}

static void *jni_retain_local(void *obj) {
  if (!jni_is_dynamic_ref(obj)) return obj;
  JniRefHdr *h = (JniRefHdr *)obj;
  __atomic_add_fetch(&h->lrefs, 1, __ATOMIC_ACQ_REL);
  jni_push_frame_slot(obj);
  return obj;
}

/* ---- Interned short-string & singleton object pools (zero per-call alloc) --- */
#define ISTR_MAX       1024
#define ISTR_BUCKETS   2048
#define ISTR_MAX_LEN   128

typedef struct {
  FakeString s;
  char buf[ISTR_MAX_LEN + 1];
} InternStr;

static InternStr g_istr_pool[ISTR_MAX];
static int16_t   g_istr_hash[ISTR_BUCKETS]; /* 0 = empty, else index+1 */
static int       g_istr_count;

static uint32_t fnv1a(const char *s, size_t len) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint8_t)s[i];
    h *= 16777619u;
  }
  return h;
}

#define MAX_SINGLETONS 64
static FakeObject g_singletons[MAX_SINGLETONS];
static int g_singleton_count;

static void *intern_singleton(const char *label) {
  const char *lbl = label ? label : "obj";
  mutexLock(&g_jni_lock);
  for (int i = 0; i < g_singleton_count; i++) {
    if (!strcmp(g_singletons[i].label, lbl)) {
      void *hit = &g_singletons[i];
      mutexUnlock(&g_jni_lock);
      return hit;
    }
  }
  if (g_singleton_count < MAX_SINGLETONS) {
    FakeObject *o = &g_singletons[g_singleton_count++];
    memset(o, 0, sizeof(*o));
    o->tag = TAG_OBJECT;
    o->immortal = 1;
    strncpy(o->label, lbl, sizeof(o->label) - 1);
    mutexUnlock(&g_jni_lock);
    return o;
  }
  mutexUnlock(&g_jni_lock);
  return jni_make_object(lbl);
}

typedef struct { const char *tag, *lang, *country, *iso3l, *iso3c; } NxLocale;
static NxLocale g_loc = { "en-US", "en", "US", "eng", "USA" };

static void nx_init_locale(void) {
  static const NxLocale k_zh_tw = { "zh-TW", "zh", "TW", "zho", "TWN" };
  static const NxLocale k_zh_cn = { "zh-CN", "zh", "CN", "zho", "CHN" };
  static const NxLocale k_ja    = { "ja-JP", "ja", "JP", "jpn", "JPN" };
  static const NxLocale k_en    = { "en-US", "en", "US", "eng", "USA" };
  static const NxLocale k_th    = { "th-TH", "th", "TH", "tha", "THA" };
  static const NxLocale k_pt    = { "pt-BR", "pt", "BR", "por", "BRA" };
  static const NxLocale k_es    = { "es-ES", "es", "ES", "spa", "ESP" };
  static const NxLocale k_fr    = { "fr-FR", "fr", "FR", "fra", "FRA" };
  static const NxLocale k_de    = { "de-DE", "de", "DE", "deu", "DEU" };
  /* Explicit config.language override (1..9 matches game's enums.Language) */
  switch (config.language) {
    case 1: g_loc = k_zh_tw; return;
    case 2: g_loc = k_zh_cn; return;
    case 3: g_loc = k_ja;    return;
    case 4: g_loc = k_en;    return;
    case 5: g_loc = k_th;    return;
    case 6: g_loc = k_pt;    return;
    case 7: g_loc = k_es;    return;
    case 8: g_loc = k_fr;    return;
    case 9: g_loc = k_de;    return;
    default: break;
  }
  if (R_SUCCEEDED(setInitialize())) {
    u64 code = 0;
    SetLanguage lang = SetLanguage_ENUS;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &lang))) {
      switch (lang) {
        case SetLanguage_ZHTW:
        case SetLanguage_ZHHANT: g_loc = k_zh_tw; break;
        case SetLanguage_ZHCN:
        case SetLanguage_ZHHANS: g_loc = k_zh_cn; break;
        case SetLanguage_JA:     g_loc = k_ja;    break;
        case SetLanguage_PT:
        case SetLanguage_PTBR:   g_loc = k_pt;    break;
        case SetLanguage_ES:
        case SetLanguage_ES419:  g_loc = k_es;    break;
        case SetLanguage_FR:
        case SetLanguage_FRCA:   g_loc = k_fr;    break;
        case SetLanguage_DE:     g_loc = k_de;    break;
        default:                 g_loc = k_en;    break;
      }
    }
    setExit();
  }
}

static FakeObject *jni_make_object_raw(const char *label, int track_frame) {
  FakeObject *o = calloc(1, sizeof(*o));
  if (!o) return NULL;
  o->tag = TAG_OBJECT;
  o->lrefs = 1;
  strncpy(o->label, label ? label : "obj", sizeof(o->label) - 1);
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  if (track_frame) jni_push_frame_slot(o);
  return o;
}

void *jni_make_object(const char *label) {
  return jni_make_object_raw(label, 1);
}

static void *jni_make_string_raw(const char *utf, int track_frame) {
  const char *u = utf ? utf : "";
  size_t len = strlen(u);
  if (len <= ISTR_MAX_LEN) {
    uint32_t slot = fnv1a(u, len) & (ISTR_BUCKETS - 1);
    mutexLock(&g_jni_lock);
    for (unsigned probe = 0; probe < ISTR_BUCKETS; probe++) {
      int16_t idx = g_istr_hash[slot];
      if (idx == 0) {
        if (g_istr_count < ISTR_MAX) {
          int ni = g_istr_count++;
          InternStr *is = &g_istr_pool[ni];
          memset(&is->s, 0, sizeof(is->s));
          is->s.tag = TAG_STRING;
          is->s.immortal = 1;
          memcpy(is->buf, u, len + 1);
          is->s.utf = is->buf;
          g_istr_hash[slot] = (int16_t)(ni + 1);
          mutexUnlock(&g_jni_lock);
          return &is->s;
        }
        break;
      }
      InternStr *is = &g_istr_pool[idx - 1];
      if (!strcmp(is->buf, u)) {
        mutexUnlock(&g_jni_lock);
        return &is->s;
      }
      slot = (slot + 1u) & (ISTR_BUCKETS - 1);
    }
    mutexUnlock(&g_jni_lock);
  }
  FakeString *s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->tag = TAG_STRING;
  s->lrefs = 1;
  s->utf = strdup(u);
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  if (track_frame) jni_push_frame_slot(s);
  return s;
}

void *jni_make_string(const char *utf) {
  return jni_make_string_raw(utf, 1);
}

void *jni_make_string_array(int n, const char **strs) {
  FakeObjArray *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->tag = TAG_OBJARR;
  a->lrefs = 1;
  a->owns_items = 1;
  a->len = n;
  a->items = calloc(n ? n : 1, sizeof(void *));
  for (int i = 0; i < n; i++)
    a->items[i] = jni_make_string_raw(strs[i], 0);
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  jni_push_frame_slot(a);
  return a;
}

/* InputDevice.getMotionRanges(): static pooled MotionRange objects + list. */
static const int g_pad_axes[] = {
  AMOTION_AXIS_X,     AMOTION_AXIS_Y,        AMOTION_AXIS_Z,        AMOTION_AXIS_RZ,
  AMOTION_AXIS_HAT_X, AMOTION_AXIS_HAT_Y,    AMOTION_AXIS_LTRIGGER, AMOTION_AXIS_RTRIGGER,
};
#define PAD_AXIS_COUNT ((int)(sizeof(g_pad_axes) / sizeof(g_pad_axes[0])))

static FakeObject   g_mr_objs[PAD_AXIS_COUNT];
static void        *g_mr_items[PAD_AXIS_COUNT];
static FakeObjArray g_mr_list;
static volatile int g_mr_ready;

static void nx_mr_ensure(void) {
  if (__atomic_load_n(&g_mr_ready, __ATOMIC_ACQUIRE)) return;
  mutexLock(&g_jni_lock);
  if (!g_mr_ready) {
    for (int i = 0; i < PAD_AXIS_COUNT; i++) {
      memset(&g_mr_objs[i], 0, sizeof(g_mr_objs[i]));
      g_mr_objs[i].tag = TAG_OBJECT;
      g_mr_objs[i].immortal = 1;
      strncpy(g_mr_objs[i].label, "android.view.InputDevice$MotionRange",
              sizeof(g_mr_objs[i].label) - 1);
      g_mr_objs[i].nptr = (uint64_t)(g_pad_axes[i] + 1);
      g_mr_items[i] = &g_mr_objs[i];
    }
    memset(&g_mr_list, 0, sizeof(g_mr_list));
    g_mr_list.tag = TAG_OBJARR;
    g_mr_list.immortal = 1;
    g_mr_list.len = PAD_AXIS_COUNT;
    g_mr_list.items = g_mr_items;
    __atomic_store_n(&g_mr_ready, 1, __ATOMIC_RELEASE);
  }
  mutexUnlock(&g_jni_lock);
}

static int nx_pad_has_axis(int axis) {
  for (int i = 0; i < PAD_AXIS_COUNT; i++) if (g_pad_axes[i] == axis) return 1;
  return 0;
}
/* the axis rides in nptr (+1 so axis 0 stays distinguishable from "unset") */
static void *nx_make_motionrange(int axis) {
  nx_mr_ensure();
  for (int i = 0; i < PAD_AXIS_COUNT; i++)
    if (g_pad_axes[i] == axis) return &g_mr_objs[i];
  return NULL;
}
static void *nx_make_motionrange_list(void) {
  nx_mr_ensure();
  static unsigned mr_logs;
  if (__atomic_fetch_add(&mr_logs, 1, __ATOMIC_RELAXED) < 4)
    debugPrintf("JNI: InputDevice.getMotionRanges() -> %d axes\n", PAD_AXIS_COUNT);
  return &g_mr_list;
}

static volatile int g_pad_visible = 0;   /* touch until the pad is used */

static int g_devids_empty_buf[1] = { 0 };
static int g_devids_pad_buf[1]   = { GAMEPAD_DEVICE_ID };
static FakePriArray g_devids_empty = { TAG_PRIARR, 0, 0, 1, 0, 0, sizeof(int), g_devids_empty_buf };
static FakePriArray g_devids_pad   = { TAG_PRIARR, 0, 0, 1, 0, 1, sizeof(int), g_devids_pad_buf };

static void *nx_get_device_ids_arr(void) {
  return g_pad_visible ? (void *)&g_devids_pad : (void *)&g_devids_empty;
}

/* java.util.Iterator over one of our object arrays.  Unity walks
 * getMotionRanges() with iterator()/hasNext()/next(), NOT size()/get(i), so
 * returning null here read back zero axes even with a full range list. */
static void *nx_make_iterator(void *arr) {
  FakeObject *it = jni_make_object("java.util.Iterator");
  if (it) { it->nptr = (uint64_t)(uintptr_t)arr; it->data_pos = 0; }
  return it;
}
static FakeObjArray *nx_iter_array(void *obj) {
  FakeObject *it = obj;
  if (!it || it->tag != TAG_OBJECT || !strstr(it->label, "Iterator")) return NULL;
  FakeObjArray *a = (FakeObjArray *)(uintptr_t)it->nptr;
  return (a && a->tag == TAG_OBJARR) ? a : NULL;
}
static int nx_iter_has_next(void *obj) {
  FakeObjArray *a = nx_iter_array(obj);
  return a ? (((FakeObject *)obj)->data_pos < (size_t)a->len) : 0;
}
static void *nx_iter_next(void *obj) {
  FakeObjArray *a = nx_iter_array(obj);
  FakeObject *it = obj;
  if (!a || it->data_pos >= (size_t)a->len) return NULL;
  return jni_retain_local(a->items[it->data_pos++]);
}

void *jni_make_int_array(int n, const int *vals) {
  FakePriArray *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->tag = TAG_PRIARR;
  a->lrefs = 1;
  a->len = n;
  a->elem_size = sizeof(int);
  a->data = calloc(n ? n : 1, sizeof(int));
  if (vals && a->data)
    memcpy(a->data, vals, n * sizeof(int));
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  jni_push_frame_slot(a);
  return a;
}

// Load an "APK asset" straight from the on-disk game dir (cwd is the game dir,
// so the path Unity passes -- e.g. "bin/Data/boot.config" -- resolves directly).
static char *load_asset(const char *path, size_t *out_len) {
  if (!path) return NULL;
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0) { fclose(f); return NULL; }
  char *buf = malloc((size_t)n + 1);
  if (!buf) { fclose(f); return NULL; }
  size_t rd = fread(buf, 1, (size_t)n, f);
  fclose(f);
  buf[rd] = 0;
  if (out_len) *out_len = rd;
  return buf;
}

// An object that carries a byte payload (InputStream / Scanner).
static void *jni_make_stream(const char *label, char *data, size_t len) {
  FakeObject *o = jni_make_object_raw(label ? label : "stream", 1);
  if (!o) { free(data); return NULL; }
  o->data = data;
  o->data_owned = (data != NULL);
  o->data_len = len;
  o->data_pos = 0;
  return o;
}

static const char *obj_str(void *jstr) {
  FakeString *s = jstr;
  if (s && s->tag == TAG_STRING)
    return s->utf;
  return "<not-a-string>";
}

static const char *obj_label(void *o) {
  FakeObject *f = o;
  if (f && f->tag == TAG_OBJECT)
    return f->label;
  return "?";
}

// ---------------------------------------------------------------------------
// method / field ID pool (IDs are dispatched by name + signature)
// ---------------------------------------------------------------------------

#define MAX_IDS 1024
static FakeID id_pool[MAX_IDS];
static int id_count = 0;

static FakeID *get_id(const char *name, const char *sig) {
  const char *nn = name ? name : "";
  const char *ss = sig ? sig : "";
  mutexLock(&g_jni_lock);
  for (int i = 0; i < id_count; i++) {
    if (!strcmp(id_pool[i].name, nn) && !strcmp(id_pool[i].sig, ss)) {
      FakeID *found = &id_pool[i];
      mutexUnlock(&g_jni_lock);
      return found;
    }
  }
  if (id_count >= MAX_IDS) {
    mutexUnlock(&g_jni_lock);
    debugPrintf("JNI: id pool exhausted!\n");
    return &id_pool[0];
  }
  FakeID *id = &id_pool[id_count++];
  id->tag = TAG_ID;
  strncpy(id->name, nn, sizeof(id->name) - 1);
  strncpy(id->sig, ss, sizeof(id->sig) - 1);
  mutexUnlock(&g_jni_lock);
  if (name && (!strcmp(name, "newInterfaceProxy") || !strcmp(name, "runOnUiThread") ||
               !strcmp(name, "post") || !strcmp(name, "postDelayed") ||
               !strcmp(name, "invoke") || !strcmp(name, "run") ||
               !strcmp(name, "setMessage") || !strcmp(name, "setTitle") ||
               !strcmp(name, "setPositiveButton") || !strcmp(name, "setNegativeButton") ||
               !strcmp(name, "show") || !strcmp(name, "create")))
    debugPrintf("JNI: methodID %s %s\n", name, sig ? sig : "");
  return id;
}

#define MAX_CLASSES 256
static FakeObject *class_pool[MAX_CLASSES];
static int class_count = 0;

static void *intern_class_ex(const char *name, int *is_new) {
  const char *n = name ? name : "class";
  if (is_new) *is_new = 0;
  mutexLock(&g_jni_lock);
  for (int i = 0; i < class_count; i++) {
    if (!strcmp(class_pool[i]->label, n)) {
      void *found = class_pool[i];
      mutexUnlock(&g_jni_lock);
      return found;
    }
  }
  FakeObject *c = calloc(1, sizeof(*c));
  if (c) {
    c->tag = TAG_OBJECT;
    c->immortal = 1;
    strncpy(c->label, n, sizeof(c->label) - 1);
    if (class_count < MAX_CLASSES)
      class_pool[class_count++] = c;
    if (is_new) *is_new = 1;
  }
  mutexUnlock(&g_jni_lock);
  return c;
}

static void *intern_class(const char *name) {
  return intern_class_ex(name, NULL);
}

// ---------------------------------------------------------------------------
// captured native methods (Unity registers these in libunity JNI_OnLoad)
// ---------------------------------------------------------------------------

// JNINativeMethod as the ABI lays it out
typedef struct {
  const char *name;
  const char *signature;
  void *fnPtr;
} JNINativeMethod;

#define MAX_NATIVES 512
typedef struct { char cls[96]; char name[96]; char sig[160]; void *fn; } JniNative;
static JniNative natives[MAX_NATIVES];
static int natives_count = 0;

void *jni_get_native(const char *name) {
  mutexLock(&g_jni_lock);
  for (int i = 0; i < natives_count; i++) {
    if (!strcmp(natives[i].name, name)) {
      void *fn = natives[i].fn;
      mutexUnlock(&g_jni_lock);
      return fn;
    }
  }
  mutexUnlock(&g_jni_lock);
  debugPrintf("JNI: native '%s' not registered\n", name);
  return NULL;
}

int jni_native_count(void) {
  mutexLock(&g_jni_lock);
  int n = natives_count;
  mutexUnlock(&g_jni_lock);
  return n;
}

void jni_dump_natives(void) {
  mutexLock(&g_jni_lock);
  debugPrintf("JNI: %d native methods registered:\n", natives_count);
  for (int i = 0; i < natives_count; i++)
    debugPrintf("  [%s] %s %s -> %p\n",
        natives[i].cls, natives[i].name, natives[i].sig, natives[i].fn);
  mutexUnlock(&g_jni_lock);
}

// ---------------------------------------------------------------------------
// upcall dispatch -- Unity calls back into Java (UnityPlayer, AudioManager,
// Display, Build, AssetPackManager, ...) mostly via il2cpp AndroidJavaObject.
// For now we log and return safe defaults; specific returns get added as the
// boot trace reveals which calls the engine actually depends on.
// ---------------------------------------------------------------------------

// Fire a JNIBridge interface proxy's method by calling libil2cpp's registered
// native `invoke` -- this is how a posted Runnable or a dialog-button listener
// calls back into the engine's C# delegate. Without it the game posts work to
// the (nonexistent) UI thread and blocks forever. Guarded against deep
// recursion since a fired callback can post more callbacks.
static volatile int jni_invoke_depth = 0;
static void *run_proxy(void *proxy, const char *iface, const char *method, const char *sig) {
  FakeObject *p = proxy;
  if (!p || p->tag != TAG_OBJECT || !p->nptr) return NULL;
  void *(*invoke)(void *, void *, int64_t, void *, void *, void *) =
      (void *)jni_get_native("invoke");
  if (!invoke) { debugPrintf("JNI: no native 'invoke'\n"); return NULL; }
  int depth = __atomic_add_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
  if (depth > 16) {
    __atomic_sub_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
    debugPrintf("JNI: invoke depth cap, dropping %s.%s\n", iface, method);
    return NULL;
  }
  debugPrintf("JNI: -> invoke(nptr=0x%llx, %s.%s%s) depth=%d\n",
              (unsigned long long)p->nptr, iface, method, sig, depth);
  void *method_id = get_id(method, sig);
  static FakeObjArray empty_args = { TAG_OBJARR, 0, 0, 1, 0, 0, NULL };
  void *r = invoke(fake_env, intern_class("bitter/jnibridge/JNIBridge"),
                   (int64_t)p->nptr, intern_class(iface),
                   method_id, &empty_args);
  __atomic_sub_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
  debugPrintf("JNI: <- invoke(%s.%s) done\n", iface, method);
  return r;
}

static char g_last_findclass[160];
static FakeObject *g_choreographer_proxy;
static uint64_t g_frametime_ns;

// like run_proxy but with a caller-supplied Java Object[] of arguments
static void *run_proxy_args(void *proxy, const char *iface, const char *method,
                            const char *sig, void *args) {
  FakeObject *p = proxy;
  if (!p || p->tag != TAG_OBJECT || !p->nptr) return NULL;
  void *(*invoke)(void *, void *, int64_t, void *, void *, void *) =
      (void *)jni_get_native("invoke");
  if (!invoke) return NULL;
  int depth = __atomic_add_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
  if (depth > 16) {
    __atomic_sub_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
    return NULL;
  }
  void *method_id = get_id(method, sig);
  void *r = invoke(fake_env, intern_class("bitter/jnibridge/JNIBridge"),
                   (int64_t)p->nptr, intern_class(iface), method_id, args);
  __atomic_sub_fetch(&jni_invoke_depth, 1, __ATOMIC_ACQ_REL);
  return r;
}

void jni_drive_choreographer(void) {
  FakeObject *p = g_choreographer_proxy;
  if (!p) return;
  // doFrame(long frameTimeNanos): one boxed Long in a 1-element Object[]. Only
  // this thread touches these, so static reuse is fine (no per-frame alloc).
  static FakeObject boxed;
  static void *items[1];
  static FakeObjArray args;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  if (now_ns <= g_frametime_ns) now_ns = g_frametime_ns + 16666667ULL;
  g_frametime_ns = now_ns;
  boxed.tag = TAG_OBJECT;
  boxed.immortal = 1;
  strncpy(boxed.label, "java/lang/Long", sizeof(boxed.label) - 1);
  boxed.nptr = g_frametime_ns;   // CallLongMethod(longValue) returns this
  items[0] = &boxed;
  args.tag = TAG_OBJARR; args.immortal = 1; args.len = 1; args.items = items;
  static unsigned drives = 0;
  drives++;
  if (drives <= 3 || (drives % 300) == 0)
    debugPrintf("JNI: driving Choreographer.doFrame (#%u, t=%llu ns)\n", drives, (unsigned long long)g_frametime_ns);
  run_proxy_args(p, "android/view/Choreographer$FrameCallback", "doFrame", "(J)V", &args);
}

/* ---- input mode: gamepad vs the game's own on-screen controls -------------
 * The game hides its touch UI while a gamepad is attached, so we advertise the
 * Switch pad only until the player touches the screen, and bring it back the
 * moment they use the pad again.  Unity re-enumerates on the
 * InputManager.InputDeviceListener callbacks, so the flip has to fire those --
 * just dropping the device from getDeviceIds() would not be noticed. */
static FakeObject *g_inputdev_listener;

int jni_pad_visible(void) { return g_pad_visible; }

void jni_set_pad_visible(int visible) {
  visible = !!visible;
  if (g_pad_visible == visible) return;
  g_pad_visible = visible;
  debugPrintf("JNI: input mode -> %s\n", visible ? "GAMEPAD" : "TOUCH (pad detached)");

  FakeObject *p = g_inputdev_listener;
  if (!p) return;
  /* onInputDeviceAdded/Removed(int deviceId): one boxed Integer in an Object[]. */
  static FakeObject boxed;
  static void *items[1];
  static FakeObjArray args;
  boxed.tag = TAG_OBJECT;
  boxed.immortal = 1;
  strncpy(boxed.label, "java/lang/Integer", sizeof(boxed.label) - 1);
  boxed.nptr = (uint64_t)GAMEPAD_DEVICE_ID;
  items[0] = &boxed;
  args.tag = TAG_OBJARR; args.immortal = 1; args.len = 1; args.items = items;
  run_proxy_args(p, "android/hardware/input/InputManager$InputDeviceListener",
                 visible ? "onInputDeviceAdded" : "onInputDeviceRemoved", "(I)V", &args);
}

// ---- android.content.SharedPreferences ------------------------------------
// Unity's PlayerPrefs is backed by SharedPreferences on Android, and we were
// returning null for Context.getSharedPreferences(), so EVERY
// PlayerPrefs.GetFloat(key, defaultValue) came back 0 instead of the default.
//
// That is what hid the on-screen controls: VirtualPadSystem.InitializeVirtualPad()
// lays out every button with
//     transform.localPosition = PlayerPrefs.GetFloat(key + "_x", <prefab value>)
//     transform.localScale    = PlayerPrefs.GetFloat(key + "_scale", <prefab value>)
// so the pad was loaded and built correctly (the [vpad] trace proves it) and then
// moved to the origin and scaled to ZERO.  Keeping the values in memory also lets
// the pad's gamepad mapping round-trip (PlayerPrefs.SetString in GamepadChange,
// PlayerPrefs.GetInt in RogManager.UpdateDefaultJoystickMapping).
// ---- android.content.SharedPreferences (persistent binary store) ----------
// Backed by /switch/xdive/prefs.bin (atomic .tmp + rename with recovery).
// Unity PlayerPrefs stores settings, cInput bindings, and ALL offline save
// slots (StandaloneConsoleStorage, base64-encoded JSON up to hundreds of KB).
// Keys and strings are heap-allocated and the table grows dynamically.
#define PREFS_PATH     XDIVE_DATA_PATH "/prefs.bin"
#define PREFS_TMP_PATH XDIVE_DATA_PATH "/prefs.bin.tmp"
#define PREFS_MAGIC    0x50524546u /* 'PREF' */
#define PREFS_VERSION  1u
#define PREFS_MAX_CNT  65536u
#define PREFS_MAX_KLEN 4096u
#define PREFS_MAX_VLEN (16u * 1024u * 1024u)

enum { PREF_NONE = 0, PREF_F, PREF_I, PREF_L, PREF_B, PREF_S };
typedef struct { char *key; int type; float f; int32_t i; int64_t l; char *s; } Pref;
static Pref *g_prefs;
static int   g_pref_n;
static int   g_pref_cap;
static int   g_prefs_loaded;
static int   g_prefs_dirty;

static int nx_prefs_recv(void *obj) {
  FakeObject *o = obj;
  return o && o->tag == TAG_OBJECT && strstr(o->label, "SharedPreferences") &&
         !strstr(o->label, "Editor");
}
static int nx_prefs_is_legacy(void *obj) {
  FakeObject *o = obj;
  return o && o->tag == TAG_OBJECT && strstr(o->label, "$Legacy") != NULL;
}
static int nx_prefs_editor_recv(void *obj) {
  FakeObject *o = obj;
  return o && o->tag == TAG_OBJECT && strstr(o->label, "SharedPreferences") &&
         strstr(o->label, "Editor");
}
static Pref *pref_find_locked(const char *k) {
  if (!k) return NULL;
  for (int i = 0; i < g_pref_n; i++)
    if (g_prefs[i].type != PREF_NONE && g_prefs[i].key && !strcmp(g_prefs[i].key, k))
      return &g_prefs[i];
  return NULL;
}
static Pref *pref_put_locked(const char *k) {
  if (!k) return NULL;
  Pref *p = pref_find_locked(k);
  if (p) return p;
  for (int i = 0; i < g_pref_n; i++) {
    if (g_prefs[i].type == PREF_NONE) {
      free(g_prefs[i].key);
      free(g_prefs[i].s);
      memset(&g_prefs[i], 0, sizeof(g_prefs[i]));
      g_prefs[i].key = strdup(k);
      return g_prefs[i].key ? &g_prefs[i] : NULL;
    }
  }
  if (g_pref_n >= g_pref_cap) {
    int ncap = g_pref_cap ? g_pref_cap * 2 : 256;
    if ((unsigned)ncap > PREFS_MAX_CNT) return NULL;
    Pref *np = realloc(g_prefs, (size_t)ncap * sizeof(Pref));
    if (!np) return NULL;
    g_prefs = np;
    g_pref_cap = ncap;
  }
  p = &g_prefs[g_pref_n++];
  memset(p, 0, sizeof(*p));
  p->key = strdup(k);
  if (!p->key) { g_pref_n--; return NULL; }
  return p;
}
static void pref_clear_str(Pref *p) {
  free(p->s);
  p->s = NULL;
}
static void prefs_read_file_locked(FILE *f) {
  uint32_t hdr[3] = {0, 0, 0};
  if (fread(hdr, sizeof(uint32_t), 3, f) != 3) return;
  if (hdr[0] != PREFS_MAGIC || hdr[1] != PREFS_VERSION || hdr[2] > PREFS_MAX_CNT) return;
  for (uint32_t i = 0; i < hdr[2]; i++) {
    uint8_t type = 0;
    uint32_t klen = 0;
    if (fread(&type, 1, 1, f) != 1 || fread(&klen, 4, 1, f) != 1 || klen > PREFS_MAX_KLEN) break;
    char *key = malloc((size_t)klen + 1);
    if (!key) break;
    if (klen && fread(key, 1, klen, f) != klen) { free(key); break; }
    key[klen] = '\0';
    int ok = 1;
    Pref dummy;
    memset(&dummy, 0, sizeof(dummy));
    Pref *p = (klen > 0) ? pref_put_locked(key) : &dummy;
    free(key);
    if (!p) break;
    if (klen == 0) g_prefs_dirty = 1; /* drop bogus empty-key entries from older builds */
    pref_clear_str(p);
    p->type = PREF_NONE;
    if (type == PREF_F) {
      ok = fread(&p->f, 4, 1, f) == 1;
      if (ok) p->type = PREF_F;
    } else if (type == PREF_I) {
      ok = fread(&p->i, 4, 1, f) == 1;
      if (ok) p->type = PREF_I;
    } else if (type == PREF_L) {
      ok = fread(&p->l, 8, 1, f) == 1;
      if (ok) p->type = PREF_L;
    } else if (type == PREF_B) {
      uint8_t b = 0;
      ok = fread(&b, 1, 1, f) == 1;
      if (ok) { p->i = b ? 1 : 0; p->type = PREF_B; }
    } else if (type == PREF_S) {
      uint32_t vlen = 0;
      if (fread(&vlen, 4, 1, f) != 1 || vlen > PREFS_MAX_VLEN) { ok = 0; }
      else {
        char *val = malloc((size_t)vlen + 1);
        if (!val) { ok = 0; }
        else {
          if (vlen && fread(val, 1, vlen, f) != vlen) { free(val); ok = 0; }
          else { val[vlen] = '\0'; p->s = val; p->type = PREF_S; }
        }
      }
    } else {
      ok = 0;
    }
    if (p == &dummy) free(dummy.s);
    if (!ok) break;
  }
}
static void prefs_ensure_loaded_locked(void) {
  if (g_prefs_loaded) return;
  g_prefs_loaded = 1;
  FILE *f = fopen(PREFS_PATH, "rb");
  if (!f) f = fopen(PREFS_TMP_PATH, "rb");
  if (f) {
    prefs_read_file_locked(f);
    fclose(f);
    debugPrintf("JNI: loaded %d PlayerPrefs entries from %s\n", g_pref_n, PREFS_PATH);
  }
  /* Skip libunity's legacy v1->v2 migration when absent (verified @ libunity+0x6afa20). */
  if (!pref_find_locked("__UNITY_PLAYERPREFS_VERSION__")) {
    Pref *vp = pref_put_locked("__UNITY_PLAYERPREFS_VERSION__");
    if (vp) { vp->type = PREF_I; vp->i = 1; }
  }
}
static int prefs_save_locked(void) {
  if (!g_prefs_dirty) return 1;
  FILE *f = fopen(PREFS_TMP_PATH, "wb");
  if (!f) {
    debugPrintf("JNI: prefs save failed to open %s\n", PREFS_TMP_PATH);
    return 0;
  }
  uint32_t cnt = 0;
  for (int i = 0; i < g_pref_n; i++)
    if (g_prefs[i].type != PREF_NONE && g_prefs[i].key) cnt++;
  uint32_t hdr[3] = { PREFS_MAGIC, PREFS_VERSION, cnt };
  int ok = fwrite(hdr, sizeof(uint32_t), 3, f) == 3;
  for (int i = 0; ok && i < g_pref_n; i++) {
    Pref *p = &g_prefs[i];
    if (p->type == PREF_NONE || !p->key) continue;
    uint8_t type = (uint8_t)p->type;
    uint32_t klen = (uint32_t)strlen(p->key);
    ok = fwrite(&type, 1, 1, f) == 1 && fwrite(&klen, 4, 1, f) == 1 &&
         (klen == 0 || fwrite(p->key, 1, klen, f) == klen);
    if (!ok) break;
    if (p->type == PREF_F) ok = fwrite(&p->f, 4, 1, f) == 1;
    else if (p->type == PREF_I) ok = fwrite(&p->i, 4, 1, f) == 1;
    else if (p->type == PREF_L) ok = fwrite(&p->l, 8, 1, f) == 1;
    else if (p->type == PREF_B) { uint8_t b = p->i ? 1 : 0; ok = fwrite(&b, 1, 1, f) == 1; }
    else if (p->type == PREF_S) {
      const char *s = p->s ? p->s : "";
      uint32_t vlen = (uint32_t)strlen(s);
      ok = fwrite(&vlen, 4, 1, f) == 1 && (vlen == 0 || fwrite(s, 1, vlen, f) == vlen);
    }
  }
  if (fflush(f) != 0 || ferror(f)) ok = 0;
  if (fclose(f) != 0) ok = 0;
  if (!ok) {
    remove(PREFS_TMP_PATH);
    debugPrintf("JNI: prefs write error\n");
    return 0;
  }
  /* Horizon fsdev rename may reject overwriting an existing destination. */
  if (rename(PREFS_TMP_PATH, PREFS_PATH) != 0) {
    remove(PREFS_PATH);
    if (rename(PREFS_TMP_PATH, PREFS_PATH) != 0) {
      debugPrintf("JNI: prefs rename failed\n");
      return 0;
    }
  }
  g_prefs_dirty = 0;
  return 1;
}
void jni_prefs_flush(void) {
  mutexLock(&g_prefs_lock);
  if (g_prefs_loaded && g_prefs_dirty) prefs_save_locked();
  mutexUnlock(&g_prefs_lock);
}
static int nx_prefs_commit(void *obj) {
  if (!nx_prefs_editor_recv(obj)) return 0;
  if (nx_prefs_is_legacy(obj)) return 1;
  mutexLock(&g_prefs_lock);
  prefs_ensure_loaded_locked();
  prefs_save_locked();
  mutexUnlock(&g_prefs_lock);
  return 1;
}
static void *nx_box_int(int32_t v, int track_frame) {
  FakeObject *o = jni_make_object_raw("java/lang/Integer", track_frame);
  if (o) o->nptr = (uint64_t)(uint32_t)v;
  return o;
}
static void *nx_box_long(int64_t v, int track_frame) {
  FakeObject *o = jni_make_object_raw("java/lang/Long", track_frame);
  if (o) o->nptr = (uint64_t)v;
  return o;
}
static void *nx_box_float(float v, int track_frame) {
  FakeObject *o = jni_make_object_raw("java/lang/Float", track_frame);
  if (o) { uint32_t bits = 0; memcpy(&bits, &v, 4); o->nptr = bits; }
  return o;
}
static void *nx_box_bool(int v, int track_frame) {
  FakeObject *o = jni_make_object_raw("java/lang/Boolean", track_frame);
  if (o) o->nptr = v ? 1u : 0u;
  return o;
}
static void *nx_prefs_get_all(void *obj) {
  if (nx_prefs_is_legacy(obj)) return jni_make_string_array(0, NULL);
  mutexLock(&g_prefs_lock);
  prefs_ensure_loaded_locked();
  int cnt = 0;
  for (int i = 0; i < g_pref_n; i++)
    if (g_prefs[i].type != PREF_NONE && g_prefs[i].key) cnt++;
  FakeObjArray *a = calloc(1, sizeof(*a));
  if (a) {
    a->tag = TAG_OBJARR;
    a->lrefs = 1;
    a->owns_items = 1;
    a->len = cnt;
    a->items = calloc(cnt ? cnt : 1, sizeof(void *));
    int idx = 0;
    for (int i = 0; i < g_pref_n && idx < cnt; i++) {
      Pref *p = &g_prefs[i];
      if (p->type == PREF_NONE || !p->key) continue;
      FakeObject *e = jni_make_object_raw("java/util/Map$Entry", 0);
      if (!e) continue;
      e->data = strdup(p->key);
      e->data_owned = (e->data != NULL);
      void *val = NULL;
      if (p->type == PREF_F) val = nx_box_float(p->f, 0);
      else if (p->type == PREF_I) val = nx_box_int(p->i, 0);
      else if (p->type == PREF_L) val = nx_box_long(p->l, 0);
      else if (p->type == PREF_B) val = nx_box_bool(p->i, 0);
      else if (p->type == PREF_S) val = jni_make_string_raw(p->s ? p->s : "", 0);
      e->nptr = (uint64_t)(uintptr_t)val;
      a->items[idx++] = e;
    }
    a->len = idx;
    __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
    jni_push_frame_slot(a);
  }
  mutexUnlock(&g_prefs_lock);
  return a;
}

// Argument access. JNI hands us either a va_list (…MethodV / direct) or a
// jvalue[] (…MethodA); a jvalue is an 8-byte union, so a float sits in the low
// half of its slot. Floats passed through C varargs are promoted to double.
typedef struct { const void *const *a; va_list *v; } PrefArgs;
static const char *pref_arg_key(PrefArgs *g) {
  void *o = g->v ? va_arg(*g->v, void *) : (g->a ? (void *)g->a[0] : NULL);
  FakeString *s = o;
  return (s && s->tag == TAG_STRING && s->utf) ? s->utf : "";
}
static float pref_arg_f(PrefArgs *g) {
  if (!g->v) { float f = 0.0f; if (g->a) memcpy(&f, &g->a[1], sizeof f); return f; }
  return (float)va_arg(*g->v, double);
}
static int32_t pref_arg_i(PrefArgs *g) {
  if (!g->v) { int32_t i = 0; if (g->a) memcpy(&i, &g->a[1], sizeof i); return i; }
  return va_arg(*g->v, int32_t);
}
static int64_t pref_arg_l(PrefArgs *g) {
  if (!g->v) { int64_t l = 0; if (g->a) memcpy(&l, &g->a[1], sizeof l); return l; }
  return va_arg(*g->v, int64_t);
}
static void *pref_arg_o(PrefArgs *g) {
  return g->v ? va_arg(*g->v, void *) : (g->a ? (void *)g->a[1] : NULL);
}

static void *nx_prefs_get_string(void *obj, PrefArgs *g) {
  const char *k = pref_arg_key(g);
  void *d = pref_arg_o(g);
  if (nx_prefs_is_legacy(obj)) return d;
  mutexLock(&g_prefs_lock);
  prefs_ensure_loaded_locked();
  Pref *pr = pref_find_locked(k);
  void *res = d;
  int from_default = 1;
  if (pr && pr->type == PREF_S) {
    /* Guard against empty Console_L10N_key (OrangeBootup calls Enum.Parse on it). */
    if (!strcmp(k, "Console_L10N_key") && (!pr->s || pr->s[0] == '\0')) {
      res = d;
    } else {
      res = jni_make_string(pr->s ? pr->s : "");
      from_default = 0;
    }
  }
  mutexUnlock(&g_prefs_lock);
  return from_default ? jni_retain_local(res) : res;
}

// getFloat/getInt/getLong/getBoolean/contains on a SharedPreferences receiver.
static int nx_prefs_num(void *obj, const char *name, PrefArgs *g, int64_t *out_i, float *out_f) {
  if (!nx_prefs_recv(obj)) return 0;
  const int legacy = nx_prefs_is_legacy(obj);
  if (!strcmp(name, "getFloat")) {
    const char *k = pref_arg_key(g); const float d = pref_arg_f(g);
    if (legacy) { *out_f = d; return 1; }
    mutexLock(&g_prefs_lock);
    prefs_ensure_loaded_locked();
    Pref *p = pref_find_locked(k);
    *out_f = (p && p->type == PREF_F) ? p->f : d;
    mutexUnlock(&g_prefs_lock);
    return 1;
  }
  if (!strcmp(name, "getInt")) {
    const char *k = pref_arg_key(g); const int32_t d = pref_arg_i(g);
    if (legacy) { *out_i = d; return 2; }
    mutexLock(&g_prefs_lock);
    prefs_ensure_loaded_locked();
    Pref *p = pref_find_locked(k);
    *out_i = (p && p->type == PREF_I) ? p->i : d;
    mutexUnlock(&g_prefs_lock);
    return 2;
  }
  if (!strcmp(name, "getLong")) {
    const char *k = pref_arg_key(g); const int64_t d = pref_arg_l(g);
    if (legacy) { *out_i = d; return 2; }
    mutexLock(&g_prefs_lock);
    prefs_ensure_loaded_locked();
    Pref *p = pref_find_locked(k);
    *out_i = (p && p->type == PREF_L) ? p->l : d;
    mutexUnlock(&g_prefs_lock);
    return 2;
  }
  if (!strcmp(name, "getBoolean")) {
    const char *k = pref_arg_key(g); const int32_t d = pref_arg_i(g);
    if (legacy) { *out_i = d ? 1 : 0; return 2; }
    mutexLock(&g_prefs_lock);
    prefs_ensure_loaded_locked();
    Pref *p = pref_find_locked(k);
    *out_i = (p && p->type == PREF_B) ? (p->i ? 1 : 0) : (d ? 1 : 0);
    mutexUnlock(&g_prefs_lock);
    return 2;
  }
  if (!strcmp(name, "contains")) {
    const char *k = pref_arg_key(g);
    if (legacy) { *out_i = 0; return 2; }
    mutexLock(&g_prefs_lock);
    prefs_ensure_loaded_locked();
    *out_i = pref_find_locked(k) != NULL;
    mutexUnlock(&g_prefs_lock);
    return 2;
  }
  return 0;
}

// Editor.putX(key, value) -- store and return the editor so chaining works.
static int nx_prefs_editor_put(void *obj, const char *name, PrefArgs *g) {
  if (!nx_prefs_editor_recv(obj)) return 0;
  const int legacy = nx_prefs_is_legacy(obj);
  if (!strcmp(name, "putFloat")) {
    const char *k = pref_arg_key(g); float v = pref_arg_f(g);
    if (!legacy && k[0]) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_put_locked(k);
      if (p) { pref_clear_str(p); p->type = PREF_F; p->f = v; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "putInt")) {
    const char *k = pref_arg_key(g); int32_t v = pref_arg_i(g);
    if (!legacy && k[0]) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_put_locked(k);
      if (p) { pref_clear_str(p); p->type = PREF_I; p->i = v; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "putLong")) {
    const char *k = pref_arg_key(g); int64_t v = pref_arg_l(g);
    if (!legacy && k[0]) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_put_locked(k);
      if (p) { pref_clear_str(p); p->type = PREF_L; p->l = v; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "putBoolean")) {
    const char *k = pref_arg_key(g); int32_t v = pref_arg_i(g);
    if (!legacy && k[0]) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_put_locked(k);
      if (p) { pref_clear_str(p); p->type = PREF_B; p->i = v ? 1 : 0; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "putString")) {
    const char *k = pref_arg_key(g); FakeString *s = pref_arg_o(g);
    const char *v = (s && s->tag == TAG_STRING && s->utf) ? s->utf : "";
    if (!legacy && k[0]) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_put_locked(k);
      if (p) { pref_clear_str(p); p->s = strdup(v); p->type = p->s ? PREF_S : PREF_NONE; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "remove")) {
    const char *k = pref_arg_key(g);
    if (!legacy) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      Pref *p = pref_find_locked(k);
      if (p) { pref_clear_str(p); p->type = PREF_NONE; g_prefs_dirty = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  if (!strcmp(name, "clear")) {
    if (!legacy) {
      mutexLock(&g_prefs_lock); prefs_ensure_loaded_locked();
      for (int i = 0; i < g_pref_n; i++) {
        free(g_prefs[i].key);
        free(g_prefs[i].s);
      }
      g_pref_n = 0;
      g_prefs_dirty = 1;
      Pref *vp = pref_put_locked("__UNITY_PLAYERPREFS_VERSION__");
      if (vp) { vp->type = PREF_I; vp->i = 1; }
      mutexUnlock(&g_prefs_lock);
    }
    return 1;
  }
  return 0;
}

static void *nx_get_shared_prefs(const char *name) {
  if (name && !strcmp(name, XDIVE_PACKAGE))
    return intern_singleton("android.content.SharedPreferences$Legacy");
  return intern_singleton("android.content.SharedPreferences");
}

static int nx_supports_source(int src) {
  const uint32_t dev = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK | AINPUT_SOURCE_DPAD;
  return src != 0 && (dev & (uint32_t)src) == (uint32_t)src;
}

static void *nx_make_interface_proxy(int64_t ptr, void *ifaces_arr) {
  FakeObject *p = calloc(1, sizeof(*p));
  if (!p) return NULL;
  p->tag = TAG_OBJECT;
  p->immortal = 1;
  strncpy(p->label, "proxy", sizeof(p->label) - 1);
  p->nptr = (uint64_t)ptr;
  int matched_arr = 0;
  FakeObjArray *arr = ifaces_arr;
  if (arr && arr->tag == TAG_OBJARR && arr->len > 0) {
    matched_arr = 1;
    for (int i = 0; i < arr->len; i++) {
      const char *nm = obj_label(arr->items[i]);
      if (strstr(nm, "Choreographer$FrameCallback")) {
        g_choreographer_proxy = p;
        debugPrintf("JNI: captured Choreographer.FrameCallback proxy (nptr=0x%llx)\n", (unsigned long long)ptr);
      }
      if (strstr(nm, "InputDeviceListener")) {
        g_inputdev_listener = p;
        debugPrintf("JNI: captured InputDeviceListener proxy (nptr=0x%llx)\n", (unsigned long long)ptr);
      }
    }
  }
  if (!matched_arr) {
    if (strstr(g_last_findclass, "Choreographer$FrameCallback")) {
      g_choreographer_proxy = p;
      debugPrintf("JNI: captured Choreographer.FrameCallback proxy (nptr=0x%llx)\n", (unsigned long long)ptr);
    }
    if (strstr(g_last_findclass, "InputDeviceListener")) {
      g_inputdev_listener = p;
      debugPrintf("JNI: captured InputDeviceListener proxy (nptr=0x%llx)\n", (unsigned long long)ptr);
    }
  }
  return p;
}

static juint call_boolean(void *obj, const char *name, va_list va) {
  FakeObject *self = obj;
  if (self && self->tag == TAG_OBJECT && !strcmp(self->label, "java/lang/Boolean") &&
      !strcmp(name, "booleanValue"))
    return self->nptr ? 1 : 0;
  {   /* Collection.isEmpty() over our object arrays (SharedPreferences.getAll()) */
    FakeObjArray *arr = obj;
    if (arr && arr->tag == TAG_OBJARR && !strcmp(name, "isEmpty")) return arr->len == 0;
  }
  {   /* SharedPreferences getters / Editor.commit() */
    PrefArgs g = { NULL, &va }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, name, &g, &iv, &fv) == 2) return (juint)(iv != 0);
    if (nx_prefs_editor_recv(obj) && !strcmp(name, "commit")) return (juint)nx_prefs_commit(obj);
    if (nx_prefs_editor_put(obj, name, &g)) return 1;
  }
  if (self && self->tag == TAG_OBJECT && strstr(self->label, "InputDevice")) {
    if (!strcmp(name, "supportsSource")) return (juint)nx_supports_source(va_arg(va, int));
    if (!strcmp(name, "isVirtual"))      return 0;
    if (!strcmp(name, "isEnabled"))      return 1;
  }
  if (!strcmp(name, "hasNext") && nx_iter_array(obj)) return (juint)nx_iter_has_next(obj);
  // Scanner.hasNext()/hasNextLine(): true while the buffer still has bytes.
  if (!strcmp(name, "hasNext") || !strcmp(name, "hasNextLine")) {
    int has = (self && self->tag == TAG_OBJECT && self->data &&
               self->data_pos < self->data_len) ? 1 : 0;
    debugPrintf("JNI: Scanner.%s -> %d\n", name, has);
    return has;
  }
  // Handler.post(Runnable)/postDelayed(Runnable,long): run the runnable now.
  if (!strcmp(name, "post") || !strcmp(name, "postDelayed")) {
    void *r = va_arg(va, void *);
    run_proxy(r, "java/lang/Runnable", "run", "()V");
    return 1;
  }
  // Play Asset Delivery: PlayAssetDeliveryUnityWrapper.playCoreApiMissing(). The game
  // (and libunity's core-asset-pack layer) deliver StreamingAssets as a PAD "core" asset
  // pack and, when Play Core is reported PRESENT (false), block serving streamingAssetsPath
  // until an async download-status callback (UnityCoreAssetPacksStatusCallbacks
  // .nativeStatusQueryResult) fires "completed" -- which only real Google Play Core would
  // do. We have no Play Core, so report it MISSING: this is the sideload/offline path,
  // where install-time packs are treated as already-present and StreamingAssets are read
  // straight off disk (we point streamingAssetsPath at sdmc:/switch/xdive). Unblocks the
  // manifest load. See [[xdive-nx-port]] PAD notes.
  if (!strcmp(name, "playCoreApiMissing")) {
    debugPrintf("JNI: CallBoolean(playCoreApiMissing) -> 1 (force PAD off / read packs from disk)\n");
    return 1;
  }
  static unsigned bool_logs;
  if (__atomic_fetch_add(&bool_logs, 1, __ATOMIC_RELAXED) < 48)
    debugPrintf("JNI: CallBoolean(%s) -> 0\n", name);
  return 0;
}

/* java.util.List/Collection over our object arrays (getMotionRanges()). */
static int nx_collection_int(void *obj, const char *name, juint *out) {
  FakeObjArray *a = obj;
  if (!a || a->tag != TAG_OBJARR) return 0;
  if (!strcmp(name, "size") || !strcmp(name, "length")) { *out = (juint)a->len; return 1; }
  return 0;
}

static juint call_int(const char *name, va_list va) {
  (void)va;
  // AudioTrack.getNativeOutputSampleRate()/getMinBufferSize(): CRIWARE/Unity query
  // these to configure CRI Atom; 0 made "output_sampling_rate is invalid" and audio
  // init failed. Report a standard 48 kHz output.
  if (!strcmp(name, "getNativeOutputSampleRate")) {
    static unsigned sr_logs;
    if (__atomic_fetch_add(&sr_logs, 1, __ATOMIC_RELAXED) < 4)
      debugPrintf("JNI: CallInt(getNativeOutputSampleRate) -> 48000\n");
    return 48000;
  }
  if (!strcmp(name, "getMinBufferSize")) {
    static unsigned mb_logs;
    if (__atomic_fetch_add(&mb_logs, 1, __ATOMIC_RELAXED) < 4)
      debugPrintf("JNI: CallInt(getMinBufferSize) -> 4096\n");
    return 4096;
  }
  // AudioManager stream volume: the default 0 reads as "device muted", and the
  // game scales its own mixer by it -- everything stayed silent even once the
  // OpenSL sink was real.  Report a full media stream (Switch volume is a
  // system-level control anyway).
  if (!strcmp(name, "getStreamVolume") || !strcmp(name, "getStreamMaxVolume")) {
    static unsigned vol_logs;
    if (__atomic_fetch_add(&vol_logs, 1, __ATOMIC_RELAXED) < 6)
      debugPrintf("JNI: CallInt(%s) -> 15\n", name);
    return 15;
  }
  if (!strcmp(name, "getRingerMode")) {
    static unsigned rm_logs;
    if (__atomic_fetch_add(&rm_logs, 1, __ATOMIC_RELAXED) < 4)
      debugPrintf("JNI: CallInt(getRingerMode) -> 2 (NORMAL)\n");
    return 2;
  }
  static unsigned int_logs;
  if (__atomic_fetch_add(&int_logs, 1, __ATOMIC_RELAXED) < 48)
    debugPrintf("JNI: CallInt(%s) -> 0\n", name);
  return 0;
}

static void *new_pri_array(int len, int elem_size); // primitive array ctor (below)

static void *nx_has_keys(void *key_arr) {
  FakePriArray *in = key_arr;
  int n = (in && in->tag == TAG_PRIARR && in->len > 0) ? in->len : 0;
  FakePriArray *out = new_pri_array(n, 1);
  if (out && out->data && n > 0) memset(out->data, 1, (size_t)n);
  return out;
}

// ---- Play Asset Delivery pack index -----------------------------------------------------------
// package0 (799 bundles = design data) ships as loose files in assetpack/. packages 1-4 (~6235
// bundles: audio/textures/prefabs) live INSIDE the STORED ZIP packs data01/data02 as entries
// ".../assets/assetpack/<md5>". Build a hash -> {datafile, dataOffset, size} map from each ZIP's
// central directory. Local extra-len is uniformly 0 in these packs, so an entry's data offset =
// localHeaderOffset + 30 + nameLen -- computable from the central dir alone (no per-entry seeks).
typedef struct { char hash[33]; unsigned char pack; unsigned long long off; unsigned int size; } PadEntry;
#define PAD_MAX 8192
static PadEntry *g_pad; static int g_pad_n, g_pad_done;
static int pad_ishex(int c) { return (c>='0'&&c<='9')||(c>='a'&&c<='f'); }
static int pad_cmp(const void *a, const void *b) { return strncmp(((const PadEntry*)a)->hash, ((const PadEntry*)b)->hash, 32); }
static void nx_pad_scan(const char *path, unsigned char packidx) {
  FILE *f = fopen(path, "rb");
  if (!f) { debugPrintf("PAD: %s not present\n", path); return; }
  fseek(f, 0, SEEK_END); long fsz = ftell(f);
  long tail = fsz < 66000 ? fsz : 66000;
  unsigned char *buf = malloc((size_t)tail);
  if (!buf) { fclose(f); return; }
  fseek(f, fsz - tail, SEEK_SET); fread(buf, 1, (size_t)tail, f);
  long e = -1;
  for (long i = tail - 22; i >= 0; i--)
    if (buf[i]==0x50 && buf[i+1]==0x4b && buf[i+2]==0x05 && buf[i+3]==0x06) { e = i; break; }
  if (e < 0) { debugPrintf("PAD: %s no EOCD\n", path); free(buf); fclose(f); return; }
  unsigned int cd_size, cd_off;
  memcpy(&cd_size, buf+e+12, 4); memcpy(&cd_off, buf+e+16, 4);
  free(buf);
  unsigned char *cd = malloc(cd_size);
  if (!cd) { fclose(f); return; }
  fseek(f, cd_off, SEEK_SET); size_t got = fread(cd, 1, cd_size, f); fclose(f);
  unsigned int p = 0, added = 0;
  while (p + 46 <= got) {
    if (!(cd[p]==0x50&&cd[p+1]==0x4b&&cd[p+2]==0x01&&cd[p+3]==0x02)) break;
    unsigned int csize, lho; unsigned short nlen, elen, clen;
    memcpy(&csize,cd+p+20,4); memcpy(&nlen,cd+p+28,2); memcpy(&elen,cd+p+30,2);
    memcpy(&clen,cd+p+32,2); memcpy(&lho,cd+p+42,4);
    const char *name = (const char*)(cd+p+46);
    const char *base = name; for (int k=0;k<nlen;k++) if (name[k]=='/') base = name+k+1;
    int blen = (int)((name+nlen)-base);
    if (blen==32) {
      int ok=1; for (int k=0;k<32;k++) if (!pad_ishex((unsigned char)base[k])) { ok=0; break; }
      if (ok && g_pad_n < PAD_MAX) {
        memcpy(g_pad[g_pad_n].hash, base, 32); g_pad[g_pad_n].hash[32]=0;
        g_pad[g_pad_n].pack = packidx;
        g_pad[g_pad_n].off  = (unsigned long long)lho + 30 + nlen;   // local elen==0
        g_pad[g_pad_n].size = csize; g_pad_n++; added++;
      }
    }
    p += 46u + nlen + elen + clen;
  }
  free(cd);
  debugPrintf("PAD: %s indexed %u asset entries\n", path, added);
}
static void nx_pad_ensure(void) {
  if (__atomic_load_n(&g_pad_done, __ATOMIC_ACQUIRE)) return;
  mutexLock(&g_pad_lock);
  if (!g_pad_done) {
    g_pad = malloc(PAD_MAX * sizeof(PadEntry));
    if (g_pad) {
      nx_pad_scan("/switch/xdive/data01", 0);
      nx_pad_scan("/switch/xdive/data02", 1);
      qsort(g_pad, g_pad_n, sizeof(PadEntry), pad_cmp);
      debugPrintf("PAD: index ready -- %d bundles across data01/data02\n", g_pad_n);
    }
    __atomic_store_n(&g_pad_done, 1, __ATOMIC_RELEASE);
  }
  mutexUnlock(&g_pad_lock);
}
static PadEntry *nx_pad_lookup(const char *hash) {
  if (!g_pad || g_pad_n <= 0) return NULL;
  int lo=0, hi=g_pad_n-1;
  while (lo<=hi) { int m=(lo+hi)/2; int c=strncmp(g_pad[m].hash, hash, 32); if (!c) return &g_pad[m]; if (c<0) lo=m+1; else hi=m-1; }
  return NULL;
}
// In-memory size cache for package0 loose files under /switch/xdive/assetpack/
// so repeated getAssetLocation() queries never touch Core 3 FAT directory scans.
#define AP_CACHE_SLOTS 4096u
typedef struct {
  char hash[33];
  int64_t size; /* -1 = known missing, >=0 = file size */
} ApStatEntry;
static ApStatEntry *g_ap_cache = NULL;

static int64_t nx_assetpack_stat_cached(const char *hash, const char *path) {
  if (!hash || strlen(hash) != 32) {
    struct stat st;
    return (stat(redirect_assets(path), &st) == 0) ? (int64_t)st.st_size : -1;
  }
  uint32_t h = fnv1a(hash, 32) & (AP_CACHE_SLOTS - 1u);
  mutexLock(&g_pad_lock);
  if (!g_ap_cache)
    g_ap_cache = (ApStatEntry *)calloc(AP_CACHE_SLOTS, sizeof(ApStatEntry));
  if (g_ap_cache) {
    for (unsigned p = 0; p < 32u; p++) {
      ApStatEntry *e = &g_ap_cache[(h + p) & (AP_CACHE_SLOTS - 1u)];
      if (e->hash[0] == '\0') break;
      if (!memcmp(e->hash, hash, 32)) {
        int64_t sz = e->size;
        mutexUnlock(&g_pad_lock);
        return sz;
      }
    }
  }
  mutexUnlock(&g_pad_lock);

  struct stat st;
  int64_t sz = (stat(redirect_assets(path), &st) == 0) ? (int64_t)st.st_size : -1;

  mutexLock(&g_pad_lock);
  if (g_ap_cache) {
    for (unsigned p = 0; p < 32u; p++) {
      ApStatEntry *e = &g_ap_cache[(h + p) & (AP_CACHE_SLOTS - 1u)];
      if (e->hash[0] == '\0' || !memcmp(e->hash, hash, 32)) {
        memcpy(e->hash, hash, 32);
        e->hash[32] = '\0';
        e->size = sz;
        break;
      }
    }
  }
  mutexUnlock(&g_pad_lock);
  return sz;
}

// getAssetLocation: resolve a bundle by md5 hash. Check the RAM binary-search
// index of data01/data02 FIRST (6235 entries, ~50ns, ZERO Core 3 SD lookups!)
// instead of probing assetpack/ on the SD card first (which caused thousands of
// slow FAT directory miss scans on Core 3). Only fall through to cached stat()
// on assetpack/ for package0 loose files not present in data01/data02.
static void *nx_make_asset_location(const char *asset) {
  if (!asset || !*asset || !strcmp(asset, "<not-a-string>")) { debugPrintf("JNI: getAssetLocation(empty)\n"); return NULL; }
  const char *hash = asset; for (const char *q = asset; *q; q++) if (*q=='/') hash = q+1;  // basename = md5
  char p[320]; unsigned long long off = 0; long sz = 0; const char *src = "data";
  nx_pad_ensure();
  PadEntry *e = nx_pad_lookup(hash);
  if (e) {
    snprintf(p, sizeof p, "/switch/xdive/data0%d", e->pack + 1);     // pack 0->data01, 1->data02
    off = e->off; sz = (long)e->size; src = "data";
  } else {
    snprintf(p, sizeof p, "/switch/xdive/assetpack/%s", hash);
    int64_t asz = nx_assetpack_stat_cached(hash, p);
    if (asz < 0) { debugPrintf("JNI: getAssetLocation(%s) -> NOT FOUND (data0X + assetpack)\n", hash); return NULL; }
    sz = (long)asz; src = "pack";
  }
  FakeObject *loc = jni_make_object("com.google.android.play.core.assetpacks.AssetLocation");
  if (loc) { loc->data = strdup(p); loc->data_owned = (loc->data != NULL); loc->data_len = (size_t)sz; loc->nptr = off; }
  static unsigned al_logs;
  if (__atomic_fetch_add(&al_logs, 1, __ATOMIC_RELAXED) < 16)
    debugPrintf("JNI: getAssetLocation(%s) -> {path=%s off=%llu size=%ld src=%s}\n", hash, p, off, sz, src);
  return loc;
}

static void *call_object(void *obj, const char *name, va_list va) {
  {   /* java.util.Map$Entry (for SharedPreferences.getAll()) */
    FakeObject *me = obj;
    if (me && me->tag == TAG_OBJECT && !strcmp(me->label, "java/util/Map$Entry")) {
      if (!strcmp(name, "getKey"))   return jni_make_string(me->data ? me->data : "");
      if (!strcmp(name, "getValue")) return jni_retain_local((void *)(uintptr_t)me->nptr);
    }
  }
  {   /* PlayerPrefs' SharedPreferences backing store */
    PrefArgs g = { NULL, &va };
    if (!strcmp(name, "getSharedPreferences")) {
      const char *pname = obj_str(va_arg(va, void *));
      (void)va_arg(va, int);
      return nx_get_shared_prefs(pname);
    }
    if (!strcmp(name, "getPreferences")) {
      (void)va_arg(va, int);
      return nx_get_shared_prefs(NULL);
    }
    if (nx_prefs_recv(obj) && !strcmp(name, "getAll"))
      return nx_prefs_get_all(obj);
    if (nx_prefs_recv(obj) && !strcmp(name, "edit"))
      return intern_singleton(nx_prefs_is_legacy(obj)
                              ? "android.content.SharedPreferences$Editor$Legacy"
                              : "android.content.SharedPreferences$Editor");
    if (nx_prefs_recv(obj) && !strcmp(name, "getString"))
      return nx_prefs_get_string(obj, &g);
    if (nx_prefs_editor_put(obj, name, &g)) return jni_retain_local(obj);   /* chaining */
  }
  if (!strcmp(name, "next") && nx_iter_array(obj)) return nx_iter_next(obj);
  {   /* java.util.List surface over our object arrays (getMotionRanges()) */
    FakeObjArray *arr = obj;
    if (arr && arr->tag == TAG_OBJARR) {
      if (!strcmp(name, "toArray"))  return jni_retain_local(arr);
      if (!strcmp(name, "entrySet") || !strcmp(name, "keySet") || !strcmp(name, "values"))
        return jni_retain_local(arr);           /* Map -> Set/Collection view */
      if (!strcmp(name, "iterator") || !strcmp(name, "listIterator")) return nx_make_iterator(arr);
      if (!strcmp(name, "get")) {
        const int i = va_arg(va, int);
        return (i >= 0 && i < arr->len) ? jni_retain_local(arr->items[i]) : NULL;
      }
    }
  }
  FakeObject *self = obj;
  // MotionEvent.obtain(MotionEvent src): Android's copy factory. libunity copies our
  // injected event and reads the copy AFTER nativeInjectEvent returns (across frames),
  // so hand back a SEPARATE copy of our fake event (unity_motionevent_obtain) -- g_ev
  // alone would be overwritten next frame. Only our own events are copied (recv tag).
  if (!strcmp(name, "obtain")) {
    void *src = va_arg(va, void *);
    if (input_owns_recv(src)) return unity_motionevent_obtain(src);
    return NULL;   // non-ours obtain: unchanged from the prior default
  }
  // InputDevice.getDeviceIds() returns an int[] of attached input devices and is
  // NEVER null in Android -- returning null made Unity's input enumeration throw
  // NullReferenceException and spin retrying, stalling the level0 bootstrap. Hand
  // back an empty int[] ("no devices"): valid, no NPE, init completes. (A fake
  // controller can be added here later when we wire Switch HID -> input.)
  // Google Play Asset Delivery (the game uses the plugin directly at boot state 2):
  // AssetPackManager.getPackLocation(packName) -> AssetPackLocation. A NON-null result means the
  // pack is already installed, so PlayAssetDelivery.RetrieveAssetPackAsync completes immediately
  // instead of waiting on the (never-firing, no-Play-Core) status callback. Hand back a stub
  // location; the follow-up assetsPath()/path()/packStorageMethod() calls (below) point it at the
  // on-disk pack tree so the game reads packs locally. [[xdive-nx-port]] PAD.
  if (!strcmp(name, "getPackLocation")) {
    static unsigned pl_logs;
    if (__atomic_fetch_add(&pl_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: CallObject(getPackLocation) -> AssetPackLocation stub (installed)\n");
    return intern_singleton("com.google.android.play.core.assetpacks.AssetPackLocation");
  }
  if (!strcmp(name, "assetsPath")) {
    static unsigned ap_logs;
    if (__atomic_fetch_add(&ap_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: CallObject(assetsPath) -> /switch/xdive/assetpack\n");
    return jni_make_string("/switch/xdive/assetpack");
  }
  // AssetPackManager.getAssetLocation(packName, assetPath) -> AssetLocation. The game's native
  // bundle loader (ConsolePackage.RequestAsset) calls this to locate a bundle by its md5 hash;
  // returning null made it log "GetAssetLocation NULL!!" and the design-data load stall. Each of
  // our bundles is a standalone file in the pack dir, so return a location {path=that file,
  // offset=0, size=filesize}. path() (below) + offset()/size() (CallLong) read it back. [[xdive-nx-port]]
  if (!strcmp(name, "getAssetLocation")) {
    (void)va_arg(va, void *);                       // packName (ignored -- flat pack dir)
    const char *asset = obj_str(va_arg(va, void *)); // assetPath (relative, e.g. "assetpack/<md5>")
    void *loc = nx_make_asset_location(asset);
    return loc;
  }
  if (!strcmp(name, "path") && self && self->tag == TAG_OBJECT && self->data && strstr(self->label, "AssetLocation")) {
    static unsigned p_logs;
    if (__atomic_fetch_add(&p_logs, 1, __ATOMIC_RELAXED) < 16)
      debugPrintf("JNI: AssetLocation.path() -> %s\n", self->data);
    return jni_make_string(self->data);
  }
  if (!strcmp(name, "getDeviceIds") || !strcmp(name, "getInputDeviceIds")) {
    if (g_pad_visible) {
      static unsigned d_logs;
      if (__atomic_fetch_add(&d_logs, 1, __ATOMIC_RELAXED) < 4)
        debugPrintf("JNI: CallObject(%s) -> int[1]{%d} (Switch pad)\n", name, GAMEPAD_DEVICE_ID);
    }
    return nx_get_device_ids_arr();
  }
  if (!strcmp(name, "getDevice") || !strcmp(name, "getInputDevice")) {
    const int dev_id = va_arg(va, int);
    if (!g_pad_visible || dev_id != GAMEPAD_DEVICE_ID) return NULL;
    return intern_singleton("android.view.InputDevice");
  }
  if (self && self->tag == TAG_OBJECT && strstr(self->label, "InputDevice")) {
    if (!strcmp(name, "getName"))            return jni_make_string("Nintendo Switch Pro Controller");
    if (!strcmp(name, "getDescriptor"))      return jni_make_string("nx-switch-pad-0");
    if (!strcmp(name, "getMotionRange")) {
      const int axis = va_arg(va, int);
      return nx_pad_has_axis(axis) ? nx_make_motionrange(axis) : NULL;
    }
    if (!strcmp(name, "getMotionRanges"))    return nx_make_motionrange_list();
    if (!strcmp(name, "hasKeys"))            return nx_has_keys(va_arg(va, void *));
    if (!strcmp(name, "getVibrator"))        return intern_singleton("android.os.Vibrator");
    if (!strcmp(name, "getKeyCharacterMap")) return intern_singleton("android.view.KeyCharacterMap");
  }
  // Context.getSystemService("audio") -> AudioManager so the audio stack can come up
  // (CRIWARE needs the output sample rate from it). Other services stay null as before.
  if (!strcmp(name, "getSystemService")) {
    const char *svc = obj_str(va_arg(va, void *));
    static unsigned svc_logs;
    int dolog = __atomic_fetch_add(&svc_logs, 1, __ATOMIC_RELAXED) < 16;
    if (svc && strstr(svc, "audio")) {
      if (dolog) debugPrintf("JNI: getSystemService(%s) -> AudioManager\n", svc);
      return intern_singleton("android.media.AudioManager");
    }
    if (svc && !strcmp(svc, "input")) {
      if (dolog) debugPrintf("JNI: getSystemService(input) -> InputManager (Switch pad)\n");
      return intern_singleton("android.hardware.input.InputManager");
    }
    if (dolog) debugPrintf("JNI: getSystemService(%s) -> null\n", svc ? svc : "?");
    return NULL;
  }
  // AudioManager.getProperty(OUTPUT_SAMPLE_RATE/OUTPUT_FRAMES_PER_BUFFER): values
  // CRI Atom's ASR config reads -- returning null/0 made it "invalid".
  if (!strcmp(name, "getProperty")) {
    const char *key = obj_str(va_arg(va, void *));
    const char *val = NULL;
    if (key && strstr(key, "SAMPLE_RATE")) val = "48000";
    else if (key && strstr(key, "FRAMES_PER_BUFFER")) val = "256";
    static unsigned prop_logs;
    if (__atomic_fetch_add(&prop_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: getProperty(%s) -> %s\n", key ? key : "?", val ? val : "null");
    return val ? jni_make_string(val) : NULL;
  }
  // Locale.getDefault()/toLanguageTag()/getLanguage()/getCountry(): the game reads
  // the device locale to pick its language; null made localization NRE. Report en-US.
  if (!strcmp(name, "getDefault"))      return intern_singleton("java.util.Locale");
  if (!strcmp(name, "toLanguageTag"))   return jni_make_string(g_loc.tag);
  if (!strcmp(name, "getLanguage"))     return jni_make_string(g_loc.lang);
  if (!strcmp(name, "getCountry"))      return jni_make_string(g_loc.country);
  if (!strcmp(name, "getISO3Language")) return jni_make_string(g_loc.iso3l);
  if (!strcmp(name, "getISO3Country"))  return jni_make_string(g_loc.iso3c);
  // JNIBridge.newInterfaceProxy(long ptr, Class[]) -> inspect Class[] first.
  if (!strcmp(name, "newInterfaceProxy")) {
    int64_t ptr = va_arg(va, int64_t);
    void *ifaces = va_arg(va, void *);
    return nx_make_interface_proxy(ptr, ifaces);
  }
  // Object.getClass(): every Java object has it, and Unity's reflection calls it
  // internally (it NRE'd DeviceHelper.GetProxy when null). Return a stable interned
  // Class tagged with the object's class name so getName()/identity work.
  if (!strcmp(name, "getClass")) {
    const char *cn = (self && self->tag == TAG_OBJECT) ? self->label : "java.lang.Object";
    debugPrintf("JNI: CallObject(getClass) -> Class(%s)\n", cn);
    return intern_class(cn);
  }
  // java.lang.reflect.Method.getName() on a fake Method -> its tagged label.
  if (!strcmp(name, "getName")) return jni_make_string(obj_label(obj));
  // reflect.Method.toString() -> the Java-style signature we stashed in ->data
  // (a method object has data set with data_len==0; a Scanner has data_len>0).
  if (!strcmp(name, "toString") && self && self->tag == TAG_OBJECT &&
      self->data && self->data_len == 0) {
    debugPrintf("JNI: Method.toString() -> \"%s\"\n", self->data);
    return jni_make_string(self->data);
  }
  // context.getAssets() -> AssetManager
  if (!strcmp(name, "getAssets")) {
    static unsigned ga_logs;
    if (__atomic_fetch_add(&ga_logs, 1, __ATOMIC_RELAXED) < 4)
      debugPrintf("JNI: CallObject(getAssets) -> fake AssetManager\n");
    return intern_singleton("android.content.res.AssetManager");
  }
  // AssetManager.open(name) -> InputStream backed by the on-disk asset. This is
  // how Unity reads bin/Data/boot.config; without it the engine falls back to
  // huge (256 MB) default allocator block sizes and exhausts memory at boot.
  if (!strcmp(name, "open") && self && strstr(obj_label(obj), "AssetManager")) {
    void *arg = va_arg(va, void *);
    const char *apath = obj_str(arg);
    size_t len = 0;
    char *data = load_asset(apath, &len);
    debugPrintf("JNI: AssetManager.open(%s) -> %s (%zu bytes)\n",
                apath, data ? "ok" : "MISSING", len);
    if (!data) return NULL;
    return jni_make_stream("java.io.InputStream", data, len);
  }
  // Scanner.useDelimiter(...) returns the scanner itself (call is chained).
  if (!strcmp(name, "useDelimiter")) {
    debugPrintf("JNI: Scanner.useDelimiter -> this\n");
    return jni_retain_local(obj);
  }
  // Scanner.next()/nextLine(): with the "\\A" delimiter Unity uses, the first
  // token is the entire stream -- hand back the whole buffer as a Java String.
  if (!strcmp(name, "next") || !strcmp(name, "nextLine")) {
    if (self && self->tag == TAG_OBJECT && self->data &&
        self->data_pos < self->data_len) {
      const char *s = self->data + self->data_pos;
      debugPrintf("JNI: Scanner.%s -> %zu bytes\n", name,
                  self->data_len - self->data_pos);
      self->data_pos = self->data_len;
      return jni_make_string(s);
    }
    return jni_make_string("");
  }
  // AlertDialog.Builder setters: log the text (to see what the dialog says) and
  // return the builder so the engine's chained calls keep working.
  if (!strcmp(name, "setTitle") || !strcmp(name, "setMessage") ||
      !strcmp(name, "setText") || !strcmp(name, "setPositiveButton") ||
      !strcmp(name, "setNegativeButton") || !strcmp(name, "setNeutralButton")) {
    void *a = va_arg(va, void *);
    FakeString *s = a;
    debugPrintf("JNI: %s(\"%s\")\n", name,
                (s && s->tag == TAG_STRING) ? s->utf : "<non-string>");
    return jni_retain_local(obj);
  }
  if (!strcmp(name, "setCancelable") || !strcmp(name, "setView") ||
      !strcmp(name, "create"))
    return jni_retain_local(obj);  // builder chaining / the dialog itself
  // app identity / info objects the engine queries during platform init
  if (!strcmp(name, "getPackageName")) {
    static unsigned pn_logs;
    if (__atomic_fetch_add(&pn_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: CallObject(getPackageName) -> \"%s\"\n", XDIVE_PACKAGE);
    return jni_make_string(XDIVE_PACKAGE);
  }
  if (!strcmp(name, "getApplicationInfo"))   return intern_singleton("android.content.pm.ApplicationInfo");
  if (!strcmp(name, "getApplicationContext") ||
      !strcmp(name, "getBaseContext"))       return intern_singleton("android.content.Context");
  // Android objects the platform/account code expects to be non-null on a real
  // device; null made it NRE (the device-id path: getContentResolver()->getString()).
  if (!strcmp(name, "getContentResolver"))   return intern_singleton("android.content.ContentResolver");
  if (!strcmp(name, "getPackageManager"))    return intern_singleton("android.content.pm.PackageManager");
  if (!strcmp(name, "getWindow"))            return intern_singleton("android.view.Window");
  if (!strcmp(name, "getPackageInfo"))       return intern_singleton("android.content.pm.PackageInfo");
  // Settings.Secure.getString(cr, ANDROID_ID) / device-id queries: a stable fake id
  // (null id NRE'd the account/fingerprint code).
  if (!strcmp(name, "getString"))            return jni_make_string("0123456789abcdef");
  // App storage paths. Unity reads these (persistentDataPath, dataPath, APK
  // path, ...) and feeds them straight into std::string/strlen, so returning
  // null crashes it -- hand back our writable game dir / a plausible APK path.
  // File-returning getters: hand back a File whose label carries the path.
  if (!strcmp(name, "getFilesDir") || !strcmp(name, "getExternalFilesDir") ||
      !strcmp(name, "getCacheDir") || !strcmp(name, "getExternalCacheDir") ||
      !strcmp(name, "getDataDir") || !strcmp(name, "getObbDir") ||
      !strcmp(name, "getExternalStorageDirectory") || !strcmp(name, "getDir")) {
    static unsigned fd_logs;
    if (__atomic_fetch_add(&fd_logs, 1, __ATOMIC_RELAXED) < 12)
      debugPrintf("JNI: CallObject(%s) -> File(%s)\n", name, XDIVE_DATA_PATH);
    return intern_singleton(XDIVE_DATA_PATH);
  }
  // File.getAbsolutePath()/getPath()/getCanonicalPath(): the path from its label.
  if (!strcmp(name, "getAbsolutePath") || !strcmp(name, "getPath") ||
      !strcmp(name, "getCanonicalPath")) {
    const char *p = obj_label(obj);
    static unsigned gp_logs;
    if (__atomic_fetch_add(&gp_logs, 1, __ATOMIC_RELAXED) < 12)
      debugPrintf("JNI: CallObject(%s) -> \"%s\"\n", name, p);
    return jni_make_string(p);
  }
  // Direct path strings.
  if (!strcmp(name, "getPackageCodePath") || !strcmp(name, "getPackageResourcePath")) {
    debugPrintf("JNI: CallObject(%s) -> \"%s\"\n", name, XDIVE_APK_PATH);
    return jni_make_string(XDIVE_APK_PATH);
  }
  if (!strcmp(name, "getExternalStorageState")) {
    debugPrintf("JNI: CallObject(%s) -> \"mounted\"\n", name);
    return jni_make_string("mounted");
  }
  // DeviceHelper.GetProxy() (OrangeBootup.SetupEnvironment coroutine) calls this;
  // a null return NRE'd it and killed the whole boot coroutine -> stuck at level0.
  // Offline build has no proxy, so an empty string ("no proxy") is correct.
  if (!strcmp(name, "getNetworkProxySettings")) {
    debugPrintf("JNI: CallObject(%s) -> \"\" (no proxy)\n", name);
    return jni_make_string("");
  }
  // String.getBytes(): the real UTF-8 bytes. GetProxy() calls this on the proxy
  // string; returning null NRE'd the byte[] deref. obj is the jstring.
  if (!strcmp(name, "getBytes")) {
    FakeString *fs = obj;
    const char *s = (fs && fs->tag == TAG_STRING && fs->utf) ? fs->utf : "";
    int n = (int)strlen(s);
    FakePriArray *a = new_pri_array(n, 1);
    if (n && a && a->data) memcpy(a->data, s, n);
    debugPrintf("JNI: CallObject(getBytes) -> byte[%d]\n", n);
    return a;
  }
  // android.net.Uri.encode(String [,String allow]): percent-encodes a string. The boot's
  // SetupEnvironment/device-info code chains Uri.encode(...).getBytes() to build IDs/queries;
  // a null return NRE'd the chain (same failure mode as getNetworkProxySettings) and the
  // device-info computation never finished -> manager-ready flags never set -> boot gates stuck.
  // The inputs are safe device strings (ids, locale, settings), so echoing the input back is an
  // adequate URL-encoding (identity for unreserved chars) and, crucially, non-null. [[xdive-nx-port]]
  if (!strcmp(name, "encode") || !strcmp(name, "decode")) {
    void *a0 = va_arg(va, void *);
    if (!a0) return NULL;
    FakeString *s = a0;
    const char *in = (s->tag == TAG_STRING && s->utf) ? s->utf : "";
    static unsigned uri_logs;
    if (__atomic_fetch_add(&uri_logs, 1, __ATOMIC_RELAXED) < 16)
      debugPrintf("JNI: CallObject(Uri.%s \"%s\") -> echo\n", name, in);
    return jni_make_string(in);
  }
  static unsigned obj_null_logs;
  if (__atomic_fetch_add(&obj_null_logs, 1, __ATOMIC_RELAXED) < 48)
    debugPrintf("JNI: CallObject(%s) -> null\n", name);
  return NULL;
}

static void nx_show_soft_input(void *obj, void *j_init, int type, int secure,
                               void *j_placeholder, int char_limit) {
  static volatile int in_swkbd = 0;
  if (__atomic_exchange_n(&in_swkbd, 1, __ATOMIC_ACQ_REL)) return;

  const FakeString *fi = j_init;
  const FakeString *fp = j_placeholder;
  const char *init_txt = (fi && fi->tag == TAG_STRING && fi->utf) ? fi->utf : "";
  const char *ph_txt   = (fp && fp->tag == TAG_STRING && fp->utf) ? fp->utf : "";

  SwkbdConfig kbd;
  char out[256] = { 0 };
  Result rc = swkbdCreate(&kbd, 0);
  if (R_SUCCEEDED(rc)) {
    if (secure) {
      swkbdConfigMakePresetPassword(&kbd);
    } else {
      swkbdConfigMakePresetDefault(&kbd);
      if (type == 4 || type == 5)
        swkbdConfigSetType(&kbd, SwkbdType_NumPad);
    }
    if (init_txt[0]) swkbdConfigSetInitialText(&kbd, init_txt);
    if (ph_txt[0])   swkbdConfigSetGuideText(&kbd, ph_txt);
    int max_len = (char_limit > 0 && char_limit < 255) ? char_limit : 64;
    swkbdConfigSetStringLenMax(&kbd, max_len);
    rc = swkbdShow(&kbd, out, sizeof(out));
    swkbdClose(&kbd);
  }

  typedef void (*fn_set_str)(void *env, void *thiz, void *jstr);
  typedef void (*fn_set_vis)(void *env, void *thiz, uint8_t vis);
  typedef void (*fn_noarg)(void *env, void *thiz);
  fn_set_str set_str = (fn_set_str)jni_get_native("nativeSetInputString");
  fn_set_vis set_vis = (fn_set_vis)jni_get_native("nativeSetKeyboardIsVisible");
  fn_noarg   closed  = (fn_noarg)jni_get_native("nativeSoftInputClosed");
  fn_noarg   cancel  = (fn_noarg)jni_get_native("nativeSoftInputCanceled");

  if (R_SUCCEEDED(rc)) {
    debugPrintf("JNI: showSoftInput -> \"%s\"\n", out);
    if (set_str) set_str(fake_env, obj, jni_make_string(out));
    if (set_vis) set_vis(fake_env, obj, 0);
    if (closed)  closed(fake_env, obj);
  } else {
    debugPrintf("JNI: showSoftInput -> canceled (rc=0x%x)\n", (unsigned)rc);
    if (set_vis) set_vis(fake_env, obj, 0);
    if (cancel)  cancel(fake_env, obj);
    else if (closed) closed(fake_env, obj);
  }

  __atomic_store_n(&in_swkbd, 0, __ATOMIC_RELEASE);
}

static void call_void(void *obj, const char *name, va_list va) {
  if (nx_prefs_editor_recv(obj) && !strcmp(name, "apply")) {
    nx_prefs_commit(obj);
    return;
  }
  if (!strcmp(name, "showSoftInput")) {
    void *j_init = va_arg(va, void *);
    int type       = va_arg(va, int);
    int correction = va_arg(va, int);
    int multiline  = va_arg(va, int);
    int secure     = va_arg(va, int);
    int alert      = va_arg(va, int);
    void *j_ph     = va_arg(va, void *);
    int char_limit = va_arg(va, int);
    (void)correction; (void)multiline; (void)alert;
    nx_show_soft_input(obj, j_init, type, secure, j_ph, char_limit);
    return;
  }
  // Activity.runOnUiThread(Runnable): no real UI thread -- run it inline so the
  // engine's posted init/dialog work actually executes.
  if (!strcmp(name, "runOnUiThread")) {
    void *r = va_arg(va, void *);
    run_proxy(r, "java/lang/Runnable", "run", "()V");
    return;
  }
  static unsigned void_logs;
  if (__atomic_fetch_add(&void_logs, 1, __ATOMIC_RELAXED) < 48)
    debugPrintf("JNI: CallVoid(%s)\n", name);
  extern void nx_log_caller_chain(const char *tag);
  if (!strcmp(name, "pauseJavaAndCallUnloadCallback")) {
    static int n;
    if (n < 4) { n++; nx_log_caller_chain("pauseJavaAndCallUnloadCallback"); }
  }
}

// ---------------------------------------------------------------------------
// JNIEnv function table
// ---------------------------------------------------------------------------

static juint j_GetVersion(void *env) { (void)env; return JNI_VERSION_1_6; }

static void *j_FindClass(void *env, const char *name) {
  (void)env;
  int is_new = 0;
  void *c = intern_class_ex(name, &is_new);
  if (is_new)
    debugPrintf("JNI: FindClass(%s)\n", name);
  if (name) { strncpy(g_last_findclass, name, sizeof(g_last_findclass) - 1); g_last_findclass[sizeof(g_last_findclass) - 1] = 0; }
  return c;
}

// FromReflectedMethod(reflect.Method) -> jmethodID. The il2cpp JNIBridge.invoke
// calls this to dispatch a proxy callback (posted Runnable, dialog button); we
// returned 0 (unimplemented slot) which made it throw NoSuchMethodError. Hand
// back the method object itself so the dispatch proceeds.
static void *j_FromReflectedMethod(void *env, void *method) {
  (void)env;
  static int log_n = 0; // throttle: Unity reflective dispatch calls this a lot
  if (log_n++ < 8) debugPrintf("JNI: FromReflectedMethod(%s) -> %p\n", obj_label(method), method);
  return method;
}

// ToReflectedMethod(cls, jmethodID, isStatic) -> reflect.Method. il2cpp's invoke
// round-trips the method through this; hand the same object back.
static void *j_ToReflectedMethod(void *env, void *cls, void *methodID, int isStatic) {
  (void)env; (void)cls; (void)isStatic;
  debugPrintf("JNI: ToReflectedMethod(%s) -> %p\n", obj_label(methodID), methodID);
  return methodID;
}

static void *j_GetMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; (void)cls;
  return get_id(name, sig);
}

static void *j_GetFieldID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; (void)cls;
  return get_id(name, sig);
}

static void *j_GetObjectClass(void *env, void *obj) {
  (void)env;
  if (obj && *(uint32_t *)obj == TAG_OBJECT)
    return intern_class(((FakeObject *)obj)->label);
  if (obj && *(uint32_t *)obj == TAG_STRING)
    return intern_class("java/lang/String");
  return intern_singleton("class");
}
static void *j_NewGlobalRef(void *env, void *obj) {
  (void)env;
  if (jni_is_dynamic_ref(obj)) {
    JniRefHdr *h = (JniRefHdr *)obj;
    __atomic_add_fetch(&h->grefs, 1, __ATOMIC_ACQ_REL);
  }
  return obj;
}
static void *j_NewLocalRef(void *env, void *obj) {
  (void)env;
  return jni_retain_local(obj);
}
static void j_DeleteGlobalRef(void *env, void *obj) {
  (void)env;
  if (!jni_is_dynamic_ref(obj)) return;
  JniRefHdr *h = (JniRefHdr *)obj;
  uint32_t prev = __atomic_load_n(&h->grefs, __ATOMIC_ACQUIRE);
  while (prev > 0) {
    if (__atomic_compare_exchange_n(&h->grefs, &prev, prev - 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      if (prev == 1 && __atomic_load_n(&h->lrefs, __ATOMIC_ACQUIRE) == 0)
        jni_free_ref(obj);
      return;
    }
  }
}
static void j_DeleteLocalRef(void *env, void *obj) {
  (void)env;
  if (!jni_is_dynamic_ref(obj)) return;
  JniThreadState *ts = jni_thread_state(0);
  if (ts && ts->frame_depth > 0) {
    int base = ts->frame_base[ts->frame_depth - 1];
    for (int i = ts->local_count - 1; i >= base; i--) {
      if (ts->locals[i] == obj) {
        ts->locals[i] = NULL;
        break;
      }
    }
  }
  jni_drop_local(obj);
}
static juint j_ret0_2(void *env, void *a) { (void)env; (void)a; return 0; }

// --- Call<type>Method ------------------------------------------------------

// ---- controller (gamepad) device-query helpers ------------------------------
// The faked InputDevice (label "android.view.InputDevice") and its MotionRange answer
// the int/float getters Unity reads to register the Switch pad as a joystick. These are
// receiver-aware (checked on `obj`) so they never shadow same-named getters elsewhere.
static int nx_inputdevice_int(void *obj, const char *name, juint *out) {
  FakeObject *self = obj;
  if (!self || self->tag != TAG_OBJECT || !strstr(self->label, "InputDevice")) return 0;
  if (strstr(self->label, "MotionRange")) {
    if (!strcmp(name, "getAxis")) { *out = (juint)(self->nptr ? self->nptr - 1 : 0); return 1; }
    if (!strcmp(name, "getSource")) { *out = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK; return 1; }
  }
  if (!strcmp(name, "getSources"))          { *out = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK | AINPUT_SOURCE_DPAD; return 1; }
  if (!strcmp(name, "getSource"))           { *out = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK; return 1; }
  if (!strcmp(name, "getId"))               { *out = GAMEPAD_DEVICE_ID; return 1; }
  if (!strcmp(name, "getVendorId"))         { *out = 0x057E; return 1; }   // Nintendo
  if (!strcmp(name, "getProductId"))        { *out = 0x2009; return 1; }   // Switch Pro Controller
  if (!strcmp(name, "getControllerNumber")) { *out = 1; return 1; }
  if (!strcmp(name, "getKeyboardType"))     { *out = 0; return 1; }        // KEYBOARD_TYPE_NONE
  return 0;
}
static int nx_motionrange_float(void *obj, const char *name, float *out) {
  FakeObject *self = obj;
  if (!self || self->tag != TAG_OBJECT || !strstr(self->label, "MotionRange")) return 0;
  const int axis = self->nptr ? (int)(self->nptr - 1) : 0;
  const int is_trigger = (axis == AMOTION_AXIS_LTRIGGER || axis == AMOTION_AXIS_RTRIGGER ||
                          axis == AMOTION_AXIS_GAS      || axis == AMOTION_AXIS_BRAKE);
  if (!strcmp(name, "getMin"))        { *out = is_trigger ? 0.0f : -1.0f; return 1; }
  if (!strcmp(name, "getMax"))        { *out = 1.0f; return 1; }
  if (!strcmp(name, "getRange"))      { *out = is_trigger ? 1.0f :  2.0f; return 1; }
  if (!strcmp(name, "getFlat"))       { *out = is_trigger ? 0.0f :  0.05f; return 1; }
  if (!strcmp(name, "getFuzz"))       { *out = 0.01f; return 1; }
  if (!strcmp(name, "getResolution")) { *out = 0.0f; return 1; }
  return 0;
}

static juint j_CallBooleanMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; return call_boolean(obj, id->name, va); }
static juint j_CallBooleanMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id); juint r = call_boolean(obj, id->name, va); va_end(va); return r;
}
static juint j_CallIntMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env;
  if (input_owns_recv(obj)) return input_dispatch_int(obj, id, va);
  {
    PrefArgs g = { NULL, &va }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, id->name, &g, &iv, &fv) == 2) return (juint)(uint32_t)iv;
  }
  FakeObject *bx = obj;
  if (bx && bx->tag == TAG_OBJECT && !strcmp(bx->label, "java/lang/Integer")) return (juint)(uint32_t)bx->nptr;
  juint r;
  if (nx_inputdevice_int(obj, id->name, &r)) return r;
  if (nx_collection_int(obj, id->name, &r)) return r;
  return call_int(id->name, va);
}
static juint j_CallIntMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id);
  juint r = j_CallIntMethodV(env, obj, id, va);
  va_end(va); return r;
}
static void *j_CallObjectMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; return call_object(obj, id->name, va); }
static void *j_CallObjectMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id); void *r = call_object(obj, id->name, va); va_end(va); return r;
}
static void j_CallVoidMethodV(void *env, void *obj, FakeID *id, va_list va) { (void)env; call_void(obj, id->name, va); }
static void j_CallVoidMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id); call_void(obj, id->name, va); va_end(va);
}
static juint j_CallLongMethodV(void *env, void *obj, FakeID *id, va_list va) {
  (void)env;
  if (input_owns_recv(obj)) return input_dispatch_int(obj, id, va);
  { PrefArgs g = { NULL, &va }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, id->name, &g, &iv, &fv) == 2) return (juint)iv; }
  FakeObject *o = obj;
  if (o && o->tag == TAG_OBJECT && !strcmp(o->label, "java/lang/Long")) return o->nptr;
  if (o && o->tag == TAG_OBJECT && o->data && strstr(o->label, "AssetLocation")) {
    static unsigned sz_logs;
    int log = __atomic_fetch_add(&sz_logs, 1, __ATOMIC_RELAXED) < 16;
    if (!strcmp(id->name, "size"))   { if (log) debugPrintf("JNI: AssetLocation.size() -> %zu\n", o->data_len); return (juint)o->data_len; }
    if (!strcmp(id->name, "offset")) { if (log) debugPrintf("JNI: AssetLocation.offset() -> %llu\n", (unsigned long long)o->nptr); return (juint)o->nptr; }
  }
  static unsigned cl_logs;
  if (__atomic_fetch_add(&cl_logs, 1, __ATOMIC_RELAXED) < 24)
    debugPrintf("JNI: CallLong(%s) -> 0\n", id->name);
  return 0;
}
static juint j_CallLongMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id);
  juint r = j_CallLongMethodV(env, obj, id, va);
  va_end(va); return r;
}
static juint j_CallLongMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env;
  if (input_owns_recv(obj)) return input_dispatch_int_a(obj, id, args);
  { PrefArgs g = { (const void *const *)args, NULL }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, id->name, &g, &iv, &fv) == 2) return (juint)iv; }
  FakeObject *o = obj;
  if (o && o->tag == TAG_OBJECT && !strcmp(o->label, "java/lang/Long")) return o->nptr;
  if (o && o->tag == TAG_OBJECT && o->data && strstr(o->label, "AssetLocation")) {
    if (!strcmp(id->name, "size"))   return (juint)o->data_len;
    if (!strcmp(id->name, "offset")) return (juint)o->nptr;
  }
  static unsigned cla_logs;
  if (__atomic_fetch_add(&cla_logs, 1, __ATOMIC_RELAXED) < 24)
    debugPrintf("JNI: CallLongA(%s) -> 0\n", id->name);
  return 0;
}
static float nx_prefs_float(void *obj, const char *name, PrefArgs *g, int *hit) {
  int64_t iv = 0; float fv = 0;
  *hit = (nx_prefs_num(obj, name, g, &iv, &fv) == 1);
  return fv;
}
static int nx_unbox_float(void *obj, float *out) {
  FakeObject *o = obj;
  if (o && o->tag == TAG_OBJECT && !strcmp(o->label, "java/lang/Float")) {
    uint32_t bits = (uint32_t)o->nptr;
    memcpy(out, &bits, 4);
    return 1;
  }
  return 0;
}
static float j_CallFloatMethodV(void *env, void *obj, FakeID *id, va_list va) {
  (void)env;
  if (input_owns_recv(obj)) return input_dispatch_float(obj, id, va);
  { PrefArgs g = { NULL, &va }; int hit; float v = nx_prefs_float(obj, id->name, &g, &hit); if (hit) return v; }
  float f;
  if (nx_unbox_float(obj, &f)) return f;
  if (nx_motionrange_float(obj, id->name, &f)) return f;
  static unsigned cf_logs;
  if (__atomic_fetch_add(&cf_logs, 1, __ATOMIC_RELAXED) < 24)
    debugPrintf("JNI: CallFloat(%s) -> 0\n", id->name);
  return 0.0f;
}
static float j_CallFloatMethod(void *env, void *obj, FakeID *id, ...) {
  va_list va; va_start(va, id);
  float r = j_CallFloatMethodV(env, obj, id, va);
  va_end(va); return r;
}
static float j_CallFloatMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env;
  if (input_owns_recv(obj)) return input_dispatch_float_a(obj, id, args);
  { PrefArgs g = { (const void *const *)args, NULL }; int hit; float v = nx_prefs_float(obj, id->name, &g, &hit); if (hit) return v; }
  float f;
  if (nx_unbox_float(obj, &f)) return f;
  if (nx_motionrange_float(obj, id->name, &f)) return f;
  static unsigned cfa_logs;
  if (__atomic_fetch_add(&cfa_logs, 1, __ATOMIC_RELAXED) < 24)
    debugPrintf("JNI: CallFloatA(%s) -> 0\n", id->name);
  return 0.0f;
}

static void *j_CallStaticObjectMethodV(void *env, void *cls, FakeID *id, va_list va) { (void)env; return call_object(cls, id->name, va); }
static void *j_CallStaticObjectMethod(void *env, void *cls, FakeID *id, ...) {
  va_list va; va_start(va, id); void *r = call_object(cls, id->name, va); va_end(va); return r;
}
static const char *str_or_empty(const void *jstr) {
  const FakeString *s = jstr;
  return (s && s->tag == TAG_STRING && s->utf) ? s->utf : "";
}

// CallStaticObjectMethodA(cls, methodID, jvalue* args): Unity's ReflectionHelper.
// Args are a jvalue[] (8 bytes each; object args occupy the whole slot). Unity
// resolves a method/field reflectively here, then FromReflectedMethod()s the
// result and Call/Get's it. Returning null killed the chain (NRE in e.g.
// DeviceHelper.GetProxy). We hand back a pooled FakeID carrying (name, sig) so
// FromReflectedMethod gives it straight back and the call dispatches by name.
static void *j_CallStaticObjectMethodA(void *env, void *cls, FakeID *id, const void *args) {
  (void)env; (void)cls;
  const char *m = id ? id->name : "?";
  const void *const *a = (const void *const *)args;
  // MotionEvent.obtain(src) via the jvalue[] (A) static variant -> copy factory.
  if (!strcmp(m, "obtain")) {
    void *src = a ? (void *)a[0] : NULL;
    if (input_owns_recv(src)) return unity_motionevent_obtain(src);
    return NULL;
  }
  // ReflectionHelper.getMethodID/getFieldID(Class clazz, String name, String sig, boolean isStatic)
  if (!strcmp(m, "getMethodID") || !strcmp(m, "getFieldID") ||
      !strcmp(m, "getStaticMethodID") || !strcmp(m, "getStaticFieldID") ||
      !strcmp(m, "getConstructorID")) {
    const char *name = a ? str_or_empty(a[1]) : "";
    const char *sig  = a ? str_or_empty(a[2]) : "";
    static unsigned id_logs;
    if (__atomic_fetch_add(&id_logs, 1, __ATOMIC_RELAXED) < 48)
      debugPrintf("JNI: CallStaticObjectA(%s) name=\"%s\" sig=\"%s\" -> id\n", m, name, sig);
    return get_id(name, sig);
  }
  // ReflectionHelper.get{Method,Field,Constructor}Signature(Object reflected) -> the JNI sig
  if (!strcmp(m, "getMethodSignature") || !strcmp(m, "getFieldSignature") ||
      !strcmp(m, "getConstructorSignature")) {
    FakeID *r = a ? (FakeID *)a[0] : NULL;
    const char *sig = (r && r->tag == TAG_ID) ? r->sig : "";
    static unsigned sig_logs;
    if (__atomic_fetch_add(&sig_logs, 1, __ATOMIC_RELAXED) < 24)
      debugPrintf("JNI: CallStaticObjectA(%s) -> \"%s\"\n", m, sig);
    return jni_make_string(sig);
  }
  // Google Play Core: AssetPackManagerFactory.getInstance(activity) -> AssetPackManager.
  // Returning null makes the managed ctor throw "Play Core returned null AssetPackManager"
  // (kills the boot). Hand back a non-null stub; playCoreApiMissing()==1 (above) then routes
  // the game to read the asset packs from disk instead of using this manager. [[xdive-nx-port]]
  if (!strcmp(m, "getInstance")) {
    static unsigned gi_logs;
    if (__atomic_fetch_add(&gi_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: CallStaticObjectA(getInstance) -> AssetPackManager stub (non-null, PAD->disk)\n");
    return intern_singleton("com.google.android.play.core.assetpacks.AssetPackManager");
  }
  if (!strcmp(m, "newInterfaceProxy")) {
    int64_t ptr = 0; if (a) memcpy(&ptr, &a[0], 8);
    void *ifaces = a ? (void *)a[1] : NULL;
    return nx_make_interface_proxy(ptr, ifaces);
  }
  if (!strcmp(m, "getDeviceIds") || !strcmp(m, "getInputDeviceIds")) {
    return nx_get_device_ids_arr();
  }
  if (!strcmp(m, "getDevice") || !strcmp(m, "getInputDevice")) {
    int32_t dev_id = 0; if (a) memcpy(&dev_id, &a[0], 4);
    if (!g_pad_visible || dev_id != GAMEPAD_DEVICE_ID) return NULL;
    return intern_singleton("android.view.InputDevice");
  }
  if (!strcmp(m, "getDefault"))      return intern_singleton("java.util.Locale");
  if (!strcmp(m, "toLanguageTag"))   return jni_make_string(g_loc.tag);
  if (!strcmp(m, "getLanguage"))     return jni_make_string(g_loc.lang);
  if (!strcmp(m, "getCountry"))      return jni_make_string(g_loc.country);
  if (!strcmp(m, "getISO3Language")) return jni_make_string(g_loc.iso3l);
  if (!strcmp(m, "getISO3Country"))  return jni_make_string(g_loc.iso3c);
  if (!strcmp(m, "encode") || !strcmp(m, "decode"))
    return (a && a[0]) ? jni_make_string(str_or_empty(a[0])) : NULL;
  if (!strcmp(m, "getString"))       return jni_make_string("0123456789abcdef");
  static unsigned csoa_logs;
  if (__atomic_fetch_add(&csoa_logs, 1, __ATOMIC_RELAXED) < 32)
    debugPrintf("JNI: CallStaticObjectA(%s) -> null\n", m);
  return NULL;
}

static void *call_object_v(void *obj, const char *name, ...) {
  va_list va; va_start(va, name); void *r = call_object(obj, name, va); va_end(va); return r;
}
static juint call_boolean_v(void *obj, const char *name, ...) {
  va_list va; va_start(va, name); juint r = call_boolean(obj, name, va); va_end(va); return r;
}
static juint call_int_v(const char *name, ...) {
  va_list va; va_start(va, name); juint r = call_int(name, va); va_end(va); return r;
}
static void call_void_v(void *obj, const char *name, ...) {
  va_list va; va_start(va, name); call_void(obj, name, va); va_end(va);
}
static void *call_object_a(void *obj, const char *name, const void *args) {
  const void *const *a = (const void *const *)args;
  {
    PrefArgs g = { a, NULL };
    if (!strcmp(name, "getSharedPreferences"))
      return nx_get_shared_prefs(a ? str_or_empty(a[0]) : NULL);
    if (!strcmp(name, "getPreferences"))
      return nx_get_shared_prefs(NULL);
    if (nx_prefs_recv(obj) && !strcmp(name, "getAll"))
      return nx_prefs_get_all(obj);
    if (nx_prefs_recv(obj) && !strcmp(name, "edit"))
      return intern_singleton(nx_prefs_is_legacy(obj)
                              ? "android.content.SharedPreferences$Editor$Legacy"
                              : "android.content.SharedPreferences$Editor");
    if (nx_prefs_recv(obj) && !strcmp(name, "getString"))
      return nx_prefs_get_string(obj, &g);
    if (nx_prefs_editor_put(obj, name, &g)) return jni_retain_local(obj);
  }
  if (!strcmp(name, "getDevice") || !strcmp(name, "getInputDevice")) {
    int32_t dev_id = 0; if (a) memcpy(&dev_id, &a[0], 4);
    if (!g_pad_visible || dev_id != GAMEPAD_DEVICE_ID) return NULL;
    return intern_singleton("android.view.InputDevice");
  }
  if (obj && *(uint32_t *)obj == TAG_OBJECT && strstr(obj_label(obj), "InputDevice")) {
    if (!strcmp(name, "getMotionRange")) {
      int32_t axis = 0; if (a) memcpy(&axis, &a[0], 4);
      return nx_pad_has_axis(axis) ? nx_make_motionrange(axis) : NULL;
    }
    if (!strcmp(name, "hasKeys"))
      return nx_has_keys(a ? (void *)a[0] : NULL);
  }
  if (!strcmp(name, "getSystemService")) {
    const char *svc = a ? str_or_empty(a[0]) : "";
    static unsigned svca_logs;
    int dolog = __atomic_fetch_add(&svca_logs, 1, __ATOMIC_RELAXED) < 16;
    if (strstr(svc, "audio")) { if (dolog) debugPrintf("JNI: getSystemService(%s) -> AudioManager\n", svc); return intern_singleton("android.media.AudioManager"); }
    if (!strcmp(svc, "input")) { if (dolog) debugPrintf("JNI: getSystemService(input) -> InputManager (Switch pad)\n"); return intern_singleton("android.hardware.input.InputManager"); }
    if (dolog) debugPrintf("JNI: getSystemService(%s) -> null\n", svc);
    return NULL;
  }
  if (!strcmp(name, "getProperty")) {
    const char *key = a ? str_or_empty(a[0]) : "";
    const char *val = strstr(key, "SAMPLE_RATE") ? "48000" : strstr(key, "FRAMES_PER_BUFFER") ? "256" : NULL;
    static unsigned propa_logs;
    if (__atomic_fetch_add(&propa_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: getProperty(%s) -> %s\n", key, val ? val : "null");
    return val ? jni_make_string(val) : NULL;
  }
  if (!strcmp(name, "open") && obj && strstr(obj_label(obj), "AssetManager")) {
    const char *apath = a ? str_or_empty(a[0]) : "";
    size_t len = 0; char *data = load_asset(apath, &len);
    debugPrintf("JNI: AssetManager.open(%s) -> %s (%zu bytes)\n", apath, data ? "ok" : "MISSING", len);
    return data ? jni_make_stream("java.io.InputStream", data, len) : NULL;
  }
  if (!strcmp(name, "newInterfaceProxy")) {
    int64_t ptr = 0; if (a) memcpy(&ptr, &a[0], 8);
    void *ifaces = a ? (void *)a[1] : NULL;
    return nx_make_interface_proxy(ptr, ifaces);
  }
  if (!strcmp(name, "encode") || !strcmp(name, "decode"))
    return (a && a[0]) ? jni_make_string(str_or_empty(a[0])) : NULL;
  if (!strcmp(name, "setTitle") || !strcmp(name, "setMessage") || !strcmp(name, "setText") ||
      !strcmp(name, "setPositiveButton") || !strcmp(name, "setNegativeButton") || !strcmp(name, "setNeutralButton"))
    return jni_retain_local(obj);
  if (!strcmp(name, "getDeclaredField") || !strcmp(name, "getField") ||
      !strcmp(name, "getDeclaredMethod") || !strcmp(name, "getMethod")) {
    const char *fn = a ? str_or_empty(a[0]) : "";
    debugPrintf("JNI: %s(\"%s\") -> reflect member\n", name, fn);
    return jni_make_object(fn);
  }
  if (!strcmp(name, "get")) {
    FakeObjArray *arr = obj;
    if (arr && arr->tag == TAG_OBJARR) {
      int32_t i = 0; if (a) memcpy(&i, &a[0], 4);
      return (i >= 0 && i < arr->len) ? jni_retain_local(arr->items[i]) : NULL;
    }
    const char *fl = obj_label(obj);
    debugPrintf("JNI: Field.get(field=%s) -> obj\n", fl);
    return jni_make_object(fl);
  }
  if (!strcmp(name, "getAssetLocation"))
    return nx_make_asset_location(a ? str_or_empty(a[1]) : "");
  if (!strcmp(name, "obtain")) {
    void *src = a ? (void *)a[0] : NULL;
    return input_owns_recv(src) ? unity_motionevent_obtain(src) : NULL;
  }
  return call_object_v(obj, name); // name-only cases (varargs never touched)
}
static void *j_CallObjectMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env; return call_object_a(obj, id ? id->name : "?", args);
}
static juint j_CallBooleanMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env; const void *const *a = (const void *const *)args;
  {
    PrefArgs g = { a, NULL }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, id->name, &g, &iv, &fv) == 2) return (juint)(iv != 0);
    if (nx_prefs_editor_recv(obj) && !strcmp(id->name, "commit")) return (juint)nx_prefs_commit(obj);
    if (nx_prefs_editor_put(obj, id->name, &g)) return 1;
  }
  if (obj && *(uint32_t *)obj == TAG_OBJECT && strstr(obj_label(obj), "InputDevice") &&
      !strcmp(id->name, "supportsSource")) {
    int32_t src = 0; if (a) memcpy(&src, &a[0], 4);
    return (juint)nx_supports_source(src);
  }
  if ((!strcmp(id->name, "post") || !strcmp(id->name, "postDelayed")) && a) {
    run_proxy((void *)a[0], "java/lang/Runnable", "run", "()V"); return 1;
  }
  return call_boolean_v(obj, id->name);
}
static juint j_CallIntMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env;
  if (input_owns_recv(obj)) return input_dispatch_int_a(obj, id, args);
  {
    PrefArgs g = { (const void *const *)args, NULL }; int64_t iv = 0; float fv = 0;
    if (nx_prefs_num(obj, id->name, &g, &iv, &fv) == 2) return (juint)(uint32_t)iv;
  }
  FakeObject *bx = obj;
  if (bx && bx->tag == TAG_OBJECT && !strcmp(bx->label, "java/lang/Integer")) return (juint)(uint32_t)bx->nptr;
  juint r;
  if (nx_inputdevice_int(obj, id->name, &r)) return r;
  if (nx_collection_int(obj, id->name, &r)) return r;
  return call_int_v(id->name);
}
static void j_CallVoidMethodA(void *env, void *obj, FakeID *id, const void *args) {
  (void)env; const void *const *a = (const void *const *)args;
  if (!strcmp(id->name, "runOnUiThread") && a) { run_proxy((void *)a[0], "java/lang/Runnable", "run", "()V"); return; }
  if (!strcmp(id->name, "showSoftInput") && a) {
    int32_t type = 0, secure = 0, char_limit = 0;
    memcpy(&type, &a[1], 4);
    memcpy(&secure, &a[4], 4);
    memcpy(&char_limit, &a[7], 4);
    nx_show_soft_input(obj, (void *)a[0], type, secure, (void *)a[6], char_limit);
    return;
  }
  call_void_v(obj, id->name);
}
static juint j_CallStaticBooleanMethodV(void *env, void *cls, FakeID *id, va_list va) { (void)env; return call_boolean(cls, id->name, va); }
static juint j_CallStaticBooleanMethod(void *env, void *cls, FakeID *id, ...) {
  va_list va; va_start(va, id); juint r = call_boolean(cls, id->name, va); va_end(va); return r;
}
static juint j_CallStaticIntMethodV(void *env, void *cls, FakeID *id, va_list va) { (void)env; (void)cls; return call_int(id->name, va); }
static juint j_CallStaticIntMethod(void *env, void *cls, FakeID *id, ...) {
  (void)env; (void)cls; va_list va; va_start(va, id); juint r = call_int(id->name, va); va_end(va); return r;
}
// System.nanoTime()/currentTimeMillis() & SystemClock.uptimeMillis()/elapsedRealtime():
// the engine reads one of these EVERY frame to advance its clock. Returning 0 froze
// game time (black screen -- splash/loading never progressed). Serve real, advancing
// time. No-arg methods, so the same impl backs the non-V/V/A slots (132/133/134).
static int64_t j_CallStaticLongMethodV(void *env, void *cls, FakeID *id, va_list va) {
  (void)env; (void)cls; (void)va;
  const char *n = id ? id->name : "";
  struct timespec ts;
  if (strstr(n, "nano")) { // System.nanoTime() -> monotonic nanoseconds
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
  }
  if (strstr(n, "uptime") || strstr(n, "elapsed")) { // SystemClock.* -> monotonic ms
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
  }
  clock_gettime(CLOCK_REALTIME, &ts); // System.currentTimeMillis() -> epoch ms
  return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}
static void j_CallStaticVoidMethodV(void *env, void *cls, FakeID *id, va_list va) { (void)env; call_void(cls, id->name, va); }
static void j_CallStaticVoidMethod(void *env, void *cls, FakeID *id, ...) {
  va_list va; va_start(va, id); call_void(cls, id->name, va); va_end(va);
}

static void *j_NewString(void *env, const uint16_t *unicode, int len);

static void *nx_string_from_bytes(void *arr_obj, int off, int len, int has_range) {
  FakePriArray *ba = arr_obj;
  if (!ba || ba->tag != TAG_PRIARR || !ba->data || ba->len <= 0)
    return jni_make_string("");
  int start = has_range ? off : 0;
  int n = has_range ? len : ba->len;
  if (start < 0) start = 0;
  if (start > ba->len) start = ba->len;
  if (n < 0) n = 0;
  if (start + n > ba->len) n = ba->len - start;
  char *buf = malloc((size_t)n + 1);
  if (!buf) return jni_make_string("");
  if (n > 0) memcpy(buf, (const char *)ba->data + start, (size_t)n);
  buf[n] = '\0';
  void *res = jni_make_string(buf);
  free(buf);
  return res;
}

static void *j_NewObjectV(void *env, void *cls, FakeID *id, va_list va) {
  const char *clsname = obj_label(cls);
  const char *sig = id ? id->sig : "";
  // new java/lang/String(byte[], "UTF-8") etc.: Unity constructs every PlayerPrefs
  // key/value Java String this way instead of NewStringUTF. Returning a generic
  // FakeObject collapsed every key to "" and broke PlayerPrefs + Uri.encode/decode.
  if (!strcmp(clsname, "java/lang/String") || !strcmp(clsname, "java.lang.String")) {
    void *res = NULL;
    if (!strncmp(sig, "([BII", 5)) {
      void *ba = va_arg(va, void *);
      int off = va_arg(va, int);
      int len = va_arg(va, int);
      res = nx_string_from_bytes(ba, off, len, 1);
    } else if (!strncmp(sig, "([B", 3)) {
      void *ba = va_arg(va, void *);
      res = nx_string_from_bytes(ba, 0, 0, 0);
    } else if (!strncmp(sig, "([CII", 5)) {
      FakePriArray *ca = va_arg(va, void *);
      int off = va_arg(va, int);
      int len = va_arg(va, int);
      if (ca && ca->tag == TAG_PRIARR && ca->data && off >= 0 && len > 0 && off + len <= ca->len)
        res = j_NewString(env, (const uint16_t *)ca->data + off, len);
      else
        res = jni_make_string("");
    } else if (!strncmp(sig, "([C", 3)) {
      FakePriArray *ca = va_arg(va, void *);
      if (ca && ca->tag == TAG_PRIARR && ca->data && ca->len > 0)
        res = j_NewString(env, (const uint16_t *)ca->data, ca->len);
      else
        res = jni_make_string("");
    } else if (!strncmp(sig, "(Ljava/lang/String;)", 20)) {
      void *s = va_arg(va, void *);
      res = jni_make_string(obj_str(s));
    } else {
      res = jni_make_string("");
    }
    static unsigned str_logs;
    if (__atomic_fetch_add(&str_logs, 1, __ATOMIC_RELAXED) < 16)
      debugPrintf("JNI: NewObject(java/lang/String %s) -> \"%s\"\n", sig, obj_str(res));
    return res;
  }
  static unsigned no_logs;
  if (__atomic_fetch_add(&no_logs, 1, __ATOMIC_RELAXED) < 32)
    debugPrintf("JNI: NewObject(%s)\n", clsname);
  // new Scanner(InputStream): inherit the stream's byte payload so the
  // subsequent useDelimiter()/next() can return the asset contents.
  if (strstr(clsname, "Scanner")) {
    FakeObject *src = va_arg(va, void *);
    if (src && src->tag == TAG_OBJECT && src->data && src->data_len) {
      char *copy = malloc(src->data_len + 1);
      if (copy) {
        memcpy(copy, src->data, src->data_len);
        copy[src->data_len] = 0;
        return jni_make_stream("java.util.Scanner", copy, src->data_len);
      }
    }
    return jni_make_stream("java.util.Scanner", NULL, 0);
  }
  return jni_make_object("newobject");
}
static void *j_NewObject(void *env, void *cls, FakeID *id, ...) {
  va_list va; va_start(va, id); void *r = j_NewObjectV(env, cls, id, va); va_end(va); return r;
}
static void *j_NewObjectA(void *env, void *cls, FakeID *id, const void *args) {
  const char *clsname = obj_label(cls);
  const char *sig = id ? id->sig : "";
  const void *const *a = (const void *const *)args;
  if (!strcmp(clsname, "java/lang/String") || !strcmp(clsname, "java.lang.String")) {
    if (!strncmp(sig, "([BII", 5) && a) {
      int32_t off = 0, len = 0;
      memcpy(&off, &a[1], 4); memcpy(&len, &a[2], 4);
      return nx_string_from_bytes((void *)a[0], off, len, 1);
    }
    if (!strncmp(sig, "([B", 3) && a)
      return nx_string_from_bytes((void *)a[0], 0, 0, 0);
    if (!strncmp(sig, "([CII", 5) && a) {
      FakePriArray *ca = (FakePriArray *)a[0];
      int32_t off = 0, len = 0;
      memcpy(&off, &a[1], 4); memcpy(&len, &a[2], 4);
      if (ca && ca->tag == TAG_PRIARR && ca->data && off >= 0 && len > 0 && off + len <= ca->len)
        return j_NewString(env, (const uint16_t *)ca->data + off, len);
      return jni_make_string("");
    }
    if (!strncmp(sig, "([C", 3) && a) {
      FakePriArray *ca = (FakePriArray *)a[0];
      if (ca && ca->tag == TAG_PRIARR && ca->data && ca->len > 0)
        return j_NewString(env, (const uint16_t *)ca->data, ca->len);
      return jni_make_string("");
    }
    if (!strncmp(sig, "(Ljava/lang/String;)", 20) && a)
      return jni_make_string(obj_str((void *)a[0]));
    return jni_make_string("");
  }
  static unsigned noa_logs;
  if (__atomic_fetch_add(&noa_logs, 1, __ATOMIC_RELAXED) < 32)
    debugPrintf("JNI: NewObjectA(%s)\n", clsname);
  if (strstr(clsname, "Scanner") && a) {
    FakeObject *src = (FakeObject *)a[0];
    if (src && src->tag == TAG_OBJECT && src->data && src->data_len) {
      char *copy = malloc(src->data_len + 1);
      if (copy) {
        memcpy(copy, src->data, src->data_len);
        copy[src->data_len] = 0;
        return jni_make_stream("java.util.Scanner", copy, src->data_len);
      }
    }
    return jni_make_stream("java.util.Scanner", NULL, 0);
  }
  return jni_make_object("newobject");
}

// --- fields ----------------------------------------------------------------

static void *j_GetObjectField(void *env, void *obj, FakeID *id) {
  (void)env; (void)obj;
  // ApplicationInfo string fields the engine reads for its data/lib paths.
  if (!strcmp(id->name, "sourceDir") || !strcmp(id->name, "publicSourceDir") ||
      !strcmp(id->name, "dataDir") || !strcmp(id->name, "nativeLibraryDir")) {
    const char *p = !strcmp(id->name, "sourceDir") ||
                    !strcmp(id->name, "publicSourceDir") ? XDIVE_APK_PATH : XDIVE_DATA_PATH;
    debugPrintf("JNI: GetObjectField(%s) -> \"%s\"\n", id->name, p);
    return jni_make_string(p);
  }
  // PackageInfo.versionName: the app version string. Null deref'd in the
  // device-info path (DeviceHelper/SetupEnvironment). Match the APK (v1.0.1).
  if (!strcmp(id->name, "versionName")) {
    debugPrintf("JNI: GetObjectField(versionName) -> \"1.0.1\"\n");
    return jni_make_string("1.0.1");
  }
  debugPrintf("JNI: GetObjectField(%s) -> null\n", id->name);
  return NULL;
}
static juint j_GetBooleanField(void *env, void *obj, FakeID *id) { (void)env; (void)obj; (void)id; return 0; }
static juint j_GetIntField(void *env, void *obj, FakeID *id) { (void)env; (void)obj; (void)id; return 0; }
static juint j_GetLongField(void *env, void *obj, FakeID *id) { (void)env; (void)obj; (void)id; return 0; }
static float j_GetFloatField(void *env, void *obj, FakeID *id) { (void)env; (void)obj; (void)id; return 0.0f; }
// android.os.Build.* device strings: Unity strcasecmp()s these for per-OEM
// workarounds (e.g. strcasecmp(MANUFACTURER, "Amazon")), so a null here crashes
// in strcasecmp(NULL, ...). Hand back harmless non-empty values; everything else
// (service-name / setting / ID constants the engine already treats as null)
// stays null.
static const char *build_field_value(const char *n) {
  if (!strcmp(n, "MANUFACTURER")) return "Nintendo";
  if (!strcmp(n, "MODEL"))        return "Switch";
  if (!strcmp(n, "BRAND"))        return "Nintendo";
  if (!strcmp(n, "DEVICE"))       return "Switch";
  if (!strcmp(n, "PRODUCT"))      return "Switch";
  if (!strcmp(n, "BOARD"))        return "nx";
  if (!strcmp(n, "HARDWARE"))     return "nx";
  if (!strcmp(n, "FINGERPRINT"))  return "Nintendo/Switch/nx:9/REL/1:user/release-keys";
  if (!strcmp(n, "DISPLAY"))      return "Switch";
  if (!strcmp(n, "HOST"))         return "switch";
  if (!strcmp(n, "ID"))           return "NX";
  if (!strcmp(n, "BOOTLOADER"))   return "unknown";
  if (!strcmp(n, "TAGS"))         return "release-keys";
  if (!strcmp(n, "TYPE"))         return "user";
  if (!strcmp(n, "USER"))         return "user";
  if (!strcmp(n, "CODENAME"))     return "REL";
  if (!strcmp(n, "RELEASE"))      return "9";   // Build.VERSION.RELEASE
  if (!strcmp(n, "INCREMENTAL"))  return "1";   // Build.VERSION.INCREMENTAL
  return NULL;
}
static void *j_GetStaticObjectField(void *env, void *cls, FakeID *id) {
  (void)env; (void)cls;
  // UnityPlayer.currentActivity / currentContext: on a real device this is NEVER
  // null -- platform code (CRIWARE audio, localization, services...) dereferences
  // it, so null breaks the bootstrap. Hand back a stable fake Activity; its methods
  // (getSystemService/getAssets/getPackageName/getWindow/runOnUiThread...) are
  // already served by call_object. Interned so identity checks are stable.
  if (!strcmp(id->name, "currentActivity") || !strcmp(id->name, "currentContext")) {
    static unsigned act_logs;
    if (__atomic_fetch_add(&act_logs, 1, __ATOMIC_RELAXED) < 8)
      debugPrintf("JNI: GetStaticObjectField(%s) -> Activity\n", id->name);
    return intern_singleton("com.unity3d.player.UnityPlayerActivity");
  }
  const char *v = build_field_value(id->name);
  if (v) {
    static unsigned bf_logs;
    if (__atomic_fetch_add(&bf_logs, 1, __ATOMIC_RELAXED) < 24)
      debugPrintf("JNI: GetStaticObjectField(%s) -> \"%s\"\n", id->name, v);
    return jni_make_string(v);
  }
  // Context service-name constants (AUDIO_SERVICE->"audio", WINDOW_SERVICE->"window"...):
  // the value is the lowercased prefix. Needed so getSystemService("audio") can hand
  // back an AudioManager (CRIWARE queries the output sample rate through it).
  const char *suf = strstr(id->name, "_SERVICE");
  if (suf && suf[8] == 0) {
    char nb[64];
    size_t pre = (size_t)(suf - id->name);
    if (pre && pre < sizeof(nb)) {
      for (size_t i = 0; i < pre; i++) { char c = id->name[i]; nb[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
      nb[pre] = 0;
      static unsigned svcf_logs;
      if (__atomic_fetch_add(&svcf_logs, 1, __ATOMIC_RELAXED) < 12)
        debugPrintf("JNI: GetStaticObjectField(%s) -> \"%s\"\n", id->name, nb);
      return jni_make_string(nb);
    }
  }
  static unsigned gsof_logs;
  if (__atomic_fetch_add(&gsof_logs, 1, __ATOMIC_RELAXED) < 32)
    debugPrintf("JNI: GetStaticObjectField(%s) -> null\n", id->name);
  return NULL;
}
static juint j_GetStaticIntField(void *env, void *cls, FakeID *id) {
  /* Keep SDK_INT=0 (hardware-proven boot path): reporting 28 flips 48
   * libunity GetApiLevel() branches (GLES 3.2, FrameMetrics, SwappyDisplayManager
   * API 23+ looper, DisplayCutout) and CRIWARE's AAudio path, while InputDevice
   * gamepad enumeration does not consult GetApiLevel() at all. */
  (void)env; (void)cls; (void)id;
  return 0;
}

// --- strings ---------------------------------------------------------------

static void *j_NewStringUTF(void *env, const char *utf) { (void)env; return jni_make_string(utf); }
// NewString(jchar* unicode, jsize len): Unity's ReflectionHelper builds field/method
// name strings with this; returning null (the old default) broke reflection, so the
// device-id lookup it drives kept failing -> endless getDeviceIds retry. Convert the
// UTF-16 (BMP) to UTF-8 into a FakeString.
static void *j_NewString(void *env, const uint16_t *unicode, int len) {
  (void)env;
  if (!unicode || len <= 0) return jni_make_string("");
  char *buf = malloc((size_t)len * 3 + 1);
  if (!buf) return jni_make_string("");
  int j = 0;
  for (int i = 0; i < len; i++) {
    uint16_t c = unicode[i];
    if (c < 0x80) buf[j++] = (char)c;
    else if (c < 0x800) { buf[j++] = (char)(0xC0 | (c >> 6)); buf[j++] = (char)(0x80 | (c & 0x3F)); }
    else { buf[j++] = (char)(0xE0 | (c >> 12)); buf[j++] = (char)(0x80 | ((c >> 6) & 0x3F)); buf[j++] = (char)(0x80 | (c & 0x3F)); }
  }
  buf[j] = 0;
  void *s = jni_make_string(buf);
  free(buf);
  return s;
}
static const char *j_GetStringUTFChars(void *env, void *jstr, uint8_t *is_copy) { (void)env; if (is_copy) *is_copy = 0; return obj_str(jstr); }
static void j_ReleaseStringUTFChars(void *env, void *jstr, const char *utf) { (void)env; (void)jstr; (void)utf; }
static juint j_GetStringUTFLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }
static juint j_GetStringLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }

static const uint16_t *j_GetStringChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env;
  if (is_copy) *is_copy = 1;
  const char *utf = obj_str(jstr);
  const int len = strlen(utf);
  uint16_t *out = calloc(len + 1, sizeof(uint16_t));
  for (int i = 0; i < len; i++)
    out[i] = (uint8_t)utf[i];
  return out;
}
static void j_ReleaseStringChars(void *env, void *jstr, const uint16_t *chars) { (void)env; (void)jstr; free((void *)chars); }

// --- arrays ----------------------------------------------------------------

static juint j_GetArrayLength(void *env, void *arr) {
  (void)env;
  FakeObjArray *a = arr;
  if (a && (a->tag == TAG_OBJARR || a->tag == TAG_PRIARR))
    return a->len;
  return 0;
}
static void *j_GetObjectArrayElement(void *env, void *arr, int idx) {
  (void)env;
  FakeObjArray *a = arr;
  if (a && a->tag == TAG_OBJARR && idx >= 0 && idx < a->len)
    return jni_retain_local(a->items[idx]);
  return NULL;
}
static void j_SetObjectArrayElement(void *env, void *arr, int idx, void *val) {
  (void)env;
  FakeObjArray *a = arr;
  if (a && a->tag == TAG_OBJARR && idx >= 0 && idx < a->len)
    a->items[idx] = val;
}
static void *j_NewObjectArray(void *env, int len, void *cls, void *init) {
  (void)env; (void)cls;
  FakeObjArray *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->tag = TAG_OBJARR;
  a->lrefs = 1;
  a->len = len;
  a->items = calloc(len ? len : 1, sizeof(void *));
  for (int i = 0; i < len; i++)
    a->items[i] = init;
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  jni_push_frame_slot(a);
  return a;
}
static void *new_pri_array(int len, int elem_size) {
  FakePriArray *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->tag = TAG_PRIARR;
  a->lrefs = 1;
  a->len = len;
  a->elem_size = elem_size;
  a->data = calloc(len ? len : 1, elem_size);
  __atomic_add_fetch(&g_jni_live_objs, 1, __ATOMIC_RELAXED);
  jni_push_frame_slot(a);
  return a;
}
static void *j_NewBooleanArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewByteArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewIntArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_NewFloatArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_GetPriArrayElements(void *env, void *arr, uint8_t *is_copy) {
  (void)env;
  if (is_copy) *is_copy = 0;
  FakePriArray *a = arr;
  return (a && a->tag == TAG_PRIARR) ? a->data : NULL;
}
static void j_ReleasePriArrayElements(void *env, void *arr, void *elems, int mode) { (void)env; (void)arr; (void)elems; (void)mode; }
static void j_GetPriArrayRegion(void *env, void *arr, int start, int len, void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy(buf, (char *)a->data + start * a->elem_size, len * a->elem_size);
}
static void j_SetPriArrayRegion(void *env, void *arr, int start, int len, const void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy((char *)a->data + start * a->elem_size, buf, len * a->elem_size);
}

// --- RegisterNatives: capture the engine's native methods ------------------

static juint j_RegisterNatives(void *env, void *cls, const JNINativeMethod *methods, int n) {
  (void)env;
  const char *clsname = obj_label(cls);
  debugPrintf("JNI: RegisterNatives(%s, %d)\n", clsname, n);
  mutexLock(&g_jni_lock);
  for (int i = 0; i < n; i++) {
    if (natives_count >= MAX_NATIVES) {
      debugPrintf("JNI: native table full!\n");
      break;
    }
    JniNative *e = &natives[natives_count++];
    snprintf(e->cls, sizeof(e->cls), "%s", clsname);
    snprintf(e->name, sizeof(e->name), "%s", methods[i].name ? methods[i].name : "");
    snprintf(e->sig, sizeof(e->sig), "%s", methods[i].signature ? methods[i].signature : "");
    e->fn = methods[i].fnPtr;
  }
  mutexUnlock(&g_jni_lock);
  return JNI_OK;
}

static juint j_GetJavaVM(void *env, void **vm) { (void)env; *vm = fake_vm; return JNI_OK; }
static juint j_ExceptionCheck(void *env) { (void)env; return 0; }
static void *j_ExceptionOccurred(void *env) { (void)env; return NULL; }
static void j_void_1(void *env) { (void)env; }
static juint j_PushLocalFrame(void *env, int cap) {
  (void)env; (void)cap;
  JniThreadState *ts = jni_thread_state(1);
  if (ts && ts->frame_depth < JNI_MAX_FRAMES)
    ts->frame_base[ts->frame_depth++] = ts->local_count;
  return 0;
}
static void *j_PopLocalFrame(void *env, void *result) {
  (void)env;
  JniThreadState *ts = jni_thread_state(0);
  if (!ts || ts->frame_depth <= 0) return result;
  /* Retain result BEFORE draining the popped frame so it survives even if it
   * was allocated inside this frame, then hand ownership to the parent frame. */
  if (jni_is_dynamic_ref(result))
    __atomic_add_fetch(&((JniRefHdr *)result)->lrefs, 1, __ATOMIC_ACQ_REL);
  int base = ts->frame_base[--ts->frame_depth];
  for (int i = ts->local_count - 1; i >= base; i--) {
    void *obj = ts->locals[i];
    ts->locals[i] = NULL;
    if (obj) jni_drop_local(obj);
  }
  ts->local_count = base;
  if (result && ts->frame_depth > 0 && jni_is_dynamic_ref(result) &&
      ts->local_count < JNI_MAX_LOCALS)
    ts->locals[ts->local_count++] = result;
  return result;
}
static juint j_EnsureLocalCapacity(void *env, int cap) { (void)env; (void)cap; return 0; }
static int cls_name_eq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    char ca = (*a == '.') ? '/' : *a;
    char cb = (*b == '.') ? '/' : *b;
    if (ca != cb) return 0;
    a++; b++;
  }
  return *a == '\0' && *b == '\0';
}
static juint j_IsInstanceOf(void *env, void *obj, void *cls) {
  (void)env;
  if (!obj || !cls) return 0;
  const char *cn = obj_label(cls);
  if (input_owns_recv(obj)) {
    if (strstr(cn, "MotionEvent")) return input_recv_is_motion(obj) ? 1 : 0;
    if (strstr(cn, "KeyEvent"))    return input_recv_is_motion(obj) ? 0 : 1;
    return 1;
  }
  uint32_t tag = *(uint32_t *)obj;
  if (tag == TAG_STRING) {
    return cls_name_eq(cn, "java/lang/String") ||
           cls_name_eq(cn, "java/lang/CharSequence") ||
           cls_name_eq(cn, "java/lang/Object");
  }
  if (tag == TAG_OBJECT) {
    const char *on = ((FakeObject *)obj)->label;
    if (!strncmp(on, "java/lang/", 10) || !strncmp(on, "java.lang.", 10) ||
        cls_name_eq(on, "java/util/Map$Entry") ||
        cls_name_eq(on, "android/view/InputDevice$MotionRange")) {
      return cls_name_eq(on, cn) || cls_name_eq(cn, "java/lang/Object");
    }
  }
  return 1;
}
static juint j_IsSameObject(void *env, void *a, void *b) { (void)env; return a == b; }

static juint j_unimplemented(void) {
  // Decode which JNIEnv slot was called: the call site is `ldr xN,[xM,#off]; blr`
  // so the LDR a couple instructions before our return address carries the slot
  // index (imm12, already in 8-byte units for a 64-bit load).
  uint32_t *ra = (uint32_t *)__builtin_return_address(0);
  int slot = -1;
  for (int i = 1; i <= 4; i++) {
    uint32_t insn = ra[-i];
    if ((insn & 0xFFC00000u) == 0xF9400000u) { // LDR Xt,[Xn,#imm12*8]
      slot = (insn >> 10) & 0xFFF;
      break;
    }
  }
  debugPrintf("JNI: ** unimplemented JNIEnv slot %d ** (ra=%p)\n", slot, (void *)ra);
  return 0;
}

// ---------------------------------------------------------------------------
// table assembly (indices per the JNI specification)
// ---------------------------------------------------------------------------

static void *env_table[233];
static void **env_table_ptr = env_table;
void *fake_env = &env_table_ptr;

static juint vm_DestroyJavaVM(void *vm) { (void)vm; return JNI_OK; }
static juint vm_AttachCurrentThread(void *vm, void **env, void *args) { (void)vm; (void)args; if (env) *env = fake_env; return JNI_OK; }
static juint vm_DetachCurrentThread(void *vm) {
  (void)vm;
  JniThreadState *ts = jni_thread_state(0);
  if (ts) {
    for (int i = ts->local_count - 1; i >= 0; i--) {
      void *obj = ts->locals[i];
      ts->locals[i] = NULL;
      if (obj) jni_drop_local(obj);
    }
    ts->local_count = 0;
    ts->frame_depth = 0;
    __atomic_store_n(&ts->tid, 0, __ATOMIC_RELEASE);
  }
  return JNI_OK;
}
static juint vm_GetEnv(void *vm, void **env, int version) { (void)vm; (void)version; if (env) *env = fake_env; return JNI_OK; }

static void *vm_table[8];
static void **vm_table_ptr = vm_table;
void *fake_vm = &vm_table_ptr;

void jni_init(void) {
  nx_init_locale();
  for (int i = 0; i < 233; i++)
    env_table[i] = (void *)j_unimplemented;

  env_table[4]  = (void *)j_GetVersion;
  env_table[6]  = (void *)j_FindClass;
  env_table[7]  = (void *)j_FromReflectedMethod;   // FromReflectedMethod
  env_table[9]  = (void *)j_ToReflectedMethod;     // ToReflectedMethod
  env_table[15] = (void *)j_ExceptionOccurred;
  env_table[16] = (void *)j_void_1;     // ExceptionDescribe
  env_table[17] = (void *)j_void_1;     // ExceptionClear
  env_table[19] = (void *)j_PushLocalFrame;
  env_table[20] = (void *)j_PopLocalFrame;
  env_table[21] = (void *)j_NewGlobalRef;
  env_table[22] = (void *)j_DeleteGlobalRef;
  env_table[23] = (void *)j_DeleteLocalRef;
  env_table[24] = (void *)j_IsSameObject;
  env_table[25] = (void *)j_NewLocalRef;
  env_table[26] = (void *)j_EnsureLocalCapacity;
  env_table[28] = (void *)j_NewObject;
  env_table[29] = (void *)j_NewObjectV;
  env_table[30] = (void *)j_NewObjectA;
  env_table[31] = (void *)j_GetObjectClass;
  env_table[32] = (void *)j_IsInstanceOf;
  env_table[33] = (void *)j_GetMethodID;
  env_table[34] = (void *)j_CallObjectMethod;
  env_table[35] = (void *)j_CallObjectMethodV;
  env_table[36] = (void *)j_CallObjectMethodA;   // reflective object calls (getPackageManager, ...)
  env_table[39] = (void *)j_CallBooleanMethodA;
  env_table[51] = (void *)j_CallIntMethodA;
  env_table[63] = (void *)j_CallVoidMethodA;
  env_table[37] = (void *)j_CallBooleanMethod;
  env_table[38] = (void *)j_CallBooleanMethodV;
  env_table[49] = (void *)j_CallIntMethod;
  env_table[50] = (void *)j_CallIntMethodV;
  env_table[52] = (void *)j_CallLongMethod;
  env_table[53] = (void *)j_CallLongMethodV;
  env_table[54] = (void *)j_CallLongMethodA;
  env_table[55] = (void *)j_CallFloatMethod;    // CallFloatMethod (direct; MotionEvent getX/getY)
  env_table[56] = (void *)j_CallFloatMethodV;   // CallFloatMethodV (C++ path; MotionEvent getX/getY)
  env_table[57] = (void *)j_CallFloatMethodA;   // CallFloatMethodA (array-arg)
  env_table[61] = (void *)j_CallVoidMethod;
  env_table[62] = (void *)j_CallVoidMethodV;
  env_table[94] = (void *)j_GetFieldID;
  env_table[95] = (void *)j_GetObjectField;
  env_table[96] = (void *)j_GetBooleanField;
  env_table[100] = (void *)j_GetIntField;
  env_table[101] = (void *)j_GetLongField;
  env_table[102] = (void *)j_GetFloatField;
  env_table[113] = (void *)j_GetMethodID;            // GetStaticMethodID
  env_table[114] = (void *)j_CallStaticObjectMethod;
  env_table[115] = (void *)j_CallStaticObjectMethodV;
  env_table[116] = (void *)j_CallStaticObjectMethodA;
  env_table[118] = (void *)j_CallStaticBooleanMethod;
  env_table[119] = (void *)j_CallStaticBooleanMethodV;
  env_table[130] = (void *)j_CallStaticIntMethod;
  env_table[131] = (void *)j_CallStaticIntMethodV;
  env_table[132] = (void *)j_CallStaticLongMethodV; // CallStaticLongMethod
  env_table[133] = (void *)j_CallStaticLongMethodV; // CallStaticLongMethodV (System.nanoTime etc.)
  env_table[134] = (void *)j_CallStaticLongMethodV; // CallStaticLongMethodA
  env_table[141] = (void *)j_CallStaticVoidMethod;
  env_table[142] = (void *)j_CallStaticVoidMethodV;
  env_table[144] = (void *)j_GetFieldID;             // GetStaticFieldID
  env_table[145] = (void *)j_GetStaticObjectField;
  env_table[150] = (void *)j_GetStaticIntField;
  env_table[164] = (void *)j_GetStringLength;
  env_table[165] = (void *)j_GetStringChars;
  env_table[166] = (void *)j_ReleaseStringChars;
  env_table[163] = (void *)j_NewString;
  env_table[167] = (void *)j_NewStringUTF;
  env_table[168] = (void *)j_GetStringUTFLength;
  env_table[169] = (void *)j_GetStringUTFChars;
  env_table[170] = (void *)j_ReleaseStringUTFChars;
  env_table[171] = (void *)j_GetArrayLength;
  env_table[172] = (void *)j_NewObjectArray;
  env_table[173] = (void *)j_GetObjectArrayElement;
  env_table[174] = (void *)j_SetObjectArrayElement;
  env_table[175] = (void *)j_NewBooleanArray;
  env_table[176] = (void *)j_NewByteArray;
  env_table[179] = (void *)j_NewIntArray;
  env_table[181] = (void *)j_NewFloatArray;
  env_table[183] = (void *)j_GetPriArrayElements; // boolean
  env_table[184] = (void *)j_GetPriArrayElements; // byte
  env_table[185] = (void *)j_GetPriArrayElements; // char
  env_table[186] = (void *)j_GetPriArrayElements; // short
  env_table[187] = (void *)j_GetPriArrayElements; // int
  env_table[188] = (void *)j_GetPriArrayElements; // long
  env_table[189] = (void *)j_GetPriArrayElements; // float
  env_table[190] = (void *)j_GetPriArrayElements; // double
  for (int i = 191; i <= 198; i++)
    env_table[i] = (void *)j_ReleasePriArrayElements;
  for (int i = 199; i <= 206; i++)
    env_table[i] = (void *)j_GetPriArrayRegion;
  for (int i = 207; i <= 214; i++)
    env_table[i] = (void *)j_SetPriArrayRegion;
  env_table[215] = (void *)j_RegisterNatives;
  env_table[216] = (void *)j_ret0_2;    // UnregisterNatives
  env_table[217] = (void *)j_ret0_2;    // MonitorEnter
  env_table[218] = (void *)j_ret0_2;    // MonitorExit
  env_table[219] = (void *)j_GetJavaVM;
  env_table[222] = (void *)j_GetPriArrayElements;     // GetPrimitiveArrayCritical
  env_table[223] = (void *)j_ReleasePriArrayElements; // ReleasePrimitiveArrayCritical
  env_table[226] = (void *)j_NewGlobalRef;    // NewWeakGlobalRef
  env_table[227] = (void *)j_DeleteGlobalRef; // DeleteWeakGlobalRef
  env_table[228] = (void *)j_ExceptionCheck;

  vm_table[3] = (void *)vm_DestroyJavaVM;
  vm_table[4] = (void *)vm_AttachCurrentThread;
  vm_table[5] = (void *)vm_DetachCurrentThread;
  vm_table[6] = (void *)vm_GetEnv;
  vm_table[7] = (void *)vm_AttachCurrentThread; // AttachCurrentThreadAsDaemon

  debugPrintf("JNI: fake environment initialized (env=%p vm=%p locale=%s)\n", fake_env, fake_vm, g_loc.tag);
}
