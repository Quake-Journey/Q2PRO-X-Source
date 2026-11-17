/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 7 (Surface Matter Lift) client module.

When the Black Hole is huge and nearly overhead, it tears loose matter from valid
open world surfaces and carries it away: dust/soil grains, small clumps and rare
tumbling rocks (this first slice; grass and snow follow, puddles are deferred by
the PO). Each lifted grain is a STATIC spawn record; the GPU expands and animates
it analytically from the record + one per-frame time uniform — there is no
per-grain particle_t/entity_t and no per-frame CPU vertex rebuild (the accepted
static-instance/GPU-animation performance boundary).

The module owns all new cvars and their smoothed effective state, the cheap
size/overhead/open-sky gate, bounded map-wide area-weighted source sampling over
the accepted immutable Surface Inventory, the stable source ids, the
WORLD_LIFT->FAR journey
and one immutable per-frame snapshot. Renderer/mirror/puddle/water only READ the
snapshot; they never read a raw cvar, sample a source or advance the simulation.
*/
#ifndef AVFX_BLACK_HOLE_SURFACE_LIFT_H
#define AVFX_BLACK_HOLE_SURFACE_LIFT_H

#include "shared/shared.h"

/* Material lane of one lifted grain (packed into the instance seed like the
 * consumption pass packs its lane). */
typedef enum {
    AVFX_SL_MAT_DUST  = 0,   /* many separate grains / loose puffs */
    AVFX_SL_MAT_CLUMP = 1,   /* small connected chunks that break up */
    AVFX_SL_MAT_ROCK  = 2,   /* rare tumbling fragments, varied size */
    AVFX_SL_MAT_COUNT
} avfx_sl_material_t;

/* One immutable per-grain instance consumed by the refresh pass.  Layout MUST
 * stay in sync with the vertex-attribute decls in the refresh module.  The sink
 * and observer anchor are frozen in world space at spawn, so later camera motion
 * cannot steer a live grain.  source_st is the genuine BSP-face texture coordinate in source-image
 * texels; appearance.w carries the validated world BSP face index used only to
 * batch the immutable instances by their real source texture. */
typedef struct {
    float origin[3];       /* world lift point on the source surface */
    float up[3];           /* lift direction (surface normal blended to world up) */
    float motion[4];       /* start_seconds, inv_duration, curl_angle, curl_scale */
    float appearance[4];   /* base_radius_wu, base_alpha, material, bsp_face_index */
    float seed;            /* stable [0,1) per-grain seed */
    float sink[3];         /* frozen distant world point on the Black-Hole axis */
    float source_st[2];    /* real source-face texture coordinate, in texels */
    float anchor[3];       /* frozen spawn observer for projective angular travel */
} avfx_sl_instance_t;

/* Read-only per-frame snapshot published once per client frame by the owner. */
typedef struct {
    int   present;                 /* 1 = there is lifted matter to draw this frame */
    unsigned generation;           /* bumps when the instance set changes */
    int   frame_id;                /* owner frame id; identical for every receiver */
    const avfx_sl_instance_t *instances;
    int   count;
    float bh_dir[3];               /* world unit sky direction to the Black Hole */
    float far_dist;                /* world distance the grains recede along bh_dir */
    float now_seconds;             /* wall-clock animation time */
    float turbulence;              /* resolved 0..3 curl multiplier */
} avfx_sl_snapshot_t;

/* Latest aggregated large-fragment detachment.  The simulation owner only
 * publishes data; the AVFX audio owner consumes the serial and applies its own
 * gates/cooldown/voice policy. */
typedef struct {
    unsigned serial;
    float    origin[3];
    float    magnitude;             /* normalized 0..1 break mass */
    int      material;              /* CLUMP or ROCK */
} avfx_sl_break_event_t;

/* Lifecycle, called from avfx.c. */
void CL_AVFX_SurfaceLift_Register(void);        /* cvars, after the consumption register */
void CL_AVFX_SurfaceLift_AddFrame(void);        /* owner tick, once per client frame */
void CL_AVFX_SurfaceLift_Reset(const char *reason);
void CL_AVFX_SurfaceLift_Shutdown(void);
void CL_AVFX_SurfaceLift_Info(char *out, size_t out_size);

/* Cheap gate — true only when a huge, nearly-overhead Black Hole and every parent
 * are on.  False means zero source scan / trace / spawn / upload after the gate. */
bool CL_AVFX_SurfaceLift_Wanted(void);

/* Read the immutable per-frame snapshot.  Returns false (and leaves *out
 * untouched) when there is nothing to draw.  The renderer and every reflection
 * receiver read the SAME snapshot; none of them advances the owner. */
bool CL_AVFX_GetSurfaceLift(avfx_sl_snapshot_t *out);

/* Copy the newest large-break event without consuming it. False means that no
 * event has been published since reset; `serial` lets the audio owner consume
 * each aggregate at most once. */
bool CL_AVFX_SurfaceLift_GetBreakEvent(avfx_sl_break_event_t *out);

#endif /* AVFX_BLACK_HOLE_SURFACE_LIFT_H */
