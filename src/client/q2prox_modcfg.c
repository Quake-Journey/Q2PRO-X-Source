/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mod-config presets, ENGINE SEAM.
 *
 * Contract: TO-DO/active/tz_2026-08-03_q2prox_1_5_safe_legacy_migration_and_mod_config_presets.md
 *
 * This file owns NO policy.  Validation, the file format, ownership,
 * generations and the deny/defer tables all live in the two pure cores, which
 * the standalone harnesses link directly.  What lives here is the part that
 * genuinely needs the engine:
 *
 *   - a dedicated `q2prox_modcfg` transaction buffer, so MOD_PRESET
 *     provenance is a command-buffer LINEAGE, never a process-wide bool, and
 *     `wait` suspends only the preset;
 *   - the parked causal tail, so `game opentdm; connect ...` keeps its order
 *     while unrelated console/UI/stufftext commands keep running;
 *   - the provenance hooks the cvar/bind/alias writers call;
 *   - the activation seam and the typed API the menu uses.
 */

#include "client.h"
#include "client/q2prox_modcfg.h"
#include "client/q2prox_legacy_migration.h"
#include "common/files.h"

#include <stdlib.h>

/* The catalog path is a compile-time constant so the runtime inventory can
 * hash it whether or not the file exists yet. */
#define MODCFG_CATALOG_PATH  COM_Q2PROX_DIR "/mod_config_presets.cfg"
#define MODCFG_CATALOG_TEMP  COM_Q2PROX_DIR "/mod_config_presets.tmp"

/* MAX_QPATH is the engine's own limit; the pure core mirrors it and must not
 * be allowed to drift away from it silently. */
_Static_assert(Q2PX_MODCFG_MAX_PATH == MAX_QPATH,
               "the presets path limit must equal MAX_QPATH");

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool                     modcfg_initialized;
static q2px_modcfg_catalog_t    modcfg_catalog;
static q2px_modcfg_rt_t         modcfg_rt;

/* The tagged transaction buffer.  Its identity IS the preset lineage. */
/* One capacity authority for every cfg/exec path.  A private mod-profile
 * ceiling used to be able to drift away from Cmd_ExecuteFileInto and from
 * the main command buffer; using CMD_BUFFER_SIZE makes a cfg accepted by the
 * profile resolver executable by construction. */
static char                     modcfg_text[CMD_BUFFER_SIZE];
static cmdbuf_t                 modcfg_buffer;

/* The causal tail: commands that already stood after the activation point.
 * They are released, in their original order, only once the preset finished. */
static char                    *modcfg_parked;
static size_t                   modcfg_parked_len;

/* Which mod we last activated for, so a map change inside the same mod does
 * not re-apply the profile.  Empty means "no target activated yet". */
static char                     modcfg_active_gamedir[MAX_QPATH];
static bool                     modcfg_have_active_gamedir;
static int                      modcfg_active_slot;

/* Why the current asynchronous activation was started.  Keep this at the
 * engine seam rather than in the pure runtime core: it is player-facing
 * provenance used only for a truthful console message after commit. */
typedef enum {
    MODCFG_ACTIVATION_MANUAL,
    MODCFG_ACTIVATION_DEFAULT
} modcfg_activation_t;

static modcfg_activation_t      modcfg_active_origin;
static bool                     modcfg_active_from_home;
static char                     modcfg_active_name[Q2PX_MODCFG_NAME_SIZE];
/* Rollback uses ordinary engine setters.  Their provenance hooks must not
 * release ownership while we are still iterating the restore plan, and the
 * resulting transient changes must not arm managed-config autosave. */
static bool                     modcfg_restoring;

/* One error per activation generation, never one per frame. */
static bool                     modcfg_error_reported;
static const char              *modcfg_last_result = "idle";

/* ------------------------------------------------------------------ */
/* Storage over the engine filesystem                                  */
/* ------------------------------------------------------------------ */

static q2px_cfg_io_t modcfg_io_read(void *ud, const char *path,
                                    char **out, size_t *out_len)
{
    qhandle_t f = 0;
    int64_t size;

    (void)ud;
    *out = NULL;
    *out_len = 0;

    size = FS_OpenFile(path, &f, FS_MODE_READ | FS_TYPE_REAL | FS_PATH_BASE);
    if (!f)
        return Q2PX_CFG_IO_MISSING;
    if (size < 0 || size > Q2PX_MODCFG_FILE_MAX * 8) {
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

static q2px_cfg_io_t modcfg_io_write(void *ud, const char *path,
                                     const char *data, size_t len)
{
    qhandle_t f = 0;

    (void)ud;
    /* BINARY on purpose.  The commit reads the temp file back and requires it
     * to be byte-identical to what was rendered, which is how a short write is
     * caught.  Text mode would expand every LF to CRLF, so the bytes on disk
     * could never match and every single save would be refused with "the
     * temporary file did not survive the write".  The catalog is a generated
     * inert file; LF line endings are exactly what the parser reads back. */
    FS_OpenFile(path, &f, FS_MODE_WRITE | FS_PATH_BASE);
    if (!f)
        return Q2PX_CFG_IO_FAIL;
    if (len && FS_Write(data, len, f) != (int)len) {
        FS_CloseFile(f);
        return Q2PX_CFG_IO_FAIL;
    }
    /* The close is where a full disk finally reports itself; a commit that
     * ignored it would replace a good file with a truncated one. */
    if (FS_CloseFile(f))
        return Q2PX_CFG_IO_FAIL;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t modcfg_io_replace(void *ud, const char *from, const char *to)
{
    (void)ud;
    return FS_ReplaceFileEx(from, to, FS_PATH_BASE) == Q_ERR_SUCCESS
         ? Q2PX_CFG_IO_OK : Q2PX_CFG_IO_FAIL;
}

static q2px_cfg_io_t modcfg_io_remove(void *ud, const char *path)
{
    (void)ud;
    FS_RemoveFileEx(path, FS_PATH_BASE);
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t modcfg_io_rotate(void *ud, const char *path)
{
    (void)ud;
    /* The accepted multi-generation ladder of the safe-save pipeline; the
     * presets file never invents a second backup scheme. */
    Q2PROX_CfgRotateBackups(path, true);
    return Q2PX_CFG_IO_OK;
}

static void modcfg_io_log(void *ud, int severity, const char *message)
{
    (void)ud;
    if (severity >= 2)
        Com_EPrintf("%s\n", message);
    else if (severity == 1)
        Com_WPrintf("%s\n", message);
    else
        Com_Printf("%s\n", message);
}

static void modcfg_storage(q2px_cfg_storage_t *st)
{
    memset(st, 0, sizeof(*st));
    st->read_file      = modcfg_io_read;
    st->write_file     = modcfg_io_write;
    st->replace_file   = modcfg_io_replace;
    st->remove_file    = modcfg_io_remove;
    st->rotate_backups = modcfg_io_rotate;
    st->log            = modcfg_io_log;
}

/* Publish the in-memory catalog.  The caller keeps its own copy so a refused
 * commit leaves both the file AND the UI authority unchanged. */
static q2px_modcfg_result_t modcfg_publish(const q2px_modcfg_catalog_t *cat,
                                           const char **out_reason)
{
    q2px_cfg_storage_t st;
    q2px_modcfg_commit_report_t rep;

    modcfg_storage(&st);
    return Q2PROX_ModCfgCommit(&st, MODCFG_CATALOG_PATH, MODCFG_CATALOG_TEMP,
                               cat, Com_ConfigWriteProtected(), &rep,
                               out_reason);
}

/* ------------------------------------------------------------------ */
/* Lineage                                                             */
/* ------------------------------------------------------------------ */

bool Q2PROX_ModCfg_BufferIsOverlay(const cmdbuf_t *buf)
{
    return buf == &modcfg_buffer;
}

bool Q2PROX_ModCfg_InOverlayContext(void)
{
    /* Identity of the executing buffer AND a live generation.  A command that
     * merely runs while a generation exists (console, menu, stufftext,
     * cl_cmdbuf) is a different lineage and owns nothing. */
    return cmd_current == &modcfg_buffer
        && Q2PROX_ModCfgRtIsLive(&modcfg_rt, modcfg_rt.generation);
}

bool Q2PROX_ModCfg_PersistenceSuppressed(void)
{
    return modcfg_restoring || Q2PROX_ModCfg_InOverlayContext();
}

cmdbuf_t *Q2PROX_ModCfg_ExecTargetBuffer(void)
{
    /* A nested `exec` from inside the preset must land in the SAME tagged
     * segment, or its commands would lose provenance and outrun `wait`. */
    if (Q2PROX_ModCfg_InOverlayContext())
        return &modcfg_buffer;
    return &cmd_buffer;
}

/* ------------------------------------------------------------------ */
/* Parked causal tail                                                  */
/* ------------------------------------------------------------------ */

static void modcfg_park_tail(void)
{
    Z_Free(modcfg_parked);
    modcfg_parked = NULL;
    modcfg_parked_len = 0;

    if (!cmd_buffer.cursize)
        return;

    modcfg_parked_len = cmd_buffer.cursize;
    modcfg_parked = Z_Malloc(modcfg_parked_len + 1);
    memcpy(modcfg_parked, cmd_buffer.text, modcfg_parked_len);
    modcfg_parked[modcfg_parked_len] = 0;
    cmd_buffer.cursize = 0;
}

static void modcfg_release_tail(void)
{
    if (!modcfg_parked) {
        modcfg_parked_len = 0;
        return;
    }
    /* Insert at the FRONT: these commands stood before anything the player
     * typed while the preset was running, and their own order is preserved. */
    Cbuf_InsertText(&cmd_buffer, modcfg_parked);
    Z_Free(modcfg_parked);
    modcfg_parked = NULL;
    modcfg_parked_len = 0;
}

static void modcfg_drop_tail(void)
{
    Z_Free(modcfg_parked);
    modcfg_parked = NULL;
    modcfg_parked_len = 0;
}

/* ------------------------------------------------------------------ */
/* Rollback                                                            */
/* ------------------------------------------------------------------ */

/* Apply the core's plan through the ordinary engine setters, then drop the
 * overlay.  Only keys the player has NOT since edited are in the plan. */
static void modcfg_rollback(void)
{
    if (!Q2PROX_ModCfgRtHasOverlay(&modcfg_rt))
        return;

    modcfg_restoring = true;

    for (int i = 0; i < Q2PROX_ModCfgRtRestoreCvarCount(&modcfg_rt); i++) {
        q2px_modcfg_rt_cvar_restore_t r;
        if (!Q2PROX_ModCfgRtRestoreCvar(&modcfg_rt, i, &r))
            break;
        if (r.baseline)
            Cvar_Set(r.name, r.baseline);
        /* A cvar the preset invented has no baseline to restore: leaving it
         * defined but unowned is honest, and deleting a cvar at runtime is
         * not something the engine supports safely. */
    }
    for (int i = 0; i < Q2PROX_ModCfgRtRestoreBindCount(&modcfg_rt); i++) {
        q2px_modcfg_rt_bind_restore_t r;
        if (!Q2PROX_ModCfgRtRestoreBind(&modcfg_rt, i, &r))
            break;
        Key_SetBinding(r.key, r.baseline);
    }
    for (int i = 0; i < Q2PROX_ModCfgRtRestoreAliasCount(&modcfg_rt); i++) {
        q2px_modcfg_rt_alias_restore_t r;
        if (!Q2PROX_ModCfgRtRestoreAlias(&modcfg_rt, i, &r))
            break;
        if (r.baseline)
            Cmd_AliasSet(r.name, r.baseline);
        else
            Cmd_AliasRemove(r.name);
    }

    Q2PROX_Migration_ClearPresetBinds();
    Q2PROX_ModCfgRtDeactivate(&modcfg_rt);
    modcfg_active_slot = 0;
    modcfg_restoring = false;
}

/* ------------------------------------------------------------------ */
/* Provenance hooks                                                    */
/* ------------------------------------------------------------------ */

void Q2PROX_ModCfg_NoteCvarWrite(const char *name, const char *old_value,
                                 const char *new_value)
{
    if (!modcfg_initialized || !name)
        return;
    if (modcfg_restoring)
        return;

    if (Q2PROX_ModCfg_InOverlayContext()) {
        Q2PROX_ModCfgRtNoteCvar(&modcfg_rt, modcfg_rt.generation, name,
                                old_value, new_value);
        return;
    }
    /* Any other lineage — menu, console, stufftext, a later alias the player
     * ran themselves — is an explicit runtime edit and takes the key out of
     * overlay ownership for good. */
    Q2PROX_ModCfgRtReleaseCvar(&modcfg_rt, name);
}

void Q2PROX_ModCfg_NoteBindWrite(int keynum, const char *old_binding,
                                 const char *new_binding)
{
    if (!modcfg_initialized)
        return;
    if (modcfg_restoring)
        return;

    if (Q2PROX_ModCfg_InOverlayContext()) {
        if (Q2PROX_ModCfgRtNoteBind(&modcfg_rt, modcfg_rt.generation, keynum,
                                    old_binding, new_binding)) {
            /* The resolver's MOD_PRESET layer, so the generated maintenance
             * writer keeps serialising the user's own bind. */
            Q2PROX_Migration_SetPresetBind(keynum, new_binding);
        }
        return;
    }
    Q2PROX_ModCfgRtReleaseBind(&modcfg_rt, keynum);
}

void Q2PROX_ModCfg_NoteAliasWrite(const char *name, const char *old_body)
{
    if (!modcfg_initialized || !name)
        return;
    if (modcfg_restoring)
        return;

    if (Q2PROX_ModCfg_InOverlayContext()) {
        Q2PROX_ModCfgRtNoteAlias(&modcfg_rt, modcfg_rt.generation, name,
                                 old_body);
        return;
    }
    Q2PROX_ModCfgRtReleaseAlias(&modcfg_rt, name);
}

bool Q2PROX_ModCfg_CvarWriteValue(const char *name, const char **out_value)
{
    return Q2PROX_ModCfgRtCvarBaseline(&modcfg_rt, name, out_value);
}

bool Q2PROX_ModCfg_BindWriteValue(int keynum, const char **out_binding)
{
    return Q2PROX_ModCfgRtBindBaseline(&modcfg_rt, keynum, out_binding);
}

/* ------------------------------------------------------------------ */
/* Command policy enforcement                                          */
/* ------------------------------------------------------------------ */

/*
 * The canonical identity of the command about to run.  A registered command
 * answers with its own spelling; an ALIAS deliberately answers NULL so it
 * expands and every line of the expansion is judged on its own; a cvar
 * answers with the cvar's registered name.
 */
static const char *modcfg_canonical_name(void)
{
    const char *argv0 = Cmd_Argv(0);
    cvar_t *v;

    if (!argv0 || !argv0[0])
        return NULL;

    /* Resolution order mirrors Cmd_ExecuteCommand exactly: command, then
     * alias, then cvar.  The tables compare case-insensitively, so the
     * spelling the player used is a faithful identity for a command. */
    if (Cmd_Exists(argv0))
        return argv0;
    if (Cmd_AliasCommand(argv0))
        return NULL;
    v = Cvar_FindVar(argv0);
    if (v)
        return v->name;
    /* Not resolvable here (an unregistered name, or a server command): judge
     * it by the text the player actually wrote, so a future handler cannot
     * slip in unjudged. */
    return argv0;
}

bool Q2PROX_ModCfg_FilterCommand(cmdbuf_t *buf)
{
    if (!modcfg_initialized)
        return false;
    /* LINEAGE, not "a generation exists": commands from the console, the
     * menu, cl_cmdbuf or stufftext run untouched while the preset waits. */
    if (buf != &modcfg_buffer)
        return false;
    if (!Q2PROX_ModCfgRtIsLive(&modcfg_rt, modcfg_rt.generation)) {
        /* The generation died under this segment (a target switch).  Its tail
         * has no right to act on the new target. */
        return true;
    }

    const char *canonical = modcfg_canonical_name();
    if (!canonical)
        return false;                       /* an alias: judge its expansion */

    int argc = Cmd_Argc();
    const char *argv[4];
    for (int i = 0; i < 4; i++)
        argv[i] = i < argc ? Cmd_Argv(i) : "";

    /* The target cvar is judged by final cvar identity, in every assignment
     * form, so `set fs_game x` and a bare `game x` reach the same verdict. */
    if (Q2PROX_ModCfgTouchesTargetCvar(canonical, argc < 4 ? argc : 4, argv)) {
        Com_WPrintf("Q2PRO-X: preset \"%s\" tried to change the mod with "
                    "\"%s\"; skipped.\n", modcfg_rt.source, argv[0]);
        Q2PROX_ModCfgRtNoteBlocked(&modcfg_rt, canonical);
        return true;
    }

    switch (Q2PROX_ModCfgCommandPolicy(canonical)) {
    case Q2PX_MODCFG_CMD_BLOCK:
        Com_WPrintf("Q2PRO-X: preset \"%s\" is not allowed to run \"%s\"; "
                    "skipped.\n", modcfg_rt.source, canonical);
        Q2PROX_ModCfgRtNoteBlocked(&modcfg_rt, canonical);
        return true;

    case Q2PX_MODCFG_CMD_DEFER:
        if (!Q2PROX_ModCfgRtDefer(&modcfg_rt, modcfg_rt.generation,
                                  Cmd_RawString())) {
            Com_WPrintf("Q2PRO-X: preset \"%s\" queued too many commands; "
                        "\"%s\" was dropped.\n", modcfg_rt.source, canonical);
        }
        return true;

    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Activation                                                          */
/* ------------------------------------------------------------------ */

static void modcfg_report_once(const char *fmt, ...) q_printf(1, 2);

static void modcfg_report_once(const char *fmt, ...)
{
    va_list ap;
    char text[MAX_STRING_CHARS];

    if (modcfg_error_reported)
        return;
    modcfg_error_reported = true;

    va_start(ap, fmt);
    Q_vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    Com_Printf("%s", text);
}

/* Resolve a slot's file inside its EXACT mod root, even when that mod is not
 * the active one, and report which root answered. */
static fs_modfile_t modcfg_resolve(q2px_modcfg_target_t target, int slot,
                                   char *out_os, size_t out_size,
                                   bool *from_home)
{
    const q2px_modcfg_slot_t *sl;

    if (target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT
     || slot < 1 || slot > Q2PX_MODCFG_SLOTS)
        return FS_MODFILE_INVALID;
    sl = &modcfg_catalog.targets[target].slots[slot - 1];
    if (!sl->configured)
        return FS_MODFILE_INVALID;

    return FS_ResolveModRelativeFileSized(Q2PROX_ModCfgTargetName(target),
                                          sl->path, CMD_BUFFER_SIZE,
                                          out_os, out_size, from_home);
}

bool Q2PROX_ModCfg_SlotFileExists(q2px_modcfg_target_t target, int slot,
                                  const char **out_reason)
{
    char os_path[MAX_OSPATH];
    fs_modfile_t r = modcfg_resolve(target, slot, os_path, sizeof(os_path), NULL);

    if (out_reason)
        *out_reason = FS_ModFileResultName(r);
    return r == FS_MODFILE_OK;
}

/*
 * Start one activation generation.  The preset text is inserted into the
 * TAGGED buffer; nothing of it ever touches the main buffer, so `wait`
 * suspends the preset alone.
 */
static q2px_modcfg_result_t modcfg_activate(q2px_modcfg_target_t target,
                                            int slot, bool park_tail,
                                            modcfg_activation_t origin,
                                            const char **out_reason)
{
    char os_path[MAX_OSPATH];
    bool from_home = false;
    const q2px_modcfg_slot_t *sl;
    char *text = NULL;
    int len;

    if (out_reason)
        *out_reason = "ok";
    if (target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT)
        return Q2PX_MODCFG_ERR_TARGET;
    if (slot < 1 || slot > Q2PX_MODCFG_SLOTS)
        return Q2PX_MODCFG_ERR_SLOT;

    sl = &modcfg_catalog.targets[target].slots[slot - 1];
    if (!sl->configured)
        return Q2PX_MODCFG_ERR_NOT_CONFIGURED;

    fs_modfile_t fr = modcfg_resolve(target, slot, os_path, sizeof(os_path),
                                     &from_home);
    if (fr != FS_MODFILE_OK) {
        /* A missing file NEVER clears the assignment: the player keeps their
         * metadata and gets one clear error. */
        if (out_reason)
            *out_reason = FS_ModFileResultName(fr);
        return Q2PX_MODCFG_ERR_STORAGE;
    }

    /* Read the exact OS path the resolver proved.  Going back through the
     * active search path here could silently execute a different same-named
     * file from a pak or another root. */
    {
        FILE *fp = fopen(os_path, "rb");
        size_t got;
        if (!fp) {
            if (out_reason)
                *out_reason = "the preset file could not be opened";
            return Q2PX_MODCFG_ERR_STORAGE;
        }
        text = FS_AllocTempMem(CMD_BUFFER_SIZE);
        got = fread(text, 1, CMD_BUFFER_SIZE - 1, fp);
        fclose(fp);
        text[got] = 0;
        if (memchr(text, 0, got)) {
            FS_FreeFile(text);
            if (out_reason)
                *out_reason = "the preset file is binary, not a config";
            return Q2PX_MODCFG_ERR_STORAGE;
        }
        len = COM_Compress(text);
        if (len >= CMD_BUFFER_SIZE - 64) {
            FS_FreeFile(text);
            if (out_reason)
                *out_reason = "the preset file is too large to execute";
            return Q2PX_MODCFG_ERR_STORAGE;
        }
    }

    /* Replacing a live overlay reveals its baseline first: a profile switch
     * must not stack two overlays on the same key. */
    modcfg_rollback();

    Cbuf_Clear(&modcfg_buffer);
    if (park_tail)
        modcfg_park_tail();

    unsigned gen = Q2PROX_ModCfgRtBegin(&modcfg_rt, target, slot, sl->path);
    modcfg_error_reported = false;
    modcfg_active_slot = slot;
    modcfg_active_origin = origin;
    modcfg_active_from_home = from_home;
    Q_strlcpy(modcfg_active_name, sl->name, sizeof(modcfg_active_name));

    Cbuf_AddText(&modcfg_buffer, text);
    Cbuf_AddText(&modcfg_buffer, "\n");
    FS_FreeFile(text);

    modcfg_last_result = "running";
    (void)gen;
    return Q2PX_MODCFG_OK;
}

/* Report completion, not merely successful queueing.  A profile may contain
 * nested exec/wait commands, so saying "loaded" before its generation commits
 * would be observably false when execution is cancelled part-way through. */
static void modcfg_report_loaded(void)
{
    if (modcfg_rt.target < 0 || modcfg_rt.target >= Q2PX_MODCFG_TARGET_COUNT
     || modcfg_rt.slot < 1 || modcfg_rt.slot > Q2PX_MODCFG_SLOTS)
        return;

    if (modcfg_active_origin == MODCFG_ACTIVATION_DEFAULT) {
        Com_Printf("Q2PRO-X: default mod profile \"%s\" for %s (%s/%s) "
                   "loaded automatically from the %s directory.\n",
                   modcfg_active_name,
                   Q2PROX_ModCfgTargetName(modcfg_rt.target),
                   Q2PROX_ModCfgTargetName(modcfg_rt.target), modcfg_rt.source,
                   modcfg_active_from_home ? "home" : "installation");
    } else {
        Com_Printf("Q2PRO-X: mod profile \"%s\" (%s/%s) loaded manually "
                   "from the %s directory.\n",
                   modcfg_active_name,
                   Q2PROX_ModCfgTargetName(modcfg_rt.target),
                   modcfg_rt.source,
                   modcfg_active_from_home ? "home" : "installation");
    }
}

void Q2PROX_ModCfg_Frame(void)
{
    if (!modcfg_initialized)
        return;

    /* The tagged segment owns its OWN wait counter, so a preset's `wait`
     * suspends the preset and nothing else. */
    Cbuf_Frame(&modcfg_buffer);

    if (modcfg_buffer.cursize && !modcfg_buffer.waitCount)
        Cbuf_Execute(&modcfg_buffer);

    if (modcfg_buffer.cursize || modcfg_buffer.waitCount)
        return;                             /* still draining, or waiting */

    if (modcfg_rt.state == Q2PX_MODCFG_GEN_RUNNING) {
        /* The whole cfg and every nested exec are exhausted: only now does
         * the generation commit and release what it held back. */
        Q2PROX_ModCfgRtCommit(&modcfg_rt, modcfg_rt.generation);
        modcfg_last_result = "applied";
        modcfg_report_loaded();

        for (int i = Q2PROX_ModCfgRtDeferredCount(&modcfg_rt) - 1; i >= 0; i--)
            Cbuf_InsertText(&cmd_buffer, Q2PROX_ModCfgRtDeferredLine(&modcfg_rt, i));
        Q2PROX_ModCfgRtClearDeferred(&modcfg_rt);

        modcfg_release_tail();
    }
}

/* ------------------------------------------------------------------ */
/* Activation seam                                                     */
/* ------------------------------------------------------------------ */

static int modcfg_default_slot(q2px_modcfg_target_t target)
{
    if (target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT)
        return 0;
    return modcfg_catalog.targets[target].default_slot;
}

bool Q2PROX_ModCfg_CurrentTarget(q2px_modcfg_target_t *out)
{
    return Q2PROX_ModCfgTargetFromGameDir(fs_game ? fs_game->string : "", out);
}

static int modcfg_default_slot_for_dir(const char *gamedir)
{
    q2px_modcfg_target_t target;

    if (!Q2PROX_ModCfgTargetFromGameDir(gamedir, &target))
        return 0;
    return modcfg_default_slot(target);
}

static void modcfg_apply_default_for(const char *gamedir, bool park_tail)
{
    q2px_modcfg_target_t target;
    const char *reason = NULL;

    if (!Q2PROX_ModCfgTargetFromGameDir(gamedir, &target))
        return;                             /* a mod 1.5 does not manage */

    int slot = modcfg_default_slot(target);
    if (!slot)
        return;                             /* no default: nothing to do */

    q2px_modcfg_result_t r = modcfg_activate(target, slot, park_tail,
                                             MODCFG_ACTIVATION_DEFAULT,
                                             &reason);
    if (r != Q2PX_MODCFG_OK) {
        modcfg_last_result = Q2PROX_ModCfgResultName(r);
        modcfg_report_once("Q2PRO-X: the default config for %s could not be "
                           "loaded: %s\n", Q2PROX_ModCfgTargetName(target),
                           reason ? reason : Q2PROX_ModCfgResultName(r));
    }
}

/*
 * The startup activation DESCRIPTOR.
 *
 * The late `+map` / `+connect` / `client_start` are appended to the main
 * buffer after startup activation is requested, so parking at request time
 * would find nothing.  Instead a descriptor line is queued ahead of them; by
 * the time it executes the late commands are behind it in the same buffer and
 * become the parked causal tail.
 *
 * The arming flag is consumed EXACTLY once, so a preset (or anyone else) that
 * runs this line later gets a no-op instead of a second activation.
 */
static bool modcfg_startup_armed;

static void Q2PROX_ModCfgActivateStartup_f(void)
{
    if (!modcfg_startup_armed)
        return;
    modcfg_startup_armed = false;
    modcfg_apply_default_for(modcfg_active_gamedir, true);
}

void Q2PROX_ModCfg_StartupActivate(void)
{
    const char *dir;

    if (!modcfg_initialized)
        return;

    dir = fs_game ? fs_game->string : "";
    Q_strlcpy(modcfg_active_gamedir, dir, sizeof(modcfg_active_gamedir));
    modcfg_have_active_gamedir = true;

    if (!modcfg_default_slot_for_dir(dir))
        return;                             /* nothing to activate */

    modcfg_startup_armed = true;
    Cbuf_AddText(&cmd_buffer, "q2prox_modcfg_activate_startup\n");
}

void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir)
{
    if (!modcfg_initialized)
        return;
    if (!gamedir)
        gamedir = "";

    if (modcfg_have_active_gamedir
     && !Q_stricmp(modcfg_active_gamedir, gamedir)) {
        return;
    }

    /* This must run before CL_RestartFilesystem/FS_AddConfigFiles.  Once the
     * next target's cfgs execute, ordinary writes may release old ownership,
     * making the original baseline impossible to recover. */
    if (Q2PROX_ModCfgRtIsLive(&modcfg_rt, modcfg_rt.generation)) {
        Q2PROX_ModCfgRtCancel(&modcfg_rt, modcfg_rt.generation);
        Cbuf_Clear(&modcfg_buffer);
        modcfg_drop_tail();
        modcfg_last_result = "cancelled by a mod switch";
        Com_Printf("Q2PRO-X: the mod config was cancelled by the switch to "
                   "\"%s\".\n", gamedir[0] ? gamedir : "baseq2");
    }
    modcfg_rollback();
}

void Q2PROX_ModCfg_TargetChanged(const char *gamedir, bool demo_driven)
{
    if (!modcfg_initialized)
        return;
    if (!gamedir)
        gamedir = "";

    /* EXACTLY once per target generation: a map change, a reconnect or a
     * second `game opentdm` inside the same mod is not a new target. */
    if (modcfg_have_active_gamedir
     && !Q_stricmp(modcfg_active_gamedir, gamedir)) {
        return;
    }

    /* Normal filesystem transitions already called this before touching any
     * managed cfg.  Keep the call here as an idempotent safety net for any
     * future target-change caller that does not go through fs_game_changed. */
    Q2PROX_ModCfg_BeforeTargetChange(gamedir);

    Q_strlcpy(modcfg_active_gamedir, gamedir, sizeof(modcfg_active_gamedir));
    modcfg_have_active_gamedir = true;
    modcfg_error_reported = false;

    /* A demo that technically switches gamedir is not the player choosing a
     * mod: it must not run their profile or disturb the demo-visual layer. */
    if (demo_driven) {
        modcfg_last_result = "skipped for a demo-driven mod switch";
        return;
    }

    modcfg_apply_default_for(gamedir, true);
}

/* ------------------------------------------------------------------ */
/* Typed API for the menu                                              */
/* ------------------------------------------------------------------ */

const q2px_modcfg_catalog_t *Q2PROX_ModCfg_Catalog(void)
{
    return &modcfg_catalog;
}

/* Every mutation follows the same shape: mutate a COPY, publish it, and only
 * adopt it when the atomic commit really succeeded. */
static q2px_modcfg_result_t modcfg_commit_copy(q2px_modcfg_catalog_t *copy,
                                               const char **out_reason)
{
    q2px_modcfg_result_t r = modcfg_publish(copy, out_reason);
    if (r != Q2PX_MODCFG_OK)
        return r;
    modcfg_catalog = *copy;
    modcfg_catalog.revision++;
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfg_SaveSlot(q2px_modcfg_target_t target,
                                            int slot, const char *name,
                                            const char *path,
                                            const char **out_reason)
{
    q2px_modcfg_catalog_t copy = modcfg_catalog;
    if (Q2PROX_ModCfgIsSnapshotSlot(slot)) {
        if (out_reason)
            *out_reason = "saved-settings slots choose their file automatically";
        return Q2PX_MODCFG_ERR_SLOT;
    }
    q2px_modcfg_result_t r = Q2PROX_ModCfgSetSlot(&copy, target, slot, name, path);

    if (out_reason)
        *out_reason = Q2PROX_ModCfgResultName(r);
    if (r != Q2PX_MODCFG_OK)
        return r;
    return modcfg_commit_copy(&copy, out_reason);
}

q2px_modcfg_result_t Q2PROX_ModCfg_SaveSnapshot(q2px_modcfg_target_t target,
                                                int slot, const char *name,
                                                const char **out_reason)
{
    q2px_modcfg_target_t current;
    q2px_modcfg_catalog_t copy = modcfg_catalog;
    const char *path = Q2PROX_ModCfgSnapshotPath(slot);
    q2px_modcfg_result_t r;

    if (out_reason)
        *out_reason = "ok";
    if (!path) {
        if (out_reason)
            *out_reason = "that is not a saved-settings slot";
        return Q2PX_MODCFG_ERR_SLOT;
    }
    if (!Q2PROX_ModCfg_CurrentTarget(&current) || current != target) {
        if (out_reason)
            *out_reason = "enter that mod before saving its current settings";
        return Q2PX_MODCFG_ERR_TARGET;
    }

    /* Validate the complete catalog mutation before touching the snapshot
     * file (duplicate names included). */
    r = Q2PROX_ModCfgSetSlot(&copy, target, slot, name, path);
    if (r != Q2PX_MODCFG_OK) {
        if (out_reason)
            *out_reason = Q2PROX_ModCfgResultName(r);
        return r;
    }
    if (!Q2PROX_WriteModCfgSnapshot(path)) {
        if (out_reason)
            *out_reason = Com_ConfigWriteProtected()
                ? "configuration writes are currently disabled"
                : "the settings snapshot could not be written safely";
        return Q2PX_MODCFG_ERR_STORAGE;
    }
    return modcfg_commit_copy(&copy, out_reason);
}

q2px_modcfg_result_t Q2PROX_ModCfg_RenameSlot(q2px_modcfg_target_t target,
                                              int slot, const char *name,
                                              const char **out_reason)
{
    q2px_modcfg_catalog_t copy = modcfg_catalog;
    q2px_modcfg_result_t r = Q2PROX_ModCfgRenameSlot(&copy, target, slot, name);

    if (out_reason)
        *out_reason = Q2PROX_ModCfgResultName(r);
    if (r != Q2PX_MODCFG_OK)
        return r;
    return modcfg_commit_copy(&copy, out_reason);
}

q2px_modcfg_result_t Q2PROX_ModCfg_ClearSlot(q2px_modcfg_target_t target,
                                             int slot, const char **out_reason)
{
    q2px_modcfg_catalog_t copy = modcfg_catalog;
    char snapshot_os[MAX_OSPATH] = { 0 };
    const bool snapshot = Q2PROX_ModCfgIsSnapshotSlot(slot);
    if (snapshot)
        (void)modcfg_resolve(target, slot, snapshot_os, sizeof(snapshot_os), NULL);
    q2px_modcfg_result_t r = Q2PROX_ModCfgClearSlot(&copy, target, slot);

    if (out_reason)
        *out_reason = Q2PROX_ModCfgResultName(r);
    if (r != Q2PX_MODCFG_OK)
        return r;
    r = modcfg_commit_copy(&copy, out_reason);
    if (r == Q2PX_MODCFG_OK && snapshot_os[0])
        (void)remove(snapshot_os); /* exact resolved file; metadata is gone */
    return r;
}

q2px_modcfg_result_t Q2PROX_ModCfg_SetDefault(q2px_modcfg_target_t target,
                                              int slot, const char **out_reason)
{
    q2px_modcfg_catalog_t copy = modcfg_catalog;
    q2px_modcfg_result_t r = Q2PROX_ModCfgSetDefault(&copy, target, slot);

    if (out_reason)
        *out_reason = Q2PROX_ModCfgResultName(r);
    if (r != Q2PX_MODCFG_OK)
        return r;
    /* Assigning a default deliberately does NOT execute anything: the player
     * uses "load now" for that, and the next activation picks it up. */
    return modcfg_commit_copy(&copy, out_reason);
}

q2px_modcfg_result_t Q2PROX_ModCfg_LoadSlot(q2px_modcfg_target_t target,
                                            int slot, const char **out_reason)
{
    q2px_modcfg_target_t current;

    if (out_reason)
        *out_reason = "ok";
    if (!Q2PROX_ModCfg_CurrentTarget(&current) || current != target) {
        if (out_reason)
            *out_reason = "that config belongs to a different mod";
        return Q2PX_MODCFG_ERR_TARGET;
    }
    /* A manual load is its own activation: it parks nothing, because nothing
     * in the buffer is causally after it. */
    return modcfg_activate(target, slot, false, MODCFG_ACTIVATION_MANUAL,
                           out_reason);
}

/* ------------------------------------------------------------------ */
/* Console commands                                                    */
/* ------------------------------------------------------------------ */

static void Q2PROX_ModCfgInfo_f(void)
{
    q2px_modcfg_target_t cur;
    bool managed = Q2PROX_ModCfg_CurrentTarget(&cur);

    Com_Printf("Q2PRO-X mod config presets\n");
    Com_Printf("  catalog:       %s (revision %u)\n", MODCFG_CATALOG_PATH,
               modcfg_catalog.revision);
    Com_Printf("  current mod:   %s%s\n",
               fs_game && fs_game->string[0] ? fs_game->string : "baseq2",
               managed ? "" : " (not managed by presets)");

    for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++) {
        const q2px_modcfg_target_state_t *ts = &modcfg_catalog.targets[t];
        Com_Printf("  %-8s default: %s\n", Q2PROX_ModCfgTargetName(t),
                   ts->default_slot ? ts->slots[ts->default_slot - 1].name
                                    : "(none)");
        for (int s = 1; s <= Q2PX_MODCFG_SLOTS; s++) {
            const q2px_modcfg_slot_t *sl = &ts->slots[s - 1];
            if (!sl->configured)
                continue;
            const char *why = NULL;
            bool ok = Q2PROX_ModCfg_SlotFileExists(t, s, &why);
            Com_Printf("    %d. %-24s %-28s %s\n", s, sl->name, sl->path,
                       ok ? "ok" : why);
        }
    }

    Com_Printf("  overlay:       %s\n",
               Q2PROX_ModCfgRtHasOverlay(&modcfg_rt) ? "active" : "none");
    if (Q2PROX_ModCfgRtHasOverlay(&modcfg_rt)) {
        Com_Printf("    generation:  %u (%s), slot %d, source %s\n",
                   modcfg_rt.generation,
                   modcfg_rt.state == Q2PX_MODCFG_GEN_RUNNING ? "running"
                                                              : "committed",
                   modcfg_rt.slot, modcfg_rt.source);
        Com_Printf("    owns:        %d cvar, %d bind, %d alias\n",
                   Q2PROX_ModCfgRtRestoreCvarCount(&modcfg_rt),
                   Q2PROX_ModCfgRtRestoreBindCount(&modcfg_rt),
                   Q2PROX_ModCfgRtRestoreAliasCount(&modcfg_rt));
        Com_Printf("    blocked:     %d%s%s\n", modcfg_rt.blocked_count,
                   modcfg_rt.last_blocked[0] ? ", last: " : "",
                   modcfg_rt.last_blocked);
        Com_Printf("    pending:     %zu bytes queued, wait %d, %d deferred\n",
                   modcfg_buffer.cursize, modcfg_buffer.waitCount,
                   Q2PROX_ModCfgRtDeferredCount(&modcfg_rt));
        Com_Printf("    parked tail: %zu bytes\n", modcfg_parked_len);
        /* The whole point of the overlay: automatic writers keep serialising
         * the persistent baseline, never the preset's values. */
        Com_Printf("    persistence: baseline (preset values are never "
                   "written to a managed config)\n");
    }
    Com_Printf("  last result:   %s\n", modcfg_last_result);
    if (Com_ConfigWriteProtected())
        Com_Printf("  write barrier: q2prox_config_readonly is ACTIVE - the "
                   "catalog cannot be modified in this process\n");
}

static void Q2PROX_ModCfgLoad_f(void)
{
    q2px_modcfg_target_t target;
    const char *reason = NULL;

    if (Cmd_Argc() != 3) {
        Com_Printf("Usage: %s <baseq2|opentdm|openffa|opentdm-x> <1..%d>\n",
                   Cmd_Argv(0), Q2PX_MODCFG_SLOTS);
        return;
    }
    if (!Q2PROX_ModCfgTargetFromName(Cmd_Argv(1), &target)) {
        Com_Printf("Unknown mod \"%s\".\n", Cmd_Argv(1));
        return;
    }
    int slot = Q_atoi(Cmd_Argv(2));
    q2px_modcfg_result_t r = Q2PROX_ModCfg_LoadSlot(target, slot, &reason);
    if (r != Q2PX_MODCFG_OK)
        Com_Printf("Could not load that config: %s\n",
                   reason ? reason : Q2PROX_ModCfgResultName(r));
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void Q2PROX_ModCfg_Init(void)
{
    q2px_cfg_storage_t st;
    const char *reason = NULL;

    if (modcfg_initialized)
        return;

    Q2PROX_ModCfgInit(&modcfg_catalog);
    Q2PROX_ModCfgRtInit(&modcfg_rt);

    memset(&modcfg_buffer, 0, sizeof(modcfg_buffer));
    modcfg_buffer.from    = FROM_CONSOLE;
    modcfg_buffer.text    = modcfg_text;
    modcfg_buffer.maxsize = sizeof(modcfg_text);
    modcfg_buffer.exec    = Cmd_ExecuteString;

    modcfg_storage(&st);
    q2px_modcfg_result_t r = Q2PROX_ModCfgLoad(&st, MODCFG_CATALOG_PATH,
                                               &modcfg_catalog, &reason);
    if (r != Q2PX_MODCFG_OK) {
        /* Fail closed: keep the empty catalog rather than a fragment, and say
         * so once so the player can repair the file. */
        Q2PROX_ModCfgInit(&modcfg_catalog);
        Com_WPrintf("Q2PRO-X: \"%s\" could not be read (%s); no mod configs "
                    "are available until it is fixed or removed.\n",
                    MODCFG_CATALOG_PATH,
                    reason ? reason : Q2PROX_ModCfgResultName(r));
    }

    Cmd_AddCommand("q2prox_modcfg_info", Q2PROX_ModCfgInfo_f);
    Cmd_AddCommand("q2prox_modcfg_load", Q2PROX_ModCfgLoad_f);
    Cmd_AddCommand("q2prox_modcfg_activate_startup",
                   Q2PROX_ModCfgActivateStartup_f);

    modcfg_initialized = true;
}

void Q2PROX_ModCfg_Shutdown(void)
{
    if (!modcfg_initialized)
        return;
    modcfg_drop_tail();
    Cbuf_Clear(&modcfg_buffer);
    modcfg_initialized = false;
}
