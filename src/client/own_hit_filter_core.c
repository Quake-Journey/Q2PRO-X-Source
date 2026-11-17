/* Q2PRO-X 1.5 local own-hit filter -- production engine-free core. */

#include "own_hit_filter_core.h"

#include <string.h>

#define OWN_HIT_CANDIDATE_RADIUS 128.0f
#define OWN_ARMOR_RADIUS          64.0f
#define OWN_BLOOD_WINDOW_MS       250u

static void oh_copy3(float dst[3], const float src[3])
{
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
}

static float oh_distance_squared(const float a[3], const float b[3])
{
    const float x = a[0] - b[0];
    const float y = a[1] - b[1];
    const float z = a[2] - b[2];
    return x * x + y * y + z * z;
}

static float oh_point_segment_distance_squared(const float point[3],
                                               const float start[3],
                                               const float end[3])
{
    const float vx = end[0] - start[0];
    const float vy = end[1] - start[1];
    const float vz = end[2] - start[2];
    const float wx = point[0] - start[0];
    const float wy = point[1] - start[1];
    const float wz = point[2] - start[2];
    const float len2 = vx * vx + vy * vy + vz * vz;
    float t = 0.0f;
    float closest[3];

    if (len2 > 0.0f) {
        t = (wx * vx + wy * vy + wz * vz) / len2;
        if (t < 0.0f)
            t = 0.0f;
        else if (t > 1.0f)
            t = 1.0f;
    }

    closest[0] = start[0] + t * vx;
    closest[1] = start[1] + t * vy;
    closest[2] = start[2] + t * vz;
    return oh_distance_squared(point, closest);
}

static bool oh_is_candidate(const q2px_own_hit_filter_t *filter,
                            const float pos[3])
{
    const float radius2 = OWN_HIT_CANDIDATE_RADIUS * OWN_HIT_CANDIDATE_RADIUS;

    if (filter->have_begin_origin
        && oh_distance_squared(pos, filter->begin_origin) <= radius2)
        return true;
    if (filter->have_latest_origin
        && oh_distance_squared(pos, filter->latest_origin) <= radius2)
        return true;
    return false;
}

static bool oh_is_own_normal_armor(const q2px_own_hit_filter_t *filter,
                                   const float pos[3])
{
    const float radius2 = OWN_ARMOR_RADIUS * OWN_ARMOR_RADIUS;

    if (!(filter->frame_evidence & Q2PX_OWN_HIT_FRAME_ARMOR)
        || !filter->have_armor_origin)
        return false;

    if (filter->have_begin_origin)
        return oh_point_segment_distance_squared(pos, filter->begin_origin,
                                                 filter->armor_origin) <= radius2;
    return oh_distance_squared(pos, filter->armor_origin) <= radius2;
}

static bool oh_is_own_blood(const q2px_own_hit_filter_t *filter,
                            unsigned now, const float live_origin[3],
                            const float pos[3])
{
    const float radius2 = OWN_HIT_CANDIDATE_RADIUS * OWN_HIT_CANDIDATE_RADIUS;

    if (!filter->have_health || filter->blood_time == 0
        || now < filter->blood_time
        || now - filter->blood_time > OWN_BLOOD_WINDOW_MS)
        return false;
    if (oh_distance_squared(pos, filter->blood_origin) <= radius2)
        return true;
    return live_origin && oh_distance_squared(pos, live_origin) <= radius2;
}

static void oh_replay(q2px_own_hit_filter_t *filter,
                      q2px_own_hit_emit_fn emit, void *user)
{
    size_t i;

    if (emit) {
        for (i = 0; i < filter->pending_count; i++)
            emit(&filter->pending[i], user);
    }
    filter->pending_count = 0;
}

void q2px_own_hit_filter_reset(q2px_own_hit_filter_t *filter)
{
    if (filter)
        memset(filter, 0, sizeof(*filter));
}

void q2px_own_hit_filter_begin(q2px_own_hit_filter_t *filter,
                               const float live_origin[3],
                               q2px_own_hit_emit_fn emit, void *user)
{
    if (!filter)
        return;

    oh_replay(filter, emit, user);
    filter->message_open = true;
    filter->frame_evidence = 0;
    filter->have_armor_origin = false;
    filter->have_begin_origin = live_origin != NULL;
    filter->have_latest_origin = live_origin != NULL;
    if (live_origin) {
        oh_copy3(filter->begin_origin, live_origin);
        oh_copy3(filter->latest_origin, live_origin);
    }
}

void q2px_own_hit_filter_frame(q2px_own_hit_filter_t *filter,
                               bool active_and_valid, unsigned now,
                               int health, unsigned evidence,
                               const float snapshot_origin[3])
{
    if (!filter)
        return;
    if (!active_and_valid || !snapshot_origin) {
        filter->have_health = false;
        return;
    }

    filter->have_latest_origin = true;
    oh_copy3(filter->latest_origin, snapshot_origin);

    if (!filter->have_health) {
        filter->last_health = health;
        filter->have_health = true;
    } else {
        if (health < filter->last_health && health > -100) {
            filter->blood_time = now;
            oh_copy3(filter->blood_origin, snapshot_origin);
        }
        filter->last_health = health;
    }

    filter->frame_evidence |= evidence;
    if (evidence & Q2PX_OWN_HIT_FRAME_ARMOR) {
        filter->have_armor_origin = true;
        oh_copy3(filter->armor_origin, snapshot_origin);
    }
}

q2px_own_hit_submit_t q2px_own_hit_filter_submit(
    q2px_own_hit_filter_t *filter, bool hide_own,
    q2px_own_hit_visual_t visual,
    const float pos[3], const float dir[3])
{
    q2px_own_hit_event_t *event;

    if (!filter || !hide_own || !filter->message_open || !pos || !dir)
        return Q2PX_OWN_HIT_DRAW_NOW;
    if (!oh_is_candidate(filter, pos))
        return Q2PX_OWN_HIT_DRAW_NOW;
    if (filter->pending_count >= Q2PX_OWN_HIT_MAX_PENDING)
        return Q2PX_OWN_HIT_DRAW_NOW;

    event = &filter->pending[filter->pending_count++];
    event->visual = visual;
    oh_copy3(event->pos, pos);
    oh_copy3(event->dir, dir);
    return Q2PX_OWN_HIT_DEFERRED;
}

void q2px_own_hit_filter_end(q2px_own_hit_filter_t *filter,
                             bool hide_own, unsigned now,
                             const float live_origin[3],
                             q2px_own_hit_emit_fn emit, void *user)
{
    size_t i;

    if (!filter)
        return;

    for (i = 0; i < filter->pending_count; i++) {
        const q2px_own_hit_event_t *event = &filter->pending[i];
        bool suppress = false;

        if (hide_own) {
            if (event->visual == Q2PX_OWN_HIT_BLOOD)
                suppress = oh_is_own_blood(filter, now, live_origin, event->pos);
            else if (event->visual == Q2PX_OWN_HIT_ARMOR_SPARK
                     || event->visual == Q2PX_OWN_HIT_ARMOR_BULLET_SPARK)
                suppress = oh_is_own_normal_armor(filter, event->pos);
        }

        if (!suppress && emit)
            emit(event, user);
    }
    filter->pending_count = 0;
    filter->message_open = false;
}

size_t q2px_own_hit_filter_pending(const q2px_own_hit_filter_t *filter)
{
    return filter ? filter->pending_count : 0;
}

bool q2px_own_hit_filter_classify_own_blood(const q2px_own_hit_filter_t *filter,
                                            unsigned now,
                                            const float live_origin[3],
                                            const float pos[3])
{
    /* Exactly the predicate the end-of-message suppression runs — one
     * classifier, two readers.  No state is touched. */
    if (!filter || !pos)
        return false;
    return oh_is_own_blood(filter, now, live_origin, pos);
}
