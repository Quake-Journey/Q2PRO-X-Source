/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_guidance.h — Q2PRO-X 1.5 Network God Guidance (corrective TZ §6).
 *
 * ONE pure, deterministic, allocation-free decision module at the seam
 * between the immutable facts (Doctor, frozen plan, modules, capabilities)
 * and every presenter (Summary, Action Center, Events, Modules, HUD, TXT,
 * JSON).  Presenters never diagnose and never choose actions; Guidance never
 * reads cvars, never touches the engine and never consumes the snapshot that
 * carries its own output.
 *
 * Localization: items carry SEMANTIC message ids plus numeric arguments.
 * RU/EN text lives only in the presenters; JSON stores ids and numbers.
 */

#ifndef Q2PROX_NETWORK_GOD_GUIDANCE_H
#define Q2PROX_NETWORK_GOD_GUIDANCE_H

#include "network_god_core.h"

/* ── semantic identity ─────────────────────────────────────────────────── */

typedef enum {
    NG_GUID_NONE = 0,
    NG_GUID_HEALTHY,
    NG_GUID_HIGH_RTT,
    NG_GUID_RTT_VARIATION,
    NG_GUID_CADENCE,
    NG_GUID_DOWN_GAPS,
    NG_GUID_UP_GAPS,
    NG_GUID_REORDER,
    NG_GUID_REORDER_AMBIG,
    NG_GUID_SUPPRESSION,
    NG_GUID_BACKLOG,
    NG_GUID_LOCAL_STALL,
    NG_GUID_PACING,
    NG_GUID_PING_ADAPT,
    NG_GUID_AUTOPORT_SCAN,
    NG_GUID_JITTER_ACTIVE,
    NG_GUID_LAB_ACTIVE,
    NG_GUID_GUARDIAN,
    NG_GUID_INSUFFICIENT,
    NG_GUID_ACTION_FLIGHT,      /* the frozen action applying/settling/verifying */
    NG_GUID_ACTION_RESULT,      /* verified/stable, Undo/Keep legal              */
    NG_GUID_COOLDOWN,
    NG_GUID_ROLLBACK,           /* rollback/fail-open just happened              */
    NG_GUID_COUNT
} ng_guid_id_t;

typedef enum {
    NG_GS_NO_ACTION = 0, NG_GS_WAIT, NG_GS_MANUAL_CHECK, NG_GS_CAN_APPLY,
    NG_GS_BLOCKED, NG_GS_WAITING_CONFIRMATION, NG_GS_APPLYING, NG_GS_SETTLING,
    NG_GS_VERIFYING, NG_GS_VERIFIED, NG_GS_STABLE, NG_GS_ROLLING_BACK,
    NG_GS_ROLLED_BACK, NG_GS_COOLDOWN, NG_GS_SUSPENDED, NG_GS_RECOVERY,
    NG_GS_SYNTHETIC
} ng_guid_state_t;

typedef enum {
    NG_ROLE_REMEDIATION = 0, NG_ROLE_MITIGATION, NG_ROLE_MEASUREMENT,
    NG_ROLE_INFORMATION, NG_ROLE_SAFETY
} ng_guid_role_t;

typedef enum {
    NG_ACTOR_NETWORK_GOD = 0, NG_ACTOR_PLAYER, NG_ACTOR_EXTERNAL
} ng_guid_actor_t;

/* The closed executable-action allowlist (TZ 6.3). */
typedef enum {
    NG_GACT_NONE = 0,
    NG_GACT_OPEN_PAGE,
    NG_GACT_APPLY_FROZEN_ACTION,
    NG_GACT_UNDO,
    NG_GACT_KEEP,
    NG_GACT_STOP_LAB,
    NG_GACT_CANCEL_GUARDIAN,
    NG_GACT_COPY_STEPS,
    NG_GACT_COPY_REPORT
} ng_guid_action_t;

/* Typed menu destinations; ONE table in the facade maps them to pages. */
typedef enum {
    NG_PAGE_NONE = 0,
    NG_PAGE_NETWORK_GOD,        /* the hub (mode setting lives here)         */
    NG_PAGE_PERMISSIONS,
    NG_PAGE_JITTER,
    NG_PAGE_GUARDIAN,
    NG_PAGE_LAB,
    NG_PAGE_LAGHAX,
    NG_PAGE_PING_ADAPT,
    NG_PAGE_CHANNEL,            /* advanced network / port scanner           */
    NG_PAGE_PREDICT,            /* weapon/player prediction settings         */
    NG_PAGE_PERF_HUD
} ng_guid_page_t;

/* Semantic message ids.  Text lives in the presenters (RU/EN pairs keyed by
 * these ids); numeric arguments ride in args[]. */
typedef enum {
    NG_MSG_NONE = 0,
    /* meanings */
    NG_MSG_HEALTHY, NG_MSG_HEALTHY_PARTIAL,
    NG_MSG_HIGH_RTT, NG_MSG_RTT_VAR, NG_MSG_RTT_VAR_FAR, NG_MSG_CADENCE,
    NG_MSG_DOWN_GAPS, NG_MSG_DOWN_GAPS_FAR,
    NG_MSG_UP_GAPS, NG_MSG_REORDER_STRONG, NG_MSG_REORDER_AMBIG,
    NG_MSG_SUPPRESSION, NG_MSG_BACKLOG, NG_MSG_LOCAL_STALL, NG_MSG_PACING,
    NG_MSG_PING_ADAPT_ON, NG_MSG_PING_ADAPT_IDLE, NG_MSG_AUTOPORT_SCAN,
    NG_MSG_JITTER_ON, NG_MSG_JITTER_WAITING, NG_MSG_LAB_ON, NG_MSG_GUARDIAN,
    NG_MSG_COLLECTING, NG_MSG_NOT_CONNECTED, NG_MSG_DEMO, NG_MSG_LOADING,
    NG_MSG_ACTION_WAITCONF, NG_MSG_ACTION_APPLYING, NG_MSG_ACTION_SETTLING,
    NG_MSG_ACTION_VERIFYING, NG_MSG_ACTION_STABLE, NG_MSG_ACTION_ROLLBACK,
    NG_MSG_COOLDOWN,
    /* steps */
    NG_MSG_STEP_STOP_DOWNLOADS, NG_MSG_STEP_TRY_CABLE, NG_MSG_STEP_CHECK_VPN,
    NG_MSG_STEP_OBSERVE_60S, NG_MSG_STEP_COPY_REPORT, NG_MSG_STEP_NEARER_SERVER,
    NG_MSG_STEP_CHECK_ROUTER, NG_MSG_STEP_WAIT_DRAIN, NG_MSG_STEP_PERF_HUD,
    NG_MSG_STEP_VPN_ROUTE, NG_MSG_STEP_ENABLE_PREDICTS,
    NG_MSG_UP_GAPS_MAXED, NG_MSG_UP_GAPS_DECAY,
    NG_MSG_WAITEV_PRED, NG_MSG_WAITEV_SECOND_STEP,
    NG_MSG_WAITEV_PATH, NG_MSG_WAITEV_CALM, NG_MSG_WAITEV_BUDGET,
    NG_MSG_WAITEV_COSTLY,
    NG_MSG_WAITEV_GOV_BASELINE, NG_MSG_WAITEV_GOV_WINDOW,
    NG_MSG_WAITEV_GOV_COOLDOWN,
    NG_MSG_STEP_OTHER_TRAFFIC, NG_MSG_STEP_NIC_IDLE,
    NG_MSG_STEP_TRAFFIC_NO_IMPACT,
    NG_MSG_STEP_PAUSE_STEAM, NG_MSG_STEP_PAUSE_TORRENT,
    NG_MSG_STEP_CHECK_WINDOWS_UPDATE,
    NG_MSG_STEP_WIFI_MEASURED, NG_MSG_STEP_WIRED_OK,
    NG_MSG_STEP_GATEWAY_BAD, NG_MSG_STEP_GATEWAY_OK,
    NG_MSG_STEP_LAGHAX_ADAPTIVE, NG_MSG_STEP_TOOLS_ALREADY_ON,
    NG_MSG_STEP_TUNE_CHANNEL,
    /* benefit / tradeoff / verify / rollback */
    NG_MSG_BEN_SMOOTHER_REMOTE, NG_MSG_BEN_FEWER_UPSTREAM_GAPS,
    NG_MSG_BEN_SMOOTHER_CORRECTIONS, NG_MSG_BEN_BETTER_PORT,
    NG_MSG_TRD_PRESENTATION_DELAY, NG_MSG_TRD_UPLOAD_BYTES,
    NG_MSG_TRD_SMOOTH_WINDOW, NG_MSG_TRD_NEXT_CONNECT_ONLY,
    NG_MSG_VER_DISCONTINUITY, NG_MSG_VER_GAP_CONSEQUENCES, NG_MSG_VER_CORR_P95,
    NG_MSG_VER_RTT_BEFORE_AFTER,
    NG_MSG_ROLL_WORSE_OR_GUARD, NG_MSG_ROLL_DEBT, NG_MSG_ROLL_BACKLOG,
    /* blocked reasons */
    NG_MSG_BLK_MODE, NG_MSG_BLK_PERMISSION, NG_MSG_BLK_EVIDENCE,
    NG_MSG_BLK_CONTEXT,
    NG_MSG_COUNT
} ng_guid_msg_t;

typedef struct {
    ng_guid_actor_t actor;
    ng_guid_msg_t   msg;
} ng_guid_step_t;

typedef struct {
    ng_guid_id_t    id;
    ng_guid_state_t state;
    ng_guid_role_t  role;
    ng_guid_actor_t actor;
    ng_diag_id_t    diag;
    ng_control_t    control;
    ng_confidence_t confidence;
    bool            synthetic;
    ng_guid_msg_t   msg;            /* the meaning/impact line               */
    int             args[4];
    ng_guid_step_t  steps[4];
    int             step_count;
    ng_guid_msg_t   benefit, tradeoff, verify, rollback, blocked_reason;
    int             verify_target;
    uint32_t        verify_window_ms;
    ng_guid_action_t action;
    ng_guid_page_t  page;
    uint32_t        token;          /* one-shot invocation nonce             */
} ng_guid_item_t;

#define NG_GUID_MAX_ITEMS 8

typedef struct {
    ng_guid_item_t item[NG_GUID_MAX_ITEMS];
    int            count;
    int            primary;         /* index into item[], -1 = none          */
    uint32_t       epoch;           /* token namespace, bumps per build      */
} ng_guidance_set_t;

/* WHY command redundancy is not proposed yet (PO 2026-08-02): the card must
 * name the thing being collected, with progress numbers. */
typedef enum {
    NG_PD_WAIT_NONE = 0,
    NG_PD_WAIT_PRED,            /* counting confirmed lost-command events   */
    NG_PD_WAIT_SECOND_STEP,     /* 60 s continuous healthy before step 2    */
    NG_PD_WAIT_PATH,            /* batched path not proven on this server   */
    NG_PD_WAIT_CALM,            /* suppression/backlog must clear first     */
    NG_PD_WAIT_BUDGET,          /* would exceed the outgoing byte budget    */
    NG_PD_WAIT_COSTLY,          /* the copy would cost >35 % of upload      */
    NG_PD_WAIT_GOV_BASELINE,    /* governor is still building the baseline  */
    NG_PD_WAIT_GOV_WINDOW,      /* eligible; waiting for a stable window    */
    NG_PD_WAIT_GOV_COOLDOWN,    /* eligible; cooldown after the last action */
} ng_guid_pd_wait_t;

/* ── narrow immutable input ────────────────────────────────────────────── */

typedef struct {
    bool     active;                /* diag row for this id                  */
    bool     decaying;              /* not active now - only the decay tail  */
    bool     synthetic;
    ng_confidence_t confidence;
    int      value;
} ng_guid_diag_row_t;

typedef struct {
    uint32_t now;
    int      mode;                  /* 0..3                                  */
    bool     connected, demo, loading;
    uint32_t observe_permille;
    int      real_median_ms, real_p95_ms;
    bool     have_median;
    ng_guid_diag_row_t diag[NG_DIAG_MAX];

    /* governor / frozen action */
    ng_gov_state_t gov_state;
    ng_verify_t    gov_verdict;
    bool     pending_valid;
    uint32_t pending_action_id;
    ng_control_t pending_control;
    int      pending_requested, pending_proposed;
    bool     lease_held;
    ng_control_t lease_control;
    bool     lease_persistable;
    uint32_t cooldown_remaining_ms;
    uint32_t verify_remaining_ms;

    /* modules */
    bool     lab_armed;
    int      guardian_state;        /* 0 idle; >0 incident/recovery          */
    uint32_t guardian_attempts;
    bool     autoport_scanning;
    int      autoport_percent;
    bool     autoport_intent_armed;
    bool     pa_on;
    int      pa_delay_ms;
    bool     jitter_feature_on, jitter_engaged;
    int      jitter_buffer_ms;
    bool     maxpackets_bypassed;
    /* the client's OWN latency tools, for expert high-ping advice */
    bool     predicts_off;          /* weapon master or player predict off   */
    bool     laghax_not_adaptive;
    /* structural truths about the controls (PO 2026-08-02): the recipes must
     * speak them instead of pretending to wait for evidence */
    bool     packetdup_at_max;      /* requested value == protocol ceiling  */
    /* WHY command redundancy is not proposed yet, with progress numbers -
     * «ждёт доказательств» without a subject was an evasion (PO). */
    int      pd_wait;               /* ng_guid_pd_wait_t                    */
    int      pd_wait_have;
    int      pd_wait_need;
    bool     perm_off_packetdup;
    bool     perm_off_laghax;
    bool     perm_off_jitter;
    bool     perm_off_autoport;
    /* MEASURED host facts (PO 2026-08-02): advice names a fact or stays
     * silent — never a blind ISP checklist. */
    bool     host_have_link;
    bool     host_wireless;
    int      host_link_mbps;
    bool     host_have_gateway;
    int      host_gateway_rtt_ms;
    bool     host_have_bytes;
    ng_traffic_state_t host_traffic_state;
    uint32_t host_other_rx_bytes_per_sec;
    uint32_t host_other_tx_bytes_per_sec;
    uint32_t host_other_bytes_per_sec;
    uint32_t host_source_mask;
    ng_traffic_impact_t host_traffic_impact;

    /* capabilities (from the registry seam, never guessed from cvars) */
    bool     can_apply, can_undo, can_keep, can_stop_lab, can_cancel_guardian;

    /* pinning */
    ng_guid_id_t prev_primary;
} ng_guid_input_t;

/* Build the semantic set.  Pure, deterministic, allocation-free. */
void ng_guidance_build(const ng_guid_input_t *in, ng_guidance_set_t *out);

/* The priority class (1 = strongest) of a semantic id under this input;
 * exposed for tests and the pin rule. */
int ng_guidance_class(ng_guid_id_t id);

#endif /* Q2PROX_NETWORK_GOD_GUIDANCE_H */
