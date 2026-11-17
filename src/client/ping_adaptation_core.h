/*
 * ping_adaptation_core.h — Q2PRO-X 1.5 Ping adaptation, pure logic layer.
 *
 * This header and its translation unit are deliberately ENGINE-FREE: they
 * include nothing from the client, the renderer, cvars, netchan or the
 * platform layer.  Everything here is a pure function of its arguments plus
 * an explicitly supplied monotonic millisecond clock.
 *
 * That is what makes TZ section 18 testable for real: `tools/ping_adapt_core_test.c`
 * compiles THIS file directly and drives the same code the client runs, with an
 * injected clock and an injected datagram sink.  No private array is patched
 * and no behaviour is re-implemented for the test.
 *
 * Four independent pieces live here:
 *
 *   1. pa_compute()        — the absolute-target calculator (Manual / Range /
 *                            Players).  Never additive.
 *   2. pa_rtt_*            — the raw (artificial-delay-free) RTT filter:
 *                            fixed-window median followed by a modest EWMA.
 *   3. pa_queue_*          — the lossless FIFO datagram scheduler.  Byte
 *                            preserving, order preserving, never drops.
 *   4. pa_ffa_*            — the exact OpenFFA `players` response grammar.
 *
 * The client wrapper (`ping_adaptation.c`) owns cvars, netchan installation,
 * probes and diagnostics; it never re-derives any invariant implemented here.
 */

#ifndef Q2PROX_PING_ADAPTATION_CORE_H
#define Q2PROX_PING_ADAPTATION_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ======================================================================
 * Shared limits
 * ====================================================================== */

/* TZ section 8: minimum safety capacity.  These are internal safety
 * constants, never user quality settings. */
#define PA_QUEUE_MAX_DATAGRAMS  2048
#define PA_QUEUE_MAX_BYTES      (4u * 1024u * 1024u)

/* Matches the engine's MAX_PACKETLEN.  Asserted against it in the client
 * wrapper so the two can never silently drift apart. */
#define PA_MAX_DATAGRAM         4096

#define PA_MAX_TARGET_MS        1000
#define PA_NAME_SIZE            32

/* ======================================================================
 * 1. Absolute-target calculator
 * ====================================================================== */

typedef enum {
    PA_MODE_OFF     = 0,
    PA_MODE_MANUAL  = 1,
    PA_MODE_AUTO    = 2
} pa_mode_t;

typedef enum {
    PA_SRC_RANGE    = 0,
    PA_SRC_PLAYERS  = 1
} pa_auto_source_t;

typedef enum {
    PA_STATUS_OFF = 0,
    PA_STATUS_ACTIVE,               /* delay > 0 is being injected            */
    PA_STATUS_BASELINE_LIMITED,     /* real RTT already >= the wanted target  */
    PA_STATUS_WAITING,              /* not enough raw samples / no fresh peer */
    PA_STATUS_INACTIVE,             /* Players: minimum difference not met    */
    PA_STATUS_UNSUPPORTED,          /* Players: no exact roster adapter       */
    PA_STATUS_SUSPENDED,            /* autoport live scan owns the link       */
    PA_STATUS_FAIL_OPEN             /* capacity fault, direct until rearmed   */
} pa_status_t;

typedef struct {
    pa_mode_t        mode;
    pa_auto_source_t source;
    int manual_ms;              /* 0..1000                                   */
    int range_min_ms;           /* 0..1000                                   */
    int range_max_ms;           /* 0..1000                                   */
    int offset_ms;              /* -200..200, signed Players offset          */
    int min_difference_ms;      /* 0..500                                    */
    int max_ms;                 /* 1..1000, automatic-only hard cap          */
} pa_config_t;

typedef struct {
    bool real_ready;            /* raw filter has enough valid samples       */
    int  real_rtt_ms;           /* R — never contains our artificial delay   */
    bool roster_supported;      /* an exact roster adapter owns this mod     */
    bool cohort_ready;          /* exact, fresh, non-empty opposing cohort   */
    int  peer_ping_ms;          /* P — mean of the reference cohort          */
    bool suspended;             /* NetAutoPort mode-2 scan in progress       */
    bool fail_open;             /* queue capacity fault latched              */
} pa_inputs_t;

typedef struct {
    pa_status_t status;
    int  target_ms;             /* T, or -1 when no target applies           */
    int  delay_ms;              /* D = max(0, T - R)                         */
    bool capped;                /* the automatic cap changed the target      */
} pa_result_t;

/* Range keeps ONE target for the whole adaptation episode.  Rerolling per
 * packet, per frame or per evaluation is a defect, so the chosen value and
 * the exact configuration it was chosen under are carried here. */
typedef struct {
    bool     chosen;
    int      target_ms;
    int      for_min;
    int      for_max;
    int      for_cap;
    uint32_t rng;               /* module-private RNG; never the game RNG    */
} pa_range_episode_t;

/* Clamp every field into its documented domain and normalize a reversed
 * [min,max] pair deterministically (swap, never negative/undefined). */
void pa_config_normalize(pa_config_t *cfg);

/* Start a new Range episode.  Called on a new connection, a range change or
 * a bypass -> active transition; never on an ordinary evaluation. */
void pa_range_episode_reset(pa_range_episode_t *ep, uint32_t seed);

/* The one and only place a target and an injected delay are decided. */
pa_result_t pa_compute(const pa_config_t *cfg, const pa_inputs_t *in,
                       pa_range_episode_t *ep);

/* Stable label used by the LagHax row and by ping_adapt_info. */
const char *pa_status_name(pa_status_t s);

/* Compact LagHax mode label: off / manual / auto-range / auto-players / auto-wait. */
const char *pa_compact_mode_label(const pa_config_t *cfg, pa_status_t status);

/* Short, human, TRUTHFUL phrase for the current effective state, for the HUD.
 *
 * This exists because the mode label alone reads as "adaptation is working"
 * even when nothing is being injected: on a 300 ms server with a 15 ms target
 * the honest answer is that the link is already slower than the target and the
 * real ping is all you get.  Returns NULL while genuinely active, so the
 * caller can print the concrete target instead. */
const char *pa_status_short(pa_status_t status);

/* ======================================================================
 * 2. Raw RTT filter
 * ====================================================================== */

#define PA_RTT_WINDOW       7
#define PA_RTT_MIN_SAMPLES  4

typedef struct {
    int      window[PA_RTT_WINDOW];
    int      filled;            /* valid entries in window, saturates        */
    int      head;
    uint32_t accepted;          /* total accepted samples this episode       */
    bool     have_ewma;
    float    ewma;
} pa_rtt_filter_t;

void pa_rtt_reset(pa_rtt_filter_t *f);
/* Rejects negative and absurd samples; caller must already have rejected
 * sequences with no valid wire timestamp. */
void pa_rtt_add(pa_rtt_filter_t *f, int sample_ms);
bool pa_rtt_ready(const pa_rtt_filter_t *f);
int  pa_rtt_value(const pa_rtt_filter_t *f);

/* ---- the two-clock contract, in one place -------------------------
 *
 * A history slot carries the LOGICAL send time (when the datagram entered
 * the outgoing path) and, when it actually reached the socket, the WIRE send
 * time.  Both RTTs are derived here so the client and the tests can never
 * compute them differently:
 *
 *      effective RTT = ack - logical send   (what LagHax and prediction see)
 *      real RTT      = ack - wire send      (what the controller sees)
 *
 * pa_rtt_sample_real() returns false for anything the controller must not
 * consume: a slot that never reached the wire (cl_fuzzhack skipped it, or the
 * 128-entry history wrapped), or timestamps that are not comparable. */
bool pa_rtt_sample_real(bool wire_valid, unsigned wire_sent, unsigned acked_at,
                        int *out_ms);
bool pa_rtt_sample_effective(unsigned logical_sent, unsigned acked_at,
                             int *out_ms);

/* ======================================================================
 * 3. Lossless FIFO datagram scheduler
 * ====================================================================== */

typedef struct {
    unsigned seq;               /* netchan outgoing sequence                 */
    int      dup_index;         /* 0-based duplicate ordinal                 */
    int      dup_count;
    bool     fragment;
    unsigned generation;        /* connection generation at enqueue time     */
    unsigned enqueued_at;
    unsigned deadline;
    unsigned offset;            /* into the byte ring                        */
    unsigned len;
    unsigned alloc;             /* len plus any end-of-ring padding          */
    uint64_t serial;            /* strictly increasing; proves FIFO release  */
} pa_qentry_t;

/* Emission sink.  Returns nothing: an actual socket failure stays the
 * engine's existing visible network result and is never relabelled as an
 * intentional drop by this subsystem. */
typedef void (*pa_emit_fn)(const pa_qentry_t *e, const void *data, void *user);

typedef struct {
    pa_qentry_t   *entries;     /* PA_QUEUE_MAX_DATAGRAMS elements           */
    unsigned char *bytes;       /* PA_QUEUE_MAX_BYTES                        */

    unsigned head, count;
    unsigned byte_tail, byte_used;

    unsigned last_deadline;
    bool     last_deadline_valid;

    /* Diagnostics.  All are plain counters; none of them costs anything
     * when the subsystem is off because the queue does not exist then. */
    uint64_t total_enqueued;
    uint64_t total_released;
    uint64_t enqueue_serial;
    uint64_t release_serial;    /* next serial expected on release           */
    unsigned fail_open_count;
    unsigned introduced_drops;      /* contractually always 0                */
    unsigned introduced_reorders;   /* contractually always 0                */
    unsigned peak_count;
    unsigned peak_bytes;
} pa_queue_t;

/* `entries` and `bytes` are caller-owned storage of exactly the sizes above. */
void pa_queue_init(pa_queue_t *q, pa_qentry_t *entries, unsigned char *bytes);
void pa_queue_clear(pa_queue_t *q);

/* Copy one datagram in.  `delay_ms` is the CURRENT injected delay; the
 * effective deadline is never earlier than the previous queued deadline, so
 * a target decrease can never let a newer datagram overtake a backlog.
 *
 * Returns true when the datagram was accepted for ordered emission.
 * Returns false ONLY on a capacity fault — and in that case the caller must
 * send this datagram directly, which pa_queue_flush_all() has already made
 * safe by emitting the whole backlog in order first. */
bool pa_queue_enqueue(pa_queue_t *q, unsigned now, unsigned delay_ms,
                      unsigned seq, int dup_index, int dup_count,
                      bool fragment, unsigned generation,
                      const void *data, unsigned len);

/* Emit everything whose deadline has arrived, in FIFO order. */
void pa_queue_pump(pa_queue_t *q, unsigned now, pa_emit_fn emit, void *user);

/* Emit the entire backlog immediately, in FIFO order.  Used when adaptation
 * is disabled, on a manual reset, on disconnect and on a capacity fault. */
void pa_queue_flush_all(pa_queue_t *q, pa_emit_fn emit, void *user);

/* Destroy entries belonging to a dead connection generation WITHOUT emitting
 * them.  This is the only path that discards bytes and it exists exactly
 * because sending a stale-generation packet to a new remote endpoint is
 * forbidden; it is not counted as an introduced drop. */
unsigned pa_queue_drop_generation(pa_queue_t *q, unsigned live_generation);

/* Milliseconds until the next deadline, or UINT_MAX-equivalent sentinel. */
#define PA_NO_DEADLINE  0xFFFFFFFFu
unsigned pa_queue_next_due_in(const pa_queue_t *q, unsigned now);

unsigned pa_queue_oldest_age(const pa_queue_t *q, unsigned now);
unsigned pa_queue_bytes(const pa_queue_t *q);

/* ======================================================================
 * 4. OpenFFA `players` response grammar
 * ====================================================================== */

typedef enum {
    PA_FFA_LINE_OTHER = 0,      /* not ours — must stay visible to the user  */
    PA_FFA_LINE_HEADER,         /* "id score ping time name ... idle ..."     */
    PA_FFA_LINE_SEPARATOR,      /* "-- ----- ---- ---- --------------- ----" */
    PA_FFA_LINE_ROW             /* one exact player row                      */
} pa_ffa_line_t;

typedef struct {
    int  slot;
    int  ping;
    bool spectator;
    char name[PA_NAME_SIZE];
} pa_ffa_row_t;

/* Classify exactly one line of an OpenFFA `players` reply.
 *
 * `has_address` is an in/out flag: the header sets it (admin replies carry a
 * trailing address column), and rows consume it so the trailing token count
 * is deterministic.  Anything that is not an exact match returns
 * PA_FFA_LINE_OTHER, which the caller must leave visible. */
pa_ffa_line_t pa_ffa_classify_line(const char *line, bool *has_address,
                                   pa_ffa_row_t *out_row);

/* Exact OpenFFA role-transition broadcasts.  Returns true and fills `name`
 * when the line is one of them; `entered` distinguishes the two. */
bool pa_ffa_parse_role_broadcast(const char *line, char *name, size_t name_size,
                                 bool *entered);

/* ======================================================================
 * 5. OpenTDM spectator-string grammar
 *
 * OpenTDM publishes CS_TDM_SPECTATOR_STRINGS + slot as:
 *
 *      "name (team)"   an active TEAM_A / TEAM_B player
 *      "name"          a spectator
 *
 * The configstring INDEX arithmetic stays in opentdm_team_hud.c, which is the
 * single owner of OpenTDM's magic indices in this client.  Only the string
 * grammar lives here, so both that module and the tests decode it with the
 * same code.
 * ====================================================================== */

/* Extracts the team label.  Returns false for a spectator (no parenthesised
 * suffix), an empty string or an unusable label. */
bool pa_tdm_parse_team_label(const char *cs, char *out, size_t out_size);

/* Extracts the player name, with any " (team)" suffix removed.  Works for
 * both team players and spectators. */
bool pa_tdm_parse_player_name(const char *cs, char *out, size_t out_size);

/* Resolves one OpenTDM slot to the current authoritative team name.
 * Teamplay publishes "name (team)" while real and pseudo 1v1 publish a bare
 * player name and expose the two duelists through the team-name configstrings.
 * Returns false for spectators, stale/ambiguous data and identity mismatches. */
bool pa_tdm_resolve_team(const char *published, const char *slot_name,
                         const char *team_a_name, const char *team_b_name,
                         char *out, size_t out_size);

/* ======================================================================
 * Small shared helpers (exposed for the test binary)
 * ====================================================================== */

int pa_clamp_int(int v, int lo, int hi);

/* Arithmetic mean with round-half-away-from-zero, for the peer cohort. */
int pa_mean_int(const int *values, int count);

/* ======================================================================
 * 6. Reference-cohort decision
 *
 * The roster ADAPTERS decide who is an opposing active player; this decides
 * whether what they produced is good enough to adapt to.  It lives here so
 * the fail-closed rule has exactly one owner and can be tested exhaustively:
 * an approximate mean built from a stale or incomplete cohort is a product
 * bug, not a graceful degradation.
 * ====================================================================== */

typedef struct {
    bool     opposing;      /* eligible member of the reference cohort      */
    int      ping_ms;       /* per-peer median, or -1 when never sampled    */
    unsigned age_ms;        /* age of that peer's newest ping sample        */
} pa_cohort_peer_t;

/* Returns true only for a complete, fresh, non-empty cohort.  On false the
 * caller must inject zero delay rather than guess.
 *
 * `out_mean` / `out_count` are always written (0 on failure) so a caller can
 * report what it saw without keeping a second copy of the rule. */
bool pa_cohort_reference(const pa_cohort_peer_t *peers, int count,
                         unsigned max_age_ms, int *out_mean, int *out_count);

/* Median of an unsorted small array (does not modify the input). */
int pa_median_int(const int *values, int count);

#endif /* Q2PROX_PING_ADAPTATION_CORE_H */
