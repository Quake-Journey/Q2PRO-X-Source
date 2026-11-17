/*
 * network_god_internal.h — shared state between the Network God translation
 * units.  NOT a public interface: nothing outside src/client/network_god*.c
 * may include this file.
 *
 * TZ section 6 requires that the Fact Authority, Diagnosis Authority, Safety
 * Governor, Overlay, Jitter Shield, Guardian and Lab stay separate
 * authorities.  The pure ones live in network_god_core.[ch]; this header is
 * the narrow seam their CLIENT drivers share so none of them has to reach
 * into another's statics or parse another's text.
 */

#ifndef Q2PROX_NETWORK_GOD_INTERNAL_H
#define Q2PROX_NETWORK_GOD_INTERNAL_H

#include "network_god.h"

#define NG_RATE_WINDOW_MS   1000u
#define NG_OUT_RING          256u
#define NG_FF_RING            32u
#define NG_REPORT_MAX   (48u * 1024u)

typedef struct {
    uint32_t sequence;
    uint32_t bytes;
    uint32_t at;
} ng_out_sample_t;

typedef struct {
    bool        initialized;
    bool        active;             /* mode >= 1: the one hot gate           */
    int         mode;

    /* exact identity */
    uint32_t    generation;
    uint32_t    endpoint_hash;
    netadr_t    endpoint;
    int         protocol;
    char        mod[64];
    bool        identity_valid;

    /* fact authority */
    ng_series_t real_rtt;
    ng_series_t effective_rtt;
    ng_series_t frame_time;
    ng_smoothed_t real_smoothed;
    ng_recv_t   recv;
    ng_stall_t  stall;
    int         real_current_ms;
    int         effective_current_ms;
    uint32_t    baseline_started;

    uint32_t    ff_drop_at[NG_FF_RING];
    uint32_t    ff_pred_at[NG_FF_RING];
    uint32_t    ff_supp_at[NG_FF_RING];
    uint32_t    ff_drop_head, ff_pred_head, ff_supp_head;
    unsigned    last_frame_flags;

    ng_out_sample_t out[NG_OUT_RING];
    uint32_t    out_head;
    uint32_t    cmd_payload[NG_OUT_RING];
    uint32_t    cmd_payload_at[NG_OUT_RING];
    uint32_t    cmd_head;
    int         last_numdups;
    uint64_t    datagrams_logical;
    uint64_t    datagrams_wire;

    /* transport arbiter */
    ng_stage_fn_t stage[NG_STAGE_COUNT];
    bool        adapter_installed;

    /* analysis */
    ng_doctor_t doctor;
    ng_plan_t   plan;
    ng_governor_t gov;
    ng_guardian_t guardian;
    ng_jitter_ctl_t jitter;
    ng_presentation_t present;
    uint32_t    next_analyze;
    uint32_t    next_publish;
    uint32_t    strong_instability_since;
    uint32_t    healthy_since;      /* continuous healthy streak start */
    struct {
        bool     pending;           /* coalesced until the next NG frame */
        bool     active;            /* clean baseline is being rebuilt  */
        uint32_t serial;
        uint32_t applied_at;
        char     causes[NG_SNAP_TEXT];
    }           local_rebaseline;
    uint64_t    hostnet_game_rx_bytes; /* physical Quake bytes / NIC sample */
    uint64_t    hostnet_game_tx_bytes;
    char        server_hostname[80];    /* from the server's status reply    */
    bool        hostname_requested;
    uint64_t    c_hostnet_probes;
    struct {
        uint32_t last_tick;
        uint32_t quiet_at;
        bool     have_quiet;
        ng_traffic_game_metrics_t quiet;
        ng_traffic_game_metrics_t current_metrics;
        ng_traffic_episode_t current;
        ng_traffic_episode_t history[NG_TRAFFIC_EPISODE_RING];
        uint32_t history_head;
        uint32_t history_count;
        struct {
            ng_traffic_check_state_t state;
            uint32_t began_at;
            uint32_t deadline;
            uint32_t before_rx;
            uint32_t before_tx;
            bool traffic_reduced;
            ng_traffic_game_metrics_t before;
            ng_traffic_game_metrics_t after;
        } check;
    }           host_traffic;
    bool        overlay_restore_pending;  /* archived open state (C7) */
    ng_guidance_set_t guidance;     /* built on the analysis tick (TZ 6)   */
    ng_guid_id_t guidance_prev_primary;
    /* corrective C6 (TZ 5.5): the frozen Lab start transaction */
    struct {
        bool            valid;
        bool            remote;
        uint32_t        endpoint_hash;
        uint32_t        generation;
        ng_lab_config_t cfg;
    }           lab_start_pending;
    /* corrective C5: the pending Keep transaction, opened by network_god_keep
     * and completed ONLY by the modal's OK after revalidation */
    struct {
        bool         valid;
        ng_control_t control;
        uint32_t     generation;
        uint32_t     endpoint_hash;
        int          protocol;
        int          requested;
        int          value;
    }           keep_pending;
    /* Jitter verification evidence (corrective C2): remote presentation
     * discontinuities measured at the resolve seam. */
    struct {
        int      ent;
        float    org[3];
        uint32_t at;
    }           js_disc_cache[64];
    uint64_t    js_disc_total;
    struct { uint32_t at; uint64_t total; } js_disc_hist[16];
    uint32_t    js_disc_hist_head;
    bool        autoport_scanned_session;
    /* corrective C4: typed one-shot next-connect intent + receipt */
    struct {
        bool     armed;
        uint32_t endpoint_hash;
        uint32_t origin_generation;
        int      protocol;
        uint32_t expires_at;
    }           autoport_intent;
    struct {
        bool     valid;
        uint32_t generation;
        uint32_t endpoint_hash;
        int      rtt_before_ms;
        int      port;
        int      rtt_after_ms;
    }           autoport_receipt;
    bool        undo_pending;
    uint32_t    confirm_token;    /* Guided confirm nonce, 0 = none */

    /* guardian externals */
    bool        guard_user_action;
    bool        guard_server_reject;
    uint32_t    last_authoritative_at;

    /* Lab */
    bool        lab_armed;
    bool        lab_draining; /* stop may replay a packet that disconnects */
    /* The experiment's observation interval extends through the first ACK
     * of a command sent after Stop. Real history is parked, never relabelled. */
    struct {
        bool active;
        uint32_t clean_sequence;
        ng_recv_t recv;
        ng_series_t effective_rtt;
        ng_doctor_t doctor;
        int effective_current_ms;
        uint32_t ff_drop_at[NG_FF_RING], ff_pred_at[NG_FF_RING], ff_supp_at[NG_FF_RING];
        uint32_t ff_drop_head, ff_pred_head, ff_supp_head;
        unsigned last_frame_flags;
    } lab_facts;
    uint32_t    lab_seed_used;
    ng_lab_config_t lab_cfg;
    ng_lab_model_t  lab_out_model, lab_in_model;
    ng_lab_queue_t  lab_out_q, lab_in_q;
    ng_lab_entry_t *lab_out_entries, *lab_in_entries;
    unsigned char  *lab_out_bytes, *lab_in_bytes;
    /* corrective C6: per-entry source addresses replaced the one mutable
     * global from-slot; field retired. */
    bool            lab_in_dispatching;

    /* published snapshot */
    network_god_snapshot_t snap;
    bool        snap_valid;

    /* structural off-state proof (TZ 4.1) */
    uint64_t    c_transport_calls;
    uint64_t    c_wire_stamps;
    uint64_t    c_ack_samples;
    uint64_t    c_recv_events;
    uint64_t    c_analyze_ticks;
    uint64_t    c_publish_ticks;
    uint64_t    c_queue_copies;
    uint64_t    c_allocations;
    uint64_t    c_file_writes;
    uint64_t    c_console_lines;
    uint64_t    c_overrides;
    uint64_t    c_presentation_delay;
    uint64_t    c_reconnects;
} ng_state_t;

extern ng_state_t ng;

/* Drawing counters are owned by the overlay translation unit but are proven
 * from the one structural table, so the off-state proof stays in one place. */
extern uint64_t ng_overlay_layout_builds;
extern uint64_t ng_overlay_draw_calls;

/* ── shared helpers owned by network_god.c ────────────────────────── */

uint32_t NG_Now(void);
void     NG_LabFactsBegin(void);
bool     NG_LabObserving(void);
void     NG_Debug(const char *fmt, ...) q_printf(1, 2);
uint32_t NG_EndpointHash(const netadr_t *adr);
bool     NG_IsLocalEndpoint(const netadr_t *adr);

/* ── host network facts (PO 2026-08-02) ───────────────────────────────────
 * Route/link facts follow the game socket, while traffic counters aggregate
 * operational hardware carriers so split-routed VPN/Steam traffic is not
 * invisible. Every field is optional; absent means "unknown", never a guess.
 * Refreshed on a bounded 5 s cadence inside the analysis tick. */
typedef struct {
    bool     have_link;
    bool     wireless;              /* IF_TYPE_IEEE80211                    */
    bool     link_up;
    bool     game_route_local;
    bool     game_route_virtual;
    bool     traffic_physical_carriers;
    uint32_t traffic_carrier_count;
    int      link_mbps;
    bool     have_gateway;
    uint32_t gateway_ip;
    int      gateway_rtt_ms;        /* NG_NO_VALUE when unanswered          */
    uint32_t gateway_samples;
    bool     have_bytes;
    bool     traffic_monitor;
    bool     source_scan_enabled;
    uint64_t interface_luid;
    uint64_t traffic_carrier_signature;
    uint64_t rx_bytes, tx_bytes;
    uint32_t sampled_at;
    uint32_t other_rx_bytes_per_sec;
    uint32_t other_tx_bytes_per_sec;
    uint32_t other_bytes_per_sec;   /* everything on this NIC except Quake  */
    uint32_t traffic_rx_threshold;
    uint32_t traffic_tx_threshold;
    ng_traffic_eval_t traffic_eval;
    ng_traffic_load_t traffic_load;
    bool     source_scanned;
    ng_host_scan_status_t source_status;
    uint32_t source_mask;
} ng_hostnet_t;


void NG_HostNet_Tick(uint32_t now);
void NG_HostNet_Reset(void);
void NG_HostNet_Shutdown(void);
const ng_hostnet_t *NG_HostNet_Get(void);
void     NG_RedactEndpoint(char *dst, size_t size, const netadr_t *adr);
void     NG_TransportSync(void);
cvar_t  *NG_Cvar(const char *name);     /* module-owned cvar lookup, once     */

/* ── Jitter Shield (network_god_jitter.c) ─────────────────────────── */

void NG_Jitter_Reset(void);
void NG_Jitter_Tick(uint32_t now);
bool NG_Jitter_Resolve(int entity_number, int buffer_ms, uint32_t generation,
                       vec3_t out_origin, vec3_t out_angles);
uint32_t NG_Jitter_LanesActive(void);

/* ── Connection Guardian (network_god_guardian.c) ─────────────────── */

void NG_Guardian_Tick(uint32_t now);

/* ── Network Lab (network_god_lab.c) ──────────────────────────────── */

void NG_Lab_Pump(void);
void NG_Lab_Stop(const char *reason, bool flush);
void NG_Lab_Start_f(void);
void NG_Lab_Stop_f(void);
void NG_Lab_Confirm_f(void);
void NG_Lab_Info_f(void);
void NG_Lab_ReadConfig(void);

/* ── Report builders (network_god_report.c) ───────────────────────── */

size_t NG_Report_BuildText(char *buf, size_t size,
                           const network_god_snapshot_t *s);
size_t NG_Report_BuildJson(char *buf, size_t size,
                           const network_god_snapshot_t *s);

#endif /* Q2PROX_NETWORK_GOD_INTERNAL_H */
