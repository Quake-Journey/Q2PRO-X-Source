/* Q2PRO-X authored procedural foliage. GPL-2.0-or-later. */
#pragma once
#include "shared/shared.h"

#define Q2PX_FOLIAGE_VARIANTS 12
enum { Q2PX_OBJECT_IVY, Q2PX_OBJECT_FERN, Q2PX_OBJECT_RUBBLE,
       Q2PX_OBJECT_SOIL, Q2PX_OBJECT_LEAVES, Q2PX_OBJECT_KINDS };
#define Q2PX_FOLIAGE_MESHES (Q2PX_OBJECT_KINDS * Q2PX_FOLIAGE_VARIANTS)
#define Q2PX_FOLIAGE_MAX_VERTS 8192
#define Q2PX_FOLIAGE_MAX_INDICES 24576
#define Q2PX_FOLIAGE_SCHEMA 4u

/* Stable perpendicular for a nonzero unit normal. */
void Q2PX_FoliageTangent(const vec3_t normal, vec3_t tangent);

typedef struct {
    vec3_t position, normal;
    vec2_t uv;                 /* leaf cross-section [-1,1], root->tip [0,1] */
    float bark, flex;
} q2px_foliage_vertex_t;

typedef struct {
    q2px_foliage_vertex_t vertices[Q2PX_FOLIAGE_MAX_VERTS];
    uint16_t indices[Q2PX_FOLIAGE_MAX_INDICES];
    int num_vertices, num_indices;
    vec3_t mins, maxs;
} q2px_foliage_mesh_t;

/* Pure, deterministic, bounded geometry; no camera, GL, RNG state or cvars.
 * Ivy, fern, stone rubble, soil clumps, fallen leaves. Twelve structures each.
 * Quality changes the curve approximation, never plant placement/identity. */
bool Q2PX_FoliageBuildMesh(int kind, int variant, int quality,
                         float diversity, float clumping,
                         q2px_foliage_mesh_t *out);

/* Independent stable scale spread: rubble can span pebbles to boulders;
 * fallen leaves deliberately have a much narrower botanical range. */
float Q2PX_SurfaceObjectScale(int kind, float size, float unit, float spread);

/* Root interval above the chosen fraction of a connected support's height.
 * At 1 only its upper 12% grows roots; hanging branches may extend below it. */
float Q2PX_FoliageRootHeight(float lo, float hi, float unit, float top_bias);

/* Exact area of a convex BSP polygon clipped to an axis-aligned rectangle in
 * support coordinates. Summing adjacent faces preserves BSP subdivision seams
 * without filling actual openings. Returns -1 for invalid/oversized polygons. */
float Q2PX_FoliageSupportArea(const vec3_t *verts, int count,
                            const vec3_t u, const vec3_t v,
                            const vec2_t lo, const vec2_t hi);

/* Exact convex support polygon clearance in its own plane (walls included).
 * Positive = inside; zero = edge; negative = outside/invalid. */
float Q2PX_FoliageSupportClearance(const vec3_t point, const vec3_t normal,
                                 const vec3_t *vertices, int count);
