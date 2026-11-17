/* Exercise the production pose math behind cl_item_jelly_* (src/refresh/item_pose_math.c):
 * every full cycle at the minimum, default and maximum settings and on a grid
 * of random settings is sampled densely and must keep
 *   - lift in [0, 1] of the height, the scale positive and finite;
 *   - lift and scale continuous (no step larger than the slope bound allows);
 *   - the scale inside the range ItemPose_DeformRange promises;
 *   - with ItemPose_SafeAmount, the sides within ITEM_POSE_MAX_SIDE and the top
 *     within ITEM_POSE_MAX_TOP of the ordinary model, the lift within
 *     ITEM_POSE_MAX_LIFT, and the pose inside ItemPose_Extent (the envelope the
 *     visibility guard checks);
 *   - volume (h*h*v == 1);
 * and clamping must turn NaN/Inf/out-of-range input into finite in-range values.
 * Prints one JSON summary line; exit code 0 only when every check holds. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../inc/refresh/item_pose_math.h"

static int fails;
static double worst_top, worst_side, worst_step_lift, worst_step_scale;
static long samples;

#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static void run_cycle(const char *name, item_pose_params_t p, float radius, float top)
{
    float stretch, squash, a, up, side;
    double period, dt, prev_lift = 0, prev_v = 1;

    ItemPose_ClampParams(&p);
    ItemPose_DeformRange(&p, &stretch, &squash);
    a = ItemPose_SafeAmount(p.amount, p.height, stretch, squash, radius, top);
    ItemPose_Extent(a, p.height, stretch, squash, radius, top, &up, &side);
    CHECK(a >= 0 && a <= p.amount + 1e-6f, "%s: safe amount %g outside [0, %g]", name, a, p.amount);
    period = ItemPose_Period(&p);
    CHECK(period > 0 && isfinite(period), "%s: period %g", name, period);
    dt = 1.0 / 2000;                                   /* 0.5 ms */
    for (double t = -period; t <= 2 * period; t += dt) {
        item_pose_shape_t s;
        double lift, v, h, top_out, side_out;

        ItemPose_Shape(&p, t, &s);
        samples++;
        CHECK(isfinite(s.lift01) && s.lift01 >= -1e-6f && s.lift01 <= 1 + 1e-6f,
              "%s t=%.4f: lift01 %g", name, t, s.lift01);
        CHECK(s.deform <= stretch + 1e-6f && s.deform >= -squash - 1e-6f,
              "%s t=%.4f: deform %g outside [-%g, %g]", name, t, s.deform, squash, stretch);
        lift = a * p.height * s.lift01;
        v = 1 + a * s.deform;
        CHECK(v > 0 && isfinite(v), "%s t=%.4f: scale %g", name, t, v);
        h = 1 / sqrt(v);
        CHECK(fabs(h * h * v - 1) < 1e-5, "%s: volume", name);
        CHECK(lift <= ITEM_POSE_MAX_LIFT + 1e-5, "%s t=%.4f: lift %g", name, t, lift);
        top_out = lift + (v - 1) * top;                /* pivot at the lowest point */
        side_out = (h - 1) * radius;
        if (top_out > worst_top) worst_top = top_out;
        if (side_out > worst_side) worst_side = side_out;
        CHECK(top_out <= ITEM_POSE_MAX_TOP + 1e-4 && side_out <= ITEM_POSE_MAX_SIDE + 1e-4,
              "%s t=%.4f: expansion top %g side %g (r %g top %g)", name, t, top_out, side_out, radius, top);
        CHECK(top_out <= up + 1e-4 && side_out <= side + 1e-4,
              "%s t=%.4f: pose outside its envelope: top %g > %g or side %g > %g", name, t, top_out, up,
              side_out, side);
        if (t > -period) {
            double dl = fabs(lift - prev_lift), dv = fabs(v - prev_v);
            if (dl > worst_step_lift) worst_step_lift = dl;
            if (dv > worst_step_scale) worst_step_scale = dv;
            /* Fastest legal slope: lift 2 units over 0.1 s fall (x^2: 2/0.1 per s),
             * scale pulses 0.28 over 0.06 s land squash (pi/0.06 per s). */
            CHECK(dl <= 2 * ITEM_POSE_MAX_LIFT / 0.10 * dt * 1.01 + 1e-6, "%s t=%.4f: lift step %g", name, t, dl);
            CHECK(dv <= 0.30 * 3.1416 / 0.06 * dt * 1.01 + 0.08 * 2 * 3.1416 * 6 * dt + 1e-6,
                  "%s t=%.4f: scale step %g", name, t, dv);
        }
        prev_lift = lift;
        prev_v = v;
    }
}

static item_pose_params_t P(float a, float h, float r, float ap, float f, float se, float re,
                            float rs, float fs, float ls, float w, float hz, float d)
{
    item_pose_params_t p = { a, h, r, ap, f, se, re, rs, fs, ls, w, hz, d };
    return p;
}

int main(void)
{
    const float radii[] = { 2, 8, 15, 20, 30, 48 }, tops[] = { 2, 10, 20, 30, 56 };
    item_pose_params_t sets[3] = {
        P(1, 0, 0.10f, 0, 0.10f, 0.15f, 0.25f, 0, 0, 0, 0, 1, 2),                       /* minimum */
        P(1, 1, 0.25f, 0.08f, 0.20f, 0.50f, 2.0f, 0.06f, 0.08f, 0.12f, 0.03f, 3, 6),    /* default, amount 1 */
        P(1, 10, 1.0f, 0.5f, 1.0f, 2.0f, 10, 0.15f, 0.15f, 0.20f, 0.08f, 6, 12),         /* maximum */
    };
    const char *names[3] = { "min", "default", "max" };

    for (int i = 0; i < 3; i++)
        for (unsigned r = 0; r < sizeof(radii) / sizeof(radii[0]); r++)
            for (unsigned k = 0; k < sizeof(tops) / sizeof(tops[0]); k++)
                run_cycle(names[i], sets[i], radii[r], tops[k]);

    /* Extreme corners that the bounds analysis cares about. */
    run_cycle("fast-max", P(1, 10, 0.10f, 0, 0.10f, 0.15f, 0.25f, 0.15f, 0.15f, 0.20f, 0.08f, 6, 2), 30, 40);

    srand(12345);
    for (int n = 0; n < 200; n++) {
#define RF(lo, hi) ((lo) + ((hi) - (lo)) * (rand() / (float)RAND_MAX))
        item_pose_params_t p = P(RF(0, 1), RF(0, 10), RF(0.1f, 1), RF(0, 0.5f), RF(0.1f, 1), RF(0.15f, 2),
                                 RF(0.25f, 10), RF(0, 0.15f), RF(0, 0.15f), RF(0, 0.2f), RF(0, 0.08f),
                                 RF(1, 6), RF(2, 12));
        run_cycle("random", p, RF(1, 48), RF(1, 60));
    }

    /* Clamping of invalid input. */
    {
        item_pose_params_t p = P(NAN, INFINITY, -1, NAN, 99, -INFINITY, 0, 1, -1, NAN, 5, 0, 100);
        ItemPose_ClampParams(&p);
        const float *f = &p.amount;
        for (int i = 0; i < 13; i++)
            CHECK(isfinite(f[i]), "clamp: field %d not finite", i);
        CHECK(p.amount == 0 && p.height == 1 && p.rise == 0.10f && p.apex == 0.08f && p.fall == 1.0f
              && p.settle == 0.50f && p.rest == 0.25f && p.rise_squash == 0.15f && p.fall_stretch == 0
              && p.land_squash == 0.12f && p.wobble == 0.08f && p.wobble_hz == 1 && p.damping == 12,
              "clamp: unexpected values");
    }
    /* Amount 0 is the ordinary pose. */
    {
        item_pose_params_t p = sets[1];
        p.amount = 0;
        CHECK(ItemPose_SafeAmount(p.amount, p.height, 0.1f, 0.1f, 10, 10) == 0, "amount 0 not off");
    }

    printf("{\"samples\": %ld, \"worst_top\": %.4f, \"worst_side\": %.4f, \"worst_lift_step\": %.5f, "
           "\"worst_scale_step\": %.5f, \"failures\": %d}\n",
           samples, worst_top, worst_side, worst_step_lift, worst_step_scale, fails);
    return fails ? 1 : 0;
}
