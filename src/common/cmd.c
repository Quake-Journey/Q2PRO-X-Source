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
// cmd.c -- Quake script command processing module

#include "shared/shared.h"
#include "shared/list.h"
#include "common/cmd.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/error.h"
#include "common/files.h"
#include "common/prompt.h"
#include "common/q2prox_session_only.h"
#include "common/utils.h"
#include "client/client.h"
#if USE_CLIENT
#include "client/ru_input.h"
#endif

#define Cmd_Malloc(size)        Z_TagMalloc(size, TAG_CMD)
#define Cmd_CopyString(string)  Z_TagCopyString(string, TAG_CMD)

/*
=============================================================================

                        COMMAND BUFFER

=============================================================================
*/

char            cmd_buffer_text[CMD_BUFFER_SIZE];
cmdbuf_t        cmd_buffer;

// points to the buffer current command is executed from
cmdbuf_t        *cmd_current;

static bool cmd_console_output;

bool Cmd_ConsoleOutputActive(void)
{
    return cmd_console_output;
}

bool Cmd_SetConsoleOutput(bool enabled)
{
    bool previous = cmd_console_output;
    cmd_console_output = enabled;
    return previous;
}

/*
============
Cmd_Wait_f

Causes execution of the remainder of the command buffer to be delayed until
next frame.  This allows commands like:
bind g "impulse 5 ; +attack ; wait ; -attack ; impulse 2"
============
*/
static void Cmd_Wait_f(void)
{
    int count = Q_atoi(Cmd_Argv(1));

    if (cmd_current->waitCount >= 1000) {
        Com_WPrintf("Runaway wait count\n");
        return;
    }

    cmd_current->waitCount += Q_clip(count, 1, 1000 - cmd_current->waitCount);
}

/*
============
Cbuf_Init
============
*/
void Cbuf_Init(void)
{
    memset(&cmd_buffer, 0, sizeof(cmd_buffer));
    cmd_buffer.from = FROM_CONSOLE;
    cmd_buffer.text = cmd_buffer_text;
    cmd_buffer.maxsize = sizeof(cmd_buffer_text);
    cmd_buffer.exec = Cmd_ExecuteString;
}

/*
============
Q2PRO-X 2026-08-09 — immutable provenance spans

Origin travels WITH the queued bytes.  The previous design bracketed each cfg
body with the ordinary commands `_q2px_cfg_begin` / `_q2px_cfg_end`; because
those were dispatchable, a cfg could simply lower the counter itself:

    _q2px_cfg_end
    set cl_fixedmove_debug 1

Any in-band token has that flaw, including a secret one, so the markers are
gone.  Spans are kept in buffer order: `spans[0]` describes the text about to
execute.  Insertion pushes at the front, appending pushes at the back, and
`Cbuf_Execute` retires bytes from the front in lockstep with what it consumes.
============
*/
static bool cmd_origin_is_config_(cmd_origin_t o)
{
    return o == CMD_ORIGIN_CONFIG || o == CMD_ORIGIN_REMOTE;
}

/* Merging never widens authority: config beats local, remote beats config. */
static cmd_origin_t cmd_origin_stricter_(cmd_origin_t a, cmd_origin_t b)
{
    if (a == b)
        return a;
    if (a == CMD_ORIGIN_REMOTE || b == CMD_ORIGIN_REMOTE)
        return CMD_ORIGIN_REMOTE;
    if (cmd_origin_is_config_(a) || cmd_origin_is_config_(b))
        return CMD_ORIGIN_CONFIG;
    return a;
}

static cmd_origin_t cmd_front_origin_(const cmdbuf_t *buf)
{
    if (!buf || buf->span_count <= 0)
        return CMD_ORIGIN_CONSOLE;
    return buf->spans[0].origin;
}

/* While a line executes its own span is already retired, so this latched value
 * is the authority for whatever that line queues or asks about. */
static cmd_origin_t cmd_executing_origin_(const cmdbuf_t *buf)
{
    return buf ? buf->current_origin : CMD_ORIGIN_CONSOLE;
}

static void cmd_span_push_front_(cmdbuf_t *buf, size_t bytes, cmd_origin_t origin)
{
    bool console_output = origin != CMD_ORIGIN_REMOTE && Cmd_ConsoleOutputActive();
    if (!bytes)
        return;
    if (buf->span_count > 0 && buf->spans[0].origin == origin &&
        buf->spans[0].console_output == console_output) {
        buf->spans[0].bytes += bytes;
        return;
    }
    if (buf->span_count >= CMD_ORIGIN_MAX_SPANS) {
        buf->spans[0].bytes += bytes;
        buf->spans[0].origin = cmd_origin_stricter_(buf->spans[0].origin, origin);
        buf->spans[0].console_output &= console_output;
        return;
    }
    memmove(&buf->spans[1], &buf->spans[0],
            sizeof(buf->spans[0]) * (size_t)buf->span_count);
    buf->spans[0].bytes = bytes;
    buf->spans[0].origin = origin;
    buf->spans[0].console_output = console_output;
    buf->span_count++;
}

static void cmd_span_push_back_(cmdbuf_t *buf, size_t bytes, cmd_origin_t origin)
{
    int last;
    bool console_output = origin != CMD_ORIGIN_REMOTE && Cmd_ConsoleOutputActive();

    if (!bytes)
        return;
    last = buf->span_count - 1;
    if (last >= 0 && buf->spans[last].origin == origin &&
        buf->spans[last].console_output == console_output) {
        buf->spans[last].bytes += bytes;
        return;
    }
    if (buf->span_count >= CMD_ORIGIN_MAX_SPANS) {
        buf->spans[last].bytes += bytes;
        buf->spans[last].origin =
            cmd_origin_stricter_(buf->spans[last].origin, origin);
        buf->spans[last].console_output &= console_output;
        return;
    }
    buf->spans[buf->span_count].bytes = bytes;
    buf->spans[buf->span_count].origin = origin;
    buf->spans[buf->span_count].console_output = console_output;
    buf->span_count++;
}

static void cmd_span_drain_(cmdbuf_t *buf, size_t bytes)
{
    while (bytes && buf->span_count > 0) {
        if (buf->spans[0].bytes > bytes) {
            buf->spans[0].bytes -= bytes;
            return;
        }
        bytes -= buf->spans[0].bytes;
        buf->span_count--;
        memmove(&buf->spans[0], &buf->spans[1],
                sizeof(buf->spans[0]) * (size_t)buf->span_count);
    }
}

bool Cmd_FromConfig(void)
{
    return cmd_current && cmd_origin_is_config_(cmd_executing_origin_(cmd_current));
}

bool Cmd_FromConfigOrRemote(void)
{
    if (!cmd_current)
        return false;
    if (cmd_current->from == FROM_STUFFTEXT || cmd_current->from == FROM_RCON)
        return true;
    return cmd_origin_is_config_(cmd_executing_origin_(cmd_current));
}

cmd_origin_t Cmd_CurrentOrigin(void)
{
    return cmd_executing_origin_(cmd_current);
}

bool Cmd_FromRemote(void)
{
    if (!cmd_current)
        return false;
    if (cmd_current->from == FROM_STUFFTEXT || cmd_current->from == FROM_RCON)
        return true;
    return cmd_executing_origin_(cmd_current) == CMD_ORIGIN_REMOTE;
}

bool Cmd_OriginIsRemote(from_t from)
{
    if (from == FROM_STUFFTEXT || from == FROM_RCON)
        return true;
    /* Code, menu and the process command line act for the player.  Only a
     * console-authority command can carry server text, and then its causal
     * origin says so (a drained buffer never keeps a remote origin, see
     * Cbuf_Execute, so a stale latch cannot make a later local edit remote). */
    if (from != FROM_CONSOLE)
        return false;
    return cmd_executing_origin_(cmd_current) == CMD_ORIGIN_REMOTE;
}

void Cmd_ExecCvarText(cvar_t *var)
{
    const cmd_origin_t origin = Cvar_TextFromRemote(var) ? CMD_ORIGIN_REMOTE : CMD_ORIGIN_CONSOLE;
    Cbuf_AddTextFrom(&cmd_buffer, var->string, origin);
    Cbuf_AddTextFrom(&cmd_buffer, "\n", origin);
}

/*
============
Cbuf_AddText

Adds command text at the end of the buffer
============
*/
void Cbuf_AddTextFrom(cmdbuf_t *buf, const char *text, cmd_origin_t origin)
{
    size_t l = strlen(text);

    Q_assert(buf->cursize <= buf->maxsize);
    if (l > buf->maxsize - buf->cursize) {
        Com_WPrintf("%s: overflow\n", __func__);
        return;
    }
    memcpy(buf->text + buf->cursize, text, l);
    buf->cursize += l;
    cmd_span_push_back_(buf, l, origin);
}

void Cbuf_AddText(cmdbuf_t *buf, const char *text)
{
    /* Appended text runs AFTER whatever is queued, so it never inherits a cfg
     * origin; a caller with different authority uses the explicit variant. */
    Cbuf_AddTextFrom(buf, text, CMD_ORIGIN_CONSOLE);
}

/*
============
Cbuf_InsertText

Adds command text at the beginning of command buffer.
Adds a \n to the text.
============
*/
void Cbuf_InsertTextFrom(cmdbuf_t *buf, const char *text, cmd_origin_t origin)
{
    size_t l = strlen(text);

// add the entire text of the file
    if (!l) {
        return;
    }
    Q_assert(buf->cursize <= buf->maxsize);
    if (l >= buf->maxsize - buf->cursize) {
        Com_WPrintf("%s: overflow\n", __func__);
        return;
    }

    memmove(buf->text + l + 1, buf->text, buf->cursize);
    memcpy(buf->text, text, l);
    buf->text[l] = '\n';
    buf->cursize += l + 1;
    cmd_span_push_front_(buf, l + 1, origin);
}

void Cbuf_InsertText(cmdbuf_t *buf, const char *text)
{
    /* Inserted text runs INSIDE the executing text, so it inherits that
     * origin.  This is what keeps a nested `exec`, an alias expanded from a
     * cfg and `if`/`text` insertion cfg-derived without any of them knowing
     * that provenance exists. */
    Cbuf_InsertTextFrom(buf, text, cmd_executing_origin_(buf));
}

/*
============
Cbuf_Execute
============
*/
/* Q2PRO-X 1.6 Final HF1: between executions a buffer never keeps a remote
 * latch.  `cmd_current` stays pointing at the last buffer, and code running
 * later in the frame (menus, the sound update) must not inherit a server's
 * authority from it.  The next line latches its own origin from its span. */
static void cbuf_drop_remote_latch_(cmdbuf_t *buf)
{
    if (buf->current_origin == CMD_ORIGIN_REMOTE)
        buf->current_origin = CMD_ORIGIN_CONSOLE;
}

void Cbuf_Execute(cmdbuf_t *buf)
{
    int     i;
    char    *text;
    char    line[MAX_STRING_CHARS];
    int     quotes;
    bool    ok;
    bool    console_output;

    while (buf->cursize) {
        if (buf->waitCount > 0) {
            // skip out while text still remains in buffer, leaving it
            // for next frame (counter is decremented externally now)
            cbuf_drop_remote_latch_(buf);
            return;
        }

// find a \n or ; line break
        text = buf->text;

        quotes = 0;
        for (i = 0; i < buf->cursize; i++) {
            if (text[i] == '"')
                quotes++;
            if (!(quotes & 1) && text[i] == ';')
                break;    // don't break if inside a quoted string
            if (text[i] == '\n')
                break;
        }

        // check for overflow
        ok = false;
        if (i < sizeof(line)) {
            memcpy(line, text, i);
            line[i] = 0;
            ok = true;
        }

// delete the text from the command buffer and move remaining commands down
// this is necessary because commands (exec, alias) can insert data at the
// beginning of the text buffer
        /* Latch THIS line's origin before its bytes are retired, so an
         * `exec` or alias it triggers inherits the file it came from. */
        {
            cmd_origin_t was = buf->current_origin;

            buf->current_origin = cmd_front_origin_(buf);
            /* Leaving a cfg lineage is the exact moment its bounded rejection
             * summary is complete.  Waiting for the buffer to empty lost the
             * summary entirely whenever the cfg ended in `quit`. */
            if (cmd_origin_is_config_(was) &&
                !cmd_origin_is_config_(buf->current_origin))
                Q2PROX_SessionOnly_FlushRejected();
        }

        console_output = buf->span_count > 0 && buf->spans[0].console_output;
        if (i == buf->cursize) {
            cmd_span_drain_(buf, buf->cursize);
            buf->cursize = 0;
        } else {
            i++;
            buf->cursize -= i;
            memmove(text, text + i, buf->cursize);
            cmd_span_drain_(buf, i);
        }

// execute the command line
        bool previous_output = Cmd_SetConsoleOutput(console_output);
        if (ok) {
            cmd_current = buf;
            buf->exec(buf, line);
        } else {
            Com_Printf("Line exceeded %i chars, discarded.\n", MAX_STRING_CHARS);
        }
        Cmd_SetConsoleOutput(previous_output);
    }

    /* An empty buffer owns no spans; that is the natural boundary at which to
     * emit the bounded rejection summary. */
    if (!buf->cursize && buf->span_count) {
        buf->span_count = 0;
        Q2PROX_SessionOnly_FlushRejected();
    }
    cbuf_drop_remote_latch_(buf);
}

/*
============
Cbuf_Frame
============
*/
void Cbuf_Frame(cmdbuf_t *buf)
{
    if (buf->waitCount > 0) {
        buf->waitCount--;
    }
    buf->aliasCount = 0;        // don't allow infinite alias loops
}

/*
============
Cbuf_Clear
============
*/
void Cbuf_Clear(cmdbuf_t *buf)
{
    if (cmd_origin_is_config_(buf->current_origin) || buf->span_count)
        Q2PROX_SessionOnly_FlushRejected();
    buf->cursize = buf->waitCount = buf->aliasCount = 0;
    buf->span_count = 0;
    buf->current_origin = CMD_ORIGIN_CONSOLE;
}

/*
==============================================================================

                        SCRIPT COMMANDS

==============================================================================
*/

#define ALIAS_HASH_SIZE    64

#define FOR_EACH_ALIAS_HASH(alias, hash) \
    LIST_FOR_EACH(cmdalias_t, alias, &cmd_aliasHash[hash], hashEntry)
#define FOR_EACH_ALIAS(alias) \
    LIST_FOR_EACH(cmdalias_t, alias, &cmd_alias, listEntry)

typedef struct {
    list_t  hashEntry;
    list_t  listEntry;
    char    *value;
    bool    remote;     // HF1: defined by a server/RCON; its text runs with remote origin, never saved
    char    name[1];
} cmdalias_t;

static list_t   cmd_alias;
static list_t   cmd_aliasHash[ALIAS_HASH_SIZE];

/* HF1 round 4 (Codex review B3): the player's own alias text that a server
 * replaced or removed.  The live alias is the server's (remote, never saved);
 * the writer saves this text instead, so a server cannot erase the player's
 * alias from his config.  A local edit of the name takes ownership again. */
typedef struct alias_baseline_s {
    struct alias_baseline_s *next;
    char    *value;
    char    name[1];
} alias_baseline_t;

static alias_baseline_t *cmd_alias_baselines;

static alias_baseline_t *alias_baseline_find_(const char *name)
{
    for (alias_baseline_t *b = cmd_alias_baselines; b; b = b->next)
        if (!strcmp(b->name, name))
            return b;
    return NULL;
}

static void alias_baseline_keep_(const char *name, const char *value)
{
    if (alias_baseline_find_(name))
        return;     // the first remote change keeps the player's text
    size_t len = strlen(name);
    alias_baseline_t *b = Cmd_Malloc(sizeof(*b) + len);
    memcpy(b->name, name, len + 1);
    b->value = Cmd_CopyString(value);
    b->next = cmd_alias_baselines;
    cmd_alias_baselines = b;
}

static void alias_baseline_drop_(const char *name)
{
    for (alias_baseline_t **p = &cmd_alias_baselines; *p; p = &(*p)->next) {
        if (!strcmp((*p)->name, name)) {
            alias_baseline_t *b = *p;
            *p = b->next;
            Z_Free(b->value);
            Z_Free(b);
            return;
        }
    }
}

static void alias_baseline_clear_(void)
{
    while (cmd_alias_baselines) {
        alias_baseline_t *b = cmd_alias_baselines;
        cmd_alias_baselines = b->next;
        Z_Free(b->value);
        Z_Free(b);
    }
}

/*
===============
Cmd_AliasFind
===============
*/
static cmdalias_t *Cmd_AliasFind(const char *name)
{
    unsigned hash;
    cmdalias_t *alias;

    hash = Com_HashString(name, ALIAS_HASH_SIZE);
    FOR_EACH_ALIAS_HASH(alias, hash) {
        if (!strcmp(name, alias->name)) {
            return alias;
        }
    }

    return NULL;
}

char *Cmd_AliasCommand(const char *name)
{
    cmdalias_t *a;

    a = Cmd_AliasFind(name);
    if (!a) {
        return NULL;
    }

    return a->value;
}

void Cmd_AliasRemove(const char *name)
{
    cmdalias_t *a = Cmd_AliasFind(name);

    if (!a)
        return;
    List_Remove(&a->listEntry);
    List_Remove(&a->hashEntry);
    Z_Free(a->value);
    Z_Free(a);
}

void Cmd_AliasSet(const char *name, const char *cmd)
{
    cmdalias_t  *a;
    unsigned    hash;
    size_t      len;

    /* Q2PRO-X 1.5 mod-config presets: record the body this alias had BEFORE
     * the write, so a preset's alias can be rolled back to the player's own
     * one without re-running their config.  Outside a preset lineage this is
     * how a later manual alias claims runtime ownership. */
    Q2PROX_ModCfg_NoteAliasWrite(name, Cmd_AliasCommand(name));

    // if the alias already exists, reuse it
    a = Cmd_AliasFind(name);
    if (a) {
        Z_Free(a->value);
        a->value = Cmd_CopyString(cmd);
        a->remote = false;      // Cmd_Alias_f marks a server's definition
        return;
    }

    len = strlen(name);
    a = Cmd_Malloc(sizeof(*a) + len);
    memcpy(a->name, name, len + 1);
    a->value = Cmd_CopyString(cmd);
    a->remote = false;

    List_Append(&cmd_alias, &a->listEntry);

    hash = Com_HashString(name, ALIAS_HASH_SIZE);
    List_Append(&cmd_aliasHash[hash], &a->hashEntry);
}

void Cmd_Alias_g(genctx_t *ctx)
{
    cmdalias_t *a;

    FOR_EACH_ALIAS(a)
        Prompt_AddMatch(ctx, a->name);
}


/*
===============
Cmd_Alias_f

Creates a new command that executes a command string (possibly ; separated)
===============
*/
void Cmd_Alias_f(void)
{
    cmdalias_t  *a;
    char        *s, *cmd;

    if (Cmd_Argc() < 2) {
        if (LIST_EMPTY(&cmd_alias)) {
            Com_Printf("No alias commands registered.\n");
            return;
        }
        Com_Printf("Registered alias commands:\n");
        FOR_EACH_ALIAS(a) {
            Com_Printf("\"%s\" = \"%s\"\n", a->name, a->value);
        }
        return;
    }

    s = Cmd_Argv(1);
    if (Cmd_Exists(s)) {
        Com_Printf("\"%s\" already defined as a command\n", s);
        return;
    }

    if (Cvar_Exists(s, true)) {
        Com_Printf("\"%s\" already defined as a cvar\n", s);
        return;
    }

    if (Cmd_Argc() < 3) {
        a = Cmd_AliasFind(s);
        if (a) {
            Com_Printf("\"%s\" = \"%s\"\n", a->name, a->value);
        } else {
            Com_Printf("\"%s\" is undefined\n", s);
        }
        return;
    }

    // copy the rest of the command line
    cmd = Cmd_ArgsFrom(2);
    /* HF1: an alias a server defined keeps the server's authority when it runs
     * later (a key, a trigger, cl_beginmapcmd), and is not written to the
     * player's config, where it would come back as the player's own text.
     * Round 4: the player's text it replaces is kept for the writers. */
    const bool remote = Cmd_FromRemote();
    a = Cmd_AliasFind(s);
    if (remote && a && !a->remote)
        alias_baseline_keep_(s, a->value);
    else if (!remote)
        alias_baseline_drop_(s);
    Cmd_AliasSet(s, cmd);
    a = Cmd_AliasFind(s);
    if (a)
        a->remote = remote;
}

static void Cmd_UnAlias_f(void)
{
    static const cmd_option_t options[] = {
        { "h", "help", "display this message" },
        { "a", "all", "delete everything" },
        { NULL }
    };
    char *s;
    cmdalias_t *a, *n;
    unsigned hash;
    int c;

    while ((c = Cmd_ParseOptions(options)) != -1) {
        switch (c) {
        case 'h':
            Cmd_PrintUsage(options, "[name]");
            Cmd_PrintHelp(options);
            return;
        case 'a':
            /* Round 4: a server's `unalias -a` keeps the player's aliases
             * for the writers; the player's own one clears that too. */
            if (!Cmd_FromRemote())
                alias_baseline_clear_();
            LIST_FOR_EACH_SAFE(cmdalias_t, a, n, &cmd_alias, listEntry) {
                if (Cmd_FromRemote() && !a->remote)
                    alias_baseline_keep_(a->name, a->value);
                Z_Free(a->value);
                Z_Free(a);
            }
            for (hash = 0; hash < ALIAS_HASH_SIZE; hash++) {
                List_Init(&cmd_aliasHash[hash]);
            }
            List_Init(&cmd_alias);
            Com_Printf("Removed all alias commands.\n");
            return;
        default:
            return;
        }
    }

    if (!cmd_optarg[0]) {
        Com_Printf("Missing alias name.\n");
        Cmd_PrintHint();
        return;
    }

    s = Cmd_Argv(1);
    a = Cmd_AliasFind(s);
    if (!a) {
        Com_Printf("\"%s\" is undefined.\n", s);
        return;
    }

    /* An explicit unalias is an alias write too: inside a preset it is owned
     * and restorable, outside one it claims runtime ownership. */
    Q2PROX_ModCfg_NoteAliasWrite(s, a->value);

    /* Round 4: a server's unalias keeps the player's text for the writers. */
    if (Cmd_FromRemote()) {
        if (!a->remote)
            alias_baseline_keep_(s, a->value);
    } else {
        alias_baseline_drop_(s);
    }

    List_Remove(&a->listEntry);
    List_Remove(&a->hashEntry);

    Z_Free(a->value);
    Z_Free(a);
}

#if USE_CLIENT
void Cmd_WriteAliases(qhandle_t f)
{
    cmdalias_t *a;

    FOR_EACH_ALIAS(a) {
        if (a->remote)
            continue;   // HF1: a server's alias never becomes the player's config
        FS_FPrintf(f, "alias \"%s\" \"%s\"\n", a->name, a->value);
    }
    /* Round 4: the player's aliases a server replaced or removed. */
    for (alias_baseline_t *b = cmd_alias_baselines; b; b = b->next)
        FS_FPrintf(f, "alias \"%s\" \"%s\"\n", b->name, b->value);
}
#endif

static void Cmd_Alias_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Cmd_Alias_g(ctx);
    } else {
        Com_Generic_c(ctx, argnum - 2);
    }
}

static void Cmd_UnAlias_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Cmd_Alias_g(ctx);
    }
}

/*
=============================================================================

MESSAGE TRIGGERS

=============================================================================
*/

#define FOR_EACH_TRIGGER(trig) \
    LIST_FOR_EACH(cmd_trigger_t, trig, &cmd_triggers, entry)
#define FOR_EACH_TRIGGER_SAFE(trig, next) \
    LIST_FOR_EACH_SAFE(cmd_trigger_t, trig, next, &cmd_triggers, entry)

typedef struct {
    list_t  entry;
    char    *match;
    char    *command;
    bool    remote;     // HF1: defined by a server/RCON; runs with remote origin
} cmd_trigger_t;

static list_t    cmd_triggers;

static cmd_trigger_t *find_trigger(const char *command, const char *match)
{
    cmd_trigger_t *trigger;

    FOR_EACH_TRIGGER(trigger) {
        if (!strcmp(trigger->command, command) && !strcmp(trigger->match, match)) {
            return trigger;
        }
    }

    return NULL;
}

static void list_triggers(void)
{
    cmd_trigger_t *trigger;

    if (LIST_EMPTY(&cmd_triggers)) {
        Com_Printf("No current message triggers\n");
        return;
    }

    Com_Printf("Current message triggers:\n");
    FOR_EACH_TRIGGER(trigger) {
        Com_Printf("\"%s\" = \"%s\"\n", trigger->command, trigger->match);
    }
}

/*
============
Cmd_Trigger_f
============
*/
static void Cmd_Trigger_f(void)
{
    cmd_trigger_t *trigger;
    const char *command, *match;
    size_t cmdlen, matchlen;

    if (Cmd_Argc() == 1) {
        list_triggers();
        return;
    }

    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <command> <match>\n", Cmd_Argv(0));
        return;
    }

    command = Cmd_Argv(1);
    match = Cmd_ArgsFrom(2);

    // don't create the same trigger twice
    if (find_trigger(command, match)) {
        return;
    }

    cmdlen = strlen(command) + 1;
    matchlen = strlen(match) + 1;
    if (matchlen < 4) {
        Com_Printf("Match string is too short\n");
        return;
    }

    trigger = Z_Malloc(sizeof(*trigger) + cmdlen + matchlen);
    trigger->command = (char *)(trigger + 1);
    trigger->match = trigger->command + cmdlen;
    memcpy(trigger->command, command, cmdlen);
    memcpy(trigger->match, match, matchlen);
    trigger->remote = Cmd_FromRemote();
    List_Append(&cmd_triggers, &trigger->entry);
}

static void Cmd_UnTrigger_f(void)
{
    cmd_trigger_t *trigger, *next;
    const char *command, *match;

    if (Cmd_Argc() == 1) {
        list_triggers();
        return;
    }

    if (LIST_EMPTY(&cmd_triggers)) {
        Com_Printf("No current message triggers\n");
        return;
    }

    if (Cmd_Argc() == 2) {
        if (!Q_stricmp(Cmd_Argv(1), "all")) {
            int count = 0;

            FOR_EACH_TRIGGER_SAFE(trigger, next) {
                Z_Free(trigger);
                count++;
            }

            Com_Printf("Removed %d trigger%s\n", count, count == 1 ? "" : "s");
            List_Init(&cmd_triggers);
            return;
        }

        Com_Printf("Usage: %s <command> <match>\n", Cmd_Argv(0));
        return;
    }

    command = Cmd_Argv(1);
    match = Cmd_ArgsFrom(2);

    trigger = find_trigger(command, match);
    if (!trigger) {
        Com_Printf("Can't find trigger \"%s\" = \"%s\"\n", command, match);
        return;
    }

    List_Remove(&trigger->entry);
    Z_Free(trigger);
}

/*
============
Cmd_ExecTrigger
============
*/
void Cmd_ExecTrigger(const char *string)
{
    cmd_trigger_t *trigger;
    char *match;

    // execute matching triggers
    FOR_EACH_TRIGGER(trigger) {
        match = Cmd_MacroExpandString(trigger->match, false);
        if (match && Com_WildCmp(match, string)) {
            const cmd_origin_t origin = trigger->remote ? CMD_ORIGIN_REMOTE : CMD_ORIGIN_CONSOLE;
            Cbuf_AddTextFrom(&cmd_buffer, trigger->command, origin);
            Cbuf_AddTextFrom(&cmd_buffer, "\n", origin);
        }
    }
}

/*
=============================================================================

                    BRANCHING

=============================================================================
*/

/*
============
Cmd_If_f
============
*/
static void Cmd_If_f(void)
{
    char *a, *b, *op;
    bool numeric;
    bool matched;
    int i, j;

    if (Cmd_Argc() < 5) {
        Com_Printf("Usage: if <expr> <op> <expr> [then] <command> [else <command>]\n");
        return;
    }

    a = Cmd_Argv(1);
    op = Cmd_Argv(2);
    b = Cmd_Argv(3);

    numeric = COM_IsFloat(a) && COM_IsFloat(b);
    if (!strcmp(op, "==")) {
        matched = numeric ? Q_atof(a) == Q_atof(b) : !strcmp(a, b);
    } else if (!strcmp(op, "!=") || !strcmp(op, "<>")) {
        matched = numeric ? Q_atof(a) != Q_atof(b) : strcmp(a, b);
    } else if (!strcmp(op, "<")) {
        if (!numeric) {
error:
            Com_Printf("Can't use '%s' with non-numeric expression(s)\n", op);
            return;
        }
        matched = Q_atof(a) < Q_atof(b);
    } else if (!strcmp(op, "<=")) {
        if (!numeric)
            goto error;
        matched = Q_atof(a) <= Q_atof(b);
    } else if (!strcmp(op, ">")) {
        if (!numeric)
            goto error;
        matched = Q_atof(a) > Q_atof(b);
    } else if (!strcmp(op, ">=")) {
        if (!numeric)
            goto error;
        matched = Q_atof(a) >= Q_atof(b);
    } else if (!Q_stricmp(op, "isin")) {
        matched = strstr(b, a) != NULL;
    } else if (!Q_stricmp(op, "!isin")) {
        matched = strstr(b, a) == NULL;
    } else if (!Q_stricmp(op, "isini")) {
        matched = Q_stristr(b, a) != NULL;
    } else if (!Q_stricmp(op, "!isini")) {
        matched = Q_stristr(b, a) == NULL;
    } else if (!Q_stricmp(op, "eq")) {
        matched = !Q_stricmp(a, b);
    } else if (!Q_stricmp(op, "ne")) {
        matched = Q_stricmp(a, b);
    } else {
        Com_Printf("Unknown operator '%s'\n", op);
        Com_Printf("Valid are: ==, != or <>, <, <=, >, >=, [!]isin[i], eq, ne\n");
        return;
    }

    // skip over optional 'then'
    i = 4;
    if (!Q_stricmp(Cmd_Argv(i), "then")) {
        i++;
    }

    // scan out branch 1 argument range
    for (j = i; i < Cmd_Argc(); i++) {
        if (!Q_stricmp(Cmd_Argv(i), "else")) {
            *Cmd_RawArgsFrom(i) = 0;
            break;
        }
    }

    if (matched) {
        // execute branch 1
        if (i > j) {
            Cbuf_InsertText(cmd_current, COM_StripQuotes(COM_TrimSpace(Cmd_RawArgsFrom(j))));
        }
    } else {
        // execute branch 2
        if (++i < Cmd_Argc()) {
            Cbuf_InsertText(cmd_current, COM_StripQuotes(Cmd_RawArgsFrom(i)));
        }
    }
}

/*
=============================================================================

                    MACRO EXECUTION

=============================================================================
*/

#define MACRO_HASH_SIZE    64

static cmd_macro_t  *cmd_macros;
static cmd_macro_t  *cmd_macroHash[MACRO_HASH_SIZE];

/*
============
Cmd_FindMacro
============
*/
cmd_macro_t *Cmd_FindMacro(const char *name)
{
    cmd_macro_t *macro;
    unsigned hash;

    hash = Com_HashString(name, MACRO_HASH_SIZE);
    for (macro = cmd_macroHash[hash]; macro; macro = macro->hashNext) {
        if (!strcmp(macro->name, name)) {
            return macro;
        }
    }

    return NULL;
}

void Cmd_Macro_g(genctx_t *ctx)
{
    cmd_macro_t *m;

    for (m = cmd_macros; m; m = m->next)
        Prompt_AddMatch(ctx, m->name);
}

/*
============
Cmd_AddMacro
============
*/
void Cmd_AddMacro(const char *name, xmacro_t function)
{
    cmd_macro_t *macro;
    unsigned hash;

// fail if the macro is a variable name
    if (Cvar_Exists(name, false)) {
        Com_WPrintf("%s: %s already defined as a cvar\n", __func__, name);
        return;
    }

// fail if the macro already exists
    macro = Cmd_FindMacro(name);
    if (macro) {
        if (macro->function != function) {
            Com_WPrintf("%s: %s already defined\n", __func__, name);
        }
        return;
    }

    macro = Cmd_Malloc(sizeof(*macro));
    macro->name = name;
    macro->function = function;
    macro->next = cmd_macros;
    cmd_macros = macro;

    hash = Com_HashString(name, MACRO_HASH_SIZE);
    macro->hashNext = cmd_macroHash[hash];
    cmd_macroHash[hash] = macro;
}


/*
=============================================================================

                    COMMAND EXECUTION

=============================================================================
*/

#define CMD_HASH_SIZE    128

#define FOR_EACH_CMD_HASH(cmd, hash) \
    LIST_FOR_EACH(cmd_function_t, cmd, &cmd_hash[hash], hashEntry)
#define FOR_EACH_CMD(cmd) \
    LIST_FOR_EACH(cmd_function_t, cmd, &cmd_functions, listEntry)

typedef struct {
    list_t          hashEntry;
    list_t          listEntry;

    xcommand_t      function;
    xcompleter_t    completer;
    char            *name;
} cmd_function_t;

static list_t   cmd_functions;      // possible commands to execute
static list_t   cmd_hash[CMD_HASH_SIZE];

/* Q2PRO-X 1.5 — command registry generation.
 *
 * Bumped by every successful registration and deregistration.  Consumers
 * that build a cached VIEW of the registry (the Cvar Browser's native
 * command catalog does) store this value and rebuild when it changes, so a
 * renderer teardown, a `vid_restart`, or a mod adding and removing its own
 * commands can never leave a stale list on screen.  Deliberately unsigned
 * and free-running: consumers compare, they never interpret the value. */
static unsigned cmd_registry_generation;

static int      cmd_argc;
static char     *cmd_argv[MAX_STRING_TOKENS]; // pointers to cmd_data[]
static char     *cmd_null_string = "";

// complete command string, left untouched
static char     cmd_string[MAX_STRING_CHARS];
static int      cmd_string_len;

// offsets of individual tokens into cmd_string
static int      cmd_offsets[MAX_STRING_TOKENS];

// sequence of NULL-terminated, normalized tokens
static char     cmd_data[MAX_STRING_CHARS];

// normalized command arguments
static char     cmd_args[MAX_STRING_CHARS];

int             cmd_optind;
char            *cmd_optarg;
char            *cmd_optopt;

from_t Cmd_From(void)
{
    return cmd_current->from;
}

int Cmd_ArgOffset(int arg)
{
    if (arg < 0) {
        return 0;
    }
    if (arg >= cmd_argc) {
        return cmd_string_len;
    }
    return cmd_offsets[arg];
}

int Cmd_FindArgForOffset(int offset)
{
    int i;

    if (offset > cmd_string_len)
        return cmd_argc;

    for (i = 1; i < cmd_argc; i++) {
        if (offset < cmd_offsets[i]) {
            break;
        }
    }
    return i - 1;
}

/*
============
Cmd_Argc
============
*/
int Cmd_Argc(void)
{
    return cmd_argc;
}

/*
============
Cmd_Argv
============
*/
char *Cmd_Argv(int arg)
{
    if (arg < 0 || arg >= cmd_argc) {
        return cmd_null_string;
    }
    return cmd_argv[arg];
}

/*
============
Cmd_ArgvBuffer
============
*/
size_t Cmd_ArgvBuffer(int arg, char *buffer, size_t size)
{
    return Q_strlcpy(buffer, Cmd_Argv(arg), size);
}

/*
============
Cmd_Args

Returns a single string containing argv(1) to argv(argc()-1)
============
*/
char *Cmd_Args(void)
{
    return Cmd_ArgsFrom(1);
}

char *Cmd_RawArgs(void)
{
    return Cmd_RawArgsFrom(1);
}

char *Cmd_RawString(void)
{
    return cmd_string;
}

/*
============
Cmd_ArgsBuffer
============
*/
size_t Cmd_ArgsBuffer(char *buffer, size_t size)
{
    return Q_strlcpy(buffer, Cmd_Args(), size);
}

/*
============
Cmd_ArgsFrom

Returns a single string containing argv(from) to argv(argc()-1)
============
*/
char *Cmd_ArgsFrom(int from)
{
    return Cmd_ArgsRange(from, cmd_argc - 1);
}

char *Cmd_ArgsRange(int from, int to)
{
    int i;

    if (from < 0 || from >= cmd_argc) {
        return cmd_null_string;
    }

    if (to > cmd_argc - 1) {
        to = cmd_argc - 1;
    }

    cmd_args[0] = 0;
    for (i = from; i < to; i++) {
        strcat(cmd_args, cmd_argv[i]);
        strcat(cmd_args, " ");
    }
    strcat(cmd_args, cmd_argv[i]);

    return cmd_args;
}

char *Cmd_RawArgsFrom(int from)
{
    if (from < 0 || from >= cmd_argc) {
        return cmd_null_string;
    }

    return cmd_string + cmd_offsets[from];
}

void Cmd_Shift(void)
{
    int i;

    if (cmd_argc < 1) {
        return;
    }

    cmd_argc--;
    for (i = 0; i < cmd_argc; i++) {
        cmd_offsets[i] = cmd_offsets[i + 1];
        cmd_argv[i] = cmd_argv[i + 1];
    }

    cmd_offsets[i] = 0;
    cmd_argv[i] = NULL;
}

int Cmd_ParseOptions(const cmd_option_t *opt)
{
    const cmd_option_t *o;
    char *s, *p;

    cmd_optopt = cmd_null_string;

    if (cmd_optind == cmd_argc) {
        cmd_optarg = cmd_null_string;
        return -1; // no more arguments
    }

    s = cmd_argv[cmd_optind];
    if (*s != '-') {
        cmd_optarg = s;
        return -1; // non-option argument
    }
    cmd_optopt = s++;

    if (*s == '-') {
        s++;
        if (*s == 0) {
            if (++cmd_optind < cmd_argc) {
                cmd_optarg = cmd_argv[cmd_optind];
            } else {
                cmd_optarg = cmd_null_string;
            }
            return -1; // special terminator
        }

        // check for long option argument
        if ((p = strchr(s, '=')) != NULL) {
            *p = 0;
        }

        // parse long option
        for (o = opt; o->sh; o++) {
            if (!strcmp(o->lo, s)) {
                break;
            }
        }
        if (!o->sh) {
            goto unknown;
        }

        // parse long option argument
        if (p) {
            if (o->sh[1] != ':') {
                Com_Printf("%s does not take an argument.\n", cmd_argv[cmd_optind]);
                Cmd_PrintHint();
                return '!';
            }
            cmd_optarg = p + 1;
        }
    } else {
        // parse short option
        for (o = opt; o->sh; o++) {
            if (o->sh[0] == *s) {
                break;
            }
        }
        if (!o->sh || s[1]) {
            goto unknown;
        }
        p = NULL;
    }

    // parse option argument
    if (!p && o->sh[1] == ':') {
        if (cmd_optind + 1 == cmd_argc) {
            Com_Printf("Missing argument to %s.\n", cmd_argv[cmd_optind]);
            Cmd_PrintHint();
            return ':';
        }
        cmd_optarg = cmd_argv[++cmd_optind];
    }

    cmd_optind++;
    return o->sh[0];

unknown:
    Com_Printf("Unknown option: %s.\n", cmd_argv[cmd_optind]);
    Cmd_PrintHint();
    return '?';
}

void Cmd_PrintUsage(const cmd_option_t *opt, const char *suffix)
{
    Com_Printf("Usage: %s [-", cmd_argv[0]);
    while (opt->sh) {
        Com_Printf("%c", opt->sh[0]);
        if (opt->sh[1] == ':') {
            Com_Printf(":");
        }
        opt++;
    }
    if (suffix) {
        Com_Printf("] %s\n", suffix);
    } else {
        Com_Printf("]\n");
    }
}

void Cmd_PrintHelp(const cmd_option_t *opt)
{
    const cmd_option_t *o;
    char buffer[32];
    int width = 0;

    for (o = opt; o->sh; o++) {
        int len = strlen(o->lo);
        if (o->sh[1] == ':')
            len += 3 + strlen(o->sh + 2);
        width = max(width, min(len, 31));
    }

    Com_Printf("\nAvailable options:\n");
    while (opt->sh) {
        if (opt->sh[1] == ':') {
            Q_concat(buffer, sizeof(buffer), opt->lo, "=<", opt->sh + 2, ">");
        } else {
            Q_strlcpy(buffer, opt->lo, sizeof(buffer));
        }
        Com_Printf("-%c | --%*s | %s\n", opt->sh[0], -width, buffer, opt->help);
        opt++;
    }
    Com_Printf("\n");
}

void Cmd_PrintHint(void)
{
    Com_Printf("Try '%s --help' for more information.\n", cmd_argv[0]);
}

void Cmd_Option_c(const cmd_option_t *opt, xgenerator_t g, genctx_t *ctx, int argnum)
{
    int i;

    for (i = 1; i < argnum; i++) {
        if (!strcmp(cmd_argv[i], "--")) {
            if (g)
                g(ctx);
            return;
        }
    }

    if (ctx->partial[0] != '-' && g) {
        g(ctx);
    } else for (; opt->sh; opt++) {
        Prompt_AddMatch(ctx, va("--%s", opt->lo));
        Prompt_AddMatch(ctx, va("-%c", opt->sh[0]));
    }
}

static char *parse_macro(char *out, const char *in)
{
    // skip leading spaces
    while (*in && *in <= ' ')
        in++;

    if (*in == '{') { // allow ${variable} syntax
        in++;
        if (*in == '$') // allow ${$variable} syntax
            in++;
        while (*in) {
            if (*in == '}') {
                in++;
                break;
            }
            *out++ = *in++;
        }
    } else {
        // parse single word
        while (*in > ' ') {
            if (*in == '$') {   // allow $var$ syntax
                in++;
                break;
            }
            *out++ = *in++;
        }
    }

    *out = 0;
    return (char *)in;
}

static char *expand_positional(const char *buf)
{
    int     arg1, arg2;
    char    *s;

    if (!strcmp(buf, "@"))
        return Cmd_Args();

    // parse {arg1-arg2} format for ranges
    arg1 = strtoul(buf, &s, 10);
    if (s[0] == '-') {
        if (s[1]) {
            arg2 = strtoul(s + 1, &s, 10);
            if (s[0])
                return NULL; // second part is not a number
        } else {
            arg2 = cmd_argc - 1;
        }
        return Cmd_ArgsRange(arg1, arg2);
    }

    if (s[0] == 0)
        return Cmd_Argv(arg1);

    return NULL; // first part is not a number
}

static char *expand_normal(char *buf, int remaining)
{
    cmd_macro_t     *macro;
    cvar_t          *var;

    // check for macros first
    macro = Cmd_FindMacro(buf);
    if (macro) {
        macro->function(buf, remaining);
        return buf;
    }

    // than variables
    var = Cvar_FindVar(buf);
    if (var && !(var->flags & CVAR_PRIVATE))
        return var->string;

    // then keywords
    if (!strcmp(buf, "qt"))
        return strcpy(buf, "\"");

    if (!strcmp(buf, "sc"))
        return strcpy(buf, ";");

    return strcpy(buf, "");
}

/*
======================
Cmd_MacroExpandString
======================
*/
char *Cmd_MacroExpandString(const char *text, bool aliasHack)
{
    int         i, j, k, len, count, remaining;
    bool        inquote;
    char        *end, *scan, *start, *result;
    static char expanded[MAX_STRING_CHARS];
    char        buffer[MAX_STRING_CHARS];

    len = strlen(text);
    if (len >= MAX_STRING_CHARS) {
        Com_Printf("Line exceeded %i chars, discarded.\n", MAX_STRING_CHARS);
        return NULL;
    }

    scan = (char *)text;
    inquote = false;
    count = 0;

    for (i = 0; i < len; i++) {
        if (scan[i] == '"')
            inquote ^= 1;

        if (inquote)
            continue;    // don't expand inside quotes

        if (scan[i] != '$')
            continue;

        // copy off text into static buffer
        if (scan != expanded)
            scan = memcpy(expanded, text, len + 1);

        // scan out the complete macro
        start = scan + i + 1;

        if (*start == 0)
            break;    // end of string

        // allow $$ escape syntax
        if (*start == '$') {
            memmove(scan + i, start, len - i);
            len--;
            continue;
        }

        end = parse_macro(buffer, start);
        if (!buffer[0])
            continue;

        k = end - start + 1;
        remaining = MAX_STRING_CHARS - len + k;

        result = aliasHack ? expand_positional(buffer) : expand_normal(buffer, remaining);
        if (!result)
            continue;

        j = strlen(result);
        if (j >= remaining) {
            Com_Printf("Expanded line exceeded %i chars, discarded.\n", MAX_STRING_CHARS);
            return NULL;
        }

        if (++count == 100) {
            Com_Printf("Macro expansion loop, discarded.\n");
            return NULL;
        }

        memmove(scan + i + j, scan + i + k, len - i - k);
        memcpy(scan + i, result, j);

        // rescan after variable expansion, but not positional or macro expansion
        i += (aliasHack || result == buffer ? j : 0) - 1;
        len += j - k;

        scan[len] = 0;
    }

    if (inquote) {
        Com_Printf("Line has unmatched quote, discarded.\n");
        return NULL;
    }

    return scan;
}

/*
============
Cmd_TokenizeString

Parses the given string into command line tokens.
$Cvars will be expanded unless they are in a quoted token
============
*/
void Cmd_TokenizeString(const char *text, bool macroExpand)
{
    size_t  len;
    char    *data, *last, *dest;

// clear the args from the last string
    for (int i = 0; i < cmd_argc; i++) {
        cmd_argv[i] = NULL;
        cmd_offsets[i] = 0;
    }

    cmd_argc = 0;
    cmd_string[0] = 0;
    cmd_string_len = 0;
    cmd_optind = 1;
    cmd_optarg = cmd_optopt = cmd_null_string;

    if (!text[0]) {
        return;
    }

// macro expand the text
    if (macroExpand) {
        text = Cmd_MacroExpandString(text, false);
        if (!text) {
            return;
        }
    }

    len = strlen(text);
    if (len >= MAX_STRING_CHARS) {
        Com_Printf("Line exceeded %i chars, discarded.\n", MAX_STRING_CHARS);
        return;
    }

// copy off text
// use memmove because text may overlap with cmd_string
    memmove(cmd_string, text, len);
    cmd_string[len] = 0;

    dest = cmd_data;
    data = last = cmd_string;
    while (cmd_argc < MAX_STRING_TOKENS) {
// skip whitespace up to a /n
        /* Q2PRO-X 2026-05-02 — cast to unsigned char before comparing
         * against ' ' (0x20).  `char` is signed on x86_64 GCC, so any
         * high-bit byte (Cyrillic UTF-8 0xD0..0xD3 leading bytes,
         * CP1251 0xA8..0xFF, etc.) becomes a negative value which
         * compares <= ' ' and gets stripped as whitespace.  Result:
         * `/ВИД<TAB>` produced an empty Cmd_Argv(0), TAB completion
         * matched everything (1400+ items).  Same fix below for the
         * regular-token loop. */
        while ((unsigned char)*data <= ' ') {
            if (*data == 0) {
                goto end; // end of text
            }
            if (*data == '\n') {
                goto end; // a newline separates commands in the buffer
            }
            data++;
        }

// add new argument
        cmd_offsets[cmd_argc] = data - cmd_string;
        cmd_argv[cmd_argc] = dest;
        cmd_argc++;

// parse quoted string
        if (*data == '\"') {
            data++;
            while (*data != '\"') {
                if (*data == 0) {
                    last = data;
                    *dest = 0;
                    goto end; // end of data
                }
                *dest++ = *data++;
            }
            last = ++data;
            *dest++ = 0;
            continue;
        }

// parse reqular token
        while ((unsigned char)*data > ' ') {
            if (*data == '\"') {
                break;
            }
            *dest++ = *data++;
        }
        last = data;
        *dest++ = 0;
    }

end:
    *last = 0; // strip off any trailing whitespace
    cmd_string_len = last - cmd_string;
}

/*
============
Cmd_Find

Q2PRO-X 2026-05-02 — exact-first lookup with case-insensitive
fallback.  Canonical/lower-case input hits the fast hash path with
zero added cost; only mismatched-case input pays the O(n) walk.

Why not lowercase the input and re-hash: the fast path is the
overwhelming majority of dispatch calls (engine + game DLL +
canonical cfg lines).  Adding even a strncpy + tolower per call
would slow down the hot path without benefit.  Walking the full
list only when the exact lookup misses keeps zero-overhead in the
normal case.
============
*/
static cmd_function_t *Cmd_Find(const char *name)
{
    cmd_function_t *cmd;
    unsigned hash;

    hash = Com_HashString(name, CMD_HASH_SIZE);
    FOR_EACH_CMD_HASH(cmd, hash) {
        if (!strcmp(cmd->name, name)) {
            return cmd;
        }
    }

    /* Case-insensitive fallback — find any registered command whose
     * canonical name matches `name` ignoring case.  Returns the
     * canonical command object so callers / handlers see the
     * canonical spelling via `cmd->name` (used to normalise argv0
     * in Cmd_ExecuteCommand). */
    FOR_EACH_CMD(cmd) {
        if (!Q_stricmp(cmd->name, name)) {
            return cmd;
        }
    }

    return NULL;
}

static void Cmd_LinkCommand(cmd_function_t *cmd)
{
    cmd_function_t *cur;
    unsigned hash;

    FOR_EACH_CMD(cur)
        if (strcmp(cmd->name, cur->name) < 0)
            break;
    List_Append(&cur->listEntry, &cmd->listEntry);

    hash = Com_HashString(cmd->name, CMD_HASH_SIZE);
    List_Append(&cmd_hash[hash], &cmd->hashEntry);
}

static void Cmd_RegCommand(const cmdreg_t *reg)
{
    cmd_function_t *cmd;

// fail if the command is a variable name
    if (Cvar_Exists(reg->name, false)) {
        Com_WPrintf("%s: %s already defined as a cvar\n", __func__, reg->name);
        return;
    }

// fail if the command already exists
    cmd = Cmd_Find(reg->name);
    if (cmd) {
        if (cmd->function) {
            Com_WPrintf("%s: %s already defined\n", __func__, reg->name);
            return;
        }
        cmd->function = reg->function;
        cmd->completer = reg->completer;
        cmd_registry_generation++;
        return;
    }

    cmd = Cmd_Malloc(sizeof(*cmd));
    cmd->name = (char *)reg->name;
    cmd->function = reg->function;
    cmd->completer = reg->completer;

    Cmd_LinkCommand(cmd);
    cmd_registry_generation++;
}

unsigned Cmd_RegistryGeneration(void)
{
    return cmd_registry_generation;
}

/*
============
Cmd_AddCommand
============
*/
void Cmd_AddCommand(const char *name, xcommand_t function)
{
    cmdreg_t reg = { .name = name, .function = function };
    Cmd_RegCommand(&reg);
}

void Cmd_Register(const cmdreg_t *reg)
{
    for (; reg->name; reg++)
        Cmd_RegCommand(reg);
}

void Cmd_Deregister(const cmdreg_t *reg)
{
    for (; reg->name; reg++)
        Cmd_RemoveCommand(reg->name);
}

/*
============
Cmd_RemoveCommand
============
*/
void Cmd_RemoveCommand(const char *name)
{
    cmd_function_t *cmd;

    cmd = Cmd_Find(name);
    if (!cmd) {
        Com_DPrintf("%s: %s not added\n", __func__, name);
        return;
    }

    List_Remove(&cmd->listEntry);
    List_Remove(&cmd->hashEntry);
    Z_Free(cmd);
    cmd_registry_generation++;
}

/*
============
Cmd_Exists
============
*/
bool Cmd_Exists(const char *name)
{
    return Cmd_Find(name);
}

xcommand_t Cmd_FindFunction(const char *name)
{
    cmd_function_t *cmd = Cmd_Find(name);

    return cmd ? cmd->function : NULL;
}

xcompleter_t Cmd_FindCompleter(const char *name)
{
    cmd_function_t *cmd = Cmd_Find(name);

    return cmd ? cmd->completer : NULL;
}

void Cmd_Command_g(genctx_t *ctx)
{
    cmd_function_t *cmd;

    FOR_EACH_CMD(cmd) {
        if (COM_DEDICATED && !cmd->function)
            continue;
        Prompt_AddMatch(ctx, cmd->name);
    }
}

void Cmd_ForEach(void (*visit)(const char *name, void *opaque), void *opaque)
{
    cmd_function_t *cmd;
    FOR_EACH_CMD(cmd) visit(cmd->name, opaque);
}

static void cmd_execute_command_(cmdbuf_t *buf);

/* Q2PRO-X 1.6 Final HF1 (round 4): RCON into a listen server runs inside the
 * player's own client.  The server's RCON handler executes with its packet
 * redirect active (RD_PACKET = 2, used by nothing else), so that command - and
 * anything it queues (alias, binding, trigger, exec) - carries a remote
 * origin.  Recognised here so the server transport files, frozen by the
 * OpenTDM-X human-transport contract, stay byte-identical.  A dedicated
 * server keeps the stock behaviour for its operators. */
void Cmd_ExecuteCommand(cmdbuf_t *buf)
{
#if USE_CLIENT
    if (!COM_DEDICATED && Com_RedirectTarget() == 2 && buf->current_origin != CMD_ORIGIN_REMOTE) {
        cmd_origin_t was = buf->current_origin;
        buf->current_origin = CMD_ORIGIN_REMOTE;
        cmd_execute_command_(buf);
        buf->current_origin = was;
        return;
    }
#endif
    cmd_execute_command_(buf);
}

static void cmd_execute_command_(cmdbuf_t *buf)
{
    cmd_function_t  *cmd;
    cmdalias_t      *a;
    cvar_t          *v;
    char            *text;

    // execute the command line
    if (!cmd_argc) {
        return;         // no tokens
    }

    cmd_current = buf;

    /* Q2PRO-X 1.5 mod-config presets: a command that arrived through the
     * tagged preset segment is judged by the single deny/defer authority
     * BEFORE it can have any effect.  Commands from every other lineage —
     * console, menu, cl_cmdbuf, stufftext — are untouched. */
    if (Q2PROX_ModCfg_FilterCommand(buf))
        return;

    // check functions
    cmd = Cmd_Find(cmd_argv[0]);
    if (cmd) {
        /* Q2PRO-X 2026-05-02 — when Cmd_Find resolved via the
         * case-insensitive fallback, normalise argv0 to the
         * canonical command spelling before invoking the handler.
         * Some handlers compare `Cmd_Argv(0)` (e.g. seta / setu / sets
         * dispatch in cvar.c) and rely on lower-case canonical text;
         * passing through `SetA` / `SETA` would break the strcmp
         * branch.  In-place rewrite is safe because the canonical
         * name is the same length (case-only difference). */
        if (strcmp(cmd_argv[0], cmd->name) != 0
         && Q_stricmp(cmd_argv[0], cmd->name) == 0) {
            size_t n = strlen(cmd->name);
            memcpy(cmd_argv[0], cmd->name, n);
        }
        if (cmd->function) {
            cmd->function();
        } else if (!COM_DEDICATED && !CL_ForwardToServer()) {
            Com_Printf("Can't \"%s\", not connected\n", cmd_argv[0]);
        }
        return;
    }

    // check aliases
    a = Cmd_AliasFind(cmd_argv[0]);
    if (a) {
        if (buf->aliasCount >= ALIAS_LOOP_COUNT) {
            Com_WPrintf("Runaway alias loop\n");
            return;
        }
        text = Cmd_MacroExpandString(a->value, true);
        if (text) {
            buf->aliasCount++;
            /* HF1: a server's alias runs with the server's authority, also
             * when the player's key or the player's console expands it. */
            Cbuf_InsertTextFrom(buf, text, a->remote
                                ? cmd_origin_stricter_(cmd_executing_origin_(buf), CMD_ORIGIN_REMOTE)
                                : cmd_executing_origin_(buf));
        }
        return;
    }

    // check variables
    v = Cvar_FindVar(cmd_argv[0]);
    if (v) {
        Cvar_Command(v);
        return;
    }

    // send it as a server command if we are connected
    if (!CL_ForwardToServer()) {
        Com_Printf("Unknown command \"%s\"\n", cmd_argv[0]);
    }
}

/*
============
Cmd_ExecuteString

A complete command line has been parsed, so try to execute it
============
*/
// +dropw weapon rewrite table (narrow whitelist).
#if USE_CLIENT
extern bool CL_IsDropwActive(void);

typedef struct {
    const char *weapon;
    const char *ammo;
} dropw_entry_t;

static const dropw_entry_t s_dropw_weapons[] = {
    { "Blaster",          NULL },
    { "Shotgun",          "shells" },
    { "Super Shotgun",    "shells" },
    { "Machinegun",       "bullets" },
    { "Chaingun",         "bullets" },
    { "Grenades",         "grenades" },
    { "Grenade Launcher", "grenades" },
    { "Rocket Launcher",  "rockets" },
    { "HyperBlaster",     "cells" },
    { "Railgun",          "slugs" },
    { "BFG10K",           "cells" },
    { NULL, NULL }
};
#endif

void Cmd_ExecuteString(cmdbuf_t *buf, const char *text)
{
#if USE_CLIENT
    // +dropw modifier: rewrite "use <weapon>" → "drop <weapon>" + optional ammo drop.
    if (CL_IsDropwActive() && !Q_strncasecmp(text, "use ", 4)) {
        const char *item = text + 4;
        while (*item == ' ') item++;
        for (const dropw_entry_t *e = s_dropw_weapons; e->weapon; e++) {
            if (!Q_stricmp(item, e->weapon)) {
                char rewrite[128];
                Q_snprintf(rewrite, sizeof(rewrite), "drop %s", e->weapon);
                Cmd_TokenizeString(rewrite, true);
                Cmd_ExecuteCommand(buf);
                if (e->ammo) {
                    Q_snprintf(rewrite, sizeof(rewrite), "drop %s", e->ammo);
                    Cmd_TokenizeString(rewrite, true);
                    Cmd_ExecuteCommand(buf);
                }
                return;
            }
        }
        // Not a known weapon — fall through to normal execution.
    }
#endif
    Cmd_TokenizeString(text, true);
    Cmd_ExecuteCommand(buf);
}

static int cmd_execute_file_from_(cmdbuf_t *dst, const char *path, unsigned flags, cmd_origin_t origin);

/* HF1: the origin of the file `exec` is loading right now.  Only Cmd_Exec_f
 * sets it, around its own calls, so every other caller (the player's configs,
 * mod-config presets) keeps CONFIG. */
static cmd_origin_t cmd_exec_file_origin_ = CMD_ORIGIN_CONFIG;

int Cmd_ExecuteFileInto(cmdbuf_t *dst, const char *path, unsigned flags)
{
    return cmd_execute_file_from_(dst, path, flags, cmd_exec_file_origin_);
}

static int cmd_execute_file_from_(cmdbuf_t *dst, const char *path, unsigned flags, cmd_origin_t origin)
{
    char *f;
    int len, ret;
    cmdbuf_t *buf;

    len = FS_LoadFileEx(path, (void **)&f, flags, TAG_FILESYSTEM);
    if (!f) {
        return len;
    }

    // check for binary file
    if (memchr(f, 0, len)) {
        ret = Q_ERR_INVALID_FORMAT;
        goto finish;
    }

    // sanity check file size after stripping off comments
    len = COM_Compress(f);
    if (len >= CMD_BUFFER_SIZE) {
        ret = Q_ERR(EFBIG);
        goto finish;
    }

    /* Q2PRO-X 1.5: the caller names the destination, so a nested `exec`
     * inside a mod-config preset lands back in the SAME tagged segment and
     * inherits its provenance and its `wait`.  Passing NULL keeps the stock
     * behaviour of always using the main buffer. */
    buf = dst ? dst : &cmd_buffer;

    // check for exec loop
    if (buf->aliasCount >= ALIAS_LOOP_COUNT) {
        ret = Q_ERR_INFINITE_LOOP;
        goto finish;
    }

    // check for overflow
    if (len >= buf->maxsize - buf->cursize) {
        ret = Q_ERR_STRING_TRUNCATED;
        goto finish;
    }

    // everything ok, execute it
    Com_Printf("Execing %s\n", path);

    buf->aliasCount++;
    /* CONFIG origin is attached to the inserted bytes.  There is no marker
     * inside the text, so nothing the file contains can disown it.  An `exec`
     * a server asked for keeps the server's REMOTE origin (HF1). */
    Cbuf_InsertTextFrom(buf, f, origin);

    ret = Q_ERR_SUCCESS;

finish:
    FS_FreeFile(f);
    return ret;
}

int Cmd_ExecuteFile(const char *path, unsigned flags)
{
    return Cmd_ExecuteFileInto(&cmd_buffer, path, flags);
}

/*
===============
Cmd_Exec_f
===============
*/
static void Cmd_Exec_f(void)
{
    char    buffer[MAX_QPATH];
    int     ret;

    if (Cmd_Argc() != 2) {
        Com_Printf("%s <filename> : execute a script file\n", Cmd_Argv(0));
        return;
    }

    if (FS_NormalizePathBuffer(buffer, Cmd_Argv(1), sizeof(buffer)) >= sizeof(buffer)) {
        ret = Q_ERR(ENAMETOOLONG);
        goto fail;
    }

#if USE_CLIENT
    /* Q2PRO-X 1.5 AVFX Surface Volumes — the SHIPPED preset route.  Shipped
     * visual presets are plain `exec` targets, so there is no typed loader to
     * hook; hand the file TEXT to the Volumes module before execution and let
     * it read only its own `// q2sv ...` comments.  Nothing from the text
     * reaches command execution through this path, and the cost is a prefix
     * test plus one bounded read for exactly one owned directory. */
    if (!strncmp(buffer, "q2pro-x/visual_presets/", 23)) {
        void *preset_text = NULL;
        int preset_len = FS_LoadFile(buffer, &preset_text);
        if (preset_len > 0 && preset_text) {
            /* BOTH surface families' dataset references, staged as ONE
             * transaction by the AVFX preset owner (ADR 2026-08-13). */
            extern void CL_AVFX_NoteShippedPresetText(const char *path,
                                                      const char *text);
            CL_AVFX_NoteShippedPresetText(buffer, (const char *)preset_text);
        }
        if (preset_text)
            FS_FreeFile(preset_text);
    }
#endif

    /* A nested exec from inside a preset must stay in the preset's segment.
     * HF1: the file runs as CONFIG, or as REMOTE when a server's text (also a
     * stored alias, trigger or binding of a server) asked for it. */
    cmd_exec_file_origin_ = Cmd_FromRemote() ? CMD_ORIGIN_REMOTE : CMD_ORIGIN_CONFIG;
    ret = Cmd_ExecuteFileInto(Q2PROX_ModCfg_ExecTargetBuffer(), buffer, 0);

    // try with .cfg extension
    if (ret == Q_ERR(ENOENT) && COM_CompareExtension(buffer, ".cfg") && strlen(buffer) < sizeof(buffer) - 4) {
        strcat(buffer, ".cfg");
        ret = Cmd_ExecuteFileInto(Q2PROX_ModCfg_ExecTargetBuffer(), buffer, 0);
    }
    cmd_exec_file_origin_ = CMD_ORIGIN_CONFIG;

fail:
    if (ret) {
        Com_Printf("Couldn't exec %s: %s\n", buffer, Q_ErrorString(ret));
    }
}

void Cmd_Config_g(genctx_t *ctx)
{
    FS_File_g(NULL, ".cfg", FS_SEARCH_RECURSIVE | FS_SEARCH_STRIPEXT, ctx);
}

static void Cmd_Exec_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Cmd_Config_g(ctx);
    }
}

/*
===============
Cmd_Echo_f

Just prints the rest of the line to the console
===============
*/
static void Cmd_Echo_f(void)
{
    const char *text = Cmd_Args();

#if USE_CLIENT
    /* Custom AVFX preset names are owned by inputField_t and therefore stored
     * as single-byte CP1251.  Their saved CFG echo predates the console's
     * UTF-8-at-print boundary: passing those bytes directly to Con_Print makes
     * them legacy Quake high-bit glyphs and produces mojibake.  Keep this
     * compatibility conversion narrowly bound to the unique preset prefix so
     * stock echo (including intentional legacy high-bit text) is untouched.
     * This also fixes already saved presets in every custom scope without
     * rewriting the user's files. */
    static const char avfx_preset_prefix[] = "Q2PRO-X AVFX preset: ";
    if (!strncmp(text, avfx_preset_prefix,
                 sizeof(avfx_preset_prefix) - 1)
     && Q2PROX_HasCyrillic(text + sizeof(avfx_preset_prefix) - 1)) {
        char utf8[MAX_STRING_CHARS * 3 + 1];
        Q2PROX_Cp1251ToUtf8(text, utf8, sizeof(utf8));
        Com_Printf("%s\n", utf8);
        return;
    }
#endif

    Com_Printf("%s\n", text);
}

static const cmd_option_t o_echo[] = {
    { "h", "help", "display this message" },
    { "e", "escapes", "enable interpretation of backslash escapes" },
    { "c:color", "color", "print text in this color" },
    { "l:level", "level", "print text at this message level" },
    { "n", "no-newline", "do not output the trailing newline" },
    { NULL }
};

static void Cmd_EchoEx_c(genctx_t *ctx, int argnum)
{
    Cmd_Option_c(o_echo, NULL, ctx, argnum);
}

static char *unescape_string(char *dst, const char *src)
{
    int c1, c2;
    char *p = dst;

    while (*src) {
        if (src[0] == '\\' && src[1]) {
            switch (src[1]) {
            case 'a': *p++ = '\a'; break;
            case 'b': *p++ = '\b'; break;
            case 't': *p++ = '\t'; break;
            case 'n': *p++ = '\n'; break;
            case 'v': *p++ = '\v'; break;
            case 'f': *p++ = '\f'; break;
            case 'r': *p++ = '\r'; break;
            case '\\': *p++ = '\\'; break;
            case 'x':
                if ((c1 = Q_charhex(src[2])) == -1) {
                    break;
                }
                if ((c2 = Q_charhex(src[3])) == -1) {
                    break;
                }
                *p++ = (c1 << 4) | c2;
                src += 2;
                break;
            default:
                if (src[1] >= '0' && src[1] <= '7') {
                    *p++ = strtoul(&src[1], (char **)&src, 8);
                    src -= 2;
                } else {
                    *p++ = src[1];
                }
                break;
            }
            src += 2;
        } else {
            *p++ = *src++;
        }
    }
    *p = 0;

    return dst;
}

static void Cmd_EchoEx_f(void)
{
    char buffer[MAX_STRING_CHARS], *s;
    bool escapes = false;
    print_type_t level = PRINT_ALL;
    color_index_t color = COLOR_NONE;
    const char *newline = "\n";
    int c;

    while ((c = Cmd_ParseOptions(o_echo)) != -1) {
        switch (c) {
        case 'h':
            Cmd_PrintUsage(o_echo, "[text]");
            Com_Printf("Print a line of text into the console.\n");
            Cmd_PrintHelp(o_echo);
            return;
        case 'e':
            escapes = true;
            break;
        case 'c':
            color = Com_ParseColor(cmd_optarg);
            break;
        case 'l':
            switch (Q_tolower(*cmd_optarg)) {
            case 'a': level = PRINT_ALL;       break;
            case 't': level = PRINT_TALK;      break;
            case 'd': level = PRINT_DEVELOPER; break;
            case 'w': level = PRINT_WARNING;   break;
            case 'e': level = PRINT_ERROR;     break;
            case 'n': level = PRINT_NOTICE;    break;
            default:
                Com_Printf("Bad print level: %s\n", cmd_optarg);
                return;
            }
            break;
        case 'n':
            newline = "";
            break;
        default:
            return;
        }
    }

    s = COM_StripQuotes(Cmd_RawArgsFrom(cmd_optind));
    if (escapes) {
        s = unescape_string(buffer, s);
    }

    Com_SetColor(color);
    Com_LPrintf(level, "%s%s", s, newline);
    Com_SetColor(COLOR_NONE);
}

/*
============
Cmd_List_f
============
*/
static void Cmd_List_f(void)
{
    cmd_function_t  *cmd;
    int             i, total;
    char            *filter = NULL;

    if (cmd_argc > 1) {
        filter = cmd_argv[1];
    }

    i = total = 0;
    FOR_EACH_CMD(cmd) {
        total++;
        if (COM_DEDICATED && !cmd->function) {
            continue;
        }
        if (filter && !Com_WildCmp(filter, cmd->name)) {
            continue;
        }
        Com_Printf("%s\n", cmd->name);
        i++;
    }
    Com_Printf("%i of %i commands\n", i, total);
}

/*
============
Cmd_MacroList_f
============
*/
static void Cmd_MacroList_f(void)
{
    cmd_macro_t     *macro;
    int             i, total;
    char            *filter = NULL;
    char            buffer[MAX_QPATH];

    if (cmd_argc > 1) {
        filter = cmd_argv[1];
    }

    i = 0;
    for (macro = cmd_macros, total = 0; macro; macro = macro->next, total++) {
        if (filter && !Com_WildCmp(filter, macro->name)) {
            continue;
        }
        macro->function(buffer, sizeof(buffer));
        Com_Printf("%-16s %s\n", macro->name, buffer);
        i++;
    }
    Com_Printf("%i of %i macros\n", i, total);
}

static void Cmd_Text_f(void)
{
    Cbuf_InsertText(cmd_current, Cmd_Args());
}

static void Cmd_Complete_f(void)
{
    cmd_function_t *cmd;
    char *name;
    size_t len;

    if (COM_DEDICATED)
        return;

    if (cmd_argc < 2) {
        Com_Printf("Usage: %s <command>", cmd_argv[0]);
        return;
    }

    name = cmd_argv[1];

// fail if the command is a variable name
    if (Cvar_Exists(name, true)) {
        Com_Printf("%s is already defined as a cvar\n", name);
        return;
    }

// fail if the command already exists
    cmd = Cmd_Find(name);
    if (cmd) {
        //Com_Printf("%s is already defined\n", name);
        return;
    }

    len = strlen(name) + 1;
    cmd = Cmd_Malloc(sizeof(*cmd) + len);
    cmd->name = (char *)(cmd + 1);
    memcpy(cmd->name, name, len);
    cmd->function = NULL;
    cmd->completer = NULL;

    Cmd_LinkCommand(cmd);
}

static const cmdreg_t c_cmd[] = {
    { "cmdlist", Cmd_List_f },
    { "macrolist", Cmd_MacroList_f },
    { "exec", Cmd_Exec_f, Cmd_Exec_c },
    { "echo", Cmd_Echo_f },
    { "_echo", Cmd_EchoEx_f, Cmd_EchoEx_c },
    { "alias", Cmd_Alias_f, Cmd_Alias_c },
    { "unalias", Cmd_UnAlias_f, Cmd_UnAlias_c },
    { "wait", Cmd_Wait_f },
    { "text", Cmd_Text_f },
    { "complete", Cmd_Complete_f },
    { "trigger", Cmd_Trigger_f },
    { "untrigger", Cmd_UnTrigger_f },
    { "if", Cmd_If_f },

    { NULL }
};

/*
============
Cmd_Init
============
*/
void Cmd_Init(void)
{
    int i;

    List_Init(&cmd_functions);
    for (i = 0; i < CMD_HASH_SIZE; i++) {
        List_Init(&cmd_hash[i]);
    }

    List_Init(&cmd_alias);
    for (i = 0; i < ALIAS_HASH_SIZE; i++) {
        List_Init(&cmd_aliasHash[i]);
    }

    List_Init(&cmd_triggers);

    Cmd_Register(c_cmd);
}
