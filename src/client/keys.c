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

#include "client.h"
#include "arena_hud.h"
#include "mod_ui.h"
#include "client/q2prox_legacy_migration.h"
#include "network_god.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_volumes.h"
#include "server/server.h"        /* MVD_IsDemoPlaying — ESC putaway gate */
#include "modhelp.h"
#include "serverbrowser.h"
#include "cvar_browser.h"
#include "demo_browser.h"
#include "game_stats_overlay.h"
#include "demo_player_overlay.h"
#include "online_music.h"
#include "scr_oled.h"
#include "laghax.h"
#include "opentdm_team_hud.h"
#include "perf_budget_hud.h"
#include "console_translate_overlay.h"

static keywaitcb_t  key_wait_cb;
static void         *key_wait_arg;

static char     *keybindings[256];

/* Q2PRO-X 1.6 Final HF1 (Fable review round 2): a binding a game server or
 * RCON made (directly or through its own alias) runs with remote origin when
 * the player presses the key, and is never persisted: the player's saved
 * binding comes back next session.  `key_bind_remote_` is the authority of
 * the bind/unbind command being executed. */
static bool     keybinding_remote[256];     // live binding was set or cleared by a server
static char     *keybinding_player[256];    // the player's binding before that (written instead)
static bool     key_bind_remote_;

// bitmap of keys not passed to interpreter while in console
static byte     consolekeys[256 / 8];

// key to map to if shift held down in console
static byte     keyshift[256];

// key down status: if > 1, it is auto-repeating
static byte     keydown[256];

// number of keys down for BUTTON_ANY
static int      anykeydown;

// bitmap for generating button up commands
static byte     buttondown[256 / 8];

static bool     key_overstrike;

typedef struct {
    const char  *name;
    int         keynum;
} keyname_t;

#define K(x) { #x, K_##x }

static const keyname_t keynames[] = {
    K(BACKSPACE),
    K(TAB),
    K(ENTER),
    K(PAUSE),
    K(ESCAPE),
    K(SPACE),

    K(UPARROW),
    K(DOWNARROW),
    K(LEFTARROW),
    K(RIGHTARROW),

    K(ALT),
    K(LALT),
    K(RALT),
    K(CTRL),
    K(LCTRL),
    K(RCTRL),
    K(SHIFT),
    K(LSHIFT),
    K(RSHIFT),

    K(F1),
    K(F2),
    K(F3),
    K(F4),
    K(F5),
    K(F6),
    K(F7),
    K(F8),
    K(F9),
    K(F10),
    K(F11),
    K(F12),

    K(INS),
    K(DEL),
    K(PGDN),
    K(PGUP),
    K(HOME),
    K(END),

    K(102ND),

    K(NUMLOCK),
    K(CAPSLOCK),
    K(SCROLLOCK),
    K(LWINKEY),
    K(RWINKEY),
    K(MENU),
    K(PRINTSCREEN),

    K(KP_HOME),
    K(KP_UPARROW),
    K(KP_PGUP),
    K(KP_LEFTARROW),
    K(KP_5),
    K(KP_RIGHTARROW),
    K(KP_END),
    K(KP_DOWNARROW),
    K(KP_PGDN),
    K(KP_ENTER),
    K(KP_INS),
    K(KP_DEL),
    K(KP_SLASH),
    K(KP_MINUS),
    K(KP_PLUS),
    K(KP_MULTIPLY),

    K(MOUSE1),
    K(MOUSE2),
    K(MOUSE3),
    K(MOUSE4),
    K(MOUSE5),
    K(MOUSE6),
    K(MOUSE7),
    K(MOUSE8),

    K(MWHEELUP),
    K(MWHEELDOWN),
    K(MWHEELRIGHT),
    K(MWHEELLEFT),

    {"SEMICOLON", ';'}, // because a raw semicolon separates commands

    {NULL, 0}
};

#undef K

//============================================================================

/*
===================
Key_GetOverstrikeMode
===================
*/
bool Key_GetOverstrikeMode(void)
{
    return key_overstrike;
}

/*
===================
Key_SetOverstrikeMode
===================
*/
void Key_SetOverstrikeMode(bool overstrike)
{
    key_overstrike = overstrike;
}

/*
===================
Key_GetDest
===================
*/
keydest_t Key_GetDest(void)
{
    return cls.key_dest;
}

/*
===================
Key_SetDest
===================
*/
void Key_SetDest(keydest_t dest)
{
    int diff;

// if not connected, console or menu should be up
    if (cls.state < ca_active && !(dest & (KEY_MENU | KEY_CONSOLE))) {
        dest |= KEY_CONSOLE;
    }

    diff = cls.key_dest ^ dest;
    cls.key_dest = dest;

// activate or deactivate mouse
    if (diff & (KEY_CONSOLE | KEY_MENU)) {
        IN_Activate();
        CL_CheckForPause();
    }

    /* Q2PRO-X 1.5 Drawing: this IS the top-level input-priority change.  The
     * editor owns the mouse while it is up, so every console/menu/chat
     * transition has to flush its queued motion and release its held buttons
     * and toolbox latches here — otherwise a stroke or a slider drag survives
     * behind another overlay. */
    if (diff & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
        CL_AvfxSurfaceDrawing_InputBarrier("key destination change");
    if (diff & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
        CL_AvfxSurfaceVolumes_InputBarrier("key destination change");

    if (dest == KEY_GAME) {
        anykeydown = 0;
    }
}

/*
===================
Key_IsDown

Returns key down status: if > 1, it is auto-repeating
===================
*/
int Key_IsDown(int key)
{
    if (key < 0 || key > 255) {
        return 0;
    }

    return keydown[key];
}

/*
===================
Key_AnyKeyDown

Returns total number of keys down.
===================
*/
int Key_AnyKeyDown(void)
{
    return anykeydown;
}

/*
===================
Key_StringToKeynum

Returns a key number to be used to index keybindings[] by looking at
the given string.  Single ascii characters return themselves, while
the K_* names are matched up.
===================
*/
int Key_StringToKeynum(const char *str)
{
    const keyname_t *kn;

    if (!str || !str[0])
        return -1;
    if (!str[1])
        return Q_tolower(str[0]);

    for (kn = keynames; kn->name; kn++) {
        if (!Q_stricmp(str, kn->name))
            return kn->keynum;
    }
    return -1;
}

/*
===================
Key_KeynumToString

Returns a string (either a single ascii char, or a K_* name) for the
given keynum.
FIXME: handle quote special (general escape sequence?)
===================
*/
const char *Key_KeynumToString(int keynum)
{
    const keyname_t *kn;
    static char tinystr[2];

    if (keynum == -1)
        return "<KEY NOT FOUND>";

    if (keynum > 32 && keynum < 127 && keynum != ';' && keynum != '"') {
        // printable ascii
        tinystr[0] = keynum;
        tinystr[1] = 0;
        return tinystr;
    }

    for (kn = keynames; kn->name; kn++)
        if (keynum == kn->keynum)
            return kn->name;

    return "<UNKNOWN KEYNUM>";
}

/*
===================
Key_IsModifierKey

The platform layer emits the generic modifier together with its left/right
variant.  Treat both forms as modifiers so chord capture never finishes on the
first Ctrl/Alt/Shift event.
===================
*/
bool Key_IsModifierKey(int keynum)
{
    switch (keynum) {
    case K_CTRL:
    case K_LCTRL:
    case K_RCTRL:
    case K_ALT:
    case K_LALT:
    case K_RALT:
    case K_SHIFT:
    case K_LSHIFT:
    case K_RSHIFT:
        return true;
    default:
        return false;
    }
}

unsigned Key_CurrentChordModifiers(void)
{
    unsigned modifiers = 0;

    if (Key_IsDown(K_CTRL))
        modifiers |= KEY_CHORD_CTRL;
    if (Key_IsDown(K_ALT))
        modifiers |= KEY_CHORD_ALT;
    if (Key_IsDown(K_SHIFT))
        modifiers |= KEY_CHORD_SHIFT;
    return modifiers;
}

bool Key_FormatChord(char *dst, size_t size, int keynum, unsigned modifiers)
{
    char keyname[32];

    if (!dst || !size || keynum < 0 || keynum >= 256 ||
        Key_IsModifierKey(keynum)) {
        return false;
    }

    Q_strlcpy(keyname, Key_KeynumToString(keynum), sizeof(keyname));
    if (!keyname[0] || keyname[0] == '<')
        return false;
    Q_strupr(keyname);

    dst[0] = 0;
    if (modifiers & KEY_CHORD_CTRL)
        Q_strlcat(dst, "CTRL+", size);
    if (modifiers & KEY_CHORD_ALT)
        Q_strlcat(dst, "ALT+", size);
    if (modifiers & KEY_CHORD_SHIFT)
        Q_strlcat(dst, "SHIFT+", size);
    Q_strlcat(dst, keyname, size);
    return true;
}

bool Key_ParseChord(const char *string, int *keynum, unsigned *modifiers)
{
    char copy[64];
    char *token;
    unsigned mask = 0;
    int base = -1;

    if (!string || !string[0] || !Q_stricmp(string, "none"))
        return false;

    Q_strlcpy(copy, string, sizeof(copy));
    token = copy;
    while (token && token[0]) {
        char *next = strchr(token, '+');
        if (next)
            *next++ = 0;

        if (!Q_stricmp(token, "ctrl")) {
            if (base >= 0 || (mask & KEY_CHORD_CTRL))
                return false;
            mask |= KEY_CHORD_CTRL;
        } else if (!Q_stricmp(token, "alt")) {
            if (base >= 0 || (mask & KEY_CHORD_ALT))
                return false;
            mask |= KEY_CHORD_ALT;
        } else if (!Q_stricmp(token, "shift")) {
            if (base >= 0 || (mask & KEY_CHORD_SHIFT))
                return false;
            mask |= KEY_CHORD_SHIFT;
        } else {
            if (base >= 0 || next)
                return false;
            base = Key_StringToKeynum(token);
            if (base < 0 || Key_IsModifierKey(base))
                return false;
        }
        token = next;
    }

    if (base < 0)
        return false;
    if (keynum)
        *keynum = base;
    if (modifiers)
        *modifiers = mask;
    return true;
}

/*
===================
Key_SetBinding

Returns the name of the first key found.
===================
*/
const char *Key_GetBinding(const char *binding)
{
    int key;

    for (key = 0; key < 256; key++) {
        if (keybindings[key]) {
            if (!Q_stricmp(keybindings[key], binding)) {
                return Key_KeynumToString(key);
            }
        }
    }

    return "";
}

const char *Key_GetKeynumBinding(int keynum)
{
    if (keynum < 0 || keynum > 255 || !keybindings[keynum])
        return "";

    return keybindings[keynum];
}

/*
===================
Key_EnumBindings
===================
*/
int Key_EnumBindings(int key, const char *binding)
{
    if (key < 0) {
        key = 0;
    }
    for (; key < 256; key++) {
        if (keybindings[key]) {
            if (!Q_stricmp(keybindings[key], binding)) {
                return key;
            }
        }
    }

    return -1;
}

/*
===================
Key_SetBinding
===================
*/
// Forward declarations for Q2PRO-X bind scope detection
static const char *q2prox_global_binds[];
static const char *q2prox_local_binds[];
static const char *q2prox_local_bind_prefixes[];
static bool key_is_q2prox_bind(const char *cmd, const char **list);
static bool key_cmd_first_token_matches(const char *cmd, const char **list);

int Key_GetQ2proxBindScope(const char *cmd)
{
    if (!cmd || !cmd[0])
        return 0;
    if (key_is_q2prox_bind(cmd, q2prox_global_binds))
        return CVAR_Q2PROXCFG_GLOBAL;
    if (key_is_q2prox_bind(cmd, q2prox_local_binds))
        return CVAR_Q2PROXCFG_LOCAL;
    if (key_cmd_first_token_matches(cmd, q2prox_local_bind_prefixes))
        return CVAR_Q2PROXCFG_LOCAL;
    return 0;
}

void Key_SetBinding(int keynum, const char *binding)
{
    if (keynum < 0 || keynum > 255)
        return;

    if (key_bind_remote_) {
        /* A server's binding (or unbinding): live for this session only, no
         * provenance record, no dirty mark; the writers keep the player's
         * own binding for this key (Key_WriteBindingsEx). */
        if (!keybinding_remote[keynum]) {
            keybinding_player[keynum] = keybindings[keynum] ? Z_CopyString(keybindings[keynum]) : NULL;
            keybinding_remote[keynum] = true;
        }
        Q2PROX_ModCfg_NoteBindWrite(keynum, keybindings[keynum], binding);
        Z_Free(keybindings[keynum]);
        keybindings[keynum] = binding ? Z_CopyString(binding) : NULL;
        return;
    }
    if (keybinding_remote[keynum]) {
        keybinding_remote[keynum] = false;      // the player's own edit replaces it
        Z_Freep(&keybinding_player[keynum]);
    }

    // Track Q2PRO-X scope dirty for old and new binding.
    // Use the bind-specific marker so LOCAL bind edits during demo
    // visual playback are routed to the normal mod-local target —
    // the demo-visual writer intentionally skips binds, so routing
    // them to its dirty flag would silently drop the edit.
    int old_scope = Key_GetQ2proxBindScope(keybindings[keynum]);
    int new_scope = Key_GetQ2proxBindScope(binding);
    int dirty = old_scope | new_scope;
    if (dirty)
        Q2PROX_MarkDirtyScopeBinds(dirty);

    /* Q2PRO-X 1.5 mod-config presets: the binding that is about to be
     * replaced is the baseline the preset must reveal again on deactivation,
     * so it has to be read BEFORE it is freed. */
    Q2PROX_ModCfg_NoteBindWrite(keynum, keybindings[keynum], binding);

// free old binding
    Z_Free(keybindings[keynum]);

// allocate memory for new binding (NULL = unbind)
    keybindings[keynum] = binding ? Z_CopyString(binding) : NULL;

    /* Record exact provenance so saved managed, startup and runtime changes
     * remain separate.  Covers binds issued from inside an alias because they
     * run through here too. */
    Q2PROX_Migration_NoteBind(keynum, binding);

    /* Every real runtime bind belongs to the dedicated Q2PRO-X bindings
     * snapshot, not to the standard q2config.cfg.  Loader/resolver/preset
     * writes are explicitly excluded by the migration authority. */
    if (Q2PROX_Migration_BindEditShouldPersist())
        Q2PROX_MarkBindingsDirty();
}

static void Key_Name_g(genctx_t *ctx)
{
    const keyname_t *k;

    ctx->ignorecase = true;
    for (k = keynames; k->name; k++)
        Prompt_AddMatch(ctx, k->name);
}

static void Key_Bound_g(genctx_t *ctx)
{
    int i;

    ctx->ignorecase = true;
    for (i = 0; i < 256; i++)
        if (keybindings[i])
            Prompt_AddMatch(ctx, Key_KeynumToString(i));
}

static void Key_Bind_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Key_Name_g(ctx);
    } else {
        Com_Generic_c(ctx, argnum - 2);
    }
}

static void Key_Unbind_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Key_Bound_g(ctx);
    }
}

/*
===================
Key_Unbind_f
===================
*/
static void Key_Unbind_f(void)
{
    int     b;

    if (Cmd_Argc() != 2) {
        Com_Printf("unbind <key> : remove commands from a key\n");
        return;
    }

    b = Key_StringToKeynum(Cmd_Argv(1));
    if (b == -1) {
        Com_Printf("\"%s\" isn't a valid key\n", Cmd_Argv(1));
        return;
    }

    key_bind_remote_ = Cmd_FromRemote();
    Key_SetBinding(b, NULL);
    key_bind_remote_ = false;
}

/*
===================
Key_Unbindall_f
===================
*/
static void Key_Unbindall_f(void)
{
    int     i;

    key_bind_remote_ = Cmd_FromRemote();
    for (i = 0; i < 256; i++)
        if (keybindings[i])
            Key_SetBinding(i, NULL);
    key_bind_remote_ = false;
}


/*
===================
Key_Bind_f
===================
*/
static void Key_Bind_f(void)
{
    int c, b;

    c = Cmd_Argc();

    if (c < 2) {
        Com_Printf("bind <key> [command] : attach a command to a key\n");
        return;
    }
    b = Key_StringToKeynum(Cmd_Argv(1));
    if (b == -1) {
        Com_Printf("\"%s\" isn't a valid key\n", Cmd_Argv(1));
        return;
    }

    if (c == 2) {
        if (keybindings[b])
            Com_Printf("\"%s\" = \"%s\"\n", Cmd_Argv(1), keybindings[b]);
        else
            Com_Printf("\"%s\" is not bound\n", Cmd_Argv(1));
        return;
    }

    /* Historical managed targets may contain bare binds.  They are obsolete
     * migration artefacts and must not mutate the user's live bindings. */
    if (Q2PROX_Migration_LoadingManagedTarget()) {
        return;
    }

// copy the rest of the command line
    key_bind_remote_ = Cmd_FromRemote();
    Key_SetBinding(b, Cmd_ArgsFrom(2));
    key_bind_remote_ = false;
}

/*
============
Key_WriteBindings

Writes lines containing "bind key value"
============
*/
void Key_WriteBindingsEx(qhandle_t f, bool persistent_baseline)
{
    int     i;

    for (i = 0; i < 256; i++) {
        /* HF1: a key a server bound or unbound keeps the player's binding in
         * every written file. */
        const char *cmd = keybinding_remote[i] ? keybinding_player[i] : keybindings[i];

        /* Q2PRO-X 1.5 mod-config presets: an AUTOMATIC maintenance writer
         * must serialise the player's own bind, not the profile that happens
         * to be loaded on top of it.  An explicit `writeconfig` is a
         * deliberate export of the effective live state and passes false. */
        if (persistent_baseline) {
            const char *baseline;
            if (Q2PROX_ModCfg_BindWriteValue(i, &baseline))
                cmd = baseline;
        }

        if (cmd && cmd[0]) {
            FS_FPrintf(f, "bind %s \"%s\"\n", Key_KeynumToString(i), cmd);
        }
    }
}

void Key_WriteBindings(qhandle_t f)
{
    Key_WriteBindingsEx(f, false);
}

/*
============
Q2PRO-X bind ownership tables.

These tables identify Q2PRO-X-owned commands and the managed target in which
new records are stored.  A record read from that target outranks stale startup
profiles; an actual runtime edit still outranks it.
============
*/

// Global-owned Q2PRO-X bind commands
static const char *q2prox_global_binds[] = {
    "modhelp_toggle",
    "modhelp_search",
    "serverbrowser_toggle",
    "cvar_browser_toggle",
    "demo_browser_toggle",
    "demo_browser_open",
    "game_stats_toggle",
    "game_stats_open",
    "demo_player_toggle",
    "demo_player_open",
    "demo_pause_toggle",
    "+demo_seek_back",
    "+demo_seek_forward",
    "demo_playlist_next",
    "demo_playlist_prev",
    "demo_playlist_clear",
    "+voiceptt",
    "voice_mic_toggle",
    "+zoom",
    "avfx_flashlight_toggle",
    "music_online_toggle",
    "music_online_open",
    "music_online_close",
    "console_translate_toggle",
    /* Q2PRO-X 1.5 Performance & Budget HUD.  The widget's cvars are global, so
     * its toggle belongs to the global bind table: without an entry here the
     * bind would work for the session and silently fail to persist. */
    "perf_hud_toggle",
    /* Q2PRO-X 1.5 Network God.  Its settings are global Q2PRO-X preferences,
     * so its overlay and HUD-edit commands belong to the global bind table:
     * without an entry here the bind would work for the session and then
     * silently fail to persist. */
    "network_god_toggle",
    "network_god_hud_edit",
    NULL
};

// Local-owned Q2PRO-X bind commands
static const char *q2prox_local_binds[] = {
    "+dropw",
    "followip",
    "aadump",
    "aashot",
    "ready",
    "unready",
    "vote yes",
    "vote no",
    "screenshot",
    "+it_mod",           // Q2PRO-X 1.5 live item timers modifier (exact)
    "-it_mod",           // the auto-generated release half (TZ asked for both)
    /* Q2PRO-X 1.5 AVFX Surface Drawing.  Drawings are per-mod and per-map, so
     * the editor commands are LOCAL-owned; without an entry here the bind works
     * for the session and then silently fails to persist. */
    "avfx_surface_drawing_editor",
    "avfx_surface_drawing_save",
    NULL
};

// Local-owned Q2PRO-X argument commands: the bind string carries an item
// argument (e.g. "it_start ra", "it_cancel rl"), so exact-string matching
// against the fixed list above would never fire. Match on the FIRST token
// (the command word) instead — exact-string matching is the documented
// bind-ownership trap (TZ inherited lesson).
static const char *q2prox_local_bind_prefixes[] = {
    "it_start",
    "it_cancel",
    "it_info",
    "it_reset",
    "it_menu",
    NULL
};

static bool key_is_q2prox_bind(const char *cmd, const char **list)
{
    for (int i = 0; list[i]; i++) {
        if (!Q_stricmp(cmd, list[i]))
            return true;
    }
    return false;
}

// True if the first whitespace-delimited token of `cmd` matches an entry
// in `list`. Used for argument commands whose full bind string varies.
static bool key_cmd_first_token_matches(const char *cmd, const char **list)
{
    if (!cmd || !cmd[0])
        return false;
    size_t len = 0;
    while (cmd[len] && cmd[len] != ' ' && cmd[len] != '\t')
        len++;
    if (!len)
        return false;
    for (int i = 0; list[i]; i++) {
        if (!Q_stricmpn(cmd, list[i], len) && list[i][len] == '\0')
            return true;
    }
    return false;
}

/*
 * A Q2PRO-X "defaults" action clears only the managed/fallback store for the
 * requested scope.  It never scans or clears the live table by command text.
 */
void Key_ClearQ2proxBindings(int scope_mask)
{
    /* Clear the fallback STORE for that scope and re-resolve.  Scope is the
     * record's stored identity, never re-guessed from its command text, so an
     * opaque mod alias cannot survive a LOCAL reset; and because the layers
     * are kept independently, clearing LOCAL reveals GLOBAL instead of
     * leaving the key bare. */
    Q2PROX_Migration_ClearFallbackScope(scope_mask);
}

/*
 * Q2PRO-X 1.52 managed-target bind writer.
 *
 * Emits inert stored records, never a bare `bind`.  Both the decision to
 * store a key and its scope come from the shared layered resolver.  A runtime
 * unbind produces no record, and an engine-default binding is never copied.
 */
void Key_WriteQ2proxFallbackBindings(qhandle_t f, int scope_mask)
{
    char line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];

    for (int i = 0; i < Q2PX_CFG_KEYS; i++) {
        const char *cmd = NULL;
        if (!Q2PROX_Migration_BindSnapshot(i, scope_mask, &cmd) || !cmd)
            continue;
        Q2PROX_CfgFormatFallbackBindLine(Key_KeynumToString(i), cmd,
                                         line, sizeof(line));
        FS_FPrintf(f, "%s", line);
    }
}


/*
============
Key_Bindlist_f

============
*/
static void Key_Bindlist_f(void)
{
    int     i;

    for (i = 0; i < 256; i++) {
        if (keybindings[i] && keybindings[i][0]) {
            Com_Printf("%s \"%s\"\n", Key_KeynumToString(i),
                       keybindings[i]);
        }
    }
}

static void Key_ToggleMenu_f(void)
{
    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
            UI_OpenMenu(UIMENU_MAIN);
        } else {
            Con_Close(true);
        }
        return;
    }

    if (cls.key_dest & KEY_MENU) {
        UI_KeyEvent(K_ESCAPE, true);
        return;
    }

    if (cls.key_dest & KEY_MESSAGE) {
        Key_SetDest(cls.key_dest & ~KEY_MESSAGE);
        return;
    }

    if (cls.state >= ca_active) {
        UI_OpenMenu(UIMENU_GAME);
    } else {
        UI_OpenMenu(UIMENU_MAIN);
    }
}

static const cmdreg_t c_keys[] = {
    { "bind", Key_Bind_f, Key_Bind_c },
    { "unbind", Key_Unbind_f, Key_Unbind_c },
    { "unbindall", Key_Unbindall_f },
    { "bindlist", Key_Bindlist_f },
    { "togglemenu", Key_ToggleMenu_f },

    { NULL }
};

/*
===================
Key_Init
===================
*/
void Key_Init(void)
{
    int     i;

//
// init ascii characters in console mode
//
    for (i = K_ASCIIFIRST; i <= K_ASCIILAST; i++)
        Q_SetBit(consolekeys, i);

#define K(x) \
    Q_SetBit(consolekeys, K_##x)

    K(BACKSPACE);
    K(TAB);
    K(ENTER);

    K(UPARROW);
    K(DOWNARROW);
    K(LEFTARROW);
    K(RIGHTARROW);

    K(ALT);
    K(LALT);
    K(RALT);
    K(CTRL);
    K(LCTRL);
    K(RCTRL);
    K(SHIFT);
    K(LSHIFT);
    K(RSHIFT);

    K(INS);
    K(DEL);
    K(PGDN);
    K(PGUP);
    K(HOME);
    K(END);

    K(KP_HOME);
    K(KP_UPARROW);
    K(KP_PGUP);
    K(KP_LEFTARROW);
    K(KP_5);
    K(KP_RIGHTARROW);
    K(KP_END);
    K(KP_DOWNARROW);
    K(KP_PGDN);
    K(KP_ENTER);
    K(KP_INS);
    K(KP_DEL);
    K(KP_SLASH);
    K(KP_MINUS);
    K(KP_PLUS);
    K(KP_MULTIPLY);

    K(MOUSE3);

    K(MWHEELUP);
    K(MWHEELDOWN);

#undef K

//
// init ascii keyshift characters
//
    for (i = 0; i < 256; i++)
        keyshift[i] = i;
    for (i = 'a'; i <= 'z'; i++)
        keyshift[i] = i - 'a' + 'A';

    keyshift['1'] = '!';
    keyshift['2'] = '@';
    keyshift['3'] = '#';
    keyshift['4'] = '$';
    keyshift['5'] = '%';
    keyshift['6'] = '^';
    keyshift['7'] = '&';
    keyshift['8'] = '*';
    keyshift['9'] = '(';
    keyshift['0'] = ')';
    keyshift['-'] = '_';
    keyshift['='] = '+';
    keyshift[','] = '<';
    keyshift['.'] = '>';
    keyshift['/'] = '?';
    keyshift[';'] = ':';
    keyshift['\''] = '"';
    keyshift['['] = '{';
    keyshift[']'] = '}';
    keyshift['`'] = '~';
    keyshift['\\'] = '|';

//
// register our functions
//
    Cmd_Register(c_keys);
}

/*
===================
Key_Event

Called by the system between frames for both key up and key down events
Should NOT be called during an interrupt!
===================
*/
void Key_Event(unsigned key, bool down, unsigned time)
{
    Key_EventWithUIKey(key, key, down, time);
}

// Mouse routing follows SCR_UpdateScreen's paint order, top down. Execute
// in the cvar browser is the special case that raises the console above it.
static bool Key_OverlayAboveConsole(int key, bool down)
{
    if (CB_IsActive() && CB_WantsConsoleOnTop()) return false;
#define ROUTE_MOUSE(active, handler) do { if (active) { if (key) handler(key, down); return true; } } while (0)
    ROUTE_MOUSE(OnlineMusic_OverlayIsActive(), OnlineMusic_OverlayKeyEvent);
    ROUTE_MOUSE(GS_IsActive(), GS_KeyEvent);
    ROUTE_MOUSE(DB_IsActive(), DB_KeyEvent);
    ROUTE_MOUSE(DP_IsActive(), DP_KeyEvent);
    ROUTE_MOUSE(CL_AvfxSurfaceVolumes_OverlayActive(), CL_AvfxSurfaceVolumes_KeyEvent);
    ROUTE_MOUSE(CL_AvfxSurfaceDrawing_OverlayActive(), CL_AvfxSurfaceDrawing_KeyEvent);
    ROUTE_MOUSE(CL_NetworkGod_OverlayActive(), CL_NetworkGod_OverlayKeyEvent);
    ROUTE_MOUSE(CB_IsActive(), CB_KeyEvent);
    ROUTE_MOUSE(SB_IsActive(), SB_KeyEvent);
#undef ROUTE_MOUSE
    return false;
}

bool Key_ConsoleCovered(void)
{
    return Key_OverlayAboveConsole(0, false);
}

void Key_EventWithUIKey(unsigned key, unsigned ui_key, bool down, unsigned time)
{
    char    *kb;
    char    cmd[MAX_STRING_CHARS];

    Q_assert(key < 256);

    Com_DDDPrintf("%u: %c%s\n", time,
                  down ? '+' : '-', Key_KeynumToString(key));

    // hack for menu key binding
    if (key_wait_cb && down && !key_wait_cb(key_wait_arg, key)) {
        return;
    }

    // update key down and auto-repeat status
    if (down) {
        if (keydown[key] < 255)
            keydown[key]++;
    } else {
        keydown[key] = 0;
    }

    // Q2PRO-X OLED: notify the idle timer of real user activity on every
    // key-down event. Covers keyboard, mouse buttons, and mouse wheel
    // (all routed through Key_Event). Cheap timestamp update only.
    if (down) {
        SCR_NotifyUserActivity();
        DP_NotifyActivity();
    }

    // Q2PRO-X laghax HUD edit mode (follow-up 3): if edit mode is active,
    // consume all key events here so gameplay binds do not fire while the
    // user is placing the HUD. LH_HudKeyEvent returns true if it handled
    // the event. Always a cheap flag check when edit mode is off.
    if (LH_HudEditActive()) {
        if (LH_HudKeyEvent(key, down))
            return;
    }
    // Q2PRO-X 1.0 OpenTDM Team HUD — identical edit-mode mutex.
    if (OTH_HudEditActive()) {
        if (OTH_HudKeyEvent(key, down))
            return;
    }
    // Demo item-timer strip edit mode — same pattern.
    if (DP_StripHudEditActive()) {
        if (DP_StripHudKeyEvent(key, down))
            return;
    }
    // Q2PRO-X 1.5 Performance & Budget HUD — identical edit-mode mutex.
    if (PBH_HudEditActive()) {
        if (PBH_HudKeyEvent(key, down))
            return;
    }
    // Q2PRO-X 1.5 Network God HUD — identical edit-mode mutex.  Exactly one
    // edit mode can own input, and the Network God overlay below is a
    // separate top-level layer with its own precedence.
    if (CL_NetworkGod_HudEditActive()) {
        if (CL_NetworkGod_HudKeyEvent(key, down))
            return;
    }

    // Preserve releases for +commands held before opening the console.
    if ((cls.key_dest & KEY_CONSOLE) && (down || !Q_IsBitSet(buttondown, key))) {
        if (key >= K_MOUSEFIRST && key <= K_MOUSELAST) {
            if (CTO_IsActive()) {
                CTO_KeyEvent(key, down);
                return;
            }
            if (Key_OverlayAboveConsole(key, down)) return;
            if (Con_InteractionKey(key, down)) return;
            if (down && (key == K_MWHEELUP || key == K_MWHEELDOWN || key == K_MOUSE3))
                Key_Console(key);
            return; // never click through the console into the HUD or game
        }
        if (!CTO_IsActive() && !Key_ConsoleCovered() && Con_InteractionKey(key, down))
            return;
    }

    // Laghax HUD settings gear: lightweight click path for the small
    // on-widget gear button. Only checked when no top-level overlay is
    // already active, so it never steals clicks from modhelp, the modern
    // server browser, or the cvar browser.
    if (down && key == K_MOUSE1 && cls.key_dest != KEY_GAME && !AH_Picking() && !ModUI_Interactive() && !MH_IsActive() && !SB_IsActive() && !CB_IsActive() && !DB_IsActive() && !GS_IsActive() && !DP_IsActive() && !OnlineMusic_OverlayIsActive() && !CTO_IsActive()) {
        if (LH_HudHandleClick())
            return;
        if (OTH_HudHandleClick())
            return;
        if (PBH_HudHandleClick())
            return;
        if (CL_NetworkGod_HudHandleClick())
            return;
        /* Demo player overlay passive-mode [X] button — same
         * lightweight hit-test path, only active when a passive
         * bar was drawn on the previous frame. */
        if (DP_HudHandleClick())
            return;
    }

    // console key is hardcoded, so the user can never unbind it
    if (!Key_IsDown(K_SHIFT) && (key == '`' || key == '~')) {
        if (keydown[key] == 1) {
            Con_ToggleConsole_f();
        }
        return;
    }

    // Alt+Enter is hardcoded for all systems
    if (Key_IsDown(K_ALT) && key == K_ENTER) {
        if (keydown[key] == 1) {
            VID_ToggleFullscreen();
        }
        return;
    }

    // Alt+F4 quit (configurable via cl_altf4_exit). System shortcuts must
    // precede modal overlays so an open translator cannot swallow F4.
    if (Key_IsDown(K_ALT) && key == K_F4) {
        cvar_t *altf4 = Cvar_FindVar("cl_altf4_exit");
        if (!altf4 || altf4->integer) {
            if (keydown[key] == 1) {
                Com_Quit(NULL, ERR_DISCONNECT);
            }
        }
        // Always swallow Alt+F4 to prevent fall-through into binds
        return;
    }

    /* Console translation is itself modal inside the open console.  It gets
     * its cvar-backed chord, mouse and Escape before older overlays which may
     * still be visible behind the console. No built-in chord is reserved. */
    if ((cls.key_dest & KEY_CONSOLE) && CTO_KeyEvent(key, down))
        return;

    if (ModUI_KeyEvent(ui_key, down))
        return;

    // modhelp overlay intercepts all keys when visible,
    // except the key bound to modhelp_toggle (so it can close the overlay).
    // When menu is open, let it own all input. When console is open, let it own
    // keyboard but still intercept mouse clicks to prevent game actions (shooting).
    if (MH_IsActive()) {
        if (cls.key_dest & KEY_MENU) {
            // menu owns everything — overlay is passive
        } else if (cls.key_dest & KEY_CONSOLE) {
            // console owns keyboard, but mouse clicks go to overlay (not game)
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                MH_KeyEvent(key, down);
                return;
            }
        } else {
            char *mhkb = keybindings[key];
            if (mhkb && !Q_stricmp(mhkb, "modhelp_toggle")) {
                // let this key fall through to normal bind dispatch
            } else if (MH_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // server browser overlay intercepts all keys when visible,
    // even over the main menu (it's a top-level overlay).
    // Only the console takes priority over the server browser.
    if (SB_IsActive()) {
        if (cls.key_dest & KEY_CONSOLE) {
            // console owns everything; only pass mouse clicks to SB
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                SB_KeyEvent(key, down);
                return;
            }
        } else {
            char *sbkb = keybindings[key];
            if (sbkb && !Q_stricmp(sbkb, "serverbrowser_toggle")) {
                // let toggle fall through to normal bind dispatch
            } else if (SB_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // cvar browser overlay intercepts all keys when visible.
    // Same precedence rules as the server browser: menu/console/chat can own
    // keyboard; mouse clicks still reach the overlay.
    //
    // Q2PRO-X 2026-05-15: KEY_MESSAGE added alongside KEY_CONSOLE.  Chat
    // (`messagemode`) shares the same "input goes to a prompt, not to the
    // browser search field" semantics, so a `say` prompt opened over the
    // cvar browser must not leak characters into cb_search_buf either.
    if (CB_IsActive()) {
        if (cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE)) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                CB_KeyEvent(key, down);
                return;
            }
        } else {
            char *cbkb = keybindings[key];
            if (cbkb && !Q_stricmp(cbkb, "cvar_browser_toggle")) {
                // let toggle fall through to normal bind dispatch
            } else if (CB_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // demo browser overlay — same precedence rules as the cvar browser.
    if (DB_IsActive()) {
        if (cls.key_dest & KEY_CONSOLE) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                DB_KeyEvent(key, down);
                return;
            }
        } else {
            char *dbkb = keybindings[key];
            if (dbkb && !Q_stricmp(dbkb, "demo_browser_toggle")) {
                // let toggle fall through to normal bind dispatch
            } else if (DB_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // Game Statistics overlay — same precedence rules as the demo browser.
    if (GS_IsActive()) {
        if (cls.key_dest & KEY_CONSOLE) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                GS_KeyEvent(key, down);
                return;
            }
        } else {
            char *gskb = keybindings[key];
            if (gskb && !Q_stricmp(gskb, "game_stats_toggle")) {
                // let toggle fall through to normal bind dispatch
            } else if (GS_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // Q2PRO-X 1.5 AVFX Surface Drawing editor — same precedence rules.  While
    // it is open, an editor-consumed key can never reach a gameplay bind, so
    // painting cannot fire, use or move the player; its own toggle bind still
    // falls through so it can close the editor it opened.
    if (CL_AvfxSurfaceDrawing_OverlayActive()) {
        if (cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE)) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                CL_AvfxSurfaceDrawing_KeyEvent(key, down);
                return;
            }
        } else {
            char *drkb = keybindings[key];
            if (drkb && !Q_stricmp(drkb, "avfx_surface_drawing_editor")) {
                // let toggle fall through to normal bind dispatch
            } else if (CL_AvfxSurfaceDrawing_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // Q2PRO-X 1.5 AVFX Surface Volumes editor — identical precedence rules.
    if (CL_AvfxSurfaceVolumes_OverlayActive()) {
        if (cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE)) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                CL_AvfxSurfaceVolumes_KeyEvent(key, down);
                return;
            }
        } else {
            char *svkb = keybindings[key];
            if (svkb && !Q_stricmp(svkb, "avfx_surface_volumes_editor")) {
                // let the toggle fall through to normal bind dispatch
            } else if (CL_AvfxSurfaceVolumes_KeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // Q2PRO-X 1.5 Network God overlay — same precedence rules as the cvar
    // browser: the console and chat keep the keyboard, mouse buttons still
    // reach the overlay, and its own toggle bind falls through so it can
    // close the overlay it opened.
    if (CL_NetworkGod_OverlayActive()) {
        if (cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE)) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                CL_NetworkGod_OverlayKeyEvent(key, down);
                return;
            }
        } else {
            char *ngkb = keybindings[key];
            if (ngkb && !Q_stricmp(ngkb, "network_god_toggle")) {
                // let toggle fall through to normal bind dispatch
            } else if (CL_NetworkGod_OverlayKeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // online music overlay (M2) — modal, same precedence rules as the cvar
    // browser: when the console/chat owns the keyboard only mouse buttons
    // (click/drag/wheel) reach the overlay; otherwise the overlay owns all
    // keys except its own toggle bind (which falls through so it can close it).
    if (OnlineMusic_OverlayIsActive()) {
        if (cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE)) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                OnlineMusic_OverlayKeyEvent(key, down);
                return;
            }
        } else {
            char *omkb = keybindings[key];
            if (omkb && !Q_stricmp(omkb, "music_online_toggle")) {
                // let the toggle bind fall through so it can close the overlay
            } else if (OnlineMusic_OverlayKeyEvent(ui_key, down)) {
                return;
            }
        }
    }

    // In a local MVD, track the binding rather than the physical key.
    // Send one chase step, even for a double-jump alias or during pause.
    // Leave free-camera movement alone when the controls are hidden.
    bool player_visible = DP_IsActive();
    bool release_move = false;
    if (cls.key_dest == KEY_GAME && key != K_SPACE && (key < K_MOUSE1 || key > K_MOUSELAST) &&
        keybindings[key] && MVD_IsDemoPlaying() &&
        (player_visible || MVD_GetChaseTarget())) {
        const char *binding = keybindings[key];
        bool prev = !Q_stricmp(binding, "+movedown");
        if (prev || !Q_stricmp(binding, "+moveup") || !Q_stricmp(binding, "+2j")) {
            if (down && keydown[key] == 1)
                Cbuf_AddTextFrom(&cmd_buffer, prev ? "cmd invprev\n" : "cmd invnext\n",
                                 keybinding_remote[key] ? CMD_ORIGIN_REMOTE : CMD_ORIGIN_CONSOLE);
            if (down || !Q_IsBitSet(buttondown, key))
                return;
            release_move = true;
        }
    }

    // The visible player owns the rest of the input. Finish a button
    // held before the overlay opened so its release cannot get lost.
    if (player_visible && !release_move) {
        if (cls.key_dest & KEY_CONSOLE) {
            if (key >= K_MOUSE1 && key <= K_MOUSELAST) {
                DP_KeyEvent(key, down);
                return;
            }
        } else {
            char *dpkb = keybindings[key];
            // Escape routes: the player's own toggle, plus commands
            // that open a menu/overlay where the user naturally wants
            // to land (demo browser lets them pick a different demo
            // without losing the passive player bar). We close the
            // interactive overlay and let the bind fall through so
            // the target menu/overlay opens normally.
            bool fallthrough = false;
            if (dpkb) {
                if (!Q_stricmp(dpkb, "demo_player_toggle")) {
                    fallthrough = true;
                } else if (!Q_stricmp(dpkb, "game_stats_toggle") ||
                           !Q_stricmp(dpkb, "game_stats_open")) {
                    /* Same reasoning as the demo browser below: the
                     * statistics overlay is drawn AFTER the player in
                     * screen.c, so it sits on top and its own branch in this
                     * function receives keys ahead of DP_KeyEvent. Without
                     * this the player swallowed the hotkey and the overlay
                     * simply never opened while a demo was playing. */
                    fallthrough = true;
                } else if (!Q_stricmp(dpkb, "demo_browser_toggle") ||
                           !Q_stricmp(dpkb, "menu_demos")) {
                    /* Parity with the "open browser" button inside
                     * the demo player overlay (DP_HudHandleClick in
                     * demo_player_overlay.c): that button opens the
                     * browser without closing the player. Earlier
                     * this hotkey path forced `demo_player_close`
                     * first because the old draw order painted the
                     * player over the browser — clicking into the
                     * browser was impossible while the player was
                     * up. The review-tail in the demo-visual branch
                     * swapped draw order in screen.c so the browser
                     * now sits on top of the player (DB_Draw after
                     * DP_Draw) and receives clicks via DB_KeyEvent
                     * ahead of DP_KeyEvent. No close needed — the
                     * player overlay stays visible underneath the
                     * browser, and Esc'ing the browser returns to
                     * the player exactly as the in-player button
                     * path does. */
                    fallthrough = true;
                } else if (key != K_SPACE && (key < K_MOUSE1 || key > K_MOUSELAST) &&
                           (!Q_stricmp(dpkb, "+score") || !Q_stricmp(dpkb, "+scores") ||
                            !Q_stricmp(dpkb, "score") || !Q_stricmp(dpkb, "cmd score") ||
                            !Q_stricmp(dpkb, "cmd help")) && MVD_IsDemoPlaying()) {
                    // Preserve the binding's own press/release pair even
                    // when the demo controls appear between the two events.
                    fallthrough = true;
                } else if (!Q_stricmp(dpkb, "demo_pause_toggle") ||
                           !Q_stricmp(dpkb, "+demo_seek_back") ||
                           !Q_stricmp(dpkb, "+demo_seek_forward")) {
                    // Demo transport binds: let the normal
                    // keybinding path handle +cmd / -cmd so the
                    // press-release pair fires, which is needed
                    // for the hold-to-repeat behaviour. Works the
                    // same whether the player is visible or not.
                    fallthrough = true;
                }
            }
            if (!fallthrough) {
                if (DP_KeyEvent(ui_key, down)) {
                    return;
                }
            }
        }
    }

    if (!MH_IsActive() && !SB_IsActive() && !CB_IsActive() && !DB_IsActive() &&
        !OnlineMusic_OverlayIsActive() && DP_PlaybackTransportKeyEvent(key, down)) {
        return;
    }

    // menu key is hardcoded, so the user can never unbind it
    if (key == K_ESCAPE) {
        if (!down) {
            return;
        }

        if (cls.key_dest == KEY_GAME &&
            cl.frame.ps.stats[STAT_LAYOUTS] & (LAYOUTS_LAYOUT | LAYOUTS_INVENTORY | LAYOUTS_HELP) &&
            !cls.demo.playback &&
            !MVD_IsDemoPlaying()) {
            /* Q2PRO-X: also skip the putaway path for MVD2 demos.
             * The original guard only checks `cls.demo.playback`
             * (the .dm2 flag), so during MVD2 broadcast playback —
             * where `cls.demo.playback` is false but
             * MVD_IsDemoPlaying() is true — and STAT_LAYOUTS
             * happens to carry the scoreboard / inventory bit
             * (very common in recorded multiplayer demos), ESC
             * was getting swallowed by `CL_ClientCommand("putaway")`
             * instead of reaching the menu opener below.  Symptom:
             * "ESC does nothing during MVD2 demo unless the demo
             * player overlay is visible to intercept it first." */
            if (keydown[key] == 2) {
                // force main menu if escape is held
                UI_OpenMenu(UIMENU_GAME);
            } else if (keydown[key] == 1) {
                // put away help computer / inventory
                CL_ClientCommand("putaway");
            }
            return;
        }

        // ignore autorepeats
        if (keydown[key] > 1) {
            return;
        }

        if (cls.key_dest & KEY_CONSOLE) {
            if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
                UI_OpenMenu(UIMENU_MAIN);
            } else {
                Con_Close(true);
            }
        } else if (cls.key_dest & KEY_MENU) {
            UI_KeyEvent(key, down);
        } else if (cls.key_dest & KEY_MESSAGE) {
            Key_Message(key);
        } else if (cls.state >= ca_active) {
            UI_OpenMenu(UIMENU_GAME);
        } else {
            UI_OpenMenu(UIMENU_MAIN);
        }
        return;
    }

    // track if any key is down for BUTTON_ANY
    if (down) {
        if (keydown[key] == 1)
            anykeydown++;
    } else {
        anykeydown--;
        if (anykeydown < 0)
            anykeydown = 0;
    }

    // hack for demo freelook in windowed mode
    if (cls.key_dest == KEY_GAME && cls.demo.playback && key == K_SHIFT && keydown[key] <= 1) {
        IN_Activate();
    }

//
// if not a consolekey, send to the interpreter no matter what mode is
//
    /* F-keys normally bypass menu handling. The editing toolbar explicitly
     * advertises F10 as Done; route only that session-local mode to the UI. */
    if (down && key == K_F10 && cls.key_dest == KEY_MENU &&
        Cvar_VariableInteger("ui_personal_menu_edit")) {
        UI_KeyEvent(key, true);
        return;
    }
    if ((cls.key_dest == KEY_GAME) ||
        ((cls.key_dest & KEY_CONSOLE) && !Q_IsBitSet(consolekeys, key)) ||
        ((cls.key_dest & KEY_MENU) && (key >= K_F1 && key <= K_F12)) ||
        (!down && Q_IsBitSet(buttondown, key))) {
//
// Key up events only generate commands if the game key binding is a button
// command (leading + sign). These will occur even in console mode, to keep the
// character from continuing an action started before a console switch. Button
// commands include the kenum as a parameter, so multiple downs can be matched
// with ups.
//
        /* HF1: a server's binding runs with the server's authority. */
        const cmd_origin_t key_origin = keybinding_remote[key] ? CMD_ORIGIN_REMOTE : CMD_ORIGIN_CONSOLE;
        if (!down) {
            kb = keybindings[key];
            if (kb && kb[0] == '+') {
                Q_snprintf(cmd, sizeof(cmd), "-%s %i %i\n",
                           kb + 1, key, time);
                Cbuf_AddTextFrom(&cmd_buffer, cmd, key_origin);
            }
            Q_ClearBit(buttondown, key);
            return;
        }

        // ignore autorepeats
        if (keydown[key] > 1) {
            return;
        }

        // generate button up command when released
        Q_SetBit(buttondown, key);

        kb = keybindings[key];
        if (kb) {
            if (kb[0] == '+') {
                // button commands add keynum and time as a param
                Q_snprintf(cmd, sizeof(cmd), "%s %i %i\n", kb, key, time);
                Cbuf_AddTextFrom(&cmd_buffer, cmd, key_origin);

                // skip the rest of the cinematic
                if (cls.state == ca_cinematic) {
                    SCR_FinishCinematic();
                }
            } else {
                Cbuf_AddTextFrom(&cmd_buffer, kb, key_origin);
                Cbuf_AddTextFrom(&cmd_buffer, "\n", key_origin);
            }
        }
        return;
    }

    if (!down) {
        if (cls.key_dest & KEY_MENU)
            UI_KeyEvent(ui_key, down);
        return;     // other subsystems only care about key down events
    }

    if (cls.key_dest & KEY_CONSOLE) {
        Key_Console(ui_key);
    } else if (cls.key_dest & KEY_MENU) {
        UI_KeyEvent(ui_key, down);
    } else if (cls.key_dest & KEY_MESSAGE) {
        Key_Message(ui_key);
    }

    if (Key_IsDown(K_CTRL) || Key_IsDown(K_ALT)) {
        return;
    }

    switch (key) {
    case K_KP_SLASH:
        key = '/';
        break;
    case K_KP_MULTIPLY:
        key = '*';
        break;
    case K_KP_MINUS:
        key = '-';
        break;
    case K_KP_PLUS:
        key = '+';
        break;
    case K_KP_HOME:
        key = '7';
        break;
    case K_KP_UPARROW:
        key = '8';
        break;
    case K_KP_PGUP:
        key = '9';
        break;
    case K_KP_LEFTARROW:
        key = '4';
        break;
    case K_KP_5:
        key = '5';
        break;
    case K_KP_RIGHTARROW:
        key = '6';
        break;
    case K_KP_END:
        key = '1';
        break;
    case K_KP_DOWNARROW:
        key = '2';
        break;
    case K_KP_PGDN:
        key = '3';
        break;
    case K_KP_INS:
        key = '0';
        break;
    case K_KP_DEL:
        key = '.';
        break;
    }

    // if key is printable, generate char events
    if (key < 32 || key >= 127) {
        return;
    }

    /* Q2PRO-X 2026-05-15 (Bugs/57): same toggle-swallow consumption
     * as Key_TextEvent.  This branch is the legacy scancode-synth
     * char path used on non-Windows builds (Win32 uses Key_TextEvent
     * with the UTF-8 WM_CHAR pipeline, so the synth is suppressed
     * higher up at the Q2PROX_Win32_TextEventsActive() check).  Both
     * paths must drop the trailing printable for a console-toggle
     * press so it doesn't leak into search fields / prompts. */
    if (Con_ConsumeToggleSwallow())
        return;

    if (Key_IsDown(K_SHIFT)) {
        key = keyshift[key];
    }

    // modhelp inline prompt captures char input when active (not when menu/console owns input)
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE)) && MH_CharEvent(key))
        return;

    // server browser search captures char input when active
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE)) && SB_CharEvent(key))
        return;

    // cvar browser search captures char input when active.
    // Q2PRO-X 2026-05-15: added KEY_MESSAGE to the gate.  Earlier the
    // dispatch only stopped on KEY_MENU/KEY_CONSOLE; with a `say`
    // prompt open over the cvar browser the scancode-synth ASCII
    // would still leak into `cb_search_buf`.  CB_CharEvent itself
    // also defends via cb_accepts_text_input(), but tightening the
    // gate here keeps the dispatch behaviour symmetric with
    // Key_TextEvent (line below) and with the CB Key_Event routing
    // above.
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE | KEY_MESSAGE)) && CB_CharEvent(key))
        return;

    // demo browser search captures char input when active. Back on
    // the same gate the SB/CB/MH lines use — printable chars in the
    // KEY_GAME state never reach this synth point anyway (game bind
    // dispatch at line 945+ returns before synth). The real insertion
    // happens inline inside DB_KeyEvent, exactly like SB handles
    // printable chars while sb_search_focused is set.
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE)) && GS_CharEvent(key))
        return;

    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE)) && DB_CharEvent(key))
        return;

    // demo player overlay — reserved hook; the overlay has no text
    // input in v1 so this is a no-op gate, kept for symmetry.
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE)) && DP_CharEvent(key))
        return;

    // online music overlay search field — same gate as CB (KEY_MESSAGE added so a
    // `say` prompt over the overlay never leaks chars into the search field)
    if (!(cls.key_dest & (KEY_MENU | KEY_CONSOLE | KEY_MESSAGE)) && OnlineMusic_OverlayCharEvent(key))
        return;

    /* Q2PRO-X 2026-04-27: when the Win32 Unicode text-event path is
     * live (Russian-input branch, Session 1 follow-up), the console
     * and chat prompts get printable characters from WM_CHAR via
     * Key_TextEvent(). Suppressing the legacy scancode-derived synth
     * here is essential for non-ASCII keyboard layouts: otherwise
     * the synth re-derives an ASCII byte from the physical key
     * regardless of the active layout (typing Russian on a Russian
     * layout would produce Latin letters AND the WM_CHAR Cyrillic
     * codepoint, double-inserting). Menu text fields now use the same
     * Win32 text-event path, so KEY_MENU is gated here as well. Browsers
     * and overlays with their own search paths stay on their own routing.
     * Non-Windows builds keep the legacy synth until a platform
     * text-event path is added. */
#ifdef _WIN32
    extern bool Q2PROX_Win32_TextEventsActive(void);
    if ((cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE | KEY_MENU))
        && Q2PROX_Win32_TextEventsActive())
        return;
#endif

    if (cls.key_dest & KEY_CONSOLE) {
        Char_Console(key);
    } else if (cls.key_dest & KEY_MENU) {
        UI_CharEvent(key);
    } else if (cls.key_dest & KEY_MESSAGE) {
        Char_Message(key);
    }
}

/*
===================
Key_TextEvent

Route a UTF-8-encoded codepoint (delivered by the Win32 WM_CHAR layer)
into the active text destination. Console/chat/menu fields and modern
overlays use this path so Windows layout switching (EN/RU) reaches the
actual text control instead of the physical-key ASCII synth.
===================
*/
void Key_TextEvent(const char *utf8)
{
    if (!utf8 || !*utf8)
        return;
    /* Q2PRO-X 2026-05-15 (Bugs/57 PO 19:01): drop the trailing
     * WM_CHAR that arrives right after a `~` / `ё` console-toggle
     * keypress.  Win32 dispatches WM_KEYDOWN first (runs the bind
     * which flips KEY_CONSOLE), then WM_CHAR delivers the printable
     * codepoint of the same physical key.  Without this gate, the
     * trailing char leaks downstream: e.g. closing the console
     * over the cvar browser inserts `~` / `ё` into cb_search_buf.
     * Symmetric with the existing OPEN-case swallow that was
     * previously consumed inside Char_ConsoleText. */
    if (Con_ConsumeToggleSwallow())
        return;
    /* Q2PRO-X 2026-04-28 Phase 2: cvar browser overlay accepts UTF-8
     * search input.  Same precedence rule as CB_KeyEvent — when CB is
     * active and console isn't owning the keyboard, route to the
     * overlay so Cyrillic typed via the Win32 RU layout reaches the
     * search field instead of being dropped. */
    // Mirror keyboard ownership. The legacy browsers insert printable keys
    // inline. Their trailing WM_CHAR must not also edit a background field.
    if (!(cls.key_dest & KEY_CONSOLE)) {
        if (ModUI_Interactive() || (!(cls.key_dest & KEY_MENU) && MH_IsActive()) || SB_IsActive())
            return;
        if (!(cls.key_dest & KEY_MESSAGE) && CB_IsActive()) {
            CB_TextEvent(utf8);
            return;
        }
        if (DB_IsActive() || GS_IsActive())
            return;
    }
    /* Q2PRO-X 1.5 Drawing: the layer-name field.  It only ever answers while
     * that field is open, and the editor already owns the mouse and keyboard
     * at that point, so it takes precedence over the other overlays. */
    if (CL_AvfxSurfaceDrawing_WantsText()
        && !(cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE))) {
        CL_AvfxSurfaceDrawing_TextEvent(utf8);
        return;
    }
    /* Q2PRO-X 1.5 Surface Volumes: the region-name field, same precedence. */
    if (CL_AvfxSurfaceVolumes_WantsText()
        && !(cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE))) {
        CL_AvfxSurfaceVolumes_TextEvent(utf8);
        return;
    }
    if (OnlineMusic_OverlayIsActive() && !(cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE))) {
        OnlineMusic_OverlayTextEvent(utf8);
        return;
    }
    if (cls.key_dest & KEY_CONSOLE) {
        Char_ConsoleText(utf8);
    } else if (cls.key_dest & KEY_MESSAGE) {
        Char_MessageText(utf8);
    } else if (cls.key_dest & KEY_MENU) {
        UI_TextEvent(utf8);
    }
    /* KEY_GAME / other overlays: drop. */
}

/*
===================
Key_Event2

Hack to emulate legacy modifier key presses.
===================
*/
void Key_Event2(unsigned key, bool down, unsigned time)
{
    switch (key) {
    case K_LALT:
    case K_RALT:
        Key_Event(K_ALT, down, time);
        break;
    case K_LCTRL:
    case K_RCTRL:
        Key_Event(K_CTRL, down, time);
        break;
    case K_LSHIFT:
    case K_RSHIFT:
        Key_Event(K_SHIFT, down, time);
        break;
    }

    Key_Event(key, down, time);
}

/*
===================
Key_ClearStates
===================
*/
void Key_ClearStates(void)
{
    int     i;

    // hack for menu key binding
    if (key_wait_cb) {
        key_wait_cb(key_wait_arg, K_ESCAPE);
        key_wait_cb = NULL;
    }

    for (i = 0; i < 256; i++) {
        if (keydown[i])
            Key_Event(i, false, com_eventTime);
    }

    memset(buttondown, 0, sizeof(buttondown));
    anykeydown = 0;
}

/*
===================
Key_WaitKey
===================
*/
void Key_WaitKey(keywaitcb_t wait, void *arg)
{
    key_wait_cb = wait;
    key_wait_arg = arg;
}
