/*
 * ping_adaptation_core.c — Q2PRO-X 1.5 Ping adaptation, pure logic layer.
 *
 * Engine-free by construction: see ping_adaptation_core.h for why.
 */

#include "ping_adaptation_core.h"

#include <string.h>

/* ======================================================================
 * Small shared helpers
 * ====================================================================== */

int pa_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int pa_mean_int(const int *values, int count)
{
    long long sum = 0;
    int i;

    if (!values || count <= 0)
        return 0;

    for (i = 0; i < count; i++)
        sum += values[i];

    /* Round half away from zero so a cohort mean of 39.5 reads as 40 rather
     * than silently biasing every automatic target downwards. */
    if (sum >= 0)
        return (int)((sum + count / 2) / count);
    return -(int)((-sum + count / 2) / count);
}

bool pa_cohort_reference(const pa_cohort_peer_t *peers, int count,
                         unsigned max_age_ms, int *out_mean, int *out_count)
{
    long long sum = 0;
    int n = 0;
    int i;

    if (out_mean)  *out_mean = 0;
    if (out_count) *out_count = 0;

    if (!peers || count <= 0)
        return false;

    for (i = 0; i < count; i++) {
        if (!peers[i].opposing)
            continue;

        /* One opponent we cannot currently measure invalidates the WHOLE
         * cohort.  Silently averaging the rest would quietly change which
         * players the target follows, which is worse than adding nothing. */
        if (peers[i].ping_ms < 0)
            return false;
        if (peers[i].age_ms > max_age_ms)
            return false;

        /* A high-ping opponent is part of the requested mean by definition
         * and is never trimmed as an outlier. */
        sum += peers[i].ping_ms;
        n++;
    }

    if (!n)
        return false;

    if (out_count) *out_count = n;
    if (out_mean)  *out_mean = (int)((sum + n / 2) / n);
    return true;
}

int pa_median_int(const int *values, int count)
{
    int tmp[PA_RTT_WINDOW];
    int i, j, n;

    if (!values || count <= 0)
        return 0;

    n = count;
    if (n > PA_RTT_WINDOW)
        n = PA_RTT_WINDOW;

    for (i = 0; i < n; i++)
        tmp[i] = values[i];

    /* Insertion sort: n <= 7, so this is cheaper and more predictable than
     * anything cleverer, and it never touches the caller's array. */
    for (i = 1; i < n; i++) {
        int key = tmp[i];
        for (j = i - 1; j >= 0 && tmp[j] > key; j--)
            tmp[j + 1] = tmp[j];
        tmp[j + 1] = key;
    }

    if (n & 1)
        return tmp[n / 2];
    return (tmp[n / 2 - 1] + tmp[n / 2]) / 2;
}

/* ======================================================================
 * 1. Absolute-target calculator
 * ====================================================================== */

void pa_config_normalize(pa_config_t *cfg)
{
    if (!cfg)
        return;

    if (cfg->mode < PA_MODE_OFF || cfg->mode > PA_MODE_AUTO)
        cfg->mode = PA_MODE_OFF;
    if (cfg->source != PA_SRC_RANGE && cfg->source != PA_SRC_PLAYERS)
        cfg->source = PA_SRC_RANGE;

    cfg->manual_ms         = pa_clamp_int(cfg->manual_ms, 0, PA_MAX_TARGET_MS);
    cfg->range_min_ms      = pa_clamp_int(cfg->range_min_ms, 0, PA_MAX_TARGET_MS);
    cfg->range_max_ms      = pa_clamp_int(cfg->range_max_ms, 0, PA_MAX_TARGET_MS);
    cfg->offset_ms         = pa_clamp_int(cfg->offset_ms, -200, 200);
    cfg->min_difference_ms = pa_clamp_int(cfg->min_difference_ms, 0, 500);
    cfg->max_ms            = pa_clamp_int(cfg->max_ms, 1, PA_MAX_TARGET_MS);

    /* A reversed pair is normalized deterministically rather than producing a
     * negative/undefined range; diagnostics report the normalized values. */
    if (cfg->range_min_ms > cfg->range_max_ms) {
        int t = cfg->range_min_ms;
        cfg->range_min_ms = cfg->range_max_ms;
        cfg->range_max_ms = t;
    }
}

void pa_range_episode_reset(pa_range_episode_t *ep, uint32_t seed)
{
    if (!ep)
        return;
    ep->chosen    = false;
    ep->target_ms = 0;
    ep->for_min   = -1;
    ep->for_max   = -1;
    ep->for_cap   = -1;
    /* Module-private xorshift.  It must never reseed or consume the shared
     * gameplay RNG, so the state lives here and nowhere else. */
    ep->rng = seed ? seed : 0x9E3779B9u;
}

static uint32_t pa_rand_next(pa_range_episode_t *ep)
{
    uint32_t x = ep->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    ep->rng = x ? x : 0x9E3779B9u;
    return ep->rng;
}

static pa_result_t pa_result_bypass(pa_status_t status)
{
    pa_result_t r;
    r.status    = status;
    r.target_ms = -1;
    r.delay_ms  = 0;
    r.capped    = false;
    return r;
}

/* The single expression of the product's core promise:
 *
 *      D = max(0, T - R)
 *
 * A configured 30 is an ABSOLUTE final RTT of 30, never `real + 30`.  If the
 * target is at or below the real RTT the honest answer is zero: latency
 * cannot be removed from a link. */
static pa_result_t pa_apply_target(int target_ms, int real_ms, bool capped)
{
    pa_result_t r;

    r.target_ms = target_ms;
    r.capped    = capped;

    if (target_ms <= real_ms) {
        r.delay_ms = 0;
        r.status   = PA_STATUS_BASELINE_LIMITED;
        return r;
    }

    r.delay_ms = target_ms - real_ms;
    r.status   = PA_STATUS_ACTIVE;
    return r;
}

pa_result_t pa_compute(const pa_config_t *cfg, const pa_inputs_t *in,
                       pa_range_episode_t *ep)
{
    pa_config_t c;
    int real_ms;

    if (!cfg || !in || !ep)
        return pa_result_bypass(PA_STATUS_OFF);

    c = *cfg;
    pa_config_normalize(&c);

    if (c.mode == PA_MODE_OFF)
        return pa_result_bypass(PA_STATUS_OFF);

    /* The live autoport scan must measure the real path, so adaptation stands
     * down completely while it runs. */
    if (in->suspended)
        return pa_result_bypass(PA_STATUS_SUSPENDED);

    if (in->fail_open)
        return pa_result_bypass(PA_STATUS_FAIL_OPEN);

    /* Never assume a real RTT of 0 before the filter has evidence: that would
     * inject the whole target as delay on the first frame after connecting. */
    if (!in->real_ready)
        return pa_result_bypass(PA_STATUS_WAITING);

    real_ms = in->real_rtt_ms;
    if (real_ms < 0)
        real_ms = 0;

    if (c.mode == PA_MODE_MANUAL) {
        /* The automatic cap deliberately does NOT apply to Manual — a manual
         * absolute target is the user's explicit instruction. */
        return pa_apply_target(c.manual_ms, real_ms, false);
    }

    if (c.source == PA_SRC_RANGE) {
        int eff_min = c.range_min_ms;
        int eff_max = c.range_max_ms;
        bool capped = false;
        int span, target;

        if (eff_min > c.max_ms) { eff_min = c.max_ms; capped = true; }
        if (eff_max > c.max_ms) { eff_max = c.max_ms; capped = true; }
        if (eff_min > eff_max)  { eff_min = eff_max; }

        /* Being already inside or above the configured band is not repairable
         * and must not be papered over with an invented delay. */
        if (real_ms >= c.range_min_ms) {
            pa_result_t r = pa_result_bypass(PA_STATUS_BASELINE_LIMITED);
            r.target_ms = ep->chosen ? ep->target_ms : eff_max;
            r.capped    = capped;
            return r;
        }

        /* Reselect only at an authorized episode boundary: a fresh episode, or
         * a configuration change that invalidates the previous choice. */
        if (!ep->chosen ||
            ep->for_min != c.range_min_ms ||
            ep->for_max != c.range_max_ms ||
            ep->for_cap != c.max_ms) {
            span = eff_max - eff_min + 1;
            if (span < 1)
                span = 1;
            target = eff_min + (int)(pa_rand_next(ep) % (uint32_t)span);
            ep->chosen    = true;
            ep->target_ms = target;
            ep->for_min   = c.range_min_ms;
            ep->for_max   = c.range_max_ms;
            ep->for_cap   = c.max_ms;
        }

        return pa_apply_target(ep->target_ms, real_ms, capped);
    }

    /* ---- Automatic / Players ---------------------------------------- */

    /* An approximate mean that silently includes a spectator, a teammate or a
     * departed opponent is a product bug, so every uncertainty is fail-closed
     * to zero added delay instead of a guess. */
    if (!in->roster_supported)
        return pa_result_bypass(PA_STATUS_UNSUPPORTED);

    if (!in->cohort_ready)
        return pa_result_bypass(PA_STATUS_WAITING);

    {
        int P = in->peer_ping_ms;
        int uncapped = P + c.offset_ms;
        int target = pa_clamp_int(uncapped, 0, c.max_ms);
        bool capped = (target != uncapped);

        if (real_ms >= P - c.min_difference_ms) {
            /* Distinguish the two honest reasons for zero: the link is already
             * as slow as (or slower than) the target we would have picked, vs
             * the gap to the opponent simply being under the threshold. */
            pa_result_t r = pa_result_bypass(real_ms >= target
                                             ? PA_STATUS_BASELINE_LIMITED
                                             : PA_STATUS_INACTIVE);
            r.target_ms = target;
            r.capped    = capped;
            return r;
        }

        return pa_apply_target(target, real_ms, capped);
    }
}

const char *pa_status_name(pa_status_t s)
{
    switch (s) {
    case PA_STATUS_OFF:              return "off";
    case PA_STATUS_ACTIVE:           return "active";
    case PA_STATUS_BASELINE_LIMITED: return "baseline limited";
    case PA_STATUS_WAITING:          return "waiting";
    case PA_STATUS_INACTIVE:         return "inactive";
    case PA_STATUS_UNSUPPORTED:      return "unsupported roster";
    case PA_STATUS_SUSPENDED:        return "suspended by autoport scan";
    case PA_STATUS_FAIL_OPEN:        return "fail-open";
    default:                         return "unknown";
    }
}

const char *pa_status_short(pa_status_t status)
{
    switch (status) {
    case PA_STATUS_ACTIVE:           return NULL;   /* caller prints the target */
    case PA_STATUS_OFF:              return "off";
    /* The case the PO hit: a link already slower than the requested target.
     * Nothing is added and nothing can be — say so instead of implying work. */
    case PA_STATUS_BASELINE_LIMITED: return "ping above target";
    case PA_STATUS_WAITING:          return "measuring";
    case PA_STATUS_INACTIVE:         return "gap under minimum";
    case PA_STATUS_UNSUPPORTED:      return "no roster";
    case PA_STATUS_SUSPENDED:        return "port scan";
    case PA_STATUS_FAIL_OPEN:        return "direct, overflow";
    default:                         return "unknown";
    }
}

const char *pa_compact_mode_label(const pa_config_t *cfg, pa_status_t status)
{
    /* Purely the CONFIGURED mode. It used to fold the effective state in here
     * (returning "auto-wait"), which made one token try to answer two
     * questions and left Manual with no way to say "not working". The HUD now
     * prints this label next to an explicit on/off and a reason from
     * pa_status_short(), which is strictly more informative. */
    (void)status;

    if (!cfg || cfg->mode == PA_MODE_OFF)
        return "off";
    if (cfg->mode == PA_MODE_MANUAL)
        return "manual";
    return cfg->source == PA_SRC_PLAYERS ? "auto-players" : "auto-range";
}

/* ======================================================================
 * 2. Raw RTT filter
 * ====================================================================== */

void pa_rtt_reset(pa_rtt_filter_t *f)
{
    if (!f)
        return;
    memset(f, 0, sizeof(*f));
}

void pa_rtt_add(pa_rtt_filter_t *f, int sample_ms)
{
    if (!f)
        return;

    /* A negative or absurd sample means the timestamps were not comparable;
     * feeding it in would corrupt the controller baseline. */
    if (sample_ms < 0 || sample_ms > 10000)
        return;

    f->window[f->head] = sample_ms;
    f->head = (f->head + 1) % PA_RTT_WINDOW;
    if (f->filled < PA_RTT_WINDOW)
        f->filled++;
    if (f->accepted < 0xFFFFFFFFu)
        f->accepted++;

    {
        /* Median first so one spike cannot move the target, then a modest
         * EWMA so a genuine path change still converges within a few of the
         * default one-second evaluations. */
        float med = (float)pa_median_int(f->window, f->filled);
        if (!f->have_ewma) {
            f->ewma = med;
            f->have_ewma = true;
        } else {
            f->ewma = f->ewma + 0.35f * (med - f->ewma);
        }
    }
}

bool pa_rtt_ready(const pa_rtt_filter_t *f)
{
    return f && f->filled >= PA_RTT_MIN_SAMPLES && f->have_ewma;
}

int pa_rtt_value(const pa_rtt_filter_t *f)
{
    if (!pa_rtt_ready(f))
        return -1;
    return (int)(f->ewma + 0.5f);
}

bool pa_rtt_sample_real(bool wire_valid, unsigned wire_sent, unsigned acked_at,
                        int *out_ms)
{
    if (!out_ms)
        return false;
    /* No wire timestamp means the datagram never physically left: a
     * cl_fuzzhack-skipped sequence, or a history slot that wrapped.  A
     * guessed value here would silently corrupt the controller baseline. */
    if (!wire_valid)
        return false;
    if ((int)(acked_at - wire_sent) < 0)
        return false;
    *out_ms = (int)(acked_at - wire_sent);
    return true;
}

bool pa_rtt_sample_effective(unsigned logical_sent, unsigned acked_at,
                             int *out_ms)
{
    if (!out_ms)
        return false;
    if ((int)(acked_at - logical_sent) < 0)
        return false;
    *out_ms = (int)(acked_at - logical_sent);
    return true;
}

/* ======================================================================
 * 3. Lossless FIFO datagram scheduler
 * ====================================================================== */

void pa_queue_init(pa_queue_t *q, pa_qentry_t *entries, unsigned char *bytes)
{
    if (!q)
        return;
    memset(q, 0, sizeof(*q));
    q->entries = entries;
    q->bytes   = bytes;
}

void pa_queue_clear(pa_queue_t *q)
{
    if (!q)
        return;
    q->head = q->count = 0;
    q->byte_tail = q->byte_used = 0;
    q->last_deadline = 0;
    q->last_deadline_valid = false;
    /* Serial counters and diagnostics intentionally survive a clear so the
     * lifetime totals in ping_adapt_info stay meaningful. */
    q->release_serial = q->enqueue_serial;
}

bool pa_queue_enqueue(pa_queue_t *q, unsigned now, unsigned delay_ms,
                      unsigned seq, int dup_index, int dup_count,
                      bool fragment, unsigned generation,
                      const void *data, unsigned len)
{
    unsigned pad, need, offset;
    pa_qentry_t *e;

    if (!q || !q->entries || !q->bytes || !data)
        return false;
    if (len == 0 || len > PA_MAX_DATAGRAM)
        return false;
    if (q->count >= PA_QUEUE_MAX_DATAGRAMS)
        return false;

    /* The payload ring never splits a datagram across the end: if the tail
     * cannot hold it contiguously we pad to the wrap point and account for
     * the padding, so `byte_used` always tells the truth. */
    pad = (q->byte_tail + len > PA_QUEUE_MAX_BYTES)
        ? (PA_QUEUE_MAX_BYTES - q->byte_tail) : 0;
    need = pad + len;
    if (need > PA_QUEUE_MAX_BYTES - q->byte_used)
        return false;

    offset = pad ? 0 : q->byte_tail;
    memcpy(q->bytes + offset, data, len);

    q->byte_tail = offset + len;
    if (q->byte_tail >= PA_QUEUE_MAX_BYTES)
        q->byte_tail = 0;
    q->byte_used += need;

    e = &q->entries[(q->head + q->count) % PA_QUEUE_MAX_DATAGRAMS];
    e->seq         = seq;
    e->dup_index   = dup_index;
    e->dup_count   = dup_count;
    e->fragment    = fragment;
    e->generation  = generation;
    e->enqueued_at = now;
    e->offset      = offset;
    e->len         = len;
    e->alloc       = need;
    e->serial      = q->enqueue_serial++;

    /* Invariant: an effective deadline is never earlier than the previous
     * queued deadline.  A target DECREASE therefore applies to new packets
     * without ever letting one overtake the existing backlog. */
    e->deadline = now + delay_ms;
    if (q->last_deadline_valid && (int)(e->deadline - q->last_deadline) < 0)
        e->deadline = q->last_deadline;
    q->last_deadline = e->deadline;
    q->last_deadline_valid = true;

    q->count++;
    q->total_enqueued++;
    if (q->count > q->peak_count)
        q->peak_count = q->count;
    if (q->byte_used > q->peak_bytes)
        q->peak_bytes = q->byte_used;
    return true;
}

static void pa_queue_release_front(pa_queue_t *q, pa_emit_fn emit, void *user)
{
    pa_qentry_t *e = &q->entries[q->head];

    /* Proves release order rather than asserting it in prose: any out-of-order
     * release would bump a counter the contract requires to stay at zero. */
    if (e->serial != q->release_serial)
        q->introduced_reorders++;
    q->release_serial = e->serial + 1;

    if (emit)
        emit(e, q->bytes + e->offset, user);

    q->byte_used -= e->alloc;
    q->head = (q->head + 1) % PA_QUEUE_MAX_DATAGRAMS;
    q->count--;
    q->total_released++;

    if (q->count == 0) {
        q->byte_tail = 0;
        q->last_deadline_valid = false;
    }
}

void pa_queue_pump(pa_queue_t *q, unsigned now, pa_emit_fn emit, void *user)
{
    if (!q || !q->entries)
        return;

    while (q->count) {
        pa_qentry_t *e = &q->entries[q->head];
        if ((int)(now - e->deadline) < 0)
            break;
        pa_queue_release_front(q, emit, user);
    }
}

void pa_queue_flush_all(pa_queue_t *q, pa_emit_fn emit, void *user)
{
    if (!q || !q->entries)
        return;
    while (q->count)
        pa_queue_release_front(q, emit, user);
}

unsigned pa_queue_drop_generation(pa_queue_t *q, unsigned live_generation)
{
    unsigned dropped = 0;

    if (!q || !q->entries || !q->count)
        return 0;

    /* Connection generations only ever increase, and the queue is strictly
     * FIFO by enqueue time, so every stale entry is a PREFIX of the queue.
     * Popping from the front is therefore exact and needs no scratch buffer
     * and no byte re-packing.
     *
     * These bytes are the one thing this subsystem is allowed to discard, and
     * only because emitting them would send a previous connection's datagram
     * to a new remote endpoint.  They are deliberately NOT counted as
     * introduced drops: nothing was lost from the live session. */
    while (q->count) {
        pa_qentry_t *e = &q->entries[q->head];
        if (e->generation == live_generation)
            break;

        q->release_serial = e->serial + 1;
        q->byte_used -= e->alloc;
        q->head = (q->head + 1) % PA_QUEUE_MAX_DATAGRAMS;
        q->count--;
        dropped++;
    }

    if (!q->count) {
        q->byte_tail = 0;
        q->byte_used = 0;
        q->last_deadline_valid = false;
    }

    return dropped;
}

unsigned pa_queue_next_due_in(const pa_queue_t *q, unsigned now)
{
    const pa_qentry_t *e;

    if (!q || !q->entries || !q->count)
        return PA_NO_DEADLINE;

    e = &q->entries[q->head];
    if ((int)(now - e->deadline) >= 0)
        return 0;
    return e->deadline - now;
}

unsigned pa_queue_oldest_age(const pa_queue_t *q, unsigned now)
{
    if (!q || !q->entries || !q->count)
        return 0;
    return now - q->entries[q->head].enqueued_at;
}

unsigned pa_queue_bytes(const pa_queue_t *q)
{
    return q ? q->byte_used : 0;
}

/* ======================================================================
 * 4. OpenFFA `players` response grammar
 *
 * Authority: O:\Claude2\openffa-master\g_cmds.c Cmd_Players_f().
 *
 *   header  "id score ping time name            idle %s\n"
 *   rule    "-- ----- ---- ---- --------------- ---- %s\n"
 *   row     "%2d %5s %4d %4s %-15s %4s %s\n"
 *
 * The trailing `%s` is the address column and is present only for an admin
 * reply; the header tells us which shape to expect, so the number of trailing
 * tokens after the (space-bearing) name is never guessed.
 * ====================================================================== */

static const char *pa_skip_spaces(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static bool pa_parse_uint(const char **sp, int *out)
{
    const char *s = *sp;
    int v = 0;
    int digits = 0;

    while (*s >= '0' && *s <= '9') {
        if (digits > 8)
            return false;
        v = v * 10 + (*s - '0');
        s++;
        digits++;
    }
    if (!digits)
        return false;
    *out = v;
    *sp = s;
    return true;
}

/* Copy the next whitespace-delimited token. */
static bool pa_next_token(const char **sp, char *out, size_t out_size)
{
    const char *s = pa_skip_spaces(*sp);
    size_t n = 0;

    if (!*s)
        return false;
    while (*s && *s != ' ' && *s != '\t') {
        if (n + 1 >= out_size)
            return false;
        out[n++] = *s++;
    }
    out[n] = '\0';
    *sp = s;
    return n > 0;
}

static void pa_rtrim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

/* Remove and validate the last whitespace-delimited token of `s`. */
static bool pa_strip_last_token(char *s, char *token, size_t token_size)
{
    size_t n = strlen(s);
    size_t start;

    if (!n)
        return false;
    start = n;
    while (start && s[start - 1] != ' ' && s[start - 1] != '\t')
        start--;
    if (n - start == 0 || n - start + 1 > token_size)
        return false;
    memcpy(token, s + start, n - start);
    token[n - start] = '\0';
    s[start] = '\0';
    pa_rtrim(s);
    return true;
}

/* "-" or "12" or "3:07" */
static bool pa_is_time_or_idle_token(const char *t)
{
    int seen_digit = 0;
    int colons = 0;

    if (!t || !*t)
        return false;
    if (!strcmp(t, "-"))
        return true;
    while (*t) {
        if (*t >= '0' && *t <= '9') {
            seen_digit = 1;
        } else if (*t == ':') {
            if (++colons > 1 || !seen_digit)
                return false;
        } else {
            return false;
        }
        t++;
    }
    return seen_digit != 0;
}

pa_ffa_line_t pa_ffa_classify_line(const char *line, bool *has_address,
                                   pa_ffa_row_t *out_row)
{
    char work[512];
    const char *s;
    char tok[64];
    int slot, ping;
    bool spect;

    if (!line || !has_address || !out_row)
        return PA_FFA_LINE_OTHER;

    /* A response longer than this cannot be an OpenFFA players line; refusing
     * it keeps the parser's time and byte budget strictly bounded. */
    if (strlen(line) >= sizeof(work))
        return PA_FFA_LINE_OTHER;

    /* Header: exact prefix, exact column names, `address` only when admin. */
    if (!strncmp(line, "id score ping time name", 23)) {
        const char *idle = strstr(line, "idle");
        if (!idle)
            return PA_FFA_LINE_OTHER;
        *has_address = strstr(idle, "address") != NULL;
        return PA_FFA_LINE_HEADER;
    }

    if (!strncmp(line, "-- ----- ---- ---- --------------- ----", 39))
        return PA_FFA_LINE_SEPARATOR;

    /* Row. */
    s = pa_skip_spaces(line);
    if (!pa_parse_uint(&s, &slot))
        return PA_FFA_LINE_OTHER;
    if (slot < 0 || slot >= 256)
        return PA_FFA_LINE_OTHER;
    if (*s != ' ')
        return PA_FFA_LINE_OTHER;

    if (!pa_next_token(&s, tok, sizeof(tok)))
        return PA_FFA_LINE_OTHER;
    if (!strcmp(tok, "SPECT")) {
        spect = true;
    } else {
        const char *p = tok;
        int score;
        if (*p == '-')
            p++;
        if (!pa_parse_uint(&p, &score) || *p)
            return PA_FFA_LINE_OTHER;
        spect = false;
    }

    s = pa_skip_spaces(s);
    if (!pa_parse_uint(&s, &ping))
        return PA_FFA_LINE_OTHER;
    if (ping < 0 || ping > 9999)
        return PA_FFA_LINE_OTHER;
    if (*s != ' ')
        return PA_FFA_LINE_OTHER;

    if (!pa_next_token(&s, tok, sizeof(tok)))
        return PA_FFA_LINE_OTHER;
    if (!pa_is_time_or_idle_token(tok))
        return PA_FFA_LINE_OTHER;

    if (*s != ' ')
        return PA_FFA_LINE_OTHER;
    s++;    /* exactly one separator before the fixed-width name field */

    /* Everything left is `name` (which may contain spaces), then the idle
     * token, then optionally the address token. */
    if (strlen(s) >= sizeof(work))
        return PA_FFA_LINE_OTHER;
    memcpy(work, s, strlen(s) + 1);
    pa_rtrim(work);

    if (*has_address) {
        char addr[64];
        if (!pa_strip_last_token(work, addr, sizeof(addr)))
            return PA_FFA_LINE_OTHER;
    }

    if (!pa_strip_last_token(work, tok, sizeof(tok)))
        return PA_FFA_LINE_OTHER;
    if (!pa_is_time_or_idle_token(tok))
        return PA_FFA_LINE_OTHER;

    if (!work[0] || strlen(work) >= PA_NAME_SIZE)
        return PA_FFA_LINE_OTHER;

    out_row->slot      = slot;
    out_row->ping      = ping;
    out_row->spectator = spect;
    memcpy(out_row->name, work, strlen(work) + 1);
    return PA_FFA_LINE_ROW;
}

/* ======================================================================
 * 5. OpenTDM spectator-string grammar
 *
 * Authority: O:\Claude2\opentdm-master\g_tdm_client.c:118 / :120 —
 *   va("%s (%s)", netname, teaminfo[team].name) in ordinary teamplay;
 *   a bare name for active true/pseudo-1v1 duelists and spectators.
 * Current team A/B name configstrings disambiguate the bare duelists.
 * ====================================================================== */

/* The label is the LAST parenthesised group, so a player name that itself
 * contains parentheses cannot make a spectator look like a team member. */
static const char *pa_tdm_label_open(const char *cs, const char **close_out)
{
    const char *open = NULL, *close = NULL, *p;

    for (p = cs; *p; p++) {
        if (*p == '(')
            open = p;
        else if (*p == ')')
            close = p;
    }
    if (!open || !close || close <= open + 1)
        return NULL;
    *close_out = close;
    return open;
}

bool pa_tdm_parse_team_label(const char *cs, char *out, size_t out_size)
{
    const char *open, *close;
    size_t len;

    if (!cs || !*cs || !out || out_size < 2)
        return false;

    open = pa_tdm_label_open(cs, &close);
    if (!open)
        return false;

    len = (size_t)(close - open - 1);
    if (len == 0)
        return false;
    if (len >= out_size)
        len = out_size - 1;

    memcpy(out, open + 1, len);
    out[len] = '\0';
    return true;
}

bool pa_tdm_parse_player_name(const char *cs, char *out, size_t out_size)
{
    const char *open, *close;
    size_t len;

    if (!cs || !*cs || !out || out_size < 2)
        return false;

    open = pa_tdm_label_open(cs, &close);
    len = open ? (size_t)(open - cs) : strlen(cs);

    /* Drop the single space the mod inserts before "(team)". */
    while (len && (cs[len - 1] == ' ' || cs[len - 1] == '\t'))
        len--;
    if (!len)
        return false;
    if (len >= out_size)
        return false;

    memcpy(out, cs, len);
    out[len] = '\0';
    return true;
}

static bool pa_tdm_copy_trimmed(const char *src, char *out, size_t out_size)
{
    const char *end;
    size_t len;

    if (!src || !out || out_size < 2)
        return false;

    while (*src == ' ' || *src == '\t')
        src++;
    end = src + strlen(src);
    while (end > src && (end[-1] == ' ' || end[-1] == '\t'))
        end--;

    len = (size_t)(end - src);
    if (!len || len >= out_size)
        return false;
    memcpy(out, src, len);
    out[len] = '\0';
    return true;
}

bool pa_tdm_resolve_team(const char *published, const char *slot_name,
                         const char *team_a_name, const char *team_b_name,
                         char *out, size_t out_size)
{
    char published_name[64];
    char published_team[64];
    char team_a[64];
    char team_b[64];
    const char *identity;
    bool match_a, match_b;

    if (!published || !slot_name || !*slot_name || !out || out_size < 2)
        return false;
    if (!pa_tdm_copy_trimmed(team_a_name, team_a, sizeof(team_a)) ||
        !pa_tdm_copy_trimmed(team_b_name, team_b, sizeof(team_b)) ||
        !strcmp(team_a, team_b))
        return false;
    if (!pa_tdm_parse_player_name(published, published_name,
                                  sizeof(published_name)) ||
        strcmp(published_name, slot_name))
        return false;

    if (pa_tdm_parse_team_label(published, published_team,
                                sizeof(published_team)))
        identity = published_team;       /* ordinary TDM */
    else if (!strcmp(published, slot_name))
        identity = slot_name;            /* real/pseudo 1v1 */
    else
        return false;

    match_a = !strcmp(identity, team_a);
    match_b = !strcmp(identity, team_b);
    if (match_a == match_b)               /* neither or ambiguous */
        return false;

    return pa_tdm_copy_trimmed(match_a ? team_a : team_b, out, out_size);
}

bool pa_ffa_parse_role_broadcast(const char *line, char *name, size_t name_size,
                                 bool *entered)
{
    static const char *k_entered = " entered the game (";
    static const char *k_left    = " moved to the sidelines (";
    static const char *k_disconnected = " disconnected";
    const char *hit;
    size_t n;
    bool is_entered;

    if (!line || !name || !name_size || !entered)
        return false;

    hit = strstr(line, k_entered);
    is_entered = hit != NULL;
    if (!hit)
        hit = strstr(line, k_left);
    if (!hit) {
        const char *disc = strstr(line, k_disconnected);
        const char *tail = disc ? disc + strlen(k_disconnected) : NULL;
        if (disc && (*tail == '\0' || *tail == '\n' ||
                     (tail[0] == ' ' && tail[1] == '('))) {
            hit = disc;
            is_entered = false;
        }
    }
    if (!hit || hit == line)
        return false;

    n = (size_t)(hit - line);
    if (n + 1 > name_size || n + 1 > PA_NAME_SIZE)
        return false;

    memcpy(name, line, n);
    name[n] = '\0';
    *entered = is_entered;
    return true;
}
