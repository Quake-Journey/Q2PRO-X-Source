/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#pragma once

/*
 * Q2PRO-X 1.5 — native console-command catalog.
 *
 * The Cvar Browser's Commands tab used to walk exactly one provider: the
 * slash quick-command table in `src/client/ru_input.c`.  That table is a
 * NAVIGATION concept — `/видео` opens the video menu — and it has never
 * enumerated the engine's own registered console commands.  So a real,
 * documented, everyday command like `writeconfig` simply could not be
 * found in the Browser, and neither could `bind`, `exec`, `condump` or
 * `screenshot`.  The gap is structural, not a missing translation.
 *
 * This is the SECOND provider.  It is deliberately a curated catalog and
 * not "everything Cmd_Exists() says yes to": the registry also holds 44
 * `+x`/`-x` bind halves, in-binary fixtures, menu callbacks, mod/game-DLL
 * forwards and dedicated-server commands, none of which are things a
 * player types.  Every row here names a real registration, and
 * `Q2PX_CmdCatalog_Available()` re-resolves that name against the LIVE
 * registry, so a row whose feature was compiled out or torn down shows as
 * unavailable rather than as a lie.
 *
 * The Browser action for every native row is PREFILL_CONSOLE: selecting a
 * catalog row opens the console with `<name> ` typed in and NEVER runs the
 * handler.  These commands take arguments, write files, drop connections
 * and quit the game; a catalog is for reading and starting a command, not
 * for firing it on a keypress.
 */

#include "shared/shared.h"

typedef enum {
    Q2PX_CMDCAT_GROUP_CONFIG = 0,       /* cvars, aliases, scripts, export  */
    Q2PX_CMDCAT_GROUP_KEYS_CONSOLE,     /* binds and the console itself     */
    Q2PX_CMDCAT_GROUP_FILES,            /* search path and file discovery   */
    Q2PX_CMDCAT_GROUP_DEMOS_CAPTURE,    /* demos and screenshots            */
    Q2PX_CMDCAT_GROUP_CONNECTION,       /* servers and connection state     */
    Q2PX_CMDCAT_GROUP_AV,               /* video, sound, asset lists        */
    Q2PX_CMDCAT_GROUP_CHAT,             /* talking to and muting players    */
    Q2PX_CMDCAT_GROUP_APPLICATION,      /* the process itself               */
    /* Q2PRO-X 2026-10-03 reference rows (src/common/q2prox_cmd_reference.inc) */
    Q2PX_CMDCAT_GROUP_VISUALS,          /* AVFX, presets, particles, render */
    Q2PX_CMDCAT_GROUP_GAME_HUD,         /* game, HUD, item timers, stats    */
    Q2PX_CMDCAT_GROUP_MUSIC_VOICE,      /* music and voice chat             */
    Q2PX_CMDCAT_GROUP_NETWORK_TOOLS,    /* network tools, server browser    */
    Q2PX_CMDCAT_GROUP_MENUS,            /* menus, browsers and editors      */
    Q2PX_CMDCAT_GROUP_LOCAL_SERVER,     /* local server and game commands   */
    Q2PX_CMDCAT_GROUP_BOTS,             /* OpenTDM-X bots                   */
    Q2PX_CMDCAT_GROUP_RUNTIME,          /* other live registrations         */
    Q2PX_CMDCAT_GROUP_COUNT,
} q2px_cmdcat_group_t;

/* Honest side-effect badge.  Shown in the list next to the name and in the
 * detail card, so nobody learns what `unbindall` or `quit` does by trying
 * it. */
typedef enum {
    Q2PX_CMDCAT_RISK_INFO = 0,          /* prints something, changes nothing */
    Q2PX_CMDCAT_RISK_SESSION,           /* changes the running session       */
    Q2PX_CMDCAT_RISK_WRITES_FILE,       /* creates or overwrites a file      */
    Q2PX_CMDCAT_RISK_DESTRUCTIVE,       /* discards state / resets / quits   */
    Q2PX_CMDCAT_RISK_NETWORK,           /* talks to a remote host            */
    Q2PX_CMDCAT_RISK_UNSPECIFIED,       /* live command without risk metadata */
    Q2PX_CMDCAT_RISK_COUNT,
} q2px_cmdcat_risk_t;

/* One value today, and that is the point: a native row is never dispatched
 * from the Browser.  The field exists so the contract can assert it and so
 * a future action kind cannot be added by accident. */
typedef enum {
    Q2PX_CMDCAT_ACTION_PREFILL_CONSOLE = 0,
} q2px_cmdcat_action_t;

typedef struct {
    const char              *id;        /* stable id, unique across catalog */
    const char              *name;      /* canonical registered command     */
    q2px_cmdcat_group_t     group;
    q2px_cmdcat_risk_t      risk;
    q2px_cmdcat_action_t    action;
    const char              *en_title;
    const char              *ru_title;  /* UTF-8 */
    const char              *en_desc;
    const char              *ru_desc;   /* UTF-8 */
    const char              *syntax;    /* canonical usage line             */
    const char              *example;   /* one concrete invocation, or ""   */
    const char              *variants;  /* sibling command names, or ""     */
    const char              *en_options;/* option list, or ""               */
    const char              *ru_options;/* option list UTF-8, or ""         */
} q2px_cmdcat_entry_t;

int Q2PX_CmdCatalog_Count(void);

/* Q2PRO-X 2026-10-03 (PO: every console command has a Russian/English hint).
 * The bilingual hint for any registered command name: the curated row, then
 * the generated reference row (player-typed commands, also listed by the
 * Browser through Count/Get), then the internal hint row (bind halves,
 * fixtures, menu callbacks: console and menu hint only).  `ru` picks the
 * Russian text.  False when the name has no row. */
bool Q2PX_CmdCatalog_Describe(const char *name, bool ru,
                              const char **desc, const char **usage);
const q2px_cmdcat_entry_t *Q2PX_CmdCatalog_Get(int index);

/* True iff this row's canonical name is registered in the live command
 * registry right now.  Rows for optional/compiled-out features answer
 * false instead of disappearing from the catalog. */
bool Q2PX_CmdCatalog_Available(const q2px_cmdcat_entry_t *e);

/* Bumped by every command registration and deregistration.  A consumer
 * that caches a built view (the Browser does) stores this value and
 * rebuilds when it changes, so `vid_restart`, a renderer teardown or a
 * mod adding commands can never leave a stale list on screen. */
unsigned Q2PX_CmdCatalog_Generation(void);

const char *Q2PX_CmdCatalog_GroupNameEN(q2px_cmdcat_group_t g);
const char *Q2PX_CmdCatalog_GroupNameRU(q2px_cmdcat_group_t g);
const char *Q2PX_CmdCatalog_RiskNameEN(q2px_cmdcat_risk_t r);
const char *Q2PX_CmdCatalog_RiskNameRU(q2px_cmdcat_risk_t r);
