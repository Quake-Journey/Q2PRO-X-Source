/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god.c — Q2PRO-X 1.5 Network God, client owner.
 *
 * See network_god.h for the facade contract and network_god_core.h for the
 * engine-free logic this file drives.  This translation unit owns:
 *
 *   - cvars, commands and the public mode;
 *   - exact connection identity and generation;
 *   - the Fact Authority: the ONE latency ledger, receive health, server
 *     cadence and local-stall evidence;
 *   - the transport arbiter: the single `Netchan_SetSendAdapter` owner and
 *     the single physical wire-emission point;
 *   - the bounded analysis tick and the published immutable snapshot;
 *   - typed effective-policy getters and the Guided/Automatic commands.
 *
 * The Jitter Shield, the Connection Guardian, the Network Lab, the overlay/HUD
 * and the report writers are separate authorities in their own translation
 * units (TZ section 6); they share only `network_god_internal.h`.
 *
 * Off-state: `cl_network_god_mode 0` makes `ng.active` false, and every seam
 * below returns on that one already-hot boolean before touching anything.
 */

#include "client.h"
#include "client/ui.h"
#include "client/video.h"
#include "network_god_internal.h"
#include "network_god_overlay.h"
#include "laghax.h"
#include "net_autoport.h"
#include "server_timing.h"

#include <stdlib.h>
#include <time.h>

ng_state_t ng;

/* ======================================================================
 * cvars
 * ====================================================================== */

#define NG_FLAGS    (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)

#define NG_CVAR_LIST(X) \
    X(cl_network_god_mode,                  "0")    \
    X(cl_network_god_policy,                "0")    \
    X(cl_network_god_observe_sec,           "20")   \
    X(cl_network_god_cooldown_sec,          "30")   \
    X(cl_network_god_auto_rebaseline,        "1")    \
    X(cl_network_god_overlay,               "0")    \
    X(cl_network_god_overlay_alpha,         "0.92") \
    X(cl_network_god_overlay_scale,         "1.0")  \
    X(cl_network_god_overlay_hints,         "1")    \
    X(cl_network_god_traffic_monitor,       "0")    \
    X(cl_network_god_traffic_app_scan,      "0")    \
    X(cl_network_god_traffic_rx_kbps,       "1024") \
    X(cl_network_god_traffic_tx_kbps,       "256")  \
    X(cl_network_god_traffic_sustain_sec,   "10")   \
    X(cl_network_god_local_off,             "1")    \
    X(cl_network_god_overlay_local_off,     "1")    \
    X(cl_network_god_overlay_x,             "-1")   \
    X(cl_network_god_overlay_y,             "-1")   \
    X(cl_network_god_overlay_w,             "0")    \
    X(cl_network_god_overlay_h,             "0")    \
    X(cl_network_god_hud,                   "0")    \
    X(cl_network_god_hud_anchor,            "8")    \
    X(cl_network_god_hud_x,                 "0")    \
    X(cl_network_god_hud_y,                 "0")    \
    X(cl_network_god_hud_scale,             "1.0")  \
    X(cl_network_god_hud_alpha,             "0.90") \
    X(cl_network_god_hud_orientation,       "0")    \
    X(cl_network_god_hud_text_detail,       "0")    \
    X(cl_network_god_hud_labels,            "1")    \
    X(cl_network_god_hud_auto_hide,         "1")    \
    X(cl_network_god_hud_auto_hide_sec,     "5")    \
    X(cl_network_god_hud_palette,           "0")    \
    X(cl_network_god_hud_motion,            "2")    \
    X(cl_network_god_history_sec,           "180")  \
    X(cl_network_god_report_include_server, "0")    \
    X(cl_network_god_debug,                 "0")    \
    X(cl_network_god_auto_laghax,           "1")    \
    X(cl_network_god_auto_packetdup,        "1")    \
    X(cl_network_god_auto_jitter_shield,    "0")    \
    X(cl_network_god_auto_autoport,         "0")    \
    X(cl_network_god_auto_guardian,         "0")    \
    X(cl_network_god_auto_confirmed,        "0")    \
    X(cl_network_god_jitter_shield,         "0")    \
    X(cl_network_god_jitter_mode,           "0")    \
    X(cl_network_god_jitter_fixed_ms,       "20")   \
    X(cl_network_god_jitter_max_ms,         "60")   \
    X(cl_network_god_jitter_percentile,     "95")   \
    X(cl_network_god_jitter_debug,          "0")    \
    X(cl_network_god_guardian,              "0")    \
    X(cl_network_god_guardian_silence_ms,   "0")    \
    X(cl_network_god_guardian_attempts,     "3")    \
    X(cl_network_god_guardian_backoff_ms,   "1000") \
    X(cl_network_god_guardian_debug,        "0")    \
    X(cl_network_lab_direction,             "2")    \
    X(cl_network_lab_delay_ms,              "0")    \
    X(cl_network_lab_jitter_ms,             "0")    \
    X(cl_network_lab_jitter_distribution,   "0")    \
    X(cl_network_lab_loss_pct,              "0")    \
    X(cl_network_lab_loss_model,            "0")    \
    X(cl_network_lab_burst_mean,            "3")    \
    X(cl_network_lab_reorder_pct,           "0")    \
    X(cl_network_lab_reorder_window,        "2")    \
    X(cl_network_lab_bandwidth_kbps,        "0")    \
    X(cl_network_lab_seed,                  "1")    \
    X(cl_network_lab_allow_remote,          "0")    \
    X(cl_network_lab_debug,                 "0")

#define NG_DECL(name, def)  static cvar_t *name;
NG_CVAR_LIST(NG_DECL)
#undef NG_DECL

/* Foreign cvars this module only READS, never writes. */
static cvar_t *ng_ref_rate;
static cvar_t *ng_ref_updaterate;
static cvar_t *ng_ref_maxpackets;
static cvar_t *ng_ref_packetdup;
static cvar_t *ng_ref_batchcmds;
static cvar_t *ng_ref_instantpacket;
static cvar_t *ng_ref_laghax;
static cvar_t *ng_ref_fixedmove;
static cvar_t *ng_ref_feel;
static cvar_t *ng_ref_predict_mode;
static cvar_t *ng_ref_predict;

cvar_t *NG_Cvar(const char *name)
{
#define NG_LOOKUP(cv, def)  if (!strcmp(name, #cv)) return cv;
    NG_CVAR_LIST(NG_LOOKUP)
#undef NG_LOOKUP
    return NULL;
}

/* ======================================================================
 * small helpers
 * ====================================================================== */

uint32_t NG_Now(void)
{
    /* cls.realtime is the clock every history slot is stamped with, so the
     * ledger must use exactly that one and nothing else. */
    return (uint32_t)cls.realtime;
}

void NG_Debug(const char *fmt, ...)
{
    va_list argptr;
    char text[MAX_STRING_CHARS];

    if (!cl_network_god_debug || !cl_network_god_debug->integer)
        return;
    va_start(argptr, fmt);
    Q_vsnprintf(text, sizeof(text), fmt, argptr);
    va_end(argptr);
    ng.c_console_lines++;
    Com_Printf("[netgod] %s\n", text);
}

static ng_policy_t ng_policy(void)
{
    int v = cl_network_god_policy ? cl_network_god_policy->integer : 1;
    return (ng_policy_t)ng_clamp_int(v, 0, 2);
}

network_god_mode_t CL_NetworkGod_Mode(void)
{
    return CL_NetworkGod_DemoPlaybackNow()
         ? NG_MODE_OFF
         : (network_god_mode_t)ng.mode;
}

bool CL_NetworkGod_Active(void)
{
    return ng.active && !CL_NetworkGod_DemoPlaybackNow();
}

static bool ng_local_rebaseline_has_cause(const char *name)
{
    char copy[NG_SNAP_TEXT];
    char *p, *end;

    Q_strlcpy(copy, ng.local_rebaseline.causes, sizeof(copy));
    p = copy;
    while (*p) {
        while (*p == ' ' || *p == ',')
            p++;
        end = strchr(p, ',');
        if (end)
            *end = 0;
        if (!Q_strcasecmp(p, name))
            return true;
        if (!end)
            break;
        p = end + 1;
    }
    return false;
}

void CL_NetworkGod_OnLocalNetworkChange(const char *name, from_t from)
{
    size_t used;

    /* Stufftext is sent by the game server; RCON executes in a remote server
     * context.  Neither is the player's local configuration change. */
    if (from == FROM_STUFFTEXT || from == FROM_RCON)
        return;
    if (!ng.initialized || !CL_NetworkGod_Active() ||
        !cl_network_god_auto_rebaseline ||
        !cl_network_god_auto_rebaseline->integer ||
        cls.state < ca_connected ||
        !cls.netchan.protocol ||
        !ng_local_change_requires_rebaseline(name))
        return;

    if (!ng.local_rebaseline.pending)
        ng.local_rebaseline.causes[0] = 0;
    ng.local_rebaseline.pending = true;
    if (ng_local_rebaseline_has_cause(name))
        return;
    used = strlen(ng.local_rebaseline.causes);
    if (used && used + 2 < sizeof(ng.local_rebaseline.causes)) {
        ng.local_rebaseline.causes[used++] = ',';
        ng.local_rebaseline.causes[used++] = ' ';
        ng.local_rebaseline.causes[used] = 0;
    }
    if (used + 1 < sizeof(ng.local_rebaseline.causes))
        Q_strlcpy(ng.local_rebaseline.causes + used, name,
                  sizeof(ng.local_rebaseline.causes) - used);
}

uint32_t NG_EndpointHash(const netadr_t *adr)
{
    if (!adr || adr->type == NA_UNSPECIFIED)
        return 0;
    /* The FULL endpoint, including port and address family.  A base-address
     * match is exactly the identity defect Codex found in Ping adaptation. */
    return ng_hash_bytes(adr, sizeof(*adr));
}

void NG_RedactEndpoint(char *dst, size_t size, const netadr_t *adr)
{
    if (!dst || !size)
        return;
    if (!adr || adr->type == NA_UNSPECIFIED) {
        Q_strlcpy(dst, "none", size);
        return;
    }
    if (adr->type == NA_LOOPBACK) {
        Q_strlcpy(dst, "loopback", size);
        return;
    }
    /* Stable pseudonym: the same server is recognisable across reports
     * without ever publishing the literal address. */
    Q_snprintf(dst, size, "server-%08X", NG_EndpointHash(adr));
}

/* Q2PRO-X 1.5 — the local-server context, decided in ONE place (PO
 * 2026-08-02).
 *
 * Single player (a local server at `deathmatch 0`) has no network to
 * diagnose: Network God is cut out there unconditionally — counting
 * "network" facts against a single-player loopback is nonsense.  A local
 * DEATHMATCH server IS a real (if trivial) session, so it stays a choice:
 * `cl_network_god_local_off` (default on) silences the whole feature there,
 * `cl_network_god_overlay_local_off` (default on) only hides the surfaces. */
bool CL_NetworkGod_LocalServerNow(void)
{
    return sv_running && sv_running->integer != ss_dead;
}

bool CL_NetworkGod_SinglePlayerNow(void)
{
    return CL_NetworkGod_LocalServerNow() &&
           Cvar_VariableInteger("deathmatch") == 0;
}

bool CL_NetworkGod_DemoPlaybackNow(void)
{
    /* One existing playback authority covers direct DM2 and local MVD2.
     * Never infer this from connection state: MVD owns a different playback
     * primitive and may look like an active local server. */
    return Q2PROX_DemoVisualActive();
}

bool CL_NetworkGod_LocalSilenced(void)
{
    if (CL_NetworkGod_DemoPlaybackNow())
        return true;                    /* never collect or act in DM2/MVD2 */
    if (CL_NetworkGod_SinglePlayerNow())
        return true;                    /* never in single player          */
    return CL_NetworkGod_LocalServerNow() &&
           cl_network_god_local_off && cl_network_god_local_off->integer;
}

bool CL_NetworkGod_LocalPresentationSilenced(void)
{
    if (CL_NetworkGod_LocalSilenced())
        return true;
    return CL_NetworkGod_LocalServerNow() &&
           cl_network_god_overlay_local_off &&
           cl_network_god_overlay_local_off->integer;
}

bool NG_IsLocalEndpoint(const netadr_t *adr)
{
    return adr && (adr->type == NA_LOOPBACK || NET_IsLanAddress(adr));
}

/* ======================================================================
 * lifecycle-scoped resets
 * ====================================================================== */

static void ng_reset_facts(void)
{
    bool lab_observing = ng.lab_facts.active;
    ng_series_reset(&ng.real_rtt);
    ng_series_reset(&ng.effective_rtt);
    ng_series_reset(&ng.frame_time);
    ng_smoothed_reset(&ng.real_smoothed);
    ng_recv_reset(&ng.recv);
    ng_stall_reset(&ng.stall);
    ng_doctor_reset(&ng.doctor);
    ng_plan_reset(&ng.plan);
    NG_Jitter_Reset();
    ng.real_current_ms = NG_NO_VALUE;
    ng.effective_current_ms = NG_NO_VALUE;
    ng.baseline_started = NG_Now();
    ng.strong_instability_since = 0;
    ng.healthy_since = 0;
    memset(ng.ff_drop_at, 0, sizeof(ng.ff_drop_at));
    memset(ng.ff_pred_at, 0, sizeof(ng.ff_pred_at));
    memset(ng.ff_supp_at, 0, sizeof(ng.ff_supp_at));
    ng.ff_drop_head = ng.ff_pred_head = ng.ff_supp_head = 0;
    ng.last_frame_flags = 0;
    memset(ng.out, 0, sizeof(ng.out));
    memset(ng.cmd_payload, 0, sizeof(ng.cmd_payload));
    memset(ng.cmd_payload_at, 0, sizeof(ng.cmd_payload_at));
    ng.out_head = ng.cmd_head = 0;
    ng.last_numdups = -1;
    ng.datagrams_logical = ng.datagrams_wire = 0;
    ng.last_authoritative_at = NG_Now();
    ng.snap_valid = false;
    memset(&ng.host_traffic, 0, sizeof(ng.host_traffic));
    if (lab_observing) {
        /* A deliberate network rebaseline discards both histories together. */
        ng.lab_facts.active = false;
        NG_LabFactsBegin();
    }
}

bool NG_LabObserving(void)
{
    return ng.lab_facts.active;
}

void NG_LabFactsBegin(void)
{
    if (!ng.lab_facts.active) {
        ng.lab_facts.recv = ng.recv;
        ng.lab_facts.effective_rtt = ng.effective_rtt;
        ng.lab_facts.effective_current_ms = ng.effective_current_ms;
        ng.lab_facts.doctor = ng.doctor;
#define SAVE_FF(name) \
        memcpy(ng.lab_facts.ff_##name##_at, ng.ff_##name##_at, sizeof(ng.ff_##name##_at)); \
        ng.lab_facts.ff_##name##_head = ng.ff_##name##_head
        SAVE_FF(drop); SAVE_FF(pred); SAVE_FF(supp);
#undef SAVE_FF
        ng.lab_facts.last_frame_flags = ng.last_frame_flags;
    }
    ng.lab_facts.active = true;
    ng_recv_reset(&ng.recv);
    ng_series_reset(&ng.effective_rtt);
    ng.effective_current_ms = NG_NO_VALUE;
    ng_doctor_reset(&ng.doctor);
    memset(ng.ff_drop_at, 0, sizeof(ng.ff_drop_at));
    memset(ng.ff_pred_at, 0, sizeof(ng.ff_pred_at));
    memset(ng.ff_supp_at, 0, sizeof(ng.ff_supp_at));
    ng.ff_drop_head = ng.ff_pred_head = ng.ff_supp_head = 0;
    ng.last_frame_flags = 0;
    ng.snap_valid = false;
    ng.next_analyze = ng.next_publish = NG_Now();
}

static void ng_lab_facts_end(unsigned sequence, const client_history_t *h)
{
    if (!ng.lab_facts.active || ng.lab_armed || ng.lab_draining || !h->ng_wire_valid ||
        h->sequence != sequence || h->ng_synthetic ||
        (int32_t)(sequence - ng.lab_facts.clean_sequence) < 0)
        return;
    /* This entire incoming packet, including its frame flags, was observed
     * as synthetic. Start real observation with the NEXT accepted packet. */
    ng.recv = ng.lab_facts.recv;
    ng.recv.have_expected = false; /* never count the experiment as a real gap */
    ng_recv_reset_cadence(&ng.recv);
    ng.effective_rtt = ng.lab_facts.effective_rtt;
    ng.effective_current_ms = ng.lab_facts.effective_current_ms;
    ng.doctor = ng.lab_facts.doctor;
#define RESTORE_FF(name) \
    memcpy(ng.ff_##name##_at, ng.lab_facts.ff_##name##_at, sizeof(ng.ff_##name##_at)); \
    ng.ff_##name##_head = ng.lab_facts.ff_##name##_head
    RESTORE_FF(drop); RESTORE_FF(pred); RESTORE_FF(supp);
#undef RESTORE_FF
    ng.last_frame_flags = ng.lab_facts.last_frame_flags;
    ng.lab_facts.active = false;
    ng_plan_reset(&ng.plan);
    NG_Jitter_Reset();
    ng.strong_instability_since = ng.healthy_since = 0;
    ng.snap_valid = false;
    ng.next_analyze = ng.next_publish = NG_Now();
}

static void ng_clear_generation_state(const char *why)
{
    ng.lab_facts.active = false;
    ng_reset_facts();
    memset(&ng.local_rebaseline, 0, sizeof(ng.local_rebaseline));
    ng_gov_reset(&ng.gov);
    ng_guard_reset(&ng.guardian);
    ng_presentation_reset(&ng.present);
    ng.undo_pending = false;
    ng.confirm_token = 0;
    ng.guard_user_action = false;
    ng.guard_server_reject = false;
    ng.autoport_scanned_session = false;
    memset(&ng.autoport_intent, 0, sizeof(ng.autoport_intent));
    ng.server_hostname[0] = 0;
    ng.hostname_requested = false;
    NG_HostNet_Reset();
    NG_Lab_Stop(why, false);
    NG_Debug("generation state cleared: %s", why ? why : "?");
}

static void ng_apply_local_rebaseline(uint32_t now)
{
    char causes[NG_SNAP_TEXT];
    uint32_t serial;

    if (!ng.local_rebaseline.pending)
        return;
    if (!cl_network_god_auto_rebaseline ||
        !cl_network_god_auto_rebaseline->integer) {
        ng.local_rebaseline.pending = false;
        ng.local_rebaseline.causes[0] = 0;
        return;
    }

    Q_strlcpy(causes, ng.local_rebaseline.causes, sizeof(causes));
    serial = ng.local_rebaseline.serial + 1u;

    /* Everything observed before the local change belongs to a different
     * network/prediction regime.  Forget it completely; retaining even the
     * receive counters is what produced the false red loss diagnosis after
     * a profile's net_enable_ipv6-triggered socket restart. */
    ng_reset_facts();
    ng_gov_reset(&ng.gov);
    ng_guard_reset(&ng.guardian);
    ng_presentation_reset(&ng.present);
    NG_HostNet_Reset();
    memset(&ng.guidance, 0, sizeof(ng.guidance));
    ng.guidance.primary = -1;
    ng.guidance_prev_primary = NG_GUID_NONE;
    memset(&ng.keep_pending, 0, sizeof(ng.keep_pending));
    memset(&ng.autoport_receipt, 0, sizeof(ng.autoport_receipt));
    memset(ng.js_disc_cache, 0, sizeof(ng.js_disc_cache));
    memset(ng.js_disc_hist, 0, sizeof(ng.js_disc_hist));
    ng.js_disc_total = 0;
    ng.js_disc_hist_head = 0;
    ng.undo_pending = false;
    ng.confirm_token = 0;
    ng.next_analyze = now;
    ng.next_publish = now;

    ng.local_rebaseline.pending = false;
    ng.local_rebaseline.active = true;
    ng.local_rebaseline.serial = serial ? serial : 1u;
    ng.local_rebaseline.applied_at = now;
    Q_strlcpy(ng.local_rebaseline.causes,
              causes[0] ? causes : "local network settings",
              sizeof(ng.local_rebaseline.causes));
    NG_Overlay_HudReveal();
    NG_Debug("local critical change: old facts discarded; new baseline: %s",
             ng.local_rebaseline.causes);
}

/* ======================================================================
 * transport arbiter — the ONE netchan adapter owner
 * ====================================================================== */

static void ng_transport_adapter(const netchan_datagram_t *dg, void *user);

void NG_TransportSync(void)
{
    bool want;

    if (!ng.initialized)
        return;
    if (!cls.netchan.protocol) {
        ng.adapter_installed = false;
        return;
    }

    /* The seam is claimed when a delay stage owns it OR when Network God is
     * collecting, because the real wire timestamp has no other source: with
     * no adapter the netchan calls NET_SendPacket() inline and nothing can
     * observe the physical emission (network_god_core.h, ledger section). */
    want = CL_NetworkGod_Active() ||
           (ng.stage[NG_STAGE_LAB] && !CL_NetworkGod_DemoPlaybackNow()) ||
           ng.stage[NG_STAGE_PING_ADAPT];

    if (want && !ng.adapter_installed) {
        Netchan_SetSendAdapter(&cls.netchan, ng_transport_adapter, NULL);
        ng.adapter_installed = true;
        NG_Debug("transport arbiter attached (generation %u)", ng.generation);
    } else if (!want && ng.adapter_installed) {
        Netchan_SetSendAdapter(&cls.netchan, NULL, NULL);
        ng.adapter_installed = false;
        NG_Debug("transport arbiter detached");
    }
}

void CL_NetworkGod_TransportRequest(ng_stage_t stage, ng_stage_fn_t fn)
{
    if ((unsigned)stage >= NG_STAGE_COUNT)
        return;
    ng.stage[stage] = fn;
    NG_TransportSync();
}

bool CL_NetworkGod_TransportOwns(ng_stage_t stage)
{
    if ((unsigned)stage >= NG_STAGE_COUNT)
        return false;
    return ng.stage[stage] != NULL;
}

void CL_NetworkGod_WireSend(netsrc_t sock, const void *data, size_t len,
                            const netadr_t *to, unsigned sequence,
                            int dup_index, bool fragment)
{
    NET_SendPacket(sock, data, len, to);

    /* First physical emission of this sequence establishes both wire
     * baselines.  Duplicates and later fragments must not move them. */
    if (dup_index == 0 && !fragment) {
        client_history_t *h = &cl.history[sequence & CMD_MASK];
        if (h->sequence == sequence) {
            /* Accepted Ping adaptation lane — semantics unchanged. */
            if (!h->wire_valid) {
                h->wire_sent  = cls.realtime;
                h->wire_valid = true;
            }
            /* Network God lane — an INDEPENDENT one-shot latch, so neither
             * consumer can steal the other's sample. */
            if (CL_NetworkGod_Active() && !h->ng_wire_valid) {
                h->ng_wire_sent     = cls.realtime;
                h->ng_wire_valid    = true;
                h->ng_wire_consumed = false;
                h->ng_synthetic     = ng.lab_armed || ng.lab_draining;
                ng.c_wire_stamps++;
            }
        }
    }

    if (CL_NetworkGod_Active()) {
        ng.datagrams_wire++;
        ng.out[ng.out_head].sequence = sequence;
        ng.out[ng.out_head].bytes = (uint32_t)len;
        ng.hostnet_game_tx_bytes = ng_sat_add_u64(ng.hostnet_game_tx_bytes,
                                                   (uint64_t)len);
        ng.out[ng.out_head].at = NG_Now();
        ng.out_head = (ng.out_head + 1u) % NG_OUT_RING;
    }
}

static void ng_transport_adapter(const netchan_datagram_t *dg, void *user)
{
    (void)user;

    if (CL_NetworkGod_Active()) {
        ng.c_transport_calls++;
        ng.datagrams_logical++;
    }

    /* ADR ownership priority: close/drain > AutoPort scan > Lab > Ping
     * Adaptation > direct.  Close/drain and the AutoPort scan release their
     * stages, so the remaining order is expressed here and nowhere else. */
    if (ng.stage[NG_STAGE_LAB] && !CL_NetworkGod_DemoPlaybackNow()) {
        ng.stage[NG_STAGE_LAB](dg);
        return;
    }
    if (ng.stage[NG_STAGE_PING_ADAPT]) {
        ng.stage[NG_STAGE_PING_ADAPT](dg);
        return;
    }
    CL_NetworkGod_WireSend(dg->sock, dg->data, dg->len, dg->address,
                           dg->outgoing_sequence, dg->dup_index, dg->fragment);
}

/* ======================================================================
 * Fact Authority
 * ====================================================================== */

void CL_NetworkGod_OnAcknowledge(unsigned sequence, unsigned now_realtime)
{
    client_history_t *h;
    ng_send_record_t rec;
    ng_sample_verdict_t v;
    int ms;

    if (!CL_NetworkGod_Active())
        return;

    h = &cl.history[sequence & CMD_MASK];
    if (!h->cmdNumber)
        return;

    memset(&rec, 0, sizeof(rec));
    rec.sequence         = h->sequence;
    rec.generation       = ng.generation;   /* slots are cleared per generation */
    rec.logical_sent     = h->sent;
    rec.wire_sent        = h->ng_wire_sent;
    rec.wire_valid       = h->ng_wire_valid;
    rec.wire_consumed    = h->ng_wire_consumed;
    rec.logical_consumed = h->ng_logical_consumed;
    rec.synthetic        = h->ng_synthetic || NG_LabObserving();

    v = ng_sample_real(&rec, sequence, ng.generation, now_realtime, &ms);
    if (v == NG_SAMPLE_OK) {
        h->ng_wire_consumed = true;         /* ONE ack, ONE sample            */
        if (ng_stall_contaminates(&ng.stall, now_realtime)) {
            ng_series_exclude(&ng.real_rtt, NG_SAMPLE_LOCAL_STALL);
        } else {
            ng_series_add(&ng.real_rtt, now_realtime, ms);
            ng_smoothed_add(&ng.real_smoothed, ms);
            ng.real_current_ms = ms;
            ng.c_ack_samples++;
        }
    } else {
        ng_series_exclude(&ng.real_rtt, v);
        if (v == NG_SAMPLE_SYNTHETIC)
            h->ng_wire_consumed = true; /* never admit the same ACK after Stop */
    }

    v = ng_sample_effective(&rec, sequence, ng.generation, now_realtime, &ms);
    if (v == NG_SAMPLE_OK) {
        h->ng_logical_consumed = true;
        ng_series_add(&ng.effective_rtt, now_realtime, ms);
        ng.effective_current_ms = ms;
    } else {
        ng_series_exclude(&ng.effective_rtt, v);
    }
    ng_lab_facts_end(sequence, h);
}

void CL_NetworkGod_OnReceive(bool accepted, unsigned sequence, unsigned dropped)
{
    uint32_t now;

    if (!CL_NetworkGod_Active())
        return;
    (void)dropped;
    now = NG_Now();
    ng.c_recv_events++;
    if (accepted) {
        ng.last_authoritative_at = now;
        /* The frame number is not parsed yet at this seam, so cadence facts
         * arrive separately from CL_NetworkGod_OnServerFrame(). */
        ng_recv_on_admit(&ng.recv, now, sequence,
                         ng_stall_contaminates(&ng.stall, now));
    } else {
        ng_recv_on_reject(&ng.recv, now);
    }
}

void CL_NetworkGod_OnWireReceiveBytes(size_t bytes)
{
    if (!CL_NetworkGod_Active() || ng.lab_in_dispatching)
        return;
    ng.hostnet_game_rx_bytes = ng_sat_add_u64(ng.hostnet_game_rx_bytes,
                                               (uint64_t)bytes);
}

void CL_NetworkGod_OnServerFrame(int frame_number, unsigned frameflags)
{
    uint32_t now;

    if (!CL_NetworkGod_Active())
        return;
    now = NG_Now();
    ng.last_frame_flags = frameflags;
    /* Frames feed ONLY the cadence: routing them through the sequence
     * machine with a fabricated sequence ate real loss (PO, Bugs/1 22:54). */
    ng_recv_on_frame(&ng.recv, now, frame_number,
                     ng_stall_contaminates(&ng.stall, now));
    if (frameflags & FF_CLIENTDROP) {
        ng.ff_drop_at[ng.ff_drop_head] = now;
        ng.ff_drop_head = (ng.ff_drop_head + 1u) % NG_FF_RING;
    }
    if (frameflags & FF_CLIENTPRED) {
        ng.ff_pred_at[ng.ff_pred_head] = now;
        ng.ff_pred_head = (ng.ff_pred_head + 1u) % NG_FF_RING;
    }
    if (frameflags & FF_SUPPRESSED) {
        ng.ff_supp_at[ng.ff_supp_head] = now;
        ng.ff_supp_head = (ng.ff_supp_head + 1u) % NG_FF_RING;
    }
}

void CL_NetworkGod_OnClientFrame(unsigned frame_ms)
{
    if (!CL_NetworkGod_Active())
        return;
    if (cls.state != ca_active)
        return;     /* only active-game frames define the stall baseline */
    ng_stall_on_frame(&ng.stall, NG_Now(), frame_ms);
    ng_series_add(&ng.frame_time, NG_Now(), (int)frame_ms);
}

void CL_NetworkGod_OnCommandPayload(unsigned payload_bytes, int numdups)
{
    if (!CL_NetworkGod_Active())
        return;
    ng.cmd_payload[ng.cmd_head] = payload_bytes;
    ng.cmd_payload_at[ng.cmd_head] = NG_Now();
    ng.cmd_head = (ng.cmd_head + 1u) % NG_OUT_RING;
    ng.last_numdups = numdups;
}

static uint32_t ng_count_recent(const uint32_t *ring, uint32_t n, uint32_t now,
                                uint32_t window_ms)
{
    uint32_t i, c = 0;

    for (i = 0; i < n; i++)
        if (ring[i] && now - ring[i] <= window_ms)
            c++;
    return c;
}

static void ng_rates(uint32_t now, uint32_t *out_bytes, uint32_t *out_packets,
                     uint32_t *out_cmd_payload)
{
    uint32_t i, bytes = 0, packets = 0, cmd = 0;

    for (i = 0; i < NG_OUT_RING; i++) {
        if (ng.out[i].at && now - ng.out[i].at <= NG_RATE_WINDOW_MS) {
            bytes += ng.out[i].bytes;
            packets++;
        }
        if (ng.cmd_payload_at[i] && now - ng.cmd_payload_at[i] <= NG_RATE_WINDOW_MS)
            cmd += ng.cmd_payload[i];
    }
    if (out_bytes) *out_bytes = bytes;
    if (out_packets) *out_packets = packets;
    if (out_cmd_payload) *out_cmd_payload = cmd;
}

/* ======================================================================
 * effective policy
 * ====================================================================== */

int CL_NetworkGod_EffectiveLaghax(int requested)
{
    int eff = requested;

    if (!CL_NetworkGod_Active())
        return requested;
    if (ng_gov_effective(&ng.gov, NG_CTRL_LAGHAX_ADAPTIVE, requested, &eff))
        return eff;
    return requested;
}

int CL_NetworkGod_EffectivePacketdup(int requested)
{
    int eff = requested;

    if (!CL_NetworkGod_Active())
        return requested;
    if (ng_gov_effective(&ng.gov, NG_CTRL_PACKETDUP, requested, &eff))
        return eff;
    return requested;
}

/* ======================================================================
 * Jitter Shield facade (resolver lives in network_god_jitter.c)
 * ====================================================================== */

bool CL_NetworkGod_JitterActive(void)
{
    int gov_on = 0;

    if (!CL_NetworkGod_Active())
        return false;
    if (cls.state != ca_active || CL_NetworkGod_DemoPlaybackNow())
        return false;
    if (!cl_network_god_jitter_shield->integer &&
        !ng_gov_effective(&ng.gov, NG_CTRL_JITTER_SHIELD, 0, &gov_on))
        return false;
    return ng.jitter.current_ms > 0;
}

int CL_NetworkGod_JitterBufferMs(void)
{
    return CL_NetworkGod_Active() ? ng.jitter.current_ms : 0;
}

/* The presentation delay, expressed as a fraction of ONE server frame.
 * 0 means the shield is not presenting anything right now.  The caller
 * subtracts it from `cl.lerpfrac`, so the shielded view is the engine's own
 * interpolation evaluated slightly in the past — smooth by construction
 * (PO 2026-08-02: the previous frame-ring resolver stepped at ~10 Hz and
 * declined mid-motion, which read as "remote players at 2 fps"). */
float CL_NetworkGod_JitterLerpShift(void)
{
    int buffer_ms;

    if (!CL_NetworkGod_JitterActive())
        return 0.0f;
    buffer_ms = ng.jitter.current_ms;
    if (buffer_ms <= 0)
        return 0.0f;
    /* One frame is the honest ceiling: beyond it the engine no longer holds
     * the states this interpolation is built from.  The frame is the pair
     * the engine actually blends (16/17 ms on the exact 60 Hz clock). */
    {
        int pair_ms = CL_ServerTiming_StatePairMs();
        if (buffer_ms > pair_ms)
            buffer_ms = pair_ms;
    }
    return (float)buffer_ms * CL_1_FRAMETIME;
}

bool CL_NetworkGod_ResolveRemote(int entity_number, vec3_t out_origin,
                                 vec3_t out_angles)
{
    bool ok;

    if (!CL_NetworkGod_JitterActive())
        return false;
    ok = NG_Jitter_Resolve(entity_number, ng.jitter.current_ms,
                           ng.generation, out_origin, out_angles);
    if (ok) {
        /* Presentation discontinuity metric (corrective C2): the Jitter
         * Shield is verified by the smoothness of what it PRESENTS, never by
         * real RTT.  A resolved position that jumps more than 32 wu within
         * one server frame of the previous resolve for the same entity is a
         * visible step; teleport-scale jumps (256+) are excluded. */
        unsigned slot = (unsigned)entity_number & 63u;
        uint32_t now = NG_Now();

        if (ng.js_disc_cache[slot].ent == entity_number &&
            ng.js_disc_cache[slot].at &&
            now - ng.js_disc_cache[slot].at < 200u) {
            float dx = out_origin[0] - ng.js_disc_cache[slot].org[0];
            float dy = out_origin[1] - ng.js_disc_cache[slot].org[1];
            float dz = out_origin[2] - ng.js_disc_cache[slot].org[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > 32.0f * 32.0f && d2 < 256.0f * 256.0f)
                ng.js_disc_total++;
        }
        ng.js_disc_cache[slot].ent = entity_number;
        ng.js_disc_cache[slot].org[0] = out_origin[0];
        ng.js_disc_cache[slot].org[1] = out_origin[1];
        ng.js_disc_cache[slot].org[2] = out_origin[2];
        ng.js_disc_cache[slot].at = now;
    }
    return ok;
}

/* ======================================================================
 * Guardian facade (state machine lives in network_god_guardian.c)
 * ====================================================================== */

/* Corrective C4: consume the one-shot next-connect intent at the explicit
 * connect seam.  ALWAYS cleared; the probe runs only when the target matches
 * the exact armed endpoint, the intent has not expired, and no live scan or
 * demo owns the moment.  It never writes the autoprobe cvar. */
bool CL_NetworkGod_AutoportConsumeIntent(const netadr_t *target)
{
    bool match;

    if (!ng.autoport_intent.armed)
        return false;
    match = target &&
            NG_EndpointHash(target) == ng.autoport_intent.endpoint_hash &&
            NG_Now() < ng.autoport_intent.expires_at &&
            !NetAutoPort_IsMode2Scanning() &&
            !CL_NetworkGod_DemoPlaybackNow();
    if (match)
        ng.autoport_receipt.rtt_before_ms = ng.real_current_ms;
    memset(&ng.autoport_intent, 0, sizeof(ng.autoport_intent));
    NG_Debug("autoport intent consumed (%s)", match ? "matched" : "discarded");
    return match;
}

/* Corrective C4: completion receipt of an intent-driven pre-connect probe.
 * Bound to the CURRENT (new) connection identity at the next frame; the
 * same-session scan latch finally becomes a real, set-once fact. */
void CL_NetworkGod_AutoportReceipt(int port, int rtt_ms)
{
    if (CL_NetworkGod_DemoPlaybackNow())
        return;
    ng.autoport_receipt.valid = true;
    /* The probe completes BEFORE the new connection exists: generation 0
     * marks "bind me to the next established identity" (TZ 4.3). */
    ng.autoport_receipt.generation = 0;
    ng.autoport_receipt.endpoint_hash = 0;
    ng.autoport_receipt.port = port;
    ng.autoport_receipt.rtt_after_ms = rtt_ms;
    ng.autoport_scanned_session = true;
    NG_Debug("autoport receipt: port %d rtt %d ms (before %d ms)",
             port, rtt_ms, ng.autoport_receipt.rtt_before_ms);
}

/* Corrective TZ 6.3/6.4: the ONE invocation facade.  Presenters pass the
 * semantic id + one-shot token from the PUBLISHED set; everything is
 * revalidated here and routed through typed machinery — no console-command
 * strings originate in Guidance or the presenters. */
static const char *ng_guid_page_menu(ng_guid_page_t p)
{
    switch (p) {
    case NG_PAGE_NETWORK_GOD: return "q2prox_network_god";
    case NG_PAGE_PERMISSIONS: return "q2prox_network_god_permissions";
    case NG_PAGE_JITTER:      return "q2prox_network_god_jitter";
    case NG_PAGE_GUARDIAN:    return "q2prox_network_god_guardian";
    case NG_PAGE_LAB:         return "q2prox_network_god_lab";
    case NG_PAGE_LAGHAX:      return "q2prox_laghax";
    case NG_PAGE_PING_ADAPT:  return "q2prox_ping_adaptation";
    case NG_PAGE_CHANNEL:     return "q2prox_advanced_network";
    case NG_PAGE_PREDICT:     return "q2prox_predict";
    case NG_PAGE_PERF_HUD:    return "q2prox_perf_hud";
    default:                  return NULL;
    }
}

bool CL_NetworkGod_InvokeGuidance(ng_guid_id_t id, uint32_t token)
{
    ng_guid_item_t *g = NULL;
    int i;

    if (!CL_NetworkGod_Active())
        return false;
    for (i = 0; i < ng.guidance.count; i++)
        if (ng.guidance.item[i].id == id) {
            g = &ng.guidance.item[i];
            break;
        }
    if (!g || !g->token || g->token != token)
        return false;           /* stale: refuse, the presenter refreshes */
    g->token = 0;               /* one-shot */

    switch (g->action) {
    case NG_GACT_OPEN_PAGE: {
        const char *page = ng_guid_page_menu(g->page);
        if (!page)
            return false;
        Cbuf_AddText(&cmd_buffer, va("pushmenu %s\n", page));
        return true;
    }
    case NG_GACT_APPLY_FROZEN_ACTION:
        if (!ng.gov.pending.valid || !ng.gov.pending.token)
            return false;
        ng.confirm_token = ng.gov.pending.token;
        return true;
    case NG_GACT_UNDO:
        ng.undo_pending = true;
        return true;
    case NG_GACT_KEEP:
        Cbuf_AddText(&cmd_buffer, "network_god_keep\n");
        return true;
    case NG_GACT_STOP_LAB:
        NG_Lab_Stop("guidance stop", true);
        return true;
    case NG_GACT_CANCEL_GUARDIAN:
        Cbuf_AddText(&cmd_buffer, "network_god_guardian_cancel\n");
        return true;
    case NG_GACT_COPY_STEPS:
    case NG_GACT_COPY_REPORT:
        Cbuf_AddText(&cmd_buffer, "network_god_report_copy\n");
        return true;
    default:
        return false;
    }
}

/* The server's own answer to a `status` probe: its hostname is exactly what
 * the browser shows, so that is what the player sees here too.  One probe
 * per connection generation; the reply is scoped to the exact endpoint. */
void CL_NetworkGod_OnServerStatus(const netadr_t *from, const char *infostring)
{
    const char *host;

    if (!CL_NetworkGod_Active() || !from || !infostring)
        return;
    if (NG_EndpointHash(from) != ng.endpoint_hash)
        return;                         /* a stale or foreign reply */
    host = Info_ValueForKey(infostring, "hostname");
    if (host && *host)
        Q_strlcpy(ng.server_hostname, host, sizeof(ng.server_hostname));
}

void CL_NetworkGod_GuardianNotifyUserAction(void)
{
    if (!CL_NetworkGod_Active())
        return;
    ng.guard_user_action = true;
}

void CL_NetworkGod_GuardianNotifyServerReject(void)
{
    if (!CL_NetworkGod_Active())
        return;
    ng.guard_server_reject = true;
}

bool CL_NetworkGod_GuardianCancel(void)
{
    if (!CL_NetworkGod_Active() || ng.guardian.state == NG_GUARD_IDLE)
        return false;
    ng_guard_cancel(&ng.guardian);
    NG_Debug("guardian cancelled by the player");
    return true;
}

/* ======================================================================
 * Lab facade (queues live in network_god_lab.c)
 * ====================================================================== */

bool CL_NetworkGod_LabArmed(void)
{
    return CL_NetworkGod_Active() && ng.lab_armed;
}

void CL_NetworkGod_LabStop(const char *reason)
{
    NG_Lab_Stop(reason, true);
}

/* ======================================================================
 * analysis tick and publication
 * ====================================================================== */

static bool ng_host_metrics_any(const ng_traffic_game_metrics_t *m)
{
    return m && (m->have_rtt || m->have_jitter || m->have_loss);
}

static ng_traffic_game_metrics_t ng_host_metrics_capture(uint32_t now)
{
    ng_traffic_game_metrics_t m;
    ng_summary_t real;
    int loss;

    memset(&m, 0, sizeof(m));
    ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_WORKING_MS, &real);
    if (real.have_median) {
        m.have_rtt = true;
        m.rtt_median_ms = real.median_ms;
    }
    if (real.have_median && real.have_p95) {
        m.have_jitter = true;
        m.jitter_ms = real.p95_ms - real.median_ms;
    }
    loss = ng_recv_loss_permille(&ng.recv);
    if (loss != NG_NO_VALUE) {
        m.have_loss = true;
        m.loss_permille = loss;
    }
    return m;
}

static void ng_host_traffic_finish_episode(uint32_t now)
{
    ng_traffic_episode_t *e = &ng.host_traffic.current;
    uint32_t slot;

    if (!e->active)
        return;
    e->active = false;
    e->ended_at = now;
    slot = ng.host_traffic.history_head % NG_TRAFFIC_EPISODE_RING;
    ng.host_traffic.history[slot] = *e;
    ng.host_traffic.history_head++;
    if (ng.host_traffic.history_count < NG_TRAFFIC_EPISODE_RING)
        ng.host_traffic.history_count++;
}

static void ng_host_traffic_tick(uint32_t now)
{
    const ng_hostnet_t *h = NG_HostNet_Get();
    ng_traffic_game_metrics_t metrics;
    bool high;

    if (ng.host_traffic.last_tick &&
        now - ng.host_traffic.last_tick < 1000u)
        return;
    ng.host_traffic.last_tick = now;
    metrics = ng_host_metrics_capture(now);
    ng.host_traffic.current_metrics = metrics;

    if (!h->traffic_monitor) {
        ng_host_traffic_finish_episode(now);
        ng.host_traffic.check.state = NG_TRAFFIC_CHECK_IDLE;
        return;
    }
    high = h->traffic_eval.state == NG_TRAFFIC_RX ||
           h->traffic_eval.state == NG_TRAFFIC_TX ||
           h->traffic_eval.state == NG_TRAFFIC_BOTH;

    if (!high) {
        ng_host_traffic_finish_episode(now);
        if (h->traffic_eval.state == NG_TRAFFIC_QUIET &&
            !ng.stall.active && ng_host_metrics_any(&metrics)) {
            ng.host_traffic.quiet = metrics;
            ng.host_traffic.quiet_at = now;
            ng.host_traffic.have_quiet = true;
        }
    } else {
        ng_traffic_episode_t *e = &ng.host_traffic.current;

        if (!e->active) {
            memset(e, 0, sizeof(*e));
            e->valid = true;
            e->active = true;
            e->began_at = now;
            e->impact = NG_TRAFFIC_IMPACT_POSSIBLE;
        }
        if (h->other_rx_bytes_per_sec > e->peak_rx_bytes_per_sec)
            e->peak_rx_bytes_per_sec = h->other_rx_bytes_per_sec;
        if (h->other_tx_bytes_per_sec > e->peak_tx_bytes_per_sec)
            e->peak_tx_bytes_per_sec = h->other_tx_bytes_per_sec;
        e->source_mask |= h->source_mask;

        if (!ng.stall.active && ng_host_metrics_any(&metrics)) {
            e->evidence_samples++;
            if (ng.host_traffic.have_quiet &&
                now - ng.host_traffic.quiet_at <= 30000u &&
                NG_TrafficMetricsDegraded(&ng.host_traffic.quiet, &metrics))
                e->degraded_samples++;
        }
        if (e->degraded_samples >= 3u && now - e->began_at >= 3000u)
            e->impact = NG_TRAFFIC_IMPACT_CORRELATED;
        else if (ng.host_traffic.have_quiet &&
                 now - ng.host_traffic.quiet_at <= 30000u &&
                 now - e->began_at >= 10000u && e->evidence_samples >= 5u &&
                 e->degraded_samples == 0u)
            e->impact = NG_TRAFFIC_IMPACT_NONE;
    }

    if (ng.host_traffic.check.state == NG_TRAFFIC_CHECK_RUNNING &&
        (int32_t)(now - ng.host_traffic.check.deadline) >= 0) {
        uint64_t before = (uint64_t)ng.host_traffic.check.before_rx +
                          ng.host_traffic.check.before_tx;
        uint64_t after = (uint64_t)h->other_rx_bytes_per_sec +
                         h->other_tx_bytes_per_sec;

        ng.host_traffic.check.after = metrics;
        ng.host_traffic.check.traffic_reduced = before > 0 &&
            after * 100u <= before * 70u;
        if (!ng.host_traffic.check.traffic_reduced ||
            !ng_host_metrics_any(&metrics))
            ng.host_traffic.check.state = NG_TRAFFIC_CHECK_INSUFFICIENT;
        else if (NG_TrafficMetricsImproved(&ng.host_traffic.check.before,
                                           &metrics))
            ng.host_traffic.check.state = NG_TRAFFIC_CHECK_IMPROVED;
        else
            ng.host_traffic.check.state = NG_TRAFFIC_CHECK_NO_CHANGE;
        Com_Printf("Network God traffic check: %s\n",
                   ng_traffic_check_state_name(ng.host_traffic.check.state));
    }
}

static void ng_cmd_traffic_check(void)
{
    const ng_hostnet_t *h = NG_HostNet_Get();
    uint32_t now = NG_Now();

    if (!CL_NetworkGod_Active() || cls.state != ca_active || !h->traffic_monitor ||
        !h->have_bytes) {
        Com_Printf("Network God: enable continuous traffic monitoring and join a game first.\n");
        return;
    }
    memset(&ng.host_traffic.check, 0, sizeof(ng.host_traffic.check));
    ng.host_traffic.check.state = NG_TRAFFIC_CHECK_RUNNING;
    ng.host_traffic.check.began_at = now;
    ng.host_traffic.check.deadline = now + 30000u;
    ng.host_traffic.check.before_rx = h->other_rx_bytes_per_sec;
    ng.host_traffic.check.before_tx = h->other_tx_bytes_per_sec;
    ng.host_traffic.check.before = ng_host_metrics_capture(now);
    Com_Printf("Network God: 30-second traffic verification started; pause the suspected transfer now.\n");
}

static void ng_fill_doctor_input(ng_doctor_input_t *in, uint32_t now)
{
    memset(in, 0, sizeof(*in));
    in->now = now;
    in->policy = ng_policy();
    in->connected = cls.state >= ca_connected;
    in->active_game = cls.state == ca_active;
    in->demo = CL_NetworkGod_DemoPlaybackNow();

    ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_WORKING_MS, &in->real);
    ng_series_summarize(&ng.effective_rtt, now, NG_WINDOW_WORKING_MS, &in->effective);
    in->real_smoothed = ng.real_smoothed;

    in->receive_variation_ms = ng_recv_variation_ms(&ng.recv, now, NG_WINDOW_WORKING_MS);
    in->frame_unit_ms = ng.recv.frame_unit_ms;
    in->loss_permille = ng_recv_loss_permille(&ng.recv);
    in->longest_burst = ng.recv.longest_burst;
    in->current_burst = ng.recv.current_period;
    in->reordered = ng.recv.reordered;
    in->rejected = ng.recv.rejected;
    in->opportunities = ng.recv.opportunities;
    in->max_reorder_extent = ng.recv.max_reorder_extent;

    in->stall_active = ng.stall.active;
    in->stall_count = (uint32_t)ng.stall.stall_count;
    in->stall_worst_ms = ng.stall.worst_ms;

    in->frame_flags = ng.last_frame_flags;
    in->client_drop_events = ng_count_recent(ng.ff_drop_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);
    in->client_pred_events = ng_count_recent(ng.ff_pred_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);
    in->suppressed_events  = ng_count_recent(ng.ff_supp_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);
    in->history_ms = (uint32_t)ng_clamp_int(
        cl_network_god_history_sec->integer, 30, 600) * 1000u;
    in->reliable_backlog = cls.netchan.reliable_length;
    in->fragment_pending = cls.netchan.fragment_pending;

    {
        ping_adapt_snapshot_t pa;
        if (CL_PingAdapt_GetSnapshot(&pa)) {
            in->ping_adapt_active = (pa.status == PA_STATUS_ACTIVE);
            in->ping_adapt_delay_ms = pa.delay_ms;
        }
    }
    in->autoport_scanning = NetAutoPort_IsMode2Scanning();
    in->jitter_active = ng.jitter.current_ms > 0;
    in->jitter_delay_ms = ng.jitter.current_ms;
    in->lab_armed = NG_LabObserving();
    in->guardian_incident = (ng.guardian.state == NG_GUARD_ARMED ||
                             ng.guardian.state == NG_GUARD_WAITING ||
                             ng.guardian.state == NG_GUARD_RECOVERING);

    in->requested_maxpackets = ng_ref_maxpackets ? ng_ref_maxpackets->integer : 0;
    /* Use the sender's exception for fresh non-batched fixedmove commands,
     * including protocol 36 with cl_batchcmds 0. */
    in->maxpackets_bypassed = CL_CommandPacketCapBypassed();
    in->effective_maxpackets = in->maxpackets_bypassed
                             ? NG_NO_VALUE : CL_EffectiveMaxPackets();
}

static void ng_fill_plan_input(ng_plan_input_t *in, uint32_t now)
{
    uint32_t bytes, packets, cmd;
    ng_summary_t real;

    memset(in, 0, sizeof(*in));
    ng_rates(now, &bytes, &packets, &cmd);
    ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_BASELINE_MS, &real);

    in->generation = ng.generation;
    in->protocol = cls.serverProtocol;
    in->q2pro_protocol = (cls.serverProtocol == PROTOCOL_VERSION_Q2PRO);
    in->packetdup_path_active = in->q2pro_protocol && ng.last_numdups >= 0;
    in->requested_packetdup = ng_ref_packetdup ? ng_ref_packetdup->integer : 0;
    in->protocol_packetdup_max = MAX_PACKET_FRAMES - 1;
    in->requested_laghax = ng_ref_laghax ? ng_ref_laghax->integer : 0;
    in->outgoing_bytes_per_sec = bytes;
    in->outgoing_cmd_payload_per_sec = cmd;
    in->baseline_ready = real.have_p95 &&
        real.count >= NG_MIN_BASELINE_RTT &&
        ng.recv.interval.filled >= NG_MIN_BASELINE_INTERVAL;
    in->working_ready = ng.real_rtt.filled >= NG_MIN_MEDIAN;
    in->demo = CL_NetworkGod_DemoPlaybackNow();
    in->loading = (cls.state > ca_disconnected && cls.state < ca_active);
    in->lab_armed = NG_LabObserving();
    in->autoport_scanning = NetAutoPort_IsMode2Scanning();
    in->stall_active = ng.stall.active;
    in->healthy_cooldown_ms = (uint32_t)cl_network_god_cooldown_sec->integer * 1000u;

    {
        /* REAL rolling 10 s evidence, independent of the HUD widget (C3). */
        lh_evidence_t ev;
        if (LH_GetEvidence(&ev)) {
            in->laghax_corrections_10s = ev.corr_count_10s;
            in->laghax_hard_snaps_10s = ev.hard_snaps_10s;
            if (ev.last_hard_reset_ms &&
                now - ev.last_hard_reset_ms < 3000u)
                in->teleport_or_respawn = true;
        }
    }
    /* The DOCUMENTED packetdup formula inputs: FF_CLIENTPRED/FF_CLIENTDROP
     * counts in the Working window (C3). */
    in->client_pred_events = ng_count_recent(ng.ff_pred_at, NG_FF_RING, now,
                                             NG_WINDOW_WORKING_MS);
    in->client_drop_events = ng_count_recent(ng.ff_drop_at, NG_FF_RING, now,
                                             NG_WINDOW_WORKING_MS);
    in->healthy_streak_ms = ng.healthy_since
                          ? (now - ng.healthy_since) : 0;

    in->perm_laghax    = cl_network_god_auto_laghax->integer != 0;
    in->perm_packetdup = cl_network_god_auto_packetdup->integer != 0;
    in->perm_jitter    = cl_network_god_auto_jitter_shield->integer != 0;
    in->perm_autoport  = cl_network_god_auto_autoport->integer != 0;

    in->jitter_candidate_ms = ng_recv_variation_ms(&ng.recv, now, NG_WINDOW_WORKING_MS);
    if (in->jitter_candidate_ms == NG_NO_VALUE)
        in->jitter_candidate_ms = 0;
    in->jitter_max_ms = ng_clamp_int(cl_network_god_jitter_max_ms->integer, 0, 200);
    in->valid_intervals = ng.recv.lateness.filled;

    in->strong_instability_ms = ng.strong_instability_since
                              ? (now - ng.strong_instability_since) : 0;
    in->autoport_master_on =
        Cvar_VariableInteger("cl_net_clientport_autoprobe") != 0;
    in->autoport_scanned_this_session = ng.autoport_scanned_session;
}

static void ng_governor_tick(uint32_t now)
{
    ng_gov_input_t in;
    ng_summary_t real;
    ng_gov_state_t before = ng.gov.state;
    bool lease_before = ng.gov.lease.state == NG_LEASE_HELD;

    memset(&in, 0, sizeof(in));
    ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_WORKING_MS, &real);

    in.now = now;
    in.generation = ng.generation;
    in.endpoint_hash = ng.endpoint_hash;
    in.protocol = cls.serverProtocol;
    in.mode = ng.mode;
    in.observe_sec = (uint32_t)ng_clamp_int(cl_network_god_observe_sec->integer, 5, 120);
    in.cooldown_sec = (uint32_t)ng_clamp_int(cl_network_god_cooldown_sec->integer, 5, 300);
    in.identity_valid = ng.identity_valid && cls.state == ca_active;
    in.baseline_ready = real.have_p95;
    in.may_act = ng.identity_valid && cls.state == ca_active &&
                 !CL_NetworkGod_DemoPlaybackNow() &&
                 !NG_LabObserving() && !NetAutoPort_IsMode2Scanning() && !ng.stall.active;
    in.confirm_token = ng.confirm_token;
    in.undo_requested = ng.undo_pending;
    /* The player's CURRENT requested value for the frozen/held control, so a
     * live manual edit cancels the experiment instead of being overwritten
     * or "restored" with a stale value (TZ 4.1). */
    {
        ng_control_t rc = ng.gov.lease.state == NG_LEASE_HELD
                        ? ng.gov.lease.control
                        : ng.gov.pending.valid ? ng.gov.pending.control
                                               : NG_CTRL_COUNT;
        switch (rc) {
        case NG_CTRL_PACKETDUP:
            in.requested_now_valid = ng_ref_packetdup != NULL;
            in.requested_now = ng_ref_packetdup ? ng_ref_packetdup->integer : 0;
            break;
        case NG_CTRL_LAGHAX_ADAPTIVE:
            in.requested_now_valid = ng_ref_laghax != NULL;
            in.requested_now = ng_ref_laghax ? ng_ref_laghax->integer : 0;
            break;
        case NG_CTRL_JITTER_SHIELD:
            in.requested_now_valid = true;
            in.requested_now = cl_network_god_jitter_shield->integer;
            break;
        case NG_CTRL_GUARDIAN:
            in.requested_now_valid = true;
            in.requested_now = cl_network_god_guardian->integer;
            break;
        default:
            in.requested_now_valid = false;
            in.requested_now = 0;
            break;
        }
    }
    /* Generic fallback metric + the effective-RTT hard guard. */
    in.metric_now = real.have_p95 ? real.p95_ms : 0;
    in.guard_now = ng.effective_current_ms > 0 ? ng.effective_current_ms : 0;

    /* Per-control verification evidence (corrective C2). */
    {
        lh_evidence_t ev;
        if (LH_GetEvidence(&ev)) {
            in.lh_corr_p95 = ev.corr_p95_wu_x10;
            in.lh_hard_snaps_10s = ev.hard_snaps_10s;
            in.lh_debt = ev.debt;
        }
    }
    in.pd_gap_events = ng_count_recent(ng.ff_pred_at, NG_FF_RING, now,
                                       NG_WINDOW_WORKING_MS) +
                       ng_count_recent(ng.ff_drop_at, NG_FF_RING, now,
                                       NG_WINDOW_WORKING_MS);
    in.pd_out_packets = (uint32_t)ng.c_wire_stamps;
    in.pd_suppression_or_backlog =
        ng.doctor.diag[NG_DIAG_SUPPRESSION].active ||
        ng.doctor.diag[NG_DIAG_RELIABLE_BACKLOG].active;
    {
        /* Discontinuities inside the Working window, from the (time,total)
         * history the analysis tick maintains. */
        uint64_t base = ng.js_disc_total;
        uint32_t k;
        for (k = 0; k < 16; k++) {
            const uint32_t idx = (ng.js_disc_hist_head + 15u - k) % 16u;
            if (!ng.js_disc_hist[idx].at)
                break;
            if (now - ng.js_disc_hist[idx].at > NG_WINDOW_WORKING_MS)
                break;
            base = ng.js_disc_hist[idx].total;
        }
        in.js_disc_events = (int)(ng.js_disc_total - base);
    }
    in.js_cadence_var_ms = ng_recv_variation_ms(&ng.recv, now,
                                                NG_WINDOW_WORKING_MS);
    if (in.js_cadence_var_ms == NG_NO_VALUE)
        in.js_cadence_var_ms = 0;
    in.js_exit_hold_ms = 2u * ng_threshold_persistence_ms(ng_policy());

    ng_gov_tick(&ng.gov, &in, &ng.plan);

    /* AutoPort one-shot intent, armed by the governor (Stage-3 grows this
     * into the full typed endpoint-bound transaction). */
    if (ng.gov.autoport_intent_requested) {
        ng.gov.autoport_intent_requested = false;
        ng.autoport_intent.armed = true;
        ng.autoport_intent.endpoint_hash = ng.endpoint_hash;
        ng.autoport_intent.origin_generation = ng.generation;
        ng.autoport_intent.protocol = cls.serverProtocol;
        ng.autoport_intent.expires_at = now + 10u * 60u * 1000u;
        NG_Debug("autoport intent armed for the next connect");
    }

    ng.undo_pending = false;
    if (ng.gov.state == NG_GOV_APPLYING || ng.gov.state == NG_GOV_SETTLING)
        ng.confirm_token = 0;
    if (ng.gov.lease.state == NG_LEASE_HELD && !lease_before)
        ng.c_overrides++;
    if (before != ng.gov.state)
        NG_Debug("governor %s -> %s (%s)", ng_gov_state_name(before),
                 ng_gov_state_name(ng.gov.state), ng.gov.last_reason);
}

static uint32_t ng_baseline_progress(uint32_t now)
{
    uint32_t need = (uint32_t)ng_clamp_int(cl_network_god_observe_sec->integer, 5, 120) * 1000u;
    uint32_t have = now - ng.baseline_started;
    uint32_t by_time, by_samples;

    if (!need)
        return 1000u;
    by_time = (have >= need) ? 1000u : (have * 1000u) / need;
    by_samples = (ng.real_rtt.filled >= NG_MIN_BASELINE_RTT)
               ? 1000u : (ng.real_rtt.filled * 1000u) / NG_MIN_BASELINE_RTT;
    return (by_time < by_samples) ? by_time : by_samples;
}

static void ng_publish(uint32_t now)
{
    network_god_snapshot_t *s = &ng.snap;
    uint32_t bytes, packets, cmd;
    unsigned i;

    memset(s, 0, sizeof(*s));
    ng.c_publish_ticks++;

    s->generation = ng.generation;
    s->endpoint_hash = ng.endpoint_hash;
    NG_RedactEndpoint(s->endpoint_redacted, sizeof(s->endpoint_redacted), &ng.endpoint);
    /* On SCREEN the server is what the player recognises: its hostname and
     * its address.  The salted pseudonym exists for shared reports, not for
     * the player's own eyes (PO 2026-08-02). */
    /* CS_NAME is the MAP title (PO 2026-08-02).  The real hostname comes
     * from the server's own `status` reply — the same source the browser
     * uses — with the browser's cached name as an immediate fallback. */
    Q_strlcpy(s->map_title, cl.configstrings[CS_NAME], sizeof(s->map_title));
    Q_strlcpy(s->server_name, ng.server_hostname, sizeof(s->server_name));
#if USE_UI
    if (!s->server_name[0]) {
        const char *host = UI_ServerHostnameFor(&ng.endpoint);
        if (host && *host)
            Q_strlcpy(s->server_name, host, sizeof(s->server_name));
    }
#endif
    if (ng.endpoint.type != NA_UNSPECIFIED)
        Q_strlcpy(s->server_address, NET_AdrToString(&ng.endpoint),
                  sizeof(s->server_address));
    if (cl_network_god_report_include_server->integer && ng.endpoint.type != NA_UNSPECIFIED)
        Q_strlcpy(s->endpoint_literal, NET_AdrToString(&ng.endpoint),
                  sizeof(s->endpoint_literal));
    s->protocol = cls.serverProtocol;
    Q_strlcpy(s->mod, ng.mod, sizeof(s->mod));
    s->client_state = cls.state;
    s->demo = CL_NetworkGod_DemoPlaybackNow();
    s->loopback = NG_IsLocalEndpoint(&ng.endpoint);
    s->connected = cls.state >= ca_connected;
    s->active_game = cls.state == ca_active;

    ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_WORKING_MS, &s->real);
    ng_series_summarize(&ng.effective_rtt, now, NG_WINDOW_WORKING_MS, &s->effective);
    s->real_smoothed = ng.real_smoothed;
    s->real_current_ms = ng.real_current_ms;
    s->effective_current_ms = ng.effective_current_ms;
    s->jitter_presentation_ms = ng.jitter.current_ms;
    s->local_stall_count = (uint32_t)ng.stall.stall_count;
    s->local_stall_worst_ms = ng.stall.worst_ms;
    s->local_stall_active = ng.stall.active;
    {
        ng_summary_t f;
        ng_series_summarize(&ng.frame_time, now, NG_WINDOW_WORKING_MS, &f);
        s->client_frame_p95_ms = f.have_p95 ? f.p95_ms : NG_NO_VALUE;
        s->client_frame_p99_ms = f.have_p99 ? f.p99_ms : NG_NO_VALUE;
    }

    s->recv_accepted = ng.recv.accepted;
    s->recv_duplicates = ng.recv.duplicates;
    s->recv_reordered = ng.recv.reordered;
    s->recv_rejected = ng.recv.rejected;
    s->recv_missing = ng.recv.missing;
    s->recv_opportunities = ng.recv.opportunities;
    s->loss_permille = ng_recv_loss_permille(&ng.recv);
    s->inter_burst_ms = ng_recv_inter_burst(&ng.recv);
    s->longest_burst = ng.recv.longest_burst;
    s->max_reorder_extent = ng.recv.max_reorder_extent;
    s->frame_unit_ms = ng.recv.frame_unit_ms;
    s->cadence_window_n = (int)ng.recv.interval_window_n;
    {
        const ng_hostnet_t *hn = NG_HostNet_Get();
        s->host_have_link = hn->have_link;
        s->host_wireless = hn->wireless;
        s->host_link_up = hn->link_up;
        s->host_game_route_local = hn->game_route_local;
        s->host_game_route_virtual = hn->game_route_virtual;
        s->host_traffic_physical_carriers = hn->traffic_physical_carriers;
        s->host_traffic_carrier_count = hn->traffic_carrier_count;
        s->host_link_mbps = hn->link_mbps;
        s->host_have_gateway = hn->have_gateway;
        s->host_gateway_rtt_ms = hn->gateway_rtt_ms;
        s->host_gateway_samples = hn->gateway_samples;
        s->host_have_bytes = hn->have_bytes;
        s->host_traffic_monitor = hn->traffic_monitor;
        s->host_source_scan_enabled = hn->source_scan_enabled;
        s->host_traffic_state = hn->traffic_eval.state;
        s->host_traffic_load = hn->traffic_load;
        s->host_traffic_rx_threshold = hn->traffic_rx_threshold;
        s->host_traffic_tx_threshold = hn->traffic_tx_threshold;
        s->host_other_rx_bytes_per_sec = hn->other_rx_bytes_per_sec;
        s->host_other_tx_bytes_per_sec = hn->other_tx_bytes_per_sec;
        s->host_other_bytes_per_sec = hn->other_bytes_per_sec;
        s->host_source_scanned = hn->source_scanned;
        s->host_source_status = hn->source_status;
        s->host_source_mask = hn->source_mask;
        s->host_traffic_impact = ng.host_traffic.current.valid
            ? ng.host_traffic.current.impact : NG_TRAFFIC_IMPACT_UNKNOWN;
        s->host_traffic_episode = ng.host_traffic.current;
        s->host_traffic_history_count = ng.host_traffic.history_count;
        {
            uint32_t i;
            for (i = 0; i < ng.host_traffic.history_count; i++) {
                uint32_t idx = (ng.host_traffic.history_head - 1u - i) %
                               NG_TRAFFIC_EPISODE_RING;
                s->host_traffic_history[i] = ng.host_traffic.history[idx];
            }
        }
        s->host_traffic_check_state = ng.host_traffic.check.state;
        s->host_traffic_check_remaining_ms =
            ng.host_traffic.check.state == NG_TRAFFIC_CHECK_RUNNING &&
            ng.host_traffic.check.deadline > now
                ? ng.host_traffic.check.deadline - now : 0;
        s->host_traffic_check_reduced =
            ng.host_traffic.check.traffic_reduced;
    }
    s->receive_variation_ms = ng_recv_variation_ms(&ng.recv, now, NG_WINDOW_WORKING_MS);
    s->frame_flags = ng.last_frame_flags;
    s->client_drop_events = ng_count_recent(ng.ff_drop_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);
    s->client_pred_events = ng_count_recent(ng.ff_pred_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);
    s->suppressed_events  = ng_count_recent(ng.ff_supp_at, NG_FF_RING, now, NG_WINDOW_WORKING_MS);

    ng_rates(now, &bytes, &packets, &cmd);
    s->datagrams_logical = ng.datagrams_logical;
    s->datagrams_wire = ng.datagrams_wire;
    s->out_bytes_per_sec = bytes;
    s->out_packets_per_sec = packets;
    s->out_cmd_payload_per_sec = cmd;
    s->reliable_backlog = cls.netchan.reliable_length;
    s->fragment_pending = cls.netchan.fragment_pending;
    s->requested_rate = ng_ref_rate ? ng_ref_rate->integer : 0;
    s->requested_updaterate = ng_ref_updaterate ? ng_ref_updaterate->integer : 0;
    s->requested_maxpackets = ng_ref_maxpackets ? ng_ref_maxpackets->integer : 0;
    s->maxpackets_bypassed = CL_CommandPacketCapBypassed();
    s->effective_maxpackets = s->maxpackets_bypassed ? NG_NO_VALUE : CL_EffectiveMaxPackets();
    if (s->maxpackets_bypassed)
        Q_strlcpy(s->maxpackets_bypass_reason,
                  "fixedmove sends fresh non-batched commands immediately",
                  sizeof(s->maxpackets_bypass_reason));
    s->requested_packetdup = ng_ref_packetdup ? ng_ref_packetdup->integer : 0;
    s->effective_packetdup = CL_NetworkGod_EffectivePacketdup(s->requested_packetdup);
    s->batchcmds = ng_ref_batchcmds && ng_ref_batchcmds->integer;
    s->instantpacket = ng_ref_instantpacket && ng_ref_instantpacket->integer;

    s->requested_laghax = ng_ref_laghax ? ng_ref_laghax->integer : 0;
    s->effective_laghax = CL_NetworkGod_EffectiveLaghax(s->requested_laghax);
    {
        lh_stats_t lh;
        if (LH_GetStats(&lh)) {
            s->laghax_corrections = lh.corr_count;
            s->laghax_debt = lh.debt;
            s->laghax_outlier_thresh = lh.outlier_thresh;
        }
    }
    s->movement_feel_mode = ng_ref_feel ? ng_ref_feel->integer : 0;
    s->fixedmove = ng_ref_fixedmove ? ng_ref_fixedmove->integer : 0;
    s->predict_move_mode = ng_ref_predict_mode ? ng_ref_predict_mode->integer : 0;
    s->predict_enabled = ng_ref_predict && ng_ref_predict->integer;

    s->ping_adapt_present = CL_PingAdapt_GetSnapshot(&s->ping_adapt);
    if (s->ping_adapt_present) {
        s->ping_adapt_configured_ms = s->ping_adapt.target_ms;
        s->ping_adapt_effective_ms = s->ping_adapt.delay_ms;
    } else {
        s->ping_adapt_configured_ms = NG_NO_VALUE;
        s->ping_adapt_effective_ms = 0;
    }
    s->autoport_present = true;
    s->autoport_scanning = NetAutoPort_IsMode2Scanning();
    s->autoport_percent = NetAutoPort_Mode2ScanPercent();
    NetAutoPort_GetResult(&s->autoport_mode, &s->autoport_winner_port,
                          &s->autoport_winner_rtt_ms, s->autoport_reason,
                          sizeof(s->autoport_reason));

    s->jitter_enabled = CL_NetworkGod_JitterActive();
    s->jitter_auto = cl_network_god_jitter_mode->integer == 0;
    s->jitter_buffer_ms = ng.jitter.current_ms;
    s->jitter_flushes = ng.jitter.flushes;
    s->jitter_lanes_active = NG_Jitter_LanesActive();

    s->guardian_state = ng.guardian.state;
    s->guardian_attempts = ng.guardian.attempts;
    s->guardian_next_attempt_ms = (ng.guardian.next_attempt_at > now)
                                ? (ng.guardian.next_attempt_at - now) : 0;
    s->guardian_verdict = ng.guardian.last_verdict;

    s->lab_armed = ng.lab_armed;
    s->lab_config = ng.lab_cfg;
    s->lab_seed_used = ng.lab_seed_used;
    s->lab_decided = ng_sat_add_u64(ng.lab_out_model.decided, ng.lab_in_model.decided);
    s->lab_dropped = ng_sat_add_u64(ng.lab_out_q.total_dropped, ng.lab_in_q.total_dropped);
    s->lab_delayed = ng_sat_add_u64(ng.lab_out_model.delayed, ng.lab_in_model.delayed);
    s->lab_reordered = ng_sat_add_u64(ng.lab_out_model.reordered, ng.lab_in_model.reordered);
    s->lab_queue_count = ng.lab_out_q.count + ng.lab_in_q.count;
    s->lab_queue_bytes = ng.lab_out_q.byte_used + ng.lab_in_q.byte_used;
    s->lab_failed_open = ng.lab_out_q.failed_open || ng.lab_in_q.failed_open;
    if (ng.lab_armed) {
        s->lab_out_delay_ms = (ng.lab_cfg.direction != NG_LAB_INCOMING)
                            ? ng.lab_cfg.delay_ms : 0;
        s->lab_in_delay_ms  = (ng.lab_cfg.direction != NG_LAB_OUTGOING)
                            ? ng.lab_cfg.delay_ms : 0;
    }

    s->health = ng.doctor.health;
    s->health_confidence = ng.doctor.health_confidence;
    s->synthetic = ng.doctor.synthetic_banner;
    s->diag_count = 0;
    for (i = 0; i < NG_DIAG_MAX; i++) {
        const ng_diagnosis_t *g = &ng.doctor.diag[i];
        if (g->active || (g->decay_until && now < g->decay_until))
            s->diag[s->diag_count++] = *g;
    }

    s->gov_state = ng.gov.state;
    s->lease_held = ng.gov.lease.state == NG_LEASE_HELD;
    s->lease_control = ng.gov.lease.control;
    s->lease_baseline = ng.gov.lease.baseline_value;
    s->lease_effective = ng.gov.lease.effective_value;
    s->actions_applied = ng.gov.actions_applied;
    s->actions_rolled_back = ng.gov.actions_rolled_back;
    s->last_verdict = ng.gov.last_verdict;
    Q_strlcpy(s->gov_reason, ng.gov.last_reason, sizeof(s->gov_reason));
    s->cooldown_remaining_ms = (ng.gov.cooldown_until > now)
                             ? (ng.gov.cooldown_until - now) : 0;
    s->guidance = ng.guidance;
    s->gov_plan_id = ng.gov.pending.valid ? ng.gov.pending.action_id : 0;
    s->gov_pending_valid = ng.gov.pending.valid;
    s->gov_pending_control = ng.gov.pending.control;
    s->gov_pending_problem = ng.gov.pending.problem;
    s->gov_pending_confidence = ng.gov.pending.confidence;
    s->gov_pending_requested = ng.gov.pending.requested_value;
    s->gov_pending_proposed = ng.gov.pending.proposed_value;
    s->gov_pending_settle_ms = ng.gov.pending.settle_ms;
    s->gov_pending_verify_ms = ng.gov.pending.verify_ms;
    s->plan_count = ng.plan.count;
    for (i = 0; i < ng.plan.count && i < NG_SNAP_PLAN_MAX; i++)
        s->plan[i] = ng.plan.item[i];

    s->baseline_progress_permille = ng_baseline_progress(now);
    s->local_rebaseline_active = ng.local_rebaseline.active;
    s->local_rebaseline_serial = ng.local_rebaseline.serial;
    Q_strlcpy(s->local_rebaseline_causes, ng.local_rebaseline.causes,
              sizeof(s->local_rebaseline_causes));
    if (ng.local_rebaseline.active &&
        s->baseline_progress_permille >= 1000u)
        ng.local_rebaseline.active = false;
    {
        uint32_t settle = 0, verify = 0, guard = 0;
        if (ng.gov.settle_deadline > ng.gov.state_since) {
            uint32_t span = ng.gov.settle_deadline - ng.gov.state_since;
            uint32_t got = now - ng.gov.state_since;
            settle = (got >= span) ? 1000u : (got * 1000u) / span;
        }
        if (ng.gov.verify_deadline > ng.gov.settle_deadline) {
            uint32_t span = ng.gov.verify_deadline - ng.gov.settle_deadline;
            uint32_t got = (now > ng.gov.settle_deadline) ? now - ng.gov.settle_deadline : 0;
            verify = (got >= span) ? 1000u : (got * 1000u) / span;
        }
        if (ng.guardian.backoff_ms && ng.guardian.next_attempt_at > now) {
            uint32_t left = ng.guardian.next_attempt_at - now;
            guard = (left >= ng.guardian.backoff_ms)
                  ? 0u : 1000u - (left * 1000u) / ng.guardian.backoff_ms;
        }
        ng_presentation_build(&ng.present, now, ng.generation, ng.mode,
                              s->connected, s->baseline_progress_permille >= 1000u,
                              s->baseline_progress_permille, &ng.doctor, &ng.plan,
                              &ng.gov, &ng.guardian, NG_LabObserving(),
                              settle, verify, guard);
    }
    s->present = ng.present;

    s->off_transport_calls = ng.c_transport_calls;
    s->off_wire_stamps = ng.c_wire_stamps;
    s->off_ack_samples = ng.c_ack_samples;
    s->off_recv_events = ng.c_recv_events;
    s->off_analyze_ticks = ng.c_analyze_ticks;
    s->off_publish_ticks = ng.c_publish_ticks;
    s->off_queue_copies = ng.c_queue_copies;
    s->off_allocations = ng.c_allocations;
    s->off_file_writes = ng.c_file_writes;
    s->off_console_lines = ng.c_console_lines;
    s->off_overrides = ng.c_overrides;
    s->off_presentation_delay = ng.c_presentation_delay;
    s->off_reconnects = ng.c_reconnects;
    s->off_layout_builds = ng_overlay_layout_builds;
    s->off_draw_calls = ng_overlay_draw_calls;

    s->publish_serial = ng.present.publish_serial;
    s->published_at = now;
    ng.snap_valid = true;
}

bool CL_NetworkGod_GetSnapshot(network_god_snapshot_t *out)
{
    if (!out)
        return false;
    if (!CL_NetworkGod_Active() || !ng.snap_valid) {
        memset(out, 0, sizeof(*out));
        out->health = NG_HEALTH_NO_DATA;
        out->real.min_ms = out->real.median_ms = NG_NO_VALUE;
        out->effective.min_ms = out->effective.median_ms = NG_NO_VALUE;
        out->loss_permille = NG_NO_VALUE;
        out->frame_unit_ms = NG_NO_VALUE;
        out->receive_variation_ms = NG_NO_VALUE;
        return false;
    }
    *out = ng.snap;
    return true;
}

/* ======================================================================
 * per-frame driver
 * ====================================================================== */

static void ng_update_mode(void)
{
    int want = ng_clamp_int(cl_network_god_mode->integer, 0, 3);

    /* A silenced local context behaves exactly like mode 0 — structural
     * zero, no facts, no diagnosis, no surfaces (PO 2026-08-02). */
    if (CL_NetworkGod_LocalSilenced())
        want = NG_MODE_OFF;

    if (want == ng.mode)
        return;

    /* Automatic requires the one-time permission confirmation, so a config
     * edit alone can never arm automation.  The player is ASKED (TZ 20.2)
     * rather than silently moved: the mode returns to what it was, and the
     * modal is the one thing that can set both the confirmation and the mode.
     * Cancelling therefore leaves the previous mode untouched. */
    if (want == NG_MODE_AUTOMATIC && !cl_network_god_auto_confirmed->integer) {
        Cvar_SetInteger(cl_network_god_mode, ng.mode, FROM_CODE);
#if USE_UI
        UI_NetworkGod_RequestAutoConfirm(ng.mode);
#else
        Com_Printf("Network God: Automatic needs its permission confirmation.\n");
        ng.c_console_lines++;
#endif
        return;
    }

    NG_Debug("mode %d -> %d", ng.mode, want);
    ng.mode = want;
    ng.active = (want != NG_MODE_OFF);
    /* The silence never writes the player's cvar: leaving the local server
     * restores the mode they actually chose. */

    if (!ng.active) {
        /* Mode off removes only the override and the new work; the accepted
         * child modules keep their own cvars exactly as before. */
        NG_Lab_Stop("Network God switched off", true);
        ng_gov_reset(&ng.gov);
        ng_guard_reset(&ng.guardian);
        NG_Jitter_Reset();
        NG_HostNet_Reset();
        ng_presentation_reset(&ng.present);
        ng.lab_facts.active = false;
        ng_reset_facts();
        ng.c_transport_calls = ng.c_wire_stamps = ng.c_ack_samples = 0;
        ng.c_recv_events = ng.c_analyze_ticks = ng.c_publish_ticks = 0;
        ng.c_queue_copies = ng.c_allocations = ng.c_file_writes = 0;
        ng.c_console_lines = ng.c_overrides = ng.c_presentation_delay = 0;
        ng.c_reconnects = 0;
        ng_overlay_layout_builds = ng_overlay_draw_calls = 0;
        ng.snap_valid = false;
    } else {
        ng.baseline_started = NG_Now();
    }
    NG_TransportSync();
}

void CL_NetworkGod_Frame(unsigned now_ms)
{
    uint32_t now;

    if (!ng.initialized)
        return;

    ng_update_mode();

    if (!ng.active) {
        /* One branch.  The only thing that may still run is the arbiter
         * bookkeeping for an accepted child module that owns a stage. */
        if (ng.adapter_installed && !ng.stage[NG_STAGE_LAB] &&
            !ng.stage[NG_STAGE_PING_ADAPT])
            NG_TransportSync();
        return;
    }

    (void)now_ms;
    now = NG_Now();

    /* Consume after the whole command/config batch has had a chance to
     * change several cvars, but before any new analysis or publication. */
    ng_apply_local_rebaseline(now);

    if (cls.state >= ca_connected && cls.netchan.protocol) {
        uint32_t h = NG_EndpointHash(&cls.netchan.remote_address);
        if (h != ng.endpoint_hash) {
            ng.endpoint = cls.netchan.remote_address;
            ng.endpoint_hash = h;
            ng.identity_valid = h != 0;
        }
        ng.protocol = cls.serverProtocol;
        Q_strlcpy(ng.mod, fs_game && *fs_game->string ? fs_game->string : "baseq2",
                  sizeof(ng.mod));
    } else {
        ng.identity_valid = false;
    }

    NG_Lab_Pump();
    NG_Jitter_Tick(now);
    NG_Guardian_Tick(now);

    if ((int32_t)(now - ng.next_analyze) >= 0) {
        ng_doctor_input_t din;
        ng_plan_input_t pin;

        ng.next_analyze = now + NG_ANALYZE_INTERVAL_MS;
        ng.c_analyze_ticks++;

        /* corrective C7: consume the archived overlay-open restore exactly
         * once, on the first analysis tick of an ACTIVE mode. */
        if (ng.overlay_restore_pending) {
            ng.overlay_restore_pending = false;
            /* The restore is a PLAYER convenience: an agent/test session
             * (marked by the mandatory readonly flag) starts from a known
             * closed state instead of whatever the player left archived. */
            if (cl_network_god_overlay->integer &&
                !Cvar_VariableInteger("q2prox_config_readonly"))
                NG_Overlay_OpenTab(NG_TAB_SUMMARY);
        }

        /* One hostname probe per connection: the server answers with the
         * same infostring the browser reads (PO 2026-08-02). */
        if (!ng.hostname_requested && cls.state == ca_active &&
            ng.identity_valid) {
            ng.hostname_requested = true;
            CL_NetworkGodSendStatus(&ng.endpoint);
        }

        /* Host network facts on their own bounded cadence (PO 2026-08-02):
         * link type, first-hop RTT and OTHER traffic are measured, so the
         * advice can name a fact instead of reciting an ISP checklist. */
        NG_HostNet_Tick(now);
        ng_host_traffic_tick(now);

        ng_fill_doctor_input(&din, now);
        ng_doctor_evaluate(&ng.doctor, &din);

        ng.js_disc_hist[ng.js_disc_hist_head % 16u].at = now;
        ng.js_disc_hist[ng.js_disc_hist_head % 16u].total = ng.js_disc_total;
        ng.js_disc_hist_head++;

        /* ── Network God Guidance (corrective TZ 6): ONE semantic build per
         * analysis tick, from immutable facts only; presenters never
         * diagnose.  Zero work in mode 0 (this tick never runs there). */
        {
            ng_guid_input_t gin;
            ng_summary_t real;
            unsigned i;

            memset(&gin, 0, sizeof(gin));
            ng_series_summarize(&ng.real_rtt, now, NG_WINDOW_WORKING_MS, &real);
            gin.now = now;
            gin.mode = ng.mode;
            gin.connected = cls.state == ca_active && ng.identity_valid;
            gin.demo = CL_NetworkGod_DemoPlaybackNow();
            gin.loading = cls.state > ca_disconnected && cls.state < ca_active;
            gin.observe_permille = ng_baseline_progress(now);
            gin.have_median = real.have_median;
            gin.real_median_ms = real.have_median ? real.median_ms : 0;
            gin.real_p95_ms = real.have_p95 ? real.p95_ms : 0;
            for (i = 0; i < NG_DIAG_MAX; i++) {
                const ng_diagnosis_t *dg = &ng.doctor.diag[i];
                gin.diag[i].active = dg->active || dg->decay_until;
                gin.diag[i].decaying = !dg->active && dg->decay_until;
                gin.diag[i].synthetic = dg->synthetic;
                gin.diag[i].confidence = dg->confidence;
                gin.diag[i].value = dg->value;
            }
            gin.gov_state = ng.gov.state;
            gin.gov_verdict = ng.gov.last_verdict;
            gin.pending_valid = ng.gov.pending.valid;
            gin.pending_action_id = ng.gov.pending.action_id;
            gin.pending_control = ng.gov.pending.control;
            gin.pending_requested = ng.gov.pending.requested_value;
            gin.pending_proposed = ng.gov.pending.proposed_value;
            gin.lease_held = ng.gov.lease.state == NG_LEASE_HELD;
            gin.lease_control = ng.gov.lease.control;
            gin.lease_persistable = gin.lease_held &&
                ng_control_persistable(ng.gov.lease.control);
            gin.cooldown_remaining_ms = ng.gov.cooldown_until > now
                                      ? ng.gov.cooldown_until - now : 0;
            gin.verify_remaining_ms = ng.gov.verify_deadline > now
                                    ? ng.gov.verify_deadline - now : 0;
            gin.lab_armed = NG_LabObserving();
            gin.guardian_state = (ng.guardian.state == NG_GUARD_ARMED ||
                                  ng.guardian.state == NG_GUARD_WAITING ||
                                  ng.guardian.state == NG_GUARD_RECOVERING)
                               ? (int)ng.guardian.state : 0;
            gin.guardian_attempts = ng.guardian.attempts;
            gin.autoport_scanning = NetAutoPort_IsMode2Scanning();
            gin.autoport_percent = NetAutoPort_Mode2ScanPercent();
            gin.autoport_intent_armed = ng.autoport_intent.armed;
            {
                ping_adapt_snapshot_t pa;
                if (CL_PingAdapt_GetSnapshot(&pa)) {
                    gin.pa_on = pa.requested_mode != 0;
                    gin.pa_delay_ms = pa.delay_ms;
                }
            }
            gin.jitter_feature_on = cl_network_god_jitter_shield->integer != 0;
            gin.jitter_engaged = CL_NetworkGod_JitterActive();
            gin.jitter_buffer_ms = ng.jitter.current_ms;
            gin.maxpackets_bypassed = CL_CommandPacketCapBypassed();
            {
                const ng_hostnet_t *hn = NG_HostNet_Get();
                gin.host_have_link = hn->have_link;
                gin.host_wireless = hn->wireless;
                gin.host_link_mbps = hn->link_mbps;
                gin.host_have_gateway = hn->have_gateway;
                gin.host_gateway_rtt_ms = hn->gateway_rtt_ms;
                gin.host_have_bytes = hn->have_bytes;
                gin.host_traffic_state = hn->traffic_eval.state;
                gin.host_other_rx_bytes_per_sec = hn->other_rx_bytes_per_sec;
                gin.host_other_tx_bytes_per_sec = hn->other_tx_bytes_per_sec;
                gin.host_other_bytes_per_sec = hn->other_bytes_per_sec;
                gin.host_source_mask = hn->source_mask;
                gin.host_traffic_impact = ng.host_traffic.current.valid
                    ? ng.host_traffic.current.impact
                    : NG_TRAFFIC_IMPACT_UNKNOWN;
            }
            {
                /* The truth about WHY redundancy is not proposed comes from
                 * the plan row's own admit verdict — a hand mirror of those
                 * conditions drifted the first time it was tried (PO
                 * 2026-08-02, twice).  Eligible-but-not-frozen maps to the
                 * governor's phase. */
                const ng_recommendation_t *pr = NULL;
                unsigned pi;

                for (pi = 0; pi < ng.plan.count; pi++)
                    if (ng.plan.item[pi].control == NG_CTRL_PACKETDUP) {
                        pr = &ng.plan.item[pi];
                        break;
                    }
                gin.pd_wait = NG_PD_WAIT_NONE;
                if (!pr) {
                    /* No plan row at all: either the protocol path is out,
                     * or the evidence counters are simply not there yet. */
                    if (cls.serverProtocol != PROTOCOL_VERSION_Q2PRO) {
                        gin.pd_wait = NG_PD_WAIT_PATH;
                    } else {
                        gin.pd_wait = NG_PD_WAIT_PRED;
                        gin.pd_wait_have = (int)ng_count_recent(ng.ff_pred_at,
                            NG_FF_RING, now, NG_WINDOW_WORKING_MS);
                        gin.pd_wait_need = 2;
                    }
                } else if (pr && !pr->eligible) {
                    const char *w = pr->why_ineligible;
                    if (strstr(w, "FF_CLIENTPRED")) {
                        gin.pd_wait = NG_PD_WAIT_PRED;
                        gin.pd_wait_have = (int)ng_count_recent(ng.ff_pred_at,
                            NG_FF_RING, now, NG_WINDOW_WORKING_MS);
                        gin.pd_wait_need = 2;
                    } else if (strstr(w, "60 continuous healthy")) {
                        gin.pd_wait = NG_PD_WAIT_SECOND_STEP;
                        gin.pd_wait_have = (int)((ng.healthy_since
                            ? (now - ng.healthy_since) : 0) / 1000u);
                        gin.pd_wait_need = 60;
                    } else if (strstr(w, "not proven active")) {
                        gin.pd_wait = NG_PD_WAIT_PATH;
                    } else if (strstr(w, "suppression or reliable")) {
                        gin.pd_wait = NG_PD_WAIT_CALM;
                    } else if (strstr(w, "32 KiB/s")) {
                        gin.pd_wait = NG_PD_WAIT_BUDGET;
                    } else if (strstr(w, "35 % overhead")) {
                        gin.pd_wait = NG_PD_WAIT_COSTLY;
                    }
                    /* Any other verdict (35 % overhead guard, unmeasured
                     * payload, future reasons) reaches the card VERBATIM
                     * through the translated-verdict fallback. */
                } else if (pr && pr->eligible && !ng.gov.pending.valid) {
                    switch (ng.gov.state) {
                    case NG_GOV_BASELINING:
                        gin.pd_wait = NG_PD_WAIT_GOV_BASELINE;
                        break;
                    case NG_GOV_COOLDOWN:
                        gin.pd_wait = NG_PD_WAIT_GOV_COOLDOWN;
                        gin.pd_wait_have = (int)((ng.gov.cooldown_until > now
                            ? ng.gov.cooldown_until - now : 0) / 1000u);
                        break;
                    default:
                        gin.pd_wait = NG_PD_WAIT_GOV_WINDOW;
                        break;
                    }
                }
            }
            gin.packetdup_at_max =
                (ng_ref_packetdup ? ng_ref_packetdup->integer : 0) >=
                MAX_PACKET_FRAMES - 1;
            gin.perm_off_packetdup = !cl_network_god_auto_packetdup->integer;
            gin.perm_off_laghax = !cl_network_god_auto_laghax->integer;
            gin.perm_off_jitter = !cl_network_god_auto_jitter_shield->integer;
            gin.perm_off_autoport = !cl_network_god_auto_autoport->integer;
            gin.predicts_off =
                Cvar_VariableInteger("cl_predict_weapons_enable") == 0 ||
                Cvar_VariableInteger("cl_predict_player") == 0;
            gin.laghax_not_adaptive =
                !ng_ref_laghax || ng_ref_laghax->integer < 2;
            /* capabilities come from the live machinery, never guessed */
            gin.can_apply = ng.gov.pending.valid && ng.gov.pending.token &&
                            ng.mode >= NG_MODE_GUIDED;
            gin.can_undo = ng.gov.lease.state == NG_LEASE_HELD;
            gin.can_keep = gin.lease_held && gin.lease_persistable &&
                           ng.gov.state == NG_GOV_STABLE &&
                           ng.gov.last_verdict == NG_VERIFY_IMPROVED;
            gin.can_stop_lab = ng.lab_armed;
            gin.can_cancel_guardian = gin.guardian_state > 0;
            gin.prev_primary = ng.guidance_prev_primary;

            ng_guidance_build(&gin, &ng.guidance);
            ng.guidance_prev_primary = ng.guidance.primary >= 0
                ? ng.guidance.item[ng.guidance.primary].id : NG_GUID_NONE;
        }

        /* An intent-driven probe receipt binds to the FIRST established
         * identity after it (corrective C4). */
        if (ng.autoport_receipt.valid && !ng.autoport_receipt.generation &&
            ng.identity_valid) {
            ng.autoport_receipt.generation = ng.generation;
            ng.autoport_receipt.endpoint_hash = ng.endpoint_hash;
        }

        /* Continuous healthy streak, CONSUMED by the packetdup second-step
         * admission (corrective C3: healthy_cooldown was write-only). */
        if (ng.doctor.health == NG_HEALTH_EXCELLENT ||
            ng.doctor.health == NG_HEALTH_GOOD) {
            if (!ng.healthy_since)
                ng.healthy_since = now;
        } else {
            ng.healthy_since = 0;
        }

        {
            bool strong = false;
            unsigned i;
            for (i = 0; i < NG_DIAG_MAX; i++) {
                const ng_diagnosis_t *g = &ng.doctor.diag[i];
                if (g->active && !g->synthetic && g->confidence >= NG_CONF_STRONG &&
                    (i == NG_DIAG_HIGH_RTT || i == NG_DIAG_RTT_VARIATION ||
                     i == NG_DIAG_CADENCE_VARIATION || i == NG_DIAG_RECEIVE_GAPS)) {
                    strong = true;
                    break;
                }
            }
            if (strong) {
                if (!ng.strong_instability_since)
                    ng.strong_instability_since = now;
            } else {
                ng.strong_instability_since = 0;
            }
        }

        ng_fill_plan_input(&pin, now);
        ng_plan_build(&ng.plan, &ng.doctor, &pin);
        ng_governor_tick(now);
    }

    if ((int32_t)(now - ng.next_publish) >= 0) {
        ng.next_publish = now + NG_PUBLISH_INTERVAL_MS;
        ng_publish(now);
    }
}

/* ======================================================================
 * lifecycle
 * ====================================================================== */

void CL_NetworkGod_OnNetchanSetup(void)
{
    if (!ng.initialized)
        return;
    ng.generation++;
    ng.endpoint = cls.netchan.remote_address;
    ng.endpoint_hash = NG_EndpointHash(&ng.endpoint);
    ng.protocol = cls.serverProtocol;
    ng.identity_valid = ng.endpoint_hash != 0;
    ng.adapter_installed = false;    /* Netchan_Setup memset the channel */
    ng_clear_generation_state("new netchan");
    NG_Overlay_HudReveal();
    NG_TransportSync();
}

void CL_NetworkGod_OnClearState(void)
{
    if (!ng.initialized)
        return;
    /* Same connection, new world: presentation and world-scoped evidence are
     * discarded; the transport baseline for THIS generation survives. */
    NG_Jitter_Reset();
    ng_recv_reset(&ng.recv);
    ng_stall_reset(&ng.stall);
    ng.last_authoritative_at = NG_Now();
    if (NG_LabObserving())
        ng_recv_reset(&ng.lab_facts.recv);
    /* A world/map clear on the SAME connection is ordinary continuous
     * observation, not a reason to reopen an already settled healthy HUD.
     * New connections reveal through OnNetchanSetup; net_restart and critical
     * client-network changes reveal through the local rebaseline seam. */
    NG_Debug("world cleared, transport baseline preserved (generation %u)",
             ng.generation);
}

void CL_NetworkGod_OnDisconnect(void)
{
    if (!ng.initialized)
        return;
    NG_Lab_Stop("disconnect", true);
    ng_gov_reset(&ng.gov);
    ng_guard_reset(&ng.guardian);
    NG_Jitter_Reset();
    ng.identity_valid = false;
    ng.adapter_installed = false;
    ng.snap_valid = false;
    ng.guard_user_action = false;
    ng.guard_server_reject = false;
}

/* ======================================================================
 * reports
 * ====================================================================== */

static bool ng_report_write(const char *relative, const char *text, size_t len)
{
    char temp[MAX_OSPATH];
    qhandle_t f = 0;
    int ret;
    unsigned flags = FS_TYPE_REAL | FS_PATH_BASE;

    Q_snprintf(temp, sizeof(temp), "%s.tmp", relative);
    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | flags) < 0 || !f)
        return false;
    /* One buffered write, normal close, then atomic replace.  No
     * WRITE_THROUGH and no directory enumeration. */
    FS_Write(text, len, f);
    FS_CloseFile(f);
    ret = FS_FileExistsEx(relative, flags)
        ? FS_ReplaceFileEx(temp, relative, flags)
        : FS_RenameFileEx(temp, relative, flags);
    if (ret) {
        FS_RemoveFileEx(temp, flags);
        return false;
    }
    ng.c_file_writes++;
    return true;
}

/* ======================================================================
 * commands
 * ====================================================================== */

static void ng_cmd_toggle(void)
{
    CL_NetworkGod_OverlayToggle();
}

/* Opening from the MENU closes the menu: the overlay hides underneath an
 * open menu by contract, so leaving the menu up would show nothing at all
 * (PO 2026-08-02). */
static void ng_cmd_open(void)
{
    NG_Overlay_OpenTab(NG_TAB_SUMMARY);
    if (cls.key_dest & KEY_MENU)
        Cbuf_AddText(&cmd_buffer, "forcemenuoff\n");
}

static void ng_cmd_open_modules(void)
{
    NG_Overlay_OpenTab(NG_TAB_MODULES);
    if (cls.key_dest & KEY_MENU)
        Cbuf_AddText(&cmd_buffer, "forcemenuoff\n");
}

/* Diagnostic: the exact wait-pipeline state (plan rows with admit verdicts,
 * governor, and what guidance received).  Console-only, for repro digging. */
static void ng_cmd_waitinfo(void)
{
    unsigned i;

    Com_Printf("[ng wait] gov=%s pending=%d(ctrl=%d tok=%u) cooldown_in=%d\n",
               ng_gov_state_name(ng.gov.state), ng.gov.pending.valid,
               (int)ng.gov.pending.control, ng.gov.pending.token,
               (int)(ng.gov.cooldown_until > cls.realtime
                     ? ng.gov.cooldown_until - cls.realtime : 0));
    Com_Printf("[ng wait] plan rows=%u\n", ng.plan.count);
    for (i = 0; i < ng.plan.count; i++) {
        const ng_recommendation_t *r = &ng.plan.item[i];
        Com_Printf("[ng wait]  ctrl=%d elig=%d why='%s' %d->%d\n",
                   (int)r->control, r->eligible, r->why_ineligible,
                   r->requested_value, r->proposed_value);
    }
    for (i = 0; i < (unsigned)ng.guidance.count; i++) {
        const ng_guid_item_t *g = &ng.guidance.item[i];
        Com_Printf("[ng wait]  guid id=%d st=%d msg=%d blk=%d args=%d/%d\n",
                   (int)g->id, (int)g->state, (int)g->msg,
                   (int)g->blocked_reason, g->args[0], g->args[1]);
    }
    Com_Printf("[ng wait] diag upgaps active=%d decay=%u conf=%d\n",
               ng.doctor.diag[NG_DIAG_SERVER_CLIENT_GAPS].active,
               ng.doctor.diag[NG_DIAG_SERVER_CLIENT_GAPS].decay_until,
               (int)ng.doctor.diag[NG_DIAG_SERVER_CLIENT_GAPS].confidence);
}

static void ng_cmd_info(void)
{
    network_god_snapshot_t s;
    unsigned i;

    if (!CL_NetworkGod_GetSnapshot(&s)) {
        Com_Printf("Network God: mode %d, no published snapshot (off or not connected).\n",
                   ng.mode);
        Com_Printf("  structural: transport=%llu wire=%llu ack=%llu recv=%llu "
                   "analyze=%llu publish=%llu queue=%llu alloc=%llu\n",
                   (unsigned long long)ng.c_transport_calls,
                   (unsigned long long)ng.c_wire_stamps,
                   (unsigned long long)ng.c_ack_samples,
                   (unsigned long long)ng.c_recv_events,
                   (unsigned long long)ng.c_analyze_ticks,
                   (unsigned long long)ng.c_publish_ticks,
                   (unsigned long long)ng.c_queue_copies,
                   (unsigned long long)ng.c_allocations);
        Com_Printf("  structural: file=%llu console=%llu override=%llu presdelay=%llu "
                   "reconnect=%llu layout=%llu draw=%llu\n",
                   (unsigned long long)ng.c_file_writes,
                   (unsigned long long)ng.c_console_lines,
                   (unsigned long long)ng.c_overrides,
                   (unsigned long long)ng.c_presentation_delay,
                   (unsigned long long)ng.c_reconnects,
                   (unsigned long long)ng_overlay_layout_builds,
                   (unsigned long long)ng_overlay_draw_calls);
        NG_Overlay_PrintState();
        return;
    }

    Com_Printf("Network God: mode %d, health %s (%s)%s\n", ng.mode,
               ng_health_name(s.health), ng_confidence_name(s.health_confidence),
               s.synthetic ? ", SYNTHETIC (Network Lab armed)" : "");
    Com_Printf("  identity: gen=%u endpoint=%s protocol=%d mod=%s state=%d\n",
               s.generation, s.endpoint_redacted, s.protocol, s.mod, s.client_state);
    if (s.real.have_median)
        Com_Printf("  real RTT: median=%d min=%d p95=%d n=%u\n",
                   s.real.median_ms, s.real.min_ms, s.real.p95_ms, s.real.count);
    else
        Com_Printf("  real RTT: collecting (%u/%u samples)\n",
                   s.real.count, (unsigned)NG_MIN_MEDIAN);
    Com_Printf("  effective RTT: median=%d current=%d | ping-adapt delay=%d ms\n",
               s.effective.median_ms, s.effective_current_ms,
               s.ping_adapt_effective_ms);
    Com_Printf("  jitter shield=%d ms | lab out=%d in=%d ms\n",
               s.jitter_presentation_ms, s.lab_out_delay_ms, s.lab_in_delay_ms);
    Com_Printf("  receive: accepted=%llu missing=%llu rejected=%llu reordered=%llu\n",
               (unsigned long long)s.recv_accepted,
               (unsigned long long)s.recv_missing,
               (unsigned long long)s.recv_rejected,
               (unsigned long long)s.recv_reordered);
    if (s.loss_permille == NG_NO_VALUE)
        Com_Printf("  loss: collecting (%llu/%u opportunities), burst=%u unit=%d var=%d\n",
                   (unsigned long long)s.recv_opportunities,
                   (unsigned)NG_MIN_LOSS_OPPORTUNITY, s.longest_burst,
                   s.frame_unit_ms, s.receive_variation_ms);
    else
        Com_Printf("  loss: %d.%d%%, burst=%u unit=%d ms var=%d ms\n",
                   s.loss_permille / 10, s.loss_permille % 10, s.longest_burst,
                   s.frame_unit_ms, s.receive_variation_ms);
    Com_Printf("  send: %u B/s (%u pps), cmd payload %u B/s, packetdup req=%d eff=%d\n",
               s.out_bytes_per_sec, s.out_packets_per_sec, s.out_cmd_payload_per_sec,
               s.requested_packetdup, s.effective_packetdup);
    Com_Printf("  local: stalls=%u worst=%u ms active=%d\n",
               s.local_stall_count, s.local_stall_worst_ms, s.local_stall_active);
    Com_Printf("  host traffic: monitor=%d app_scan=%d state=%s load=%s "
               "physical=%d carriers=%u route_local=%d route_virtual=%d "
               "rx=%u/%u B/s tx=%u/%u B/s "
               "source_status=%s source_scanned=%d source_mask=0x%X probes=%llu\n",
               s.host_traffic_monitor, s.host_source_scan_enabled,
               ng_traffic_state_name(s.host_traffic_state),
               ng_traffic_load_name(s.host_traffic_load),
               s.host_traffic_physical_carriers,
               s.host_traffic_carrier_count,
               s.host_game_route_local,
               s.host_game_route_virtual,
               s.host_other_rx_bytes_per_sec, s.host_traffic_rx_threshold,
               s.host_other_tx_bytes_per_sec, s.host_traffic_tx_threshold,
               ng_host_scan_status_name(s.host_source_status),
               s.host_source_scanned, s.host_source_mask,
               (unsigned long long)ng.c_hostnet_probes);
    Com_Printf("  governor: %s lease=%d control=%s applied=%u rolled_back=%u (%s)\n",
               ng_gov_state_name(s.gov_state), s.lease_held,
               ng_control_cvar(s.lease_control), s.actions_applied,
               s.actions_rolled_back, s.gov_reason);
    Com_Printf("  guardian: state=%d attempts=%u verdict=%s\n",
               s.guardian_state, s.guardian_attempts,
               ng_guard_verdict_name(s.guardian_verdict));
    for (i = 0; i < s.diag_count; i++)
        Com_Printf("  diag: %-22s %-11s %s%s\n", ng_diag_name(s.diag[i].id),
                   ng_confidence_name(s.diag[i].confidence),
                   s.diag[i].synthetic ? "[synthetic] " : "", s.diag[i].evidence);
    for (i = 0; i < s.plan_count; i++) {
        if (s.plan[i].eligible)
            Com_Printf("  plan #%u: %s %d -> %d\n", s.plan[i].id,
                       ng_control_cvar(s.plan[i].control),
                       s.plan[i].requested_value, s.plan[i].proposed_value);
        else
            Com_Printf("  plan #%u: %s %d -> %d (ineligible: %s)\n", s.plan[i].id,
                       ng_control_cvar(s.plan[i].control),
                       s.plan[i].requested_value, s.plan[i].proposed_value,
                       s.plan[i].why_ineligible);
    }
    Com_Printf("  structural: transport=%llu wire=%llu ack=%llu recv=%llu "
               "analyze=%llu publish=%llu queue=%llu override=%llu layout=%llu draw=%llu\n",
               (unsigned long long)s.off_transport_calls,
               (unsigned long long)s.off_wire_stamps,
               (unsigned long long)s.off_ack_samples,
               (unsigned long long)s.off_recv_events,
               (unsigned long long)s.off_analyze_ticks,
               (unsigned long long)s.off_publish_ticks,
               (unsigned long long)s.off_queue_copies,
               (unsigned long long)s.off_overrides,
               (unsigned long long)s.off_layout_builds,
               (unsigned long long)s.off_draw_calls);
    NG_Overlay_PrintState();
}

static void ng_cmd_diagnose(void)
{
    uint32_t now = NG_Now();
    ng_doctor_input_t din;

    if (!CL_NetworkGod_Active()) {
        Com_Printf("Network God is off: nothing is collected, so nothing can be diagnosed.\n");
        return;
    }
    ng_fill_doctor_input(&din, now);
    ng_doctor_evaluate(&ng.doctor, &din);
    ng_publish(now);
    ng_cmd_info();
}

static void ng_cmd_apply(void)
{
    uint32_t id;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: network_god_apply <plan id>\n");
        return;
    }
    if (ng.mode < NG_MODE_GUIDED) {
        Com_Printf("Network God: Guided or Automatic mode is required to apply a plan.\n");
        return;
    }
    id = (uint32_t)strtoul(Cmd_Argv(1), NULL, 10);
    /* The confirmation binds to the FROZEN action, never to a display row:
     * a stale id refuses instead of applying whatever rebuilt last (C1). */
    if (!ng.gov.pending.valid || id != ng.gov.pending.action_id ||
        !ng.gov.pending.token) {
        Com_Printf("Network God: action %u is not the current frozen "
                   "recommendation.\n", id);
        return;
    }
    ng.confirm_token = ng.gov.pending.token;
    Com_Printf("Network God: confirming action %u; Undo stays available.\n", id);
}

static void ng_cmd_undo(void)
{
    if (ng.gov.lease.state != NG_LEASE_HELD) {
        Com_Printf("Network God: no session override is active.\n");
        return;
    }
    ng.undo_pending = true;
    Com_Printf("Network God: override removed, your requested values are back.\n");
}

/* Corrective C5 (TZ 4.5): `network_god_keep` never writes.  It validates the
 * held, VERIFIED, persistable experiment, freezes the exact transaction and
 * opens the dedicated confirmation modal.  Only the modal's OK — after
 * revalidating the frozen identity against the CURRENT lease — performs the
 * one normal configuration write. */
static void ng_cmd_keep(void)
{
    const char *name;

    if (ng.gov.lease.state != NG_LEASE_HELD) {
        Com_Printf("Network God: no session override to keep.\n");
        return;
    }
    if (!ng_control_persistable(ng.gov.lease.control)) {
        Com_Printf("Network God: this experiment is session-only and cannot be persisted.\n");
        return;
    }
    if (ng.gov.state != NG_GOV_STABLE ||
        ng.gov.last_verdict != NG_VERIFY_IMPROVED) {
        Com_Printf("Network God: only a VERIFIED improvement can be kept.\n");
        return;
    }
    name = ng_control_cvar(ng.gov.lease.control);
    if (!name || !*name || !Cvar_FindVar(name)) {
        Com_Printf("Network God: this control has no configuration value.\n");
        return;
    }
    ng.keep_pending.valid = true;
    ng.keep_pending.control = ng.gov.lease.control;
    ng.keep_pending.generation = ng.gov.lease.generation;
    ng.keep_pending.endpoint_hash = ng.gov.lease.endpoint_hash;
    ng.keep_pending.protocol = ng.gov.lease.protocol;
    ng.keep_pending.requested = ng.gov.lease.baseline_value;
    ng.keep_pending.value = ng.gov.lease.effective_value;
    Cbuf_AddText(&cmd_buffer, "ui_network_god_keep_confirm\n");
}

bool CL_NetworkGod_GetKeepPending(char *name, size_t name_size,
                                  int *requested, int *value)
{
    if (!ng.keep_pending.valid)
        return false;
    if (name && name_size)
        Q_strlcpy(name, ng_control_cvar(ng.keep_pending.control), name_size);
    if (requested) *requested = ng.keep_pending.requested;
    if (value)     *value = ng.keep_pending.value;
    return true;
}

void CL_NetworkGod_KeepCancelled(void)
{
    ng.keep_pending.valid = false;
}

/* The modal's OK.  Revalidates the frozen transaction against the CURRENT
 * lease — generation, endpoint, protocol, control, verified verdict and
 * persistence capability — and only then performs the one normal write.
 * Anything stale refuses and writes nothing. */
void CL_NetworkGod_KeepConfirmed(void)
{
    const char *name;
    cvar_t *var;

    if (!ng.keep_pending.valid)
        return;
    ng.keep_pending.valid = false;
    if (ng.gov.lease.state != NG_LEASE_HELD ||
        ng.gov.lease.control != ng.keep_pending.control ||
        ng.gov.lease.generation != ng.keep_pending.generation ||
        ng.gov.lease.endpoint_hash != ng.keep_pending.endpoint_hash ||
        ng.gov.lease.protocol != ng.keep_pending.protocol ||
        ng.gov.lease.effective_value != ng.keep_pending.value ||
        ng.gov.state != NG_GOV_STABLE ||
        ng.gov.last_verdict != NG_VERIFY_IMPROVED ||
        !ng_control_persistable(ng.keep_pending.control)) {
        Com_Printf("Network God: the Keep transaction is stale; nothing was written.\n");
        return;
    }
    name = ng_control_cvar(ng.keep_pending.control);
    if (!name || !*name || !(var = Cvar_FindVar(name)))
        return;
    Com_Printf("Network God: writing %s %d (confirmed Keep).\n",
               name, ng.keep_pending.value);
    Cvar_SetInteger(var, ng.keep_pending.value, FROM_CONSOLE);
    ng.undo_pending = true;     /* the override is no longer needed */
}

static void ng_cmd_reset_session(void)
{
    ng.undo_pending = true;
    ng_clear_generation_state("network_god_reset_session");
    Com_Printf("Network God: session baseline, history and overrides cleared.\n");
}

static void ng_cmd_report_copy(void)
{
    extern const vid_driver_t *vid;
    network_god_snapshot_t s;
    char *buf;

    if (!CL_NetworkGod_GetSnapshot(&s)) {
        Com_Printf("Network God: no snapshot to copy yet.\n");
        return;
    }
    if (!vid || !vid->set_clipboard_data) {
        Com_Printf("Network God: this video backend has no clipboard.\n");
        return;
    }
    buf = Z_TagMalloc(NG_REPORT_MAX, TAG_GENERAL);
    ng.c_allocations++;
    NG_Report_BuildText(buf, NG_REPORT_MAX, &s);
    vid->set_clipboard_data(buf);
    Z_Free(buf);
    Com_Printf("Network God: report copied to the clipboard.\n");
}

static void ng_cmd_report_save(void)
{
    network_god_snapshot_t s;
    char base[MAX_QPATH], txt[MAX_QPATH], json[MAX_QPATH];
    char *buf;
    size_t len;
    bool ok_txt, ok_json;

    if (!CL_NetworkGod_GetSnapshot(&s)) {
        Com_Printf("Network God: no snapshot to save yet.\n");
        return;
    }
    {
        char stamp[32];
        char ep[12];
        time_t t = time(NULL);
        struct tm *lt = localtime(&t);
        if (lt)
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", lt);
        else
            Q_strlcpy(stamp, "00000000-000000", sizeof(stamp));
        /* The whole path must fit MAX_QPATH INCLUDING ".json": the previous
         * "network-god-" prefix pushed it to 65+ chars, both extensions were
         * truncated away and the JSON silently overwrote the TXT (found by
         * the 2026-08-01 headless report check).  31 prefix + 15 stamp + 1 +
         * 11 endpoint + 5 ext = 63 = MAX_QPATH - 1. */
        Q_strlcpy(ep, s.endpoint_redacted, sizeof(ep));
        Q_snprintf(base, sizeof(base), "q2pro-x/network-god/reports/ng-%s-%s",
                   stamp, ep);
    }
    Q_snprintf(txt, sizeof(txt), "%s.txt", base);
    Q_snprintf(json, sizeof(json), "%s.json", base);

    buf = Z_TagMalloc(NG_REPORT_MAX, TAG_GENERAL);
    ng.c_allocations++;
    len = NG_Report_BuildText(buf, NG_REPORT_MAX, &s);
    ok_txt = ng_report_write(txt, buf, len);
    len = NG_Report_BuildJson(buf, NG_REPORT_MAX, &s);
    ok_json = ng_report_write(json, buf, len);
    Z_Free(buf);

    if (ok_txt && ok_json)
        Com_Printf("Network God: report saved as %s(.txt/.json)\n", base);
    else
        Com_Printf("Network God: report save failed (txt=%d json=%d)\n",
                   ok_txt, ok_json);
}

static void ng_cmd_hud_edit(void)
{
    if (!CL_NetworkGod_HudEditActive()) {
        /* Entering edit mode targets the strip on the GAME screen: the
         * overlay window closes and the menu drops away, so the very next
         * click already drags the strip (PO, Bugs/1 15:36 — only the
         * overlay may hide under a menu, never the indication). */
        NG_Overlay_CloseWindow();
        NG_Overlay_HudReveal();
        if (!CL_NetworkGod_HudActive()) {
            Com_Printf("Network God: the HUD is not being drawn, so there is "
                       "nothing to move (Network God menu -> Status -> HUD status).\n");
            return;
        }
        if (cls.key_dest & KEY_MENU)
            Cbuf_AddText(&cmd_buffer, "forcemenuoff\n");
    }
    CL_NetworkGod_HudEditToggle();
    Com_Printf(CL_NetworkGod_HudEditActive()
               ? "Network God: HUD edit mode on — drag with the left mouse button, "
                 "Enter or Escape leaves.\n"
               : "Network God: HUD edit mode off.\n");
}

/* The documented HUD LAYOUT defaults, and only those: the anchor, the offset
 * from it, the scale, the opacity and the strip orientation.  What the HUD
 * SHOWS (view, text detail, palette, motion) is a content choice the player
 * made deliberately, so a layout reset must not silently revert it. */
static void ng_cmd_hud_reset(void)
{
    Cvar_SetInteger(NG_Cvar("cl_network_god_hud_anchor"), 8, FROM_CONSOLE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_hud_x"), 0, FROM_CONSOLE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_hud_y"), 0, FROM_CONSOLE);
    Cvar_SetValue(NG_Cvar("cl_network_god_hud_scale"), 1.0f, FROM_CONSOLE);
    Cvar_SetValue(NG_Cvar("cl_network_god_hud_alpha"), 0.90f, FROM_CONSOLE);
    Cvar_SetInteger(NG_Cvar("cl_network_god_hud_orientation"), 0, FROM_CONSOLE);
    Com_Printf("Network God: HUD layout reset to bottom-right, no offset, "
               "scale 1.0, opacity 0.90, horizontal.\n");
}

static void ng_cmd_guardian_cancel(void)
{
    if (CL_NetworkGod_GuardianCancel())
        Com_Printf("Network God: recovery cancelled.\n");
    else
        Com_Printf("Network God: no recovery incident is open.\n");
}

/* ======================================================================
 * init
 * ====================================================================== */

/* Beta12.1: the snapshot rate changed.  Arrival cadence learned at the old
 * rate would score every new-rate frame as late (60 -> 10 Hz: about 84 ms
 * per frame for up to a minute) or hide real lateness (10 -> 60 Hz).  Only
 * the frame-cadence series restart; packet-sequence loss is kept. */
static void ng_on_snapshot_rate_change(const st_rate_t *before, const st_rate_t *after)
{
    (void)before;
    (void)after;
    ng_recv_reset_cadence(&ng.recv);
}

void CL_NetworkGod_Init(void)
{
    if (ng.initialized)
        return;
    memset(&ng, 0, sizeof(ng));
    CL_ServerTiming_Subscribe(ng_on_snapshot_rate_change);

#define NG_REGISTER(name, def)  name = Cvar_Get(#name, def, NG_FLAGS);
    NG_CVAR_LIST(NG_REGISTER)
#undef NG_REGISTER

    /* read-only references to accepted foreign settings */
    ng_ref_rate          = Cvar_FindVar("rate");
    ng_ref_updaterate    = Cvar_FindVar("cl_updaterate");
    ng_ref_maxpackets    = Cvar_FindVar("cl_maxpackets");
    ng_ref_packetdup     = Cvar_FindVar("cl_packetdup");
    ng_ref_batchcmds     = Cvar_FindVar("cl_batchcmds");
    ng_ref_instantpacket = Cvar_FindVar("cl_instantpacket");
    ng_ref_laghax        = Cvar_FindVar("cl_laghax");
    ng_ref_fixedmove     = Cvar_FindVar("cl_fixedmove");
    ng_ref_feel          = Cvar_FindVar("cl_movement_feel_mode");
    ng_ref_predict_mode  = Cvar_FindVar("cl_predict_move_mode");
    ng_ref_predict       = Cvar_FindVar("cl_predict");

    /* corrective C7: the globally archived overlay-open state is restored
     * consistently at initialization (consumed on the first active frame). */
    ng.overlay_restore_pending = cl_network_god_overlay->integer != 0;

    Cmd_AddCommand("network_god_toggle", ng_cmd_toggle);
    Cmd_AddCommand("network_god_open", ng_cmd_open);
    Cmd_AddCommand("network_god_open_modules", ng_cmd_open_modules);
    Cmd_AddCommand("network_god_waitinfo", ng_cmd_waitinfo);
    Cmd_AddCommand("network_god_info", ng_cmd_info);
    Cmd_AddCommand("network_god_diagnose", ng_cmd_diagnose);
    Cmd_AddCommand("network_god_apply", ng_cmd_apply);
    Cmd_AddCommand("network_god_undo", ng_cmd_undo);
    Cmd_AddCommand("network_god_keep", ng_cmd_keep);
    Cmd_AddCommand("network_god_reset_session", ng_cmd_reset_session);
    Cmd_AddCommand("network_god_report_copy", ng_cmd_report_copy);
    Cmd_AddCommand("network_god_report_save", ng_cmd_report_save);
    Cmd_AddCommand("network_god_traffic_check", ng_cmd_traffic_check);
    Cmd_AddCommand("network_god_hud_edit", ng_cmd_hud_edit);
    Cmd_AddCommand("network_god_hud_reset", ng_cmd_hud_reset);
    Cmd_AddCommand("network_god_guardian_cancel", ng_cmd_guardian_cancel);
    Cmd_AddCommand("network_lab_start", NG_Lab_Start_f);
    Cmd_AddCommand("network_lab_stop", NG_Lab_Stop_f);
    Cmd_AddCommand("network_lab_confirm", NG_Lab_Confirm_f);
    Cmd_AddCommand("network_lab_info", NG_Lab_Info_f);

    ng.initialized = true;
    ng.mode = 0;
    ng.active = false;
    ng.real_current_ms = NG_NO_VALUE;
    ng.effective_current_ms = NG_NO_VALUE;
    ng.last_numdups = -1;
    ng_recv_reset(&ng.recv);
    ng_doctor_reset(&ng.doctor);
    ng_plan_reset(&ng.plan);
    ng_gov_reset(&ng.gov);
    ng_guard_reset(&ng.guardian);
    ng_presentation_reset(&ng.present);
    NG_Lab_ReadConfig();
    Q_strlcpy(ng.mod, "baseq2", sizeof(ng.mod));
}

void CL_NetworkGod_Shutdown(void)
{
    if (!ng.initialized)
        return;
    NG_Lab_Stop("client shutdown", false);
    NG_HostNet_Shutdown();
    ng.initialized = false;
    ng.active = false;
}
