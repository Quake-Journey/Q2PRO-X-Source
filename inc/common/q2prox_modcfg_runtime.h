/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mod-config presets, PURE RUNTIME-OVERLAY CORE.
 *
 * Contract: TO-DO/active/tz_2026-08-03_q2prox_1_5_safe_legacy_migration_and_mod_config_presets.md
 *           sections 9, 10 and 11.
 *
 * A preset is NOT `exec + clear dirty flags`.  Everything it touches is owned
 * by a numbered ACTIVATION GENERATION so that:
 *
 *   - the value the game sees is the overlay, while every automatic writer
 *     keeps serialising the persistent BASELINE;
 *   - a later explicit player edit takes the key OUT of overlay ownership and
 *     becomes an ordinary persistent value;
 *   - leaving the mod (or loading another slot) reveals the previous baseline
 *     for cvars, binds and aliases without re-running q2config;
 *   - a generation cancelled by a target switch can never touch the new
 *     target, and its deferred queue dies with it.
 *
 * Ownership is per generation and per key, never a process-wide bool.
 *
 * Engine-header-free on purpose: the standalone harness links the SAME state
 * machine, policy tables and rollback the client runs.
 */

#ifndef Q2PROX_MODCFG_RUNTIME_H
#define Q2PROX_MODCFG_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>

#include "common/q2prox_modcfg_catalog.h"

/* ------------------------------------------------------------------ */
/* Command policy — ONE authority, used by the runtime and the tests   */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_MODCFG_CMD_NORMAL = 0,  /* runs inside the tagged segment          */
    Q2PX_MODCFG_CMD_BLOCK,       /* refused, no side effect, one warning    */
    Q2PX_MODCFG_CMD_DEFER        /* queued until the generation commits     */
} q2px_modcfg_cmdpolicy_t;

/*
 * Policy by CANONICAL command-handler name.  The caller must pass the name it
 * actually resolved (after case folding and alias expansion), never the raw
 * line, so `SET`, an alias that expands to `set`, and a nested exec all reach
 * the same verdict.
 */
q2px_modcfg_cmdpolicy_t Q2PROX_ModCfgCommandPolicy(const char *canonical);

/* The mod-selection cvars.  Changing either from inside a preset is a hard
 * block: it would swap the very target the generation belongs to. */
bool Q2PROX_ModCfgIsTargetCvarName(const char *name);

/*
 * For assignment-shaped commands, the argv index that names the cvar being
 * written, or 0 when the command is not an assignment form.  `set`, `seta`,
 * `setu`, `sets`, `reset`, `toggle` and `cycle` all name it in argv[1].
 * `resetall` needs no index: it is handled as a whole-command block.
 */
int Q2PROX_ModCfgAssignmentArg(const char *canonical);

/* True when this command line, already tokenised by the caller, ends up
 * writing a mod-selection cvar in ANY of its accepted spellings. */
bool Q2PROX_ModCfgTouchesTargetCvar(const char *canonical, int argc,
                                    const char *const *argv);

/* Enumeration so a test can assert the table itself, not a copy of it. */
int         Q2PROX_ModCfgBlockedCount(void);
const char *Q2PROX_ModCfgBlockedName(int i);
int         Q2PROX_ModCfgDeferredCount(void);
const char *Q2PROX_ModCfgDeferredName(int i);

/* ------------------------------------------------------------------ */
/* Overlay state                                                       */
/* ------------------------------------------------------------------ */

#define Q2PX_MODCFG_RT_MAX_CVARS   2048
#define Q2PX_MODCFG_RT_MAX_BINDS    256
#define Q2PX_MODCFG_RT_MAX_ALIASES  512
#define Q2PX_MODCFG_RT_MAX_DEFER     32
#define Q2PX_MODCFG_RT_NAME         64
#define Q2PX_MODCFG_RT_LINE       1024
/* Text arena for baseline/overlay values, bind commands and alias bodies. */
#define Q2PX_MODCFG_RT_ARENA     (512 * 1024)

typedef enum {
    Q2PX_MODCFG_GEN_IDLE = 0,
    Q2PX_MODCFG_GEN_RUNNING,    /* the tagged segment is still executing    */
    Q2PX_MODCFG_GEN_COMMITTED,  /* the segment drained; the overlay is live */
    Q2PX_MODCFG_GEN_CANCELLED
} q2px_modcfg_genstate_t;

typedef struct {
    char name[Q2PX_MODCFG_RT_NAME];
    int  baseline;              /* arena offset, -1 = the cvar did not exist */
    int  overlay;               /* arena offset of the value we applied      */
    bool owned;                 /* still overlay-owned (not released)        */
} q2px_modcfg_rt_cvar_t;

typedef struct {
    int  key;
    int  baseline;              /* arena offset, -1 = the key was unbound    */
    int  overlay;               /* arena offset, -1 = the preset unbound it  */
    bool owned;
} q2px_modcfg_rt_bind_t;

typedef struct {
    char name[Q2PX_MODCFG_RT_NAME];
    int  baseline;              /* arena offset, -1 = the alias did not exist */
    bool owned;
} q2px_modcfg_rt_alias_t;

typedef struct {
    /* identity */
    unsigned generation;
    q2px_modcfg_target_t target;
    int slot;
    char source[Q2PX_MODCFG_MAX_PATH];
    q2px_modcfg_genstate_t state;

    /* ownership tables */
    q2px_modcfg_rt_cvar_t  cvars[Q2PX_MODCFG_RT_MAX_CVARS];
    int cvar_count;
    q2px_modcfg_rt_bind_t  binds[Q2PX_MODCFG_RT_MAX_BINDS];
    int bind_count;
    q2px_modcfg_rt_alias_t aliases[Q2PX_MODCFG_RT_MAX_ALIASES];
    int alias_count;

    /* commands held back until the generation commits, in arrival order */
    char deferred[Q2PX_MODCFG_RT_MAX_DEFER][Q2PX_MODCFG_RT_LINE];
    int deferred_count;
    bool deferred_overflow;

    /* diagnostics */
    int blocked_count;
    char last_blocked[Q2PX_MODCFG_RT_NAME];

    /* text storage */
    char arena[Q2PX_MODCFG_RT_ARENA];
    size_t arena_used;
    bool arena_full;

    /* monotonic; never reused, so a stale tail can be recognised */
    unsigned next_generation;
} q2px_modcfg_rt_t;

void Q2PROX_ModCfgRtInit(q2px_modcfg_rt_t *rt);

/* Start a generation.  Returns its number (never 0). */
unsigned Q2PROX_ModCfgRtBegin(q2px_modcfg_rt_t *rt,
                              q2px_modcfg_target_t target, int slot,
                              const char *source);

/* True while the tagged segment of `generation` may still act. */
bool Q2PROX_ModCfgRtIsLive(const q2px_modcfg_rt_t *rt, unsigned generation);
/* True when an overlay is applied (running or committed). */
bool Q2PROX_ModCfgRtHasOverlay(const q2px_modcfg_rt_t *rt);

/* The tagged segment drained: the overlay stays, deferred commands release. */
void Q2PROX_ModCfgRtCommit(q2px_modcfg_rt_t *rt, unsigned generation);
/* The target changed under us: the generation dies, its queue with it. */
void Q2PROX_ModCfgRtCancel(q2px_modcfg_rt_t *rt, unsigned generation);

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

/*
 * A cvar was set from inside the tagged segment of `generation`.
 * `baseline` is the value BEFORE this write, or NULL when the cvar did not
 * exist.  The first write per name captures the baseline; later writes in the
 * same generation only update the overlay value.  Returns false when the
 * generation is not live or the tables are exhausted.
 */
bool Q2PROX_ModCfgRtNoteCvar(q2px_modcfg_rt_t *rt, unsigned generation,
                             const char *name, const char *baseline,
                             const char *value);

/* A cvar was set from OUTSIDE the overlay (menu, console, stufftext, code).
 * That takes the key out of overlay ownership for good. */
void Q2PROX_ModCfgRtReleaseCvar(q2px_modcfg_rt_t *rt, const char *name);

/* What an automatic writer must serialise for `name`: the persistent
 * baseline while the key is overlay-owned, otherwise the live value.
 * Returns false when the key is not overlay-owned (use the live value);
 * `*out_baseline` is NULL when the cvar did not exist before the overlay. */
bool Q2PROX_ModCfgRtCvarBaseline(const q2px_modcfg_rt_t *rt, const char *name,
                                 const char **out_baseline);

/* Bind events.  `baseline` NULL means the key was unbound;
 * `value` NULL means the preset unbound it. */
bool Q2PROX_ModCfgRtNoteBind(q2px_modcfg_rt_t *rt, unsigned generation,
                             int key, const char *baseline, const char *value);
void Q2PROX_ModCfgRtReleaseBind(q2px_modcfg_rt_t *rt, int key);
bool Q2PROX_ModCfgRtBindBaseline(const q2px_modcfg_rt_t *rt, int key,
                                 const char **out_baseline);

/* Alias events.  `baseline` NULL means the alias did not exist. */
bool Q2PROX_ModCfgRtNoteAlias(q2px_modcfg_rt_t *rt, unsigned generation,
                              const char *name, const char *baseline);
void Q2PROX_ModCfgRtReleaseAlias(q2px_modcfg_rt_t *rt, const char *name);

/* Queue a defer-after-commit command.  Order is preserved exactly. */
bool Q2PROX_ModCfgRtDefer(q2px_modcfg_rt_t *rt, unsigned generation,
                          const char *line);
int         Q2PROX_ModCfgRtDeferredCount(const q2px_modcfg_rt_t *rt);
const char *Q2PROX_ModCfgRtDeferredLine(const q2px_modcfg_rt_t *rt, int i);
void        Q2PROX_ModCfgRtClearDeferred(q2px_modcfg_rt_t *rt);

/* Record that a hard-blocked command was refused (diagnostics only). */
void Q2PROX_ModCfgRtNoteBlocked(q2px_modcfg_rt_t *rt, const char *canonical);

/* ------------------------------------------------------------------ */
/* Rollback plan                                                       */
/* ------------------------------------------------------------------ */

/*
 * Deactivation asks the core WHAT to restore and then performs it through the
 * ordinary engine setters.  Released keys are absent from the plan: a later
 * manual edit is never rolled back.
 */
typedef struct {
    const char *name;
    const char *baseline;       /* NULL: the cvar did not exist before      */
} q2px_modcfg_rt_cvar_restore_t;

typedef struct {
    int key;
    const char *baseline;       /* NULL: the key was unbound before         */
} q2px_modcfg_rt_bind_restore_t;

typedef struct {
    const char *name;
    const char *baseline;       /* NULL: the alias did not exist before     */
} q2px_modcfg_rt_alias_restore_t;

int  Q2PROX_ModCfgRtRestoreCvarCount(const q2px_modcfg_rt_t *rt);
bool Q2PROX_ModCfgRtRestoreCvar(const q2px_modcfg_rt_t *rt, int i,
                                q2px_modcfg_rt_cvar_restore_t *out);
int  Q2PROX_ModCfgRtRestoreBindCount(const q2px_modcfg_rt_t *rt);
bool Q2PROX_ModCfgRtRestoreBind(const q2px_modcfg_rt_t *rt, int i,
                                q2px_modcfg_rt_bind_restore_t *out);
int  Q2PROX_ModCfgRtRestoreAliasCount(const q2px_modcfg_rt_t *rt);
bool Q2PROX_ModCfgRtRestoreAlias(const q2px_modcfg_rt_t *rt, int i,
                                 q2px_modcfg_rt_alias_restore_t *out);

/* Drop the overlay after the caller has applied the plan. */
void Q2PROX_ModCfgRtDeactivate(q2px_modcfg_rt_t *rt);

#endif /* Q2PROX_MODCFG_RUNTIME_H */
