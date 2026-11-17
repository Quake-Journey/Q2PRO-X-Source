/*
 * network_god_core.h — Q2PRO-X 1.5 Network God, pure logic layer.
 *
 * This header and its translation unit are deliberately ENGINE-FREE: they
 * include nothing from the client, the renderer, cvars, netchan or the
 * platform layer.  Everything here is a pure function of its arguments plus
 * an explicitly supplied monotonic millisecond clock.
 *
 * That is what makes the contract testable for real: tools/network_god_core_test.c
 * compiles THIS file directly and drives the same code the client runs, with
 * injected events and an injected clock.  No private array is patched and no
 * behaviour is re-implemented for the test.
 *
 * The authorities implemented here (TZ 2026-07-28 sections 7-18):
 *
 *   1. ng_ledger_*    — the one latency ledger.  Real wire RTT and effective
 *                       gameplay RTT are separate lanes with exact sequence /
 *                       generation identity and ONE-TIME consumption.
 *   2. ng_recv_*      — receive health: accepted / duplicate / reordered /
 *                       dropped sequence facts, loss periods, burst structure,
 *                       server cadence and receive lateness.
 *   3. ng_stall_*     — local main/render stall detection and the exclusion
 *                       window it owns.
 *   4. ng_stats_*     — robust summaries with minimum-evidence gating.  A
 *                       percentile below its minimum sample count is
 *                       `collecting`, never a fabricated zero.
 *   5. ng_doctor_*    — diagnoses with evidence and confidence, entry/exit
 *                       hysteresis and persistence.
 *   6. ng_plan_*      — recommendations and their eligibility.
 *   7. ng_gov_*       — the Safety Governor state machine, one control lease,
 *                       apply/settle/verify/rollback/cooldown.
 *   8. ng_jitter_*    — remote presentation buffer controller and the bracket
 *                       admission rules.  Never extrapolates.
 *   9. ng_guard_*     — Connection Guardian incident classifier and backoff.
 *  10. ng_lab_*       — deterministic synthetic impairment and its bounded
 *                       queue.  Explicitly synthetic, never a normal path.
 *  11. ng_strip_*     — the presentation snapshot the Status Strip / text HUD
 *                       and the overlay read.  Presentation never recomputes.
 *
 * The client wrapper (network_god.c) owns cvars, netchan arbitration, probes,
 * files and diagnostics; it never re-derives any invariant implemented here.
 */

#ifndef Q2PROX_NETWORK_GOD_CORE_H
#define Q2PROX_NETWORK_GOD_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ======================================================================
 * 0. Shared limits.  All storage here is fixed; nothing allocates.
 * ====================================================================== */

#define NG_RTT_RING             256u    /* real + effective RTT samples      */
#define NG_RECV_RING            256u    /* authoritative receive events      */
#define NG_FRAME_RING            64u    /* server-cadence observations       */
#define NG_LOSS_PERIOD_RING      64u    /* RFC 3357 style loss periods       */
#define NG_INCIDENT_RING         64u    /* exceptional incidents shown in UI */
#define NG_BUCKET_RING          600u    /* one-second aggregate buckets      */
#define NG_DIAG_MAX              17u    /* one slot per diagnosis family     */
#define NG_PLAN_MAX               8u    /* concurrent recommendations        */
#define NG_TEXT                  96u    /* bounded evidence/label text       */

/* Windows, TZ section 10. */
#define NG_WINDOW_FAST_MS      2000u
#define NG_WINDOW_WORKING_MS  15000u
#define NG_WINDOW_BASELINE_MS 120000u

/* Minimum evidence, TZ section 10.1.  Below these a value is NOT published. */
#define NG_MIN_MEDIAN             8u
#define NG_MIN_P95               32u
#define NG_MIN_P99              100u
#define NG_MIN_BASELINE_RTT      64u
#define NG_MIN_BASELINE_INTERVAL 32u
#define NG_MIN_LOSS_OPPORTUNITY 100u

/* Analysis / publication cadence, TZ section 10. */
#define NG_ANALYZE_INTERVAL_MS  250u    /* at most 4 Hz                      */
#define NG_PUBLISH_INTERVAL_MS  100u    /* at most 10 Hz                     */

/* Local client settings that change the network path, packet schedule,
 * prediction/compensation model, or the meaning of the measurements.  A
 * real value change in this set invalidates the current observation window;
 * the client driver must discard it and start a clean baseline. */
bool ng_local_change_requires_rebaseline(const char *name);

/* Lab bounded queue.  Storage is caller-owned so an unarmed Lab costs zero. */
#define NG_LAB_MAX_DATAGRAMS   1024u
#define NG_LAB_MAX_BYTES       (2u * 1024u * 1024u)
#define NG_LAB_MAX_DATAGRAM    4096u    /* asserted against MAX_PACKETLEN    */

#define NG_NO_DEADLINE         0xFFFFFFFFu
#define NG_NO_VALUE            (-1)

/* ======================================================================
 * 1. The one latency ledger
 *
 * Two lanes, never merged (TZ section 9):
 *
 *   real RTT      exact wire emission     -> first matching ACK consumption
 *   effective RTT exact logical dispatch  -> first matching ACK consumption
 *
 * Identity is (sequence, generation).  A ring index is NEVER identity: the
 * engine history ring wraps every CMD_BACKUP sequences, so a delayed old
 * datagram must not be able to stamp a slot that a newer sequence owns.
 * ====================================================================== */

typedef enum {
    NG_SAMPLE_OK = 0,
    NG_SAMPLE_NO_WIRE,          /* never physically emitted                  */
    NG_SAMPLE_STALE_GENERATION, /* belongs to a dead connection              */
    NG_SAMPLE_SEQUENCE_MISMATCH,/* ring slot was reused by another sequence  */
    NG_SAMPLE_ALREADY_CONSUMED, /* one ACK, one sample                       */
    NG_SAMPLE_NONMONOTONIC,     /* clock went backwards / not comparable     */
    NG_SAMPLE_ABSURD,           /* outside the plausible domain              */
    NG_SAMPLE_SYNTHETIC,        /* Lab contributed to this datagram          */
    NG_SAMPLE_LOCAL_STALL,      /* contaminated by a local stall             */
    NG_SAMPLE_VERDICT_COUNT
} ng_sample_verdict_t;

/* One outgoing datagram the ledger is still waiting on.  The client copies
 * these fields from its own history slot; the core never dereferences engine
 * memory. */
typedef struct {
    uint32_t sequence;
    uint32_t generation;
    uint32_t logical_sent;      /* entered the outgoing path                 */
    uint32_t wire_sent;         /* physically reached the socket             */
    bool     wire_valid;        /* a real emission happened for THIS sequence*/
    bool     wire_consumed;     /* one-time ownership latch (real lane)      */
    bool     logical_consumed;  /* one-time ownership latch (effective lane) */
    bool     synthetic;         /* Lab owned this datagram                   */
} ng_send_record_t;

/* Decide a real-lane sample.  Returns the verdict and, on NG_SAMPLE_OK,
 * writes the millisecond value.  The caller MUST honour the verdict: this
 * function does not mutate the record, so ownership is consumed by the
 * explicit ng_ledger_consume_* calls below and can be asserted. */
ng_sample_verdict_t ng_sample_real(const ng_send_record_t *rec,
                                   uint32_t sequence, uint32_t generation,
                                   uint32_t acked_at, int *out_ms);

ng_sample_verdict_t ng_sample_effective(const ng_send_record_t *rec,
                                        uint32_t sequence, uint32_t generation,
                                        uint32_t acked_at, int *out_ms);

/* Consume the corresponding lane.  Returns false when the lane was already
 * consumed, which is exactly the defect Codex found in Ping adaptation. */
bool ng_ledger_consume_real(ng_send_record_t *rec);
bool ng_ledger_consume_effective(ng_send_record_t *rec);

/* ======================================================================
 * 2. Robust sample series with minimum-evidence gating
 * ====================================================================== */

typedef struct {
    int      value[NG_RTT_RING];
    uint32_t at[NG_RTT_RING];
    uint32_t head;
    uint32_t filled;
    uint64_t accepted;
    uint64_t excluded[NG_SAMPLE_VERDICT_COUNT];  /* by verdict               */
} ng_series_t;

typedef struct {
    bool     have_min;
    bool     have_median;
    bool     have_p90;
    bool     have_p95;
    bool     have_p99;
    bool     have_mad;
    uint32_t count;
    int      min_ms;
    int      median_ms;
    int      p90_ms;
    int      p95_ms;
    int      p99_ms;
    int      mad_ms;
    bool     have_smoothed;
    int      srtt_ms;           /* alpha 1/8 EWMA                            */
    int      rttvar_ms;         /* beta 1/4 EWMA of |srtt_prev - sample|     */
} ng_summary_t;

void ng_series_reset(ng_series_t *s);
void ng_series_add(ng_series_t *s, uint32_t now, int value);
void ng_series_exclude(ng_series_t *s, ng_sample_verdict_t why);
/* Summarize the samples not older than `window_ms`. */
void ng_series_summarize(const ng_series_t *s, uint32_t now, uint32_t window_ms,
                         ng_summary_t *out);

/* Smoothed estimators are carried separately because they are sequential,
 * not windowed.  RTTVAR is updated from the OLD srtt, per RFC 6298. */
typedef struct {
    bool  have;
    float srtt;
    float rttvar;
} ng_smoothed_t;

void ng_smoothed_reset(ng_smoothed_t *sm);
void ng_smoothed_add(ng_smoothed_t *sm, int sample_ms);

/* ======================================================================
 * 3. Receive health — sequence facts, loss periods, cadence
 * ====================================================================== */

typedef enum {
    NG_RECV_ACCEPTED = 0,
    NG_RECV_DUPLICATE,
    NG_RECV_REORDERED,
    NG_RECV_GAP                 /* one or more sequences never arrived        */
} ng_recv_class_t;

typedef struct {
    /* exact sequence accounting */
    uint32_t expected;          /* next sequence we expect                    */
    bool     have_expected;
    uint64_t accepted;
    uint64_t duplicates;
    uint64_t reordered;
    /* The Q2 netchan refuses out-of-order and repeated datagrams before the
     * client can read their sequence.  A refusal is therefore honest evidence
     * of "duplicate OR reorder", and the Doctor must not upgrade it into
     * either one on its own. */
    uint64_t rejected;
    uint64_t missing;           /* sequences never seen                       */
    uint64_t opportunities;     /* accepted + missing, the loss denominator   */
    uint32_t max_reorder_extent;
    uint32_t max_late_ms;

    /* loss periods, RFC 3357 vocabulary */
    uint32_t period_len[NG_LOSS_PERIOD_RING];
    uint32_t period_at[NG_LOSS_PERIOD_RING];
    uint32_t period_head;
    uint32_t period_filled;
    uint32_t current_period;    /* >0 while consecutive losses continue       */
    uint32_t longest_burst;

    /* authoritative cadence */
    uint32_t last_arrival;
    int32_t  last_frame_number;
    bool     have_last_frame;
    uint32_t interval_window_n;     /* cadence samples in the window (UI)   */
    uint32_t last_frame_arrival;    /* FRAME clock, not the packet clock:
                                     * a sequence-only packet lands between
                                     * frames and must not zero the delta   */
    ng_series_t interval;       /* arrival delta per positive frame delta     */
    ng_series_t lateness;       /* max(0, delta - frame_unit * frame_delta)   */
    int      frame_unit_ms;     /* median unit; NG_NO_VALUE while collecting  */
} ng_recv_t;

void ng_recv_reset(ng_recv_t *r);
/* Forget the learned frame cadence (snapshot-rate change); loss kept. */
void ng_recv_reset_cadence(ng_recv_t *r);

/* One admitted authoritative datagram.  `sequence` is the netchan incoming
 * sequence; `frame_number` is the parsed server frame (or negative when the
 * datagram carried no frame).  Returns the classification actually applied. */
ng_recv_class_t ng_recv_on_admit(ng_recv_t *r, uint32_t now, uint32_t sequence,
                                 bool stall_contaminated);
void ng_recv_on_frame(ng_recv_t *r, uint32_t now, int32_t frame_number,
                      bool stall_contaminated);

/* One datagram the netchan refused.  Its sequence is not readable without a
 * second wire parser, which is forbidden, so it is counted as an unresolved
 * duplicate-or-reorder rather than guessed into a category. */
void ng_recv_on_reject(ng_recv_t *r, uint32_t now);

/* Loss ratio in per-mille, or NG_NO_VALUE below NG_MIN_LOSS_OPPORTUNITY. */
int ng_recv_loss_permille(const ng_recv_t *r);
/* Mean distance between loss periods, in events; NG_NO_VALUE when < 2. */
int ng_recv_inter_burst(const ng_recv_t *r);
/* p95 of receive lateness, or NG_NO_VALUE while collecting. */
int ng_recv_variation_ms(const ng_recv_t *r, uint32_t now, uint32_t window_ms);

/* ======================================================================
 * 4. Local stall detector (TZ section 10.1)
 *
 * A stall begins when an active-game client frame exceeds
 *     max(100 ms, 4 * rolling median active-game client-frame time)
 * and ends after three consecutive frames below half that threshold.
 * ====================================================================== */

#define NG_STALL_MEDIAN_WINDOW  64u
#define NG_STALL_GOOD_RUN        3u     /* consecutive good frames to clear   */
#define NG_STALL_FLOOR_MS      100u     /* absolute floor of the threshold    */
#define NG_STALL_TAIL_MS       250u     /* exclusion tail after a stall ends   */

typedef struct {
    uint32_t frame_ms[NG_STALL_MEDIAN_WINDOW];
    uint32_t head, filled;
    bool     active;
    uint32_t began_at;
    uint32_t worst_ms;
    uint32_t good_run;
    uint32_t threshold_ms;
    uint64_t stall_count;
    uint64_t stall_total_ms;
    uint32_t last_end;          /* stall window end, for exclusion tests      */
} ng_stall_t;

void ng_stall_reset(ng_stall_t *st);
/* Feed one completed active-game client frame.  Returns true while a stall is
 * currently open (this frame included). */
bool ng_stall_on_frame(ng_stall_t *st, uint32_t now, uint32_t frame_ms);
/* True when `at` falls inside or immediately after an open/just-closed stall,
 * i.e. the sample must be excluded from path baselines but stays visible. */
bool ng_stall_contaminates(const ng_stall_t *st, uint32_t at);

/* ======================================================================
 * 5. Doctor — diagnoses, evidence and confidence
 * ====================================================================== */

typedef enum {
    NG_CONF_UNKNOWN = 0,
    NG_CONF_SUGGESTIVE,
    NG_CONF_STRONG,
    NG_CONF_EXACT
} ng_confidence_t;

typedef enum {
    NG_DIAG_HEALTHY = 0,
    NG_DIAG_HIGH_RTT,
    NG_DIAG_RTT_VARIATION,
    NG_DIAG_CADENCE_VARIATION,
    NG_DIAG_RECEIVE_GAPS,
    NG_DIAG_SERVER_CLIENT_GAPS,     /* FF_CLIENTDROP / FF_CLIENTPRED         */
    NG_DIAG_REORDER,
    NG_DIAG_SUPPRESSION,
    NG_DIAG_RELIABLE_BACKLOG,
    NG_DIAG_LOCAL_STALL,
    NG_DIAG_COMMAND_PACING,
    NG_DIAG_PING_ADAPT_ACTIVE,
    NG_DIAG_AUTOPORT_SCAN,
    NG_DIAG_JITTER_SHIELD,
    NG_DIAG_LAB_SYNTHETIC,
    NG_DIAG_GUARDIAN_INCIDENT,
    NG_DIAG_INSUFFICIENT_EVIDENCE
} ng_diag_id_t;

typedef enum {
    NG_HEALTH_NO_DATA = 0,
    NG_HEALTH_EXCELLENT,
    NG_HEALTH_GOOD,
    NG_HEALTH_UNSTABLE,
    NG_HEALTH_POOR
} ng_health_t;

typedef enum {
    NG_POLICY_CAUTIOUS = 0,
    NG_POLICY_BALANCED,
    NG_POLICY_RESPONSIVE
} ng_policy_t;

typedef struct {
    ng_diag_id_t    id;
    bool            active;
    bool            synthetic;      /* driven by Lab evidence                */
    ng_confidence_t confidence;
    uint32_t        since;          /* first continuous entry time           */
    uint32_t        last_seen;
    uint32_t        decay_until;    /* still displayed after recovery        */
    int             value;          /* the measured number behind it         */
    char            evidence[NG_TEXT];
} ng_diagnosis_t;

/* Everything the Doctor needs, gathered by the caller from the authorities
 * above.  Passing a struct keeps the rule set pure and exhaustively testable. */
typedef struct {
    uint32_t now;
    ng_policy_t policy;

    bool     connected;
    bool     active_game;
    bool     demo;

    ng_summary_t real;              /* real wire RTT summary                 */
    ng_summary_t effective;         /* effective gameplay RTT summary        */
    ng_smoothed_t real_smoothed;

    int      receive_variation_ms;  /* NG_NO_VALUE while collecting          */
    int      frame_unit_ms;
    int      loss_permille;         /* NG_NO_VALUE while collecting          */
    uint32_t longest_burst;
    uint32_t current_burst;
    uint64_t reordered;
    uint64_t rejected;          /* netchan refusals: duplicate OR reorder    */
    uint64_t opportunities;
    uint32_t max_reorder_extent;

    bool     stall_active;
    uint32_t stall_count;
    uint32_t stall_worst_ms;

    unsigned frame_flags;           /* raw cl.frameflags of the newest frame */
    uint32_t client_drop_events;    /* FF_CLIENTDROP occurrences in window   */
    uint32_t client_pred_events;    /* FF_CLIENTPRED occurrences in window   */
    uint32_t suppressed_events;
    uint32_t reliable_backlog;      /* pending reliable bytes                */
    bool     fragment_pending;

    bool     ping_adapt_active;
    int      ping_adapt_delay_ms;
    bool     autoport_scanning;
    bool     jitter_active;
    int      jitter_delay_ms;
    bool     lab_armed;
    bool     guardian_incident;

    int      requested_maxpackets;
    int      effective_maxpackets;  /* NG_NO_VALUE when the path bypasses it */
    bool     maxpackets_bypassed;
    /* corrective C7: cl_network_god_history_sec owns how long a DECAYED
     * incident stays visible in the feed and the reports.  0 falls back to
     * one persistence window. */
    uint32_t history_ms;
} ng_doctor_input_t;

typedef struct {
    ng_diagnosis_t diag[NG_DIAG_MAX];
    ng_health_t    health;
    ng_confidence_t health_confidence;
    bool           synthetic_banner;
    uint32_t       evaluations;
    uint32_t       history_ms;      /* decayed-incident retention (C7)       */
} ng_doctor_t;

void ng_doctor_reset(ng_doctor_t *d);
/* One bounded evaluation.  Idempotent for the same input except for the
 * hysteresis timers, which is exactly what makes the matrix golden-testable. */
void ng_doctor_evaluate(ng_doctor_t *d, const ng_doctor_input_t *in);
const char *ng_diag_name(ng_diag_id_t id);
const char *ng_health_name(ng_health_t h);
const char *ng_confidence_name(ng_confidence_t c);

/* Canonical thresholds, exposed so the tests assert the published table
 * rather than a copy of it (TZ section 10.2). */
int ng_threshold_high_rtt_ms(ng_policy_t p);
int ng_threshold_rtt_spread_ms(ng_policy_t p, int median_ms);
int ng_threshold_receive_variation_ms(ng_policy_t p, int frame_unit_ms);
int ng_threshold_gap_permille(ng_policy_t p);
uint32_t ng_threshold_persistence_ms(ng_policy_t p);

/* ======================================================================
 * 6. Recommendations
 * ====================================================================== */

typedef enum {
    NG_CTRL_NONE = 0,
    NG_CTRL_LAGHAX_ADAPTIVE,
    NG_CTRL_PACKETDUP,
    NG_CTRL_JITTER_SHIELD,
    NG_CTRL_AUTOPORT_NEXT_CONNECT,
    NG_CTRL_GUARDIAN,
    /* recommendation-only in version 1 (TZ 12.1) */
    NG_CTRL_RATE,
    NG_CTRL_UPDATERATE,
    NG_CTRL_MAXPACKETS,
    NG_CTRL_BATCHCMDS,
    NG_CTRL_INSTANTPACKET,
    NG_CTRL_FIXEDMOVE,
    NG_CTRL_MOVEMENT_FEEL,
    NG_CTRL_PREDICT_MODE,
    NG_CTRL_PING_ADAPT,
    NG_CTRL_AUTOPORT_FULL_SCAN,
    NG_CTRL_COUNT
} ng_control_t;

/* The single authority for "may Full Automatic touch this?".  A control that
 * is not on the allowlist can never be applied automatically, whatever a
 * policy or a caller believes. */
bool ng_control_automatic_allowed(ng_control_t c);
bool ng_control_guided_allowed(ng_control_t c);
bool ng_control_persistable(ng_control_t c);
const char *ng_control_cvar(ng_control_t c);

typedef struct {
    uint32_t     id;
    uint32_t     generation;
    ng_control_t control;
    ng_diag_id_t problem;
    ng_confidence_t confidence;
    int          requested_value;
    int          proposed_value;
    bool         may_guided;
    bool         may_automatic;
    bool         may_persist;
    bool         eligible;          /* protocol/context permit it right now  */
    char         why_ineligible[NG_TEXT];
    uint32_t     verify_ms;         /* verification window                    */
    uint32_t     settle_ms;
} ng_recommendation_t;

typedef struct {
    ng_recommendation_t item[NG_PLAN_MAX];
    uint32_t count;
    uint32_t next_id;
} ng_plan_t;

/* Context that decides eligibility without guessing. */
typedef struct {
    uint32_t generation;
    int      protocol;              /* 34 / 35 / 36                          */
    bool     q2pro_protocol;        /* protocol 36 batched packetdup path    */
    bool     packetdup_path_active;
    int      requested_packetdup;
    int      protocol_packetdup_max;
    int      requested_laghax;      /* 0 off, 1 fixed, 2 adaptive            */
    int      laghax_corrections_10s;    /* REAL rolling 10 s window (C3)     */
    int      laghax_hard_snaps_10s;
    /* Q2PRO upstream evidence in the Working window — the documented
     * packetdup admission formula (corrective TZ 4.3):
     *   FF_CLIENTPRED >= 2  OR  (FF_CLIENTPRED >= 1 AND FF_CLIENTDROP >= 3) */
    uint32_t client_pred_events;
    uint32_t client_drop_events;
    /* Continuous healthy time; a SECOND redundancy step is forbidden until
     * 60 s of it have actually elapsed (healthy_cooldown consumed, C3). */
    uint32_t healthy_streak_ms;
    /* Total connected wire bytes per second, used only for the absolute
     * 32 KiB/s ceiling. */
    uint32_t outgoing_bytes_per_sec;
    /* MEASURED bytes per second of the `clc_move*` command message alone,
     * excluding the netchan header.  One more redundancy step costs about
     * one command frame, i.e. this divided by (packetdup + 1) — estimating
     * it from the whole datagram would count headers that are NOT
     * duplicated and would refuse every legitimate step.  Zero means "not
     * measured yet", which fails CLOSED rather than guessing. */
    uint32_t outgoing_cmd_payload_per_sec;
    bool     baseline_ready;
    bool     working_ready;
    bool     demo;
    bool     loading;
    bool     lab_armed;
    bool     autoport_scanning;
    bool     stall_active;
    bool     teleport_or_respawn;
    uint32_t healthy_cooldown_ms;
    /* permissions */
    bool     perm_laghax;
    bool     perm_packetdup;
    bool     perm_jitter;
    bool     perm_autoport;
    /* jitter */
    int      jitter_candidate_ms;
    int      jitter_max_ms;
    uint32_t valid_intervals;
    /* autoport */
    uint32_t strong_instability_ms;
    bool     autoport_master_on;    /* the user's own module switch: an OFF
                                     * module is never proposed (PO)        */
    bool     autoport_scanned_this_session;
} ng_plan_input_t;

void ng_plan_reset(ng_plan_t *p);
/* Build the recommendation set from the current diagnoses.  Pure. */
void ng_plan_build(ng_plan_t *p, const ng_doctor_t *d,
                   const ng_plan_input_t *in);
/* The exact admission rule for one automatic control (TZ section 13.3). */
bool ng_plan_automatic_admits(ng_control_t c, const ng_doctor_t *d,
                              const ng_plan_input_t *in, char *why,
                              size_t why_size);

/* ======================================================================
 * 7. Safety Governor
 * ====================================================================== */

typedef enum {
    NG_GOV_OFF = 0,
    NG_GOV_BASELINING,
    NG_GOV_OBSERVING,
    NG_GOV_PLAN_READY,
    NG_GOV_WAITING_CONFIRMATION,
    NG_GOV_APPLYING,
    NG_GOV_SETTLING,
    NG_GOV_VERIFYING,
    NG_GOV_STABLE,
    NG_GOV_ROLLING_BACK,
    NG_GOV_COOLDOWN,
    NG_GOV_SUSPENDED
} ng_gov_state_t;

typedef enum {
    NG_LEASE_FREE = 0,
    NG_LEASE_HELD
} ng_lease_state_t;

typedef struct {
    ng_lease_state_t state;
    uint32_t     generation;
    uint32_t     endpoint_hash;     /* exact endpoint identity, not text     */
    int          protocol;
    ng_control_t control;
    uint32_t     plan_id;
    int          baseline_value;    /* requested value at lease time         */
    int          effective_value;
} ng_lease_t;

/* ── frozen selected action (corrective TZ 4.1, blocker C1) ──────────────
 *
 * The continuously rebuilt recommendation plan is an ephemeral DISPLAY view:
 * every rebuild clears the items and assigns fresh IDs.  The moment the
 * Governor selects an action it copies the COMPLETE recommendation into this
 * governor-owned frozen struct; later plan rebuilds can neither mutate nor
 * erase it, every transition revalidates identity against the frozen copy,
 * and the Guided confirmation token binds to this exact action — never to
 * whatever row the display happened to rebuild last. */
typedef struct {
    bool         valid;
    uint32_t     action_id;         /* stable id from the governor's own seq */
    uint32_t     token;             /* one-shot confirm nonce, consumed on
                                     * apply/undo/rollback/invalidation      */
    uint32_t     generation;
    uint32_t     endpoint_hash;
    int          protocol;
    ng_control_t control;
    ng_diag_id_t problem;
    ng_confidence_t confidence;
    int          requested_value;
    int          proposed_value;
    bool         may_persist;
    uint32_t     settle_ms;
    uint32_t     verify_ms;
} ng_frozen_action_t;

typedef enum {
    NG_VERIFY_PENDING = 0,
    NG_VERIFY_IMPROVED,
    NG_VERIFY_NEUTRAL,
    NG_VERIFY_WORSE,
    NG_VERIFY_GUARD_REGRESSED
} ng_verify_t;

typedef struct {
    ng_gov_state_t state;
    ng_lease_t     lease;
    uint32_t       state_since;
    uint32_t       baseline_since;
    uint32_t       cooldown_until;
    uint32_t       actions_applied;
    uint32_t       actions_rolled_back;
    ng_frozen_action_t pending;     /* the ONE frozen selected action        */
    uint32_t       action_seq;      /* stable action-id source               */
    ng_verify_t    last_verdict;
    char           last_reason[NG_TEXT];
    /* verification bookkeeping */
    int            verify_before;
    int            verify_before2;      /* secondary per-control baseline    */
    int            verify_guard_before;
    int            verify_guard2_before;/* per-control guard baseline        */
    uint32_t       verify_pd_packets_before;
    uint32_t       verify_deadline;
    uint32_t       settle_deadline;
    uint32_t       stable_exit_since;   /* jitter no-longer-needed tracker   */
    bool           autoport_intent_requested; /* consumed by the adapter     */
} ng_governor_t;

typedef struct {
    uint32_t now;
    uint32_t generation;
    uint32_t endpoint_hash;
    int      protocol;
    int      mode;                  /* 0..3, the public cl_network_god_mode  */
    uint32_t observe_sec;
    uint32_t cooldown_sec;
    bool     identity_valid;
    bool     baseline_ready;
    bool     may_act;               /* not loading/demo/lab/scan/stall       */
    uint32_t confirm_token;         /* Guided: token the player confirmed;
                                     * 0 = none.  Must equal pending.token.  */
    bool     undo_requested;
    /* The player's CURRENT requested value for the pending/held control.
     * A live player edit cancels/rolls back the experiment and honors the
     * new request — never restores a stale pre-edit value (TZ 4.1). */
    bool     requested_now_valid;
    int      requested_now;
    int      metric_now;            /* generic RTT metric (fallback only)    */
    int      guard_now;             /* effective-RTT hard guard              */
    bool     fault_injected;        /* test hook: force a failure            */
    /* per-control verification evidence (corrective C2): each family is
     * verified by ITS OWN success metric, never by generic real-RTT p95. */
    int      lh_corr_p95;           /* laghax: p95 correction, wu x10, 10 s  */
    int      lh_hard_snaps_10s;     /* laghax: hard/outlier snaps, 10 s      */
    int      lh_debt;               /* laghax guard: prediction debt         */
    uint32_t pd_gap_events;         /* packetdup: PRED+DROP, Working window  */
    uint32_t pd_out_packets;        /* packetdup: monotonic outgoing packets */
    bool     pd_suppression_or_backlog;
    int      js_disc_events;        /* jitter: presentation discontinuities  */
    int      js_cadence_var_ms;     /* jitter exit metric                    */
    uint32_t js_exit_hold_ms;       /* 2 x entry persistence                 */
} ng_gov_input_t;

void ng_gov_reset(ng_governor_t *g);
/* One bounded governor tick.  Returns true when the effective override should
 * be published this tick (APPLYING entered), false otherwise.  Rollback is
 * signalled by the state becoming NG_GOV_ROLLING_BACK. */
void ng_gov_tick(ng_governor_t *g, const ng_gov_input_t *in,
                 const ng_plan_t *plan);
bool ng_gov_effective(const ng_governor_t *g, ng_control_t c, int requested,
                      int *out_effective);
const char *ng_gov_state_name(ng_gov_state_t s);

/* ======================================================================
 * 8. Jitter Shield — remote presentation only
 * ====================================================================== */

typedef enum {
    NG_BRACKET_OK = 0,
    NG_BRACKET_NO_HISTORY,
    NG_BRACKET_INVALID_DELTA,
    NG_BRACKET_ENTITY_ABSENT,
    NG_BRACKET_IDENTITY_CHANGED,    /* model/skin/entity reuse               */
    NG_BRACKET_DISCONTINUITY,       /* teleport / respawn / huge jump        */
    NG_BRACKET_FUTURE               /* would extrapolate past newest state   */
} ng_bracket_verdict_t;

typedef struct {
    bool     valid;
    uint32_t generation;
    uint32_t time;
    int32_t  frame_number;
    int      entity_number;
    int      identity;              /* model/skin identity hash              */
    int      origin[3];
    int      angles[3];
    bool     teleport;              /* server marked a discontinuity          */
} ng_remote_state_t;

/* Pure admission rule.  `newest_time` is the newest accepted authoritative
 * time; a presentation time newer than it is always rejected. */
ng_bracket_verdict_t ng_jitter_bracket(const ng_remote_state_t *older,
                                       const ng_remote_state_t *newer,
                                       uint32_t generation,
                                       uint32_t presentation_time,
                                       uint32_t newest_time,
                                       int max_jump_units);

typedef struct {
    bool     have;
    int      current_ms;
    int      target_ms;
    uint32_t last_change;
    uint32_t flushes;
} ng_jitter_ctl_t;

void ng_jitter_reset(ng_jitter_ctl_t *j);
/* Auto controller: rise fast, decay slowly, at most one change per second,
 * clamped to [0, max_ms].  `variation_ms` is NG_NO_VALUE while collecting,
 * which yields 0 (normal lerp), never a guessed buffer. */
int ng_jitter_update(ng_jitter_ctl_t *j, uint32_t now, int variation_ms,
                     int max_ms, uint32_t valid_intervals);

/* ======================================================================
 * 9. Connection Guardian
 * ====================================================================== */

typedef enum {
    NG_GUARD_IDLE = 0,
    NG_GUARD_ARMED,
    NG_GUARD_WAITING,
    NG_GUARD_RECOVERING,
    NG_GUARD_STOPPED
} ng_guard_state_t;

typedef enum {
    NG_GUARD_OK = 0,
    NG_GUARD_REFUSE_DISABLED,
    NG_GUARD_REFUSE_NOT_CONNECTED,
    NG_GUARD_REFUSE_USER_ACTION,
    NG_GUARD_REFUSE_SERVER_REJECT,  /* kick / ban / password / full          */
    NG_GUARD_REFUSE_LOADING,
    NG_GUARD_REFUSE_DEMO,
    NG_GUARD_REFUSE_LOCAL_STALL,
    NG_GUARD_REFUSE_TRANSIENT,      /* ordinary jitter / short loss burst    */
    NG_GUARD_REFUSE_LAB,
    NG_GUARD_REFUSE_SCAN,
    NG_GUARD_REFUSE_ATTEMPTS,
    NG_GUARD_REFUSE_STOPPED
} ng_guard_verdict_t;

typedef struct {
    ng_guard_state_t state;
    uint32_t generation;
    uint32_t endpoint_hash;
    uint32_t attempts;
    uint32_t next_attempt_at;
    uint32_t backoff_ms;
    uint32_t incident_began;
    bool     permanently_stopped;   /* explicit rejection latches            */
    ng_guard_verdict_t last_verdict;
} ng_guardian_t;

typedef struct {
    uint32_t now;
    uint32_t generation;
    uint32_t endpoint_hash;
    bool     enabled;
    bool     connected;
    bool     event_loop_healthy;
    uint32_t silence_ms;            /* since the newest authoritative packet */
    uint32_t configured_threshold;  /* 0 = derive                            */
    int      cadence_ms;            /* derived server cadence                */
    int      rtt_ms;
    bool     user_action;
    bool     server_reject;
    bool     loading;
    bool     demo;
    bool     local_stall;
    bool     lab_armed;
    bool     autoport_scanning;
    uint32_t max_attempts;
    uint32_t initial_backoff_ms;
} ng_guard_input_t;

void ng_guard_reset(ng_guardian_t *g);
uint32_t ng_guard_threshold_ms(const ng_guard_input_t *in);
/* Returns NG_GUARD_OK only when a recovery attempt is authorised right now. */
ng_guard_verdict_t ng_guard_tick(ng_guardian_t *g, const ng_guard_input_t *in);
void ng_guard_on_attempt(ng_guardian_t *g, const ng_guard_input_t *in);
void ng_guard_cancel(ng_guardian_t *g);
const char *ng_guard_verdict_name(ng_guard_verdict_t v);

/* ======================================================================
 * 10. Network Lab — deterministic synthetic impairment
 * ====================================================================== */

typedef enum {
    NG_LAB_OUTGOING = 0,
    NG_LAB_INCOMING = 1,
    NG_LAB_BOTH     = 2
} ng_lab_direction_t;

typedef enum {
    NG_LAB_DIST_UNIFORM = 0,
    NG_LAB_DIST_NORMAL,
    NG_LAB_DIST_LONGTAIL
} ng_lab_dist_t;

typedef enum {
    NG_LAB_LOSS_INDEPENDENT = 0,
    NG_LAB_LOSS_BURST
} ng_lab_loss_model_t;

typedef struct {
    ng_lab_direction_t direction;
    int  delay_ms;              /* 0..1000                                   */
    int  jitter_ms;             /* 0..500                                    */
    ng_lab_dist_t distribution;
    int  loss_pct;              /* 0..50                                     */
    ng_lab_loss_model_t loss_model;
    int  burst_mean;            /* 1..32                                     */
    int  reorder_pct;           /* 0..50                                     */
    int  reorder_window;        /* 2..8                                      */
    int  bandwidth_kbps;        /* 0 unlimited, else 8..100000               */
    uint32_t seed;
} ng_lab_config_t;

void ng_lab_config_normalize(ng_lab_config_t *c);

/* Module-private deterministic RNG.  It can never touch the game RNG. */
typedef struct { uint32_t s; } ng_rng_t;
void     ng_rng_seed(ng_rng_t *r, uint32_t seed);
uint32_t ng_rng_next(ng_rng_t *r);
uint32_t ng_rng_below(ng_rng_t *r, uint32_t bound);

typedef struct {
    bool     drop;
    uint32_t delay_ms;
    bool     reorder;           /* hold back behind the next packet          */
    uint32_t reorder_skip;      /* how many LATER packets overtake it (C6)   */
} ng_lab_decision_t;

typedef struct {
    ng_rng_t rng;
    bool     in_loss_burst;
    uint32_t burst_remaining;
    uint32_t reorder_hold;
    uint32_t pace_next_free;    /* bandwidth pacing cursor                   */
    uint64_t decided;
    uint64_t dropped;
    uint64_t delayed;
    uint64_t reordered;
} ng_lab_model_t;

void ng_lab_model_reset(ng_lab_model_t *m, uint32_t seed);
/* One deterministic decision for one datagram of `len` bytes at time `now`. */
ng_lab_decision_t ng_lab_decide(ng_lab_model_t *m, const ng_lab_config_t *c,
                                uint32_t now, uint32_t len);

/* ---- bounded queue (caller-owned storage, exactly like Ping adaptation) -- */

#define NG_LAB_ADDR_BLOB 32

/* One queued datagram.  Corrective C6: the entry preserves the IMMUTABLE
 * original identity — socket, engine address (opaque blob), duplicate
 * index/count and fragment flag — so replay can never substitute the
 * current socket/address/dup/fragment state.  `release_rank` implements
 * REAL bounded reorder: the pump releases due entries in rank order, so a
 * reordered packet is genuinely overtaken instead of merely delayed. */
typedef struct {
    uint32_t generation;
    uint32_t sequence;
    uint32_t enqueued_at;
    uint32_t deadline;
    uint32_t offset;
    uint32_t len;
    uint32_t alloc;
    uint64_t serial;
    uint64_t release_rank;
    bool     incoming;
    bool     released;          /* emitted/discarded; awaiting compaction    */
    uint32_t addr_hash;         /* exact endpoint identity of the datagram   */
    int      sock;
    uint8_t  addr_blob[NG_LAB_ADDR_BLOB];
    uint8_t  addr_len;
    uint8_t  dup_index;
    uint8_t  dup_count;
    bool     fragment;
} ng_lab_entry_t;

/* The immutable metadata captured at enqueue time (engine-opaque). */
typedef struct {
    int         sock;
    const void *addr;
    uint32_t    addr_len;
    uint8_t     dup_index;
    uint8_t     dup_count;
    bool        fragment;
} ng_lab_meta_t;

typedef void (*ng_lab_emit_fn)(const ng_lab_entry_t *e, const void *data,
                               void *user);

typedef struct {
    ng_lab_entry_t *entries;
    unsigned char  *bytes;
    uint32_t head, count;
    uint32_t byte_tail, byte_used;
    uint64_t enqueue_serial;
    uint64_t release_serial;
    uint64_t total_enqueued;
    uint64_t total_released;
    uint64_t total_dropped;     /* intentional synthetic loss                */
    uint32_t overflow_count;
    bool     failed_open;       /* latched; Lab stops on overflow            */
    uint32_t peak_count;
    uint32_t peak_bytes;
    /* corrective C6 accounting (TZ 5.1) — the four identities:
     *   seen == direct_normal + total_enqueued + total_dropped + overflow_trigger
     *   overflow_trigger == overflow_released                (live generation)
     *   total_enqueued == total_released + live_count + old_gen_discard
     *   delivered == direct_normal + total_released + overflow_released     */
    uint64_t seen;
    uint64_t direct_normal;
    uint64_t overflow_trigger;
    uint64_t overflow_released;
    uint64_t old_gen_discard;
    uint32_t live_count;        /* unreleased entries still owed delivery    */
} ng_lab_queue_t;

void ng_lab_queue_init(ng_lab_queue_t *q, ng_lab_entry_t *entries,
                       unsigned char *bytes);
void ng_lab_queue_clear(ng_lab_queue_t *q);
bool ng_lab_queue_enqueue(ng_lab_queue_t *q, uint32_t now, uint32_t delay_ms,
                          uint64_t release_rank_skip,
                          const ng_lab_meta_t *meta,
                          uint32_t generation, uint32_t sequence,
                          bool incoming, uint32_t addr_hash,
                          const void *data, uint32_t len);
void ng_lab_queue_pump(ng_lab_queue_t *q, uint32_t now, ng_lab_emit_fn emit,
                       void *user);
void ng_lab_queue_flush_all(ng_lab_queue_t *q, ng_lab_emit_fn emit, void *user);
uint32_t ng_lab_queue_drop_generation(ng_lab_queue_t *q, uint32_t live);
uint32_t ng_lab_queue_next_due_in(const ng_lab_queue_t *q, uint32_t now);

/* ======================================================================
 * 11. Presentation snapshot — the ONLY thing the HUD/overlay read
 * ====================================================================== */

typedef enum {
    NG_NODE_LINK = 0,
    NG_NODE_OBSERVE,
    NG_NODE_DIAGNOSE,
    NG_NODE_PLAN,
    NG_NODE_APPLY,
    NG_NODE_VERIFY,
    NG_NODE_GUARD,
    NG_NODE_COUNT
} ng_node_t;

typedef enum {
    NG_NODE_IDLE = 0,           /* dim outline + neutral glyph               */
    NG_NODE_WORKING,            /* cyan pulse + activity glyph               */
    NG_NODE_HEALTHY,            /* green + check                             */
    NG_NODE_WARN,               /* amber + warning                           */
    NG_NODE_CRITICAL            /* red + cross/rollback                      */
} ng_node_state_t;

typedef struct {
    ng_node_state_t state;
    bool     has_progress;      /* only for a real bounded denominator       */
    int      progress_permille;
    bool     synthetic;
    uint32_t changed_at;
} ng_node_view_t;

typedef struct {
    uint32_t generation;
    uint32_t publish_serial;
    uint32_t published_at;
    int      mode;
    ng_health_t health;
    ng_confidence_t confidence;
    bool     synthetic;
    ng_node_view_t node[NG_NODE_COUNT];
} ng_presentation_t;

/* Presentation-only auto-hide state for the Network God HUD.  The caller
 * supplies already-resolved facts; this module owns every time/transition
 * rule so explicit connection/rebaseline triggers, quiet background
 * remeasurement and newly detected trouble cannot drift into separate UI
 * heuristics. */
typedef struct {
    bool     initialized;
    bool     enabled_last;
    bool     healthy_latched;
    bool     hidden;
    uint32_t healthy_since;
    uint32_t reveal_serial;
} ng_hud_visibility_t;

typedef struct {
    uint32_t now;
    uint32_t timeout_ms;
    uint32_t reveal_serial;
    bool     auto_hide;
    bool     checks_complete;
    bool     problem;
    bool     force_visible;
} ng_hud_visibility_input_t;

void ng_hud_visibility_reset(ng_hud_visibility_t *state);
bool ng_hud_visibility_tick(ng_hud_visibility_t *state,
                            const ng_hud_visibility_input_t *in);

void ng_presentation_reset(ng_presentation_t *p);
/* Build the node states from the authorities.  Pure: identical inputs give
 * identical output except for `published_at`/`publish_serial`. */
void ng_presentation_build(ng_presentation_t *p, uint32_t now,
                           uint32_t generation, int mode,
                           bool connected, bool baseline_ready,
                           uint32_t baseline_progress_permille,
                           const ng_doctor_t *doctor,
                           const ng_plan_t *plan,
                           const ng_governor_t *gov,
                           const ng_guardian_t *guard,
                           bool lab_armed,
                           uint32_t settle_permille,
                           uint32_t verify_permille,
                           uint32_t guard_permille);
const char *ng_node_name(ng_node_t n);
const char *ng_node_glyph(ng_node_state_t s);

/* ======================================================================
 * 12. Sustained host-traffic evaluator
 * ====================================================================== */

typedef enum {
    NG_TRAFFIC_OFF = 0,
    NG_TRAFFIC_LEARNING,
    NG_TRAFFIC_QUIET,
    NG_TRAFFIC_RX,
    NG_TRAFFIC_TX,
    NG_TRAFFIC_BOTH
} ng_traffic_state_t;

/* Presentation severity is deliberately separate from the sustained traffic
 * state above.  Crossing a threshold is immediately visible as HIGH, while
 * CRITICAL is reserved for pressure that survived the sustain window. */
typedef enum {
    NG_TRAFFIC_LOAD_UNKNOWN = 0,
    NG_TRAFFIC_LOAD_GREEN,
    NG_TRAFFIC_LOAD_YELLOW,
    NG_TRAFFIC_LOAD_ORANGE,
    NG_TRAFFIC_LOAD_RED
} ng_traffic_load_t;

#define NG_HOST_SOURCE_STEAM          (1u << 0)
#define NG_HOST_SOURCE_TORRENT        (1u << 1)
#define NG_HOST_SOURCE_WINDOWS_UPDATE (1u << 2)

typedef enum {
    NG_HOST_SCAN_DISABLED = 0,
    NG_HOST_SCAN_IDLE,
    NG_HOST_SCAN_PENDING,
    NG_HOST_SCAN_MATCH,
    NG_HOST_SCAN_NO_MATCH,
    NG_HOST_SCAN_UNAVAILABLE,
    NG_HOST_SCAN_ACCESS_DENIED,
    NG_HOST_SCAN_ERROR
} ng_host_scan_status_t;

const char *ng_host_scan_status_name(ng_host_scan_status_t status);

typedef enum {
    NG_TRAFFIC_IMPACT_UNKNOWN = 0,
    NG_TRAFFIC_IMPACT_NONE,
    NG_TRAFFIC_IMPACT_POSSIBLE,
    NG_TRAFFIC_IMPACT_CORRELATED
} ng_traffic_impact_t;

typedef struct {
    bool have_rtt;
    bool have_jitter;
    bool have_loss;
    int  rtt_median_ms;
    int  jitter_ms;
    int  loss_permille;
} ng_traffic_game_metrics_t;

bool NG_TrafficMetricsDegraded(const ng_traffic_game_metrics_t *before,
                               const ng_traffic_game_metrics_t *during);
bool NG_TrafficMetricsImproved(const ng_traffic_game_metrics_t *before,
                               const ng_traffic_game_metrics_t *after);
const char *ng_traffic_impact_name(ng_traffic_impact_t impact);

#define NG_TRAFFIC_EPISODE_RING 8u

typedef struct {
    bool     valid;
    bool     active;
    uint32_t began_at;
    uint32_t ended_at;
    uint32_t peak_rx_bytes_per_sec;
    uint32_t peak_tx_bytes_per_sec;
    uint32_t source_mask;
    uint32_t evidence_samples;
    uint32_t degraded_samples;
    ng_traffic_impact_t impact;
} ng_traffic_episode_t;

typedef enum {
    NG_TRAFFIC_CHECK_IDLE = 0,
    NG_TRAFFIC_CHECK_RUNNING,
    NG_TRAFFIC_CHECK_IMPROVED,
    NG_TRAFFIC_CHECK_NO_CHANGE,
    NG_TRAFFIC_CHECK_INSUFFICIENT
} ng_traffic_check_state_t;

const char *ng_traffic_check_state_name(ng_traffic_check_state_t state);

/* Host-worker results are scoped to one connection generation.  The gate is
 * pure so stale-result rejection is covered by executable regression tests. */
bool NG_HostResultGenerationValid(uint32_t current_generation,
                                  uint32_t result_generation);

typedef struct {
    bool     rx_active, tx_active;
    bool     rx_high_started, tx_high_started;
    bool     rx_low_started, tx_low_started;
    uint32_t rx_high_since, tx_high_since;
    uint32_t rx_low_since, tx_low_since;
    uint32_t samples;
    ng_traffic_state_t state;
} ng_traffic_eval_t;

typedef struct {
    uint32_t now;
    bool     enabled;
    bool     have_sample;
    uint32_t rx_bytes_per_sec;
    uint32_t tx_bytes_per_sec;
    uint32_t rx_threshold;
    uint32_t tx_threshold;
    uint32_t sustain_ms;
    uint32_t clear_ms;
} ng_traffic_input_t;

void ng_traffic_eval_reset(ng_traffic_eval_t *e);
ng_traffic_state_t ng_traffic_eval_tick(ng_traffic_eval_t *e,
                                        const ng_traffic_input_t *in);
const char *ng_traffic_state_name(ng_traffic_state_t s);
ng_traffic_load_t NG_TrafficLoadClassify(const ng_traffic_eval_t *e,
                                         const ng_traffic_input_t *in);
const char *ng_traffic_load_name(ng_traffic_load_t load);

/* A virtual game route (VPN/tunnel/loopback) is not necessarily the carrier
 * of other host traffic.  The OS adapter owns raw facts; this pure selector
 * chooses and aggregates only operational hardware carriers. */
typedef struct {
    uint64_t luid;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_delta;             /* current completed sampling interval    */
    uint64_t tx_delta;
    int      link_mbps;
    bool     up;
    bool     hardware;
    bool     loopback_or_tunnel;
    bool     filter_or_endpoint;
    bool     internet_eligible;     /* game/default route or physical underlay */
    bool     have_delta;
    bool     wireless;
} ng_host_iface_fact_t;

typedef struct {
    bool     found;
    bool     contains_game_route;
    bool     primary_wireless;
    uint32_t interface_count;
    uint64_t signature;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t primary_luid;
    int      primary_link_mbps;
} ng_host_carrier_result_t;

void NG_HostCarrierSelect(const ng_host_iface_fact_t *iface, size_t count,
                          uint64_t game_route_luid,
                          ng_host_carrier_result_t *out);

/* ======================================================================
 * 13. Small shared helpers (exposed for the test binary)
 * ====================================================================== */

int      ng_clamp_int(int v, int lo, int hi);
int      ng_median_int(const int *values, int count);
int      ng_percentile_int(const int *values, int count, int pct);
uint32_t ng_hash_bytes(const void *data, size_t len);
/* Saturating add, so no counter in the snapshot can wrap into a lie. */
uint64_t ng_sat_add_u64(uint64_t a, uint64_t b);

#endif /* Q2PROX_NETWORK_GOD_CORE_H */
