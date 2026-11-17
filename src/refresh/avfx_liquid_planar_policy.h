/*
Q2PRO-X 1.6 PCE-1 - shared LIQUID planar-reflection POLICY (engine-free).

Codex directive 2026-08-29 (PCE-1 Bugs/5, camera-pitch reflection loss): a
screen-space reflection cannot see what is off-screen, so a pool that reflected
the room went to literal zero as soon as the reflected ray left the top of the
snapshot.  Rain puddles and Contact blood now consume ONE liquid-reflection
engine: their receivers are grouped by canonical plane, a bounded set of planes
is captured with the reflected planar scene capture of the Mirror Surfaces
module (real reflected BSP world, including off-screen geometry), SSR refines
the planar base where it has a valid hit, and the transition between the two
is a monotonic confidence blend - never a binary source switch.

This header is the production policy: plane grouping / selection, the receiver
eligibility gate (the shared floor predicate - vertical drips do no reflection
work) and the SSR-vs-planar blend.  The refresh consumes it; the fixture
tools/pce1_liquid_planar_fixture.c proves it with controlled RED mutations.  The
GLSL blend literal below is the one the Contact lift shader injects, so the
shader and the C policy cannot drift apart silently.
*/
#ifndef AVFX_LIQUID_PLANAR_POLICY_H
#define AVFX_LIQUID_PLANAR_POLICY_H

#include <math.h>
#include <stdbool.h>
#include "common/q2prox_liquid_reflection.h"

/* Optional sparse receiver support, expressed in capture pixels. Zero pieces
 * retains the rectangular/full fallback. No new image or render target. */
#define AVFX_LP_MAX_SAMPLE_RECTS 128
typedef struct {
    int rect[4];
    unsigned count;
    int pieces[AVFX_LP_MAX_SAMPLE_RECTS][4];
} avfx_lp_sample_bounds_t;

#define AVFX_LP_MAX_GROUPS   64      /* canonical planes tracked per frame     */
#define AVFX_LP_MAX_BUDGET   4       /* planar captures per frame (quality 3)  */
#define AVFX_LP_MATCH_DOT    0.99999f
#define AVFX_LP_MATCH_DIST   0.05f   /* wu, same rule as the mirror planes    */

typedef struct {
    float normal[3];        /* receiver plane normal (unit)                */
    float dist;             /* dot(normal, point on the receiver)          */
    float area;             /* footprint weight (wu^2 or any monotonic)    */
} avfx_lp_receiver_t;

typedef struct {
    float normal[3];
    float dist;
    float score;            /* summed receiver weight                      */
    int   count;            /* receivers on this plane                     */
    int   selected;         /* within the capture budget                   */
} avfx_lp_group_t;

typedef struct {
    int groups;             /* canonical planes                            */
    int selected;           /* planes that get a planar capture            */
    int eligible;           /* receivers accepted (floor-class)            */
    int rejected;           /* receivers refused (vertical / invalid)      */
} avfx_lp_plan_t;

static inline bool avfx_lp_plane_match(const float na[3], float da,
                                       const float nb[3], float db)
{
    const float d = na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2];
    return d > AVFX_LP_MATCH_DOT && fabsf(da - db) < AVFX_LP_MATCH_DIST;
}

/* The capture budget from the consumer's scene-reflection quality (0..3):
 * 1 + quality planes, bounded.  Quality 0 still gets ONE plane so a selected
 * eligible pool can never fall back to plain pigment for lack of budget. */
static inline int avfx_lp_budget(int quality)
{
    int b = 1 + (quality < 0 ? 0 : quality);
    return b > AVFX_LP_MAX_BUDGET ? AVFX_LP_MAX_BUDGET : b;
}

static inline int avfx_lp_group_cmp_(const avfx_lp_group_t *a, const avfx_lp_group_t *b)
{
    if (a->score != b->score)
        return a->score < b->score ? 1 : -1;        /* descending score      */
    if (a->dist != b->dist)
        return a->dist < b->dist ? -1 : 1;
    for (int k = 0; k < 3; k++)
        if (a->normal[k] != b->normal[k])
            return a->normal[k] < b->normal[k] ? -1 : 1;
    return 0;
}

/* Group receivers by canonical plane and select the capture set.  The result
 * is a pure function of the receiver SET: the groups are sorted by (score,
 * dist, normal) so the emission order of the receivers cannot change which
 * planes are selected or their order.  Vertical / non-floor receivers are
 * rejected by the shared predicate before any work and never form a group. */
static inline avfx_lp_plan_t avfx_lp_plan(const avfx_lp_receiver_t *recv, int n,
                                          int budget, avfx_lp_group_t *groups,
                                          int max_groups)
{
    avfx_lp_plan_t plan = { 0, 0, 0, 0 };
    for (int i = 0; i < n; i++) {
        const avfx_lp_receiver_t *r = &recv[i];
        if (!Q2PX_PuddleReflectionReceiverEligible(r->normal) || !(r->area > 0.0f)) {
            plan.rejected++;
            continue;
        }
        plan.eligible++;
        int g = 0;
        for (; g < plan.groups; g++)
            if (avfx_lp_plane_match(r->normal, r->dist, groups[g].normal, groups[g].dist))
                break;
        if (g == plan.groups) {
            if (plan.groups >= max_groups)
                continue;                           /* bounded: extra planes stay SSR-only */
            groups[g].normal[0] = r->normal[0];
            groups[g].normal[1] = r->normal[1];
            groups[g].normal[2] = r->normal[2];
            groups[g].dist = r->dist;
            groups[g].score = 0.0f;
            groups[g].count = 0;
            groups[g].selected = 0;
            plan.groups++;
        }
        groups[g].score += r->area;
        groups[g].count++;
    }
    /* insertion sort: <= 64 entries, deterministic */
    for (int i = 1; i < plan.groups; i++) {
        avfx_lp_group_t key = groups[i];
        int j = i - 1;
        while (j >= 0 && avfx_lp_group_cmp_(&key, &groups[j]) < 0) {
            groups[j + 1] = groups[j];
            j--;
        }
        groups[j + 1] = key;
    }
    if (budget < 0) budget = 0;
    if (budget > AVFX_LP_MAX_BUDGET) budget = AVFX_LP_MAX_BUDGET;
    for (int g = 0; g < plan.groups; g++) {
        groups[g].selected = g < budget;
        if (groups[g].selected)
            plan.selected++;
    }
    return plan;
}

/* The plane a receiver belongs to, or -1 (unselected / rejected receiver). */
static inline int avfx_lp_group_of(const avfx_lp_group_t *groups, int ngroups,
                                   const float normal[3], float dist)
{
    if (!Q2PX_PuddleReflectionReceiverEligible(normal))
        return -1;
    for (int g = 0; g < ngroups; g++)
        if (avfx_lp_plane_match(normal, dist, groups[g].normal, groups[g].dist))
            return g;
    return -1;
}

/* SSR-vs-planar confidence blend.  planar_valid = 1 when this receiver's plane
 * holds a valid planar capture, ssr_alpha = the shared kernel's trace
 * confidence (0 on a strict miss, fading to 0 at the snapshot boundary).
 *   .x = SSR weight, .y = planar weight; the reflection colour is
 *   ssr * .x + planar * .y and the reflection strength scales with .x + .y.
 * With a valid planar base the total is exactly 1 for every ssr_alpha, so the
 * pool can never become plain pigment because the reflected ray is off-screen;
 * without one the total is ssr_alpha (the accepted SSR-only behaviour). */
#define AVFX_LP_BLEND_GLSL \
    "vec2 q2px_avfx_lp_blend(float planar_valid, float ssr_alpha) {\n" \
    "  float s = clamp(ssr_alpha, 0.0, 1.0);\n" \
    "  float p = clamp(planar_valid, 0.0, 1.0) * (1.0 - s);\n" \
    "  return vec2(s, p);\n" \
    "}\n"

static inline void avfx_lp_blend(float planar_valid, float ssr_alpha,
                                 float *w_ssr, float *w_planar)
{
    float s = ssr_alpha < 0.0f ? 0.0f : (ssr_alpha > 1.0f ? 1.0f : ssr_alpha);
    float v = planar_valid < 0.0f ? 0.0f : (planar_valid > 1.0f ? 1.0f : planar_valid);
    *w_ssr = s;
    *w_planar = v * (1.0f - s);
}

#endif /* AVFX_LIQUID_PLANAR_POLICY_H */
