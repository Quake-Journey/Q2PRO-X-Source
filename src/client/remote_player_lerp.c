/* Q2PRO-X: high-rate snapshots can repeat a 30 pps player's position.
 * Interpolate the distinct observations, not each repeated snapshot pair.
 * A small bounded history supplies a real future endpoint; no extrapolation.
 * Classic 10 Hz and the local player never enter this module. */
#include "remote_player_lerp.h"
#include <math.h>
#include <string.h>

static float clip(float x, float lo, float hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static void append(rpl_sample_t *a, int *n, const rpl_sample_t *s)
{
    if (*n == RPL_HISTORY) {
        memmove(a, a + 1, (RPL_HISTORY - 1) * sizeof(*a));
        --*n;
    }
    a[(*n)++] = *s;
}

void RPL_Reset(rpl_history_t *h, const rpl_sample_t *s, float nominal_ms)
{
    memset(h, 0, sizeof(*h));
    h->nominal = nominal_ms;
    h->period = nominal_ms;
    append(h->poses, &h->poses_count, s);
    append(h->positions, &h->positions_count, s);
}

static void interval(rpl_history_t *h, int dt)
{
    h->intervals[h->interval_next] = dt;
    h->interval_next = (h->interval_next + 1) & 15;
    if (h->intervals_count < 16) h->intervals_count++;
    int sorted[16];
    memcpy(sorted, h->intervals, h->intervals_count * sizeof(*sorted));
    for (int i = 1; i < h->intervals_count; i++) {
        int v = sorted[i], j = i;
        while (j && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1]; j--;
        }
        sorted[j] = v;
    }
    int rank = (h->intervals_count - 1) * 9 / 10;
    h->period = clip((float)sorted[rank], h->nominal, RPL_MAX_DELAY);
}

void RPL_Push(rpl_history_t *h, const rpl_sample_t *s)
{
    if (!h->poses_count || s->time <= h->poses[h->poses_count - 1].time)
        return;
    append(h->poses, &h->poses_count, s);
    rpl_sample_t *last = &h->positions[h->positions_count - 1];
    if (!memcmp(last->origin, s->origin, sizeof(s->origin)))
        return;  /* duplicates are not new motion endpoints */

    int dt = s->time - last->time;
    bool long_gap = dt > fmaxf(100.0f, h->period * 2.0f);
    /* A single pause is not a new send rate. Repeated similar long intervals,
     * however, must be learned: the old 100 ms rejection permanently labelled
     * every low-rate moving source as stop/start. Confirmation is per entity,
     * uses accepted server time, and never advances authoritative state. */
    if (long_gap && dt <= RPL_MAX_DELAY) {
        if (h->slow_count && fabsf((float)dt - h->slow_interval)
            <= fmaxf(2 * h->nominal, h->slow_interval * 0.35f)) {
            h->slow_count++;
        } else {
            h->slow_count = 1;
        }
        h->slow_interval = dt;
        if (h->slow_count >= 3) {
            h->intervals_count = h->interval_next = 0;
            interval(h, dt);
            long_gap = false;
            h->slow_count = 0;
        }
    } else {
        h->slow_count = 0;
    }
    /* Unconfirmed pauses retain an anchor near the new observation. Do not
     * spread one new step over seconds spent standing still or disconnected. */
    h->discontinuity = long_gap || dt > RPL_MAX_DELAY;
    if (h->discontinuity) {
        rpl_sample_t hold = *last;
        hold.time = s->time - (int)ceilf(h->period);
        append(h->positions, &h->positions_count, &hold);
    } else {
        interval(h, dt);
    }
    append(h->positions, &h->positions_count, s);
}

static void bracket(const rpl_sample_t *a, int n, float t,
                    const rpl_sample_t **lo, const rpl_sample_t **hi, float *f)
{
    *lo = *hi = &a[0]; *f = 0;
    for (int i = 1; i < n; i++) {
        *hi = &a[i];
        if (t < a[i].time) {
            *f = clip((t - (*lo)->time) / (a[i].time - (*lo)->time), 0, 1);
            return;
        }
        *lo = *hi;
    }
}

void RPL_Render(rpl_history_t *h, int client_time, unsigned realtime,
                float extra_delay_ms, float max_delay_ms, bool paused, rpl_result_t *out)
{
    const rpl_sample_t *a, *b;
    float f;
    /* cl.time already has one snapshot of interpolation. Learn each source's
     * cadence, subject to the user's finite total delay budget. A healthy
     * player's delay is not raised by another player's slower connection.
     * Network God's optional delay shares, rather than exceeds, this budget. */
    max_delay_ms = isfinite(max_delay_ms) ? clip(max_delay_ms, 100, RPL_MAX_DELAY)
                                        : RPL_DEFAULT_DELAY;
    float delay = clip(fmaxf(h->nominal * 2, h->period + h->nominal)
                       + extra_delay_ms, h->nominal, max_delay_ms);
    float target = client_time - (delay - h->nominal);
    unsigned elapsed = realtime - h->render_realtime;
    if (!h->rendered || (elapsed > 250 && !paused)) {
        h->render_time = target;
        h->rendered = true;
    } else if (elapsed && !paused) {
        /* Changes in buffer depth / snapshot arrival phase must not rewind
         * a running model. Adjust the presentation clock's speed instead. */
        float error = target - (h->render_time + elapsed);
        float speed = clip(1 + error * 0.01f, 0.5f, 1.1f);
        h->render_time += elapsed * speed;
    }
    h->render_realtime = realtime;
    const rpl_sample_t *latest = &h->positions[h->positions_count - 1];
    bool recovery_start = !paused && h->shown_valid && h->starved
        && latest->time != h->shown_sample_time
        && (h->discontinuity || h->period > max_delay_ms);
    if (recovery_start) {
        memcpy(h->recovery_from, h->shown, sizeof(h->shown));
        h->recovery_duration = fminf(100, max_delay_ms * .5f);
        h->recovery_time = 0;
        if (h->discontinuity)
            h->render_time = latest->time;
    } else if (!paused) {
        h->recovery_time = fminf(h->recovery_duration, h->recovery_time + elapsed);
    }
    float recovery_reserve = h->recovery_time < h->recovery_duration
        ? h->recovery_duration : 0;
    /* A missing packet burst or reducing the limit must not leave the clock
     * catching up for seconds. Reserve part of the same delay budget for a
     * short correction after starvation. Never extrapolate unknown movement. */
    if (!paused)
        h->render_time = fmaxf(h->render_time,
            client_time - (max_delay_ms - recovery_reserve - h->nominal));
    h->render_time = clip(h->render_time, (float)h->poses[0].time,
                         (float)h->poses[h->poses_count - 1].time);

    bracket(h->positions, h->positions_count, h->render_time, &a, &b, &f);
    for (int i = 0; i < 3; i++) out->origin[i] = a->origin[i] + f * (b->origin[i] - a->origin[i]);
    if (recovery_reserve > 0) {
        float blend = clip(h->recovery_time / h->recovery_duration, 0, 1);
        for (int i = 0; i < 3; i++)
            out->origin[i] = h->recovery_from[i] + blend * (out->origin[i] - h->recovery_from[i]);
    }
    memcpy(h->shown, out->origin, sizeof(h->shown));
    h->shown_valid = true;
    h->shown_sample_time = latest->time;
    h->starved = h->render_time >= latest->time;
    bracket(h->poses, h->poses_count, h->render_time, &a, &b, &f);
    for (int i = 0; i < 3; i++) {
        float d = fmodf(b->angles[i] - a->angles[i], 360);
        if (d > 180) d -= 360;
        if (d < -180) d += 360;
        out->angles[i] = a->angles[i] + f * d;
    }
    /* Preserve 10 Hz alias animation, on the SAME presentation clock. Keep
     * earlier poses when a newer network animation has already arrived. */
    out->frame = out->oldframe = h->poses[0].frame;
    out->backlerp = 0;
    for (int i = 1; i < h->poses_count; i++) {
        if (h->poses[i].frame == h->poses[i - 1].frame) continue;
        float start = h->poses[i].time - h->nominal;
        if (start > h->render_time) break;
        out->oldframe = h->poses[i - 1].frame;
        out->frame = h->poses[i].frame;
        out->backlerp = 1 - clip((h->render_time - start) / 100, 0, 1);
    }
}
