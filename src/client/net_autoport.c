/*
 * Q2PRO-X net_clientport auto-probe — dual-mode.
 *
 * Two clearly different algorithms, matching the two things a player
 * actually wants:
 *
 *   0 = off
 *
 *   1 = pre-connect challenge-RTT probe.
 *       Before the real connect, open a bounded set of independent
 *       UDP sockets (ephemeral + explicit spread-out random high
 *       ports) and fire `getchallenge` probes in parallel. Score
 *       each by reply round-trip time. Apply the winner via
 *       `Cvar_Set("net_clientport", ...)` and enter the normal
 *       connect. Honest limitation: this measures *challenge RTT*,
 *       which is related to but NOT the same as gameplay ping.
 *       Logs are labelled "challenge RTT" to keep the user from
 *       misreading them as in-match ping.
 *
 *   2 = XQ3E-like live-session scan.
 *       A Q2PRO-X adaptation of XQ3E's `x_net_port_renew`
 *       (`O:\Claude2\XQ3E-engine-master\engine-master\code\client\
 *        x_net.c`). Connect normally first. Once the session is
 *       established (`ca_active`), iterate through a fixed
 *       `NAP_M2_XQ3E_PORTS = 20` candidate source ports exactly
 *       like XQ3E's `X_MAX_NET_PORTS`: slot 0 = current live port,
 *       slots 1..19 = `Q_rand_uniform(320)*Q_rand_uniform(100) + 10000`
 *       (the same formula XQ3E uses). For each slot, switch
 *       NS_CLIENT, drop the first `NAP_M2_SKIP_SAMPLES = 5`
 *       arriving server frames (XQ3E `skipSnaps`), then score the
 *       next `NAP_M2_SAMPLE_COUNT = 16` ping samples (XQ3E
 *       `X_NET_PORT_ATTEMPTS`) using the closest Q2 analog of
 *       XQ3E's `snapshot->ping` — the per-accepted-server-frame
 *       RTT (`h->rcvd - h->sent` for the cmd slot
 *       `SCR_LagSample` stamped this frame, one sample per new
 *       `cl.frame.number`). On `NAP_M2_STALL_MS = 2000` of
 *       no-progress, the current slot's port is **replaced** with a
 *       fresh random XQ3E port and retried — same as XQ3E's
 *       `X_Net_CheckScanPortTimeout`. After all 20 slots settle,
 *       the lowest-average port wins.
 *
 *       This is deliberately intrusive: the live gameplay socket
 *       gets rebound repeatedly and the user WILL notice jitter
 *       until the scan finishes. Off by default. `_ports` and
 *       `_time` do NOT shape mode-2 breadth — mode 2 always tries
 *       all 20 XQ3E slots. `_time` is retained as an overall
 *       safety watchdog that aborts the scan if it runs too long
 *       and applies the best-scored port so far.
 *
 * Primitives reused:
 *
 *   - net_clientport cvar                          (set to apply port)
 *   - NET_Config(NET_NONE) + NET_Config(NET_CLIENT) (rebind NS_CLIENT)
 *   - NET_Probe_{Open,Close,Send,Recv}              (mode 1 only)
 *   - cl.frame.number                               (mode 2 snapshot tick)
 *   - cl.history[] + cls.netchan.incoming_acknowledged
 *                                                    (mode 2 RTT sample)
 *
 * Public cvars:
 *
 *   cl_net_clientport_autoprobe          0/1/2, off by default
 *   cl_net_clientport_autoprobe_time     overall safety watchdog, seconds
 *   cl_net_clientport_autoprobe_ports    mode-1 candidate count (2..60)
 *   cl_net_clientport_autoprobe_indicator on-screen mode-2 scan banner
 *   cl_net_clientport_autoprobe_verbose  default-silent console gate
 *   cl_net_clientport_autoprobe_settle_ms optional pre-scan grace (mode 2),
 *                                         default 0 = XQ3E-exact start
 *
 * `connect_autoport <server>` forces mode 1 for a single connect
 * attempt regardless of the cvar.
 */

#include "client.h"
#include "arena_hud.h"
#include "net_autoport.h"
#include "network_god.h"
#include "server_timing.h"
#include "common/net/chan.h"
#include "interface_font.h"

/* ------------------------------------------------------------------ */
/* Public cvars                                                        */
/* ------------------------------------------------------------------ */

cvar_t *cl_net_clientport_autoprobe;
cvar_t *cl_net_clientport_autoprobe_time;
cvar_t *cl_net_clientport_autoprobe_ports;
cvar_t *cl_net_clientport_autoprobe_indicator;
cvar_t *cl_net_clientport_autoprobe_verbose;
cvar_t *cl_net_clientport_autoprobe_settle_ms;

/*
 * Console progress logging is gated by
 * `cl_net_clientport_autoprobe_verbose`, default 0. When off, mode 1
 * and mode 2 still run exactly the same — they just don't spam the
 * console with `autoport:` status lines. This matters because the
 * feature is mostly interesting to advanced users; default-silent
 * keeps the normal console clean while letting anyone who wants
 * diagnostics flip the cvar / menu toggle and see everything.
 *
 * One-sentence invariant: every `nap_log("autoport: ...")` in
 * this file goes through `nap_log` so nothing leaks through the
 * verbose gate.
 */
static void nap_log(const char *fmt, ...) q_printf(1, 2);
static void nap_log(const char *fmt, ...)
{
    if (!cl_net_clientport_autoprobe_verbose
        || cl_net_clientport_autoprobe_verbose->integer == 0)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    Q_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Com_Printf("%s", buf);
}

/* ------------------------------------------------------------------ */
/* Internal tuning                                                     */
/* ------------------------------------------------------------------ */

/*
 * Absolute maximum candidate count across both modes. The cvar is
 * clamped to this. Storage is sized to fit.
 *
 * Raised from 20 to 60 (final-stage TZ, 2026-04-20): mode 1 is fast
 * enough that the user can legitimately want a wider pre-connect
 * sweep. Mode 2 is still bounded by its own time budget so the
 * larger ceiling does not translate into a pathologically long
 * live scan — if the budget can't fit 60 candidates, the scan trims.
 */
#define NAP_ABS_MAX_CANDIDATES 60

#define NAP_EXPLICIT_LOW       10000
#define NAP_EXPLICIT_HIGH      30000
#define NAP_EXPLICIT_MIN_GAP   3000
#define NAP_EXPLICIT_RETRIES   6

#define NAP_MIN_BUDGET_MS      200
/*
 * Public wall-clock ceiling on cl_net_clientport_autoprobe_time.
 * 180 s keeps the same public upper range as before. Mode 1
 * (pre-connect challenge-RTT) finishes as soon as all probes reply
 * or time out individually, so the `_time` ceiling rarely bites
 * there — it's mostly a safety net. Mode 2 (XQ3E-like) now uses
 * this value as the overall safety watchdog that aborts the scan
 * with best-scored-so-far if something holds it up; it no longer
 * uses `_time` to plan or trim breadth (mode 2 always attempts the
 * full 20 XQ3E slots unless the watchdog fires).
 */
#define NAP_MAX_BUDGET_MS      180000

/* Mode 2 emits a "budget is likely too small" warning at auto-arm
 * time when `_time` is below this, because XQ3E-style scans of 20
 * slots with (5 skip + 16 samples) per slot at a typical ~100 ms
 * snapshot rate realistically want tens of seconds. The warning is
 * advisory only — we do not auto-clamp or auto-raise; the user
 * controls the cvar and sees the consequence honestly. */
#define NAP_M2_WATCHDOG_WARN_MS 30000

#define NAP_RECV_BUF_SZ        1400

/*
 * Mode 2 — Q2PRO-X adaptation of XQ3E's live-session port scanner.
 *
 * Reference: `O:\Claude2\XQ3E-engine-master\engine-master\code\
 * client\x_net.c` (`X_Net_RenewPortOnSnapshot`,
 * `X_Net_CheckScanPortTimeout`, `PortRenew`) and `x_local.h`
 * (`X_MAX_NET_PORTS`, `X_NET_PORT_ATTEMPTS`).
 *
 *   X_MAX_NET_PORTS     = 20     -> NAP_M2_XQ3E_PORTS
 *   X_NET_PORT_ATTEMPTS = 16     -> NAP_M2_SAMPLE_COUNT
 *   skipSnaps           = 5      -> NAP_M2_SKIP_SAMPLES
 *   scanTime + 2000     = 2000ms -> NAP_M2_STALL_MS
 *
 * Sampling surface: once per new `cl.frame.number` (the closest Q2
 * analog of XQ3E's per-snapshot hook), read the per-accepted-frame
 * RTT from `cl.history[cls.netchan.incoming_acknowledged & CMD_MASK]`
 * — the same cell `SCR_LagSample` stamps each accepted server frame
 * and the same cells `CL_MeasureStats` averages into
 * `cls.measure.ping`. The first `NAP_M2_SKIP_SAMPLES` frames after a
 * port switch are discarded as noise, the next `NAP_M2_SAMPLE_COUNT`
 * frames are averaged, then the scan moves on. No 1 Hz averaging,
 * no multi-ack fan-in — one sample per snapshot.
 *
 * Candidate policy (XQ3E-exact): slot 0 = current live NS_CLIENT
 * port, slots 1..19 = `Q_rand_uniform(320) * Q_rand_uniform(100)
 * + 10000` (same formula XQ3E draws from). The `_ports` cvar does
 * not apply to mode 2 — breadth is fixed at 20 slots.
 *
 * Stall policy (XQ3E-exact): if `NAP_M2_STALL_MS` pass with no new
 * snapshot sampled for the current slot, the slot's port is
 * *replaced* with a fresh XQ3E-formula draw, re-applied, and the
 * sample loop for that slot restarts — same as XQ3E's
 * `X_Net_CheckScanPortTimeout`. The scan does not silently skip to
 * the next slot on stall.
 *
 * Start timing (XQ3E-exact): on `ca_active` with mode 2 armed,
 * immediately generate the candidate list and apply slot 0 (= the
 * current port, so effectively a no-op), then rely on `skipSnaps`
 * to drop early noise. The optional
 * `cl_net_clientport_autoprobe_settle_ms` cvar inserts a Q2PRO-X
 * grace window before slot 0 applies (useful on slow-precaching
 * mods); default is 0 which matches XQ3E.
 *
 * Role of `_time`: overall safety watchdog. If the scan runs longer
 * than the configured budget, it is aborted and finalized with the
 * best-scored candidate so far. `_time` does NOT trim mode-2 breadth
 * up-front; mode 2 always tries to cover all 20 XQ3E slots unless
 * the watchdog fires.
 */
#define NAP_M2_XQ3E_PORTS         20    /* XQ3E X_MAX_NET_PORTS — fixed in mode 2 */
#define NAP_M2_SKIP_SAMPLES_10HZ  5     /* XQ3E skipSnaps */
#define NAP_M2_SAMPLE_COUNT_10HZ  16    /* XQ3E X_NET_PORT_ATTEMPTS */
/* Beta12.1: XQ3E counts snapshots at 10 Hz.  Keep the same observation
 * DURATION and evidence basis at the negotiated snapshot rate, so a 60 Hz
 * stream does not decide six times faster. */
#define NAP_M2_SKIP_SAMPLES       (NAP_M2_SKIP_SAMPLES_10HZ * CL_ServerTiming_Div())
#define NAP_M2_SAMPLE_COUNT       (NAP_M2_SAMPLE_COUNT_10HZ * CL_ServerTiming_Div())
#define NAP_M2_STALL_MS           2000  /* XQ3E timeout — replace current slot */

/* Hard per-slot ceiling as a second-layer safety valve: even if a
 * slot is producing frames but never enough non-skip samples (very
 * unusual), bound the time we can spend there. Not part of XQ3E;
 * kept as an additional Q2PRO-X guard that only fires when
 * NAP_M2_STALL_MS did not. Generous — ~(5 skip + 16 samples) * 100ms
 * snapshot period plus a large cushion. */
#define NAP_M2_PER_CAND_MAX_MS    15000

/* Default/range for the optional XQ3E-exact pre-scan grace cvar.
 * Default 0 = start immediately (XQ3E semantics). Users on
 * slow-precache mods can bump it without touching the scan budget. */
#define NAP_M2_SETTLE_MS_DEFAULT  0
#define NAP_M2_SETTLE_MS_MIN      0
#define NAP_M2_SETTLE_MS_MAX      10000

typedef enum {
    NAP_SRC_EPHEMERAL = 0,
    NAP_SRC_EXPLICIT,
} nap_port_src_t;

/* ------------------------------------------------------------------ */
/* Mode 1 — pre-connect challenge-RTT probe                           */
/* ------------------------------------------------------------------ */

typedef struct {
    qsocket_t      sock;       /* -1 if closed */
    int            port;
    nap_port_src_t src;
    unsigned       send_time;
    int            rtt_ms;
    bool           sent;
    bool           received;
} nap_probe_t;

/* ------------------------------------------------------------------ */
/* Mode 2 — XQ3E-exact live-session scan                              */
/* ------------------------------------------------------------------ */

typedef enum {
    NAP_M2_IDLE = 0,
    NAP_M2_SETTLE,       /* optional pre-scan grace (cvar-controlled, default skipped) */
    NAP_M2_SAMPLE,       /* applied candidate, dropping first NAP_M2_SKIP_SAMPLES
                            frames then averaging NAP_M2_SAMPLE_COUNT — XQ3E shape */
    NAP_M2_DONE,         /* one scan per session — don't run again */
} nap_m2_state_t;

typedef struct {
    int  port;
    int  ping_sum;
    int  ping_samples;
    int  avg_ping;       /* -1 if no samples taken */
    int  stall_replaces; /* number of XQ3E-style stall replacements used */
    bool attempted;
} nap_m2_cand_t;

/* ------------------------------------------------------------------ */
/* Top-level state                                                     */
/* ------------------------------------------------------------------ */

typedef enum {
    NAP_IDLE = 0,
    NAP_PRE_PROBING,
    NAP_PRE_APPLY,
    NAP_MODE2_ACTIVE,
} nap_state_t;

static struct {
    nap_state_t state;
    netadr_t    target;
    unsigned    started_realtime;
    unsigned    deadline_realtime;

    /* Mode 1 storage */
    nap_probe_t probes[NAP_ABS_MAX_CANDIDATES];
    int         probe_count;
    int         unique_ports;

    /* Mode 2 storage */
    nap_m2_state_t   m2_state;
    nap_m2_cand_t    m2_cands[NAP_M2_XQ3E_PORTS];
    int              m2_count;
    int              m2_cur;
    unsigned         m2_phase_start;      /* cls.realtime when current slot started */
    int              m2_last_frame_number; /* cl.frame.number — per-snapshot tick detector */
    int              m2_skipped;          /* XQ3E skipSnaps counter for the current slot */
    unsigned         m2_last_progress;    /* cls.realtime of last new snapshot — stall detection */

    /* saved net_clientport string — restored on failure */
    char        saved_netclientport[16];

    /* Q2PRO-X 1.5 Network God — the narrow immutable RESULT this module
     * publishes.  Before this existed the only public facts were "scanning"
     * and a percentage, so a consumer had to read private state or parse
     * console text; both are forbidden.  Written only where a run really
     * ends, so it always describes work that actually happened. */
    int         result_mode;        /* 0 none, 1 pre-connect, 2 live scan   */
    int         result_port;        /* -1 when no winner was applied        */
    int         result_rtt_ms;      /* -1 when unknown                      */
    char        result_reason[96];
} nap;

static void nap_publish_result(int mode, int port, int rtt_ms, const char *reason)
{
    nap.result_mode = mode;
    nap.result_port = port;
    nap.result_rtt_ms = rtt_ms;
    Q_strlcpy(nap.result_reason, reason ? reason : "", sizeof(nap.result_reason));
}

void NetAutoPort_GetResult(int *out_mode, int *out_port, int *out_rtt_ms,
                           char *out_reason, size_t reason_size)
{
    if (out_mode)    *out_mode = nap.result_mode;
    if (out_port)    *out_port = nap.result_port;
    if (out_rtt_ms)  *out_rtt_ms = nap.result_rtt_ms;
    if (out_reason && reason_size)
        Q_strlcpy(out_reason, nap.result_reason, reason_size);
}

/* ------------------------------------------------------------------ */
/* Forward decls                                                       */
/* ------------------------------------------------------------------ */

static void nap_reset_silent(void);
static int  nap_clamp_budget_ms(float secs);
static int  nap_cvar_ports_clamped(void);
static void nap_close_all_probes(void);
static int  nap_unique_port_count(void);
static int  nap_pick_winner_m1(void);
static void nap_finish_pre_connect(void);

static int  nap_pick_spread_port(const int *existing, int existing_count);
static int  nap_m2_xq3e_random_port(void);
static bool nap_apply_port(int port);
static int nap_read_nsclient_port(void);
static void nap_m2_generate_candidates(void);
static void nap_m2_log_started(void);
static void nap_m2_apply_slot_port(int idx);
static void nap_m2_start_slot(int idx);
static void nap_m2_finish(void);
static void nap_m2_tick(void);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int nap_clamp_budget_ms(float secs)
{
    int ms = (int)(secs * 1000.0f + 0.5f);
    if (ms < NAP_MIN_BUDGET_MS) ms = NAP_MIN_BUDGET_MS;
    if (ms > NAP_MAX_BUDGET_MS) ms = NAP_MAX_BUDGET_MS;
    return ms;
}

static int nap_cvar_ports_clamped(void)
{
    int n = cl_net_clientport_autoprobe_ports
            ? cl_net_clientport_autoprobe_ports->integer : 6;
    if (n < 2) n = 2;
    if (n > NAP_ABS_MAX_CANDIDATES) n = NAP_ABS_MAX_CANDIDATES;
    return n;
}

/*
 * Runtime value for the optional pre-scan grace window, clamped to
 * [NAP_M2_SETTLE_MS_MIN=0, NAP_M2_SETTLE_MS_MAX=10000]. Default 0
 * matches XQ3E, which has no explicit pre-scan delay and relies on
 * `skipSnaps` to drop early noise. Users can raise this for mods
 * with unusually slow precache so the first slot's port switch
 * doesn't land inside a precache stall.
 */
static int nap_cvar_settle_ms(void)
{
    int n = cl_net_clientport_autoprobe_settle_ms
            ? cl_net_clientport_autoprobe_settle_ms->integer
            : NAP_M2_SETTLE_MS_DEFAULT;
    if (n < NAP_M2_SETTLE_MS_MIN) n = NAP_M2_SETTLE_MS_MIN;
    if (n > NAP_M2_SETTLE_MS_MAX) n = NAP_M2_SETTLE_MS_MAX;
    return n;
}

/*
 * XQ3E random port generator — same formula the XQ3E reference uses
 * at `x_net.c:142/212`:
 *
 *     (rand() % 320) * (rand() % 100) + 10000
 *
 * Distribution: [10000, 10000 + 319*99] = [10000, 41581]. Heavily
 * weighted toward the low end because either factor being zero
 * collapses the product to zero.
 *
 * Kept exact (not broadened) on purpose — XQ3E players already use
 * and report it works for them, so this branch adopts the same
 * distribution rather than a spread-out Q2PRO-X heuristic.
 */
static int nap_m2_xq3e_random_port(void)
{
    uint32_t a = Q_rand_uniform(320);
    uint32_t b = Q_rand_uniform(100);
    return (int)(a * b) + 10000;
}

/*
 * Per-snapshot RTT sampler — the Q2 analog of XQ3E's
 * `X_Net_RenewPortOnSnapshot` hook. Called from nap_m2_tick() once
 * per mode-2 frame tick. If `cl.frame.number` advanced since we
 * last looked at it, a new server snapshot has arrived; we read the
 * RTT stamped by `SCR_LagSample` into the ack'd history slot
 * (`h->rcvd - h->sent`) and feed it into the current candidate's
 * running sum.
 *
 * The first NAP_M2_SKIP_SAMPLES post-switch frames are dropped
 * (XQ3E `skipSnaps`). After that, the next NAP_M2_SAMPLE_COUNT
 * valid samples are accumulated. Stalls are detected by caller via
 * `nap.m2_last_progress` (we update it here whenever a new
 * snapshot was observed, even if it was a skipped sample — XQ3E's
 * skipSnaps countdown also counts as "scanner is making progress").
 *
 * Returns true if a new snapshot was observed this call.
 */
static bool nap_m2_sample_new_snapshot(int idx)
{
    nap_m2_cand_t *c = &nap.m2_cands[idx];

    if (nap_read_nsclient_port() != c->port)
        return false; /* Never score a fallback socket as the selected port. */

    int frame_num = cl.frame.number;
    if (frame_num == nap.m2_last_frame_number)
        return false;
    if (frame_num < nap.m2_last_frame_number) {
        /* Frame number went backwards (map reload / reconnect). Don't
         * treat it as progress — just realign the counter. */
        nap.m2_last_frame_number = frame_num;
        return false;
    }
    nap.m2_last_frame_number = frame_num;
    nap.m2_last_progress = cls.realtime;

    unsigned ack = cls.netchan.incoming_acknowledged;
    client_history_t *h = &cl.history[ack & CMD_MASK];
    if (h->rcvd <= h->sent)
        return true;    /* new snapshot but rcvd not yet stamped this frame */
    int rtt = (int)(h->rcvd - h->sent);

    if (nap.m2_skipped < NAP_M2_SKIP_SAMPLES) {
        nap.m2_skipped++;
        return true;
    }
    if (c->ping_samples < NAP_M2_SAMPLE_COUNT) {
        c->ping_sum += rtt;
        c->ping_samples++;
    }
    return true;
}

static bool nap_should_skip_target(const netadr_t *target)
{
    if (target->type == NA_LOOPBACK)
        return true;
    return false;
}

static void nap_close_all_probes(void)
{
    for (int i = 0; i < NAP_ABS_MAX_CANDIDATES; i++) {
        if (nap.probes[i].sock != -1) {
            NET_Probe_Close(nap.probes[i].sock);
            nap.probes[i].sock = -1;
        }
    }
}

static int nap_unique_port_count(void)
{
    int uniq = 0;
    for (int i = 0; i < nap.probe_count; i++) {
        bool dup = false;
        for (int j = 0; j < i; j++) {
            if (nap.probes[j].port == nap.probes[i].port) { dup = true; break; }
        }
        if (!dup) uniq++;
    }
    return uniq;
}

static void nap_reset_silent(void)
{
    nap_close_all_probes();
    memset(&nap, 0, sizeof(nap));
    nap.state = NAP_IDLE;
    nap.m2_state = NAP_M2_IDLE;
    for (int i = 0; i < NAP_ABS_MAX_CANDIDATES; i++)
        nap.probes[i].sock = -1;
}

void NetAutoPort_Reset(void)
{
    if (nap.state != NAP_IDLE && nap.saved_netclientport[0]) {
        nap_apply_port(Q_atoi(nap.saved_netclientport));
    }
    nap_reset_silent();
}

bool NetAutoPort_ObserveOOB(const char *first_token, const netadr_t *from)
{
    (void)first_token;
    (void)from;
    return false;
}

static int nap_read_nsclient_port(void)
{
    netadr_t a;
    if (!NET_GetAddressForType(NS_CLIENT, nap.target.type, &a))
        return -1;
    return BigShort(a.port);
}

static bool nap_apply_port(int port)
{
    /* FROM_CODE does not invoke cvar callbacks: the string is not the socket. */
    Cvar_Set("net_clientport", va("%d", port));
    if (port < 0 || nap_read_nsclient_port() != port)
        NET_RestartClient();
    int actual = nap_read_nsclient_port();
    return port < 0 ? actual > 0 : actual == port;
}

/*
 * Pick a random high port inside [NAP_EXPLICIT_LOW, NAP_EXPLICIT_HIGH]
 * at least NAP_EXPLICIT_MIN_GAP away from every `existing` entry.
 * Returns 0 if no suitable port was found after a few tries. Never
 * uses a hardcoded service-port list — every draw is a Q_rand_uniform
 * over the safe range.
 */
/*
 * Pick a port in [NAP_EXPLICIT_LOW, NAP_EXPLICIT_HIGH].
 *
 * Policy:
 *   - Phase 1 (16 tries): insist on NAP_EXPLICIT_MIN_GAP spacing from
 *     everything already in `existing`. Good for small candidate sets
 *     where true spread matters.
 *   - Phase 2 (32 tries): if phase 1 couldn't find a gap-compliant
 *     port (inevitable once the set gets large in the 20000-port
 *     range), relax to "any unique port". The user really does want
 *     N distinct candidates; an explicit min-gap invariant would cap
 *     the feasible count near range/gap and quietly block larger
 *     sweeps. Diversity at that point is still fine because every
 *     draw is a random port in [10000, 30000].
 *   - Fallback: return 0 only on genuine exhaustion (shouldn't
 *     happen for any reasonable total <= NAP_ABS_MAX_CANDIDATES = 60
 *     in a 20001-port range).
 */
static int nap_pick_spread_port(const int *existing, int existing_count)
{
    const uint32_t span = NAP_EXPLICIT_HIGH - NAP_EXPLICIT_LOW + 1;
    /* Phase 1: with MIN_GAP spacing. */
    for (int tries = 0; tries < 16; tries++) {
        int port = NAP_EXPLICIT_LOW + (int)Q_rand_uniform(span);
        bool too_close = false;
        for (int i = 0; i < existing_count; i++) {
            int d = port - existing[i];
            if (d < 0) d = -d;
            if (d < NAP_EXPLICIT_MIN_GAP) { too_close = true; break; }
        }
        if (!too_close)
            return port;
    }
    /* Phase 2: relaxed — unique only, no gap. */
    for (int tries = 0; tries < 32; tries++) {
        int port = NAP_EXPLICIT_LOW + (int)Q_rand_uniform(span);
        bool dup = false;
        for (int i = 0; i < existing_count; i++) {
            if (existing[i] == port) { dup = true; break; }
        }
        if (!dup)
            return port;
    }
    return 0;
}

/* ====================================================================
 * MODE 1 — pre-connect challenge-RTT probe
 * ================================================================== */

bool NetAutoPort_BeginPreConnect(const netadr_t *target, bool force_mode_1)
{
    int mode = force_mode_1 ? 1 : cl_net_clientport_autoprobe->integer;
    if (mode != 1)
        return false;
    if (nap_should_skip_target(target)) {
        nap_log("autoport: skipped (loopback target)\n");
        return false;
    }

    nap_reset_silent();
    nap.target = *target;
    nap.started_realtime = cls.realtime;
    int budget_ms = nap_clamp_budget_ms(cl_net_clientport_autoprobe_time->value);
    nap.deadline_realtime = cls.realtime + budget_ms;

    cvar_t *clientport = Cvar_FindVar("net_clientport");
    Q_strlcpy(nap.saved_netclientport,
              clientport ? clientport->string : "-1",
              sizeof(nap.saved_netclientport));

    nap_log("autoport: started (mode 1, pre-connect challenge-RTT probe, "
               "target %s, budget %.2fs)\n",
               NET_AdrToString(&nap.target),
               cl_net_clientport_autoprobe_time->value);

    /* Log baseline for reference — not probed (probing it would churn
     * NS_CLIENT). */
    int base = nap_read_nsclient_port();
    if (base > 0)
        nap_log("autoport: baseline NS_CLIENT port %i (not probed - shown for reference)\n",
                   base);

    /* Candidate composition:
     *
     *   - ~1/3 of the slots are OS-assigned ephemeral PORT_ANY binds
     *     (honesty — lets the OS participate).
     *   - ~2/3 are random high ports in [NAP_EXPLICIT_LOW,
     *     NAP_EXPLICIT_HIGH] with NAP_EXPLICIT_MIN_GAP spacing, so
     *     the set covers ports the kernel ephemeral allocator would
     *     never pick on its own.
     *
     * Total is cl_net_clientport_autoprobe_ports, clamped to [2, 20].
     */
    int total = nap_cvar_ports_clamped();
    int ephem_slots = total / 3;
    if (ephem_slots < 1) ephem_slots = 1;
    int expl_slots  = total - ephem_slots;

    int picked_ports[NAP_ABS_MAX_CANDIDATES];
    int picked = 0;
    nap.probe_count = 0;

    for (int i = 0; i < ephem_slots; i++) {
        int port = 0;
        qsocket_t s = NET_Probe_Open(PORT_ANY, &port);
        if (s == -1 || port <= 0) {
            if (s != -1) NET_Probe_Close(s);
            continue;
        }
        nap.probes[nap.probe_count].sock = s;
        nap.probes[nap.probe_count].port = port;
        nap.probes[nap.probe_count].src = NAP_SRC_EPHEMERAL;
        nap.probes[nap.probe_count].rtt_ms = -1;
        nap.probes[nap.probe_count].sent = false;
        nap.probes[nap.probe_count].received = false;
        nap.probe_count++;
        picked_ports[picked++] = port;
    }

    for (int i = 0; i < expl_slots; i++) {
        qsocket_t s = -1;
        int port = 0;
        for (int t = 0; t < NAP_EXPLICIT_RETRIES; t++) {
            int candidate = nap_pick_spread_port(picked_ports, picked);
            if (candidate <= 0) break;
            s = NET_Probe_Open(candidate, &port);
            if (s != -1 && port > 0)
                break;
            s = -1;
        }
        if (s == -1 || port <= 0)
            continue;
        nap.probes[nap.probe_count].sock = s;
        nap.probes[nap.probe_count].port = port;
        nap.probes[nap.probe_count].src = NAP_SRC_EXPLICIT;
        nap.probes[nap.probe_count].rtt_ms = -1;
        nap.probes[nap.probe_count].sent = false;
        nap.probes[nap.probe_count].received = false;
        nap.probe_count++;
        picked_ports[picked++] = port;
    }

    if (nap.probe_count <= 0) {
        nap_log("autoport: could not open any probe sockets, falling through to normal connect\n");
        nap_reset_silent();
        return false;
    }

    nap.unique_ports = nap_unique_port_count();

    int n_ephem = 0, n_expl = 0;
    for (int i = 0; i < nap.probe_count; i++) {
        if (nap.probes[i].src == NAP_SRC_EPHEMERAL) n_ephem++;
        else n_expl++;
    }
    if (nap.probe_count == 1 || nap.unique_ports == 1) {
        nap_log("autoport: only 1 unique probe port available - probing it only\n");
    } else {
        nap_log("autoport: %i probe sockets opened, %i unique ports "
                   "(%i ephemeral, %i explicit spread)\n",
                   nap.probe_count, nap.unique_ports, n_ephem, n_expl);
    }

    /* Send all challenges in one tight fan-out. */
    static const char probe_payload[] = "\xff\xff\xff\xffgetchallenge\n";
    size_t probe_len = sizeof(probe_payload) - 1;
    int sent = 0;
    unsigned t = cls.realtime;
    for (int i = 0; i < nap.probe_count; i++) {
        const char *tag = (nap.probes[i].src == NAP_SRC_EXPLICIT)
                          ? "explicit" : "ephemeral";
        if (NET_Probe_Send(nap.probes[i].sock, probe_payload, probe_len,
                           &nap.target)) {
            nap.probes[i].send_time = t;
            nap.probes[i].sent = true;
            sent++;
            nap_log("autoport: challenge sent from port %i (%s)\n",
                       nap.probes[i].port, tag);
        } else {
            nap_log("autoport: challenge send failed from port %i (%s)\n",
                       nap.probes[i].port, tag);
        }
    }

    if (sent == 0) {
        nap_log("autoport: all probe sends failed, falling through to normal connect\n");
        nap_reset_silent();
        return false;
    }

    nap.state = NAP_PRE_PROBING;
    return true;
}

static void nap_drain_probe_m1(int idx)
{
    nap_probe_t *p = &nap.probes[idx];
    if (p->sock == -1 || !p->sent || p->received)
        return;

    char buf[NAP_RECV_BUF_SZ];
    netadr_t from;
    int r = NET_Probe_Recv(p->sock, buf, sizeof(buf) - 1, &from);
    if (r <= 0)
        return;
    if (!NET_IsEqualBaseAdr(&from, &nap.target))
        return;
    if (r < 5) return;
    const unsigned char *u = (const unsigned char *)buf;
    if (u[0] != 0xff || u[1] != 0xff || u[2] != 0xff || u[3] != 0xff)
        return;
    buf[r] = 0;
    const char *s = buf + 4;
    while (*s == ' ' || *s == '\t') s++;
    if (strncmp(s, "challenge", 9) != 0)
        return;
    if (s[9] != 0 && s[9] != ' ' && s[9] != '\t' && s[9] != '\n' && s[9] != '\r')
        return;

    unsigned elapsed = cls.realtime - p->send_time;
    p->rtt_ms = (int)elapsed;
    p->received = true;
    const char *tag = (p->src == NAP_SRC_EXPLICIT) ? "explicit" : "ephemeral";
    nap_log("autoport: challenge reply on port %i (%s) challenge RTT %i ms\n",
               p->port, tag, p->rtt_ms);
}

static void nap_tick_probing_m1(void)
{
    for (int i = 0; i < nap.probe_count; i++)
        nap_drain_probe_m1(i);

    bool all_done = true;
    for (int i = 0; i < nap.probe_count; i++) {
        if (nap.probes[i].sent && !nap.probes[i].received) {
            all_done = false;
            break;
        }
    }
    bool budget_done = (cls.realtime >= nap.deadline_realtime);
    if (all_done || budget_done) {
        if (budget_done && !all_done) {
            for (int i = 0; i < nap.probe_count; i++) {
                if (nap.probes[i].sent && !nap.probes[i].received) {
                    const char *tag = (nap.probes[i].src == NAP_SRC_EXPLICIT)
                                      ? "explicit" : "ephemeral";
                    nap_log("autoport: port %i (%s) no challenge reply within budget\n",
                               nap.probes[i].port, tag);
                }
            }
        }
        nap.state = NAP_PRE_APPLY;
    }
}

static int nap_pick_winner_m1(void)
{
    int best = -1, best_rtt = 0;
    for (int i = 0; i < nap.probe_count; i++) {
        if (!nap.probes[i].received) continue;
        if (best < 0 || nap.probes[i].rtt_ms < best_rtt) {
            best = i;
            best_rtt = nap.probes[i].rtt_ms;
        }
    }
    return best;
}

static void nap_finish_pre_connect(void)
{
    int winner = nap_pick_winner_m1();
    int received = 0;
    for (int i = 0; i < nap.probe_count; i++)
        if (nap.probes[i].received) received++;

    bool single = (nap.unique_ports <= 1);
    if (winner >= 0) {
        const char *wtag = (nap.probes[winner].src == NAP_SRC_EXPLICIT)
                           ? "explicit" : "ephemeral";
        if (single) {
            nap_log("autoport: only unique port %i (%s) challenge RTT %i ms "
                       "(no real choice - OS yielded 1 distinct source port)\n",
                       nap.probes[winner].port, wtag,
                       nap.probes[winner].rtt_ms);
        } else {
            nap_log("autoport: best of %i challenge replies across %i unique ports: "
                       "port %i (%s) challenge RTT %i ms\n",
                       received, nap.unique_ports,
                       nap.probes[winner].port, wtag,
                       nap.probes[winner].rtt_ms);
        }
        int winner_port = nap.probes[winner].port;
        nap_close_all_probes();
        if (nap_apply_port(winner_port)) {
            nap_log("autoport: finished (mode 1 winner applied, local UDP %d)\n", winner_port);
            nap_publish_result(1, winner_port, nap.probes[winner].rtt_ms,
                               single ? "single candidate applied" : "pre-connect RTT winner applied");
            CL_NetworkGod_AutoportReceipt(winner_port, nap.probes[winner].rtt_ms);
        } else {
            nap_log("autoport: winner %d not applied (local UDP %d); restoring previous setting\n",
                    winner_port, nap_read_nsclient_port());
            nap_apply_port(Q_atoi(nap.saved_netclientport));
            nap_publish_result(1, -1, -1, "winner bind failed; previous setting restored");
        }
    } else {
        nap_log("autoport: no challenge reply on any of %i probe ports within budget\n",
                   nap.probe_count);
        nap_close_all_probes();
        nap_apply_port(Q_atoi(nap.saved_netclientport));
        nap_log("autoport: finished (mode 1 no replies, fell back to %s)\n",
                   nap.saved_netclientport);
        nap_publish_result(1, -1, -1, "no challenge reply within the budget");
    }

    cls.serverProtocol = Cvar_VariableInteger("cl_protocol");
    cls.passive = false;
    cls.state = ca_challenging;
    cls.connect_time = cls.realtime - 3000;
    cls.connect_count = 0;

    Con_Popup(true);

    nap_reset_silent();

    CL_CheckForResend();
}

/* ====================================================================
 * MODE 2 — XQ3E-exact live-session scan
 *
 * This is a Q2PRO-X adaptation of XQ3E's `X_Net_RenewPortOnSnapshot`
 * machine (see file header for the reference pointers). Semantics
 * preserved slot-for-slot:
 *
 *   - fixed 20 candidate slots
 *   - slot 0 = current live NS_CLIENT port
 *   - slots 1..19 = XQ3E random formula ((rand%320)*(rand%100)+10000)
 *   - one sample per accepted server frame (closest Q2 analog of
 *     XQ3E's per-snapshot hook)
 *   - first 5 post-switch snapshots discarded, next 16 averaged
 *   - 2 s of no-progress -> REPLACE current slot's port with a
 *     fresh XQ3E draw and retry (not skip to next slot)
 *   - after all 20 slots settle, lowest-average port wins
 *
 * Runs only once per session. Auto-armed when mode == 2 and state
 * goes ca_active. `_ports` cvar is a mode-1 knob and is ignored
 * here. `_time` is a safety watchdog: if the scan exceeds the
 * budget, it is finalized with the best-scored slot so far.
 *
 * Intrusive by design — the gameplay socket rebinds per slot, so the
 * player will notice jitter. qport preserves the session across
 * every rebind.
 * ================================================================== */

static void nap_m2_generate_candidates(void)
{
    memset(nap.m2_cands, 0, sizeof(nap.m2_cands));

    int cur = nap_read_nsclient_port();
    if (cur <= 0) {
        /* Fallback — can happen only on wildly unusual net configs.
         * Pick one XQ3E-style port so slot 0 is still a real number. */
        cur = nap_m2_xq3e_random_port();
    }
    nap.m2_cands[0].port = cur;
    nap.m2_cands[0].avg_ping = -1;

    /* Slots 1..N-1 use the XQ3E formula. Duplicates are tolerated —
     * XQ3E doesn't de-dupe either and large sample counts per slot
     * mean occasional collisions just score the same port twice,
     * which is harmless. */
    for (int i = 1; i < NAP_M2_XQ3E_PORTS; i++) {
        nap.m2_cands[i].port = nap_m2_xq3e_random_port();
        nap.m2_cands[i].avg_ping = -1;
    }
    nap.m2_count = NAP_M2_XQ3E_PORTS;
}

static void nap_m2_log_started(void)
{
    float user_budget = cl_net_clientport_autoprobe_time->value;
    int settle_ms = nap_cvar_settle_ms();
    nap_log("autoport: started (mode 2, XQ3E-like live-session scan, "
               "%d slots, settle %d ms, overall safety budget %.2fs)\n",
               nap.m2_count, settle_ms, user_budget);
    nap_log("autoport: ATTENTION - the gameplay socket will be rebound "
               "up to %d times during the scan; jitter is expected until it "
               "finishes\n", nap.m2_count);
}

/* Apply `nap.m2_cands[idx].port` to NS_CLIENT and re-arm the
 * per-slot sample accumulator. Used both for normal slot transitions
 * and for XQ3E-style stall replacement (where the same idx is
 * reused with a freshly drawn port). */
static void nap_m2_apply_slot_port(int idx)
{
    nap_m2_cand_t *c = &nap.m2_cands[idx];
    if (!nap_apply_port(c->port))
        nap_log("autoport: slot %d port %d unavailable (local UDP %d); not scored\n",
                idx + 1, c->port, nap_read_nsclient_port());

    c->ping_sum = 0;
    c->ping_samples = 0;
    c->avg_ping = -1;
    c->attempted = true;

    nap.m2_phase_start = cls.realtime;
    nap.m2_last_progress = cls.realtime;
    nap.m2_skipped = 0;
    /* Start the per-snapshot detector from the current frame number
     * so we don't count the frame we already accepted as one of our
     * samples — XQ3E resets `currentSnap = 0` after a switch, and
     * this is the Q2 analog. */
    nap.m2_last_frame_number = cl.frame.number;
}

static void nap_m2_start_slot(int idx)
{
    nap.m2_cur = idx;
    nap.m2_cands[idx].stall_replaces = 0;
    nap_log("autoport: mode 2 switching live to slot %d/%d port %d\n",
               idx + 1, nap.m2_count, nap.m2_cands[idx].port);
    nap_m2_apply_slot_port(idx);
    nap.m2_state = NAP_M2_SAMPLE;
}

static void nap_m2_finish(void)
{
    int winner = -1;
    int best_avg = 0;
    int scored = 0;
    for (int i = 0; i < nap.m2_count; i++) {
        if (nap.m2_cands[i].avg_ping < 0) continue;
        scored++;
        if (winner < 0 || nap.m2_cands[i].avg_ping < best_avg) {
            winner = i;
            best_avg = nap.m2_cands[i].avg_ping;
        }
    }

    if (winner < 0) {
        nap_log("autoport: mode 2 got no stable ping samples on any slot, "
                   "restoring %s\n", nap.saved_netclientport);
        nap_apply_port(Q_atoi(nap.saved_netclientport));
        nap_log("autoport: finished (mode 2 no samples, fell back)\n");
        nap_publish_result(2, -1, -1, "no stable ping samples on any slot");
    } else {
        int w_port = nap.m2_cands[winner].port;
        nap_log("autoport: mode 2 final winner port %d avg live ping %d ms "
                   "(out of %d slots, %d scored)\n",
                   w_port, best_avg, nap.m2_count, scored);
        for (int i = 0; i < nap.m2_count; i++) {
            if (i == winner) continue;
            if (nap.m2_cands[i].avg_ping < 0) {
                nap_log("autoport:   - slot %d port %d no samples\n",
                           i + 1, nap.m2_cands[i].port);
            } else {
                nap_log("autoport:   - slot %d port %d avg %d ms\n",
                           i + 1, nap.m2_cands[i].port, nap.m2_cands[i].avg_ping);
            }
        }
        if (nap_apply_port(w_port)) {
            nap_log("autoport: finished (mode 2 winner applied, local UDP %d)\n", w_port);
            nap_publish_result(2, w_port, best_avg, "live scan winner applied");
        } else {
            nap_log("autoport: winner %d not applied (local UDP %d); restoring previous setting\n",
                    w_port, nap_read_nsclient_port());
            nap_apply_port(Q_atoi(nap.saved_netclientport));
            nap_publish_result(2, -1, -1, "winner bind failed; previous setting restored");
        }
    }

    nap.state = NAP_IDLE;
    nap.m2_state = NAP_M2_DONE;
}

static void nap_m2_tick(void)
{
    /* Session lost — abort cleanly, restore saved port. */
    if (cls.state != ca_active) {
        nap_log("autoport: mode 2 aborted (session not active)\n");
        nap_apply_port(Q_atoi(nap.saved_netclientport));
        nap_reset_silent();
        nap.m2_state = NAP_M2_DONE;
        return;
    }

    /* Overall safety watchdog. XQ3E has no total-time cap, but
     * Q2PRO-X keeps one as a user-visible upper bound. If it fires
     * mid-scan, finalize with the best-scored slot so far instead
     * of discarding everything — better than leaving the user on
     * an arbitrary partial slot. */
    if (cls.realtime >= nap.deadline_realtime) {
        nap_log("autoport: mode 2 safety watchdog triggered after %.2fs, "
                   "finalising with best-scored slot so far\n",
                   (cls.realtime - nap.started_realtime) / 1000.0f);
        nap_m2_finish();
        return;
    }

    switch (nap.m2_state) {
    case NAP_M2_SETTLE: {
        unsigned settle = (unsigned)nap_cvar_settle_ms();
        if (settle > 0) {
            unsigned since = cls.realtime - nap.m2_phase_start;
            if (since < settle)
                return;
        }
        nap_m2_generate_candidates();
        if (nap.m2_count < 2) {
            nap_log("autoport: mode 2 could not generate any candidates, "
                       "nothing to scan\n");
            nap.m2_state = NAP_M2_DONE;
            nap.state = NAP_IDLE;
            return;
        }
        nap_m2_log_started();
        nap_m2_start_slot(0);
        return;
    }

    case NAP_M2_SAMPLE: {
        nap_m2_cand_t *c = &nap.m2_cands[nap.m2_cur];

        /* Per-snapshot sampler — XQ3E `X_Net_RenewPortOnSnapshot`
         * analog. */
        nap_m2_sample_new_snapshot(nap.m2_cur);

        unsigned since_start    = cls.realtime - nap.m2_phase_start;
        unsigned since_progress = cls.realtime - nap.m2_last_progress;

        bool have_enough = (c->ping_samples >= NAP_M2_SAMPLE_COUNT);
        bool stalled     = (since_progress >= NAP_M2_STALL_MS);
        bool hit_ceiling = (since_start   >= NAP_M2_PER_CAND_MAX_MS);

        if (have_enough) {
            c->avg_ping = c->ping_sum / c->ping_samples;
            nap_log("autoport: mode 2 slot %d port %d avg live ping %d ms "
                       "(over %d samples)\n",
                       nap.m2_cur + 1, c->port, c->avg_ping, c->ping_samples);
            if (nap.m2_cur + 1 < nap.m2_count) {
                nap_m2_start_slot(nap.m2_cur + 1);
            } else {
                nap_m2_finish();
            }
            return;
        }

        if (stalled) {
            /* XQ3E `X_Net_CheckScanPortTimeout` behavior: replace
             * the current slot's port with a fresh random draw and
             * retry the slot. Do not skip forward. */
            int old_port = c->port;
            c->port = nap_m2_xq3e_random_port();
            c->stall_replaces++;
            nap_log("autoport: mode 2 slot %d port %d stalled "
                       "(no new snapshot for %u ms) - XQ3E replacing with "
                       "port %d (replacement #%d)\n",
                       nap.m2_cur + 1, old_port, since_progress,
                       c->port, c->stall_replaces);
            nap_m2_apply_slot_port(nap.m2_cur);
            return;
        }

        if (hit_ceiling) {
            /* Secondary safety: the slot has been making some progress
             * but not reaching NAP_M2_SAMPLE_COUNT. Accept whatever we
             * have and move on rather than looping forever. */
            if (c->ping_samples > 0) {
                c->avg_ping = c->ping_sum / c->ping_samples;
                nap_log("autoport: mode 2 slot %d port %d partial "
                           "avg live ping %d ms (%d/%d samples, "
                           "per-slot ceiling hit)\n",
                           nap.m2_cur + 1, c->port, c->avg_ping,
                           c->ping_samples, NAP_M2_SAMPLE_COUNT);
            } else {
                nap_log("autoport: mode 2 slot %d port %d no usable samples "
                           "(per-slot ceiling hit), skipping\n",
                           nap.m2_cur + 1, c->port);
            }
            if (nap.m2_cur + 1 < nap.m2_count) {
                nap_m2_start_slot(nap.m2_cur + 1);
            } else {
                nap_m2_finish();
            }
            return;
        }
        return;
    }

    default:
        return;
    }
}

/* ====================================================================
 * Frame driver
 * ================================================================== */

void NetAutoPort_Frame(void)
{
    /* Mode 2 auto-arm on ca_active. Runs only once per session.
     *
     * XQ3E-exact semantics: the scan begins immediately. We still
     * enter NAP_M2_SETTLE for one tick so the optional
     * cl_net_clientport_autoprobe_settle_ms grace can fire if set
     * (default 0 = fall straight through to slot 0 application). */
    if (nap.state == NAP_IDLE
        && nap.m2_state != NAP_M2_DONE
        && cl_net_clientport_autoprobe
        && cl_net_clientport_autoprobe->integer == 2
        && cls.state == ca_active
        && !cls.demo.playback) {
        cvar_t *clientport = Cvar_FindVar("net_clientport");
        Q_strlcpy(nap.saved_netclientport,
                  clientport ? clientport->string : "-1",
                  sizeof(nap.saved_netclientport));
        nap.target = cls.netchan.remote_address;
        if (nap_should_skip_target(&nap.target)) {
            nap.m2_state = NAP_M2_DONE;
            return;
        }
        int budget_ms = nap_clamp_budget_ms(cl_net_clientport_autoprobe_time->value);
        nap.started_realtime = cls.realtime;
        nap.deadline_realtime = cls.realtime + budget_ms;
        nap.m2_state = NAP_M2_SETTLE;
        nap.m2_phase_start = cls.realtime;
        nap.state = NAP_MODE2_ACTIVE;
        int settle_ms = nap_cvar_settle_ms();
        if (settle_ms > 0) {
            nap_log("autoport: mode 2 armed (session active - pre-scan grace %.1fs, "
                       "then XQ3E-style 20-slot scan)\n",
                       settle_ms / 1000.0f);
        } else {
            nap_log("autoport: mode 2 armed (session active - starting XQ3E-style "
                       "20-slot scan immediately)\n");
        }
        if (budget_ms < NAP_M2_WATCHDOG_WARN_MS) {
            nap_log("autoport: WARNING - cl_net_clientport_autoprobe_time is "
                       "%.2fs, which is likely too small for a full 20-slot "
                       "XQ3E-style scan. The safety watchdog may abort the "
                       "scan before any slot completes its %d-sample "
                       "average. Raise the cvar (e.g. 60..180) for a real "
                       "mode-2 run.\n",
                       budget_ms / 1000.0f, NAP_M2_SAMPLE_COUNT);
        }
        return;
    }

    switch (nap.state) {
    case NAP_PRE_PROBING:
        nap_tick_probing_m1();
        break;
    case NAP_PRE_APPLY:
        nap_finish_pre_connect();
        break;
    case NAP_MODE2_ACTIVE:
        nap_m2_tick();
        if (nap.m2_state == NAP_M2_DONE)
            nap.state = NAP_IDLE;
        break;
    case NAP_IDLE:
    default:
        break;
    }
}

/* ====================================================================
 * On-screen scan indicator
 *
 * Drawn by SCR_Draw2D while mode 2 is actively scanning, governed by
 * cl_net_clientport_autoprobe_indicator (ARCHIVE|GLOBAL, default 1).
 *
 * The indicator is tied to active mode-2 state and automatically
 * stops drawing on scan finish, abort, or disconnect because the
 * underlying `nap.state == NAP_MODE2_ACTIVE` latch is cleared by
 * those paths.
 * ================================================================== */

bool NetAutoPort_IsMode2Scanning(void)
{
    return nap.state == NAP_MODE2_ACTIVE
        && (nap.m2_state == NAP_M2_SETTLE || nap.m2_state == NAP_M2_SAMPLE);
}

/* Q2PRO-X 1.5 — see net_autoport.h.  Work is counted in the scan's own unit:
 * every slot needs NAP_M2_SKIP_SAMPLES discarded frames plus
 * NAP_M2_SAMPLE_COUNT accepted ones, so finished slots plus progress inside
 * the current slot gives an honest fraction of the whole 20-slot sweep. */
int NetAutoPort_Mode2ScanPercent(void)
{
    const int per_slot = NAP_M2_SKIP_SAMPLES + NAP_M2_SAMPLE_COUNT;
    int total, done, cur;

    if (!NetAutoPort_IsMode2Scanning())
        return -1;

    if (nap.m2_count <= 0)
        return 0;

    total = nap.m2_count * per_slot;

    cur = nap.m2_cur;
    if (cur < 0)
        cur = 0;
    if (cur > nap.m2_count)
        cur = nap.m2_count;

    done = cur * per_slot;
    if (cur < nap.m2_count) {
        int skipped = nap.m2_skipped;
        int sampled = nap.m2_cands[cur].ping_samples;
        if (skipped < 0) skipped = 0;
        if (skipped > NAP_M2_SKIP_SAMPLES) skipped = NAP_M2_SKIP_SAMPLES;
        if (sampled < 0) sampled = 0;
        if (sampled > NAP_M2_SAMPLE_COUNT) sampled = NAP_M2_SAMPLE_COUNT;
        done += skipped + sampled;
    }

    if (done > total)
        done = total;

    return (done * 100) / total;
}

void NetAutoPort_DrawIndicator(int hud_width, int hud_height, qhandle_t font)
{
    (void)hud_height;
    if (!cl_net_clientport_autoprobe_indicator
        || cl_net_clientport_autoprobe_indicator->integer == 0)
        return;
    if (!NetAutoPort_IsMode2Scanning())
        return;

    /* Blink every 500 ms so the player clearly sees the scan is
     * running and connects the on-screen jitter to it. */
    if (((cls.realtime / 500u) & 1u) == 0u)
        return;

    char line1[64];
    char line2[64];
    if (nap.m2_state == NAP_M2_SETTLE) {
        Q_snprintf(line1, sizeof(line1), "AUTO-PORT SCAN");
        Q_snprintf(line2, sizeof(line2), "starting ...");
    } else {
        int idx = nap.m2_cur;
        int tot = nap.m2_count;
        int port = 0;
        int sampled = 0;
        if (idx >= 0 && idx < tot) {
            port = nap.m2_cands[idx].port;
            sampled = nap.m2_cands[idx].ping_samples;
        }
        Q_snprintf(line1, sizeof(line1),
                   "AUTO-PORT SCAN  %d/%d", idx + 1, tot);
        Q_snprintf(line2, sizeof(line2),
                   "port %d  %d/%d samples", port, sampled, NAP_M2_SAMPLE_COUNT);
    }

    int l1 = (int)strlen(line1);
    int l2 = (int)strlen(line2);
    int x1 = (hud_width - l1 * CONCHAR_WIDTH) / 2;
    int x2 = (hud_width - l2 * CONCHAR_WIDTH) / 2;
    int y1 = CONCHAR_HEIGHT;
    int y2 = y1 + CONCHAR_HEIGHT;
    AH_PickBox(AH_AUTOPORT,(vrect_t){min(x1,x2),y1,max(l1,l2)*CONCHAR_WIDTH,2*CONCHAR_HEIGHT},
               hud_width,hud_height);

    /* Q2PRO-X 2026-04-26 Phase 3 (partial): trusted local status text
     * — both lines are locally formatted ("AUTO-PORT SCAN n/total",
     * "port n  s/k samples").  Route through Iskra when
     * cl_hud_font_mode=1, else legacy R_DrawString. */
    if (IFaceFont_HudEnabled()) {
        IFaceFont_DrawHudString(x1, y1, UI_ALTCOLOR, strlen(line1), line1, font);
        IFaceFont_DrawHudString(x2, y2, 0,           strlen(line2), line2, font);
    } else {
        R_DrawString(x1, y1, UI_ALTCOLOR, MAX_STRING_CHARS, line1, font);
        R_DrawString(x2, y2, 0,           MAX_STRING_CHARS, line2, font);
    }
}

/* ------------------------------------------------------------------ */
/* `connect_autoport <server>` command                                 */
/* ------------------------------------------------------------------ */

static void CL_ConnectAutoport_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: connect_autoport <server>\n");
        return;
    }

    CL_ConnectServer(Cmd_Argv(1), true);
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

void NetAutoPort_Init(void)
{
    cl_net_clientport_autoprobe =
        Cvar_Get("cl_net_clientport_autoprobe", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_net_clientport_autoprobe_time =
        Cvar_Get("cl_net_clientport_autoprobe_time", "2.5",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_net_clientport_autoprobe_ports =
        Cvar_Get("cl_net_clientport_autoprobe_ports", "6",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_net_clientport_autoprobe_indicator =
        Cvar_Get("cl_net_clientport_autoprobe_indicator", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_net_clientport_autoprobe_verbose =
        Cvar_Get("cl_net_clientport_autoprobe_verbose", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Default 0 matches XQ3E (no pre-scan grace — rely on skipSnaps).
     * Users on slow-precache mods can raise it from the Advanced
     * Network menu. Range [0, 10000]. */
    cl_net_clientport_autoprobe_settle_ms =
        Cvar_Get("cl_net_clientport_autoprobe_settle_ms", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_AddCommand("connect_autoport", CL_ConnectAutoport_f);

    nap_reset_silent();
}
