/*
 * network_god.h — Q2PRO-X 1.5 Network God, public facade.
 *
 * ONE deep client-only module that owns network intelligence: exact
 * connection identity, the single latency ledger, the Doctor, the Safety
 * Governor, the transport arbiter, the remote-only Jitter Shield, the
 * Connection Guardian and the explicitly armed Network Lab.
 *
 * The rest of the client knows only what is declared here: lifecycle hooks,
 * narrow observation callbacks at seams that already exist, one immutable
 * snapshot accessor, typed effective-policy getters, the transport
 * arbitration API and overlay/HUD draw+input hooks.  Nothing outside this
 * module may touch a metric ring, a diagnosis, a plan, a lease or a queue.
 *
 * What this module is NOT:
 *   - it is not a second network stack: there is no global NET_SendPacket
 *     wrapper, no second netchan parser, no background polling thread;
 *   - it does not change server or protocol authority;
 *   - it does not retune the accepted LagHax / prediction / movement-feel /
 *     Ping Adaptation behaviour or their displays;
 *   - it does not parse `net_stats`, `cl_avfx_info` or the Performance HUD.
 *
 * Off-state contract (`cl_network_god_mode 0`): after one-time cvar
 * registration every seam below is one predictable branch.  No allocation,
 * no packet copy, no queued datagram, no timestamp sample, no diagnosis or
 * control tick, no probe, no filesystem or clipboard work, no console output,
 * no effective override, no presentation delay and no reconnect action.
 * `network_god_info` prints the structural counters that make that assertable
 * rather than merely claimed.
 *
 * Accepted child modules keep their own cvars in mode 0.  Turning Network God
 * off must never silently disable a user's LagHax, predictions or Ping
 * Adaptation, so their own counters are theirs, not Network God work.
 */

#ifndef Q2PROX_NETWORK_GOD_H
#define Q2PROX_NETWORK_GOD_H

#include "client.h"
#include "network_god_core.h"
#include "network_god_guidance.h"
#include "ping_adaptation.h"

/* ── Public mode ──────────────────────────────────────────────────── */

typedef enum {
    NG_MODE_OFF       = 0,
    NG_MODE_DIAGNOSIS = 1,
    NG_MODE_GUIDED    = 2,
    NG_MODE_AUTOMATIC = 3
} network_god_mode_t;

/* ── Immutable snapshot (TZ section 8) ────────────────────────────── */

#define NG_SNAP_TEXT        96
#define NG_SNAP_DIAG_MAX    NG_DIAG_MAX
#define NG_SNAP_PLAN_MAX    NG_PLAN_MAX

typedef struct {
    /* identity */
    uint32_t generation;
    uint32_t endpoint_hash;
    char     endpoint_redacted[NG_SNAP_TEXT];   /* never the literal address
                                                 * unless the user opted in  */
    char     endpoint_literal[NG_SNAP_TEXT];    /* empty unless opted in     */
    /* what the PLAYER recognises, always on screen (PO 2026-08-02) */
    char     server_name[NG_SNAP_TEXT];      /* browser hostname, may be "" */
    char     map_title[NG_SNAP_TEXT];        /* CS_NAME: the MAP, not a host */
    char     server_address[NG_SNAP_TEXT];
    int      protocol;
    char     mod[64];
    int      client_state;
    bool     demo;
    bool     loopback;
    bool     connected;
    bool     active_game;

    /* timing ledger — never collapsed into one "ping" */
    ng_summary_t real;
    ng_summary_t effective;
    ng_smoothed_t real_smoothed;
    int      real_current_ms;
    int      effective_current_ms;
    int      ping_adapt_configured_ms;
    int      ping_adapt_effective_ms;
    int      lab_out_delay_ms;
    int      lab_in_delay_ms;
    int      jitter_presentation_ms;
    int      command_age_ms;
    int      send_age_ms;
    uint32_t local_stall_count;
    uint32_t local_stall_worst_ms;
    bool     local_stall_active;
    int      client_frame_p95_ms;
    int      client_frame_p99_ms;

    /* receive health */
    uint64_t recv_accepted;
    uint64_t recv_duplicates;
    uint64_t recv_reordered;
    uint64_t recv_rejected;
    uint64_t recv_missing;
    uint64_t recv_opportunities;
    int      loss_permille;
    int      inter_burst_ms;
    uint32_t longest_burst;
    uint32_t max_reorder_extent;
    int      frame_unit_ms;
    int      cadence_window_n;      /* cadence samples collected (of 32)     */
    /* measured host facts (PO 2026-08-02) */
    bool     host_have_link, host_wireless, host_link_up;
    bool     host_game_route_local;
    bool     host_game_route_virtual;
    bool     host_traffic_physical_carriers;
    uint32_t host_traffic_carrier_count;
    int      host_link_mbps;
    bool     host_have_gateway;
    int      host_gateway_rtt_ms;
    uint32_t host_gateway_samples;
    bool     host_have_bytes;
    bool     host_traffic_monitor;
    bool     host_source_scan_enabled;
    ng_traffic_state_t host_traffic_state;
    ng_traffic_load_t host_traffic_load;
    uint32_t host_traffic_rx_threshold;
    uint32_t host_traffic_tx_threshold;
    uint32_t host_other_rx_bytes_per_sec;
    uint32_t host_other_tx_bytes_per_sec;
    uint32_t host_other_bytes_per_sec;
    bool     host_source_scanned;
    ng_host_scan_status_t host_source_status;
    uint32_t host_source_mask;
    ng_traffic_impact_t host_traffic_impact;
    ng_traffic_episode_t host_traffic_episode;
    ng_traffic_episode_t host_traffic_history[NG_TRAFFIC_EPISODE_RING];
    uint32_t host_traffic_history_count;
    ng_traffic_check_state_t host_traffic_check_state;
    uint32_t host_traffic_check_remaining_ms;
    bool     host_traffic_check_reduced;
    int      receive_variation_ms;
    unsigned frame_flags;
    uint32_t client_drop_events;
    uint32_t client_pred_events;
    uint32_t suppressed_events;

    /* send health */
    uint64_t datagrams_logical;
    uint64_t datagrams_wire;
    uint32_t out_bytes_per_sec;
    uint32_t out_packets_per_sec;
    uint32_t out_cmd_payload_per_sec;
    uint32_t reliable_backlog;
    bool     fragment_pending;
    int      requested_rate;
    int      requested_updaterate;
    int      requested_maxpackets;
    int      effective_maxpackets;      /* NG_NO_VALUE when bypassed         */
    bool     maxpackets_bypassed;
    char     maxpackets_bypass_reason[NG_SNAP_TEXT];
    int      requested_packetdup;
    int      effective_packetdup;
    bool     batchcmds;
    bool     instantpacket;

    /* prediction health (read-only context) */
    int      requested_laghax;
    int      effective_laghax;
    int      laghax_corrections;
    int      laghax_debt;
    float    laghax_outlier_thresh;
    int      movement_feel_mode;
    int      fixedmove;
    int      predict_move_mode;
    bool     predict_enabled;

    /* modules */
    bool     ping_adapt_present;
    ping_adapt_snapshot_t ping_adapt;
    bool     autoport_present;
    int      autoport_mode;
    bool     autoport_scanning;
    int      autoport_percent;
    int      autoport_winner_port;
    int      autoport_winner_rtt_ms;
    char     autoport_reason[NG_SNAP_TEXT];
    bool     jitter_enabled;
    bool     jitter_auto;
    int      jitter_buffer_ms;
    uint32_t jitter_flushes;
    uint32_t jitter_lanes_active;
    ng_guard_state_t guardian_state;
    uint32_t guardian_attempts;
    uint32_t guardian_next_attempt_ms;
    ng_guard_verdict_t guardian_verdict;
    bool     lab_armed;
    ng_lab_config_t lab_config;
    uint32_t lab_seed_used;
    uint64_t lab_decided, lab_dropped, lab_delayed, lab_reordered;
    uint32_t lab_queue_count, lab_queue_bytes;
    bool     lab_failed_open;

    /* doctor */
    ng_health_t     health;
    ng_confidence_t health_confidence;
    bool            synthetic;
    uint32_t        diag_count;
    ng_diagnosis_t  diag[NG_SNAP_DIAG_MAX];

    /* governor */
    ng_gov_state_t  gov_state;
    bool            lease_held;
    ng_control_t    lease_control;
    int             lease_baseline;
    int             lease_effective;
    uint32_t        actions_applied;
    uint32_t        actions_rolled_back;
    ng_verify_t     last_verdict;
    char            gov_reason[NG_SNAP_TEXT];
    uint32_t        cooldown_remaining_ms;
    /* The recommendation the Governor itself selected.  Published because the
     * presenter must offer Apply for exactly that one — an Apply built from
     * "the first row on screen" would be a second, competing chooser. */
    uint32_t        gov_plan_id;
    ng_guidance_set_t guidance;     /* the ONE semantic decision set        */
    /* the ONE frozen selected action (stable across plan rebuilds) */
    bool            gov_pending_valid;
    ng_control_t    gov_pending_control;
    ng_diag_id_t    gov_pending_problem;
    ng_confidence_t gov_pending_confidence;
    int             gov_pending_requested;
    int             gov_pending_proposed;
    uint32_t        gov_pending_settle_ms;
    uint32_t        gov_pending_verify_ms;
    uint32_t        plan_count;
    ng_recommendation_t plan[NG_SNAP_PLAN_MAX];

    /* presentation (the ONLY thing the strip/HUD read) */
    ng_presentation_t present;
    uint32_t baseline_progress_permille;
    /* A local critical setting or explicit net_restart invalidated all facts
     * from before the change.  While this is true the UI explains that the
     * old window was intentionally forgotten and a fresh one is collecting. */
    bool     local_rebaseline_active;
    uint32_t local_rebaseline_serial;
    char     local_rebaseline_causes[NG_SNAP_TEXT];

    /* structural proof — all zero while mode is 0 */
    uint64_t off_transport_calls;
    uint64_t off_wire_stamps;
    uint64_t off_ack_samples;
    uint64_t off_recv_events;
    uint64_t off_analyze_ticks;
    uint64_t off_publish_ticks;
    uint64_t off_queue_copies;
    uint64_t off_allocations;
    uint64_t off_file_writes;
    uint64_t off_console_lines;
    uint64_t off_overrides;
    uint64_t off_presentation_delay;
    uint64_t off_reconnects;
    uint64_t off_layout_builds;
    uint64_t off_draw_calls;

    /* publication identity */
    uint32_t publish_serial;
    uint32_t published_at;
} network_god_snapshot_t;

/* ── Lifecycle ────────────────────────────────────────────────────── */

void CL_NetworkGod_Init(void);          /* register cvars/commands once      */
void CL_NetworkGod_Shutdown(void);
void CL_NetworkGod_Frame(unsigned now_ms);
void CL_NetworkGod_OnNetchanSetup(void);/* new connection generation         */
void CL_NetworkGod_OnClearState(void);  /* new world on the same connection  */
void CL_NetworkGod_OnDisconnect(void);  /* rollback, stop Lab, detach        */

/* ── Narrow observation callbacks owned by existing seams ─────────── */

void CL_NetworkGod_OnAcknowledge(unsigned sequence, unsigned now_realtime);
void CL_NetworkGod_OnReceive(bool accepted, unsigned sequence, unsigned dropped);
void CL_NetworkGod_OnWireReceiveBytes(size_t bytes);
void CL_NetworkGod_OnServerFrame(int frame_number, unsigned frameflags);
void CL_NetworkGod_OnClientFrame(unsigned frame_ms);
/* Exact size of the `clc_move*` command message and the redundancy count it
 * carried.  Measured, never estimated from the whole datagram. */
void CL_NetworkGod_OnCommandPayload(unsigned payload_bytes, int numdups);

/* ── Transport arbitration (ADR: ONE artificial-delay owner) ──────── */

typedef enum {
    NG_STAGE_LAB = 0,           /* highest priority of the delay owners      */
    NG_STAGE_PING_ADAPT,
    NG_STAGE_COUNT
} ng_stage_t;

typedef void (*ng_stage_fn_t)(const netchan_datagram_t *dg);

/* Claim or release one delay stage.  Passing NULL releases it.  The arbiter
 * owns `Netchan_SetSendAdapter` exclusively; a second owner is a contract
 * violation guarded by tools/check_network_god_contract.py. */
void CL_NetworkGod_TransportRequest(ng_stage_t stage, ng_stage_fn_t fn);
bool CL_NetworkGod_TransportOwns(ng_stage_t stage);

/* The ONE physical emission point for a connected datagram.  Every delay
 * stage releases through it, so the wire timestamp has exactly one owner. */
void CL_NetworkGod_WireSend(netsrc_t sock, const void *data, size_t len,
                            const netadr_t *to, unsigned sequence,
                            int dup_index, bool fragment);

/* ── Immutable snapshot ───────────────────────────────────────────── */

bool CL_NetworkGod_AutoportConsumeIntent(const netadr_t *target);
void CL_NetworkGod_AutoportReceipt(int port, int rtt_ms);
bool CL_NetworkGod_GetKeepPending(char *name, size_t name_size,
                                  int *requested, int *value);
void CL_NetworkGod_KeepConfirmed(void);
void CL_NetworkGod_KeepCancelled(void);
unsigned CL_NetworkGod_LabNextDueIn(void);
bool CL_NetworkGod_InvokeGuidance(ng_guid_id_t id, uint32_t token);
float CL_NetworkGod_JitterLerpShift(void);
/* the server's own status reply carries its hostname (PO 2026-08-02) */
void CL_NetworkGod_OnServerStatus(const netadr_t *from, const char *infostring);
void CL_NetworkGodSendStatus(const netadr_t *adr);   /* implemented in main.c */
/* local-context gates (PO 2026-08-02) */
bool CL_NetworkGod_LocalServerNow(void);
bool CL_NetworkGod_SinglePlayerNow(void);
bool CL_NetworkGod_DemoPlaybackNow(void); /* canonical .dm2 OR .mvd2 gate */
bool CL_NetworkGod_LocalSilenced(void);
bool CL_NetworkGod_LocalPresentationSilenced(void);
bool CL_NetworkGod_GetLabStartPending(bool *remote, int *delay_ms,
                                      int *loss_pct, int *reorder_pct);
void CL_NetworkGod_LabStartConfirmed(void);
void CL_NetworkGod_LabStartCancelled(void);
bool CL_NetworkGod_GetSnapshot(network_god_snapshot_t *out);
network_god_mode_t CL_NetworkGod_Mode(void);
bool CL_NetworkGod_Active(void);        /* mode >= 1                          */

/* ── Typed effective-policy getters ───────────────────────────────── */

/* Each returns the caller's requested value exactly unless a live Governor
 * lease owns that control for the current generation. */
int  CL_NetworkGod_EffectiveLaghax(int requested);
int  CL_NetworkGod_EffectivePacketdup(int requested);

/* ── Jitter Shield (remote presentation only) ─────────────────────── */

bool CL_NetworkGod_JitterActive(void);
int  CL_NetworkGod_JitterBufferMs(void);
/* Resolve one remote entity's presentation state.  Returns false when the
 * caller must use the normal accepted Q2PRO interpolation. */
bool CL_NetworkGod_ResolveRemote(int entity_number, vec3_t out_origin,
                                 vec3_t out_angles);

/* ── Connection Guardian ──────────────────────────────────────────── */

void CL_NetworkGod_GuardianNotifyUserAction(void);
void CL_NetworkGod_GuardianNotifyServerReject(void);
bool CL_NetworkGod_GuardianCancel(void);

/* ── Network Lab ──────────────────────────────────────────────────── */

bool CL_NetworkGod_LabArmed(void);
void CL_NetworkGod_LabStop(const char *reason);
/* Incoming admission seam: returns true when Lab has taken ownership of this
 * datagram and the caller must not process it now. */
bool CL_NetworkGod_LabAdmitIncoming(const netadr_t *from, const void *data,
                                    size_t len);

/* ── Overlay and HUD (LagHax-shaped, coexists with the Performance HUD) ── */

bool  CL_NetworkGod_OverlayActive(void);
void  CL_NetworkGod_OverlayToggle(void);
void  CL_NetworkGod_OverlayDraw(int hud_w, int hud_h, qhandle_t font);
float CL_NetworkGod_OverlayScale(void);
bool  CL_NetworkGod_OverlayKeyEvent(int key, bool down);
void  CL_NetworkGod_OverlayMouseEvent(int mx, int my);

bool  CL_NetworkGod_HudActive(void);
float CL_NetworkGod_HudScale(void);
void  CL_NetworkGod_HudDraw(int hud_w, int hud_h, qhandle_t font);
bool  CL_NetworkGod_HudEditActive(void);
void  CL_NetworkGod_HudEditToggle(void);
bool  CL_NetworkGod_HudKeyEvent(int key, bool down);
void  CL_NetworkGod_HudMouseEvent(int mx, int my);
bool  CL_NetworkGod_HudHandleClick(void);
bool  CL_NetworkGod_HudContainsWindowPoint(int mx, int my);

#endif /* Q2PROX_NETWORK_GOD_H */
