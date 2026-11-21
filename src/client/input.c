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
// cl.input.c  -- builds an intended movement command to send to the server

#include "client/esports.h"
#include "client.h"
#include "mod_ui.h"
#include "network_god.h"
#include "server_timing.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_volumes.h"
#include "common/crc.h"
#include "cvar_browser.h"
#include "demo_browser.h"
#include "game_stats_overlay.h"
#include "online_music.h"
#include "demo_player_overlay.h"
#include "ghost.h"
#include "modhelp.h"
#include "serverbrowser.h"
#include "laghax.h"
#include "opentdm_team_hud.h"
#include "perf_budget_hud.h"

static cvar_t    *cl_nodelta;
static cvar_t    *cl_maxpackets;
static cvar_t    *cl_packetdup;
static cvar_t    *cl_fuzzhack;
#if USE_DEBUG
static cvar_t    *cl_showpackets;
#endif
static cvar_t    *cl_instantpacket;
static cvar_t    *cl_batchcmds;

/* FPS-independent movement normalization (Patch 1: gate + instrumentation only).
 * cl_fixedmove 1 = new fixed 10ms movement scheduler (behavior added in Patch 2+).
 * cl_fixedmove 0 = legacy cl_maxfps-coupled movement (unchanged). */
cvar_t           *cl_fixedmove;
static cvar_t    *cl_fixedmove_debug;

/* Q2PRO-X 2026-05-16 — fixedmove-aware command-buffer wait ticking.
 * Default 0 keeps legacy outer-frame wait cadence.  When set to 1 (and
 * cl_fixedmove is on and the client is
 * in active gameplay), each 10 ms fixedmove sub-cmd advances
 * `cmd_buffer.waitCount` by one and drains queued commands when the
 * wait reaches zero — so movement aliases like
 *   alias +2j "+moveup; wait; wait; wait; -moveup; wait; wait; wait; +moveup"
 * keep their +moveup/-moveup edges on a stable 10 ms cadence at low FPS,
 * instead of stretching the gap with the outer render frame interval.
 *
 * `cl_cmdbuf` stays on legacy semantics (TZ §4 — keeping server stuffcmd
 * sequencing identical avoids interaction with sv_stuffcmds / userinfo
 * batching that we have no telemetry on).  See
 * doc/archive/specifications/tz_2026-05-16_fixedmove_low_fps_doublejump_wait_alias.md. */
cvar_t           *cl_fixedmove_wait_mode;
static cvar_t    *cl_fixedmove_wait_debug;

/* R1Q2-like movement feel mode.
 * 0 = q2pro (current) — accumulate input across frames, finalize on phys_frame
 * 1 = r1q2-like — frame-based command build/finalize per outer CL_Frame,
 *     more classic standstill-start / jump feel.
 * cl_fixedmove, when enabled, takes precedence in either feel mode. */
cvar_t           *cl_movement_feel_mode;

/* Fixed-movement scheduler state (Patch 2+).
 * mv_accumulator:      unspent movement time in ms, carried across outer frames.
 * mv_cmds_this_frame:  finalized cmds since last CL_FixedMove_BeginFrame.
 * mv_last_cmd_msec:    cmd.msec of the most recently finalized command (debug).
 * mv_angle_start:      cl.viewangles captured in CL_FixedMove_BeginFrame, before
 *                      CL_UpdateCmd applies the outer-frame angle delta.  Used as
 *                      the start point for continuous boundary-based angle sampling.
 * mv_frame_end_time: end of the elapsed outer frame (com_eventTime). */
static int      mv_accumulator;
static int      mv_cmds_this_frame;
static int      mv_last_cmd_msec;
static vec3_t   mv_angle_start;
static unsigned mv_frame_end_time;
static vec3_t mv_mouse_angles;
static float mv_mouse_pending[2];

static cvar_t    *m_filter;
static cvar_t    *m_accel;
static cvar_t    *m_autosens;

/* Q2PRO-X hold-to-zoom: configurable zoom FOV + smooth transition +
 * auto (tangent-ratio) or manual sensitivity adaptation. All four
 * cvars are global-scoped so they persist across mods via the
 * Q2PRO-X config; `+zoom` / `-zoom` is the hold-style command that
 * drives the shared transition state. Render-local only — never
 * rewrites the `fov` cvar. See `CL_ZoomEffectiveFovX` /
 * `CL_ZoomSensScale` below. */
static cvar_t    *cl_zoom_fov;
static cvar_t    *cl_zoom_sensitivity_mode;
static cvar_t    *cl_zoom_sensitivity;
static cvar_t    *cl_zoom_time;
/* Q2PRO-X walk-on-zoom: when set, holding +zoom also holds +speed
 * (standard Q2 walk/run toggle). Mirrors the user's historical
 * alias `alias +walkon "+speed; +zoom"`. Engages/releases on the
 * zoom-key edge, coexists safely with a real +speed bind held in
 * parallel. */
static cvar_t    *cl_zoom_walk;

/* Defined in view.c. Needed here so zoom auto-sensitivity can use
 * the same aspect-adjusted base FOV pair that V_RenderView uses. */
extern cvar_t    *cl_adjustfov;

static void CL_ZoomRenderBaseFovs(float *out_x, float *out_y);

static cvar_t    *cl_upspeed;
static cvar_t    *cl_forwardspeed;
static cvar_t    *cl_sidespeed;
static cvar_t    *cl_yawspeed;
static cvar_t    *cl_pitchspeed;
static cvar_t    *cl_run;
static cvar_t    *cl_anglespeedkey;

static cvar_t    *freelook;
static cvar_t    *lookspring;
static cvar_t    *lookstrafe;
static cvar_t    *sensitivity;

static cvar_t    *m_pitch;
static cvar_t    *m_yaw;
static cvar_t    *m_forward;
static cvar_t    *m_side;

/* Q2PRO-X: mouse behaviour mode. 0 = q2pro (current path, raw input +
 * m_accel + m_autosens + lookstrafe && !in_mlooking), 1 = r1q2 (legacy
 * cursor-centered backend + classic transform + lookstrafe && mlooking).
 * Compatibility feature for users migrating from R1Q2 — default stays
 * at current behaviour; TZ §Requirement 1 (must-not-regress baseline). */
static cvar_t    *cl_mouse_behavior_mode;

/*
===============================================================================

INPUT SUBSYSTEM

===============================================================================
*/

typedef struct {
    bool        modified;
    int         old_dx;
    int         old_dy;
} in_state_t;

static in_state_t   input;

static cvar_t    *in_enable;
static cvar_t    *in_grab;

static bool IN_GetCurrentGrab(void)
{
    if (cls.active != ACT_ACTIVATED)
        return false;   // main window doesn't have focus

    if (cls.key_dest & (KEY_MENU | KEY_CONSOLE))
        return false;   // menu or console is up

    if (ModUI_Interactive())
        return false;

    if (MH_IsActive())
        return false;   // modhelp overlay is up

    if (SB_IsActive())
        return false;   // server browser overlay is up

    if (CB_IsActive())
        return false;   // cvar browser overlay is up

    if (DB_IsActive())
        return false;   // demo browser overlay is up

    if (GS_IsActive())
        return false;   // game statistics overlay is up

    if (OnlineMusic_OverlayIsActive())
        return false;   // online music overlay is up

    if (DP_IsActive())
        return false;   // demo player overlay interactive mode

    if (LH_HudEditActive())
        return false;   // laghax HUD edit mode — cursor must stay visible
    if (OTH_HudEditActive())
        return false;   // OpenTDM Team HUD edit mode — same rule
    if (DP_StripHudEditActive())
        return false;   // demo item-timer strip edit mode — same rule
    if (PBH_HudEditActive())
        return false;   // Performance & Budget HUD edit mode — same rule
    if (CL_NetworkGod_HudEditActive())
        return false;   // Network God HUD edit mode — same rule
    if (CL_NetworkGod_OverlayActive())
        return false;   // Network God overlay owns the cursor while open

    /* AVFX Surface Drawing, Paint mode.  THIS is the camera freeze: with the
     * mouse ungrabbed the platform layer never drains a raw delta, so view
     * angles and origin stay bit-identical for the whole mode — not merely
     * while a button is held.  Navigate returns true here and mlook works
     * normally again. */
    if (CL_AvfxSurfaceDrawing_OwnsMouse())
        return false;
    /* AVFX Surface Volumes editor, Paint mode — the identical freeze. */
    if (CL_AvfxSurfaceVolumes_OwnsMouse())
        return false;

    if (cls.state != ca_active)
        return false;   // no active game/demo view yet

    if (r_config.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS))
        return true;    // full screen or desktop fullscreen

    if (sv_paused->integer)
        return false;   // game paused

    if (in_grab->integer >= 2) {
        if (cls.demo.playback && !Key_IsDown(K_SHIFT))
            return false;   // playing a demo (and not using freelook)

        if (cl.frame.ps.pmove.pm_type == PM_FREEZE)
            return false;   // spectator mode
    }

    if (in_grab->integer >= 1)
        return true;    // regular playing mode

    return false;
}

/*
============
IN_Activate
============
*/
/* The grab decision, readable by the Drawing fixture.  This is the exact
 * predicate the platform layer applies, so asserting it proves the real
 * contract rather than a copy of it: while Paint owns the cursor the mouse
 * is ungrabbed, and an ungrabbed mouse is never drained for deltas at all.
 * Reading it costs nothing and it is not called per frame. */
bool IN_GrabWanted(void)
{
    return IN_GetCurrentGrab();
}

void IN_Activate(void)
{
    if (vid && vid->grab_mouse) {
        vid->grab_mouse(IN_GetCurrentGrab());
    }
}

/*
============
IN_Restart_f
============
*/
static void IN_Restart_f(void)
{
    IN_Shutdown();
    IN_Init();
}

/*
============
IN_Frame
============
*/
void IN_Frame(void)
{
    if (input.modified) {
        IN_Restart_f();
    }
    ModUI_UpdateInput();
}

/*
================
IN_WarpMouse
================
*/
void IN_WarpMouse(int x, int y)
{
    if (vid && vid->warp_mouse) {
        vid->warp_mouse(x, y);
    }
}

/*
============
IN_Shutdown
============
*/
void IN_Shutdown(void)
{
    if (in_grab) {
        in_grab->changed = NULL;
    }

    if (vid && vid->shutdown_mouse) {
        vid->shutdown_mouse();
    }

    memset(&input, 0, sizeof(input));
}

static void in_changed_hard(cvar_t *self)
{
    input.modified = true;
}

static void in_changed_soft(cvar_t *self)
{
    IN_Activate();
}

/*
============
IN_Init
============
*/
void IN_Init(void)
{
    in_enable = Cvar_Get("in_enable", "1", 0);
    in_enable->changed = in_changed_hard;
    if (!in_enable->integer) {
        Com_Printf("Mouse input disabled.\n");
        return;
    }

    if (!vid || !vid->init_mouse || !vid->init_mouse()) {
        Cvar_Set("in_enable", "0");
        return;
    }

    in_grab = Cvar_Get("in_grab", "1", 0);
    in_grab->changed = in_changed_soft;

    IN_Activate();
}


/*
===============================================================================

KEY BUTTONS

Continuous button event tracking is complicated by the fact that two different
input sources (say, mouse button 1 and the control key) can both press the
same button, but the button should only be released when both of the
pressing key have been released.

When a key event issues a button command (+forward, +attack, etc), it appends
its key number as a parameter to the command so it can be matched up with
the release.

state bit 0 is the current state of the key
state bit 1 is edge triggered on the up to down transition
state bit 2 is edge triggered on the down to up transition


Key_Event (int key, bool down, unsigned time);

  +mlook src time

===============================================================================
*/

typedef struct {
    int         down[2];        // key nums holding it down
    unsigned    downtime;        // msec timestamp
    unsigned    msec;            // msec down this frame
    int         state;
} kbutton_t;

static kbutton_t    in_klook;
static kbutton_t    in_left, in_right, in_forward, in_back;
static kbutton_t    in_lookup, in_lookdown, in_moveleft, in_moveright;
static kbutton_t    in_strafe, in_speed, in_use, in_attack;
static kbutton_t    in_up, in_down;
static kbutton_t    in_dropw;       // +dropw modifier: weapon use → drop
static kbutton_t    in_zoom;        // +zoom hold state — drives CL_Zoom* helpers

static int          in_impulse;
static bool         in_mlooking;

/* Fixed movement retains key transitions until their 10 ms window is sent.
 * kbutton_t alone cannot represent two taps in one render frame; KeyClear
 * also destroys time belonging to the pending partial command. Keep this
 * history separate from the unchanged legacy input path. */
#define MV_NUM_MOVE_BTNS 15
#define MV_KEY_EVENTS 128
static kbutton_t * const mv_move_btns[MV_NUM_MOVE_BTNS] = {
    &in_forward, &in_back, &in_moveleft, &in_moveright,
    &in_left, &in_right, &in_up, &in_down, &in_speed, &in_strafe,
    &in_klook, &in_lookup, &in_lookdown, &in_attack, &in_use
};
typedef struct { unsigned time; bool held; } mv_key_event_t;
typedef struct {
    mv_key_event_t events[MV_KEY_EVENTS];
    int count;
    bool held;
} mv_key_history_t;
static mv_key_history_t mv_keys[MV_NUM_MOVE_BTNS];
static float mv_key_fraction[MV_NUM_MOVE_BTNS];
static bool mv_key_held[MV_NUM_MOVE_BTNS], mv_sampling, mv_alias_clock;
static bool mv_key_pressed[MV_NUM_MOVE_BTNS];
static unsigned mv_alias_time;
/* Committed movement angles belong to the command clock. The displayed
 * partial window must never feed its rounding/clamping back into that clock. */
static bool mv_angles_valid;
static vec3_t mv_angles_committed, mv_angles_displayed, mv_mouse_angle_pending;

/* Only an actual ledge obstruction may join three compatible samples.
 * Hold them before assigning command numbers: prediction, acknowledgements
 * and weapon-event identities never see a command number rolled back. */
static usercmd_t mv_step_pending[3];
static int mv_step_count;

int CL_FixedMove_PendingCommands(usercmd_t *commands)
{
    if (commands && mv_step_count)
        memcpy(commands, mv_step_pending, mv_step_count * sizeof(*commands));
    return mv_step_count;
}

static bool mv_same_controls(const usercmd_t *a, const usercmd_t *b)
{
    /* Button and movement-control changes delimit commands. View rotation
     * does not: BuildStep preserves its world-space movement integral and
     * the newest view angles, then verifies the resulting collision path. */
    return a->forwardmove == b->forwardmove && a->sidemove == b->sidemove
        && a->upmove == b->upmove && a->buttons == b->buttons
        && a->impulse == b->impulse;
}

static void mv_store_cmd(const usercmd_t *cmd)
{
    cl.cmds[++cl.cmdNumber & CMD_MASK] = *cmd;
}

static void mv_flush_steps(void)
{
    for (int i = 0; i < mv_step_count; i++)
        mv_store_cmd(&mv_step_pending[i]);
    mv_step_count = 0;
}

static void mv_queue_step(const usercmd_t *cmd)
{
    if (cmd->msec != 10) {
        mv_flush_steps();
        mv_store_cmd(cmd);
        return;
    }
    if (mv_step_count && !mv_same_controls(&mv_step_pending[0], cmd))
        mv_flush_steps();
    if (!mv_step_count && !CL_FixedMove_BuildStep(cmd, 1, NULL)) {
        mv_store_cmd(cmd);
        return;
    }
    mv_step_pending[mv_step_count++] = *cmd;
    if (mv_step_count == 3) {
        /* Server corrections/world snapshots may have arrived while waiting.
         * Recheck the pre-step state before committing the joined command. */
        usercmd_t joined;
        if (CL_FixedMove_BuildStep(mv_step_pending, 3, &joined)) {
            mv_store_cmd(&joined);
            mv_step_count = 0;
            if (cl_fixedmove_debug->integer)
                Com_Printf("fixedmove: ledge correction, 3 x 10 ms -> 30 ms\n");
        } else {
            mv_flush_steps();
        }
    }
}

void CL_FixedMove_Reset(void)
{
    mv_accumulator = 0;
    mv_step_count = 0;
    CL_FixedMove_ResetProbe();
    mv_sampling = mv_alias_clock = mv_angles_valid = false;
    VectorClear(mv_mouse_angle_pending);
    VectorClear(mv_mouse_angles);
    memset(mv_mouse_pending, 0, sizeof(mv_mouse_pending));
    memset(mv_keys, 0, sizeof(mv_keys));
    for (int k = 0; k < MV_NUM_MOVE_BTNS; k++)
        mv_keys[k].held = (mv_move_btns[k]->state & 1) != 0;
}

static void cl_fixedmove_changed(cvar_t *self)
{
    mv_flush_steps();
    CL_FixedMove_Reset();
    CL_UpdateFrameTimes();
}

static int mv_key_index(const kbutton_t *b)
{
    for (int k = 0; k < MV_NUM_MOVE_BTNS; k++)
        if (mv_move_btns[k] == b)
            return k;
    return -1;
}

static void mv_key_event(kbutton_t *b, unsigned time, bool held)
{
    if (!cl_fixedmove || !cl_fixedmove->integer)
        return;
    int k = mv_key_index(b);
    if (k < 0)
        return;
    mv_key_history_t *h = &mv_keys[k];
    /* An alias has no OS timestamp: changes drained by wait belong to the
     * completed movement boundary, not the end of the outer render frame. */
    if (mv_alias_clock)
        time = mv_alias_time;
    if (h->count == MV_KEY_EVENTS) {
        h->held = h->events[0].held;
        memmove(h->events, h->events + 1, (--h->count) * sizeof(*h->events));
    }
    int i = h->count++;
    while (i > 0 && (int32_t)(time - h->events[i - 1].time) < 0) {
        h->events[i] = h->events[i - 1];
        i--;
    }
    h->events[i] = (mv_key_event_t){ time, held };
}

static bool mv_button_held(const kbutton_t *b)
{
    int k = mv_sampling ? mv_key_index(b) : -1;
    return k >= 0 ? mv_key_held[k] : (b->state & 1) != 0;
}

static bool mv_button_pressed(const kbutton_t *b)
{
    int k = mv_sampling ? mv_key_index(b) : -1;
    return k >= 0 ? mv_key_pressed[k] : (b->state & 2) != 0;
}

static bool mv_button_active(const kbutton_t *b)
{
    int k = mv_sampling ? mv_key_index(b) : -1;
    return k >= 0 ? mv_key_held[k] || mv_key_pressed[k] || mv_key_fraction[k] > 0
                  : (b->state & 3) != 0;
}

static void mv_synth_window(unsigned begin, unsigned end, bool consume)
{
    unsigned duration = end - begin;
    for (int k = 0; k < MV_NUM_MOVE_BTNS; k++) {
        mv_key_history_t *h = &mv_keys[k];
        bool held = h->held, pressed = false;
        unsigned cursor = begin, total = 0;
        int used = 0;
        for (; used < h->count; used++) {
            mv_key_event_t e = h->events[used];
            if ((int32_t)(e.time - end) > 0)
                break;
            if ((int32_t)(e.time - cursor) > 0) {
                if (held)
                    total += e.time - cursor;
                cursor = e.time;
            }
            if (e.held && !held && (int32_t)(e.time - begin) >= 0)
                pressed = true;
            held = e.held;
        }
        if (held)
            total += end - cursor;
        mv_key_fraction[k] = duration ? (float)total / duration : (float)held;
        mv_key_held[k] = held;
        mv_key_pressed[k] = pressed;
        if (consume) {
            h->held = held;
            h->count -= used;
            memmove(h->events, h->events + used, h->count * sizeof(*h->events));
        }
    }
    mv_sampling = true;
}

static void KeyDown(kbutton_t *b)
{
    int k;
    char *c;

    c = Cmd_Argv(1);
    if (c[0])
        k = Q_atoi(c);
    else
        k = -1;        // typed manually at the console for continuous down

    if (k == b->down[0] || k == b->down[1])
        return;        // repeating key

    if (!b->down[0])
        b->down[0] = k;
    else if (!b->down[1])
        b->down[1] = k;
    else {
        Com_WPrintf("Three keys down for a button!\n");
        return;
    }

    if (b->state & 1)
        return;        // still down

    // save timestamp
    c = Cmd_Argv(2);
    b->downtime = Q_atoi(c);
    if (!b->downtime) {
        b->downtime = com_eventTime - 100;
    }

    if (Cmd_Argv(1)[0]) CL_EsportsInput();
    b->state |= 1 + 2;    // down + impulse down
    mv_key_event(b, Q_atoi(c) ? b->downtime : com_eventTime, true);
}

static void KeyUp(kbutton_t *b)
{
    int k;
    char *c;
    unsigned uptime;

    c = Cmd_Argv(1);
    if (c[0])
        k = Q_atoi(c);
    else {
        // typed manually at the console, assume for unsticking, so clear all
        b->down[0] = b->down[1] = 0;
        b->state = 0;    // impulse up
        mv_key_event(b, com_eventTime, false);
        return;
    }

    if (b->down[0] == k)
        b->down[0] = 0;
    else if (b->down[1] == k)
        b->down[1] = 0;
    else
        return;        // key up without corresponding down (menu pass through)
    if (b->down[0] || b->down[1])
        return;        // some other key is still holding it down

    if (!(b->state & 1))
        return;        // still up (this should not happen)

    // save timestamp
    c = Cmd_Argv(2);
    uptime = Q_atoi(c);
    if (!uptime) {
        b->msec += 10;
    } else if (uptime > b->downtime) {
        b->msec += uptime - b->downtime;
    }

    CL_EsportsInput();
    b->state &= ~1;        // now up
    mv_key_event(b, uptime ? uptime : com_eventTime, false);
}

static void KeyClear(kbutton_t *b)
{
    b->msec = 0;
    b->state &= ~2;        // clear impulses
    if (b->state & 1) {
        b->downtime = com_eventTime; // still down
    }
}

static void IN_KLookDown(void) { KeyDown(&in_klook); }
static void IN_KLookUp(void) { KeyUp(&in_klook); }
static void IN_UpDown(void) { KeyDown(&in_up); }
static void IN_UpUp(void) { KeyUp(&in_up); }
static void IN_DownDown(void) { KeyDown(&in_down); }
static void IN_DownUp(void) { KeyUp(&in_down); }
static void IN_LeftDown(void) { KeyDown(&in_left); }
static void IN_LeftUp(void) { KeyUp(&in_left); }
static void IN_RightDown(void) { KeyDown(&in_right); }
static void IN_RightUp(void) { KeyUp(&in_right); }
static void IN_ForwardDown(void) { KeyDown(&in_forward); }
static void IN_ForwardUp(void) { KeyUp(&in_forward); }
static void IN_BackDown(void) { KeyDown(&in_back); }
static void IN_BackUp(void) { KeyUp(&in_back); }
static void IN_LookupDown(void) { KeyDown(&in_lookup); }
static void IN_LookupUp(void) { KeyUp(&in_lookup); }
static void IN_LookdownDown(void) { KeyDown(&in_lookdown); }
static void IN_LookdownUp(void) { KeyUp(&in_lookdown); }
static void IN_MoveleftDown(void) { KeyDown(&in_moveleft); }
static void IN_MoveleftUp(void) { KeyUp(&in_moveleft); }
static void IN_MoverightDown(void) { KeyDown(&in_moveright); }
static void IN_MoverightUp(void) { KeyUp(&in_moveright); }
static void IN_SpeedDown(void) { KeyDown(&in_speed); }
static void IN_SpeedUp(void) { KeyUp(&in_speed); }
static void IN_StrafeDown(void) { KeyDown(&in_strafe); }
static void IN_StrafeUp(void) { KeyUp(&in_strafe); }
static void IN_DropwDown(void) { KeyDown(&in_dropw); }
static void IN_DropwUp(void) { KeyUp(&in_dropw); }

// +dropw: query whether modifier is active (used by cmd.c).
bool CL_IsDropwActive(void) { return (in_dropw.state & 1) != 0; }

/* Sentinel "key" used to occupy an in_speed.down[] slot while zoom
 * injects +speed. Distinct from 0 (empty) and from -1 (console-typed
 * manual). Keeps our injection in lockstep with real +speed binds
 * held in parallel — if the user also has shift bound to +speed,
 * both slots can be populated and the state counter resolves
 * correctly. */
#define ZOOM_WALK_INJECT_KEY (-42)

static bool s_zoom_walk_injected;

static void zoom_walk_inject_press(void)
{
    kbutton_t *b = &in_speed;

    if (s_zoom_walk_injected)
        return;
    if (b->down[0] == ZOOM_WALK_INJECT_KEY || b->down[1] == ZOOM_WALK_INJECT_KEY)
        return;

    if (!b->down[0])
        b->down[0] = ZOOM_WALK_INJECT_KEY;
    else if (!b->down[1])
        b->down[1] = ZOOM_WALK_INJECT_KEY;
    else
        return;         // both slots held by real keys — don't stomp

    if (!(b->state & 1)) {
        b->downtime = com_eventTime ? com_eventTime : 1;
        b->state |= 1 + 2;    // down + impulse down
        mv_key_event(b, com_eventTime, true);
    }
    s_zoom_walk_injected = true;
}

static void zoom_walk_inject_release(void)
{
    kbutton_t *b = &in_speed;

    if (!s_zoom_walk_injected)
        return;

    if (b->down[0] == ZOOM_WALK_INJECT_KEY)
        b->down[0] = 0;
    else if (b->down[1] == ZOOM_WALK_INJECT_KEY)
        b->down[1] = 0;

    if (!b->down[0] && !b->down[1] && (b->state & 1)) {
        unsigned uptime = com_eventTime;
        if (uptime > b->downtime)
            b->msec += uptime - b->downtime;
        else
            b->msec += 10;
        b->state &= ~1;
        mv_key_event(b, com_eventTime, false);
    }
    s_zoom_walk_injected = false;
}

static void IN_ZoomDown(void)
{
    KeyDown(&in_zoom);
    if (cl_zoom_walk && cl_zoom_walk->integer)
        zoom_walk_inject_press();
}

static void IN_ZoomUp(void)
{
    KeyUp(&in_zoom);
    /* Release regardless of current cvar state — if we injected
     * at press time we must release, even if the cvar was toggled
     * off mid-hold. `zoom_walk_inject_release` is idempotent. */
    zoom_walk_inject_release();
}

static void IN_AttackDown(void)
{
    KeyDown(&in_attack);

    if (cl_instantpacket->integer && cls.state == ca_active && !cls.demo.playback) {
        cl.sendPacketNow = true;
    }
}

static void IN_AttackUp(void)
{
    KeyUp(&in_attack);
}

static void IN_UseDown(void)
{
    KeyDown(&in_use);

    if (cl_instantpacket->integer && cls.state == ca_active && !cls.demo.playback) {
        cl.sendPacketNow = true;
    }
}

static void IN_UseUp(void)
{
    KeyUp(&in_use);
}

static void IN_Impulse(void)
{
    in_impulse = Q_atoi(Cmd_Argv(1));
}

static void IN_CenterView(void)
{
    cl.viewangles[PITCH] = -SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[PITCH]);
}

/* TEST-ONLY deterministic aim (Codex BLOCK-4 harness): timed +lookup turns
 * scale with the uncapped frame rate, so a scripted pitch varied run to run
 * and the rail-reflection pairing was unreproducible.  This sets the exact
 * eye pitch the way centerview does; it changes nothing unless invoked. */
static void IN_SetPitch(void)
{
    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <degrees>\n", Cmd_Argv(0));
        return;
    }
    cl.viewangles[PITCH] = Q_clipf(Q_atof(Cmd_Argv(1)), -89.0f, 89.0f)
                         - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[PITCH]);
}

static void IN_MLookDown(void)
{
    in_mlooking = true;
}

static void IN_MLookUp(void)
{
    in_mlooking = false;

    if (!freelook->integer && lookspring->integer)
        IN_CenterView();
}

/*
===============
CL_KeyState

Returns the fraction of the frame that the key was down
===============
*/
static float CL_KeyState(const kbutton_t *key)
{
    int k = mv_sampling ? mv_key_index(key) : -1;
    if (k >= 0)
        return mv_key_fraction[k];

    unsigned msec = key->msec;

    if (key->state & 1) {
        // still down
        if (com_eventTime > key->downtime) {
            msec += com_eventTime - key->downtime;
        }
    }

    // special case for instant packet
    if (!cl.cmd.msec) {
        return (float)(key->state & 1);
    }

    return Q_clipf((float)msec / cl.cmd.msec, 0, 1);
}

//==========================================================================

static float autosens_x;
static float autosens_y;

/*
================
CL_MouseMove_Q2PRO

Current (default) Q2PRO-X mouse transform path. Byte-for-byte identical
to the pre-`cl_mouse_behavior_mode` implementation — full m_filter +
sqrt-speed * m_accel + m_autosens pipeline, with Q2PRO-X lookstrafe
semantics (`lookstrafe && !in_mlooking`). TZ §Requirement 1: this path
MUST NOT regress when `cl_mouse_behavior_mode == 0`.
================
*/
static void CL_MouseMove_Q2PRO(void)
{
    int dx, dy;
    float mx, my;
    float speed;

    if (!vid || !vid->get_mouse_motion) {
        return;
    }
    if (cls.key_dest & (KEY_MENU | KEY_CONSOLE)) {
        return;
    }
    if (!vid->get_mouse_motion(&dx, &dy)) {
        return;
    }

    if (dx || dy) CL_EsportsInput();
    if (m_filter->integer) {
        mx = (dx + input.old_dx) * 0.5f;
        my = (dy + input.old_dy) * 0.5f;
    } else {
        mx = dx;
        my = dy;
    }

    input.old_dx = dx;
    input.old_dy = dy;

    if (!mx && !my) {
        return;
    }

    Cvar_ClampValue(m_accel, 0, 1);

    speed = sqrtf(mx * mx + my * my);
    speed = sensitivity->value + speed * m_accel->value;

    mx *= speed;
    my *= speed;

    if (m_autosens->integer) {
        mx *= cl.fov_x * autosens_x;
        my *= cl.fov_y * autosens_y;
    }

    /* Q2PRO-X hold-to-zoom — apply the shared zoom sensitivity
     * scale on TOP of the base m_filter / m_accel / m_autosens
     * transform. `CL_ZoomSensScale` returns 1.0 for both axes
     * when zoom is idle, so this branch is a cheap no-op in the
     * common case. Uses the same alpha the render FOV uses. */
    {
        float zoom_base_x, zoom_base_y;
        float zoom_sx, zoom_sy;
        CL_ZoomRenderBaseFovs(&zoom_base_x, &zoom_base_y);
        CL_ZoomSensScale(zoom_base_x, zoom_base_y, &zoom_sx, &zoom_sy);
        mx *= zoom_sx;
        my *= zoom_sy;
    }

// add mouse X/Y movement
    if ((in_strafe.state & 1) || (lookstrafe->integer && !in_mlooking)) {
        cl.mousemove[1] += m_side->value * mx;
    } else {
        cl.viewangles[YAW] -= m_yaw->value * mx;
    }

    if ((in_mlooking || freelook->integer) && !(in_strafe.state & 1)) {
        cl.viewangles[PITCH] += m_pitch->value * my;
    } else {
        cl.mousemove[0] -= m_forward->value * my;
    }
}

/*
================
CL_MouseMove_R1Q2

Compatibility path for players migrating from R1Q2. Drops the Q2PRO-X
`m_accel` acceleration term and `m_autosens` FOV scaling, and flips
lookstrafe semantics to the classic `lookstrafe && in_mlooking` rule
(R1Q2 `in_win.c`: `if ((in_strafe.state & 1) || (lookstrafe->intvalue
&& mlooking))`). The Y axis keeps the standard pitch/forward split
(R1Q2 has the same rule there).

This helper does NOT choose the Windows backend — that split lives in
`Win_GetMouseMotion` which reads `cl_mouse_behavior_mode` directly and
switches between the raw-input accumulator and the legacy
cursor-centered poll. The two backends never blend: only one produces
the dx/dy read here.
================
*/
static void CL_MouseMove_R1Q2(void)
{
    int dx, dy;
    float mx, my;

    if (!vid || !vid->get_mouse_motion) {
        return;
    }
    if (cls.key_dest & (KEY_MENU | KEY_CONSOLE)) {
        return;
    }
    if (!vid->get_mouse_motion(&dx, &dy)) {
        return;
    }

    if (dx || dy) CL_EsportsInput();
    if (m_filter->integer) {
        mx = (dx + input.old_dx) * 0.5f;
        my = (dy + input.old_dy) * 0.5f;
    } else {
        mx = dx;
        my = dy;
    }

    input.old_dx = dx;
    input.old_dy = dy;

    if (!mx && !my) {
        return;
    }

    /* R1Q2 transform — bare multiply by sensitivity. No m_accel,
     * no m_autosens, no FOV scaling. */
    mx *= sensitivity->value;
    my *= sensitivity->value;

    /* Q2PRO-X hold-to-zoom — zoom sensitivity is an EXTRA layer on
     * top of the R1Q2 base transform, so the feature works in both
     * mouse behaviour modes while keeping the R1Q2 baseline
     * byte-for-byte unchanged when zoom is idle. */
    {
        float zoom_base_x, zoom_base_y;
        float zoom_sx, zoom_sy;
        CL_ZoomRenderBaseFovs(&zoom_base_x, &zoom_base_y);
        CL_ZoomSensScale(zoom_base_x, zoom_base_y, &zoom_sx, &zoom_sy);
        mx *= zoom_sx;
        my *= zoom_sy;
    }

    /* R1Q2 lookstrafe semantics: mouse X goes to strafe when mlooking
     * (opposite of Q2PRO-X which routes to strafe when NOT mlooking).
     *
     * Follow-up pass — quantize mouse contribution to sidemove /
     * forwardmove at the mouse stage, not later during the final
     * `cl.cmd.forwardmove = move[0]` int conversion. R1Q2 `in_win.c`
     * assigns `cmd.sidemove += m_side->value * mouse_x` directly into
     * a signed short field, so sub-unit mouse contributions are
     * truncated BEFORE they mix with keyboard move. Q2PRO-X by
     * contrast accumulates floats in `cl.mousemove[]` and only
     * truncates after adding keyboard move, which leaves a small but
     * player-perceptible mismatch on mixed keyboard+mouse strafe
     * and forward input. Casting to int here matches R1Q2's
     * float-to-short truncation semantics (both round toward zero).
     * Viewangles stay float — R1Q2 also keeps pitch/yaw as float. */
    if ((in_strafe.state & 1) || (lookstrafe->integer && in_mlooking)) {
        cl.mousemove[1] += (int)(m_side->value * mx);
    } else {
        cl.viewangles[YAW] -= m_yaw->value * mx;
    }

    /* Y axis — same rule in both modes. Same quantization note as
     * the X-axis forwardmove branch above. */
    if ((in_mlooking || freelook->integer) && !(in_strafe.state & 1)) {
        cl.viewangles[PITCH] += m_pitch->value * my;
    } else {
        cl.mousemove[0] -= (int)(m_forward->value * my);
    }
}

/*
================
CL_MouseMove

Dispatch to the active mouse-behaviour path based on
`cl_mouse_behavior_mode`. Default (0) = Q2PRO-X, 1 = R1Q2 compatibility.
================
*/
static void CL_MouseMove(void)
{
    int mode = cl_mouse_behavior_mode ? cl_mouse_behavior_mode->integer : 0;
    if (mode == 1)
        CL_MouseMove_R1Q2();
    else
        CL_MouseMove_Q2PRO();
}


/*
================
CL_AdjustAngles

Moves the local angle positions
================
*/
static void CL_AdjustAngles(int msec)
{
    float speed;

    if (mv_button_held(&in_speed))
        speed = msec * cl_anglespeedkey->value * 0.001f;
    else
        speed = msec * 0.001f;

    if (!(mv_button_held(&in_strafe))) {
        cl.viewangles[YAW] -= speed * cl_yawspeed->value * CL_KeyState(&in_right);
        cl.viewangles[YAW] += speed * cl_yawspeed->value * CL_KeyState(&in_left);
    }
    if (mv_button_held(&in_klook)) {
        cl.viewangles[PITCH] -= speed * cl_pitchspeed->value * CL_KeyState(&in_forward);
        cl.viewangles[PITCH] += speed * cl_pitchspeed->value * CL_KeyState(&in_back);
    }

    cl.viewangles[PITCH] -= speed * cl_pitchspeed->value * CL_KeyState(&in_lookup);
    cl.viewangles[PITCH] += speed * cl_pitchspeed->value * CL_KeyState(&in_lookdown);
}

/*
================
CL_BaseMove

Build the intended movement vector
================
*/
static void CL_BaseMove(vec3_t move)
{
    if (mv_button_held(&in_strafe)) {
        move[1] += cl_sidespeed->value * CL_KeyState(&in_right);
        move[1] -= cl_sidespeed->value * CL_KeyState(&in_left);
    }

    move[1] += cl_sidespeed->value * CL_KeyState(&in_moveright);
    move[1] -= cl_sidespeed->value * CL_KeyState(&in_moveleft);

    move[2] += cl_upspeed->value * CL_KeyState(&in_up);
    move[2] -= cl_upspeed->value * CL_KeyState(&in_down);

    if (!(mv_button_held(&in_klook))) {
        move[0] += cl_forwardspeed->value * CL_KeyState(&in_forward);
        move[0] -= cl_forwardspeed->value * CL_KeyState(&in_back);
    }

// adjust for speed key / running
    if ((mv_button_held(&in_speed)) ^ cl_run->integer) {
        VectorScale(move, 2, move);
    }
}

static void CL_ClampSpeed(vec3_t move)
{
    const float speed = 400;    // default (maximum) running speed

    move[0] = Q_clipf(move[0], -speed, speed);
    move[1] = Q_clipf(move[1], -speed, speed);
    move[2] = Q_clipf(move[2], -speed, speed);
}

static void CL_ClampPitch(void)
{
    float pitch, angle;

    pitch = SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[PITCH]);
    angle = cl.viewangles[PITCH] + pitch;

    if (angle < -180)
        angle += 360; // wrapped
    if (angle > 180)
        angle -= 360; // wrapped

    angle = Q_clipf(angle, -89, 89);
    cl.viewangles[PITCH] = angle - pitch;
}

/*
=================
CL_UpdateCmd

Updates msec, angles and builds interpolated movement vector for local prediction.
Doesn't touch command forward/side/upmove, these are filled by CL_FinalizeCmd.
=================
*/
void CL_UpdateCmd(int msec)
{
    VectorClear(cl.localmove);

    if (sv_paused->integer) {
        return;
    }

    // add to milliseconds of time to apply the move
    cl.cmd.msec += msec;

    // Fixed movement integrates keyboard angles at command boundaries.
    if (!cl_fixedmove->integer)
        CL_AdjustAngles(msec);

    // get basic movement from keyboard
    CL_BaseMove(cl.localmove);

    // Keep mouse angular motion separate from timestamped keyboard turns.
    vec3_t before_mouse;
    VectorCopy(cl.viewangles, before_mouse);
    CL_MouseMove();
    VectorSubtract(cl.viewangles, before_mouse, mv_mouse_angles);

    // add accumulated mouse forward/side movement
    cl.localmove[0] += cl.mousemove[0];
    cl.localmove[1] += cl.mousemove[1];

    // clamp to server defined max speed
    CL_ClampSpeed(cl.localmove);

    CL_ClampPitch();

    cl.cmd.angles[0] = ANGLE2SHORT(cl.viewangles[0]);
    cl.cmd.angles[1] = ANGLE2SHORT(cl.viewangles[1]);
    cl.cmd.angles[2] = ANGLE2SHORT(cl.viewangles[2]);
}

static void m_autosens_changed(cvar_t *self)
{
    float fov;

    if (self->value > 90.0f && self->value <= 179.0f)
        fov = self->value;
    else
        fov = 90.0f;

    autosens_x = 1.0f / fov;
    autosens_y = 1.0f / V_CalcFov(fov, 4, 3);
}

/* -----------------------------------------------------------------------
 * Q2PRO-X hold-to-zoom — shared transition state.
 *
 * One shared alpha [0..1] drives BOTH the render FOV and the mouse
 * sensitivity so they never desync: 0 = at the live base FOV, 1 =
 * fully at `cl_zoom_fov`. Alpha is advanced once per frame in
 * `CL_ZoomAlpha()`, idempotent on `cls.realtime` so multiple callers
 * per frame return the same value.
 *
 * `cl_zoom_time == 0` snaps; `> 0` eases in/out at `1/time` alpha per
 * second (same duration both directions).
 *
 * Public helpers:
 *   - `CL_ZoomEffectiveFovX(base)` → zoom-blended FOV for rendering
 *   - `CL_ZoomSensScale(fx, fy, &sx, &sy)` → mouse-sens multipliers
 *
 * Zoom target is clamped so it never exceeds the live base FOV (the
 * feature is zoom-IN only; a wider-than-base result would be a
 * user-misconfiguration footgun).
 * ----------------------------------------------------------------------- */

static float    zoom_alpha;
static unsigned zoom_last_update_ms;

static void CL_ZoomRenderBaseFovs(float *out_x, float *out_y)
{
    float width = scr_vrect.width > 0 ? scr_vrect.width : 4.0f;
    float height = scr_vrect.height > 0 ? scr_vrect.height : 3.0f;
    float fov_x = cl.fov_x;
    float fov_y = cl.fov_y;

    if (cl_adjustfov && cl_adjustfov->integer) {
        fov_y = cl.fov_y;
        fov_x = V_CalcFov(fov_y, height, width);
    } else {
        fov_x = cl.fov_x;
        fov_y = V_CalcFov(fov_x, width, height);
    }

    if (out_x) *out_x = fov_x;
    if (out_y) *out_y = fov_y;
}

static void CL_ZoomUpdateState(void)
{
    unsigned now = cls.realtime;
    if (now == zoom_last_update_ms)
        return;
    float dt_sec = cls.frametime;
    if (dt_sec < 0.0f) dt_sec = 0.0f;
    zoom_last_update_ms = now;

    float target = (in_zoom.state & 1) ? 1.0f : 0.0f;
    float time_sec = cl_zoom_time ? cl_zoom_time->value : 0.0f;
    if (time_sec <= 0.0f) {
        zoom_alpha = target;
        return;
    }

    float rate = 1.0f / time_sec;
    float step = rate * dt_sec;
    if (target > zoom_alpha) {
        zoom_alpha += step;
        if (zoom_alpha > target) zoom_alpha = target;
    } else if (target < zoom_alpha) {
        zoom_alpha -= step;
        if (zoom_alpha < target) zoom_alpha = target;
    }
    if (zoom_alpha < 0.0f) zoom_alpha = 0.0f;
    if (zoom_alpha > 1.0f) zoom_alpha = 1.0f;
}

float CL_ZoomAlpha(void)
{
    CL_ZoomUpdateState();
    return zoom_alpha;
}

/* Returns true while the +zoom bind is physically held. Edge-driven
 * (doesn't look at the transition alpha) so consumers that must
 * flip instantly on key down/up — e.g. the zoom crosshair swap in
 * SCR_DrawCrosshair — don't lag behind cl_zoom_time. */
bool CL_ZoomIsHeld(void)
{
    return (in_zoom.state & 1) != 0;
}

/* Forward decls for accessors exposed by renderer/main.c. */
extern int  glr_framebuffer_rebuild_count_for_diag_(void);
extern bool glr_framebuffer_bloom_on_for_diag_(void);
extern bool glr_framebuffer_volclouds_on_for_diag_(void);
extern bool glr_framebuffer_pp_on_for_diag_(void);
extern bool glr_avfx_stars_post_alive_for_diag_(void);
extern bool glr_avfx_godrays_post_alive_for_diag_(void);
extern bool glr_avfx_lightning_force_post_alive_for_diag_(void);
extern bool glr_avfx_volclouds_post_alive_for_diag_(void);
extern bool glr_avfx_stars_pass_alive_for_diag_(void);
extern bool R_AvfxStarsPass_HasStencilMask(void);
extern int  R_AvfxStarsPass_DrawnCount(void);
static float CL_ZoomTargetFov(float base_fov);

/* Codex round-5 diagnostic command 2026-06-01.  Prints the full zoom
 * pipeline state + the post-process flags that could plausibly cost
 * frame time during a held +zoom.  PO test recipe: hold `mouse2`
 * with stars/AVFX in different states, run `zoom_info` after
 * release, and compare the FBO rebuild counter delta. */
static void CL_ZoomInfo_f(void)
{
    float base_fov_x  = cl.refdef.fov_x;
    float base_fov_y  = cl.refdef.fov_y;
    float alpha       = CL_ZoomAlpha();
    bool  held        = CL_ZoomIsHeld();
    float target      = CL_ZoomTargetFov(base_fov_x);
    float effective_x = CL_ZoomEffectiveFovX(base_fov_x);
    float sx = 1.0f, sy = 1.0f;
    CL_ZoomSensScale(base_fov_x, base_fov_y, &sx, &sy);
    float ztime  = cl_zoom_time ? cl_zoom_time->value : 0.0f;
    int   zwalk  = cl_zoom_walk ? cl_zoom_walk->integer : 0;
    int   zsmode = cl_zoom_sensitivity_mode ? cl_zoom_sensitivity_mode->integer : 0;
    float zsens  = cl_zoom_sensitivity ? cl_zoom_sensitivity->value : 0.0f;

    Com_Printf("---- zoom_info (Codex round-5) ----\n");
    Com_Printf("input:        held=%d  alpha=%.3f  cl_zoom_time=%.3fs (ramp rate=%.1f/s)\n",
               held ? 1 : 0, (double)alpha, (double)ztime,
               ztime > 0.0f ? (double)(1.0f / ztime) : 0.0);
    Com_Printf("fov:          base_x=%.2f  base_y=%.2f  target=%.2f  effective_x=%.2f\n",
               (double)base_fov_x, (double)base_fov_y,
               (double)target, (double)effective_x);
    Com_Printf("sens:         scale_x=%.3f  scale_y=%.3f  mode=%d  cl_zoom_sensitivity=%.3f\n",
               (double)sx, (double)sy, zsmode, (double)zsens);
    Com_Printf("walk:         cl_zoom_walk=%d  injected_active=%d\n",
               zwalk, s_zoom_walk_injected ? 1 : 0);
    Com_Printf("timing:       cls.realtime=%u  cls.frametime=%.4f\n",
               cls.realtime, (double)cls.frametime);
    Com_Printf("framebuffer:  rebuild_count=%d (cumulative)  bloom_on=%d  volclouds_on=%d  pp_on=%d\n",
               glr_framebuffer_rebuild_count_for_diag_(),
               glr_framebuffer_bloom_on_for_diag_() ? 1 : 0,
               glr_framebuffer_volclouds_on_for_diag_() ? 1 : 0,
               glr_framebuffer_pp_on_for_diag_() ? 1 : 0);
    Com_Printf("postprocess:  stars_post_alive=%d  godrays_post_alive=%d  lightning_force_post=%d  volclouds_post=%d\n",
               glr_avfx_stars_post_alive_for_diag_() ? 1 : 0,
               glr_avfx_godrays_post_alive_for_diag_() ? 1 : 0,
               glr_avfx_lightning_force_post_alive_for_diag_() ? 1 : 0,
               glr_avfx_volclouds_post_alive_for_diag_() ? 1 : 0);
    Com_Printf("stars_pass:   pass_alive=%d  has_stencil=%d  drawn_last=%d\n",
               glr_avfx_stars_pass_alive_for_diag_() ? 1 : 0,
               R_AvfxStarsPass_HasStencilMask() ? 1 : 0,
               R_AvfxStarsPass_DrawnCount());
    Com_Printf("hint:         hold mouse2, then run zoom_info — rebuild_count delta should be 0 across the held state\n");
    Com_Printf("-----------------------------------\n");
}

/* Resolve the zoom target FOV for the given base, clamped so it
 * never exceeds the base (zoom-IN only) and never drops below a
 * sane minimum (1°). Returned value is the zoom-fully-engaged FOV. */
static float CL_ZoomTargetFov(float base_fov)
{
    float zoom = cl_zoom_fov ? cl_zoom_fov->value : 40.0f;
    if (zoom < 1.0f)       zoom = 1.0f;
    if (zoom > base_fov)   zoom = base_fov;   /* no zoom-OUT */
    return zoom;
}

float CL_ZoomEffectiveFovX(float base_fov_x)
{
    float alpha = CL_ZoomAlpha();
    if (alpha <= 0.0f || base_fov_x <= 0.0f)
        return base_fov_x;
    float target = CL_ZoomTargetFov(base_fov_x);
    return base_fov_x + (target - base_fov_x) * alpha;
}

/* Sensitivity scale per mouse-move axis. Writes 1.0 to both outs when
 * zoom is idle. Auto mode uses tangent-space ratios (the geometrically
 * correct relationship for projection-space pointer feel). Manual mode
 * lerps from 1.0 at no-zoom to `cl_zoom_sensitivity / sensitivity` at
 * full zoom. Manual returns the same value on both axes because the
 * user-facing cvar is a single number; auto returns identical numbers
 * too, because `cl.fov_y` is derived from `cl.fov_x` via the same
 * aspect ratio — but keeping the per-axis signature matches the TZ's
 * contract and leaves room for future axis-independent tweaks. */
void CL_ZoomSensScale(float base_fov_x, float base_fov_y,
                      float *out_sx, float *out_sy)
{
    if (out_sx) *out_sx = 1.0f;
    if (out_sy) *out_sy = 1.0f;

    float alpha = CL_ZoomAlpha();
    if (alpha <= 0.0f) return;

    int mode = cl_zoom_sensitivity_mode
             ? cl_zoom_sensitivity_mode->integer : 0;

    if (mode == 1 && cl_zoom_sensitivity && sensitivity) {
        /* Manual mode — public contract: `cl_zoom_sensitivity` is
         * the desired full-zoom sensitivity in the same user-facing
         * units as `sensitivity`. At alpha=0 multiplier is 1.0; at
         * alpha=1 multiplier is `cl_zoom_sensitivity / sensitivity`.
         * Clamp to a sane range to avoid division blow-up when the
         * user sets `sensitivity` near zero. */
        float base_sens = sensitivity->value;
        if (base_sens < 0.01f) base_sens = 0.01f;
        float full = cl_zoom_sensitivity->value / base_sens;
        if (full < 0.0f)  full = 0.0f;
        if (full > 10.0f) full = 10.0f;
        float s = 1.0f + (full - 1.0f) * alpha;
        if (out_sx) *out_sx = s;
        if (out_sy) *out_sy = s;
        return;
    }

    /* Auto mode (default) — tangent-space ratio per axis.
     * Formula from the TZ: sx = tan(eff_fov_x / 2) / tan(base_fov_x / 2).
     * Using degrees -> radians: tan(deg/2) = tanf(deg * PI/360). */
    if (base_fov_x > 0.0f) {
        float eff_x = CL_ZoomEffectiveFovX(base_fov_x);
        float tan_base = tanf(base_fov_x * (M_PI / 360.0f));
        if (tan_base > 0.0001f) {
            float tan_eff = tanf(eff_x * (M_PI / 360.0f));
            if (out_sx) *out_sx = tan_eff / tan_base;
        }
    }
    if (base_fov_y > 0.0f) {
        float tan_base_y = tanf(base_fov_y * (M_PI / 360.0f));
        if (base_fov_x > 0.0f && tan_base_y > 0.0001f) {
            float tan_base_x = tanf(base_fov_x * (M_PI / 360.0f));
            float eff_y = base_fov_y;
            if (tan_base_x > 0.0001f) {
                float target_x = CL_ZoomTargetFov(base_fov_x);
                float tan_target_x = tanf(target_x * (M_PI / 360.0f));
                float aspect = tan_base_x / tan_base_y;
                if (aspect > 0.0001f) {
                    float target_y = atanf(tan_target_x / aspect) *
                                     (360.0f / M_PI);
                    eff_y = base_fov_y + (target_y - base_fov_y) * alpha;
                }
            }
            float tan_eff_y = tanf(eff_y * (M_PI / 360.0f));
            if (out_sy) *out_sy = tan_eff_y / tan_base_y;
        }
    }
}

/*
=================
CL_MovementFeelInfo_f

Print resolved movement feel state: requested mode, applied backend,
fixedmove status, predict mode, step smoothing mode.
=================
*/
static void CL_MovementFeelInfo_f(void)
{
    int feel_req = cl_movement_feel_mode ? cl_movement_feel_mode->integer : 0;
    const char *feel_name = (feel_req == 1) ? "r1q2-like" : "q2pro";
    int fm_req = cl_fixedmove ? cl_fixedmove->integer : 0;

    /* Resolve concrete applied timing path */
    const char *applied_path;
    if (fm_req)
        applied_path = "fixedmove 10ms scheduler (both feel modes)";
    else if (feel_req == 1)
        applied_path = "r1q2-like phys_frame";
    else
        applied_path = "legacy phys_frame";

    Com_Printf("--- Q2PRO-X movement feel ---\n");
    Com_Printf("  cl_movement_feel_mode: %d (%s)\n", feel_req, feel_name);
    Com_Printf("  applied timing path:   %s\n", applied_path);

    Com_Printf("  cl_fixedmove:          requested=%d, applied=%s\n",
               fm_req, fm_req ? "YES (10ms scheduler)" : "NO (legacy phys_frame)");

    cvar_t *pmode = Cvar_FindVar("cl_predict_move_mode");
    cvar_t *smode = Cvar_FindVar("cl_step_smoothing_mode");
    Com_Printf("  cl_predict_move_mode:  %d (%s)\n",
               pmode ? pmode->integer : 0,
               (pmode && pmode->integer == 1) ? "legacy" : "modern");
    Com_Printf("  cl_step_smoothing_mode: %d\n", smode ? smode->integer : 0);
}

/* TEST-ONLY deterministic aim, yaw axis (same rationale as IN_SetPitch). */
static void IN_SetYaw(void)
{
    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <degrees>\n", Cmd_Argv(0));
        return;
    }
    cl.viewangles[YAW] = Q_atof(Cmd_Argv(1))
                       - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[YAW]);
}

static const cmdreg_t c_input[] = {
    { "centerview", IN_CenterView },
    { "cl_q2px_setpitch", IN_SetPitch },
    { "cl_q2px_setyaw", IN_SetYaw },
    { "+moveup", IN_UpDown },
    { "-moveup", IN_UpUp },
    { "+movedown", IN_DownDown },
    { "-movedown", IN_DownUp },
    { "+left", IN_LeftDown },
    { "-left", IN_LeftUp },
    { "+right", IN_RightDown },
    { "-right", IN_RightUp },
    { "+forward", IN_ForwardDown },
    { "-forward", IN_ForwardUp },
    { "+back", IN_BackDown },
    { "-back", IN_BackUp },
    { "+lookup", IN_LookupDown },
    { "-lookup", IN_LookupUp },
    { "+lookdown", IN_LookdownDown },
    { "-lookdown", IN_LookdownUp },
    { "+strafe", IN_StrafeDown },
    { "-strafe", IN_StrafeUp },
    { "+moveleft", IN_MoveleftDown },
    { "-moveleft", IN_MoveleftUp },
    { "+moveright", IN_MoverightDown },
    { "-moveright", IN_MoverightUp },
    { "+speed", IN_SpeedDown },
    { "-speed", IN_SpeedUp },
    { "+attack", IN_AttackDown },
    { "-attack", IN_AttackUp },
    { "+use", IN_UseDown },
    { "-use", IN_UseUp },
    { "impulse", IN_Impulse },
    { "+klook", IN_KLookDown },
    { "-klook", IN_KLookUp },
    { "+mlook", IN_MLookDown },
    { "-mlook", IN_MLookUp },
    { "in_restart", IN_Restart_f },
    { "+dropw", IN_DropwDown },
    { "-dropw", IN_DropwUp },
    { "+zoom", IN_ZoomDown },
    { "-zoom", IN_ZoomUp },
    { "zoom_info", CL_ZoomInfo_f },
    { "movementfeel_info", CL_MovementFeelInfo_f },
    { NULL }
};

/*
============
CL_RegisterInput
============
*/
void CL_RegisterInput(void)
{
    Cmd_Register(c_input);

    cl_nodelta = Cvar_Get("cl_nodelta", "0", 0);
    cl_maxpackets = Cvar_Get("cl_maxpackets", "30", 0);
    cl_fuzzhack = Cvar_Get("cl_fuzzhack", "0", 0);
    cl_packetdup = Cvar_Get("cl_packetdup", "1", 0);
#if USE_DEBUG
    cl_showpackets = Cvar_Get("cl_showpackets", "0", 0);
#endif
    cl_instantpacket = Cvar_Get("cl_instantpacket", "1", 0);
    cl_batchcmds = Cvar_Get("cl_batchcmds", "1", 0);

    cl_fixedmove       = Cvar_Get("cl_fixedmove",       "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_fixedmove->changed = cl_fixedmove_changed;
    cl_fixedmove_debug = Cvar_Get("cl_fixedmove_debug", "0", CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-05-16 — fixedmove-aware wait + diagnostic.
     * Default 1 per Codex review follow-up: `cl_fixedmove` is already
     * the Q2PRO-X default movement clock, so gameplay `wait` aliases
     * should match the same 10 ms cadence by default.  Users can flip
     * to 0 for legacy outer-frame timing.  Debug stays default 0. */
    cl_fixedmove_wait_mode  = Cvar_Get("cl_fixedmove_wait_mode",  "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_fixedmove_wait_debug = Cvar_Get("cl_fixedmove_wait_debug", "0", CVAR_Q2PROXCFG_GLOBAL);

    cl_movement_feel_mode = Cvar_Get("cl_movement_feel_mode", "0", CVAR_Q2PROXCFG_GLOBAL);

    cl_upspeed = Cvar_Get("cl_upspeed", "200", 0);
    cl_forwardspeed = Cvar_Get("cl_forwardspeed", "200", 0);
    cl_sidespeed = Cvar_Get("cl_sidespeed", "200", 0);
    cl_yawspeed = Cvar_Get("cl_yawspeed", "140", 0);
    /* Q2PRO-X: NOT a cheat.  It is the vertical twin of `cl_yawspeed`, which
     * has never been one, and it gives a keyboard player nothing a mouse does
     * not already give - so requiring `cheats 1` only punished keyboard aim. */
    cl_pitchspeed = Cvar_Get("cl_pitchspeed", "150", 0);
    cl_anglespeedkey = Cvar_Get("cl_anglespeedkey", "1.5", CVAR_CHEAT);
    cl_run = Cvar_Get("cl_run", "1", CVAR_ARCHIVE);

    /* Q2PRO-X: promote mouse-surface cvars on the Mouse & Zoom page to
     * CVAR_Q2PROXCFG_GLOBAL so they persist in baseq2/q2pro-x/q2pro-x.cfg
     * (this user's setup treats q2config.cfg as effectively read-only;
     * CVAR_ARCHIVE alone wasn't enough). Covers everything visible on
     * the Mouse & Zoom menu: sensitivity, m_pitch, m_yaw, m_filter,
     * m_accel, m_autosens, freelook. lookspring / lookstrafe / m_forward
     * / m_side are not on that page and are left on their original
     * flags. */
    freelook = Cvar_Get("freelook", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    lookspring = Cvar_Get("lookspring", "0", CVAR_ARCHIVE);
    lookstrafe = Cvar_Get("lookstrafe", "0", CVAR_ARCHIVE);
    sensitivity = Cvar_Get("sensitivity", "3", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    m_pitch = Cvar_Get("m_pitch", "0.022", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    m_yaw = Cvar_Get("m_yaw", "0.022", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    m_forward = Cvar_Get("m_forward", "1", 0);
    m_side = Cvar_Get("m_side", "1", 0);
    m_filter = Cvar_Get("m_filter", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    m_accel = Cvar_Get("m_accel", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* m_autosens: numeric, not boolean. 0 = off; any non-zero = on, with
     * the base FOV taken from the value when in [91, 179] else default 90.
     * Only applied in the q2pro mouse path (cl_mouse_behavior_mode=0).
     * See m_autosens_changed below. */
    m_autosens = Cvar_Get("m_autosens", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    m_autosens->changed = m_autosens_changed;
    m_autosens_changed(m_autosens);

    /* Q2PRO-X mouse behaviour mode (compatibility toggle for migrants
     * from R1Q2). Global archived so the choice survives restart and
     * moves between mods. Defaults to 0 (q2pro) — current behaviour
     * stays byte-for-byte. */
    cl_mouse_behavior_mode = Cvar_Get("cl_mouse_behavior_mode", "0",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* R1Q2 compatibility cvars.  Registered so that importing an R1Q2 cfg
     * that contains these settings does not discard them as unknown cvars.
     * Only active when cl_mouse_behavior_mode = 1.
     *   m_directinput 0 → legacy cursor source (donor R1Q2 default)
     *   m_directinput 1/2 → the same Raw Input source (no DirectInput API)
     * m_fixaccel: when non-zero on the legacy path, Windows mouse
     * acceleration curves are suppressed via SPI_SETMOUSE while grabbed.
     * Default "0" matches donor R1Q2 b7904 implicit default.  Both sit on
     * the Mouse & Zoom page now, so they persist like cl_mouse_behavior_mode
     * in the Q2PRO-X GLOBAL config; an older cfg that sets them still loads. */
    Cvar_Get("m_directinput", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("m_fixaccel",    "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Q2PRO-X hold-to-zoom cvars (see CL_Zoom* helpers above).
     * All four are global-scoped so the user's configured zoom FOV,
     * sensitivity mode/value, and transition time persist across
     * mods via the Q2PRO-X config, independent of the live `fov`
     * cvar which this feature deliberately leaves alone. */
    cl_zoom_fov = Cvar_Get("cl_zoom_fov", "40",
                           CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_sensitivity_mode =
        Cvar_Get("cl_zoom_sensitivity_mode", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_sensitivity =
        Cvar_Get("cl_zoom_sensitivity", "1.0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_time = Cvar_Get("cl_zoom_time", "0.0",
                            CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Default OFF — zoom does NOT force walk unless the user opts in. */
    cl_zoom_walk = Cvar_Get("cl_zoom_walk", "0",
                            CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}

/*
=================
CL_FixedMove_BeginFrame

Called once per outer CL_Frame() to capture the input interval endpoint
and view angles before CL_UpdateCmd.
=================
*/
void CL_FixedMove_BeginFrame(void)
{
    mv_cmds_this_frame = 0;
    /* Capture view angles before CL_UpdateCmd applies this outer frame's
     * angle delta.  Used by CL_FixedMove_Tick to interpolate sub-cmd angles. */
    VectorCopy(cl.viewangles, mv_angle_start);
    /* Reference time for per-subwindow key synthesis.  Key events processed
     * before this call have their timestamps in the same com_eventTime domain. */
    mv_frame_end_time = com_eventTime;
}

/* Fixed 10 ms command clock. Rendering may supply several windows at once;
 * only complete windows consume key history, and prediction samples the
 * remaining window without discarding it. */
void CL_FixedMove_Tick(int elapsed)
{
    if (sv_paused->integer || cls.state != ca_active) {
        CL_FixedMove_Reset();
        CL_FinalizeCmd();
        return;
    }
    int carry = mv_accumulator;
    /* Match the engine's existing unreasonable-frame policy. Ordinary
     * low-FPS frames (including 100 ms at 10 FPS) must retain all time. */
    if (elapsed > 250)
        elapsed = 100;
    mv_accumulator += max(elapsed, 0);

    /* Number of full 10 ms cmds this call will emit. */
    int n_cmds = mv_accumulator / 10;

    unsigned frame_begin = mv_frame_end_time - (unsigned)elapsed;
    unsigned frame_origin = frame_begin - (unsigned)carry;
    unsigned angle_begin = frame_begin;
    float mouse_move[2] = { cl.mousemove[0] - mv_mouse_pending[0],
                            cl.mousemove[1] - mv_mouse_pending[1] };
    if (!mv_angles_valid) {
        VectorCopy(mv_angle_start, mv_angles_committed);
        mv_angles_valid = true;
    } else {
        /* Preserve explicit angle commands/server transitions between frames,
         * while discarding our own speculative display of the partial step. */
        for (int j = 0; j < 3; j++)
            mv_angles_committed[j] += mv_angle_start[j] - mv_angles_displayed[j];
    }
    VectorCopy(mv_angles_committed, cl.viewangles);

    for (int i = 0; i < n_cmds; i++) {
        unsigned boundary = frame_origin + (unsigned)((i + 1) * 10);
        unsigned angle_msec = boundary - angle_begin;
        float fraction = elapsed > 0 ? angle_msec / (float)elapsed : 0;
        mv_synth_window(boundary - 10, boundary, false);
        CL_AdjustAngles(10);
        for (int j = 0; j < 3; j++) {
            cl.viewangles[j] += mv_mouse_angle_pending[j] + fraction * mv_mouse_angles[j];
            mv_mouse_angle_pending[j] = 0;
        }
        CL_ClampPitch();
        VectorCopy(cl.viewangles, mv_angles_committed);
        for (int j = 0; j < 3; j++)
            cl.cmd.angles[j] = ANGLE2SHORT(cl.viewangles[j]);
        angle_begin = boundary;
        for (int j = 0; j < 2; j++) {
            cl.mousemove[j] = mouse_move[j] * fraction + mv_mouse_pending[j];
            mv_mouse_pending[j] = 0;
        }

        cl.cmd.msec = 10;
        mv_synth_window(frame_origin + (unsigned)(i * 10),
                        frame_origin + (unsigned)((i + 1) * 10), true);
        CL_FinalizeCmd();
        mv_sampling = false;
        /* Keep batched packet frames below the protocol's 5-bit count even
         * after a slow frame following a throttled send. */
        if (cl.cmdNumber - cl.lastTransmitCmdNumber >= MAX_PACKET_USERCMDS - 1)
            CL_SendCmd();
        M_FRAMES++;
        mv_accumulator -= 10;

        /* Advance movement aliases on the command clock. Their timestamp
         * is the boundary just completed, even inside a slow render frame. */
        if (cl_fixedmove_wait_mode && cl_fixedmove_wait_mode->integer
         && cls.state == ca_active) {
            unsigned waitcount_before = cmd_buffer.waitCount;
            Cbuf_Frame(&cmd_buffer);
            bool drained = false;
            unsigned cursize_before = cmd_buffer.cursize;
            if (cmd_buffer.waitCount == 0 && cmd_buffer.cursize > 0) {
                mv_alias_clock = true;
                mv_alias_time = frame_origin + (unsigned)((i + 1) * 10);
                Cbuf_Execute(&cmd_buffer);
                VectorCopy(cl.viewangles, mv_angles_committed);
                mv_alias_clock = false;
                drained = true;
                if (!cl_fixedmove->integer || sv_paused->integer || cls.state != ca_active) {
                    CL_FixedMove_Reset();
                    memset(&cl.cmd, 0, sizeof(cl.cmd));
                    return;
                }
            }
            if (cl_fixedmove_wait_debug && cl_fixedmove_wait_debug->integer) {
                /* Level 1: only print when something interesting happened
                 *   — wait counter was non-zero before the decrement, or
                 *     the queue had pending commands.  Idle frames
                 *     (no movement alias running) stay silent so the
                 *     200-prints/sec console flood that produced visible
                 *     freezes in PO's q2dm8 repro disappears.
                 * Level 2: print every sub-cmd unconditionally (verbose
                 *     trace for problem cases where the idle baseline
                 *     also matters).
                 *
                 * cl.cmd has been zeroed by the `clear:` label inside
                 * CL_FinalizeCmd, so read the just-stored cmd from the
                 * ring.  `in_up.state & 1` survives KeyClear's impulse-
                 * only clear and reports the current held bit. */
                bool interesting = (waitcount_before > 0 || cursize_before > 0);
                if (interesting || cl_fixedmove_wait_debug->integer >= 2) {
                    int u = cl.cmds[cl.cmdNumber & CMD_MASK].upmove;
                    int held_up = (in_up.state & 1) ? 1 : 0;
                    Com_Printf("fixedmove_wait: subcmd=%d/%d wait %u->%u cursize %u%s upmove=%d in_up.held=%d\n",
                               i + 1, n_cmds,
                               waitcount_before, cmd_buffer.waitCount,
                               cursize_before,
                               drained ? " DRAIN" : "",
                               u, held_up);
                }
            }
        }
    }

    unsigned angle_msec = mv_frame_end_time - angle_begin;
    float fraction = elapsed > 0 ? angle_msec / (float)elapsed : 0;
    VectorCopy(mv_angles_committed, cl.viewangles);
    mv_synth_window(frame_origin + (unsigned)(n_cmds * 10), mv_frame_end_time, false);
    CL_AdjustAngles(mv_accumulator);
    for (int j = 0; j < 3; j++) {
        mv_mouse_angle_pending[j] += fraction * mv_mouse_angles[j];
        cl.viewangles[j] += mv_mouse_angle_pending[j];
    }
    CL_ClampPitch();
    VectorCopy(cl.viewangles, mv_angles_displayed);
    for (int j = 0; j < 2; j++) {
        mv_mouse_pending[j] += mouse_move[j] * fraction;
        cl.mousemove[j] = mv_mouse_pending[j];
    }

    cl.cmd.msec = mv_accumulator;
    mv_synth_window(frame_origin + (unsigned)(n_cmds * 10),
                    mv_frame_end_time, false);
    VectorClear(cl.localmove);
    CL_BaseMove(cl.localmove);
    cl.localmove[0] += cl.mousemove[0];
    cl.localmove[1] += cl.mousemove[1];
    CL_ClampSpeed(cl.localmove);
    mv_sampling = false;
    for (int j = 0; j < 3; j++)
        cl.cmd.angles[j] = ANGLE2SHORT(cl.viewangles[j]);

    if (mv_step_count) {
        usercmd_t pending = cl.cmd;
        pending.forwardmove = cl.localmove[0];
        pending.sidemove = cl.localmove[1];
        pending.upmove = cl.localmove[2];
        pending.buttons = (in_attack.state & 3 ? BUTTON_ATTACK : 0)
                        | (in_use.state & 3 ? BUTTON_USE : 0);
        if (cls.key_dest == KEY_GAME && Key_AnyKeyDown())
            pending.buttons |= BUTTON_ANY;
        pending.impulse = in_impulse;
        if (!mv_same_controls(&pending, &mv_step_pending[0])) {
            mv_flush_steps();
        }
    }
}

/*
=================
CL_FinalizeCmd

Builds the actual movement vector for sending to server. Assumes that msec
and angles are already set for this frame by CL_UpdateCmd.
=================
*/
void CL_FinalizeCmd(void)
{
    vec3_t move;
    /* Weapon actions use the same timestamped window as movement. Reading
     * the final outer-frame kbutton state here fires early during catch-up
     * and loses taps preceding the last render frame. */
    bool attacking = mv_button_active(&in_attack);
    bool attack_pressed = mv_button_pressed(&in_attack);

    /* Command buffer ticks once per outer client frame.
     * When cl_fixedmove emits N synthetic 10 ms cmds from one outer frame,
     * only the first finalization runs the tick — otherwise wait/alias
     * counters would decrement N times per outer frame instead of once.
     *
     * Q2PRO-X 2026-05-16 — `cl_fixedmove_wait_mode 1` opts the gameplay
     * `cmd_buffer` out of this once-per-outer-frame restriction and onto
     * a once-per-10ms-sub-cmd cadence so movement aliases like the PO
     * double-jump (`+moveup; wait; wait; wait; -moveup; ...`) keep their
     * edges on the 10 ms movement-tick clock regardless of outer FPS.
     * In that mode the Cbuf_Frame call for cmd_buffer is driven from
     * CL_FixedMove_Tick instead — see the new block below.
     * `cl_cmdbuf` stays on legacy once-per-outer-frame cadence in both
     * modes (TZ §4 — server stuffcmd sequencing untouched). */
    bool wait_mode_active = cl_fixedmove_wait_mode
                         && cl_fixedmove_wait_mode->integer
                         && cl_fixedmove->integer
                         && cls.state == ca_active
                         && !sv_paused->integer;

    if (!cl_fixedmove->integer || mv_cmds_this_frame == 0) {
        if (!wait_mode_active)
            Cbuf_Frame(&cmd_buffer);
        Cbuf_Frame(&cl_cmdbuf);
    }

    if (cls.state != ca_active) {
        goto clear; // not talking to a server
    }

    if (sv_paused->integer) {
        goto clear;
    }

//
// figure button bits
//
    if (attacking)
        cl.cmd.buttons |= BUTTON_ATTACK;
    if (mv_button_active(&in_use))
        cl.cmd.buttons |= BUTTON_USE;

    if (cls.key_dest == KEY_GAME && Key_AnyKeyDown()) {
        cl.cmd.buttons |= BUTTON_ANY;
    }

    if (cl.cmd.msec > 250) {
        cl.cmd.msec = 100;        // time was unreasonable
    }

    /* Instrumentation: record finalized cmd timing for cl_fixedmove_debug.
     * No behavioral effect — Patch 1 only observes the legacy cadence. */
    mv_last_cmd_msec = cl.cmd.msec;
    mv_cmds_this_frame++;
    if (cl_fixedmove_debug->integer) {
        const char *proto_tag = (cls.serverProtocol >= PROTOCOL_VERSION_Q2PRO)
                                ? "36[batched]"
                                : (cls.serverProtocol == PROTOCOL_VERSION_R1Q2)
                                  ? "35[default]" : "34[default]";
        Com_Printf("fixedmove: cmd_msec=%d cmds/f=%d proto=%s fixedmove=%d\n",
                   cl.cmd.msec, mv_cmds_this_frame, proto_tag,
                   cl_fixedmove->integer);
    }

    // rebuild the movement vector
    VectorClear(move);

    // get basic movement from keyboard
    CL_BaseMove(move);

    // add mouse forward/side movement
    move[0] += cl.mousemove[0];
    move[1] += cl.mousemove[1];

    // clamp to server defined max speed
    CL_ClampSpeed(move);

    // store the movement vector
    cl.cmd.forwardmove = move[0];
    cl.cmd.sidemove = move[1];
    cl.cmd.upmove = move[2];

    cl.cmd.impulse = in_impulse;

    // Only fixed movement can join samples; the legacy path stays unchanged.
    if (cl_fixedmove->integer)
        mv_queue_step(&cl.cmd);
    else
        mv_store_cmd(&cl.cmd);

clear:
    // clear pending cmd
    memset(&cl.cmd, 0, sizeof(cl.cmd));

    // clear all states
    cl.mousemove[0] = 0;
    cl.mousemove[1] = 0;

    /* ghost rocket prediction: must read state BEFORE clearing the just-pressed bit */
    Ghost_OnFireCmd(attack_pressed, attacking);

    in_attack.state &= ~2;
    in_use.state &= ~2;

    KeyClear(&in_right);
    KeyClear(&in_left);

    KeyClear(&in_moveright);
    KeyClear(&in_moveleft);

    KeyClear(&in_up);
    KeyClear(&in_down);

    KeyClear(&in_forward);
    KeyClear(&in_back);

    KeyClear(&in_lookup);
    KeyClear(&in_lookdown);

    in_impulse = 0;
}

bool CL_CommandPacketCapBypassed(void)
{
    /* Same exception used by the sender for each fresh fixedmove command. */
    return cl_fixedmove && cl_fixedmove->integer &&
           !(cls.serverProtocol == PROTOCOL_VERSION_Q2PRO &&
             cl_batchcmds && cl_batchcmds->integer);
}

int CL_EffectiveMaxPackets(void)
{
    int requested = cl_maxpackets ? cl_maxpackets->integer : 0;
    if (!requested)
        return 0; /* user selected unlimited */
    int floor = CL_ServerTiming_CommandPacketFloor(CL_NominalCommandRate());
    return max(max(requested, 10), floor);
}

static inline bool ready_to_send(void)
{
    if (cl_fixedmove->integer &&
        cl.cmdNumber - cl.lastTransmitCmdNumber >= MAX_PACKET_USERCMDS - 1)
        return true;

    unsigned msec;

    if (cl.sendPacketNow) {
        return true;
    }
    if (cls.netchan.message.cursize || cls.netchan.reliable_ack_pending) {
        return true;
    }

    /* Patch 6: on protocol 34/35, cl_maxpackets would throttle authoritative
     * movement updates to ~30/sec even though cl_fixedmove generates 10ms
     * cmds at 100Hz.  The server executes only the newest cmd in each packet,
     * so stacking cmds between sends means wasted movement.  When cl_fixedmove
     * is active and there is a new unsent cmd, bypass the rate limiter so each
     * 10ms cmd gets its own packet.  The batched (protocol 36) path is handled
     * elsewhere and is unaffected. */
    if (CL_CommandPacketCapBypassed() &&
        cl.cmdNumber > cl.lastTransmitCmdNumberReal) {
        return true;
    }

    if (!cl_maxpackets->integer) {
        return true;
    }

    if (cl_maxpackets->integer < 10) {
        Cvar_Set("cl_maxpackets", "10");
    }

    msec = 1000 / CL_EffectiveMaxPackets();
    if (msec) {
        msec = 100 / (100 / msec);
    }
    if (cls.realtime - cl.lastTransmitTime < msec) {
        return false;
    }

    return true;
}

static inline bool ready_to_send_hacked(void)
{
    if (!cl_fuzzhack->integer) {
        return true; // packet drop hack disabled
    }

    if (cl.cmdNumber - cl.lastTransmitCmdNumberReal > 2) {
        return true; // can't drop more than 2 cmds
    }

    return ready_to_send();
}

/*
=================
CL_SendDefaultCmd
=================
*/
static void CL_SendDefaultCmd(int cmdNumber)
{
    int cursize q_unused;
    uint32_t checksumIndex;
    usercmd_t *cmd, *oldcmd;
    client_history_t *history;
    int version;

    // archive this packet
    history = &cl.history[cls.netchan.outgoing_sequence & CMD_MASK];
    history->cmdNumber = cmdNumber;
    history->sequence = cls.netchan.outgoing_sequence;
    history->sent = cls.realtime;    // for ping calculation
    history->rcvd = 0;
    history->wire_valid = false;     // stamped only on real wire emission
    /* Q2PRO-X 1.5 Network God — its independent one-shot latch is cleared
     * at EVERY archive site for the same reason: the ring wraps every
     * CMD_BACKUP sequences and cl_fuzzhack can archive a slot whose packet
     * is never transmitted at all. */
    history->ng_wire_valid = false;
    history->ng_wire_consumed = false;
    history->ng_logical_consumed = false;
    history->ng_synthetic = false;

    cl.lastTransmitCmdNumber = cmdNumber;

    // see if we are ready to send this packet
    if (!ready_to_send_hacked()) {
        cls.netchan.outgoing_sequence++; // just drop the packet
        return;
    }

    cl.lastTransmitTime = cls.realtime;
    cl.lastTransmitCmdNumberReal = cmdNumber;

    // begin a client move command
    MSG_WriteByte(clc_move);

    // save the position for a checksum byte
    checksumIndex = 0;
    version = 0;
    if (cls.serverProtocol <= PROTOCOL_VERSION_DEFAULT) {
        checksumIndex = msg_write.cursize;
        SZ_GetSpace(&msg_write, 1);
    } else if (cls.serverProtocol == PROTOCOL_VERSION_R1Q2) {
        version = cls.protocolVersion;
    }

    // let the server know what the last frame we
    // got was, so the next message can be delta compressed
    if (cl_nodelta->integer || !cl.frame.valid /*|| cls.demowaiting*/) {
        MSG_WriteLong(-1);   // no compression
    } else {
        MSG_WriteLong(cl.frame.number);
    }

    // send this and the previous cmds in the message, so
    // if the last packet was dropped, it can be recovered
    cmd = &cl.cmds[(cmdNumber - 2) & CMD_MASK];
    MSG_WriteDeltaUsercmd(NULL, cmd, version);
    MSG_WriteByte(cl.lightlevel);
    oldcmd = cmd;

    cmd = &cl.cmds[(cmdNumber - 1) & CMD_MASK];
    MSG_WriteDeltaUsercmd(oldcmd, cmd, version);
    MSG_WriteByte(cl.lightlevel);
    oldcmd = cmd;

    cmd = &cl.cmds[cmdNumber & CMD_MASK];
    MSG_WriteDeltaUsercmd(oldcmd, cmd, version);
    MSG_WriteByte(cl.lightlevel);

    if (cls.serverProtocol <= PROTOCOL_VERSION_DEFAULT) {
        // calculate a checksum over the move commands
        msg_write.data[checksumIndex] = COM_BlockSequenceCRCByte(
            msg_write.data + checksumIndex + 1,
            msg_write.cursize - checksumIndex - 1,
            cls.netchan.outgoing_sequence);
    }

    P_FRAMES++;

    //
    // deliver the message
    //
    cursize = Netchan_Transmit(&cls.netchan, msg_write.cursize, msg_write.data, 1);
#if USE_DEBUG
    if (cl_showpackets->integer) {
        Com_Printf("%i ", cursize);
    }
#endif

    SZ_Clear(&msg_write);
}

/*
=================
CL_SendBatchedCmd
=================
*/
static void CL_SendBatchedCmd(void)
{
    int i, j, seq, numCmds, numDups;
    q_unused int totalCmds, totalMsec, cursize, bits;
    usercmd_t *cmd, *oldcmd;
    client_history_t *history, *oldest;
    byte *patch;

    // see if we are ready to send this packet
    if (!ready_to_send()) {
        return;
    }

    // archive this packet
    seq = cls.netchan.outgoing_sequence;
    history = &cl.history[seq & CMD_MASK];
    history->cmdNumber = cl.cmdNumber;
    history->sequence = seq;
    history->sent = cls.realtime;    // for ping calculation
    history->rcvd = 0;
    history->wire_valid = false;     // stamped only on real wire emission
    /* Q2PRO-X 1.5 Network God — its independent one-shot latch is cleared
     * at EVERY archive site for the same reason: the ring wraps every
     * CMD_BACKUP sequences and cl_fuzzhack can archive a slot whose packet
     * is never transmitted at all. */
    history->ng_wire_valid = false;
    history->ng_wire_consumed = false;
    history->ng_logical_consumed = false;
    history->ng_synthetic = false;

    cl.lastTransmitTime = cls.realtime;
    cl.lastTransmitCmdNumber = cl.cmdNumber;
    cl.lastTransmitCmdNumberReal = cl.cmdNumber;

    MSG_BeginWriting();

    // begin a client move command
    patch = SZ_GetSpace(&msg_write, 1);

    // let the server know what the last frame we
    // got was, so the next message can be delta compressed
    if (cl_nodelta->integer || !cl.frame.valid /*|| cls.demowaiting*/) {
        *patch = clc_move_nodelta; // no compression
    } else {
        *patch = clc_move_batched;
        MSG_WriteLong(cl.frame.number);
    }

    Cvar_ClampInteger(cl_packetdup, 0, MAX_PACKET_FRAMES - 1);
    /* Q2PRO-X 1.5 Network God — the ONE sink for the command-redundancy
     * control.  `cl_packetdup` is what the player asked for; a live Governor
     * lease on this control makes the session-effective value differ until it
     * is undone, rolled back or the connection generation ends.  Without a
     * lease (and always with Network God off) the getter returns the requested
     * value unchanged, so the datagram is byte-identical to the accepted base.
     * The clamp is repeated because an effective value must be provably inside
     * the protocol bound at the point of USE, not only where it was decided. */
    numDups = Q_clip(CL_NetworkGod_EffectivePacketdup(cl_packetdup->integer),
                     0, MAX_PACKET_FRAMES - 1);

    *patch |= numDups << SVCMD_BITS;

    // send lightlevel
    MSG_WriteByte(cl.lightlevel);

    // send this and the previous cmds in the message, so
    // if the last packet was dropped, it can be recovered
    oldcmd = NULL;
    totalCmds = 0;
    totalMsec = 0;
    for (i = seq - numDups; i <= seq; i++) {
        oldest = &cl.history[(i - 1) & CMD_MASK];
        history = &cl.history[i & CMD_MASK];

        numCmds = history->cmdNumber - oldest->cmdNumber;
        if (numCmds >= MAX_PACKET_USERCMDS) {
            Com_WPrintf("%s: MAX_PACKET_USERCMDS exceeded\n", __func__);
            MSG_BeginWriting();
            break;
        }
        totalCmds += numCmds;
        MSG_WriteBits(numCmds, 5);
        for (j = oldest->cmdNumber + 1; j <= history->cmdNumber; j++) {
            cmd = &cl.cmds[j & CMD_MASK];
            totalMsec += cmd->msec;
            bits = MSG_WriteDeltaUsercmd_Enhanced(oldcmd, cmd);
#if USE_DEBUG
            if (cl_showpackets->integer == 3) {
                MSG_ShowDeltaUsercmdBits_Enhanced(bits);
            }
#endif
            oldcmd = cmd;
        }
    }

    MSG_FlushBits();

    P_FRAMES++;

    //
    // deliver the message
    //
    /* Q2PRO-X 1.5 Network God — the EXACT size of the clc_move command
     * message and the redundancy count it carried.  One more packetdup step
     * costs about one command frame, so the overhead guard must divide this
     * measured payload rather than the whole datagram, whose header and
     * checksum are not duplicated.  Cheap no-op while Network God is off. */
    CL_NetworkGod_OnCommandPayload((unsigned)msg_write.cursize, numDups);

    cursize = Netchan_Transmit(&cls.netchan, msg_write.cursize, msg_write.data, 1);
#if USE_DEBUG
    if (cl_showpackets->integer == 1) {
        Com_Printf("%i(%i) ", cursize, totalCmds);
    } else if (cl_showpackets->integer == 2) {
        Com_Printf("%i(%i) ", cursize, totalMsec);
    } else if (cl_showpackets->integer == 3) {
        Com_Printf(" | ");
    }
#endif

    SZ_Clear(&msg_write);
}

static void CL_SendKeepAlive(void)
{
    client_history_t *history;
    int cursize q_unused;

    // archive this packet
    history = &cl.history[cls.netchan.outgoing_sequence & CMD_MASK];
    history->cmdNumber = cl.cmdNumber;
    history->sequence = cls.netchan.outgoing_sequence;
    history->sent = cls.realtime;    // for ping calculation
    history->rcvd = 0;
    history->wire_valid = false;     // stamped only on real wire emission
    /* Q2PRO-X 1.5 Network God — its independent one-shot latch is cleared
     * at EVERY archive site for the same reason: the ring wraps every
     * CMD_BACKUP sequences and cl_fuzzhack can archive a slot whose packet
     * is never transmitted at all. */
    history->ng_wire_valid = false;
    history->ng_wire_consumed = false;
    history->ng_logical_consumed = false;
    history->ng_synthetic = false;

    cl.lastTransmitTime = cls.realtime;
    cl.lastTransmitCmdNumber = cl.cmdNumber;
    cl.lastTransmitCmdNumberReal = cl.cmdNumber;

    cursize = Netchan_Transmit(&cls.netchan, 0, NULL, 1);
#if USE_DEBUG
    if (cl_showpackets->integer) {
        Com_Printf("%i ", cursize);
    }
#endif
}

static void CL_SendUserinfo(void)
{
    char userinfo[MAX_INFO_STRING];
    cvar_t *var;
    int i;

    if (cls.userinfo_modified == MAX_PACKET_USERINFOS) {
        size_t len = Cvar_BitInfo(userinfo, CVAR_USERINFO);
        Com_DDPrintf("%s: %u: full update\n", __func__, com_framenum);
        MSG_WriteByte(clc_userinfo);
        MSG_WriteData(userinfo, len + 1);
        MSG_FlushTo(&cls.netchan.message);
    } else if (cls.serverProtocol == PROTOCOL_VERSION_Q2PRO) {
        Com_DDPrintf("%s: %u: %d updates\n", __func__, com_framenum,
                     cls.userinfo_modified);
        for (i = 0; i < cls.userinfo_modified; i++) {
            var = cls.userinfo_updates[i];
            MSG_WriteByte(clc_userinfo_delta);
            MSG_WriteString(var->name);
            if (var->flags & CVAR_USERINFO) {
                MSG_WriteString(var->string);
            } else {
                // no longer in userinfo
                MSG_WriteString(NULL);
            }
        }
        MSG_FlushTo(&cls.netchan.message);
    } else {
        Com_WPrintf("%s: update count is %d, should never happen.\n",
                    __func__, cls.userinfo_modified);
    }
}

static void CL_SendReliable(void)
{
    if (Netchan_SeqTooBig(&cls.netchan)) {
        Com_Error(ERR_DROP, "Outgoing sequence too big");
    }

    if (cls.userinfo_modified) {
        CL_SendUserinfo();
        cls.userinfo_modified = 0;
    }

    if (cls.netchan.message.overflowed) {
        SZ_Clear(&cls.netchan.message);
        Com_Error(ERR_DROP, "Reliable message overflowed");
    }
}

void CL_SendCmd(void)
{
    if (cls.state < ca_connected) {
        return; // not talking to a server
    }

    // generate usercmds while playing a demo, but do not send them
    if (cls.demo.playback) {
        return;
    }

    if (cls.state != ca_active || sv_paused->integer) {
        // send a userinfo update if needed
        CL_SendReliable();

        // just keepalive or update reliable
        if (Netchan_ShouldUpdate(&cls.netchan)) {
            CL_SendKeepAlive();
        }

        cl.sendPacketNow = false;
        return;
    }

    // are there any new usercmds to send after all?
    if (cl.lastTransmitCmdNumber == cl.cmdNumber) {
        return; // nothing to send
    }

    // send a userinfo update if needed
    CL_SendReliable();

    if (cls.serverProtocol == PROTOCOL_VERSION_Q2PRO && cl_batchcmds->integer) {
        CL_SendBatchedCmd();
    } else if (cl_fixedmove->integer) {
        /* A legacy clc_move is NOT a batch: its two old commands are only
         * executed after lost packet sequences. Every newly generated fixed
         * step therefore needs its own sequence, including multiple steps
         * produced by one slow render frame. Keep cmdNumber itself unchanged
         * so prediction still sees the complete command ring. */
        int first = max(cl.lastTransmitCmdNumber + 1,
                        cl.cmdNumber - CMD_BACKUP + 3);
        for (int number = first; number <= cl.cmdNumber; number++)
            CL_SendDefaultCmd(number);
    } else {
        CL_SendDefaultCmd(cl.cmdNumber);
    }

    cl.sendPacketNow = false;
}
