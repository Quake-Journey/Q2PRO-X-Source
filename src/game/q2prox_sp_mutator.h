/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

/*
 * Q2PRO-X 1.4 Single-Player Experimental Mutators — P1: map-load item /
 * monster class mutation.
 *
 * Scope (TZ tz_2026-05-17_sp_experimental_mutators_geo_spawn_monster_variants.md +
 * Codex review MD/reports/2026-05/report_chatgpt_2026-05-17_sp_experimental_mutators_r0_review.md):
 *
 *   - LOCAL Q2PRO-X SINGLE-PLAYER ONLY (`deathmatch 0`).
 *   - In-process game/runtime path.  No remote multiplayer effect.
 *   - Map-load mutation only; no timed respawn waves.
 *   - Deterministic by (map name, user seed, entity identity).
 *   - Conservative default mode skips keys, scripted entities, anything
 *     with `targetname / target / pathtarget / deathtarget / killtarget /
 *     combattarget` linkage, and boss monsters.
 *   - Save/load behaviour: the mutator rewrites `ent->classname` in
 *     `ED_CallSpawn` before the per-class spawn function runs, so the
 *     post-mutation classname / item flags / spawnflags are persisted
 *     by the standard `WriteLevel` path.  Loading a save restores the
 *     mutated state verbatim — changing the seed after saving does NOT
 *     re-roll mutations on load.
 *
 * P1 does NOT change BSP rendering, AVFX, or alias-model rendering.
 * Those features (P2 / P3 in the TZ) land in later phases.
 */

/* Forward-decl only — `g_local.h` has no include guards and must be
 * pulled in exactly once per .c file, before this header. */
struct edict_s;

/* Hook return values for `ED_CallSpawn` integration. */
typedef enum {
    Q2PX_MUT_KEEP   = 0,    /* leave ent->classname alone */
    Q2PX_MUT_REWROTE,       /* ent->classname now points to a stable
                             * mutated value; dispatch with the new
                             * classname */
    Q2PX_MUT_FREE           /* unused in P1; reserved for future entity-
                             * deletion mutations */
} q2px_sp_mut_result_t;

/* P0 2026-06-08 — water<->lava liquid swap (TZ
 * tz_2026-05-29_sp_mutators_liquid_material_swap.md).  Local-SP-only contents /
 * material remap; game DLL, client prediction, AVFX and renderer each keep a
 * byte-identical copy of the logic (a game TU and a client TU cannot share). */
typedef enum {
    Q2PX_LIQSWAP_OFF = 0,
    Q2PX_LIQSWAP_WATER_TO_LAVA = 1,
    Q2PX_LIQSWAP_LAVA_TO_WATER = 2,
    Q2PX_LIQSWAP_BOTH          = 3,
} q2px_liqswap_mode_t;

/* Effective swap bitmask for the local-SP runtime (OFF in deathmatch/coop).
 * Both directions may be enabled at once; each applies only to original BSP
 * liquid classes, not to the result of the other direction. */
q2px_liqswap_mode_t Q2PX_SpMutator_LiquidSwapMode(void);

/* Remap CONTENTS_* liquid bits per the active mode (SLIME unchanged; non-liquid
 * bits preserved; no-op when off). */
int Q2PX_SpMutator_RemapLiquidContents(int contents);

/* Expand a water/lava SEMANTIC trace mask so the trace hits the real BSP liquid
 * that becomes the effective liquid (never broadens solid/world collision). */
int Q2PX_SpMutator_ExpandLiquidTraceMaskForSwap(int mask);

/* Called once at game-DLL init (G_InitGame) to register the local
 * read-side cvar handles.  The CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL
 * flags are owned by the client-side registration in
 * `src/client/main.c`; the game side just calls `gi.cvar(name, default,
 * 0)` to get a handle to the shared in-process cvar table.  Safe to
 * call twice — Cvar_Get is idempotent. */
void Q2PX_SpMutator_Init(void);
void Q2PX_SpMutator_Shutdown(void);

/* Called once at the start of `SpawnEntities` (before the
 * ED_CallSpawn loop) to derive a per-map seed from
 * `level.mapname + cl_sp_mutate_seed`, clear per-map counters, and
 * decide whether the mutator is active for this load (`deathmatch 0`
 * AND at least one of the master toggles is set). */
void Q2PX_SpMutator_OnMapLoad(void);

/* Called from `ED_CallSpawn` right after the NULL-classname check and
 * BEFORE the itemlist / spawn_funcs dispatch.  May rewrite
 * `ent->classname` to a new stable string (chosen from itemlist /
 * spawn_funcs entries — those classname pointers live for the life of
 * the program).  Returns Q2PX_MUT_KEEP when the entity is unchanged. */
q2px_sp_mut_result_t Q2PX_SpMutator_BeforeDispatch(struct edict_s *ent);

/* `sp_mutator_info` console command — prints active mode, map name,
 * map seed, and per-load mutation counters. */
void Q2PX_SpMutator_Info_f(void);

/* `sp_dm_restart` console command — re-runs the current map via
 * `gi.AddCommandString("map <level.mapname>\n")`.  Wired into the
 * P1d round-end menu's "Restart this map" action so the player can
 * play another scoring round with the current cvars on the same map
 * without leaving SP / typing the map name manually. */
void Q2PX_SpMutator_DmRestart_f(void);

/* =====================================================================
 * P1c — DM-map training mode hooks.
 *
 * Lets `q2dm*` / `info_player_deathmatch`-style maps host optional
 * single-player monster training when run with `deathmatch 0; coop 0`
 * and the master toggle (`cl_sp_mutate_dm_training 1`) enabled.  Inherits
 * all existing P1 safety rules: random/fixed seed contract, produced-
 * class precache budget, aquatic spawn guard, rare-item caps, bosses
 * skipped unless explicitly enabled.
 *
 * Hooks land in three places:
 *   - SP_info_player_deathmatch (p_client.c) calls OnDmSpawnPoint to
 *     register the spawn origin/angles for the per-map registry.
 *   - SP_target_changelevel (g_target.c) calls OnTargetChangelevel so
 *     the mutator knows this map has a normal SP exit and is therefore
 *     NOT a DM-training candidate.
 *   - SpawnEntities (g_spawn.c) calls PostSpawn after the ED_CallSpawn
 *     loop completes so synthetic mutator entities happen at framenum
 *     == 0 with the BSP and stock entities fully resolved.
 *   - G_RunFrame (g_main.c) calls DmTrainingRunFrame each tick so dead
 *     training monsters can respawn with the configured delay.
 * ===================================================================== */

/* Register one `info_player_deathmatch` spawn point.  Stores origin and
 * angles into the per-map registry that DmTrainingPostSpawn samples
 * when choosing positions for training monsters.  Idempotent and safe
 * to call regardless of `cl_sp_mutate_dm_training` state — the registry
 * is consumed only when the master toggle is on. */
void Q2PX_SpMutator_OnDmSpawnPoint(struct edict_s *spawn);

/* Set the "this map has a normal SP exit" flag so DmTrainingPostSpawn
 * skips DM-training spawn injection.  Default detector for "is this a
 * DM map" is: at least one info_player_deathmatch AND zero
 * target_changelevel entities. */
void Q2PX_SpMutator_OnTargetChangelevel(struct edict_s *ent);

/* Called from the end of `SpawnEntities` after the ED_CallSpawn loop
 * has finished dispatching every stock entity.  Finalizes synthetic
 * water-volume positions, creates optional DM-training monsters, and
 * injects campaign flippers when SP monster experiments are active. */
void Q2PX_SpMutator_PostSpawn(void);

/* DM-training implementation entry.  Kept public for diagnostics and
 * localized tests; normal map loading calls Q2PX_SpMutator_PostSpawn. */
void Q2PX_SpMutator_DmTrainingPostSpawn(void);

/* Called every server frame from `G_RunFrame`.  Handles respawn of dead
 * training monsters when `cl_sp_mutate_dm_respawn` is on.  No-op when
 * DM training is inactive on the current map. */
void Q2PX_SpMutator_DmTrainingRunFrame(void);

/* Called every server frame from `G_RunFrame` after the DM-training
 * respawn pass.  Applies P1d-style skill speed (1.0 / 1.5 / 3.0 / 5.0×
 * × scale) to ordinary local-SP campaign monsters when `cl_sp_monster_skill_speed 1`
 * AND deathmatch / coop / dm_training are all off.  No-op otherwise.
 * Eager-restores cached base scales on any effective-active → inactive
 * transition (Codex Q4 / Q8 bindings). */
void Q2PX_SpMutator_CampaignSkillSpeedRunFrame(void);

/* AVFX lightning monster damage radial helper.  Called from the
 * `sv avfx_lightning_hit X Y Z` ServerCommand handler when the client
 * AVFX subsystem commits a strike.  Applies the configured damage to
 * live monsters within the configured radius using `1 - 0.75 * dist/radius`
 * falloff and optional MASK_SOLID line-of-sight gate.  Inflictor +
 * attacker are worldspawn so existing P1d kill scoring (gated on
 * `attacker == player`) naturally ignores these kills.  No-op outside
 * local SP (deathmatch / coop fail the inner gate). */
void Q2PX_AvfxLightning_ApplyRadial(const vec3_t origin);

/* Public bad-args counter for the AVFX lightning bridge.  The actual
 * counter is file-static inside `q2prox_sp_mutator.c`; this function
 * exists so `g_svcmds.c::ServerCommand` can bump the counter when the
 * bridge command's argument validation fails before reaching the
 * radial helper. */
void Q2PX_AvfxLightning_NoteBadArgs(void);

/* M2.7 2026-06-04 — AVFX impact-meteor radial damage helper.  Called
 * from `sv avfx_meteor_impact_hit X Y Z SCALE EVENT_ID` ServerCommand
 * handler when the client AVFX subsystem commits an impact event.
 * Mirrors the lightning helper but scales radius + damage by the
 * per-meteor `scale` argument (clamped [0.25, 3.0]) and suppresses
 * duplicate `event_id` within a 16-entry ring so menu toggles /
 * pause-resume / retry don't apply the same damage twice. */
void Q2PX_AvfxMeteorImpact_ApplyRadial(const vec3_t origin,
                                       float        scale,
                                       uint32_t     event_id);

void Q2PX_AvfxMeteorImpact_NoteBadArgs(void);

/* =====================================================================
 * P1d — DM-training scoring / win-loss mode hooks.
 *
 * Optional layer on top of P1c.  Disabled unless `cl_sp_mutate_dm_score 1`
 * AND P1c training is active on this map AND local SP gate is satisfied.
 *
 * Round state machine:
 *   inactive  — scoring off or DM training inactive
 *   active    — scoring round running
 *   victory   — player reached `cl_sp_mutate_dm_score_limit`
 *   failed    — player died while a scoring round was active
 *
 * Terminal states (`victory` / `failed`) stop further scoring AND
 * stop scheduling new respawns inside `DmTrainingRunFrame`.
 * ===================================================================== */

/* Returns true if `ent` is one of the live training monsters currently
 * registered in the P1c slot table.  Used by the kill / damage hooks
 * in `g_combat.c` to decide whether the event should be scored. */
bool Q2PX_SpMutator_IsDmTrainingMonster(const struct edict_s *ent);

/* Capture the scoring tier before stock monster die() runs.  Some
 * monsters (flyer/floater explosion deaths, gib paths, etc.) free or
 * rewrite their edict during die(), so post-die scoring must use this
 * saved tier instead of reading classname from the possibly-cleared
 * edict.  Returns 0 when the entity is not a live DM-training slot. */
int Q2PX_SpMutator_CaptureDmTrainingScoreTier(const struct edict_s *ent);

/* Hook from `g_combat.c::Killed` right at the end, after the stock
 * death dispatch.  `was_alive` is the deadflag check taken BEFORE
 * `targ->die` ran — only the first time a victim transitions from
 * alive to dead in a frame is scored, so multi-pellet weapons (shotgun)
 * and radius-damage hits on a corpse can't double-award points.  Also
 * detects player death and flips the round to `failed` when the
 * victim is the player and scoring is active. */
void Q2PX_SpMutator_OnEntityKilled(struct edict_s *victim,
                                    struct edict_s *attacker,
                                    bool was_alive,
                                    int victim_training_tier);

/* Hook from `g_combat.c::T_Damage` after armor / power-armor have been
 * applied and `take` is the final post-armor damage value about to be
 * subtracted from `targ->health`.  Subtracts a tier-scaled penalty
 * from the scoring round when `targ` is the player and `attacker` is
 * a P1c training monster. */
void Q2PX_SpMutator_OnPlayerDamaged(struct edict_s *victim,
                                     struct edict_s *attacker,
                                     int take);

/* Called from `ClientEndServerFrame` for the local SP player every
 * server tick.  Pushes the score HUD layout string + STAT_LAYOUTS bit
 * to the client when scoring is active; clears the bit when the
 * scoring HUD is off.  Cheap when scoring is inactive (early return). */
void Q2PX_SpMutator_DmScoreEndServerFrame(struct edict_s *ent);

/* =====================================================================
 * P1c — Optional item respawn in DM-training mode.
 *
 * Adds `cl_sp_mutate_dm_respawn_items` (default 1).  When DM-training
 * mode is active in local SP and this cvar is set, normal DM-eligible
 * pickups (weapons / ammo / armor / health / powerups) re-schedule
 * `SetRespawn(...)` at their original spawn point with vanilla DM-style
 * timing — same UX as multiplayer.  When disabled, SP pickups remain
 * permanent.  Vanilla DM (`deathmatch->value`) is unaffected.
 *
 * Conservative carve-outs (never respawn under this option):
 *   - keys / objective items (`IT_KEY`);
 *   - dropped items (`DROPPED_ITEM` / `DROPPED_PLAYER_ITEM`);
 *   - items linked to scripts (`targetname` / `target` / `pathtarget` /
 *     `deathtarget` / `killtarget` / `combattarget` non-NULL).
 *
 * Used as a drop-in replacement for the per-pickup `if (deathmatch->
 * value)` gates that decide whether to call `SetRespawn` — see
 * `g_items.c` and `p_weapon.c`.  Returns true when `SetRespawn` should
 * fire, false when the pickup should disappear permanently.
 * ===================================================================== */
bool Q2PX_SpMutator_ShouldItemRespawn(const struct edict_s *ent);
