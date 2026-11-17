/* Behavioural test for the production own-hit filter core. */

#include "own_hit_filter_core.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

typedef struct {
    int emitted;
    q2px_own_hit_event_t last;
} sink_t;

static void check(int condition, const char *name)
{
    checks++;
    if (!condition) {
        failures++;
        printf("RED : %s\n", name);
    }
}

static void capture(const q2px_own_hit_event_t *event, void *user)
{
    sink_t *sink = user;
    sink->emitted++;
    sink->last = *event;
}

static q2px_own_hit_event_t normal_armor_event(void)
{
    q2px_own_hit_event_t event;
    memset(&event, 0, sizeof(event));
    event.visual = Q2PX_OWN_HIT_ARMOR_BULLET_SPARK;
    event.pos[0] = 12.0f;
    event.pos[2] = 20.0f;
    event.dir[0] = 1.0f;
    return event;
}

static q2px_own_hit_event_t blood_event(float x)
{
    q2px_own_hit_event_t event;
    memset(&event, 0, sizeof(event));
    event.visual = Q2PX_OWN_HIT_BLOOD;
    event.pos[0] = x;
    event.pos[2] = 20.0f;
    event.dir[0] = 1.0f;
    return event;
}

static void submit_or_emit(q2px_own_hit_filter_t *filter, bool hide_own,
                           const q2px_own_hit_event_t *event, sink_t *sink)
{
    if (q2px_own_hit_filter_submit(filter, hide_own, event->visual,
                                   event->pos, event->dir)
        == Q2PX_OWN_HIT_DRAW_NOW)
        capture(event, sink);
}

static void test_own_normal_armor_hidden_in_both_packet_orders(void)
{
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    q2px_own_hit_event_t event = normal_armor_event();
    q2px_own_hit_filter_t filter;
    sink_t sink;

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    check(q2px_own_hit_filter_submit(&filter, true, event.visual,
                                     event.pos, event.dir)
              == Q2PX_OWN_HIT_DEFERRED,
          "TE-before-frame: nearby armor visual is deferred");
    q2px_own_hit_filter_frame(&filter, true, 1000, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    q2px_own_hit_filter_end(&filter, true, 1000, origin, capture, &sink);
    check(sink.emitted == 0,
          "TE-before-frame: own normal-armor visual is hidden");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 2000, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    check(q2px_own_hit_filter_submit(&filter, true, event.visual,
                                     event.pos, event.dir)
              == Q2PX_OWN_HIT_DEFERRED,
          "frame-before-TE: nearby armor visual is deferred");
    q2px_own_hit_filter_end(&filter, true, 2000, origin, capture, &sink);
    check(sink.emitted == 0,
          "frame-before-TE: own normal-armor visual is hidden");
}

static void prime_health(q2px_own_hit_filter_t *filter, const float origin[3],
                         unsigned now, int health, sink_t *sink)
{
    q2px_own_hit_filter_begin(filter, origin, capture, sink);
    q2px_own_hit_filter_frame(filter, true, now, health, 0, origin);
    q2px_own_hit_filter_end(filter, true, now, origin, capture, sink);
}

static void test_existing_own_blood_behavior_is_preserved(void)
{
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    q2px_own_hit_event_t event = blood_event(10.0f);
    q2px_own_hit_filter_t filter;
    sink_t sink;

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    prime_health(&filter, origin, 1000, 100, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_frame(&filter, true, 1100, 90, 0, origin);
    q2px_own_hit_filter_end(&filter, true, 1100, origin, capture, &sink);
    check(sink.emitted == 0,
          "blood TE-before-frame: existing own-blood suppression remains");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    prime_health(&filter, origin, 2000, 100, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 2100, 90, 0, origin);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_end(&filter, true, 2100, origin, capture, &sink);
    check(sink.emitted == 0,
          "blood frame-before-TE: existing own-blood suppression remains");
}

static void test_enemy_and_world_impacts_remain_visible(void)
{
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    q2px_own_hit_event_t near_event = normal_armor_event();
    q2px_own_hit_event_t far_event = normal_armor_event();
    q2px_own_hit_filter_t filter;
    sink_t sink;

    far_event.pos[0] = 300.0f;

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &near_event, &sink);
    q2px_own_hit_filter_frame(&filter, true, 3000, 100, 0, origin);
    q2px_own_hit_filter_end(&filter, true, 3000, origin, capture, &sink);
    check(sink.emitted == 1,
          "near world/enemy spark without local armor evidence stays visible");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 3100, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    submit_or_emit(&filter, true, &far_event, &sink);
    q2px_own_hit_filter_end(&filter, true, 3100, origin, capture, &sink);
    check(sink.emitted == 1,
          "far enemy/world spark stays visible during a local armor hit");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 3200, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    q2px_own_hit_filter_end(&filter, true, 3200, origin, capture, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &near_event, &sink);
    q2px_own_hit_filter_end(&filter, true, 3210, origin, capture, &sink);
    check(sink.emitted == 1,
          "armor evidence never leaks into the next outer message");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 3300, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    submit_or_emit(&filter, false, &near_event, &sink);
    q2px_own_hit_filter_end(&filter, false, 3300, origin, capture, &sink);
    check(sink.emitted == 1,
          "cl_own_blood 1 preserves the visible armor baseline");
}

static void test_fail_visible_lifecycle_and_bounds(void)
{
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    const float moved[3] = { 100.0f, 0.0f, 0.0f };
    q2px_own_hit_event_t event = normal_armor_event();
    q2px_own_hit_filter_t filter;
    sink_t sink;
    int i;

    event.pos[0] = 50.0f;
    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_frame(&filter, true, 4000, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, moved);
    q2px_own_hit_filter_end(&filter, true, 4000, moved, capture, &sink);
    check(sink.emitted == 0,
          "moving victim: armor impact on the origin segment is hidden");

    event = normal_armor_event();
    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    for (i = 0; i < Q2PX_OWN_HIT_MAX_PENDING; i++)
        submit_or_emit(&filter, true, &event, &sink);
    check(q2px_own_hit_filter_pending(&filter) == Q2PX_OWN_HIT_MAX_PENDING,
          "bounded queue reaches its declared capacity");
    submit_or_emit(&filter, true, &event, &sink);
    check(sink.emitted == 1,
          "queue overflow fails visible instead of dropping an impact");
    q2px_own_hit_filter_end(&filter, true, 4100, origin, capture, &sink);
    check(sink.emitted == Q2PX_OWN_HIT_MAX_PENDING + 1,
          "queued impacts without local evidence are all replayed");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    check(sink.emitted == 1,
          "unexpected new outer message replays stale pending visuals");
    q2px_own_hit_filter_end(&filter, true, 4200, origin, capture, &sink);

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_frame(&filter, false, 4300, 100,
                              Q2PX_OWN_HIT_FRAME_ARMOR, origin);
    q2px_own_hit_filter_end(&filter, true, 4300, origin, capture, &sink);
    check(sink.emitted == 1,
          "spectator/chase or invalid frame always fails visible");
}

static void test_blood_window_fails_visible_when_evidence_is_stale(void)
{
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    q2px_own_hit_event_t event = blood_event(10.0f);
    q2px_own_hit_filter_t filter;
    sink_t sink;

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    prime_health(&filter, origin, 100, 100, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 200, 90, 0, origin);
    q2px_own_hit_filter_end(&filter, true, 200, origin, capture, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_end(&filter, true, 451, origin, capture, &sink);
    check(sink.emitted == 1,
          "expired own-blood evidence leaves the impact visible");

    memset(&sink, 0, sizeof(sink));
    q2px_own_hit_filter_reset(&filter);
    prime_health(&filter, origin, 500, 100, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    q2px_own_hit_filter_frame(&filter, true, 600, 90, 0, origin);
    q2px_own_hit_filter_end(&filter, true, 600, origin, capture, &sink);
    q2px_own_hit_filter_begin(&filter, origin, capture, &sink);
    submit_or_emit(&filter, true, &event, &sink);
    q2px_own_hit_filter_end(&filter, true, 550, origin, capture, &sink);
    check(sink.emitted == 1,
          "clock rollback leaves blood visible");
}

int main(void)
{
    test_own_normal_armor_hidden_in_both_packet_orders();
    test_existing_own_blood_behavior_is_preserved();
    test_enemy_and_world_impacts_remain_visible();
    test_fail_visible_lifecycle_and_bounds();
    test_blood_window_fails_visible_when_evidence_is_stale();
    printf("OWN HIT FILTER: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
