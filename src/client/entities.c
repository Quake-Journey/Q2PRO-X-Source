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
// cl_ents.c -- entity parsing and management

#include "client/esports.h"
#include "client.h"
#include "avfx_contact.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_volumes.h"
#include "network_god.h"
#include "avfx.h"
#include "emissive_lights.h"
#include "laghax.h"
#include "server_timing.h"
#include "remote_player_lerp.h"
#include "demo_analytics.h"
#include "demo_item_timers.h"
#include "ghost.h"
#include "opentdm_team_hud.h"
#include "perf_budget_hud.h"
#include "predict_player.h"
#include "vis_items.h"
#include "item_jelly.h"
#include "weaponfx.h"
#include "server/server.h"     /* sv_running / ss_broadcast — MVD gate */

extern qhandle_t cl_mod_powerscreen;
extern qhandle_t cl_mod_laser;
extern qhandle_t cl_mod_dmspot;
extern qhandle_t cl_img_flare;

/*
=========================================================================

FRAME PARSING

=========================================================================
*/

// returns true if origin/angles update has been optimized out
static inline bool entity_is_optimized(const centity_state_t *state)
{
    return cls.serverProtocol == PROTOCOL_VERSION_Q2PRO
        && state->number == cl.frame.clientNum + 1
        && cl.frame.ps.pmove.pm_type < PM_DEAD;
}

static inline bool g32_bridge_active(void)
{
    static cvar_t *g32active;
    if (!g32active)
        g32active = Cvar_FindVar("sys_game32_bridge_active");
    return g32active && g32active->integer;
}

static inline bool g32_should_snap_new_bmodel(const centity_state_t *state,
                                              const vec_t *origin)
{
    if (state->solid != PACKED_BSP || !g32_bridge_active())
        return false;

    float dx = state->old_origin[0] - origin[0];
    float dy = state->old_origin[1] - origin[1];
    float dz = state->old_origin[2] - origin[2];
    return dx * dx + dy * dy + dz * dz > 128.0f * 128.0f;
}

static inline void
entity_update_new(centity_t *ent, const centity_state_t *state, const vec_t *origin)
{
    ent->trailcount = 1024;     // for diminishing rocket / grenade trails
    ent->flashlightfrac = 1.0f;

    // duplicate the current state so lerping doesn't hurt anything
    ent->prev = *state;
#if USE_FPS
    ent->prev_frame = state->frame;
    ent->event_frame = cl.frame.number;
#endif

    if (state->event == EV_PLAYER_TELEPORT ||
        state->event == EV_OTHER_TELEPORT ||
        (state->renderfx & RF_BEAM)) {
        // no lerping if teleported
        VectorCopy(origin, ent->lerp_origin);
        return;
    }

    if (g32_should_snap_new_bmodel(state, origin)) {
        VectorCopy(origin, ent->prev.origin);
        VectorCopy(origin, ent->lerp_origin);
        return;
    }

    // old_origin is valid for new entities,
    // so use it as starting point for interpolating between
    VectorCopy(state->old_origin, ent->prev.origin);
    VectorCopy(state->old_origin, ent->lerp_origin);
}

static inline void
entity_update_old(centity_t *ent, const centity_state_t *state, const vec_t *origin)
{
    int event = state->event;

#if USE_FPS
    // check for new event
    if (state->event != ent->current.event)
        ent->event_frame = cl.frame.number; // new
    else if (cl.frame.number - ent->event_frame >= cl.frametime.div)
        ent->event_frame = cl.frame.number; // refreshed
    else
        event = 0; // duplicated
#endif

    if (state->modelindex != ent->current.modelindex
        || state->modelindex2 != ent->current.modelindex2
        || state->modelindex3 != ent->current.modelindex3
        || state->modelindex4 != ent->current.modelindex4
        || event == EV_PLAYER_TELEPORT
        || event == EV_OTHER_TELEPORT
        || fabsf(origin[0] - ent->current.origin[0]) > 512
        || fabsf(origin[1] - ent->current.origin[1]) > 512
        || fabsf(origin[2] - ent->current.origin[2]) > 512
        || cl_nolerp->integer == 1) {
        // some data changes will force no lerping
        ent->trailcount = 1024;     // for diminishing rocket / grenade trails
        ent->flashlightfrac = 1.0f;

        // duplicate the current state so lerping doesn't hurt anything
        ent->prev = *state;
#if USE_FPS
        ent->prev_frame = state->frame;
#endif
        // no lerping if teleported or morphed
        VectorCopy(origin, ent->lerp_origin);
        return;
    }

#if USE_FPS
    // start alias model animation
    if (state->frame != ent->current.frame) {
        ent->prev_frame = ent->current.frame;
        ent->anim_start = cl.prevservertime;
    }
#endif

    // shuffle the last state to previous
    ent->prev = ent->current;
}

static inline bool entity_is_new(const centity_t *ent)
{
    if (!cl.oldframe.valid)
        return true;    // last received frame was invalid

    if (ent->serverframe != cl.oldframe.number)
        return true;    // wasn't in last received frame

    if (cl_nolerp->integer == 2)
        return true;    // developer option, always new

    if (cl_nolerp->integer == 3)
        return false;   // developer option, lerp from last received frame

    if (cl.oldframe.number != cl.frame.number - 1)
        return true;    // previous server frame was dropped

    return false;
}

/* Presentation-only high-rate player history. Authoritative centity states,
 * solidEntities, traces, local prediction and the legacy 10 Hz path stay intact. */
static struct {
    rpl_history_t motion;
    unsigned epoch;
    int frame;
} remote_players[MAX_CLIENTS];

static bool remote_player_lerp_enabled(const centity_state_t *s)
{
    return CL_ServerTiming_Div() > 1 && !Q2PROX_DemoVisualActive()
        && !cl_nolerp->integer && s->number > 0 && s->number <= cl.maxclients
        && s->number <= MAX_CLIENTS && s->number != cl.frame.clientNum + 1
        && s->modelindex == MODELINDEX_PLAYER && !(s->renderfx & RF_BEAM);
}

static void remote_player_observe(const centity_t *ent, const centity_state_t *s)
{
    if (s->number < 1 || s->number > MAX_CLIENTS) return;
    rpl_history_t *h = &remote_players[s->number - 1].motion;
    if (!remote_player_lerp_enabled(s)) {
        h->poses_count = 0;
        return;
    }
    rpl_sample_t sample = { .time = cl.servertime, .frame = s->frame };
    VectorCopy(s->origin, sample.origin);
    VectorCopy(s->angles, sample.angles);
    float nominal = CL_ServerTiming_NominalIntervalMs();
    bool teleport = s->event == EV_PLAYER_TELEPORT || s->event == EV_OTHER_TELEPORT;
#if USE_FPS
    teleport = teleport && (s->event != ent->current.event
        || cl.frame.number - ent->event_frame >= cl.frametime.div);
#endif
    bool reset = !h->poses_count || !cl.oldframe.valid
        || ent->serverframe != cl.oldframe.number
        || remote_players[s->number - 1].frame != cl.oldframe.number
        || remote_players[s->number - 1].epoch != CL_ServerTiming_Epoch()
        || !CL_ServerTiming_PairOnOneClock() || h->nominal != nominal
        || ent->current.modelindex != s->modelindex
        || (ent->current.skinnum & 255) != (s->skinnum & 255)
        || teleport
        || fabsf(s->origin[0] - ent->current.origin[0]) > 512
        || fabsf(s->origin[1] - ent->current.origin[1]) > 512
        || fabsf(s->origin[2] - ent->current.origin[2]) > 512;
    if (reset) RPL_Reset(h, &sample, nominal);
    else RPL_Push(h, &sample);
    remote_players[s->number - 1].frame = cl.frame.number;
    remote_players[s->number - 1].epoch = CL_ServerTiming_Epoch();
}

/* A live chase POV is another player's movement too. Do not leave its camera
 * on the adjacent-snapshot path while smoothing the players it watches. */
static rpl_history_t remote_chase;
static unsigned remote_chase_epoch;
static int remote_chase_pov = -1;

/* Explicit session-only capture. Bounded even on a busy server; no default
 * output, file writes or capture of chat/userinfo. Toggle off/on to rearm. */
static void remote_player_trace(int number, bool chase, const rpl_history_t *h,
                                const rpl_result_t *r)
{
    static int selector, count;
    static unsigned epoch, last[MAX_CLIENTS + 1];
    int requested = cl_player_lerp_debug->integer;
    if (cl_player_lerp_debug->modified || selector != requested || epoch != CL_ServerTiming_Epoch()) {
        cl_player_lerp_debug->modified = false;
        selector = requested; epoch = CL_ServerTiming_Epoch(); count = 0;
        memset(last, 0, sizeof(last));
    }
    if (!requested || (requested != -1 && requested != number) || count >= 2048)
        return;
    int slot = chase ? MAX_CLIENTS : number - 1;
    if (slot < 0 || slot > MAX_CLIENTS || cls.realtime - last[slot] < 20)
        return;
    last[slot] = cls.realtime;
    const rpl_sample_t *s = &h->poses[h->poses_count - 1];
    const rpl_sample_t *p = h->poses_count > 1 ? s - 1 : s;
    Com_Printf("RPL: rt=%u st=%d ent=%d chase=%d period=%.1f render=%.1f limit=%.0f prev=(%.3f %.3f %.3f) raw=(%.3f %.3f %.3f) shown=(%.3f %.3f %.3f)\n",
        cls.realtime, s->time, number, chase, h->period, h->render_time,
        cl_player_lerp_max_delay->value, p->origin[0], p->origin[1], p->origin[2],
        s->origin[0], s->origin[1], s->origin[2], r->origin[0], r->origin[1], r->origin[2]);
    if (++count == 2048)
        Com_Printf("RPL: capture limit reached; set cl_player_lerp_debug 0 to rearm.\n");
}

static bool remote_chase_enabled(void)
{
    return CL_ServerTiming_Div() > 1 && !Q2PROX_DemoVisualActive()
        && !cl_nolerp->integer && cl.clientNum >= 0
        && cl.frame.clientNum != cl.clientNum;
}

static void remote_chase_observe(void)
{
    if (!remote_chase_enabled()) {
        remote_chase.poses_count = 0;
        return;
    }
    const player_state_t *ps = &cl.frame.ps, *old = &cl.oldframe.ps;
    const centity_t *ent = &cl_entities[cl.frame.clientNum + 1];
    rpl_sample_t sample = { .time = cl.servertime };
    VectorScale(ps->pmove.origin, 0.125f, sample.origin);
    VectorCopy(ps->viewangles, sample.angles);
    bool teleport = (ent->current.event == EV_PLAYER_TELEPORT
                     || ent->current.event == EV_OTHER_TELEPORT);
#if USE_FPS
    teleport = teleport && ent->event_frame == cl.frame.number;
#endif
    bool reset = !remote_chase.poses_count || !cl.oldframe.valid
        || remote_chase_pov != cl.frame.clientNum
        || remote_chase_epoch != CL_ServerTiming_Epoch()
        || !CL_ServerTiming_PairOnOneClock()
        || remote_chase.nominal != CL_ServerTiming_NominalIntervalMs()
        || ps->pmove.pm_type != old->pmove.pm_type || teleport
        || ((!cl.csr.extended) && ((ps->pmove.pm_flags ^ old->pmove.pm_flags) & PMF_TELEPORT_BIT))
        || (cl.csr.extended && ((ps->rdflags ^ old->rdflags) & RDF_TELEPORT_BIT))
        || abs(ps->pmove.origin[0] - old->pmove.origin[0]) > 256 * 8
        || abs(ps->pmove.origin[1] - old->pmove.origin[1]) > 256 * 8
        || abs(ps->pmove.origin[2] - old->pmove.origin[2]) > 256 * 8;
    if (reset) RPL_Reset(&remote_chase, &sample, CL_ServerTiming_NominalIntervalMs());
    else RPL_Push(&remote_chase, &sample);
    remote_chase_pov = cl.frame.clientNum;
    remote_chase_epoch = CL_ServerTiming_Epoch();
}

/* The rider and the visible platform share a presentation clock. Only the
 * vertical displacement of the supporting brush is delayed. Keep the local
 * player's own motion, including jumps, on the ordinary prediction path. */
static struct {
    rpl_history_t motion;
    int number, epoch, frame;
    bool visible;
    float z;
} lift_ride;

static void observe_lift_ride(const centity_t *ent, const centity_state_t *s)
{
    if (s->solid != PACKED_BSP || s->number != CL_PredictedGroundBrush()
        || CL_ServerTiming_Div() <= 1 || cls.demo.playback || cl_nolerp->integer)
        return;

    bool moved = s->origin[2] != ent->current.origin[2];
    if (!moved && (!lift_ride.motion.poses_count || lift_ride.number != s->number))
        return;

    float nominal = CL_ServerTiming_NominalIntervalMs();
    rpl_sample_t sample = { .time = cl.servertime };
    sample.origin[2] = s->origin[2];
    bool reset = lift_ride.number != s->number || !lift_ride.motion.poses_count
        || lift_ride.epoch != CL_ServerTiming_Epoch() || !cl.oldframe.valid
        || lift_ride.frame != cl.oldframe.number || ent->serverframe != cl.oldframe.number
        || !CL_ServerTiming_PairOnOneClock() || lift_ride.motion.nominal != nominal
        || ent->current.modelindex != s->modelindex
        || fabsf(s->origin[2] - ent->current.origin[2]) > 128;
    if (reset) {
        RPL_Reset(&lift_ride.motion, &sample, nominal);
        lift_ride.number = s->number;
        lift_ride.epoch = CL_ServerTiming_Epoch();
    } else {
        RPL_Push(&lift_ride.motion, &sample);
    }
    lift_ride.frame = cl.frame.number;
}

static void render_lift_ride(const player_state_t *ps)
{
    lift_ride.visible = false;
    int number = CL_PredictedGroundBrush();
    if (!number || number != lift_ride.number || !lift_ride.motion.poses_count
        || CL_ServerTiming_Div() <= 1 || cl_nolerp->integer
        || Q2PROX_DemoVisualActive() || !(ps->pmove.pm_flags & PMF_ON_GROUND)
        || ps->pmove.pm_type != PM_NORMAL)
        return;

    const centity_t *ent = &cl_entities[number];
    if (lift_ride.frame != cl.frame.number || ent->serverframe != cl.frame.number
        || ent->current.solid != PACKED_BSP
        || ent->current.origin[0] != ent->prev.origin[0]
        || ent->current.origin[1] != ent->prev.origin[1]
        || !VectorCompare(ent->current.angles, ent->prev.angles))
        return;

    rpl_result_t pose;
    RPL_Render(&lift_ride.motion, cl.time, cls.realtime, 0, 100,
               sv_paused->integer != 0, &pose);
    if (pose.origin[2] == ent->current.origin[2] && ent->current.origin[2] == ent->prev.origin[2]) {
        lift_ride.motion.poses_count = 0;
        return;
    }
    lift_ride.visible = true;
    lift_ride.z = pose.origin[2];
    cl.refdef.vieworg[2] = cl.predicted_origin[2] + lift_ride.z - ent->current.origin[2];
}

static void g32_debug_bmodel_update(const centity_t *ent, const centity_state_t *state,
                                    const vec_t *origin)
{
    static cvar_t *g32dbg;
    if (!g32dbg)
        g32dbg = Cvar_FindVar("sys_game32_bridge_debug");
    if (!g32_bridge_active() || !g32dbg || !g32dbg->integer)
        return;
    if (state->solid != PACKED_BSP)
        return;

    float dz = origin[2] - ent->prev.origin[2];
    if (fabsf(dz) < 1.0f)
        return;

    Com_Printf("[g32 bmodel] fr=%d ent=%d model=%d org=(%.1f %.1f %.1f) prev=(%.1f %.1f %.1f) dz=%.1f\n",
               cl.frame.number, state->number, state->modelindex,
               origin[0], origin[1], origin[2],
               ent->prev.origin[0], ent->prev.origin[1], ent->prev.origin[2],
               dz);
}

static void parse_entity_update(const centity_state_t *state)
{
    centity_t *ent = &cl_entities[state->number];
    const vec_t *origin;
    vec3_t origin_v;

    // if entity is solid, decode mins/maxs and add to the list
    if (state->solid && state->number != cl.frame.clientNum + 1
        && cl.numSolidEntities < MAX_PACKET_ENTITIES)
        cl.solidEntities[cl.numSolidEntities++] = ent;

    if (state->solid && state->solid != PACKED_BSP) {
        // encoded bbox
        if (cl.csr.extended)
            MSG_UnpackSolid32_Ver2(state->solid, ent->mins, ent->maxs);
        else if (cl.esFlags & MSG_ES_LONGSOLID)
            MSG_UnpackSolid32_Ver1(state->solid, ent->mins, ent->maxs);
        else
            MSG_UnpackSolid16(state->solid, ent->mins, ent->maxs);
        ent->radius = Distance(ent->maxs, ent->mins) * 0.5f;
    } else {
        VectorClear(ent->mins);
        VectorClear(ent->maxs);
        ent->radius = 0;
    }

    // work around Q2PRO server bandwidth optimization
    if (entity_is_optimized(state)) {
        VectorScale(cl.frame.ps.pmove.origin, 0.125f, origin_v);
        origin = origin_v;
    } else {
        origin = state->origin;
    }

    /* Q2PRO-X 1.6 Player Contact Effects — maintain this slot's identity
     * generation using EXACTLY the discontinuity tests the engine itself
     * applies below (model change, teleport event, >512 wu jump, absence from
     * the previous received frame).  Runs BEFORE `ent->current = *state` so it
     * can still compare the old state against the new one; it invents no new
     * heuristic and does nothing at all when the layer is off. */
    CL_AVFX_Contact_NoteEntityUpdate(state->number, state, entity_is_new(ent));

    remote_player_observe(ent, state);
    observe_lift_ride(ent, state);

    if (entity_is_new(ent)) {
        // wasn't in last update, so initialize some things
        entity_update_new(ent, state, origin);
        Ghost_TryHandoff(ent, state);  // deactivate matching ghost rocket if any
    } else {
        entity_update_old(ent, state, origin);
    }

    g32_debug_bmodel_update(ent, state, origin);

    ent->prev_serverframe = ent->serverframe;   /* Beta12.1: consecutive-pair test */
    ent->serverframe = cl.frame.number;
    ent->current = *state;

    // work around Q2PRO server bandwidth optimization
    if (entity_is_optimized(state)) {
        Com_PlayerToEntityState(&cl.frame.ps, &ent->current.s);
    }
}

// an entity has just been parsed that has an event value
static void parse_entity_event(int number)
{
    const centity_t *cent = &cl_entities[number];

    if (CL_FRAMESYNC) {
        // EF_TELEPORTER acts like an event, but is not cleared each frame
        if (cent->current.effects & EF_TELEPORTER)
            CL_TeleporterParticles(cent->current.origin);

        if (cent->current.morefx & EFX_TELEPORTER2)
            CL_TeleporterParticles2(cent->current.origin);

        if (cent->current.morefx & EFX_BARREL_EXPLODING)
            CL_BarrelExplodingParticles(cent->current.origin);
    }

#if USE_FPS
    if (cent->event_frame != cl.frame.number)
        return;
#endif

    switch (cent->current.event) {
    case EV_ITEM_RESPAWN:
        S_StartSound(NULL, number, CHAN_WEAPON, S_RegisterSound("items/respawn1.wav"), 1, ATTN_IDLE, 0);
        CL_ItemRespawnParticles(cent->current.origin);
        break;
    case EV_PLAYER_TELEPORT:
        S_StartSound(NULL, number, CHAN_WEAPON, S_RegisterSound("misc/tele1.wav"), 1, ATTN_IDLE, 0);
        CL_TeleportParticles(cent->current.origin);
        break;
    case EV_FOOTSTEP:
        if (cl_footsteps->integer)
            CL_PlayFootstepSfx(-1, number, 1.0f, ATTN_NORM);
        break;
    case EV_OTHER_FOOTSTEP:
        if (cl.csr.extended && cl_footsteps->integer)
            CL_PlayFootstepSfx(-1, number, 0.5f, ATTN_IDLE);
        break;
    case EV_LADDER_STEP:
        if (cl.csr.extended && cl_footsteps->integer)
            CL_PlayFootstepSfx(FOOTSTEP_ID_LADDER, number, 0.5f, ATTN_IDLE);
        break;
    case EV_FALLSHORT:
        if (!PredictPlayer_SuppressEntityEvent(number, EV_FALLSHORT))
            S_StartSound(NULL, number, CHAN_AUTO, S_RegisterSound("player/land1.wav"), 1, ATTN_NORM, 0);
        break;
    case EV_FALL:
        if (!PredictPlayer_SuppressEntityEvent(number, EV_FALL))
            S_StartSound(NULL, number, CHAN_AUTO, S_RegisterSound("*fall2.wav"), 1, ATTN_NORM, 0);
        break;
    case EV_FALLFAR:
        if (!PredictPlayer_SuppressEntityEvent(number, EV_FALLFAR))
            S_StartSound(NULL, number, CHAN_AUTO, S_RegisterSound("*fall1.wav"), 1, ATTN_NORM, 0);
        break;
    }
}

static void set_active_state(void)
{
    cls.state = ca_active;

    /* First valid server frame: the world is ready.  This only arms AVFX; the
     * client frame owner performs CPU/GPU activation before the first normal
     * gameplay screen update, outside packet parsing. */
    CL_AVFX_MapReady();

    /* The first valid frame is the sole definition of "played". Handshakes,
     * browser clicks and failed attempts never reach this seam. */
    RH_ObserveActiveSession(cls.demo.playback,
                            !cls.demo.playback &&
                                (NET_IsLocalAddress(&cls.serverAddress) ||
                                 sv_running->integer),
                            &cls.serverAddress, cl.gamedir);

    cl.serverdelta = Q_align_down(cl.frame.number, CL_FRAMEDIV);
    cl.time = cl.servertime = 0; // set time, needed for demos
#if USE_FPS
    cl.keytime = cl.keyservertime = 0;
    cl.keyframe = cl.frame; // initialize keyframe to make sure it's valid
#endif

    // initialize oldframe so lerping doesn't hurt anything
    cl.oldframe.valid = false;
    cl.oldframe.ps = cl.frame.ps;
#if USE_FPS
    cl.oldkeyframe.valid = false;
    cl.oldkeyframe.ps = cl.keyframe.ps;
#endif

    cl.frameflags = 0;
    cl.initialSeq = cls.netchan.outgoing_sequence;

    if (cls.demo.playback) {
        // init some demo things
        CL_FirstDemoFrame();
    } else {
        // set initial cl.predicted_origin and cl.predicted_angles
        VectorScale(cl.frame.ps.pmove.origin, 0.125f, cl.predicted_origin);
        VectorScale(cl.frame.ps.pmove.velocity, 0.125f, cl.predicted_velocity);
        if (cl.frame.ps.pmove.pm_type < PM_DEAD &&
            cls.serverProtocol > PROTOCOL_VERSION_DEFAULT) {
            // enhanced servers don't send viewangles
            CL_PredictAngles();
        } else {
            // just use what server provided
            VectorCopy(cl.frame.ps.viewangles, cl.predicted_angles);
        }
    }

    SCR_EndLoadingPlaque();     // get rid of loading plaque
    SCR_LagClear();
    Con_Close(false);           // get rid of connection screen

    CL_CheckForPause();

    CL_UpdateFrameTimes();

    IN_Activate();

    if (!cls.demo.playback) {
        EXEC_TRIGGER(cl_beginmapcmd);
        Cmd_ExecTrigger("#cl_enterlevel");
        VC_OnServerActive();
    }
}

static void
check_player_lerp(server_frame_t *oldframe, server_frame_t *frame, int framediv)
{
    player_state_t *ps, *ops;
    const centity_t *ent;
    int oldnum;

    // find states to interpolate between
    ps = &frame->ps;
    ops = &oldframe->ps;

    // no lerping if previous frame was dropped or invalid
    if (!oldframe->valid)
        goto dup;

    oldnum = frame->number - framediv;
    if (oldframe->number != oldnum)
        goto dup;

    // no lerping if player entity was teleported (origin check)
    if (abs(ops->pmove.origin[0] - ps->pmove.origin[0]) > 256 * 8 ||
        abs(ops->pmove.origin[1] - ps->pmove.origin[1]) > 256 * 8 ||
        abs(ops->pmove.origin[2] - ps->pmove.origin[2]) > 256 * 8) {
        goto dup;
    }

    // no lerping if player entity was teleported (event check)
    ent = &cl_entities[frame->clientNum + 1];
    if (ent->serverframe > oldnum &&
        ent->serverframe <= frame->number &&
#if USE_FPS
        ent->event_frame > oldnum &&
        ent->event_frame <= frame->number &&
#endif
        (ent->current.event == EV_PLAYER_TELEPORT
         || ent->current.event == EV_OTHER_TELEPORT)) {
        goto dup;
    }

    // no lerping if teleport bit was flipped
    if (!cl.csr.extended && (ops->pmove.pm_flags ^ ps->pmove.pm_flags) & PMF_TELEPORT_BIT)
        goto dup;

    if (cl.csr.extended && (ops->rdflags ^ ps->rdflags) & RDF_TELEPORT_BIT)
        goto dup;

    // no lerping if POV number changed
    if (oldframe->clientNum != frame->clientNum)
        goto dup;

    // developer option
    if (cl_nolerp->integer == 1)
        goto dup;

    return;

dup:
    // duplicate the current state so lerping doesn't hurt anything
    *ops = *ps;
}

/*
==================
CL_DeltaFrame

A valid frame has been parsed.
==================
*/
static unsigned q2px_frame_arrival_ms;

void CL_DeltaFrame(void)
{
    centity_t           *ent;
    int                 i, j;
    int                 prevstate = cls.state;

    // getting a valid frame message ends the connection process
    if (cls.state == ca_precached)
        set_active_state();

    /* One player state per server frame is what the reconstructed bob
     * accumulator is stepped by, so this must run exactly here. */
    Q2PX_ViewSway_Observe();

    /* When the last server frame actually arrived.  The camera trace
     * needs it to tell a jerk that belongs to the network from one that
     * belongs to the view. */
    q2px_frame_arrival_ms = cls.realtime;

    // set server time: legacy or exact-v1 clock, one owner (Beta12.1)
    CL_ServerTiming_AcceptFrame();

    // rebuild the list of solid entities for this frame
    cl.numSolidEntities = 0;

    // initialize position of the player's own entity from playerstate.
    // this is needed in situations when player entity is invisible, but
    // server sends an effect referencing it's origin (such as MZ_LOGIN, etc)
    ent = &cl_entities[cl.frame.clientNum + 1];
    Com_PlayerToEntityState(&cl.frame.ps, &ent->current.s);

    // set current and prev, unpack solid, etc
    for (i = 0; i < cl.frame.numEntities; i++) {
        j = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        parse_entity_update(&cl.entityStates[j]);
    }

    // fire events. due to footstep tracing this must be after updating entities.
    for (i = 0; i < cl.frame.numEntities; i++) {
        j = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        parse_entity_event(cl.entityStates[j].number);
    }

    if (cls.demo.recording && !cls.demo.paused && !cls.demo.seeking && CL_FRAMESYNC) {
        CL_EmitDemoFrame();
    }

    if (prevstate == ca_precached)
        CL_GTV_Resume();
    else
        CL_GTV_EmitFrame();

    if (cls.demo.playback) {
        // this delta has nothing to do with local viewangles,
        // clear it to avoid interfering with demo freelook hack
        VectorClear(cl.frame.ps.pmove.delta_angles);
    }

    if (cl.oldframe.ps.pmove.pm_type != cl.frame.ps.pmove.pm_type) {
        IN_Activate();
    }

    remote_chase_observe();
    check_player_lerp(&cl.oldframe, &cl.frame, 1);

#if USE_FPS
    if (CL_FRAMESYNC)
        check_player_lerp(&cl.oldkeyframe, &cl.keyframe, cl.frametime.div);
#endif

    CL_CheckPredictionError();

    SCR_SetCrosshairColor();

    // Q2PRO-X own-hit classifier is fed earlier, in CL_ParseFrame (right
    // after `cl.frame = frame`), so same-message blood/ordinary-armor
    // visuals see current local player evidence. See main.c for details.
}

#if USE_DEBUG
// for debugging problems when out-of-date entity origin is referenced
void CL_CheckEntityPresent(int entnum, const char *what)
{
    const centity_t *e;

    if (entnum == cl.frame.clientNum + 1) {
        return; // player entity = current
    }

    e = &cl_entities[entnum];
    if (e->serverframe == cl.frame.number) {
        return; // current
    }

    if (e->serverframe) {
        Com_LPrintf(PRINT_DEVELOPER,
                    "SERVER BUG: %s on entity %d last seen %d frames ago\n",
                    what, entnum, cl.frame.number - e->serverframe);
    } else {
        Com_LPrintf(PRINT_DEVELOPER,
                    "SERVER BUG: %s on entity %d never seen before\n",
                    what, entnum);
    }
}
#endif


/*
==========================================================================

INTERPOLATE BETWEEN FRAMES TO GET RENDERING PARAMS

==========================================================================
*/

static float lerp_entity_alpha(const centity_t *ent)
{
    float prev = ent->prev.alpha;
    float curr = ent->current.alpha;

    // no lerping from/to default alpha
    if (prev && curr)
        return prev + cl.lerpfrac * (curr - prev);

    return curr ? curr : 1.0f;
}

/*
===============
CL_AddPacketEntities

===============
*/
static void CL_AddPacketEntities(void)
{
    entity_t                ent;
    const centity_state_t   *s1;
    float                   autorotate, autobob;
    int                     i;
    int                     pnum;
    centity_t               *cent;
    int                     autoanim;
    const clientinfo_t      *ci;
    unsigned int            effects, renderfx;
    bool                    has_alpha, has_trail;
    float                   custom_alpha;
    uint64_t                custom_flags;

    /* Q2PRO-X 2026-04-26 perf-debug: roll vis_items per-frame counters
     * before the entity loop fires.  See `vis_perf` console command. */
    VI_FrameBegin();

    /* Q2PRO-X 1.4 SP Mutators P2M-A — reset per-frame counters and
     * detect map change (regenerate session seed when seed==0).
     * Cheap when feature disabled. */
    {
        extern void Q2PROX_MonsterVariants_FrameBegin(void);
        Q2PROX_MonsterVariants_FrameBegin();
    }

    // bonus items rotate at a fixed rate
    autorotate = anglemod(cl.time * 0.1f);

    // brush models can auto animate their frames
    autoanim = cl.time / 500;

    autobob = 5 * sinf(cl.time / 400.0f);

    memset(&ent, 0, sizeof(ent));

    // Update team/duel tracking before entity processing.
    VI_UpdateTeamSource();
    VI_UpdateDuelTracker();

    for (pnum = 0; pnum < cl.frame.numEntities; pnum++) {
        i = (cl.frame.firstEntity + pnum) & PARSE_ENTITIES_MASK;
        s1 = &cl.entityStates[i];

        cent = &cl_entities[s1->number];

        rpl_result_t remote_pose;
        bool remote_pose_valid = false;

        /* Q2PRO-X 1.6 Player Contact Effects — the wound owner is stamped on
         * the physical base draw ONLY (below, around its V_AddEntity); a
         * generic stamp here was inherited by every clone (Codex 2026-08-29 1.4). */
        ent.q2prox_contact_entnum = 0;

        has_trail = false;

        effects = s1->effects;
        renderfx = s1->renderfx;

        // set frame
        if (effects & EF_ANIM01)
            ent.frame = autoanim & 1;
        else if (effects & EF_ANIM23)
            ent.frame = 2 + (autoanim & 1);
        else if (effects & EF_ANIM_ALL)
            ent.frame = autoanim;
        else if (effects & EF_ANIM_ALLFAST)
            ent.frame = cl.time / 100;
        else
            ent.frame = s1->frame;

        // quad and pent can do different things on client
        if (effects & EF_PENT) {
            effects &= ~EF_PENT;
            effects |= EF_COLOR_SHELL;
            renderfx |= RF_SHELL_RED;
        }

        if (effects & EF_QUAD) {
            effects &= ~EF_QUAD;
            effects |= EF_COLOR_SHELL;
            renderfx |= RF_SHELL_BLUE;
        }

        if (effects & EF_DOUBLE) {
            effects &= ~EF_DOUBLE;
            effects |= EF_COLOR_SHELL;
            renderfx |= RF_SHELL_DOUBLE;
        }

        if (effects & EF_HALF_DAMAGE) {
            effects &= ~EF_HALF_DAMAGE;
            effects |= EF_COLOR_SHELL;
            renderfx |= RF_SHELL_HALF_DAM;
        }

        if (s1->morefx & EFX_DUALFIRE) {
            effects |= EF_COLOR_SHELL;
            renderfx |= RF_SHELL_LITE_GREEN;
        }

        // optionally remove the glowing effect
        if ((cl_esports_mode == ESPORTS_MAXIMUM || cl_noglow->integer) && !(renderfx & RF_BEAM))
            renderfx &= ~RF_GLOW;

        ent.oldframe = cent->prev.frame;
        ent.backlerp = 1.0f - cl.lerpfrac;

        if (renderfx & RF_BEAM) {
            // interpolate start and end points for beams
            LerpVector(cent->prev.origin, cent->current.origin,
                       cl.lerpfrac, ent.origin);
            LerpVector(cent->prev.old_origin, cent->current.old_origin,
                       cl.lerpfrac, ent.oldorigin);
        } else {
            if (s1->number == cl.frame.clientNum + 1) {
                // use predicted origin
                VectorCopy(cl.playerEntityOrigin, ent.origin);
                VectorCopy(cl.playerEntityOrigin, ent.oldorigin);
            } else {
                /* Q2PRO-X 1.5 Network God — Jitter Shield.  A REMOTE player
                 * only, resolved from two already accepted authoritative
                 * frames at a presentation time BEHIND the newest one.  It
                 * never extrapolates and never touches the local player,
                 * collision, traces or any gameplay authority; when it
                 * declines, the accepted interpolation below runs unchanged. */
                /* Q2PRO-X 1.5 Network God — Jitter Shield as a PRESENTATION
                 * SHIFT of the accepted interpolation, never a second
                 * resolver: `frac` simply retreats by the shield's delay, so
                 * the motion is exactly as smooth as the engine's own and can
                 * never step or vanish mid-move (PO 2026-08-02).  The shift
                 * crossfades in and out so engaging it is invisible too.
                 * The local player, collision, traces and the wire path are
                 * untouched. */
                float ng_shift = CL_NetworkGod_JitterLerpShift();
                float frac;

                if (ng_shift > 0.0f) {
                    cent->ng_blend += (1.0f - cent->ng_blend) * 0.25f;
                    if (cent->ng_blend > 0.999f) cent->ng_blend = 1.0f;
                } else {
                    cent->ng_blend -= cent->ng_blend * 0.25f;
                    if (cent->ng_blend < 0.001f) cent->ng_blend = 0.0f;
                }
                cent->ng_shielded = false;      /* angles follow the states */
                frac = cl.lerpfrac - ng_shift * cent->ng_blend;
                frac = Q_clipf(frac, 0.0f, 1.0f);
                LerpVector(cent->prev.origin, cent->current.origin,
                           frac, ent.origin);
                if (lift_ride.visible && s1->number == lift_ride.number)
                    ent.origin[2] = lift_ride.z;
                if (remote_player_lerp_enabled(s1)) {
                    rpl_history_t *h = &remote_players[s1->number - 1].motion;
                    if (h->poses_count) {
                        RPL_Render(h, cl.time, cls.realtime,
                                   ng_shift * cent->ng_blend * h->nominal,
                                   cl_player_lerp_max_delay->value,
                                   sv_paused->integer != 0, &remote_pose);
                        VectorCopy(remote_pose.origin, ent.origin);
                        remote_player_trace(s1->number, false, h, &remote_pose);
                        remote_pose_valid = true;
                    }
                }
                VectorCopy(ent.origin, ent.oldorigin);
            }
#if USE_FPS
            // run alias model animation
            if (cent->prev_frame != s1->frame) {
                int delta = cl.time - cent->anim_start;
                float frac;

                if (delta > BASE_FRAMETIME) {
                    cent->prev_frame = s1->frame;
                    frac = 1;
                } else if (delta > 0) {
                    frac = delta * BASE_1_FRAMETIME;
                } else {
                    frac = 0;
                }

                ent.oldframe = cent->prev_frame;
                ent.backlerp = 1.0f - frac;
            }
#endif
        }

        if (remote_pose_valid && !(effects & (EF_ANIM01 | EF_ANIM23 | EF_ANIM_ALL | EF_ANIM_ALLFAST))) {
            ent.frame = remote_pose.frame;
            ent.oldframe = remote_pose.oldframe;
            ent.backlerp = remote_pose.backlerp;
        }

        if (effects & EF_BOB && !cl_nobob->integer) {
            ent.origin[2] += autobob;
            ent.oldorigin[2] += autobob;
        }

        if (!cl_gibs->integer) {
            if (effects & EF_GIB && !(cl.csr.extended && effects & EF_ROCKET))
                goto skip;
            if (effects & EF_GREENGIB)
                goto skip;
        }

        // Suppress real rocket / hyperblaster bolt entity while a ghost
        // covers it visually.
        //
        // Round 2 (MD/specifications/undated/tz_beta_097_hb_and_anim_followup.md): the HB half of
        // this gate used to be `effects & EF_HYPERBLASTER`, which missed
        // about half of vanilla player hyperblaster bolts — the server
        // only sets EF_HYPERBLASTER on fire frames 6 and 9, the rest of
        // the firing loop goes out with effects == 0 but the same laser
        // projectile model. The round-1 fix was therefore blind to most
        // of our own stream and produced visible parallel bolt lines.
        //
        // Part A2: multiplayer-safe classifier-based gate. Both rocket
        // and HB suppression now require a strict local-ownership
        // candidate check BEFORE calling Ghost_ShouldSuppress():
        //
        // - rockets: Ghost_IsLocalRocketCandidate() requires recent
        //   local fire + spatial proximity to one of our ghosts.
        //   Foreign rockets that don't pass are never suppressed.
        //
        // - HB: Ghost_IsHBServerCandidate() requires laser-model +
        //   recent local burst + spatial corridor (unchanged from
        //   accepted Round 2 Epsilon architecture).
        bool wfx_is_projectile = (effects & (EF_ROCKET | EF_BLASTER |
                                             EF_HYPERBLASTER | EF_GRENADE |
                                             EF_BFG)) != 0;
        bool wfx_is_own_projectile = false;
        {
            bool rocket_candidate = (effects & EF_ROCKET) &&
                                    Ghost_IsLocalRocketCandidate(s1->number, ent.origin);
            bool hb_candidate     = Ghost_IsHBServerCandidate(s1, ent.origin);
            wfx_is_own_projectile = rocket_candidate || hb_candidate;
            if (effects & EF_ROCKET)
                RocketDiag_Log("SERVER_ROCKET", "ent=%d model=%d candidate=%d pos=%.3f,%.3f,%.3f raw=%.3f,%.3f,%.3f loop=%d",
                    s1->number, s1->modelindex, rocket_candidate, ROCKET_DIAG_XYZ(ent.origin),
                    ROCKET_DIAG_XYZ(s1->origin), s1->sound);
            /* cl_predict_debug 3: verbose classifier diagnostics for
             * projectile suppression. Shows every entity that reaches
             * the suppress gate, whether it was classified as ours,
             * and whether it was actually suppressed. */
            if (cl_predict_debug && cl_predict_debug->integer >= 3) {
                bool is_projectile = (effects & EF_ROCKET) ||
                                     s1->modelindex > 0;
                if (is_projectile && (rocket_candidate || hb_candidate ||
                    (effects & EF_ROCKET))) {
                    bool suppressed = (rocket_candidate || hb_candidate) &&
                        Ghost_ShouldSuppress(s1->number, effects, ent.origin);
                    Com_Printf("SUPPRESS: ent=%d model=%d eff=0x%x hb_cand=%d rk_cand=%d supp=%d pos=(%.0f %.0f %.0f)\n",
                               s1->number, s1->modelindex, effects,
                               hb_candidate, rocket_candidate, suppressed,
                               ent.origin[0], ent.origin[1], ent.origin[2]);
                }
            }
            if (wfx_is_own_projectile) {
                /* Q2PRO-X weapon parts visibility — component-aware
                 * suppression for own-projectile server copies.
                 * SUPPRESS = predicted drew it (legacy dedup).
                 * HIDE     = user hid own-server projectile.
                 * DRAW     = predicted hidden by WFX → let server through,
                 *            but fall through the rest of rendering without
                 *            invoking the legacy Ghost_ShouldSuppress skip. */
                switch (WFX_DecideServerOwn(WFX_C_PROJECTILE)) {
                case WFX_SERVER_SUPPRESS:
                    if (Ghost_ShouldSuppress(s1->number, effects, ent.origin)) {
                        if (effects & EF_ROCKET) RocketDiag_Log("SERVER_ROCKET_SKIP", "ent=%d reason=ghost", s1->number);
                        goto skip;
                    }
                    break;
                case WFX_SERVER_HIDE:
                    if (effects & EF_ROCKET) RocketDiag_Log("SERVER_ROCKET_SKIP", "ent=%d reason=own-visibility", s1->number);
                    goto skip;
                case WFX_SERVER_DRAW:
                    break;
                }
            } else if (wfx_is_projectile) {
                /* Foreign / other-source projectile — gate the model. */
                if (!WFX_Visible(WFX_SRC_OTHER, WFX_C_PROJECTILE)) {
                    if (effects & EF_ROCKET) RocketDiag_Log("SERVER_ROCKET_SKIP", "ent=%d reason=other-visibility", s1->number);
                    goto skip;
                }
            }
        }

        // create a new entity

        if (cl.csr.extended) {
            if (renderfx & RF_FLARE) {
                if (!cl_flares->integer)
                    goto skip;
                float fade_start = s1->modelindex2;
                float fade_end = s1->modelindex3;
                float d = Distance(cl.refdef.vieworg, ent.origin);
                if (d < fade_start)
                    goto skip;
                if (d > fade_end)
                    ent.alpha = 1;
                else
                    ent.alpha = (d - fade_start) / (fade_end - fade_start);
                ent.skin = 0;
                if (renderfx & RF_CUSTOMSKIN && (unsigned)s1->frame < cl.csr.max_images)
                    ent.skin = cl.image_precache[s1->frame];
                if (!ent.skin)
                    ent.skin = cl_img_flare;
                ent.scale = s1->scale ? s1->scale : 1;
                ent.flags = renderfx | RF_TRANSLUCENT;
                if (!s1->skinnum)
                    ent.rgba.u32 = U32_WHITE;
                else
                    ent.rgba.u32 = BigLong(s1->skinnum);
                ent.skinnum = s1->number;
                V_AddEntity(&ent);
                goto skip;
            }

            if (renderfx & RF_CUSTOM_LIGHT) {
                color_t color;
                if (!s1->skinnum)
                    color.u32 = U32_WHITE;
                else
                    color.u32 = BigLong(s1->skinnum);
                V_AddLight(ent.origin, DLIGHT_CUTOFF + s1->frame,
                           color.u8[0] / 255.0f,
                           color.u8[1] / 255.0f,
                           color.u8[2] / 255.0f);
                goto skip;
            }

            if (renderfx & RF_BEAM && s1->modelindex > 1) {
                CL_DrawBeam(ent.oldorigin, ent.origin, cl.model_draw[s1->modelindex]);
                goto skip;
            }
        }

        // tweak the color of beams
        if (renderfx & RF_BEAM) {
            // the four beam colors are encoded in 32 bits of skinnum (hack)
            ent.alpha = 0.30f;
            ent.skinnum = (s1->skinnum >> ((Com_SlowRand() % 4) * 8)) & 0xff;
            ent.model = 0;
        } else {
            // set skin
            if (s1->modelindex == MODELINDEX_PLAYER) {
                // use custom player skin
                ent.skinnum = 0;
                /* Q2PRO-X 2026-05-15 — mod-local skin override may
                 * return a cached `clientinfo_t` for the local
                 * player or for everyone-else; when the master
                 * toggle is off or no override resolves, falls
                 * through to the legacy `cl.clientinfo[slot]`
                 * lookup. */
                extern const clientinfo_t *MSO_EffectiveClientinfo(const centity_state_t *);
                ci = (clientinfo_t *)MSO_EffectiveClientinfo(s1);
                ent.skin = ci->skin;
                ent.model = ci->model;
                if (!ent.skin || !ent.model) {
                    ent.skin = cl.baseclientinfo.skin;
                    ent.model = cl.baseclientinfo.model;
                    ci = &cl.baseclientinfo;
                }
                if (renderfx & RF_USE_DISGUISE) {
                    char buffer[MAX_QPATH];

                    Q_concat(buffer, sizeof(buffer), "players/", ci->model_name, "/disguise.pcx");
                    ent.skin = R_RegisterSkin(buffer);
                }
            } else {
                ent.skinnum = s1->skinnum;
                ent.skin = 0;
                ent.model = cl.model_draw[s1->modelindex];
                if (ent.model == cl_mod_laser || ent.model == cl_mod_dmspot)
                    renderfx |= RF_NOSHADOW;
            }
        }

        // allow skin override for remaster
        if (cl.csr.extended && renderfx & RF_CUSTOMSKIN && (unsigned)s1->skinnum < cl.csr.max_images) {
            ent.skin = cl.image_precache[s1->skinnum];
            ent.skinnum = 0;
        }

        // only used for black hole model right now, FIXME: do better
        if ((renderfx & RF_TRANSLUCENT) && !(renderfx & RF_BEAM))
            ent.alpha = 0.70f;

        // render effects (fullbright, translucent, etc)
        if (effects & EF_COLOR_SHELL)
            ent.flags = 0;  // renderfx go on color shell entity
        else
            ent.flags = renderfx;

        // calculate angles
        if (effects & EF_ROTATE) {  // some bonus items auto-rotate
            ent.angles[0] = 0;
            ent.angles[1] = autorotate;
            ent.angles[2] = 0;
        } else if (effects & EF_SPINNINGLIGHTS) {
            vec3_t forward;
            vec3_t start;

            ent.angles[0] = 0;
            ent.angles[1] = anglemod(cl.time / 2) + s1->angles[1];
            ent.angles[2] = 180;

            AngleVectors(ent.angles, forward, NULL, NULL);
            VectorMA(ent.origin, 64, forward, start);
            V_AddLight(start, 100, 1, 0, 0);
        } else if (s1->number == cl.frame.clientNum + 1) {
            VectorCopy(cl.playerEntityAngles, ent.angles);      // use predicted angles
        } else { // interpolate angles
            /* Q2PRO-X 1.5 Jitter Shield: the SAME presentation shift the
             * origin used, so a model can never face one instant while
             * standing at another (PO 2026-08-02). */
            float ng_frac = cl.lerpfrac -
                            CL_NetworkGod_JitterLerpShift() * cent->ng_blend;
            ng_frac = Q_clipf(ng_frac, 0.0f, 1.0f);
            LerpAngles(cent->prev.angles, cent->current.angles,
                       ng_frac, ent.angles);
            if (remote_pose_valid)
                VectorCopy(remote_pose.angles, ent.angles);
            // mimic original ref_gl "leaning" bug (uuugly!)
            if (s1->modelindex == MODELINDEX_PLAYER && cl_rollhack->integer)
                ent.angles[ROLL] = -ent.angles[ROLL];
        }

        if (s1->morefx & EFX_FLASHLIGHT) {
            vec3_t forward, start, end;
            trace_t trace;
            const int mask = CONTENTS_SOLID | CONTENTS_MONSTER | CONTENTS_PLAYER;

            if (s1->number == cl.frame.clientNum + 1) {
                VectorMA(cl.refdef.vieworg, 256, cl.v_forward, end);
                VectorCopy(cl.refdef.vieworg, start);
            } else {
                AngleVectors(ent.angles, forward, NULL, NULL);
                VectorMA(ent.origin, 256, forward, end);
                VectorCopy(ent.origin, start);
            }

            CL_Trace(&trace, start, end, vec3_origin, vec3_origin, mask);
            LerpVector(start, end, cent->flashlightfrac, end);
            V_AddLight(end, 256, 1, 1, 1);

            // smooth out distance "jumps"
            CL_AdvanceValue(&cent->flashlightfrac, trace.fraction, 1);
        }

        if (s1->morefx & EFX_GRENADE_LIGHT)
            V_AddLight(ent.origin, 100, 1, 1, 0);

        if (s1->number == cl.frame.clientNum + 1 && !cl.thirdPersonView) {
            if (effects & EF_FLAG1)
                V_AddLight(ent.origin, 225, 1.0f, 0.1f, 0.1f);
            else if (effects & EF_FLAG2)
                V_AddLight(ent.origin, 225, 0.1f, 0.1f, 1.0f);
            else if (effects & EF_TAGTRAIL)
                V_AddLight(ent.origin, 225, 1.0f, 1.0f, 0.0f);
            else if (effects & EF_TRACKERTRAIL)
                V_AddLight(ent.origin, 225, -1.0f, -1.0f, -1.0f);
            goto skip;
        }

        // if set to invisible, skip
        if (!s1->modelindex)
            goto skip;

        if (effects & EF_BFG) {
            ent.flags |= RF_TRANSLUCENT;
            ent.alpha = 0.30f;
        }

        if (effects & EF_PLASMA) {
            ent.flags |= RF_TRANSLUCENT;
            ent.alpha = 0.6f;
        }

        if (effects & EF_SPHERETRANS) {
            ent.flags |= RF_TRANSLUCENT;
            if (effects & EF_TRACKERTRAIL)
                ent.alpha = 0.6f;
            else
                ent.alpha = 0.3f;
        }

        // custom alpha overrides any derived value
        custom_alpha = 1.0f;
        custom_flags = 0;
        has_alpha = false;

        if (s1->alpha) {
            custom_alpha = lerp_entity_alpha(cent);
            has_alpha = true;
        }

        if (s1->number == cl.frame.clientNum + 1 && cl.thirdPersonView && cl.thirdPersonAlpha != 1.0f) {
            custom_alpha *= cl.thirdPersonAlpha;
            has_alpha = true;
        }

        if (has_alpha) {
            ent.alpha = custom_alpha;
            if (custom_alpha == 1.0f)
                ent.flags &= ~RF_TRANSLUCENT;
            else
                ent.flags |= RF_TRANSLUCENT;
            custom_flags = ent.flags & RF_TRANSLUCENT;
        }

        // tracker effect is duplicated for linked models
        if (IS_TRACKER(effects)) {
            ent.flags    |= RF_TRACKER;
            custom_flags |= RF_TRACKER;
        }

        ent.scale = s1->scale;

        // Item/weapon scale + highlighting.
        vis_item_class_t vcls = VI_Classify(s1->modelindex);
        ent.bloom_category = s1->modelindex == MODELINDEX_PLAYER
            ? BLOOM_PLAYERS : VI_BloomCategory(vcls);
        if (vcls != VI_NONE) {
            // Apply item/weapon scale before submission.
            float vis_scale = VI_GetItemScale(vcls);
            if (vis_scale != 1.0f) {
                float base = (ent.scale != 0) ? ent.scale : 1.0f;
                ent.cull_scale = base;  // cull at original size
                ent.scale = base * vis_scale;
            }
        }

        /* Q2PRO-X player scale boost. VI_GetPlayerScale returns
         * 1.0 on a live deathmatch server regardless of the cvar,
         * so this branch is a visual-aid no-op online. Active in
         * single-player and during demo playback. Use cull_scale
         * to keep culling honest (frustum-cull at stock size).
         *
         * Anchor-to-feet: the renderer scales around ent.origin,
         * but the player model's origin sits 24 units ABOVE the
         * feet (standing bbox mins[2] = -24). Without compensation
         * a scale > 1 sinks the feet into the floor. Shift origin
         * upward by (scale - 1) * 24 so the feet stay locked to
         * the server-authoritative ground contact, and the model
         * grows upward only (scale < 1 sinks the origin slightly,
         * matching perception that a "smaller" player is also
         * anchored to the same footprint).
         *
         * Corpse exception: if the player entity is in its death
         * animation (baseq2 player model frames FRAME_death101..
         * FRAME_death308 = 178..197), skip the scale boost. A
         * dying / dead body is on the ground, not standing, so
         * the feet-anchor math doesn't apply and a scaled-up
         * corpse fills the screen in an obnoxious way. Corpses
         * always render at stock size. Frame range is baseq2
         * player-model-specific; mods with different frame layouts
         * may miss this detection but at worst fall back to the
         * previous scale-always behaviour, which is survivable. */
        if (s1->modelindex == MODELINDEX_PLAYER) {
            const int PLAYER_DEATH_FRAME_FIRST = 178;   /* FRAME_death101 */
            const int PLAYER_DEATH_FRAME_LAST  = 197;   /* FRAME_death308 */
            bool is_corpse = (s1->frame >= PLAYER_DEATH_FRAME_FIRST &&
                              s1->frame <= PLAYER_DEATH_FRAME_LAST);
            if (!is_corpse) {
                float player_scale = VI_GetPlayerScale();
                if (player_scale != 1.0f) {
                    float base = (ent.scale != 0) ? ent.scale : 1.0f;
                    ent.cull_scale = base;
                    ent.scale = base * player_scale;
                    ent.origin[2]    += (player_scale - 1.0f) * 24.0f;
                    ent.oldorigin[2] += (player_scale - 1.0f) * 24.0f;
                }
            }
        }

        /* Q2PRO-X 1.4 SP Mutators P2M-A — per-entity monster visual
         * variants.  Classifies via configstring prefix, computes a
         * deterministic per-monster scale + tint, applies foot-
         * planted shift using real model bounds via R_GetModelBounds.
         * No-op when feature disabled or entity is not a classified
         * monster.  Highlight copies are submitted later from this final
         * presented entity, so both base and highlight share the same pose. */
        {
            extern void Q2PROX_MonsterVariants_ApplyToEntity(entity_t *ent,
                                                              const centity_state_t *s1);
            Q2PROX_MonsterVariants_ApplyToEntity(&ent, s1);
        }

        /* Renderer-facing semantic marker on the FINAL presented entity.  Local
         * rocket/HB prediction suppresses the server copy before this point, so
         * a reflection consuming this same marker is inherently synchronous
         * with the accepted prediction/handoff path. */
        if (wfx_is_projectile || wfx_is_own_projectile)
            ent.flags |= RF_Q2PX_PROJECTILE;

        ent.item_symbol = 0;
        bool symbol = vcls != VI_NONE && VI_ApplySymbol(&ent,s1->number,s1->modelindex,vcls);
        IJ_Attach(&ent, cent, s1, vcls);    /* Item animation: render-only pose candidate */
        // add to refresh list: the ONE physical base draw owns the wounds.
        ent.q2prox_contact_entnum = CL_Contact_WoundOwnerForBaseDraw(s1->number);
        ent.menu_model_number = s1->number;
        V_AddEntity(&ent);
        ent.menu_model_number = 0;
        ent.item_symbol = 0;
        if (effects & EF_ROCKET)
            RocketDiag_Log("SERVER_ROCKET_DRAW", "ent=%d pos=%.3f,%.3f,%.3f", s1->number, ROCKET_DIAG_XYZ(ent.origin));
        ent.q2prox_contact_entnum = 0;

        // Item/weapon visibility highlighting.
        if (!symbol && vcls != VI_NONE && VI_IsEnabled() && VI_ShouldHighlight(vcls))
            VI_AddHighlightEntity(&ent, vcls);

        // Player visibility highlighting.
        if (s1->modelindex == MODELINDEX_PLAYER && VI_ShouldHighlightPlayer(s1->number))
            VI_AddPlayerHighlight(&ent, s1->number);

        // color shells generate a separate entity for the main model
        if (!symbol && (effects & EF_COLOR_SHELL)) {
            // PMM - at this point, all of the shells have been handled
            // if we're in the rogue pack, set up the custom mixing, otherwise just
            // keep going
            if (!strcmp(fs_game->string, "rogue")) {
                // all of the solo colors are fine.  we need to catch any of the combinations that look bad
                // (double & half) and turn them into the appropriate color, and make double/quad something special
                if (renderfx & RF_SHELL_HALF_DAM) {
                    // ditch the half damage shell if any of red, blue, or double are on
                    if (renderfx & (RF_SHELL_RED | RF_SHELL_BLUE | RF_SHELL_DOUBLE))
                        renderfx &= ~RF_SHELL_HALF_DAM;
                }

                if (renderfx & RF_SHELL_DOUBLE) {
                    // lose the yellow shell if we have a red, blue, or green shell
                    if (renderfx & (RF_SHELL_RED | RF_SHELL_BLUE | RF_SHELL_GREEN))
                        renderfx &= ~RF_SHELL_DOUBLE;
                    // if we have a red shell, turn it to purple by adding blue
                    if (renderfx & RF_SHELL_RED)
                        renderfx |= RF_SHELL_BLUE;
                    // if we have a blue shell (and not a red shell), turn it to cyan by adding green
                    else if (renderfx & RF_SHELL_BLUE) {
                        // go to green if it's on already, otherwise do cyan (flash green)
                        if (renderfx & RF_SHELL_GREEN)
                            renderfx &= ~RF_SHELL_BLUE;
                        else
                            renderfx |= RF_SHELL_GREEN;
                    }
                }
            }
            ent.flags = renderfx | RF_TRANSLUCENT;
            ent.alpha = custom_alpha * 0.30f;
            V_AddEntity(&ent);
        }

        ent.skin = 0;       // never use a custom skin on others
        ent.skinnum = 0;
        ent.flags = custom_flags;
        ent.alpha = custom_alpha;

        // duplicate for linked models
        if (s1->modelindex2) {
            if (s1->modelindex2 == MODELINDEX_PLAYER) {
                // custom weapon
                /* Q2PRO-X 2026-05-15 — weapon model follows the
                 * same override mapping as the body so an
                 * overridden self / others skin also uses the
                 * matching `players/<model>/w_*.md2` attachment.
                 * Fallback to baseclientinfo unchanged. */
                extern const clientinfo_t *MSO_EffectiveClientinfo(const centity_state_t *);
                ci = (clientinfo_t *)MSO_EffectiveClientinfo(s1);
                i = (s1->skinnum >> 8); // 0 is default weapon model
                if (cl.csr.extended)
                    i &= 0xff;
                if (i < 0 || i > cl.numWeaponModels - 1)
                    i = 0;
                ent.model = ci->weaponmodel[i];
                if (!ent.model) {
                    if (i != 0)
                        ent.model = ci->weaponmodel[0];
                    if (!ent.model)
                        ent.model = cl.baseclientinfo.weaponmodel[0];
                }
            } else
                ent.model = cl.model_draw[s1->modelindex2];

            // PMM - check for the defender sphere shell .. make it translucent
            if (!Q_strcasecmp(cl.configstrings[cl.csr.models + s1->modelindex2], "models/items/shell/tris.md2")) {
                ent.alpha = custom_alpha * 0.32f;
                ent.flags = RF_TRANSLUCENT;
            }

            ent.bloom_category = s1->modelindex2 == MODELINDEX_PLAYER
                ? BLOOM_PLAYER_WEAPON : VI_BloomCategory(VI_Classify(s1->modelindex2));
            V_AddEntity(&ent);
            if (s1->modelindex2 == MODELINDEX_PLAYER
             && VI_ShouldHighlightPlayer(s1->number))
                VI_AddPlayerWeaponPartHighlight(&ent, s1->number, i);

            //PGM - make sure these get reset.
            ent.flags = custom_flags;
            ent.alpha = custom_alpha;
        }

        if (s1->modelindex3) {
            ent.model = cl.model_draw[s1->modelindex3];
            V_AddEntity(&ent);
        }

        if (s1->modelindex4) {
            ent.model = cl.model_draw[s1->modelindex4];
            V_AddEntity(&ent);
        }

        if (effects & EF_POWERSCREEN) {
            ent.model = cl_mod_powerscreen;
            ent.oldframe = 0;
            ent.frame = 0;
            ent.flags = RF_TRANSLUCENT;
            ent.alpha = custom_alpha * 0.30f;

            // remaster powerscreen is tiny and needs scaling
            if (cl.need_powerscreen_scale) {
                vec3_t forward, mid, tmp;
                VectorCopy(ent.origin, tmp);
                VectorAvg(cent->mins, cent->maxs, mid);
                VectorAdd(ent.origin, mid, ent.origin);
                AngleVectors(ent.angles, forward, NULL, NULL);
                VectorMA(ent.origin, cent->maxs[0], forward, ent.origin);
                ent.scale = cent->radius * 0.8f;
                ent.flags |= RF_FULLBRIGHT;
                V_AddEntity(&ent);
                VectorCopy(tmp, ent.origin);
            } else {
                ent.flags |= RF_SHELL_GREEN;
                V_AddEntity(&ent);
            }
        }

        if (s1->morefx & EFX_HOLOGRAM)
            CL_HologramParticles(ent.origin);

        // add automatic particle trails
        if (!(effects & EF_TRAIL_MASK))
            goto skip;

        /* Q2PRO-X weapon parts visibility — projectile trails / lights.
         * Trails and dynamic lights attached to projectile families are
         * gated by WFX_TRAIL / WFX_PROJECTILE respectively. Source is
         * OWN_SERVER when the classifier above identified the entity as
         * ours, otherwise OTHER. Legacy cvars (cl_disable_particles,
         * cl_dlight_hacks) continue to apply.
         * Non-projectile trails below (EF_FLAG*, EF_TAGTRAIL,
         * EF_TRACKER, ...) are decorative, not weapon FX — left as-is. */
        wfx_source_t wfx_psrc = wfx_is_own_projectile ? WFX_SRC_OWN_SERVER : WFX_SRC_OTHER;
        bool wfx_trail_ok = WFX_Visible(wfx_psrc, WFX_C_TRAIL);
        bool wfx_plight_ok = WFX_Visible(wfx_psrc, WFX_C_PROJECTILE);

        if (effects & EF_ROCKET) {
            RocketDiag_Log("SERVER_ROCKET_TRAIL", "ent=%d enabled=%d fireball=%d pos=%.3f,%.3f,%.3f", s1->number,
                wfx_trail_ok && !(cl_disable_particles->integer & NOPART_ROCKET_TRAIL),
                !!(cl.csr.extended && effects & EF_GIB), ROCKET_DIAG_XYZ(ent.origin));
            if (cl.csr.extended && effects & EF_GIB) {
                CL_Q2PX_ProjectileParticlesBegin();
                CL_DiminishingTrail(cent, ent.origin, DT_FIREBALL);
                CL_Q2PX_ProjectileParticlesEnd();
                has_trail = true;
            } else if (wfx_trail_ok && !(cl_disable_particles->integer & NOPART_ROCKET_TRAIL)) {
                CL_Q2PX_ProjectileParticlesBegin();
                CL_DiminishingTrail(cent, ent.origin, DT_ROCKET);
                CL_Q2PX_ProjectileParticlesEnd();
                has_trail = true;
            }
            if (wfx_plight_ok) {
                if (cl_dlight_hacks->integer & DLHACK_ROCKET_COLOR)
                    V_AddLight(ent.origin, 200, 1, 0.23f, 0);
                else
                    V_AddLight(ent.origin, 200, 1, 1, 0);
            }
        } else if (effects & EF_BLASTER) {
            if (effects & EF_TRACKER) {
                if (wfx_trail_ok) {
                    CL_Q2PX_ProjectileParticlesBegin();
                    CL_BlasterTrail2(cent, ent.origin);
                    CL_Q2PX_ProjectileParticlesEnd();
                    has_trail = true;
                }
                if (wfx_plight_ok)
                    V_AddLight(ent.origin, 200, 0, 1, 0);
            } else {
                if (wfx_trail_ok && !(cl_disable_particles->integer & NOPART_BLASTER_TRAIL)) {
                    CL_Q2PX_ProjectileParticlesBegin();
                    CL_BlasterTrail(cent, ent.origin);
                    CL_Q2PX_ProjectileParticlesEnd();
                    has_trail = true;
                }
                if (wfx_plight_ok)
                    V_AddLight(ent.origin, 200, 1, 1, 0);
            }
        } else if (effects & EF_HYPERBLASTER) {
            if (wfx_plight_ok) {
                if (effects & EF_TRACKER)
                    V_AddLight(ent.origin, 200, 0, 1, 0);
                else
                    V_AddLight(ent.origin, 200, 1, 1, 0);
            }
        } else if (effects & EF_GIB) {
            CL_DiminishingTrail(cent, ent.origin, DT_GIB);
            has_trail = true;
        } else if (effects & EF_GRENADE) {
            if (wfx_trail_ok && !(cl_disable_particles->integer & NOPART_GRENADE_TRAIL)) {
                CL_Q2PX_ProjectileParticlesBegin();
                CL_DiminishingTrail(cent, ent.origin, DT_GRENADE);
                CL_Q2PX_ProjectileParticlesEnd();
                has_trail = true;
            }
        } else if (effects & EF_FLIES) {
            CL_FlyEffect(cent, ent.origin);
        } else if (effects & EF_BFG) {
            static const uint16_t bfg_lightramp[6] = {300, 400, 600, 300, 150, 75};
            if (effects & EF_ANIM_ALLFAST) {
                if (wfx_trail_ok) {
                    CL_Q2PX_ProjectileParticlesBegin();
                    CL_BfgParticles(&ent);
                    CL_Q2PX_ProjectileParticlesEnd();
                }
                i = 200;
            } else if (cl_smooth_explosions->integer) {
                i = bfg_lightramp[Q_clip(ent.oldframe, 0, 5)] * ent.backlerp +
                    bfg_lightramp[Q_clip(ent.frame,    0, 5)] * (1.0f - ent.backlerp);
            } else {
                i = bfg_lightramp[Q_clip(s1->frame, 0, 5)];
            }
            if (wfx_plight_ok)
                V_AddLight(ent.origin, i, 0, 1, 0);
        } else if (effects & EF_TRAP) {
            ent.origin[2] += 32;
            CL_TrapParticles(cent, ent.origin);
            i = (Com_SlowRand() % 100) + 100;
            V_AddLight(ent.origin, i, 1, 0.8f, 0.1f);
        } else if (effects & EF_FLAG1) {
            CL_FlagTrail(PFAM_FLAG_TRAIL_RED, cent, ent.origin, 242);
            V_AddLight(ent.origin, 225, 1, 0.1f, 0.1f);
            has_trail = true;
        } else if (effects & EF_FLAG2) {
            CL_FlagTrail(PFAM_FLAG_TRAIL_BLUE, cent, ent.origin, 115);
            V_AddLight(ent.origin, 225, 0.1f, 0.1f, 1);
            has_trail = true;
        } else if (effects & EF_TAGTRAIL) {
            CL_TagTrail(cent, ent.origin, 220);
            V_AddLight(ent.origin, 225, 1.0f, 1.0f, 0.0f);
            has_trail = true;
        } else if (effects & EF_TRACKERTRAIL) {
            if (effects & EF_TRACKER) {
                float intensity = 50 + (500 * (sinf(cl.time / 500.0f) + 1.0f));
                V_AddLight(ent.origin, intensity, -1.0f, -1.0f, -1.0f);
            } else {
                CL_Tracker_Shell(cent, ent.origin);
                V_AddLight(ent.origin, 155, -1.0f, -1.0f, -1.0f);
            }
        } else if (effects & EF_TRACKER) {
            CL_TrackerTrail(cent, ent.origin);
            V_AddLight(ent.origin, 200, -1, -1, -1);
            has_trail = true;
        } else if (effects & EF_GREENGIB) {
            CL_DiminishingTrail(cent, ent.origin, DT_GREENGIB);
            has_trail = true;
        } else if (effects & EF_IONRIPPER) {
            CL_IonripperTrail(cent, ent.origin);
            V_AddLight(ent.origin, 100, 1, 0.5f, 0.5f);
            has_trail = true;
        } else if (effects & EF_BLUEHYPERBLASTER) {
            V_AddLight(ent.origin, 200, 0, 0, 1);
        } else if (effects & EF_PLASMA) {
            if (effects & EF_ANIM_ALLFAST) {
                CL_BlasterTrail(cent, ent.origin);
                has_trail = true;
            }
            V_AddLight(ent.origin, 130, 1, 0.5f, 0.5f);
        }

skip:
        if (!has_trail)
            VectorCopy(ent.origin, cent->lerp_origin);
    }
}

static const centity_t *get_player_entity(void)
{
    const centity_t *ent = &cl_entities[cl.frame.clientNum + 1];

    if (ent->serverframe != cl.frame.number)
        return NULL;
    if (!ent->current.modelindex)
        return NULL;

    return ent;
}

static int shell_effect_hack(const centity_t *ent)
{
    int flags = 0;

    if (ent->current.effects & EF_PENT)
        flags |= RF_SHELL_RED;
    if (ent->current.effects & EF_QUAD)
        flags |= RF_SHELL_BLUE;
    if (ent->current.effects & EF_DOUBLE)
        flags |= RF_SHELL_DOUBLE;
    if (ent->current.effects & EF_HALF_DAMAGE)
        flags |= RF_SHELL_HALF_DAM;

    if (cl.csr.extended) {
        if (ent->current.morefx & EFX_DUALFIRE)
            flags |= RF_SHELL_LITE_GREEN;
        if (ent->current.effects & EF_COLOR_SHELL)
            flags |= ent->current.renderfx & RF_SHELL_MASK;
    }

    return flags;
}

/* Playerstate-sourced shell flags — derived from the chased
 * player's STAT_TIMER_ICON (quad / pent / invuln / etc.). In MVD
 * chase the entity's `effects` bits may not propagate through the
 * broadcast path reliably — the chased player's entity state is
 * frequently overwritten by `Com_PlayerToEntityState` for the
 * local-player slot, which only copies origin/angles. Reading
 * STAT_TIMER_ICON from the playerstate we already trust (it's the
 * same channel the HUD timer reads) gives a second, authoritative
 * source so quad/pent shells appear on the POV view weapon during
 * MVD chase without relying on entity-state delta fidelity. Live
 * gameplay falls through untouched because live-player shell
 * already flows through shell_effect_hack correctly. */
static int shell_effect_demo_playerstate(void)
{
    /* Only during demo-like playback — `.dm2` via cls.demo.playback,
     * `.mvd2` via the local broadcast server. Live multiplayer
     * never reaches this branch. */
    bool is_demo_like = cls.demo.playback;
#if USE_MVD_CLIENT
    if (!is_demo_like && sv_running && sv_running->integer == ss_broadcast)
        is_demo_like = true;
#endif
    if (!is_demo_like)
        return 0;

    const player_state_t *ps = &cl.frame.ps;
    int icon = ps->stats[STAT_TIMER_ICON];
    if (icon <= 0 || icon >= MAX_IMAGES)
        return 0;
    const char *name = cl.configstrings[cl.csr.images + icon];
    if (!name || !name[0])
        return 0;

    int flags = 0;
    if (Q_stristr(name, "quad"))
        flags |= RF_SHELL_BLUE;
    if (Q_stristr(name, "invul") || Q_stristr(name, "pent"))
        flags |= RF_SHELL_RED;
    return flags;
}

/*
==============
CL_AddViewWeapon
==============
*/
static void CL_AddViewWeapon(void)
{
    const centity_t *ent;
    const player_state_t *ps, *ops;
    entity_t    gun;        // view model
    int         i;

    // find states to interpolate between. Fetched early so the
    // cl_weapon_anim_debug block below can run BEFORE the early-return
    // paths — otherwise configurations that hide the view weapon
    // (cl_gun 0, cl_gun 1 + hand 2 centered, wide-FOV demo compat,
    // missing gun model) silently suppress the debug log too, which is
    // not what the user wants from a state-machine diagnostic tool.
    ps = CL_KEYPS;
    ops = CL_OLDKEYPS;

    /* cl_weapon_anim_debug: print the server/predicted/rendered gun
     * frame state on every change. Runs BEFORE CL_AddViewWeapon's
     * view-hiding early returns (cl_gun 0, cl_gun 1 + hand 2 centered,
     * demo wide FOV, missing model) so the log reflects the animation
     * timeline even when the weapon model isn't actually drawn — the
     * user is diagnosing state machines, not render output. The
     * `rendered` field here is what the draw code WOULD show if the
     * gun were visible: `pred_frame` when Ghost prediction is ahead of
     * server (`pred > ps->gunframe`), otherwise `ps->gunframe`. This
     * matches the rendering decision logic below so side-by-side
     * comparison of "predict off" vs "predict on" still works.
     *
     * The `gun_frame` dev-tool override (V_Gun_Next_f / V_Gun_Prev_f)
     * is intentionally not reflected here — it's a manual cvar scrub,
     * not a prediction signal worth debugging. */
    if (cl_weapon_anim_debug && cl_weapon_anim_debug->integer) {
        static int last_srv  = -1;
        static int last_pred = -1;
        float pred_lerp;
        int srv   = ps->gunframe;
        int pred  = Ghost_GetPredictedGunFrame(&pred_lerp);
        int rend  = (pred > srv) ? pred : srv;
        const char *src_label = (pred > srv) ? "pred" : "server";
        if (srv != last_srv || pred != last_pred) {
            int gunidx = ps->gunindex & GUNINDEX_MASK;
            const char *gname = gunidx ? cl.configstrings[cl.csr.models + gunidx] : "(none)";
            Com_Printf("ANIM: t=%u srv=%d pred=%d -> rendered=%d (src=%s) gun=%s\n",
                       cls.realtime, srv, pred, rend, src_label, gname);
            last_srv  = srv;
            last_pred = pred;
        }
    }

    /* Q2PRO-X: cl_demoplayer_gun — binary demo-only override for
     * cl_gun. 0 = show gun (force cl_gun=2, bypass FOV / hand
     * gates), 1 = hide gun (force cl_gun=0). Simplified after
     * testing showed the 4-way selector collapsed into those two
     * visible outcomes. Live gameplay keeps the global `cl_gun`
     * untouched because `is_demo_like` is only true during demo
     * playback. */
    extern cvar_t *cl_demoplayer_gun;
    int effective_cl_gun = cl_gun->integer;
    bool is_demo_like = cls.demo.playback;
#if USE_MVD_CLIENT
    if (!is_demo_like && sv_running && sv_running->integer == ss_broadcast)
        is_demo_like = true;
#endif
    if (is_demo_like && cl_demoplayer_gun) {
        effective_cl_gun = (cl_demoplayer_gun->integer == 1) ? 0 : 2;
    }

    // allow the gun to be completely removed
    if (effective_cl_gun < 1) {
        return;
    }

    if (effective_cl_gun == 1) {
        // don't draw gun if in wide angle view
        if (cls.demo.playback && cls.demo.compat && cl.frame.ps.fov > 90) {
            return;
        }
        // don't draw gun if center handed
        if (info_hand->integer == 2) {
            return;
        }
    }

    memset(&gun, 0, sizeof(gun));

    bool fallback = false;
    if (gun_model) {
        gun.model = gun_model;  // development tool
    } else {
        gun.model = cl.model_draw[ps->gunindex & GUNINDEX_MASK];
        gun.skinnum = ps->gunindex >> GUNINDEX_BITS;
    }

    /* MVD POV entity-weapon fallback. `sv_mvd_nogun 1` at record
     * time strips ps->gunindex/gunframe from the playback stream
     * (primary path above falls through with gun.model == NULL)
     * but leaves the chased player's entity VWEP attachment intact
     * — that's why world/third-person weapons render normally in
     * the same demo. Decode the held weapon's identity from that
     * entity and substitute a matching v_*.md2 as a best-effort
     * POV model. Degraded fidelity (no gunframe/gunoffset/
     * gunangles) but a real usable weapon on screen instead of a
     * blank hand.
     *
     * Playback detection covers both surfaces the engine uses:
     *   cls.demo.playback   → .dm2 single-view demos
     *   sv_running == ss_broadcast → .mvd2 multi-view demos
     *     (played back through a local broadcast server, so
     *      cls.demo.playback is false there even though it's
     *      conceptually a demo)
     * Live gameplay satisfies neither, so this path never fires
     * during a real connection. `is_demo_like` was already
     * established by the cl_gun-override block above. */
    int fallback_ready_frame = 0;
    if (!gun.model && !gun_model && is_demo_like) {
        int mi = CL_ResolveMVDFallbackPOV(cl.frame.clientNum, &fallback_ready_frame);
        if (mi > 0) {
            gun.model   = cl.model_draw[mi];
            gun.skinnum = 0;
            fallback    = true;
        }
    }

    if (!gun.model) {
        return;
    }

    // set up gun position
    if (fallback) {
        /* ps->gunoffset/gunangles aren't in the stream; anchoring
         * to the current view with only the user's cl_gun_x/y/z
         * nudges gives a stable, centred POV model that doesn't
         * swim with a non-existent lerp. */
        VectorCopy(cl.refdef.vieworg,   gun.origin);
        VectorCopy(cl.refdef.viewangles, gun.angles);
    } else {
        for (i = 0; i < 3; i++) {
            gun.origin[i] = cl.refdef.vieworg[i] + ops->gunoffset[i] +
                            CL_KEYLERPFRAC * (ps->gunoffset[i] - ops->gunoffset[i]);
            gun.angles[i] = cl.refdef.viewangles[i] + LerpAngle(ops->gunangles[i],
                            ps->gunangles[i], CL_KEYLERPFRAC);
        }
    }

    VectorMA(gun.origin, cl_gun_y->value, cl.v_forward, gun.origin);
    VectorMA(gun.origin, cl_gun_x->value, cl.v_right, gun.origin);
    VectorMA(gun.origin, cl_gun_z->value, cl.v_up, gun.origin);

    VectorCopy(gun.origin, gun.oldorigin);      // don't lerp at all

    if (fallback) {
        /* MVD fallback animation. Advances a tiny state machine
         * owned by vwep.c — idle loop while the chased player
         * holds the weapon, fire animation keyed off the
         * muzzle-flash edges already carried by the stream.
         *
         * The renderer lerps frame<->oldframe using backlerp at
         * full render FPS, so the 10 Hz gunframe cadence looks
         * fluid exactly like the exact playerstate-gun path's
         * `backlerp = 1.0 - CL_KEYLERPFRAC`. Without backlerp
         * the animation looks like slow-motion stepping.
         *
         * This path is demo-only and never fires during live
         * gameplay or exact playerstate-gun playback, so ghost
         * prediction and normal view-weapon animation remain
         * fully authoritative where they were before. */
        char anim_name[MAX_QPATH];
        cl_weapon_class_t anim_wc = CL_WC_UNKNOWN;
        if (CL_ResolveVwepNameForSlot(cl.frame.clientNum, anim_name, sizeof(anim_name)))
            anim_wc = CL_ClassifyWeaponName(anim_name);
        int   anim_frame = 0, anim_oldframe = 0;
        float anim_backlerp = 0.0f;
        CL_MVDFallbackAnim_Frame(anim_wc, &anim_frame, &anim_oldframe, &anim_backlerp);
        /* Safety: if the animation state machine returns 0 for
         * any reason, fall back to the resolver's ready frame
         * so we never regress to the invisible-at-frame-0 bug. */
        if (anim_frame <= 0) {
            anim_frame    = fallback_ready_frame;
            anim_oldframe = fallback_ready_frame;
            anim_backlerp = 0.0f;
        }
        gun.frame    = anim_frame;
        gun.oldframe = anim_oldframe;
        gun.backlerp = anim_backlerp;
    } else if (gun_frame) {
        gun.frame = gun_frame;      // development tool
        gun.oldframe = gun_frame;   // development tool
    } else {
        float pred_lerp;
        int pred_frame = Ghost_GetPredictedGunFrame(&pred_lerp);
        if (pred_frame > ps->gunframe) {
            /* Ghost animation is ahead of server — show predicted frame.
             * Natural handoff: when server catches up (ps->gunframe >= pred),
             * this condition fails and the else branch takes over. */
            gun.frame    = pred_frame;
            gun.oldframe = (pred_frame > 1) ? pred_frame - 1 : 0;
            gun.backlerp = 1.0f - pred_lerp;
        } else {
            gun.frame = ps->gunframe;
            if (gun.frame == 0) {
                gun.oldframe = 0;   // just changed weapons, don't lerp from old
            } else {
                gun.oldframe = ops->gunframe;
                gun.backlerp = 1.0f - CL_KEYLERPFRAC;
            }
        }
        /* cl_weapon_anim_debug logging was hoisted above the early-return
         * gates at the top of this function — see the block right after
         * `ps = CL_KEYPS`. That version runs regardless of whether the
         * gun is actually drawn (cl_gun 0, cl_gun 1 + hand 2, wide-FOV
         * demo, missing model), which is what the user actually wants
         * from a state-machine diagnostic tool. No duplicate print at
         * this call site. */
    }

    gun.flags = RF_MINLIGHT | RF_DEPTHHACK | RF_WEAPONMODEL;
    gun.alpha = Cvar_ClampValue(cl_gunalpha, 0.1f, 1.0f);

    ent = get_player_entity();

    // add alpha from cvar or player entity
    if (ent && gun.alpha == 1.0f)
        gun.alpha = lerp_entity_alpha(ent);

    if (gun.alpha != 1.0f)
        gun.flags |= RF_TRANSLUCENT;

    V_AddEntity(&gun);

    // add shell effect from player entity, OR from the chased
    // player's authoritative STAT_TIMER_ICON during demo/MVD
    // playback. Two sources so quad/pent rendering works whether
    // the entity-state delta carries the powerup bits or not.
    int shell_flags = ent ? shell_effect_hack(ent) : 0;
    shell_flags |= shell_effect_demo_playerstate();
    if (shell_flags) {
        gun.alpha *= 0.30f;
        gun.flags |= shell_flags | RF_TRANSLUCENT;
        V_AddEntity(&gun);
    }

    // add muzzle flash
    if (!cl.weapon.muzzle.model)
        return;

    if (cl.time - cl.weapon.muzzle.time > 50) {
        cl.weapon.muzzle.model = 0;
        return;
    }

    gun.flags = RF_FULLBRIGHT | RF_DEPTHHACK | RF_WEAPONMODEL | RF_TRANSLUCENT;
    gun.alpha = 1.0f;
    gun.model = cl.weapon.muzzle.model;
    gun.skinnum = 0;
    gun.scale = cl.weapon.muzzle.scale;
    gun.backlerp = 0.0f;
    gun.frame = gun.oldframe = 0;

    vec3_t forward, right, up;
    AngleVectors(gun.angles, forward, right, up);

    VectorMA(gun.origin, cl.weapon.muzzle.offset[0], forward, gun.origin);
    VectorMA(gun.origin, cl.weapon.muzzle.offset[1], right, gun.origin);
    VectorMA(gun.origin, cl.weapon.muzzle.offset[2], up, gun.origin);

    VectorCopy(cl.refdef.viewangles, gun.angles);
    gun.angles[2] += cl.weapon.muzzle.roll;

    V_AddEntity(&gun);
}

static void CL_SetupFirstPersonView(void)
{
    // add kick angles
    if (cl_kickangles->integer) {
        vec3_t kickangles, knew, kold;
        /* Each state is corrected with the sway of ITS OWN velocity
         * before they are blended; correcting the blend would smear one
         * frame's movement across the other's. */
        VectorCopy(CL_KEYPS->kick_angles, knew);
        VectorCopy(CL_OLDKEYPS->kick_angles, kold);
        Q2PX_ViewSway_Strip(CL_KEYNUM, knew);
        Q2PX_ViewSway_Strip(CL_OLDKEYNUM, kold);
        LerpAngles(kold, knew, CL_KEYLERPFRAC, kickangles);
        VectorAdd(cl.refdef.viewangles, kickangles, cl.refdef.viewangles);
        /* What the kick actually CONTRIBUTED to the rendered camera, at the
         * only place it can be answered.  Every earlier measurement of this
         * feature read the estimator instead, which is why a model that fitted
         * the wire to a quarter of a degree still changed nothing on screen. */
        if (Cvar_VariableInteger("cl_viewbob_trace") > 1)
            Com_Printf("[KICK] on %d raw %.3f %.3f  stripped %.3f %.3f  "
                       "added %.3f %.3f kick %d\n",
                       cl_kickangles->integer,
                       CL_KEYPS->kick_angles[PITCH], CL_KEYPS->kick_angles[ROLL],
                       knew[PITCH], knew[ROLL],
                       kickangles[PITCH], kickangles[ROLL],
                       (int)Q2PX_ViewSway_FrameWasGuarded(CL_KEYNUM));
    } else if (Cvar_VariableInteger("cl_viewbob_trace") > 1) {
        /* The branch that answers the whole question: with cl_kickangles 0 the
         * engine throws the vector away, and nothing subtracted from it can
         * ever be visible. */
        Com_Printf("[KICK] on 0 raw %.3f %.3f  DISCARDED by cl_kickangles\n",
                   CL_KEYPS->kick_angles[PITCH], CL_KEYPS->kick_angles[ROLL]);
    }

    // M2.6 — stack AVFX impact-meteor camera shake on top of kick angles
    CL_AVFX_ApplyMeteorShake(cl.refdef.viewangles);

    // add the weapon
    CL_AddViewWeapon();

    cl.thirdPersonView = false;
}

// need to interpolate bmodel positions, or third person view would be very jerky
static void CL_LerpedTrace(trace_t *tr, const vec3_t start, const vec3_t end,
                           const vec3_t mins, const vec3_t maxs, int contentmask)
{
    trace_t trace;
    const centity_t *ent;
    const mmodel_t *cmodel;
    vec3_t org, ang;

    // check against world
    CM_BoxTrace(tr, start, end, mins, maxs, cl.bsp->nodes, contentmask, cl.csr.extended);
    tr->ent = (struct edict_s *)cl_entities;
    if (tr->fraction == 0)
        return;     // blocked by the world

    // check all other solid models
    for (int i = 0; i < cl.numSolidEntities; i++) {
        ent = cl.solidEntities[i];

        // special value for bmodel
        if (ent->current.solid != PACKED_BSP)
            continue;

        cmodel = cl.model_clip[ent->current.modelindex];
        if (!cmodel)
            continue;

        LerpVector(ent->prev.origin, ent->current.origin, cl.lerpfrac, org);
        LerpAngles(ent->prev.angles, ent->current.angles, cl.lerpfrac, ang);

        CM_TransformedBoxTrace(&trace, start, end, mins, maxs, cmodel->headnode,
                               contentmask, org, ang, cl.csr.extended);

        CM_ClipEntity(tr, &trace, (struct edict_s *)ent);
    }
}

/*
===============
CL_SetupThirdPersionView
===============
*/
static void CL_SetupThirdPersionView(void)
{
    static const vec3_t mins = { -4, -4, -4 };
    static const vec3_t maxs = {  4,  4,  4 };
    vec3_t focus;
    float fscale, rscale;
    float dist, angle, range;
    trace_t trace;

    // if dead, set a nice view angle
    if (cl.frame.ps.stats[STAT_HEALTH] <= 0) {
        cl.refdef.viewangles[ROLL] = 0;
        cl.refdef.viewangles[PITCH] = 10;
    }

    VectorMA(cl.refdef.vieworg, 512, cl.v_forward, focus);
    cl.refdef.vieworg[2] += 8;

    cl.refdef.viewangles[PITCH] *= 0.5f;
    AngleVectors(cl.refdef.viewangles, cl.v_forward, cl.v_right, cl.v_up);

    angle = DEG2RAD(cl_thirdperson_angle->value);
    range = cl_thirdperson_range->value;
    fscale = cosf(angle);
    rscale = sinf(angle);
    VectorMA(cl.refdef.vieworg, -range * fscale, cl.v_forward, cl.refdef.vieworg);
    VectorMA(cl.refdef.vieworg, -range * rscale, cl.v_right, cl.refdef.vieworg);

    CL_LerpedTrace(&trace, cl.playerEntityOrigin, cl.refdef.vieworg, mins, maxs, CONTENTS_SOLID);
    VectorCopy(trace.endpos, cl.refdef.vieworg);
    cl.thirdPersonAlpha = trace.fraction;

    VectorSubtract(focus, cl.refdef.vieworg, focus);
    dist = sqrtf(focus[0] * focus[0] + focus[1] * focus[1]);

    cl.refdef.viewangles[PITCH] = -RAD2DEG(atan2f(focus[2], dist));
    cl.refdef.viewangles[YAW] -= cl_thirdperson_angle->value;

    cl.thirdPersonView = true;
}

static void CL_FinishViewValues(void)
{
    if (cl_thirdperson->integer && get_player_entity())
        CL_SetupThirdPersionView();
    else
        CL_SetupFirstPersonView();
}

static inline float lerp_client_fov(float ofov, float nfov, float lerp)
{
    /* Q2PRO-X 2026-05-01 — sanitise endpoints before the lerp so a
     * bad ps.fov (transient 0 on first valid frame after delta-base
     * reset, NaN from corrupted state) doesn't propagate into
     * V_CalcFov.  Two strategies, in order:
     *   1. If exactly one endpoint is bad, copy the good endpoint
     *      onto it — the lerp result becomes the good value
     *      regardless of `lerp`, so the camera doesn't jump.
     *   2. If both are bad, fall back to the user fov / 90 via
     *      CL_SanitizeFov for both endpoints.
     * Standard demo / UF_LOCALFOV / UF_PLAYERFOV branch behaviour
     * below is unchanged for valid endpoints. */
    bool ofov_ok = !isnan(ofov) && !isinf(ofov) && ofov > 0.75f && ofov < 179.0f;
    bool nfov_ok = !isnan(nfov) && !isinf(nfov) && nfov > 0.75f && nfov < 179.0f;
    if (!ofov_ok && nfov_ok)
        ofov = nfov;
    else if (ofov_ok && !nfov_ok)
        nfov = ofov;
    else if (!ofov_ok && !nfov_ok) {
        float fb = CL_SanitizeFov(0.0f, 0.0f);
        ofov = nfov = fb;
        CL_FovCorrectedLog("lerp_client_fov", 0.0f, fb);
    }

    if (cls.demo.playback && !cls.demo.compat) {
        int fov = info_fov->integer;

        if (fov < 1)
            fov = 90;
        else if (fov > 160)
            fov = 160;

        if (info_uf->integer & UF_LOCALFOV)
            return fov;

        if (!(info_uf->integer & UF_PLAYERFOV)) {
            if (ofov >= 90)
                ofov = fov;
            if (nfov >= 90)
                nfov = fov;
        }
    }

    return ofov + lerp * (nfov - ofov);
}

static inline void lerp_values(const void *from, const void *to, float lerp, void *out, int count)
{
    float backlerp = 1.0f - lerp;

    for (int i = 0; i < count; i++)
        ((float *)out)[i] = ((const float *)from)[i] * backlerp + ((const float *)to)[i] * lerp;
}

/* ==========================================================================
 * Q2PRO-X 1.5 — client-side walking view bob (cl_viewbob)
 * ==========================================================================
 *
 * `bob_up`, `bob_pitch`, `bob_roll`, `run_pitch` and `run_roll` are GAME
 * cvars: the server's game module bakes the bounce straight into
 * `player_state_t.viewoffset[2]` and `kick_angles` (see p_view.c,
 * SV_CalcViewOffset).  On a remote server they belong to that server, so a
 * multiplayer player who does not want his eyes bouncing has nothing to set —
 * which is exactly the report we got.  `cl_nobob` is unrelated: it hides the
 * bobbing of dropped ITEMS, and never touched the view.
 *
 * This removes the bounce on the CLIENT, from the value the server sent, so it
 * works on every server without cheats and without the server's cooperation.
 *
 * How, without knowing the server's bob settings or its bob phase:
 *
 *   viewoffset[2] = viewheight - fall dip + bob + kick_origin.z
 *
 * The bob term is `|sin(bobtime*PI)| * xyspeed * bob_up`, hard-clamped by the
 * server to at most 6 units, and it is NEVER NEGATIVE — it touches zero twice
 * per step cycle.  So the running MINIMUM of the signal is the bob-free eye
 * height, and an envelope follower that drops instantly and rises slowly
 * tracks it:
 *
 *   - a fall below the baseline is followed at once, so landing dips, crouching
 *     down and lifts stay exactly as the server sent them;
 *   - a rise is followed slowly, so the bob hump is not followed at all;
 *   - a jump larger than the server's own 6-unit bob clamp cannot be bob
 *     (standing up is 18 units, a teleport is more), so it snaps.
 *
 * The output is a blend, so the cvar is a scale and not just a switch: 1 is the
 * untouched server value, 0 is the bob-free baseline, and anything between is a
 * proportionally smaller bounce.
 *
 * The pitch/roll lean from `bob_pitch`, `bob_roll`, `run_pitch` and
 * `run_roll` arrives inside `kick_angles` instead, mixed with weapon kick and
 * damage kick.  This comment used to say the stream did not separate them, and
 * that was the wrong way to look at it: nothing has to be recognised in the
 * sum, because the client can compute what its own movement must have produced
 * and subtract that.  q2prox_view_sway.c does exactly that and is driven by
 * this same cvar; weapon, damage and landing kicks are left untouched, which
 * is what still separates it from `cl_kickangles 0`.
 */
/* The bob-free eye height is the MINIMUM of the recent signal, because the bob
 * term is never negative and returns to zero twice per step cycle.  Two
 * alternating buckets give that minimum over a window of 0.35..0.7 s at O(1)
 * per frame - always at least one full bob half-cycle, so the floor is the real
 * view height and not part of the hump.
 *
 * The first attempt at this was an envelope follower that dropped instantly and
 * rose slowly.  It measured 70% of the bounce still present, and the reason is
 * worth keeping: "drop instantly" makes the baseline follow the bob's own
 * DESCENT, so the baseline oscillates with the bob instead of sitting under it.
 * A windowed minimum cannot do that.
 *
 * The window's output is then low-passed, which costs nothing in accuracy - the
 * bob is already out of it - and turns the step the window takes when a fall
 * dip expires into a smooth recovery. */
#define CL_VIEWBOB_BUCKET_MS    350u    /* >= one bob half cycle at run speed */
#define CL_VIEWBOB_SMOOTH_TAU   0.15f   /* seconds; shapes the floor, not the bob */
#define CL_VIEWBOB_SNAP         8.0f    /* the server clamps bob to 6 units      */
/* The server's own cutoff: below this speed it zeroes bobtime, so bobfracsin is
 * zero and the eye height carries NO bob at all (p_view.c, SV_CalcViewOffset).
 * A sample taken here is therefore the exact bob-free height, not an estimate -
 * which is what makes the result clean for a player who ever stops moving. */
#define CL_VIEWBOB_STILL_SPEED  5.0f

/* What the SERVER is actually sending, measured over a two-second window of
 * real movement.  "cl_viewbob does nothing on this server" and "this server
 * sends no bounce to remove" look identical from the chair, and only a number
 * separates them. */
static float    cl_viewbob_seen_lo, cl_viewbob_seen_hi;
static unsigned cl_viewbob_seen_since;
static float    cl_viewbob_seen_last;
static bool     cl_viewbob_seen_valid;

static float    cl_viewbob_min_cur;
static float    cl_viewbob_min_prev;
static unsigned cl_viewbob_bucket_ms;
static float    cl_viewbob_baseline;
static float    cl_viewbob_still;
static bool     cl_viewbob_still_valid;
static bool     cl_viewbob_tracking;

void CL_ViewBob_Reset(void)
{
    cl_viewbob_tracking = false;
}

static void cl_viewbob_restart(float raw)
{
    cl_viewbob_min_cur = cl_viewbob_min_prev = cl_viewbob_baseline = raw;
    cl_viewbob_bucket_ms = cls.realtime;
    cl_viewbob_still_valid = false;     /* the view height itself just changed */
    cl_viewbob_tracking = true;
}

/* Runs on the UNFILTERED value, so the reading says what the server sends
 * regardless of what the setting is doing to it. */
static void cl_viewbob_observe(float raw)
{
    float vx = cl.frame.ps.pmove.velocity[0] * 0.125f;
    float vy = cl.frame.ps.pmove.velocity[1] * 0.125f;
    if (sqrtf(vx * vx + vy * vy) < 100.0f)
        return;                     /* only while he is really moving */
    if (!cl_viewbob_seen_since || cls.realtime - cl_viewbob_seen_since > 2000u) {
        if (cl_viewbob_seen_since)
            cl_viewbob_seen_last = cl_viewbob_seen_hi - cl_viewbob_seen_lo;
        cl_viewbob_seen_since = cls.realtime;
        cl_viewbob_seen_lo = cl_viewbob_seen_hi = raw;
        cl_viewbob_seen_valid = true;
        return;
    }
    if (raw < cl_viewbob_seen_lo) cl_viewbob_seen_lo = raw;
    if (raw > cl_viewbob_seen_hi) cl_viewbob_seen_hi = raw;
}

void CL_ViewBob_Info_f(void)
{
    if (!cl_viewbob_seen_valid) {
        Com_Printf("Покачивание камеры: пока не измерено — пробегитесь пару "
                   "секунд и повторите.\n");
        return;
    }
    float seen = cl_viewbob_seen_last;
    float now = cl_viewbob_seen_hi - cl_viewbob_seen_lo;
    if (now > seen)
        seen = now;
    Com_Printf("Покачивание камеры: сервер шлёт размах %.2f единиц при беге; "
               "cl_viewbob = %.2f.\n", seen,
               cl_viewbob ? cl_viewbob->value : 1.0f);
    if (seen < 0.10f)
        Com_Printf("  Этот сервер покачивание не шлёт вообще — убирать нечего, "
                   "и cl_viewbob здесь визуально ничего не изменит.\n");
    else if (cl_viewbob && cl_viewbob->value >= 1.0f)
        Com_Printf("  Покачивание есть. Поставьте cl_viewbob 0, чтобы его "
                   "убрать.\n");
    else
        Com_Printf("  Покачивание есть, и оно уже убирается на вашей стороне.\n");

    Q2PX_ViewSway_Info();
}

static float CL_ViewBob_Apply(float raw)
{
    cl_viewbob_observe(raw);

    float k = cl_viewbob ? cl_viewbob->value : 1.0f;
    if (k > 1.0f) k = 1.0f;
    if (k < 0.0f) k = 0.0f;
    if (k >= 1.0f) {
        /* Untouched, and the filter forgets its state so turning the setting on
         * mid-run cannot start from a stale floor. */
        cl_viewbob_tracking = false;
        return raw;
    }

    if (!cl_viewbob_tracking) {
        cl_viewbob_restart(raw);
        return raw;
    }

    /* Bigger than the server's own bob clamp: this is not bob.  Standing up
     * from a crouch is 18 units, a teleport or a map change is more. */
    if (fabsf(raw - cl_viewbob_baseline) > CL_VIEWBOB_SNAP) {
        cl_viewbob_restart(raw);
        return raw;
    }

    if (cls.realtime - cl_viewbob_bucket_ms >= CL_VIEWBOB_BUCKET_MS) {
        cl_viewbob_min_prev = cl_viewbob_min_cur;
        cl_viewbob_min_cur = raw;
        cl_viewbob_bucket_ms = cls.realtime;
    } else if (raw < cl_viewbob_min_cur) {
        cl_viewbob_min_cur = raw;
    }

    /* Ground truth whenever he is standing still. */
    float vx = cl.frame.ps.pmove.velocity[0] * 0.125f;
    float vy = cl.frame.ps.pmove.velocity[1] * 0.125f;
    if (sqrtf(vx * vx + vy * vy) < CL_VIEWBOB_STILL_SPEED) {
        cl_viewbob_still = raw;
        cl_viewbob_still_valid = true;
    }

    /* Both estimates are LOWER BOUNDS on the true height, because bob only ever
     * adds; the tighter one is the better one.  The window alone leaves a
     * residual because the server sends only ten player states a second, so its
     * minimum sample can sit well above the bob's actual zero. */
    float floor_value = min(cl_viewbob_min_cur, cl_viewbob_min_prev);
    if (cl_viewbob_still_valid && cl_viewbob_still < floor_value)
        floor_value = cl_viewbob_still;

    float dt = cls.frametime;
    if (!(dt > 0.0f)) dt = 0.0f;
    if (dt > 0.1f)    dt = 0.1f;
    cl_viewbob_baseline += (floor_value - cl_viewbob_baseline)
                         * (1.0f - expf(-dt / CL_VIEWBOB_SMOOTH_TAU));

    float out = cl_viewbob_baseline + (raw - cl_viewbob_baseline) * k;
    /* The vertical half has never been measured on a live server, only in
     * the local harness.  raw is what arrived, out is what the eye gets. */
    static unsigned q2px_vbobz_last_frame;
    if (Cvar_VariableInteger("cl_viewbob_trace") > 1 &&
        cl.frame.number != q2px_vbobz_last_frame) {
        q2px_vbobz_last_frame = cl.frame.number;
        float vx = cl.frame.ps.pmove.velocity[0] * 0.125f;
        float vy = cl.frame.ps.pmove.velocity[1] * 0.125f;
        Com_Printf("[VBOBZ] %u raw %.4f out %.4f base %.4f sp %.1f pm %d\n",
                   cl.frame.number, raw, out, cl_viewbob_baseline,
                   sqrtf(vx * vx + vy * vy), cl.frame.ps.pmove.pm_type);
    }
    return out;
}

/*
===============
CL_CalcViewValues

Sets cl.refdef view values and sound spatialization params.
Usually called from CL_AddEntities, but may be directly called from the main
loop if rendering is disabled but sound is running.
===============
*/
void CL_CalcViewValues(void)
{
    const player_state_t *ps, *ops;
    vec3_t viewoffset, view_prediction_error;
    float lerp;

    if (!cl.frame.valid) {
        return;
    }

    // find states to interpolate between
    ps = &cl.frame.ps;
    ops = &cl.oldframe.ps;

    lerp = cl.lerpfrac;

    /* The trace reads the error actually used below. Advancing the laghax
     * filter again for diagnostics changes the camera being measured. */
    VectorCopy(cl.prediction_error, view_prediction_error);
    lift_ride.visible = false;

    // calculate the origin
    if (!cls.demo.playback && cl_predict->integer && !(ps->pmove.pm_flags & PMF_NO_PREDICTION)) {
        // use predicted values
        unsigned delta = cls.realtime - cl.predicted_step_time;
        float backlerp = lerp - 1.0f;

        VectorCopy(*LH_GetSmoothedError(), view_prediction_error);
        VectorMA(cl.predicted_origin, backlerp, view_prediction_error, cl.refdef.vieworg);

        // smooth out stair climbing
        if (delta < 100) {
            cl.refdef.vieworg[2] -= cl.predicted_step * (100 - delta) * 0.01f;
        }
        render_lift_ride(ps);
    } else {
        // just use interpolated values
        for (int i = 0; i < 3; i++) {
            cl.refdef.vieworg[i] = SHORT2COORD(ops->pmove.origin[i] +
                lerp * (ps->pmove.origin[i] - ops->pmove.origin[i]));
        }
    }

    // if not running a demo or on a locked frame, add the local angle movement
    if (cls.demo.playback) {
        if (cls.key_dest == KEY_GAME && Key_IsDown(K_SHIFT)) {
            VectorCopy(cl.viewangles, cl.refdef.viewangles);
        } else {
            LerpAngles(ops->viewangles, ps->viewangles, lerp,
                       cl.refdef.viewangles);
        }
    } else if (ps->pmove.pm_type < PM_DEAD) {
        // use predicted values
        VectorCopy(cl.predicted_angles, cl.refdef.viewangles);
    } else if (ops->pmove.pm_type < PM_DEAD && cls.serverProtocol > PROTOCOL_VERSION_DEFAULT) {
        // lerp from predicted angles, since enhanced servers
        // do not send viewangles each frame
        LerpAngles(cl.predicted_angles, ps->viewangles, lerp, cl.refdef.viewangles);
    } else {
        // just use interpolated values
        LerpAngles(ops->viewangles, ps->viewangles, lerp, cl.refdef.viewangles);
    }

    if (remote_chase_enabled() && remote_chase.poses_count) {
        rpl_result_t chase_pose;
        RPL_Render(&remote_chase, cl.time, cls.realtime, 0,
                   cl_player_lerp_max_delay->value,
                   sv_paused->integer != 0, &chase_pose);
        VectorCopy(chase_pose.origin, cl.refdef.vieworg);
        remote_player_trace(cl.frame.clientNum + 1, true, &remote_chase, &chase_pose);
        VectorCopy(chase_pose.angles, cl.refdef.viewangles);
    }

    // interpolate blend
    if (cl.csr.extended && ops->blend[3])
        lerp_values(ops->blend, ps->blend, lerp, cl.refdef.screen_blend, 4);
    else
        Vector4Copy(ps->blend, cl.refdef.screen_blend);

    if (cl.csr.extended && ops->damage_blend[3])
        lerp_values(ops->damage_blend, ps->damage_blend, lerp, cl.refdef.damage_blend, 4);
    else
        Vector4Copy(ps->damage_blend, cl.refdef.damage_blend);

    // interpolate fog
    if (cl.psFlags & MSG_PS_MOREBITS) {
        lerp_values(&ops->fog, &ps->fog, lerp,
                    &cl.refdef.fog, sizeof(cl.refdef.fog) / sizeof(float));
        // no lerping if moved too far
        if (fabsf(ps->heightfog.start.dist - ops->heightfog.start.dist) > 512 ||
            fabsf(ps->heightfog.end  .dist - ops->heightfog.end  .dist) > 512)
            cl.refdef.heightfog = ps->heightfog;
        else
            lerp_values(&ops->heightfog, &ps->heightfog, lerp,
                        &cl.refdef.heightfog, sizeof(cl.refdef.heightfog) / sizeof(float));
    }

#if USE_FPS
    ps = &cl.keyframe.ps;
    ops = &cl.oldkeyframe.ps;

    lerp = cl.keylerpfrac;
#endif

    // interpolate field of view
    cl.fov_x = lerp_client_fov(ops->fov, ps->fov, lerp);
    cl.fov_y = V_CalcFov(cl.fov_x, 4, 3);

    LerpVector(ops->viewoffset, ps->viewoffset, lerp, viewoffset);

    /* Take the walking bounce out of the eye height before anything uses it —
     * the view, the sound listener and the weapon all read the same value. */
    viewoffset[2] = CL_ViewBob_Apply(viewoffset[2]);

    /* Measurement hook for tools/check_cl_viewbob_removes_walking_bob.py.
     * The claim is about the EYE HEIGHT the player sees, so that is what is
     * printed - the effective offset after the filter, with the speed that
     * produced it, once per client frame while the trace cvar is on. */
    {
        static cvar_t *vb_trace;
        if (!vb_trace)
            vb_trace = Cvar_Get("cl_viewbob_trace", "0", 0);
        if (vb_trace->integer) {
            float vx = cl.frame.ps.pmove.velocity[0];
            float vy = cl.frame.ps.pmove.velocity[1];
            Com_Printf("[VIEWBOB] t=%.3f eye=%.4f speed=%.1f\n",
                       cls.realtime * 0.001f, viewoffset[2],
                       sqrtf(vx * vx + vy * vy));
        }
    }

    AngleVectors(cl.refdef.viewangles, cl.v_forward, cl.v_right, cl.v_up);

    VectorCopy(cl.refdef.vieworg, cl.playerEntityOrigin);
    VectorCopy(cl.refdef.viewangles, cl.playerEntityAngles);

    if (cl.playerEntityAngles[PITCH] > 180) {
        cl.playerEntityAngles[PITCH] -= 360;
    }

    cl.playerEntityAngles[PITCH] = cl.playerEntityAngles[PITCH] / 3;

    VectorAdd(cl.refdef.vieworg, viewoffset, cl.refdef.vieworg);

    VectorCopy(cl.refdef.vieworg, listener_origin);
    VectorCopy(cl.v_forward, listener_forward);
    VectorCopy(cl.v_right, listener_right);
    VectorCopy(cl.v_up, listener_up);

    {
        static cvar_t *g32dbg;
        static unsigned last_log_time;
        if (!g32dbg)
            g32dbg = Cvar_FindVar("sys_game32_bridge_debug");
        if (g32_bridge_active() && g32dbg && g32dbg->integer
            && cls.realtime - last_log_time >= 250) {
            Com_Printf("[g32 view] ps=(%.1f %.1f %.1f) old=(%.1f %.1f %.1f) "
                       "view=(%.1f %.1f %.1f) pred=(%.1f %.1f %.1f) vang=(%.1f %.1f %.1f) "
                       "lerp=%.2f predict=%d flags=%d\n",
                       SHORT2COORD(ps->pmove.origin[0]),
                       SHORT2COORD(ps->pmove.origin[1]),
                       SHORT2COORD(ps->pmove.origin[2]),
                       SHORT2COORD(ops->pmove.origin[0]),
                       SHORT2COORD(ops->pmove.origin[1]),
                       SHORT2COORD(ops->pmove.origin[2]),
                       cl.refdef.vieworg[0],
                       cl.refdef.vieworg[1],
                       cl.refdef.vieworg[2],
                       cl.predicted_origin[0],
                       cl.predicted_origin[1],
                       cl.predicted_origin[2],
                       cl.refdef.viewangles[0],
                       cl.refdef.viewangles[1],
                       cl.refdef.viewangles[2],
                       lerp,
                       cl_predict ? cl_predict->integer : -1,
                       (int)ps->pmove.pm_flags);
            last_log_time = cls.realtime;
        }
    }

    /* Q2PRO-X: the FINAL camera, on one timeline.  Everything else about
     * the view sway measures the filter; this measures what the player is
     * actually shown, which is the only thing his report is about.  Jerk -
     * the second difference of the angles - is what separates a sway that
     * is still there from a discontinuity the removal introduced. */
    /* The trace epoch, maintained EVERY frame and not only while the channel
     * is on.  The statics below survive the channel being switched off, so
     * without this an off/on inside 250 ms on the same server reused the sample
     * from before the gap and printed first=0 - a jerk measured across a period
     * the trace was not even watching.  "Switching the trace on invalidates the
     * history" is documented behaviour, so it is tracked out here, where the
     * transition is actually visible. */
    static int cam_prev_trace_level;
    static unsigned cam_trace_epoch;
    int cam_trace_level = Cvar_VariableInteger("cl_viewbob_trace");
    if (cam_trace_level > 2 && cam_prev_trace_level <= 2)
        cam_trace_epoch++;              /* disabled -> enabled: start fresh */
    cam_prev_trace_level = cam_trace_level;

    if (cam_trace_level > 2) {
        static vec3_t prev_ang, prev_delta;
        static bool have_prev;
        static unsigned prev_realtime, prev_framenum;
        static unsigned prev_epoch;
        static int prev_serverdelta;
        vec3_t d = { 0, 0, 0 }, j = { 0, 0, 0 };

        /* A delta is only meaningful against the immediately preceding
         * frame of the SAME session.  Switching the trace on, changing map
         * or server, or a gap long enough to be a load all make the
         * previous sample meaningless, and reporting a jerk across one of
         * those is inventing the very thing the trace is meant to find. */
        unsigned now_ms = cls.realtime;
        bool discontinuity = !have_prev
                          || cam_trace_epoch != prev_epoch
                          || cl.serverdelta != prev_serverdelta
                          || cl.frame.number < prev_framenum
                          || now_ms - prev_realtime > 250;
        if (discontinuity)
            have_prev = false;
        if (have_prev) {
            for (int i = 0; i < 3; i++) {
                d[i] = anglemod(cl.refdef.viewangles[i] - prev_ang[i] + 180.0f) - 180.0f;
                j[i] = d[i] - prev_delta[i];
            }
        }
        /* The two channels the trace was asked for and did not carry: the
         * smoothed prediction error, which moves the camera on its own, and
         * how long it has been since a server frame arrived, which says
         * whether a jerk belongs to the network rather than to the view. */
        const vec_t *smoothed = view_prediction_error;
        unsigned since_frame = now_ms - q2px_frame_arrival_ms;
        Com_Printf("[CAM] f%u t%u ang %.4f %.4f %.4f org %.2f %.2f %.2f "
                   "pred %.2f %.2f %.2f lerp %.3f ft %.4f d %.4f %.4f %.4f "
                   "jerk %.4f %.4f %.4f err %.3f %.3f %.3f dsf %u first %d "
                   "vb %.2f vs %.2f\n",
                   cl.frame.number, cls.realtime,
                   cl.refdef.viewangles[0], cl.refdef.viewangles[1],
                   cl.refdef.viewangles[2],
                   cl.refdef.vieworg[0], cl.refdef.vieworg[1],
                   cl.refdef.vieworg[2],
                   cl.predicted_origin[0], cl.predicted_origin[1],
                   cl.predicted_origin[2],
                   lerp, cls.frametime,
                   d[0], d[1], d[2], j[0], j[1], j[2],
                   smoothed ? smoothed[0] : 0.0f,
                   smoothed ? smoothed[1] : 0.0f,
                   smoothed ? smoothed[2] : 0.0f,
                   since_frame, (int)discontinuity,
                   cl_viewbob ? cl_viewbob->value : 1.0f,
                   cl_viewsway ? cl_viewsway->value : 0.0f);
        VectorCopy(cl.refdef.viewangles, prev_ang);
        VectorCopy(d, prev_delta);
        prev_realtime = now_ms;
        prev_framenum = cl.frame.number;
        prev_serverdelta = cl.serverdelta;
        prev_epoch = cam_trace_epoch;
        have_prev = true;
    }
}

/*
===============
CL_AddEntities

Emits all entities, particles, and lights to the refresh
===============
*/
void CL_AddEntities(void)
{
    /* Q2PRO-X 1.5 Performance & Budget HUD — advance the publication schedule
     * and publish this frame's renderer subscription BEFORE any AVFX or GL work
     * runs, so a burst frame is decided once and cannot change mid-frame.  One
     * branch and an immediate return while the HUD is off. */
    PBH_FrameBegin();

    CL_CalcViewValues();
    CL_FinishViewValues();
    CL_AddPacketEntities();
    CL_AddTEnts();
    CL_AddParticles();
    DA_AddWorldOverlays();
    DIT_AddWorldOverlays();
    /* Surface Volumes resolves its immutable generation BEFORE the AVFX
     * publication seam below.  Publishing first and resolving afterwards
     * left the renderer holding pointers that the same client frame could
     * free while adding a shape. */
    CL_AvfxSurfaceVolumes_Frame();
    /* Q2PRO-X 2026-04-29 Advanced Visual Effects Phase 1.  Inserted
     * AFTER gameplay temp entities, particles and demo-analytics /
     * timer overlays so AVFX only fills leftover budget — V_AddEntity
     * / V_AddParticle silently cap at MAX_ENTITIES / MAX_PARTICLES so
     * AVFX can never evict gameplay visuals.  Audio update reads the
     * same effective preset state computed inside the visual pass. */
    CL_AVFX_AddFrameVisuals();
    /* Q2PRO-X 1.6 Player Contact Effects — the once-per-client-frame seam:
     * fixed-step simulation, expiry, corpse release and ONE immutable
     * submission to the refresh Module.  Nothing here reads refresh per-frame
     * state (Hard Rule #31): only CM_* / BSP_* collision and the model cache.
     * A hard no-op when cl_avfx or cl_avfx_contact is off. */
    CL_AVFX_Contact_Frame();
    /* AVFX Surface Drawing runs on the same once-per-client-frame seam:
     * bounded pick sampling, debounced autosave and the derived page
     * generation.  Fully inert while the master is off and the editor is
     * closed. */
    CL_AvfxSurfaceDrawing_Frame();
    CL_AVFX_UpdateAudio();
    CL_AddDLights();
    /* Q2PRO-X 1.4 TZ #2 (E1 corrective) 2026-05-27 — emit static map-emissive
     * dlights AFTER gameplay dlights have already drained from the cdlight
     * pool.  Codex review 2026-05-27 (`MD/reports/2026-05/report_chatgpt_2026-05-27_tz1_v3_tz2_e0e1_review_followup.md`)
     * required this ordering: gameplay (projectile / muzzle / explosion /
     * spark / flashlight) must win the `MAX_DLIGHTS` budget first; emissive
     * uses only `V_LightSlotsAvailable()` leftover slots. */
    CL_EmissiveLights_AddFrameLights();
    CL_AddLightStyles();
    LOC_AddLocationsToScene();
    Ghost_FrameUpdate();
    OTH_FrameUpdate();
}

/*
===============
CL_GetEntitySoundOrigin

Called to get the sound spatialization origin
===============
*/
void CL_GetEntitySoundOrigin(unsigned entnum, vec3_t org)
{
    const centity_t *ent;
    const mmodel_t  *mod;
    vec3_t          mid;

    if (entnum >= cl.csr.max_edicts)
        Com_Error(ERR_DROP, "%s: bad entity", __func__);

    if (!entnum || entnum == listener_entnum) {
        // should this ever happen?
        VectorCopy(listener_origin, org);
        return;
    }

    // interpolate origin
    // FIXME: what should be the sound origin point for RF_BEAM entities?
    ent = &cl_entities[entnum];
    LerpVector(ent->prev.origin, ent->current.origin, cl.lerpfrac, org);

    // offset the origin for BSP models
    if (ent->current.solid == PACKED_BSP) {
        mod = cl.model_clip[ent->current.modelindex];
        if (mod) {
            VectorAvg(mod->mins, mod->maxs, mid);
            VectorAdd(org, mid, org);
        }
    }
}
