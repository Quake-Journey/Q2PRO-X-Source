/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * AVFX Surface Materials — one geometric owner for the complete Snake population.
 *
 * All Snakes share one camera-independent life controller, one topology
 * support query and one closed-volume draw pass. Exact identity parity keeps
 * the bounded half-population budget for raised poses and hunting, but never
 * changes the visible species into a flat ribbon.
 *
 * Geometry is a bounded static tube/head/tongue mesh plus one dynamic instance
 * record per visible route.  The CPU resolves route support against the ONE
 * neutral surface-topology snapshot; it never rescans BSP edges.  The GPU bends
 * the front around a physical hinge into the surface normal, so the head and a
 * real section of the body leave the plane instead of shortening a 2D stamp.
 */

#include "gl.h"
#include "avfx_surface_snakes.h"
#include "common/cmodel.h"
#include "common/q2prox_snake_life.h"
#include "common/q2prox_surface_topology.h"

#include <stdlib.h>

#define SNAKE_BODY_HALF_LENGTH 0.96
#define SNAKE_BODY_RADIUS 0.19
#define SNAKE_HEAD_RADIUS_X 0.31
#define SNAKE_HEAD_RADIUS_Y 0.36
#define SNAKE_HEAD_RADIUS_Z 0.16
#define SNAKE_HINGE_Y 0.08
#define SNAKE_FRONT_FRACTION 0.46
#define SNAKE_MOUTH_FORWARD 0.205
#define SNAKE_TONGUE_FORK 0.040

#define SNAKE3D_MAX_ROUTES       65536
#define SNAKE3D_MAX_INSTANCES    65536
#define SNAKE3D_INITIAL_INSTANCES  256
#define SNAKE3D_MESH_VERTS       32768
#define SNAKE3D_MESH_INDICES     131072
#define SNAKE_TRAVEL_MIN_PER_PHASE 18.0f
/* Approach speed while an authoritative combat target is held.  Patrol travel is
 * 18..~38 wu per phase, which needs six or more uninterrupted seconds to cross
 * the measured median acquisition distance; a hunt is not a patrol. */
#define SNAKE_HUNT_SPEED_SCALE     2.60f
#define SNAKE_TRAVEL_SPAN_PER_PHASE 12.0f
#define SNAKE_SUPPORT_STEP_UP       20.0f
#define SNAKE_SUPPORT_STEP_DOWN     28.0f
#define SNAKE_FEED_DURATION          1.45f
#define SNAKE_HUNT_RETRY             0.025f
#define SNAKE_FEED_REST_MIN          0.30f
#define SNAKE_FEED_REST_SPAN         0.35f
#define SNAKE_HUNT_REACH_SCALE       5.20f
#define SNAKE_EVENT_QUEUE_MAX            64
#define SNAKE_CONTACT_MAX                32
#define SNAKE_CONTACT_FIELD_MAX          16
#define SNAKE_CARCASS_LIFETIME_MS     600000u
#define SNAKE_CARCASS_MAX_CUTS             6
#define SNAKE_VISUAL_DIMENSIONAL 1.0f
#define SNAKE_FLY_COMPONENTS 7
#define SNAKE_FLY_FIRST_DELAY 10.0f
#define SNAKE_FLY_SECOND_WAVE_DELAY 20.0f
#define SNAKE_FLY_ARRIVAL_WINDOW 40.0f
#define SNAKE_FLY_RADIUS_SCALE 0.014f
#define SNAKE_DEATH_SETTLE_MAX 10.0f
#define SNAKE_SPAWN_MIN_PLATFORM_SPAN 72.0f
#define SNAKE_ANALYTIC_CONTACT_FOOTPRINT 20.0f

enum {
    SNAKE_ATTR_MESH = 0,
    SNAKE_ATTR_L0 = 1,
    SNAKE_ATTR_L1 = 2,
    SNAKE_ATTR_L2 = 3,
    SNAKE_ATTR_L3 = 4,
    SNAKE_ATTR_L4 = 5,
    SNAKE_ATTR_L5 = 6,
    SNAKE_ATTR_T0 = 7,
    SNAKE_ATTR_T1 = 8,
    SNAKE_ATTR_T2 = 9,
    SNAKE_ATTR_T3 = 10,
    SNAKE_ATTR_T4 = 11,
    SNAKE_ATTR_T5 = 12,
    SNAKE_ATTR_T6 = 13,
    SNAKE_ATTR_T7 = 14,
};

typedef struct {
    q2px_snake_path_t current;
    q2px_snake_path_t previous;
} snake_route_path_t;

typedef struct {
    int cell_x, cell_y;
    int group;
    uint32_t identity;
    bool true_3d;
    bool initialized;
    bool occupied;
    q2px_snake_life_t life;
    q2px_snake_life_t previous_life;
    /* Real-time pose clock.  Locomotion deliberately follows the public Speed
     * control, but raising/lowering a head must not become a 0.3-second snap at
     * Speed 3. */
    float pose_clock, previous_pose_clock;
    snake_route_path_t *path;
    float feed_phase, previous_feed_phase;
    float feed_cooldown;
    vec3_t prey_world;
    float prey_key, prey_profile, prey_size, prey_radius;
    bool tongue_was_open;
    bool dead;
    unsigned death_ms;
    float death_cut, death_strength;
    int death_cut_count;
    float death_cuts[SNAKE_CARCASS_MAX_CUTS];
    bool pulverized;
    bool vaporized;
    unsigned next_buzz_ms;
    vec3_t death_origin, death_normal;
    unsigned next_feeder_acquire_ms;
    float overpass[Q2PX_SNAKE_PATH_POINTS];
    float previous_overpass[Q2PX_SNAKE_PATH_POINTS];
    /* --- Q2PRO-X 1.5 local-SP combat, renderer half -------------------------
     * The renderer owns appearance and locomotion; it never owns health, a
     * target decision or a damage transaction.  Everything here is set from an
     * authoritative game outcome and cleared on release / death / master-off. */
    bool     combat_engaged;        /* pinned into the candidate subset */
    bool     combat_target_active;  /* an authoritative steering target exists */
    vec3_t   combat_target;         /* world point to approach */
    bool     combat_strike;         /* the live feed_phase is a bite lunge */
    uint32_t combat_outcome_seq;    /* highest applied outcome sequence */
    uint32_t combat_generation;     /* session generation of that sequence */
    bool     combat_published;      /* scratch: emitted by the pinned pass */
} snake_route_t;

typedef struct {
    int route;
    float min_x, max_x, min_y, max_y, min_z, max_z;
    float radius;
} snake_overlap_entry_t;

typedef struct {
    q2px_wildlife_contact_kind_t kind;
    vec3_t start, end;
    float radius, strength;
    uint32_t effects;
} snake_contact_request_t;

typedef struct {
    bool active;
    vec3_t origin;
    float radius;
    float crawler_phase;
    unsigned expires_ms;
    uint32_t serial;
} snake_contact_field_t;

/* CPU ownership is deliberately limited to redirected analytic wildlife.
 * Ordinary ants/beetles/etc. remain the cheap deterministic shader routes.
 * When a corpse appears, one of those already-existing route identities is
 * captured here, its source route is suppressed, and the SAME actor follows a
 * supported wall/floor path to the carcass.  No carcass-local lane/spawn exists. */
typedef struct {
    bool active;
    bool alive;
    bool source_wall;
    bool surface_handoff_valid;
    int carcass_route;
    int source_group;
    int source_face;
    int target_face;
    float source_route_key;
    float crawler_phase_at_capture;
    float source_plane_dist;
    float target_plane_dist;
    float profile;
    float half_size;
    float profile_speed;
    float gait_cycles;
    float glint;
    float route_rate;
    float travel_rate;
    float feed_seed;
    vec3_t source_world;
    vec3_t source_normal;
    vec3_t source_tangent;
    vec3_t target_world;
    vec3_t target_normal;
    vec3_t surface_handoff;
    vec3_t current_world;
    vec3_t current_normal;
    vec3_t current_tangent;
    float current_plane_dist;
    float current_gait;
    float current_feeding;
} snake_existing_feeder_t;

/* Six control lanes plus eight camera-independent world-trail samples.  The
 * dedicated VAO consumes slots 0..14, within the GL 3.3 / ES 3.0 guaranteed
 * minimum of 16 attributes. */
typedef struct {
    float l0[4];                    /* origin.xyz, half-length world units */
    float l1[4];                    /* route forward.xyz, physical travel phase */
    float l2[4];                    /* surface normal.xyz, raised pose */
    float l3[4];                    /* tongue clock, colour hash xyz */
    float l4[4];                    /* colour hash w, glint, distance fade, key */
    float l5[4];                    /* body radius scale, gait amount; reserved */
    float trail[Q2PX_SNAKE_PATH_POINTS][4]; /* head-relative xyz, reserved */
} snake_instance_t;

typedef struct {
    GLuint program, vao, mesh_vbo, ebo, inst_vbo;
    int failed, from_binary;
    int inst_capacity;
    GLint loc_proj, loc_view, loc_tint, loc_params, loc_fog, loc_fog_on;
    GLint loc_material_albedo, loc_material_normal, loc_material;
    int index_first[4], index_count[4];
    int carcass_index_first[4], carcass_index_count[4];
} snake_gl_t;

static snake_gl_t s_gl;
static snake_route_t *s_routes;
static int s_num_routes, s_route_capacity;
static snake_instance_t *s_instances;
static int s_instance_capacity;
static snake_instance_t *s_flat_instances;
static int s_flat_instance_capacity;
static snake_instance_t *s_carcass_instances;
static int s_carcass_instance_capacity;
static int s_carcass_instance_count;
static int s_dimensional_instances;
static uint32_t s_route_topology_generation;
static float s_route_cell;
static int s_route_seed;
static float s_sim_phase;
static float s_sim_previous_phase;
static uint32_t s_occupancy_key;
static int s_occupied_routes;
static bool s_routes_complete;
static uint32_t s_diag_route_generation;
static uint32_t s_diag_draw_generation;
static uint32_t s_diag_predation_generation;
static uint32_t s_diag_wall_predation_generation;
static int s_perf_ticks;
static int s_perf_probes;
static int s_perf_path_probes;
static int s_perf_support_probes;
static int s_perf_occupied;
static unsigned s_perf_sim_us;
static unsigned s_perf_build_us;
static snake_overlap_entry_t *s_overlap_entries;
static int s_overlap_capacity;
static r_avfx_wildlife_event_t s_event_queue[SNAKE_EVENT_QUEUE_MAX];
static int s_event_head, s_event_count;
static snake_contact_request_t s_contact_queue[SNAKE_CONTACT_MAX];
static int s_contact_count;
static snake_contact_field_t s_contact_fields[SNAKE_CONTACT_FIELD_MAX];
static uint32_t s_contact_serial;
static bool s_live_events;
static snake_existing_feeder_t s_existing_feeders[SNAKE_EXISTING_FEEDERS];

#define SNAKE_SURFACE_CONTACT_MAX Q2PX_SURFACE_SNAKE_CONTACT_CAPACITY
static r_avfx_snake_surface_contact_t
    s_surface_contacts[SNAKE_SURFACE_CONTACT_MAX];
static int s_surface_contact_count;

/* --- local-SP combat, renderer-side bounded state ------------------------- */
/* Route indices of the identities currently pinned as Engaged.  Kept here so
 * the pinned pass is O(engaged) instead of O(routes x engaged): the renderer
 * itself decided every one of these, so it already knows where they live. */
static int      s_combat_engaged_route[Q2PX_SNAKE_COMBAT_MAX];
static uint32_t s_combat_engaged_identity[Q2PX_SNAKE_COMBAT_MAX];
static int      s_combat_engaged_count;
/* Diagnostic counters.  They cost one increment on a path that already ran and
 * are read only by the session-only combat info command, so the instrument is
 * genuinely free when nobody is looking (Hard Rule #37). */
static int      s_combat_services;
/* Q2PRO-X 2026-08-19 diagnostic (Hard Rule #37: costs nothing when nobody
 * looks).  The game DESTROYS every record absent from an epoch, so the health
 * of the whole combat system is "does the published set hold still".  These
 * three say whether it can: how many Snakes competed for the budget, how many
 * ALREADY-ENGAGED pins the budget could not fit, and what the budget was. */
static int      s_combat_eligible_last;
/* Identities published by the PREVIOUS service.  A nearest-N selection over a
 * population that is 6x the budget re-decides from scratch every epoch, and the
 * game destroys every record the epoch stops naming - so a Snake that loses its
 * slot to a rival one unit nearer takes a live encounter with it.  Holding the
 * incumbent unless a contender is clearly better is what makes the set stop
 * thrashing. */
static uint32_t s_combat_prev_published[Q2PX_SNAKE_COMBAT_MAX];
static int      s_combat_prev_published_count;
static unsigned s_combat_pin_dropped;
static int      s_combat_budget_last;
/* The question the PO keeps asking - "монстры бегают по змеям, а змеям похрен"
 * - has one measurable form: is there a Snake DRAWN next to that monster which
 * the game was never told about?  For every interest point (a monster centre
 * the game published) this records the distance to the nearest eligible route
 * of any kind, and to the nearest route that actually got a wire slot.  A big
 * difference is a monster standing on a Snake that does not exist as far as the
 * game is concerned. */
static int      s_combat_interest_seen;
static int      s_combat_interest_starved;
static float    s_combat_worst_starved_wu;
static int      s_combat_candidates;
static int      s_combat_targets;
static int      s_combat_strikes;
static int      s_combat_deaths;
static unsigned s_combat_service_us;

/* One deterministic identity bit.  uint conversion gives specified modulo-2
 * behaviour for negative world cells as well as positive ones. */
static bool snake_route_is_3d_(int cell_x, int cell_y)
{
    return (((uint32_t)cell_x + (uint32_t)cell_y) & 1u) == 0u;
}

static uint32_t snake_identity_(int x, int y, int group)
{
    uint32_t h = (uint32_t)x * 0x9e3779b9u;
    h ^= (uint32_t)y * 0x85ebca6bu;
    h ^= (uint32_t)group * 0xc2b2ae35u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    return h;
}

static float snake_fract_(float x) { return x - floorf(x); }
static float snake_clamp_(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}
static float snake_mix_(float a, float b, float t) { return a + (b - a) * t; }
static float snake_smooth_(float a, float b, float x)
{
    float t = snake_clamp_((x - a) / max(b - a, 1e-9f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void snake_event_push_(q2px_wildlife_event_kind_t kind,
                              const vec3_t origin, const vec3_t normal,
                              uint32_t identity, float strength)
{
    /* Drop the oldest record when the client did not drain quickly enough.
     * This never stops a sound already playing; it only bounds future work. */
    if (s_event_count == SNAKE_EVENT_QUEUE_MAX) {
        s_event_head = (s_event_head + 1) % SNAKE_EVENT_QUEUE_MAX;
        s_event_count--;
    }
    int slot = (s_event_head + s_event_count) % SNAKE_EVENT_QUEUE_MAX;
    r_avfx_wildlife_event_t *ev = &s_event_queue[slot];
    memset(ev, 0, sizeof(*ev));
    ev->kind = kind;
    VectorCopy(origin, ev->origin);
    if (normal) VectorCopy(normal, ev->normal);
    else VectorSet(ev->normal, 0.0f, 0.0f, 1.0f);
    ev->identity = identity;
    ev->strength = snake_clamp_(strength, 0.0f, 8.0f);
    s_event_count++;
}

static bool snake_tongue_open_(float clock)
{
    /* Exact CPU mirror of the shader tongue envelope: the sound edge is the
     * instant the mouth opens and the visible tongue starts to shoot. */
    float ph = snake_fract_(clock * 0.18f + 0.17f);
    return ph >= 0.520f && ph < 0.600f;
}

/* Closest distance between two finite 3D segments, from Real-Time Collision
 * Detection.  The returned Snake parameter gives the actual cut location. */
static float snake_segment_segment_dist2_(const vec3_t p1, const vec3_t q1,
                                          const vec3_t p2, const vec3_t q2,
                                          float *out_snake_t,
                                          float *out_other_t,
                                          vec3_t out_snake_point)
{
    vec3_t d1, d2, r;
    VectorSubtract(q1, p1, d1);
    VectorSubtract(q2, p2, d2);
    VectorSubtract(p1, p2, r);
    float a = DotProduct(d1, d1), e = DotProduct(d2, d2);
    float f = DotProduct(d2, r), s = 0.0f, t = 0.0f;
    if (a <= 1e-8f && e <= 1e-8f) {
        VectorCopy(p1, out_snake_point);
        if (out_snake_t) *out_snake_t = 0.0f;
        if (out_other_t) *out_other_t = 0.0f;
        return DotProduct(r, r);
    }
    if (a <= 1e-8f) {
        t = snake_clamp_(f / max(e, 1e-8f), 0.0f, 1.0f);
    } else {
        float c = DotProduct(d1, r);
        if (e <= 1e-8f) {
            s = snake_clamp_(-c / a, 0.0f, 1.0f);
        } else {
            float b = DotProduct(d1, d2);
            float den = a * e - b * b;
            if (fabsf(den) > 1e-8f)
                s = snake_clamp_((b * f - c * e) / den, 0.0f, 1.0f);
            t = (b * s + f) / e;
            if (t < 0.0f) { t = 0.0f; s = snake_clamp_(-c / a, 0.0f, 1.0f); }
            else if (t > 1.0f) {
                t = 1.0f;
                s = snake_clamp_((b - c) / a, 0.0f, 1.0f);
            }
        }
    }
    vec3_t c1, c2, delta;
    VectorMA(p1, s, d1, c1);
    VectorMA(p2, t, d2, c2);
    VectorSubtract(c1, c2, delta);
    VectorCopy(c1, out_snake_point);
    if (out_snake_t) *out_snake_t = s;
    if (out_other_t) *out_other_t = t;
    return DotProduct(delta, delta);
}

/* Exact CPU peer of shader.c::cw_hash4. */
static void snake_hash4_(float cx, float cy, float seed, float out[4])
{
    float p[3] = {
        snake_fract_(cx * 0.1031f),
        snake_fract_(cy * 0.1030f),
        snake_fract_(seed * 0.0973f),
    };
    float d = p[0] * (p[1] + 33.33f)
            + p[1] * (p[2] + 33.33f)
            + p[2] * (p[0] + 33.33f);
    p[0] += d; p[1] += d; p[2] += d;
    out[0] = snake_fract_((p[0] + p[1]) * p[2]);
    out[1] = snake_fract_((p[0] + p[2]) * p[1]);
    out[2] = snake_fract_((p[1] + p[2]) * p[0]);
    out[3] = snake_fract_((out[0] * 0.31f + out[1] * 0.17f
                          + out[2] * 0.53f) * 41.7f + 0.5f);
}

/* Exact CPU peer of the surface-material value-noise used by clustering/Auto. */
static float snake_sm_hash_(float x, float y)
{
    x = snake_fract_(x * 0.3183099f);
    y = snake_fract_(y * 0.3678794f);
    float d = x * (y + 19.19f) + y * (x + 19.19f);
    x += d; y += d;
    return snake_fract_((x + y) * x);
}

static float snake_vnoise_(float x, float y)
{
    float ix = floorf(x), iy = floorf(y);
    float fx = snake_fract_(x), fy = snake_fract_(y);
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    float a = snake_sm_hash_(ix, iy);
    float b = snake_sm_hash_(ix + 1.0f, iy);
    float c = snake_sm_hash_(ix, iy + 1.0f);
    float d = snake_sm_hash_(ix + 1.0f, iy + 1.0f);
    return snake_mix_(snake_mix_(a, b, fx), snake_mix_(c, d, fx), fy);
}

static float snake_fbm_(float x, float y, int oct)
{
    float v = 0.0f, a = 0.55f;
    for (int i = 0; i < oct; i++) {
        v += a * snake_vnoise_(x, y);
        x = x * 2.03f + 11.7f;
        y = y * 2.03f + 11.7f;
        a *= 0.5f;
    }
    return v;
}

static float snake_fbm3_(const vec3_t p, const vec3_t n, float cell, int oct)
{
    float wx = max(fabsf(n[0]) - 0.18f, 0.0f);
    float wy = max(fabsf(n[1]) - 0.18f, 0.0f);
    float wz = max(fabsf(n[2]) - 0.18f, 0.0f);
    float sum = max(wx + wy + wz, 0.001f);
    wx /= sum; wy /= sum; wz /= sum;
    return snake_fbm_(p[1] / cell, p[2] / cell, oct) * wx
         + snake_fbm_(p[0] / cell, p[2] / cell, oct) * wy
         + snake_fbm_(p[0] / cell, p[1] / cell, oct) * wz;
}

static float snake_scale_(float user_scale)
{
    float large = snake_smooth_(1.0f, 4.0f, user_scale);
    /* Species-relative size: Snakes are large animals, not insect-sized
     * variants sharing the Crawlers scale.  This multiplier is deliberately
     * private to Snake placement/geometry; ants, beetles, tadpoles and every
     * other crawler continue to use the public scale unchanged. */
    return 2.0f * user_scale * snake_mix_(1.0f, 2.0f, large);
}

/* One identity-owned aspect for physics and rendering.  Length and girth must
 * never be derived independently at the two call sites: a visual head cannot
 * cross a ledge which the life controller believes the shorter body cannot
 * reach.  At full size variation the animal is 1.20..2.00 times the former
 * length, while its average girth is 1/1.5 of the former body.  Both values are
 * stable route properties; camera, FOV, frame rate and visibility are absent. */
static void snake_dimensions_(const snake_route_t *r,
                              const r_avfx_surface_materials_t *s,
                              float cellw, float *half_length, float *radius_wu)
{
    float h[4];
    snake_hash4_((float)r->cell_x + 31.0f,
                 (float)r->cell_y + 211.0f,
                 (float)s->seed + (float)r->group * 0.017f + 503.0f, h);
    float variation = snake_clamp_(s->crawlers_size_variation, 0.0f, 1.0f);
    float scale = snake_scale_(max(s->crawlers_scale, 0.25f));
    float size_jitter = 1.0f + (h[2] - 0.5f) * 2.0f * variation * 0.32f;
    float former_half = 36.0f * scale * 0.5f * size_jitter;
    float length_mul = 1.60f + (h[0] - 0.5f) * 0.80f * variation;
    float thickness_mul = (1.0f + (h[1] - 0.5f) * 0.40f * variation) / 1.50f;

    *half_length = min(former_half * length_mul, cellw * 0.62f);
    *radius_wu = former_half * thickness_mul;
}

static float snake_raise_(float phase, float seed, float *move_phase)
{
    float period = snake_mix_(17.0f, 26.0f, seed);
    float shifted = max(phase, 0.0f) + seed * period;
    float cycle = floorf(shifted / period);
    float local = shifted - cycle * period;
    float begin = period * 0.48f;
    const float rise = 2.20f, hold = 2.40f, fall = 2.20f;
    float total = rise + hold + fall;
    float stopped = cycle * total + snake_clamp_(local - begin, 0.0f, total);
    *move_phase = phase - stopped * 0.88f;
    return snake_clamp_(snake_smooth_(begin, begin + rise, local)
                      * (1.0f - snake_smooth_(begin + rise + hold,
                                               begin + total, local)), 0.0f, 1.0f);
}

static bool snake_mode_(const r_avfx_surface_materials_t *s)
{
    return s && (s->requested_family_mask & SURFMAT_FAMILY_CRAWLERS)
        && s->crawlers_floors && s->crawlers_alpha > 0.001f
        && s->crawlers_density > 0.001f
        && (s->crawlers_variant == 0 || s->crawlers_variant == 1
            || s->crawlers_variant >= 10);
}

static void snake_drop_routes_(void)
{
    if (s_routes) {
        for (int i = 0; i < s_num_routes; i++)
            if (s_routes[i].path)
                Z_Free(s_routes[i].path);
        Z_Free(s_routes);
    }
    s_routes = NULL;
    if (s_overlap_entries)
        Z_Free(s_overlap_entries);
    s_overlap_entries = NULL;
    s_overlap_capacity = 0;
    s_num_routes = s_route_capacity = 0;
    s_route_topology_generation = 0;
    s_route_cell = 0.0f;
    s_route_seed = 0;
    s_sim_phase = s_sim_previous_phase = 0.0f;
    s_occupancy_key = 0;
    s_occupied_routes = 0;
    s_routes_complete = false;
    s_event_head = s_event_count = 0;
    s_contact_count = 0;
    memset(s_contact_fields, 0, sizeof(s_contact_fields));
    memset(s_existing_feeders, 0, sizeof(s_existing_feeders));
    s_contact_serial = 0;
    s_live_events = false;
    s_surface_contact_count = 0;
    /* Every route object is gone, so every pinned Engaged route index is now a
     * dangling reference.  Dropping the pin list here is what makes a map
     * change / world reload a hard combat reset on the renderer side. */
    s_combat_engaged_count = 0;
    memset(s_combat_engaged_route, 0, sizeof(s_combat_engaged_route));
    memset(s_combat_engaged_identity, 0, sizeof(s_combat_engaged_identity));
}

static bool snake_push_route_(int x, int y, int group)
{
    if (s_num_routes >= SNAKE3D_MAX_ROUTES)
        return false;
    if (s_num_routes == s_route_capacity) {
        int cap = s_route_capacity ? s_route_capacity * 2 : 1024;
        if (cap > SNAKE3D_MAX_ROUTES) cap = SNAKE3D_MAX_ROUTES;
        s_routes = Z_Realloc(s_routes, (size_t)cap * sizeof(*s_routes));
        s_route_capacity = cap;
    }
    snake_route_t *route = &s_routes[s_num_routes++];
    memset(route, 0, sizeof(*route));
    route->cell_x = x;
    route->cell_y = y;
    route->group = group;
    route->identity = snake_identity_(x, y, group);
    route->true_3d = snake_route_is_3d_(x, y);
    return true;
}

/* Area-owned spawn eligibility.  A connected coplanar platform is one
 * population domain regardless of how many BSP faces triangulate it.  Narrow
 * treads stay traversable topology, but contribute zero spawn candidates. */
static bool snake_group_is_broad_spawn_(const q2px_surface_topology_t *topo,
                                        int group, float cellw)
{
    if (!topo || group < 0 || group >= topo->num_groups)
        return false;
    const q2px_topo_group_t *g = &topo->groups[group];
    if (g->normal[2] < 0.35f || g->num_faces <= 0)
        return false;
    float min_span = max(SNAKE_SPAWN_MIN_PLATFORM_SPAN,
                         min(cellw * 0.45f, 160.0f));
    float span_x = g->maxs[0] - g->mins[0];
    float span_y = g->maxs[1] - g->mins[1];
    if (min(span_x, span_y) < min_span)
        return false;
    float area = 0.0f;
    for (int i = 0; i < g->num_faces; i++) {
        int fi = topo->group_faces[g->first_face + i];
        if (fi >= 0 && fi < topo->num_faces)
            area += max(topo->faces[fi].surface_area, 0.0f);
    }
    return area >= min_span * min_span * 0.70f;
}

/* Build one globally aligned density grid over each broad connected floor.
 * Candidate count is therefore proportional to drawable platform area, not to
 * BSP face/group count.  In particular, a hundred stair treads cannot crowd a
 * large floor out of the bounded route budget.  No raw BSP scan. */
static bool snake_build_routes_(const r_avfx_surface_materials_t *snap)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    if (!topo || !snake_mode_(snap)) {
        snake_drop_routes_();
        return false;
    }
    float scale = snake_scale_(max(snap->crawlers_scale, 0.25f));
    float cell = 80.0f * max(scale, 1.0f);
    if (s_routes_complete && s_route_topology_generation == topo->generation
        && s_route_seed == snap->seed
        && fabsf(s_route_cell - cell) < 0.001f)
        return true;

    snake_drop_routes_();
    bool complete = true;
    for (int g = 0; g < topo->num_groups && complete; g++) {
        const q2px_topo_group_t *grp = &topo->groups[g];
        if (!snake_group_is_broad_spawn_(topo, g, cell))
            continue;
        int x0 = (int)floorf(grp->mins[0] / cell);
        int x1 = (int)ceilf(grp->maxs[0] / cell) - 1;
        int y0 = (int)floorf(grp->mins[1] / cell);
        int y1 = (int)ceilf(grp->maxs[1] / cell) - 1;
        if (x1 < x0 || y1 < y0)
            continue;
        if ((int64_t)(x1 - x0 + 1) * (int64_t)(y1 - y0 + 1) > SNAKE3D_MAX_ROUTES)
            continue;                       /* corrupt/absurd bounds fail planar */
        for (int y = y0; y <= y1 && complete; y++)
            for (int x = x0; x <= x1; x++) {
                if (!snake_push_route_(x, y, g)) { complete = false; break; }
            }
    }
    if (!complete) {
        Com_WPrintf("AVFX snakes: route cap exceeded; keeping the analytic fallback\n");
        snake_drop_routes_();
        return false;
    }
    s_route_topology_generation = topo->generation;
    s_route_cell = cell;
    s_route_seed = snap->seed;
    s_sim_phase = s_sim_previous_phase = snap->crawler_phase;
    s_routes_complete = s_num_routes > 0;
    if (snap->debug && s_diag_route_generation != topo->generation) {
        s_diag_route_generation = topo->generation;
        Com_Printf("AVFX Snake geometry: routes=%d complete=%d cell=%.1f cap=%d\n",
                   s_num_routes, s_routes_complete ? 1 : 0, cell,
                   SNAKE3D_MAX_INSTANCES);
    }
    Com_DPrintf("AVFX snakes: %d independent route candidates, cell %.1f\n",
                s_num_routes, cell);
    return s_routes_complete;
}

static bool snake_group_support_(const q2px_surface_topology_t *topo, int group,
                                 float x, float y, vec3_t origin, vec3_t normal,
                                 int *out_face)
{
    if (out_face) *out_face = -1;
    if (!topo || group < 0 || group >= topo->num_groups)
        return false;
    const q2px_topo_group_t *g = &topo->groups[group];
    for (int i = 0; i < g->num_faces; i++) {
        int fi = topo->group_faces[g->first_face + i];
        if (fi < 0 || fi >= topo->num_faces)
            continue;
        const q2px_topo_face_t *f = &topo->faces[fi];
        if (f->normal[2] < 0.35f || !Q2PX_SurfaceTopology_PointInFaceXY(topo, fi, x, y))
            continue;
        origin[0] = x; origin[1] = y;
        origin[2] = (f->dist - f->normal[0] * x - f->normal[1] * y)
                  / max(f->normal[2], 1e-6f);
        VectorCopy(f->normal, normal);
        if (out_face) *out_face = fi;
        return true;
    }
    return false;
}

typedef struct {
    vec3_t world;
    float key;
    float profile;
    float size;
    float radius;
    bool wall;
} snake_prey_t;

static void snake_prey_profile_(int pid, float *size, float *density,
                                float *speed, float *wobble, float *sag)
{
    static const float table[8][5] = {
        { 5.0f, 1.30f, 1.35f, 0.75f, 0.00f },
        { 8.6f, 0.55f, 0.55f, 0.35f, 0.10f },
        { 7.6f, 0.70f, 1.00f, 0.55f, 0.85f },
        { 7.0f, 0.85f, 1.70f, 1.00f, 0.25f },
        { 3.4f, 1.75f, 1.10f, 0.70f, 0.05f },
        { 6.6f, 0.45f, 0.95f, 0.85f, 0.35f },
        {13.0f, 0.30f, 1.25f, 1.00f, 0.45f },
        { 6.2f, 0.35f, 0.16f, 0.30f, 0.15f },
    };
    int i = pid < 1 ? 0 : (pid > 8 ? 7 : pid - 1);
    *size = table[i][0];
    *density = table[i][1];
    *speed = table[i][2];
    *wobble = table[i][3];
    *sag = table[i][4];
}

static bool snake_group_frame_(const q2px_surface_topology_t *topo, int face,
                               int *group, vec3_t normal, vec3_t haxis,
                               vec3_t vaxis, float bounds[4], float *dist)
{
    if (!topo || face < 0 || face >= topo->num_faces)
        return false;
    const q2px_topo_face_t *owner = &topo->faces[face];
    int g = owner->group;
    if (g < 0 || g >= topo->num_groups || owner->normal[2] <= -0.35f)
        return false;
    VectorCopy(owner->normal, normal);
    VectorNormalize(normal);
    vec3_t ref = { 0.0f, 0.0f, 1.0f };
    if (fabsf(normal[2]) >= 0.90f)
        VectorSet(ref, 1.0f, 0.0f, 0.0f);
    float nd = DotProduct(ref, normal);
    VectorMA(ref, -nd, normal, vaxis);
    if (VectorNormalize(vaxis) < 1e-5f)
        return false;
    CrossProduct(normal, vaxis, haxis);
    VectorNormalize(haxis);

    bounds[0] = bounds[2] = 1e30f;
    bounds[1] = bounds[3] = -1e30f;
    const q2px_topo_group_t *grp = &topo->groups[g];
    for (int i = 0; i < grp->num_faces; i++) {
        int fi = topo->group_faces[grp->first_face + i];
        if (fi < 0 || fi >= topo->num_faces)
            continue;
        const q2px_topo_face_t *f = &topo->faces[fi];
        for (int j = 0; j < f->num_verts; j++) {
            const vec3_t *p = &topo->verts[f->first_vert + j];
            float u = DotProduct(*p, haxis);
            float v = DotProduct(*p, vaxis);
            bounds[0] = fminf(bounds[0], u); bounds[1] = fmaxf(bounds[1], u);
            bounds[2] = fminf(bounds[2], v); bounds[3] = fmaxf(bounds[3], v);
        }
    }
    if (!(bounds[0] < bounds[1] && bounds[2] < bounds[3]))
        return false;
    *group = g;
    *dist = owner->dist;
    return true;
}

/* Exact support in the same orientation-independent (h,v) basis used by the
 * crawler shader.  PointInFaceXY is deliberately retained for walkable Snake
 * life; a vertical wall has a degenerate XY projection and therefore needs
 * this separate bounded query over only one coplanar topology group. */
static bool snake_point_in_face_basis_(const q2px_surface_topology_t *topo,
                                       int face, float u, float v,
                                       const vec3_t haxis, const vec3_t vaxis)
{
    if (!topo || face < 0 || face >= topo->num_faces)
        return false;
    const q2px_topo_face_t *f = &topo->faces[face];
    bool inside = false;
    for (int i = 0, j = f->num_verts - 1; i < f->num_verts; j = i++) {
        const vec3_t *pa = &topo->verts[f->first_vert + i];
        const vec3_t *pb = &topo->verts[f->first_vert + j];
        float au = DotProduct(*pa, haxis), av = DotProduct(*pa, vaxis);
        float bu = DotProduct(*pb, haxis), bv = DotProduct(*pb, vaxis);
        float ex = bu - au, ey = bv - av;
        float cross = (u - au) * ey - (v - av) * ex;
        float edge2 = ex * ex + ey * ey;
        float along = (u - au) * ex + (v - av) * ey;
        if (cross * cross <= 1e-6f * max(edge2, 1.0f)
            && along >= -0.001f && along <= edge2 + 0.001f)
            return true;
        if ((av > v) != (bv > v)) {
            float x = au + (bu - au) * (v - av) / (bv - av);
            if (u < x)
                inside = !inside;
        }
    }
    return inside;
}

static bool snake_group_surface_point_(const q2px_surface_topology_t *topo,
                                        int group, const vec3_t normal,
                                        const vec3_t haxis, const vec3_t vaxis,
                                        float plane_dist, float u, float v,
                                        vec3_t world, int *out_face)
{
    if (out_face) *out_face = -1;
    if (!topo || group < 0 || group >= topo->num_groups)
        return false;
    VectorScale(normal, plane_dist, world);
    VectorMA(world, u, haxis, world);
    VectorMA(world, v, vaxis, world);
    const q2px_topo_group_t *g = &topo->groups[group];
    for (int i = 0; i < g->num_faces; i++) {
        int fi = topo->group_faces[g->first_face + i];
        if (fi < 0 || fi >= topo->num_faces)
            continue;
        if (!snake_point_in_face_basis_(topo, fi, u, v, haxis, vaxis))
            continue;
        if (out_face) *out_face = fi;
        return true;
    }
    return false;
}

static void snake_prey_stadium_(const float start[2], const float dir_in[2],
                                float t, const float lo[2], const float hi[2],
                                float weave, float pos[2])
{
    float span[2] = { fmaxf(hi[0] - lo[0], 1e-4f),
                      fmaxf(hi[1] - lo[1], 1e-4f) };
    float half[2] = { span[0] * 0.5f, span[1] * 0.5f };
    float centre[2] = { (lo[0] + hi[0]) * 0.5f,
                        (lo[1] + hi[1]) * 0.5f };
    float dl = sqrtf(dir_in[0] * dir_in[0] + dir_in[1] * dir_in[1]);
    float d[2] = { dl > 1e-6f ? dir_in[0] / dl : 1.0f,
                   dl > 1e-6f ? dir_in[1] / dl : 0.0f };
    float n[2] = { -d[1], d[0] };
    float along_x = fabsf(d[0]) > 1e-4f ? half[0] / fabsf(d[0]) : 1e6f;
    float along_y = fabsf(d[1]) > 1e-4f ? half[1] / fabsf(d[1]) : 1e6f;
    float cross_x = fabsf(n[0]) > 1e-4f ? half[0] / fabsf(n[0]) : 1e6f;
    float cross_y = fabsf(n[1]) > 1e-4f ? half[1] / fabsf(n[1]) : 1e6f;
    float along_room = fminf(along_x, along_y);
    float cross_room = fminf(cross_x, cross_y);
    float radius = fmaxf(fminf(cross_room * 0.44f, along_room * 0.18f)
                         * snake_mix_(0.62f, 1.0f, weave), 1e-4f);
    float fit_x = fabsf(d[0]) > 1e-4f
                ? (half[0] - fabsf(n[0]) * radius) / fabsf(d[0]) : 1e6f;
    float fit_y = fabsf(d[1]) > 1e-4f
                ? (half[1] - fabsf(n[1]) * radius) / fabsf(d[1]) : 1e6f;
    float straight_half = fmaxf(fminf(fit_x, fit_y), 0.0f);
    float used[2] = { fabsf(d[0]) * straight_half + fabsf(n[0]) * radius,
                      fabsf(d[1]) * straight_half + fabsf(n[1]) * radius };
    float slack[2] = { fmaxf(half[0] - used[0], 0.0f),
                       fmaxf(half[1] - used[1], 0.0f) };
    for (int a = 0; a < 2; a++) {
        float desired = snake_clamp_(start[a] - centre[a], -slack[a], slack[a]);
        centre[a] += desired * (0.25f + 0.45f * weave);
    }

    float straight_len = straight_half * 2.0f;
    float arc_len = M_PIf * radius;
    float perimeter = fmaxf(straight_len * 2.0f + arc_len * 2.0f, 1e-4f);
    float s = fmodf(t, perimeter);
    if (s < 0.0f) s += perimeter;
    if (s < straight_len) {
        pos[0] = centre[0] - d[0] * straight_half + n[0] * radius + d[0] * s;
        pos[1] = centre[1] - d[1] * straight_half + n[1] * radius + d[1] * s;
    } else if (s < straight_len + arc_len) {
        float a = (s - straight_len) / radius;
        pos[0] = centre[0] + d[0] * straight_half
               + n[0] * radius * cosf(a) + d[0] * radius * sinf(a);
        pos[1] = centre[1] + d[1] * straight_half
               + n[1] * radius * cosf(a) + d[1] * radius * sinf(a);
    } else if (s < straight_len * 2.0f + arc_len) {
        float q = s - straight_len - arc_len;
        pos[0] = centre[0] + d[0] * straight_half - n[0] * radius - d[0] * q;
        pos[1] = centre[1] + d[1] * straight_half - n[1] * radius - d[1] * q;
    } else {
        float a = (s - straight_len * 2.0f - arc_len) / radius;
        pos[0] = centre[0] - d[0] * straight_half
               - n[0] * radius * cosf(a) - d[0] * radius * sinf(a);
        pos[1] = centre[1] - d[1] * straight_half
               - n[1] * radius * cosf(a) + d[1] * radius * sinf(a);
    }
    pos[0] = snake_clamp_(pos[0], lo[0], hi[0]);
    pos[1] = snake_clamp_(pos[1], lo[1], hi[1]);
}

static bool snake_find_prey_group_(const snake_route_t *r,
                                   const r_avfx_surface_materials_t *s,
                                   const q2px_surface_topology_t *topo,
                                   int target_face, const vec3_t search_world,
                                   const vec3_t hunt_forward, float reach,
                                   float lateral_fraction, bool wall,
                                   snake_prey_t *out)
{
    if (!r || !s || !topo || !out || !r->true_3d
        || target_face < 0 || target_face >= topo->num_faces
        || (s->crawlers_variant != 0 && s->crawlers_variant != 1))
        return false;
    const q2px_topo_face_t *target = &topo->faces[target_face];
    if ((wall && (target->normal[2] <= -0.35f || target->normal[2] >= 0.35f))
        || (!wall && target->normal[2] < 0.35f))
        return false;

    int group;
    vec3_t normal, haxis, vaxis;
    float bounds[4], plane_dist;
    if (!snake_group_frame_(topo, target_face, &group, normal, haxis, vaxis,
                            bounds, &plane_dist))
        return false;

    float seed = (float)s->seed;
    vec3_t sample = { search_world[0] * 0.9f + seed * 0.002f,
                      search_world[1] * 0.9f + seed * 0.002f,
                      search_world[2] * 0.9f + seed * 0.002f };
    float local_cluster = snake_fbm3_(sample, normal, 320.0f, 2);
    float occ = snake_clamp_(s->crawlers_density
              * snake_mix_(1.0f, 0.35f + 1.65f * local_cluster,
                           snake_clamp_(s->crawlers_clustering, 0.0f, 1.0f)),
                             0.0f, 1.0f)
              * Q2PX_SurfaceWildlifeDensityScale(s->quality);
    if (occ <= 0.001f)
        return false;

    int p0 = 1, p1 = 1;
    float profile_mix = 0.0f;
    if (s->crawlers_variant == 0) {
        vec3_t region = { search_world[0] * 0.75f + seed * 0.001f,
                          search_world[1] * 0.75f + seed * 0.001f,
                          search_world[2] * 0.75f + seed * 0.001f };
        float rp = snake_clamp_(snake_fbm3_(region, normal, 700.0f, 3),
                                0.0f, 0.999f) * 8.0f;
        p0 = (int)floorf(rp) + 1;
        p1 = p0 % 8 + 1;
        profile_mix = snake_smooth_(0.35f, 0.65f, snake_fract_(rp));
    }

    float population = snake_clamp_(s->crawlers_population, 1.0f, 100.0f);
    float cellw = 64.0f / sqrtf(population);
    float ahead_uv[2] = {
        DotProduct(search_world, haxis), DotProduct(search_world, vaxis)
    };
    int centre_x = (int)floorf(ahead_uv[0] / cellw);
    int centre_y = (int)floorf(ahead_uv[1] / cellw);
    float bmin[2] = { bounds[0] / cellw, bounds[2] / cellw };
    float bmax[2] = { bounds[1] / cellw, bounds[3] / cellw };
    float best = 1e30f;

    for (int cy = -2; cy <= 2; cy++) for (int cx = -2; cx <= 2; cx++) {
        float cell[2] = { (float)(centre_x + cx), (float)(centre_y + cy) };
        float h0[4], h1[4];
        snake_hash4_(cell[0], cell[1], seed, h0);
        if (h0[0] > occ)
            continue;
        snake_hash4_(cell[0] + 17.0f, cell[1] + 31.0f, seed, h1);
        int pid = s->crawlers_variant == 1
                ? (int)floorf(h1[1] * 8.0f) + 1
                : (h1[3] < profile_mix ? p1 : p0);
        if (wall && pid == 7)
            continue;                       /* tadpoles never climb walls */
        float psize, pdens, pspeed, pwobble, psag;
        snake_prey_profile_(pid, &psize, &pdens, &pspeed, &pwobble, &psag);
        if (h0[0] > occ * pdens)
            continue;
        float variation = snake_clamp_(s->crawlers_size_variation, 0.0f, 1.0f);
        float jitter = 1.0f + (h1[2] - 0.5f) * 2.0f * variation * 0.60f;
        float half_wu = fminf(psize * max(s->crawlers_scale, 0.25f)
                              * 0.5f * jitter, cellw * 0.38f);
        float margin = fmaxf(half_wu / cellw, 1e-5f) * 1.45f;
        float lo[2] = { fmaxf(cell[0] - 0.5f, bmin[0]) + margin,
                        fmaxf(cell[1] - 0.5f, bmin[1]) + margin };
        float hi[2] = { fminf(cell[0] + 1.5f, bmax[0]) - margin,
                        fminf(cell[1] + 1.5f, bmax[1]) - margin };
        if (lo[0] > hi[0] || lo[1] > hi[1])
            continue;
        float angle = h0[1] * 2.0f * M_PIf;
        float dir[2] = { cosf(angle), sinf(angle) };
        float start[2] = { snake_mix_(lo[0], hi[0], h1[0]),
                           snake_mix_(lo[1], hi[1], h1[1]) };
        float rate = (0.055f + 0.075f * h0[2]) * pspeed;
        float tb = s->crawler_phase * rate + h0[3] * 10.0f;
        float tw = tb + psag * 0.02f
                 * sinf(2.0f * M_PIf * (tb * 5.0f + h1[0]));
        float route[2];
        snake_prey_stadium_(start, dir, tw, lo, hi,
                            snake_clamp_(s->crawlers_route_wander * pwobble,
                                         0.0f, 1.0f), route);
        float u = route[0] * cellw, v = route[1] * cellw;
        vec3_t world = {
            haxis[0] * u + vaxis[0] * v + normal[0] * plane_dist,
            haxis[1] * u + vaxis[1] * v + normal[1] * plane_dist,
            haxis[2] * u + vaxis[2] * v + normal[2] * plane_dist
        };
        vec3_t supported;
        int support_face;
        if (!snake_group_surface_point_(topo, group, normal, haxis, vaxis,
                                        plane_dist, u, v, supported, &support_face))
            continue;
        if (wall && s->crawlers_wall_distribution != 0) {
            const q2px_topo_group_t *grp = &topo->groups[group];
            float invh = 1.0f / max(grp->maxs[2] - grp->mins[2], 1e-6f);
            float ch = snake_clamp_((supported[2] - grp->mins[2]) * invh,
                                    0.0f, 1.0f);
            float wig = (snake_fbm3_(supported, normal, 120.0f, 3) - 0.5f) * 0.22f;
            float band = 1.0f - snake_smooth_(
                snake_clamp_(s->crawlers_wall_height, 0.0f, 1.0f)
                    - max(s->crawlers_wall_fade, 0.01f) + wig,
                snake_clamp_(s->crawlers_wall_height, 0.0f, 1.0f)
                    + max(s->crawlers_wall_fade, 0.01f) + wig, ch);
            if (band <= 0.002f)
                continue;
        }
        vec3_t delta = { supported[0] - r->life.x,
                         supported[1] - r->life.y,
                         supported[2] - r->life.z };
        float dist2 = DotProduct(delta, delta);
        float along = DotProduct(delta, hunt_forward);
        float lateral = sqrtf(max(dist2 - along * along, 0.0f));
        if (along < 0.5f || dist2 > reach * reach
            || lateral > fmaxf(8.0f, reach * lateral_fraction))
            continue;
        float score = dist2 + lateral * lateral;
        if (score >= best)
            continue;
        best = score;
        VectorCopy(supported, out->world);
        out->key = cell[0] * 7919.0f + cell[1] * 104729.0f;
        out->profile = (float)pid;
        out->size = fmaxf(half_wu * 2.0f, 2.0f);
        out->radius = fmaxf(out->size * 5.0f, 40.0f);
        out->wall = wall;
    }
    return best < 1e29f;
}

static bool snake_find_prey_(const snake_route_t *r,
                             const r_avfx_surface_materials_t *s,
                             const q2px_surface_topology_t *topo,
                             float reach, snake_prey_t *out)
{
    vec3_t forward = { cosf(r->life.heading), sinf(r->life.heading), 0.0f };
    vec3_t search = { r->life.x + forward[0] * reach * 0.55f,
                      r->life.y + forward[1] * reach * 0.55f,
                      r->life.z };
    return snake_find_prey_group_(r, s, topo, r->life.face, search, forward,
                                  reach, 0.72f, false, out);
}

/* A Snake itself remains floor-bound, but a true-3D individual can rear up at
 * an edge and hunt on the directly incident wall.  The search never scans the
 * map: only the canonical edges of its current support face and their one
 * neighbouring face are considered. */
static bool snake_find_wall_prey_(const snake_route_t *r,
                                  const r_avfx_surface_materials_t *s,
                                  const q2px_surface_topology_t *topo,
                                  float half_length, float radius_wu,
                                  snake_prey_t *out)
{
    if (!r || !s || !topo || !out || !r->true_3d || !s->crawlers_walls
        || r->life.face < 0 || r->life.face >= topo->num_faces)
        return false;
    const q2px_topo_face_t *floor = &topo->faces[r->life.face];
    if (floor->normal[2] < 0.35f)
        return false;

    vec3_t origin = { r->life.x, r->life.y, r->life.z };
    vec3_t floor_forward = { cosf(r->life.heading), sinf(r->life.heading), 0.0f };
    float approach = max(radius_wu * 2.8f, min(half_length * 0.45f, 52.0f));
    float rise = max(half_length * 0.78f, radius_wu * 2.2f);
    float best = 1e30f;

    for (int e = 0; e < floor->num_verts; e++) {
        int edge_slot = topo->face_edges[floor->first_vert + e];
        if (edge_slot < 0 || edge_slot >= topo->num_edges)
            continue;
        const q2px_topo_edge_t *edge = &topo->edges[edge_slot];
        int wall_face = edge->face_a == r->life.face ? edge->face_b
                      : edge->face_b == r->life.face ? edge->face_a : -1;
        if (wall_face < 0 || wall_face >= topo->num_faces)
            continue;
        const q2px_topo_face_t *wall = &topo->faces[wall_face];
        if (wall->normal[2] <= -0.35f || wall->normal[2] >= 0.35f)
            continue;
        if (wall->group < 0 || wall->group >= topo->num_groups)
            continue;

        float signed_plane = wall->dist - DotProduct(wall->normal, origin);
        vec3_t closest;
        VectorMA(origin, signed_plane, wall->normal, closest);
        float wx = closest[0] - origin[0], wy = closest[1] - origin[1];
        float wall_dist = sqrtf(wx * wx + wy * wy);
        float in_front = wx * floor_forward[0] + wy * floor_forward[1];
        if (wall_dist > approach || in_front < -max(radius_wu * 0.35f, 2.0f))
            continue;

        const q2px_topo_group_t *grp = &topo->groups[wall->group];
        float min_z = max(origin[2] + 0.5f, grp->mins[2] + 0.5f);
        float max_z = min(origin[2] + rise, grp->maxs[2] - 0.5f);
        if (min_z > max_z)
            continue;
        vec3_t search;
        VectorCopy(closest, search);
        search[2] = snake_mix_(min_z, max_z, 0.56f);
        vec3_t hunt_forward;
        VectorSubtract(search, origin, hunt_forward);
        float hunt_reach = sqrtf(approach * approach + rise * rise);
        if (VectorNormalize(hunt_forward) < 1e-5f)
            continue;

        snake_prey_t prey;
        if (!snake_find_prey_group_(r, s, topo, wall_face, search,
                                    hunt_forward, hunt_reach, 0.84f, true, &prey))
            continue;
        float dx = prey.world[0] - origin[0];
        float dy = prey.world[1] - origin[1];
        float dz = prey.world[2] - origin[2];
        float horizontal = sqrtf(dx * dx + dy * dy);
        float forward = dx * floor_forward[0] + dy * floor_forward[1];
        if (dz < 0.5f || dz > rise || horizontal > approach * 1.25f
            || forward < -max(radius_wu * 0.35f, 2.0f))
            continue;
        float score = dx * dx + dy * dy + dz * dz;
        if (score >= best)
            continue;
        best = score;
        *out = prey;
    }
    return best < 1e29f;
}

typedef struct {
    int group, face;
    float route_key;
    float profile, half_size, profile_speed, gait_cycles, glint, route_rate;
    float distance2;
    vec3_t world, normal, tangent;
    float plane_dist;
    bool wall;
    bool surface_handoff_valid;
    vec3_t surface_handoff;
} snake_existing_candidate_t;

#define SNAKE_EXISTING_CANDIDATES 128

static void snake_existing_profile_(int pid, float *speed, float *cycles,
                                    float *glint)
{
    static const float table[8][3] = {
        {1.35f, 26.0f, 0.15f}, {0.55f, 12.0f, 0.42f},
        {1.00f, 18.0f, 0.30f}, {1.70f, 30.0f, 0.60f},
        {1.10f, 24.0f, 0.25f}, {0.95f, 20.0f, 0.40f},
        {1.25f, 14.0f, 0.35f}, {0.16f,  3.0f, 0.55f},
    };
    int i = pid < 1 ? 0 : (pid > 8 ? 7 : pid - 1);
    *speed = table[i][0];
    *cycles = table[i][1];
    *glint = table[i][2];
}

static int snake_existing_profile_at_(const r_avfx_surface_materials_t *s,
                                      const vec3_t world, const vec3_t normal,
                                      const float h1[4])
{
    if (s->crawlers_variant == 1)
        return (int)floorf(h1[1] * 8.0f) + 1;
    if (s->crawlers_variant >= 2 && s->crawlers_variant <= 9)
        return s->crawlers_variant - 1;
    if (s->crawlers_variant != 0)
        return 0; /* Snake-only mode has no ordinary analytic wildlife. */
    float seed = (float)s->seed;
    vec3_t region = { world[0] * 0.75f + seed * 0.001f,
                      world[1] * 0.75f + seed * 0.001f,
                      world[2] * 0.75f + seed * 0.001f };
    float rp = snake_clamp_(snake_fbm3_(region, normal, 700.0f, 3),
                            0.0f, 0.999f) * 8.0f;
    int p0 = (int)floorf(rp) + 1;
    int p1 = p0 % 8 + 1;
    float mixv = snake_smooth_(0.35f, 0.65f, snake_fract_(rp));
    return h1[3] < mixv ? p1 : p0;
}

static bool snake_existing_route_owned_(float key, const vec3_t normal,
                                        float plane_dist)
{
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++) {
        const snake_existing_feeder_t *f = &s_existing_feeders[i];
        if (!f->active)
            continue;
        if (fabsf(f->source_route_key - key) < 4.0f
            && DotProduct(f->source_normal, normal) > 0.999f
            && fabsf(f->source_plane_dist - plane_dist) < 0.75f)
            return true;
    }
    return false;
}

static void snake_existing_candidate_insert_(
    snake_existing_candidate_t candidates[SNAKE_EXISTING_CANDIDATES],
    int *count, const snake_existing_candidate_t *candidate)
{
    int n = *count;
    int at = n;
    while (at > 0 && candidates[at - 1].distance2 > candidate->distance2)
        at--;
    if (at >= SNAKE_EXISTING_CANDIDATES)
        return;
    int end = min(n, SNAKE_EXISTING_CANDIDATES - 1);
    for (int i = end; i > at; i--)
        candidates[i] = candidates[i - 1];
    candidates[at] = *candidate;
    if (n < SNAKE_EXISTING_CANDIDATES)
        (*count)++;
}

/* Enumerate deterministic routes which exist NOW on one real coplanar group.
 * This is an acquisition-time query only (once per corpse), never a frame
 * scan.  The formula mirrors shader.c's ordinary 3x3 route evaluator, including
 * occupancy/profile/size/phase.  Consequently the captured point is an animal
 * the player could already see, not a carcass-seeded replacement. */
static void snake_collect_existing_group_(
    const r_avfx_surface_materials_t *s,
    const q2px_surface_topology_t *topo, int face, bool wall,
    const vec3_t search_world, const vec3_t corpse_world, float radius,
    const vec3_t handoff, bool handoff_valid,
    snake_existing_candidate_t candidates[SNAKE_EXISTING_CANDIDATES],
    int *candidate_count)
{
    int group;
    vec3_t normal, haxis, vaxis;
    float bounds[4], plane_dist;
    if (!snake_group_frame_(topo, face, &group, normal, haxis, vaxis,
                            bounds, &plane_dist))
        return;
    if ((wall && fabsf(normal[2]) >= 0.35f)
        || (!wall && normal[2] < 0.35f))
        return;

    float population = snake_clamp_(s->crawlers_population, 1.0f, 100.0f);
    float cellw = 64.0f / sqrtf(population);
    int centre_x = (int)floorf(DotProduct(search_world, haxis) / cellw);
    int centre_y = (int)floorf(DotProduct(search_world, vaxis) / cellw);
    int max_ring = min((int)ceilf(radius / cellw) + 2, 128);
    float bmin[2] = { bounds[0] / cellw, bounds[2] / cellw };
    float bmax[2] = { bounds[1] / cellw, bounds[3] / cellw };
    float seed = (float)s->seed;

    for (int ring = 0; ring <= max_ring; ring++) {
        for (int oy = -ring; oy <= ring; oy++) {
            for (int ox = -ring; ox <= ring; ox++) {
                if (ring > 0 && abs(ox) != ring && abs(oy) != ring)
                    continue;
                float cell[2] = { (float)(centre_x + ox),
                                  (float)(centre_y + oy) };
                float h0[4], h1[4];
                snake_hash4_(cell[0], cell[1], seed, h0);
                snake_hash4_(cell[0] + 17.0f, cell[1] + 31.0f, seed, h1);

                /* First-pass profile at cell centre; Auto is re-evaluated at
                 * the exact supported route point below, matching the shader. */
                vec3_t approx;
                VectorScale(normal, plane_dist, approx);
                VectorMA(approx, (cell[0] + 0.5f) * cellw, haxis, approx);
                VectorMA(approx, (cell[1] + 0.5f) * cellw, vaxis, approx);
                int pid = snake_existing_profile_at_(s, approx, normal, h1);
                if (pid < 1 || pid > 8 || (wall && pid == 7))
                    continue;
                float psize, pdens, pspeed, pwobble, psag;
                snake_prey_profile_(pid, &psize, &pdens, &pspeed,
                                    &pwobble, &psag);
                float jitter = 1.0f + (h1[2] - 0.5f) * 2.0f
                             * snake_clamp_(s->crawlers_size_variation, 0.0f, 1.0f)
                             * 0.60f;
                float half_wu = fminf(psize * max(s->crawlers_scale, 0.25f)
                                      * 0.5f * jitter, cellw * 0.38f);
                float margin = fmaxf(half_wu / cellw, 1e-5f) * 1.45f;
                float lo[2] = { fmaxf(cell[0] - 0.5f, bmin[0]) + margin,
                                fmaxf(cell[1] - 0.5f, bmin[1]) + margin };
                float hi[2] = { fminf(cell[0] + 1.5f, bmax[0]) - margin,
                                fminf(cell[1] + 1.5f, bmax[1]) - margin };
                if (lo[0] > hi[0] || lo[1] > hi[1])
                    continue;
                float angle = h0[1] * 2.0f * M_PIf;
                float dir[2] = { cosf(angle), sinf(angle) };
                float start[2] = { snake_mix_(lo[0], hi[0], h1[0]),
                                   snake_mix_(lo[1], hi[1], h1[1]) };
                float route_rate = (0.055f + 0.075f * h0[2]) * pspeed;
                float tb = s->crawler_phase * route_rate + h0[3] * 10.0f;
                float tw = tb + psag * 0.02f
                         * sinf(2.0f * M_PIf * (tb * 5.0f + h1[0]));
                float route[2], route_next[2];
                float weave = snake_clamp_(s->crawlers_route_wander * pwobble,
                                            0.0f, 1.0f);
                snake_prey_stadium_(start, dir, tw, lo, hi, weave, route);
                snake_prey_stadium_(start, dir, tw + 0.02f, lo, hi,
                                     weave, route_next);
                vec3_t supported;
                int support_face = -1;
                if (!snake_group_surface_point_(topo, group, normal, haxis, vaxis,
                        plane_dist, route[0] * cellw, route[1] * cellw,
                        supported, &support_face))
                    continue;

                pid = snake_existing_profile_at_(s, supported, normal, h1);
                if (pid < 1 || pid > 8 || (wall && pid == 7))
                    continue;
                snake_prey_profile_(pid, &psize, &pdens, &pspeed,
                                    &pwobble, &psag);
                vec3_t sample = { supported[0] * 0.9f + seed * 0.002f,
                                  supported[1] * 0.9f + seed * 0.002f,
                                  supported[2] * 0.9f + seed * 0.002f };
                float cluster = snake_fbm3_(sample, normal, 320.0f, 2);
                float occ = snake_clamp_(s->crawlers_density * snake_mix_(
                    1.0f, 0.35f + 1.65f * cluster,
                    snake_clamp_(s->crawlers_clustering, 0.0f, 1.0f)), 0.0f, 1.0f)
                    * Q2PX_SurfaceWildlifeDensityScale(s->quality);
                if (h0[0] > occ || h0[0] > occ * pdens)
                    continue;
                if (wall && s->crawlers_wall_distribution != 0) {
                    const q2px_topo_group_t *grp = &topo->groups[group];
                    float ch = snake_clamp_((supported[2] - grp->mins[2])
                              / max(grp->maxs[2] - grp->mins[2], 1e-6f),
                                              0.0f, 1.0f);
                    float wig = (snake_fbm3_(supported, normal, 120.0f, 3)
                               - 0.5f) * 0.22f;
                    float band = 1.0f - snake_smooth_(
                        snake_clamp_(s->crawlers_wall_height, 0.0f, 1.0f)
                            - max(s->crawlers_wall_fade, 0.01f) + wig,
                        snake_clamp_(s->crawlers_wall_height, 0.0f, 1.0f)
                            + max(s->crawlers_wall_fade, 0.01f) + wig, ch);
                    if (band <= 0.002f)
                        continue;
                }
                vec3_t delta;
                VectorSubtract(supported, corpse_world, delta);
                float distance2 = DotProduct(delta, delta);
                if (distance2 > radius * radius)
                    continue;
                float key = cell[0] * 7919.0f + cell[1] * 104729.0f;
                if (snake_existing_route_owned_(key, normal, plane_dist))
                    continue;
                snake_existing_candidate_t c;
                memset(&c, 0, sizeof(c));
                c.group = group; c.face = support_face;
                c.route_key = key; c.profile = (float)pid;
                c.half_size = half_wu; c.profile_speed = pspeed;
                snake_existing_profile_(pid, &c.profile_speed,
                                         &c.gait_cycles, &c.glint);
                c.route_rate = (0.055f + 0.075f * h0[2]) * c.profile_speed;
                c.distance2 = distance2; c.plane_dist = plane_dist;
                c.wall = wall; c.surface_handoff_valid = handoff_valid;
                VectorCopy(supported, c.world); VectorCopy(normal, c.normal);
                vec3_t next_world;
                VectorScale(normal, plane_dist, next_world);
                VectorMA(next_world, route_next[0] * cellw, haxis, next_world);
                VectorMA(next_world, route_next[1] * cellw, vaxis, next_world);
                VectorSubtract(next_world, supported, c.tangent);
                if (VectorNormalize(c.tangent) < 1e-5f)
                    VectorCopy(haxis, c.tangent);
                if (handoff_valid) VectorCopy(handoff, c.surface_handoff);
                snake_existing_candidate_insert_(candidates, candidate_count, &c);
            }
        }
        /* We only redirect the nearest bounded set.  Once enough real routes
         * have been found, farther rings cannot displace this ordered prefix. */
        if (*candidate_count >= SNAKE_EXISTING_CANDIDATES && ring > 2)
            break;
    }
}

static int snake_existing_feeder_active_count_(void)
{
    int count = 0;
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++)
        if (s_existing_feeders[i].active)
            count++;
    return count;
}

static int snake_existing_feeder_free_slot_(int active_limit)
{
    active_limit = max(0, min(active_limit, SNAKE_EXISTING_FEEDERS));
    if (snake_existing_feeder_active_count_() >= active_limit)
        return -1;
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++)
        if (!s_existing_feeders[i].active)
            return i;
    return -1;
}

static void snake_existing_feeder_release_carcass_(int carcass_route)
{
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++)
        if (s_existing_feeders[i].active
            && s_existing_feeders[i].carcass_route == carcass_route)
            memset(&s_existing_feeders[i], 0, sizeof(s_existing_feeders[i]));
}

static int snake_existing_feeder_count_carcass_(int carcass_route)
{
    int count = 0;
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++)
        if (s_existing_feeders[i].active
            && s_existing_feeders[i].carcass_route == carcass_route)
            count++;
    return count;
}

static int snake_acquire_existing_feeders_(
    int carcass_route, snake_route_t *corpse,
    const r_avfx_surface_materials_t *s,
    const q2px_surface_topology_t *topo, int max_new, int active_limit)
{
    if (!corpse || !s || !topo || max_new <= 0 || corpse->vaporized
        || (s->crawlers_variant != 0 && s->crawlers_variant != 1
            && (s->crawlers_variant < 2 || s->crawlers_variant > 9)))
        return 0;
    int target_face = -1;
    float target_z = corpse->death_origin[2];
    vec3_t target_normal;
    if (!Q2PX_SurfaceTopology_FindWalkableSupportXY(
            topo, corpse->death_origin[0], corpse->death_origin[1],
            corpse->death_origin[2], 32.0f, 192.0f, 0.35f,
            &target_face, &target_z, target_normal)
        || target_face < 0 || target_face >= topo->num_faces)
        return 0;
    vec3_t target_world = { corpse->death_origin[0], corpse->death_origin[1],
                            target_z };
    const q2px_topo_face_t *target = &topo->faces[target_face];
    int floor_group = target->group;
    float radius = max(768.0f, s_route_cell * 2.20f);
    snake_existing_candidate_t candidates[SNAKE_EXISTING_CANDIDATES];
    int candidate_count = 0;

    if (s->crawlers_floors)
        snake_collect_existing_group_(s, topo, target_face, false,
            target_world, target_world, radius, NULL, false,
            candidates, &candidate_count);

    if (s->crawlers_walls && floor_group >= 0
        && floor_group < topo->num_groups) {
        bool wall_group_seen[256] = { false };
        const q2px_topo_group_t *fg = &topo->groups[floor_group];
        for (int m = 0; m < fg->num_faces; m++) {
            int fi = topo->group_faces[fg->first_face + m];
            if (fi < 0 || fi >= topo->num_faces) continue;
            const q2px_topo_face_t *floor = &topo->faces[fi];
            for (int e = 0; e < floor->num_verts; e++) {
                int es = topo->face_edges[floor->first_vert + e];
                if (es < 0 || es >= topo->num_edges) continue;
                const q2px_topo_edge_t *edge = &topo->edges[es];
                int wi = edge->face_a == fi ? edge->face_b
                       : edge->face_b == fi ? edge->face_a : -1;
                if (wi < 0 || wi >= topo->num_faces) continue;
                const q2px_topo_face_t *wall = &topo->faces[wi];
                if (fabsf(wall->normal[2]) >= 0.35f
                    || wall->group < 0 || wall->group >= topo->num_groups)
                    continue;
                if (wall->group < (int)q_countof(wall_group_seen)
                    && wall_group_seen[wall->group])
                    continue;
                if (wall->group < (int)q_countof(wall_group_seen))
                    wall_group_seen[wall->group] = true;
                int va = floor->first_vert + e;
                int vb = floor->first_vert + ((e + 1) % floor->num_verts);
                vec3_t a, b, ab, ap, surface_handoff;
                VectorCopy(topo->verts[va], a); VectorCopy(topo->verts[vb], b);
                VectorSubtract(b, a, ab); VectorSubtract(target_world, a, ap);
                float den = DotProduct(ab, ab);
                float t = den > 1e-6f
                        ? snake_clamp_(DotProduct(ap, ab) / den, 0.0f, 1.0f)
                        : 0.0f;
                VectorMA(a, t, ab, surface_handoff);
                snake_collect_existing_group_(s, topo, wi, true,
                    surface_handoff, target_world, radius,
                    surface_handoff, true, candidates, &candidate_count);
            }
        }
    }

    int added = 0;
    for (int ci = 0; ci < candidate_count && added < max_new; ci++) {
        int slot = snake_existing_feeder_free_slot_(active_limit);
        if (slot < 0) break;
        const snake_existing_candidate_t *c = &candidates[ci];
        if (snake_existing_route_owned_(c->route_key, c->normal, c->plane_dist))
            continue;
        snake_existing_feeder_t *f = &s_existing_feeders[slot];
        memset(f, 0, sizeof(*f));
        f->active = f->alive = true;
        f->source_wall = c->wall;
        f->surface_handoff_valid = c->surface_handoff_valid;
        f->carcass_route = carcass_route;
        f->source_group = c->group; f->source_face = c->face;
        f->target_face = target_face; f->source_route_key = c->route_key;
        f->crawler_phase_at_capture = s->crawler_phase;
        f->source_plane_dist = c->plane_dist;
        f->target_plane_dist = target->dist;
        f->profile = c->profile; f->half_size = c->half_size;
        f->profile_speed = c->profile_speed; f->gait_cycles = c->gait_cycles;
        f->glint = c->glint; f->route_rate = c->route_rate;
        f->travel_rate = 12.0f + 18.0f * c->profile_speed;
        f->feed_seed = snake_fract_(c->route_key * 0.000173f + 0.37f);
        VectorCopy(c->world, f->source_world);
        VectorCopy(c->normal, f->source_normal);
        VectorCopy(c->tangent, f->source_tangent);
        VectorCopy(target_world, f->target_world);
        VectorCopy(target_normal, f->target_normal);
        if (c->surface_handoff_valid)
            VectorCopy(c->surface_handoff, f->surface_handoff);
        VectorCopy(c->world, f->current_world);
        VectorCopy(c->normal, f->current_normal);
        VectorCopy(c->tangent, f->current_tangent);
        f->current_plane_dist = c->plane_dist;
        added++;
    }
    return added;
}

static void snake_update_existing_feeder_(snake_existing_feeder_t *f,
                                          float crawler_phase)
{
    if (!f || !f->active)
        return;
    float travelled = max(crawler_phase - f->crawler_phase_at_capture, 0.0f)
                    * f->travel_rate;
    vec3_t target, target_delta;
    VectorCopy(f->target_world, target);
    vec3_t tref = { 0.0f, 0.0f, 1.0f }, tv, th;
    if (fabsf(f->target_normal[2]) >= 0.90f)
        VectorSet(tref, 1.0f, 0.0f, 0.0f);
    VectorMA(tref, -DotProduct(tref, f->target_normal), f->target_normal, tv);
    VectorNormalize(tv); CrossProduct(f->target_normal, tv, th); VectorNormalize(th);
    float angle = f->feed_seed * 2.0f * M_PIf;
    float ring = max(f->half_size * 1.55f, 1.0f);
    VectorMA(target, cosf(angle) * ring, th, target);
    VectorMA(target, sinf(angle) * ring, tv, target);

    vec3_t first_end, leg;
    if (f->source_wall && f->surface_handoff_valid)
        VectorCopy(f->surface_handoff, first_end);
    else
        VectorCopy(target, first_end);
    VectorSubtract(first_end, f->source_world, leg);
    float first_len = VectorLength(leg);
    vec3_t second;
    VectorSubtract(target, first_end, second);
    float second_len = VectorLength(second);
    float total = first_len + second_len;

    if (travelled < first_len && first_len > 1e-5f) {
        float p = snake_clamp_(travelled / first_len, 0.0f, 1.0f);
        VectorMA(f->source_world, p, leg, f->current_world);
        VectorCopy(f->source_normal, f->current_normal);
        VectorCopy(leg, f->current_tangent); VectorNormalize(f->current_tangent);
        f->current_plane_dist = f->source_plane_dist;
        f->current_feeding = 0.0f;
    } else if (travelled < total && second_len > 1e-5f) {
        float p = snake_clamp_((travelled - first_len) / second_len, 0.0f, 1.0f);
        VectorMA(first_end, p, second, f->current_world);
        VectorCopy(f->target_normal, f->current_normal);
        VectorCopy(second, f->current_tangent); VectorNormalize(f->current_tangent);
        f->current_plane_dist = f->target_plane_dist;
        f->current_feeding = 0.0f;
    } else {
        float feed_phase = (crawler_phase - f->crawler_phase_at_capture)
                         * (0.20f + 0.11f * f->profile_speed)
                         + f->feed_seed * 7.0f;
        float excursion = 0.5f + 0.5f * sinf(feed_phase);
        float orbit = angle + 0.34f * sinf(feed_phase * 0.73f);
        VectorCopy(f->target_world, f->current_world);
        VectorMA(f->current_world, cosf(orbit) * ring
                 * snake_mix_(0.85f, 2.15f, excursion), th, f->current_world);
        VectorMA(f->current_world, sinf(orbit) * ring
                 * snake_mix_(0.85f, 2.15f, excursion), tv, f->current_world);
        VectorCopy(f->target_normal, f->current_normal);
        VectorScale(th, -sinf(orbit), f->current_tangent);
        VectorMA(f->current_tangent, cosf(orbit), tv, f->current_tangent);
        VectorNormalize(f->current_tangent);
        f->current_plane_dist = f->target_plane_dist;
        f->current_feeding = 1.0f - excursion * 0.72f;
    }
    f->current_gait = (crawler_phase * f->route_rate
                     + f->feed_seed * 10.0f) * f->gait_cycles;
}

typedef struct {
    const q2px_surface_topology_t *topo;
    int preferred_face;
} snake_probe_context_t;

static bool snake_topology_clear_(void *opaque,
                                  float from_x, float from_y, float from_z,
                                  float to_x, float to_y, float to_z,
                                  float body_radius)
{
    (void)opaque;
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;

    /* Sweep above the higher support.  A stair riser ends at that support and
     * is therefore traversable; a real wall continues through the head-height
     * ray and blocks it.  A small horizontal hull stops the visible head before
     * its centre reaches the plane instead of letting half the mesh clip in. */
    float lift = snake_clamp_(body_radius * 0.35f, 2.0f, 8.0f);
    float half = snake_clamp_(body_radius * 0.18f, 0.75f, 3.0f);
    float z = max(from_z, to_z) + lift;
    vec3_t start = { from_x, from_y, z };
    vec3_t end = { to_x, to_y, z };
    vec3_t mins = { -half, -half, 0.0f };
    vec3_t maxs = {  half,  half, 0.0f };
    trace_t tr;
    CM_BoxTrace(&tr, start, end, mins, maxs, bsp->nodes, MASK_SOLID,
                glr.fd.extended);
    return !tr.startsolid && !tr.allsolid && tr.fraction >= 0.9999f;
}

/* Keep a constant-length chain with a bounded bend between neighbouring
 * sections.  The renderer may round this centreline, but it must never invent
 * a fold which is absent from the physical Snake.  A detected non-adjacent
 * self-crossing is straightened locally instead of being promoted into a knot. */
static void snake_stabilize_body_path_(q2px_snake_path_t *path,
                                       float body_radius)
{
    if (!path)
        return;
    const float max_turn = 0.62f;          /* about 35 degrees per section */
    float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 2; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            float ax = path->point[i - 1][0] - path->point[i - 2][0];
            float ay = path->point[i - 1][1] - path->point[i - 2][1];
            float bx = path->point[i][0] - path->point[i - 1][0];
            float by = path->point[i][1] - path->point[i - 1][1];
            float al = sqrtf(ax * ax + ay * ay);
            float bl = sqrtf(bx * bx + by * by);
            if (al < 1e-5f || bl < 1e-5f)
                continue;
            ax /= al; ay /= al; bx /= bl; by /= bl;
            float turn = atan2f(ax * by - ay * bx,
                                snake_clamp_(ax * bx + ay * by, -1.0f, 1.0f));
            turn = snake_clamp_(turn, -max_turn, max_turn);
            float c = cosf(turn), s = sinf(turn);
            float dx = ax * c - ay * s;
            float dy = ax * s + ay * c;
            float dz = snake_clamp_(path->point[i][2]
                                   - path->point[i - 1][2],
                                    -spacing * 0.82f, spacing * 0.82f);
            float planar = sqrtf(max(spacing * spacing - dz * dz, 0.01f));
            path->point[i][0] = path->point[i - 1][0] + dx * planar;
            path->point[i][1] = path->point[i - 1][1] + dy * planar;
            path->point[i][2] = path->point[i - 1][2] + dz;

            vec3_t a0, a1;
            VectorCopy(path->point[i - 1], a0);
            VectorCopy(path->point[i], a1);
            a0[2] = a1[2] = 0.0f;
            float clearance = max(body_radius * SNAKE_BODY_RADIUS * 2.1f,
                                  spacing * 0.12f);
            for (int j = 1; j + 1 < i; j++) {
                vec3_t b0, b1, closest;
                VectorCopy(path->point[j - 1], b0);
                VectorCopy(path->point[j], b1);
                b0[2] = b1[2] = 0.0f;
                if (snake_segment_segment_dist2_(a0, a1, b0, b1,
                                                 NULL, NULL, closest)
                    >= clearance * clearance)
                    continue;
                /* Preserve length and support height, but remove the local
                 * reversal which would make the tube pass through itself. */
                path->point[i][0] = path->point[i - 1][0] + ax * planar;
                path->point[i][1] = path->point[i - 1][1] + ay * planar;
                break;
            }
        }
    }
}

/* Last-resort physical invariant at the render-owner boundary.  A BSP support
 * correction is allowed a small numerical tolerance, never the long elastic
 * connector seen in quake736.  Invalid chains stay on their previous complete
 * pose and turn away; no malformed intermediate pose reaches the GPU. */
static bool snake_path_length_safe_(const q2px_snake_path_t *path)
{
    if (!path)
        return false;
    const float spacing = path->body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    const float tolerance = spacing * 0.08f;
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        vec3_t delta;
        VectorSubtract(path->point[i], path->point[i - 1], delta);
        if (fabsf(VectorLength(delta) - spacing) > tolerance)
            return false;
    }
    return true;
}

/* The head sweep alone cannot protect a long body while it turns beside a
 * wall.  Validate every physical chain section at Snake-body height; using the
 * higher endpoint lets legitimate stair risers pass while a real wall blocks. */
static bool snake_wall_clearance_(const q2px_snake_path_t *path,
                                  float body_radius)
{
    if (!path)
        return false;
    for (int i = 0; i + 1 < Q2PX_SNAKE_PATH_POINTS; i++)
        if (!snake_topology_clear_(NULL,
                path->point[i][0], path->point[i][1], path->point[i][2],
                path->point[i + 1][0], path->point[i + 1][1],
                path->point[i + 1][2], body_radius))
            return false;
    return true;
}

static bool snake_topology_probe_(void *opaque, float x, float y,
                                  float reference_z, float max_step_up,
                                  float max_drop, q2px_snake_support_t *out)
{
    snake_probe_context_t *ctx = (snake_probe_context_t *)opaque;
    s_perf_probes++;
    vec3_t normal;
    int face = -1;
    float z = reference_z;
    if (ctx && ctx->topo && ctx->preferred_face >= 0
        && ctx->preferred_face < ctx->topo->num_faces) {
        const q2px_topo_face_t *f = &ctx->topo->faces[ctx->preferred_face];
        if (f->normal[2] >= 0.35f
            && Q2PX_SurfaceTopology_PointInFaceXY(ctx->topo, ctx->preferred_face, x, y)) {
            float local_z = (f->dist - f->normal[0] * x - f->normal[1] * y)
                          / max(f->normal[2], 1e-6f);
            float dz = local_z - reference_z;
            if (dz <= max_step_up && dz >= -max_drop) {
                out->z = local_z;
                out->normal[0] = f->normal[0];
                out->normal[1] = f->normal[1];
                out->normal[2] = f->normal[2];
                out->face = ctx->preferred_face;
                return true;
            }
        }
    }
    if (!ctx || !Q2PX_SurfaceTopology_FindWalkableSupportXY(
            ctx->topo, x, y, reference_z, max_step_up, max_drop, 0.35f,
            &face, &z, normal))
        return false;
    out->z = z;
    out->normal[0] = normal[0];
    out->normal[1] = normal[1];
    out->normal[2] = normal[2];
    out->face = face;
    ctx->preferred_face = face;
    return true;
}

static void snake_forget_path_(snake_route_t *r)
{
    if (!r)
        return;
    if (r->path) {
        Z_Free(r->path);
        r->path = NULL;
    }
    memset(r->overpass, 0, sizeof(r->overpass));
    memset(r->previous_overpass, 0, sizeof(r->previous_overpass));
}

static void snake_clear_prey_(snake_route_t *r)
{
    if (!r) return;
    r->feed_phase = r->previous_feed_phase = 0.0f;
    r->prey_key = r->prey_profile = r->prey_size = r->prey_radius = 0.0f;
    VectorClear(r->prey_world);
}

static void snake_contact_field_add_(const vec3_t origin, float radius)
{
    unsigned now = Sys_Milliseconds();
    int slot = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < SNAKE_CONTACT_FIELD_MAX; i++) {
        if (!s_contact_fields[i].active
            || (int)(s_contact_fields[i].expires_ms - now) <= 0) {
            slot = i;
            break;
        }
        if (s_contact_fields[i].serial < oldest) {
            oldest = s_contact_fields[i].serial;
            slot = i;
        }
    }
    if (slot < 0) return;
    snake_contact_field_t *f = &s_contact_fields[slot];
    f->active = true;
    VectorCopy(origin, f->origin);
    f->radius = snake_clamp_(radius, 2.0f, 1024.0f);
    /* Exact procedural timeline seen by the surface shader this frame.  The
     * persistent record identifies who occupied the impact sphere THEN; it is
     * never interpreted as a place which remains lethal afterwards. */
    f->crawler_phase = gls.u_block.avfx_surfmat_crawler4[2];
    f->expires_ms = now + SNAKE_CARCASS_LIFETIME_MS;
    f->serial = ++s_contact_serial;
}

static bool snake_add_death_cut_(snake_route_t *r, float cut)
{
    cut = snake_clamp_(cut, 0.08f, 0.92f);
    for (int i = 0; i < r->death_cut_count; i++)
        if (fabsf(r->death_cuts[i] - cut) < 0.055f)
            return false;
    if (r->death_cut_count >= SNAKE_CARCASS_MAX_CUTS)
        return false;
    r->death_cuts[r->death_cut_count++] = cut;
    if (r->death_cut_count == 1)
        r->death_cut = cut;
    return true;
}

/* A dead identity must have one immutable world transform.  The render blend
 * normally interpolates previous/current simulation snapshots every tick; if
 * those snapshots are left different when life simulation stops, the corpse
 * repeats its last movement forever and every attached fly inherits the same
 * convulsion. */
static void snake_freeze_carcass_(snake_route_t *r)
{
    if (!r)
        return;
    r->previous_life = r->life;
    r->previous_pose_clock = r->pose_clock;
    r->previous_feed_phase = r->feed_phase;
    if (r->path)
        r->path->previous = r->path->current;
    memset(r->overpass, 0, sizeof(r->overpass));
    memset(r->previous_overpass, 0, sizeof(r->previous_overpass));
}

/* Withdraw one route from combat completely: no steering, no pending lunge, no
 * pin.  One function so "this Snake is out of combat" is a single code path for
 * death, release, master-off, world reload and renderer restart alike. */
static void snake_combat_detach_(snake_route_t *r)
{
    if (!r)
        return;
    if (r->combat_strike) {
        r->combat_strike = false;
        snake_clear_prey_(r);
    }
    r->combat_engaged = false;
    r->combat_target_active = false;
    VectorClear(r->combat_target);
    r->life.pursue_weight = 0.0f;
    r->life.pursue_x = r->life.pursue_y = 0.0f;
    int index = (int)(r - s_routes);
    for (int i = 0; i < s_combat_engaged_count; i++) {
        if (s_combat_engaged_route[i] != index)
            continue;
        s_combat_engaged_count--;
        s_combat_engaged_route[i] = s_combat_engaged_route[s_combat_engaged_count];
        s_combat_engaged_identity[i] = s_combat_engaged_identity[s_combat_engaged_count];
        break;
    }
}

static bool snake_kill_route_(snake_route_t *r, float cut,
                              const vec3_t hit, float strength,
                              uint32_t effects)
{
    if (!r || !r->path)
        return false;
    bool vaporize = (effects & Q2PX_WILDLIFE_EFFECT_VAPORIZE) != 0;
    if (r->dead && r->pulverized && (!vaporize || r->vaporized))
        return false;
    bool pulverize = vaporize
                  || (effects & Q2PX_WILDLIFE_EFFECT_PULVERIZE) != 0;
    bool first_death = !r->dead;
    bool changed = first_death;
    if (first_death) {
        r->dead = true;
        r->death_ms = Sys_Milliseconds();
        r->next_buzz_ms = r->death_ms + 10000u
                        + (r->identity % 2401u);
        r->death_cut_count = 0;
        /* The current public Surface quality owns the first-delay budget.
         * Resolve it on the next simulation tick instead of baking whichever
         * quality happened to be active in this weapon-contact callback. */
        r->next_feeder_acquire_ms = UINT32_MAX;
        memset(r->death_cuts, 0, sizeof(r->death_cuts));
        VectorCopy(hit, r->death_origin);
        VectorCopy(r->life.normal, r->death_normal);
        /* A corpse belongs to BSP support, not to the temporary arch that let
         * the living animal crawl over a neighbour.  An impact may drop it
         * immediately; retaining the arch would leave a permanently floating
         * carcass after the lower animal moved away. */
        /* A dead Snake leaves combat before anything else happens: the visual
         * kill and the game kill share ONE death identity, so whichever side
         * fires first must retire the other's state rather than racing it. */
        snake_combat_detach_(r);
        snake_clear_prey_(r);
        snake_freeze_carcass_(r);
    }
    if (pulverize) {
        changed = changed || !r->pulverized;
        r->pulverized = true;
        r->vaporized = vaporize;
        VectorCopy(hit, r->death_origin);
        if (vaporize) {
            snake_existing_feeder_release_carcass_((int)(r - s_routes));
            r->next_feeder_acquire_ms = 0;
        }
    } else {
        changed = snake_add_death_cut_(r, cut) || changed;
    }
    if (!changed)
        return false;
    r->death_strength = snake_clamp_(strength, 0.15f, 8.0f);
    /* DEATH is emitted for every newly-created cut as well as the initial
     * kill: it owns the local blood/meat burst and also stops this identity's
     * currently playing hiss on the client. */
    snake_event_push_(vaporize ? Q2PX_WILDLIFE_EVENT_VAPORIZE
                               : Q2PX_WILDLIFE_EVENT_DEATH,
                      hit, r->death_normal,
                      r->identity, r->death_strength);
    if (!vaporize && (effects & Q2PX_WILDLIFE_EFFECT_SCORCH))
        snake_event_push_(Q2PX_WILDLIFE_EVENT_SCORCH, hit, r->death_normal,
                          r->identity, r->death_strength);
    return true;
}

static void snake_process_contacts_(const r_avfx_surface_materials_t *s,
                                    float cellw)
{
    if (s_contact_count <= 0)
        return;
    for (int ci = 0; ci < s_contact_count; ci++) {
        const snake_contact_request_t *c = &s_contact_queue[ci];
        bool weapon = c->kind == Q2PX_WILDLIFE_CONTACT_WEAPON;
        bool radial_damage = weapon
                          && (c->effects
                              & Q2PX_WILDLIFE_EFFECT_RADIUS_DAMAGE);
        bool pulverize = weapon
                      && (c->effects & (Q2PX_WILDLIFE_EFFECT_PULVERIZE
                                      | Q2PX_WILDLIFE_EFFECT_VAPORIZE));
        int max_hits = weapon && !pulverize ? 1 : s_num_routes;
        int affected = 0;
        const float *hit_start = pulverize ? c->end : c->start;
        float minx = min(hit_start[0], c->end[0]) - c->radius - cellw;
        float maxx = max(hit_start[0], c->end[0]) + c->radius + cellw;
        float miny = min(hit_start[1], c->end[1]) - c->radius - cellw;
        float maxy = max(hit_start[1], c->end[1]) + c->radius + cellw;
        float minz = min(hit_start[2], c->end[2]) - c->radius - cellw;
        float maxz = max(hit_start[2], c->end[2]) + c->radius + cellw;
        for (int i = 0; i < s_num_routes && affected < max_hits; i++) {
            snake_route_t *r = &s_routes[i];
            if (!r->occupied || !r->path || (r->dead && !weapon)
                || (r->dead && r->pulverized
                    && (!(c->effects & Q2PX_WILDLIFE_EFFECT_VAPORIZE)
                        || r->vaporized)))
                continue;
            if (r->life.x < minx || r->life.x > maxx
                || r->life.y < miny || r->life.y > maxy
                || r->life.z < minz || r->life.z > maxz)
                continue;
            float half_length, body_radius;
            snake_dimensions_(r, s, cellw, &half_length, &body_radius);
            /* Contact follows the complete visible envelope: tube radius plus
             * the shader's bounded sub-radius muscular sway.  A shot through
             * the rendered flank must not miss the CPU route centreline. */
            float hit_radius = max(c->radius, 0.5f) + body_radius * 0.34f;
            float best = hit_radius * hit_radius;
            float best_cut = 0.5f;
            vec3_t best_point;
            bool found = false;
            for (int seg = 0; seg < Q2PX_SNAKE_PATH_POINTS - 1; seg++) {
                float seg_t;
                vec3_t point;
                float d2 = snake_segment_segment_dist2_(
                    r->path->current.point[seg], r->path->current.point[seg + 1],
                    hit_start, c->end, &seg_t, NULL, point);
                if (d2 > best)
                    continue;
                best = d2;
                best_cut = ((float)seg + seg_t)
                         / (float)(Q2PX_SNAKE_PATH_POINTS - 1);
                VectorCopy(point, best_point);
                found = true;
            }
            if (!found)
                continue;
            float hit_strength = c->strength;
            if (radial_damage) {
                /* Exact stock Quake II T_RadiusDamage falloff, scaled to the
                 * wildlife strength domain by 1/50:
                 * (damage - 0.5 * distance) / 50. */
                float distance = sqrtf(max(best, 0.0f));
                hit_strength -= 0.01f * distance;
                if (hit_strength <= 0.0f)
                    continue;
            }
            if (snake_kill_route_(r, best_cut, best_point, hit_strength,
                                  c->effects))
                affected++;
        }
    }
    s_contact_count = 0;
}

/* Feeding moves the head of the existing world-space body chain.  The shared
 * path solver then keeps every following segment at its physical spacing; no
 * render vertex is allowed to reach independently toward the prey. */
static void snake_feed_head_(const snake_route_t *r, float radius_wu,
                             float body_length, vec3_t feed_head)
{
    VectorSet(feed_head, r->life.x, r->life.y, r->life.z);
    if (!r->true_3d || r->feed_phase <= 0.0f || r->prey_key == 0.0f)
        return;
    float phase = snake_clamp_(r->feed_phase / SNAKE_FEED_DURATION, 0.0f, 1.0f);
    float reach = snake_smooth_(0.025f, 0.22f, phase)
                * (1.0f - snake_smooth_(0.72f, 0.985f, phase));
    vec3_t delta = { r->prey_world[0] - r->life.x,
                     r->prey_world[1] - r->life.y,
                     r->prey_world[2] - r->life.z };
    float distance = VectorLength(delta);
    if (distance < 1e-5f)
        return;
    VectorScale(delta, 1.0f / distance, delta);
    float standoff = min(max(radius_wu * 0.22f, r->prey_size * 0.10f),
                         distance * 0.22f);
    float physical_reach = min(max(distance - standoff, 0.0f),
                               body_length * 0.48f);
    VectorMA(feed_head, physical_reach * reach, delta, feed_head);
}

static bool snake_initialize_path_(snake_route_t *r,
                                   const q2px_surface_topology_t *topo,
                                   float body_length)
{
    if (!r || !topo)
        return false;
    if (r->path && fabsf(r->path->current.body_length - body_length) < 0.25f)
        return true;

    snake_forget_path_(r);
    q2px_snake_path_t candidate;
    /* A route cell can begin close to a stair or edge.  Try stable headings and
     * accept only a complete supported body.  This is a one-time spawn cost;
     * no camera/FOV/visibility input can select the result. */
    for (int turn = 0; turn < 8; turn++) {
        float heading = r->life.heading + (float)turn * (0.25f * M_PIf);
        Q2PX_SnakePath_Init(&candidate, r->life.x, r->life.y, r->life.z,
                            heading, body_length);
        snake_probe_context_t ctx = { topo, r->life.face };
        bool supported = true;
        for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            q2px_snake_support_t support;
            s_perf_path_probes++;
            if (!snake_topology_probe_(&ctx, candidate.point[i][0],
                                       candidate.point[i][1],
                                       candidate.point[i - 1][2],
                                       SNAKE_SUPPORT_STEP_UP,
                                       SNAKE_SUPPORT_STEP_DOWN,
                                       &support)) {
                supported = false;
                break;
            }
            candidate.point[i][2] = support.z;
        }
        if (!supported)
            continue;
        r->path = Z_Malloc(sizeof(*r->path));
        r->path->current = candidate;
        r->path->previous = candidate;
        r->life.heading = atan2f(sinf(heading), cosf(heading));
        r->previous_life = r->life;
        return true;
    }
    return false;
}

/* Spawn identities only on a real platform-sized support.  Stair treads are
 * valid transit surfaces after a Snake reaches them, but they are a poor home:
 * creating one route per narrow tread is what concentrated most of the whole
 * population on a staircase.  The connected coplanar group, not one arbitrary
 * BSP triangle, owns this decision so triangulated broad floors remain valid. */
static bool snake_spawn_is_broad_platform_(
    const q2px_surface_topology_t *topo, int group, int face, float cellw)
{
    if (!topo || group < 0 || group >= topo->num_groups
        || face < 0 || face >= topo->num_faces)
        return false;
    const q2px_topo_face_t *f = &topo->faces[face];
    if (f->normal[2] < 0.35f)
        return false;
    return snake_group_is_broad_spawn_(topo, group, cellw);
}

static bool snake_initialize_route_(snake_route_t *r,
                                    const q2px_surface_topology_t *topo,
                                    float cellw, float seed)
{
    float h0[4], h1[4];
    snake_hash4_((float)r->cell_x + 73.0f, (float)r->cell_y + 119.0f,
                 seed + 937.0f, h0);
    snake_hash4_((float)r->cell_x + 151.0f, (float)r->cell_y + 47.0f,
                 seed + 421.0f, h1);

    /* Deterministic attempts inside this identity cell.  A group AABB may have
     * holes, so initialization is exact face support, never AABB acceptance. */
    static const float offsets[9][2] = {
        { 0.00f, 0.00f }, { 0.23f, 0.00f }, { -0.23f, 0.00f },
        { 0.00f, 0.23f }, { 0.00f, -0.23f }, { 0.20f, 0.20f },
        { -0.20f, 0.20f }, { 0.20f, -0.20f }, { -0.20f, -0.20f }
    };
    float base_x = (r->cell_x + 0.18f + h1[0] * 0.64f) * cellw;
    float base_y = (r->cell_y + 0.18f + h1[1] * 0.64f) * cellw;
    vec3_t origin, normal;
    int face = -1;
    for (int i = 0; i < 9; i++) {
        float x = base_x + offsets[i][0] * cellw;
        float y = base_y + offsets[i][1] * cellw;
        if (!snake_group_support_(topo, r->group, x, y, origin, normal, &face))
            continue;
        if (!snake_spawn_is_broad_platform_(topo, r->group, face, cellw))
            continue;
        Q2PX_SnakeLife_Init(&r->life, origin[0], origin[1], origin[2],
                            h0[1] * 2.0f * M_PIf, r->identity);
        r->life.territory_radius = cellw * 0.78f;
        VectorCopy(normal, r->life.normal);
        r->life.face = face;
        r->previous_life = r->life;
        r->feed_cooldown = 0.35f + h1[2] * 1.45f;
        snake_clear_prey_(r);
        r->initialized = true;
        return true;
    }
    return false;
}

static uint32_t snake_mix32_(uint32_t h, uint32_t v)
{
    h ^= v + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
}

static uint32_t snake_fbits_(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t snake_occupancy_key_(const r_avfx_surface_materials_t *s)
{
    uint32_t h = 0x534e414bu;
    h = snake_mix32_(h, snake_fbits_(s->crawlers_density));
    h = snake_mix32_(h, snake_fbits_(s->crawlers_clustering));
    h = snake_mix32_(h, (uint32_t)s->crawlers_variant);
    h = snake_mix32_(h, (uint32_t)s->quality);
    h = snake_mix32_(h, (uint32_t)s->seed);
    return h ? h : 1u;
}

static bool snake_route_occupied_(const snake_route_t *r,
                                  const r_avfx_surface_materials_t *s,
                                  float seed)
{
    float h0[4];
    snake_hash4_((float)r->cell_x + 73.0f, (float)r->cell_y + 119.0f,
                 seed + 937.0f, h0);
    vec3_t origin = { r->life.x, r->life.y, r->life.z };
    vec3_t cp = { origin[0] * 0.9f + seed * 0.002f,
                  origin[1] * 0.9f + seed * 0.002f,
                  origin[2] * 0.9f + seed * 0.002f };
    float cf = snake_fbm3_(cp, r->life.normal, 320.0f, 2);
    float occ = snake_clamp_(s->crawlers_density
               * snake_mix_(1.0f, 0.35f + 1.65f * cf,
                            snake_clamp_(s->crawlers_clustering, 0.0f, 1.0f)),
                              0.0f, 1.0f)
              * (s->crawlers_variant >= 10 ? 0.72f : 0.16f)
              * Q2PX_SurfaceWildlifeDensityScale(s->quality);
    if (s->crawlers_variant == 0) {
        vec3_t zp = { origin[0] + seed * 0.004f,
                      origin[1] + seed * 0.004f,
                      origin[2] + seed * 0.004f };
        float zone = snake_fbm3_(zp, r->life.normal, 760.0f, 2);
        occ *= snake_smooth_(0.52f, 0.78f, zone);
    }
    return h0[0] <= occ;
}

static void snake_refresh_occupancy_(const r_avfx_surface_materials_t *s,
                                     const q2px_surface_topology_t *topo,
                                     float cellw)
{
    uint32_t key = snake_occupancy_key_(s);
    if (s_occupancy_key == key)
        return;
    float seed = (float)s->seed;
    int occupied = 0;
    for (int i = 0; i < s_num_routes; i++) {
        snake_route_t *r = &s_routes[i];
        bool was = r->occupied;
        if (!r->initialized || !r->path)
            snake_initialize_route_(r, topo, cellw, seed);
        r->occupied = r->initialized && snake_route_occupied_(r, s, seed);
        if (r->occupied) {
            occupied++;
            if (!was)
                r->previous_life = r->life;
        } else {
            snake_forget_path_(r);
            snake_clear_prey_(r);
        }
    }
    s_occupancy_key = key;
    s_occupied_routes = occupied;
}

static int snake_overlap_compare_(const void *lhs, const void *rhs)
{
    const snake_overlap_entry_t *a = (const snake_overlap_entry_t *)lhs;
    const snake_overlap_entry_t *b = (const snake_overlap_entry_t *)rhs;
    if (a->min_x < b->min_x) return -1;
    if (a->min_x > b->min_x) return 1;
    return a->route - b->route;
}

static bool snake_reserve_overlap_entries_(int need)
{
    if (need <= s_overlap_capacity)
        return true;
    int cap = s_overlap_capacity ? s_overlap_capacity : 256;
    while (cap < need && cap < SNAKE3D_MAX_ROUTES)
        cap *= 2;
    if (cap > SNAKE3D_MAX_ROUTES) cap = SNAKE3D_MAX_ROUTES;
    if (cap < need)
        return false;
    s_overlap_entries = Z_Realloc(s_overlap_entries,
                                  (size_t)cap * sizeof(*s_overlap_entries));
    s_overlap_capacity = cap;
    return true;
}

static float snake_overpass_at_(const snake_route_t *r, int segment, float t)
{
    return snake_mix_(r->overpass[segment], r->overpass[segment + 1], t);
}

static void snake_overpass_raise_(snake_route_t *r, int segment, float lift)
{
    if (!r || r->dead || lift <= 0.0f)
        return;
    r->overpass[segment] = max(r->overpass[segment], lift);
    r->overpass[segment + 1] = max(r->overpass[segment + 1], lift);
    if (segment > 0)
        r->overpass[segment - 1] = max(r->overpass[segment - 1], lift * 0.35f);
    if (segment + 2 < Q2PX_SNAKE_PATH_POINTS)
        r->overpass[segment + 2] = max(r->overpass[segment + 2], lift * 0.35f);
}

/* Stable world-space overpasses for dense populations.  This is a sweep over
 * route AABBs, not an all-pairs loop and never a camera-dependent LOD.  At a
 * real crossing the living/stably higher identity receives one broad local
 * lift, so bodies crawl over one another rather than interpenetrating or
 * turning into a pile of hoses. */
static void snake_resolve_overpasses_(const r_avfx_surface_materials_t *s,
                                     float cellw)
{
    int count = 0;
    if (!snake_reserve_overlap_entries_(max(s_occupied_routes, 1)))
        return;
    for (int i = 0; i < s_num_routes; i++) {
        snake_route_t *r = &s_routes[i];
        if (!r->occupied || !r->path)
            continue;
        memcpy(r->previous_overpass, r->overpass, sizeof(r->overpass));
        if (!r->dead)
            memset(r->overpass, 0, sizeof(r->overpass));

        float half_length, radius_wu;
        snake_dimensions_(r, s, cellw, &half_length, &radius_wu);
        (void)half_length;
        snake_overlap_entry_t *e = &s_overlap_entries[count++];
        e->route = i;
        e->radius = max(radius_wu * SNAKE_BODY_RADIUS, 0.75f);
        e->min_x = e->min_y = e->min_z = 1e30f;
        e->max_x = e->max_y = e->max_z = -1e30f;
        for (int p = 0; p < Q2PX_SNAKE_PATH_POINTS; p++) {
            float z = r->path->current.point[p][2] + r->overpass[p];
            e->min_x = min(e->min_x, r->path->current.point[p][0]);
            e->max_x = max(e->max_x, r->path->current.point[p][0]);
            e->min_y = min(e->min_y, r->path->current.point[p][1]);
            e->max_y = max(e->max_y, r->path->current.point[p][1]);
            e->min_z = min(e->min_z, z);
            e->max_z = max(e->max_z, z);
        }
    }
    if (count < 2)
        return;
    qsort(s_overlap_entries, (size_t)count, sizeof(*s_overlap_entries),
          snake_overlap_compare_);

    for (int ai = 0; ai < count; ai++) {
        snake_overlap_entry_t *ea = &s_overlap_entries[ai];
        snake_route_t *a = &s_routes[ea->route];
        for (int bi = ai + 1; bi < count; bi++) {
            snake_overlap_entry_t *eb = &s_overlap_entries[bi];
            float clearance = (ea->radius + eb->radius) * 1.08f;
            if (eb->min_x - clearance > ea->max_x)
                break;
            if (ea->max_y + clearance < eb->min_y
                || eb->max_y + clearance < ea->min_y
                || ea->max_z + clearance * 1.5f < eb->min_z
                || eb->max_z + clearance * 1.5f < ea->min_z)
                continue;
            snake_route_t *b = &s_routes[eb->route];
            if (a->dead && b->dead)
                continue;

            snake_route_t *top;
            snake_route_t *bottom;
            if (a->dead != b->dead) {
                top = a->dead ? b : a;
                bottom = a->dead ? a : b;
            } else if (a->true_3d != b->true_3d) {
                top = a->true_3d ? a : b;
                bottom = a->true_3d ? b : a;
            } else {
                top = a->identity > b->identity ? a : b;
                bottom = top == a ? b : a;
            }

            for (int sa = 0; sa < Q2PX_SNAKE_PATH_POINTS - 1; sa++) {
                for (int sb = 0; sb < Q2PX_SNAKE_PATH_POINTS - 1; sb++) {
                    vec3_t a0, a1, b0, b1, closest;
                    VectorCopy(a->path->current.point[sa], a0);
                    VectorCopy(a->path->current.point[sa + 1], a1);
                    VectorCopy(b->path->current.point[sb], b0);
                    VectorCopy(b->path->current.point[sb + 1], b1);
                    a0[2] = a1[2] = b0[2] = b1[2] = 0.0f;
                    float ta, tb;
                    float planar2 = snake_segment_segment_dist2_(
                        a0, a1, b0, b1, &ta, &tb, closest);
                    if (planar2 >= clearance * clearance)
                        continue;

                    int top_seg = top == a ? sa : sb;
                    int bottom_seg = top == a ? sb : sa;
                    float top_t = top == a ? ta : tb;
                    float bottom_t = top == a ? tb : ta;
                    float top_z = snake_mix_(
                        top->path->current.point[top_seg][2],
                        top->path->current.point[top_seg + 1][2], top_t)
                        + snake_overpass_at_(top, top_seg, top_t);
                    float bottom_z = snake_mix_(
                        bottom->path->current.point[bottom_seg][2],
                        bottom->path->current.point[bottom_seg + 1][2], bottom_t)
                        + snake_overpass_at_(bottom, bottom_seg, bottom_t);
                    if (fabsf(top_z - bottom_z) > clearance * 1.5f)
                        continue;
                    /* One Snake may pass over another, but intersections must
                     * never stack into a many-body vertical tower.  One local
                     * body diameter is sufficient for a readable overpass. */
                    float need = min(bottom_z + clearance - top_z, clearance);
                    snake_overpass_raise_(top, top_seg, need);
                }
            }
        }
    }

    /* A single shallow relaxation makes a local arch without lifting most of
     * a long body into the air (the old two-pass 4.5-radius stack produced the
     * folded-hose silhouettes seen in dense populations). */
    for (int i = 0; i < count; i++) {
        snake_route_t *r = &s_routes[s_overlap_entries[i].route];
        if (r->dead)
            continue;
        float limit = s_overlap_entries[i].radius * 2.20f;
        for (int p = 1; p < Q2PX_SNAKE_PATH_POINTS; p++)
            r->overpass[p] = max(r->overpass[p],
                                 r->overpass[p - 1] * 0.35f);
        for (int p = Q2PX_SNAKE_PATH_POINTS - 2; p >= 0; p--)
            r->overpass[p] = max(r->overpass[p],
                                 r->overpass[p + 1] * 0.35f);
        for (int p = 0; p < Q2PX_SNAKE_PATH_POINTS; p++)
            r->overpass[p] = snake_clamp_(r->overpass[p], 0.0f, limit);
    }
}

#define SNAKE_SIM_STEP 0.10f

static void snake_simulate_tick_(const r_avfx_surface_materials_t *s,
                                  const q2px_surface_topology_t *topo,
                                  float cellw)
{
    float seed = (float)s->seed;
    q2px_surface_quality_budget_t feeder_budget =
        Q2PX_SurfaceQualityBudget(s->quality);
    snake_process_contacts_(s, cellw);
    int predation_slots = 0;
    for (int i = 0; i < s_num_routes; i++)
        if (s_routes[i].occupied && !s_routes[i].dead && s_routes[i].true_3d
            && s_routes[i].prey_key != 0.0f)
            predation_slots++;
    for (int i = 0; i < s_num_routes; i++) {
        snake_route_t *r = &s_routes[i];
        if (!r->occupied)
            continue;
        memcpy(r->previous_overpass, r->overpass, sizeof(r->overpass));
        memset(r->overpass, 0, sizeof(r->overpass));
        if (r->dead) {
            unsigned now = Sys_Milliseconds();
            unsigned age = now - r->death_ms;
            if (age < SNAKE_CARCASS_LIFETIME_MS) {
                if (r->next_feeder_acquire_ms == UINT32_MAX) {
                    r->next_feeder_acquire_ms = r->death_ms
                        + feeder_budget.feeder_first_delay_ms
                        + r->identity
                          % (feeder_budget.feeder_cadence_span_ms + 1u);
                }
                int feeder_count = snake_existing_feeder_count_carcass_(i);
                if (!r->vaporized
                    && feeder_count < feeder_budget.feeder_per_carcass
                    && snake_existing_feeder_free_slot_(
                           feeder_budget.feeder_global) >= 0
                    && r->next_feeder_acquire_ms != 0
                    && (int)(now - r->next_feeder_acquire_ms) >= 0) {
                    /* One real route per cadence tick.  The route is sampled at
                     * this exact crawler phase, so an unselected animal keeps
                     * following its ordinary visible path until the instant it
                     * independently turns toward the carcass. */
                    int added = snake_acquire_existing_feeders_(
                        i, r, s, topo, 1, feeder_budget.feeder_global);
                    uint32_t cadence_seed = r->identity
                        ^ (uint32_t)(feeder_count + added + 1) * 0x9e3779b9u;
                    r->next_feeder_acquire_ms = now
                        + feeder_budget.feeder_cadence_min_ms
                        + cadence_seed
                          % (feeder_budget.feeder_cadence_span_ms + 1u);
                }
                if (!r->vaporized && s_live_events
                    && s->crawlers_audio_flies
                    && (int)(now - r->next_buzz_ms) >= 0) {
                    snake_event_push_(Q2PX_WILDLIFE_EVENT_FLY_BUZZ,
                                      r->death_origin, r->death_normal,
                                      r->identity,
                                      s->crawlers_audio_flies_volume);
                    r->next_buzz_ms = now + 2600u
                                    + ((r->identity >> 5) % 1701u);
                }
                continue;
            }
            /* Ten minutes of feeding have consumed the remains.  Re-seed the
             * same stable identity at a valid support; it never teleports while
             * the carcass is visible. */
            snake_existing_feeder_release_carcass_(i);
            r->dead = false;
            r->pulverized = false;
            r->vaporized = false;
            r->death_cut_count = 0;
            r->next_buzz_ms = 0;
            r->next_feeder_acquire_ms = 0;
            memset(r->death_cuts, 0, sizeof(r->death_cuts));
            r->tongue_was_open = false;
            snake_forget_path_(r);
            r->initialized = false;
            if (!snake_initialize_route_(r, topo, cellw, seed)) {
                r->occupied = false;
                continue;
            }
            r->occupied = snake_route_occupied_(r, s, seed);
            if (!r->occupied)
                continue;
        }
        r->previous_feed_phase = r->feed_phase;
        /* A pure-Snake variant has no analytic insects to eat, so the ordinary
         * prey capture is discarded here.  A COMBAT strike is not prey: it is
         * the authoritative bite lunge and it drives the same head path, so it
         * must survive this clear or the visible strike would never play in the
         * exact variant the feature targets. */
        if (s->crawlers_variant >= 10 && r->prey_key != 0.0f
            && !r->combat_strike) {
            snake_clear_prey_(r);
            predation_slots--;
        }
        if (r->feed_phase > 0.0f) {
            r->feed_phase += SNAKE_SIM_STEP;
            if (r->feed_phase >= SNAKE_FEED_DURATION) {
                r->feed_phase = 0.0f;
                r->feed_cooldown = SNAKE_FEED_REST_MIN
                    + (float)(r->identity & 255u) / 255.0f * SNAKE_FEED_REST_SPAN;
                if (r->combat_strike) {
                    /* One strike = one lunge and one recoil.  Clearing the flag
                     * and the prey slot together means a duplicate outcome can
                     * never re-enter the animation mid-way. */
                    r->combat_strike = false;
                    snake_clear_prey_(r);
                }
            }
        } else if (r->feed_cooldown > 0.0f) {
            r->feed_cooldown -= SNAKE_SIM_STEP;
            if (r->feed_cooldown <= 0.0f && r->prey_key != 0.0f) {
                snake_clear_prey_(r);
                predation_slots--;
            }
        }
        float h[4], pose_h[4], tongue_h[4];
        float half_length;
        float radius_wu;
        snake_hash4_((float)r->cell_x + 31.0f,
                     (float)r->cell_y + 211.0f, seed + 503.0f, h);
        snake_hash4_((float)r->cell_x + 151.0f,
                     (float)r->cell_y + 47.0f, seed + 421.0f, pose_h);
        snake_hash4_((float)r->cell_x + 73.0f,
                     (float)r->cell_y + 119.0f, seed + 937.0f, tongue_h);
        snake_dimensions_(r, s, cellw, &half_length, &radius_wu);
        float body_length = half_length * 1.92f;
        if (!snake_initialize_path_(r, topo, body_length))
            continue;
        r->previous_life = r->life;
        r->previous_pose_clock = r->pose_clock;
        /* Pose time is wall-clock simulation time.  Crawl Speed owns forward
         * travel only; dividing this clock by a small Speed skipped whole
         * seconds per tick and made the head jump up/down in one frame. */
        if (r->feed_phase <= 0.0f)
            r->pose_clock += SNAKE_SIM_STEP;
        bool tongue_open = snake_tongue_open_(r->pose_clock
                                               + tongue_h[1] * 23.0f);
        if (tongue_open && !r->tongue_was_open && s_live_events
            && s->crawlers_audio_hiss) {
            vec3_t mouth = {
                r->life.x + cosf(r->life.heading) * radius_wu * 0.20f
                          + r->life.normal[0] * radius_wu * 0.12f,
                r->life.y + sinf(r->life.heading) * radius_wu * 0.20f
                          + r->life.normal[1] * radius_wu * 0.12f,
                r->life.z + r->life.normal[2] * radius_wu * 0.12f
            };
            snake_event_push_(Q2PX_WILDLIFE_EVENT_HISS, mouth,
                              r->life.normal, r->identity,
                              s->crawlers_audio_hiss_volume);
        }
        r->tongue_was_open = tongue_open;
        r->path->previous = r->path->current;
        /* crawler_phase already integrates the public Speed value exactly once.
         * Distance per phase therefore stays constant here: real forward travel
         * is linear in Speed, just like the body/gait clock, with no squared
         * multiplier and no low-range crawl that reads as stationary writhing. */
        float world_speed = SNAKE_TRAVEL_MIN_PER_PHASE
                          + h[0] * SNAKE_TRAVEL_SPAN_PER_PHASE;
        float pose_move_phase;
        float raised_pose = r->true_3d
                          ? snake_raise_(r->pose_clock, pose_h[3], &pose_move_phase)
                          : 0.0f;
        (void)pose_move_phase;
        /* A raised Snake is watching, not sliding upright over the floor -
         * EXCEPT while it is actively hunting an authoritative combat target.
         * Freezing travel on every raise cycle is why a Snake given a monster
         * 241 wu away (measured median, his 19:30 base2 route) never arrived:
         * 455 bite-gate refusals against 8 bites.  The strike itself still
         * freezes travel, which is what a lunge physically is. */
        if (r->feed_phase > 0.0f
            || (raised_pose > 0.005f && !r->combat_target_active))
            world_speed = 0.0f;
        /* A hunting animal closes faster than it patrols.  Bounded multiplier on
         * the SAME motion model: the support probe and the solid-world clearance
         * callback below still decide whether the head may advance, so this can
         * neither teleport the animal nor take it through a wall. */
        if (r->combat_target_active)
            world_speed *= SNAKE_HUNT_SPEED_SCALE;
        /* Authoritative combat steering.  It is a bounded heading bias into the
         * ONE existing motion model; the support probe and the solid-world
         * clearance callback below still decide whether the head may advance,
         * so this can neither teleport the animal nor cross a wall. */
        if (r->combat_target_active) {
            r->life.pursue_x = r->combat_target[0];
            r->life.pursue_y = r->combat_target[1];
            r->life.pursue_weight = 1.0f;
        } else {
            r->life.pursue_weight = 0.0f;
        }
        snake_probe_context_t ctx = { topo, r->life.face };
        Q2PX_SnakeLife_Advance(&r->life, SNAKE_SIM_STEP, world_speed,
                               radius_wu, s->crawlers_route_wander,
                               snake_topology_probe_, snake_topology_clear_, &ctx);
        if (r->previous_life.state == Q2PX_SNAKE_TURN
         || r->life.state == Q2PX_SNAKE_TURN) {
            float turn = r->life.heading - r->previous_life.heading;
            while (turn > M_PIf) turn -= 2.0f * M_PIf;
            while (turn < -M_PIf) turn += 2.0f * M_PIf;
            Q2PX_SnakePath_Turn(&r->path->current,
                                r->life.x, r->life.y, r->life.z, turn);
        }
        vec3_t feed_head;
        snake_feed_head_(r, radius_wu, body_length, feed_head);
        Q2PX_SnakePath_Advance(&r->path->current,
                               feed_head[0], feed_head[1], feed_head[2],
                               body_length);
        snake_stabilize_body_path_(&r->path->current, radius_wu);
        /* The head support is not sufficient on stairs: every trailing sample
         * owns its own XY and must remain above the BSP support there.  Flat
         * paths return without probing in the common helper. */
        snake_probe_context_t body_ctx = { topo, r->life.face };
        int probes_before = s_perf_probes;
        Q2PX_SnakePath_ConstrainSupport(&r->path->current,
                                       SNAKE_SUPPORT_STEP_UP,
                                       SNAKE_SUPPORT_STEP_DOWN,
                                       snake_topology_probe_, &body_ctx);
        s_perf_support_probes += s_perf_probes - probes_before;
        if (!snake_path_length_safe_(&r->path->current)) {
            r->path->current = r->path->previous;
            r->life = r->previous_life;
            r->life.state = Q2PX_SNAKE_TURN;
            r->life.state_clock = 0.0f;
            r->life.state_duration = 1.20f + r->life.personality * 0.70f;
            r->life.peek = 0.0f;
        } else if (!snake_wall_clearance_(&r->path->current, radius_wu)) {
            /* Keep the last complete safe body.  Heading/state still advance,
             * allowing the head to finish a smooth turn away from the wall,
             * but no intermediate tail sample may cross the solid BSP. */
            r->path->current = r->path->previous;
            r->life.x = r->path->current.point[0][0];
            r->life.y = r->path->current.point[0][1];
            r->life.z = r->path->current.point[0][2];
            r->life.distance_travelled = r->previous_life.distance_travelled;
            VectorCopy(r->previous_life.normal, r->life.normal);
            r->life.face = r->previous_life.face;
        }
        if (s->crawlers_contact_lava && gl_static.world.cache) {
            float lava_depth = max(1.0f, radius_wu * 0.18f);
            vec3_t lava_probe = {
                r->life.x - r->life.normal[0] * lava_depth,
                r->life.y - r->life.normal[1] * lava_depth,
                r->life.z - r->life.normal[2] * lava_depth
            };
            if (CM_PointContents(lava_probe, gl_static.world.cache->nodes,
                                 glr.fd.extended) & CONTENTS_LAVA) {
                snake_contact_field_add_(lava_probe, radius_wu * 1.6f);
                snake_kill_route_(r, 0.50f, lava_probe, 1.25f,
                                  Q2PX_WILDLIFE_EFFECT_NONE);
                continue;
            }
        }
        if (r->true_3d && r->feed_phase <= 0.0f && r->prey_key == 0.0f
            && r->feed_cooldown <= 0.0f
            && raised_pose <= 0.005f && r->life.peek <= 0.005f
            && predation_slots < SNAKE_PREDATION_EVENTS) {
            snake_prey_t prey;
            float reach = min(fmaxf(radius_wu * SNAKE_HUNT_REACH_SCALE, 52.0f),
                              body_length * 0.80f);
            bool found = snake_find_wall_prey_(r, s, topo, half_length,
                                                radius_wu, &prey)
                      || snake_find_prey_(r, s, topo, reach, &prey);
            if (found) {
                VectorCopy(prey.world, r->prey_world);
                r->prey_key = prey.key;
                r->prey_profile = prey.profile;
                r->prey_size = prey.size;
                r->prey_radius = prey.radius;
                r->previous_feed_phase = 0.0f;
                r->feed_phase = 0.001f;
                predation_slots++;
                if (s->debug && topo
                    && s_diag_predation_generation != topo->generation) {
                    s_diag_predation_generation = topo->generation;
                    Com_Printf("AVFX Snake predation: capture=1 profile=%.0f "
                               "key=%.0f active=%d/%d\n",
                               prey.profile, prey.key, predation_slots,
                               SNAKE_PREDATION_EVENTS);
                }
                if (prey.wall && s->debug && topo
                    && s_diag_wall_predation_generation != topo->generation) {
                    s_diag_wall_predation_generation = topo->generation;
                    Com_Printf("AVFX Snake predation: wall=1 profile=%.0f "
                               "key=%.0f height=%.1f active=%d/%d\n",
                               prey.profile, prey.key,
                               prey.world[2] - r->life.z, predation_slots,
                               SNAKE_PREDATION_EVENTS);
                }
            } else {
                /* Search at a short fixed cadence, not per render frame. */
                r->feed_cooldown = SNAKE_HUNT_RETRY;
            }
        }
    }
    /* Dense Snakes may visually overlap, just as real animals can cross in a
     * crowd.  Never deform individual control points to fake an overpass: that
     * changes a continuous body into stacked strips and knots. */
}

static float snake_advance_lives_(const r_avfx_surface_materials_t *s,
                                  const q2px_surface_topology_t *topo,
                                  float cellw)
{
    unsigned t0 = Sys_Microseconds();
    s_perf_ticks = 0;
    s_perf_probes = 0;
    s_perf_path_probes = 0;
    s_perf_support_probes = 0;
    snake_refresh_occupancy_(s, topo, cellw);
    float target = s->crawler_phase;
    if (target < s_sim_previous_phase || target - s_sim_phase > 2.0f) {
        for (int i = 0; i < s_num_routes; i++) {
            snake_forget_path_(&s_routes[i]);
            s_routes[i].initialized = false;
            s_routes[i].occupied = false;
        }
        s_occupancy_key = 0;
        s_sim_previous_phase = s_sim_phase = target;
        snake_refresh_occupancy_(s, topo, cellw);
    }

    /* Keep one fixed simulation sample ahead of the render timeline.  Rendering
     * interpolates between the previous/current world states every frame, so
     * physics cost and animation smoothness are independent. */
    while (s_sim_phase <= target) {
        s_sim_previous_phase = s_sim_phase;
        snake_simulate_tick_(s, topo, cellw);
        s_sim_phase += SNAKE_SIM_STEP;
        s_perf_ticks++;
    }
    s_perf_occupied = s_occupied_routes;
    s_perf_sim_us = Sys_Microseconds() - t0;
    return snake_clamp_((target - s_sim_previous_phase) / SNAKE_SIM_STEP,
                        0.0f, 1.0f);
}

static bool snake_reserve_instances_(int need)
{
    if (need <= s_instance_capacity)
        return true;
    int cap = s_instance_capacity ? s_instance_capacity : SNAKE3D_INITIAL_INSTANCES;
    while (cap < need && cap < SNAKE3D_MAX_INSTANCES) cap *= 2;
    if (cap > SNAKE3D_MAX_INSTANCES) cap = SNAKE3D_MAX_INSTANCES;
    if (cap < need) return false;
    s_instances = Z_Realloc(s_instances, (size_t)cap * sizeof(*s_instances));
    s_instance_capacity = cap;
    return true;
}

static bool snake_reserve_flat_instances_(int need)
{
    if (need <= s_flat_instance_capacity)
        return true;
    int cap = s_flat_instance_capacity ? s_flat_instance_capacity
                                       : SNAKE3D_INITIAL_INSTANCES;
    while (cap < need && cap < SNAKE3D_MAX_INSTANCES) cap *= 2;
    if (cap > SNAKE3D_MAX_INSTANCES) cap = SNAKE3D_MAX_INSTANCES;
    if (cap < need) return false;
    s_flat_instances = Z_Realloc(s_flat_instances,
                                 (size_t)cap * sizeof(*s_flat_instances));
    s_flat_instance_capacity = cap;
    return true;
}

static bool snake_reserve_carcass_instances_(int need)
{
    if (need <= s_carcass_instance_capacity)
        return true;
    int cap = s_carcass_instance_capacity ? s_carcass_instance_capacity
                                          : SNAKE3D_INITIAL_INSTANCES;
    while (cap < need && cap < SNAKE3D_MAX_INSTANCES) cap *= 2;
    if (cap > SNAKE3D_MAX_INSTANCES) cap = SNAKE3D_MAX_INSTANCES;
    if (cap < need) return false;
    s_carcass_instances = Z_Realloc(s_carcass_instances,
                                    (size_t)cap * sizeof(*s_carcass_instances));
    s_carcass_instance_capacity = cap;
    return true;
}

static float snake_lerp_angle_(float a, float b, float t)
{
    float d = b - a;
    while (d > M_PIf) d -= 2.0f * M_PIf;
    while (d < -M_PIf) d += 2.0f * M_PIf;
    return a + d * t;
}

static int snake_build_instances_(const r_avfx_surface_materials_t *s)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    if (!topo || !s_routes_complete)
        return 0;
    unsigned build_t0 = Sys_Microseconds();
    int dimensional_count = 0;
    int flat_count = 0;
    s_carcass_instance_count = 0;
    s_surface_contact_count = 0;
    float scale = snake_scale_(max(s->crawlers_scale, 0.25f));
    float cellw = 80.0f * max(scale, 1.0f);
    float maxdist = max(s->distance, 512.0f);
    float maxdist2 = maxdist * maxdist;
    float seed = (float)s->seed;
    q2px_surface_quality_budget_t quality_budget =
        Q2PX_SurfaceQualityBudget(s->quality);

    float blend = snake_advance_lives_(s, topo, cellw);

    for (int ri = 0; ri < s_num_routes
         && dimensional_count + flat_count < SNAKE3D_MAX_INSTANCES; ri++) {
        const snake_route_t *r = &s_routes[ri];
        if (!r->occupied || !r->path)
            continue;
        float h0[4], h1[4];
        snake_hash4_((float)r->cell_x + 73.0f, (float)r->cell_y + 119.0f,
                     seed + 937.0f, h0);
        snake_hash4_((float)r->cell_x + 151.0f, (float)r->cell_y + 47.0f,
                     seed + 421.0f, h1);

        float half_length;
        float radius_wu;
        snake_dimensions_(r, s, cellw, &half_length, &radius_wu);
        bool dead = r->dead;
        float death_seconds = dead
            ? min((float)(Sys_Milliseconds() - r->death_ms) * 0.001f, 3600.0f)
            : 0.0f;
        float carcass_age = dead
            ? snake_clamp_((float)(Sys_Milliseconds() - r->death_ms)
                           / (float)SNAKE_CARCASS_LIFETIME_MS, 0.0f, 1.0f)
            : 0.0f;
        float move_phase;
        float pose_clock = snake_mix_(r->previous_pose_clock,
                                      r->pose_clock, blend);
        float raised = r->true_3d && !dead
                     ? snake_raise_(pose_clock, h1[3], &move_phase)
                     : 0.0f;
        (void)move_phase;
        float feed_phase = !dead && r->true_3d && r->prey_key != 0.0f
                         ? snake_mix_(r->previous_feed_phase, r->feed_phase, blend)
                           / SNAKE_FEED_DURATION
                         : 0.0f;
        if (feed_phase > 0.0001f)
            raised = 0.0f;                  /* the constrained path owns this pose */
        vec3_t origin = {
            snake_mix_(r->previous_life.x, r->life.x, blend),
            snake_mix_(r->previous_life.y, r->life.y, blend),
            snake_mix_(r->previous_life.z, r->life.z, blend)
        };
        if (feed_phase > 0.0001f)
            for (int axis = 0; axis < 3; axis++)
                origin[axis] = snake_mix_(r->path->previous.point[0][axis],
                                          r->path->current.point[0][axis], blend);
        float head_overpass = snake_mix_(r->previous_overpass[0],
                                         r->overpass[0], blend);
        origin[2] += head_overpass;
        vec3_t normal = {
            snake_mix_(r->previous_life.normal[0], r->life.normal[0], blend),
            snake_mix_(r->previous_life.normal[1], r->life.normal[1], blend),
            snake_mix_(r->previous_life.normal[2], r->life.normal[2], blend)
        };
        VectorNormalize(normal);
        float heading = snake_lerp_angle_(r->previous_life.heading,
                                          r->life.heading, blend);
        float travel = snake_mix_(r->previous_life.distance_travelled,
                                  r->life.distance_travelled, blend);
        /* One full muscular wave per physical body length.  This clock advances
         * only when the head really moves, so Speed scales forward travel and
         * undulation together and a stopped/peeking Snake does not writhe. */
        float travel_phase = travel / max(half_length * 2.0f, 1.0f) + h0[3];
        float edge_peek = snake_mix_(r->previous_life.peek, r->life.peek, blend);
        if (feed_phase > 0.0001f)
            edge_peek = 0.0f;

        float dx = origin[0] - glr.fd.vieworg[0];
        float dy = origin[1] - glr.fd.vieworg[1];
        float dz = origin[2] - glr.fd.vieworg[2];
        float dist2 = dx * dx + dy * dy + dz * dz;
        float cull_radius = half_length * (feed_phase > 0.0001f ? 2.15f : 1.35f);
        if (dist2 > maxdist2 || GL_CullSphere(origin, cull_radius) == CULL_OUT)
            continue;
        float fade = 1.0f - snake_smooth_(maxdist * 0.82f, maxdist, sqrtf(dist2));
        if (fade <= 0.002f)
            continue;
        /* Publish the same complete interpolated world path which will be
         * rendered.  Water and grass need every physical centreline point:
         * head/mid/tail cannot describe a curved body or its local sides.
         * Other AVFX systems therefore cannot invent a second Snake motion
         * model.  The bounded snapshot is deliberately produced after the
         * renderer visibility gate; persistent wake/recovery records absorb
         * a later view exit without camera-driven hard popping. */
        if (!dead
            && s_surface_contact_count
               < quality_budget.snake_surface_contacts) {
            r_avfx_snake_surface_contact_t *c =
                &s_surface_contacts[s_surface_contact_count++];
            memset(c, 0, sizeof(*c));
            for (int si = 0; si < R_AVFX_SNAKE_CONTACT_POINTS; si++) {
                int pi = si;
                for (int axis = 0; axis < 3; axis++) {
                    c->point[si][axis] = snake_mix_(
                        r->path->previous.point[pi][axis],
                        r->path->current.point[pi][axis], blend);
                    if (axis == 2)
                        c->point[si][axis] += snake_mix_(
                            r->previous_overpass[pi], r->overpass[pi], blend);
                }
            }
            VectorCopy(normal, c->normal);
            float vx = r->life.x - r->previous_life.x;
            float vy = r->life.y - r->previous_life.y;
            float vlen = sqrtf(vx * vx + vy * vy);
            if (vlen > 0.001f) {
                c->velocity_xy[0] = vx / vlen;
                c->velocity_xy[1] = vy / vlen;
            }
            c->speed = vlen / SNAKE_SIM_STEP;
            c->radius = max(radius_wu, 1.0f);
            c->identity = snake_identity_(r->cell_x, r->cell_y,
                                           r->group);
        }

        vec3_t forward = { cosf(heading), sinf(heading), 0.0f };
        /* Project world-XY route tangent into the resolved support plane. */
        forward[2] = -(normal[0] * forward[0] + normal[1] * forward[1])
                   / max(normal[2], 1e-6f);
        VectorNormalize(forward);
        if (feed_phase > 0.0001f) {
            vec3_t next = {
                snake_mix_(r->path->previous.point[1][0],
                           r->path->current.point[1][0], blend),
                snake_mix_(r->path->previous.point[1][1],
                           r->path->current.point[1][1], blend),
                snake_mix_(r->path->previous.point[1][2],
                           r->path->current.point[1][2], blend)
            };
            VectorSubtract(origin, next, forward);
            if (VectorNormalize(forward) < 1e-5f)
                VectorSet(forward, cosf(heading), sinf(heading), 0.0f);
            vec3_t side, path_up;
            CrossProduct(forward, normal, side);
            if (VectorNormalize(side) > 1e-5f) {
                CrossProduct(side, forward, path_up);
                VectorNormalize(path_up);
                if (DotProduct(path_up, normal) < 0.0f)
                    VectorNegate(path_up, path_up);
                VectorCopy(path_up, normal);
            }
        }

        float key = r->cell_x * 16127.0f + r->cell_y * 31337.0f;
        float col[4];
        snake_hash4_(key * 0.00041f, key * 0.00083f, seed + 71.0f, col);
        snake_instance_t *o;
        /* true_3d remains a stable 50/50 behaviour budget (raised poses and
         * hunting).  It must not turn the other half of one species into flat
         * ribbons: every visible Snake is closed, opaque volume geometry. */
        if (SNAKE_VISUAL_DIMENSIONAL > 0.5f || r->true_3d) {
            if (!snake_reserve_instances_(dimensional_count + 1))
                continue;
            o = &s_instances[dimensional_count++];
        } else {
            if (!snake_reserve_flat_instances_(flat_count + 1))
                continue;
            o = &s_flat_instances[flat_count++];
        }
        o->l0[0] = origin[0]; o->l0[1] = origin[1]; o->l0[2] = origin[2]; o->l0[3] = half_length;
        o->l1[0] = forward[0]; o->l1[1] = forward[1]; o->l1[2] = forward[2]; o->l1[3] = travel_phase;
        o->l2[0] = normal[0]; o->l2[1] = normal[1]; o->l2[2] = normal[2];
        o->l2[3] = dead && r->death_cut_count >= 6 ? r->death_cuts[5] : raised;
        o->l3[0] = pose_clock + h0[1] * 23.0f;
        o->l3[1] = col[0]; o->l3[2] = col[1]; o->l3[3] = col[2];
        o->l4[0] = col[3]; o->l4[1] = SNAKE_VISUAL_DIMENSIONAL;
        o->l4[2] = fade;
        o->l4[3] = dead && r->death_cut_count >= 5 ? r->death_cuts[4]
                                                    : edge_peek;
        o->l5[0] = radius_wu;
        o->l5[1] = snake_clamp_(s->crawlers_gait_motion, 0.0f, 1.0f);
        o->l5[2] = dead ? -(0.001f + death_seconds)
                        : snake_clamp_(feed_phase, 0.0f, 1.0f);
        o->l5[3] = dead && r->death_cut_count >= 1 ? r->death_cuts[0]
                        : (r->true_3d ? r->prey_profile : 0.0f);
        for (int pi = 0; pi < Q2PX_SNAKE_PATH_POINTS; pi++) {
            for (int axis = 0; axis < 3; axis++) {
                float world = snake_mix_(r->path->previous.point[pi][axis],
                                         r->path->current.point[pi][axis], blend);
                if (axis == 2)
                    world += snake_mix_(r->previous_overpass[pi],
                                        r->overpass[pi], blend);
                o->trail[pi][axis] = world - origin[axis];
            }
            o->trail[pi][3] = 0.0f;
        }
        if (r->true_3d && r->prey_key != 0.0f) {
            o->trail[0][3] = r->prey_world[0] - origin[0];
            o->trail[1][3] = r->prey_world[1] - origin[1];
            o->trail[2][3] = r->prey_world[2] - origin[2];
            o->trail[3][3] = r->prey_size;
        } else if (dead) {
            o->trail[0][3] = r->death_origin[0] - origin[0];
            o->trail[1][3] = r->death_origin[1] - origin[1];
            o->trail[2][3] = r->death_origin[2] - origin[2];
            o->trail[3][3] = 1.0f - carcass_age;
            o->trail[4][3] = r->death_cut_count >= 2 ? r->death_cuts[1] : 0.0f;
            o->trail[5][3] = r->death_cut_count >= 3 ? r->death_cuts[2] : 0.0f;
            o->trail[6][3] = r->death_cut_count >= 4 ? r->death_cuts[3] : 0.0f;
            o->trail[7][3] = r->pulverized ? -1.0f
                                            : (float)r->death_cut_count;
        }
        if (dead && !r->vaporized
            && snake_reserve_carcass_instances_(s_carcass_instance_count + 1))
            s_carcass_instances[s_carcass_instance_count++] = *o;
    }
    /* Keep opaque 3D identities first and translucent flat identities second.
     * They then share one upload and the same total triangle count, while each
     * half gets physically correct blending and packed-depth state. */
    int count = dimensional_count + flat_count;
    if (flat_count > 0 && snake_reserve_instances_(count))
        memcpy(s_instances + dimensional_count, s_flat_instances,
               (size_t)flat_count * sizeof(*s_flat_instances));
    else if (flat_count > 0)
        count = dimensional_count;
    s_dimensional_instances = dimensional_count;
    s_perf_build_us = Sys_Microseconds() - build_t0;
    return count;
}

/* ------------------------------------------------------------------------- */
/* a_mesh = kind, longitudinal/latitude parameter, ring angle, reserved. */
static const char snake_vs[] =
    "in vec4 a_mesh;\n"
    "in vec4 a_l0; in vec4 a_l1; in vec4 a_l2; in vec4 a_l3; in vec4 a_l4; in vec4 a_l5;\n"
    "in vec4 a_t0; in vec4 a_t1; in vec4 a_t2; in vec4 a_t3; in vec4 a_t4; in vec4 a_t5; in vec4 a_t6; in vec4 a_t7;\n"
    "uniform mat4 u_proj; uniform mat4 u_view; uniform vec4 u_params;\n"
    "out vec3 v_n; out vec2 v_loc; out vec4 v_hash;\n"
    "out float v_kind; out float v_fade; out float v_mouth; out float v_dimensional; out float v_feed; out float v_prey;\n"
    "out float v_dead; out float v_cut; out float v_bodyf;\n"
    "out vec4 v_cuts0; out vec2 v_cuts1; out float v_cut_count; out float v_pulverized;\n"
    "const float PI=3.141592653589793;const float SNAKE_FLY_COMPONENTS=7.0;\n"
    "const float SNAKE_BODY_SUPPORT_CLEARANCE=0.205;const float SNAKE_HEAD_SUPPORT_CLEARANCE=0.255;\n"
    "const float SNAKE_EYE_SIDE=0.170; const float SNAKE_EYE_FORWARD=0.105;\n"
    "const float SNAKE_KIND_HEAD_UPPER=1.0,SNAKE_KIND_HEAD_LOWER=1.1,SNAKE_KIND_MOUTH_CAVITY=1.2,SNAKE_KIND_FANG_LEFT=1.3,SNAKE_KIND_FANG_RIGHT=1.4;\n"
    "const float SNAKE_HEAD_RADIUS_X=0.31,SNAKE_HEAD_RADIUS_Y=0.36,SNAKE_HEAD_RADIUS_Z=0.16;\n"
    "float ss(float a,float b,float x){float t=clamp((x-a)/max(b-a,1e-6),0.0,1.0);return t*t*(3.0-2.0*t);}\n"
    "vec3 snakeTrailPoint(int i){if(i<=0)return a_t0.xyz;if(i==1)return a_t1.xyz;if(i==2)return a_t2.xyz;if(i==3)return a_t3.xyz;if(i==4)return a_t4.xyz;if(i==5)return a_t5.xyz;if(i==6)return a_t6.xyz;return a_t7.xyz;}\n"
    /* Bounded Catmull-Rom replaces the seven visibly hinged line segments.
     * The component clamp is deliberately generous enough to round a bend,
     * but cannot overshoot a stair pair into solid or open air. */
    "vec3 snakeSpline(float f){float q=clamp(f,0.0,1.0)*7.0;int i=min(int(floor(q)),6);float t=clamp(q-float(i),0.0,1.0);"
    " vec3 p0=snakeTrailPoint(max(i-1,0)),p1=snakeTrailPoint(i),p2=snakeTrailPoint(i+1),p3=snakeTrailPoint(min(i+2,7));"
    " float t2=t*t,t3=t2*t;vec3 curved=0.5*((2.0*p1)+(-p0+p2)*t+(2.0*p0-5.0*p1+4.0*p2-p3)*t2+(-p0+3.0*p1-3.0*p2+p3)*t3);"
    " vec3 span=abs(p2-p1)*0.18+vec3(0.025);return clamp(mix(mix(p1,p2,t),curved,0.72),min(p1,p2)-span,max(p1,p2)+span);}\n"
    "void main(){\n"
    " vec3 origin=a_l0.xyz; float half_length=a_l0.w, radius_wu=a_l5.x; vec3 fwd=normalize(a_l1.xyz);\n"
    " vec3 up=normalize(a_l2.xyz); vec3 side=normalize(cross(fwd,up));\n"
    " float travelPhase=a_l1.w, gaitAmount=a_l5.y, dimensional=a_l4.y, clock=a_l3.x;\n"
    " float dead=step(a_l5.z,-0.0001),deathAge=max(-a_l5.z-0.001,0.0),cut=a_l5.w;\n"
    " float cutCount=max(a_t7.w,0.0),pulverized=step(a_t7.w,-0.5); vec4 cuts0=vec4(cut,a_t4.w,a_t5.w,a_t6.w); vec2 cuts1=vec2(a_l4.w,a_l2.w);\n"
    " float raisePose=a_l2.w*dimensional*(1.0-dead); float settleDuration=5.0+5.0*a_l3.y; float deathMotion=dead*(1.0-pulverized)*(1.0-ss(settleDuration*0.58,settleDuration,deathAge));\n"
    " float feedPhase=max(a_l5.z,0.0)*dimensional, preyPid=a_l5.w, preySize=a_t3.w; vec3 preyWorld=origin+vec3(a_t0.w,a_t1.w,a_t2.w);\n"
    " vec3 carcassWorld=preyWorld; float meat=max(a_t3.w,0.0);\n"
    " float thick=mix(0.10,1.0,dimensional);\n"
    " float kind=a_mesh.x, pa=a_mesh.y, th=a_mesh.z; vec3 world=origin; vec3 wn=up;\n"
    " vec2 loc=vec2(0.0); float mouth=0.0,bodyFv=-1.0;\n"
    " float hissPhase=fract(clock*0.18+0.17); float flick=ss(0.520,0.535,hissPhase)*(1.0-ss(0.575,0.600,hissPhase)); float mouthOpen=flick*(1.0-dead);\n"
    " float headAngle=raisePose*acos(0.22);\n"
    " vec3 headF=normalize(fwd*cos(headAngle)+up*sin(headAngle));\n"
    " vec3 headU=normalize(up*cos(headAngle)-fwd*sin(headAngle));\n"
    " float hx=0.0;\n"
    /* The raised front is an inextensible circular arc.  Integrating its unit
     * tangent gives displacement while preserving the original 0.88*half_length
     * exactly; rotating positions independently made quake751's rubber neck. */
    " float raiseArcLength=0.88*half_length;\n"
    " float headArcForward=headAngle>1e-5?raiseArcLength*sin(headAngle)/headAngle:raiseArcLength;\n"
    " float headArcUp=headAngle>1e-5?raiseArcLength*(1.0-cos(headAngle))/headAngle:0.0;\n"
    " float hy=(-raiseArcLength+headArcForward)/max(half_length,1e-5); float hz=headArcUp/max(half_length,1e-5);\n"
    " vec3 hc=origin+fwd*(hy*half_length)+up*(hz*half_length+SNAKE_HEAD_SUPPORT_CLEARANCE*radius_wu);\n"
    " hc+=side*sin(deathAge*7.1+a_l3.z*6.2831)*deathMotion*0.055*radius_wu;\n"
    " if(kind<0.5){\n"
    "  float f=pa,flatY=-1.92*f;bodyFv=f;\n"
    "  float distanceFromHead=-flatY*half_length;float frontActive=1.0-step(raiseArcLength+0.0001,distanceFromHead);\n"
    "  float arcQ=clamp(raiseArcLength-distanceFromHead,0.0,raiseArcLength),arcFraction=arcQ/max(raiseArcLength,1e-5);\n"
    "  float snakeArcForward=headAngle>1e-5?raiseArcLength*sin(headAngle * arcFraction) / headAngle:arcQ;\n"
    "  float snakeArcUp=headAngle>1e-5?raiseArcLength*(1.0-cos(headAngle * arcFraction)) / headAngle:0.0;\n"
    "  float desiredForward=-raiseArcLength+snakeArcForward,baseForward=flatY*half_length;\n"
    "  float arcForwardDelta=(desiredForward-baseForward)*frontActive,arcUp=snakeArcUp*frontActive;\n"
    "  float raised=raisePose*frontActive,raise_angle=headAngle*arcFraction*frontActive;\n"
    "  vec3 pb=origin+snakeSpline(f),ta=snakeSpline(max(f-0.035714,0.0)),tb=snakeSpline(min(f+0.035714,1.0));\n"
    "  vec3 pd=ta-tb; float plen=length(pd); vec3 pathF=plen>1e-5?pd/plen:fwd;\n"
    "  vec3 pathIn=normalize(pb-(origin+ta)+vec3(1e-6)); vec3 pathOut=normalize((origin+tb)-pb+vec3(1e-6));\n"
    "  float curveKeep=ss(-0.15,0.55,dot(pathIn,pathOut));\n"
    "  vec3 pathSide=cross(pathF,up);if(length(pathSide)<0.08)pathSide=side;else pathSide=normalize(pathSide);float frameSign=dot(pathSide,side)<0.0?-1.0:1.0;pathSide*=frameSign;\n"
    "  vec3 pathUp=normalize(cross(pathSide,pathF));if(dot(pathUp,up)<0.0)pathUp=-pathUp;\n"
    "  float headFrame=1.0-ss(0.0,0.24,f); vec3 bodyF=normalize(mix(pathF,fwd,headFrame));\n"
    "  vec3 frameUp=normalize(mix(pathUp,up,headFrame)); vec3 bodySide=normalize(cross(bodyF,frameUp)); vec3 bodyUp=normalize(cross(bodySide,bodyF));\n"
    "  float env=ss(0.0,0.12,f)*(1.0-ss(0.88,1.0,f));\n"
    /* The CPU hit chain and GPU centreline must describe the same animal.
     * A sub-radius muscular sway is visible but cannot fold a long Snake away
     * from its physical contact path. */
    "  float swayAmp=min(0.055*half_length,0.70*0.19*radius_wu);float lateral=sin(2.0*PI*(1.05*f-travelPhase))*swayAmp*env*gaitAmount*mix(1.0,0.35,raised)*mix(0.35,1.0,curveKeep);\n"
    "  lateral+=sin(deathAge*(6.2+1.3*a_l3.z)+f*11.0)*deathMotion*0.075*radius_wu*env;\n"
    "  float cx=lateral/max(radius_wu,1e-5),snakeTailCap=1.0-ss(0.84,1.0,f),rad=0.19*snakeTailCap; vec3 ru=normalize(bodyUp*cos(raise_angle)-bodyF*sin(raise_angle));\n"
    "  vec3 c=pb+bodySide*lateral+bodyF*arcForwardDelta+bodyUp*(arcUp+SNAKE_BODY_SUPPORT_CLEARANCE*radius_wu);\n"
    "  if(dead>0.5){float piece=step(cuts0.x,f);if(cutCount>1.5)piece+=step(cuts0.y,f);if(cutCount>2.5)piece+=step(cuts0.z,f);if(cutCount>3.5)piece+=step(cuts0.w,f);if(cutCount>4.5)piece+=step(cuts1.x,f);if(cutCount>5.5)piece+=step(cuts1.y,f);c+=bodySide*(piece-0.5*cutCount)*0.24*radius_wu;}\n"
    "  world=c+(bodySide*cos(th)+ru*(sin(th)*thick))*(rad*radius_wu); wn=normalize(bodySide*cos(th)+ru*(sin(th)/max(thick,0.08)));\n"
    /* Texture follows undeformed physical arc length.  A raised pose rotates
     * the tube but can never stretch scales into a plastic smear. */
    "  loc=vec2(cx+cos(th)*rad,flatY+0.96);\n"
    " }else if(kind<SNAKE_KIND_HEAD_UPPER+0.05){\n"
    /* Separate broad upper and lower shells replace the old almost spherical
     * head.  Signed-power coordinates create the flattened wedge silhouette
     * of the references; the front-biased hinge opens only during a hiss. */
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th),rawX=cl*ct,rawY=cl*st;\n"
    "  float boxX=sign(rawX)*pow(abs(rawX),0.72),boxY=sign(rawY)*pow(abs(rawY),0.80);\n"
    "  float snoutWidth=1.0-0.19*ss(0.18,0.96,boxY),jawFront=ss(-0.42,0.92,boxY),upperJaw=mouthOpen*jawFront;\n"
    "  vec3 off=side*(SNAKE_HEAD_RADIUS_X*boxX*snoutWidth)+headF*(SNAKE_HEAD_RADIUS_Y*boxY)+headU*(SNAKE_HEAD_RADIUS_Z*sl*thick+0.115*upperJaw);\n"
    "  world=hc+off*radius_wu;wn=normalize(side*(boxX/SNAKE_HEAD_RADIUS_X)+headF*(boxY/SNAKE_HEAD_RADIUS_Y)+headU*(sl/SNAKE_HEAD_RADIUS_Z));\n"
    "  loc=vec2(hx+SNAKE_HEAD_RADIUS_X*boxX,hy+0.96+SNAKE_HEAD_RADIUS_Y*boxY);\n"
    " }else if(kind<SNAKE_KIND_HEAD_LOWER+0.05){\n"
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th),rawX=cl*ct,rawY=cl*st;\n"
    "  float boxX=sign(rawX)*pow(abs(rawX),0.72),boxY=sign(rawY)*pow(abs(rawY),0.80);\n"
    "  float snoutWidth=1.0-0.19*ss(0.18,0.96,boxY),jawFront=ss(-0.42,0.92,boxY),lowerJaw=mouthOpen*jawFront;\n"
    "  vec3 off=side*(SNAKE_HEAD_RADIUS_X*boxX*snoutWidth)+headF*(SNAKE_HEAD_RADIUS_Y*boxY-0.025*lowerJaw)+headU*(SNAKE_HEAD_RADIUS_Z*sl*thick-0.145*lowerJaw);\n"
    "  world=hc+off*radius_wu;wn=normalize(side*(boxX/SNAKE_HEAD_RADIUS_X)+headF*(boxY/SNAKE_HEAD_RADIUS_Y)+headU*(sl/SNAKE_HEAD_RADIUS_Z));\n"
    "  loc=vec2(hx+SNAKE_HEAD_RADIUS_X*boxX,hy+0.96+SNAKE_HEAD_RADIUS_Y*boxY);\n"
    " }else if(kind<SNAKE_KIND_MOUTH_CAVITY+0.05){\n"
    /* Dark pink volume behind the separated lips.  It is absent, rather than
     * merely transparent, while the mouth is closed. */
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th);\n"
    "  vec3 cavityC=hc+headF*(0.155*radius_wu)-headU*(0.018*radius_wu);\n"
    "  world=cavityC+side*(cl*ct*0.205*radius_wu)+headF*(cl*st*0.175*radius_wu)+headU*(sl*0.115*mouthOpen*radius_wu);\n"
    "  wn=normalize(side*(cl*ct/0.205)+headF*(cl*st/0.175)+headU*(sl/max(0.115*mouthOpen,0.015)));loc=vec2(cl*ct,cl*st);mouth=1.0;if(mouthOpen<0.015)world=origin;\n"
    " }else if(kind<1.5){\n"
    /* Paired upper fangs grow from the opened upper jaw and point down into
     * the cavity.  pa is root-to-tip, so radius closes continuously at tip. */
    "  float fangSide=kind<SNAKE_KIND_FANG_LEFT+0.05?-1.0:1.0,fangLen=0.235*radius_wu;float rr=(1.0-pa)*0.027*radius_wu;\n"
    "  vec3 fangRoot=hc+side*(fangSide*0.118*radius_wu)+headF*(0.245*radius_wu)+headU*((0.045+0.105*mouthOpen)*radius_wu);\n"
    "  vec3 fangDir=normalize(headF*0.16-headU);vec3 fangC=fangRoot+fangDir*(fangLen*pa);vec3 fangU=normalize(cross(side,fangDir));\n"
    "  world=fangC+(side*cos(th)+fangU*sin(th))*rr;wn=normalize(side*cos(th)+fangU*sin(th));loc=vec2(fangSide,pa);if(mouthOpen<0.12)world=origin;\n"
    " }else if(kind>8.5){\n"
    "  float raw=kind-9.0,fi=floor(raw/SNAKE_FLY_COMPONENTS),part=raw-fi*SNAKE_FLY_COMPONENTS;\n"
    "  float flyFirstDelay=10.0,flySecondWaveDelay=20.0,flyArrivalWindow=40.0;\n"
    "  float flyCount=max(u_params.w,1.0);float flyWaveT=clamp((fi-2.0)/max(flyCount-3.0,1.0),0.0,1.0);\n"
    "  float delay=fi<2.0?flyFirstDelay+fi*2.0:flySecondWaveDelay+flyArrivalWindow*sqrt(flyWaveT);\n"
    /* `active` is a RESERVED WORD in GLSL ES 3.00, so this shader never
     * compiled on the EGL/ANGLE backend: "0:97: 'active' : Illegal use of
     * reserved word".  Renamed only — same expression, same value, so the
     * desktop WGL result is bit-identical. */
    "  float activation=ss(delay,delay+0.90,deathAge),flyAge=max(deathAge-delay,0.0);\n"
    "  float flyLandCycle=fract(flyAge*(0.050+0.004*mod(fi,4.0))+fi*0.173),land=ss(0.27,0.40,flyLandCycle)*(1.0-ss(0.72,0.86,flyLandCycle));\n"
    "  float flyCrawl=0.5+0.5*sin(flyAge*0.72+fi*1.37),flightAng=fi*2.39996+flyAge*(0.72+0.05*mod(fi,3.0)),crawlAng=fi*2.39996+(flyCrawl-0.5)*0.70;\n"
    "  float ang=mix(flightAng,crawlAng,land),orbit=(1.05+0.16*mod(fi,3.0))*radius_wu;\n"
    "  vec3 flightC=carcassWorld+side*cos(flightAng)*orbit+fwd*sin(flightAng)*orbit+up*(0.42+0.10*mod(fi,3.0))*radius_wu;\n"
    "  vec3 crawlC=carcassWorld+side*cos(crawlAng)*(0.10*radius_wu)+fwd*sin(crawlAng)*(0.13*radius_wu)+up*(0.045*radius_wu);vec3 flyC=mix(flightC,crawlC,land);\n"
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th),br=(0.014+0.0014*mod(fi,3.0))*radius_wu;\n"
    "  vec3 flyF=normalize(-side*sin(ang)+fwd*cos(ang)),flySide=normalize(cross(flyF,up));if(dot(flySide,side)<0.0)flySide=-flySide;\n"
    "  float flyHead=1.0-step(0.5,part),flyThorax=step(0.5,part)*(1.0-step(1.5,part)),flyAbdomen=step(1.5,part)*(1.0-step(2.5,part));\n"
    "  float flyWing=step(2.5,part)*(1.0-step(4.5,part)),flyLeg=step(4.5,part);\n"
    "  if(flyHead>0.5){vec3 cc=flyC+flyF*(0.92*br);world=cc+flySide*(cl*ct*br*0.52)+flyF*(cl*st*br*0.58)+up*(sl*br*0.55);wn=normalize(flySide*(cl*ct/0.52)+flyF*(cl*st/0.58)+up*(sl/0.55));}\n"
    "  else if(flyThorax>0.5){world=flyC+flySide*(cl*ct*br*0.62)+flyF*(cl*st*br*0.72)+up*(sl*br*0.64);wn=normalize(flySide*(cl*ct/0.62)+flyF*(cl*st/0.72)+up*(sl/0.64));}\n"
    "  else if(flyAbdomen>0.5){vec3 cc=flyC-flyF*(0.92*br);world=cc+flySide*(cl*ct*br*0.54)+flyF*(cl*st*br*1.05)+up*(sl*br*0.50);wn=normalize(flySide*(cl*ct/0.54)+flyF*(cl*st/1.05)+up*(sl/0.50));}\n"
    "  else if(flyWing>0.5){float sg=part<3.5?-1.0:1.0,flap=sin(deathAge*42.0+fi*2.1)*mix(0.68,0.08,land);vec3 wingAxis=normalize(flySide*cos(flap)+up*(sg*sin(flap)));vec3 wingC=flyC+flySide*(sg*br*0.58)-flyF*(br*0.20)+up*(br*0.22);world=wingC+wingAxis*(cl*ct*br*1.25)+flyF*(cl*st*br*1.65)+up*(sl*br*0.075);wn=normalize(wingAxis*(cl*ct/1.25)+flyF*(cl*st/1.65)+up*(sl/0.075));}\n"
    "  else{float sg=part<5.5?-1.0:1.0;vec3 p0=flyC+flySide*(sg*0.38*br)-flyF*(0.12*br)-up*(0.18*br),p1=flyC+flySide*(sg*1.35*br)-flyF*(0.48*br)-up*(0.78*br);vec3 ld=normalize(p1-p0),ls=normalize(cross(ld,up));if(length(ls)<0.1)ls=flySide;vec3 lu=normalize(cross(ls,ld));world=mix(p0,p1,pa)+(ls*cos(th)+lu*sin(th))*(0.09*br);wn=normalize(ls*cos(th)+lu*sin(th));}\n"
    "  loc=vec2(part,cl*st); mouth=meat*activation; if(mouth<0.002)world=origin;\n"
    " }else if(kind>7.5){\n"
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th),mr=0.30*radius_wu*sqrt(max(meat,0.0));\n"
    "  world=carcassWorld+side*(cl*ct*mr)+fwd*(cl*st*mr*1.35)+up*(sl*mr*0.48+0.035*radius_wu);\n"
    "  wn=normalize(side*(cl*ct)+fwd*(cl*st/1.35)+up*(sl/0.48)); loc=vec2(cl*ct,cl*st); mouth=meat; if(meat<0.002)world=origin;\n"
    " }else if(kind>5.5){\n"
    /* Paired eyes are their own tiny ellipsoids.  Their centres and axes are
     * built from the exact head frame, so a raised, feeding or edge-peeking
     * Snake cannot leave an eye behind.  Planar identities use a shallow
     * normal-axis section while true-3D identities retain lateral volume. */
    "  float sg=kind<6.5?-1.0:1.0,lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th);\n"
    "  float eyeSide=mix(0.125,SNAKE_EYE_SIDE,dimensional),eyeUp=mix(0.030,0.090,dimensional);\n"
    "  float eyeDepth=mix(0.014,0.050,dimensional);\n"
    "  vec3 eyeC=hc+side*(sg*SNAKE_EYE_SIDE*radius_wu);\n"
    "  eyeC+=side*(sg*(eyeSide-SNAKE_EYE_SIDE)*radius_wu)+headF*(SNAKE_EYE_FORWARD*radius_wu)+headU*(eyeUp*radius_wu);\n"
    "  world=eyeC+side*(cl*ct*0.048*radius_wu)+headF*(cl*st*0.060*radius_wu)+headU*(sl*eyeDepth*radius_wu);\n"
    "  wn=normalize(side*(cl*ct/0.048)+headF*(cl*st/0.060)+headU*(sl/max(eyeDepth,0.014)));\n"
    "  loc=vec2(cl*st,sl);\n"
    " }else if(kind>4.5){\n"
    "  float feedGrab=ss(0.28,0.74,feedPhase); float feedVisible=ss(0.18,0.26,feedPhase)*(1.0-ss(0.82,1.0,feedPhase));\n"
    "  float shrink=1.0-ss(0.68,0.98,feedPhase); vec3 mouthC=hc+headF*(0.18*radius_wu)-headU*(0.035*radius_wu);\n"
    "  vec3 preyC=mix(preyWorld,mouthC,feedGrab)+side*(sin(clock*13.0)*0.08*preySize*(1.0-feedGrab));\n"
    "  float lat=pa,cl=cos(lat),sl=sin(lat),ct=cos(th),st=sin(th),pr=max(0.08,0.18*preySize*shrink);\n"
    "  world=preyC+side*(cl*ct*pr)+headF*(cl*st*pr*1.45)+headU*(sl*pr*0.82);\n"
    "  wn=normalize(side*(cl*ct)+headF*(cl*st/1.45)+headU*(sl/0.82)); loc=vec2(cl*ct,cl*st);\n"
    "  if(feedVisible<0.002)world=origin; mouth=feedVisible;\n"
    " }else{\n"
    "  float ext=0.42*flick*radius_wu; vec3 base=hc+headF*(0.205*radius_wu)-headU*(0.055*radius_wu);\n"
    "  vec3 p0=base,p1=base+headF*(ext*0.90); float rr=0.018*radius_wu;\n"
    "  if(kind>2.5){float sg=kind<3.5?-1.0:1.0;p0=p1;p1=p0+headF*(ext*0.10)+side*(sg*0.040*radius_wu);rr=0.014*radius_wu;}\n"
    "  vec3 td=normalize(p1-p0+headF*1e-6); vec3 tu=normalize(cross(side,td));\n"
    "  vec3 cc=mix(p0,p1,pa); world=cc+(side*cos(th)+tu*sin(th))*rr; wn=normalize(side*cos(th)+tu*sin(th));\n"
    "  loc=vec2(0.0,hy+0.96+0.205+pa*0.42*flick); if(flick<0.002||dead>0.5) world=origin;\n"
    " }\n"
    " gl_Position=u_proj*(u_view*vec4(world,1.0)); v_n=vec3(dot(wn,side),dot(wn,fwd),dot(wn,up)); v_loc=loc;\n"
    " v_hash=vec4(a_l3.yzw,a_l4.x); v_kind=kind; v_fade=a_l4.z; v_mouth=mouth; v_dimensional=dimensional; v_feed=((kind>4.5&&kind<5.5)||kind>7.5)?mouth:1.0; v_prey=preyPid;\n"
    " v_dead=dead; v_cut=cut; v_bodyf=bodyFv; v_cuts0=cuts0; v_cuts1=cuts1; v_cut_count=cutCount; v_pulverized=pulverized;\n"
    "}\n";

static const char snake_fs[] =
    "in vec3 v_n; in vec2 v_loc; in vec4 v_hash; in float v_kind; in float v_fade; in float v_mouth; in float v_dimensional; in float v_feed; in float v_prey;\n"
    "in float v_dead; in float v_cut; in float v_bodyf;\n"
    "in vec4 v_cuts0; in vec2 v_cuts1; in float v_cut_count; in float v_pulverized;\n"
    "uniform vec4 u_tint; uniform vec4 u_params; uniform vec4 u_fog; uniform float u_fog_on;\n"
    "uniform sampler2DArray u_material_albedo; uniform sampler2DArray u_material_normal; uniform vec4 u_material;\n"
    "layout(location=0) out vec4 o_color;\n"
    "layout(location=2) out vec4 o_packed_depth;\n"
    "float ss(float a,float b,float x){float t=clamp((x-a)/max(b-a,1e-6),0.0,1.0);return t*t*(3.0-2.0*t);}\n"
    "vec3 preyCol(float p){vec3 c=vec3(0.055,0.032,0.020);if(p>1.5&&p<2.5)c=vec3(0.045,0.040,0.034);else if(p>2.5&&p<3.5)c=vec3(0.048,0.042,0.033);else if(p>3.5&&p<4.5)c=vec3(0.085,0.048,0.022);else if(p>4.5&&p<5.5)c=vec3(0.062,0.054,0.038);else if(p>5.5&&p<6.5)c=vec3(0.058,0.044,0.028);else if(p>6.5&&p<7.5)c=vec3(0.072,0.080,0.038);else if(p>7.5)c=vec3(0.105,0.082,0.048);return c;}\n"
    "void main(){\n"
    " vec2 loc=v_loc; vec3 col;\n"
    " if(v_dead>0.5&&v_pulverized>0.5&&v_kind<7.5)discard;\n"
    " if(v_dead>0.5&&v_kind<0.5){float gap=abs(v_bodyf-v_cuts0.x);if(v_cut_count>1.5)gap=min(gap,abs(v_bodyf-v_cuts0.y));if(v_cut_count>2.5)gap=min(gap,abs(v_bodyf-v_cuts0.z));if(v_cut_count>3.5)gap=min(gap,abs(v_bodyf-v_cuts0.w));if(v_cut_count>4.5)gap=min(gap,abs(v_bodyf-v_cuts1.x));if(v_cut_count>5.5)gap=min(gap,abs(v_bodyf-v_cuts1.y));if(gap<0.030)discard;}\n"
    " if(v_kind>8.5){if(v_feed<0.002)discard;float part=v_loc.x,wing=step(2.5,part)*(1.0-step(4.5,part)),leg=step(4.5,part);vec3 body=mix(vec3(0.040,0.026,0.016),vec3(0.115,0.060,0.022),v_hash.z)*(0.72+0.38*max(v_n.z,0.0));if(part<0.5)body+=vec3(0.12,0.018,0.010)*(0.35+0.65*abs(v_loc.y));vec3 glass=vec3(0.48,0.55,0.52)*(0.68+0.32*max(v_n.z,0.0));col=mix(body,glass,wing);col=mix(col,vec3(0.018,0.012,0.008),leg);}\n"
    " else if(v_kind>7.5){if(v_feed<0.002)discard;float wet=0.55+0.45*max(v_n.z,0.0);col=vec3(0.30,0.012,0.009)*wet;}\n"
    " else if(v_kind>5.5){\n"
    /* Real snakes do not have moving eyelids: the transparent spectacle stays
     * open.  A glossy iris and narrow vertical pupil supply life without a
     * biologically false cartoon blink. */
    "  vec3 iris=mix(vec3(0.34,0.43,0.055),vec3(0.72,0.49,0.075),v_hash.y);\n"
    "  float pupil=1.0-ss(0.055,0.16,abs(v_loc.x)); pupil*=1.0-ss(0.58,0.88,abs(v_loc.y));\n"
    "  float rim=ss(0.58,0.96,length(v_loc)); col=iris*(0.92-0.24*rim);\n"
    "  col=mix(col,vec3(0.006,0.008,0.004),pupil);\n"
    "  float glint=1.0-ss(0.055,0.16,length(v_loc-vec2(-0.28,0.31))); col+=vec3(0.70)*glint;\n"
    " }else if(v_kind>4.5){if(v_feed<0.002)discard;col=preyCol(v_prey)*(0.70+0.30*max(v_n.z,0.0));}\n"
    " else if(v_kind>1.25&&v_kind<1.5){col=vec3(0.88,0.82,0.63)*(0.82+0.18*max(v_n.z,0.0));}\n"
    " else if(v_kind>1.15&&v_kind<1.25){col=vec3(0.19,0.018,0.026)*(0.72+0.28*max(v_n.z,0.0));}\n"
    " else if(v_kind>1.5){col=vec3(0.48,0.018,0.026);}\n"
    " else{vec3 base=vec3(0.075, 0.092, 0.040); float pal=floor(v_hash.x*4.0);\n"
    "  vec3 cv=vec3(0.070,0.105,0.038); if(pal>0.5&&pal<1.5)cv=vec3(0.135,0.072,0.032);\n"
    "  else if(pal>1.5&&pal<2.5)cv=vec3(0.040,0.045,0.038); else if(pal>2.5)cv=vec3(0.155,0.125,0.067);\n"
    "  col=mix(base,cv,u_params.y)*u_tint.rgb;\n"
    "  float sr=(loc.y+1.0) * 11.0,row=floor(sr),sx=loc.x * 8.0+0.5*mod(row,2.0);\n"
    "  vec2 sq=vec2(fract(sx)-0.5,(fract(sr)-0.5)*0.76+0.16);\n"
    "  float scales=1.0-smoothstep(0.035,0.13,abs(length(sq)-0.42));\n"
    "  float bands=0.5+0.5*sin(loc.y * 31.0+v_hash.y*12.0);\n"
    "  float blotch=0.5+0.5*sin(loc.y * 13.0+loc.x*21.0+v_hash.z*19.0);\n"
    "  float pattern=mix(bands,blotch,step(0.5,v_hash.w));\n"
    "  col*=mix(1.0,0.78+0.38*pattern,u_params.y); col*=0.86+0.25*scales;\n"
    "  vec2 auv=(vec2(0.5,floor(v_hash.x*4.0)+0.5))*0.25+clamp(loc,vec2(-1.0),vec2(1.0))*0.09375;\n"
    "  vec2 gdx=dFdx(auv),gdy=dFdy(auv); vec3 n=normalize(v_n); float rgh=0.42;\n"
    "  if(u_material.z>0.5&&u_material.y>0.5){vec4 grain=textureGrad(u_material_albedo,vec3(auv,u_material.x),gdx,gdy);\n"
    "   col*=0.75+0.50*dot(grain.rgb,vec3(0.333333));\n"
    "   if(u_material.y>2.5){vec4 mat=textureGrad(u_material_normal,vec3(auv,u_material.x),gdx,gdy);\n"
    "    vec2 mn=mat.rg*2.0-1.0;n=normalize(n+vec3(mn*0.42,0.0));rgh=mat.a;col*=0.84+0.30*mat.b;}\n"
    "  }\n"
    "  vec3 L=normalize(vec3(-0.42,0.48,0.77)); float raw=dot(n,L);\n"
    "  float ndl=clamp(raw,0.0,1.0),wrapped=clamp((raw+0.55)/1.55,0.0,1.0);\n"
    "  float shade2d=0.34+0.78*ndl,shade3d=0.72+0.48*wrapped;\n"
    "  col*=mix(shade2d,shade3d,v_dimensional);\n"
    "  float spec=v_hash.x*pow(clamp(dot(n,normalize(L+vec3(0.0,0.0,1.0))),0.0,1.0),18.0)*(0.12+0.16*(1.0-rgh));\n"
    "  col+=vec3(spec)*(1.0-col); col*=1.0-0.58*v_mouth; col*=1.0-0.42*u_params.z;\n"
    " }\n"
    " if(u_fog_on>0.5){float d=u_fog.a*(gl_FragCoord.z/gl_FragCoord.w);float f=1.0-exp(-(d*d));col=mix(col,u_fog.rgb,f);}\n"
    /* Flat overlay identities retain the public opacity/distance fade.  Real
     * 3D animals are opaque matter: blending their raised half with the sky is
     * physically wrong and reintroduces the grey silhouette at the horizon. */
    " o_color=vec4(col,clamp(mix(u_params.x*v_fade,1.0,v_dimensional),0.0,1.0));\n"
    " vec4 q2prox_vf_enc=fract(vec4(1.0,255.0,65025.0,16581375.0) * gl_FragCoord.z);\n"
    " q2prox_vf_enc-=q2prox_vf_enc.yzwx*vec4(1.0/255.0,1.0/255.0,1.0/255.0,0.0);\n"
    " q2prox_vf_enc.a=0.0;\n"
    " o_packed_depth=q2prox_vf_enc;\n"
    "}\n";

typedef struct { float p[4]; } snake_mesh_vert_t;

static bool snake_mesh_push_(snake_mesh_vert_t *v, int *nv, float k, float a, float b)
{
    if (*nv >= SNAKE3D_MESH_VERTS) return false;
    v[*nv] = (snake_mesh_vert_t){ { k, a, b, 0.0f } }; (*nv)++; return true;
}
static bool snake_idx_push_(GLushort *idx, int *ni, int x)
{
    if (*ni >= SNAKE3D_MESH_INDICES || x < 0 || x > 65535) return false;
    idx[(*ni)++] = (GLushort)x; return true;
}
static bool snake_grid_(snake_mesh_vert_t *v, int *nv, GLushort *idx, int *ni,
                        float kind, int rows, int sides, bool latitude)
{
    int base = *nv;
    for (int r = 0; r <= rows; r++) {
        float a = latitude ? (-0.5f * M_PIf + M_PIf * r / rows) : (float)r / rows;
        for (int s = 0; s <= sides; s++)
            if (!snake_mesh_push_(v, nv, kind, a, 2.0f * M_PIf * s / sides)) return false;
    }
    for (int r = 0; r < rows; r++) for (int s = 0; s < sides; s++) {
        int a = base + r * (sides + 1) + s, b = a + sides + 1;
        if (!snake_idx_push_(idx, ni, a) || !snake_idx_push_(idx, ni, b)
         || !snake_idx_push_(idx, ni, a + 1) || !snake_idx_push_(idx, ni, a + 1)
         || !snake_idx_push_(idx, ni, b) || !snake_idx_push_(idx, ni, b + 1)) return false;
    }
    return true;
}

/* Separate latitude ranges let the upper and lower jaw share an exact equator
 * at rest yet move independently while hissing.  A single closed ellipsoid
 * cannot open a real mouth; it only stretches or darkens its front pixels. */
static bool snake_grid_lat_range_(snake_mesh_vert_t *v, int *nv,
                                  GLushort *idx, int *ni, float kind,
                                  int rows, int sides,
                                  float lat_min, float lat_max)
{
    int base = *nv;
    for (int r = 0; r <= rows; r++) {
        float a = lat_min + (lat_max - lat_min) * (float)r / (float)rows;
        for (int s = 0; s <= sides; s++)
            if (!snake_mesh_push_(v, nv, kind, a,
                                  2.0f * M_PIf * (float)s / (float)sides))
                return false;
    }
    for (int r = 0; r < rows; r++) for (int s = 0; s < sides; s++) {
        int a = base + r * (sides + 1) + s, b = a + sides + 1;
        if (!snake_idx_push_(idx, ni, a) || !snake_idx_push_(idx, ni, b)
         || !snake_idx_push_(idx, ni, a + 1) || !snake_idx_push_(idx, ni, a + 1)
         || !snake_idx_push_(idx, ni, b) || !snake_idx_push_(idx, ni, b + 1))
            return false;
    }
    return true;
}

static bool snake_build_geometry_(void)
{
    snake_mesh_vert_t verts[SNAKE3D_MESH_VERTS];
    GLushort indices[SNAKE3D_MESH_INDICES];
    int nv = 0, ni = 0;
    static const int segs[4] = { 10, 14, 18, 24 };
    static const int sides[4] = { 6, 8, 10, 12 };
    static const int lats[4] = { 4, 5, 6, 8 };
    for (int q = 0; q < 4; q++) {
        s_gl.index_first[q] = ni;
        if (!snake_grid_(verts, &nv, indices, &ni, 0.0f, segs[q], sides[q], false)
         || !snake_grid_lat_range_(verts, &nv, indices, &ni,
                                   1.0f, max(2, lats[q] / 2), sides[q],
                                   0.0f, 0.5f * M_PIf)
         || !snake_grid_lat_range_(verts, &nv, indices, &ni,
                                   1.1f, max(2, lats[q] / 2), sides[q],
                                   -0.5f * M_PIf, 0.0f)
         || !snake_grid_(verts, &nv, indices, &ni,
                         1.2f, max(3, lats[q] / 2), sides[q], true)
         || !snake_grid_(verts, &nv, indices, &ni, 1.3f, 2, sides[q], false)
         || !snake_grid_(verts, &nv, indices, &ni, 1.4f, 2, sides[q], false)
         || !snake_grid_(verts, &nv, indices, &ni, 2.0f, 1, sides[q], false)
         || !snake_grid_(verts, &nv, indices, &ni, 3.0f, 1, sides[q], false)
         || !snake_grid_(verts, &nv, indices, &ni, 4.0f, 1, sides[q], false)
         || !snake_grid_(verts, &nv, indices, &ni, 5.0f, lats[q], sides[q], true)
         /* Eyes stay deliberately low-poly at every public quality tier: their
          * silhouette is sub-head-sized and extra tessellation would only tax
          * dense populations without changing the image. */
         || !snake_grid_(verts, &nv, indices, &ni, 6.0f, 3, 6, true)
         || !snake_grid_(verts, &nv, indices, &ni, 7.0f, 3, 6, true))
            return false;
        s_gl.index_count[q] = ni - s_gl.index_first[q];
        /* Remains and their feeding swarm are a separate index range.  They
         * are never submitted for live Snakes, so all contact masters off has
         * exactly the pre-feature geometry cost. */
        s_gl.carcass_index_first[q] = ni;
        if (!snake_grid_(verts, &nv, indices, &ni, 8.0f, 3, 8, true))
            return false;
        /* Individual scale/anatomy stay accepted and unchanged.  Only the
         * bounded carcass swarm budget follows public Surface quality. */
        q2px_surface_quality_budget_t quality_budget =
            Q2PX_SurfaceQualityBudget(q);
        for (int fly = 0; fly < quality_budget.fly_count; fly++)
            for (int part = 0; part < SNAKE_FLY_COMPONENTS; part++)
                if (!snake_grid_(verts, &nv, indices, &ni,
                                 9.0f + (float)(fly * SNAKE_FLY_COMPONENTS + part),
                                 part <= 2 ? 3 : 1,
                                 part <= 2 ? 8 : (part <= 4 ? 6 : 5),
                                 part <= 4))
                    return false;
        s_gl.carcass_index_count[q] = ni - s_gl.carcass_index_first[q];
    }
    qglGenBuffers(1, &s_gl.mesh_vbo); qglGenBuffers(1, &s_gl.ebo);
    qglGenBuffers(1, &s_gl.inst_vbo); qglGenVertexArrays(1, &s_gl.vao);
    if (!s_gl.mesh_vbo || !s_gl.ebo || !s_gl.inst_vbo || !s_gl.vao) return false;
    qglBindVertexArray(s_gl.vao);
    qglBindBuffer(GL_ARRAY_BUFFER, s_gl.mesh_vbo);
    qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)nv * sizeof(*verts), verts, GL_STATIC_DRAW);
    qglEnableVertexAttribArray(SNAKE_ATTR_MESH);
    qglVertexAttribPointer(SNAKE_ATTR_MESH, 4, GL_FLOAT, GL_FALSE, sizeof(*verts), NULL);
    qglVertexAttribDivisor(SNAKE_ATTR_MESH, 0);

    qglBindBuffer(GL_ARRAY_BUFFER, s_gl.inst_vbo);
    s_gl.inst_capacity = SNAKE3D_INITIAL_INSTANCES;
    qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_gl.inst_capacity * sizeof(snake_instance_t),
                  NULL, GL_DYNAMIC_DRAW);
    for (int lane = 0; lane < 6; lane++) {
        int slot = SNAKE_ATTR_L0 + lane;
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE, sizeof(snake_instance_t),
                               VBO_OFS((size_t)lane * 16));
        qglVertexAttribDivisor(slot, 1);
    }
    for (int point = 0; point < Q2PX_SNAKE_PATH_POINTS; point++) {
        int slot = SNAKE_ATTR_T0 + point;
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE, sizeof(snake_instance_t),
                               VBO_OFS(offsetof(snake_instance_t, trail)
                                     + (size_t)point * 16));
        qglVertexAttribDivisor(slot, 1);
    }
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_gl.ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ni * sizeof(*indices),
                  indices, GL_STATIC_DRAW);
    qglBindVertexArray(0); qglBindBuffer(GL_ARRAY_BUFFER, 0); qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    /* This constructor runs inside the shared shader-prewarm pass, where the
     * engine may already own a tracked VAO/VBO/EBO tuple.  Raw private binds
     * above make that cache stale even though we finish on zero.  Restore the
     * physical engine array object and invalidate its cached attribute/buffer
    * view before the next ordinary warm draw consumes it. */
    GL_RestoreEngineVertexArrays();
    return true;
}

static GLuint snake_compile_(GLenum stage, const char *body)
{
    /* GLSL ES 3.00 gives `float` and `int` a default precision in the fragment
     * stage but NOT the sampler types, so the array samplers below failed with
     * "0:8: 'sampler2DArray' : No precision specified" and this shader never
     * compiled on EGL/ANGLE.  The qualifier is added to the ES header only, so
     * the desktop `#version 330 core` translation unit is byte-identical to
     * what WGL compiled before. */
    const char *hdr = gl_config.ver_es
        ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
          "precision highp sampler2D;\nprecision highp sampler2DArray;\n"
        : "#version 330 core\n";
    char src[32768];
    int len = Q_snprintf(src, sizeof(src), "%s%s", hdr, body);
    if (len < 0 || (size_t)len >= sizeof(src)) return 0;
    GLuint sh = qglCreateShader(stage); if (!sh) return 0;
    const char *ss[] = { src }; qglShaderSource(sh, 1, ss, NULL); qglCompileShader(sh);
    GLint ok = 0; qglGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 }; qglGetShaderInfoLog(sh, sizeof(log), NULL, log);
        Com_EPrintf("AVFX 3D snakes %s compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(sh); return 0;
    }
    return sh;
}

static void snake_bind_attribs_(GLuint p)
{
    qglBindAttribLocation(p, SNAKE_ATTR_MESH, "a_mesh");
    qglBindAttribLocation(p, SNAKE_ATTR_L0, "a_l0"); qglBindAttribLocation(p, SNAKE_ATTR_L1, "a_l1");
    qglBindAttribLocation(p, SNAKE_ATTR_L2, "a_l2"); qglBindAttribLocation(p, SNAKE_ATTR_L3, "a_l3");
    qglBindAttribLocation(p, SNAKE_ATTR_L4, "a_l4");
    qglBindAttribLocation(p, SNAKE_ATTR_L5, "a_l5");
    qglBindAttribLocation(p, SNAKE_ATTR_T0, "a_t0"); qglBindAttribLocation(p, SNAKE_ATTR_T1, "a_t1");
    qglBindAttribLocation(p, SNAKE_ATTR_T2, "a_t2"); qglBindAttribLocation(p, SNAKE_ATTR_T3, "a_t3");
    qglBindAttribLocation(p, SNAKE_ATTR_T4, "a_t4"); qglBindAttribLocation(p, SNAKE_ATTR_T5, "a_t5");
    qglBindAttribLocation(p, SNAKE_ATTR_T6, "a_t6"); qglBindAttribLocation(p, SNAKE_ATTR_T7, "a_t7");
}

static void snake_set_instance_base_(int first)
{
    const size_t base = (size_t)first * sizeof(snake_instance_t);
    qglBindBuffer(GL_ARRAY_BUFFER, s_gl.inst_vbo);
    for (int lane = 0; lane < 6; lane++) {
        const int slot = SNAKE_ATTR_L0 + lane;
        qglVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE,
                               sizeof(snake_instance_t),
                               VBO_OFS(base + (size_t)lane * 16));
        qglVertexAttribDivisor(slot, 1);
    }
    for (int point = 0; point < Q2PX_SNAKE_PATH_POINTS; point++) {
        const int slot = SNAKE_ATTR_T0 + point;
        qglVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE,
                               sizeof(snake_instance_t),
                               VBO_OFS(base + offsetof(snake_instance_t, trail)
                                     + (size_t)point * 16));
        qglVertexAttribDivisor(slot, 1);
    }
}

static bool snake_build_program_(void)
{
    if (s_gl.program) return true;
    if (s_gl.failed || gl_config.max_vertex_attribs <= SNAKE_ATTR_T7
        || !(gl_config.caps & QGL_CAP_INSTANCING)
        || !qglDrawElementsInstanced || !qglVertexAttribDivisor) return false;
    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_surface_snakes_3d", snake_vs, snake_fs);
    if (p) s_gl.from_binary = 1;
    else {
        GLuint vs = snake_compile_(GL_VERTEX_SHADER, snake_vs);
        GLuint fs = snake_compile_(GL_FRAGMENT_SHADER, snake_fs);
        if (!vs || !fs) { if (vs) qglDeleteShader(vs); if (fs) qglDeleteShader(fs); s_gl.failed = 1; return false; }
        p = qglCreateProgram(); if (!p) { qglDeleteShader(vs); qglDeleteShader(fs); s_gl.failed = 1; return false; }
        qglAttachShader(p, vs); qglAttachShader(p, fs); snake_bind_attribs_(p);
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint linked = 0; qglGetProgramiv(p, GL_LINK_STATUS, &linked);
        qglDeleteShader(vs); qglDeleteShader(fs);
        if (!linked) {
            char log[2048] = { 0 }; qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX 3D snakes link failed: %s\n", log);
            qglDeleteProgram(p); s_gl.failed = 1; return false;
        }
        GL_ShaderBinarySaveNamed("avfx_surface_snakes_3d", p, snake_vs, snake_fs);
    }
    s_gl.program = p;
    if (!snake_build_geometry_()) { R_AvfxSurfaceSnakes_Shutdown(); s_gl.failed = 1; return false; }
    s_gl.loc_proj = qglGetUniformLocation(p, "u_proj"); s_gl.loc_view = qglGetUniformLocation(p, "u_view");
    s_gl.loc_tint = qglGetUniformLocation(p, "u_tint"); s_gl.loc_params = qglGetUniformLocation(p, "u_params");
    s_gl.loc_fog = qglGetUniformLocation(p, "u_fog"); s_gl.loc_fog_on = qglGetUniformLocation(p, "u_fog_on");
    s_gl.loc_material_albedo = qglGetUniformLocation(p, "u_material_albedo");
    s_gl.loc_material_normal = qglGetUniformLocation(p, "u_material_normal");
    s_gl.loc_material = qglGetUniformLocation(p, "u_material");
    Com_Printf("AVFX 3D snakes: named program ready (binary=%d)\n", s_gl.from_binary);
    return true;
}

bool R_AvfxSurfaceSnakes_Prepare(const r_avfx_surface_materials_t *snap)
{
    /* Prewarm with the Crawlers family, not only with today's selected species.
     * A later live switch Ants -> Snakes may rebuild cheap CPU candidates but
     * must never compile/link a program in a gameplay frame. */
    if (!snap || !(snap->requested_family_mask & SURFMAT_FAMILY_CRAWLERS))
        return false;
    if (!snake_build_program_())
        return false;
    if (!snake_mode_(snap))
        return true;
    if (!snake_build_routes_(snap))
        return false;
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    float scale = snake_scale_(max(snap->crawlers_scale, 0.25f));
    float cellw = 80.0f * max(scale, 1.0f);
    snake_advance_lives_(snap, topo, cellw);
    return true;
}

bool R_AvfxSurfaceSnakes_OwnsCompleteCrawlerFamily(
    const r_avfx_surface_materials_t *snap)
{
    /* Fixed public variants >= 10 contain Snakes only.  Auto/Random also own
     * geometric Snakes, but retain analytic insects and therefore must keep
     * the Crawlers evaluator in their material program. */
    return snake_mode_(snap) && snap->crawlers_variant >= 10;
}

static bool snake_geometric_ready_(const r_avfx_surface_materials_t *snap)
{
    if (!snake_mode_(snap) || !s_gl.program || s_gl.failed
        || !s_routes_complete)
        return false;
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    float scale = snake_scale_(max(snap->crawlers_scale, 0.25f));
    float cell = 80.0f * max(scale, 1.0f);
    return topo && topo->generation == s_route_topology_generation
        && fabsf(cell - s_route_cell) < 0.001f;
}

bool R_AvfxSurfaceSnakes_ProfileReady(const r_avfx_surface_materials_t *snap)
{
    return R_AvfxSurfaceSnakes_OwnsCompleteCrawlerFamily(snap)
        && snake_geometric_ready_(snap);
}

bool R_AvfxSurfaceSnakes_Active(const r_avfx_surface_materials_t *snap,
                               bool material_ready)
{
    return material_ready && snake_geometric_ready_(snap);
}

void R_AvfxSurfaceSnakes_Contact(q2px_wildlife_contact_kind_t kind,
                                 const vec3_t start, const vec3_t end,
                                 float radius, float strength,
                                 uint32_t effects)
{
    if (!start || !end)
        return;
    /* Redirected wildlife remains one real, hittable actor.  Resolve the
     * completed contact against its current world point NOW; no impact field
     * is attached to the corpse and no replacement actor is spawned. */
    float contact_phase = gls.u_block.avfx_surfmat_crawler4[2];
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS; i++) {
        snake_existing_feeder_t *f = &s_existing_feeders[i];
        if (!f->active || !f->alive)
            continue;
        snake_update_existing_feeder_(f, contact_phase);
        vec3_t point;
        float hit_radius = max(radius, 0.5f) + max(f->half_size, 1.0f);
        float d2 = snake_segment_segment_dist2_(
            f->current_world, f->current_world, start, end,
            NULL, NULL, point);
        if (d2 <= hit_radius * hit_radius)
            f->alive = false;
    }
    /* Analytic insects have no per-creature CPU object.  Publish their shared
     * world-space suppression even when the selected variant contains no
     * Snakes and therefore owns no Snake routes. */
    /* Analytic wall/floor animals are silhouettes around a route centre, not
     * CPU entities.  A hit on the visible edge must still suppress that route;
     * the old 1.5--5 wu endpoint sphere was smaller than one creature. */
    /* Analytic animals are evaluated in the surface shader, so the contact
     * field must cover the rendered route centre even when the public Scale
     * makes beetles/tadpoles much larger than the old fixed 20-wu sphere. */
    bool radial_damage = (effects & Q2PX_WILDLIFE_EFFECT_RADIUS_DAMAGE) != 0;
    float analytic_radius = radial_damage ? radius
        : max(radius * (0.85f + 0.25f * strength),
              SNAKE_ANALYTIC_CONTACT_FOOTPRINT);
    if (!radial_damage)
        analytic_radius = max(analytic_radius, s_route_cell * 0.45f);
    snake_contact_field_add_(end, analytic_radius);
    if (!s_routes_complete || s_contact_count >= SNAKE_CONTACT_MAX)
        return;
    snake_contact_request_t *c = &s_contact_queue[s_contact_count++];
    c->kind = kind;
    VectorCopy(start, c->start);
    VectorCopy(end, c->end);
    c->radius = snake_clamp_(radius, 0.5f, 1024.0f);
    c->strength = snake_clamp_(strength, 0.15f, 8.0f);
    c->effects = effects;
}

bool R_AvfxSurfaceSnakes_PopEvent(r_avfx_wildlife_event_t *out)
{
    if (!out || s_event_count <= 0)
        return false;
    *out = s_event_queue[s_event_head];
    s_event_head = (s_event_head + 1) % SNAKE_EVENT_QUEUE_MAX;
    s_event_count--;
    return true;
}

int R_AvfxSurfaceSnakes_CopySurfaceContacts(
    r_avfx_snake_surface_contact_t *out, int capacity)
{
    if (!out || capacity <= 0 || s_surface_contact_count <= 0)
        return 0;
    int count = min(capacity, s_surface_contact_count);
    memcpy(out, s_surface_contacts, (size_t)count * sizeof(*out));
    return count;
}

/* ==========================================================================
 * Local-SP Snake combat — renderer half.
 *
 * Everything below is camera-independent BY CONSTRUCTION: it reads `s_routes`
 * (life, path, identity) and the caller-supplied player origin, and it touches
 * neither `glr`, nor the view matrix, nor a cull result.  That is what makes it
 * safe to call from client world-build code (Hard Rule #31) and what makes
 * "look away from an engaged Snake" a no-op for gameplay.
 * ========================================================================== */

static void snake_combat_fill_candidate_(const snake_route_t *r, int route_index,
                                         const r_avfx_surface_materials_t *s,
                                         float cellw, float blend,
                                         const vec3_t player_origin,
                                         r_avfx_snake_combat_candidate_t *c)
{
    memset(c, 0, sizeof(*c));
    c->identity = r->identity;
    c->topology_generation = s_route_topology_generation;

    for (int si = 0; si < R_AVFX_SNAKE_CONTACT_POINTS; si++) {
        for (int axis = 0; axis < 3; axis++) {
            c->point[si][axis] = snake_mix_(r->path->previous.point[si][axis],
                                            r->path->current.point[si][axis],
                                            blend);
            if (axis == 2)
                c->point[si][axis] += snake_mix_(r->previous_overpass[si],
                                                 r->overpass[si], blend);
        }
    }

    vec3_t normal = {
        snake_mix_(r->previous_life.normal[0], r->life.normal[0], blend),
        snake_mix_(r->previous_life.normal[1], r->life.normal[1], blend),
        snake_mix_(r->previous_life.normal[2], r->life.normal[2], blend)
    };
    if (VectorNormalize(normal) < 0.1f)
        VectorSet(normal, 0.0f, 0.0f, 1.0f);
    VectorCopy(normal, c->normal);

    float vx = r->life.x - r->previous_life.x;
    float vy = r->life.y - r->previous_life.y;
    float vlen = sqrtf(vx * vx + vy * vy);
    if (vlen > 0.001f) {
        c->forward[0] = vx / vlen;
        c->forward[1] = vy / vlen;
    } else {
        c->forward[0] = cosf(r->life.heading);
        c->forward[1] = sinf(r->life.heading);
    }
    c->forward[2] = 0.0f;
    c->speed = vlen / SNAKE_SIM_STEP;

    float half_length, radius_wu;
    snake_dimensions_(r, s, cellw, &half_length, &radius_wu);
    c->radius = max(radius_wu, 1.0f);
    c->half_length = max(half_length, 1.0f);

    uint32_t state = Q2PX_SNAKE_ROUTE_ALIVE;
    if (c->speed > 1.0f)                 state |= Q2PX_SNAKE_ROUTE_MOVING;
    if (r->life.peek > 0.005f)           state |= Q2PX_SNAKE_ROUTE_RAISED;
    if (r->feed_phase > 0.0f && !r->combat_strike)
                                          state |= Q2PX_SNAKE_ROUTE_FEEDING;
    if (r->true_3d)                      state |= Q2PX_SNAKE_ROUTE_TRUE3D;
    if (r->combat_target_active)          state |= Q2PX_SNAKE_ROUTE_ENGAGED;
    c->route_state = state;

    vec3_t delta;
    VectorSubtract(c->point[0], player_origin, delta);
    c->distance2 = DotProduct(delta, delta);
    (void)route_index;
}

static bool snake_combat_route_eligible_(const snake_route_t *r)
{
    return r->occupied && r->path && !r->dead;
}

int R_AvfxSurfaceSnakes_ServiceCombat(const r_avfx_surface_materials_t *snap,
                                      const r_avfx_snake_combat_request_t *req,
                                      r_avfx_snake_combat_candidate_t *out,
                                      int capacity)
{
    if (!out || capacity <= 0)
        return 0;
    /* Master off is an EXACT no-op: no scan, no candidate, and every route that
     * was steering is released in the same call, so nothing is left half-armed.
     * The reset path is shared with map change and renderer restart. */
    if (!req || !req->enabled || !snap || !s_routes || !s_routes_complete) {
        R_AvfxSurfaceSnakes_ResetCombat();
        return 0;
    }

    unsigned t0 = Sys_Microseconds();
    s_combat_services++;

    int budget = Q2PX_SnakePolicy_ClampEngaged(req->max_engaged);
    if (budget > capacity)
        budget = capacity;

    float scale = snake_scale_(max(snap->crawlers_scale, 0.25f));
    float cellw = 80.0f * max(scale, 1.0f);
    /* The render blend is irrelevant to gameplay authority, but the published
     * anchor must be the point actually drawn, so reuse the same interpolation
     * the instance builder uses.  It is derived from the simulation phase, not
     * from any view. */
    float blend = snake_clamp_((snap->crawler_phase - s_sim_previous_phase)
                               / SNAKE_SIM_STEP, 0.0f, 1.0f);

    int count = 0;
    s_combat_budget_last = budget;
    s_combat_eligible_last = 0;

    /* Pass A — pinned Engaged identities FIRST, with no distance cut.  An
     * active encounter is never evicted by a newly visible Snake, and an
     * engaged Snake that walked past the acquisition zone still reports so the
     * game can retire it on its own authoritative rules. */
    for (int i = 0; i < s_combat_engaged_count && count < budget; ) {
        int index = s_combat_engaged_route[i];
        if (index < 0 || index >= s_num_routes) {
            s_combat_engaged_count--;
            s_combat_engaged_route[i] = s_combat_engaged_route[s_combat_engaged_count];
            s_combat_engaged_identity[i] = s_combat_engaged_identity[s_combat_engaged_count];
            continue;
        }
        snake_route_t *r = &s_routes[index];
        if (r->identity != s_combat_engaged_identity[i]
            || !snake_combat_route_eligible_(r)) {
            /* The slot was re-seeded or the Snake died: drop the pin instead of
             * publishing a stale identity the game would then have to guess
             * about. */
            snake_combat_detach_(r);
            continue;
        }
        /* And the GAME is the authority on what is still engaged.  Without this
         * the pin list only ever grew: the first `max_engaged` Snakes to receive
         * a steering target held every slot for the rest of the map, Pass A
         * consumed the whole budget with them, and Pass B could never admit the
         * Snakes near the player or near a monster - which is exactly "в начале
         * всё ок, а потом всем змеям похуй". */
        bool still_engaged = false;
        for (int k = 0; k < req->engaged_count
                        && k < Q2PX_SNAKE_COMBAT_MAX; k++) {
            if (req->engaged_identity[k] == r->identity) {
                still_engaged = true;
                break;
            }
        }
        if (!still_engaged) {
            snake_combat_detach_(r);
            continue;
        }
        r->combat_published = true;
        snake_combat_fill_candidate_(r, index, snap, cellw, blend,
                                     req->player_origin, &out[count++]);
        i++;
    }

    /* Pass B — fill the remaining slots.
     *
     * Three things decide the set, and all three exist because the game
     * DESTROYS every record an epoch stops naming:
     *
     *  1. RESERVED SLOTS.  There is one player and up to sixteen monsters, and
     *     on his 2026-08-19 base1 route 205-214 Snakes were eligible for 32
     *     slots.  Ranking everyone by min(player, interest) let the crowd
     *     around him take almost every slot, so the Snakes lying on a monster -
     *     the only ones that can start monster combat at all - never got in.
     *     Two thirds of the free slots are now reserved for Snakes nearest an
     *     interest point, and the rest go to Snakes nearest the player.  A
     *     reserved slot nobody claims falls through to the other bucket, so
     *     neither side of the feature can starve the other.
     *
     *  2. RETENTION.  A Snake published last epoch keeps its slot unless a
     *     contender is nearer by a real margin.  Without it the set re-decides
     *     from scratch every 100 ms and a one-unit crawl evicts an encounter.
     *
     *  3. The admit radius still bounds the whole thing, so a far route costs
     *     one subtract-and-compare.
     */
    {
        /* Eligibility census, counted once and independent of the budget: the
         * ratio of this to the budget is the whole pressure story. */
        float admit = req->admit_radius > 0.0f ? req->admit_radius : 2304.0f;
        float admit2 = admit * admit;
        for (int i = 0; i < s_num_routes; i++) {
            const snake_route_t *r = &s_routes[i];
            if (!snake_combat_route_eligible_(r))
                continue;
            float dx = r->life.x - req->player_origin[0];
            float dy = r->life.y - req->player_origin[1];
            float dz = r->life.z - req->player_origin[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            for (int k = 0; k < req->interest_count
                            && k < Q2PX_SNAKE_INTEREST_MAX; k++) {
                float ix = r->life.x - req->interest[k][0];
                float iy = r->life.y - req->interest[k][1];
                float iz = r->life.z - req->interest[k][2];
                float i2 = ix * ix + iy * iy + iz * iz;
                if (i2 < d2)
                    d2 = i2;
            }
            if (d2 <= admit2)
                s_combat_eligible_last++;
        }
    }

    if (count < budget) {
        float admit = req->admit_radius > 0.0f ? req->admit_radius : 2304.0f;
        float admit2 = admit * admit;

        /* An incumbent's score is scaled down by this before it is compared
         * with a contender's, i.e. a contender must be ~15% nearer in distance
         * to take the slot. */
        const float retain = 0.72f;     /* 0.85^2, applied to squared distance */

        int free_slots = budget - count;
        /* A third of the free slots stays with the player so his own Snakes
         * never vanish while the monsters are being served. */
        int player_slots = req->interest_count > 0 ? free_slots / 3 : free_slots;

        /* Round 1..N over the MONSTERS, one Snake each per round, then the
         * player's own bucket with whatever is left.
         *
         * Filling the reserved bucket by "nearest to any interest point" was
         * not enough: on his 2026-08-19 base1 condump a third of the interest
         * samples had a Snake drawn inside bite range that never reached the
         * game, because the whole bucket clustered around a few monsters.  A
         * monster with no Snake on the wire is a monster the Snakes cannot
         * fight no matter how many are lying under it. */
        int interest_n = req->interest_count;
        if (interest_n > Q2PX_SNAKE_INTEREST_MAX)
            interest_n = Q2PX_SNAKE_INTEREST_MAX;

        for (int round = 0; interest_n > 0 && count < budget
                            && round < budget; round++) {
            bool took_any = false;
            for (int k = 0; k < interest_n && count < budget; k++) {
                int   best = -1;
                float best_score = 0.0f;
                float best_d2 = 0.0f;

                for (int i = 0; i < s_num_routes; i++) {
                    snake_route_t *r = &s_routes[i];
                    if (r->combat_published || !snake_combat_route_eligible_(r))
                        continue;
                    float ix = r->life.x - req->interest[k][0];
                    float iy = r->life.y - req->interest[k][1];
                    float iz = r->life.z - req->interest[k][2];
                    float score = ix * ix + iy * iy + iz * iz;
                    if (score > admit2)
                        continue;
                    /* Retention: an incumbent keeps its slot unless a
                     * contender is clearly nearer, so the set stops
                     * re-deciding every 100 ms. */
                    for (int p = 0; p < s_combat_prev_published_count; p++) {
                        if (s_combat_prev_published[p] == r->identity) {
                            score *= retain;
                            break;
                        }
                    }
                    if (best < 0 || score < best_score) {
                        best = i;
                        best_score = score;
                        best_d2 = score;
                    }
                }

                if (best < 0)
                    continue;               /* nothing left near this monster */
                snake_route_t *r = &s_routes[best];
                r->combat_published = true;
                snake_combat_fill_candidate_(r, best, snap, cellw, blend,
                                             req->player_origin, &out[count]);
                out[count].distance2 = best_d2;
                count++;
                took_any = true;
            }
            if (!took_any)
                break;                      /* every monster is served */
            /* The monsters get two thirds of the free slots; the rest is the
             * player's, so neither half of the feature can starve the other. */
            if (count >= budget - player_slots)
                break;
        }

        /* The player's bucket: nearest to him, with the same retention. */
        while (count < budget) {
            int   best = -1;
            float best_score = 0.0f;
            float best_d2 = 0.0f;
            for (int i = 0; i < s_num_routes; i++) {
                snake_route_t *r = &s_routes[i];
                if (r->combat_published || !snake_combat_route_eligible_(r))
                    continue;
                float dx = r->life.x - req->player_origin[0];
                float dy = r->life.y - req->player_origin[1];
                float dz = r->life.z - req->player_origin[2];
                float score = dx * dx + dy * dy + dz * dz;
                if (score > admit2)
                    continue;
                for (int p = 0; p < s_combat_prev_published_count; p++) {
                    if (s_combat_prev_published[p] == r->identity) {
                        score *= retain;
                        break;
                    }
                }
                if (best < 0 || score < best_score) {
                    best = i;
                    best_score = score;
                    best_d2 = score;
                }
            }
            if (best < 0)
                break;
            snake_route_t *r = &s_routes[best];
            r->combat_published = true;
            snake_combat_fill_candidate_(r, best, snap, cellw, blend,
                                         req->player_origin, &out[count]);
            out[count].distance2 = best_d2;
            count++;
        }
    }

    /* Remember what was published so the next service can hold it. */
    s_combat_prev_published_count = 0;
    for (int i = 0; i < count && i < Q2PX_SNAKE_COMBAT_MAX; i++)
        s_combat_prev_published[s_combat_prev_published_count++] = out[i].identity;

    for (int i = 0; i < s_num_routes; i++)
        s_routes[i].combat_published = false;

    /* Pass A stops at `budget`.  Every pin past that point is an engagement the
     * game will retire this epoch as "absent" - a monster losing a live Snake
     * for no reason the player can see. */
    if (s_combat_engaged_count > budget)
        s_combat_pin_dropped += (unsigned)(s_combat_engaged_count - budget);

    /* Census of the gap, per interest point. */
    for (int k = 0; k < req->interest_count && k < Q2PX_SNAKE_INTEREST_MAX; k++) {
        float nearest_any = -1.0f, nearest_published = -1.0f;
        for (int i = 0; i < s_num_routes; i++) {
            const snake_route_t *r = &s_routes[i];
            if (!snake_combat_route_eligible_(r))
                continue;
            float dx = r->life.x - req->interest[k][0];
            float dy = r->life.y - req->interest[k][1];
            float dz = r->life.z - req->interest[k][2];
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (nearest_any < 0.0f || d < nearest_any)
                nearest_any = d;
            bool published = false;
            for (int c = 0; c < count; c++) {
                if (out[c].identity == r->identity) {
                    published = true;
                    break;
                }
            }
            if (published && (nearest_published < 0.0f || d < nearest_published))
                nearest_published = d;
        }
        if (nearest_any < 0.0f)
            continue;
        s_combat_interest_seen++;
        /* Drawn within bite range of the monster, but not on the wire. */
        if (nearest_any <= 256.0f
            && (nearest_published < 0.0f || nearest_published > nearest_any + 64.0f)) {
            s_combat_interest_starved++;
            float gap = (nearest_published < 0.0f) ? 9999.0f
                                                   : nearest_published - nearest_any;
            if (gap > s_combat_worst_starved_wu)
                s_combat_worst_starved_wu = gap;
        }
    }

    s_combat_candidates = count;
    s_combat_service_us = Sys_Microseconds() - t0;
    return count;
}

static snake_route_t *snake_combat_find_identity_(uint32_t identity)
{
    if (!s_routes)
        return NULL;
    /* The engaged pin list answers almost every outcome in a handful of
     * comparisons; only a first TARGET has to scan, and that happens at most
     * `max_engaged` times per encounter, not per frame. */
    for (int i = 0; i < s_combat_engaged_count; i++) {
        int index = s_combat_engaged_route[i];
        if (index >= 0 && index < s_num_routes
            && s_routes[index].identity == identity)
            return &s_routes[index];
    }
    for (int i = 0; i < s_num_routes; i++) {
        if (s_routes[i].occupied && s_routes[i].identity == identity)
            return &s_routes[i];
    }
    return NULL;
}

static void snake_combat_pin_(snake_route_t *r)
{
    int index = (int)(r - s_routes);
    for (int i = 0; i < s_combat_engaged_count; i++)
        if (s_combat_engaged_route[i] == index)
            return;
    if (s_combat_engaged_count >= Q2PX_SNAKE_COMBAT_MAX)
        return;
    s_combat_engaged_route[s_combat_engaged_count] = index;
    s_combat_engaged_identity[s_combat_engaged_count] = r->identity;
    s_combat_engaged_count++;
    r->combat_engaged = true;
}

void R_AvfxSurfaceSnakes_ApplyCombatOutcome(const q2px_snake_outcome_t *o)
{
    if (!o || o->magic != Q2PX_SNAKE_OUTCOME_MAGIC || !s_routes)
        return;
    snake_route_t *r = snake_combat_find_identity_(o->identity);
    if (!r || !r->path)
        return;
    /* Exactly-once, on {generation, sequence}.  A duplicate or reordered
     * outcome cannot apply a second steering transition, a second lunge, or a
     * second death/blood/carcass. */
    if (r->combat_generation == o->generation
        && o->sequence <= r->combat_outcome_seq)
        return;
    if (r->combat_generation != o->generation) {
        r->combat_generation = o->generation;
        r->combat_outcome_seq = 0;
    }
    r->combat_outcome_seq = o->sequence;

    switch ((q2px_snake_outcome_kind_t)o->kind) {
    case Q2PX_SNAKE_OUTCOME_TARGET:
        if (!snake_combat_route_eligible_(r))
            return;
        snake_combat_pin_(r);
        VectorCopy(o->point, r->combat_target);
        r->combat_target_active = true;
        s_combat_targets++;
        break;

    case Q2PX_SNAKE_OUTCOME_RELEASE:
        snake_combat_detach_(r);
        break;

    case Q2PX_SNAKE_OUTCOME_BITE:
        if (!snake_combat_route_eligible_(r))
            return;
        /* The visible strike is the ACCEPTED existing constrained head path —
         * the same lunge/recoil the feeding animation already produces — so no
         * new shader family, program key or pose model appears.  `prey_world`
         * is the exact head anchor the authoritative damage used. */
        VectorCopy(o->point, r->prey_world);
        r->prey_key = (float)(o->sequence | 1u);
        r->prey_profile = 0.0f;
        r->prey_size = max((float)o->amount, 4.0f);
        r->prey_radius = 0.0f;
        r->previous_feed_phase = 0.0f;
        r->feed_phase = 0.001f;
        r->combat_strike = true;
        s_combat_strikes++;
        /* One bounded wildlife contact event at the same anchor.  It reuses the
         * existing queue and the existing Wildlife audio controls. */
        snake_event_push_(Q2PX_WILDLIFE_EVENT_SNAKE_STRIKE, o->point,
                          r->life.normal, r->identity, 1.0f);
        break;

    case Q2PX_SNAKE_OUTCOME_HIT:
        /* Health lives in the game DLL; the renderer only shows that something
         * landed, through the same bounded event queue. */
        if (!snake_combat_route_eligible_(r))
            return;
        snake_contact_field_add_(o->point, max(r->prey_radius, 8.0f));
        snake_event_push_(Q2PX_WILDLIFE_EVENT_SNAKE_STRIKE, o->point,
                          r->life.normal, r->identity, 0.5f);
        /* Blood, on the same terms as a player weapon hit.  `amount` is the
         * Snake HP left after the transaction, so the strength comes from the
         * configured damage step rather than from the survivor's total. */
        snake_event_push_(Q2PX_WILDLIFE_EVENT_SNAKE_WOUND, o->point,
                          r->life.normal, r->identity, 1.0f);
        break;

    case Q2PX_SNAKE_OUTCOME_DEATH: {
        if (r->dead)
            return;                 /* the visual kill already happened */
        /* The existing route-kill/event/blood/carcass pipeline, exactly once. */
        vec3_t hit;
        VectorCopy(o->point, hit);
        if (snake_kill_route_(r, 0.5f, hit, 1.0f, Q2PX_WILDLIFE_EFFECT_NONE))
            s_combat_deaths++;
        break;
    }
    }
}

void R_AvfxSurfaceSnakes_ResetCombat(void)
{
    if (!s_routes) {
        s_combat_engaged_count = 0;
        return;
    }
    for (int i = 0; i < s_num_routes; i++) {
        snake_route_t *r = &s_routes[i];
        r->combat_published = false;
        if (r->combat_engaged || r->combat_target_active || r->combat_strike)
            snake_combat_detach_(r);
        r->combat_generation = 0;
        r->combat_outcome_seq = 0;
    }
    s_combat_engaged_count = 0;
    s_combat_candidates = 0;
}

void R_AvfxSurfaceSnakes_CombatInfo(int *out_services, int *out_candidates,
                                    int *out_engaged, int *out_targets,
                                    int *out_strikes, int *out_deaths,
                                    unsigned *out_service_us)
{
    if (out_services)   *out_services = s_combat_services;
    if (out_candidates) *out_candidates = s_combat_candidates;
    if (out_engaged)    *out_engaged = s_combat_engaged_count;
    if (out_targets)    *out_targets = s_combat_targets;
    if (out_strikes)    *out_strikes = s_combat_strikes;
    if (out_deaths)     *out_deaths = s_combat_deaths;
    if (out_service_us) *out_service_us = s_combat_service_us;
}

void R_AvfxSurfaceSnakes_CombatPressure(int *out_eligible, unsigned *out_pin_dropped,
                                        int *out_budget)
{
    if (out_eligible)    *out_eligible = s_combat_eligible_last;
    if (out_pin_dropped) *out_pin_dropped = s_combat_pin_dropped;
    if (out_budget)      *out_budget = s_combat_budget_last;
}

void R_AvfxSurfaceSnakes_CombatStarvation(int *out_seen, int *out_starved,
                                          float *out_worst_wu)
{
    if (out_seen)     *out_seen = s_combat_interest_seen;
    if (out_starved)  *out_starved = s_combat_interest_starved;
    if (out_worst_wu) *out_worst_wu = s_combat_worst_starved_wu;
}

void R_AvfxSurfaceSnakes_PublishPredationUniforms(void)
{
    memset(gls.u_block.avfx_surfmat_predation_pos, 0,
           sizeof(gls.u_block.avfx_surfmat_predation_pos));
    memset(gls.u_block.avfx_surfmat_predation_data, 0,
           sizeof(gls.u_block.avfx_surfmat_predation_data));
    memset(gls.u_block.avfx_surfmat_existing_feeder_source_route_key, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_source_route_key));
    memset(gls.u_block.avfx_surfmat_existing_feeder_source_plane, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_source_plane));
    memset(gls.u_block.avfx_surfmat_existing_feeder_current, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_current));
    memset(gls.u_block.avfx_surfmat_existing_feeder_current_plane, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_current_plane));
    memset(gls.u_block.avfx_surfmat_existing_feeder_tangent, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_tangent));
    memset(gls.u_block.avfx_surfmat_existing_feeder_data, 0,
           sizeof(gls.u_block.avfx_surfmat_existing_feeder_data));
    int slot = 0;
    unsigned now = Sys_Milliseconds();
    /* Carcass pursuit owns exact redirected actors in the dedicated feeder
     * block below.  Do not also publish dead food-only records into the kill
     * event array: no shader consumes them, and they used to steal half of the
     * slots which preserve weapon/hazard contacts. */
    bool field_used[SNAKE_CONTACT_FIELD_MAX] = { false };
    /* Keep four tail slots for live Snake predation.  Weapon/hazard contacts
     * own the rest and are correctness state, not a quality-scaled visual. */
    const int field_limit = SNAKE_PREDATION_EVENTS - 4;
    while (slot < field_limit) {
        int best = -1;
        for (int i = 0; i < SNAKE_CONTACT_FIELD_MAX; i++) {
            snake_contact_field_t *candidate = &s_contact_fields[i];
            if (candidate->active
                && (int)(candidate->expires_ms - now) <= 0)
                candidate->active = false;
            if (!candidate->active || field_used[i])
                continue;
            if (best < 0 || candidate->serial > s_contact_fields[best].serial)
                best = i;
        }
        if (best < 0)
            break;
        field_used[best] = true;
        snake_contact_field_t *f = &s_contact_fields[best];
        vec4_t *pos = &gls.u_block.avfx_surfmat_predation_pos[slot];
        vec4_t *data = &gls.u_block.avfx_surfmat_predation_data[slot];
        (*pos)[0] = f->origin[0];
        (*pos)[1] = f->origin[1];
        (*pos)[2] = f->origin[2];
        (*pos)[3] = 3.0f;
        /* Kind 3 in pos.w classifies this as generic contact history.  data.x is
         * unused metadata; no route-key sign is overloaded as a type tag. */
        (*data)[0] = -1.0f;
        unsigned contact_created_ms = f->expires_ms - SNAKE_CARCASS_LIFETIME_MS;
        float contact_age = (float)(now - contact_created_ms) * 0.001f;
        (*data)[1] = contact_age;
        (*data)[2] = f->crawler_phase;
        (*data)[3] = f->radius;
        slot++;
    }
    for (int i = 0; i < s_num_routes && slot < SNAKE_PREDATION_EVENTS; i++) {
        const snake_route_t *r = &s_routes[i];
        if (!r->occupied || r->dead || !r->true_3d || r->prey_key == 0.0f)
            continue;
        vec4_t *pos = &gls.u_block.avfx_surfmat_predation_pos[slot];
        vec4_t *data = &gls.u_block.avfx_surfmat_predation_data[slot];
        (*pos)[0] = r->prey_world[0];
        (*pos)[1] = r->prey_world[1];
        (*pos)[2] = r->prey_world[2];
        (*pos)[3] = r->feed_phase > 0.0f
                  ? snake_clamp_(r->feed_phase / SNAKE_FEED_DURATION, 0.001f, 1.0f)
                  : 2.0f;
        (*data)[0] = r->prey_key;
        (*data)[1] = r->prey_profile;
        (*data)[2] = r->prey_size;
        (*data)[3] = r->prey_radius;
        slot++;
    }

    /* Pack persistent redirected identities independently from carcass/event
     * slots.  Source suppression remains published even after that actor was
     * killed, so the original route cannot teleport back beside the corpse. */
    int feeder_slot = 0;
    float crawler_phase = gls.u_block.avfx_surfmat_crawler4[2];
    for (int i = 0; i < SNAKE_EXISTING_FEEDERS
                    && feeder_slot < SNAKE_EXISTING_FEEDERS; i++) {
        snake_existing_feeder_t *f = &s_existing_feeders[i];
        if (!f->active)
            continue;
        snake_update_existing_feeder_(f, crawler_phase);
        vec4_t *source = &gls.u_block
            .avfx_surfmat_existing_feeder_source_route_key[feeder_slot];
        vec4_t *source_plane = &gls.u_block
            .avfx_surfmat_existing_feeder_source_plane[feeder_slot];
        vec4_t *current = &gls.u_block
            .avfx_surfmat_existing_feeder_current[feeder_slot];
        vec4_t *current_plane = &gls.u_block
            .avfx_surfmat_existing_feeder_current_plane[feeder_slot];
        vec4_t *tangent = &gls.u_block
            .avfx_surfmat_existing_feeder_tangent[feeder_slot];
        vec4_t *data = &gls.u_block
            .avfx_surfmat_existing_feeder_data[feeder_slot];
        (*source)[0] = f->source_world[0];
        (*source)[1] = f->source_world[1];
        (*source)[2] = f->source_world[2];
        (*source)[3] = f->source_route_key;
        (*source_plane)[0] = f->source_normal[0];
        (*source_plane)[1] = f->source_normal[1];
        (*source_plane)[2] = f->source_normal[2];
        (*source_plane)[3] = f->source_plane_dist;
        (*current)[0] = f->current_world[0];
        (*current)[1] = f->current_world[1];
        (*current)[2] = f->current_world[2];
        (*current)[3] = f->alive ? 1.0f : 0.0f;
        (*current_plane)[0] = f->current_normal[0];
        (*current_plane)[1] = f->current_normal[1];
        (*current_plane)[2] = f->current_normal[2];
        (*current_plane)[3] = f->current_plane_dist;
        (*tangent)[0] = f->current_tangent[0];
        (*tangent)[1] = f->current_tangent[1];
        (*tangent)[2] = f->current_tangent[2];
        (*tangent)[3] = f->profile;
        (*data)[0] = f->half_size;
        (*data)[1] = f->current_gait;
        (*data)[2] = f->glint;
        (*data)[3] = f->current_feeding;
        feeder_slot++;
    }
}

void R_AvfxSurfaceSnakes_Draw(const r_avfx_surface_materials_t *snap,
                             GLuint material_albedo, GLuint material_normal,
                             int material_layer, bool material_ready)
{
    s_surface_contact_count = 0;
    if (!snake_mode_(snap) || (glr.fd.rdflags & RDF_NOWORLDMODEL)) return;
    /* A live scale change first rebuilds while the flat gate is still off.  The
     * next publication atomically enables both the draw and the flat exclusion. */
    if (!R_AvfxSurfaceSnakes_Active(snap, material_ready)) {
        R_AvfxSurfaceSnakes_Prepare(snap);
        return;
    }
    s_live_events = true;
    int n = snake_build_instances_(snap); if (n <= 0) return;
    const q2px_surface_topology_t *diag_topo = Q2PX_SurfaceTopology_Get();
    if (snap->debug && diag_topo
        && s_perf_ticks > 0
        && s_diag_draw_generation != diag_topo->generation) {
        s_diag_draw_generation = diag_topo->generation;
        Com_Printf("AVFX Snake geometry: active=1 visible_instances=%d occupied=%d "
                   "ticks=%d probes=%d path_probes=%d support_probes=%d "
                   "sim_us=%u build_us=%u tier=%d\n",
                   n, s_perf_occupied, s_perf_ticks, s_perf_probes,
                   s_perf_path_probes, s_perf_support_probes,
                   s_perf_sim_us, s_perf_build_us,
                   snap->quality < 0 ? 0 : (snap->quality > 3 ? 3 : snap->quality));
    }

    qglBindBuffer(GL_ARRAY_BUFFER, s_gl.inst_vbo);
    GLsizeiptr bytes = (GLsizeiptr)n * sizeof(*s_instances);
    if (n > s_gl.inst_capacity) {
        int cap = s_gl.inst_capacity; while (cap < n) cap *= 2;
        if (cap > SNAKE3D_MAX_INSTANCES) cap = SNAKE3D_MAX_INSTANCES;
        s_gl.inst_capacity = cap;
    }
    qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_gl.inst_capacity * sizeof(*s_instances),
                  NULL, GL_DYNAMIC_DRAW);
    qglBufferSubData(GL_ARRAY_BUFFER, 0, bytes, s_instances);

    qglUseProgram(s_gl.program); qglBindVertexArray(s_gl.vao);
    GL_BindTextureArray(SURFMAT_TMU_ALBEDO, material_albedo);
    GL_BindTextureArray(SURFMAT_TMU_NORMAL, material_normal);
    qglUniformMatrix4fv(s_gl.loc_proj, 1, GL_FALSE, gls.proj_matrix);
    qglUniformMatrix4fv(s_gl.loc_view, 1, GL_FALSE, glr.viewmatrix);
    float tint[4] = { snap->crawlers_tint_r, snap->crawlers_tint_g,
                      snap->crawlers_tint_b, 1.0f };
    q2px_surface_quality_budget_t quality_budget =
        Q2PX_SurfaceQualityBudget(snap->quality);
    float params[4] = { snake_clamp_(snap->crawlers_alpha, 0.0f, 1.0f),
                        snake_clamp_(snap->crawlers_color_variation, 0.0f, 1.0f),
                        snake_clamp_(snap->crawlers_contrast, 0.0f, 1.0f),
                        (float)quality_budget.fly_count };
    qglUniform4fv(s_gl.loc_tint, 1, tint); qglUniform4fv(s_gl.loc_params, 1, params);
    float material[4] = { (float)material_layer,
                          (float)(snap->quality < 0 ? 0 : (snap->quality > 3 ? 3 : snap->quality)),
                          material_ready ? 1.0f : 0.0f, 0.0f };
    qglUniform1i(s_gl.loc_material_albedo, SURFMAT_TMU_ALBEDO);
    qglUniform1i(s_gl.loc_material_normal, SURFMAT_TMU_NORMAL);
    qglUniform4fv(s_gl.loc_material, 1, material);
    qglUniform4fv(s_gl.loc_fog, 1, gls.u_block.fog_color);
    qglUniform1f(s_gl.loc_fog_on, (glr.fog_bits & GLS_FOG_GLOBAL) ? 1.0f : 0.0f);

    qglEnable(GL_DEPTH_TEST); qglDepthFunc(GL_LEQUAL); qglDepthMask(GL_TRUE);
    qglDisable(GL_CULL_FACE); qglDisable(GL_STENCIL_TEST); qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    int tier = snap->quality < 0 ? 0 : (snap->quality > 3 ? 3 : snap->quality);
    int dimensional_n = min(s_dimensional_instances, n);
    int flat_n = n - dimensional_n;
    if (dimensional_n > 0) {
        /* Opaque real geometry: one pass writes colour + non-floor packed depth.
         * Blend must be OFF so the packed RGB depth is not mixed with the sky. */
        qglDisable(GL_BLEND);
        R_AvfxBindSceneColorDepthDrawBuffers_();
        snake_set_instance_base_(0);
        qglDrawElementsInstanced(GL_TRIANGLES, s_gl.index_count[tier], GL_UNSIGNED_SHORT,
                                 VBO_OFS((size_t)s_gl.index_first[tier] * sizeof(GLushort)),
                                 dimensional_n);
    }
    if (flat_n > 0) {
        /* Planar identities retain the public opacity and distance fade, but do
         * not overwrite the packed-depth surface class. */
        R_AvfxBindSceneColorDrawBuffer_();
        qglEnable(GL_BLEND);
        qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        snake_set_instance_base_(dimensional_n);
        qglDrawElementsInstanced(GL_TRIANGLES, s_gl.index_count[tier], GL_UNSIGNED_SHORT,
                                 VBO_OFS((size_t)s_gl.index_first[tier] * sizeof(GLushort)),
                                 flat_n);
    }
    c.trisDrawn += (s_gl.index_count[tier] / 3) * n;

    if (s_carcass_instance_count > 0) {
        /* Only dead routes enter this upload/draw.  Existing live Snake cost
         * and its accepted image remain untouched when contacts are disabled. */
        qglBindBuffer(GL_ARRAY_BUFFER, s_gl.inst_vbo);
        qglBufferSubData(GL_ARRAY_BUFFER, 0,
                         (GLsizeiptr)s_carcass_instance_count
                             * sizeof(*s_carcass_instances),
                         s_carcass_instances);
        R_AvfxBindSceneColorDepthDrawBuffers_();
        qglDisable(GL_BLEND);
        snake_set_instance_base_(0);
        qglDrawElementsInstanced(GL_TRIANGLES,
                                 s_gl.carcass_index_count[tier],
                                 GL_UNSIGNED_SHORT,
                                 VBO_OFS((size_t)s_gl.carcass_index_first[tier]
                                         * sizeof(GLushort)),
                                 s_carcass_instance_count);
        c.trisDrawn += (s_gl.carcass_index_count[tier] / 3)
                     * s_carcass_instance_count;
    }

    snake_set_instance_base_(0);
    qglUseProgram(0); qglBindVertexArray(0); qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0); qglDepthMask(GL_TRUE); qglDepthFunc(GL_LEQUAL);
    qglDisable(GL_BLEND); qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglFrontFace(GL_CW); qglCullFace(GL_BACK); qglEnable(GL_CULL_FACE);
    qglDisable(GL_POLYGON_OFFSET_FILL); qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglActiveTexture(GL_TEXTURE0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
    gls.u_block_dirty = true; gls.server_tmu = TMU_TEXTURE;
    for (int t = 0; t < MAX_TMUS; t++) gls.texnums[t] = 0;
    GL_StateBits(GLS_DEFAULT);
}

void R_AvfxSurfaceSnakes_WorldUploaded(void) { snake_drop_routes_(); }
void R_AvfxSurfaceSnakes_FreeWorld(void) { snake_drop_routes_(); }

void R_AvfxSurfaceSnakes_Shutdown(void)
{
    if (s_gl.program) qglDeleteProgram(s_gl.program);
    if (s_gl.vao) qglDeleteVertexArrays(1, &s_gl.vao);
    if (s_gl.mesh_vbo) qglDeleteBuffers(1, &s_gl.mesh_vbo);
    if (s_gl.ebo) qglDeleteBuffers(1, &s_gl.ebo);
    if (s_gl.inst_vbo) qglDeleteBuffers(1, &s_gl.inst_vbo);
    memset(&s_gl, 0, sizeof(s_gl));
    s_diag_route_generation = s_diag_draw_generation = 0;
    snake_drop_routes_();
    if (s_instances) Z_Free(s_instances);
    s_instances = NULL; s_instance_capacity = 0;
    if (s_flat_instances) Z_Free(s_flat_instances);
    s_flat_instances = NULL; s_flat_instance_capacity = 0;
    if (s_carcass_instances) Z_Free(s_carcass_instances);
    s_carcass_instances = NULL; s_carcass_instance_capacity = 0;
    s_carcass_instance_count = 0;
    s_dimensional_instances = 0;
}
