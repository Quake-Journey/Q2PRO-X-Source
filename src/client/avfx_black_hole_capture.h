/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 4 (flying-meteor + comet capture) client Module.

Captures ORDINARY flying sky meteors (s_avfx_meteors) and comets (s_avfx_comets)
into the accepted Black Hole.  When an eligible visible object enters the attraction
zone it latches once, bends/spirals toward the moving Black Hole, accelerates,
shrinks/fades near the dark core, dissolves and retires exactly once.

This module owns the seven capture cvars, the finite spherical trajectory math, the
latch/hysteresis, the damped moving-target tracking, the dissolve and the one-shot
retire.  The existing meteor/comet pools remain the event owners: each pool slot
carries a small POD capture state (avfx_bhcapture_state_t) that travels with the
event through pool compaction.  Capture is resolved AT MOST ONCE per live event per
client simulation frame at the owner tick; the resolved sky direction/tangent/scale/
alpha are cached in the slot, and the main-view + mirror + puddle + BSP-water record
builders all consume that same cached sample (reflections never re-simulate).

Falling/impact meteors (s_avfx_meteor_impacts) are a SEPARATE world-space pool with
its own owner.  Since Phase 6 they may be captured too, but only while an event is
still pre-terminal; this module still never reads or writes that pool itself - the
impact owner drives it and keeps the terminal boundary.  No audio, no object other than the
existing meteor/comet, no surface lift, no cloud ingestion.
*/
#ifndef AVFX_BLACK_HOLE_CAPTURE_H
#define AVFX_BLACK_HOLE_CAPTURE_H

#include "shared/shared.h"

/* PO-accepted long-distance descent parameterization (2026-07-20).  Surface
 * matter reuses the same public duration authority instead of growing another
 * short, visually incompatible lifetime formula. */
#define AVFX_BHCAP_DURATION_BASE_SECONDS       24.0f
#define AVFX_BHCAP_DURATION_PER_RADIAN         36.0f
#define AVFX_BHCAP_DURATION_MIN_SECONDS        12.0f
#define AVFX_BHCAP_DURATION_MAX_SECONDS       120.0f

/* Per-event capture phase. */
typedef enum {
    AVFX_BHCAP_FREE = 0,     /* not captured — the object follows its baseline route */
    AVFX_BHCAP_ATTRACTED,    /* latched, bending/spiralling toward the Black Hole */
    AVFX_BHCAP_DISSOLVING,   /* near the dark core, shrinking/fading out */
    AVFX_BHCAP_CONSUMED,     /* retired once; the owner drops the event */
} avfx_bhcapture_phase_t;

/* Small POD capture state stored INSIDE each meteor/comet pool slot.  It is copied
 * by value during pool compaction, so it travels with its owning event and never
 * leaks into another slot.  All directions are unit sky-dome vectors. */
typedef struct {
    int   phase;            /* avfx_bhcapture_phase_t; 0 = FREE = zero-work no-op */
    int   start_ms;         /* latch time (cls.realtime) */
    int   last_ms;          /* last owner-simulation sample; wall-clock smoothing */
    float duration_ms;      /* bounded astronomical descent, 12000..120000 ms */
    float base_dir[3];      /* head direction at latch (phase-continuous start) */
    float base_tan[3];      /* head tangent at latch (no heading snap) */
    float lead_dir[3];      /* base_dir advanced along base_tan (curve leaves tangent to it) */
    float target_dir[3];    /* damped Black-Hole target (follows a moving hole) */
    float spiral_sign;      /* +1/-1 chirality from the event seed */
    /* Cached resolved sample for THIS frame — read by every view/reflection builder. */
    float cur_dir[3];       /* current head direction */
    float cur_tan[3];       /* current head tangent */
    float cur_scale;        /* 0..1 near-core shrink */
    float cur_alpha;        /* 0..1 near-core fade */
    float cur_depth;        /* 0..1 physical recession behind foreground sky layers */
    float cur_atmosphere;   /* 0..1 cloud transmittance; never owns retirement */
} avfx_bhcapture_state_t;

/* Resolve() result. */
enum {
    AVFX_BHCAP_R_FREE = 0,      /* leave the baseline route byte-identical */
    AVFX_BHCAP_R_CAPTURED = 1,  /* draw the cached cur_* sample */
    AVFX_BHCAP_R_RETIRE = 2,    /* drop the event now, no burnup/impact/callback */
};

/* Register the seven capture cvars (all masters default 0).  Call once from
 * CL_AVFX_Init, after the consumption module's Register. */
void CL_AVFX_BlackHoleCaptureRegister(void);

/* Cheap gates.  Wanted() = global AVFX + Package 1 Black Hole + Package 2 + capture
 * parent.  Meteors/CometsWanted() additionally require the matching child.  A false
 * result means zero capture work and a byte-identical baseline. */
bool CL_AVFX_BlackHoleCaptureWanted(void);
bool CL_AVFX_BlackHoleCaptureMeteorsWanted(void);
bool CL_AVFX_BlackHoleCaptureCometsWanted(void);
bool CL_AVFX_BlackHoleCaptureSpaceshipsWanted(void);
bool CL_AVFX_BlackHoleCaptureImpactMeteorsWanted(void);

/* Sample the resolved Black Hole sink ONCE per client frame and reset per-frame
 * diagnostic counters.  Idempotent per frame (keyed on now_ms); safe to call from
 * both the meteor and comet tick. */
void CL_AVFX_BlackHoleCaptureBeginFrame(int now_ms);

/* Pure shared duration authority. `separation` is the apparent angular journey
 * in radians and `speed` is clamped to the accepted 0.25..4 control range. */
float CL_AVFX_BlackHoleCaptureDurationSeconds(float separation, float speed);

/* Resolve one live event's capture for this frame.  `base_dir`/`base_tan` are the
 * event's baseline head direction + tangent, `seed` its stable per-event seed,
 * `gate_on` the caller's already-resolved child gate (Meteors/CometsWanted).
 * Returns FREE/CAPTURED/RETIRE; on CAPTURED, st->cur_* are valid.  Resolves the
 * capture at most once per call (the caller visits each live event once per frame);
 * reflections must NOT call this — they read the cached st->cur_* only. */
int CL_AVFX_BlackHoleCaptureResolve(avfx_bhcapture_state_t *st,
                                    const float base_dir[3], const float base_tan[3],
                                    uint32_t seed, int now_ms, bool gate_on);

/* Count one reflection-receiver consumption of a captured sample (diagnostics only:
 * proves one owner simulation feeds N receivers).  Zero cost when the debug gate is
 * off. */
void CL_AVFX_BlackHoleCaptureCountReceiver(void);

/* Cumulative capture latches since the last reset.  Read-only signal for the
 * audio layer: it watches the DELTA and fires at most one bounded capture event
 * per aggregation window, so a burst of simultaneous latches can never become a
 * burst of sounds or exhaust the channel pool. */
unsigned CL_AVFX_BlackHoleCaptureLatchCount(void);

/* Read the sink direction already sampled for THIS frame (no new simulation).
 * False when no Black Hole is resolved, in which case `out` is untouched.
 * Owners use it to bend debris/tails toward the hole; it is the same cached
 * value the trajectory solver used, so nothing can desync from it. */
bool CL_AVFX_BlackHoleCaptureSinkDir(float out[3]);

/* Idempotent module reset: zero the shared sink/tuning cache and diagnostics.  The
 * event-owner layer retires captured pool slots before calling this on fresh-map,
 * renderer restart, AVFX runtime reset and client-timeline reset.  snd_restart alone
 * is intentionally unrelated. */
void CL_AVFX_BlackHoleCaptureReset(void);

/* One-line diagnostic (per-phase live counts, latches/retires, owner simulations vs
 * receiver consumptions, finite failures).  Zero cost when the debug gate is off. */
void CL_AVFX_BlackHoleCaptureInfo(char *out, size_t out_size);

/* True when cl_avfx_blackhole_capture_debug is on (verbose diagnostics + the hidden
 * deterministic fixture).  Never archived, no menu row, default 0. */
bool CL_AVFX_BlackHoleCaptureDebug(void);

/* Developer-fixture seam for source-owner tests that must be deterministic and
 * map-free.  It installs one normalized synthetic sink in the shared solver;
 * callers must finish with CL_AVFX_BlackHoleCaptureReset().  No production path
 * calls this function. */
bool CL_AVFX_BlackHoleCaptureFixtureSetSink(const float direction[3],
                                            float core_radians);

#endif /* AVFX_BLACK_HOLE_CAPTURE_H */
