/* Q2PRO-X 1.6 PCE-1 - model wound batching (see the header). */
#include "avfx_contact_wound_batch.h"
#include <math.h>
#include <string.h>

static void v_sub_(const float *a, const float *b, float *o)
{ o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2]; }
static void v_cross_(const float *a, const float *b, float *o)
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
static float v_norm_(float *v)
{
    const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0.0f) { v[0] /= l; v[1] /= l; v[2] /= l; }
    return l;
}
static float v_dot_(const float *a, const float *b)
{ return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* A perpendicular to `n` (the MakeNormalVectors fallback). */
static void v_perp_(const float *n, float *u)
{
    float t[3] = { 0.0f, 0.0f, 1.0f };
    if (fabsf(n[2]) > 0.9f) { t[0] = 1.0f; t[2] = 0.0f; }
    v_cross_(n, t, u);
    v_norm_(u);
}

cc_wound_batch_plan_t cc_wound_batch_build(const cc_wound_batch_item_t *wounds,
                                           int wound_count, int entity_number,
                                           cc_wound_tri_fn tri, void *ctx,
                                           float *dst, int max_verts)
{
    cc_wound_batch_plan_t plan;
    static const float st[3][2] = { {0.5f, 0.5f}, {0.0f, 1.0f}, {1.0f, 1.0f} };
    memset(&plan, 0, sizeof(plan));

    for (int i = 0; i < wound_count; i++) {
        const cc_wound_batch_item_t *w = &wounds[i];
        int contributed = 0;
        if (w->entity_number != entity_number)
            continue;
        if (!w->anchored) {
            plan.wounds_refused++;
            continue;
        }
        const int count = w->fragment_count < CC_WOUND_MAX_FRAGMENTS
                        ? w->fragment_count : CC_WOUND_MAX_FRAGMENTS;
        for (int f = 0; f < count; f++) {
            float local[3][3], world[3][3];
            if (plan.verts + 3 > max_verts)
                break;
            if (!tri(ctx, w, f, local)) {
                plan.fragments_skipped++;
                continue;
            }
            for (int k = 0; k < 3; k++) {
                float p[3] = { local[k][0], local[k][1], local[k][2] + 0.35f };
                world[k][0] = v_dot_(p, w->axis[0]) + w->origin[0];
                world[k][1] = v_dot_(p, w->axis[1]) + w->origin[1];
                world[k][2] = v_dot_(p, w->axis[2]) + w->origin[2];
            }
            float eu[3], ev[3], n[3], au[3];
            v_sub_(world[1], world[0], eu);
            v_sub_(world[2], world[0], ev);
            v_cross_(eu, ev, n);
            if (v_norm_(n) < 0.001f) { n[0] = 0.0f; n[1] = 0.0f; n[2] = 1.0f; }
            au[0] = eu[0]; au[1] = eu[1]; au[2] = eu[2];
            if (v_norm_(au) < 0.001f)
                v_perp_(n, au);
            float *o = dst + (size_t)plan.verts * CC_WOUND_FLOATS;
            for (int k = 0; k < 3; k++, o += CC_WOUND_FLOATS) {
                o[0] = world[k][0]; o[1] = world[k][1]; o[2] = world[k][2];
                o[3] = st[k][0];    o[4] = st[k][1];
                o[5] = w->rgba[0] / 255.0f; o[6] = w->rgba[1] / 255.0f;
                o[7] = w->rgba[2] / 255.0f; o[8] = w->rgba[3] / 255.0f;
                o[9] = (float)(w->seed % 16u);
                o[10] = w->age;
                o[11] = 1.0f;
                o[12] = (float)(w->seed & 0xFFFFu);
                o[13] = n[0]; o[14] = n[1]; o[15] = n[2];
                o[16] = au[0]; o[17] = au[1]; o[18] = au[2];
            }
            plan.verts += 3;
            plan.triangles++;
            contributed++;
        }
        if (contributed)
            plan.wounds_drawn++;
    }
    if (plan.verts > 0) {
        plan.uploads = 1;
        plan.draws = 1;
    }
    return plan;
}
