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
// cl_scrn.c -- master for refresh, status bar, console, chat, notify, etc

#include "client/esports.h"
#include "client.h"
#include "arena_hud.h"
#include "custom_font.h"
#include "mod_ui.h"
#include "menu_colors.h"
#include "frag_feed.h"
#include "legacy_text.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_volumes.h"
#include "network_god.h"
#include "avfx.h"
#include "interface_font.h"   /* Q2PRO-X 2026-04-28: cl_hud_font_mode chrome gate for trusted local labels */
#include "net_autoport.h"
#include "laghax.h"
#include "ping_adaptation.h"
#include "modhelp.h"
#include "serverbrowser.h"
#include "cvar_browser.h"
#include "demo_browser.h"
#include "game_stats_overlay.h"
#include "ui/menu_font.h"
#include "demo_player_overlay.h"
#include "demo_analytics.h"
#include "demo_item_timers.h"
#include "scr_oled.h"
#include "ghost.h"
#include "opentdm_team_hud.h"
#include "perf_budget_hud.h"
#include "q2prox_pickup_icons.h"
#include "live_item_timers.h"
#include "console_translate_overlay.h"

#define STAT_PICS       11
#define STAT_MINUS      (STAT_PICS - 1)  // num frame for '-' stats digit

static struct {
    bool        initialized;        // ready to draw

    qhandle_t   crosshair_pic;
    int         crosshair_width, crosshair_height;
    color_t     crosshair_color;

    /* Q2PRO-X zoom crosshair override. Parallel cache swapped in by
     * SCR_DrawCrosshair when cl_zoom_crosshair_enable is on and the
     * +zoom bind is held. Never interpolates — flips instantly on
     * key down/up. */
    qhandle_t   zoom_crosshair_pic;
    int         zoom_crosshair_width, zoom_crosshair_height;
    color_t     zoom_crosshair_color;

    qhandle_t   hit_marker_pic;
    int         hit_marker_width, hit_marker_height;

    qhandle_t   pause_pic;

    qhandle_t   loading_pic;
    qhandle_t   q2prox_menu_logo_pic;
    bool        draw_loading;

    qhandle_t   sb_pics[2][STAT_PICS];
    qhandle_t   inven_pic;
    qhandle_t   field_pic;

    qhandle_t   backtile_pic;

    qhandle_t   net_pic;
    qhandle_t   font_pic;
    qhandle_t   font_pic_ru;
    bool        font_pic_ru_tried;

    int         hud_width, hud_height;
    float       hud_scale;
} scr;

static cvar_t   *scr_viewsize;
static cvar_t   *scr_centertime;
static cvar_t   *scr_printspeed;
static cvar_t   *scr_showpause;
#if USE_DEBUG
static cvar_t   *scr_showstats;
static cvar_t   *scr_showpmove;
#endif
static cvar_t   *scr_showturtle;

static cvar_t   *scr_netgraph;
static cvar_t   *scr_timegraph;
static cvar_t   *scr_debuggraph;
static cvar_t   *scr_graphheight;
static cvar_t   *scr_graphscale;
static cvar_t   *scr_graphshift;

static cvar_t   *scr_draw2d;
static cvar_t   *scr_lag_x;
static cvar_t   *scr_lag_y;
static cvar_t   *scr_lag_draw;
static cvar_t   *scr_lag_min;
static cvar_t   *scr_lag_max;
static cvar_t   *scr_alpha;
static cvar_t   *draw_font, *draw_font_size;

static cvar_t   *scr_demobar;
static cvar_t   *scr_font;
static cvar_t   *scr_scale;

static cvar_t   *scr_crosshair;

static cvar_t   *scr_chathud;
static cvar_t   *scr_chathud_lines;
static cvar_t   *scr_chathud_time;
static cvar_t   *scr_chathud_x;
static cvar_t   *scr_chathud_y;

static cvar_t   *ch_health;
static cvar_t   *ch_red;
static cvar_t   *ch_green;
static cvar_t   *ch_blue;
static cvar_t   *ch_alpha;

static cvar_t *ch_distance, *ch_distance_min, *ch_distance_near, *ch_distance_far, *ch_distance_smooth;
static cvar_t *cl_zoom_ch_distance, *cl_zoom_ch_distance_min, *cl_zoom_ch_distance_near, *cl_zoom_ch_distance_far, *cl_zoom_ch_distance_smooth;
static cvar_t   *ch_scale;
static cvar_t   *ch_x;
static cvar_t   *ch_y;

/* Q2PRO-X zoom crosshair override — all archived to q2pro-x.cfg (global). */
static cvar_t   *cl_zoom_crosshair_enable;
static cvar_t   *cl_zoom_crosshair;
static cvar_t   *cl_zoom_ch_scale;
static cvar_t   *cl_zoom_blur, *cl_zoom_blur_radius, *cl_zoom_blur_strength;
static cvar_t   *cl_zoom_ch_health;
static cvar_t   *cl_zoom_ch_red;
static cvar_t   *cl_zoom_ch_green;
static cvar_t   *cl_zoom_ch_blue;
static cvar_t   *cl_zoom_ch_alpha;

static cvar_t   *scr_hit_marker_time;

/* Runtime-only agent-test switch. It is intentionally not archived and never
 * enters q2pro-x.cfg: pass 1 for one-shot activation or 2 for the unattended
 * foreground keepalive explicitly on the process command line. */
static cvar_t   *vid_force_foreground_on_start;
static bool     startup_foreground_done;
static unsigned startup_foreground_ready_frames;
static unsigned startup_foreground_first_attempt_ms;
static unsigned startup_foreground_last_attempt_ms;

// Q2PRO-X OLED protection cvars (global scope, autosaved to q2pro-x.cfg).
static cvar_t   *vid_oled_enable;
static cvar_t   *vid_oled_bar_protection;
static cvar_t   *vid_oled_bar_preset;
static cvar_t   *vid_oled_bar_color_a;
static cvar_t   *vid_oled_bar_color_b;
static cvar_t   *vid_oled_bar_delay_sec;
static cvar_t   *vid_oled_bar_active_min;
static cvar_t   *vid_oled_bar_interval_min;
static cvar_t   *vid_oled_idle_protection;
static cvar_t   *vid_oled_idle_delay_sec;
static cvar_t   *vid_oled_idle_fade_sec;
static cvar_t   *vid_oled_idle_hold_sec;
static cvar_t   *vid_oled_idle_monitor_off;
static cvar_t   *vid_oled_idle_restore_sec;
// Follow-up 1: UI alpha-protection subfeature (applies only to `draw ...`
// HUD items and the laghax HUD).
static cvar_t   *vid_oled_ui_protection;
static cvar_t   *vid_oled_ui_min_alpha;
static cvar_t   *vid_oled_ui_max_alpha;
static cvar_t   *vid_oled_ui_cycle_sec;

/* Audio mute on inactivity / OLED idle (MD/specifications/undated/tz_audio_inactivity_mute.md). */
static cvar_t   *s_mute_when_inactive;
static cvar_t   *vid_oled_idle_mute_audio;
// Forward declaration: command definition uses this function name before it
// is defined further down in the OLED section.
static void     SCR_OledInfo_f(void);
static bool     SCR_ShaderPrewarmRepaintActive(void);
// Forward declarations: SCR_DrawObjects / SCR_DrawLaghax use these helpers
// which are defined much later in the OLED section of this file.
// SCR_OledGetUiAlpha is ALSO declared publicly in scr_oled.h so the server
// browser can query it without pulling screen.c internals — the forward
// declaration here just lets earlier functions in this same file call it.
static float    SCR_GetProtectedHudAlphaScale(void);
static uint32_t SCR_ScaleColorAlpha(uint32_t color, float scale);
float           SCR_OledGetUiAlpha(void);

vrect_t         scr_vrect;      // position of render window on screen
scr_present_t   scr_present;    // Q2PRO-X: aspect-preserving content rect

const uint32_t colorTable[8] = {
    U32_BLACK, U32_RED, U32_GREEN, U32_YELLOW,
    U32_BLUE, U32_CYAN, U32_MAGENTA, U32_WHITE
};

// Combined runtime alpha for HUD-like paths that must obey BOTH the user's
// global HUD alpha (scr_alpha) and the optional OLED UI-protection breathing.
// When OLED UI protection is off, SCR_OledGetUiAlpha() is a pure 1.0
// passthrough so the result collapses back to plain scr_alpha behavior.
static float SCR_GetProtectedHudAlphaScale(void)
{
    return Cvar_ClampValue(scr_alpha, 0, 1) * SCR_OledGetUiAlpha();
}

// Generic alpha-scaler for ARGB colors. Used by protected HUD paths that draw
// via hardcoded R_SetColor / R_DrawFill32 colors instead of inheriting the
// current alpha state.
static uint32_t SCR_ScaleColorAlpha(uint32_t color, float scale)
{
    color_t c = { .u32 = color };
    float a = (float)c.u8[3] * scale;
    if (a < 0.0f) a = 0.0f;
    if (a > 255.0f) a = 255.0f;
    c.u8[3] = (byte)(a + 0.5f);
    return c.u32;
}

/*
===============================================================================

UTILS

===============================================================================
*/

#define SCR_DrawString(x, y, flags, string) \
    SCR_DrawStringEx(x, y, flags, MAX_STRING_CHARS, string, scr.font_pic)

/* Q2PRO-X 2026-04-28 typography Phase 3 closeout: trusted local
 * Q2PRO-X HUD/diag labels (demo bar progress + time stamp,
 * `[PAUSED]`, LAGHAX rows, `pred:` / `phys:` extra-line stats)
 * route through Iskra when `cl_hud_font_mode == 1`.  Server-
 * supplied layout strings, scoreboard / configstring / centerprint
 * text and MVD raw bytes stay on the existing legacy / dual-font
 * UTF-8 safety paths (SCR_DrawStringDual) — those have their own
 * separate plumbing for CP1251 high-byte safety and must not be
 * blindly rerendered through Iskra.
 *
 * Fixed-cell stride is preserved (CONCHAR_WIDTH × CONCHAR_HEIGHT)
 * so HUD column math, hitboxes and laghax overlay rect cache
 * stay byte-identical. */
static int scr_hud_chrome_draw(int x, int y, int flags, size_t maxlen,
                               const char *s, int font_pic)
{
    if (IFaceFont_HudEnabled())
        return IFaceFont_DrawHudString(x, y, flags, maxlen, s, font_pic);
    return R_DrawString(x, y, flags, maxlen, s, font_pic);
}

/* -------------------------------------------------------------------------
 * Screen/HUD dual-font Russian draw path.
 *
 * Console and menu already route Cyrillic-capable text through a stock
 * ASCII font + supplementary CP1251 atlas pair. Screen/HUD strings (layout
 * cstring/rstring/string, centerprint, some status-like paths) historically
 * still used plain R_DrawString with scr.font_pic, which made Russian /
 * CP1251-mappable bytes display as mojibake on-screen even when the same
 * text looked correct in condump/console.
 *
 * Keep the glyph routing unconditional, like console/menu:
 * - ASCII bytes keep the stock font
 * - UTF-8 Cyrillic decodes to CP1251 slots in q2prox_console_font
 * - malformed / unmappable input falls back safely
 *
 * This fixes HUD/center/layout text without changing command parsing or
 * language-selection policy.
 * ---------------------------------------------------------------------- */

static int scr_cp_to_cp1251(uint32_t cp)
{
    if (cp == 0x0401) return 0xA8;                                  // Ё
    if (cp == 0x0451) return 0xB8;                                  // ё
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);  // А..Я
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);  // а..я
    switch (cp) {
    case 0x2014: return 0x97; case 0x2013: return 0x96;
    case 0x00A7: return 0xA7; case 0x2026: return 0x85;
    case 0x2018: return 0x91; case 0x2019: return 0x92;
    case 0x201C: return 0x93; case 0x201D: return 0x94;
    case 0x201A: return 0x82; case 0x201E: return 0x84;
    case 0x00AB: return 0xAB; case 0x00BB: return 0xBB;
    case 0x2022: return 0x95; case 0x2020: return 0x86;
    case 0x2021: return 0x87; case 0x00A0: return 0xA0;
    case 0x00A9: return 0xA9; case 0x00AE: return 0xAE;
    case 0x00B0: return 0xB0; case 0x00B1: return 0xB1;
    case 0x00B5: return 0xB5; case 0x00B6: return 0xB6;
    case 0x00B7: return 0xB7; case 0x2116: return 0xB9;
    case 0x2030: return 0x89; case 0x2039: return 0x8B;
    case 0x203A: return 0x9B; case 0x20AC: return 0x88;
    case 0x2122: return 0x99; case 0x00A4: return 0xA4;
    case 0x00A6: return 0xA6; case 0x00AC: return 0xAC;
    case 0x00AD: return 0xAD;
    }
    return 0;
}

static qhandle_t scr_ensure_ru_font(void)
{
    if (!scr.font_pic_ru_tried) {
        scr.font_pic_ru_tried = true;
        scr.font_pic_ru = R_RegisterFont("q2prox_console_font");
    }
    return scr.font_pic_ru;
}

static bool scr_utf8_step_limited(const char **p, size_t *bytes_left,
                                  byte *out_byte, qhandle_t *out_font,
                                  qhandle_t font_ascii, qhandle_t font_ru,
                                  q2px_text_cursor_t *cursor)
{
    if (!p || !*p || !**p || !bytes_left || !*bytes_left)
        return false;
    bool decoded = false;
    *out_byte = (byte)**p;
    size_t consumed = font_ru ? Q2PX_TextNext(*p, *bytes_left, cursor,
                                scr_cp_to_cp1251, out_byte, &decoded) : 1;
    *p += consumed;
    *bytes_left -= consumed;
    *out_font = decoded ? font_ru : font_ascii;
    return true;
}

static int SCR_Utf8CellsLimited(const char *s, size_t maxbytes)
{
    qhandle_t ru = scr_ensure_ru_font();
    int cells = 0;
    q2px_text_cursor_t cursor = {0};
    while (s && *s && maxbytes) {
        byte b;
        qhandle_t f;
        if (!scr_utf8_step_limited(&s, &maxbytes, &b, &f, scr.font_pic, ru, &cursor))
            break;
        cells++;
    }
    return cells;
}

static int SCR_DrawStringDual(int x, int y, int flags, size_t maxlen,
                              const char *s, qhandle_t font_ascii)
{
    qhandle_t ru = scr_ensure_ru_font();
    const char *p = s;
    size_t bytes_left = maxlen;
    q2px_text_cursor_t cursor = {0};

    while (p && *p && bytes_left) {
        byte b;
        qhandle_t f;
        if (!scr_utf8_step_limited(&p, &bytes_left, &b, &f, font_ascii, ru, &cursor))
            break;
        R_DrawChar(x, y, flags, b, f);
        x += CONCHAR_WIDTH;
    }
    return x;
}

/*
==============
SCR_DrawStringEx
==============
*/
static int SCR_DrawStringEx(int x, int y, int flags, size_t maxlen,
                            const char *s, qhandle_t font)
{
    size_t len = strlen(s);
    int cells;

    if (len > maxlen) {
        len = maxlen;
    }

    cells = SCR_Utf8CellsLimited(s, len);

    if ((flags & UI_CENTER) == UI_CENTER) {
        x -= cells * CONCHAR_WIDTH / 2;
    } else if (flags & UI_RIGHT) {
        x -= cells * CONCHAR_WIDTH;
    }

    return SCR_DrawStringDual(x, y, flags, len, s, font);
}


/*
==============
SCR_DrawStringMulti
==============
*/
static void SCR_DrawStringMulti(int x, int y, int flags, size_t maxlen,
                                const char *s, qhandle_t font)
{
    char    *p;
    size_t  len;
    int     last_x = x;
    int     last_y = y;

    while (*s && maxlen) {
        p = strchr(s, '\n');
        if (!p) {
            last_x = SCR_DrawStringEx(x, y, flags, maxlen, s, font);
            last_y = y;
            break;
        }

        len = min(p - s, maxlen);
        last_x = SCR_DrawStringEx(x, y, flags, len, s, font);
        last_y = y;
        maxlen -= len;

        y += CONCHAR_HEIGHT;
        s = p + 1;
    }

    if (flags & UI_DRAWCURSOR && com_localTime & BIT(8))
        R_DrawChar(last_x, last_y, flags, 11, font);
}

/* -------------------------------------------------------------------------
 * Legacy raw-byte draw path — used for MVD score / layout strings.
 *
 * The dual-font UTF-8-aware path above is the right default for modern
 * client-produced overlay text (laghax HUD, modhelp, demo player chrome,
 * centerprint, etc.) because the engine now serves Cyrillic-capable
 * strings across those surfaces.
 *
 * But MVD playback replays a demo stream whose layout / scoreboard text
 * was produced by whichever original server wrote the `.mvd2`. Those
 * bytes are legacy 8-bit (often CP1251-ish mixed with stock Quake font
 * slots). Feeding them through `SCR_Utf8CellsLimited` + `SCR_DrawStringDual`
 * misdecodes invalid UTF-8 sequences — the byte becomes `?`, the cell
 * count doesn't match the raw byte count, and centering / right-align
 * drifts.
 *
 * The legacy helper below draws the SAME raw bytes the original server
 * wrote, one byte = one cell, through the stock font. Centering and
 * right-align use raw byte count so width stays correct.
 *
 * This path is gated to MVD playback only (see `scr_layout_use_legacy`).
 * Non-MVD overlay text keeps the modern dual-font path intact. */
static int SCR_DrawLegacyStringEx(int x, int y, int flags, size_t maxlen,
                                  const char *s, qhandle_t font)
{
    size_t len = strlen(s);
    if (len > maxlen)
        len = maxlen;

    /* Raw-byte-accurate width for centering / right-align. 1 byte =
     * 1 cell; no decode. Mirrors what the demo's originating server
     * saw at record time. */
    if ((flags & UI_CENTER) == UI_CENTER) {
        x -= (int)len * CONCHAR_WIDTH / 2;
    } else if (flags & UI_RIGHT) {
        x -= (int)len * CONCHAR_WIDTH;
    }

    for (size_t i = 0; i < len; i++) {
        byte b = (byte)s[i];
        R_DrawChar(x, y, flags, b, font);
        x += CONCHAR_WIDTH;
    }
    return x;
}

static void SCR_DrawLegacyStringMulti(int x, int y, int flags, size_t maxlen,
                                      const char *s, qhandle_t font)
{
    const char *p;
    size_t      len;
    int         last_x = x;
    int         last_y = y;

    while (*s && maxlen) {
        p = strchr(s, '\n');
        if (!p) {
            last_x = SCR_DrawLegacyStringEx(x, y, flags, maxlen, s, font);
            last_y = y;
            break;
        }

        len = min((size_t)(p - s), maxlen);
        last_x = SCR_DrawLegacyStringEx(x, y, flags, len, s, font);
        last_y = y;
        maxlen -= len;
        if (maxlen)
            maxlen--;   /* account for the '\n' we skipped */
        s = p + 1;
        y += CONCHAR_HEIGHT;
    }

    if (flags & UI_DRAWCURSOR && com_localTime & BIT(8))
        R_DrawChar(last_x, last_y, flags, 11, font);
}

/* Decide whether the current frame's layout draw should use the legacy
 * raw-byte helpers above. True only while a `.mvd2` demo is actively
 * playing back, preserving its explicit original raw-byte contract.
 * Live play, `.dm2` playback, menu, console, modern Q2PRO-X overlay
 * text use the lossless legacy/UTF-8 run-aware dual-font path. */
static bool scr_layout_use_legacy(void)
{
#if USE_MVD_CLIENT
    if (sv_running && sv_running->integer == ss_broadcast &&
        MVD_IsDemoPlaying())
        return true;
#endif
    return false;
}


/*
=================
SCR_FadeAlpha
=================
*/
float SCR_FadeAlpha(unsigned startTime, unsigned visTime, unsigned fadeTime)
{
    float alpha;
    unsigned timeLeft, delta = cls.realtime - startTime;

    if (delta >= visTime) {
        return 0;
    }

    if (fadeTime > visTime) {
        fadeTime = visTime;
    }

    alpha = 1;
    timeLeft = visTime - delta;
    if (timeLeft < fadeTime) {
        alpha = (float)timeLeft / fadeTime;
    }

    return alpha;
}

bool SCR_ParseColor(const char *s, color_t *color)
{
    int i;
    int c[8];

    // parse generic color
    if (*s == '#') {
        s++;
        for (i = 0; s[i]; i++) {
            if (i == 8) {
                return false;
            }
            c[i] = Q_charhex(s[i]);
            if (c[i] == -1) {
                return false;
            }
        }

        switch (i) {
        case 3:
            color->u8[0] = c[0] | (c[0] << 4);
            color->u8[1] = c[1] | (c[1] << 4);
            color->u8[2] = c[2] | (c[2] << 4);
            color->u8[3] = 255;
            break;
        case 6:
            color->u8[0] = c[1] | (c[0] << 4);
            color->u8[1] = c[3] | (c[2] << 4);
            color->u8[2] = c[5] | (c[4] << 4);
            color->u8[3] = 255;
            break;
        case 8:
            color->u8[0] = c[1] | (c[0] << 4);
            color->u8[1] = c[3] | (c[2] << 4);
            color->u8[2] = c[5] | (c[4] << 4);
            color->u8[3] = c[7] | (c[6] << 4);
            break;
        default:
            return false;
        }

        return true;
    }

    // parse name or index
    i = Com_ParseColor(s);
    if (i >= q_countof(colorTable)) {
        return false;
    }

    color->u32 = colorTable[i];
    return true;
}

/*
===============================================================================

BAR GRAPHS

===============================================================================
*/

/*
==============
SCR_AddNetgraph

A new packet was just parsed
==============
*/
void SCR_AddNetgraph(void)
{
    int         i, color;
    unsigned    ping;

    // if using the debuggraph for something else, don't
    // add the net lines
    if (scr_debuggraph->integer || scr_timegraph->integer)
        return;

    for (i = 0; i < cls.netchan.dropped; i++)
        SCR_DebugGraph(30, 0x40);

    for (i = 0; i < cl.suppress_count; i++)
        SCR_DebugGraph(30, 0xdf);

    if (scr_netgraph->integer > 1) {
        ping = msg_read.cursize;
        if (ping < 200)
            color = 61;
        else if (ping < 500)
            color = 59;
        else if (ping < 800)
            color = 57;
        else if (ping < 1200)
            color = 224;
        else
            color = 242;
        ping /= 40;
    } else {
        // see what the latency was on this packet
        i = cls.netchan.incoming_acknowledged & CMD_MASK;
        ping = (cls.realtime - cl.history[i].sent) / 30;
        color = 0xd0;
    }

    SCR_DebugGraph(min(ping, 30), color);
}

#define GRAPH_SAMPLES   4096
#define GRAPH_MASK      (GRAPH_SAMPLES - 1)

static struct {
    float       values[GRAPH_SAMPLES];
    byte        colors[GRAPH_SAMPLES];
    unsigned    current;
} graph;

/*
==============
SCR_DebugGraph
==============
*/
void SCR_DebugGraph(float value, int color)
{
    graph.values[graph.current & GRAPH_MASK] = value;
    graph.colors[graph.current & GRAPH_MASK] = color;
    graph.current++;
}

/*
==============
SCR_DrawDebugGraph
==============
*/
static void SCR_DrawDebugGraph(void)
{
    int     a, y, w, i, h, height;
    float   v, scale, shift;

    scale = scr_graphscale->value;
    shift = scr_graphshift->value;
    height = scr_graphheight->integer;
    if (height < 1)
        return;

    w = scr.hud_width;
    y = scr.hud_height;
    int visible_height=0;

    for (a = 0; a < w; a++) {
        i = (graph.current - 1 - a) & GRAPH_MASK;
        v = graph.values[i] * scale + shift;

        if (v < 0)
            v += height * (1 + (int)(-v / height));

        h = (int)v % height;
        R_DrawFill8(w - 1 - a, y - h, 1, h, graph.colors[i]);
        visible_height=max(visible_height,h);
    }
    if (R_GetColor()>>24)
        AH_PickBox(AH_DIAGNOSTICS,(vrect_t){0,y-visible_height,w,visible_height},w,y);
}

/*
===============================================================================

DEMO BAR

===============================================================================
*/

static void draw_progress_bar(float progress, bool paused, int framenum)
{
    char buffer[16];
    int x, w, h;
    size_t len;

    w = Q_rint(scr.hud_width * progress);
    h = Q_rint(CONCHAR_HEIGHT / scr.hud_scale);

    scr.hud_height -= h;
    AH_PickBox(AH_DEMOBAR,(vrect_t){0,scr.hud_height,scr.hud_width,h},
               scr.hud_width,scr.hud_height+h);

    R_DrawFill8(0, scr.hud_height, w, h, 4);
    R_DrawFill8(w, scr.hud_height, scr.hud_width - w, h, 0);

    R_SetScale(scr.hud_scale);

    w = Q_rint(scr.hud_width * scr.hud_scale);
    h = Q_rint(scr.hud_height * scr.hud_scale);

    len = Q_scnprintf(buffer, sizeof(buffer), "%.f%%", progress * 100);
    x = (w - len * CONCHAR_WIDTH) / 2;
    scr_hud_chrome_draw(x, h, 0, MAX_STRING_CHARS, buffer, scr.font_pic);

    if (scr_demobar->integer > 1) {
        int sec = framenum / BASE_FRAMERATE;
        int min = sec / 60; sec %= 60;

        Q_scnprintf(buffer, sizeof(buffer), "%d:%02d.%d", min, sec, framenum % BASE_FRAMERATE);
        scr_hud_chrome_draw(0, h, 0, MAX_STRING_CHARS, buffer, scr.font_pic);
    }

    if (paused) {
        SCR_DrawString(w, h, UI_RIGHT, "[PAUSED]");
    }

    R_SetScale(1.0f);
}

static void SCR_DrawDemo(void)
{
#if USE_MVD_CLIENT
    float progress;
    bool paused;
    int framenum;
#endif

    if (!scr_demobar->integer) {
        return;
    }

    /* Q2PRO-X: suppress the legacy demobar whenever our modern
     * demo-player overlay is enabled. Otherwise the user sees two
     * progress indicators stacked at the bottom of the HUD during
     * every demo playback. The overlay handles both visible and
     * hidden states itself — even when its own bar is autohidden,
     * we don't want the legacy one to reappear underneath. */
    if (cl_demoplayer_overlay_is_enabled()) {
        return;
    }

    if (cls.demo.playback) {
        if (cls.demo.file_size && !cls.demo.compat) {
            draw_progress_bar(
                cls.demo.file_progress,
                sv_paused->integer &&
                cl_paused->integer &&
                scr_showpause->integer == 2,
                cls.demo.frames_read);
        }
        return;
    }

#if USE_MVD_CLIENT
    if (sv_running->integer != ss_broadcast) {
        return;
    }

    if (!MVD_GetDemoStatus(&progress, &paused, &framenum)) {
        return;
    }

    if (sv_paused->integer && cl_paused->integer && scr_showpause->integer == 2) {
        paused = true;
    }

    draw_progress_bar(progress, paused, framenum);
#endif
}

/*
===============================================================================

CENTER PRINTING

===============================================================================
*/

#define MAX_CENTERPRINTS_REAL   4
#define MAX_CENTERPRINTS        (cl.csr.extended ? MAX_CENTERPRINTS_REAL : 1)

typedef struct {
    char        string[MAX_STRING_CHARS - 8];
    uint32_t    start;
    uint16_t    lines;
    bool        server_origin;
    uint16_t    typewrite;  // msec to typewrite (0 if instant)
} centerprint_t;

static centerprint_t    scr_centerprints[MAX_CENTERPRINTS_REAL];
static unsigned         scr_centerhead, scr_centertail;

void SCR_ClearCenterPrints(void)
{
    memset(scr_centerprints, 0, sizeof(scr_centerprints));
    scr_centerhead = scr_centertail = 0;
}

/*
==============
SCR_CenterPrint

Called for important messages that should stay in the center of the screen
for a few moments
==============
*/
static void SCR_CenterPrintSource(const char *str, bool typewrite, bool server_origin)
{
    centerprint_t *cp;
    const char *s;

    // refresh duplicate message
    cp = &scr_centerprints[(scr_centerhead - 1) & (MAX_CENTERPRINTS - 1)];
    if (!strcmp(cp->string, str) && cp->server_origin==server_origin) {
        if (cp->start)
            cp->start = cls.realtime;
        if (scr_centertail == scr_centerhead)
            scr_centertail--;
        return;
    }

    cp = &scr_centerprints[scr_centerhead & (MAX_CENTERPRINTS - 1)];
    Q_strlcpy(cp->string, str, sizeof(cp->string));
    cp->server_origin=server_origin;

    // count the number of lines for centering
    cp->lines = 1;
    s = cp->string;
    while (*s) {
        if (*s == '\n')
            cp->lines++;
        s++;
    }

    cp->start = 0;  // not yet displayed
    cp->typewrite = 0;

    // for typewritten strings set minimum display time,
    // but no longer than 30 sec
    if (typewrite && scr_printspeed->value > 0) {
        size_t nb_chars = strlen(cp->string) - cp->lines + 2;
        cp->typewrite = min(nb_chars * 1000 / scr_printspeed->value + 300, 30000);
    }

    // echo it to the console
    Com_Printf("%s\n", cp->string);
    Con_ClearNotify_f();

    scr_centerhead++;
    if (scr_centerhead - scr_centertail > MAX_CENTERPRINTS)
        scr_centertail++;
}

void SCR_CenterPrint(const char *str,bool typewrite) { SCR_CenterPrintSource(str,typewrite,false); }
void SCR_ServerCenterPrint(const char *str,bool typewrite) { SCR_CenterPrintSource(str,typewrite,true); }

/* Local scope for server-owned HUD/layouts only. Crosshair, console and
 * client overlays keep their independent scales and hit coordinates. */
typedef struct { int width,height;float scale; } modhud_scope_t;
static modhud_scope_t SCR_BeginModHud(void)
{
    modhud_scope_t saved={scr.hud_width,scr.hud_height,scr.hud_scale};
    float zoom=ModUI_FittedHudScale(saved.width, saved.height);
    if(zoom!=1.f) {
        scr.hud_width=Q_rint(saved.width/zoom);scr.hud_height=Q_rint(saved.height/zoom);
        scr.hud_scale=saved.scale/zoom;R_SetScale(scr.hud_scale);
    }
    return saved;
}
static void SCR_EndModHud(modhud_scope_t saved)
{
    scr.hud_width=saved.width;scr.hud_height=saved.height;scr.hud_scale=saved.scale;
    R_SetScale(saved.scale);
}

static void SCR_PickTextLine(arena_widget_t kind,int x,int y,int flags,const char *s,size_t limit);

static void SCR_DrawCenterString(void)
{
    centerprint_t *cp;
    int y, flags;
    float alpha;
    size_t maxlen;

    if (!scr_centertime->integer) {
        scr_centertail = scr_centerhead;
        return;
    }

    while (1) {
        if (scr_centertail == scr_centerhead)
            return;
        cp = &scr_centerprints[scr_centertail & (MAX_CENTERPRINTS - 1)];
        if (!cp->start)
            cp->start = cls.realtime;
        alpha = SCR_FadeAlpha(cp->start, scr_centertime->integer + cp->typewrite, 300);
        if (alpha > 0)
            break;
        scr_centertail++;
    }

    R_SetAlpha(alpha * scr_alpha->value);

    modhud_scope_t saved={scr.hud_width,scr.hud_height,scr.hud_scale};
    if(cp->server_origin) saved=SCR_BeginModHud();
    y = scr.hud_height / 4 - cp->lines * CONCHAR_HEIGHT / 2;
    flags = UI_CENTER;

    if (cp->typewrite) {
        maxlen = scr_printspeed->value * 0.001f * (cls.realtime - cp->start);
        flags |= UI_DROPSHADOW | UI_DRAWCURSOR;
    } else {
        maxlen = MAX_STRING_CHARS;
    }

    ModUI_Surface(cp->server_origin?2:0);
    if(ModUI_Styled()) {
        const char *s=cp->string;
        while(*s && maxlen) {
            char line[MAX_STRING_CHARS]; size_t n=strcspn(s,"\n"),copy=min(min(n,sizeof(line)-1),maxlen);
            memcpy(line,s,copy);line[copy]=0;
            ModUI_DrawText(scr.hud_width/2,y,UI_CENTER,line,CONCHAR_WIDTH,CONCHAR_HEIGHT,scr.font_pic);
            s+=n;if(*s)s++; maxlen-=min(maxlen,n+1);y+=CONCHAR_HEIGHT;
        }
    } else {
        SCR_PickTextLine(cp->server_origin ? AH_MOD_HUD : AH_CHAT,scr.hud_width/2,y,flags,cp->string,maxlen);
        SCR_DrawStringMulti(scr.hud_width / 2, y, flags,maxlen,cp->string,scr.font_pic);
    }
    ModUI_Surface(0);
    SCR_EndModHud(saved);
    R_SetAlpha(scr_alpha->value);
}

static void scr_centertime_changed(cvar_t *self)
{
    if (self->value > 0)
        self->integer = 1000 * Cvar_ClampValue(self, 1.0f, 30.0f);
    else
        self->integer = 0;
}

/*
===============================================================================

LAGOMETER

===============================================================================
*/

#define LAG_WIDTH   48
#define LAG_HEIGHT  48

#define LAG_WARN_BIT    BIT(30)
#define LAG_CRIT_BIT    BIT(31)

#define LAG_BASE    0xD5
#define LAG_WARN    0xDC
#define LAG_CRIT    0xF2

static struct {
    unsigned samples[LAG_WIDTH];
    unsigned head;
} lag;

void SCR_LagClear(void)
{
    lag.head = 0;
}

void SCR_LagSample(void)
{
    int i = cls.netchan.incoming_acknowledged & CMD_MASK;
    client_history_t *h = &cl.history[i];
    unsigned ping;

    h->rcvd = cls.realtime;

    /* Q2PRO-X 1.5 Ping adaptation — the controller's REAL RTT is measured
     * from actual wire emission, so it is sampled here independently of the
     * effective-RTT path below (which stays exactly as it was and keeps
     * feeding cls.measure.ping / LagHax the adapted value). */
    CL_PingAdapt_OnAcknowledge(cls.netchan.incoming_acknowledged, cls.realtime);
    /* Q2PRO-X 1.5 Network God — its own real/effective lanes, with their
     * own one-shot latches, so neither module can steal the other's
     * sample.  One branch while Network God is off. */
    CL_NetworkGod_OnAcknowledge(cls.netchan.incoming_acknowledged, cls.realtime);

    if (!h->cmdNumber || h->sequence != cls.netchan.incoming_acknowledged ||
        h->rcvd < h->sent) {
        return;
    }

    ping = h->rcvd - h->sent;
    LH_OnPacketReceived(ping, cls.netchan.dropped, !!(cl.frameflags & FF_SUPPRESSED));
    for (i = 0; i < cls.netchan.dropped; i++) {
        lag.samples[lag.head % LAG_WIDTH] = ping | LAG_CRIT_BIT;
        lag.head++;
    }

    if (cl.frameflags & FF_SUPPRESSED) {
        ping |= LAG_WARN_BIT;
    }
    lag.samples[lag.head % LAG_WIDTH] = ping;
    lag.head++;
}

static void SCR_LagDraw(int x, int y)
{
    int i, j, v, c, v_min, v_max, v_range;

    v_min = Cvar_ClampInteger(scr_lag_min, 0, LAG_HEIGHT * 10);
    v_max = Cvar_ClampInteger(scr_lag_max, 0, LAG_HEIGHT * 10);

    v_range = v_max - v_min;
    if (v_range < 1)
        return;

    for (i = 0; i < LAG_WIDTH; i++) {
        j = lag.head - i - 1;
        if (j < 0) {
            break;
        }

        v = lag.samples[j % LAG_WIDTH];

        if (v & LAG_CRIT_BIT) {
            c = LAG_CRIT;
        } else if (v & LAG_WARN_BIT) {
            c = LAG_WARN;
        } else {
            c = LAG_BASE;
        }

        v &= ~(LAG_WARN_BIT | LAG_CRIT_BIT);
        v = Q_clip((v - v_min) * LAG_HEIGHT / v_range, 0, LAG_HEIGHT);

        R_DrawFill8(x + LAG_WIDTH - i - 1, y + LAG_HEIGHT - v, 1, v, c);
    }
}

static void SCR_DrawNet(void)
{
    int x = scr_lag_x->integer;
    int y = scr_lag_y->integer;

    if (x < 0) {
        x += scr.hud_width - LAG_WIDTH + 1;
    }
    if (y < 0) {
        y += scr.hud_height - LAG_HEIGHT + 1;
    }

    // draw ping graph
    if (scr_lag_draw->integer) {
        if (scr_lag_draw->integer > 1) {
            R_DrawFill8(x, y, LAG_WIDTH, LAG_HEIGHT, 4);
        }
        SCR_LagDraw(x, y);
        if (R_GetColor()>>24)
            AH_PickBox(AH_LAGGRAPH,(vrect_t){x,y,LAG_WIDTH,LAG_HEIGHT},scr.hud_width,scr.hud_height);
    }

    // draw phone jack
    if (cls.netchan.outgoing_sequence - cls.netchan.incoming_acknowledged >= CMD_BACKUP) {
        if ((cls.realtime >> 8) & 3) {
            R_DrawStretchPic(x, y, LAG_WIDTH, LAG_HEIGHT, scr.net_pic);
            if (!scr_lag_draw->integer && (R_GetColor()>>24))
                AH_PickBox(AH_LAGGRAPH,(vrect_t){x,y,LAG_WIDTH,LAG_HEIGHT},scr.hud_width,scr.hud_height);
        }
    }
}


/*
===============================================================================

DRAW OBJECTS

===============================================================================
*/

typedef struct {
    list_t          entry;
    int             x, y;
    cvar_t          *cvar;
    cmd_macro_t     *macro;
    int             flags;
    color_t         color;
    char            name[MAX_QPATH]; /* stored for lazy macro/cvar resolution */
} drawobj_t;

#define FOR_EACH_DRAWOBJ(obj) \
    LIST_FOR_EACH(drawobj_t, obj, &scr_objects, entry)
#define FOR_EACH_DRAWOBJ_SAFE(obj, next) \
    LIST_FOR_EACH_SAFE(drawobj_t, obj, next, &scr_objects, entry)

static LIST_DECL(scr_objects);

static void SCR_Color_g(genctx_t *ctx)
{
    int color;

    for (color = 0; color < COLOR_COUNT; color++)
        Prompt_AddMatch(ctx, colorNames[color]);
}

static void SCR_Draw_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Cvar_Variable_g(ctx);
        Cmd_Macro_g(ctx);
    } else if (argnum == 4) {
        SCR_Color_g(ctx);
    }
}

// draw cl_fps -1 80
static void SCR_Draw_f(void)
{
    int x, y;
    const char *s, *c;
    drawobj_t *obj;
    cmd_macro_t *macro;
    cvar_t *cvar;
    color_t color;
    int flags;
    int argc = Cmd_Argc();

    if (argc == 1) {
        if (LIST_EMPTY(&scr_objects)) {
            Com_Printf("No draw strings registered.\n");
            return;
        }
        Com_Printf("Name               X    Y\n"
                   "--------------- ---- ----\n");
        FOR_EACH_DRAWOBJ(obj) {
            s = obj->macro ? obj->macro->name : (obj->cvar ? obj->cvar->name : obj->name);
            Com_Printf("%-15s %4d %4d\n", s, obj->x, obj->y);
        }
        return;
    }

    if (argc < 4) {
        Com_Printf("Usage: %s <name> <x> <y> [color]\n", Cmd_Argv(0));
        return;
    }

    color.u32 = U32_BLACK;
    flags = UI_IGNORECOLOR;

    s = Cmd_Argv(1);
    x = Q_atoi(Cmd_Argv(2));
    y = Q_atoi(Cmd_Argv(3));

    if (x < 0) {
        flags |= UI_RIGHT;
    }

    if (argc > 4) {
        c = Cmd_Argv(4);
        if (!strcmp(c, "alt")) {
            flags |= UI_ALTCOLOR;
        } else if (strcmp(c, "none")) {
            if (!SCR_ParseColor(c, &color)) {
                Com_Printf("Unknown color '%s'\n", c);
                return;
            }
            flags &= ~UI_IGNORECOLOR;
        }
    }

    cvar = NULL;
    macro = Cmd_FindMacro(s);
    if (!macro) {
        cvar = Cvar_FindVar(s);  /* FindVar never creates — WeakGet would bake in "" */
    }

    /* Match by name — pointer equality fails when macros are not yet registered
     * (all unresolved entries would have macro==cvar==NULL and collide). */
    FOR_EACH_DRAWOBJ(obj) {
        if (!Q_strcasecmp(obj->name, s)) {
            obj->x = x;
            obj->y = y;
            obj->flags = flags;
            obj->color.u32 = color.u32;
            /* re-resolve if the macro/cvar wasn't registered at creation time */
            if (!obj->macro && !obj->cvar) {
                obj->macro = macro;
                obj->cvar  = cvar;
            }
            return;
        }
    }

    obj = Z_Malloc(sizeof(*obj));
    obj->x = x;
    obj->y = y;
    obj->cvar = cvar;
    obj->macro = macro;
    obj->flags = flags;
    obj->color.u32 = color.u32;
    Q_strlcpy(obj->name, s, sizeof(obj->name));

    List_Append(&scr_objects, &obj->entry);
}

static void SCR_Draw_g(genctx_t *ctx)
{
    drawobj_t *obj;
    const char *s;

    if (LIST_EMPTY(&scr_objects)) {
        return;
    }

    Prompt_AddMatch(ctx, "all");

    FOR_EACH_DRAWOBJ(obj) {
        if (obj->macro)
            s = obj->macro->name;
        else if (obj->cvar)
            s = obj->cvar->name;
        else
            s = obj->name;
        Prompt_AddMatch(ctx, s);
    }
}

static void SCR_UnDraw_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        SCR_Draw_g(ctx);
    }
}

static void SCR_UnDraw_f(void)
{
    char *s;
    drawobj_t *obj, *next;

    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <name>\n", Cmd_Argv(0));
        return;
    }

    if (LIST_EMPTY(&scr_objects)) {
        Com_Printf("No draw strings registered.\n");
        return;
    }

    s = Cmd_Argv(1);
    if (!strcmp(s, "all")) {
        FOR_EACH_DRAWOBJ_SAFE(obj, next) {
            Z_Free(obj);
        }
        List_Init(&scr_objects);
        Com_Printf("Deleted all draw strings.\n");
        return;
    }

    FOR_EACH_DRAWOBJ_SAFE(obj, next) {
        if (!Q_strcasecmp(obj->name, s)) {
            List_Remove(&obj->entry);
            Z_Free(obj);
            return;
        }
    }

    Com_Printf("Draw string '%s' not found.\n", s);
}

bool SCR_ArenaRussian(void)
{
    return CL_MenuRussianDisplayEnabled() && scr_ensure_ru_font();
}

// The text uses the same mixed legacy/UTF-8 decoder as draw commands.
// Width and drawing share one limit. Never split a multibyte player name.
int SCR_ArenaLabel(int x,int y,int cw,int ch,const char *s,bool classic,uint32_t color)
{
    if (!s || !*s) return 0;
    size_t left=min(strlen(s),MAX_QPATH-1);
    if (!cw) return SCR_Utf8CellsLimited(s,left);
    q2px_text_cursor_t cursor={0};
    qhandle_t font,ru=scr_ensure_ru_font();
    byte b;
    int cells=0;
    R_SetColor(color);
    while (scr_utf8_step_limited(&s,&left,&b,&font,scr.font_pic,ru,&cursor)) {
        if (font==scr.font_pic && (b&127)>=32 && (b&127)<127) b&=127;
        if (classic) R_DrawCharStretch(x,y,cw,ch,0,b,font);
        else IFaceFont_DrawRoleByte(CUSTOM_FONT_LOADOUT,x,y,b,cw,ch,scr.font_pic);
        x+=cw;
        cells++;
    }
    return cells;
}

static void SCR_DrawObjectText(const drawobj_t *obj, const char *s, int width, int height,
                               float alpha)
{
    if (!s || !*s || alpha<=0)
        return;

    bool modern = draw_font->integer>=1 && draw_font->integer<=3;
    int h = Q_clip(draw_font_size->integer, 4, 32);
    int w = modern ? (3*h+2)/4 : h;
    size_t len = min(strlen(s), MAX_STRING_CHARS);
    int span = SCR_Utf8CellsLimited(s, len)*w;
    int x = obj->x, y = obj->y;
    if (x<0) x += width+1-span;
    if (y<0) y += height+1-h;
    if (x>=width || y>=height || x<=-span || y<=-h)
        return;

    uint32_t color = U32_WHITE;
    if (!(obj->flags & UI_IGNORECOLOR))
        color = obj->color.u32;
    else if (modern && (obj->flags & UI_ALTCOLOR))
        color = MakeColor(255,160,64,255); // Alternate Quake glyphs have their own tint.
    color_t tint = { .u32 = SCR_ScaleColorAlpha(color, alpha) };
    if (!tint.u8[3])
        return;

    AH_PickText((vrect_t){x,y,span,h},false);
    R_SetColor(tint.u32);
    // Keep the original atlas, glyphs and shadow at the stock size.
    if (!modern && h==CONCHAR_HEIGHT) {
        SCR_DrawStringDual(x,y,obj->flags,len,s,scr.font_pic);
    } else {
        q2px_text_cursor_t cursor = {0};
        qhandle_t font, ru = scr_ensure_ru_font();
        byte b;
        while (scr_utf8_step_limited(&s,&len,&b,&font,scr.font_pic,ru,&cursor)) {
            if (modern) {
                IFaceFont_DrawRoleByte(CUSTOM_FONT_DRAW,x,y,b,w,h,scr.font_pic);
            } else {
                if (obj->flags & UI_ALTCOLOR) b |= 0x80;
                R_DrawCharStretch(x,y,w,h,0,b,font);
            }
            x += w;
        }
    }
    R_ClearColor();
    R_SetAlpha(scr_alpha->value);
}

static void SCR_DrawObjects(int width, int height)
{
    char buffer[MAX_QPATH];
    drawobj_t *obj;

    /* Q2PRO-X demo-playback clutter suppression. When the user has
     * `cl_demoplayer_hide_draws` enabled (default) and a demo is
     * currently playing, the whole user-supplied `draw` object list
     * is skipped — cl_timer / cl_lag / cl_ping / etc. don't
     * overlay onto demo viewing. Live-game HUD is never affected. */
    if (cl_demoplayer_hide_draws_during_playback())
        return;

    // Protected HUD alpha is the product of the user's scr_alpha and the
    // optional OLED UI-protection breathing. When OLED protection is off,
    // this collapses back to plain scr_alpha.
    float protected_alpha = SCR_GetProtectedHudAlphaScale();

    FOR_EACH_DRAWOBJ(obj) {
        /* Lazy resolution: macros/cvars may be registered after autoexec.cfg runs.
         * Use FindVar (not WeakGet) — WeakGet would create an empty CVAR_WEAK and
         * block future macro resolution by leaving obj->cvar non-null. */
        if (!obj->macro && !obj->cvar && obj->name[0]) {
            obj->macro = Cmd_FindMacro(obj->name);
            if (!obj->macro)
                obj->cvar = Cvar_FindVar(obj->name);
        }
        if (obj->macro) {
            obj->macro->function(buffer, sizeof(buffer));
            SCR_DrawObjectText(obj,buffer,width,height,protected_alpha);
        } else if (obj->cvar) {
            SCR_DrawObjectText(obj,obj->cvar->string,width,height,protected_alpha);
        }
        /* else: macro/cvar not yet registered — skip silently */
    }
}

/*
===============================================================================

CHAT HUD

===============================================================================
*/

#define MAX_CHAT_TEXT       150
#define MAX_CHAT_LINES      32
#define CHAT_LINE_MASK      (MAX_CHAT_LINES - 1)

typedef struct {
    char        text[MAX_CHAT_TEXT];
    unsigned    time;
} chatline_t;

static chatline_t   scr_chatlines[MAX_CHAT_LINES];
static unsigned     scr_chathead;

void SCR_ClearChatHUD_f(void)
{
    memset(scr_chatlines, 0, sizeof(scr_chatlines));
    scr_chathead = 0;
}

void SCR_AddToChatHUD(const char *text)
{
    chatline_t *line;
    char *p;

    line = &scr_chatlines[scr_chathead++ & CHAT_LINE_MASK];
    Q_strlcpy(line->text, text, sizeof(line->text));
    line->time = cls.realtime;

    p = strrchr(line->text, '\n');
    if (p)
        *p = 0;
}


static void SCR_DrawChatHUD(void)
{
    int x, y, i, lines, flags, step;
    float alpha;
    chatline_t *line;

    if (scr_chathud->integer == 0)
        return;

    x = scr_chathud_x->integer;
    y = scr_chathud_y->integer;

    if (scr_chathud->integer == 2)
        flags = UI_ALTCOLOR;
    else
        flags = 0;

    if (x < 0) {
        x += scr.hud_width + 1;
        flags |= UI_RIGHT;
    } else {
        flags |= UI_LEFT;
    }

    if (y < 0) {
        y += scr.hud_height - CONCHAR_HEIGHT + 1;
        step = -CONCHAR_HEIGHT;
    } else {
        step = CONCHAR_HEIGHT;
    }

    lines = scr_chathud_lines->integer;
    if (lines > scr_chathead)
        lines = scr_chathead;

    for (i = 0; i < lines; i++) {
        line = &scr_chatlines[(scr_chathead - i - 1) & CHAT_LINE_MASK];

        if (scr_chathud_time->integer) {
            alpha = SCR_FadeAlpha(line->time, scr_chathud_time->integer, 1000);
            if (!alpha)
                break;

            R_SetAlpha(alpha * scr_alpha->value);
            SCR_DrawString(x, y, flags, line->text);
            R_SetAlpha(scr_alpha->value);
        } else {
            SCR_DrawString(x, y, flags, line->text);
        }

        SCR_PickTextLine(AH_CHAT,x,y,flags,line->text,MAX_STRING_CHARS);
        y += step;
    }
}

/*
===============================================================================

DEBUG STUFF

===============================================================================
*/

// Draw the laghax HUD widget.
//
// Q2PRO-X follow-up: the laghax HUD owns its own base opacity via
// cl_laghax_hud_alpha and is independent from scr_alpha, matching the
// modern server browser / cvar browser / mod overlay model. If OLED UI
// protection is enabled, the final alpha is cl_laghax_hud_alpha *
// oled_ui_alpha. The widget colors and geometry stay identical; only the
// final emitted alpha changes.
//
// Q2PRO-X 0.97 laghax HUD extension (tz_laghax_hud_predicts_physics_overlay).
// Build a compact list of diagnostic predict / physics tokens for the
// laghax HUD. Called each frame; lazy-resolves the cvar pointers via
// Cvar_FindVar so we don't need cross-module extern plumbing.
//
// The two blocks use DIFFERENT display models on purpose:
//
//   - **predict block**: shows only the weapon / player predicts that are
//     currently enabled (effective). If a predict cvar is off, the token
//     is skipped. `rocket explosion` is additionally gated by the
//     parent `cl_predict_rockets` flag.
//
//   - **physics block**: MIXED model. The two mode cvars (`movement feel`
//     and `step smoothing`) are shown **always** with their current
//     value, including the `q2pro` default label, so the user can always
//     tell which mode is active without having to remember which cvar
//     has which default. The two boolean flags (`predict: legacy` /
//     `fixed move`) are shown **only when effective** because they're
//     default-off and only interesting when turned on.
//
// lh_lazy_cvar():
//   static cache of one cvar_t pointer, resolved once. Returns current
//   int value, or 0 if the cvar is not yet registered.
//
// lh_collect_predict_tokens() / lh_collect_physics_tokens():
//   fill a caller-provided fixed-size array of const char * with the
//   visible tokens in TZ order. Returns the number written.
//
// lh_pack_tokens_into_lines():
//   greedy line-wrapper. Takes N tokens and a max-body-char budget per
//   line, writes up to out_max lines of "<prefix><token>, <token>, ..."
//   into caller-provided fixed-size line buffers. Returns the number of
//   lines written.
//
// No heap allocation anywhere — all buffers are function-local or
// caller-provided.

static int lh_lazy_cvar(cvar_t **cache, const char *name)
{
    if (!*cache)
        *cache = Cvar_FindVar(name);
    return *cache ? (*cache)->integer : 0;
}

#define LH_MAX_PREDICT_TOKENS 13
#define LH_MAX_PHYSICS_TOKENS 6
#define LH_MAX_RUNTIME_TOKENS 12       /* ammo, sw×2, anim, rk, hb+ph, cg, mg, sg, idle */
#define LH_MAX_EXTRA_LINES    12       /* hard cap on how much the HUD can grow */
#define LH_LINE_BUF           96       /* per-line scratch buffer */
#define LH_RT_BUF             24       /* per-runtime-token scratch buffer */

static int lh_collect_predict_tokens(const char **toks, int max)
{
    static cvar_t *cv_rockets, *cv_rockets_expl, *cv_railgun, *cv_shotgun;
    static cvar_t *cv_super_shotgun, *cv_machinegun, *cv_chaingun, *cv_blaster;
    static cvar_t *cv_grenades, *cv_hand_grenades, *cv_hyperblaster, *cv_player;
    static char status_buf[32];   /* formatted countdown / missing-ping text */

    int n = 0;

    /* Consume the richer ping-gate status API so the overlay can render
     * all required states without duplicating gate logic here.
     *
     * Two-layer model (follow-up 3 — player predict consistency pass):
     *
     *   Weapon tokens obey:  master_enabled && gate_open (weapon gate)
     *   Player token obeys:  gate_base_open (pure ping gate, no master)
     *
     * Shared adaptive telemetry ("on in X.Xs", "off in X.Xs", "need +Xms")
     * is shown whenever ANY predict is configured and the adaptive gate is
     * active.  `any_wants` captures that: weapon predicts OR player predict.
     *
     * Rendering rules:
     *   weapon tokens  — only when master on AND gate_open
     *   player token   — only when gate_base_open AND raw cvar on
     *   off in X.Xs    — closing_pending && any_wants
     *   on in X.Xs     — !gate_base_open && opening_pending && any_wants
     *   need +Xms      — !gate_base_open && below threshold && any_wants     */
    ghost_ping_gate_status_t gs;
    Ghost_GetPingGateStatus(&gs);

    int pv = lh_lazy_cvar(&cv_player, "cl_predict_player");

    /* Q2PRO-X 2026-04-26: split the "wants gate open" predicate so the
     * shared adaptive telemetry can be labelled correctly.  Previously
     * a single `any_wants = weapon || player` produced unlabelled
     * "need +Xms" / "on in X.Xs" text whenever EITHER side wanted the
     * gate — which read as if WEAPON predict was trying to arm even
     * when cl_predict_weapons_enable was 0 (because cl_predict_player
     * defaults on).  Now: weapon-side telemetry only fires when the
     * weapon master is on AND a per-weapon raw is set; player-side
     * fires when player predict is on but weapon-side isn't, and gets
     * an explicit "player " prefix so PO can tell which subsystem the
     * gate is keeping closed. */
    bool player_raw_on = (pv >= 1);
    bool weapon_layer_wants = gs.master_enabled && gs.any_raw_weapon_enabled;
    bool player_layer_wants = player_raw_on;

    if (gs.master_enabled && gs.gate_open) {
        /* Weapon gate OPEN — show weapon predict tokens from raw cvars. */
        int rockets_on = lh_lazy_cvar(&cv_rockets, "cl_predict_rockets");
        if (n < max && rockets_on)
            toks[n++] = "rockets";
        if (n < max && rockets_on &&
            lh_lazy_cvar(&cv_rockets_expl, "cl_predict_rockets_explosion"))
            toks[n++] = "rocket explosion";
        if (n < max && lh_lazy_cvar(&cv_railgun,       "cl_predict_railgun"))        toks[n++] = "railgun";
        if (n < max && lh_lazy_cvar(&cv_shotgun,       "cl_predict_shotgun"))        toks[n++] = "shotgun";
        if (n < max && lh_lazy_cvar(&cv_super_shotgun, "cl_predict_super_shotgun"))  toks[n++] = "super shotgun";
        if (n < max && lh_lazy_cvar(&cv_machinegun,    "cl_predict_machinegun"))     toks[n++] = "machinegun";
        if (n < max && lh_lazy_cvar(&cv_chaingun,      "cl_predict_chaingun"))       toks[n++] = "chaingun";
        if (n < max && lh_lazy_cvar(&cv_blaster,       "cl_predict_blaster"))        toks[n++] = "blaster";
        if (n < max && lh_lazy_cvar(&cv_grenades,      "cl_predict_grenades"))       toks[n++] = "grenades";
        if (n < max && lh_lazy_cvar(&cv_hand_grenades, "cl_predict_hand_grenades"))  toks[n++] = "hand grenades";
        if (n < max && lh_lazy_cvar(&cv_hyperblaster,  "cl_predict_hyperblaster"))   toks[n++] = "hyperblaster";
    }

    /* Player token — gated on pure ping gate only (no weapon master). */
    if (gs.gate_base_open) {
        if (n < max && pv == 1)  toks[n++] = "player predict";
        else if (n < max && pv >= 2) toks[n++] = "player pred (dbg)";
    }

    /* Shared adaptive telemetry — applies to the single shared ping gate
     * and is relevant whenever any predict is waiting for it.  Label by
     * which subsystem currently wants the gate so unlabelled "need +Xms"
     * never reads as "weapon predict trying to arm despite master OFF".
     *
     * If both layers want the gate (weapon master ON + raw weapon ON +
     * player ON), the weapon-meaning prefix wins — same gate ticks for
     * both, no point spamming two countdowns. */
    const char *prefix = NULL;
    if (weapon_layer_wants)      prefix = "";
    else if (player_layer_wants) prefix = "player ";

    if (gs.adaptive_enabled && prefix) {
        if (gs.closing_pending && n < max) {
            /* Gate OPEN but dwell toward close — keep tokens visible. */
            float sec = gs.remaining_ms / 1000.0f;
            Q_snprintf(status_buf, sizeof(status_buf), "%soff in %.1fs", prefix, sec);
            toks[n++] = status_buf;
        } else if (!gs.gate_base_open) {
            if (gs.opening_pending) {
                /* Threshold reached, waiting for dwell to complete. */
                float sec = gs.remaining_ms / 1000.0f;
                Q_snprintf(status_buf, sizeof(status_buf), "%son in %.1fs", prefix, sec);
                if (n < max) toks[n++] = status_buf;
            } else if (gs.missing_ping_ms > 0) {
                /* Below threshold — show how much ping is still missing. */
                Q_snprintf(status_buf, sizeof(status_buf), "%sneed +%dms", prefix, gs.missing_ping_ms);
                if (n < max) toks[n++] = status_buf;
            }
        }
    }

    return n;
}

static int lh_collect_physics_tokens(const char **toks, int max,
                                     char feel_buf[32], char step_buf[32])
{
    static cvar_t *cv_feel, *cv_pred_move, *cv_step, *cv_fixedmove;

    int feel       = lh_lazy_cvar(&cv_feel,       "cl_movement_feel_mode");
    int pred_move  = lh_lazy_cvar(&cv_pred_move,  "cl_predict_move_mode");
    int step_mode  = lh_lazy_cvar(&cv_step,       "cl_step_smoothing_mode");
    int fixedmove  = lh_lazy_cvar(&cv_fixedmove,  "cl_fixedmove");

    int n = 0;

    /* movement feel — always shown with current value so the user knows at
     * a glance which feel mode is active. Per-token label ("feel: ...") so
     * the reader can distinguish it from the step-smoothing token even
     * when both live on the same wrapped line. */
    if (n < max) {
        Q_snprintf(feel_buf, 32, "feel: %s",
                   (feel == 1) ? "r1q2-like" : "q2pro");
        toks[n++] = feel_buf;
    }

    /* step smoothing — always shown with current value. Same reasoning. */
    if (n < max) {
        const char *step_label;
        switch (step_mode) {
        case 1:  step_label = "r1q2-1"; break;
        case 2:  step_label = "r1q2-2"; break;
        case 3:  step_label = "r1q2-3"; break;
        default: step_label = "q2pro";  break;
        }
        Q_snprintf(step_buf, 32, "step: %s", step_label);
        toks[n++] = step_buf;
    }

    /* client predict mode — only show when non-default (legacy). */
    if (n < max && pred_move == 1) toks[n++] = "predict: legacy";

    /* Fixed movement takes precedence in both feel profiles. */
    if (n < max && fixedmove == 1) toks[n++] = "fixed move";

    return n;
}

/* Q2PRO-X 1.0: collect the optional `rt:` runtime tokens from the ghost
 * layer snapshot API. Rules per MD/specifications/undated/tz_laghax_hud_weapon_predict_runtime.md:
 *   - show only live / meaningful runtime state;
 *   - zero-value tokens are suppressed;
 *   - if nothing interesting is active, caller emits the compact
 *     `rt: idle` line (not this helper's job).
 *
 * Each token points at a caller-provided scratch buffer so the strings
 * survive until the line-pack step. Buffer array layout mirrors the
 * feel_buf/step_buf approach used by the physics collector.
 *
 * The helper reads `cl_predict_debug` indirectly via the ghost layer
 * (debug mode zeroes suppress counters and handoff matches, which
 * naturally makes the tokens disappear — no explicit branch needed). */
static int lh_collect_runtime_tokens(const char **toks, int max,
                                     char bufs[LH_MAX_RUNTIME_TOKENS][LH_RT_BUF])
{
    /* Q2PRO-X 2026-04-26: every counter in this collector is weapon-
     * predict state (ammo gate, switch flags, gun anim, rocket / HB /
     * CG / MG suppression, idle dwell).  When cl_predict_weapons_enable
     * is 0 (master OFF), those numbers are stale by definition — stop
     * showing them so the rt: block doesn't read as "weapon predict
     * still doing things despite master off".  Cvar info already
     * promises this gate behaviour. */
    ghost_ping_gate_status_t pg;
    Ghost_GetPingGateStatus(&pg);
    if (!pg.master_enabled)
        return 0;

    ghost_runtime_stats_t st;
    if (!Ghost_GetRuntimeStats(&st))
        return 0;

    int n = 0;

    /* Ammo gate — only meaningful once the predictor has reconciled at
     * least once and either a predicted shot or a non-default tracker
     * value is in flight. Rendered as "ammo s<srv> p<pend> e<eff>". */
    if (n < max && st.ammo_valid &&
        (st.pending_ammo > 0 || st.effective_ammo != st.server_ammo)) {
        Q_snprintf(bufs[n], LH_RT_BUF, "ammo s%d p%d e%d",
                   st.server_ammo, st.pending_ammo, st.effective_ammo);
        toks[n] = bufs[n];
        n++;
    }

    /* Weapon switch gate — both flags can coexist under edge cases
     * (TZ §Weapon switch gate: show both when both active). */
    if (n < max && st.switch_pending) {
        Q_strlcpy(bufs[n], "sw pending", LH_RT_BUF);
        toks[n] = bufs[n]; n++;
    }
    if (n < max && st.switch_deferred) {
        Q_strlcpy(bufs[n], "sw deferred", LH_RT_BUF);
        toks[n] = bufs[n]; n++;
    }

    /* Predicted gun animation — show when predicted frame is running
     * or it disagrees with the server gunframe (even if prediction
     * just finished we still want the delta visible for one tick). */
    if (n < max && (st.pred_anim_active ||
                    st.pred_gunframe != st.server_gunframe)) {
        Q_snprintf(bufs[n], LH_RT_BUF, "anim %d/%d",
                   st.pred_gunframe, st.server_gunframe);
        toks[n] = bufs[n]; n++;
    }

    /* Rocket ghost state — any non-zero counter surfaces the token. */
    if (n < max && (st.rocket_active || st.rocket_suppressing ||
                    st.rocket_matched)) {
        Q_snprintf(bufs[n], LH_RT_BUF, "rk a%d s%d m%d",
                   st.rocket_active, st.rocket_suppressing, st.rocket_matched);
        toks[n] = bufs[n]; n++;
    }

    /* HB bolt state + fire phase. Include phase only when non-idle
     * (phase 0 is idle / "waiting for first fire frame" in ghost.c). */
    if (n < max && (st.hb_active || st.hb_suppressing || st.hb_matched ||
                    st.hb_mz_suppress)) {
        if (st.hb_fire_phase != 0) {
            Q_snprintf(bufs[n], LH_RT_BUF, "hb a%d s%d m%d mz%d ph%d",
                       st.hb_active, st.hb_suppressing, st.hb_matched,
                       st.hb_mz_suppress, st.hb_fire_phase);
        } else {
            Q_snprintf(bufs[n], LH_RT_BUF, "hb a%d s%d m%d mz%d",
                       st.hb_active, st.hb_suppressing, st.hb_matched,
                       st.hb_mz_suppress);
        }
        toks[n] = bufs[n]; n++;
    }

    /* CG / MG muzzle-flash suppress counters — shown only while nonzero. */
    if (n < max && st.cg_mz_suppress > 0) {
        Q_snprintf(bufs[n], LH_RT_BUF, "cg mz%d", st.cg_mz_suppress);
        toks[n] = bufs[n]; n++;
    }
    if (n < max && st.mg_mz_suppress > 0) {
        Q_snprintf(bufs[n], LH_RT_BUF, "mg mz%d", st.mg_mz_suppress);
        toks[n] = bufs[n]; n++;
    }

    /* Shotgun suppress windows still open. */
    if (n < max && st.sg_active_windows > 0) {
        Q_snprintf(bufs[n], LH_RT_BUF, "sg sup%d", st.sg_active_windows);
        toks[n] = bufs[n]; n++;
    }

    return n;
}

/* Greedy line wrapper. Builds up to `out_max` lines of the form
 *   "<prefix><token>, <token>, ..."
 * into caller-provided fixed-size line buffers. Returns the number of
 * lines actually produced (0..out_max).
 *
 * The clean way to think about the state machine: `cur` is the index of
 * the line currently being built. A line stays "in progress" until it
 * either wraps (when the next token wouldn't fit) or the token stream
 * ends. `cur_toks` tracks how many tokens are on the current line so we
 * can detect "empty line so far" (no separator yet) and "in-progress has
 * content" (commit at end).
 *
 * After the loop:
 *   - if cur_toks > 0 → the last line was committed implicitly, total = cur + 1
 *   - if cur_toks == 0 → there are no committed lines yet (n_toks == 0 or
 *     early break before the first token), total = 0
 *
 * Previous version used a single `n_lines` counter that was incremented
 * both on wrap AND at the post-loop commit, causing a double-count
 * whenever the break path fired — returning one more line than it
 * actually wrote, so the draw loop spilled into uninitialised lines.
 * This version uses `cur` as the single source of truth. */
static int lh_pack_tokens_into_lines(const char **toks, int n_toks,
                                     const char *prefix, int body_chars,
                                     char lines[LH_MAX_EXTRA_LINES][LH_LINE_BUF],
                                     int out_max)
{
    if (n_toks <= 0 || out_max <= 0)
        return 0;

    int cur      = 0;   /* index of the line currently being built */
    int cur_len  = 0;   /* chars on current line (body only, excludes prefix) */
    int cur_toks = 0;   /* tokens committed to current line so far */

    lines[0][0] = 0;

    for (int i = 0; i < n_toks; i++) {
        const char *tok = toks[i];
        int tlen    = (int)strlen(tok);
        int sep_len = (cur_toks > 0) ? 2 : 0;

        /* Does this token fit on the current line? */
        if (cur_toks > 0 && cur_len + sep_len + tlen > body_chars) {
            /* wrap: current line is done; move to the next slot. */
            if (cur + 1 >= out_max)
                break;  /* no more room — drop remaining tokens */
            cur++;
            lines[cur][0] = 0;
            cur_len  = 0;
            cur_toks = 0;
            sep_len  = 0;
        }

        /* A single token that's longer than body_chars still gets emitted
         * on its own line; it will clip visually, which is preferable to
         * silently dropping it. */
        if (sep_len > 0)
            Q_strlcat(lines[cur], ", ", LH_LINE_BUF);
        Q_strlcat(lines[cur], tok, LH_LINE_BUF);
        cur_len += sep_len + tlen;
        cur_toks++;
    }

    /* The last in-progress line is committed iff it has at least one
     * token on it. Otherwise the caller sees zero committed lines. */
    int n_lines = (cur_toks > 0) ? (cur + 1) : 0;

    /* Prepend the per-block prefix to each committed line. */
    for (int i = 0; i < n_lines; i++) {
        char tmp[LH_LINE_BUF];
        Q_snprintf(tmp, sizeof(tmp), "%s%s", prefix, lines[i]);
        Q_strlcpy(lines[i], tmp, LH_LINE_BUF);
    }

    return n_lines;
}

// Q2PRO-X OLED follow-up 3: position is read from cl_laghax_hud_x/y via
// LH_GetHudPosition() (default top-right of `hud_w, hud_h` when unset).
// Edit mode draws a visible outline around the widget. The drawn rect is
// cached via LH_SetHudDrawRect() so the mouse-side query can answer from
// the input event thread.
//
// `hud_w` / `hud_h` are HUD-logical pixels of the currently active
// workspace (content or full-window). Caller must have set the matching
// 2D presentation rect and hud_scale before calling.
//
// Q2PRO-X 0.97: also appends optional diagnostic rows below the baseline
// 4 rows when `cl_laghax_hud_show_predict_params` and/or
// `cl_laghax_hud_show_physics_params` are enabled. See the token /
// line-pack helpers above.
static void SCR_DrawHudGearButton(int x, int y, int w, int h,
                                  uint32_t bg, uint32_t fg)
{
    int size = min(w, h) - 4;
    if (size < 7)
        size = min(w, h) - 2;
    if (size < 5)
        return;

    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = max(1, size / 5);
    int core = max(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;

    R_DrawFill32(x, y, w, h, bg);
    R_DrawFill32(cx, gy, core, tooth, fg);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, fg);
    R_DrawFill32(gx, cy, tooth, core, fg);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, fg);
    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, fg);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, fg);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, fg);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, fg);
    R_DrawFill32(cx, cy, core, core, fg);
}

static void SCR_DrawLaghax(int hud_w, int hud_h)
{
    /* Q2PRO-X 1.5: the widget now has two independent reasons to exist —
     * the LagHax smoothing statistics, and the Ping adaptation network row.
     * A player who turned `cl_laghax` off, or who is training on a local
     * deathmatch-0 map, still wants the real/adapted ping; those gates are
     * about jitter statistics, not about ping. When only the network row
     * applies, the LagHax rows are skipped entirely rather than drawn as
     * zeros, so an inactive smoother can never look active. */
    lh_stats_t st;
    const bool have_lh = LH_GetStats(&st);
    if (!have_lh)
        memset(&st, 0, sizeof(st));

    /* Lazy-cache pointers for the three laghax-HUD content toggles. */
    static cvar_t *cv_show_predicts, *cv_show_physics, *cv_show_runtime;
    static cvar_t *cv_show_ping_adapt;
    int show_predicts = lh_lazy_cvar(&cv_show_predicts,
                                     "cl_laghax_hud_show_predict_params");
    int show_physics  = lh_lazy_cvar(&cv_show_physics,
                                     "cl_laghax_hud_show_physics_params");
    int show_runtime  = lh_lazy_cvar(&cv_show_runtime,
                                     "cl_laghax_hud_show_predict_runtime");
    /* Registered in LH_Init with default 1, so the lazy lookup always finds
     * it and the rows are on out of the box. */
    int show_ping_adapt = lh_lazy_cvar(&cv_show_ping_adapt,
                                       "cl_laghax_hud_show_ping_adapt");

    /* Q2PRO-X 2026-04-26: gate the runtime block on weapon master.
     * `cl_laghax_hud_show_predict_runtime` only displays weapon-predict
     * runtime counters; if `cl_predict_weapons_enable` is 0, those
     * counters are meaningless.  Folding the master into `show_runtime`
     * here means the block is suppressed AND the HUD doesn't widen for
     * the empty rt: row.  Same gate the predict-tokens path applies via
     * weapon_layer_wants. */
    {
        ghost_ping_gate_status_t pg;
        Ghost_GetPingGateStatus(&pg);
        if (!pg.master_enabled)
            show_runtime = 0;
    }

    const int CW    = CONCHAR_WIDTH;
    const int CH    = CONCHAR_HEIGHT;
    const int PAD   = 3;
    const int BAR_H = 5;
    static cvar_t *cv_laghax_alpha;
    float laghax_alpha = 0.85f;
    if (!cv_laghax_alpha)
        cv_laghax_alpha = Cvar_FindVar("cl_laghax_hud_alpha");
    if (cv_laghax_alpha)
        laghax_alpha = Cvar_ClampValue(cv_laghax_alpha, 0, 1);
    const float protected_alpha = laghax_alpha * SCR_OledGetUiAlpha();

    /* Width logic. When neither diagnostic section is drawn, stay at the
     * pre-0.97 width of 24 chars (192 px) so the baseline user sees a
     * pixel-identical widget. When extra sections are on and actually
     * produce tokens, widen to 36 chars (288 px) — 24 is too tight for
     * "pred: rockets, railgun, shotgun" type rows, causing 1-2 tokens per
     * line and eating all 12 extra slots on a default config. 36 fits
     * 3-4 tokens per line, keeping the predict block to ~4 lines and
     * leaving room for the physics block.
     *
     * Body budget = total chars minus the 6-char "pred: " / "phys: "
     * prefix. */
    const int NARROW_CHARS = 24;
    const int WIDE_CHARS   = 36;

    /* First, collect tokens into static-sized arrays so we can decide
     * the width and pack them in one pass. No packing happens yet. */
    const char *pred_toks[LH_MAX_PREDICT_TOKENS];
    const char *phys_toks[LH_MAX_PHYSICS_TOKENS];
    const char *rt_toks[LH_MAX_RUNTIME_TOKENS];
    char        rt_bufs[LH_MAX_RUNTIME_TOKENS][LH_RT_BUF];
    char        feel_buf[32];
    char        step_buf[32];
    int         n_pred_toks = 0;
    int         n_phys_toks = 0;
    int         n_rt_toks   = 0;

    /* The optional diagnostic blocks belong to the LagHax widget proper. When
     * only the Ping adaptation row keeps the widget alive, they stay off so
     * the network-only form is exactly one row. */
    if (!have_lh)
        show_predicts = show_physics = show_runtime = 0;

    if (show_predicts)
        n_pred_toks = lh_collect_predict_tokens(pred_toks, LH_MAX_PREDICT_TOKENS);
    if (show_physics)
        n_phys_toks = lh_collect_physics_tokens(phys_toks, LH_MAX_PHYSICS_TOKENS,
                                                feel_buf, step_buf);
    if (show_runtime)
        n_rt_toks = lh_collect_runtime_tokens(rt_toks, LH_MAX_RUNTIME_TOKENS,
                                              rt_bufs);

    /* Q2PRO-X 1.5 Ping adaptation row.
     *
     * Real is the filtered REAL RTT (no artificial delay); adapted is the
     * MEASURED effective RTT, not merely the requested target — so a target
     * that has not been reached yet reads honestly.  Unavailable values print
     * `--` rather than a misleading zero.  One cached snapshot read; no
     * roster or queue work happens per draw.
     *
     * The existing overlay still owns its own visibility: this never turns
     * LagHax or its HUD on. */
    char pa_rows[3][LH_LINE_BUF];
    int  pa_row_count = 0;
    int  pa_row_chars = 0;
    {
        ping_adapt_snapshot_t pas;
        if (show_ping_adapt &&
            (have_lh || LH_HudAllowedForNetworkRow()) &&
            CL_PingAdapt_GetSnapshot(&pas) && pas.requested_mode != PA_MODE_OFF) {
            char real_buf[8], adapted_buf[8];
            const char *state;

            /* While the autoport scan owns the link, adaptation is stood down
             * for its whole duration. Measurements would be meaningless there,
             * so the row says plainly that it is off and how far the scan has
             * got — a wait with a visible end instead of a dead-looking row. */
            if (pas.status == PA_STATUS_SUSPENDED) {
                int pct = NetAutoPort_Mode2ScanPercent();
                if (pct < 0)
                    pct = 0;
                Q_snprintf(pa_rows[pa_row_count], LH_LINE_BUF,
                           "ping adaptation OFF: port scan %d%%", pct);
                pa_row_count++;
                pa_row_chars = (int)strlen(pa_rows[0]);
                goto pa_rows_done;
            }

            /* PO, 2026-07-28: the real ping must ALWAYS be on screen, as
             * measured right now. The controller's own filter is frozen while
             * an autoport scan owns the link and empty during warm-up, which
             * is where `real=--` came from. Whenever nothing is being added the
             * measured RTT IS the real one, so it is used directly; the
             * filtered value is only preferred while a delay is actually being
             * injected, because the measured RTT then includes that delay. */
            if (pas.delay_ms > 0 && pas.real_ready && pas.real_rtt_ms >= 0)
                Q_snprintf(real_buf, sizeof(real_buf), "%d", pas.real_rtt_ms);
            else if (pas.effective_rtt_ms >= 0)
                Q_snprintf(real_buf, sizeof(real_buf), "%d", pas.effective_rtt_ms);
            else if (pas.real_ready && pas.real_rtt_ms >= 0)
                Q_snprintf(real_buf, sizeof(real_buf), "%d", pas.real_rtt_ms);
            else
                Q_strlcpy(real_buf, "--", sizeof(real_buf));

            /* PO, 2026-07-28: "an adapted ping must NEVER be engaged when the
             * real ping already exceeds the configured value". It never is —
             * D = max(0, T - R) makes that impossible — but printing the
             * measured RTT under the name `adapted` while nothing is being
             * added invited exactly that misreading twice. There is no adapted
             * ping when nothing is added, so the field says so instead of
             * showing a number that merely equals the real ping. */
            if (pas.delay_ms <= 0)
                Q_strlcpy(adapted_buf, "off", sizeof(adapted_buf));
            else if (pas.effective_rtt_ms >= 0)
                Q_snprintf(adapted_buf, sizeof(adapted_buf), "%d",
                           pas.effective_rtt_ms);
            else
                Q_strlcpy(adapted_buf, "--", sizeof(adapted_buf));

            /* Row 1 — the measurements, plus the ONE number that answers
             * "is it actually doing anything?". */
            Q_snprintf(pa_rows[pa_row_count], LH_LINE_BUF,
                       "ping real=%s adapted=%s add=+%dms",
                       real_buf, adapted_buf, pas.delay_ms);
            pa_row_count++;

            /* Row 2 — modelled on the weapon-predict rows, which never leave
             * the user guessing whether the feature is doing anything: the
             * configured mode, an explicit on/off, the reason when it is off,
             * and the countdown only where a re-evaluation can actually change
             * the answer.
             *
             * PO, 2026-07-28: during a full autoport port scan the row showed
             * `real=--` next to a `next 0.0s` that never moved, which read as a
             * broken feature rather than a deliberately suspended one. */
            {
                char detail[48];
                const bool on = (pas.status == PA_STATUS_ACTIVE);
                /* An autoport scan ends on its own schedule and an unsupported
                 * mod will not change; a countdown there is noise. */
                const bool show_next = (pas.status != PA_STATUS_SUSPENDED &&
                                        pas.status != PA_STATUS_UNSUPPORTED);

                if (on) {
                    Q_snprintf(detail, sizeof(detail), "target %dms%s",
                               pas.target_ms, pas.capped ? " capped" : "");
                } else if (pas.status == PA_STATUS_WAITING && !pas.real_ready) {
                    /* The same shape as `pred: on in 6.2s` — progress towards
                     * working, not a bare "waiting". */
                    Q_snprintf(detail, sizeof(detail), "measuring %d/%d",
                               pas.real_samples, PA_RTT_MIN_SAMPLES);
                } else if (pas.status == PA_STATUS_WAITING) {
                    Q_strlcpy(detail, "waiting for players", sizeof(detail));
                } else {
                    state = pa_status_short(pas.status);
                    Q_strlcpy(detail, state ? state : "unknown", sizeof(detail));
                }

                if (show_next)
                    Q_snprintf(pa_rows[pa_row_count], LH_LINE_BUF,
                               "padapt: %s %s, %s, next %.1fs",
                               pas.compact_label ? pas.compact_label : "off",
                               on ? "ON" : "OFF", detail,
                               pas.next_eval_ms / 1000.0f);
                else
                    Q_snprintf(pa_rows[pa_row_count], LH_LINE_BUF,
                               "padapt: %s %s, %s",
                               pas.compact_label ? pas.compact_label : "off",
                               on ? "ON" : "OFF", detail);
            }
            pa_row_count++;

            /* Row 3 — only when a Players cohort actually resolved, so the
             * number the target follows is visible next to the target. */
            if (pas.requested_mode == PA_MODE_AUTO &&
                pas.source == PA_SRC_PLAYERS && pas.cohort_ready) {
                Q_snprintf(pa_rows[pa_row_count], LH_LINE_BUF,
                           "peers: %d @ %dms (%s)", pas.peer_count,
                           pas.peer_mean_ms,
                           pas.roster == PA_ROSTER_OPENTDM ? "opentdm" : "openffa");
                pa_row_count++;
            }

            for (int i = 0; i < pa_row_count; i++) {
                int n = (int)strlen(pa_rows[i]);
                if (n > pa_row_chars)
                    pa_row_chars = n;
            }
        }
pa_rows_done: ;
    }

    /* Neither reason applies: nothing to draw.  Clear the cached hit
     * rectangles too (PO Bugs/2 2026-08-07): when a hide policy (local
     * server, deathmatch 0, demo) suppresses the whole widget, a stale rect
     * from the last visible frame must not keep the invisible settings gear
     * clickable. */
    if (!have_lh && !pa_row_count) {
        LH_SetHudDrawRect(0, 0, 0, 0);
        LH_SetHudSettingsButtonRect(0, 0, 0, 0);
        return;
    }

    /* Auto-hide: after the configured quiet time the widget leaves the
     * screen; a non-green NETWORK reading or a predict flip brings it back
     * (prediction-error spikes on lifts deliberately do not).  The cached
     * hit rectangles are cleared so a hidden widget is not click-a-ghost. */
    if (LH_HudAutoHidden(st.net_stress, have_lh)) {
        LH_SetHudDrawRect(0, 0, 0, 0);
        LH_SetHudSettingsButtonRect(0, 0, 0, 0);
        return;
    }

    /* Any non-empty optional block widens the HUD; the rt block also
     * counts when the toggle is on even if there are zero live tokens,
     * since we'll emit the compact `rt: idle` line instead. */
    bool have_extra_content =
        (n_pred_toks > 0 || n_phys_toks > 0 || n_rt_toks > 0 || show_runtime);
    int body_chars_calc = have_extra_content ? WIDE_CHARS : NARROW_CHARS;
    /* Width follows actual content, so the ping row can never be clipped and
     * can never push the settings gear off the frame. */
    if (pa_row_chars > body_chars_calc)
        body_chars_calc = pa_row_chars;
    /* In the network-only form the FIRST row is one of the long ping rows
     * rather than the short `LAGHAX[..]` title, so the gear would sit on top
     * of its tail. Reserve the gear's width in characters. */
    if (!have_lh)
        body_chars_calc += (CH + 10 + CW - 1) / CW;
    const int BODY_CHARS = body_chars_calc;
    const int OW         = BODY_CHARS * CW;
    const int body_budget = BODY_CHARS - 6;

    /* Pack the collected tokens into wrapped lines. This runs AFTER we
     * know BODY_CHARS, so wrap decisions use the final width. */
    char extra_lines[LH_MAX_EXTRA_LINES][LH_LINE_BUF];
    /* Per-row colour so the three concerns are separable at a glance instead
     * of being one grey wall of text: ping blue, predicts orange, runtime
     * yellow, physics unchanged. */
    uint32_t extra_colors[LH_MAX_EXTRA_LINES];
    const uint32_t COL_PING = MakeColor(120, 185, 255, 255);   /* blue   */
    const uint32_t COL_PRED = MakeColor(255, 165,  60, 255);   /* orange */
    const uint32_t COL_RT   = MakeColor(255, 225,  80, 255);   /* yellow */
    const uint32_t COL_DEF  = MakeColor(200, 200, 220, 255);
    int  extra_line_count = 0;
    {
        int remaining = LH_MAX_EXTRA_LINES;

        /* Ping adaptation goes first so it stays adjacent to the stress rows
         * it explains, and so the diagnostic predict/physics blocks below
         * cannot push it out of the line budget. */
        for (int i = 0; i < pa_row_count && remaining > 0; i++) {
            Q_strlcpy(extra_lines[extra_line_count], pa_rows[i], LH_LINE_BUF);
            extra_colors[extra_line_count] = COL_PING;
            extra_line_count++;
            remaining = LH_MAX_EXTRA_LINES - extra_line_count;
        }

        if (n_pred_toks > 0 && remaining > 0) {
            int added = lh_pack_tokens_into_lines(pred_toks, n_pred_toks,
                                                  "pred: ", body_budget,
                                                  extra_lines + extra_line_count,
                                                  remaining);
            for (int i = 0; i < added; i++)
                extra_colors[extra_line_count + i] = COL_PRED;
            extra_line_count += added;
            remaining         = LH_MAX_EXTRA_LINES - extra_line_count;
        }
        if (n_phys_toks > 0 && remaining > 0) {
            int added = lh_pack_tokens_into_lines(phys_toks, n_phys_toks,
                                                  "phys: ", body_budget,
                                                  extra_lines + extra_line_count,
                                                  remaining);
            for (int i = 0; i < added; i++)
                extra_colors[extra_line_count + i] = COL_DEF;
            extra_line_count += added;
            remaining         = LH_MAX_EXTRA_LINES - extra_line_count;
        }

        /* Runtime block (Q2PRO-X 1.0). When the toggle is enabled but
         * the ghost layer has nothing interesting to report, emit the
         * compact `rt: idle` line so the user knows the HUD responded
         * to the toggle rather than silently staying empty. */
        if (show_runtime && remaining > 0) {
            if (n_rt_toks > 0) {
                int added = lh_pack_tokens_into_lines(rt_toks, n_rt_toks,
                                                      "rt: ", body_budget,
                                                      extra_lines + extra_line_count,
                                                      remaining);
                for (int i = 0; i < added; i++)
                    extra_colors[extra_line_count + i] = COL_RT;
                extra_line_count += added;
            } else if (extra_line_count < LH_MAX_EXTRA_LINES) {
                Q_strlcpy(extra_lines[extra_line_count],
                          "rt: idle", LH_LINE_BUF);
                extra_colors[extra_line_count] = COL_RT;
                extra_line_count++;
            }
        }
    }

    /* Height is baseline (3 text rows + bar) + however many extra rows
     * we actually produced. If both toggles are off or neither produced
     * any tokens, extra_line_count is 0 and the widget is pixel-identical
     * to the pre-0.97 build. */
    const int EXTRA_H = extra_line_count * CH;
    /* Without LagHax stats there is no title / error / bar / stress block,
     * so the frame shrinks to exactly the rows that are actually drawn. */
    const int BASE_H  = have_lh ? (3 * CH + BAR_H + 2) : 0;
    const int OH    = BASE_H + PAD * 2 + EXTRA_H;
    const int FULL_W = OW + PAD * 2;                   /* background frame */
    const int FULL_H = OH + PAD * 2;

    /* position: custom from cvar, or default top-right */
    int ox, oy;
    int custom_x, custom_y;
    if (LH_GetHudPosition(&custom_x, &custom_y)) {
        ox = custom_x + PAD;  // cvar stores background top-left; draw anchor is inset by PAD
        oy = custom_y + PAD;
    } else {
        ox = hud_w - OW - 4;
        oy = 4;
    }

    /* clamp to workspace so the widget stays visible even if the saved
     * position points outside the current workspace (e.g. user saved in
     * full-window workspace and then disabled the pillarbox toggle). */
    if (!LH_IsHudWorkspaceFull() && !LH_HudEditActive()) {
        int px=ox-PAD, py=oy-PAD;
        AH_Position(AH_LAGHAX,hud_w,hud_h,FULL_W,FULL_H,&px,&py);
        ox=px+PAD; oy=py+PAD;
    }
    if (ox - PAD < 0) ox = PAD;
    if (oy - PAD < 0) oy = PAD;
    if (ox - PAD + FULL_W > hud_w) ox = hud_w - FULL_W + PAD;
    if (oy - PAD + FULL_H > hud_h) oy = hud_h - FULL_H + PAD;

    /* dark background — obey both scr_alpha and OLED UI breathing */
    R_DrawFill32(ox - PAD, oy - PAD, FULL_W, FULL_H,
                 SCR_ScaleColorAlpha(MakeColor(0, 0, 0, 180), protected_alpha));

    /* edit-mode highlight outline */
    if (LH_HudEditActive()) {
        uint32_t edge = SCR_ScaleColorAlpha(MakeColor(120, 200, 255, 220), protected_alpha);
        int bx = ox - PAD, by = oy - PAD, bw = FULL_W, bh = FULL_H;
        R_DrawFill32(bx,          by,          bw, 1,  edge);
        R_DrawFill32(bx,          by + bh - 1, bw, 1,  edge);
        R_DrawFill32(bx,          by,          1,  bh, edge);
        R_DrawFill32(bx + bw - 1, by,          1,  bh, edge);
    }

    /* Small settings gear in the top-right corner of the laghax HUD. */
    int cfg_w = CH + 4;
    int cfg_h = CH + 2;
    int cfg_x = ox - PAD + FULL_W - cfg_w - 3;
    int cfg_y = oy - PAD + 3;
    SCR_DrawHudGearButton(cfg_x, cfg_y, cfg_w, cfg_h,
                          SCR_ScaleColorAlpha(MakeColor(40, 45, 65, 210), protected_alpha),
                          SCR_ScaleColorAlpha(MakeColor(200, 220, 255, 255), protected_alpha));

    /* stress-based color for title and stress row */
    uint32_t stress_col;
    if (st.total_stress < 0.35f)
        stress_col = U32_GREEN;
    else if (st.total_stress < 0.65f)
        stress_col = U32_YELLOW;
    else
        stress_col = U32_RED;

    char buf[64];
    int x = ox;
    int y = oy;

    /* The four LagHax rows below describe the smoothing algorithm. When it is
     * not running they are skipped outright — drawing them as zeros would
     * make an inactive smoother look active. */
    if (have_lh) {

    /* row 0: mode + current window */
    Q_snprintf(buf, sizeof(buf), "LAGHAX[%d] wnd=%dms",
               st.mode, (int)st.window_ms);
    R_SetColor(SCR_ScaleColorAlpha(stress_col, protected_alpha));
    scr_hud_chrome_draw(x, y, 0, MAX_STRING_CHARS, buf, scr.font_pic);
    R_ClearColor();
    y += CH;

    /* row 1: raw error vs smoothed correction */
    Q_snprintf(buf, sizeof(buf), "err=%4.1fwu  smo=%4.1fwu",
               st.target_wu, st.smooth_wu);
    R_SetColor(SCR_ScaleColorAlpha(U32_WHITE, protected_alpha));
    scr_hud_chrome_draw(x, y, 0, MAX_STRING_CHARS, buf, scr.font_pic);
    R_ClearColor();
    y += CH;

    /* row 2: error bar — smooth (colored) + target marker (yellow) */
    {
        const float REF = 32.0f;    /* full-bar reference in world units */
        R_DrawFill32(x, y, OW, BAR_H,
                     SCR_ScaleColorAlpha(MakeColor(30, 30, 30, 220), protected_alpha));

        int smo_px = (int)(st.smooth_wu / REF * OW);
        if (smo_px > OW) smo_px = OW;
        if (smo_px > 0) {
            uint32_t bc = (st.smooth_wu < 8.0f)
                ? MakeColor(0, 200, 80, 255)
                : (st.smooth_wu < 20.0f
                    ? MakeColor(220, 200, 0, 255)
                    : MakeColor(220, 60, 0, 255));
            R_DrawFill32(x, y, smo_px, BAR_H, SCR_ScaleColorAlpha(bc, protected_alpha));
        }

        /* target error marker */
        int tgt_px = (int)(st.target_wu / REF * OW);
        if (tgt_px >= OW) tgt_px = OW - 2;
        if (tgt_px >= 0)
            R_DrawFill32(x + tgt_px, y, 2, BAR_H,
                         SCR_ScaleColorAlpha(MakeColor(255, 255, 80, 255), protected_alpha));
    }
    y += BAR_H + 2;

    /* row 3: stress breakdown */
    Q_snprintf(buf, sizeof(buf), "n=%.2f p=%.2f tot=%.2f",
               st.net_stress, st.pred_stress, st.total_stress);
    R_SetColor(SCR_ScaleColorAlpha(stress_col, protected_alpha));
    scr_hud_chrome_draw(x, y, 0, MAX_STRING_CHARS, buf, scr.font_pic);
    R_ClearColor();

    }   /* have_lh */

    /* Q2PRO-X 0.97: diagnostic rows for enabled predicts / physics params.
     * Rendered in a subdued white color so they don't visually compete
     * with the stress-colored baseline rows. All lines already contain
     * their "pred: " / "phys: " prefix (added by lh_pack_tokens_into_lines). */
    for (int i = 0; i < extra_line_count; i++) {
        /* With the LagHax block present, `y` still sits on the stress row, so
         * each extra line advances first. Without it, the first extra line is
         * the top of the widget. */
        if (have_lh || i > 0)
            y += CH;
        R_SetColor(SCR_ScaleColorAlpha(extra_colors[i], protected_alpha));
        scr_hud_chrome_draw(x, y, 0, MAX_STRING_CHARS, extra_lines[i], scr.font_pic);
        R_ClearColor();
    }

    /* Cache the drawn rect in raw WINDOW pixels (not HUD-logical) so the
     * input-event side can answer "is this window pixel over the HUD?"
     * without replicating the layout math. hud_w / hud_h already account
     * for scr.hud_scale, so multiplying by (1/hud_scale) gets us back to
     * workspace physical pixels; then we add the workspace origin to
     * reach raw window pixels. */
    {
        /* The pass was set up with the user's text scale folded in, so the
         * hit-test rectangle has to use the SAME factor or dragging and the
         * gear button would drift as soon as the size is changed. */
        float eff_scale = LH_GetScale() * scr.hud_scale;
        float inv_scale = eff_scale > 0 ? 1.0f / eff_scale : 1.0f;
        int bx_hud = ox - PAD;
        int by_hud = oy - PAD;
        int ws_origin_x = LH_IsHudWorkspaceFull() ? 0 : scr_present.x;
        int ws_origin_y = LH_IsHudWorkspaceFull() ? 0 : scr_present.y;
        int rect_x = (int)(bx_hud * inv_scale + 0.5f) + ws_origin_x;
        int rect_y = (int)(by_hud * inv_scale + 0.5f) + ws_origin_y;
        int rect_w = (int)(FULL_W * inv_scale + 0.5f);
        int rect_h = (int)(FULL_H * inv_scale + 0.5f);
        int cfg_rect_x = (int)(cfg_x * inv_scale + 0.5f) + ws_origin_x;
        int cfg_rect_y = (int)(cfg_y * inv_scale + 0.5f) + ws_origin_y;
        int cfg_rect_w = (int)(cfg_w * inv_scale + 0.5f);
        int cfg_rect_h = (int)(cfg_h * inv_scale + 0.5f);
        LH_SetHudDrawRect(rect_x, rect_y, rect_w, rect_h);
        if (protected_alpha>0) AH_PickWindow(AH_LAGHAX,(vrect_t){rect_x,rect_y,rect_w,rect_h});
        LH_SetHudSettingsButtonRect(cfg_rect_x, cfg_rect_y, cfg_rect_w, cfg_rect_h);
    }
}

// Top-level wrapper invoked from SCR_UpdateScreen (not from SCR_Draw2D).
// Chooses between content-rect workspace and full-window workspace based
// on LH_IsHudWorkspaceFull(), sets up the 2D viewport and scale, and calls
// the real draw. This keeps the HUD decoupled from the HUD layer and lets
// it live in the pillarbox free area when the user opts in.
static void SCR_DrawLaghaxTopLevel(void)
{
    bool workspace_full = LH_IsHudWorkspaceFull();

    if (workspace_full) {
        // Reset to full-window coordinates for the draw pass, then restore
        // the content rect afterwards so the next draws (console, loading
        // plaque) land in the correct viewport.
        R_SetPresentationRect(0, 0, 0, 0);
    }

    /* Q2PRO-X 1.5: own text-size multiplier, same shape as the OpenTDM team
     * HUD below. A larger user scale means a smaller logical workspace, which
     * is what makes the glyphs bigger. */
    float lh_scale = LH_GetScale() * scr.hud_scale;
    R_SetScale(lh_scale);
    int hud_w = Q_rint((workspace_full ? r_config.width  : scr_present.width)  * lh_scale);
    int hud_h = Q_rint((workspace_full ? r_config.height : scr_present.height) * lh_scale);
    SCR_DrawLaghax(hud_w, hud_h);
    R_SetScale(1.0f);

    if (workspace_full) {
        R_SetPresentationRect(scr_present.x, scr_present.y,
                              scr_present.width, scr_present.height);
    }
}

// Q2PRO-X 1.0: passive OpenTDM Team HUD. Same top-level wrapper shape as
// LAGHAX — decides between content-rect and full-window 2D workspace,
// scales to HUD-logical pixels, then delegates to the module draw. Gate
// on OTH_IsActive() short-circuits when off / non-OpenTDM / spectator.
static void SCR_DrawOpenTDMTeamHudTopLevel(void)
{
    if (!OTH_IsActive())
        return;

    bool workspace_full = OTH_IsHudWorkspaceFull();
    if (workspace_full)
        R_SetPresentationRect(0, 0, 0, 0);

    float oth_scale = OTH_GetScale() * scr.hud_scale;
    R_SetScale(oth_scale);
    int hud_w = Q_rint((workspace_full ? r_config.width  : scr_present.width)  * oth_scale);
    int hud_h = Q_rint((workspace_full ? r_config.height : scr_present.height) * oth_scale);
    OTH_Draw(hud_w, hud_h, scr.font_pic);
    R_SetScale(1.0f);

    if (workspace_full) {
        R_SetPresentationRect(scr_present.x, scr_present.y,
                              scr_present.width, scr_present.height);
    }
}

// Q2PRO-X 1.5 Network God HUD — same wrapper shape as the Performance HUD.
// Self-gating: no layout and no draw while `cl_network_god_hud 0`.
static void SCR_DrawNetworkGodHudTopLevel(void)
{
    if (!CL_NetworkGod_HudActive())
        return;

    const float ng_scale = CL_NetworkGod_HudScale() * scr.hud_scale;
    R_SetScale(ng_scale);
    int hud_w = Q_rint(scr_present.width  * ng_scale);
    int hud_h = Q_rint(scr_present.height * ng_scale);
    CL_NetworkGod_HudDraw(hud_w, hud_h, scr.font_pic);
    R_SetScale(1.0f);
}

// Q2PRO-X 1.5 Performance & Budget HUD — same wrapper shape as LAGHAX and the
// OpenTDM team HUD: pick the content-rect or full-window 2D workspace, apply
// the widget's own text scale, delegate to the module, restore.  Self-gating:
// the module draws nothing (and publishes nothing) while its master is off.
static void SCR_DrawPerfBudgetHudTopLevel(void)
{
    if (!PBH_IsActive())
        return;

    const bool workspace_full = PBH_IsHudWorkspaceFull();
    if (workspace_full)
        R_SetPresentationRect(0, 0, 0, 0);

    const float pbh_scale = PBH_GetScale() * scr.hud_scale;
    R_SetScale(pbh_scale);
    int hud_w = Q_rint((workspace_full ? r_config.width  : scr_present.width)  * pbh_scale);
    int hud_h = Q_rint((workspace_full ? r_config.height : scr_present.height) * pbh_scale);
    PBH_Draw(hud_w, hud_h, scr.font_pic);
    R_SetScale(1.0f);

    if (workspace_full) {
        R_SetPresentationRect(scr_present.x, scr_present.y,
                              scr_present.width, scr_present.height);
    }
}

static void SCR_DrawTurtle(void)
{
    int x, y;

    if (scr_showturtle->integer <= 0)
        return;

    if (!cl.frameflags)
        return;

    x = CONCHAR_WIDTH;
    y = scr.hud_height - 11 * CONCHAR_HEIGHT;

#define DF(f) \
    if (cl.frameflags & FF_##f) { \
        SCR_PickTextLine(AH_DIAGNOSTICS,x,y,0,#f,sizeof(#f)); \
        SCR_DrawString(x, y, UI_ALTCOLOR, #f); \
        y += CONCHAR_HEIGHT; \
    }

    if (scr_showturtle->integer > 1) {
        DF(SUPPRESSED)
    }
    DF(CLIENTPRED)
    if (scr_showturtle->integer > 1) {
        DF(CLIENTDROP)
        DF(SERVERDROP)
    }
    DF(BADFRAME)
    DF(OLDFRAME)
    DF(OLDENT)
    DF(NODELTA)

#undef DF
}

#if USE_DEBUG

static void SCR_DrawDebugStats(void)
{
    char buffer[MAX_QPATH];
    int i, j;
    int x, y;

    j = scr_showstats->integer;
    if (j <= 0)
        return;

    if (j > cl.max_stats)
        j = cl.max_stats;

    x = CONCHAR_WIDTH;
    y = (scr.hud_height - j * CONCHAR_HEIGHT) / 2;
    for (i = 0; i < j; i++) {
        Q_snprintf(buffer, sizeof(buffer), "%2d: %d", i, cl.frame.ps.stats[i]);
        if (cl.oldframe.ps.stats[i] != cl.frame.ps.stats[i]) {
            R_SetColor(U32_RED);
        }
        R_DrawString(x, y, 0, MAX_STRING_CHARS, buffer, scr.font_pic);
        R_ClearColor();
        y += CONCHAR_HEIGHT;
    }
}

static void SCR_DrawDebugPmove(void)
{
    static const char * const types[] = {
        "NORMAL", "SPECTATOR", "DEAD", "GIB", "FREEZE"
    };
    static const char * const flags[] = {
        "DUCKED", "JUMP_HELD", "ON_GROUND",
        "TIME_WATERJUMP", "TIME_LAND", "TIME_TELEPORT",
        "NO_PREDICTION", "TELEPORT_BIT"
    };
    unsigned i, j;
    int x, y;

    if (!scr_showpmove->integer)
        return;

    x = CONCHAR_WIDTH;
    y = (scr.hud_height - 2 * CONCHAR_HEIGHT) / 2;

    i = cl.frame.ps.pmove.pm_type;
    if (i > PM_FREEZE)
        i = PM_FREEZE;

    R_DrawString(x, y, 0, MAX_STRING_CHARS, types[i], scr.font_pic);
    y += CONCHAR_HEIGHT;

    j = cl.frame.ps.pmove.pm_flags;
    for (i = 0; i < 8; i++) {
        if (j & (1 << i)) {
            x = R_DrawString(x, y, 0, MAX_STRING_CHARS, flags[i], scr.font_pic);
            x += CONCHAR_WIDTH;
        }
    }
}

#endif

//============================================================================

// Sets scr_vrect, the coordinates of the rendered window
static void SCR_CalcVrect(void)
{
    int     size;

    // bound viewsize
    size = Cvar_ClampInteger(scr_viewsize, 40, 100);

    scr_vrect.width = scr.hud_width * size / 100;
    scr_vrect.height = scr.hud_height * size / 100;

    scr_vrect.x = (scr.hud_width - scr_vrect.width) / 2;
    scr_vrect.y = (scr.hud_height - scr_vrect.height) / 2;
}

/*
=================
SCR_SizeUp_f

Keybinding command
=================
*/
static void SCR_SizeUp_f(void)
{
    Cvar_SetInteger(scr_viewsize, scr_viewsize->integer + 10, FROM_CONSOLE);
}

/*
=================
SCR_SizeDown_f

Keybinding command
=================
*/
static void SCR_SizeDown_f(void)
{
    Cvar_SetInteger(scr_viewsize, scr_viewsize->integer - 10, FROM_CONSOLE);
}

/*
=================
SCR_Sky_f

Set a specific sky and rotation speed. If empty sky name is provided, falls
back to server defaults.
=================
*/
static void SCR_Sky_f(void)
{
    char    *name;
    float   rotate;
    vec3_t  axis;
    int     argc = Cmd_Argc();

    if (argc < 2) {
        Com_Printf("Usage: sky <basename> [rotate] [axis x y z]\n");
        return;
    }

    if (cls.state != ca_active) {
        Com_Printf("No map loaded.\n");
        return;
    }

    name = Cmd_Argv(1);
    if (!*name) {
        CL_SetSky();
        return;
    }

    if (argc > 2)
        rotate = Q_atof(Cmd_Argv(2));
    else
        rotate = 0;

    if (argc == 6) {
        axis[0] = Q_atof(Cmd_Argv(3));
        axis[1] = Q_atof(Cmd_Argv(4));
        axis[2] = Q_atof(Cmd_Argv(5));
    } else
        VectorSet(axis, 0, 0, 1);

    R_SetSky(name, rotate, true, axis);
}

/*
================
SCR_TimeRefresh_f
================
*/
static void SCR_TimeRefresh_f(void)
{
    int     i;
    unsigned    start, stop;
    float       time;

    if (cls.state != ca_active) {
        Com_Printf("No map loaded.\n");
        return;
    }

    start = Sys_Milliseconds();

    cl.refdef.frametime = 0.0f;
    if (Cmd_Argc() == 2) {
        // run without page flipping
        R_BeginFrame();
        for (i = 0; i < 128; i++) {
            cl.refdef.viewangles[1] = i / 128.0f * 360.0f;
            R_RenderFrame(&cl.refdef);
        }
        R_EndFrame();
    } else {
        for (i = 0; i < 128; i++) {
            cl.refdef.viewangles[1] = i / 128.0f * 360.0f;

            R_BeginFrame();
            R_RenderFrame(&cl.refdef);
            R_EndFrame();
        }
    }

    stop = Sys_Milliseconds();
    time = (stop - start) * 0.001f;
    Com_Printf("%f seconds (%f fps)\n", time, 128.0f / time);
}


//============================================================================

static void crosshair_pic_size(qhandle_t pic, float scale, int *width, int *height)
{
    int w, h;
    R_GetPicSize(&w, &h, pic);
    scale = Q_clipf(scale, 0.1f, 10.0f);
    *width = Q_rint(w * scale);
    *height = Q_rint(h * scale);
}

static void ch_scale_changed(cvar_t *self)
{
    float scale = Cvar_ClampValue(self, 0.1f, 10.0f);
    crosshair_pic_size(scr.crosshair_pic, scale, &scr.crosshair_width, &scr.crosshair_height);
    crosshair_pic_size(scr.hit_marker_pic, scale, &scr.hit_marker_width, &scr.hit_marker_height);
}

static void ch_color_changed(cvar_t *self)
{
    if (ch_health->integer) {
        SCR_SetCrosshairColor();
    } else {
        scr.crosshair_color.u8[0] = Cvar_ClampValue(ch_red, 0, 1) * 255;
        scr.crosshair_color.u8[1] = Cvar_ClampValue(ch_green, 0, 1) * 255;
        scr.crosshair_color.u8[2] = Cvar_ClampValue(ch_blue, 0, 1) * 255;
    }
    scr.crosshair_color.u8[3] = Cvar_ClampValue(ch_alpha, 0, 1) * 255;
}

static void scr_crosshair_changed(cvar_t *self)
{
    if (self->integer > 0) {
        scr.crosshair_pic = R_RegisterImage(va("ch%i", self->integer), IT_PIC, IF_PERMANENT | IF_CROSSHAIR);
        ch_scale_changed(ch_scale);
    } else {
        scr.crosshair_pic = 0;
    }
}

/* Q2PRO-X zoom crosshair override handlers. Mirror the base
 * ch_*_changed / scr_crosshair_changed pipeline but write to
 * scr.zoom_crosshair_* instead. Health-based color, when enabled,
 * is recomputed per-frame inside SCR_SetCrosshairColor. */
static void zoom_ch_scale_changed(cvar_t *self)
{
    float scale = Cvar_ClampValue(self, 0.1f, 10.0f);
    crosshair_pic_size(scr.zoom_crosshair_pic, scale, &scr.zoom_crosshair_width, &scr.zoom_crosshair_height);
}

static void zoom_ch_color_changed(cvar_t *self)
{
    if (cl_zoom_ch_health && cl_zoom_ch_health->integer) {
        /* RGB comes from SCR_SetCrosshairColor() per-frame. */
    } else {
        scr.zoom_crosshair_color.u8[0] = Cvar_ClampValue(cl_zoom_ch_red,   0, 1) * 255;
        scr.zoom_crosshair_color.u8[1] = Cvar_ClampValue(cl_zoom_ch_green, 0, 1) * 255;
        scr.zoom_crosshair_color.u8[2] = Cvar_ClampValue(cl_zoom_ch_blue,  0, 1) * 255;
    }
    scr.zoom_crosshair_color.u8[3] = Cvar_ClampValue(cl_zoom_ch_alpha, 0, 1) * 255;
}

static void cl_zoom_crosshair_changed(cvar_t *self)
{
    if (self->integer > 0) {
        scr.zoom_crosshair_pic = R_RegisterImage(va("ch%i", self->integer), IT_PIC, IF_PERMANENT | IF_CROSSHAIR);
        zoom_ch_scale_changed(cl_zoom_ch_scale);
    } else {
        scr.zoom_crosshair_pic = 0;
    }
}

/* Compute health-based crosshair RGB into the first three bytes of
 * `out`, leaving out[3] (alpha) untouched. Shared by base and zoom
 * crosshair paths so the gradient is identical. */
static void scr_health_color_rgb(uint8_t out[3])
{
    int health = cl.frame.ps.stats[STAT_HEALTH];

    if (health <= 0) {
        out[0] = 0;
        out[1] = 0;
        out[2] = 0;
        return;
    }

    // red
    out[0] = 255;

    // green
    if (health >= 66)
        out[1] = 255;
    else if (health < 33)
        out[1] = 0;
    else
        out[1] = (255 * (health - 33)) / 33;

    // blue
    if (health >= 99)
        out[2] = 255;
    else if (health < 66)
        out[2] = 0;
    else
        out[2] = (255 * (health - 66)) / 33;
}

void SCR_SetCrosshairColor(void)
{
    if (ch_health->integer)
        scr_health_color_rgb(scr.crosshair_color.u8);

    /* Keep the zoom cache in lockstep when zoom-specific
     * ch_health is enabled, so the swap in SCR_DrawCrosshair is
     * the only moving part and no frame is ever stale. */
    if (cl_zoom_ch_health && cl_zoom_ch_health->integer)
        scr_health_color_rgb(scr.zoom_crosshair_color.u8);
}

void SCR_ModeChanged(void)
{
    IN_Activate();
    Con_CheckResize();
    UI_ModeChanged();
    cls.disable_screen = 0;
    if (scr.initialized)
        scr.hud_scale = R_ClampScale(scr_scale);
}

static void scr_font_changed(cvar_t *self)
{
    scr.font_pic = R_RegisterFont(self->string);
    if (!scr.font_pic && strcmp(self->string, self->default_string)) {
        Cvar_Reset(self);
        scr.font_pic = R_RegisterFont(self->default_string);
    }
}

/*
==================
SCR_RegisterMedia
==================
*/
void SCR_RegisterMedia(void)
{
    int     i;

    for (i = 0; i < STAT_MINUS; i++)
        scr.sb_pics[0][i] = R_RegisterPic(va("num_%d", i));
    scr.sb_pics[0][i] = R_RegisterPic("num_minus");

    for (i = 0; i < STAT_MINUS; i++)
        scr.sb_pics[1][i] = R_RegisterPic(va("anum_%d", i));
    scr.sb_pics[1][i] = R_RegisterPic("anum_minus");

    AH_RegisterMedia();
    scr.inven_pic = R_RegisterPic("inventory");
    scr.field_pic = R_RegisterPic("field_3");
    scr.backtile_pic = R_RegisterImage("backtile", IT_PIC, IF_PERMANENT | IF_REPEAT);
    scr.pause_pic = R_RegisterPic("pause");
    scr.loading_pic = R_RegisterPic("loading");
    scr.q2prox_menu_logo_pic = R_RegisterPic("q2prox_menu_logo");
    /* Q2PRO-X 2026-07-21 (Codex M4): build the accepted persistent-logo compositor
     * program HERE (a deterministic media-registration point, before scene shader
     * prewarm) so the preparation window / main menu never lazy-compile it on
     * first draw — keeps lazy_after_prewarm_count=0. Only when the cold-start Intro
     * or a persistent master can actually need it. On failure the compositor latches
     * `failed` and the static logo stays; it never retries per frame. */
    if (Cvar_VariableInteger("cl_q2prox_startup_intro") ||
        Cvar_VariableInteger("cl_q2prox_menu_logo_light") ||
        Cvar_VariableInteger("cl_q2prox_menu_logo_lightning") ||
        MenuColors_Custom(MENU_COLOR_LOGO))
        R_PrewarmStartupIntroMenuEffect();
    scr.net_pic = R_RegisterPic("net");
    scr.hit_marker_pic = R_RegisterImage("marker", IT_PIC, IF_PERMANENT | IF_OPTIONAL);

    scr_crosshair_changed(scr_crosshair);
    cl_zoom_crosshair_changed(cl_zoom_crosshair);
    scr_font_changed(scr_font);
}

static void scr_scale_changed(cvar_t *self)
{
    scr.hud_scale = R_ClampScale(self);
}

/* Commands registered at full SCR_Init (renderer required) */
static const cmdreg_t scr_cmds[] = {
    { "timerefresh", SCR_TimeRefresh_f },
    { "sizeup", SCR_SizeUp_f },
    { "sizedown", SCR_SizeDown_f },
    { "sky", SCR_Sky_f },
    { "clearchathud", SCR_ClearChatHUD_f },
    { "vid_oled_info", SCR_OledInfo_f },
    { NULL }
};

/* draw/undraw registered early, before FS_AddConfigFiles, so that autoexec.cfg
 * can contain "draw cl_fps ..." without the commands being silently discarded. */
static const cmdreg_t scr_draw_cmds[] = {
    { "draw", SCR_Draw_f, SCR_Draw_c },
    { "undraw", SCR_UnDraw_f, SCR_UnDraw_c },
    { NULL }
};
static bool scr_draw_cmds_registered;

void SCR_RegisterDrawCmd(void)
{
    if (!scr_draw_cmds_registered) {
        Cmd_Register(scr_draw_cmds);
        scr_draw_cmds_registered = true;
    }
}

/*
==================
SCR_Init
==================
*/
void SCR_Init(void)
{
    scr_viewsize = Cvar_Get("viewsize", "100", CVAR_ARCHIVE);
    scr_showpause = Cvar_Get("scr_showpause", "1", 0);
    scr_centertime = Cvar_Get("scr_centertime", "2.5", 0);
    scr_centertime->changed = scr_centertime_changed;
    scr_centertime->changed(scr_centertime);
    scr_printspeed = Cvar_Get("scr_printspeed", "16", 0);
    scr_demobar = Cvar_Get("scr_demobar", "1", 0);
    scr_font = Cvar_Get("scr_font", "conchars", 0);
    scr_font->changed = scr_font_changed;
    scr_scale = Cvar_Get("scr_scale", "0", 0);
    scr_scale->changed = scr_scale_changed;
    scr_crosshair = Cvar_Get("crosshair", "0", CVAR_ARCHIVE);
    scr_crosshair->changed = scr_crosshair_changed;
    CH_InitDesigns();
    CH_InitTargets();

    scr_netgraph = Cvar_Get("netgraph", "0", 0);
    scr_timegraph = Cvar_Get("timegraph", "0", 0);
    scr_debuggraph = Cvar_Get("debuggraph", "0", 0);
    scr_graphheight = Cvar_Get("graphheight", "32", 0);
    scr_graphscale = Cvar_Get("graphscale", "1", 0);
    scr_graphshift = Cvar_Get("graphshift", "0", 0);

    scr_chathud = Cvar_Get("scr_chathud", "0", 0);
    scr_chathud_lines = Cvar_Get("scr_chathud_lines", "4", 0);
    scr_chathud_time = Cvar_Get("scr_chathud_time", "0", 0);
    scr_chathud_time->changed = cl_timeout_changed;
    scr_chathud_time->changed(scr_chathud_time);
    scr_chathud_x = Cvar_Get("scr_chathud_x", "8", 0);
    scr_chathud_y = Cvar_Get("scr_chathud_y", "-64", 0);

    ch_health = Cvar_Get("ch_health", "0", 0);
    ch_health->changed = ch_color_changed;
    ch_red = Cvar_Get("ch_red", "1", 0);
    ch_red->changed = ch_color_changed;
    ch_green = Cvar_Get("ch_green", "1", 0);
    ch_green->changed = ch_color_changed;
    ch_blue = Cvar_Get("ch_blue", "1", 0);
    ch_blue->changed = ch_color_changed;
    ch_alpha = Cvar_Get("ch_alpha", "1", 0);
    ch_alpha->changed = ch_color_changed;

    ch_distance = Cvar_Get("ch_distance", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    ch_distance_min = Cvar_Get("ch_distance_min", "60", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    ch_distance_near = Cvar_Get("ch_distance_near", "200", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    ch_distance_far = Cvar_Get("ch_distance_far", "2200", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    ch_distance_smooth = Cvar_Get("ch_distance_smooth", "100", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_distance = Cvar_Get("cl_zoom_ch_distance", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_distance_min = Cvar_Get("cl_zoom_ch_distance_min", "60", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_distance_near = Cvar_Get("cl_zoom_ch_distance_near", "200", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_distance_far = Cvar_Get("cl_zoom_ch_distance_far", "2200", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_distance_smooth = Cvar_Get("cl_zoom_ch_distance_smooth", "100", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    ch_scale = Cvar_Get("ch_scale", "1", 0);
    ch_scale->changed = ch_scale_changed;
    ch_x = Cvar_Get("ch_x", "0", 0);
    ch_y = Cvar_Get("ch_y", "0", 0);

    /* Q2PRO-X zoom crosshair override — all archived to
     * baseq2/q2pro-x/q2pro-x.cfg (global). Default-off master
     * toggle; the other seven mirror the base ch_* defaults so a
     * fresh user enables the master and gets a sensible look
     * without touching anything else. */
    cl_zoom_crosshair_enable = Cvar_Get("cl_zoom_crosshair_enable", "0",
                                        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_crosshair = Cvar_Get("cl_zoom_crosshair", "0",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_crosshair->changed = cl_zoom_crosshair_changed;
    cl_zoom_ch_scale = Cvar_Get("cl_zoom_ch_scale", "1",
                                CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_scale->changed = zoom_ch_scale_changed;
    cl_zoom_blur = Cvar_Get("cl_zoom_blur", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_blur_radius = Cvar_Get("cl_zoom_blur_radius", "30", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_blur_strength = Cvar_Get("cl_zoom_blur_strength", "65", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_health = Cvar_Get("cl_zoom_ch_health", "0",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_health->changed = zoom_ch_color_changed;
    cl_zoom_ch_red = Cvar_Get("cl_zoom_ch_red", "1",
                              CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_red->changed = zoom_ch_color_changed;
    cl_zoom_ch_green = Cvar_Get("cl_zoom_ch_green", "1",
                                CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_green->changed = zoom_ch_color_changed;
    cl_zoom_ch_blue = Cvar_Get("cl_zoom_ch_blue", "1",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_blue->changed = zoom_ch_color_changed;
    cl_zoom_ch_alpha = Cvar_Get("cl_zoom_ch_alpha", "1",
                                CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_zoom_ch_alpha->changed = zoom_ch_color_changed;
    /* Seed the cached color. Pic + size are primed from
     * SCR_RegisterMedia once the renderer is up. */
    zoom_ch_color_changed(cl_zoom_ch_alpha);

    scr_draw2d = Cvar_Get("scr_draw2d", "2", 0);
    const int net_hud_flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    scr_showturtle = Cvar_Get("scr_showturtle", "1", net_hud_flags);
    scr_lag_x = Cvar_Get("scr_lag_x", "-1", net_hud_flags);
    scr_lag_y = Cvar_Get("scr_lag_y", "-1", net_hud_flags);
    scr_lag_draw = Cvar_Get("scr_lag_draw", "0", net_hud_flags);
    scr_lag_min = Cvar_Get("scr_lag_min", "0", net_hud_flags);
    scr_lag_max = Cvar_Get("scr_lag_max", "200", net_hud_flags);
    scr_alpha = Cvar_Get("scr_alpha", "1", 0);
    draw_font = Cvar_Get("cl_draw_font_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    draw_font_size = Cvar_Get("cl_draw_font_size", "8", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    CustomFont_Bind(CUSTOM_FONT_DRAW, "cl_draw_font");
#if USE_DEBUG
    scr_showstats = Cvar_Get("scr_showstats", "0", 0);
    scr_showpmove = Cvar_Get("scr_showpmove", "0", 0);
#endif

    scr_hit_marker_time = Cvar_Get("scr_hit_marker_time", "500", 0);

    vid_force_foreground_on_start = Cvar_Get("vid_force_foreground_on_start", "0", 0);

    // Q2PRO-X OLED protection — all global, archived into baseq2/q2pro-x/q2pro-x.cfg.
    vid_oled_enable          = Cvar_Get("vid_oled_enable",          "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_protection  = Cvar_Get("vid_oled_bar_protection",  "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_preset      = Cvar_Get("vid_oled_bar_preset",      "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_color_a     = Cvar_Get("vid_oled_bar_color_a",     "#000000", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_color_b     = Cvar_Get("vid_oled_bar_color_b",     "#141414", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Round 3 follow-up: bar start delay is now seconds-granularity so the
    // user can test the protection quickly. Default kept at 10 minutes =
    // 600 seconds, range allows values as low as 10 seconds.
    vid_oled_bar_delay_sec   = Cvar_Get("vid_oled_bar_delay_sec",   "600",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_active_min  = Cvar_Get("vid_oled_bar_active_min",  "2",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_bar_interval_min = Cvar_Get("vid_oled_bar_interval_min","20",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_idle_protection = Cvar_Get("vid_oled_idle_protection", "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Round 3 follow-up: idle delay is now seconds-granularity. Default
    // kept at 10 minutes = 600 seconds, range allows values as low as 20
    // seconds for quick testing.
    vid_oled_idle_delay_sec  = Cvar_Get("vid_oled_idle_delay_sec",  "600",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_idle_fade_sec   = Cvar_Get("vid_oled_idle_fade_sec",   "30",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Round 4b: explicit dwell at full dim so the screen stays pure black
    // long enough for the viewer to actually see it. Previously the peak of
    // the triangular waveform lasted one frame, which was imperceptible
    // against permanently-black driver pillarbox bars in exclusive fullscreen.
    vid_oled_idle_hold_sec   = Cvar_Get("vid_oled_idle_hold_sec",   "3.0",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Round 4d: DPMS the monitor during the HOLD_DARK phase. On OLED
    // displays, even a literal hardware-zero framebuffer still shows
    // as grey against zero-emission pillarbox pixels-off because the
    // monitor's image-processing pipeline (black stabilizer / game
    // mode / SDR gamma LUT) lifts zero signal above actual panel-off
    // level. The only way to fully match off-pixels is to physically
    // stop the panel from emitting light — DPMS standby does that.
    //
    // Default OFF (opt-in) per ChatGPT Round 4 review: this option is
    // a display-wide OS-level power-state action, not a normal in-game
    // visual tweak. Enabling it causes Windows to put the whole
    // monitor into standby during HOLD_DARK, which may surprise users
    // who simply enabled OLED idle protection and did not expect
    // monitor power-state changes. Users who want the most aggressive
    // protection for OLED burn-in can enable it explicitly via the
    // menu or by setting this cvar; the software-only Round 4c path
    // (hardware clear + post-process suppression) is the default.
    vid_oled_idle_monitor_off = Cvar_Get("vid_oled_idle_monitor_off", "0",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_idle_restore_sec = Cvar_Get("vid_oled_idle_restore_sec","1.0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Follow-up 1: UI alpha-protection subfeature (draw HUD items + laghax HUD).
    vid_oled_ui_protection    = Cvar_Get("vid_oled_ui_protection",  "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_ui_min_alpha     = Cvar_Get("vid_oled_ui_min_alpha",   "0.35",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_ui_max_alpha     = Cvar_Get("vid_oled_ui_max_alpha",   "1.0",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_ui_cycle_sec     = Cvar_Get("vid_oled_ui_cycle_sec",   "60",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Audio mute on inactivity / OLED idle. Both default OFF. */
    s_mute_when_inactive      = Cvar_Get("s_mute_when_inactive",       "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    vid_oled_idle_mute_audio  = Cvar_Get("vid_oled_idle_mute_audio",   "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // NOTE: `oled.ui_alpha = 1.0f` would be the ideal init value (passthrough),
    // but the `oled` struct is defined further down in this file after SCR_Init,
    // so the zero-initialization already satisfies us here — when the subfeature
    // is off, SCR_OledGetUiAlpha() returns 1.0 directly, and when it first
    // turns on, the very first SCR_OledUpdateUiState() tick computes the real
    // alpha before any draw path reads it.

    // Zero-init of the `oled` struct sets last_user_activity = 0; the idle
    // state machine uses (cls.realtime - last_user_activity) so the first
    // minutes of gameplay naturally count as idle. Default master is off,
    // so this matters only when the user has the master enabled in their
    // saved q2pro-x.cfg — in which case any input during startup will
    // update the timestamp via SCR_NotifyUserActivity() long before the
    // default 10-minute delay can elapse.

    SCR_RegisterDrawCmd();  // no-op if already registered early
    Cmd_Register(scr_cmds);

    scr_scale_changed(scr_scale);
    ch_color_changed(NULL);

    scr.initialized = true;
}

/* Called only after R_EndFrame has presented a complete frame. This prevents
 * startup focus stealing during window creation, loading plaques, and shader
 * compilation. A bounded retry handles the Windows foreground lock without
 * turning the option into a permanent focus-stealing mode. */
static void SCR_StartupForegroundAfterPresent(void)
{
    unsigned now;
    bool ready;
    bool keep_active;

    if (!vid_force_foreground_on_start || !vid_force_foreground_on_start->integer)
        return;

    /* Runtime value 2 is reserved for unattended performance harnesses: keep
     * reclaiming foreground after map/demo transitions for the whole process.
     * Value 1 preserves the user-facing one-shot startup behaviour. */
    keep_active = vid_force_foreground_on_start->integer >= 2;
    if (startup_foreground_done && !keep_active)
        return;

    if (!vid || !vid->force_foreground)
        return;

    ready = (cls.key_dest & KEY_MENU) || cls.state == ca_active;
    if (!ready || cls.disable_screen || SCR_ShaderPrewarmRepaintActive()) {
        startup_foreground_ready_frames = 0;
        return;
    }

    if (++startup_foreground_ready_frames < 2)
        return;

    now = Sys_Milliseconds();
    if (!startup_foreground_first_attempt_ms)
        startup_foreground_first_attempt_ms = now ? now : 1;
    if (startup_foreground_last_attempt_ms && now - startup_foreground_last_attempt_ms < 100)
        return;

    startup_foreground_last_attempt_ms = now;
    if (vid->force_foreground()) {
        if (!startup_foreground_done)
            Com_DPrintf("Startup foreground: game window activated after presented %s frame%s.\n",
                        cls.state == ca_active ? "map/demo" : "menu",
                        keep_active ? " (test keepalive)" : "");
        startup_foreground_done = true;
        return;
    }

    if (!keep_active && now - startup_foreground_first_attempt_ms >= 3000) {
        startup_foreground_done = true;
        Com_Printf("Startup foreground: Windows rejected activation for 3 seconds; giving up.\n");
    }
}

void SCR_Shutdown(void)
{
    CH_ShutdownTargets();
    Cmd_Deregister(scr_cmds);
    Cmd_Deregister(scr_draw_cmds);
    scr_draw_cmds_registered = false;
    scr.initialized = false;
}

//=============================================================================

/*
================
SCR_BeginLoadingPlaque
================
*/
void SCR_BeginLoadingPlaque(void)
{
    if (!cls.state) {
        return;
    }

    S_StopAllSounds();
    OGG_Update();

    if (cls.disable_screen) {
        return;
    }

#if USE_DEBUG
    if (developer->integer) {
        return;
    }
#endif

    // if at console or menu, don't bring up the plaque
    if (cls.key_dest & (KEY_CONSOLE | KEY_MENU)) {
        return;
    }

    scr.draw_loading = true;
    SCR_UpdateScreen();

    cls.disable_screen = Sys_Milliseconds();
}

/*
================
SCR_EndLoadingPlaque
================
*/
void SCR_EndLoadingPlaque(void)
{
    if (!cls.state) {
        return;
    }
    cls.disable_screen = 0;
    Con_ClearNotify_f();
}

// Clear any parts of the tiled background that were drawn on last frame
static void SCR_TileClear(void)
{
    int top, bottom, left, right;

    //if (con.currentHeight == 1)
    //  return;     // full screen console

    if (scr_viewsize->integer == 100)
        return;     // full screen rendering

    top = scr_vrect.y;
    bottom = top + scr_vrect.height;
    left = scr_vrect.x;
    right = left + scr_vrect.width;

    // clear above view screen
    R_TileClear(0, 0, scr.hud_width, top, scr.backtile_pic);

    // clear below view screen
    R_TileClear(0, bottom, scr.hud_width,
                scr.hud_height - bottom, scr.backtile_pic);

    // clear left of view screen
    R_TileClear(0, top, left, scr_vrect.height, scr.backtile_pic);

    // clear right of view screen
    R_TileClear(right, top, scr.hud_width - right,
                scr_vrect.height, scr.backtile_pic);
}

/*
===============================================================================

STAT PROGRAMS

===============================================================================
*/

#define ICON_WIDTH  24
#define ICON_HEIGHT 24
#define DIGIT_WIDTH 16
#define ICON_SPACE  8

/* HUD draw helpers. In live / `.dm2` playback the modern
 * dual-font UTF-8 path runs, same as the rest of the modern
 * overlay text. In `.mvd2` playback the layout bytes are legacy
 * 8-bit (often CP1251-ish) and the UTF-8 decoder misinterprets
 * them — route those through the raw-byte legacy helper. The
 * decision is per-call because the mode can change mid-session
 * (`mvdplay` ends → goes back to non-MVD). */
static bool picking_scores, picking_pickup;

static arena_widget_t SCR_LayoutTarget(bool score)
{
    return score ? AH_MOD_SCORE : picking_pickup ? AH_PICKUP : AH_MOD_HUD;
}

void SCR_PickModHud(bool score,vrect_t r)
{
    AH_PickBox(SCR_LayoutTarget(score),r,scr.hud_width,scr.hud_height);
}

static void SCR_PickTextLine(arena_widget_t kind,int x,int y,int flags,const char *s,size_t limit)
{
    if (!AH_Picking() || !(R_GetColor()>>24)) return;
    size_t left=strnlen(s,limit);
    while (left) {
        const char *next=memchr(s,'\n',left);
        size_t n=next ? (size_t)(next-s) : left;
        int w=SCR_Utf8CellsLimited(s,n)*CONCHAR_WIDTH, start=x;
        if ((flags&UI_CENTER)==UI_CENTER) start-=w/2;
        else if (flags&UI_RIGHT) start-=w;
        size_t first=0,last=n;
        while (first<last && s[first]==' ') first++;
        while (last>first && s[last-1]==' ') last--;
        if (last>first) {
            if (n>5) {
                start+=first*CONCHAR_WIDTH;
                w-=(first+n-last)*CONCHAR_WIDTH;
            }
            AH_PickBox(kind,(vrect_t){start,y,w,CONCHAR_HEIGHT},scr.hud_width,scr.hud_height);
        }
        if (!next) break;
        s=next+1;
        left-=n+1;
        y+=CONCHAR_HEIGHT;
    }
}

static int HUD_DrawStringFn(int x, int y, int flags, const char *s)
{
    if (ModUI_Styled()) return ModUI_DrawText(x,y,flags,s,CONCHAR_WIDTH,CONCHAR_HEIGHT,scr.font_pic);
    SCR_PickTextLine(SCR_LayoutTarget(picking_scores),x,y,flags,s,MAX_STRING_CHARS);
    if (scr_layout_use_legacy())
        return SCR_DrawLegacyStringEx(x, y, flags, MAX_STRING_CHARS,
                                      s, scr.font_pic);
    return SCR_DrawStringEx(x, y, flags, MAX_STRING_CHARS,
                            s, scr.font_pic);
}

static void HUD_DrawStringMultiFn(int x, int y, int flags, const char *s)
{
    if (ModUI_Styled()) {
        char line[MAX_STRING_CHARS];
        while (*s) {
            size_t n=strcspn(s,"\n"); size_t copy=min(n,sizeof(line)-1);
            memcpy(line,s,copy); line[copy]=0;
            ModUI_DrawText(x,y,flags,line,CONCHAR_WIDTH,CONCHAR_HEIGHT,scr.font_pic);
            s+=n; if(*s) s++; y+=CONCHAR_HEIGHT;
        }
        return;
    }
    SCR_PickTextLine(SCR_LayoutTarget(picking_scores),x,y,flags,s,MAX_STRING_CHARS);
    if (scr_layout_use_legacy())
        SCR_DrawLegacyStringMulti(x, y, flags, MAX_STRING_CHARS,
                                  s, scr.font_pic);
    else
        SCR_DrawStringMulti(x, y, flags, MAX_STRING_CHARS,
                            s, scr.font_pic);
}

#define HUD_DrawString(x, y, string)         HUD_DrawStringFn((x), (y), 0, (string))
#define HUD_DrawAltString(x, y, string)      HUD_DrawStringFn((x), (y), UI_XORCOLOR, (string))
#define HUD_DrawRightString(x, y, string)    HUD_DrawStringFn((x), (y), UI_RIGHT, (string))
#define HUD_DrawAltRightString(x, y, string) HUD_DrawStringFn((x), (y), UI_RIGHT | UI_XORCOLOR, (string))
#define HUD_DrawCenterString(x, y, string)   HUD_DrawStringMultiFn((x), (y), UI_CENTER, (string))
#define HUD_DrawAltCenterString(x, y, string) HUD_DrawStringMultiFn((x), (y), UI_CENTER | UI_XORCOLOR, (string))

static void HUD_DrawNumber(int x, int y, int color, int width, int value)
{
    char    num[16], *ptr;
    int     l;
    int     frame;

    if (width < 1)
        return;

    // draw number string
    if (width > 5)
        width = 5;

    color &= 1;

    l = Q_scnprintf(num, sizeof(num), "%i", value);
    if (l > width)
        l = width;
    x += 2 + DIGIT_WIDTH * (width - l);

    if (ModUI_Styled()) {
        num[l]=0;
        ModUI_DrawText(x+l*DIGIT_WIDTH,y,UI_RIGHT|(color?UI_DROPSHADOW:0),num,DIGIT_WIDTH,ICON_HEIGHT,scr.font_pic);
        return;
    }

    if (AH_Picking() && R_GetColor()>>24)
        SCR_PickModHud(picking_scores,(vrect_t){x,y,l*DIGIT_WIDTH,ICON_HEIGHT});
    ptr = num;
    while (*ptr && l) {
        if (*ptr == '-')
            frame = STAT_MINUS;
        else
            frame = *ptr - '0';

        R_DrawPic(x, y, scr.sb_pics[color][frame]);
        x += DIGIT_WIDTH;
        ptr++;
        l--;
    }
}

#define DISPLAY_ITEMS   17

static void SCR_DrawInventory(void)
{
    int     i;
    int     num, selected_num, item;
    int     index[MAX_ITEMS];
    char    string[MAX_STRING_CHARS];
    int     x, y;
    const char  *bind;
    int     selected;
    int     top;

    if (!(cl.frame.ps.stats[STAT_LAYOUTS] & LAYOUTS_INVENTORY))
        return;

    selected = cl.frame.ps.stats[STAT_SELECTED_ITEM];

    num = 0;
    selected_num = 0;
    for (i = 0; i < MAX_ITEMS; i++) {
        if (i == selected) {
            selected_num = num;
        }
        if (cl.inventory[i]) {
            index[num++] = i;
        }
    }

    // determine scroll point
    top = selected_num - DISPLAY_ITEMS / 2;
    if (top > num - DISPLAY_ITEMS) {
        top = num - DISPLAY_ITEMS;
    }
    if (top < 0) {
        top = 0;
    }

    x = (scr.hud_width - 256) / 2;
    y = (scr.hud_height - 240) / 2;

    R_DrawPic(x, y + 8, scr.inven_pic);
    y += 24;
    x += 24;

    HUD_DrawString(x, y, "hotkey ### item");
    y += CONCHAR_HEIGHT;

    HUD_DrawString(x, y, "------ --- ----");
    y += CONCHAR_HEIGHT;

    for (i = top; i < num && i < top + DISPLAY_ITEMS; i++) {
        item = index[i];
        // search for a binding
        Q_concat(string, sizeof(string), "use ", cl.configstrings[cl.csr.items + item]);
        bind = Key_GetBinding(string);

        Q_snprintf(string, sizeof(string), "%6s %3i %s",
                   bind, cl.inventory[item], cl.configstrings[cl.csr.items + item]);

        if (item != selected) {
            HUD_DrawAltString(x, y, string);
        } else {    // draw a blinky cursor by the selected item
            HUD_DrawString(x, y, string);
            if ((cls.realtime >> 8) & 1) {
                R_DrawChar(x - CONCHAR_WIDTH, y, 0, 15, scr.font_pic);
            }
        }

        y += CONCHAR_HEIGHT;
    }
}

static void SCR_SkipToEndif(const char **s)
{
    int i, skip = 1;
    char *token;

    while (*s) {
        token = COM_Parse(s);
        if (!strcmp(token, "xl") || !strcmp(token, "xr") || !strcmp(token, "xv") ||
            !strcmp(token, "yt") || !strcmp(token, "yb") || !strcmp(token, "yv") ||
            !strcmp(token, "pic") || !strcmp(token, "picn") || !strcmp(token, "color") ||
            strstr(token, "string")) {
            COM_SkipToken(s);
            continue;
        }

        if (!strcmp(token, "client")) {
            for (i = 0; i < 6; i++)
                COM_SkipToken(s);
            continue;
        }

        if (!strcmp(token, "ctf")) {
            for (i = 0; i < 5; i++)
                COM_SkipToken(s);
            continue;
        }

        if (!strcmp(token, "num") || !strcmp(token, "health_bars")) {
            COM_SkipToken(s);
            COM_SkipToken(s);
            continue;
        }

        if (!strcmp(token, "hnum")) continue;
        if (!strcmp(token, "anum")) continue;
        if (!strcmp(token, "rnum")) continue;

        if (!strcmp(token, "if")) {
            COM_SkipToken(s);
            skip++;
            continue;
        }

        if (!strcmp(token, "endif")) {
            if (--skip > 0)
                continue;
            return;
        }
    }
}

static void SCR_DrawHealthBar(int x, int y, int value)
{
    if (!value)
        return;

    int bar_width = scr.hud_width / 3;
    float percent = (value - 1) / 254.0f;
    int w = bar_width * percent + 0.5f;
    int h = CONCHAR_HEIGHT / 2;

    x -= bar_width / 2;
    if (AH_Picking() && (R_GetColor()>>24))
        SCR_PickModHud(picking_scores,(vrect_t){x,y,bar_width,h});
    R_DrawFill8(x, y, w, h, 240);
    R_DrawFill8(x + w, y, bar_width - w, h, 4);
}

static void SCR_LayoutPic(int x,int y,qhandle_t pic,bool measure)
{
    ModUI_TextBreak();
    if(measure) {
        int w,h;R_GetPicSize(&w,&h,pic);ModUI_PanelRect(x,y,w,h);
    } else {
        if (AH_Picking() && R_GetColor()>>24) {
            int w,h;
            R_GetPicSize(&w,&h,pic);
            SCR_PickModHud(picking_scores,(vrect_t){x,y,w,h});
        }
        R_DrawPic(x,y,pic);
    }
}
// The server supplies the icon and the name as two independent layout
// commands. Retain the resolved assets and their relative placement until
// this frame's loadout bounds are known, including custom HUD positions.
static struct {
    int ix,iy,tx,ty,flags;
    uint32_t icon_color,text_color;
    qhandle_t icon;
    char text[MAX_STRING_CHARS];
} arena_pickup;

static bool SCR_PickupOverlaps(vrect_t a,vrect_t b,int gap)
{
    return a.x<b.x+b.width+gap && b.x<a.x+a.width+gap &&
           a.y<b.y+b.height+gap && b.y<a.y+a.height+gap;
}

static void SCR_FitPickup(vrect_t *p)
{
    int w=scr.hud_width,h=scr.hud_height;
    vrect_t slots[2];
    int count=0;
    for (int id=AH_STATUS;id<=AH_LOADOUT;id++)
        if (AH_PanelRect(id,w,h,&slots[count])) count++;
    int gap=max(4,h/100);
    for (int i=0;i<count;i++) {
        vrect_t r=slots[i];
        if (!SCR_PickupOverlaps(*p,r,gap)) continue;
        // Prefer a centered notice above the touched row, then try the
        // other row and the sides when the player has moved either widget.
        for (int direction=0;direction<4;direction++) for (int j=0;j<count;j++) {
            vrect_t b=slots[(i+j)%count], q=*p;
            q.x=Q_clip(b.x+(b.width-q.width)/2,0,max(0,w-q.width));
            q.y=Q_clip(b.y+(b.height-q.height)/2,0,max(0,h-q.height));
            switch (direction) {
            case 0: q.y=b.y-q.height-gap; break;
            case 1: q.y=b.y+b.height+gap; break;
            case 2: q.x=b.x-q.width-gap; break;
            case 3: q.x=b.x+b.width+gap; break;
            }
            if (q.x<0 || q.x+q.width>w || q.y<0 || q.y+q.height>h) continue;
            bool clear=true;
            for (int k=0;k<count;k++)
                if (SCR_PickupOverlaps(q,slots[k],gap)) clear=false;
            if (clear) { *p=q; return; }
        }
        break;
    }
}

static void SCR_DrawArenaPickup(void)
{
    if (!arena_pickup.icon && !arena_pickup.text[0]) return;
    if (AH_DrawPickup(scr.hud_width,scr.hud_height,arena_pickup.icon,arena_pickup.text)) return;
    modhud_scope_t saved=SCR_BeginModHud();
    ModUI_Surface(2);
    uint32_t rgba=R_GetColor();
    int iw=0,ih=0;
    if (arena_pickup.icon) R_GetPicSize(&iw,&ih,arena_pickup.icon);
    int left=arena_pickup.icon ? arena_pickup.ix : arena_pickup.tx;
    int top=arena_pickup.icon ? arena_pickup.iy : arena_pickup.ty;
    int right=left+iw,bottom=top+ih;
    if (arena_pickup.text[0]) {
        left=min(left,arena_pickup.tx);
        top=min(top,arena_pickup.ty);
        int n=(int)strlen(arena_pickup.text);
        right=max(right,arena_pickup.tx+n*CONCHAR_WIDTH);
        bottom=max(bottom,arena_pickup.ty+CONCHAR_HEIGHT);
    }
    vrect_t p={left,top,right-left,bottom-top};
    SCR_FitPickup(&p);
    int dx=p.x-left,dy=p.y-top;
    picking_pickup=true;
    if (arena_pickup.icon) {
        R_SetColor(arena_pickup.icon_color);
        SCR_LayoutPic(arena_pickup.ix+dx,arena_pickup.iy+dy,arena_pickup.icon,false);
    }
    if (arena_pickup.text[0]) {
        ModUI_TextAnchor(false);
        R_SetColor(arena_pickup.text_color);
        HUD_DrawStringFn(arena_pickup.tx+dx,arena_pickup.ty+dy,arena_pickup.flags,arena_pickup.text);
    }
    picking_pickup=false;
    R_SetColor(rgba);
    ModUI_Surface(0);
    SCR_EndModHud(saved);
}

static void SCR_ExecuteLayoutString(const char *s,bool measure,bool statusbar)
{
    char    buffer[MAX_QPATH];
    int     x, y;
    int     value;
    char    *token;
    int     width;
    int     index;
    clientinfo_t    *ci;

    if (!s[0])
        return;

    x = 0;
    y = 0;
    ModUI_TextAnchor(false);

    while (s) {
        token = COM_Parse(&s);
        if (token[2] == 0) {
            if (token[0] == 'x') {
                if (token[1] == 'l') {
                    ModUI_TextAnchor(false);
                    token = COM_Parse(&s);
                    x = Q_atoi(token);
                    continue;
                }

                if (token[1] == 'r') {
                    ModUI_TextAnchor(true);
                    token = COM_Parse(&s);
                    x = scr.hud_width + Q_atoi(token);
                    continue;
                }

                if (token[1] == 'v') {
                    ModUI_TextAnchor(false);
                    token = COM_Parse(&s);
                    x = scr.hud_width / 2 - 160 + Q_atoi(token);
                    continue;
                }
            }

            if (token[0] == 'y') {
                if (token[1] == 't') {
                    token = COM_Parse(&s);
                    y = Q_atoi(token);
                    continue;
                }

                if (token[1] == 'b') {
                    token = COM_Parse(&s);
                    y = scr.hud_height + Q_atoi(token);
                    continue;
                }

                if (token[1] == 'v') {
                    token = COM_Parse(&s);
                    y = scr.hud_height / 2 - 120 + Q_atoi(token);
                    continue;
                }
            }
        }

        if (!strcmp(token, "pic")) {
            // draw a pic from a stat number
            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= cl.max_stats) {
                Com_Error(ERR_DROP, "%s: invalid stat index", __func__);
            }
            /* Q2PRO-X 2026-05-02 — keep stat_id around for pickup
             * icon override (STAT_PICKUP_ICON / STAT_SELECTED_ICON).
             * `value` gets reused below as image_index. */
            if (statusbar && AH_ReplacesStat(value)) continue;
            int q2prox_stat_id = value;
            value = cl.frame.ps.stats[value];
            if (value < 0 || value >= cl.csr.max_images) {
                Com_Error(ERR_DROP, "%s: invalid pic index", __func__);
            }
            token = cl.configstrings[cl.csr.images + value];
            if (token[0]) {
                qhandle_t pic = cl.image_precache[value];
                /* Q2PRO-X: client-side @Bi_oKey override hook —
                 * decorates pickup / selected icon at render time
                 * without touching cl.frame.ps.stats[] or
                 * cl.configstrings[].  Returns pic unchanged for
                 * stats it doesn't override. */
                pic = Q2PROX_PickupIcons_OverrideStatPic(
                    q2prox_stat_id, value, token, pic);
                if (statusbar && q2prox_stat_id==STAT_PICKUP_ICON && AH_LoadoutActive()) {
                    arena_pickup.ix=x; arena_pickup.iy=y;
                    arena_pickup.icon=pic;
                    arena_pickup.icon_color=R_GetColor();
                    continue;
                }
                // hack for action mod scope scaling
                if (x == scr.hud_width  / 2 - 160 &&
                    y == scr.hud_height / 2 - 120 &&
                    Com_WildCmp("scope?x", token))
                {
                    int w = 320 * ch_scale->value;
                    int h = 240 * ch_scale->value;
                    if(measure) ModUI_PanelRect((scr.hud_width-w)/2+ch_x->integer,(scr.hud_height-h)/2+ch_y->integer,w,h);
                    else R_DrawStretchPic((scr.hud_width  - w) / 2 + ch_x->integer,
                                     (scr.hud_height - h) / 2 + ch_y->integer,
                                     w, h, pic);
                } else {
                    picking_pickup=statusbar && q2prox_stat_id==STAT_PICKUP_ICON;
                    SCR_LayoutPic(x, y, pic, measure);
                    picking_pickup=false;
                }
            }
            continue;
        }

        if (!strcmp(token, "client")) {
            // draw a deathmatch client block
            ModUI_TextAnchor(false);
            int     score, ping, time;

            token = COM_Parse(&s);
            x = scr.hud_width / 2 - 160 + Q_atoi(token);
            token = COM_Parse(&s);
            y = scr.hud_height / 2 - 120 + Q_atoi(token);

            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= MAX_CLIENTS) {
                Com_Error(ERR_DROP, "%s: invalid client index", __func__);
            }
            ModUI_PlayerRow(value);
            ci = &cl.clientinfo[value];

            token = COM_Parse(&s);
            score = Q_atoi(token);

            token = COM_Parse(&s);
            ping = Q_atoi(token);

            token = COM_Parse(&s);
            time = Q_atoi(token);

            HUD_DrawAltString(x + 32, y, ci->name);
            HUD_DrawString(x + 32, y + CONCHAR_HEIGHT, "Score: ");
            Q_snprintf(buffer, sizeof(buffer), "%i", score);
            HUD_DrawAltString(x + 32 + 7 * CONCHAR_WIDTH, y + CONCHAR_HEIGHT, buffer);
            Q_snprintf(buffer, sizeof(buffer), "Ping:  %i", ping);
            HUD_DrawString(x + 32, y + 2 * CONCHAR_HEIGHT, buffer);
            Q_snprintf(buffer, sizeof(buffer), "Time:  %i", time);
            HUD_DrawString(x + 32, y + 3 * CONCHAR_HEIGHT, buffer);

            if (!ci->icon) {
                ci = &cl.baseclientinfo;
            }
            SCR_LayoutPic(x, y, ci->icon, measure);
            ModUI_PlayerRow(-1);
            continue;
        }

        if (!strcmp(token, "ctf")) {
            // draw a ctf client block
            ModUI_TextAnchor(false);
            int     score, ping;

            token = COM_Parse(&s);
            x = scr.hud_width / 2 - 160 + Q_atoi(token);
            token = COM_Parse(&s);
            y = scr.hud_height / 2 - 120 + Q_atoi(token);

            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= MAX_CLIENTS) {
                Com_Error(ERR_DROP, "%s: invalid client index", __func__);
            }
            ModUI_PlayerRow(value);
            ci = &cl.clientinfo[value];

            token = COM_Parse(&s);
            score = Q_atoi(token);

            token = COM_Parse(&s);
            ping = Q_atoi(token);
            if (ping > 999)
                ping = 999;

            Q_snprintf(buffer, sizeof(buffer), "%3d %3d %-12.12s",
                       score, ping, ci->name);
            if (value == cl.frame.clientNum) {
                HUD_DrawAltString(x, y, buffer);
            } else {
                HUD_DrawString(x, y, buffer);
            }
            ModUI_PlayerRow(-1);
            continue;
        }

        if (!strcmp(token, "picn")) {
            // draw a pic from a name
            token = COM_Parse(&s);
            SCR_LayoutPic(x, y, R_RegisterTempPic(token), measure);
            continue;
        }

        if (!strcmp(token, "num")) {
            // draw a number
            token = COM_Parse(&s);
            width = Q_atoi(token);
            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= cl.max_stats) {
                Com_Error(ERR_DROP, "%s: invalid stat index", __func__);
            }
            if (statusbar && (value==23 || value==24 || value==31) && AH_OwnsMatchStat(value))
                continue;
            // The stock DM status bar ends in "xr -50 yt 2 num 3 14".
            // Keep actual scores, mod-specific counters and scoreboard layouts.
            if (statusbar && value==STAT_FRAGS && !cl.frame.ps.stats[STAT_FRAGS] &&
                width==3 && x==scr.hud_width-50 && y==2 && AH_ReplacesStatus()) continue;
            if (statusbar && (value==STAT_AMMO || value==STAT_HEALTH || value==STAT_ARMOR) &&
                AH_ReplacesStat(value)) continue;
            value = cl.frame.ps.stats[value];
            HUD_DrawNumber(x, y, 0, width, value);
            continue;
        }

        if (!strcmp(token, "hnum")) {
            if (statusbar && AH_ReplacesStat(STAT_HEALTH)) continue;
            // health number
            int     color;

            width = 3;
            value = cl.frame.ps.stats[STAT_HEALTH];
            if (value > 25)
                color = 0;  // green
            else if (value > 0)
                color = ((cl.frame.number / CL_FRAMEDIV) >> 2) & 1;     // flash
            else
                color = 1;

            if (cl.frame.ps.stats[STAT_FLASHES] & 1)
                SCR_LayoutPic(x, y, scr.field_pic, measure);

            HUD_DrawNumber(x, y, color, width, value);
            continue;
        }

        if (!strcmp(token, "anum")) {
            if (statusbar && AH_ReplacesStat(STAT_AMMO)) continue;
            // ammo number
            int     color;

            width = 3;
            // Beta 0.96 alexj/proto follow-up part 2: displayed ammo is
            // the server value minus any ghost-predicted pending usage,
            // so the HUD number drops immediately when local fire predict
            // fires, not after the next server playerstate arrives. The
            // helper is a pure UI-layer scaler and never touches
            // cl.frame.ps.stats[STAT_AMMO].
            value = CL_GetDisplayedAmmo();
            if (value > 5)
                color = 0;  // green
            else if (value >= 0)
                color = ((cl.frame.number / CL_FRAMEDIV) >> 2) & 1;     // flash
            else
                continue;   // negative number = don't show

            if (cl.frame.ps.stats[STAT_FLASHES] & 4)
                SCR_LayoutPic(x, y, scr.field_pic, measure);

            HUD_DrawNumber(x, y, color, width, value);
            continue;
        }

        if (!strcmp(token, "rnum")) {
            if (statusbar && AH_ReplacesStat(STAT_ARMOR)) continue;
            // armor number
            int     color;

            width = 3;
            value = cl.frame.ps.stats[STAT_ARMOR];
            if (value < 1)
                continue;

            color = 0;  // green

            if (cl.frame.ps.stats[STAT_FLASHES] & 2)
                SCR_LayoutPic(x, y, scr.field_pic, measure);

            HUD_DrawNumber(x, y, color, width, value);
            continue;
        }

        if (!strncmp(token, "stat_", 5)) {
            char *cmd = token + 5;
            token = COM_Parse(&s);
            index = Q_atoi(token);
            if (index < 0 || index >= cl.max_stats) {
                Com_Error(ERR_DROP, "%s: invalid stat index", __func__);
            }
            /* Q2PRO-X 2026-05-02 — keep stat_id around for pickup
             * string override (STAT_PICKUP_STRING).  `index` gets
             * reused below as the configstring slot. */
            int q2prox_stat_id = index;
            index = cl.frame.ps.stats[index];
            if (index < 0 || index >= cl.csr.end) {
                Com_Error(ERR_DROP, "%s: invalid string index", __func__);
            }
            if (statusbar && !strcmp(cmd,"string") && AH_OwnsMatchStat(q2prox_stat_id))
                continue;
            token = cl.configstrings[index];
            /* Q2PRO-X: client-side override — replaces "Health" with
             * "Stimpack" / "Health +10/+25" / "Mega Health" when the
             * subtype was identified from the recent pickup sound or
             * STAT_HEALTH delta.  Returns token unchanged for stats
             * we don't override. */
            token = (char *)Q2PROX_PickupIcons_OverrideStatString(
                q2prox_stat_id, index, token);
            if (statusbar && q2prox_stat_id==STAT_PICKUP_STRING && AH_LoadoutActive() &&
                (!strcmp(cmd,"string") || !strcmp(cmd,"string2"))) {
                arena_pickup.tx=x; arena_pickup.ty=y;
                arena_pickup.text_color=R_GetColor();
                arena_pickup.flags=!strcmp(cmd,"string2") ? UI_XORCOLOR : 0;
                Q_strlcpy(arena_pickup.text,token,sizeof(arena_pickup.text));
                continue;
            }
            picking_pickup=statusbar && q2prox_stat_id==STAT_PICKUP_STRING;
            if (!strcmp(cmd, "string"))
                HUD_DrawString(x, y, token);
            else if (!strcmp(cmd, "string2"))
                HUD_DrawAltString(x, y, token);
            else if (!strcmp(cmd, "cstring"))
                HUD_DrawCenterString(x + 320 / 2, y, token);
            else if (!strcmp(cmd, "cstring2"))
                HUD_DrawAltCenterString(x + 320 / 2, y, token);
            else if (!strcmp(cmd, "rstring"))
                HUD_DrawRightString(x, y, token);
            else if (!strcmp(cmd, "rstring2"))
                HUD_DrawAltRightString(x, y, token);
            picking_pickup=false;
            continue;
        }

        if (!strcmp(token, "cstring")) {
            token = COM_Parse(&s);
            HUD_DrawCenterString(x + 320 / 2, y, token);
            continue;
        }

        if (!strcmp(token, "cstring2")) {
            token = COM_Parse(&s);
            HUD_DrawAltCenterString(x + 320 / 2, y, token);
            continue;
        }

        if (!strcmp(token, "string")) {
            token = COM_Parse(&s);
            if (statusbar && AH_OwnsMatchStat(STAT_CHASE) && !strcmp(token,"Chasing")) continue;
            HUD_DrawString(x, y, token);
            continue;
        }

        if (!strcmp(token, "string2")) {
            token = COM_Parse(&s);
            if (statusbar && AH_OwnsMatchStat(STAT_SPECTATOR) && !strcmp(token,"SPECTATOR MODE")) continue;
            HUD_DrawAltString(x, y, token);
            continue;
        }

        if (!strcmp(token, "rstring")) {
            token = COM_Parse(&s);
            HUD_DrawRightString(x, y, token);
            continue;
        }

        if (!strcmp(token, "rstring2")) {
            token = COM_Parse(&s);
            HUD_DrawAltRightString(x, y, token);
            continue;
        }

        if (!strcmp(token, "if")) {
            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= cl.max_stats) {
                Com_Error(ERR_DROP, "%s: invalid stat index", __func__);
            }
            value = cl.frame.ps.stats[value];
            if (!value) {   // skip to endif
                if (cl.csr.extended) {
                    SCR_SkipToEndif(&s);
                } else while (strcmp(token, "endif")) {
                    token = COM_Parse(&s);
                    if (!s) {
                        break;
                    }
                }
            }
            continue;
        }

        // Q2PRO extension
        if (!strcmp(token, "color")) {
            color_t     color;

            token = COM_Parse(&s);
            if (SCR_ParseColor(token, &color)) {
                color.u8[3] *= scr_alpha->value;
                R_SetColor(color.u32);
                ModUI_ExplicitColor(color.u8[0]!=255 || color.u8[1]!=255 || color.u8[2]!=255);
            }
            continue;
        }

        if (!strcmp(token, "health_bars")) {
            token = COM_Parse(&s);
            value = Q_atoi(token);
            if (value < 0 || value >= cl.max_stats) {
                Com_Error(ERR_DROP, "%s: invalid stat index", __func__);
            }
            value = cl.frame.ps.stats[value];

            token = COM_Parse(&s);
            index = Q_atoi(token);
            if (index < 0 || index >= cl.csr.end) {
                Com_Error(ERR_DROP, "%s: invalid string index", __func__);
            }

            HUD_DrawCenterString(x + 320 / 2, y, cl.configstrings[index]);
            if(!measure) {
                SCR_DrawHealthBar(x + 320 / 2, y + CONCHAR_HEIGHT + 4, value & 0xff);
                SCR_DrawHealthBar(x + 320 / 2, y + CONCHAR_HEIGHT + 12, (value >> 8) & 0xff);
            }
            continue;
        }
    }

    R_ClearColor();
    R_SetAlpha(scr_alpha->value);
}

//=============================================================================

static void SCR_DrawPause(void)
{
    int x, y, w, h;

    if (!sv_paused->integer)
        return;
    if (!cl_paused->integer)
        return;
    if (scr_showpause->integer != 1)
        return;

    R_GetPicSize(&w, &h, scr.pause_pic);
    x = (scr.hud_width - w) / 2;
    y = (scr.hud_height - h) / 2;

    R_DrawPic(x, y, scr.pause_pic);
}

static const char *SCR_PrewarmBackendToken(const char *s)
{
    const char *egl = strstr(s, "win32egl");
    const char *wgl = strstr(s, "win32wgl");

    if (egl && (!wgl || egl < wgl))
        return egl;
    if (wgl)
        return wgl;
    return NULL;
}

static const char *SCR_PrewarmHintToken(const char *s, size_t *len)
{
    static const char *const tokens[] = {
        "win32egl",
        "win32wgl",
        "Видео и экран",
        "Video and Screen"
    };
    const char *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < (int)(sizeof(tokens) / sizeof(tokens[0])); i++) {
        const char *p = strstr(s, tokens[i]);
        if (!p)
            continue;
        if (!best || p < best) {
            best = p;
            best_len = strlen(tokens[i]);
        }
    }

    if (len)
        *len = best_len;
    return best;
}

static void SCR_DrawPrewarmTextPass(int x, int y, const char *line,
                                    int cell_w, int cell_h,
                                    uint32_t normal_color,
                                    uint32_t backend_color,
                                    bool backend_bold)
{
    const char *p = line;

    while (p && *p) {
        const char *tok = SCR_PrewarmBackendToken(p);
        size_t len = tok ? (size_t)(tok - p) : strlen(p);

        if (len > 0) {
            R_SetColor(normal_color);
            IFaceFont_DrawHudStringSized(x, y, 0, len, p,
                                      cell_w, cell_h, scr.font_pic);
            x += SCR_Utf8CellsLimited(p, len) * cell_w;
            p += len;
        }

        if (!tok)
            break;

        len = 8; /* strlen("win32egl") == strlen("win32wgl") */
        R_SetColor(backend_color);
        IFaceFont_DrawHudStringSized(x, y, 0, len, p,
                                  cell_w, cell_h, scr.font_pic);
        if (backend_bold) {
            IFaceFont_DrawHudStringSized(x + 1, y, 0, len, p,
                                      cell_w, cell_h, scr.font_pic);
        }
        x += SCR_Utf8CellsLimited(p, len) * cell_w;
        p += len;
    }
}

static void SCR_DrawPrewarmText(int x, int y, const char *line,
                                int cell_w, int cell_h,
                                bool center, uint32_t normal_color)
{
    if (!line || !*line)
        return;

    if (center)
        x -= SCR_Utf8CellsLimited(line, strlen(line)) * cell_w / 2;

    SCR_DrawPrewarmTextPass(x + 2, y + 2, line, cell_w, cell_h,
                            MakeColor(0, 0, 0, 230),
                            MakeColor(0, 0, 0, 230), false);
    SCR_DrawPrewarmTextPass(x, y, line, cell_w, cell_h, normal_color,
                            MakeColor(255, 255, 255, 255), true);
    R_ClearColor();
}

static void SCR_CopyPrewarmTextRun(char *dst, size_t dst_size,
                                   const char *src, size_t len)
{
    if (!dst_size)
        return;
    if (len >= dst_size)
        len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void SCR_DrawPrewarmMenuTextPass(int x, int y, const char *line,
                                        uint32_t normal_color,
                                        uint32_t backend_color,
                                        float text_scale)
{
    const char *p = line;
    char run[256];

    while (p && *p) {
        size_t tok_len = 0;
        const char *tok = SCR_PrewarmHintToken(p, &tok_len);
        size_t len = tok ? (size_t)(tok - p) : strlen(p);

        if (len > 0) {
            SCR_CopyPrewarmTextRun(run, sizeof(run), p, len);
            R_SetColor(normal_color);
            UI_DrawMenuTextScale(x, y, 0, run, text_scale);
            x += UI_MenuFont_TextWidthScale(run, text_scale);
            p += len;
        }

        if (!tok)
            break;

        len = tok_len;
        SCR_CopyPrewarmTextRun(run, sizeof(run), p, len);
        R_SetColor(backend_color);
        UI_DrawMenuTextScale(x, y, 0, run, text_scale);
        x += UI_MenuFont_TextWidthScale(run, text_scale);
        p += len;
    }
}

static void SCR_DrawPrewarmHintText(int x, int y, const char *line,
                                    uint32_t normal_color,
                                    uint32_t backend_color,
                                    float text_scale)
{
    if (!line || !*line)
        return;

    SCR_DrawPrewarmMenuTextPass(x + 1, y + 1, line,
                                MakeColor(0, 0, 0, 190),
                                MakeColor(0, 0, 0, 190),
                                text_scale);
    SCR_DrawPrewarmMenuTextPass(x, y, line, normal_color, backend_color,
                                text_scale);
    R_ClearColor();
}

static void SCR_DrawPrewarmMenuRun(int x, int y, const char *text,
                                   uint32_t color, float text_scale)
{
    if (!text || !*text)
        return;

    R_SetColor(MakeColor(0, 0, 0, 190));
    UI_DrawMenuTextScale(x + 1, y + 1, 0, text, text_scale);
    R_SetColor(color);
    UI_DrawMenuTextScale(x, y, 0, text, text_scale);
    R_ClearColor();
}

static void SCR_DrawPrewarmMenuTextNumbers(int x, int y, const char *line,
                                           uint32_t normal_color,
                                           uint32_t number_color,
                                           float text_scale)
{
    const char *p = line;
    char run[256];

    while (p && *p) {
        const bool number = Q_isdigit(*p);
        const char *end = p + 1;

        while (*end && (Q_isdigit(*end) != 0) == number)
            end++;
        SCR_CopyPrewarmTextRun(run, sizeof(run), p, (size_t)(end - p));
        SCR_DrawPrewarmMenuRun(x, y, run,
                               number ? number_color : normal_color,
                               text_scale);
        x += UI_MenuFont_TextWidthScale(run, text_scale);
        p = end;
    }
}

static uint32_t SCR_PrewarmProgramFamilyColor(const char *family)
{
    static const uint32_t palette[] = {
        MakeColor(100, 205, 255, 255), /* sky blue */
        MakeColor(245, 190, 90, 255),  /* warm gold */
        MakeColor(225, 130, 235, 255), /* orchid */
        MakeColor(105, 220, 185, 255), /* turquoise */
        MakeColor(245, 145, 105, 255), /* coral */
        MakeColor(145, 165, 255, 255), /* periwinkle */
        MakeColor(190, 220, 105, 255), /* lime */
        MakeColor(250, 135, 165, 255), /* rose */
    };
    uint32_t hash = 2166136261u;

    for (const unsigned char *p = (const unsigned char *)family; p && *p; p++) {
        hash ^= *p;
        hash *= 16777619u;
    }
    return palette[hash % q_countof(palette)];
}

static void SCR_FitPrewarmCurrentText(char *line, size_t size,
                                      int max_width, float text_scale)
{
    if (!line || !*line || size < 5 || max_width <= 0)
        return;
    if (UI_MenuFont_TextWidthScale(line, text_scale) <= max_width)
        return;

    size_t len = strlen(line);
    while (len > 4) {
        line[--len] = 0;
        if (len + 4 > size)
            continue;
        Q_strlcpy(line + len, "...", size - len);
        if (UI_MenuFont_TextWidthScale(line, text_scale) <= max_width)
            return;
        line[len] = 0;
    }
}

static bool SCR_PrewarmIsAvfxSceneFinal(const char *label)
{
    return label && (strstr(label, "Формирование сцены AVFX") ||
                     strstr(label, "AVFX sky composite draw"));
}

/* Q2PRO-X 1.4 2026-06-05 — top-level shader prewarm progress overlay.  Drawn
 * over EVERYTHING (game, HUD, menu, loading plaque) whenever a shader prewarm
 * is in flight, so a mid-game AVFX enable shows "Loading shaders... NN%"
 * instead of looking frozen.  Independent of cls.state / menu key_dest, so it
 * shows even when the client driver runs the prewarm from a menu. */
static void SCR_DrawShaderPrewarmProgress(void)
{
    extern bool R_ShaderPrewarmGetProgress(int *cur, int *total, const char **label);
    extern bool R_ShaderPrewarmCurrentIsProgram(void);
    extern int R_ShaderPrewarmGetActiveProgramGroups(const char *const **labels,
                                                      int *total_programs);
    extern bool R_ShaderPrewarmProgressEnabled(void);
    extern bool CL_MenuRussianDisplayEnabled(void);

    if (!R_ShaderPrewarmProgressEnabled())
        return;
    int cur = 0, tot = 0;
    const char *current_label = NULL;
    if (!R_ShaderPrewarmGetProgress(&cur, &tot, &current_label) || tot <= 0)
        return;
    if (cur > tot)
        cur = tot;

    int pct = (int)(((long)cur * 100) / tot);

    /* Use the presentation-rect dims like SCR_DrawLoading (valid in ca_loading,
     * where scr.hud_width/height are NOT refreshed because SCR_DrawActive only
     * updates them for ca_active — that left the overlay drawn at stale/zero
     * coordinates = invisible during the mid-game prewarm). */
    R_SetScale(scr.hud_scale);
    int sw = (int)(scr_present.width  * scr.hud_scale);
    int sh = (int)(scr_present.height * scr.hud_scale);
    bool ru = CL_MenuRussianDisplayEnabled();
    bool egl_backend = !Q_stricmp(Cvar_VariableString("vid_driver"),
                                  "win32egl");

    const int text_cell_w = sw >= 1024 ? 8 : 6;
    const int text_cell_h = sw >= 1024 ? 12 : 10;
    const int line_gap = sw >= 1024 ? 5 : 4;
    const float base_text_scale = UI_MenuFont_Enabled() ? 1.02f : 1.0f;
    const float font_line_h = (float)max(UI_MenuFont_LineHeight(), 1);
    const float compact_text_delta = 4.0f;
    const float final_text_delta = 8.0f;
    const float hint_text_scale = max(0.65f,
        base_text_scale - compact_text_delta / font_line_h);
    const float current_text_scale = SCR_PrewarmIsAvfxSceneFinal(current_label)
        ? base_text_scale + final_text_delta / font_line_h
        : hint_text_scale;
    int hint_line_h = (int)((float)UI_MenuFont_LineHeight()
                            * hint_text_scale + 0.5f);
    if (hint_line_h < 10)
        hint_line_h = 10;
    int current_line_h = (int)((float)UI_MenuFont_LineHeight()
                               * current_text_scale + 0.5f);
    if (current_line_h < 10)
        current_line_h = 10;
    const int hint_gap = 2;

    const char *wait_text_1 = ru
        ? "Пожалуйста, подождите."
        : "Please wait.";
    const char *wait_text_2 = ru
        ? "Игре требуется подготовить файлы игры"
        : "The game needs to prepare game files";
    const char *wait_text_3 = ru
        ? "для того, чтобы она работала быстро."
        : "so it can run fast.";
    char progress_text[96];
    const char *progress_prefix = ru
        ? "Подготовка шейдеров...  "
        : "Preparing shaders...  ";
    char progress_pct[16], progress_cur[16], progress_tot[16];
    Q_snprintf(progress_pct, sizeof(progress_pct), "%d%%", pct);
    Q_snprintf(progress_cur, sizeof(progress_cur), "%d", cur);
    Q_snprintf(progress_tot, sizeof(progress_tot), "%d", tot);
    Q_snprintf(progress_text, sizeof(progress_text),
               ru ? "Подготовка шейдеров...  %d%%   (%d / %d)"
                  : "Preparing shaders...  %d%%   (%d / %d)",
               pct, cur, tot);
    char current_text[320];
    const char *const *active_program_groups = NULL;
    int active_program_count = 0;
    int active_program_group_count = R_ShaderPrewarmGetActiveProgramGroups(
        &active_program_groups, &active_program_count);
    if (active_program_count > 0) {
        Q_snprintf(current_text, sizeof(current_text),
                   ru ? "Сейчас компилируются программы (%d):"
                      : "Programs compiling now (%d):",
                   active_program_count);
    } else {
        Q_snprintf(current_text, sizeof(current_text),
                   ru ? "Текущий этап: %s" : "Current step: %s",
                   (current_label && *current_label) ? current_label : "-");
    }
    static const char *const hint_ru[] = {
        "Информация:",
        "",
        "Компиляция шейдеров в win32egl может занимать значительное время.",
        "",
        "Рекомендуем сменить видеобэкенд на win32wgl, если он работает без визуально-технических проблем и вы:",
        "- часто обновляете графический драйвер",
        "- часто обновляете сборку q2pro-x",
        "- вручную удаляете скомпилированные шейдеры игры",
        "",
        "Для смены видеобэкенда зайдите в меню Видео и экран или выполните консольную команду: /видео",
        "",
        "При этом мы рекомендуем использовать видеобэкенд win32egl для соревновательных игр или если вы стримите Quake II."
    };
    static const char *const hint_en[] = {
        "Information:",
        "",
        "Shader compilation in win32egl can take significant time.",
        "",
        "We recommend switching to win32wgl if it works without visual/technical issues and you:",
        "- update the graphics driver often",
        "- update the Q2PRO-X build often",
        "- manually delete compiled game shaders",
        "",
        "To switch, open Video and Screen or run: /video",
        "",
        "At the same time, we recommend the win32egl video backend for competitive play or when you stream Quake II."
    };
    const char *const *hint_lines = ru ? hint_ru : hint_en;
    const int hint_count = ru
        ? (int)(sizeof(hint_ru) / sizeof(hint_ru[0]))
        : (int)(sizeof(hint_en) / sizeof(hint_en[0]));

    int text_w = max(SCR_Utf8CellsLimited(wait_text_1, strlen(wait_text_1)),
                     SCR_Utf8CellsLimited(wait_text_2, strlen(wait_text_2)));
    text_w = max(text_w, SCR_Utf8CellsLimited(wait_text_3, strlen(wait_text_3)));
    text_w = max(text_w, SCR_Utf8CellsLimited(progress_text, strlen(progress_text)));
    text_w = text_w * text_cell_w + 64;
    if (egl_backend) {
        int hint_w = 0;
        for (int i = 0; i < hint_count; i++) {
            if (!hint_lines[i][0])
                continue;
            hint_w = max(hint_w, UI_MenuFont_TextWidthScale(hint_lines[i],
                                                            hint_text_scale));
        }
        text_w = max(text_w, hint_w + 64);
    }

    int logo_w = 320, logo_h = 96;
    if (logo_w > sw - 64) {
        logo_w = sw - 64;
        logo_h = logo_w * 96 / 320;
    }
    if (logo_w < 160) {
        logo_w = 160;
        logo_h = 48;
    }

    int bw = max(sw / 2, max(text_w, logo_w + 48));
    if (bw > sw - 32)
        bw = sw - 32;
    if (bw < 160)
        bw = sw;
    SCR_FitPrewarmCurrentText(current_text, sizeof(current_text),
                              max(bw - 48, 120), current_text_scale);
    int bh = 10;
    int bx = (sw - bw) / 2;
    int by = sh / 2;
    int logo_x = (sw - logo_w) / 2;
    int progress_ty = by - 12 - text_cell_h;
    int wait_ty_3 = progress_ty - 8 - text_cell_h;
    int wait_ty_2 = wait_ty_3 - line_gap - text_cell_h;
    int wait_ty = wait_ty_2 - line_gap - text_cell_h;
    progress_ty += text_cell_h + 4;
    by += text_cell_h + 4;
    int logo_y = wait_ty - logo_h - 22;
    int hint_ty = by + bh + 10;
    int hint_bottom = hint_ty;
    if (egl_backend) {
        int y = hint_ty;
        for (int i = 0; i < hint_count; i++)
            y += hint_line_h + hint_gap;
        hint_bottom = y + 8;
    }

    /* Keep all stable explanatory content directly below the progress bar.
     * The active compiler queue changes every frame, so it belongs last: only
     * the panel's bottom edge may grow/shrink while the warning, bar and info
     * remain fixed. */
    int separator_y = hint_bottom + 2;
    int current_ty = separator_y + 10;
    int program_cols = active_program_group_count > 24 ? 4
                     : active_program_group_count > 16 ? 3
                     : active_program_group_count > 8  ? 2 : 1;
    int program_rows = active_program_group_count > 0
        ? (active_program_group_count + program_cols - 1) / program_cols : 0;
    float program_base_scale = active_program_group_count > 16 ? 0.88f : 0.96f;
    float program_scale = max(0.62f,
        program_base_scale - compact_text_delta / font_line_h);
    int program_line_h = (int)((float)UI_MenuFont_LineHeight()
                               * program_scale + 0.5f);
    if (program_line_h < 9)
        program_line_h = 9;
    int program_ty = current_ty + current_line_h + 4;
    int program_block_h = program_rows > 0
        ? program_rows * (program_line_h + 1) + 2 : 0;
    int panel_bottom = program_ty + program_block_h + 8;

    int px = bx - 16, py = logo_y - 12;
    int pw = bw + 32, ph = panel_bottom - py;

    /* Q2PRO-X 2026-07-21 (Codex M4): background light spill BEFORE the panel/logo.
     * Persistent masters only (default OFF => no draw, static logo unchanged). */
    UI_DrawPrepWindowLogoEffect(false, sw, sh, logo_x, logo_y, logo_w, logo_h);
    R_DrawFill32(px, py, pw, ph, MakeColor(0, 0, 0, 200));
    if (scr.q2prox_menu_logo_pic) {
        if (!MenuColors_DrawLogo(sw, sh, logo_x, logo_y, logo_w, logo_h,
                                scr.q2prox_menu_logo_pic, 1, MENU_COLOR_LOGO)) {
            R_SetAlpha(1.0f);
            R_DrawStretchPic(logo_x, logo_y, logo_w, logo_h,
                             scr.q2prox_menu_logo_pic);
        }
    } else {
        SCR_DrawString(sw / 2,
                       logo_y + (logo_h - CONCHAR_HEIGHT) / 2,
                       UI_CENTER | UI_ALTCOLOR, "Q2PRO-X");
    }
    /* Foreground bloom + electric glint AFTER the logo, before the progress text
     * (text stays on top and readable). */
    UI_DrawPrepWindowLogoEffect(true, sw, sh, logo_x, logo_y, logo_w, logo_h);
    SCR_DrawPrewarmText(sw / 2, wait_ty, wait_text_1,
                        text_cell_w, text_cell_h, true, U32_WHITE);
    SCR_DrawPrewarmText(sw / 2, wait_ty_2, wait_text_2,
                        text_cell_w, text_cell_h, true, U32_WHITE);
    SCR_DrawPrewarmText(sw / 2, wait_ty_3, wait_text_3,
                        text_cell_w, text_cell_h, true, U32_WHITE);
    const uint32_t progress_label_color = MakeColor(195, 220, 240, 255);
    const uint32_t progress_number_color = MakeColor(105, 235, 135, 255);
    const uint32_t progress_punct_color = MakeColor(155, 180, 200, 255);
    int progress_x = sw / 2
        - SCR_Utf8CellsLimited(progress_text, strlen(progress_text))
          * text_cell_w / 2;
    SCR_DrawPrewarmText(progress_x, progress_ty, progress_prefix,
                        text_cell_w, text_cell_h, false,
                        progress_label_color);
    progress_x += SCR_Utf8CellsLimited(progress_prefix,
                                       strlen(progress_prefix)) * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, progress_pct,
                        text_cell_w, text_cell_h, false,
                        progress_number_color);
    progress_x += SCR_Utf8CellsLimited(progress_pct,
                                       strlen(progress_pct)) * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, "   (",
                        text_cell_w, text_cell_h, false,
                        progress_punct_color);
    progress_x += 4 * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, progress_cur,
                        text_cell_w, text_cell_h, false,
                        progress_number_color);
    progress_x += SCR_Utf8CellsLimited(progress_cur,
                                       strlen(progress_cur)) * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, " / ",
                        text_cell_w, text_cell_h, false,
                        progress_punct_color);
    progress_x += 3 * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, progress_tot,
                        text_cell_w, text_cell_h, false,
                        progress_number_color);
    progress_x += SCR_Utf8CellsLimited(progress_tot,
                                       strlen(progress_tot)) * text_cell_w;
    SCR_DrawPrewarmText(progress_x, progress_ty, ")",
                        text_cell_w, text_cell_h, false,
                        progress_punct_color);
    R_DrawFill32(bx, by, bw, bh, MakeColor(45, 45, 50, 255));
    int fw = (int)((long)bw * cur / tot);
    if (fw > 0)
        R_DrawFill32(bx, by, fw, bh, MakeColor(90, 200, 110, 255));
    if (cur < tot && bw > 12) {
        unsigned now = Sys_Milliseconds();
        int sweep_w = max(24, bw / 8);
        int span = bw + sweep_w;
        int phase = (int)((now / 8) % (unsigned)span);
        int sx = bx - sweep_w + phase;
        int swp = sweep_w;
        if (sx < bx) {
            swp -= bx - sx;
            sx = bx;
        }
        if (sx + swp > bx + bw)
            swp = bx + bw - sx;
        if (swp > 0)
            R_DrawFill32(sx, by, swp, bh, MakeColor(145, 235, 175, 150));
    }

    if (egl_backend) {
        int hint_x = bx + 24;
        int hint_y = hint_ty;
        for (int i = 0; i < hint_count; i++) {
            const char *line = hint_lines[i];
            SCR_DrawPrewarmHintText(hint_x, hint_y, line,
                                    i == 0
                                    ? MakeColor(230, 238, 245, 255)
                                    : MakeColor(174, 192, 210, 255),
                                    MakeColor(226, 242, 255, 255),
                                    hint_text_scale);
            hint_y += hint_line_h + hint_gap;
        }
    }

    /* Stable visual boundary between the explanatory copy and the live queue. */
    const int separator_x = bx + 24;
    const int separator_w = max(bw - 48, 80);
    const int separator_accent_w = min(max(bw / 8, 48), 120);
    const int separator_travel = max(separator_w - separator_accent_w, 0);
    const unsigned separator_leg_ms = 1800;
    const unsigned separator_cycle_ms = separator_leg_ms * 2;
    const unsigned separator_phase = Sys_Milliseconds() % separator_cycle_ms;
    const unsigned separator_leg_phase = separator_phase <= separator_leg_ms
        ? separator_phase : separator_cycle_ms - separator_phase;
    const int separator_offset = separator_travel > 0
        ? (int)((uint64_t)separator_travel * separator_leg_phase
                / separator_leg_ms)
        : 0;
    R_DrawFill32(separator_x, separator_y, separator_w, 1,
                 MakeColor(68, 82, 96, 190));
    R_DrawFill32(separator_x + separator_offset, separator_y,
                 separator_accent_w, 2, MakeColor(90, 180, 120, 220));

    int current_x = (sw - UI_MenuFont_TextWidthScale(current_text,
                                                     current_text_scale)) / 2;
    SCR_DrawPrewarmMenuTextNumbers(current_x, current_ty, current_text,
                                   MakeColor(196, 214, 232, 255),
                                   MakeColor(105, 235, 135, 255),
                                   current_text_scale);

    if (active_program_group_count > 0 && active_program_groups) {
        const int col_gap = 12;
        const int grid_x = bx + 24;
        const int grid_w = max(bw - 48, 120);
        const int col_w = max((grid_w - (program_cols - 1) * col_gap)
                              / program_cols, 80);
        for (int i = 0; i < active_program_group_count; i++) {
            int col = i / program_rows;
            int row = i % program_rows;
            char item[160];
            char *multiplier;
            uint32_t family_color;
            int item_x = grid_x + col * (col_w + col_gap);
            int item_y = program_ty + row * (program_line_h + 1);
            Q_strlcpy(item, active_program_groups[i], sizeof(item));
            SCR_FitPrewarmCurrentText(item, sizeof(item), col_w - 9,
                                      program_scale);
            multiplier = strstr(item, " x ");
            if (multiplier)
                *multiplier = 0;
            family_color = SCR_PrewarmProgramFamilyColor(item);
            R_DrawFill32(item_x, item_y + 1, 3, max(program_line_h - 3, 5),
                         family_color);
            item_x += 9;
            if (multiplier) {
                SCR_DrawPrewarmMenuRun(item_x, item_y, item, family_color,
                                       program_scale);
                item_x += UI_MenuFont_TextWidthScale(item, program_scale);
                SCR_DrawPrewarmMenuRun(item_x, item_y, " x ",
                                       MakeColor(145, 165, 185, 255),
                                       program_scale);
                item_x += UI_MenuFont_TextWidthScale(" x ", program_scale);
                SCR_DrawPrewarmMenuRun(item_x, item_y, multiplier + 3,
                                       MakeColor(105, 235, 135, 255),
                                       program_scale);
            } else {
                SCR_DrawPrewarmMenuRun(item_x, item_y, item, family_color,
                                       program_scale);
            }
        }
    }

    R_SetScale(1.0f);
}

static void SCR_DrawLoading(void)
{
    int x, y, w, h;

    if (!scr.draw_loading)
        return;

    scr.draw_loading = false;

    R_SetScale(scr.hud_scale);

    R_GetPicSize(&w, &h, scr.loading_pic);
    // Q2PRO-X: center inside the presentation rect (not the full window) so
    // the loading plaque stays inside the visible content area in pillarbox.
    x = (scr_present.width  * scr.hud_scale - w) / 2;
    y = (scr_present.height * scr.hud_scale - h) / 2;

    R_DrawPic(x, y, scr.loading_pic);

    R_SetScale(1.0f);
}

static void SCR_DrawHitMarker(bool design)
{
    if (!cl.hit_marker_count)
        return;
    if (!scr.hit_marker_pic || scr_hit_marker_time->integer <= 0 ||
        cls.realtime - cl.hit_marker_time > scr_hit_marker_time->integer) {
        cl.hit_marker_count = 0;
        return;
    }

    float frac = (float)(cls.realtime - cl.hit_marker_time) / scr_hit_marker_time->integer;
    float alpha = 1.0f - (frac * frac);

    int w = scr.hit_marker_width, h = scr.hit_marker_height;
    if (design && !scr_crosshair->integer) {
        // A design can be active with the classic picture off and its size cache empty.
        crosshair_pic_size(scr.hit_marker_pic, ch_scale->value, &w, &h);
    }
    int x = (scr.hud_width - w) / 2;
    int y = (scr.hud_height - h) / 2;

    R_SetColor(MakeColor(255, 0, 0, alpha * 255));

    R_DrawStretchPic(x + ch_x->integer,
                     y + ch_y->integer,
                     w, h,
                     scr.hit_marker_pic);
}

void SCR_GetCrosshairSample(bool zoom, crosshair_sample_t *sample)
{
    *sample = (crosshair_sample_t){
        .pic = zoom ? scr.zoom_crosshair_pic : scr.crosshair_pic,
        .width = zoom ? scr.zoom_crosshair_width : scr.crosshair_width,
        .height = zoom ? scr.zoom_crosshair_height : scr.crosshair_height,
        .color = zoom ? scr.zoom_crosshair_color.u32 : scr.crosshair_color.u32,
        .style = zoom ? cl_zoom_crosshair->integer : scr_crosshair->integer,
        .x = ch_x->integer, .y = ch_y->integer, .hud_scale = scr.hud_scale > 0 ? scr.hud_scale : 1
    };
    CH_SetDesignSample(zoom, zoom ? cl_zoom_ch_scale->value : ch_scale->value, sample);
}

void SCR_GetMenuCrosshair(crosshair_sample_t *sample)
{
    SCR_GetCrosshairSample(false, sample);
}

// Resolve only game sights here. Menu thumbnails keep the configured size.
static void SCR_GameSight(bool zoom, crosshair_sample_t *sample)
{
    static struct {
        unsigned stamp;
        int server, player;
        float scale;
    } last[2];
    SCR_GetCrosshairSample(zoom, sample);
    int z = zoom ? 1 : 0;
    const cvar_t *enabled = zoom ? cl_zoom_ch_distance : ch_distance;
    const refdef_t *fd = &cl.refdef;
    if (!enabled->integer || sample->style <= 0 || !cl.frame.valid ||
        !fd->width || !fd->height) {
        last[z].scale = 0;
        return;
    }
    float low = Q_clip((zoom ? cl_zoom_ch_distance_min : ch_distance_min)->integer,20,100) * .01f;
    if (low >= 1) { last[z].scale = 0; return; }
    float start = Q_clip((zoom ? cl_zoom_ch_distance_near : ch_distance_near)->integer,0,1000);
    float stop = Q_clip((zoom ? cl_zoom_ch_distance_far : ch_distance_far)->integer,1100,5000);
    int smooth = Q_clip((zoom ? cl_zoom_ch_distance_smooth : ch_distance_smooth)->integer,0,500);
    unsigned dt = cls.realtime - last[z].stamp;
    bool reset = !last[z].scale || last[z].server != cl.servercount ||
                 last[z].player != cl.frame.clientNum || dt > 250;
    // Zoom blur and the sight share this result. Never test player hitboxes.
    if (reset || dt) {
        vec3_t forward, right, up, end, zero = {0};
        trace_t tr;
        AngleVectors(fd->viewangles,forward,right,up);
        if (sample->x || sample->y) {
            float dx = 2.f * sample->x / (sample->hud_scale * fd->width);
            float dy = 2.f * sample->y / (sample->hud_scale * fd->height);
            VectorMA(forward,dx * tanf(DEG2RAD(fd->fov_x*.5f)),right,forward);
            VectorMA(forward,-dy * tanf(DEG2RAD(fd->fov_y*.5f)),up,forward);
            VectorNormalize(forward);
        }
        VectorMA(fd->vieworg,stop,forward,end);
        CL_TraceWorldBrushes(&tr,fd->vieworg,end,zero,zero,MASK_SOLID);
        float fraction = Q_clipf((tr.fraction*stop-start)/(stop-start),0,1);
        float target = 1.f - (1.f-low)*fraction;
        float t = reset || !smooth ? 1.f : -expm1f(-(float)dt/smooth);
        last[z].scale = Q_clipf(last[z].scale + (target-last[z].scale)*t,low,1);
        last[z].server = cl.servercount;
        last[z].player = cl.frame.clientNum;
        last[z].stamp = cls.realtime;
    }
    float factor = last[z].scale;
    sample->width = max(1,Q_rint(sample->width*factor));
    sample->height = max(1,Q_rint(sample->height*factor));
    sample->design_scale *= factor;
}

static void SCR_DrawZoomBlur(void)
{
    if (!cl_zoom_blur->integer || cl_esports_mode == ESPORTS_MAXIMUM || !cl.frame.valid)
        return;
    float strength = Q_clipf(cl_zoom_blur_strength->value, 0, 100) * 0.01f * CL_ZoomAlpha();
    if (!(strength > 0))
        return;

    crosshair_sample_t sight;
    bool zoom_sight = cl_zoom_crosshair_enable->integer && CL_ZoomIsHeld();
    SCR_GameSight(zoom_sight, &sight);
    float scale = sight.hud_scale;
    float cx = (Q_rint(scr_present.width * scale) / 2 + sight.x) / scale - scr_vrect.x;
    float cy = (Q_rint(scr_present.height * scale) / 2 + sight.y) / scale - scr_vrect.y;
    float radius = min(scr_vrect.width, scr_vrect.height)
                 * Q_clipf(cl_zoom_blur_radius->value, 0, 100) * 0.005f;
    if (sight.style > 0)
        radius = max(radius, (0.5f * hypotf(sight.width, sight.height) + CH_MaxTargetShake(zoom_sight) + 1) / scale);
    R_DrawZoomBlur(&scr_vrect, cx, cy, radius, strength);
}

static void SCR_DrawCrosshair(void)
{
    bool zoom = cl_zoom_crosshair_enable && cl_zoom_crosshair_enable->integer &&
                cl_zoom_crosshair && CL_ZoomIsHeld();
    if (cl.frame.ps.stats[STAT_LAYOUTS] & (LAYOUTS_HIDE_HUD | LAYOUTS_HIDE_CROSSHAIR))
        return;
    bool design = CH_DesignEnabled(zoom);
    if (!design && !zoom && !scr_crosshair->integer) return;
    crosshair_sample_t sample;
    SCR_GameSight(zoom, &sample);
    if (sample.style > 0) {
        bool react = CH_TargetEnabled(zoom);
        if (react) CH_BeginTarget(zoom, &sample, scr.hud_width/2, scr.hud_height/2);
        if (design) {
            CH_DrawDesign(&sample, scr.hud_width/2+sample.x, scr.hud_height/2+sample.y, 1);
        } else {
            R_SetColor(sample.color);
            R_DrawStretchPic((scr.hud_width-sample.width)/2+sample.x,
                             (scr.hud_height-sample.height)/2+sample.y,
                             sample.width,sample.height,sample.pic);
        }
        if (react) {
            R_SetCrosshairMotion(0,0);
            R_SetCrosshairMask(NULL);
        }
    }
    SCR_DrawHitMarker(design);
}

// The status bar is a small layout program that is based on the stats array
static void SCR_DrawStats(void)
{
    if (scr_draw2d->integer <= 1)
        return;
    if (cl.frame.ps.stats[STAT_LAYOUTS] & LAYOUTS_HIDE_HUD)
        return;

    modhud_scope_t saved=SCR_BeginModHud();
    ModUI_Surface(2);
    SCR_ExecuteLayoutString(cl.configstrings[CS_STATUSBAR],false,true);
    ModUI_Surface(0);
    SCR_EndModHud(saved);
}

static void SCR_DrawLayout(int footer)
{
    // Only the MVD follow caption moves into the HUD. Scoreboards, channel
    // menus and mod layouts remain independent.
    if (AH_OwnsFollowLayout()) return;
    if (scr_draw2d->integer == 3 && !Key_IsDown(K_F1))
        return;     // turn off for GTV

    if (cls.demo.playback && Key_IsDown(K_F1))
        goto draw;

    if (!(cl.frame.ps.stats[STAT_LAYOUTS] & LAYOUTS_LAYOUT))
        return;

draw:
    if (ModUI_DrawMenu(scr.hud_width,scr.hud_height,scr.font_pic,scr.hud_scale)) return;
    modhud_scope_t saved=SCR_BeginModHud();
    ModUI_Surface(1);
    int score_h = scr.hud_height - Q_rint(footer * scr.hud_scale / saved.scale);
    if(ModUI_DrawScoreboard(cl.layout,scr.hud_width,score_h,scr.font_pic)) {
        ModUI_Surface(0);SCR_EndModHud(saved);return;
    }
    if(ModUI_BeginPanel()) {
        uint32_t color=R_GetColor();
        SCR_ExecuteLayoutString(cl.layout,true,false);
        R_SetColor(color);
        ModUI_EndPanel(scr.hud_width,scr.hud_height);
        ModUI_Surface(1);
    }
    picking_scores=true;
    SCR_ExecuteLayoutString(cl.layout,false,false);
    picking_scores=false;
    ModUI_Surface(0);
    SCR_EndModHud(saved);
}

/* Q2PRO-X 2026-05-18 P1d — DM-training score readout HUD.
 *
 * Reads the score / limit / state values pushed into the local player's
 * stats[] by `Q2PX_SpMutator_DmScoreEndServerFrame` on the game-DLL
 * side.  Uses three custom stat slots (25 = score, 26 = limit, 27 =
 * state: 0=inactive, 1=active, 2=victory, 3=failed) chosen to avoid
 * collision with stock Q2 and the existing STAT_TIMER2 extensions.
 *
 * Draws via `SCR_DrawString` so the standard `scr_alpha` set earlier
 * in `SCR_Draw2D` applies automatically.  No svc_layout / STAT_LAYOUTS
 * involvement — that path is consumed by the engine's ESC handler
 * (see `Key_Event` in `keys.c`) and would force the user to press ESC
 * twice to open the menu while the HUD is visible.
 *
 * Position is controlled by `cl_sp_mutate_dm_score_hud_x` /
 * `cl_sp_mutate_dm_score_hud_y` (both default 4).  Negative values
 * anchor relative to the right / bottom edge — same convention as
 * `scr_chathud_y`. */
#define Q2PROX_STAT_DM_SCORE   25
#define Q2PROX_STAT_DM_LIMIT   26
#define Q2PROX_STAT_DM_STATE   27
#define Q2PROX_STAT_DM_ALIVE   28
#define Q2PROX_STAT_DM_TARGET  29
#define Q2PROX_STAT_DM_KILLS   30
#define Q2PROX_STAT_DM_SKILL   31

static cvar_t *q2prox_dm_hud_x;
static cvar_t *q2prox_dm_hud_y;

static void SCR_DrawQ2PROX_DmTrainingScore(void)
{
    int state = cl.frame.ps.stats[Q2PROX_STAT_DM_STATE];
    if (state <= 0 || state > 3) return;          /* inactive — game side cleared */

    if (!q2prox_dm_hud_x)
        q2prox_dm_hud_x = Cvar_Get("cl_sp_mutate_dm_score_hud_x", "4", CVAR_ARCHIVE);
    if (!q2prox_dm_hud_y)
        q2prox_dm_hud_y = Cvar_Get("cl_sp_mutate_dm_score_hud_y", "4", CVAR_ARCHIVE);

    int score = cl.frame.ps.stats[Q2PROX_STAT_DM_SCORE];
    int limit = cl.frame.ps.stats[Q2PROX_STAT_DM_LIMIT];

    int alive  = cl.frame.ps.stats[Q2PROX_STAT_DM_ALIVE];
    int target = cl.frame.ps.stats[Q2PROX_STAT_DM_TARGET];
    int kills  = cl.frame.ps.stats[Q2PROX_STAT_DM_KILLS];
    int sk     = cl.frame.ps.stats[Q2PROX_STAT_DM_SKILL];

    int ax = q2prox_dm_hud_x->integer;
    int ay = q2prox_dm_hud_y->integer;
    /* Anchor convention: negative X = relative to right edge,
     * negative Y = relative to bottom edge.  Mirrors scr_chathud_y. */
    int line_h = CONCHAR_HEIGHT;
    if (ax < 0) ax = scr.hud_width  + ax - (24 * CONCHAR_WIDTH);
    if (ay < 0) ay = scr.hud_height + ay - (5 * line_h);

    const char *state_str =
        state == 2 ? "VICTORY"  :
        state == 3 ? "FAILED"   :
                     "Active";
    const char *skill_str =
        sk <= 0 ? "Easy"      :
        sk == 1 ? "Medium"    :
        sk == 2 ? "Hard"      :
                  "Nightmare";
    /* `UI_ALTCOLOR` tints text to the menu's accent color (green by
     * default).  Stock Q2 doesn't expose a `RED` flag here, so both
     * VICTORY and FAILED use the accent color — the textual label
     * disambiguates the two cases. */
    int color = (state == 2 || state == 3) ? UI_ALTCOLOR : 0;

    char line[64];
    Q_snprintf(line, sizeof(line), "DM Training: %d / %d", score, limit);
    if (R_GetColor()>>24)
        AH_PickBox(AH_TRAINING,(vrect_t){ax,ay,24*CONCHAR_WIDTH,5*line_h},scr.hud_width,scr.hud_height);
    SCR_DrawString(ax, ay,                color, line);
    Q_snprintf(line, sizeof(line), "State: %s",  state_str);
    SCR_DrawString(ax, ay + line_h,       color, line);
    Q_snprintf(line, sizeof(line), "Skill: %d (%s)", sk, skill_str);
    SCR_DrawString(ax, ay + line_h * 2,   color, line);
    Q_snprintf(line, sizeof(line), "Monsters: %d / %d", alive, target);
    SCR_DrawString(ax, ay + line_h * 3,   color, line);
    Q_snprintf(line, sizeof(line), "Kills: %d", kills);
    SCR_DrawString(ax, ay + line_h * 4,   color, line);
}

/* Top-level wrapper invoked from `SCR_UpdateScreen` AFTER the menu /
 * console / loading screen passes — same pattern as `SB_Draw` /
 * `CB_Draw` (cvar/server browsers).  This keeps the score readout
 * visible while the user has the main menu open so they can tweak
 * `cl_sp_mutate_dm_score_hud_x` / `_y` and see the result live, and
 * keeps the round-end victory/failure readout legible while the
 * round-end menu is up.  Sets its own alpha / scale because we're
 * outside `SCR_Draw2D`'s setup. */
static void SCR_DrawQ2PROX_DmTrainingScoreTopLevel(void)
{
    /* Quick gate: stat slot is zero in any state other than active /
     * victory / failed, so we can no-op without touching the renderer. */
    if (cl.frame.ps.stats[Q2PROX_STAT_DM_STATE] <= 0) return;
    if (scr_draw2d->integer <= 0) return;

    R_SetScale(scr.hud_scale);
    R_ClearColor();
    R_SetAlpha(Cvar_ClampValue(scr_alpha, 0, 1));

    SCR_DrawQ2PROX_DmTrainingScore();

    R_ClearColor();
    R_SetScale(1.0f);
}

/* Menu-time live timer layer.  It is deliberately drawn before UI_Draw so the
 * configured menu opacity remains the final compositor; an opaque menu covers
 * it, while a translucent menu leaves it readable underneath. */
static void SCR_DrawLiveItemTimersMenuLayer(void)
{
    if (!(cls.key_dest & KEY_MENU) || scr_draw2d->integer <= 0)
        return;

    R_SetScale(scr.hud_scale);
    R_ClearColor();
    R_SetAlpha(Cvar_ClampValue(scr_alpha, 0, 1));
    int hud_w = Q_rint(scr_present.width * scr.hud_scale);
    int hud_h = Q_rint(scr_present.height * scr.hud_scale);
    LiveIT_DrawHUDInMenu(hud_w, hud_h, scr.font_pic);
    R_ClearColor();
    R_SetAlpha(1.0f);
    R_SetScale(1.0f);
}

// Render once after the menu background and before its controls. An
// opaque menu can skip the world pass, so derive the viewport independently.
void SCR_DrawArenaMenuLayer(float menu_scale, int status_height)
{
    if (cls.state!=ca_active || !cl.frame.valid || !(cls.key_dest&KEY_MENU) ||
        UI_VisualWorldMode() || scr_draw2d->integer<=0 || scr.hud_scale<=0) return;
    uint32_t saved=R_GetColor();
    // A docked ribbon or favorites strip has already reduced the current
    // presentation rect. Anchor the preview to its visible edges.
    int vw, vh;
    R_GetPresentationRect(NULL,NULL,&vw,&vh);
    int w=Q_rint(vw*scr.hud_scale);
    int h=Q_rint(vh*scr.hud_scale);
    R_SetScale(scr.hud_scale);
    R_ClearColor();
    AH_BeginDraw();
    // The bottom hint is measured in menu units. Only reserve space in
    // this preview, keeping the in-game scale and saved positions intact.
    int footer=status_height>0 && menu_scale>0 ?
        min(h/2, (int)ceilf((status_height+2)*scr.hud_scale/menu_scale)) : 0;
    AH_Draw(w,h,scr.font_pic,scr_draw2d->integer>1 &&
            !(cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_HIDE_HUD),footer);
    FragFeed_Draw(w,h-footer,scr.hud_scale,1,false);
    SCR_DrawObjects(w,h);
    R_SetScale(menu_scale);
    R_SetColor(saved);
}

static void SCR_Draw2D(void)
{
    if (scr_draw2d->integer <= 0)
        return;     // turn off for screenshots

    if ((cls.key_dest & KEY_MENU) && !UI_VisualWorldMode())
        return;

    R_SetScale(scr.hud_scale);

    scr.hud_height = Q_rint(scr.hud_height * scr.hud_scale);
    scr.hud_width = Q_rint(scr.hud_width * scr.hud_scale);

    // crosshair has its own color and alpha
    if (UI_VisualWorldMode() != 2)
        SCR_DrawCrosshair();

    // the rest of 2D elements share common alpha
    R_ClearColor();
    R_SetAlpha(Cvar_ClampValue(scr_alpha, 0, 1));

    if (scr_timegraph->integer)
        SCR_DebugGraph(cls.frametime * 300, 0xdc);

    if (scr_debuggraph->integer || scr_timegraph->integer || scr_netgraph->integer)
        SCR_DrawDebugGraph();

    arena_pickup.icon=0;
    arena_pickup.text[0]=0;
    SCR_DrawStats();

    // The classic progress bar has already reduced scr.hud_height, while
    // DP_Draw uses the full presentation rect. Reserve only the overlap.
    int full_h=Q_rint(scr_present.height*scr.hud_scale);
    int footer=max(0,DP_ReservedBottom(full_h)-(full_h-scr.hud_height));
    SCR_DrawLayout(footer);

    SCR_DrawInventory();
    AH_Draw(scr.hud_width,scr.hud_height,scr.font_pic,
            scr_draw2d->integer>1 && !(cl.frame.ps.stats[STAT_LAYOUTS] & LAYOUTS_HIDE_HUD),
            footer);

    SCR_DrawArenaPickup();
    SCR_DrawCenterString();
    FragFeed_Draw(scr.hud_width, scr.hud_height, scr.hud_scale,
                  Cvar_ClampValue(scr_alpha, 0, 1), false);

    SCR_DrawNet();

    // Q2PRO-X 1.5 — live item respawn timers strip. Normal gameplay HUD
    // element: respects scr_draw2d, menu gating, hud scale and common alpha.
    LiveIT_DrawHUD(scr.hud_width, scr.hud_height, scr.font_pic);
    // Restore the shared 2D color/alpha the block established, so the live
    // strip's per-cell R_SetColor / R_SetAlpha cannot bleed into MH_Draw and
    // the following HUD passes (no-op when the strip drew nothing).
    R_ClearColor();
    R_SetAlpha(Cvar_ClampValue(scr_alpha, 0, 1));

    // Laghax HUD is drawn as a top-level pass from SCR_UpdateScreen so it
    // can choose between the content-rect workspace and the full-window
    // (pillarbox free area) workspace via cl_laghax_hud_pillarbox_workspace.
    //SCR_DrawLaghax();  // moved to SCR_DrawLaghaxTopLevel

    MH_Draw(scr.hud_width, scr.hud_height, scr.font_pic);
    /* CB_Draw is called from SCR_UpdateScreen top-level (alongside SB_Draw)
     * so the cvar browser overlay sits above the menu and console, and
     * works in the disconnected / main-menu state where SCR_Draw2D is
     * not invoked. */

    SCR_DrawObjects(scr.hud_width,scr.hud_height);

    SCR_DrawChatHUD();

    SCR_DrawTurtle();

    if (!UI_VisualWorldMode()) SCR_DrawPause();

    /* Q2PRO-X: blinking live indicator while cl_net_clientport_autoprobe
     * mode 2 is scanning. Draws only when scan is active AND the
     * indicator cvar is on; self-clears on finish/abort. */
    NetAutoPort_DrawIndicator(scr.hud_width, scr.hud_height, scr.font_pic);

    // debug stats have no alpha
    R_ClearColor();

#if USE_DEBUG
    SCR_DrawDebugStats();
    SCR_DrawDebugPmove();
#endif

    R_SetScale(1.0f);
}

// =========================================================================
// Q2PRO-X: presentation (content) rect for aspect-preserving desktop FS
// =========================================================================

float SCR_GetHudScale(void)
{
    return scr.hud_scale;
}

bool SCR_WindowToContent(int wx, int wy, int *cx, int *cy)
{
    int rx = wx - scr_present.x;
    int ry = wy - scr_present.y;
    bool inside = (rx >= 0 && ry >= 0 &&
                   rx < scr_present.width && ry < scr_present.height);
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    if (rx >= scr_present.width)  rx = scr_present.width  - 1;
    if (ry >= scr_present.height) ry = scr_present.height - 1;
    if (cx) *cx = rx;
    if (cy) *cy = ry;
    return inside;
}

// Recompute scr_present from current cvars and r_config. Cheap; safe to
// call every frame. When the rect changes size, notify dependent layers
// (UI/console) so their cached layouts get rebuilt.
static void SCR_UpdatePresentationRect(void)
{
    cvar_t *vid_dfs       = Cvar_FindVar("vid_desktop_fullscreen");
    cvar_t *vid_dfs_fit   = Cvar_FindVar("vid_desktop_fullscreen_fit");

    int prev_w = scr_present.width;
    int prev_h = scr_present.height;
    bool prev_active = scr_present.active;

    // Default: fill window.
    scr_present.x = 0;
    scr_present.y = 0;
    scr_present.width  = r_config.width;
    scr_present.height = r_config.height;
    scr_present.aspect_w = r_config.width;
    scr_present.aspect_h = r_config.height;
    scr_present.active = false;

    if (vid_dfs && vid_dfs->integer && vid_dfs_fit && vid_dfs_fit->integer) {
        vrect_t mode;
        if (VID_GetFullscreen(&mode, NULL, NULL) &&
            mode.width > 0 && mode.height > 0) {
            float window_aspect = (float)r_config.width  / (float)r_config.height;
            float target_aspect = (float)mode.width      / (float)mode.height;
            int cw, ch;

            if (target_aspect < window_aspect - 0.001f) {
                // pillarbox (content is taller-aspect than window)
                ch = r_config.height;
                cw = (int)(ch * target_aspect + 0.5f);
                if (cw > r_config.width)  cw = r_config.width;
                if (cw < 1)               cw = 1;
            } else if (target_aspect > window_aspect + 0.001f) {
                // letterbox (content is wider-aspect than window)
                cw = r_config.width;
                ch = (int)(cw / target_aspect + 0.5f);
                if (ch > r_config.height) ch = r_config.height;
                if (ch < 1)               ch = 1;
            } else {
                cw = r_config.width;
                ch = r_config.height;
            }

            int cx = (r_config.width  - cw) / 2;
            int cy = (r_config.height - ch) / 2;

            scr_present.x = cx;
            scr_present.y = cy;
            scr_present.width  = cw;
            scr_present.height = ch;
            scr_present.aspect_w = mode.width;
            scr_present.aspect_h = mode.height;
            scr_present.active = (cw < r_config.width || ch < r_config.height);
        }
    }

    // If content rect dimensions changed, force UI/console to relayout so
    // menus stay inside the visible content area.
    if (scr_present.width != prev_w || scr_present.height != prev_h ||
        scr_present.active != prev_active) {
        UI_ModeChanged();
        Con_CheckResize();
        scr.hud_scale = R_ClampScale(scr_scale);
    }
}

// =========================================================================
// Q2PRO-X OLED protection
//
// Two independent features, sharing a master switch (vid_oled_enable):
//
// 1. Bar protection — when pillarbox aspect-fit is active, the unused bars
//    outside scr_present are animated (fade / random fade / breathe) instead
//    of sitting as a static solid black block that could burn an OLED.
//    Eligibility: master && bar_protection && desktop_fullscreen &&
//    fit==aspect && scr_present.active && cls.active==ACTIVATED.
//
// 2. Idle full-screen dim — after user inactivity, a full-window black
//    overlay pulses visible/black/visible. Gets restored smoothly on real
//    user input (keyboard, mouse button, wheel, motion). Independent from
//    pillarbox; works in any mode. Eligibility: master && idle_protection
//    && cls.active==ACTIVATED.
//
// Implementation principle: purely additive 2D draw passes. No gamma/
// brightness tricks, no backend-specific code, no extra GPU sync, no
// impact on command/packet cadence or input latency. If the feature is
// disabled, the hot path is just a couple of branch checks.
// =========================================================================

typedef enum {
    OLED_BAR_INACTIVE = 0,
    OLED_BAR_INITIAL_DELAY,
    OLED_BAR_ACTIVE,
    OLED_BAR_REST,
} oled_bar_phase_t;

typedef enum {
    OLED_IDLE_INACTIVE = 0,
    OLED_IDLE_WAITING,
    OLED_IDLE_PULSING_DOWN,   // overlay alpha 0 -> 1
    OLED_IDLE_HOLD_DARK,      // overlay alpha locked at 1 (hold-at-max dwell)
    OLED_IDLE_PULSING_UP,     // overlay alpha 1 -> 0
    OLED_IDLE_RESTORING,      // fading overlay back to 0 after user activity
} oled_idle_phase_t;

#define OLED_RANDOM_SEG_MS      8000u   // random-fade segment length

static struct {
    // bar state
    oled_bar_phase_t bar_phase;
    unsigned         bar_phase_start;       // cls.realtime when phase started
    bool             was_eligible;          // for eligibility-loss reset

    // random-fade segment tracking
    unsigned         bar_random_seg_start;
    color_t          bar_random_from;
    color_t          bar_random_to;
    bool             bar_random_initialized;

    // idle state
    oled_idle_phase_t idle_phase;
    unsigned          idle_phase_start;
    float             idle_phase_start_alpha;
    float             idle_alpha;           // current overlay alpha, [0..1]

    unsigned          last_user_activity;   // cls.realtime of last real input

    // Follow-up 1: cursor-suppression flag for idle dim (true only while
    // the idle state machine is actively pulsing). Polled by the Win32
    // backend to hide the system cursor and by ui.c to skip the custom
    // fullscreen menu cursor.
    bool              cursor_suppressed;

    // Follow-up 1: UI alpha-protection runtime state.
    float             ui_alpha;             // current UI alpha multiplier [0..1]
} oled;

// --- cheap scalar helpers -------------------------------------------------

static float oled_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static color_t oled_lerp_color(color_t a, color_t b, float t)
{
    color_t out;
    t = oled_clampf(t, 0.0f, 1.0f);
    out.u8[0] = (byte)(a.u8[0] + (b.u8[0] - a.u8[0]) * t);
    out.u8[1] = (byte)(a.u8[1] + (b.u8[1] - a.u8[1]) * t);
    out.u8[2] = (byte)(a.u8[2] + (b.u8[2] - a.u8[2]) * t);
    out.u8[3] = 255;
    return out;
}

static color_t oled_parse_color_or(cvar_t *var, color_t fallback)
{
    color_t c;
    if (var && SCR_ParseColor(var->string, &c))
        return c;
    return fallback;
}

// --- user activity --------------------------------------------------------

void SCR_NotifyUserActivity(void)
{
    oled.last_user_activity = cls.realtime;

    // Follow-up review fix: clear the cursor-suppression flag immediately so
    // Win_PumpEvents (which polls SCR_OledCursorSuppressed() at the end of
    // the same pump, AFTER dispatching the message that brought us here)
    // sees the new value and calls Win_ApplyCursorVisibility() on the same
    // frame. The idle state machine still transitions PULSING_* → RESTORING
    // in the next SCR_OledUpdateIdleState() call and will re-derive
    // cursor_suppressed from the phase (stays false in RESTORING). Without
    // this line, the Win32 system cursor re-appears one pump later than
    // promised — the custom menu cursor is unaffected either way because
    // it is drawn after SCR_OledUpdateIdleState() runs.
    oled.cursor_suppressed = false;
}

// --- bar state ------------------------------------------------------------

// Reason-aware eligibility for bar animation. Returns NULL when the
// bar subfeature is actually animating, or a human-readable reason
// describing why not. `oled_bar_eligible()` is a trivial wrapper on top.
// Having a single source of truth means `vid_oled_info` and the hot
// path can never disagree about eligibility.
//
// Bar animation is inherently tied to Q2PRO-X owning app-side pillarbox
// bars (i.e. `vid_desktop_fullscreen 1` with `vid_desktop_fullscreen_fit
// aspect` and a content aspect smaller than the window). In any other
// mode, including exclusive fullscreen, there is no app-owned rectangle
// outside the content rect to animate, so the subfeature reports
// unavailable — idle dim and UI alpha protection continue to work
// independently in those modes.
static const char *oled_bar_unavailable_reason(void)
{
    cvar_t *dfs     = Cvar_FindVar("vid_desktop_fullscreen");
    cvar_t *dfs_fit = Cvar_FindVar("vid_desktop_fullscreen_fit");

    if (!vid_oled_enable || !vid_oled_enable->integer)
        return "master disabled (vid_oled_enable 0)";
    if (!vid_oled_bar_protection || !vid_oled_bar_protection->integer)
        return "bar protection disabled (vid_oled_bar_protection 0)";
    if (!dfs || !dfs->integer)
        return "no app-owned presentation bars (requires vid_desktop_fullscreen 1)";
    if (!dfs_fit || !dfs_fit->integer)
        return "no app-owned presentation bars (requires vid_desktop_fullscreen_fit 1)";
    if (!scr_present.active)
        return "no app-owned presentation bars (content rect fills the window)";
    if (cls.active != ACT_ACTIVATED)
        return "window not active";
    return NULL;
}

static bool oled_bar_eligible(void)
{
    return oled_bar_unavailable_reason() == NULL;
}

static void SCR_OledResetBarState(void)
{
    oled.bar_phase = OLED_BAR_INACTIVE;
    oled.bar_phase_start = 0;
    oled.bar_random_initialized = false;
}

static unsigned oled_phase_duration_ms(oled_bar_phase_t phase)
{
    switch (phase) {
    case OLED_BAR_INITIAL_DELAY: {
        // Round 3 follow-up: seconds-granularity so the user can test
        // quickly. Minimum 10 s. Maximum intentionally not clamped here
        // — the menu exposes a sane upper bound (~2 hours).
        int seconds = vid_oled_bar_delay_sec ? vid_oled_bar_delay_sec->integer : 600;
        if (seconds < 10) seconds = 10;
        return (unsigned)seconds * 1000u;
    }
    case OLED_BAR_ACTIVE: {
        int minutes = vid_oled_bar_active_min ? vid_oled_bar_active_min->integer : 2;
        if (minutes < 1) minutes = 1;
        return (unsigned)minutes * 60u * 1000u;
    }
    case OLED_BAR_REST: {
        int minutes = vid_oled_bar_interval_min ? vid_oled_bar_interval_min->integer : 20;
        if (minutes < 1) minutes = 1;
        return (unsigned)minutes * 60u * 1000u;
    }
    default:
        return 0;
    }
}

static void SCR_OledUpdateBarState(unsigned now)
{
    bool eligible = oled_bar_eligible();

    // Edge: eligibility lost → hard reset the cycle.
    if (oled.was_eligible && !eligible) {
        SCR_OledResetBarState();
    }

    // Edge: eligibility gained → start initial delay.
    if (!oled.was_eligible && eligible) {
        oled.bar_phase = OLED_BAR_INITIAL_DELAY;
        oled.bar_phase_start = now;
        oled.bar_random_initialized = false;
    }

    oled.was_eligible = eligible;

    if (!eligible) {
        oled.bar_phase = OLED_BAR_INACTIVE;
        return;
    }

    // Time-based phase advance.
    while (oled.bar_phase != OLED_BAR_INACTIVE) {
        unsigned dur = oled_phase_duration_ms(oled.bar_phase);
        if (dur == 0)
            break;
        if (now - oled.bar_phase_start < dur)
            break;
        // advance
        oled.bar_phase_start += dur;
        switch (oled.bar_phase) {
        case OLED_BAR_INITIAL_DELAY:
            oled.bar_phase = OLED_BAR_ACTIVE;
            oled.bar_random_initialized = false;
            break;
        case OLED_BAR_ACTIVE:
            oled.bar_phase = OLED_BAR_REST;
            break;
        case OLED_BAR_REST:
            oled.bar_phase = OLED_BAR_ACTIVE;
            oled.bar_random_initialized = false;
            break;
        default:
            break;
        }
    }
}

static color_t SCR_OledComputeBarColor(unsigned now)
{
    color_t black = { .u32 = U32_BLACK };
    color_t a = oled_parse_color_or(vid_oled_bar_color_a, black);
    color_t b_default = { .u8 = { 0x14, 0x14, 0x14, 255 } };
    color_t b = oled_parse_color_or(vid_oled_bar_color_b, b_default);

    // Outside of the active phase, bars are plain black (acts as current
    // behavior for initial delay / rest).
    if (oled.bar_phase != OLED_BAR_ACTIVE)
        return black;

    unsigned dur = oled_phase_duration_ms(OLED_BAR_ACTIVE);
    if (dur == 0) return black;

    unsigned elapsed = now - oled.bar_phase_start;
    if (elapsed > dur) elapsed = dur;
    float t = (float)elapsed / (float)dur;     // 0..1 over the whole active phase

    int preset = vid_oled_bar_preset ? vid_oled_bar_preset->integer : 0;
    switch (preset) {
    case 0: {
        // fade: one full A -> B -> A ping-pong
        float s = (t < 0.5f) ? (t * 2.0f) : (2.0f - t * 2.0f);
        return oled_lerp_color(a, b, s);
    }
    case 1: {
        // random fade: segment-based slow drift between colors in [A..B]
        if (!oled.bar_random_initialized ||
            now - oled.bar_random_seg_start >= OLED_RANDOM_SEG_MS) {
            oled.bar_random_from = oled.bar_random_initialized
                ? oled.bar_random_to : a;
            float r = (float)(Q_rand() & 0xFFFF) / 65535.0f;
            oled.bar_random_to = oled_lerp_color(a, b, r);
            oled.bar_random_seg_start = now;
            oled.bar_random_initialized = true;
        }
        unsigned seg = now - oled.bar_random_seg_start;
        float st = (float)seg / (float)OLED_RANDOM_SEG_MS;
        if (st > 1.0f) st = 1.0f;
        return oled_lerp_color(oled.bar_random_from, oled.bar_random_to, st);
    }
    case 2:
    default: {
        // breathe: eased sinusoidal A -> B -> A
        // cos goes 1..-1..1 over t=0..1, map to 0..1..0
        float s = 0.5f - 0.5f * cosf(t * 2.0f * M_PIf);
        return oled_lerp_color(a, b, s);
    }
    }
}

// --- idle full-screen dim state ------------------------------------------

// Reason-aware eligibility for the idle full-screen dim pulse. This
// subfeature works in every display mode — windowed, exclusive
// fullscreen, and desktop fullscreen — because the overlay is a
// full-window R_DrawFill32 quad drawn after the presentation rect has
// been reset to physical (0,0,0,0). There is intentionally no
// dependency on `vid_desktop_fullscreen` or `scr_present.active` here.
static const char *oled_idle_unavailable_reason(void)
{
    if (!vid_oled_enable || !vid_oled_enable->integer)
        return "master disabled (vid_oled_enable 0)";
    if (!vid_oled_idle_protection || !vid_oled_idle_protection->integer)
        return "idle protection disabled (vid_oled_idle_protection 0)";
    if (cls.active != ACT_ACTIVATED)
        return "window not active";
    return NULL;
}

static bool oled_idle_eligible(void)
{
    return oled_idle_unavailable_reason() == NULL;
}

static void SCR_OledResetIdleState(void)
{
    // Round 4d: if we're tearing down the idle state machine while in
    // HOLD_DARK (feature disabled, window deactivated, scope lost),
    // also wake the monitor so the user is never stranded looking at
    // a dark panel with no in-flight state machine to drive the wake.
    // Cheap: a single PostMessage that the OS dedups if the monitor
    // is already awake.
    if (oled.idle_phase == OLED_IDLE_HOLD_DARK &&
        vid && vid->set_monitor_power) {
        vid->set_monitor_power(true);
    }

    oled.idle_phase = OLED_IDLE_INACTIVE;
    oled.idle_phase_start = 0;
    oled.idle_phase_start_alpha = 0.0f;
    oled.idle_alpha = 0.0f;
    // Follow-up 1: losing idle eligibility also hides the cursor suppression
    // immediately — user is already away / window is minimized / feature off,
    // so there is no reason to keep the mouse invisible.
    oled.cursor_suppressed = false;
}

static void oled_idle_start_phase(oled_idle_phase_t ph, unsigned now)
{
    // Round 4d: DPMS hook on HOLD_DARK boundaries. When the user has
    // enabled vid_oled_idle_monitor_off, we physically put the display
    // into standby at HOLD_DARK entry and wake it on HOLD_DARK exit.
    // This is the only mechanism that guarantees zero panel emission
    // on OLED monitors, since any non-zero framebuffer → display-signal
    // pipeline (black stabilizer, game mode, gamma LUT) can lift
    // literal zero above off-pixel level.
    //
    // Entry:  any phase  != HOLD_DARK → HOLD_DARK  → DPMS off
    // Exit:   HOLD_DARK  → any phase  != HOLD_DARK → DPMS on
    //
    // Restore pathing: user activity while in HOLD_DARK sets
    // last_user_activity > idle_phase_start; the next state-machine
    // tick transitions HOLD_DARK → RESTORING via this function, which
    // then posts a DPMS-on message. Windows processes the wake on the
    // next message loop iteration and the user sees the fade-in begin.
    if (vid && vid->set_monitor_power &&
        vid_oled_idle_monitor_off && vid_oled_idle_monitor_off->integer) {
        bool was_hold = (oled.idle_phase == OLED_IDLE_HOLD_DARK);
        bool will_hold = (ph == OLED_IDLE_HOLD_DARK);
        if (was_hold && !will_hold) {
            vid->set_monitor_power(true);       // wake
        } else if (!was_hold && will_hold) {
            vid->set_monitor_power(false);      // standby
        }
    }

    oled.idle_phase = ph;
    oled.idle_phase_start = now;
    oled.idle_phase_start_alpha = oled.idle_alpha;
}

static void SCR_OledUpdateIdleState(unsigned now)
{
    if (!oled_idle_eligible()) {
        // Feature off or window not activated — kill any pending overlay.
        SCR_OledResetIdleState();
        return;
    }

    // Detect user activity that happened since the last update tick.
    // If we are not in the pulse cycle yet, activity simply keeps us in
    // WAITING. If we ARE in the cycle, activity transitions us to
    // RESTORING so the overlay fades out smoothly instead of snapping.
    unsigned idle_ms = now - oled.last_user_activity;

    switch (oled.idle_phase) {
    case OLED_IDLE_INACTIVE:
        oled.idle_alpha = 0.0f;
        oled_idle_start_phase(OLED_IDLE_WAITING, now);
        break;

    case OLED_IDLE_WAITING: {
        // Round 3 follow-up: seconds-granularity idle delay. Minimum 20 s
        // so quick testing is possible; default (from Cvar_Get) is 600 s.
        int delay_sec = vid_oled_idle_delay_sec ? vid_oled_idle_delay_sec->integer : 600;
        if (delay_sec < 20) delay_sec = 20;
        unsigned delay_ms = (unsigned)delay_sec * 1000u;
        if (idle_ms >= delay_ms) {
            oled_idle_start_phase(OLED_IDLE_PULSING_DOWN, now);
        }
        oled.idle_alpha = 0.0f;
        break;
    }

    case OLED_IDLE_PULSING_DOWN:
    case OLED_IDLE_PULSING_UP: {
        // Any fresh user activity since we entered this phase → restore.
        if (oled.last_user_activity > oled.idle_phase_start) {
            oled_idle_start_phase(OLED_IDLE_RESTORING, now);
            break;
        }
        int fade_sec = vid_oled_idle_fade_sec ? vid_oled_idle_fade_sec->integer : 30;
        if (fade_sec < 5) fade_sec = 5;
        unsigned fade_ms = (unsigned)fade_sec * 1000u;
        unsigned elapsed = now - oled.idle_phase_start;

        float t = (fade_ms > 0) ? ((float)elapsed / (float)fade_ms) : 1.0f;
        if (t >= 1.0f) {
            // advance to the opposite pulse phase
            if (oled.idle_phase == OLED_IDLE_PULSING_DOWN) {
                // Round 4b: instead of snapping straight from max-down to
                // max-up (1-frame peak), hold at full dim for
                // vid_oled_idle_hold_sec so the viewer actually perceives
                // the screen as stationary pure black. When hold is 0 we
                // skip the phase entirely — behavior is then identical to
                // the pre-Round-4b triangular waveform.
                oled.idle_alpha = 1.0f;
                float hold_sec = vid_oled_idle_hold_sec ? vid_oled_idle_hold_sec->value : 3.0f;
                if (hold_sec < 0.0f) hold_sec = 0.0f;
                if (hold_sec > 0.0f) {
                    oled_idle_start_phase(OLED_IDLE_HOLD_DARK, now);
                } else {
                    oled_idle_start_phase(OLED_IDLE_PULSING_UP, now);
                }
            } else {
                oled.idle_alpha = 0.0f;
                oled_idle_start_phase(OLED_IDLE_PULSING_DOWN, now);
            }
        } else {
            if (oled.idle_phase == OLED_IDLE_PULSING_DOWN)
                oled.idle_alpha = oled.idle_phase_start_alpha +
                                  (1.0f - oled.idle_phase_start_alpha) * t;
            else
                oled.idle_alpha = oled.idle_phase_start_alpha * (1.0f - t);
        }
        break;
    }

    case OLED_IDLE_HOLD_DARK: {
        // Any fresh user activity since we entered this phase → restore
        // from 1.0 down to 0 over restore_sec. Same handoff as PULSING_*.
        if (oled.last_user_activity > oled.idle_phase_start) {
            oled_idle_start_phase(OLED_IDLE_RESTORING, now);
            break;
        }
        // Lock alpha at full dim for the whole hold window. The overlay
        // is pure black at alpha == 1.0 (R_DrawFill32 with
        // MakeColor(0,0,0,255) blends to dst * 0 + (0,0,0) * 1, i.e.
        // exactly zero output — visually identical to the monitor's
        // driver-owned pillarbox bars in exclusive fullscreen).
        oled.idle_alpha = 1.0f;

        // Round 4d: when the DPMS mode is active, the monitor is in
        // hardware standby (engaged at HOLD_DARK entry via the
        // oled_idle_start_phase hook). Cycling between pulse phases
        // while the panel is physically off is pointless and actively
        // harmful — each HOLD→PULSING_UP transition posts a DPMS wake
        // so the user's monitor flashes on for a fade-up that nobody
        // is watching (the user is AFK, which is exactly why we're in
        // the dim pulse in the first place), then flashes off again a
        // minute later. Instead, stay in HOLD_DARK indefinitely until
        // user activity triggers the RESTORING transition; the wake
        // happens naturally when the user comes back. vid_oled_idle_
        // hold_sec is ignored in this path.
        if (vid_oled_idle_monitor_off && vid_oled_idle_monitor_off->integer) {
            break;
        }

        float hold_sec = vid_oled_idle_hold_sec ? vid_oled_idle_hold_sec->value : 3.0f;
        if (hold_sec < 0.0f) hold_sec = 0.0f;
        unsigned hold_ms = (unsigned)(hold_sec * 1000.0f + 0.5f);
        unsigned elapsed = now - oled.idle_phase_start;
        if (elapsed >= hold_ms) {
            oled_idle_start_phase(OLED_IDLE_PULSING_UP, now);
        }
        break;
    }

    case OLED_IDLE_RESTORING: {
        float restore_sec = vid_oled_idle_restore_sec
            ? vid_oled_idle_restore_sec->value : 1.0f;
        if (restore_sec < 0.1f) restore_sec = 0.1f;
        unsigned restore_ms = (unsigned)(restore_sec * 1000.0f);
        unsigned elapsed = now - oled.idle_phase_start;
        float t = (restore_ms > 0) ? ((float)elapsed / (float)restore_ms) : 1.0f;
        if (t >= 1.0f) {
            oled.idle_alpha = 0.0f;
            // Completed fade-out → wait for next idle window.
            oled_idle_start_phase(OLED_IDLE_WAITING, now);
        } else {
            oled.idle_alpha = oled.idle_phase_start_alpha * (1.0f - t);
        }
        break;
    }
    }

    // Follow-up 1: cursor is suppressed only while the dim is actively
    // pulsing. RESTORING, WAITING and INACTIVE all show the cursor. The
    // important property is that as soon as the state machine leaves the
    // pulsing phases (because real user activity was detected above and
    // transitioned us to RESTORING), the cursor becomes visible on the
    // same frame — the user does NOT have to wait for the restore fade.
    oled.cursor_suppressed = (oled.idle_phase == OLED_IDLE_PULSING_DOWN ||
                              oled.idle_phase == OLED_IDLE_HOLD_DARK ||
                              oled.idle_phase == OLED_IDLE_PULSING_UP);
}

// --- OLED UI-protection state (follow-up 1) -------------------------------

// Reason-aware eligibility for UI alpha protection. Like idle dim,
// this subfeature is mode-agnostic — it modulates the alpha multiplier
// that protected draw HUD items, laghax HUD, modern server browser and
// related paths sample through `SCR_OledGetUiAlpha()`. There is
// intentionally no dependency on `vid_desktop_fullscreen` or
// `scr_present.active` here.
static const char *oled_ui_unavailable_reason(void)
{
    if (!vid_oled_enable || !vid_oled_enable->integer)
        return "master disabled (vid_oled_enable 0)";
    if (!vid_oled_ui_protection || !vid_oled_ui_protection->integer)
        return "ui protection disabled (vid_oled_ui_protection 0)";
    if (cls.active != ACT_ACTIVATED)
        return "window not active";
    return NULL;
}

static bool oled_ui_eligible(void)
{
    return oled_ui_unavailable_reason() == NULL;
}

// Compute a soft sinusoidal UI alpha between min_alpha and max_alpha that
// repeats every vid_oled_ui_cycle_sec. Returns 1.0 when the subfeature is
// off so the multiplier is a pure passthrough. Called once per frame from
// SCR_OledUpdateIdleState's caller via SCR_OledUpdateUiState().
static void SCR_OledUpdateUiState(unsigned now)
{
    if (!oled_ui_eligible()) {
        oled.ui_alpha = 1.0f;
        return;
    }

    float mn = vid_oled_ui_min_alpha ? vid_oled_ui_min_alpha->value : 0.35f;
    float mx = vid_oled_ui_max_alpha ? vid_oled_ui_max_alpha->value : 1.0f;
    // Round 3 follow-up: allow the min alpha floor to reach 0.0 so the
    // user can make the protected overlays fully fade out at the bottom
    // of the cycle. The max is still kept positive (>=0.05) because an
    // overlay that never becomes visible is never useful.
    if (mn < 0.0f)  mn = 0.0f;
    if (mn > 1.0f)  mn = 1.0f;
    if (mx < 0.05f) mx = 0.05f;
    if (mx > 1.0f)  mx = 1.0f;
    // Tolerate the user entering min/max in reverse order by swapping.
    if (mn > mx) { float t = mn; mn = mx; mx = t; }

    int cycle_sec = vid_oled_ui_cycle_sec ? vid_oled_ui_cycle_sec->integer : 60;
    if (cycle_sec < 5)   cycle_sec = 5;
    if (cycle_sec > 600) cycle_sec = 600;
    unsigned cycle_ms = (unsigned)cycle_sec * 1000u;

    // t in [0..1) over the whole cycle; s is an eased 0 → 1 → 0 curve.
    float t = (float)(now % cycle_ms) / (float)cycle_ms;
    float s = 0.5f - 0.5f * cosf(t * 2.0f * M_PIf);
    oled.ui_alpha = mn + (mx - mn) * s;
}

// Runtime alpha multiplier for `draw ...` HUD items, the laghax HUD, and
// the modern server browser. Returns 1.0 when the subfeature is disabled
// so the caller path is a pure passthrough. Callers multiply existing
// alpha by this to apply the soft breathing scale without rewriting
// `scr_alpha` or any user cvar. Public — also declared in scr_oled.h.
float SCR_OledGetUiAlpha(void)
{
    if (!oled_ui_eligible())
        return 1.0f;
    return oled.ui_alpha;
}

// --- public queries for other modules -----------------------------------

bool SCR_OledCursorSuppressed(void)
{
    return oled.cursor_suppressed;
}

// Round 4c: true while the idle dim state machine is actively darkening
// the framebuffer. The refresh layer polls this each frame and, when it
// returns true, skips all post-processing composite passes (bloom,
// grading, sharpen, waterwarp) and the polyblend/damage-vignette fill.
// Excludes RESTORING and WAITING/INACTIVE so user-facing visuals are
// completely restored the instant activity transitions the state
// machine out of the dim phases.
bool SCR_OledIsIdleDimActive(void)
{
    return oled.idle_phase == OLED_IDLE_PULSING_DOWN ||
           oled.idle_phase == OLED_IDLE_HOLD_DARK ||
           oled.idle_phase == OLED_IDLE_PULSING_UP;
}

// --- drawing --------------------------------------------------------------

// Draw the four regions outside the content rect. When bar protection is
// not in its active phase (or not eligible at all), they are solid black —
// matching the previous SCR_DrawBlackBars behavior. In active phase they
// are filled with the current preset color.
// Caller must have reset the presentation rect so coordinates are in
// window-physical pixels.
static void SCR_DrawPresentationBars(void)
{
    if (!scr_present.active)
        return;

    int W = r_config.width;
    int H = r_config.height;
    int cx = scr_present.x;
    int cy = scr_present.y;
    int cw = scr_present.width;
    int ch = scr_present.height;

    uint32_t color;
    if (oled.bar_phase == OLED_BAR_ACTIVE) {
        color_t c = SCR_OledComputeBarColor(cls.realtime);
        color = c.u32;
    } else {
        color = U32_BLACK;
    }

    // left bar
    if (cx > 0)
        R_DrawFill32(0, 0, cx, H, color);
    // right bar
    if (cx + cw < W)
        R_DrawFill32(cx + cw, 0, W - (cx + cw), H, color);
    // top bar
    if (cy > 0)
        R_DrawFill32(cx, 0, cw, cy, color);
    // bottom bar
    if (cy + ch < H)
        R_DrawFill32(cx, cy + ch, cw, H - (cy + ch), color);
}

// Full-window black overlay with alpha from the idle state machine.
// Drawn as the LAST 2D pass of the frame so it visually dims everything
// (world, HUD, UI, console, server browser, loading plaque, bars).
// Caller must have reset the presentation rect to full-window coordinates.
static void SCR_DrawIdleDimOverlay(void)
{
    if (oled.idle_alpha <= 0.001f)
        return;

    // Round 4c: at full dim, issue a hardware GL clear of the whole
    // framebuffer to literal zero. This bypasses every shader, blend
    // mode, colour grading pass, sharpen, bloom composite, fog shader,
    // polyblend, damage vignette, and any other per-pixel effect that
    // could lift "black" above zero emission. Guarantees the content
    // rect matches the physical pure-black of exclusive-fullscreen
    // driver pillarbox bars on OLED displays, and is byte-identical
    // across display modes (exclusive fullscreen, desktop fullscreen,
    // windowed) because it is a raw framebuffer clear.
    if (oled.idle_alpha >= 0.999f) {
        R_ClearFramebufferBlack();
        return;
    }

    int a = (int)(oled.idle_alpha * 255.0f + 0.5f);
    if (a <= 0) return;
    if (a > 255) a = 255;

    R_DrawFill32(0, 0, r_config.width, r_config.height,
                 MakeColor(0, 0, 0, a));
}

static bool SCR_ShaderPrewarmRepaintActive(void)
{
    extern bool R_ShaderPrewarmGetProgress(int *cur, int *total, const char **label);
    extern bool R_ShaderPrewarmProgressEnabled(void);

    if (!R_ShaderPrewarmProgressEnabled())
        return false;

    int cur = 0, total = 0;
    return R_ShaderPrewarmGetProgress(&cur, &total, NULL) && total > 0;
}

static void SCR_DrawShaderPrewarmLoadingFrame(void)
{
    R_BeginFrame();
    R_ClearFramebufferBlack();

    SCR_UpdatePresentationRect();

    R_SetPresentationRect(0, 0, 0, 0);
    SCR_DrawPresentationBars();

    R_SetPresentationRect(scr_present.x, scr_present.y,
                          scr_present.width, scr_present.height);

    scr.draw_loading = true;
    SCR_DrawLoading();
    SCR_DrawShaderPrewarmProgress();

    R_SetPresentationRect(0, 0, 0, 0);
    R_EndFrame();
}

// --- vid_oled_info --------------------------------------------------------

static const char *oled_bar_phase_name(oled_bar_phase_t p)
{
    switch (p) {
    case OLED_BAR_INACTIVE:      return "inactive";
    case OLED_BAR_INITIAL_DELAY: return "initial delay";
    case OLED_BAR_ACTIVE:        return "active";
    case OLED_BAR_REST:          return "rest";
    }
    return "?";
}

static const char *oled_idle_phase_name(oled_idle_phase_t p)
{
    switch (p) {
    case OLED_IDLE_INACTIVE:     return "inactive";
    case OLED_IDLE_WAITING:      return "waiting";
    case OLED_IDLE_PULSING_DOWN: return "pulsing down";
    case OLED_IDLE_HOLD_DARK:    return "hold dark";
    case OLED_IDLE_PULSING_UP:   return "pulsing up";
    case OLED_IDLE_RESTORING:    return "restoring";
    }
    return "?";
}

static void SCR_OledInfo_f(void)
{
    color_t c = SCR_OledComputeBarColor(cls.realtime);
    unsigned idle_ms = cls.realtime - oled.last_user_activity;
    unsigned bar_elapsed = cls.realtime - oled.bar_phase_start;
    unsigned idle_phase_elapsed = cls.realtime - oled.idle_phase_start;
    unsigned bar_phase_dur = oled_phase_duration_ms(oled.bar_phase);

    const char *bar_reason  = oled_bar_unavailable_reason();
    const char *idle_reason = oled_idle_unavailable_reason();
    const char *ui_reason   = oled_ui_unavailable_reason();

    Com_Printf("OLED protection:\n");
    Com_Printf("  master:         %s\n",
               (vid_oled_enable && vid_oled_enable->integer) ? "on" : "off");

    Com_Printf("  ---- bars ----\n");
    Com_Printf("  scope:          only when Q2PRO-X owns aspect-fit presentation bars\n");
    Com_Printf("                  (vid_desktop_fullscreen 1 + vid_desktop_fullscreen_fit 1,\n");
    Com_Printf("                   with the content aspect smaller than the window)\n");
    Com_Printf("  bar protection: %s\n",
               (vid_oled_bar_protection && vid_oled_bar_protection->integer) ? "on" : "off");
    if (bar_reason == NULL) {
        Com_Printf("  bar eligible:   yes\n");
    } else {
        Com_Printf("  bar eligible:   no — %s\n", bar_reason);
    }
    Com_Printf("  bar phase:      %s\n", oled_bar_phase_name(oled.bar_phase));
    if (oled.bar_phase != OLED_BAR_INACTIVE) {
        if (bar_phase_dur > 0) {
            Com_Printf("  bar phase age:  %u.%03u / %u.%03u s\n",
                       bar_elapsed / 1000, bar_elapsed % 1000,
                       bar_phase_dur / 1000, bar_phase_dur % 1000);
        } else {
            Com_Printf("  bar phase age:  %u.%03u s\n",
                       bar_elapsed / 1000, bar_elapsed % 1000);
        }
    }
    Com_Printf("  bar color:      #%02x%02x%02x\n", c.u8[0], c.u8[1], c.u8[2]);

    Com_Printf("  ---- idle ----\n");
    Com_Printf("  scope:          any display mode (windowed, exclusive fullscreen,\n");
    Com_Printf("                   desktop fullscreen)\n");
    Com_Printf("  idle protect:   %s\n",
               (vid_oled_idle_protection && vid_oled_idle_protection->integer) ? "on" : "off");
    if (idle_reason == NULL) {
        Com_Printf("  idle eligible:  yes\n");
    } else {
        Com_Printf("  idle eligible:  no — %s\n", idle_reason);
    }
    Com_Printf("  idle phase:     %s\n", oled_idle_phase_name(oled.idle_phase));
    Com_Printf("  idle phase age: %u.%03u s\n",
               idle_phase_elapsed / 1000, idle_phase_elapsed % 1000);
    Com_Printf("  idle since:     %u.%03u s\n", idle_ms / 1000, idle_ms % 1000);
    Com_Printf("  idle alpha:     %.3f\n", oled.idle_alpha);
    Com_Printf("  cursor suppr.:  %s\n", oled.cursor_suppressed ? "yes" : "no");

    Com_Printf("  ---- ui alpha ----\n");
    Com_Printf("  scope:          any display mode (windowed, exclusive fullscreen,\n");
    Com_Printf("                   desktop fullscreen)\n");
    Com_Printf("  ui protect:     %s\n",
               (vid_oled_ui_protection && vid_oled_ui_protection->integer) ? "on" : "off");
    if (ui_reason == NULL) {
        Com_Printf("  ui eligible:    yes\n");
    } else {
        Com_Printf("  ui eligible:    no — %s\n", ui_reason);
    }
    Com_Printf("  ui alpha:       %.3f\n", oled.ui_alpha);
    Com_Printf("  ui cycle:       %d s\n",
               vid_oled_ui_cycle_sec ? vid_oled_ui_cycle_sec->integer : 60);

    Com_Printf("  ---- timing ----\n");
    Com_Printf("  last activity:  realtime=%u\n", oled.last_user_activity);
    Com_Printf("  now:            realtime=%u\n", cls.realtime);
}

static void SCR_DrawActive(void)
{
    /* An opaque fullscreen menu may skip the frame underneath it, but the
     * startup Intro is a separate presentation layer and still needs this
     * frame path to establish its deterministic 2D baseline.  Do not derive
     * Intro visibility from cl_menu_alpha; once the Intro is inactive the
     * original opaque-menu fast path applies unchanged. */
    if (!UI_IsTransparent() && !CL_StartupIntro_IsActive())
        return;

    // draw black background if not active (covers content rect — bars
    // outside the content rect are drawn separately by SCR_DrawBlackBars)
    if (cls.state < ca_active) {
        R_DrawFill8(0, 0, scr_present.width, scr_present.height, 0);
        return;
    }

    if (cls.state == ca_cinematic) {
        SCR_DrawCinematic();
        return;
    }

    // HUD layout space starts as the presentation rect (not the full window)
    scr.hud_height = scr_present.height;
    scr.hud_width  = scr_present.width;

    AH_BeginDraw();
    SCR_DrawDemo();

    SCR_CalcVrect();

    // clear any dirty part of the background
    SCR_TileClear();

    // draw 3D game view
    V_RenderView();
    SCR_DrawZoomBlur();

    // draw all 2D elements
    SCR_Draw2D();
}

static bool SCR_SkipWglTrueHDRNoMapIdleFrame(void)
{
    static bool     in_guarded_mode;
    static unsigned last_present_ms;
    static unsigned boot_present_count;
    static unsigned last_activity_seen;
    static unsigned activity_burst_until;

    bool truehdr_wgl = IMG_TrueHDRActive()
                    && !Q_stricmp(Cvar_VariableString("vid_driver"), "win32wgl");

    if (truehdr_wgl && cls.state > ca_disconnected && cls.state < ca_active)
        return true;

    bool guarded = truehdr_wgl && cls.state == ca_disconnected;

    /* The idle heartbeat is deliberately 10 Hz, but the startup Intro and the
     * two opt-in persistent main-logo masters are animated presentation.  Let
     * the ordinary disconnected 60 Hz loop render them; exact modern-main
     * eligibility keeps every other no-map screen on the conservative guard. */
    if (guarded && (CL_StartupIntro_IsActive() ||
                    UI_Q2PROXMenuLogoEffectsActive() ||
                    (MenuColors_VersionAnimated() && (Key_GetDest() & (KEY_MENU | KEY_CONSOLE))))) {
        in_guarded_mode = false;
        last_present_ms = 0;
        boot_present_count = 0;
        last_activity_seen = 0;
        activity_burst_until = 0;
        return false;
    }

    if (!guarded) {
        in_guarded_mode = false;
        last_present_ms = 0;
        boot_present_count = 0;
        last_activity_seen = 0;
        activity_burst_until = 0;
        return false;
    }

    unsigned now = cls.realtime;
    if (!in_guarded_mode) {
        in_guarded_mode = true;
        last_present_ms = 0;
        boot_present_count = 0;
        last_activity_seen = oled.last_user_activity;
        activity_burst_until = now + 500;
    }

    if (oled.last_user_activity && oled.last_user_activity != last_activity_seen) {
        last_activity_seen = oled.last_user_activity;
        activity_burst_until = now + 300;
    }

    /* Present a handful of startup frames so the menu/console becomes visible,
     * then keep a low-rate heartbeat.  Native WGL FP16 true-HDR is unstable
     * in the mapless 2D-only menu if we either hammer the compositor at the
     * normal frame rate or stop presenting entirely while a desktop-HDR
     * borderless window owns the screen.  Active world/demo rendering is not
     * throttled by this guard. */
    bool allow = false;
    if (boot_present_count < 8) {
        allow = last_present_ms == 0 || now - last_present_ms >= 33;
    } else if (now < activity_burst_until) {
        allow = last_present_ms == 0 || now - last_present_ms >= 50;
    } else {
        allow = last_present_ms == 0 || now - last_present_ms >= 100;
    }

    if (allow) {
        last_present_ms = now;
        boot_present_count++;
        return false;
    }

    return true;
}

//=======================================================

/*
==================
SCR_UpdateScreen

This is called every frame, and can also be called explicitly to flush
text to the screen.
==================
*/
void SCR_UpdateScreen(void)
{
    static int recursive;

    if (!scr.initialized) {
        return;             // not initialized yet
    }

    /* Q2PRO-X: keep the music fed while a map loads.
     *
     * The map-load fade needs a continuous stream to be heard at all.  During a
     * load the ordinary sound update runs only at each load STAGE, which
     * measured as one submission every ~200 ms - far less audio than that, so
     * the buffer ran dry between them and the fade sounded like an abrupt cut.
     * This screen update happens far more often, and pumping here costs nothing
     * when no fade is running. */
    if (S_Q2PX_MapLoadFadeActive()) {
        /* The gain first: it applies to audio already queued, so it must not
         * wait for the next decoded batch. */
        S_Q2PX_MapLoadFadeApply();
        OGG_Update();
        extern void OnlineMusic_StreamPump(void);
        OnlineMusic_StreamPump();
    }

    bool shader_prewarm_repaint = SCR_ShaderPrewarmRepaintActive();

    // if the screen is disabled (loading plaque is up), do nothing at all
    if (cls.disable_screen) {
        if (shader_prewarm_repaint) {
            scr.draw_loading = true;
        } else {
            unsigned delta = Sys_Milliseconds() - cls.disable_screen;

            if (delta < 120 * 1000) {
                return;
            }

            cls.disable_screen = 0;
            Com_Printf("Loading plaque timed out.\n");
        }
    }

    if (recursive > 1) {
        Com_Error(ERR_FATAL, "%s: recursively called", __func__);
    }

    if (!shader_prewarm_repaint && SCR_SkipWglTrueHDRNoMapIdleFrame())
        return;

    recursive++;

    if (shader_prewarm_repaint && (cls.disable_screen || cls.state < ca_active)) {
        SCR_DrawShaderPrewarmLoadingFrame();
        recursive--;
        return;
    }

    R_BeginFrame();

    /* Q2PRO-X 1.4 WGL true-HDR no-map stability:
     * when the client is sitting in the main menu / console before a map is
     * active, SCR_DrawActive may be skipped entirely by an opaque fullscreen
     * UI.  Native WGL FP16 HDR then presents a 2D-only frame on the default
     * framebuffer, unlike the active-world path that refreshes the scene FBO
     * every frame.  Keep the no-map baseline explicit and deterministic. */
    if (cls.state < ca_active)
        R_ClearFramebufferBlack();

    // Q2PRO-X: recompute aspect-preserving content rect for this frame.
    SCR_UpdatePresentationRect();

    // Q2PRO-X OLED: cheap state-machine ticks (timestamp diffs only, no
    // allocations, no expensive work). Safe to call every frame regardless
    // of whether the feature is enabled — the hot path is a branch check.
    SCR_OledUpdateBarState(cls.realtime);
    SCR_OledUpdateIdleState(cls.realtime);
    SCR_OledUpdateUiState(cls.realtime);

    // Round 4c: push the idle-dim suppression flag to the refresh layer
    // BEFORE any scene render this frame. When the idle state machine
    // is actively dimming, the refresh layer will skip the scene
    // composite (bloom/grading/sharpen/waterwarp) and the polyblend
    // fill — so whatever post-processing would otherwise have lifted
    // "black" above zero emission on OLED displays is not computed
    // into the backbuffer at all. The hardware clear in
    // SCR_DrawIdleDimOverlay at peak dim guarantees the remaining
    // framebuffer contents are literal zero. Non-persistent: we push
    // each frame so the flag automatically clears the frame after
    // the idle state machine leaves the dim phases.
    R_SetSuppressPostprocess(SCR_OledIsIdleDimActive());

    /* Audio gain: compute from two stacked reasons, push to sound layer.
     *
     * Reason 1 — app inactive: binary 0/1 (immediate mute on Alt+Tab).
     *
     * Reason 2 — OLED idle: smooth gain tied to idle_alpha so audio
     *   fades out proportionally to idle_fade_sec during PULSING_DOWN,
     *   stays silent during HOLD_DARK and PULSING_UP (user still AFK),
     *   and fades back in proportionally to idle_restore_sec during
     *   RESTORING (user returned).
     *
     * Combined gain = inactive_gain * oled_gain, both [0..1]. */
    {
        float inactive_gain = 1.0f;
        if (s_mute_when_inactive && s_mute_when_inactive->integer &&
            cls.active != ACT_ACTIVATED)
            inactive_gain = 0.0f;

        float oled_gain = 1.0f;
        if (vid_oled_idle_mute_audio && vid_oled_idle_mute_audio->integer) {
            switch (oled.idle_phase) {
            case OLED_IDLE_PULSING_DOWN:
                /* Alpha goes 0→1, gain goes 1→0. */
                oled_gain = 1.0f - oled.idle_alpha;
                break;
            case OLED_IDLE_HOLD_DARK:
            case OLED_IDLE_PULSING_UP:
                /* User still AFK — stay silent. */
                oled_gain = 0.0f;
                break;
            case OLED_IDLE_RESTORING:
                /* Alpha goes ~1→0 over restore_sec, gain = 1 - alpha
                 * (restores from 0 to 1 as alpha drops to 0). */
                oled_gain = 1.0f - oled.idle_alpha;
                break;
            default:
                /* INACTIVE / WAITING — full volume. */
                oled_gain = 1.0f;
                break;
            }
        }

        S_SetRuntimeGain(inactive_gain * oled_gain);
    }

    // Draw bars (plain black, or OLED preset color in active phase) in the
    // four window-pixel regions outside the content rect. Done with the
    // presentation rect reset so coordinates are physical window pixels.
    // Independent from gl_clear.
    R_SetPresentationRect(0, 0, 0, 0);
    SCR_DrawPresentationBars();

    // From here on, restrict 2D drawing (HUD/UI/menus/console/overlay/loading)
    // to the content rect. Logical (0,0) maps to physical (content.x, content.y).
    R_SetPresentationRect(scr_present.x, scr_present.y,
                          scr_present.width, scr_present.height);

    // do 3D refresh drawing
    SCR_DrawActive();

    // Optional live-timer HUD below the translucent menu.
    UI_WeatherDraw(cls.realtime);
    if (!UI_VisualWorldMode()) // The on-screen picker already rendered the live strip.
        SCR_DrawLiveItemTimersMenuLayer();

    /* Startup Intro presentation is split around the complete ordinary menu.
     * The fullscreen fireworks/spill are below it; no private raw-GL pass may
     * split Menu_Draw's batched panel/logo/items/cursor sequence. */
    UI_DrawStartupIntroPresentation(false);

    // The picker needs this frame's final bounds and must paint above all
    // passive panels. Preserve the normal menu and console stacking order.
    bool pick_hud=AH_Picking();
    if (!pick_hud) UI_Draw(cls.realtime);

    /* Bloom/glint are logo-local and may sit above the finished menu. */
    UI_DrawStartupIntroPresentation(true);

    FragFeed_Draw(Q_rint(scr_present.width * scr.hud_scale),
                  Q_rint(scr_present.height * scr.hud_scale),
                  scr.hud_scale, Cvar_ClampValue(scr_alpha, 0, 1), true);
    R_SetScale(1.0f);
    R_ClearColor();

    // Laghax HUD top-level pass — chooses content or full-window workspace
    // based on cl_laghax_hud_pillarbox_workspace, applies OLED UI alpha,
    // draws the edit-mode outline when active.
    SCR_DrawLaghaxTopLevel();
    CL_EsportsDraw(scr.font_pic);
    SCR_DrawNetworkGodHudTopLevel();

    // Q2PRO-X 1.0 passive OpenTDM Team HUD — same wrapper shape, own
    // cvars + workspace toggle. Self-gates: draws nothing unless active.
    SCR_DrawOpenTDMTeamHudTopLevel();

    // Q2PRO-X 1.5 Performance & Budget HUD — informative only; it changes no
    // visual quality, no budget and no game state. Default off.
    SCR_DrawPerfBudgetHudTopLevel();

    /* Q2PRO-X 2026-04-27: cvar-browser Execute-on-cvar wants the
     * console drawn ABOVE the cvar browser, not below. The
     * `cb_console_on_top` flag is set by Execute and cleared on
     * KEY_CONSOLE drop; when set, we skip the early console draw
     * here and run it after the browser overlays.  Default path
     * (browser-on-top during disconnected startup, etc.) stays
     * unchanged. */
    bool console_on_top = CB_IsActive() && CB_WantsConsoleOnTop();
    if (!console_on_top && !pick_hud) {
        // draw console (before the server browser so that the server browser,
        // which is a modal top-level overlay, sits on top of the fullscreen
        // console background that appears when no map is loaded)
        Con_DrawConsole();
    }

    /* Q2PRO-X 2026-04-29: AVFX storm lightning flash overlay.  Drawn
     * here at top level so the flash is visible regardless of
     * cl_blend / cl_add_blend / gl_polyblend cvars (which gate the
     * cl.refdef.screen_blend path inside V_RenderView).  Placed BELOW
     * the server / cvar / demo / menu / console overlays so a UI on
     * screen never gets dimmed by lightning.  Self-skips when no
     * flash window is active. */
    {
        R_SetScale(scr.hud_scale);
        int avfx_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
        int avfx_hud_h = Q_rint(scr_present.height * scr.hud_scale);
        CL_AVFX_DrawScreen(avfx_hud_w, avfx_hud_h);
        R_SetScale(1.0f);
    }

    // draw server browser overlay (on top of everything, works at any screen,
    // including the disconnected "console-only" startup state — it MUST draw
    // after Con_DrawConsole so the fullscreen console background doesn't
    // cover it)
    if (SB_IsActive()) {
        bool sb_workspace_full = SB_IsWorkspaceFull();
        if (sb_workspace_full) {
            R_SetPresentationRect(0, 0, 0, 0);
        }
        float sb_scale = SB_GetScale() * scr.hud_scale;
        R_SetScale(sb_scale);
        int sb_ws_w = sb_workspace_full ? r_config.width  : scr_present.width;
        int sb_ws_h = sb_workspace_full ? r_config.height : scr_present.height;
        int sb_hud_w = Q_rint(sb_ws_w * sb_scale);
        int sb_hud_h = Q_rint(sb_ws_h * sb_scale);
        SB_Draw(sb_hud_w, sb_hud_h, scr.font_pic);
        R_SetScale(1.0f);
        if (sb_workspace_full) {
            R_SetPresentationRect(scr_present.x, scr_present.y,
                                  scr_present.width, scr_present.height);
        }
    }

    // cvar reference browser — same top-level treatment as SB so it
    // renders above menu/console and works in disconnected state.
    if (CB_IsActive()) {
        R_SetScale(scr.hud_scale);
        int cb_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
        int cb_hud_h = Q_rint(scr_present.height * scr.hud_scale);
        CB_Draw(cb_hud_w, cb_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    // Q2PRO-X 1.5 Network God overlay — same top-level treatment as the
    // cvar browser so it renders above menu/console and stays usable while
    // disconnected.  It coexists with the Performance HUD: separate owner,
    // separate input route, no shared state.
    if (CL_NetworkGod_OverlayActive()) {
        const float ng_scale = CL_NetworkGod_OverlayScale() * scr.hud_scale;
        R_SetScale(ng_scale);
        int ng_hud_w = Q_rint(scr_present.width  * ng_scale);
        int ng_hud_h = Q_rint(scr_present.height * ng_scale);
        CL_NetworkGod_OverlayDraw(ng_hud_w, ng_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    // Q2PRO-X 1.5 AVFX Surface Drawing editor — top-level overlay drawn in
    // raw window pixels: its cursor is the real OS cursor position, so the
    // toolbox and the paint crosshair must share that coordinate space.
    if (CL_AvfxSurfaceDrawing_OverlayActive()) {
        R_SetScale(1.0f);
        CL_AvfxSurfaceDrawing_Draw();
    }

    // Q2PRO-X 1.5 AVFX Surface Volumes editor — same raw-window-pixel overlay.
    if (CL_AvfxSurfaceVolumes_OverlayActive()) {
        R_SetScale(1.0f);
        CL_AvfxSurfaceVolumes_Draw();
    }

    // Q2PRO-X P1d — DM-training score readout overlay.  Top-level so it
    // stays visible while the main menu is open (lets PO see the live
    // result of `cl_sp_mutate_dm_score_hud_x` / `_y` adjustments) and
    // keeps the final score visible during the round-end menu.
    SCR_DrawQ2PROX_DmTrainingScoreTopLevel();

    // demo player overlay — always drawn during demo playback (decides
    // internally between passive and interactive render paths). Drawn
    // BEFORE the demo browser so that when both are on-screen, the
    // browser stays on top and remains fully clickable. The player
    // overlay has to keep drawing underneath (passive state, e.g.
    // seek bar) even while the browser is interactive, so we can't
    // gate it on !DB_IsActive().
    {
        R_SetScale(scr.hud_scale);
        int dp_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
        int dp_hud_h = Q_rint(scr_present.height * scr.hud_scale);
        DP_Draw(dp_hud_w, dp_hud_h, scr.font_pic);
        /* Demo analytics HUD panel — top-right, drawn at same
         * scale + coordinate space as the demo player overlay. */
        DA_DrawOverview(dp_hud_w, dp_hud_h, scr.font_pic);
        DIT_DrawScreenLabels(dp_hud_w, dp_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    if (pick_hud) {
        UI_Draw(cls.realtime);
        if (!console_on_top) Con_DrawConsole();
    }

    // demo browser overlay — same top-level treatment as CB/SB.
    // Drawn AFTER the demo player so the browser sits on top and
    // fully covers the player overlay buttons that would otherwise
    // intercept clicks meant for the browser.
    if (DB_IsActive()) {
        R_SetScale(scr.hud_scale);
        int db_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
        int db_hud_h = Q_rint(scr_present.height * scr.hud_scale);
        DB_Draw(db_hud_w, db_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    // Game Statistics overlay — ordinary 2D UI, same top-level treatment as
    // the demo browser.  It reads a published snapshot and never parses,
    // allocates or touches the filesystem from this draw path.
    if (GS_IsActive()) {
        R_SetScale(scr.hud_scale);
        int gs_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
        int gs_hud_h = Q_rint(scr_present.height * scr.hud_scale);
        GS_Draw(gs_hud_w, gs_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    // Q2PRO-X 1.4 TZ 2026-06-12 — online music overlay (M2), same top-level
    // treatment as the demo browser.
    {
        extern bool OnlineMusic_OverlayIsActive(void);
        extern void OnlineMusic_OverlayDraw(int, int, int);
        if (OnlineMusic_OverlayIsActive()) {
            R_SetScale(scr.hud_scale);
            int om_hud_w = Q_rint(scr_present.width  * scr.hud_scale);
            int om_hud_h = Q_rint(scr_present.height * scr.hud_scale);
            OnlineMusic_OverlayDraw(om_hud_w, om_hud_h, scr.font_pic);
            R_SetScale(1.0f);
        }
    }

    /* Q2PRO-X 2026-04-27: deferred console draw for the cvar-browser
     * Execute-on-cvar flow. Runs only when `console_on_top` was
     * true above; in that case the early Con_DrawConsole call was
     * skipped and the console renders here, on top of the browser. */
    if (console_on_top) {
        Con_DrawConsole();
    }

    R_SetScale(scr.hud_scale);
    SB_WatchDraw(Q_rint(scr_present.width*scr.hud_scale),Q_rint(scr_present.height*scr.hud_scale),scr.font_pic);
    R_SetScale(1.0f);

    /* Translator window above the console. Its entry button is drawn with
     * console typography in Con_DrawSolidConsole, not on this HUD scale. */
    if (cls.key_dest & KEY_CONSOLE) {
        float cto_scale = CTO_GetScale() * scr.hud_scale;
        R_SetScale(cto_scale);
        int cto_hud_w = Q_rint(scr_present.width * cto_scale);
        int cto_hud_h = Q_rint(scr_present.height * cto_scale);
        CTO_Draw(cto_hud_w, cto_hud_h, scr.font_pic);
        R_SetScale(1.0f);
    }

    // draw loading plaque
    SCR_DrawLoading();

    // Q2PRO-X: shader prewarm progress overlay (mid-game AVFX enable, etc.) —
    // on top of the loading plaque / menu / game so it never looks frozen.
    SCR_DrawShaderPrewarmProgress();

    // Reset presentation rect so the OLED dim overlay (and the next frame's
    // R_BeginFrame) start clean at the full-window coordinate system.
    R_SetPresentationRect(0, 0, 0, 0);

    // Q2PRO-X OLED: full-window black overlay as the final 2D pass so it
    // dims EVERYTHING (world, HUD, UI, server browser, console, loading
    // plaque, bars). Cheap R_DrawFill32 with alpha; no-op when alpha == 0.
    SCR_DrawIdleDimOverlay();

    // Q2PRO-X demo player item strip: mini item models rendered via
    // R_RenderFrame. Must run AFTER all 2D HUD work — the R_RenderFrame
    // calls clobber GL 2D state and previously crashed when interleaved
    // with HUD draws. Gated internally on strip mode + demo playback.
    DP_DrawStripModels();

    R_EndFrame();

    SCR_StartupForegroundAfterPresent();

    recursive--;
}
