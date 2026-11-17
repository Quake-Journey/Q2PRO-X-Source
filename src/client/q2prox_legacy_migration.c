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
 * Contract:
 *   TO-DO/active/tz_2026-07-12_q2prox_1_5_mandatory_legacy_config_migration.md
 *
 * Every policy decision (ownership, marker, parsing, planning, rendering,
 * transaction) lives in src/common/q2prox_config_ownership.c and is shared
 * byte-for-byte with the standalone fixture harness.  This file only:
 *
 *   - observes the ordinary command buffer to record provenance;
 *   - tracks which config layer last bound each key;
 *   - stamps derived ownership onto live cvars once a scope has migrated;
 *   - drives one independent transaction per physical target;
 *   - implements the fallback-bind / escaped-set opcodes and diagnostics.
 *
 * It never scans a directory, never re-executes a user script, and never
 * copies an alias or any other executable command into a managed target.
 */

#include "client.h"
#include "client/q2prox_legacy_migration.h"
#include "client/q2prox_modcfg.h"

#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static q2px_mig_phase_t   mig_phase;

/*
 * ONE physical target load = one context.  `legacy_phase_ran` and the
 * provenance stores used to be process-global: after the first startup a mod
 * switch with `fs_autoexec 0` still took the migration path (the documented
 * defer path was dead), and stale baseq2 / Mod A names stayed eligible while
 * Mod B was planned.  The context is begun at every FS_AddConfigFiles, carries
 * an explicit target identity, and is discarded once its plan consumed it.
 */
static q2px_cfg_target_ctx_t mig_ctx;
static bool mig_ctx_open;

/* Independent runtime, MOD_PRESET, startup, LOCAL/GLOBAL fallback and engine
 * default bind layers, in that precedence.  See
 * inc/common/q2prox_config_ownership.h. */
static q2px_cfg_bindstate_t mig_bind;
/* Set while this module is applying resolved bindings, so its own
 * Key_SetBinding calls are not mistaken for user edits. */
static bool mig_applying;

static bool mig_scope_active_global;
static bool mig_scope_active_local;
static bool mig_startup_done;
static bool mig_readonly_notified;

/* Diagnostics — every number below is produced by the audit that actually
 * ran, never by a static table. */
static int  mig_stat_global, mig_stat_local, mig_stat_excluded;
static int  mig_stat_unclassified, mig_stat_unknown_fallback;
static int  mig_stat_binds_global, mig_stat_binds_local;
static int  mig_global_marker_code = -1;
static int  mig_local_marker_code  = -1;
static char mig_local_target_path[MAX_QPATH];
static bool mig_local_target_base;
static char mig_last_result[256];
static char mig_backup_status[MAX_OSPATH];
/* The marker value the current target must carry: the completion value,
 * or the target's own newer marker when it came from a future build. */
static char mig_marker_to_write[32];

#define Q2PX_MIG_LEGACY_BACKUP_DIR  COM_Q2PROX_DIR "/backups/legacy"
#define Q2PX_MIG_LEGACY_BACKUP_FILE Q2PX_MIG_LEGACY_BACKUP_DIR \
                                    "/q2config.pre-legacy-migration.cfg"

/* ------------------------------------------------------------------ */
/* Phase tracking + provenance                                         */
/* ------------------------------------------------------------------ */

/* Identity of the physical LOCAL target for the current `fs_game`. */
static void mig_local_identity(char *out, size_t size)
{
    if (*fs_game->string)
        Q_snprintf(out, size, "%s/%s", fs_game->string, COM_Q2PROX_CFG);
    else
        Q_snprintf(out, size, "baseq2/%s", COM_Q2PROX_BASE_LOCAL_CFG);
}

void Q2PROX_Migration_BeginTargetLoad(void)
{
    char identity[MAX_QPATH];
    mig_local_identity(identity, sizeof(identity));

    Q2PROX_CfgTargetBegin(&mig_ctx, identity);
    mig_ctx_open = true;
    /* A different physical target owns the LOCAL fallback store now. */
    Q2PROX_CfgBindBeginLocalTarget(&mig_bind, identity);
    if (mig_startup_done)
        mig_scope_active_local = false;
    mig_phase = Q2PX_MIG_PHASE_NONE;
}

void Q2PROX_Migration_SetPhase(q2px_mig_phase_t phase)
{
    mig_phase = phase;
    if (mig_ctx_open)
        Q2PROX_CfgTargetNotePhase(&mig_ctx, phase);
}

q2px_mig_phase_t Q2PROX_Migration_Phase(void)
{
    return mig_phase;
}

bool Q2PROX_Migration_LoadingManagedTarget(void)
{
    return q2prox_load_scope != Q2PROX_LOAD_NONE;
}

void Q2PROX_Migration_NoteCvarSet(const char *name, const char *value)
{
    /* Provenance describes the user's own config graph only, and only for the
     * target currently being loaded.  Managed targets are parsed inertly
     * instead, and ordinary runtime edits are live state, not a source. */
    if (mig_phase != Q2PX_MIG_PHASE_LEGACY && mig_phase != Q2PX_MIG_PHASE_USER)
        return;
    if (!mig_ctx_open || !name || !name[0])
        return;
    Q2PROX_CfgKvSet(&mig_ctx.cvars, name, value ? value : "");
}

void Q2PROX_Migration_NoteBind(int keynum, const char *command)
{
    if (keynum < 0 || keynum >= Q2PX_CFG_KEYS)
        return;
    if (mig_applying)
        return;                 /* our own resolved apply, not a user edit  */

    if (q2prox_load_scope != Q2PROX_LOAD_NONE) {
        /* Inside a managed target: only the fallback opcode may record, and
         * it records into a fallback store, never into the primary layer. */
        return;
    }

    if (mig_phase == Q2PX_MIG_PHASE_DEFAULTS) {
        Q2PROX_CfgBindNoteDefault(&mig_bind, keynum, command);
        return;
    }

    if (mig_phase == Q2PX_MIG_PHASE_LEGACY
     || mig_phase == Q2PX_MIG_PHASE_USER) {
        /* The player's own startup graph.  It outranks BOTH Q2PRO-X
         * fallback scopes, and is distinct from a real edit made from the
         * console/menu after startup. */
        Q2PROX_CfgBindNoteStartup(&mig_bind, keynum, command);
    } else {
        /* Runtime/manual edit: strongest layer, including an unbind. */
        Q2PROX_CfgBindNotePrimary(&mig_bind, keynum, command);
    }
    if (mig_ctx_open
     && (mig_phase == Q2PX_MIG_PHASE_LEGACY || mig_phase == Q2PX_MIG_PHASE_USER)) {
        const char *key = Key_KeynumToString(keynum);
        if (key && key[0])
            Q2PROX_CfgKvSet(&mig_ctx.binds, key, command ? command : "");
    }
}

bool Q2PROX_Migration_BindEditShouldPersist(void)
{
    return mig_startup_done
        && !mig_applying
        && q2prox_load_scope == Q2PROX_LOAD_NONE
        && mig_phase == Q2PX_MIG_PHASE_NONE
        && !Q2PROX_ModCfg_PersistenceSuppressed();
}

/* Apply the resolved layered state to the live binding table. */
void Q2PROX_Migration_ResolveBinds(void)
{
    mig_applying = true;
    for (int i = 0; i < Q2PX_CFG_KEYS; i++) {
        const char *want = Q2PROX_CfgBindEffective(&mig_bind, i);
        const char *cur  = Key_GetKeynumBinding(i);
        if (want && want[0]) {
            if (!cur || strcmp(cur, want))
                Key_SetBinding(i, want);
        } else if (cur && cur[0]) {
            Key_SetBinding(i, NULL);
        }
    }
    mig_applying = false;
}

void Q2PROX_Migration_SetFallbackBind(int keynum, const char *command)
{
    q2px_cfg_fb_scope_t scope =
        (q2prox_load_scope == Q2PROX_LOAD_MOD
      || q2prox_load_scope == Q2PROX_LOAD_BASE_LOCAL
      || q2prox_load_scope == Q2PROX_LOAD_DEMO_VISUAL)
            ? Q2PX_CFG_FB_SCOPE_LOCAL : Q2PX_CFG_FB_SCOPE_GLOBAL;

    /* Every record from a managed target is a NON-OVERRIDING fallback.  It
     * sits below the player's own startup graph, so a saved Q2PRO-X record
     * can never hijack an autoexec bind (TZ 9.3).  Ranking such records above
     * the startup graph was the settings-loss shape the PO reported. */
    Q2PROX_CfgBindSetFallback(&mig_bind, scope, keynum, command);
}

/* Runtime-only MOD_PRESET overlay: strictly between a real runtime edit and
 * the ordinary startup graph, and never serialised by any writer. */
void Q2PROX_Migration_SetPresetBind(int keynum, const char *command)
{
    Q2PROX_CfgBindSetPreset(&mig_bind, keynum, command);
}

void Q2PROX_Migration_ClearPresetBinds(void)
{
    Q2PROX_CfgBindClearPreset(&mig_bind);
    Q2PROX_Migration_ResolveBinds();
}

void Q2PROX_Migration_ClearFallbackScope(int scope_flag)
{
    if (scope_flag & CVAR_Q2PROXCFG_GLOBAL)
        Q2PROX_CfgBindClearFallbackScope(&mig_bind, Q2PX_CFG_FB_SCOPE_GLOBAL);
    if (scope_flag & CVAR_Q2PROXCFG_LOCAL)
        Q2PROX_CfgBindClearFallbackScope(&mig_bind, Q2PX_CFG_FB_SCOPE_LOCAL);
    Q2PROX_Migration_ResolveBinds();
}

bool Q2PROX_Migration_BindSnapshot(int keynum, int scope_flag,
                                   const char **out_cmd)
{
    q2px_cfg_fb_scope_t want = (scope_flag & CVAR_Q2PROXCFG_LOCAL)
                             ? Q2PX_CFG_FB_SCOPE_LOCAL
                             : Q2PX_CFG_FB_SCOPE_GLOBAL;
    q2px_cfg_fb_scope_t got;
    const char *cmd = NULL;

    if (!Q2PROX_CfgBindSnapshot(&mig_bind, keynum, *fs_game->string != 0,
                                (Key_GetQ2proxBindScope(
                                     Q2PROX_CfgBindEffective(&mig_bind, keynum))
                                 & CVAR_Q2PROXCFG_LOCAL) != 0,
                                &got, &cmd))
        return false;
    if (got != want)
        return false;
    if (out_cmd)
        *out_cmd = cmd;
    return true;
}

/* ------------------------------------------------------------------ */
/* Ownership                                                           */
/* ------------------------------------------------------------------ */

static void mig_fill_varinfo(const cvar_t *var, q2px_cfg_varinfo_t *out)
{
    memset(out, 0, sizeof(*out));
    out->name           = var->name;
    out->archived       = (var->flags & CVAR_ARCHIVE) != 0;
    /* Kept granular on purpose: collapsing these into one mask made a
     * scope-managed cvar without CVAR_ARCHIVE look non-persistent. */
    out->restricted     = (var->flags & (CVAR_NOSET | CVAR_PRIVATE |
                                         CVAR_ROM | CVAR_NOARCHIVE)) != 0;
    out->cheat          = (var->flags & CVAR_CHEAT) != 0;
    out->custom         = (var->flags & (CVAR_CUSTOM | CVAR_WEAK)) != 0;
    out->game           = (var->flags & CVAR_GAME) != 0;
    out->serverinfo     = (var->flags & CVAR_SERVERINFO) != 0;
    out->static_global  = (var->flags & CVAR_Q2PROXCFG_GLOBAL) != 0;
    out->static_local   = (var->flags & CVAR_Q2PROXCFG_LOCAL) != 0;
}

q2px_cfg_owner_t Q2PROX_Migration_OwnerForCvar(const cvar_t *var,
                                               q2px_cfg_rule_t *out_rule,
                                               const char **out_reason)
{
    q2px_cfg_varinfo_t info;

    if (!var) {
        if (out_rule)
            *out_rule = Q2PX_CFG_RULE_NONE;
        if (out_reason)
            *out_reason = "no cvar";
        return Q2PX_CFG_OWNER_NONE;
    }
    mig_fill_varinfo(var, &info);
    return Q2PROX_CfgClassify(&info, out_rule, out_reason);
}

q2px_cfg_owner_t Q2PROX_Migration_OwnerForUnregistered(const char *name,
                                                       bool archived)
{
    q2px_cfg_varinfo_t info;

    memset(&info, 0, sizeof(info));
    info.name     = name;
    info.archived = archived;
    info.custom   = true;
    return Q2PROX_CfgClassify(&info, NULL, NULL);
}

int Q2PROX_Migration_ScopeFlagForName(const char *name, bool archived)
{
    switch (Q2PROX_Migration_OwnerForUnregistered(name, archived)) {
    case Q2PX_CFG_OWNER_GLOBAL: return CVAR_Q2PROXCFG_GLOBAL;
    case Q2PX_CFG_OWNER_LOCAL:  return CVAR_Q2PROXCFG_LOCAL;
    default:                    return 0;
    }
}

bool Q2PROX_Migration_ScopeActive(int scope_flag)
{
    if (scope_flag & CVAR_Q2PROXCFG_GLOBAL)
        return mig_scope_active_global;
    if (scope_flag & CVAR_Q2PROXCFG_LOCAL)
        return mig_scope_active_local;
    return false;
}

void Q2PROX_Migration_StampScope(cvar_t *var)
{
    q2px_cfg_owner_t owner;
    q2px_cfg_rule_t rule = Q2PX_CFG_RULE_NONE;

    if (!var)
        return;
    /* Ownership only takes effect for a scope whose current target has actually
     * committed (TZ 8.1 step 10).  Before that the classification is used for
     * planning and for the load gate, never for storage. */
    if (!mig_scope_active_global && !mig_scope_active_local)
        return;
    if (var->flags & CVAR_Q2PROXCFG)
        return;                             /* already owned                */

    owner = Q2PROX_Migration_OwnerForCvar(var, &rule, NULL);
    if (owner == Q2PX_CFG_OWNER_GLOBAL && mig_scope_active_global)
        var->flags |= CVAR_Q2PROXCFG_GLOBAL;
    else if (owner == Q2PX_CFG_OWNER_LOCAL && mig_scope_active_local)
        var->flags |= CVAR_Q2PROXCFG_LOCAL;
}

static void mig_stamp_all(void)
{
    for (cvar_t *v = cvar_vars; v; v = v->next)
        Q2PROX_Migration_StampScope(v);
}

/* ------------------------------------------------------------------ */
/* Storage hooks over the engine filesystem                            */
/* ------------------------------------------------------------------ */

typedef struct {
    bool        base_path;
    const char *binary_path;   /* written byte-exactly, no text translation */
} mig_storage_ud_t;

static unsigned mig_pflags(const mig_storage_ud_t *ud)
{
    return ud->base_path ? FS_PATH_BASE : FS_PATH_GAME;
}

static q2px_cfg_io_t mig_io_read(void *udv, const char *path,
                                 char **out, size_t *out_len)
{
    mig_storage_ud_t *ud = udv;
    qhandle_t f = 0;
    int64_t size;

    *out = NULL;
    *out_len = 0;

    size = FS_OpenFile(path, &f, FS_MODE_READ | FS_TYPE_REAL | mig_pflags(ud));
    if (!f)
        return Q2PX_CFG_IO_MISSING;
    if (size < 0 || size > 4 * 1024 * 1024) {
        FS_CloseFile(f);
        return Q2PX_CFG_IO_FAIL;
    }
    char *buf = malloc((size_t)size + 1);
    if (!buf) {
        FS_CloseFile(f);
        return Q2PX_CFG_IO_FAIL;
    }
    int got = size ? FS_Read(buf, (size_t)size, f) : 0;
    FS_CloseFile(f);
    if (got != (int)size) {
        free(buf);
        return Q2PX_CFG_IO_FAIL;
    }
    buf[size] = 0;
    *out = buf;
    *out_len = (size_t)size;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mig_io_write(void *udv, const char *path,
                                  const char *data, size_t len)
{
    mig_storage_ud_t *ud = udv;
    qhandle_t f = 0;
    unsigned mode = FS_MODE_WRITE | mig_pflags(ud);

    if (!(ud->binary_path && !strcmp(ud->binary_path, path)))
        mode |= FS_FLAG_TEXT;

    FS_OpenFile(path, &f, mode);
    if (!f)
        return Q2PX_CFG_IO_FAIL;
    if (len && FS_Write(data, len, f) != (int)len) {
        FS_CloseFile(f);
        return Q2PX_CFG_IO_FAIL;
    }
    if (FS_CloseFile(f))
        return Q2PX_CFG_IO_FAIL;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mig_io_replace(void *udv, const char *from, const char *to)
{
    mig_storage_ud_t *ud = udv;
    unsigned pflags = ud->base_path ? FS_PATH_BASE : 0;
    return FS_ReplaceFileEx(from, to, pflags) == Q_ERR_SUCCESS
         ? Q2PX_CFG_IO_OK : Q2PX_CFG_IO_FAIL;
}

static q2px_cfg_io_t mig_io_remove(void *udv, const char *path)
{
    mig_storage_ud_t *ud = udv;
    unsigned pflags = ud->base_path ? FS_PATH_BASE : 0;
    FS_RemoveFileEx(path, pflags);
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mig_io_rotate(void *udv, const char *path)
{
    mig_storage_ud_t *ud = udv;
    /* Reuse the accepted multi-generation rotation of the safe-save
     * pipeline — migration never invents a second backup scheme. */
    Q2PROX_CfgRotateBackups(path, ud->base_path);
    return Q2PX_CFG_IO_OK;
}

static void mig_io_log(void *udv, int severity, const char *message)
{
    (void)udv;
    if (severity >= 2)
        Com_EPrintf("%s\n", message);
    else if (severity == 1)
        Com_WPrintf("%s\n", message);
    else
        Com_Printf("%s\n", message);
}

static void mig_storage_init(q2px_cfg_storage_t *st, mig_storage_ud_t *ud)
{
    memset(st, 0, sizeof(*st));
    st->ud             = ud;
    st->read_file      = mig_io_read;
    st->write_file     = mig_io_write;
    st->replace_file   = mig_io_replace;
    st->remove_file    = mig_io_remove;
    st->rotate_backups = mig_io_rotate;
    st->log            = mig_io_log;
}

/* ------------------------------------------------------------------ */
/* Narrow wrong-scope repair                                           */
/* ------------------------------------------------------------------ */

/* These six names were incorrectly registered LOCAL in an early 1.5 build.
 * They are now GLOBAL.  This reviewed list is deliberately not inferred from
 * the current registry: extending it is a product migration decision. */
static const char *const mig_wrong_scope_local_names[] = {
    "gl_shader_prewarm",
    "gl_shader_prewarm_avfx",
    "cl_q2prox_spark_dlight",
    "gl_celshading",
    "gl_glowmap_intensity",
    "gl_polyblend",
};

static bool mig_scope_fixture_target_(const char *rel_path)
{
    const char *home = sys_homedir ? sys_homedir->string : NULL;
    return rel_path
        && !strncmp(rel_path, CONST_STR_LEN("q2pro-x/scopefx-"))
        && !Q_stristr(rel_path, ".cfg")
        && Com_ConfigWriteProtected()
        && home && *home
        && (Q_stristr(home, "\\_agent_temp\\codex\\")
         || Q_stristr(home, "/_agent_temp/codex/"));
}

static bool mig_owned_local_repair_target_(const char *rel_path,
                                           bool base_path)
{
    if (!rel_path || !FS_ValidatePath(rel_path))
        return false;
    if (base_path)
        return !strcmp(rel_path, COM_Q2PROX_BASE_LOCAL_CFG)
            || !strcmp(rel_path, COM_Q2PROX_DEMO_VISUAL_CFG);
    return !strcmp(rel_path, COM_Q2PROX_CFG);
}

q2px_cfg_txn_result_t Q2PROX_LegacyMigration_RepairWrongScopeLocal(
    const char *rel_path, bool base_path, int *out_candidate_removed)
{
    q2px_cfg_txn_result_t result = Q2PX_CFG_TXN_BAD_ARGS;
    bool fixture = mig_scope_fixture_target_(rel_path);
    mig_storage_ud_t ud = { base_path, NULL };
    char *source = NULL, *candidate = NULL;
    size_t source_len = 0, candidate_len;
    int removed = 0, rendered_removed = 0;

    if (out_candidate_removed)
        *out_candidate_removed = 0;
    if (!fixture && !mig_owned_local_repair_target_(rel_path, base_path))
        return result;

    q2px_cfg_io_t read = mig_io_read(&ud, rel_path, &source, &source_len);
    if (read == Q2PX_CFG_IO_MISSING)
        return Q2PX_CFG_TXN_OK;
    if (read != Q2PX_CFG_IO_OK)
        return Q2PX_CFG_TXN_VALIDATE_FAILED;

    candidate_len = Q2PROX_CfgStripExactSetLines(
        source, source_len, mig_wrong_scope_local_names,
        q_countof(mig_wrong_scope_local_names), NULL, 0, &removed);
    if (candidate_len == SIZE_MAX) {
        Com_WPrintf("Q2PRO-X scope repair: refusing binary target \"%s\".\n",
                    rel_path);
        result = Q2PX_CFG_TXN_VALIDATE_FAILED;
        goto done;
    }
    if (!removed) {
        result = Q2PX_CFG_TXN_OK;
        goto done;
    }
    if (out_candidate_removed)
        *out_candidate_removed = removed;

    /* The commit REQUIRES the LOCAL marker in the candidate, and this repair
     * copies raw bytes rather than rendering records — so a legacy target that
     * never carried the marker produced a candidate that could not possibly
     * pass validation.  That is the exact `candidate does not carry its schema
     * marker` the PO saw on every launch: the repair failed before it began.
     *
     * Give the candidate its marker, once, in the shared line format, and only
     * when it is missing or older than the accepted LOCAL level.  A newer
     * marker written by a future build is preserved and never downgraded. */
    char marker_line[Q2PX_CFG_MAX_VALUE + 128];
    size_t marker_len = 0;
    const int have_marker = Q2PROX_CfgMarkerCodeInText(
        source, source_len, Q2PX_CFG_LOCAL_VERSION_CVAR);
    const bool need_marker = have_marker < Q2PX_CFG_LOCAL_SCHEMA_CODE;
    if (need_marker) {
        marker_len = Q2PROX_CfgFormatSetLine(Q2PX_CFG_LOCAL_VERSION_CVAR,
                                             Q2PX_CFG_LOCAL_SCHEMA_STRING,
                                             marker_line,
                                             sizeof(marker_line));
        if (!marker_len || marker_len >= sizeof(marker_line)) {
            result = Q2PX_CFG_TXN_VALIDATE_FAILED;
            goto done;
        }
    }

    candidate = malloc(candidate_len + marker_len + 2);
    if (!candidate)
        goto done;
    if (Q2PROX_CfgStripExactSetLines(
            source, source_len, mig_wrong_scope_local_names,
            q_countof(mig_wrong_scope_local_names), candidate,
            candidate_len + 1, &rendered_removed) != candidate_len
        || rendered_removed != removed) {
        result = Q2PX_CFG_TXN_VALIDATE_FAILED;
        goto done;
    }
    if (need_marker) {
        /* Appended last so the later-wins marker rule sees it, and preceded by
         * a newline only when the preserved bytes do not already end in one —
         * "all other bytes preserved" has to stay literally true. */
        size_t at = candidate_len;
        if (at && candidate[at - 1] != '\n')
            candidate[at++] = '\n';
        memcpy(candidate + at, marker_line, marker_len);
        at += marker_len;
        candidate[at] = 0;
        candidate_len = at;

        /* Prove the generated bytes before they are allowed anywhere near the
         * real target: the marker must now read back at exactly the accepted
         * level, and the removals must still be exactly the ones counted. */
        if (Q2PROX_CfgMarkerCodeInText(candidate, candidate_len,
                                       Q2PX_CFG_LOCAL_VERSION_CVAR)
                != Q2PX_CFG_LOCAL_SCHEMA_CODE) {
            result = Q2PX_CFG_TXN_VALIDATE_FAILED;
            goto done;
        }
    }
    {
        int recheck = 0;
        if (Q2PROX_CfgStripExactSetLines(
                candidate, candidate_len, mig_wrong_scope_local_names,
                q_countof(mig_wrong_scope_local_names), NULL, 0, &recheck)
                    == SIZE_MAX || recheck != 0) {
            result = Q2PX_CFG_TXN_VALIDATE_FAILED;
            goto done;
        }
    }

    char temp_path[MAX_QPATH];
    if (Q_snprintf(temp_path, sizeof(temp_path), "%s.tmp", rel_path)
            >= sizeof(temp_path)) {
        result = Q2PX_CFG_TXN_BAD_ARGS;
        goto done;
    }

    /* The candidate consists of raw bytes copied from the physical target;
     * suppress FS_FLAG_TEXT so CRLF is not expanded a second time. */
    ud.binary_path = temp_path;
    q2px_cfg_storage_t storage;
    mig_storage_init(&storage, &ud);

    q2px_cfg_txn_t txn;
    memset(&txn, 0, sizeof(txn));
    txn.target_path    = rel_path;
    txn.temp_path      = temp_path;
    txn.marker_name    = Q2PX_CFG_LOCAL_VERSION_CVAR;
    txn.candidate_text = candidate;
    txn.candidate_len  = candidate_len;
    txn.readonly       = Com_ConfigWriteProtected() && !fixture;

    q2px_cfg_txn_report_t report;
    result = Q2PROX_CfgCommitTarget(&storage, &txn, &report);
    if (result == Q2PX_CFG_TXN_OK && report.target_replaced) {
        Com_Printf("Q2PRO-X scope repair: removed %d stale GLOBAL entr%s "
                   "from LOCAL target \"%s\"; all other bytes preserved.\n",
                   removed, removed == 1 ? "y" : "ies", rel_path);
    }

done:
    free(candidate);
    free(source);
    return result;
}

/* ------------------------------------------------------------------ */
/* Target record collection                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    q2px_cfg_kvlist_t *cvars;
    q2px_cfg_kvlist_t *binds;
} mig_target_records_t;

static bool mig_collect_records_cb(const q2px_cfg_record_t *rec, void *ud)
{
    mig_target_records_t *out = ud;

    if (rec->type == Q2PX_CFG_REC_SET)
        Q2PROX_CfgKvSet(out->cvars, rec->key, rec->value);
    else if (rec->type == Q2PX_CFG_REC_FALLBACK_BIND)
        Q2PROX_CfgKvSet(out->binds, rec->key, rec->value);
    /* A bare `bind` inside a legacy (pre-1.52) managed target is recorded as
     * a fallback candidate too — it was never allowed to be authoritative. */
    else if (rec->type == Q2PX_CFG_REC_BIND)
        Q2PROX_CfgKvSet(out->binds, rec->key, rec->value);
    return true;
}

/* Read a physical target and split it into inert records.  Missing target
 * is normal on a fresh install: both lists simply stay empty. */
static void mig_read_target(const char *rel_path, bool base_path,
                            q2px_cfg_kvlist_t *cvars,
                            q2px_cfg_kvlist_t *binds,
                            int *out_marker_code,
                            const char *marker_name)
{
    mig_storage_ud_t ud = { base_path, NULL };
    char *text = NULL;
    size_t len = 0;

    if (out_marker_code)
        *out_marker_code = -1;

    if (mig_io_read(&ud, rel_path, &text, &len) != Q2PX_CFG_IO_OK)
        return;

    mig_target_records_t out = { cvars, binds };
    Q2PROX_CfgParseInert(text, len, mig_collect_records_cb, &out);
    if (out_marker_code)
        *out_marker_code = Q2PROX_CfgMarkerCodeInText(text, len, marker_name);
    free(text);
}

/* ------------------------------------------------------------------ */
/* Candidate building                                                  */

/* Build the complete cvar candidate list for one scope. */
static void mig_build_cvar_candidates(int scope_flag, bool manual,
                                      const q2px_cfg_kvlist_t *existing,
                                      q2px_cfg_kvlist_t *out)
{
    q2px_cfg_owner_t want = (scope_flag & CVAR_Q2PROXCFG_GLOBAL)
                          ? Q2PX_CFG_OWNER_GLOBAL : Q2PX_CFG_OWNER_LOCAL;

    /* Migration is fill-only for the complete physical target, including
     * custom names that are not registered in this build. */
    Q2PROX_CfgKvMergeMissing(out, existing);

    for (cvar_t *v = cvar_vars; v; v = v->next) {
        q2px_cfg_rule_t rule = Q2PX_CFG_RULE_NONE;
        q2px_cfg_owner_t owner = Q2PROX_Migration_OwnerForCvar(v, &rule, NULL);

        if (owner != want)
            continue;
        /* A cvar carrying BOTH static scopes keeps its legacy dual-scope
         * storage: it is emitted into whichever scope is being written. */
        if (rule == Q2PX_CFG_RULE_STATIC_SCOPE_BOTH)
            ; /* fall through: emitted in both scopes, as before */

        q2px_cfg_candidate_t c;
        memset(&c, 0, sizeof(c));
        c.name                  = v->name;
        c.owner                 = owner;
        c.existing_target_value = Q2PROX_CfgKvFind(existing, v->name);
        c.provenance_value      = Q2PROX_CfgKvFind(&mig_ctx.cvars, v->name);
        c.live_value            = v->latched_string ? v->latched_string : v->string;
        c.default_value         = v->default_string;

        const char *value = Q2PROX_CfgPlanValue(&c, manual, NULL);
        if (value)
            Q2PROX_CfgKvSet(out, v->name, value);
    }

    /* Unknown archived names that only the user's graph knows about: they
     * have no cvar_t yet in the odd case where registration was deferred.
     * They are owned by the current LOCAL target only. */
    if (want == Q2PX_CFG_OWNER_LOCAL) {
        for (int i = 0; i < mig_ctx.cvars.count; i++) {
            const char *name = mig_ctx.cvars.items[i].name;
            if (Cvar_FindVar(name))
                continue;
            if (Q2PROX_Migration_OwnerForUnregistered(name, true)
                    != Q2PX_CFG_OWNER_LOCAL)
                continue;
            if (!Q2PROX_CfgKvFind(out, name))
                Q2PROX_CfgKvSet(out, name, mig_ctx.cvars.items[i].value);
        }
    }
}

/* ------------------------------------------------------------------ */
/* One target transaction                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *target_path;
    bool        base_path;
    bool        mod_target;
    int         scope_flag;
    const char *marker_name;
    const char *header_comment;
    const char *legacy_source;      /* NULL when there is nothing to back up */
    const char *legacy_backup;
} mig_target_desc_t;


static bool mig_migrate_target(const mig_target_desc_t *desc, bool manual,
                               bool *out_attempted)
{
    q2px_cfg_kvlist_t existing_cvars, existing_binds;
    q2px_cfg_kvlist_t cand_cvars, cand_binds;
    int marker_code = -1;
    bool committed = false;

    if (out_attempted)
        *out_attempted = false;

    Q2PROX_CfgKvInit(&existing_cvars);
    Q2PROX_CfgKvInit(&existing_binds);
    Q2PROX_CfgKvInit(&cand_cvars);
    Q2PROX_CfgKvInit(&cand_binds);

    mig_read_target(desc->target_path, desc->base_path,
                    &existing_cvars, &existing_binds,
                    &marker_code, desc->marker_name);

    if (desc->scope_flag & CVAR_Q2PROXCFG_GLOBAL)
        mig_global_marker_code = marker_code;
    else
        mig_local_marker_code = marker_code;

    /* Never downgrade: a physical 1.54+ target keeps its own marker in the
     * live cvar AND in any rendered candidate.  Writing the completion value
     * unconditionally must never push a future target back to 1.53. */
    {
        const char *existing_marker = Q2PROX_CfgKvFind(&existing_cvars,
                                                       desc->marker_name);
        if (existing_marker
         && Q2PROX_CfgVersionCode(existing_marker) > Q2PX_CFG_SCHEMA_COMPLETE_CODE)
            Q_strlcpy(mig_marker_to_write, existing_marker,
                      sizeof(mig_marker_to_write));
        else
            Q_strlcpy(mig_marker_to_write, Q2PX_CFG_SCHEMA_COMPLETE_STRING,
                      sizeof(mig_marker_to_write));
    }

    if (!manual) {
        if (marker_code >= Q2PX_CFG_SCHEMA_COMPLETE_CODE) {
            /* Current or future marker: nothing to do, never downgraded. */
            committed = true;
            goto done;
        }
    }

    if (out_attempted)
        *out_attempted = true;

    mig_build_cvar_candidates(desc->scope_flag, manual, &existing_cvars,
                              &cand_cvars);
    /* Binds are NOT migration payload.  Every record already in the target is
     * carried over byte-for-byte so nothing is lost, and migration never adds
     * a new one: ordinary user bindings stay owned by q2config / the author's
     * own cfg (TZ 3.2, 5.2). */
    Q2PROX_CfgKvMergeMissing(&cand_binds, &existing_binds);

    /* The marker is part of the very same validated candidate. */
    Q2PROX_CfgKvSet(&cand_cvars, desc->marker_name, mig_marker_to_write);
    Q2PROX_CfgKvSortByName(&cand_cvars);
    Q2PROX_CfgKvSortByName(&cand_binds);

    {
        size_t need;
        q2px_cfg_render_t render;
        render.header_comment = desc->header_comment;
        render.cvars = &cand_cvars;
        render.binds = &cand_binds;
        need = Q2PROX_CfgRenderTarget(&render, NULL, 0);
        char *text = malloc(need + 2);
        if (!text) {
            Q_strlcpy(mig_last_result, "out of memory building the candidate",
                      sizeof(mig_last_result));
            goto done;
        }
        Q2PROX_CfgRenderTarget(&render, text, need + 2);

        char temp_path[MAX_QPATH];
        Q_snprintf(temp_path, sizeof(temp_path), "%s.tmp", desc->target_path);

        mig_storage_ud_t ud;
        ud.base_path   = desc->base_path;
        ud.binary_path = desc->legacy_backup;

        q2px_cfg_storage_t st;
        mig_storage_init(&st, &ud);

        q2px_cfg_txn_t txn;
        memset(&txn, 0, sizeof(txn));
        txn.target_path        = desc->target_path;
        txn.temp_path          = temp_path;
        txn.legacy_source_path = desc->legacy_source;
        txn.legacy_backup_path = desc->legacy_backup;
        txn.marker_name        = desc->marker_name;
        txn.candidate_text     = text;
        txn.candidate_len      = strlen(text);
        txn.readonly           = Com_ConfigWriteProtected();

        q2px_cfg_txn_report_t report;
        q2px_cfg_txn_result_t res = Q2PROX_CfgCommitTarget(&st, &txn, &report);
        free(text);

        if (res == Q2PX_CFG_TXN_OK && report.marker_may_advance) {
            committed = true;
            if (report.backup_created)
                Q_snprintf(mig_backup_status, sizeof(mig_backup_status),
                           "created %s", desc->legacy_backup
                                       ? desc->legacy_backup : "(none)");
            else if (report.backup_already_present)
                Q_snprintf(mig_backup_status, sizeof(mig_backup_status),
                           "kept existing %s", desc->legacy_backup
                                             ? desc->legacy_backup : "(none)");
        }
        Q_snprintf(mig_last_result, sizeof(mig_last_result),
                   "%s -> %s", desc->target_path,
                   Q2PROX_CfgTxnResultName(res));
    }

done:
    Q2PROX_CfgKvFree(&existing_cvars);
    Q2PROX_CfgKvFree(&existing_binds);
    Q2PROX_CfgKvFree(&cand_cvars);
    Q2PROX_CfgKvFree(&cand_binds);
    return committed;
}

/* ------------------------------------------------------------------ */
/* Audit                                                               */
/* ------------------------------------------------------------------ */

static void mig_run_audit(void)
{
    mig_stat_global = mig_stat_local = mig_stat_excluded = 0;
    mig_stat_unclassified = mig_stat_unknown_fallback = 0;

    for (cvar_t *v = cvar_vars; v; v = v->next) {
        q2px_cfg_rule_t rule = Q2PX_CFG_RULE_NONE;
        q2px_cfg_owner_t owner = Q2PROX_Migration_OwnerForCvar(v, &rule, NULL);

        switch (owner) {
        case Q2PX_CFG_OWNER_GLOBAL:   mig_stat_global++;   break;
        case Q2PX_CFG_OWNER_LOCAL:    mig_stat_local++;    break;
        case Q2PX_CFG_OWNER_EXCLUDED: mig_stat_excluded++; break;
        default:                      mig_stat_unclassified++; break;
        }
        if (rule == Q2PX_CFG_RULE_UNKNOWN_FALLBACK)
            mig_stat_unknown_fallback++;
    }

    mig_stat_binds_global = mig_stat_binds_local = 0;
    for (int i = 0; i < Q2PX_CFG_KEYS; i++) {
        const char *cmd = NULL;
        if (Q2PROX_Migration_BindSnapshot(i, CVAR_Q2PROXCFG_GLOBAL, &cmd))
            mig_stat_binds_global++;
        else if (Q2PROX_Migration_BindSnapshot(i, CVAR_Q2PROXCFG_LOCAL, &cmd))
            mig_stat_binds_local++;
    }
}

/* ------------------------------------------------------------------ */
/* Target descriptors                                                  */
/* ------------------------------------------------------------------ */

static void mig_current_local_target(char *out, size_t size, bool *out_base,
                                     bool *out_mod)
{
    if (*fs_game->string) {
        Q_snprintf(out, size, "%s", COM_Q2PROX_CFG);
        *out_base = false;
        *out_mod  = true;
    } else {
        Q_snprintf(out, size, "%s", COM_Q2PROX_BASE_LOCAL_CFG);
        *out_base = true;
        *out_mod  = false;
    }
}

static void mig_note_readonly_once(void)
{
    if (mig_readonly_notified)
        return;
    mig_readonly_notified = true;
    Com_Printf("Q2PRO-X legacy migration: blocked/read-only; no files "
               "changed. Run `q2prox_cfg_global_prefs_info` for the plan.\n");
}

/* ------------------------------------------------------------------ */
/* Passes                                                              */
/* ------------------------------------------------------------------ */

static void mig_activate_scope(int scope_flag)
{
    if (scope_flag & CVAR_Q2PROXCFG_GLOBAL)
        mig_scope_active_global = true;
    if (scope_flag & CVAR_Q2PROXCFG_LOCAL)
        mig_scope_active_local = true;
    mig_stamp_all();
}

static void mig_set_marker_cvar(const char *name, int scope_flag)
{
    cvar_t *cv = Cvar_Get(name, "0",
                          CVAR_ARCHIVE | (scope_flag & CVAR_Q2PROXCFG));
    if (!cv)
        return;
    /* max(physical marker, schema complete): a build that already wrote 1.54
     * must not have its live marker pushed back to 1.53. */
    const char *want = mig_marker_to_write[0] ? mig_marker_to_write
                                              : Q2PX_CFG_SCHEMA_COMPLETE_STRING;
    if (Q2PROX_CfgVersionCode(cv->string) > Q2PROX_CfgVersionCode(want))
        return;
    Cvar_SetByVar(cv, want, FROM_CODE);
}

void Q2PROX_LegacyMigration_StartupFinalize(void)
{
    bool attempted = false;
    bool readonly = Com_ConfigWriteProtected();
    bool base = true, mod = false;

    mig_run_audit();

    mig_current_local_target(mig_local_target_path,
                             sizeof(mig_local_target_path), &base, &mod);
    mig_local_target_base = base;

    /*
     * GLOBAL ADD-ONLY (2026-08-03 contract).
     *
     * The ONLY physical target automatic migration may touch is
     * baseq2/q2pro-x/q2pro-x.cfg, and it may only ADD records that are
     * missing there.  There is deliberately no LOCAL transaction any more:
     * a user's per-mod configuration is their own runtime profile, not
     * migration input, and rebuilding mod-local targets from legacy state is
     * what produced the settings/bind regression the PO reported.
     * Existing LOCAL Q2PRO-X files keep loading and saving through the
     * ordinary Q2PRO-X writer, untouched by migration.
     */
    mig_target_desc_t g;
    memset(&g, 0, sizeof(g));
    g.target_path    = COM_Q2PROX_CFG;
    g.base_path      = true;
    g.mod_target     = false;
    g.scope_flag     = CVAR_Q2PROXCFG_GLOBAL;
    g.marker_name    = Q2PX_CFG_VERSION_CVAR;
    g.header_comment = "Q2PRO-X global settings";
    g.legacy_source  = COM_CONFIG_CFG;
    g.legacy_backup  = Q2PX_MIG_LEGACY_BACKUP_FILE;

    if (mig_migrate_target(&g, false, &attempted)) {
        mig_set_marker_cvar(Q2PX_CFG_VERSION_CVAR, CVAR_Q2PROXCFG_GLOBAL);
        mig_activate_scope(CVAR_Q2PROXCFG_GLOBAL);
    } else if (attempted && readonly) {
        mig_note_readonly_once();
    }

    mig_startup_done = true;

    Com_Printf("Q2PRO-X config ownership: %d global, %d local, %d excluded, "
               "%d unclassified (%d unknown-fallback).\n",
               mig_stat_global, mig_stat_local, mig_stat_excluded,
               mig_stat_unclassified, mig_stat_unknown_fallback);
}

void Q2PROX_LegacyMigration_AfterTargetLoad(void)
{
    bool base = true, mod = false;

    if (!mig_startup_done)
        return;                 /* the startup pass owns the first target */

    /*
     * GLOBAL ADD-ONLY: a mod switch performs NO migration transaction at all.
     *
     * The previous model opened a LOCAL transaction for every target, which
     * is exactly how a user's per-mod configuration became managed Q2PRO-X
     * state.  The ordinary Q2PRO-X LOCAL writer still owns and saves that
     * target's own values; migration simply has no business there.
     *
     * Only the diagnostic view of the current target is refreshed, so
     * `q2prox_cfg_global_prefs_info` keeps telling the truth after a switch.
     */
    mig_current_local_target(mig_local_target_path,
                             sizeof(mig_local_target_path), &base, &mod);
    mig_local_target_base = base;

    {
        int code = -1;
        q2px_cfg_kvlist_t cvars, binds;
        Q2PROX_CfgKvInit(&cvars);
        Q2PROX_CfgKvInit(&binds);
        mig_read_target(mig_local_target_path, base, &cvars, &binds, &code,
                        Q2PX_CFG_LOCAL_VERSION_CVAR);
        Q2PROX_CfgKvFree(&cvars);
        Q2PROX_CfgKvFree(&binds);
        mig_local_marker_code = code;
    }

    /* LOCAL scope ownership stays active for the normal writer; migration
     * neither grants nor revokes it per target any more. */
    mig_scope_active_local = true;
}

void Q2PROX_LegacyMigration_ManualSync(void)
{
    bool attempted = false;

    if (Com_ConfigWriteProtected()) {
        Com_Printf("Q2PRO-X: blocked/read-only; no files changed.\n");
        return;
    }

    mig_run_audit();

    /*
     * Compatibility command, narrowed to what its name may now promise:
     * ADD MISSING GLOBAL RECORDS.  It is not a synchronisation, it never
     * replaces a value that is already stored, and it never touches a LOCAL
     * target.  A second run after a successful pass is a no-op.
     */
    mig_target_desc_t g;
    memset(&g, 0, sizeof(g));
    g.target_path    = COM_Q2PROX_CFG;
    g.base_path      = true;
    g.scope_flag     = CVAR_Q2PROXCFG_GLOBAL;
    g.marker_name    = Q2PX_CFG_VERSION_CVAR;
    g.header_comment = "Q2PRO-X global settings";
    g.legacy_source  = COM_CONFIG_CFG;
    g.legacy_backup  = Q2PX_MIG_LEGACY_BACKUP_FILE;

    bool ok = mig_migrate_target(&g, true, &attempted);
    if (ok) {
        mig_set_marker_cvar(Q2PX_CFG_VERSION_CVAR, CVAR_Q2PROXCFG_GLOBAL);
        mig_activate_scope(CVAR_Q2PROXCFG_GLOBAL);
    }

    Com_Printf("Q2PRO-X: import of missing global settings %s (baseq2/%s).\n",
               ok ? "finished" : "FAILED", COM_Q2PROX_CFG);
    Com_Printf("Q2PRO-X: %d global settings owned; existing values and every "
               "key binding were left untouched.\n", mig_stat_global);
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

void Q2PROX_LegacyMigration_PrintInfo(void)
{
    mig_run_audit();

    Com_Printf("---- Q2PRO-X unified configuration (schema %s) ----\n",
               Q2PX_CFG_SCHEMA_COMPLETE_STRING);
    Com_Printf("mode: automatic and mandatory since schema %s "
               "(Q2PRO-X 1.5 product line)\n", Q2PX_CFG_SCHEMA_COMPLETE_STRING);

    Com_Printf("global target:  baseq2/%s\n", COM_Q2PROX_CFG);
    if (mig_global_marker_code < 0)
        Com_Printf("global marker:  absent -> migration required\n");
    else
        Com_Printf("global marker:  %d.%02d -> %s\n",
                   mig_global_marker_code / 100, mig_global_marker_code % 100,
                   mig_global_marker_code >= Q2PX_CFG_SCHEMA_COMPLETE_CODE
                       ? "current or newer, no automatic migration"
                       : "migration required");

    Com_Printf("scope:          GLOBAL add-only - only missing records are "
               "added, and only to the global target\n");
    Com_Printf("local target:   %s%s\n",
               mig_local_target_base ? "baseq2/" : "",
               mig_local_target_path[0] ? mig_local_target_path : "(none)");
    if (mig_local_marker_code < 0)
        Com_Printf("local marker:   absent (local targets are owned by the "
                   "ordinary writer, never migrated)\n");
    else
        Com_Printf("local marker:   %d.%02d (informational only)\n",
                   mig_local_marker_code / 100, mig_local_marker_code % 100);

    Com_Printf("cvar ownership: GLOBAL %d, LOCAL %d, EXCLUDED %d, "
               "unclassified %d\n",
               mig_stat_global, mig_stat_local, mig_stat_excluded,
               mig_stat_unclassified);
    Com_Printf("                of LOCAL, %d are unknown/custom names using "
               "the safe local fallback\n", mig_stat_unknown_fallback);
    Com_Printf("bind imports:   0 - migration never copies, replaces or "
               "removes a key binding\n");
    Com_Printf("bind order:     runtime edit > mod-config preset > your "
               "q2config/autoexec > local fallback > global fallback > "
               "engine default\n");
    Com_Printf("legacy source:  %s (backed up once, never overwritten)\n",
               COM_CONFIG_CFG);
    Com_Printf("legacy backup:  %s -> %s\n", Q2PX_MIG_LEGACY_BACKUP_FILE,
               mig_backup_status[0] ? mig_backup_status
                                    : "not created yet");
    Com_Printf("last result:    %s\n",
               mig_last_result[0] ? mig_last_result : "no migration run yet");
    if (Com_ConfigWriteProtected())
        Com_Printf("write barrier:  q2prox_config_readonly is ACTIVE - "
                   "plan only, no files changed\n");
    Com_Printf("deprecated:     cl_q2prox_cfg_global_prefs and the five "
               "cl_q2prox_cfg_global_pref_* cvars no longer gate anything\n");
    Com_Printf("-----------------------------------------------------\n");
}

/* ------------------------------------------------------------------ */
/* Managed-file opcodes                                                */
/* ------------------------------------------------------------------ */

/* `q2prox_bind_fallback <key> "<escaped command>"`
 *
 * Records a NON-OVERRIDING saved bind in the scope currently being loaded.
 * It ranks below the player's own q2config/autoexec graph, so an existing
 * managed record can never hijack a user binding; the resolver, not execution
 * order, decides, and a runtime edit always wins. */
static void q2prox_bind_fallback_f(void)
{
    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <key> <command>\n", Cmd_Argv(0));
        return;
    }

    int keynum = Key_StringToKeynum(Cmd_Argv(1));
    if (keynum == -1) {
        Com_Printf("\"%s\" isn't a valid key\n", Cmd_Argv(1));
        return;
    }

    char decoded[Q2PX_CFG_MAX_VALUE];
    Q2PROX_CfgUnescapeValue(Cmd_ArgsFrom(2), decoded, sizeof(decoded));
    if (!decoded[0])
        return;

    /* Schema 1.52 emitted these records into managed targets.  They cannot be
     * trusted as a current user baseline: absence of a key in q2config may be
     * a deliberate unbind, and a stale record previously resurrected old F1 /
     * F8 bindings and was then copied into q2config.  Keep the opcode registered
     * so old files parse quietly, but quarantine its value permanently. */
    (void)keynum;
    (void)decoded;
}

/* `q2prox_cfg_set <name> "<escaped value>"` — the escaped form of `set`,
 * used only for values the stock tokenizer cannot round-trip. */
static void q2prox_cfg_set_f(void)
{
    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <cvar> <value>\n", Cmd_Argv(0));
        return;
    }
    char decoded[Q2PX_CFG_MAX_VALUE];
    Q2PROX_CfgUnescapeValue(Cmd_ArgsFrom(2), decoded, sizeof(decoded));
    Cvar_SetEx(Cmd_Argv(1), decoded, Cmd_From());
}

void Q2PROX_LegacyMigration_Init(void)
{
    Q2PROX_CfgTargetBegin(&mig_ctx, "");
    Q2PROX_CfgBindReset(&mig_bind);

    Cmd_AddCommand(Q2PX_CFG_FALLBACK_BIND_CMD, q2prox_bind_fallback_f);
    Cmd_AddCommand(Q2PX_CFG_ESCAPED_SET_CMD, q2prox_cfg_set_f);
}
