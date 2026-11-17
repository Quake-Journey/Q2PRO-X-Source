/*
 * Item animation (cl_item_jelly_*, «Анимация предметов»): the pure pose math.
 *
 * Shared by the client, which evaluates the hop cycle of a pickup from the
 * presentation clock, and the refresh, which turns that candidate into the one
 * final pose after measuring the model it really draws.  No globals, clock,
 * randomness or engine state: equal inputs give equal poses, so every pass and
 * every copy of an item that carries the same candidate draws the same shape.
 *
 * The pose is a world-up lift plus a vertical scale `v` about the model's lowest
 * point, with the horizontal scale 1/sqrt(v) (volume kept).  Rotation and the
 * ordinary item scale are not touched.
 */
#ifndef REFRESH_ITEM_POSE_MATH_H
#define REFRESH_ITEM_POSE_MATH_H

/* Hard safety bounds of this feature; not user options.  The lift limit was
 * raised from 2 to 10 by the PO (2026-11-01: "подъём на 2 — ни о чём"). */
#define ITEM_POSE_MAX_LIFT          10.0f   /* world units */
#define ITEM_POSE_MAX_SIDE          2.0f    /* sideways growth per side beyond the ordinary model */
#define ITEM_POSE_MAX_TOP           (ITEM_POSE_MAX_LIFT + 4.0f)  /* upward: the lift plus stretch room */

typedef struct {
    float amount;           /* 0..1; 0 = this category is off */
    float height;           /* requested rise of the resting pivot, 0..2 */
    float rise, apex, fall, settle, rest;   /* phase durations, seconds */
    float rise_squash;      /* 0..0.15 */
    float fall_stretch;     /* 0..0.15 */
    float land_squash;      /* 0..0.20 */
    float wobble;           /* 0..0.08 */
    float wobble_hz;        /* 1..6 */
    float damping;          /* 2..12 per second */
} item_pose_params_t;

/* The cycle at full amount: lift as a share of `height`, and the vertical
 * scale change (scale = 1 + amount * deform). */
typedef struct {
    float lift01;
    float deform;
} item_pose_shape_t;

/* Finite values inside the documented ranges; invalid input takes the default. */
void  ItemPose_ClampParams(item_pose_params_t *p);
float ItemPose_Period(const item_pose_params_t *p);
/* `t` is a time on the presentation clock in seconds, phase already added. */
void  ItemPose_Shape(const item_pose_params_t *p, double t, item_pose_shape_t *out);
/* Largest stretch and squash the cycle can reach at amount 1 (both >= 0). */
void  ItemPose_DeformRange(const item_pose_params_t *p, float *stretch, float *squash);
/* The amount reduced so that, for an ordinary model of horizontal radius
 * `radius` about its origin and height `top` above its lowest point (world
 * units), the animated model never grows more than ITEM_POSE_MAX_SIDE beyond
 * the ordinary model sideways or ITEM_POSE_MAX_TOP upward at any time of the
 * cycle; it never moves down.  Lift and shape shrink together. */
float ItemPose_SafeAmount(float amount, float height, float stretch, float squash,
                          float radius, float top);
/* The largest growth of that model over the whole cycle at `amount`: upward
 * (lift plus stretch) and sideways (squash widening), in world units.  The
 * visibility guard checks exactly this envelope. */
void  ItemPose_Extent(float amount, float height, float stretch, float squash,
                      float radius, float top, float *up, float *side);

#endif
