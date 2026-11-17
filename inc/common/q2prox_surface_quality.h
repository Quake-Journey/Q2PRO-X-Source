/*
Copyright (C) 2026 Q2PRO-X

Central runtime budgets for AVFX Surface quality tiers.

The *_CAPACITY values are storage/layout ceilings.  They must never be used as
the public quality policy directly.  Q2PX_SurfaceQualityBudget() is the sole
mapping from Performance/Balanced/High/Ultra to active visual work.
*/

#pragma once

#include <stdint.h>

#define Q2PX_SURFACE_FEEDER_CAPACITY        256
#define Q2PX_SURFACE_PREDATION_CAPACITY      32
#define Q2PX_SURFACE_FLY_CAPACITY            80
#define Q2PX_SURFACE_SNAKE_CONTACT_CAPACITY 1024
#define Q2PX_SURFACE_WAKE_CAPACITY          1024
#define Q2PX_SURFACE_WAKE_TRACK_CAPACITY     256
#define Q2PX_SURFACE_BLOOD_CAPACITY          128
#define Q2PX_SURFACE_GRASS_ACTOR_CAPACITY   1024

/* Stable-subset density budgets for the procedural Wildlife itself.  Quality
 * must change real route/body work, not merely the final material sample.  A
 * route admitted by a lower tier is therefore always the exact same route at
 * every higher tier; only progressively higher route hashes are added. */
#define Q2PX_SURFACE_WILDLIFE_DENSITY_PERFORMANCE 0.20f
#define Q2PX_SURFACE_WILDLIFE_DENSITY_BALANCED    0.42f
#define Q2PX_SURFACE_WILDLIFE_DENSITY_HIGH        0.70f
#define Q2PX_SURFACE_WILDLIFE_DENSITY_ULTRA       1.00f

typedef struct {
    int feeder_global;
    int feeder_per_carcass;
    uint32_t feeder_first_delay_ms;
    uint32_t feeder_cadence_min_ms;
    uint32_t feeder_cadence_span_ms;
    int fly_count;
    int snake_surface_contacts;
    int puddle_wakes;
    int wake_tracks;
    int blood_marks;
    int grass_snake_contacts;
    int grass_actor_records;
} q2px_surface_quality_budget_t;

static inline q2px_surface_quality_budget_t
Q2PX_SurfaceQualityBudget(int quality)
{
    /* High preserves or raises every accepted pre-policy budget.  Ultra is a
     * deliberately expensive reference tier: four independently fed carcasses
     * can each own 64 redirected creatures without exhausting the 256 pool. */
    static const q2px_surface_quality_budget_t budgets[4] = {
        /* feeders       delay/cadence   flies contacts wakes tracks blood grass */
        {  16,  4, 6000u, 5000u, 3000u, 12,  96,  128,  32,  16,  8,  128 },
        {  48, 12, 5000u, 3000u, 2200u, 24, 256,  256,  64,  32, 16,  256 },
        { 128, 32, 4000u, 1600u, 1400u, 40, 512,  512, 128,  64, 32,  512 },
        { 256, 64, 3000u,  650u,  650u, 80,1024, 1024, 256, 128, 96, 1024 },
    };
    if (quality < 0)
        quality = 0;
    else if (quality > 3)
        quality = 3;
    return budgets[quality];
}

static inline float Q2PX_SurfaceWildlifeDensityScale(int quality)
{
    static const float scale[4] = {
        Q2PX_SURFACE_WILDLIFE_DENSITY_PERFORMANCE,
        Q2PX_SURFACE_WILDLIFE_DENSITY_BALANCED,
        Q2PX_SURFACE_WILDLIFE_DENSITY_HIGH,
        Q2PX_SURFACE_WILDLIFE_DENSITY_ULTRA,
    };
    if (quality < 0)
        quality = 0;
    else if (quality > 3)
        quality = 3;
    return scale[quality];
}
