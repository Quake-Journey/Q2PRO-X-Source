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

#pragma once

#include "common/cmd.h"

/*
cvar_t variables are used to hold scalar or string variables that can be
changed or displayed at the console or prog code as well as accessed directly
in C code.

The user can access cvars from the console in three ways:
r_draworder            prints the current value
r_draworder 0        sets the current value to 0
set r_draworder 0    as above, but creates the cvar if not present
Cvars are restricted from having the same names as commands to keep this
interface from being ambiguous.
*/

#define CVAR_CHEAT          BIT(5)      // can't be changed when connected
#define CVAR_PRIVATE        BIT(6)      // never macro expanded or saved to config
#define CVAR_ROM            BIT(7)      // can't be changed even from cmdline
#define CVAR_MODIFIED       BIT(8)      // modified by user
#define CVAR_CUSTOM         BIT(9)      // created by user
#define CVAR_WEAK           BIT(10)     // doesn't have value
#define CVAR_GAME           BIT(11)     // created by game library
#define CVAR_NOARCHIVE      BIT(12)     // never saved to config
#define CVAR_FILES          BIT(13)     // r_reload when changed
#define CVAR_REFRESH        BIT(14)     // vid_restart when changed
#define CVAR_SOUND          BIT(15)     // snd_restart when changed
#define CVAR_Q2PROXCFG_GLOBAL BIT(16)   // Q2PRO-X global: saved to baseq2/q2pro-x/q2pro-x.cfg
#define CVAR_Q2PROXCFG_LOCAL  BIT(17)   // Q2PRO-X mod-local: saved to <gamedir>/q2pro-x/q2pro-x.cfg
#define CVAR_Q2PROXCFG      (CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL) // umbrella mask
/* Q2PRO-X 2026-08-09 (PO, project-wide): a classified diagnostic/instrumentation
 * cvar lives for THIS PROCESS only.  It may be set from the command line, a
 * direct local console/keybinding, or the menu; a cfg file can never load it,
 * and no writer may serialize it — not even as an explicit `0`.  The exact-name
 * registry is `src/common/q2prox_session_only.c`; do not infer this flag from
 * a name prefix. */
#define CVAR_SESSION_ONLY   BIT(18)     // current process only; never loaded from or written to a cfg

#define CVAR_INFOMASK       (CVAR_USERINFO | CVAR_SERVERINFO)
#define CVAR_MODIFYMASK     (CVAR_INFOMASK | CVAR_FILES | CVAR_REFRESH | CVAR_SOUND)
#define CVAR_NOARCHIVEMASK  (CVAR_NOSET | CVAR_CHEAT | CVAR_PRIVATE | CVAR_ROM | CVAR_NOARCHIVE | CVAR_SESSION_ONLY)
#define CVAR_EXTENDED_MASK  (~MASK(5))

extern cvar_t   *cvar_vars;
unsigned Cvar_RegistryGeneration(void);
extern int      cvar_modified;

void Cvar_Init(void);

void Cvar_Variable_g(genctx_t *ctx);
void Cvar_Default_g(genctx_t *ctx);
// attempts to match a partial variable name for command line completion
// returns NULL if nothing fits

int Cvar_CountLatchedVars(void);
void Cvar_GetLatchedVars(void);
// any CVAR_LATCHED variables that have been set will now take effect

void Cvar_FixCheats(void);
// resets all cheating cvars to default

void Cvar_Command(cvar_t *v);
// called by Cmd_ExecuteString when Cmd_Argv(0) doesn't match a known
// command.  Returns true if the command was a variable reference that
// was handled. (print or change)

/* Q2PRO-X 1.52 — generated legacy maintenance and an explicit user export
 * are no longer the same filtering decision (TZ section 12).  The generated
 * `q2config.cfg` must stop owning cvars a migrated scope now owns, while
 * `writeconfig` must still be able to export the COMPLETE current
 * configuration, managed cvars included. */
typedef enum {
    CVAR_WRITE_GENERATED_LEGACY,  /* q2config.cfg: skip Q2PRO-X-owned cvars */
    CVAR_WRITE_USER_EXPORT        /* writeconfig: export everything asked   */
} cvar_write_intent_t;

void Cvar_WriteVariables(qhandle_t f, int mask, bool modified,
                         cvar_write_intent_t intent);
// appends lines containing "set variable value" for all variables
// with matching flags

void Cvar_WriteQ2proxVariables(qhandle_t f, int scope_mask);
// appends lines containing "set variable value" for all variables
// matching the given Q2PROXCFG scope mask (GLOBAL, LOCAL, or both)

// Scope-aware loading context for Q2PRO-X config files.
// BASE_LOCAL, MOD, and DEMO_VISUAL all reject global-scoped cvars
// (local-only scopes).  Legacy Q2PROX_LOAD_BASE still accepts
// GLOBAL + LOCAL so old installs whose `baseq2/q2pro-x/q2pro-x.cfg`
// still carries the pre-split LOCAL-fallback block can migrate
// values forward on first load.
#define Q2PROX_LOAD_NONE         0   // normal operation, no restrictions
#define Q2PROX_LOAD_BASE         1   // loading base q2pro-x.cfg: accept GLOBAL + LOCAL (legacy import)
#define Q2PROX_LOAD_MOD          2   // loading mod q2pro-x.cfg: accept only LOCAL
#define Q2PROX_LOAD_DEMO_VISUAL  3   // loading demo_visual/q2pro-x.demo.cfg: accept only LOCAL
#define Q2PROX_LOAD_BASE_LOCAL   4   // loading base-local q2pro-x.local.cfg: accept only LOCAL

extern int q2prox_load_scope;
extern const char *q2prox_load_path;  // current cfg file path being loaded
void Cvar_SetQ2proxLoadScope(int scope, const char *path);

size_t Cvar_BitInfo(char *info, int bit);

cvar_t *Cvar_FindVar(const char *var_name);
xgenerator_t Cvar_FindGenerator(const char *var_name);
bool Cvar_Exists(const char *name, bool weak);

cvar_t *Cvar_Get(const char *var_name, const char *value, int flags);
// creates the variable if it doesn't exist, or returns the existing one
// if it exists, the value will not be changed, but flags will be ORed in
// that allows variables to be unarchived without needing bitflags

cvar_t *Cvar_WeakGet(const char *var_name);
// creates weak variable without value

/* Q2PRO-X 1.6 Final HF1: a read-only variable whose only source is
 * `+set <name> <value>` on the process command line (Com_CommandLineSetValue).
 * No config, console, menu, alias, binding or server can set it. */
cvar_t *Cvar_GetCommandLineOnly(const char *var_name, const char *value, int flags);

/* Q2PRO-X 1.6 Final HF1: true when the command text held by `var`
 * (cl_beginmapcmd, cl_changemapcmd, cl_disconnectcmd, nextserver,
 * sv_changemapcmd) was last set by a game server or RCON. */
bool Cvar_TextFromRemote(const cvar_t *var);
/* Round 4: one of those five command-text names. */
bool Cvar_IsCommandTextName(const char *name);
/* Round 5: a setting only the player decides (cl_boosty_link); a server's
 * text and the listen server's game module never change it. */
bool Cvar_PlayerOnlyName(const char *name);
/* Round 4: on disconnect, every command-text cvar a server set gets the
 * player's own value back. */
void Cvar_RestoreRemoteCommandText(void);

void Cvar_SetByVar(cvar_t *var, const char *value, from_t from);
// set by cvar pointer

cvar_t *Cvar_SetEx(const char *var_name, const char *value, from_t from);
// will create the variable if it doesn't exist
cvar_t *Cvar_Set(const char *var_name, const char *value);
// will set the variable even if NOSET or LATCH
cvar_t *Cvar_UserSet(const char *var_name, const char *value);
cvar_t *Cvar_FullSet(const char *var_name, const char *value,
                     int flags, from_t from);

#define Cvar_Reset(x) \
    Cvar_SetByVar(x, (x)->default_string, FROM_CODE)

void Cvar_SetValue(cvar_t *var, float value, from_t from);
void Cvar_SetInteger(cvar_t *var, int value, from_t from);
//void Cvar_SetHex(cvar_t *var, int value, from_t from);
// expands value to a string and calls Cvar_Set

int Cvar_ClampInteger(cvar_t *var, int min, int max);
float Cvar_ClampValue(cvar_t *var, float min, float max);

float Cvar_VariableValue(const char *var_name);
int Cvar_VariableInteger(const char *var_name);
// returns 0 if not defined or non numeric

const char *Cvar_VariableString(const char *var_name);
// returns an empty string if not defined

#define Cvar_VariableStringBuffer(name, buffer, size) \
    Q_strlcpy(buffer, Cvar_VariableString(name), size)

void Cvar_Set_f(void);
