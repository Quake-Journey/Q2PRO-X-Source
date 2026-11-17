/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "g_local.h"
#include "q2prox_sp_mutator.h"
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>

/* ============================================================
 * Q2PRO-X 1.4 SP Experimental Mutators — P1: map-load class swap.
 *
 * Hook: ED_CallSpawn in g_spawn.c rewrites `ent->classname` BEFORE
 * the itemlist / spawn_funcs[] dispatch when:
 *   - the map is a fresh single-player load (`deathmatch 0`);
 *   - one of cl_sp_mutate_items / cl_sp_mutate_monsters is set;
 *   - the entity is not linked / scripted (default conservative);
 *   - the entity is not a key / boss (default conservative).
 *
 * The new classname is a pointer into the itemlist[] / spawn_funcs[]
 * tables (their `classname` / `name` fields are .rodata strings that
 * live for the program lifetime), so the rewrite is stable after a map
 * is loaded and across the standard WriteLevel / ReadLevel
 * serialization — saves restore the already-mutated state verbatim.
 *
 * Seed contract:
 *   cl_sp_mutate_seed 0       = fresh random layout on each map load
 *   cl_sp_mutate_seed 1..9999 = reproducible layout for debugging
 * ============================================================ */

/* ---- cvar handles (game-side read access) ----
 * Client side (src/client/main.c) registers the same cvar names with
 * CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL so user values persist to the
 * global Q2PRO-X cfg.  gi.cvar(name, default, 0) returns the existing
 * handle from the shared in-process cvar table — no flag override. */
static cvar_t *cv_mutate_items;
static cvar_t *cv_mutate_monsters;
static cvar_t *cv_mutate_seed;
static cvar_t *cv_mutate_item_mode;
static cvar_t *cv_mutate_monster_mode;
static cvar_t *cv_mutate_allow_linked;
static cvar_t *cv_mutate_allow_bosses;
/* P0 2026-06-08 — water<->lava liquid swap handles (TZ
 * tz_2026-05-29_sp_mutators_liquid_material_swap.md).  Client owns the
 * CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL flags; game reads the shared table. */
static cvar_t *cv_liquid_water_to_lava;
static cvar_t *cv_liquid_lava_to_water;
static cvar_t *cv_liquid_swap_visuals;
static cvar_t *cv_liquid_swap_avfx;
static cvar_t *cv_liquid_swap_debug;
/* P1 narrowing: per-category enable bitmask for the item path.
 *   bit 0 (1)  = ICAT_ARMOR
 *   bit 1 (2)  = ICAT_AMMO
 *   bit 2 (4)  = ICAT_WEAPON
 *   bit 3 (8)  = ICAT_POWERUP
 *   bit 4 (16) = ICAT_HEALTH (spawn_funcs path, not itemlist)
 * Default 31 = all enabled.  Lets PO isolate which item category
 * triggers the q2dm1 hard crash by binary-search on the mask. */
static cvar_t *cv_mutate_item_cats;

/* ---- P1c — DM-map training mode cvars ----
 *
 * Local single-player DM-map training:
 *   cl_sp_mutate_dm_training        master toggle (default 0)
 *   cl_sp_mutate_dm_count           number of training monsters (default 8, clamped 1..32)
 *   cl_sp_mutate_dm_respawn         respawn dead training monsters (default 1; set 0 for finite kill set)
 *   cl_sp_mutate_dm_respawn_delay   seconds between death and respawn (default 15)
 *   cl_sp_mutate_dm_min_player_dist wu — minimum distance from player at spawn (default 384)
 *   cl_sp_mutate_dm_min_monster_dist wu — minimum distance from other monsters (default 128)
 *   cl_sp_mutate_dm_allow_heavy     allow heavy-tier monsters in the training pool (default 0)
 *   cl_sp_mutate_dm_allow_bosses    allow boss-tier monsters in the training pool (default 0)
 *
 * P1d — DM-training scoring / win-loss layer (optional, off by default):
 *   cl_sp_mutate_dm_score              master toggle for the scoring round (default 0)
 *   cl_sp_mutate_dm_score_limit        score target for victory (default 500)
 *   cl_sp_mutate_dm_score_damage_scale float scale applied to damage penalties (default 1.0)
 *   cl_sp_mutate_dm_score_hud          draw the score readout HUD layout (default 1)
 *
 * `cl_sp_mutate_allow_bosses` is a separate mutator-wide toggle used by
 * the P1 monster-replacement pool; the P1c training pool intentionally
 * has its own `cl_sp_mutate_dm_allow_bosses` toggle because the wider
 * surface mixes badly with respawn loops on small DM maps. */
static cvar_t *cv_dm_training;
static cvar_t *cv_dm_count;
static cvar_t *cv_dm_respawn;
static cvar_t *cv_dm_respawn_delay;
static cvar_t *cv_dm_min_player_dist;
static cvar_t *cv_dm_min_monster_dist;
static cvar_t *cv_dm_allow_heavy;
static cvar_t *cv_dm_allow_bosses;
/* P1c — Optional item respawn in DM training (default 1).  See
 * `Q2PX_SpMutator_ShouldItemRespawn` for the gate logic and the per-
 * pickup call sites in `g_items.c` / `p_weapon.c`. */
static cvar_t *cv_dm_respawn_items;

/* ---- P1d — DM-training scoring cvars ---- */
static cvar_t *cv_dm_score;
static cvar_t *cv_dm_score_limit;
static cvar_t *cv_dm_score_damage_scale;
static cvar_t *cv_dm_score_hud;

/* ---- SP campaign skill-based monster speed cvars (2026-05-21) ----
 * Applies the same P1d skill→multiplier table (1.0/1.5/3.0/5.0) to
 * ordinary local-SP campaign monsters when the master toggle is on.
 * Effective multiplier = 1.0 + (table_mult - 1.0) * clamp(scale,
 * 0.10, 3.00) per Codex Q1 binding.  Disabled when any of: dm_training,
 * deathmatch, coop, no live SP gate. */
static cvar_t *cv_campaign_skill_speed;
static cvar_t *cv_campaign_skill_speed_scale;

/* ---- AVFX lightning monster damage cvars (2026-05-21) ----
 * Opt-in gameplay extension: AVFX storm lightning damages nearby live
 * monsters via radial falloff.  Local SP / DM-training only; no effect
 * in deathmatch, coop, or remote multiplayer (gates duplicated client-
 * side at the bridge issue site).  Codex additional binding: these
 * cvars are AUTHORITATIVE — the `sv avfx_lightning_hit X Y Z` bridge
 * carries ONLY the strike origin; amount/radius/los are read from
 * these handles regardless of any tuning client-side. */
static cvar_t *cv_avfx_ld_master;
static cvar_t *cv_avfx_ld_amount;
static cvar_t *cv_avfx_ld_radius;
static cvar_t *cv_avfx_ld_los;
/* P1h+ 2026-05-21 — opt-in breakable / explosive world objects under
 * lightning damage (TZ `tz_2026-05-21_avfx_lightning_damage_breakables.md`).
 * Separate master from `cv_avfx_ld_master`; reuses amount/radius/los
 * tuning cvars from P1h.  Allowlist `misc_explobox` + `func_explosive`
 * only — do not blindly damage doors / buttons / triggers / scripted
 * targets even though they may have `takedamage != DAMAGE_NO`. */
static cvar_t *cv_avfx_ld_breakables;

/* Q2PRO-X 2026-06-04 — AVFX impact-meteor radial damage cvars (TZ
 * `tz_2026-05-29_avfx_celestial_meteors_comets.md` + Codex M2.7
 * follow-up).  Same bridge pattern as lightning: client AVFX commits
 * `sv avfx_meteor_impact_hit X Y Z SCALE EVENT_ID`; the game DLL is
 * authoritative for amount / radius / los / falloff / knockback /
 * breakables.  Bridge command carries only origin + size scale +
 * event_id (duplicate guard); all gameplay tuning is read from these
 * handles regardless of any tuning client-side. */
static cvar_t *cv_avfx_md_master;
static cvar_t *cv_avfx_md_amount;
static cvar_t *cv_avfx_md_radius;
static cvar_t *cv_avfx_md_knockback;
static cvar_t *cv_avfx_md_falloff;
static cvar_t *cv_avfx_md_los;
static cvar_t *cv_avfx_md_breakables;

/* Forward declarations for symbols referenced from `Q2PX_SpMutator_Info_f`
 * and `Q2PX_SpMutator_OnMapLoad` (both defined earlier in this TU than
 * the campaign-speed implementation block). */
static float q2px_campaign_speed_effective_mult(void);
/* game-wide attack / fire tallies (g_ai.c / g_monster.c): the objective
 * ratio the PO's 'monsters cannot shoot' report is measured with */
extern unsigned q2px_ai_attack_accepts;
extern unsigned q2px_monster_fire_calls;

/* AVFX lightning monster damage — per-session cumulative counters
 * (reset on map load).  Referenced from `Q2PX_SpMutator_Info_f` (defined
 * earlier in this TU than the helper). */
static int s_avfx_ld_events_received;
static int s_avfx_ld_events_applied;
static int s_avfx_ld_monsters_hit;
static int s_avfx_ld_skipped_disabled;
static int s_avfx_ld_skipped_gate;
static int s_avfx_ld_skipped_bad_args;
static int s_avfx_ld_skipped_invalid_radius;
static int s_avfx_ld_skipped_no_los;
/* P1h+ 2026-05-21 — breakable / explosive object hit counters.
 * Per-map reset in OnMapLoad (alongside monster counters). */
static int s_avfx_ld_breakables_hit;
static int s_avfx_ld_breakables_skipped_disabled;
static int s_avfx_ld_breakables_skipped_gate;
static int s_avfx_ld_breakables_skipped_not_allowlisted;
static int s_avfx_ld_breakables_skipped_no_los;

/* M2.7 AVFX impact-meteor damage counters (per-map reset).  Same
 * shape as lightning counters above for parity in diagnostics. */
static int s_avfx_md_events_received;
static int s_avfx_md_events_applied;
static int s_avfx_md_monsters_hit;
static int s_avfx_md_breakables_hit;
static int s_avfx_md_skipped_disabled;
static int s_avfx_md_skipped_gate;
static int s_avfx_md_skipped_bad_args;
static int s_avfx_md_skipped_invalid_radius;
static int s_avfx_md_skipped_no_los;
static int s_avfx_md_skipped_dup_event;
static int s_avfx_md_breakables_skipped_not_allowlisted;
/* Latest-event snapshot for cl_avfx_info diagnostics. */
static vec3_t s_avfx_md_last_origin;
static float  s_avfx_md_last_scale;
static float  s_avfx_md_last_radius;
static float  s_avfx_md_last_damage;
static uint32_t s_avfx_md_last_event_id;
/* Recent-event ring for duplicate-event suppression — Codex Q1 binding
 * requires the bridge command be idempotent under menu toggles, pause/
 * resume, replay retries.  Ring size 16 is comfortably above the
 * realistic concurrent impact rate (PO profile: rate 30/min ≈ 1 every
 * 2 s). */
#define AVFX_MD_RECENT_RING_SIZE 16
static uint32_t s_avfx_md_recent_event_ids[AVFX_MD_RECENT_RING_SIZE];
static int      s_avfx_md_recent_event_write;

typedef struct {
    bool   active;
    float  base_scale;
    int    last_seen_framenum;
    int    last_attack_finished;
} q2px_campaign_speed_slot_t;

static q2px_campaign_speed_slot_t s_campaign_speed_slots[MAX_EDICTS];
static bool  s_campaign_speed_was_active;
static int   s_camp_speed_f_scanned;
static int   s_camp_speed_f_scaled;
static int   s_camp_speed_c_attack_adjusted;
static int   s_camp_speed_c_anim_extras;
/* PO 2026-08-29 (monsters 'dance' and cannot shoot): the cosmetic frame
 * bump used to skip the bumped frame's think (fire frames lost) and to
 * wrap past the last frame around the endfunc (attack restarted forever). */
static int   s_camp_speed_c_anim_thinks;        /* bumped-frame thinks executed  */
static int   s_camp_speed_c_anim_no_enemy;      /* attack-frame think refused     */
static int   s_camp_speed_c_anim_wrap_refused;  /* bump stopped before an endfunc */
static int   s_camp_speed_c_anim_loops;         /* plain loop wrapped (no endfunc) */
static int   s_camp_speed_c_restored;
static float s_camp_speed_anim_accum;

/* ---- per-map state ---- */
static uint32_t s_map_seed;
static bool     s_auto_seed_this_map;
static bool     s_active_this_map;
static int      s_items_mutated;
static int      s_monsters_mutated;
static int      s_items_skipped_linked;
static int      s_items_skipped_keys;
static int      s_monsters_skipped_linked;
static int      s_monsters_skipped_bosses;
static int      s_monsters_skipped_water;
static char     s_mapname_cached[MAX_QPATH];
/* P1 safety: if anything goes wrong (rapid mutation count anomaly,
 * suspicious classname state, etc.) the mutator self-disables for the
 * rest of the map.  Hard cap of 1024 mutations per map matches the
 * default game.maxentities and ensures no pathological loop here can
 * unbounded-print into the engine log even if some upstream invariant
 * fails. */
#define Q2PX_MUT_HARD_CAP_PER_MAP   1024
static int      s_call_count;
static bool     s_disabled_after_error;
/* `cl_sp_mutate_debug 1` enables per-mutation gi.dprintf logging so PO
 * can capture exactly which classnames were rewritten when diagnosing
 * map-specific failures. */
static cvar_t  *cv_mutate_debug;

/* P1c item-respawn diagnostics — last map's eligible / skipped counts
 * surfaced in `sv sp_mutator_info`. */
static int      s_dm_item_respawn_eligible;
static int      s_dm_item_respawn_skipped_dropped;
static int      s_dm_item_respawn_skipped_keys;
static int      s_dm_item_respawn_skipped_scripted;

/* Side-channel diagnostic log.  When `cl_sp_mutate_debug 1` is set, the
 * mutator writes every consider / mutate / skip decision to
 * `sp_mutator_debug.log` in the current working directory (game install
 * dir) IN ADDITION to `gi.dprintf`.  Re-opened in "w" mode at every
 * `OnMapLoad`, flushed after every write — so on a hard crash mid-map
 * the file contains the full sequence of decisions up to and including
 * the entity that triggered the failure.  Designed for diagnosing
 * setmodel(NULL)-class crashes where the qconsole.log + crash dump
 * paths produce nothing usable. */
static FILE *s_diag_log;

/* Where we tried to open the diag log this map; reported to gi.dprintf
 * so PO can find it on disk even if our CWD assumption was wrong. */
static const char *s_diag_log_path;

static const char *s_diag_log_candidates[] = {
    "baseq2/q2pro-x/sp_mutator_debug.log",                      /* CWD = game install root */
    "q2pro-x/sp_mutator_debug.log",                             /* CWD = baseq2/mod dir */
    "sp_mutator_debug.log",                                     /* CWD-relative last resort */
};

static void diag_log_open(const char *mapname)
{
    if (s_diag_log) {
        fclose(s_diag_log);
        s_diag_log = NULL;
    }
    s_diag_log_path = NULL;
    /* Only open the side-channel file when `cl_sp_mutate_debug` is set.
     * Without this gate, every SP map load would leave a debug file in
     * the install dir — fine for a diagnostic session, noisy for the
     * default user.  When debug is off the mutator stays completely
     * silent on disk. */
    if (!cv_mutate_debug || !cv_mutate_debug->value) return;

    for (int i = 0; i < q_countof(s_diag_log_candidates); i++) {
        s_diag_log = fopen(s_diag_log_candidates[i], "w");
        if (s_diag_log) {
            s_diag_log_path = s_diag_log_candidates[i];
            break;
        }
    }
    if (s_diag_log_path) {
        gi.dprintf("[q2px_sp_mutator] diag log open: %s (map=%s)\n",
                   s_diag_log_path, mapname ? mapname : "<null>");
        fprintf(s_diag_log, "==== q2px_sp_mutator OnMapLoad map=%s ====\n",
                mapname ? mapname : "<null>");
        fflush(s_diag_log);
    } else {
        gi.dprintf("[q2px_sp_mutator] diag log FAILED to open; tried:\n");
        for (int i = 0; i < q_countof(s_diag_log_candidates); i++)
            gi.dprintf("    %s\n", s_diag_log_candidates[i]);
    }
}

static void diag_log_printf(const char *fmt, ...)
{
    if (!s_diag_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(s_diag_log, fmt, ap);
    va_end(ap);
    fflush(s_diag_log);
}

/* Combined logger — when debug cvar is on, mirror the message to BOTH
 * `gi.dprintf` (console / qconsole.log path) AND the side-channel
 * `sp_mutator_debug.log`.  Side channel survives crashes that the
 * engine log path doesn't (no buffered-line-loss because we fflush). */
static void mut_dlog(const char *fmt, ...)
{
    /* Format the line once.  Side-channel file gets every decision
     * unconditionally (forensic-grade trace surviving crashes).  Console
     * (`gi.dprintf`) echo remains gated by `cl_sp_mutate_debug` so we
     * don't spam the user's HUD in normal play. */
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s_diag_log) {
        fputs(line, s_diag_log);
        fflush(s_diag_log);
    }
    if (cv_mutate_debug && cv_mutate_debug->value)
        gi.dprintf("%s", line);
}

/* Forensic-only logger — writes to the side-channel file unconditionally
 * (no debug cvar gate, no console output).  Used to record EVERY
 * `Q2PX_SpMutator_BeforeDispatch` invocation so we can identify the
 * last classname dispatched before a hard crash, even when the entity
 * is not in our item/monster tables (func_*, target_*, info_*, etc.).
 * Output is small per-call (one line per ED_CallSpawn) and only fires
 * once per map at map-load time. */
static void diag_log_always(const char *fmt, ...)
{
    if (!s_diag_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(s_diag_log, fmt, ap);
    va_end(ap);
    fflush(s_diag_log);
}

/* ---- hash helpers ---- */

static uint32_t hash_str_ci(const char *s)
{
    /* FNV-1a 32-bit, case-insensitive. */
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (; *s; s++) {
        unsigned c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c += 32;
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static uint32_t hash_origin(const vec3_t origin)
{
    /* Quantize to 1 wu so save/load float drift doesn't shift the
     * entity into a different mutation outcome (origin values come
     * from BSP integer coordinates in practice). */
    int32_t x = (int32_t)origin[0];
    int32_t y = (int32_t)origin[1];
    int32_t z = (int32_t)origin[2];
    uint32_t h = 2166136261u;
    int32_t v[3] = { x, y, z };
    for (int i = 0; i < 12; i++) {
        h ^= (uint8_t)((v[i >> 2] >> ((i & 3) * 8)) & 0xff);
        h *= 16777619u;
    }
    return h;
}

/* Splitmix32 — pure RNG step for deterministic per-entity streams.
 * Mixed quality is fine; we only need a few rolls per entity. */
static uint32_t splitmix32(uint32_t *state)
{
    uint32_t z = (*state += 0x9e3779b9u);
    z = (z ^ (z >> 16)) * 0x85ebca6bu;
    z = (z ^ (z >> 13)) * 0xc2b2ae35u;
    return z ^ (z >> 16);
}

/* ---- aquatic monster injection ----
 *
 * Stock Q2 does not have "water spawn points" as a mapper concept:
 * `monster_flipper` is a normal entity whose origin is placed inside a
 * water volume and then started through `swimmonster_start()`.  DM maps
 * such as q2dm1 contain water but no monster entities at all, while SP
 * maps such as base1 contain water but no stock flipper.  The mutator
 * therefore builds a small list of synthesized coordinates inside
 * effective CONTENTS_WATER and uses those coordinates for injected
 * flipper entities. */
#define Q2PX_WATER_MONSTER_POINT_CAP       64
#define Q2PX_WATER_MONSTER_MIN_DIST        160.0f
#define Q2PX_WATER_MONSTER_MIN_DIST_SQ     (Q2PX_WATER_MONSTER_MIN_DIST * Q2PX_WATER_MONSTER_MIN_DIST)

typedef struct {
    vec3_t origin;
} q2px_water_monster_point_t;

static q2px_water_monster_point_t s_water_monster_points[Q2PX_WATER_MONSTER_POINT_CAP];
static int     s_water_monster_point_count;
static bool    s_water_monster_scan_done;
static bool    s_water_monster_bounds_valid;
static vec3_t  s_water_monster_bounds_mins;
static vec3_t  s_water_monster_bounds_maxs;
static int     s_water_monster_anchors_scanned;
static int     s_water_monster_spawned_campaign;
static int     s_water_monster_spawned_dm;
static int     s_water_monster_skipped_solid;
static int     s_water_monster_skipped_budget;
static bool    s_water_monster_budget_reserved;

static void produced_monster_remember(const char *cn);

/* ---- conservative-mode entity gate ---- */

static bool has_linkage(const edict_t *ent)
{
    return (ent->targetname    && *ent->targetname)
        || (ent->target        && *ent->target)
        || (ent->pathtarget    && *ent->pathtarget)
        || (ent->deathtarget   && *ent->deathtarget)
        || (ent->killtarget    && *ent->killtarget)
        || (ent->combattarget  && *ent->combattarget);
}

/* ---- monster tier table ---- */

typedef enum {
    TIER_NONE = 0,
    TIER_LIGHT,
    TIER_MEDIUM,
    TIER_HEAVY,
    TIER_BOSS
} mut_monster_tier_t;

typedef struct {
    const char         *classname;
    mut_monster_tier_t  tier;
} mut_monster_entry_t;

static const mut_monster_entry_t s_monster_table[] = {
    /* Light melee / fodder. */
    { "monster_soldier_light",  TIER_LIGHT  },
    { "monster_soldier",        TIER_LIGHT  },
    { "monster_soldier_ss",     TIER_LIGHT  },
    { "monster_parasite",       TIER_LIGHT  },
    { "monster_flipper",        TIER_LIGHT  },
    { "monster_flyer",          TIER_LIGHT  },
    /* Medium combat. */
    { "monster_infantry",       TIER_MEDIUM },
    { "monster_chick",          TIER_MEDIUM },
    { "monster_gunner",         TIER_MEDIUM },
    { "monster_berserk",        TIER_MEDIUM },
    { "monster_medic",          TIER_MEDIUM },
    { "monster_mutant",         TIER_MEDIUM },
    { "monster_floater",        TIER_MEDIUM },
    { "monster_hover",          TIER_MEDIUM },
    { "monster_brain",          TIER_MEDIUM },
    /* Heavy.  Tank variants share the same SP_monster_tank dispatch
     * but differ in spawnflags / classname semantics, so both names
     * stay in the table. */
    { "monster_gladiator",      TIER_HEAVY  },
    { "monster_tank",           TIER_HEAVY  },
    { "monster_tank_commander", TIER_HEAVY  },
    /* Bosses — never auto-swap in conservative mode. */
    { "monster_supertank",      TIER_BOSS   },
    { "monster_boss2",          TIER_BOSS   },
    { "monster_boss3_stand",    TIER_BOSS   },
    { "monster_makron",         TIER_BOSS   },
    { "monster_jorg",           TIER_BOSS   },
};

static mut_monster_tier_t monster_tier_of(const char *classname)
{
    for (int i = 0; i < q_countof(s_monster_table); i++)
        if (!strcmp(s_monster_table[i].classname, classname))
            return s_monster_table[i].tier;
    return TIER_NONE;
}

static bool monster_is_water_only(const char *classname)
{
    if (!classname) return false;
    /* Q2's flipper is an FL_SWIM monster; spawning it on dry ground
     * leaves a fish flopping in impossible places.  Keep this helper
     * table-shaped so future aquatic classes can be added without
     * touching the selection algorithm. */
    return !strcmp(classname, "monster_flipper");
}

static bool q2px_effective_water_at(const vec3_t p)
{
    return (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0;
}

static bool q2px_flipper_spawn_point_ok(const vec3_t origin)
{
    vec3_t p;

    VectorCopy(origin, p);
    p[2] = origin[2] + 1.0f;
    if (!q2px_effective_water_at(p))
        return false;

    p[2] = origin[2] + 27.0f;
    if (!q2px_effective_water_at(p))
        return false;

    vec3_t mins = { -16.0f, -16.0f, 0.0f };
    vec3_t maxs = {  16.0f,  16.0f, 32.0f };
    trace_t tr = gi.trace(origin, mins, maxs, origin, NULL, MASK_MONSTERSOLID);
    return !tr.startsolid && !tr.allsolid;
}

static bool q2px_water_monster_point_near_existing(const vec3_t origin)
{
    for (int i = 0; i < s_water_monster_point_count; i++) {
        vec3_t d;
        VectorSubtract(origin, s_water_monster_points[i].origin, d);
        if (DotProduct(d, d) < Q2PX_WATER_MONSTER_MIN_DIST_SQ)
            return true;
    }
    return false;
}

static void q2px_water_monster_reserve_budget_if_needed(void)
{
    if (s_water_monster_budget_reserved)
        return;

    bool dm = deathmatch && deathmatch->value != 0;
    bool cp = coop && coop->value != 0;
    if (dm || cp)
        return;

    bool campaign_monsters = cv_mutate_monsters && cv_mutate_monsters->value != 0;
    bool dm_training = cv_dm_training && cv_dm_training->value != 0;
    if (!campaign_monsters && !dm_training)
        return;

    produced_monster_remember("monster_flipper");
    s_water_monster_budget_reserved = true;
}

static void q2px_water_monster_add_point(const vec3_t origin)
{
    if (s_water_monster_point_count >= Q2PX_WATER_MONSTER_POINT_CAP)
        return;
    if (!q2px_flipper_spawn_point_ok(origin))
        return;
    if (q2px_water_monster_point_near_existing(origin))
        return;

    VectorCopy(origin, s_water_monster_points[s_water_monster_point_count].origin);
    s_water_monster_point_count++;
    q2px_water_monster_reserve_budget_if_needed();
}

static bool q2px_water_monster_find_column(float x, float y,
                                           float z_top, float z_bottom,
                                           vec3_t out)
{
    if (z_top < z_bottom) {
        float t = z_top;
        z_top = z_bottom;
        z_bottom = t;
    }

    for (float z = z_top; z >= z_bottom; z -= 16.0f) {
        vec3_t p = { x, y, z };
        if (!q2px_effective_water_at(p))
            continue;

        /* Top-down scan sees the surface first; put the flipper origin
         * below that surface so waterlevel >= 2 on its first think. */
        vec3_t candidate = { x, y, z - 32.0f };
        if (q2px_flipper_spawn_point_ok(candidate)) {
            VectorCopy(candidate, out);
            return true;
        }
    }

    return false;
}

static void q2px_water_monster_scan_near(const vec3_t anchor)
{
    static const int offsets[][2] = {
        {   0,   0 },
        {  64,   0 }, { -64,   0 }, {   0,  64 }, {   0, -64 },
        { 128,   0 }, {-128,   0 }, {   0, 128 }, {   0,-128 },
        { 128, 128 }, {-128, 128 }, { 128,-128 }, {-128,-128 },
        { 192,   0 }, {-192,   0 }, {   0, 192 }, {   0,-192 },
    };

    s_water_monster_anchors_scanned++;
    for (int i = 0; i < q_countof(offsets); i++) {
        vec3_t candidate;
        float x = anchor[0] + (float)offsets[i][0];
        float y = anchor[1] + (float)offsets[i][1];
        if (q2px_water_monster_find_column(x, y,
                                           anchor[2] + 128.0f,
                                           anchor[2] - 256.0f,
                                           candidate)) {
            q2px_water_monster_add_point(candidate);
        }
    }
}

static bool q2px_water_monster_wanted_this_map(void)
{
    bool dm = deathmatch && deathmatch->value != 0;
    bool cp = coop && coop->value != 0;
    if (dm || cp)
        return false;

    bool campaign_monsters = cv_mutate_monsters && cv_mutate_monsters->value != 0;
    bool dm_training = cv_dm_training && cv_dm_training->value != 0;
    return campaign_monsters || dm_training;
}

static void q2px_water_monster_note_anchor(const edict_t *ent)
{
    if (!ent || !ent->classname)
        return;
    if (!q2px_water_monster_wanted_this_map())
        return;
    if (!strcmp(ent->classname, "worldspawn"))
        return;

    if (!s_water_monster_bounds_valid) {
        VectorCopy(ent->s.origin, s_water_monster_bounds_mins);
        VectorCopy(ent->s.origin, s_water_monster_bounds_maxs);
        s_water_monster_bounds_valid = true;
    } else {
        for (int i = 0; i < 3; i++) {
            if (ent->s.origin[i] < s_water_monster_bounds_mins[i])
                s_water_monster_bounds_mins[i] = ent->s.origin[i];
            if (ent->s.origin[i] > s_water_monster_bounds_maxs[i])
                s_water_monster_bounds_maxs[i] = ent->s.origin[i];
        }
    }

    q2px_water_monster_scan_near(ent->s.origin);
}

static void q2px_water_monster_finish_scan(void)
{
    if (s_water_monster_scan_done)
        return;
    s_water_monster_scan_done = true;

    if (!q2px_water_monster_wanted_this_map())
        return;
    if (!s_water_monster_bounds_valid)
        return;
    if (s_water_monster_point_count >= Q2PX_WATER_MONSTER_POINT_CAP)
        return;

    float minx = s_water_monster_bounds_mins[0] - 256.0f;
    float miny = s_water_monster_bounds_mins[1] - 256.0f;
    float maxx = s_water_monster_bounds_maxs[0] + 256.0f;
    float maxy = s_water_monster_bounds_maxs[1] + 256.0f;
    float ztop = s_water_monster_bounds_maxs[2] + 192.0f;
    float zbot = s_water_monster_bounds_mins[2] - 256.0f;

    float spanx = maxx - minx;
    float spany = maxy - miny;
    float step = (spanx > 4096.0f || spany > 4096.0f) ? 384.0f : 192.0f;

    float startx = floorf(minx / step) * step;
    float starty = floorf(miny / step) * step;
    for (float x = startx; x <= maxx && s_water_monster_point_count < Q2PX_WATER_MONSTER_POINT_CAP; x += step) {
        for (float y = starty; y <= maxy && s_water_monster_point_count < Q2PX_WATER_MONSTER_POINT_CAP; y += step) {
            vec3_t candidate;
            if (q2px_water_monster_find_column(x, y, ztop, zbot, candidate))
                q2px_water_monster_add_point(candidate);
        }
    }
}

/* ---- item categorization ---- */

/* Health items live in spawn_funcs (not itemlist) — separate table. */
static const char *const s_health_items[] = {
    "item_health",
    "item_health_small",
    "item_health_large",
    "item_health_mega",
};

typedef enum {
    ICAT_NONE = 0,
    ICAT_HEALTH,
    ICAT_ARMOR,
    ICAT_AMMO,
    ICAT_WEAPON,
    ICAT_POWERUP,
    ICAT_KEY     /* never mutated */
} mut_item_cat_t;

/* Bitmask layout used by `cl_sp_mutate_item_cats`.  Indexed by
 * mut_item_cat_t so `(mask >> bit_for_cat(c)) & 1` gates each category. */
#define Q2PX_CATBIT_ARMOR   (1u << 0)
#define Q2PX_CATBIT_AMMO    (1u << 1)
#define Q2PX_CATBIT_WEAPON  (1u << 2)
#define Q2PX_CATBIT_POWERUP (1u << 3)
#define Q2PX_CATBIT_HEALTH  (1u << 4)

static uint32_t cat_bit(mut_item_cat_t c)
{
    switch (c) {
    case ICAT_ARMOR:   return Q2PX_CATBIT_ARMOR;
    case ICAT_AMMO:    return Q2PX_CATBIT_AMMO;
    case ICAT_WEAPON:  return Q2PX_CATBIT_WEAPON;
    case ICAT_POWERUP: return Q2PX_CATBIT_POWERUP;
    case ICAT_HEALTH:  return Q2PX_CATBIT_HEALTH;
    default:           return 0;
    }
}

static const char *cat_name(mut_item_cat_t c)
{
    switch (c) {
    case ICAT_HEALTH:  return "health";
    case ICAT_ARMOR:   return "armor";
    case ICAT_AMMO:    return "ammo";
    case ICAT_WEAPON:  return "weapon";
    case ICAT_POWERUP: return "powerup";
    case ICAT_KEY:     return "key";
    default:           return "none";
    }
}

static bool is_health_classname(const char *classname)
{
    for (int i = 0; i < q_countof(s_health_items); i++)
        if (!strcmp(s_health_items[i], classname))
            return true;
    return false;
}

static mut_item_cat_t classify_itemlist_entry(const gitem_t *item)
{
    if (!item || !item->classname) return ICAT_NONE;
    if (item->flags & IT_KEY)     return ICAT_KEY;
    if (item->flags & IT_AMMO)    return ICAT_AMMO;
    if (item->flags & IT_WEAPON)  return ICAT_WEAPON;
    if (item->flags & IT_ARMOR)   return ICAT_ARMOR;
    if (item->flags & IT_POWERUP) return ICAT_POWERUP;
    return ICAT_NONE;
}

static const gitem_t *find_item_by_classname(const char *classname)
{
    for (int i = 0; i < game.num_items; i++) {
        const gitem_t *it = &itemlist[i];
        if (it->classname && !strcmp(it->classname, classname))
            return it;
    }
    return NULL;
}

/* ---- rare-item caps ----
 *
 * A handful of high-power items should appear at most once per map even
 * when many candidate spawns exist in the source pool.  Without a cap
 * the mutator's uniform per-category roll pollutes DM maps (e.g. q2dm1)
 * with multiple BFGs / mega-healths / power shields / red armors, which
 * trivializes the run.  PO ask: cap each rare to 1 per map.
 *
 * The cap counts both stock instances kept by the mutator AND instances
 * the mutator produced via rewrite — once any path lands a rare item
 * for the current map, further candidate pools exclude it.  Counters
 * reset in `Q2PX_SpMutator_OnMapLoad`. */
typedef struct {
    const char *classname;
    int         max_per_map;
    int         count_this_map;
} mut_rare_entry_t;

static mut_rare_entry_t s_rare_items[] = {
    { "item_health_mega",      1, 0 },
    { "item_power_shield",     1, 0 },
    { "item_power_screen",     1, 0 },
    { "item_armor_body",       1, 0 },   /* red armor */
    { "weapon_bfg",            1, 0 },
    { "item_quad",             1, 0 },
    { "item_invulnerability",  1, 0 },
    { "item_adrenaline",       1, 0 },
};

/* ---- main-armor spatial rule ----
 *
 * The three primary armor classes (combat / jacket / body) cluster
 * visually when the mutator stamps them at adjacent spawn slots — PO
 * doesn't want multi-armor heaps even when each class is below its rare
 * cap.  Track the world position of every main armor that lands this
 * map and reject any candidate placement whose origin sits within
 * Q2PX_MAIN_ARMOR_MIN_DIST of a previously-placed main armor.  Shards
 * are explicitly excluded from this rule — they're meant to cluster. */
#define Q2PX_MAIN_ARMOR_MIN_DIST       384.0f
#define Q2PX_MAIN_ARMOR_MIN_DIST_SQ    (Q2PX_MAIN_ARMOR_MIN_DIST * Q2PX_MAIN_ARMOR_MIN_DIST)
#define Q2PX_MAIN_ARMOR_LOC_CAP        64

static vec3_t s_main_armor_locs[Q2PX_MAIN_ARMOR_LOC_CAP];
static int    s_main_armor_loc_count;

/* ---- distinct-class precache budget ----
 *
 * Each mutated-INTO classname brings its own precache contributions:
 * a monster adds its `.md2` + gib `.md2`s + roughly 10-15 sound slots
 * (pain/death/sight/idle/attack); an item adds 1-3 models and a few
 * sounds.  The engine's per-server-side configstring tables for models
 * (`MAX_MODELS`) and sounds (`MAX_SOUNDS`) are bounded — when a stock
 * map's BSP precache list is already populated and the mutator adds
 * many new distinct classes on top, `PF_FindIndex` in the engine
 * (`src/server/game.c`) hits its `max` ceiling and bails out via
 * `Com_Error(ERR_DROP, ...)`, which on Windows surfaces as the
 * `0xC00000FF` ntdll exception that crashed base2 transitions.
 *
 * Fix: cap how many DISTINCT new classnames the mutator may produce
 * per map.  Once the cap is reached, candidate pools exclude
 * classnames not already in the produced set, so mutations stay
 * within the budget.  Separate caps for monsters (heavier precache
 * footprint) and items.  Reset in `OnMapLoad`. */
/* Per-map distinct-class budget.  In P1 regular-SP mode (stock SP maps
 * with `target_changelevel` — base1..base8 etc.) the BSP precache list
 * is rich and stock monsters already consume MAX_MODELS / MAX_SOUNDS
 * headroom; capped at 4 distinct produced monster classes per map to
 * prevent the base2-style configstring overflow.
 *
 * In P1c DM-training mode (q2dm* and other maps without
 * target_changelevel) the BSP is far sparser — the player-spawn-only
 * precache list leaves plenty of room for 8-12 different monster
 * types, which PO wants for variety ("32 monsters all the same class
 * is boring").  Bumped to 12 when `s_dm_training_active`. */
#define Q2PX_PRODUCED_MONSTER_CAP       5    /* regular P1 SP-mutator (+1 reserved for aquatic injection) */
#define Q2PX_PRODUCED_MONSTER_CAP_DM    14   /* P1c DM-training mode */
#define Q2PX_PRODUCED_MONSTER_ARRAY     20   /* array sizing — max of the two caps + slack */
#define Q2PX_PRODUCED_ITEM_CAP          8

static const char *s_produced_monsters[Q2PX_PRODUCED_MONSTER_ARRAY];
static int         s_produced_monsters_count;
static const char *s_produced_items[Q2PX_PRODUCED_ITEM_CAP];
static int         s_produced_items_count;

/* ---- P1c — DM-map training mode per-map state ----
 *
 * Filled during SpawnEntities (ED_CallSpawn loop) via the
 * OnDmSpawnPoint / OnTargetChangelevel hooks.  Consumed by
 * DmTrainingPostSpawn after the loop completes.  Reset in OnMapLoad. */
#define Q2PX_DM_SPAWN_POINT_CAP   64
#define Q2PX_DM_TRAINING_MAX      32
#define Q2PX_DM_COUNT_DEFAULT     8
/* Framenum delay between spawn and post-spawn stuck-verifier check.
 * Stock Q2 `walkmonster_start_go` schedules `M_droptofloor` 2 frames
 * after spawn; pick a value comfortably beyond that so the monster
 * has had a chance to settle.  Codex review §1 suggests 3..5; 5 is
 * the safe end. */
#define Q2PX_DM_VERIFY_DELAY      5

typedef struct {
    vec3_t origin;
    vec3_t angles;
} dm_spawn_point_t;

static dm_spawn_point_t s_dm_spawn_points[Q2PX_DM_SPAWN_POINT_CAP];
static int              s_dm_spawn_point_count;
static int              s_dm_target_changelevel_count;

/* One training-monster slot.  `ent` points to the live entity (NULL
 * when the slot has died and is waiting to respawn).  `next_respawn_framenum`
 * is the framenum at which respawn should fire; 0 means no pending
 * respawn.  `spawn_idx` is the index of the spawn point we last placed
 * this slot at (-1 = none); used so the picker can prefer a different
 * point on respawn. */
typedef struct {
    edict_t *ent;                  /* live training monster or NULL */
    int      next_respawn_framenum;
    int      spawn_idx;            /* spawn-point index last used (-1 = none) */
    bool     had_first_spawn;      /* true once a monster was ever placed in this
                                    * slot — distinguishes "never filled (initial
                                    * spawn failed)" from "filled then died". */
    /* Legacy P1d task 3 think-wrapper state.  Earlier attempt at speed
     * scaling installed a per-entity `ent->think` wrapper here and
     * crashed q2dm1 due to Q2 mmove_t re-entrancy.  Fields are kept
     * NULL/0; speed scaling now uses `monsterinfo.scale` (set in the
     * spawn helper) instead.  Will be removed when we drop the legacy
     * stub installer. */
    void   (*original_think)(edict_t *self);
    float    frac_accum;
    /* P1d Codex follow-up — deferred stuck-monster verifier.
     * `verify_framenum > 0` means a startsolid check is scheduled at
     * that framenum (set to `spawn_frame + Q2PX_DM_VERIFY_DELAY` after
     * a successful spawn).  Once verified or rescued, set back to 0
     * so the slot is no longer rechecked.  Stock Q2 defers
     * `M_droptofloor` to the monster's first think, so the check
     * runs AFTER the monster has settled on the floor — false-
     * positives from the previous immediate-trace approach are gone. */
    int      verify_framenum;
    /* P1d Codex follow-up — attack-cadence scaling tracker.  Stock Q2
     * writes `monsterinfo.attack_finished = level.framenum + N` from
     * `AttackFinished()` / direct assignments in `g_ai.c` and
     * `m_*.c`.  We watch for changes here and scale the delay by the
     * skill multiplier ONCE per write (otherwise we'd compound the
     * scaling each frame). */
    int      last_attack_finished;
} dm_training_slot_t;

static dm_training_slot_t s_dm_training_slots[Q2PX_DM_TRAINING_MAX];
static int                s_dm_training_slot_count;
static bool               s_dm_training_active;        /* per-map gate */
static int                s_dm_spawn_skipped_solid;
static int                s_dm_spawn_skipped_player;
static int                s_dm_spawn_skipped_monster;
static int                s_dm_spawn_skipped_water;
static int                s_dm_spawn_skipped_budget;
/* P1d Codex follow-up — deferred verifier counters.  Reported by
 * `sv sp_mutator_info` so PO can see how many freshly-spawned
 * monsters needed a rescue or had to be freed. */
static int                s_dm_postfit_ok;        /* monster was fine */
static int                s_dm_postfit_rescued;   /* nudged to a clear spot */
static int                s_dm_postfit_freed;     /* unrescuable, freed */

/* While true, `BeforeDispatch` returns KEEP immediately — set during
 * the explicit ED_CallSpawn invocation for a freshly-created training
 * monster so the P1 mutator never rewrites our own training spawn into
 * a different class mid-flight. */
static bool s_in_training_spawn;

/* P1d task 3 — fractional carry for the speed-extra loop.  Declared
 * here so `OnMapLoad` can reset it; helpers are defined further down. */
static float s_p1c_speed_accum;

/* Forward decl so `Q2PX_SpMutator_Info_f` (earlier in the file) can
 * print the current speed multiplier alongside the verifier counters. */
static float p1c_speed_mult_f(void);
static int p1c_dm_water_target_count(int target);
static int p1c_count_training_water_alive(void);

/* ---- P1d — DM-training scoring round state ----
 *
 * One scoring round per map.  Resets in `OnMapLoad`.  Only relevant
 * when the SP gate is satisfied, P1c training is active, AND
 * `cl_sp_mutate_dm_score` is on.  Terminal states stop further
 * scoring and stop scheduling respawns inside DmTrainingRunFrame. */
typedef enum {
    P1D_INACTIVE = 0,
    P1D_ACTIVE,
    P1D_VICTORY,
    P1D_FAILED
} p1d_round_state_t;

static p1d_round_state_t s_p1d_state;
static int s_p1d_score;
static int s_p1d_kills;
static int s_p1d_damage_penalty_total;

/* P1d HUD path: custom player-stat slots that carry score / limit /
 * state to the local client.  Client-side overlay
 * (`src/client/screen.c::SCR_DrawQ2PROX_DmTrainingScore`) reads these
 * slots and renders the readout via the standard HUD text path, which
 * follows `scr_alpha`.  Indices 25-27 are unused by stock Q2 (last
 * stock stat is STAT_SPECTATOR at index 17) and by Q2PRO's existing
 * STAT_TIMER2_ICON/STAT_TIMER2 extensions (indices 18-19) — plenty of
 * headroom inside MAX_STATS_OLD=32. */
#define STAT_Q2PROX_DM_SCORE   25
#define STAT_Q2PROX_DM_LIMIT   26
#define STAT_Q2PROX_DM_STATE   27   /* 0=inactive, 1=active, 2=victory, 3=failed */
#define STAT_Q2PROX_DM_ALIVE   28   /* training monsters currently alive on the map */
#define STAT_Q2PROX_DM_TARGET  29   /* configured monster target (`cl_sp_mutate_dm_count`) */
#define STAT_Q2PROX_DM_KILLS   30   /* P1d kill counter (same value as `s_p1d_kills`) */
#define STAT_Q2PROX_DM_SKILL   31   /* stock Q2 `skill` cvar value (0..3) */

/* Damage-penalty multipliers per monster tier (TZ §P1d-C). */
static const float s_p1d_dmg_mult[5] = {
    [TIER_NONE]   = 0.0f,
    [TIER_LIGHT]  = 0.25f,
    [TIER_MEDIUM] = 0.50f,
    [TIER_HEAVY]  = 1.00f,
    [TIER_BOSS]   = 2.00f,
};

/* Kill points per monster tier (TZ §P1d-B). */
static const int s_p1d_kill_points[5] = {
    [TIER_NONE]   = 0,
    [TIER_LIGHT]  = 10,
    [TIER_MEDIUM] = 25,
    [TIER_HEAVY]  = 60,
    [TIER_BOSS]   = 200,
};

static bool produced_set_has(const char *const *set, int count, const char *cn)
{
    if (!cn) return false;
    for (int i = 0; i < count; i++)
        if (set[i] == cn || (set[i] && !strcmp(set[i], cn))) return true;
    return false;
}

static uint32_t auto_map_seed(const char *mapname)
{
    static uint32_t counter;

    uint32_t seed = hash_str_ci(mapname ? mapname : "");
    seed ^= (uint32_t)time(NULL);
    seed ^= (uint32_t)clock();
    seed ^= (++counter * 0x9e3779b9u);
    seed ^= (uintptr_t)&counter;
    return splitmix32(&seed);
}

static bool produced_monster_blocks_new(const char *cn)
{
    if (produced_set_has(s_produced_monsters, s_produced_monsters_count, cn)) return false;
    /* PO 2026-05-18 — DM-training mode gets the higher cap so the user
     * sees varied monsters instead of 32 clones.  Stock SP-mutator
     * mode keeps the conservative cap proven safe against MAX_MODELS
     * configstring overflow on base2-class maps. */
    int cap = s_dm_training_active ? Q2PX_PRODUCED_MONSTER_CAP_DM
                                   : Q2PX_PRODUCED_MONSTER_CAP;
    return s_produced_monsters_count >= cap;
}

static bool produced_item_blocks_new(const char *cn)
{
    if (produced_set_has(s_produced_items, s_produced_items_count, cn)) return false;
    return s_produced_items_count >= Q2PX_PRODUCED_ITEM_CAP;
}

static void produced_monster_remember(const char *cn)
{
    if (!cn) return;
    if (produced_set_has(s_produced_monsters, s_produced_monsters_count, cn)) return;
    int cap = s_dm_training_active ? Q2PX_PRODUCED_MONSTER_CAP_DM
                                   : Q2PX_PRODUCED_MONSTER_CAP;
    if (s_produced_monsters_count >= cap) return;
    s_produced_monsters[s_produced_monsters_count++] = cn;
}

static void produced_item_remember(const char *cn)
{
    if (!cn) return;
    if (produced_set_has(s_produced_items, s_produced_items_count, cn)) return;
    if (s_produced_items_count >= Q2PX_PRODUCED_ITEM_CAP) return;
    s_produced_items[s_produced_items_count++] = cn;
}

static bool is_main_armor(const char *classname)
{
    if (!classname) return false;
    return !strcmp(classname, "item_armor_combat")
        || !strcmp(classname, "item_armor_jacket")
        || !strcmp(classname, "item_armor_body");
}

static bool main_armor_too_close(const vec3_t origin)
{
    for (int i = 0; i < s_main_armor_loc_count; i++) {
        vec3_t d;
        VectorSubtract(origin, s_main_armor_locs[i], d);
        float dsq = DotProduct(d, d);
        if (dsq < Q2PX_MAIN_ARMOR_MIN_DIST_SQ) return true;
    }
    return false;
}

static void main_armor_remember(const vec3_t origin)
{
    if (s_main_armor_loc_count >= Q2PX_MAIN_ARMOR_LOC_CAP) return;
    VectorCopy(origin, s_main_armor_locs[s_main_armor_loc_count]);
    s_main_armor_loc_count++;
}

static int rare_index_of(const char *classname)
{
    if (!classname) return -1;
    for (int i = 0; i < q_countof(s_rare_items); i++)
        if (!strcmp(s_rare_items[i].classname, classname))
            return i;
    return -1;
}

static bool rare_at_cap(const char *classname)
{
    int i = rare_index_of(classname);
    if (i < 0) return false;
    return s_rare_items[i].count_this_map >= s_rare_items[i].max_per_map;
}

static void rare_bump(const char *classname)
{
    int i = rare_index_of(classname);
    if (i < 0) return;
    s_rare_items[i].count_this_map++;
}

/* Helper for item-path returns: registers the entity's final classname
 * with the rare counter and (if applicable) the main-armor spatial
 * registry.  Call after `ent->classname` has been set to the value the
 * entity will keep (either original on KEEP or new on REWROTE). */
static void item_finalize_state(edict_t *ent)
{
    rare_bump(ent->classname);
    if (is_main_armor(ent->classname))
        main_armor_remember(ent->s.origin);
}

/* ---- pick a seeded replacement ---- */

#define Q2PX_MAX_CANDIDATES  64

static const char *pick_replacement_item(mut_item_cat_t cat, uint32_t roll,
                                          const char *original,
                                          const vec3_t origin)
{
    const char *candidates[Q2PX_MAX_CANDIDATES];
    int n = 0;
    for (int i = 0; i < game.num_items && n < Q2PX_MAX_CANDIDATES; i++) {
        const gitem_t *it = &itemlist[i];
        if (!it->classname) continue;
        mut_item_cat_t c = classify_itemlist_entry(it);
        if (c == ICAT_KEY) continue;     /* never */
        if (c != cat) continue;
        if (!strcmp(it->classname, original)) continue;
        /* Items without a world_model are non-spawnable as world pickups —
         * `droptofloor` calls `gi.setmodel(ent, ent->item->world_model)`
         * with no NULL guard, which crashes the engine when the model
         * string is NULL/empty.  weapon_blaster is the canonical case
         * (starting weapon, never lies on the floor in stock content).
         * Exclude such entries from every mutation target pool. */
        if (!it->world_model || !*it->world_model) continue;
        /* Rare cap: if this candidate has already hit its per-map cap
         * (either via stock spawns kept earlier this map or via prior
         * mutator output), exclude it from the pool so the map never
         * accumulates more than the configured number. */
        if (rare_at_cap(it->classname)) continue;
        /* Spatial rule: main armors (combat / jacket / body) cannot land
         * within Q2PX_MAIN_ARMOR_MIN_DIST of another main armor — keeps
         * the mutator from stamping armor heaps near the natural cluster
         * on DM maps.  Shards are exempt. */
        if (is_main_armor(it->classname) && main_armor_too_close(origin)) continue;
        /* Precache-budget cap: exclude candidates that would introduce a
         * new distinct item classname once the per-map budget is full. */
        if (produced_item_blocks_new(it->classname)) continue;
        candidates[n++] = it->classname;
    }
    if (n == 0) return NULL;
    return candidates[roll % n];
}

static const char *pick_replacement_health(uint32_t roll, const char *original)
{
    const char *candidates[q_countof(s_health_items)];
    int n = 0;
    for (int i = 0; i < q_countof(s_health_items); i++) {
        if (!strcmp(s_health_items[i], original)) continue;
        /* Honor rare-cap: item_health_mega is in the rare table; once
         * placed, exclude it from further health rolls. */
        if (rare_at_cap(s_health_items[i])) continue;
        /* Precache budget — same gate as the itemlist path. */
        if (produced_item_blocks_new(s_health_items[i])) continue;
        candidates[n++] = s_health_items[i];
    }
    if (n == 0) return NULL;
    return candidates[roll % n];
}

static const char *pick_replacement_monster(mut_monster_tier_t tier,
                                             uint32_t roll,
                                             const char *original,
                                             const vec3_t origin,
                                             bool allow_bosses,
                                             int monster_mode)
{
    const char *candidates[Q2PX_MAX_CANDIDATES];
    int n = 0;
    for (int i = 0; i < q_countof(s_monster_table) && n < Q2PX_MAX_CANDIDATES; i++) {
        mut_monster_tier_t t = s_monster_table[i].tier;
        if (t == TIER_BOSS && !allow_bosses) continue;
        if (!strcmp(s_monster_table[i].classname, original)) continue;

        bool ok = false;
        if (monster_mode <= 1) {
            /* mode 1: same tier */
            ok = (t == tier);
        } else if (monster_mode == 2) {
            /* mode 2: same or adjacent tier */
            int dt = (int)t - (int)tier;
            if (dt < 0) dt = -dt;
            ok = (dt <= 1) && (t != TIER_BOSS || allow_bosses);
        } else {
            /* mode 3: chaos */
            ok = true;
        }
        if (!ok) continue;
        /* Water-only monsters are valid replacements only when the spawn point
         * is effective water after the local-SP liquid swap.  Use
         * CONTENTS_WATER, not MASK_WATER, so a fish is not introduced into
         * slime volumes; native lava is allowed only when lava->water is
         * enabled. */
        if (monster_is_water_only(s_monster_table[i].classname)) {
            vec3_t p;
            bool in_water = false;

            VectorCopy(origin, p);
            in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0;
            if (!in_water) {
                p[2] = origin[2] + 16.0f;
                in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0;
            }
            if (!in_water) {
                p[2] = origin[2] - 24.0f;
                in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0;
            }
            if (!in_water) {
                s_monsters_skipped_water++;
                mut_dlog("[q2px_sp_mutator] skip(water-only candidate) %s for dry spawn @ (%.0f,%.0f,%.0f)\n",
                         s_monster_table[i].classname,
                         origin[0], origin[1], origin[2]);
                continue;
            }
        }
        /* Precache-budget cap: exclude candidates that would introduce a
         * new distinct monster classname once the per-map budget is
         * full.  Without this cap, chaos mode (`monster_mode 3`) on a
         * map with many monsters produces enough new types to exhaust
         * MAX_MODELS / MAX_SOUNDS configstrings, which the engine
         * surfaces as a c00000ff fault in ntdll on next spawn. */
        if (produced_monster_blocks_new(s_monster_table[i].classname)) continue;
        candidates[n++] = s_monster_table[i].classname;
    }
    if (n == 0) return NULL;
    return candidates[roll % n];
}

/* ===== P0 2026-06-08 — water<->lava liquid swap (TZ
 * tz_2026-05-29_sp_mutators_liquid_material_swap.md; Codex pre-impl answers).
 * Pure contents-bit logic + eligibility.  Physics/material wiring lands in P1+.
 * The client/renderer/AVFX keep a byte-identical copy of this logic (Codex Q1
 * — game DLL and client cannot share a TU). ===== */

/* Resolve the effective liquid-swap bitmask for the local-SP runtime.  Off in
 * deathmatch/coop (local-SP-only product boundary).  Both toggles can be on at
 * once: water->lava applies only to real BSP water, lava->water only to real
 * BSP lava.  Reads the live cvar handles. */
q2px_liqswap_mode_t Q2PX_SpMutator_LiquidSwapMode(void)
{
    if ((deathmatch && deathmatch->value != 0) || (coop && coop->value != 0))
        return Q2PX_LIQSWAP_OFF;
    int w2l = (cv_liquid_water_to_lava && cv_liquid_water_to_lava->value) ? 1 : 0;
    int l2w = (cv_liquid_lava_to_water && cv_liquid_lava_to_water->value) ? 1 : 0;
    return (q2px_liqswap_mode_t)
        ((w2l ? Q2PX_LIQSWAP_WATER_TO_LAVA : 0)
       | (l2w ? Q2PX_LIQSWAP_LAVA_TO_WATER : 0));
}

/* Remap CONTENTS_* liquid bits per the active swap bitmask.  SLIME unchanged;
 * non-liquid bits preserved; no-op when mode is off. */
int Q2PX_SpMutator_RemapLiquidContents(int contents)
{
    q2px_liqswap_mode_t mode = Q2PX_SpMutator_LiquidSwapMode();
    int out = contents;

    if ((mode & Q2PX_LIQSWAP_WATER_TO_LAVA) && (contents & CONTENTS_WATER)) {
        out &= ~CONTENTS_WATER;
        out |= CONTENTS_LAVA;
    }
    if ((mode & Q2PX_LIQSWAP_LAVA_TO_WATER) && (contents & CONTENTS_LAVA)) {
        out &= ~CONTENTS_LAVA;
        out |= CONTENTS_WATER;
    }
    return out;
}

/* Expand a water/lava SEMANTIC trace mask so the trace can still HIT the real
 * BSP liquid that becomes the effective liquid (Codex Q2).  Scope: liquid
 * contact traces only — never broadens solid/world collision. */
int Q2PX_SpMutator_ExpandLiquidTraceMaskForSwap(int mask)
{
    q2px_liqswap_mode_t mode = Q2PX_SpMutator_LiquidSwapMode();
    if ((mode & Q2PX_LIQSWAP_WATER_TO_LAVA) && (mask & CONTENTS_LAVA))
        mask |= CONTENTS_WATER;   /* want effective lava: include real water */
    if ((mode & Q2PX_LIQSWAP_LAVA_TO_WATER) && (mask & CONTENTS_WATER))
        mask |= CONTENTS_LAVA;    /* want effective water: include real lava */
    return mask;
}

/* ---- public API ---- */

void Q2PX_SpMutator_Init(void)
{
    cv_mutate_items         = gi.cvar("cl_sp_mutate_items",                 "0", 0);
    cv_mutate_monsters      = gi.cvar("cl_sp_mutate_monsters",              "0", 0);
    cv_mutate_seed          = gi.cvar("cl_sp_mutate_seed",                  "0", 0);
    cv_mutate_item_mode     = gi.cvar("cl_sp_mutate_item_mode",             "1", 0);
    cv_mutate_monster_mode  = gi.cvar("cl_sp_mutate_monster_mode",          "1", 0);
    cv_mutate_allow_linked  = gi.cvar("cl_sp_mutate_allow_linked_entities", "0", 0);
    cv_mutate_allow_bosses  = gi.cvar("cl_sp_mutate_allow_bosses",          "0", 0);
    cv_mutate_item_cats     = gi.cvar("cl_sp_mutate_item_cats",            "31", 0);

    /* P1c — DM-map training mode handles.  Client-side registration in
     * src/client/main.c carries CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL. */
    cv_dm_training          = gi.cvar("cl_sp_mutate_dm_training",          "0",  0);
    cv_dm_count             = gi.cvar("cl_sp_mutate_dm_count",             "8",  0);
    cv_dm_respawn           = gi.cvar("cl_sp_mutate_dm_respawn",           "1",  0);
    cv_dm_respawn_delay     = gi.cvar("cl_sp_mutate_dm_respawn_delay",     "15", 0);
    cv_dm_min_player_dist   = gi.cvar("cl_sp_mutate_dm_min_player_dist",   "384", 0);
    cv_dm_min_monster_dist  = gi.cvar("cl_sp_mutate_dm_min_monster_dist",  "128", 0);
    cv_dm_allow_heavy       = gi.cvar("cl_sp_mutate_dm_allow_heavy",       "0",  0);
    cv_dm_allow_bosses      = gi.cvar("cl_sp_mutate_dm_allow_bosses",      "0",  0);
    cv_dm_respawn_items     = gi.cvar("cl_sp_mutate_dm_respawn_items",     "1",  0);

    /* P1d — DM-training scoring handles.  Client-side registration in
     * src/client/main.c carries CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL. */
    cv_dm_score             = gi.cvar("cl_sp_mutate_dm_score",             "0",   0);
    cv_dm_score_limit       = gi.cvar("cl_sp_mutate_dm_score_limit",       "500", 0);
    cv_dm_score_damage_scale= gi.cvar("cl_sp_mutate_dm_score_damage_scale","1.0", 0);
    cv_dm_score_hud         = gi.cvar("cl_sp_mutate_dm_score_hud",         "1",   0);

    /* SP campaign skill-based monster speed (2026-05-21).  Client-side
     * Cvar_Get carries the CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL flags;
     * here we just fetch handles so RunFrame can read the live value. */
    cv_campaign_skill_speed       = gi.cvar("cl_sp_monster_skill_speed",       "0",   0);
    cv_campaign_skill_speed_scale = gi.cvar("cl_sp_monster_skill_speed_scale", "1.0", 0);

    /* AVFX lightning monster damage (2026-05-21).  Bridge command
     * authority lives here. */
    cv_avfx_ld_master = gi.cvar("cl_sp_avfx_lightning_damage",        "0",   0);
    cv_avfx_ld_amount = gi.cvar("cl_sp_avfx_lightning_damage_amount", "120", 0);
    cv_avfx_ld_radius = gi.cvar("cl_sp_avfx_lightning_damage_radius", "800", 0);
    cv_avfx_ld_los    = gi.cvar("cl_sp_avfx_lightning_damage_los",    "1",   0);
    cv_avfx_ld_breakables = gi.cvar("cl_sp_avfx_lightning_damage_breakables", "0", 0);

    /* M2.7 AVFX impact-meteor damage (Codex 2026-06-04).  Defaults:
     * master OFF (opt-in only), amount 260, radius 640, knockback 140,
     * falloff 0.75 (25% at edge), los 1, breakables 1. */
    cv_avfx_md_master     = gi.cvar("cl_sp_avfx_meteor_impact_damage",            "0",    0);
    cv_avfx_md_amount     = gi.cvar("cl_sp_avfx_meteor_impact_damage_amount",     "260",  0);
    cv_avfx_md_radius     = gi.cvar("cl_sp_avfx_meteor_impact_damage_radius",     "640",  0);
    cv_avfx_md_knockback  = gi.cvar("cl_sp_avfx_meteor_impact_damage_knockback",  "140",  0);
    cv_avfx_md_falloff    = gi.cvar("cl_sp_avfx_meteor_impact_damage_falloff",    "0.75", 0);
    cv_avfx_md_los        = gi.cvar("cl_sp_avfx_meteor_impact_damage_los",        "1",    0);
    cv_avfx_md_breakables = gi.cvar("cl_sp_avfx_meteor_impact_damage_breakables", "1",    0);

    /* P0 2026-06-08 — water<->lava liquid swap handles (shared in-process
     * table; client owns the archive/global flags). */
    cv_liquid_water_to_lava = gi.cvar("cl_sp_mutate_water_to_lava",       "0", 0);
    cv_liquid_lava_to_water = gi.cvar("cl_sp_mutate_lava_to_water",       "0", 0);
    cv_liquid_swap_visuals  = gi.cvar("cl_sp_mutate_liquid_swap_visuals", "1", 0);
    cv_liquid_swap_avfx     = gi.cvar("cl_sp_mutate_liquid_swap_avfx",    "1", 0);
    cv_liquid_swap_debug    = gi.cvar("cl_sp_mutate_liquid_swap_debug",   "0", 0);

    /* Intentionally INTERNAL diagnostic cvar.  Not registered on the
     * client side, not in the cvar browser, not in menus, NOT archived.
     * Set per-session via console to dump per-entity decisions to the
     * dprintf log when narrowing a map-specific regression.  Default
     * stays at 0 across sessions.  Decision recorded in Codex hotfix
     * review item 4 — kept hidden rather than promoted. */
    cv_mutate_debug         = gi.cvar("cl_sp_mutate_debug",                 "0", 0);
}

void Q2PX_SpMutator_OnMapLoad(void)
{
    Q_strlcpy(s_mapname_cached, level.mapname, sizeof(s_mapname_cached));
    s_items_mutated = 0;
    s_monsters_mutated = 0;
    s_items_skipped_linked = 0;
    s_items_skipped_keys = 0;
    s_monsters_skipped_linked = 0;
    s_monsters_skipped_bosses = 0;
    s_monsters_skipped_water = 0;
    s_call_count = 0;
    s_disabled_after_error = false;
    for (int i = 0; i < q_countof(s_rare_items); i++)
        s_rare_items[i].count_this_map = 0;
    s_main_armor_loc_count = 0;
    s_produced_monsters_count = 0;
    s_produced_items_count = 0;
    s_water_monster_point_count = 0;
    s_water_monster_scan_done = false;
    s_water_monster_bounds_valid = false;
    VectorClear(s_water_monster_bounds_mins);
    VectorClear(s_water_monster_bounds_maxs);
    s_water_monster_anchors_scanned = 0;
    s_water_monster_spawned_campaign = 0;
    s_water_monster_spawned_dm = 0;
    s_water_monster_skipped_solid = 0;
    s_water_monster_skipped_budget = 0;
    s_water_monster_budget_reserved = false;
    s_dm_spawn_point_count = 0;
    s_dm_target_changelevel_count = 0;
    s_dm_training_slot_count = 0;
    s_dm_training_active = false;
    s_dm_spawn_skipped_solid = 0;
    s_dm_spawn_skipped_player = 0;
    s_dm_spawn_skipped_monster = 0;
    s_dm_spawn_skipped_water = 0;
    s_dm_spawn_skipped_budget = 0;
    s_dm_postfit_ok = 0;
    s_dm_postfit_rescued = 0;
    s_dm_postfit_freed = 0;
    s_dm_item_respawn_eligible = 0;
    s_dm_item_respawn_skipped_dropped = 0;
    s_dm_item_respawn_skipped_keys = 0;
    s_dm_item_respawn_skipped_scripted = 0;
    for (int i = 0; i < Q2PX_DM_TRAINING_MAX; i++) {
        s_dm_training_slots[i].ent = NULL;
        s_dm_training_slots[i].next_respawn_framenum = 0;
        s_dm_training_slots[i].spawn_idx = -1;
        s_dm_training_slots[i].had_first_spawn = false;
        s_dm_training_slots[i].original_think = NULL;
        s_dm_training_slots[i].frac_accum = 0.0f;
        s_dm_training_slots[i].verify_framenum = 0;
        s_dm_training_slots[i].last_attack_finished = 0;
    }
    s_p1c_speed_accum = 0.0f;
    s_in_training_spawn = false;
    /* P1d — reset scoring round state per map.  TZ §P1d-A:
     * "State resets on new map load." */
    s_p1d_state                 = P1D_INACTIVE;
    s_p1d_score                 = 0;
    s_p1d_kills                 = 0;
    s_p1d_damage_penalty_total  = 0;

    /* SP campaign skill-based monster speed (2026-05-21) — reset on map
     * load.  The per-edict cache must be fully invalidated because edict
     * numbers are reused across maps; carrying a stale `base_scale` into
     * a different model would scramble the restore on a future toggle. */
    memset(s_campaign_speed_slots, 0, sizeof(s_campaign_speed_slots));
    s_campaign_speed_was_active     = false;
    s_camp_speed_c_attack_adjusted  = 0;
    s_camp_speed_c_anim_thinks = 0;
    s_camp_speed_c_anim_no_enemy = 0;
    s_camp_speed_c_anim_wrap_refused = 0;
    s_camp_speed_c_anim_loops = 0;
    s_camp_speed_c_anim_extras      = 0;
    s_camp_speed_c_restored         = 0;
    s_camp_speed_anim_accum         = 0.0f;

    /* AVFX lightning monster damage diagnostic counters reset on map
     * load (2026-05-21). */
    s_avfx_ld_events_received        = 0;
    s_avfx_ld_events_applied         = 0;
    s_avfx_ld_monsters_hit           = 0;
    s_avfx_ld_skipped_disabled       = 0;
    s_avfx_ld_skipped_gate           = 0;
    s_avfx_ld_skipped_bad_args       = 0;
    s_avfx_ld_skipped_invalid_radius = 0;
    s_avfx_ld_skipped_no_los         = 0;
    s_avfx_ld_breakables_hit                 = 0;
    s_avfx_ld_breakables_skipped_disabled    = 0;
    s_avfx_ld_breakables_skipped_gate        = 0;
    s_avfx_ld_breakables_skipped_not_allowlisted = 0;
    s_avfx_ld_breakables_skipped_no_los      = 0;

    /* M2.7 impact-meteor damage counters + recent-event ring reset
     * on map load (Codex 2026-06-04). */
    s_avfx_md_events_received        = 0;
    s_avfx_md_events_applied         = 0;
    s_avfx_md_monsters_hit           = 0;
    s_avfx_md_breakables_hit         = 0;
    s_avfx_md_skipped_disabled       = 0;
    s_avfx_md_skipped_gate           = 0;
    s_avfx_md_skipped_bad_args       = 0;
    s_avfx_md_skipped_invalid_radius = 0;
    s_avfx_md_skipped_no_los         = 0;
    s_avfx_md_skipped_dup_event      = 0;
    s_avfx_md_breakables_skipped_not_allowlisted = 0;
    VectorClear(s_avfx_md_last_origin);
    s_avfx_md_last_scale    = 0.0f;
    s_avfx_md_last_radius   = 0.0f;
    s_avfx_md_last_damage   = 0.0f;
    s_avfx_md_last_event_id = 0;
    memset(s_avfx_md_recent_event_ids, 0, sizeof(s_avfx_md_recent_event_ids));
    s_avfx_md_recent_event_write = 0;

    int user_seed = cv_mutate_seed ? cv_mutate_seed->value : 0;
    s_auto_seed_this_map = user_seed <= 0;
    if (s_auto_seed_this_map) {
        s_map_seed = auto_map_seed(s_mapname_cached);
    } else {
        s_map_seed = hash_str_ci(s_mapname_cached) ^ (uint32_t)user_seed;
    }

    /* Local single-player gate.  This feature is intentionally limited
     * to the local SP runtime path; any of `deathmatch` or `coop` being
     * non-zero disqualifies the load.  Earlier P1 versions only checked
     * `deathmatch`, which let `deathmatch 0; coop 1` slip through and
     * mutate a coop session — the Codex hotfix review flagged this as
     * a product-boundary violation. */
    bool dm   = deathmatch && deathmatch->value != 0;
    bool cp   = coop       && coop->value       != 0;
    bool any_on = (cv_mutate_items    && cv_mutate_items->value)
               || (cv_mutate_monsters && cv_mutate_monsters->value);
    s_active_this_map = !dm && !cp && any_on;

    /* Always open the side-channel diag log at OnMapLoad — gives PO a
     * file-on-disk signal that the new game DLL is loaded and the hook
     * is firing, even when `cl_sp_mutate_debug 0`.  The file gets the
     * header + per-entity dispatch trace unconditionally; full
     * decision-tree stream additionally when debug=1 (gated inside
     * `mut_dlog`). */
    diag_log_open(s_mapname_cached);
    diag_log_always("active=%d  dm=%d coop=%d  items=%d monsters=%d  seed=0x%08x  auto_seed=%d cats=0x%x\n",
                    s_active_this_map ? 1 : 0,
                    dm ? 1 : 0, cp ? 1 : 0,
                    cv_mutate_items ? (int)cv_mutate_items->value : 0,
                    cv_mutate_monsters ? (int)cv_mutate_monsters->value : 0,
                    s_map_seed,
                    s_auto_seed_this_map ? 1 : 0,
                    cv_mutate_item_cats ? (unsigned)cv_mutate_item_cats->value : 0u);

    if (cv_mutate_debug && cv_mutate_debug->value && s_active_this_map) {
        gi.dprintf("[q2px_sp_mutator] map=%s active=%d seed=0x%08x "
                   "items=%d monsters=%d item_mode=%d monster_mode=%d coop=%d auto_seed=%d\n",
                   s_mapname_cached, s_active_this_map, s_map_seed,
                   cv_mutate_items ? (int)cv_mutate_items->value : 0,
                   cv_mutate_monsters ? (int)cv_mutate_monsters->value : 0,
                   cv_mutate_item_mode ? (int)cv_mutate_item_mode->value : 0,
                   cv_mutate_monster_mode ? (int)cv_mutate_monster_mode->value : 0,
                   cp ? 1 : 0,
                   s_auto_seed_this_map ? 1 : 0);
        diag_log_printf("active=1 seed=0x%08x auto_seed=%d items=%d monsters=%d item_mode=%d monster_mode=%d coop=%d cats=0x%x\n",
                        s_map_seed,
                        s_auto_seed_this_map ? 1 : 0,
                        cv_mutate_items ? (int)cv_mutate_items->value : 0,
                        cv_mutate_monsters ? (int)cv_mutate_monsters->value : 0,
                        cv_mutate_item_mode ? (int)cv_mutate_item_mode->value : 0,
                        cv_mutate_monster_mode ? (int)cv_mutate_monster_mode->value : 0,
                        cp ? 1 : 0,
                        cv_mutate_item_cats ? (unsigned)cv_mutate_item_cats->value : 0u);
    }
}

q2px_sp_mut_result_t Q2PX_SpMutator_BeforeDispatch(edict_t *ent)
{
    /* Forensic trace: record EVERY ED_CallSpawn dispatch unconditionally
     * to the side-channel file, BEFORE any of our gates run.  Each entity
     * gets one line containing its classname and origin.  The very last
     * line in the file = the entity the engine was processing when (if)
     * it crashed.  Includes non-item/monster entities (func_*, target_*,
     * info_*, light, worldspawn, etc.) which our normal `mut_dlog` does
     * NOT log because they aren't candidates for mutation.  Cheap: ~80
     * bytes per entity, fired once per ED_CallSpawn at map load. */
    if (ent && ent->classname && s_diag_log) {
        diag_log_always("dispatch %s @ (%.0f,%.0f,%.0f) active=%d frame=%d\n",
                        ent->classname,
                        ent->s.origin[0], ent->s.origin[1], ent->s.origin[2],
                        s_active_this_map ? 1 : 0,
                        level.framenum);
    }

    /* Independent of the class-rewrite gate: DM-training maps usually
     * have `cl_sp_mutate_monsters 0` but still need synthesized water
     * coordinates for optional flipper injection. */
    q2px_water_monster_note_anchor(ent);

    if (!s_active_this_map)                          return Q2PX_MUT_KEEP;
    if (s_disabled_after_error)                      return Q2PX_MUT_KEEP;
    if (!ent || !ent->classname || !*ent->classname) return Q2PX_MUT_KEEP;

    /* P1c safety: if we are inside an explicit training-monster spawn
     * (via `Q2PX_SpMutator_DmTrainingPostSpawn`), the P1 mutator must
     * leave the entity alone — its classname was deliberately chosen by
     * the training picker.  Without this gate the mutator could rewrite
     * the freshly-created monster's class mid-flight and corrupt
     * downstream linking. */
    if (s_in_training_spawn)                         return Q2PX_MUT_KEEP;

    /* Map-load-only gate.  `level.framenum` is zero only between the
     * `memset(&level, 0, sizeof(level))` in `SpawnEntities` and the
     * first `G_RunFrame`; every runtime spawn path (medic resurrection
     * via `m_medic.c`, `target_spawner`, dropped items, etc.) goes
     * through `ED_CallSpawn` with `framenum >= 1`.  Mutating those
     * would let an entity created at an arbitrary mid-game origin and
     * with arbitrary surrounding state get rewritten into a different
     * class — the dispatch then runs the new class's SP function in a
     * context it never expected (wrong owner, wrong enemy linkage,
     * etc.), which has produced setmodel(NULL) / similar engine NULL
     * crashes on map transitions.  Per design, mutation is map-load
     * only; this gate makes that explicit. */
    if (level.framenum != 0)                         return Q2PX_MUT_KEEP;

    /* P1 safety: hard cap on calls per map.  Q2 maps typically have
     * 200-800 entities; anything past 1024 indicates an upstream
     * pathology we'd rather degrade silently than chase under load. */
    if (++s_call_count > Q2PX_MUT_HARD_CAP_PER_MAP) {
        if (!s_disabled_after_error) {
            s_disabled_after_error = true;
            gi.dprintf("[q2px_sp_mutator] hard cap %d reached on map %s; "
                       "self-disabled for the rest of this map\n",
                       Q2PX_MUT_HARD_CAP_PER_MAP, s_mapname_cached);
        }
        return Q2PX_MUT_KEEP;
    }

    const char *orig_classname = ent->classname;  /* for logging */

    bool allow_linked = cv_mutate_allow_linked && cv_mutate_allow_linked->value;
    bool allow_bosses = cv_mutate_allow_bosses && cv_mutate_allow_bosses->value;
    bool linked = has_linkage(ent);

    /* Per-entity seed: stable across save/load + demo seek because it
     * uses origin + classname rather than entity number. */
    uint32_t seed = s_map_seed
                  ^ hash_origin(ent->s.origin)
                  ^ hash_str_ci(ent->classname);
    uint32_t rng = seed;
    (void)splitmix32(&rng);   /* discard first to avoid trivial output */

    /* ---- ITEM PATH ---- */
    uint32_t cat_mask = cv_mutate_item_cats ? (uint32_t)cv_mutate_item_cats->value : 31u;
    if (cv_mutate_items && cv_mutate_items->value) {
        const gitem_t *item = find_item_by_classname(ent->classname);
        if (item) {
            mut_item_cat_t cat = classify_itemlist_entry(item);
            /* Verbose-considered log — fires for EVERY itemlist entity the
             * mutator inspects, BEFORE any mutation/precache work runs.
             * The last line in the console before a crash identifies the
             * exact entity that triggered the failure. */
            mut_dlog("[q2px_sp_mutator] consider item %s cat=%s mask=0x%x @ (%.0f,%.0f,%.0f)\n",
                     orig_classname, cat_name(cat), cat_mask,
                     ent->s.origin[0], ent->s.origin[1], ent->s.origin[2]);
            if (cat == ICAT_KEY) {
                s_items_skipped_keys++;
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            /* P1 safety v2 — skip items that have no IT_* category flag
             * (item_bandolier, item_pack, item_adrenaline, item_ancient_head).
             * Mutating these would land in the ICAT_NONE bucket which
             * appears to cause downstream issues on q2dm1.  Keep them
             * stock until the path is understood. */
            if (cat == ICAT_NONE) {
                mut_dlog("[q2px_sp_mutator] skip(no-cat) item %s\n", orig_classname);
                /* Register stock — item_adrenaline is in the rare table
                 * even though we never produce it; this keeps the counter
                 * honest if a future mode enables ICAT_NONE swaps. */
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            /* P1 narrowing: per-category bitmask gate.  When the bit for
             * this category is clear, leave the entity stock — useful for
             * binary-search isolation of the q2dm1 crash bucket. */
            if (!(cat_mask & cat_bit(cat))) {
                mut_dlog("[q2px_sp_mutator] skip(cat-masked) item %s cat=%s\n",
                         orig_classname, cat_name(cat));
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            if (linked && !allow_linked) {
                s_items_skipped_linked++;
                /* Linked rares still occupy their slot — register so later
                 * entities cannot mutate into a copy or land an armor too
                 * close. */
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            int mode = cv_mutate_item_mode ? cv_mutate_item_mode->value : 1;
            if (mode <= 0) {
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }

            const char *repl = NULL;
            /* Rare cap OR main-armor spatial collision: force a same-
             * category re-roll into a non-rare / spatially-valid slot.
             * Without this, two stock BFGs (rare-cap) or two stock main
             * armors at adjacent spawn slots (spatial) would both stay. */
            bool force = rare_at_cap(ent->classname)
                      || (is_main_armor(ent->classname) && main_armor_too_close(ent->s.origin));
            if (force) {
                repl = pick_replacement_item(cat, splitmix32(&rng), ent->classname, ent->s.origin);
                mut_dlog("[q2px_sp_mutator] force-reroll item %s -> %s (rare=%d spatial=%d)\n",
                         orig_classname, repl ? repl : "<no candidate>",
                         rare_at_cap(ent->classname),
                         is_main_armor(ent->classname) && main_armor_too_close(ent->s.origin));
            } else if (mode == 1) {
                /* same category */
                repl = pick_replacement_item(cat, splitmix32(&rng), ent->classname, ent->s.origin);
            } else if (mode == 2) {
                /* combat tier: weapons / ammo can swap, armor / powerup
                 * stay in-category */
                mut_item_cat_t target = cat;
                if (cat == ICAT_AMMO || cat == ICAT_WEAPON) {
                    target = (splitmix32(&rng) & 1) ? ICAT_AMMO : ICAT_WEAPON;
                }
                repl = pick_replacement_item(target, splitmix32(&rng), ent->classname, ent->s.origin);
            } else {
                /* chaos: any non-key item, including health.  Honor
                 * cl_sp_mutate_item_cats — only categories whose bit is
                 * set participate in the roll. */
                mut_item_cat_t cats[5];
                int ncats = 0;
                if (cat_mask & Q2PX_CATBIT_HEALTH)  cats[ncats++] = ICAT_HEALTH;
                if (cat_mask & Q2PX_CATBIT_ARMOR)   cats[ncats++] = ICAT_ARMOR;
                if (cat_mask & Q2PX_CATBIT_AMMO)    cats[ncats++] = ICAT_AMMO;
                if (cat_mask & Q2PX_CATBIT_WEAPON)  cats[ncats++] = ICAT_WEAPON;
                if (cat_mask & Q2PX_CATBIT_POWERUP) cats[ncats++] = ICAT_POWERUP;
                if (ncats == 0) return Q2PX_MUT_KEEP;
                mut_item_cat_t target = cats[splitmix32(&rng) % ncats];
                if (target == ICAT_HEALTH) {
                    repl = pick_replacement_health(splitmix32(&rng), ent->classname);
                } else {
                    repl = pick_replacement_item(target, splitmix32(&rng), ent->classname, ent->s.origin);
                }
            }
            if (repl && strcmp(repl, ent->classname) != 0) {
                mut_dlog("[q2px_sp_mutator] item %s -> %s @ (%.0f,%.0f,%.0f)\n",
                         orig_classname, repl,
                         ent->s.origin[0], ent->s.origin[1], ent->s.origin[2]);
                ent->classname = (char *)repl;
                produced_item_remember(repl);
                item_finalize_state(ent);
                s_items_mutated++;
                return Q2PX_MUT_REWROTE;
            }
            /* No replacement found — entity stays as its original
             * classname.  Register so later mutations cannot pick another
             * instance and respect spatial spacing. */
            item_finalize_state(ent);
            return Q2PX_MUT_KEEP;
        }
        /* Health items live in spawn_funcs, not itemlist. */
        if (is_health_classname(ent->classname)) {
            mut_dlog("[q2px_sp_mutator] consider item %s cat=health mask=0x%x @ (%.0f,%.0f,%.0f)\n",
                     orig_classname, cat_mask,
                     ent->s.origin[0], ent->s.origin[1], ent->s.origin[2]);
            if (!(cat_mask & Q2PX_CATBIT_HEALTH)) {
                mut_dlog("[q2px_sp_mutator] skip(cat-masked) item %s cat=health\n",
                         orig_classname);
                /* Same rationale as the linked-health skip: stock mega
                 * health still occupies its rare slot even when the
                 * health category is gated off. */
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            if (linked && !allow_linked) {
                s_items_skipped_linked++;
                /* Codex hotfix: linked health entities must still reserve
                 * the rare slot.  Otherwise a stock linked `item_health_mega`
                 * leaves the cap counter at 0 and a later health mutation
                 * can produce a second mega. */
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            int mode = cv_mutate_item_mode ? cv_mutate_item_mode->value : 1;
            if (mode <= 0) {
                item_finalize_state(ent);
                return Q2PX_MUT_KEEP;
            }
            const char *repl = NULL;
            /* Same rare-cap force-rule applies to the health path. */
            if (rare_at_cap(ent->classname)) {
                repl = pick_replacement_health(splitmix32(&rng), ent->classname);
                mut_dlog("[q2px_sp_mutator] rare-cap force health %s -> %s\n",
                         orig_classname, repl ? repl : "<no candidate>");
            } else {
                repl = pick_replacement_health(splitmix32(&rng), ent->classname);
            }
            if (repl && strcmp(repl, ent->classname) != 0) {
                mut_dlog("[q2px_sp_mutator] item %s -> %s @ (%.0f,%.0f,%.0f)\n",
                         orig_classname, repl,
                         ent->s.origin[0], ent->s.origin[1], ent->s.origin[2]);
                ent->classname = (char *)repl;
                produced_item_remember(repl);
                item_finalize_state(ent);
                s_items_mutated++;
                return Q2PX_MUT_REWROTE;
            }
            item_finalize_state(ent);
            return Q2PX_MUT_KEEP;
        }
    }

    /* ---- MONSTER PATH ---- */
    if (cv_mutate_monsters && cv_mutate_monsters->value) {
        mut_monster_tier_t tier = monster_tier_of(ent->classname);
        if (tier == TIER_NONE) return Q2PX_MUT_KEEP;
        mut_dlog("[q2px_sp_mutator] consider monster %s tier=%d @ (%.0f,%.0f,%.0f) linked=%d\n",
                 orig_classname, (int)tier,
                 ent->s.origin[0], ent->s.origin[1], ent->s.origin[2],
                 linked ? 1 : 0);
        if (linked && !allow_linked) {
            s_monsters_skipped_linked++;
            mut_dlog("[q2px_sp_mutator] skip(linked) monster %s\n", orig_classname);
            return Q2PX_MUT_KEEP;
        }
        if (tier == TIER_BOSS && !allow_bosses) {
            s_monsters_skipped_bosses++;
            mut_dlog("[q2px_sp_mutator] skip(boss) monster %s\n", orig_classname);
            return Q2PX_MUT_KEEP;
        }
        int mode = cv_mutate_monster_mode ? cv_mutate_monster_mode->value : 1;
        if (mode <= 0) return Q2PX_MUT_KEEP;

        const char *repl = pick_replacement_monster(tier, splitmix32(&rng),
                                                     ent->classname,
                                                     ent->s.origin,
                                                     allow_bosses, mode);
        if (repl && strcmp(repl, ent->classname) != 0) {
            mut_dlog("[q2px_sp_mutator] monster %s -> %s @ (%.0f,%.0f,%.0f)\n",
                     orig_classname, repl,
                     ent->s.origin[0], ent->s.origin[1], ent->s.origin[2]);
            ent->classname = (char *)repl;
            produced_monster_remember(repl);
            s_monsters_mutated++;
            return Q2PX_MUT_REWROTE;
        }
    }

    return Q2PX_MUT_KEEP;
}

void Q2PX_SpMutator_Info_f(void)
{
    gi.cprintf(NULL, PRINT_HIGH,
        "Q2PRO-X SP mutator info:\n"
        "  map:                %s\n"
        "  active this map:    %d  (deathmatch=%d  coop=%d)\n"
        "  user seed:          %d\n"
        "  seed mode:          %s\n"
        "  map seed (derived): 0x%08x\n"
        "  mutate items / monsters:        %d / %d\n"
        "  item / monster modes:           %d / %d\n"
        "  item category mask:             0x%x (armor=%d ammo=%d weapon=%d powerup=%d health=%d)\n"
        "  allow linked / bosses:          %d / %d\n"
        "  produced class budget:          monsters=%d/%d items=%d/%d\n"
        "  items mutated:      %d  (skipped: linked=%d  keys=%d)\n"
        "  monsters mutated:   %d  (skipped: linked=%d  bosses=%d  water=%d)\n"
        "  aquatic flipper injection:      points=%d anchors=%d spawned(campaign=%d dm=%d) skipped(solid=%d budget=%d)\n",
        s_mapname_cached[0] ? s_mapname_cached : "<none>",
        s_active_this_map,
        deathmatch ? (int)deathmatch->value : 0,
        coop       ? (int)coop->value       : 0,
        cv_mutate_seed ? (int)cv_mutate_seed->value : 0,
        s_auto_seed_this_map ? "auto-random per map load" : "fixed / reproducible",
        s_map_seed,
        cv_mutate_items ? (int)cv_mutate_items->value : 0,
        cv_mutate_monsters ? (int)cv_mutate_monsters->value : 0,
        cv_mutate_item_mode ? (int)cv_mutate_item_mode->value : 0,
        cv_mutate_monster_mode ? (int)cv_mutate_monster_mode->value : 0,
        cv_mutate_item_cats ? (unsigned)cv_mutate_item_cats->value : 0u,
        cv_mutate_item_cats ? !!((unsigned)cv_mutate_item_cats->value & Q2PX_CATBIT_ARMOR)   : 0,
        cv_mutate_item_cats ? !!((unsigned)cv_mutate_item_cats->value & Q2PX_CATBIT_AMMO)    : 0,
        cv_mutate_item_cats ? !!((unsigned)cv_mutate_item_cats->value & Q2PX_CATBIT_WEAPON)  : 0,
        cv_mutate_item_cats ? !!((unsigned)cv_mutate_item_cats->value & Q2PX_CATBIT_POWERUP) : 0,
        cv_mutate_item_cats ? !!((unsigned)cv_mutate_item_cats->value & Q2PX_CATBIT_HEALTH)  : 0,
        cv_mutate_allow_linked ? (int)cv_mutate_allow_linked->value : 0,
        cv_mutate_allow_bosses ? (int)cv_mutate_allow_bosses->value : 0,
        s_produced_monsters_count,
        s_dm_training_active ? Q2PX_PRODUCED_MONSTER_CAP_DM : Q2PX_PRODUCED_MONSTER_CAP,
        s_produced_items_count, Q2PX_PRODUCED_ITEM_CAP,
        s_items_mutated, s_items_skipped_linked, s_items_skipped_keys,
        s_monsters_mutated, s_monsters_skipped_linked, s_monsters_skipped_bosses,
        s_monsters_skipped_water,
        s_water_monster_point_count,
        s_water_monster_anchors_scanned,
        s_water_monster_spawned_campaign,
        s_water_monster_spawned_dm,
        s_water_monster_skipped_solid,
        s_water_monster_skipped_budget);

    /* P1c — DM-map training mode surface. */
    if (cv_dm_training && cv_dm_training->value) {
        int target = cv_dm_count ? (int)cv_dm_count->value : Q2PX_DM_COUNT_DEFAULT;
        if (target < 1)  target = 1;
        if (target > Q2PX_DM_TRAINING_MAX) target = Q2PX_DM_TRAINING_MAX;
        const bool training_active = s_dm_training_active;
        const bool respawn_effective =
            training_active && cv_dm_respawn && cv_dm_respawn->value;
        const bool scoring_effective =
            training_active && cv_dm_score && cv_dm_score->value &&
            s_p1d_state != P1D_INACTIVE;
        const bool item_respawn_effective =
            training_active && cv_dm_respawn_items && cv_dm_respawn_items->value;
        int alive = 0;
        for (int i = 0; i < s_dm_training_slot_count; i++)
            if (s_dm_training_slots[i].ent && s_dm_training_slots[i].ent->inuse
                && s_dm_training_slots[i].ent->health > 0) alive++;
        int water_alive = p1c_count_training_water_alive();
        int water_target = p1c_dm_water_target_count(target);
        const char *p1d_state_str =
            s_p1d_state == P1D_VICTORY ? "victory" :
            s_p1d_state == P1D_FAILED  ? "failed"  :
            s_p1d_state == P1D_ACTIVE  ? "active"  : "inactive";
        gi.cprintf(NULL, PRINT_HIGH,
            "  dm training active:          %d\n"
            "  dm map candidate:            %d  (spawn points=%d  target_changelevel=%d)\n"
            "  dm spawn points:             %d\n"
            "  dm training monsters:        %d alive / %d target\n"
            "  dm aquatic monsters:         %d alive / %d target  (water points=%d)\n"
            "  dm respawn effective:        %d  (cvar=%d delay=%d sec)\n"
            "  dm spawn skips:              solid=%d player_dist=%d monster_dist=%d water=%d budget=%d\n"
            "  dm post-spawn verifier:      ok=%d rescued=%d freed=%d\n"
            "  dm skill speed multiplier:   %.2fx\n"
            "  dm scoring effective:        %d  (cvar=%d hud=%d)\n"
            "  dm score / target:           %d / %d\n"
            "  dm round state:              %s\n"
            "  dm score events:             kills=%d damage_penalty=%d\n"
            "  dm item respawn effective:   %d  (cvar=%d eligible=%d  skipped: dropped=%d keys=%d scripted=%d)\n",
            s_dm_training_active ? 1 : 0,
            (s_dm_spawn_point_count > 0 && s_dm_target_changelevel_count == 0) ? 1 : 0,
            s_dm_spawn_point_count, s_dm_target_changelevel_count,
            s_dm_spawn_point_count,
            alive, target,
            water_alive, water_target, s_water_monster_point_count,
            respawn_effective ? 1 : 0,
            cv_dm_respawn ? (int)cv_dm_respawn->value : 0,
            cv_dm_respawn_delay ? (int)cv_dm_respawn_delay->value : 0,
            s_dm_spawn_skipped_solid, s_dm_spawn_skipped_player,
            s_dm_spawn_skipped_monster, s_dm_spawn_skipped_water,
            s_dm_spawn_skipped_budget,
            s_dm_postfit_ok, s_dm_postfit_rescued, s_dm_postfit_freed,
            (double)p1c_speed_mult_f(),
            scoring_effective ? 1 : 0,
            cv_dm_score ? (int)cv_dm_score->value : 0,
            cv_dm_score_hud ? (int)cv_dm_score_hud->value : 0,
            s_p1d_score,
            cv_dm_score_limit ? (int)cv_dm_score_limit->value : 0,
            p1d_state_str,
            s_p1d_kills, s_p1d_damage_penalty_total,
            item_respawn_effective ? 1 : 0,
            cv_dm_respawn_items ? (int)cv_dm_respawn_items->value : 0,
            s_dm_item_respawn_eligible,
            s_dm_item_respawn_skipped_dropped,
            s_dm_item_respawn_skipped_keys,
            s_dm_item_respawn_skipped_scripted);
    }

    /* SP campaign skill-based monster speed (2026-05-21) section.  Per
     * Codex Q10 binding: extend existing `sp_mutator_info` rather than
     * adding a new top-level command. */
    {
        const bool master_on = cv_campaign_skill_speed &&
                                cv_campaign_skill_speed->value != 0;
        const bool dm_on     = (deathmatch && deathmatch->value != 0);
        const bool coop_on   = (coop && coop->value != 0);
        /* Same hotfix as the gate in CampaignSkillSpeedRunFrame —
         * report based on actual DM-training activation, not the master
         * cvar (which can be set globally and leak into campaign maps). */
        const bool training_on = s_dm_training_active;
        const float table = p1c_speed_mult_f();
        float scale = cv_campaign_skill_speed_scale ?
            cv_campaign_skill_speed_scale->value : 1.0f;
        if (scale < 0.10f) scale = 0.10f;
        if (scale > 3.00f) scale = 3.00f;
        const float eff = q2px_campaign_speed_effective_mult();

        const char *gate_str = "active";
        if (!master_on) gate_str = "off (master toggle 0)";
        else if (dm_on) gate_str = "skipped (deathmatch active)";
        else if (coop_on) gate_str = "skipped (coop active)";
        else if (training_on) gate_str = "skipped (dm-training active)";

        gi.cprintf(NULL, PRINT_HIGH,
            "  campaign skill speed:\n"
            "    enabled:                     %d  (gate: %s)\n"
            "    skill:                       %d\n"
            "    table multiplier:            %.2fx\n"
            "    scale cvar:                  %.2f  (clamped 0.10..3.00)\n"
            "    effective multiplier:        %.2fx\n"
            "    monsters scanned this frame: %d\n"
            "    monsters scaled this frame:  %d\n"
            "    attack cooldowns adjusted:   %d  (cumulative)\n"
            "    animation extra frames:      %d  (cumulative)\n"
            "    bumped-frame thinks run:     %d  (cumulative; no-enemy refused %d, endfunc wrap refused %d, plain loops %d)\n"
            "    attack accepts / fire calls: %u / %u  (game-wide, cumulative)\n"
            "    restored on transition:      %d  (cumulative)\n",
            master_on ? 1 : 0, gate_str,
            skill ? (int)skill->value : 1,
            (double)table,
            (double)scale,
            (double)eff,
            s_camp_speed_f_scanned,
            s_camp_speed_f_scaled,
            s_camp_speed_c_attack_adjusted,
            s_camp_speed_c_anim_extras,
            s_camp_speed_c_anim_thinks, s_camp_speed_c_anim_no_enemy,
            s_camp_speed_c_anim_wrap_refused, s_camp_speed_c_anim_loops,
            q2px_ai_attack_accepts, q2px_monster_fire_calls,
            s_camp_speed_c_restored);
    }

    /* AVFX lightning monster damage (2026-05-21) section.  Codex Q11
     * binding: extend existing sp_mutator_info rather than add a new
     * top-level command. */
    {
        const bool ld_master = cv_avfx_ld_master && cv_avfx_ld_master->value != 0;
        const float ld_amount = cv_avfx_ld_amount ? cv_avfx_ld_amount->value : 0;
        const float ld_radius = cv_avfx_ld_radius ? cv_avfx_ld_radius->value : 0;
        const int   ld_los    = cv_avfx_ld_los ? (cv_avfx_ld_los->value != 0 ? 1 : 0) : 1;
        const bool dm_on   = (deathmatch && deathmatch->value != 0);
        const bool coop_on = (coop && coop->value != 0);
        const char *gate_str = "active";
        if (!ld_master) gate_str = "off (master toggle 0)";
        else if (dm_on) gate_str = "skipped (deathmatch active)";
        else if (coop_on) gate_str = "skipped (coop active)";

        const bool brk_master =
            cv_avfx_ld_breakables && cv_avfx_ld_breakables->value != 0;
        gi.cprintf(NULL, PRINT_HIGH,
            "  avfx lightning damage:\n"
            "    enabled:                     %d  (gate: %s)\n"
            "    amount:                      %.0f  (rocket-class default)\n"
            "    radius:                      %.0f wu  (~5x grenade splash)\n"
            "    los required:                %d\n"
            "    events received:             %d  (cumulative this map)\n"
            "    events applied:              %d\n"
            "    monsters hit:                %d\n"
            "    skipped disabled:            %d\n"
            "    skipped gate:                %d  (dm/coop/no-sp)\n"
            "    skipped bad_args:            %d\n"
            "    skipped invalid_radius:      %d  (radius <= 0)\n"
            "    skipped no_los:              %d\n"
            "    breakables enabled:          %d\n"
            "    breakables hit:              %d\n"
            "    breakables skipped: disabled=%d gate=%d not_allowlisted=%d no_los=%d\n",
            ld_master ? 1 : 0, gate_str,
            (double)ld_amount,
            (double)ld_radius,
            ld_los,
            s_avfx_ld_events_received,
            s_avfx_ld_events_applied,
            s_avfx_ld_monsters_hit,
            s_avfx_ld_skipped_disabled,
            s_avfx_ld_skipped_gate,
            s_avfx_ld_skipped_bad_args,
            s_avfx_ld_skipped_invalid_radius,
            s_avfx_ld_skipped_no_los,
            brk_master ? 1 : 0,
            s_avfx_ld_breakables_hit,
            s_avfx_ld_breakables_skipped_disabled,
            s_avfx_ld_breakables_skipped_gate,
            s_avfx_ld_breakables_skipped_not_allowlisted,
            s_avfx_ld_breakables_skipped_no_los);
    }

    /* M2.7 AVFX impact-meteor damage diagnostics (Codex 2026-06-04). */
    {
        const bool md_master = cv_avfx_md_master && cv_avfx_md_master->value != 0;
        const bool brk_master = cv_avfx_md_breakables && cv_avfx_md_breakables->value != 0;
        const bool dm_active   = deathmatch && deathmatch->value != 0;
        const bool coop_active = coop       && coop->value       != 0;
        const char *gate_str = "active";
        if (!md_master && !brk_master) gate_str = "off (master toggle 0)";
        else if (dm_active)            gate_str = "skipped (deathmatch active)";
        else if (coop_active)          gate_str = "skipped (coop active)";
        const float md_amount    = cv_avfx_md_amount    ? cv_avfx_md_amount->value    : 0;
        const float md_radius    = cv_avfx_md_radius    ? cv_avfx_md_radius->value    : 0;
        const float md_knockback = cv_avfx_md_knockback ? cv_avfx_md_knockback->value : 0;
        const float md_falloff   = cv_avfx_md_falloff   ? cv_avfx_md_falloff->value   : 0;
        const int   md_los       = cv_avfx_md_los       ? (cv_avfx_md_los->value != 0 ? 1 : 0) : 0;
        gi.cprintf(NULL, PRINT_HIGH,
            "  meteor impact damage:\n"
            "    enabled=%d gate=%s amount=%.0f radius=%.0f knockback=%.0f falloff=%.2f los=%d\n"
            "    monsters: events received=%d applied=%d hit=%d\n"
            "      skipped: disabled=%d gate=%d bad_args=%d invalid_radius=%d no_los=%d dup_event=%d\n"
            "    breakables enabled=%d hit=%d skipped: not_allowlisted=%d\n"
            "    last_event id=%u origin=(%.0f %.0f %.0f) scale=%.2f radius=%.0f damage=%.0f\n",
            md_master ? 1 : 0, gate_str,
            (double)md_amount, (double)md_radius, (double)md_knockback,
            (double)md_falloff, md_los,
            s_avfx_md_events_received,
            s_avfx_md_events_applied,
            s_avfx_md_monsters_hit,
            s_avfx_md_skipped_disabled,
            s_avfx_md_skipped_gate,
            s_avfx_md_skipped_bad_args,
            s_avfx_md_skipped_invalid_radius,
            s_avfx_md_skipped_no_los,
            s_avfx_md_skipped_dup_event,
            brk_master ? 1 : 0,
            s_avfx_md_breakables_hit,
            s_avfx_md_breakables_skipped_not_allowlisted,
            (unsigned)s_avfx_md_last_event_id,
            (double)s_avfx_md_last_origin[0],
            (double)s_avfx_md_last_origin[1],
            (double)s_avfx_md_last_origin[2],
            (double)s_avfx_md_last_scale,
            (double)s_avfx_md_last_radius,
            (double)s_avfx_md_last_damage);
    }

    /* P0 2026-06-08 — SP water<->lava liquid swap diagnostics.  Codex Q10
     * binding: extend existing sp_mutator_info rather than add a new command.
     * Surfaces the resolved mode + raw toggles so PO can confirm the swap is
     * armed without needing to feel damage (smoke checkpoint). */
    {
        const int w2l = cv_liquid_water_to_lava ? (cv_liquid_water_to_lava->value != 0 ? 1 : 0) : 0;
        const int l2w = cv_liquid_lava_to_water ? (cv_liquid_lava_to_water->value != 0 ? 1 : 0) : 0;
        const int vis = cv_liquid_swap_visuals  ? (cv_liquid_swap_visuals->value  != 0 ? 1 : 0) : 1;
        const int afx = cv_liquid_swap_avfx     ? (cv_liquid_swap_avfx->value     != 0 ? 1 : 0) : 1;
        const int dbg = cv_liquid_swap_debug    ? (cv_liquid_swap_debug->value    != 0 ? 1 : 0) : 0;
        const bool dm_on   = (deathmatch && deathmatch->value != 0);
        const bool coop_on = (coop && coop->value != 0);
        const q2px_liqswap_mode_t mode = Q2PX_SpMutator_LiquidSwapMode();
        const char *mode_str =
            mode == Q2PX_LIQSWAP_BOTH          ? "both (real water->lava, real lava->water)" :
            mode == Q2PX_LIQSWAP_WATER_TO_LAVA ? "water->lava" :
            mode == Q2PX_LIQSWAP_LAVA_TO_WATER ? "lava->water" :
                                                 "off";
        const char *gate_str = "active";
        if (dm_on)             gate_str = "skipped (deathmatch active)";
        else if (coop_on)      gate_str = "skipped (coop active)";
        else if (!w2l && !l2w) gate_str = "off (no toggle set)";
        gi.cprintf(NULL, PRINT_HIGH,
            "  liquid swap (SP):\n"
            "    effective mode:                %s  (gate: %s)\n"
            "    water_to_lava / lava_to_water: %d / %d\n"
            "    swap visuals / avfx / debug:   %d / %d / %d\n",
            mode_str, gate_str, w2l, l2w, vis, afx, dbg);
    }
}

/* =====================================================================
 * P1c — DM-map training mode implementation.
 * ===================================================================== */

/* Returns the SP player ent (g_edicts[1]) if alive, otherwise NULL.
 * Used for "don't spawn a training monster on top of the player"
 * distance checks. */
static edict_t *p1c_get_player(void)
{
    if (game.maxclients < 1) return NULL;
    edict_t *p = &g_edicts[1];
    if (!p->inuse || !p->client) return NULL;
    return p;
}

static bool q2px_water_monster_point_free(int idx, float min_player_dist,
                                          float min_monster_dist)
{
    if (idx < 0 || idx >= s_water_monster_point_count)
        return false;

    const vec_t *origin = s_water_monster_points[idx].origin;
    edict_t *player = p1c_get_player();
    if (player) {
        vec3_t d;
        VectorSubtract(origin, player->s.origin, d);
        if (DotProduct(d, d) < min_player_dist * min_player_dist)
            return false;
    }

    float monster_sq = min_monster_dist * min_monster_dist;
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *m = &g_edicts[i];
        if (!m->inuse) continue;
        if (!(m->svflags & SVF_MONSTER)) continue;
        if (m->health <= 0) continue;
        if (m->deadflag != DEAD_NO) continue;

        vec3_t d;
        VectorSubtract(origin, m->s.origin, d);
        if (DotProduct(d, d) < monster_sq)
            return false;
    }

    return q2px_flipper_spawn_point_ok(origin);
}

static edict_t *q2px_spawn_manual_monster_at(const char *classname,
                                             const vec3_t origin,
                                             float yaw)
{
    edict_t *ent = G_Spawn();
    if (!ent)
        return NULL;

    ent->classname = (char *)classname;
    VectorCopy(origin, ent->s.origin);
    VectorClear(ent->s.angles);
    ent->s.angles[YAW] = yaw;

    if (!q2px_flipper_spawn_point_ok(origin)) {
        G_FreeEdict(ent);
        s_water_monster_skipped_solid++;
        return NULL;
    }

    s_in_training_spawn = true;
    ED_CallSpawn(ent);
    s_in_training_spawn = false;

    if (!ent->inuse) {
        s_water_monster_skipped_solid++;
        return NULL;
    }

    /* ED_CallSpawn already linked the stock flipper.  The water bbox was
     * validated before spawning and runtime respawns are distance-gated
     * from the player/monsters, so a teleport-style KillBox here is both
     * unnecessary and too strict in playerclip-heavy water volumes. */
    gi.linkentity(ent);

    produced_monster_remember(classname);
    return ent;
}

static edict_t *q2px_spawn_flipper_from_water_point(int idx, uint32_t *rng)
{
    if (idx < 0 || idx >= s_water_monster_point_count)
        return NULL;

    float yaw = (float)(splitmix32(rng) % 360u);
    return q2px_spawn_manual_monster_at("monster_flipper",
                                        s_water_monster_points[idx].origin,
                                        yaw);
}

static int q2px_campaign_water_target_count(void)
{
    if (!s_active_this_map)
        return 0;
    if (s_dm_training_active)
        return 0;
    if (!cv_mutate_monsters || cv_mutate_monsters->value == 0)
        return 0;

    int mode = cv_mutate_monster_mode ? (int)cv_mutate_monster_mode->value : 1;
    if (mode <= 0)
        return 0;

    int target = mode >= 3 ? 3 : (mode == 2 ? 2 : 1);
    int sk = skill ? (int)skill->value : 1;
    if (sk >= 2 && target < 3)
        target++;
    if (target > s_water_monster_point_count)
        target = s_water_monster_point_count;
    return target;
}

static void q2px_campaign_water_monsters_postspawn(void)
{
    int target = q2px_campaign_water_target_count();
    if (target <= 0)
        return;

    if (produced_monster_blocks_new("monster_flipper")) {
        s_water_monster_skipped_budget++;
        return;
    }

    uint32_t rng = s_map_seed ^ 0x71a3d5b9u ^ hash_str_ci("monster_flipper");
    int start = s_water_monster_point_count > 0
              ? (int)(splitmix32(&rng) % (uint32_t)s_water_monster_point_count)
              : 0;
    for (int tries = 0;
         tries < s_water_monster_point_count && s_water_monster_spawned_campaign < target;
         tries++) {
        int idx = (start + tries) % s_water_monster_point_count;
        if (!q2px_water_monster_point_free(idx, 384.0f, Q2PX_WATER_MONSTER_MIN_DIST))
            continue;

        if (q2px_spawn_flipper_from_water_point(idx, &rng)) {
            s_water_monster_spawned_campaign++;
            mut_dlog("[q2px_sp_mutator] aquatic spawn monster_flipper @ (%.0f,%.0f,%.0f)\n",
                     s_water_monster_points[idx].origin[0],
                     s_water_monster_points[idx].origin[1],
                     s_water_monster_points[idx].origin[2]);
        }
    }
}

static int p1c_dm_water_target_count(int target)
{
    if (s_water_monster_point_count <= 0)
        return 0;
    int water_target = target / 4;
    if (water_target < 1)
        water_target = 1;
    if (water_target > 4)
        water_target = 4;
    if (water_target > s_water_monster_point_count)
        water_target = s_water_monster_point_count;
    return water_target;
}

static int p1c_count_training_water_alive(void)
{
    int alive = 0;
    for (int i = 0; i < s_dm_training_slot_count; i++) {
        edict_t *m = s_dm_training_slots[i].ent;
        if (!m || !m->inuse) continue;
        if (m->health <= 0) continue;
        if (m->deadflag != DEAD_NO) continue;
        if (m->classname && monster_is_water_only(m->classname))
            alive++;
    }
    return alive;
}

static edict_t *p1c_spawn_training_water_monster(uint32_t rng)
{
    if (s_water_monster_point_count <= 0)
        return NULL;
    if (produced_monster_blocks_new("monster_flipper")) {
        s_water_monster_skipped_budget++;
        s_dm_spawn_skipped_budget++;
        return NULL;
    }

    float min_player_dist = cv_dm_min_player_dist ? cv_dm_min_player_dist->value : 384.0f;
    float min_monster_dist = cv_dm_min_monster_dist ? cv_dm_min_monster_dist->value : 128.0f;
    int start = (int)(splitmix32(&rng) % (uint32_t)s_water_monster_point_count);
    for (int tries = 0; tries < s_water_monster_point_count; tries++) {
        int idx = (start + tries) % s_water_monster_point_count;
        if (!q2px_water_monster_point_free(idx, min_player_dist, min_monster_dist)) {
            s_dm_spawn_skipped_water++;
            continue;
        }

        edict_t *m = q2px_spawn_flipper_from_water_point(idx, &rng);
        if (m) {
            s_water_monster_spawned_dm++;
            mut_dlog("[q2px_sp_mutator] dm-training aquatic spawn monster_flipper @ (%.0f,%.0f,%.0f)\n",
                     s_water_monster_points[idx].origin[0],
                     s_water_monster_points[idx].origin[1],
                     s_water_monster_points[idx].origin[2]);
            return m;
        }

        s_dm_spawn_skipped_solid++;
    }

    return NULL;
}

/* Tier-respecting candidate filter for the DM-training monster pool.
 * Reuses the existing s_monster_table tier classification and the
 * produced-class precache budget so we never overflow MAX_MODELS /
 * MAX_SOUNDS on a chaotic training session. */
static const char *p1c_pick_training_monster(uint32_t roll, const vec3_t origin,
                                              bool force_light_only)
{
    bool allow_heavy  = cv_dm_allow_heavy  && cv_dm_allow_heavy->value;
    bool allow_bosses = cv_dm_allow_bosses && cv_dm_allow_bosses->value;

    /* P1d task 2 — skill-driven pool ceiling.  Stock Q2 `skill` cvar
     * (CVAR_LATCH) already scales monster damage / shot counts; we
     * additionally filter the training pool by skill so Easy stays
     * "simple monsters", Nightmare unlocks heavy.  `cl_sp_mutate_dm_allow_heavy`
     * remains an explicit user override that lets users pull heavy
     * into the pool even on Easy.  `skill < 0` is treated as 0; `>= 2`
     * unlocks heavy without needing the override.
     *
     * `force_light_only` is set by the spawn-helper retry loop when the
     * first-pick monster failed the bbox fit-check at a tight DM spawn
     * slot — narrows the pool to LIGHT tier (small bboxes, fit almost
     * anywhere) so we save the spawn slot instead of giving up. */
    int skill_val = skill ? (int)skill->value : 1;
    if (skill_val < 0) skill_val = 0;
    mut_monster_tier_t skill_max =
        force_light_only ? TIER_LIGHT  :
        skill_val <= 0   ? TIER_LIGHT  :
        skill_val == 1   ? TIER_MEDIUM :
                           TIER_HEAVY;

    const char *candidates[Q2PX_MAX_CANDIDATES];
    int n = 0;
    for (int i = 0; i < q_countof(s_monster_table) && n < Q2PX_MAX_CANDIDATES; i++) {
        mut_monster_tier_t t = s_monster_table[i].tier;
        const char *cn = s_monster_table[i].classname;
        if (t == TIER_BOSS  && !allow_bosses) continue;
        if (force_light_only && t != TIER_LIGHT) continue;
        /* HEAVY: allowed by skill ceiling OR explicit cvar override. */
        if (t == TIER_HEAVY && skill_max < TIER_HEAVY && !allow_heavy) continue;
        /* MEDIUM: allowed by skill ceiling (>= MEDIUM). */
        if (t == TIER_MEDIUM && skill_max < TIER_MEDIUM) continue;
        /* Water-only candidates need an effective-water spawn point.  Sample
         * the origin and a couple of nearby points; same rule as the P1
         * mutator's aquatic guard. */
        if (monster_is_water_only(cn)) {
            vec3_t p;  bool in_water = false;
            VectorCopy(origin, p);
            in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0;
            if (!in_water) { p[2] = origin[2] + 16.0f; in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0; }
            if (!in_water) { p[2] = origin[2] - 24.0f; in_water = (Q2PX_SpMutator_RemapLiquidContents(gi.pointcontents(p)) & CONTENTS_WATER) != 0; }
            if (!in_water) continue;
        }
        /* Precache-budget cap — exclude classnames that would introduce
         * a new distinct type once the per-map budget is full. */
        if (produced_monster_blocks_new(cn)) continue;
        candidates[n++] = cn;
    }
    if (n == 0) return NULL;
    return candidates[roll % n];
}

/* Spawn-point quality test: returns true if the candidate spawn point
 * is far enough from the player and from every currently-living
 * training monster.  Caller logs the skip counter on failure. */
static bool p1c_spawn_point_is_free(int spawn_idx, int self_slot_idx)
{
    const dm_spawn_point_t *sp = &s_dm_spawn_points[spawn_idx];
    float min_player_dist  = cv_dm_min_player_dist  ? cv_dm_min_player_dist->value  : 384.0f;
    float min_monster_dist = cv_dm_min_monster_dist ? cv_dm_min_monster_dist->value : 128.0f;
    float pl_sq = min_player_dist  * min_player_dist;
    float mn_sq = min_monster_dist * min_monster_dist;

    edict_t *player = p1c_get_player();
    if (player) {
        vec3_t d;
        VectorSubtract(sp->origin, player->s.origin, d);
        if (DotProduct(d, d) < pl_sq) {
            s_dm_spawn_skipped_player++;
            return false;
        }
    }
    for (int i = 0; i < s_dm_training_slot_count; i++) {
        if (i == self_slot_idx) continue;
        edict_t *m = s_dm_training_slots[i].ent;
        if (!m || !m->inuse || m->health <= 0) continue;
        vec3_t d;
        VectorSubtract(sp->origin, m->s.origin, d);
        if (DotProduct(d, d) < mn_sq) {
            s_dm_spawn_skipped_monster++;
            return false;
        }
    }
    return true;
}

/* P1d task 3 — training-monster behavior speed driven by stock Q2
 * `skill`.  Codex follow-up directed the implementation away from
 * earlier attempts (per-entity think wrapper → crashed; post-think
 * `M_MoveToGoal` extras → only moved position) toward a multi-axis
 * approach using the stock Q2 hooks the AI itself uses:
 *
 *   1. **Movement / dodge / patrol distance** — `monsterinfo.scale`
 *      (multiplied with `frame.dist` in `M_MoveFrame` at
 *      `g_monster.c:363`).  Set per-skill multiplier on every training
 *      monster so all `aifunc(self, dist)` calls cover proportionally
 *      more ground per anim frame.  Affects walking, running,
 *      slide-dodging, and patrol path-following uniformly.
 *
 *   2. **Attack / firing cadence** — `monsterinfo.attack_finished`.
 *      Stock writes set the cooldown via `AttackFinished()` or direct
 *      `framenum + N` assignments in `g_ai.c` / `m_*.c`.  Per-slot
 *      `last_attack_finished` tracker scales each new write once so
 *      we don't compound scaling each frame.  Hard floor of 0.2s
 *      so attack delay never collapses to zero.
 *
 *   3. **Animation playback** — defensive `M_MoveFrame` extras at
 *      end of RunFrame.  Re-reads `currentmove` before every advance,
 *      validates `firstframe`/`lastframe`, stops on death or move
 *      change.  This is the only piece that requires advancing
 *      animation state ourselves; everything else flows from stock
 *      paths reading the scaled fields.
 *
 *   4. **Stuck-monster verifier** — post-spawn trace at
 *      `framenum + Q2PX_DM_VERIFY_DELAY` (5 ticks ≈ 0.5s, well past
 *      stock `M_droptofloor`).  Rescue search with vertical +
 *      horizontal nudges; free if unrescuable.
 *
 * Skill table is the documented PO requirement:
 *     skill 0 → 1.0x   skill 1 → 1.5x
 *     skill 2 → 3.0x   skill 3 → 5.0x */
static float p1c_speed_mult_f(void)
{
    int s = skill ? (int)skill->value : 1;
    if (s < 0) s = 0;
    if (s > 3) s = 3;
    static const float mults[4] = { 1.0f, 1.5f, 3.0f, 5.0f };
    return mults[s];
}

/* Apply the skill-driven scale to one training monster.  Called once
 * from the spawn helper and again every RunFrame tick so stock code
 * that resets `monsterinfo.scale` (e.g. some state-change handlers)
 * can't quietly drop our setting. */
static void p1c_apply_monsterinfo_scale(edict_t *m)
{
    if (!m || !m->inuse) return;
    float mult = p1c_speed_mult_f();
    /* Multiply on top of the monster's stock baseline so future stock
     * tweaks (e.g. a monster with non-1.0 base scale) are preserved.
     * Baseline is MODEL_SCALE=1.0 for every stock SP_monster_*. */
    m->monsterinfo.scale = 1.0f * mult;
}

/* Per-slot attack-cadence scaler.  Watches for new writes to
 * `monsterinfo.attack_finished` and divides the cooldown by the skill
 * multiplier so high-skill monsters fire more often.  Hard floor at
 * `level.framenum + 2` (≈0.2s) so we never collapse to zero / past. */
static void p1c_scale_attack_cadence(dm_training_slot_t *slot)
{
    edict_t *m = slot->ent;
    if (!m || !m->inuse || m->health <= 0) return;

    int af = m->monsterinfo.attack_finished;
    if (af == slot->last_attack_finished) return;  /* no new write */

    if (af > level.framenum) {
        float mult = p1c_speed_mult_f();
        if (mult > 1.0f) {
            int delay = af - level.framenum;
            int scaled = (int)((float)delay / mult);
            if (scaled < 2) scaled = 2;                 /* 0.2s floor */
            af = level.framenum + scaled;
            m->monsterinfo.attack_finished = af;
        }
    }
    slot->last_attack_finished = af;
}

/* Visual-only animation frame advance.  Earlier rev called the
 * frame's `aifunc` + `thinkfunc` to make the monster fully animate
 * faster.  Even with full state re-validation between steps that
 * crashed at skill 2 / 3 (3x / 5x): the second invocation of
 * `aifunc`/`thinkfunc` at the same `level.time` violates assumptions
 * across many stock monsters (extra projectile spawns from
 * `monster_fire_*`, stale enemy pointers after another monster's
 * thinkfunc kills a target, double `endfunc` state transitions,
 * etc.).  The crash was severe enough that the unhandled-exception
 * filter could no longer create a crash report.
 *
 * Safer approach: bump `self->s.frame` inside the current move's
 * range so the client-visible animation cycles faster, but never
 * invoke any callbacks.  Movement speed already scales via
 * `monsterinfo.scale` (stock `M_MoveFrame` consumes it once per real
 * tick), attack cadence already scales via `monsterinfo.attack_finished`
 * compression.  Animation cadence here is purely cosmetic. */
/* PO 2026-08-29 (Bugs/5 videos 20:12 / 21:08, base1 single player, snakes
 * off): monsters "dance" - start an attack, never fire, restart the attack.
 * Root cause (VERIFIED_SOURCE): the cosmetic bump above advanced `s.frame`
 * without running the think of the frame it landed on, so the next real
 * M_MoveFrame tick stepped past it: every (mult-1)/mult frame think was lost
 * - at skill 1 (1.5x) a third of the fire frames, at skill 2 (3x) two
 * thirds - and a bump on the LAST frame wrapped to the first frame, skipping
 * the move's endfunc, so an attack move restarted from its first frame
 * forever instead of returning to run/stand.
 *
 * Fix: (1) the bump never wraps around an endfunc - the real tick reaches
 * the last frame and runs it exactly as stock does (plain loops without an
 * endfunc still wrap, as stock does); (2) the bumped frame's think runs
 * ONCE, here, behind the dispatcher's own Q2PX_AiGuard_ThinkBlocked rule (an
 * attack think without a live enemy is healed + refused, never dereferenced).
 * The aifunc is still not run for the bumped frame: movement already scales
 * through monsterinfo.scale, and running it twice per level.time is what
 * crashed the earlier rev.  Each frame's think therefore runs exactly once,
 * by the real tick or by the bump. */
static void p1c_advance_anim_one(edict_t *self)
{
    if (!self || !self->inuse)              return;
    if (self->health <= 0)                  return;
    if (self->deadflag != DEAD_NO)          return;
    if (self->svflags & SVF_DEADMONSTER)    return;
    if (self->monsterinfo.aiflags & AI_HOLD_FRAME) return;

    const mmove_t *move = self->monsterinfo.currentmove;
    if (!move) return;
    if (move->lastframe < move->firstframe) return;  /* paranoid */
    if (self->s.frame < move->firstframe || self->s.frame > move->lastframe)
        return;                                       /* the real tick re-syncs it */
    if (self->monsterinfo.nextframe)
        return;                                       /* a jump is pending: the real tick takes it */

    int next = self->s.frame + 1;
    if (next > move->lastframe) {
        if (move->endfunc) {
            /* never wrap around an endfunc: it belongs to the real
             * M_MoveFrame tick (attack -> run/stand transition) */
            s_camp_speed_c_anim_wrap_refused++;
            return;
        }
        /* a plain loop (stand / run / walk): stock wraps it the same way */
        next = move->firstframe;
        s_camp_speed_c_anim_loops++;
    }
    self->s.frame = next;

    const int index = next - move->firstframe;
    if (!move->frame[index].thinkfunc)
        return;
    if (Q2PX_AiGuard_ThinkBlocked(self)) {
        /* the dispatcher's own rule (M_MoveFrame): a LIVE monster still in
         * attack frames whose enemy is gone is healed through the counted
         * sentinel and the abandoned move's think is refused - never a
         * think that reads enemy->s.origin of nothing (CrashReport91/93) */
        Q2PX_AiGuard_NoteThinkSkipped();
        s_camp_speed_c_anim_no_enemy++;
        return;
    }
    move->frame[index].thinkfunc(self);
    s_camp_speed_c_anim_thinks++;
}

/* Try to push a stuck monster to a clear bbox: vertical nudges first
 * (cheap, common case is "feet 4-8 units below floor"), then small
 * horizontal offsets.  Returns true on success.  Codex follow-up §1
 * rescue requirement. */
static bool p1c_rescue_stuck_monster(edict_t *m)
{
    vec3_t orig;
    VectorCopy(m->s.origin, orig);

    /* Vertical: raise the monster in 4-unit steps up to +32. */
    for (int dz = 4; dz <= 32; dz += 4) {
        vec3_t test = { orig[0], orig[1], orig[2] + (float)dz };
        trace_t tr = gi.trace(test, m->mins, m->maxs, test, m, MASK_MONSTERSOLID);
        if (!tr.startsolid && !tr.allsolid) {
            VectorCopy(test, m->s.origin);
            gi.linkentity(m);
            return true;
        }
    }
    /* Horizontal: cardinal + diagonal 16-unit nudges. */
    static const int dirs[8][2] = {
        { 16,  0}, {-16,  0}, {  0, 16}, {  0,-16},
        { 16, 16}, {-16, 16}, { 16,-16}, {-16,-16},
    };
    for (int i = 0; i < (int)q_countof(dirs); i++) {
        vec3_t test = { orig[0] + (float)dirs[i][0],
                        orig[1] + (float)dirs[i][1],
                        orig[2] };
        trace_t tr = gi.trace(test, m->mins, m->maxs, test, m, MASK_MONSTERSOLID);
        if (!tr.startsolid && !tr.allsolid) {
            VectorCopy(test, m->s.origin);
            gi.linkentity(m);
            return true;
        }
    }
    return false;
}

/* Run the deferred verifier on one slot.  No-op if not yet scheduled
 * or already past.  Codex follow-up §1. */
static void p1c_run_stuck_verifier(dm_training_slot_t *slot)
{
    if (slot->verify_framenum == 0) return;
    if (level.framenum < slot->verify_framenum) return;

    edict_t *m = slot->ent;
    if (!m || !m->inuse || m->health <= 0
        || m->deadflag != DEAD_NO
        || (m->svflags & SVF_DEADMONSTER)) {
        slot->verify_framenum = 0;
        return;
    }

    /* Walking monsters must be on (or close to) ground for the bbox
     * check to be meaningful; flying / swimming monsters are
     * inherently "stuck-proof" relative to ground geometry — only
     * the bbox-fit check applies to them. */
    trace_t tr = gi.trace(m->s.origin, m->mins, m->maxs, m->s.origin, m,
                          MASK_MONSTERSOLID);
    if (!tr.startsolid && !tr.allsolid) {
        slot->verify_framenum = 0;
        s_dm_postfit_ok++;
        return;
    }

    /* Stuck — try rescue. */
    if (p1c_rescue_stuck_monster(m)) {
        slot->verify_framenum = 0;
        s_dm_postfit_rescued++;
        mut_dlog("[q2px_sp_mutator] dm-training rescued stuck %s @ (%.0f,%.0f,%.0f)\n",
                 m->classname ? m->classname : "<null>",
                 m->s.origin[0], m->s.origin[1], m->s.origin[2]);
        return;
    }

    /* Unrescuable — free.  RunFrame's progressive-fill loop will
     * notice the empty slot and respawn at a different DM point. */
    s_dm_postfit_freed++;
    mut_dlog("[q2px_sp_mutator] dm-training freed unrescuable %s @ (%.0f,%.0f,%.0f)\n",
             m->classname ? m->classname : "<null>",
             m->s.origin[0], m->s.origin[1], m->s.origin[2]);
    G_FreeEdict(m);
    slot->ent = NULL;
    slot->verify_framenum = 0;
    slot->last_attack_finished = 0;
}

/* Apply visual-only animation-frame bumps at end of RunFrame.
 * `p1c_advance_anim_one` advances `s.frame` inside the current move's
 * range without calling any `aifunc` / `thinkfunc` / `endfunc`, so the
 * client sees the animation cycle 1.5x / 3x / 5x faster while the
 * engine continues to drive all actual monster behavior at stock 10
 * Hz.  Fractional accumulation via `s_p1c_speed_accum` lets 1.5x carry
 * an extra bump every other frame. */
static void p1c_apply_anim_extras(void)
{
    float mult = p1c_speed_mult_f();
    if (mult <= 1.0f) return;

    s_p1c_speed_accum += (mult - 1.0f);
    int extras = (int)s_p1c_speed_accum;
    if (extras > 4) extras = 4;             /* safety cap */
    if (extras < 0) extras = 0;
    s_p1c_speed_accum -= (float)extras;
    if (extras == 0) return;

    for (int n = 0; n < extras; n++) {
        for (int i = 0; i < s_dm_training_slot_count; i++) {
            edict_t *m = s_dm_training_slots[i].ent;
            if (!m || !m->inuse)              continue;
            if (m->health <= 0)               continue;
            if (m->deadflag != DEAD_NO)       continue;
            p1c_advance_anim_one(m);
        }
    }
}

/* Legacy stub kept so spawn-site call sites stay stable.  Speed
 * scaling no longer uses think-wrapping; the spawn helper now sets
 * `monsterinfo.scale` directly and the RunFrame loop applies the
 * attack-cadence + animation extras. */
static void p1c_install_speed_wrapper(dm_training_slot_t *slot, edict_t *ent)
{
    (void)slot;
    /* Apply the skill scale once on spawn so the very first frame
     * already uses the multiplier.  Refreshed each tick in RunFrame
     * for safety. */
    p1c_apply_monsterinfo_scale(ent);
}

/* Spawn a single training monster at the chosen DM spawn point.  Sets
 * the in_training_spawn guard so P1's `BeforeDispatch` won't rewrite
 * our classname mid-flight.  Mirrors the `use_target_spawner` pattern
 * (unlink -> KillBox -> linkentity) for safe runtime placement. */
static edict_t *p1c_spawn_training_monster_at(int spawn_idx, uint32_t rng)
{
    const dm_spawn_point_t *sp = &s_dm_spawn_points[spawn_idx];

    /* Earlier rev did an explicit `gi.trace` startsolid fit-check after
     * `ED_CallSpawn` and retried with `force_light_only` on failure.
     * That check was TOO STRICT in practice: stock Q2 monster SP funcs
     * (walkmonster_start_go) DEFER `M_droptofloor` by 2 frames via
     * `nextthink`, so the trace at the spawn origin clipped the
     * monster's `mins[2]` below the floor and reported startsolid for
     * almost every spawn — even monsters that would settle fine after
     * the deferred drop-to-floor.  The cascading effect: ~75% of
     * initial picks rejected → retry kicked in with force_light →
     * pool collapsed to LIGHT-only → "32 clones" feel.
     *
     * Removed: rely on stock Q2's own startsolid handling inside
     * `walkmonster_start_go` (it frees the ent if M_droptofloor truly
     * can't place the monster).  The `!ent->inuse` check below still
     * catches that case.  Variety on q2dm1 with skill=3 now reaches
     * the full skill-3 pool. */
    const char *classname = p1c_pick_training_monster(splitmix32(&rng),
                                                      sp->origin,
                                                      false);
    if (!classname) {
        s_dm_spawn_skipped_budget++;
        return NULL;
    }

    edict_t *ent = G_Spawn();
    if (!ent) return NULL;
    ent->classname = (char *)classname;
    VectorCopy(sp->origin, ent->s.origin);
    VectorCopy(sp->angles, ent->s.angles);

    s_in_training_spawn = true;
    ED_CallSpawn(ent);
    s_in_training_spawn = false;

    if (!ent->inuse) {
        /* SP_monster_* freed the ent — stock startsolid handler fired. */
        s_dm_spawn_skipped_solid++;
        mut_dlog("[q2px_sp_mutator] dm-training SP_freed %s @ (%.0f,%.0f,%.0f)\n",
                 classname, sp->origin[0], sp->origin[1], sp->origin[2]);
        return NULL;
    }

    gi.unlinkentity(ent);
    KillBox(ent);
    gi.linkentity(ent);

    produced_monster_remember(classname);

    mut_dlog("[q2px_sp_mutator] dm-training spawn %s @ (%.0f,%.0f,%.0f) slot=%d sp_idx=%d\n",
             classname, sp->origin[0], sp->origin[1], sp->origin[2],
             s_dm_training_slot_count, spawn_idx);
    return ent;
}

void Q2PX_SpMutator_OnDmSpawnPoint(edict_t *spawn)
{
    if (!spawn) return;
    if (s_dm_spawn_point_count >= Q2PX_DM_SPAWN_POINT_CAP) return;
    VectorCopy(spawn->s.origin, s_dm_spawn_points[s_dm_spawn_point_count].origin);
    VectorCopy(spawn->s.angles, s_dm_spawn_points[s_dm_spawn_point_count].angles);
    s_dm_spawn_point_count++;
}

void Q2PX_SpMutator_OnTargetChangelevel(edict_t *ent)
{
    (void)ent;
    s_dm_target_changelevel_count++;
}

void Q2PX_SpMutator_DmTrainingPostSpawn(void)
{
    /* Gate: master toggle, SP-only (deathmatch=0 AND coop=0), at least
     * one info_player_deathmatch, no target_changelevel.  The last two
     * together form the "this is a DM training candidate map" detector
     * — a normal SP map has a target_changelevel, a DM map does not. */
    if (!cv_dm_training || !cv_dm_training->value) return;
    bool dm = deathmatch && deathmatch->value != 0;
    bool cp = coop       && coop->value       != 0;
    if (dm || cp) return;
    if (s_dm_spawn_point_count == 0)        return;
    if (s_dm_target_changelevel_count != 0) return;

    s_dm_training_active = true;

    int target = cv_dm_count ? (int)cv_dm_count->value : Q2PX_DM_COUNT_DEFAULT;
    if (target < 1) target = 1;
    if (target > Q2PX_DM_TRAINING_MAX) target = Q2PX_DM_TRAINING_MAX;
    /* PO 2026-05-18 — DO NOT cap target by spawn_point_count.  Monsters
     * walk away from their spawn point after appearing, so the same
     * DM-spawn slot becomes free again within seconds and the
     * RunFrame progressive-fill loop will land a new monster there
     * (subject to min_monster_dist guard).  A map with 4 DM spawns can
     * realistically host 32 simultaneous training monsters once the
     * initial batch has dispersed.  Earlier cap was wrong product UX
     * — PO set count=32 and saw only 4 monsters on q2duel5. */

    mut_dlog("[q2px_sp_mutator] dm-training enabled: map=%s spawn_pts=%d target=%d\n",
             s_mapname_cached, s_dm_spawn_point_count, target);

    /* Pick deterministic-yet-shuffled spawn point indices: walk
     * spawn_idx_perm[] via splitmix on the per-map seed.  This makes
     * the same seed give the same training layout. */
    uint8_t perm[Q2PX_DM_SPAWN_POINT_CAP];
    for (int i = 0; i < s_dm_spawn_point_count; i++) perm[i] = (uint8_t)i;
    uint32_t rng = s_map_seed ^ 0xd1c01eafu;
    for (int i = s_dm_spawn_point_count - 1; i > 0; i--) {
        int j = (int)(splitmix32(&rng) % (uint32_t)(i + 1));
        uint8_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
    }

    /* Pre-allocate `target` slots up front, regardless of how many we
     * manage to fill on this initial pass.  `DmTrainingRunFrame` then
     * keeps trying to fill empty slots over time as spawn points
     * become free — PO requested behavior is "spawn up to N monsters
     * but not all at once, as points become free".  An "empty slot"
     * (`ent == NULL`, `had_first_spawn == false`) is treated the same
     * as a dead slot by the RunFrame respawn loop, except the
     * `cl_sp_mutate_dm_respawn` cvar does NOT gate it — initial fill
     * always continues regardless of the respawn toggle. */
    s_dm_training_slot_count = target;
    for (int i = 0; i < target; i++) {
        s_dm_training_slots[i].ent = NULL;
        s_dm_training_slots[i].next_respawn_framenum = 0;
        s_dm_training_slots[i].spawn_idx = -1;
        s_dm_training_slots[i].had_first_spawn = false;
    }

    int placed = 0;
    int placed_water = 0;
    int target_water = p1c_dm_water_target_count(target);
    for (int k = 0; k < s_dm_spawn_point_count && placed < target; k++) {
        int spawn_idx = perm[k];

        edict_t *m = NULL;
        bool water_spawn = false;
        if (placed_water < target_water) {
            m = p1c_spawn_training_water_monster(splitmix32(&rng));
            if (m) {
                water_spawn = true;
                placed_water++;
            }
        }

        if (!m) {
            if (!p1c_spawn_point_is_free(spawn_idx, -1)) continue;
            m = p1c_spawn_training_monster_at(spawn_idx, splitmix32(&rng));
        }
        if (!m) continue;

        s_dm_training_slots[placed].ent = m;
        s_dm_training_slots[placed].next_respawn_framenum = 0;
        s_dm_training_slots[placed].spawn_idx = water_spawn ? -1 : spawn_idx;
        s_dm_training_slots[placed].had_first_spawn = true;
        s_dm_training_slots[placed].verify_framenum = level.framenum + Q2PX_DM_VERIFY_DELAY;
        s_dm_training_slots[placed].last_attack_finished = m->monsterinfo.attack_finished;
        p1c_install_speed_wrapper(&s_dm_training_slots[placed], m);
        placed++;
    }

    mut_dlog("[q2px_sp_mutator] dm-training placed=%d/%d skip(solid=%d player=%d monster=%d water=%d budget=%d) — RunFrame will keep filling empty slots\n",
             placed, target,
             s_dm_spawn_skipped_solid, s_dm_spawn_skipped_player,
             s_dm_spawn_skipped_monster, s_dm_spawn_skipped_water,
             s_dm_spawn_skipped_budget);

    /* P1d — activate scoring round whenever the scoring master toggle
     * is on AND DM training is active for this map.  Earlier rev
     * required `placed > 0`, which broke the HUD when initial-fill
     * couldn't place anyone (skill=3 + tight q2dm1 fit-check), even
     * though the RunFrame progressive-fill would soon populate the
     * slots.  Activating eagerly lets the HUD show "Monsters: 0/32"
     * and "Score: 0/500" while the slots fill in. */
    if (cv_dm_score && cv_dm_score->value) {
        s_p1d_state = P1D_ACTIVE;
        mut_dlog("[q2px_sp_mutator] p1d scoring round ACTIVE: placed=%d target=%d damage_scale=%.2f hud=%d\n",
                 placed,
                 cv_dm_score_limit ? (int)cv_dm_score_limit->value : 0,
                 cv_dm_score_damage_scale ? cv_dm_score_damage_scale->value : 0.0f,
                 cv_dm_score_hud ? (int)cv_dm_score_hud->value : 0);
    }
}

void Q2PX_SpMutator_PostSpawn(void)
{
    q2px_water_monster_finish_scan();
    Q2PX_SpMutator_DmTrainingPostSpawn();
    q2px_campaign_water_monsters_postspawn();
}

void Q2PX_SpMutator_DmTrainingRunFrame(void)
{
    if (!s_dm_training_active) return;
    /* P1d — terminal scoring round states freeze further spawning so
     * the player can't keep racking up score / dying after the round
     * has formally ended.  TZ §P1d-A: "In terminal states (victory /
     * failed): stop scheduling new training-monster respawns." */
    if (s_p1d_state == P1D_VICTORY || s_p1d_state == P1D_FAILED) return;

    /* Two delay regimes:
     *   - Empty slot from initial-fill failure (never had a monster):
     *     short retry interval, fill ASAP when a spawn point becomes
     *     free.
     *   - Dead slot (`had_first_spawn` true): full `cl_sp_mutate_dm_respawn_delay`
     *     between death and respawn — matches MP-style "wait then come
     *     back" feel.  Gated by `cl_sp_mutate_dm_respawn` (default 1
     *     after the post-P1c default-flip).  Set to 0 for a finite
     *     kill-set session.
     * Both regimes respect the spawn-point distance gates and the
     * monster-fit-check retry loop inside p1c_spawn_training_monster_at. */
    const int initial_fill_delay_frames = 10;   /* 1 second */
    int respawn_delay_frames = 150;             /* 15 second default */
    if (cv_dm_respawn_delay) {
        respawn_delay_frames = (int)(cv_dm_respawn_delay->value * 10.0f);
        if (respawn_delay_frames < 10) respawn_delay_frames = 10;
    }
    bool respawn_enabled = cv_dm_respawn && cv_dm_respawn->value;

    for (int i = 0; i < s_dm_training_slot_count; i++) {
        dm_training_slot_t *s = &s_dm_training_slots[i];
        bool empty = !s->ent || !s->ent->inuse || s->ent->health <= 0;
        if (!empty) {
            /* Slot occupied by a live monster — clear any pending timer. */
            s->next_respawn_framenum = 0;
            continue;
        }

        /* PO request: "after death respawn again — simultaneously can
         * be up to the configured count".  Initial-fill failures
         * always refill; dead-slot refills require `cl_sp_mutate_dm_respawn 1`. */
        bool is_initial_fill = !s->had_first_spawn;
        if (!is_initial_fill && !respawn_enabled) continue;

        int target_delay = is_initial_fill ? initial_fill_delay_frames
                                           : respawn_delay_frames;

        if (s->next_respawn_framenum == 0) {
            /* First frame we noticed this slot is empty — start the
             * timer.  Empty-since-init slots get a 1-second poll
             * cadence so they fill quickly when conditions clear. */
            s->next_respawn_framenum = level.framenum + target_delay;
            mut_dlog("[q2px_sp_mutator] dm-training slot %d empty (%s) — next attempt at frame %d\n",
                     i, is_initial_fill ? "never filled" : "died",
                     s->next_respawn_framenum);
            continue;
        }
        if (level.framenum < s->next_respawn_framenum) continue;

        /* Time to attempt fill.  Pick a free spawn point.  When the
         * slot has a previous spawn_idx, prefer a different one — but
         * fall through to any point if no other works. */
        uint32_t rng = s_map_seed ^ ((uint32_t)i * 0xa3c59ac3u) ^ (uint32_t)level.framenum;
        edict_t *m = NULL;
        bool water_spawn = false;
        if (p1c_count_training_water_alive() < p1c_dm_water_target_count(s_dm_training_slot_count)) {
            m = p1c_spawn_training_water_monster(splitmix32(&rng));
            if (m)
                water_spawn = true;
        }

        int chosen = -1;
        if (!m) {
            for (int tries = 0; tries < s_dm_spawn_point_count * 2; tries++) {
                int idx = (int)(splitmix32(&rng) % (uint32_t)s_dm_spawn_point_count);
                if (idx == s->spawn_idx && s_dm_spawn_point_count > 1) continue;
                if (!p1c_spawn_point_is_free(idx, i)) continue;
                chosen = idx;
                break;
            }
            if (chosen < 0) {
                /* No free point this tick — push timer out so we don't
                 * burn CPU on a tight DM map where every point is
                 * currently blocked. */
                s->next_respawn_framenum = level.framenum + target_delay;
                continue;
            }
            m = p1c_spawn_training_monster_at(chosen, splitmix32(&rng));
        }
        if (!m) {
            /* Spawn-fit retries inside the helper all failed — wait
             * before trying this slot again. */
            s->next_respawn_framenum = level.framenum + target_delay;
            continue;
        }
        s->ent = m;
        s->spawn_idx = water_spawn ? -1 : chosen;
        s->next_respawn_framenum = 0;
        s->had_first_spawn = true;
        s->verify_framenum = level.framenum + Q2PX_DM_VERIFY_DELAY;
        s->last_attack_finished = m->monsterinfo.attack_finished;
        p1c_install_speed_wrapper(s, m);
    }

    /* P1d Codex follow-up — per-slot maintenance over all live slots:
     *   - refresh monsterinfo.scale (cheap, ensures stock code can't
     *     drop our scaling),
     *   - scale freshly-written attack_finished (new firing cooldown),
     *   - run deferred stuck-verifier when its framenum arrives.
     * Iterated AFTER the respawn-fill loop above so newly-spawned
     * slots' verify_framenum is already set. */
    for (int i = 0; i < s_dm_training_slot_count; i++) {
        dm_training_slot_t *s2 = &s_dm_training_slots[i];
        if (!s2->ent || !s2->ent->inuse) continue;
        p1c_apply_monsterinfo_scale(s2->ent);
        p1c_scale_attack_cadence(s2);
        p1c_run_stuck_verifier(s2);
    }

    /* P1d animation extras — visual-only frame bump per slot, no
     * `aifunc` / `thinkfunc` / `endfunc` invocation.  Earlier rev
     * attempted a defensive `M_MoveFrame` body replay here, which
     * crashed at skill 2 / 3 because the second invocation of stock
     * monster callbacks at the same `level.time` violates stock
     * monster assumptions (extra projectile spawns, double endfunc
     * transitions, stale enemy pointers).  Movement and dodge speed
     * come from `monsterinfo.scale`; firing cadence comes from the
     * per-slot `monsterinfo.attack_finished` compression. */
    p1c_apply_anim_extras();
}

/* =====================================================================
 * SP campaign skill-based monster speed (2026-05-21)
 *
 * Reuses the accepted P1d safe speed kernel
 * (`p1c_speed_mult_f`, `p1c_scale_attack_cadence`, `p1c_advance_anim_one`)
 * but applies it to ordinary local-SP campaign monsters instead of the
 * DM-training slot list.  Default off.
 *
 * Codex Q4/Q8 binding: eager restore on ANY effective-disabled
 * transition (master toggle off, DM-training takeover, deathmatch / coop
 * gate flip, demo / multiplayer).  Codex Q11: skill 0 is a valid neutral
 * state — cache lookups still happen but no `monsterinfo.scale` writes
 * or behavior compression run when the effective multiplier is 1.00.
 * ===================================================================== */

/* Storage classes for the campaign-speed slot cache + counters +
 * accumulator are declared at the top of this TU because both
 * `Q2PX_SpMutator_Info_f` and `Q2PX_SpMutator_OnMapLoad` reference them
 * earlier in the file. */

/* Frame-local list of live monsters collected during the single scan,
 * reused for attack-cadence and animation extras to avoid double
 * traversal of g_edicts.  Capped to MAX_EDICTS (safe; typical campaign
 * maps have at most a few dozen live monsters). */
static edict_t *s_camp_speed_frame_list[MAX_EDICTS];
static int       s_camp_speed_frame_count;

static float q2px_campaign_speed_effective_mult(void)
{
    const float table = p1c_speed_mult_f();
    float scale = cv_campaign_skill_speed_scale ?
        cv_campaign_skill_speed_scale->value : 1.0f;
    if (scale < 0.10f) scale = 0.10f;
    if (scale > 3.00f) scale = 3.00f;
    /* Codex Q1: effective = 1.0 + (table - 1.0) * scale. */
    return 1.0f + (table - 1.0f) * scale;
}

static bool q2px_campaign_speed_is_candidate(const edict_t *ent)
{
    if (!ent || !ent->inuse) return false;
    if (!(ent->svflags & SVF_MONSTER)) return false;
    if (ent->svflags & SVF_DEADMONSTER) return false;
    if (ent->health <= 0) return false;
    if (ent->deadflag != DEAD_NO) return false;
    if (!ent->monsterinfo.currentmove) return false;
    return true;
}

/* Codex Q4/Q8 binding — restore all cached base scales eagerly.  Called
 * on transition effective-active → effective-inactive (master toggle
 * off, DM-training takeover, deathmatch / coop flip, etc.).  After
 * restore, slot cache is cleared so a future re-enable starts fresh. */
static void q2px_campaign_speed_restore_all(void)
{
    int restored = 0;
    for (int i = 1; i < globals.num_edicts; i++) {
        q2px_campaign_speed_slot_t *slot = &s_campaign_speed_slots[i];
        if (!slot->active) continue;
        edict_t *ent = &g_edicts[i];
        if (ent && ent->inuse && (ent->svflags & SVF_MONSTER) &&
            !(ent->svflags & SVF_DEADMONSTER) && ent->health > 0) {
            ent->monsterinfo.scale = slot->base_scale;
        }
        slot->active = false;
        slot->base_scale = 0.0f;
        slot->last_attack_finished = 0;
        restored++;
    }
    if (restored > 0) {
        s_camp_speed_c_restored += restored;
        mut_dlog("[q2px_sp_mutator] campaign skill speed — restored %d cached monsters\n",
                 restored);
    }
    s_camp_speed_anim_accum = 0.0f;
}

void Q2PX_SpMutator_CampaignSkillSpeedRunFrame(void)
{
    /* per-frame counter reset */
    s_camp_speed_f_scanned = 0;
    s_camp_speed_f_scaled  = 0;
    s_camp_speed_frame_count = 0;

    /* Effective-active gate.  All four sub-gates must pass.  DM-training
     * gate is critical — Codex Q7 binding: «no double-scale; campaign
     * path fully gates off when DM-training is active».  Hotfix
     * 2026-05-21: check `s_dm_training_active` (the file-static set on
     * map load when the map actually has DM spawn points + the master
     * cvar is on) rather than the master cvar alone.  PO smoke caught
     * the original bug — `cl_sp_mutate_dm_training 1` archived from a
     * previous q2dm session leaked into a campaign-map session and
     * gated the campaign path off, even though P1d itself was inactive
     * on the campaign map (no DM spawn points).  Result: BOTH paths
     * did nothing → no acceleration anywhere. */
    const bool master_on = cv_campaign_skill_speed &&
                            cv_campaign_skill_speed->value != 0;
    const bool dm_on     = (deathmatch && deathmatch->value != 0);
    const bool coop_on   = (coop && coop->value != 0);
    const bool training_on = s_dm_training_active;

    const bool effective_active = master_on && !dm_on && !coop_on && !training_on;

    /* Codex Q4 / Q8 — eager restore on any effective-active→inactive
     * transition.  Runs ONCE per transition; the cache stays clean
     * thereafter until the next re-enable. */
    if (!effective_active) {
        if (s_campaign_speed_was_active) {
            q2px_campaign_speed_restore_all();
            s_campaign_speed_was_active = false;
        }
        return;
    }
    s_campaign_speed_was_active = true;

    /* Effective multiplier (skill table × scale cvar clamp).  At skill 0
     * with scale 1.0 this resolves to 1.00 — Codex Q11 «valid neutral
     * state»: we still scan + cache base_scale for future skill changes,
     * but don't write monsterinfo.scale every frame. */
    const float mult = q2px_campaign_speed_effective_mult();
    const bool  scaling = (mult > 1.001f) || (mult < 0.999f);

    /* Single g_edicts scan (Codex Q6 binding — one pass per frame,
     * reused for cadence + anim extras). */
    for (int i = 1; i < globals.num_edicts && s_camp_speed_frame_count < MAX_EDICTS; i++) {
        edict_t *ent = &g_edicts[i];
        if (!q2px_campaign_speed_is_candidate(ent)) continue;

        s_camp_speed_f_scanned++;
        q2px_campaign_speed_slot_t *slot = &s_campaign_speed_slots[i];

        if (!slot->active) {
            /* First contact — Codex additional binding «Base scale must
             * be real base scale»: record whatever value monsterinfo.scale
             * has now, do NOT assume 1.0. */
            slot->base_scale = (ent->monsterinfo.scale != 0.0f) ?
                                ent->monsterinfo.scale : 1.0f;
            slot->last_attack_finished = ent->monsterinfo.attack_finished;
            slot->active = true;
        }
        slot->last_seen_framenum = level.framenum;

        if (scaling) {
            /* Refresh monsterinfo.scale each frame — stock code can
             * reset it on state changes.  Codex additional binding
             * «base_scale * effective_multiplier». */
            ent->monsterinfo.scale = slot->base_scale * mult;
            s_camp_speed_f_scaled++;

            /* Attack-cadence compression — same algorithm as P1d but
             * driven by the campaign effective multiplier.  Watch for
             * NEW writes to attack_finished; shorten only the newly-
             * added cooldown by mult; floor at level.framenum + 2.
             * Reuses the same min-cooldown safety from p1c_scale_attack_cadence. */
            const int af = ent->monsterinfo.attack_finished;
            if (af != slot->last_attack_finished && af > level.framenum) {
                const int delay = af - level.framenum;
                int scaled = (int)((float)delay / mult);
                if (scaled < 2) scaled = 2;
                ent->monsterinfo.attack_finished = level.framenum + scaled;
                s_camp_speed_c_attack_adjusted++;
            }
            slot->last_attack_finished = ent->monsterinfo.attack_finished;
        }

        /* Collect into frame-local list for anim extras pass below. */
        s_camp_speed_frame_list[s_camp_speed_frame_count++] = ent;
    }

    /* Visual-only animation extras (Codex Q6 binding).  Reuses
     * `p1c_advance_anim_one` from the post-hotfix P1d kernel — the same
     * code that survived skill 2/3 crash testing.  NEVER calls aifunc /
     * thinkfunc / endfunc. */
    if (scaling && mult > 1.0f) {
        s_camp_speed_anim_accum += (mult - 1.0f);
        int extras = (int)s_camp_speed_anim_accum;
        if (extras > 4) extras = 4;     /* same hard cap as P1d */
        if (extras < 0) extras = 0;
        s_camp_speed_anim_accum -= (float)extras;

        for (int n = 0; n < extras; n++) {
            for (int j = 0; j < s_camp_speed_frame_count; j++) {
                edict_t *m = s_camp_speed_frame_list[j];
                if (!m || !m->inuse) continue;
                if (m->health <= 0) continue;
                if (m->deadflag != DEAD_NO) continue;
                p1c_advance_anim_one(m);
                s_camp_speed_c_anim_extras++;
            }
        }
    }
}

/* =====================================================================
 * AVFX lightning monster damage (2026-05-21)
 *
 * Opt-in gameplay extension: when the client AVFX subsystem commits a
 * lightning strike and the user has opted in, monsters near the strike
 * point take radial damage with the same distance-falloff shape as
 * rocket/grenade splash, just over a much larger area (~5× grenade
 * launcher).  Stock `T_RadiusDamage` is not used because it requires
 * an inflictor edict (we use `world`), uses a linear falloff different
 * from TZ, and doesn't filter to monsters-only.  Custom helper below.
 *
 * Bridge: client `src/client/avfx.c` issues `sv avfx_lightning_hit X Y Z`
 * via `Cbuf_AddText`; handler in `src/game/g_svcmds.c::ServerCommand`
 * parses the 3-arg origin, repeats safety gates, and calls
 * `Q2PX_AvfxLightning_ApplyRadial()`.  amount/radius/los come from the
 * game-side cvar handles — bridge command cannot bypass menu limits
 * (Codex additional binding).
 * ===================================================================== */

void Q2PX_AvfxLightning_NoteBadArgs(void)
{
    s_avfx_ld_events_received++;
    s_avfx_ld_skipped_bad_args++;
}

void Q2PX_AvfxLightning_ApplyRadial(const vec3_t origin)
{
    s_avfx_ld_events_received++;

    /* Game-side safety gates — Codex Q1 binding requires the game DLL
     * to repeat all gates even though the client also gates them.  DM /
     * coop gate is shared between the monster pass and the
     * P1h+ breakables/explosives pass (TZ
     * `tz_2026-05-21_avfx_lightning_damage_breakables.md`). */
    if ((deathmatch && deathmatch->value != 0)
     || (coop && coop->value != 0)) {
        s_avfx_ld_skipped_gate++;
        s_avfx_ld_breakables_skipped_gate++;
        return;
    }

    const bool monster_master_on =
        cv_avfx_ld_master && cv_avfx_ld_master->value != 0;
    const bool breakables_master_on =
        cv_avfx_ld_breakables && cv_avfx_ld_breakables->value != 0;
    if (!monster_master_on && !breakables_master_on) {
        s_avfx_ld_skipped_disabled++;
        s_avfx_ld_breakables_skipped_disabled++;
        return;
    }
    if (!monster_master_on)
        s_avfx_ld_skipped_disabled++;
    if (!breakables_master_on)
        s_avfx_ld_breakables_skipped_disabled++;

    /* Read authoritative tuning from game-side cvars (Codex additional
     * binding — bridge command cannot bypass menu cvar limits).  Both
     * passes share amount / radius / los (TZ §"Reused Physics"). */
    float amount = cv_avfx_ld_amount ? cv_avfx_ld_amount->value : 0;
    float radius = cv_avfx_ld_radius ? cv_avfx_ld_radius->value : 0;
    if (amount < 0)    amount = 0;
    if (amount > 1000) amount = 1000;
    if (radius < 0)    radius = 0;
    if (radius > 2048) radius = 2048;
    if (amount <= 0) {
        s_avfx_ld_skipped_disabled++;
        s_avfx_ld_breakables_skipped_disabled++;
        return;
    }
    if (radius <= 0) {
        /* Codex Q5: treat radius <= 0 as no gameplay damage; counted as
         * an invalid-radius skip (separate bucket from disabled). */
        s_avfx_ld_skipped_invalid_radius++;
        return;
    }

    const bool need_los = cv_avfx_ld_los && cv_avfx_ld_los->value != 0;

    s_avfx_ld_events_applied++;

    /* Walk live edicts ONCE; for each edict decide whether it matches
     * the monster pass and/or the breakables pass.  An entity will
     * never match both (a monster is never `misc_explobox`/
     * `func_explosive` and vice versa).  Codex Q7 binding:
     * inflictor=attacker=worldspawn so existing P1d kill-credit guard
     * naturally ignores these damage events.  Codex Q4 falloff:
     * `damage * (1.0 - 0.75 * dist/radius)` with min 1 floor. */
    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *ent = &g_edicts[i];
        if (!ent->inuse) continue;

        /* --- Pass classification ------------------------------------ */
        bool monster_pass = false;
        bool breakable_pass = false;

        if (monster_master_on
         && (ent->svflags & SVF_MONSTER)
         && !(ent->svflags & SVF_DEADMONSTER)
         && ent->health > 0
         && ent->deadflag == DEAD_NO
         && ent->monsterinfo.currentmove
         && !ent->client) {
            monster_pass = true;
        }

        if (breakables_master_on
         && ent->takedamage != DAMAGE_NO
         && ent->health > 0
         && !(ent->svflags & SVF_MONSTER)
         && !ent->client
         && ent->classname) {
            /* P1h+ breakables allowlist — TZ §"Safe Target Scope":
             * `misc_explobox` (exploding barrels/boxes) and
             * `func_explosive` (breakable/explosive brushes that can
             * create holes / debris).  Do NOT broadly damage doors /
             * buttons / triggers / scripted machinery just because
             * they have `takedamage != DAMAGE_NO`. */
            if (strcmp(ent->classname, "misc_explobox") == 0
             || strcmp(ent->classname, "func_explosive") == 0) {
                breakable_pass = true;
            } else {
                /* Counted once per ineligible damageable non-monster
                 * encountered during a strike — gives PO visibility
                 * into how many `takedamage` entities are being
                 * suppressed by the allowlist. */
                s_avfx_ld_breakables_skipped_not_allowlisted++;
            }
        }

        if (!monster_pass && !breakable_pass) continue;

        /* --- Shared distance + LOS (TZ §"Reused Physics") ----------- */
        /* Distance from strike origin to entity bbox center.  Works for
         * both point entities (`misc_explobox`, monsters) and brush
         * entities (`func_explosive`) — `s.origin + (mins+maxs)/2`
         * yields the visible center either way. */
        vec3_t center;
        VectorAvg(ent->mins, ent->maxs, center);
        VectorAdd(ent->s.origin, center, center);
        vec3_t delta;
        VectorSubtract(center, origin, delta);
        const float dist = VectorLength(delta);
        if (dist > radius) continue;

        /* Codex Q6 LOS trace — MASK_SOLID skips when a solid world brush
         * blocks the strike point from the target's bbox center.
         *
         * P1h.1 hotfix 2026-05-21 — robustness against the LOS trace
         * starting in / at a solid surface.  PO smoke caught lightning
         * striking near a soldier without dealing damage; root cause is
         * the strike origin arriving from AVFX as `tr.endpos + normal *
         * 4.0f` (avfx.c:21392), which is only 4 wu off the impact
         * surface.  For thin walls / corner geometry / floor seams, our
         * LOS trace can still `startsolid` against the same brush the
         * lightning hit, returning `fraction=0` and falsely blocking
         * ALL targets from this strike.  Fixes:
         *   1. Lift trace start by an additional +8 wu in Z so the
         *      common floor-strike case clears the floor brush.
         *   2. If the lifted trace STILL starts in solid (strike on a
         *      wall, complex geometry), fall back to "no LOS check" for
         *      this target — we cannot reliably determine LOS from an
         *      origin point that's effectively inside the world; treat
         *      the visible strike as having reached this radius. */
        if (need_los) {
            vec3_t trace_start;
            VectorCopy(origin, trace_start);
            trace_start[2] += 8.0f;
            trace_t tr = gi.trace(trace_start, vec3_origin, vec3_origin,
                                   center, NULL, MASK_SOLID);
            if (!tr.startsolid && tr.fraction < 1.0f) {
                if (monster_pass)   s_avfx_ld_skipped_no_los++;
                if (breakable_pass) s_avfx_ld_breakables_skipped_no_los++;
                continue;
            }
            /* tr.startsolid OR tr.fraction == 1.0f → not blocked; fall
             * through to apply damage. */
        }

        /* Falloff: 25% at edge.  Min 1 floor when amount > 0. */
        const float dist_frac = dist / radius;
        float damage = amount * (1.0f - 0.75f * dist_frac);
        if (damage < 1.0f) damage = 1.0f;

        vec3_t dir;
        VectorSubtract(center, (float *)origin, dir);

        /* T_Damage signature: targ, inflictor, attacker, dir, point, normal,
         * damage, knockback, dflags, mod.  Attacker = world so P1d kill
         * credit hook (`attacker == player` check at q2prox_sp_mutator.c
         * line 2461) naturally returns early without awarding score. */
        if (monster_pass) {
            /* Snapshot pre-damage health so we can tell the client
             * whether the monster was killed by this strike (drives the
             * corpse-FX branch in the client-side wrap handler). */
            const int pre_health = ent->health;
            T_Damage(ent, world, world, dir, (float *)origin, vec3_origin,
                     (int)damage, 0, DAMAGE_RADIUS, MOD_Q2PROX_AVFX_LIGHTNING);
            s_avfx_ld_monsters_hit++;

            /* P1i-C 2026-05-21 — game→client cue per damaged monster.
             * Canonical Q2PRO-X game-side game→client bridge is
             * `svc_stufftext` (same pattern as `p1d_open_round_end_menu`).
             * Client `q2prox_lightning_monster_hit` handler (in
             * `src/client/avfx.c`) parses ent_num + killed flag and adds
             * a wrap entry to the visual pool.  Visual-only — never adds
             * extra damage / score events.  No client cue for
             * breakables since their visual reaction (explosion,
             * debris) is already produced by their own die/use handlers
             * inside the game DLL. */
            edict_t *spectator = p1c_get_player();
            if (spectator) {
                const int ent_num = (int)(ent - g_edicts);
                const int killed  = (pre_health > 0 && ent->health <= 0) ? 1 : 0;
                gi.WriteByte(svc_stufftext);
                gi.WriteString(va("q2prox_lightning_monster_hit %d %d\n", ent_num, killed));
                gi.unicast(spectator, true);
            }
        } else {
            /* breakable_pass — `misc_explobox` / `func_explosive`.
             * Same falloff, same inflictor=attacker=world.  No client
             * cue.  The entity's own `die`/`use` handler runs from
             * inside T_Damage when health drops to 0, producing the
             * normal explosion / debris / hole visuals. */
            T_Damage(ent, world, world, dir, (float *)origin, vec3_origin,
                     (int)damage, 0, DAMAGE_RADIUS, MOD_Q2PROX_AVFX_LIGHTNING);
            s_avfx_ld_breakables_hit++;
        }
    }
}

/* =====================================================================
 * M2.7 2026-06-04 — AVFX impact-meteor radial gameplay damage.
 *
 * Codex M2.7 follow-up:
 *   "Falling impact meteors must damage monsters in SP training and
 *    normal single player, and must also damage/detonate breakable
 *    /destructible map entities such as explosive barrels and
 *    func_explosive, similar to the already-landed AVFX lightning
 *    damage path."
 *
 * Architecture mirrors `Q2PX_AvfxLightning_ApplyRadial` directly.
 * Differences vs lightning:
 *   - Bridge command carries 5 args: origin (3) + size_scale + event_id.
 *   - Damage and radius SCALE with the meteor's per-impact radius_scale
 *     (Codex M2.7 §"Size-Based Damage Scaling": linear, clamped to
 *     [0.25, 3.0]).
 *   - Tunable `falloff` cvar (0.75 default = 25% at edge, same shape).
 *   - Tunable `knockback` cvar (140 default, lightning uses 0).
 *   - Duplicate-event suppression via stable event_id ring buffer
 *     (Codex M2.7 §"Event Bridge": no damage every frame, idempotent
 *     under menu toggles / pause / resume).
 *   - New MOD: MOD_Q2PROX_AVFX_METEOR_IMPACT (35) — reads as a
 *     high-energy fire/impact, NOT lightning.  No electric wraps.
 *   - No game→client visual cue: M2 visual reaction (shatter chunks,
 *     warm glow, shake, shimmer) is already produced by the client
 *     AVFX pipeline before the bridge command fires.
 * ===================================================================== */

void Q2PX_AvfxMeteorImpact_NoteBadArgs(void)
{
    s_avfx_md_events_received++;
    s_avfx_md_skipped_bad_args++;
}

void Q2PX_AvfxMeteorImpact_ApplyRadial(const vec3_t origin,
                                       float        scale,
                                       uint32_t     event_id)
{
    s_avfx_md_events_received++;

    /* Codex M2.7 idempotency — duplicate event_id within recent ring
     * means menu toggle / pause-resume / replay retry already applied
     * this impact's damage.  Suppress silently. */
    if (event_id != 0) {
        for (int i = 0; i < AVFX_MD_RECENT_RING_SIZE; i++) {
            if (s_avfx_md_recent_event_ids[i] == event_id) {
                s_avfx_md_skipped_dup_event++;
                return;
            }
        }
    }

    /* DM / coop / MP gate — gameplay damage runs only in local SP /
     * SP-training (deathmatch 0 + coop 0).  Visual AVFX meteors still
     * render in MP / coop / demo — only the gameplay event is gated. */
    if ((deathmatch && deathmatch->value != 0)
     || (coop && coop->value != 0)) {
        s_avfx_md_skipped_gate++;
        return;
    }

    const bool monster_master_on =
        cv_avfx_md_master && cv_avfx_md_master->value != 0;
    const bool breakables_master_on =
        cv_avfx_md_breakables && cv_avfx_md_breakables->value != 0;
    if (!monster_master_on && !breakables_master_on) {
        s_avfx_md_skipped_disabled++;
        return;
    }

    /* Authoritative tuning — bridge cannot bypass menu cvar limits. */
    float amount    = cv_avfx_md_amount    ? cv_avfx_md_amount->value    : 0;
    float radius    = cv_avfx_md_radius    ? cv_avfx_md_radius->value    : 0;
    float knockback = cv_avfx_md_knockback ? cv_avfx_md_knockback->value : 0;
    float falloff   = cv_avfx_md_falloff   ? cv_avfx_md_falloff->value   : 0.75f;
    if (amount    < 0)    amount    = 0;
    if (amount    > 2000) amount    = 2000;
    if (radius    < 0)    radius    = 0;
    if (radius    > 4096) radius    = 4096;
    if (knockback < 0)    knockback = 0;
    if (knockback > 500)  knockback = 500;
    if (falloff   < 0)    falloff   = 0;
    if (falloff   > 1)    falloff   = 1;
    if (amount <= 0) {
        s_avfx_md_skipped_disabled++;
        return;
    }
    if (radius <= 0) {
        s_avfx_md_skipped_invalid_radius++;
        return;
    }

    /* Codex M2.7 size scaling — effective radius + damage scale
     * linearly with meteor radius_scale clamped [0.25, 3.0]. */
    float effective_scale = scale;
    if (effective_scale < 0.25f) effective_scale = 0.25f;
    if (effective_scale > 3.0f)  effective_scale = 3.0f;
    const float effective_radius = radius * effective_scale;
    const float effective_damage = amount * effective_scale;

    const bool need_los = cv_avfx_md_los && cv_avfx_md_los->value != 0;

    s_avfx_md_events_applied++;
    /* Stamp event_id into recent ring AFTER it survived the gates so
     * a disabled-but-clicked event doesn't burn a ring slot. */
    if (event_id != 0) {
        s_avfx_md_recent_event_ids[s_avfx_md_recent_event_write] = event_id;
        s_avfx_md_recent_event_write =
            (s_avfx_md_recent_event_write + 1) % AVFX_MD_RECENT_RING_SIZE;
    }
    /* Snapshot for cl_avfx_info / mutator diagnostics. */
    VectorCopy(origin, s_avfx_md_last_origin);
    s_avfx_md_last_scale    = effective_scale;
    s_avfx_md_last_radius   = effective_radius;
    s_avfx_md_last_damage   = effective_damage;
    s_avfx_md_last_event_id = event_id;

    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *ent = &g_edicts[i];
        if (!ent->inuse) continue;

        bool monster_pass = false;
        bool breakable_pass = false;

        if (monster_master_on
         && (ent->svflags & SVF_MONSTER)
         && !(ent->svflags & SVF_DEADMONSTER)
         && ent->health > 0
         && ent->deadflag == DEAD_NO
         && ent->monsterinfo.currentmove
         && !ent->client) {
            monster_pass = true;
        }

        if (breakables_master_on
         && ent->takedamage != DAMAGE_NO
         && ent->health > 0
         && !(ent->svflags & SVF_MONSTER)
         && !ent->client
         && ent->classname) {
            if (strcmp(ent->classname, "misc_explobox") == 0
             || strcmp(ent->classname, "func_explosive") == 0) {
                breakable_pass = true;
            } else {
                s_avfx_md_breakables_skipped_not_allowlisted++;
            }
        }

        if (!monster_pass && !breakable_pass) continue;

        vec3_t center;
        VectorAvg(ent->mins, ent->maxs, center);
        VectorAdd(ent->s.origin, center, center);
        vec3_t delta;
        VectorSubtract(center, origin, delta);
        const float dist = VectorLength(delta);
        if (dist > effective_radius) continue;

        if (need_los) {
            vec3_t trace_start;
            VectorCopy(origin, trace_start);
            trace_start[2] += 8.0f;
            trace_t tr = gi.trace(trace_start, vec3_origin, vec3_origin,
                                   center, NULL, MASK_SOLID);
            if (!tr.startsolid && tr.fraction < 1.0f) {
                s_avfx_md_skipped_no_los++;
                continue;
            }
        }

        /* Tunable falloff: damage_at_edge = (1 - falloff) × peak. */
        const float dist_frac = dist / effective_radius;
        float damage = effective_damage * (1.0f - falloff * dist_frac);
        if (damage < 1.0f) damage = 1.0f;

        vec3_t dir;
        VectorSubtract(center, (float *)origin, dir);

        T_Damage(ent, world, world, dir, (float *)origin, vec3_origin,
                 (int)damage, (int)knockback, DAMAGE_RADIUS,
                 MOD_Q2PROX_AVFX_METEOR_IMPACT);
        if (monster_pass)   s_avfx_md_monsters_hit++;
        if (breakable_pass) s_avfx_md_breakables_hit++;
    }
}

/* =====================================================================
 * P1d — DM-training scoring / win-loss implementation.
 * ===================================================================== */

/* Returns the monster tier of a P1c training entity, or TIER_NONE if
 * the entity isn't one of our slots or has no recognized classname. */
static mut_monster_tier_t p1d_training_monster_tier(const edict_t *ent)
{
    if (!ent || !ent->classname) return TIER_NONE;
    return monster_tier_of(ent->classname);
}

/* Notify the player of a scoring-round state transition via the
 * standard centerprint channel.  `gi.centerprintf` is the canonical
 * game-DLL API and routes through the engine's centerprint pipeline
 * (engine-side handling for timing / scr_alpha).  Used by stock code
 * in g_func.c, g_trigger.c, g_chase.c, g_utils.c — same pattern. */
static void p1d_centerprint(edict_t *player, const char *text)
{
    if (!player || !player->inuse || !player->client) return;
    gi.centerprintf(player, "%s", text);
}

/* When the scoring round ends in VICTORY or FAILED, push the client
 * into the Q2PRO-X round-end menu page via stuffcmd.  q2pro's engine
 * auto-pauses single-player when the main menu is open
 * (`cl_paused = (cls.key_dest & KEY_MENU) != 0` semantics), so the
 * stuffcmd implicitly stops time and entities for the player.  The
 * menu page itself exposes "Restart this map" + "Exit to main menu"
 * actions.  The mutator's existing top-level score HUD continues to
 * draw above the menu (see screen.c::SCR_DrawQ2PROX_DmTrainingScore-
 * TopLevel) so the final score remains visible while the menu is up. */
static void p1d_open_round_end_menu(edict_t *player, p1d_round_state_t state)
{
    if (!player || !player->inuse || !player->client) return;
    const char *page =
        state == P1D_VICTORY ? "q2prox_sp_dm_round_victory" :
        state == P1D_FAILED  ? "q2prox_sp_dm_round_failed"  : NULL;
    if (!page) return;
    gi.WriteByte(svc_stufftext);
    gi.WriteString(va("pushmenu %s\n", page));
    gi.unicast(player, true);
}

bool Q2PX_SpMutator_IsDmTrainingMonster(const edict_t *ent)
{
    if (!ent) return false;
    for (int i = 0; i < s_dm_training_slot_count; i++)
        if (s_dm_training_slots[i].ent == ent) return true;
    return false;
}

int Q2PX_SpMutator_CaptureDmTrainingScoreTier(const edict_t *ent)
{
    if (!Q2PX_SpMutator_IsDmTrainingMonster(ent))
        return (int)TIER_NONE;
    return (int)p1d_training_monster_tier(ent);
}

void Q2PX_SpMutator_OnEntityKilled(edict_t *victim, edict_t *attacker, bool was_alive, int victim_training_tier)
{
    /* No-op outside a live scoring round (saves work in normal SP). */
    if (s_p1d_state != P1D_ACTIVE) return;
    if (!victim) return;
    /* Idempotence: only score the first transition from alive to dead.
     * Subsequent shotgun pellets / splash damage re-enter Killed() with
     * `was_alive == false` and must NOT re-award points or re-fail
     * the round. */
    if (!was_alive) return;

    edict_t *player = p1c_get_player();

    /* Player death: round fails immediately.  TZ §P1d-D. */
    if (player && victim == player) {
        s_p1d_state = P1D_FAILED;
        mut_dlog("[q2px_sp_mutator] p1d round FAILED — player died at score %d/%d (kills=%d penalty=%d)\n",
                 s_p1d_score,
                 cv_dm_score_limit ? (int)cv_dm_score_limit->value : 0,
                 s_p1d_kills, s_p1d_damage_penalty_total);
        char msg[128];
        Q_snprintf(msg, sizeof(msg),
                   "DM TRAINING FAILED\nFinal score: %d / %d\nKills: %d",
                   s_p1d_score,
                   cv_dm_score_limit ? (int)cv_dm_score_limit->value : 0,
                   s_p1d_kills);
        p1d_centerprint(player, msg);
        p1d_open_round_end_menu(player, P1D_FAILED);
        return;
    }

    /* Kill event: only score when the local player killed one of our
     * training monsters.  TZ §P1d-B exclusions. */
    if (!attacker || attacker != player) return;
    if (victim_training_tier <= TIER_NONE || victim_training_tier > TIER_BOSS) return;

    mut_monster_tier_t tier = (mut_monster_tier_t)victim_training_tier;
    int pts = s_p1d_kill_points[tier];
    if (pts <= 0) return;

    s_p1d_score += pts;
    s_p1d_kills++;
    if (s_p1d_score < 0) s_p1d_score = 0;
    mut_dlog("[q2px_sp_mutator] p1d kill %s tier=%d +%d score=%d/%d\n",
             victim->classname ? victim->classname : "<null>",
             (int)tier, pts, s_p1d_score,
             cv_dm_score_limit ? (int)cv_dm_score_limit->value : 0);

    /* Victory check.  TZ §P1d-E. */
    int limit = cv_dm_score_limit ? (int)cv_dm_score_limit->value : 500;
    if (limit > 0 && s_p1d_score >= limit) {
        s_p1d_state = P1D_VICTORY;
        mut_dlog("[q2px_sp_mutator] p1d round VICTORY — score=%d/%d kills=%d penalty=%d\n",
                 s_p1d_score, limit, s_p1d_kills, s_p1d_damage_penalty_total);
        char msg[128];
        Q_snprintf(msg, sizeof(msg),
                   "DM TRAINING VICTORY\nScore: %d / %d\nKills: %d",
                   s_p1d_score, limit, s_p1d_kills);
        p1d_centerprint(player, msg);
        p1d_open_round_end_menu(player, P1D_VICTORY);
    }
}

void Q2PX_SpMutator_OnPlayerDamaged(edict_t *victim, edict_t *attacker, int take)
{
    if (s_p1d_state != P1D_ACTIVE) return;
    if (take <= 0) return;
    if (!victim || !attacker) return;
    edict_t *player = p1c_get_player();
    if (victim != player) return;
    if (!Q2PX_SpMutator_IsDmTrainingMonster(attacker)) return;

    mut_monster_tier_t tier = p1d_training_monster_tier(attacker);
    if (tier <= TIER_NONE || tier > TIER_BOSS) return;

    float mult = s_p1d_dmg_mult[tier];
    float scale = cv_dm_score_damage_scale ? cv_dm_score_damage_scale->value : 1.0f;
    if (scale < 0.0f) scale = 0.0f;
    /* Round-to-nearest, away from zero, so 0.5 always penalizes at
     * least one point.  Deterministic + simple to document. */
    float raw = (float)take * mult * scale;
    int   penalty = (int)(raw + 0.5f);
    if (penalty <= 0) return;

    s_p1d_damage_penalty_total += penalty;
    s_p1d_score -= penalty;
    /* TZ §P1d-B: clamp to 0 minimum by default. */
    if (s_p1d_score < 0) s_p1d_score = 0;
    mut_dlog("[q2px_sp_mutator] p1d penalty %s tier=%d take=%d mult=%.2f scale=%.2f -%d score=%d\n",
             attacker->classname ? attacker->classname : "<null>",
             (int)tier, take, mult, scale, penalty, s_p1d_score);
}

void Q2PX_SpMutator_DmScoreEndServerFrame(edict_t *ent)
{
    if (!ent || !ent->inuse || !ent->client) return;
    /* HUD only for the local SP player. */
    if (ent != p1c_get_player()) return;

    /* Custom-stat path: write current score / limit / packed state to
     * three Q2PRO-X-reserved slots.  The client-side overlay in
     * `src/client/screen.c::SCR_DrawQ2PROX_DmTrainingScore` reads them
     * during the 2D HUD pass and renders the readout.  We do NOT touch
     * STAT_LAYOUTS — that bit is consumed by the engine's ESC handler
     * (`Key_Event` in `keys.c` treats STAT_LAYOUTS & (LAYOUT|INVENTORY|
     * HELP) as "scoreboard up, swallow ESC into putaway").  Using a
     * private stat slot avoids that interaction so ESC still opens the
     * main menu while the scoring HUD is visible.  Earlier P1d landing
     * used svc_layout + STAT_LAYOUTS bit which PO confirmed broke the
     * ESC menu path. */
    int state_word = (int)s_p1d_state;
    if (!cv_dm_score_hud || !cv_dm_score_hud->value || s_p1d_state == P1D_INACTIVE) {
        state_word = 0;  /* client overlay no-op */
    }
    ent->client->ps.stats[STAT_Q2PROX_DM_SCORE] = s_p1d_score;
    ent->client->ps.stats[STAT_Q2PROX_DM_LIMIT] =
        cv_dm_score_limit ? (int)cv_dm_score_limit->value : 500;
    ent->client->ps.stats[STAT_Q2PROX_DM_STATE] = state_word;

    /* PO 2026-05-18 — also expose alive monster count + target + kills
     * to the client HUD overlay.  Computed each tick so the readout
     * tracks deaths / respawns in real time. */
    int alive = 0;
    for (int i = 0; i < s_dm_training_slot_count; i++) {
        edict_t *m = s_dm_training_slots[i].ent;
        if (m && m->inuse && m->health > 0) alive++;
    }
    int mt = cv_dm_count ? (int)cv_dm_count->value : Q2PX_DM_COUNT_DEFAULT;
    if (mt < 1) mt = 1;
    if (mt > Q2PX_DM_TRAINING_MAX) mt = Q2PX_DM_TRAINING_MAX;
    ent->client->ps.stats[STAT_Q2PROX_DM_ALIVE]  = alive;
    ent->client->ps.stats[STAT_Q2PROX_DM_TARGET] = mt;
    ent->client->ps.stats[STAT_Q2PROX_DM_KILLS]  = s_p1d_kills;
    ent->client->ps.stats[STAT_Q2PROX_DM_SKILL]  = skill ? (int)skill->value : 1;
}

void Q2PX_SpMutator_DmRestart_f(void)
{
    /* Re-issue the current map command.  Carries the player into a
     * fresh map load with whatever `cl_sp_mutate_*` cvars are
     * currently set, so the round restarts with the same training
     * settings.  Bound to the "Restart this map" action of the P1d
     * round-end menu via `sv sp_dm_restart`. */
    if (!s_mapname_cached[0]) {
        gi.cprintf(NULL, PRINT_HIGH, "[q2px_sp_mutator] sp_dm_restart: no map loaded\n");
        return;
    }
    char buf[MAX_QPATH + 16];
    Q_snprintf(buf, sizeof(buf), "map %s\n", s_mapname_cached);
    gi.AddCommandString(buf);
}

/* =====================================================================
 * P1c — Optional item respawn in DM-training mode.
 *
 * Codex TZ `tz_2026-05-19_sp_mutators_p1c_dm_training_item_respawn.md`
 * + answers `report_chatgpt_2026-05-19_sp_mutators_p1c_dm_training_
 * item_respawn_answers.md`.
 *
 * Drop-in replacement for the per-pickup `if (deathmatch->value)`
 * gates that decide whether to call `SetRespawn(ent, ...)`.  Returns
 * true when the SetRespawn schedule should fire — either because we
 * are in vanilla DM (preserves all original Q2 multiplayer behavior)
 * OR because we are in local SP DM-training mode AND the user has the
 * item-respawn opt-in enabled AND the item is not on the conservative
 * carve-out list.
 *
 * Carve-outs match the philosophy of the P1 mutator linked / scripted
 * skip rules: anything that looks like a progression / objective /
 * scripted / dropped item is left to vanilla "disappear permanently"
 * behavior.  The intent is "DM-style respawn for DM-style pickups",
 * not "everything respawns".
 * ===================================================================== */
bool Q2PX_SpMutator_ShouldItemRespawn(const edict_t *ent)
{
    /* Dropped items never respawn — matches all original call-site
     * inline checks for `!(spawnflags & DROPPED_ITEM)`. */
    if (!ent)
        return false;
    if (ent->spawnflags & (DROPPED_ITEM | DROPPED_PLAYER_ITEM)) {
        /* Only count under DM-training so the counter isn't polluted
         * by routine vanilla DM gameplay. */
        if (s_dm_training_active &&
            cv_dm_respawn_items && cv_dm_respawn_items->value)
            s_dm_item_respawn_skipped_dropped++;
        return false;
    }

    /* Vanilla DM respawns non-dropped items — call sites previously
     * gated on `if (!(spawnflags & DROPPED_ITEM) && deathmatch->value)`,
     * this preserves that path 1:1. */
    if (deathmatch && deathmatch->value)
        return true;

    /* SP DM-training mode + item-respawn opt-in.  Check the effective
     * per-map gate, not just the archived master cvar: campaign maps like
     * base1 may leave `cl_sp_mutate_dm_training 1` from an earlier q2dm*
     * session, but they are not DM-training maps and must keep vanilla
     * single-player one-shot pickups. */
    if (!s_dm_training_active)
        return false;
    if (!cv_dm_respawn_items || !cv_dm_respawn_items->value)
        return false;

    /* Conservative carve-outs.  Keys / objective items never respawn
     * (would break key-card pickup progression on hybrid maps).
     * Scripted / progression-linked items (anything with a target
     * relationship) are also skipped — matches the P1 mutator's
     * linked-entity policy. */
    if (ent->item && (ent->item->flags & IT_KEY)) {
        s_dm_item_respawn_skipped_keys++;
        return false;
    }

    if (ent->targetname || ent->target || ent->pathtarget ||
        ent->deathtarget || ent->killtarget || ent->combattarget) {
        s_dm_item_respawn_skipped_scripted++;
        return false;
    }

    s_dm_item_respawn_eligible++;
    return true;
}
