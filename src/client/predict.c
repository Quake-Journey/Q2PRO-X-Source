/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#include "client.h"
#include "laghax.h"
#include "predict_player.h"

static inline bool g32_bridge_debug_active(void)
{
    static cvar_t *g32active;
    static cvar_t *g32dbg;

    if (!g32active)
        g32active = Cvar_FindVar("sys_game32_bridge_active");
    if (!g32dbg)
        g32dbg = Cvar_FindVar("sys_game32_bridge_debug");

    return g32active && g32active->integer && g32dbg && g32dbg->integer;
}

/*
===================
CL_CheckPredictionError
===================
*/
void CL_CheckPredictionError(void)
{
    int         frame;
    int         delta[3];
    unsigned    cmd;
    int         len;

    if (cls.demo.playback) {
        return;
    }

    if (sv_paused->integer) {
        VectorClear(cl.prediction_error);
        LH_Reset();
        return;
    }

    if (!cl_predict->integer || (cl.frame.ps.pmove.pm_flags & PMF_NO_PREDICTION))
        return;

    // calculate the last usercmd_t we sent that the server has processed
    frame = cls.netchan.incoming_acknowledged & CMD_MASK;
    cmd = cl.history[frame].cmdNumber;

    // compare what the server returned with what we had predicted it to be
    VectorSubtract(cl.frame.ps.pmove.origin, cl.predicted_origins[cmd & CMD_MASK], delta);

    // save the prediction error for interpolation
    len = abs(delta[0]) + abs(delta[1]) + abs(delta[2]);
    if (len <= 1) {
        /* negligible error — zero target but preserve laghax history */
        VectorClear(cl.prediction_error);
        LH_OnCleanFrame();
        return;
    }
    if (len > 640) {
        /* > 80 world units: teleport or hard discontinuity — full reset */
        VectorClear(cl.prediction_error);
        LH_HardReset();
        return;
    }

    SHOWMISS("prediction miss on %i: %i (%d %d %d)\n",
             cl.frame.number, len, delta[0], delta[1], delta[2]);
    if (g32_bridge_debug_active()) {
        Com_Printf("[g32 predmiss] fr=%d cmd=%u len=%d delta=(%d %d %d) "
                   "server=(%.1f %.1f %.1f) predicted=(%.1f %.1f %.1f)\n",
                   cl.frame.number, cmd, len,
                   delta[0], delta[1], delta[2],
                   SHORT2COORD(cl.frame.ps.pmove.origin[0]),
                   SHORT2COORD(cl.frame.ps.pmove.origin[1]),
                   SHORT2COORD(cl.frame.ps.pmove.origin[2]),
                   SHORT2COORD(cl.predicted_origins[cmd & CMD_MASK][0]),
                   SHORT2COORD(cl.predicted_origins[cmd & CMD_MASK][1]),
                   SHORT2COORD(cl.predicted_origins[cmd & CMD_MASK][2]));
    }

    // don't predict steps against server returned data
    if (cl.predicted_step_frame <= cmd)
        cl.predicted_step_frame = cmd + 1;

    VectorCopy(cl.frame.ps.pmove.origin, cl.predicted_origins[cmd & CMD_MASK]);

    // save for error interpolation
    VectorScale(delta, 0.125f, cl.prediction_error);

    // adaptive smoothing of prediction error (laghax)
    LH_Update();
}

/*
====================
CL_ClipMoveToEntities
====================
*/
static void CL_ClipMoveToEntities(trace_t *tr, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, int contentmask)
{
    int         i;
    trace_t     trace;
    const mnode_t   *headnode;
    const centity_t *ent;
    const mmodel_t  *cmodel;

    for (i = 0; i < cl.numSolidEntities; i++) {
        ent = cl.solidEntities[i];

        if (cl.csr.extended && ent->current.number <= cl.maxclients && !(contentmask & CONTENTS_PLAYER))
            continue;

        if (ent->current.solid == PACKED_BSP) {
            // special value for bmodel
            cmodel = cl.model_clip[ent->current.modelindex];
            if (!cmodel)
                continue;
            headnode = cmodel->headnode;
        } else {
            headnode = CM_HeadnodeForBox(ent->mins, ent->maxs);
        }

        if (tr->allsolid)
            return;

        CM_TransformedBoxTrace(&trace, start, end,
                               mins, maxs, headnode, contentmask,
                               ent->current.origin, ent->current.angles,
                               cl.csr.extended);

        CM_ClipEntity(tr, &trace, (struct edict_s *)ent);
    }
}

/*
================
CL_Trace
================
*/
void CL_Trace(trace_t *tr, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, int contentmask)
{
    // check against world
    CM_BoxTrace(tr, start, end, mins, maxs, cl.bsp->nodes, contentmask, cl.csr.extended);
    tr->ent = (struct edict_s *)cl_entities;
    if (tr->fraction == 0)
        return;     // blocked by the world

    // check all other solid models
    CL_ClipMoveToEntities(tr, start, end, mins, maxs, contentmask);
}

/* World and inline brush models only - never a bounding-box entity.  The
 * Contact stain receiver (blood landing probes, drip paths) traces with this:
 * a drop has nothing to mark on a monster's box, and clipping every solid
 * entity made each probe cost 100+ us in a fight - PO host_speeds 2026-08-28
 * 18:49 `cl 29 ms`, sandbox client_spike 58 ms for 698 drops. */
void CL_TraceWorldBrushes(trace_t *tr, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, int contentmask)
{
    CM_BoxTrace(tr, start, end, mins, maxs, cl.bsp->nodes, contentmask, cl.csr.extended);
    tr->ent = (struct edict_s *)cl_entities;
    if (tr->fraction == 0)
        return;     // blocked by the world

    for (int i = 0; i < cl.numSolidEntities; i++) {
        const centity_t *ent = cl.solidEntities[i];
        const mmodel_t  *cmodel;
        trace_t          trace;

        if (ent->current.solid != PACKED_BSP)
            continue;
        cmodel = cl.model_clip[ent->current.modelindex];
        if (!cmodel)
            continue;
        if (tr->allsolid)
            return;
        CM_TransformedBoxTrace(&trace, start, end, mins, maxs,
                               cmodel->headnode, contentmask,
                               ent->current.origin, ent->current.angles,
                               cl.csr.extended);
        CM_ClipEntity(tr, &trace, (struct edict_s *)ent);
    }
}

static int pm_clipmask;

static trace_t q_gameabi CL_PMTrace(const vec3_t start, const vec3_t mins, const vec3_t maxs, const vec3_t end, int contentmask)
{
    trace_t t;
    CL_Trace(&t, start, end, mins, maxs, (cl.csr.extended && contentmask) ? contentmask : pm_clipmask);
    return t;
}

/* P0 2026-06-08 — SP water<->lava liquid swap, client-side copy (Codex Q1: a
 * game TU and a client TU can't share one).  Byte-identical to the game-side
 * Q2PX_SpMutator_LiquidSwapMode/RemapLiquidContents, plus the demo gate (no
 * client-side remap during demo playback).  Reads the same cl_sp_mutate_* +
 * deathmatch/coop cvars from the shared in-process table.  No-op when off.
 * Both directions may be enabled at once: each applies only to the original
 * BSP liquid class (real water -> lava, real lava -> water), not as a chain. */
q2px_cl_liqswap_mode_t CL_Q2ProX_LiquidSwapMode(void)
{
    if (cls.demo.playback)
        return Q2PX_CL_LIQSWAP_OFF;
    static cvar_t *dm, *cp, *w2l, *l2w;
    if (!dm)  dm  = Cvar_FindVar("deathmatch");
    if (!cp)  cp  = Cvar_FindVar("coop");
    if (!w2l) w2l = Cvar_FindVar("cl_sp_mutate_water_to_lava");
    if (!l2w) l2w = Cvar_FindVar("cl_sp_mutate_lava_to_water");
    if ((dm && dm->integer) || (cp && cp->integer))
        return Q2PX_CL_LIQSWAP_OFF;
    int aw = (w2l && w2l->integer) ? 1 : 0;
    int al = (l2w && l2w->integer) ? 1 : 0;
    return (q2px_cl_liqswap_mode_t)
        ((aw ? Q2PX_CL_LIQSWAP_WATER_TO_LAVA : 0)
       | (al ? Q2PX_CL_LIQSWAP_LAVA_TO_WATER : 0));
}

int CL_Q2ProX_RemapLiquidContentsForMutators(int contents)
{
    q2px_cl_liqswap_mode_t mode = CL_Q2ProX_LiquidSwapMode();
    int out = contents;

    /* Test against the original `contents` bits so simultaneous swaps are
     * independent, not chained through the intermediate material. */
    if ((mode & Q2PX_CL_LIQSWAP_WATER_TO_LAVA) && (contents & CONTENTS_WATER)) {
        out &= ~CONTENTS_WATER;
        out |= CONTENTS_LAVA;
    }
    if ((mode & Q2PX_CL_LIQSWAP_LAVA_TO_WATER) && (contents & CONTENTS_LAVA)) {
        out &= ~CONTENTS_LAVA;
        out |= CONTENTS_WATER;
    }
    return out;
}

/* P3 — authoritative client-side effective-material layer (Codex Q6).  Used by
 * the renderer (enhanced-water eligibility / lava look) and AVFX contact
 * classification so they agree with the remapped contents.  Slime is never
 * swapped.  Shares CL_Q2ProX_LiquidSwapMode (demo/dm/coop gated) so it is a
 * no-op everywhere the contents remap is. */
q2px_cl_liqmaterial_t CL_Q2ProX_EffectiveLiquidMaterial(q2px_cl_liqmaterial_t real)
{
    q2px_cl_liqswap_mode_t mode = CL_Q2ProX_LiquidSwapMode();
    if ((mode & Q2PX_CL_LIQSWAP_WATER_TO_LAVA) && real == Q2PX_CL_LIQMAT_WATER)
        return Q2PX_CL_LIQMAT_LAVA;
    if ((mode & Q2PX_CL_LIQSWAP_LAVA_TO_WATER) && real == Q2PX_CL_LIQMAT_LAVA)
        return Q2PX_CL_LIQMAT_WATER;
    return real;
}

static int CL_PointContents(const vec3_t point)
{
    const centity_t *ent;
    const mmodel_t  *cmodel;
    int i, contents;

    contents = CM_PointContents(point, cl.bsp->nodes, cl.csr.extended);

    for (i = 0; i < cl.numSolidEntities; i++) {
        ent = cl.solidEntities[i];

        if (ent->current.solid != PACKED_BSP) // special value for bmodel
            continue;

        cmodel = cl.model_clip[ent->current.modelindex];
        if (!cmodel)
            continue;

        contents |= CM_TransformedPointContents(point, cmodel->headnode, ent->current.origin,
                                                ent->current.angles, cl.csr.extended);
    }

    /* P1 2026-06-08 — apply the SP liquid swap to client prediction so the
     * predicted watertype/waterlevel matches the game DLL's remapped view
     * (no-op at defaults; gated local-SP, non-demo). */
    return CL_Q2ProX_RemapLiquidContentsForMutators(contents);
}

/*
=================
CL_PredictMovement

Sets cl.predicted_origin and cl.predicted_angles
=================
*/
void CL_PredictAngles(void)
{
    cl.predicted_angles[0] = cl.viewangles[0] + SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[0]);
    cl.predicted_angles[1] = cl.viewangles[1] + SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[1]);
    cl.predicted_angles[2] = cl.viewangles[2] + SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[2]);
}

static cvar_t *cl_predict_move_mode;
static cvar_t *cl_step_smoothing_mode;
static unsigned s_last_step_frame;  // for r1q2 mode 1/2 de-duplication

// =========================================================================
// Step smoothing helper (shared by both backends)
// =========================================================================

// 0.97 lift-jitter fix (tz_step_smoothing_lift_jitter_fix).
//
// Returns true if the player's current groundentity is a vertical brush-model
// mover (elevator / moving platform) rather than world or a static bmodel.
//
// Background: `cl_step_smoothing_mode = r1q2-1 / r1q2-2 / r1q2-3` inherits the
// R1Q2 donor's stair detection heuristic, which looks at raw `origin_z` deltas
// between prediction samples. On a moving platform the player stays
// PMF_ON_GROUND while the platform lifts them upward, and the heuristic reads
// that upward translation as a stair-step — firing `cl.predicted_step`, which
// entities.c then subtracts from `vieworg[2]` over the next 100 ms. Repeating
// every tick this produces visible camera jitter during lift rides.
//
// The donor (R1Q2) has the same bug. R1Q2's `cl_smoothsteps 1/2/3` paths
// contain no mover guard. Our fix is therefore an intentional Q2PRO-X-specific
// safety adjustment on top of donor-style logic — the goal is to preserve the
// stair feel on actual stairs but silence the false positive on vertical
// movers.
//
// Detection primitives available on the client:
//   - `pm.groundentity` is set by pmove from the result of our
//     `CL_PMTrace` / `CL_PMTraceLegacy` callback. That trace stores
//     `(struct edict_s *)cl_entities` for world hits and
//     `(struct edict_s *)ent` (a cast `centity_t *`) for entity hits,
//     so on the client side `pm.groundentity` is either NULL, the world
//     sentinel, or a cast `centity_t *`.
//   - `centity_t.current.solid == PACKED_BSP` identifies a brush model
//     (bmodel), i.e. an entity using `models/*.bsp#N` geometry. Movers
//     are all bmodels in vanilla Q2.
//   - `centity_t.current.origin[2] - centity_t.prev.origin[2]` gives the
//     per-frame vertical delta as a float. A non-trivial delta means the
//     mover is actually translating vertically right now.
//
// The 0.125 threshold is deliberately small (1/8 world unit) so we catch
// real quantised movement without reacting to noise or sub-pixel drift on
// static-but-animating bmodels.
/* Brush supporting the locally predicted player, for presentation only. */
static int predicted_brush;
static int predicted_brush_server;

int CL_PredictedGroundBrush(void)
{
    return predicted_brush_server == cl.servercount ? predicted_brush : 0;
}

static void CL_RememberGroundBrush(const struct edict_s *ground, int flags)
{
    const centity_t *ent = (const centity_t *)ground;
    predicted_brush_server = cl.servercount;
    predicted_brush = (flags & PMF_ON_GROUND) && ent && ent != cl_entities
        && ent->current.solid == PACKED_BSP ? ent->current.number : 0;
}

static bool CL_IsVerticalGroundMover(const struct edict_s *groundentity)
{
    if (!groundentity)
        return false;
    if (groundentity == (const struct edict_s *)cl_entities)
        return false;   // world hit — not an entity
    const centity_t *ground = (const centity_t *)groundentity;
    if (ground->current.solid != PACKED_BSP)
        return false;   // not a brush model
    float dz = ground->current.origin[2] - ground->prev.origin[2];
    if (dz < 0.0f) dz = -dz;
    return dz >= 0.125f;
}

// Inputs for step detection.
typedef struct {
    int     origin_z;       // current pm.s.origin[2] (fixed-point 8x)
    int     pm_type;
    int     pm_flags;
    int     velocity[3];    // pm.s.velocity (full vector for R1Q2 mode 3)
    unsigned frame;         // current frame index
    unsigned current;       // cl.cmdNumber (= post-loop ack)
    bool    on_vertical_mover;  // 0.97 lift-jitter fix: see CL_IsVerticalGroundMover
} step_input_t;

// 0.97 lift-jitter fix helper: force-kill any active synthetic stair-step
// carry-over so entities.c stops applying the downward vieworg offset on
// subsequent frames while the lift continues to lift. `predicted_step_time`
// is pushed back by 100 ms so the `delta < 100` window in entities.c closes
// immediately on the next render frame. `predicted_step = 0` is belt-and-
// braces: even if the window check somehow misbehaves, a zero contribution
// is visually identical to "no smoothing".
static void CL_KillPredictedStep(void)
{
    cl.predicted_step = 0.0f;
    cl.predicted_step_time = cls.realtime - 100;
}

static void CL_UpdatePredictedStep(const step_input_t *in)
{
    int mode = cl_step_smoothing_mode ? cl_step_smoothing_mode->integer : 0;
    int step, oldz;

    switch (mode) {
    case 3: {
        // R1Q2 mode 3: narrow step windows + timestamp bias.
        // Donor checks !VectorCompare(velocity, vec3_origin) — full vector, not just vz.
        //
        // 0.97 lift-jitter fix: same false-positive risk as modes 1/2 on
        // vertical movers. The narrow windows make mode 3 less likely to
        // trigger on a lift than modes 1/2, but the structural bug is the
        // same (the heuristic has no way to tell mover translation apart
        // from a stair-step), so applying the guard here defensively
        // prevents any regression on fast movers that happen to land in
        // one of the narrow windows. If future testing shows mode 3 was
        // actually safe without the guard, removing it is a one-line
        // change.
        if (in->on_vertical_mover) {
            CL_KillPredictedStep();
            break;
        }
        step = in->origin_z - (int)(cl.predicted_origin[2] * 8);
        bool valid_step = ((step > 62 && step < 66) ||
                           (step > 94 && step < 98) ||
                           (step > 126 && step < 130));
        bool has_velocity = (in->velocity[0] != 0 || in->velocity[1] != 0 || in->velocity[2] != 0);
        if (valid_step && has_velocity && (in->pm_flags & PMF_ON_GROUND)) {
            cl.predicted_step = step * 0.125f;
            cl.predicted_step_time = cls.realtime - (int)(cls.frametime * 500);
        }
        break;
    }
    case 2:
    case 1: {
        // R1Q2 mode 1/2: reference from post-loop ack (= current).
        // Donor: ack is already == current after the prediction loop.
        //
        // 0.97 lift-jitter fix: this is the primary failing path the user
        // reported. On a vertical mover the loose range (step in [64..159])
        // trivially matches per-frame lift translation, and the result
        // gets re-triggered every prediction tick, so entities.c pulls
        // vieworg[2] downward continuously — visible as heavy camera
        // jitter. Gate off synthetic generation AND kill any active
        // carry-over from a previous genuine stair.
        if (in->on_vertical_mover) {
            CL_KillPredictedStep();
            break;
        }
        unsigned ref_ack = in->current;
        if (mode == 2)
            ref_ack--;  // mode 2: more aggressive (one more frame back)
        unsigned oldframe = (ref_ack - 2) & CMD_MASK;
        oldz = cl.predicted_origins[oldframe][2];
        step = in->origin_z - oldz;
        if (s_last_step_frame != in->current && step > 63 && step < 160 &&
            (in->pm_flags & PMF_ON_GROUND)) {
            cl.predicted_step = step * 0.125f;
            cl.predicted_step_time = cls.realtime - (int)(cls.frametime * 500);
            s_last_step_frame = in->current;
        }
        break;
    }
    default: {
        // Mode 0: current Q2PRO-X behavior (additive carry-over).
        if (in->pm_type != PM_SPECTATOR && (in->pm_flags & PMF_ON_GROUND)) {
            oldz = cl.predicted_origins[cl.predicted_step_frame & CMD_MASK][2];
            step = in->origin_z - oldz;
            if (step >= 63 && step < 160) {
                unsigned delta = cls.realtime - cl.predicted_step_time;
                float prev_step = 0;
                if (delta < 100)
                    prev_step = cl.predicted_step * (100 - delta) * 0.01f;
                cl.predicted_step = min(prev_step + step * 0.125f, 32);
                cl.predicted_step_time = cls.realtime;
                cl.predicted_step_frame = in->frame + 1;
            }
        }
        if (cl.predicted_step_frame < in->frame)
            cl.predicted_step_frame = in->frame;
        break;
    }
    }
}

// =========================================================================
// Modern prediction backend (current PmoveNew path)
// =========================================================================

static void CL_PredictMovement_Modern(unsigned ack, unsigned current)
{
    unsigned    frame;
    pmove_t     pm;

    // copy current state to pmove
    memset(&pm, 0, sizeof(pm));
    pm.trace = CL_PMTrace;
    pm.pointcontents = CL_PointContents;
    pm.s = cl.frame.ps.pmove;
    pm.snapinitial = qtrue;

    // run frames
    while (++ack <= current) {
        bool  pre_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND);
        bool  pre_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD);
        int   pre_vz        = pm.s.velocity[2];

        pm.cmd = cl.cmds[ack & CMD_MASK];
        PmoveNew(&pm, &cl.pmp);
        pm.snapinitial = qfalse;

        VectorCopy(pm.s.origin, cl.predicted_origins[ack & CMD_MASK]);
        PredictPlayer_CheckEvents(&pm, pre_on_ground, pre_jump_held, pre_vz, ack);
    }

    /* Unsent ledge samples remain separate until a join is committed.
     * A cancelled join must never preview a step that the server won't take.
     * No speculative event/command IDs are allocated for these samples. */
    usercmd_t withheld[2];
    int withheld_count = CL_FixedMove_PendingCommands(withheld);
    for (int i = 0; i < withheld_count; i++) {
        pm.cmd = withheld[i];
        PmoveNew(&pm, &cl.pmp);
        pm.snapinitial = qfalse;
    }

    // run pending cmd
    if (cl.cmd.msec) {
        bool  pre_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND);
        bool  pre_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD);
        int   pre_vz        = pm.s.velocity[2];

        pm.cmd = cl.cmd;
        pm.cmd.forwardmove = cl.localmove[0];
        pm.cmd.sidemove = cl.localmove[1];
        pm.cmd.upmove = cl.localmove[2];
        PmoveNew(&pm, &cl.pmp);
        frame = current;

        PredictPlayer_CheckEvents(&pm, pre_on_ground, pre_jump_held, pre_vz, current + 1);
        VectorCopy(pm.s.origin, cl.predicted_origins[(current + 1) & CMD_MASK]);
    } else {
        frame = current - 1;
    }

    // Step smoothing via unified helper.
    {
        step_input_t si = {
            .origin_z   = pm.s.origin[2],
            .pm_type    = pm.s.pm_type,
            .pm_flags   = pm.s.pm_flags,
            .velocity   = { pm.s.velocity[0], pm.s.velocity[1], pm.s.velocity[2] },
            .frame      = frame,
            .current    = current,
            // 0.97 lift-jitter fix: detect vertical brush-model movers
            // under the player's feet so the r1q2-style step heuristics
            // in CL_UpdatePredictedStep can skip the false-positive case.
            .on_vertical_mover = CL_IsVerticalGroundMover(pm.groundentity),
        };
        CL_RememberGroundBrush(pm.groundentity, pm.s.pm_flags);
        CL_UpdatePredictedStep(&si);
    }

    VectorScale(pm.s.origin, 0.125f, cl.predicted_origin);
    VectorScale(pm.s.velocity, 0.125f, cl.predicted_velocity);
    VectorCopy(pm.viewangles, cl.predicted_angles);
}

// =========================================================================
// Legacy prediction backend (PmoveOld path)
// =========================================================================

// Legacy trace callback (4 params — old pmove signature, uses pm_clipmask).
static trace_t q_gameabi CL_PMTraceLegacy(const vec3_t start, const vec3_t mins,
                                           const vec3_t maxs, const vec3_t end)
{
    trace_t t;
    CL_Trace(&t, start, end, mins, maxs, pm_clipmask);
    return t;
}

// Check if server state is representable in old pmove format.
static bool CL_LegacyIsCompatible(void)
{
    const pmove_state_new_t *ps = &cl.frame.ps.pmove;

    /* The stored state uses negotiated timer units, not necessarily ms.
     * The legacy byte timer cannot faithfully reproduce the extended ms
     * clock (including timers created during prediction). Use the existing
     * modern fallback instead of shortening landing/teleport lockouts. */
    if (cl.pmp.time_shift != 3 || ps->pm_time > 255)
        return false;

    // Old format: short origin/velocity (range ±4095.875 in world units = ±32767 in 8x).
    for (int i = 0; i < 3; i++) {
        if (ps->origin[i] < -32768 || ps->origin[i] > 32767)
            return false;
        if (ps->velocity[i] < -32768 || ps->velocity[i] > 32767)
            return false;
    }

    // Extended-only features that old path can't handle.
    if (ps->pm_flags & PMF_ON_LADDER)
        return false;

    // Bit 7 collision: in extended new path, bit 7 = PMF_IGNORE_PLAYER_COLLISION.
    // In old path, bit 7 = PMF_TELEPORT_BIT. Mixing these is wrong.
    if (cl.csr.extended && (ps->pm_flags & PMF_IGNORE_PLAYER_COLLISION))
        return false;

    return true;
}

// Convert new pmove state to old format.
static void CL_PmoveState_NewToOld(const pmove_state_new_t *in, pmove_state_old_t *out)
{
    out->pm_type = in->pm_type;
    for (int i = 0; i < 3; i++) {
        out->origin[i] = (short)Q_clip(in->origin[i], -32768, 32767);
        out->velocity[i] = (short)Q_clip(in->velocity[i], -32768, 32767);
        out->delta_angles[i] = in->delta_angles[i];
    }
    // Semantic pm_flags conversion: only copy old-compatible flag meanings.
    // Bit 7 is PMF_TELEPORT_BIT in old, PMF_IGNORE_PLAYER_COLLISION in new/ext.
    // CL_LegacyIsCompatible() already rejects ext+IGNORE_PLAYER_COLLISION states.
    out->pm_flags = 0;
    if (in->pm_flags & PMF_DUCKED)          out->pm_flags |= PMF_DUCKED;
    if (in->pm_flags & PMF_JUMP_HELD)       out->pm_flags |= PMF_JUMP_HELD;
    if (in->pm_flags & PMF_ON_GROUND)       out->pm_flags |= PMF_ON_GROUND;
    if (in->pm_flags & PMF_TIME_WATERJUMP)  out->pm_flags |= PMF_TIME_WATERJUMP;
    if (in->pm_flags & PMF_TIME_LAND)       out->pm_flags |= PMF_TIME_LAND;
    if (in->pm_flags & PMF_TIME_TELEPORT)   out->pm_flags |= PMF_TIME_TELEPORT;
    if (in->pm_flags & PMF_NO_PREDICTION)   out->pm_flags |= PMF_NO_PREDICTION;
    // Compatibility above guarantees the same 8 ms units and byte range.
    out->pm_time = (byte)in->pm_time;
    out->gravity = in->gravity;
}

static void CL_PredictMovement_Legacy(unsigned ack, unsigned current)
{
    static bool fallback_warned = false;
    unsigned    frame;
    pmove_old_t pm;

    if (!CL_LegacyIsCompatible()) {
        if (!fallback_warned) {
            Com_Printf("cl_predict_move_mode: legacy incompatible with current state, using modern\n");
            fallback_warned = true;
        }
        CL_PredictMovement_Modern(ack, current);
        return;
    }
    fallback_warned = false;

    // Convert new server state to old format.
    memset(&pm, 0, sizeof(pm));
    pm.trace = CL_PMTraceLegacy;
    pm.pointcontents = CL_PointContents;
    CL_PmoveState_NewToOld(&cl.frame.ps.pmove, &pm.s);
    pm.snapinitial = qtrue;

    // Build old-style pmove params.
    pmoveParams_t old_pmp = cl.pmp;
    old_pmp.time_shift = 3;     // old uses 8ms units
    old_pmp.coord_bits = 16;    // old uses 16-bit coords

    // Run frames.
    while (++ack <= current) {
        bool pre_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND);
        bool pre_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD);
        int  pre_vz = pm.s.velocity[2];

        pm.cmd = cl.cmds[ack & CMD_MASK];
        PmoveOld(&pm, &old_pmp);
        pm.snapinitial = qfalse;

        // Save as int32 for predicted_origins compatibility.
        for (int i = 0; i < 3; i++)
            cl.predicted_origins[ack & CMD_MASK][i] = pm.s.origin[i];

        predict_step_t pstep = {
            .now_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND),
            .now_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD),
            .waterlevel    = pm.waterlevel,
            .pre_on_ground = pre_on_ground,
            .pre_jump_held = pre_jump_held,
            .pre_vz        = pre_vz,
            .cmdnum        = ack,
        };
        PredictPlayer_CheckStep(&pstep);
    }

    /* Unsent ledge samples remain separate until a join is committed.
     * A cancelled join must never preview a step that the server won't take.
     * No speculative event/command IDs are allocated for these samples. */
    usercmd_t withheld[2];
    int withheld_count = CL_FixedMove_PendingCommands(withheld);
    for (int i = 0; i < withheld_count; i++) {
        pm.cmd = withheld[i];
        PmoveOld(&pm, &old_pmp);
        pm.snapinitial = qfalse;
    }

    // Run pending cmd.
    if (cl.cmd.msec) {
        bool pre_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND);
        bool pre_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD);
        int  pre_vz = pm.s.velocity[2];

        pm.cmd = cl.cmd;
        pm.cmd.forwardmove = cl.localmove[0];
        pm.cmd.sidemove = cl.localmove[1];
        pm.cmd.upmove = cl.localmove[2];
        PmoveOld(&pm, &old_pmp);
        frame = current;

        predict_step_t pstep = {
            .now_on_ground = !!(pm.s.pm_flags & PMF_ON_GROUND),
            .now_jump_held = !!(pm.s.pm_flags & PMF_JUMP_HELD),
            .waterlevel    = pm.waterlevel,
            .pre_on_ground = pre_on_ground,
            .pre_jump_held = pre_jump_held,
            .pre_vz        = pre_vz,
            .cmdnum        = current + 1,
        };
        PredictPlayer_CheckStep(&pstep);

        for (int i = 0; i < 3; i++)
            cl.predicted_origins[(current + 1) & CMD_MASK][i] = pm.s.origin[i];
    } else {
        frame = current - 1;
    }

    // Step smoothing via unified helper.
    {
        step_input_t si = {
            .origin_z   = pm.s.origin[2],
            .pm_type    = pm.s.pm_type,
            .pm_flags   = pm.s.pm_flags,
            .velocity   = { pm.s.velocity[0], pm.s.velocity[1], pm.s.velocity[2] },
            .frame      = frame,
            .current    = current,
            // 0.97 lift-jitter fix: same guard as the modern backend.
            // pmove_old_t also has `groundentity` populated by
            // CL_PMTraceLegacy → CL_Trace which uses the same
            // `(struct edict_s *)centity_t` cast, so the detector works
            // identically across both backends.
            .on_vertical_mover = CL_IsVerticalGroundMover(pm.groundentity),
        };
        CL_RememberGroundBrush(pm.groundentity, pm.s.pm_flags);
        CL_UpdatePredictedStep(&si);
    }

    VectorScale(pm.s.origin, 0.125f, cl.predicted_origin);
    VectorScale(pm.s.velocity, 0.125f, cl.predicted_velocity);
    VectorCopy(pm.viewangles, cl.predicted_angles);
}

/* Side-effect-free fixedmove ledge probe. It uses the negotiated movement
 * parameters and the same collision world as prediction, but never publishes
 * predicted positions/events or alters server state. Reuse only a prefix of
 * committed commands from the SAME server snapshot. */
static struct {
    bool valid;
    int frame, ack, command;
    pmove_t pm;
    pmoveParams_t params;
} fixed_step_probe;

void CL_FixedMove_ResetProbe(void)
{
    fixed_step_probe.valid = false;
}

/* The dry-land movement basis used by PM_AirMove after PM_ClampAngles.
 * Use Pmove's resolved view angles (including server delta_angles), not
 * client camera smoothing or an angle-difference tolerance. */
static void fixed_step_basis(const vec3_t viewangles, vec3_t forward, vec3_t right)
{
    vec3_t angles;
    VectorCopy(viewangles, angles);
    angles[PITCH] /= 3;
    AngleVectors(angles, forward, right, NULL);
}

static void fixed_step_wish(const pmove_t *pm, vec3_t wish)
{
    vec3_t forward, right;
    fixed_step_basis(pm->viewangles, forward, right);
    for (int i = 0; i < 2; i++)
        wish[i] = forward[i] * pm->cmd.forwardmove + right[i] * pm->cmd.sidemove;
    wish[2] = 0;
    float speed = VectorLength(wish);
    if (speed > cl.pmp.maxspeed)
        VectorScale(wish, cl.pmp.maxspeed / speed, wish);
}

bool CL_FixedMove_BuildStep(const usercmd_t *commands, int count, usercmd_t *result_cmd)
{
    if (count != 1 && count != 3)
        return false;
    const usercmd_t *cmd = &commands[count - 1];
    if (!cl_fixedmove->integer || cls.state != ca_active || cls.demo.playback
        || !cl.frame.valid || !cl.bsp || sv_paused->integer || cmd->msec != 10
        || (!cmd->forwardmove && !cmd->sidemove) || cmd->upmove < 0
        || (cmd->buttons & (BUTTON_ATTACK | BUTTON_USE)) || cmd->impulse
        || cl.frame.ps.pmove.pm_type != PM_NORMAL
        || (cl.frame.ps.pmove.pm_flags & PMF_NO_PREDICTION))
        return false;

    int ack = cl.history[cls.netchan.incoming_acknowledged & CMD_MASK].cmdNumber;
    int current = cl.cmdNumber;
    if (current < ack || current - ack >= CMD_BACKUP)
        return false;

    int saved_mask = pm_clipmask;
    pm_clipmask = MASK_PLAYERSOLID;
    if (cl.csr.extended && !(cl.frame.ps.pmove.pm_flags & PMF_IGNORE_PLAYER_COLLISION))
        pm_clipmask |= CONTENTS_PLAYER;

    if (!fixed_step_probe.valid || fixed_step_probe.frame != cl.frame.number
        || fixed_step_probe.ack != ack || fixed_step_probe.command > current
        || memcmp(&fixed_step_probe.params, &cl.pmp, sizeof(cl.pmp))) {
        memset(&fixed_step_probe.pm, 0, sizeof(fixed_step_probe.pm));
        fixed_step_probe.pm.trace = CL_PMTrace;
        fixed_step_probe.pm.pointcontents = CL_PointContents;
        fixed_step_probe.pm.s = cl.frame.ps.pmove;
        fixed_step_probe.pm.snapinitial = qtrue;
        fixed_step_probe.frame = cl.frame.number;
        fixed_step_probe.ack = fixed_step_probe.command = ack;
        fixed_step_probe.params = cl.pmp;
        fixed_step_probe.valid = true;
    }
    pmove_t *start = &fixed_step_probe.pm;
    while (fixed_step_probe.command < current) {
        start->cmd = cl.cmds[++fixed_step_probe.command & CMD_MASK];
        PmoveNew(start, &cl.pmp);
        start->snapinitial = qfalse;
    }
    bool result = false;
    if ((start->s.pm_flags & (PMF_ON_GROUND | PMF_DUCKED | PMF_ON_LADDER))
        || start->s.pm_time || start->waterlevel != 0)
        goto done;

    pmove_t regular = *start, joined = *start;
    vec3_t mean_wish = { 0 };
    bool turning = false;
    joined.cmd = *cmd;
    for (int i = 0; i < 3; i++) {
        regular.cmd = commands[min(i, count - 1)];
        turning |= memcmp(regular.cmd.angles, cmd->angles, sizeof(cmd->angles)) != 0;
        PmoveNew(&regular, &cl.pmp);
        regular.snapinitial = qfalse;
        /* Preserve a step/double-jump already possible on the 10 ms path,
         * including a landing followed by a jump within these 30 ms. */
        if ((regular.s.pm_flags & (PMF_ON_GROUND | PMF_ON_LADDER)) || regular.waterlevel)
            goto done;
        vec3_t wish;
        fixed_step_wish(&regular, wish);
        VectorMA(mean_wish, 1.0f / 3, wish, mean_wish);
    }
    joined.cmd.msec = 30;

    if (turning) {
        /* A usercmd has one view angle. Preserve the latest angle while
         * expressing the time-averaged WORLD movement in its local basis.
         * Using the latest angle with unchanged forward/side values would
         * silently rotate all earlier input. No degree threshold is needed.
         * Quantization is only to the existing integer usercmd format. */
        vec3_t forward, right;
        fixed_step_basis(regular.viewangles, forward, right);
        float determinant = forward[0] * right[1] - forward[1] * right[0];
        if (fabsf(determinant) < 0.000001f)
            goto done;
        float fmove = (mean_wish[0] * right[1] - mean_wish[1] * right[0]) / determinant;
        float smove = (forward[0] * mean_wish[1] - forward[1] * mean_wish[0]) / determinant;
        int f = Q_rint(fmove), s = Q_rint(smove);
        /* Same legal control range as CL_ClampSpeed. A command that cannot
         * represent the integral falls back to the original samples. */
        if (abs(f) > 400 || abs(s) > 400)
            goto done;
        joined.cmd.forwardmove = f;
        joined.cmd.sidemove = s;
    }
    PmoveNew(&joined, &cl.pmp);

    /* Require a real upward step onto STATIC world geometry. Ordinary free
     * jumps, flat running, unobstructed landings, lifts and player hulls do
     * not qualify. There is no added impulse, speed or simulation time. */
    if (joined.waterlevel || (regular.s.pm_flags & PMF_ON_GROUND)
        || !(joined.s.pm_flags & PMF_ON_GROUND)
        || joined.groundentity != (struct edict_s *)cl_entities
        || joined.s.origin[2] <= regular.s.origin[2] + 8
        || joined.s.origin[2] <= start->s.origin[2]
        || joined.s.origin[2] - start->s.origin[2] > 145)
        goto done;

    /* Preserve the ordinary route through this contact, including a later
     * step/double-jump. Ballistic height alone is not enough: StepSlideMove
     * can reach a ledge above that height on a subsequent command. Follow
     * the unmodified command path until it reaches support or falls below
     * the step's vertical reach. Unknown/long paths conservatively retain
     * the original samples. This guard depends on collision, never FPS. */
    pmove_t natural = regular;
    bool blocked = false;
    for (int i = 0; i < 100; i++) {
        if (natural.s.velocity[2] <= 0
            && natural.s.origin[2] + 145 < joined.s.origin[2]) {
            blocked = true;
            break;
        }
        natural.cmd = *cmd;
        natural.cmd.msec = 10;
        PmoveNew(&natural, &cl.pmp);
        natural.snapinitial = qfalse;
        if ((natural.s.pm_flags & (PMF_ON_GROUND | PMF_ON_LADDER))
            || natural.waterlevel || natural.s.pm_time)
            goto done;
    }
    if (!blocked)
        goto done;

    float dx = (float)joined.s.origin[0] - regular.s.origin[0];
    float dy = (float)joined.s.origin[1] - regular.s.origin[1];
    if (dx * dx + dy * dy < 1)
        goto done;

    /* Verify that the extra horizontal progress crosses a wall below the
     * step. This is the geometry that traps the 10 ms rounded displacement. */
    vec3_t from, to;
    VectorScale(start->s.origin, 0.125f, from);
    VectorCopy(from, to);
    to[0] = joined.s.origin[0] * 0.125f;
    to[1] = joined.s.origin[1] * 0.125f;
    trace_t wall = CL_PMTrace(from, joined.mins, joined.maxs, to, 0);
    result = wall.fraction < 1 && wall.ent == (struct edict_s *)cl_entities
          && fabsf(wall.plane.normal[2]) < 0.1f;
    if (result && result_cmd)
        *result_cmd = joined.cmd;
done:
    pm_clipmask = saved_mask;
    return result;
}

// =========================================================================
// Prediction dispatcher
// =========================================================================

void CL_PredictMovement(void)
{
    unsigned    ack, current;

    if (cls.state != ca_active)
        return;
    if (cls.demo.playback)
        return;
    if (sv_paused->integer)
        return;

    if (!cl_predict->integer || (cl.frame.ps.pmove.pm_flags & PMF_NO_PREDICTION)) {
        CL_PredictAngles();
        return;
    }

    ack = cl.history[cls.netchan.incoming_acknowledged & CMD_MASK].cmdNumber;
    current = cl.cmdNumber;

    if (current - ack > CMD_BACKUP - 1) {
        SHOWMISS("%i: exceeded CMD_BACKUP\n", cl.frame.number);
        return;
    }

    if (!cl.cmd.msec && current == ack && !CL_FixedMove_PendingCommands(NULL)) {
        SHOWMISS("%i: not moved\n", cl.frame.number);
        return;
    }

    pm_clipmask = MASK_PLAYERSOLID;
    if (cl.csr.extended) {
        if (cl.frame.ps.pmove.pm_type == PM_DEAD || cl.frame.ps.pmove.pm_type == PM_GIB)
            pm_clipmask = MASK_DEADSOLID;
        if (!(cl.frame.ps.pmove.pm_flags & PMF_IGNORE_PLAYER_COLLISION))
            pm_clipmask |= CONTENTS_PLAYER;
    }

    if (!cl_predict_move_mode)
        cl_predict_move_mode = Cvar_Get("cl_predict_move_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    if (!cl_step_smoothing_mode)
        cl_step_smoothing_mode = Cvar_Get("cl_step_smoothing_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    if (cl_predict_move_mode->integer == 1)
        CL_PredictMovement_Legacy(ack, current);
    else
        CL_PredictMovement_Modern(ack, current);
}
