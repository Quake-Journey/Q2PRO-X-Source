/*
Q2PRO-X 1.6 Final HF1 - 32-bit audio helper protocol.

Shared by the x64 client (src/client/sound/qal_bridge.c) and the x86 helper
(src/windows/openal32_helper.c).  Everything crosses the process boundary
through one shared-memory block:

  * a single-producer/single-consumer command ring (client main thread ->
    helper), fixed-width little-endian records with sequence numbers;
  * a state mirror the helper publishes under a sequence lock after every
    batch and at least every al_bridge_update_ms;
  * one latest-value slot for the music stream gain, written by any client
    thread (the map-load fade worker runs while the main thread is stalled);
  * request/acknowledge counters for open, close and device enumeration.

No pointer and no function address ever crosses.  Object names are the
client's own (index | generation << 20); the helper maps them to driver
names.  The layout is identical for x86 and x64 (checked at handshake).

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

#include <stdint.h>

#define QALB_MAGIC              0x424C4151u     /* "QALB" */
#define QALB_PROTO_VERSION      1
#define QALB_HELPER_NAME        "q2pro-x-openal32.exe"

/* Internal resource ceilings (not user settings). */
#define QALB_RING_BYTES         (8u << 20)
#define QALB_MAX_SOURCES        1024
#define QALB_MAX_BUFFERS        65536
#define QALB_MAX_FX             256             /* filters, effects, slots each */
#define QALB_MAX_DEVLIST        8192
#define QALB_MAX_ERRORS         64
#define QALB_MAX_RESAMPLERS     16
#define QALB_CHUNK_BYTES        (256u << 10)    /* largest PCM piece per record */

#define QALB_NAME_INDEX(n)      ((n) & 0xFFFFFu)
#define QALB_NAME_GEN(n)        ((n) >> 20)
#define QALB_MAKE_NAME(i, g)    ((uint32_t)(i) | ((uint32_t)(g) << 20))

/* Helper lifecycle, written by the helper. */
enum {
    QALB_HS_NONE = 0,
    QALB_HS_HELLO,          /* mapped, version checked, library loaded */
    QALB_HS_OPENING,        /* inside alcOpenDevice / context creation */
    QALB_HS_READY,          /* device + context current, caps published */
    QALB_HS_IDLE,           /* no device (closed or open failed) */
    QALB_HS_FATAL,          /* library missing / incompatible; will exit */
};

/* Object types. */
enum {
    QALB_OBJ_SOURCE = 1,
    QALB_OBJ_BUFFER,
    QALB_OBJ_FILTER,
    QALB_OBJ_EFFECT,
    QALB_OBJ_SLOT,
};

/* Command ops. */
enum {
    QALB_OP_PAD = 0,        /* ring wrap filler */
    QALB_OP_GEN,            /* a: type, b: count, names[] */
    QALB_OP_DELETE,         /* a: type, b: count, names[] */
    QALB_OP_SOURCEF,        /* name, param, f[0] */
    QALB_OP_SOURCE3F,       /* name, param, f[0..2] */
    QALB_OP_SOURCEI,        /* name, param, i[0] (object names translated) */
    QALB_OP_SOURCE3I,       /* name, param, i[0..2] */
    QALB_OP_LISTENERF,      /* param, f[0] */
    QALB_OP_LISTENER3F,     /* param, f[0..2] */
    QALB_OP_LISTENERFV,     /* param, f[0..5] */
    QALB_OP_PLAY,           /* name */
    QALB_OP_STOP,           /* name */
    QALB_OP_PAUSE,          /* name */
    QALB_OP_QUEUE,          /* name (source), i[0]: buffer, i[1]: frames */
    QALB_OP_UNQUEUE,        /* name (source), i[0]: count */
    QALB_OP_BUFFER_DATA,    /* name, i[0]: format, i[1]: freq, i[2]: total, i[3]: offset, bytes[] */
    QALB_OP_BUFFERIV,       /* name, param, i[0..1] */
    QALB_OP_DISTANCE_MODEL, /* i[0] */
    QALB_OP_ENABLE,         /* i[0] */
    QALB_OP_DISABLE,        /* i[0] */
    QALB_OP_FILTERI,        /* name, param, i[0] */
    QALB_OP_FILTERF,        /* name, param, f[0] */
    QALB_OP_EFFECTI,        /* name, param, i[0] */
    QALB_OP_EFFECTF,        /* name, param, f[0] */
    QALB_OP_EFFECTFV,       /* name, param, f[0..2] */
    QALB_OP_SLOTI,          /* name, param, i[0] (effect name translated) */
    QALB_OP_SLOTF,          /* name, param, f[0] */
    QALB_OP_COPY_OFFSET,    /* name (from), i[0]: to */
    QALB_OP_GET_ERROR,      /* exact mode: reply with the first error since the last one */
    QALB_OP_CLOSE_DEVICE,   /* destroy context, close device, drop every object */
    QALB_OP_COUNT
};

#pragma pack(push, 8)

typedef struct {
    uint32_t    size;       /* whole record, multiple of 8 */
    uint16_t    op;
    uint16_t    gen;        /* client generation the record belongs to */
    int64_t     seq;
    int64_t     qpc;        /* QueryPerformanceCounter at enqueue */
} qalb_rec_t;

typedef struct {
    qalb_rec_t  h;
    uint32_t    name;
    int32_t     param;
    int32_t     i[4];
    float       f[6];
} qalb_cmd_t;               /* every fixed-size op; variable ops append bytes */

typedef struct {
    int32_t     state;              /* AL_INITIAL/PLAYING/PAUSED/STOPPED */
    uint32_t    name;               /* client name this slot describes */
    uint64_t    processed_cum;      /* helper-unqueued + processed still queued */
    uint64_t    played_frames_cum;  /* helper-unqueued frames + driver offset */
} qalb_srcmirror_t;

typedef struct {
    int64_t     seq;
    int32_t     op;
    int32_t     error;
    uint32_t    name;
    int32_t     param;
} qalb_errrec_t;

typedef struct {
    char        vendor[128];
    char        renderer[128];
    char        version[64];
    char        extensions[2048];
    char        alc_extensions[1024];
    char        device[256];
    char        requested_device[256];
    char        module_path[260];
    char        module_version[32];
    char        drivers[512];
    uint32_t    module_machine;
    int32_t     freq;
    int32_t     max_sends;
    int32_t     hrtf_status;
    int32_t     output_mode;
    int32_t     num_resamplers;
    int32_t     default_resampler;
    int32_t     enum_filter_lowpass;
    uint8_t     ext_hrtf, ext_output_mode, ext_efx, efx_ok;
    uint8_t     efx_eaxreverb, efx_lowpass, al_float32, al_loop_points;
    uint8_t     al_source_spatialize, al_direct_channels, al_direct_channels_remix, al_source_resampler;
    uint8_t     al_ext_offset, al_linear_distance, device_fallback, attrs_rejected;
    char        resampler_names[QALB_MAX_RESAMPLERS][48];
    /* silent functional probes on the opened device (0 = accepted) */
    int32_t     probe_linear_distance_err;
    int32_t     probe_offset_err;
    int32_t     probe_max_gain_err;
} qalb_caps_t;

/* Helper -> client transport statistics. */
#define QALB_LAT_BUCKETS 12
typedef struct {
    int64_t     commands;           /* records applied */
    int64_t     batches;
    int64_t     publishes;
    int64_t     driver_errors;
    int64_t     lat_count;
    int64_t     lat_sum_us;
    int64_t     lat_max_us;
    int64_t     lat_hist[QALB_LAT_BUCKETS];    /* <0.25,0.5,1,2,3,5,7.5,10,15,20,50,inf ms */
    int64_t     wakeups;
    int64_t     gain_applied;
    int64_t     gain_max_gap_us;    /* longest gap between two applied stream gains */
    int64_t     errors_returned;    /* driver errors handed back to the game by an exact
                                       alGetError (e.g. the source-count probe at start) */
} qalb_stats_t;

typedef struct {
    /* --- fixed header (handshake) --- */
    uint32_t    magic;
    uint32_t    version;
    uint32_t    total_size;
    uint32_t    ring_size;
    uint32_t    caps_size;
    uint32_t    client_pid;
    uint32_t    layout[8];      /* client offsets; the helper compares its own */

    /* --- helper state --- */
    volatile int32_t    helper_state;
    volatile int32_t    helper_pid;
    volatile int32_t    heartbeat;
    uint32_t            helper_machine;
    char                fatal_reason[256];

    /* --- open / close / enumerate requests (client bumps, helper acks) --- */
    volatile int32_t    open_request;
    volatile int32_t    open_done;
    volatile int32_t    enum_request;
    volatile int32_t    enum_done;
    volatile int32_t    update_ms;      /* live: idle wake / publish period */
    int32_t             open_gen;       /* name generation of the requested open */
    char                open_device[256];
    char                library[520];   /* empty = system OpenAL32.dll */
    int32_t             open_attrs[12]; /* zero-terminated ALC attribute list */
    int32_t             open_ok;
    char                open_error[256];
    qalb_caps_t         caps;
    char                devlist[QALB_MAX_DEVLIST];      /* double-NUL list */
    char                default_device[256];

    /* --- command ring --- */
    volatile int64_t    ring_write;     /* bytes produced (client) */
    volatile int64_t    ring_read;      /* bytes consumed (helper) */
    volatile int64_t    applied_seq;    /* last record applied (helper) */

    /* --- exact-mode reply --- */
    volatile int64_t    reply_seq;
    volatile int32_t    reply_value;

    /* --- music stream gain side channel: (source name << 32) | float bits,
       one atomic 64-bit store by whichever client thread sets the gain --- */
    volatile int64_t    gain_slot;
    volatile int32_t    gain_gen;
    int32_t             gain_pad;

    /* --- state mirror (sequence lock) --- */
    volatile int32_t    mirror_lock;    /* odd while the helper writes */
    int64_t             mirror_seq;     /* applied_seq at publication */
    int64_t             mirror_qpc;
    qalb_srcmirror_t    src[QALB_MAX_SOURCES];

    /* --- diagnostics --- */
    qalb_stats_t        stats;
    volatile int32_t    error_count;
    qalb_errrec_t       errors[QALB_MAX_ERRORS];

    /* --- ring storage follows (ring_size bytes, 8-aligned) --- */
} qalb_shared_t;

#pragma pack(pop)

#include <stddef.h>
#include <stdio.h>

static inline void qalb_layout(uint32_t out[8])
{
    out[0] = (uint32_t)sizeof(qalb_shared_t);
    out[1] = (uint32_t)offsetof(qalb_shared_t, ring_write);
    out[2] = (uint32_t)offsetof(qalb_shared_t, src);
    out[3] = (uint32_t)offsetof(qalb_shared_t, stats);
    out[4] = (uint32_t)offsetof(qalb_shared_t, caps);
    out[5] = (uint32_t)sizeof(qalb_caps_t);
    out[6] = (uint32_t)sizeof(qalb_cmd_t);
    out[7] = (uint32_t)offsetof(qalb_shared_t, errors);
}

_Static_assert(offsetof(qalb_shared_t, ring_write) % 8 == 0, "ring index alignment");
_Static_assert(offsetof(qalb_shared_t, applied_seq) % 8 == 0, "seq alignment");
_Static_assert(offsetof(qalb_shared_t, reply_seq) % 8 == 0, "reply alignment");
_Static_assert(offsetof(qalb_shared_t, mirror_seq) % 8 == 0, "mirror alignment");
_Static_assert(offsetof(qalb_shared_t, gain_slot) % 8 == 0, "gain slot alignment");
_Static_assert(sizeof(qalb_cmd_t) % 8 == 0, "record alignment");

#define QALB_SHARED_BYTES   ((uint32_t)((sizeof(qalb_shared_t) + 63) & ~63u) + QALB_RING_BYTES)
#define QALB_RING_PTR(sh)   ((uint8_t *)(sh) + ((sizeof(qalb_shared_t) + 63) & ~63u))

/* One line both sides print for the build gate (helper `--self-report`,
 * tools/openal_hf1/proto_report.c for the x64 client): equal lines = the
 * x86 helper and the x64 client agree on protocol and shared layout. */
static inline int qalb_identity(char *out, size_t size)
{
    uint32_t l[8];
    qalb_layout(l);
    return snprintf(out, size, "q2pro-x-openal32 protocol %u magic 0x%08x shared %u ring %u layout %u %u %u %u %u %u %u %u",
                    (unsigned)QALB_PROTO_VERSION, (unsigned)QALB_MAGIC, (unsigned)QALB_SHARED_BYTES,
                    (unsigned)QALB_RING_BYTES, l[0], l[1], l[2], l[3], l[4], l[5], l[6], l[7]);
}

static inline int32_t qalb_load32(const volatile int32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void qalb_store32(volatile int32_t *p, int32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline int64_t qalb_load64(const volatile int64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void qalb_store64(volatile int64_t *p, int64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
