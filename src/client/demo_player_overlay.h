/*
 * Q2PRO-X modern demo player overlay.
 *
 * Phase 2 of the demo product family. Sibling of `demo_browser.c`
 * (Phase 1). Reads playback state directly — never calls back into
 * the browser. Presents a modern media-player-style bottom bar with
 * play/pause, seek buttons, draggable timeline, time display, and
 * mode-aware `.mvd2` extras (chase toggle, score, follow-target
 * readout).
 *
 * Integration mirrors the DB_, CB_, SB_ overlay pattern:
 *   DP_Init                 - register cvars + commands (CL_InitLocal)
 *   DP_Shutdown             - free dynamic state (CL_Shutdown)
 *   DP_Draw(w, h, font)     - called from SCR_Draw2D every frame
 *   DP_IsActive()           - gate for input routing (only true while
 *                             the interactive overlay is visible and
 *                             the user has opened it explicitly)
 *   DP_KeyEvent(key, down)  - keys.c pre-bind dispatch
 *   DP_CharEvent(ch)        - reserved; no text input in v1
 *   DP_MouseEvent(x, y)     - windows/client.c raw mouse motion
 *
 * Product scope locked in
 * MD/specifications/undated/tz_demo_player_overlay_phase2.md + _patch_order.md +
 * _companion.md. Legacy scr_demobar stays available as a
 * compatibility fallback; the new overlay is additive.
 */
#ifndef Q2PROX_DEMO_PLAYER_OVERLAY_H
#define Q2PROX_DEMO_PLAYER_OVERLAY_H

#include <stdbool.h>

void DP_Init(void);
void DP_Shutdown(void);
void DP_Draw(int hud_width, int hud_height, int font_pic);
int DP_ReservedBottom(int hud_h);

/* Post-HUD render pass for demo-player item-strip mini models.
 * Called from screen.c AFTER all 2D HUD rendering so the
 * R_RenderFrame calls can't clobber later 2D draws.  Gated
 * internally on the strip mode and demo-playback predicate. */
void DP_DrawStripModels(void);

/* Item-timer strip edit mode — drag the strip anywhere on the
 * HUD.  Console commands: demo_item_timers_strip_edit,
 * demo_item_timers_strip_reset.  Wired the same way as
 * laghax / opentdm_team_hud edit modes: keys.c dispatches to
 * DP_StripHudKeyEvent while edit mode is active; windows/client.c
 * forwards WM_MOUSEMOVE to DP_StripHudMouseEvent. */
bool DP_StripHudEditActive(void);
bool DP_StripHudKeyEvent(int key, bool down);
void DP_StripHudMouseEvent(int mx, int my);

bool DP_IsActive(void);
bool DP_KeyEvent(int key, bool down);
bool DP_PlaybackTransportKeyEvent(int key, bool down);
bool DP_CharEvent(int ch);
void DP_MouseEvent(int x, int y);
/* Called from keys.c on key-down. Wakes the overlay from its
 * autohidden state and restarts the idle timer. Intentionally NOT
 * wired to mouse motion — sensor noise / warp echoes would starve
 * the 5-second timer. */
void DP_NotifyActivity(void);

/* Screen layer asks this to decide whether the legacy
 * `scr_demobar` progress bar should render at all during demo
 * playback. When the modern overlay is enabled (regardless of its
 * current visible / hidden state) the legacy bar is suppressed so
 * the user never sees two stacked progress indicators. */
bool cl_demoplayer_overlay_is_enabled(void);

/* Queried from SCR_DrawObjects to decide whether user-supplied
 * `draw` command items (cl_timer / cl_lag / cl_ping / etc.) should
 * render during the current frame. Returns true only when the
 * `cl_demoplayer_hide_draws` cvar is on AND a demo is actively
 * playing — so live-game HUD elements are never affected. */
bool cl_demoplayer_hide_draws_during_playback(void);

/* Lightweight click path for the [X] close button on the passive
 * bar. Called from keys.c in the same no-overlay-active slot the
 * laghax HUD gear click uses, so we can react to a click even when
 * no full overlay owns the input. Returns true when the click was
 * consumed (inside the [X] hit rect) — the caller treats that as a
 * return-from-Key_Event. */
bool DP_HudHandleClick(void);

/* Console commands registered by DP_Init:
 *   demo_player_open
 *   demo_player_close
 *   demo_player_toggle
 */

#endif /* Q2PROX_DEMO_PLAYER_OVERLAY_H */
