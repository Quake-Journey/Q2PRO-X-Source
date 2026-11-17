/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/
// cvar.c -- dynamic variable tracking

#include "shared/shared.h"
#include "common/cmd.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/q2prox_session_only.h"
#include "common/files.h"
#include "common/prompt.h"
#include "common/utils.h"
#include "common/zone.h"
#include "common/q2prox_config_ownership.h"
#include "client/client.h"

cvar_t  *cvar_vars;
static unsigned cvar_registry_generation;
unsigned Cvar_RegistryGeneration(void) { return cvar_registry_generation; }

int     cvar_modified;
int     q2prox_load_scope;
const char *q2prox_load_path;

void Cvar_SetQ2proxLoadScope(int scope, const char *path)
{
    q2prox_load_scope = scope;
    q2prox_load_path = path;
}

#define Cvar_Malloc(size)   Z_TagMalloc(size, TAG_CVAR)

#define CVARHASH_SIZE    256

static cvar_t *cvarHash[CVARHASH_SIZE];

/*
============
Cvar_CanonicalizeName

Q2PRO-X 2026-05-02 — case-only rename of an already-registered cvar
to its canonical spelling.  Caller must guarantee:
  * `strcmp(var->name, canonical) != 0` (rename is needed)
  * `Q_stricmp(var->name, canonical) == 0` (case-only difference)
  * `strlen(var->name) == strlen(canonical)` (in-place buffer fits)

Procedure:
  1. Unlink from the old `cvarHash[]` bucket (case-sensitive index).
  2. Unlink from the sorted `cvar_vars` list (case-sensitive sort).
  3. Rewrite the embedded `var->name` buffer in place.
  4. Reinsert into the sorted list under the new name.
  5. Reinsert into the new `cvarHash[]` bucket.

After this, exact-case `Cvar_FindVar(canonical)` hits the fast hash
path immediately — no more linear-fallback overhead.
============
*/
static void Cvar_CanonicalizeName(cvar_t *var, const char *canonical)
{
    cvar_t **p, *c;
    unsigned old_hash, new_hash;

    /* Unlink from the old hash bucket (indexed by current var->name). */
    old_hash = Com_HashString(var->name, CVARHASH_SIZE);
    for (p = &cvarHash[old_hash]; *p; p = &(*p)->hashNext) {
        if (*p == var) {
            *p = var->hashNext;
            break;
        }
    }
    var->hashNext = NULL;

    /* Unlink from the sorted cvar_vars list. */
    for (p = &cvar_vars; *p; p = &(*p)->next) {
        if (*p == var) {
            *p = var->next;
            break;
        }
    }
    var->next = NULL;

    /* Rewrite the embedded name buffer in place — caller guaranteed
     * lengths match so no realloc needed. */
    memcpy(var->name, canonical, strlen(canonical) + 1);

    /* Reinsert into the sorted list at the new alphabetic position. */
    for (c = cvar_vars, p = &cvar_vars; c; p = &c->next, c = c->next) {
        if (strcmp(var->name, c->name) < 0)
            break;
    }
    var->next = c;
    *p = var;

    /* Reinsert into the new hash bucket. */
    new_hash = Com_HashString(var->name, CVARHASH_SIZE);
    var->hashNext = cvarHash[new_hash];
    cvarHash[new_hash] = var;
    cvar_registry_generation++;
}

/*
============
Cvar_FindVar

Q2PRO-X 2026-05-02 — exact-first lookup with case-insensitive
fallback.  Canonical lower-case input hits the fast hash path with
zero cost; only mismatched-case queries pay the O(n) walk over
`cvar_vars`.  Returns the canonical cvar object so callers see
`var->name` in canonical spelling; no fuzzy / typo matching.
============
*/
cvar_t *Cvar_FindVar(const char *var_name)
{
    cvar_t *var;
    unsigned hash;

    hash = Com_HashString(var_name, CVARHASH_SIZE);

    for (var = cvarHash[hash]; var; var = var->hashNext) {
        if (!strcmp(var_name, var->name)) {
            return var;
        }
    }

    /* Case-insensitive fallback — walk the linear list once.
     * Keeps the fast path zero-overhead for canonical input. */
    for (var = cvar_vars; var; var = var->next) {
        if (!Q_stricmp(var_name, var->name)) {
            return var;
        }
    }

    return NULL;
}

xgenerator_t Cvar_FindGenerator(const char *var_name)
{
    cvar_t *var = Cvar_FindVar(var_name);

    return var ? var->generator : NULL;
}

/*
============
Cvar_Exists
============
*/
bool Cvar_Exists(const char *var_name, bool weak)
{
    cvar_t *var = Cvar_FindVar(var_name);

    if (!var)
        return false;
    if (!weak && (var->flags & (CVAR_CUSTOM | CVAR_WEAK)))
        return false;
    return true;
}

/*
============
Cvar_VariableValue
============
*/
float Cvar_VariableValue(const char *var_name)
{
    cvar_t    *var;

    var = Cvar_FindVar(var_name);
    if (!var)
        return 0;

    return var->value;
}

/*
============
Cvar_VariableInteger
============
*/
int Cvar_VariableInteger(const char *var_name)
{
    cvar_t *var;

    var = Cvar_FindVar(var_name);
    if (!var)
        return 0;

    return var->integer;
}


/*
============
Cvar_VariableString
============
*/
const char *Cvar_VariableString(const char *var_name)
{
    cvar_t *var;

    var = Cvar_FindVar(var_name);
    if (!var)
        return "";

    return var->string;
}

void Cvar_Variable_g(genctx_t *ctx)
{
    cvar_t *c;

    for (c = cvar_vars; c; c = c->next)
        Prompt_AddMatch(ctx, c->name);
}

void Cvar_Default_g(genctx_t *ctx)
{
    cvar_t *c = ctx->data;

    if (c) {
        if (strcmp(c->string, c->default_string)) {
            Prompt_AddMatch(ctx, c->string);
        }
        Prompt_AddMatch(ctx, c->default_string);
    }
}

// parse integer and float values
static void parse_string_value(cvar_t *var)
{
    char *s = var->string;

    if (s[0] == '0' && s[1] == 'x') {
        long v = strtol(s, NULL, 16);

        var->integer = Q_clipl_int32(v);
        var->value = (float)var->integer;
    } else {
        var->integer = Q_atoi(s);
        var->value = Q_atof(s);
        if (var->value != 0.0f && !isnormal(var->value))
            var->value = 0.0f;
    }
}

// string value has been changed, do some things
static void change_string_value(cvar_t *var, const char *value, from_t from)
{
    // free the old value string
    Z_Free(var->string);

    var->string = Z_CvarCopyString(value);
    parse_string_value(var);

    if (var->flags & CVAR_USERINFO) {
        CL_UpdateUserinfo(var, from);
    }

    var->modified = true;
    if (from != FROM_CODE) {
        cvar_modified |= var->flags & CVAR_MODIFYMASK;
        var->flags |= CVAR_MODIFIED;
        if (!(var->flags & CVAR_NOARCHIVEMASK)) {
            // Q2PRO-X scoped cvars mark the right scope dirty so the
            // autosave timer picks them up. This covers BOTH menu edits
            // (FROM_MENU) and direct console / alias edits (FROM_CONSOLE)
            // so `set vc_server "..."` in console is persisted without
            // waiting for game exit. Skip while a config file is being
            // loaded to avoid save-on-load loops.
            //
            // Q2PRO-X 1.52 — ownership is no longer an optional dynamic
            // allowlist evaluated here.  Q2PROX_Migration_StampScope has
            // already put the derived scope bits on every cvar owned by a
            // migrated scope, so the static-flag test below is the single
            // authority for "where does this edit belong".
            bool is_qx = (var->flags & (CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL)) != 0;

            if (is_qx && q2prox_load_scope == Q2PROX_LOAD_NONE) {
                Q2PROX_MarkDirtyScope(var->flags);
            } else if (from == FROM_MENU && !is_qx) {
                var->flags |= CVAR_ARCHIVE;
            }
        }
        if (var->changed) {
            var->changed(var);
        }
    }
}

static bool validate_info_cvar(const char *s)
{
    size_t len = Info_SubValidate(s);

    if (len == SIZE_MAX) {
        Com_Printf("Info cvars should not contain '\\', ';' or '\"' characters.\n");
        return false;
    }

    if (len >= MAX_QPATH) {
        Com_Printf("Info cvars should be less than 64 characters long.\n");
        return false;
    }

    return true;
}


// Cvar_Get has been called from subsystem initialization routine.
// check if the first instance of this cvar has been created by user,
// and if so, enforce any restrictions on the cvar value as defined by flags
static void get_engine_cvar(cvar_t *var, const char *var_value, int flags)
{
    if (var->flags & (CVAR_CUSTOM | CVAR_WEAK)) {
        // update default string if cvar was set from command line
        Z_Free(var->default_string);
        var->default_string = Z_CvarCopyString(var_value);

        // see if it was changed from it's default value
        if (strcmp(var_value, var->string)) {
            if ((flags & CVAR_ROM) ||
                ((flags & CVAR_NOSET) && com_initialized) ||
                ((flags & CVAR_CHEAT) && !CL_CheatsOK()) ||
                ((flags & CVAR_INFOMASK) && !validate_info_cvar(var->string)) ||
                (var->flags & CVAR_WEAK)) {
                // restricted cvars are reset back to default value
                change_string_value(var, var_value, FROM_CODE);
            } else {
                // normal cvars are just flagged as modified by user
                flags |= CVAR_MODIFIED;
            }
        }
    } else {
        flags &= ~CVAR_GAME;
    }

    // some flags are not saved
    var->flags &= ~(CVAR_GAME | CVAR_CUSTOM | CVAR_WEAK);
    var->flags |= flags;

    // clear archive flag if not compatible with other flags
    if (flags & CVAR_NOARCHIVEMASK)
        var->flags &= ~CVAR_ARCHIVE;
}

/*
============
Cvar_Get

If the non-volatile variable already exists, the value will not be set.
The flags will be or'ed in if the variable exists.
============
*/
cvar_t *Cvar_Get(const char *var_name, const char *var_value, int flags)
{
    cvar_t *var, *c, **p;
    unsigned hash;
    size_t length;

    Q_assert(var_name);

    if (!var_value) {
        return Cvar_FindVar(var_name);
    }

    if (flags & CVAR_INFOMASK) {
        if (!validate_info_cvar(var_name)) {
            return NULL;
        }
        if (!validate_info_cvar(var_value)) {
            return NULL;
        }
    }

    var = Cvar_FindVar(var_name);
    if (var) {
        /* Q2PRO-X 2026-05-02 — case-only canonicalisation on official
         * registration.  If `Cvar_FindVar` matched via the CI fallback,
         * the existing cvar's name has different case from the canonical
         * `var_name` we were called with (typical scenario: an early
         * cfg ran `set GL_texturemode GL_NEAREST` before the renderer
         * registered the canonical `gl_texturemode`).  Rewrite the
         * existing object's name AND relink it into the canonical
         * hash bucket + sorted list position.  `Com_HashString` is
         * case-SENSITIVE (`Com_HashStringLen` is the case-insensitive
         * variant), so the cvar's old `hashNext` bucket was indexed
         * by the original mixed-case name and would no longer be on
         * the fast hash path for the canonical lookup.  Sorted
         * `cvar_vars` order is also case-sensitive (`strcmp`), so a
         * naive in-place rename would leave the entry in the wrong
         * sort position.  Relink fixes both. */
        if (strcmp(var->name, var_name) != 0
         && Q_stricmp(var->name, var_name) == 0
         && strlen(var->name) == strlen(var_name)) {
            Cvar_CanonicalizeName(var, var_name);
        }
        if (!(flags & (CVAR_WEAK | CVAR_CUSTOM))) {
            get_engine_cvar(var, var_value, flags);
        }
        /* Q2PRO-X 1.52 — a late registration merges its real flags here, so
         * this is where derived ownership has to be (re-)applied.  No-op
         * until the matching scope has committed its 1.52 target. */
        Q2PROX_Migration_StampScope(var);
        /* Registration flags are not allowed to undo the project-wide
         * session-only classification.  This is especially important for an
         * early +set placeholder whose real registration carries a managed
         * GLOBAL/LOCAL flag. */
        Q2PROX_SessionOnly_Apply(var);
        return var;
    }


    // create new variable
    length = strlen(var_name) + 1;
    var = Cvar_Malloc(sizeof(*var) + length);
    var->name = (char *)(var + 1);
    memcpy(var->name, var_name, length);
    var->string = Z_CvarCopyString(var_value);
    var->latched_string = NULL;
    var->default_string = Z_CvarCopyString(var_value);
    parse_string_value(var);
    var->flags = flags;
    var->changed = NULL;
    var->generator = Cvar_Default_g;
    var->modified = true;

    // sort the variable in
    for (c = cvar_vars, p = &cvar_vars; c; p = &c->next, c = c->next) {
        if (strcmp(var->name, c->name) < 0) {
            break;
        }
    }
    var->next = c;
    *p = var;

    // link the variable in
    hash = Com_HashString(var_name, CVARHASH_SIZE);
    var->hashNext = cvarHash[hash];
    cvarHash[hash] = var;
    cvar_registry_generation++;

    Q2PROX_Migration_StampScope(var);

    /* Q2PRO-X: a classified diagnostic can never keep persistence bits,
     * no matter what flags the caller merged in just now. */
    Q2PROX_SessionOnly_Apply(var);

    return var;
}

/*
============
Cvar_WeakGet
============
*/
cvar_t *Cvar_WeakGet(const char *var_name)
{
    return Cvar_Get(var_name, "", CVAR_WEAK);
}

static void set_back_cvar(cvar_t *var)
{
    if (var->flags & CVAR_LATCH) {
        // set back to current value
        Z_Freep(&var->latched_string);
    }
}

/*
============
Cvar_SetByVar
============
*/
/* Q2PRO-X 2026-08-09 — session-only diagnostics.
 *
 * Origins that may change one: the process command line, a direct local
 * console or keybinding, the menu, and audited internal code.  Origins that
 * may NOT: any cfg-derived lineage (including a manual `exec`, a nested
 * `exec`, an alias expanded inside a file, and anything surviving a `wait`),
 * server stufftext, and RCON.  A rejected assignment leaves the current value
 * untouched and creates nothing. */
static bool q2px_session_only_rejects_(const char *name, from_t from)
{
    if (!Q2PROX_SessionOnly_IsName(name))
        return false;

    if (from == FROM_STUFFTEXT || from == FROM_RCON) {
        Q2PROX_SessionOnly_NoteRejected(
            from == FROM_RCON ? "rcon" : "server stufftext", name);
        return true;
    }
    /* Immutable cfg provenance must not downgrade an audited engine-owned
     * assignment made while a cfg command is still on the call stack. */
    if (from != FROM_CODE && Cmd_FromConfig()) {
        /* `q2prox_load_path` names the managed target when one is being
         * loaded; an arbitrary `exec` has no such scope, so fall back to a
         * generic label rather than pretending to know the file.  Text a
         * server stored and the client runs later is remote, not a file
         * (HF1). */
        Q2PROX_SessionOnly_NoteRejected(
            Cmd_CurrentOrigin() == CMD_ORIGIN_REMOTE ? "server text" :
            q2prox_load_path ? q2prox_load_path : "a config file", name);
        return true;
    }
    return false;
}

/* Q2PRO-X 1.6 Final HF1 — command text held in cvars.  The cvars below are
 * executed later as commands; who set them last decides the origin of that
 * text (Cmd_ExecCvarText), so a server cannot launder its text through them. */
static const char *const cvar_command_text_names_[] = {
    "cl_beginmapcmd", "cl_changemapcmd", "cl_disconnectcmd", "nextserver", "sv_changemapcmd",
};
static bool cvar_command_text_remote_[q_countof(cvar_command_text_names_)];
/* Round 4 (Codex review B2): the player's own value from before the first
 * remote write, so no writer ever exports a server's text as the player's
 * configuration.  `existed` = the cvar existed before that write; `flags` =
 * its flags then (archive decides whether it is written at all). */
static struct {
    char    *value;
    int     flags;
    bool    existed;
} cvar_command_text_baseline_[q_countof(cvar_command_text_names_)];

static int cvar_command_text_index_(const char *name)
{
    for (int i = 0; i < (int)q_countof(cvar_command_text_names_); i++)
        if (!Q_stricmp(name, cvar_command_text_names_[i]))
            return i;
    return -1;
}

bool Cvar_IsCommandTextName(const char *name)
{
    return name && cvar_command_text_index_(name) >= 0;
}

bool Cvar_TextFromRemote(const cvar_t *var)
{
    int i = var ? cvar_command_text_index_(var->name) : -1;
    return i >= 0 && cvar_command_text_remote_[i];
}

/* Called BEFORE the accepted value is stored (`var->string` is still the old
 * value), or with `var` NULL when the write creates the cvar. */
static void cvar_note_command_text_before_(const char *name, const cvar_t *var, from_t from)
{
    int i = cvar_command_text_index_(name);
    if (i < 0)
        return;
    if (Cmd_OriginIsRemote(from)) {
        if (!cvar_command_text_remote_[i]) {
            /* first remote write: remember what the player had */
            Z_Freep(&cvar_command_text_baseline_[i].value);
            cvar_command_text_baseline_[i].existed = var != NULL;
            cvar_command_text_baseline_[i].flags = var ? var->flags : 0;
            if (var)
                cvar_command_text_baseline_[i].value = Z_CvarCopyString(var->string);
        }
        cvar_command_text_remote_[i] = true;
    } else {
        /* the player's (or the engine's) own write owns the value again */
        cvar_command_text_remote_[i] = false;
        Z_Freep(&cvar_command_text_baseline_[i].value);
    }
}

/* Round 4: a server's command text does not outlive the connection.  Called by
 * the client on disconnect (after cl_disconnectcmd ran): every command-text
 * cvar a server set gets the player's own value back.  This also covers the
 * listen server's `nextserver` command, whose handler lives in a server file
 * frozen by the OpenTDM-X human-transport contract. */
/* The frozen demo player (src/client/demo.c finish_demo) reads nextserver's
 * string, calls CL_Disconnect - which lands here - and then queues that same
 * pointer on the main buffer with the player's authority.  So the server's
 * buffer is neither freed nor left readable: it is blanked in place and kept
 * until the next restore, and the cvar gets a fresh buffer.  Z_CvarCopyString
 * hands out read-only static storage only for "" and one digit; those are left
 * as they are (one digit runs at most an alias, and a server's alias keeps its
 * remote origin). */
static char *cvar_command_text_retired_[q_countof(cvar_command_text_names_)];

static void cvar_command_text_retire_(int i, cvar_t *var)
{
    char *old = var->string;
    if (!old || !old[0] || (!old[1] && Q_isdigit(old[0])))
        return;
    Z_Free(cvar_command_text_retired_[i]);
    memset(old, 0, strlen(old));
    cvar_command_text_retired_[i] = old;
    var->string = Z_CvarCopyString("");
}

void Cvar_RestoreRemoteCommandText(void)
{
    for (int i = 0; i < (int)q_countof(cvar_command_text_names_); i++) {
        if (!cvar_command_text_remote_[i])
            continue;
        cvar_t *var = Cvar_FindVar(cvar_command_text_names_[i]);
        const char *v = cvar_command_text_baseline_[i].existed && cvar_command_text_baseline_[i].value
                      ? cvar_command_text_baseline_[i].value : "";
        char *copy = Z_CvarCopyString(v);
        cvar_command_text_remote_[i] = false;
        if (var) {
            cvar_command_text_retire_(i, var);
            Cvar_SetByVar(var, copy, FROM_CODE);
        }
        Z_Free(copy);
        cvar_command_text_remote_[i] = false;
        Z_Freep(&cvar_command_text_baseline_[i].value);
    }
}

/* Writers: the value and flags to export for `var`; false = write nothing. */
static bool cvar_command_text_export_(const cvar_t *var, const char **s, int *flags)
{
    int i = cvar_command_text_index_(var->name);
    if (i < 0 || !cvar_command_text_remote_[i])
        return true;
    if (!cvar_command_text_baseline_[i].existed || !cvar_command_text_baseline_[i].value)
        return false;       // only the server ever had it
    *s = cvar_command_text_baseline_[i].value;
    *flags = cvar_command_text_baseline_[i].flags;
    return true;
}

/* "Servers cannot control sound" — the sound owner decides. */
static bool sound_lock_rejects_(const char *name, int flags, from_t from)
{
    return from != FROM_CODE && CL_SoundCvarRejects(name, flags, from);
}

/* HF1 round 5 (Fable round-4 review S1): settings only the player decides,
 * whatever "Servers cannot control sound" says.  A server's text - direct, or
 * stored in an alias, trigger, binding, command-text cvar or a cfg it made the
 * client run, and RCON into the player's listen server - is refused without a
 * notice.  The player's menu, console and config are not remote. */
static bool cvar_player_only_name_(const char *name)
{
    return name && !Q_stricmp(name, "cl_boosty_link");
}

bool Cvar_PlayerOnlyName(const char *name)
{
    return cvar_player_only_name_(name);
}

static bool player_only_rejects_(const char *name, from_t from)
{
    return cvar_player_only_name_(name) && Cmd_OriginIsRemote(from);
}

cvar_t *Cvar_GetCommandLineOnly(const char *var_name, const char *value, int flags)
{
    /* CVAR_ROM: a value differing from the default that an early +set left
     * behind is reset by Cvar_Get; the command-line value is then applied by
     * code, which ROM does not stop. */
    cvar_t *var = Cvar_Get(var_name, value, flags | CVAR_ROM);
    const char *cmdline = Com_CommandLineSetValue(var_name);
    Cvar_SetByVar(var, cmdline ? cmdline : value, FROM_CODE);
    return var;
}

static bool renderer_cvar_rejects(const char *name, const char *value, from_t from)
{
    if (from == FROM_CODE)
        return false;
    /* Use the exact engine parser, including hex and non-finite handling. */
    cvar_t proposed = {0};
    proposed.string = (char *)(value ? value : "");
    parse_string_value(&proposed);
    return !CL_RendererCvarAllowed(name, proposed.integer, proposed.value, from);
}

void Cvar_SetByVar(cvar_t *var, const char *value, from_t from)
{
    if (!value) {
        value = "";
    }

    if (q2px_session_only_rejects_(var->name, from))
        return;
    if (sound_lock_rejects_(var->name, var->flags, from))
        return;
    if (player_only_rejects_(var->name, from))
        return;
    /* Q2PRO-X 1.52 provenance is recorded only AFTER the engine is known to
     * have ACCEPTED the assignment.  Recording it here treated a rejected
     * info / ROM / CHEAT / NOSET / game-switch assignment as an "effective"
     * user value, which the migration planner could then write to disk even
     * though the engine never applied it.  The unchanged-value early-out
     * therefore moves below every rejection for user assignments; FROM_CODE
     * keeps its original fast path. */
    bool unchanged = !strcmp(value, var->string);

    if (unchanged && from == FROM_CODE) {
        set_back_cvar(var);
        return; // not changed
    }

    if (var->flags & CVAR_INFOMASK) {
        if (!validate_info_cvar(value)) {
            return;
        }
    }

    // some cvars may not be changed by user at all
    if (from != FROM_CODE) {
        // During a mod switch, ordinary mod configs must not reset the user's
        // renderer/video state.  Managed Q2PRO-X configs are different: their
        // explicit GLOBAL / LOCAL load scope is the ownership boundary, and
        // the per-target LOCAL file must be allowed to restore values such as
        // gl_coloredlightmaps.  Covers: gl_*, r_*, vid_*, intensity, gamma.
        if (FS_IsGameSwitching() &&
            q2prox_load_scope == Q2PROX_LOAD_NONE) {
            const char *n = var->name;
            if (!Q_strncasecmp(n, "gl_", 3) ||
                !Q_strncasecmp(n, "r_", 2) ||
                !Q_strncasecmp(n, "vid_", 4) ||
                !Q_strcasecmp(n, "intensity") ||
                !Q_strcasecmp(n, "gamma")) {
                return;
            }
        }

        // Q2PRO-X scope enforcement: mod-local, demo-visual, and
        // base-local load scopes are all local-only — reject
        // global-scoped cvars.  Legacy BASE load accepts everything
        // so old installs whose global cfg still carries migrated
        // LOCAL lines can still read them on first load.
        if (q2prox_load_scope == Q2PROX_LOAD_MOD ||
            q2prox_load_scope == Q2PROX_LOAD_DEMO_VISUAL ||
            q2prox_load_scope == Q2PROX_LOAD_BASE_LOCAL) {
            if ((var->flags & CVAR_Q2PROXCFG_GLOBAL) &&
                !(var->flags & CVAR_Q2PROXCFG_LOCAL)) {
                const char *scope_label;
                switch (q2prox_load_scope) {
                case Q2PROX_LOAD_DEMO_VISUAL: scope_label = "demo visual config"; break;
                case Q2PROX_LOAD_BASE_LOCAL:  scope_label = "base-local config";  break;
                default:                      scope_label = "mod-local config";   break;
                }
                Com_Printf("Q2PRO-X: ignored global setting \"%s\" from \"%s\"; "
                           "this setting is global and must be stored in \"baseq2/%s\"\n",
                           var->name,
                           q2prox_load_path ? q2prox_load_path : scope_label,
                           COM_Q2PROX_CFG);
                return;
            }
        }

        /* Q2PRO-X 1.52 — the optional dynamic global-preferences load gate
         * (master + five category toggles + a dormant store) is retired.
         * Ownership is mandatory and derived from one registry, so a value
         * loaded from a managed target simply belongs to that target.  Old
         * `cl_q2prox_cfg_global_pref*` lines still parse harmlessly; they
         * gate nothing. */

        if (var->flags & CVAR_ROM) {
            Com_Printf("%s is read-only.\n", var->name);
            return;
        }

        if (var->flags & CVAR_CHEAT) {
            if (!CL_CheatsOK()) {
                Com_Printf("%s is cheat protected.\n", var->name);
                return;
            }
        }

        if ((var->flags & CVAR_NOSET) && com_initialized) {
            // FROM_CMDLINE while com_initialized == true means the second call
            // to Com_AddEarlyCommands() is changing the value, ignore.
            if (from != FROM_CMDLINE)
                Com_Printf("%s may be set from command line only.\n", var->name);
            return;
        }

        if (from == FROM_MENU && var == fs_game) {
            Com_WPrintf("Changing %s from menu is not allowed.\n", var->name);
            return;
        }

        if ((var->flags & CVAR_LATCH) && sv_running->integer) {
            /* PO 2026-07-10 — apply `cheats` LIVE on a listen (local) server so
             * `cheats 1` and the cheat commands it gates (god / give / noclip /
             * notarget) take effect instantly without a map reload.  Only on a
             * non-dedicated local server (the host is the player, so there is no
             * fairness concern); a dedicated server still latches, as its admin
             * sets cheats before the game via +set. */
            bool cheats_live = !Q_stricmp(var->name, "cheats")
                            && !(dedicated && dedicated->integer);
            if (!cheats_live) {
                if (var->latched_string && !strcmp(var->latched_string, value)) {
                    return; // latched string not changed
                }
                Com_Printf("%s will be changed for next game.\n", var->name);
                Z_Free(var->latched_string);
                var->latched_string = Z_CvarCopyString(value);
                /* Accepted, just deferred: the latched string IS the
                 * effective persistent value, so it is provenance. */
                Q2PROX_Migration_NoteCvarSet(var->name, value);
                Q2PROX_ModCfg_NoteCvarWrite(var->name, var->string, value);
                return;
            }
            /* cheats_live: fall through and apply immediately. */
        }
    }

    if (renderer_cvar_rejects(var->name, value, from))
        return;

    /* Accepted.  An assignment whose value already equals the live value is
     * still the user's config asserting that value, so it counts as
     * provenance — but only now that every rejection has been passed. */
    if (from != FROM_CODE) {
        Q2PROX_Migration_NoteCvarSet(var->name, value);
        /* `var->string` is still the pre-write value here, which is exactly
         * the baseline an automatic writer must keep serialising while a mod
         * preset owns this cvar. */
        Q2PROX_ModCfg_NoteCvarWrite(var->name, var->string, value);
    }

    /* Accepted: the author of a command-text cvar is known now (HF1; the
     * player's value is kept as the export baseline, round 4). */
    cvar_note_command_text_before_(var->name, var, from);

    if (unchanged) {
        set_back_cvar(var);
        return; // not changed
    }

    // free latched string, if any
    Z_Freep(&var->latched_string);

    /* WglHdrTransition receives the old and accepted new value while both are
     * still available.  It filters exact names and is a no-op on dedicated or
     * non-Windows builds. */
    CL_WglHdrTransition_OnCvarChange(var->name, var->string, value, from);
    change_string_value(var, value, from);
    /* The hook runs only after the assignment is genuinely accepted and its
     * value changed.  Network God decides whether this LOCAL cvar is one of
     * the few inputs that invalidate the current measurement window. */
    CL_NetworkGod_OnLocalNetworkChange(var->name, from);
}

/*
============
Cvar_SetEx
============
*/
cvar_t *Cvar_SetEx(const char *var_name, const char *value, from_t from)
{
    cvar_t    *var;

    var = Cvar_FindVar(var_name);
    if (!var) {
        /* A classified diagnostic that has not been registered yet must not
         * even become a CVAR_CUSTOM placeholder from a file/remote origin;
         * otherwise the value would be waiting when the real registration
         * merges its flags. */
        if (q2px_session_only_rejects_(var_name, from))
            return NULL;
        if (sound_lock_rejects_(var_name, 0, from))
            return NULL;
        if (player_only_rejects_(var_name, from))
            return NULL;
        /* Q2PRO-X 1.52 registration/load-gate correction.
         *
         * Creating an unknown cvar here used to return BEFORE
         * Cvar_SetByVar, so the Q2PRO-X load-scope enforcement never saw
         * it.  A global-owned name sitting in a mod-local or demo-visual
         * file therefore applied simply because its real registration
         * happened later in startup.  Consult the ownership registry for
         * the not-yet-registered name and apply the same rejection. */
        if (from != FROM_CODE &&
            (q2prox_load_scope == Q2PROX_LOAD_MOD ||
             q2prox_load_scope == Q2PROX_LOAD_DEMO_VISUAL ||
             q2prox_load_scope == Q2PROX_LOAD_BASE_LOCAL)) {
            if (Q2PROX_Migration_ScopeFlagForName(var_name, true)
                    == CVAR_Q2PROXCFG_GLOBAL) {
                Com_Printf("Q2PRO-X: ignored global setting \"%s\" from \"%s\"; "
                           "this setting is global and must be stored in "
                           "\"baseq2/%s\"\n",
                           var_name,
                           q2prox_load_path ? q2prox_load_path : "local config",
                           COM_Q2PROX_CFG);
                return NULL;
            }
        }
        if (renderer_cvar_rejects(var_name, value, from))
            return NULL;
        if (from != FROM_CODE) {
            Q2PROX_Migration_NoteCvarSet(var_name, value);
            /* No cvar_t yet: there is no baseline to reveal later. */
            Q2PROX_ModCfg_NoteCvarWrite(var_name, NULL, value);
        }
        // create it
        cvar_note_command_text_before_(var_name, NULL, from);
        return Cvar_Get(var_name, value, CVAR_CUSTOM);
    }

    Cvar_SetByVar(var, value, from);

    return var;
}

/*
============
Cvar_FullSet
============
*/
cvar_t *Cvar_FullSet(const char *var_name, const char *value, int flags, from_t from)
{
    cvar_t *var;

    /* `setu` / `sets` arrive here instead of Cvar_SetEx.  Reject the complete
     * operation before an unregistered diagnostic can become a placeholder,
     * and before an existing diagnostic can acquire info/persistence flags. */
    if (q2px_session_only_rejects_(var_name, from))
        return NULL;

    var = Cvar_FindVar(var_name);
    if (sound_lock_rejects_(var_name, var ? var->flags : 0, from))
        return NULL;
    if (player_only_rejects_(var_name, from))
        return NULL;

    if (renderer_cvar_rejects(var_name, value, from))
        return NULL;

    if (!var) {
        // create it (HF1 round 4: a command-text cvar learns its author here too)
        cvar_note_command_text_before_(var_name, NULL, from);
        return Cvar_Get(var_name, value, flags | CVAR_CUSTOM);
    }

    Cvar_SetByVar(var, value, from);

    /* HF1 round 4 (Codex review B2): a server's `seta`/`setu`/`sets` of a
     * command-text cvar never changes its persistence flags; the player's
     * flags stay, so nothing makes the server's text an archived setting. */
    if (Cvar_TextFromRemote(var))
        return var;

    // force retransmit of userinfo variables
    // needed for compatibility with q2admin
    if ((var->flags | flags) & CVAR_USERINFO) {
        CL_UpdateUserinfo(var, from);
    }

    var->flags &= ~CVAR_INFOMASK;
    var->flags |= flags;

    if (flags & CVAR_NOARCHIVEMASK)
        var->flags &= ~CVAR_ARCHIVE;

    /* Re-apply AFTER the merge: `Cvar_FullSet` is one of the paths that could
     * otherwise hand a diagnostic its archive/scope bits back. */
    Q2PROX_SessionOnly_Apply(var);

    return var;
}

/*
============
Cvar_Set
============
*/
cvar_t *Cvar_Set(const char *var_name, const char *value)
{
    return Cvar_SetEx(var_name, value, FROM_CODE);
}

/*
============
Cvar_UserSet
============
*/
cvar_t *Cvar_UserSet(const char *var_name, const char *value)
{
    return Cvar_SetEx(var_name, value, FROM_CONSOLE);
}


/*
============
Cvar_SetValue
============
*/
void Cvar_SetValue(cvar_t *var, float value, from_t from)
{
    char    val[32];

    if (var->value == value) {
        set_back_cvar(var);
        return; // not changed
    }

    if (value - floorf(value) < 1e-6f)
        Q_snprintf(val, sizeof(val), "%.f", value);
    else
        Q_snprintf(val, sizeof(val), "%f", value);

    Cvar_SetByVar(var, val, from);
}

/*
============
Cvar_SetInteger
============
*/
void Cvar_SetInteger(cvar_t *var, int value, from_t from)
{
    char    val[32];

    if (var->integer == value) {
        set_back_cvar(var);
        return; // not changed
    }

    Q_snprintf(val, sizeof(val), "%i", value);

    Cvar_SetByVar(var, val, from);
}

#if 0
/*
============
Cvar_SetHex
============
*/
void Cvar_SetHex(cvar_t *var, int value, from_t from)
{
    char    val[32];

    if (var->integer == value) {
        set_back_cvar(var);
        return; // not changed
    }

    Q_snprintf(val, sizeof(val), "0x%X", value);

    Cvar_SetByVar(var, val, from);
}
#endif

/*
============
Cvar_ClampInteger
============
*/
int Cvar_ClampInteger(cvar_t *var, int min, int max)
{
    if (var->integer < min) {
        Cvar_SetInteger(var, min, FROM_CODE);
        return min;
    }
    if (var->integer > max) {
        Cvar_SetInteger(var, max, FROM_CODE);
        return max;
    }
    return var->integer;
}

/*
============
Cvar_ClampValue
============
*/
float Cvar_ClampValue(cvar_t *var, float min, float max)
{
    if (var->value < min) {
        Cvar_SetValue(var, min, FROM_CODE);
        return min;
    }
    if (var->value > max) {
        Cvar_SetValue(var, max, FROM_CODE);
        return max;
    }
    return var->value;
}

/*
==================
Cvar_FixCheats
==================
*/
void Cvar_FixCheats(void)
{
    cvar_t *var;

    if (CL_CheatsOK()) {
        return;
    }

    // fix any cheating cvars
    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_CHEAT) {
            Cvar_SetByVar(var, var->default_string, FROM_CODE);
            if (var->changed)
                var->changed(var);
        }
    }
}

/*
============
Cvar_GetLatchedVars

Any variables with latched values will now be updated
============
*/
void Cvar_GetLatchedVars(void)
{
    cvar_t    *var;

    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_GAME)
            var->flags &= ~CVAR_SERVERINFO;
        if (!(var->flags & CVAR_LATCH))
            continue;
        if (!var->latched_string)
            continue;
        Z_Free(var->string);
        var->string = var->latched_string;
        var->latched_string = NULL;
        parse_string_value(var);
        var->modified = true;
        cvar_modified |= var->flags & CVAR_MODIFYMASK;
        if (var->changed) {
            var->changed(var);
        }
    }
}

int Cvar_CountLatchedVars(void)
{
    cvar_t  *var;
    int     total = 0;

    for (var = cvar_vars; var; var = var->next) {
        if (!(var->flags & CVAR_LATCH))
            continue;
        if (!var->latched_string)
            continue;
        total++;
    }

    return total;
}

/*
============
Cvar_Command

Handles variable inspection and changing from the console
============
*/
#if USE_CLIENT
/* Q2PRO-X console inline cvar info — appends a colourised description
 * and allowed-values list for registered Q2PRO-X cvars. Defined in
 * src/client/q2prox_cvar_info.c; a no-op for names that are not in the
 * registry, so vanilla cvars are not affected. Client-only. */
extern void Q2PROX_CvarInfo_PrintSuffix(const char *name);
#endif

void Cvar_Command(cvar_t *v)
{
// perform a variable print or set
    if (Cmd_Argc() < 2) {
        Com_Printf("\"%s\" is \"%s\"", v->name, v->string);
        if (strcmp(v->string, v->default_string)) {
            Com_Printf("  default: \"%s\"", v->default_string);
        }
        if (v->latched_string && strcmp(v->latched_string, v->string)) {
            Com_Printf("  latched: \"%s\"", v->latched_string);
        }
#if USE_CLIENT
        Q2PROX_CvarInfo_PrintSuffix(v->name);
#endif
        Com_Printf("\n");
    } else {
        Cvar_SetByVar(v, Cmd_ArgsFrom(1), Cmd_From());
    }
}

static void Cvar_Set_c(genctx_t *ctx, int argnum)
{
    char *s;
    cvar_t *var;
    xgenerator_t g;

    if (argnum == 1) {
        Cvar_Variable_g(ctx);
    } else if (argnum == 2) {
        s = Cmd_Argv(ctx->argnum - 1);
        if ((var = Cvar_FindVar(s)) != NULL) {
            g = var->generator;
            if (g) {
                ctx->data = var;
                g(ctx);
            }
        }
    }
}


/*
============
Cvar_Set_f

Allows setting and defining of arbitrary cvars from console
============
*/
void Cvar_Set_f(void)
{
    int     c, flags;
    char    *f;

    c = Cmd_Argc();
    if (c < 3) {
        Com_Printf("Usage: set <variable> <value> [u / s]\n");
        return;
    }

    if (c == 3) {
        Cvar_SetEx(Cmd_Argv(1), Cmd_Argv(2), Cmd_From());
        return;
    }

    if (c == 4) {
        f = Cmd_Argv(3);
        if (!strcmp(f, "u")) {
            flags = CVAR_USERINFO;
        } else if (!strcmp(f, "s")) {
            flags = CVAR_SERVERINFO;
        } else {
            goto set;
        }
        Cvar_FullSet(Cmd_Argv(1), Cmd_Argv(2), flags, Cmd_From());
        return;
    }

set:
    Cvar_SetEx(Cmd_Argv(1), Cmd_ArgsFrom(2), Cmd_From());
}

/*
============
Cvar_SetFlag_f

Allows setting and defining of arbitrary cvars from console
============
*/
static void Cvar_SetFlag_f(void)
{
    char    *s = Cmd_Argv(0);
    int     flags;

    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <variable> <value>\n", s);
        return;
    }

    if (!strcmp(s, "seta")) {
        cvar_t *var = Cvar_SetEx(Cmd_Argv(1), Cmd_ArgsFrom(2), Cmd_From());
        if (var && !(var->flags & CVAR_NOARCHIVEMASK))
            var->flags |= CVAR_ARCHIVE;
        return;
    }

    if (!strcmp(s, "setu")) {
        flags = CVAR_USERINFO;
    } else if (!strcmp(s, "sets")) {
        flags = CVAR_SERVERINFO;
    } else {
        return;
    }

    Cvar_FullSet(Cmd_Argv(1), Cmd_ArgsFrom(2), flags, Cmd_From());
}

#if USE_CLIENT

/*
============
Cvar_WriteVariables

Appends lines containing "set variable value" for all variables
with the archive flag set to true.
============
*/
void Cvar_WriteVariables(qhandle_t f, int mask, bool modified,
                         cvar_write_intent_t intent)
{
    cvar_t  *var;
    const char  *s, *a;

    for (var = cvar_vars; var; var = var->next) {
        /* Generated legacy maintenance stops owning what a migrated
         * Q2PRO-X scope owns; an explicit user export keeps everything so
         * `writeconfig` remains a complete snapshot. */
        if (intent == CVAR_WRITE_GENERATED_LEGACY
         && (var->flags & CVAR_Q2PROXCFG))
            continue;
        s = var->latched_string ? var->latched_string : var->string;
        /* HF1 round 4: a command-text cvar a server set is written with the
         * player's own value and flags, or not at all. */
        int flags = var->flags;
        if (!cvar_command_text_export_(var, &s, &flags))
            continue;

        if (flags & CVAR_NOARCHIVEMASK)
            continue;
        if (!(flags & mask))
            continue;

        if (modified && !strcmp(s, var->default_string))
            continue;

        a = !modified && (flags & CVAR_ARCHIVE) ? "a" : "";
        FS_FPrintf(f, "set%s %s \"%s\"\n", a, var->name, s);
    }
}

/*
============
Cvar_WriteQ2proxVariables

Appends lines containing "set variable value" for all variables
matching the given Q2PROXCFG scope mask.
============
*/
void Cvar_WriteQ2proxVariables(qhandle_t f, int scope_mask)
{
    cvar_t  *var;
    const char  *s;

    /* Q2PRO-X: dynamic cvar prefix whose empty-string value means
     * "no override, use the automatic fallback". Writing empty
     * entries for these bloats the cfg with no-op set lines —
     * especially after demo-visual sessions where the Leave path
     * clears demo-created prefix cvars to "" on the way out. Skip
     * them at the writer so the mod-local / demo-visual cfg stays
     * compact. Current consumer: cl_vis_player_model_color_<model>
     * in src/client/vis_items.c. */
    static const char dynamic_empty_skip_prefix[] = "cl_vis_player_model_color_";
    static const size_t dynamic_empty_skip_plen =
        sizeof(dynamic_empty_skip_prefix) - 1;

    /* Q2PRO-X 1.52 — the master/category prelude and the dormant block are
     * gone with the optional dynamic system.  A cvar is written here iff it
     * carries the requested scope bit, and the LINE FORMAT comes from the
     * shared core so an ordinary save and a migration commit can never
     * diverge (values containing a double quote are emitted through the
     * escaped opcode the stock tokenizer can actually round-trip). */
    char line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];

    for (var = cvar_vars; var; var = var->next) {
        s = var->latched_string ? var->latched_string : var->string;
        /* HF1 round 4: as in Cvar_WriteVariables. */
        int flags = var->flags;
        if (!cvar_command_text_export_(var, &s, &flags))
            continue;

        if (!(flags & scope_mask))
            continue;
        if (!(flags & (CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL)))
            continue;
        if (flags & CVAR_NOARCHIVEMASK)
            continue;

        /* Q2PRO-X 1.5 mod-config presets: while a preset owns this cvar the
         * value the game shows is an OVERLAY.  What gets persisted is the
         * baseline from before the preset ran, so a profile can never leak
         * into a managed config.  A cvar the player has explicitly edited
         * since the preset is no longer owned and falls through to `s`. */
        {
            const char *baseline;
            if (Q2PROX_ModCfg_CvarWriteValue(var->name, &baseline))
                s = baseline;
        }

        /* Skip empty dynamic prefix cvars — see comment above. */
        if ((!s || !s[0]) &&
            !Q_strncasecmp(var->name, dynamic_empty_skip_prefix,
                           dynamic_empty_skip_plen))
            continue;

        Q2PROX_CfgFormatSetLine(var->name, s ? s : "", line, sizeof(line));
        FS_FPrintf(f, "%s", line);
    }
}

#endif

/*
============
Cvar_List_f

============
*/

static const cmd_option_t o_cvarlist[] = {
    { "a", "archive", "list archived cvars" },
    { "c", "cheat", "list cheat protected cvars" },
    { "h", "help", "display this help message" },
    { "l", "latched", "list latched cvars" },
    { "m", "modified", "list modified cvars" },
    { "n", "noset", "list command line cvars" },
    { "r", "rom", "list read-only cvars" },
    { "s", "serverinfo", "list serverinfo cvars" },
    { "t", "custom", "list user-created cvars" },
    { "u", "userinfo", "list userinfo cvars" },
    { "v", "verbose", "display flags of each cvar" },
    { NULL }
};

static void Cvar_List_c(genctx_t *ctx, int argnum)
{
    Cmd_Option_c(o_cvarlist, NULL, ctx, argnum);
}

static void Cvar_List_f(void)
{
    cvar_t  *var;
    int     i, total;
    bool    verbose = false, modified = false, latched = false;
    int     mask = 0;
    char    *wildcard = NULL;
    int     c;

    while ((c = Cmd_ParseOptions(o_cvarlist)) != -1) {
        switch (c) {
        case 'a':
            mask |= CVAR_ARCHIVE;
            break;
        case 'c':
            mask |= CVAR_CHEAT;
            break;
        case 'h':
            Cmd_PrintUsage(o_cvarlist, "[wildcard]");
            Com_Printf("List registered console variables.\n");
            Cmd_PrintHelp(o_cvarlist);
            Com_Printf(
                "Flags legend:\n"
                "C: cheat protected\n"
                "A: archived in config file\n"
                "U: included in userinfo\n"
                "S: included in serverinfo\n"
                "N: set from command line only\n"
                "R: read-only variable\n"
                "L: latched\n"
                "?: created by user\n");
            return;
        case 'l':
            latched = true;
            break;
        case 'm':
            modified = true;
            break;
        case 'n':
            mask |= CVAR_NOSET;
            break;
        case 'r':
            mask |= CVAR_ROM;
            break;
        case 's':
            mask |= CVAR_SERVERINFO;
            break;
        case 't':
            mask |= CVAR_CUSTOM | CVAR_WEAK;
            break;
        case 'u':
            mask |= CVAR_USERINFO;
            break;
        case 'v':
            verbose = true;
            break;
        default:
            return;
        }
    }
    if (cmd_optind < Cmd_Argc())
        wildcard = Cmd_Argv(cmd_optind);

    i = 0;
    for (var = cvar_vars, total = 0; var; var = var->next, total++) {
        if (latched && !var->latched_string) {
            continue;
        }
        if (mask && !(var->flags & mask)) {
            continue;
        }
        if (wildcard && !Com_WildCmp(wildcard, var->name)) {
            continue;
        }
        if (modified && (!strcmp(var->latched_string ? var->latched_string :
                                 var->string, var->default_string) || (var->flags & CVAR_ROM))) {
            continue;
        }

        if (verbose) {
            char buffer[4];
            memset(buffer, '-', sizeof(buffer));

            if (var->flags & CVAR_CHEAT)
                buffer[0] = 'C';
            else if (var->flags & CVAR_ARCHIVE)
                buffer[0] = 'A';

            if (var->flags & CVAR_USERINFO)
                buffer[1] = 'U';

            if (var->flags & CVAR_SERVERINFO)
                buffer[2] = 'S';

            if (var->flags & CVAR_ROM)
                buffer[3] = 'R';
            else if (var->flags & CVAR_NOSET)
                buffer[3] = 'N';
            else if (var->flags & CVAR_LATCH)
                buffer[3] = 'L';
            else if (var->flags & (CVAR_CUSTOM | CVAR_WEAK))
                buffer[3] = '?';

            Com_Printf("%.4s ", buffer);
        }

        Com_Printf("%s \"%s\"\n", var->name, var->string);

        i++;
    }
    Com_Printf("%i of %i cvars\n", i, total);
}

/*
============
Cvar_Toggle_f
============
*/
static void Cvar_Toggle_f(void)
{
    cvar_t *var;
    int i, argc = Cmd_Argc();

    if (argc < 2) {
        Com_Printf("Usage: %s <variable> [values]\n", Cmd_Argv(0));
        return;
    }

    var = Cvar_FindVar(Cmd_Argv(1));
    if (!var) {
        Com_Printf("%s is not a variable\n", Cmd_Argv(1));
        return;
    }

    if (argc < 3) {
        if (!strcmp(var->string, "0")) {
            Cvar_SetByVar(var, "1", Cmd_From());
        } else if (!strcmp(var->string, "1")) {
            Cvar_SetByVar(var, "0", Cmd_From());
        } else {
            Com_Printf("\"%s\" is \"%s\", can't toggle\n",
                       var->name, var->string);
        }
        return;
    }

    for (i = 0; i < argc - 2; i++) {
        if (!Q_stricmp(var->string, Cmd_Argv(2 + i))) {
            i = (i + 1) % (argc - 2);
            Cvar_SetByVar(var, Cmd_Argv(2 + i), Cmd_From());
            return;
        }
    }

    Com_Printf("\"%s\" is \"%s\", can't cycle\n", var->name, var->string);
}

static void Cvar_Toggle_c(genctx_t *ctx, int argnum)
{
    char *s;
    xgenerator_t g;

    if (argnum == 1) {
        Cvar_Variable_g(ctx);
    } else {
        s = Cmd_Argv(ctx->argnum - argnum + 1);
        if ((g = Cvar_FindGenerator(s)) != NULL) {
            g(ctx);
        }
    }
}

/*
============
Cvar_Inc_f
============
*/
static void Cvar_Inc_f(void)
{
    cvar_t *var;
    float value;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <variable> [value]\n", Cmd_Argv(0));
        return;
    }

    var = Cvar_FindVar(Cmd_Argv(1));
    if (!var) {
        Com_Printf("%s is not a variable\n", Cmd_Argv(1));
        return;
    }

    if (!COM_IsFloat(var->string)) {
        Com_Printf("\"%s\" is \"%s\", can't %s\n",
                   var->name, var->string, Cmd_Argv(0));
        return;
    }

    value = 1;
    if (Cmd_Argc() > 2) {
        value = Q_atof(Cmd_Argv(2));
    }
    if (!strcmp(Cmd_Argv(0), "dec")) {
        value = -value;
    }
    Cvar_SetValue(var, var->value + value, Cmd_From());
}

static void Cvar_Inc_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Cvar_Variable_g(ctx);
    }
}

/*
============
Cvar_Reset_f
============
*/
static void Cvar_Reset_f(void)
{
    cvar_t *var;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <variable>\n", Cmd_Argv(0));
        return;
    }

    var = Cvar_FindVar(Cmd_Argv(1));
    if (!var) {
        Com_Printf("%s is not a variable\n", Cmd_Argv(1));
        return;
    }

    Cvar_SetByVar(var, var->default_string, Cmd_From());
}

static void Cvar_Reset_c(genctx_t *ctx, int argnum)
{
    cvar_t *var;

    if (argnum == 1)
        for (var = cvar_vars; var; var = var->next)
            if (strcmp(var->latched_string ? var->latched_string : var->string, var->default_string))
                Prompt_AddMatch(ctx, var->name);
}

static void Cvar_ResetAll_f(void)
{
    cvar_t *var;

    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_ROM)
            continue;
        if ((var->flags & CVAR_NOSET) && com_initialized)
            continue;
        if (var == fs_game)
            continue;
        Cvar_SetByVar(var, var->default_string, Cmd_From());
    }
}

size_t Cvar_BitInfo(char *info, int bit)
{
    char    newi[MAX_INFO_STRING], *v;
    cvar_t  *var;
    size_t  len, total = 0;
    int     c;

    for (var = cvar_vars; var; var = var->next) {
        if (!(var->flags & bit)) {
            continue;
        }
        if (var->flags & CVAR_PRIVATE) {
            continue;
        }
        if (!var->string[0]) {
            continue;
        }
        len = Q_concat(newi, sizeof(newi), "\\", var->name, "\\", var->string);
        if (len >= sizeof(newi)) {
            continue;
        }
        if (total + len >= MAX_INFO_STRING) {
            break;
        }

        // only copy ascii values
        v = newi;
        while (*v) {
            c = *v++;
            c &= 127;        // strip high bits
            if (Q_isprint(c))
                info[total++] = c;
        }
    }

    info[total] = 0;
    return total;
}

static const cmdreg_t c_cvar[] = {
    { "set", Cvar_Set_f, Cvar_Set_c },
    { "setu", Cvar_SetFlag_f, Cvar_Set_c },
    { "sets", Cvar_SetFlag_f, Cvar_Set_c },
    { "seta", Cvar_SetFlag_f, Cvar_Set_c },
    { "cvarlist", Cvar_List_f, Cvar_List_c },
    { "toggle", Cvar_Toggle_f, Cvar_Toggle_c },
    { "inc", Cvar_Inc_f, Cvar_Inc_c },
    { "dec", Cvar_Inc_f, Cvar_Inc_c },
    { "reset", Cvar_Reset_f, Cvar_Reset_c },
    { "resetall", Cvar_ResetAll_f },

    { NULL }
};

/*
============
Cvar_Init
============
*/
void Cvar_Init(void)
{
    Cmd_Register(c_cvar);
}
