/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Local-SP Snake combat — the authoritative half.
 *
 * This module is the ONLY owner of every gameplay fact in the feature: which
 * Snake is Engaged, what it targets, whether an Encounter was accepted, how much
 * HP it has, when a bite may land, which monster attack is an Authorized Monster
 * Hit, and what a save file contains.  The renderer owns appearance; the client
 * bridge owns only the gate and the codec.
 *
 * Everything outside this module is a SMALL CENTRAL HOOK.  There is deliberately
 * no per-monster patch anywhere: `g_ai.c`, `g_combat.c`, `g_weapon.c`,
 * `g_utils.c`, `g_main.c` and `g_save.c` each call one function here.
 */

#pragma once

#include "common/q2prox_snake_combat.h"

/* ---- lifecycle ---------------------------------------------------------- */
void Q2PX_SnakeCombat_Init(void);          /* once per game load */
void Q2PX_SnakeCombat_LevelStart(void);    /* SpawnEntities: hard reset */
void Q2PX_SnakeCombat_Shutdown(void);
void Q2PX_SnakeCombat_RunFrame(void);      /* one authoritative service tick */

/* ---- the client bridge (parsed and validated in g_svcmds.c) ------------- */
void Q2PX_SnakeCombat_Hello(int version, uint32_t token, uint32_t generation);
void Q2PX_SnakeCombat_Bye(int version, uint32_t token, uint32_t generation);
void Q2PX_SnakeCombat_PoseChunk(int version, uint32_t token, uint32_t generation,
                                uint32_t sequence, int chunk, int chunk_count,
                                int records, const char *payload);
void Q2PX_SnakeCombat_Info_f(void);
/* The asserting in-binary fixture.  It drives the REAL gi.trace, the REAL
 * T_Damage entry point and the REAL epoch decoder, asserts every case, and
 * reports "N asserted, M failed".  Cost when nobody invokes it: one string
 * compare in ServerCommand. */
void Q2PX_SnakeCombat_Fixture_f(void);
void Q2PX_SnakeCombat_SetPos_f(void);   /* sv q2px_snake_setpos x y z [yaw] */
void Q2PX_SnakeCombat_NoteBadArgs(void);

/* ---- central hooks ------------------------------------------------------ */

/* Called FIRST in T_Damage.  Returns true when `targ` is a Snake Combat Proxy,
 * in which case T_Damage must return immediately: the Snake HP transaction (or
 * its refusal) is entirely owned here and stock monster kill / pain / count
 * logic must never run on a proxy. */
bool Q2PX_SnakeCombat_InterceptDamage(edict_t *targ, edict_t *inflictor,
                                      edict_t *attacker, const vec3_t point,
                                      int damage, int mod);

/* Called after a real T_Damage on a Snake bite target with the ACTUALLY applied
 * health damage, so retaliation can be opened only by a bite that got through
 * armour / godmode / invulnerability. */
/* "Стреляет в последнего кто его ранил": called from the single
 * M_ReactToDamage site in T_Damage, so a wound means what stock Quake II means. */
/* Stock M_ReactToDamage must be SKIPPED for damage dealt by our invisible
 * combat actors (proxy / authority): reacting points the victim at an invisible
 * entity at the world origin. */
bool Q2PX_SnakeCombat_IsCombatActor(const edict_t *e);
void Q2PX_SnakeCombat_Monsters_f(void);
void Q2PX_SnakeCombat_AiGuardFixture_f(void);

void Q2PX_SnakeCombat_NoteMonsterWounded(const edict_t *targ,
                                         const edict_t *attacker);

void Q2PX_SnakeCombat_NoteBiteApplied(edict_t *target, uint32_t snake_identity,
                                      int applied_health_damage);

/* Edict lifecycle scrubs.  Every allocation and every free clears the private
 * flags, the spawn serial and any projectile launch permit, so a reused slot can
 * never inherit combat authority. */
void Q2PX_SnakeCombat_OnSpawnEdict(edict_t *ent);
void Q2PX_SnakeCombat_OnFreeEdict(edict_t *ent);

/* Central projectile constructors call this once.  It copies the attacker flag
 * and an IMMUTABLE launch permit onto the projectile, so an in-flight shot stays
 * correctly classified even if its owner dies or restores another target. */
void Q2PX_SnakeCombat_TagProjectile(edict_t *projectile, edict_t *owner);

/* True when `ent` is a live Snake Combat Proxy.  Used by the central AI hook to
 * keep stock target-selection away from a proxy. */
bool Q2PX_SnakeCombat_IsProxy(const edict_t *ent);

/* Called from FindTarget: a proxy is never a stock sight/sound/client candidate.
 * Returns true when the candidate must be rejected outright. */
bool Q2PX_SnakeCombat_RejectStockTarget(const edict_t *candidate);

/* ---- save / load -------------------------------------------------------- */

/* Called at the very start of WriteLevel.  Detaches the whole combat session
 * from the entity graph: every monster gets its pre-combat enemy / oldenemy /
 * goalentity / aiflags back, every projectile permit is dropped, and every
 * transient proxy and the Snake Damage Authority are freed.  The LOGICAL records
 * (identity, HP, accepted encounters, cooldowns) survive in this module and are
 * written by the trailer below, so a save can contain no pointer to a transient
 * edict and continuing to play simply re-admits on the next Service Epoch. */
void Q2PX_SnakeCombat_PrepareSave(void);

/* The optional level-file trailer, as ONE self-describing byte blob.  The module
 * owns the layout; g_save.c owns the file I/O with its own gz helpers, so this
 * file needs no zlib declaration of its own and cannot get one wrong.
 *
 * Old saves simply do not carry the blob and load with empty combat state.
 * SAVE_VERSION is deliberately NOT bumped: bumping it would make the engine
 * reject every existing save outright. */
#define Q2PX_SNAKE_SAVE_BLOB_MAX  4096
int  Q2PX_SnakeCombat_SaveBlob(void *dst, int max_bytes);
void Q2PX_SnakeCombat_LoadBlob(const void *src, int size);
