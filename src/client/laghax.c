/*
 * cl_laghax — adaptive prediction error smoothing for Q2PRO
 *
 * Inspired by CPMA cg_lagHax behavior.
 *
 * KEY DESIGN DECISION for Q2's 10fps server:
 *   Server frames arrive every ~100ms. If we smooth in the server-frame loop,
 *   frame_dt=100ms > window_ms=60ms → alpha≥1 → immediate snap, no smoothing.
 *
 *   CORRECT APPROACH: split into two stages:
 *     LH_Update()           — called per server frame (~10fps):
 *                             computes window_ms, stores target error, handles snaps
 *     LH_GetSmoothedError() — called per render frame (~60-120fps, ~16ms):
 *                             smoothly blends lh_smooth_error → lh_target_error
 *
 *   With render frame_dt≈16ms and window=60ms → alpha≈0.27 → proper smoothing.
 *
 * Safety:
 *  - operates ONLY on the view correction delta (cl.prediction_error)
 *  - does NOT alter server-authoritative player state
 *  - does NOT affect hit registration
 */

#include "client.h"
#include "laghax.h"
#include "ghost.h"
#include "network_god.h"
#include "server_timing.h"
#include "server/server.h"    /* ss_broadcast for demo-playback gate */
#include <math.h>

/* =========================================================
 * CVARs
 * ========================================================= */

static cvar_t *cl_laghax;
static cvar_t *cl_laghax_debug;
static cvar_t *cl_laghax_maxms;
static cvar_t *cl_laghax_maxwindow;
static cvar_t *cl_laghax_minerror;
static cvar_t *cl_laghax_ping_weight;
static cvar_t *cl_laghax_jitter_weight;
static cvar_t *cl_laghax_loss_weight;
static cvar_t *cl_laghax_debt_weight;
static cvar_t *cl_laghax_gap_weight;
static cvar_t *cl_laghax_hud;
static cvar_t *cl_laghax_hud_alpha;
static cvar_t *cl_laghax_hud_auto_hide;
static cvar_t *cl_laghax_hud_auto_hide_sec;
/* Q2PRO-X 1.5: own text-size multiplier, independent of scr_scale, matching
 * the one the OpenTDM team HUD already has. */
static cvar_t *cl_laghax_hud_scale;
/* Visibility-policy toggles (product follow-up 2026-04-21): the
 * laghax HUD widget is auto-hidden in contexts where it's usually
 * irrelevant. Affect the drawn widget only — core `cl_laghax`
 * smoothing and stress calculation are untouched. */
static cvar_t *cl_laghax_hud_hide_deathmatch0;
static cvar_t *cl_laghax_hud_hide_local;
static cvar_t *cl_laghax_hud_hide_demo;
// Q2PRO-X OLED follow-up 3: pillarbox workspace + custom HUD position.
// -1 is the sentinel for "unset / use default top-right". Positions are
// stored in HUD-logical pixels, not physical, so they survive hud_scale
// changes. Content workspace and full-window workspace both use the same
// coordinate space at the same hud_scale, so saving once and toggling the
// workspace bit stays mostly sane; if the saved position ends up outside
// the current workspace it is clamped at draw time.
static cvar_t *cl_laghax_hud_pillarbox_workspace;
static cvar_t *cl_laghax_hud_x;
static cvar_t *cl_laghax_hud_y;

// Q2PRO-X 0.97: laghax HUD content toggles (tz_laghax_hud_predicts_physics_overlay).
// Both default ON so the user sees the new diagnostic info immediately — this
// is a diagnostic HUD, not a decorative one. Either block can be turned off
// independently via the menu or console.
//
// Stored in the global q2pro-x config. screen.c reads them lazily via
// Cvar_FindVar so the cross-module dependency stays minimal.
static cvar_t *cl_laghax_hud_show_predict_params;
static cvar_t *cl_laghax_hud_show_physics_params;
static cvar_t *cl_laghax_hud_show_predict_runtime;

// Edit-mode state (follow-up 3). When `edit_active` is true:
//   - IN_GetCurrentGrab returns false so the cursor is visible
//   - Key_Event early-dispatches mouse/enter/escape to LH_HudKeyEvent
//   - WM_MOUSEMOVE in windows/client.c forwards motion to LH_HudMouseEvent
//   - SCR_DrawLaghax paints a visible outline around the widget
// When false, laghax HUD is passive except for the lightweight settings
// gear hit-test path, which can open the laghax menu page if the latest
// mouse click lands on the cached gear rect.
static bool     lh_edit_active;
static bool     lh_edit_dragging;
static int      lh_edit_drag_mx;        // window pixel at drag start
static int      lh_edit_drag_my;
static int      lh_edit_drag_hud_x;     // cvar value at drag start
static int      lh_edit_drag_hud_y;
static int      lh_edit_mouse_x;        // latest window pixel
static int      lh_edit_mouse_y;

/* =========================================================
 * Internal state
 * ========================================================= */

/* Target = raw error from last server frame (set in LH_Update) */
static vec3_t   lh_target_error;
/* Smoothed value blended toward target every render frame */
static vec3_t   lh_smooth_error;
/* Computed smoothing window for current update (ms) */
static float    lh_window_ms;
/* Whether to snap immediately on next LH_GetSmoothedError call */
static bool     lh_snap_pending;
/* Time tracking for render-frame smoothing */
static unsigned lh_last_render;

/* Rolling RTT history — populated by LH_OnPacketReceived() from SCR_LagSample().
 * Computing jitter there avoids the timing race where rcvd is not yet stamped
 * when LH_Update() runs during CL_DeltaFrame(). */
#define LH_RTT_HISTORY  16
static float    lh_rtt_buf[LH_RTT_HISTORY];
static int      lh_rtt_head;
static int      lh_rtt_count;
static float    lh_jitter;     /* std-dev of recent RTTs, updated per packet */

/* Loss-dominant low-ping detection (automatic inside mode 2). */
static float    lh_recent_loss;     /* rolling EWMA of recent S2C loss rate (0..1) */
static float    lh_burst_score;     /* burst intensity (decays per packet, spikes on multi-drop) */
static bool     lh_loss_dominant;   /* true when low-ping loss-dominant mode is active */
#define LH_LOSS_EWMA_ALPHA   0.15f  /* per-packet EWMA speed for loss rate */
#define LH_BURST_DECAY       0.85f  /* burst score decay per received packet */
#define LH_BURST_SPIKE       0.5f   /* burst score added per dropped packet */
#define LH_LP_PING_THRESH    40.0f  /* ping ceiling for low-ping classification (ms) */
#define LH_LP_LOSS_THRESH    0.03f  /* recent loss threshold to activate (~3%) */
#define LH_LP_BURST_THRESH   0.25f  /* burst score threshold to activate */

/* Receive-cadence starvation (S2C starvation follow-up, 2026-04-12).
 * Server runs ~10 Hz so normal packet cadence is ~100 ms. When the gap
 * between consecutive received authoritative packets grows well beyond
 * one snapshot interval, it signals S2C starvation directly — the thing
 * the player actually feels. This catches the case where /lag reports
 * 10-14% S2C PL but per-frame `dropped` and FF_SERVERDROP stay near zero
 * because losses aren't consistently flagged at frame boundaries.
 *
 * Mapping: gap=100ms -> 0, 200ms -> 0.33, 300ms -> 0.66, 400ms+ -> 1.0.
 * Rise-fast/fall-slow EWMA, similar shape to authority_gap. */
static unsigned lh_last_packet_ms;     /* cls.realtime of previous packet */
static float    lh_rx_gap_score;       /* smoothed starvation score 0..1 */
#define LH_RX_GAP_BASELINE_MS  100.0f  /* 10 Hz cadence; live baseline = lh_interval_ms() */
#define LH_RX_GAP_SAT_MS       300.0f  /* gap-above-baseline that saturates score */
#define LH_RX_GAP_RISE_ALPHA   0.7f
#define LH_RX_GAP_FALL_ALPHA   0.10f
#define LH_LP_RXGAP_THRESH     0.30f   /* lpmode activation threshold */

/* Slow long-run local loss ratio (S2C starvation follow-up, 2026-04-12).
 * Mirrors the same total_dropped/total_received ratio that main.c uses
 * for the /lag display, sampled per packet. This is a stable long-run
 * signal — it can hold lpmode active across a lossy interval even when
 * the current packet happened to arrive clean. */
static float    lh_total_loss_ratio;   /* 0..1, raw netchan ratio */
#define LH_LP_TLOSS_THRESH     0.05f   /* 5% long-run loss activates lpmode */

/* Frame-disturbance EWMA (replaces simplistic suppress_count "loss" signal).
 * Sources: cls.netchan.dropped, FF_SERVERDROP, FF_CLIENTDROP, FF_SUPPRESSED. */
static float    lh_disturbance;

/* Adaptive outlier-assist (GPT spec, 2026-04-02)
 * lh_error_baseline: slow EWMA of recent non-outlier correction magnitudes.
 * Used to compute an adaptive partial-snap threshold for mid-size spikes. */
static float    lh_error_baseline;
static float    lh_outlier_thresh_dbg;  /* last computed threshold (debug) */
static float    lh_outlier_snap_dbg;    /* last applied snap_frac (debug) */

/* Authority-gap signal (GPT spec, 2026-04-02)
 * Measures missing/late authoritative server frames — distinct from packet-loss
 * disturbance.  Catches the "disturb=0 but /lag shows S2C starvation" case. */
static float    lh_authority_gap;
static int      lh_frame_gap_dbg;
static float    lh_authority_gap_raw_dbg;

#define LH_GAP_RISE_ALPHA   0.7f
#define LH_GAP_FALL_ALPHA   0.15f
#define LH_GAP_MAX_VALID    8

/* Named tuning constants — change these, not the inline literals */
#define LH_OUTLIER_THRESH_MIN      12.0f   /* wu: floor for outlier detection */
#define LH_OUTLIER_THRESH_MAX      24.0f   /* wu: cap for threshold; snap saturates here */
#define LH_OUTLIER_BASELINE_MULT    3.0f   /* threshold = baseline * this */
#define LH_OUTLIER_SNAP_MAX         0.45f  /* maximum partial-snap fraction */
#define LH_OUTLIER_BASELINE_ALPHA   0.15f  /* EWMA rise rate for baseline */
#define LH_OUTLIER_CLEAN_DECAY      0.05f  /* gentle decay on clean frames */
#define LH_OUTLIER_BASELINE_SKIP   24.0f   /* errors above this don't update baseline */

/* Prediction error history for pred_stress */
#define LH_ERR_HISTORY  8
static float    lh_err_hist[LH_ERR_HISTORY];
static int      lh_err_head;
static int      lh_err_count;

/* Corrections-per-second tracking */
static int      lh_correction_count;

/* corrective C3: rolling 10 s evidence ring + hard-reset stamp */
#define LH_EV_RING 192
static unsigned       lh_ev_time[LH_EV_RING];
static unsigned short lh_ev_mag_x10[LH_EV_RING];
static unsigned char  lh_ev_hard[LH_EV_RING];
static unsigned       lh_ev_head;
static unsigned       lh_last_hard_reset_ms;
static unsigned lh_corr_window_start;

/* HUD stats cache — updated by LH_Update() and LH_GetSmoothedError() */
static lh_stats_t lh_hud_cache;

/* Mover/platform detection: consistent direction+magnitude within time window */
static vec3_t   lh_prev_err_dir;
static float    lh_prev_err_mag;
static unsigned lh_mover_last_ms;
static int      lh_mover_count;

/* =========================================================
 * Helpers
 * ========================================================= */

/* Q2PRO-X Beta12.1: every per-packet / per-frame filter below was tuned for
 * 10 Hz snapshots.  At the negotiated rate the weights are converted to the
 * same REAL-TIME response and frame counts to the same duration.  At 10 Hz
 * (div 1) each helper returns its input bit-for-bit. */
static int   lh_div(void)          { return CL_ServerTiming_Div(); }
static float lh_interval_ms(void)  { return CL_ServerTiming_NominalIntervalMs(); }
static float lh_a(float alpha)     { return st_alpha_per_sample(alpha, lh_div()); }

static float lh_clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static float lh_lerp(float a, float b, float t)
{
    return a + (b - a) * lh_clamp(t, 0.0f, 1.0f);
}

/* Player speed in world units/s */
static float lh_player_speed(void)
{
    float vx = cl.predicted_velocity[0];
    float vy = cl.predicted_velocity[1];
    float vz = cl.predicted_velocity[2];
    return sqrtf(vx*vx + vy*vy + vz*vz);
}

/* =========================================================
 * LH_OnPacketReceived — called from SCR_LagSample() per received packet.
 * Maintains rolling RTT buffer and recomputes jitter (std-dev of RTTs).
 * Must be called AFTER h->rcvd is stamped so the sample is fresh.
 * ========================================================= */

void LH_OnPacketReceived(unsigned rtt_ms, unsigned dropped, bool suppressed)
{
    lh_rtt_buf[lh_rtt_head % LH_RTT_HISTORY] = (float)rtt_ms;
    lh_rtt_head++;
    if (lh_rtt_count < LH_RTT_HISTORY)
        lh_rtt_count++;

    // Jitter computation.
    if (lh_rtt_count >= 2) {
        int n = lh_rtt_count;
        float sum = 0.0f;
        for (int i = 0; i < n; i++) sum += lh_rtt_buf[i];
        float mean = sum / n;

        float var = 0.0f;
        for (int i = 0; i < n; i++) {
            float d = lh_rtt_buf[i] - mean;
            var += d * d;
        }
        lh_jitter = sqrtf(var / n);
    } else {
        lh_jitter = 0.0f;
    }

    // Rolling recent S2C loss rate (per-packet EWMA).
    float loss_sample = 0.0f;
    if (dropped > 0)
        loss_sample = Q_clipf((float)dropped / (dropped + 1), 0.0f, 1.0f);
    if (suppressed)
        loss_sample = fmaxf(loss_sample, 0.5f);
    {
        const float a = lh_a(LH_LOSS_EWMA_ALPHA);
        lh_recent_loss = lh_recent_loss * (1.0f - a) + loss_sample * a;
    }

    // Burst detection: accumulates on drops, decays per packet.
    lh_burst_score *= st_decay_per_sample(LH_BURST_DECAY, lh_div());
    lh_burst_score += dropped * LH_BURST_SPIKE * (lh_interval_ms() / 100.0f);
    lh_burst_score = Q_clipf(lh_burst_score, 0.0f, 2.0f);

    // Receive-cadence starvation score.
    // Measures the gap between successive receives — independent of whether
    // the netchan flagged any drops. On a well-fed link we get ~100 ms gaps;
    // a 200 ms gap means roughly one snapshot interval was starved. Skip
    // computation on the very first packet (no previous timestamp).
    {
        float raw = 0.0f;
        if (lh_last_packet_ms != 0) {
            float gap_ms   = (float)(cls.realtime - lh_last_packet_ms);
            float excess   = gap_ms - lh_interval_ms();
            if (excess > 0.0f)
                raw = lh_clamp(excess / LH_RX_GAP_SAT_MS, 0.0f, 1.0f);
        }
        float alpha = (raw > lh_rx_gap_score) ? lh_a(LH_RX_GAP_RISE_ALPHA)
                                              : lh_a(LH_RX_GAP_FALL_ALPHA);
        lh_rx_gap_score += (raw - lh_rx_gap_score) * alpha;
    }
    lh_last_packet_ms = cls.realtime;

    // Slow long-run loss ratio: same shape as /lag display.
    if (cls.netchan.total_received)
        lh_total_loss_ratio = (float)cls.netchan.total_dropped / cls.netchan.total_received;
    else
        lh_total_loss_ratio = 0.0f;

    // Low-ping loss-dominant detection.
    // Extended (S2C starvation follow-up): activates on ANY of the loss /
    // starvation signals so that low-ping cases where per-frame `dropped`
    // and FF_SERVERDROP stay near zero — but the channel is genuinely
    // starving — no longer sit at lpmode=0 with everything driven by
    // RTT jitter.
    float avg_ping = 0;
    if (lh_rtt_count > 0) {
        float psum = 0;
        for (int i = 0; i < lh_rtt_count; i++) psum += lh_rtt_buf[i];
        avg_ping = psum / lh_rtt_count;
    }
    lh_loss_dominant = (avg_ping <= LH_LP_PING_THRESH) &&
                       (lh_recent_loss      >= LH_LP_LOSS_THRESH  ||
                        lh_burst_score      >= LH_LP_BURST_THRESH ||
                        lh_rx_gap_score     >= LH_LP_RXGAP_THRESH ||
                        lh_total_loss_ratio >= LH_LP_TLOSS_THRESH);
}

/* Q2PRO-X 1.5 Network God — the ONE place the laghax mode is resolved.
 *
 * `cl_laghax` is the value the PLAYER requested.  The Safety Governor may hold
 * a live lease on the Adaptive-LagHax control for the current connection
 * generation, in which case the session-effective mode differs from the
 * requested one until the lease is undone, rolled back or the connection ends.
 * Reading the raw cvar anywhere else would let the smoothing path and the
 * displayed state disagree, so every consumer in this file goes through here.
 *
 * With Network God off — or in any mode without a lease on this control — the
 * getter returns the requested value unchanged, so accepted LagHax behaviour is
 * bit-for-bit what it was before Network God existed. */
static int lh_effective_mode(void)
{
    int requested = cl_laghax ? cl_laghax->integer : 0;
    return Q_clip(CL_NetworkGod_EffectiveLaghax(requested), 0, 2);
}

/* =========================================================
 * LH_Update — called per SERVER FRAME (~10fps)
 * Computes window_ms and stores target error.
 * Does NOT do the actual smoothing (that is LH_GetSmoothedError).
 * ========================================================= */

void LH_Update(void)
{
    int mode = lh_effective_mode();
    if (mode <= 0) {
        VectorCopy(cl.prediction_error, lh_target_error);
        VectorCopy(cl.prediction_error, lh_smooth_error);
        return;
    }

    /* error magnitude in world units (prediction_error already scaled *0.125) */
    float ex = cl.prediction_error[0];
    float ey = cl.prediction_error[1];
    float ez = cl.prediction_error[2];
    float error_wu = sqrtf(ex*ex + ey*ey + ez*ez);

    /* ---- frame-disturbance filter ---- */
    /* Rise-fast / fall-slow asymmetric filter (GPT recommendation, 2026-04-02):
     * On a loss frame the old symmetric EWMA (alpha=0.25) only raised disturbance
     * to 0.25 — too weak to meaningfully widen the smoothing window on that frame.
     * With alpha_rise=0.8 it jumps to 0.8 in one frame, giving a strong same-frame
     * reaction.  Slow decay (alpha_fall=0.1) keeps the signal elevated for a few
     * frames after a burst, then fades naturally on a clean link.
     *
     * lh_loss_s is preserved separately so the window computation can use
     * max(lh_disturbance, lh_loss_s) as a stateless same-frame floor. */
    float lh_loss_s;
    {
        float drop_s   = lh_clamp((float)cls.netchan.dropped * (lh_interval_ms() / 100.0f) / 2.0f, 0.0f, 1.0f);
        float svdrop_s = (cl.frameflags & FF_SERVERDROP) ? 1.00f : 0.0f;
        float cldrop_s = (cl.frameflags & FF_CLIENTDROP) ? 0.75f : 0.0f;
        float supp_s   = (cl.frameflags & FF_SUPPRESSED)  ? 0.50f : 0.0f;
        float s = drop_s;
        if (svdrop_s > s) s = svdrop_s;
        if (cldrop_s > s) s = cldrop_s;
        if (supp_s   > s) s = supp_s;
        lh_loss_s = s;
        float alpha = (s > lh_disturbance) ? lh_a(0.8f) : lh_a(0.1f);
        lh_disturbance += (s - lh_disturbance) * alpha;
    }

    /* ---- snap: tiny error ---- */
    float minerror = cl_laghax_minerror->value;
    if (error_wu <= minerror) {
        VectorCopy(cl.prediction_error, lh_target_error);
        VectorCopy(cl.prediction_error, lh_smooth_error);
        lh_window_ms = 0.0f;
        return;
    }

    /* ---- mover/platform detection ---- */
    /* Uses a time-window (2s) instead of consecutive-frame count so that
     * LH_OnCleanFrame() calls between lift corrections do not break it. */
    {
        float inv = 1.0f / (error_wu + 0.001f);
        float curr_dir[3];
        curr_dir[0] = cl.prediction_error[0] * inv;
        curr_dir[1] = cl.prediction_error[1] * inv;
        curr_dir[2] = cl.prediction_error[2] * inv;

        float dot = lh_prev_err_dir[0]*curr_dir[0]
                  + lh_prev_err_dir[1]*curr_dir[1]
                  + lh_prev_err_dir[2]*curr_dir[2];

        bool same_dir = (dot > 0.85f);
        /* Ratio-based magnitude check: allows 3:1 variation between consecutive frames.
         * Old fixed ±8wu check failed on lifts under packet loss: fgap=2 frames deliver
         * ~2x the normal error (e.g. 30wu → 80wu, diff=50 >> 8), resetting the counter
         * every other frame so mover mode was never reached.
         * Ratio 0.30 means min/max must be at least 30% — passes 30→80 (0.375) and
         * 80→40 (0.5) but still rejects the initial noise burst (5→25 = 0.20). */
        float _mag_ratio = fminf(error_wu, lh_prev_err_mag) /
                           (fmaxf(error_wu, lh_prev_err_mag) + 0.1f);
        bool same_mag = (_mag_ratio > 0.30f);

        unsigned now_ms = cls.realtime;
        if (same_dir && same_mag) {
            if (now_ms - lh_mover_last_ms < 2000u)
                lh_mover_count++;
            else
                lh_mover_count = 1;
            lh_mover_last_ms = now_ms;
        } else {
            lh_mover_count = 0;
        }

        lh_prev_err_dir[0] = curr_dir[0];
        lh_prev_err_dir[1] = curr_dir[1];
        lh_prev_err_dir[2] = curr_dir[2];
        lh_prev_err_mag = error_wu;

        if (lh_mover_count >= 4 * lh_div()) {
            /* Platform/mover: systematic error — use a very short window instead
             * of an instant snap.  Snapping lh_smooth_error directly causes a
             * visible jerk when smooth_error != 0 at the moment of detection.
             * A 10ms window settles within one render frame without the pop.
             * Threshold 4 (was 2) avoids false triggers on stair steps which
             * produce 2-3 consistent Z corrections but are not real movers. */
            VectorCopy(cl.prediction_error, lh_target_error);
            lh_window_ms = 10.0f;
            return;
        }
    }

    /* ---- authority-gap signal ----
     * Measures how many server frames were skipped from the client's perspective.
     * Detects authoritative-update starvation that FF_SERVERDROP does not always see
     * (e.g. when /lag S2C PL approx is nonzero but disturb stays 0.00).
     * Kept separate from lh_disturbance — different signal, different meaning. */
    float gap_for_window;
    {
        int frame_gap = 1;
        const int div = lh_div();
        if (cl.oldframe.number > 0 && cl.frame.number > cl.oldframe.number) {
            frame_gap = cl.frame.number - cl.oldframe.number;
            /* LH_GAP_MAX_VALID 10 Hz frames = 800 ms at any rate */
            if (frame_gap > LH_GAP_MAX_VALID * div)
                frame_gap = 1;
        }
        /* Missing authoritative time in 10 Hz frames: one missing 100 ms
         * is a full gap, as before; a shorter hole at a higher rate is a
         * partial one. */
        float gap_s = lh_clamp((float)(frame_gap - 1) / (float)div, 0.0f, 1.0f);
        float gap_alpha = (gap_s > lh_authority_gap) ? lh_a(LH_GAP_RISE_ALPHA) : lh_a(LH_GAP_FALL_ALPHA);
        lh_authority_gap += (gap_s - lh_authority_gap) * gap_alpha;
        gap_for_window           = lh_authority_gap > gap_s ? lh_authority_gap : gap_s;
        lh_frame_gap_dbg         = frame_gap;
        lh_authority_gap_raw_dbg = gap_s;
    }

    /* ---- corrections-per-second tracking ---- */
    unsigned now = cls.realtime;
    if (now - lh_corr_window_start > 1000) {
        lh_correction_count = 0;
        lh_corr_window_start = now;
    }
    lh_correction_count++;

    /* ---- corrective C3: REAL rolling 10 s evidence ring ----
     * The 1 s HUD counter above was being published as a 10 s admission
     * input.  Every correction records its timestamp and magnitude here;
     * consumers count/summarize over an honest window. */
    lh_ev_time[lh_ev_head % LH_EV_RING] = now;
    lh_ev_mag_x10[lh_ev_head % LH_EV_RING] = (unsigned short)
        lh_clamp(error_wu * 10.0f, 0.0f, 65535.0f);
    lh_ev_hard[lh_ev_head % LH_EV_RING] = 0;
    lh_ev_head++;

    /* ---- error history for pred_stress ---- */
    lh_err_hist[lh_err_head % LH_ERR_HISTORY] = error_wu;
    lh_err_head++;
    if (lh_err_count < LH_ERR_HISTORY)
        lh_err_count++;

    /* ---- compute smoothing window ---- */
    float window_ms;

    if (mode == 1) {
        /* fixed window */
        window_ms = cl_laghax_maxms->value;
    } else {
        /* mode 2: adaptive */
        float jitter  = lh_jitter;
        /* Use max(smoothed, current-frame raw) as the disturbance input so that
         * a single dropped frame widens the window immediately, even before the
         * long-tail lh_disturbance has had time to accumulate. */
        float disturb = lh_disturbance > lh_loss_s ? lh_disturbance : lh_loss_s;
        float ping    = (float)cls.measure.ping;

        /* prediction debt: how many cmds ahead of server acknowledgment */
        int seq     = cls.netchan.incoming_acknowledged & CMD_MASK;
        int ack_cmd = (int)cl.history[seq].cmdNumber;
        int raw_debt = (int)cl.cmdNumber - ack_cmd;
        /* At 320ms ping with ~8ms cmd interval, ~40 cmds are normally in flight.
         * Old ceiling of 8 saturated immediately (35/8=4.4 → always 1.0).
         * 48 normalises ~40 cmds to ≈0.83, saturating only at extreme debt. */
        float debt_norm = lh_clamp((float)raw_debt / 48.0f, 0.0f, 1.0f);

        float pw = cl_laghax_ping_weight->value;
        float jw = cl_laghax_jitter_weight->value;
        float lw = cl_laghax_loss_weight->value;
        float dw = cl_laghax_debt_weight->value;

        /* Loss-dominant low-ping mode: boost loss contribution, dampen jitter. */
        if (lh_loss_dominant) {
            /* In this regime, jitter is inflated by packet loss — not real RTT variation.
             * Reduce jitter weight and boost loss weight to stabilize the window. */
            jw *= 0.3f;
            lw *= 3.0f;
            /* Use the strongest available loss/starvation signal as the
             * primary disturbance input. The rxgap and tloss additions
             * (S2C starvation follow-up) cover the case where recent_loss
             * and burst stay near zero but the channel is actually starving.
             * Multiplier on tloss: 5% long-run loss -> 0.20 disturb floor,
             * 10% -> 0.40, 25%+ saturates the 1.0 ceiling. */
            disturb = fmaxf(disturb, lh_recent_loss      * 2.0f);
            disturb = fmaxf(disturb, lh_burst_score      * 0.5f);
            disturb = fmaxf(disturb, lh_rx_gap_score);
            disturb = fmaxf(disturb, lh_total_loss_ratio * 4.0f);
        }

        float ping_norm   = lh_clamp(ping   / 400.0f, 0.0f, 1.0f);
        float jitter_norm = lh_clamp(jitter / 50.0f,  0.0f, 1.0f);

        float gw = cl_laghax_gap_weight->value;
        float net_total = pw + jw + lw + dw + gw;
        float net_stress = (net_total > 0.0f)
            ? lh_clamp((pw*ping_norm + jw*jitter_norm + lw*disturb + dw*debt_norm + gw*gap_for_window) / net_total,
                       0.0f, 1.0f)
            : 0.0f;

        /* pred_stress: deadzone at 8wu avoids instant saturation on small errors;
         * err saturates at 56wu, corrections at 8/s rather than 5/s */
        float err_avg = 0.0f;
        for (int i = 0; i < lh_err_count; i++) err_avg += lh_err_hist[i];
        if (lh_err_count > 0) err_avg /= lh_err_count;

        float err_above  = lh_clamp(err_avg - 8.0f, 0.0f, 48.0f) / 48.0f;
        float corr_norm  = lh_clamp((float)lh_correction_count / 8.0f, 0.0f, 1.0f);
        float pred_stress = lh_clamp(err_above * 0.6f + corr_norm * 0.4f, 0.0f, 1.0f);

        float total_stress = lh_clamp(net_stress + pred_stress, 0.0f, 1.0f);

        float speed = lh_player_speed();
        float speed_factor = lh_clamp(speed / 600.0f, 0.0f, 1.0f);

        float min_window = 10.0f;
        /* Loss-dominant: raise floor to avoid oscillating between tiny and large windows. */
        if (lh_loss_dominant)
            min_window = 20.0f;
        float max_window = cl_laghax_maxwindow->value;
        window_ms = lh_lerp(min_window, max_window, total_stress);
        window_ms *= (1.0f + speed_factor * 0.2f);

        /* update HUD cache with stress model values */
        lh_hud_cache.net_stress    = net_stress;
        lh_hud_cache.pred_stress   = pred_stress;
        lh_hud_cache.total_stress  = total_stress;
        lh_hud_cache.jitter        = jitter;
        lh_hud_cache.disturbance   = disturb;
        lh_hud_cache.debt          = raw_debt;
        lh_hud_cache.corr_count    = lh_correction_count;
        lh_hud_cache.frame_gap     = lh_frame_gap_dbg;
        lh_hud_cache.authority_gap = gap_for_window;
    }

    /* hard caps */
    window_ms = lh_clamp(window_ms, 0.0f, cl_laghax_maxms->value);
    /* Q2 rule: never hide more than 0.75 of one snapshot interval */
    float snapshot_cap = 0.75f * lh_interval_ms();
    window_ms = lh_clamp(window_ms, 0.0f, snapshot_cap);

    /* Error-proportional window cap: prevents tiny corrections from being smeared
     * over the full stress-driven window.
     * Problem: at ping=310ms, debt_norm≈0.73 is structurally high (normal in-flight
     * cmds for the RTT), driving window to 30ms even for a 5wu correction.  The
     * result is visible micro-lag during flat movement where prediction is stable.
     *
     * Cap: window ≤ error_wu * 2.5, floored at 10ms.
     *   err=4wu  → cap=10ms  (snap territory)
     *   err=8wu  → cap=20ms
     *   err=16wu → cap=40ms
     *   err=24wu → cap=60ms  (full window, no effect above here)
     * Only applied in mode==2; mode==1 uses a fixed window by design. */
    if (mode == 2) {
        float err_floor = lh_loss_dominant ? 20.0f : 10.0f;
        float err_cap = fmaxf(err_floor, error_wu * 2.5f);
        if (window_ms > err_cap)
            window_ms = err_cap;
    }

    /* ---- adaptive outlier assist ----
     * Replaces the old fixed 32wu partial-snap rule.
     * Step 1: update baseline from non-outlier, non-mover corrections. */
    bool mover_like = (lh_mover_count >= 4 * lh_div());
    if (!mover_like && error_wu < LH_OUTLIER_BASELINE_SKIP) {
        if (lh_error_baseline <= 0.0f)
            lh_error_baseline = error_wu;
        else
            lh_error_baseline += (error_wu - lh_error_baseline) * lh_a(LH_OUTLIER_BASELINE_ALPHA);
    }

    /* Step 2: compute adaptive threshold and apply partial-snap if needed. */
    float outlier_thresh = lh_clamp(
        lh_error_baseline * LH_OUTLIER_BASELINE_MULT > LH_OUTLIER_THRESH_MIN
            ? lh_error_baseline * LH_OUTLIER_BASELINE_MULT
            : LH_OUTLIER_THRESH_MIN,
        LH_OUTLIER_THRESH_MIN, LH_OUTLIER_THRESH_MAX);

    float snap_frac = 0.0f;
    float snap_cap = LH_OUTLIER_SNAP_MAX;
    /* Loss-dominant: reduce snap aggression for burst-loss corrections. */
    if (lh_loss_dominant)
        snap_cap = 0.15f;

    if (!mover_like && error_wu > outlier_thresh) {
        float denom = LH_OUTLIER_THRESH_MAX - outlier_thresh;
        if (denom < 0.001f) {
            snap_frac = snap_cap;
        } else {
            snap_frac = snap_cap *
                lh_clamp((error_wu - outlier_thresh) / denom, 0.0f, 1.0f);
        }
        for (int i = 0; i < 3; i++)
            lh_smooth_error[i] += (cl.prediction_error[i] - lh_smooth_error[i]) * snap_frac;
    }

    lh_outlier_thresh_dbg = outlier_thresh;
    lh_outlier_snap_dbg   = snap_frac;
    /* corrective C3: a hard/outlier snap marks the freshest evidence entry */
    if (snap_frac > 0.0f && lh_ev_head)
        lh_ev_hard[(lh_ev_head - 1u) % LH_EV_RING] = 1;

    if (cl_laghax_debug->integer) {
        Com_Printf("laghax: ping=%d jitter=%.1f disturb=%.2f fgap=%d agap=%.2f debt=%d "
                   "err=%.1fwu corr/s=%d stress=%.2f+%.2f=%.2f "
                   "speed=%.0f window=%.1fms "
                   "base=%.1f othr=%.1f osnap=%.2f "
                   "rloss=%.3f burst=%.2f rxgap=%.2f tloss=%.3f lpmode=%d\n",
                   (int)cls.measure.ping, lh_jitter, lh_hud_cache.disturbance,
                   lh_frame_gap_dbg, gap_for_window,
                   (int)(cl.cmdNumber - (int)cl.history[cls.netchan.incoming_acknowledged & CMD_MASK].cmdNumber),
                   error_wu, lh_correction_count,
                   lh_hud_cache.net_stress, lh_hud_cache.pred_stress, lh_hud_cache.total_stress,
                   lh_player_speed(), window_ms,
                   lh_error_baseline, outlier_thresh, snap_frac,
                   lh_recent_loss, lh_burst_score,
                   lh_rx_gap_score, lh_total_loss_ratio,
                   lh_loss_dominant ? 1 : 0);
    }

    VectorCopy(cl.prediction_error, lh_target_error);
    lh_window_ms = window_ms;
    lh_snap_pending = false;

    /* update HUD cache fields common to all modes */
    lh_hud_cache.mode           = mode;
    lh_hud_cache.window_ms      = window_ms;
    lh_hud_cache.target_wu      = error_wu;
    lh_hud_cache.error_baseline = lh_error_baseline;
    lh_hud_cache.outlier_thresh = outlier_thresh;
    lh_hud_cache.outlier_snap   = snap_frac;
}

/* =========================================================
 * LH_GetSmoothedError — called per RENDER FRAME (~60-120fps)
 * Blends lh_smooth_error toward lh_target_error using exact exponential.
 * XY and Z use separate windows: Z is tighter to reduce camera float on
 * steps, movers, and lifts.
 * ========================================================= */

const vec3_t *LH_GetSmoothedError(void)
{
    if (lh_effective_mode() <= 0)
        return (const vec3_t *)&cl.prediction_error;

    if (lh_snap_pending || lh_window_ms < 1.0f) {
        VectorCopy(lh_target_error, lh_smooth_error);
        lh_snap_pending = false;
        lh_last_render = cls.realtime;
        return (const vec3_t *)&lh_smooth_error;
    }

    unsigned now = cls.realtime;
    float dt = (float)(now - lh_last_render);
    lh_last_render = now;

    /* clamp dt: first frame after stall or > one server frame */
    if (dt <= 0.0f || dt > 120.0f)
        dt = 16.0f;

    /* exact exponential alpha: more stable under variable render dt */
    float alpha_xy = 1.0f - expf(-dt / lh_window_ms);

    /* Z: shorter window to reduce vertical camera float.
     * Grounded → very tight (stairs / movers).
     * Airborne → moderate (jump arc corrections still need some smoothing). */
    bool grounded = (cl.frame.ps.pmove.pm_flags & PMF_ON_GROUND) != 0;
    float z_scale = grounded ? 0.3f : 0.6f;
    float alpha_z = 1.0f - expf(-dt / (lh_window_ms * z_scale));

    lh_smooth_error[0] += (lh_target_error[0] - lh_smooth_error[0]) * alpha_xy;
    lh_smooth_error[1] += (lh_target_error[1] - lh_smooth_error[1]) * alpha_xy;
    lh_smooth_error[2] += (lh_target_error[2] - lh_smooth_error[2]) * alpha_z;

    /* update HUD smooth magnitude (render-frame precision) */
    {
        float sx = lh_smooth_error[0], sy = lh_smooth_error[1], sz = lh_smooth_error[2];
        lh_hud_cache.smooth_wu = sqrtf(sx*sx + sy*sy + sz*sz);
    }

    return (const vec3_t *)&lh_smooth_error;
}

/* =========================================================
 * Public API
 * ========================================================= */

/* Hard reset: teleport, respawn, map change, pause, CL_ClearState.
 * Clears all state including history and mover tracking. */
void LH_HardReset(void)
{
    /* corrective C3: teleport/respawn/map-change is a REAL event, recorded so
     * Network God admission can exclude contaminated windows instead of
     * hardcoding `teleport_or_respawn = false`. */
    lh_last_hard_reset_ms = cls.realtime;
    VectorClear(lh_target_error);
    VectorClear(lh_smooth_error);
    lh_window_ms         = 0.0f;
    lh_snap_pending      = true;
    lh_last_render       = cls.realtime;
    lh_err_head          = 0;
    lh_err_count         = 0;
    lh_correction_count  = 0;
    lh_corr_window_start = cls.realtime;
    lh_rtt_head          = 0;
    lh_rtt_count         = 0;
    lh_jitter            = 0.0f;
    lh_disturbance       = 0.0f;
    lh_recent_loss       = 0.0f;
    lh_burst_score       = 0.0f;
    lh_loss_dominant     = false;
    lh_last_packet_ms    = 0;
    lh_rx_gap_score      = 0.0f;
    lh_total_loss_ratio  = 0.0f;
    lh_error_baseline        = 0.0f;
    lh_outlier_thresh_dbg    = 0.0f;
    lh_outlier_snap_dbg      = 0.0f;
    lh_authority_gap         = 0.0f;
    lh_frame_gap_dbg         = 1;
    lh_authority_gap_raw_dbg = 0.0f;
    VectorClear(lh_prev_err_dir);
    lh_prev_err_mag      = 0.0f;
    lh_mover_last_ms     = 0;
    lh_mover_count       = 0;
    /* The DISPLAYED stress must die with the session it described: the HUD
     * cache and the timestamped evidence ring survived a server change and
     * kept showing the previous server's red rows until the next correction
     * happened to recompute them (PO, 2026-08-06 late evening). */
    memset(&lh_hud_cache, 0, sizeof(lh_hud_cache));
    memset(lh_ev_time, 0, sizeof(lh_ev_time));
    memset(lh_ev_mag_x10, 0, sizeof(lh_ev_mag_x10));
    memset(lh_ev_hard, 0, sizeof(lh_ev_hard));
    lh_ev_head = 0;
}

/* Clean-frame reset: near-zero error — preserve history and mover tracking,
 * just zero the target and let smooth_error decay naturally with a short window.
 * Called instead of LH_HardReset() when len <= 1 in CL_CheckPredictionError. */
void LH_OnCleanFrame(void)
{
    VectorClear(lh_target_error);
    lh_window_ms    = 5.0f;   /* short settle window (was 15ms — 5ms feels cleaner
                                * during flat movement where most frames are clean) */
    lh_snap_pending = false;
    /* History, jitter, disturbance, mover tracking deliberately preserved. */
    /* Baseline: gentle decay, not hard reset — preserves memory of recent scale. */
    lh_error_baseline += (0.0f - lh_error_baseline) * lh_a(LH_OUTLIER_CLEAN_DECAY);
    if (lh_error_baseline < 0.05f)
        lh_error_baseline = 0.0f;
    lh_outlier_thresh_dbg = 0.0f;
    lh_outlier_snap_dbg   = 0.0f;
    lh_authority_gap += (0.0f - lh_authority_gap) * 0.10f;
    if (lh_authority_gap < 0.05f)
        lh_authority_gap = 0.0f;
    lh_frame_gap_dbg         = 1;
    lh_authority_gap_raw_dbg = 0.0f;
}

/* Centralised HUD visibility policy. Returns true when the laghax
 * HUD widget is allowed to draw right now, given the master
 * `cl_laghax_hud` toggle and the two auto-hide policies
 * (`cl_laghax_hud_hide_deathmatch0`, `cl_laghax_hud_hide_demo`).
 * Kept in one place so every "should the widget render?" decision
 * stays consistent. Never touches the core laghax algorithm —
 * `cl_laghax` stays on regardless of the widget being drawn. */
static bool lh_hud_widget_visible(void)
{
    if (!cl_laghax_hud || !cl_laghax_hud->integer)
        return false;

    if (cl_laghax_hud_hide_deathmatch0 &&
        cl_laghax_hud_hide_deathmatch0->integer &&
        Cvar_VariableInteger("deathmatch") == 0) {
        return false;
    }

    /* PO 2026-08-02: a local server is your own sandbox — the widget stays
     * out of the way there by default, exactly like the Network God
     * surfaces. */
    if (cl_laghax_hud_hide_local && cl_laghax_hud_hide_local->integer &&
        sv_running && sv_running->integer != ss_dead)
        return false;

    if (cl_laghax_hud_hide_demo &&
        cl_laghax_hud_hide_demo->integer) {
        if (cls.demo.playback)
            return false;
#if USE_MVD_CLIENT
        if (sv_running && sv_running->integer == ss_broadcast)
            return false;
#endif
    }

    return true;
}

bool LH_GetEvidence(lh_evidence_t *out)
{
    unsigned now = cls.realtime;
    unsigned short mags[LH_EV_RING];
    unsigned n = 0, i, count, hard = 0;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (lh_effective_mode() <= 0 || cls.state != ca_active)
        return false;

    count = lh_ev_head < LH_EV_RING ? lh_ev_head : LH_EV_RING;
    for (i = 0; i < count; i++) {
        unsigned idx = (lh_ev_head - 1u - i) % LH_EV_RING;
        if (now - lh_ev_time[idx] > 10000u)
            break;
        mags[n++] = lh_ev_mag_x10[idx];
        if (lh_ev_hard[idx])
            hard++;
    }
    out->corr_count_10s = (int)n;
    out->hard_snaps_10s = (int)hard;
    out->debt = lh_hud_cache.debt;
    out->last_hard_reset_ms = lh_last_hard_reset_ms;
    if (n) {
        /* insertion sort: n <= 192, admission cadence is <= 4 Hz */
        for (i = 1; i < n; i++) {
            unsigned short v = mags[i];
            unsigned j = i;
            while (j > 0 && mags[j - 1] > v) {
                mags[j] = mags[j - 1];
                j--;
            }
            mags[j] = v;
        }
        out->corr_p95_wu_x10 = mags[(n * 95u) / 100u >= n ? n - 1 : (n * 95u) / 100u];
    }
    return true;
}

/* Recompute the DISPLAYED stress from the live inputs every frame.
 *
 * The event path only runs on a prediction correction, and the mover branch
 * returns before it reaches the cache: a lift at high ping wrote three huge
 * errors, froze the rows red, and nothing recomputed them until the next
 * correction - even on the NEXT server (PO, 2026-08-06).  This refresh uses
 * the SAME formula and weights over the same live inputs (jitter, loss,
 * disturbance and the authority gap are maintained per packet / per clean
 * frame), takes the prediction side from the TIMESTAMPED evidence ring over
 * honest windows (10 s for the error average, 1 s for the correction rate),
 * and touches ONLY the display cache - the smoothing algorithm and its
 * window computation are untouched. */
static void lh_refresh_hud_stress_at_(unsigned now)
{
    if (lh_effective_mode() != 2)
        return;                        /* fixed/off: no stress model to show */

    float jitter  = lh_jitter;
    /* the same stateless same-frame loss floor the event path builds from
     * this frame's flags (its lh_loss_s is a local there) */
    float loss_s;
    {
        float drop_s   = lh_clamp((float)cls.netchan.dropped * (lh_interval_ms() / 100.0f) / 2.0f, 0.0f, 1.0f);
        float svdrop_s = (cl.frameflags & FF_SERVERDROP) ? 1.00f : 0.0f;
        float cldrop_s = (cl.frameflags & FF_CLIENTDROP) ? 0.75f : 0.0f;
        float supp_s   = (cl.frameflags & FF_SUPPRESSED) ? 0.50f : 0.0f;
        loss_s = drop_s;
        if (svdrop_s > loss_s) loss_s = svdrop_s;
        if (cldrop_s > loss_s) loss_s = cldrop_s;
        if (supp_s   > loss_s) loss_s = supp_s;
    }
    float disturb = lh_disturbance > loss_s ? lh_disturbance : loss_s;
    float ping    = (float)cls.measure.ping;

    int seq      = cls.netchan.incoming_acknowledged & CMD_MASK;
    int ack_cmd  = (int)cl.history[seq].cmdNumber;
    int raw_debt = (int)cl.cmdNumber - ack_cmd;
    float debt_norm = lh_clamp((float)raw_debt / 48.0f, 0.0f, 1.0f);

    float pw = cl_laghax_ping_weight->value;
    float jw = cl_laghax_jitter_weight->value;
    float lw = cl_laghax_loss_weight->value;
    float dw = cl_laghax_debt_weight->value;
    if (lh_loss_dominant) {
        jw *= 0.3f;
        lw *= 3.0f;
        disturb = fmaxf(disturb, lh_recent_loss      * 2.0f);
        disturb = fmaxf(disturb, lh_burst_score      * 0.5f);
        disturb = fmaxf(disturb, lh_rx_gap_score);
        disturb = fmaxf(disturb, lh_total_loss_ratio * 4.0f);
    }
    float ping_norm   = lh_clamp(ping   / 400.0f, 0.0f, 1.0f);
    float jitter_norm = lh_clamp(jitter / 50.0f,  0.0f, 1.0f);
    float gw = cl_laghax_gap_weight->value;
    float gap = lh_authority_gap;
    float net_total = pw + jw + lw + dw + gw;
    float net_stress = (net_total > 0.0f)
        ? lh_clamp((pw*ping_norm + jw*jitter_norm + lw*disturb
                    + dw*debt_norm + gw*gap) / net_total, 0.0f, 1.0f)
        : 0.0f;

    float err_sum = 0.0f;
    int   err_n   = 0;
    int   corr_1s = 0;
    for (int i = 0; i < LH_EV_RING; i++) {
        unsigned t = lh_ev_time[i];
        if (!t || now - t > 10000u)
            continue;
        err_sum += lh_ev_mag_x10[i] / 10.0f;
        err_n++;
        if (now - t <= 1000u)
            corr_1s++;
    }
    float err_avg    = err_n ? err_sum / err_n : 0.0f;
    float err_above  = lh_clamp(err_avg - 8.0f, 0.0f, 48.0f) / 48.0f;
    float corr_norm  = lh_clamp((float)corr_1s / 8.0f, 0.0f, 1.0f);
    float pred_stress = lh_clamp(err_above * 0.6f + corr_norm * 0.4f, 0.0f, 1.0f);

    lh_hud_cache.mode          = lh_effective_mode();
    lh_hud_cache.window_ms     = lh_window_ms;
    lh_hud_cache.net_stress    = net_stress;
    lh_hud_cache.pred_stress   = pred_stress;
    lh_hud_cache.total_stress  = lh_clamp(net_stress + pred_stress, 0.0f, 1.0f);
    lh_hud_cache.jitter        = jitter;
    lh_hud_cache.disturbance   = disturb;
    lh_hud_cache.debt          = raw_debt;
    lh_hud_cache.corr_count    = corr_1s;
    lh_hud_cache.frame_gap     = lh_frame_gap_dbg;
    lh_hud_cache.authority_gap = gap;
}

/* Production clock: the wall time the whole client runs on.  The fixture
 * drives lh_refresh_hud_stress_at_ with a PINNED synthetic clock instead -
 * the aging proof must not depend on process uptime (Codex round-3 B1). */
static void lh_refresh_hud_stress_(void)
{
    lh_refresh_hud_stress_at_(cls.realtime);
}

bool LH_GetStats(lh_stats_t *out)
{
    if (!lh_hud_widget_visible())
        return false;
    if (lh_effective_mode() <= 0)
        return false;
    if (cls.state != ca_active)
        return false;
    lh_refresh_hud_stress_();
    *out = lh_hud_cache;
    return true;
}

/* Q2PRO-X 1.5 — see laghax.h.  Mirrors OTH_GetScale(): the cvar is a plain
 * "how much bigger" multiplier for the user, and the draw path wants its
 * reciprocal because a smaller logical workspace makes the text larger. */
float LH_GetScale(void)
{
    float s = cl_laghax_hud_scale ? cl_laghax_hud_scale->value : 1.0f;

    if (s < 0.5f) s = 0.5f;
    if (s > 2.0f) s = 2.0f;
    return 1.0f / s;
}

/* Q2PRO-X 1.5 — see laghax.h.  The Ping adaptation row asks a narrower
 * question than LH_GetStats(): the smoothing ALGORITHM being off must not
 * hide the real/adapted ping.  Every HUD-visibility policy still applies in
 * full (PO ruling below); this can never turn LagHax or its HUD on. */
bool LH_HudAllowedForNetworkRow(void)
{
    if (cls.state != ca_active)
        return false;

    /* PO Bugs/2 2026-08-07: the ping-adaptation rows are PART of the LagHax
     * HUD, so every hide policy (master, deathmatch 0, LOCAL server, demo)
     * applies to them exactly as to the widget body.  This function used to
     * re-implement only master+demo, so "hide on a local server" hid the
     * widget but leaked the padapt rows.  One policy, one place. */
    return lh_hud_widget_visible();
}

/* Legacy alias — kept for any call sites not yet updated. */
void LH_Reset(void)
{
    LH_HardReset();
}

/* =========================================================
 * HUD edit mode (Q2PRO-X OLED follow-up 3)
 * ========================================================= */

// Cached last-drawn rect in raw window pixels — filled every frame by
// SCR_DrawLaghax via LH_SetHudDrawRect so the input-side query
// LH_HudContainsWindowPoint() does not need to recompute the HUD layout.
static bool     lh_last_rect_valid;
static int      lh_last_rect_x, lh_last_rect_y, lh_last_rect_w, lh_last_rect_h;
static bool     lh_last_cfg_rect_valid;
static int      lh_last_cfg_x, lh_last_cfg_y, lh_last_cfg_w, lh_last_cfg_h;

static void LH_OpenSettingsMenu(void)
{
    lh_edit_active = false;
    lh_edit_dragging = false;
    UI_OpenMenu(UIMENU_DEFAULT);
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_laghax\n");
}

static bool lh_point_in_rect(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

bool LH_GetHudPosition(int *x, int *y)
{
    if (!cl_laghax_hud_x || !cl_laghax_hud_y)
        return false;
    // -1 is the "unset" sentinel (default); any other value is a real
    // user-chosen position.
    if (cl_laghax_hud_x->integer < 0 || cl_laghax_hud_y->integer < 0)
        return false;
    if (x) *x = cl_laghax_hud_x->integer;
    if (y) *y = cl_laghax_hud_y->integer;
    return true;
}

void LH_SetHudPosition(int x, int y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    Cvar_SetInteger(cl_laghax_hud_x, x, FROM_MENU);
    Cvar_SetInteger(cl_laghax_hud_y, y, FROM_MENU);
}

void LH_ResetHudPosition(void)
{
    Cvar_SetInteger(cl_laghax_hud_x, -1, FROM_MENU);
    Cvar_SetInteger(cl_laghax_hud_y, -1, FROM_MENU);
}

bool LH_IsHudWorkspaceFull(void)
{
    if (!cl_laghax_hud_pillarbox_workspace ||
        !cl_laghax_hud_pillarbox_workspace->integer)
        return false;
    return scr_present.active;
}

bool LH_HudEditActive(void)
{
    return lh_edit_active;
}

void LH_HudEditToggle(void)
{
    lh_edit_active = !lh_edit_active;
    lh_edit_dragging = false;
    // Re-evaluate mouse grab state: entering edit mode releases the grab so
    // the cursor becomes visible; exiting re-grabs if gameplay wants it.
    IN_Activate();
}

static void LH_HudEditCmd_f(void)
{
    LH_HudEditToggle();
    if (lh_edit_active) {
        Com_Printf("laghax HUD edit mode ON — left-drag to move, Enter/Escape to exit.\n");
    } else {
        Com_Printf("laghax HUD edit mode OFF.\n");
    }
}

static void LH_HudResetCmd_f(void)
{
    LH_ResetHudPosition();
    Com_Printf("laghax HUD position reset to default (top-right of workspace).\n");
}

bool LH_HudKeyEvent(int key, bool down)
{
    if (!lh_edit_active)
        return false;

    // Mouse-up always releases drag.
    if (!down) {
        if (key == K_MOUSE1)
            lh_edit_dragging = false;
        return true;        // swallow release in edit mode
    }

    switch (key) {
    case K_MOUSE1: {
        if (lh_last_cfg_rect_valid &&
            lh_point_in_rect(lh_edit_mouse_x, lh_edit_mouse_y,
                             lh_last_cfg_x, lh_last_cfg_y,
                             lh_last_cfg_w, lh_last_cfg_h)) {
            LH_OpenSettingsMenu();
            return true;
        }

        // Start drag iff click lands inside the HUD rect.
        if (lh_last_rect_valid &&
            lh_edit_mouse_x >= lh_last_rect_x &&
            lh_edit_mouse_y >= lh_last_rect_y &&
            lh_edit_mouse_x <  lh_last_rect_x + lh_last_rect_w &&
            lh_edit_mouse_y <  lh_last_rect_y + lh_last_rect_h) {
            lh_edit_dragging = true;
            lh_edit_drag_mx = lh_edit_mouse_x;
            lh_edit_drag_my = lh_edit_mouse_y;
            // Seed with current custom position, or 0,0 as fallback so the
            // drag math has a stable origin.
            int hx = 0, hy = 0;
            LH_GetHudPosition(&hx, &hy);
            lh_edit_drag_hud_x = hx;
            lh_edit_drag_hud_y = hy;
        }
        return true;
    }

    case K_ENTER:
    case K_KP_ENTER:
    case K_ESCAPE:
        LH_HudEditToggle();
        Com_Printf("laghax HUD edit mode OFF.\n");
        return true;

    default:
        // Swallow everything in edit mode so gameplay binds do not fire
        // while the user is manipulating the HUD with the keyboard/mouse.
        return true;
    }
}

void LH_HudMouseEvent(int mx, int my)
{
    lh_edit_mouse_x = mx;
    lh_edit_mouse_y = my;

    if (!lh_edit_active || !lh_edit_dragging)
        return;

    // Convert the drag delta from raw window pixels to HUD-logical pixels.
    // SCR_GetHudScale returns 1/N (integer-N scaled UI), so 1 physical
    // pixel = hud_scale HUD pixels. hud_scale is consistent across content
    // and full-window workspaces because it is derived from r_config.
    float scale = SCR_GetHudScale();
    if (scale <= 0.0f) scale = 1.0f;

    int dx_phys = mx - lh_edit_drag_mx;
    int dy_phys = my - lh_edit_drag_my;
    // Follow-up review fix: use sign-aware rounding. `(int)(x + 0.5f)` for
    // negative deltas biases toward zero, e.g. -2.5 → -2 rather than -3, so
    // dragging left/up needed more physical movement than right/down to move
    // the HUD the same amount. Q_rint() is the shared round-half-away-from-
    // zero helper from shared.h and stays symmetric across both signs.
    int new_hx = lh_edit_drag_hud_x + Q_rint(dx_phys * scale);
    int new_hy = lh_edit_drag_hud_y + Q_rint(dy_phys * scale);

    if (new_hx < 0) new_hx = 0;
    if (new_hy < 0) new_hy = 0;

    LH_SetHudPosition(new_hx, new_hy);
}

bool LH_HudContainsWindowPoint(int mx, int my)
{
    if (!lh_last_rect_valid)
        return false;
    return (mx >= lh_last_rect_x && my >= lh_last_rect_y &&
            mx <  lh_last_rect_x + lh_last_rect_w &&
            my <  lh_last_rect_y + lh_last_rect_h);
}

void LH_SetHudDrawRect(int win_x, int win_y, int win_w, int win_h)
{
    lh_last_rect_valid = true;
    lh_last_rect_x = win_x;
    lh_last_rect_y = win_y;
    lh_last_rect_w = win_w;
    lh_last_rect_h = win_h;
}

void LH_SetHudSettingsButtonRect(int win_x, int win_y, int win_w, int win_h)
{
    lh_last_cfg_rect_valid = true;
    lh_last_cfg_x = win_x;
    lh_last_cfg_y = win_y;
    lh_last_cfg_w = win_w;
    lh_last_cfg_h = win_h;
}

bool LH_HudHandleClick(void)
{
    if (!cl_laghax_hud || !cl_laghax_hud->integer)
        return false;
    if (lh_effective_mode() <= 0)
        return false;
    if (cls.state != ca_active)
        return false;
    if (!lh_last_cfg_rect_valid)
        return false;
    if (!lh_point_in_rect(lh_edit_mouse_x, lh_edit_mouse_y,
                          lh_last_cfg_x, lh_last_cfg_y,
                          lh_last_cfg_w, lh_last_cfg_h))
        return false;

    LH_OpenSettingsMenu();
    return true;
}

static const cmdreg_t lh_cmds[] = {
    { "laghax_hud_edit",  LH_HudEditCmd_f  },
    { "laghax_hud_reset", LH_HudResetCmd_f },
    { NULL }
};

/* =========================================================================
 * HUD AUTO-HIDE (PO, 2026-08-06): with cl_laghax_hud_auto_hide on, the HUD
 * leaves the screen after cl_laghax_hud_auto_hide_sec seconds WITHOUT
 * CHANGES and comes back on:
 *   - the NETWORK side of the stress model going non-green (net_stress at or
 *     past the same 0.35 threshold that turns the HUD text yellow).  The
 *     PREDICTION-error side is deliberately NOT a trigger: riding a lift
 *     spikes the prediction error ("напряжение") by construction and the PO
 *     classified those spikes as non-critical noise;
 *   - any predict switching on or off - the user toggles AND the automatic
 *     ping gate opening/closing (that is what enables/disables them all);
 *   - entering HUD edit mode or a fresh server connection.
 * While visible, the same two conditions keep it on screen; once both are
 * quiet for the whole delay it hides again and waits for the next trigger.
 * ========================================================================= */

static uint32_t lh_ah_predict_fingerprint_(void)
{
    /* The stable identity of "which predicts are effectively on".  The gate
     * status covers the automatic side; the cvars cover the user side.  The
     * countdown timers deliberately do NOT participate - they tick every
     * frame and would pin the HUD on screen forever. */
    static cvar_t *cv[12];
    static const char *names[12] = {
        "cl_predict_weapons_enable", "cl_predict_rockets",
        "cl_predict_railgun", "cl_predict_shotgun",
        "cl_predict_super_shotgun", "cl_predict_chaingun",
        "cl_predict_machinegun", "cl_predict_blaster",
        "cl_predict_grenades", "cl_predict_hand_grenades",
        "cl_predict_hyperblaster", "cl_predict_players",
    };
    uint32_t fp = 2166136261u;
    ghost_ping_gate_status_t pg;
    Ghost_GetPingGateStatus(&pg);
    fp = (fp ^ (pg.master_enabled   ? 1u : 0u)) * 16777619u;
    fp = (fp ^ (pg.adaptive_enabled ? 1u : 0u)) * 16777619u;
    fp = (fp ^ (pg.gate_open        ? 1u : 0u)) * 16777619u;
    fp = (fp ^ (pg.gate_base_open   ? 1u : 0u)) * 16777619u;
    for (int i = 0; i < 12; i++) {
        if (!cv[i])
            cv[i] = Cvar_FindVar(names[i]);
        fp = (fp ^ (uint32_t)(cv[i] ? cv[i]->integer : 0)) * 16777619u;
    }
    return fp;
}

bool LH_HudAutoHidden(float net_stress, bool have_lh)
{
    static uint32_t last_fp;
    static bool     fp_valid;
    static unsigned last_important_ms;
    static int      last_conn_state = -1;
    static int      last_servercount = -1;

    if (!cl_laghax_hud_auto_hide || !cl_laghax_hud_auto_hide->integer) {
        fp_valid = false;               /* re-arm cleanly on next enable */
        return false;
    }

    unsigned now = cls.realtime;
    bool important = false;

    /* a fresh connection always presents the HUD once */
    if ((int)cls.state != last_conn_state) {
        last_conn_state = (int)cls.state;
        important = true;
    }
    /* ... and so does EVERY new server spawn: a map restart or a server
     * change can pass between two draw-side evaluations without an observed
     * state transition (active -> active), but the server spawn count always
     * moves.  The HUD must come back on every map/server and only then hide
     * again once things are quiet. */
    if (cl.servercount != last_servercount) {
        last_servercount = cl.servercount;
        important = true;
    }
    /* the user is editing the layout: never hide under the cursor */
    if (LH_HudEditActive())
        important = true;
    /* the settings menu is open: position, opacity and scale are tuned by
     * eye, so the widget must be on screen the whole time (PO) */
    if (cls.key_dest & KEY_MENU)
        important = true;

    uint32_t fp = lh_ah_predict_fingerprint_();
    if (!fp_valid) {
        fp_valid = true;
        last_fp = fp;
        important = true;               /* first evaluation: visible, arm timer */
    } else if (fp != last_fp) {
        last_fp = fp;
        important = true;               /* a predict switched on or off */
    }

    /* the network side of the stress model is not green */
    if (have_lh && net_stress >= 0.35f)
        important = true;

    if (important)
        last_important_ms = now;

    unsigned delay_ms = (unsigned)Cvar_ClampValue(cl_laghax_hud_auto_hide_sec,
                                                  1, 60) * 1000u;
    return now - last_important_ms > delay_ms;
}

/* Diagnostic probe: drive the auto-hide evaluator with a synthetic
 * net_stress and print the verdict.  `laghax_ah_probe <net_stress>`. */
static int lh_ah_asserted, lh_ah_failed;

static void lh_ah_probe_f_(void)
{
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "result")) {
        Com_Printf("LAGAH RESULT: %d asserted, %d failed\n",
                   lh_ah_asserted, lh_ah_failed);
        lh_ah_asserted = lh_ah_failed = 0;
        return;
    }
    float ns = (Cmd_Argc() > 1) ? (float)atof(Cmd_Argv(1)) : 0.0f;
    bool hidden = LH_HudAutoHidden(ns, true);
    if (Cmd_Argc() > 2) {
        bool expect_hidden = atoi(Cmd_Argv(2)) != 0;
        lh_ah_asserted++;
        if (hidden != expect_hidden) {
            lh_ah_failed++;
            Com_Printf("LAGAH FAIL: expected %s\n",
                       expect_hidden ? "HIDDEN" : "VISIBLE");
        }
    }
    Com_Printf("laghax_ah_probe: net_stress=%.2f -> %s (auto_hide=%d, delay=%ds)\n",
               ns, hidden ? "HIDDEN" : "VISIBLE",
               cl_laghax_hud_auto_hide ? cl_laghax_hud_auto_hide->integer : -1,
               cl_laghax_hud_auto_hide_sec ? cl_laghax_hud_auto_hide_sec->integer : -1);
}

/* Telemetry-freshness fixture (laghax_stats_fixture) - Codex round 2.
 * Seeds the timestamped evidence ring directly (the seam the event path
 * writes), runs the REAL per-frame refresh, and proves: red from fresh
 * evidence, GREEN again purely by AGING (no correction event needed), and
 * a hard reset clearing both the display cache and the ring. */
static int lhsfx_asserted, lhsfx_failed;

static void lhsfx_check_(bool ok, const char *name)
{
    lhsfx_asserted++;
    if (!ok) {
        lhsfx_failed++;
        Com_Printf("LAGST FAIL: %s\n", name);
    } else {
        Com_Printf("LAGST ok: %s\n", name);
    }
}

static void lh_stats_fixture_f_(void)
{
    lhsfx_asserted = lhsfx_failed = 0;

    char keep_mode[8];
    Q_strlcpy(keep_mode, cl_laghax->string, sizeof(keep_mode));
    Cvar_Set("cl_laghax", "2");          /* the adaptive stress model */

    LH_HardReset();
    /* PINNED synthetic clock: the proof is identical at second 0 of the
     * process and at hour 3 - uptime is not an input (Codex round-3 B1). */
    const unsigned T0 = 100000u;

    /* fresh heavy evidence -> the refresh must show red pred stress */
    for (int i = 0; i < 4; i++) {
        lh_ev_time[i] = T0 - 100 * i;
        lh_ev_mag_x10[i] = 500;          /* 50 wu each */
    }
    lh_ev_head = 4;
    lh_refresh_hud_stress_at_(T0);
    lhsfx_check_(lh_hud_cache.pred_stress > 0.30f,
                 "seeded: fresh 50wu evidence turns the prediction side red");

    /* the SAME evidence, the SAME entries - only the CLOCK moves past the
     * 10 s window: green again with NO correction event ever happening */
    lh_refresh_hud_stress_at_(T0 + 11000u);
    lhsfx_check_(lh_hud_cache.pred_stress == 0.0f,
                 "aging: the evidence expires by TIME alone, no event needed");

    /* the hard reset clears the display cache and the ring */
    for (int i = 0; i < 4; i++) {
        lh_ev_time[i] = T0;
        lh_ev_mag_x10[i] = 500;
    }
    lh_refresh_hud_stress_at_(T0);
    LH_HardReset();
    lhsfx_check_(lh_hud_cache.pred_stress == 0.0f
                 && lh_hud_cache.net_stress == 0.0f
                 && lh_hud_cache.total_stress == 0.0f,
                 "reset: the display cache is cleared");
    bool ring_clear = true;
    for (int i = 0; i < LH_EV_RING; i++)
        if (lh_ev_time[i])
            ring_clear = false;
    lhsfx_check_(ring_clear, "reset: the evidence ring is cleared");
    lh_refresh_hud_stress_at_(T0);
    lhsfx_check_(lh_hud_cache.pred_stress == 0.0f,
                 "reset: the refresh stays green from the clean sheet");

    Cvar_Set("cl_laghax", keep_mode);
    Com_Printf("LAGST RESULT: %d asserted, %d failed\n",
               lhsfx_asserted, lhsfx_failed);
}

void LH_Init(void)
{
    cl_laghax               = Cvar_Get("cl_laghax",               "0",   CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_debug         = Cvar_Get("cl_laghax_debug",         "0",   CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_maxms         = Cvar_Get("cl_laghax_maxms",         "75",  CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_maxwindow     = Cvar_Get("cl_laghax_maxwindow",     "60",  CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_minerror      = Cvar_Get("cl_laghax_minerror",      "1.0", CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_ping_weight   = Cvar_Get("cl_laghax_ping_weight",   "0.4", CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_jitter_weight = Cvar_Get("cl_laghax_jitter_weight", "0.4", CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_loss_weight   = Cvar_Get("cl_laghax_loss_weight",   "0.2", CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_debt_weight   = Cvar_Get("cl_laghax_debt_weight",   "0.3", CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_gap_weight    = Cvar_Get("cl_laghax_gap_weight",    "0.25",CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud           = Cvar_Get("cl_laghax_hud",           "0",   CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_auto_hide = Cvar_Get("cl_laghax_hud_auto_hide", "0",
                                       CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_auto_hide_sec = Cvar_Get("cl_laghax_hud_auto_hide_sec", "10",
                                       CVAR_Q2PROXCFG_GLOBAL);
    Cmd_AddCommand("laghax_ah_probe", lh_ah_probe_f_);
    Cmd_AddCommand("laghax_stats_fixture", lh_stats_fixture_f_);
    cl_laghax_hud_alpha     = Cvar_Get("cl_laghax_hud_alpha",     "0.85",
                                       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_scale     = Cvar_Get("cl_laghax_hud_scale",     "1.0",
                                       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Content toggle for the Ping adaptation rows. Default ON, but the rows
     * only exist while ping adaptation itself is enabled, so a user who never
     * turns that on sees no change. */
    Cvar_Get("cl_laghax_hud_show_ping_adapt", "1",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Visibility-policy toggles — default ON so the widget is hidden
     * in contexts where it's usually irrelevant. Affect the drawn
     * widget only. */
    cl_laghax_hud_hide_deathmatch0 =
        Cvar_Get("cl_laghax_hud_hide_deathmatch0", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_hide_demo =
        Cvar_Get("cl_laghax_hud_hide_demo", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* PO 2026-08-02: hidden on a local server by default. */
    cl_laghax_hud_hide_local =
        Cvar_Get("cl_laghax_hud_hide_local", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Follow-up 3 cvars.
    cl_laghax_hud_pillarbox_workspace =
        Cvar_Get("cl_laghax_hud_pillarbox_workspace", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_x =
        Cvar_Get("cl_laghax_hud_x", "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_y =
        Cvar_Get("cl_laghax_hud_y", "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // 0.97 laghax HUD content toggles — default ON.
    cl_laghax_hud_show_predict_params =
        Cvar_Get("cl_laghax_hud_show_predict_params", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_laghax_hud_show_physics_params =
        Cvar_Get("cl_laghax_hud_show_physics_params", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // 1.0 laghax HUD runtime-diagnostic block — default OFF.
    // Read by screen.c via Cvar_FindVar; this Cvar_Get just registers
    // the variable so it shows up in the global Q2PRO-X config and both
    // menu systems. Purely diagnostic: no gameplay path consults it.
    cl_laghax_hud_show_predict_runtime =
        Cvar_Get("cl_laghax_hud_show_predict_runtime", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_Register(lh_cmds);
}
