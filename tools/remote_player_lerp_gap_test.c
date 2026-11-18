/* Behavioral tests: compiled against the same implementation as the client. */
#include "remote_player_lerp.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); failures++; } } while (0)

static void render(rpl_history_t *h, int time, unsigned real, float extra,
                   float limit, bool paused, rpl_result_t *r)
{
#ifdef RPL_TEST_BASELINE
    (void)limit;
    RPL_Render(h, time, real, extra, paused, r);
#else
    RPL_Render(h, time, real, extra, limit, paused, r);
#endif
}

static void cadence(int hz, int period, int render_ms, float limit)
{
    rpl_history_t h;
    rpl_sample_t s = {0};
    rpl_result_t r;
    int next = 1, holds = 0, total = 0;
    float previous = 0, peak = 0, max_age = 0;
    float nominal = 1000.f / hz;
    RPL_Reset(&h, &s, nominal);
    for (int t = 0; t <= 12000; t += render_ms) {
        while ((int)lround(next * 1000.0 / hz) <= t) {
            s.time = (int)lround(next++ * 1000.0 / hz);
            s.origin[0] = (s.time / period) * period * .3f;
            s.frame = (s.time / 100) % 6;
            RPL_Push(&h, &s);
        }
        int ct = t - (int)ceilf(nominal);
        if (ct > s.time) ct = s.time;
        render(&h, ct, t, 0, limit, false, &r);
        CHECK(isfinite(r.origin[0]));
        CHECK(r.origin[0] <= s.origin[0] + .001f);
        CHECK(r.origin[0] >= previous - .001f);
        CHECK(r.backlerp >= 0 && r.backlerp <= 1);
        if (t > 6000) {
            float dx = r.origin[0] - previous;
            total++;
            holds += fabsf(dx) < .0001f;
            if (dx * 1000 / render_ms > peak) peak = dx * 1000 / render_ms;
            if (ct - h.render_time > max_age) max_age = ct - h.render_time;
        }
        previous = r.origin[0];
    }
    printf("cadence hz=%d period=%d render_ms=%d limit=%.0f holds=%d/%d peak=%.2f age=%.2f learned=%.2f\n",
           hz, period, render_ms, limit, holds, total, peak, max_age, h.period);
    /* A sufficient budget covers the learned interval and snapshot phase. */
    if (period + nominal <= limit + .01f) {
        CHECK(holds < total / 50 + 1);
        CHECK(peak < 750); /* excludes compressing long movement into one tick */
    }
    CHECK(max_age <= limit - nominal + .1f);
}

static void lifecycle(void)
{
    rpl_history_t h;
    rpl_sample_t s = {0};
    rpl_result_t r;
    RPL_Reset(&h, &s, 1000.f / 60);
    int next = 1;
    float previous = 0;
    for (int t = 0; t <= 8000; t += 4) {
        while (next * 1000 / 60 <= t) {
            s.time = next++ * 1000 / 60;
            if (s.time < 2000) s.origin[0] = (s.time / 50) * 15;
            else if (s.time < 5000) s.origin[0] = 585;
            else s.origin[0] = 585 - ((s.time - 5000) / 50) * 15;
            s.frame = (s.time / 100) % 6;
            s.angles[1] = s.time < 5000 ? 350 : 10;
            RPL_Push(&h, &s);
        }
        render(&h, t - 17, t, 0, 250, false, &r);
        if (t > 2250 && t < 5000) CHECK(fabsf(r.origin[0] - 585) < .001f);
        if (t > 5200) CHECK(r.origin[0] <= previous + .001f);
        CHECK(r.origin[0] <= 585.001f);
        CHECK(r.backlerp >= 0 && r.backlerp <= 1);
        previous = r.origin[0];
    }
    CHECK(h.period < 101); /* one genuine pause must not poison the estimator */
    rpl_sample_t stale = s; stale.time--;
    int count = h.poses_count;
    RPL_Push(&h, &stale);
    CHECK(h.poses_count == count);
    float frozen = h.render_time;
    render(&h, 7983, 10000, 60, 250, true, &r);
    CHECK(h.render_time == frozen);
    /* Complete gap, then a new epoch/teleport/identity must not leak history. */
    s.time = 20000; s.origin[0] = -900; s.frame = 9;
    RPL_Reset(&h, &s, 25);
    render(&h, 19975, 20000, 0, 250, false, &r);
    CHECK(r.origin[0] == -900 && r.frame == 9 && r.oldframe == 9);
    s.time += 3000; s.origin[0] += 15;
    RPL_Push(&h, &s);
    render(&h, s.time - 25, 23000, 80, 100, false, &r);
    CHECK(isfinite(r.origin[0]) && r.origin[0] >= -900 && r.origin[0] <= -885);
    CHECK(h.render_time >= s.time - 100);
    puts("lifecycle: complete");
}

static void jitter_and_loss(void)
{
    const int gaps[] = {50, 33, 67, 150, 100, 50, 200, 83, 117, 66, 134};
    rpl_history_t h, healthy;
    rpl_sample_t s = {0}, regular = {0};
    rpl_result_t r, other;
    RPL_Reset(&h, &s, 1000.f/60);
    RPL_Reset(&healthy, &regular, 1000.f/60);
    int next = 1, next_move = 50, index = 0;
    float previous = 0, peak = 0;
    int holds = 0, total = 0;
    for (int t = 0; t <= 20000; t += 4) {
        while (next * 1000 / 60 <= t) {
            int at = next++ * 1000 / 60;
            regular.time = at; regular.origin[0] = at * .3f;
            RPL_Push(&healthy, &regular);
            /* Separate observer-channel packet loss, including a 1.5 s gap. */
            if ((at >= 9000 && at < 10500) || (at > 13000 && next % 7 == 0)) continue;
            s.time = at;
            while (next_move <= at) {
                s.origin[0] = next_move * .3f;
                next_move += gaps[index++ % (sizeof(gaps)/sizeof(*gaps))];
            }
            s.frame = (at / 100) % 6;
            RPL_Push(&h, &s);
        }
        int ct = t - 17;
        if (ct > s.time) ct = s.time;
        float limit = t < 7000 ? 250 : t < 12500 ? 100 : 1000;
        render(&h, ct, t, 35, limit, false, &r);
        render(&healthy, t - 17, t, 0, limit, false, &other);
        CHECK(isfinite(r.origin[0]));
        CHECK(r.origin[0] >= previous - .01f);
        CHECK(r.origin[0] <= s.origin[0] + .01f);
        CHECK(h.render_time >= ct - (limit - h.nominal) - .01f);
        CHECK(healthy.period < 18); /* another player's loss changes no history */
        if (t > 3000) {
            float speed = (r.origin[0] - previous) / .004f;
            if (speed > peak) peak = speed;
            holds += fabsf(r.origin[0] - previous) < .0001f;
            total++;
        }
        previous = r.origin[0];
    }
    printf("jitter/loss/limit-change/shield: holds=%d/%d peak=%.2f\n", holds, total, peak);
    CHECK(peak < 10000); /* causal baseline: >110000 after the observer gap */
    /* After delivery resumes, the budget cannot turn into a permanent backlog. */
    CHECK(h.render_time > s.time - 1001);
}

int main(void)
{
    const int periods[] = {17, 33, 50, 100, 150, 200, 300, 500, 750, 1000, 2000};
    for (unsigned i = 0; i < sizeof(periods)/sizeof(*periods); i++) {
        cadence(60, periods[i], 4, 250);
        cadence(60, periods[i], 4, 1000);
    }
    for (int hz = 20; hz <= 100; hz += 10) {
        cadence(hz, 200, 4, 250);
        cadence(hz, 200, 16, 250);
    }
    lifecycle();
    jitter_and_loss();
    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
