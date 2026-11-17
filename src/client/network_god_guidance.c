/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_guidance.c — the ONE deep decision module (corrective TZ §6).
 *
 * Every recipe below answers the player's question honestly:
 *   what, if anything, should I do now, why, what will it improve, what can
 *   it worsen, how will it be verified, and how do I undo it?
 * A problem with no safe client fix gets a manual check, a wait state or an
 * explicit "no client action reduces this" — never an invented Apply.
 *
 * Two wording defects from the review are structural regressions here:
 *   - downstream receive gaps NEVER offer packetdup (it protects upstream);
 *   - suppression NEVER claims a rate cause (rate vs fragment is unproven).
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "network_god_guidance.h"

/* Priority classes, exactly TZ 6.5.  1 is strongest. */
int ng_guidance_class(ng_guid_id_t id)
{
    switch (id) {
    case NG_GUID_LAB_ACTIVE:     return 1;
    case NG_GUID_ROLLBACK:
    case NG_GUID_GUARDIAN:       return 2;
    case NG_GUID_LOCAL_STALL:    return 3;
    case NG_GUID_ACTION_FLIGHT:  return 4;
    case NG_GUID_ACTION_RESULT:  return 5;
    case NG_GUID_COOLDOWN:       return 6;
    case NG_GUID_UP_GAPS:
    case NG_GUID_CADENCE:
    case NG_GUID_RTT_VARIATION:  return 7;   /* actionable when eligible     */
    case NG_GUID_HIGH_RTT:
    case NG_GUID_DOWN_GAPS:
    case NG_GUID_REORDER:
    case NG_GUID_SUPPRESSION:
    case NG_GUID_BACKLOG:
    case NG_GUID_PACING:         return 8;   /* manual/external remedy       */
    case NG_GUID_INSUFFICIENT:   return 9;
    case NG_GUID_HEALTHY:        return 10;
    /* Weaker than healthy: an unactionable observation never headlines. */
    case NG_GUID_REORDER_AMBIG:  return 11;
    /* Status FACTS about running modules (PO 2026-08-02: «Щит джиттера
     * сглаживает других игроков» is a statement, not an instruction).  They
     * live in Events/Modules; the headline belongs to a real proposal or to
     * the honest healthy/collecting answer, so these rank below both. */
    case NG_GUID_PING_ADAPT:
    case NG_GUID_AUTOPORT_SCAN:
    case NG_GUID_JITTER_ACTIVE:  return 12;
    default:                     return 12;
    }
}

static ng_guid_item_t *guid_push(ng_guidance_set_t *out, ng_guid_id_t id)
{
    ng_guid_item_t *g;

    if (out->count >= NG_GUID_MAX_ITEMS)
        return NULL;
    g = &out->item[out->count++];
    memset(g, 0, sizeof(*g));
    g->id = id;
    g->control = NG_CTRL_COUNT;
    g->token = (out->epoch << 8) ^ ((uint32_t)id * 2654435761u) ^ 1u;
    return g;
}

static void guid_step(ng_guid_item_t *g, ng_guid_actor_t actor,
                      ng_guid_msg_t msg)
{
    if (g && g->step_count < 4) {
        g->steps[g->step_count].actor = actor;
        g->steps[g->step_count].msg = msg;
        g->step_count++;
    }
}

/* Local-side steps built from MEASURED facts (PO 2026-08-02).  Each line
 * either names a number or is not shown at all: telling an Ethernet player
 * to try a cable, or blaming downloads on an idle NIC, is exactly the
 * "пальцем в небо" the PO rejected. */
static void guid_traffic_fact(ng_guid_item_t *g, const ng_guid_input_t *in)
{
    bool high;

    if (!in->host_have_bytes)
        return;
    high = in->host_traffic_state == NG_TRAFFIC_RX ||
           in->host_traffic_state == NG_TRAFFIC_TX ||
           in->host_traffic_state == NG_TRAFFIC_BOTH;
    /* The first adapter read is only a baseline.  `have_bytes` is already
     * true at that point, but there is no rate interval yet; calling it idle
     * would turn absence of evidence into a measured conclusion. */
    if (in->host_traffic_state == NG_TRAFFIC_QUIET) {
        guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_NIC_IDLE);
        return;
    }
    if (!high)
        return;
    /* A busy adapter is not automatically the cause of a bad game.  When a
     * quiet/busy comparison disproves correlation, do not send the player on
     * a pointless application-closing ritual. */
    if (in->host_traffic_impact == NG_TRAFFIC_IMPACT_NONE) {
        guid_step(g, NG_ACTOR_NETWORK_GOD,
                  NG_MSG_STEP_TRAFFIC_NO_IMPACT);
        return;
    }
    if (in->host_source_mask & NG_HOST_SOURCE_STEAM)
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_PAUSE_STEAM);
    if (in->host_source_mask & NG_HOST_SOURCE_TORRENT)
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_PAUSE_TORRENT);
    if (in->host_source_mask & NG_HOST_SOURCE_WINDOWS_UPDATE)
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_CHECK_WINDOWS_UPDATE);
    if (!in->host_source_mask)
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_OTHER_TRAFFIC);
}

static void guid_local_facts(ng_guid_item_t *g, const ng_guid_input_t *in)
{
    guid_traffic_fact(g, in);
    if (in->host_have_link) {
        if (in->host_wireless)
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_WIFI_MEASURED);
        else
            guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_WIRED_OK);
    }
    if (in->host_have_gateway && in->host_gateway_rtt_ms != NG_NO_VALUE)
        guid_step(g, in->host_gateway_rtt_ms > 5 ? NG_ACTOR_PLAYER
                                                 : NG_ACTOR_NETWORK_GOD,
                  in->host_gateway_rtt_ms > 5 ? NG_MSG_STEP_GATEWAY_BAD
                                              : NG_MSG_STEP_GATEWAY_OK);
}

static bool guid_perm_off(const ng_guid_input_t *in, ng_control_t control)
{
    switch (control) {
    case NG_CTRL_PACKETDUP:             return in->perm_off_packetdup;
    case NG_CTRL_LAGHAX_ADAPTIVE:       return in->perm_off_laghax;
    case NG_CTRL_JITTER_SHIELD:         return in->perm_off_jitter;
    case NG_CTRL_AUTOPORT_NEXT_CONNECT: return in->perm_off_autoport;
    default:                            return false;
    }
}

/* An actionable control renders CAN_APPLY only when everything is true; in
 * Diagnosis mode it renders BLOCKED with a typed link to the mode setting,
 * never a live Apply and never a pretended absence (TZ 6.4).  A control
 * whose PERMISSION is off says so and links the Permissions page — waiting
 * for evidence that can never admit is a lie (PO 2026-08-02). */
static void guid_actionable(ng_guid_item_t *g, const ng_guid_input_t *in,
                            ng_control_t control)
{
    g->control = control;
    if (in->pending_valid && in->pending_control == control && in->can_apply) {
        g->state = NG_GS_CAN_APPLY;
        g->action = NG_GACT_APPLY_FROZEN_ACTION;
        g->args[2] = (int)in->pending_requested;
        g->args[3] = (int)in->pending_proposed;
    } else if (guid_perm_off(in, control)) {
        g->state = NG_GS_BLOCKED;
        g->blocked_reason = NG_MSG_BLK_PERMISSION;
        g->action = NG_GACT_OPEN_PAGE;
        g->page = NG_PAGE_PERMISSIONS;
    } else if (in->mode == 1) {
        g->state = NG_GS_BLOCKED;
        g->blocked_reason = NG_MSG_BLK_MODE;
        g->action = NG_GACT_OPEN_PAGE;
        g->page = NG_PAGE_NETWORK_GOD;
    } else {
        g->state = NG_GS_WAIT;
        g->blocked_reason = NG_MSG_BLK_EVIDENCE;
    }
}

void ng_guidance_build(const ng_guid_input_t *in, ng_guidance_set_t *out)
{
    const ng_guid_diag_row_t *d;
    ng_guid_item_t *g;

    if (!in || !out)
        return;
    {
        uint32_t epoch = out->epoch + 1u;
        memset(out, 0, sizeof(*out));
        out->epoch = epoch ? epoch : 1u;
    }
    out->primary = -1;

    /* ── 1. synthetic Lab owns the screen ──────────────────────────────── */
    if (in->lab_armed) {
        g = guid_push(out, NG_GUID_LAB_ACTIVE);
        g->state = NG_GS_SYNTHETIC;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_LAB_ON;
        g->synthetic = true;
        if (in->can_stop_lab)
            g->action = NG_GACT_STOP_LAB;
    }

    /* ── 2. rollback / recovery incidents ──────────────────────────────── */
    if (in->guardian_state > 0) {
        g = guid_push(out, NG_GUID_GUARDIAN);
        g->state = NG_GS_RECOVERY;
        g->role = NG_ROLE_SAFETY;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_GUARDIAN;
        g->args[0] = (int)in->guardian_attempts;
        if (in->can_cancel_guardian)
            g->action = NG_GACT_CANCEL_GUARDIAN;
    }
    if (in->gov_state == NG_GOV_ROLLING_BACK ||
        (in->gov_verdict == NG_VERIFY_GUARD_REGRESSED ||
         in->gov_verdict == NG_VERIFY_WORSE) ||
        (in->gov_state == NG_GOV_COOLDOWN &&
         in->gov_verdict != NG_VERIFY_IMPROVED &&
         in->gov_verdict != NG_VERIFY_PENDING)) {
        if (in->gov_state == NG_GOV_ROLLING_BACK ||
            in->gov_state == NG_GOV_COOLDOWN) {
            g = guid_push(out, NG_GUID_ROLLBACK);
            g->state = NG_GS_ROLLED_BACK;
            g->role = NG_ROLE_SAFETY;
            g->actor = NG_ACTOR_NETWORK_GOD;
            g->msg = NG_MSG_ACTION_ROLLBACK;
            g->rollback = NG_MSG_ROLL_WORSE_OR_GUARD;
        }
    }

    /* ── 3. local stall contaminates the evidence ──────────────────────── */
    d = &in->diag[NG_DIAG_LOCAL_STALL];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_LOCAL_STALL);
        g->state = NG_GS_MANUAL_CHECK;
        g->role = NG_ROLE_MEASUREMENT;
        g->actor = NG_ACTOR_PLAYER;
        g->diag = NG_DIAG_LOCAL_STALL;
        g->confidence = d->confidence;
        g->msg = NG_MSG_LOCAL_STALL;
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_PERF_HUD);
        guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_OBSERVE_60S);
        g->action = NG_GACT_OPEN_PAGE;
        g->page = NG_PAGE_PERF_HUD;
    }

    /* ── 4. an action in flight ────────────────────────────────────────── */
    if (in->gov_state == NG_GOV_WAITING_CONFIRMATION ||
        in->gov_state == NG_GOV_APPLYING ||
        in->gov_state == NG_GOV_SETTLING ||
        in->gov_state == NG_GOV_VERIFYING) {
        g = guid_push(out, NG_GUID_ACTION_FLIGHT);
        g->role = NG_ROLE_REMEDIATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->control = in->pending_valid ? in->pending_control
                                       : in->lease_control;
        g->args[0] = (int)in->verify_remaining_ms;
        switch (in->gov_state) {
        case NG_GOV_WAITING_CONFIRMATION:
            g->state = NG_GS_WAITING_CONFIRMATION;
            g->msg = NG_MSG_ACTION_WAITCONF;
            if (in->can_apply) {
                g->action = NG_GACT_APPLY_FROZEN_ACTION;
                g->args[2] = in->pending_requested;
                g->args[3] = in->pending_proposed;
            }
            break;
        case NG_GOV_APPLYING:
            g->state = NG_GS_APPLYING;
            g->msg = NG_MSG_ACTION_APPLYING;
            break;
        case NG_GOV_SETTLING:
            g->state = NG_GS_SETTLING;
            g->msg = NG_MSG_ACTION_SETTLING;
            if (in->can_undo) g->action = NG_GACT_UNDO;
            break;
        default:
            g->state = NG_GS_VERIFYING;
            g->msg = NG_MSG_ACTION_VERIFYING;
            if (in->can_undo) g->action = NG_GACT_UNDO;
            break;
        }
    }

    /* ── 5. a verified result, Undo/Keep legal ─────────────────────────── */
    if (in->gov_state == NG_GOV_STABLE && in->lease_held) {
        g = guid_push(out, NG_GUID_ACTION_RESULT);
        g->state = NG_GS_STABLE;
        g->role = NG_ROLE_REMEDIATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->control = in->lease_control;
        g->msg = NG_MSG_ACTION_STABLE;
        if (in->can_keep && in->lease_persistable)
            g->action = NG_GACT_KEEP;
        else if (in->can_undo)
            g->action = NG_GACT_UNDO;
    }

    /* ── 6. cooldown with real remaining time ──────────────────────────── */
    if (in->gov_state == NG_GOV_COOLDOWN && in->cooldown_remaining_ms) {
        g = guid_push(out, NG_GUID_COOLDOWN);
        g->state = NG_GS_COOLDOWN;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_COOLDOWN;
        g->args[0] = (int)(in->cooldown_remaining_ms / 1000u);
    }

    /* ── 7-8. the seventeen diagnosis recipes (TZ 6.6) ─────────────────── */

    /* Stable high real RTT is pushed FIRST: when the wire itself is far
     * (intercontinental route), distance IS the primary story, and every
     * other network complaint below is read in that context — telling a
     * Moscow player on a Chinese server to re-plug the Wi-Fi answers
     * nothing (PO, Bugs/1 22:48). */
    {
        const bool far_route =
            in->diag[NG_DIAG_HIGH_RTT].active &&
            !in->diag[NG_DIAG_HIGH_RTT].synthetic;

    d = &in->diag[NG_DIAG_HIGH_RTT];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_HIGH_RTT);
        g->state = NG_GS_MANUAL_CHECK;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_EXTERNAL;
        g->diag = NG_DIAG_HIGH_RTT;
        g->confidence = d->confidence;
        g->msg = NG_MSG_HIGH_RTT;
        g->args[0] = d->value;
        /* EXPERT Q2 advice (PO, Bugs/1 22:48): distance cannot be configured
         * away, so the honest card offers what actually helps a 300 ms game:
         * a nearer server, a ROUTE change via a game VPN/proxy exiting near
         * the server, the client's own masking tools (predicts / adaptive
         * laghax) — confirmed as already-on when they are — and channel
         * tuning for a far server.  Never an ISP checklist. */
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_NEARER_SERVER);
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_VPN_ROUTE);
        if (in->predicts_off) {
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_ENABLE_PREDICTS);
            g->action = NG_GACT_OPEN_PAGE;
            g->page = NG_PAGE_PREDICT;
        } else if (in->laghax_not_adaptive) {
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_LAGHAX_ADAPTIVE);
            g->action = NG_GACT_OPEN_PAGE;
            g->page = NG_PAGE_LAGHAX;
        } else {
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_TOOLS_ALREADY_ON);
            g->action = NG_GACT_OPEN_PAGE;
            g->page = NG_PAGE_CHANNEL;
        }
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_TUNE_CHANNEL);
    }
    d = &in->diag[NG_DIAG_SERVER_CLIENT_GAPS];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_UP_GAPS);
        g->role = NG_ROLE_REMEDIATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->diag = NG_DIAG_SERVER_CLIENT_GAPS;
        g->confidence = d->confidence;
        if (d->decaying) {
            /* The loss is NOT recurring: the diagnosis only burns down its
             * decay tail.  Waiting-for-evidence here was the perpetual
             * bare line the PO hit three times (2026-08-02): there is no
             * evidence to wait FOR while nothing is being lost. */
            g->state = NG_GS_NO_ACTION;
            g->msg = NG_MSG_UP_GAPS_DECAY;
        } else if (in->packetdup_at_max &&
            !(in->pending_valid && in->pending_control == NG_CTRL_PACKETDUP)) {
            /* The client-side remedy is exhausted: redundancy already sits
             * at the protocol ceiling.  Say THAT — «waiting for evidence»
             * here was a lie that hung for minutes (PO 2026-08-02). */
            g->msg = NG_MSG_UP_GAPS_MAXED;
            g->state = NG_GS_MANUAL_CHECK;
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_NEARER_SERVER);
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_VPN_ROUTE);
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_COPY_REPORT);
        } else {
            g->msg = NG_MSG_UP_GAPS;
            g->benefit = NG_MSG_BEN_FEWER_UPSTREAM_GAPS;
            g->tradeoff = NG_MSG_TRD_UPLOAD_BYTES;
            g->verify = NG_MSG_VER_GAP_CONSEQUENCES;
            g->rollback = NG_MSG_ROLL_BACKLOG;
            g->verify_window_ms = 20000;
            guid_actionable(g, in, NG_CTRL_PACKETDUP);
            if (g->state == NG_GS_WAIT && in->pd_wait != NG_PD_WAIT_NONE) {
                /* Name the exact thing being collected and its progress. */
                switch (in->pd_wait) {
                case NG_PD_WAIT_PRED:
                    g->blocked_reason = NG_MSG_WAITEV_PRED; break;
                case NG_PD_WAIT_SECOND_STEP:
                    g->blocked_reason = NG_MSG_WAITEV_SECOND_STEP; break;
                case NG_PD_WAIT_PATH:
                    g->blocked_reason = NG_MSG_WAITEV_PATH; break;
                case NG_PD_WAIT_BUDGET:
                    g->blocked_reason = NG_MSG_WAITEV_BUDGET; break;
                case NG_PD_WAIT_COSTLY:
                    g->blocked_reason = NG_MSG_WAITEV_COSTLY; break;
                case NG_PD_WAIT_GOV_BASELINE:
                    g->blocked_reason = NG_MSG_WAITEV_GOV_BASELINE; break;
                case NG_PD_WAIT_GOV_WINDOW:
                    g->blocked_reason = NG_MSG_WAITEV_GOV_WINDOW; break;
                case NG_PD_WAIT_GOV_COOLDOWN:
                    g->blocked_reason = NG_MSG_WAITEV_GOV_COOLDOWN; break;
                default:
                    g->blocked_reason = NG_MSG_WAITEV_CALM; break;
                }
                g->args[0] = in->pd_wait_have;
                g->args[1] = in->pd_wait_need;
                if (in->pd_wait == NG_PD_WAIT_COSTLY ||
                    in->pd_wait == NG_PD_WAIT_BUDGET) {
                    /* The client remedy is priced out - the honest cure is
                     * the ROUTE, same as the maxed-out case. */
                    guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_NEARER_SERVER);
                    guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_VPN_ROUTE);
                }
            }
        }
    }
    d = &in->diag[NG_DIAG_CADENCE_VARIATION];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_CADENCE);
        g->role = NG_ROLE_MITIGATION;      /* masks presentation, not cause */
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->diag = NG_DIAG_CADENCE_VARIATION;
        g->confidence = d->confidence;
        g->msg = NG_MSG_CADENCE;
        g->benefit = NG_MSG_BEN_SMOOTHER_REMOTE;
        g->tradeoff = NG_MSG_TRD_PRESENTATION_DELAY;
        g->verify = NG_MSG_VER_DISCONTINUITY;
        g->rollback = NG_MSG_ROLL_WORSE_OR_GUARD;
        g->verify_window_ms = 15000;
        guid_actionable(g, in, NG_CTRL_JITTER_SHIELD);
    }
    d = &in->diag[NG_DIAG_RTT_VARIATION];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_RTT_VARIATION);
        g->role = NG_ROLE_MITIGATION;
        g->actor = NG_ACTOR_PLAYER;
        g->diag = NG_DIAG_RTT_VARIATION;
        g->confidence = d->confidence;
        if (far_route) {
            g->msg = NG_MSG_RTT_VAR_FAR;
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_NEARER_SERVER);
            if (in->host_have_bytes)
                guid_traffic_fact(g, in);
            else
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_STOP_DOWNLOADS);
            guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_OBSERVE_60S);
        } else {
            g->msg = NG_MSG_RTT_VAR;
            if (in->host_have_link || in->host_have_bytes) {
                guid_local_facts(g, in);
                guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_OBSERVE_60S);
            } else {
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_STOP_DOWNLOADS);
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_TRY_CABLE);
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_CHECK_VPN);
                guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_OBSERVE_60S);
            }
        }
        if (in->pending_valid &&
            (in->pending_control == NG_CTRL_LAGHAX_ADAPTIVE ||
             in->pending_control == NG_CTRL_AUTOPORT_NEXT_CONNECT)) {
            g->benefit = in->pending_control == NG_CTRL_LAGHAX_ADAPTIVE
                       ? NG_MSG_BEN_SMOOTHER_CORRECTIONS : NG_MSG_BEN_BETTER_PORT;
            g->tradeoff = in->pending_control == NG_CTRL_LAGHAX_ADAPTIVE
                        ? NG_MSG_TRD_SMOOTH_WINDOW : NG_MSG_TRD_NEXT_CONNECT_ONLY;
            g->verify = in->pending_control == NG_CTRL_LAGHAX_ADAPTIVE
                      ? NG_MSG_VER_CORR_P95 : NG_MSG_VER_RTT_BEFORE_AFTER;
            g->rollback = NG_MSG_ROLL_DEBT;
            guid_actionable(g, in, in->pending_control);
        } else {
            g->state = NG_GS_MANUAL_CHECK;
        }
    }
    d = &in->diag[NG_DIAG_RECEIVE_GAPS];
    if (d->active && !d->synthetic) {
        /* MANDATORY regression (TZ 6.6): downstream loss NEVER offers
         * packetdup — redundancy protects the opposite direction. */
        g = guid_push(out, NG_GUID_DOWN_GAPS);
        g->state = NG_GS_MANUAL_CHECK;
        g->role = NG_ROLE_MITIGATION;
        g->actor = NG_ACTOR_PLAYER;
        g->diag = NG_DIAG_RECEIVE_GAPS;
        g->confidence = d->confidence;
        if (far_route) {
            /* On a far route the loss almost certainly lives on the route
             * itself: the honest lead is a nearer server; local checks only
             * EXCLUDE the local side. */
            g->msg = NG_MSG_DOWN_GAPS_FAR;
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_NEARER_SERVER);
            if (in->host_have_bytes)
                guid_traffic_fact(g, in);
            else
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_STOP_DOWNLOADS);
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_COPY_REPORT);
        } else {
            g->msg = NG_MSG_DOWN_GAPS;
            if (in->host_have_link || in->host_have_bytes)
                guid_local_facts(g, in);    /* facts, never a checklist */
            else {
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_STOP_DOWNLOADS);
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_TRY_CABLE);
                guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_CHECK_ROUTER);
            }
            guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_COPY_REPORT);
        }
    }
    d = &in->diag[NG_DIAG_REORDER];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_REORDER);
        g->state = NG_GS_MANUAL_CHECK;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_PLAYER;
        g->diag = NG_DIAG_REORDER;
        g->confidence = d->confidence;
        /* An ambiguous netchan refusal is an OBSERVATION, not advice: it
         * proves "duplicate or reorder" and nothing a player can act on.  It
         * keeps its Events card but must never headline WHAT TO DO NOW while
         * the verdict is healthy (PO 2026-08-02). */
        if (d->confidence < NG_CONF_STRONG) {
            g->id = NG_GUID_REORDER_AMBIG;
            g->state = NG_GS_NO_ACTION;
            g->role = NG_ROLE_INFORMATION;
            g->actor = NG_ACTOR_NETWORK_GOD;
        }
        g->msg = d->confidence >= NG_CONF_STRONG ? NG_MSG_REORDER_STRONG
                                                 : NG_MSG_REORDER_AMBIG;
        /* Reordering is born in the ROUTE, not in the player's flat: the
         * honest remedies are route-level. */
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_VPN_ROUTE);
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_COPY_REPORT);
    }
    d = &in->diag[NG_DIAG_SUPPRESSION];
    if (d->active && !d->synthetic) {
        /* MANDATORY regression: rate vs fragment is NOT proven; never
         * recommend a rate change from this diagnosis alone. */
        g = guid_push(out, NG_GUID_SUPPRESSION);
        g->state = NG_GS_WAIT;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->diag = NG_DIAG_SUPPRESSION;
        g->confidence = d->confidence;
        g->msg = NG_MSG_SUPPRESSION;
    }
    d = &in->diag[NG_DIAG_RELIABLE_BACKLOG];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_BACKLOG);
        g->state = NG_GS_WAIT;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->diag = NG_DIAG_RELIABLE_BACKLOG;
        g->confidence = d->confidence;
        g->msg = NG_MSG_BACKLOG;
        guid_step(g, NG_ACTOR_NETWORK_GOD, NG_MSG_STEP_WAIT_DRAIN);
        guid_step(g, NG_ACTOR_PLAYER, NG_MSG_STEP_COPY_REPORT);
        g->action = NG_GACT_COPY_REPORT;
    }
    d = &in->diag[NG_DIAG_COMMAND_PACING];
    if (d->active && !d->synthetic) {
        g = guid_push(out, NG_GUID_PACING);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->diag = NG_DIAG_COMMAND_PACING;
        g->confidence = d->confidence;
        /* Accurate meaning: the bypass fact, never "uneven commands" unless
         * pacing variation was separately measured (TZ 6.6). */
        g->msg = NG_MSG_PACING;
        g->args[0] = in->maxpackets_bypassed ? 1 : 0;
    }
    d = &in->diag[NG_DIAG_PING_ADAPT_ACTIVE];
    if (d->active) {
        g = guid_push(out, NG_GUID_PING_ADAPT);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_PLAYER;
        g->diag = NG_DIAG_PING_ADAPT_ACTIVE;
        g->msg = in->pa_delay_ms > 0 ? NG_MSG_PING_ADAPT_ON
                                     : NG_MSG_PING_ADAPT_IDLE;
        g->args[0] = in->pa_delay_ms;
        g->action = NG_GACT_OPEN_PAGE;
        g->page = NG_PAGE_PING_ADAPT;
    }
    if (in->autoport_scanning) {
        g = guid_push(out, NG_GUID_AUTOPORT_SCAN);
        g->state = NG_GS_WAIT;
        g->role = NG_ROLE_MEASUREMENT;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_AUTOPORT_SCAN;
        g->args[0] = in->autoport_percent < 0 ? 0 : in->autoport_percent;
    }
    }
    if (in->jitter_feature_on && !in->lab_armed) {
        g = guid_push(out, NG_GUID_JITTER_ACTIVE);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = in->jitter_engaged ? NG_MSG_JITTER_ON : NG_MSG_JITTER_WAITING;
        g->args[0] = in->jitter_buffer_ms;
        g->action = NG_GACT_OPEN_PAGE;
        g->page = NG_PAGE_JITTER;
    }

    /* ── 9-10. insufficient evidence / healthy ─────────────────────────── */
    if (!in->connected) {
        g = guid_push(out, NG_GUID_INSUFFICIENT);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_PLAYER;
        g->msg = NG_MSG_NOT_CONNECTED;
    } else if (in->demo) {
        g = guid_push(out, NG_GUID_INSUFFICIENT);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_PLAYER;
        g->msg = NG_MSG_DEMO;
    } else if (in->loading) {
        g = guid_push(out, NG_GUID_INSUFFICIENT);
        g->state = NG_GS_WAIT;
        g->role = NG_ROLE_MEASUREMENT;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_LOADING;
    } else if (!in->have_median ||
               in->diag[NG_DIAG_INSUFFICIENT_EVIDENCE].active) {
        g = guid_push(out, NG_GUID_INSUFFICIENT);
        g->state = NG_GS_WAIT;
        g->role = NG_ROLE_MEASUREMENT;
        g->actor = NG_ACTOR_NETWORK_GOD;
        g->msg = NG_MSG_COLLECTING;
        g->args[0] = (int)in->observe_permille;
    } else if (in->diag[NG_DIAG_HEALTHY].active) {
        g = guid_push(out, NG_GUID_HEALTHY);
        g->state = NG_GS_NO_ACTION;
        g->role = NG_ROLE_INFORMATION;
        g->actor = NG_ACTOR_NETWORK_GOD;
        /* Healthy speaks only for the collected window: with just the
         * minimum readiness it must not claim ALL evidence is complete. */
        g->msg = in->observe_permille >= 1000 ? NG_MSG_HEALTHY
                                              : NG_MSG_HEALTHY_PARTIAL;
        g->args[0] = in->real_median_ms;
        g->args[1] = in->real_p95_ms;
    }

    /* ── primary selection with pinning (TZ 6.5) ───────────────────────── */
    {
        int best = -1, best_class = 99, i;

        for (i = 0; i < out->count; i++) {
            int cl = ng_guidance_class(out->item[i].id);
            if (cl < best_class) {
                best_class = cl;
                best = i;
            } else if (cl == best_class && best >= 0 &&
                       out->item[i].id == in->prev_primary &&
                       out->item[best].id != in->prev_primary) {
                best = i;      /* pin: an equal-class previous primary stays */
            }
        }
        out->primary = best;
    }
}
