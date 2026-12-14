/*
 * Q2PRO-X modern demo player overlay.
 *
 * One player: a full transport row (buttons + timeline + time
 * readout + metadata) shown at the bottom of the HUD during every
 * demo playback. After `cl_demoplayer_overlay_autohide_sec`
 * seconds of real user idle (key-down events; mouse motion is
 * ignored here because raw-input sensor noise would starve the
 * timer) the player hides. Any key press brings it back. The
 * `[X]` button and `demo_player_toggle` (pressed while open) also
 * hide it. When autohide is nonzero an `autohide in: Ns`
 * countdown renders next to the gear icon.
 *
 * Legacy `scr_demobar` is auto-suppressed whenever this overlay is
 * enabled (`cl_demoplayer_overlay != 0`) so the user never sees a
 * duplicate progress bar, even when the overlay is hidden.
 *
 * The "interactive cursor" sub-mode (`demo_player_toggle`
 * releases the mouse so buttons become clickable) pauses autohide
 * while active and always draws the full player.
 *
 * Reads playback state directly from the engine (`cls.demo`,
 * `MVD_GetDemoStatus`, `MVD_IsDemoPlaying`, `sv_running`) — no
 * cross-module handoff with demo_browser.
 *
 * Commands: demo_player_open / _close / _toggle.
 * Cvars: cl_demoplayer_overlay (master), _alpha, _scale,
 *        _autohide_sec, _show_score, _y, _seek_step_sec,
 *        _seek_jump_sec.
 */

#include "menu_colors.h"
#include "client.h"
#include "arena_hud.h"
#include "ui/ui.h"
#include "interface_font.h"       /* Q2PRO-X 2026-04-28: cl_browser_font_mode chrome gate */
#include "demo_player_overlay.h"
#include "demo_index.h"          /* DI_GetEntry / DI_EntryCount lookup */
#include "demo_browser.h"        /* DB_IsActive — autohide pause while browser open */
#include "demo_playlist.h"       /* PL_OnPlaybackEnded / PL_Tick / PL_Is* */
#include "scr_oled.h"
#include "common/mdfour.h"
#include "server/server.h"       /* MVD_GetDemoStatus, ss_broadcast */
#include "system/system.h"       /* Sys_Milliseconds — wall-clock autohide */
#include "mvd_nextfrag.h"        /* Patch-3b R2: exact next-frag backend */
#include "demo_analytics.h"      /* Demo analytics / heatmap: frame + end hooks */
#include "demo_item_timers.h"    /* Item respawn timer overlay */
#include "refresh/refresh.h"     /* refdef_t / entity_t / R_RenderFrame for mini item previews */
#include <float.h>               /* FLT_MAX — next-frag countdown sentinel */

/* ------------------------------------------------------------------ */
/* Tuning                                                              */
/* ------------------------------------------------------------------ */

#define DP_BASE_FONT_W        8
#define DP_BASE_FONT_H        8
#define DP_BASE_PAD           6
#define DP_BASE_BAR_H         10
#define DP_BASE_BTN_W         28
#define DP_BASE_BTN_H         20
#define DP_BASE_ROW_H         22

/* Rough frame-to-seconds conversion. Q2 stock is 10 Hz server.
 * BASE_FRAMERATE is declared in client.h; include order already
 * pulls it in. */
#ifndef BASE_FRAMERATE
#define BASE_FRAMERATE        10
#endif

/* ------------------------------------------------------------------ */
/* Cvars                                                               */
/* ------------------------------------------------------------------ */

static cvar_t *cl_demoplayer_overlay;
static cvar_t *cl_demoplayer_overlay_alpha;
static cvar_t *cl_demoplayer_overlay_scale;
static cvar_t *cl_demoplayer_overlay_autohide_sec;
static cvar_t *cl_demoplayer_overlay_show_score;
static cvar_t *cl_demoplayer_overlay_y;
/* Seek step values (user-facing cvars; defaults 10 and 50 per the
 * round-1 product feedback on Phase 2). Exposed in the Demo Player
 * settings page so power users can re-tune without touching source. */
static cvar_t *cl_demoplayer_overlay_seek_step_sec;
static cvar_t *cl_demoplayer_overlay_seek_jump_sec;

/* Item-timer strip overlay: draggable, with its own persistent
 * position / alpha / pillarbox-workspace preference.  Pattern
 * mirrors laghax + opentdm_team_hud. */
static cvar_t *cl_demo_item_timers_strip_x;
static cvar_t *cl_demo_item_timers_strip_y;
static cvar_t *cl_demo_item_timers_strip_alpha;
static cvar_t *cl_demo_item_timers_strip_pillarbox_workspace;

#define DP_STRIP_POS_UNSET  -1

/* Strip edit / drag state (raw window pixels). */
static bool    dp_strip_edit_active;
static bool    dp_strip_dragging;
static int     dp_strip_mouse_win_x, dp_strip_mouse_win_y;
static int     dp_strip_drag_mx,     dp_strip_drag_my;
static int     dp_strip_drag_hx,     dp_strip_drag_hy;
/* Last drawn-strip rect in raw window pixels (for click/hover hit-
 * test from the input layer). */
static bool    dp_strip_draw_rect_valid;
static int     dp_strip_draw_rect_x, dp_strip_draw_rect_y;
static int     dp_strip_draw_rect_w, dp_strip_draw_rect_h;
/* Demo-playback visibility policy: when on (default), user-supplied
 * `draw` command items (cl_timer / cl_lag / cl_ping / etc.) are
 * suppressed while a demo is playing so they don't clutter the
 * viewing experience. Queried by screen.c via the exported
 * `cl_demoplayer_hide_draws_during_playback()` helper. */
static cvar_t *cl_demoplayer_hide_draws;

/* Q2PRO-X Patch-3b: MVD director modes.
 *   mode:   0=off, 1=next_frag (Round 2), 2=quad, 3=penta, 4=leader
 *   lead_sec: applies only to next_frag (Round 2). Used to derive
 *             the manual-override cooldown for every mode as
 *             `max(lead_sec * 3, 3.0)`. */
static cvar_t *cl_demoplayer_mvd_director_mode;
static cvar_t *cl_demoplayer_mvd_director_lead_sec;
/* Q2PRO-X Patch-3b R2: next-frag backend debug diagnostic (see
 * `MVD_NextFrag_Query` in mvd_nextfrag.c). Extern-referenced by
 * the backend; owned by the overlay because the cvar lifecycle
 * naturally belongs here with the rest of the director cvars. */
cvar_t *cl_demoplayer_nextfrag_debug;
/* Q2PRO-X: demo-playback volume. During playback we ask the sound
 * mixer to multiply live `s_volume` by this value via
 * `S_SetVolumeOverride` — the `s_volume` cvar itself is never
 * written, so the user's live-game volume stays intact across
 * demos, crashes, alt+F4, forced disconnects, etc. The multiplier
 * is in-memory only and vanishes with the process. */
static cvar_t *cl_demoplayer_volume;
static bool   dp_volume_override_active;

/* Q2PRO-X: demo-playback overrides that DO NOT change the global
 * cvars (`cl_gun`, `cl_noskins`) so the user's live-play
 * preferences stay untouched.
 *
 *   cl_demoplayer_gun:
 *     0 = follow cl_gun (default)
 *     1 = off   (cl_gun-equivalent 0)
 *     2 = on    (cl_gun-equivalent 1)
 *     3 = full  (cl_gun-equivalent 2)
 *
 *   cl_demoplayer_noskins:
 *     0 = follow cl_noskins (default)
 *     1 = real
 *     2 = no custom
 *     3 = force base
 *
 * 0-based so the in-menu `values` directive lists them in order
 * and selecting the first entry maps to the natural "follow the
 * global cvar" behaviour. Consumers use `>0` as the override
 * gate and subtract 1 to recover the cl_gun / cl_noskins value. */
cvar_t *cl_demoplayer_gun;
cvar_t *cl_demoplayer_noskins;

/* Forward decl — defined further down next to the director
 * command stubs; referenced from DP_Init to wire the changed
 * hook on cl_demoplayer_noskins. */
static void cl_demoplayer_noskins_changed(cvar_t *self);

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef enum {
    DP_MODE_NONE = 0,
    DP_MODE_DM2,
    DP_MODE_MVD2,
} dp_mode_t;

/* `dp_hidden`: the player is not on screen right now. Flipped to
 * true by autohide expiry, `[X]` click, or `demo_player_toggle`
 * while visible. Flipped back to false by any key-down (via
 * DP_NotifyActivity) or by demo_player_toggle while hidden.
 *
 * While the player is visible it owns the cursor (DP_IsActive
 * returns true), so buttons / timeline / gear are all clickable.
 * While hidden the cursor returns to whatever the game normally
 * does with it. */
static bool     dp_hidden;
/* Timestamp of the last event that set `dp_hidden = false`. The
 * autohide countdown decrements `autohide_sec - (now - this)`.
 *
 * Wall-clock (Sys_Milliseconds), NOT `cls.realtime`, because
 * `cls.realtime` is scaled by the `timescale` cvar — setting
 * timescale=0.1 would make the autohide idle counter tick 10×
 * slower, and timescale=10 would collapse the 30-second
 * threshold to 3 real seconds. The user must see a consistent
 * wall-clock autohide regardless of demo playback speed. */
static unsigned dp_visible_since_ms;

/* Hold-to-repeat state for the seek binds. When the user binds a
 * key to `+demo_seek_back` / `+demo_seek_forward`, holding it
 * fires a seek every `DP_SEEK_REPEAT_MS` while the key is down.
 * Step size is `cl_demoplayer_overlay_seek_step_sec`. Ticked from
 * DP_Draw, which runs every frame regardless of visibility, so
 * the hold-repeat works both when the player is visible and when
 * it's autohidden. */
#define DP_SEEK_REPEAT_MS 1000
static bool     dp_seek_back_held;
static bool     dp_seek_fwd_held;
static unsigned dp_seek_back_next_fire_ms;
static unsigned dp_seek_fwd_next_fire_ms;

/* Mouse / HUD tracking. */
static int      dp_mouse_px, dp_mouse_py;
static int      dp_hud_w, dp_hud_h;

/* Layout rects (recomputed every draw while visible). */
static int      dp_bar_x, dp_bar_y, dp_bar_w, dp_bar_h;
static int      dp_tl_x, dp_tl_y, dp_tl_w, dp_tl_h;       /* timeline */
static int      dp_btn_back_jump_x, dp_btn_back_step_x;
static int      dp_btn_playpause_x;
static int      dp_btn_fwd_step_x, dp_btn_fwd_jump_x;
static int      dp_btn_chase_x;
static int      dp_btn_score_x;
/* Q2PRO-X Patch-3a POV pill (MVD-only). Shows the current chase
 * target and opens a compact player-list popover on click.
 * Rendered only while mode == DP_MODE_MVD2 and `dp_btn_pov_x`
 * is valid; cleared to -1 in all other modes. The pill is wider
 * than a button so "POV: <name>" fits. */
static int      dp_btn_pov_x, dp_btn_pov_w;
static bool     dp_pov_chooser_open;
static int      dp_pov_chooser_x, dp_pov_chooser_y;
static int      dp_pov_chooser_w, dp_pov_chooser_h;
/* The chooser intentionally stays compact, but unlike the old hard
 * first-ten truncation it now exposes every chaseable MVD player.
 * Draw and click both consume this same row offset. */
#define DP_POV_MAX_VISIBLE  10
#define DP_POV_SCROLLBAR_W   8
static int      dp_pov_scroll;
static int      dp_pov_visible_rows;
static int      dp_pov_total_rows;
static int      dp_pov_scroll_track_x, dp_pov_scroll_track_y;
static int      dp_pov_scroll_track_w, dp_pov_scroll_track_h;
static int      dp_pov_scroll_thumb_y, dp_pov_scroll_thumb_h;
/* Q2PRO-X Patch-3b MVD control row. Separate row below the
 * transport row that hosts MVD-only controls ([chase], [score],
 * POV selector, Director selector) so the transport row stays
 * transport-only. Laid out only when mode == DP_MODE_MVD2;
 * `dp_mvd_row_y` is only valid in that case. */
static int      dp_mvd_row_y;
/* Director selector pill. Visual family matches POV pill:
 * fixed-width "Director: <label>" label plus a compact popover
 * with the mode list on click. */
static int      dp_btn_director_x, dp_btn_director_w;
static bool     dp_director_chooser_open;
static int      dp_director_chooser_x, dp_director_chooser_y;
static int      dp_director_chooser_w, dp_director_chooser_h;
static int      dp_btn_stop_x;      /* stop playback + open browser */
static int      dp_btn_browse_x;    /* "open demo browser" shortcut */
/* Q2PRO-X: demo-playback overrides as two selector pills in the
 * same visual family as the Director pill. Each pill opens a
 * compact popover listing the 4 legal values — so long labels
 * ("force base", "no custom") aren't clipped against the narrow
 * transport-row pill width. */
static int      dp_btn_gun_x, dp_btn_gun_w;
static bool     dp_gun_chooser_open;
static int      dp_gun_chooser_x, dp_gun_chooser_y;
static int      dp_gun_chooser_w, dp_gun_chooser_h;
static int      dp_btn_skins_x, dp_btn_skins_w;
static bool     dp_skins_chooser_open;
static int      dp_skins_chooser_x, dp_skins_chooser_y;
static int      dp_skins_chooser_w, dp_skins_chooser_h;
/* Q2PRO-X demo analytics: pill opens a popover with rows
 * off/traffic/frags/pickups/all/settings. */
static int      dp_btn_ana_x, dp_btn_ana_w;
static bool     dp_ana_chooser_open;
static int      dp_ana_chooser_x, dp_ana_chooser_y;
static int      dp_ana_chooser_w, dp_ana_chooser_h;
/* Q2PRO-X demo analytics trail: pill opens a popover with preset
 * lifetime rows off/3s/5s/10s/30s/settings. */
static int      dp_btn_trail_x, dp_btn_trail_w;
static bool     dp_trail_chooser_open;
static int      dp_trail_chooser_x, dp_trail_chooser_y;
static int      dp_trail_chooser_w, dp_trail_chooser_h;
/* Q2PRO-X item timers: pill opens a popover with rows
 * off/world/strip/both/settings... */
static int      dp_btn_items_x, dp_btn_items_w;
static bool     dp_items_chooser_open;
static int      dp_items_chooser_x, dp_items_chooser_y;
static int      dp_items_chooser_w, dp_items_chooser_h;
/* Q2PRO-X: three extra settings-launcher buttons on the right side
 * of the transport row. Mirror the existing [gear] button pattern
 * (hide player, push menu, UI_SetCloseReturnCommand = demo_player_open
 * so menu close returns to demo playback). */
static int      dp_btn_vis_x;       /* Visibility Highlights      */
static int      dp_btn_pfx_x;       /* Particles & Effect         */
static int      dp_btn_vfx_x;       /* Visual FX                  */
/* Q2PRO-X: timescale slider button. Click opens a compact popover
 * with a horizontal log-scale slider (0.01..100 range, default
 * 1.0) and a reset pill. Sits to the left of the visibility /
 * FX cluster so it reads as a playback-speed control, not a
 * settings entry. */
/* Q2PRO-X: tscale and volume pills carry longer text labels
 * ("1.0x", "vol 70") than the narrow icon-square `dp_btn_w`
 * can show without overflowing into neighbouring buttons.
 * Store their widths separately and compute them in
 * dp_compute_layout to fit the widest reasonable label. */
static int      dp_btn_tscale_x;
static int      dp_btn_tscale_w;
static bool     dp_tscale_chooser_open;
static int      dp_tscale_chooser_x, dp_tscale_chooser_y;
static int      dp_tscale_chooser_w, dp_tscale_chooser_h;
static bool     dp_tscale_dragging;  /* Mouse1-held on slider area */
/* Q2PRO-X: demo-volume popover pill — same shape as tscale
 * (linear slider 0..1, reset to the `s_volume` default of 0.7).
 * Sits between browse and tscale so the two sliders form a
 * small audio/time cluster. */
static int      dp_btn_volume_x;
static int      dp_btn_volume_w;
static bool     dp_volume_chooser_open;
static int      dp_volume_chooser_x, dp_volume_chooser_y;
static int      dp_volume_chooser_w, dp_volume_chooser_h;
static bool     dp_volume_dragging;  /* Mouse1-held on slider area */
/* Top-row filename label — sits between the transport/MVD
 * cluster on the left and the right-side widgets. Populated in
 * dp_compute_layout whenever there's horizontal room. */
static int      dp_filename_x, dp_filename_y, dp_filename_w;
/* Q2PRO-X Patch-2 playlist controls. Only laid out when
 * PL_IsActive(); otherwise zeroed so click tests skip them. */
static int      dp_btn_pl_prev_x;
static int      dp_btn_pl_list_x;
static int      dp_btn_pl_next_x;
/* Chooser popover state. Opens on click of the "list" pill,
 * closes on outside click / Esc. */
static bool     dp_pl_chooser_open;
static int      dp_pl_chooser_x, dp_pl_chooser_y;
static int      dp_pl_chooser_w, dp_pl_chooser_h;
static int      dp_btn_gear_x;
static int      dp_btn_close_x;
static int      dp_btn_row_y;
/* Autohide countdown text rect. Sits left of the gear when
 * autohide is nonzero and interactive mode is off. */
static int      dp_countdown_x, dp_countdown_y;
static int      dp_countdown_w, dp_countdown_h;
static int      dp_btn_w, dp_btn_h;
static int      dp_font_w, dp_font_h, dp_pad, dp_row_h;

/* Timeline drag. */
static bool     dp_dragging_seek;
static float    dp_drag_progress;    /* live while dragging, 0..1 */

/* Duration estimation (seconds). Refreshed from frame / progress
 * whenever progress > a safe minimum. 0 = unknown. */
static float    dp_est_total_sec;

/* Borrowed projection entry: exact source identity and revision, never just
 * basename or entry count (a same-size rebuild invalidates all pointers). */
static char     dp_cached_source[MAX_OSPATH];
static char     dp_refreshed_for_source[MAX_OSPATH];
static const di_entry_t *dp_cached_entry;
static unsigned dp_last_index_revision;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int  dp_max_i(int a, int b) { return a > b ? a : b; }

static float dp_get_scale(void)
{
    float s = cl_demoplayer_overlay_scale ? cl_demoplayer_overlay_scale->value : 1.0f;
    if (s < 0.5f) s = 0.5f;
    if (s > 3.0f) s = 3.0f;
    return s;
}

static void dp_update_metrics(void)
{
    float s = dp_get_scale();
    dp_font_w = (int)(DP_BASE_FONT_W * s + 0.5f);
    dp_font_h = (int)(DP_BASE_FONT_H * s + 0.5f);
    if (dp_font_w < 4) dp_font_w = 4;
    if (dp_font_h < 4) dp_font_h = 4;
    dp_pad   = (int)(DP_BASE_PAD   * s + 0.5f);
    if (dp_pad < 2) dp_pad = 2;
    dp_btn_w = (int)(DP_BASE_BTN_W * s + 0.5f);
    dp_btn_h = (int)(DP_BASE_BTN_H * s + 0.5f);
    dp_row_h = (int)(DP_BASE_ROW_H * s + 0.5f);
}

static int dp_effective_alpha_u8(void)
{
    float a = cl_demoplayer_overlay_alpha ? cl_demoplayer_overlay_alpha->value : 0.9f;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    a *= SCR_OledGetUiAlpha();
    int v = (int)(a * 255.0f + 0.5f);
    if (v < 8) v = 8;
    if (v > 255) v = 255;
    return v;
}

static uint32_t dp_color(int r, int g, int b, int a)
{
    if (r < 0)   r = 0;
    if (r > 255) r = 255;
    if (g < 0)   g = 0;
    if (g > 255) g = 255;
    if (b < 0)   b = 0;
    if (b > 255) b = 255;
    if (a < 0)   a = 0;
    if (a > 255) a = 255;
    return MakeColor((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a);
}

static bool dp_point_in(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* Q2PRO-X 2026-04-28 typography Phase 3 closeout:
 *
 * Demo player overlay text comes in two flavours:
 *   - "chrome" — trusted, internally-formatted local strings: button
 *     labels ("x", playlist popup buttons), countdown labels, hint
 *     text, popup headers, formatted time strings.  These are safe to
 *     route through the Iskra atlas when `cl_browser_font_mode == 1`.
 *   - "raw" — untrusted byte streams: demo filenames, demo-recorded
 *     player names, server-supplied chat fragments.  These must stay
 *     byte-exact on the legacy R_DrawCharStretch path so a malformed
 *     demo path can't be silently rerendered.
 *
 * Phase 1 used a single `dp_draw_text` for both.  Phase 3 closeout
 * splits them: `dp_draw_text` is the chrome variant (gated by
 * `IFaceFont_BrowserEnabled()`), `dp_draw_text_raw` keeps the legacy
 * byte-exact path.  Existing callsites stay on `dp_draw_text` because
 * they're all trusted local UI; the demo-filename callsite is the one
 * exception and switches to `dp_draw_text_raw` explicitly. */
static void dp_draw_text_common(int x, int y, int max_w, const char *s,
                                uint32_t color, int font_pic, bool chrome)
{
    if (!s || !*s) return;
    int max_chars = max_w / dp_font_w;
    if (max_chars <= 0) return;
    R_SetColor(color);
    char buf[128];
    Q_strlcpy(buf, s, sizeof(buf));
    int n = (int)strlen(buf);
    if (n > max_chars) {
        if (max_chars > 3) {
            buf[max_chars - 1] = '.';
            buf[max_chars - 2] = '.';
            buf[max_chars - 3] = '.';
            buf[max_chars]     = 0;
            n = max_chars;
        } else {
            buf[max_chars] = 0;
            n = max_chars;
        }
    }
    bool modern = chrome && IFaceFont_BrowserEnabled();
    for (int i = 0; i < n; i++) {
        if (modern)
            IFaceFont_DrawByteSized(x + i * dp_font_w, y, (uint8_t)buf[i],
                                    dp_font_w, dp_font_h, font_pic);
        else
            R_DrawCharStretch(x + i * dp_font_w, y, dp_font_w, dp_font_h, 0,
                              (uint8_t)buf[i], font_pic);
    }
    R_ClearColor();
    R_SetAlpha(1.0f);
}

static void dp_draw_text(int x, int y, int max_w, const char *s,
                         uint32_t color, int font_pic)
{
    dp_draw_text_common(x, y, max_w, s, color, font_pic, /*chrome=*/true);
}

/* Q2PRO-X 2026-04-28 demo metadata v2 follow-up: dp_draw_text_raw
 * was used only by the top-row filename label, which has since
 * been removed from the overlay.  Keep the helper available for
 * future raw byte-exact text paths so the chrome / raw split
 * stays a single edit away. */
__attribute__((unused))
static void dp_draw_text_raw(int x, int y, int max_w, const char *s,
                             uint32_t color, int font_pic)
{
    dp_draw_text_common(x, y, max_w, s, color, font_pic, /*chrome=*/false);
}

/* Q2PRO-X: shared helpers for the popup close-button. Every
 * chooser popover (POV / playlist / director / gun / skins /
 * tscale / volume) gets a small "x" tile in its top-right
 * corner — mouse-only users can dismiss without ESC or
 * clicking outside. Helpers keep the placement math and the
 * draw/hit-test code in one place so all popups stay visually
 * consistent. */
#define DP_POPUP_CLOSE_W(font_w)  ((font_w) * 3)
#define DP_POPUP_CLOSE_H(font_h)  ((font_h) + 2)
#define DP_POPUP_CLOSE_MARGIN     2

static void dp_popup_close_rect(int pop_x, int pop_y, int pop_w,
                                int *out_x, int *out_y,
                                int *out_w, int *out_h)
{
    int w = DP_POPUP_CLOSE_W(dp_font_w);
    int h = DP_POPUP_CLOSE_H(dp_font_h);
    *out_x = pop_x + pop_w - w - DP_POPUP_CLOSE_MARGIN;
    *out_y = pop_y + DP_POPUP_CLOSE_MARGIN;
    *out_w = w;
    *out_h = h;
}

static void dp_draw_popup_close(int pop_x, int pop_y, int pop_w,
                                int hx, int hy, int a8, int font_pic)
{
    int x, y, w, h;
    dp_popup_close_rect(pop_x, pop_y, pop_w, &x, &y, &w, &h);
    bool hover = dp_point_in(hx, hy, x, y, w, h);
    R_DrawFill32(x, y, w, h,
                 hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(140, 60, 60, a8))
                       : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(70, 35, 35, a8)));
    int tx = x + (w - dp_font_w) / 2;
    int ty = y + (h - dp_font_h) / 2;
    dp_draw_text(tx, ty, w, "x",
                 hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 220, 220, 255))
                       : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(220, 180, 180, 255)),
                 font_pic);
}

static bool dp_popup_close_hit(int hx, int hy,
                               int pop_x, int pop_y, int pop_w)
{
    int x, y, w, h;
    dp_popup_close_rect(pop_x, pop_y, pop_w, &x, &y, &w, &h);
    return dp_point_in(hx, hy, x, y, w, h);
}

/* Format seconds as MM:SS (or H:MM:SS if over an hour). */
static void dp_fmt_time(char *out, size_t outsz, float seconds)
{
    if (!(seconds >= 0)) seconds = 0;
    int sec_total = (int)seconds;
    int h = sec_total / 3600;
    int m = (sec_total / 60) % 60;
    int s = sec_total % 60;
    if (h > 0)
        Q_snprintf(out, outsz, "%d:%02d:%02d", h, m, s);
    else
        Q_snprintf(out, outsz, "%d:%02d", m, s);
}

/* HUD-space mouse. Same translation as DB. */
static void dp_get_hud_mouse(int *hx, int *hy)
{
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    int cx, cy;
    SCR_WindowToContent(dp_mouse_px, dp_mouse_py, &cx, &cy);
    if (dp_hud_w > 0 && cw > 0) {
        *hx = cx * dp_hud_w / cw;
        *hy = cy * dp_hud_h / ch;
    } else {
        *hx = cx;
        *hy = cy;
    }
}

/* ------------------------------------------------------------------ */
/* Mode detection                                                      */
/* ------------------------------------------------------------------ */

/* Resolve the current demo-playback mode + transport data.
 * `*out_progress` is 0..1; `*out_paused` is the observable pause
 * state; `*out_frame` is the current frame counter. Returns
 * DP_MODE_NONE when no demo is playing. */
static dp_mode_t dp_detect_mode(float *out_progress, bool *out_paused,
                                int *out_frame)
{
    if (out_progress) *out_progress = 0.0f;
    if (out_paused)   *out_paused   = false;
    if (out_frame)    *out_frame    = 0;

#if USE_MVD_CLIENT
    if (sv_running->integer == ss_broadcast) {
        float p = 0.0f;
        bool  pa = false;
        int   fn = 0;
        bool got_status = MVD_GetDemoStatus(&p, &pa, &fn);
        if (got_status || MVD_IsDemoPlaying()) {
            /* MVD_GetDemoStatus can return false on a legitimately
             * playing demo when `demosize == 0` (some streamed /
             * early-playback paths). Fall back to the looser
             * `MVD_IsDemoPlaying` — progress and frame stay zero
             * in that case and the duration estimator shows "?"
             * until the numbers actually populate. */
            if (sv_paused && cl_paused &&
                sv_paused->integer && cl_paused->integer)
                pa = true;
            if (out_progress) *out_progress = p;
            if (out_paused)   *out_paused   = pa;
            if (out_frame)    *out_frame    = fn;
            return DP_MODE_MVD2;
        }
    }
#endif
    if (cls.demo.playback) {
        /* Relaxed gate: we previously required
         * `cls.demo.file_size && !cls.demo.compat`, but that kept
         * the overlay from opening on compat-mode demos and on
         * playback paths where `file_size` isn't populated up
         * front (some streamed / short demos). Progress will just
         * be zero and the total-time readout shows "?" until the
         * estimator converges — the transport buttons + timeline
         * still work because `seek +N` / `seek -N` don't depend
         * on file_size. */
        if (out_progress) *out_progress = cls.demo.file_size
            ? cls.demo.file_progress : 0.0f;
        if (out_paused)   *out_paused   =
            (sv_paused && cl_paused &&
             sv_paused->integer && cl_paused->integer);
        if (out_frame)    *out_frame    = cls.demo.frames_read;
        return DP_MODE_DM2;
    }
    return DP_MODE_NONE;
}

/* Estimate total duration from current frame + progress. Requires
 * progress to be safely positive so division is stable. Returns the
 * cached value otherwise. */
static void dp_update_duration_estimate(float progress, int frame)
{
    if (progress >= 0.02f && frame > 0) {
        float est = (float)frame / (progress * BASE_FRAMERATE);
        /* Low-pass filter — one-pole smoothing so the estimate is
         * stable as progress accumulates. */
        if (dp_est_total_sec <= 0.0f)
            dp_est_total_sec = est;
        else
            dp_est_total_sec = dp_est_total_sec * 0.9f + est * 0.1f;
    }
}

static void dp_reset_duration_estimate(void)
{
    dp_est_total_sec = 0.0f;
}

/* ------------------------------------------------------------------ */
/* Playback commands                                                   */
/* ------------------------------------------------------------------ */

/* Forward decls — seek-step helpers are defined alongside the
 * input handlers further down but are referenced from DP_Draw's
 * hold-to-repeat tick. */
static int dp_seek_step_sec(void);
static int dp_seek_jump_sec(void);

static void dp_cmd_seek_rel(int seconds)
{
    /* Com_ParseTimespec rejects the 's' suffix (utils.c:339) — the
     * relative timespec grammar is just `N[.FFF]` or `M:SS[.FFF]`.
     * Using `seek +5s` was producing `Invalid relative timespec` in
     * the console; `seek +5` is the correct form. */
    char buf[32];
    if (seconds >= 0)
        Q_snprintf(buf, sizeof(buf), "seek +%d\n", seconds);
    else
        Q_snprintf(buf, sizeof(buf), "seek -%d\n", -seconds);
    Cbuf_AddText(&cmd_buffer, buf);
}

static void dp_cmd_seek_percent(float pct)
{
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    char buf[32];
    Q_snprintf(buf, sizeof(buf), "seek %.2f%%\n", pct);
    Cbuf_AddText(&cmd_buffer, buf);
}

static void dp_cmd_play_pause(void)
{
    /* Q2's "pause" toggles sv_paused; cl_paused follows. Works for
     * both dm2 and mvd broadcast playback. */
    Cbuf_AddText(&cmd_buffer, "pause\n");
}

static void dp_cmd_chase_toggle(void)
{
    /* `chase` with no args toggles MVD observe mode (free camera
     * ↔ chase). Only meaningful in MVD broadcast. */
    Cbuf_AddText(&cmd_buffer, "chase\n");
}

static void dp_cmd_score(void)
{
    Cbuf_AddText(&cmd_buffer, "score\n");
}

/* Gear icon (matches the SB/DB pattern byte-for-byte). Kept local
 * to avoid cross-module coupling. */
static void dp_draw_gear_icon(int x, int y, int w, int h, uint32_t color)
{
    int size = (w < h ? w : h) - 6;
    if (size < 7) size = (w < h ? w : h) - 2;
    if (size < 5) return;
    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = dp_max_i(1, size / 5);
    int core  = dp_max_i(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;
    R_DrawFill32(cx, gy, core, tooth, color);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, cy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, color);
    R_DrawFill32(gx + tooth,            gy + tooth,            tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth,            tooth, tooth, color);
    R_DrawFill32(gx + tooth,            gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(cx, cy, core, core, color);
}

/* Forward-declared here — defined below. Opens the Demo Player
 * settings menu, arranging for the overlay to re-open when the
 * user backs out. Same dance SB/CB/DB use. */
static void dp_hide_player(void);

/* Q2PRO-X: demo-volume glue. Uses `S_SetVolumeOverride` to have
 * the sound mixer multiply live `s_volume` by our value for the
 * duration of demo playback. The `s_volume` cvar itself is NEVER
 * written, so the user's live-game setting is immune to:
 *   - config-save while the multiplier is active
 *   - alt+F4 / process kill mid-demo
 *   - forced `disconnect` or stop-demo that skips the overlay's
 *     mode=NONE transition
 * If the "restore" path is skipped, the multiplier is still
 * in-memory only — the process ends and it vanishes. */
static void dp_apply_demo_volume(void)
{
    if (!cl_demoplayer_volume) return;
    S_SetVolumeOverride(cl_demoplayer_volume->value);
    dp_volume_override_active = true;
}

static void dp_restore_demo_volume(void)
{
    if (!dp_volume_override_active) return;
    S_SetVolumeOverride(-1.0f);   /* clear — mixer uses plain s_volume */
    dp_volume_override_active = false;
}

/* Live-update while the user drags the demo-volume slider
 * during a demo. If no demo is playing, the cvar just persists
 * to `q2pro-x.cfg` and applies at the next playback start. */
static void cl_demoplayer_volume_changed(cvar_t *self)
{
    if (!dp_volume_override_active) return;
    S_SetVolumeOverride(self->value);
}
static void dp_open_settings_menu(void)
{
    /* Hide the player before pushing the menu so the user doesn't
     * briefly see both layered. UI_OpenMenu(UIMENU_NONE) wipes any
     * pushed menu layer + clears KEY_MENU internally via
     * UI_ForceMenuOff. UI_SetCloseReturnCommand arranges for the
     * overlay to re-open when the settings menu is dismissed. */
    dp_hide_player();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("demo_player_open\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_demoplayer\n");
}

/* Generic settings-menu launcher — pushes the given menu page
 * the same way dp_open_settings_menu does, so the three new
 * buttons (vis / pfx / vfx) behave identically: hide the player,
 * open the requested page, and restore the overlay on close. */
static void dp_open_named_menu(const char *menu_name)
{
    if (!menu_name || !*menu_name) return;
    dp_hide_player();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("demo_player_open\n");
    char buf[64];
    Q_snprintf(buf, sizeof(buf), "pushmenu %s\n", menu_name);
    Cbuf_AddText(&cmd_buffer, buf);
}

/* Label lookups for the two demo-playback override pills. During
 * testing the 4-way `cl_gun` mapping collapsed into two visible
 * outcomes (`full` shows the gun, everything else hides it —
 * likely because of the user's wide-FOV / hand setup). Simplified
 * to a binary honest selector:
 *   0 = show gun  (force cl_gun=2 — bypass FOV / hand gates)
 *   1 = hide gun  (force cl_gun=0) */
static const char *dp_gun_label(int v)
{
    switch (v) {
    case 1:  return "hide gun";
    default: return "show gun";
    }
}

static const char *dp_skins_label(int v)
{
    /* Two honest states only — during testing the intermediate
     * cl_noskins values all collapsed into one of these two
     * visual outcomes on the user's content set. Simpler selector
     * = clearer effect.
     *   0 = original  — skins as the players chose in-game
     *   1 = no skins  — everyone rendered as male/grunt */
    switch (v) {
    case 1:  return "no skins";
    default: return "original";
    }
}

/* Q2PRO-X timescale slider math. Log-scale mapping so the full
 * 0.01..100 range is a symmetric 100× step on either side of
 * the default 1.0 — slider midpoint lands on 1.0 naturally
 * instead of at ~0.01 like a linear mapping would. */
#define DP_TSCALE_MIN   0.01f
#define DP_TSCALE_MAX   100.0f
#define DP_TSCALE_DEF   1.0f

static float dp_tscale_read(void)
{
    cvar_t *v = Cvar_FindVar("timescale");
    float raw = v ? v->value : DP_TSCALE_DEF;
    if (raw < DP_TSCALE_MIN) raw = DP_TSCALE_MIN;
    if (raw > DP_TSCALE_MAX) raw = DP_TSCALE_MAX;
    return raw;
}

static void dp_tscale_write(float v)
{
    if (v < DP_TSCALE_MIN) v = DP_TSCALE_MIN;
    if (v > DP_TSCALE_MAX) v = DP_TSCALE_MAX;
    /* FROM_CODE — timescale is CVAR_CHEAT. CL_CheatsOK returns
     * true for `.dm2` playback but false for MVD broadcast
     * playback (sv_running non-zero). FROM_CODE bypasses the
     * cheat guard. Safe because this path only runs while the
     * user drags the overlay slider — no remote authority. */
    cvar_t *cv = Cvar_FindVar("timescale");
    if (!cv) cv = Cvar_Get("timescale", "1", 0);
    Cvar_SetValue(cv, v, FROM_CODE);
}

static float dp_tscale_to_fraction(float v)
{
    if (v <= DP_TSCALE_MIN) return 0.0f;
    if (v >= DP_TSCALE_MAX) return 1.0f;
    float lo = logf(DP_TSCALE_MIN);
    float hi = logf(DP_TSCALE_MAX);
    return (logf(v) - lo) / (hi - lo);
}

static float dp_tscale_from_fraction(float f)
{
    if (f <= 0.0f) return DP_TSCALE_MIN;
    if (f >= 1.0f) return DP_TSCALE_MAX;
    float lo = logf(DP_TSCALE_MIN);
    float hi = logf(DP_TSCALE_MAX);
    return expf(lo + (hi - lo) * f);
}

/* Q2PRO-X: demo-volume slider — linear 0..1 scale, reset to
 * 0.7 (the engine's `s_volume` default). Writes go to
 * `cl_demoplayer_volume` (the mixer override is re-applied via
 * its changed callback so the new value takes effect live). */
#define DP_VOLUME_MIN   0.0f
#define DP_VOLUME_MAX   1.0f
#define DP_VOLUME_DEF   0.7f

static float dp_volume_read(void)
{
    if (!cl_demoplayer_volume) return DP_VOLUME_DEF;
    float raw = cl_demoplayer_volume->value;
    if (raw < DP_VOLUME_MIN) raw = DP_VOLUME_MIN;
    if (raw > DP_VOLUME_MAX) raw = DP_VOLUME_MAX;
    return raw;
}

static void dp_volume_write(float v)
{
    if (v < DP_VOLUME_MIN) v = DP_VOLUME_MIN;
    if (v > DP_VOLUME_MAX) v = DP_VOLUME_MAX;
    if (!cl_demoplayer_volume) return;
    /* FROM_CONSOLE so the autosave layer picks it up and persists
     * to q2pro-x.cfg. The cvar's `changed` callback re-applies
     * `S_SetVolumeOverride` when a demo is playing. */
    Cvar_SetValue(cl_demoplayer_volume, v, FROM_CONSOLE);
}

static float dp_volume_to_fraction(float v)
{
    if (v <= DP_VOLUME_MIN) return 0.0f;
    if (v >= DP_VOLUME_MAX) return 1.0f;
    return (v - DP_VOLUME_MIN) / (DP_VOLUME_MAX - DP_VOLUME_MIN);
}

static float dp_volume_from_fraction(float f)
{
    if (f <= 0.0f) return DP_VOLUME_MIN;
    if (f >= 1.0f) return DP_VOLUME_MAX;
    return DP_VOLUME_MIN + (DP_VOLUME_MAX - DP_VOLUME_MIN) * f;
}

/* (Previously a cycle-on-click helper for the gun/skins pills.
 * Superseded by the popover selectors — clicks now open a
 * chooser and row clicks write the cvar directly with
 * FROM_CONSOLE. Kept here as a breadcrumb in case a future
 * non-popover binding wants the cycle behavior back.) */

/* Browser shortcut from inside a playing demo.
 *
 * Updated contract (2026-04-23):
 *   - leave the player overlay's visibility alone — just open the
 *     browser on top. The browser is modal (DB_IsActive routes
 *     all input to the browser per input.c), so overlay buttons
 *     can't be clicked while it's up even though they render.
 *   - autohide is paused while `DB_IsActive()` is true (see the
 *     `interactive_busy` branch in DP_Draw), so the overlay
 *     doesn't fossilize into hidden during a long browse session
 *   - on browser close, overlay is still visible with no restore
 *     needed — the user sees their demo as before
 *
 * Why the rewrite: the previous design hid the player and set
 * `UI_SetCloseReturnCommand("demo_player_open")` to restore, but
 * that infra only fires on menu force-close. The demo browser is
 * a top-level overlay (not a menu), so the return command never
 * ran and the player stayed hidden after browsing. Coexistence
 * is simpler and fixes both the overlay-browse-button path AND
 * the hotkey-open path in one stroke.
 *
 * If the user launches a different demo from the browser,
 * `cls.demo.playback` transitions through NONE and back to DM2
 * /MVD2 and the overlay's normal playback-start logic takes over. */
static void dp_open_browser_shortcut(void)
{
    /* Refresh the autohide timer so the overlay doesn't fade the
     * moment the browser opens if the user was near the end of
     * the idle window. `interactive_busy` keeps it alive while
     * the browser is up, but the reset makes the post-close
     * re-appearance time feel natural. */
    dp_visible_since_ms = Sys_Milliseconds();
    Cbuf_AddText(&cmd_buffer, "demo_browser_open\n");
}

/* Physical playback identity survives recorded-mod FS restarts. */
static const char *dp_current_demo_source(void)
{
#if USE_MVD_CLIENT
    if (sv_running && sv_running->integer == ss_broadcast) {
        const char *path = MVD_GetCurrentDemoPath();
        if (path && *path) return path;
    }
#endif
    return cls.demo.playback ? cls.demo.source_path : "";
}

static const char *dp_current_demo_filename(void)
{
    const char *path = dp_current_demo_source();
    return path && *path ? COM_SkipPath(path) : cls.servername;
}

/* ------------------------------------------------------------------ */
/* MVD POV gun diagnostics                                             */
/* ------------------------------------------------------------------ */

/* Classify the first-person POV-gun rendering state during MVD
 * chase playback. The user expects the chased player's weapon
 * model to render like in live play (subject to cl_gun / hand
 * settings); when it doesn't, the overlay should tell them
 * which of three things is actually happening — not silently
 * draw nothing.
 *
 *   INACTIVE            — not a relevant context (not MVD,
 *                         not chasing, etc.); don't show a note
 *   WARMUP              — too early to judge; waiting to see
 *                         the first real gunindex update after
 *                         demo start or a target switch
 *   VISIBLE             — gun data is present and local
 *                         settings allow rendering
 *   HIDDEN_BY_SETTINGS  — data would render, but the user's
 *                         own cvars (cl_gun 0 or
 *                         cl_gun 1 + info_hand 2) suppress it
 *   UNAVAILABLE         — warm-up expired and the chased
 *                         player's ps.gunindex never became
 *                         non-zero, which typically means the
 *                         recorder stripped POV gun updates
 *                         (sv_mvd_nogun 1 or equivalent)
 */
typedef enum {
    DP_MVD_GUN_INACTIVE = 0,
    DP_MVD_GUN_WARMUP,
    DP_MVD_GUN_VISIBLE,
    DP_MVD_GUN_FALLBACK,
    DP_MVD_GUN_HIDDEN_BY_SETTINGS,
    DP_MVD_GUN_UNAVAILABLE,
} dp_mvd_gun_status_t;

/* Warm-up window — give MVD chase a generous grace period
 * before declaring the gun unavailable. Target switches in
 * MVD can take a few hundred ms for the next full-state
 * update to arrive; 2 seconds is past that but still
 * responsive. */
#define DP_MVD_GUN_WARMUP_MS 2000

/* Per-target observation state — reset on chase-target
 * change, demo change, or mode leaving MVD. Tracked with
 * sanitised display name of the target; a change there is
 * the authoritative "new observation session" edge. */
static char     dp_mvd_gun_last_target[64];
static unsigned dp_mvd_gun_target_start_ms;
static bool     dp_mvd_gun_saw_once;
/* One-shot console latch. Cleared alongside the target
 * observation state so a different demo or a different
 * target can trigger the diagnostic again. */
static bool     dp_mvd_gun_console_printed;

static void dp_mvd_gun_reset_observation(void)
{
    dp_mvd_gun_last_target[0]   = 0;
    dp_mvd_gun_target_start_ms  = 0;
    dp_mvd_gun_saw_once         = false;
    dp_mvd_gun_console_printed  = false;
    /* The fallback animation state machine in vwep.c is part of
     * the same per-playback lifecycle — clear it on the same
     * edges (demo end, mode leaving MVD). Snap-on-class-change
     * is handled internally. */
    CL_MVDFallbackAnim_Reset();
}

static dp_mvd_gun_status_t dp_get_mvd_gun_status(dp_mode_t mode)
{
    if (mode != DP_MODE_MVD2)
        return DP_MVD_GUN_INACTIVE;

    /* No active chase target — nothing to diagnose. Free-cam
     * viewing doesn't show a POV gun either way and it's not
     * the symptom the user reported. */
    const char *target_raw = MVD_GetChaseTarget();
    if (!target_raw || !target_raw[0])
        return DP_MVD_GUN_INACTIVE;

    /* Use the sanitised form as the key so the observation
     * state stays stable when the raw bytes contain non-ASCII
     * that string-compares differently frame-to-frame. */
    char target_key[64];
    DI_MakeDisplayLabel(target_key, sizeof(target_key), target_raw);

    /* Target-switch edge — reset the per-target observation
     * and the console-print latch so the diagnostic can fire
     * again for the new chase. */
    if (Q_strncasecmp(target_key, dp_mvd_gun_last_target,
                      sizeof(dp_mvd_gun_last_target)) != 0) {
        Q_strlcpy(dp_mvd_gun_last_target, target_key,
                  sizeof(dp_mvd_gun_last_target));
        dp_mvd_gun_target_start_ms = cls.realtime;
        dp_mvd_gun_saw_once        = false;
        dp_mvd_gun_console_printed = false;
    }

    unsigned gunidx = cl.frame.ps.gunindex & GUNINDEX_MASK;
    if (gunidx)
        dp_mvd_gun_saw_once = true;

    /* User-controlled suppression of a would-be-drawn gun.
     * Checked BEFORE declaring unavailability so a user who
     * has cl_gun 0 and is watching an MVD that does carry gun
     * updates still sees "hidden by settings" rather than a
     * misleading "unavailable". */
    cvar_t *cl_gun       = Cvar_FindVar("cl_gun");
    cvar_t *info_hand    = Cvar_FindVar("hand");
    int cl_gun_val = cl_gun ? cl_gun->integer : 1;
    int hand_val   = info_hand ? info_hand->integer : 0;

    if (cl_gun_val < 1)
        return DP_MVD_GUN_HIDDEN_BY_SETTINGS;
    if (cl_gun_val == 1 && hand_val == 2)
        return DP_MVD_GUN_HIDDEN_BY_SETTINGS;

    /* Positive path — gun index is live and the model slot
     * resolves to an actual loaded model. */
    if (gunidx && cl.model_draw[gunidx])
        return DP_MVD_GUN_VISIBLE;

    /* Entity-weapon fallback. If ps->gunindex is absent (stripped
     * by sv_mvd_nogun or similar) but the chased player's entity
     * still carries a VWEP identity we can map to a precached
     * v_*.md2, CL_AddViewWeapon is drawing that fallback model
     * right now — we report it honestly as such rather than
     * silent "unavailable". */
    if (CL_ResolvePOVModelIndexForSlot(cl.frame.clientNum) > 0)
        return DP_MVD_GUN_FALLBACK;

    /* Warm-up: we might just not have received the first
     * playerstate update carrying gunindex yet, nor the entity
     * VWEP attachment. Hold judgment. */
    unsigned elapsed_ms = cls.realtime - dp_mvd_gun_target_start_ms;
    if (elapsed_ms < DP_MVD_GUN_WARMUP_MS && !dp_mvd_gun_saw_once)
        return DP_MVD_GUN_WARMUP;

    /* Past warm-up with neither exact gun data nor entity-derived
     * fallback — the stream genuinely doesn't expose a weapon
     * identity we can render. Most likely recorded with both
     * gun-state and VWEP attachment stripped, but we don't claim
     * archival certainty. */
    if (!dp_mvd_gun_saw_once)
        return DP_MVD_GUN_UNAVAILABLE;

    /* Saw gun data before but not right now (weapon-switch
     * gap, mid-animation, etc.) — treat as transiently
     * visible rather than unavailable. */
    return DP_MVD_GUN_VISIBLE;
}

static const char *dp_mvd_gun_status_label(dp_mvd_gun_status_t s)
{
    switch (s) {
    case DP_MVD_GUN_VISIBLE:            return "visible";
    case DP_MVD_GUN_FALLBACK:           return "fallback";
    case DP_MVD_GUN_HIDDEN_BY_SETTINGS:
        /* No label — the "gun: show/hide" pill already shows
         * exactly this state. Printing "hidden by settings"
         * alongside "hide gun" is just noise. */
        return NULL;
    case DP_MVD_GUN_UNAVAILABLE:        return "unavailable in this MVD";
    case DP_MVD_GUN_WARMUP:             return "...";
    default:                            return NULL;
    }
}

/* Fire the one-shot console diagnostic when we just
 * transitioned into UNAVAILABLE. Called from DP_Draw so the
 * status classifier is evaluated per-frame but the print
 * itself happens at most once per target per demo. */
static void dp_mvd_gun_emit_console_once(dp_mvd_gun_status_t s)
{
    if (s != DP_MVD_GUN_UNAVAILABLE) return;
    if (dp_mvd_gun_console_printed)  return;
    dp_mvd_gun_console_printed = true;
    Com_Printf(
        "MVD POV gun unavailable: this stream carries neither "
        "playerstate gun updates nor a decodable weapon attachment "
        "on the chased player entity (likely recorded with "
        "sv_mvd_nogun 1 and VWEP stripped, or an equivalent path).\n");
}

/* Q2PRO-X Patch-3a POV row — one per MVD player currently
 * listable in the chooser. The raw name is authoritative and
 * must be fed to `MVD_SetChaseTarget()` unchanged; the display
 * form is a `DI_MakeDisplayLabel`-sanitised copy used for the
 * font (printable ASCII only — so bytes from non-ASCII skins
 * render as `\xNN` escapes instead of mojibake or empty cells).
 * Sorting is done by display so the chooser order matches what
 * the user sees; the raw name rides along so switching still
 * hits the exact MVD target. */
typedef struct {
    char raw[16];
    char display[64];
} dp_pov_row_t;

static int dp_build_pov_rows(dp_pov_row_t *out, int max)
{
    char raws[MAX_CLIENTS][16];
    int n = MVD_GetPlayerList(raws, MAX_CLIENTS);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        Q_strlcpy(out[i].raw, raws[i], sizeof(out[i].raw));
        DI_MakeDisplayLabel(out[i].display, sizeof(out[i].display),
                            raws[i]);
    }
    /* Bubble sort by sanitised display, case-insensitive.
     * MAX_CLIENTS is small; no need for anything fancier, and
     * this guarantees draw/click see exactly the same order. */
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0; j--) {
            if (Q_stricmp(out[j - 1].display, out[j].display) > 0) {
                dp_pov_row_t tmp = out[j - 1];
                out[j - 1] = out[j];
                out[j] = tmp;
            } else {
                break;
            }
        }
    }
    return n;
}

static int dp_pov_visible_count(int total)
{
    if (total <= 0)
        return 0;
    return min(total, DP_POV_MAX_VISIBLE);
}

static void dp_pov_clamp_scroll(int total, int visible)
{
    int max_scroll = max(0, total - visible);
    dp_pov_scroll = Q_clip(dp_pov_scroll, 0, max_scroll);
}

static void dp_pov_scroll_by(int rows)
{
    dp_pov_clamp_scroll(dp_pov_total_rows, dp_pov_visible_rows);
    dp_pov_scroll += rows;
    dp_pov_clamp_scroll(dp_pov_total_rows, dp_pov_visible_rows);
}

/* Start a freshly-opened chooser at the current POV when possible.
 * This is especially useful after a manual selection near the end of
 * a long list: reopening must not jump back to the first ten names. */
static void dp_pov_reveal_current(void)
{
    dp_pov_row_t rows[MAX_CLIENTS];
    int n = dp_build_pov_rows(rows, MAX_CLIENTS);
    int visible = dp_pov_visible_count(n);
    const char *current = MVD_GetChaseTarget();

    dp_pov_total_rows = n;
    dp_pov_visible_rows = visible;
    dp_pov_clamp_scroll(n, visible);
    if (!current || visible <= 0)
        return;

    for (int i = 0; i < n; i++) {
        if (Q_stricmp(current, rows[i].raw))
            continue;
        if (i < dp_pov_scroll)
            dp_pov_scroll = i;
        else if (i >= dp_pov_scroll + visible)
            dp_pov_scroll = i - visible + 1;
        dp_pov_clamp_scroll(n, visible);
        return;
    }
}

static void dp_refresh_cached_entry(void)
{
    DI_EnsureLoaded();
    const char *path = dp_current_demo_source();
    unsigned revision = DI_Revision();
    if (!FS_pathcmp(path, dp_cached_source) && revision == dp_last_index_revision)
        return;
    if (FS_pathcmp(path, dp_cached_source))
        dp_pov_scroll = 0;
    Q_strlcpy(dp_cached_source, path, sizeof(dp_cached_source));
    dp_last_index_revision = revision;
    dp_cached_entry = DI_FindEntryByPath(path);
}

/* Live-data fallback for the player list when we couldn't find the
 * demo in the index. Builds a comma-joined list from cl.clientinfo.
 * Same behaviour `CL_GetDemoInfo` / `parse_info_string` produced at
 * index-build time, just from live state. Output truncated to
 * `outsz - 1`. */
static void dp_build_players_live(char *out, size_t outsz, bool mvd)
{
    out[0] = 0;
    size_t used = 0;
    char names[MAX_CLIENTS][16];
    int count=mvd ? MVD_GetPlayerList(names,MAX_CLIENTS) : MAX_CLIENTS;
    for (int i = 0; i < count; i++) {
        const char *n = mvd ? names[i] : cl.clientinfo[i].name;
        if (!n || !*n) continue;
        size_t nl  = strlen(n);
        size_t add = nl + (used ? 1 : 0);
        if (used + add + 1 >= outsz) break;
        if (used) {
            out[used++] = ',';
        }
        memcpy(out + used, n, nl);
        used += nl;
        out[used] = 0;
    }
}

/* Format a `YYYY-MM-DD` date from the cached index entry's mtime.
 * Writes `unknown` when no index entry is available. */
static void dp_format_date(char *out, size_t outsz)
{
    if (!dp_cached_entry || dp_cached_entry->mtime <= 0) {
        Q_strlcpy(out, "unknown", outsz);
        return;
    }
    time_t t = (time_t)dp_cached_entry->mtime;
    struct tm *tm = localtime(&t);
    if (!tm) {
        Q_strlcpy(out, "unknown", outsz);
        return;
    }
    strftime(out, outsz, "%Y-%m-%d", tm);
}

/* ------------------------------------------------------------------ */
/* Q2PRO-X Patch-3b: MVD director modes                                */
/* ------------------------------------------------------------------ */

/* Values mirror `cl_demoplayer_mvd_director_mode`. Enum exists so
 * the UI doesn't pass naked integers around, but cvar read/write is
 * still the source of truth — the user (or a bind) can set the cvar
 * directly and the pill + popover will reflect it on the next draw. */
typedef enum {
    DP_DIR_OFF       = 0,
    DP_DIR_NEXT_FRAG = 1,    /* Round 2 — future-event mode */
    DP_DIR_QUAD      = 2,    /* current-state */
    DP_DIR_PENTA     = 3,    /* current-state */
    DP_DIR_LEADER    = 4,    /* current-state */
    DP_DIR_COUNT
} dp_director_mode_t;

/* Minimum cooldown when manual POV override pauses the director.
 * Even for current-state modes where `lead_sec` doesn't apply, the
 * cooldown is a ping-pong guard only: it stops the director from
 * re-firing in the same frame as the manual pick. It is NOT meant
 * to sit on the manual POV for several seconds — a long cooldown
 * causes missed upcoming frag events. Keep it short. */
#define DP_DIRECTOR_COOLDOWN_MIN_MS   500

/* Manual-override pause state. Timestamp (cls.realtime) until
 * which the director is paused; 0 when no pause is active. Set
 * any time the user picks a new POV target manually. */
static unsigned dp_director_manual_pause_until_ms;

/* Last target the director itself switched to. Used for stability
 * so we don't re-emit `chase` every frame when the intended
 * target hasn't changed. Stored as raw MVD name. */
static char     dp_director_last_target[16];

static int dp_director_mode(void)
{
    if (!cl_demoplayer_mvd_director_mode)
        return DP_DIR_OFF;
    int v = cl_demoplayer_mvd_director_mode->integer;
    if (v < 0 || v >= DP_DIR_COUNT) return DP_DIR_OFF;
    return v;
}

static const char *dp_director_mode_label(int m)
{
    switch (m) {
    case DP_DIR_OFF:       return "off";
    case DP_DIR_NEXT_FRAG: return "next frag";
    case DP_DIR_QUAD:      return "quad";
    case DP_DIR_PENTA:     return "penta";
    case DP_DIR_LEADER:    return "leader";
    default:               return "?";
    }
}

/* Parse a user-friendly token (used by demo_director_set) into a
 * mode id. Returns -1 on unknown input. Accepted: "off", "next",
 * "next_frag", "nextfrag", "quad", "penta", "pent", "leader". */
static int dp_director_mode_from_name(const char *s)
{
    if (!s || !*s) return -1;
    if (!Q_stricmp(s, "off"))       return DP_DIR_OFF;
    if (!Q_stricmp(s, "next")       ||
        !Q_stricmp(s, "next_frag")  ||
        !Q_stricmp(s, "nextfrag"))  return DP_DIR_NEXT_FRAG;
    if (!Q_stricmp(s, "quad"))      return DP_DIR_QUAD;
    if (!Q_stricmp(s, "penta")      ||
        !Q_stricmp(s, "pent"))      return DP_DIR_PENTA;
    if (!Q_stricmp(s, "leader"))    return DP_DIR_LEADER;
    return -1;
}

static void dp_director_set_mode(int m)
{
    if (m < 0 || m >= DP_DIR_COUNT) return;
    if (cl_demoplayer_mvd_director_mode)
        Cvar_SetInteger(cl_demoplayer_mvd_director_mode, m, FROM_CONSOLE);
    /* Reset the last-target latch so arming a fresh mode actually
     * fires a chase command even if the first candidate happens
     * to be the current target. */
    dp_director_last_target[0] = 0;
}

/* Mark the director as paused until `realtime + cooldown`. Called
 * when the user manually picks a POV while a mode is armed.
 *
 * Cooldown purpose: prevent the director from instantly re-firing
 * and undoing the user's manual pick on the very next frame (ping-
 * pong). It is NOT meant to disable the director long enough to
 * miss multiple upcoming frags. Earlier iterations used
 * `lead * 3000` which produced 18 s for lead=6 s — by the time the
 * director resumed, the user had already sat through 2-3 upcoming
 * frag events on the wrong POV. Cap at 2 s and scale gently off
 * lead so the director can still catch an event that's within
 * roughly half a lead window of the override. */
static void dp_director_mark_manual_override(void)
{
    if (dp_director_mode() == DP_DIR_OFF)
        return;
    float lead = cl_demoplayer_mvd_director_lead_sec
        ? cl_demoplayer_mvd_director_lead_sec->value : 1.5f;
    /* lead seconds → cooldown ms. Half a lead, bounded. */
    int cd_ms = (int)(lead * 500.0f);
    if (cd_ms < DP_DIRECTOR_COOLDOWN_MIN_MS)
        cd_ms = DP_DIRECTOR_COOLDOWN_MIN_MS;
    if (cd_ms > 2000)
        cd_ms = 2000;
    dp_director_manual_pause_until_ms = cls.realtime + cd_ms;
}

static bool dp_director_is_paused(void)
{
    if (dp_director_manual_pause_until_ms == 0) return false;
    return (int)(dp_director_manual_pause_until_ms - cls.realtime) > 0;
}

/* Walk live MVD players and pick a target for the current mode.
 * Returns the raw name via `out_raw` (size MAX_MVD_NAME=16), or
 * empty string when no candidate exists. `mode` must already be a
 * current-state mode — next_frag is handled separately. */
static void dp_director_pick_target(int mode, char *out_raw,
                                    size_t out_size)
{
    if (out_raw && out_size) out_raw[0] = 0;

    char raws[MAX_CLIENTS][16];
    int n = MVD_GetPlayerList(raws, MAX_CLIENTS);
    if (n <= 0) return;

    if (mode == DP_DIR_LEADER) {
        int best_frags = INT_MIN;
        int best_idx   = -1;
        const char *cur = MVD_GetChaseTarget();
        for (int i = 0; i < n; i++) {
            int f = MVD_GetPlayerStat(raws[i], STAT_FRAGS);
            if (f > best_frags) {
                best_frags = f;
                best_idx   = i;
            }
        }
        if (best_idx < 0) return;
        /* Tie stability: if the current target is still tied for
         * top frags, prefer keeping it instead of bouncing to an
         * alphabetically-first leader. */
        if (cur && cur[0]) {
            for (int i = 0; i < n; i++) {
                if (!strcmp(raws[i], cur) &&
                    MVD_GetPlayerStat(raws[i], STAT_FRAGS) == best_frags) {
                    Q_strlcpy(out_raw, cur, out_size);
                    return;
                }
            }
        }
        Q_strlcpy(out_raw, raws[best_idx], out_size);
        return;
    }

    if (mode == DP_DIR_QUAD || mode == DP_DIR_PENTA) {
        /* Walk players, find one whose STAT_TIMER_ICON resolves
         * to an image name containing the quad / invulnerability
         * substring. Substring match covers vanilla ("p_quad",
         * "p_invulner") and common mod variants ("i_quad",
         * "pent"). */
        const char *want_any[3] = {0};
        if (mode == DP_DIR_QUAD) {
            want_any[0] = "quad";
        } else {
            want_any[0] = "invul";
            want_any[1] = "pent";
        }
        const char *cur = MVD_GetChaseTarget();
        /* Stability first: if the current target still satisfies
         * the mode, keep it. */
        if (cur && cur[0]) {
            const char *icon = MVD_GetPlayerTimerIconName(cur);
            if (icon) {
                for (int w = 0; w < 3 && want_any[w]; w++) {
                    if (Q_stristr(icon, want_any[w])) {
                        Q_strlcpy(out_raw, cur, out_size);
                        return;
                    }
                }
            }
        }
        for (int i = 0; i < n; i++) {
            const char *icon = MVD_GetPlayerTimerIconName(raws[i]);
            if (!icon) continue;
            for (int w = 0; w < 3 && want_any[w]; w++) {
                if (Q_stristr(icon, want_any[w])) {
                    Q_strlcpy(out_raw, raws[i], out_size);
                    return;
                }
            }
        }
        /* No holder — out_raw stays empty so the caller leaves
         * POV unchanged. */
        return;
    }
}

/* Director tick — called once per DP_Draw from MVD playback.
 * Resolves the intended chase target for the armed mode and
 * dispatches `chase <name>` at most once per target transition.
 * A no-op when mode=off, next_frag (Round 2 pending), or
 * manually paused. */
static void dp_director_tick(dp_mode_t player_mode)
{
    if (player_mode != DP_MODE_MVD2) {
        dp_director_last_target[0] = 0;
        return;
    }
    int m = dp_director_mode();
    if (m == DP_DIR_OFF) {
        dp_director_last_target[0] = 0;
        return;
    }
    if (dp_director_is_paused())
        return;

    char want_raw[16] = "";
    if (m == DP_DIR_NEXT_FRAG) {
        /* Round 2 backend: consult the exact-next-frag timeline
         * if it has events for this demo. Use the user's
         * `cl_demoplayer_mvd_director_lead_sec` as the pre-event
         * lead window. No heuristic fallback — if the backend
         * has no future event yet we leave the POV alone and
         * fire a one-shot "unavailable" diagnostic. */
        if (!MVD_NextFrag_Available()) {
            if (MVD_NextFrag_PopUnavailableWarning()) {
                Com_Printf("next frag: unavailable for this demo "
                           "(pre-scan found no frag events — either "
                           "the file couldn't be read or it genuinely "
                           "contains no frags).\n");
            }
            return;
        }
        float lead = cl_demoplayer_mvd_director_lead_sec
            ? cl_demoplayer_mvd_director_lead_sec->value : 1.5f;
        if (!MVD_NextFrag_Query(lead, want_raw, sizeof(want_raw), NULL)) {
            /* No event inside the lead window right now — keep
             * current POV, no churn. Event pointer naturally
             * advances as playback time progresses. */
            return;
        }
    } else {
        dp_director_pick_target(m, want_raw, sizeof(want_raw));
    }
    if (!want_raw[0]) {
        /* No candidate — do NOT force a null chase, keep current
         * POV. Per TZ: "prefer stability over churn". */
        return;
    }

    /* Don't spam chase commands when the intended target hasn't
     * changed. MVD's chase command path is idempotent for the
     * same name, but skipping the redundant send keeps our
     * last-target latch meaningful for diagnostics.
     *
     * IMPORTANT: only honour the `dp_director_last_target` cache
     * when we KNOW the current chase target (`cur != NULL`). In
     * spectator / free-camera mode (`cur == NULL`), the observer
     * is not chasing anyone — if `dp_director_last_target` still
     * reads as the intended name from a prior dispatch, we would
     * skip the chase send and POV would never return from
     * spectator. Always dispatch in that case. */
    const char *cur = MVD_GetChaseTarget();
    if (cur && !strcmp(cur, want_raw)) {
#if USE_CLIENT
        if (cl_demoplayer_nextfrag_debug &&
            cl_demoplayer_nextfrag_debug->integer &&
            strcmp(dp_director_last_target, want_raw) != 0) {
            Com_Printf("director: POV already on \"%s\" — no switch needed\n",
                       want_raw);
        }
#endif
        Q_strlcpy(dp_director_last_target, want_raw,
                  sizeof(dp_director_last_target));
        return;
    }
    /* Previously: `if (cur && !strcmp(dp_director_last_target, want_raw)) return;`
     *
     * The intent was "we already dispatched chase for this target,
     * waiting for it to take effect — don't spam". In practice it
     * also silently swallowed the case where the user manually
     * overrode POV after an earlier director dispatch. Scenario
     * from user-reported condump: director dispatches chase PURRI
     * at t=0; user presses Damiah at t=1s → live POV = Damiah,
     * dp_director_last_target still = "PURRI". At t=11.5s the
     * next PURRI event enters lead window, director wants PURRI
     * again — but the cached latch matches, so we return without
     * dispatching. POV stays stuck on Damiah through events 0, 1
     * and resumes only when we pick a different target.
     *
     * Fix: only skip when BOTH last_target matches want AND the
     * live POV also matches. The first branch above already covers
     * "POV == want_raw" (redundant / already there). If we reach
     * here, live POV differs from want_raw and we MUST re-dispatch
     * regardless of what we dispatched previously. The "don't spam
     * in-flight chase" de-dupe is handled by MVD's own idempotence
     * check, not by this cache. */

    /* Readiness gate: verify the intended target is actually in the
     * current MVD player list BEFORE dispatching `chase`. During the
     * first ~100-500 ms of playback the MVD broadcast server is
     * still initialising — the `chase` command itself may not yet
     * be registered (produces "Unknown command") and, once it is,
     * the player configstrings may not have arrived (produces
     * "No players matching '<name>' found"). Both failures are
     * silent and the director previously spammed them every frame.
     * Now we defer by NOT updating dp_director_last_target on
     * readiness failure, so the director quietly re-attempts each
     * frame until the target actually becomes resolvable. */
    {
        char player_list[MAX_CLIENTS][16];
        int n = MVD_GetPlayerList(player_list, MAX_CLIENTS);
        bool found = false;
        for (int i = 0; i < n; i++) {
            if (!strcmp(player_list[i], want_raw)) {
                found = true;
                break;
            }
        }
        if (!found) {
#if USE_CLIENT
            if (cl_demoplayer_nextfrag_debug &&
                cl_demoplayer_nextfrag_debug->integer >= 2) {
                Com_Printf("director: target \"%s\" not in player list yet (%d players) — waiting\n",
                           want_raw, n);
            }
#endif
            return;
        }
    }

#if USE_CLIENT
    if (cl_demoplayer_nextfrag_debug &&
        cl_demoplayer_nextfrag_debug->integer) {
        Com_Printf("director: switching POV \"%s\" -> \"%s\" (chase dispatched)\n",
                   cur ? cur : "(spectator)", want_raw);
    }
#endif
    MVD_SetChaseTarget(want_raw);
    Q_strlcpy(dp_director_last_target, want_raw,
              sizeof(dp_director_last_target));
}

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */

static int dp_panel_height(dp_mode_t mode)
{
    return dp_row_h*4 + dp_pad*2 + (mode==DP_MODE_MVD2 ? dp_btn_h+dp_pad : 0);
}

static int dp_panel_top(int h, int height)
{
    int yoff=cl_demoplayer_overlay_y ? Q_clip(cl_demoplayer_overlay_y->integer,0,h/2) : 0;
    return max(0,h-height-dp_pad-yoff);
}

static bool dp_strip_get_pos(int *x, int *y);

int DP_ReservedBottom(int hud_h)
{
    if (!cl_demoplayer_overlay || !cl_demoplayer_overlay->integer || dp_hidden ||
        !dp_effective_alpha_u8() || hud_h<=0) return 0;
    dp_mode_t mode=dp_detect_mode(NULL,NULL,NULL);
    if (mode==DP_MODE_NONE) return 0;
    dp_update_metrics();
    int top=dp_panel_top(hud_h,dp_panel_height(mode))-dp_pad;
    cvar_t *timers=Cvar_FindVar("cl_demo_item_timers_world");
    if (timers && (timers->integer==2 || timers->integer==3) && !dp_strip_get_pos(NULL,NULL))
        top-=dp_btn_h+6;
    return min(hud_h,hud_h-top);
}

static void dp_compute_layout(int hud_w, int hud_h, dp_mode_t mode)
{
    dp_update_metrics();

    dp_hud_w = hud_w;
    dp_hud_h = hud_h;

    /* Layout row budget.
     *
     *  .dm2   — 4 rows: transport buttons, timeline, time/status,
     *           metadata.
     *  .mvd2  — 5 rows: transport + extra MVD control row
     *           ([chase], [score], POV pill, Director pill) +
     *           timeline + time/status + metadata.
     *
     * Splitting MVD-only controls into their own row is the TZ
     * 3b product change — the transport row used to hold chase/
     * score/POV too and was getting crowded. */
    bool mvd_row_visible = (mode == DP_MODE_MVD2);
    int bar_h = dp_panel_height(mode);

    int bar_w = hud_w - dp_pad * 2;
    int bar_x = dp_pad;
    int bar_y = dp_panel_top(hud_h,bar_h);

    dp_bar_x = bar_x;
    dp_bar_y = bar_y;
    dp_bar_w = bar_w;
    dp_bar_h = bar_h;

    dp_btn_row_y = bar_y + dp_pad;

    int bx = bar_x + dp_pad;
    dp_btn_back_jump_x = bx; bx += dp_btn_w + 2;   /* <<  */
    dp_btn_back_step_x = bx; bx += dp_btn_w + 2;   /*  <  */
    dp_btn_playpause_x = bx; bx += dp_btn_w + 2;   /* || / > */
    dp_btn_fwd_step_x  = bx; bx += dp_btn_w + 2;   /*  >  */
    dp_btn_fwd_jump_x  = bx; bx += dp_btn_w + 6;   /* >>  */

    /* Stop button — ends the current playback (and the playlist
     * queue, if one is active) and hands control to the modern
     * demo browser. */
    dp_btn_stop_x = bx; bx += dp_btn_w + 6;

    /* Q2PRO-X demo-playback override pills — selector fields
     * that read "gun: <label>" / "skins: <label>" and open a
     * compact popover on click. Widths hold the longest label
     * for each ("gun: full" is short; "skins: force base" is
     * 17 chars) with a little breathing room.
     *
     * Per-pill demo-format gating:
     *   gun:    works on any demo (visual override on local POV)
     *   skins:  works on any demo (skin override)
     *   ana:    works on .mvd2 (full pre-scan) AND .dm2 (live
     *           POV-only sampling — traffic dots for the recorded
     *           player are still meaningful)
     *   trail:  works on any demo — controls particle lifetime
     *           for whatever sample stream is active
     *   items:  MVD2-ONLY — the timer cache is fed by the MVD
     *           pre-scan item-state callback; .dm2 has no source
     *           and the cache stays empty. Hide on .dm2. */
    /* Longest label is "gun: show gun" (13 chars) — "gun: hide gun"
     * is the same length. */
    dp_btn_gun_w   = dp_font_w * 14;
    dp_btn_gun_x   = bx;           bx += dp_btn_gun_w + 4;
    /* Longest label is "skins: original" — 15 chars + a glyph
     * of padding on each side. */
    dp_btn_skins_w = dp_font_w * 16;
    dp_btn_skins_x = bx;           bx += dp_btn_skins_w + 6;
    /* "ana: pickups" is 12 chars — allow 14 for breathing room. */
    dp_btn_ana_w   = dp_font_w * 14;
    dp_btn_ana_x   = bx;           bx += dp_btn_ana_w + 6;
    /* "trail: 30s" is 10 chars — allow 12 for breathing room. */
    dp_btn_trail_w = dp_font_w * 12;
    dp_btn_trail_x = bx;           bx += dp_btn_trail_w + 6;

    if (mvd_row_visible) {
        /* "items: strip" is 12 chars — allow 14 for breathing room. */
        dp_btn_items_w = dp_font_w * 14;
        dp_btn_items_x = bx;           bx += dp_btn_items_w + 6;
    } else {
        /* .dm2: timer cache has no pre-scan source — hide the items
         * pill and zero the rect so hit-tests fall through cleanly. */
        dp_btn_items_x = -1; dp_btn_items_w = 0;
    }

    /* Q2PRO-X Patch-3b: MVD-only control row. The chase/score
     * buttons plus POV + Director selector pills live here
     * instead of crowding the transport row above. Laid out
     * only while mvd_row_visible; cleared otherwise so
     * hit-tests can gate on `x >= 0`. */
    if (mvd_row_visible) {
        dp_mvd_row_y = dp_btn_row_y + dp_btn_h + dp_pad;
        int mx = bar_x + dp_pad;

        dp_btn_chase_x = mx; mx += dp_btn_w * 2 + 2;
        if (cl_demoplayer_overlay_show_score &&
            cl_demoplayer_overlay_show_score->integer) {
            dp_btn_score_x = mx; mx += dp_btn_w * 2 + 2;
        } else {
            dp_btn_score_x = -1;
        }

        /* POV pill — width holds "POV: <name>" where the longest
         * player name is 15 chars (MAX_CLIENT_NAME - 1). */
        dp_btn_pov_w = dp_font_w * 22;
        dp_btn_pov_x = mx;
        mx += dp_btn_pov_w + 6;

        /* Director pill — width holds "Director: next frag"
         * (19 chars) with a little breathing room. */
        dp_btn_director_w = dp_font_w * 22;
        dp_btn_director_x = mx;
        mx += dp_btn_director_w + 6;
    } else {
        dp_mvd_row_y      = -1;
        dp_btn_chase_x    = -1;
        dp_btn_score_x    = -1;
        dp_btn_pov_x      = -1;
        dp_btn_pov_w      = 0;
        dp_btn_director_x = -1;
        dp_btn_director_w = 0;
    }

    /* Top-row filename label. Fills the gap between the left
     * cluster and the right-side widgets (countdown / playlist /
     * browse / gear / close). Only drawn when at least a few
     * characters would fit. */
    int left_edge_after_cluster = bx;
    dp_filename_x = left_edge_after_cluster + dp_pad;
    dp_filename_y = dp_btn_row_y + (dp_btn_h - dp_font_h) / 2;
    dp_filename_w = 0;   /* populated after right-side widgets compute */

    /* Right-side widgets. Order from the right edge inwards:
     * [X] close, [gear] settings, "autohide in: Ns" countdown
     * (only when interactive is off and autohide is nonzero). */
    /* Right-side button cluster, laid out right-to-left:
     *   [X] close  -- rightmost edge
     *   [⚙] gear   -- settings menu
     *   [📖] browse -- opens the modern demo browser without
     *                  destroying current playback
     *
     * Playlist cluster (prev / list / next) appears directly
     * left of browse, ONLY when a playlist is currently active.
     * Laid out right-to-left so the visual reading order
     * matches "prev-item, open-queue, next-item" across the
     * row. */
    dp_btn_close_x  = bar_x + bar_w - dp_btn_w - dp_pad;
    dp_btn_gear_x   = dp_btn_close_x - dp_btn_w - 2;
    /* Q2PRO-X: three extra settings-launcher buttons immediately
     * to the left of the gear so all four settings surfaces read
     * as a single cluster. Right-to-left:
     *   [gear] (demo player settings)  ← existing
     *   [vfx]  (visual FX)
     *   [p&e]  (particles & effect visibility)
     *   [vis]  (visibility highlights)
     *   [browse] ... */
    dp_btn_vfx_x    = dp_btn_gear_x  - dp_btn_w - 2;
    dp_btn_pfx_x    = dp_btn_vfx_x   - dp_btn_w - 2;
    dp_btn_vis_x    = dp_btn_pfx_x   - dp_btn_w - 2;
    /* Q2PRO-X: tscale/volume labels are wider than the narrow
     * icon buttons. Allocate based on the longest reasonable
     * label so the text never bleeds into neighbours.
     *   tscale: "100.0x" / "0.05x" — budget 6 chars + 2 pad.
     *   volume: "vol 100"          — budget 7 chars + 2 pad. */
    dp_btn_tscale_w = dp_font_w * 8;
    dp_btn_volume_w = dp_font_w * 9;
    if (dp_btn_tscale_w < dp_btn_w) dp_btn_tscale_w = dp_btn_w;
    if (dp_btn_volume_w < dp_btn_w) dp_btn_volume_w = dp_btn_w;
    dp_btn_tscale_x = dp_btn_vis_x    - dp_btn_tscale_w - 2;
    /* Q2PRO-X: volume pill, mirror of tscale — sits to the left
     * of tscale so the two sliders form a small time/audio pair. */
    dp_btn_volume_x = dp_btn_tscale_x - dp_btn_volume_w - 2;
    dp_btn_browse_x = dp_btn_volume_x - dp_btn_w - 2;

    int pl_left_edge = dp_btn_browse_x;
    if (PL_IsActive()) {
        /* Boundary rule: hide next-button on the last item, hide
         * prev-button on the first item. The list pill in the
         * middle always shows so the user can still jump from the
         * chooser. The cluster stays visible (so the player
         * surface doesn't change footprint mid-playback) — only
         * the would-be-no-op button disappears. */
        int cursor = PL_Position() - 1;   /* 0-based */
        int last   = PL_Length() - 1;
        bool show_next = cursor < last;
        bool show_prev = cursor > 0;

        if (show_next) {
            dp_btn_pl_next_x = pl_left_edge - dp_btn_w - 2;
            pl_left_edge     = dp_btn_pl_next_x;
        } else {
            dp_btn_pl_next_x = -1;
        }
        dp_btn_pl_list_x = pl_left_edge - dp_btn_w - 2;
        pl_left_edge     = dp_btn_pl_list_x;
        if (show_prev) {
            dp_btn_pl_prev_x = pl_left_edge - dp_btn_w - 2;
            pl_left_edge     = dp_btn_pl_prev_x;
        } else {
            dp_btn_pl_prev_x = -1;
        }
    } else {
        dp_btn_pl_prev_x = -1;
        dp_btn_pl_list_x = -1;
        dp_btn_pl_next_x = -1;
    }

    int autohide_sec = cl_demoplayer_overlay_autohide_sec
        ? cl_demoplayer_overlay_autohide_sec->integer : 0;
    if (autohide_sec > 0) {
        /* Roomy enough for "autohide in: 99s". */
        dp_countdown_w = dp_font_w * 18;
        dp_countdown_h = dp_btn_h;
        dp_countdown_x = pl_left_edge - dp_countdown_w - 4;
        dp_countdown_y = dp_btn_row_y;
    } else {
        dp_countdown_w = 0;
    }

    /* Filename label width = gap between the left cluster and
     * the leftmost right-side widget (countdown if present,
     * otherwise the playlist cluster / browse). */
    int right_edge = (dp_countdown_w > 0) ? dp_countdown_x
                                          : pl_left_edge;
    dp_filename_w = right_edge - dp_filename_x - dp_pad;
    if (dp_filename_w < dp_font_w * 6) dp_filename_w = 0;

    /* Timeline row, full width. Starts below whichever row is
     * the bottom of the button cluster — the MVD control row
     * when visible, otherwise the transport row directly. */
    dp_tl_x = bar_x + dp_pad;
    dp_tl_y = mvd_row_visible
        ? dp_mvd_row_y + dp_btn_h + dp_pad
        : dp_btn_row_y + dp_btn_h + dp_pad;
    dp_tl_w = bar_w - dp_pad * 2;
    dp_tl_h = (int)(DP_BASE_BAR_H * dp_get_scale() + 0.5f);
}

/* ------------------------------------------------------------------ */
/* Draw                                                                */
/* ------------------------------------------------------------------ */

static void dp_draw_button(int x, int y, int w, int h, const char *label,
                           bool hover, uint32_t a8, int font_pic)
{
    uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 80, 120, a8))
                        : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(30, 40,  60, a8));
    R_DrawFill32(x, y, w, h, bg);
    R_DrawFill32(x, y + h - 1, w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 160, a8)));
    int label_len = (int)strlen(label);
    int text_w = label_len * dp_font_w;
    int tx = x + (w - text_w) / 2;
    int ty = y + (h - dp_font_h) / 2;
    dp_draw_text(tx, ty, w, label,
                 hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                       : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                 font_pic);
}

/* Unified player draw — full 4-row chrome (buttons, timeline,
 * time/status, metadata) plus the autohide countdown when
 * applicable. Rendered both in passive and interactive-cursor
 * modes; the only difference is whether clicks route through
 * DP_KeyEvent (interactive) or through DP_HudHandleClick when
 * cursor is free (non-interactive). */
static void dp_draw_player(float progress, bool paused, int frame,
                           dp_mode_t mode, uint32_t a8, int font_pic)
{
    int hx, hy;
    dp_get_hud_mouse(&hx, &hy);

    /* Background + border. */
    R_DrawFill32(dp_bar_x, dp_bar_y, dp_bar_w, dp_bar_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(10, 14, 20, a8)));
    R_DrawFill32(dp_bar_x, dp_bar_y, dp_bar_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 160, a8)));
    R_DrawFill32(dp_bar_x, dp_bar_y + dp_bar_h - 1, dp_bar_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 160, a8)));
    R_DrawFill32(dp_bar_x, dp_bar_y, 1, dp_bar_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 160, a8)));
    R_DrawFill32(dp_bar_x + dp_bar_w - 1, dp_bar_y, 1, dp_bar_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 160, a8)));

    /* Transport buttons. */
    struct btn { int x; int w; const char *label; };
    struct btn btns[] = {
        { dp_btn_back_jump_x, dp_btn_w, "<<" },
        { dp_btn_back_step_x, dp_btn_w, "<"  },
        { dp_btn_playpause_x, dp_btn_w, paused ? ">" : "||" },
        { dp_btn_fwd_step_x,  dp_btn_w, ">"  },
        { dp_btn_fwd_jump_x,  dp_btn_w, ">>" },
    };
    for (unsigned i = 0; i < sizeof(btns) / sizeof(btns[0]); i++) {
        bool hover = dp_point_in(hx, hy, btns[i].x, dp_btn_row_y,
                                 btns[i].w, dp_btn_h);
        dp_draw_button(btns[i].x, dp_btn_row_y, btns[i].w, dp_btn_h,
                       btns[i].label, hover, a8, font_pic);
    }

    /* Stop button — ends playback and switches to the browser.
     * Reddish tint so it reads as a terminate action distinct
     * from the transport controls. Drawn as a filled square
     * glyph made from three stacked rows that the Quake font
     * can render without extra glyph assets. */
    {
        bool hover = dp_point_in(hx, hy, dp_btn_stop_x, dp_btn_row_y,
                                 dp_btn_w, dp_btn_h);
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(150, 70, 70, a8))
                            : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(80,  35, 35, a8));
        R_DrawFill32(dp_btn_stop_x, dp_btn_row_y,
                     dp_btn_w, dp_btn_h, bg);
        int g = dp_max_i(1, dp_font_h / 3);
        int sq = dp_font_h;
        int sx = dp_btn_stop_x + (dp_btn_w - sq) / 2;
        int sy = dp_btn_row_y + (dp_btn_h - sq) / 2;
        R_DrawFill32(sx, sy, sq, sq,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 240, 240, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(230, 210, 210, 255)));
        (void)g;
    }

    /* Q2PRO-X Patch-3b MVD control row. Separate horizontal row
     * below the transport buttons, hosting chase / score / POV
     * selector / Director selector. Only present while MVD
     * playback is active — layout zeroes the rects in all other
     * modes. */
    if (mode == DP_MODE_MVD2 && dp_mvd_row_y >= 0) {
        if (dp_btn_chase_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_chase_x, dp_mvd_row_y,
                                     dp_btn_w * 2, dp_btn_h);
            dp_draw_button(dp_btn_chase_x, dp_mvd_row_y,
                           dp_btn_w * 2, dp_btn_h,
                           "chase", hover, a8, font_pic);
        }
        if (dp_btn_score_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_score_x, dp_mvd_row_y,
                                     dp_btn_w * 2, dp_btn_h);
            dp_draw_button(dp_btn_score_x, dp_mvd_row_y,
                           dp_btn_w * 2, dp_btn_h,
                           "score", hover, a8, font_pic);
        }
        /* POV pill — shows the current chase target and opens
         * the player-list popover on click. */
        if (dp_btn_pov_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_pov_x, dp_mvd_row_y,
                                     dp_btn_pov_w, dp_btn_h);
            uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8))
                                : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8));
            R_DrawFill32(dp_btn_pov_x, dp_mvd_row_y,
                         dp_btn_pov_w, dp_btn_h, bg);
            /* Sanitise the authoritative raw name to a
             * printable display label the font can render.
             * Raw bytes stay untouched in the MVD layer and are
             * still used for chase-switching. */
            const char *cur_raw = MVD_GetChaseTarget();
            char cur_disp[64];
            cur_disp[0] = 0;
            if (cur_raw && cur_raw[0]) {
                DI_MakeDisplayLabel(cur_disp, sizeof(cur_disp),
                                    cur_raw);
            }
            char buf[128];
            Q_snprintf(buf, sizeof(buf), "POV: %s",
                       cur_disp[0] ? cur_disp : "(none)");
            int tx = dp_btn_pov_x + dp_font_w;
            int ty = dp_mvd_row_y + (dp_btn_h - dp_font_h) / 2;
            dp_draw_text(tx, ty, dp_btn_pov_w - dp_font_w * 2,
                         buf,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                         font_pic);
        }
        /* Director pill — selects an MVD-only follow mode
         * (off / next frag / quad / penta / leader). Shares the
         * visual family with POV so both read as selector fields
         * in one row. Implementation below. */
        if (dp_btn_director_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_director_x, dp_mvd_row_y,
                                     dp_btn_director_w, dp_btn_h);
            /* Green tint when an active mode is armed, neutral
             * when off — gives a quick "director is running"
             * read from across the screen. */
            int mode_id = dp_director_mode();
            bool armed = (mode_id != 0);
            uint32_t bg = armed
                ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8))
                         : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45,  75, 55, a8)))
                : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8))
                         : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55,  70, a8)));
            R_DrawFill32(dp_btn_director_x, dp_mvd_row_y,
                         dp_btn_director_w, dp_btn_h, bg);
            char buf[96];
            Q_snprintf(buf, sizeof(buf), "Director: %s",
                       dp_director_mode_label(mode_id));
            int tx = dp_btn_director_x + dp_font_w;
            int ty = dp_mvd_row_y + (dp_btn_h - dp_font_h) / 2;
            dp_draw_text(tx, ty,
                         dp_btn_director_w - dp_font_w * 2, buf,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                         font_pic);
        }
        /* Q2PRO-X: POV gun diagnostics label — used to live in the
         * bottom status line, but "gun: unavailable in this MVD"
         * didn't always fit alongside long filenames. Rendered
         * here as plain text right after the Director pill, which
         * naturally has the horizontal slack for the longer
         * labels. Colour-coded per state: fallback = amber
         * (honest "degraded path"), unavailable = red, visible =
         * soft green, hidden by settings = neutral, warm-up = dim. */
        {
            int next_tx = dp_btn_director_x >= 0
                ? dp_btn_director_x + dp_btn_director_w + dp_pad
                : -1;
            int ty = dp_mvd_row_y + (dp_btn_h - dp_font_h) / 2;

            /* Q2PRO-X: next-frag countdown pill. Shows "next frag
             * in 5.6s (Damiah)" so the user can anticipate the
             * upcoming kill. Rendered BEFORE the gun label so the
             * gun label sits to the right of it when both are
             * visible. Only active when the director is armed in
             * `next frag` mode AND the scan produced events.
             *
             * ASCII-only glyphs — Q2's font is custom 8-bit, so
             * UTF-8 arrows / unicode render as garbage tiles. */
            if (next_tx >= 0 && mode == DP_MODE_MVD2 &&
                dp_director_mode() == DP_DIR_NEXT_FRAG &&
                MVD_NextFrag_Available()) {
                float lead = cl_demoplayer_mvd_director_lead_sec
                    ? cl_demoplayer_mvd_director_lead_sec->value : 3.0f;
                char target[16] = "";
                float secs = MVD_NextFrag_PeekNextSwitch(lead, target,
                                                        sizeof(target));
                if (secs < FLT_MAX && target[0]) {
                    char buf[64];
                    if (secs <= 0.0f) {
                        Q_snprintf(buf, sizeof(buf), "frag now: %s", target);
                    } else {
                        Q_snprintf(buf, sizeof(buf), "next frag in %.1fs: %s",
                                   secs, target);
                    }
                    /* Amber when imminent (≤ lead — director's
                     * POV switch is firing right now), neutral when
                     * within ~2x lead, dim when far in the future. */
                    uint32_t col =
                        secs <= 0.0f      ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, dp_color(255, 220, 120, 255)) :
                        secs <= lead      ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, dp_color(220, 200, 140, 255)) :
                                            MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(170, 180, 200, 255));
                    int pill_w = (int)strlen(buf) * dp_font_w + dp_font_w;
                    int max_pill_w = dp_bar_x + dp_bar_w - dp_pad - next_tx;
                    if (pill_w > max_pill_w) pill_w = max_pill_w;
                    if (pill_w > 0) {
                        dp_draw_text(next_tx, ty, pill_w, buf, col, font_pic);
                        next_tx += pill_w + dp_pad;
                    }
                }
            }

            dp_mvd_gun_status_t gs = dp_get_mvd_gun_status(mode);
            const char *gl = dp_mvd_gun_status_label(gs);
            if (gl && next_tx >= 0) {
                char buf[64];
                Q_snprintf(buf, sizeof(buf), "gun: %s", gl);
                uint32_t col;
                switch (gs) {
                case DP_MVD_GUN_VISIBLE:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, dp_color(150, 230, 160, 255)); break;
                case DP_MVD_GUN_FALLBACK:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_WARNING, dp_color(240, 200, 120, 255)); break;
                case DP_MVD_GUN_HIDDEN_BY_SETTINGS:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(200, 210, 230, 255)); break;
                case DP_MVD_GUN_UNAVAILABLE:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_ERROR, dp_color(240, 140, 140, 255)); break;
                case DP_MVD_GUN_WARMUP:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(160, 170, 200, 255)); break;
                default:
                    col = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(200, 210, 230, 255)); break;
                }
                /* Max width = from here to the right-side cluster
                 * (filename + close/gear area starts at
                 * dp_btn_close_x). Leaves room without ellipsis
                 * for all five label strings. */
                int max_w = dp_bar_x + dp_bar_w - dp_pad - next_tx;
                if (max_w > 0)
                    dp_draw_text(next_tx, ty, max_w, buf, col, font_pic);
            }
        }
    }

    /* Q2PRO-X Patch-3a POV chooser popover — compact vertical
     * list above the player, same shape as the playlist
     * chooser. Only appears while MVD is playing and the pill
     * has been clicked. Rows carry both the raw authoritative
     * MVD name (used for `MVD_SetChaseTarget` on click and for
     * matching the current target) and a sanitised display
     * label built via `DI_MakeDisplayLabel` so the font doesn't
     * have to render non-ASCII skin-name bytes. */
    if (mode == DP_MODE_MVD2 && dp_pov_chooser_open &&
        dp_btn_pov_x >= 0) {
        dp_pov_row_t rows[MAX_CLIENTS];
        int n = dp_build_pov_rows(rows, MAX_CLIENTS);

        int visible_rows = dp_pov_visible_count(n);
        dp_pov_total_rows = n;
        dp_pov_visible_rows = visible_rows;
        dp_pov_clamp_scroll(n, visible_rows);
        int panel_rows = max(1, visible_rows); /* render empty-state row */
        int row_h = dp_row_h;
        int width = dp_font_w * 40;    /* wider — escaped labels grow */
        int height = row_h * panel_rows + dp_pad * 2;
        int x = dp_btn_pov_x + dp_btn_pov_w - width;
        if (x < dp_bar_x + dp_pad) x = dp_bar_x + dp_pad;
        /* Popover opens ABOVE the MVD row (which lives below the
         * transport buttons) — same visual anchor as before, just
         * following the pill's new row. */
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_pov_chooser_x = x;
        dp_pov_chooser_y = y;
        dp_pov_chooser_w = width;
        dp_pov_chooser_h = height;

        R_DrawFill32(x, y, width, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        /* Current-target match is done on the RAW name so
         * different raw names that sanitise to the same
         * display form still highlight correctly. */
        const char *cur_raw = MVD_GetChaseTarget();

        if (n == 0) {
            dp_pov_scroll_track_w = dp_pov_scroll_track_h = 0;
            dp_pov_scroll_thumb_h = 0;
            int ry = y + dp_pad;
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2,
                         "(no players available)",
                         MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(160, 170, 190, 255)), font_pic);
        } else {
            int text_right_pad = n > visible_rows
                               ? DP_POV_SCROLLBAR_W + 3 : 0;
            for (int i = 0; i < visible_rows; i++) {
                int row_index = dp_pov_scroll + i;
                int ry = y + dp_pad + i * row_h;
                bool is_current = cur_raw &&
                    !Q_stricmp(cur_raw, rows[row_index].raw);
                bool hover = dp_point_in(hx, hy,
                                         x + 2, ry,
                                         width - 4 - text_right_pad, row_h);
                if (is_current) {
                    R_DrawFill32(x + 2, ry,
                                 width - 4 - text_right_pad, row_h,
                                 MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8)));
                } else if (hover) {
                    R_DrawFill32(x + 2, ry,
                                 width - 4 - text_right_pad, row_h,
                                 MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 80, a8)));
                }
                dp_draw_text(x + dp_pad,
                             ry + (row_h - dp_font_h) / 2,
                             width - dp_pad * 2 - text_right_pad,
                             rows[row_index].display,
                             is_current
                                 ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                 : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                             font_pic);
            }

            if (n > visible_rows) {
                int track_x = x + width - DP_POV_SCROLLBAR_W - 2;
                int track_y = y + dp_pad;
                int track_h = visible_rows * row_h;
                int thumb_h = max(8, track_h * visible_rows / n);
                int max_scroll = n - visible_rows;
                int thumb_y = track_y;
                if (max_scroll > 0)
                    thumb_y += (track_h - thumb_h) * dp_pov_scroll / max_scroll;

                dp_pov_scroll_track_x = track_x;
                dp_pov_scroll_track_y = track_y;
                dp_pov_scroll_track_w = DP_POV_SCROLLBAR_W;
                dp_pov_scroll_track_h = track_h;
                dp_pov_scroll_thumb_y = thumb_y;
                dp_pov_scroll_thumb_h = thumb_h;

                R_DrawFill32(track_x, track_y,
                             DP_POV_SCROLLBAR_W, track_h,
                             MenuColors_Get(MENU_COLOR_WINDOW_HEADER, dp_color(24, 28, 42, a8)));
                bool thumb_hover = dp_point_in(hx, hy,
                                               track_x, thumb_y,
                                               DP_POV_SCROLLBAR_W, thumb_h);
                R_DrawFill32(track_x + 1, thumb_y,
                             DP_POV_SCROLLBAR_W - 2, thumb_h,
                             thumb_hover
                                 ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, dp_color(80, 80, 120, a8))
                                 : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, dp_color(50, 50, 80, a8)));
            } else {
                dp_pov_scroll_track_w = dp_pov_scroll_track_h = 0;
                dp_pov_scroll_thumb_h = 0;
            }
        }
    }

    /* Q2PRO-X Patch-3b Director popover. Fixed 5-row list of
     * modes. Shares the POV popover's visual family (dark panel
     * with a light frame, row hover highlight, current-mode
     * accent) — the two pills are a matching pair in the MVD
     * row below the transport buttons. */
    if (mode == DP_MODE_MVD2 && dp_director_chooser_open &&
        dp_btn_director_x >= 0) {
        int row_h  = dp_row_h;
        int width  = dp_font_w * 26;
        int height = row_h * DP_DIR_COUNT + dp_pad * 2;
        int x = dp_btn_director_x + dp_btn_director_w - width;
        if (x < dp_bar_x + dp_pad) x = dp_bar_x + dp_pad;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_director_chooser_x = x;
        dp_director_chooser_y = y;
        dp_director_chooser_w = width;
        dp_director_chooser_h = height;

        R_DrawFill32(x, y, width, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        int cur = dp_director_mode();
        for (int i = 0; i < DP_DIR_COUNT; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry,
                                        width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur
                    ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 60,  95, a8))
                    : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, dp_color(20, 28,  40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);

            char line[64];
            /* Patch-3b Round-2: next_frag is a real backend now.
             * Show `(unavailable)` only when the current demo's
             * timeline is empty — that's the honest failure mode
             * for a first-playthrough demo where we haven't yet
             * observed any frag events. Resolves itself once the
             * demo has played through once. */
            if (i == DP_DIR_NEXT_FRAG && !MVD_NextFrag_Available())
                Q_snprintf(line, sizeof(line), " %s (unavailable)",
                           dp_director_mode_label(i));
            else
                Q_snprintf(line, sizeof(line), " %s",
                           dp_director_mode_label(i));
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Q2PRO-X: gun override popover — two honest rows. */
    if (dp_gun_chooser_open && dp_btn_gun_x >= 0) {
        int row_h  = dp_row_h;
        int width  = dp_font_w * 16;
        int height = row_h * 2 + dp_pad * 2;
        int x = dp_btn_gun_x;
        if (x + width > dp_bar_x + dp_bar_w - dp_pad)
            x = dp_bar_x + dp_bar_w - dp_pad - width;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_gun_chooser_x = x;
        dp_gun_chooser_y = y;
        dp_gun_chooser_w = width;
        dp_gun_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        int cur = cl_demoplayer_gun ? cl_demoplayer_gun->integer : 0;
        for (int i = 0; i < 2; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry, width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(40, 60, 95, a8))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(20, 28, 40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);
            char line[32];
            Q_snprintf(line, sizeof(line), " %s", dp_gun_label(i));
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Q2PRO-X: skins override popover — two honest rows. */
    if (dp_skins_chooser_open && dp_btn_skins_x >= 0) {
        int row_h  = dp_row_h;
        int width  = dp_font_w * 18;
        int height = row_h * 2 + dp_pad * 2;
        int x = dp_btn_skins_x;
        if (x + width > dp_bar_x + dp_bar_w - dp_pad)
            x = dp_bar_x + dp_bar_w - dp_pad - width;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_skins_chooser_x = x;
        dp_skins_chooser_y = y;
        dp_skins_chooser_w = width;
        dp_skins_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        int cur = cl_demoplayer_noskins ? cl_demoplayer_noskins->integer : 0;
        for (int i = 0; i < 2; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry, width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(40, 60, 95, a8))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(20, 28, 40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);
            char line[32];
            Q_snprintf(line, sizeof(line), " %s", dp_skins_label(i));
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Q2PRO-X demo analytics popover — 6 rows:
     *   off, traffic, frags, pickups, all, settings...
     * First five set cl_demo_analytics_mode; last pushes the
     * full q2prox_demoanalytics settings menu. */
    if (dp_ana_chooser_open && dp_btn_ana_x >= 0) {
        static const char *labels[6] = {
            "off", "traffic", "frags", "pickups", "all", "settings..."
        };
        int row_h  = dp_row_h;
        int width  = dp_font_w * 16;
        int height = row_h * 6 + dp_pad * 2;
        int x = dp_btn_ana_x;
        if (x + width > dp_bar_x + dp_bar_w - dp_pad)
            x = dp_bar_x + dp_bar_w - dp_pad - width;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_ana_chooser_x = x;
        dp_ana_chooser_y = y;
        dp_ana_chooser_w = width;
        dp_ana_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        int cur = DA_Mode();
        for (int i = 0; i < 6; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i < 5 && i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry, width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(40, 60, 95, a8))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(20, 28, 40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);
            char line[32];
            Q_snprintf(line, sizeof(line), " %s", labels[i]);
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Q2PRO-X demo analytics trail popover — 6 rows:
     *   off, 3s, 5s, 10s, 30s, settings...
     * First five set cl_demo_analytics_world_lifetime_sec; last
     * pushes the q2prox_demoanalytics settings menu. */
    if (dp_trail_chooser_open && dp_btn_trail_x >= 0) {
        static const float ladder[5] = { 0.0f, 3.0f, 5.0f, 10.0f, 30.0f };
        static const char *labels[6] = {
            "off", "3 sec", "5 sec", "10 sec", "30 sec", "settings..."
        };
        int row_h  = dp_row_h;
        int width  = dp_font_w * 14;
        int height = row_h * 6 + dp_pad * 2;
        int x = dp_btn_trail_x;
        if (x + width > dp_bar_x + dp_bar_w - dp_pad)
            x = dp_bar_x + dp_bar_w - dp_pad - width;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_trail_chooser_x = x;
        dp_trail_chooser_y = y;
        dp_trail_chooser_w = width;
        dp_trail_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        cvar_t *trail_cvar = Cvar_FindVar("cl_demo_analytics_world_lifetime_sec");
        float tv = trail_cvar ? trail_cvar->value : 0.0f;
        int cur = -1;
        for (int i = 0; i < 5; i++)
            if (fabsf(tv - ladder[i]) < 0.05f) { cur = i; break; }

        for (int i = 0; i < 6; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i < 5 && i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry, width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(40, 60, 95, a8))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(20, 28, 40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);
            char line[32];
            Q_snprintf(line, sizeof(line), " %s", labels[i]);
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Items timer popover — 5 rows: off/world/strip/both/settings... */
    if (dp_items_chooser_open && dp_btn_items_x >= 0) {
        static const char *labels[5] = {
            "off", "world ghosts", "strip", "both", "settings..."
        };
        int row_h  = dp_row_h;
        int width  = dp_font_w * 16;
        int height = row_h * 5 + dp_pad * 2;
        int x = dp_btn_items_x;
        if (x + width > dp_bar_x + dp_bar_w - dp_pad)
            x = dp_bar_x + dp_bar_w - dp_pad - width;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_items_chooser_x = x;
        dp_items_chooser_y = y;
        dp_items_chooser_w = width;
        dp_items_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        cvar_t *iv = Cvar_FindVar("cl_demo_item_timers_world");
        int cur = iv ? iv->integer : 0;
        for (int i = 0; i < 5; i++) {
            int ry = y + dp_pad + i * row_h;
            bool is_cur   = (i < 4 && i == cur);
            bool is_hover = dp_point_in(hx, hy, x, ry, width, row_h);
            uint32_t rbg = is_hover
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8))
                : (is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(40, 60, 95, a8))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(20, 28, 40, a8)));
            R_DrawFill32(x + 1, ry, width - 2, row_h, rbg);
            char line[32];
            Q_snprintf(line, sizeof(line), " %s", labels[i]);
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2, line,
                         is_cur ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Item strip moved to dp_draw_item_strip(), called from DP_Draw
     * BEFORE the dp_hidden early-return so the strip keeps rendering
     * when the demo player UI chrome is autohidden (mode 2 = strip
     * only would otherwise disappear with the overlay). */

    /* Q2PRO-X: timescale slider popover. One compact panel with
     * a horizontal log-scale slider (0.01x .. 100x), a live value
     * readout, and a reset-to-1x pill. Drag on the slider track
     * / thumb updates timescale live; DP_MouseEvent extends the
     * drag while Mouse1 is held. */
    if (dp_tscale_chooser_open && dp_btn_tscale_x >= 0) {
        int width  = dp_font_w * 30;
        int height = dp_row_h * 3 + dp_pad * 2;
        int x = dp_btn_tscale_x + dp_btn_tscale_w - width;
        if (x < dp_bar_x + dp_pad) x = dp_bar_x + dp_pad;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_tscale_chooser_x = x;
        dp_tscale_chooser_y = y;
        dp_tscale_chooser_w = width;
        dp_tscale_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        float ts = dp_tscale_read();

        /* Header line — readable value + range hint. */
        char hdr[48];
        if      (ts >= 10.0f)  Q_snprintf(hdr, sizeof(hdr), "timescale: %.1fx", ts);
        else if (ts >= 1.0f)   Q_snprintf(hdr, sizeof(hdr), "timescale: %.2fx", ts);
        else                    Q_snprintf(hdr, sizeof(hdr), "timescale: %.2fx", ts);
        dp_draw_text(x + dp_pad,
                     y + dp_pad + (dp_row_h - dp_font_h) / 2,
                     width - dp_pad * 2, hdr,
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(230, 240, 255, 255)), font_pic);

        /* Slider track. */
        int track_y = y + dp_pad + dp_row_h + dp_font_h / 2;
        int track_h = dp_max_i(4, dp_font_h / 2);
        int track_x = x + dp_pad;
        int track_w = width - dp_pad * 2 - dp_font_w * 6;   /* leave room for [reset] */
        R_DrawFill32(track_x, track_y, track_w, track_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(30, 40, 60, a8)));
        /* Center tick at the default (fraction 0.5 in log scale). */
        int mid_x = track_x + track_w / 2;
        R_DrawFill32(mid_x, track_y - 2, 1, track_h + 4,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 150, a8)));

        /* Thumb. */
        float frac = dp_tscale_to_fraction(ts);
        int thumb_w = dp_max_i(6, dp_font_w);
        int thumb_x = track_x + (int)(frac * (track_w - thumb_w));
        int thumb_y = track_y - track_h;
        int thumb_h = track_h * 3;
        bool thumb_hover = dp_point_in(hx, hy, track_x, thumb_y,
                                       track_w, thumb_h);
        R_DrawFill32(thumb_x, thumb_y, thumb_w, thumb_h,
                     (dp_tscale_dragging || thumb_hover)
                         ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, dp_color(200, 220, 255, 255))
                         : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(140, 170, 210, 255)));

        /* Reset button — pill to the right of the track. */
        int rst_w = dp_font_w * 5;
        int rst_x = x + width - dp_pad - rst_w;
        int rst_y = y + dp_pad + dp_row_h + 2;
        int rst_h = dp_row_h - 4;
        bool rst_hover = dp_point_in(hx, hy, rst_x, rst_y, rst_w, rst_h);
        R_DrawFill32(rst_x, rst_y, rst_w, rst_h,
                     rst_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(90, 90, 50, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, dp_color(50, 50, 30, a8)));
        dp_draw_text(rst_x + (rst_w - dp_font_w * 3) / 2,
                     rst_y + (rst_h - dp_font_h) / 2,
                     rst_w, "1.0x",
                     rst_hover ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, dp_color(255, 245, 200, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(220, 215, 180, 255)),
                     font_pic);

        /* Hint line — tiny "click/drag to change, button = reset". */
        dp_draw_text(x + dp_pad,
                     y + dp_pad + dp_row_h * 2 + (dp_row_h - dp_font_h) / 2 - 2,
                     width - dp_pad * 2,
                     "drag slider  0.01x .. 100x",
                     MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(150, 170, 200, 255)), font_pic);
    }

    /* Q2PRO-X: volume slider popover — same layout as tscale,
     * linear 0..1. Drives `cl_demoplayer_volume`; the mixer
     * picks it up via `S_SetVolumeOverride` when a demo is
     * playing. `s_volume` cvar is untouched. */
    if (dp_volume_chooser_open && dp_btn_volume_x >= 0) {
        int width  = dp_font_w * 30;
        int height = dp_row_h * 3 + dp_pad * 2;
        int x = dp_btn_volume_x + dp_btn_volume_w - width;
        if (x < dp_bar_x + dp_pad) x = dp_bar_x + dp_pad;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_volume_chooser_x = x;
        dp_volume_chooser_y = y;
        dp_volume_chooser_w = width;
        dp_volume_chooser_h = height;

        R_DrawFill32(x, y, width, height, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,               MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,              MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,  MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        float vol = dp_volume_read();

        /* Header line — readable value as percent. */
        char hdr[48];
        Q_snprintf(hdr, sizeof(hdr), "demo volume: %d%%",
                   (int)(vol * 100.0f + 0.5f));
        dp_draw_text(x + dp_pad,
                     y + dp_pad + (dp_row_h - dp_font_h) / 2,
                     width - dp_pad * 2, hdr,
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(230, 240, 255, 255)), font_pic);

        /* Slider track. */
        int track_y = y + dp_pad + dp_row_h + dp_font_h / 2;
        int track_h = dp_max_i(4, dp_font_h / 2);
        int track_x = x + dp_pad;
        int track_w = width - dp_pad * 2 - dp_font_w * 6;   /* leave room for [reset] */
        R_DrawFill32(track_x, track_y, track_w, track_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(30, 40, 60, a8)));
        /* Default-tick at 0.7 so the user can snap their ear to
         * the engine's baseline level. */
        int def_x = track_x + (int)(DP_VOLUME_DEF * track_w);
        R_DrawFill32(def_x, track_y - 2, 1, track_h + 4,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(80, 110, 150, a8)));

        /* Thumb. */
        float frac = dp_volume_to_fraction(vol);
        int thumb_w = dp_max_i(6, dp_font_w);
        int thumb_x = track_x + (int)(frac * (track_w - thumb_w));
        int thumb_y = track_y - track_h;
        int thumb_h = track_h * 3;
        bool thumb_hover = dp_point_in(hx, hy, track_x, thumb_y,
                                       track_w, thumb_h);
        R_DrawFill32(thumb_x, thumb_y, thumb_w, thumb_h,
                     (dp_volume_dragging || thumb_hover)
                         ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, dp_color(200, 220, 255, 255))
                         : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(140, 170, 210, 255)));

        /* Reset button — pill to the right of the track. */
        int rst_w = dp_font_w * 5;
        int rst_x = x + width - dp_pad - rst_w;
        int rst_y = y + dp_pad + dp_row_h + 2;
        int rst_h = dp_row_h - 4;
        bool rst_hover = dp_point_in(hx, hy, rst_x, rst_y, rst_w, rst_h);
        R_DrawFill32(rst_x, rst_y, rst_w, rst_h,
                     rst_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(90, 90, 50, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, dp_color(50, 50, 30, a8)));
        dp_draw_text(rst_x + (rst_w - dp_font_w * 3) / 2,
                     rst_y + (rst_h - dp_font_h) / 2,
                     rst_w, "70%",
                     rst_hover ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, dp_color(255, 245, 200, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(220, 215, 180, 255)),
                     font_pic);

        dp_draw_text(x + dp_pad,
                     y + dp_pad + dp_row_h * 2 + (dp_row_h - dp_font_h) / 2 - 2,
                     width - dp_pad * 2,
                     "drag slider  0% .. 100%  (demo only)",
                     MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(150, 170, 200, 255)), font_pic);
    }

    /* Q2PRO-X 2026-04-28 demo metadata v2 follow-up: the
     * top-row filename label was removed.  The status row
     * below already carries map / type / mod / date metadata
     * which is the meaningful context for "what am I
     * watching?"; the filename itself is redundant (the user
     * just chose this demo) and only ever fit as a truncated
     * `purri-202...` slug.  Keep `dp_filename_x / _y / _w`
     * computed in the layout pass so subsequent widgets keep
     * their geometry, but skip the actual draw. */

    /* Autohide countdown — "autohide in: Ns" immediately to the
     * left of the gear. Only drawn in passive (non-interactive)
     * mode when autohide is nonzero. */
    if (dp_countdown_w > 0) {
        int autohide_sec = cl_demoplayer_overlay_autohide_sec
            ? cl_demoplayer_overlay_autohide_sec->integer : 0;
        unsigned elapsed_ms = Sys_Milliseconds() - dp_visible_since_ms;
        int remaining = autohide_sec - (int)(elapsed_ms / 1000);
        if (remaining < 0) remaining = 0;
        char buf[32];
        Q_snprintf(buf, sizeof(buf), "autohide in: %ds", remaining);
        int tx = dp_countdown_x;
        int ty = dp_countdown_y + (dp_countdown_h - dp_font_h) / 2;
        uint32_t col = remaining <= 1
            ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, dp_color(255, 190, 120, 255))
            : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(180, 200, 230, 255));
        dp_draw_text(tx, ty, dp_countdown_w, buf, col, font_pic);
    }

    /* Q2PRO-X Patch-2 playlist cluster — only rendered when a
     * queue is loaded. Prev and next render only when the
     * cursor isn't already at the corresponding boundary; the
     * list pill always renders while the queue is active. */
    if (PL_IsActive()) {
        if (dp_btn_pl_prev_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_pl_prev_x, dp_btn_row_y,
                                     dp_btn_w, dp_btn_h);
            dp_draw_button(dp_btn_pl_prev_x, dp_btn_row_y,
                           dp_btn_w, dp_btn_h, "|<", hover, a8, font_pic);
        }
        if (dp_btn_pl_next_x >= 0) {
            bool hover = dp_point_in(hx, hy, dp_btn_pl_next_x, dp_btn_row_y,
                                     dp_btn_w, dp_btn_h);
            dp_draw_button(dp_btn_pl_next_x, dp_btn_row_y,
                           dp_btn_w, dp_btn_h, ">|", hover, a8, font_pic);
        }
        /* List pill with position/length text. */
        {
            bool hover = dp_point_in(hx, hy, dp_btn_pl_list_x, dp_btn_row_y,
                                     dp_btn_w, dp_btn_h);
            uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 70, 100, a8))
                                : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 50, 75, a8));
            R_DrawFill32(dp_btn_pl_list_x, dp_btn_row_y,
                         dp_btn_w, dp_btn_h, bg);
            char buf[16];
            Q_snprintf(buf, sizeof(buf), "%d/%d",
                       PL_Position(), PL_Length());
            int tw = (int)strlen(buf) * dp_font_w;
            int tx = dp_btn_pl_list_x + (dp_btn_w - tw) / 2;
            int ty = dp_btn_row_y + (dp_btn_h - dp_font_h) / 2;
            dp_draw_text(tx, ty, dp_btn_w, buf,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                         font_pic);
        }
    }

    /* Playlist chooser popover — drawn last (on top of other
     * chrome) when open, compact vertical list of queue items
     * with the current row highlighted. Click-to-jump behaviour
     * is handled in DP_KeyEvent below. */
    if (PL_IsActive() && dp_pl_chooser_open) {
        int total = PL_Length();
        int max_visible = 10;
        int visible = total < max_visible ? total : max_visible;
        int row_h = dp_row_h;
        int width = dp_font_w * 40;
        int height = row_h * visible + dp_pad * 2;
        int x = dp_btn_pl_list_x + dp_btn_w - width;
        if (x < dp_bar_x + dp_pad)
            x = dp_bar_x + dp_pad;
        int y = dp_bar_y - height - 2;
        if (y < dp_pad) y = dp_pad;
        dp_pl_chooser_x = x;
        dp_pl_chooser_y = y;
        dp_pl_chooser_w = width;
        dp_pl_chooser_h = height;

        /* Background + border. */
        R_DrawFill32(x, y, width, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_PANEL, dp_color(14, 18, 28, a8)));
        R_DrawFill32(x, y, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y + height - 1, width, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        R_DrawFill32(x + width - 1, y, 1, height,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, dp_color(110, 140, 190, a8)));
        dp_draw_popup_close(x, y, width, hx, hy, a8, font_pic);

        int cursor = PL_Position() - 1;
        /* Window over the queue so the current item is centred
         * when possible. */
        int first = cursor - visible / 2;
        if (first + visible > total) first = total - visible;
        if (first < 0) first = 0;

        for (int i = 0; i < visible; i++) {
            int qi = first + i;
            const char *path = PL_ItemPath(qi);
            if (!path) break;
            int ry = y + dp_pad + i * row_h;
            bool is_current = (qi == cursor);
            bool hover = dp_point_in(hx, hy,
                                     x + 2, ry,
                                     width - 4, row_h);
            if (is_current) {
                R_DrawFill32(x + 2, ry, width - 4, row_h,
                             MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, dp_color(60, 90, 140, a8)));
            } else if (hover) {
                R_DrawFill32(x + 2, ry, width - 4, row_h,
                             MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 80, a8)));
            }
            /* Basename only — queue view should stay compact. */
            const char *base = path;
            const char *slash = strrchr(path, '/');
            if (slash && slash[1]) base = slash + 1;
            char line[64];
            Q_snprintf(line, sizeof(line), "%d. %s", qi + 1, base);
            dp_draw_text(x + dp_pad,
                         ry + (row_h - dp_font_h) / 2,
                         width - dp_pad * 2,
                         line,
                         is_current
                             ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                             : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)),
                         font_pic);
        }
    }

    /* Browse button — opens the modern demo browser from inside
     * a playing demo. Hides the player while the browser is up;
     * a close-return command re-shows the player when the user
     * backs out without launching a new demo. Rendered as two
     * small stacked horizontal lines suggesting a list / library
     * without stepping on the gear's visual vocabulary. */
    {
        bool hover = dp_point_in(hx, hy, dp_btn_browse_x, dp_btn_row_y,
                                 dp_btn_w, dp_btn_h);
        R_DrawFill32(dp_btn_browse_x, dp_btn_row_y, dp_btn_w, dp_btn_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        uint32_t ic = hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                            : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255));
        int bar_w_px = dp_btn_w - 8;
        int bar_h_px = dp_max_i(1, dp_font_h / 4);
        int gap      = dp_max_i(2, bar_h_px);
        int total_h  = bar_h_px * 3 + gap * 2;
        int bx_in    = dp_btn_browse_x + 4;
        int by_in    = dp_btn_row_y + (dp_btn_h - total_h) / 2;
        for (int row = 0; row < 3; row++) {
            R_DrawFill32(bx_in, by_in + row * (bar_h_px + gap),
                         bar_w_px, bar_h_px, ic);
        }
    }

    /* Q2PRO-X demo-playback override pills + extra settings-
     * launcher buttons. Drawn together so the settings-ish
     * cluster reads as one group. Each pill's rect was laid
     * out in dp_compute_layout above. */
    {
        /* Gun override pill. Label reflects current cvar value
         * — "gun: follow" (pass-through), "gun: off/on/full". */
        bool hover = dp_point_in(hx, hy, dp_btn_gun_x, dp_btn_row_y,
                                 dp_btn_gun_w, dp_btn_h);
        int v = cl_demoplayer_gun ? cl_demoplayer_gun->integer : 0;
        bool overriding = v > 0;
        uint32_t bg = overriding
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        R_DrawFill32(dp_btn_gun_x, dp_btn_row_y,
                     dp_btn_gun_w, dp_btn_h, bg);
        char buf[32];
        Q_snprintf(buf, sizeof(buf), "gun: %s", dp_gun_label(v));
        dp_draw_text(dp_btn_gun_x + dp_font_w / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_gun_w - dp_font_w, buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    {
        /* Skins override pill. */
        bool hover = dp_point_in(hx, hy, dp_btn_skins_x, dp_btn_row_y,
                                 dp_btn_skins_w, dp_btn_h);
        int v = cl_demoplayer_noskins ? cl_demoplayer_noskins->integer : 0;
        bool overriding = v > 0;
        uint32_t bg = overriding
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        R_DrawFill32(dp_btn_skins_x, dp_btn_row_y,
                     dp_btn_skins_w, dp_btn_h, bg);
        char buf[32];
        Q_snprintf(buf, sizeof(buf), "skins: %s", dp_skins_label(v));
        dp_draw_text(dp_btn_skins_x + dp_font_w / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_skins_w - dp_font_w, buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    if (dp_btn_ana_x >= 0) {
        /* Analytics pill. Click cycles the mode. Tinted green
         * when analytics are actively drawing (mode != off).
         * Only laid out / drawn on .mvd2 — pre-scan-driven feature. */
        bool hover = dp_point_in(hx, hy, dp_btn_ana_x, dp_btn_row_y,
                                 dp_btn_ana_w, dp_btn_h);
        int  ana_mode = DA_Mode();
        bool overriding = ana_mode != 0;
        uint32_t bg = overriding
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        R_DrawFill32(dp_btn_ana_x, dp_btn_row_y,
                     dp_btn_ana_w, dp_btn_h, bg);
        char buf[32];
        Q_snprintf(buf, sizeof(buf), "ana: %s", DA_ModeLabel());
        dp_draw_text(dp_btn_ana_x + dp_font_w / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_ana_w - dp_font_w, buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    if (dp_btn_trail_x >= 0) {
        /* Trail pill. Click cycles world-particle lifetime through
         * preset values (0 = aggregate). Reads the cvar directly so
         * the label always matches current state — e.g. if the user
         * sets an unusual value from the menu, we show it verbatim.
         * .mvd2-only — drives analytics rendering. */
        bool hover = dp_point_in(hx, hy, dp_btn_trail_x, dp_btn_row_y,
                                 dp_btn_trail_w, dp_btn_h);
        cvar_t *trail_cvar = Cvar_FindVar("cl_demo_analytics_world_lifetime_sec");
        float tv = trail_cvar ? trail_cvar->value : 0.0f;
        bool  active = tv > 0.0f;
        uint32_t bg = active
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        R_DrawFill32(dp_btn_trail_x, dp_btn_row_y,
                     dp_btn_trail_w, dp_btn_h, bg);
        char buf[32];
        if (!active)
            Q_strlcpy(buf, "trail: off", sizeof(buf));
        else if (tv >= 1.0f && fabsf(tv - floorf(tv)) < 0.05f)
            Q_snprintf(buf, sizeof(buf), "trail: %ds", (int)tv);
        else
            Q_snprintf(buf, sizeof(buf), "trail: %.1fs", tv);
        dp_draw_text(dp_btn_trail_x + dp_font_w / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_trail_w - dp_font_w, buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    if (dp_btn_items_x >= 0) {
        /* Items pill — shows current cl_demo_item_timers_world mode.
         * Tinted green when active (mode != off).  .mvd2-only —
         * pre-scan feeds the timer cache. */
        bool hover = dp_point_in(hx, hy, dp_btn_items_x, dp_btn_row_y,
                                 dp_btn_items_w, dp_btn_h);
        cvar_t *iv = Cvar_FindVar("cl_demo_item_timers_world");
        int imode = iv ? iv->integer : 0;
        bool active = imode > 0;
        uint32_t bg = active
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 90, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 55, 70, a8)));
        R_DrawFill32(dp_btn_items_x, dp_btn_row_y,
                     dp_btn_items_w, dp_btn_h, bg);
        static const char *imode_labels[] = { "off", "world", "strip", "both" };
        char buf[32];
        Q_snprintf(buf, sizeof(buf), "items: %s",
                   (imode >= 0 && imode <= 3) ? imode_labels[imode] : "?");
        dp_draw_text(dp_btn_items_x + dp_font_w / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_items_w - dp_font_w, buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    /* Timescale button — shows current value (e.g. "1.0x"),
     * opens a slider popover on click. Tinted green when the
     * value is away from default 1.0, giving a quick "demo is
     * playing at non-normal speed" read. Uses `dp_btn_tscale_w`
     * (wider than default `dp_btn_w`) so the 4–6 char labels
     * fit centered without overflowing into the browse pill. */
    {
        bool hover = dp_point_in(hx, hy, dp_btn_tscale_x, dp_btn_row_y,
                                 dp_btn_tscale_w, dp_btn_h);
        float ts = dp_tscale_read();
        bool non_default = fabsf(ts - DP_TSCALE_DEF) > 0.005f;
        uint32_t bg = non_default
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 80, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(35, 45, 65, a8)));
        R_DrawFill32(dp_btn_tscale_x, dp_btn_row_y,
                     dp_btn_tscale_w, dp_btn_h, bg);
        char ts_buf[12];
        if      (ts >= 10.0f)  Q_snprintf(ts_buf, sizeof(ts_buf), "%.0fx", ts);
        else if (ts >= 1.0f)   Q_snprintf(ts_buf, sizeof(ts_buf), "%.1fx", ts);
        else                    Q_snprintf(ts_buf, sizeof(ts_buf), "%.2fx", ts);
        int lw = (int)strlen(ts_buf) * dp_font_w;
        dp_draw_text(dp_btn_tscale_x + (dp_btn_tscale_w - lw) / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_tscale_w, ts_buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }
    /* Volume button — mirror of tscale, shows the current demo
     * volume as "vol N" where N is an integer percent (0..100).
     * Opens a linear 0..1 slider popover on click. Same green
     * tint when the value differs from the default 0.7. */
    if (dp_btn_volume_x >= 0) {
        bool hover = dp_point_in(hx, hy, dp_btn_volume_x, dp_btn_row_y,
                                 dp_btn_volume_w, dp_btn_h);
        float vol = dp_volume_read();
        bool non_default = fabsf(vol - DP_VOLUME_DEF) > 0.005f;
        uint32_t bg = non_default
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(45, 75, 55, a8)))
            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 80, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(35, 45, 65, a8)));
        R_DrawFill32(dp_btn_volume_x, dp_btn_row_y,
                     dp_btn_volume_w, dp_btn_h, bg);
        char v_buf[12];
        Q_snprintf(v_buf, sizeof(v_buf), "vol %d",
                   (int)(vol * 100.0f + 0.5f));
        int lw = (int)strlen(v_buf) * dp_font_w;
        dp_draw_text(dp_btn_volume_x + (dp_btn_volume_w - lw) / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_volume_w, v_buf,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                     font_pic);
    }

    /* Three settings-launcher buttons: visibility highlights
     * (vis), particles & effect visibility (p&e), visual FX
     * (vfx). Short text labels because the button cells are
     * narrow. All open their respective menu pages via the
     * same hide-player → pushmenu → close-return dance gear
     * uses. */
    {
        struct { int x; const char *label; } extras[] = {
            { dp_btn_vis_x, "vis"  },
            { dp_btn_pfx_x, "p&e"  },
            { dp_btn_vfx_x, "vfx"  },
        };
        for (unsigned i = 0; i < sizeof(extras)/sizeof(extras[0]); i++) {
            bool hover = dp_point_in(hx, hy, extras[i].x, dp_btn_row_y,
                                     dp_btn_w, dp_btn_h);
            R_DrawFill32(extras[i].x, dp_btn_row_y,
                         dp_btn_w, dp_btn_h,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 80, 110, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(35, 45, 65, a8)));
            int lw = (int)strlen(extras[i].label) * dp_font_w;
            dp_draw_text(extras[i].x + (dp_btn_w - lw) / 2,
                         dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                         dp_btn_w, extras[i].label,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                               : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)),
                         font_pic);
        }
    }

    /* Settings gear button — opens the Demo Player settings menu
     * and re-opens the overlay on menu-close via the
     * UI_SetCloseReturnCommand dance. Same contract the
     * demo_browser / cvar_browser / server_browser use. */
    {
        bool hover = dp_point_in(hx, hy, dp_btn_gear_x, dp_btn_row_y,
                                 dp_btn_w, dp_btn_h);
        R_DrawFill32(dp_btn_gear_x, dp_btn_row_y, dp_btn_w, dp_btn_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(60, 70, 100, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(40, 45, 65, a8)));
        dp_draw_gear_icon(dp_btn_gear_x, dp_btn_row_y,
                          dp_btn_w, dp_btn_h,
                          hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(200, 220, 255, 255)));
    }

    /* Close button. */
    {
        bool hover = dp_point_in(hx, hy, dp_btn_close_x, dp_btn_row_y,
                                 dp_btn_w, dp_btn_h);
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, dp_color(160, 50, 50, a8))
                            : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, dp_color(80, 30, 30, a8));
        R_DrawFill32(dp_btn_close_x, dp_btn_row_y, dp_btn_w, dp_btn_h, bg);
        dp_draw_text(dp_btn_close_x + (dp_btn_w - dp_font_w) / 2,
                     dp_btn_row_y + (dp_btn_h - dp_font_h) / 2,
                     dp_btn_w, "X",
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(250, 240, 240, 255)), font_pic);
    }

    /* Timeline track. */
    R_DrawFill32(dp_tl_x, dp_tl_y, dp_tl_w, dp_tl_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, dp_color(22, 30, 44, a8)));

    /* Filled portion reflects the live drag preview when dragging,
     * otherwise the real playback progress. */
    float shown = dp_dragging_seek ? dp_drag_progress : progress;
    if (shown < 0) shown = 0;
    if (shown > 1) shown = 1;
    int fw = (int)(dp_tl_w * shown);
    R_DrawFill32(dp_tl_x, dp_tl_y, fw, dp_tl_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(110, 170, 230, a8)));

    /* Thumb. */
    int thumb_w  = dp_max_i(4, dp_font_w / 2);
    int thumb_x  = dp_tl_x + fw - thumb_w / 2;
    if (thumb_x < dp_tl_x) thumb_x = dp_tl_x;
    if (thumb_x + thumb_w > dp_tl_x + dp_tl_w)
        thumb_x = dp_tl_x + dp_tl_w - thumb_w;
    int thumb_h = dp_tl_h + 6;
    int thumb_y = dp_tl_y - 3;
    R_DrawFill32(thumb_x, thumb_y, thumb_w, thumb_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, dp_color(230, 240, 255, a8)));

    /* Time readout + mode tag. */
    char cur[24], tot[24], text_line[240];
    float cur_sec = (float)frame / BASE_FRAMERATE;
    if (dp_dragging_seek && dp_est_total_sec > 0)
        cur_sec = dp_drag_progress * dp_est_total_sec;
    dp_fmt_time(cur, sizeof(cur), cur_sec);
    if (dp_est_total_sec > 0)
        dp_fmt_time(tot, sizeof(tot), dp_est_total_sec);
    else
        Q_strlcpy(tot, "?", sizeof(tot));

    /* Metadata resolve first — used in both the top (type/mod/date)
     * and the second (players) rows. Fast path is the demo-index
     * cache populated by the browser; fallbacks are live
     * `fs_game->string` + `cl.clientinfo[].name`. */
    dp_refresh_cached_entry();

    const char *mod_str = NULL;
    if (dp_cached_entry && dp_cached_entry->mod && dp_cached_entry->mod[0])
        mod_str = dp_cached_entry->mod;
    if (!mod_str) {
        cvar_t *fs_game = Cvar_FindVar("fs_game");
        mod_str = (fs_game && fs_game->string && fs_game->string[0])
                ? fs_game->string : "baseq2";
    }

    char date_buf[32];
    dp_format_date(date_buf, sizeof(date_buf));

    const char *mapname = cl.mapname[0] ? cl.mapname : "?";
    /* MVD playback sets `cls.servername` to the loopback
     * connection name ("localhost"), not the demo file — use
     * the MVD-aware resolver so the status row names the file
     * even during MVD. */
    const char *filename = dp_current_demo_filename();
    if (!filename || !filename[0]) filename = "?";
    char pl_tag[32] = "";
    if (PL_IsActive()) {
        Q_snprintf(pl_tag, sizeof(pl_tag), "   playlist: %d/%d",
                   PL_Position(), PL_Length());
    }
    /* MVD POV gun diagnostics label — used to append to this
     * status line but `unavailable in this MVD` would overflow
     * the available width with long filenames. Moved up to the
     * MVD control row after the Director pill (see
     * dp_draw_mvd_gun_status_label below). This string stays a
     * dm2-safe no-op. */
    /* Q2PRO-X 2026-04-28 demo metadata v2 follow-up: filename
     * removed entirely from both the top-row label (dropped
     * above) AND the status row.  The user already chose the
     * demo; the row below shows transport state, time, map,
     * type, mod, and date — that's the actual context they
     * need.  `filename` lookup retained because the truncation
     * helper in `dp_draw_text` may use it for other paths. */
    (void)filename;
    Q_snprintf(text_line, sizeof(text_line),
               "%s  %s / %s   map: %s   type: %s   mod: %s   date: %s%s",
               paused ? "[PAUSED]" : "[PLAY] ",
               cur, tot, mapname,
               mode == DP_MODE_MVD2 ? "mvd2" : "dm2",
               mod_str, date_buf, pl_tag);

    int txt_y = dp_tl_y + dp_tl_h + dp_pad;
    dp_draw_text(dp_bar_x + dp_pad, txt_y, dp_bar_w - dp_pad * 2,
                 text_line,
                 MenuColors_Get(MENU_COLOR_WINDOW_TEXT, dp_color(210, 225, 255, 255)), font_pic);

    char players_buf[512];
    const char *players_str = "";
    if (mode!=DP_MODE_MVD2 && dp_cached_entry && dp_cached_entry->players &&
        dp_cached_entry->players[0]) {
        players_str = dp_cached_entry->players;
    } else {
        dp_build_players_live(players_buf, sizeof(players_buf), mode==DP_MODE_MVD2);
        players_str = players_buf;
    }
    if (!players_str[0]) players_str = "(no players listed)";

    char meta_line[256];
    Q_snprintf(meta_line, sizeof(meta_line),
               "players: %s", players_str);

    int meta_y = txt_y + dp_row_h;
    dp_draw_text(dp_bar_x + dp_pad, meta_y, dp_bar_w - dp_pad * 2,
                 meta_line,
                 MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, dp_color(170, 190, 220, 255)), font_pic);
}

/* ------------------------------------------------------------------ */
/* Item-timer strip: draggable overlay with persistent position,       */
/* alpha, and pillarbox-workspace toggle.  Mirrors laghax + OTH HUD.   */
/* ------------------------------------------------------------------ */

static bool dp_strip_get_pos(int *x, int *y)
{
    if (!cl_demo_item_timers_strip_x || !cl_demo_item_timers_strip_y)
        return false;
    int vx = cl_demo_item_timers_strip_x->integer;
    int vy = cl_demo_item_timers_strip_y->integer;
    if (vx == DP_STRIP_POS_UNSET || vy == DP_STRIP_POS_UNSET)
        return false;
    if (x) *x = vx;
    if (y) *y = vy;
    return true;
}

static void dp_strip_set_pos(int x, int y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    Cvar_SetInteger(cl_demo_item_timers_strip_x, x, FROM_CODE);
    Cvar_SetInteger(cl_demo_item_timers_strip_y, y, FROM_CODE);
}

static void dp_strip_reset_pos(void)
{
    Cvar_SetInteger(cl_demo_item_timers_strip_x, DP_STRIP_POS_UNSET, FROM_CODE);
    Cvar_SetInteger(cl_demo_item_timers_strip_y, DP_STRIP_POS_UNSET, FROM_CODE);
}

static bool dp_strip_workspace_full(void)
{
    return cl_demo_item_timers_strip_pillarbox_workspace
        && cl_demo_item_timers_strip_pillarbox_workspace->integer > 0
        && scr_present.width  > 0
        && scr_present.height > 0
        && (scr_present.x > 0 || scr_present.y > 0
         || scr_present.width  < r_config.width
         || scr_present.height < r_config.height);
}

static float dp_strip_effective_alpha(void)
{
    if (!cl_demo_item_timers_strip_alpha) return 0.9f;
    float a = cl_demo_item_timers_strip_alpha->value;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    return a;
}

bool DP_StripHudEditActive(void)
{
    return dp_strip_edit_active;
}

static void dp_strip_edit_toggle(void)
{
    dp_strip_edit_active = !dp_strip_edit_active;
    dp_strip_dragging = false;
    IN_Activate();
}

static bool dp_strip_point_in_rect(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static bool dp_strip_win_contains(int mx, int my)
{
    if (!dp_strip_draw_rect_valid) return false;
    return dp_strip_point_in_rect(mx, my,
                                   dp_strip_draw_rect_x, dp_strip_draw_rect_y,
                                   dp_strip_draw_rect_w, dp_strip_draw_rect_h);
}

bool DP_StripHudKeyEvent(int key, bool down)
{
    if (!dp_strip_edit_active) return false;

    if (!down) {
        if (key == K_MOUSE1) {
            dp_strip_dragging = false;
            return true;
        }
        return true;     /* swallow release in edit mode */
    }

    switch (key) {
    case K_ESCAPE:
    case K_ENTER:
    case K_KP_ENTER:
        dp_strip_edit_toggle();
        Com_Printf("demo item-timer strip edit mode OFF.\n");
        return true;

    case K_MOUSE1:
        /* Start drag iff click lands on the strip rect. */
        if (dp_strip_win_contains(dp_strip_mouse_win_x, dp_strip_mouse_win_y)) {
            dp_strip_dragging = true;
            dp_strip_drag_mx  = dp_strip_mouse_win_x;
            dp_strip_drag_my  = dp_strip_mouse_win_y;
            int hx = 0, hy = 0;
            dp_strip_get_pos(&hx, &hy);
            dp_strip_drag_hx = hx;
            dp_strip_drag_hy = hy;
        }
        return true;

    default:
        /* Swallow all keys in edit mode — no gameplay binds. */
        return true;
    }
}

void DP_StripHudMouseEvent(int mx, int my)
{
    dp_strip_mouse_win_x = mx;
    dp_strip_mouse_win_y = my;
    if (!dp_strip_edit_active || !dp_strip_dragging) return;

    float scale = SCR_GetHudScale() > 0.0f ? SCR_GetHudScale() : 1.0f;
    int dx_w = mx - dp_strip_drag_mx;
    int dy_w = my - dp_strip_drag_my;
    int new_hx = dp_strip_drag_hx + Q_rint(dx_w * scale);
    int new_hy = dp_strip_drag_hy + Q_rint(dy_w * scale);
    dp_strip_set_pos(new_hx, new_hy);
}

static void DP_StripEditCmd_f(void)
{
    dp_strip_edit_toggle();
    if (dp_strip_edit_active)
        Com_Printf("demo item-timer strip edit mode ON — left-drag to move, Enter/Escape to exit.\n");
    else
        Com_Printf("demo item-timer strip edit mode OFF.\n");
}

static void DP_StripResetCmd_f(void)
{
    dp_strip_reset_pos();
    Com_Printf("demo item-timer strip position reset to default.\n");
}

/* ------------------------------------------------------------------ */
/* Item-timer strip (moved out of dp_draw_player so it survives        */
/* overlay autohide).                                                  */
/* ------------------------------------------------------------------ */

/* Per-subtype 2D icon cache.  `R_RenderFrame` is far too expensive
 * for per-cell use — each call is a full render pipeline submit
 * and N cells per HUD frame tanked FPS ~10x.  Q2 ships a 2D PCX
 * icon for every item (e.g. `pics/i_bodyarmor.pcx`), which we
 * blit with a single R_DrawStretchPic per cell — effectively free.
 *
 * Indexed by subtype enum value.  Reuses the dit_subtype_t
 * numbering without pulling the enum into this file — keep the
 * array sized generously. */
#define DP_STRIP_ICONS_MAX   24
static qhandle_t dp_strip_icons[DP_STRIP_ICONS_MAX];

static const char *dp_subtype_icon_name(int subtype)
{
    /* Matches DIT_SUB_* order in demo_item_timers.c. */
    switch (subtype) {
    case  1: return "i_jacketarmor";   /* green  */
    case  2: return "i_combatarmor";   /* yellow */
    case  3: return "i_bodyarmor";     /* red    */
    case  4: return "p_quad";
    case  5: return "p_invulnerability";
    case  6: return "p_silencer";
    case  7: return "p_rebreather";
    case  8: return "p_envirosuit";
    case  9: return "p_adrenaline";
    case 10: return "w_rlauncher";
    case 11: return "w_bfg";
    case 12: return "w_railgun";
    case 13: return "i_health";        /* mega */
    case 14: return "i_powerscreen";
    case 15: return "i_powershield";
    default: return NULL;
    }
}

static qhandle_t dp_strip_icon_for(int subtype)
{
    if (subtype <= 0 || subtype >= DP_STRIP_ICONS_MAX) return 0;
    if (dp_strip_icons[subtype]) return dp_strip_icons[subtype];
    const char *n = dp_subtype_icon_name(subtype);
    if (!n) return 0;
    dp_strip_icons[subtype] = R_RegisterPic(n);
    return dp_strip_icons[subtype];
}

/* Quake-Live-style segmented ring.  Draws `segments` discrete dots
 * evenly spaced around (cx, cy) at radius r.  `progress` in [0,1]
 * picks how many segments are drawn, starting at 12 o'clock and
 * going clockwise.  When progress hits 0 no dots are drawn (ring
 * fully depleted). */
static void dp_draw_ring_segments(int cx, int cy, int r, int segments,
                                  float progress, uint32_t rgba)
{
    if (progress <= 0.0f || segments <= 0) return;
    if (progress > 1.0f) progress = 1.0f;
    int drawn = (int)(progress * segments + 0.5f);
    if (drawn < 1) drawn = 1;
    if (drawn > segments) drawn = segments;
    const float two_pi = 6.2831853f;
    const float half_pi = 1.5707963f;
    for (int i = 0; i < drawn; i++) {
        float a = -half_pi + (two_pi * i) / segments;
        int px = cx + (int)(r * cosf(a) + 0.5f) - 1;
        int py = cy + (int)(r * sinf(a) + 0.5f) - 1;
        R_DrawFill32(px, py, 2, 2, rgba);
    }
}

/* Read the ghost-item alpha (0..1) for strip text+ring fading.
 * Falls back to the overlay alpha if the cvar is missing. */
static float dp_item_ghost_alpha(void)
{
    cvar_t *a = Cvar_FindVar("cl_demo_item_timers_world_alpha");
    if (!a) return 1.0f;
    float v = a->value;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    /* A minimum floor so user can see the text even at very low
     * ghost alpha — otherwise the strip becomes unreadable. */
    if (v < 0.25f) v = 0.25f;
    return v;
}

static void dp_draw_item_strip(int overlay_a8, int font_pic)
{
    dp_strip_draw_rect_valid = false;

    if (!Q2PROX_DemoVisualActive())
        return;
    cvar_t *iv = Cvar_FindVar("cl_demo_item_timers_world");
    int imode = iv ? iv->integer : 0;
    if (imode != 2 && imode != 3)
        return;

    dit_item_info_t infos[DIT_MAX_STRIP];
    int count = 0;
    if (!DIT_GetItemInfos(DIT_GetDisplayServertime(),
                          infos, DIT_MAX_STRIP, &count) || count <= 0)
        return;

    /* Cells are wider to fit a mini-icon + countdown. */
    const int cell_w = dp_font_w * 11;
    const int cell_h = dp_btn_h + 4;

    /* Custom position if set (via drag / edit), otherwise fall back
     * to the default slot ABOVE the transport bar so the strip is
     * always visible even when the overlay is autohidden. */
    int strip_x, strip_y;
    int custom_x, custom_y;
    bool has_custom = dp_strip_get_pos(&custom_x, &custom_y);
    if (has_custom) {
        strip_x = custom_x;
        strip_y = custom_y;
    } else {
        strip_x = dp_bar_x + dp_pad;
        strip_y = dp_bar_y - cell_h - 2;
        if (strip_y < 2) strip_y = 2;
    }

    /* Max cells: based on remaining HUD width from strip_x. */
    int max_cells = (dp_hud_w - strip_x - dp_pad) / (cell_w + 2);
    if (max_cells <= 0) return;
    if (max_cells > DIT_MAX_STRIP) max_cells = DIT_MAX_STRIP;

    /* Strip-own alpha (independent of overlay alpha). */
    float strip_alpha_f = dp_strip_effective_alpha();
    int   strip_a8      = (int)(strip_alpha_f * 255.0f + 0.5f);
    if (strip_a8 < 8)   strip_a8 = 8;
    if (strip_a8 > 255) strip_a8 = 255;
    int a8 = strip_a8;
    (void)overlay_a8;

    /* Ghost alpha modulates ring/text color; also set on the mini
     * model entity when it's rendered post-HUD. */
    float g_alpha = dp_item_ghost_alpha();
    int   g_a8    = (int)(g_alpha * 255.0f + 0.5f);
    if (g_a8 < 32)  g_a8 = 32;
    if (g_a8 > 255) g_a8 = 255;

    int drawn = 0;
    int skipped = 0;

    for (int i = 0; i < count && drawn < max_cells; i++) {
        dit_item_info_t *inf = &infos[i];
        if (!DIT_SubtypeEnabled(inf->subtype)) { skipped++; continue; }

        int cx = strip_x + drawn * (cell_w + 2);

        uint32_t bg = inf->is_ready
            ? dp_color(30, 60, 40, a8)
            : dp_color(60, 30, 30, a8);
        R_DrawFill32(cx, strip_y, cell_w, cell_h, bg);

        /* Kind color bar (left edge).
         * Canonical engine RGBA encoding (R in lowest byte, A in
         * highest) is what `R_DrawFill32` expects — same byte order
         * as `MakeColor(r,g,b,a)`. The earlier-removed `0xRRGGBBAA`
         * literal was the wrong byte order on little-endian and
         * rendered armor as pink/purple instead of gold etc. */
        int ki = (int)inf->kind;
        if (ki >= 0 && ki <= 4) {
            static const uint8_t kind_rgb[5][3] = {
                { 0xaa, 0xaa, 0xaa },   /* none / fallback grey  */
                { 0xff, 0xd7, 0x00 },   /* armor  -> gold        */
                { 0x22, 0xff, 0x44 },   /* health -> green       */
                { 0xcc, 0x44, 0xff },   /* powerup-> purple      */
                { 0xff, 0x88, 0x00 },   /* weapon -> orange      */
            };
            uint32_t kc = MakeColor(kind_rgb[ki][0], kind_rgb[ki][1],
                                    kind_rgb[ki][2], (uint8_t)a8);
            R_DrawFill32(cx, strip_y, 2, cell_h, kc);
        }

        /* Mini item icon (2D PCX) centered in the left half of the
         * cell.  Q2 item icons are square (~24×24), so we draw
         * into a square box of the min available dimension to
         * preserve aspect ratio — stretching to a rectangle makes
         * the icons look squashed. */
        qhandle_t icon = dp_strip_icon_for(inf->subtype);
        if (icon) {
            int box_x = cx + 3;
            int box_y = strip_y + 2;
            int box_w = cell_w / 2 - 3;
            int box_h = cell_h - 4;
            int side  = box_h < box_w ? box_h : box_w;
            int icon_x = box_x + (box_w - side) / 2;
            int icon_y = box_y + (box_h - side) / 2;
            R_SetAlpha(inf->is_ready ? 1.0f : g_alpha);
            R_DrawStretchPic(icon_x, icon_y, side, side, icon);
            R_SetAlpha(1.0f);
        }

        /* Countdown text in the RIGHT half of the cell.  Ready
         * items show no text (the bright mini model is the
         * indicator). */
        char label[16];
        float ring_progress = 0.0f;
        bool draw_ring = false;
        bool draw_text = true;

        if (inf->is_ready) {
            /* No text — mini model + ring full = "ready". */
            draw_text = false;
            draw_ring = true;
            ring_progress = 1.0f;
        } else if (inf->countdown_known && inf->countdown_ms > 0) {
            int secs = (inf->countdown_ms + 999) / 1000;
            Q_snprintf(label, sizeof(label), "%ds", secs);
            float p = inf->countdown_ms / 30000.0f;
            if (p > 1.0f) p = 1.0f;
            ring_progress = p;
            draw_ring = true;
        } else {
            Q_strlcpy(label, "?", sizeof(label));
        }

        /* Text position: center of right-half. */
        int text_half_x = cx + cell_w / 2;
        int text_half_w = cell_w - cell_w / 2;

        /* Adaptive / manual colour resolution. legacy text is the
         * existing peach; legacy ring is the existing waiting orange
         * (item-not-ready) or ready green. */
        uint32_t legacy_text = dp_color(255, 200, 160, g_a8);
        uint32_t legacy_ring = inf->is_ready
            ? dp_color(100, 255, 140, g_a8)
            : dp_color(255, 180, 100, g_a8);
        uint32_t label_rgba = legacy_text;
        uint32_t ring_rgba  = legacy_ring;
        DIT_GetSubtypeDrawColors(inf->subtype, (uint8_t)g_a8,
                                 legacy_text, legacy_ring,
                                 &label_rgba, &ring_rgba);

        // At some font scales even a two-digit countdown is wider
        // than the ring. Keep its segments clear of the actual digits.
        int tw_px = draw_text ? (int)strlen(label) * dp_font_w : 0;
        int ring_r = max(5, cell_h / 2 - 1);
        int ring_cx = text_half_x + text_half_w / 2;
        int label_w = text_half_w;
        if (draw_text && draw_ring &&
            (tw_px+4)*(tw_px+4) + (dp_font_h+4)*(dp_font_h+4) >= 4*ring_r*ring_r) {
            ring_r = min(ring_r, (text_half_w - tw_px - 6) / 2);
            if (ring_r < 5) {
                draw_ring = false;
            } else {
                ring_cx = text_half_x + text_half_w - ring_r - 2;
                label_w -= 2*ring_r + 6;
            }
        }
        if (draw_text) {
            int label_x = text_half_x + (label_w - tw_px) / 2;
            int label_y = strip_y + (cell_h - dp_font_h) / 2;
            dp_draw_text(label_x, label_y, label_w, label, label_rgba,
                         font_pic);
        }

        if (draw_ring) {
            int ring_cy = strip_y + cell_h / 2;
            dp_draw_ring_segments(ring_cx, ring_cy, ring_r, 16,
                                  ring_progress, ring_rgba);
        }
        drawn++;
    }

    /* Overflow marker. */
    int remaining = count - drawn - skipped;
    if (remaining > 0) {
        int ox = strip_x + drawn * (cell_w + 2);
        char ov[8];
        Q_snprintf(ov, sizeof(ov), "+%d", remaining);
        dp_draw_text(ox, strip_y + (cell_h - dp_font_h) / 2,
                     dp_font_w * 4, ov,
                     dp_color(180, 180, 180, 255), font_pic);
    }

    /* Cache the strip rect (in HUD pixels, converted to raw
     * window pixels via the current HUD scale so input-layer hit
     * tests can match mouse coords). */
    int strip_w_hud = drawn > 0 ? drawn * (cell_w + 2) : cell_w;
    float scale = SCR_GetHudScale() > 0.0f ? SCR_GetHudScale() : 1.0f;
    int origin_x = dp_strip_workspace_full() ? 0 : scr_present.x;
    int origin_y = dp_strip_workspace_full() ? 0 : scr_present.y;
    dp_strip_draw_rect_x = origin_x + (int)(strip_x   / scale + 0.5f);
    dp_strip_draw_rect_y = origin_y + (int)(strip_y   / scale + 0.5f);
    dp_strip_draw_rect_w =            (int)(strip_w_hud / scale + 0.5f);
    dp_strip_draw_rect_h =            (int)(cell_h      / scale + 0.5f);
    dp_strip_draw_rect_valid = true;
    AH_PickWindow(AH_DEMO_TIMERS,(vrect_t){dp_strip_draw_rect_x,dp_strip_draw_rect_y,
                                          dp_strip_draw_rect_w,dp_strip_draw_rect_h});

    /* Edit-mode visual feedback: bright yellow outline around the
     * whole strip so the user can see the drag target. */
    if (dp_strip_edit_active) {
        uint32_t ec = dp_color(255, 220, 50, 255);
        R_DrawFill32(strip_x - 1, strip_y - 1, strip_w_hud + 2, 1, ec);
        R_DrawFill32(strip_x - 1, strip_y + cell_h, strip_w_hud + 2, 1, ec);
        R_DrawFill32(strip_x - 1, strip_y - 1, 1, cell_h + 2, ec);
        R_DrawFill32(strip_x + strip_w_hud, strip_y - 1, 1, cell_h + 2, ec);
    }
}

/* DP_DrawStripModels used to do mini-model R_RenderFrame per cell.
 * Removed — R_RenderFrame at ~30 Hz × N cells tanked FPS.  Strip
 * now uses 2D PCX icons (R_DrawStretchPic) drawn in-place inside
 * dp_draw_item_strip instead.  Stub kept so the public header
 * doesn't need a rebuild of the whole tree. */
void DP_DrawStripModels(void)
{
}

/* First-draw latch: fires once per process, after the config /
 * autoexec chain has finished, to seed default binds for the
 * three new bindable actions. We only set a default when the
 * command has no key bound at all — user config always wins. */
static void dp_apply_default_binds_once(void)
{
    static bool applied;
    if (applied) return;
    applied = true;

    struct { const char *cmd; int key; } defs[] = {
        { "demo_pause_toggle",  K_SPACE      },
        { "+demo_seek_back",    K_LEFTARROW  },
        { "+demo_seek_forward", K_RIGHTARROW },
    };
    for (unsigned i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        const char *cur = Key_GetBinding(defs[i].cmd);
        const char *keycur = Key_GetKeynumBinding(defs[i].key);
        if (cur && cur[0])
            continue;  /* already bound somewhere */
        if (keycur && keycur[0])
            continue;  /* do not steal gameplay/user binds such as SPACE +moveup */
        Key_SetBinding(defs[i].key, defs[i].cmd);
    }
}

void DP_Draw(int hud_width, int hud_height, int font_pic)
{
    dp_apply_default_binds_once();

    /* The cl_demoplayer_overlay gate is VISUAL-ONLY and lives further down (just
     * before the panel is drawn). The MVD next-frag pre-scan and Director tick
     * MUST run first, regardless of overlay visibility: an armed
     * cl_demoplayer_mvd_director_mode has to keep pre-scanning and switching POV
     * even when the user hid (or never shows) the overlay panel. Returning here
     * on overlay==0 — as this used to — silently disabled the armed Director. */

    float progress;
    bool  paused;
    int   frame;
    dp_mode_t mode = dp_detect_mode(&progress, &paused, &frame);
    static bool dp_was_playing = false;
    static bool dp_was_visible = false;
    /* Q2PRO-X Patch-2: playlist needs to tick regardless of the
     * player's visibility or current playback mode — the
     * failed-start timeout runs while waiting for CL_PlayDemo_f
     * to confirm. Safe to call every frame; internally gated. */
    PL_Tick();
    if (mode == DP_MODE_NONE) {
        /* Not playing — tear down transient state so a future
         * playback starts with a fresh duration estimate, and let
         * the engine re-grab the cursor if we were holding it. */
        if (dp_est_total_sec != 0.0f)
            dp_reset_duration_estimate();
        dp_dragging_seek  = false;
        dp_seek_back_held = false;
        dp_seek_fwd_held  = false;
        dp_pov_scroll     = 0;
        if (!dp_hidden && dp_was_visible) {
            dp_hidden = true;
            IN_Activate();
        }
        dp_hidden       = false;
        /* Q2PRO-X Patch-2: transition edge from "was playing" to
         * "no longer playing" drives playlist auto-advance. Only
         * fire on the edge — not on every frame while NONE. */
        if (dp_was_playing) {
            PL_OnPlaybackEnded();
        }
        dp_was_playing  = false;
        dp_was_visible  = false;
        /* Playback ended — clear the opportunistic-refresh latch so
         * a re-play of the same file gets another chance. */
        dp_refreshed_for_source[0] = 0;
        /* MVD POV gun observation is per-playback-session. Clearing
         * here is the clean "left playback" edge — a new demo or a
         * reopened .mvd2 starts observation fresh, and the one-shot
         * console diagnostic can fire again. */
        dp_mvd_gun_reset_observation();
        /* Patch-3b R2: next-frag backend is per-demo, tied to
         * the path latch. Stopping playback is a valid "end of
         * session" edge — wipe so a fresh demo starts clean.
         * Same-path reopen will rebuild via OnDemoStart below. */
        MVD_NextFrag_Reset();
        /* Demo analytics / item-timer lifecycle is now ticked from
         * CL_Frame via DA_TickDemoPlayback() so it runs independently
         * of DP_Draw's `cl_demoplayer_overlay` gate.  DO NOT call
         * DA_OnDemoEnd here — it would double-fire the cleanup. */
        /* Q2PRO-X: playback ended — restore the user's live-game
         * `s_volume` that was saved at demo-start. No-op if no
         * override was active. */
        dp_restore_demo_volume();
        return;
    }

    /* MVD POV gun diagnostics — evaluate once per frame (outside
     * the visibility gate so the one-shot console diagnostic
     * fires even when the user has autohidden the overlay) and
     * fire the console line exactly once per target/demo on
     * transition into UNAVAILABLE. */
    dp_mvd_gun_emit_console_once(dp_get_mvd_gun_status(mode));

    /* Patch-3b Round-2: next-frag pre-scan. Trigger on EVERY
     * MVD tick (not just on `was_playing` edge) because Q2PRO
     * supports seamless demo-to-demo transitions via `mvdplay`
     * that DO NOT pass through mode=NONE — the overlay never
     * sees the edge, so if we only keyed on it the timeline
     * from the previous demo would linger and the director
     * would chase players who don't exist in the new demo
     * ([MVD] No players matching 'X'). OnDemoStart is path-
     * keyed: it's a no-op when the path hasn't changed, so
     * calling every frame is cheap (single string compare).
     *
     * Must run BEFORE `dp_director_tick` so the very first tick
     * with `next frag` armed sees the populated timeline
     * (otherwise the tick fires a spurious "unavailable"
     * warning before the scan even starts).
     *
     * Pass the FULL demo path, not the basename —
     * `dp_current_demo_filename()` returns the leaf name (good
     * for display), but the pre-scan needs the
     * quake-path form to re-open the file. */
    if (mode == DP_MODE_MVD2) {
        const char *full = MVD_GetCurrentDemoPath();
        if (full && *full)
            MVD_NextFrag_OnDemoStart(full);
    }

    /* Demo analytics / item-timer per-frame tick is now driven from
     * CL_Frame via DA_TickDemoPlayback() (independent of
     * `cl_demoplayer_overlay` state).  DO NOT call DA_OnDemoFrame
     * here — it would double-fire the scan trigger. */

    /* Q2PRO-X Patch-3b: MVD director tick. Runs every frame while
     * MVD is active so the armed mode re-evaluates its candidate
     * and dispatches a chase command when the target changes.
     * No-op for non-MVD playback. */
    dp_director_tick(mode);

    /* ---- VISUAL OVERLAY ONLY PAST HERE ----
     * Everything above (mode detect, playlist tick, next-frag pre-scan, Director
     * tick, end-of-demo teardown) is backend and runs regardless of overlay
     * visibility. From here down is the visible player panel, hit-testing,
     * autohide visuals and UI-only controls — gated on cl_demoplayer_overlay.
     * The backend already ran this frame, so the Director is never double-run. */
    if (!cl_demoplayer_overlay || cl_demoplayer_overlay->integer == 0)
        return;

    if (!dp_was_playing) {
        /* Playback just began. Player is visible; autohide timer
         * starts now. */
        dp_hidden           = false;
        dp_visible_since_ms = Sys_Milliseconds();
        dp_was_playing      = true;
        /* Q2PRO-X: stash live-game `s_volume` and overlay the
         * user's demo-volume choice — only during playback, so
         * in-game audio level stays untouched. Restored at the
         * mode=NONE branch above. */
        dp_apply_demo_volume();
    }

    /* One-shot opportunistic metadata refresh for DI_FLAG_PARTIAL
     * entries. Trigger when live state has actually stabilised
     * (frame > 0 and we have a map name) so the values we're about
     * to write back — map / mod / players — are genuinely present.
     * Gated by per-source latch (file-scope
     * `dp_refreshed_for_source`) so we only try once per playback
     * session; `DI_TryRefreshPartialFromLive` itself is idempotent
     * and a no-op on non-partial entries. */
    {
        /* Bind live facts to the exact file, including same-name recordings. */
        const char *fname = dp_current_demo_source();
        if (frame > 0 && cl.mapname[0] && fname && fname[0] &&
            Q_stricmp(dp_refreshed_for_source, fname) != 0) {
            Q_strlcpy(dp_refreshed_for_source, fname,
                      sizeof(dp_refreshed_for_source));
            DI_TryRefreshPartialFromLive(fname);
        }
    }

    /* Hold-to-repeat for the seek binds. Fires every
     * DP_SEEK_REPEAT_MS (1 s) while `+demo_seek_*` is held. This
     * runs unconditionally while a demo plays, so the binds work
     * the same whether the player is on-screen or autohidden. */
    if (dp_seek_back_held && cls.realtime >= dp_seek_back_next_fire_ms) {
        dp_cmd_seek_rel(-dp_seek_step_sec());
        dp_seek_back_next_fire_ms = cls.realtime + DP_SEEK_REPEAT_MS;
    }
    if (dp_seek_fwd_held && cls.realtime >= dp_seek_fwd_next_fire_ms) {
        dp_cmd_seek_rel(dp_seek_step_sec());
        dp_seek_fwd_next_fire_ms = cls.realtime + DP_SEEK_REPEAT_MS;
    }

    dp_update_duration_estimate(progress, frame);

    /* Autohide. When the player is visible and the user has been
     * idle (no key-down) for longer than the threshold, hide it.
     *
     * Active interaction — any open popover, a drag in progress,
     * or a seek-repeat bind being held — counts as live use.
     * Reset the idle baseline every frame while that's true so
     * the threshold never expires under the user's hand. When the
     * popover closes / drag ends, the timer naturally starts
     * counting from THAT moment (not from the last key press). */
    bool interactive_busy =
        dp_pov_chooser_open      ||
        dp_pl_chooser_open       ||
        dp_director_chooser_open ||
        dp_gun_chooser_open      ||
        dp_skins_chooser_open    ||
        dp_tscale_chooser_open   ||
        dp_volume_chooser_open   ||
        dp_ana_chooser_open      ||
        dp_trail_chooser_open    ||
        dp_items_chooser_open    ||
        dp_dragging_seek         ||
        dp_tscale_dragging       ||
        dp_volume_dragging       ||
        dp_seek_back_held        ||
        dp_seek_fwd_held         ||
        /* Q2PRO-X: pause autohide while the demo browser is open on
         * top of the overlay — otherwise the 5-second idle timer
         * fires underneath and the user sees the overlay "disappear"
         * the moment they dismiss the browser. Same fix would apply
         * to any other full-screen overlay that covers the player
         * (CB / SB); demo browser is the one the user hits from the
         * overlay's own browse shortcut. */
        DB_IsActive();
    if (interactive_busy)
        dp_visible_since_ms = Sys_Milliseconds();

    if (!dp_hidden && !interactive_busy) {
        int idle_sec = cl_demoplayer_overlay_autohide_sec
            ? cl_demoplayer_overlay_autohide_sec->integer : 0;
        if (idle_sec > 0) {
            unsigned elapsed_ms = Sys_Milliseconds() - dp_visible_since_ms;
            if (elapsed_ms >= (unsigned)(idle_sec * 1000)) {
                dp_hidden = true;
            }
        }
    }

    /* Visibility just changed → let the input layer re-evaluate
     * the cursor grab. IN_Shouldgrab queries DP_IsActive(). */
    bool visible_now = !dp_hidden;
    if (visible_now != dp_was_visible) {
        dp_was_visible = visible_now;
        IN_Activate();
    }

    /* Layout + alpha computed here (BEFORE the dp_hidden gate) so
     * the item strip — which is an information readout, not a UI
     * control — can keep rendering when the overlay auto-hides.
     * Mode 2 = strip-only would otherwise disappear with the bar. */
    dp_compute_layout(hud_width, hud_height, mode);
    int a8 = dp_effective_alpha_u8();

    R_ClearColor();
    R_SetAlpha(1.0f);

    dp_draw_item_strip(a8, font_pic);

    if (dp_hidden)
        return;

    dp_draw_player(progress, paused, frame, mode, a8, font_pic);
    if (a8) AH_PickBox(AH_PLAYER,(vrect_t){dp_bar_x,dp_bar_y,dp_bar_w,dp_bar_h},hud_width,hud_height);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

bool cl_demoplayer_overlay_is_enabled(void)
{
    return cl_demoplayer_overlay &&
           cl_demoplayer_overlay->integer != 0;
}

bool cl_demoplayer_hide_draws_during_playback(void)
{
    /* Queried from screen.c before iterating the `draw` object list.
     * True only when the user has opted in AND a demo is actively
     * playing. Gate relies on the same `dp_detect_mode` signal the
     * overlay itself uses, so the "hide draws" behaviour and the
     * overlay visibility stay in sync with the engine's idea of
     * "is a demo playing right now". */
    if (!cl_demoplayer_hide_draws || !cl_demoplayer_hide_draws->integer)
        return false;
    return dp_detect_mode(NULL, NULL, NULL) != DP_MODE_NONE;
}

bool DP_IsActive(void)
{
    /* True whenever the overlay is enabled, a demo is playing,
     * and the player is currently visible (not autohidden).
     * Being "active" means the overlay owns the mouse: cursor is
     * released so the user can click buttons, clicks route through
     * DP_KeyEvent, keys are swallowed so game binds don't fire.
     *
     * When a menu or chat-message prompt is open, those own input
     * — the overlay must NOT claim to be active or keys destined
     * for the menu get swallowed. (Console is handled separately
     * in keys.c: the dispatch routes only mouse buttons to DP
     * while console is open so the gear / [X] stay clickable on
     * top of the console overlay.) */
    if (dp_hidden) return false;
    if (cls.key_dest & (KEY_MENU | KEY_MESSAGE)) return false;
    if (!cl_demoplayer_overlay || cl_demoplayer_overlay->integer == 0)
        return false;
    return dp_detect_mode(NULL, NULL, NULL) != DP_MODE_NONE;
}

static void dp_show_player(void)
{
    /* Bring the player back on screen and release the cursor.
     * No demo-state gate — if no demo is playing, DP_Draw will
     * still early-return and the input layer will ignore DP on
     * its own. Closing the console/menu mirrors the SB/CB/DB
     * contract — they expect to be the only open UI when they
     * take over the cursor. */
    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU))
            UI_OpenMenu(UIMENU_MAIN);
        else
            Con_Close(true);
    }
    dp_hidden           = false;
    dp_dragging_seek    = false;
    dp_visible_since_ms = Sys_Milliseconds();
    IN_Activate();
}

static void dp_hide_player(void)
{
    /* Hide the player and return the cursor to the game. Matches
     * the autohide-expiry end state. */
    dp_hidden           = true;
    dp_dragging_seek    = false;
    dp_pl_chooser_open  = false;
    dp_pov_chooser_open = false;
    IN_Activate();
}

static int dp_seek_step_sec(void)
{
    int v = cl_demoplayer_overlay_seek_step_sec
          ? cl_demoplayer_overlay_seek_step_sec->integer : 10;
    if (v < 1)    v = 1;
    if (v > 3600) v = 3600;
    return v;
}

static int dp_seek_jump_sec(void)
{
    int v = cl_demoplayer_overlay_seek_jump_sec
          ? cl_demoplayer_overlay_seek_jump_sec->integer : 50;
    if (v < 1)    v = 1;
    if (v > 3600) v = 3600;
    return v;
}

bool DP_KeyEvent(int key, bool down)
{
    if (!DP_IsActive()) return false;
    if (!down) {
        if (dp_dragging_seek && key == K_MOUSE1) {
            /* Commit the drag: apply the final seek position. */
            dp_dragging_seek = false;
            dp_cmd_seek_percent(dp_drag_progress * 100.0f);
            return true;
        }
        if (dp_tscale_dragging && key == K_MOUSE1) {
            dp_tscale_dragging = false;
            return true;
        }
        if (dp_volume_dragging && key == K_MOUSE1) {
            dp_volume_dragging = false;
            return true;
        }
        return true;
    }

    int hx, hy;
    dp_get_hud_mouse(&hx, &hy);

    switch (key) {
    case K_ESCAPE:
        /* Any open popover gets first shot at Esc — dismissing a
         * popover shouldn't leave the player entirely. */
        if (dp_pov_chooser_open) {
            dp_pov_chooser_open = false;
            return true;
        }
        if (dp_director_chooser_open) {
            dp_director_chooser_open = false;
            return true;
        }
        if (dp_gun_chooser_open) {
            dp_gun_chooser_open = false;
            return true;
        }
        if (dp_skins_chooser_open) {
            dp_skins_chooser_open = false;
            return true;
        }
        if (dp_tscale_chooser_open) {
            dp_tscale_chooser_open = false;
            return true;
        }
        if (dp_volume_chooser_open) {
            dp_volume_chooser_open = false;
            return true;
        }
        if (dp_ana_chooser_open) {
            dp_ana_chooser_open = false;
            return true;
        }
        if (dp_trail_chooser_open) {
            dp_trail_chooser_open = false;
            return true;
        }
        if (dp_items_chooser_open) {
            dp_items_chooser_open = false;
            return true;
        }
        /* Playlist chooser swallows Esc next so the user can
         * dismiss it without leaving the player. Only when all
         * popovers are closed does ESC fall through to the
         * hardcoded menu opener. */
        if (PL_IsActive() && dp_pl_chooser_open) {
            dp_pl_chooser_open = false;
            return true;
        }
        /* All popovers closed — open the in-game menu explicitly.
         * Equivalent to what the hardcoded ESC handler in keys.c
         * does at the `cls.state >= ca_active` branch, but called
         * here directly so we don't depend on the fall-through
         * routing.  At least one MVD broadcast playback path was
         * observed where returning false here did not result in
         * the menu opening; the symptom was "ESC does nothing
         * during MVD2 demo playback" plus the demo failing to
         * autopause because cl_autopause never saw KEY_MENU.
         *
         * Once the menu opens, cl_autopause sets cl_paused=1 →
         * CL_CheckForPause's MVD_IsDemoPlaying() gate propagates
         * to sv_paused=1 → S_PauseAllChannels(true) freezes audio. */
        UI_OpenMenu(UIMENU_GAME);
        return true;
    case K_UPARROW:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(-1);
        return true;
    case K_DOWNARROW:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(1);
        return true;
    case K_PGUP:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(-max(1, dp_pov_visible_rows));
        return true;
    case K_PGDN:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(max(1, dp_pov_visible_rows));
        return true;
    case K_MWHEELUP:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(-3);
        return true;
    case K_MWHEELDOWN:
        if (dp_pov_chooser_open)
            dp_pov_scroll_by(3);
        return true;
    case K_LEFTARROW:
        /* Ctrl+Left during an active playlist = previous item.
         * Same contract the +demo_seek_back bind path uses; this
         * direct-key fallback catches the case where the user
         * hasn't bound LEFTARROW to the +cmd and still wants the
         * modifier to work inside the player overlay. */
        if (Key_IsDown(K_CTRL) && PL_IsActive()) {
            PL_Prev();
            return true;
        }
        dp_cmd_seek_rel(-dp_seek_step_sec());
        return true;
    case K_RIGHTARROW:
        if (Key_IsDown(K_CTRL) && PL_IsActive()) {
            PL_Next();
            return true;
        }
        dp_cmd_seek_rel(dp_seek_step_sec());
        return true;
    case K_SPACE:
        dp_cmd_play_pause();
        return true;
    case K_MOUSE1: {
        /* Q2PRO-X Patch-3a POV chooser — handled first so the
         * popover, if open, captures clicks that visually sit
         * over other chrome but belong to it. The MVD-mode
         * check lives implicitly in `dp_btn_pov_x >= 0`: the
         * layout step only sets that rect while the player is
         * currently rendering MVD chrome. */
        if (dp_pov_chooser_open &&
            dp_pov_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_pov_chooser_x, dp_pov_chooser_y,
                        dp_pov_chooser_w, dp_pov_chooser_h)) {
            /* Close button in the top-right first — before the
             * row hit-test, otherwise a click on the close cell
             * would be treated as selecting row 0. */
            if (dp_popup_close_hit(hx, hy, dp_pov_chooser_x,
                                   dp_pov_chooser_y, dp_pov_chooser_w)) {
                dp_pov_chooser_open = false;
                return true;
            }
            /* Re-derive the same sorted raw+display rows the
             * draw pass saw so the clicked index maps to the
             * correct raw MVD name. `MVD_SetChaseTarget` MUST
             * be called with the raw name — sanitising it would
             * break the target lookup inside the MVD game
             * layer. */
            dp_pov_row_t rows[MAX_CLIENTS];
            int n = dp_build_pov_rows(rows, MAX_CLIENTS);
            int visible = dp_pov_visible_count(n);
            dp_pov_total_rows = n;
            dp_pov_visible_rows = visible;
            dp_pov_clamp_scroll(n, visible);

            /* A click in the visible scrollbar lane jumps the compact
             * list to the corresponding range and keeps the chooser open.
             * Row hit-testing below excludes this lane. */
            if (dp_pov_scroll_track_h > 0 &&
                dp_point_in(hx, hy,
                            dp_pov_scroll_track_x, dp_pov_scroll_track_y,
                            dp_pov_scroll_track_w, dp_pov_scroll_track_h)) {
                int max_scroll = max(0, n - visible);
                int travel = dp_pov_scroll_track_h - dp_pov_scroll_thumb_h;
                int rel = hy - dp_pov_scroll_track_y
                        - dp_pov_scroll_thumb_h / 2;
                rel = Q_clip(rel, 0, max(0, travel));
                dp_pov_scroll = travel > 0
                              ? rel * max_scroll / travel : 0;
                dp_pov_clamp_scroll(n, visible);
                return true;
            }

            int local_y = hy - (dp_pov_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < visible && n > 0) {
                int row_index = dp_pov_scroll + row;
                MVD_SetChaseTarget(rows[row_index].raw);
                /* Manual POV pick — pause any armed director so
                 * the user's choice sticks. Director resumes
                 * automatically after the cooldown expires. */
                dp_director_mark_manual_override();
            }
            dp_pov_chooser_open = false;
            return true;
        }
        /* Click outside an open POV chooser closes it and
         * lets the click potentially hit something
         * underneath. */
        if (dp_pov_chooser_open) {
            dp_pov_chooser_open = false;
            /* fall through */
        }
        /* Director chooser row click — map y to mode index,
         * write the cvar, close the popover. */
        if (dp_director_chooser_open &&
            dp_director_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_director_chooser_x,
                        dp_director_chooser_y,
                        dp_director_chooser_w,
                        dp_director_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_director_chooser_x,
                                   dp_director_chooser_y,
                                   dp_director_chooser_w)) {
                dp_director_chooser_open = false;
                return true;
            }
            int local_y = hy - (dp_director_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < DP_DIR_COUNT)
                dp_director_set_mode(row);
            dp_director_chooser_open = false;
            return true;
        }
        if (dp_director_chooser_open) {
            dp_director_chooser_open = false;
            /* fall through — outside-click closes without
             * consuming so underlying widgets still get hit. */
        }
        /* POV pill toggle — active only while the layout has
         * a live POV rect (i.e. MVD playback). Hit-test uses the
         * MVD row Y now that the pill lives below the transport
         * buttons on the separate MVD control row. */
        if (dp_btn_pov_x >= 0 && dp_mvd_row_y >= 0 &&
            dp_point_in(hx, hy, dp_btn_pov_x, dp_mvd_row_y,
                        dp_btn_pov_w, dp_btn_h)) {
            dp_pov_chooser_open = !dp_pov_chooser_open;
            /* If we just opened POV, close any other popover so
             * they don't stack. */
            if (dp_pov_chooser_open) {
                dp_pov_reveal_current();
                dp_pl_chooser_open      = false;
                dp_director_chooser_open = false;
                dp_tscale_chooser_open   = false;
                dp_volume_chooser_open   = false;
            }
            /* Manual POV picker press itself counts as manual
             * override — see the chase-target click below for
             * the actual selection edge. Opening the chooser
             * doesn't commit a choice so we don't pause the
             * director here yet. */
            return true;
        }
        /* Director pill toggle — opens / closes the Director
         * popover. Visual family matches POV. */
        if (dp_btn_director_x >= 0 && dp_mvd_row_y >= 0 &&
            dp_point_in(hx, hy, dp_btn_director_x, dp_mvd_row_y,
                        dp_btn_director_w, dp_btn_h)) {
            dp_director_chooser_open = !dp_director_chooser_open;
            if (dp_director_chooser_open) {
                dp_pov_chooser_open = false;
                dp_pl_chooser_open  = false;
                dp_tscale_chooser_open  = false;
                dp_volume_chooser_open  = false;
            }
            return true;
        }

        /* Q2PRO-X Patch-2 playlist cluster — handled first so
         * the chooser popover, if open, captures clicks that
         * visually sit over other chrome but belong to it. */
        if (PL_IsActive() && dp_pl_chooser_open &&
            dp_pl_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_pl_chooser_x, dp_pl_chooser_y,
                        dp_pl_chooser_w, dp_pl_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_pl_chooser_x,
                                   dp_pl_chooser_y, dp_pl_chooser_w)) {
                dp_pl_chooser_open = false;
                return true;
            }
            /* Jump-to-item: derive the queue index the same way
             * the draw code did. */
            int total = PL_Length();
            int max_visible = 10;
            int visible = total < max_visible ? total : max_visible;
            int cursor = PL_Position() - 1;
            int first = cursor - visible / 2;
            if (first + visible > total) first = total - visible;
            if (first < 0) first = 0;
            int local_y = hy - (dp_pl_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < visible) {
                int qi = first + row;
                if (qi >= 0 && qi < total && qi != cursor) {
                    PL_JumpTo(qi);
                }
            }
            dp_pl_chooser_open = false;
            return true;
        }
        /* Click outside an open chooser closes it without
         * consuming the click (the user probably meant to hit
         * something underneath). */
        if (PL_IsActive() && dp_pl_chooser_open) {
            dp_pl_chooser_open = false;
            /* fall through so the click can hit another widget */
        }
        if (PL_IsActive() && dp_btn_pl_prev_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_pl_prev_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            PL_Prev();
            return true;
        }
        if (PL_IsActive() && dp_btn_pl_next_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_pl_next_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            PL_Next();
            return true;
        }
        if (PL_IsActive() && dp_btn_pl_list_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_pl_list_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_pl_chooser_open = !dp_pl_chooser_open;
            return true;
        }

        /* Close [X] button — hide the player. Matches autohide
         * end state; the player comes back on the next key
         * press. */
        if (dp_point_in(hx, hy, dp_btn_close_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_hide_player();
            return true;
        }
        /* Browser shortcut. */
        if (dp_btn_browse_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_browse_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_open_browser_shortcut();
            return true;
        }
        /* Settings gear. */
        if (dp_btn_gear_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_gear_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_open_settings_menu();
            return true;
        }
        /* Q2PRO-X: three extra settings-menu launchers —
         * visibility highlights, particles & effect visibility,
         * visual FX. Same hide-then-pushmenu pattern as the
         * gear. */
        if (dp_point_in(hx, hy, dp_btn_vis_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_open_named_menu("q2prox_vis");
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_pfx_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_open_named_menu("g_particles");
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_vfx_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_open_named_menu("q2prox_vfx");
            return true;
        }
        /* Q2PRO-X: demo-playback override pills — popover row
         * click. Check the open popover FIRST so its row click
         * maps to the right cvar before the pill-toggle case
         * below sees the click. */
        if (dp_gun_chooser_open &&
            dp_gun_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_gun_chooser_x, dp_gun_chooser_y,
                        dp_gun_chooser_w, dp_gun_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_gun_chooser_x,
                                   dp_gun_chooser_y, dp_gun_chooser_w)) {
                dp_gun_chooser_open = false;
                return true;
            }
            int local_y = hy - (dp_gun_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < 2 && cl_demoplayer_gun)
                Cvar_SetInteger(cl_demoplayer_gun, row, FROM_CONSOLE);
            dp_gun_chooser_open = false;
            return true;
        }
        if (dp_gun_chooser_open) {
            dp_gun_chooser_open = false;   /* click outside closes */
        }
        if (dp_skins_chooser_open &&
            dp_skins_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_skins_chooser_x, dp_skins_chooser_y,
                        dp_skins_chooser_w, dp_skins_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_skins_chooser_x,
                                   dp_skins_chooser_y, dp_skins_chooser_w)) {
                dp_skins_chooser_open = false;
                return true;
            }
            int local_y = hy - (dp_skins_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < 2 && cl_demoplayer_noskins)
                Cvar_SetInteger(cl_demoplayer_noskins, row, FROM_CONSOLE);
            dp_skins_chooser_open = false;
            return true;
        }
        if (dp_skins_chooser_open) {
            dp_skins_chooser_open = false;
        }
        /* Analytics mode popover click — row N sets
         * cl_demo_analytics_mode, bottom row opens settings menu. */
        if (dp_ana_chooser_open &&
            dp_ana_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_ana_chooser_x, dp_ana_chooser_y,
                        dp_ana_chooser_w, dp_ana_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_ana_chooser_x,
                                   dp_ana_chooser_y, dp_ana_chooser_w)) {
                dp_ana_chooser_open = false;
                return true;
            }
            int local_y = hy - (dp_ana_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < 5) {
                DA_SetMode(row);
            } else if (row == 5) {
                dp_open_named_menu("q2prox_demoanalytics");
            }
            dp_ana_chooser_open = false;
            return true;
        }
        if (dp_ana_chooser_open) {
            dp_ana_chooser_open = false;
        }
        /* Trail lifetime popover click — row N sets
         * cl_demo_analytics_world_lifetime_sec from the preset
         * ladder, bottom row opens settings. */
        if (dp_trail_chooser_open &&
            dp_trail_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_trail_chooser_x, dp_trail_chooser_y,
                        dp_trail_chooser_w, dp_trail_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_trail_chooser_x,
                                   dp_trail_chooser_y, dp_trail_chooser_w)) {
                dp_trail_chooser_open = false;
                return true;
            }
            static const float ladder[5] = { 0.0f, 3.0f, 5.0f, 10.0f, 30.0f };
            int local_y = hy - (dp_trail_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            if (row >= 0 && row < 5) {
                cvar_t *tc = Cvar_FindVar("cl_demo_analytics_world_lifetime_sec");
                if (tc) Cvar_SetValue(tc, ladder[row], FROM_CONSOLE);
            } else if (row == 5) {
                dp_open_named_menu("q2prox_demoanalytics");
            }
            dp_trail_chooser_open = false;
            return true;
        }
        if (dp_trail_chooser_open) {
            dp_trail_chooser_open = false;
        }
        /* Items timer popover click — rows 0–3 set the mode cvar,
         * row 4 opens the settings menu. */
        if (dp_items_chooser_open &&
            dp_items_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_items_chooser_x, dp_items_chooser_y,
                        dp_items_chooser_w, dp_items_chooser_h)) {
            if (dp_popup_close_hit(hx, hy, dp_items_chooser_x,
                                   dp_items_chooser_y, dp_items_chooser_w)) {
                dp_items_chooser_open = false;
                return true;
            }
            int local_y = hy - (dp_items_chooser_y + dp_pad);
            int row = local_y / dp_row_h;
            cvar_t *iv = Cvar_FindVar("cl_demo_item_timers_world");
            if (row >= 0 && row < 4) {
                if (iv) Cvar_SetInteger(iv, row, FROM_MENU);
            } else if (row == 4) {
                dp_open_named_menu("q2prox_demoitemtimers");
            }
            dp_items_chooser_open = false;
            return true;
        }
        if (dp_items_chooser_open) {
            dp_items_chooser_open = false;
        }
        /* Timescale popover click — reset button first, then
         * slider track. Slider drag continuation is in
         * DP_MouseEvent via dp_tscale_dragging. */
        if (dp_tscale_chooser_open &&
            dp_tscale_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_tscale_chooser_x, dp_tscale_chooser_y,
                        dp_tscale_chooser_w, dp_tscale_chooser_h)) {
            int x = dp_tscale_chooser_x;
            int y = dp_tscale_chooser_y;
            int width = dp_tscale_chooser_w;
            /* Top-right close button. */
            if (dp_popup_close_hit(hx, hy, x, y, width)) {
                dp_tscale_chooser_open = false;
                return true;
            }
            /* Reset button rect (mirror the draw pass). */
            int rst_w = dp_font_w * 5;
            int rst_x = x + width - dp_pad - rst_w;
            int rst_y = y + dp_pad + dp_row_h + 2;
            int rst_h = dp_row_h - 4;
            if (dp_point_in(hx, hy, rst_x, rst_y, rst_w, rst_h)) {
                dp_tscale_write(DP_TSCALE_DEF);
                return true;
            }
            /* Slider track — click or start drag. */
            int track_x = x + dp_pad;
            int track_w = width - dp_pad * 2 - dp_font_w * 6;
            int track_y = y + dp_pad + dp_row_h + dp_font_h / 2;
            int track_h = dp_max_i(4, dp_font_h / 2);
            int hit_y = track_y - track_h;
            int hit_h = track_h * 3;
            if (hy >= hit_y && hy < hit_y + hit_h &&
                hx >= track_x && hx < track_x + track_w) {
                float frac = (float)(hx - track_x) / (float)(track_w > 0 ? track_w : 1);
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                dp_tscale_write(dp_tscale_from_fraction(frac));
                dp_tscale_dragging = true;
            }
            return true;   /* swallow inside-popover clicks */
        }
        if (dp_tscale_chooser_open) {
            /* Outside-popover click closes it, doesn't consume. */
            dp_tscale_chooser_open = false;
        }
        /* Q2PRO-X: volume popover click — mirror of tscale. */
        if (dp_volume_chooser_open &&
            dp_volume_chooser_w > 0 &&
            dp_point_in(hx, hy, dp_volume_chooser_x, dp_volume_chooser_y,
                        dp_volume_chooser_w, dp_volume_chooser_h)) {
            int x = dp_volume_chooser_x;
            int y = dp_volume_chooser_y;
            int width = dp_volume_chooser_w;
            if (dp_popup_close_hit(hx, hy, x, y, width)) {
                dp_volume_chooser_open = false;
                return true;
            }
            int rst_w = dp_font_w * 5;
            int rst_x = x + width - dp_pad - rst_w;
            int rst_y = y + dp_pad + dp_row_h + 2;
            int rst_h = dp_row_h - 4;
            if (dp_point_in(hx, hy, rst_x, rst_y, rst_w, rst_h)) {
                dp_volume_write(DP_VOLUME_DEF);
                return true;
            }
            int track_x = x + dp_pad;
            int track_w = width - dp_pad * 2 - dp_font_w * 6;
            int track_y = y + dp_pad + dp_row_h + dp_font_h / 2;
            int track_h = dp_max_i(4, dp_font_h / 2);
            int hit_y = track_y - track_h;
            int hit_h = track_h * 3;
            if (hy >= hit_y && hy < hit_y + hit_h &&
                hx >= track_x && hx < track_x + track_w) {
                float frac = (float)(hx - track_x) / (float)(track_w > 0 ? track_w : 1);
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                dp_volume_write(dp_volume_from_fraction(frac));
                dp_volume_dragging = true;
            }
            return true;
        }
        if (dp_volume_chooser_open) {
            dp_volume_chooser_open = false;
        }
        /* Pill toggles — click opens / closes the respective
         * popover. Mutually exclusive so choosers don't stack. */
        if (dp_point_in(hx, hy, dp_btn_gun_x, dp_btn_row_y,
                        dp_btn_gun_w, dp_btn_h)) {
            dp_gun_chooser_open = !dp_gun_chooser_open;
            if (dp_gun_chooser_open) {
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
                dp_volume_chooser_open    = false;
            }
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_skins_x, dp_btn_row_y,
                        dp_btn_skins_w, dp_btn_h)) {
            dp_skins_chooser_open = !dp_skins_chooser_open;
            if (dp_skins_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
                dp_volume_chooser_open    = false;
            }
            return true;
        }
        /* Analytics pill — opens the 6-row popover.
         * Available on both .mvd2 (full pre-scan) and .dm2 (live
         * POV-only sampling — traffic dots for the recorded player
         * still meaningful). The `>= 0` guard is defensive — layout
         * does not currently zero this rect, but a future format
         * may. */
        if (dp_btn_ana_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_ana_x, dp_btn_row_y,
                        dp_btn_ana_w, dp_btn_h)) {
            dp_ana_chooser_open = !dp_ana_chooser_open;
            if (dp_ana_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
                dp_volume_chooser_open    = false;
                dp_trail_chooser_open     = false;
                dp_items_chooser_open     = false;
            }
            return true;
        }
        /* Trail pill — opens the 6-row lifetime preset popover.
         * Available on both .mvd2 and .dm2 — controls particle
         * lifetime regardless of sample source. Defensive `>= 0`
         * guard mirrors the ana pill. */
        if (dp_btn_trail_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_trail_x, dp_btn_row_y,
                        dp_btn_trail_w, dp_btn_h)) {
            dp_trail_chooser_open = !dp_trail_chooser_open;
            if (dp_trail_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
                dp_volume_chooser_open    = false;
                dp_ana_chooser_open       = false;
                dp_items_chooser_open     = false;
            }
            return true;
        }
        /* Items pill — opens the 5-row mode popover.
         * Hidden on .dm2 (timer cache has no pre-scan source). */
        if (dp_btn_items_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_items_x, dp_btn_row_y,
                        dp_btn_items_w, dp_btn_h)) {
            dp_items_chooser_open = !dp_items_chooser_open;
            if (dp_items_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
                dp_volume_chooser_open    = false;
                dp_ana_chooser_open       = false;
                dp_trail_chooser_open     = false;
            }
            return true;
        }
        /* Timescale button toggle. */
        if (dp_point_in(hx, hy, dp_btn_tscale_x, dp_btn_row_y,
                        dp_btn_tscale_w, dp_btn_h)) {
            dp_tscale_chooser_open = !dp_tscale_chooser_open;
            if (dp_tscale_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_volume_chooser_open    = false;
            }
            return true;
        }
        /* Volume button toggle — mirror of tscale. */
        if (dp_btn_volume_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_volume_x, dp_btn_row_y,
                        dp_btn_volume_w, dp_btn_h)) {
            dp_volume_chooser_open = !dp_volume_chooser_open;
            if (dp_volume_chooser_open) {
                dp_gun_chooser_open       = false;
                dp_skins_chooser_open     = false;
                dp_pov_chooser_open       = false;
                dp_director_chooser_open  = false;
                dp_pl_chooser_open        = false;
                dp_tscale_chooser_open    = false;
            }
            return true;
        }
        /* Transport buttons: big jump and small step. */
        if (dp_point_in(hx, hy, dp_btn_back_jump_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_cmd_seek_rel(-dp_seek_jump_sec());
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_back_step_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_cmd_seek_rel(-dp_seek_step_sec());
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_playpause_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_cmd_play_pause();
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_fwd_step_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_cmd_seek_rel(dp_seek_step_sec());
            return true;
        }
        if (dp_point_in(hx, hy, dp_btn_fwd_jump_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            dp_cmd_seek_rel(dp_seek_jump_sec());
            return true;
        }
        /* Stop button — drop playlist queue if any, disconnect
         * (terminates the current demo), then open the modern
         * browser so the user lands somewhere useful. Works for
         * both single-demo and queue playback. */
        if (dp_btn_stop_x >= 0 &&
            dp_point_in(hx, hy, dp_btn_stop_x, dp_btn_row_y,
                        dp_btn_w, dp_btn_h)) {
            PL_Clear();
            dp_hide_player();
            Cbuf_AddText(&cmd_buffer, "disconnect\n");
            Cbuf_AddText(&cmd_buffer, "demo_browser_open\n");
            return true;
        }
        if (dp_btn_chase_x >= 0 && dp_mvd_row_y >= 0 &&
            dp_point_in(hx, hy, dp_btn_chase_x, dp_mvd_row_y,
                        dp_btn_w * 2, dp_btn_h)) {
            dp_cmd_chase_toggle();
            /* `chase` cycles the chase target — treat it as a
             * manual POV override so an armed director doesn't
             * immediately snap back on the next tick. */
            dp_director_mark_manual_override();
            return true;
        }
        if (dp_btn_score_x >= 0 && dp_mvd_row_y >= 0 &&
            dp_point_in(hx, hy, dp_btn_score_x, dp_mvd_row_y,
                        dp_btn_w * 2, dp_btn_h)) {
            dp_cmd_score();
            return true;
        }
        /* Timeline drag start. */
        if (dp_point_in(hx, hy, dp_tl_x, dp_tl_y - 4,
                        dp_tl_w, dp_tl_h + 8)) {
            dp_dragging_seek = true;
            float f = (float)(hx - dp_tl_x) / (float)dp_tl_w;
            if (f < 0) f = 0;
            if (f > 1) f = 1;
            dp_drag_progress = f;
            return true;
        }
        return true;
    }
    default:
        /* Swallow all other keys so game binds (move / attack /
         * weapon switch etc.) never fire while the overlay owns the
         * input — same contract demo_browser uses at
         * demo_browser.c's `default: return true`. */
        return true;
    }
}

bool DP_PlaybackTransportKeyEvent(int key, bool down)
{
    if (key != K_SPACE)
        return false;
    if (cls.key_dest & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
        return false;
    if (!cl_demoplayer_overlay || cl_demoplayer_overlay->integer == 0)
        return false;
    if (dp_detect_mode(NULL, NULL, NULL) == DP_MODE_NONE)
        return false;

    if (down)
        dp_cmd_play_pause();
    return true;
}

bool DP_CharEvent(int ch)
{
    (void)ch;
    return false;   /* no text input in the player overlay */
}

void DP_MouseEvent(int x, int y)
{
    /* Position-tracking only. Do NOT reset the autohide timer
     * here — WM_MOUSEMOVE fires constantly during gameplay mouse
     * capture (engine warps the cursor back to center every frame)
     * and raw-input sensor noise delivers ±1-pixel deltas even
     * when the physical device is motionless. Either would starve
     * the 5-second autohide timer forever. */
    dp_mouse_px = x;
    dp_mouse_py = y;

    if (!DP_IsActive()) return;

    if (dp_dragging_seek) {
        int hx, hy;
        dp_get_hud_mouse(&hx, &hy);
        float f = (float)(hx - dp_tl_x) / (float)dp_tl_w;
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        dp_drag_progress = f;
    }
    /* Timescale slider drag — extend while Mouse1 stays held over
     * the popover's track. Closed / mouse-up is handled by the
     * Mouse1-up path in DP_KeyEvent which clears dp_tscale_dragging. */
    if (dp_tscale_dragging && dp_tscale_chooser_open) {
        int hx, hy;
        dp_get_hud_mouse(&hx, &hy);
        int track_x = dp_tscale_chooser_x + dp_pad;
        int track_w = dp_tscale_chooser_w - dp_pad * 2 - dp_font_w * 6;
        if (track_w < 1) track_w = 1;
        float frac = (float)(hx - track_x) / (float)track_w;
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        dp_tscale_write(dp_tscale_from_fraction(frac));
    }
    if (dp_volume_dragging && dp_volume_chooser_open) {
        int hx, hy;
        dp_get_hud_mouse(&hx, &hy);
        int track_x = dp_volume_chooser_x + dp_pad;
        int track_w = dp_volume_chooser_w - dp_pad * 2 - dp_font_w * 6;
        if (track_w < 1) track_w = 1;
        float frac = (float)(hx - track_x) / (float)track_w;
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        dp_volume_write(dp_volume_from_fraction(frac));
    }
}

void DP_NotifyActivity(void)
{
    /* Called from keys.c on every key-down. Only resets the
     * autohide idle timer — never un-hides the player. The user
     * explicitly asked that a hidden player only comes back via
     * its bound toggle key (`demo_player_toggle`) or the menu
     * action ("open interactive player..."), not via any
     * incidental keystroke. */
    if (!dp_hidden) {
        dp_visible_since_ms = Sys_Milliseconds();
    }
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void DP_Open_f(void)    { dp_show_player(); }
static void DP_Close_f(void)   { dp_hide_player(); }
static void DP_Toggle_f(void)
{
    if (dp_hidden)
        dp_show_player();
    else
        dp_hide_player();
}

/* Demo-gated pause: only fires while a demo is actually playing.
 * Safe to bind to keys that are used during live gameplay too
 * (Space = +moveup etc.) — outside demo playback this is a
 * no-op, and the user's normal bind can coexist if both binds
 * target the same key via aliases. */
static void DP_PauseToggle_f(void)
{
    if (dp_detect_mode(NULL, NULL, NULL) == DP_MODE_NONE)
        return;
    Cbuf_AddText(&cmd_buffer, "pause\n");
}

/* `+demo_seek_back` / `+demo_seek_forward`: press-and-hold seek
 * binds. Fire once on key-down and then every DP_SEEK_REPEAT_MS
 * while held. Step size honours
 * `cl_demoplayer_overlay_seek_step_sec`. Only active during demo
 * playback; no-op otherwise. */
static void DP_SeekBackDown_f(void)
{
    if (dp_detect_mode(NULL, NULL, NULL) == DP_MODE_NONE) {
        dp_seek_back_held = false;
        return;
    }
    /* Ctrl + seek-back during an active playlist = previous
     * playlist item, not an in-demo seek. Single-fire on press
     * (no hold-to-repeat): navigating a queue item-by-item
     * should not autorepeat through the whole list. Boundary
     * rule "no-op on first item" lives inside PL_Prev itself. */
    if (Key_IsDown(K_CTRL) && PL_IsActive()) {
        PL_Prev();
        dp_seek_back_held = false;
        return;
    }
    dp_cmd_seek_rel(-dp_seek_step_sec());
    dp_seek_back_held         = true;
    dp_seek_back_next_fire_ms = cls.realtime + DP_SEEK_REPEAT_MS;
}
static void DP_SeekBackUp_f(void)
{
    dp_seek_back_held = false;
}

static void DP_SeekForwardDown_f(void)
{
    if (dp_detect_mode(NULL, NULL, NULL) == DP_MODE_NONE) {
        dp_seek_fwd_held = false;
        return;
    }
    /* Ctrl + seek-forward during an active playlist = next
     * playlist item. See the back-seek variant above for the
     * design rationale. */
    if (Key_IsDown(K_CTRL) && PL_IsActive()) {
        PL_Next();
        dp_seek_fwd_held = false;
        return;
    }
    dp_cmd_seek_rel(dp_seek_step_sec());
    dp_seek_fwd_held         = true;
    dp_seek_fwd_next_fire_ms = cls.realtime + DP_SEEK_REPEAT_MS;
}
static void DP_SeekForwardUp_f(void)
{
    dp_seek_fwd_held = false;
}

/* Q2PRO-X Patch-3b: director cvar front-ends. Lighter-weight
 * than requiring the user to `set cl_demoplayer_mvd_director_mode
 * N` — `demo_director_set leader` reads more naturally and
 * matches the menu / pill wording. */
static void DP_DirectorSet_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: demo_director_set <off|next_frag|quad|penta|leader>\n");
        Com_Printf("Current: %s\n", dp_director_mode_label(dp_director_mode()));
        return;
    }
    int m = dp_director_mode_from_name(Cmd_Argv(1));
    if (m < 0) {
        Com_Printf("demo_director_set: unknown mode \"%s\"\n", Cmd_Argv(1));
        return;
    }
    dp_director_set_mode(m);
}

static void DP_DirectorCycle_f(void)
{
    int m = dp_director_mode();
    m = (m + 1) % DP_DIR_COUNT;
    dp_director_set_mode(m);
    Com_Printf("Director: %s\n", dp_director_mode_label(m));
}

static void DP_DirectorOff_f(void)
{
    dp_director_set_mode(DP_DIR_OFF);
}

/* cvar-changed hook: re-run the skin restriction policy for every
 * active clientinfo so a live toggle of the demo-playback override
 * re-skins the players on screen without a map change. */
static void cl_demoplayer_noskins_changed(cvar_t *self)
{
    CL_OnSkinPolicyChanged();
}

bool DP_HudHandleClick(void)
{
    /* Kept as a safety net for the rare case where DP_IsActive
     * transitions mid-frame and the click reaches this layer
     * instead of DP_KeyEvent. The player itself owns the cursor
     * whenever visible, so in practice DP_KeyEvent catches every
     * click on the [X]. */
    if (dp_hidden)           return false;
    if (dp_btn_close_x <= 0) return false;

    int hx, hy;
    dp_get_hud_mouse(&hx, &hy);
    if (!dp_point_in(hx, hy, dp_btn_close_x, dp_btn_row_y,
                     dp_btn_w, dp_btn_h))
        return false;

    dp_hide_player();
    return true;
}

/* Opt-in source/projection diagnostic; no work during normal playback. */
static void DP_Index_f(void)
{
    dp_refresh_cached_entry();
    Com_Printf("DP_INDEX revision=%u source=%s entry=%s mod=%s players=%s\n",
               dp_last_index_revision, dp_cached_source,
               dp_cached_entry ? dp_cached_entry->path : "(none)",
               dp_cached_entry ? dp_cached_entry->mod : "",
               dp_cached_entry ? dp_cached_entry->players : "");
}

static const cmdreg_t dp_cmds[] = {
    { "demo_player_index",   DP_Index_f },
    { "demo_player_open",    DP_Open_f    },
    { "demo_player_close",   DP_Close_f   },
    { "demo_player_toggle",  DP_Toggle_f  },
    { "demo_pause_toggle",   DP_PauseToggle_f },
    { "+demo_seek_back",     DP_SeekBackDown_f },
    { "-demo_seek_back",     DP_SeekBackUp_f   },
    { "+demo_seek_forward",  DP_SeekForwardDown_f },
    { "-demo_seek_forward",  DP_SeekForwardUp_f   },
    { "demo_director_set",   DP_DirectorSet_f     },
    { "demo_director_cycle", DP_DirectorCycle_f   },
    { "demo_director_off",   DP_DirectorOff_f     },
    { "demo_item_timers_strip_edit",  DP_StripEditCmd_f  },
    { "demo_item_timers_strip_reset", DP_StripResetCmd_f },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Init / shutdown                                                     */
/* ------------------------------------------------------------------ */

void DP_Init(void)
{
    cl_demoplayer_overlay =
        Cvar_Get("cl_demoplayer_overlay", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_overlay_alpha =
        Cvar_Get("cl_demoplayer_overlay_alpha", "0.9",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_overlay_scale =
        Cvar_Get("cl_demoplayer_overlay_scale", "1.2",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Passive-mode autohide. 0 = bar stays visible whenever a
     * demo plays; >0 = hide after that many seconds of real user
     * idle (mouse jitter-filtered, see DP_NotifyActivity). */
    cl_demoplayer_overlay_autohide_sec =
        Cvar_Get("cl_demoplayer_overlay_autohide_sec", "5",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_overlay_show_score =
        Cvar_Get("cl_demoplayer_overlay_show_score", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_overlay_y =
        Cvar_Get("cl_demoplayer_overlay_y", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Seek step / jump: user-tunable per round-1 feedback, defaults
     * 10 and 50 seconds. `<` / `>` use step; `<<` / `>>` use jump.
     * Left / Right arrow keyboard shortcut also uses step. */
    cl_demoplayer_overlay_seek_step_sec =
        Cvar_Get("cl_demoplayer_overlay_seek_step_sec", "10",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_overlay_seek_jump_sec =
        Cvar_Get("cl_demoplayer_overlay_seek_jump_sec", "50",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Item-timer strip — draggable overlay, persistent position/
     * alpha/pillarbox.  Global scope so the UI placement survives
     * across demos and is not demo-visual-profile-specific. */
    cl_demo_item_timers_strip_x =
        Cvar_Get("cl_demo_item_timers_strip_x", "-1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_item_timers_strip_y =
        Cvar_Get("cl_demo_item_timers_strip_y", "-1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_item_timers_strip_alpha =
        Cvar_Get("cl_demo_item_timers_strip_alpha", "0.9",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_item_timers_strip_pillarbox_workspace =
        Cvar_Get("cl_demo_item_timers_strip_pillarbox_workspace", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Demo-playback clutter suppression — default ON. When a demo
     * is playing and this is set, user-supplied `draw` items in
     * SCR_DrawObjects are skipped so cl_timer / cl_lag / cl_ping /
     * etc. don't overlay onto demo viewing. */
    cl_demoplayer_hide_draws =
        Cvar_Get("cl_demoplayer_hide_draws", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Q2PRO-X Patch-3b MVD director mode + lead_sec. Multi-mode
     * shape (not a boolean) because the user selector exposes
     * five states: off, next frag, quad, penta, leader.
     * lead_sec applies only to next_frag but drives the manual-
     * override cooldown for every armed mode — min 3 s. */
    cl_demoplayer_mvd_director_mode =
        Cvar_Get("cl_demoplayer_mvd_director_mode", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_mvd_director_lead_sec =
        Cvar_Get("cl_demoplayer_mvd_director_lead_sec", "3.0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Debug diagnostic for the `next frag` backend.
     *   1 = director-tick decisions + full timeline dump at scan end
     *   2 = also log every obituary the pre-scan accepts / rejects
     * Q2PRO-X convention: all Q2PRO-X-owned cvars live in
     * `baseq2/q2pro-x/q2pro-x.cfg`, NEVER in `q2config.cfg` —
     * so the flag is CVAR_Q2PROXCFG_GLOBAL alone (no CVAR_ARCHIVE,
     * which would additionally attempt to write q2config.cfg — a
     * file many users keep read-only because they load settings
     * from a custom main config like `q2pro_para.cfg`). */
    cl_demoplayer_nextfrag_debug =
        Cvar_Get("cl_demoplayer_nextfrag_debug", "0",
                 CVAR_Q2PROXCFG_GLOBAL);

    /* Q2PRO-X: demo-playback overrides. Archive + global so the
     * picks persist across sessions without touching cl_gun /
     * cl_noskins themselves. Default -1 = "follow the global",
     * i.e. demos behave exactly like live play unless the user
     * picks an override. */
    cl_demoplayer_gun =
        Cvar_Get("cl_demoplayer_gun", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_noskins =
        Cvar_Get("cl_demoplayer_noskins", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Q2PRO-X: demo-playback volume. Default 0.7 matches the
     * engine's `s_volume` default so a fresh config sounds the
     * same as before this feature. At demo start we ask the sound
     * mixer to multiply live `s_volume` by this value via
     * `S_SetVolumeOverride` instead of mutating `s_volume` — see
     * `dp_apply_demo_volume` / `dp_restore_demo_volume`. The
     * `s_volume` cvar itself is never written, so a mid-demo crash /
     * alt+F4 / disconnect can't leak the demo volume into the saved
     * config. */
    cl_demoplayer_volume =
        Cvar_Get("cl_demoplayer_volume", "0.7",
                 CVAR_Q2PROXCFG_GLOBAL);
    cl_demoplayer_volume->changed = cl_demoplayer_volume_changed;
    /* Rebuild every active clientinfo when the user toggles the
     * demo-playback noskins override. Same hook `cl_noskins` uses,
     * so the selector in the player re-skins other clients live
     * instead of waiting for a map change. */
    cl_demoplayer_noskins->changed = cl_demoplayer_noskins_changed;

    Cmd_Register(dp_cmds);
}

void DP_Shutdown(void)
{
    Cmd_Deregister(dp_cmds);
    /* Defense-in-depth: if a demo was playing when shutdown
     * fires, clear the mixer override so nothing lingers. Not
     * strictly necessary — the override is in-memory only and
     * process exit wipes it regardless — but keeps the sound
     * system clean for the `snd_restart` path too. */
    dp_restore_demo_volume();
    dp_hidden              = false;
    dp_dragging_seek       = false;
    dp_est_total_sec       = 0.0f;
}
