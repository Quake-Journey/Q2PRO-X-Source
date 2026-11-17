/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_perf_telemetry.h — the ONE typed seam between the renderer's existing
 * measurement owners and the Performance & Budget HUD (TZ 2026-07-30).
 *
 * Deep-module contract: producers publish typed NUMBERS with identity
 * (generation, frame serial, sample count, state).  They never format UI text,
 * never read HUD layout cvars and never learn that a HUD exists.  The HUD
 * coordinator subscribes, aggregates and localizes on its own side.
 *
 * Three hard rules encoded here, all of them paid for once already:
 *
 *   1. COLLECTION is a union, REPORTING is not.  A subscribed GPU slot is
 *      collected when EITHER the manual `gl_gpu_timers` diagnostic or the HUD
 *      asks for it, but the manual console/file reports stay gated on
 *      `gl_gpu_timers` alone and keep their own storage.  Enabling the HUD can
 *      never make `cl_avfx_info` claim the manual diagnostic is on, and can
 *      never change a `cl_avfx_perf_snapshot` number.
 *
 *   2. UNAVAILABLE IS A STATE, NOT A ZERO.  `last_ns == 0` cannot distinguish
 *      "no result ever landed" from "a real 0 ns pass", so every sample carries
 *      an explicit state plus a sample count and the frame serial it landed on.
 *      A row with no valid sample must render as warming / unsupported /
 *      not-collected, never as `0.000 ms`.
 *
 *   3. IDENTITY IS EXPLICIT.  Every sample carries the renderer `generation`.
 *      `vid_restart`, a WGL<->EGL switch and a total refresh restart all bump
 *      it, and every reader compares it, so an EGL number can never be drawn as
 *      a WGL one.  No consumer may infer identity from slot position or sign.
 *
 * Zero-cost contract: with no request published, every entry point below is one
 * predictable branch on a cached bool.  No clock is read, no query is issued or
 * harvested for the HUD, and no counter moves.
 */

#pragma once

#include "shared/shared.h"

/* ------------------------------------------------------------------ */
/* Subscription — published by the HUD coordinator once per client frame */
/* ------------------------------------------------------------------ */

/* `gpu_slot_mask` carries one bit per `glGpuTimerSlot_t`, so the renderer never
 * issues a query for a slot nobody selected.  `gpu_issue` separates the burst
 * window (issue + harvest) from the drain window (harvest only): a
 * GL_TIME_ELAPSED result lands `Q2PX_PerfTelemetry_GpuRingDepth()` frames after
 * it was issued, so a burst that only issued would publish nothing.
 *
 * `cpu_producers` asks the refresh-side CPU interval owners to time themselves
 * into HUD storage.  `burst_id` identifies the open sample burst; a sample
 * stamped with any other burst is rejected rather than folded in. */
/* OWNERSHIP and WORK are separate fields on purpose.
 *
 * `gpu_slot_mask` / `cpu_owned` say which storage belongs to the subscriber, so
 * a value stays readable until the subscriber deselects it — a result harvested
 * during a burst must survive long enough to be published, which it did not
 * when validity was keyed on "is a burst open right now".
 *
 * `gpu_issue` / `cpu_sample` / `lighting_sample` say whether work happens THIS
 * frame, which is what keeps the sample burst bounded.  Off means no clock
 * read, no query issue and no capture — for every frame outside the burst. */
typedef struct {
    uint32_t gpu_slot_mask;   /* owned slots; a slot leaving the mask drops its value */
    bool     gpu_issue;       /* issue queries this frame (burst frames only) */
    bool     cpu_owned;       /* producer + lighting storage belongs to the subscriber */
    bool     cpu_sample;      /* time refresh CPU producers this frame */
    bool     lighting_sample; /* capture dynamic-lighting occupancy this frame */
    uint32_t burst_id;        /* identity of the open burst; 0 = none */
} q2px_perf_request_t;

/* Publish / withdraw the request.  Cheap enough to call every frame; the
 * renderer stores it verbatim and treats an all-zero request as "off". */
void Q2PX_PerfTelemetry_SetRequest(const q2px_perf_request_t *req);
void Q2PX_PerfTelemetry_ClearRequest(void);

/* ------------------------------------------------------------------ */
/* Renderer identity                                                   */
/* ------------------------------------------------------------------ */

/* Bumped on every renderer init and shutdown, so it changes across
 * `vid_restart`, a backend switch and a total refresh restart.  Never 0 once
 * the renderer has come up. */
uint32_t Q2PX_PerfTelemetry_Generation(void);

/* `glr.drawframe` — the rendered-frame serial.  Used as the sample stamp and to
 * decide whether a value belongs to the current frame or an older one. */
uint32_t Q2PX_PerfTelemetry_FrameSerial(void);

/* GPU_TIMER_RING — how many frames after issue a result can first be ready. */
int Q2PX_PerfTelemetry_GpuRingDepth(void);

/* ------------------------------------------------------------------ */
/* GPU timer slots                                                     */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_PERF_GPU_UNSUPPORTED,    /* backend has no timer-query capability */
    Q2PX_PERF_GPU_NOT_COLLECTED,  /* not subscribed (or subscribed under an older generation) */
    Q2PX_PERF_GPU_WARMING,        /* subscribed, no result has landed yet */
    Q2PX_PERF_GPU_READY,          /* last_ns is a real measurement */
} q2px_perf_gpu_state_t;

typedef struct {
    q2px_perf_gpu_state_t state;
    uint32_t generation;    /* generation the sample was taken under */
    uint32_t ready_frame;   /* frame serial the last result landed on */
    uint32_t samples;       /* results harvested since the last take */
    uint64_t last_ns;       /* last-ready GPU nanoseconds */
    uint64_t sum_ns;        /* sum over `samples`, for an honest average */
    /* Draw batches submitted INSIDE the timed scope of the last-ready result.
     * A pass can be subscribed, supported and measured and still have done
     * nothing (no receiver in view).  Reporting that as `0.00 ms` reads as "it
     * runs and is free"; the truth is "it did not run".  Consumers present
     * `draws == 0` with an unmeasurably small time as idle, not as a zero. */
    uint32_t draws;
} q2px_perf_gpu_sample_t;

int         Q2PX_PerfTelemetry_GpuSlotCount(void);
const char *Q2PX_PerfTelemetry_GpuSlotName(int slot);

/* Read a slot without consuming it.  False for an out-of-range slot. */
bool Q2PX_PerfTelemetry_GetGpu(int slot, q2px_perf_gpu_sample_t *out);

/* Read AND consume: `sum_ns`/`samples` are zeroed so the next publication
 * cannot average the same results twice, while `last_ns` and its state survive
 * as the last known measurement.  This is the one-time-ownership boundary. */
bool Q2PX_PerfTelemetry_TakeGpu(int slot, q2px_perf_gpu_sample_t *out);

/* ------------------------------------------------------------------ */
/* Refresh-side CPU producers                                          */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_PERF_PROD_MATERIAL,    /* AVFX snow/surface material pass */
    Q2PX_PERF_PROD_PARTICLES,   /* particle expand + chunk submission */
    Q2PX_PERF_PROD_BEAMS,       /* beam entities */
    Q2PX_PERF_PROD_OVERLAYS,    /* AVFX flat surface overlays */
    Q2PX_PERF_PROD_GRASS,       /* AVFX surface grass instanced draw */
    Q2PX_PERF_PROD_COUNT
} q2px_perf_producer_t;

typedef struct {
    bool     valid;
    uint64_t us;      /* CPU microseconds inside the producer's owned interval */
    int      count;   /* items processed (faces / particles / beams / overlays) */
    int      draws;   /* real draw submissions or passes */
    uint32_t frame;   /* frame serial of this sample */
} q2px_perf_producer_sample_t;

bool        Q2PX_PerfTelemetry_GetProducer(int producer, q2px_perf_producer_sample_t *out);
const char *Q2PX_PerfTelemetry_ProducerName(int producer);

/* ------------------------------------------------------------------ */
/* Dynamic lighting occupancy                                          */
/* ------------------------------------------------------------------ */

/* Captured by the material shader setup, which is the one place that knows what
 * was actually uploaded.  Capacities are the real array bounds from gl.h, not
 * guesses.  Radius / softness / alpha / dark boost are SETTINGS and are tagged
 * as such by the presenter — they are never presented as occupancy. */
typedef struct {
    bool  valid;
    uint32_t frame;
    uint32_t generation;

    int   gl_dynamic_mode;             /* 0 off, 1 on, other = switchable-only */
    bool  vertexlight;                 /* forces the effective dlight count to 0 */

    int   dlights_effective;           /* what the renderer consumed this frame */
    int   dlights_capacity;            /* MAX_DLIGHTS */

    int   shader_locals;               /* moving/gameplay lights in the material UBO */
    int   shader_locals_capacity;      /* 16 */
    int   lightning_locals;
    int   lightning_locals_capacity;   /* 8 */
    int   emissive_map;
    int   emissive_map_capacity;       /* 128 */
    int   emissive_spawn;
    int   emissive_spawn_capacity;     /* 32 */
    int   shadow_casters;
    int   shadow_casters_capacity;     /* 16 */

    bool  flashlight_active;
    bool  flashlight_shadow_active;

    float radius, softness, alpha, dark_boost;   /* settings, not budgets */

    /* The one part of dynamic lighting with a CPU interval of its own: marking
     * which surfaces each dlight touches, timed unconditionally by the world
     * walk.  The shading itself runs inside the world/material fragment
     * shaders and stays honestly labelled as shared. */
    uint64_t marklights_us;
} q2px_perf_lighting_t;

bool Q2PX_PerfTelemetry_GetLighting(q2px_perf_lighting_t *out);

/* ------------------------------------------------------------------ */
/* Structural zero-work counters (assertable, not decorative)          */
/* ------------------------------------------------------------------ */

/* These exist so a guard can prove the off-state contract instead of trusting
 * it: with no request published every field below must stay exactly 0 across
 * any number of frames.  They are incremented only inside paths that already
 * required a live request, so they cost nothing when nobody is looking. */
typedef struct {
    uint64_t gpu_queries_issued;    /* queries issued because the HUD asked */
    uint64_t gpu_results_taken;     /* results harvested into HUD storage */
    uint64_t cpu_producer_samples;  /* producer intervals timed for the HUD */
    uint64_t lighting_captures;     /* lighting snapshots captured for the HUD */
    uint64_t requests_applied;      /* SetRequest calls that changed the request */
} q2px_perf_work_counters_t;

void Q2PX_PerfTelemetry_GetWorkCounters(q2px_perf_work_counters_t *out);
void Q2PX_PerfTelemetry_ResetWorkCounters(void);
