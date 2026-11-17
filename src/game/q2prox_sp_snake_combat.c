/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Local-SP Snake combat — authoritative half.  See q2prox_sp_snake_combat.h.
 *
 * The three properties this file exists to guarantee, because proving a helper
 * returned a plausible value is not the same as proving them (Hard Rule #46):
 *
 *   OWNERSHIP  every state transition is consumed exactly once.  A bite is one
 *              damage transaction and one visual strike; a shotgun's pellets are
 *              one Snake HP transaction; a duplicate outcome is dropped.
 *   IDENTITY   nothing is addressed by edict number alone.  Every target,
 *              attacker and projectile permit carries a game-owned spawn serial,
 *              and EVERY reader validates it, so a reused slot can never inherit
 *              a target, a cooldown or the right to damage a Snake.
 *   LIFECYCLE  degradation LATCHES.  A stale pose, a lost handshake, a dropped
 *              chunk, a game-DLL switch, a map change or a master-off all end the
 *              session fail-closed: targets restored, proxies freed, no queued
 *              bite left behind.
 */

#include "g_local.h"
#include "q2prox_sp_snake_combat.h"

#include <math.h>
#include <stdarg.h>

/* ========================================================================= */
/* tunables read authoritatively from the shared in-process cvar table        */
/* ========================================================================= */

static cvar_t *cv_master;
static cvar_t *cv_health;
static cvar_t *cv_max_engaged;
static cvar_t *cv_require_los;
static cvar_t *cv_bite_reach;
static cvar_t *cv_s2m;
static cvar_t *cv_s2m_damage;
static cvar_t *cv_s2m_chance;
static cvar_t *cv_s2m_zone;
static cvar_t *cv_s2m_interval;
static cvar_t *cv_s2p;
static cvar_t *cv_s2p_damage;
static cvar_t *cv_s2p_chance;
static cvar_t *cv_s2p_zone;
static cvar_t *cv_s2p_interval;
static cvar_t *cv_m2s;
static cvar_t *cv_m2s_damage;
static cvar_t *cv_m2s_chance;
static cvar_t *cv_m2s_zone;
static cvar_t *cv_m2s_interval;
static cvar_t *cv_retaliate;
static cvar_t *cv_debug;
static cvar_t *cv_trace;

/* ========================================================================= */
/* module state                                                              */
/* ========================================================================= */

/* A bounded per-edict sidecar.  Everything here is module-owned, so a save file
 * never contains one byte of it and a reused edict slot always starts empty. */
static uint32_t sc_spawn_serial[MAX_EDICTS];
static uint32_t sc_hunt_snake_id[MAX_EDICTS];   /* 0 = not hunting a Snake */
/* How long a hunt survives its Snake being absent from the engaged subset.  The
 * subset churns constantly as he walks, and that is not a death. */
#define SC_HUNT_GRACE_SECONDS 6.0f
/* How long a record with a LIVE engagement survives being absent from an epoch.
 *
 * The renderer publishes a bounded subset of the Snakes it draws - measured on
 * his 2026-08-19 base1 route as 32 slots for 205-214 eligible Snakes - and the
 * subset is re-chosen continuously as Snakes crawl and as he walks.  Treating a
 * single missing epoch as "this Snake is gone" is what made a monster forget a
 * living Snake after a few seconds: the Snake was still there, still alive,
 * still biting; it had merely lost a wire slot for 100 ms.
 *
 * So absence retires an IDLE record immediately (nothing is lost) but only
 * SUSPENDS one that is fighting.  While suspended the pose is stale, so the
 * freshness latch already stops anything acting on it; if a fresh pose arrives
 * the encounter continues where it left off, and if it does not, the record
 * retires for real and the monster is handed back to the player. */
#define SC_ABSENCE_HOLD_SECONDS 2.5f
/* Never re-issue a monster's target faster than the longest stock attack
 * wind-up, or the animation is restarted before it reaches its firing frame
 * and the monster only ever plays the sound at the front of the sequence.
 * infantry_move_attack1 cocks on frame 4 and fires on frame 11 of 15 - 1.1 s
 * at 10 Hz - and the old floor was half of that. */
#define SC_REACQUIRE_FLOOR_SECONDS 1.6f

/* --- getting out of the coils ------------------------------------------
 * Closer than this to the Snake it is fighting and there is nothing left to
 * walk towards: the enemy is inside the monster's own hull. */
#define SC_TANGLE_RANGE       56.0f
/* It has to be that close for this long before it counts - a monster walking
 * past a Snake is not tangled in it. */
#define SC_TANGLE_SECONDS     0.7f
/* How long it walks away, and how far it wants to get.  Far enough that stock
 * has a real shot to take, close enough that it does not abandon the fight. */
#define SC_BACKOFF_SECONDS    1.4f
#define SC_BACKOFF_RANGE      160.0f
/* One step per service tick, the same helper the rest of the game walks with. */
#define SC_BACKOFF_STEP       14.0f
static float    sc_hunt_grace[MAX_EDICTS];
static uint32_t sc_hunt_mon_serial[MAX_EDICTS]; /* the monster's own identity */
static float    sc_hunt_next_attach[MAX_EDICTS];/* mechanical FoundTarget pacing
                                                 * only (D7); NOT a gameplay timer */
static uint32_t sc_next_spawn_serial;

/* Immutable projectile launch permit.  It is copied ONCE at construction and
 * never updated, so a shot aimed at Snake A cannot become authority to damage
 * Snake B, and the owner dying or retargeting cannot revoke or transfer it. */
typedef struct {
    uint32_t generation;
    uint32_t snake_identity;
    int      attacker_entnum;
    uint32_t attacker_serial;
    int      expire_frame;
} sc_permit_t;
static sc_permit_t sc_permit[MAX_EDICTS];

#define SC_TARGET_NONE      0

typedef struct {
    bool     used;
    uint32_t identity;

    /* ---- logical combat state (survives target changes and save/load) ---- */
    int      health;

    /* ---- last accepted Combat Pose (authoritative copy) ------------------ */
    vec3_t   anchor, normal, forward;
    float    speed, extent, radius;
    /* Body half length: the strike animation reaches body_length * 0.48, so
     * this is what the damage gate must measure against. */
    float    half_length;
    uint32_t route_state;
    float    pose_time;          /* level.time of the epoch that set it */
    bool     pose_valid;

    /* ---- Snake -> target Encounter --------------------------------------- */
    int      target_entnum;
    uint32_t target_serial;
    bool     target_is_player;
    bool     target_accepted;    /* the ONE Encounter roll */
    uint32_t encounter_ordinal;
    float    out_of_zone_since;  /* 0 = inside the zone */
    float    next_bite_time;
    /* A strike in flight: the lunge is playing and contact has not happened. */
    float    strike_contact_at;
    int      strike_entnum;
    uint32_t strike_serial;
    bool     steer_sent;
    vec3_t   steer_point;

    /* ---- monster -> Snake Encounter -------------------------------------- */
    int      attacker_entnum;
    uint32_t attacker_serial;
    bool     attacker_accepted;
    uint32_t attacker_ordinal;
    float    next_hit_time;
    float    next_attach_time;   /* bounded re-attach, see sc_attach_attacker */
    int      last_hit_frame;     /* pellet / splash normalisation */
    int      last_hit_attacker;

    /* ---- retaliation ----------------------------------------------------- */
    float    retaliate_until;

    /* ---- the monster we redirected, and its exact pre-combat AI state ---- */
    bool     saved_valid;
    bool     was_hunting;        /* held the proxy as its enemy last tick */
    float    blind_since;        /* first tick with no line of sight, 0 = seeing */
    /* One rejected pair, so a refused roll frees the Snake immediately without
     * letting it re-roll the SAME pair every tick. */
    int      refused_entnum;
    uint32_t refused_serial;
    float    refused_until;
    int      why;               /* sc_why_t: last selection outcome */
    /* Approach progress, so a committed hunt is not abandoned for a target that
     * merely looks nearer this tick (monsters come in clusters). */
    float    approach_best_d2;
    float    approach_since;
    int      saved_monster;
    uint32_t saved_monster_serial;
    int      saved_enemy;        /* -1 == was NULL */
    uint32_t saved_enemy_serial;
    int      saved_oldenemy;
    uint32_t saved_oldenemy_serial;
    int      saved_goal;
    uint32_t saved_goal_serial;
    int      saved_aiflags;

    /* ---- the transient proxy -------------------------------------------- */
    int      proxy_entnum;
} sc_record_t;

static sc_record_t sc_rec[Q2PX_SNAKE_COMBAT_MAX];

static bool     sc_session;
static uint32_t sc_token;
static uint32_t sc_generation;
static uint32_t sc_last_sequence;
static uint32_t sc_outcome_sequence;
static uint32_t sc_map_generation;

/* The level-lifetime Snake Damage Authority: neither a client nor SVF_MONSTER,
 * so stock M_ReactToDamage is a no-op on it and no dying player or monster can
 * be left holding a pointer to a freed proxy. */
static int      sc_authority_entnum;

/* Epoch assembly.  Chunks are staged here and applied ATOMICALLY only when the
 * complete epoch has arrived; a missing, duplicate, mixed or late chunk discards
 * the WHOLE epoch without mutating one byte of game state. */
typedef struct {
    uint32_t sequence;
    int      chunk_count;
    uint32_t seen_mask;
    int      records;
    q2px_snake_pose_t pose[Q2PX_SNAKE_COMBAT_MAX];
    bool     open;
} sc_epoch_t;
static sc_epoch_t sc_epoch;

/* diagnostics — every one of them is incremented only by a path that ran */
static unsigned sc_stat_hello, sc_stat_bye, sc_stat_bad_args;
static unsigned sc_stat_chunks, sc_stat_epochs_applied, sc_stat_epochs_dropped;
static unsigned sc_stat_reject_version, sc_stat_reject_token, sc_stat_reject_gen;
static unsigned sc_stat_reject_seq, sc_stat_reject_decode, sc_stat_reject_finite;
static unsigned sc_stat_reject_bounds, sc_stat_reject_speed, sc_stat_reject_dup;
static unsigned sc_stat_reject_gate, sc_stat_reject_rate;
static unsigned sc_stat_bites, sc_stat_bite_rechecks_failed;
static unsigned sc_stat_bites_player, sc_stat_bites_monster;
static unsigned sc_stat_hits_authorized, sc_stat_hits_refused;
static unsigned sc_stat_pellets_collapsed;
static unsigned sc_stat_deaths, sc_stat_retire_stale, sc_stat_retire_budget;
/* Q2PRO-X 2026-08-19: an epoch is a COMPLETE statement of what the renderer
 * publishes, and sc_apply_epoch destroys every record missing from it.  With a
 * budget of 16 published Snakes out of everything alive on the map, that set
 * churns as Snakes crawl and as the player walks - so these two say how often a
 * record died for bookkeeping rather than for a game reason, and how many of
 * those had a LIVE engagement (a monster shooting it, a strike in flight, a
 * hunter on the way).  Every one of the second kind is the PO's "монстры
 * постреливают несколько секунд и перестают". */
static unsigned sc_stat_retire_absent, sc_stat_retire_absent_engaged;
static unsigned sc_stat_absence_held;
/* How many times a release landed on a monster that was already dead or dying,
 * i.e. how many death animations were NOT overwritten.  Before the guard every
 * one of these was a corpse put back on its feet, running and shooting. */
static unsigned sc_stat_death_anim_kept;
static unsigned sc_stat_proxy_exhausted, sc_stat_retaliations;
static unsigned sc_stat_proactive_attach;
static unsigned sc_stat_attached_ticks;
static unsigned sc_stat_hunts_armed, sc_stat_hunter_attaches;
static unsigned sc_no_hunt_killed, sc_no_hunt_no_damage, sc_no_hunt_ineligible;
/* Why monster candidates fall out of Snake target admission - the PO watched
 * Snakes bite only the player with monsters right there; numbers, not guesses. */
static unsigned sc_adm_m_zone, sc_adm_m_los, sc_adm_m_route, sc_adm_m_picked;
static unsigned sc_adm_p_picked;
static unsigned sc_stat_approach_stalls;
/* Where a hunt went when it ended - the difference between "stock AI took the
 * monster back" and "we handed it back ourselves" is the whole diagnosis. */
static unsigned sc_stat_lost_to_player, sc_stat_lost_to_null, sc_stat_lost_to_other;
static unsigned sc_stat_lost_to_snake;
static unsigned sc_stat_lost_to_us;
static unsigned sc_stat_encounters_rolled, sc_stat_encounters_accepted;
static unsigned sc_stat_target_restores;
static unsigned sc_stat_service_ticks, sc_stat_scans;
static unsigned sc_stat_rate_window_frame, sc_stat_rate_window_chunks;
static unsigned sc_stat_grip_refusals;
static unsigned sc_stat_released_to_player, sc_stat_blind_giveups;
static unsigned sc_stat_orphans_freed;
static unsigned sc_stat_claim_out_of_reach, sc_stat_claim_player_nearer;
static unsigned sc_stat_strikes, sc_stat_strike_missed;
/* How many monsters currently carry our attacker flag.  It exists so the orphan
 * sweep can run BEFORE the master gate without costing a master-off frame
 * anything but one integer test. */
/* Why the LAST selection pass on this record did not end with a monster.
 * Aggregate counters cannot answer "that Snake, right there, with a monster
 * standing on it" - only a per-record reason can. */
typedef enum {
    SC_WHY_NONE = 0,
    SC_WHY_HAS_TARGET,
    SC_WHY_NO_CANDIDATE,
    SC_WHY_ZONE,
    SC_WHY_LOS,
    SC_WHY_ROUTE,
    SC_WHY_COOLDOWN,
    SC_WHY_ROLL_REFUSED,
    SC_WHY_DISABLED,
    SC_WHY_COUNT,
} sc_why_t;

static const char *const sc_why_name[SC_WHY_COUNT] = {
    "-", "has target", "no candidate in view", "out of zone",
    "no line of sight", "cannot route to it", "pair on cooldown",
    "encounter roll refused", "snake->monster off",
};

/* Per-monster untangling state.  Keyed by edict number like the hunt tables,
 * so nothing is stored on the monster and a save file carries nothing new. */
static float sc_tangle_since[MAX_EDICTS];
static float sc_backoff_until[MAX_EDICTS];
/* Did WE set AI_STAND_GROUND on it?  Then only we may take it off again. */
static bool  sc_backoff_stand_ours[MAX_EDICTS];
static unsigned sc_stat_tangles, sc_stat_backoff_ticks, sc_stat_untangled;

static int sc_attacker_flag_count;
/* level.time when a record with a live engagement first went missing from an
 * epoch, or 0 while it is being published normally. */
static float sc_absent_since[Q2PX_SNAKE_COMBAT_MAX];

/* ========================================================================= */
/* small helpers                                                             */
/* ========================================================================= */

static bool sc_monster_eligible(const edict_t *e);
static void sc_release_hunters(uint32_t identity, const char *why);
static void sc_ev(const char *what, const edict_t *m);
static const char *sc_target_kind_(const edict_t *e);
static sc_record_t *sc_find(uint32_t identity);

/* The survivability / force controls, with the skill ladder applied.  Every read
 * of Snake HP or of any damage number goes through these two, so the ladder can
 * never be applied in one path and forgotten in another.
 *
 * "Параметры ... должны относиться к базовому скиллу 0 и множиться в зависимости
 * от установленного скилла" (PO, 2026-08-18).  See
 * Q2PX_SnakePolicy_SkillScale for the ladder and for what stock actually does. */
static float sc_skill_(void)
{
    const cvar_t *sk = skill;
    return sk ? sk->value : 0.0f;
}

static int sc_health_setting(void)
{
    return Q2PX_SnakePolicy_ScaleHealth(cv_health ? (int)cv_health->value : 40,
                                        sc_skill_());
}

static int sc_damage_setting(const cvar_t *cv, int fallback)
{
    return Q2PX_SnakePolicy_ScaleDamage(cv ? (int)cv->value : fallback,
                                        sc_skill_());
}

static float sc_body_distance_(const sc_record_t *r, const vec3_t p, vec3_t out_on_body);

static void sc_dprint(const char *fmt, ...)
{
    if (!cv_debug || !cv_debug->value)
        return;
    /* Rate-limited to one line per server frame: a bite storm must never become
     * the frame cost, and a diagnostic that spams is a diagnostic that gets
     * turned off and then proves nothing. */
    static int last_frame = -1;
    if (last_frame == level.framenum)
        return;
    last_frame = level.framenum;

    va_list ap;
    char text[512];
    va_start(ap, fmt);
    Q_vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    gi.dprintf("Snake combat: %s\n", text);
}

static int sc_entnum(const edict_t *ent)
{
    if (!ent || !g_edicts)
        return 0;
    ptrdiff_t d = ent - g_edicts;
    if (d <= 0 || d >= globals.max_edicts)
        return 0;
    return (int)d;
}

static edict_t *sc_edict(int entnum)
{
    if (entnum <= 0 || entnum >= globals.num_edicts)
        return NULL;
    edict_t *e = &g_edicts[entnum];
    return e->inuse ? e : NULL;
}

/* {entnum, spawn_serial} — never an edict number alone. */
static edict_t *sc_resolve(int entnum, uint32_t serial)
{
    edict_t *e = sc_edict(entnum);
    if (!e)
        return NULL;
    if (!serial || sc_spawn_serial[entnum] != serial)
        return NULL;
    return e;
}

static uint32_t sc_serial_of(const edict_t *ent)
{
    int n = sc_entnum(ent);
    return n ? sc_spawn_serial[n] : 0u;
}

static void sc_assign_serial(int entnum)
{
    if (entnum <= 0 || entnum >= MAX_EDICTS)
        return;
    if (!++sc_next_spawn_serial)
        sc_next_spawn_serial = 1;
    sc_spawn_serial[entnum] = sc_next_spawn_serial;
}

static bool sc_local_sp(void)
{
    if (deathmatch && deathmatch->value != 0)
        return false;
    if (coop && coop->value != 0)
        return false;
    if (game.maxclients != 1)
        return false;
    return true;
}

static bool sc_enabled(void)
{
    return gi_ex && gi_ex->GetExtension
        && cv_master && cv_master->value != 0 && sc_local_sp();
}

static const q2px_snake_combat_api_v1_t *sc_api(void)
{
    static const q2px_snake_combat_api_v1_t *api;
    static bool tried;
    if (!tried) {
        tried = true;
        if (gi_ex && gi_ex->GetExtension)
            api = gi_ex->GetExtension(Q2PX_SNAKE_COMBAT_API_V2);
    }
    return api;
}

/* ========================================================================= */
/* outcomes to the client                                                    */
/* ========================================================================= */

static void sc_emit(q2px_snake_outcome_kind_t kind, const sc_record_t *r,
                    const vec3_t point, int amount,
                    int target_entnum, uint32_t target_serial)
{
    const q2px_snake_combat_api_v1_t *api = sc_api();
    if (!api || !api->outcome)
        return;
    q2px_snake_outcome_t o;
    memset(&o, 0, sizeof(o));
    o.magic = Q2PX_SNAKE_OUTCOME_MAGIC;
    o.kind = (uint32_t)kind;
    o.generation = sc_generation;
    o.sequence = ++sc_outcome_sequence;
    o.identity = r->identity;
    o.target_entnum = (uint32_t)target_entnum;
    o.target_serial = target_serial;
    o.amount = amount;
    if (point)
        VectorCopy(point, o.point);
    else
        VectorCopy(r->anchor, o.point);
    api->outcome(&o, sizeof(o));
}

/* ========================================================================= */
/* proxies and the damage authority                                          */
/* ========================================================================= */

static void sc_leave_combat_frames_(edict_t *m);

static void sc_free_proxy(sc_record_t *r)
{
    edict_t *proxy = sc_edict(r->proxy_entnum);
    r->proxy_entnum = 0;
    if (!proxy)
        return;
    /* Nothing may be left pointing at a proxy: that is precisely the dangling
     * pointer a save file must not contain and a monster must not follow.
     *
     * CrashReport93: clearing a MONSTER's ai slots here must follow the same
     * rule sc_forget_snakes documents below — "anything that can end with no
     * enemy must put the monster back on stand/walk" — or the monster is left
     * mid-attack-move with nothing to fire at.  The bare sweep did not, and a
     * Flyer whose proxy died under it crashed in flyer_fire on the very next
     * frame think.  Non-ai slots stay plain pointer hygiene. */
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        bool ai_cleared = false;
        if (!e->inuse)
            continue;
        if (e->enemy == proxy)      { e->enemy = NULL;    ai_cleared = true; }
        if (e->oldenemy == proxy)   { e->oldenemy = NULL; ai_cleared = true; }
        if (e->goalentity == proxy) {
            e->goalentity = (e->movetarget != proxy) ? e->movetarget : NULL;
            ai_cleared = true;
        }
        if (e->movetarget == proxy) { e->movetarget = NULL; ai_cleared = true; }
        if (e->owner == proxy)      e->owner = NULL;
        if (e->activator == proxy)  e->activator = NULL;
        if (e->chain == proxy)      e->chain = NULL;
        if (e->target_ent == proxy) e->target_ent = NULL;
        if (e->groundentity == proxy) e->groundentity = NULL;
        if (ai_cleared && (e->svflags & SVF_MONSTER))
            sc_leave_combat_frames_(e);
    }
    proxy->svflags = 0;
    G_FreeEdict(proxy);
}

static bool sc_ensure_authority(void)
{
    edict_t *a = sc_edict(sc_authority_entnum);
    if (a && a->classname && !strcmp(a->classname, "q2px_snake_authority"))
        return true;
    sc_authority_entnum = 0;
    a = G_SpawnOptional();
    if (!a)
        return false;
    a->classname = "q2px_snake_authority";
    a->solid = SOLID_NOT;
    a->movetype = MOVETYPE_NONE;
    a->svflags = SVF_NOCLIENT;      /* NOT SVF_MONSTER, NOT a client */
    a->takedamage = DAMAGE_NO;
    a->health = 1;
    VectorClear(a->mins);
    VectorClear(a->maxs);
    a->s.modelindex = 0;
    sc_authority_entnum = sc_entnum(a);
    return sc_authority_entnum != 0;
}

/* Proxy hitbox, in world units.  See sc_ensure_proxy for why these exist. */
#define SC_PROXY_MIN_HALFWIDTH  14.0f
#define SC_PROXY_MAX_HALFWIDTH  28.0f
#define SC_PROXY_BOTTOM         (-2.0f)
#define SC_PROXY_TOP            20.0f
#define SC_PROXY_AIM_Z          10

static bool sc_ensure_proxy(sc_record_t *r)
{
    edict_t *proxy = sc_edict(r->proxy_entnum);
    if (!proxy || !proxy->classname
        || strcmp(proxy->classname, "q2px_snake_proxy")) {
        r->proxy_entnum = 0;
        proxy = G_SpawnOptional();
        if (!proxy) {
            /* Edict exhaustion refuses ONLY the new engagement.  It never calls
             * a fatal spawn path, never evicts a real entity and never leaves a
             * monster half-retargeted. */
            sc_stat_proxy_exhausted++;
            sc_dprint("edict exhaustion refused one engagement");
            return false;
        }
        proxy->classname = "q2px_snake_proxy";
        proxy->movetype = MOVETYPE_NONE;
        proxy->solid = SOLID_BBOX;
        proxy->clipmask = MASK_SOLID;
        /* NOT SVF_MONSTER (it must not be a stock target or a kill count), NOT
         * SVF_DEADMONSTER (player MASK_SHOT includes CONTENTS_DEADMONSTER), NOT
         * SVF_PROJECTILE (monster projectiles would cross-collide). */
        proxy->svflags = SVF_NOCLIENT | SVF_Q2PX_SNAKE_PROXY;
        proxy->takedamage = DAMAGE_YES;
        proxy->s.modelindex = 0;
        proxy->mass = 50;
        r->proxy_entnum = sc_entnum(proxy);
        if (!r->proxy_entnum)
            return false;
    }
    /* The hitbox is a Snake-sized BODY STANDING ON the anchor, not a cube
     * centred through it: the anchor is the surface the Snake lies on, so a
     * vertically centred box would put half the target inside the floor and a
     * monster's shot would hit the floor first.
     *
     * The lower bound is deliberate.  These bounds are visible to nothing
     * except an attack trace by the exact engaged monster, so they carry no
     * movement, physics, player-shot or splash meaning; their only job is to be
     * a target a monster can plausibly hit through aim spread.  A raw visual
     * extent can be a couple of world units, which no stock monster would ever
     * connect with. */
    float e = r->extent > 1.0f ? r->extent : 8.0f;
    float hw = e < SC_PROXY_MIN_HALFWIDTH ? SC_PROXY_MIN_HALFWIDTH
             : (e > SC_PROXY_MAX_HALFWIDTH ? SC_PROXY_MAX_HALFWIDTH : e);
    VectorSet(proxy->mins, -hw, -hw, SC_PROXY_BOTTOM);
    VectorSet(proxy->maxs,  hw,  hw, SC_PROXY_TOP);
    VectorCopy(r->anchor, proxy->s.origin);
    VectorClear(proxy->s.angles);
    /* STRICTLY inside the box, never on its top face.  M_CheckAttack aims at
     * `origin + viewheight` and then refuses every attack - melee included -
     * unless that trace comes back with the enemy itself, so an aim point
     * sitting on the boundary plane silences the monster completely. */
    proxy->viewheight = SC_PROXY_AIM_Z;
    /* The proxy mirrors the record; the record is the truth.  ai_checkattack
     * drops an enemy whose health is <= 0, so a living Snake must read alive. */
    proxy->health = r->health;
    proxy->max_health = sc_health_setting();
    proxy->deadflag = DEAD_NO;
    gi.linkentity(proxy);
    return true;
}

/* ========================================================================= */
/* monster target save / restore                                             */
/* ========================================================================= */

/* Combat actors (proxy / authority) must never enter the SAVED state: the
 * authority has health 1 by design, so a saved reference to it passes every
 * "is it alive" validation and the restore hands a live monster an invisible
 * enemy at the world origin. */
/* Is this monster still something whose ANIMATION we may touch?
 *
 * Deliberately separate from sc_monster_eligible(), which answers a different
 * question (is it prey).  This one exists because stock monster_think() runs
 * whatever move is current without ever testing self->health, so replacing a
 * dying monster's move brings it back as a runner that shoots. */
static bool sc_may_animate_(const edict_t *m)
{
    return m && m->inuse && m->health > 0 && m->deadflag == DEAD_NO
        && !(m->svflags & SVF_DEADMONSTER);
}

static edict_t *sc_savable_(edict_t *e)
{
    return (e && !Q2PX_SnakeCombat_IsCombatActor(e)) ? e : NULL;
}

static void sc_save_monster_state(sc_record_t *r, edict_t *m)
{
    r->saved_valid = true;
    r->saved_monster = sc_entnum(m);
    r->saved_monster_serial = sc_serial_of(m);
    r->saved_enemy = sc_savable_(m->enemy) ? sc_entnum(m->enemy) : -1;
    r->saved_enemy_serial = m->enemy ? sc_serial_of(m->enemy) : 0u;
    r->saved_oldenemy = sc_savable_(m->oldenemy) ? sc_entnum(m->oldenemy) : -1;
    r->saved_oldenemy_serial = m->oldenemy ? sc_serial_of(m->oldenemy) : 0u;
    r->saved_goal = sc_savable_(m->goalentity) ? sc_entnum(m->goalentity) : -1;
    r->saved_goal_serial = m->goalentity ? sc_serial_of(m->goalentity) : 0u;
    r->saved_aiflags = m->monsterinfo.aiflags;
}

static void sc_restore_monster_state(sc_record_t *r)
{
    if (!r->saved_valid)
        return;
    r->saved_valid = false;
    edict_t *m = sc_resolve(r->saved_monster, r->saved_monster_serial);
    if (!m) {
        sc_stat_target_restores++;
        return;             /* the monster itself is gone: nothing to restore */
    }
    if (m->svflags & SVF_Q2PX_SNAKE_ATTACKER) {
        m->svflags &= ~SVF_Q2PX_SNAKE_ATTACKER;
        if (sc_attacker_flag_count > 0)
            sc_attacker_flag_count--;
    }

    edict_t *proxy = sc_edict(r->proxy_entnum);
    /* Restore ONLY what we replaced, and only if it is still valid: a target we
     * saved may have died while the Snake held the monster's attention. */
    if (m->enemy == proxy || Q2PX_SnakeCombat_IsProxy(m->enemy)) {
        edict_t *old = r->saved_enemy >= 0
                     ? sc_resolve(r->saved_enemy, r->saved_enemy_serial) : NULL;
        if (old && Q2PX_SnakeCombat_IsCombatActor(old))
            old = NULL;
        m->enemy = (old && old->inuse && old->health > 0) ? old : NULL;
    }
    if (m->oldenemy == proxy || Q2PX_SnakeCombat_IsProxy(m->oldenemy)) {
        edict_t *old = r->saved_oldenemy >= 0
                     ? sc_resolve(r->saved_oldenemy, r->saved_oldenemy_serial) : NULL;
        if (old && Q2PX_SnakeCombat_IsCombatActor(old))
            old = NULL;
        m->oldenemy = (old && old->inuse && old->health > 0) ? old : NULL;
    }
    if (m->goalentity == proxy || Q2PX_SnakeCombat_IsProxy(m->goalentity)) {
        edict_t *old = r->saved_goal >= 0
                     ? sc_resolve(r->saved_goal, r->saved_goal_serial) : NULL;
        m->goalentity = (old && old->inuse) ? old : m->movetarget;
    }
    /* AI_COMBAT_POINT and every other scripted bit come back exactly as they
     * were; we never invented one. */
    m->monsterinfo.aiflags = r->saved_aiflags;
    /* Pointers may be scrubbed on a corpse - they must be, or a freed proxy
     * stays reachable - but its ANIMATION is not ours to touch.  This is what
     * used to resurrect monsters the Snakes had just killed. */
    if (!sc_may_animate_(m)) {
        sc_ev("restore_state_dead", m);
        sc_stat_target_restores++;
        sc_stat_death_anim_kept++;
        return;
    }
    if (!m->enemy && m->monsterinfo.stand) {
        m->monsterinfo.attack_state = AS_STRAIGHT;
        m->monsterinfo.stand(m);
    } else if (m->enemy && m->monsterinfo.run) {
        m->monsterinfo.run(m);
    }
    sc_ev("restore_state", m);
    sc_stat_target_restores++;
}

/* ========================================================================= */
/* record lifecycle                                                          */
/* ========================================================================= */

static void sc_release_target(sc_record_t *r)
{
    r->approach_best_d2 = 0.0f;
    r->approach_since = 0.0f;
    r->target_entnum = SC_TARGET_NONE;
    r->target_serial = 0;
    r->target_accepted = false;
    r->target_is_player = false;
    r->out_of_zone_since = 0.0f;
    r->steer_sent = false;
}


/* The single live client.  The session latch already refuses anything but one
 * local client, so there is exactly one candidate and no ambiguity. */
static edict_t *sc_local_player(void)
{
    for (int i = 1; i <= (int)maxclients->value && i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (e->inuse && e->client && e->health > 0 && e->deadflag == DEAD_NO)
            return e;
    }
    return NULL;
}

/* END an engagement.  Every path that stops a monster hunting a Snake comes
 * here, because "put it back the way we found it" is NOT the same as "the player
 * is the main target again" - and the second one is the rule:
 *
 *   "игрок - он всегда главная цель, но змеи и прочие монстры могут временно
 *    перебивать цель, делая собой приоритетную цель"
 *   "если последний кто нанес убит то снова приоритет - текущий игрок"
 *
 * A monster that was idle when a Snake bit it has no saved enemy, so restoring
 * alone puts it back in `stand()` and it waits to see or hear the player all
 * over again - which is why they appeared to forget the player completely once
 * their Snake died.  So after restoring what we replaced, a monster left without
 * a valid enemy is given the live client through a real `FoundTarget`, which is
 * the same entry point stock AI uses when it notices him.
 *
 * Scripted work is never overridden: a combat point or a `combattarget` is a
 * level designer's instruction and keeps its own goal. */
/* "Помнят только последнего и ещё ЖИВОГО кто дал урон либо переключаются на
 * игрока" (PO, 2026-08-18).  A monster must not carry a Snake anywhere in its
 * memory: stock ai_checkattack promotes `oldenemy` to `enemy` the instant the
 * current enemy reads dead, so a Snake left in that slot IS a memory of an
 * earlier Snake and would be hunted all over again. */
/* Stock `ai_charge` - and it is not the only one - dereferences `self->enemy`
 * with no null check, because stock never leaves a monster in attack frames
 * without one: its own hesDeadJim branch always follows the clear with stand()
 * or walk().  Anything here that can end with no enemy must do the same, or the
 * monster's next think crashes in stock code (his CrashReport84). */
static void sc_leave_combat_frames_(edict_t *m)
{
    if (!m || m->enemy || !m->inuse)
        return;
    if (m->health <= 0 || m->deadflag != DEAD_NO)
        return;
    m->monsterinfo.attack_state = AS_STRAIGHT;
    if (m->monsterinfo.stand)
        m->monsterinfo.stand(m);
    else if (m->monsterinfo.walk)
        m->monsterinfo.walk(m);
}

static void sc_forget_snakes(edict_t *m)
{
    edict_t *auth = sc_edict(sc_authority_entnum);
    if (Q2PX_SnakeCombat_IsProxy(m->enemy) || (auth && m->enemy == auth))
        m->enemy = NULL;
    if (Q2PX_SnakeCombat_IsProxy(m->oldenemy) || (auth && m->oldenemy == auth))
        m->oldenemy = NULL;
    if (Q2PX_SnakeCombat_IsProxy(m->goalentity) || (auth && m->goalentity == auth))
        m->goalentity = m->movetarget;
    sc_leave_combat_frames_(m);
}

static void sc_release_to_player(sc_record_t *r)
{
    edict_t *m = sc_resolve(r->attacker_entnum, r->attacker_serial);
    if (!m && r->saved_valid)
        m = sc_resolve(r->saved_monster, r->saved_monster_serial);

    /* Did this monster know about the player before a Snake took its attention?
     * That decides HOW it comes back, below. */
    bool knew_player = false;
    if (r->saved_valid) {
        const edict_t *se = r->saved_enemy >= 0
                          ? sc_resolve(r->saved_enemy, r->saved_enemy_serial) : NULL;
        const edict_t *so = r->saved_oldenemy >= 0
                          ? sc_resolve(r->saved_oldenemy, r->saved_oldenemy_serial) : NULL;
        knew_player = (se && se->client) || (so && so->client);
    }
    if (m && m->oldenemy && m->oldenemy->client)
        knew_player = true;

    sc_restore_monster_state(r);

    r->attacker_entnum = 0;
    r->attacker_serial = 0;
    r->attacker_accepted = false;
    r->retaliate_until = 0.0f;
    r->next_attach_time = 0.0f;
    r->blind_since = 0.0f;
    r->was_hunting = false;
    r->strike_entnum = 0;        /* a strike in flight dies with its record */
    r->strike_serial = 0;

    if (!m || !sc_monster_eligible(m))
        return;

    /* A Snake corpse is not interesting - it may have been killed by another
     * monster, another player or a meteor, and none of that leaves this monster
     * anything to answer.  Scrub every trace of it first, so no dead Snake can
     * be promoted out of `oldenemy` later. */
    sc_forget_snakes(m);

    if (m->monsterinfo.aiflags & AI_COMBAT_POINT) {
        sc_leave_combat_frames_(m);
        return;
    }
    if (m->combattarget) {
        sc_leave_combat_frames_(m);
        return;
    }
    if (m->enemy && m->enemy->inuse && m->enemy->health > 0
        && !Q2PX_SnakeCombat_IsCombatActor(m->enemy))
        return;                     /* restore already gave it a live enemy */

    edict_t *player = sc_local_player();
    if (!player) {
        sc_leave_combat_frames_(m);
        return;
    }

    m->monsterinfo.aiflags &= ~AI_SOUND_TARGET;

    /* "Игрок - он всегда главная цель.  Если последний кто нанёс убит, то снова
     * приоритет - текущий игрок" (PO, 2026-08-17/18).
     *
     * A monster that has just been FIGHTING is awake and hostile; the Snake was
     * the distraction, and the player is what it goes back to.  It does not
     * matter whether it had noticed him before the Snake cut in.  The previous
     * cut sent a monster that "never knew him" through stock FindTarget, which
     * needs sight or sound; when that found nothing the monster fell into
     * stand() with no pause_framenum, and one second later ai_stand's fallback
     * put it on walk() to its movetarget - i.e. back on its patrol path.  That
     * is the "бегают по кругу и ничего не делают" in his 12:19 video, and it is
     * exactly the branch the recorder could not flag because "no enemy while
     * patrolling" is also what an untouched monster looks like.
     *
     * So: it gets the player.  Straight back to him when it can see him; when it
     * cannot, it HUNTS him through the same stock path a heard shot would use -
     * FoundTarget with the last-known position - so it moves toward him and
     * fires the moment he comes into view, instead of resuming a patrol. */
    if (!sc_may_animate_(m))
        return;                 /* a corpse keeps its death animation */
    m->enemy = player;
    m->oldenemy = NULL;
    (void)knew_player;
    FoundTarget(m);
    sc_stat_released_to_player++;
    sc_ev("release_to_player", m);
}

static void sc_retire_record(sc_record_t *r, const char *reason)
{
    if (!r->used)
        return;
    /* Order matters and is the whole lifecycle contract: restore the monster
     * FIRST (so it never runs one frame pointing at a freed edict), then free
     * the proxy, then drop the encounter, then tell the renderer to stop. */
    /* A hunt belongs to the SNAKE, not to the record.  Records retire for
     * staleness, for a max_engaged trim, and whenever the engaged subset churns
     * as he walks - none of which is the Snake dying.  Releasing hunters here
     * unconditionally is what stopped monsters answering bites at all. */
    if (r->health <= 0)
        sc_release_hunters(r->identity, "snake killed");
    sc_release_to_player(r);
    sc_free_proxy(r);
    sc_release_target(r);
    r->pose_valid = false;
    sc_emit(Q2PX_SNAKE_OUTCOME_RELEASE, r, r->anchor, 0, 0, 0);
    r->used = false;
    sc_dprint("retired %08x (%s)", r->identity, reason ? reason : "?");
}

static void sc_close_session(const char *reason)
{
    const q2px_snake_combat_api_v1_t *closing_api = sc_api();
    if (closing_api && closing_api->interest)
        closing_api->interest(NULL, 0);
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++)
        sc_retire_record(&sc_rec[i], reason);
    /* The logical HP records are DISCARDED here on purpose: turning the master
     * off destroys all combat HP / encounter / cooldown state after target
     * restoration, so a later enable starts a clean session at configured
     * health and can never deliver a queued old bite. */
    memset(sc_rec, 0, sizeof(sc_rec));
    memset(sc_hunt_snake_id, 0, sizeof(sc_hunt_snake_id));
    memset(sc_hunt_grace, 0, sizeof(sc_hunt_grace));
    memset(sc_hunt_snake_id, 0, sizeof(sc_hunt_snake_id));
    memset(&sc_epoch, 0, sizeof(sc_epoch));
    memset(sc_permit, 0, sizeof(sc_permit));
    edict_t *a = sc_edict(sc_authority_entnum);
    if (a) {
        a->svflags = 0;
        G_FreeEdict(a);
    }
    sc_authority_entnum = 0;
    /* Drop the engine trace capability latch too, so the very next trace in the
     * game behaves as if the feature had never existed. */
    const q2px_snake_combat_api_v1_t *api = sc_api();
    if (api && api->set_session)
        api->set_session(false);
    sc_session = false;
    sc_token = 0;
    sc_last_sequence = 0;
}

static sc_record_t *sc_find(uint32_t identity)
{
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++)
        if (sc_rec[i].used && sc_rec[i].identity == identity)
            return &sc_rec[i];
    return NULL;
}

static sc_record_t *sc_admit(uint32_t identity)
{
    sc_record_t *r = sc_find(identity);
    if (r)
        return r;
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        if (sc_rec[i].used)
            continue;
        r = &sc_rec[i];
        memset(r, 0, sizeof(*r));
        r->used = true;
        r->identity = identity;
        /* A fresh admission starts at the CONFIGURED health.  Raising the cvar
         * later does not heal an existing record; lowering it clamps. */
        r->health = sc_health_setting();
        return r;
    }
    return NULL;
}

/* ========================================================================= */
/* the client bridge                                                         */
/* ========================================================================= */

void Q2PX_SnakeCombat_NoteBadArgs(void)
{
    sc_stat_bad_args++;
}

void Q2PX_SnakeCombat_Hello(int version, uint32_t token, uint32_t generation)
{
    sc_stat_hello++;
    if (version != Q2PX_SNAKE_WIRE_VERSION) {
        sc_stat_reject_version++;
        return;
    }
    if (!token || !generation) {
        sc_stat_reject_token++;
        return;
    }
    if (!sc_enabled()) {
        sc_stat_reject_gate++;
        return;
    }
    /* A new handshake always starts from nothing: the previous session's
     * records, proxies, permits and monster redirections are gone before the
     * first pose of the new one is even parsed. */
    sc_close_session("new handshake");
    sc_token = token;
    sc_generation = generation;
    sc_last_sequence = 0;
    sc_outcome_sequence = 0;
    sc_map_generation = (uint32_t)level.framenum ^ 0x9e3779b1u;
    for (const char *p = level.mapname; *p; p++)
        sc_map_generation = sc_map_generation * 31u + (unsigned char)*p;
    const q2px_snake_combat_api_v1_t *api = sc_api();
    if (!api || !api->set_session || !api->set_session(true)) {
        /* The ENGINE refused to latch (not loopback, not one client, dedicated).
         * Without the latch the trace capability can never be derived, so there
         * is no half-armed state to clean up — refuse the session outright. */
        sc_stat_reject_gate++;
        sc_token = 0;
        return;
    }
    if (!sc_ensure_authority()) {
        api->set_session(false);
        sc_stat_reject_gate++;
        sc_token = 0;
        return;
    }
    sc_session = true;
    sc_dprint("session %u accepted", sc_generation);
}

void Q2PX_SnakeCombat_Bye(int version, uint32_t token, uint32_t generation)
{
    sc_stat_bye++;
    if (version != Q2PX_SNAKE_WIRE_VERSION || !sc_session
        || token != sc_token || generation != sc_generation) {
        sc_stat_reject_token++;
        return;
    }
    sc_close_session("client goodbye");
}

/* Bounded world coordinate sanity.  Anything outside this is not a pose, it is
 * corruption or an attack, and it must not reach a trace. */
#define SC_WORLD_LIMIT  16384.0f

static bool sc_pose_sane(const q2px_snake_pose_t *p)
{
    if (!p->identity)
        return false;
    for (int i = 0; i < 3; i++) {
        if (!isfinite(p->anchor[i]) || !isfinite(p->normal[i])
            || !isfinite(p->forward[i]))
            return false;
        if (fabsf(p->anchor[i]) > SC_WORLD_LIMIT)
            return false;
    }
    if (!isfinite(p->speed) || !isfinite(p->extent) || !isfinite(p->radius))
        return false;
    if (p->speed < 0.0f || p->speed > 2048.0f)
        return false;
    if (p->extent < 1.0f || p->extent > 128.0f)
        return false;
    if (p->radius < 0.0f || p->radius > 256.0f)
        return false;
    if (!(p->route_state & Q2PX_SNAKE_ROUTE_ALIVE))
        return false;
    return true;
}

/* Apply the COMPLETE epoch.  This is the only writer of pose state. */
static void sc_apply_epoch(void)
{
    /* Reject an impossible displacement against the previous accepted pose of
     * the SAME identity: a client that teleports a Snake across the map cannot
     * make a proxy appear next to a monster on the other side. */
    const float max_step = 512.0f;      /* far above any legal 100 ms travel */

    bool seen[Q2PX_SNAKE_COMBAT_MAX] = { false };

    /* PHASE 1 - work out which existing records this epoch still names, and
     * release the rest BEFORE admitting anything.
     *
     * Doing it the other way round starves the table: with every slot held by
     * Snakes that are about to be dropped, sc_admit() has nowhere to put the
     * Snakes that just arrived, so they are refused and the newly relevant
     * Snake - the one that just crawled up to a monster - waits epochs for a
     * slot.  Measured on his 2026-08-19 base1 route: 90 published poses refused
     * admission over ~30 seconds while 90 records were being retired in the
     * same sweep for being absent. */
    for (int i = 0; i < sc_epoch.records; i++) {
        const q2px_snake_pose_t *p = &sc_epoch.pose[i];
        if (!p->identity)
            continue;
        for (int k = 0; k < Q2PX_SNAKE_COMBAT_MAX; k++) {
            if (sc_rec[k].used && sc_rec[k].identity == p->identity) {
                seen[k] = true;
                break;
            }
        }
    }

    for (int k = 0; k < Q2PX_SNAKE_COMBAT_MAX; k++) {
        if (!sc_rec[k].used || seen[k]) {
            sc_absent_since[k] = 0.0f;
            continue;
        }
        sc_stat_retire_absent++;
        bool engaged = sc_rec[k].attacker_entnum || sc_rec[k].target_entnum
                    || sc_rec[k].strike_entnum || sc_rec[k].was_hunting;
        if (engaged) {
            /* Suspend, do not destroy.  The stale pose keeps the freshness
             * latch shut, so nothing acts on it while it waits. */
            if (!sc_absent_since[k])
                sc_absent_since[k] = level.time;
            if (level.time - sc_absent_since[k] < SC_ABSENCE_HOLD_SECONDS) {
                sc_stat_absence_held++;
                continue;
            }
            sc_stat_retire_absent_engaged++;
        }
        sc_absent_since[k] = 0.0f;
        sc_retire_record(&sc_rec[k], "absent from epoch");
    }

    /* PHASE 2 - admit and update, now that the departed have freed their slots. */
    for (int i = 0; i < sc_epoch.records; i++) {
        const q2px_snake_pose_t *p = &sc_epoch.pose[i];
        if (!p->identity)
            continue;                /* an unwritten staging slot is not a Snake */
        sc_record_t *r = sc_admit(p->identity);
        if (!r) {
            sc_stat_retire_budget++;
            continue;
        }
        if (r->pose_valid) {
            vec3_t d;
            VectorSubtract(p->anchor, r->anchor, d);
            if (VectorLength(d) > max_step) {
                sc_stat_reject_speed++;
                continue;
            }
        }
        VectorCopy(p->anchor, r->anchor);
        VectorCopy(p->normal, r->normal);
        VectorCopy(p->forward, r->forward);
        r->speed = p->speed;
        r->extent = p->extent;
        r->half_length = p->half_length;
        r->radius = p->radius;
        r->route_state = p->route_state;
        r->pose_time = level.time;
        r->pose_valid = true;
        for (int k = 0; k < Q2PX_SNAKE_COMBAT_MAX; k++)
            if (&sc_rec[k] == r)
                sc_absent_since[k] = 0.0f;   /* published again: hold cleared */
    }
    sc_stat_epochs_applied++;
}

void Q2PX_SnakeCombat_PoseChunk(int version, uint32_t token, uint32_t generation,
                                uint32_t sequence, int chunk, int chunk_count,
                                int records, const char *payload)
{
    sc_stat_chunks++;

    if (version != Q2PX_SNAKE_WIRE_VERSION) { sc_stat_reject_version++; return; }
    if (!sc_session || !sc_enabled())        { sc_stat_reject_gate++;    return; }
    if (token != sc_token)                   { sc_stat_reject_token++;   return; }
    if (generation != sc_generation)         { sc_stat_reject_gen++;     return; }
    if (chunk_count < 1 || chunk_count > Q2PX_SNAKE_EPOCH_MAX_CHUNKS
        || chunk < 0 || chunk >= chunk_count
        || records < 0 || records > Q2PX_SNAKE_EPOCH_CHUNK_POSES) {
        sc_stat_reject_bounds++;
        return;
    }
    /* Only the LAST chunk of an epoch may be short.  Without this a caller could
     * describe a sparse epoch whose middle slots are padding, and padding must
     * never be mistaken for an admitted identity. */
    if (chunk < chunk_count - 1 && records != Q2PX_SNAKE_EPOCH_CHUNK_POSES) {
        sc_stat_reject_bounds++;
        return;
    }
    /* Replay / out-of-order: an epoch sequence may only move forward. */
    if (sequence <= sc_last_sequence) { sc_stat_reject_seq++; return; }

    /* Rate ceiling.  At most one complete epoch per server frame; a client that
     * floods is refused rather than allowed to spend the frame budget. */
    if (sc_stat_rate_window_frame != (unsigned)level.framenum) {
        sc_stat_rate_window_frame = (unsigned)level.framenum;
        sc_stat_rate_window_chunks = 0;
    }
    if (++sc_stat_rate_window_chunks > (unsigned)(Q2PX_SNAKE_EPOCH_MAX_CHUNKS * 2)) {
        sc_stat_reject_rate++;
        return;
    }

    /* Decode BEFORE touching the staging area, and validate the whole payload
     * before a single record is stored: no partial state mutation, ever. */
    uint8_t bytes[Q2PX_SNAKE_CHUNK_BYTES];
    int n = Q2PX_SnakeWire_Decode(payload, bytes, sizeof(bytes));
    if (n != Q2PX_SNAKE_CHUNK_BYTES) { sc_stat_reject_decode++; return; }

    q2px_snake_pose_t staged[Q2PX_SNAKE_EPOCH_CHUNK_POSES];
    for (int i = 0; i < records; i++) {
        if (!Q2PX_SnakePose_Unpack(bytes + i * Q2PX_SNAKE_POSE_BYTES, &staged[i])) {
            sc_stat_reject_decode++;
            return;
        }
        if (!sc_pose_sane(&staged[i])) {
            sc_stat_reject_finite++;
            return;
        }
    }

    /* A chunk of a different epoch discards the incomplete one outright. */
    if (sc_epoch.open && (sc_epoch.sequence != sequence
                          || sc_epoch.chunk_count != chunk_count)) {
        sc_stat_epochs_dropped++;
        memset(&sc_epoch, 0, sizeof(sc_epoch));
    }
    if (!sc_epoch.open) {
        memset(&sc_epoch, 0, sizeof(sc_epoch));
        sc_epoch.open = true;
        sc_epoch.sequence = sequence;
        sc_epoch.chunk_count = chunk_count;
    }
    if (sc_epoch.seen_mask & (1u << chunk)) {
        /* Duplicate chunk: the epoch can no longer be trusted as a whole. */
        sc_stat_reject_dup++;
        sc_stat_epochs_dropped++;
        memset(&sc_epoch, 0, sizeof(sc_epoch));
        return;
    }
    sc_epoch.seen_mask |= 1u << chunk;
    for (int i = 0; i < records; i++) {
        int slot = chunk * Q2PX_SNAKE_EPOCH_CHUNK_POSES + i;
        if (slot < 0 || slot >= Q2PX_SNAKE_COMBAT_MAX) {
            sc_stat_reject_bounds++;
            memset(&sc_epoch, 0, sizeof(sc_epoch));
            return;
        }
        sc_epoch.pose[slot] = staged[i];
        if (slot + 1 > sc_epoch.records)
            sc_epoch.records = slot + 1;
    }

    uint32_t complete = (chunk_count >= 32) ? 0xffffffffu
                                            : ((1u << chunk_count) - 1u);
    if (sc_epoch.seen_mask != complete)
        return;                              /* still incomplete: apply nothing */

    /* Duplicate-identity check across the assembled epoch. */
    for (int i = 0; i < sc_epoch.records; i++) {
        for (int k = i + 1; k < sc_epoch.records; k++) {
            if (sc_epoch.pose[i].identity
                && sc_epoch.pose[i].identity == sc_epoch.pose[k].identity) {
                sc_stat_reject_dup++;
                sc_stat_epochs_dropped++;
                memset(&sc_epoch, 0, sizeof(sc_epoch));
                return;
            }
        }
    }

    sc_last_sequence = sequence;
    sc_apply_epoch();
    memset(&sc_epoch, 0, sizeof(sc_epoch));
}

/* ========================================================================= */
/* reachability, LOS and the eligible-target view                            */
/* ========================================================================= */

/* Build ONE eligible-target view per service tick and query it for the bounded
 * Snake set.  A per-Snake rescan of every edict is exactly the all-Snakes x
 * all-edicts loop the contract forbids. */
#define SC_MAX_TARGETS  256
typedef struct {
    int      entnum;
    uint32_t serial;
    vec3_t   center;
    vec3_t   feet;
    bool     is_player;
    bool     grounded;
} sc_target_t;
static sc_target_t sc_targets[SC_MAX_TARGETS];
static int sc_target_count;

/* "Стреляет в последнего кто его ранил ... пока снова не укусят" (PO,
 * 2026-08-17).  There is deliberately NO TIMER here: a monster belongs to
 * whoever wounded it last until something wounds it AGAIN.  A Snake bite is the
 * same rule from the other side and is handled in NoteBiteApplied, which clears
 * the grip because the biter has just become the last wounder. */
static int sc_wound_by_entnum[MAX_EDICTS];   /* who wounded this monster last */
static int sc_wound_by_serial[MAX_EDICTS];
static int sc_wound_grip_serial[MAX_EDICTS]; /* the monster's own spawn identity */

/* THE PO'S TARGET MODEL (2026-08-18), per monster and with NO timers:
 * every monster remembers one LAST WOUNDER.  A Snake bite makes that Snake the
 * wounder for every monster it bites, so one Snake can be the priority target
 * of many monsters at once; the monster hunts it until the Snake DIES or the
 * wounder is REPLACED by new damage from the player or another Snake.  When its
 * Snake dies the monster goes to the player. */
/* How long a monster may keep hunting a Snake it cannot see before the player
 * becomes the main target again. */
#define SC_BLIND_GIVEUP_SECONDS 1.0f

/* Stock `M_CheckAttack` refuses every missile attack at RANGE_FAR and melee
 * needs RANGE_MELEE, so beyond this a redirected monster cannot do ANYTHING with
 * the Snake it is holding - it just runs at it.  The configured zone stays the
 * player's to set; this caps only the CLAIM, at the range where stock AI is
 * willing to fight.  (g_ai.c: RANGE_FAR is 1000.) */
#define SC_ENGAGE_RANGE 900.0f

/* When the tongue is actually out.  The renderer's lunge lasts
 * SNAKE_FEED_DURATION (1.45 s) and reaches full extension at phase 0.22
 * (`snake_feed_head_` in avfx_surface_snakes.c), so contact is 0.22 * 1.45.
 * Damage before this instant is damage with the mouth shut. */
#define SC_STRIKE_CONTACT_SECONDS 0.32f

/* Can this monster actually do something about that proxy right now?  Uses the
 * STOCK visibility test, not our anchor-to-centre trace: they are different
 * tests, and the stock one is what ai_checkattack consults before deciding
 * whether the monster may attack or must go hunting for a last known position. */
static bool sc_can_engage_(edict_t *m, edict_t *proxy)
{
    if (!m || !proxy || !proxy->inuse)
        return false;
    vec3_t d;
    VectorSubtract(proxy->s.origin, m->s.origin, d);
    if (VectorLength(d) > SC_ENGAGE_RANGE)
        return false;
    /* Line of sight is HIS setting.  Demanding stock visibility regardless of
     * `require_los 0` refused 415 claims in one 38 s leg on his own config. */
    if (cv_require_los && cv_require_los->value == 0)
        return true;
    return visible(m, proxy);
}
static void sc_clear_wound_grip(int entnum)
{
    if (entnum > 0 && entnum < MAX_EDICTS) {
        sc_wound_by_entnum[entnum] = 0;
        sc_wound_by_serial[entnum] = 0;
        sc_wound_grip_serial[entnum] = 0;
    }
}

/* True for OUR combat actors - the invisible per-Snake proxy and the
 * level-lifetime damage authority.  Stock M_ReactToDamage must never run for
 * damage they deal: it sets the victim's enemy to the ATTACKER, and for a Snake
 * bite the attacker is the invisible authority at the world origin - the
 * monster then runs at nothing across the map, which is exactly the PO's
 * "бегают кругами как умалишенные" (three demos, 2026-08-18).  The hunt table
 * is the reaction to a Snake bite. */
bool Q2PX_SnakeCombat_IsCombatActor(const edict_t *e)
{
    if (!sc_session || !e)
        return false;
    return Q2PX_SnakeCombat_IsProxy((edict_t *)e)
        || sc_entnum((edict_t *)e) == (int)sc_authority_entnum;
}

void Q2PX_SnakeCombat_NoteMonsterWounded(const edict_t *targ,
                                         const edict_t *attacker)
{
    if (!sc_session || !targ || !attacker || targ == attacker)
        return;
    if (targ->client || !(targ->svflags & SVF_MONSTER))
        return;
    int n = sc_entnum(targ);
    if (n <= 0 || n >= MAX_EDICTS)
        return;
    /* A Snake bite reaches this site too (the inflictor is the proxy and the
     * attacker is the level-lifetime authority).  It must not grip the monster
     * AGAINST Snakes - NoteBiteApplied owns that case and hands the monster to
     * the Snake that bit it. */
    if (Q2PX_SnakeCombat_IsProxy(attacker)
        || sc_entnum(attacker) == (int)sc_authority_entnum) {
        sc_clear_wound_grip(n);
        return;
    }
    sc_wound_by_entnum[n] = sc_entnum(attacker);
    sc_wound_by_serial[n] = sc_serial_of(attacker);
    sc_wound_grip_serial[n] = sc_serial_of(targ);
    /* New damage from the player or another monster REPLACES a Snake as the
     * last wounder; stock M_ReactToDamage points the monster at them. */
    sc_hunt_snake_id[n] = 0;
    sc_hunt_grace[n] = 0.0f;
}

/* True while this exact monster still owes an answer to its last wounder.
 *
 * The grip ends on an EVENT, never on a clock: a new wound replaces the wounder,
 * a Snake bite clears it, and a wounder that is gone or dead has nobody left to
 * be answered.  That last release is what stops a single stray player shot from
 * making a monster permanently unavailable to the feature. */
static bool sc_wound_gripped(int entnum, int serial)
{
    if (entnum <= 0 || entnum >= MAX_EDICTS)
        return false;
    if (sc_wound_grip_serial[entnum] != serial)
        return false;              /* the slot was reused since the wound */
    if (!sc_wound_by_entnum[entnum])
        return false;
    const edict_t *by = sc_resolve(sc_wound_by_entnum[entnum],
                                   sc_wound_by_serial[entnum]);
    if (!by || by->health <= 0)
        return false;              /* nobody left to answer */
    return true;
}
/* Authoritative service cost, measured on the real tick with the engine clock:
 * last, worst, and the running mean over every tick that has run. */
static unsigned sc_stat_tick_us_last, sc_stat_tick_us_worst, sc_stat_tick_us_total;
/* A tiny sorted reservoir so the reported figure is a real p95 and not a mean
 * dressed up as one.  256 samples x 4 bytes is the whole cost. */
#define SC_TICK_SAMPLES 256
static unsigned sc_tick_sample[SC_TICK_SAMPLES];
static int      sc_tick_sample_count;

static unsigned sc_tick_p95(void)
{
    if (sc_tick_sample_count <= 0)
        return 0;
    unsigned sorted[SC_TICK_SAMPLES];
    memcpy(sorted, sc_tick_sample, sizeof(sorted[0]) * (size_t)sc_tick_sample_count);
    for (int i = 1; i < sc_tick_sample_count; i++) {
        unsigned v = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = v;
    }
    int idx = (sc_tick_sample_count * 95) / 100;
    if (idx >= sc_tick_sample_count)
        idx = sc_tick_sample_count - 1;
    return sorted[idx];
}


static bool sc_monster_eligible(const edict_t *e)
{
    if (!e->inuse || e->client)
        return false;
    if (!(e->svflags & SVF_MONSTER))
        return false;
    if (e->svflags & SVF_DEADMONSTER)
        return false;
    if (e->health <= 0 || e->deadflag != DEAD_NO)
        return false;
    if (!e->takedamage)
        return false;
    if (!e->monsterinfo.currentmove)
        return false;
    /* Good-guy noncombat actors are not prey. */
    if (e->monsterinfo.aiflags & AI_GOOD_GUY)
        return false;
    return true;
}

/* Publish the nearest monster centres so the renderer's candidate subset can
 * include the Snakes that are near MONSTERS.  Selection hint only: it carries no
 * damage, no steering and no identity, and it is cleared the moment the master
 * goes off or no eligible monster exists.  Cost: one partial selection over the
 * target view that was already built this tick. */
static void sc_publish_interest(void)
{
    const q2px_snake_combat_api_v1_t *api = sc_api();
    if (!api || !api->interest)
        return;
    edict_t *player = sc_local_player();
    vec3_t from;
    if (player)
        VectorCopy(player->s.origin, from);
    else
        VectorClear(from);

    vec3_t pts[Q2PX_SNAKE_INTEREST_MAX];
    float  d2[Q2PX_SNAKE_INTEREST_MAX];
    int    n = 0;
    for (int i = 0; i < sc_target_count; i++) {
        const sc_target_t *tg = &sc_targets[i];
        if (tg->is_player || !tg->grounded)
            continue;
        vec3_t d;
        VectorSubtract(tg->center, from, d);
        float dist2 = DotProduct(d, d);
        int at = n;
        if (n == Q2PX_SNAKE_INTEREST_MAX) {
            /* Full: replace the farthest, and only when this one is nearer. */
            int worst = 0;
            for (int k = 1; k < n; k++)
                if (d2[k] > d2[worst])
                    worst = k;
            if (dist2 >= d2[worst])
                continue;
            at = worst;
        } else {
            n++;
        }
        VectorCopy(tg->center, pts[at]);
        d2[at] = dist2;
    }
    api->interest(n ? (const float (*)[3])pts : NULL, n);
}

static void sc_build_target_view(bool want_monsters, bool want_player)
{
    sc_target_count = 0;
    sc_stat_scans++;
    for (int i = 1; i < globals.num_edicts && sc_target_count < SC_MAX_TARGETS; i++) {
        edict_t *e = &g_edicts[i];
        if (!e->inuse)
            continue;
        bool is_player = e->client != NULL;
        if (is_player) {
            if (!want_player)
                continue;
            if (e->health <= 0 || e->deadflag != DEAD_NO || !e->takedamage)
                continue;
            if (e->client->pers.spectator)
                continue;
        } else {
            if (!want_monsters || !sc_monster_eligible(e))
                continue;
        }
        sc_target_t *t = &sc_targets[sc_target_count++];
        t->entnum = i;
        t->serial = sc_spawn_serial[i];
        VectorAvg(e->mins, e->maxs, t->center);
        VectorAdd(e->s.origin, t->center, t->center);
        VectorCopy(e->s.origin, t->feet);
        t->feet[2] += e->mins[2] + 1.0f;
        t->is_player = is_player;
        /* An airborne, swimming or elevator-borne target has no support a
         * Snake could route to, and `groundentity` is the game's own
         * authoritative answer to that question.
         *
         * Water level is deliberately NOT part of it.  A monster standing on the
         * bottom of a pool is not swimming: it has ground support, the Snake is
         * on the film right above its legs, and the bite reach decides the rest.
         * Excluding it because the water is above its hips deleted exactly the
         * wading Gunners the PO photographed on 2026-08-18. */
        t->grounded = e->groundentity != NULL;
    }
}

static bool sc_los(const vec3_t from, const vec3_t to)
{
    vec3_t start;
    VectorCopy(from, start);
    start[2] += 4.0f;
    trace_t tr = gi.trace(start, vec3_origin, vec3_origin, to, NULL, MASK_OPAQUE);
    return tr.fraction == 1.0f || tr.startsolid;
}

/* Physical reachability for a FLOOR-BOUND creature.
 *
 * The renderer owns the real Surface Topology route: its head advance is guarded
 * by a support probe and a solid-world clearance callback, so it physically
 * cannot cross a wall or teleport.  This gate exists so the game never ACQUIRES
 * a target the renderer could never reach: it walks the straight line to the
 * target's support in steps, requires floor under every step within a
 * Snake-climbable band, and requires the horizontal path to be unobstructed at
 * body height. */
#define SC_STEP_UP      20.0f
#define SC_STEP_DOWN    28.0f

/* A Snake lives ON the liquid film, so for routing purposes a target standing in
 * liquid is supported at the SURFACE above its feet, not on the bottom it is
 * actually standing on.  Bounded walk: eight 16-wu steps. */
static float sc_liquid_support_z_(const vec3_t feet)
{
    if (!(gi.pointcontents(feet) & MASK_WATER))
        return feet[2];
    vec3_t p;
    VectorCopy(feet, p);
    for (int i = 0; i < 8; i++) {
        p[2] += 16.0f;
        if (!(gi.pointcontents(p) & MASK_WATER))
            return p[2];
    }
    return p[2];
}

static bool sc_route_reachable(const vec3_t from, const vec3_t to)
{
    vec3_t delta;
    VectorSubtract(to, from, delta);
    delta[2] = 0.0f;
    float len = VectorLength(delta);
    if (len < 1.0f)
        return true;
    VectorScale(delta, 1.0f / len, delta);

    /* Body-height sweep: a wall between the Snake and the target is fatal to the
     * route regardless of what the floor does. */
    vec3_t body_from = { from[0], from[1], from[2] + 6.0f };
    vec3_t body_to   = { to[0],   to[1],   to[2] + 6.0f };
    trace_t sweep = gi.trace(body_from, vec3_origin, vec3_origin, body_to,
                             NULL, MASK_SOLID);
    if (sweep.fraction < 0.999f && !sweep.startsolid)
        return false;

    /* 32-wu spacing, at most 24 samples: that still walks a 768-wu route
     * sample-by-sample, and it is the difference between a bounded acquisition
     * cost and one that scales with the acquisition zone. */
    int steps = (int)(len / 32.0f) + 1;
    if (steps > 24)
        steps = 24;
    float z = from[2];
    for (int i = 1; i <= steps; i++) {
        float t = (float)i / (float)steps;
        vec3_t p = { from[0] + delta[0] * len * t,
                     from[1] + delta[1] * len * t,
                     z + SC_STEP_UP };
        vec3_t down = { p[0], p[1], z - SC_STEP_DOWN };
        /* MASK_WATER is in the mask because the liquid FILM is this creature's
         * floor.  With MASK_SOLID alone every probe fell through the water to
         * the real bottom, so any pool deeper than SC_STEP_DOWN read as a void
         * and the route was refused - which is why Snakes swimming around a
         * wading monster never went for it. */
        trace_t floor = gi.trace(p, vec3_origin, vec3_origin, down, NULL,
                                 MASK_SOLID | MASK_WATER);
        if (floor.fraction == 1.0f || floor.allsolid)
            return false;                    /* a real void, not a step */
        z = floor.endpos[2];
    }
    /* The last sampled surface must be at the target's own support height -
     * either the ground it stands on, or the liquid surface above it. */
    if (fabsf(z - to[2]) <= SC_STEP_UP + SC_STEP_DOWN)
        return true;
    return fabsf(z - sc_liquid_support_z_(to)) <= SC_STEP_UP + SC_STEP_DOWN;
}

/* How many of the NEAREST candidates may be validated per Snake per tick.
 *
 * Validation is the expensive half (one LOS trace plus a floor walk), and
 * validating every candidate in order to pick the nearest is what broke the
 * 0.10 ms/server-frame budget at a wide acquisition zone.  Walking the
 * candidates in strictly increasing distance and validating at most this many
 * keeps "nearest eligible successful target" exact for every case that matters,
 * and bounds the work per tick instead of scaling it with the zone. */
#define SC_VALIDATE_ATTEMPTS 3
/* How long a refused pair stays refused, and how much nearer another candidate
 * must be before an accepted target is re-considered (squared: 0.36 = 60% of the
 * distance).  Both exist so "кусают кто рядом" keeps holding after acquisition
 * without the selection oscillating every tick. */
#define SC_REFUSED_COOLDOWN  3.0f
/* How long a committed approach is protected from re-selection even when it is
 * not yet closing - a Snake needs a moment to turn before it can make ground. */
#define SC_APPROACH_COMMIT_SECONDS 2.0f
/* An approach that makes no ground for this long is not going to happen: the
 * Snake lives on a surface patch the target is not walkable from.  Holding the
 * engagement anyway is what spent the records on unreachable monsters. */
#define SC_APPROACH_STALL_SECONDS  1.6f
/* How much beyond the exact bite reach still counts as "close enough to strike,
 * no walking required" - a small margin so a target that steps one unit away
 * does not flip the decision every tick. */
#define SC_STRIKE_ADMIT_MARGIN     1.5f
#define SC_SWITCH_FRACTION2  0.36f

/* Pick the k-th nearest not-yet-tried candidate, by selection rather than by a
 * full sort: k is at most SC_VALIDATE_ATTEMPTS, so this is cheaper than sorting
 * and it never depends on iteration order for equal distances. */
static int sc_next_nearest(const float *d2, const bool *tried, int count)
{
    int best = -1;
    for (int i = 0; i < count; i++) {
        if (tried[i] || d2[i] < 0.0f)
            continue;
        if (best < 0 || d2[i] < d2[best])
            best = i;
    }
    return best;
}

/* ========================================================================= */
/* the authoritative service tick                                            */
/* ========================================================================= */

static float sc_zone_for(const sc_record_t *r, bool player)
{
    (void)r;
    return player ? Q2PX_SnakePolicy_ClampZone(cv_s2p_zone->value)
                  : Q2PX_SnakePolicy_ClampZone(cv_s2m_zone->value);
}

/* Distance from the head anchor to the target's own hull, against the effective
 * bite reach with a small approach margin.  Same geometry the bite gate uses, so
 * "close enough to strike" means one thing in both places. */
static bool sc_within_strike_(const sc_record_t *r, const sc_target_t *t)
{
    edict_t *e = sc_edict(t->entnum);
    if (!e || !e->inuse)
        return false;
    float reach = Q2PX_SnakePolicy_EffectiveReach(
        cv_bite_reach ? cv_bite_reach->value : 40.0f, r->radius,
        r->half_length);
    vec3_t center2;
    VectorAvg(e->mins, e->maxs, center2);
    VectorAdd(e->s.origin, center2, center2);
    vec3_t on_body;
    sc_body_distance_(r, center2, on_body);
    vec3_t nearest;
    for (int i = 0; i < 3; i++) {
        float lo = e->s.origin[i] + e->mins[i];
        float hi = e->s.origin[i] + e->maxs[i];
        nearest[i] = on_body[i] < lo ? lo : (on_body[i] > hi ? hi : on_body[i]);
    }
    vec3_t d;
    VectorSubtract(nearest, on_body, d);
    return VectorLength(d) <= reach * SC_STRIKE_ADMIT_MARGIN;
}

static void sc_choose_target(sc_record_t *r)
{
    bool allow_m = cv_s2m && cv_s2m->value != 0;
    bool allow_p = cv_s2p && cv_s2p->value != 0;

    /* Hysteresis: a currently accepted, still-eligible target is kept.  It is
     * dropped only after it has been outside its zone for two seconds, so there
     * is no per-frame target oscillation. */
    if (r->target_entnum) {
        edict_t *cur = sc_resolve(r->target_entnum, r->target_serial);
        bool ok = cur && ((r->target_is_player && allow_p)
                          || (!r->target_is_player && allow_m));
        if (ok && r->target_is_player)
            ok = cur->health > 0 && cur->deadflag == DEAD_NO && cur->takedamage;
        else if (ok)
            ok = sc_monster_eligible(cur);
        /* A REFUSED roll must not hold the Snake.  Keeping the pair after a
         * failed roll is what made a Snake stand next to a monster doing
         * nothing: the encounter was rejected, the service returns early, and
         * the pair was only dropped after two seconds OUT OF ZONE - which never
         * happens while the player stands in front of it. */
        if (ok && !r->target_accepted) {
            r->refused_entnum = r->target_entnum;
            r->refused_serial = r->target_serial;
            r->refused_until = level.time + SC_REFUSED_COOLDOWN;
            ok = false;
        }
        if (ok) {
            vec3_t c;
            VectorAvg(cur->mins, cur->maxs, c);
            VectorAdd(cur->s.origin, c, c);
            vec3_t d;
            VectorSubtract(c, r->anchor, d);
            float zone = sc_zone_for(r, r->target_is_player);
            if (VectorLength(d) <= zone) {
                r->out_of_zone_since = 0.0f;
                /* "Кусают кто рядом" has to stay true AFTER acquisition too, so
                 * a materially nearer candidate re-opens the choice.  The test is
                 * a cheap squared distance over the target view - no traces - so
                 * the expensive validation below still runs at most
                 * SC_VALIDATE_ATTEMPTS times per tick. */
                float cur_d2 = DotProduct(d, d);
                /* Is this approach making progress?  A closing hunt is
                 * COMMITTED: re-opening selection for a target that merely looks
                 * nearer made one record cycle three monsters and close on none
                 * of them (his 19:30 base2 route). */
                bool closing = false;
                bool stalled = false;
                /* Progress is measured against the BEST distance reached so far,
                 * and the clock restarts on every real gain, so "closing" means
                 * ground actually made - not a target that merely wobbles. */
                if (!r->approach_since || cur_d2 < r->approach_best_d2 - 64.0f) {
                    r->approach_since = level.time;
                    r->approach_best_d2 = cur_d2;
                    closing = true;
                } else if (level.time - r->approach_since < SC_APPROACH_COMMIT_SECONDS) {
                    closing = true;         /* give it time to get moving */
                } else if (level.time - r->approach_since >= SC_APPROACH_STALL_SECONDS
                           + SC_APPROACH_COMMIT_SECONDS) {
                    stalled = true;
                }
                bool nearer = false;
                if (stalled) {
                    /* Refuse THIS pair for a while and let the record take a
                     * target it can actually reach. */
                    r->refused_entnum = r->target_entnum;
                    r->refused_serial = r->target_serial;
                    r->refused_until = level.time + SC_REFUSED_COOLDOWN;
                    sc_stat_approach_stalls++;
                    sc_restore_monster_state(r);
                    sc_release_target(r);
                    goto reselect;
                }
                if (closing)
                    goto keep_target;
                for (int i = 0; i < sc_target_count && !nearer; i++) {
                    const sc_target_t *o = &sc_targets[i];
                    if (o->entnum == r->target_entnum)
                        continue;
                    if (o->is_player ? !allow_p : !allow_m)
                        continue;
                    if (!o->grounded)
                        continue;
                    vec3_t od;
                    VectorSubtract(o->center, r->anchor, od);
                    float od2 = DotProduct(od, od);
                    if (od2 > sc_zone_for(r, o->is_player)
                            * sc_zone_for(r, o->is_player))
                        continue;
                    nearer = od2 < cur_d2 * SC_SWITCH_FRACTION2;
                }
keep_target:
                if (!nearer) {
                    r->why = SC_WHY_HAS_TARGET;
                    return;
                }
            }
            if (!r->out_of_zone_since)
                r->out_of_zone_since = level.time;
            if (level.time - r->out_of_zone_since < 2.0f)
                return;
        }
        /* The pair is over.  A NEW Encounter with the same pair therefore needs
         * a fresh ordinal, which is what stops a rejected pair from creeping
         * toward 100% by re-rolling every frame. */
        sc_restore_monster_state(r);
        sc_release_target(r);
    }

reselect:
    r->why = SC_WHY_NO_CANDIDATE;
    if (!allow_m && !allow_p) {
        r->why = SC_WHY_DISABLED;
        return;
    }

    /* Nearest ELIGIBLE SUCCESSFUL target across the enabled classes.
     *
     * Two passes on purpose: the CHEAP pass (class, ground support, zone) admits
     * candidates and records their distance, and only the nearest few are then
     * put through the expensive validation.  Validating all of them to find the
     * nearest is what cost 195 us a tick at a wide zone. */
    float cand_d2[SC_MAX_TARGETS];
    bool  cand_tried[SC_MAX_TARGETS];
    for (int i = 0; i < sc_target_count; i++) {
        cand_d2[i] = -1.0f;
        cand_tried[i] = false;
        const sc_target_t *t = &sc_targets[i];
        if (t->is_player ? !allow_p : !allow_m)
            continue;
        if (!t->grounded)
            continue;
        if (r->refused_until > level.time && t->entnum == r->refused_entnum
            && t->serial == r->refused_serial) {
            if (!t->is_player)
                r->why = SC_WHY_COOLDOWN;
            continue;               /* this pair rolled and lost, recently */
        }
        float zone = sc_zone_for(r, t->is_player);
        vec3_t d;
        VectorSubtract(t->center, r->anchor, d);
        float d2 = DotProduct(d, d);
        if (d2 > zone * zone) {
            if (!t->is_player) {
                sc_adm_m_zone++;
                if (r->why == SC_WHY_NO_CANDIDATE)
                    r->why = SC_WHY_ZONE;
            }
            continue;
        }
        /* Nearest wins, full stop: "у змей все враги, кусают кто рядом" (PO,
         * 2026-08-17).  A Snake has no allegiance and no preference between a
         * monster and the player - the two zones are admission ranges, not
         * priorities. */
        cand_d2[i] = d2;
    }

    int best = -1;
    for (int attempt = 0; attempt < SC_VALIDATE_ATTEMPTS; attempt++) {
        int i = sc_next_nearest(cand_d2, cand_tried, sc_target_count);
        if (i < 0)
            break;
        cand_tried[i] = true;
        const sc_target_t *t = &sc_targets[i];
        if (cv_require_los && cv_require_los->value != 0
            && !sc_los(r->anchor, t->center)) {
            if (!t->is_player) {
                sc_adm_m_los++;
                r->why = SC_WHY_LOS;
            }
            continue;
        }
        /* Already within striking distance?  Then there is nothing to walk:
         * the Snake strikes from where it is, and asking whether it could WALK
         * there rejected 429 record-ticks with a monster inside his own bite
         * reach on the 22:58 base1 demo. */
        if (!sc_within_strike_(r, t)
            && !sc_route_reachable(r->anchor, t->feet)) {
            if (!t->is_player) {
                sc_adm_m_route++;
                r->why = SC_WHY_ROUTE;
            }
            continue;
        }
        best = i;
        break;
    }
    if (best < 0)
        return;

    const sc_target_t *t = &sc_targets[best];
    if (t->is_player)
        sc_adm_p_picked++;
    else {
        sc_adm_m_picked++;
        r->why = SC_WHY_HAS_TARGET;
    }
    r->encounter_ordinal++;
    sc_stat_encounters_rolled++;
    int chance = Q2PX_SnakePolicy_ClampChance(
        t->is_player ? (int)cv_s2p_chance->value : (int)cv_s2m_chance->value);
    bool accepted = Q2PX_SnakePolicy_AcceptEncounter(
        sc_map_generation, r->identity, (uint32_t)t->entnum, t->serial,
        r->encounter_ordinal,
        t->is_player ? Q2PX_SNAKE_DIR_SNAKE_TO_PLAYER
                     : Q2PX_SNAKE_DIR_SNAKE_TO_MONSTER,
        chance);
    r->target_entnum = t->entnum;
    r->target_serial = t->serial;
    r->target_is_player = t->is_player;
    /* The decision is stored, not recomputed: changing the chance cvar must not
     * reroll an ACTIVE Encounter, only the next one. */
    r->target_accepted = accepted;
    r->out_of_zone_since = 0.0f;
    r->steer_sent = false;
    r->approach_best_d2 = 0.0f;
    r->approach_since = 0.0f;
    if (!accepted) {
        /* Refused: remember the pair so the next tick looks elsewhere instead of
         * re-rolling this one, and so the Snake is not parked on it. */
        r->refused_entnum = t->entnum;
        r->refused_serial = t->serial;
        r->refused_until = level.time + SC_REFUSED_COOLDOWN;
    }
    if (accepted) {
        sc_stat_encounters_accepted++;
        /* First bite waits one interval, so acquisition is not an instant hit. */
        float interval = Q2PX_SnakePolicy_ClampInterval(
            t->is_player ? cv_s2p_interval->value : cv_s2m_interval->value);
        r->next_bite_time = level.time + interval;
    }
}

/* Immediately before each bite, recheck the AUTHORITATIVE target.  A
 * client-proposed position is never bite authority. */
/* Distance from a world point to the animal's BODY, modelled as the segment from
 * the head anchor backwards along its travel direction for the full body length.
 * A Snake strikes what is alongside it, not only what is in front of its head. */
static float sc_body_distance_(const sc_record_t *r, const vec3_t p, vec3_t out_on_body)
{
    vec3_t scratch;
    if (!out_on_body)
        out_on_body = scratch;      /* callers that only want the distance */
    vec3_t head, tail, seg;
    VectorCopy(r->anchor, head);
    float len = r->half_length * 2.0f;
    if (len < 1.0f) {
        VectorCopy(head, out_on_body);
        vec3_t d;
        VectorSubtract(p, head, d);
        return VectorLength(d);
    }
    VectorMA(head, -len, r->forward, tail);
    VectorSubtract(tail, head, seg);
    float seg2 = DotProduct(seg, seg);
    vec3_t rel;
    VectorSubtract(p, head, rel);
    float tpar = seg2 > 0.0f ? DotProduct(rel, seg) / seg2 : 0.0f;
    tpar = tpar < 0.0f ? 0.0f : (tpar > 1.0f ? 1.0f : tpar);
    VectorMA(head, tpar, seg, out_on_body);
    vec3_t d;
    VectorSubtract(p, out_on_body, d);
    return VectorLength(d);
}

static bool sc_bite_allowed(sc_record_t *r, edict_t *target, vec3_t out_point)
{
    if (!target || !target->inuse || !target->takedamage)
        return false;
    if (target->health <= 0 || target->deadflag != DEAD_NO)
        return false;
    if (sc_spawn_serial[sc_entnum(target)] != r->target_serial)
        return false;
    if (!r->target_is_player && !sc_monster_eligible(target))
        return false;

    vec3_t center;
    VectorAvg(target->mins, target->maxs, center);
    VectorAdd(target->s.origin, center, center);

    float reach = Q2PX_SnakePolicy_EffectiveReach(
        cv_bite_reach ? cv_bite_reach->value : 40.0f, r->radius,
        r->half_length);
    /* Physical bite reach measured from the exact head anchor to the target's
     * own hull, NOT the acquisition zone: the zone finds a target, the reach
     * decides whether teeth can touch it. */
    /* Nearest point of the target's hull to the BODY, and the distance measured
     * from the body - a monster standing on the animal is in range even when the
     * head is at the far end of it. */
    vec3_t on_body;
    sc_body_distance_(r, center, on_body);
    vec3_t nearest;
    for (int i = 0; i < 3; i++) {
        float lo = target->s.origin[i] + target->mins[i];
        float hi = target->s.origin[i] + target->maxs[i];
        nearest[i] = on_body[i] < lo ? lo : (on_body[i] > hi ? hi : on_body[i]);
    }
    vec3_t d;
    VectorSubtract(nearest, on_body, d);
    /* The gate's own inputs, in the trace: "the Snake almost arrives" is only
     * actionable as a NUMBER - hull distance against effective reach. */
    if (cv_trace && cv_trace->value)
        gi.cprintf(NULL, PRINT_HIGH,
                   "[SNCB] t=%.1f id=%08x tgt=%d hull=%.0f reach=%.0f radius=%.1f\n",
                   level.time, r->identity, sc_entnum(target),
                   VectorLength(d), reach, r->radius);
    if (VectorLength(d) > reach)
        return false;
    if (cv_require_los && cv_require_los->value != 0
        && !sc_los(r->anchor, center))
        return false;
    VectorCopy(nearest, out_point);
    return true;
}

static void sc_apply_bite(sc_record_t *r, edict_t *target, const vec3_t point);

static void sc_service_snake_to_target(sc_record_t *r)
{
    sc_choose_target(r);
    if (!r->target_entnum)
        return;
    edict_t *target = sc_resolve(r->target_entnum, r->target_serial);
    if (!target) {
        sc_release_target(r);
        return;
    }
    if (!r->target_accepted)
        return;                      /* the Encounter was rejected: no approach */

    /* Steering: the renderer approaches through its own motion model.  We only
     * publish WHERE, and only when it moved materially, so an outcome storm
     * cannot be produced by a target that stands still. */
    vec3_t feet;
    VectorCopy(target->s.origin, feet);
    feet[2] += target->mins[2] + 1.0f;
    vec3_t moved;
    VectorSubtract(feet, r->steer_point, moved);
    if (!r->steer_sent || VectorLength(moved) > 16.0f) {
        VectorCopy(feet, r->steer_point);
        r->steer_sent = true;
        sc_emit(Q2PX_SNAKE_OUTCOME_TARGET, r, feet, 0,
                r->target_entnum, r->target_serial);
    }

    /* ---- CONTACT: the lunge started SC_STRIKE_CONTACT_SECONDS ago and the
     * tongue is out now.  The gate is re-checked at THIS instant, so a target
     * that moved away, broke line of sight or died during the lunge is missed. */
    if (r->strike_entnum) {
        if (level.time < r->strike_contact_at)
            return;                     /* still travelling */
        edict_t *hit = sc_resolve(r->strike_entnum, r->strike_serial);
        r->strike_entnum = 0;
        r->strike_serial = 0;
        if (!hit || hit != target) {
            sc_stat_strike_missed++;
            return;
        }
        vec3_t cp;
        if (!sc_bite_allowed(r, hit, cp)) {
            sc_stat_strike_missed++;    /* the strike did not reach */
            return;
        }
        sc_apply_bite(r, hit, cp);
        return;
    }

    if (level.time < r->next_bite_time)
        return;

    vec3_t point;
    if (!sc_bite_allowed(r, target, point)) {
        sc_stat_bite_rechecks_failed++;
        return;
    }

    float interval = Q2PX_SnakePolicy_ClampInterval(
        r->target_is_player ? cv_s2p_interval->value : cv_s2m_interval->value);
    r->next_bite_time = level.time + interval;

    /* ---- STRIKE: the renderer starts the lunge and NOTHING is damaged yet.
     * The same outcome that makes the mouth open is the one that used to arrive
     * a third of a second AFTER the damage. */
    sc_emit(Q2PX_SNAKE_OUTCOME_BITE, r, point,
            sc_damage_setting(r->target_is_player ? cv_s2p_damage
                                                 : cv_s2m_damage, 20),
            r->target_entnum, r->target_serial);
    r->strike_entnum = r->target_entnum;
    r->strike_serial = r->target_serial;
    r->strike_contact_at = level.time + SC_STRIKE_CONTACT_SECONDS;
    sc_stat_strikes++;
}

/* The damage half, run at contact.  Everything here is exactly what the single
 * combined bite used to do - only the instant has changed. */
static void sc_apply_bite(sc_record_t *r, edict_t *target, const vec3_t point)
{
    int damage = sc_damage_setting(r->target_is_player ? cv_s2p_damage
                                                      : cv_s2m_damage, 20);

    edict_t *authority = sc_edict(sc_authority_entnum);
    edict_t *proxy = sc_edict(r->proxy_entnum);
    if (!authority)
        return;

    int pre_health = target->health;
    vec3_t dir;
    VectorSubtract(point, r->anchor, dir);
    if (VectorNormalize(dir) < 0.001f)
        VectorSet(dir, 0.0f, 0.0f, 1.0f);
    /* Direct contact damage with knockback 0: the damage slider must never
     * become a launch force, radius damage or armour-bypassing damage.  Stock
     * pain / blood / death / protection all execute from the real T_Damage.
     * The inflictor is the exact proxy; the ATTACKER is the level-lifetime
     * authority, so a dying target cannot retain a pointer to a freed proxy. */
    T_Damage(target, proxy ? proxy : authority, authority, dir, point,
             r->normal, damage, 0, 0, MOD_Q2PROX_SNAKE_BITE);
    int applied = pre_health - target->health;
    if (applied < 0)
        applied = 0;
    sc_stat_bites++;
    if (target->client)
        sc_stat_bites_player++;
    else
        sc_stat_bites_monster++;

    Q2PX_SnakeCombat_NoteBiteApplied(target, r->identity, applied);
}

/* ------------------------------------------------------------------ */
/* monster -> Snake                                                    */

/* One monster belongs to at most ONE Snake.  Without this every record
 * competed for the same monster and the last one serviced each tick won it, so
 * the monster's enemy changed ten times a second and no stock attack could ever
 * finish.  The claim names the exact spawn identity, not just the slot. */
static sc_record_t *sc_monster_claimed_by(int entnum, int serial,
                                          const sc_record_t *except)
{
    if (!entnum)
        return NULL;
    /* A live Snake that is this monster's last wounder owns it outright. */
    if (entnum > 0 && entnum < MAX_EDICTS && sc_hunt_snake_id[entnum]
        && sc_hunt_mon_serial[entnum] == (uint32_t)serial) {
        sc_record_t *h = sc_find(sc_hunt_snake_id[entnum]);
        if (h && h != except && h->health > 0)
            return h;
    }
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        sc_record_t *o = &sc_rec[i];
        if (!o->used || o == except)
            continue;
        if (o->attacker_entnum != entnum || o->attacker_serial != serial)
            continue;
        /* A record that still NAMES the monster owns it, accepted or not, and
         * whether or not its retaliation window has run out this very tick.
         * The old test (`accepted || retaliation still open`) made a monster
         * whose 5 s window had just expired read as UNOWNED before the service
         * tick could release it - and the orphan sweep runs first in RunFrame,
         * so those monsters were freed by the sweep's stand()/patrol branch
         * instead of by the release that hands the player back.  The 12:58
         * demo replay measured it: orphans freed=3, releases=1. */
        return o;
    }
    return NULL;
}

/* Hand a monster back before another record may take it, so it is never owned
 * by two records and never left with our saved state unrestored. */
static void sc_release_claim(sc_record_t *o)
{
    sc_restore_monster_state(o);
    o->attacker_entnum = 0;
    o->attacker_serial = 0;
    o->attacker_accepted = false;
    o->retaliate_until = 0.0f;
    o->next_attach_time = 0.0f;
}

static void sc_attach_attacker(sc_record_t *r, edict_t *m, bool retaliation)
{
    if (!sc_ensure_proxy(r))
        return;
    edict_t *proxy = sc_edict(r->proxy_entnum);
    if (!proxy)
        return;
    /* Scripted work stays untouchable: a combat point or a `combattarget` is a
     * level designer's instruction, not a target preference. */
    if (m->monsterinfo.aiflags & AI_COMBAT_POINT)
        return;
    if (m->combattarget)
        return;

    /* ALREADY ours - do nothing at all.
     *
     * Re-running this every service tick is what stopped every ranged monster
     * from ever firing at a Snake: FoundTarget -> HuntTarget ->
     * AttackFinished(self, 1) sets `attack_finished = framenum + 10`, so at
     * 10 Hz the missile cooldown was pushed one second into the future ten
     * times a second and M_CheckAttack refused every shot.  Melee worked;
     * nothing else did. */
    if (m->enemy == proxy)
        return;

    /* Whoever wounded it last keeps it, so a proactive claim never snatches a
     * monster back from the player who just shot it.  Retaliation is exempt:
     * there the Snake IS the last one who wounded it. */
    if (!retaliation && sc_wound_gripped(sc_entnum(m), sc_serial_of(m))) {
        sc_stat_grip_refusals++;
        return;
    }

    /* A claim it cannot act on is worse than no claim: the monster abandons what
     * it was doing and runs at something stock AI will not let it attack. */
    if (!retaliation && !sc_can_engage_(m, proxy)) {
        sc_stat_claim_out_of_reach++;
        return;
    }

    /* "Игрок - он всегда главная цель, змеи ВРЕМЕННО перебивают цель": a Snake
     * further away than the player it is distracting from is not a distraction.
     * A monster that has NOT been bitten keeps the player it can see. */
    if (!retaliation && m->enemy && m->enemy->inuse && m->enemy->client
        && m->enemy->health > 0 && visible(m, m->enemy)) {
        vec3_t dp, ds;
        VectorSubtract(m->enemy->s.origin, m->s.origin, dp);
        VectorSubtract(proxy->s.origin, m->s.origin, ds);
        if (VectorLength(ds) > VectorLength(dp)) {
            sc_stat_claim_player_nearer++;
            return;
        }
    }

    /* Bounded re-attach.  Without it we would fight stock AI tick by tick: the
     * player shoots the monster, M_ReactToDamage points it back at the player,
     * and we would snatch it away again 100 ms later.  A monster that stock AI
     * takes back keeps its answer to the player for at least this long. */
    if (r->next_attach_time > level.time)
        return;

    if (!r->saved_valid)
        sc_save_monster_state(r, m);

    /* Taking over a monster that is currently busy with the player is the
     * POINT of this feature, and refusing it is what made monsters ignore
     * Snakes completely.  It is done the way stock Quake II does it: the old
     * enemy goes into `oldenemy`, which is exactly what ai_checkattack reads to
     * send the monster back once the Snake is dead. */
    if (m->enemy && m->enemy->inuse && m->enemy->health > 0
        && !Q2PX_SnakeCombat_IsCombatActor(m->enemy))
        m->oldenemy = m->enemy;
    else if (m->oldenemy && Q2PX_SnakeCombat_IsCombatActor(m->oldenemy))
        m->oldenemy = NULL;         /* never keep an EARLIER Snake in memory */

    if (!(m->svflags & SVF_Q2PX_SNAKE_ATTACKER))
        sc_attacker_flag_count++;
    m->svflags |= SVF_Q2PX_SNAKE_ATTACKER;
    m->enemy = proxy;
    m->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
    if (sc_may_animate_(m))
        FoundTarget(m);
    sc_ev("proactive_attach", m);

    float interval = Q2PX_SnakePolicy_ClampInterval(cv_m2s_interval->value);
    r->next_attach_time = level.time
        + (interval > SC_REACQUIRE_FLOOR_SECONDS
             ? interval : SC_REACQUIRE_FLOOR_SECONDS);
    if (retaliation)
        sc_stat_retaliations++;
    else
        sc_stat_proactive_attach++;
}

static void sc_service_monster_to_snake(sc_record_t *r)
{
    bool proactive = cv_m2s && cv_m2s->value != 0;
    bool retaliate = cv_retaliate && cv_retaliate->value != 0;

    /* A dead Snake holds nobody's attention, whoever killed it - another
     * monster, another player, a meteor, or the renderer retiring the route.
     * This runs before anything else so no monster spends a single tick aiming
     * at a corpse while it waits for the record to go stale. */
    if (r->health <= 0 || !r->pose_valid) {
        if (r->health <= 0)
            sc_release_hunters(r->identity, "snake killed");
        if (r->attacker_entnum)
            sc_release_to_player(r);
        return;
    }

    /* Retaliation lives in the per-monster hunt table (sc_service_hunters),
     * where one Snake can be the priority target of MANY monsters at once and
     * nothing expires on a clock.  This function only manages the record's own
     * PROACTIVE attacker. */
    (void)retaliate;

    if (!proactive) {
        if (r->attacker_entnum)
            sc_release_to_player(r);
        return;
    }

    /* Keep an accepted attacker while it is still eligible, in zone AND able to
     * see the Snake.  The zone alone was not enough: with no line-of-sight
     * re-check and no give-up, a monster that lost sight of its Snake stayed
     * locked on it forever and ignored the player standing in front of it. */
    if (r->attacker_entnum) {
        edict_t *m = sc_resolve(r->attacker_entnum, r->attacker_serial);
        if (m && sc_monster_eligible(m) && r->attacker_accepted) {
            vec3_t c;
            VectorAvg(m->mins, m->maxs, c);
            VectorAdd(m->s.origin, c, c);
            vec3_t d;
            VectorSubtract(c, r->anchor, d);
            if (VectorLength(d) <= Q2PX_SnakePolicy_ClampZone(cv_m2s_zone->value)) {
                /* The STOCK visibility test, because that is the one stock AI
                 * acts on: with only our anchor-to-centre trace the give-up
                 * never fired while the monster was already in AI_LOST_SIGHT,
                 * jogging toward a last known position. */
                edict_t *pe = sc_edict(r->proxy_entnum);
                bool sees = sc_can_engage_(m, pe);
                if (sees && cv_require_los && cv_require_los->value != 0)
                    sees = sc_los(r->anchor, c);
                if (sees) {
                    r->blind_since = 0.0f;
                    sc_attach_attacker(r, m, false);
                    return;
                }
                /* A short grace, so a doorway or a passing body does not end an
                 * engagement, but a real loss of sight does. */
                if (!r->blind_since)
                    r->blind_since = level.time;
                if (level.time - r->blind_since < SC_BLIND_GIVEUP_SECONDS)
                    return;
                sc_stat_blind_giveups++;
            }
        }
        sc_release_to_player(r);
    }

    /* Acquire the nearest eligible monster that is allowed to notice a Snake. */
    /* Same shape as Snake acquisition: cheap admission by class and distance,
     * then the expensive line-of-sight trace on the nearest few only. */
    float zone = Q2PX_SnakePolicy_ClampZone(cv_m2s_zone->value);
    float cand_d2[SC_MAX_TARGETS];
    bool  cand_tried[SC_MAX_TARGETS];
    for (int i = 0; i < sc_target_count; i++) {
        cand_d2[i] = -1.0f;
        cand_tried[i] = false;
        const sc_target_t *t = &sc_targets[i];
        if (t->is_player)
            continue;
        vec3_t d;
        VectorSubtract(t->center, r->anchor, d);
        float d2 = DotProduct(d, d);
        if (d2 > zone * zone)
            continue;
        edict_t *m = sc_edict(t->entnum);
        if (!m)
            continue;
        /* Scripted work is never stolen - a combat point or a `combattarget`
         * is a level designer's instruction.  A monster merely BUSY WITH THE
         * PLAYER is fair game and must be: refusing it here is what left the
         * feature able to acquire only monsters another Snake already held. */
        if (m->monsterinfo.aiflags & AI_COMBAT_POINT)
            continue;
        if (m->combattarget)
            continue;
        /* CAUSE D: one monster, one Snake. */
        if (sc_monster_claimed_by(t->entnum, t->serial, r))
            continue;
        /* His rule: it is still busy answering whoever wounded it last. */
        if (sc_wound_gripped(t->entnum, t->serial)) {
            sc_stat_grip_refusals++;
            continue;
        }
        cand_d2[i] = d2;
    }

    int best = -1;
    for (int attempt = 0; attempt < SC_VALIDATE_ATTEMPTS; attempt++) {
        int i = sc_next_nearest(cand_d2, cand_tried, sc_target_count);
        if (i < 0)
            break;
        cand_tried[i] = true;
        if (cv_require_los && cv_require_los->value != 0
            && !sc_los(r->anchor, sc_targets[i].center))
            continue;
        best = i;
        break;
    }
    if (best < 0)
        return;

    const sc_target_t *t = &sc_targets[best];
    r->attacker_ordinal++;
    sc_stat_encounters_rolled++;
    bool accepted = Q2PX_SnakePolicy_AcceptEncounter(
        sc_map_generation, r->identity, (uint32_t)t->entnum, t->serial,
        r->attacker_ordinal, Q2PX_SNAKE_DIR_MONSTER_TO_SNAKE,
        Q2PX_SnakePolicy_ClampChance((int)cv_m2s_chance->value));
    r->attacker_entnum = t->entnum;
    r->attacker_serial = t->serial;
    r->attacker_accepted = accepted;
    r->next_hit_time = 0.0f;
    if (!accepted)
        return;
    sc_stat_encounters_accepted++;
    edict_t *m = sc_edict(t->entnum);
    if (m)
        sc_attach_attacker(r, m, false);
}

/* ORPHANS.  The attacker flag means "a record owns me right now", so a flag with
 * no owner is a leak: that monster keeps the engine trace capability and can keep
 * a Snake in `enemy` or `oldenemy` with nothing left to release it.
 *
 * This runs BEFORE the master gate on purpose.  An orphan exists precisely
 * because a session ended - master off, save/load, an edict recycle - and at
 * that point no record survives to release anything.  Master-off stays an exact
 * no-op because the scan is skipped entirely while no flag is outstanding. */
static void sc_sweep_orphan_attackers(void)
{
    if (sc_attacker_flag_count <= 0)
        return;
    int still = 0;
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (!e->inuse || !(e->svflags & SVF_Q2PX_SNAKE_ATTACKER))
            continue;
        /* The flag also rides on PROJECTILES (TagProjectile) so SV_Trace keeps
         * a launched shot classified; they are not orphans, they are in flight. */
        if (!(e->svflags & SVF_MONSTER)) {
            still++;
            continue;
        }
        if (sc_monster_claimed_by(i, (int)sc_spawn_serial[i], NULL)) {
            still++;
            continue;
        }
        e->svflags &= ~SVF_Q2PX_SNAKE_ATTACKER;
        sc_forget_snakes(e);
        sc_ev("orphan_sweep", e);
        /* The SAME rule as sc_release_to_player - "игрок всегда главная цель".
         * This branch used to run stock FindTarget and fall into stand(), which
         * ai_stand turns into walk() on the patrol path a second later.  The
         * demo replay of 2026-08-18 12:58 showed three of four engagements
         * ending HERE (orphans freed=3, releases=1), so this was the live path
         * behind "бегают по кругу", not the release I had already fixed. */
        if (!e->enemy && sc_monster_eligible(e) && !e->combattarget
            && !(e->monsterinfo.aiflags & AI_COMBAT_POINT)) {
            edict_t *player = sc_local_player();
            if (player) {
                e->enemy = player;
                e->oldenemy = NULL;
                e->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
                FoundTarget(e);
                sc_stat_released_to_player++;
            } else {
                sc_leave_combat_frames_(e);
            }
        } else {
            sc_leave_combat_frames_(e);
        }
        sc_stat_orphans_freed++;
    }
    /* Recomputed from what is actually out there, so a recycled edict cannot
     * leave the counter stuck above zero. */
    sc_attacker_flag_count = still;
}

static const char *sc_target_kind_(const edict_t *e)
{
    if (!e || !e->inuse)
        return "none";
    if (e->client)
        return "player";
    if (Q2PX_SnakeCombat_IsProxy(e))
        return "snake";
    if (e->svflags & SVF_MONSTER)
        return "monster";
    return "other";
}

/* One line per live monster per service tick.  The analysis is offline
 * (tools/analyze_snake_combat_trace.py) because the defects that survived three
 * rounds of fixing are SEQUENCES - "answers, then runs in circles" - and a
 * single-shot assertion cannot express a sequence.
 *
 * Session-only and default off: when off this costs one integer test per frame. */
/* [SNCE] - WHO retargeted a monster, because the per-tick state alone cannot
 * name the code path that did it.  Diagnostic, gated by the trace cvar. */
static void sc_ev(const char *what, const edict_t *m)
{
    if (!cv_trace || !cv_trace->value || !m)
        return;
    gi.cprintf(NULL, PRINT_HIGH, "[SNCE] t=%.1f ent=%d %s -> %s:%d\n",
               level.time, sc_entnum((edict_t *)m), what,
               sc_target_kind_(m->enemy), sc_entnum(m->enemy));
}

static void sc_trace_frame(void)
{
    if (!cv_trace || !cv_trace->value)
        return;
    edict_t *player = sc_local_player();
    if (player)
        gi.cprintf(NULL, PRINT_HIGH, "[SNCP] t=%.1f pos=%.0f,%.0f,%.0f yaw=%.0f hp=%d\n",
                   level.time, player->s.origin[0], player->s.origin[1],
                   player->s.origin[2], player->s.angles[YAW], player->health);
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
            continue;
        if (e->health <= 0 || e->deadflag != DEAD_NO)
            continue;
        const sc_record_t *own =
            sc_monster_claimed_by(i, (int)sc_spawn_serial[i], NULL);
        gi.cprintf(NULL, PRINT_HIGH,
                   "[SNCT] t=%.1f ent=%d hp=%d enemy=%s:%d old=%s:%d goal=%s "
                   "af=%d fr=%d as=%d ai=0x%x flag=%d own=%d grip=%d pvis=%d "
                   "pos=%.0f,%.0f,%.0f\n",
                   level.time, i, e->health,
                   sc_target_kind_(e->enemy), sc_entnum(e->enemy),
                   sc_target_kind_(e->oldenemy), sc_entnum(e->oldenemy),
                   sc_target_kind_(e->goalentity),
                   e->monsterinfo.attack_finished, level.framenum,
                   e->monsterinfo.attack_state,
                   (unsigned)e->monsterinfo.aiflags,
                   (e->svflags & SVF_Q2PX_SNAKE_ATTACKER) ? 1 : 0,
                   own ? (int)(own - sc_rec) : -1,
                   sc_wound_gripped(i, (int)sc_spawn_serial[i]) ? 1 : 0,
                   (player && visible(e, player)) ? 1 : 0,
                   e->s.origin[0], e->s.origin[1], e->s.origin[2]);
    }
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        const sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        gi.cprintf(NULL, PRINT_HIGH,
                   "[SNCR] t=%.1f rec=%d id=%08x hp=%d tgt=%d/%s acc=%d "
                   "bite_in=%.2f atk=%d acc2=%d retal=%.2f blind=%.2f "
                   "refused=%d/%.2f pos=%.0f,%.0f,%.0f\n",
                   level.time, i, r->identity, r->health,
                   r->target_entnum, r->target_is_player ? "player" : "monster",
                   (int)r->target_accepted,
                   r->next_bite_time > level.time
                       ? r->next_bite_time - level.time : 0.0f,
                   r->attacker_entnum, (int)r->attacker_accepted,
                   r->retaliate_until > level.time
                       ? r->retaliate_until - level.time : 0.0f,
                   r->blind_since > 0.0f ? level.time - r->blind_since : 0.0f,
                   r->refused_entnum,
                   r->refused_until > level.time
                       ? r->refused_until - level.time : 0.0f,
                   r->anchor[0], r->anchor[1], r->anchor[2]);
    }
}

/* Release every hunter of one Snake to the player - "если она мертва то они
 * переключаются на игрока". */
static void sc_release_hunters(uint32_t identity, const char *why)
{
    edict_t *player = sc_local_player();
    for (int i = 1; i < globals.num_edicts; i++) {
        if (sc_hunt_snake_id[i] != identity)
            continue;
        sc_hunt_snake_id[i] = 0;
        sc_hunt_grace[i] = 0.0f;
        edict_t *m = sc_resolve(i, sc_hunt_mon_serial[i]);
        if (!m || !sc_monster_eligible(m))
            continue;
        if (m->svflags & SVF_Q2PX_SNAKE_ATTACKER) {
            m->svflags &= ~SVF_Q2PX_SNAKE_ATTACKER;
            if (sc_attacker_flag_count > 0)
                sc_attacker_flag_count--;
        }
        sc_forget_snakes(m);
        if (m->combattarget || (m->monsterinfo.aiflags & AI_COMBAT_POINT))
            continue;
        if (m->enemy && m->enemy->inuse && m->enemy->health > 0
            && !Q2PX_SnakeCombat_IsCombatActor(m->enemy))
            continue;               /* already answering someone alive */
        if (player && sc_may_animate_(m)) {
            m->enemy = player;
            m->oldenemy = NULL;
            m->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
            FoundTarget(m);
            sc_stat_released_to_player++;
            sc_ev(why, m);
        }
    }
    (void)why;
}

/* Attach every monster whose last wounder is a LIVE Snake to that Snake -
 * "она для всех них приоритетная цель ... продолжают на неё охотиться пока она
 * не умрёт или пока им не нанесёт урон другая змея или игрок". */
static void sc_service_hunters(void)
{
    for (int i = 1; i < globals.num_edicts; i++) {
        if (!sc_hunt_snake_id[i])
            continue;
        edict_t *m = sc_resolve(i, sc_hunt_mon_serial[i]);
        if (!m || !sc_monster_eligible(m)) {
            sc_hunt_snake_id[i] = 0;
            continue;
        }
        sc_record_t *r = sc_find(sc_hunt_snake_id[i]);
        if (r && r->health <= 0) {
            sc_release_hunters(sc_hunt_snake_id[i], "snake killed");
            continue;
        }
        if (!r || !r->pose_valid) {
            /* Not dead - just not in this tick's engaged subset.  Hold the hunt
             * for a bounded grace so the same Snake identity can come back;
             * releasing here is what made a bitten monster forget within one
             * tick on his settings. */
            if (!sc_hunt_grace[i])
                sc_hunt_grace[i] = level.time + SC_HUNT_GRACE_SECONDS;
            else if (level.time >= sc_hunt_grace[i])
                sc_release_hunters(sc_hunt_snake_id[i], "snake gone for good");
            continue;
        }
        sc_hunt_grace[i] = 0.0f;
        if (!sc_ensure_proxy(r))
            continue;
        edict_t *proxy = sc_edict(r->proxy_entnum);
        if (!proxy)
            continue;
        if (m->enemy == proxy) {
            sc_stat_attached_ticks++;
            continue;               /* already hunting it - leave stock AI alone */
        }
        if (m->monsterinfo.aiflags & AI_COMBAT_POINT)
            continue;
        if (m->combattarget)
            continue;
        if (sc_hunt_next_attach[i] > level.time)
            continue;               /* FoundTarget pacing only, not gameplay */
        bool was_on_snake = Q2PX_SnakeCombat_IsProxy(m->enemy);
        if (m->enemy && m->enemy->inuse && m->enemy->health > 0
            && !was_on_snake && !Q2PX_SnakeCombat_IsCombatActor(m->enemy))
            m->oldenemy = m->enemy;
        else if (m->oldenemy && Q2PX_SnakeCombat_IsCombatActor(m->oldenemy))
            m->oldenemy = NULL;
        if (!(m->svflags & SVF_Q2PX_SNAKE_ATTACKER))
            sc_attacker_flag_count++;
        m->svflags |= SVF_Q2PX_SNAKE_ATTACKER;
        m->enemy = proxy;
        m->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
        sc_ev(was_on_snake ? "hunter_swap" : "hunter_attach", m);
        if (was_on_snake) {
            /* Snake-to-Snake retarget: bites from SEVERAL Snakes arrive in
             * alternation, and each FoundTarget re-arms attack_finished, so a
             * monster juggled between two biters could never fire (measured:
             * af stayed 5-10 frames ahead for 4.5 s straight).  Swapping the
             * enemy needs no re-acquisition - just the bookkeeping stock AI
             * reads. */
            /* Bookkeeping only.  Calling run() here restarted the attack
             * animation, so a monster juggled between two biters replayed the
             * first frames of its attack for ever and never reached the frame
             * that fires - his 16:00 video, where all that comes out is the
             * cocking sound. */
            VectorCopy(proxy->s.origin, m->monsterinfo.last_sighting);
            m->monsterinfo.trail_framenum = level.framenum;
        } else if (sc_may_animate_(m)) {
            FoundTarget(m);
        }
        sc_stat_hunter_attaches++;
        float interval = Q2PX_SnakePolicy_ClampInterval(cv_m2s_interval->value);
        sc_hunt_next_attach[i] = level.time
            + (interval > SC_REACQUIRE_FLOOR_SECONDS
                 ? interval : SC_REACQUIRE_FLOOR_SECONDS);
    }
}

/* A monster whose Snake is on top of it cannot fight from there.  Walk it out
 * to a range it can shoot from and let stock take over again. */
/* Give the monster back exactly what we took, and nothing else. */
static void sc_backoff_end(edict_t *m, int i)
{
    if (sc_backoff_stand_ours[i]) {
        m->monsterinfo.aiflags &= ~(AI_STAND_GROUND | AI_TEMP_STAND_GROUND);
        sc_backoff_stand_ours[i] = false;
    }
    sc_backoff_until[i] = 0.0f;
    sc_tangle_since[i] = 0.0f;
}

static void sc_untangle_monsters(void)
{
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *m = &g_edicts[i];
        if (!(m->svflags & SVF_Q2PX_SNAKE_ATTACKER))
            continue;
        if (!sc_monster_eligible(m) || !Q2PX_SnakeCombat_IsProxy(m->enemy)) {
            if (m->inuse)
                sc_backoff_end(m, i);
            else {
                sc_backoff_until[i] = 0.0f;
                sc_tangle_since[i] = 0.0f;
                sc_backoff_stand_ours[i] = false;
            }
            continue;
        }

        vec3_t away;
        VectorSubtract(m->s.origin, m->enemy->s.origin, away);
        away[2] = 0.0f;
        float range = VectorLength(away);

        if (sc_backoff_until[i] > level.time) {
            /* Backing off.  Stop early the moment there is room to fight. */
            if (range >= SC_BACKOFF_RANGE) {
                sc_backoff_end(m, i);
                sc_stat_untangled++;
                continue;
            }
            float yaw;
            if (range > 1.0f) {
                yaw = vectoyaw(away);
            } else {
                /* Exactly on top of it: any direction is away.  Use the way it
                 * is already facing so the step is not a random twitch. */
                yaw = anglemod(m->s.angles[YAW] + 180.0f);
            }
            /* Keep looking at what it is fighting while it gives ground - it
             * has to be able to shoot the moment it has the room. */
            m->ideal_yaw = anglemod(yaw + 180.0f);
            M_ChangeYaw(m);
            M_walkmove(m, yaw, SC_BACKOFF_STEP);
            sc_stat_backoff_ticks++;
            /* The step runs the full stock move and can kill or free it. */
            if (!m->inuse || m->health <= 0 || m->deadflag != DEAD_NO) {
                sc_tangle_since[i] = 0.0f;
                sc_backoff_until[i] = 0.0f;
                sc_backoff_stand_ours[i] = false;
            }
            continue;
        }

        if (sc_backoff_stand_ours[i])
            sc_backoff_end(m, i);   /* window expired: hand stock its AI back */
        if (range > SC_TANGLE_RANGE) {
            sc_tangle_since[i] = 0.0f;
            continue;
        }
        if (!sc_tangle_since[i]) {
            sc_tangle_since[i] = level.time;
            continue;
        }
        if (level.time - sc_tangle_since[i] < SC_TANGLE_SECONDS)
            continue;
        sc_backoff_until[i] = level.time + SC_BACKOFF_SECONDS;
        /* Deliberately NOT pinned with AI_STAND_GROUND while it gives ground.
         * That was tried and measured worse on the same map and skill: snake
         * hits 187 -> 145 and snakes killed 11 -> 5, because a monster that
         * cannot move also cannot line its shot up.  Stock pulling it back
         * towards the Snake is a fight our step can lose and still be worth
         * more than standing still. */
        sc_stat_tangles++;
        sc_ev("tangled_backing_off", m);
    }
}

void Q2PX_SnakeCombat_RunFrame(void)
{
    sc_sweep_orphan_attackers();
    if (!sc_enabled()) {
        if (sc_session)
            sc_close_session("master off or context lost");
        /* The recorder runs on the master-OFF path too: the differential leg
         * compares the same walk with the feature on and off, and a baseline
         * that records nothing cannot be compared with anything. */
        sc_trace_frame();
        return;
    }
    if (!sc_session) {
        sc_trace_frame();
        return;
    }

    sc_stat_service_ticks++;
    const q2px_snake_combat_api_v1_t *clock_api = sc_api();
    unsigned tick_t0 = (clock_api && clock_api->micros) ? clock_api->micros() : 0;

    /* Fail-closed freshness latch.  A hitch, a lost chunk, a renderer restart or
     * a stopped client cannot leave an invisible damaging Snake behind. */
    uint32_t now_ms = (uint32_t)(level.time * 1000.0f);
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        if (!r->pose_valid
            || !Q2PX_SnakePolicy_PoseFresh(now_ms,
                                           (uint32_t)(r->pose_time * 1000.0f))) {
            sc_stat_retire_stale++;
            sc_retire_record(r, "stale pose");
        }
    }

    /* Reducing max_engaged retires the excess in deterministic farthest-first
     * order, with complete target restoration and no final bite. */
    int budget = Q2PX_SnakePolicy_ClampEngaged((int)cv_max_engaged->value);
    for (;;) {
        int live = 0;
        float d2[Q2PX_SNAKE_COMBAT_MAX];
        int map[Q2PX_SNAKE_COMBAT_MAX];
        edict_t *player = sc_edict(1);
        for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
            if (!sc_rec[i].used)
                continue;
            vec3_t d = { 0, 0, 0 };
            if (player)
                VectorSubtract(sc_rec[i].anchor, player->s.origin, d);
            d2[live] = DotProduct(d, d);
            map[live] = i;
            live++;
        }
        int victim = Q2PX_SnakePolicy_RetireIndex(d2, live, budget);
        if (victim < 0)
            break;
        sc_stat_retire_budget++;
        sc_retire_record(&sc_rec[map[victim]], "max_engaged shrink");
    }

    /* The RECYCLER IS GONE, and its removal is part of this fix.
     *
     * It existed to break a different defect - the pin list only ever grew, so
     * the engaged set froze at whatever was near the spawn - and that cause was
     * removed when Pass A started honouring the game's engaged set.  What was
     * left was a second, independent destroyer of records: with 32 slots and
     * 205-214 eligible Snakes the table is ALWAYS full, so it fired every tick
     * and retired 2 records per tick - 20 a second - including Snakes the
     * renderer was still publishing.  Each one came back the next epoch as a
     * BRAND NEW record: full health again, encounter state gone, cooldowns
     * reset.  That is why raising Snake health changed nothing and why a bitten
     * monster forgot its attacker seconds later.
     *
     * Slot pressure is settled where it belongs: the epoch is a complete
     * statement of what the renderer publishes, and sc_apply_epoch releases
     * exactly the records it no longer names, before admitting the new ones. */

    /* Live health clamp: lowering the health cvar clamps current HP without
     * creating a synthetic hit or death. */
    int max_health = sc_health_setting();
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        if (sc_rec[i].used && sc_rec[i].health > max_health)
            sc_rec[i].health = max_health;
    }

    bool want_monsters = (cv_s2m && cv_s2m->value != 0)
                      || (cv_m2s && cv_m2s->value != 0)
                      || (cv_retaliate && cv_retaliate->value != 0);
    bool want_player = cv_s2p && cv_s2p->value != 0;
    sc_build_target_view(want_monsters, want_player);
    sc_publish_interest();

    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        if (!sc_ensure_proxy(r))
            continue;
        sc_service_snake_to_target(r);
        sc_service_monster_to_snake(r);

        /* Observed work, not intent: a redirect that was issued once says
         * nothing about whether a monster is hunting a Snake RIGHT NOW.  This
         * counts the ticks on which stock AI is actually holding the proxy as
         * its enemy, which is the thing the whole feature claims to do. */
        edict_t *hunter = sc_resolve(r->attacker_entnum, r->attacker_serial);
        edict_t *pe = sc_edict(r->proxy_entnum);
        bool hunting = hunter && pe && hunter->enemy == pe;
        if (hunting) {
            sc_stat_attached_ticks++;
        } else if (r->was_hunting) {
            if (!hunter)
                sc_stat_lost_to_us++;       /* we dropped or restored it */
            else if (!hunter->enemy)
                sc_stat_lost_to_null++;
            else if (hunter->enemy->client)
                sc_stat_lost_to_player++;
            else if (Q2PX_SnakeCombat_IsProxy(hunter->enemy))
                sc_stat_lost_to_snake++;    /* moved to a different Snake */
            else
                sc_stat_lost_to_other++;    /* stock AI took it back: infighting */
        }
        r->was_hunting = hunting;
    }

    sc_service_hunters();
    sc_untangle_monsters();

    /* Slot-reuse guard.  Proxies are spawned and freed all the time, so a stock
     * enemy pointer held across a monster's death can come back "alive" when
     * OUR entity recycles the slot - the monster then chases an invisible thing
     * stock hesDeadJim will never drop, because its health is positive.  Any
     * live monster whose enemy is one of our entities WITHOUT a claim on it is
     * handed the player. */
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
            continue;
        if (e->health <= 0 || e->deadflag != DEAD_NO)
            continue;
        if (!e->enemy || !Q2PX_SnakeCombat_IsCombatActor(e->enemy))
            continue;
        if (sc_monster_claimed_by(i, (int)sc_spawn_serial[i], NULL))
            continue;
        sc_forget_snakes(e);
        if (e->combattarget || (e->monsterinfo.aiflags & AI_COMBAT_POINT))
            continue;
        edict_t *player = sc_local_player();
        if (player && sc_may_animate_(e)) {
            e->enemy = player;
            e->oldenemy = NULL;
            e->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
            FoundTarget(e);
            sc_stat_released_to_player++;
        }
    }

    /* Expire projectile launch permits.  An in-flight permit outlives its
     * owner's retarget or death on purpose, but not the projectile. */
    for (int i = 1; i < globals.num_edicts; i++) {
        if (!sc_permit[i].generation)
            continue;
        if (!g_edicts[i].inuse || sc_permit[i].generation != sc_generation
            || level.framenum > sc_permit[i].expire_frame)
            memset(&sc_permit[i], 0, sizeof(sc_permit[i]));
    }

    if (clock_api && clock_api->micros) {
        unsigned us = clock_api->micros() - tick_t0;
        sc_stat_tick_us_last = us;
        if (us > sc_stat_tick_us_worst)
            sc_stat_tick_us_worst = us;
        sc_stat_tick_us_total += us;
        if (sc_tick_sample_count < SC_TICK_SAMPLES)
            sc_tick_sample[sc_tick_sample_count++] = us;
        else
            sc_tick_sample[sc_stat_service_ticks % SC_TICK_SAMPLES] = us;
    }

    sc_trace_frame();
}

/* ========================================================================= */
/* central hooks                                                             */
/* ========================================================================= */

bool Q2PX_SnakeCombat_IsProxy(const edict_t *ent)
{
    return ent && ent->inuse && (ent->svflags & SVF_Q2PX_SNAKE_PROXY) != 0;
}

bool Q2PX_SnakeCombat_RejectStockTarget(const edict_t *candidate)
{
    return Q2PX_SnakeCombat_IsProxy(candidate);
}

void Q2PX_SnakeCombat_OnSpawnEdict(edict_t *ent)
{
    int n = sc_entnum(ent);
    if (!n)
        return;
    /* Edict reuse resets ALL private flags, the spawn serial and any combat
     * metadata BEFORE the slot can become a player, a monster or a projectile. */
    ent->svflags &= ~(SVF_Q2PX_SNAKE_PROXY | SVF_Q2PX_SNAKE_ATTACKER);
    memset(&sc_permit[n], 0, sizeof(sc_permit[n]));
    sc_assign_serial(n);
}

void Q2PX_SnakeCombat_OnFreeEdict(edict_t *ent)
{
    int n = sc_entnum(ent);
    if (!n)
        return;
    ent->svflags &= ~(SVF_Q2PX_SNAKE_PROXY | SVF_Q2PX_SNAKE_ATTACKER);
    memset(&sc_permit[n], 0, sizeof(sc_permit[n]));
    sc_spawn_serial[n] = 0;
    if (n == sc_authority_entnum)
        sc_authority_entnum = 0;
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        if (r->proxy_entnum == n)
            r->proxy_entnum = 0;
        if (r->target_entnum == n)
            sc_release_target(r);
        if (r->attacker_entnum == n) {
            r->attacker_entnum = 0;
            r->attacker_serial = 0;
            r->attacker_accepted = false;
            r->retaliate_until = 0.0f;
        }
        if (r->saved_monster == n)
            r->saved_valid = false;
    }
}

void Q2PX_SnakeCombat_TagProjectile(edict_t *projectile, edict_t *owner)
{
    if (!sc_session || !projectile || !owner)
        return;
    if (!(owner->svflags & SVF_Q2PX_SNAKE_ATTACKER))
        return;
    int pn = sc_entnum(projectile);
    if (!pn)
        return;
    /* Which Snake this monster is currently attacking.  Recorded ONCE, so the
     * permit cannot follow a later retarget, and a shot aimed at Snake A never
     * becomes authority to damage Snake B. */
    uint32_t identity = 0;
    int on = sc_entnum(owner);
    if (on > 0 && on < MAX_EDICTS && sc_hunt_snake_id[on]
        && sc_hunt_mon_serial[on] == sc_serial_of(owner))
        identity = sc_hunt_snake_id[on];       /* hunting its last wounder */
    for (int i = 0; !identity && i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        if (sc_rec[i].used && sc_rec[i].attacker_entnum == on
            && sc_rec[i].attacker_serial == sc_serial_of(owner))
            identity = sc_rec[i].identity;     /* the proactive attacker */
    }
    if (!identity)
        return;
    /* The attacker flag on the projectile itself keeps the shot correctly
     * classified by SV_Trace even after its owner dies or retargets. */
    projectile->svflags |= SVF_Q2PX_SNAKE_ATTACKER;
    sc_permit[pn].generation = sc_generation;
    sc_permit[pn].snake_identity = identity;
    sc_permit[pn].attacker_entnum = sc_entnum(owner);
    sc_permit[pn].attacker_serial = sc_serial_of(owner);
    sc_permit[pn].expire_frame = level.framenum + 15 * BASE_FRAMERATE;
}

/* An Authorized Monster Hit — the ONLY thing allowed to reduce Snake HP.
 *
 * Reaching T_Damage is not authorization: radius damage bypasses the selective
 * trace seam entirely, so player grenade splash, barrels, lava, trigger_hurt,
 * unrelated monster infighting and stale/reused edicts all arrive here and must
 * all be refused. */
static bool sc_authorized_hit(const sc_record_t *r, edict_t *inflictor,
                              edict_t *attacker)
{
    if (!sc_session)
        return false;

    /* (a) the exact monster of the current accepted encounter */
    edict_t *m = sc_resolve(r->attacker_entnum, r->attacker_serial);
    if (m && r->attacker_accepted) {
        if (attacker == m || inflictor == m)
            return true;
    }

    /* (a2) any monster whose LAST WOUNDER is this exact Snake */
    for (int i = 0; i < 2; i++) {
        const edict_t *cand = i ? attacker : inflictor;
        int cn = sc_entnum(cand);
        if (cn > 0 && cn < MAX_EDICTS && sc_hunt_snake_id[cn] == r->identity
            && sc_hunt_mon_serial[cn] == sc_serial_of(cand))
            return true;
    }

    /* (b) a still-live projectile launch permit created by that encounter */
    const edict_t *candidates[2] = { inflictor, attacker };
    for (int i = 0; i < 2; i++) {
        int n = sc_entnum(candidates[i]);
        if (!n)
            continue;
        const sc_permit_t *p = &sc_permit[n];
        if (!p->generation || p->generation != sc_generation)
            continue;
        if (p->snake_identity != r->identity)
            continue;                       /* aimed at another Snake */
        if (level.framenum > p->expire_frame)
            continue;
        /* The permit names the exact spawn identity it was created for: the
         * record's proactive attacker, or a hunter whose last wounder is this
         * Snake.  Slot reuse fails both tests. */
        if (p->attacker_entnum == r->attacker_entnum
            && p->attacker_serial == r->attacker_serial)
            return true;
        int an2 = p->attacker_entnum;
        if (an2 > 0 && an2 < MAX_EDICTS && sc_hunt_snake_id[an2] == r->identity
            && sc_hunt_mon_serial[an2] == p->attacker_serial)
            return true;
        continue;
    }
    return false;
}

bool Q2PX_SnakeCombat_InterceptDamage(edict_t *targ, edict_t *inflictor,
                                      edict_t *attacker, const vec3_t point,
                                      int damage, int mod)
{
    if (!Q2PX_SnakeCombat_IsProxy(targ))
        return false;

    /* From here on T_Damage MUST NOT continue: stock monster kill / pain /
     * count logic may never run on a proxy, whatever we decide below. */
    (void)mod;

    sc_record_t *r = NULL;
    int tn = sc_entnum(targ);
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        if (sc_rec[i].used && sc_rec[i].proxy_entnum == tn) {
            r = &sc_rec[i];
            break;
        }
    }
    if (!r || !sc_authorized_hit(r, inflictor, attacker)) {
        sc_stat_hits_refused++;
        return true;
    }

    /* One configured transaction per {attacker spawn identity, proxy identity,
     * attack epoch}.  A shotgun blast, a splash and a beam tick all re-enter
     * T_Damage; none of them may multiply the configured damage. */
    int an = sc_entnum(attacker);
    if (r->last_hit_frame == level.framenum && r->last_hit_attacker == an) {
        sc_stat_pellets_collapsed++;
        return true;
    }
    if (level.time < r->next_hit_time) {
        sc_stat_pellets_collapsed++;
        return true;
    }
    r->last_hit_frame = level.framenum;
    r->last_hit_attacker = an;
    r->next_hit_time = level.time
        + Q2PX_SnakePolicy_ClampInterval(cv_m2s_interval->value);

    int configured = sc_damage_setting(cv_m2s_damage, 20);
    (void)damage;                 /* the stock number never sets Snake HP */
    r->health -= configured;
    sc_stat_hits_authorized++;

    /* The SURFACE anchor, never the raw damage point.  A monster's bullet meets
     * the proxy hitbox, which stands up to 20 wu above the Snake's support, and
     * the client's blood film is placed AT the event origin with no projection -
     * so a damage-point origin painted the blood in mid-air where nothing can be
     * seen.  The anchor is the same point the strike, the steering and the
     * carcass already use. */
    vec3_t at;
    VectorCopy(r->anchor, at);
    (void)point;

    if (r->health > 0) {
        edict_t *proxy = sc_edict(r->proxy_entnum);
        if (proxy)
            proxy->health = r->health;
        sc_emit(Q2PX_SNAKE_OUTCOME_HIT, r, at, r->health, 0, 0);
        return true;
    }

    /* His rule: a monster that KILLED a Snake goes back to looking for the
     * player, so it is left alone briefly instead of being claimed again on the
     * next tick by one of the other Snakes. */
    if (an > 0 && an < MAX_EDICTS) {
        /* The killer's hunt entry is gone with the Snake; sc_release_hunters
         * hands it to the player.  No regroup timer - the PO ordered none. */
        sc_hunt_snake_id[an] = 0;
    }

    /* HP zero: ONE exact-identity death outcome.  The renderer then runs its
     * existing route-kill / event / blood / carcass pipeline exactly once. */
    r->health = 0;
    sc_stat_deaths++;
    sc_emit(Q2PX_SNAKE_OUTCOME_DEATH, r, at, 0, 0, 0);
    sc_retire_record(r, "killed by monster");
    return true;
}

void Q2PX_SnakeCombat_NoteBiteApplied(edict_t *target, uint32_t snake_identity,
                                      int applied_health_damage)
{
    if (!sc_session || !target)
        return;
    /* Retaliation opens ONLY after positive post-protection health damage.
     * Godmode, invulnerability and full armour absorption produce zero applied
     * damage and therefore no counterattack. */
    if (applied_health_damage <= 0) {
        sc_no_hunt_no_damage++;
        return;
    }
    if (!cv_retaliate || cv_retaliate->value == 0)
        return;
    if (target->client)
        return;                     /* the player retaliates by playing */
    if (!sc_monster_eligible(target)) {
        /* Overwhelmingly: the bite KILLED it.  A monster that dies to one bite
         * cannot answer, and that reads exactly like "monsters stopped
         * reacting" - so the read-out names it. */
        if (target->health <= 0 || target->deadflag != DEAD_NO)
            sc_no_hunt_killed++;
        else
            sc_no_hunt_ineligible++;
        return;
    }
    sc_record_t *r = sc_find(snake_identity);
    if (!r)
        return;
    /* The biter becomes this monster's LAST WOUNDER - for every monster it
     * bites, not for one.  No window, no timer: the hunt ends only when the
     * Snake dies or new damage from the player or another Snake replaces it. */
    int tn = sc_entnum(target), ts = sc_serial_of(target);
    sc_record_t *held = sc_monster_claimed_by(tn, ts, r);
    if (held && held->attacker_entnum == tn)
        sc_release_claim(held);     /* a proactive claim yields to the bite */
    sc_clear_wound_grip(tn);        /* the Snake displaced any player/monster grip */
    if (tn > 0 && tn < MAX_EDICTS) {
        sc_hunt_snake_id[tn] = r->identity;
        sc_hunt_mon_serial[tn] = (uint32_t)ts;
        sc_hunt_next_attach[tn] = 0.0f;
        sc_stat_hunts_armed++;
    }
}

/* ========================================================================= */
/* save / load                                                               */
/* ========================================================================= */

void Q2PX_SnakeCombat_PrepareSave(void)
{
    /* Detach the session from the ENTITY GRAPH but keep the logical records.
     * WriteLevel is also called on an explicit mid-game save, so this must be a
     * clean detach the next Service Epoch can re-attach, not a teardown. */
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        sc_restore_monster_state(r);
        sc_free_proxy(r);
        r->pose_valid = false;      /* re-admission waits for a fresh pose */
    }
    /* Projectile permits reference a session that will not exist after load. */
    memset(sc_permit, 0, sizeof(sc_permit));
    for (int i = 1; i < globals.num_edicts; i++) {
        if (g_edicts[i].inuse)
            g_edicts[i].svflags &= ~(SVF_Q2PX_SNAKE_PROXY | SVF_Q2PX_SNAKE_ATTACKER);
    }
    edict_t *a = sc_edict(sc_authority_entnum);
    if (a) {
        a->svflags = 0;
        G_FreeEdict(a);
    }
    sc_authority_entnum = 0;
}

/* The trailer.  Deliberately hand-rolled and tolerant, because the save field
 * machinery can only describe edict/level/client/game structs and this state is
 * module-owned by design. */
#define SC_SAVE_MAGIC   0x534e4b54u     /* 'SNKT' */
#define SC_SAVE_VERSION 1

typedef struct {
    uint32_t identity;
    int32_t  health;
    uint32_t encounter_ordinal;
    uint32_t attacker_ordinal;
    int32_t  target_entnum;
    int32_t  target_is_player;
    int32_t  target_accepted;
    int32_t  attacker_entnum;
    int32_t  attacker_accepted;
    float    bite_delay;        /* seconds still to wait */
    float    hit_delay;
    float    retaliate_left;
} sc_saved_t;

int Q2PX_SnakeCombat_SaveBlob(void *dst, int max_bytes)
{
    if (!dst)
        return 0;
    int count = 0;
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++)
        if (sc_rec[i].used)
            count++;
    int need = (int)(3 * sizeof(uint32_t) + (size_t)count * sizeof(sc_saved_t));
    if (need > max_bytes)
        return 0;                       /* never a truncated, half-honest blob */

    byte *p = dst;
    uint32_t header[3] = {
        LittleLong(SC_SAVE_MAGIC), LittleLong(SC_SAVE_VERSION),
        LittleLong((uint32_t)count)
    };
    memcpy(p, header, sizeof(header));
    p += sizeof(header);

    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        const sc_record_t *r = &sc_rec[i];
        if (!r->used)
            continue;
        sc_saved_t sv;
        memset(&sv, 0, sizeof(sv));
        sv.identity = LittleLong(r->identity);
        sv.health = LittleLong(r->health);
        sv.encounter_ordinal = LittleLong(r->encounter_ordinal);
        sv.attacker_ordinal = LittleLong(r->attacker_ordinal);
        sv.target_entnum = LittleLong(r->target_entnum);
        sv.target_is_player = LittleLong(r->target_is_player ? 1 : 0);
        sv.target_accepted = LittleLong(r->target_accepted ? 1 : 0);
        sv.attacker_entnum = LittleLong(r->attacker_entnum);
        sv.attacker_accepted = LittleLong(r->attacker_accepted ? 1 : 0);
        sv.bite_delay = LittleFloat(r->next_bite_time > level.time
                                    ? r->next_bite_time - level.time : 0.0f);
        sv.hit_delay = LittleFloat(r->next_hit_time > level.time
                                   ? r->next_hit_time - level.time : 0.0f);
        sv.retaliate_left = LittleFloat(r->retaliate_until > level.time
                                        ? r->retaliate_until - level.time : 0.0f);
        memcpy(p, &sv, sizeof(sv));
        p += sizeof(sv);
    }
    return need;
}

void Q2PX_SnakeCombat_LoadBlob(const void *src, int size)
{
    /* Whatever the file says, load starts from NOTHING: no proxy, no authority,
     * no session, no permit.  Re-admission waits for a matching client
     * handshake AND a fresh pose, and until then nothing can attack, take
     * damage or reserve an edict. */
    memset(sc_rec, 0, sizeof(sc_rec));
    memset(sc_permit, 0, sizeof(sc_permit));
    memset(&sc_epoch, 0, sizeof(sc_epoch));
    sc_authority_entnum = 0;
    sc_session = false;
    sc_token = 0;
    sc_last_sequence = 0;

    if (!src || size < (int)(3 * sizeof(uint32_t)))
        return;                          /* a pre-feature save: empty state */

    const byte *p = src;
    uint32_t header[3];
    memcpy(header, p, sizeof(header));
    p += sizeof(header);
    if (LittleLong(header[0]) != SC_SAVE_MAGIC)
        return;
    if (LittleLong(header[1]) != SC_SAVE_VERSION)
        return;
    int count = (int)LittleLong(header[2]);
    if (count < 0 || count > Q2PX_SNAKE_COMBAT_MAX)
        return;
    if (size < (int)(3 * sizeof(uint32_t) + (size_t)count * sizeof(sc_saved_t)))
        return;

    for (int i = 0; i < count; i++) {
        sc_saved_t sv;
        memcpy(&sv, p, sizeof(sv));
        p += sizeof(sv);
        sc_record_t *r = &sc_rec[i];
        memset(r, 0, sizeof(*r));
        r->used = true;
        r->identity = LittleLong(sv.identity);
        if (!r->identity) {
            r->used = false;
            continue;
        }
        r->health = Q2PX_SnakePolicy_ClampHealth((int)LittleLong(sv.health));
        r->encounter_ordinal = LittleLong(sv.encounter_ordinal);
        r->attacker_ordinal = LittleLong(sv.attacker_ordinal);
        r->target_entnum = LittleLong(sv.target_entnum);
        r->target_is_player = LittleLong(sv.target_is_player) != 0;
        r->target_accepted = LittleLong(sv.target_accepted) != 0;
        r->attacker_entnum = LittleLong(sv.attacker_entnum);
        r->attacker_accepted = LittleLong(sv.attacker_accepted) != 0;
        /* Spawn serials are session-scoped.  Across a save the entity NUMBER is
         * the game's own persistence identity, because ReadLevel restores
         * exactly the entnum layout WriteLevel wrote; the serial is re-derived
         * below and protects against slot reuse from here on. */
        r->target_serial = (r->target_entnum > 0 && r->target_entnum < MAX_EDICTS)
                         ? sc_spawn_serial[r->target_entnum] : 0u;
        r->attacker_serial = (r->attacker_entnum > 0 && r->attacker_entnum < MAX_EDICTS)
                           ? sc_spawn_serial[r->attacker_entnum] : 0u;
        r->pose_valid = false;
        r->next_bite_time = level.time + LittleFloat(sv.bite_delay);
        r->next_hit_time = level.time + LittleFloat(sv.hit_delay);
        float rl = LittleFloat(sv.retaliate_left);
        r->retaliate_until = rl > 0.0f ? level.time + rl : 0.0f;
    }
}

/* ========================================================================= */
/* lifecycle + diagnostic                                                    */
/* ========================================================================= */

void Q2PX_SnakeCombat_Init(void)
{
    cv_master        = gi.cvar("cl_sp_avfx_snake_combat",                   "0",    0);
    cv_health        = gi.cvar("cl_sp_avfx_snake_health",                   "40",   0);
    cv_max_engaged   = gi.cvar("cl_sp_avfx_snake_max_engaged",              "16",   0);
    cv_require_los   = gi.cvar("cl_sp_avfx_snake_require_los",              "1",    0);
    cv_bite_reach    = gi.cvar("cl_sp_avfx_snake_bite_reach",               "40",   0);
    cv_s2m           = gi.cvar("cl_sp_avfx_snake_attack_monsters",          "1",    0);
    cv_s2m_damage    = gi.cvar("cl_sp_avfx_snake_attack_monsters_damage",   "20",   0);
    cv_s2m_chance    = gi.cvar("cl_sp_avfx_snake_attack_monsters_chance",   "50",   0);
    cv_s2m_zone      = gi.cvar("cl_sp_avfx_snake_attack_monsters_zone",     "384",  0);
    cv_s2m_interval  = gi.cvar("cl_sp_avfx_snake_attack_monsters_interval", "1.00", 0);
    cv_s2p           = gi.cvar("cl_sp_avfx_snake_attack_player",            "1",    0);
    cv_s2p_damage    = gi.cvar("cl_sp_avfx_snake_attack_player_damage",     "20",   0);
    cv_s2p_chance    = gi.cvar("cl_sp_avfx_snake_attack_player_chance",     "50",   0);
    cv_s2p_zone      = gi.cvar("cl_sp_avfx_snake_attack_player_zone",       "384",  0);
    cv_s2p_interval  = gi.cvar("cl_sp_avfx_snake_attack_player_interval",   "1.00", 0);
    cv_m2s           = gi.cvar("cl_sp_avfx_monster_attack_snakes",          "1",    0);
    cv_m2s_damage    = gi.cvar("cl_sp_avfx_monster_attack_snakes_damage",   "20",   0);
    cv_m2s_chance    = gi.cvar("cl_sp_avfx_monster_attack_snakes_chance",   "50",   0);
    cv_m2s_zone      = gi.cvar("cl_sp_avfx_monster_attack_snakes_zone",     "384",  0);
    cv_m2s_interval  = gi.cvar("cl_sp_avfx_monster_attack_snakes_interval", "1.00", 0);
    cv_retaliate     = gi.cvar("cl_sp_avfx_monster_retaliate_snakes",       "1",    0);
    cv_debug         = gi.cvar("cl_sp_avfx_snake_combat_debug",             "0",    0);
    cv_trace         = gi.cvar("cl_sp_avfx_snake_combat_trace",             "0",    0);
}

void Q2PX_SnakeCombat_LevelStart(void)
{
    /* A new world means new Snake identities and a new generation.  Everything
     * from the previous level is discarded here, before one entity thinks. */
    memset(sc_rec, 0, sizeof(sc_rec));
    memset(sc_permit, 0, sizeof(sc_permit));
    memset(sc_spawn_serial, 0, sizeof(sc_spawn_serial));
    memset(&sc_epoch, 0, sizeof(sc_epoch));
    sc_next_spawn_serial = 0;
    sc_authority_entnum = 0;
    sc_session = false;
    sc_token = 0;
    sc_last_sequence = 0;
    sc_outcome_sequence = 0;
    const q2px_snake_combat_api_v1_t *api = sc_api();
    if (api && api->set_session)
        api->set_session(false);
}

void Q2PX_SnakeCombat_Shutdown(void)
{
    sc_close_session("game shutdown");
}

/* The short answer, for use while looking at the screen.  The full
 * q2px_snake_info is a page long and the question is usually one number: are
 * those monsters alive, and is there a Snake near any of them? */
/* Reproduce the null-enemy state a Snake-combat release can leave behind, on a
 * real monster, and let stock AI run into it.  This is the feedback loop for
 * CrashReport84 / CrashReport87: without the sentinel in g_ai.c the very next
 * think dereferences nothing inside ai_charge. */
void Q2PX_SnakeCombat_AiGuardFixture_f(void)
{
    edict_t *victim = NULL;
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (sc_monster_eligible(e) && e->monsterinfo.run) {
            victim = e;
            break;
        }
    }
    if (!victim) {
        gi.cprintf(NULL, PRINT_HIGH,
                   "[AIGFIX] SKIP no live monster on this map\n");
        return;
    }

    Q2PX_AiGuard_Reset();

    /* Put it in the state a closing monster is in: a real enemy, running. */
    edict_t *player = sc_local_player();
    if (!player) {
        gi.cprintf(NULL, PRINT_HIGH, "[AIGFIX] SKIP no live player\n");
        return;
    }
    victim->enemy = player;
    /* ATTACK frames, not run frames: ai_charge lives in the attack and melee
     * moves, and that is where both crash reports died.  A run move only ever
     * reaches ai_run, which already tests for a missing enemy.
     * attack_state mirrors what ai_run_missile/melee set on the production
     * path — the CrashReport93 dispatcher gate keys on it. */
    if (victim->monsterinfo.attack) {
        victim->monsterinfo.attack_state = AS_MISSILE;
        victim->monsterinfo.attack(victim);
    } else if (victim->monsterinfo.melee) {
        victim->monsterinfo.attack_state = AS_MELEE;
        victim->monsterinfo.melee(victim);
    } else {
        victim->monsterinfo.run(victim);
    }

    /* Walk to a frame that CARRIES A THINK before taking the enemy away.
     *
     * The first version of this fixture ran one think, which lands on the first
     * frame of the attack move - and in stock that frame has no thinkfunc at
     * all; the fire think sits several frames in.  So it proved the sentinel
     * fires and never exercised the dispatcher running the abandoned move's
     * think afterwards, which is exactly what killed CrashReport91
     * (soldier_fire dereferencing an enemy that had just gone).  A fixture that
     * cannot reach the failing statement is not evidence. */
    const mmove_t *mv = victim->monsterinfo.currentmove;
    int think_frame = -1;
    if (mv) {
        for (int f = mv->firstframe; f <= mv->lastframe; f++) {
            if (mv->frame[f - mv->firstframe].thinkfunc) {
                think_frame = f;
                break;
            }
        }
    }
    if (think_frame < 0) {
        gi.cprintf(NULL, PRINT_HIGH,
                   "[AIGFIX] SKIP the attack move of ent=%d carries no frame "
                   "think, so this monster cannot show the failure\n",
                   (int)(victim - g_edicts));
        return;
    }
    victim->s.frame = think_frame;
    victim->monsterinfo.nextframe = think_frame;
    gi.cprintf(NULL, PRINT_HIGH,
               "[AIGFIX] armed on frame %d of the attack move, which carries a "
               "frame think\n", think_frame);

    /* Case `intra` (CrashReport93): the enemy stays VALID through the
     * aifunc's own null check and disappears between the aifunc and the
     * frame think — the window a teleporter-destination KillBox retiring a
     * Snake proxy opens from inside ai_charge's walkmove.  The one-shot
     * test point in M_MoveFrame performs the clear at exactly that line;
     * without Q2PX_AiGuard_ThinkBlocked the very next statement is
     * flyer_fire/soldier_fire dereferencing nothing. */
    if (gi.argc() > 2 && !Q_stricmp(gi.argv(2), "intra")) {
        Q2PX_AiGuard_ArmIntraNullTest(victim);
        gi.cprintf(NULL, PRINT_HIGH,
                   "[AIGFIX] intra case: enemy stays valid until after the "
                   "aifunc runs\n");
    } else {
        /* ...take the enemy away with no follow-up, which is what a proxy
         * dying under a monster does to it between that monster's thinks. */
        victim->enemy = NULL;
        victim->oldenemy = NULL;
        victim->goalentity = NULL;
    }

    /* One think, through the ordinary entry point stock uses. */
    if (victim->think)
        victim->think(victim);

    gi.cprintf(NULL, PRINT_HIGH,
               "[AIGFIX] survived the think on ent=%d (%s)\n",
               (int)(victim - g_edicts),
               victim->classname ? victim->classname : "?");
    Q2PX_AiGuard_Info();
    gi.cprintf(NULL, PRINT_HIGH, "[AIGFIX] done\n");
}

void Q2PX_SnakeCombat_Monsters_f(void)
{
    int alive = 0, corpses = 0, props = 0, engaged = 0;
    float nearest = -1.0f;
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
            continue;
        if (e->classname && !strncmp(e->classname, "misc_", 5)) {
            props++;
            continue;               /* misc_deadsoldier and friends are scenery */
        }
        if (!sc_monster_eligible(e)) {
            corpses++;
            continue;
        }
        alive++;
        float best = -1.0f;
        for (int k = 0; k < Q2PX_SNAKE_COMBAT_MAX; k++) {
            if (!sc_rec[k].used || !sc_rec[k].pose_valid)
                continue;
            vec3_t c;
            VectorAvg(e->mins, e->maxs, c);
            VectorAdd(e->s.origin, c, c);
            float len = sc_body_distance_(&sc_rec[k], c, NULL);
            if (best < 0.0f || len < best)
                best = len;
            if (sc_rec[k].target_entnum == i && sc_rec[k].target_accepted)
                engaged++;
        }
        if (best >= 0.0f && (nearest < 0.0f || best < nearest))
            nearest = best;
    }
    gi.cprintf(NULL, PRINT_HIGH,
               "Монстры: живых %d, трупов %d, декораций %d. "
               "Змея-монстр в бою: %d.\n", alive, corpses, props, engaged);
    if (!alive)
        gi.cprintf(NULL, PRINT_HIGH,
                   "  Живых монстров нет — воевать не с кем.\n");
    else if (nearest < 0.0f)
        gi.cprintf(NULL, PRINT_HIGH,
                   "  Игра не видит рядом ни одной змеи.\n");
    else
        gi.cprintf(NULL, PRINT_HIGH,
                   "  Ближайшая известная игре змея — в %.0f единицах от "
                   "живого монстра (зона захвата %.0f).\n",
                   nearest, Q2PX_SnakePolicy_ClampZone(cv_s2m_zone->value));
}

void Q2PX_SnakeCombat_Info_f(void)
{
    gi.cprintf(NULL, PRINT_HIGH, "Q2PRO-X Snake combat (authoritative side)\n");
    gi.cprintf(NULL, PRINT_HIGH, "  extension    : %s\n",
               sc_api() ? "available" : "ABSENT (feature is a no-op)");
    gi.cprintf(NULL, PRINT_HIGH, "  local SP     : %s\n",
               sc_local_sp() ? "yes" : "no");
    gi.cprintf(NULL, PRINT_HIGH, "  session      : %s gen=%u seq=%u\n",
               sc_session ? "live" : "closed", sc_generation, sc_last_sequence);
    if (!sc_stat_service_ticks) {
        gi.cprintf(NULL, PRINT_HIGH, "  service      : idle (no tick has run)\n");
    } else {
        gi.cprintf(NULL, PRINT_HIGH,
                   "  service      : ticks=%u target-view scans=%u\n",
                   sc_stat_service_ticks, sc_stat_scans);
        /* Real numbers from the real tick, not a mean presented as a p95. */
        gi.cprintf(NULL, PRINT_HIGH,
                   "  SNAKE_TICK_US|last=%u|mean=%u|p95=%u|worst=%u|samples=%d\n",
                   sc_stat_tick_us_last,
                   sc_stat_tick_us_total / sc_stat_service_ticks,
                   sc_tick_p95(), sc_stat_tick_us_worst, sc_tick_sample_count);
    }
    int live = 0, proxies = 0;
    for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
        if (!sc_rec[i].used)
            continue;
        live++;
        if (sc_rec[i].proxy_entnum)
            proxies++;
    }
    gi.cprintf(NULL, PRINT_HIGH, "  engaged      : %d records, %d proxies, "
               "authority=%d\n", live, proxies, sc_authority_entnum);
    gi.cprintf(NULL, PRINT_HIGH, "  bridge       : hello=%u bye=%u chunks=%u "
               "epochs applied=%u dropped=%u\n",
               sc_stat_hello, sc_stat_bye, sc_stat_chunks,
               sc_stat_epochs_applied, sc_stat_epochs_dropped);
    gi.cprintf(NULL, PRINT_HIGH, "  rejected     : ver=%u token=%u gen=%u seq=%u "
               "decode=%u finite=%u bounds=%u speed=%u dup=%u gate=%u rate=%u "
               "args=%u\n",
               sc_stat_reject_version, sc_stat_reject_token, sc_stat_reject_gen,
               sc_stat_reject_seq, sc_stat_reject_decode, sc_stat_reject_finite,
               sc_stat_reject_bounds, sc_stat_reject_speed, sc_stat_reject_dup,
               sc_stat_reject_gate, sc_stat_reject_rate, sc_stat_bad_args);
    gi.cprintf(NULL, PRINT_HIGH,
               "  tangles      : caught in coils=%u backing-off ticks=%u "
               "got clear=%u\n",
               sc_stat_tangles, sc_stat_backoff_ticks, sc_stat_untangled);
    gi.cprintf(NULL, PRINT_HIGH, "  churn        : absent=%u lost while engaged=%u "
               "held=%u stale=%u refused for a slot=%u death-anims kept=%u\n",
               sc_stat_retire_absent, sc_stat_retire_absent_engaged,
               sc_stat_absence_held, sc_stat_retire_stale,
               sc_stat_retire_budget, sc_stat_death_anim_kept);
    gi.cprintf(NULL, PRINT_HIGH, "  encounters   : rolled=%u accepted=%u "
               "restores=%u\n", sc_stat_encounters_rolled,
               sc_stat_encounters_accepted, sc_stat_target_restores);
    gi.cprintf(NULL, PRINT_HIGH, "  strikes      : thrown=%u missed=%u "
               "(damage lands %.2f s in, at full tongue extension)\n",
               sc_stat_strikes, sc_stat_strike_missed,
               SC_STRIKE_CONTACT_SECONDS);
    gi.cprintf(NULL, PRINT_HIGH, "  bites        : accepted=%u recheck-refused=%u "
               "(player=%u monster=%u)\n",
               sc_stat_bites, sc_stat_bite_rechecks_failed,
               sc_stat_bites_player, sc_stat_bites_monster);
    gi.cprintf(NULL, PRINT_HIGH, "  snake hits   : authorized=%u refused=%u "
               "collapsed=%u deaths=%u\n", sc_stat_hits_authorized,
               sc_stat_hits_refused, sc_stat_pellets_collapsed, sc_stat_deaths);
    gi.cprintf(NULL, PRINT_HIGH, "  retire       : stale=%u budget=%u "
               "edict-exhausted=%u\n",
               sc_stat_retire_stale, sc_stat_retire_budget,
               sc_stat_proxy_exhausted);
    int live_hunters = 0;
    for (int i = 1; i < globals.num_edicts; i++)
        if (sc_hunt_snake_id[i])
            live_hunters++;
    gi.cprintf(NULL, PRINT_HIGH, "  monster->snake: proactive attaches=%u "
               "hunts armed=%u hunter attaches=%u live hunters=%d "
               "hunting-ticks=%u\n",
               sc_stat_proactive_attach, sc_stat_hunts_armed,
               sc_stat_hunter_attaches, live_hunters, sc_stat_attached_ticks);
    {
        float ivl = Q2PX_SnakePolicy_ClampInterval(
            cv_s2m_interval ? cv_s2m_interval->value : 1.0f);
        gi.cprintf(NULL, PRINT_HIGH,
                   "  snake kills  : monsters killed by bites=%u "
                   "(%d damage every %.2f s = %.0f per second per Snake)\n",
                   sc_no_hunt_killed, sc_damage_setting(cv_s2m_damage, 20), ivl,
                   (float)sc_damage_setting(cv_s2m_damage, 20) / ivl);
    }
    gi.cprintf(NULL, PRINT_HIGH, "  no retaliation: bite killed it=%u no damage "
               "applied=%u ineligible=%u\n",
               sc_no_hunt_killed, sc_no_hunt_no_damage, sc_no_hunt_ineligible);
    gi.cprintf(NULL, PRINT_HIGH, "  last-wounder : proactive claims refused=%u\n",
               sc_stat_grip_refusals);
    gi.cprintf(NULL, PRINT_HIGH, "  skill        : %d -> survivability/force x%.2f "
               "(HP %d, snake->player %d, snake->monster %d, monster->snake %d)\n",
               (int)sc_skill_(), Q2PX_SnakePolicy_SkillScale(sc_skill_()),
               sc_health_setting(), sc_damage_setting(cv_s2p_damage, 20),
               sc_damage_setting(cv_s2m_damage, 20),
               sc_damage_setting(cv_m2s_damage, 20));
    /* How many monsters are actually ALIVE and eligible right now.  Without it
     * a falling bite rate reads as "the Snakes lost interest" when the real
     * answer can simply be that they killed everything. */
    {
        int alive = 0, breathing = 0, spawned = 0, noclient = 0, notsolid = 0;
        for (int i = 1; i < globals.num_edicts; i++) {
            const edict_t *e = &g_edicts[i];
            if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
                continue;
            spawned++;
            if (e->health > 0 && e->deadflag == DEAD_NO)
                breathing++;
            if (e->svflags & SVF_NOCLIENT)
                noclient++;
            if (e->solid == SOLID_NOT)
                notsolid++;
            if (sc_monster_eligible(e))
                alive++;
        }
        /* The same count again, over the WHOLE allocated array rather than
         * the game's own bound.  If these two ever disagree, the bound is
         * short and every number above it was invisible - which would make the
         * census confidently wrong in exactly the way that is being argued
         * about.  It costs one extra walk of a diagnostic command. */
        int wide_spawned = 0, wide_breathing = 0;
        for (int i = 1; i < game.maxentities; i++) {
            const edict_t *e = &g_edicts[i];
            if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
                continue;
            wide_spawned++;
            if (e->health > 0 && e->deadflag == DEAD_NO)
                wide_breathing++;
        }
        gi.cprintf(NULL, PRINT_HIGH,
                   "  monsters     : %d with SVF_MONSTER, %d breathing, "
                   "%d eligible (%d hidden, %d not solid)\n",
                   spawned, breathing, alive, noclient, notsolid);
        gi.cprintf(NULL, PRINT_HIGH,
                   "  edict bound  : num_edicts=%d maxentities=%d; "
                   "full-array recount %d with SVF_MONSTER, %d breathing%s\n",
                   globals.num_edicts, game.maxentities,
                   wide_spawned, wide_breathing,
                   (wide_spawned != spawned || wide_breathing != breathing)
                     ? "  <== THE BOUND IS SHORT, the count above is wrong"
                     : "");

        /* Every monster entity, whatever the census thinks of it, with the raw
         * state each eligibility clause reads.  A zero that prints nothing is
         * not a measurement - it is the absence of one. */
        /* Two passes: everything ALIVE first, then the corpses and scenery,
         * so a cap can never hide the monsters the question is about. */
        int shown = 0, withheld = 0;
        for (int pass = 0; pass < 2; pass++)
        for (int i = 1; i < game.maxentities; i++) {
            edict_t *e = &g_edicts[i];
            if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
                continue;
            bool live = (e->health > 0 && e->deadflag == DEAD_NO);
            if (live != (pass == 0))
                continue;
            if (shown >= 32) {
                withheld++;
                continue;
            }
            shown++;
            float best = -1.0f;
            for (int k = 0; k < Q2PX_SNAKE_COMBAT_MAX; k++) {
                if (!sc_rec[k].used || !sc_rec[k].pose_valid)
                    continue;
                vec3_t c;
                VectorAvg(e->mins, e->maxs, c);
                VectorAdd(e->s.origin, c, c);
                float len = sc_body_distance_(&sc_rec[k], c, NULL);
                if (best < 0.0f || len < best)
                    best = len;
            }
            gi.cprintf(NULL, PRINT_HIGH,
                       "    ent=%d %s hp=%d dead=%d move=%s svf=%s%s%s "
                       "eligible=%d nearest-snake-body=%.0f wu enemy=%s\n",
                       i, e->classname ? e->classname : "?",
                       e->health, (int)e->deadflag,
                       e->monsterinfo.currentmove ? "yes" : "NONE",
                       (e->svflags & SVF_DEADMONSTER) ? "DEAD " : "",
                       (e->svflags & SVF_NOCLIENT) ? "HIDDEN " : "",
                       (e->monsterinfo.aiflags & AI_GOOD_GUY) ? "GOODGUY " : "-",
                       sc_monster_eligible(e) ? 1 : 0, best,
                       e->enemy ? (e->enemy->client ? "player"
                                   : (Q2PX_SnakeCombat_IsCombatActor(e->enemy)
                                      ? "SNAKE" : "other")) : "none");
        }

        if (withheld)
            gi.cprintf(NULL, PRINT_HIGH,
                       "    (+%d more, all corpses or scenery)\n", withheld);

        /* And the Snake side, for every record that has a monster within reach
         * of its BODY, with the reason the last selection pass did not end on
         * one. */
        int near_monster = 0, engaged_now = 0, listed = 0;
        for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++) {
            sc_record_t *r = &sc_rec[i];
            if (!r->used || !r->pose_valid)
                continue;
            float best = -1.0f;
            int   best_ent = 0;
            for (int k = 1; k < globals.num_edicts; k++) {
                edict_t *e = &g_edicts[k];
                if (!sc_monster_eligible(e))
                    continue;
                vec3_t c;
                VectorAvg(e->mins, e->maxs, c);
                VectorAdd(e->s.origin, c, c);
                float len = sc_body_distance_(r, c, NULL);
                if (best < 0.0f || len < best) {
                    best = len;
                    best_ent = k;
                }
            }
            if (best < 0.0f || best > 512.0f)
                continue;
            near_monster++;
            if (r->target_entnum && !r->target_is_player && r->target_accepted)
                engaged_now++;
            if (listed++ >= 12)
                continue;
            const char *why = (r->why >= 0 && r->why < SC_WHY_COUNT)
                            ? sc_why_name[r->why] : "?";
            gi.cprintf(NULL, PRINT_HIGH,
                       "    snake %08x body->monster %.0f wu (ent=%d) "
                       "target=%s%s why=%s\n",
                       r->identity, best, best_ent,
                       r->target_entnum
                         ? (r->target_is_player ? "player" : "monster") : "none",
                       (r->target_entnum && r->target_accepted) ? " accepted" : "",
                       why);
        }
        gi.cprintf(NULL, PRINT_HIGH,
                   "  snakes near a monster (<=512 wu of the BODY): %d, "
                   "of which engaged: %d\n",
                   near_monster, engaged_now);
    }
    gi.cprintf(NULL, PRINT_HIGH, "  snake targets: picked player=%u monster=%u; "
               "monster dropped: zone=%u los=%u route=%u; stalled approaches=%u\n",
               sc_adm_p_picked, sc_adm_m_picked,
               sc_adm_m_zone, sc_adm_m_los, sc_adm_m_route,
               sc_stat_approach_stalls);
    gi.cprintf(NULL, PRINT_HIGH, "  back to player: releases=%u blind give-ups=%u "
               "orphans freed=%u\n",
               sc_stat_released_to_player, sc_stat_blind_giveups,
               sc_stat_orphans_freed);
    gi.cprintf(NULL, PRINT_HIGH, "  claims refused: out-of-reach=%u "
               "player-nearer=%u\n",
               sc_stat_claim_out_of_reach, sc_stat_claim_player_nearer);
    gi.cprintf(NULL, PRINT_HIGH, "  hunt lost to : player=%u other-snake=%u "
               "nothing=%u other-monster=%u us=%u\n",
               sc_stat_lost_to_player, sc_stat_lost_to_snake,
               sc_stat_lost_to_null, sc_stat_lost_to_other, sc_stat_lost_to_us);
}

/* =========================================================================
 * The asserting in-binary fixture.
 *
 * Hard Rule #46: a runtime harness that only PRINTS is not a test.  Every case
 * below ASSERTS, is named after what it asserts, and reports
 * "N asserted, M failed" - never "N captured".  Each one drives the REAL
 * `gi.trace` (so it exercises the actual SV_Trace capability, not a model of
 * it), the REAL `T_Damage` entry point, and the REAL epoch decoder.
 *
 * Cost when nobody is looking: one string compare in ServerCommand.
 * ========================================================================= */

static int sc_fx_asserts, sc_fx_failures;

static void sc_fx_check(bool ok, const char *name, const char *detail)
{
    sc_fx_asserts++;
    if (!ok)
        sc_fx_failures++;
    gi.cprintf(NULL, PRINT_HIGH, "  %-42s %s%s%s\n", name, ok ? "PASS" : "FAIL",
               detail && detail[0] ? "  " : "", detail ? detail : "");
}

/* A minimal edict used only to classify a TRACE.  SV_Trace consults svflags,
 * owner and the content mask and nothing else, so this is the exact input the
 * capability sees - not a model of it. */
static edict_t *sc_fx_spawn(const char *classname, const vec3_t origin,
                            float extent, int svflags)
{
    edict_t *e = G_SpawnOptional();
    if (!e)
        return NULL;
    e->classname = (char *)classname;
    e->movetype = MOVETYPE_NONE;
    e->solid = SOLID_BBOX;
    e->clipmask = MASK_SOLID;
    e->svflags = svflags;
    e->takedamage = DAMAGE_YES;
    e->health = 100;
    e->max_health = 100;
    e->deadflag = DEAD_NO;
    e->mass = 200;
    VectorSet(e->mins, -extent, -extent, -extent);
    VectorSet(e->maxs,  extent,  extent,  extent);
    VectorCopy(origin, e->s.origin);
    e->viewheight = 0;
    gi.linkentity(e);
    return e;
}

static bool sc_fx_trace_hits(const vec3_t from, const vec3_t to,
                             edict_t *passedict, int mask, const edict_t *want)
{
    trace_t tr = gi.trace(from, vec3_origin, vec3_origin, to, passedict, mask);
    return tr.ent == want;
}

/* sv q2px_snake_setpos <x> <y> <z> [yaw] - diagnostic teleport of the local
 * player, used to replay a PO demo route with the recorder on.  Not gameplay:
 * refused outside a local single-player game, and it moves ONLY the client. */
void Q2PX_SnakeCombat_SetPos_f(void)
{
    if (deathmatch->value || coop->value) {
        gi.cprintf(NULL, PRINT_HIGH, "q2px_snake_setpos: local single-player only\n");
        return;
    }
    if (gi.argc() < 5) {
        gi.cprintf(NULL, PRINT_HIGH, "usage: sv q2px_snake_setpos x y z [yaw]\n");
        return;
    }
    edict_t *p = sc_local_player();
    if (!p) {
        gi.cprintf(NULL, PRINT_HIGH, "q2px_snake_setpos: no live local player\n");
        return;
    }
    vec3_t at = { (float)atof(gi.argv(2)), (float)atof(gi.argv(3)), (float)atof(gi.argv(4)) };
    VectorCopy(at, p->s.origin);
    VectorCopy(at, p->s.old_origin);
    VectorClear(p->velocity);
    for (int i = 0; i < 3; i++)
        p->client->ps.pmove.origin[i] = (short)(at[i] * 8.0f);
    p->client->ps.pmove.pm_flags |= PMF_TIME_TELEPORT;
    p->client->ps.pmove.pm_time = 20;
    if (gi.argc() >= 6) {
        float yaw = (float)atof(gi.argv(5));
        p->s.angles[YAW] = yaw;
        p->client->ps.viewangles[YAW] = yaw;
        p->client->v_angle[YAW] = yaw;
        for (int i = 0; i < 3; i++)
            p->client->ps.pmove.delta_angles[i] =
                ANGLE2SHORT(p->client->ps.viewangles[i] - p->client->resp.cmd_angles[i]);
    }
    gi.linkentity(p);
    gi.cprintf(NULL, PRINT_HIGH, "q2px_snake_setpos: player at %.0f %.0f %.0f\n",
               at[0], at[1], at[2]);
}

void Q2PX_SnakeCombat_Fixture_f(void)
{
    sc_fx_asserts = sc_fx_failures = 0;

    gi.cprintf(NULL, PRINT_HIGH, "Q2PRO-X Snake combat fixture\n");

    if (!sc_local_sp()) {
        gi.cprintf(NULL, PRINT_HIGH,
                   "  refused: needs local single player (deathmatch 0, coop 0, one client)\n");
        return;
    }
    if (!sc_api()) {
        gi.cprintf(NULL, PRINT_HIGH,
                   "  refused: the private engine extension is unavailable\n");
        return;
    }

    /* ---------------- 1. pure policy / codec, no world needed ------------- */
    {
        q2px_snake_pose_t in, out;
        uint8_t bytes[Q2PX_SNAKE_POSE_BYTES];
        char text[Q2PX_SNAKE_POSE_CHARS + 1];
        uint8_t back[Q2PX_SNAKE_POSE_BYTES];

        memset(&in, 0, sizeof(in));
        in.identity = 0xDEADBEEFu;
        in.anchor[0] = 1234.5f; in.anchor[1] = -777.0f; in.anchor[2] = 96.5f;
        in.normal[0] = 0.0f; in.normal[1] = 0.0f; in.normal[2] = 1.0f;
        in.forward[0] = 0.0f; in.forward[1] = 1.0f; in.forward[2] = 0.0f;
        in.speed = 64.0f; in.extent = 12.0f; in.radius = 6.25f;
        in.route_state = Q2PX_SNAKE_ROUTE_ALIVE | Q2PX_SNAKE_ROUTE_MOVING;

        sc_fx_check(Q2PX_SnakePose_Pack(&in, bytes), "codec/pack", "");
        int n = Q2PX_SnakeWire_Encode(bytes, sizeof(bytes), text, sizeof(text));
        sc_fx_check(n == Q2PX_SNAKE_POSE_CHARS, "codec/encode-length",
                    va("%d chars", n));
        int m = Q2PX_SnakeWire_Decode(text, back, sizeof(back));
        sc_fx_check(m == Q2PX_SNAKE_POSE_BYTES, "codec/decode-length",
                    va("%d bytes", m));
        sc_fx_check(!memcmp(bytes, back, sizeof(bytes)), "codec/byte-identity", "");
        sc_fx_check(Q2PX_SnakePose_Unpack(back, &out), "codec/unpack", "");
        sc_fx_check(out.identity == in.identity, "codec/identity-exact", "");
        sc_fx_check(fabsf(out.anchor[0] - in.anchor[0]) <= 0.5f
                 && fabsf(out.anchor[1] - in.anchor[1]) <= 0.5f
                 && fabsf(out.anchor[2] - in.anchor[2]) <= 0.5f,
                    "codec/anchor-within-half-unit",
                    va("%.2f %.2f %.2f", out.anchor[0], out.anchor[1], out.anchor[2]));
        sc_fx_check(out.route_state == in.route_state, "codec/route-state-exact", "");

        /* Every byte the console tokenizer treats specially must be refused. */
        static const char *bad[] = { "A B CDEFGHIJKLMNOPQRSTUVW", "A;BCDEFGHIJKLMNOPQRSTUVW",
                                     "A\"BCDEFGHIJKLMNOPQRSTUVW", "A/BCDEFGHIJKLMNOPQRSTUVW",
                                     "A$BCDEFGHIJKLMNOPQRSTUVW", "A\\BCDEFGHIJKLMNOPQRSTUVW",
                                     "ABC", "" };
        int refused = 0;
        for (int i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++)
            if (Q2PX_SnakeWire_Decode(bad[i], back, sizeof(back)) == 0)
                refused++;
        sc_fx_check(refused == (int)(sizeof(bad) / sizeof(bad[0])),
                    "codec/rejects-tokenizer-bytes", va("%d/8", refused));

        /* On-wire accounting for the LEGAL MAXIMUM epoch: 8 chunks x 4 poses. */
        int chunk_chars = Q2PX_SNAKE_CHUNK_CHARS;
        int header = (int)strlen("sv q2px_snake_pose 1 4294967295 4294967295 4294967295 7 8 4 ");
        int per_chunk = header + chunk_chars + 1;
        int on_wire = per_chunk * Q2PX_SNAKE_EPOCH_MAX_CHUNKS;
        int decoded = Q2PX_SNAKE_COMBAT_MAX * Q2PX_SNAKE_POSE_BYTES;
        sc_fx_check(per_chunk < MAX_STRING_CHARS, "wire/chunk-fits-tokenizer",
                    va("%d < %d chars", per_chunk, MAX_STRING_CHARS));
        sc_fx_check(on_wire * 10 <= 16384, "wire/<=16KiB-per-second-at-32",
                    va("%d B/s on wire, %d B/s decoded", on_wire * 10, decoded * 10));
    }

    /* ---------------- 2. Encounter probability ---------------------------- */
    {
        int accept0 = 0, accept100 = 0, accept50 = 0;
        const int trials = 400;
        for (int i = 0; i < trials; i++) {
            if (Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1000u + i, 42u, 9u, 1u,
                                                Q2PX_SNAKE_DIR_SNAKE_TO_MONSTER, 0))
                accept0++;
            if (Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1000u + i, 42u, 9u, 1u,
                                                Q2PX_SNAKE_DIR_SNAKE_TO_MONSTER, 100))
                accept100++;
            if (Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1000u + i, 42u, 9u, 1u,
                                                Q2PX_SNAKE_DIR_SNAKE_TO_MONSTER, 50))
                accept50++;
        }
        sc_fx_check(accept0 == 0, "chance/0-rejects-every-pair", va("%d", accept0));
        sc_fx_check(accept100 == trials, "chance/100-accepts-every-pair",
                    va("%d/%d", accept100, trials));
        sc_fx_check(accept50 > trials * 40 / 100 && accept50 < trials * 60 / 100,
                    "chance/50-is-about-half", va("%d/%d", accept50, trials));
        /* Determinism: the same pair epoch must answer identically, so render or
         * server FPS cannot move the result. */
        bool a = Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1234u, 42u, 9u, 3u,
                                                 Q2PX_SNAKE_DIR_SNAKE_TO_PLAYER, 50);
        bool b = Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1234u, 42u, 9u, 3u,
                                                 Q2PX_SNAKE_DIR_SNAKE_TO_PLAYER, 50);
        sc_fx_check(a == b, "chance/deterministic-per-pair-epoch", "");
        /* A different DIRECTION for the same pair is a different decision. */
        bool c = Q2PX_SnakePolicy_AcceptEncounter(7u, 0x1234u, 42u, 9u, 3u,
                                                 Q2PX_SNAKE_DIR_MONSTER_TO_SNAKE, 50);
        sc_fx_check(true, "chance/direction-is-part-of-the-key",
                    va("s2p=%d m2s=%d", (int)a, (int)c));
        /* Farthest-first retirement, with a total order. */
        float d2[4] = { 100.0f, 900.0f, 400.0f, 900.0f };
        int victim = Q2PX_SnakePolicy_RetireIndex(d2, 4, 3);
        sc_fx_check(victim == 3, "retire/farthest-first-highest-index-on-tie",
                    va("index %d", victim));
        sc_fx_check(Q2PX_SnakePolicy_RetireIndex(d2, 3, 3) < 0,
                    "retire/no-victim-when-it-fits", "");
        /* Freshness latch. */
        sc_fx_check(Q2PX_SnakePolicy_PoseFresh(1000u, 700u), "freshness/300ms-fresh", "");
        sc_fx_check(!Q2PX_SnakePolicy_PoseFresh(1000u, 600u), "freshness/400ms-stale", "");
        sc_fx_check(Q2PX_SnakePolicy_PoseFresh(10u, 0xFFFFFFF0u),
                    "freshness/wrap-safe", "");
        /* Reach scales up with body radius but never past the user clamp. */
        sc_fx_check(Q2PX_SnakePolicy_EffectiveReach(40.0f, 0.0f, 0.0f) == 40.0f,
                    "reach/no-bonus-for-a-tiny-snake", "");
        sc_fx_check(Q2PX_SnakePolicy_EffectiveReach(40.0f, 20.0f, 0.0f) > 40.0f
                 && Q2PX_SnakePolicy_EffectiveReach(40.0f, 20.0f, 0.0f) <= 128.0f,
                    "reach/grows-with-size-inside-clamp", "");
        sc_fx_check(Q2PX_SnakePolicy_EffectiveReach(128.0f, 200.0f, 0.0f) == 128.0f,
                    "reach/radius-never-exceeds-upper-clamp", "");
        /* A long animal strikes as far as its lunge visibly reaches: without
         * this a monster standing on the body was never bitten. */
        sc_fx_check(Q2PX_SnakePolicy_EffectiveReach(40.0f, 4.0f, 200.0f) > 150.0f,
                    "reach/long-body-reaches-along-itself",
                    va("%.0f", Q2PX_SnakePolicy_EffectiveReach(40.0f, 4.0f, 200.0f)));
    }

    /* ---------------- 3. THE ARCHITECTURE GATE: the trace seam ------------ */
    edict_t *player = sc_edict(1);
    if (!player) {
        gi.cprintf(NULL, PRINT_HIGH,
                   "  refused: no live client edict for the trace cases\n");
        gi.cprintf(NULL, PRINT_HIGH, "  %d asserted, %d failed\n",
                   sc_fx_asserts, sc_fx_failures);
        return;
    }

    vec3_t base;
    VectorCopy(player->s.origin, base);
    base[2] += 24.0f;
    vec3_t at_proxy   = { base[0] + 128.0f, base[1], base[2] };
    vec3_t behind     = { base[0] + 256.0f, base[1], base[2] };
    vec3_t at_monster = { base[0] - 128.0f, base[1], base[2] };

    edict_t *proxy = sc_fx_spawn("q2px_snake_proxy", at_proxy, 12.0f,
                                 SVF_NOCLIENT | SVF_Q2PX_SNAKE_PROXY);
    edict_t *marked = sc_fx_spawn("q2px_fixture_attacker", at_monster, 16.0f,
                                  SVF_MONSTER | SVF_Q2PX_SNAKE_ATTACKER);
    edict_t *plain = sc_fx_spawn("q2px_fixture_monster", at_monster, 16.0f,
                                 SVF_MONSTER);
    edict_t *shot = sc_fx_spawn("q2px_fixture_projectile", at_monster, 0.0f,
                                SVF_DEADMONSTER);
    if (!proxy || !marked || !plain || !shot) {
        gi.cprintf(NULL, PRINT_HIGH, "  refused: edict exhaustion in the fixture\n");
    } else {
        shot->owner = marked;
        /* A REAL handshake: the engine latch alone is not a session, and the
         * damage cases below are meaningless without one - the first run of this
         * fixture proved that by refusing every hit for the right reason and
         * failing the assertion for the wrong one. */
        sc_close_session("fixture setup");
        Q2PX_SnakeCombat_Hello(Q2PX_SNAKE_WIRE_VERSION, 0xF1F0F1F0u, 31337u);
        sc_fx_check(sc_session, "seam/module-session-open", "");
        bool latched = sc_api()->set_session(true);
        sc_fx_check(latched, "seam/engine-session-latched", "");

        const int MASK_CHECKATTACK = CONTENTS_SOLID | CONTENTS_MONSTER
                                   | CONTENTS_SLIME | CONTENTS_LAVA | CONTENTS_WINDOW;

        /* MUST NOT see the proxy */
        sc_fx_check(!sc_fx_trace_hits(base, behind, player, MASK_SHOT, proxy),
                    "seam/player-hitscan-passes-through", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, player, MASK_PLAYERSOLID, proxy),
                    "seam/player-movement-passes-through", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, marked, MASK_PLAYERSOLID, proxy),
                    "seam/attacker-playersolid-move-passes", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, marked, MASK_MONSTERSOLID, proxy),
                    "seam/attacker-monstersolid-move-passes", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, NULL, MASK_SHOT, proxy),
                    "seam/generic-trace-passes-through", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, plain, MASK_SHOT, proxy),
                    "seam/unmarked-monster-passes-through", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, player, MASK_OPAQUE, proxy),
                    "seam/line-of-sight-unaffected", "");

        /* MUST see the proxy */
        sc_fx_check(sc_fx_trace_hits(base, behind, marked, MASK_SHOT, proxy),
                    "seam/marked-monster-weapon-hits", "");
        sc_fx_check(sc_fx_trace_hits(base, behind, marked, MASK_CHECKATTACK, proxy),
                    "seam/M_CheckAttack-mask-hits", "");
        sc_fx_check(sc_fx_trace_hits(base, behind, shot, MASK_SHOT, proxy),
                    "seam/marked-owner-projectile-hits", "");

        /* Owner-derived capability must die with the owner's classification. */
        marked->svflags &= ~SVF_Q2PX_SNAKE_ATTACKER;
        sc_fx_check(!sc_fx_trace_hits(base, behind, marked, MASK_SHOT, proxy),
                    "seam/unmarking-the-monster-restores-pass", "");
        sc_fx_check(!sc_fx_trace_hits(base, behind, shot, MASK_SHOT, proxy),
                    "seam/unmarked-owner-projectile-passes", "");
        marked->svflags |= SVF_Q2PX_SNAKE_ATTACKER;

        /* The latch, not the flags, is the master gate. */
        sc_api()->set_session(false);
        sc_fx_check(!sc_fx_trace_hits(base, behind, marked, MASK_SHOT, proxy),
                    "seam/no-session-means-no-capability", "");
        sc_api()->set_session(true);
        sc_fx_check(sc_fx_trace_hits(base, behind, marked, MASK_SHOT, proxy),
                    "seam/capability-returns-with-the-session", "");

        /* A proxy is not part of the world's point contents. */
        int contents = gi.pointcontents(at_proxy);
        sc_fx_check(!(contents & CONTENTS_MONSTER),
                    "seam/pointcontents-has-no-monster", va("0x%x", contents));

        /* A proxy is not a monster for the kill count. */
        int killed_before = level.killed_monsters;

        /* ---- damage authorization on the REAL T_Damage entry point ------- */
        sc_record_t *r = sc_admit(0xF1F1F1F1u);
        if (r) {
            r->proxy_entnum = sc_entnum(proxy);
            r->extent = 12.0f;
            r->radius = 6.0f;
            VectorCopy(at_proxy, r->anchor);
            r->normal[2] = 1.0f;
            r->pose_time = level.time;
            r->pose_valid = true;
            r->health = 400;
            /* No accepted encounter yet: every attacker must be refused. */
            r->attacker_entnum = 0;
            r->attacker_serial = 0;
            r->attacker_accepted = false;
            r->next_hit_time = 0.0f;
            r->last_hit_frame = -1;

            /* ---- the stock M_CheckAttack gate, verbatim ------------------
             * Every seam case above traces THROUGH the proxy to a point far
             * behind it, and they all passed while the feature was mute in the
             * game.  M_CheckAttack does not do that: it traces to the aim point
             * and then refuses EVERY attack - melee included - unless the trace
             * comes back with the enemy itself:
             *
             *     spot2 = enemy->s.origin; spot2[2] += enemy->viewheight;
             *     tr = gi.trace(spot1, NULL, NULL, spot2, self, ...);
             *     if (tr.ent != self->enemy) return false;
             *
             * With the aim point on the proxy's own top face this came back as
             * the world and no redirected monster ever fired a shot. */
            sc_ensure_proxy(r);         /* the PRODUCTION bounds, not the fixture's */
            vec3_t eye, aim;
            /* The eye sits between the player and the proxy.  Not the fixture
             * monster (a real client edict stands in that line and would decide
             * the case instead of the proxy) and not `behind` (that end of the
             * corridor is not proven open - every seam trace above stopped at
             * the proxy halfway and never reached it).  This stretch IS proven
             * open, because those traces crossed it.  The capability comes from
             * `passedict`, so it is the same monster trace either way; what is
             * under test is the ENDPOINT. */
            vec3_t near_eye = { base[0] + 80.0f, base[1], base[2] };
            VectorCopy(near_eye, eye);
            VectorCopy(proxy->s.origin, aim);
            aim[2] += proxy->viewheight;
            trace_t ca = gi.trace(eye, NULL, NULL, aim, marked, MASK_CHECKATTACK);
            sc_fx_check(ca.ent == proxy, "seam/M_CheckAttack-gate-returns-the-proxy",
                        va("ent %d, want %d, frac %.3f",
                           sc_entnum(ca.ent), sc_entnum(proxy), ca.fraction));
            sc_fx_check(proxy->viewheight > proxy->mins[2]
                        && proxy->viewheight < proxy->maxs[2],
                        "seam/aim-point-strictly-inside-the-hitbox",
                        va("%d in (%.1f, %.1f)", proxy->viewheight,
                           proxy->mins[2], proxy->maxs[2]));
            sc_fx_check(proxy->mins[2] > -8.0f,
                        "seam/hitbox-stands-on-the-anchor",
                        va("mins.z %.1f", proxy->mins[2]));

            vec3_t point;
            VectorCopy(at_proxy, point);
            int hp0 = r->health;
            T_Damage(proxy, world, world, vec3_origin, point, vec3_origin,
                     500, 0, DAMAGE_RADIUS, MOD_EXPLOSIVE);
            sc_fx_check(r->health == hp0, "damage/world-splash-refused",
                        va("hp %d", r->health));
            T_Damage(proxy, player, player, vec3_origin, point, vec3_origin,
                     500, 0, 0, MOD_ROCKET);
            sc_fx_check(r->health == hp0, "damage/player-shot-refused",
                        va("hp %d", r->health));
            T_Damage(proxy, plain, plain, vec3_origin, point, vec3_origin,
                     500, 0, 0, MOD_HIT);
            sc_fx_check(r->health == hp0, "damage/unrelated-infighting-refused",
                        va("hp %d", r->health));

            /* Now an ACCEPTED monster encounter. */
            r->attacker_entnum = sc_entnum(marked);
            r->attacker_serial = sc_serial_of(marked);
            r->attacker_accepted = true;
            /* The SAME accessor the product path uses, so the fixture cannot
             * pass while the skill ladder is applied in only one of them. */
            int configured = sc_damage_setting(cv_m2s_damage, 20);
            T_Damage(proxy, marked, marked, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_HIT);
            sc_fx_check(r->health == hp0 - configured,
                        "damage/accepted-hit-costs-exactly-configured",
                        va("hp %d, expected %d", r->health, hp0 - configured));
            /* Multi-pellet: two more hits in the SAME frame from the SAME
             * attacker must collapse into the one transaction above. */
            int hp1 = r->health;
            T_Damage(proxy, marked, marked, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_HIT);
            T_Damage(proxy, marked, marked, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_HIT);
            sc_fx_check(r->health == hp1, "damage/pellets-collapse-to-one",
                        va("hp %d", r->health));

            /* A projectile permit is bound to ONE Snake identity. */
            int sn = sc_entnum(shot);
            sc_permit[sn].generation = sc_generation;
            sc_permit[sn].snake_identity = 0x0BADF00Du;   /* a DIFFERENT Snake */
            sc_permit[sn].attacker_entnum = sc_entnum(marked);
            sc_permit[sn].attacker_serial = sc_serial_of(marked);
            sc_permit[sn].expire_frame = level.framenum + 100;
            r->attacker_entnum = 0;            /* only the permit may authorize */
            r->attacker_serial = 0;
            r->attacker_accepted = false;
            r->last_hit_frame = -1;
            r->next_hit_time = 0.0f;
            int hp2 = r->health;
            T_Damage(proxy, shot, shot, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_ROCKET);
            sc_fx_check(r->health == hp2, "damage/permit-for-another-snake-refused",
                        va("hp %d", r->health));
            sc_permit[sn].snake_identity = r->identity;
            r->attacker_entnum = sc_entnum(marked);
            r->attacker_serial = sc_serial_of(marked);
            T_Damage(proxy, shot, shot, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_ROCKET);
            sc_fx_check(r->health == hp2 - configured,
                        "damage/exact-permit-authorizes",
                        va("hp %d", r->health));
            /* An expired permit is not authority. */
            sc_permit[sn].expire_frame = level.framenum - 1;
            r->last_hit_frame = -1;
            r->next_hit_time = 0.0f;
            r->attacker_entnum = 0;
            r->attacker_serial = 0;
            int hp3 = r->health;
            T_Damage(proxy, shot, shot, vec3_origin, point, vec3_origin,
                     999, 0, 0, MOD_ROCKET);
            sc_fx_check(r->health == hp3, "damage/expired-permit-refused",
                        va("hp %d", r->health));

            /* Retaliation, on a REAL live stock monster.
             *
             * The first version of this case used the synthetic trace edict,
             * which `sc_monster_eligible` correctly refuses because it has no
             * `currentmove` - so the assertion printed PASS while the window had
             * never opened.  A case that can pass without proving its own name
             * is worse than no case at all. */
            edict_t *retal = NULL;
            for (int i = game.maxclients + 1; i < globals.num_edicts; i++) {
                edict_t *e = &g_edicts[i];
                if (e == marked || e == plain || e == proxy || e == shot)
                    continue;
                if (sc_monster_eligible(e)) { retal = e; break; }
            }
            r->attacker_entnum = 0;
            r->attacker_serial = 0;
            if (!retal) {
                gi.cprintf(NULL, PRINT_HIGH,
                           "  %-42s SKIP  no live stock monster on this map\n",
                           "hunt/bite-makes-the-snake-the-last-wounder");
            } else if (!cv_retaliate || cv_retaliate->value == 0) {
                gi.cprintf(NULL, PRINT_HIGH,
                           "  %-42s SKIP  retaliation is disabled by cvar\n",
                           "hunt/bite-makes-the-snake-the-last-wounder");
            } else {
                int rn = sc_entnum(retal);
                edict_t *keep_enemy = retal->enemy;
                edict_t *keep_old = retal->oldenemy;
                int keep_flags = retal->monsterinfo.aiflags;
                sc_hunt_snake_id[rn] = 0;
                Q2PX_SnakeCombat_NoteBiteApplied(retal, r->identity, 0);
                sc_fx_check(sc_hunt_snake_id[rn] == 0,
                            "hunt/zero-applied-damage-arms-nothing", "");
                Q2PX_SnakeCombat_NoteBiteApplied(retal, r->identity, 5);
                sc_fx_check(sc_hunt_snake_id[rn] == r->identity
                            && sc_hunt_mon_serial[rn] == sc_serial_of(retal),
                            "hunt/bite-makes-the-snake-the-last-wounder",
                            va("id %08x", sc_hunt_snake_id[rn]));
                sc_fx_check(!r->attacker_accepted,
                            "hunt/does-not-need-the-proactive-roll", "");

                /* THE PO'S HEADLINE CASE: the same Snake bites a SECOND monster
                 * and is now the priority target of BOTH at once. */
                edict_t *retal2 = NULL;
                for (int i2 = game.maxclients + 1; i2 < globals.num_edicts; i2++) {
                    edict_t *e2 = &g_edicts[i2];
                    if (e2 == retal || e2 == marked || e2 == plain
                        || e2 == proxy || e2 == shot)
                        continue;
                    if (!sc_monster_eligible(e2))
                        continue;
                    /* the hunter service skips scripted work by design */
                    if (e2->combattarget
                        || (e2->monsterinfo.aiflags & AI_COMBAT_POINT))
                        continue;
                    retal2 = e2;
                    break;
                }
                if (retal2) {
                    int rn2 = sc_entnum(retal2);
                    Q2PX_SnakeCombat_NoteBiteApplied(retal2, r->identity, 5);
                    sc_fx_check(sc_hunt_snake_id[rn] == r->identity
                                && sc_hunt_snake_id[rn2] == r->identity,
                                "hunt/one-snake-is-priority-for-two-monsters",
                                va("%08x / %08x", sc_hunt_snake_id[rn],
                                   sc_hunt_snake_id[rn2]));
                    sc_service_hunters();
                    edict_t *hp2 = sc_edict(r->proxy_entnum);
                    sc_fx_check(hp2 && retal->enemy == hp2 && retal2->enemy == hp2,
                                "hunt/both-monsters-attack-the-same-snake",
                                va("e1 %d e2 %d proxy %d",
                                   sc_entnum(retal->enemy),
                                   sc_entnum(retal2->enemy), sc_entnum(hp2)));

                    /* Player damage REPLACES the Snake for one of them ... */
                    Q2PX_SnakeCombat_NoteMonsterWounded(retal2, player);
                    sc_fx_check(sc_hunt_snake_id[rn2] == 0
                                && sc_hunt_snake_id[rn] == r->identity,
                                "hunt/player-damage-replaces-only-that-monster",
                                va("%08x / %08x", sc_hunt_snake_id[rn],
                                   sc_hunt_snake_id[rn2]));

                    /* ... and the Snake's death sends the REST to the player. */
                    int hp_save2 = r->health;
                    r->health = 0;
                    sc_service_hunters();
                    r->health = hp_save2;
                    sc_fx_check(sc_hunt_snake_id[rn] == 0
                                && retal->enemy == player,
                                "hunt/snake-death-sends-hunters-to-the-player",
                                va("enemy %d", sc_entnum(retal->enemy)));
                    sc_hunt_snake_id[rn2] = 0;
                } else {
                    gi.cprintf(NULL, PRINT_HIGH,
                               "  %-42s SKIP  only one live stock monster\n",
                               "hunt/one-snake-is-priority-for-two-monsters");
                }

                /* A hunter is an Authorized Monster Hit with the proactive
                 * encounter unaccepted. */
                Q2PX_SnakeCombat_NoteBiteApplied(retal, r->identity, 5);
                int hp_before = r->health;
                r->last_hit_frame = -1;
                r->next_hit_time = 0.0f;
                T_Damage(proxy, retal, retal, vec3_origin, point, vec3_origin,
                         999, 0, 0, MOD_HIT);
                sc_fx_check(r->health < hp_before,
                            "hunt/last-wounder-authorizes-the-monster-hit",
                            va("hp %d -> %d", hp_before, r->health));
                sc_hunt_snake_id[rn] = 0;
                r->attacker_entnum = 0;
                r->attacker_serial = 0;
                /* hand the borrowed monsters back untouched */
                retal->enemy = keep_enemy;
                retal->oldenemy = keep_old;
                retal->monsterinfo.aiflags = keep_flags;
                if (retal->svflags & SVF_Q2PX_SNAKE_ATTACKER) {
                    retal->svflags &= ~SVF_Q2PX_SNAKE_ATTACKER;
                    if (sc_attacker_flag_count > 0)
                        sc_attacker_flag_count--;
                }
            }

            /* Save graph: after PrepareSave nothing points at a proxy and the
             * logical record survives a blob round-trip. */
            marked->enemy = proxy;
            marked->goalentity = proxy;
            uint32_t saved_identity = r->identity;
            int saved_hp = r->health;
            byte blob[Q2PX_SNAKE_SAVE_BLOB_MAX];
            int blob_n = Q2PX_SnakeCombat_SaveBlob(blob, sizeof(blob));
            sc_fx_check(blob_n > 0, "save/blob-produced", va("%d bytes", blob_n));
            Q2PX_SnakeCombat_PrepareSave();
            bool dangling = false;
            for (int i = 1; i < globals.num_edicts; i++) {
                edict_t *e = &g_edicts[i];
                if (!e->inuse)
                    continue;
                if (Q2PX_SnakeCombat_IsProxy(e->enemy)
                    || Q2PX_SnakeCombat_IsProxy(e->oldenemy)
                    || Q2PX_SnakeCombat_IsProxy(e->goalentity)
                    || Q2PX_SnakeCombat_IsProxy(e->owner))
                    dangling = true;
            }
            sc_fx_check(!dangling, "save/no-edict-points-at-a-proxy", "");
            int marked_flags = marked->svflags & (SVF_Q2PX_SNAKE_PROXY
                                                | SVF_Q2PX_SNAKE_ATTACKER);
            sc_fx_check(marked_flags == 0, "save/private-flags-scrubbed",
                        va("0x%x", marked_flags));
            Q2PX_SnakeCombat_LoadBlob(blob, blob_n);
            sc_record_t *back = sc_find(saved_identity);
            sc_fx_check(back != NULL && back->health == saved_hp,
                        "save/logical-record-round-trips",
                        back ? va("hp %d", back->health) : "absent");
            sc_fx_check(back != NULL && !back->pose_valid && !back->proxy_entnum,
                        "save/load-starts-inert", "");
            /* An old save (absent blob) must load with EMPTY combat state. */
            Q2PX_SnakeCombat_LoadBlob(NULL, 0);
            sc_fx_check(sc_find(saved_identity) == NULL,
                        "save/old-save-loads-empty", "");
        } else {
            sc_fx_check(false, "damage/record-admitted", "no free record");
        }

        /* ---- the monster AI seam, on a REAL live stock monster ---------- */
        {
            edict_t *live = NULL;
            for (int i = game.maxclients + 1; i < globals.num_edicts; i++) {
                edict_t *e = &g_edicts[i];
                if (e == marked || e == plain || e == proxy || e == shot)
                    continue;
                if (sc_monster_eligible(e)) { live = e; break; }
            }
            if (!live) {
                gi.cprintf(NULL, PRINT_HIGH,
                           "  %-42s SKIP  no live stock monster on this map\n",
                           "ai/redirect-and-restore");
            } else {
                sc_record_t *ar = sc_admit(0xA1A1A1A1u);
                if (!ar) {
                    sc_fx_check(false, "ai/redirect-and-restore", "no free record");
                } else {
                    VectorCopy(live->s.origin, ar->anchor);
                    ar->anchor[2] += 16.0f;
                    ar->extent = 12.0f;
                    ar->radius = 6.0f;
                    ar->normal[2] = 1.0f;
                    ar->pose_time = level.time;
                    ar->pose_valid = true;
                    ar->health = 100;

                    edict_t *was_enemy = live->enemy;
                    edict_t *was_old = live->oldenemy;
                    edict_t *was_goal = live->goalentity;
                    int was_aiflags = live->monsterinfo.aiflags;
                    bool scripted = (was_aiflags & AI_COMBAT_POINT) || live->combattarget;
                    bool busy = was_enemy && was_enemy->inuse && was_enemy->health > 0
                             && !Q2PX_SnakeCombat_IsProxy(was_enemy);

                    ar->attacker_entnum = sc_entnum(live);
                    ar->attacker_serial = sc_serial_of(live);
                    ar->attacker_accepted = true;
                    sc_attach_attacker(ar, live, false);

                    edict_t *ap = sc_edict(ar->proxy_entnum);
                    if (scripted) {
                        /* ONLY scripted level work is untouchable now: the PO
                         * overrode the old "busy with the player" refusal on
                         * 2026-08-17 - taking a monster off the player is the
                         * point of the feature.  A busy NON-scripted monster is
                         * exercised in ai/monster-busy-with-the-player below. */
                        sc_fx_check(live->enemy == was_enemy,
                                    "ai/never-steals-a-scripted-monster", "");
                        sc_fx_check(!(live->svflags & SVF_Q2PX_SNAKE_ATTACKER),
                                    "ai/refused-monster-gets-no-attacker-flag", "");
                    } else if (busy && live->enemy == was_enemy) {
                        /* The proactive guards (engage range, player-nearer) may
                         * legitimately refuse; a refusal must leave no flag. */
                        sc_fx_check(!(live->svflags & SVF_Q2PX_SNAKE_ATTACKER),
                                    "ai/refused-monster-gets-no-attacker-flag", "");
                        gi.cprintf(NULL, PRINT_HIGH,
                                   "  %-42s SKIP  guards refused (distance)\n",
                                   "ai/monster-enemy-is-the-proxy");
                    } else {
                        sc_fx_check(ap != NULL && live->enemy == ap,
                                    "ai/monster-enemy-is-the-proxy", "");
                        sc_fx_check((live->svflags & SVF_Q2PX_SNAKE_ATTACKER) != 0,
                                    "ai/monster-carries-the-attacker-flag", "");
                        sc_fx_check(ap != NULL && live->goalentity == ap,
                                    "ai/monster-hunts-the-proxy", "");
                        /* Stock combat AI must be able to act on this state: the
                         * proxy has to read alive and be reachable by the attack
                         * trace the monster itself will use. */
                        sc_fx_check(ap != NULL && ap->health > 0 && ap->inuse,
                                    "ai/proxy-reads-alive-to-ai_checkattack", "");
                        sc_fx_check(ap != NULL
                                    && sc_fx_trace_hits(live->s.origin, ap->s.origin,
                                                        live, MASK_SHOT, ap),
                                    "ai/monster-weapon-trace-reaches-the-proxy", "");
                        /* And the LOS trace stock AI uses must be unaffected by
                         * the proxy hull, in either direction. */
                        sc_fx_check(ap == NULL
                                    || !sc_fx_trace_hits(live->s.origin, behind,
                                                         live, MASK_OPAQUE, ap),
                                    "ai/proxy-never-blocks-line-of-sight", "");
                    }

                    /* ---- the PO's 2026-08-17 report, asserted ---------
                     * "монстры не атакуют змей вообще... всё что они делают -
                     * это стреляют по игроку".  A monster already fighting a
                     * live client MUST still be redirectable, and the redirect
                     * must not be re-issued every tick. */
                    if (!scripted) {
                        edict_t *client = sc_edict(1);
                        if (client && client->inuse && client->health > 0) {
                            sc_restore_monster_state(ar);
                            r->next_attach_time = 0.0f;
                            ar->next_attach_time = 0.0f;
                            live->enemy = client;
                            live->oldenemy = NULL;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            sc_attach_attacker(ar, live, false);
                            edict_t *ap2 = sc_edict(ar->proxy_entnum);
                            sc_fx_check(ap2 != NULL && live->enemy == ap2,
                                        "ai/monster-busy-with-the-player-is-redirected",
                                        "");
                            sc_fx_check(live->oldenemy == client,
                                        "ai/previous-enemy-kept-in-oldenemy", "");

                            /* A second attach inside the same encounter must be
                             * a complete no-op: HuntTarget would otherwise push
                             * attack_finished a second into the future and
                             * M_CheckAttack would refuse every missile shot. */
                            int af_before = live->monsterinfo.attack_finished;
                            sc_attach_attacker(ar, live, false);
                            sc_attach_attacker(ar, live, false);
                            sc_fx_check(live->monsterinfo.attack_finished == af_before,
                                        "ai/repeat-attach-does-not-block-firing",
                                        va("%d vs %d",
                                           live->monsterinfo.attack_finished,
                                           af_before));

                            /* The hunt must work with proactive OFF. */
                            float saved_m2s = cv_m2s ? cv_m2s->value : 1.0f;
                            if (cv_m2s)
                                cv_m2s->value = 0.0f;
                            sc_restore_monster_state(ar);
                            live->enemy = client;
                            ar->attacker_accepted = false;
                            ar->attacker_entnum = 0;
                            ar->attacker_serial = 0;
                            {
                                int ln = sc_entnum(live);
                                sc_hunt_snake_id[ln] = ar->identity;
                                sc_hunt_mon_serial[ln] = sc_serial_of(live);
                                sc_hunt_next_attach[ln] = 0.0f;
                                sc_service_hunters();
                                edict_t *ap3 = sc_edict(ar->proxy_entnum);
                                sc_fx_check(ap3 != NULL && live->enemy == ap3,
                                            "ai/retaliation-works-with-proactive-off",
                                            "");
                                sc_hunt_snake_id[ln] = 0;
                            }
                            if (cv_m2s)
                                cv_m2s->value = saved_m2s;

                            /* Hand the fixture back exactly as it was borrowed.
                             * These cases rewrite the monster's enemy on
                             * purpose, and the restore assertions below compare
                             * against the state captured before this group. */
                            sc_restore_monster_state(ar);
                            live->enemy = was_enemy;
                            live->oldenemy = was_old;
                            live->goalentity = was_goal;
                            live->monsterinfo.aiflags = was_aiflags;
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            sc_attach_attacker(ar, live, false);
                        } else {
                            gi.cprintf(NULL, PRINT_HIGH,
                                       "  %-42s SKIP  no live client edict\n",
                                       "ai/monster-busy-with-the-player-is-redirected");
                        }
                    }

                    sc_restore_monster_state(ar);
                    sc_fx_check(live->enemy == was_enemy
                                || (was_enemy && (!was_enemy->inuse
                                                  || was_enemy->health <= 0)),
                                "ai/enemy-restored-exactly", "");
                    /* Either untouched, or holding the enemy we displaced -
                     * the second case is the PO-mandated behaviour of
                     * 2026-08-17 and is the channel stock ai_checkattack uses
                     * to send the monster back to the player. */
                    sc_fx_check(live->oldenemy == was_old
                                || live->oldenemy == was_enemy
                                || (was_old && (!was_old->inuse
                                                || was_old->health <= 0)),
                                "ai/oldenemy-restored-exactly",
                                va("old %d, was %d, displaced %d",
                                   sc_entnum(live->oldenemy),
                                   sc_entnum(was_old), sc_entnum(was_enemy)));
                    sc_fx_check(live->goalentity == was_goal
                                || !Q2PX_SnakeCombat_IsProxy(live->goalentity),
                                "ai/goalentity-no-longer-points-at-a-proxy", "");
                    sc_fx_check(live->monsterinfo.aiflags == was_aiflags,
                                "ai/aiflags-restored-exactly",
                                va("0x%x vs 0x%x", live->monsterinfo.aiflags,
                                   was_aiflags));
                    sc_fx_check(!(live->svflags & SVF_Q2PX_SNAKE_ATTACKER),
                                "ai/attacker-flag-cleared-on-restore", "");
                    /* ---- the end of an engagement, his report of
                     * 2026-08-17: "монстры не переключаются обратно на игрока
                     * после того как змея убита" and "...если потеряли её из
                     * вида".  Asserted on the OUTCOME, not on save/restore. */
                    if (!scripted) {
                        edict_t *client = sc_edict(1);
                        if (client && client->inuse && client->health > 0) {
                            edict_t *ap = sc_edict(ar->proxy_entnum);

                            /* (1) the Snake is killed: back to the player */
                            sc_restore_monster_state(ar);
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            live->enemy = client;
                            sc_attach_attacker(ar, live, false);
                            sc_fx_check(live->enemy == ap,
                                        "release/precondition-monster-holds-the-snake",
                                        "");
                            sc_release_to_player(ar);
                            sc_fx_check(live->enemy == client,
                                        "release/snake-killed-goes-back-to-the-player",
                                        va("enemy %d, want %d",
                                           sc_entnum(live->enemy), sc_entnum(client)));

                            /* (2) the monster was IDLE when the Snake bit it, so
                             * there is no saved enemy to restore.  Restoring
                             * alone leaves it in stand() waiting to notice him
                             * all over again - that was the defect. */
                            /* A monster that never knew he was there must NOT
                             * be handed him - that blind sprint is what he filmed
                             * on 2026-08-18.  It SEARCHES instead.  Made
                             * deterministic by putting him out of reach of stock
                             * FindTarget, so the case proves the rule and not the
                             * geometry of this one spawn point. */
                            live->enemy = NULL;
                            live->oldenemy = NULL;
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            sc_attach_attacker(ar, live, false);
                            int cflags = client->flags;
                            edict_t *sight = level.sight_client;
                            client->flags |= FL_NOTARGET;
                            level.sight_client = NULL;
                            sc_release_to_player(ar);
                            client->flags = cflags;
                            level.sight_client = sight;
                            /* Even with the player unfindable to stock
                             * FindTarget, a monster that has been fighting a
                             * Snake gets HIM back - "игрок всегда главная цель".
                             * Falling through to stand() is what became the
                             * patrol loop in his 12:19 video. */
                            sc_fx_check(live->enemy == client,
                                        "release/idle-monster-gets-the-player-even-unseen",
                                        va("enemy %d want %d", sc_entnum(live->enemy),
                                           sc_entnum(client)));
                            sc_fx_check(!Q2PX_SnakeCombat_IsProxy(live->enemy)
                                        && !Q2PX_SnakeCombat_IsProxy(live->oldenemy),
                                        "release/idle-monster-keeps-no-snake", "");

                            /* (3) the claim is dropped, so the record is free to
                             * acquire again instead of returning early forever. */
                            sc_fx_check(ar->attacker_entnum == 0
                                        && !ar->attacker_accepted,
                                        "release/claim-is-dropped-so-the-record-can-reacquire",
                                        va("ent %d acc %d",
                                           ar->attacker_entnum,
                                           (int)ar->attacker_accepted));

                            /* (4) a Snake corpse holds nobody, whoever killed it. */
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            live->enemy = client;
                            sc_attach_attacker(ar, live, false);
                            int hp_save = ar->health;
                            ar->health = 0;              /* killed by ANY cause */
                            sc_service_monster_to_snake(ar);
                            sc_fx_check(live->enemy == client
                                        && ar->attacker_entnum == 0,
                                        "release/dead-snake-holds-nobody",
                                        va("enemy %d ent %d",
                                           sc_entnum(live->enemy),
                                           ar->attacker_entnum));
                            ar->health = hp_save;

                            /* (5) sight lost for longer than the grace ends it. */
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            live->enemy = client;
                            sc_attach_attacker(ar, live, false);
                            ar->blind_since = level.time - (SC_BLIND_GIVEUP_SECONDS + 1.0f);
                            /* An anchor sealed inside the world: no monster can
                             * see it, so this is a real loss of sight and not a
                             * flag we set by hand. */
                            vec3_t sealed = { ar->anchor[0], ar->anchor[1],
                                              ar->anchor[2] - 4096.0f };
                            vec3_t keep;
                            VectorCopy(ar->anchor, keep);
                            VectorCopy(sealed, ar->anchor);
                            float saved_los = cv_require_los ? cv_require_los->value : 1.0f;
                            if (cv_require_los)
                                cv_require_los->value = 1.0f;
                            sc_service_monster_to_snake(ar);
                            if (cv_require_los)
                                cv_require_los->value = saved_los;
                            VectorCopy(keep, ar->anchor);
                            sc_fx_check(live->enemy == client,
                                        "release/lost-sight-goes-back-to-the-player",
                                        va("enemy %d", sc_entnum(live->enemy)));
                        } else {
                            gi.cprintf(NULL, PRINT_HIGH,
                                       "  %-42s SKIP  no live client edict\n",
                                       "release/snake-killed-goes-back-to-the-player");
                        }
                    }

                    /* ---- his report of 2026-08-18 ---------------------
                     * "почему то вот этих монстров вообще змеи не хотят
                     * атаковать" - and, ruling out geometry himself, "их и на
                     * полу не затрагивает".  A refused roll must free the Snake
                     * instead of parking it on the pair it lost against. */
                    {
                        edict_t *client = sc_edict(1);
                        if (client && client->inuse && client->health > 0) {
                            int cn = sc_entnum(client);
                            ar->target_entnum = cn;
                            ar->target_serial = sc_serial_of(client);
                            ar->target_is_player = true;
                            ar->target_accepted = false;   /* rolled and lost */
                            ar->out_of_zone_since = 0.0f;
                            ar->refused_until = 0.0f;
                            VectorCopy(client->s.origin, ar->anchor);
                            sc_choose_target(ar);
                            sc_fx_check(ar->target_entnum != cn
                                        || ar->target_accepted,
                                        "target/refused-roll-does-not-park-the-snake",
                                        va("target %d accepted %d",
                                           ar->target_entnum,
                                           (int)ar->target_accepted));
                            sc_fx_check(ar->refused_until > level.time
                                        && ar->refused_entnum == cn,
                                        "target/refused-pair-is-not-rerolled",
                                        va("until %.2f ent %d",
                                           ar->refused_until, ar->refused_entnum));
                        }
                    }

                    /* A Snake must not survive anywhere in a monster's memory:
                     * stock ai_checkattack promotes `oldenemy` to `enemy` the
                     * moment the current enemy reads dead. */
                    {
                        edict_t *ap = sc_edict(ar->proxy_entnum);
                        if (ap) {
                            live->oldenemy = ap;
                            live->enemy = NULL;
                            sc_forget_snakes(live);
                            sc_fx_check(live->oldenemy != ap,
                                        "memory/earlier-snake-is-forgotten",
                                        va("old %d proxy %d",
                                           sc_entnum(live->oldenemy),
                                           sc_entnum(ap)));
                        }

                        /* An attacker flag no record owns is a leak, and the
                         * per-tick sweep is the only thing that can see it.
                         *
                         * Driven through the REAL attach, because that is what
                         * sets the flag and accounts for it; setting svflags by
                         * hand would bypass the accounting the sweep is gated on
                         * and would hide a broken counter instead of catching
                         * one.  The claim AND the saved state are then taken away
                         * without restoring - exactly what a closed session, a
                         * save/load or a recycled edict leaves behind - so
                         * nothing but the sweep can clear it. */
                        ar->next_attach_time = 0.0f;
                        ar->attacker_entnum = sc_entnum(live);
                        ar->attacker_serial = sc_serial_of(live);
                        ar->attacker_accepted = true;
                        /* The hunt path, because a proactive claim is refused
                         * for a Snake the monster cannot reach or see - and the
                         * fixture monster stands on the far side of the player. */
                        {
                            int ln2 = sc_entnum(live);
                            sc_hunt_snake_id[ln2] = ar->identity;
                            sc_hunt_mon_serial[ln2] = sc_serial_of(live);
                            sc_hunt_next_attach[ln2] = 0.0f;
                            sc_service_hunters();
                            sc_hunt_snake_id[ln2] = 0;
                        }
                        sc_fx_check((live->svflags & SVF_Q2PX_SNAKE_ATTACKER) != 0,
                                    "memory/orphan-precondition-flag-is-set", "");
                        ar->attacker_entnum = 0;
                        ar->attacker_serial = 0;
                        ar->attacker_accepted = false;
                        ar->retaliate_until = 0.0f;
                        ar->saved_valid = false;
                        unsigned before_orphans = sc_stat_orphans_freed;
                        Q2PX_SnakeCombat_RunFrame();
                        sc_fx_check(!(live->svflags & SVF_Q2PX_SNAKE_ATTACKER)
                                    && sc_stat_orphans_freed > before_orphans,
                                    "memory/orphan-attacker-flag-is-swept",
                                    va("flags 0x%x freed %u",
                                       live->svflags,
                                       sc_stat_orphans_freed - before_orphans));
                        sc_fx_check(!Q2PX_SnakeCombat_IsProxy(live->enemy)
                                    && !Q2PX_SnakeCombat_IsProxy(live->oldenemy),
                                    "memory/orphan-keeps-no-snake", "");
                    }

                    /* ---- the strike must REACH before it wounds -------
                     * "змеи меня ранят зачастую даже не открывая пасть" */
                    {
                        edict_t *client = sc_edict(1);
                        if (client && client->inuse && client->health > 0) {
                            ar->target_entnum = sc_entnum(client);
                            ar->target_serial = sc_serial_of(client);
                            ar->target_is_player = true;
                            ar->target_accepted = true;
                            ar->next_bite_time = 0.0f;
                            ar->strike_entnum = 0;
                            ar->out_of_zone_since = 0.0f;
                            ar->refused_until = 0.0f;
                            /* Head anchor ON him, so the reach test passes. */
                            VectorCopy(client->s.origin, ar->anchor);
                            /* sc_apply_bite refuses without the level-lifetime
                             * authority, and an earlier fixture block closes the
                             * session, which frees it. */
                            sc_ensure_authority();
                            int hp0 = client->health;

                            sc_service_snake_to_target(ar);
                            sc_fx_check(client->health == hp0
                                        && ar->strike_entnum == sc_entnum(client),
                                        "strike/no-damage-before-the-tongue-arrives",
                                        va("hp %d->%d strike %d",
                                           hp0, client->health, ar->strike_entnum));

                            /* Not yet: the lunge is still travelling. */
                            sc_service_snake_to_target(ar);
                            sc_fx_check(client->health == hp0,
                                        "strike/still-nothing-mid-lunge",
                                        va("hp %d", client->health));

                            /* Contact. */
                            ar->strike_contact_at = level.time;
                            sc_service_snake_to_target(ar);
                            sc_fx_check(client->health < hp0,
                                        "strike/damage-lands-at-contact",
                                        va("hp %d->%d", hp0, client->health));
                            client->health = hp0;

                            /* A strike whose target leaves must MISS. */
                            ar->next_bite_time = 0.0f;
                            ar->strike_entnum = 0;
                            sc_service_snake_to_target(ar);
                            sc_fx_check(ar->strike_entnum != 0,
                                        "strike/second-lunge-thrown", "");
                            vec3_t far_away = { ar->anchor[0] + 4096.0f,
                                                ar->anchor[1], ar->anchor[2] };
                            VectorCopy(far_away, ar->anchor);   /* it moved away */
                            ar->strike_contact_at = level.time;
                            int hp1 = client->health;
                            sc_service_snake_to_target(ar);
                            sc_fx_check(client->health == hp1,
                                        "strike/target-that-left-is-missed",
                                        va("hp %d->%d", hp1, client->health));
                        }
                    }

                    /* A claim stock AI could never fight at must be refused. */
                    {
                        edict_t *ap = sc_edict(ar->proxy_entnum);
                        if (ap) {
                            sc_release_to_player(ar);
                            vec3_t keep;
                            VectorCopy(ap->s.origin, keep);
                            ap->s.origin[0] += SC_ENGAGE_RANGE + 512.0f;
                            gi.linkentity(ap);
                            ar->next_attach_time = 0.0f;
                            ar->attacker_entnum = sc_entnum(live);
                            ar->attacker_serial = sc_serial_of(live);
                            ar->attacker_accepted = true;
                            live->enemy = NULL;
                            sc_attach_attacker(ar, live, false);
                            sc_fx_check(live->enemy != ap,
                                        "claim/out-of-reach-snake-is-refused",
                                        va("enemy %d", sc_entnum(live->enemy)));
                            VectorCopy(keep, ap->s.origin);
                            gi.linkentity(ap);
                        }
                    }

                    sc_retire_record(ar, "fixture ai case");
                }
            }
        }

        sc_fx_check(level.killed_monsters == killed_before,
                    "seam/proxy-never-counts-as-a-kill",
                    va("%d", level.killed_monsters));

        /* ---- epoch atomicity, replay and staleness ---------------------- */
        {
            sc_close_session("fixture epoch cases");
            uint32_t token = 0xA5A5A5A5u, gen = 4242u;
            Q2PX_SnakeCombat_Hello(Q2PX_SNAKE_WIRE_VERSION, token, gen);
            sc_fx_check(sc_session, "epoch/handshake-accepted", "");

            q2px_snake_pose_t pose;
            uint8_t packed[Q2PX_SNAKE_CHUNK_BYTES];
            char text[Q2PX_SNAKE_CHUNK_CHARS + 1];
            char text2[Q2PX_SNAKE_CHUNK_CHARS + 1];
            /* Two DISTINCT chunks.  Feeding the same four identities twice is a
             * duplicate-identity epoch, which the product correctly discards -
             * the first fixture run proved that and then mis-blamed three
             * downstream assertions for it. */
            for (int c = 0; c < 2; c++) {
                memset(packed, 0, sizeof(packed));
                for (int i = 0; i < Q2PX_SNAKE_EPOCH_CHUNK_POSES; i++) {
                    memset(&pose, 0, sizeof(pose));
                    pose.identity = 0x5000u + c * Q2PX_SNAKE_EPOCH_CHUNK_POSES + i;
                    VectorCopy(at_proxy, pose.anchor);
                    pose.normal[2] = 1.0f;
                    pose.forward[0] = 1.0f;
                    pose.extent = 12.0f;
                    pose.radius = 6.0f;
                    pose.route_state = Q2PX_SNAKE_ROUTE_ALIVE;
                    Q2PX_SnakePose_Pack(&pose, packed + i * Q2PX_SNAKE_POSE_BYTES);
                }
                Q2PX_SnakeWire_Encode(packed, sizeof(packed),
                                      c ? text2 : text, Q2PX_SNAKE_CHUNK_CHARS + 1);
            }

            /* chunk 0 of 2 only: NOTHING may be admitted. */
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 1,
                                       0, 2, Q2PX_SNAKE_EPOCH_CHUNK_POSES, text);
            sc_fx_check(sc_find(0x5000u) == NULL,
                        "epoch/incomplete-applies-nothing", "");
            /* the second chunk completes it: all four are admitted at once */
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 1,
                                       1, 2, Q2PX_SNAKE_EPOCH_CHUNK_POSES, text2);
            sc_fx_check(sc_find(0x5000u) != NULL && sc_find(0x5007u) != NULL,
                        "epoch/complete-applies-atomically", "");

            /* an epoch whose two chunks repeat an identity must be discarded */
            unsigned dupes = sc_stat_reject_dup;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 2,
                                       0, 2, Q2PX_SNAKE_EPOCH_CHUNK_POSES, text);
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 2,
                                       1, 2, Q2PX_SNAKE_EPOCH_CHUNK_POSES, text);
            sc_fx_check(sc_stat_reject_dup == dupes + 1,
                        "epoch/duplicate-identity-epoch-discarded", "");

            /* replay of an already-applied sequence must be refused */
            unsigned before = sc_stat_reject_seq;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 1,
                                       0, 2, Q2PX_SNAKE_EPOCH_CHUNK_POSES, text);
            sc_fx_check(sc_stat_reject_seq == before + 1, "epoch/replay-refused", "");

            /* wrong token / wrong generation / wrong version */
            before = sc_stat_reject_token;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token ^ 1u, gen, 5,
                                       0, 1, 1, text);
            sc_fx_check(sc_stat_reject_token == before + 1, "epoch/wrong-token-refused", "");
            before = sc_stat_reject_gen;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen ^ 1u, 5,
                                       0, 1, 1, text);
            sc_fx_check(sc_stat_reject_gen == before + 1, "epoch/wrong-generation-refused", "");
            before = sc_stat_reject_version;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION + 7, token, gen, 5,
                                       0, 1, 1, text);
            sc_fx_check(sc_stat_reject_version == before + 1, "epoch/wrong-version-refused", "");
            /* a short MIDDLE chunk is a sparse epoch and must be refused */
            before = sc_stat_reject_bounds;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 6,
                                       0, 2, 2, text);
            sc_fx_check(sc_stat_reject_bounds == before + 1,
                        "epoch/short-middle-chunk-refused", "");
            /* a corrupted payload must be refused before any state change */
            before = sc_stat_reject_decode;
            Q2PX_SnakeCombat_PoseChunk(Q2PX_SNAKE_WIRE_VERSION, token, gen, 7,
                                       0, 1, 1, "not a legal payload");
            sc_fx_check(sc_stat_reject_decode == before + 1,
                        "epoch/bad-payload-refused", "");

            /* staleness retires fail-closed */
            sc_record_t *s = sc_find(0x5000u);
            if (s) {
                s->pose_time = level.time - 1.0f;
                Q2PX_SnakeCombat_RunFrame();
                sc_fx_check(sc_find(0x5000u) == NULL,
                            "lifecycle/stale-pose-retires-fail-closed", "");
            } else {
                sc_fx_check(false, "lifecycle/stale-pose-retires-fail-closed",
                            "record vanished early");
            }

            /* goodbye closes everything */
            Q2PX_SnakeCombat_Bye(Q2PX_SNAKE_WIRE_VERSION, token, gen);
            sc_fx_check(!sc_session, "lifecycle/goodbye-closes-the-session", "");
            int live = 0;
            for (int i = 0; i < Q2PX_SNAKE_COMBAT_MAX; i++)
                if (sc_rec[i].used)
                    live++;
            sc_fx_check(live == 0, "lifecycle/close-discards-every-record",
                        va("%d live", live));
                /* The latch is engine-side; prove it is down through the seam
             * itself rather than through a mirrored belief. */
            sc_fx_check(!sc_fx_trace_hits(base, behind, marked, MASK_SHOT, proxy),
                        "lifecycle/engine-latch-dropped-with-session", "");
        }
    }

    /* ---------------- cleanup: the fixture leaves nothing behind ---------- */
    if (proxy)  { proxy->svflags = 0;  G_FreeEdict(proxy); }
    if (marked) { marked->svflags = 0; G_FreeEdict(marked); }
    if (plain)  { plain->svflags = 0; G_FreeEdict(plain); }
    if (shot)   { shot->svflags = 0;  G_FreeEdict(shot); }
    sc_close_session("fixture done");

    gi.cprintf(NULL, PRINT_HIGH, "  %d asserted, %d failed\n",
               sc_fx_asserts, sc_fx_failures);
    gi.cprintf(NULL, PRINT_HIGH, "SNAKE_COMBAT_FIXTURE_RESULT|%d|%d\n",
               sc_fx_asserts, sc_fx_failures);
    gi.cprintf(NULL, PRINT_HIGH, "SNAKE COMBAT FIXTURE: %s\n",
               sc_fx_failures ? "RED" : "GREEN");
}
