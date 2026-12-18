/* opensl_shim.c -- silent, contract-correct OpenSL ES backend for CRIWARE.
 *
 * The Switch build has no Android audio HAL yet, but CRI Atom still requires
 * the normal engine -> output mix -> player -> buffer queue object graph.  We
 * accept PCM buffers, discard their contents, and complete one queued buffer
 * per timer period so CRI's server can keep producing data.
 *
 * Important invariants:
 *   - every native thread that enters an Android .so owns bionic TLS;
 *   - a completion callback is fired only for a buffer actually dequeued;
 *   - callbacks run without the shim lock held (they may call Enqueue);
 *   - an object is not recycled while one of its callbacks is in flight.
 *
 * This software may be modified and distributed under the terms of the MIT
 * license. See the LICENSE file for details.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <switch.h>

#include "util.h"

typedef int32_t  SLresult;
typedef uint32_t SLuint32;
typedef int32_t  SLint32;
typedef uint32_t SLboolean;
typedef int32_t  SLmillibel;

#define SL_RESULT_SUCCESS                 0
#define SL_RESULT_PRECONDITIONS_VIOLATED  1
#define SL_RESULT_PARAMETER_INVALID       2
#define SL_RESULT_MEMORY_FAILURE          3
#define SL_RESULT_RESOURCE_ERROR          4
#define SL_RESULT_FEATURE_UNSUPPORTED    12

#define SL_OBJECT_STATE_REALIZED 2
#define SL_PLAYSTATE_STOPPED      1
#define SL_PLAYSTATE_PAUSED       2
#define SL_PLAYSTATE_PLAYING      3

/* Interface-ID identity objects.  The imported SL_IID_* data symbols contain
 * pointers to these unique addresses (see imports.c). */
static const char iid_engine, iid_play, iid_record, iid_volume;
static const char iid_bq, iid_androidbq, iid_androidcfg;
void *fake_SL_IID_ENGINE                   = (void *)&iid_engine;
void *fake_SL_IID_PLAY                     = (void *)&iid_play;
void *fake_SL_IID_RECORD                   = (void *)&iid_record;
void *fake_SL_IID_VOLUME                   = (void *)&iid_volume;
void *fake_SL_IID_BUFFERQUEUE              = (void *)&iid_bq;
void *fake_SL_IID_ANDROIDSIMPLEBUFFERQUEUE = (void *)&iid_androidbq;
void *fake_SL_IID_ANDROIDCONFIGURATION     = (void *)&iid_androidcfg;

/* Source-format descriptors passed to CreateAudioPlayer (OpenSL ES 1.0.1). */
typedef struct {
  SLuint32 formatType, numChannels, samplesPerSec, bitsPerSample,
           containerSize, channelMask, endianness;
} SLDataFormat_PCM_t;
typedef struct { void *pLocator; void *pFormat; } SLDataSource_t;
#define SL_DATAFORMAT_PCM 2

typedef struct SLObj SLObj;
typedef struct {
  const void *vt; /* ABI: an interface handle points at its vtable pointer */
  SLObj *obj;
} Itf;

typedef void (*SLBufferQueueCallback)(void *caller, void *context);

typedef enum {
  SL_OBJ_ENGINE,
  SL_OBJ_OUTPUT_MIX,
  SL_OBJ_PLAYER,
} SLObjKind;

struct SLObj {
  const void *obj_vt; /* SLObjectItf handle; MUST remain field zero */
  Itf engine, play, bq, volume, config;

  SLBufferQueueCallback bq_cb;
  void *bq_ctx;
  SLuint32 play_state;
  SLuint32 bq_count;
  SLuint32 bq_index;
  SLuint32 callbacks_in_flight;
  SLmillibel volume_level;
  SLboolean muted;
  SLObjKind kind;
  int retiring;

  /* --- audout sink state (see "PCM sink" below) --- */
  SLuint32 rate, channels, bits;   /* source PCM format from CreateAudioPlayer */
  SLuint32 gain_q12;               /* linear gain, 4096 == unity              */
  double   rs_phase;               /* resampler carry between buffers         */
  u64      w_frames;               /* next absolute output frame this player writes */
};

#define MAX_OBJS 16
static SLObj g_objs[MAX_OBJS];

/* PCM sink (defined below, next to the pump that drains it) */
static Mutex    g_ring_lock;   /* guards the ring and every player's sink state */
static SLuint32 mb_to_q12(SLmillibel mb);
static SLuint32 audio_submit(SLObj *o, const void *buf, SLuint32 size);
static unsigned char g_obj_used[MAX_OBJS];
static Mutex g_sl_lock;

/* Method declarations used by the ABI vtables below. */
static SLresult obj_Realize(void *self, SLboolean async);
static SLresult obj_Resume(void *self, SLboolean async);
static SLresult obj_GetState(void *self, SLuint32 *state);
static SLresult obj_GetInterface(void *self, const void *iid, void *out_itf);
static SLresult obj_RegisterCallback(void *self, void *cb, void *ctx);
static SLresult obj_AbortAsyncOperation(void *self);
static void     obj_Destroy(void *self);
static SLresult obj_SetPriority(void *self, SLint32 priority, SLboolean preemptable);
static SLresult obj_GetPriority(void *self, SLint32 *priority);
static SLresult obj_SetLossOfControlInterfaces(void *self, SLint32 count,
                                               const void *ids, SLboolean enabled);

static SLresult eng_CreateAudioPlayer(void *self, void **player, void *src, void *snk,
                                      SLuint32 count, const void *ids, const void *required);
static SLresult eng_CreateAudioRecorder(void *self, void **recorder, void *src, void *snk,
                                        SLuint32 count, const void *ids, const void *required);
static SLresult eng_CreateOutputMix(void *self, void **mix, SLuint32 count,
                                    const void *ids, const void *required);

static SLresult play_SetPlayState(void *self, SLuint32 state);
static SLresult play_GetPlayState(void *self, SLuint32 *state);
static SLresult play_GetZero(void *self, SLuint32 *value);
static SLresult play_SetValue(void *self, SLuint32 value);
static SLresult play_NoArgs(void *self);
static SLresult play_RegisterCallback(void *self, void *cb, void *ctx);

static SLresult bq_Enqueue(void *self, const void *buf, SLuint32 size);
static SLresult bq_Clear(void *self);
static SLresult bq_GetState(void *self, void *state);
static SLresult bq_RegisterCallback(void *self, void *cb, void *ctx);

static SLresult vol_SetVolumeLevel(void *self, SLmillibel level);
static SLresult vol_GetVolumeLevel(void *self, SLmillibel *level);
static SLresult vol_GetMaxVolumeLevel(void *self, SLmillibel *level);
static SLresult vol_SetMute(void *self, SLboolean mute);
static SLresult vol_GetMute(void *self, SLboolean *mute);
static SLresult vol_SetBool(void *self, SLboolean value);
static SLresult vol_GetBool(void *self, SLboolean *value);
static SLresult vol_SetPosition(void *self, SLint32 value);
static SLresult vol_GetPosition(void *self, SLint32 *value);

static SLresult cfg_SetConfiguration(void *self, const void *key,
                                     const void *value, SLuint32 size);
static SLresult cfg_GetConfiguration(void *self, const void *key,
                                     SLuint32 *size, void *value);
static SLresult cfg_AcquireJavaProxy(void *self, SLuint32 type, void *proxy);
static SLresult cfg_ReleaseJavaProxy(void *self, SLuint32 type);

static SLresult sl_unsupported(void) { return SL_RESULT_FEATURE_UNSUPPORTED; }
#define UNSUPPORTED ((const void *)&sl_unsupported)

/* Slot order follows OpenSL ES 1.0.1. */
static const void *const OBJ_VT[] = {
  (const void *)&obj_Realize,
  (const void *)&obj_Resume,
  (const void *)&obj_GetState,
  (const void *)&obj_GetInterface,
  (const void *)&obj_RegisterCallback,
  (const void *)&obj_AbortAsyncOperation,
  (const void *)&obj_Destroy,
  (const void *)&obj_SetPriority,
  (const void *)&obj_GetPriority,
  (const void *)&obj_SetLossOfControlInterfaces,
};

static const void *const ENGINE_VT[] = {
  UNSUPPORTED, UNSUPPORTED,
  (const void *)&eng_CreateAudioPlayer,
  (const void *)&eng_CreateAudioRecorder,
  UNSUPPORTED, UNSUPPORTED, UNSUPPORTED,
  (const void *)&eng_CreateOutputMix,
  UNSUPPORTED, UNSUPPORTED, UNSUPPORTED, UNSUPPORTED, UNSUPPORTED,
  UNSUPPORTED, UNSUPPORTED,
};

static const void *const PLAY_VT[] = {
  (const void *)&play_SetPlayState,
  (const void *)&play_GetPlayState,
  (const void *)&play_GetZero,
  (const void *)&play_GetZero,
  (const void *)&play_RegisterCallback,
  (const void *)&play_SetValue,
  (const void *)&play_GetZero,
  (const void *)&play_SetValue,
  (const void *)&play_NoArgs,
  (const void *)&play_GetZero,
  (const void *)&play_SetValue,
  (const void *)&play_GetZero,
};

static const void *const BQ_VT[] = {
  (const void *)&bq_Enqueue,
  (const void *)&bq_Clear,
  (const void *)&bq_GetState,
  (const void *)&bq_RegisterCallback,
};

static const void *const VOLUME_VT[] = {
  (const void *)&vol_SetVolumeLevel,
  (const void *)&vol_GetVolumeLevel,
  (const void *)&vol_GetMaxVolumeLevel,
  (const void *)&vol_SetMute,
  (const void *)&vol_GetMute,
  (const void *)&vol_SetBool,
  (const void *)&vol_GetBool,
  (const void *)&vol_SetPosition,
  (const void *)&vol_GetPosition,
};

/* Android's configuration interface has four slots.  CRI uses the first to
 * select a playback stream type; a silent backend can accept and ignore it. */
static const void *const CONFIG_VT[] = {
  (const void *)&cfg_SetConfiguration,
  (const void *)&cfg_GetConfiguration,
  (const void *)&cfg_AcquireJavaProxy,
  (const void *)&cfg_ReleaseJavaProxy,
};

static void obj_init_itfs(SLObj *o, SLObjKind kind) {
  o->obj_vt = OBJ_VT;
  o->engine.vt = ENGINE_VT; o->engine.obj = o;
  o->play.vt   = PLAY_VT;   o->play.obj   = o;
  o->bq.vt     = BQ_VT;     o->bq.obj     = o;
  o->volume.vt = VOLUME_VT; o->volume.obj = o;
  o->config.vt = CONFIG_VT; o->config.obj = o;
  o->play_state = SL_PLAYSTATE_STOPPED;
  o->kind = kind;
}

static int obj_index(const SLObj *o) {
  const uintptr_t base = (uintptr_t)&g_objs[0];
  const uintptr_t end = (uintptr_t)&g_objs[MAX_OBJS];
  const uintptr_t p = (uintptr_t)o;
  if (p < base || p >= end || ((p - base) % sizeof(SLObj)) != 0)
    return -1;
  return (int)((p - base) / sizeof(SLObj));
}

static int obj_active_locked(const SLObj *o) {
  const int i = obj_index(o);
  return i >= 0 && g_obj_used[i] && !o->retiring;
}

static SLObj *obj_alloc(SLObjKind kind) {
  SLObj *o = NULL;
  mutexLock(&g_sl_lock);
  for (int i = 0; i < MAX_OBJS; i++) {
    if (g_obj_used[i])
      continue;
    o = &g_objs[i];
    memset(o, 0, sizeof(*o));
    obj_init_itfs(o, kind);
    g_obj_used[i] = 1; /* publish only after the complete object is visible */
    break;
  }
  mutexUnlock(&g_sl_lock);
  return o;
}

/* --- SLObjectItf --------------------------------------------------------- */

static SLresult obj_Realize(void *self, SLboolean async) {
  (void)self; (void)async; return SL_RESULT_SUCCESS;
}
static SLresult obj_Resume(void *self, SLboolean async) {
  (void)self; (void)async; return SL_RESULT_SUCCESS;
}
static SLresult obj_GetState(void *self, SLuint32 *state) {
  (void)self;
  if (!state) return SL_RESULT_PARAMETER_INVALID;
  *state = SL_OBJECT_STATE_REALIZED;
  return SL_RESULT_SUCCESS;
}
static SLresult obj_RegisterCallback(void *self, void *cb, void *ctx) {
  (void)self; (void)cb; (void)ctx; return SL_RESULT_SUCCESS;
}
static SLresult obj_AbortAsyncOperation(void *self) {
  (void)self; return SL_RESULT_SUCCESS;
}
static SLresult obj_SetPriority(void *self, SLint32 priority, SLboolean preemptable) {
  (void)self; (void)priority; (void)preemptable; return SL_RESULT_SUCCESS;
}
static SLresult obj_GetPriority(void *self, SLint32 *priority) {
  (void)self;
  if (!priority) return SL_RESULT_PARAMETER_INVALID;
  *priority = 0;
  return SL_RESULT_SUCCESS;
}
static SLresult obj_SetLossOfControlInterfaces(void *self, SLint32 count,
                                               const void *ids, SLboolean enabled) {
  (void)self; (void)count; (void)ids; (void)enabled; return SL_RESULT_SUCCESS;
}

static SLresult obj_GetInterface(void *self, const void *iid, void *out_itf) {
  SLObj *o = (SLObj *)self;
  if (!out_itf || !iid)
    return SL_RESULT_PARAMETER_INVALID;

  void *result = NULL;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(o);
  if (active) {
    if (o->kind == SL_OBJ_ENGINE && iid == &iid_engine)
      result = &o->engine;
    else if (o->kind == SL_OBJ_PLAYER && iid == &iid_play)
      result = &o->play;
    else if (o->kind == SL_OBJ_PLAYER && (iid == &iid_bq || iid == &iid_androidbq))
      result = &o->bq;
    else if (o->kind == SL_OBJ_PLAYER && iid == &iid_volume)
      result = &o->volume;
    else if (o->kind == SL_OBJ_PLAYER && iid == &iid_androidcfg)
      result = &o->config;
  }
  *(void **)out_itf = result;
  mutexUnlock(&g_sl_lock);

  if (!active)
    return SL_RESULT_PRECONDITIONS_VIOLATED;
  if (!result) {
    static unsigned logs;
    if (__sync_fetch_and_add(&logs, 1) < 8)
      debugPrintf("opensl: unsupported GetInterface iid=%p obj=%p\n", iid, (void *)o);
    return SL_RESULT_FEATURE_UNSUPPORTED;
  }
  return SL_RESULT_SUCCESS;
}

static void obj_Destroy(void *self) {
  SLObj *o = (SLObj *)self;
  mutexLock(&g_sl_lock);
  const int i = obj_index(o);
  if (i >= 0 && g_obj_used[i]) {
    o->retiring = 1;
    o->play_state = SL_PLAYSTATE_STOPPED;
    o->bq_cb = NULL;
    o->bq_ctx = NULL;
    o->bq_count = 0;
    if (o->callbacks_in_flight == 0)
      g_obj_used[i] = 0;
  }
  mutexUnlock(&g_sl_lock);
}

/* --- SLEngineItf --------------------------------------------------------- */

static int player_iid_supported(const void *iid) {
  return iid == &iid_play || iid == &iid_bq || iid == &iid_androidbq ||
         iid == &iid_volume || iid == &iid_androidcfg;
}

static SLresult validate_required_interfaces(SLuint32 count, const void *ids,
                                             const void *required) {
  if (!count)
    return SL_RESULT_SUCCESS;
  if (!ids)
    return SL_RESULT_PARAMETER_INVALID;
  const void *const *iid_list = (const void *const *)ids;
  const SLboolean *req_list = (const SLboolean *)required;
  for (SLuint32 i = 0; i < count; i++) {
    const int is_required = req_list ? req_list[i] != 0 : 0;
    if (is_required && !player_iid_supported(iid_list[i]))
      return SL_RESULT_FEATURE_UNSUPPORTED;
  }
  return SL_RESULT_SUCCESS;
}

static SLresult eng_CreateAudioPlayer(void *self, void **player, void *src, void *snk,
                                      SLuint32 count, const void *ids, const void *required) {
  (void)self; (void)snk;
  if (!player)
    return SL_RESULT_PARAMETER_INVALID;
  *player = NULL;
  SLresult vr = validate_required_interfaces(count, ids, required);
  if (vr != SL_RESULT_SUCCESS)
    return vr;
  SLObj *o = obj_alloc(SL_OBJ_PLAYER);
  if (!o)
    return SL_RESULT_MEMORY_FAILURE;

  /* Capture the source PCM format so the sink knows what it is being handed.
   * SLDataSource.pFormat is an SLDataFormat_PCM for a buffer-queue source, and
   * samplesPerSec is milliHz per the spec -- some callers pass plain Hz, so
   * accept both. */
  o->rate = 48000; o->channels = 2; o->bits = 16; o->gain_q12 = 4096;
  if (src) {
    const SLDataFormat_PCM_t *f = (const SLDataFormat_PCM_t *)((const SLDataSource_t *)src)->pFormat;
    if (f && f->formatType == SL_DATAFORMAT_PCM) {
      SLuint32 hz = f->samplesPerSec;
      if (hz >= 1000000u) hz /= 1000u;
      if (hz >= 4000u && hz <= 192000u)                  o->rate = hz;
      if (f->numChannels == 1 || f->numChannels == 2)    o->channels = f->numChannels;
      if (f->bitsPerSample == 8 || f->bitsPerSample == 16) o->bits = f->bitsPerSample;
    }
  }
  debugPrintf("opensl: CreateAudioPlayer obj=%p -- %u Hz %u ch %u bit\n",
              (void *)o, o->rate, o->channels, o->bits);
  *player = o;
  return SL_RESULT_SUCCESS;
}

static SLresult eng_CreateAudioRecorder(void *self, void **recorder, void *src, void *snk,
                                        SLuint32 count, const void *ids, const void *required) {
  (void)self; (void)src; (void)snk; (void)count; (void)ids; (void)required;
  if (recorder) *recorder = NULL;
  return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult eng_CreateOutputMix(void *self, void **mix, SLuint32 count,
                                    const void *ids, const void *required) {
  (void)self; (void)count; (void)ids; (void)required;
  if (!mix)
    return SL_RESULT_PARAMETER_INVALID;
  *mix = NULL;
  SLObj *o = obj_alloc(SL_OBJ_OUTPUT_MIX);
  if (!o)
    return SL_RESULT_MEMORY_FAILURE;
  *mix = o;
  return SL_RESULT_SUCCESS;
}

/* --- SLPlayItf ----------------------------------------------------------- */

static SLresult play_SetPlayState(void *self, SLuint32 state) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || (state != SL_PLAYSTATE_STOPPED &&
      state != SL_PLAYSTATE_PAUSED && state != SL_PLAYSTATE_PLAYING))
    return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) {
    itf->obj->play_state = state;
    if (state == SL_PLAYSTATE_STOPPED) {
      mutexLock(&g_ring_lock);
      itf->obj->w_frames = 0;
      itf->obj->rs_phase = 0.0;
      mutexUnlock(&g_ring_lock);
    }
  }
  mutexUnlock(&g_sl_lock);
  if (!active) return SL_RESULT_PRECONDITIONS_VIOLATED;
  debugPrintf("opensl: SetPlayState(%u) obj=%p\n", state, (void *)itf->obj);
  return SL_RESULT_SUCCESS;
}

static SLresult play_GetPlayState(void *self, SLuint32 *state) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || !state) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) *state = itf->obj->play_state;
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}
static SLresult play_GetZero(void *self, SLuint32 *value) {
  (void)self;
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  *value = 0;
  return SL_RESULT_SUCCESS;
}
static SLresult play_SetValue(void *self, SLuint32 value) {
  (void)self; (void)value; return SL_RESULT_SUCCESS;
}
static SLresult play_NoArgs(void *self) {
  (void)self; return SL_RESULT_SUCCESS;
}
static SLresult play_RegisterCallback(void *self, void *cb, void *ctx) {
  (void)self; (void)cb; (void)ctx; return SL_RESULT_SUCCESS;
}

/* --- SLAndroidSimpleBufferQueueItf -------------------------------------- */

typedef struct { SLuint32 count; SLuint32 index; } BQState;

static SLresult bq_Enqueue(void *self, const void *buf, SLuint32 size) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || !buf || !size)
    return SL_RESULT_PARAMETER_INVALID;
  SLuint32 count = 0, state = 0;
  void *cb = NULL;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) {
    /* The PCM itself is discarded, so retaining only the completion count is
     * sufficient and avoids keeping guest pointers past their lifetime. */
    if (itf->obj->bq_count != UINT32_MAX)
      itf->obj->bq_count++;
    count = itf->obj->bq_count;
    state = itf->obj->play_state;
    cb = (void *)itf->obj->bq_cb;
  }
  mutexUnlock(&g_sl_lock);
  if (!active) return SL_RESULT_PRECONDITIONS_VIOLATED;
  /* Feed the sink outside the shim lock: audio_submit takes g_ring_lock, and
   * the pump takes g_sl_lock then g_ring_lock, so this order must not invert.
   * Skip mixing while paused (still allow STOPPED so pre-play priming works). */
  if (state != SL_PLAYSTATE_PAUSED)
    audio_submit(itf->obj, buf, size);
  static unsigned logs;
  if (__sync_fetch_and_add(&logs, 1) < 8)
    debugPrintf("opensl: Enqueue(%u) obj=%p state=%u cb=%p count=%u\n",
                size, (void *)itf->obj, state, cb, count);
  return SL_RESULT_SUCCESS;
}

static SLresult bq_Clear(void *self) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) {
    itf->obj->bq_count = 0;
    itf->obj->bq_index = 0;
    mutexLock(&g_ring_lock);           /* reset the sink's per-player state too */
    itf->obj->w_frames = 0;
    itf->obj->rs_phase = 0.0;
    mutexUnlock(&g_ring_lock);
  }
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}

static SLresult bq_GetState(void *self, void *state) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || !state) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) {
    BQState *out = (BQState *)state;
    out->count = itf->obj->bq_count;
    out->index = itf->obj->bq_index;
  }
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}

static SLresult bq_RegisterCallback(void *self, void *cb, void *ctx) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) {
    itf->obj->bq_cb = (SLBufferQueueCallback)cb;
    itf->obj->bq_ctx = ctx;
  }
  mutexUnlock(&g_sl_lock);
  if (!active) return SL_RESULT_PRECONDITIONS_VIOLATED;
  debugPrintf("opensl: RegisterCallback cb=%p obj=%p\n", cb, (void *)itf->obj);
  return SL_RESULT_SUCCESS;
}

/* --- SLVolumeItf --------------------------------------------------------- */

static SLresult vol_SetVolumeLevel(void *self, SLmillibel level) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj) return SL_RESULT_PARAMETER_INVALID;
  if (level > 0) level = 0;
  if (level < -9600) level = -9600;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) { itf->obj->volume_level = level; itf->obj->gain_q12 = mb_to_q12(level); }
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}
static SLresult vol_GetVolumeLevel(void *self, SLmillibel *level) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || !level) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) *level = itf->obj->volume_level;
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}
static SLresult vol_GetMaxVolumeLevel(void *self, SLmillibel *level) {
  (void)self;
  if (!level) return SL_RESULT_PARAMETER_INVALID;
  *level = 0;
  return SL_RESULT_SUCCESS;
}
static SLresult vol_SetMute(void *self, SLboolean mute) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) itf->obj->muted = mute != 0;
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}
static SLresult vol_GetMute(void *self, SLboolean *mute) {
  Itf *itf = (Itf *)self;
  if (!itf || !itf->obj || !mute) return SL_RESULT_PARAMETER_INVALID;
  mutexLock(&g_sl_lock);
  const int active = obj_active_locked(itf->obj);
  if (active) *mute = itf->obj->muted;
  mutexUnlock(&g_sl_lock);
  return active ? SL_RESULT_SUCCESS : SL_RESULT_PRECONDITIONS_VIOLATED;
}
static SLresult vol_SetBool(void *self, SLboolean value) {
  (void)self; (void)value; return SL_RESULT_SUCCESS;
}
static SLresult vol_GetBool(void *self, SLboolean *value) {
  (void)self;
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  *value = 0;
  return SL_RESULT_SUCCESS;
}
static SLresult vol_SetPosition(void *self, SLint32 value) {
  (void)self; (void)value; return SL_RESULT_SUCCESS;
}
static SLresult vol_GetPosition(void *self, SLint32 *value) {
  (void)self;
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  *value = 0;
  return SL_RESULT_SUCCESS;
}

/* --- SLAndroidConfigurationItf ------------------------------------------ */

static SLresult cfg_SetConfiguration(void *self, const void *key,
                                     const void *value, SLuint32 size) {
  (void)self; (void)key; (void)value; (void)size; return SL_RESULT_SUCCESS;
}
static SLresult cfg_GetConfiguration(void *self, const void *key,
                                     SLuint32 *size, void *value) {
  (void)self; (void)key; (void)value;
  if (!size) return SL_RESULT_PARAMETER_INVALID;
  *size = 0;
  return SL_RESULT_SUCCESS;
}
static SLresult cfg_AcquireJavaProxy(void *self, SLuint32 type, void *proxy) {
  (void)self; (void)type;
  if (proxy) *(void **)proxy = NULL;
  return SL_RESULT_FEATURE_UNSUPPORTED;
}
static SLresult cfg_ReleaseJavaProxy(void *self, SLuint32 type) {
  (void)self; (void)type; return SL_RESULT_SUCCESS;
}

/* ===== PCM sink: OpenSL buffer queue -> Switch audout =====================
 *
 * CRI hands us one player with ~1 KB PCM buffers and uses the completion
 * callback as its clock, so completions have to track real playback: audout
 * releases a buffer, we refill it from a shared ring, and every guest buffer
 * whose frames have left the ring gets its callback.  Players mix additively
 * at their own write cursor, so a second player cannot overwrite CRI's stream.
 * If audout does not come up we fall back to the original silent timer, which
 * keeps the engine running rather than wedging it.
 * ========================================================================= */

#define AO_BUFFERS   3
#define AO_FRAMES    1024                 /* 21.3 ms at 48 kHz               */
#define AO_BYTES     (AO_FRAMES * 2 * 2)  /* stereo s16 -> exactly 0x1000    */
#define RING_FRAMES  16384                /* ~340 ms of capacity             */
#define RING_TARGET  (2 * AO_FRAMES)      /* ~43 ms: how far CRI may run ahead */

static s16    *g_ring;          /* RING_FRAMES interleaved stereo frames     */
static u64     g_frames_in;     /* absolute frames produced into the ring    */
static u64     g_frames_out;    /* absolute frames handed to audout          */
static u32     g_out_rate = 48000;
static int     g_audio_up;      /* 1 once audout is initialised and playing  */
static AudioOutBuffer g_ao[AO_BUFFERS];

static SLuint32 mb_to_q12(SLmillibel mb) {
  if (mb <= -9600) return 0;
  if (mb >= 0)     return 4096;
  return (u32)(4096.0f * powf(10.0f, (float)mb / 2000.0f));
}

static int audio_start(void) {
  Result rc = audoutInitialize();
  if (R_FAILED(rc)) {
    debugPrintf("opensl: audoutInitialize failed 0x%x -- staying silent\n", rc);
    return 0;
  }
  rc = audoutStartAudioOut();
  if (R_FAILED(rc)) {
    debugPrintf("opensl: audoutStartAudioOut failed 0x%x\n", rc);
    audoutExit();
    return 0;
  }
  g_out_rate = audoutGetSampleRate();
  if (!g_out_rate) g_out_rate = 48000;

  g_ring = (s16 *)calloc(RING_FRAMES * 2, sizeof(s16));
  if (!g_ring) {
    debugPrintf("opensl: ring alloc failed\n");
    audoutStopAudioOut(); audoutExit();
    return 0;
  }
  for (int i = 0; i < AO_BUFFERS; i++) {
    void *mem = memalign(0x1000, AO_BYTES);   /* audout needs page alignment */
    if (!mem) {
      debugPrintf("opensl: audout buffer %d alloc failed\n", i);
      audoutStopAudioOut(); audoutExit();
      return 0;
    }
    memset(mem, 0, AO_BYTES);
    g_ao[i].next = NULL;
    g_ao[i].buffer = mem;
    g_ao[i].buffer_size = AO_BYTES;
    g_ao[i].data_size = AO_BYTES;
    g_ao[i].data_offset = 0;
    audoutAppendAudioOutBuffer(&g_ao[i]);     /* prime the queue with silence */
  }
  debugPrintf("opensl: audout up -- %u Hz %u ch, %d x %d-frame buffers\n",
              g_out_rate, audoutGetChannelCount(), AO_BUFFERS, AO_FRAMES);
  return 1;
}

/* one source frame -> a stereo pair, widening mono and 8-bit on the way */
static inline void src_frame(const u8 *p, u32 ch, u32 bits, u32 idx, s32 *l, s32 *r) {
  if (bits == 8) {
    const u8 *s = p + (size_t)idx * ch;
    const s32 a = ((s32)s[0] - 128) << 8;
    *l = a; *r = (ch > 1) ? (((s32)s[1] - 128) << 8) : a;
  } else {
    const s16 *s = (const s16 *)(p + (size_t)idx * ch * 2);
    const s32 a = s[0];
    *l = a; *r = (ch > 1) ? s[1] : a;
  }
}

/* caller holds g_ring_lock */
static inline void ring_mix_locked(u64 pos, s32 l, s32 r) {
  const u32 i = (u32)(pos % RING_FRAMES);
  if (pos < g_frames_in) { l += g_ring[2*i]; r += g_ring[2*i+1]; }
  if (l >  32767) l =  32767; else if (l < -32768) l = -32768;
  if (r >  32767) r =  32767; else if (r < -32768) r = -32768;
  g_ring[2*i] = (s16)l; g_ring[2*i+1] = (s16)r;
  if (pos >= g_frames_in) g_frames_in = pos + 1;
}

/* caller holds g_ring_lock */
static u32 ring_read_locked(s16 *dst, u32 frames) {
  u32 n = 0;
  while (n < frames && g_frames_out < g_frames_in) {
    const u32 i = (u32)(g_frames_out % RING_FRAMES);
    dst[2*n] = g_ring[2*i]; dst[2*n+1] = g_ring[2*i+1];
    g_frames_out++; n++;
  }
  return n;
}

/* Convert one guest buffer into the ring and queue its completion deadline.
 * Returns the number of output frames actually written. */
static SLuint32 audio_submit(SLObj *o, const void *buf, SLuint32 size) {
  if (!g_audio_up || !buf || !size) return 0;
  const u32 ch   = o->channels ? o->channels : 2;
  const u32 bits = o->bits     ? o->bits     : 16;
  const u32 rate = o->rate     ? o->rate     : g_out_rate;
  const u32 bpf  = ch * (bits / 8);
  if (!bpf) return 0;
  const u32 in_frames = size / bpf;
  if (!in_frames) return 0;
  const s32 gain = (s32)(o->muted ? 0u : o->gain_q12);
  const u8 *p = (const u8 *)buf;
  u32 written = 0;

  mutexLock(&g_ring_lock);
  u64 pos = o->w_frames;
  if (pos < g_frames_out) pos = g_frames_out;   /* never write behind the reader */
  /* Starting level with the read cursor leaves no room for scheduling jitter,
   * so on a cold start (or after an underrun) open one audout buffer of slack.
   * The skipped frames must be zeroed: leaving them holds audio from a lap ago
   * and the reader plays it back as a burst of garbage. */
  if (g_frames_in <= g_frames_out && pos < g_frames_out + AO_FRAMES) {
    const u64 cushion = g_frames_out + AO_FRAMES;
    while (g_frames_in < cushion) {
      const u32 z = (u32)(g_frames_in % RING_FRAMES);
      g_ring[2*z] = 0; g_ring[2*z+1] = 0;
      g_frames_in++;
    }
    pos = cushion;
  }

  if (rate == g_out_rate) {
    for (u32 i = 0; i < in_frames; i++) {
      if (pos - g_frames_out >= RING_FRAMES) break;   /* ring full: drop the tail */
      s32 l, r; src_frame(p, ch, bits, i, &l, &r);
      ring_mix_locked(pos++, (l * gain) >> 12, (r * gain) >> 12);
      written++;
    }
  } else {
    double phase = o->rs_phase;
    const double step = (double)rate / (double)g_out_rate;
    while (phase < (double)in_frames) {
      if (pos - g_frames_out >= RING_FRAMES) break;
      const u32 i0 = (u32)phase;
      const u32 i1 = (i0 + 1 < in_frames) ? i0 + 1 : i0;
      const double f = phase - (double)i0;
      s32 l0, r0, l1, r1;
      src_frame(p, ch, bits, i0, &l0, &r0);
      src_frame(p, ch, bits, i1, &l1, &r1);
      const s32 l = (s32)((double)l0 + (double)(l1 - l0) * f);
      const s32 r = (s32)((double)r0 + (double)(r1 - r0) * f);
      ring_mix_locked(pos++, (l * gain) >> 12, (r * gain) >> 12);
      written++;
      phase += step;
    }
    phase -= (double)in_frames;
    o->rs_phase = phase > 0.0 ? phase : 0.0;    /* carry the fraction forward */
  }
  o->w_frames = pos;

  mutexUnlock(&g_ring_lock);
  return written;
}

/* May this player be handed another completion?
 *
 * Gate on how much audio is already buffered, NOT on "the frames of that exact
 * buffer have played".  CRI keeps exactly one 256-frame buffer in flight and
 * only produces the next one from the completion callback, so tying completion
 * to playback position starved it 4:1 against our 1024-frame audout buffer and
 * every single output buffer underran into silence.  Letting it run ahead until
 * the ring holds RING_TARGET frames keeps the sink fed and self-corrects: the
 * ring drains at exactly the rate audout consumes. */
static int audio_completion_due(SLObj *o) {
  (void)o;
  if (!g_audio_up) return 1;              /* silent fallback: free-running     */
  int due;
  mutexLock(&g_ring_lock);
  due = (g_frames_in <= g_frames_out) || (g_frames_in - g_frames_out) < RING_TARGET;
  mutexUnlock(&g_ring_lock);
  return due;
}

/* Pull one released audout buffer, refill it from the ring, resubmit it. */
static void audio_service(void) {
  AudioOutBuffer *rel = NULL;
  u32 n = 0;
  if (R_FAILED(audoutWaitPlayFinish(&rel, &n, 100000000ULL)) || !rel)
    return;
  s16 *dst = (s16 *)rel->buffer;
  mutexLock(&g_ring_lock);
  const u32 got = ring_read_locked(dst, AO_FRAMES);
  mutexUnlock(&g_ring_lock);
  if (got < AO_FRAMES)                      /* underrun -> pad with silence */
    memset(dst + (size_t)got * 2, 0, (size_t)(AO_FRAMES - got) * 2 * sizeof(s16));
  rel->data_size = AO_BYTES;
  audoutAppendAudioOutBuffer(rel);
}

/* --- completion pump ----------------------------------------------------- */

static Thread g_pump_thread;
static volatile int g_pump_state; /* 0=not started, 1=starting, 2=running, -1=failed */

extern void gc_register_thread(unsigned long pt, u32 h);

static void opensl_pump(void *arg) {
  (void)arg;
  if (!install_bionic_tls()) {
    debugPrintf("opensl: pump could not allocate bionic TLS\n");
    __atomic_store_n(&g_pump_state, -1, __ATOMIC_RELEASE);
    return;
  }
  gc_register_thread((unsigned long)pthread_self(), threadGetCurHandle());
  g_audio_up = audio_start();
  __atomic_store_n(&g_pump_state, 2, __ATOMIC_RELEASE);
  debugPrintf("opensl: completion pump started with bionic TLS\n");

  for (;;) {
    if (g_audio_up)
      audio_service();          /* blocks ~21 ms on the audout buffer release */
    else
      svcSleepThread(8000000ULL);   /* silent fallback: one buffer period      */

    for (int i = 0; i < MAX_OBJS; i++) {
      SLObj *o = &g_objs[i];
      /* Drain every buffer whose audio has actually played, not just one:
       * audout wakes us per ~21 ms buffer while CRI queues ~5 ms buffers. */
      for (;;) {
        SLBufferQueueCallback cb = NULL;
        void *ctx = NULL;
        SLuint32 remaining = 0;

        mutexLock(&g_sl_lock);
        if (g_obj_used[i] && o->kind == SL_OBJ_PLAYER && !o->retiring &&
            o->play_state == SL_PLAYSTATE_PLAYING && o->bq_cb && o->bq_count > 0 &&
            audio_completion_due(o)) {
          o->bq_count--;
          o->bq_index++;
          o->callbacks_in_flight++;
          cb = o->bq_cb;
          ctx = o->bq_ctx;
          remaining = o->bq_count;
        }
        mutexUnlock(&g_sl_lock);

        if (!cb)
          break;

        static unsigned logs;
        if (__sync_fetch_and_add(&logs, 1) < 8)
          debugPrintf("opensl: completed queued buffer cb=%p obj=%p remaining=%u\n",
                      (void *)cb, (void *)o, remaining);

        /* Android permits the callback to enqueue the replacement buffer. */
        cb(&o->bq, ctx);

        mutexLock(&g_sl_lock);
        if (o->callbacks_in_flight > 0)
          o->callbacks_in_flight--;
        if (o->retiring && o->callbacks_in_flight == 0)
          g_obj_used[i] = 0;
        mutexUnlock(&g_sl_lock);
      }
    }
  }
}

static SLresult opensl_start_pump(void) {
  int state = __atomic_load_n(&g_pump_state, __ATOMIC_ACQUIRE);
  if (state == 2) return SL_RESULT_SUCCESS;
  if (state < 0) return SL_RESULT_RESOURCE_ERROR;

  int expected = 0;
  if (__atomic_compare_exchange_n(&g_pump_state, &expected, 1, false,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    Result rc = threadCreate(&g_pump_thread, opensl_pump, NULL, NULL,
                             1024 * 1024, 0x2C, -2);
    const int created = R_SUCCEEDED(rc);
    if (created)
      rc = threadStart(&g_pump_thread);
    if (R_FAILED(rc)) {
      debugPrintf("opensl: completion pump start failed: 0x%x\n", rc);
      if (created)
        threadClose(&g_pump_thread);
      __atomic_store_n(&g_pump_state, -1, __ATOMIC_RELEASE);
      return SL_RESULT_RESOURCE_ERROR;
    }
    /* The pump publishes RUNNING only after installing its bionic TLS. */
    while ((state = __atomic_load_n(&g_pump_state, __ATOMIC_ACQUIRE)) == 1)
      svcSleepThread(100000ULL);
    return state == 2 ? SL_RESULT_SUCCESS : SL_RESULT_RESOURCE_ERROR;
  }

  while ((state = __atomic_load_n(&g_pump_state, __ATOMIC_ACQUIRE)) == 1)
    svcSleepThread(100000ULL);
  return state == 2 ? SL_RESULT_SUCCESS : SL_RESULT_RESOURCE_ERROR;
}

/* slCreateEngine(&engineObj, ...): public OpenSL entry point. */
SLresult slCreateEngine_fake(void **engine, SLuint32 num_options, const void *options,
                             SLuint32 num_interfaces, const void *ids,
                             const void *required) {
  (void)num_options; (void)options; (void)num_interfaces; (void)ids; (void)required;
  if (!engine)
    return SL_RESULT_PARAMETER_INVALID;
  *engine = NULL;

  SLresult start = opensl_start_pump();
  if (start != SL_RESULT_SUCCESS)
    return start;

  SLObj *o = obj_alloc(SL_OBJ_ENGINE);
  if (!o) {
    debugPrintf("opensl: slCreateEngine -> no object slots\n");
    return SL_RESULT_MEMORY_FAILURE;
  }
  *engine = o;
  debugPrintf("opensl: slCreateEngine -> engine %p\n", (void *)o);
  return SL_RESULT_SUCCESS;
}
