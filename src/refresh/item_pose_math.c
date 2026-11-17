/*
 * Item animation: the pure pose math — see item_pose_math.h.
 *
 * Cycle: rest -> eased ascent with mild squash -> apex hold -> accelerating
 * descent with stretch -> brief landing squash -> damped wobble -> rest.  Lift
 * and scale are continuous everywhere; every scale bump is a sin^2 pulse, so
 * the scale also starts and ends each phase with zero rate (no size jumps).
 */

#include <math.h>

#include "refresh/item_pose_math.h"

#define IP_PI   3.14159265358979323846

static const item_pose_params_t ip_defaults = {
    .amount = 0, .height = 1,
    .rise = 0.25f, .apex = 0.08f, .fall = 0.20f, .settle = 0.50f, .rest = 2.0f,
    .rise_squash = 0.06f, .fall_stretch = 0.08f, .land_squash = 0.12f,
    .wobble = 0.03f, .wobble_hz = 3, .damping = 6,
};

static float ip_clamp(float v, float lo, float hi, float def)
{
    if (!isfinite(v))
        return def;
    return v < lo ? lo : v > hi ? hi : v;
}

void ItemPose_ClampParams(item_pose_params_t *p)
{
    const item_pose_params_t *d = &ip_defaults;

    p->amount       = ip_clamp(p->amount,       0,     1,     d->amount);
    p->height       = ip_clamp(p->height,       0,     ITEM_POSE_MAX_LIFT, d->height);
    p->rise         = ip_clamp(p->rise,         0.10f, 1.0f,  d->rise);
    p->apex         = ip_clamp(p->apex,         0,     0.5f,  d->apex);
    p->fall         = ip_clamp(p->fall,         0.10f, 1.0f,  d->fall);
    p->settle       = ip_clamp(p->settle,       0.15f, 2.0f,  d->settle);
    p->rest         = ip_clamp(p->rest,         0.25f, 10.0f, d->rest);
    p->rise_squash  = ip_clamp(p->rise_squash,  0,     0.15f, d->rise_squash);
    p->fall_stretch = ip_clamp(p->fall_stretch, 0,     0.15f, d->fall_stretch);
    p->land_squash  = ip_clamp(p->land_squash,  0,     0.20f, d->land_squash);
    p->wobble       = ip_clamp(p->wobble,       0,     0.08f, d->wobble);
    p->wobble_hz    = ip_clamp(p->wobble_hz,    1,     6,     d->wobble_hz);
    p->damping      = ip_clamp(p->damping,      2,     12,    d->damping);
}

float ItemPose_Period(const item_pose_params_t *p)
{
    return p->rise + p->apex + p->fall + p->settle + p->rest;
}

static double ip_smooth(double x)            /* 0..1, zero rate at both ends */
{
    return x * x * (3 - 2 * x);
}

static double ip_pulse(double x)             /* sin^2 bump on 0..1 */
{
    double s = sin(IP_PI * x);
    return s * s;
}

/* The landing squash takes the first part of the settle phase. */
static double ip_land_time(const item_pose_params_t *p)
{
    double t = 0.4 * p->settle;
    return t < 0.12 ? t : 0.12;
}

void ItemPose_Shape(const item_pose_params_t *p, double t, item_pose_shape_t *out)
{
    const double period = ItemPose_Period(p);
    double u, x;

    out->lift01 = 0;
    out->deform = 0;
    if (!(period > 0) || !isfinite(t))
        return;
    u = fmod(t, period);
    if (u < 0)
        u += period;

    if (u < p->rise) {                          /* eased ascent, mild squash */
        x = u / p->rise;
        out->lift01 = (float)ip_smooth(x);
        out->deform = (float)(-p->rise_squash * ip_pulse(x));
        return;
    }
    u -= p->rise;
    if (u < p->apex) {                          /* hold at the top */
        out->lift01 = 1;
        return;
    }
    u -= p->apex;
    if (u < p->fall) {                          /* accelerating, stretched descent */
        x = u / p->fall;
        out->lift01 = (float)(1 - x * x);
        out->deform = (float)(p->fall_stretch * ip_pulse(x));
        return;
    }
    u -= p->fall;
    if (u < p->settle) {                        /* landing squash, then damped wobble */
        const double land = ip_land_time(p);
        double squash = u < land ? p->land_squash * ip_pulse(u / land) : 0;
        double in = u < land ? ip_smooth(u / land) : 1;
        double fade = 1 - ip_smooth(u / p->settle);
        double wob = p->wobble * exp(-p->damping * u)
                   * sin(2 * IP_PI * p->wobble_hz * u) * in * fade;
        out->deform = (float)(wob - squash);
        return;
    }
    /* rest: ordinary pose */
}

void ItemPose_DeformRange(const item_pose_params_t *p, float *stretch, float *squash)
{
    /* Bounds of the phases above: the wobble term never exceeds `wobble`, and
     * during the landing squash it can add to it. */
    float s = p->fall_stretch > p->wobble ? p->fall_stretch : p->wobble;
    float q = p->land_squash + p->wobble;

    if (p->rise_squash > q)
        q = p->rise_squash;
    *stretch = s;
    *squash = q;
}

float ItemPose_SafeAmount(float amount, float height, float stretch, float squash,
                          float radius, float top)
{
    float a = amount;

    if (!(a > 0))
        return 0;
    if (height > ITEM_POSE_MAX_LIFT)
        height = ITEM_POSE_MAX_LIFT;
    /* Top face: lift plus stretch about the lowest point, both at their maxima
     * (they need not coincide, so this over-estimates). */
    if (height + stretch * top > 0) {
        float lim = ITEM_POSE_MAX_TOP / (height + stretch * top);
        if (a > lim)
            a = lim;
    }
    /* Sides: squash widens by 1/sqrt(1 - a * squash). */
    if (squash > 0 && radius > 0) {
        float g = 1 + ITEM_POSE_MAX_SIDE / radius;
        float lim = (1 - 1 / (g * g)) / squash;
        if (a > lim)
            a = lim;
    }
    /* The bottom face never moves: the pivot is the lowest point, lift >= 0. */
    return a > 0 ? a : 0;
}

void ItemPose_Extent(float amount, float height, float stretch, float squash,
                     float radius, float top, float *up, float *side)
{
    float a = amount > 0 ? amount : 0;

    if (height > ITEM_POSE_MAX_LIFT)
        height = ITEM_POSE_MAX_LIFT;
    *up = a * (height + stretch * top);
    *side = (a * squash < 1) ? (1 / sqrtf(1 - a * squash) - 1) * radius : radius;
}
