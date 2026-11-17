/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Local-SP Snake combat — client half.
 *
 * Responsibilities, and deliberately nothing else:
 *
 *   1. THE GATE.  Combat is impossible outside a loopback single-player session
 *      running our own game DLL, and this is where that is decided on the
 *      client side.  The game DLL repeats every gate authoritatively.
 *   2. THE SERVICE EPOCH.  Once per 100 ms it asks the renderer for the bounded
 *      candidate subset (camera-independent, player-anchored, engaged-pinned),
 *      converts each candidate into one compact Combat Pose, and emits the
 *      whole epoch as ordered chunks that the far side applies ATOMICALLY.
 *   3. THE OUTCOME SINK.  Authoritative outcomes arrive over the private
 *      in-process extension channel — not svc_stufftext — and are handed to the
 *      renderer, which applies them idempotently to the exact identity.
 *
 * It owns no health, no target choice, no damage and no probability.
 */

#include "client.h"
#include "avfx.h"
#include "q2prox_sp_snake_combat_bridge.h"

#define SNC_FLAGS   (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* --- product controls ----------------------------------------------------- */
static cvar_t *snc_master;
static cvar_t *snc_health;
static cvar_t *snc_max_engaged;
static cvar_t *snc_require_los;
static cvar_t *snc_bite_reach;
static cvar_t *snc_attack_monsters;
static cvar_t *snc_attack_monsters_damage;
static cvar_t *snc_attack_monsters_chance;
static cvar_t *snc_attack_monsters_zone;
static cvar_t *snc_attack_monsters_interval;
static cvar_t *snc_attack_player;
static cvar_t *snc_attack_player_damage;
static cvar_t *snc_attack_player_chance;
static cvar_t *snc_attack_player_zone;
static cvar_t *snc_attack_player_interval;
static cvar_t *snc_monster_attack;
static cvar_t *snc_monster_attack_damage;
static cvar_t *snc_monster_attack_chance;
static cvar_t *snc_monster_attack_zone;
static cvar_t *snc_monster_attack_interval;
static cvar_t *snc_monster_retaliate;
/* Session-only diagnostic: default 0, NOT archived, NOT preset-owned, rejected
 * when it appears in a cfg (registered in the session-only name registry).  It
 * costs one integer test on paths that already ran. */
static cvar_t *snc_debug;
static cvar_t *snc_trace;

/* --- session state -------------------------------------------------------- */
static bool     snc_session_live;
static uint32_t snc_token;          /* client session secret, never 0 */
static uint32_t snc_generation;     /* monotonic per combat session */
static uint32_t snc_sequence;       /* Service Epoch sequence, from 1 */
static unsigned snc_next_epoch_ms;

/* Identities the game has confirmed Engaged.  They are pinned into the next
 * candidate subset BEFORE new nearest candidates, which is what makes "look
 * away from an engaged Snake" a no-op and stops a newly visible Snake from
 * evicting a nearer active encounter. */
static uint32_t snc_engaged[Q2PX_SNAKE_COMBAT_MAX];
static int      snc_engaged_count;

/* --- diagnostics (all free when the diagnostic is off) -------------------- */
static unsigned snc_stat_epochs;
static unsigned snc_stat_chunks;
static unsigned snc_stat_poses;
static unsigned snc_stat_wire_bytes;     /* characters actually put on the wire */
static unsigned snc_stat_decoded_bytes;  /* packed pose bytes inside them */
static unsigned snc_stat_outcomes;
static unsigned snc_stat_outcomes_rejected;
static unsigned snc_stat_epoch_us;
static unsigned snc_stat_window_ms;
static unsigned snc_stat_window_wire;
static unsigned snc_stat_peak_wire_per_sec;

static void snc_reset_stats_(void)
{
    snc_stat_epochs = snc_stat_chunks = snc_stat_poses = 0;
    snc_stat_wire_bytes = snc_stat_decoded_bytes = 0;
    snc_stat_outcomes = snc_stat_outcomes_rejected = 0;
    snc_stat_epoch_us = 0;
    snc_stat_window_ms = 0;
    snc_stat_window_wire = 0;
    snc_stat_peak_wire_per_sec = 0;
}

void CL_Q2PX_SnakeCombat_RegisterCvars(void)
{
    if (snc_master)
        return;                                  /* idempotent */
    /* The mode as a whole is default-off.  Enabling the single master produces
     * the complete requested behaviour, because every subordinate direction
     * defaults ON — the user then disables whichever direction they dislike. */
    snc_master                   = Cvar_Get("cl_sp_avfx_snake_combat",                    "0",    SNC_FLAGS);
    snc_health                   = Cvar_Get("cl_sp_avfx_snake_health",                    "40",   SNC_FLAGS);
    snc_max_engaged              = Cvar_Get("cl_sp_avfx_snake_max_engaged",               "16",   SNC_FLAGS);
    snc_require_los              = Cvar_Get("cl_sp_avfx_snake_require_los",               "1",    SNC_FLAGS);
    snc_bite_reach               = Cvar_Get("cl_sp_avfx_snake_bite_reach",                "40",   SNC_FLAGS);
    snc_attack_monsters          = Cvar_Get("cl_sp_avfx_snake_attack_monsters",           "1",    SNC_FLAGS);
    snc_attack_monsters_damage   = Cvar_Get("cl_sp_avfx_snake_attack_monsters_damage",    "20",   SNC_FLAGS);
    snc_attack_monsters_chance   = Cvar_Get("cl_sp_avfx_snake_attack_monsters_chance",    "50",   SNC_FLAGS);
    snc_attack_monsters_zone     = Cvar_Get("cl_sp_avfx_snake_attack_monsters_zone",      "384",  SNC_FLAGS);
    snc_attack_monsters_interval = Cvar_Get("cl_sp_avfx_snake_attack_monsters_interval",  "1.00", SNC_FLAGS);
    snc_attack_player            = Cvar_Get("cl_sp_avfx_snake_attack_player",             "1",    SNC_FLAGS);
    snc_attack_player_damage     = Cvar_Get("cl_sp_avfx_snake_attack_player_damage",      "20",   SNC_FLAGS);
    snc_attack_player_chance     = Cvar_Get("cl_sp_avfx_snake_attack_player_chance",      "50",   SNC_FLAGS);
    snc_attack_player_zone       = Cvar_Get("cl_sp_avfx_snake_attack_player_zone",        "384",  SNC_FLAGS);
    snc_attack_player_interval   = Cvar_Get("cl_sp_avfx_snake_attack_player_interval",    "1.00", SNC_FLAGS);
    snc_monster_attack           = Cvar_Get("cl_sp_avfx_monster_attack_snakes",           "1",    SNC_FLAGS);
    snc_monster_attack_damage    = Cvar_Get("cl_sp_avfx_monster_attack_snakes_damage",    "20",   SNC_FLAGS);
    snc_monster_attack_chance    = Cvar_Get("cl_sp_avfx_monster_attack_snakes_chance",    "50",   SNC_FLAGS);
    snc_monster_attack_zone      = Cvar_Get("cl_sp_avfx_monster_attack_snakes_zone",      "384",  SNC_FLAGS);
    snc_monster_attack_interval  = Cvar_Get("cl_sp_avfx_monster_attack_snakes_interval",  "1.00", SNC_FLAGS);
    snc_monster_retaliate        = Cvar_Get("cl_sp_avfx_monster_retaliate_snakes",        "1",    SNC_FLAGS);
    snc_debug                    = Cvar_Get("cl_sp_avfx_snake_combat_debug",              "0",    0);
    snc_trace                    = Cvar_Get("cl_sp_avfx_snake_combat_trace",              "0",    0);
}

static void snc_defaults_f(void)
{
    /* Page-local: exactly the Snake combat controls, nothing else.  The Wildlife
     * reset still calls the same function, so the two can never drift. */
    CL_Q2PX_SnakeCombat_RegisterCvars();
    CL_Q2PX_SnakeCombat_ResetCvars();
}

void CL_Q2PX_SnakeCombat_ResetCvars(void)
{
    CL_Q2PX_SnakeCombat_RegisterCvars();
    Cvar_Reset(snc_master);
    Cvar_Reset(snc_health);
    Cvar_Reset(snc_max_engaged);
    Cvar_Reset(snc_require_los);
    Cvar_Reset(snc_bite_reach);
    Cvar_Reset(snc_attack_monsters);
    Cvar_Reset(snc_attack_monsters_damage);
    Cvar_Reset(snc_attack_monsters_chance);
    Cvar_Reset(snc_attack_monsters_zone);
    Cvar_Reset(snc_attack_monsters_interval);
    Cvar_Reset(snc_attack_player);
    Cvar_Reset(snc_attack_player_damage);
    Cvar_Reset(snc_attack_player_chance);
    Cvar_Reset(snc_attack_player_zone);
    Cvar_Reset(snc_attack_player_interval);
    Cvar_Reset(snc_monster_attack);
    Cvar_Reset(snc_monster_attack_damage);
    Cvar_Reset(snc_monster_attack_chance);
    Cvar_Reset(snc_monster_attack_zone);
    Cvar_Reset(snc_monster_attack_interval);
    Cvar_Reset(snc_monster_retaliate);
}

bool CL_Q2PX_SnakeCombat_SessionLive(void)
{
    return snc_session_live;
}

/* ------------------------------------------------------------------ */
/* the gate                                                            */

/* Every clause here is repeated authoritatively inside the game DLL.  The
 * client copy exists so a disallowed context costs ZERO commands rather than a
 * command per 100 ms that the far side then throws away. */
static bool snc_context_ok_(void)
{
    if (cls.state != ca_active)
        return false;
    if (cls.demo.playback)
        return false;
    if (cl.maxclients > 1)
        return false;
    /* Only our own Q2PRO-X game DLL implements the far side.  A foreign mod
     * would answer "Unknown server command"; a remote server would never see
     * the command at all because `sv` is a local server console command. */
    if (cl.gamedir[0])
        return false;
    /* A local server must actually be running in this process: `sv` is a local
     * server console command, so without it the epoch would go nowhere. */
    if (!sv_running || !sv_running->integer)
        return false;
    return true;
}

static bool snc_enabled_(void)
{
    CL_Q2PX_SnakeCombat_RegisterCvars();
    if (!snc_master->integer)
        return false;
    /* No Visual Snake, no combat.  The geometric Snake profile lives under the
     * AVFX Surface Materials Wildlife family, and the renderer service returns
     * zero candidates when it is not resident — but checking the master here
     * keeps the OFF state free of even one service call. */
    if (!CL_AVFX_MasterEnabled())
        return false;
    return snc_context_ok_();
}

/* ------------------------------------------------------------------ */
/* session lifecycle                                                   */

static uint32_t snc_new_token_(void)
{
    /* A session secret, not a cryptographic key: it only has to differ from the
     * previous session so a late command from the old session is rejected. */
    uint32_t t = (uint32_t)Sys_Milliseconds() * 0x9e3779b1u;
    t ^= (uint32_t)(uintptr_t)&snc_token;
    t ^= (uint32_t)Q_rand();
    t = t * 0x85ebca6bu + 0x165667b1u;
    return t ? t : 0x5eed1234u;
}

/* IMMEDIATE execution, not Cbuf_AddText.
 *
 * Every epoch is emitted from inside CL_AVFX_AddFrameVisuals, and from that call
 * context `Cbuf_AddText` succeeds while the command buffer never flushes to the
 * loopback game DLL - the AVFX meteor bridge recorded exactly this on
 * 2026-06-04.  The failure is invisible from the client: the session looks live,
 * the epoch counters climb, and the authoritative side simply never hears a
 * word.  Direct execution round-trips to ServerCommand on the same frame. */
static void snc_send_(const char *text)
{
    snc_stat_wire_bytes += (unsigned)strlen(text);
    snc_stat_window_wire += (unsigned)strlen(text);
    Cmd_ExecuteString(&cmd_buffer, text);
}

static void snc_teardown_(const char *reason, bool notify)
{
    if (snc_session_live && notify) {
        snc_send_(va("sv q2px_snake_bye %d %u %u",
                     Q2PX_SNAKE_WIRE_VERSION, snc_token, snc_generation));
    }
    if (snc_session_live && snc_debug && snc_debug->integer)
        Com_Printf("Snake combat: session %u closed (%s)\n",
                   snc_generation, reason ? reason : "?");
    snc_session_live = false;
    snc_token = 0;
    snc_sequence = 0;
    snc_engaged_count = 0;
    memset(snc_engaged, 0, sizeof(snc_engaged));
    snc_next_epoch_ms = 0;
    R_AvfxSurfaceMaterials_ResetSnakeCombat();
}

void CL_Q2PX_SnakeCombat_Clear(const char *reason)
{
    /* Called from the AVFX timeline reset (map change / disconnect / restart).
     * `notify` is false: the far side is already gone or about to be, and a
     * command queued into a dying server buffer is noise. */
    snc_teardown_(reason, false);
    snc_reset_stats_();
}

static void snc_open_session_(void)
{
    snc_generation++;
    if (!snc_generation)
        snc_generation = 1;
    snc_token = snc_new_token_();
    snc_sequence = 0;
    snc_engaged_count = 0;
    memset(snc_engaged, 0, sizeof(snc_engaged));
    /* A fresh session starts from NOTHING on the renderer side too: no stale
     * steering target, no pending lunge, no pin. */
    R_AvfxSurfaceMaterials_ResetSnakeCombat();
    snc_send_(va("sv q2px_snake_hello %d %u %u",
                 Q2PX_SNAKE_WIRE_VERSION, snc_token, snc_generation));
    snc_session_live = true;
    if (snc_debug && snc_debug->integer)
        Com_Printf("Snake combat: session %u opened\n", snc_generation);
}

/* ------------------------------------------------------------------ */
/* engaged bookkeeping                                                 */

static void snc_engaged_add_(uint32_t identity)
{
    for (int i = 0; i < snc_engaged_count; i++)
        if (snc_engaged[i] == identity)
            return;
    if (snc_engaged_count >= Q2PX_SNAKE_COMBAT_MAX)
        return;
    snc_engaged[snc_engaged_count++] = identity;
}

static void snc_engaged_remove_(uint32_t identity)
{
    for (int i = 0; i < snc_engaged_count; i++) {
        if (snc_engaged[i] != identity)
            continue;
        snc_engaged_count--;
        snc_engaged[i] = snc_engaged[snc_engaged_count];
        return;
    }
}

/* ------------------------------------------------------------------ */
/* the local player origin                                             */

/* The ACTUAL player entity origin, never the camera.  A chase/spectator camera
 * or a mirror view must not decide which Snakes are eligible; the player entity
 * position is the one honest anchor. */
/* The authoritative side's interest points for THIS tick.  They live exactly
 * as long as the tick that published them: a stale set would keep steering the
 * candidate subset toward monsters that have died or moved away. */
static vec3_t snc_interest[Q2PX_SNAKE_INTEREST_MAX];
static int    snc_interest_count;

void CL_Q2PX_SnakeCombat_Interest(const float (*points)[3], int count)
{
    if (!points || count <= 0) {
        snc_interest_count = 0;
        return;
    }
    if (count > Q2PX_SNAKE_INTEREST_MAX)
        count = Q2PX_SNAKE_INTEREST_MAX;
    for (int i = 0; i < count; i++)
        VectorCopy(points[i], snc_interest[i]);
    snc_interest_count = count;
}

static void snc_player_origin_(vec3_t out)
{
    int entnum = cl.frame.clientNum + 1;
    if (entnum > 0 && entnum < MAX_EDICTS
        && cl_entities[entnum].serverframe == cl.frame.number) {
        VectorCopy(cl_entities[entnum].current.origin, out);
        return;
    }
    VectorCopy(cl.predicted_origin, out);
}

/* ------------------------------------------------------------------ */
/* the Service Epoch                                                   */

static void snc_service_epoch_(void)
{
    unsigned t0 = Sys_Microseconds();

    r_avfx_snake_combat_request_t req;
    memset(&req, 0, sizeof(req));
    req.enabled = true;
    req.max_engaged = Q2PX_SnakePolicy_ClampEngaged(snc_max_engaged->integer);
    snc_player_origin_(req.player_origin);
    /* The widest acquisition zone any direction may use, plus a margin for the
     * approach: a candidate outside this can never be admitted by the game. */
    float widest = Q2PX_SnakePolicy_ClampZone(snc_attack_monsters_zone->value);
    float other  = Q2PX_SnakePolicy_ClampZone(snc_attack_player_zone->value);
    float mzone  = Q2PX_SnakePolicy_ClampZone(snc_monster_attack_zone->value);
    if (other > widest)  widest = other;
    if (mzone > widest)  widest = mzone;
    req.admit_radius = widest + 256.0f;
    req.interest_count = snc_interest_count;
    for (int i = 0; i < snc_interest_count; i++)
        VectorCopy(snc_interest[i], req.interest[i]);
    req.engaged_count = snc_engaged_count;
    memcpy(req.engaged_identity, snc_engaged,
           sizeof(req.engaged_identity[0]) * (size_t)snc_engaged_count);

    r_avfx_snake_combat_candidate_t cand[Q2PX_SNAKE_COMBAT_MAX];
    int count = R_AvfxSurfaceMaterials_ServiceSnakeCombat(&req, cand,
                                                          Q2PX_SNAKE_COMBAT_MAX);
    if (count < 0)
        count = 0;
    if (count > req.max_engaged)
        count = req.max_engaged;

    /* An epoch with no candidates is still an epoch: it tells the far side that
     * NOTHING is admitted right now, which retires every proxy immediately
     * instead of waiting out the 350 ms freshness latch. */
    int chunks = (count + Q2PX_SNAKE_EPOCH_CHUNK_POSES - 1)
               / Q2PX_SNAKE_EPOCH_CHUNK_POSES;
    if (chunks < 1)
        chunks = 1;
    if (chunks > Q2PX_SNAKE_EPOCH_MAX_CHUNKS)
        chunks = Q2PX_SNAKE_EPOCH_MAX_CHUNKS;

    snc_sequence++;
    for (int c = 0; c < chunks; c++) {
        uint8_t packed[Q2PX_SNAKE_CHUNK_BYTES];
        char text[Q2PX_SNAKE_CHUNK_CHARS + 1];
        int first = c * Q2PX_SNAKE_EPOCH_CHUNK_POSES;
        int n = count - first;
        if (n > Q2PX_SNAKE_EPOCH_CHUNK_POSES)
            n = Q2PX_SNAKE_EPOCH_CHUNK_POSES;
        if (n < 0)
            n = 0;
        for (int i = 0; i < n; i++) {
            const r_avfx_snake_combat_candidate_t *k = &cand[first + i];
            q2px_snake_pose_t pose;
            memset(&pose, 0, sizeof(pose));
            pose.identity = k->identity;
            /* The targetable anchor is the drawn head point, which is exactly
             * where a bite must land and exactly what a monster must be able to
             * hit.  The eight-point body stays inside the renderer. */
            VectorCopy(k->point[0], pose.anchor);
            VectorCopy(k->normal, pose.normal);
            VectorCopy(k->forward, pose.forward);
            pose.speed = k->speed;
            /* Conservative compact hull: wide enough that a stock monster
             * weapon can hit the creature it can see, small enough that it is
             * never mistaken for cover. */
            float extent = k->radius * 1.8f;
            if (extent < 6.0f)  extent = 6.0f;
            if (extent > 32.0f) extent = 32.0f;
            pose.extent = extent;
            pose.radius = k->radius;
            /* The animal's real length: the damage gate has to know what the
             * strike animation already covers. */
            pose.half_length = k->half_length;
            pose.route_state = k->route_state;
            if (!Q2PX_SnakePose_Pack(&pose, packed + i * Q2PX_SNAKE_POSE_BYTES))
                return;
        }
        /* Pad the tail of a short final chunk with zeroed records; the record
         * count is carried explicitly so the far side never reads padding. */
        if (n < Q2PX_SNAKE_EPOCH_CHUNK_POSES)
            memset(packed + n * Q2PX_SNAKE_POSE_BYTES, 0,
                   (size_t)(Q2PX_SNAKE_EPOCH_CHUNK_POSES - n) * Q2PX_SNAKE_POSE_BYTES);

        if (!Q2PX_SnakeWire_Encode(packed, Q2PX_SNAKE_CHUNK_BYTES,
                                   text, sizeof(text)))
            return;
        snc_send_(va("sv q2px_snake_pose %d %u %u %u %d %d %d %s",
                     Q2PX_SNAKE_WIRE_VERSION, snc_token, snc_generation,
                     snc_sequence, c, chunks, n, text));
        snc_stat_chunks++;
        snc_stat_poses += (unsigned)n;
        snc_stat_decoded_bytes += (unsigned)n * Q2PX_SNAKE_POSE_BYTES;
    }
    snc_stat_epochs++;
    snc_stat_epoch_us = Sys_Microseconds() - t0;
}

void CL_Q2PX_SnakeCombat_Frame(void)
{
    CL_Q2PX_SnakeCombat_RegisterCvars();

    if (!snc_enabled_()) {
        if (snc_session_live)
            snc_teardown_("gate closed", true);
        return;
    }
    if (!snc_session_live)
        snc_open_session_();

    unsigned now = Sys_Milliseconds();
    /* Exactly one Service Epoch per 100 ms, independent of render FPS.  A
     * hitch that swallowed several intervals produces ONE epoch, never a burst:
     * the far side wants the current truth, not a backlog. */
    if (snc_next_epoch_ms && (int)(now - snc_next_epoch_ms) < 0)
        return;
    snc_next_epoch_ms = now + Q2PX_SNAKE_EPOCH_INTERVAL_MS;

    snc_service_epoch_();

    /* Rolling one-second traffic window, so the reported peak is a real
     * measurement rather than an average that hides a burst. */
    if (!snc_stat_window_ms)
        snc_stat_window_ms = now;
    if ((int)(now - snc_stat_window_ms) >= 1000) {
        if (snc_stat_window_wire > snc_stat_peak_wire_per_sec)
            snc_stat_peak_wire_per_sec = snc_stat_window_wire;
        snc_stat_window_wire = 0;
        snc_stat_window_ms = now;
    }
}

/* ------------------------------------------------------------------ */
/* the private outcome sink                                            */

bool CL_Q2PX_SnakeCombat_Outcome(const q2px_snake_outcome_t *o)
{
    if (!o || o->magic != Q2PX_SNAKE_OUTCOME_MAGIC)
        return false;
    if (!snc_session_live || o->generation != snc_generation) {
        snc_stat_outcomes_rejected++;
        return false;
    }
    switch ((q2px_snake_outcome_kind_t)o->kind) {
    case Q2PX_SNAKE_OUTCOME_TARGET:
        snc_engaged_add_(o->identity);
        break;
    case Q2PX_SNAKE_OUTCOME_RELEASE:
    case Q2PX_SNAKE_OUTCOME_DEATH:
        snc_engaged_remove_(o->identity);
        break;
    case Q2PX_SNAKE_OUTCOME_BITE:
    case Q2PX_SNAKE_OUTCOME_HIT:
        break;
    default:
        snc_stat_outcomes_rejected++;
        return false;
    }
    snc_stat_outcomes++;
    /* The renderer owns exactly-once application on {generation, sequence} per
     * identity, so a duplicate or reordered record cannot replay a strike. */
    R_AvfxSurfaceMaterials_ApplySnakeCombatOutcome(o);
    if (snc_debug && snc_debug->integer) {
        /* Rate-limited: a bite storm must not become the frame cost. */
        static unsigned last_ms;
        unsigned now = Sys_Milliseconds();
        if ((int)(now - last_ms) >= 250) {
            last_ms = now;
            Com_Printf("Snake combat: outcome kind=%u id=%08x seq=%u amount=%d\n",
                       o->kind, o->identity, o->sequence, o->amount);
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* diagnostic command                                                  */

static void snc_info_f(void)
{
    CL_Q2PX_SnakeCombat_RegisterCvars();

    int services = 0, candidates = 0, engaged = 0, targets = 0;
    int strikes = 0, deaths = 0;
    unsigned service_us = 0;
    R_AvfxSurfaceMaterials_SnakeCombatInfo(&services, &candidates, &engaged,
                                           &targets, &strikes, &deaths,
                                           &service_us);

    Com_Printf("Q2PRO-X local-SP Snake combat\n");
    Com_Printf("  master            : %s\n", snc_master->integer ? "on" : "off");
    Com_Printf("  context           : %s\n",
               snc_context_ok_() ? "local single player, Q2PRO-X game DLL"
                                 : "not eligible (needs loopback SP + Q2PRO-X game DLL)");
    Com_Printf("  session           : %s generation=%u token=%s\n",
               snc_session_live ? "live" : "closed", snc_generation,
               snc_session_live ? "set" : "none");
    Com_Printf("  budget            : max_engaged=%d (hard cap %d)\n",
               Q2PX_SnakePolicy_ClampEngaged(snc_max_engaged->integer),
               Q2PX_SNAKE_COMBAT_MAX);
    /* Every number below is backed by a counter that only a path which really
     * ran can increment.  An idle subsystem prints "idle", never a 0.00 that
     * looks like a measurement. */
    if (!services) {
        Com_Printf("  renderer service  : idle (no candidate service has run)\n");
    } else {
        Com_Printf("  renderer service  : services=%d last=%u us candidates=%d engaged=%d\n",
                   services, service_us, candidates, engaged);
        Com_Printf("  renderer outcomes : targets=%d strikes=%d deaths=%d\n",
                   targets, strikes, deaths);
        /* How hard the budget is squeezing: how many Snakes were eligible for a
         * slot, what the budget was, and how many ALREADY-ENGAGED pins it could
         * not fit.  A non-zero drop count is a monster losing a live Snake. */
        int eligible = 0, budget_now = 0;
        unsigned pin_dropped = 0;
        R_AvfxSurfaceMaterials_SnakeCombatPressure(&eligible, &pin_dropped,
                                                   &budget_now);
        Com_Printf("  publish pressure  : eligible=%d budget=%d "
                   "engaged pins dropped=%u\n",
                   eligible, budget_now, pin_dropped);
        int seen = 0, starved = 0;
        float worst = 0.0f;
        R_AvfxSurfaceMaterials_SnakeCombatStarvation(&seen, &starved, &worst);
        Com_Printf("  starved monsters  : %d of %d interest samples had a Snake "
                   "DRAWN within 256 wu that the game never saw (worst gap "
                   "%.0f wu)\n", starved, seen, worst);
    }
    if (!snc_stat_epochs) {
        Com_Printf("  service epochs    : idle (none emitted)\n");
    } else {
        Com_Printf("  service epochs    : %u epochs %u chunks %u poses last=%u us\n",
                   snc_stat_epochs, snc_stat_chunks, snc_stat_poses,
                   snc_stat_epoch_us);
        Com_Printf("  bridge traffic    : on-wire %u bytes, decoded %u bytes, "
                   "peak %u bytes/s (gate 16384)\n",
                   snc_stat_wire_bytes, snc_stat_decoded_bytes,
                   snc_stat_peak_wire_per_sec);
        Com_Printf("  outcomes          : applied=%u rejected=%u\n",
                   snc_stat_outcomes, snc_stat_outcomes_rejected);
    }
    Com_Printf("  wire limits       : pose %d bytes / %d chars, chunk %d poses, "
               "epoch %d chunks, stale %d ms\n",
               Q2PX_SNAKE_POSE_BYTES, Q2PX_SNAKE_POSE_CHARS,
               Q2PX_SNAKE_EPOCH_CHUNK_POSES, Q2PX_SNAKE_EPOCH_MAX_CHUNKS,
               Q2PX_SNAKE_POSE_STALE_MS);
    /* The game DLL owns HP, encounters, cooldowns and proxies; ask it. */
    if (snc_context_ok_())
        Cmd_ExecuteString(&cmd_buffer, "sv q2px_snake_info");
}

void CL_Q2PX_SnakeCombat_RegisterCommands(void)
{
    Cmd_AddCommand("cl_sp_avfx_snake_combat_defaults", snc_defaults_f);
    Cmd_AddCommand("sp_avfx_snake_combat_info", snc_info_f);
}
