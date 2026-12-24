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
// console.c

#include "menu_colors.h"
#include "client.h"
#include "console_translate_overlay.h"
#include "console_chat_translate.h"
#include "live_item_timers.h"
#include "frag_feed.h"
#include "client/opentdm_x.h"
#include "console_font.h"
#include "legacy_text.h"
#include "client/ru_input.h"
#include "client/translate.h"
#include "common/q2prox_cmd_catalog.h"
#include "console_categories.h"
#include "q2prox_cvar_info.h"
#include "cvar_browser_search.h"

#define CON_TIMES       16
#define CON_TIMES_MASK  (CON_TIMES - 1)

#define CON_TOTALLINES          1024    // total lines in console scrollback
#define CON_TOTALLINES_MASK     (CON_TOTALLINES - 1)
_Static_assert(CCT_HISTORY_MESSAGES >= CON_TOTALLINES, "visible chat retention");

#define CON_LINEWIDTH   256     // Q2PRO-X: widened so the inline cvar info
                                // feature (name + value + desc + values + source
                                // on one logical line) fits without word-wrap
                                // on realistic screen widths. Legacy width was
                                // 126. Effective width is still clamped to the
                                // actual vidWidth/CONCHAR_WIDTH-2 at runtime by
                                // Con_CheckResize, so narrow monitors don't
                                // suddenly render longer lines than they can
                                // display.

typedef enum {
    CHAT_NONE,
    CHAT_DEFAULT,
    CHAT_TEAM
} chatMode_t;

typedef enum {
    CON_POPUP,
    CON_DEFAULT,
    CON_REMOTE
} consoleMode_t;

/*
 * Q2PRO-X: per-character glyph-class flags (Russian display mode).
 *
 * Before this flag existed, the draw path decided which font to use from
 * the stored byte alone: byte < 0x80 -> stock conchars, byte >= 0x80 ->
 * Russian supplementary atlas. That assumption breaks on legacy Quake
 * strings that carry raw high-byte alt-charset glyphs — notably the
 * server anticheat prefix in src/server/ac.c
 * (`"\220\xe1\xee\xf4\xe9\xe3\xe8\xe5\xe1\xf4\221 "`), which with
 * Russian display on rendered as mojibake because the \xe1..\xf4 bytes
 * were routed to the Cyrillic atlas even though they were always meant
 * to be drawn by stock conchars.
 *
 * The flag records the byte's *origin* at write time, so the draw path
 * can route on meaning rather than on raw value:
 *
 *   CON_GLYPH_CP1251 set  -> byte was produced by a valid UTF-8 decode
 *                            that mapped into the Cyrillic atlas
 *                            (true Russian / CP1251 localized text).
 *                            Draw via the supplementary atlas.
 *
 *   CON_GLYPH_CP1251 clear -> byte is a raw pass-through: ASCII, legacy
 *                            Quake high-byte alt-charset glyph, or a
 *                            UTF-8 decode failure. Draw via stock
 *                            conchars — same behavior as before the
 *                            Russian display localization work.
 *
 * The flag is cleared on Con_CarriageRet so timestamp + sentinel bytes
 * default to "legacy/raw" and legacy messages automatically take the
 * stock-conchars path without any per-site changes.
 */
#define CON_GLYPH_CP1251    0x01

typedef struct {
    byte    color;
    byte    ts_len;
    bool    continuation;   // only a physical line break caused by word wrap
    uint64_t chat_id;       /* logical player-chat provenance, 0 = not chat */
    unsigned categories;    /* union for the rare mixed-origin physical row */
    char    text[CON_LINEWIDTH];
    /* Per-character colour indices (Q2PRO-X).  Each entry is a
     * `color_index_t` value snapshotted from `con.color` at the moment
     * the glyph was written by Con_Print().  Con_DrawLine() renders
     * the line as a sequence of contiguous same-colour runs, which
     * lets a single logical line carry multiple colours — required for
     * the inline Q2PRO-X cvar info feature.  The legacy `color` field
     * above is preserved as an inherited-background for timestamps and
     * cases where no per-char colour was written (all bytes == 0xFF,
     * the sentinel set by Con_CarriageRet). */
    byte    char_color[CON_LINEWIDTH];
    /* Per-character glyph-class flags — see CON_GLYPH_CP1251 above. */
    byte    char_flags[CON_LINEWIDTH];
} consoleLine_t;

typedef struct {
    consoleLine_t   text[CON_TOTALLINES];

    int     current;        // line where next message will be printed
    int     x;              // offset in current line for next print
    int     display;        // bottom of console displays this line
    int     color;
    int     newline;

    int     linewidth;      // characters across screen
    int     vidWidth, vidHeight;
    float   scale;
    color_t ts_color;

    unsigned    times[CON_TIMES];   // cls.realtime time the line was generated
                                    // for transparent notify lines
    bool    skipNotify;
    bool    initialized;

    qhandle_t   backImage;
    qhandle_t   charsetImage;
    // Q2PRO-X: dedicated console-specific Cyrillic atlas
    // (q2prox_console_font — 128x128 / 16x16 grid of 8x8 cells),
    // generated to match the classic conchars contract exactly so
    // R_DrawChar / R_DrawString maps the atlas 1:1 to screen at
    // CONCHAR_WIDTH x CONCHAR_HEIGHT (8x8) and preserves old console
    // readability on ASCII-heavy logs. Earlier iterations reused the
    // cvar-browser 192x256/12x16 font here; at the 8x8 console target
    // those cells stretched-down and muddied ASCII. The dedicated
    // atlas fixes that regression while still providing Russian
    // Cyrillic + CP1251 punctuation at the byte slots used by
    // con_cp_to_cp1251().
    //
    // Lazy-loaded on first use so the console stays cheap in RU-off
    // runs. Cleared in Con_RegisterMedia so vid_restart reloads the
    // handle after the renderer rebuild.
    qhandle_t   charsetImageRu;
    bool        charsetImageRuTried;

    float   currentHeight;  // approaches scr_conlines at scr_conspeed
    float   destHeight;     // 0.0 to 1.0 lines of console to display

    commandPrompt_t chatPrompt;
    commandPrompt_t prompt;

    chatMode_t chat;
    consoleMode_t mode;
    netadr_t remoteAddress;
    char *remotePassword;

    load_state_t loadstate;
} console_t;

static console_t    con;
static bool con_server_print;
static uint64_t con_chat_message_id;
static bool con_prompt_echo;
static bool con_prompt_chat;
static con_tab_t con_tab;
static cvar_t *con_categories;
static int con_mouse_x, con_mouse_y;
static cvar_t *con_suggestions, *con_suggestions_min, *con_suggestions_text, *con_suggestions_values;
static bool con_mouse_inside;
typedef struct { int row, col; } con_point_t;
static struct {
    con_point_t anchor, focus;
    bool dragging;
} con_sel;
static void Con_ResetInteraction(void);
static void Con_InitHintStyle(void);
static void con_view_rebase(void);
static void Con_SelectionMove(void);
static void Con_SelectionDraw(int row, int start, int count, int x, int y);

typedef struct { int x, y, w, h; } con_tab_rect_t;
static con_tab_rect_t con_tab_rects[CON_TAB_COUNT];
static con_tab_rect_t con_categories_button, con_suggestions_button;
static int con_text_left, con_text_top;
static void Con_CategoriesChanged(cvar_t *self);
static void Con_CategoriesFixture_f(void);
static bool Con_SelectionFixture(void);
static void Con_CommandCategoriesFixture_f(void);

static cvar_t   *con_notifytime;
static cvar_t   *con_notifylines;
static cvar_t   *con_clock;
static cvar_t   *con_height;
static cvar_t   *con_speed;
static cvar_t   *con_alpha;
static cvar_t   *con_scale;
static cvar_t   *con_font;
static cvar_t   *con_background;
static cvar_t   *con_scroll;
static cvar_t   *con_history;
static cvar_t   *con_timestamps;
static cvar_t   *con_timestampsformat;
static cvar_t   *con_timestampscolor;
static cvar_t   *con_auto_chat;

// ============================================================================

/*
================
Con_SkipNotify
================
*/
void Con_SkipNotify(bool skip)
{
    con.skipNotify = skip;
}

/*
================
Con_ClearTyping
================
*/
void Con_ClearTyping(void)
{
    Con_ResetInteraction();
    // clear any typing
    IF_Clear(&con.prompt.inputLine);
    Prompt_ClearState(&con.prompt);
}

/*
================
Con_Close

Instantly removes the console. Unless `force' is true, does not remove the console
if user has typed something into it since the last call to Con_Popup.
================
*/
void Con_Close(bool force)
{
    if (con.mode > CON_POPUP && !force) {
        return;
    }

    // if not connected, console or menu should be up
    if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
        return;
    }

    Con_ClearTyping();
    Con_ClearNotify_f();

    Key_SetDest(cls.key_dest & ~KEY_CONSOLE);
    CTO_OnConsoleClosed();

    con.destHeight = con.currentHeight = 0;
    con.mode = CON_POPUP;
    con.chat = CHAT_NONE;
}

/*
================
Con_Popup

Drop to connection screen. Unless `force' is true, does not change console mode to popup.
================
*/
void Con_Popup(bool force)
{
    if (force) {
        con.mode = CON_POPUP;
    }

    Key_SetDest(cls.key_dest | KEY_CONSOLE);
    Con_RunConsole();
}

/*
================
Con_ToggleConsole_f

Toggles console up/down animation.
================
*/
/* Q2PRO-X 2026-04-27: when the console is toggled ON via a bound
 * key (`~`, `ё`, F-key, etc.), Win32 first dispatches WM_KEYDOWN
 * (which runs the toggle command), THEN dispatches WM_CHAR for the
 * same physical keypress. With the new Unicode WM_CHAR routing
 * that char arrives at Char_ConsoleText AFTER the prompt has been
 * cleared, so it inserts e.g. `~` or `ё` as the first character of
 * the prompt — visible bug PO reported. Set a swallow flag at
 * toggle time and consume one text/char event in
 * Char_ConsoleText / Char_Console. Cleared automatically. */
static bool     con_swallow_toggle_char;
static unsigned con_swallow_toggle_time;     /* cls.realtime at toggle */

/* Q2PRO-X 2026-04-28 Phase 2: bound the swallow to a tight window.
 * The toggle key's WM_CHAR arrives in the same Win32 message-pump
 * iteration as the bind, so 64 ms is generous — anything later is
 * clearly the user typing a normal character and must NOT be eaten.
 * Without this bound, a flag set by a long-ago toggle could swallow
 * the first key the user presses minutes later (PO bug). */
#define CON_SWALLOW_TOGGLE_MS  64

static void toggle_console(consoleMode_t mode, chatMode_t chat)
{
    SCR_EndLoadingPlaque();    // get rid of loading plaque

    Con_ClearTyping();
    Con_ClearNotify_f();

    if (cls.key_dest & KEY_CONSOLE) {
        Key_SetDest(cls.key_dest & ~KEY_CONSOLE);
        CTO_OnConsoleClosed();
        con.mode = CON_POPUP;
        con.chat = CHAT_NONE;
        /* Q2PRO-X 2026-05-15 (Bugs/57 PO 19:01): also arm the swallow
         * on CLOSE.  Same Win32 quirk that bit the OPEN case: WM_KEYDOWN
         * runs the bind (closing the console + clearing KEY_CONSOLE),
         * then the matching WM_CHAR arrives for the printable codepoint
         * of the same physical key (`~` ASCII, or `ё` UTF-8 on a Russian
         * layout).  Without arming the swallow here, that trailing char
         * leaks downstream: if the cvar browser is visible behind the
         * console, KEY_CONSOLE is already gone by the time the WM_CHAR
         * arrives, so the dispatch routes the char into CB_CharEvent /
         * CB_TextEvent and the cvar browser search filter picks up
         * `~` / `ё`.  Consumed at the top of keys.c::Key_TextEvent /
         * Key_Event char-synth via Con_ConsumeToggleSwallow(). */
        con_swallow_toggle_char = true;
        con_swallow_toggle_time = cls.realtime;
        return;
    }

    // toggling console discards chat message
    Key_SetDest((cls.key_dest | KEY_CONSOLE) & ~KEY_MESSAGE);
    con.mode = mode;
    con.chat = chat;
    con_swallow_toggle_char = true;
    con_swallow_toggle_time = cls.realtime;
}

/* Q2PRO-X 2026-05-15 — public consumer for the toggle-swallow latch.
 *
 * Returns true (and clears the flag) iff a console toggle armed the
 * swallow within the last CON_SWALLOW_TOGGLE_MS.  Called from the top
 * of keys.c::Key_TextEvent and the legacy char-synth section in
 * Key_Event so the trailing WM_CHAR / scancode char of a toggle press
 * is dropped before ANY downstream consumer (cvar browser search,
 * server browser search, modhelp prompt, menu, chat, console prompt)
 * sees it.
 *
 * The existing in-Char_Console / in-Char_ConsoleText checks become
 * redundant (the keys.c-level check consumes the flag first) but
 * stay as defensive belt-and-suspenders against future dispatch
 * refactors. */
bool Con_ConsumeToggleSwallow(void)
{
    if (!con_swallow_toggle_char)
        return false;
    con_swallow_toggle_char = false;
    return (cls.realtime - con_swallow_toggle_time) <= CON_SWALLOW_TOGGLE_MS;
}

void Con_ToggleConsole_f(void)
{
    toggle_console(CON_DEFAULT, CHAT_NONE);
}

/*
================
Con_Clear_f
================
*/
static void Con_Clear_f(void)
{
    Con_ResetInteraction();
    memset(con.text, 0, sizeof(con.text));
    con.display = con.current = 0;
    con.newline = '\r';
}

static void Con_Dump_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        FS_File_g("condumps", ".txt", FS_SEARCH_STRIPEXT, ctx);
    }
}

// Preserve the distinction between colored legacy ASCII and localized cells.
// Writes at most three UTF-8 bytes per cell. Caller supplies the terminator.
static int Con_EncodeCells(const consoleLine_t *line, int start, int end, char *buffer)
{
    int out = 0;

    for (int i = start; i < end && line->text[i]; i++) {
        byte b = (byte)line->text[i];
        if (!(line->char_flags[i] & CON_GLYPH_CP1251)) {
            buffer[out++] = Q_charascii(b);
            continue;
        }

        // Only cells decoded from localized UTF-8 use the CP1251 atlas.
        uint32_t cp = Q2PX_Cp1251Codepoint(b);
        if (cp < 0x800) {
            buffer[out++] = (char)(0xC0 | (cp >> 6));
        } else {
            buffer[out++] = (char)(0xE0 | (cp >> 12));
            buffer[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        }
        buffer[out++] = (char)(0x80 | (cp & 0x3F));
    }
    return out;
}

/*
================
Con_Dump_f

Save the console contents out to a file
================
*/
static void Con_Dump_f(void)
{
    int     l;
    qhandle_t f;
    char    name[MAX_OSPATH];

    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <filename>\n", Cmd_Argv(0));
        return;
    }

    f = FS_EasyOpenFile(name, sizeof(name), FS_MODE_WRITE | FS_FLAG_TEXT,
                        "condumps/", Cmd_Argv(1), ".txt");
    if (!f) {
        return;
    }

    // skip empty lines
    for (l = con.current - CON_TOTALLINES + 1; l <= con.current; l++) {
        if (con.text[l & CON_TOTALLINES_MASK].text[0]) {
            break;
        }
    }

    for (; l <= con.current; l++) {
        const consoleLine_t *line = &con.text[l & CON_TOTALLINES_MASK];
        char buffer[CON_LINEWIDTH * 3 + 1];  // UTF-8 for each atlas cell, then newline
        int out = Con_EncodeCells(line, 0, CON_LINEWIDTH, buffer);
        buffer[out++] = '\n';

        FS_Write(buffer, out, f);
    }

    if (FS_CloseFile(f))
        Com_EPrintf("Error writing %s\n", name);
    else
        Com_Printf("Dumped console text to %s.\n", name);
}

/*
================
Con_ClearNotify_f
================
*/
void Con_ClearNotify_f(void)
{
    int     i;

    for (i = 0; i < CON_TIMES; i++)
        con.times[i] = 0;
}

/*
================
Con_MessageMode_f
================
*/
static void start_message_mode(chatMode_t mode)
{
    if (cls.state != ca_active || cls.demo.playback) {
        Com_Printf("You must be in a level to chat.\n");
        return;
    }

    // starting messagemode closes console
    if (cls.key_dest & KEY_CONSOLE) {
        Con_Close(true);
    }

    con.chat = mode;
    IF_Replace(&con.chatPrompt.inputLine, COM_StripQuotes(Cmd_RawArgs()));
    Key_SetDest(cls.key_dest | KEY_MESSAGE);
}

static void Con_MessageMode_f(void)
{
    start_message_mode(CHAT_DEFAULT);
}

static void Con_MessageMode2_f(void)
{
    start_message_mode(CHAT_TEAM);
}

/*
================
Con_RemoteMode_f
================
*/
static void Con_RemoteMode_f(void)
{
    netadr_t adr;
    char *s;

    if (Cmd_Argc() != 3) {
        Com_Printf("Usage: %s <address> <password>\n", Cmd_Argv(0));
        return;
    }

    s = Cmd_Argv(1);
    if (!NET_StringToAdr(s, &adr, PORT_SERVER)) {
        Com_Printf("Bad address: %s\n", s);
        return;
    }

    s = Cmd_Argv(2);

    if (!(cls.key_dest & KEY_CONSOLE)) {
        toggle_console(CON_REMOTE, CHAT_NONE);
    } else {
        con.mode = CON_REMOTE;
        con.chat = CHAT_NONE;
    }

    Z_Free(con.remotePassword);

    con.remoteAddress = adr;
    con.remotePassword = Z_CopyString(s);
}

static void CL_RemoteMode_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Com_Address_g(ctx);
    }
}

/*
================
Con_CheckResize

If the line width has changed, reformat the buffer.
================
*/
void Con_CheckResize(void)
{
    con.scale = R_ClampScale(con_scale);

    // Q2PRO-X: console layout follows the active presentation rect so its
    // text stays inside the visible content area in pillarbox fullscreen.
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;

    con.vidWidth  = Q_rint(cw * con.scale);
    con.vidHeight = Q_rint(ch * con.scale);

    /* Q2PRO-X 2026-04-26: column count tracks the active console cell
     * width.  In modern SF mode Con_FontW() returns 8 (matches legacy
     * CONCHAR_WIDTH after v3 cell tightening: source 16x24, output
     * 8x12), so a 1920px presentation rect wraps at 238 columns —
     * legacy parity. */
    con.linewidth = Q_clip(con.vidWidth / Con_FontW() - 2, 0, CON_LINEWIDTH);
    con.prompt.inputLine.visibleChars = con.linewidth;
    con.prompt.widthInChars = con.linewidth;
    con.chatPrompt.inputLine.visibleChars = con.linewidth;

    if (con_timestamps->integer) {
        char temp[CON_LINEWIDTH];
        con.prompt.widthInChars -= Com_FormatLocalTime(temp, con.linewidth, con_timestampsformat->string);
    }
}

/*
================
Con_CheckTop

Make sure at least one line is visible if console is backscrolled.
================
*/
static void Con_CheckTop(void)
{
    int top = con.current - CON_TOTALLINES + 1;

    if (top < 0) {
        top = 0;
    }
    if (con.display < top) {
        con.display = top;
    }
}

static void con_media_changed(cvar_t *self)
{
    if (con.initialized && cls.ref_initialized) {
        Con_RegisterMedia();
    }
}

static void con_width_changed(cvar_t *self)
{
    if (con.initialized && cls.ref_initialized) {
        Con_CheckResize();
    }
}

static void con_suggestions_min_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 3, 5);
}

static void con_timestampscolor_changed(cvar_t *self)
{
    if (!SCR_ParseColor(self->string, &con.ts_color)) {
        Com_WPrintf("Invalid value '%s' for '%s'\n", self->string, self->name);
        Cvar_Reset(self);
        con.ts_color.u32 = MakeColor(170, 170, 170, 255);
    }
}

static const cmdreg_t c_console[] = {
    { "toggleconsole", Con_ToggleConsole_f },
    { "messagemode", Con_MessageMode_f },
    { "messagemode2", Con_MessageMode2_f },
    { "remotemode", Con_RemoteMode_f, CL_RemoteMode_c },
    { "clear", Con_Clear_f },
    { "clearnotify", Con_ClearNotify_f },
    { "condump", Con_Dump_f, Con_Dump_c },
    { "console_categories_fixture", Con_CategoriesFixture_f },
    { "console_command_categories_fixture", Con_CommandCategoriesFixture_f },

    { NULL }
};

/*
================
Con_Init
================
*/
void Con_Init(void)
{
    memset(&con, 0, sizeof(con));

//
// register our commands
//
    Cmd_Register(c_console);

    con_notifytime = Cvar_Get("con_notifytime", "3", 0);
    con_notifytime->changed = cl_timeout_changed;
    con_notifytime->changed(con_notifytime);
    con_notifylines = Cvar_Get("con_notifylines", "4", 0);
    con_clock = Cvar_Get("con_clock", "0", 0);
    con_height = Cvar_Get("con_height", "0.5", 0);
    con_speed = Cvar_Get("scr_conspeed", "3", 0);
    con_alpha = Cvar_Get("con_alpha", "1", 0);
    con_scale = Cvar_Get("con_scale", "0", 0);
    con_scale->changed = con_width_changed;
    con_font = Cvar_Get("con_font", "conchars", 0);
    con_font->changed = con_media_changed;
    /* Q2PRO-X 2026-04-26: register the modern San Francisco console
     * font cvar + reset its lazy atlas state.  cl_console_font_mode
     * is the runtime toggle (0 = legacy conchars, 1 = SF, default 1). */
    ConFont_Init();
    ConFont_VidRestart();
    con_background = Cvar_Get("con_background", "conback", 0);
    con_background->changed = con_media_changed;
    con_scroll = Cvar_Get("con_scroll", "0", 0);
    con_history = Cvar_Get("con_history", STRINGIFY(HISTORY_SIZE), 0);
    con_timestamps = Cvar_Get("con_timestamps", "0", 0);
    con_timestamps->changed = con_width_changed;
    con_timestampsformat = Cvar_Get("con_timestampsformat", "%H:%M:%S ", 0);
    con_timestampsformat->changed = con_width_changed;
    con_timestampscolor = Cvar_Get("con_timestampscolor", "#aaa", 0);
    con_timestampscolor->changed = con_timestampscolor_changed;
    con_timestampscolor_changed(con_timestampscolor);
    con_auto_chat = Cvar_Get("con_auto_chat", "0", 0);
    con_categories = Cvar_Get("cl_console_categories", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    con_suggestions = Cvar_Get("con_suggestions", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    con_suggestions_min = Cvar_Get("con_suggestions_min", "3", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    con_suggestions_min->changed = con_suggestions_min_changed;
    con_suggestions_min_changed(con_suggestions_min);
    con_suggestions_text = Cvar_Get("con_suggestions_text", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    con_suggestions_values = Cvar_Get("con_suggestions_values", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Con_InitHintStyle();
    con_categories->changed = Con_CategoriesChanged;

    IF_Init(&con.prompt.inputLine, 0, MAX_FIELD_TEXT - 1);
    IF_Init(&con.chatPrompt.inputLine, 0, MAX_FIELD_TEXT - 1);

    con.prompt.printf = Con_Printf;

    // use default width since no video is initialized yet
    r_config.width = 640;
    r_config.height = 480;
    con.linewidth = -1;
    con.scale = 1;
    con.color = COLOR_NONE;
    con.newline = '\r';

    Con_CheckResize();

    con.initialized = true;
}

void Con_PostInit(void)
{
    if (con_history->integer > 0) {
        Prompt_LoadHistory(&con.prompt, COM_HISTORYFILE_NAME);
    }
}

/*
================
Con_Shutdown
================
*/
void Con_Shutdown(void)
{
    Con_ResetInteraction();
    if (con_history->integer > 0) {
        Prompt_SaveHistory(&con.prompt, COM_HISTORYFILE_NAME, con_history->integer);
    }
    Prompt_Clear(&con.prompt);
}

static void Con_CarriageRet(void)
{
    consoleLine_t *line = &con.text[con.current & CON_TOTALLINES_MASK];

    // add color from last line
    line->color = con.color;

    // add timestamp
    con.x = 0;
    if (con_timestamps->integer)
        con.x = Com_FormatLocalTime(line->text, con.linewidth, con_timestampsformat->string);
    line->ts_len = con.x;
    line->continuation = false;
    line->chat_id = con_chat_message_id;
    line->categories = 0;

    // init text (must be after timestamp format which may overflow)
    memset(line->text + con.x, 0, CON_LINEWIDTH - con.x);

    // init per-char colour palette with a sentinel (0xFF) meaning
    // "inherit line->color"; Con_Print will stamp an explicit colour
    // per glyph as it writes.
    memset(line->char_color, 0xFF, CON_LINEWIDTH);

    // init per-char glyph-class flags to 0 (legacy/raw). Con_Print
    // sets CON_GLYPH_CP1251 on bytes that came from a UTF-8 decode.
    // Timestamp bytes stay "legacy/raw" so they always render via
    // stock conchars.
    memset(line->char_flags, 0, CON_LINEWIDTH);

    // update time for transparent overlay
    if (!con.skipNotify)
        con.times[con.current & CON_TIMES_MASK] = cls.realtime;
}

static void Con_Linefeed(bool wrapped)
{
    if (con.display == con.current)
        con.display++;
    con.current++;

    Con_CarriageRet();
    con.text[con.current & CON_TOTALLINES_MASK].continuation = wrapped;

    if (con_scroll->integer & 2) {
        con.display = con.current;
    } else {
        Con_CheckTop();
    }

    // wrap to avoid integer overflow
    if (con.current >= CON_TOTALLINES * 2) {
        con_sel.anchor.row -= CON_TOTALLINES;
        con_sel.focus.row -= CON_TOTALLINES;
        con_view_rebase();
        con.current -= CON_TOTALLINES;
        con.display -= CON_TOTALLINES;
    }
}

void Con_SetColor(color_index_t color)
{
    con.color = color;
}

void Con_SetServerPrint(bool active)
{
    con_server_print = active;
}

void Con_SetChatMessageId(uint64_t id)
{
    con_chat_message_id = id;
}

/* Q2PRO-X: exported so the inline cvar-info printer can wrap long
 * descriptions at the current console width without relying on the
 * built-in word-wrap landing continuations at column 0 (which would
 * break the `desc:` / `values:` alignment). Returns the effective
 * width in characters, already clamped to vidWidth/CONCHAR_WIDTH-2
 * and to CON_LINEWIDTH. */
int Con_GetLineWidth(void)
{
    return con.linewidth > 0 ? con.linewidth : CON_LINEWIDTH;
}

/*
=================
CL_LoadState
=================
*/
void CL_LoadState(load_state_t state)
{
    if (Cvar_VariableInteger("s_q2px_fade_trace") > 1) {
        static unsigned prev;
        unsigned now = Sys_Milliseconds();
        Com_Printf("[LOAD] stage %d, %u ms since the previous one\n",
                   (int)state, prev ? now - prev : 0);
        prev = now;
    }
    con.loadstate = state;
    SCR_UpdateScreen();
    if (vid)
        vid->pump_events();
    S_Update();
}

// Forward declarations for Q2PRO-X Russian display-localization helpers
// that Con_Print calls; the full definitions sit near Con_RegisterMedia
// further down, next to other render-media-dependent code.
static int Con_ConsumeDisplayByte(const char **src_txt, bool ru,
                                  bool *out_is_cp1251,
                                  q2px_text_cursor_t *cursor);

#include "console_style.h"

/*
================
Con_Print

Handles cursor positioning, line wrapping, etc
All console printing must go through this in order to be displayed on screen
If no console is visible, the text will appear at the top of the game window
================
*/
void Con_Print(const char *txt)
{
    Con_PrintTagged(txt, NULL);
}

void Con_PrintTagged(const char *txt, const print_metadata_t *metadata)
{
    char *p;
    int l;

    if (!con.initialized)
        return;

    const char *start = txt;
    byte styles[MAXPRINTMSG];
    const char *names[MAX_CLIENTS];
    char roster[MAX_CLIENTS][MAX_QPATH];
    int num_names = 0;
    if (con_server_print || con.color == COLOR_ALT) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            const char *name = cl.clientinfo[i].name;
            /* Configstrings exist before model precache and during demo
             * startup. Prefer them to a stale or not-yet-loaded clientinfo. */
            if (cls.state >= ca_connected && cl.csr.playerskins > 0) {
                const char *raw = cl.configstrings[cl.csr.playerskins + i];
                const char *end = strchr(raw, '\\');
                if (end && end > raw && end - raw < MAX_QPATH) {
                    memcpy(roster[num_names], raw, end - raw);
                    roster[num_names][end - raw] = 0;
                    name = roster[num_names];
                }
            }
            if (*name) names[num_names++] = name;
        }
    }
    ConStyle_Build(txt, con_server_print, con.color == COLOR_ALT,
                   names, num_names, metadata, styles);
    if (con_server_print && con.color != COLOR_ALT)
        for (size_t i = 0; txt[i] && i < sizeof(styles); i++)
            if (FragFeed_HighlightByte(i)) styles[i] = CON_STYLE_FRAG_OPPONENT;

    con_tab_t category = CON_TAB_SYSTEM;
    if (con_prompt_echo) {
        /* Keep chat submission echoes in legacy/All only. The real received
         * PRINT_CHAT supplies the authoritative chat row and translator ID. */
        category = con_prompt_chat ? CON_TAB_ALL : CON_TAB_COMMANDS;
    } else if (con_server_print) {
        category = con_chat_message_id ? CON_TAB_CHAT : CON_TAB_SERVER;
        if (!con_chat_message_id && con.color != COLOR_ALT) {
            for (size_t i = 0; txt[i] && i < sizeof(styles); i++)
                if (styles[i] == CON_STYLE_EVENT_NAME ||
                    styles[i] == CON_STYLE_FRAG_OPPONENT) {
                    category = CON_TAB_PLAYERS;
                    break;
                }
        }
    } else if (Cmd_ConsoleOutputActive()) {
        category = CON_TAB_COMMANDS;
    } else if (metadata) {
        if (metadata->severity == PRINT_SEVERITY_WARNING ||
            metadata->severity == PRINT_SEVERITY_ERROR)
            category = CON_TAB_ALERTS;
        else if (metadata->severity == PRINT_SEVERITY_DEBUG)
            category = CON_TAB_DEBUG;
    }

    q2px_text_cursor_t text_cursor = {0};
    // Q2PRO-X: decode supported UTF-8 runs -> CP1251 at write time so con.text[]
    // stays in a single consistent encoding regardless of the current
    // cl_console_utf8_ru setting. Combined with always-on dual-font
    // dispatch in con_draw_string, this makes the RU/EN switch
    // live-safe — already-buffered lines keep rendering correctly
    // across cvar changes, no restart required. ASCII bytes pass
    // through unchanged; malformed UTF-8 leaves the raw byte in place.
    while (*txt) {
        if (con.newline) {
            if (con.newline == '\n') {
                Con_Linefeed(false);
            } else {
                Con_CarriageRet();
            }
            con.newline = 0;
        }

        // count word length. Walks byte-wise — for RU-mode UTF-8 continuation
        // bytes (all >= 0x80 > 32) this stays conservative: a Cyrillic word
        // is counted by UTF-8 bytes rather than display units, so it may
        // wrap slightly earlier than strictly needed. Good enough for the
        // first pass; revisit only if the wrap is visibly bad.
        for (p = (char *)txt; *p > 32; p++)
            ;
        l = p - txt;

        // word wrap
        if (l < con.linewidth && con.x + l > con.linewidth) {
            Con_Linefeed(true);
        }

        switch (*txt) {
        case '\r':
        case '\n':
            con.newline = *txt;
            txt++;
            break;
        default:    // display character and advance
            if (con.x == con.linewidth) {
                Con_Linefeed(true);
            }
            {
                consoleLine_t *line = &con.text[con.current & CON_TOTALLINES_MASK];
                line->categories |= CON_CATEGORY(category);
                /* Preserve provenance only while the entire rendered row
                 * belongs to one logical player-chat message. If another
                 * origin appends to the same row, make it non-translatable
                 * rather than guessing from its rendered bytes. */
                if (con.x == line->ts_len)
                    line->chat_id = con_chat_message_id;
                else if (line->chat_id != con_chat_message_id)
                    line->chat_id = 0;
                // Consume one display unit from txt (ASCII byte, full
                // UTF-8 sequence, or raw high byte on malformed UTF-8).
                // Advances txt by whatever was actually consumed.
                // Always decode — storage is unconditionally CP1251
                // so scrollback survives cl_console_utf8_ru changes.
                bool is_cp1251 = false;
                size_t offset = (size_t)(txt - start);
                byte style = offset < MAXPRINTMSG ? styles[offset] : CON_STYLE_INHERIT;
                int out = Con_ConsumeDisplayByte(&txt, true, &is_cp1251,
                                                &text_cursor);
                line->text[con.x] = (char)out;
                /* Q2PRO-X: capture per-char colour alongside the glyph so
                 * Con_DrawLine can render multi-colour runs on a single
                 * line. `con.color` reflects the last `Com_SetColor`
                 * call. Timestamp bytes were written by Con_CarriageRet
                 * and their char_color entries remain 0xFF, which
                 * Con_DrawLine interprets as the dedicated ts_color. */
                line->char_color[con.x] = (byte)con.color;
                /* Q2PRO-X: record whether the byte is a true CP1251
                 * localized glyph or a legacy raw byte — see
                 * CON_GLYPH_CP1251 at the top of this file and the
                 * dual-font draw path in con_draw_string_dual. */
                line->char_flags[con.x] =
                    is_cp1251 ? (byte)CON_GLYPH_CP1251 : 0;
                if (style == CON_STYLE_CHAT || style == CON_STYLE_CHAT_NAME)
                    line->char_flags[con.x] |= CON_STYLE_BACKDROP;
                if (style == CON_STYLE_CHAT_NAME) {
                    /* Do not inherit PRINT_TALK's whole-line green. Raw
                     * alternate nickname bytes still supply the authored tint. */
                    line->char_color[con.x] = COLOR_NONE;
                    line->char_flags[con.x] |= CON_STYLE_BOLD;
                } else if (style != CON_STYLE_INHERIT) {
                    line->char_color[con.x] = CON_STYLE_COLOR_BASE + style;
                    line->char_flags[con.x] |= CON_STYLE_TINT;
                    if (style == CON_STYLE_EVENT_NAME || style == CON_STYLE_FRAG_OPPONENT)
                        line->char_flags[con.x] |= CON_STYLE_BOLD;
                }
                con.x++;
            }
            break;
        }
    }

    // update time for transparent overlay
    if (!con.skipNotify)
        con.times[con.current & CON_TIMES_MASK] = cls.realtime;
}

/*
================
Con_Printf

Print text to graphical console only,
bypassing system console and logfiles
================
*/
void Con_Printf(const char *fmt, ...)
{
    va_list     argptr;
    char        msg[MAXPRINTMSG];

    va_start(argptr, fmt);
    Q_vsnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    Con_Print(msg);
}

/*
================
Con_RegisterMedia
================
*/
void Con_RegisterMedia(void)
{
    con.charsetImage = R_RegisterFont(con_font->string);
    if (!con.charsetImage) {
        if (strcmp(con_font->string, con_font->default_string)) {
            Cvar_Reset(con_font);
            con.charsetImage = R_RegisterFont(con_font->default_string);
        }
        if (!con.charsetImage) {
            Com_Error(ERR_FATAL, "%s", Com_GetLastError());
        }
    }

    con.backImage = R_RegisterPic(con_background->string);
    if (!con.backImage) {
        if (strcmp(con_background->string, con_background->default_string)) {
            Cvar_Reset(con_background);
            con.backImage = R_RegisterPic(con_background->default_string);
        }
    }

    // Reset the Cyrillic-atlas lazy flag — after vid_restart the prior
    // handle is stale. Reload on next draw that needs it.
    con.charsetImageRu = 0;
    con.charsetImageRuTried = false;
}

/* -------------------------------------------------------------------------
 * Q2PRO-X Russian display-localization baseline — console side.
 *
 * Language selection is independent of storage/rendering. Supported UTF-8
 * runs decode to CP1251 with explicit glyph provenance; malformed or
 * unmappable runs remain byte-exact legacy conchars. Changing the UI language
 * therefore cannot reinterpret existing console scrollback.
 * ---------------------------------------------------------------------- */

// Unicode codepoint -> CP1251 byte for the Cyrillic/Russian subset that
// actually appears in valid-UTF-8 console output. Shape mirrors
// cb_cp_to_cp1251 in cvar_browser.c — same atlas target, same mapping.
// Returns 0 for "no mapping in atlas" so the shared cursor keeps the raw run.
static int con_cp_to_cp1251(uint32_t cp)
{
    // Cyrillic main block + Ё/ё
    if (cp == 0x0401) return 0xA8;                                  // Ё
    if (cp == 0x0451) return 0xB8;                                  // ё
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);  // А..Я
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);  // а..я

    // Russian-adjacent punctuation and symbols (match cvar browser table).
    switch (cp) {
    case 0x2014: return 0x97; // — em dash
    case 0x2013: return 0x96; // – en dash
    case 0x00A7: return 0xA7; // §
    case 0x2026: return 0x85; // …
    case 0x2018: return 0x91; // '
    case 0x2019: return 0x92; // '
    case 0x201C: return 0x93; // "
    case 0x201D: return 0x94; // "
    case 0x201A: return 0x82; // ‚
    case 0x201E: return 0x84; // „
    case 0x00AB: return 0xAB; // «
    case 0x00BB: return 0xBB; // »
    case 0x2022: return 0x95; // •
    case 0x2020: return 0x86; // †
    case 0x2021: return 0x87; // ‡
    case 0x00A0: return 0xA0; // nbsp
    case 0x00A9: return 0xA9; // ©
    case 0x00AE: return 0xAE; // ®
    case 0x00B0: return 0xB0; // °
    case 0x00B1: return 0xB1; // ±
    case 0x00B5: return 0xB5; // µ
    case 0x00B6: return 0xB6; // ¶
    case 0x00B7: return 0xB7; // middle dot
    case 0x2116: return 0xB9; // №
    case 0x2030: return 0x89; // ‰
    case 0x2039: return 0x8B; // ‹
    case 0x203A: return 0x9B; // ›
    case 0x20AC: return 0x88; // €
    case 0x2122: return 0x99; // ™
    case 0x00A4: return 0xA4;
    case 0x00A6: return 0xA6;
    case 0x00AC: return 0xAC;
    case 0x00AD: return 0xAD;
    }
    return 0;
}

// Consume one display unit from **src_txt (an ASCII byte, a full UTF-8
// sequence in a supported UTF-8 run, or one raw legacy byte).
// Advances *src_txt past whatever was consumed and returns the byte to
// store in con.text[]: ASCII pass-through, CP1251 for mapped Cyrillic,
// raw byte for unmapped/invalid/truncated runs, never a synthetic '?'.
// When ru is false, this is a pure byte-at-a-time pass-through (legacy
// behavior preserved).
//
// Q2PRO-X: *out_is_cp1251 receives true iff the returned byte was
// produced by a valid UTF-8 decode that mapped to a CP1251 slot — i.e.
// real Russian / localized text. All other return paths (ASCII pass-
// through and raw legacy high-byte pass-through) set it to false, so the
// draw path can keep routing legacy
// Quake high-byte alt-charset bytes through the stock conchars font.
static int Con_ConsumeDisplayByte(const char **src_txt, bool ru,
                                  bool *out_is_cp1251,
                                  q2px_text_cursor_t *cursor)
{
    byte out = (byte)**src_txt;
    bool decoded = false;
    /* NUL bounds the console string; the shared helper also stops run scans
     * at every ASCII byte, including NUL. No byte is replaced or dropped. */
    size_t consumed = ru ? Q2PX_TextNext(*src_txt, SIZE_MAX, cursor,
                                        con_cp_to_cp1251, &out, &decoded) : 1;
    *src_txt += consumed;
    if (out_is_cp1251)
        *out_is_cp1251 = decoded;
    return out;
}

// Lazy-register the dedicated q2prox_console_font atlas (128x128, 8x8
// cells) used for Cyrillic console rendering. Sticky-tried so repeated
// failures don't rehit FS per frame. Returns the handle (possibly 0 if
// the asset is missing — caller uses that to fall back to stock
// conchars so legacy bytes stay readable). Note: the cvar browser uses
// q2prox_cvar_font (192x256, 12x16 cells) for its own 1:1 rendering;
// the console intentionally uses a different, smaller atlas so stretch
// doesn't hurt readability at CONCHAR_WIDTH x CONCHAR_HEIGHT (8x8).
static qhandle_t con_ensure_ru_font(void)
{
    if (!con.charsetImageRuTried) {
        con.charsetImageRuTried = true;
        con.charsetImageRu = R_RegisterFont("q2prox_console_font");
    }
    return con.charsetImageRu;
}

// Dual-font draw: route each glyph to the font that matches its
// origin. A byte is rendered via the Cyrillic supplementary atlas only
// when Con_Print flagged it CON_GLYPH_CP1251 at write time — i.e. when
// it really came from a UTF-8 decode of Russian text. All other bytes
// use Quake byte semantics: printable high-byte text is alternate-color
// ASCII, not Cyrillic. Modern mode draws that text from the same atlas
// as ordinary text; classic mode and graphic cells use stock conchars.
//
// This is the narrow fix for the on-screen notify mojibake on legacy
// Quake prints such as the server anticheat prefix
// (`"\220\xe1\xee\xf4\xe9\xe3\xe8\xe5\xe1\xf4\221 "`): those bytes now
// retain their Quake meaning in Russian display mode instead of being
// misrouted as Cyrillic merely because they happen to be >= 0x80.
//
// The per-char flags argument can be NULL — callers that draw text
// originating outside con.text[] (e.g. the input prompt) pass NULL and
// get a conservative "byte >= 0x80 means Cyrillic" heuristic, same as
// the previous implementation.
static int con_draw_string_dual(int x, int y, int flags, int len,
                                const char *s, const byte *cflags,
                                qhandle_t font_ascii, qhandle_t font_ru)
{
    /* The modern atlas has ASCII and decoded CP1251 Cyrillic at identical
     * cell metrics. Normalize Quake alternate ASCII before selecting the
     * glyph, but preserve decoded Cyrillic and true graphic cells.
     * Missing atlas falls back to the original byte and legacy flags.
     * Con_FontW() keeps column advances consistent with console layout. */
    int step = Con_FontW();
    bool modern = ConFont_ModernEnabled();
    for (int i = 0; i < len; i++) {
        byte b = (byte)s[i];
        bool route_ru;
        if (cflags)
            route_ru = (cflags[i] & CON_GLYPH_CP1251) != 0;
        else
            route_ru = b >= 0x80;
        if (modern) {
            int glyph = b, modern_flags = flags;
            if (!route_ru) {
                if (flags & UI_ALTCOLOR) glyph |= 0x80;
                if (flags & UI_XORCOLOR) glyph ^= 0x80;
                /* High-bit printable ASCII is Quake's alternate text, not
                 * Cyrillic. Normalize only that text to the modern atlas;
                 * stretching its old 8x8 bitmap to 8x12 made green chat tall.
                 * True graphic cells (including anticheat brackets and the
                 * download bar) still belong to the chosen conchars atlas. */
                if ((glyph & 127) < 32 || (glyph & 127) == 127) {
                    R_DrawCharStretch(x, y, step, Con_FontH(), 0, glyph, font_ascii);
                    x += step;
                    continue;
                }
                modern_flags &= ~(UI_ALTCOLOR | UI_XORCOLOR);
                if ((glyph & 128) && !(flags & UI_IGNORECOLOR)) modern_flags |= UI_ALTCOLOR;
                glyph &= 127;
            }
            int adv = Con_FontDrawByte(x, y, modern_flags, glyph);
            if (adv > 0) {
                x += adv;
                continue;
            }
            /* Atlas missing this byte — fall through to legacy. */
        }
        qhandle_t f = (route_ru && font_ru) ? font_ru : font_ascii;
        if (flags & UI_IGNORECOLOR) {
            /* Use explicit UVs for the Cyrillic upper half: stock R_DrawChar
             * treats that half as precolored and discards the requested tint. */
            int glyph = route_ru ? b : (((b & 127) >= 32 && (b & 127) < 127) ? b & 127 : b);
            float u = (glyph & 15) / 16.0f, v = (glyph >> 4) / 16.0f;
            R_DrawStretchPicUV(x, y, step, Con_FontH(), u, v, u + 1.0f/16, v + 1.0f/16, f);
            if (flags & UI_CONSOLE_BOLD)
                R_DrawStretchPicUV(x + 0.5f, y, step, Con_FontH(), u, v, u + 1.0f/16, v + 1.0f/16, f);
        } else {
            R_DrawChar(x, y, flags, b, f);
            if (flags & UI_CONSOLE_BOLD) R_DrawChar(x + 1, y, flags, b, f);
        }
        x += step;
    }
    return x;
}

int Con_DrawText(int x, int y, int flags, const char *text)
{
    size_t remaining = text ? strlen(text) : 0;
    if (!remaining) return x;
    qhandle_t ru = con_ensure_ru_font();
    q2px_text_cursor_t cursor = {0};
    while (remaining) {
        byte glyph;
        bool decoded;
        size_t n = Q2PX_TextNext(text, remaining, &cursor,
                                con_cp_to_cp1251, &glyph, &decoded);
        byte provenance = decoded ? CON_GLYPH_CP1251 : 0;
        x = con_draw_string_dual(x, y, flags, 1, (const char *)&glyph,
                                 &provenance, con.charsetImage, ru);
        text += n;
        remaining -= n;
    }
    return x;
}

// Draw `len` bytes starting at `s`. Routes per-byte through the dual-
// font path. `cflags` is the parallel char_flags slice from
// consoleLine_t and may be NULL for text that originates outside
// con.text[] — see con_draw_string_dual for routing semantics.
//
// Deliberately independent of cl_console_utf8_ru: the cvar controls
// *text-language selection* (status_ru / desc_ru / picker title), not
// glyph-path routing. Making rendering unconditional keeps the live
// RU/EN switch safe: whatever bytes are already in con.text[] render
// with the font matching their per-glyph class (CP1251 origin flag),
// not with a wholesale >=0x80 heuristic — so legacy high-byte Quake
// strings do not misrender as mojibake in RU mode.
//
// Atlas-missing fallback: if the supplementary atlas failed to load,
// collapse to plain R_DrawString so legacy high-byte content stays
// readable via stock conchars.
static int con_draw_string(int x, int y, int flags, int len,
                           const char *s, const byte *cflags)
{
    qhandle_t ru = con_ensure_ru_font();
    if (ru)
        return con_draw_string_dual(x, y, flags, len, s, cflags,
                                    con.charsetImage, ru);
    return R_DrawString(x, y, flags, len, s, con.charsetImage);
}

static int con_version_width(const char *text, int len) { return len * Con_FontW(); }
static void con_version_draw(int x, int y, int len, const char *text)
{ con_draw_string(x, y, 0, len, text, NULL); }

/* Q2PRO-X 1.4 2026-06-11 — draw a NUL-terminated C string (NOT a con.text[]
 * slice) through the dual-font path.  con_draw_string_dual loops `i < len` and
 * does NOT stop at NUL (unlike legacy R_DrawString's `while (maxlen-- && *s)`),
 * so callers that passed con.linewidth as the length for a short local buffer
 * drew uninitialized stack bytes past the NUL as garbage glyphs (high bytes
 * read as CP1251/pseudographics mojibake) — the loading/download status line
 * trailing into the version area.  Use the ACTUAL string length, bounded by the
 * console width.  Use this ONLY for ad-hoc C strings; con.text[] paths keep
 * their intentional fixed lengths. */
static int con_draw_cstring(int x, int y, int flags, const char *s)
{
    int len = s ? (int)strlen(s) : 0;
    if (len > con.linewidth)
        len = con.linewidth;
    return con_draw_string(x, y, flags, len, s, NULL);
}

/* Draw one raw Quake conchars glyph without letting the byte value select the
 * CP1251 atlas.  The classic download bar uses 0x80..0x83 as graphic cells,
 * not as text.  Modern console typography still owns the surrounding line,
 * so stretch only these stock cells to its active width/height. */
static int con_draw_stock_glyph(int x, int y, int flags, int c)
{
    if (ConFont_ModernEnabled()) {
        R_DrawCharStretch(x, y, Con_FontW(), Con_FontH(), flags, c,
                          con.charsetImage);
    } else {
        R_DrawChar(x, y, flags, c, con.charsetImage);
    }
    return x + Con_FontW();
}

/*
==============================================================================

DRAWING

==============================================================================
*/

static void Con_ApplyColor(byte color)
{
    switch (color) {
    case CON_STYLE_COLOR_BASE + CON_STYLE_BODY:
        R_ClearColor();
        break;
    case CON_STYLE_COLOR_BASE + CON_STYLE_CHAT:
        R_SetColor(MakeColor(128, 235, 128, 255));
        break;
    case CON_STYLE_COLOR_BASE + CON_STYLE_EVENT_NAME:
        R_SetColor(MakeColor(255, 241, 176, 255));
        break;
    case CON_STYLE_COLOR_BASE + CON_STYLE_FRAG_OPPONENT:
        R_SetColor(FragFeed_NameColor());
        break;
    case CON_STYLE_COLOR_BASE + CON_STYLE_ENGINE:
        R_SetColor(MakeColor(183, 161, 238, 255));
        break;
    case CON_STYLE_COLOR_BASE + CON_STYLE_STATUS:
    case COLOR_CYAN:
        R_SetColor(MakeColor(120, 207, 229, 255));
        break;
    case COLOR_YELLOW:
        R_SetColor(MakeColor(232, 190, 105, 255));
        break;
    case COLOR_RED:
        R_SetColor(MakeColor(240, 124, 130, 255));
        break;
    case COLOR_ALT:
    case COLOR_NONE:
        R_ClearColor();
        break;
    default:
        R_SetColor(colorTable[color & 7]);
        break;
    }
}

static void Con_DrawChatBackground(int x, int y, int columns, const char *s,
                                   const byte *flags, float alpha)
{
    if (alpha <= 0) return;
    /* Explicit RGBA is independent of the preceding text tint. The caller
     * combines con_alpha with the notify fade, so con_alpha 0 hides the band.
     * Keep the band's height inside this row: neighbouring system text must
     * never be covered. Stored glyph flags also cover wrapped continuations. */
    for (int i = 0; i < columns && s[i];) {
        if (!(flags[i] & CON_STYLE_BACKDROP)) { i++; continue; }
        int begin = i++;
        while (i < columns && s[i] && (flags[i] & CON_STYLE_BACKDROP)) i++;
        R_DrawFill32(x + begin * Con_FontW() - 2, y,
                     (i - begin) * Con_FontW() + 4, Con_FontH(),
                     MakeColor(72, 80, 90, (int)(255 * alpha)));
    }
}

static int Con_DrawLineSlice(int v, int row, float alpha, bool notify,
                            int start, int columns, int left)
{
    const consoleLine_t *line = &con.text[row & CON_TOTALLINES_MASK];
    const char *s = line->text;
    const byte *cc = line->char_color;
    const byte *cf = line->char_flags;
    int x = left + Con_FontW();
    int w = min(columns, CON_LINEWIDTH - start);
    int ts_len = start ? 0 : min(line->ts_len, w);
    s += start;
    cc += start;
    cf += start;

    /* Draw before all text, including timestamps, so padding cannot obscure
     * an already drawn glyph. Notify does not display the timestamp prefix. */
    Con_DrawChatBackground(x + (notify ? 0 : ts_len * Con_FontW()), v,
                           w - ts_len, s + ts_len, cf + ts_len,
                           alpha * Cvar_ClampValue(con_alpha, 0, 1));

    if (!notify) Con_SelectionDraw(row, start, w, x, v);
    if (notify) {
        s += ts_len;
        cc += ts_len;
        cf += ts_len;
        w -= ts_len;
    } else if (ts_len) {
        R_SetColor(con.ts_color.u32);
        R_SetAlpha(alpha);
        x = con_draw_string(x, v, 0, ts_len, s, cf);
        s += ts_len;
        cc += ts_len;
        cf += ts_len;
        w -= ts_len;
    }
    if (w < 1)
        return x;

    /* Q2PRO-X: render contiguous same-colour runs of characters so a
     * single logical line can carry multiple colours. Char_color
     * sentinel 0xFF means "inherit line->color" — used by legacy
     * callers that only ever set one colour per line. */
    int i = 0;
    while (i < w && s[i]) {
        byte run_color = (cc[i] == 0xFF) ? (byte)line->color : cc[i];
        int j = i + 1;
        while (j < w && s[j]) {
            byte c = (cc[j] == 0xFF) ? (byte)line->color : cc[j];
            if (c != run_color || ((cf[j] ^ cf[i]) & (CON_STYLE_BOLD | CON_STYLE_TINT)))
                break;
            j++;
        }
        int flags = (run_color == COLOR_ALT) ? UI_ALTCOLOR : 0;
        if (cf[i] & CON_STYLE_BOLD) flags |= UI_CONSOLE_BOLD;
        if (cf[i] & CON_STYLE_TINT) flags |= UI_IGNORECOLOR;
        Con_ApplyColor(run_color);
        R_SetAlpha(alpha);
        x = con_draw_string(x, v, flags, j - i, s + i, cf + i);
        i = j;
    }

    return x;
}

static int Con_DrawLine(int v, int row, float alpha, bool notify)
{
    return Con_DrawLineSlice(v, row, alpha, notify, 0, con.linewidth, 0);
}

/* Q2PRO-X 2026-04-26: was a #define using CONCHAR_HEIGHT (8) which baked
 * in a 26px reserved area at the bottom of the console for the input
 * prompt + clock + version row.  Now scales with Con_FontH() so SF mode
 * (16px line height) gets proportional breathing room. */
static int con_prestep(void)
{
    int h = Con_FontH();
    return h * 3 + h / 4;
}

/* Q2PRO-X 2026-04-26: console-local input-field draw that mirrors
 * IF_Draw()'s scroll/cursor logic but routes through con_draw_string
 * (modern SF or legacy conchars depending on cl_console_font_mode).
 * Cursor x advances at Con_FontW() so the blinking cursor lands on the
 * right glyph in SF mode where the cell is 10px instead of 8.  Returns
 * x of the rightmost drawn character (matches IF_Draw return). */
static int con_draw_input_field(const inputField_t *field, int x, int y,
                                int flags)
{
    if (!field->maxChars || !field->visibleChars)
        return 0;

    const char *text = field->text;
    size_t cursorPos = field->cursorPos;
    size_t offset = 0;

    if (cursorPos >= field->visibleChars) {
        cursorPos = field->visibleChars - 1;
        offset = field->cursorPos - cursorPos;
    }

    int len = (int)strnlen(text + offset, field->visibleChars);
    int ret = con_draw_string(x, y, flags, len, text + offset, NULL);

    if ((flags & UI_DRAWCURSOR) && (com_localTime & BIT(8))) {
        int cur_byte = Key_GetOverstrikeMode() ? 11 : '_';
        int cx = x + (int)cursorPos * Con_FontW();
        if (Con_FontDrawByte(cx, y, flags, cur_byte) < 0)
            R_DrawChar(cx, y, flags, cur_byte, con.charsetImage);
    }

    return ret;
}

/*
================
Con_DrawNotify

Draws the last few lines of output transparently over the game top
================
*/
static void Con_DrawNotify(void)
{
    int     v;
    const char  *text;
    int     i, j;
    unsigned    time;
    int     skip;
    float   alpha;

    // only draw notify in game
    if (cls.state != ca_active) {
        return;
    }
    if (cls.key_dest & (KEY_MENU | KEY_CONSOLE)) {
        return;
    }
    if (con.currentHeight) {
        return;
    }

    j = con_notifylines->integer;
    if (j > CON_TIMES) {
        j = CON_TIMES;
    }

    v = 0;
    for (i = con.current - j + 1; i <= con.current; i++) {
        if (i < 0)
            continue;
        time = con.times[i & CON_TIMES_MASK];
        if (time == 0)
            continue;
        // alpha fade the last string left on screen
        alpha = SCR_FadeAlpha(time, con_notifytime->integer, 300);
        if (!alpha)
            continue;
        if (v || i != con.current) {
            alpha = 1;  // don't fade
        }

        Con_DrawLine(v, i, alpha, true);

        v += Con_FontH();
    }

    R_ClearColor();

    if (cls.key_dest & KEY_MESSAGE) {
        if (con.chat == CHAT_TEAM) {
            text = "say_team:";
            skip = 11;
        } else {
            text = "say:";
            skip = 5;
        }

        /* Q2PRO-X 2026-04-26: route chat header through con_draw_string so
         * it picks up the SF console font in modern mode (and stock
         * conchars otherwise).  Cell width tracked by Con_FontW(). */
        con_draw_string(Con_FontW(), v, 0, (int)strlen(text), text, NULL);
        con.chatPrompt.inputLine.visibleChars = con.linewidth - skip + 1;
        con_draw_input_field(&con.chatPrompt.inputLine, skip * Con_FontW(),
                             v, UI_DRAWCURSOR);
    }
}

/*
================
Con_DrawSolidConsole

Draws the console with the solid background
================
*/
static int con_translate_button_x(int console_width, int button_width,
                                  int font_width, float console_scale,
                                  float hud_scale, bool in_game)
{
    /* Same reserve as live timers, but left rather than below. Console and
     * server HUD can have different scales: convert through content pixels. */
    int inset = in_game && hud_scale > 0
        ? (int)ceilf(Q2PX_MOD_HUD_TOPRIGHT_INSET * console_scale / hud_scale) : 0;
    return console_width - button_width - font_width - inset;
}

#include "console_categories_view.inc"
#include "console_interaction.inc"

static void Con_DrawSolidConsole(void)
{
    int             i, x, y;
    int             rows;
    const char      *text;
    int             row;
    char            buffer[CON_LINEWIDTH];
    int             vislines;
    float           alpha;
    int             widths[2];

    con_view.count = 0;
    vislines = con.vidHeight * con.currentHeight;
    CTO_SetConsoleButton(0, 0, 0, 0, con.scale);
    memset(&con_categories_button, 0, sizeof(con_categories_button));
    memset(&con_suggestions_button, 0, sizeof(con_suggestions_button));
    if (vislines <= 0)
        return;

    if (vislines > con.vidHeight)
        vislines = con.vidHeight;

// setup transparency
    if (cls.state >= ca_active && con_alpha->value) {
        alpha = Con_FadeAlpha();
        R_SetAlpha(alpha * Cvar_ClampValue(con_alpha, 0, 1));
    }

// draw the background
    if (cls.state < ca_active || con_alpha->value) {
        R_DrawKeepAspectPic(0, vislines - con.vidHeight,
                            con.vidWidth, con.vidHeight, con.backImage);
    }

// draw the text
    int prestep = con_prestep();
    int fw = Con_FontW();
    int fh = Con_FontH();
    con_visible_row_t *visible = con_view.rows;
    rows = Con_BuildVisibleRows(visible, CON_TOTALLINES);
    y = vislines - prestep;

// draw arrows to show the buffer is backscrolled
    if (con.display != con.current && y >= con_text_top) {
        R_SetColor(U32_RED);
        for (i = 1; i < (con.vidWidth - con_text_left) / fw / 2; i += 4) {
            int ax = con_text_left + i * fw;
            if (Con_FontDrawByte(ax, y, 0, '^') < 0)
                R_DrawChar(ax, y, 0, '^', con.charsetImage);
        }

        y -= fh;
    }

// draw from the bottom up
    R_ClearColor();
    con_view.count = rows;
    con_view.bottom = y + fh;
    if (con_sel.dragging && (!(cls.key_dest & KEY_CONSOLE) || CTO_IsActive() ||
                             Key_ConsoleCovered() || !Key_IsDown(K_MOUSE1)))
        con_sel.dragging = false;
    if (con_sel.dragging && con_view.display != con.display)
        Con_SelectionMove();
    con_view.display = con.display;
    widths[0] = widths[1] = 0;
    for (i = 0; i < rows; i++) {
        x = Con_DrawLineSlice(y, visible[i].row, 1, false,
                              visible[i].start, visible[i].columns, con_text_left);
        if (i < 2) {
            widths[i] = x;
        }

        y -= fh;
    }

    R_ClearColor();

    // draw the download bar
    if (cls.download.current) {
        char pos[16], suf[32];
        int n, j;
        int bar_start, bar_end;

        if ((text = strrchr(cls.download.current->path, '/')) != NULL)
            text++;
        else
            text = cls.download.current->path;

        Com_FormatSizeLong(pos, sizeof(pos), cls.download.position);
        n = 4 + Q_scnprintf(suf, sizeof(suf), " %d%% (%s)", cls.download.percent, pos);

        // figure out width
        x = con.linewidth;
        y = x - strlen(text) - n;
        i = x / 3;
        if (strlen(text) > i) {
            y = x - i - n - 3;
            memcpy(buffer, text, i);
            buffer[i] = 0;
            strcat(buffer, "...");
        } else {
            strcpy(buffer, text);
        }
        strcat(buffer, ": ");
        i = strlen(buffer);
        bar_start = i;
        buffer[i++] = '\x80';
        // where's the dot go?
        n = y * cls.download.percent / 100;
        for (j = 0; j < y; j++) {
            if (j == n) {
                buffer[i++] = '\x83';
            } else {
                buffer[i++] = '\x81';
            }
        }
        buffer[i++] = '\x82';
        bar_end = i;
        buffer[i] = 0;

        Q_strlcat(buffer, suf, sizeof(buffer));

        /* Draw the text through normal console typography, but keep the
         * classic 0x80..0x83 progress cells on stock conchars.  Passing this
         * mixed buffer with NULL glyph flags makes those high bytes look like
         * CP1251 in both console font modes. */
        y = vislines - prestep + fh * 2;
        x = con_draw_string(fw, y, 0, bar_start, buffer, NULL);
        for (i = bar_start; i < bar_end; i++)
            x = con_draw_stock_glyph(x, y, 0, (byte)buffer[i]);
        con_draw_string(x, y, 0, (int)strlen(buffer) - bar_end,
                        buffer + bar_end, NULL);
        HTTP_DownloadProgressDrawn(cls.download.current);
    } else if (cls.state == ca_loading) {
        // draw loading state
        switch (con.loadstate) {
        case LOAD_MAP:
            text = cl.configstrings[cl.csr.models + 1];
            break;
        case LOAD_MODELS:
            text = "models";
            break;
        case LOAD_IMAGES:
            text = "images";
            break;
        case LOAD_CLIENTS:
            text = "clients";
            break;
        case LOAD_SOUNDS:
            text = "sounds";
            break;
        case LOAD_SHADERS:
            text = "shaders";
            break;
        default:
            text = NULL;
            break;
        }

        if (text) {
            Q_snprintf(buffer, sizeof(buffer), "Loading %s...", text);

            /* Q2PRO-X 1.4 Phase 4 — append a shader compile / cache-load
             * progress readout while the ca_loading prewarm hook drives chunks.
             * The numbers come from the refresh layer (client -> refresh read
             * only); refresh never repaints. */
            if (con.loadstate == LOAD_SHADERS) {
                extern bool R_ShaderPrewarmGetProgress(int *cur, int *total, const char **label);
                extern bool R_ShaderPrewarmProgressEnabled(void);
                extern bool R_ShaderPrewarmIsCompiling(void);
                extern bool R_ShaderPrewarmCurrentIsProgram(void);
                extern int R_ShaderPrewarmGetActiveProgramGroups(
                    const char *const **labels, int *total_programs);
                int cur = 0, tot = 0;
                const char *lbl = NULL;
                if (R_ShaderPrewarmProgressEnabled()
                 && R_ShaderPrewarmGetProgress(&cur, &tot, &lbl) && tot > 0) {
                    int pct = (int)(((long)cur * 100) / tot);
                    /* P5 2026-06-07 — a named resource step (cloud noise, star
                     * buffers, meteor/comet buffers, flashlight shadow FBO,
                     * D4-C CPU copy) is NOT a shader compile.  Show its phase
                     * label instead of mislabeling it "shaders" (Codex P5). */
                    bool is_shader = R_ShaderPrewarmCurrentIsProgram();
                    if (is_shader) {
                        /* P3 — "Compiling" cold (from source), "Loading" warm
                         * (restoring cached binaries). */
                        const char *verb = R_ShaderPrewarmIsCompiling() ? "Compiling" : "Loading";
                        const char *const *active_groups = NULL;
                        int active_count = 0;
                        int group_count = R_ShaderPrewarmGetActiveProgramGroups(
                            &active_groups, &active_count);
                        if (active_count > 1) {
                            Q_snprintf(buffer, sizeof(buffer),
                                       "%s %d programs (%s)... %d%% (%d/%d)",
                                       verb, active_count,
                                       (group_count > 0 && active_groups
                                        && active_groups[0])
                                           ? active_groups[0] : "?",
                                       pct, cur, tot);
                        } else {
                            Q_snprintf(buffer, sizeof(buffer),
                                       "%s %s... %d%% (%d/%d)",
                                       verb, (lbl && *lbl) ? lbl : "shaders",
                                       pct, cur, tot);
                        }
                    } else {
                        Q_snprintf(buffer, sizeof(buffer),
                                   "Preparing %s... %d%% (%d/%d)", lbl, pct, cur, tot);
                    }
                }
            }

            // draw it — ad-hoc buffer, see note above (con_draw_cstring bounds
            // the length to the real string so no garbage trails the status).
            y = vislines - prestep + fh * 2;
            con_draw_cstring(fw, y, 0, buffer);
        }
    }

// draw the input prompt, user text, and cursor if desired
    x = 0;
    if (cls.key_dest & KEY_CONSOLE) {
        y = vislines - prestep + fh;

        /* draw command prompt — single byte routed through Con_FontDrawByte
         * so it picks up the SF arrow/hash glyph in modern mode. */
        i = con.mode == CON_REMOTE ? '#' : 17;
        R_SetColor(U32_YELLOW);
        if (Con_FontDrawByte(fw, y, 0, i) < 0)
            R_DrawChar(fw, y, 0, i, con.charsetImage);
        R_ClearColor();

        // draw input line (prompt/command editor stays ASCII-only per
        // the branch scope guard — no Russian console input).
        x = con_draw_input_field(&con.prompt.inputLine, 2 * fw, y,
                                 UI_DRAWCURSOR);
    }

#define APP_VERSION APPLICATION " " BRAND_VERSION

    int ver_chars = (int)(sizeof(APP_VERSION) - 1);  /* exclude trailing NUL */
    /* +1 cell of right padding matches legacy VER_WIDTH which used
     * sizeof(APP_VERSION) (NUL-inclusive) * CONCHAR_WIDTH. */
    int ver_width = (ver_chars + 1) * fw;

    y = vislines - prestep + fh;
    row = 0;
    // shift version upwards to prevent overdraw
    if (x > con.vidWidth - ver_width - fw) {
        y -= fh;
        row++;
    }

    R_SetColor(U32_CYAN);

// draw clock
    if (con_clock->integer) {
        int clock_chars = Com_Time_m(buffer, sizeof(buffer)) + 1;
        int clock_w = clock_chars * fw;
        if (widths[row] + clock_w + fw <= con.vidWidth) {
            /* render right-aligned by anchoring at vidWidth - width.  Drop
             * the trailing space the legacy code added via padding by
             * starting one cell earlier. */
            con_draw_string(con.vidWidth - clock_w, y - fh, 0,
                            clock_chars - 1, buffer, NULL);
        }
    }

// draw version (ASCII-only by construction — APP_VERSION is a build
// constant; in modern mode it renders through SF, in legacy through
// stock conchars, both via con_draw_string).
    if (!row || widths[0] + ver_width + fw <= con.vidWidth) {
        MenuColors_DrawVersion(con.vidWidth - ver_width, y, fh, APP_VERSION,
                               con_version_width, con_version_draw);
    }

    Con_DrawSuggestions(vislines - prestep + fh);

    /* Console font/scale/fade, not the translation window's opacity. */
    if (cls.key_dest & KEY_CONSOLE) {
        const char *label = CL_RussianDisplayEnabled()
            ? "\xCF\xE5\xF0\xE5\xE2\xE5\xF1\xF2\xE8" : "Translate";
        int bw = ConButtons_Width(strlen(label),fw,CON_TOOLBAR_TEXT_ZOOM);
        int bh = ConButtons_Height(fh,CON_TOOLBAR_TEXT_ZOOM,1);
        int bx = con_translate_button_x(con.vidWidth, bw, fw, con.scale,
                                        SCR_GetHudScale(), cls.state >= ca_active);
        int by = 2;
        float a = cls.state >= ca_active
            ? Con_FadeAlpha()*Cvar_ClampValue(con_alpha,0,1) : 1.0f;
        a = ConButtons_Alpha(a);
        Con_DrawCategories(a);
        color_t toolbar_color = {.u32=MenuColors_Get(MENU_COLOR_CON_TOOLBAR,MakeColor(35,72,82,255))};
        if (Con_TranslatorAllowed() && bx >= 0 && by + bh <= vislines) {
            Con_DrawButton((con_tab_rect_t){bx,by,bw,bh},label,
                            CON_TOOLBAR_TEXT_ZOOM,toolbar_color.u8,false,a);
            CTO_SetConsoleButton(bx, by, bw, bh, con.scale);
        }
        char category_label[64];
        static const char *const en[] = {"Categories: off", "Categories: top", "Categories: left"};
        static const char *const ru[] = {"Категории: выкл.", "Категории: сверху", "Категории: слева"};
        Con_LabelText(CL_RussianDisplayEnabled() ? ru[Con_CategoryMode()] : en[Con_CategoryMode()],
                      category_label, sizeof(category_label));
        int cbw = ConButtons_Width(strlen(category_label),fw,CON_TOOLBAR_TEXT_ZOOM);
        int cbx = bx - cbw - CON_BUTTON_GAP;
        if (cbx >= 0 && by + bh <= vislines) {
            Con_DrawButton((con_tab_rect_t){cbx,by,cbw,bh},category_label,
                            CON_TOOLBAR_TEXT_ZOOM,toolbar_color.u8,Con_CategoryMode()!=0,a);
            con_categories_button = (con_tab_rect_t){cbx, by, cbw, bh};
            char hints[48];
            bool enabled = con_suggestions->integer != 0;
            con_suggestions_button = Con_SuggestionsButtonRect(con_categories_button, hints, sizeof(hints));
            if (con_suggestions_button.w > 0)
                Con_DrawButton(con_suggestions_button, hints, CON_TOOLBAR_TEXT_ZOOM,
                               toolbar_color.u8, enabled, a);
        }
    }

    // restore rendering parameters
    R_ClearColor();
}

int Con_GetVisibleChatIds(uint64_t *out, int capacity, int *omitted)
{
    if (omitted)
        *omitted = 0;
    if (!out || capacity <= 0 || con.currentHeight <= 0 || !Con_TranslatorAllowed())
        return 0;

    int vislines = con.vidHeight * con.currentHeight;
    if (vislines <= 0)
        return 0;
    if (vislines > con.vidHeight)
        vislines = con.vidHeight;

    con_visible_row_t visible[CON_TOTALLINES];
    int rows = Con_BuildVisibleRows(visible, q_countof(visible));
    if (rows <= 0)
        return 0;

    uint64_t seen[CON_TOTALLINES];
    int total = 0;
    /* Keep newest within the API budget, then restore chronological order. */
    for (int row = 0; row < rows; row++) {
        uint64_t id = con.text[visible[row].row & CON_TOTALLINES_MASK].chat_id;
        if (!id)
            continue;
        bool duplicate = false;
        for (int i = 0; i < total; i++) {
            if (seen[i] == id) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            seen[total++] = id;
    }
    int count = min(total, capacity);
    for (int i = 0; i < count; i++)
        out[i] = seen[count - i - 1];
    if (omitted)
        *omitted = total - count;
    return count;
}

//=============================================================================

/*
==================
Con_RunConsole

Scroll it up or down
==================
*/
void Con_RunConsole(void)
{
    if (cls.disable_screen) {
        con.destHeight = con.currentHeight = 0;
        return;
    }

    if (!(cls.key_dest & KEY_MENU)) {
        if (cls.state == ca_disconnected) {
            // draw fullscreen console
            con.destHeight = con.currentHeight = 1;
            return;
        }
        if (cls.state > ca_disconnected && cls.state < ca_active) {
            // draw half-screen console
            con.destHeight = con.currentHeight = max(0.5f,Con_CategoryMinHeight());
            return;
        }
    }

// decide on the height of the console
    if (cls.key_dest & KEY_CONSOLE) {
        con.destHeight = Cvar_ClampValue(con_height, 0.1f, 1);
        float minimum=Con_CategoryMinHeight();
        con.destHeight=max(con.destHeight,minimum);
        con.currentHeight=max(con.currentHeight,minimum);
    } else {
        con.destHeight = 0;             // none visible
    }

    if (con_speed->value <= 0) {
        con.currentHeight = con.destHeight;
        return;
    }

    CL_AdvanceValue(&con.currentHeight, con.destHeight, con_speed->value);
}

/*
==================
SCR_DrawConsole
==================
*/
void Con_DrawConsole(void)
{
    R_SetScale(con.scale);
    Con_DrawSolidConsole();
    Con_DrawNotify();
    R_SetScale(1.0f);
}


/*
==============================================================================

            LINE TYPING INTO THE CONSOLE AND COMMAND COMPLETION

==============================================================================
*/

static void Con_Say(const char *msg)
{
    CL_ClientCommand(va("say%s \"%s\"", con.chat == CHAT_TEAM ? "_team" : "", msg));
}

// don't close console after connecting
static void Con_InteractiveMode(void)
{
    if (con.mode == CON_POPUP) {
        con.mode = CON_DEFAULT;
    }
}

/* Q2PRO-X 2026-04-28: prompt-echo printer that converts CP1251 input-
 * field bytes to UTF-8 before handing them to Con_Print.
 *
 * Console / chat input fields hold CP1251 (single byte per Cyrillic
 * letter) by Q2PRO-X input-layer contract — see Q2PROX_Cp1251FromCodepoint
 * in ru_input.c and the IF_TextEvent boundary in common/field.c.  Plain
 * Con_Printf("]%s\n", cmd) hands those CP1251 bytes to Con_Print, which
 * (post-2026-04-28 anticheat fix) treats unflagged high bytes as legacy
 * Quake high-bit glyphs in the modern SF console font path and strips
 * b & 0x7F — turning `Привет` into `Ophber`.
 *
 * The fix is targeted: only user prompt text is converted here.  Server /
 * plugin Con_Print() messages keep the legacy raw high-bit semantics
 * (e.g. OpenTDM AntiCheat / NoCheat tint prefix renders as readable
 * ASCII rather than Cyrillic mojibake).  ASCII-only commands take the
 * unchanged path. */
static void Con_PrintPromptEcho(const char *cmd, bool chat)
{
    con_prompt_echo = true;
    con_prompt_chat = chat;
    if (!cmd) {
        Con_Printf("]\n");
        con_prompt_echo = false;
        con_prompt_chat = false;
        return;
    }
    if (Q2PROX_HasCyrillic(cmd)) {
        char utf8[MAX_FIELD_TEXT * 3 + 8];
        Q2PROX_Cp1251ToUtf8(cmd, utf8, sizeof(utf8));
        Con_Printf("]%s\n", utf8);
    } else {
        Con_Printf("]%s\n", cmd);
    }
    con_prompt_echo = false;
    con_prompt_chat = false;
}

static bool Con_SubmitIsChat(const char *text, bool auto_chat)
{
    if (auto_chat)
        return true;

    /* Use command tokens, not rendered text/nicknames. A mixed command line
     * retains its command echo; only a single say/say_team is a chat submit. */
    bool quoted = false;
    for (const char *p = text; *p; p++) {
        if (*p == '"') quoted = !quoted;
        if (!quoted && (*p == ';' || *p == '\n')) return false;
    }
    char token[MAX_QPATH];
    COM_ParseToken(&text, token, sizeof(token));
    if (!Q_stricmp(token, "cmd"))
        COM_ParseToken(&text, token, sizeof(token));
    return !Q_stricmp(token, "say") || !Q_stricmp(token, "say_team");
}

/* Q2PRO-X 2026-10-03 (PO: commands get console hints like cvars do).  A
 * command typed alone at the prompt prints its bilingual description and
 * syntax under the echo.  Only this interactive submit path calls it, so a
 * bind or a config running the same command stays silent, and the command is
 * queued exactly as before. */
static void Con_PrintCommandHint(const char *line)
{
    char name[MAX_QPATH];
    const char *desc = NULL, *usage = NULL;
    bool ru = CL_RussianDisplayEnabled();
    size_t len;

    while (*line == ' ' || *line == '\t')
        line++;
    len = strcspn(line, " \t;");
    if (!len || len >= sizeof(name) || line[len + strspn(line + len, " \t")])
        return;     /* arguments or a second command: not a bare lookup */
    memcpy(name, line, len);
    name[len] = 0;
    if (!Cmd_Exists(name) || !Q2PX_CmdCatalog_Describe(name, ru, &desc, &usage))
        return;
    if (desc && *desc) {
        Com_SetColor(COLOR_GREEN);
        Com_Printf("    %s\n", desc);
    }
    if (usage && *usage && strcmp(usage, name)) {
        Com_SetColor(COLOR_CYAN);
        Com_Printf("    %s %s\n", ru ? "синтаксис:" : "usage:", usage);
    }
    Com_SetColor(COLOR_NONE);
}

static void Con_ActionInternal(void)
{
    bool typed_command = false;

    const char *cmd = Prompt_Action(&con.prompt);

    Con_InteractiveMode();

    if (!cmd) {
        Con_Printf("]\n");
        return;
    }
    /* Only an explicitly submitted console line counts, never server
     * stufftext/config execution. The command itself stays private/local. */
    CL_OTX_ConsoleActivity();

    /* Q2PRO-X 2026-04-27 Phase 3: /en async translation. Recognized
     * before Phase 2 prepare so the user-typed Cyrillic reaches the
     * provider verbatim instead of being transliterated first. The
     * translate module fires an HTTP request and writes the English
     * result into the prompt asynchronously; we still echo the
     * original line locally and return without forwarding. */
    if (Q2PROX_Translate_TryHandle(cmd)) {
        Con_PrintPromptEcho(cmd, false);
        return;
    }

    // backslash text are commands, else chat
    int backslash = cmd[0] == '\\' || cmd[0] == '/';

    /* Q2PRO-X 2026-04-27 Phase 4 (re-ordered per cvar-browser
     * follow-up TZ §1.1): exact slash-prefixed quick aliases run
     * BEFORE the RU-text safety prepare. Without this `/видео`
     * went through Phase 2, became `/video`, and asked for a
     * second Enter — wrong UX.  Quick aliases stay one-token
     * exact, case-insensitive across ASCII / CP1251, so longer
     * lines like `/say Привет` still fall through to Phase 2. */
    if (backslash && Q2PROX_QuickAlias_Try(cmd + backslash)) {
        Con_PrintPromptEcho(cmd, false);
        return;
    }

    /* Q2PRO-X 2026-04-27 Phase 2: Russian-text safety. If the line
     * contains Cyrillic, transliterate to ASCII and place the result
     * back into the prompt for confirmation. Do not forward. The
     * second Enter on the now-ASCII line goes through this same
     * function with no Cyrillic and is forwarded normally. Explicit
     * /say, /say_team, /cmd say and /cmd say_team prefixes are
     * preserved verbatim — the engine never auto-inserts a say
     * prefix on its own. */
    {
        char prepared[MAX_FIELD_TEXT];
        if (Q2PROX_RuPrepareConsoleSubmit(cmd, prepared, sizeof(prepared))) {
            IF_Replace(&con.prompt.inputLine, prepared);
            Con_PrintPromptEcho(cmd, Con_SubmitIsChat(cmd + backslash,
                !backslash && cls.state == ca_active &&
                (con_auto_chat->integer == CHAT_DEFAULT || con_auto_chat->integer == CHAT_TEAM)));
            Con_Printf("(prepared as ASCII; press Enter to send)\n");
            return;
        }
    }

    if (con.mode == CON_REMOTE) {
        CL_SendRcon(&con.remoteAddress, con.remotePassword, cmd + backslash);
    } else {
        if (!backslash && cls.state == ca_active) {
            switch (con_auto_chat->integer) {
            case CHAT_DEFAULT:
                Cbuf_AddText(&cmd_buffer, "cmd say ");
                break;
            case CHAT_TEAM:
                Cbuf_AddText(&cmd_buffer, "cmd say_team ");
                break;
            }
        }
        Cbuf_AddText(&cmd_buffer, cmd + backslash);
        Cbuf_AddText(&cmd_buffer, "\n");
        typed_command = backslash || cls.state != ca_active ||
            (con_auto_chat->integer != CHAT_DEFAULT && con_auto_chat->integer != CHAT_TEAM);
    }

    Con_PrintPromptEcho(cmd, con.mode != CON_REMOTE && Con_SubmitIsChat(cmd + backslash,
        !backslash && cls.state == ca_active &&
        (con_auto_chat->integer == CHAT_DEFAULT || con_auto_chat->integer == CHAT_TEAM)));
    if (typed_command)
        Con_PrintCommandHint(cmd + backslash);

    if (cls.state == ca_disconnected) {
        // force an update, because the command may take some time
        SCR_UpdateScreen();
    }
}

static void Con_Action(void)
{
    bool previous_output = Cmd_SetConsoleOutput(true);
    Con_ActionInternal();
    Cmd_SetConsoleOutput(previous_output);
}

/* Objective source/queue integration fixture, never a live chat submission.
 * Keep the running command buffer, prompt history and cvars intact. */
static void Con_CommandCategoriesFixture_f(void)
{
    if (cls.state != ca_disconnected) {
        Com_Printf("console_command_categories_fixture: requires disconnected client\n");
        return;
    }
    console_t *saved = Z_Malloc(sizeof(con));
    memcpy(saved, &con, sizeof(con));
    cmdbuf_t saved_buffer = cmd_buffer;
    cmdbuf_t *saved_current = cmd_current;
    bool saved_output = Cmd_SetConsoleOutput(false);
    bool old_server = con_server_print, old_echo = con_prompt_echo, old_chat_echo = con_prompt_chat;
    bool old_playback = cls.demo.playback;
    uint64_t old_chat_id = con_chat_message_id;
    int old_auto = con_auto_chat->integer, old_timestamps = con_timestamps->integer;
    int checks = 0, failures = 0;
#define CQ_CHECK(x) do { checks++; if (!(x)) failures++; } while (0)
    cmd_buffer = (cmdbuf_t){ .from = FROM_CONSOLE, .text = Z_Malloc(CMD_BUFFER_SIZE),
        .maxsize = CMD_BUFFER_SIZE, .exec = Cmd_ExecuteString };
    memset(con.text, 0, sizeof(con.text));
    memset(&con.prompt, 0, sizeof(con.prompt));
    IF_Init(&con.prompt.inputLine, 0, MAX_FIELD_TEXT - 1);
    con.prompt.printf = Con_Printf;
    con.current = con.display = con.x = 0;
    con.newline = '\r'; con.linewidth = 240; con.mode = CON_DEFAULT;
    con_server_print = con_prompt_echo = con_prompt_chat = false;
    con_chat_message_id = 0;
    /* Suppress activity/network paths; queued chat is inspected then cleared,
     * never dispatched. No map/server/demo is loaded by this fixture. */
    cls.state = ca_active; cls.demo.playback = true;
    Cvar_SetInteger(con_auto_chat, CHAT_DEFAULT, FROM_MENU);
    Cvar_SetInteger(con_timestamps, 0, FROM_MENU);
    const char *commands[] = {"/con_alpha", "/con_height", "/echo", "/echo first;wait;echo second"};
    for (int n = 0; n < q_countof(commands); n++) {
        int start = con.current;
        IF_Replace(&con.prompt.inputLine, commands[n]);
        Con_Action();
        CQ_CHECK(!Cmd_ConsoleOutputActive());
        Cbuf_Execute(&cmd_buffer);
        CQ_CHECK(!Cmd_ConsoleOutputActive());
        int printed = 0;
        for (int r = start; r <= con.current; r++) {
            consoleLine_t *line = &con.text[r & CON_TOTALLINES_MASK];
            if (!line->text[0]) continue;
            printed++;
            CQ_CHECK(line->categories == CON_CATEGORY(CON_TAB_COMMANDS));
            CQ_CHECK(!line->chat_id);
        }
        CQ_CHECK(printed >= (n < 2 ? 3 : 1));
        if (cmd_buffer.waitCount) {
            Con_Print("independent event during wait\n");
            CQ_CHECK(con.text[con.current & CON_TOTALLINES_MASK].categories == CON_CATEGORY(CON_TAB_SYSTEM));
            Cbuf_Frame(&cmd_buffer); Cbuf_Execute(&cmd_buffer);
            CQ_CHECK(con.text[con.current & CON_TOTALLINES_MASK].categories == CON_CATEGORY(CON_TAB_COMMANDS));
        }
        Cbuf_Clear(&cmd_buffer);
    }
    const char *chat[] = {"hi", "how are you", "/say hi", "/say_team hi", "/cmd say hello"};
    for (int n = 0; n < q_countof(chat); n++) {
        IF_Replace(&con.prompt.inputLine, chat[n]);
        Con_Action();
        CQ_CHECK(!Cmd_ConsoleOutputActive());
        CQ_CHECK(cmd_buffer.cursize > 0);
        consoleLine_t *line = &con.text[con.current & CON_TOTALLINES_MASK];
        CQ_CHECK(line->categories == CON_CATEGORY(CON_TAB_ALL));
        CQ_CHECK(!line->chat_id);
        Cbuf_Clear(&cmd_buffer); // intentionally never send the fixture text
        con_server_print = true; con_chat_message_id = 200 + n;
        Con_Print("player: actual received chat\n");
        line = &con.text[con.current & CON_TOTALLINES_MASK];
        CQ_CHECK(line->categories == CON_CATEGORY(CON_TAB_CHAT));
        CQ_CHECK(line->chat_id == 200 + n);
        con_server_print = false; con_chat_message_id = 0;
    }
    Con_Print("independent event after commands\n");
    CQ_CHECK(con.text[con.current & CON_TOTALLINES_MASK].categories == CON_CATEGORY(CON_TAB_SYSTEM));
    Prompt_Clear(&con.prompt);
    Z_Free(cmd_buffer.text);
    cmd_buffer = saved_buffer; cmd_current = saved_current;
    Cvar_SetInteger(con_auto_chat, old_auto, FROM_MENU);
    Cvar_SetInteger(con_timestamps, old_timestamps, FROM_MENU);
    memcpy(&con, saved, sizeof(con)); Z_Free(saved);
    cls.state = ca_disconnected; cls.demo.playback = old_playback;
    con_server_print = old_server; con_prompt_echo = old_echo; con_prompt_chat = old_chat_echo;
    con_chat_message_id = old_chat_id;
    Cmd_SetConsoleOutput(saved_output);
    Com_Printf("console_command_categories_fixture: checks=%d failures=%d result=%s\n",
               checks, failures, failures ? "FAIL" : "PASS");
#undef CQ_CHECK
}

static void Con_Paste(char *(*func)(void))
{
    char *cbd;

    Con_InteractiveMode();

    if (!func || !(cbd = func())) {
        return;
    }

    /* Q2PRO-X 2026-04-29: walk clipboard text as UTF-8.  Cyrillic and
     * any other non-ASCII codepoints reach the input field via
     * IF_TextEvent, which UTF-8-decodes per codepoint and converts to
     * CP1251 bytes the same way direct WM_CHAR typing does.  That's
     * why typed `/конфиг` and pasted `/конфиг` now produce the exact
     * same byte stream in con.prompt.inputLine — both resolve through
     * the Phase 4 quick-alias table on Enter, and translit prepare /
     * `/en` translation work on pasted Russian as well.
     *
     * We accumulate non-control bytes into `seg_buf` and flush them
     * through IF_TextEvent only at newline/tab/control boundaries,
     * never splitting in the middle of a multi-byte UTF-8 sequence.
     * Buffer is sized for worst-case UTF-8 expansion of a full input
     * field plus a small wrapper margin. */
    char seg_buf[MAX_FIELD_TEXT * 4 + 8];
    int  seg_len = 0;

#define CON_PASTE_FLUSH() do { \
    if (seg_len > 0) { \
        seg_buf[seg_len] = '\0'; \
        IF_TextEvent(&con.prompt.inputLine, seg_buf); \
        seg_len = 0; \
    } \
} while (0)

    for (const char *s = cbd; *s; s++) {
        unsigned char b = (unsigned char)*s;
        if (b == '\n') {
            CON_PASTE_FLUSH();
            /* Submit the line.  Same Con_Action path Enter takes —
             * Phase 4 quick-alias / Phase 2 translit prepare / `/en`
             * translation / final forward all run as if the user
             * had pressed Enter on the prompt content. */
            if (s[1])
                Con_Action();
            continue;
        }
        if (b == '\r' || b == '\t') {
            CON_PASTE_FLUSH();
            IF_CharEvent(&con.prompt.inputLine, ' ');
            continue;
        }
        if (b < 0x20 || b == 0x7f) {
            CON_PASTE_FLUSH();          /* drop other ASCII controls */
            continue;
        }
        if (seg_len < (int)sizeof(seg_buf) - 1)
            seg_buf[seg_len++] = (char)b;
    }
    CON_PASTE_FLUSH();

#undef CON_PASTE_FLUSH

    Z_Free(cbd);
}

// console lines are not necessarily NUL-terminated
static void Con_ClearLine(char *buf, int row)
{
    const consoleLine_t *line = &con.text[row & CON_TOTALLINES_MASK];
    const char *s = line->text + line->ts_len;
    int w = con.linewidth - line->ts_len;

    while (w-- > 0 && *s)
        *buf++ = *s++ & 127;
    *buf = 0;
}

static void Con_SearchUp(void)
{
    char buf[CON_LINEWIDTH + 1];
    const char *s = con.prompt.inputLine.text;
    int top = con.current - CON_TOTALLINES + 1;

    if (top < 0)
        top = 0;

    if (!*s)
        return;

    for (int row = con.display - 1; row >= top; row--) {
        if (!Con_RowMatches(row)) continue;
        Con_ClearLine(buf, row);
        if (Q_stristr(buf, s)) {
            con.display = row;
            break;
        }
    }
}

static void Con_SearchDown(void)
{
    char buf[CON_LINEWIDTH + 1];
    const char *s = con.prompt.inputLine.text;

    if (!*s)
        return;

    for (int row = con.display + 1; row <= con.current; row++) {
        if (!Con_RowMatches(row)) continue;
        Con_ClearLine(buf, row);
        if (Q_stristr(buf, s)) {
            con.display = row;
            break;
        }
    }
}

/*
====================
Key_Console

Interactive line editing and console scrollback
====================
*/
void Key_Console(int key)
{
    if (Key_IsDown(K_CTRL) && (key == 'c' || key == K_INS) && Con_CopySelection())
        return;
    if (Con_SuggestionKey(key))
        return;
    if (key == 'l' && Key_IsDown(K_CTRL)) {
        Con_Clear_f();
        return;
    }

    if (key == 'd' && Key_IsDown(K_CTRL)) {
        con.mode = CON_DEFAULT;
        return;
    }

    if (key == K_ENTER || key == K_KP_ENTER) {
        Con_Action();
        goto scroll;
    }

    if (key == 'v' && Key_IsDown(K_CTRL)) {
        if (vid)
            Con_Paste(vid->get_clipboard_data);
        goto scroll;
    }

    if ((key == K_INS && Key_IsDown(K_SHIFT)) || key == K_MOUSE3) {
        if (vid)
            Con_Paste(vid->get_selection_data);
        goto scroll;
    }

    if (key == K_TAB) {
        if (con_timestamps->integer)
            Con_CheckResize();
        if (!Prompt_CompleteAddress(&con.prompt))
            Prompt_CompleteCommand(&con.prompt, true);
        goto scroll;
    }

    if (key == 'r' && Key_IsDown(K_CTRL)) {
        Prompt_CompleteHistory(&con.prompt, false);
        goto scroll;
    }

    if (key == 's' && Key_IsDown(K_CTRL)) {
        Prompt_CompleteHistory(&con.prompt, true);
        goto scroll;
    }

    if (key == K_UPARROW && Key_IsDown(K_CTRL)) {
        Con_SearchUp();
        return;
    }

    if (key == K_DOWNARROW && Key_IsDown(K_CTRL)) {
        Con_SearchDown();
        return;
    }

    if (key == K_UPARROW || (key == 'p' && Key_IsDown(K_CTRL))) {
        Prompt_HistoryUp(&con.prompt);
        goto scroll;
    }

    if (key == K_DOWNARROW || (key == 'n' && Key_IsDown(K_CTRL))) {
        Prompt_HistoryDown(&con.prompt);
        goto scroll;
    }

    if (key == K_PGUP || key == K_MWHEELUP) {
        if (Con_CategoryMode()) {
            Con_ScrollRows(Key_IsDown(K_CTRL) ? -6 : -2);
            return;
        }
        if (Key_IsDown(K_CTRL)) {
            con.display -= 6;
        } else {
            con.display -= 2;
        }
        Con_CheckTop();
        return;
    }

    if (key == K_PGDN || key == K_MWHEELDOWN) {
        if (Con_CategoryMode()) {
            Con_ScrollRows(Key_IsDown(K_CTRL) ? 6 : 2);
            return;
        }
        if (Key_IsDown(K_CTRL)) {
            con.display += 6;
        } else {
            con.display += 2;
        }
        if (con.display > con.current) {
            con.display = con.current;
        }
        return;
    }

    if (key == K_HOME && Key_IsDown(K_CTRL)) {
        con.display = 0;
        Con_CheckTop();
        if (Con_CategoryMode()) {
            while (con.display < con.current && !Con_RowMatches(con.display)) con.display++;
        }
        return;
    }

    if (key == K_END && Key_IsDown(K_CTRL)) {
        con.display = con.current;
        return;
    }

    if (IF_KeyEvent(&con.prompt.inputLine, key)) {
        Prompt_ClearState(&con.prompt);
        Con_InteractiveMode();
    }

scroll:
    if (con_scroll->integer & 1) {
        con.display = con.current;
    }
}

void Char_Console(int key)
{
    /* Q2PRO-X 2026-04-27: swallow the first char that arrives right
     * after `toggleconsole` opened the console, so the toggle key
     * itself (`~` / `ё` / etc.) is not inserted into the prompt.
     * Phase 2 follow-up: bound the swallow to CON_SWALLOW_TOGGLE_MS
     * so a stale flag can't eat a real keystroke later. */
    if (con_swallow_toggle_char) {
        con_swallow_toggle_char = false;
        if (cls.realtime - con_swallow_toggle_time <= CON_SWALLOW_TOGGLE_MS)
            return;
    }
    if (IF_CharEvent(&con.prompt.inputLine, key)) {
        Con_InteractiveMode();
    }
}

void Char_ConsoleText(const char *utf8)
{
    if (con_swallow_toggle_char) {
        con_swallow_toggle_char = false;
        if (cls.realtime - con_swallow_toggle_time <= CON_SWALLOW_TOGGLE_MS)
            return;
    }
    if (IF_TextEvent(&con.prompt.inputLine, utf8)) {
        Prompt_ClearState(&con.prompt);
        Con_InteractiveMode();
    }
}

/*
====================
Key_Message
====================
*/
void Key_Message(int key)
{
    if (key == 'l' && Key_IsDown(K_CTRL)) {
        IF_Clear(&con.chatPrompt.inputLine);
        return;
    }

    if (key == K_ENTER || key == K_KP_ENTER) {
        const char *cmd = Prompt_Action(&con.chatPrompt);

        if (cmd) {
            /* Q2PRO-X 2026-04-27 Phase 3: /en async translation
             * from messagemode/messagemode2. Keep chat mode open
             * across the HTTP request so the result lands in the
             * same chat prompt and the user presses Enter to send. */
            if (Q2PROX_Translate_TryHandle(cmd)) {
                return;
            }
            /* Q2PRO-X 2026-04-27 Phase 2: chat prepare/replace.
             * Keep message mode open after the first Enter so the
             * user can review/edit the prepared ASCII line, then
             * press Enter again to send. */
            char prepared[MAX_FIELD_TEXT];
            if (Q2PROX_RuPrepareChatSubmit(cmd, prepared, sizeof(prepared))) {
                IF_Replace(&con.chatPrompt.inputLine, prepared);
                return;
            }
            Con_Say(cmd);
        }
        Key_SetDest(cls.key_dest & ~KEY_MESSAGE);
        return;
    }

    if (key == K_ESCAPE) {
        Key_SetDest(cls.key_dest & ~KEY_MESSAGE);
        IF_Clear(&con.chatPrompt.inputLine);
        return;
    }

    if (key == 'r' && Key_IsDown(K_CTRL)) {
        Prompt_CompleteHistory(&con.chatPrompt, false);
        return;
    }

    if (key == 's' && Key_IsDown(K_CTRL)) {
        Prompt_CompleteHistory(&con.chatPrompt, true);
        return;
    }

    if (key == K_UPARROW || (key == 'p' && Key_IsDown(K_CTRL))) {
        Prompt_HistoryUp(&con.chatPrompt);
        return;
    }

    if (key == K_DOWNARROW || (key == 'n' && Key_IsDown(K_CTRL))) {
        Prompt_HistoryDown(&con.chatPrompt);
        return;
    }

    if (IF_KeyEvent(&con.chatPrompt.inputLine, key)) {
        Prompt_ClearState(&con.chatPrompt);
    }
}

void Char_Message(int key)
{
    IF_CharEvent(&con.chatPrompt.inputLine, key);
}

void Char_MessageText(const char *utf8)
{
    IF_TextEvent(&con.chatPrompt.inputLine, utf8);
}

/* Q2PRO-X 2026-04-27: accessors used by the Phase 3 /en translation
 * module so it can land async results in the right prompt without
 * seeing console.c's static state. */
inputField_t *Q2PROX_GetConsolePromptField(void)
{
    return &con.prompt.inputLine;
}

inputField_t *Q2PROX_GetChatPromptField(void)
{
    return &con.chatPrompt.inputLine;
}

int Q2PROX_GetChatTarget(void)
{
    return (con.chat == CHAT_TEAM) ? Q2PROX_CHAT_TEAM : Q2PROX_CHAT_DEFAULT;
}

/* Q2PRO-X 2026-04-27: open the console with a prefilled prompt for
 * cvar-browser Execute integration (TZ
 * tz_2026-04-27_cvar_browser_quick_commands_and_console_execute.md
 * §2 "Console Prefill Helper"). Replaces the prompt via IF_Replace
 * — never via Cbuf_AddText so the prompt is in a clean editable
 * state. Does NOT submit. */
/* Read-back of the console prompt.  Exists so the in-binary Cvar Browser
 * fixture can assert the EXACT prefill a native catalog row produced,
 * instead of asserting that the helper was called — the prefill IS the
 * contract, and a helper that was called with the wrong text would pass a
 * call-counting check. */
const char *Q2PROX_ConsolePromptText(void)
{
    return con.prompt.inputLine.text;
}

void Q2PROX_ConsoleOpenWithText(const char *text)
{
    SCR_EndLoadingPlaque();
    Con_ClearTyping();
    Con_ClearNotify_f();

    Key_SetDest((cls.key_dest | KEY_CONSOLE) & ~KEY_MESSAGE);
    con.mode = CON_DEFAULT;
    con.chat = CHAT_NONE;

    IF_Replace(&con.prompt.inputLine, text ? text : "");
    Prompt_ClearState(&con.prompt);
}
