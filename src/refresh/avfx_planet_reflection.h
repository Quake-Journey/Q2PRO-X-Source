/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

/*
 * Q2PRO-X 1.5 — AVFX Planet Reflection module (TZ 2026-07-09).
 *
 * Local module that renders TRUE Earth/Moon reflections into puddle/water
 * receivers using, for EACH receiver surface pixel:
 *   1) a reflected view-ray angular-disk hit against the planet direction, AND
 *   2) an OPEN BSP line-of-sight from that world surface point toward the planet.
 * A planet pixel is drawn only when BOTH hold.  If a wall/ceiling blocks the
 * line of sight, that pixel is not drawn (fixes the through-wall leak).
 *
 * This is NOT the rejected screen-space sky-mirror / stencil / world-plane
 * decal / material-ray path.  See:
 *   memory/reference_avfx_celestial_reflection_is_screenspace_skymirror_not_planar.md
 *   doc/archive/specifications/tz_2026-07-09_q2prox_1_5_avfx_earth_moon_real_reflections.md
 * Enforced by tools/check_avfx_planet_reflection_architecture.py.
 *
 * The module owns its receiver inventory, receiver grouping/hysteresis, BSP
 * visibility-mask generation, planet body parameters, shader uniforms/textures
 * and diagnostics.  Callers see only the small interface below.
 *
 * Live (2026-07-10, PO-accepted core): BuildMasks collects the nearest sky-seeing
 * puddle receivers with per-puddle BSP line-of-sight visibility and sets
 * AVFX_PLANET_REFL_PATH_BSP_MASK; the composite (main.c) draws the reflected
 * Earth/Moon per puddle.  path stays AVFX_PLANET_REFL_PATH_DISABLED only when the
 * feature is off, no body is present, or no receiver qualifies.
 */
#ifndef Q2PROX_AVFX_PLANET_REFLECTION_H
#define Q2PROX_AVFX_PLANET_REFLECTION_H

#include <stddef.h>   /* size_t */

/* Diagnostic path state, reported as planet_refl: path=... in cl_avfx_info. */
typedef enum {
    AVFX_PLANET_REFL_PATH_DISABLED = 0, /* feature off / no work / no draw */
    AVFX_PLANET_REFL_PATH_BSP_MASK,     /* CPU BSP-grid visibility mask (P1) */
    AVFX_PLANET_REFL_PATH_SHADOW_MASK,  /* GPU directional shadow mask (P2/P3) */
    AVFX_PLANET_REFL_PATH_UNSUPPORTED,  /* no compatible receiver group */
    AVFX_PLANET_REFL_PATH_ERROR         /* internal error; never fake-draw */
} avfx_planet_refl_path_t;

/* Receiver source kind — selects the correct strength/distortion feeder + master
 * (puddle vs BSP water) and lets the composite own puddle-vs-water budgets. */
typedef enum {
    AVFX_PLANET_RECV_PUDDLE = 0,
    AVFX_PLANET_RECV_WATER  = 1,
    AVFX_PLANET_RECV_KINDS  = 2
} avfx_planet_recv_kind_t;

/* Side of the per-receiver spatial BSP visibility mask, in cells.  The mask is a
 * DIM×DIM grid of BSP line-of-sight samples over the receiver footprint (packed
 * R=Earth G=Moon B=Sun A=Black Hole), NOT one scalar per receiver: a wall covering
 * half a large receiver hides only that half.  The shader samples it per fragment.
 *
 * TZ 2026-07-15 widened RGB -> RGBA rather than adding a second receiver scan or a
 * per-puddle scalar gate for the Black Hole: those are exactly the shortcuts the
 * accepted reflection architecture was rebuilt to remove (Bugs/86-89).  The alpha
 * channel deepens THIS service and inherits its stable receiver identity, staged
 * trace budget, atomic swap and fail-closed pending state for free.
 *
 * Mirror Surfaces are deliberately absent from this atlas: their complete planar
 * capture owns real reflected BSP depth and a SKY stencil for every celestial body.
 * A late receiver-local disk would bypass that reflected depth. */
#define AVFX_PLANET_MASK_DIM   8

/* One receiver the composite paints: a world-space quad (origin ± ru*axis_u ±
 * rv*axis_v) carrying its own surface normal (for the reflected ray).  The
 * per-fragment BSP visibility comes from the spatial mask (below), keyed to this
 * receiver's slot in the composite mask atlas; `*_vis` are only summary averages
 * for the diagnostic line. */
typedef struct {
    float origin[3];
    float normal[3];    /* receiver surface normal (reflected-ray mirror) */
    float axis_u[3];
    float axis_v[3];
    float ru, rv;       /* half-extents (wu) */
    int   kind;         /* avfx_planet_recv_kind_t — puddle or BSP water */
    int   src_index;    /* CURRENT-FRAME source index: puddle overlay / water face.
                         * The composite fetches exact clip geometry (fan_extents /
                         * face polygon) with it; not a stable identity (the mask
                         * cache is keyed by the module-internal geo_key instead). */
    float earth_vis;    /* 0..1 mask AVERAGE (diagnostic only) */
    float moon_vis;
    float sun_vis;
    float bh_vis;       /* Black Hole */
} avfx_planet_recv_t;

/* Everything the composite (hosted in main.c beside the GL helpers) needs from
 * the module.  The module owns the receiver inventory, the persistent per-receiver
 * spatial BSP visibility masks and their cache; the composite only reads this,
 * uploads the mask atlas and draws each receiver. */
typedef struct {
    int          have_earth;    /* body present this frame */
    int          have_moon;
    int          have_sun;
    int          have_bh;       /* Black Hole present WITH a finished field */
    const avfx_planet_recv_t *receivers;
    int          num_receivers;
    /* Spatial BSP visibility mask atlas for the receivers above, in receiver order:
     * `mask_dim`×`mask_dim` RGBA8 cells per receiver, `num_receivers` tiles stacked
     * (tile i owns texel rows [i*dim, (i+1)*dim)).  R/G/B/A = Earth/Moon/Sun/Black
     * Hole open fraction.  `mask_generation` bumps whenever the atlas content
     * changes so the composite re-uploads only then. */
    const unsigned char *mask;      /* dim*dim*num_receivers*4 bytes, or NULL */
    int          mask_dim;          /* AVFX_PLANET_MASK_DIM */
    unsigned     mask_generation;   /* increments on content change */
    float        puddle_strength;   /* CL_AVFX_GetModelReflect strength (puddle receivers) */
    float        puddle_distort, puddle_distort_speed;
    float        water_strength;    /* CL_AVFX_GetWaterModelReflect strength (water receivers) */
    float        water_distort, water_distort_speed;
} avfx_planet_composite_t;

/* Small external interface (TZ section 6).  Callers must NOT know how receivers
 * are gathered, how the group is selected, how the visibility mask is built, or
 * how traces are cached — all of that stays inside the module. */
void R_AvfxPlanetReflections_BeginFrame(void);      /* per-frame reset + path decision */
void R_AvfxPlanetReflections_BuildMasks(void);      /* CPU BSP visibility mask for the group */
void R_AvfxPlanetReflections_BindForComposite(void);/* guard hook: no draw while disabled */
void R_AvfxPlanetReflections_Info(char *out, size_t out_size); /* cl_avfx_info summary line */

/* Fills *out and returns true when the composite should draw this frame
 * (path == bsp_mask, a valid mask and at least one receiver + body).  The
 * pointers in *out stay valid until the next BuildMasks. */
bool R_AvfxPlanetReflections_GetComposite(avfx_planet_composite_t *out);

#endif /* Q2PROX_AVFX_PLANET_REFLECTION_H */
