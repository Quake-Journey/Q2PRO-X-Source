/*
Q2PRO-X 1.6 PCE-1 - model wound batching (engine-free).

The refresh gathers EVERY wound fragment of one physical actor into one
contiguous vertex block and issues ONE upload and ONE draw for it.  Before
this, each wound orphaned and uploaded the VBO and issued one draw per
fragment: 70-98 wounds x 24 fragments = up to 2,352 draws per actor per view,
outside every Contact timer (Codex review 2026-08-29 section 1.3).

The geometry source is a callback so the fixture proves the shipped batcher
with synthetic triangles.  A wound whose anchor failed is REFUSED (counted),
never drawn as model triangle 0; mesh / triangle / fragment indices are
bounds-checked by the source before any model array access.
*/
#ifndef AVFX_CONTACT_WOUND_BATCH_H
#define AVFX_CONTACT_WOUND_BATCH_H

#include <stdint.h>
#include <stdbool.h>

#define CC_WOUND_FLOATS            19   /* == AVFX_CC_FAN_FLOATS (asserted)   */
#define CC_WOUND_MAX_FRAGMENTS     24   /* == R_AVFX_CONTACT_WOUND_FRAGMENTS  */

typedef struct {
    int      entity_number;
    bool     anchored;          /* false = failed resolver: refused          */
    int      fragment_count;    /* bounds-checked against MAX_FRAGMENTS      */
    float    origin[3];
    float    axis[3][3];        /* AnglesToAxis of the entity angles         */
    uint8_t  rgba[4];
    uint32_t seed;
    float    age;
} cc_wound_batch_item_t;

/* Model-space triangle of fragment `fragment` of the wound, or false when the
 * index is out of range for the model (the source performs the bounds check
 * against the real mesh). */
typedef bool (*cc_wound_tri_fn)(void *ctx, const cc_wound_batch_item_t *w,
                                int fragment, float out_local[3][3]);

typedef struct {
    int      verts;             /* floats written = verts * CC_WOUND_FLOATS   */
    int      triangles;
    int      wounds_drawn;      /* wounds that contributed >= 1 triangle      */
    int      wounds_refused;    /* anchored == false                          */
    int      fragments_skipped; /* source rejected the index                  */
    int      uploads;           /* GL uploads the plan needs: 0 or 1          */
    int      draws;             /* GL draw calls the plan needs: 0 or 1       */
} cc_wound_batch_plan_t;

/* Gather the wounds of `entity_number` into `dst` (capacity `max_verts`
 * vertices).  Returns the plan; verts == 0 means nothing to draw. */
cc_wound_batch_plan_t cc_wound_batch_build(const cc_wound_batch_item_t *wounds,
                                           int wound_count, int entity_number,
                                           cc_wound_tri_fn tri, void *ctx,
                                           float *dst, int max_verts);

#endif /* AVFX_CONTACT_WOUND_BATCH_H */
