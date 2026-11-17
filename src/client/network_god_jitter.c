/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_jitter.c — Q2PRO-X 1.5 Network God, Jitter Shield.
 *
 * A REMOTE-PRESENTATION resolver and nothing else.  It selects two already
 * received authoritative states from the client's own bounded frame /
 * entity-state history and interpolates a remote player's presentation at a
 * render time BEHIND the newest accepted frame.
 *
 * It never touches, and structurally cannot touch:
 *   local view / player / weapon, input or usercmds, packet receive / ACK /
 *   parsing, collision, traces, solid-entity authority, hit registration,
 *   movers, projectiles, items, scoreboard, chat, discrete gameplay events
 *   and demo bytes.
 *
 * It never extrapolates: a presentation time newer than the newest
 * authoritative state is refused by ng_jitter_bracket() in the pure core, and
 * the caller then uses the accepted Q2PRO interpolation unchanged.
 *
 * The discontinuity rules mirror the ACCEPTED ones in entities.c
 * (`entity_update_old` / `CL_DeltaFrame`): a model-index change, a teleport
 * event, RF_BEAM and an origin jump above 512 units all flush the lane
 * instead of smearing through it.
 */

#include "client.h"
#include "network_god_internal.h"
#include "server_timing.h"

/* Lane bookkeeping is diagnostic only: it proves the shield actually ran
 * this frame instead of merely being enabled (Hard Rule #48). */
static uint32_t ng_jitter_lanes_this_frame;
static uint32_t ng_jitter_lanes_published;
static uint32_t ng_jitter_lane_frame;

void NG_Jitter_Reset(void)
{
    if (ng.jitter.current_ms || ng.jitter.have)
        ng.jitter.flushes++;
    ng_jitter_reset(&ng.jitter);
    ng_jitter_lanes_this_frame = 0;
    ng_jitter_lanes_published = 0;
    ng_jitter_lane_frame = 0;
}

uint32_t NG_Jitter_LanesActive(void)
{
    return ng_jitter_lanes_published;
}

/* ======================================================================
 * buffer controller
 * ====================================================================== */

void NG_Jitter_Tick(uint32_t now)
{
    cvar_t *c_shield = NG_Cvar("cl_network_god_jitter_shield");
    cvar_t *c_mode   = NG_Cvar("cl_network_god_jitter_mode");
    cvar_t *c_fixed  = NG_Cvar("cl_network_god_jitter_fixed_ms");
    cvar_t *c_max    = NG_Cvar("cl_network_god_jitter_max_ms");
    cvar_t *c_pct    = NG_Cvar("cl_network_god_jitter_percentile");
    cvar_t *c_debug  = NG_Cvar("cl_network_god_jitter_debug");
    int max_ms, fixed_ms, pct, gov_on = 0;
    bool enabled;
    int before = ng.jitter.current_ms;

    if (!c_shield || !c_mode || !c_fixed || !c_max || !c_pct)
        return;

    max_ms   = ng_clamp_int(c_max->integer, 0, 200);
    fixed_ms = ng_clamp_int(c_fixed->integer, 0, 200);
    pct      = c_pct->integer;
    if (pct != 90 && pct != 95 && pct != 99)
        pct = 95;

    /* The manual master and the Automatic permission are independent
     * switches; either one alone is enough, neither is required. */
    enabled = c_shield->integer != 0 ||
              ng_gov_effective(&ng.gov, NG_CTRL_JITTER_SHIELD, 0, &gov_on);

    /* Publish the lane count observed by the PREVIOUS frame so the snapshot
     * reports work that really happened, never a cvar position. */
    ng_jitter_lanes_published = ng_jitter_lanes_this_frame;
    ng_jitter_lanes_this_frame = 0;

    if (!enabled || cls.state != ca_active ||
        CL_NetworkGod_DemoPlaybackNow()) {
        if (ng.jitter.current_ms)
            NG_Jitter_Reset();
        return;
    }

    if (c_mode->integer == 1) {
        ng.jitter.current_ms = ng_clamp_int(fixed_ms, 0, max_ms);
        ng.jitter.target_ms = ng.jitter.current_ms;
        ng.jitter.have = true;
    } else {
        ng_summary_t lateness;
        int variation = NG_NO_VALUE;

        ng_series_summarize(&ng.recv.lateness, now, NG_WINDOW_WORKING_MS, &lateness);
        if (lateness.count >= NG_MIN_P95) {
            if (pct == 99 && lateness.have_p99)
                variation = lateness.p99_ms;
            else if (pct == 90 && lateness.have_p90)
                variation = lateness.p90_ms;
            else if (lateness.have_p95)
                variation = lateness.p95_ms;
        }
        ng_jitter_update(&ng.jitter, now, variation, max_ms, lateness.count);
    }

    if (ng.jitter.current_ms)
        ng.c_presentation_delay++;

    if (c_debug && c_debug->integer && before != ng.jitter.current_ms)
        Com_Printf("[netgod/jitter] presentation buffer %d -> %d ms (target %d)\n",
                   before, ng.jitter.current_ms, ng.jitter.target_ms);
}

/* ======================================================================
 * authoritative history resolver
 * ====================================================================== */

/* A stable identity for one remote entity's appearance.  Any change means a
 * different thing is being drawn in that slot, so the lane must flush rather
 * than interpolate between two unrelated states. */
static int ng_identity_of(const centity_state_t *st)
{
    uint32_t h = 2166136261u;
    uint32_t parts[6];
    unsigned i;

    parts[0] = (uint32_t)st->s.modelindex;
    parts[1] = (uint32_t)st->s.modelindex2;
    parts[2] = (uint32_t)st->s.modelindex3;
    parts[3] = (uint32_t)st->s.modelindex4;
    parts[4] = (uint32_t)st->s.skinnum;
    parts[5] = (uint32_t)st->s.number;
    for (i = 0; i < 6; i++) {
        h ^= parts[i];
        h *= 16777619u;
    }
    return (int)(h & 0x7FFFFFFF);
}

static bool ng_state_is_remote_player(const centity_state_t *st, int local_ent)
{
    if (!st)
        return false;
    if (st->s.number == local_ent)
        return false;                       /* never the local player */
    /* Q2 marks a player model with modelindex 255. */
    return st->s.modelindex == 255;
}

static const centity_state_t *ng_find_state(const server_frame_t *frame,
                                            int entity_number)
{
    int i;

    if (!frame || !frame->valid)
        return NULL;
    for (i = 0; i < frame->numEntities; i++) {
        unsigned idx = (frame->firstEntity + i) & PARSE_ENTITIES_MASK;
        const centity_state_t *st = &cl.entityStates[idx];
        if (st->s.number == entity_number)
            return st;
    }
    return NULL;
}

static void ng_fill_remote(ng_remote_state_t *out, const server_frame_t *frame,
                           const centity_state_t *st, uint32_t generation)
{
    memset(out, 0, sizeof(*out));
    if (!frame || !st)
        return;
    out->valid = true;
    out->generation = generation;
    out->frame_number = frame->number;
    /* The time this frame was accepted with (Beta12.1 stamp).  Re-deriving it
     * as the frame number times the period ignored serverdelta (so the bracket never met
     * cl.time after a mid-map connect) and would apply a later rate to older
     * frames. */
    out->time = (uint32_t)frame->servertime;
    out->entity_number = st->s.number;
    out->identity = ng_identity_of(st);
    out->origin[0] = (int)st->s.origin[0];
    out->origin[1] = (int)st->s.origin[1];
    out->origin[2] = (int)st->s.origin[2];
    out->angles[0] = (int)st->s.angles[0];
    out->angles[1] = (int)st->s.angles[1];
    out->angles[2] = (int)st->s.angles[2];
    out->teleport = (st->s.event == EV_PLAYER_TELEPORT ||
                     st->s.event == EV_OTHER_TELEPORT ||
                     (st->s.renderfx & RF_BEAM) != 0);
}

bool NG_Jitter_Resolve(int entity_number, int buffer_ms, uint32_t generation,
                       vec3_t out_origin, vec3_t out_angles)
{
    const server_frame_t *older = NULL, *newer = NULL;
    const centity_state_t *st_old = NULL, *st_new = NULL;
    ng_remote_state_t a, b;
    uint32_t newest_time, presentation_time;
    int local_ent;
    int i;
    const unsigned epoch = CL_ServerTiming_Epoch();

    if (buffer_ms <= 0 || !out_origin || !out_angles)
        return false;
    if (cls.state != ca_active || CL_NetworkGod_DemoPlaybackNow() ||
        !cl.frame.valid)
        return false;

    local_ent = cl.frame.clientNum + 1;
    if (entity_number == local_ent)
        return false;                       /* local player is never smoothed */

    /* THE CLOCK MATTERS (PO, 2026-08-02 stutter).  `cl.servertime` only
     * advances when a new authoritative frame arrives — once per server
     * frame, i.e. ~10 Hz.  Deriving the presentation time from it produced a
     * STAIRCASE: the shielded origin changed 10 times a second while the
     * game rendered at hundreds of fps, so every remote player moved in
     * visible steps.  The accepted interpolation uses the SMOOTH client
     * clock (`cl.time`, the same clock `cl.lerpfrac` is built from), and so
     * must the shield: presentation time is a smoothly retreating instant,
     * never a per-frame step. */
    newest_time = (uint32_t)cl.servertime;
    if ((uint32_t)cl.time > newest_time)
        return false;                       /* clamped ahead: let the
                                             * accepted path run */
    if ((uint32_t)buffer_ms >= (uint32_t)cl.time)
        return false;
    presentation_time = (uint32_t)cl.time - (uint32_t)buffer_ms;

    /* Find the two valid frames bracketing the presentation time.  The ring
     * holds UPDATE_BACKUP entries; anything older is simply unavailable and
     * the caller falls back to the accepted interpolation. */
    for (i = 0; i < UPDATE_BACKUP; i++) {
        const server_frame_t *f = &cl.frames[i];
        uint32_t t;

        if (!f->valid || f->number <= 0 || f->time_epoch != epoch)
            continue;
        t = (uint32_t)f->servertime;
        if (t <= presentation_time) {
            if (!older || f->number > older->number)
                older = f;
        } else {
            if (!newer || f->number < newer->number)
                newer = f;
        }
    }
    if (!older || !newer)
        return false;

    st_old = ng_find_state(older, entity_number);
    st_new = ng_find_state(newer, entity_number);
    if (!st_old || !st_new)
        return false;                       /* appeared or disappeared */
    if (!ng_state_is_remote_player(st_new, local_ent))
        return false;                       /* remote player models only */

    ng_fill_remote(&a, older, st_old, generation);
    ng_fill_remote(&b, newer, st_new, generation);

    /* 512 units is the accepted discontinuity threshold used by
     * entity_update_old(); the state ring stores origins in 1/8 units. */
    if (ng_jitter_bracket(&a, &b, generation, presentation_time, newest_time,
                          512 * 8) != NG_BRACKET_OK)
        return false;

    {
        float span = (float)(b.time - a.time);
        float frac = span > 0.0f
                   ? (float)(presentation_time - a.time) / span : 0.0f;
        int k;

        frac = Q_clipf(frac, 0.0f, 1.0f);
        for (k = 0; k < 3; k++) {
            out_origin[k] = (st_old->s.origin[k] +
                             frac * (st_new->s.origin[k] - st_old->s.origin[k]));
            out_angles[k] = LerpAngle(st_old->s.angles[k], st_new->s.angles[k], frac);
        }
    }

    ng_jitter_lanes_this_frame++;
    return true;
}
