/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "common/q2prox_snake_life.h"

#include <math.h>
#include <string.h>

#define SNAKE_PI 3.14159265358979323846f
#define SNAKE_STEP_UP 20.0f
#define SNAKE_STEP_DOWN 28.0f
#define SNAKE_MAX_SUBSTEP 0.100f
#define SNAKE_VERTICAL_SPEED 24.0f

static float snake_clamp_(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static float snake_hash01_(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (float)(x & 0x00ffffffu) / 16777216.0f;
}

static float snake_wrap_angle_(float a)
{
    while (a > SNAKE_PI) a -= 2.0f * SNAKE_PI;
    while (a < -SNAKE_PI) a += 2.0f * SNAKE_PI;
    return a;
}

static float snake_smooth_(float x)
{
    x = snake_clamp_(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

void Q2PX_SnakeLife_Init(q2px_snake_life_t *life,
                         float x, float y, float z, float heading,
                         uint32_t identity)
{
    memset(life, 0, sizeof(*life));
    life->x = x;
    life->y = y;
    life->z = z;
    life->heading = snake_wrap_angle_(heading);
    life->home_x = x;
    life->home_y = y;
    life->turn_sign = snake_hash01_(identity ^ 0xa511e9b3u) < 0.5f ? -1.0f : 1.0f;
    life->wander_phase = snake_hash01_(identity ^ 0x63d83595u)
                       * 2.0f * SNAKE_PI;
    life->wander_frequency = 0.31f
                           + snake_hash01_(identity ^ 0x9e3779b9u) * 0.47f;
    life->personality = snake_hash01_(identity ^ 0x85ebca6bu);
    life->normal[2] = 1.0f;
    life->face = -1;
    life->state = Q2PX_SNAKE_MOVE;
}

static void snake_begin_edge_(q2px_snake_life_t *life)
{
    life->state = Q2PX_SNAKE_PEEK;
    life->state_clock = 0.0f;
    /* A complete look-down cycle takes several seconds.  The old sub-second
     * sine reached its peak in roughly 0.3 s and read as an animation snap. */
    life->state_duration = 2.60f + life->personality * 1.00f;
    life->peek = 0.0f;
}

static void snake_begin_wall_turn_(q2px_snake_life_t *life)
{
    life->state = Q2PX_SNAKE_TURN;
    life->state_clock = 0.0f;
    life->state_duration = 1.20f + life->personality * 0.70f;
    life->peek = 0.0f;
}

static void snake_step_(q2px_snake_life_t *life, float dt, float world_speed,
                        float body_half_length, float wander,
                        q2px_snake_probe_fn probe, q2px_snake_clear_fn clear,
                        void *opaque)
{
    life->age += dt;

    if (life->state == Q2PX_SNAKE_PEEK) {
        life->state_clock += dt;
        float q = life->state_clock / life->state_duration;
        float rise_or_fall = q < 0.5f ? q * 2.0f : (1.0f - q) * 2.0f;
        life->peek = snake_smooth_(rise_or_fall);
        if (q >= 1.0f) {
            life->state = Q2PX_SNAKE_TURN;
            life->state_clock = 0.0f;
            life->state_duration = 0.92f + life->personality * 0.58f;
            life->peek = 0.0f;
        }
        return;
    }

    if (life->state == Q2PX_SNAKE_TURN) {
        float before = snake_smooth_(life->state_clock / life->state_duration);
        life->state_clock += dt;
        float after = snake_smooth_(life->state_clock / life->state_duration);
        life->heading = snake_wrap_angle_(life->heading
                      + life->turn_sign * SNAKE_PI * (after - before));
        if (life->state_clock >= life->state_duration) {
            life->state = Q2PX_SNAKE_MOVE;
            life->state_clock = 0.0f;
            life->turn_sign = -life->turn_sign;
            /* The next free walk is not the old route played backwards. */
            life->wander_phase += 1.17f + life->personality * 0.73f;
        }
        return;
    }

    life->peek = 0.0f;
    /* Combat pursuit, when armed, owns the heading bias for this substep: the
     * territory pull and the free-walk wander are both suppressed so a Snake
     * that has been given an authoritative target does not wander off it.  The
     * turn rate is bounded, so the body still curves instead of snapping. */
    float pursue = snake_clamp_(life->pursue_weight, 0.0f, 1.0f);
    if (pursue > 0.0f) {
        float px = life->pursue_x - life->x;
        float py = life->pursue_y - life->y;
        float pd = sqrtf(px * px + py * py);
        if (pd > 1.0f) {
            float target = atan2f(py, px);
            float error = snake_wrap_angle_(target - life->heading);
            life->heading = snake_wrap_angle_(life->heading
                          + error * pursue * 2.20f * dt);
        }
    } else if (life->territory_radius > 0.0f) {
        float hx = life->home_x - life->x;
        float hy = life->home_y - life->y;
        float hd = sqrtf(hx * hx + hy * hy);
        float begin = life->territory_radius * 0.52f;
        if (hd > begin) {
            float target = atan2f(hy, hx);
            float error = snake_wrap_angle_(target - life->heading);
            float pull = snake_clamp_((hd - begin)
                       / fmaxf(life->territory_radius - begin, 0.1f), 0.0f, 1.0f);
            life->heading = snake_wrap_angle_(life->heading
                          + error * pull * 1.35f * dt);
        }
    }
    float life_wave = sinf(life->age * life->wander_frequency
                         + life->wander_phase)
                    + 0.43f * sinf(life->age * (life->wander_frequency * 0.37f)
                                  + life->wander_phase * 1.91f);
    life->heading = snake_wrap_angle_(life->heading
                  + life_wave * snake_clamp_(wander, 0.0f, 1.0f)
                    * (1.0f - pursue) * 0.24f * dt);

    float speed = fmaxf(world_speed, 0.0f);
    float dx = cosf(life->heading);
    float dy = sinf(life->heading);
    float move = speed * dt;
    float look = fmaxf(body_half_length * 1.02f + move, 1.0f);
    q2px_snake_support_t ahead;

    /* The head probe distinguishes a nearby lower support (stairs/slopes) from
     * a real void.  A deep floor is deliberately outside SNAKE_STEP_DOWN. */
    if (!probe(opaque, life->x + dx * look, life->y + dy * look, life->z,
               SNAKE_STEP_UP, SNAKE_STEP_DOWN, &ahead)) {
        snake_begin_edge_(life);
        return;
    }
    if (clear && !clear(opaque, life->x, life->y, life->z,
                        life->x + dx * look, life->y + dy * look, ahead.z,
                        body_half_length)) {
        snake_begin_wall_turn_(life);
        return;
    }

    q2px_snake_support_t centre;
    float nx = life->x + dx * move;
    float ny = life->y + dy * move;
    if (!probe(opaque, nx, ny, life->z, SNAKE_STEP_UP, SNAKE_STEP_DOWN, &centre)) {
        snake_begin_edge_(life);
        return;
    }

    /* A support probe can jump from one stair tread to the next in one sample,
     * but a long body cannot.  Ascending first raises the head at the riser;
     * descending advances over the edge while approaching the lower tread at
     * a bounded world speed.  This gives the trail solver physically feasible
     * consecutive anchors instead of a one-tick 16/20-unit teleport. */
    float vertical_step = SNAKE_VERTICAL_SPEED * dt;
    if (centre.z > life->z + 0.001f) {
        life->z = fminf(life->z + vertical_step, centre.z);
        life->normal[0] = centre.normal[0];
        life->normal[1] = centre.normal[1];
        life->normal[2] = centre.normal[2];
        life->face = centre.face;
        return;
    }

    life->x = nx;
    life->y = ny;
    life->z = centre.z < life->z
            ? fmaxf(life->z - vertical_step, centre.z)
            : centre.z;
    life->distance_travelled += move;
    life->normal[0] = centre.normal[0];
    life->normal[1] = centre.normal[1];
    life->normal[2] = centre.normal[2];
    life->face = centre.face;
}

void Q2PX_SnakeLife_Advance(q2px_snake_life_t *life,
                            float dt, float world_speed, float body_half_length,
                            float wander, q2px_snake_probe_fn probe,
                            q2px_snake_clear_fn clear,
                            void *probe_opaque)
{
    if (!life || !probe || !(dt > 0.0f) || !(world_speed >= 0.0f))
        return;
    if (dt > 0.5f)
        dt = 0.5f;
    while (dt > 0.0f) {
        float step = dt > SNAKE_MAX_SUBSTEP ? SNAKE_MAX_SUBSTEP : dt;
        snake_step_(life, step, world_speed, fmaxf(body_half_length, 0.1f),
                    wander, probe, clear, probe_opaque);
        dt -= step;
    }
}

void Q2PX_SnakePath_Init(q2px_snake_path_t *path,
                         float x, float y, float z, float heading,
                         float body_length)
{
    if (!path)
        return;
    memset(path, 0, sizeof(*path));
    path->body_length = fmaxf(body_length, 0.7f);
    float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    float dx = cosf(heading);
    float dy = sinf(heading);
    for (int i = 0; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        path->point[i][0] = x - dx * spacing * i;
        path->point[i][1] = y - dy * spacing * i;
        path->point[i][2] = z;
    }
}

void Q2PX_SnakePath_Advance(q2px_snake_path_t *path,
                            float head_x, float head_y, float head_z,
                            float body_length)
{
    if (!path)
        return;

    float old[Q2PX_SNAKE_PATH_POINTS][3];
    memcpy(old, path->point, sizeof(old));
    path->body_length = fmaxf(body_length, 0.7f);
    float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    path->point[0][0] = head_x;
    path->point[0][1] = head_y;
    path->point[0][2] = head_z;

    /* Follow-the-head distance constraints.  Crucially, every trailing point
     * is attracted to its own previous world position rather than being rebuilt
     * from the head's current Z/normal.  A stair transition therefore travels
     * down the body over time instead of teleporting the complete animal into
     * the new tread. */
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        float dx = old[i][0] - path->point[i - 1][0];
        float dy = old[i][1] - path->point[i - 1][1];
        float dz = old[i][2] - path->point[i - 1][2];
        float len = sqrtf(dx * dx + dy * dy + dz * dz);
        if (len < 1e-5f) {
            dx = old[i][0] - old[i - 1][0];
            dy = old[i][1] - old[i - 1][1];
            dz = old[i][2] - old[i - 1][2];
            len = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        if (len < 1e-5f) {
            dx = -1.0f;
            dy = dz = 0.0f;
            len = 1.0f;
        }
        float k = spacing / len;
        path->point[i][0] = path->point[i - 1][0] + dx * k;
        path->point[i][1] = path->point[i - 1][1] + dy * k;
        path->point[i][2] = path->point[i - 1][2] + dz * k;
    }
}

void Q2PX_SnakePath_ConstrainSupport(q2px_snake_path_t *path,
                                    float max_step_up, float max_drop,
                                    q2px_snake_probe_fn probe, void *opaque)
{
    if (!path || !probe)
        return;

    float min_z = path->point[0][2], max_z = path->point[0][2];
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        min_z = fminf(min_z, path->point[i][2]);
        max_z = fmaxf(max_z, path->point[i][2]);
    }
    if (max_z - min_z < 0.10f)
        return;                         /* ordinary flat floor: zero extra work */

    /* Support and length are a coupled constraint.  The old one-shot clamp
     * lifted individual samples after the distance solve and left several
     * segments stretched like rubber.  Alternating projections converge for
     * the bounded, smoothly moving stair anchors produced by SnakeLife: first
     * remove support penetration, then restore every physical segment length.
     * The final support projection is tiny after convergence and protects the
     * exact BSP boundary from floating-point drift. */
    const float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    for (int pass = 0; pass < 16; pass++) {
        for (int i = 0; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            q2px_snake_support_t support;
            if (!probe(opaque, path->point[i][0], path->point[i][1],
                       path->point[i][2], max_step_up, max_drop, &support))
                continue;
            if (path->point[i][2] < support.z)
                path->point[i][2] = support.z;
        }
        for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            float dx = path->point[i][0] - path->point[i - 1][0];
            float dy = path->point[i][1] - path->point[i - 1][1];
            float dz = path->point[i][2] - path->point[i - 1][2];
            float len = sqrtf(dx * dx + dy * dy + dz * dz);
            if (len < 1e-6f)
                continue;
            float k = spacing / len;
            path->point[i][0] = path->point[i - 1][0] + dx * k;
            path->point[i][1] = path->point[i - 1][1] + dy * k;
            path->point[i][2] = path->point[i - 1][2] + dz * k;
        }
    }
    for (int i = 0; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        q2px_snake_support_t support;
        if (probe(opaque, path->point[i][0], path->point[i][1],
                  path->point[i][2], max_step_up, max_drop, &support)
            && path->point[i][2] < support.z)
            path->point[i][2] = support.z;
    }
}

void Q2PX_SnakePath_Turn(q2px_snake_path_t *path,
                         float head_x, float head_y, float head_z,
                         float delta_heading)
{
    if (!path || fabsf(delta_heading) < 1e-7f)
        return;

    /* An edge turn changes heading while the head is stationary.  Leaving the
     * old trail untouched puts the complete body in front of the new heading;
     * the head then crawls back over it and the mesh looks like tangled thread.
     * Curl the near-body sections with the head while the far tail anchors the
     * turn.  The decreasing weight creates one broad bend instead of rotating
     * the whole animal as a rigid stick. */
    float desired[Q2PX_SNAKE_PATH_POINTS][3];
    memcpy(desired, path->point, sizeof(desired));
    desired[0][0] = head_x;
    desired[0][1] = head_y;
    desired[0][2] = head_z;
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        float f = (float)i / (Q2PX_SNAKE_PATH_POINTS - 1);
        float angle = delta_heading * (1.0f - f);
        float c = cosf(angle), s = sinf(angle);
        float x = path->point[i][0] - head_x;
        float y = path->point[i][1] - head_y;
        desired[i][0] = head_x + x * c - y * s;
        desired[i][1] = head_y + x * s + y * c;
    }

    float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    path->point[0][0] = head_x;
    path->point[0][1] = head_y;
    path->point[0][2] = head_z;
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        float dx = desired[i][0] - path->point[i - 1][0];
        float dy = desired[i][1] - path->point[i - 1][1];
        float dz = desired[i][2] - path->point[i - 1][2];
        float len = sqrtf(dx * dx + dy * dy + dz * dz);
        if (len < 1e-5f) {
            dx = -cosf(delta_heading);
            dy = -sinf(delta_heading);
            dz = 0.0f;
            len = 1.0f;
        }
        float k = spacing / len;
        path->point[i][0] = path->point[i - 1][0] + dx * k;
        path->point[i][1] = path->point[i - 1][1] + dy * k;
        path->point[i][2] = path->point[i - 1][2] + dz * k;
    }
}
