/*
 * predict_player.c — client-side prediction of player-generated sounds
 *
 * Detects jump / landing events from the local pmove prediction loop and
 * plays the corresponding sounds immediately, before the server round-trip.
 * The server-confirmed duplicates (svc_sound for jump, EV_FALL* entity events
 * for landings) are suppressed via PredictPlayer_SuppressSound /
 * PredictPlayer_SuppressEntityEvent.
 *
 * Detection mirrors the server-side logic in p_client.c / p_view.c exactly:
 *
 *   Jump  — PMF_JUMP_HELD rising edge while waterlevel == 0
 *            (matches p_client.c:1591 condition)
 *
 *   Land  — PMF_ON_GROUND rising edge while previously airborne;
 *            fall speed → delta = v^2 * 0.0001 → threshold pick:
 *              delta >= 55 → EV_FALLFAR  (*fall1.wav)
 *              delta >= 30 → EV_FALL     (*fall2.wav)
 *              delta >= 15 → EV_FALLSHORT (player/land1.wav)
 *            (matches p_view.c P_FallingDamage thresholds)
 *
 * Suppression design:
 *
 *   Jump — ring buffer of up to SUPP_JUMP_SLOTS timestamps.  Needed because
 *   at high ping multiple predicted jumps can be in flight simultaneously
 *   (e.g. bunnyhop).  A single timestamp would be overwritten by the second
 *   jump and the first server sound would consume it, leaving the second
 *   server sound unsuppressed.
 *
 *   Land — single "any landing" timestamp covering all EV_FALL* variants.
 *   The client and server may compute slightly different delta values from
 *   fixed-point velocity, so the client might predict EV_FALLFAR while the
 *   server sends EV_FALL.  A variant-agnostic window avoids cross-variant
 *   misses.
 */

#include "client.h"
#include "predict_player.h"
#include "ghost.h"

/* -------------------------------------------------------------------------
 * CVARs
 * ---------------------------------------------------------------------- */

static cvar_t *cl_predict_player;
static cvar_t *cl_predict_player_debug;   /* session-only split */

/* -------------------------------------------------------------------------
 * Sound handles (preloaded at level start)
 * ---------------------------------------------------------------------- */

static qhandle_t pp_sfx_jump;    /* *jump1.wav  — gender-specific */
static qhandle_t pp_sfx_land;    /* player/land1.wav  (EV_FALLSHORT) */
static qhandle_t pp_sfx_fall2;   /* *fall2.wav        (EV_FALL) */
static qhandle_t pp_sfx_fall1;   /* *fall1.wav        (EV_FALLFAR) */

/* Configstring sound indices — used in SuppressSound to match only the exact
 * sounds we predicted.  -1 means not found (suppression disabled for safety). */
static int pp_sfx_jump_cs_idx;  /* *jump1.wav  — CHAN_VOICE */
static int pp_sfx_fall1_cs_idx; /* *fall1.wav  — CHAN_AUTO (EV_FALLFAR) */
static int pp_sfx_fall2_cs_idx; /* *fall2.wav  — CHAN_AUTO (EV_FALL) */
static int pp_sfx_land_cs_idx;  /* player/land1.wav — CHAN_AUTO (EV_FALLSHORT) */

/* -------------------------------------------------------------------------
 * Per-command de-duplication
 *
 * CL_PredictMovement() re-runs ALL unacknowledged commands each frame.
 * We track the last cmdnum for which each sound was predicted so that
 * the same event is only played once across repeated passes.
 * ---------------------------------------------------------------------- */

static unsigned last_jump_cmd;
static unsigned last_land_cmd;

/* Timestamp of the last predicted landing.  Prevents re-firing across server
 * frames when the server still reports "in-air" (not yet acknowledged landing):
 *   frame N  : server in-air → predict landing at cmd M, last_land_cmd=M
 *   frame N+1: server still in-air → prediction restarts, detects landing at
 *              cmd M' > M → last_land_cmd check passes → fires again (BUG)
 * Cooldown blocks this for the RTT window. */
#define PRED_LAND_COOLDOWN_MS   800
static unsigned last_land_predict_time;

/* -------------------------------------------------------------------------
 * Suppression state
 * ---------------------------------------------------------------------- */

#define PRED_SUPPRESS_WINDOW_MS 1200    /* max RTT we cover */

/* Jump suppression ring buffer.
 * At high ping (e.g. 320ms) a bunnyhop produces multiple in-flight predicted
 * sounds before any server confirmation arrives.  Store one slot per pending
 * jump; the oldest valid slot is consumed when the server sound arrives. */
#define SUPP_JUMP_SLOTS 4
static unsigned supp_jump_times[SUPP_JUMP_SLOTS]; /* ring, head=oldest */
static int      supp_jump_head;   /* index of oldest entry */
static int      supp_jump_count;  /* how many entries are live */

/* Landing suppression ring buffer — same design as jump buffer.
 * Needed because multiple landings can overlap in flight at high ping:
 * e.g. small hop server-event arrives AFTER big fall client-prediction,
 * consuming the single slot and leaving the fall unsuppressed.
 * Each predicted landing pushes one slot; each server EV_FALL* pops one. */
#define SUPP_LAND_SLOTS 4
static unsigned supp_land_times[SUPP_LAND_SLOTS];
static int      supp_land_head;
static int      supp_land_count;

/* =========================================================================
 * Internal helpers
 * ====================================================================== */

static bool pp_active(void)
{
    return cl_predict_player && cl_predict_player->integer
           && Ghost_PingGateBaseOpen()
           && cls.state == ca_active && !cls.demo.playback;
}

/* Q2PRO-X 2026-08-09 — the diagnostic half of this cvar lives in its own
 * session-only control now.  Legacy `cl_predict_player 2` is still accepted
 * from a live console for compatibility (see the registration below), but it
 * is never serialized: writers only ever see the persistent 0/1 baseline. */
static bool pp_debug(void)
{
    return cl_predict_player_debug && cl_predict_player_debug->integer != 0;
}

static void pp_push_jump_supp(void)
{
    if (supp_jump_count < SUPP_JUMP_SLOTS) {
        int slot = (supp_jump_head + supp_jump_count) % SUPP_JUMP_SLOTS;
        supp_jump_times[slot] = cls.realtime;
        supp_jump_count++;
    }
    /* If buffer is full (>4 jumps in flight), silently drop oldest to make room */
    else {
        supp_jump_times[supp_jump_head] = cls.realtime;
        supp_jump_head = (supp_jump_head + 1) % SUPP_JUMP_SLOTS;
    }
}

static void pp_play_jump(void)
{
    if (!pp_sfx_jump)
        return;
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_VOICE,
                 pp_sfx_jump, 1.0f, ATTN_NORM, 0, WSG_PLAYER);
    pp_push_jump_supp();
}

static void pp_play_land(int pre_vz)
{
    /* Convert fixed-point velocity to world units and compute delta
     * using the same formula as p_view.c P_FallingDamage():
     *   delta = fall_speed_wu^2 * 0.0001
     * pre_vz is negative (falling), we want the magnitude. */
    float fall_speed = -(float)pre_vz * 0.125f;  /* wu/s, positive */
    if (fall_speed <= 0)
        return;

    float delta = fall_speed * fall_speed * 0.0001f;
    if (delta < 15.0f)
        return;  /* too soft — only a footstep, not predicted here */

    last_land_predict_time = cls.realtime;

    if (delta >= 55.0f) {
        if (pp_debug()) Com_Printf("pp: PREDICT EV_FALLFAR delta=%.1f vz=%d slots=%d\n", delta, pre_vz, supp_land_count);
        if (pp_sfx_fall1)
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                         pp_sfx_fall1, 1.0f, ATTN_NORM, 0, WSG_PLAYER);
    } else if (delta >= 30.0f) {
        if (pp_debug()) Com_Printf("pp: PREDICT EV_FALL delta=%.1f vz=%d slots=%d\n", delta, pre_vz, supp_land_count);
        if (pp_sfx_fall2)
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                         pp_sfx_fall2, 1.0f, ATTN_NORM, 0, WSG_PLAYER);
    } else {
        if (pp_debug()) Com_Printf("pp: PREDICT EV_FALLSHORT delta=%.1f vz=%d slots=%d\n", delta, pre_vz, supp_land_count);
        if (pp_sfx_land)
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                         pp_sfx_land, 1.0f, ATTN_NORM, 0, WSG_PLAYER);
    }
    /* Push a suppression slot for this predicted landing. */
    if (supp_land_count < SUPP_LAND_SLOTS) {
        int slot = (supp_land_head + supp_land_count) % SUPP_LAND_SLOTS;
        supp_land_times[slot] = cls.realtime;
        supp_land_count++;
    } else {
        /* Buffer full: overwrite oldest */
        supp_land_times[supp_land_head] = cls.realtime;
        supp_land_head = (supp_land_head + 1) % SUPP_LAND_SLOTS;
    }
}

/* =========================================================================
 * Public API
 * ====================================================================== */

void PredictPlayer_Init(void)
{
    cl_predict_player = Cvar_Get("cl_predict_player", "1", CVAR_Q2PROXCFG_GLOBAL);
    /* The debug control is classified session-only, so the common policy layer
     * strips every persistence bit from it; it can be enabled from the command
     * line, a live console/keybinding or the menu, never from a cfg. */
    cl_predict_player_debug = Cvar_Get("cl_predict_player_debug", "0", 0);

    /* One-way legacy translation: a persisted `2` was the old way to ask for
     * diagnostics.  Keep the user's product intent (prediction ON) and drop the
     * diagnostic, which must not survive a restart.  A deliberate live console
     * `cl_predict_player 2` still turns diagnostics on for THIS session, but
     * the value written back is the 0/1 baseline. */
    if (cl_predict_player->integer >= 2) {
        const bool from_config = Cmd_FromConfig();

        Cvar_SetInteger(cl_predict_player, 1, FROM_CODE);
        if (!from_config) {
            Cvar_SetInteger(cl_predict_player_debug, 1, FROM_CODE);
            Com_Printf("cl_predict_player 2 is legacy: prediction stays on and "
                       "diagnostics are enabled for this session only.\n");
        }
    }
    PredictPlayer_Clear();
}

void PredictPlayer_Clear(void)
{
    last_jump_cmd           = 0;
    last_land_cmd           = 0;
    last_land_predict_time  = 0;
    supp_jump_head          = 0;
    supp_jump_count     = 0;
    memset(supp_jump_times, 0, sizeof(supp_jump_times));
    supp_land_head      = 0;
    supp_land_count     = 0;
    memset(supp_land_times, 0, sizeof(supp_land_times));
    pp_sfx_jump_cs_idx  = -1;
    pp_sfx_fall1_cs_idx = -1;
    pp_sfx_fall2_cs_idx = -1;
    pp_sfx_land_cs_idx  = -1;
}

void PredictPlayer_RegisterSounds(void)
{
    pp_sfx_jump  = S_RegisterSound("*jump1.wav");
    pp_sfx_land  = S_RegisterSound("player/land1.wav");
    pp_sfx_fall2 = S_RegisterSound("*fall2.wav");
    pp_sfx_fall1 = S_RegisterSound("*fall1.wav");

    /* Cache configstring indices so SuppressSound can match only the exact
     * sounds we predicted — avoiding eating unrelated sounds on same channel. */
    pp_sfx_jump_cs_idx  = -1;
    pp_sfx_fall1_cs_idx = -1;
    pp_sfx_fall2_cs_idx = -1;
    pp_sfx_land_cs_idx  = -1;
    for (int i = 0; i < cl.csr.max_sounds; i++) {
        const char *cs = cl.configstrings[cl.csr.sounds + i];
        if (!cs[0])
            continue;
        if (!Q_stricmp(cs, "*jump1.wav"))       pp_sfx_jump_cs_idx  = i;
        else if (!Q_stricmp(cs, "*fall1.wav"))  pp_sfx_fall1_cs_idx = i;
        else if (!Q_stricmp(cs, "*fall2.wav"))  pp_sfx_fall2_cs_idx = i;
        else if (!Q_stricmp(cs, "player/land1.wav")) pp_sfx_land_cs_idx = i;
    }
}

void PredictPlayer_CheckStep(const predict_step_t *step)
{
    if (!pp_active())
        return;

    // Jump detection.
    if (!step->pre_jump_held && step->now_jump_held
        && step->waterlevel == 0 && step->cmdnum > last_jump_cmd) {
        last_jump_cmd = step->cmdnum;
        pp_play_jump();
    }

    // Landing detection.
    if (!step->pre_on_ground && step->now_on_ground && step->pre_vz < 0
        && step->cmdnum > last_land_cmd
        && cls.realtime - last_land_predict_time >= PRED_LAND_COOLDOWN_MS) {
        last_land_cmd = step->cmdnum;
        pp_play_land(step->pre_vz);
    }
}

void PredictPlayer_CheckEvents(const pmove_t *pm, bool pre_on_ground,
                                bool pre_jump_held, int pre_vz,
                                unsigned cmdnum)
{
    predict_step_t step = {
        .now_on_ground = !!(pm->s.pm_flags & PMF_ON_GROUND),
        .now_jump_held = !!(pm->s.pm_flags & PMF_JUMP_HELD),
        .waterlevel    = pm->waterlevel,
        .pre_on_ground = pre_on_ground,
        .pre_jump_held = pre_jump_held,
        .pre_vz        = pre_vz,
        .cmdnum        = cmdnum,
    };
    PredictPlayer_CheckStep(&step);
}

/* Consume oldest valid slot from landing ring buffer.
 * Shared by SuppressEntityEvent (entity event path) and SuppressSound (svc_sound path). */
static bool pp_consume_land_slot(void)
{
    while (supp_land_count > 0) {
        unsigned t = supp_land_times[supp_land_head];
        supp_land_head = (supp_land_head + 1) % SUPP_LAND_SLOTS;
        supp_land_count--;
        if (cls.realtime - t <= PRED_SUPPRESS_WINDOW_MS)
            return true;
    }
    return false;
}

bool PredictPlayer_SuppressEntityEvent(int number, int event)
{
    if (pp_debug() && (event == EV_FALLSHORT || event == EV_FALL || event == EV_FALLFAR))
        Com_Printf("pp: SuppressEntityEvent num=%d ev=%d\n", number, event);

    if (!pp_active())
        return false;
    if (number != cl.frame.clientNum + 1)
        return false;

    /* Only care about landing events */
    if (event != EV_FALLSHORT && event != EV_FALL && event != EV_FALLFAR)
        return false;

    return pp_consume_land_slot();
}

bool PredictPlayer_SuppressSound(int number, int channel, int sound_index)
{
    if (!pp_active())
        return false;
    if (number != cl.frame.clientNum + 1)
        return false;

    /* --- CHAN_VOICE: jump sound --- */
    if (channel == CHAN_VOICE) {
        if (pp_sfx_jump_cs_idx < 0 || sound_index != pp_sfx_jump_cs_idx)
            return false;
        while (supp_jump_count > 0) {
            unsigned t = supp_jump_times[supp_jump_head];
            supp_jump_head = (supp_jump_head + 1) % SUPP_JUMP_SLOTS;
            supp_jump_count--;
            if (cls.realtime - t <= PRED_SUPPRESS_WINDOW_MS)
                return true;
        }
        return false;
    }

    /* --- CHAN_AUTO: fall sounds sent via svc_sound ---
     * Q2PRO servers transmit EV_FALL* as svc_sound rather than entity events
     * for the local player (player entity excluded from entity stream).
     * Match *fall1.wav / *fall2.wav / player/land1.wav and consume a slot. */
    if (channel == CHAN_AUTO) {
        if (sound_index < 0)
            return false;
        if (sound_index != pp_sfx_fall1_cs_idx &&
            sound_index != pp_sfx_fall2_cs_idx &&
            sound_index != pp_sfx_land_cs_idx)
            return false;
        if (pp_debug()) Com_Printf("pp: suppress svc_sound fall idx=%d slots=%d\n",
                                   sound_index, supp_land_count);
        return pp_consume_land_slot();
    }

    return false;
}
