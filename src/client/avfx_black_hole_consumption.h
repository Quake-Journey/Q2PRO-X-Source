/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 1 (Moon dust) client Module.

Immutable per-frame consumption descriptor: resolved Black Hole state (the sink),
resolved Moon state and interaction factor (the source), and a fixed-capacity
Moon-dust stream list.  Values, counts and generation IDs only — never `cvar_t *`,
so no refresh consumer can reread a raw cvar.  Built ONCE per client frame; the
refresh bridge draw and any reflection copy only sample the finished descriptor.

This is the general consumption seam.  Moon dust, Earth matter (atmosphere, water
and soil/rock lanes) and Sun plasma (filament, hot-knot and coronal-wisp lanes)
are implemented; every finished stream can be sampled by the accepted
mirror/puddle/water receivers with source-specific visibility.
Moon rocks, audio, objects and surface lift remain future work.
*/
#ifndef AVFX_BLACK_HOLE_CONSUMPTION_H
#define AVFX_BLACK_HOLE_CONSUMPTION_H

#include "shared/shared.h"

/* Ultra caps the stream count (TZ §11).  The descriptor is fixed-capacity so it
 * never allocates and a receiver can never multiply it. */
#define AVFX_BH_DUST_MAX_STREAMS  40

/* One Moon-dust trajectory.  The client fixes the deterministic source anchor
 * either on the Moon limb or on its observer-facing three-dimensional
 * hemisphere, plus a great-circle control direction toward the sink; the
 * refresh module distributes independent grains along it.  All directions are
 * unit sky-space vectors. */
typedef struct {
    float src[3];     /* projected source anchor on/around the Moon (unit dir) */
    float ctrl[3];    /* great-circle/curl control direction (unit dir) */
    float seed;       /* deterministic per-stream seed in [0,1) */
    float bias;       /* [0,1] limb bias toward the Black-Hole-facing side */
    float source_depth; /* 0=limb stream; >0 observer-facing sphere depth */
} avfx_bh_dust_stream_t;

/* Earth material lanes (Phase 2).  Material identity drives grain shape, size,
 * opacity, breakup and travel response in the refresh module — never colour
 * alone.  Deterministically assigned from map identity + Earth state + index.
 *
 * CANONICAL MATERIAL DOMAIN (one identity across descriptor, CPU multiplier
 * tables, packed v_seed and GLSL): 0 = Moon dust (reserved), 1..3 = the Earth
 * lanes below.  The enum value IS the packed lane, so no re-mapping/clamp shift
 * exists between the descriptor and the shader. */
typedef enum {
    AVFX_BH_EARTH_MAT_ATMOSPHERE = 1,  /* broad soft translucent blue-white cloud */
    AVFX_BH_EARTH_MAT_WATER      = 2,  /* narrow blue/cyan droplet + mist cluster */
    AVFX_BH_EARTH_MAT_ROCK       = 3,  /* sparse brown/ochre/gray mineral speck/chunk */
} avfx_bh_earth_material_t;
#define AVFX_BH_EARTH_MAT_FIRST  AVFX_BH_EARTH_MAT_ATMOSPHERE  /* first Earth lane = 1 */
#define AVFX_BH_EARTH_MAT_LANES  3                             /* number of Earth lanes */

/* Sun plasma lanes (Phase 3).  Continue the same canonical packed domain after the
 * Earth lanes (values 4..6 ARE the packed lane, no shift).  Plasma is not recolored
 * dust: the lanes differ in shape, size, opacity/emission, breakup/curl and speed. */
typedef enum {
    AVFX_BH_SUN_MAT_FILAMENT = 4,  /* elongated tapered magnetic tongue, hot white-yellow core */
    AVFX_BH_SUN_MAT_KNOT     = 5,  /* compact very bright short-lived hot bead/droplet */
    AVFX_BH_SUN_MAT_WISP     = 6,  /* soft translucent yellow/orange coronal gas cluster */
} avfx_bh_sun_material_t;
#define AVFX_BH_SUN_MAT_FIRST  AVFX_BH_SUN_MAT_FILAMENT  /* first Sun lane = 4 */
#define AVFX_BH_SUN_MAT_LANES  3                          /* number of Sun lanes */

/* One Earth trajectory carrying a material lane.  Same spherical source/control
 * authority as the Moon stream, plus the material kind. */
typedef struct {
    float src[3];       /* projected source anchor on/around Earth (unit dir) */
    float ctrl[3];      /* great-circle/curl control direction (unit dir) */
    float seed;         /* deterministic per-stream seed in [0,1) */
    float bias;         /* [0,1] limb bias toward the Black-Hole-facing side */
    float source_depth; /* 0=limb stream; >0 observer-facing sphere depth */
    int   material;     /* avfx_bh_earth_material_t */
} avfx_bh_earth_stream_t;

/* One Sun trajectory carrying a plasma material lane.  Same spherical source/control
 * authority as the Moon/Earth streams, plus the material kind. */
typedef struct {
    float src[3];       /* projected source anchor on/around the Sun (unit dir) */
    float ctrl[3];      /* great-circle/curl control direction (unit dir) */
    float seed;         /* deterministic per-stream seed in [0,1) */
    float bias;         /* [0,1] limb bias toward the Black-Hole-facing side */
    float source_depth; /* 0=limb stream; >0 observer-facing sphere depth */
    int   material;     /* avfx_bh_sun_material_t */
} avfx_bh_sun_stream_t;

/* Immutable per-frame consumption descriptor. */
typedef struct {
    int      present;            /* 1 = Phase 1 has work to draw this frame */
    unsigned generation;         /* bumps when resolved inputs change */

    /* Sink: resolved Black Hole (shared Package 1 authority, never re-derived). */
    float    bh_dir[3];          /* unit direction */
    float    bh_core_angle;      /* event-horizon shadow half-angle, radians */

    /* Source: resolved Moon. */
    float    moon_dir[3];        /* unit direction */
    float    moon_radius;        /* angular radius, radians */

    /* Interaction (TZ §5), kept for strength and diagnostics. */
    float    separation;         /* radians */
    float    gap;                /* radians */
    float    reach;              /* radians */
    float    near_factor;        /* 1 - smoothstep(0, reach, gap) */
    float    factor;             /* saturated final strength [0,1] */

    /* Resolved appearance scalars (already clamped). */
    float    stream_density;     /* 0.10..2 */
    float    stream_width;       /* 0.25..3 */
    float    stream_speed;       /* 0.10..4 */
    float    stream_turbulence;  /* 0..3 */
    int      quality;            /* 0..3 */
    float    anim_phase;         /* deterministic travel phase, seconds */

    int      stream_count;       /* Moon streams; <= quality budget <= AVFX_BH_DUST_MAX_STREAMS */
    avfx_bh_dust_stream_t streams[AVFX_BH_DUST_MAX_STREAMS];

    /* Earth source (Phase 2) — independent of the Moon.  All Earth fields are zero
     * when Earth is off/absent, so the accepted Moon fields above stay
     * byte-identical (the Moon-off regression contract).  `present` above is the
     * combined gate (Moon work OR Earth work). */
    int      earth_present;      /* 1 = Earth has work to draw this frame */
    float    earth_dir[3];       /* unit direction */
    float    earth_radius;       /* angular radius, radians */
    float    earth_separation;   /* radians */
    float    earth_gap;          /* radians */
    float    earth_reach;        /* radians */
    float    earth_near_factor;  /* 1 - smoothstep(0, reach, gap) */
    float    earth_factor;       /* saturated final strength [0,1] */
    int      earth_stream_count; /* <= quality budget <= AVFX_BH_DUST_MAX_STREAMS */
    avfx_bh_earth_stream_t earth_streams[AVFX_BH_DUST_MAX_STREAMS];

    /* Sun source (Phase 3) — independent of Moon/Earth.  All Sun fields are zero
     * when the Sun is off/absent, so the accepted Moon+Earth fields above stay
     * byte-identical.  Sun contributes to the combined `present` gate. */
    int      sun_present;        /* 1 = Sun has work to draw this frame */
    float    sun_dir[3];         /* unit direction */
    float    sun_radius;         /* angular radius, radians (0.00022 Sun-disk constant) */
    float    sun_separation;     /* radians */
    float    sun_gap;            /* radians */
    float    sun_reach;          /* radians */
    float    sun_near_factor;    /* 1 - smoothstep(0, reach, gap) */
    float    sun_factor;         /* saturated final strength [0,1] */
    int      sun_stream_count;   /* <= quality budget <= AVFX_BH_DUST_MAX_STREAMS */
    avfx_bh_sun_stream_t sun_streams[AVFX_BH_DUST_MAX_STREAMS];
} avfx_bh_consumption_desc_t;

/* Cheap gate: true when Phase 1 may do ANY work this frame.  Consults the AVFX
 * master, the Package 2 master, the celestial parent and the Moon-dust master,
 * so a false result means zero simulation/draw/prewarm keepalive. */
bool CL_AVFX_BlackHoleConsumptionWanted(void);

/* Additional receiver switches for the finished ingestion-particle stream.
 * Each bit is already ANDed with the corresponding existing model-reflection
 * parent + Celestial bodies category.  Refresh code consumes this resolved mask
 * and never reads the raw cvars. */
int CL_AVFX_BlackHoleConsumptionReflectionMask(void);

/* Resolve the immutable descriptor for this frame.  Returns false with *out
 * zeroed (present = 0) whenever a required master is off, the Black Hole or Moon
 * is absent/non-finite, or the interaction factor is zero.  Idempotent per client
 * frame and side-effect free: never writes cvars, never advances Package 1. */
bool CL_AVFX_GetBlackHoleConsumption(avfx_bh_consumption_desc_t *out);

/* Register the 18 consumption cvars (14 Moon-dust + 2 Earth + 2 Sun).  Called once
 * from CL_AVFX_Init.  The scoped reset commands live in avfx.c. */
void CL_AVFX_BlackHoleConsumptionRegister(void);

/* Fill a one-line diagnostic (configured/effective gates, zero-work reason, Moon/
 * core angles, separation/gap/factor, stream count/quality).  Non-archived and
 * zero-cost when nobody reads it. */
void CL_AVFX_BlackHoleConsumptionInfo(char *out, size_t out_size);

#endif /* AVFX_BLACK_HOLE_CONSUMPTION_H */
