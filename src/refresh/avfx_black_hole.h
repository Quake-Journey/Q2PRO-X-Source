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
 * Q2PRO-X 1.5 — AVFX Black Hole (TZ 2026-07-15).
 *
 * ONE bounded direction-space field, shared by every consumer.
 *
 * WHY NOT the rossning92/Blackhole reference model: it raymarches 300 fixed
 * steps per SCREEN pixel and samples a galaxy cubemap through the bent ray.  At
 * 4532x1234 that is ~1.68e9 outer iterations per frame BEFORE its nested
 * accretion-noise loop, and it would have to be repeated for the main view and
 * for every puddle / water face / mirror plane.  Instead we evaluate the
 * expensive work ONCE per visible frame over a bounded angular patch around the
 * black-hole direction (512x512 x <=40 steps ~= 1.05e7 at the default quality),
 * and every consumer samples that finished field.  Cost is therefore independent
 * of screen resolution and of how many wet/mirror receivers are on screen.
 *
 * DIRECTION SPACE, NOT SCREEN SPACE: the field's frame is built from the sky
 * direction and a tangent basis derived from that direction alone.  Camera
 * translation, rotation, FOV and zoom contribute nothing to it, so
 * "turning cannot move the black hole relative to the sky" and "one field build
 * per frame regardless of receiver count" are structural properties, not
 * behaviours that have to be tested in.  This is the same lesson the accepted
 * Earth/Moon reflections were rebuilt around (Bugs/86-89: every camera-relative
 * approximation produced jumping, camera-glued or through-wall results).
 *
 * DEPTH ROLE — `BACKGROUND_LENS_BODY`, the INVERSE of Moon/Earth (TZ 0.1):
 *
 *     stars / Milky Way / deep background
 *         -> AVFX Black Hole            (lenses and shadows ONLY the above)
 *         -> Sun / Earth / Moon / future ordinary bodies
 *         -> comets / meteors / sky ships
 *         -> clouds
 *         -> BSP world
 *
 * Consequently the black hole must NEVER be folded into the aggregate opaque
 * body cover that masks direct Sun, Sun bloom, volfog inscatter or the accepted
 * screen-space god rays: those sources are in FRONT of it.  Adding it there
 * would reproduce the accepted god-rays/occlusion regression in mirror image.
 * Enforced by tools/check_avfx_black_hole_contract.py.
 *
 * THE DEEP-BACKGROUND AUTHORITY IS THE PRODUCTION SKY ITSELF.  The field's
 * staging attachment is filled by drawing the REAL six-face sky (real
 * `GLS_AVFX_SKY` program => base sky texture, Milky Way, constellations,
 * planets) and the REAL dedicated stars pass through a virtual camera aimed at
 * the black hole, with the foreground body/cloud UBO lanes scoped to zero.  No
 * consumer-private galaxy or star renderer exists anywhere in this feature, and
 * the resolved patch cannot disagree with the sky it replaces.
 */
#ifndef Q2PROX_AVFX_BLACK_HOLE_H
#define Q2PROX_AVFX_BLACK_HOLE_H

#include <stddef.h>
#include <stdbool.h>

/* Diagnostic path state, reported as `blackhole: path=...` in cl_avfx_info. */
typedef enum {
    AVFX_BH_PATH_DISABLED = 0,  /* master off / not present: zero GPU work */
    AVFX_BH_PATH_FIELD,         /* live bounded direction-space field */
    AVFX_BH_PATH_CACHED,        /* field reused: nothing changed since the last build */
    AVFX_BH_PATH_UNSUPPORTED,   /* real capability check failed; reason in Info() */
    AVFX_BH_PATH_ERROR          /* internal error; never fake-draw */
} avfx_bh_path_t;

/* Everything a consumer needs to project its own world/sky ray into the finished
 * field.  This is deliberately tiny: consumers must not know the field size, the
 * quality ladder, the march, the staging or the resource lifetime.
 *
 * The projection is a gnomonic map about `dir`, exact and seam-free in both
 * directions — there is no six-face adapter and therefore no face seam:
 *
 *     w  = dot(R, dir);                      // reject when w <= cos_guard
 *     q  = vec2(dot(R,bu), dot(R,bv)) / w;
 *     theta = atan(length(q_perp), w);
 *     uv    = normalize(q_perp) * theta / theta_p * 0.5 + 0.5;
 */
typedef struct {
    float dir[3];        /* unit sky direction (world/sky space) */
    float bu[3];         /* stable tangent basis, derived from dir ALONE */
    float bv[3];
    float theta_p;       /* patch half-angle in RADIANS.
                          * The patch is azimuthal EQUIDISTANT: uv is linear in the
                          * angle from the axis, not in its tangent. That keeps the
                          * texel density uniform and lets the half-angle approach
                          * 90 deg — a gnomonic patch loses both (at 83 deg it gave
                          * the shadow a 15-texel radius, and the object was cropped
                          * at a fixed cone the size cvar could not push past). */
    float cos_guard;     /* cheap early-out for rays outside the patch cone */
    /* x = cloud occlusion, y = emissive peak, z = bloom strength,
     * w = god-rays strength.  `brightness` is NOT here: it is consumed once when
     * the field's emission is generated, so a consumer cannot double-scale it. */
    float post[4];
    float cloud_occlusion;
    float theta_s;       /* core (event-horizon shadow) half-angle in RADIANS.
                          * ADDITIVE, read-only: the single canonical core-angle
                          * authority for Package 2 consumers (Moon dust), so they
                          * never re-derive event-horizon math from raw cvars.
                          * theta_s = angular_size * 0.0030 * shadow_radius. */
} avfx_bh_patch_t;

/* Idempotent per-drawframe field generation.  MUST be called from a safe
 * top-level stage BEFORE the first main-sky / wet-reflection / mirror-capture
 * consumer.  Calling it twice in one drawframe is a no-op; a mirror capture may
 * only SAMPLE a completed field and may never generate one (TZ 4.6). */
void R_AvfxBlackHole_EnsureField(void);

/* True when a completed field exists this frame and consumers should sample it. */
bool R_AvfxBlackHole_Active(void);

/* Fills *out and returns true when the black hole is present with a finished
 * field.  Valid until the next EnsureField. */
bool R_AvfxBlackHole_GetPatch(avfx_bh_patch_t *out);

/* Bind the finished field textures for a consumer's own program.
 *   Resolved: linear-HDR deep background sampled through the bent direction,
 *             times event-horizon transmittance, plus disk/ring/stream/jet
 *             emission; alpha = analytic patch coverage.  Contains NO
 *             Sun/Earth/Moon, sky objects or clouds — those are composed in
 *             FRONT of it by each consumer, preserving the far-to-near order.
 *   Emission: the emissive term alone, so bloom / optional god rays take the
 *             black hole's own light and never bloom the background stars. */
void R_AvfxBlackHole_BindResolved(void);
void R_AvfxBlackHole_BindEmission(void);
/* Field metadata: xy = lens offset in patch units, z = background
 * transmittance, w = event-horizon shadow cover.  The main sky uses THIS. */
void R_AvfxBlackHole_BindField(void);

/* cl_avfx_info / avfx_blackhole_info summary. */
void R_AvfxBlackHole_Info(char *out, size_t out_size);

/* `avfx_blackhole_info` — the state line above plus the per-stage GPU timing
 * distribution (median / p95 / max) that the binding budget is stated in. */
void R_AvfxBlackHole_ReportTimings(void);

/* Lifecycle.  `WorldChanged` re-arms the staging/field so a map change cannot
 * leave a stale background; `Shutdown` frees while the context is still valid. */
void R_AvfxBlackHole_WorldChanged(void);
void R_AvfxBlackHole_Shutdown(void);

/* Hard Rule #17 prewarm hook: every quality variant must link during the
 * loading-UI prewarm window so nothing lazy-compiles as a gameplay stall. */
bool R_AvfxBlackHole_Prewarm(void);

#endif /* Q2PROX_AVFX_BLACK_HOLE_H */
