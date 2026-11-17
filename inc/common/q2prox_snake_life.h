/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/* Camera-independent life controller shared by the flat and true-3D Snake
 * representations.  It owns only movement semantics; the renderer owns BSP
 * support lookup and presentation. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    Q2PX_SNAKE_MOVE = 0,
    Q2PX_SNAKE_PEEK,
    Q2PX_SNAKE_TURN
} q2px_snake_state_t;

typedef struct {
    float z;
    float normal[3];
    int   face;
} q2px_snake_support_t;

typedef bool (*q2px_snake_probe_fn)(void *opaque, float x, float y,
                                    float reference_z, float max_step_up,
                                    float max_drop,
                                    q2px_snake_support_t *out);

/* Horizontal solid-world clearance is deliberately separate from the support
 * query.  A downward floor probe can see a perfectly valid floor behind a
 * wall; treating that as a traversable route is the exact wall-penetration
 * bug this callback prevents.  The renderer supplies the authoritative BSP
 * sweep while engine-free fixtures can model the same physical boundary. */
typedef bool (*q2px_snake_clear_fn)(void *opaque,
                                    float from_x, float from_y, float from_z,
                                    float to_x, float to_y, float to_z,
                                    float body_radius);

typedef struct {
    float x, y, z;
    float heading;
    float age;
    float distance_travelled;    /* physical head-path distance, world units */
    float state_clock;
    float state_duration;
    float turn_sign;
    float wander_phase;
    float wander_frequency;
    float personality;
    float home_x, home_y;
    float territory_radius;      /* 0 = unbounded; otherwise soft home bias */
    float peek;                 /* 0..1: head is looking over a real edge */
    float normal[3];
    int   face;
    q2px_snake_state_t state;
    /* Q2PRO-X 1.5 local-SP combat pursuit.  This is a bounded STEERING input to
     * the one existing motion model, shaped exactly like the territory bias
     * above: it nudges `heading` and nothing else.  Whether the head may
     * actually advance there is still decided by the support `probe` and the
     * solid-world `clear` callbacks, so a pursuit can neither teleport the
     * animal nor walk it through a wall, and there is no second motion model.
     * `pursue_weight` 0 means inactive and restores the free-walk behaviour
     * byte for byte. */
    float pursue_x, pursue_y;
    float pursue_weight;        /* 0..1 */
} q2px_snake_life_t;

/* Camera-independent world trail used by the renderer to place each section
 * of a long Snake on the support actually crossed by its head.  Eight samples
 * are enough for the bounded body mesh while keeping the instanced WGL/EGL
 * input below the guaranteed 16 vertex-attribute slots. */
#define Q2PX_SNAKE_PATH_POINTS 8

typedef struct {
    float point[Q2PX_SNAKE_PATH_POINTS][3];
    float body_length;
} q2px_snake_path_t;

void Q2PX_SnakeLife_Init(q2px_snake_life_t *life,
                         float x, float y, float z, float heading,
                         uint32_t identity);

void Q2PX_SnakeLife_Advance(q2px_snake_life_t *life,
                            float dt, float world_speed, float body_half_length,
                            float wander, q2px_snake_probe_fn probe,
                            q2px_snake_clear_fn clear,
                            void *probe_opaque);

void Q2PX_SnakePath_Init(q2px_snake_path_t *path,
                         float x, float y, float z, float heading,
                         float body_length);

void Q2PX_SnakePath_Advance(q2px_snake_path_t *path,
                            float head_x, float head_y, float head_z,
                            float body_length);

/* Keep every sampled body section outside the authoritative support volume.
 * The distance follower alone is allowed to drape above a lower tread, but it
 * must never pull a trailing section below the floor/stair that still exists
 * at that section's own XY. */
void Q2PX_SnakePath_ConstrainSupport(q2px_snake_path_t *path,
                                    float max_step_up, float max_drop,
                                    q2px_snake_probe_fn probe, void *opaque);

/* Curl the body around a stationary turning head.  This is deliberately a
 * world-space life operation rather than a view/render correction. */
void Q2PX_SnakePath_Turn(q2px_snake_path_t *path,
                         float head_x, float head_y, float head_z,
                         float delta_heading);
