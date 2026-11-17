/*
 * avfx_stain_receiver.c -- Q2PRO-X 1.6 shared AVFX world stain receiver.
 *
 * The receiver DECISION for every organic world stain, shared by the accepted
 * snake-blood path and the Player Contact Effects layer.  See the header for
 * the responsibility split; the AVFX puddle pool and the BSP surface-edge
 * probe stay owned by avfx.c and are reached through the provider Interface.
 *
 * Behaviour is the accepted snake receiver, moved here unchanged: the
 * precedence is puddle -> real BSP water -> solid, the water film is anchored
 * at the VISIBLE liquid surface with a 32-ray clip, and lava / slime are
 * rejected inside the water test itself rather than being left to the caller.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_stain_receiver.h"

/* A ray sample must be at least this far below the surface so a wave cannot
 * push it into the air. */
#define STAIN_WATER_PROBE      3.0f
/* A ray sample belongs to the SELECTED volume only when its own visible
 * surface sits within this tolerance of the chosen surface height. */
#define STAIN_WATER_TOL        3.0f

/* Accepted snake radii (TZ 4.2: the snake appearance is a non-regression
 * baseline, so these stay exactly what the accepted path used). */
#define STAIN_PUDDLE_RADIUS_SCALE  105.0f
#define STAIN_WATER_RADIUS_SCALE   105.0f
#define STAIN_SOLID_RADIUS_SCALE    48.0f

bool CL_AVFX_StainReceiver_WaterHere(const vec3_t p)
{
    int c;

    if (!cl.bsp)
        return false;
    c = CM_PointContents(p, cl.bsp->nodes, cl.csr.extended);
    /* Lava, slime and every non-water liquid are excluded HERE, not by the
     * caller: a death or a contact on a slime bank must not paint a film
     * across the slime. */
    if (c & (CONTENTS_LAVA | CONTENTS_SLIME))
        return false;
    return CL_AVFX_StainContentsIsWater(c);
}

bool CL_AVFX_StainReceiver_WaterSurface(const vec3_t pos, float *out_z)
{
    const float step = 2.0f;
    float top, bottom;
    vec3_t ceiling;
    bool prev_water = false;
    float prev_z;

    if (!cl.bsp || !out_z)
        return false;

    top = pos[2] + Q2PX_STAIN_WATER_UP;
    bottom = pos[2] - Q2PX_STAIN_WATER_DOWN;

    /* The search looks for an air->liquid transition on the way DOWN, so it
     * must start in air.  If the top of the window is already inside the
     * volume the real surface is ABOVE the window, and reporting the window
     * edge would anchor the film tens of units below the water the player
     * can see.  Decline instead: the ordinary solid receiver is a worse
     * film, a wrong height is a broken one. */
    VectorSet(ceiling, pos[0], pos[1], top + step);
    if (CL_AVFX_StainReceiver_WaterHere(ceiling))
        return false;

    /* ONE trace against the liquid brushes gives the first liquid plane on
     * the way down exactly.  The former 2 wu point-contents scan of the
     * 160 wu window (about 88 BSP walks per landing) was ~100 us per drop,
     * the bulk of the freeze frames the PO measured (R43).  Lava and slime
     * are excluded HERE, as before: a film never crosses a slime bank. */
    {
        vec3_t from = { pos[0], pos[1], top };
        vec3_t to = { pos[0], pos[1], bottom };
        trace_t tr;

        (void)prev_water;
        (void)prev_z;
        CM_BoxTrace(&tr, from, to, vec3_origin, vec3_origin, cl.bsp->nodes,
                    MASK_WATER, cl.csr.extended);
        if (tr.startsolid || tr.allsolid || tr.fraction >= 1.0f)
            return false;
        if (tr.contents & (CONTENTS_LAVA | CONTENTS_SLIME))
            return false;
        if (!CL_AVFX_StainContentsIsWater(tr.contents))
            return false;
        *out_z = tr.endpos[2];
        return true;
    }
}

/* Does the SELECTED volume still exist at this XY, at the chosen height? */
bool CL_AVFX_StainReceiver_WaterSample(float x, float y, float surface_z)
{
    vec3_t probe = { x, y, surface_z - STAIN_WATER_PROBE };
    vec3_t at = { x, y, surface_z };
    float own_z;

    if (!CL_AVFX_StainReceiver_WaterHere(probe))
        return false;
    /* Reject a DIFFERENT liquid volume that merely happens to be water at this
     * depth: a stacked pool one floor down, or a neighbouring pool at another
     * height, has its own visible surface. */
    if (!CL_AVFX_StainReceiver_WaterSurface(at, &own_z))
        return false;
    return fabsf(own_z - surface_z) <= STAIN_WATER_TOL;
}

/* Clip each of the 32 fan rays to the last valid water sample.  This is what
 * keeps a film off the bank, out of the air over a small island, and inside a
 * thin or concave shoreline instead of covering a rectangle of "near enough". */
void CL_AVFX_StainReceiver_WaterExtents(const vec3_t pos, float surface_z,
                                        const vec3_t axis_u,
                                        const vec3_t axis_v,
                                        float max_radius,
                                        float out[R_AVFX_FAN_N])
{
    const int steps = 16;

    for (int i = 0; i < R_AVFX_FAN_N; i++) {
        vec3_t dir;
        float lo = 0.0f, hi = max_radius;
        bool left = false;

        VectorScale(axis_u, r_avfx_overlay_fan_dirs[i][0], dir);
        VectorMA(dir, r_avfx_overlay_fan_dirs[i][1], axis_v, dir);
        for (int s = 1; s <= steps; s++) {
            float r = max_radius * (float)s / (float)steps;
            if (!CL_AVFX_StainReceiver_WaterSample(pos[0] + dir[0] * r,
                                    pos[1] + dir[1] * r, surface_z)) {
                hi = r;
                lo = max_radius * (float)(s - 1) / (float)steps;
                left = true;
                break;
            }
            lo = r;
        }
        if (left) {
            for (int b = 0; b < 5; b++) {
                float mid = 0.5f * (lo + hi);
                if (CL_AVFX_StainReceiver_WaterSample(pos[0] + dir[0] * mid,
                                       pos[1] + dir[1] * mid, surface_z))
                    lo = mid;
                else
                    hi = mid;
            }
        }
        out[i] = max(lo, 0.5f);
    }
}

static void stain_irregularize(float extents[R_AVFX_FAN_N], uint32_t seed)
{
    for (int i = 0; i < R_AVFX_FAN_N; i++) {
        float irregular = 0.72f + 0.28f * CL_AVFX_StainRand01(
            seed, 0xB100u + (uint32_t)i);
        extents[i] *= irregular;
    }
}

bool CL_AVFX_StainReceiver_Resolve(const vec3_t pos, const vec3_t normal,
                                   float radius, uint32_t seed,
                                   unsigned flags,
                                   q2px_stain_receiver_t *out)
{
    float water_z = 0.0f;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->solid_face = -1;
    out->solid_group = -1;
    out->radius = radius;

    if (!cl.bsp) {
        out->reject = Q2PX_STAIN_REJECT_NO_WORLD;
        return false;
    }

    VectorCopy(pos, out->pos);
    VectorCopy(normal, out->normal);
    if (VectorNormalize(out->normal) < 0.1f)
        VectorSet(out->normal, 0.0f, 0.0f, 1.0f);

    /* A point inside lava or slime never takes a persistent organic stain: the
     * material response owns that case and the packet expires.  Opt-in so the
     * accepted snake pixels stay a non-regression baseline (see the header). */
    if (flags & Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID) {
        int c = CM_PointContents(out->pos, cl.bsp->nodes, cl.csr.extended);
        if (c & CONTENTS_LAVA) {
            out->reject = Q2PX_STAIN_REJECT_LAVA;
            return false;
        }
        if (c & CONTENTS_SLIME) {
            out->reject = Q2PX_STAIN_REJECT_SLIME;
            return false;
        }
    }

    if (!(flags & Q2PX_STAIN_FLAG_RIGID_SOLID)) {
        const void *puddle;

        /* 1. An existing AVFX puddle wins: the stain stays inside its real fan
         *    boundary and mixes with the wet layer already there. */
        puddle = CL_AVFX_StainPuddleAt(out->pos, out->normal);
        if (puddle) {
            CL_AVFX_StainPuddleBasis(puddle, out->normal,
                                     out->axis_u, out->axis_v);
            CL_AVFX_StainPuddleBoundary(
                puddle, out->pos, out->axis_u, out->axis_v,
                radius * (STAIN_PUDDLE_RADIUS_SCALE / 48.0f), out->extents);
            out->kind = Q2PX_STAIN_RECEIVER_PUDDLE;
            (void)V_AvfxResolveSolidFace(out->pos, out->normal,
                                         &out->solid_face, &out->solid_group,
                                         &out->solid_gen);
            VectorMA(out->pos, 1.35f, out->normal, out->pos);
            return true;
        }

        /* 2. Real BSP water.  The film is world-horizontal at the VISIBLE
         *    liquid surface, not at the support underneath it. */
        if (CL_AVFX_StainReceiver_WaterSurface(out->pos, &water_z)) {
            out->pos[2] = water_z;
            VectorSet(out->normal, 0.0f, 0.0f, 1.0f);
            CL_AVFX_StainTangentBasis(out->normal, out->axis_u, out->axis_v);
            CL_AVFX_StainReceiver_WaterExtents(
                out->pos, water_z, out->axis_u, out->axis_v,
                radius * (STAIN_WATER_RADIUS_SCALE / 48.0f), out->extents);
            stain_irregularize(out->extents, seed);
            out->water_conform = true;
            out->kind = Q2PX_STAIN_RECEIVER_WATER;
            /* The water film lifts by a hair only: the conform modifier pins
             * generated vertices to the animated surface. */
            VectorMA(out->pos, 0.35f, out->normal, out->pos);
            return true;
        }
    }

    /* 3. Ordinary solid face. */
    CL_AVFX_StainTangentBasis(out->normal, out->axis_u, out->axis_v);
    CL_AVFX_StainSolidFanExtents(out->pos, out->normal, out->axis_u,
                                 out->axis_v, radius, out->extents);
    stain_irregularize(out->extents, seed);
    out->kind = Q2PX_STAIN_RECEIVER_SOLID;
    (void)V_AvfxResolveSolidFace(out->pos, out->normal,
                                 &out->solid_face, &out->solid_group,
                                 &out->solid_gen);
    VectorMA(out->pos, 1.35f, out->normal, out->pos);
    return true;
}

bool CL_AVFX_StainReceiver_Trace(const vec3_t from, const vec3_t dir,
                                 float max_dist, float radius, uint32_t seed,
                                 unsigned flags,
                                 q2px_stain_receiver_t *out)
{
    vec3_t end, unit;
    trace_t tr;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->solid_face = -1;
    out->solid_group = -1;
    out->radius = radius;

    if (!cl.bsp) {
        out->reject = Q2PX_STAIN_REJECT_NO_WORLD;
        return false;
    }

    VectorCopy(dir, unit);
    if (VectorNormalize(unit) < 0.001f) {
        out->reject = Q2PX_STAIN_REJECT_VOID;
        return false;
    }
    VectorMA(from, max_dist, unit, end);

    /* Collision only.  Client-safe: the collision and BSP queries read
     * `cl.bsp`, and NO refresh per-frame state is touched from the client
     * build path (Hard Rule #31).  World + inline brush models: a stain
     * needs a BSP face, a monster's box has none, and clipping every solid
     * entity cost 100+ us per probe in a fight (R42). */
    CL_TraceWorldBrushes(&tr, from, end, vec3_origin, vec3_origin, MASK_SOLID);

    if (tr.fraction >= 1.0f || !tr.surface) {
        /* Rigid weapon damage never falls back to a liquid receiver.  The
         * projectile/ray already passed through water; without a solid hit
         * there is nowhere for a persistent decal to attach. */
        if (flags & Q2PX_STAIN_FLAG_RIGID_SOLID) {
            out->reject = Q2PX_STAIN_REJECT_VOID;
            return false;
        }
        /* Nothing solid within reach.  Water may still take the droplet. */
        vec3_t at;
        float water_z;
        VectorMA(from, max_dist, unit, at);
        if (CL_AVFX_StainReceiver_WaterSurface(at, &water_z)) {
            vec3_t up = { 0.0f, 0.0f, 1.0f };
            vec3_t surface = { at[0], at[1], water_z };
            return CL_AVFX_StainReceiver_Resolve(surface, up, radius, seed,
                                                 flags, out);
        }
        out->reject = Q2PX_STAIN_REJECT_VOID;
        return false;
    }

    if (CL_AVFX_SurfaceIsSky(tr.surface)) {
        out->reject = Q2PX_STAIN_REJECT_SKY;
        return false;
    }
    if (tr.surface->flags & SURF_WARP) {
        /* A warping surface only accepts a stain when it really is water; a
         * warp without water is an unsupported transparent receiver. */
        vec3_t probe;
        if (flags & Q2PX_STAIN_FLAG_RIGID_SOLID) {
            out->reject = Q2PX_STAIN_REJECT_TRANSPARENT;
            return false;
        }
        VectorMA(tr.endpos, -2.0f, tr.plane.normal, probe);
        if (!CL_AVFX_StainReceiver_WaterHere(probe)) {
            out->reject = Q2PX_STAIN_REJECT_TRANSPARENT;
            return false;
        }
    }

    return CL_AVFX_StainReceiver_Resolve(tr.endpos, tr.plane.normal,
                                         radius, seed, flags, out);
}

int CL_AVFX_StainReceiver_DripPath(const q2px_stain_receiver_t *rec,
                                   float max_length, uint32_t seed,
                                   vec3_t out_points[Q2PX_STAIN_DRIP_MAX_POINTS])
{
    vec3_t down_tangent, cursor;
    float step;
    int count = 0;

    if (!rec || !out_points || rec->kind != Q2PX_STAIN_RECEIVER_SOLID)
        return 0;
    /* Only a wall drips: a floor or a ceiling has no in-surface downhill. */
    if (fabsf(rec->normal[2]) > 0.5f)
        return 0;
    if (max_length <= 1.0f)
        return 0;

    /* The in-surface direction of gravity: world down projected onto the
     * receiver plane, so the path stays ON the wall instead of leaving it. */
    VectorSet(down_tangent, 0.0f, 0.0f, -1.0f);
    VectorMA(down_tangent, rec->normal[2], rec->normal, down_tangent);
    if (VectorNormalize(down_tangent) < 0.1f)
        return 0;

    step = max_length / (float)Q2PX_STAIN_DRIP_MAX_POINTS;
    VectorCopy(rec->pos, cursor);

    for (int i = 0; i < Q2PX_STAIN_DRIP_MAX_POINTS; i++) {
        vec3_t next, probe_start, probe_end;
        trace_t tr;
        float wobble;

        /* A drip wanders slightly across the surface instead of drawing a
         * ruler-straight line. */
        wobble = (CL_AVFX_StainRand01(seed, 0xD819u + (uint32_t)i) - 0.5f)
               * step * 0.35f;
        VectorMA(cursor, step, down_tangent, next);
        VectorMA(next, wobble, rec->axis_u, next);

        /* The next point must still be ON connected surface topology: probe
         * from just off the wall back into it. */
        VectorMA(next, 2.0f, rec->normal, probe_start);
        VectorMA(next, -2.0f, rec->normal, probe_end);
        CL_TraceWorldBrushes(&tr, probe_start, probe_end, vec3_origin, vec3_origin,
                 MASK_SOLID);
        if (tr.fraction >= 1.0f)
            break;                          /* a real edge — the drip stops   */
        if (DotProduct(tr.plane.normal, rec->normal) < 0.85f)
            break;                          /* a receiver change — stop       */
        if (CL_AVFX_SurfaceIsSky(tr.surface))
            break;

        VectorMA(tr.endpos, 1.0f, rec->normal, out_points[count]);
        VectorCopy(tr.endpos, cursor);
        count++;
    }
    return count;
}
