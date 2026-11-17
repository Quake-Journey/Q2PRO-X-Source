/*
 * network_god_core.c — Q2PRO-X 1.5 Network God, pure logic layer.
 *
 * ENGINE-FREE by contract.  See network_god_core.h for the authority map.
 * tools/network_god_core_test.c compiles this translation unit directly.
 */

#include "network_god_core.h"

#include <stdlib.h>
#include <string.h>

bool ng_local_change_requires_rebaseline(const char *name)
{
    /* This is deliberately an exact allowlist.  Prefix matching (for
     * example cl_predict_* or cl_network_god_*) would turn harmless HUD and
     * debug edits into measurement resets. */
    static const char *const critical[] = {
        "net_restart",
        "net_ip", "net_ip6", "net_port", "net_clientport",
        "net_enable_ipv6", "net_dropsim", "net_ignore_icmp",
        "qport", "net_maxmsglen", "net_chantype",
        "rate", "cl_updaterate", "cl_maxpackets", "cl_packetdup",
        "cl_batchcmds", "cl_instantpacket", "cl_nodelta", "cl_fuzzhack",
        "cl_maxfps", "cl_async", "cl_protocol", "cl_timeout",
        "cl_fixedmove", "cl_fixedmove_wait_mode", "cl_movement_feel_mode",
        "cl_predict", "cl_predict_move_mode", "cl_predict_player",
        "cl_predict_weapons_enable", "cl_predict_ping_min_ms",
        "cl_predict_ping_dwell_sec",
        "cl_laghax", "cl_laghax_maxms", "cl_laghax_maxwindow",
        "cl_laghax_minerror", "cl_laghax_ping_weight",
        "cl_laghax_jitter_weight", "cl_laghax_loss_weight",
        "cl_laghax_debt_weight", "cl_laghax_gap_weight",
        "cl_ping_adapt_mode", "cl_ping_adapt_manual_ms",
        "cl_ping_adapt_auto_source", "cl_ping_adapt_range_min_ms",
        "cl_ping_adapt_range_max_ms", "cl_ping_adapt_check_interval_ms",
        "cl_ping_adapt_offset_ms", "cl_ping_adapt_min_difference_ms",
        "cl_ping_adapt_max_ms",
        "cl_net_clientport_autoprobe", "cl_net_clientport_autoprobe_time",
        "cl_net_clientport_autoprobe_ports",
        "cl_net_clientport_autoprobe_settle_ms",
    };
    size_t i;

    if (!name || !*name)
        return false;
    for (i = 0; i < sizeof(critical) / sizeof(critical[0]); i++) {
        const unsigned char *a = (const unsigned char *)name;
        const unsigned char *b = (const unsigned char *)critical[i];
        while (*a && *b) {
            unsigned char ca = *a >= 'A' && *a <= 'Z' ? *a + ('a' - 'A') : *a;
            unsigned char cb = *b >= 'A' && *b <= 'Z' ? *b + ('a' - 'A') : *b;
            if (ca != cb)
                break;
            a++;
            b++;
        }
        if (!*a && !*b)
            return true;
    }
    return false;
}

/* ======================================================================
 * 12. Small shared helpers (defined first, used throughout)
 * ====================================================================== */

int ng_clamp_int(int v, int lo, int hi)
{
    if (lo > hi) { int t = lo; lo = hi; hi = t; }
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int ng_cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int ng_median_int(const int *values, int count)
{
    int tmp[NG_RTT_RING];
    int n;

    if (!values || count <= 0)
        return NG_NO_VALUE;
    n = count;
    if (n > (int)NG_RTT_RING)
        n = (int)NG_RTT_RING;
    memcpy(tmp, values, sizeof(int) * (size_t)n);
    qsort(tmp, (size_t)n, sizeof(int), ng_cmp_int);
    if (n & 1)
        return tmp[n / 2];
    /* Round half away from zero so a median never silently biases down. */
    {
        int a = tmp[n / 2 - 1], b = tmp[n / 2];
        int sum = a + b;
        return (sum >= 0) ? (sum + 1) / 2 : (sum - 1) / 2;
    }
}

/* Nearest-rank percentile (RFC-friendly, deterministic, no interpolation). */
int ng_percentile_int(const int *values, int count, int pct)
{
    int tmp[NG_RTT_RING];
    int n, rank;

    if (!values || count <= 0)
        return NG_NO_VALUE;
    pct = ng_clamp_int(pct, 0, 100);
    n = count;
    if (n > (int)NG_RTT_RING)
        n = (int)NG_RTT_RING;
    memcpy(tmp, values, sizeof(int) * (size_t)n);
    qsort(tmp, (size_t)n, sizeof(int), ng_cmp_int);
    /* rank = ceil(pct/100 * n), 1-based */
    rank = (pct * n + 99) / 100;
    if (rank < 1) rank = 1;
    if (rank > n) rank = n;
    return tmp[rank - 1];
}

uint32_t ng_hash_bytes(const void *data, size_t len)
{
    /* FNV-1a: stable across runs, which is what makes an endpoint identity
     * comparable and a report reproducible. */
    const unsigned char *p = (const unsigned char *)data;
    uint32_t h = 2166136261u;
    size_t i;

    if (!p)
        return 0;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    /* 0 is reserved for "no identity", so never return it for real data. */
    return h ? h : 1u;
}

uint64_t ng_sat_add_u64(uint64_t a, uint64_t b)
{
    uint64_t r = a + b;
    return (r < a) ? UINT64_MAX : r;
}

static uint32_t ng_elapsed(uint32_t now, uint32_t then)
{
    /* Monotonic millisecond clock; a backwards step yields 0, never a huge
     * unsigned wrap that would look like an ancient sample. */
    return (now >= then) ? (now - then) : 0u;
}

/* ======================================================================
 * 1. The one latency ledger
 * ====================================================================== */

#define NG_RTT_ABSURD_MS  60000

ng_sample_verdict_t ng_sample_real(const ng_send_record_t *rec,
                                   uint32_t sequence, uint32_t generation,
                                   uint32_t acked_at, int *out_ms)
{
    int64_t d;

    if (!rec)
        return NG_SAMPLE_SEQUENCE_MISMATCH;
    if (rec->generation != generation)
        return NG_SAMPLE_STALE_GENERATION;
    if (rec->sequence != sequence)
        return NG_SAMPLE_SEQUENCE_MISMATCH;
    if (!rec->wire_valid)
        return NG_SAMPLE_NO_WIRE;
    if (rec->wire_consumed)
        return NG_SAMPLE_ALREADY_CONSUMED;
    if (rec->synthetic)
        return NG_SAMPLE_SYNTHETIC;
    if (acked_at < rec->wire_sent)
        return NG_SAMPLE_NONMONOTONIC;
    d = (int64_t)acked_at - (int64_t)rec->wire_sent;
    if (d > NG_RTT_ABSURD_MS)
        return NG_SAMPLE_ABSURD;
    if (out_ms)
        *out_ms = (int)d;
    return NG_SAMPLE_OK;
}

ng_sample_verdict_t ng_sample_effective(const ng_send_record_t *rec,
                                        uint32_t sequence, uint32_t generation,
                                        uint32_t acked_at, int *out_ms)
{
    int64_t d;

    if (!rec)
        return NG_SAMPLE_SEQUENCE_MISMATCH;
    if (rec->generation != generation)
        return NG_SAMPLE_STALE_GENERATION;
    if (rec->sequence != sequence)
        return NG_SAMPLE_SEQUENCE_MISMATCH;
    if (rec->logical_consumed)
        return NG_SAMPLE_ALREADY_CONSUMED;
    if (acked_at < rec->logical_sent)
        return NG_SAMPLE_NONMONOTONIC;
    d = (int64_t)acked_at - (int64_t)rec->logical_sent;
    if (d > NG_RTT_ABSURD_MS)
        return NG_SAMPLE_ABSURD;
    if (out_ms)
        *out_ms = (int)d;
    return NG_SAMPLE_OK;
}

bool ng_ledger_consume_real(ng_send_record_t *rec)
{
    if (!rec || rec->wire_consumed)
        return false;
    rec->wire_consumed = true;
    return true;
}

bool ng_ledger_consume_effective(ng_send_record_t *rec)
{
    if (!rec || rec->logical_consumed)
        return false;
    rec->logical_consumed = true;
    return true;
}

/* ======================================================================
 * 2. Robust sample series
 * ====================================================================== */

void ng_series_reset(ng_series_t *s)
{
    if (s)
        memset(s, 0, sizeof(*s));
}

void ng_series_add(ng_series_t *s, uint32_t now, int value)
{
    if (!s)
        return;
    s->value[s->head] = value;
    s->at[s->head] = now;
    s->head = (s->head + 1u) % NG_RTT_RING;
    if (s->filled < NG_RTT_RING)
        s->filled++;
    s->accepted = ng_sat_add_u64(s->accepted, 1u);
}

void ng_series_exclude(ng_series_t *s, ng_sample_verdict_t why)
{
    if (!s || (unsigned)why >= NG_SAMPLE_VERDICT_COUNT)
        return;
    s->excluded[why] = ng_sat_add_u64(s->excluded[why], 1u);
}

static uint32_t ng_series_collect(const ng_series_t *s, uint32_t now,
                                  uint32_t window_ms, int *out)
{
    uint32_t n = 0, i;

    for (i = 0; i < s->filled; i++) {
        uint32_t idx = (s->head + NG_RTT_RING - 1u - i) % NG_RTT_RING;
        if (ng_elapsed(now, s->at[idx]) > window_ms)
            break;      /* the ring is time-ordered, so we can stop here */
        out[n++] = s->value[idx];
    }
    return n;
}

void ng_series_summarize(const ng_series_t *s, uint32_t now, uint32_t window_ms,
                         ng_summary_t *out)
{
    int tmp[NG_RTT_RING];
    uint32_t n;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->min_ms = out->median_ms = out->p90_ms = NG_NO_VALUE;
    out->p95_ms = out->p99_ms = out->mad_ms = NG_NO_VALUE;
    out->srtt_ms = out->rttvar_ms = NG_NO_VALUE;
    if (!s)
        return;

    n = ng_series_collect(s, now, window_ms, tmp);
    out->count = n;
    if (!n)
        return;

    /* min is meaningful as soon as the median gate is met: it is the path
     * baseline hint, and publishing it from two samples would be a guess. */
    if (n >= NG_MIN_MEDIAN) {
        int i, mn = tmp[0];
        for (i = 1; i < (int)n; i++)
            if (tmp[i] < mn) mn = tmp[i];
        out->min_ms = mn;
        out->have_min = true;
        out->median_ms = ng_median_int(tmp, (int)n);
        out->have_median = true;
    }
    if (n >= NG_MIN_P95) {
        int med = out->have_median ? out->median_ms : ng_median_int(tmp, (int)n);
        int dev[NG_RTT_RING];
        uint32_t i;

        out->p90_ms = ng_percentile_int(tmp, (int)n, 90);
        out->p95_ms = ng_percentile_int(tmp, (int)n, 95);
        out->have_p90 = out->have_p95 = true;
        for (i = 0; i < n; i++) {
            int d = tmp[i] - med;
            dev[i] = (d < 0) ? -d : d;
        }
        out->mad_ms = ng_median_int(dev, (int)n);
        out->have_mad = true;
    }
    if (n >= NG_MIN_P99) {
        out->p99_ms = ng_percentile_int(tmp, (int)n, 99);
        out->have_p99 = true;
    }
}

void ng_smoothed_reset(ng_smoothed_t *sm)
{
    if (sm)
        memset(sm, 0, sizeof(*sm));
}

void ng_smoothed_add(ng_smoothed_t *sm, int sample_ms)
{
    if (!sm)
        return;
    if (!sm->have) {
        sm->srtt = (float)sample_ms;
        sm->rttvar = (float)sample_ms / 2.0f;
        sm->have = true;
        return;
    }
    /* RFC 6298 order: RTTVAR uses the OLD srtt, then SRTT is updated. */
    {
        float diff = sm->srtt - (float)sample_ms;
        if (diff < 0) diff = -diff;
        sm->rttvar = 0.75f * sm->rttvar + 0.25f * diff;
        sm->srtt   = 0.875f * sm->srtt + 0.125f * (float)sample_ms;
    }
}

/* ======================================================================
 * 3. Receive health
 * ====================================================================== */

void ng_recv_reset(ng_recv_t *r)
{
    if (!r)
        return;
    memset(r, 0, sizeof(*r));
    r->frame_unit_ms = NG_NO_VALUE;
    r->last_frame_number = -1;
    ng_series_reset(&r->interval);
    ng_series_reset(&r->lateness);
}

/* Beta12.1: forget the learned frame cadence only (a snapshot-rate change).
 * Sequence/loss accounting, periods and counters are untouched. */
void ng_recv_reset_cadence(ng_recv_t *r)
{
    if (!r)
        return;
    ng_series_reset(&r->interval);
    ng_series_reset(&r->lateness);
    r->frame_unit_ms = NG_NO_VALUE;
    r->interval_window_n = 0;
    r->have_last_frame = false;
    r->last_frame_number = -1;
    r->last_frame_arrival = 0;
}

static void ng_recv_close_period(ng_recv_t *r, uint32_t now)
{
    if (!r->current_period)
        return;
    r->period_len[r->period_head] = r->current_period;
    r->period_at[r->period_head] = now;
    r->period_head = (r->period_head + 1u) % NG_LOSS_PERIOD_RING;
    if (r->period_filled < NG_LOSS_PERIOD_RING)
        r->period_filled++;
    if (r->current_period > r->longest_burst)
        r->longest_burst = r->current_period;
    r->current_period = 0;
}

ng_recv_class_t ng_recv_on_admit(ng_recv_t *r, uint32_t now, uint32_t sequence,
                                 bool stall_contaminated)
{
    (void)stall_contaminated;
    ng_recv_class_t cls = NG_RECV_ACCEPTED;

    if (!r)
        return NG_RECV_ACCEPTED;

    if (!r->have_expected) {
        r->have_expected = true;
        r->expected = sequence + 1u;
        r->accepted = ng_sat_add_u64(r->accepted, 1u);
        r->opportunities = ng_sat_add_u64(r->opportunities, 1u);
    } else if (sequence == r->expected) {
        ng_recv_close_period(r, now);
        r->accepted = ng_sat_add_u64(r->accepted, 1u);
        r->opportunities = ng_sat_add_u64(r->opportunities, 1u);
        r->expected = sequence + 1u;
    } else if ((int32_t)(sequence - r->expected) > 0) {
        /* forward jump: the sequences in between are missing */
        uint32_t missing = sequence - r->expected;
        uint32_t i;

        for (i = 0; i < missing; i++) {
            r->current_period++;
            r->missing = ng_sat_add_u64(r->missing, 1u);
            r->opportunities = ng_sat_add_u64(r->opportunities, 1u);
        }
        ng_recv_close_period(r, now);
        r->accepted = ng_sat_add_u64(r->accepted, 1u);
        r->opportunities = ng_sat_add_u64(r->opportunities, 1u);
        r->expected = sequence + 1u;
        cls = NG_RECV_GAP;
    } else {
        /* sequence < expected: either a duplicate or a genuine reorder.
         * A reorder is a sequence we previously counted as missing; a
         * duplicate is one we already accepted.  We cannot distinguish the
         * two without a per-sequence bit, so the conservative rule is:
         * inside the recorded loss window it is a reorder (and it repays one
         * missing count), otherwise it is a duplicate. */
        uint32_t back = r->expected - sequence;
        if (back <= NG_RECV_RING && r->missing) {
            r->reordered = ng_sat_add_u64(r->reordered, 1u);
            r->missing -= 1u;
            r->accepted = ng_sat_add_u64(r->accepted, 1u);
            if (back > r->max_reorder_extent)
                r->max_reorder_extent = back;
            cls = NG_RECV_REORDERED;
        } else {
            r->duplicates = ng_sat_add_u64(r->duplicates, 1u);
            cls = NG_RECV_DUPLICATE;
        }
    }

    r->last_arrival = now;
    return cls;
}

/* One finalized authoritative frame.  DELIBERATELY separate from the
 * sequence machine above: the old seam fed frames through ng_recv_on_admit
 * with a fabricated `expected` sequence, double-advancing the machine — the
 * real next packet then read as a duplicate or a reorder REPAYMENT, silently
 * eating genuine loss (0.0 % on a 340 ms route) and pumping fake reorders
 * (PO, Bugs/1 22:54).  Frames own the cadence and nothing else. */
void ng_recv_on_frame(ng_recv_t *r, uint32_t now, int32_t frame_number,
                      bool stall_contaminated)
{
    if (!r || frame_number < 0)
        return;
    if (r->have_last_frame && r->last_frame_arrival && !stall_contaminated) {
        int32_t fdelta = frame_number - r->last_frame_number;
        uint32_t adelta = ng_elapsed(now, r->last_frame_arrival);
        if (fdelta > 0 && adelta > 0 && adelta < 5000u) {
            int unit = (int)(adelta / (uint32_t)fdelta);
            ng_series_add(&r->interval, now, unit);
            {
                int tmp[NG_RTT_RING];
                uint32_t n = ng_series_collect(&r->interval, now,
                                               NG_WINDOW_BASELINE_MS, tmp);
                r->interval_window_n = n;
                if (n >= NG_MIN_BASELINE_INTERVAL)
                    r->frame_unit_ms = ng_median_int(tmp, (int)n);
            }
            if (r->frame_unit_ms > 0) {
                int64_t expect = (int64_t)r->frame_unit_ms * fdelta;
                int64_t late = (int64_t)adelta - expect;
                ng_series_add(&r->lateness, now,
                              (late > 0) ? (int)late : 0);
            }
        }
    } else if (stall_contaminated) {
        ng_series_exclude(&r->interval, NG_SAMPLE_LOCAL_STALL);
        ng_series_exclude(&r->lateness, NG_SAMPLE_LOCAL_STALL);
    }
    r->last_frame_number = frame_number;
    r->have_last_frame = true;
    r->last_frame_arrival = now;
}

void ng_recv_on_reject(ng_recv_t *r, uint32_t now)
{
    (void)now;
    if (!r)
        return;
    r->rejected = ng_sat_add_u64(r->rejected, 1u);
}

int ng_recv_loss_permille(const ng_recv_t *r)
{
    if (!r || r->opportunities < NG_MIN_LOSS_OPPORTUNITY)
        return NG_NO_VALUE;
    return (int)((r->missing * 1000u) / r->opportunities);
}

int ng_recv_inter_burst(const ng_recv_t *r)
{
    if (!r || r->period_filled < 2u)
        return NG_NO_VALUE;
    {
        uint32_t newest = (r->period_head + NG_LOSS_PERIOD_RING - 1u) % NG_LOSS_PERIOD_RING;
        uint32_t oldest = (r->period_head + NG_LOSS_PERIOD_RING - r->period_filled) % NG_LOSS_PERIOD_RING;
        uint32_t span = ng_elapsed(r->period_at[newest], r->period_at[oldest]);
        return (int)(span / (r->period_filled - 1u));
    }
}

int ng_recv_variation_ms(const ng_recv_t *r, uint32_t now, uint32_t window_ms)
{
    ng_summary_t s;

    if (!r)
        return NG_NO_VALUE;
    ng_series_summarize(&r->lateness, now, window_ms, &s);
    if (!s.have_p95)
        return NG_NO_VALUE;
    return s.p95_ms;
}

/* ======================================================================
 * 4. Local stall detector
 * ====================================================================== */

void ng_stall_reset(ng_stall_t *st)
{
    if (st)
        memset(st, 0, sizeof(*st));
}

static uint32_t ng_stall_threshold(const ng_stall_t *st)
{
    int tmp[NG_STALL_MEDIAN_WINDOW];
    uint32_t i;
    int med;

    if (st->filled < 8u)
        return NG_STALL_FLOOR_MS;
    for (i = 0; i < st->filled; i++)
        tmp[i] = (int)st->frame_ms[i];
    med = ng_median_int(tmp, (int)st->filled);
    if (med < 0)
        med = 0;
    return (4u * (uint32_t)med > NG_STALL_FLOOR_MS)
           ? 4u * (uint32_t)med : NG_STALL_FLOOR_MS;
}

bool ng_stall_on_frame(ng_stall_t *st, uint32_t now, uint32_t frame_ms)
{
    uint32_t threshold;

    if (!st)
        return false;

    threshold = ng_stall_threshold(st);
    st->threshold_ms = threshold;

    if (!st->active) {
        if (frame_ms > threshold) {
            st->active = true;
            st->began_at = now;
            st->worst_ms = frame_ms;
            st->good_run = 0;
            st->stall_count = ng_sat_add_u64(st->stall_count, 1u);
        }
    } else {
        if (frame_ms > st->worst_ms)
            st->worst_ms = frame_ms;
        if (frame_ms * 2u < threshold) {
            st->good_run++;
            if (st->good_run >= NG_STALL_GOOD_RUN) {
                st->active = false;
                st->last_end = now;
                st->stall_total_ms = ng_sat_add_u64(st->stall_total_ms,
                                                    ng_elapsed(now, st->began_at));
                st->good_run = 0;
            }
        } else {
            st->good_run = 0;
        }
    }

    /* The rolling median must describe NORMAL frames, so a frame that is
     * itself part of a stall does not poison the baseline it is compared to. */
    if (!st->active) {
        st->frame_ms[st->head] = frame_ms;
        st->head = (st->head + 1u) % NG_STALL_MEDIAN_WINDOW;
        if (st->filled < NG_STALL_MEDIAN_WINDOW)
            st->filled++;
    }
    return st->active;
}

bool ng_stall_contaminates(const ng_stall_t *st, uint32_t at)
{
    if (!st)
        return false;
    if (st->active)
        return true;
    if (!st->last_end)
        return false;
    return ng_elapsed(at, st->last_end) <= NG_STALL_TAIL_MS;
}

/* ======================================================================
 * 5. Doctor
 * ====================================================================== */

static const char *const ng_diag_names[NG_DIAG_MAX] = {
    "healthy", "high-rtt", "rtt-variation", "cadence-variation",
    "receive-gaps", "server-client-gaps", "reorder", "suppression",
    "reliable-backlog", "local-stall", "command-pacing", "ping-adapt-active",
    "autoport-scan", "jitter-shield", "lab-synthetic", "guardian-incident",
    "insufficient-evidence"
};

const char *ng_diag_name(ng_diag_id_t id)
{
    if ((unsigned)id >= NG_DIAG_MAX)
        return "?";
    return ng_diag_names[id];
}

const char *ng_health_name(ng_health_t h)
{
    switch (h) {
    case NG_HEALTH_NO_DATA:   return "no-data";
    case NG_HEALTH_EXCELLENT: return "excellent";
    case NG_HEALTH_GOOD:      return "good";
    case NG_HEALTH_UNSTABLE:  return "unstable";
    case NG_HEALTH_POOR:      return "poor";
    }
    return "?";
}

const char *ng_confidence_name(ng_confidence_t c)
{
    switch (c) {
    case NG_CONF_UNKNOWN:    return "unknown";
    case NG_CONF_SUGGESTIVE: return "suggestive";
    case NG_CONF_STRONG:     return "strong";
    case NG_CONF_EXACT:      return "exact";
    }
    return "?";
}

int ng_threshold_high_rtt_ms(ng_policy_t p)
{
    switch (p) {
    case NG_POLICY_CAUTIOUS:   return 100;
    case NG_POLICY_BALANCED:   return 80;
    case NG_POLICY_RESPONSIVE: return 60;
    }
    return 80;
}

int ng_threshold_rtt_spread_ms(ng_policy_t p, int median_ms)
{
    int floor_ms, pct;

    /* The absolute floor is what a PLAYER can feel, not what a statistic can
     * detect: on a 14 ms LAN-ish server a 13-16 ms walk with one 8 ms outlier
     * is a perfectly normal link, and calling it «пинг скачет» is noise
     * (PO, Bugs/1 23:42).  A percentile spread only becomes a diagnosis once
     * it is both relatively large AND absolutely felt. */
    switch (p) {
    case NG_POLICY_CAUTIOUS:   floor_ms = 25; pct = 35; break;
    case NG_POLICY_RESPONSIVE: floor_ms = 18; pct = 25; break;
    case NG_POLICY_BALANCED:
    default:                   floor_ms = 20; pct = 30; break;
    }
    if (median_ms < 0)
        median_ms = 0;
    {
        int rel = (median_ms * pct) / 100;
        return (rel > floor_ms) ? rel : floor_ms;
    }
}

int ng_threshold_receive_variation_ms(ng_policy_t p, int frame_unit_ms)
{
    int floor_ms, pct;

    switch (p) {
    case NG_POLICY_CAUTIOUS:   floor_ms = 20; pct = 30; break;
    case NG_POLICY_RESPONSIVE: floor_ms = 10; pct = 20; break;
    case NG_POLICY_BALANCED:
    default:                   floor_ms = 15; pct = 25; break;
    }
    if (frame_unit_ms < 0)
        frame_unit_ms = 0;
    {
        int rel = (frame_unit_ms * pct) / 100;
        return (rel > floor_ms) ? rel : floor_ms;
    }
}

int ng_threshold_gap_permille(ng_policy_t p)
{
    switch (p) {
    case NG_POLICY_CAUTIOUS:   return 20;   /* 2.0 %  */
    case NG_POLICY_RESPONSIVE: return 5;    /* 0.5 %  */
    case NG_POLICY_BALANCED:
    default:                   return 10;   /* 1.0 %  */
    }
}

uint32_t ng_threshold_persistence_ms(ng_policy_t p)
{
    switch (p) {
    case NG_POLICY_CAUTIOUS:   return 10000u;
    case NG_POLICY_RESPONSIVE: return 5000u;
    case NG_POLICY_BALANCED:
    default:                   return 7000u;
    }
}

void ng_doctor_reset(ng_doctor_t *d)
{
    unsigned i;

    if (!d)
        return;
    memset(d, 0, sizeof(*d));
    for (i = 0; i < NG_DIAG_MAX; i++)
        d->diag[i].id = (ng_diag_id_t)i;
    d->health = NG_HEALTH_NO_DATA;
    d->health_confidence = NG_CONF_UNKNOWN;
}

/* One signal update with entry/exit hysteresis.  Exit thresholds are 70 % of
 * entry and must hold for twice the entry persistence (TZ section 10.2). */
static void ng_signal(ng_doctor_t *d, ng_diag_id_t id, uint32_t now,
                      bool entry_condition, bool exit_condition,
                      uint32_t persistence_ms, ng_confidence_t confidence,
                      bool synthetic, int value, const char *evidence)
{
    ng_diagnosis_t *g = &d->diag[id];

    g->id = id;
    if (entry_condition) {
        if (!g->since)
            g->since = now;
        g->last_seen = now;
        g->value = value;
        g->synthetic = synthetic;
        if (evidence) {
            size_t n = strlen(evidence);
            if (n >= NG_TEXT) n = NG_TEXT - 1u;
            memcpy(g->evidence, evidence, n);
            g->evidence[n] = 0;
        }
        if (!g->active && ng_elapsed(now, g->since) >= persistence_ms) {
            g->active = true;
            g->confidence = confidence;
        } else if (g->active) {
            g->confidence = confidence;
        }
        g->decay_until = 0;
    } else if (exit_condition) {
        /* Below the exit threshold: the signal must stay below for twice the
         * entry persistence before the diagnosis clears, and then remains
         * visible for one more persistence window as a decayed incident. */
        if (g->last_seen && ng_elapsed(now, g->last_seen) >= persistence_ms * 2u) {
            if (g->active) {
                g->active = false;
                g->decay_until = now + (d->history_ms ? d->history_ms
                                                      : persistence_ms);
            }
            g->since = 0;
        }
    } else {
        /* Between exit and entry thresholds: hold the current state. */
        if (g->active)
            g->last_seen = now;
    }
    if (!g->active && g->decay_until && now >= g->decay_until)
        g->decay_until = 0;
}

static void ng_exact(ng_doctor_t *d, ng_diag_id_t id, uint32_t now, bool on,
                     bool synthetic, int value, const char *evidence)
{
    ng_diagnosis_t *g = &d->diag[id];

    g->id = id;
    if (on) {
        if (!g->since)
            g->since = now;
        g->active = true;
        g->confidence = NG_CONF_EXACT;
        g->last_seen = now;
        g->value = value;
        g->synthetic = synthetic;
        if (evidence) {
            size_t n = strlen(evidence);
            if (n >= NG_TEXT) n = NG_TEXT - 1u;
            memcpy(g->evidence, evidence, n);
            g->evidence[n] = 0;
        }
        g->decay_until = 0;
    } else {
        g->active = false;
        g->since = 0;
        g->confidence = NG_CONF_UNKNOWN;
    }
}

static bool ng_min_evidence(const ng_doctor_input_t *in)
{
    return in->real.have_median || in->effective.have_median;
}

/* Bounded "<number><tail>" without libc printf, so this translation unit
 * stays trivially portable into the standalone test binary. */
static void ng_fmt_int_text(char *dst, size_t cap, int value, const char *tail)
{
    char num[12];
    size_t p = 0;
    int len = 0;
    unsigned v;
    bool neg = value < 0;

    if (!dst || cap < 2u)
        return;
    v = neg ? (unsigned)(-(long)value) : (unsigned)value;
    if (!v)
        num[len++] = '0';
    while (v && len < 11) { num[len++] = (char)('0' + (v % 10u)); v /= 10u; }
    if (neg && p < cap - 1u)
        dst[p++] = '-';
    while (len > 0 && p < cap - 1u)
        dst[p++] = num[--len];
    while (tail && *tail && p < cap - 1u)
        dst[p++] = *tail++;
    dst[p] = 0;
}

void ng_doctor_evaluate(ng_doctor_t *d, const ng_doctor_input_t *in)
{
    if (d && in)
        d->history_ms = in->history_ms;
    uint32_t now, persist;
    bool any_strong = false, any_suggestive = false, any_critical = false;
    bool any_decay = false;
    unsigned i;

    if (!d || !in)
        return;
    now = in->now;
    persist = ng_threshold_persistence_ms(in->policy);
    d->evaluations++;

    /* ---- exact, non-inferred states first ------------------------- */
    ng_exact(d, NG_DIAG_LAB_SYNTHETIC, now, in->lab_armed, true, 1,
             "Network Lab experiment or drain: impairment below is synthetic");
    ng_exact(d, NG_DIAG_PING_ADAPT_ACTIVE, now, in->ping_adapt_active, false,
             in->ping_adapt_delay_ms, "Ping adaptation is injecting delay");
    ng_exact(d, NG_DIAG_AUTOPORT_SCAN, now, in->autoport_scanning, false, 1,
             "NetAutoPort owns the connection for its scan");
    ng_exact(d, NG_DIAG_JITTER_SHIELD, now, in->jitter_active, false,
             in->jitter_delay_ms, "Jitter Shield adds remote presentation delay");
    ng_exact(d, NG_DIAG_GUARDIAN_INCIDENT, now, in->guardian_incident, false, 1,
             "Connection Guardian incident is open");
    ng_exact(d, NG_DIAG_LOCAL_STALL, now, in->stall_active, false,
             (int)in->stall_worst_ms,
             "Local client frame stall overlaps network timing");
    ng_exact(d, NG_DIAG_SERVER_CLIENT_GAPS, now,
             (in->client_drop_events || in->client_pred_events), in->lab_armed,
             (int)(in->client_drop_events + in->client_pred_events),
             "Q2PRO server reported missing client command packets");
    ng_exact(d, NG_DIAG_RELIABLE_BACKLOG, now,
             (in->reliable_backlog > 0 || in->fragment_pending), false,
             (int)in->reliable_backlog,
             "Reliable message or fragment backlog is pending");
    ng_exact(d, NG_DIAG_COMMAND_PACING, now,
             in->maxpackets_bypassed, false, in->requested_maxpackets,
             "cl_maxpackets is bypassed for fresh commands on this path");

    /* ---- insufficient evidence ------------------------------------ */
    if (!ng_min_evidence(in)) {
        ng_exact(d, NG_DIAG_INSUFFICIENT_EVIDENCE, now, true, false,
                 (int)in->real.count, "Collecting: minimum sample count not met");
        for (i = 0; i < NG_DIAG_MAX; i++) {
            switch ((ng_diag_id_t)i) {
            case NG_DIAG_HIGH_RTT:
            case NG_DIAG_RTT_VARIATION:
            case NG_DIAG_CADENCE_VARIATION:
            case NG_DIAG_RECEIVE_GAPS:
            case NG_DIAG_REORDER:
            case NG_DIAG_SUPPRESSION:
            case NG_DIAG_HEALTHY:
                d->diag[i].active = false;
                d->diag[i].since = 0;
                break;
            default:
                break;
            }
        }
        d->health = NG_HEALTH_NO_DATA;
        d->health_confidence = NG_CONF_EXACT;
        d->synthetic_banner = in->lab_armed;
        return;
    }
    ng_exact(d, NG_DIAG_INSUFFICIENT_EVIDENCE, now, false, false, 0, NULL);

    /* ---- measured, threshold-driven families ---------------------- */
    if (in->real.have_median) {
        int entry = ng_threshold_high_rtt_ms(in->policy);
        int exit_thr = (entry * 70) / 100;
        int median = in->real.median_ms;
        char ev[NG_TEXT];

        ng_fmt_int_text(ev, sizeof(ev), median, " ms stable median real RTT");
        ng_signal(d, NG_DIAG_HIGH_RTT, now,
                  median >= entry, median < exit_thr, persist,
                  in->real.have_p95 ? NG_CONF_STRONG : NG_CONF_SUGGESTIVE,
                  false, median, ev);
    }

    if (in->real.have_p95 && in->real.have_median) {
        int spread = in->real.p95_ms - in->real.median_ms;
        int entry = ng_threshold_rtt_spread_ms(in->policy, in->real.median_ms);
        int exit_thr = (entry * 70) / 100;
        ng_signal(d, NG_DIAG_RTT_VARIATION, now,
                  spread >= entry, spread < exit_thr, persist,
                  NG_CONF_STRONG, in->lab_armed, spread,
                  "p95 minus median real RTT exceeds the policy spread");
    }

    if (in->receive_variation_ms != NG_NO_VALUE && in->frame_unit_ms > 0) {
        int entry = ng_threshold_receive_variation_ms(in->policy, in->frame_unit_ms);
        int exit_thr = (entry * 70) / 100;
        ng_signal(d, NG_DIAG_CADENCE_VARIATION, now,
                  in->receive_variation_ms >= entry,
                  in->receive_variation_ms < exit_thr, persist,
                  in->stall_active ? NG_CONF_SUGGESTIVE : NG_CONF_STRONG,
                  in->lab_armed, in->receive_variation_ms,
                  in->stall_active
                    ? "Local frame stall overlaps this cadence variation"
                    : "Authoritative arrivals deviate from the server cadence");
    }

    if (in->loss_permille != NG_NO_VALUE) {
        int entry = ng_threshold_gap_permille(in->policy);
        int exit_thr = (entry * 70) / 100;
        bool burst = (in->longest_burst >= 2u);
        ng_signal(d, NG_DIAG_RECEIVE_GAPS, now,
                  (in->loss_permille >= entry) || burst,
                  (in->loss_permille < exit_thr) && !burst, persist,
                  in->stall_active ? NG_CONF_SUGGESTIVE : NG_CONF_STRONG,
                  in->lab_armed, in->loss_permille,
                  burst ? "Consecutive receive-sequence gaps: burst loss"
                        : "Downstream receive-sequence gap ratio above policy");
    }

    if (in->opportunities >= NG_MIN_LOSS_OPPORTUNITY) {
        int permille = (int)((in->reordered * 1000u) / in->opportunities);
        int rejected_permille = (int)((in->rejected * 1000u) / in->opportunities);
        bool derived = (permille >= 5);
        bool refused = (in->reordered == 0u && rejected_permille >= 5);
        /* A netchan refusal proves "duplicate or reorder" and nothing more,
         * so it can only ever be Suggestive.  Upgrading it to Strong would be
         * exactly the invented certainty this contract forbids. */
        ng_signal(d, NG_DIAG_REORDER, now,
                  derived || refused,
                  permille < 3 && rejected_permille < 3, persist,
                  derived ? NG_CONF_STRONG : NG_CONF_SUGGESTIVE,
                  in->lab_armed, derived ? permille : rejected_permille,
                  derived
                    ? "Late packets arrive out of order; this is not loss"
                    : "The netchan refused datagrams: duplicate or reorder, not distinguishable");
    }

    ng_signal(d, NG_DIAG_SUPPRESSION, now,
              in->suppressed_events > 0, in->suppressed_events == 0, persist,
              NG_CONF_SUGGESTIVE, false, (int)in->suppressed_events,
              "Server frame was suppressed; rate versus fragment is not proven");

    /* ---- aggregate health ----------------------------------------- */
    for (i = 0; i < NG_DIAG_MAX; i++) {
        const ng_diagnosis_t *g = &d->diag[i];
        if (i == NG_DIAG_HEALTHY || i == NG_DIAG_INSUFFICIENT_EVIDENCE)
            continue;
        if (i == NG_DIAG_PING_ADAPT_ACTIVE || i == NG_DIAG_JITTER_SHIELD ||
            i == NG_DIAG_LAB_SYNTHETIC || i == NG_DIAG_AUTOPORT_SCAN ||
            i == NG_DIAG_COMMAND_PACING)
            continue;   /* informational, not a fault */
        if (g->active) {
            if (g->synthetic)
                continue;   /* synthetic never drives the real health grade */
            if (g->confidence >= NG_CONF_STRONG)
                any_strong = true;
            else
                any_suggestive = true;
            if (i == NG_DIAG_GUARDIAN_INCIDENT ||
                (i == NG_DIAG_RECEIVE_GAPS && in->longest_burst >= 2u))
                any_critical = true;
        } else if (g->decay_until && now < g->decay_until) {
            any_decay = true;
        }
    }

    if (any_critical)
        d->health = NG_HEALTH_POOR;
    else if (any_strong)
        d->health = NG_HEALTH_UNSTABLE;
    else if (any_suggestive || any_decay)
        d->health = NG_HEALTH_GOOD;
    else
        d->health = NG_HEALTH_EXCELLENT;

    d->health_confidence = in->real.have_p95 ? NG_CONF_STRONG : NG_CONF_SUGGESTIVE;
    d->synthetic_banner = in->lab_armed;
    ng_exact(d, NG_DIAG_HEALTHY, now, d->health == NG_HEALTH_EXCELLENT, false, 0,
             "No active problem in the current evidence window");
}

/* ======================================================================
 * 6. Recommendations
 * ====================================================================== */

bool ng_control_automatic_allowed(ng_control_t c)
{
    switch (c) {
    /* The Guardian is deliberately ABSENT: it is a permission-gated safety
     * controller with its own arbiter (NG_Guardian_Tick), not a generic
     * recommendation/RTT experiment (corrective TZ 4.3). */
    case NG_CTRL_LAGHAX_ADAPTIVE:
    case NG_CTRL_PACKETDUP:
    case NG_CTRL_JITTER_SHIELD:
    case NG_CTRL_AUTOPORT_NEXT_CONNECT:
        return true;
    default:
        return false;
    }
}

bool ng_control_guided_allowed(ng_control_t c)
{
    switch (c) {
    case NG_CTRL_NONE:
    case NG_CTRL_COUNT:
        return false;
    /* Subjective feel and Ping adaptation target are never applied by the
     * product, only explained (TZ 12.1 / 29). */
    case NG_CTRL_FIXEDMOVE:
    case NG_CTRL_MOVEMENT_FEEL:
    case NG_CTRL_PREDICT_MODE:
    case NG_CTRL_PING_ADAPT:
    case NG_CTRL_AUTOPORT_FULL_SCAN:
        return false;
    default:
        return true;
    }
}

bool ng_control_persistable(ng_control_t c)
{
    /* Only values that are ordinary user settings may ever be written by an
     * explicit Keep.  Transient session intents are not persistable. */
    switch (c) {
    case NG_CTRL_LAGHAX_ADAPTIVE:
    case NG_CTRL_PACKETDUP:
    case NG_CTRL_JITTER_SHIELD:
    case NG_CTRL_RATE:
    case NG_CTRL_UPDATERATE:
    case NG_CTRL_MAXPACKETS:
    case NG_CTRL_BATCHCMDS:
    case NG_CTRL_INSTANTPACKET:
        return true;
    default:
        return false;
    }
}

const char *ng_control_cvar(ng_control_t c)
{
    switch (c) {
    case NG_CTRL_LAGHAX_ADAPTIVE:        return "cl_laghax";
    case NG_CTRL_PACKETDUP:              return "cl_packetdup";
    case NG_CTRL_JITTER_SHIELD:          return "cl_network_god_jitter_shield";
    case NG_CTRL_AUTOPORT_NEXT_CONNECT:  return "";   /* transient intent */
    case NG_CTRL_GUARDIAN:               return "cl_network_god_guardian";
    case NG_CTRL_RATE:                   return "rate";
    case NG_CTRL_UPDATERATE:             return "cl_updaterate";
    case NG_CTRL_MAXPACKETS:             return "cl_maxpackets";
    case NG_CTRL_BATCHCMDS:              return "cl_batchcmds";
    case NG_CTRL_INSTANTPACKET:          return "cl_instantpacket";
    case NG_CTRL_FIXEDMOVE:              return "cl_fixedmove";
    case NG_CTRL_MOVEMENT_FEEL:          return "cl_movement_feel_mode";
    case NG_CTRL_PREDICT_MODE:           return "cl_predict_move_mode";
    case NG_CTRL_PING_ADAPT:             return "cl_ping_adapt";
    case NG_CTRL_AUTOPORT_FULL_SCAN:     return "cl_net_clientport_autoprobe";
    default:                             return "";
    }
}

void ng_plan_reset(ng_plan_t *p)
{
    if (!p)
        return;
    memset(p, 0, sizeof(*p));
    p->next_id = 1u;
}

static void ng_copy_text(char *dst, size_t cap, const char *src)
{
    size_t n;

    if (!dst || !cap)
        return;
    if (!src) { dst[0] = 0; return; }
    n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static ng_recommendation_t *ng_plan_push(ng_plan_t *p, ng_control_t c,
                                         ng_diag_id_t problem,
                                         ng_confidence_t conf,
                                         const ng_plan_input_t *in,
                                         int requested, int proposed)
{
    ng_recommendation_t *r;

    if (p->count >= NG_PLAN_MAX)
        return NULL;
    r = &p->item[p->count++];
    memset(r, 0, sizeof(*r));
    r->id = p->next_id++;
    r->generation = in->generation;
    r->control = c;
    r->problem = problem;
    r->confidence = conf;
    r->requested_value = requested;
    r->proposed_value = proposed;
    r->may_guided = ng_control_guided_allowed(c);
    r->may_automatic = ng_control_automatic_allowed(c);
    r->may_persist = ng_control_persistable(c);
    r->settle_ms = 5000u;
    r->verify_ms = 15000u;
    r->eligible = true;
    return r;
}

bool ng_plan_automatic_admits(ng_control_t c, const ng_doctor_t *d,
                              const ng_plan_input_t *in, char *why,
                              size_t why_size)
{
    if (why && why_size)
        why[0] = 0;

    if (!ng_control_automatic_allowed(c)) {
        ng_copy_text(why, why_size, "control is not on the automatic allowlist");
        return false;
    }
    if (in->demo || in->loading) {
        ng_copy_text(why, why_size, "demo or loading");
        return false;
    }
    if (in->lab_armed) {
        ng_copy_text(why, why_size, "Network Lab is armed: dry run only");
        return false;
    }
    if (in->autoport_scanning) {
        ng_copy_text(why, why_size, "NetAutoPort scan owns the connection");
        return false;
    }
    if (in->stall_active) {
        ng_copy_text(why, why_size, "local client stall");
        return false;
    }

    switch (c) {
    case NG_CTRL_LAGHAX_ADAPTIVE: {
        const ng_diagnosis_t *rtt = &d->diag[NG_DIAG_RTT_VARIATION];
        const ng_diagnosis_t *cad = &d->diag[NG_DIAG_CADENCE_VARIATION];
        const ng_diagnosis_t *gap = &d->diag[NG_DIAG_RECEIVE_GAPS];
        bool strong = (rtt->active && rtt->confidence >= NG_CONF_STRONG && !rtt->synthetic)
                   || (cad->active && cad->confidence >= NG_CONF_STRONG && !cad->synthetic)
                   || (gap->active && gap->confidence >= NG_CONF_STRONG && !gap->synthetic);

        if (!in->perm_laghax) { ng_copy_text(why, why_size, "permission disabled"); return false; }
        if (in->requested_laghax > 1) { ng_copy_text(why, why_size, "already Adaptive"); return false; }
        if (!in->working_ready) { ng_copy_text(why, why_size, "working-window baseline missing"); return false; }
        if (!strong) { ng_copy_text(why, why_size, "no persistent Strong non-synthetic diagnosis"); return false; }
        if (in->laghax_corrections_10s < 3) { ng_copy_text(why, why_size, "fewer than three corrections in 10 s"); return false; }
        if (in->teleport_or_respawn) { ng_copy_text(why, why_size, "teleport or respawn"); return false; }
        return true;
    }
    case NG_CTRL_PACKETDUP: {
        uint32_t overhead;

        if (!in->perm_packetdup) { ng_copy_text(why, why_size, "permission disabled"); return false; }
        if (!in->q2pro_protocol || !in->packetdup_path_active) {
            ng_copy_text(why, why_size, "batched packetdup path is not proven active");
            return false;
        }
        if (in->requested_packetdup >= in->protocol_packetdup_max) {
            ng_copy_text(why, why_size, "already at the protocol maximum");
            return false;
        }
        if (!(in->client_pred_events >= 2 ||
              (in->client_pred_events >= 1 && in->client_drop_events >= 3))) {
            ng_copy_text(why, why_size, "insufficient FF_CLIENTPRED/FF_CLIENTDROP evidence");
            return false;
        }
        /* A SECOND step (requested >= 1) needs 60 continuous healthy seconds
         * — max of the fixed floor and the configured cooldown, CONSUMED
         * here rather than write-only (C3). */
        if (in->requested_packetdup >= 1) {
            uint32_t need = in->healthy_cooldown_ms > 60000u
                          ? in->healthy_cooldown_ms : 60000u;
            if (in->healthy_streak_ms < need) {
                ng_copy_text(why, why_size,
                             "a second step needs 60 continuous healthy seconds");
                return false;
            }
        }
        if (d->diag[NG_DIAG_SUPPRESSION].active ||
            d->diag[NG_DIAG_RELIABLE_BACKLOG].active) {
            ng_copy_text(why, why_size, "suppression or reliable backlog is present");
            return false;
        }
        if (in->requested_packetdup < 0) { ng_copy_text(why, why_size, "unknown packetdup"); return false; }
        if (!in->outgoing_cmd_payload_per_sec || !in->outgoing_bytes_per_sec) {
            ng_copy_text(why, why_size, "outgoing command payload is not measured yet");
            return false;
        }
        /* One redundancy step adds ONE command frame, not a whole datagram:
         * the netchan header, checksum and reliable data are not duplicated.
         * `rate` is a server-to-client budget and is deliberately NOT used. */
        overhead = in->outgoing_cmd_payload_per_sec /
                   (uint32_t)(in->requested_packetdup + 1);
        if (overhead * 100u > in->outgoing_bytes_per_sec * 35u) {
            ng_copy_text(why, why_size, "one more copy exceeds the 35 % overhead guard");
            return false;
        }
        if (in->outgoing_bytes_per_sec + overhead > 32u * 1024u) {
            ng_copy_text(why, why_size, "outgoing traffic would exceed 32 KiB/s");
            return false;
        }
        return true;
    }
    case NG_CTRL_JITTER_SHIELD: {
        const ng_diagnosis_t *cad = &d->diag[NG_DIAG_CADENCE_VARIATION];

        if (!in->perm_jitter) { ng_copy_text(why, why_size, "permission disabled"); return false; }
        if (!(cad->active && cad->confidence >= NG_CONF_STRONG && !cad->synthetic)) {
            ng_copy_text(why, why_size, "no Strong receive-variation diagnosis");
            return false;
        }
        if (in->valid_intervals < NG_MIN_P95) {
            ng_copy_text(why, why_size, "fewer than 32 valid authoritative intervals");
            return false;
        }
        if (in->jitter_candidate_ms < 5) {
            ng_copy_text(why, why_size, "candidate buffer below 5 ms");
            return false;
        }
        return true;
    }
    case NG_CTRL_AUTOPORT_NEXT_CONNECT:
        if (!in->autoport_master_on) {
            ng_copy_text(why, why_size, "the AutoPort module is switched off");
            return false;
        }
        if (!in->perm_autoport) { ng_copy_text(why, why_size, "permission disabled"); return false; }
        if (in->strong_instability_ms < 60000u) {
            ng_copy_text(why, why_size, "less than 60 s of Strong path instability");
            return false;
        }
        if (d->diag[NG_DIAG_LOCAL_STALL].active ||
            d->diag[NG_DIAG_SUPPRESSION].active) {
            ng_copy_text(why, why_size, "a local or suppression explanation exists");
            return false;
        }
        if (in->autoport_scanned_this_session) {
            ng_copy_text(why, why_size, "this endpoint was already scanned this session");
            return false;
        }
        return true;
    default:
        ng_copy_text(why, why_size, "control is not automatic");
        return false;
    }
}

void ng_plan_build(ng_plan_t *p, const ng_doctor_t *d,
                   const ng_plan_input_t *in)
{
    uint32_t keep_next;

    if (!p || !d || !in)
        return;
    keep_next = p->next_id ? p->next_id : 1u;
    memset(p->item, 0, sizeof(p->item));
    p->count = 0;
    p->next_id = keep_next;

    if (!in->baseline_ready)
        return;

    /* LagHax Adaptive */
    if (in->requested_laghax <= 1 &&
        (d->diag[NG_DIAG_RTT_VARIATION].active ||
         d->diag[NG_DIAG_CADENCE_VARIATION].active ||
         d->diag[NG_DIAG_RECEIVE_GAPS].active)) {
        ng_recommendation_t *r = ng_plan_push(p, NG_CTRL_LAGHAX_ADAPTIVE,
                                              NG_DIAG_RTT_VARIATION,
                                              NG_CONF_STRONG, in,
                                              in->requested_laghax, 2);
        if (r) {
            r->settle_ms = 5000u;
            r->verify_ms = 15000u;
            r->eligible = ng_plan_automatic_admits(NG_CTRL_LAGHAX_ADAPTIVE, d, in,
                                                   r->why_ineligible,
                                                   sizeof(r->why_ineligible));
        }
    }

    /* Q2PRO command redundancy */
    if (in->q2pro_protocol && d->diag[NG_DIAG_SERVER_CLIENT_GAPS].active) {
        ng_recommendation_t *r = ng_plan_push(p, NG_CTRL_PACKETDUP,
                                              NG_DIAG_SERVER_CLIENT_GAPS,
                                              NG_CONF_EXACT, in,
                                              in->requested_packetdup,
                                              in->requested_packetdup + 1);
        if (r) {
            r->settle_ms = 5000u;
            r->verify_ms = 20000u;
            r->eligible = ng_plan_automatic_admits(NG_CTRL_PACKETDUP, d, in,
                                                   r->why_ineligible,
                                                   sizeof(r->why_ineligible));
        }
    }

    /* Jitter Shield */
    if (d->diag[NG_DIAG_CADENCE_VARIATION].active) {
        ng_recommendation_t *r = ng_plan_push(p, NG_CTRL_JITTER_SHIELD,
                                              NG_DIAG_CADENCE_VARIATION,
                                              NG_CONF_STRONG, in, 0,
                                              ng_clamp_int(in->jitter_candidate_ms,
                                                           0, in->jitter_max_ms));
        if (r)
            r->eligible = ng_plan_automatic_admits(NG_CTRL_JITTER_SHIELD, d, in,
                                                   r->why_ineligible,
                                                   sizeof(r->why_ineligible));
    }

    /* Next-connect AutoPort.  Pushed ONLY while the user's own module
     * switch is on: proposing (or forcing) a feature the player explicitly
     * disabled overrides their choice (PO 2026-08-02). */
    if (in->autoport_master_on && in->strong_instability_ms >= 60000u) {
        ng_recommendation_t *r = ng_plan_push(p, NG_CTRL_AUTOPORT_NEXT_CONNECT,
                                              NG_DIAG_RTT_VARIATION,
                                              NG_CONF_SUGGESTIVE, in, 0, 1);
        if (r)
            r->eligible = ng_plan_automatic_admits(NG_CTRL_AUTOPORT_NEXT_CONNECT,
                                                   d, in, r->why_ineligible,
                                                   sizeof(r->why_ineligible));
    }
}

/* ======================================================================
 * 7. Safety Governor
 * ====================================================================== */

const char *ng_gov_state_name(ng_gov_state_t s)
{
    switch (s) {
    case NG_GOV_OFF:                  return "off";
    case NG_GOV_BASELINING:           return "baselining";
    case NG_GOV_OBSERVING:            return "observing";
    case NG_GOV_PLAN_READY:           return "plan-ready";
    case NG_GOV_WAITING_CONFIRMATION: return "waiting-confirmation";
    case NG_GOV_APPLYING:             return "applying";
    case NG_GOV_SETTLING:             return "settling";
    case NG_GOV_VERIFYING:            return "verifying";
    case NG_GOV_STABLE:               return "stable";
    case NG_GOV_ROLLING_BACK:         return "rolling-back";
    case NG_GOV_COOLDOWN:             return "cooldown";
    case NG_GOV_SUSPENDED:            return "suspended";
    }
    return "?";
}

void ng_gov_reset(ng_governor_t *g)
{
    if (!g)
        return;
    memset(g, 0, sizeof(*g));
    g->state = NG_GOV_OFF;
    g->last_verdict = NG_VERIFY_PENDING;
}

static void ng_gov_enter(ng_governor_t *g, ng_gov_state_t s, uint32_t now,
                         const char *reason)
{
    g->state = s;
    g->state_since = now;
    if (reason)
        ng_copy_text(g->last_reason, sizeof(g->last_reason), reason);
}

static void ng_gov_release(ng_governor_t *g, uint32_t now, const char *reason)
{
    memset(&g->lease, 0, sizeof(g->lease));
    g->lease.state = NG_LEASE_FREE;
    memset(&g->pending, 0, sizeof(g->pending));
    ng_gov_enter(g, NG_GOV_COOLDOWN, now, reason);
}

/* Copy the selected recommendation into governor-owned frozen state.  The
 * display plan may be rebuilt on the very next tick; this copy is what the
 * rest of the cycle acts on. */
static void ng_gov_freeze(ng_governor_t *g, const ng_recommendation_t *r,
                          const ng_gov_input_t *in)
{
    memset(&g->pending, 0, sizeof(g->pending));
    g->pending.valid = true;
    g->pending.action_id = ++g->action_seq;
    /* One-shot nonce: unique per selection, never zero. */
    g->pending.token = (g->action_seq << 8) ^ (in->now | 1u);
    g->pending.generation = in->generation;
    g->pending.endpoint_hash = in->endpoint_hash;
    g->pending.protocol = in->protocol;
    g->pending.control = r->control;
    g->pending.problem = r->problem;
    g->pending.confidence = r->confidence;
    g->pending.requested_value = r->requested_value;
    g->pending.proposed_value = r->proposed_value;
    g->pending.may_persist = r->may_persist;
    g->pending.settle_ms = r->settle_ms;
    g->pending.verify_ms = r->verify_ms;
}

/* A pending (not yet applied) action must match the CURRENT identity and
 * context on every tick; anything stale cancels safely (TZ 4.4). */
static bool ng_gov_pending_valid(const ng_governor_t *g,
                                 const ng_gov_input_t *in)
{
    if (!g->pending.valid)
        return false;
    if (g->pending.generation != in->generation ||
        g->pending.endpoint_hash != in->endpoint_hash ||
        g->pending.protocol != in->protocol)
        return false;
    if (in->requested_now_valid &&
        in->requested_now != g->pending.requested_value)
        return false;    /* the player edited the setting themselves */
    return true;
}

void ng_gov_tick(ng_governor_t *g, const ng_gov_input_t *in,
                 const ng_plan_t *plan)
{
    uint32_t now;

    if (!g || !in)
        return;
    now = in->now;

    /* Mode 0/1 never holds a lease and never acts. */
    if (in->mode <= 1) {
        if (g->lease.state == NG_LEASE_HELD)
            ng_gov_release(g, now, "mode no longer permits actions");
        if (g->state != NG_GOV_OFF)
            ng_gov_enter(g, NG_GOV_OFF, now, "mode off or diagnosis only");
        g->baseline_since = 0;
        return;
    }

    /* Identity is mandatory.  Anything unknown rolls back and fails open. */
    if (!in->identity_valid ||
        (g->lease.state == NG_LEASE_HELD &&
         (g->lease.generation != in->generation ||
          g->lease.endpoint_hash != in->endpoint_hash ||
          g->lease.protocol != in->protocol))) {
        if (g->lease.state == NG_LEASE_HELD) {
            g->actions_rolled_back++;
            ng_gov_enter(g, NG_GOV_ROLLING_BACK, now, "identity changed");
            memset(&g->lease, 0, sizeof(g->lease));
        }
        if (!in->identity_valid) {
            ng_gov_enter(g, NG_GOV_SUSPENDED, now, "connection identity unknown");
            g->baseline_since = 0;
            return;
        }
    }

    if (in->undo_requested && g->lease.state == NG_LEASE_HELD) {
        g->actions_rolled_back++;
        ng_gov_release(g, now, "undo requested");
        g->cooldown_until = now;    /* undo does not punish the user */
        return;
    }

    /* A live player edit of the experiment's own setting cancels the
     * experiment and honors the NEW request; the stale pre-edit value is
     * never restored (TZ 4.1). */
    if (g->lease.state == NG_LEASE_HELD && in->requested_now_valid &&
        in->requested_now != g->lease.baseline_value) {
        g->actions_rolled_back++;
        ng_gov_release(g, now, "player changed the setting");
        return;
    }

    if (!in->may_act && g->state != NG_GOV_SUSPENDED &&
        g->lease.state != NG_LEASE_HELD) {
        ng_gov_enter(g, NG_GOV_SUSPENDED, now, "context forbids actions");
        return;
    }

    switch (g->state) {
    case NG_GOV_OFF:
    case NG_GOV_SUSPENDED:
        if (in->may_act && in->identity_valid) {
            g->baseline_since = now;
            ng_gov_enter(g, NG_GOV_BASELINING, now, "collecting baseline");
        }
        break;

    case NG_GOV_BASELINING:
        if (!g->baseline_since)
            g->baseline_since = now;
        if (in->baseline_ready &&
            ng_elapsed(now, g->baseline_since) >= in->observe_sec * 1000u)
            ng_gov_enter(g, NG_GOV_OBSERVING, now, "baseline ready");
        break;

    case NG_GOV_OBSERVING:
        if (now < g->cooldown_until) {
            ng_gov_enter(g, NG_GOV_COOLDOWN, now, "cooldown");
            break;
        }
        if (plan && plan->count) {
            uint32_t i;
            for (i = 0; i < plan->count; i++) {
                const ng_recommendation_t *r = &plan->item[i];
                if (r->generation != in->generation)
                    continue;
                /* Selection is the LAST plan read of this cycle: the complete
                 * recommendation is frozen here (C1). */
                if (in->mode == 3 && r->may_automatic && r->eligible) {
                    ng_gov_freeze(g, r, in);
                    ng_gov_enter(g, NG_GOV_PLAN_READY, now, "automatic plan ready");
                    break;
                }
                if (in->mode == 2 && r->may_guided && r->eligible) {
                    ng_gov_freeze(g, r, in);
                    ng_gov_enter(g, NG_GOV_PLAN_READY, now, "guided plan ready");
                    break;
                }
            }
        }
        break;

    case NG_GOV_PLAN_READY:
        if (!ng_gov_pending_valid(g, in)) {
            memset(&g->pending, 0, sizeof(g->pending));
            ng_gov_enter(g, NG_GOV_OBSERVING, now, "pending action invalidated");
            break;
        }
        if (in->mode == 2) {
            ng_gov_enter(g, NG_GOV_WAITING_CONFIRMATION, now,
                         "waiting for the player to confirm");
        } else if (in->mode == 3) {
            ng_gov_enter(g, NG_GOV_APPLYING, now, "applying automatic action");
        }
        break;

    case NG_GOV_WAITING_CONFIRMATION:
        if (!ng_gov_pending_valid(g, in)) {
            memset(&g->pending, 0, sizeof(g->pending));
            ng_gov_enter(g, NG_GOV_OBSERVING, now, "pending action invalidated");
            break;
        }
        /* The confirmation is a TOKEN bound to the frozen action, not a row
         * number: a stale click can never apply a different action. */
        if (in->confirm_token && in->confirm_token == g->pending.token)
            ng_gov_enter(g, NG_GOV_APPLYING, now, "player confirmed");
        else if (in->confirm_token)
            ng_copy_text(g->last_reason, sizeof(g->last_reason),
                         "stale confirmation refused");
        break;

    case NG_GOV_APPLYING: {
        /* The plan is NOT consulted here: the frozen action is the entire
         * authority (C1).  It is revalidated one final time. */
        if (!ng_gov_pending_valid(g, in)) {
            memset(&g->pending, 0, sizeof(g->pending));
            ng_gov_release(g, now, "action invalidated before apply");
            break;
        }
        /* AutoPort owns an intent lifecycle, never settle/verify RTT states
         * (corrective TZ 4.3/6.4): arm the one-shot intent and cool down. */
        if (g->pending.control == NG_CTRL_AUTOPORT_NEXT_CONNECT) {
            g->autoport_intent_requested = true;
            g->actions_applied++;
            g->pending.token = 0;
            memset(&g->pending, 0, sizeof(g->pending));
            g->cooldown_until = now + in->cooldown_sec * 1000u;
            ng_gov_enter(g, NG_GOV_COOLDOWN, now,
                         "autoport intent armed for the next connect");
            break;
        }
        g->lease.state = NG_LEASE_HELD;
        g->lease.generation = g->pending.generation;
        g->lease.endpoint_hash = g->pending.endpoint_hash;
        g->lease.protocol = g->pending.protocol;
        g->lease.control = g->pending.control;
        g->lease.plan_id = g->pending.action_id;
        g->lease.baseline_value = g->pending.requested_value;
        g->lease.effective_value = g->pending.proposed_value;
        /* Per-control baselines (C2): each family verifies by its own
         * evidence, captured at the moment of application. */
        switch (g->pending.control) {
        case NG_CTRL_LAGHAX_ADAPTIVE:
            g->verify_before = in->lh_corr_p95;
            g->verify_before2 = in->lh_hard_snaps_10s;
            g->verify_guard2_before = in->lh_debt;
            break;
        case NG_CTRL_PACKETDUP:
            g->verify_before = (int)in->pd_gap_events;
            g->verify_before2 = 0;
            g->verify_pd_packets_before = in->pd_out_packets;
            break;
        case NG_CTRL_JITTER_SHIELD:
            g->verify_before = in->js_disc_events;
            g->verify_before2 = in->js_cadence_var_ms;
            break;
        default:
            g->verify_before = in->metric_now;
            break;
        }
        g->verify_guard_before = in->guard_now;
        g->settle_deadline = now + g->pending.settle_ms;
        g->verify_deadline = g->settle_deadline + g->pending.verify_ms;
        g->stable_exit_since = 0;
        g->actions_applied++;
        g->last_verdict = NG_VERIFY_PENDING;
        g->pending.token = 0;       /* the confirm token is consumed */
        ng_gov_enter(g, NG_GOV_SETTLING, now, "settling after apply");
        break;
    }

    case NG_GOV_SETTLING:
        if (in->fault_injected) {
            g->actions_rolled_back++;
            ng_gov_enter(g, NG_GOV_ROLLING_BACK, now, "fault during settle");
            break;
        }
        if (now >= g->settle_deadline)
            ng_gov_enter(g, NG_GOV_VERIFYING, now, "verifying");
        break;

    case NG_GOV_VERIFYING:
        if (in->fault_injected) {
            g->actions_rolled_back++;
            ng_gov_enter(g, NG_GOV_ROLLING_BACK, now, "fault during verify");
            break;
        }
        if (now >= g->verify_deadline) {
            /* Per-control verdicts (C2): the generic real-RTT rule cannot
             * verify packetdup, jitter or laghax. */
            int before = g->verify_before, after;
            bool guard_ok = (in->guard_now <= g->verify_guard_before +
                                              (g->verify_guard_before / 10));
            bool improved = false, worse = false, window_open = false;

            switch (g->lease.control) {
            case NG_CTRL_LAGHAX_ADAPTIVE:
                after = in->lh_corr_p95;
                if (in->lh_debt > g->verify_guard2_before +
                                  (g->verify_guard2_before / 10) + 1)
                    guard_ok = false;   /* prediction debt regressed */
                improved = (before > 0 && after * 100 <= before * 85) ||
                           (g->verify_before2 > 0 &&
                            in->lh_hard_snaps_10s * 2 <= g->verify_before2);
                worse = before > 0 && after > before;
                break;
            case NG_CTRL_PACKETDUP:
                /* The window is the LATER of 20 s and 100 outgoing packets. */
                if (in->pd_out_packets - g->verify_pd_packets_before < 100u) {
                    g->verify_deadline = now + 1000u;
                    window_open = true;
                    break;
                }
                after = (int)in->pd_gap_events;
                if (in->pd_suppression_or_backlog)
                    guard_ok = false;
                improved = after == 0 || (before > 0 && after * 2 <= before);
                worse = after > before;
                break;
            case NG_CTRL_JITTER_SHIELD:
                after = in->js_disc_events;
                improved = before > 0 && after * 100 <= before * 85;
                worse = after > before;
                break;
            default:
                after = in->metric_now;
                improved = before > 0 && after * 100 <= before * 85;
                worse = before > 0 && after > before;
                break;
            }
            if (window_open)
                break;              /* the packetdup window was extended */
            if (!guard_ok) {
                g->last_verdict = NG_VERIFY_GUARD_REGRESSED;
                g->actions_rolled_back++;
                ng_gov_enter(g, NG_GOV_ROLLING_BACK, now, "hard guard regressed");
            } else if (improved) {
                g->last_verdict = NG_VERIFY_IMPROVED;
                ng_gov_enter(g, NG_GOV_STABLE, now, "verified improvement");
            } else if (worse) {
                g->last_verdict = NG_VERIFY_WORSE;
                g->actions_rolled_back++;
                ng_gov_enter(g, NG_GOV_ROLLING_BACK, now, "metric worsened");
            } else {
                g->last_verdict = NG_VERIFY_NEUTRAL;
                g->actions_rolled_back++;
                ng_gov_enter(g, NG_GOV_ROLLING_BACK, now,
                             "improvement did not exceed measurement noise");
            }
        }
        break;

    case NG_GOV_STABLE:
        /* The override stays until identity change, undo, mode change or a
         * later diagnosis removes its justification.  The Jitter Shield
         * additionally RELEASES itself once the cadence evidence stays below
         * the exit threshold (70 % of its entry level) for twice the entry
         * persistence (corrective TZ 4.3). */
        if (g->lease.control == NG_CTRL_JITTER_SHIELD &&
            g->verify_before2 > 0 && in->js_exit_hold_ms) {
            if (in->js_cadence_var_ms * 100 < g->verify_before2 * 70) {
                if (!g->stable_exit_since)
                    g->stable_exit_since = now;
                else if (ng_elapsed(now, g->stable_exit_since) >=
                         in->js_exit_hold_ms) {
                    ng_gov_release(g, now, "jitter no longer needed");
                    g->cooldown_until = now;    /* expiry is not a failure */
                    break;
                }
            } else {
                g->stable_exit_since = 0;
            }
        }
        break;

    case NG_GOV_ROLLING_BACK:
        memset(&g->lease, 0, sizeof(g->lease));
        memset(&g->pending, 0, sizeof(g->pending));
        g->cooldown_until = now + in->cooldown_sec * 1000u;
        ng_gov_enter(g, NG_GOV_COOLDOWN, now, g->last_reason);
        break;

    case NG_GOV_COOLDOWN:
        if (now >= g->cooldown_until)
            ng_gov_enter(g, NG_GOV_OBSERVING, now, "cooldown elapsed");
        break;
    }
}

bool ng_gov_effective(const ng_governor_t *g, ng_control_t c, int requested,
                      int *out_effective)
{
    if (out_effective)
        *out_effective = requested;
    if (!g || g->lease.state != NG_LEASE_HELD || g->lease.control != c)
        return false;
    if (g->state != NG_GOV_SETTLING && g->state != NG_GOV_VERIFYING &&
        g->state != NG_GOV_STABLE)
        return false;
    if (out_effective)
        *out_effective = g->lease.effective_value;
    return true;
}

/* ======================================================================
 * 8. Jitter Shield
 * ====================================================================== */

ng_bracket_verdict_t ng_jitter_bracket(const ng_remote_state_t *older,
                                       const ng_remote_state_t *newer,
                                       uint32_t generation,
                                       uint32_t presentation_time,
                                       uint32_t newest_time,
                                       int max_jump_units)
{
    int i;

    if (presentation_time > newest_time)
        return NG_BRACKET_FUTURE;
    if (!older || !newer || !older->valid || !newer->valid)
        return NG_BRACKET_NO_HISTORY;
    if (older->generation != generation || newer->generation != generation)
        return NG_BRACKET_NO_HISTORY;
    if (older->entity_number != newer->entity_number)
        return NG_BRACKET_ENTITY_ABSENT;
    if (older->identity != newer->identity)
        return NG_BRACKET_IDENTITY_CHANGED;
    if (newer->frame_number <= older->frame_number)
        return NG_BRACKET_INVALID_DELTA;
    if (newer->time <= older->time)
        return NG_BRACKET_INVALID_DELTA;
    if (presentation_time < older->time || presentation_time > newer->time)
        return NG_BRACKET_NO_HISTORY;
    if (newer->teleport || older->teleport)
        return NG_BRACKET_DISCONTINUITY;
    for (i = 0; i < 3; i++) {
        int d = newer->origin[i] - older->origin[i];
        if (d < 0) d = -d;
        if (max_jump_units > 0 && d > max_jump_units)
            return NG_BRACKET_DISCONTINUITY;
    }
    return NG_BRACKET_OK;
}

void ng_jitter_reset(ng_jitter_ctl_t *j)
{
    if (j)
        memset(j, 0, sizeof(*j));
}

int ng_jitter_update(ng_jitter_ctl_t *j, uint32_t now, int variation_ms,
                     int max_ms, uint32_t valid_intervals)
{
    int candidate;

    if (!j)
        return 0;
    if (max_ms < 0)
        max_ms = 0;

    /* Insufficient history yields normal lerp, never a guessed buffer. */
    if (variation_ms == NG_NO_VALUE || valid_intervals < NG_MIN_P95) {
        j->target_ms = 0;
        if (j->current_ms != 0 && ng_elapsed(now, j->last_change) >= 1000u) {
            j->current_ms = 0;
            j->last_change = now;
            j->have = true;
        }
        return j->current_ms;
    }

    candidate = variation_ms + 3;               /* small safety margin */
    candidate = ng_clamp_int(candidate, 0, max_ms);
    j->target_ms = candidate;
    j->have = true;

    if (ng_elapsed(now, j->last_change) < 1000u)
        return j->current_ms;

    if (candidate > j->current_ms) {
        j->current_ms = candidate;              /* rise fast: cover the burst */
        j->last_change = now;
    } else if (candidate < j->current_ms) {
        int step = (j->current_ms - candidate + 3) / 4;   /* decay slowly */
        if (step < 1) step = 1;
        j->current_ms -= step;
        if (j->current_ms < candidate)
            j->current_ms = candidate;
        j->last_change = now;
    }
    return j->current_ms;
}

/* ======================================================================
 * 9. Connection Guardian
 * ====================================================================== */

const char *ng_guard_verdict_name(ng_guard_verdict_t v)
{
    switch (v) {
    case NG_GUARD_OK:                  return "ok";
    case NG_GUARD_REFUSE_DISABLED:     return "disabled";
    case NG_GUARD_REFUSE_NOT_CONNECTED:return "not-connected";
    case NG_GUARD_REFUSE_USER_ACTION:  return "user-action";
    case NG_GUARD_REFUSE_SERVER_REJECT:return "server-reject";
    case NG_GUARD_REFUSE_LOADING:      return "loading";
    case NG_GUARD_REFUSE_DEMO:         return "demo";
    case NG_GUARD_REFUSE_LOCAL_STALL:  return "local-stall";
    case NG_GUARD_REFUSE_TRANSIENT:    return "transient";
    case NG_GUARD_REFUSE_LAB:          return "lab";
    case NG_GUARD_REFUSE_SCAN:         return "scan";
    case NG_GUARD_REFUSE_ATTEMPTS:     return "attempts-exhausted";
    case NG_GUARD_REFUSE_STOPPED:      return "stopped";
    }
    return "?";
}

void ng_guard_reset(ng_guardian_t *g)
{
    if (g)
        memset(g, 0, sizeof(*g));
}

uint32_t ng_guard_threshold_ms(const ng_guard_input_t *in)
{
    uint32_t derived, configured;

    if (!in)
        return 8000u;
    /* Derived safety threshold: many server frames plus a full RTT, never
     * below one second and never above thirty. */
    {
        int cadence = (in->cadence_ms > 0) ? in->cadence_ms : 100;
        int rtt = (in->rtt_ms > 0) ? in->rtt_ms : 100;
        int64_t d = (int64_t)cadence * 20 + (int64_t)rtt * 3;
        if (d < 3000) d = 3000;
        if (d > 30000) d = 30000;
        derived = (uint32_t)d;
    }
    configured = in->configured_threshold;
    if (!configured)
        return derived;
    return (configured > derived) ? configured : derived;
}

ng_guard_verdict_t ng_guard_tick(ng_guardian_t *g, const ng_guard_input_t *in)
{
    uint32_t threshold;

    if (!g || !in)
        return NG_GUARD_REFUSE_DISABLED;

    /* A new connection identity always starts from nothing. */
    if (g->generation != in->generation || g->endpoint_hash != in->endpoint_hash) {
        ng_guard_reset(g);
        g->generation = in->generation;
        g->endpoint_hash = in->endpoint_hash;
    }

    if (!in->enabled)                 { g->last_verdict = NG_GUARD_REFUSE_DISABLED;      g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (g->permanently_stopped)       { g->last_verdict = NG_GUARD_REFUSE_STOPPED;       return g->last_verdict; }
    if (in->server_reject)            { g->permanently_stopped = true; g->state = NG_GUARD_STOPPED; g->last_verdict = NG_GUARD_REFUSE_SERVER_REJECT; return g->last_verdict; }
    if (in->user_action)              { g->permanently_stopped = true; g->state = NG_GUARD_STOPPED; g->last_verdict = NG_GUARD_REFUSE_USER_ACTION;   return g->last_verdict; }
    if (in->demo)                     { g->last_verdict = NG_GUARD_REFUSE_DEMO;          g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (in->loading)                  { g->last_verdict = NG_GUARD_REFUSE_LOADING;       g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (!in->connected)               { g->last_verdict = NG_GUARD_REFUSE_NOT_CONNECTED; g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (in->lab_armed)                { g->last_verdict = NG_GUARD_REFUSE_LAB;           g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (in->autoport_scanning)        { g->last_verdict = NG_GUARD_REFUSE_SCAN;          g->state = NG_GUARD_IDLE; return g->last_verdict; }
    if (in->local_stall || !in->event_loop_healthy)
                                      { g->last_verdict = NG_GUARD_REFUSE_LOCAL_STALL;   g->state = NG_GUARD_IDLE; return g->last_verdict; }

    threshold = ng_guard_threshold_ms(in);
    if (in->silence_ms < threshold) {
        g->last_verdict = NG_GUARD_REFUSE_TRANSIENT;
        if (g->state == NG_GUARD_ARMED || g->state == NG_GUARD_WAITING)
            g->state = NG_GUARD_IDLE;   /* the stream came back */
        g->incident_began = 0;
        return g->last_verdict;
    }

    if (!g->incident_began) {
        g->incident_began = in->now;
        g->state = NG_GUARD_ARMED;
        g->backoff_ms = in->initial_backoff_ms ? in->initial_backoff_ms : 1000u;
        g->next_attempt_at = in->now;
    }

    if (g->attempts >= in->max_attempts) {
        g->last_verdict = NG_GUARD_REFUSE_ATTEMPTS;
        g->state = NG_GUARD_STOPPED;
        return g->last_verdict;
    }
    if (in->now < g->next_attempt_at) {
        g->last_verdict = NG_GUARD_REFUSE_TRANSIENT;
        g->state = NG_GUARD_WAITING;
        return g->last_verdict;
    }

    g->last_verdict = NG_GUARD_OK;
    g->state = NG_GUARD_RECOVERING;
    return NG_GUARD_OK;
}

void ng_guard_on_attempt(ng_guardian_t *g, const ng_guard_input_t *in)
{
    uint32_t backoff;

    if (!g || !in)
        return;
    g->attempts++;
    backoff = g->backoff_ms ? g->backoff_ms : 1000u;
    if (backoff < 60000u)
        backoff *= 2u;
    if (backoff > 60000u)
        backoff = 60000u;
    g->backoff_ms = backoff;
    g->next_attempt_at = in->now + backoff;
    g->state = NG_GUARD_WAITING;
}

void ng_guard_cancel(ng_guardian_t *g)
{
    if (!g)
        return;
    g->permanently_stopped = true;
    g->state = NG_GUARD_STOPPED;
    g->last_verdict = NG_GUARD_REFUSE_STOPPED;
}

/* ======================================================================
 * 10. Network Lab
 * ====================================================================== */

void ng_lab_config_normalize(ng_lab_config_t *c)
{
    if (!c)
        return;
    if ((unsigned)c->direction > NG_LAB_BOTH)
        c->direction = NG_LAB_BOTH;
    c->delay_ms      = ng_clamp_int(c->delay_ms, 0, 1000);
    c->jitter_ms     = ng_clamp_int(c->jitter_ms, 0, 500);
    if ((unsigned)c->distribution > NG_LAB_DIST_LONGTAIL)
        c->distribution = NG_LAB_DIST_UNIFORM;
    c->loss_pct      = ng_clamp_int(c->loss_pct, 0, 50);
    if ((unsigned)c->loss_model > NG_LAB_LOSS_BURST)
        c->loss_model = NG_LAB_LOSS_INDEPENDENT;
    c->burst_mean    = ng_clamp_int(c->burst_mean, 1, 32);
    c->reorder_pct   = ng_clamp_int(c->reorder_pct, 0, 50);
    c->reorder_window = ng_clamp_int(c->reorder_window, 2, 8);
    if (c->bandwidth_kbps != 0)
        c->bandwidth_kbps = ng_clamp_int(c->bandwidth_kbps, 8, 100000);
}

void ng_rng_seed(ng_rng_t *r, uint32_t seed)
{
    if (!r)
        return;
    /* Never zero: a zero state would freeze xorshift into a constant. */
    r->s = seed ? seed : 0x9E3779B9u;
}

uint32_t ng_rng_next(ng_rng_t *r)
{
    uint32_t x;

    if (!r)
        return 0;
    x = r->s ? r->s : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    r->s = x;
    return x;
}

uint32_t ng_rng_below(ng_rng_t *r, uint32_t bound)
{
    if (!bound)
        return 0;
    return ng_rng_next(r) % bound;
}

void ng_lab_model_reset(ng_lab_model_t *m, uint32_t seed)
{
    if (!m)
        return;
    memset(m, 0, sizeof(*m));
    ng_rng_seed(&m->rng, seed);
}

static uint32_t ng_lab_jitter(ng_lab_model_t *m, const ng_lab_config_t *c)
{
    uint32_t amp = (uint32_t)c->jitter_ms;

    if (!amp)
        return 0;
    switch (c->distribution) {
    case NG_LAB_DIST_NORMAL: {
        /* sum of four uniforms: bounded, roughly bell shaped, deterministic */
        uint32_t s = 0;
        int i;
        for (i = 0; i < 4; i++)
            s += ng_rng_below(&m->rng, amp / 2u + 1u);
        return s / 2u;
    }
    case NG_LAB_DIST_LONGTAIL: {
        uint32_t base = ng_rng_below(&m->rng, amp / 4u + 1u);
        if (ng_rng_below(&m->rng, 100u) < 5u)
            return amp;                  /* bounded tail event */
        return base;
    }
    case NG_LAB_DIST_UNIFORM:
    default:
        return ng_rng_below(&m->rng, amp + 1u);
    }
}

ng_lab_decision_t ng_lab_decide(ng_lab_model_t *m, const ng_lab_config_t *c,
                                uint32_t now, uint32_t len)
{
    ng_lab_decision_t d;

    memset(&d, 0, sizeof(d));
    if (!m || !c)
        return d;
    m->decided = ng_sat_add_u64(m->decided, 1u);

    /* loss */
    if (c->loss_pct > 0) {
        if (c->loss_model == NG_LAB_LOSS_BURST) {
            if (m->in_loss_burst) {
                if (m->burst_remaining) {
                    m->burst_remaining--;
                    d.drop = true;
                } else {
                    m->in_loss_burst = false;
                }
            }
            if (!d.drop && !m->in_loss_burst) {
                if ((int)ng_rng_below(&m->rng, 100u) < c->loss_pct) {
                    uint32_t mean = (uint32_t)c->burst_mean;
                    m->in_loss_burst = true;
                    m->burst_remaining = ng_rng_below(&m->rng, mean * 2u) + 1u;
                    if (m->burst_remaining) m->burst_remaining--;
                    d.drop = true;
                }
            }
        } else {
            if ((int)ng_rng_below(&m->rng, 100u) < c->loss_pct)
                d.drop = true;
        }
    }
    if (d.drop) {
        m->dropped = ng_sat_add_u64(m->dropped, 1u);
        return d;
    }

    /* delay + variation */
    d.delay_ms = (uint32_t)c->delay_ms + ng_lab_jitter(m, c);

    /* reorder: hold this datagram behind up to `window` following ones */
    if (c->reorder_pct > 0 && !m->reorder_hold) {
        if ((int)ng_rng_below(&m->rng, 100u) < c->reorder_pct) {
            uint32_t w = (uint32_t)c->reorder_window;
            uint32_t extra = ng_rng_below(&m->rng, w) + 1u;
            m->reorder_hold = extra;
            d.reorder = true;
            d.reorder_skip = extra;
            /* one server-frame worth of extra delay per held slot */
            d.delay_ms += extra * 20u;
            m->reordered = ng_sat_add_u64(m->reordered, 1u);
        }
    } else if (m->reorder_hold) {
        m->reorder_hold--;
    }

    /* bandwidth pacing: byte-aware, never busy-waits — it only moves the
     * release deadline forward. */
    if (c->bandwidth_kbps > 0 && len) {
        uint32_t bytes_per_ms = (uint32_t)c->bandwidth_kbps * 1000u / 8u / 1000u;
        uint32_t cost;
        if (!bytes_per_ms) bytes_per_ms = 1u;
        cost = (len + bytes_per_ms - 1u) / bytes_per_ms;
        if (m->pace_next_free < now)
            m->pace_next_free = now;
        m->pace_next_free += cost;
        if (m->pace_next_free > now + d.delay_ms)
            d.delay_ms = m->pace_next_free - now;
    }

    if (d.delay_ms)
        m->delayed = ng_sat_add_u64(m->delayed, 1u);
    return d;
}

/* ---- bounded queue ------------------------------------------------- */

void ng_lab_queue_init(ng_lab_queue_t *q, ng_lab_entry_t *entries,
                       unsigned char *bytes)
{
    if (!q)
        return;
    memset(q, 0, sizeof(*q));
    q->entries = entries;
    q->bytes = bytes;
    q->release_serial = 1u;
    q->enqueue_serial = 1u;
}

void ng_lab_queue_clear(ng_lab_queue_t *q)
{
    if (!q)
        return;
    q->head = q->count = 0;
    q->byte_tail = q->byte_used = 0;
    q->release_serial = q->enqueue_serial;
}

bool ng_lab_queue_enqueue(ng_lab_queue_t *q, uint32_t now, uint32_t delay_ms,
                          uint64_t release_rank_skip,
                          const ng_lab_meta_t *meta,
                          uint32_t generation, uint32_t sequence,
                          bool incoming, uint32_t addr_hash,
                          const void *data, uint32_t len)
{
    uint32_t slot, offset, alloc;
    ng_lab_entry_t *e;

    if (!q || !q->entries || !q->bytes || !data)
        return false;
    if (!len || len > NG_LAB_MAX_DATAGRAM)
        return false;
    if (q->count >= NG_LAB_MAX_DATAGRAMS)
        return false;

    /* Contiguous allocation from the byte ring: pad rather than split, so a
     * datagram is always one memcpy and never aliases another entry. */
    offset = (q->byte_tail + q->byte_used) % NG_LAB_MAX_BYTES;
    alloc = len;
    if (offset + len > NG_LAB_MAX_BYTES) {
        alloc = len + (NG_LAB_MAX_BYTES - offset);
        offset = 0;
    }
    if (q->byte_used + alloc > NG_LAB_MAX_BYTES)
        return false;

    slot = (q->head + q->count) % NG_LAB_MAX_DATAGRAMS;
    e = &q->entries[slot];
    e->generation = generation;
    e->sequence = sequence;
    e->enqueued_at = now;
    e->deadline = now + delay_ms;
    e->offset = offset;
    e->len = len;
    e->alloc = alloc;
    e->serial = q->enqueue_serial++;
    /* Real reorder (C6): a skipped entry ranks BEHIND the next `skip`
     * enqueues, so due later packets genuinely overtake it. */
    e->release_rank = e->serial + release_rank_skip;
    e->incoming = incoming;
    e->released = false;
    e->addr_hash = addr_hash;
    e->sock = meta ? meta->sock : 0;
    e->addr_len = 0;
    if (meta && meta->addr && meta->addr_len &&
        meta->addr_len <= NG_LAB_ADDR_BLOB) {
        memcpy(e->addr_blob, meta->addr, meta->addr_len);
        e->addr_len = (uint8_t)meta->addr_len;
    }
    e->dup_index = meta ? meta->dup_index : 0;
    e->dup_count = meta ? meta->dup_count : 0;
    e->fragment = meta ? meta->fragment : false;
    memcpy(q->bytes + offset, data, len);
    q->byte_used += alloc;
    q->count++;
    q->live_count++;
    q->total_enqueued = ng_sat_add_u64(q->total_enqueued, 1u);
    if (q->count > q->peak_count) q->peak_count = q->count;
    if (q->byte_used > q->peak_bytes) q->peak_bytes = q->byte_used;
    return true;
}

/* Emit one entry (no compaction).  Marks it released and updates the
 * delivery counters; the byte ring is reclaimed by compaction below. */
static void ng_lab_queue_emit_entry(ng_lab_queue_t *q, ng_lab_entry_t *e,
                                    ng_lab_emit_fn emit, void *user)
{
    if (emit)
        emit(e, q->bytes + e->offset, user);
    e->released = true;
    q->live_count--;
    q->release_serial = e->serial + 1u;
    q->total_released = ng_sat_add_u64(q->total_released, 1u);
}

/* Reclaim ring slots and bytes for the leading released entries. */
static void ng_lab_queue_compact(ng_lab_queue_t *q)
{
    while (q->count && q->entries[q->head].released) {
        ng_lab_entry_t *e = &q->entries[q->head];
        q->byte_tail = (e->offset + e->alloc) % NG_LAB_MAX_BYTES;
        q->byte_used -= e->alloc;
        q->head = (q->head + 1u) % NG_LAB_MAX_DATAGRAMS;
        q->count--;
    }
}

/* How many leading ring entries the due-scan may look at: enough to see a
 * full reorder window past any released-but-uncompacted prefix. */
#define NG_LAB_SCAN_BOUND 24u

void ng_lab_queue_pump(ng_lab_queue_t *q, uint32_t now, ng_lab_emit_fn emit,
                       void *user)
{
    if (!q || !q->entries)
        return;
    for (;;) {
        ng_lab_entry_t *best = NULL;
        uint32_t i, scan = q->count < NG_LAB_SCAN_BOUND ? q->count
                                                        : NG_LAB_SCAN_BOUND;
        /* Among DUE, unreleased entries in the scan window, release the one
         * with the smallest rank: this is what makes reorder REAL — a later
         * short-delay packet overtakes a held-back one (C6). */
        for (i = 0; i < scan; i++) {
            ng_lab_entry_t *e =
                &q->entries[(q->head + i) % NG_LAB_MAX_DATAGRAMS];
            if (e->released || now < e->deadline)
                continue;
            /* Tie-break: equal ranks release NEWER first, so a packet
             * with skip N is genuinely overtaken by all N later packets. */
            if (!best || e->release_rank < best->release_rank ||
                (e->release_rank == best->release_rank &&
                 e->serial > best->serial))
                best = e;
        }
        if (!best)
            break;
        ng_lab_queue_emit_entry(q, best, emit, user);
        ng_lab_queue_compact(q);
    }
}

void ng_lab_queue_flush_all(ng_lab_queue_t *q, ng_lab_emit_fn emit, void *user)
{
    if (!q || !q->entries)
        return;
    /* An explicit stop delivers everything owed in ORIGINAL serial order:
     * an unfinished synthetic reorder must not survive the disarm (TZ 5.1). */
    while (q->count) {
        ng_lab_entry_t *e = &q->entries[q->head];
        if (!e->released)
            ng_lab_queue_emit_entry(q, e, emit, user);
        ng_lab_queue_compact(q);
    }
}

uint32_t ng_lab_queue_drop_generation(ng_lab_queue_t *q, uint32_t live)
{
    uint32_t dropped = 0;

    if (!q || !q->entries)
        return 0;
    /* Entries are FIFO by generation, so dead ones are always at the front.
     * Old-generation teardown is the ONLY discard path (TZ 5.1). */
    while (q->count && !q->entries[q->head].released &&
           q->entries[q->head].generation != live) {
        ng_lab_entry_t *e = &q->entries[q->head];
        e->released = true;
        q->live_count--;
        q->old_gen_discard = ng_sat_add_u64(q->old_gen_discard, 1u);
        ng_lab_queue_compact(q);
        dropped++;
    }
    return dropped;
}

uint32_t ng_lab_queue_next_due_in(const ng_lab_queue_t *q, uint32_t now)
{
    uint32_t i, scan, best = NG_NO_DEADLINE;

    if (!q || !q->live_count)
        return NG_NO_DEADLINE;
    scan = q->count < NG_LAB_SCAN_BOUND ? q->count : NG_LAB_SCAN_BOUND;
    for (i = 0; i < scan; i++) {
        const ng_lab_entry_t *e =
            &q->entries[(q->head + i) % NG_LAB_MAX_DATAGRAMS];
        uint32_t due;
        if (e->released)
            continue;
        due = (e->deadline > now) ? (e->deadline - now) : 0u;
        if (due < best)
            best = due;
    }
    return best;
}

/* ======================================================================
 * 11. Presentation snapshot
 * ====================================================================== */

static const char *const ng_node_names[NG_NODE_COUNT] = {
    "LINK", "OBSERVE", "DIAGNOSE", "PLAN", "APPLY", "VERIFY", "GUARD"
};

const char *ng_node_name(ng_node_t n)
{
    if ((unsigned)n >= NG_NODE_COUNT)
        return "?";
    return ng_node_names[n];
}

const char *ng_node_glyph(ng_node_state_t s)
{
    /* Colour is never the only carrier of meaning (TZ 20.4). */
    switch (s) {
    case NG_NODE_IDLE:     return "-";
    case NG_NODE_WORKING:  return ">";
    case NG_NODE_HEALTHY:  return "+";
    case NG_NODE_WARN:     return "!";
    case NG_NODE_CRITICAL: return "x";
    }
    return "?";
}

void ng_presentation_reset(ng_presentation_t *p)
{
    if (p)
        memset(p, 0, sizeof(*p));
}

static void ng_node_set(ng_presentation_t *p, ng_node_t n, ng_node_state_t s,
                        bool has_progress, int permille, bool synthetic,
                        uint32_t now)
{
    ng_node_view_t *v = &p->node[n];

    if (v->state != s)
        v->changed_at = now;
    v->state = s;
    v->has_progress = has_progress;
    v->progress_permille = has_progress ? ng_clamp_int(permille, 0, 1000) : 0;
    v->synthetic = synthetic;
}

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
                           uint32_t guard_permille)
{
    bool synth;

    if (!p)
        return;
    if (p->generation != generation) {
        /* A generation change resets every bounded ring; progress must never
         * appear to run backwards inside one valid window. */
        unsigned i;
        for (i = 0; i < NG_NODE_COUNT; i++) {
            p->node[i].has_progress = false;
            p->node[i].progress_permille = 0;
            p->node[i].changed_at = now;
        }
        p->generation = generation;
    }
    synth = lab_armed;
    p->publish_serial++;
    p->published_at = now;
    p->mode = mode;
    p->synthetic = synth;
    p->health = doctor ? doctor->health : NG_HEALTH_NO_DATA;
    p->confidence = doctor ? doctor->health_confidence : NG_CONF_UNKNOWN;

    /* LINK */
    ng_node_set(p, NG_NODE_LINK,
                mode == 0 ? NG_NODE_IDLE :
                !connected ? NG_NODE_IDLE :
                (p->health == NG_HEALTH_POOR) ? NG_NODE_CRITICAL :
                (p->health == NG_HEALTH_UNSTABLE) ? NG_NODE_WARN : NG_NODE_HEALTHY,
                false, 0, synth, now);

    /* OBSERVE — the one node with a genuinely bounded denominator */
    ng_node_set(p, NG_NODE_OBSERVE,
                mode == 0 ? NG_NODE_IDLE :
                !connected ? NG_NODE_IDLE :
                baseline_ready ? NG_NODE_HEALTHY : NG_NODE_WORKING,
                mode > 0 && connected && !baseline_ready,
                (int)baseline_progress_permille, synth, now);

    /* DIAGNOSE — discrete, never animated progress */
    ng_node_set(p, NG_NODE_DIAGNOSE,
                mode == 0 ? NG_NODE_IDLE :
                !doctor ? NG_NODE_IDLE :
                doctor->health == NG_HEALTH_NO_DATA ? NG_NODE_WORKING :
                doctor->health == NG_HEALTH_POOR ? NG_NODE_CRITICAL :
                doctor->health == NG_HEALTH_UNSTABLE ? NG_NODE_WARN :
                NG_NODE_HEALTHY,
                false, 0, synth, now);

    /* PLAN — discrete */
    ng_node_set(p, NG_NODE_PLAN,
                mode == 0 ? NG_NODE_IDLE :
                (plan && plan->count) ? NG_NODE_WARN : NG_NODE_IDLE,
                false, 0, synth, now);

    /* APPLY / VERIFY — bounded settle and verification windows */
    if (!gov || mode == 0) {
        ng_node_set(p, NG_NODE_APPLY, NG_NODE_IDLE, false, 0, synth, now);
        ng_node_set(p, NG_NODE_VERIFY, NG_NODE_IDLE, false, 0, synth, now);
    } else {
        switch (gov->state) {
        case NG_GOV_APPLYING:
        case NG_GOV_SETTLING:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_WORKING, true,
                        (int)settle_permille, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_IDLE, false, 0, synth, now);
            break;
        case NG_GOV_VERIFYING:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_HEALTHY, false, 0, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_WORKING, true,
                        (int)verify_permille, synth, now);
            break;
        case NG_GOV_STABLE:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_HEALTHY, false, 0, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_HEALTHY, false, 0, synth, now);
            break;
        case NG_GOV_ROLLING_BACK:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_CRITICAL, false, 0, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_CRITICAL, false, 0, synth, now);
            break;
        case NG_GOV_COOLDOWN:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_IDLE, false, 0, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_IDLE, false, 0, synth, now);
            break;
        default:
            ng_node_set(p, NG_NODE_APPLY, NG_NODE_IDLE, false, 0, synth, now);
            ng_node_set(p, NG_NODE_VERIFY, NG_NODE_IDLE, false, 0, synth, now);
            break;
        }
    }

    /* GUARD */
    if (!guard || mode == 0) {
        ng_node_set(p, NG_NODE_GUARD, NG_NODE_IDLE, false, 0, synth, now);
    } else {
        switch (guard->state) {
        case NG_GUARD_RECOVERING:
        case NG_GUARD_WAITING:
            ng_node_set(p, NG_NODE_GUARD, NG_NODE_WORKING, true,
                        (int)guard_permille, synth, now);
            break;
        case NG_GUARD_ARMED:
            ng_node_set(p, NG_NODE_GUARD, NG_NODE_WARN, false, 0, synth, now);
            break;
        case NG_GUARD_STOPPED:
            ng_node_set(p, NG_NODE_GUARD, NG_NODE_CRITICAL, false, 0, synth, now);
            break;
        case NG_GUARD_IDLE:
        default:
            ng_node_set(p, NG_NODE_GUARD,
                        connected ? NG_NODE_HEALTHY : NG_NODE_IDLE,
                        false, 0, synth, now);
            break;
        }
    }
}

void ng_hud_visibility_reset(ng_hud_visibility_t *state)
{
    if (state)
        memset(state, 0, sizeof(*state));
}

bool ng_hud_visibility_tick(ng_hud_visibility_t *state,
                            const ng_hud_visibility_input_t *in)
{
    bool reveal;

    if (!state || !in)
        return true;

    reveal = !state->initialized ||
             state->reveal_serial != in->reveal_serial ||
             (!state->enabled_last && in->auto_hide);
    if (!state->initialized) {
        state->initialized = true;
        state->reveal_serial = in->reveal_serial;
    }

    if (!in->auto_hide) {
        state->enabled_last = false;
        state->healthy_latched = false;
        state->hidden = false;
        state->reveal_serial = in->reveal_serial;
        return true;
    }
    state->enabled_last = true;

    if (reveal) {
        state->reveal_serial = in->reveal_serial;
        state->healthy_latched = false;
        state->hidden = false;
    }

    /* A REAL warning/error is immediately visible. A later recovery starts a
     * fresh full timeout instead of inheriting time accumulated before the
     * problem.  `checks_complete == false` is deliberately NOT folded into
     * this branch: continuous observation periodically returns nodes to
     * WORKING while collecting a fresh sample, and that background work is not
     * a user-visible restart trigger. */
    if (in->problem) {
        state->healthy_latched = false;
        state->hidden = false;
        return true;
    }

    /* An explicit connection/rebaseline/net_restart reveal already cleared
     * `hidden` above, so its unfinished pass remains visible here.  With no
     * reveal serial change, however, a routine healthy rescan preserves the
     * settled presentation exactly: hidden stays hidden and a visible strip
     * does not restart its timeout. */
    if (!in->checks_complete)
        return in->force_visible || !state->hidden;

    if (!state->healthy_latched) {
        state->healthy_latched = true;
        state->healthy_since = in->now;
        state->hidden = false;
    } else if ((uint32_t)(in->now - state->healthy_since) >= in->timeout_ms) {
        state->hidden = true;
    }

    /* Opening the detailed overlay or editing the HUD is an explicit request
     * to see the strip. It does not disturb the health timer; closing that
     * surface returns to the already-resolved automatic state. */
    return in->force_visible || !state->hidden;
}

/* ======================================================================
 * 12. Sustained host-traffic evaluator
 * ====================================================================== */

void ng_traffic_eval_reset(ng_traffic_eval_t *e)
{
    if (!e)
        return;
    memset(e, 0, sizeof(*e));
    e->state = NG_TRAFFIC_OFF;
}

static void ng_traffic_lane(bool high, uint32_t now, uint32_t sustain_ms,
                            uint32_t clear_ms, bool *active,
                            bool *high_started, uint32_t *high_since,
                            bool *low_started, uint32_t *low_since)
{
    if (high) {
        *low_started = false;
        if (*active)
            return;
        if (!*high_started) {
            *high_started = true;
            *high_since = now;
        } else if ((uint32_t)(now - *high_since) >= sustain_ms) {
            *active = true;
            *high_started = false;
        }
        return;
    }

    *high_started = false;
    if (!*active)
        return;
    if (!*low_started) {
        *low_started = true;
        *low_since = now;
    } else if ((uint32_t)(now - *low_since) >= clear_ms) {
        *active = false;
        *low_started = false;
    }
}

ng_traffic_state_t ng_traffic_eval_tick(ng_traffic_eval_t *e,
                                        const ng_traffic_input_t *in)
{
    bool rx_high, tx_high;

    if (!e || !in)
        return NG_TRAFFIC_OFF;
    if (!in->enabled) {
        ng_traffic_eval_reset(e);
        return e->state;
    }
    if (!in->have_sample) {
        e->state = NG_TRAFFIC_LEARNING;
        return e->state;
    }

    e->samples++;
    rx_high = in->rx_bytes_per_sec >= in->rx_threshold;
    tx_high = in->tx_bytes_per_sec >= in->tx_threshold;
    ng_traffic_lane(rx_high, in->now, in->sustain_ms, in->clear_ms,
                    &e->rx_active, &e->rx_high_started, &e->rx_high_since,
                    &e->rx_low_started, &e->rx_low_since);
    ng_traffic_lane(tx_high, in->now, in->sustain_ms, in->clear_ms,
                    &e->tx_active, &e->tx_high_started, &e->tx_high_since,
                    &e->tx_low_started, &e->tx_low_since);

    if (e->rx_active && e->tx_active)
        e->state = NG_TRAFFIC_BOTH;
    else if (e->rx_active)
        e->state = NG_TRAFFIC_RX;
    else if (e->tx_active)
        e->state = NG_TRAFFIC_TX;
    else
        e->state = NG_TRAFFIC_QUIET;
    return e->state;
}

const char *ng_traffic_state_name(ng_traffic_state_t s)
{
    switch (s) {
    case NG_TRAFFIC_OFF:      return "off";
    case NG_TRAFFIC_LEARNING: return "learning";
    case NG_TRAFFIC_QUIET:    return "quiet";
    case NG_TRAFFIC_RX:       return "receive";
    case NG_TRAFFIC_TX:       return "transmit";
    case NG_TRAFFIC_BOTH:     return "both";
    }
    return "unknown";
}

ng_traffic_load_t NG_TrafficLoadClassify(const ng_traffic_eval_t *e,
                                         const ng_traffic_input_t *in)
{
    bool rx_high, tx_high, rx_raised, tx_raised;

    if (!e || !in || !in->enabled || !in->have_sample ||
        !in->rx_threshold || !in->tx_threshold ||
        e->state == NG_TRAFFIC_OFF || e->state == NG_TRAFFIC_LEARNING)
        return NG_TRAFFIC_LOAD_UNKNOWN;

    /* The evaluator owns persistence and clear hysteresis.  Once a lane is
     * latched, every presenter stays red until that same evaluator clears it. */
    if (e->state == NG_TRAFFIC_RX || e->state == NG_TRAFFIC_TX ||
        e->state == NG_TRAFFIC_BOTH)
        return NG_TRAFFIC_LOAD_RED;

    rx_high = in->rx_bytes_per_sec >= in->rx_threshold;
    tx_high = in->tx_bytes_per_sec >= in->tx_threshold;
    if (rx_high || tx_high)
        return NG_TRAFFIC_LOAD_ORANGE;

    /* Widen before multiplying so a legal 32-bit byte rate cannot overflow. */
    rx_raised = (uint64_t)in->rx_bytes_per_sec * 2u >= in->rx_threshold;
    tx_raised = (uint64_t)in->tx_bytes_per_sec * 2u >= in->tx_threshold;
    if (rx_raised || tx_raised)
        return NG_TRAFFIC_LOAD_YELLOW;
    return NG_TRAFFIC_LOAD_GREEN;
}

const char *ng_traffic_load_name(ng_traffic_load_t load)
{
    switch (load) {
    case NG_TRAFFIC_LOAD_UNKNOWN: return "unknown";
    case NG_TRAFFIC_LOAD_GREEN:   return "green";
    case NG_TRAFFIC_LOAD_YELLOW:  return "yellow";
    case NG_TRAFFIC_LOAD_ORANGE:  return "orange";
    case NG_TRAFFIC_LOAD_RED:     return "red";
    }
    return "unknown";
}

const char *ng_host_scan_status_name(ng_host_scan_status_t status)
{
    switch (status) {
    case NG_HOST_SCAN_DISABLED:      return "disabled";
    case NG_HOST_SCAN_IDLE:          return "idle";
    case NG_HOST_SCAN_PENDING:       return "pending";
    case NG_HOST_SCAN_MATCH:         return "matches";
    case NG_HOST_SCAN_NO_MATCH:      return "no_match";
    case NG_HOST_SCAN_UNAVAILABLE:   return "unavailable";
    case NG_HOST_SCAN_ACCESS_DENIED: return "access_denied";
    case NG_HOST_SCAN_ERROR:         return "error";
    }
    return "unknown";
}

static bool ng_metric_changed(int before, int after, int floor, int pct)
{
    int delta, relative;

    if (after <= before)
        return false;
    delta = after - before;
    relative = before > 0 ? (before * pct + 99) / 100 : floor;
    return delta >= (relative > floor ? relative : floor);
}

bool NG_TrafficMetricsDegraded(const ng_traffic_game_metrics_t *before,
                               const ng_traffic_game_metrics_t *during)
{
    if (!before || !during)
        return false;
    if (before->have_rtt && during->have_rtt &&
        ng_metric_changed(before->rtt_median_ms, during->rtt_median_ms, 10, 25))
        return true;
    if (before->have_jitter && during->have_jitter &&
        ng_metric_changed(before->jitter_ms, during->jitter_ms, 10, 25))
        return true;
    if (before->have_loss && during->have_loss &&
        during->loss_permille - before->loss_permille >= 10)
        return true;
    return false;
}

bool NG_TrafficMetricsImproved(const ng_traffic_game_metrics_t *before,
                               const ng_traffic_game_metrics_t *after)
{
    ng_traffic_game_metrics_t a, b;

    if (!before || !after)
        return false;
    /* Improvement uses the exact same material threshold in reverse. */
    a = *after;
    b = *before;
    return NG_TrafficMetricsDegraded(&a, &b);
}

const char *ng_traffic_impact_name(ng_traffic_impact_t impact)
{
    switch (impact) {
    case NG_TRAFFIC_IMPACT_UNKNOWN:    return "unknown";
    case NG_TRAFFIC_IMPACT_NONE:       return "no_measured_impact";
    case NG_TRAFFIC_IMPACT_POSSIBLE:   return "possible";
    case NG_TRAFFIC_IMPACT_CORRELATED: return "correlated";
    }
    return "unknown";
}

const char *ng_traffic_check_state_name(ng_traffic_check_state_t state)
{
    switch (state) {
    case NG_TRAFFIC_CHECK_IDLE:         return "idle";
    case NG_TRAFFIC_CHECK_RUNNING:      return "running";
    case NG_TRAFFIC_CHECK_IMPROVED:     return "improved";
    case NG_TRAFFIC_CHECK_NO_CHANGE:    return "no_change";
    case NG_TRAFFIC_CHECK_INSUFFICIENT: return "insufficient_data";
    }
    return "unknown";
}

bool NG_HostResultGenerationValid(uint32_t current_generation,
                                  uint32_t result_generation)
{
    return current_generation != 0 && result_generation != 0 &&
           current_generation == result_generation;
}

void NG_HostCarrierSelect(const ng_host_iface_fact_t *iface, size_t count,
                          uint64_t game_route_luid,
                          ng_host_carrier_result_t *out)
{
    uint64_t primary_score = 0;
    bool primary_have_delta = false;
    bool primary_is_game_route = false;
    size_t i;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!iface)
        return;

    for (i = 0; i < count; i++) {
        const ng_host_iface_fact_t *f = &iface[i];
        uint64_t score;

        if (!f->up || !f->hardware || f->loopback_or_tunnel ||
            f->filter_or_endpoint || !f->internet_eligible)
            continue;
        out->found = true;
        out->interface_count++;
        out->rx_bytes = ng_sat_add_u64(out->rx_bytes, f->rx_bytes);
        out->tx_bytes = ng_sat_add_u64(out->tx_bytes, f->tx_bytes);
        /* Order-independent identity: adapter-table enumeration order is not
         * an ownership guarantee and may change between samples. */
        out->signature ^= (f->luid * UINT64_C(0x9E3779B185EBCA87)) ^
                          (f->luid >> 17);
        if (f->luid == game_route_luid)
            out->contains_game_route = true;

        /* InOctets/OutOctets are lifetime counters.  They say which adapter
         * has been busy since Windows started, not which one owns the current
         * pressure episode. Prefer a complete current interval; on the first
         * baseline prefer the direct game route, then deterministic metadata. */
        score = f->have_delta
              ? ng_sat_add_u64(f->rx_delta, f->tx_delta) : 0;
        if (!out->primary_luid ||
            (f->have_delta && !primary_have_delta) ||
            (f->have_delta == primary_have_delta && score > primary_score) ||
            (f->have_delta == primary_have_delta && score == primary_score &&
             f->luid == game_route_luid && !primary_is_game_route) ||
            (f->have_delta == primary_have_delta && score == primary_score &&
             (f->luid == game_route_luid) == primary_is_game_route &&
             f->link_mbps > out->primary_link_mbps) ||
            (f->have_delta == primary_have_delta && score == primary_score &&
             (f->luid == game_route_luid) == primary_is_game_route &&
             f->link_mbps == out->primary_link_mbps &&
             f->luid < out->primary_luid)) {
            primary_score = score;
            primary_have_delta = f->have_delta;
            primary_is_game_route = f->luid == game_route_luid;
            out->primary_luid = f->luid;
            out->primary_link_mbps = f->link_mbps;
            out->primary_wireless = f->wireless;
        }
    }
    if (out->found) {
        out->signature ^= (uint64_t)out->interface_count *
                          UINT64_C(0xD6E8FEB86659FD93);
        if (!out->signature)
            out->signature = 1;
    }
}
