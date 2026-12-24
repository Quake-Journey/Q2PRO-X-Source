/*
 * serverbrowser -- modern server browser overlay for Q2PRO-X
 *
 * Windowed overlay with server list, search, filters, sorting, details pane,
 * source presets, and mouse-first UX. Uses the existing servers.c backend
 * via public getter API (UI_GetServerCount, UI_GetServerSlot, etc.).
 *
 * Follows the modhelp.c integration pattern for screen/keys/input/mouse.
 */

#include "menu_colors.h"
#include "client.h"
#include "ui/ui.h"
#include "serverbrowser.h"
#include "scr_oled.h"
#include "overlay_window.h"
#include "interface_font.h"

// =========================================================================
// Constants
// =========================================================================

#define SB_MAX_SEARCH       64
#define SB_MAX_VISIBLE_ROWS 256
#define SB_MAX_SORTED       1024

#define SB_HEADER_H     (CONCHAR_HEIGHT + 4)
/* Q2PRO-X 2026-04-29: row, column-header and pad metrics are now
 * runtime-resolved so `cl_serverbrowser_compact` can actually pack
 * the chrome.  See sb_update_metrics() / SB_ROW_H define below. */
static int sb_row_h_runtime     = (CONCHAR_HEIGHT + 2);
static int sb_col_hdr_h_runtime = (CONCHAR_HEIGHT + 4);
static int sb_pad_runtime       = 6;
#define SB_ROW_H        sb_row_h_runtime
#define SB_COL_HDR_H    sb_col_hdr_h_runtime
#define SB_PAD          sb_pad_runtime
#define SB_SEARCH_H     (CONCHAR_HEIGHT + 6)
#define SB_FILTER_H     (CONCHAR_HEIGHT + 4)
#define SB_FOOTER_H     (CONCHAR_HEIGHT + 6)
#define SB_SCROLLBAR_W  10
#define SB_DETAILS_MIN_W 180
#define SB_GRIP_SIZE    12

// =========================================================================
// Source presets
// =========================================================================

typedef enum {
    SB_SOURCE_Q2SERVERS = 0,
    SB_SOURCE_FAVORITES = 1,
    SB_SOURCE_LAN = 2,
    SB_SOURCE_CUSTOM = 3,
    SB_SOURCE_HISTORY = 4,
    SB_SOURCE_COUNT
} sb_source_t;

/* Archived IDs 0..3 cannot move. Visual order is a separate contract. */
static const sb_source_t sb_source_display_order[SB_SOURCE_COUNT] = {
    SB_SOURCE_Q2SERVERS, SB_SOURCE_FAVORITES, SB_SOURCE_HISTORY,
    SB_SOURCE_LAN, SB_SOURCE_CUSTOM
};

/* Source labels live in sb_L_source_name() — locale-aware. */

static const char *sb_source_args[SB_SOURCE_COUNT] = {
    "+http://q2servers.com/?raw=2",
    /* basefile:// = the GLOBAL servers.lst in baseq2, immune to the mod
     * dir shadowing it (every list in this browser is global by contract). */
    "favorites:// basefile:///servers.lst broadcast://",
    "broadcast://",
    "",
    NULL
};

// =========================================================================
// Detail tab enum
// =========================================================================

typedef enum {
    SB_TAB_PLAYERS,
    SB_TAB_OVERVIEW,
    SB_TAB_RULES,
    SB_TAB_COUNT
} sb_tab_t;

/* Tab labels live in sb_L_tab_name() — locale-aware. */

// =========================================================================
// Sort columns
// =========================================================================

typedef enum {
    SB_SORT_NAME,
    SB_SORT_MOD,
    SB_SORT_MAP,
    SB_SORT_PLAYERS,
    SB_SORT_PING,
    SB_SORT_COUNT
} sb_sort_col_t;

/* Column labels live in sb_L_col_name() — locale-aware. */

// =========================================================================
// Runtime state
// =========================================================================

static bool     sb_visible;

// Round 3 follow-up: cached OLED UI-protection alpha for text/frame draws.
// Normally SB_Draw writes the background alpha via `a8` (user's
// cl_serverbrowser_alpha * ui_alpha * 255). But text draws went through
// `R_SetColor(MakeColor(..., 255))`, so the text stayed fully opaque while
// only the background breathed — user reported "only the background
// becomes transparent". We now fold `SCR_OledGetUiAlpha()` into every
// text/frame color via the `sb_set_color()` helper below. The value is
// computed once at the top of SB_Draw per frame and reused for the rest
// of the function.
static float    sb_cached_ui_scale = 1.0f;

// Apply the cached ui_alpha to any color we set for text/frame draws.
// R_SetColor() writes the color into the draw state; R_SetAlpha() then
// overrides only the alpha byte with `sb_cached_ui_scale * 255`. When the
// UI-protection subfeature is off, SCR_OledGetUiAlpha() returns 1.0 and
// this is a pure passthrough.
static inline void sb_set_color(uint32_t color)
{
    OW_SetTextAlpha(sb_cached_ui_scale);
    OW_SetColor(color);
}

// =========================================================================
// Q2PRO-X 2026-04-26: trusted-UTF-8 chrome rendering for Russian display
// =========================================================================
//
// The server browser draws two distinct kinds of text:
//
//   1. CHROME (literal labels owned by this file): titles, button text,
//      column headers, source labels, footer buttons, empty-state hints,
//      etc.  These switch to Russian when CL_RussianDisplayEnabled() is
//      true.  Drawn via SB_DrawChrome* helpers below — UTF-8 input,
//      decoded per-codepoint to CP1251 bytes for the q2prox_console_font
//      atlas (Cyrillic + curated Russian punctuation).
//
//   2. DATA (server-provided values): hostnames, mod/map/player names,
//      addresses, rule keys/values.  These are byte-exact and may or
//      may not be UTF-8. Drawn through IFaceFont_DrawQuakeString: chosen
//      browser face for letters, original Quake symbols and color banks.
//      Never reinterpret these bytes as UTF-8 or CP1251.
//
// Keeping the two paths separated prevents misrendering of legacy Quake
// text (high-bit ascii alternates) that arrives over the network.
//
// Width math for chrome must use sb_glyph_count() (cell count), not
// strlen() (byte count) — Cyrillic 1 cell = 2 UTF-8 bytes.

/* Forward declarations: clipboard / message helpers used by
 * SB_DoCopyAll() / Add/Remove favorite handlers above the body
 * where the per-locale lookup tables are defined. */
static const char *sb_L_clip_server(void);
static const char *sb_L_clip_address(void);
static const char *sb_L_clip_mod(void);
static const char *sb_L_clip_map(void);
static const char *sb_L_clip_players(void);
static const char *sb_L_clip_ping(void);
static const char *sb_L_clip_rules(void);
static const char *sb_L_clip_pscore(void);
static const char *sb_L_clip_pping(void);

// Unicode codepoint → CP1251 byte position.  Coverage matches the
// q2prox_console_font atlas: Cyrillic main block, Ё/ё, plus the
// curated Russian punctuation set already shared with the cvar
// browser.  Returns 0 when the codepoint is unsupported; caller
// substitutes '?'.
// Reset the lazy-registered RU font handle on vid_restart so we don't
// hold a stale handle across renderer rebuilds.  Mirrors
// CB_RegisterMedia()/DB_RegisterMedia().
void SB_RegisterMedia(void)
{
    OW_RegisterMedia();
}

static bool sb_lang_is_ru(void)
{
    return CL_RussianDisplayEnabled();
}

// Glyph (cell) count for a UTF-8 string — chrome width math.
static int sb_glyph_count(const char *s)
{
    return OW_GlyphCount(s);
}

// Draw a sequence of glyph cells starting at (x, y).  ASCII bytes
// flow through the stock font; UTF-8 multi-byte clusters decode to
// CP1251 bytes and dispatch to the ru atlas.  Caller owns colour.
// `font_ascii` is the ambient stock font handle from CB_Draw / SB_Draw.
//
// Q2PRO-X 2026-04-26: when cl_browser_font_mode=1 and the Iskra atlas
// is registered, replace per-byte conchars draws with Iskra fixed-cell
// draws.  Cell width stays CONCHAR_WIDTH so sb_glyph_count() / column
// math / sb_close_x / favourite-star math all keep their semantics.
// Untrusted server data goes through SB_DrawChromeText only on labels
// that are local chrome — server-supplied strings still hit the raw
// path elsewhere in this file.
static int sb_draw_chrome_glyphs(int x, int y, int max_glyphs,
                                 const char *s, int font_ascii)
{
    OW_SetTextAlpha(sb_cached_ui_scale);
    return OW_DrawGlyphs(x, y, max_glyphs, s, font_ascii);
}

// Draw chrome text clipped to `max_w` (pixels).  Caller sets colour.
static void SB_DrawChromeText(int x, int y, int max_w, const char *text,
                              uint32_t color, int font_pic)
{
    int max_chars = max_w / CONCHAR_WIDTH;
    if (max_chars < 1) max_chars = 1;
    sb_set_color(color);
    sb_draw_chrome_glyphs(x, y, max_chars, text, font_pic);
}

// Draw chrome text centered horizontally inside [x, x+w].  Caller
// sets colour.  Used by SB_DrawButton.
static void SB_DrawChromeTextCenter(int x, int y, int w,
                                    const char *text, int font_pic)
{
    if (!text || !*text) return;
    int g = sb_glyph_count(text);
    int text_w = g * CONCHAR_WIDTH;
    int tx = x + (w - text_w) / 2;
    sb_draw_chrome_glyphs(tx, y, g, text, font_pic);
}

// Word-wrapped chrome text inside [x, x+max_w] × [y, y+max_h].
// Walks codepoints (not bytes), wraps at spaces.  Used for empty-
// state hints that may carry Russian.
static void SB_DrawChromeTextWrap(int x, int y, int max_w, int max_h,
                                  const char *text, uint32_t color,
                                  int font_pic)
{
    const int CW = CONCHAR_WIDTH;
    const int CH = CONCHAR_HEIGHT;
    int max_chars = max_w / CW;
    if (max_chars < 1) max_chars = 1;
    int dy = y;
    const char *p = text;
    while (p && *p && dy + CH <= y + max_h) {
        // Walk one line, codepoint-by-codepoint, tracking last-space
        // byte offset / glyph index for clean wrap.
        const char *line_start = p;
        const char *q          = p;
        int   glyphs           = 0;
        int   last_space_g     = 0;
        const char *last_space_b = NULL;
        bool  hit_nl           = false;
        while (*q && glyphs < max_chars) {
            uint8_t c0 = (uint8_t)*q;
            if (c0 == '\n') { hit_nl = true; break; }
            if (c0 == ' ') {
                last_space_g = glyphs;
                last_space_b = q;
            }
            if (c0 < 0x80) q++;
            else           (void)UTF8_ReadCodePoint(&q);
            glyphs++;
        }
        int chunk_g = glyphs;
        const char *chunk_end = q;
        if (!hit_nl && *q && last_space_b) {
            chunk_g   = last_space_g;
            chunk_end = last_space_b;
        }
        sb_set_color(color);
        sb_draw_chrome_glyphs(x, dy, chunk_g, line_start, font_pic);
        dy += CH + 2;
        p = chunk_end;
        if (p && *p == ' ')  p++;
        if (p && *p == '\n') p++;
        if (!*p) break;
    }
}

static void sb_draw_gear_icon(int x, int y, int w, int h, uint32_t color)
{
    OW_DrawGearIcon(x, y, w, h, color);
}

// Mouse state (raw pixel coords, converted to HUD coords in draw)
static int      sb_mouse_x, sb_mouse_y;
// Q2PRO-X: false when last mouse position was in pillarbox black bars.
// Default true so the very first click after toggling SB on (before any
// motion event arrives) is processed normally. SB_MouseEvent updates it.
static bool     sb_mouse_inside = true;
static int      sb_hud_scale_w, sb_hud_scale_h;

// Window geometry (HUD coords)
static int      sb_win_x, sb_win_y, sb_win_w, sb_win_h;

// User-overridden window geometry
#define SB_POS_DEFAULT INT_MIN
static int      sb_user_x = SB_POS_DEFAULT, sb_user_y = SB_POS_DEFAULT;
static int      sb_user_w, sb_user_h;

// Scrollbar drag state
static bool     sb_scroll_dragging;
static int      sb_scroll_track_y, sb_scroll_track_h;  // saved from draw

// Resize drag state
static bool     sb_resizing;
static int      sb_resize_start_mx, sb_resize_start_my;
static int      sb_resize_start_w, sb_resize_start_h;

// Move drag state
static bool     sb_moving;
static int      sb_move_start_mx, sb_move_start_my;
static int      sb_move_start_x, sb_move_start_y;

// Search state
static bool     sb_search_focused;
static char     sb_search_buf[SB_MAX_SEARCH];
static int      sb_search_len;

// Sorting
static sb_sort_col_t sb_sort_col = SB_SORT_NAME;
static int      sb_sort_dir = 1; // 1 = ascending, -1 = descending

// Selection
static int      sb_selected = -1;  // index into sorted list
static int      sb_hover_row = -1; // row under mouse

// Scroll
static int      sb_scroll;
static int      sb_visible_rows;

// Detail pane
static sb_tab_t sb_detail_tab = SB_TAB_PLAYERS;
static int      sb_detail_scroll;

// Players pane sort: 0=score, 1=ping, 2=name; negative = descending
static int      sb_players_sort_col;  // 0=score(default), 1=ping, 2=name
static int      sb_players_sort_dir = -1; // -1=desc, 1=asc
// Hit rects for player column headers
static int      sb_pcol_x[3], sb_pcol_w[3], sb_pcol_y, sb_pcol_h;

// Sorted/filtered index list
static int      sb_sorted[SB_MAX_SORTED];
static int      sb_num_sorted;

// Source
static int      sb_current_source;
static bool     sb_source_focused;
static uint64_t sb_history_revision = UINT64_MAX;
static int      sb_history_limit = -1;
static bool     sb_history_restore_valid;
static netadr_t sb_history_restore_address;

// Double-click tracking
static unsigned sb_last_click_time;
static int      sb_last_click_row = -1;
#define SB_DBLCLICK_MS 400

// Tab-cycle focus: 0..2 = detail tabs (Players/Overview/Rules), 3 = fav action
// button (Add/Del Fav, in same row as detail tabs), 4..9 = footer buttons.
// The fav action button is always present in the focus chain even if the
// underlying button is hidden (no selection); pressing it then no-ops.
static int      sb_tab_focus;  // -1 = none (default list navigation)
#define SB_TAB_FOCUS_DETAIL_START  0
#define SB_TAB_FOCUS_DETAIL_END    (SB_TAB_COUNT - 1)
#define SB_TAB_FOCUS_FAV           SB_TAB_COUNT
#define SB_TAB_FOCUS_FOOTER_START  (SB_TAB_COUNT + 1)

// Button hit rects (set during draw)
static int sb_close_x, sb_close_y, sb_close_w, sb_close_h;
static int sb_cfg_x, sb_cfg_y, sb_cfg_w, sb_cfg_h;
static int sb_fs_x, sb_fs_y, sb_fs_w, sb_fs_h;
static int sb_refresh_btn_x, sb_refresh_btn_y, sb_refresh_btn_w, sb_refresh_btn_h;

// Column header rects
static int sb_col_x[SB_SORT_COUNT], sb_col_w[SB_SORT_COUNT];
static int sb_col_hdr_y, sb_col_hdr_h;

// User-adjustable column width ratios (percentage * 100)
static int sb_col_pct[SB_SORT_COUNT] = { 3500, 1500, 1800, 1600, 1600 }; // default %*100
// Column resize drag
static bool sb_col_resizing;
static int sb_col_resize_idx;  // index of left column being resized
static int sb_col_resize_start_mx;
static int sb_col_resize_start_pct_l, sb_col_resize_start_pct_r;

/* Q2PRO-X 2026-04-29: list/details splitter (side-by-side mode only).
 * `sb_detail_w_override` is the user-chosen width of the right details
 * pane in HUD pixels.  When < 0, layout falls back to the default
 * 40% / SB_DETAILS_MIN_W rule.  `sb_split_x/y/h` are recorded each
 * draw so SB_KeyEvent's mouse-down hit-test knows where the split
 * actually rendered. */
static int  sb_detail_w_override = -1;
static bool sb_detail_split_dragging;
static int  sb_detail_split_start_mx;
static int  sb_detail_split_start_w;
static int  sb_split_x, sb_split_y, sb_split_h;
static int  sb_layout_detail_w;     /* recorded each draw, used by SB_KeyEvent */
static bool sb_layout_side_details;

// Footer button rects
#define SB_MAX_FOOTER_BTNS 7
static struct {
    int x, y, w, h;
    const char *label;
} sb_footer_btns[SB_MAX_FOOTER_BTNS];
static int sb_num_footer_btns;

// Source button rects
static struct {
    int x, y, w, h;
} sb_source_btns[SB_SOURCE_COUNT];
static int sb_source_bar_y;

// Detail tab button rects
static struct {
    int x, y, w, h;
} sb_tab_btns[SB_TAB_COUNT];

// Fav action button rect (Add to Fav / Remove from Fav, right side of details
// header row). w=0 means the button isn't currently visible (no selection).
static int sb_fav_btn_x, sb_fav_btn_y, sb_fav_btn_w, sb_fav_btn_h;

// Filter toggle button rects
#define SB_MAX_FILTER_BTNS 4
static struct {
    int x, y, w, h;
    const char *label;
    cvar_t **cvar_ptr;
} sb_filter_btns[SB_MAX_FILTER_BTNS];
static int sb_num_filter_btns;

// List body area
static int sb_body_x, sb_body_y, sb_body_w, sb_body_h;

// Row hit rects
static int sb_row_y[SB_MAX_VISIBLE_ROWS];

// =========================================================================
// CVARs
// =========================================================================

static cvar_t *cl_serverbrowser_ui;
static cvar_t *cl_serverbrowser_alpha;
static cvar_t *cl_serverbrowser_scale;
static cvar_t *cl_serverbrowser_compact;
static cvar_t *cl_serverbrowser_fullscreen;
static cvar_t *cl_serverbrowser_show_details;
static cvar_t *cl_serverbrowser_show_badges;
static cvar_t *cl_serverbrowser_row_colors;
static cvar_t *cl_serverbrowser_hide_empty;
static cvar_t *cl_serverbrowser_hide_full;
static cvar_t *cl_serverbrowser_only_players;
static cvar_t *cl_serverbrowser_max_ping;
static cvar_t *cl_serverbrowser_show_passworded;
static cvar_t *cl_serverbrowser_show_down;
static cvar_t *cl_serverbrowser_default_sort;
static cvar_t *cl_serverbrowser_default_source;
static cvar_t *cl_serverbrowser_custom_source;
// Q2PRO-X OLED follow-up 3: opt-in pillarbox workspace. When on (and
// scr_present.active), the server browser uses the full window instead of
// the content rect: it can be dragged into pillarbox side bars, clicks
// inside its own window frame work there normally, and clicks OUTSIDE
// the frame (even in the bars) still close the browser as before.
static cvar_t *cl_serverbrowser_pillarbox_workspace;

// =========================================================================
// Helpers
// =========================================================================

static bool sb_point_in_rect(int px, int py, int rx, int ry, int rw, int rh)
{
    return px >= rx && px < rx + rw && py >= ry && py < ry + rh;
}

// Forward declarations (defined after Actions section)
static const char *SB_GetAddress(serverslot_t *slot);
static void SB_DoRefreshAll(void);
static void SB_RefreshHistory(bool force);

static int SB_SourceVisualIndex(int source)
{
    for (int i = 0; i < SB_SOURCE_COUNT; i++) {
        if (sb_source_display_order[i] == source)
            return i;
    }
    return 0;
}

static int SB_SourceStep(int source, int delta)
{
    int visual = SB_SourceVisualIndex(source);
    visual = (visual + delta + SB_SOURCE_COUNT) % SB_SOURCE_COUNT;
    return sb_source_display_order[visual];
}

// Switch source. An in-flight refresh is CANCELLED, never a lock: the old
// behaviour refused to move while pinging, holding the whole browser hostage
// to a slow master scan (PO, 2026-08-06).
/* True while the switch came from a click or a key, false for the in-binary
 * fixture, which must not write the player's preference. */
static bool sb_source_switch_is_user = true;

static bool SB_TrySwitchSource(int new_source)
{
    if (new_source < 0 || new_source >= SB_SOURCE_COUNT)
        return false;
    if (new_source == sb_current_source)
        return true;
    if (UI_IsServerPinging())
        UI_CancelServerRefresh();
    sb_current_source = new_source;
    if (cl_serverbrowser_default_source) {
        /* FROM_MENU, not FROM_CODE.  The whole "this setting changed, save it"
         * path in Cvar_SetByVar sits behind `if (from != FROM_CODE)`, so a
         * FROM_CODE write moved the value in memory and never marked the
         * Q2PRO-X global config dirty: the tab was remembered until you closed
         * the game and then came back as q2servers every launch.  Picking a
         * tab IS a user action, so it is recorded as one. */
        Cvar_SetInteger(cl_serverbrowser_default_source, sb_current_source,
                        sb_source_switch_is_user ? FROM_MENU : FROM_CODE);
    }
    sb_scroll = 0;
    sb_selected = -1;
    SB_DoRefreshAll();
    return true;
}

// Q2PRO-X OLED follow-up 3: workspace-aware mouse-to-HUD conversion.
// When the pillarbox workspace toggle is on and pillarbox is active,
// use the full window as the coordinate space; otherwise use the content
// rect (existing behavior).
bool SB_IsWorkspaceFull(void)
{
    if (!cl_serverbrowser_pillarbox_workspace ||
        !cl_serverbrowser_pillarbox_workspace->integer)
        return false;
    return scr_present.active;
}

static void sb_get_hud_mouse(int *hx, int *hy)
{
    // Q2PRO-X: window-pixel mouse → content-local (or full-window) pixel
    // → HUD-space, depending on whether the pillarbox workspace toggle is
    // active. In content mode, coordinates are clamped to the content
    // edge; `sb_mouse_inside` then gates click handlers in SB_KeyEvent
    // so a clamped edge position can never activate a control. In
    // workspace mode, raw window pixels are used directly and the click
    // "inside SB window" check in SB_KeyEvent handles the gating.
    int ws_w, ws_h, ws_x, ws_y;
    if (SB_IsWorkspaceFull()) {
        ws_x = ws_y = 0;
        ws_w = r_config.width;
        ws_h = r_config.height;
    } else {
        ws_x = scr_present.x;
        ws_y = scr_present.y;
        ws_w = scr_present.width  > 0 ? scr_present.width  : r_config.width;
        ws_h = scr_present.height > 0 ? scr_present.height : r_config.height;
    }
    int px = sb_mouse_x - ws_x;
    int py = sb_mouse_y - ws_y;
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px > ws_w - 1) px = ws_w - 1;
    if (py > ws_h - 1) py = ws_h - 1;

    if (sb_hud_scale_w > 0 && ws_w > 0) {
        *hx = px * sb_hud_scale_w / ws_w;
        *hy = py * sb_hud_scale_h / ws_h;
    } else {
        *hx = px;
        *hy = py;
    }
}

// =========================================================================
// Filtering & sorting
// =========================================================================

static bool SB_PassesFilter(int server_idx)
{
    serverslot_t *slot = UI_GetServerSlot(server_idx);
    if (!slot) return false;

    // Hide down/error servers
    if (!cl_serverbrowser_show_down->integer && slot->status == SLOT_ERROR)
        return false;

    // Only show valid servers for player-count filters
    if (slot->status == SLOT_VALID) {
        char *players_str = UI_GetColumn(slot->name, SB_COL_PLAYERS);
        int cur_players = 0, max_players = 0;
        if (players_str) {
            sscanf(players_str, "%d/%d", &cur_players, &max_players);
        }

        if (cl_serverbrowser_hide_empty->integer && cur_players == 0)
            return false;
        if (cl_serverbrowser_hide_full->integer && max_players > 0 && cur_players >= max_players)
            return false;
        if (cl_serverbrowser_only_players->integer && cur_players == 0)
            return false;

        // Max ping filter
        if (cl_serverbrowser_max_ping->integer > 0) {
            int ping = Q_atoi(UI_GetColumn(slot->name, SB_COL_RTT));
            if (ping > cl_serverbrowser_max_ping->integer)
                return false;
        }

        // Password filter — check "needpass" in rules
        if (!cl_serverbrowser_show_passworded->integer) {
            for (int r = 0; r < slot->numRules; r++) {
                char *key = UI_GetColumn(slot->rules[r], 0);
                char *val = UI_GetColumn(slot->rules[r], 1);
                if (key && val && !Q_stricmp(key, "needpass") && Q_atoi(val) >= 1)
                    return false;
            }
        }
    } else if (slot->status == SLOT_IDLE || slot->status == SLOT_PENDING) {
        // Show pending/idle servers unless filters hide empty
        if (cl_serverbrowser_only_players->integer)
            return false;
    }

    // Search filter
    if (sb_search_len > 0) {
        char *name = UI_GetColumn(slot->name, SB_COL_NAME);
        char *mod = UI_GetColumn(slot->name, SB_COL_MOD);
        char *map = UI_GetColumn(slot->name, SB_COL_MAP);
        const char *addr = SB_GetAddress(slot);

        // Case-insensitive substring match
        char lower_search[SB_MAX_SEARCH];
        Q_strlcpy(lower_search, sb_search_buf, sizeof(lower_search));
        Q_strlwr(lower_search);

        char buf[256];
        bool found = false;

        if (name) { Q_strlcpy(buf, name, sizeof(buf)); Q_strlwr(buf); if (strstr(buf, lower_search)) found = true; }
        if (!found && mod) { Q_strlcpy(buf, mod, sizeof(buf)); Q_strlwr(buf); if (strstr(buf, lower_search)) found = true; }
        if (!found && map) { Q_strlcpy(buf, map, sizeof(buf)); Q_strlwr(buf); if (strstr(buf, lower_search)) found = true; }
        if (!found) { Q_strlcpy(buf, addr, sizeof(buf)); Q_strlwr(buf); if (strstr(buf, lower_search)) found = true; }
        // Search player names
        if (!found) {
            for (int p = 0; p < slot->numPlayers && !found; p++) {
                if (!slot->players[p]) continue;
                // Player format: "score\0ping\0name\0"
                const char *pname = slot->players[p];
                // Skip score
                while (*pname)
                    pname++;
                pname++;
                // Skip ping
                while (*pname)
                    pname++;
                pname++;
                // Now pname points to player name
                Q_strlcpy(buf, pname, sizeof(buf));
                Q_strlwr(buf);
                if (strstr(buf, lower_search)) found = true;
            }
        }

        if (!found) return false;
    }

    return true;
}

static int SB_Compare(const void *a, const void *b)
{
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    serverslot_t *s1 = UI_GetServerSlot(ia);
    serverslot_t *s2 = UI_GetServerSlot(ib);
    if (!s1 || !s2) return 0;

    // Valid servers always before invalid
    if (s1->status == SLOT_VALID && s2->status != SLOT_VALID) return -1;
    if (s1->status != SLOT_VALID && s2->status == SLOT_VALID) return 1;

    int r = 0;
    switch (sb_sort_col) {
    case SB_SORT_NAME:
        r = Q_stricmp(UI_GetColumn(s1->name, SB_COL_NAME),
                       UI_GetColumn(s2->name, SB_COL_NAME));
        break;
    case SB_SORT_MOD:
        r = Q_stricmp(UI_GetColumn(s1->name, SB_COL_MOD),
                       UI_GetColumn(s2->name, SB_COL_MOD));
        break;
    case SB_SORT_MAP:
        r = Q_stricmp(UI_GetColumn(s1->name, SB_COL_MAP),
                       UI_GetColumn(s2->name, SB_COL_MAP));
        break;
    case SB_SORT_PLAYERS: {
        int p1 = 0, p2 = 0;
        char *ps1 = UI_GetColumn(s1->name, SB_COL_PLAYERS);
        char *ps2 = UI_GetColumn(s2->name, SB_COL_PLAYERS);
        if (ps1) sscanf(ps1, "%d", &p1);
        if (ps2) sscanf(ps2, "%d", &p2);
        r = p2 - p1; // descending by default (more players first)
        break;
    }
    case SB_SORT_PING: {
        int pa = Q_atoi(UI_GetColumn(s1->name, SB_COL_RTT));
        int pb = Q_atoi(UI_GetColumn(s2->name, SB_COL_RTT));
        r = pa - pb;
        break;
    }
    default:
        break;
    }

    r *= sb_sort_dir;

    // Stabilize with name
    if (r == 0) {
        r = Q_stricmp(UI_GetColumn(s1->name, SB_COL_NAME),
                       UI_GetColumn(s2->name, SB_COL_NAME));
    }

    return r;
}

static void SB_RebuildSorted(void)
{
    int total = UI_GetServerCount();

    // Q2PRO-X fix: preserve the SELECTED SLOT across sort reordering.
    // The rebuild is called every frame; if the selected slot's data
    // changes (e.g. ping, player count), its sort position in the new
    // sb_sorted[] may be different. Without tracking the underlying
    // physical index, sb_selected would keep pointing at the old visual
    // position which now contains a DIFFERENT slot — and the user
    // perceives their selected server as "disappearing".
    int prev_selected_phys = -1;
    if (sb_selected >= 0 && sb_selected < sb_num_sorted) {
        prev_selected_phys = sb_sorted[sb_selected];
    }

    sb_num_sorted = 0;

    for (int i = 0; i < total && sb_num_sorted < SB_MAX_SORTED; i++) {
        if (SB_PassesFilter(i))
            sb_sorted[sb_num_sorted++] = i;
    }

    /* History physical order is authoritative MRU order. */
    if (sb_num_sorted > 1 && sb_current_source != SB_SOURCE_HISTORY)
        qsort(sb_sorted, sb_num_sorted, sizeof(int), SB_Compare);

    if (sb_history_restore_valid) {
        for (int i = 0; i < sb_num_sorted; i++) {
            serverslot_t *slot = UI_GetServerSlot(sb_sorted[i]);
            if (slot && NET_IsEqualAdr(&slot->address, &sb_history_restore_address)) {
                sb_selected = i;
                break;
            }
        }
        sb_history_restore_valid = false;
    }

    // Restore selection by physical index if it is still in the sorted
    // list. If the selected slot was filtered out (e.g. hide_empty
    // engaged after a refresh), sb_selected falls through to the clamp
    // below and lands on a nearby row.
    if (prev_selected_phys >= 0) {
        int new_visual = -1;
        for (int i = 0; i < sb_num_sorted; i++) {
            if (sb_sorted[i] == prev_selected_phys) {
                new_visual = i;
                break;
            }
        }
        if (new_visual >= 0)
            sb_selected = new_visual;
    }

    // Clamp selection
    if (sb_selected >= sb_num_sorted)
        sb_selected = sb_num_sorted - 1;
    if (sb_selected < 0 && sb_num_sorted > 0)
        sb_selected = 0;

    // Clamp scroll
    if (sb_scroll > sb_num_sorted - sb_visible_rows)
        sb_scroll = sb_num_sorted - sb_visible_rows;
    if (sb_scroll < 0)
        sb_scroll = 0;
}

// =========================================================================
// Actions
// =========================================================================

// Return a display/connect address string for a server slot.
// Prefers hostname (domain name for favorites), falls back to netadr_t.
static const char *SB_GetAddress(serverslot_t *slot)
{
    if (slot->hostname && slot->hostname[0])
        return slot->hostname;
    return NET_AdrToString(&slot->address);
}

// =========================================================================
// Favorites management (in-browser Add/Del actions)
// =========================================================================
//
// The Favorites source is composite (`favorites:// file:///servers.lst
// broadcast://`). Persistent storage therefore has two backends:
//
//   * `servers.lst`           — plain text, one address per line
//   * Address Book cvars adrN — adr0..adr15
//
// Add writes only to `servers.lst` (the address-book is treated as
// read-only legacy storage on the add path). Remove clears matching
// entries from BOTH backends so a deleted server doesn't reappear via
// the address-book half of the composite source. Transient broadcast
// rows have no persistent backing — remove for those is a no-op.
//
// Duplicate matching: prefer parsed netadr equality (handles "host:port"
// vs "host" vs raw IP variants) and fall back to case-insensitive
// trimmed text compare when parsing fails for either side.

#define SB_ADDRBOOK_SLOTS  16
#define SB_FAV_FILE        "servers.lst"

static serverslot_t *SB_GetSelectedSlot(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted)
        return NULL;
    return UI_GetServerSlot(sb_sorted[sb_selected]);
}

// Trim leading/trailing whitespace (in place). Returns pointer to first
// non-whitespace character within `buf`.
static char *sb_trim_ws(char *buf)
{
    char *p = buf;
    while (*p == ' ' || *p == '\t') p++;
    char *end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';
    return p;
}

// Compare an existing favorite text entry against the candidate.
// Pure case-insensitive trimmed text compare — no DNS, no netadr
// resolution, no surprises. `slot->hostname` for favorites loaded from
// servers.lst / adrN always stores the verbatim original text
// (servers.c:462), so this compares the user's exact original string
// against itself when removing a row, and exact-against-exact when
// add-side dedup checks for "same string written twice". The
// `cand_adr` parameter is reserved for future use and currently
// unused — earlier shapes that consulted netadr equality misfired on
// ISP DNS catch-all hijacking and on subtle slot-source asymmetries
// between Add (q2servers binary IP) and Del (DNS-resolved IP).
static bool sb_addr_matches(const char *existing_str,
                            const char *cand_str,
                            const netadr_t *cand_adr)
{
    (void)cand_adr;  /* reserved; see header comment */
    if (!existing_str || !*existing_str || !cand_str || !*cand_str)
        return false;
    char e[128], c[128];
    Q_strlcpy(e, existing_str, sizeof(e));
    Q_strlcpy(c, cand_str,     sizeof(c));
    return Q_stricmp(sb_trim_ws(e), sb_trim_ws(c)) == 0;
}

// Find the first adrN slot whose value matches the candidate.
// Returns -1 if not present.
static int sb_addrbook_find(const char *cand_str, const netadr_t *cand_adr)
{
    for (int i = 0; i < SB_ADDRBOOK_SLOTS; i++) {
        char name[16];
        Q_snprintf(name, sizeof(name), "adr%d", i);
        cvar_t *var = Cvar_FindVar(name);
        if (!var || !var->string[0])
            continue;
        if (sb_addr_matches(var->string, cand_str, cand_adr))
            return i;
    }
    return -1;
}

// Clear every adrN cvar that matches the candidate. Returns number cleared.
static int sb_addrbook_clear_matching(const char *cand_str,
                                      const netadr_t *cand_adr)
{
    int cleared = 0;
    for (int i = 0; i < SB_ADDRBOOK_SLOTS; i++) {
        char name[16];
        Q_snprintf(name, sizeof(name), "adr%d", i);
        cvar_t *var = Cvar_FindVar(name);
        if (!var || !var->string[0])
            continue;
        if (sb_addr_matches(var->string, cand_str, cand_adr)) {
            Cvar_Set(name, "");
            cleared++;
        }
    }
    return cleared;
}

// Read servers.lst into a normalized buffer (LF-only line endings, no CR).
// Returns Z_Malloc'd buffer with NUL terminator and *out_len bytes written
// (NUL not counted). Caller frees with Z_Free. Returns NULL when the file
// is missing or empty after normalization.
//
// Why normalize on read: the prior implementation read the file raw (with
// whatever line endings were on disk) and re-wrote it through the
// FS_FLAG_TEXT path, which appends a CR before every LF. When the source
// already had \r\n endings — which APPEND+TEXT mode also produces on
// Windows — the rewrite turned every \r\n into \r\r\n. ParsePlain in
// upstream servers.c only strips ONE \r before \n, leaving "addr\r" which
// fails NET_StringToAdr → Favorites display loaded 0 slots after any Del.
// Normalizing on read + writing raw (without FS_FLAG_TEXT) keeps line
// endings under our control end-to-end.
static char *sb_servers_lst_load(int *out_len)
{
    *out_len = 0;
    void *raw;
    int rlen = FS_LoadFileEx(SB_FAV_FILE, &raw, FS_PATH_BASE, TAG_FILESYSTEM);
    if (rlen < 0)
        return NULL;
    char *out = Z_Malloc((size_t)rlen + 1);
    int olen = 0;
    for (int i = 0; i < rlen; i++) {
        char c = ((char *)raw)[i];
        if (c == '\r')
            continue;        /* drop all CRs — keep LF-only */
        out[olen++] = c;
    }
    out[olen] = '\0';
    FS_FreeFile(raw);
    *out_len = olen;
    return out;
}

// Write `buf` (assumed LF-only) to servers.lst as raw bytes without any
// text-mode line-ending translation. Returns true on success.
static bool sb_servers_lst_save_raw(const char *buf, int len)
{
    qhandle_t f;
    /* the favorites store is GLOBAL: always the baseq2 copy.  Write and
     * close results are CHECKED - an ignored short write here reported
     * success over a truncated favorites file (Codex round-2 B1). */
    if (FS_OpenFile(SB_FAV_FILE, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0)
        return false;
    bool ok = (len <= 0) || FS_Write(buf, len, f) == len;
    if (FS_CloseFile(f) < 0)
        ok = false;
    return ok;
}

// Returns true if any non-comment line in servers.lst matches the candidate.
static bool sb_servers_lst_contains(const char *cand_str,
                                    const netadr_t *cand_adr)
{
    int len;
    char *data = sb_servers_lst_load(&len);
    if (!data)
        return false;
    bool found = false;
    int i = 0;
    while (i < len && !found) {
        int j = i;
        while (j < len && data[j] != '\n') j++;
        int ll = j - i;
        char line[256];
        if (ll >= (int)sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, data + i, ll);
        line[ll] = '\0';
        char *p = sb_trim_ws(line);
        if (*p && *p != '#' && *p != '/') {
            if (sb_addr_matches(p, cand_str, cand_adr))
                found = true;
        }
        i = j;
        if (i < len && data[i] == '\n') i++;
    }
    Z_Free(data);
    return found;
}

// Append a single address line to servers.lst.
//
// Reads the existing file, normalizes line endings, appends the new
// entry with a LF terminator, and rewrites the file via raw write. This
// repairs any pre-existing \r\r\n corruption (from the earlier buggy
// remove path) the first time it runs. Returns true on success.
static bool sb_servers_lst_append(const char *addr_str)
{
    int olen;
    char *data = sb_servers_lst_load(&olen);
    int addr_len = (int)strlen(addr_str);
    /* Need room for: existing data + optional separating \n + addr + \n */
    int cap = (data ? olen : 0) + 2 + addr_len;
    char *out = Z_Malloc((size_t)cap + 1);
    int wlen = 0;
    if (data && olen > 0) {
        memcpy(out, data, olen);
        wlen = olen;
        if (out[wlen - 1] != '\n')
            out[wlen++] = '\n';
    }
    memcpy(out + wlen, addr_str, addr_len);
    wlen += addr_len;
    out[wlen++] = '\n';
    if (data) Z_Free(data);

    bool ok = sb_servers_lst_save_raw(out, wlen);
    Z_Free(out);
    return ok;
}

/* forward declarations for the transaction below (their definitions follow) */
static char *sb_servers_lst_load(int *out_len);
static char *sb_trim_ws(char *str);
static bool sb_addr_matches(const char *existing_str, const char *cand_str,
                            const netadr_t *cand_adr);

/* ==========================================================================
 * FAVORITES MIGRATION - ONE FAIL-SAFE TRANSACTION (Codex round-2 B1).
 *
 * History: favorites were read and written through the normal search path,
 * so each mod dir accumulated its own servers.lst which shadowed the global
 * one (PO, 2026-08-06).  The healing merge below moves a mod copy's unique
 * addresses into the global file - and it must be UNABLE to lose data:
 * the union is built fully in memory with the browser's own address
 * comparator, written to a temporary file in the BASE path with every
 * result checked, read back and verified byte-identically, atomically
 * published, and ONLY THEN is the mod-local source removed.  Any earlier
 * failure leaves both files untouched and a later retry is allowed.
 * ========================================================================== */

/* one-shot failure injection for the migration fixture */
static int sb_mig_fail_stage;
static bool sb_mig_inject_(int stage)
{
    if (sb_mig_fail_stage != stage)
        return false;
    sb_mig_fail_stage = 0;
    return true;
}

#define SB_MIG_OK              0
#define SB_MIG_FAIL_PRESERVED  1   /* nothing published, nothing lost */
#define SB_MIG_FAIL_SOURCE     2   /* union published, source not yet removed */

/* The transaction core over EXPLICIT storage paths.  Production adapts it
 * to the live global list; the fixture runs the same core against its OWN
 * disposable files, so the player's servers.lst is unreachable from the
 * failure matrix BY CONSTRUCTION (Codex round-3 B2). */
static int sb_migrate_transaction_paths_(const char *mod_buf,
                                         const char *global_path,
                                         const char *tmp_path,
                                         unsigned path_flags,
                                         const char *source_remove_path,
                                         int *out_added)
{
    int result = SB_MIG_FAIL_PRESERVED;
    *out_added = 0;

    /* load + LF-normalize the global list at the given path */
    int blen = 0;
    char *base = NULL;
    {
        void *raw;
        int rlen = FS_LoadFileEx(global_path, &raw, path_flags, TAG_FILESYSTEM);
        if (rlen >= 0) {
            base = Z_Malloc((size_t)rlen + 1);
            for (int i = 0; i < rlen; i++) {
                char c = ((char *)raw)[i];
                if (c != '\r')
                    base[blen++] = c;
            }
            base[blen] = 0;
            FS_FreeFile(raw);
        }
    }

    /* --- the complete union, in memory, BEFORE any write --- */
    size_t cap = (size_t)(base ? blen : 0) + strlen(mod_buf) + 8;
    char *uni = Z_Malloc(cap + 1);
    int ulen = 0;
    if (base && blen > 0) {
        memcpy(uni, base, blen);
        ulen = blen;
        if (uni[ulen - 1] != '\n')
            uni[ulen++] = '\n';
    }
    if (base)
        Z_Free(base);

    int added = 0;
    const char *ctx = mod_buf;
    while (*ctx) {
        const char *ls = ctx;
        const char *nl = strchr(ctx, '\n');
        size_t ll = nl ? (size_t)(nl - ls) : strlen(ls);
        ctx = nl ? nl + 1 : ls + ll;

        char line[256];
        if (ll >= sizeof(line))
            ll = sizeof(line) - 1;
        memcpy(line, ls, ll);
        line[ll] = 0;
        char *pl = sb_trim_ws(line);
        if (!*pl || *pl == '#' || *pl == '/')
            continue;

        /* semantic dedup against the union built so far, with the SAME
         * comparator the browser itself uses (sb_addr_matches) */
        bool dup = false;
        int i2 = 0;
        while (i2 < ulen && !dup) {
            int j2 = i2;
            while (j2 < ulen && uni[j2] != '\n')
                j2++;
            char ex[256];
            int el = j2 - i2;
            if (el >= (int)sizeof(ex))
                el = sizeof(ex) - 1;
            memcpy(ex, uni + i2, el);
            ex[el] = 0;
            char *ep = sb_trim_ws(ex);
            if (*ep && *ep != '#' && *ep != '/'
                && sb_addr_matches(ep, pl, NULL))
                dup = true;
            i2 = j2 + (j2 < ulen ? 1 : 0);
        }
        if (dup)
            continue;

        size_t pll = strlen(pl);
        if ((size_t)ulen + pll + 2 > cap)
            break;                        /* cannot happen; hard guard */
        memcpy(uni + ulen, pl, pll);
        ulen += (int)pll;
        uni[ulen++] = '\n';
        added++;
    }
    uni[ulen] = 0;

    /* --- temp write in the BASE path, every result checked --- */
    qhandle_t f = 0;
    if (sb_mig_inject_(1)
        || FS_OpenFile(tmp_path, &f, FS_MODE_WRITE | path_flags) < 0 || !f) {
        if (f)
            FS_CloseFile(f);
        goto out;
    }
    if (sb_mig_inject_(2)
        || (ulen > 0 && FS_Write(uni, ulen, f) != ulen)) {
        FS_CloseFile(f);
        FS_RemoveFileEx(tmp_path, path_flags);
        goto out;
    }
    if (sb_mig_inject_(3)) {
        FS_CloseFile(f);
        FS_RemoveFileEx(tmp_path, path_flags);
        goto out;
    }
    if (FS_CloseFile(f) < 0) {
        FS_RemoveFileEx(tmp_path, path_flags);
        goto out;
    }

    /* --- read back and verify byte identity --- */
    {
        void *chk = NULL;
        int clen = FS_LoadFileEx(tmp_path, &chk, path_flags, TAG_FILESYSTEM);
        bool okv = (clen == ulen)
                && (ulen == 0 || (chk && memcmp(chk, uni, (size_t)ulen) == 0));
        if (chk)
            FS_FreeFile(chk);
        if (sb_mig_inject_(4) || !okv) {
            FS_RemoveFileEx(tmp_path, path_flags);
            goto out;
        }
    }

    /* --- atomic publish --- */
    if (sb_mig_inject_(5)
        || FS_ReplaceFileEx(tmp_path, global_path, path_flags) != 0) {
        FS_RemoveFileEx(tmp_path, path_flags);
        goto out;
    }

    /* --- only after a verified publication may the source disappear --- */
    if (source_remove_path) {
        if (sb_mig_inject_(6)
            || FS_RemoveFileEx(source_remove_path, 0) != 0) {
            result = SB_MIG_FAIL_SOURCE;  /* published; retry finishes cleanup */
            goto out;
        }
    }
    result = SB_MIG_OK;
out:
    Z_Free(uni);
    *out_added = added;
    return result;
}

/* Production adapter: the live global list in the BASE path. */
static int sb_migrate_transaction_(const char *mod_buf,
                                   const char *source_remove_path,
                                   int *out_added)
{
    return sb_migrate_transaction_paths_(mod_buf, SB_FAV_FILE,
                                         "servers.lst.tmp", FS_PATH_BASE,
                                         source_remove_path, out_added);
}

static char sb_mig_done_game[MAX_QPATH];   /* success latch */
static char sb_mig_tried_game[MAX_QPATH];  /* per-session attempt latch */

static void sb_servers_lst_migrate_(bool explicit_retry)
{
    const char *game = Cvar_VariableString("game");

    if (!game[0] || !strcmp(game, BASEGAME))
        return;                          /* base IS the store: nothing shadows */
    if (!strcmp(sb_mig_done_game, game))
        return;
    /* the draw path may not hammer a failing disk every frame; an explicit
     * Refresh retries */
    if (!explicit_retry && !strcmp(sb_mig_tried_game, game))
        return;
    Q_strlcpy(sb_mig_tried_game, game, sizeof(sb_mig_tried_game));

    void *raw;
    int rlen = FS_LoadFileEx(SB_FAV_FILE, &raw, FS_PATH_GAME | FS_TYPE_REAL,
                             TAG_FILESYSTEM);
    if (rlen < 0) {
        Q_strlcpy(sb_mig_done_game, game, sizeof(sb_mig_done_game));
        return;                          /* no mod copy: already clean */
    }

    char *mod = Z_Malloc((size_t)rlen + 1);
    int mlen = 0;
    for (int i = 0; i < rlen; i++) {
        char c = ((char *)raw)[i];
        if (c != '\r')
            mod[mlen++] = c;
    }
    mod[mlen] = 0;
    FS_FreeFile(raw);

    int added = 0;
    int r = sb_migrate_transaction_(mod, SB_FAV_FILE, &added);
    Z_Free(mod);

    bool ru = CL_RussianDisplayEnabled();
    if (r == SB_MIG_OK) {
        Q_strlcpy(sb_mig_done_game, game, sizeof(sb_mig_done_game));
        Com_Printf(ru ? "Избранное: %d адрес(ов) перенесено из %s/%s в глобальный список.\n"
                      : "Favorites: migrated %d address(es) from %s/%s into the global list.\n",
                   added, game, SB_FAV_FILE);
    } else if (r == SB_MIG_FAIL_SOURCE) {
        Com_WPrintf(ru ? "Избранное: список объединён, но %s/%s не удалось убрать — повтор при следующем Обновить.\n"
                       : "Favorites: union published, but %s/%s could not be removed - will retry on Refresh.\n",
                    game, SB_FAV_FILE);
    } else {
        Com_WPrintf(ru ? "Избранное: перенос из %s/%s не удался — оба файла сохранены, повтор при следующем Обновить.\n"
                       : "Favorites: migration from %s/%s failed - both files preserved, retry on Refresh.\n",
                    game, SB_FAV_FILE);
    }
}

// Rewrite servers.lst, dropping every line that matches the candidate.
// Comments and blank lines are preserved verbatim. Returns the number
// of removed lines (0 if file missing or no matches).
static int sb_servers_lst_remove(const char *cand_str,
                                 const netadr_t *cand_adr)
{
    int len;
    char *data = sb_servers_lst_load(&len);
    if (!data)
        return 0;
    char *out = Z_Malloc((size_t)len + 1);
    int olen = 0, removed = 0, i = 0;

    while (i < len) {
        int j = i;
        while (j < len && data[j] != '\n') j++;
        int line_len = j - i;

        /* extract trimmed content for matching only */
        char line[256];
        int ll = line_len;
        if (ll >= (int)sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, data + i, ll);
        line[ll] = '\0';
        char *p = sb_trim_ws(line);

        bool keep = true;
        if (*p && *p != '#' && *p != '/') {
            if (sb_addr_matches(p, cand_str, cand_adr)) {
                keep = false;
                removed++;
            }
        }
        if (keep) {
            memcpy(out + olen, data + i, line_len);
            olen += line_len;
            if (j < len && data[j] == '\n')
                out[olen++] = '\n';
        }
        i = j;
        if (i < len && data[i] == '\n') i++;
    }
    Z_Free(data);

    if (removed > 0) {
        if (!sb_servers_lst_save_raw(out, olen))
            removed = 0;
    }
    Z_Free(out);
    return removed;
}

/* Q2PRO-X 2026-04-26 follow-up: action predicate for the detail
 * favorite button.  Originally the button label / mouse / keyboard
 * paths all gated on `sb_current_source == SB_SOURCE_FAVORITES`,
 * which meant a server already in persistent favorites but viewed
 * from q2servers / LAN / Custom would still show "Add to Fav" and
 * print "already exists" on click.  Switching to membership-based
 * gating keeps the Favorites-source remove behaviour and adds
 * remove-from-other-sources.  Both backends are checked because
 * favorites can live in either `servers.lst` or the address-book
 * `adrN` slots. */
static bool SB_SlotIsPersistentFavorite(serverslot_t *slot)
{
    if (!slot)
        return false;
    sb_servers_lst_migrate_(false);
    const char *addr = SB_GetAddress(slot);
    if (!addr || !*addr)
        return false;
    return sb_addrbook_find(addr, &slot->address) >= 0 ||
           sb_servers_lst_contains(addr, &slot->address);
}

static bool SB_SelectedIsPersistentFavorite(void)
{
    return SB_SlotIsPersistentFavorite(SB_GetSelectedSlot());
}

static bool SB_SelectedFavActionRemoves(void)
{
    return sb_current_source == SB_SOURCE_FAVORITES ||
           SB_SelectedIsPersistentFavorite();
}

static void SB_AddFavoriteSelected(void)
{
    serverslot_t *slot = SB_GetSelectedSlot();
    if (!slot)
        return;
    const char *addr = SB_GetAddress(slot);
    if (!addr || !*addr)
        return;

    /* Q2PRO-X 2026-04-26: localize browser-owned console messages.
     * `Address Book`, file paths, and the cvar / command tokens stay
     * raw because they're identifiers. */
    bool ru = CL_RussianDisplayEnabled();

    /* Skip if the entry already exists in either persistent backend. */
    if (sb_addrbook_find(addr, &slot->address) >= 0) {
        Com_Printf(ru ? "Избранное: \"%s\" уже есть в Address Book.\n"
                      : "Favorites: \"%s\" already in Address Book.\n", addr);
        return;
    }
    if (sb_servers_lst_contains(addr, &slot->address)) {
        Com_Printf(ru ? "Избранное: \"%s\" уже есть в %s.\n"
                      : "Favorites: \"%s\" already in %s.\n", addr, SB_FAV_FILE);
        return;
    }

    if (sb_servers_lst_append(addr))
        Com_Printf(ru ? "Избранное: \"%s\" добавлен в %s.\n"
                      : "Favorites: added \"%s\" to %s.\n", addr, SB_FAV_FILE);
    else
        Com_Printf(ru ? "Избранное: не удалось записать %s.\n"
                      : "Favorites: failed to write %s.\n", SB_FAV_FILE);
}

static void SB_RemoveFavoriteSelected(void)
{
    serverslot_t *slot = SB_GetSelectedSlot();
    if (!slot)
        return;
    const char *addr = SB_GetAddress(slot);
    if (!addr || !*addr)
        return;

    int file_removed = sb_servers_lst_remove(addr, &slot->address);
    int adr_cleared  = sb_addrbook_clear_matching(addr, &slot->address);

    bool ru = CL_RussianDisplayEnabled();

    if (file_removed == 0 && adr_cleared == 0) {
        /* The selected row only exists in transient broadcast state. */
        Com_Printf(ru ? "Избранное: \"%s\" не найден в постоянном хранилище (только broadcast).\n"
                      : "Favorites: \"%s\" not in persistent storage (broadcast only).\n", addr);
        return;
    }

    Com_Printf(ru ? "Избранное: \"%s\" удален (%d из %s, %d adrN slot%s).\n"
                  : "Favorites: removed \"%s\" (%d from %s, %d adrN slot%s).\n",
               addr, file_removed, SB_FAV_FILE,
               adr_cleared, adr_cleared == 1 ? "" : "s");

    /* When viewing Favorites, refresh immediately so the row disappears
     * without reopening the browser. */
    if (sb_current_source == SB_SOURCE_FAVORITES)
        SB_DoRefreshAll();
}

static cvar_t *cl_slot_watch, *cl_slot_interval, *cl_slot_auto;

// One watched address, independent of browser rows (which are rebuilt on
// refresh). Only a matching response may change availability.
static struct {
    bool active, open, countdown, confirm, verified;
    netadr_t address;
    unsigned started, sent, replied, ready;
    int ping;
    char map[MAX_QPATH];
} watch;

static bool SB_WatchFull(const netadr_t *address)
{
    if (!cl_slot_watch || !cl_slot_watch->integer || NET_IsLocalAddress(address) ||
        address->type == NA_BROADCAST || address->type == NA_UNSPECIFIED) return false;
    if (watch.active && NET_IsEqualAdr(address,&watch.address)) {
        watch.active = false;
        return true;
    }
    memset(&watch,0,sizeof(watch));
    watch.active = true;
    watch.address = *address;
    watch.started = watch.replied = cls.realtime;
    watch.sent = cls.realtime - 30000;
    return true;
}

static bool watch_menu(void)
{
    return cls.state == ca_disconnected && !sb_visible && cls.key_dest == KEY_MENU &&
           uis.activeMenu && uis.activeMenu == UI_FindMenu("main") &&
           (!sv_running || !sv_running->integer) && cls.active == ACT_ACTIVATED;
}

static void watch_join(void)
{
    netadr_t address=watch.address;
    watch.active=false;
    sb_visible=false;
    CL_ConnectAddress(&address,NULL);
    IN_Activate();
}

bool SB_WatchReply(const netadr_t *address, const char *info, int players, unsigned sent)
{
    if (!watch.active || !NET_IsEqualAdr(address,&watch.address) || sent!=watch.sent) return false;
    const char *value=Info_ValueForKey(info,"maxclients");
    if (!COM_IsUint(value)) return false;
    int limit=Q_atoi(value);
    if (limit<1 || limit>MAX_CLIENTS || players<0) return false;
    watch.replied=cls.realtime;
    watch.ping=cls.realtime-sent;
    Q_strlcpy(watch.map,Info_ValueForKey(info,"mapname"),sizeof(watch.map));
    for (char *p=watch.map;*p;p++) if ((byte)*p<32 || (byte)*p>=127) *p='?';
    watch.open=players<limit;
    watch.verified=watch.confirm && watch.open;
    if (!watch.open) watch.countdown=watch.confirm=false;
    return true;
}

void SB_WatchFrame(void)
{
    if (!watch.active) return;
    if (!cl_slot_watch->integer || cls.realtime-watch.started>=1800000 ||
        cls.realtime-watch.replied>=60000 ||
        (cls.state >= ca_connecting && NET_IsEqualAdr(&watch.address,&cls.serverAddress))) {
        watch.active=false;
        return;
    }
    unsigned interval=Q_clip(cl_slot_interval->integer,3,30)*1000;
    if (cls.realtime-watch.replied>interval+3000) watch.open=false;
    if (!watch.open || !cl_slot_auto->integer || !watch_menu()) {
        watch.countdown=watch.confirm=false;
    } else if (!watch.countdown) {
        watch.countdown=true;
        watch.ready=cls.realtime;
    } else if (cls.realtime-watch.ready>=5000) {
        if (watch.confirm && watch.verified &&
            cls.realtime-watch.replied<1000) {
            watch_join();
            return;
        }
        if (!watch.confirm) {
            watch.confirm=true;
            watch.verified=false;
            watch.sent=cls.realtime-interval;
        }
    }
    if (cls.realtime-watch.sent>=interval) {
        watch.sent=cls.realtime;
        CL_RequestWatchedStatus(&watch.address);
    }
}

bool SB_WatchFullRow(serverslot_t *slot)
{
    if (!cl_slot_watch || !cl_slot_watch->integer || slot->status!=SLOT_VALID || Key_IsDown(K_SHIFT)) return false;
    if (watch.active && watch.open && NET_IsEqualAdr(&watch.address,&slot->address))
        return false;
    const char *s=UI_GetColumn(slot->name,SB_COL_PLAYERS);
    int current,maximum;
    return s && sscanf(s,"%d/%d",&current,&maximum)==2 && maximum>0 && current>=maximum &&
           SB_WatchFull(&slot->address);
}

static void SB_DoConnect(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted) return;
    serverslot_t *slot = UI_GetServerSlot(sb_sorted[sb_selected]);
    if (!slot || slot->status == SLOT_ERROR) return;

    if (SB_WatchFullRow(slot)) return;
    CL_ConnectAddress(&slot->address, SB_GetAddress(slot));
    sb_visible = false;
    IN_Activate();
}

/* The footer Refresh/Stop toggle action. */
static void SB_DoRefreshOrStop(void)
{
    if (UI_IsServerPinging())
        UI_CancelServerRefresh();
    else
        SB_DoRefreshAll();
}

static void SB_DoRefreshAll(void)
{
    const char *args;
    if (sb_current_source == SB_SOURCE_HISTORY) {
        SB_RefreshHistory(true);
        return;
    }
    sb_servers_lst_migrate_(true);
    if (sb_current_source == SB_SOURCE_CUSTOM && cl_serverbrowser_custom_source
        && cl_serverbrowser_custom_source->string[0]) {
        args = cl_serverbrowser_custom_source->string;
    } else {
        args = sb_source_args[sb_current_source];
    }
    UI_TriggerServerRefresh(args);
}

static void SB_RefreshHistory(bool force)
{
    rh_snapshot_t snapshot;
    ui_history_server_t entries[RH_MAX_ENTRIES];

    RH_GetSnapshot(&snapshot);
    if (!force && snapshot.revision == sb_history_revision &&
        snapshot.limit == sb_history_limit)
        return;

    if (sb_selected >= 0 && sb_selected < sb_num_sorted) {
        serverslot_t *selected = UI_GetServerSlot(sb_sorted[sb_selected]);
        if (selected) {
            sb_history_restore_address = selected->address;
            sb_history_restore_valid = true;
        }
    }

    memset(entries, 0, sizeof(entries));
    for (int i = 0; i < snapshot.count; i++) {
        entries[i].address = snapshot.entries[i].address;
        Q_strlcpy(entries[i].endpoint, snapshot.entries[i].endpoint,
                  sizeof(entries[i].endpoint));
        Q_strlcpy(entries[i].gamedir, snapshot.entries[i].gamedir,
                  sizeof(entries[i].gamedir));
        Q_strlcpy(entries[i].last_played_utc,
                  snapshot.entries[i].last_played_utc,
                  sizeof(entries[i].last_played_utc));
        Q_strlcpy(entries[i].last_played_local,
                  snapshot.entries[i].last_played_local,
                  sizeof(entries[i].last_played_local));
    }
    UI_TriggerServerHistory(entries, snapshot.count);
    sb_history_revision = snapshot.revision;
    sb_history_limit = snapshot.limit;
    sb_num_sorted = 0;
}

static void SB_DoRefreshSelected(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted) return;
    // Q2PRO-X fix: UI_RefreshServerSlot updates slot->timestamp to the
    // current event time before sending the status request. Without that
    // update, the response's ping calculation uses the stale original
    // timestamp and ends up saturated at 999, which moves the slot to a
    // completely different position when the user is sorting by ping.
    // The user perceives this as the selected server "disappearing".
    UI_RefreshServerSlot(sb_sorted[sb_selected]);
}

static void SB_DoCopyAddress(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted) return;
    serverslot_t *slot = UI_GetServerSlot(sb_sorted[sb_selected]);
    if (!slot) return;

    const char *addr = SB_GetAddress(slot);
    extern const vid_driver_t *vid;
    if (vid && vid->set_clipboard_data)
        vid->set_clipboard_data(addr);
}

static void SB_DoCopyAll(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted) return;
    serverslot_t *slot = UI_GetServerSlot(sb_sorted[sb_selected]);
    if (!slot) return;

    char buf[4096];
    int len = 0;

    // Server info
    char *name = UI_GetColumn(slot->name, SB_COL_NAME);
    char *mod = UI_GetColumn(slot->name, SB_COL_MOD);
    char *map = UI_GetColumn(slot->name, SB_COL_MAP);
    char *players = UI_GetColumn(slot->name, SB_COL_PLAYERS);
    char *ping = UI_GetColumn(slot->name, SB_COL_RTT);

    /* Q2PRO-X 2026-04-26: localize the field labels in RU mode.  Values
     * (server-provided) stay raw — never reinterpreted as UTF-8. */
    len += Q_snprintf(buf + len, sizeof(buf) - len,
        "%s %s\n%s %s\n%s %s\n%s %s\n%s %s\n%s %s\n",
        sb_L_clip_server(),  name ? name : "?",
        sb_L_clip_address(), SB_GetAddress(slot),
        sb_L_clip_mod(),     mod ? mod : "?",
        sb_L_clip_map(),     map ? map : "?",
        sb_L_clip_players(), players ? players : "?",
        sb_L_clip_ping(),    ping ? ping : "?");

    // Rules
    if (slot->numRules > 0) {
        len += Q_snprintf(buf + len, sizeof(buf) - len, "\n%s\n", sb_L_clip_rules());
        for (int i = 0; i < slot->numRules && len < (int)sizeof(buf) - 64; i++) {
            char *key = UI_GetColumn(slot->rules[i], 0);
            char *val = UI_GetColumn(slot->rules[i], 1);
            len += Q_snprintf(buf + len, sizeof(buf) - len, "  %s = %s\n",
                             key ? key : "?", val ? val : "?");
        }
    }

    // Players
    if (slot->numPlayers > 0) {
        len += Q_snprintf(buf + len, sizeof(buf) - len, "\n%s\n", sb_L_clip_players());
        for (int i = 0; i < slot->numPlayers && len < (int)sizeof(buf) - 128; i++) {
            char *score = UI_GetColumn(slot->players[i], 0);
            char *pp = UI_GetColumn(slot->players[i], 1);
            char *pname = UI_GetColumn(slot->players[i], 2);
            len += Q_snprintf(buf + len, sizeof(buf) - len, "  %s  %s%s  %s%s\n",
                             pname ? pname : "?",
                             sb_L_clip_pscore(), score ? score : "?",
                             sb_L_clip_pping(),  pp ? pp : "?");
        }
    }

    extern const vid_driver_t *vid;
    if (vid && vid->set_clipboard_data)
        vid->set_clipboard_data(buf);
}

static void SB_DoSetRcon(void)
{
    if (sb_selected < 0 || sb_selected >= sb_num_sorted) return;
    serverslot_t *slot = UI_GetServerSlot(sb_sorted[sb_selected]);
    if (!slot || slot->status == SLOT_ERROR) return;

    const char *addr = SB_GetAddress(slot);
    Cvar_Set("rcon_address", addr);
    bool ru = CL_RussianDisplayEnabled();
    Com_Printf(ru ? "rcon_address установлен в \"%s\"\n"
                  : "rcon_address set to \"%s\"\n", addr);
    Com_Printf(ru ? "Используй: rcon_password <pass>, затем rcon <command>\n"
                  : "Use: rcon_password <pass>, then rcon <command>\n");
}

// Word-wrap text drawing
static void SB_DrawTextWrap(int x, int y, int max_w, int max_h,
                            const char *text, uint32_t color, int font_pic)
{
    const int CW = CONCHAR_WIDTH;
    const int CH = CONCHAR_HEIGHT;
    int max_chars = max_w / CW;
    if (max_chars < 1) max_chars = 1;
    int dy = y;

    while (*text && dy + CH <= y + max_h) {
        // Find line break or end
        const char *nl = strchr(text, '\n');
        int line_len = nl ? (int)(nl - text) : (int)strlen(text);

        // Word-wrap within line
        while (line_len > 0 && dy + CH <= y + max_h) {
            int chunk = line_len;
            if (chunk > max_chars) {
                // Find last space before max_chars
                chunk = max_chars;
                for (int i = max_chars - 1; i > 0; i--) {
                    if (text[i] == ' ') { chunk = i; break; }
                }
            }
            sb_set_color(color);
            /* Q2PRO-X 2026-04-26: status-bar text is browser chrome —
             * route through Iskra in modern mode, stock conchars in
             * legacy.  Cell stride preserved at CW. */
            sb_draw_chrome_glyphs(x, dy, chunk, text, font_pic);
            dy += CH + 2;
            text += chunk;
            line_len -= chunk;
            while (*text == ' ') { text++; line_len--; }
        }
        if (nl) text = nl + 1;
        else break;
    }
}

// =========================================================================
// Command handlers
// =========================================================================

// Track whether we've done initial refresh this session
static bool sb_initial_refresh_done;

static void SB_PasteSearch(char *(*func)(void))
{
    char *cbd, *s;

    if (!func || !sb_visible || !sb_search_focused) {
        return;
    }

    cbd = func();
    if (!cbd) {
        return;
    }

    s = cbd;
    while (*s && sb_search_len < SB_MAX_SEARCH - 1) {
        int c = *s++;

        switch (c) {
        case '\n':
        case '\r':
        case '\t':
            c = ' ';
            break;
        default:
            if (!Q_isprint(c)) {
                c = '?';
            }
            break;
        }

        sb_search_buf[sb_search_len++] = (char)c;
    }

    sb_search_buf[sb_search_len] = '\0';
    sb_scroll = 0;
    sb_selected = 0;
    Z_Free(cbd);
}

static void SB_Show(void)
{
    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
            UI_OpenMenu(UIMENU_MAIN);
        } else {
            Con_Close(true);
        }
    }

    sb_visible = true;
    IN_Activate();

    // Honor cl_serverbrowser_default_source as the requested starting
    // source on every open. This is what the cvar's name promises and
    // it makes deep-link macros work correctly — e.g. the guided menu's
    // "favorites..." item runs `set cl_serverbrowser_default_source 1;
    // serverbrowser_open_modern` and now actually lands on Favorites.
    //
    // Previously the code unconditionally forced SB_SOURCE_Q2SERVERS on
    // the first open of the session, which silently overwrote any
    // user-set value of this cvar (including macro deep-links that ran
    // `set` immediately before the open command). Default users see
    // identical behavior because the cvar's own default is 0 =
    // q2servers.
    int desired = sb_current_source;
    if (cl_serverbrowser_default_source) {
        int v = cl_serverbrowser_default_source->integer;
        if (v >= 0 && v < SB_SOURCE_COUNT)
            desired = v;
    } else if (!sb_initial_refresh_done) {
        desired = SB_SOURCE_Q2SERVERS;
    }
    if (desired != sb_current_source) {
        sb_current_source = desired;
        sb_scroll = 0;
        sb_selected = -1;
        // Source actually changed — force a refresh so the list reflects
        // the requested source instead of leftover entries from the
        // previously-viewed source.
        sb_initial_refresh_done = false;
    }

    // Auto-refresh if backend has no data (first open or data lost after
    // mod switch) OR if we just switched source above.
    if (UI_GetServerCount() == 0 || !sb_initial_refresh_done) {
        SB_DoRefreshAll();
        sb_initial_refresh_done = true;
    }
}

/* PO 2026-08-02: hand the screen and the input focus to the Network God
 * overlay.  The browser hides FIRST so its key handler stops eating input;
 * network_god_open then owns the focus. */
static void SB_OpenNetworkGod_f(void)
{
    if (sb_visible) {
        sb_visible = false;
        IN_Activate();
    }
    Cbuf_AddText(&cmd_buffer, "network_god_open\n");
}

static void SB_Toggle_f(void)
{
    if (sb_visible) {
        sb_visible = false;
        IN_Activate();
    } else {
        SB_Show();
    }
}

static void SB_Open_f(void)
{
    if (cl_serverbrowser_ui && cl_serverbrowser_ui->integer == 0) {
        Cbuf_AddText(&cmd_buffer, "pushmenu servers\n");
        return;
    }
    SB_Show();
}

static void SB_OpenModern_f(void)
{
    SB_Show();
}

static void SB_OpenLegacy_f(void)
{
    Cbuf_AddText(&cmd_buffer, "pushmenu servers\n");
}

static void SB_OpenSettingsMenu(void)
{
    sb_visible = false;
    IN_Activate();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("serverbrowser_open_modern\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_serverbrowser\n");
}

/* =========================================================================
 * MIGRATION FAILURE MATRIX (serverbrowser_migration_fixture).
 *
 * Codex round-3 B2: the matrix runs the SAME transaction core as production
 * (sb_migrate_transaction_paths_) but exclusively against FIXTURE-OWNED
 * disposable files.  The live servers.lst is unreachable BY CONSTRUCTION:
 * no code path below ever names SB_FAV_FILE or the production adapter, so a
 * crash or abort at ANY point cannot touch player data.  The fixture seeds
 * its own global list - including the empty-global case - and removes its
 * files on every exit path.
 * ========================================================================= */
#define SBMFX_GLOBAL  "servers_migfx_global.lst"
#define SBMFX_TMP     "servers_migfx_global.tmp"
#define SBMFX_SOURCE  "servers_migfx_source.lst"

static int sbmfx_asserted, sbmfx_failed;

static void sbmfx_check_(bool ok, const char *name)
{
    sbmfx_asserted++;
    if (!ok) {
        sbmfx_failed++;
        Com_Printf("SBMIG FAIL: %s\n", name);
    } else {
        Com_Printf("SBMIG ok: %s\n", name);
    }
}

static bool sbmfx_write_(const char *path, const char *buf)
{
    qhandle_t f;
    if (FS_OpenFile(path, &f, FS_MODE_WRITE) < 0)
        return false;
    int len = (int)strlen(buf);
    bool ok = (len <= 0) || FS_Write(buf, len, f) == len;
    if (FS_CloseFile(f) < 0)
        ok = false;
    return ok;
}

static char *sbmfx_read_(const char *path, int *out_len)
{
    *out_len = 0;
    void *raw;
    int rlen = FS_LoadFileEx(path, &raw, FS_TYPE_REAL, TAG_FILESYSTEM);
    if (rlen < 0)
        return NULL;
    char *out = Z_Malloc((size_t)rlen + 1);
    int olen = 0;
    for (int i = 0; i < rlen; i++) {
        char c = ((char *)raw)[i];
        if (c != '\r')
            out[olen++] = c;
    }
    out[olen] = 0;
    FS_FreeFile(raw);
    *out_len = olen;
    return out;
}

static bool sbmfx_file_equals_(const char *path, const char *want)
{
    int len = 0;
    char *b = sbmfx_read_(path, &len);
    bool eq = b && (int)strlen(want) == len && !memcmp(b, want, len);
    if (b)
        Z_Free(b);
    return eq;
}

static void sbmfx_cleanup_(void)
{
    FS_RemoveFileEx(SBMFX_GLOBAL, 0);
    FS_RemoveFileEx(SBMFX_TMP, 0);
    FS_RemoveFileEx(SBMFX_SOURCE, 0);
}

static void SB_MigrationFixture_f(void)
{
    sbmfx_asserted = sbmfx_failed = 0;
    sbmfx_cleanup_();                    /* defensive: no stale debris */

    static const char *G0 =
        "10.0.0.1:27910\n10.0.0.2:27915\n10.0.0.3:27920\n";
    /* two new TEST-NET addresses, an exact duplicate, a case/whitespace
     * variant and a comment - only the two new ones may ever be added */
    static const char *MOD =
        "192.0.2.10:27910\n10.0.0.1:27910\n# comment\n  10.0.0.2:27915  \n"
        "192.0.2.11:27915\n";
    static const char *UNION =
        "10.0.0.1:27910\n10.0.0.2:27915\n10.0.0.3:27920\n"
        "192.0.2.10:27910\n192.0.2.11:27915\n";

    int added = 0, r;

    sbmfx_check_(sbmfx_write_(SBMFX_GLOBAL, G0),
                 "seed: the fixture-owned global list is written");

    /* --- stages 1..5: nothing published, nothing lost, no temp debris --- */
    static const char *stage_name[5] = {
        "temp open", "temp write", "temp close", "read-back verify",
        "atomic replace"
    };
    for (int st = 1; st <= 5; st++) {
        sb_mig_fail_stage = st;
        r = sb_migrate_transaction_paths_(MOD, SBMFX_GLOBAL, SBMFX_TMP, 0,
                                          NULL, &added);
        char label[128];
        Q_snprintf(label, sizeof(label),
                   "stage %d (%s): fails PRESERVED", st, stage_name[st - 1]);
        sbmfx_check_(r == SB_MIG_FAIL_PRESERVED, label);
        Q_snprintf(label, sizeof(label),
                   "stage %d: the fixture global is byte-identical", st);
        sbmfx_check_(sbmfx_file_equals_(SBMFX_GLOBAL, G0), label);
        int tl = 0;
        char *t = sbmfx_read_(SBMFX_TMP, &tl);
        if (t)
            Z_Free(t);
        Q_snprintf(label, sizeof(label),
                   "stage %d: no temp file is left behind", st);
        sbmfx_check_(t == NULL, label);
    }
    sb_mig_fail_stage = 0;

    /* --- the source-delete stage: published, source kept, retry finishes --- */
    sbmfx_check_(sbmfx_write_(SBMFX_SOURCE, MOD),
                 "stage 6 setup: the fixture source file exists");
    sb_mig_fail_stage = 6;
    r = sb_migrate_transaction_paths_(MOD, SBMFX_GLOBAL, SBMFX_TMP, 0,
                                      SBMFX_SOURCE, &added);
    sbmfx_check_(r == SB_MIG_FAIL_SOURCE && added == 2,
                 "stage 6 (source delete): union PUBLISHED, exactly the 2 new addresses");
    sbmfx_check_(sbmfx_file_equals_(SBMFX_GLOBAL, UNION),
                 "stage 6: the published union is exactly base + the 2 new lines");
    {
        int sl = 0;
        char *sc = sbmfx_read_(SBMFX_SOURCE, &sl);
        if (sc)
            Z_Free(sc);
        sbmfx_check_(sc != NULL, "stage 6: the source file survives the failure");
    }

    /* retry: idempotent and the source is finally removed */
    r = sb_migrate_transaction_paths_(MOD, SBMFX_GLOBAL, SBMFX_TMP, 0,
                                      SBMFX_SOURCE, &added);
    sbmfx_check_(r == SB_MIG_OK && added == 0,
                 "retry: idempotent - no semantic duplicates added");
    sbmfx_check_(sbmfx_file_equals_(SBMFX_GLOBAL, UNION),
                 "retry: the union is unchanged");
    {
        int sl = 0;
        char *sc = sbmfx_read_(SBMFX_SOURCE, &sl);
        if (sc)
            Z_Free(sc);
        sbmfx_check_(sc == NULL, "retry: the source file is removed after success");
    }

    /* --- the EMPTY-global case: a clean install migrates correctly --- */
    FS_RemoveFileEx(SBMFX_GLOBAL, 0);
    sbmfx_check_(sbmfx_write_(SBMFX_SOURCE, "192.0.2.30:27910\n"),
                 "empty: a fresh source exists");
    r = sb_migrate_transaction_paths_("192.0.2.30:27910\n", SBMFX_GLOBAL,
                                      SBMFX_TMP, 0, SBMFX_SOURCE, &added);
    sbmfx_check_(r == SB_MIG_OK && added == 1 &&
                 sbmfx_file_equals_(SBMFX_GLOBAL, "192.0.2.30:27910\n"),
                 "empty: a missing global list is created from the source alone");

    sbmfx_cleanup_();
    Com_Printf("SBMIG RESULT: %d asserted, %d failed\n",
               sbmfx_asserted, sbmfx_failed);
}

/* =========================================================================
 * STOP / TAB-SWITCH FIXTURE (serverbrowser_stop_fixture) - Codex rounds 2-3.
 * ========================================================================= */
static int sbsfx_asserted, sbsfx_failed;

static void sbsfx_check_(bool ok, const char *name)
{
    sbsfx_asserted++;
    if (!ok) {
        sbsfx_failed++;
        Com_Printf("SBSTOP FAIL: %s\n", name);
    } else {
        Com_Printf("SBSTOP ok: %s\n", name);
    }
}

static void SB_StopFixture_f(void)
{
    sbsfx_asserted = sbsfx_failed = 0;
    int keep_source = sb_current_source;

    /* SELF-CONTAINED scan: fixture-owned synthetic TEST-NET slots via the
     * quake2:// scheme - the player's favorites are neither read nor
     * touched - and the ARMED send sink absorbs every status send, so no
     * external packet leaves the process (Codex round-3 B3). */
    static const char *SYNTH =
        "quake2://192.0.2.50:27910 quake2://192.0.2.51:27910 "
        "quake2://192.0.2.52:27910";

    UI_DebugArmSendSink(true);

    /* --- Stop ends the scan and the real frame path sends nothing more --- */
    UI_TriggerServerRefresh(SYNTH);
    sbsfx_check_(UI_IsServerPinging(),
                 "refresh: the synthetic scan is pinging");
    int rows = UI_DebugServerCount();
    sbsfx_check_(rows == 3, "refresh: exactly the 3 synthetic slots exist");
    int sends_scan = UI_DebugPingSends();
    UI_Frame(400);                       /* one live step: the sink counts */
    UI_CancelServerRefresh();
    sbsfx_check_(!UI_IsServerPinging(), "stop: the scan ends immediately");
    int sends0 = UI_DebugPingSends();
    sbsfx_check_(sends0 > sends_scan - 1,
                 "armed: the sink observed the scan's own sends");
    for (int i = 0; i < 5; i++)
        UI_Frame(400);                   /* the REAL ping-issue path */
    sbsfx_check_(UI_DebugPingSends() == sends0,
                 "stop: the real UI_Frame path sends NO further pings");
    sbsfx_check_(UI_DebugServerCount() == rows,
                 "stop: the answered rows remain in the list");

    /* --- switching a tab during a scan cancels it and re-arms the new one --- */
    UI_TriggerServerRefresh(SYNTH);
    sbsfx_check_(UI_IsServerPinging(),
                 "switch: a fresh synthetic scan is pinging again");
    sb_source_switch_is_user = false;
    sbsfx_check_(SB_TrySwitchSource(SB_SOURCE_LAN),
                 "switch: the tab switch is ACCEPTED during the scan");
    sbsfx_check_(sb_current_source == SB_SOURCE_LAN,
                 "switch: the current source is the new tab");
    sbsfx_check_(strcmp(UI_DebugGetArgs(), sb_source_args[SB_SOURCE_LAN]) == 0,
                 "switch: only the new source's args drive the machinery");
    int sends1 = UI_DebugPingSends();
    for (int i = 0; i < 5; i++)
        UI_Frame(400);
    sbsfx_check_(UI_DebugPingSends() == sends1,
                 "switch: the old synthetic scan sends nothing anymore");

    /* restore the user's browser state on EVERY exit path */
    UI_CancelServerRefresh();
    sb_current_source = keep_source;
    sb_source_switch_is_user = true;
    if (cl_serverbrowser_default_source)
        Cvar_SetInteger(cl_serverbrowser_default_source, keep_source, FROM_CODE);
    UI_DebugArmSendSink(false);

    Com_Printf("SBSTOP RESULT: %d asserted, %d failed\n",
               sbsfx_asserted, sbsfx_failed);
}

static void SB_HistoryFixture_f(void)
{
    ui_history_server_t history[3];
    int keep_source = sb_current_source;
    int sends_before, sends_after;

    sbsfx_asserted = sbsfx_failed = 0;
    memset(history, 0, sizeof(history));
    NET_StringToAdr("203.0.113.30:27910", &history[0].address, PORT_SERVER);
    NET_StringToAdr("203.0.113.31:27911", &history[1].address, PORT_SERVER);
    NET_StringToAdr("[2001:db8::32]:27912", &history[2].address, PORT_SERVER);
    Q_strlcpy(history[0].endpoint, "203.0.113.30:27910", sizeof(history[0].endpoint));
    Q_strlcpy(history[1].endpoint, "203.0.113.31:27911", sizeof(history[1].endpoint));
    Q_strlcpy(history[2].endpoint, "[2001:db8::32]:27912", sizeof(history[2].endpoint));
    Q_strlcpy(history[0].gamedir, "opentdm", sizeof(history[0].gamedir));
    Q_strlcpy(history[1].gamedir, "openffa", sizeof(history[1].gamedir));
    Q_strlcpy(history[0].last_played_utc, "2026-09-04T10:03:00Z",
              sizeof(history[0].last_played_utc));
    Q_strlcpy(history[1].last_played_utc, "2026-09-04T10:02:00Z",
              sizeof(history[1].last_played_utc));
    Q_strlcpy(history[2].last_played_utc, "2026-09-04T10:01:00Z",
              sizeof(history[2].last_played_utc));
    Q_strlcpy(history[0].last_played_local, "2026-09-04 13:03",
              sizeof(history[0].last_played_local));
    Q_strlcpy(history[1].last_played_local, "2026-09-04 13:02",
              sizeof(history[1].last_played_local));
    Q_strlcpy(history[2].last_played_local, "2026-09-04 13:01",
              sizeof(history[2].last_played_local));

    sbsfx_check_(SB_SOURCE_Q2SERVERS == 0 && SB_SOURCE_FAVORITES == 1 &&
                 SB_SOURCE_LAN == 2 && SB_SOURCE_CUSTOM == 3 &&
                 SB_SOURCE_HISTORY == 4,
                 "history: archived source IDs 0..3 are stable and History is 4");
    sbsfx_check_(sb_source_display_order[0] == SB_SOURCE_Q2SERVERS &&
                 sb_source_display_order[1] == SB_SOURCE_FAVORITES &&
                 sb_source_display_order[2] == SB_SOURCE_HISTORY &&
                 sb_source_display_order[3] == SB_SOURCE_LAN &&
                 sb_source_display_order[4] == SB_SOURCE_CUSTOM,
                 "history: visual order is q2servers/Favorites/History/LAN/Custom");
    sbsfx_check_(SB_SourceStep(SB_SOURCE_FAVORITES, 1) == SB_SOURCE_HISTORY &&
                 SB_SourceStep(SB_SOURCE_HISTORY, 1) == SB_SOURCE_LAN &&
                 SB_SourceStep(SB_SOURCE_Q2SERVERS, -1) == SB_SOURCE_CUSTOM &&
                 SB_SourceStep(SB_SOURCE_CUSTOM, 1) == SB_SOURCE_Q2SERVERS,
                 "history: keyboard stepping follows visual order and wraps");

    UI_DebugArmSendSink(true);
    sends_before = UI_DebugPingSends();
    UI_TriggerServerHistory(history, (int)q_countof(history));
    sbsfx_check_(UI_DebugServerCount() == 3 && !strcmp(UI_DebugGetArgs(), ""),
                 "history: typed Adapter creates exactly three rows without source text");
    for (int i = 0; i < 3; i++) {
        serverslot_t *slot = UI_GetServerSlot(i);
        char label[96];
        Q_snprintf(label, sizeof(label), "history: row %d retains MRU endpoint/mod/time", i);
        sbsfx_check_(slot && slot->history_entry &&
                     NET_IsEqualAdr(&slot->address, &history[i].address) &&
                     !strcmp(slot->hostname, history[i].endpoint) &&
                     !strcmp(slot->saved_gamedir, history[i].gamedir) &&
                     !strcmp(slot->saved_utc, history[i].last_played_utc) &&
                      !strcmp(slot->saved_local, history[i].last_played_local), label);
    }
    /* Exercise the backend's normal sort callback with a hostile sort column:
     * typed History must still remain in persistence-owned MRU order. */
    {
        UI_DebugSortServers();
        serverslot_t *first = UI_GetServerSlot(0);
        sbsfx_check_(first && NET_IsEqualAdr(&first->address, &history[0].address),
                     "history: backend sorting cannot destroy MRU order");
    }
    for (int i = 0; i < 20 && UI_IsServerPinging(); i++)
        UI_Frame(400);
    sends_after = UI_DebugPingSends();
    /* UI backend uses three retry stages; the frontend deliberately consumes
     * only the public send counter, not its private PING_STAGES macro. */
    sbsfx_check_(sends_after - sends_before >= 3 &&
                 sends_after - sends_before <= 9,
                 "history: refresh sends only bounded staged probes to typed rows");
    sbsfx_check_(UI_DebugServerCount() == 3,
                 "history: pinging neither adds nor reorders rows");

    UI_CancelServerRefresh();
    UI_TriggerServerRefresh("");
    UI_CancelServerRefresh();
    sb_current_source = keep_source;
    UI_DebugArmSendSink(false);
    Com_Printf("SBHISTORY RESULT: %d asserted, %d failed\n",
               sbsfx_asserted, sbsfx_failed);
}

static void SB_Refresh_f(void)
{
    SB_DoRefreshAll();
}

static void SB_Connect_f(void)
{
    SB_DoConnect();
}

static void SB_CopyAddr_f(void)
{
    SB_DoCopyAddress();
}

static void SB_SetRcon_f(void)
{
    SB_DoSetRcon();
}

static void SB_RefreshSelected_f(void)
{
    SB_DoRefreshSelected();
}

// =========================================================================
// Drawing helpers
// =========================================================================

static void SB_DrawButton(int x, int y, int w, int h,
                          const char *label, bool hover, bool active,
                          uint8_t a8, int font_pic)
{
    uint32_t bg;
    if (active)
        bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(60, 90, 60, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 70, 40, a8));
    else
        bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(50, 50, 70, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 35, 50, a8));

    R_DrawFill32(x, y, w, h, bg);
    sb_set_color(active ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(200, 200, 200, 255)));

    /* Q2PRO-X 2026-04-26: every button label is browser-owned chrome,
     * so route through the dual-atlas path.  Width math uses glyph
     * cells so Russian labels (Cyrillic = 2 UTF-8 bytes / cell) center
     * correctly. */
    SB_DrawChromeTextCenter(x, y + (h - CONCHAR_HEIGHT) / 2, w, label, font_pic);
}

/* Server-data text (raw bytes — never UTF-8 reinterpret). */
static void SB_DrawDataText(int x, int y, int max_w, const char *text,
                            uint32_t color, int font_pic)
{
    int max_chars = max_w / CONCHAR_WIDTH;
    if (max_chars < 1) max_chars = 1;
    sb_set_color(color);
    int flags = MenuColors_Custom(MENU_COLOR_WINDOW_TEXT) ? UI_IGNORECOLOR : 0;
    IFaceFont_DrawQuakeString(x, y, flags, max_chars, text, font_pic);
}

/* Browser chrome text (literal labels — Russian-aware). */
static void SB_DrawText(int x, int y, int max_w, const char *text,
                        uint32_t color, int font_pic)
{
    SB_DrawChromeText(x, y, max_w, text, color, font_pic);
}


void SB_WatchDraw(int w, int h, qhandle_t font)
{
    if (!watch.active || !cl_slot_watch->integer || (cls.key_dest&KEY_CONSOLE) ||
        (!sb_visible && !watch.open) || w<120 || h<60) return;
    bool ru=sb_lang_is_ru();
    char title[128],hint[128];
    const char *address=NET_AdrToString(&watch.address);
    const char *label=watch.open ? (ru ? "Есть место" : "Slot open") :
                                  (ru ? "Ждём место" : "Waiting for slot");
    Q_snprintf(title,sizeof(title),"%s  %s  %.20s  %d ms",label,address,watch.map,watch.ping);
    if (sb_visible)
        Q_strlcpy(hint,watch.open ? (ru ? "F8  Подключиться    F9  Отмена" : "F8  Join    F9  Cancel")
                                   : (ru ? "F9  Отмена" : "F9  Cancel"),sizeof(hint));
    else if (watch.countdown)
        Q_snprintf(hint,sizeof(hint),ru ? "Вход через %d с. Открой браузер для отмены" : "Joining in %d s. Open server browser to cancel",
                   max(0,5-(int)((cls.realtime-watch.ready)/1000)));
    else Q_strlcpy(hint,ru ? "Браузер серверов    F8  Войти    F9  Отмена" :
                              "Server browser    F8  Join    F9  Cancel",sizeof(hint));
    int width=min(448,w-6), x=(w-width)/2;
    uint32_t saved=R_GetColor();
    R_DrawFill32(x,3,width,31,MakeColor(9,17,26,238));
    SB_DrawChromeText(x+6,7,width-12,title,MenuColors_Get(MENU_COLOR_ACCENT,U32_YELLOW),font);
    SB_DrawChromeText(x+6,20,width-12,hint,MenuColors_Get(MENU_COLOR_TEXT,U32_WHITE),font);
    R_SetColor(saved);
}

// =========================================================================
// Q2PRO-X 2026-04-26: Russian chrome label helpers
// =========================================================================
//
// All browser-owned labels that the user reads are routed through these
// helpers so a future locale switch (CL_RussianDisplayEnabled flip) only
// updates one table per surface.  Identifiers (q2servers.com, LAN, POV,
// PW/AC/FULL/DOWN, dm2/mvd2) and server-provided values stay raw.

static const char *sb_L_title(void)
{ return sb_lang_is_ru() ? "Браузер серверов" : "Server Browser"; }

static const char *sb_L_pinging_suffix(void)
{ return sb_lang_is_ru() ? " (пинг...)" : " (pinging...)"; }

static const char *sb_L_search_placeholder(void)
{ return sb_lang_is_ru()
    ? "Поиск (сервер, мод, карта, адрес, игрок)..."
    : "Search (hostname, mod, map, address, player)..."; }

static const char *sb_L_source_name(sb_source_t s)
{
    bool ru = sb_lang_is_ru();
    switch (s) {
    case SB_SOURCE_Q2SERVERS:  return "q2servers.com";  /* identifier */
    case SB_SOURCE_FAVORITES:  return ru ? "Избранное" : "Favorites";
    case SB_SOURCE_HISTORY:    return ru ? "История" : "History";
    case SB_SOURCE_LAN:        return "LAN";            /* identifier */
    case SB_SOURCE_CUSTOM:     return ru ? "Свои" : "Custom";
    default:                   return "?";
    }
}

static const char *sb_L_tab_name(sb_tab_t t)
{
    bool ru = sb_lang_is_ru();
    switch (t) {
    case SB_TAB_PLAYERS:  return ru ? "Игроки"  : "Players";
    case SB_TAB_OVERVIEW: return ru ? "Обзор"   : "Overview";
    case SB_TAB_RULES:    return ru ? "Правила" : "Rules";
    default:              return "?";
    }
}

static const char *sb_L_col_name(sb_sort_col_t c)
{
    bool ru = sb_lang_is_ru();
    if (sb_current_source == SB_SOURCE_HISTORY && c == SB_SORT_NAME)
        return ru ? "Сервер" : "Server";
    if (sb_current_source == SB_SOURCE_HISTORY && c == SB_SORT_MAP)
        return ru ? "Последняя игра" : "Last played";
    switch (c) {
    case SB_SORT_NAME:    return ru ? "Сервер"   : "Hostname";
    case SB_SORT_MOD:     return ru ? "Мод"      : "Mod";
    case SB_SORT_MAP:     return ru ? "Карта"    : "Map";
    case SB_SORT_PLAYERS: return ru ? "Игроки"   : "Players";
    case SB_SORT_PING:    return ru ? "Пинг"     : "Ping";
    default:              return "?";
    }
}

/* Filters / footer / overview / status / pcols labels.  Each helper
 * returns the active-locale literal so call sites stay readable. */
static const char *sb_L_hide_empty(void)   { return sb_lang_is_ru() ? "Скрыть пустые"   : "Hide Empty"; }
static const char *sb_L_hide_full(void)    { return sb_lang_is_ru() ? "Скрыть полные"   : "Hide Full"; }
static const char *sb_L_players_only(void) { return sb_lang_is_ru() ? "С игроками"      : "Players Only"; }
static const char *sb_L_show_down(void)    { return sb_lang_is_ru() ? "Показывать down" : "Show Down"; }
static const char *sb_L_ping_lt_fmt(void)  { return sb_lang_is_ru() ? "Пинг<%d"         : "Ping<%d"; }

static const char *sb_L_connect(void)         { return sb_lang_is_ru() ? "Подключиться"   : "Connect"; }
static const char *sb_L_refresh(void)         { return sb_lang_is_ru() ? "Обновить"       : "Refresh"; }
/* The footer refresh button is a TOGGLE: while a scan runs it reads Stop and
 * one click cancels the scan (PO, 2026-08-06). */
static const char *sb_L_refresh_or_stop(void)
{
    if (UI_IsServerPinging())
        return sb_lang_is_ru() ? "Остановить" : "Stop";
    return sb_L_refresh();
}
static const char *sb_L_refresh_all(void)     { return sb_lang_is_ru() ? "Обн. все"       : "Refresh All"; }
static const char *sb_L_refresh_current(void) { return sb_lang_is_ru() ? "Обн. выбранный" : "Refresh Current"; }
static const char *sb_L_copy_addr(void)       { return sb_lang_is_ru() ? "Коп. адрес"     : "Copy Addr"; }
static const char *sb_L_copy_all(void)        { return sb_lang_is_ru() ? "Коп. все"       : "Copy All"; }
static const char *sb_L_network_god(void)     { return sb_lang_is_ru() ? "Бог сети"       : "Network God"; }

static const char *sb_L_add_to_fav(void)   { return sb_lang_is_ru() ? "В избранное" : "Add to Fav"; }
/* Q2PRO-X 2026-04-26 follow-up: parity with demo browser remove label.
 * No compact fallback — when the detail pane is too narrow the
 * existing hide-on-no-room guard hides the button entirely (the user
 * can resize / fullscreen the browser). PO requirement: never show
 * the truncated form. */
static const char *sb_L_del_from_fav(void)
{ return sb_lang_is_ru() ? "Убрать из избранного" : "Remove from Fav"; }

static const char *sb_L_overview_hostname(void) { return sb_lang_is_ru() ? "Сервер:"     : "Hostname:"; }
static const char *sb_L_overview_address(void)  { return sb_lang_is_ru() ? "Адрес/host:" : "Address/Host:"; }
static const char *sb_L_overview_mod(void)      { return sb_lang_is_ru() ? "Мод:"        : "Mod:"; }
static const char *sb_L_overview_map(void)      { return sb_lang_is_ru() ? "Карта:"      : "Map:"; }
static const char *sb_L_overview_players(void)  { return sb_lang_is_ru() ? "Игроки:"     : "Players:"; }
static const char *sb_L_overview_ping(void)     { return sb_lang_is_ru() ? "Пинг:"       : "Ping:"; }
static const char *sb_L_overview_last_local(void)
{ return sb_lang_is_ru() ? "Последняя игра:" : "Last played:"; }
static const char *sb_L_overview_stored_utc(void)
{ return sb_lang_is_ru() ? "Сохранено UTC:" : "Stored UTC:"; }

static const char *sb_L_status_idle(void)        { return sb_lang_is_ru() ? "Ожидание"   : "Idle"; }
static const char *sb_L_status_pinging(void)     { return sb_lang_is_ru() ? "Пинг..."    : "Pinging..."; }
static const char *sb_L_status_unreachable(void) { return sb_lang_is_ru() ? "Недоступен" : "Unreachable"; }
static const char *sb_L_status_online(void)      { return sb_lang_is_ru() ? "Онлайн"     : "Online"; }
static const char *sb_L_status_unknown(void)     { return sb_lang_is_ru() ? "Неизвестно" : "Unknown"; }

static const char *sb_L_pcol_score(void) { return sb_lang_is_ru() ? "Счет" : "Score"; }
static const char *sb_L_pcol_ping(void)  { return sb_lang_is_ru() ? "Пинг" : "Ping"; }
static const char *sb_L_pcol_name(void)  { return sb_lang_is_ru() ? "Имя"  : "Name"; }

static const char *sb_L_no_rules(void)        { return sb_lang_is_ru() ? "(нет правил)"     : "(no rules data)"; }
static const char *sb_L_no_players(void)      { return sb_lang_is_ru() ? "(нет игроков)"    : "(no players)"; }
static const char *sb_L_no_server(void)       { return sb_lang_is_ru() ? "Сервер не выбран" : "No server selected"; }

static const char *sb_L_hint_favorites(void)
{
    /* Q2PRO-X 2026-04-26 follow-up: hint mentions the new remove
     * label.  Note: a server can now be removed from Favorites from
     * any source, not just the Favorites tab. */
    return sb_lang_is_ru()
        ? "Перейди в другой источник, выбери сервер и нажми В избранное. "
          "Чтобы удалить — нажми Убрать из избранного на любом источнике "
          "(или внутри Избранного). "
          "Legacy: можно править servers.lst или меню Address Book. "
          "Нажми Обновить для загрузки."
        : "Switch to another source, select a server, and click Add to Fav. "
          "To remove, click Remove from Fav on any source "
          "(or inside Favorites). "
          "Legacy: edit servers.lst or use the Address Book menu. "
          "Press Refresh to load.";
}

static const char *sb_L_hint_lan(void)
{
    return sb_lang_is_ru()
        ? "Нажми Обновить, чтобы просканировать LAN через broadcast."
        : "Press Refresh to scan for LAN servers via broadcast.";
}

static const char *sb_L_hint_history(void)
{
    if (sb_history_limit == 0)
        return sb_lang_is_ru() ? "История отключена"
                               : "History is disabled";
    return sb_lang_is_ru() ? "Пока нет сыгранных удаленных серверов"
                           : "No played remote servers yet";
}

static const char *sb_L_hint_custom(void)
{
    return sb_lang_is_ru()
        ? "Задай cl_serverbrowser_custom_source в консоли, затем нажми Обновить."
        : "Set cl_serverbrowser_custom_source in console, then press Refresh.";
}

static const char *sb_L_hint_default(void)
{
    return sb_lang_is_ru() ? "Нажми Обновить, чтобы загрузить серверы."
                           : "Press Refresh to load servers.";
}

/* Clipboard labels emitted by SB_DoCopyAll. */
static const char *sb_L_clip_server(void)  { return sb_lang_is_ru() ? "Сервер:"  : "Server:"; }
static const char *sb_L_clip_address(void) { return sb_lang_is_ru() ? "Адрес:"   : "Address:"; }
static const char *sb_L_clip_mod(void)     { return sb_lang_is_ru() ? "Мод:"     : "Mod:"; }
static const char *sb_L_clip_map(void)     { return sb_lang_is_ru() ? "Карта:"   : "Map:"; }
static const char *sb_L_clip_players(void) { return sb_lang_is_ru() ? "Игроки:"  : "Players:"; }
static const char *sb_L_clip_ping(void)    { return sb_lang_is_ru() ? "Пинг:"    : "Ping:"; }
static const char *sb_L_clip_rules(void)   { return sb_lang_is_ru() ? "Правила:" : "Rules:"; }
static const char *sb_L_clip_pscore(void)  { return sb_lang_is_ru() ? "счет:"    : "score:"; }
static const char *sb_L_clip_pping(void)   { return sb_lang_is_ru() ? "пинг:"    : "ping:"; }

// =========================================================================
// Main Draw
// =========================================================================

/* Q2PRO-X 2026-04-29: refresh runtime row/header/pad metrics from
 * `cl_serverbrowser_compact`.  Called once at the top of SB_Draw so
 * the rest of the layout math reads the right packed/loose density
 * for this frame. */
static void sb_update_metrics(void)
{
    bool compact = cl_serverbrowser_compact && cl_serverbrowser_compact->integer;
    if (compact) {
        sb_row_h_runtime     = CONCHAR_HEIGHT;        /* tight rows, no top/bottom pad */
        sb_col_hdr_h_runtime = CONCHAR_HEIGHT + 2;    /* header tightens too */
        sb_pad_runtime       = 3;                     /* halve chrome breathing */
    } else {
        sb_row_h_runtime     = CONCHAR_HEIGHT + 2;
        sb_col_hdr_h_runtime = CONCHAR_HEIGHT + 4;
        sb_pad_runtime       = 6;
    }
}

void SB_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!sb_visible) return;

    if (sb_current_source == SB_SOURCE_HISTORY)
        SB_RefreshHistory(false);

    const int CW = CONCHAR_WIDTH;
    const int CH = CONCHAR_HEIGHT;

    sb_hud_scale_w = hud_width;
    sb_hud_scale_h = hud_height;

    sb_update_metrics();

    // Rebuild sorted list each frame (data changes async during pinging)
    SB_RebuildSorted();

    // Alpha — Q2PRO-X OLED follow-up (part 2): when UI alpha protection
    // is enabled, multiply the user's browser alpha by the current OLED
    // UI alpha so the whole SB widget breathes in sync with the laghax
    // HUD. SCR_OledGetUiAlpha() returns 1.0 when the subfeature is off,
    // making this a pure passthrough in that case. All the R_DrawFill32
    // calls below that derive from `a8` (background, frame, header,
    // rows, buttons, details pane) pick up the breath automatically
    // because `a8 = alpha * 255`.
    //
    // Round 3 follow-up: also cache the raw UI scale for text/frame
    // color draws. Background alpha was already breathing via `a8`, but
    // text (R_SetColor → hardcoded 255 alpha) stayed opaque, which the
    // user reported as "only the background becomes transparent".
    // `sb_cached_ui_scale` is read by `sb_set_color()` (defined at file
    // top) which is used in place of raw R_SetColor() for every text
    // and frame color draw in this function.
    sb_cached_ui_scale = SCR_OledGetUiAlpha();
    float alpha = cl_serverbrowser_alpha ? cl_serverbrowser_alpha->value : 0.85f;
    alpha *= sb_cached_ui_scale;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    uint8_t a8 = (uint8_t)(alpha * 255);
    uint8_t a8_text = (uint8_t)(sb_cached_ui_scale * 255);

    // Window geometry
    int win_w, win_h, win_x, win_y;
    if (cl_serverbrowser_fullscreen && cl_serverbrowser_fullscreen->integer) {
        win_x = 0; win_y = 0;
        win_w = hud_width; win_h = hud_height;
    } else {
        if (sb_user_w > 0 && sb_user_h > 0) {
            win_w = sb_user_w; win_h = sb_user_h;
        } else {
            win_w = hud_width * 4 / 5;
            win_h = hud_height * 4 / 5;
        }
        if (win_w < 320) win_w = 320;
        if (win_h < 200) win_h = 200;
        if (win_w > hud_width) win_w = hud_width;
        if (win_h > hud_height) win_h = hud_height;

        if (sb_user_x != SB_POS_DEFAULT && sb_user_y != SB_POS_DEFAULT) {
            win_x = sb_user_x; win_y = sb_user_y;
            if (win_x + win_w > hud_width) win_x = hud_width - win_w;
            if (win_y + win_h > hud_height) win_y = hud_height - win_h;
            if (win_x < 0) win_x = 0;
            if (win_y < 0) win_y = 0;
        } else {
            win_x = (hud_width - win_w) / 2;
            win_y = (hud_height - win_h) / 2;
        }
    }

    sb_win_x = win_x; sb_win_y = win_y;
    sb_win_w = win_w; sb_win_h = win_h;

    // Mouse in HUD coords
    int hx, hy;
    sb_get_hud_mouse(&hx, &hy);

    // -- Background --
    R_DrawFill32(win_x, win_y, win_w, win_h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 10, 15, a8)));
    // Border
    R_DrawFill32(win_x, win_y, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x, win_y + win_h - 1, win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(win_x + win_w - 1, win_y, 1, win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));

    // -- Header bar --
    R_DrawFill32(win_x + 1, win_y + 1, win_w - 2, SB_HEADER_H, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, a8)));

    // Title
    {
        const char *src_name = sb_L_source_name(sb_current_source);
        char title_buf[128];
        if (UI_IsServerPinging())
            Q_snprintf(title_buf, sizeof(title_buf), "%s [%s]%s",
                       sb_L_title(), src_name, sb_L_pinging_suffix());
        else
            Q_snprintf(title_buf, sizeof(title_buf), "%s [%s]",
                       sb_L_title(), src_name);
        if (UI_ServerListFromCache())
            Q_strlcat(title_buf, sb_lang_is_ru() ? " — список из кеша" : " — cached list", sizeof(title_buf));
        SB_DrawChromeText(win_x + SB_PAD, win_y + 3,
                          win_w - SB_PAD - CW * 12,  /* leave room for close/gear/F/refresh */
                          title_buf, MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(120, 200, 255, 255)), font_pic);
    }

    // [X] close button
    sb_close_w = CW * 3; sb_close_h = SB_HEADER_H;
    sb_close_x = win_x + win_w - sb_close_w - 2; sb_close_y = win_y + 1;
    {
        bool hover = sb_point_in_rect(hx, hy, sb_close_x, sb_close_y, sb_close_w, sb_close_h);
        R_DrawFill32(sb_close_x, sb_close_y, sb_close_w, sb_close_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(180, 50, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 30, 30, a8)));
        sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, U32_WHITE));
        sb_draw_chrome_glyphs(sb_close_x + CW, sb_close_y + 2, 1, "X", font_pic);
    }

    // [gear] settings button
    sb_cfg_w = CW * 3; sb_cfg_h = SB_HEADER_H;
    sb_cfg_x = sb_close_x - sb_cfg_w - 2; sb_cfg_y = win_y + 1;
    {
        bool hover = sb_point_in_rect(hx, hy, sb_cfg_x, sb_cfg_y, sb_cfg_w, sb_cfg_h);
        R_DrawFill32(sb_cfg_x, sb_cfg_y, sb_cfg_w, sb_cfg_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 70, 100, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8)));
        sb_draw_gear_icon(sb_cfg_x, sb_cfg_y, sb_cfg_w, sb_cfg_h,
                          hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 220, 255, 255)));
    }

    // [F] fullscreen button
    sb_fs_w = CW * 3; sb_fs_h = SB_HEADER_H;
    sb_fs_x = sb_cfg_x - sb_fs_w - 2; sb_fs_y = win_y + 1;
    {
        bool hover = sb_point_in_rect(hx, hy, sb_fs_x, sb_fs_y, sb_fs_w, sb_fs_h);
        bool fs_on = cl_serverbrowser_fullscreen && cl_serverbrowser_fullscreen->integer;
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 80, 60, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(35, 50, 35, a8));
        if (fs_on) bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(80, 100, 60, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(50, 70, 35, a8));
        R_DrawFill32(sb_fs_x, sb_fs_y, sb_fs_w, sb_fs_h, bg);
        sb_set_color(fs_on ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(200, 255, 200, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(180, 200, 180, 255)));
        sb_draw_chrome_glyphs(sb_fs_x + CW, sb_fs_y + 2, 1, "F", font_pic);
    }

    // [R] refresh button
    sb_refresh_btn_w = CW * 3; sb_refresh_btn_h = SB_HEADER_H;
    sb_refresh_btn_x = sb_fs_x - sb_refresh_btn_w - 2; sb_refresh_btn_y = win_y + 1;
    {
        bool hover = sb_point_in_rect(hx, hy, sb_refresh_btn_x, sb_refresh_btn_y, sb_refresh_btn_w, sb_refresh_btn_h);
        bool pinging = UI_IsServerPinging();
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 60, 90, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(35, 35, 55, a8));
        if (pinging) bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(110, 50, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 35, 35, a8));
        R_DrawFill32(sb_refresh_btn_x, sb_refresh_btn_y, sb_refresh_btn_w, sb_refresh_btn_h, bg);
        /* While a refresh runs this is the STOP button: one click ends the
         * scan immediately (PO, 2026-08-06). */
        sb_set_color(pinging ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 120, 100, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
        sb_draw_chrome_glyphs(sb_refresh_btn_x + CW, sb_refresh_btn_y + 2, 1,
                              pinging ? "S" : "R", font_pic);
    }

    // -- Source bar --
    int source_y = win_y + SB_HEADER_H + 2;
    sb_source_bar_y = source_y;
    {
        int sx = win_x + SB_PAD;
        for (int vi = 0; vi < SB_SOURCE_COUNT; vi++) {
            int i = sb_source_display_order[vi];
            const char *src_label = sb_L_source_name((sb_source_t)i);
            int tw = sb_glyph_count(src_label) * CW + CW * 2;
            sb_source_btns[i].x = sx;
            sb_source_btns[i].y = source_y;
            sb_source_btns[i].w = tw;
            sb_source_btns[i].h = SB_FILTER_H;

            bool active = (i == sb_current_source);
            /* Tabs stay live during a refresh: clicking one cancels the
             * scan and switches (SB_TrySwitchSource). */
            bool hover = (sb_point_in_rect(hx, hy, sx, source_y, tw, SB_FILTER_H)
                         || (sb_source_focused && i == sb_current_source));
            SB_DrawButton(sx, source_y, tw, SB_FILTER_H,
                         src_label, hover, active, a8, font_pic);
            sx += tw + 2;
        }
    }

    // -- Search bar --
    int search_y = source_y + SB_FILTER_H + 2;
    {
        int sx = win_x + SB_PAD;
        int sw = win_w - SB_PAD * 2;

        // Search background
        uint32_t search_bg = sb_search_focused ?
            MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(25, 25, 40, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(18, 18, 28, a8));
        R_DrawFill32(sx, search_y, sw, SB_SEARCH_H, search_bg);
        R_DrawFill32(sx, search_y + SB_SEARCH_H - 1, sw, 1,
                     sb_search_focused ? MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(100, 100, 160, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));

        // Label or content
        sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(120, 120, 150, 255)));
        if (sb_search_len == 0 && !sb_search_focused) {
            SB_DrawChromeText(sx + 4, search_y + 3, sw - 8,
                             sb_L_search_placeholder(),
                             MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(120, 120, 150, 255)), font_pic);
        } else {
            sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, MakeColor(220, 220, 240, 255)));
            /* Q2PRO-X 2026-04-26: search box content is locally typed
             * chrome — route through the chrome glyph path so Iskra
             * picks it up in modern mode.  Cell stride stays CW so the
             * cursor x = sx + 4 + sb_search_len * CW math below is
             * unchanged. */
            sb_draw_chrome_glyphs(sx + 4, search_y + 3, sb_search_len,
                                  sb_search_buf, font_pic);
            // Cursor
            if (sb_search_focused) {
                int cx = sx + 4 + sb_search_len * CW;
                R_DrawFill32(cx, search_y + 3, 1, CH,
                             MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, MakeColor(255, 255, 255, a8_text)));
            }
        }

        // Clear button [x] if text present
        if (sb_search_len > 0) {
            int clr_x = sx + sw - CW * 3;
            bool hover = sb_point_in_rect(hx, hy, clr_x, search_y, CW * 3, SB_SEARCH_H);
            sb_set_color(hover ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 100, 100, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(150, 100, 100, 255)));
            sb_draw_chrome_glyphs(clr_x + CW, search_y + 3, 1, "x", font_pic);
        }
    }

    // -- Filter toggles (wrap to multiple rows if needed) --
    int filter_y = search_y + SB_SEARCH_H + 2;
    int filter_total_h = SB_FILTER_H;  // will grow if wrapped
    sb_num_filter_btns = 0;
    {
        int max_fx = win_x + win_w - SB_PAD;
        int fx = win_x + SB_PAD;
        int fy = filter_y;
        struct { const char *(*L)(void); cvar_t **cv; } filters[] = {
            { sb_L_hide_empty,   &cl_serverbrowser_hide_empty },
            { sb_L_hide_full,    &cl_serverbrowser_hide_full },
            { sb_L_players_only, &cl_serverbrowser_only_players },
            { sb_L_show_down,    &cl_serverbrowser_show_down },
        };
        for (int i = 0; i < 4 && sb_num_filter_btns < SB_MAX_FILTER_BTNS; i++) {
            const char *label = filters[i].L();
            int tw = sb_glyph_count(label) * CW + CW * 2;
            if (fx + tw > max_fx && fx > win_x + SB_PAD) {
                fx = win_x + SB_PAD;
                fy += SB_FILTER_H + 2;
            }
            sb_filter_btns[sb_num_filter_btns].x = fx;
            sb_filter_btns[sb_num_filter_btns].y = fy;
            sb_filter_btns[sb_num_filter_btns].w = tw;
            sb_filter_btns[sb_num_filter_btns].h = SB_FILTER_H;
            sb_filter_btns[sb_num_filter_btns].label = label;
            sb_filter_btns[sb_num_filter_btns].cvar_ptr = filters[i].cv;

            bool hover = sb_point_in_rect(hx, hy, fx, fy, tw, SB_FILTER_H);
            bool active = (*(filters[i].cv)) && (*(filters[i].cv))->integer;
            SB_DrawButton(fx, fy, tw, SB_FILTER_H,
                         label, hover, active, a8, font_pic);
            fx += tw + 2;
            sb_num_filter_btns++;
        }

        // Max ping display
        if (cl_serverbrowser_max_ping->integer > 0) {
            char ping_buf[32];
            Q_snprintf(ping_buf, sizeof(ping_buf), sb_L_ping_lt_fmt(), cl_serverbrowser_max_ping->integer);
            if (fx + sb_glyph_count(ping_buf) * CW + 8 > max_fx && fx > win_x + SB_PAD) {
                fx = win_x + SB_PAD;
                fy += SB_FILTER_H + 2;
            }
            SB_DrawChromeText(fx + 4, fy + 2, max_fx - fx - 4, ping_buf,
                              MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(200, 200, 100, 255)), font_pic);
        }

        filter_total_h = (fy - filter_y) + SB_FILTER_H;
    }

    // -- Calculate footer height (may need multiple rows of buttons) --
    int footer_h;
    {
        const char *btn_labels[] = {
            sb_L_connect(), sb_L_refresh_or_stop(), sb_L_refresh_all(),
            sb_L_refresh_current(), sb_L_copy_addr(), sb_L_copy_all(),
            sb_L_network_god()
        };
        int btn_row_h = SB_FOOTER_H - 4;  // single button height
        int max_x = win_x + win_w - SB_PAD;
        int fx = win_x + SB_PAD;
        int rows = 1;
        for (int i = 0; i < 7; i++) {
            int bw = sb_glyph_count(btn_labels[i]) * CW + CW * 2;
            if (fx + bw > max_x && fx > win_x + SB_PAD) {
                rows++;
                fx = win_x + SB_PAD;
            }
            fx += bw + 4;
        }
        footer_h = rows * (btn_row_h + 2) + 4;
    }

    // -- Calculate status bar height (between content and footer) --
    int status_bar_h = 0;
    {
        const char *status = UI_GetServerStatus();
        if (status && status[0]) {
            int avail_w = win_w - SB_PAD * 2;
            int max_chars = avail_w / CW;
            if (max_chars < 1) max_chars = 1;
            int slen = (int)strlen(status);
            int lines = (slen + max_chars - 1) / max_chars;
            if (lines < 1) lines = 1;
            status_bar_h = lines * (CH + 2) + 2;
        }
    }

    // -- Layout: left list pane + right details pane (side-by-side), or
    // server list on top + details pane stacked below the footer --
    //
    // Q2PRO-X OLED follow-up (part 2b): the previous build simply hid the
    // details pane when the window was too narrow for side-by-side. Now,
    // if the window is tall enough, we reserve a horizontal strip BELOW
    // the footer for the details pane. If the window is ALSO too short
    // for that, the pane is hidden (last-resort fallback).
    bool show_details = cl_serverbrowser_show_details && cl_serverbrowser_show_details->integer;
    int content_y = filter_y + filter_total_h + 2;
    int content_w = win_w - 2;
    int content_h_total = win_h - (content_y - win_y) - status_bar_h - footer_h - 2;

    // Decide layout mode.
    bool show_details_side    = show_details && content_w > 500;
    bool show_details_stacked = false;
    int  stacked_details_reserve = 0;
    if (show_details && !show_details_side) {
        // Try to reserve a ~7-row strip at the bottom for a stacked pane.
        // Minimum list height kept at 80px so the server table is still
        // visible when stacked mode engages.
        stacked_details_reserve = SB_FILTER_H + (CH + 2) * 7 + SB_PAD * 2;
        int min_list_h = (CH + 2) * 3 + SB_COL_HDR_H;  // ~3 data rows + header
        if (content_h_total - stacked_details_reserve >= min_list_h) {
            show_details_stacked = true;
        } else {
            stacked_details_reserve = 0;  // too short — fall back to hidden
        }
    }

    int content_h = content_h_total - stacked_details_reserve;

    int list_w, detail_x, detail_w;
    if (show_details_side) {
        /* Q2PRO-X 2026-04-29: respect the user's splitter drag override
         * if set; otherwise fall back to the default 40% rule.  Clamp
         * keeps the list pane wide enough to be useful at narrow
         * windows. */
        if (sb_detail_w_override > 0) {
            detail_w = sb_detail_w_override;
        } else {
            detail_w = content_w * 2 / 5;
        }
        if (detail_w < SB_DETAILS_MIN_W) detail_w = SB_DETAILS_MIN_W;
        if (detail_w > content_w - SB_DETAILS_MIN_W) detail_w = content_w - SB_DETAILS_MIN_W;
        if (detail_w > content_w / 2 + content_w / 4) detail_w = content_w / 2 + content_w / 4;
        if (detail_w < SB_DETAILS_MIN_W) detail_w = SB_DETAILS_MIN_W;
        list_w = content_w - detail_w - 2;
        detail_x = win_x + 1 + list_w + 2;
    } else {
        list_w = content_w;
        detail_w = 0;
        detail_x = 0;
    }
    // Unified draw gate used by the details-pane block below: either
    // side-by-side or stacked makes the pane visible.
    show_details = show_details_side || show_details_stacked;
    /* Record splitter geometry for SB_KeyEvent / SB_MouseEvent. */
    sb_layout_side_details = show_details_side;
    sb_layout_detail_w     = detail_w;
    if (show_details_side) {
        sb_split_x = win_x + 1 + list_w;     /* the +2 px gap starts here */
        sb_split_y = content_y;
        sb_split_h = content_h;
    } else {
        sb_split_h = 0;
    }

    // Pre-compute status / footer positions so the stacked-details block
    // can reference them before the actual status/footer draw runs later.
    int status_y_early = content_y + content_h;
    int footer_y_early = status_y_early + status_bar_h;

    int list_x = win_x + 1;
    int list_y = content_y;

    // -- Column headers --
    sb_col_hdr_y = list_y;
    sb_col_hdr_h = SB_COL_HDR_H;
    {
        R_DrawFill32(list_x, list_y, list_w, SB_COL_HDR_H, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(25, 25, 45, a8)));

        // Column widths from user-adjustable percentages
        int remaining = list_w - SB_SCROLLBAR_W;
        int col_widths[SB_SORT_COUNT];
        int total_pct = 0;
        for (int i = 0; i < SB_SORT_COUNT; i++) total_pct += sb_col_pct[i];
        for (int i = 0; i < SB_SORT_COUNT; i++)
            col_widths[i] = remaining * sb_col_pct[i] / total_pct;
        // Give remainder to last column
        int used = 0;
        for (int i = 0; i < SB_SORT_COUNT - 1; i++) used += col_widths[i];
        col_widths[SB_SORT_COUNT - 1] = remaining - used;

        int cx = list_x;
        for (int i = 0; i < SB_SORT_COUNT; i++) {
            sb_col_x[i] = cx;
            sb_col_w[i] = col_widths[i];

            bool hover = sb_point_in_rect(hx, hy, cx, list_y, col_widths[i], SB_COL_HDR_H);
            bool sorted = sb_current_source != SB_SOURCE_HISTORY &&
                          ((int)sb_sort_col == i);

            if (sorted)
                R_DrawFill32(cx, list_y, col_widths[i], SB_COL_HDR_H, MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(35, 35, 60, a8)));
            else if (hover)
                R_DrawFill32(cx, list_y, col_widths[i], SB_COL_HDR_H, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 55, a8)));

            // Column name + sort arrow
            char col_label[64];
            const char *col_name = sb_L_col_name((sb_sort_col_t)i);
            if (sorted) {
                Q_snprintf(col_label, sizeof(col_label), "%s %s",
                          col_name, sb_sort_dir > 0 ? "^" : "v");
            } else {
                Q_strlcpy(col_label, col_name, sizeof(col_label));
            }

            SB_DrawChromeText(cx + 4, list_y + 2, col_widths[i] - 4, col_label,
                              sorted ? MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(200, 220, 255, 255))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(160, 160, 180, 255)),
                              font_pic);

            cx += col_widths[i];
        }
        // Separator line under headers
        R_DrawFill32(list_x, list_y + SB_COL_HDR_H - 1, list_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));
    }

    // -- Server rows --
    int rows_y = list_y + SB_COL_HDR_H;
    int rows_h = content_h - SB_COL_HDR_H;
    sb_body_x = list_x; sb_body_y = rows_y;
    sb_body_w = list_w; sb_body_h = rows_h;

    sb_visible_rows = rows_h / SB_ROW_H;
    if (sb_visible_rows < 1) sb_visible_rows = 1;

    sb_hover_row = -1;

    {
        int ry = rows_y;
        for (int vi = 0; vi < sb_visible_rows && (sb_scroll + vi) < sb_num_sorted; vi++) {
            int si = sb_scroll + vi;
            int idx = sb_sorted[si];
            serverslot_t *slot = UI_GetServerSlot(idx);
            if (!slot) continue;

            sb_row_y[vi] = ry;

            bool is_selected = (si == sb_selected);
            bool is_hover = sb_point_in_rect(hx, hy, list_x, ry, list_w - SB_SCROLLBAR_W, SB_ROW_H);
            if (is_hover) sb_hover_row = si;

            // Row background
            uint32_t row_bg;
            if (is_selected)
                row_bg = MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 50, 80, a8));
            else if (is_hover)
                row_bg = MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(25, 30, 50, a8));
            else if (cl_serverbrowser_row_colors && cl_serverbrowser_row_colors->integer && (vi & 1))
                row_bg = MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(14, 14, 20, a8));
            else
                row_bg = MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 10, 15, a8));
            R_DrawFill32(list_x, ry, list_w - SB_SCROLLBAR_W, SB_ROW_H, row_bg);

            // Row color (from slot->color for ping-based coloring)
            uint32_t text_color;
            if (slot->status == SLOT_VALID) {
                uint32_t stock = cl_serverbrowser_row_colors && cl_serverbrowser_row_colors->integer
                               ? slot->color : U32_WHITE;
                text_color = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, stock);
            } else if (slot->status == SLOT_ERROR) {
                text_color = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 100, 255));
            } else {
                text_color = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(150, 150, 150, 255)); // pending/idle
            }
            if (is_selected)
                text_color = MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, text_color);

            // Q2PRO-X 2026-04-26 follow-up: yellow star in the
            // hostname column when this server is in persistent
            // favorites — parity with the demo browser row marker.
            // One glyph cell reserved on the left of column 0.
            bool is_fav = SB_SlotIsPersistentFavorite(slot);

            // Draw columns
            for (int c = 0; c < SB_SORT_COUNT; c++) {
                char *col_text = UI_GetColumn(slot->name, c);
                if (!col_text) col_text = "???";
                int text_offset = (c == SB_SORT_NAME) ? 4 + CW : 4;
                int max_chars = (sb_col_w[c] - text_offset) / CW;
                if (max_chars < 1) max_chars = 1;
                if (c == SB_SORT_NAME) {
                    sb_set_color(is_fav ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 220, 100, 255))
                                        : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 85, 100, 255)));
                    sb_draw_chrome_glyphs(sb_col_x[c] + 2, ry + 1, 1,
                                          "*", font_pic);
                }
                sb_set_color(text_color);
                int data_flags = MenuColors_Custom(MENU_COLOR_WINDOW_TEXT) ? UI_IGNORECOLOR : 0;
                IFaceFont_DrawQuakeString(sb_col_x[c] + text_offset, ry + 1, data_flags, max_chars, col_text, font_pic);
            }

            // Badges (small colored tags after the last column)
            if (cl_serverbrowser_show_badges && cl_serverbrowser_show_badges->integer
                && slot->status == SLOT_VALID) {
                int bx = sb_col_x[SB_SORT_COUNT - 1] + sb_col_w[SB_SORT_COUNT - 1] - SB_SCROLLBAR_W;
                // Check rules for needpass
                bool has_pass = false;
                bool has_ac = false;
                for (int r = 0; r < slot->numRules; r++) {
                    char *key = UI_GetColumn(slot->rules[r], 0);
                    char *val = UI_GetColumn(slot->rules[r], 1);
                    if (key && val) {
                        if (!Q_stricmp(key, "needpass") && Q_atoi(val) >= 1)
                            has_pass = true;
                        if (!Q_stricmp(key, "anticheat") && Q_atoi(val) >= 2)
                            has_ac = true;
                    }
                }
                // Check players/max for FULL
                char *pl_str = UI_GetColumn(slot->name, SB_COL_PLAYERS);
                int cur_pl = 0, max_pl = 0;
                if (pl_str) sscanf(pl_str, "%d/%d", &cur_pl, &max_pl);
                bool is_full = (max_pl > 0 && cur_pl >= max_pl);

                // Draw badges right-to-left before scrollbar
                if (has_pass) {
                    bx -= CW * 3;
                    sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(200, 150, 50, 255)));
                    sb_draw_chrome_glyphs(bx, ry + 1, 2, "PW", font_pic);
                }
                if (has_ac) {
                    bx -= CW * 3;
                    sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(100, 200, 100, 255)));
                    sb_draw_chrome_glyphs(bx, ry + 1, 2, "AC", font_pic);
                }
                if (is_full) {
                    bx -= CW * 5;
                    sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(200, 100, 100, 255)));
                    sb_draw_chrome_glyphs(bx, ry + 1, 4, "FULL", font_pic);
                }
            } else if (cl_serverbrowser_show_badges && cl_serverbrowser_show_badges->integer
                       && slot->status == SLOT_ERROR) {
                int bx = sb_col_x[SB_SORT_COUNT - 1] + sb_col_w[SB_SORT_COUNT - 1] - SB_SCROLLBAR_W - CW * 5;
                sb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(150, 60, 60, 255)));
                sb_draw_chrome_glyphs(bx, ry + 1, 4, "DOWN", font_pic);
            }

            ry += SB_ROW_H;
        }

        // Empty state hint
        if (sb_num_sorted == 0) {
            const char *hint = NULL;
            if (sb_current_source == SB_SOURCE_FAVORITES)
                hint = sb_L_hint_favorites();
            else if (sb_current_source == SB_SOURCE_HISTORY)
                hint = sb_L_hint_history();
            else if (sb_current_source == SB_SOURCE_LAN)
                hint = sb_L_hint_lan();
            else if (sb_current_source == SB_SOURCE_CUSTOM)
                hint = sb_L_hint_custom();
            else if (!UI_IsServerPinging())
                hint = sb_L_hint_default();

            if (hint) {
                /* Q2PRO-X 2026-04-26: route through chrome wrap so RU
                 * hints word-wrap on codepoint boundaries (Cyrillic
                 * 1 cell = 2 UTF-8 bytes). */
                SB_DrawChromeTextWrap(list_x + SB_PAD, rows_y + SB_PAD,
                               list_w - SB_PAD * 2, rows_h - SB_PAD * 2,
                               hint, MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(120, 120, 150, 255)), font_pic);
            }
        }

        // Scrollbar
        if (sb_num_sorted > sb_visible_rows) {
            int sbx = list_x + list_w - SB_SCROLLBAR_W;
            int sbh = rows_h;
            sb_scroll_track_y = rows_y;
            sb_scroll_track_h = sbh;
            R_DrawFill32(sbx, rows_y, SB_SCROLLBAR_W, sbh, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(20, 20, 30, a8)));

            // Thumb
            int thumb_h = sbh * sb_visible_rows / sb_num_sorted;
            if (thumb_h < 8) thumb_h = 8;
            int thumb_y = rows_y + (sbh - thumb_h) * sb_scroll / (sb_num_sorted - sb_visible_rows);
            bool thumb_hover = sb_point_in_rect(hx, hy, sbx, thumb_y, SB_SCROLLBAR_W, thumb_h) || sb_scroll_dragging;
            R_DrawFill32(sbx + 1, thumb_y, SB_SCROLLBAR_W - 2, thumb_h,
                        thumb_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(80, 80, 120, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(50, 50, 80, a8)));
        } else {
            sb_scroll_track_y = sb_scroll_track_h = 0;
        }
    }

    // -- Details pane --
    if (show_details) {
        // Follow-up part 2b: details pane position depends on layout mode.
        // Side-by-side mode (wide window): pane is the right column of the
        // content area. Stacked mode (narrow window): pane sits below the
        // footer so it doesn't steal list height.
        int pane_x, pane_y, pane_w, pane_h;
        if (show_details_side) {
            pane_x = detail_x;
            pane_y = content_y;
            pane_w = detail_w;
            pane_h = content_h;
        } else {
            pane_x = win_x + 1;
            pane_y = footer_y_early + footer_h + 1;
            pane_w = win_w - 2;
            pane_h = stacked_details_reserve - 2;
        }

        R_DrawFill32(pane_x, pane_y, pane_w, pane_h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(12, 12, 18, a8)));
        // Left border (visible in side-by-side mode as a separator between
        // the list and the pane; in stacked mode it doubles as the pane's
        // left edge flush with the window frame).
        R_DrawFill32(pane_x, pane_y, 1, pane_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));
        /* Q2PRO-X 2026-04-29: visible draggable splitter in side-by-side
         * mode.  Brighter highlight while hovered or actively dragging
         * so the affordance is discoverable; the hit zone in
         * SB_KeyEvent is wider than the visible strip for easier grab. */
        if (show_details_side) {
            int split_hit = max(3, SB_PAD);
            bool split_hover = sb_point_in_rect(hx, hy,
                                                sb_split_x - split_hit, sb_split_y,
                                                split_hit * 2 + 2, sb_split_h);
            uint32_t split_col = (split_hover || sb_detail_split_dragging)
                               ? MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(120, 160, 220, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8));
            R_DrawFill32(sb_split_x, pane_y, 2, pane_h, split_col);
        }
        // Stacked mode also gets a visible top separator between the
        // footer buttons and the pane so the transition reads cleanly.
        if (show_details_stacked) {
            R_DrawFill32(pane_x, pane_y, pane_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));
        }

        // Tab buttons
        int tab_x = pane_x + 4;
        int tab_y = pane_y + 2;
        for (int t = 0; t < SB_TAB_COUNT; t++) {
            const char *tab_label = sb_L_tab_name((sb_tab_t)t);
            int tw = sb_glyph_count(tab_label) * CW + CW;
            sb_tab_btns[t].x = tab_x;
            sb_tab_btns[t].y = tab_y;
            sb_tab_btns[t].w = tw;
            sb_tab_btns[t].h = SB_FILTER_H;

            bool kb_focus = (sb_tab_focus == SB_TAB_FOCUS_DETAIL_START + t);
            bool hover = sb_point_in_rect(hx, hy, tab_x, tab_y, tw, SB_FILTER_H) || kb_focus;
            bool active = ((int)sb_detail_tab == t);
            SB_DrawButton(tab_x, tab_y, tw, SB_FILTER_H,
                         tab_label, hover, active, a8, font_pic);
            tab_x += tw + 2;
        }

        // Fav action button (right side of details header row).
        // Label switches by membership: if the selected server is in
        // persistent favorites (or if the active source is Favorites),
        // the button shows "Remove from Fav" / "Убрать из избранного";
        // otherwise "Add to Fav" / "В избранное".
        //
        // Single-predicate visibility (`fav_drawn`) gates ALL three concerns:
        //   - whether the button is rendered
        //   - whether the mouse hit-rect is exposed (sb_fav_btn_w > 0 if yes)
        //   - whether keyboard focus / activation includes the slot
        //
        // The button is hidden when nothing is selected OR the details pane
        // is too narrow for the button to fit alongside the tab strip
        // (`fav_x <= tab_x`). In either case `sb_fav_btn_w` is set to 0,
        // mouse hits in that area pass through, and Tab cycling skips the
        // FAV focus slot — preventing an invisible-but-actionable control.
        bool fav_visible = (sb_selected >= 0 && sb_selected < sb_num_sorted);
        /* Q2PRO-X 2026-04-26 follow-up: action / label gated on
         * membership, not the active source.  See SB_SelectedFavActionRemoves. */
        bool fav_remove_action = SB_SelectedFavActionRemoves();
        const char *fav_label = fav_remove_action
                              ? sb_L_del_from_fav() : sb_L_add_to_fav();
        int fav_w = sb_glyph_count(fav_label) * CW + CW;
        int fav_x = pane_x + pane_w - fav_w - 4;
        bool fav_drawn = fav_visible && fav_x > tab_x;
        sb_fav_btn_x = fav_x;
        sb_fav_btn_y = tab_y;
        sb_fav_btn_w = fav_drawn ? fav_w : 0;
        sb_fav_btn_h = SB_FILTER_H;
        if (fav_drawn) {
            bool fav_kb_focus = (sb_tab_focus == SB_TAB_FOCUS_FAV);
            bool fav_hover = sb_point_in_rect(hx, hy, fav_x, tab_y, fav_w, SB_FILTER_H) || fav_kb_focus;
            SB_DrawButton(fav_x, tab_y, fav_w, SB_FILTER_H,
                         fav_label, fav_hover, false, a8, font_pic);
        }

        int det_body_y = tab_y + SB_FILTER_H + 4;
        int det_body_h = pane_y + pane_h - det_body_y - 4;
        int det_body_x = pane_x + SB_PAD;
        int det_body_w = pane_w - SB_PAD * 2;

        // Get selected server data
        serverslot_t *sel_slot = NULL;
        if (sb_selected >= 0 && sb_selected < sb_num_sorted)
            sel_slot = UI_GetServerSlot(sb_sorted[sb_selected]);

        if (sel_slot) {
            switch (sb_detail_tab) {
            case SB_TAB_OVERVIEW: {
                int dy = det_body_y;
                int label_w = det_body_w * 2 / 5;
                int val_w = det_body_w - label_w;

                struct { const char *label; const char *value; } overview[8];
                int overview_count = 0;
                overview[overview_count].label = sb_L_overview_hostname();
                overview[overview_count++].value = UI_GetColumn(sel_slot->name, SB_COL_NAME);
                overview[overview_count].label = sb_L_overview_address();
                overview[overview_count++].value = SB_GetAddress(sel_slot);
                overview[overview_count].label = sb_L_overview_mod();
                overview[overview_count++].value = sel_slot->history_entry
                    ? (sel_slot->saved_gamedir[0] ? sel_slot->saved_gamedir : "baseq2")
                    : UI_GetColumn(sel_slot->name, SB_COL_MOD);
                if (sel_slot->history_entry) {
                    overview[overview_count].label = sb_L_overview_last_local();
                    overview[overview_count++].value = sel_slot->saved_local;
                    overview[overview_count].label = sb_L_overview_stored_utc();
                    overview[overview_count++].value = sel_slot->saved_utc;
                    overview[overview_count].label = sb_L_overview_map();
                    overview[overview_count++].value = sel_slot->live_map[0]
                        ? sel_slot->live_map : "???";
                } else {
                    overview[overview_count].label = sb_L_overview_map();
                    overview[overview_count++].value = UI_GetColumn(sel_slot->name, SB_COL_MAP);
                }
                overview[overview_count].label = sb_L_overview_players();
                overview[overview_count++].value = UI_GetColumn(sel_slot->name, SB_COL_PLAYERS);
                overview[overview_count].label = sb_L_overview_ping();
                overview[overview_count++].value = UI_GetColumn(sel_slot->name, SB_COL_RTT);

                for (int i = 0; i < overview_count && dy + CH < det_body_y + det_body_h; i++) {
                    SB_DrawText(det_body_x, dy, label_w, overview[i].label,
                               MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(140, 140, 170, 255)), font_pic);
                    /* Server-provided value — keep raw, never reinterpret as UTF-8. */
                    SB_DrawDataText(det_body_x + label_w, dy, val_w,
                               overview[i].value ? overview[i].value : "???",
                               MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 220, 240, 255)), font_pic);
                    dy += CH + 2;
                }

                // Status indicator
                dy += CH;
                const char *status_str;
                switch (sel_slot->status) {
                case SLOT_IDLE:    status_str = sb_L_status_idle(); break;
                case SLOT_PENDING: status_str = sb_L_status_pinging(); break;
                case SLOT_ERROR:   status_str = sb_L_status_unreachable(); break;
                case SLOT_VALID:   status_str = sb_L_status_online(); break;
                default:           status_str = sb_L_status_unknown(); break;
                }
                SB_DrawText(det_body_x, dy, det_body_w, status_str,
                           sel_slot->status == SLOT_VALID ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(100, 255, 100, 255)) :
                           sel_slot->status == SLOT_ERROR ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 100, 100, 255)) :
                           MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(200, 200, 100, 255)), font_pic);
                break;
            }

            case SB_TAB_RULES: {
                int dy = det_body_y;
                int max_lines = det_body_h / (CH + 2);
                int start = sb_detail_scroll;
                if (start > sel_slot->numRules - max_lines)
                    start = sel_slot->numRules - max_lines;
                if (start < 0) start = 0;

                int label_w = det_body_w / 2;
                int val_w = det_body_w - label_w;

                for (int i = start; i < sel_slot->numRules && dy + CH < det_body_y + det_body_h; i++) {
                    char *key = UI_GetColumn(sel_slot->rules[i], 0);
                    char *val = UI_GetColumn(sel_slot->rules[i], 1);
                    /* Server-provided rule key/val — keep raw. */
                    SB_DrawDataText(det_body_x, dy, label_w, key ? key : "?",
                               MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(140, 170, 140, 255)), font_pic);
                    SB_DrawDataText(det_body_x + label_w, dy, val_w, val ? val : "?",
                               MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 240, 220, 255)), font_pic);
                    dy += CH + 2;
                }

                if (sel_slot->numRules == 0) {
                    SB_DrawText(det_body_x, dy, det_body_w, sb_L_no_rules(),
                               MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 120, 255)), font_pic);
                }
                break;
            }

            case SB_TAB_PLAYERS: {
                int dy = det_body_y;
                const char *pcol_names[] = { sb_L_pcol_score(), sb_L_pcol_ping(), sb_L_pcol_name() };
                int pw0 = det_body_w / 4, pw1 = det_body_w / 4, pw2 = det_body_w / 2;

                // Clickable column headers
                sb_pcol_x[0] = det_body_x; sb_pcol_w[0] = pw0;
                sb_pcol_x[1] = det_body_x + pw0; sb_pcol_w[1] = pw1;
                sb_pcol_x[2] = det_body_x + pw0 + pw1; sb_pcol_w[2] = pw2;
                sb_pcol_y = dy; sb_pcol_h = CH + 2;

                for (int c = 0; c < 3; c++) {
                    bool sorted = (sb_players_sort_col == c);
                    bool phover = sb_point_in_rect(hx, hy, sb_pcol_x[c], dy, sb_pcol_w[c], sb_pcol_h);
                    char label[32];
                    if (sorted)
                        Q_snprintf(label, sizeof(label), "%s %s", pcol_names[c], sb_players_sort_dir < 0 ? "v" : "^");
                    else
                        Q_strlcpy(label, pcol_names[c], sizeof(label));
                    uint32_t hdr_color = sorted ? MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 220, 255, 255)) :
                                         phover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(180, 180, 200, 255)) :
                                                  MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(160, 160, 180, 255));
                    if (sorted)
                        R_DrawFill32(sb_pcol_x[c], dy, sb_pcol_w[c], sb_pcol_h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, a8)));
                    SB_DrawText(sb_pcol_x[c], dy, sb_pcol_w[c], label, hdr_color, font_pic);
                }
                dy += CH + 4;
                R_DrawFill32(det_body_x, dy - 2, det_body_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));

                // Build sorted player index
                int pidx[64];
                int np = sel_slot->numPlayers;
                if (np > 64) np = 64;
                for (int i = 0; i < np; i++) pidx[i] = i;

                // Simple insertion sort
                for (int i = 1; i < np; i++) {
                    int key = pidx[i];
                    int j = i - 1;
                    while (j >= 0) {
                        int a = pidx[j], b = key;
                        int cmp = 0;
                        char *va_s = UI_GetColumn(sel_slot->players[a], sb_players_sort_col);
                        char *vb_s = UI_GetColumn(sel_slot->players[b], sb_players_sort_col);
                        if (sb_players_sort_col == 2) // name: alpha
                            cmp = Q_stricmp(va_s ? va_s : "", vb_s ? vb_s : "");
                        else // score/ping: numeric
                            cmp = Q_atoi(va_s) - Q_atoi(vb_s);
                        cmp *= sb_players_sort_dir;
                        if (cmp <= 0) break;
                        pidx[j + 1] = pidx[j];
                        j--;
                    }
                    pidx[j + 1] = key;
                }

                for (int ii = 0; ii < np && dy + CH < det_body_y + det_body_h; ii++) {
                    int i = pidx[ii];
                    char *score = UI_GetColumn(sel_slot->players[i], 0);
                    char *ping = UI_GetColumn(sel_slot->players[i], 1);
                    char *name = UI_GetColumn(sel_slot->players[i], 2);

                    /* Server-provided player score/ping/name — keep raw. */
                    SB_DrawDataText(det_body_x, dy, pw0,
                               score ? score : "?",
                               MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 220, 255)), font_pic);
                    SB_DrawDataText(det_body_x + pw0, dy, pw1,
                               ping ? ping : "?",
                               MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 220, 255)), font_pic);
                    SB_DrawDataText(det_body_x + pw0 + pw1, dy, pw2,
                               name ? name : "?",
                               MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 240, 220, 255)), font_pic);
                    dy += CH + 2;
                }

                if (np == 0) {
                    SB_DrawText(det_body_x, dy, det_body_w, sb_L_no_players(),
                               MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 120, 255)), font_pic);
                }
                break;
            }

            default:
                break;
            }
        } else {
            SB_DrawText(det_body_x, det_body_y, det_body_w, sb_L_no_server(),
                       MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(100, 100, 120, 255)), font_pic);
        }
    }

    // -- Status bar (between content and footer) --
    int status_y = content_y + content_h;
    {
        const char *status = UI_GetServerStatus();
        if (status && status[0] && status_bar_h > 0) {
            SB_DrawTextWrap(win_x + SB_PAD, status_y + 1,
                           win_w - SB_PAD * 2, status_bar_h,
                           status, MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(160, 160, 180, 255)), font_pic);
        }
    }

    // -- Footer bar --
    int footer_y = status_y + status_bar_h;
    R_DrawFill32(win_x + 1, footer_y, win_w - 2, footer_h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(25, 25, 40, a8)));
    R_DrawFill32(win_x + 1, footer_y, win_w - 2, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8)));

    // Footer buttons (wrap to multiple rows if needed)
    sb_num_footer_btns = 0;
    {
        int bh = SB_FOOTER_H - 4;
        int max_x = win_x + win_w - SB_PAD;
        int bx = win_x + SB_PAD;
        int by = footer_y + 2;

        const char *btns[7] = {
            sb_L_connect(), sb_L_refresh_or_stop(), sb_L_refresh_all(),
            sb_L_refresh_current(), sb_L_copy_addr(), sb_L_copy_all(),
            sb_L_network_god()
        };

        for (int i = 0; i < 7 && sb_num_footer_btns < SB_MAX_FOOTER_BTNS; i++) {
            int bw = sb_glyph_count(btns[i]) * CW + CW * 2;
            // Wrap to next row if doesn't fit
            if (bx + bw > max_x && bx > win_x + SB_PAD) {
                bx = win_x + SB_PAD;
                by += bh + 2;
            }
            sb_footer_btns[sb_num_footer_btns].x = bx;
            sb_footer_btns[sb_num_footer_btns].y = by;
            sb_footer_btns[sb_num_footer_btns].w = bw;
            sb_footer_btns[sb_num_footer_btns].h = bh;
            sb_footer_btns[sb_num_footer_btns].label = btns[i];

            bool kb_focus = (sb_tab_focus == SB_TAB_FOCUS_FOOTER_START + i);
            bool hover = sb_point_in_rect(hx, hy, bx, by, bw, bh) || kb_focus;
            SB_DrawButton(bx, by, bw, bh, btns[i], hover, kb_focus, a8, font_pic);
            bx += bw + 4;
            sb_num_footer_btns++;
        }

    }

    // -- Resize grip (bottom-right) --
    if (!(cl_serverbrowser_fullscreen && cl_serverbrowser_fullscreen->integer)) {
        int gx = win_x + win_w - SB_GRIP_SIZE;
        int gy = win_y + win_h - SB_GRIP_SIZE;
        uint32_t gc = MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8));
        R_DrawFill32(gx + 8, gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 4, gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 8, gy + 4, 3, 3, gc);
        R_DrawFill32(gx,     gy + 8, 3, 3, gc);
        R_DrawFill32(gx + 8, gy,     3, 3, gc);
        R_DrawFill32(gx + 4, gy + 4, 3, 3, gc);
    }

    R_ClearColor();
}

// =========================================================================
// Key handling
// =========================================================================

bool SB_KeyEvent(int key, bool down)
{
    if (!sb_visible) return false;

    if (down && watch.active && key==K_F9) { watch.active=false; return true; }
    if (down && watch.active && watch.open && key==K_F8) { watch_join(); return true; }

    // Handle resize/move/scroll drag release
    if (!down) {
        if (key == K_MOUSE1) {
            sb_resizing = false;
            sb_moving = false;
            sb_scroll_dragging = false;
            sb_col_resizing = false;
            sb_detail_split_dragging = false;
        }
        return true;
    }

    // Q2PRO-X: reject mouse-down clicks/wheel that originated in the
    // pillarbox black bars. sb_get_hud_mouse clamps to the content edge,
    // which without this gate could activate edge controls. Drags continue
    // because release is processed above unconditionally.
    if (key >= K_MOUSEFIRST && key <= K_MOUSELAST && !sb_mouse_inside)
        return true;

    // Mouse wheel for scrolling
    if (key == K_MWHEELUP) {
        if (sb_detail_tab == SB_TAB_RULES && sb_detail_scroll > 0) {
            sb_detail_scroll -= 3;
            if (sb_detail_scroll < 0) sb_detail_scroll = 0;
        } else {
            sb_scroll -= 3;
            if (sb_scroll < 0) sb_scroll = 0;
        }
        return true;
    }
    if (key == K_MWHEELDOWN) {
        if (sb_detail_tab == SB_TAB_RULES) {
            sb_detail_scroll += 3;
        } else {
            sb_scroll += 3;
            int max_scroll = sb_num_sorted - sb_visible_rows;
            if (max_scroll < 0) max_scroll = 0;
            if (sb_scroll > max_scroll) sb_scroll = max_scroll;
        }
        return true;
    }

    // Mouse clicks
    if (key == K_MOUSE1) {
        int hx, hy;
        sb_get_hud_mouse(&hx, &hy);

        // Outside window?
        if (!sb_point_in_rect(hx, hy, sb_win_x, sb_win_y, sb_win_w, sb_win_h)) {
            sb_visible = false; IN_Activate();
            return true;
        }

        // Close button
        if (sb_point_in_rect(hx, hy, sb_close_x, sb_close_y, sb_close_w, sb_close_h)) {
            sb_visible = false; IN_Activate();
            return true;
        }

        // Settings button
        if (sb_point_in_rect(hx, hy, sb_cfg_x, sb_cfg_y, sb_cfg_w, sb_cfg_h)) {
            SB_OpenSettingsMenu();
            return true;
        }

        // Fullscreen button
        if (sb_point_in_rect(hx, hy, sb_fs_x, sb_fs_y, sb_fs_w, sb_fs_h)) {
            if (cl_serverbrowser_fullscreen)
                Cvar_Set("cl_serverbrowser_fullscreen",
                         cl_serverbrowser_fullscreen->integer ? "0" : "1");
            return true;
        }

        // Refresh button; while a scan runs it is the STOP button
        if (sb_point_in_rect(hx, hy, sb_refresh_btn_x, sb_refresh_btn_y,
                             sb_refresh_btn_w, sb_refresh_btn_h)) {
            if (UI_IsServerPinging())
                UI_CancelServerRefresh();
            else
                SB_DoRefreshAll();
            return true;
        }

        // Source buttons
        for (int vi = 0; vi < SB_SOURCE_COUNT; vi++) {
            int i = sb_source_display_order[vi];
            if (sb_point_in_rect(hx, hy, sb_source_btns[i].x, sb_source_btns[i].y,
                                 sb_source_btns[i].w, sb_source_btns[i].h)) {
                SB_TrySwitchSource(i);
                return true;
            }
        }

        // Filter buttons
        for (int i = 0; i < sb_num_filter_btns; i++) {
            if (sb_point_in_rect(hx, hy, sb_filter_btns[i].x, sb_filter_btns[i].y,
                                 sb_filter_btns[i].w, sb_filter_btns[i].h)) {
                cvar_t *cv = *(sb_filter_btns[i].cvar_ptr);
                if (cv) Cvar_Set(cv->name, cv->integer ? "0" : "1");
                return true;
            }
        }

        // Search bar click
        {
            int sx = sb_win_x + SB_PAD;
            int sy = sb_source_bar_y + SB_FILTER_H + 2;
            int sw = sb_win_w - SB_PAD * 2;
            if (sb_point_in_rect(hx, hy, sx, sy, sw, SB_SEARCH_H)) {
                // Check clear button
                if (sb_search_len > 0) {
                    int clr_x = sx + sw - CONCHAR_WIDTH * 3;
                    if (sb_point_in_rect(hx, hy, clr_x, sy, CONCHAR_WIDTH * 3, SB_SEARCH_H)) {
                        sb_search_len = 0;
                        sb_search_buf[0] = '\0';
                        return true;
                    }
                }
                sb_search_focused = true;
                return true;
            } else {
                sb_search_focused = false;
            }
        }

        /* Q2PRO-X 2026-04-29: list/details vertical splitter — check
         * BEFORE list-row clicks so the gap between panes always wins
         * its narrow hit zone. */
        if (sb_layout_side_details && sb_split_h > 0) {
            int split_hit = max(3, SB_PAD);
            if (hx >= sb_split_x - split_hit && hx <= sb_split_x + split_hit + 2 &&
                hy >= sb_split_y && hy <  sb_split_y + sb_split_h) {
                sb_detail_split_dragging   = true;
                sb_detail_split_start_mx   = hx;
                sb_detail_split_start_w    = sb_layout_detail_w;
                return true;
            }
        }

        // Column border drag (splitter) — check BEFORE column header sort clicks
        if (sb_point_in_rect(hx, hy, sb_body_x, sb_col_hdr_y, sb_body_w, sb_col_hdr_h)) {
            #define SB_SPLITTER_HIT 4
            for (int c = 0; c < SB_SORT_COUNT - 1; c++) {
                int border_x = sb_col_x[c] + sb_col_w[c];
                if (hx >= border_x - SB_SPLITTER_HIT && hx <= border_x + SB_SPLITTER_HIT) {
                    sb_col_resizing = true;
                    sb_col_resize_idx = c;
                    sb_col_resize_start_mx = hx;
                    sb_col_resize_start_pct_l = sb_col_pct[c];
                    sb_col_resize_start_pct_r = sb_col_pct[c + 1];
                    return true;
                }
            }
        }

        // Column headers (sort)
        if (sb_point_in_rect(hx, hy, sb_body_x, sb_col_hdr_y, sb_body_w, sb_col_hdr_h)) {
            if (sb_current_source == SB_SOURCE_HISTORY)
                return true;
            for (int c = 0; c < SB_SORT_COUNT; c++) {
                if (sb_point_in_rect(hx, hy, sb_col_x[c], sb_col_hdr_y, sb_col_w[c], sb_col_hdr_h)) {
                    if (sb_sort_col == (sb_sort_col_t)c)
                        sb_sort_dir = -sb_sort_dir;
                    else {
                        sb_sort_col = (sb_sort_col_t)c;
                        sb_sort_dir = 1;
                    }
                    if (cl_serverbrowser_default_sort) {
                        int val = ((int)sb_sort_col + 1) * sb_sort_dir;
                        Cvar_SetInteger(cl_serverbrowser_default_sort, val, FROM_CODE);
                    }
                    return true;
                }
            }
        }

        // Scrollbar drag start
        if (sb_scroll_track_h > 0 && sb_num_sorted > sb_visible_rows) {
            int sbx = sb_win_x + sb_body_w - SB_SCROLLBAR_W;
            if (sb_point_in_rect(hx, hy, sbx, sb_scroll_track_y, SB_SCROLLBAR_W, sb_scroll_track_h)) {
                sb_scroll_dragging = true;
                // Jump scroll to click position
                int rel = hy - sb_scroll_track_y;
                int max_scroll = sb_num_sorted - sb_visible_rows;
                sb_scroll = rel * max_scroll / sb_scroll_track_h;
                if (sb_scroll < 0) sb_scroll = 0;
                if (sb_scroll > max_scroll) sb_scroll = max_scroll;
                return true;
            }
        }

        // Server row click (with double-click connect)
        if (sb_hover_row >= 0) {
            unsigned now = Sys_Milliseconds();
            if (sb_hover_row == sb_last_click_row &&
                (now - sb_last_click_time) < SB_DBLCLICK_MS) {
                // Double-click → connect
                sb_selected = sb_hover_row;
                SB_DoConnect();
                sb_last_click_row = -1;
            } else {
                sb_selected = sb_hover_row;
                sb_detail_scroll = 0;
                sb_last_click_row = sb_hover_row;
                sb_last_click_time = now;
            }
            return true;
        }

        // Detail tab buttons
        for (int t = 0; t < SB_TAB_COUNT; t++) {
            if (sb_point_in_rect(hx, hy, sb_tab_btns[t].x, sb_tab_btns[t].y,
                                 sb_tab_btns[t].w, sb_tab_btns[t].h)) {
                sb_detail_tab = (sb_tab_t)t;
                sb_detail_scroll = 0;
                return true;
            }
        }

        // Player column header clicks (sort)
        if (sb_detail_tab == SB_TAB_PLAYERS && sb_pcol_h > 0) {
            for (int c = 0; c < 3; c++) {
                if (sb_point_in_rect(hx, hy, sb_pcol_x[c], sb_pcol_y, sb_pcol_w[c], sb_pcol_h)) {
                    if (sb_players_sort_col == c)
                        sb_players_sort_dir = -sb_players_sort_dir;
                    else {
                        sb_players_sort_col = c;
                        sb_players_sort_dir = (c == 2) ? 1 : -1; // name asc, score/ping desc
                    }
                    return true;
                }
            }
        }

        // Fav action button (Add to Fav / Remove from Fav, details-header right).
        // sb_fav_btn_w == 0 when the button is hidden (no selection).
        if (sb_fav_btn_w > 0 &&
            sb_point_in_rect(hx, hy, sb_fav_btn_x, sb_fav_btn_y,
                             sb_fav_btn_w, sb_fav_btn_h)) {
            /* Membership-based, matches the label drawn on the button. */
            if (SB_SelectedFavActionRemoves())
                SB_RemoveFavoriteSelected();
            else
                SB_AddFavoriteSelected();
            return true;
        }

        // Footer buttons
        for (int i = 0; i < sb_num_footer_btns; i++) {
            if (sb_point_in_rect(hx, hy, sb_footer_btns[i].x, sb_footer_btns[i].y,
                                 sb_footer_btns[i].w, sb_footer_btns[i].h)) {
                switch (i) {
                case 0: SB_DoConnect(); break;
                case 1: SB_DoRefreshOrStop(); break;
                case 2: SB_DoRefreshAll(); break;
                case 3: SB_DoRefreshSelected(); break;
                case 4: SB_DoCopyAddress(); break;
                case 5: SB_DoCopyAll(); break;
                case 6: SB_OpenNetworkGod_f(); break;
                }
                return true;
            }
        }

        // Resize grip check
        if (!(cl_serverbrowser_fullscreen && cl_serverbrowser_fullscreen->integer)) {
            int gx = sb_win_x + sb_win_w - SB_GRIP_SIZE;
            int gy = sb_win_y + sb_win_h - SB_GRIP_SIZE;
            if (sb_point_in_rect(hx, hy, gx, gy, SB_GRIP_SIZE, SB_GRIP_SIZE)) {
                sb_resizing = true;
                sb_resize_start_mx = sb_mouse_x;
                sb_resize_start_my = sb_mouse_y;
                sb_resize_start_w = sb_win_w;
                sb_resize_start_h = sb_win_h;
                return true;
            }
        }

        // Title bar drag (header area, not on buttons)
        if (sb_point_in_rect(hx, hy, sb_win_x, sb_win_y, sb_win_w, SB_HEADER_H + 2) &&
            !(cl_serverbrowser_fullscreen && cl_serverbrowser_fullscreen->integer)) {
            sb_moving = true;
            sb_move_start_mx = sb_mouse_x;
            sb_move_start_my = sb_mouse_y;
            sb_move_start_x = sb_win_x;
            sb_move_start_y = sb_win_y;
            return true;
        }

        return true;
    }

    // Double-click detection: Key_IsDown(K_MOUSE1) > 1 means auto-repeat
    // (which the engine sends on rapid second clicks)
    // This is already handled above in the K_MOUSE1 block via the row click.

    // Search bar typing handled in CharEvent, but some keys need handling here
    if (sb_source_focused) {
        switch (key) {
        case K_ESCAPE:
            sb_source_focused = false;
            return true;
        case K_DOWNARROW:
            sb_source_focused = false;
            sb_search_focused = true;
            return true;
        case K_LEFTARROW:
            SB_TrySwitchSource(SB_SourceStep(sb_current_source, -1));
            return true;
        case K_RIGHTARROW:
            SB_TrySwitchSource(SB_SourceStep(sb_current_source, 1));
            return true;
        case K_ENTER:
        case K_KP_ENTER:
        case K_SPACE:
            SB_DoRefreshAll();
            return true;
        default:
            return true;
        }
    }

    if (sb_search_focused) {
        switch (key) {
        case K_ESCAPE:
            sb_search_focused = false;
            return true;
        case K_UPARROW:
            sb_search_focused = false;
            sb_source_focused = true;
            return true;
        case K_DOWNARROW:
            sb_search_focused = false;
            return true;
        case K_BACKSPACE:
            if (sb_search_len > 0) {
                sb_search_buf[--sb_search_len] = '\0';
            }
            return true;
        default:
            if (key == 'v' && Key_IsDown(K_CTRL)) {
                if (vid && vid->get_clipboard_data) {
                    SB_PasteSearch(vid->get_clipboard_data);
                }
                return true;
            }

            // Insert printable chars directly (same fix as modhelp —
            // Key_Event game bind dispatch returns before char path)
            if (key >= 32 && key < 127) {
                int ch = key;
                // Shift translation
                if (Key_IsDown(K_SHIFT)) {
                    if (ch >= 'a' && ch <= 'z') ch = ch - 'a' + 'A';
                    else switch (ch) {
                    case '1': ch = '!'; break; case '2': ch = '@'; break;
                    case '3': ch = '#'; break; case '4': ch = '$'; break;
                    case '5': ch = '%'; break; case '6': ch = '^'; break;
                    case '7': ch = '&'; break; case '8': ch = '*'; break;
                    case '9': ch = '('; break; case '0': ch = ')'; break;
                    case '-': ch = '_'; break; case '=': ch = '+'; break;
                    case '/': ch = '?'; break; case '.': ch = '>'; break;
                    }
                }
                SB_CharEvent(ch);
            }
            return true;
        }
    }

    // Keyboard navigation
    switch (key) {
    case K_ESCAPE:
        sb_visible = false;
        IN_Activate();
        return true;

    case K_UPARROW:
    case 'k':
        if (sb_selected <= 0) {
            sb_search_focused = true;
        } else {
            sb_selected--;
            if (sb_selected < sb_scroll)
                sb_scroll = sb_selected;
            sb_detail_scroll = 0;
        }
        return true;

    case K_DOWNARROW:
    case 'j':
        if (sb_selected < sb_num_sorted - 1) {
            sb_selected++;
            if (sb_selected >= sb_scroll + sb_visible_rows)
                sb_scroll = sb_selected - sb_visible_rows + 1;
            sb_detail_scroll = 0;
        }
        return true;

    case K_HOME:
        sb_selected = 0;
        sb_scroll = 0;
        sb_detail_scroll = 0;
        return true;

    case K_END:
        sb_selected = sb_num_sorted - 1;
        sb_scroll = sb_num_sorted - sb_visible_rows;
        if (sb_scroll < 0) sb_scroll = 0;
        sb_detail_scroll = 0;
        return true;

    case K_PGUP:
        sb_selected -= sb_visible_rows;
        if (sb_selected < 0) sb_selected = 0;
        sb_scroll -= sb_visible_rows;
        if (sb_scroll < 0) sb_scroll = 0;
        return true;

    case K_PGDN:
        sb_selected += sb_visible_rows;
        if (sb_selected >= sb_num_sorted) sb_selected = sb_num_sorted - 1;
        sb_scroll += sb_visible_rows;
        {
            int max_scroll = sb_num_sorted - sb_visible_rows;
            if (max_scroll < 0) max_scroll = 0;
            if (sb_scroll > max_scroll) sb_scroll = max_scroll;
        }
        return true;

    case K_ENTER:
    case K_KP_ENTER:
        // Fav action button (Add to Fav / Remove from Fav). Only activates
        // when the button is actually drawn this frame (sb_fav_btn_w > 0
        // is the same single predicate the draw path uses) — never fire
        // an invisible action.
        if (sb_tab_focus == SB_TAB_FOCUS_FAV && sb_fav_btn_w > 0) {
            if (SB_SelectedFavActionRemoves())
                SB_RemoveFavoriteSelected();
            else
                SB_AddFavoriteSelected();
            return true;
        }
        // If a footer button is focused, activate it
        if (sb_tab_focus >= SB_TAB_FOCUS_FOOTER_START) {
            int fi = sb_tab_focus - SB_TAB_FOCUS_FOOTER_START;
            switch (fi) {
            case 0: SB_DoConnect(); break;
            case 1: SB_DoRefreshOrStop(); break;
            case 2: SB_DoRefreshAll(); break;
            case 3: SB_DoRefreshSelected(); break;
            case 4: SB_DoCopyAddress(); break;
            case 5: SB_DoCopyAll(); break;
            case 6: SB_OpenNetworkGod_f(); break;
            }
            return true;
        }
        SB_DoConnect();
        return true;

    case K_SPACE:
        if (sb_tab_focus == SB_TAB_FOCUS_FAV && sb_fav_btn_w > 0) {
            if (SB_SelectedFavActionRemoves())
                SB_RemoveFavoriteSelected();
            else
                SB_AddFavoriteSelected();
            return true;
        }
        if (sb_tab_focus >= SB_TAB_FOCUS_FOOTER_START) {
            int fi = sb_tab_focus - SB_TAB_FOCUS_FOOTER_START;
            switch (fi) {
            case 0: SB_DoConnect(); break;
            case 1: SB_DoRefreshOrStop(); break;
            case 2: SB_DoRefreshAll(); break;
            case 3: SB_DoRefreshSelected(); break;
            case 4: SB_DoCopyAddress(); break;
            case 5: SB_DoCopyAll(); break;
            case 6: SB_OpenNetworkGod_f(); break;
            }
            return true;
        }
        SB_DoRefreshSelected();
        return true;

    case '/':
        sb_search_focused = true;
        return true;

    case K_TAB: {
        // Cycle: detail tabs (Players/Overview/Rules) → fav action button →
        // footer buttons (Connect/Refresh/...) → back. The FAV slot is
        // skipped when the button isn't drawn this frame (sb_fav_btn_w==0)
        // so Tab never lands on an invisible-but-actionable control. We
        // always include the slot in the cycle length so footer indices
        // stay stable; we just step over it when empty.
        int total = SB_TAB_COUNT + 1 + sb_num_footer_btns;
        if (total < 1) total = 1;
        bool back = Key_IsDown(K_SHIFT);
        for (int hop = 0; hop < total; hop++) {
            sb_tab_focus = back
                ? (sb_tab_focus - 1 + total) % total
                : (sb_tab_focus + 1) % total;
            if (sb_tab_focus == SB_TAB_FOCUS_FAV && sb_fav_btn_w == 0)
                continue;
            break;
        }
        // Update detail tab if focus is on detail tabs
        if (sb_tab_focus < SB_TAB_COUNT) {
            sb_detail_tab = (sb_tab_t)sb_tab_focus;
            sb_detail_scroll = 0;
        }
        return true;
    }

    case K_LEFTARROW:
        SB_TrySwitchSource(SB_SourceStep(sb_current_source, -1));
        return true;

    case K_RIGHTARROW:
        SB_TrySwitchSource(SB_SourceStep(sb_current_source, 1));
        return true;

    case 'c':
        if (Key_IsDown(K_CTRL)) {
            SB_DoCopyAddress();
            return true;
        }
        return true;

    case 'r':
        if (Key_IsDown(K_CTRL)) {
            SB_DoSetRcon();
            return true;
        }
        return true;

    case 'f':
        if (cl_serverbrowser_fullscreen)
            Cvar_Set("cl_serverbrowser_fullscreen",
                     cl_serverbrowser_fullscreen->integer ? "0" : "1");
        return true;

    default:
        return true;
    }
}

bool SB_CharEvent(int ch)
{
    if (!sb_visible) return false;
    if (!sb_search_focused) return false;

    if (ch < 32 || ch > 126) return false;

    if (sb_search_len < SB_MAX_SEARCH - 1) {
        sb_search_buf[sb_search_len++] = (char)ch;
        sb_search_buf[sb_search_len] = '\0';
        sb_scroll = 0;
        sb_selected = 0;
    }
    return true;
}

// =========================================================================
// Mouse handling
// =========================================================================

void SB_MouseEvent(int x, int y)
{
    sb_mouse_x = x;
    sb_mouse_y = y;
    // Q2PRO-X: track whether the cursor is inside the SB workspace. In
    // content mode the workspace is scr_present, so the gate rejects
    // clicks in the pillarbox bars. In full-window workspace mode the
    // bars ARE part of SB's workspace so any cursor position inside the
    // window is "inside"; SB_KeyEvent's existing "click outside SB window
    // closes it" path still handles clicks that land in the bars but
    // miss the SB window frame.
    if (SB_IsWorkspaceFull()) {
        sb_mouse_inside = true;   // whole window is workspace
    } else {
        int dummy_cx, dummy_cy;
        sb_mouse_inside = SCR_WindowToContent(x, y, &dummy_cx, &dummy_cy);
    }

    if (!sb_visible) return;

    // Q2PRO-X: drag deltas are in window pixels; convert to HUD pixels
    // using the active workspace (content or full window). One workspace
    // pixel == one window pixel; only the origin differs for content
    // mode. The scale ratio comes out as sb_hud_scale_w / workspace_w.
    int ws_w, ws_h;
    if (SB_IsWorkspaceFull()) {
        ws_w = r_config.width;
        ws_h = r_config.height;
    } else {
        ws_w = scr_present.width  > 0 ? scr_present.width  : r_config.width;
        ws_h = scr_present.height > 0 ? scr_present.height : r_config.height;
    }

    if (sb_hud_scale_w <= 0 || ws_w <= 0)
        return;

    float sx = (float)sb_hud_scale_w / ws_w;
    float sy = (float)sb_hud_scale_h / ws_h;

    // Handle resize drag
    if (sb_resizing) {
        int dx = (int)((x - sb_resize_start_mx) * sx);
        int dy = (int)((y - sb_resize_start_my) * sy);
        sb_user_w = sb_resize_start_w + dx;
        sb_user_h = sb_resize_start_h + dy;
        if (sb_user_w < 320) sb_user_w = 320;
        if (sb_user_h < 200) sb_user_h = 200;
        return;
    }

    // Handle move drag
    if (sb_moving) {
        int dx = (int)((x - sb_move_start_mx) * sx);
        int dy = (int)((y - sb_move_start_my) * sy);
        sb_user_x = sb_move_start_x + dx;
        sb_user_y = sb_move_start_y + dy;
        return;
    }

    /* Q2PRO-X 2026-04-29: list/details splitter drag.  Drag right
     * shrinks the detail pane and grows the list; drag left does the
     * opposite.  The layout block clamps the result to
     * SB_DETAILS_MIN_W / list-min so the drag can't make either pane
     * unusable. */
    if (sb_detail_split_dragging) {
        int ws_origin_x = SB_IsWorkspaceFull() ? 0 : scr_present.x;
        int hx_now = (int)((x - ws_origin_x) * sx);
        int dx = hx_now - sb_detail_split_start_mx;
        sb_detail_w_override = sb_detail_split_start_w - dx;
        return;
    }

    // Handle column resize drag
    if (sb_col_resizing) {
        int ws_origin_x = SB_IsWorkspaceFull() ? 0 : scr_present.x;
        int hx_now = (int)((x - ws_origin_x) * sx);
        int delta = hx_now - sb_col_resize_start_mx;
        // Convert pixel delta to pct delta (approximate)
        int total_w = sb_body_w - SB_SCROLLBAR_W;
        if (total_w < 1) total_w = 1;
        int total_pct = 0;
        for (int i = 0; i < SB_SORT_COUNT; i++) total_pct += sb_col_pct[i];
        int dpct = delta * total_pct / total_w;
        int new_l = sb_col_resize_start_pct_l + dpct;
        int new_r = sb_col_resize_start_pct_r - dpct;
        int min_pct = total_pct / 20; // 5% minimum
        if (new_l >= min_pct && new_r >= min_pct) {
            sb_col_pct[sb_col_resize_idx] = new_l;
            sb_col_pct[sb_col_resize_idx + 1] = new_r;
        }
        return;
    }

    // Handle scrollbar drag
    if (sb_scroll_dragging && sb_scroll_track_h > 0 && sb_num_sorted > sb_visible_rows) {
        int ws_origin_y = SB_IsWorkspaceFull() ? 0 : scr_present.y;
        int hy = (int)((y - ws_origin_y) * sy);
        int rel = hy - sb_scroll_track_y;
        int max_scroll = sb_num_sorted - sb_visible_rows;
        sb_scroll = rel * max_scroll / sb_scroll_track_h;
        if (sb_scroll < 0) sb_scroll = 0;
        if (sb_scroll > max_scroll) sb_scroll = max_scroll;
    }
}

// =========================================================================
// Public API
// =========================================================================

bool SB_IsActive(void)
{
    return sb_visible;
}

float SB_GetScale(void)
{
    // User-facing: higher value = bigger text. Internally: invert for R_SetScale.
    float s = cl_serverbrowser_scale ? cl_serverbrowser_scale->value : 1.0f;
    if (s < 0.5f) s = 0.5f;
    if (s > 3.0f) s = 3.0f;
    return 1.0f / s;
}

// =========================================================================
// Init / Shutdown
// =========================================================================

static const cmdreg_t sb_cmds[] = {
    { "serverbrowser_toggle",       SB_Toggle_f },
    { "serverbrowser_network_god",  SB_OpenNetworkGod_f },
    { "serverbrowser_open",         SB_Open_f },
    { "serverbrowser_open_modern",  SB_OpenModern_f },
    { "serverbrowser_open_legacy",  SB_OpenLegacy_f },
    { "serverbrowser_refresh",      SB_Refresh_f },
    { "serverbrowser_migration_fixture", SB_MigrationFixture_f },
    { "serverbrowser_stop_fixture", SB_StopFixture_f },
    { "serverbrowser_history_fixture", SB_HistoryFixture_f },
    { "serverbrowser_connect",      SB_Connect_f },
    { "serverbrowser_copyaddr",     SB_CopyAddr_f },
    { "serverbrowser_setrcon",      SB_SetRcon_f },
    { "serverbrowser_refresh_selected", SB_RefreshSelected_f },
    { NULL }
};

void SB_Init(void)
{
    cl_slot_watch = Cvar_Get("cl_slot_watch", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_slot_interval = Cvar_Get("cl_slot_interval", "5", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_slot_auto = Cvar_Get("cl_slot_auto", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_ui             = Cvar_Get("cl_serverbrowser_ui",             "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_alpha          = Cvar_Get("cl_serverbrowser_alpha",          "0.85", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_scale          = Cvar_Get("cl_serverbrowser_scale",          "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_compact        = Cvar_Get("cl_serverbrowser_compact",        "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_fullscreen     = Cvar_Get("cl_serverbrowser_fullscreen",     "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_show_details   = Cvar_Get("cl_serverbrowser_show_details",   "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_show_badges    = Cvar_Get("cl_serverbrowser_show_badges",    "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_row_colors     = Cvar_Get("cl_serverbrowser_row_colors",     "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_hide_empty     = Cvar_Get("cl_serverbrowser_hide_empty",     "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_hide_full      = Cvar_Get("cl_serverbrowser_hide_full",      "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_only_players   = Cvar_Get("cl_serverbrowser_only_players",   "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_max_ping       = Cvar_Get("cl_serverbrowser_max_ping",       "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_show_passworded = Cvar_Get("cl_serverbrowser_show_passworded", "1",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_show_down      = Cvar_Get("cl_serverbrowser_show_down",      "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_default_sort   = Cvar_Get("cl_serverbrowser_default_sort",   "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_default_source = Cvar_Get("cl_serverbrowser_default_source", "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_serverbrowser_master_timeout", "4", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverbrowser_custom_source  = Cvar_Get("cl_serverbrowser_custom_source",  "",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Follow-up 3: opt-in pillarbox workspace toggle.
    cl_serverbrowser_pillarbox_workspace =
        Cvar_Get("cl_serverbrowser_pillarbox_workspace", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Apply default sort from cvar
    {
        int val = cl_serverbrowser_default_sort->integer;
        if (val > 0) {
            sb_sort_dir = 1;
            sb_sort_col = (sb_sort_col_t)(val - 1);
            if (sb_sort_col >= SB_SORT_COUNT) sb_sort_col = SB_SORT_NAME;
        } else if (val < 0) {
            sb_sort_dir = -1;
            sb_sort_col = (sb_sort_col_t)(-val - 1);
            if (sb_sort_col >= SB_SORT_COUNT) sb_sort_col = SB_SORT_NAME;
        }
    }

    // Apply default source from cvar
    sb_current_source = Cvar_ClampInteger(cl_serverbrowser_default_source, 0, SB_SOURCE_COUNT - 1);

    Cmd_Register(sb_cmds);
}

void SB_Shutdown(void)
{
    watch.active=false;
    Cmd_Deregister(sb_cmds);
    sb_visible = false; IN_Activate();
}
