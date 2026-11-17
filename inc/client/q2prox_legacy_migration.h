/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mandatory universal legacy-config migration, ENGINE SEAM.
 *
 * All policy lives in the pure core (inc/common/q2prox_config_ownership.h).
 * This header exposes only the orchestration the engine needs: provenance
 * observation during ordinary command execution, ownership stamping, the
 * per-target migration passes and the diagnostics.
 *
 * Callers must not learn migration tables, conflict rules or writer
 * internals from here (TZ section 5).
 */

#ifndef Q2PROX_LEGACY_MIGRATION_H
#define Q2PROX_LEGACY_MIGRATION_H

#include "common/q2prox_config_ownership.h"

struct cvar_s;

/* ---- config-execution phases -------------------------------------- */
/* `q2px_mig_phase_t` lives in the shared core header so the common loader
 * can set it; see inc/common/q2prox_config_ownership.h. */

q2px_mig_phase_t Q2PROX_Migration_Phase(void);

/* ---- provenance observation (ordinary command execution) ---------- */

/* Called from the cvar layer whenever a non-FROM_CODE assignment happens.
 * Records nothing outside the LEGACY/USER phases. */
void Q2PROX_Migration_NoteCvarSet(const char *name, const char *value);

/* Called from the bind layer for every effective bind/unbind, including
 * ones issued from inside an alias.  `command` NULL/empty means unbind. */
void Q2PROX_Migration_NoteBind(int keynum, const char *command);

/* True only for a real post-startup player edit.  Config loading, resolver
 * application and a mod-config overlay are never persistent bind edits. */
bool Q2PROX_Migration_BindEditShouldPersist(void);

/* Phase that last bound `keynum` (Q2PX_MIG_PHASE_NONE when unbound or
 * bound at runtime).  Used by the fallback opcode so a Q2PRO-X fallback may
 * fill a key that only default.cfg has claimed, but never one a
 * q2config/user file or the player claimed. */
/* Store a fallback record for the scope currently being loaded. */
void Q2PROX_Migration_SetFallbackBind(int keynum, const char *command);

/* Runtime-only MOD_PRESET overlay bind/unbind, owned by one activation
 * generation.  Ranks below a real runtime edit and above the startup graph. */
void Q2PROX_Migration_SetPresetBind(int keynum, const char *command);
void Q2PROX_Migration_ClearPresetBinds(void);

/* Re-resolve runtime > preset > startup > engine default and apply the result
 * to the live binding table.  Deprecated fallback records are parse-only. */
void Q2PROX_Migration_ResolveBinds(void);

/* Clear one fallback scope and re-resolve, so clearing LOCAL reveals GLOBAL
 * and clearing GLOBAL leaves LOCAL and every primary binding untouched. */
void Q2PROX_Migration_ClearFallbackScope(int scope_flag);

/* The snapshot record `scope_flag`'s managed target must store for `keynum`,
 * refreshed from effective state. */
bool Q2PROX_Migration_BindSnapshot(int keynum, int scope_flag,
                                   const char **out_cmd);

/* Begin one physical target load: new identity, empty provenance, no phase. */
void Q2PROX_Migration_BeginTargetLoad(void);

/* ---- ownership ---------------------------------------------------- */

/* Classify a registered cvar. */
q2px_cfg_owner_t Q2PROX_Migration_OwnerForCvar(const struct cvar_s *var,
                                               q2px_cfg_rule_t *out_rule,
                                               const char **out_reason);

/* Classify a name that has no cvar_t yet (the `set <unknown>` creation
 * path).  `archived` says whether the statement was `seta`. */
q2px_cfg_owner_t Q2PROX_Migration_OwnerForUnregistered(const char *name,
                                                       bool archived);

/* Stamp the derived Q2PRO-X scope bits onto a cvar.  No-op until the
 * matching scope has actually completed its 1.52 migration. */
void Q2PROX_Migration_StampScope(struct cvar_s *var);

/* True once the given scope (CVAR_Q2PROXCFG_GLOBAL / _LOCAL) has committed
 * its 1.52 target and therefore owns its cvars. */
bool Q2PROX_Migration_ScopeActive(int scope_flag);

/* ---- migration passes --------------------------------------------- */

/* End of client init: audit every persistent cvar, then run the GLOBAL-only
 * add-missing migration transaction.  LOCAL profiles are never rebuilt. */
void Q2PROX_LegacyMigration_StartupFinalize(void);

/* After a per-target Q2PRO-X config load (mod switch): refresh diagnostics and
 * activate ordinary LOCAL writer ownership.  Never runs a LOCAL migration. */
void Q2PROX_LegacyMigration_AfterTargetLoad(void);

/* Before executing a LOCAL managed target, remove only the six reviewed cvars
 * that Q2PRO-X 1.5 briefly wrote to the wrong scope.  The repair preserves all
 * other bytes/EOLs, validates the existing generated header + LOCAL marker,
 * and publishes through the shared same-directory atomic transaction.  A
 * missing/already-clean file returns OK.  Read-only mode reports BLOCKED and
 * changes nothing. */
q2px_cfg_txn_result_t Q2PROX_LegacyMigration_RepairWrongScopeLocal(
    const char *rel_path, bool base_path, int *out_candidate_removed);

/* Explicit user re-sync: current live persistent values and effective binds
 * are written to their GLOBAL/LOCAL owners. */
void Q2PROX_LegacyMigration_ManualSync(void);

/* `q2prox_cfg_global_prefs_info` body. */
void Q2PROX_LegacyMigration_PrintInfo(void);

/* Registers the fallback-bind and escaped-set opcodes plus the commands. */
void Q2PROX_LegacyMigration_Init(void);

/* True while a managed Q2PRO-X target is being executed; the bind layer
 * uses it to demote a legacy bare `bind` line found in a pre-1.52 managed
 * file to fallback semantics. */
bool Q2PROX_Migration_LoadingManagedTarget(void);

#endif /* Q2PROX_LEGACY_MIGRATION_H */
