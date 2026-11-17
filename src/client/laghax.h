/*
 * cl_laghax — adaptive prediction error smoothing
 *
 * Reduces harsh prediction snapping under jitter/packet loss.
 * Operates strictly on the client-side view correction delta.
 * Server authority is never altered.
 */

#pragma once

#include "client.h"

/* Call once after CL_CheckPredictionError() stores a new cl.prediction_error */
void LH_Update(void);

/* Returns the smoothed correction vector to use instead of raw cl.prediction_error.
 * Caller multiplies by backlerp and adds to predicted_origin. */
const vec3_t *LH_GetSmoothedError(void);

/* Hard reset: teleport, respawn, map change, pause, CL_ClearState.
 * Clears all history and mover tracking state. */
void LH_HardReset(void);

/* Clean-frame reset: called when prediction error is negligible (len <= 1).
 * Zeroes the target but preserves history so mover detection stays intact. */
void LH_OnCleanFrame(void);

/* Legacy alias for LH_HardReset — kept for backward compatibility. */
void LH_Reset(void);

/* Called from SCR_LagSample() with per-packet loss info.
 * Updates jitter, rolling loss rate, and burst detection. */
void LH_OnPacketReceived(unsigned rtt_ms, unsigned dropped, bool suppressed);

/* Stats snapshot for HUD display */
typedef struct {
    int   mode;
    int   corr_count;
    int   debt;
    float window_ms;
    float jitter;
    float disturbance;
    float net_stress;
    float pred_stress;
    float total_stress;
    float target_wu;      /* magnitude of raw prediction error */
    float smooth_wu;      /* magnitude of smoothed correction being applied */
    float error_baseline; /* adaptive baseline of recent normal corrections */
    float outlier_thresh; /* current adaptive outlier threshold */
    float outlier_snap;   /* snap_frac applied this frame (0 if no outlier) */
    int   frame_gap;      /* raw server frame gap (1 = normal, >1 = starvation) */
    float authority_gap;  /* smoothed authority-gap signal fed into net_stress */
} lh_stats_t;

/* Fill *out with current stats. Returns false if HUD should not be drawn
 * (disabled cvar, mode=0, not in active game). */
bool LH_GetStats(lh_stats_t *out);

/* Q2PRO-X 1.5 Network God corrective (C3) — ADMISSION/VERIFICATION evidence
 * over a REAL rolling 10-second window, available whenever smoothing is
 * active in gameplay.  Deliberately independent of the HUD widget:
 * LH_GetStats() returns false while the widget is hidden, and admission
 * evidence must not depend on what the player has open on screen. */
typedef struct {
    int      corr_count_10s;        /* corrections in the last 10 s          */
    int      corr_p95_wu_x10;       /* p95 correction magnitude, wu x10      */
    int      hard_snaps_10s;        /* outlier/hard snaps in the last 10 s   */
    int      debt;                  /* current prediction debt (wu)          */
    unsigned last_hard_reset_ms;    /* cls.realtime of teleport/respawn/map  */
} lh_evidence_t;

bool LH_GetEvidence(lh_evidence_t *out);

/* Q2PRO-X 1.5 — user text-size multiplier for the LagHax overlay, returned in
 * the form the draw path wants: 1/scale, so the caller multiplies it into
 * scr.hud_scale exactly like OTH_GetScale(). Clamped to 0.5..2.0. */
float LH_GetScale(void);

/* Q2PRO-X 1.5 — narrower question asked by the Ping adaptation row.
 *
 * LH_GetStats() also refuses when `cl_laghax` itself is 0 and when the
 * deathmatch-0 auto-hide applies, because the smoothing statistics are
 * meaningless there.  The network row is not: a player who turned the
 * smoothing off, or who is training on a local map, still wants to see the
 * real and adapted ping.
 *
 * This asks only "is the HUD MASTER on and is this a context where the
 * widget may draw at all?".  `cl_laghax_hud` still rules, so nothing here
 * ever turns LagHax or its HUD on by itself. */
bool LH_HudAllowedForNetworkRow(void);

/* Register cvars — call once during CL_Init */
void LH_Init(void);

/* =========================================================================
 * Q2PRO-X OLED follow-up 3: laghax HUD edit mode and pillarbox workspace
 *
 * Small public API used by input.c, keys.c, windows/client.c and screen.c to
 * route mouse/keyboard events to a transient "move HUD with the mouse" edit
 * mode, and to read back the current custom HUD position. When edit mode is
 * inactive everything on this API is a cheap no-op/query and laghax stays
 * passive exactly like it was before the follow-up.
 * ========================================================================= */

/* Read the current custom HUD position in HUD-logical pixels. Returns true
 * if the user has a custom position saved, false if the default top-right
 * placement should be used. Out-params are not touched on false. */
bool LH_GetHudPosition(int *x, int *y);

/* Set the custom HUD position (writes cl_laghax_hud_x/y).  Used by the
 * drag path and the restore-position path. */
void LH_SetHudPosition(int x, int y);

/* Clear the custom HUD position (returns to default top-right). */
void LH_ResetHudPosition(void);

/* True when cl_laghax_hud_pillarbox_workspace is on AND pillarbox is
 * active. Draw pipeline uses this to choose between content and full-window
 * 2D viewport for the HUD. */
bool LH_IsHudWorkspaceFull(void);

/* Edit mode query / toggles. */
bool LH_HudEditActive(void);
void LH_HudEditToggle(void);

/* Input event hooks. Return true when the event was consumed and must not
 * propagate to the game / other overlays. */
bool LH_HudKeyEvent(int key, bool down);
void LH_HudMouseEvent(int mx, int my);

/* Try to activate the laghax HUD settings button using the latest cached
 * mouse position. Returns true if the click hit the gear button and the
 * laghax settings menu was opened. */
bool LH_HudHandleClick(void);

/* Returns true if the given raw window-pixel coordinate would land inside
 * the laghax HUD's visible rectangle this frame. Used by windows/client.c
 * to decide whether a mouse click in the pillarbox bars targets the HUD. */
bool LH_HudContainsWindowPoint(int mx, int my);

/* HUD auto-hide (cl_laghax_hud_auto_hide): true when the widget should be
 * skipped this frame because nothing changed for the configured delay.
 * net_stress feeds the non-green trigger; prediction-error spikes (lifts)
 * are deliberately not triggers. */
bool LH_HudAutoHidden(float net_stress, bool have_lh);

/* Called from SCR_DrawLaghax every frame to cache the last drawn rectangle
 * in raw window pixels so LH_HudContainsWindowPoint() can answer from the
 * input-event thread without recomputing the layout. */
void LH_SetHudDrawRect(int win_x, int win_y, int win_w, int win_h);

/* Cache the laghax HUD settings-button rect in raw window pixels so the
 * input side can hit-test it without recomputing the HUD layout. */
void LH_SetHudSettingsButtonRect(int win_x, int win_y, int win_w, int win_h);
