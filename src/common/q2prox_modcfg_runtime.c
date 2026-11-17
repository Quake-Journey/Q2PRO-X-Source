/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mod-config presets, PURE RUNTIME-OVERLAY CORE.
 * See inc/common/q2prox_modcfg_runtime.h for the contract.
 */

#include "common/q2prox_modcfg_runtime.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Local helpers                                                       */
/* ------------------------------------------------------------------ */

static char rt_lower_(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static int rt_stricmp_(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = rt_lower_(*a), cb = rt_lower_(*b);
        if (ca != cb)
            return (unsigned char)ca - (unsigned char)cb;
        if (!ca)
            return 0;
    }
}

static void rt_strlcpy_(char *dst, const char *src, size_t size)
{
    size_t len = strlen(src);
    if (size) {
        size_t n = len < size - 1 ? len : size - 1;
        memcpy(dst, src, n);
        dst[n] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Command policy tables                                               */
/* ------------------------------------------------------------------ */

/*
 * Hard block — refused outright, no side effect, no defer.  These either swap
 * the target the generation belongs to, restart the filesystem under it, or
 * write a managed config while an overlay is live (which would persist preset
 * values as if the player had chosen them).
 *
 * The list is EXACT canonical handler names.  A wildcard or an "equivalent
 * command" judgement at runtime is forbidden by the contract: a new handler
 * must be added here and to the RED matrix before it can merge.
 */
static const char *const rt_blocked_[] = {
    /* filesystem / target lifecycle */
    "fs_restart",
    /* any writer that would persist the overlay */
    "writeconfig",
    "q2prox_cfg_save",
    "q2prox_cfg_save_global",
    "q2prox_cfg_save_local",
    "q2prox_cfg_save_demo_visual",
    "q2prox_cfg_defaults",
    "q2prox_cfg_defaults_global",
    "q2prox_cfg_defaults_local",
    "q2prox_cfg_defaults_demo_visual",
    "q2prox_cfg_preset_apply",
    "q2prox_cfg_global_prefs_migrate",
    /* a preset may not load a preset */
    "q2prox_modcfg_load",
    /* and it may not take the process down */
    "quit",
    /* whole-cvar-space resets reach the target cvars too */
    "resetall",
};

/*
 * Deferred until the generation commits, in arrival order.  These are ordinary
 * and legitimate inside a profile, but running them while the tagged segment
 * is still draining would reorder the player's own late `connect`/`map`, or
 * tear down the renderer half-way through the profile.
 */
static const char *const rt_deferred_[] = {
    "vid_restart",
    "snd_restart",
    "r_reload",
    "connect",
    "reconnect",
    "disconnect",
    "followip",
    "passive",
    "map",
    "demomap",
    "demo",
    "record",
    "stop",
    "sp_dm_start_training",
    "q2prox_singleplayer",
};

/* Assignment-shaped commands whose argv[1] names the cvar being written. */
static const char *const rt_assign_[] = {
    "set", "seta", "setu", "sets", "reset", "toggle", "cycle",
};

/* The mod-selection cvars, in every spelling the engine accepts. */
static const char *const rt_target_cvars_[] = {
    "game", "fs_game",
};

int Q2PROX_ModCfgBlockedCount(void)
{
    return (int)(sizeof(rt_blocked_) / sizeof(rt_blocked_[0]));
}

const char *Q2PROX_ModCfgBlockedName(int i)
{
    if (i < 0 || i >= Q2PROX_ModCfgBlockedCount())
        return NULL;
    return rt_blocked_[i];
}

int Q2PROX_ModCfgDeferredCount(void)
{
    return (int)(sizeof(rt_deferred_) / sizeof(rt_deferred_[0]));
}

const char *Q2PROX_ModCfgDeferredName(int i)
{
    if (i < 0 || i >= Q2PROX_ModCfgDeferredCount())
        return NULL;
    return rt_deferred_[i];
}

bool Q2PROX_ModCfgIsTargetCvarName(const char *name)
{
    if (!name)
        return false;
    for (size_t i = 0; i < sizeof(rt_target_cvars_) / sizeof(rt_target_cvars_[0]); i++)
        if (!rt_stricmp_(name, rt_target_cvars_[i]))
            return true;
    return false;
}

int Q2PROX_ModCfgAssignmentArg(const char *canonical)
{
    if (!canonical)
        return 0;
    for (size_t i = 0; i < sizeof(rt_assign_) / sizeof(rt_assign_[0]); i++)
        if (!rt_stricmp_(canonical, rt_assign_[i]))
            return 1;
    return 0;
}

q2px_modcfg_cmdpolicy_t Q2PROX_ModCfgCommandPolicy(const char *canonical)
{
    if (!canonical || !canonical[0])
        return Q2PX_MODCFG_CMD_NORMAL;

    /* A bare `game` / `fs_game` line IS the cvar command for the target cvar:
     * `game opentdm` sets it, so it is blocked by identity, not by spelling. */
    if (Q2PROX_ModCfgIsTargetCvarName(canonical))
        return Q2PX_MODCFG_CMD_BLOCK;

    for (int i = 0; i < Q2PROX_ModCfgBlockedCount(); i++)
        if (!rt_stricmp_(canonical, rt_blocked_[i]))
            return Q2PX_MODCFG_CMD_BLOCK;

    for (int i = 0; i < Q2PROX_ModCfgDeferredCount(); i++)
        if (!rt_stricmp_(canonical, rt_deferred_[i]))
            return Q2PX_MODCFG_CMD_DEFER;

    return Q2PX_MODCFG_CMD_NORMAL;
}

bool Q2PROX_ModCfgTouchesTargetCvar(const char *canonical, int argc,
                                    const char *const *argv)
{
    if (!canonical)
        return false;

    /* `game opentdm` — the command name IS the cvar. */
    if (Q2PROX_ModCfgIsTargetCvarName(canonical))
        return true;

    /* `set fs_game opentdm`, `reset game`, `toggle fs_game a b`, ... */
    int arg = Q2PROX_ModCfgAssignmentArg(canonical);
    if (arg && argv && argc > arg)
        return Q2PROX_ModCfgIsTargetCvarName(argv[arg]);

    return false;
}

/* ------------------------------------------------------------------ */
/* Arena                                                               */
/* ------------------------------------------------------------------ */

/* Returns an arena offset, or -2 when the arena is exhausted.  -1 is the
 * reserved "there was nothing here" marker and is never allocated. */
static int rt_store_(q2px_modcfg_rt_t *rt, const char *s)
{
    if (!s)
        return -1;
    size_t n = strlen(s) + 1;
    if (rt->arena_used + n > sizeof(rt->arena)) {
        rt->arena_full = true;
        return -2;
    }
    int off = (int)rt->arena_used;
    memcpy(rt->arena + off, s, n);
    rt->arena_used += n;
    return off;
}

static const char *rt_text_(const q2px_modcfg_rt_t *rt, int off)
{
    if (off < 0)
        return NULL;
    return rt->arena + off;
}

/* ------------------------------------------------------------------ */
/* Generation lifecycle                                                */
/* ------------------------------------------------------------------ */

void Q2PROX_ModCfgRtInit(q2px_modcfg_rt_t *rt)
{
    if (!rt)
        return;
    memset(rt, 0, sizeof(*rt));
    rt->state = Q2PX_MODCFG_GEN_IDLE;
    rt->next_generation = 1;
}

unsigned Q2PROX_ModCfgRtBegin(q2px_modcfg_rt_t *rt,
                              q2px_modcfg_target_t target, int slot,
                              const char *source)
{
    if (!rt)
        return 0;

    /* Beginning a new generation always drops whatever the previous one left
     * queued: its deferred commands belong to it alone. */
    unsigned gen = rt->next_generation++;
    if (!rt->next_generation)
        rt->next_generation = 1;

    rt->generation = gen;
    rt->target = target;
    rt->slot = slot;
    rt->state = Q2PX_MODCFG_GEN_RUNNING;
    rt->source[0] = 0;
    if (source)
        rt_strlcpy_(rt->source, source, sizeof(rt->source));

    rt->cvar_count = 0;
    rt->bind_count = 0;
    rt->alias_count = 0;
    rt->deferred_count = 0;
    rt->deferred_overflow = false;
    rt->blocked_count = 0;
    rt->last_blocked[0] = 0;
    rt->arena_used = 0;
    rt->arena_full = false;
    return gen;
}

bool Q2PROX_ModCfgRtIsLive(const q2px_modcfg_rt_t *rt, unsigned generation)
{
    if (!rt || !generation)
        return false;
    /* EXACT generation identity: a stale tail carries an older number and is
     * refused even though a newer generation is running. */
    return rt->generation == generation
        && rt->state == Q2PX_MODCFG_GEN_RUNNING;
}

bool Q2PROX_ModCfgRtHasOverlay(const q2px_modcfg_rt_t *rt)
{
    if (!rt)
        return false;
    return rt->state == Q2PX_MODCFG_GEN_RUNNING
        || rt->state == Q2PX_MODCFG_GEN_COMMITTED;
}

void Q2PROX_ModCfgRtCommit(q2px_modcfg_rt_t *rt, unsigned generation)
{
    if (!Q2PROX_ModCfgRtIsLive(rt, generation))
        return;                     /* a cancelled generation's end is a no-op */
    rt->state = Q2PX_MODCFG_GEN_COMMITTED;
}

void Q2PROX_ModCfgRtCancel(q2px_modcfg_rt_t *rt, unsigned generation)
{
    if (!rt || rt->generation != generation)
        return;
    if (rt->state != Q2PX_MODCFG_GEN_RUNNING
     && rt->state != Q2PX_MODCFG_GEN_COMMITTED)
        return;
    rt->state = Q2PX_MODCFG_GEN_CANCELLED;
    /* Only this generation's queue dies.  Independent console/UI/stufftext
     * lineages are not ours to touch and are not represented here at all. */
    rt->deferred_count = 0;
    rt->deferred_overflow = false;
}

void Q2PROX_ModCfgRtDeactivate(q2px_modcfg_rt_t *rt)
{
    if (!rt)
        return;
    rt->state = Q2PX_MODCFG_GEN_IDLE;
    rt->cvar_count = 0;
    rt->bind_count = 0;
    rt->alias_count = 0;
    rt->deferred_count = 0;
    rt->deferred_overflow = false;
    rt->arena_used = 0;
    rt->arena_full = false;
    rt->slot = 0;
    rt->source[0] = 0;
}

/* ------------------------------------------------------------------ */
/* Cvar ownership                                                      */
/* ------------------------------------------------------------------ */

static q2px_modcfg_rt_cvar_t *rt_find_cvar_(q2px_modcfg_rt_t *rt,
                                            const char *name)
{
    for (int i = 0; i < rt->cvar_count; i++)
        if (!rt_stricmp_(rt->cvars[i].name, name))
            return &rt->cvars[i];
    return NULL;
}

bool Q2PROX_ModCfgRtNoteCvar(q2px_modcfg_rt_t *rt, unsigned generation,
                             const char *name, const char *baseline,
                             const char *value)
{
    if (!rt || !name || !name[0])
        return false;
    if (!Q2PROX_ModCfgRtIsLive(rt, generation))
        return false;

    q2px_modcfg_rt_cvar_t *rec = rt_find_cvar_(rt, name);
    if (rec) {
        /* The baseline was captured by the FIRST write; a preset that sets the
         * same cvar twice must not adopt its own earlier value as baseline. */
        int off = rt_store_(rt, value);
        if (off == -2)
            return false;
        rec->overlay = off;
        rec->owned = true;
        return true;
    }

    if (rt->cvar_count >= Q2PX_MODCFG_RT_MAX_CVARS)
        return false;

    int base_off = rt_store_(rt, baseline);
    if (base_off == -2)
        return false;
    int over_off = rt_store_(rt, value);
    if (over_off == -2)
        return false;

    rec = &rt->cvars[rt->cvar_count++];
    memset(rec, 0, sizeof(*rec));
    rt_strlcpy_(rec->name, name, sizeof(rec->name));
    rec->baseline = base_off;
    rec->overlay = over_off;
    rec->owned = true;
    return true;
}

void Q2PROX_ModCfgRtReleaseCvar(q2px_modcfg_rt_t *rt, const char *name)
{
    if (!rt || !name)
        return;
    q2px_modcfg_rt_cvar_t *rec = rt_find_cvar_(rt, name);
    if (rec)
        rec->owned = false;
}

bool Q2PROX_ModCfgRtCvarBaseline(const q2px_modcfg_rt_t *rt, const char *name,
                                 const char **out_baseline)
{
    if (out_baseline)
        *out_baseline = NULL;
    if (!rt || !name || !Q2PROX_ModCfgRtHasOverlay(rt))
        return false;
    for (int i = 0; i < rt->cvar_count; i++) {
        if (rt_stricmp_(rt->cvars[i].name, name))
            continue;
        if (!rt->cvars[i].owned)
            return false;           /* released: the live value IS persistent */
        if (out_baseline)
            *out_baseline = rt_text_(rt, rt->cvars[i].baseline);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Bind ownership                                                      */
/* ------------------------------------------------------------------ */

static q2px_modcfg_rt_bind_t *rt_find_bind_(q2px_modcfg_rt_t *rt, int key)
{
    for (int i = 0; i < rt->bind_count; i++)
        if (rt->binds[i].key == key)
            return &rt->binds[i];
    return NULL;
}

bool Q2PROX_ModCfgRtNoteBind(q2px_modcfg_rt_t *rt, unsigned generation,
                             int key, const char *baseline, const char *value)
{
    if (!rt || key < 0)
        return false;
    if (!Q2PROX_ModCfgRtIsLive(rt, generation))
        return false;

    q2px_modcfg_rt_bind_t *rec = rt_find_bind_(rt, key);
    if (rec) {
        int off = rt_store_(rt, value);
        if (off == -2)
            return false;
        rec->overlay = off;
        rec->owned = true;
        return true;
    }

    if (rt->bind_count >= Q2PX_MODCFG_RT_MAX_BINDS)
        return false;

    int base_off = rt_store_(rt, baseline);
    if (base_off == -2)
        return false;
    int over_off = rt_store_(rt, value);
    if (over_off == -2)
        return false;

    rec = &rt->binds[rt->bind_count++];
    memset(rec, 0, sizeof(*rec));
    rec->key = key;
    rec->baseline = base_off;
    rec->overlay = over_off;
    rec->owned = true;
    return true;
}

void Q2PROX_ModCfgRtReleaseBind(q2px_modcfg_rt_t *rt, int key)
{
    if (!rt)
        return;
    q2px_modcfg_rt_bind_t *rec = rt_find_bind_(rt, key);
    if (rec)
        rec->owned = false;
}

bool Q2PROX_ModCfgRtBindBaseline(const q2px_modcfg_rt_t *rt, int key,
                                 const char **out_baseline)
{
    if (out_baseline)
        *out_baseline = NULL;
    if (!rt || !Q2PROX_ModCfgRtHasOverlay(rt))
        return false;
    for (int i = 0; i < rt->bind_count; i++) {
        if (rt->binds[i].key != key)
            continue;
        if (!rt->binds[i].owned)
            return false;
        if (out_baseline)
            *out_baseline = rt_text_(rt, rt->binds[i].baseline);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Alias ownership                                                     */
/* ------------------------------------------------------------------ */

static q2px_modcfg_rt_alias_t *rt_find_alias_(q2px_modcfg_rt_t *rt,
                                              const char *name)
{
    for (int i = 0; i < rt->alias_count; i++)
        if (!rt_stricmp_(rt->aliases[i].name, name))
            return &rt->aliases[i];
    return NULL;
}

bool Q2PROX_ModCfgRtNoteAlias(q2px_modcfg_rt_t *rt, unsigned generation,
                              const char *name, const char *baseline)
{
    if (!rt || !name || !name[0])
        return false;
    if (!Q2PROX_ModCfgRtIsLive(rt, generation))
        return false;

    if (rt_find_alias_(rt, name))
        return true;                /* the first body is the one to restore */

    if (rt->alias_count >= Q2PX_MODCFG_RT_MAX_ALIASES)
        return false;

    int base_off = rt_store_(rt, baseline);
    if (base_off == -2)
        return false;

    q2px_modcfg_rt_alias_t *rec = &rt->aliases[rt->alias_count++];
    memset(rec, 0, sizeof(*rec));
    rt_strlcpy_(rec->name, name, sizeof(rec->name));
    rec->baseline = base_off;
    rec->owned = true;
    return true;
}

void Q2PROX_ModCfgRtReleaseAlias(q2px_modcfg_rt_t *rt, const char *name)
{
    if (!rt || !name)
        return;
    q2px_modcfg_rt_alias_t *rec = rt_find_alias_(rt, name);
    if (rec)
        rec->owned = false;
}

/* ------------------------------------------------------------------ */
/* Deferred queue                                                      */
/* ------------------------------------------------------------------ */

bool Q2PROX_ModCfgRtDefer(q2px_modcfg_rt_t *rt, unsigned generation,
                          const char *line)
{
    if (!rt || !line || !line[0])
        return false;
    if (!Q2PROX_ModCfgRtIsLive(rt, generation))
        return false;
    if (rt->deferred_count >= Q2PX_MODCFG_RT_MAX_DEFER) {
        /* Never silently drop: the caller reports the overflow to the player. */
        rt->deferred_overflow = true;
        return false;
    }
    if (strlen(line) >= Q2PX_MODCFG_RT_LINE) {
        rt->deferred_overflow = true;
        return false;
    }
    rt_strlcpy_(rt->deferred[rt->deferred_count], line, Q2PX_MODCFG_RT_LINE);
    rt->deferred_count++;
    return true;
}

int Q2PROX_ModCfgRtDeferredCount(const q2px_modcfg_rt_t *rt)
{
    return rt ? rt->deferred_count : 0;
}

const char *Q2PROX_ModCfgRtDeferredLine(const q2px_modcfg_rt_t *rt, int i)
{
    if (!rt || i < 0 || i >= rt->deferred_count)
        return NULL;
    return rt->deferred[i];
}

void Q2PROX_ModCfgRtClearDeferred(q2px_modcfg_rt_t *rt)
{
    if (!rt)
        return;
    rt->deferred_count = 0;
    rt->deferred_overflow = false;
}

void Q2PROX_ModCfgRtNoteBlocked(q2px_modcfg_rt_t *rt, const char *canonical)
{
    if (!rt)
        return;
    rt->blocked_count++;
    if (canonical)
        rt_strlcpy_(rt->last_blocked, canonical, sizeof(rt->last_blocked));
}

/* ------------------------------------------------------------------ */
/* Rollback plan                                                       */
/* ------------------------------------------------------------------ */

int Q2PROX_ModCfgRtRestoreCvarCount(const q2px_modcfg_rt_t *rt)
{
    int n = 0;
    if (!rt)
        return 0;
    for (int i = 0; i < rt->cvar_count; i++)
        if (rt->cvars[i].owned)
            n++;
    return n;
}

bool Q2PROX_ModCfgRtRestoreCvar(const q2px_modcfg_rt_t *rt, int i,
                                q2px_modcfg_rt_cvar_restore_t *out)
{
    int n = 0;
    if (!rt || !out || i < 0)
        return false;
    for (int j = 0; j < rt->cvar_count; j++) {
        if (!rt->cvars[j].owned)
            continue;
        if (n++ != i)
            continue;
        out->name = rt->cvars[j].name;
        out->baseline = rt_text_(rt, rt->cvars[j].baseline);
        return true;
    }
    return false;
}

int Q2PROX_ModCfgRtRestoreBindCount(const q2px_modcfg_rt_t *rt)
{
    int n = 0;
    if (!rt)
        return 0;
    for (int i = 0; i < rt->bind_count; i++)
        if (rt->binds[i].owned)
            n++;
    return n;
}

bool Q2PROX_ModCfgRtRestoreBind(const q2px_modcfg_rt_t *rt, int i,
                                q2px_modcfg_rt_bind_restore_t *out)
{
    int n = 0;
    if (!rt || !out || i < 0)
        return false;
    for (int j = 0; j < rt->bind_count; j++) {
        if (!rt->binds[j].owned)
            continue;
        if (n++ != i)
            continue;
        out->key = rt->binds[j].key;
        out->baseline = rt_text_(rt, rt->binds[j].baseline);
        return true;
    }
    return false;
}

int Q2PROX_ModCfgRtRestoreAliasCount(const q2px_modcfg_rt_t *rt)
{
    int n = 0;
    if (!rt)
        return 0;
    for (int i = 0; i < rt->alias_count; i++)
        if (rt->aliases[i].owned)
            n++;
    return n;
}

bool Q2PROX_ModCfgRtRestoreAlias(const q2px_modcfg_rt_t *rt, int i,
                                 q2px_modcfg_rt_alias_restore_t *out)
{
    int n = 0;
    if (!rt || !out || i < 0)
        return false;
    for (int j = 0; j < rt->alias_count; j++) {
        if (!rt->aliases[j].owned)
            continue;
        if (n++ != i)
            continue;
        out->name = rt->aliases[j].name;
        out->baseline = rt_text_(rt, rt->aliases[j].baseline);
        return true;
    }
    return false;
}
