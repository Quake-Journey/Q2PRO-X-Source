/* Q2PRO-X Surface Objects foliage snapshot. GPL-2.0-or-later. */
#pragma once
#include "shared/shared.h"

typedef struct {
    vec4_t root_size;
    vec4_t axis_phase;
    vec4_t normal;
    vec4_t light[4]; /* static RGB coefficients; w = lightstyle index */
    vec4_t fall; /* clear vertical span, rotation radius, drift envelope, reserved */
} r_avfx_foliage_instance_t;

typedef struct {
    vec3_t mins, maxs; /* complete mesh and maximum allowed wind envelope */
    float shadow_extent; /* largest individual mesh envelope, not cell diameter */
    int first, count, mesh;
    int clusters[16], areas[16], num_leaves; /* -1 means conservatively unculled */
} r_avfx_foliage_batch_t;

typedef struct {
    const r_avfx_foliage_instance_t *instances;
    const r_avfx_foliage_batch_t *batches;
    int count, num_batches, quality;
    uint32_t generation;
    vec3_t color;
    float wind, static_strength, dynamic_strength, roughness;
    float shadow_strength;
    vec4_t light_p0, light_p1, light_p2, light_sky; /* live response, no mesh key */
    float color_variation, fall_speed, fall_amount;
    bool falling;
    float diversity, clumping; /* immutable prototype key */
    bool enabled;
} r_avfx_foliage_category_t;

/* Publish is CPU-only, copies the header and borrows immutable owned arrays
 * through the next client reset/publication. GL work remains renderer-owned. */
void R_AvfxFoliage_Publish(int category, const r_avfx_foliage_category_t *data);

void R_AvfxFoliage_Info(void);
