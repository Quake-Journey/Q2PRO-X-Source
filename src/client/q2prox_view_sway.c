/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA.
*/

/* ==========================================================================
 * Q2PRO-X 1.5 - the movement sway inside kick_angles, removed on the client
 * ==========================================================================
 *
 * cl_viewbob already takes the vertical bounce out of viewoffset[2].  The
 * angular half of the same effect arrives inside player_state_t.kick_angles,
 * and the old comment in entities.c said it could not be separated there
 * because weapon kick and damage kick are mixed into the same vector.
 *
 * That was the wrong way round.  Nothing has to be recognised in the sum.
 * Five things add into kick_angles (p_view.c, SV_CalcViewOffset):
 *
 *   1  weapon kick      - one server frame, cleared at the end of every frame
 *   2  damage kick      - decays over DAMAGE_TIME (0.5 s)
 *   3  fall kick        - decays over FALL_TIME (0.3 s)
 *   4  lean by velocity - DotProduct(velocity, forward) * run_pitch
 *                         DotProduct(velocity, right)   * run_roll
 *   5  bob              - bobfracsin * bob_pitch * xyspeed   (x6 when ducked)
 *                       +- bobfracsin * bob_roll  * xyspeed   (sign by bobcycle)
 *
 * 4 and 5 are functions of the player's OWN movement, and every input is
 * already here: the velocity the server used arrives in ps.pmove.velocity, the
 * angles it used are the ones we sent in the command it acknowledged, and the
 * bob phase is an accumulator driven by nothing but speed and ground contact:
 *
 *     xyspeed < 5        -> bobmove = 0 AND bobtime = 0   (reset)
 *     airborne           -> bobmove = 0                   (frozen, not reset)
 *     xyspeed > 210      -> bobmove = 0.25
 *     xyspeed > 100      -> bobmove = 0.125
 *     otherwise          -> bobmove = 0.0625
 *     bobtime += bobmove;  sampled x4 while ducked
 *
 * That advances exactly once per server frame, and exactly one player state
 * arrives per server frame, so the phase is reproduced rather than guessed.
 *
 * So the client computes 4 and 5 itself and subtracts them.  It never has to
 * decide which part of an observed vector was sway - which is why the PO's
 * objection does not bite: "перемещения всегда чередуются с параллельной
 * стрельбой", and it does not matter, because firing changes what arrives, not
 * what we compute.  Subtraction runs 100% of the time, in a firefight as much
 * as in an empty corridor.
 *
 * The server's five scalars are not sent - they are plain game cvars with no
 * flags (g_main.c) - so they are measured.  With the bob phase known the model
 * is linear with two regressors per axis, and the fit is a running 2x2 normal
 * equation with a forgetting factor.  While running steadily the lean term is
 * near constant and the bob term oscillates, which is about as well conditioned
 * as a two-parameter fit ever gets: a couple of steps is enough.
 *
 * Frames where 1-3 are active are simply not learned from.  Weapon kick lasts
 * a single frame, damage 0.5 s and fall 0.3 s, and the client knows when it
 * fired, when it landed and when its health or armour dropped.  A residual
 * check catches whatever the guards miss.  None of this gates the SUBTRACTION,
 * only the measurement, and clean frames arrive on their own.
 *
 * Deliberately untouched: 1, 2 and 3.  They carry information - you were hit,
 * you fell, you fired - and removing those is what cl_kickangles 0 does and why
 * it is CVAR_CHEAT.  This removes only what the player already knows, his own
 * movement.
 */

#include "client.h"
#include "server_timing.h"

extern cvar_t *cl_viewbob;
/* The angular half IS part of cl_viewbob now.  He tried it on his own server -
 * "cl_viewsway 1 помогает" - and asked for it to become the same switch as the
 * vertical bounce, which is also what he has always said about settings: one
 * control, not two for one effect.  cl_viewsway remains only as a diagnostic
 * override, defaulting to "follow cl_viewbob". */
cvar_t *cl_viewsway;

/* ------------------------------------------------------------------------ */
/* Reconstruction of the server's bob accumulator.                           */

#define SWAY_STILL_SPEED    5.0f    /* p_view.c: below this bobtime resets   */

static float    sway_bobtime;
static unsigned sway_last_framenum;
static bool     sway_have_frame;
/* Beta12.1: the server time of the last observed frame, and the forgetting
 * factor / sample weight for the current one.  The fit keeps the same
 * memory in SECONDS at any snapshot rate; at 10 Hz both are exactly the
 * old per-frame values. */
static int      sway_last_time;
static double   sway_lambda_now = 0.999;
static double   sway_weight_now = 1.0;

/* ------------------------------------------------------------------------ */
/* Per-frame results, kept so the two states the view lerps between can each  */
/* be corrected with the sway that belongs to them.                          */

#define SWAY_RING       16
#define SWAY_RING_MASK  (SWAY_RING - 1)

typedef struct {
    unsigned    number;
    bool        valid;
    bool        guarded;    /* a weapon, damage or fall kick was live here   */
    float       pitch;
    float       roll;
} sway_frame_t;

static sway_frame_t sway_ring[SWAY_RING];

/* ------------------------------------------------------------------------ */
/* The fit.  Two regressors per axis; a forgetting factor so a server that
 * changes run_roll mid-map is followed instead of averaged with its own past. */

/* A hundred samples of memory made the answer depend on what the player
 * happened to be doing in the last ten seconds: two runs on the same server
 * produced 0.00492 and 0.00511 for run_roll, and the second left a visible
 * step behind.  These are server cvars - they do not move during a map - so
 * the memory is long, and the rebuild below is what handles the rare server
 * that does change them. */
#define SWAY_LAMBDA     0.999   /* ~100 s of memory at 10 Hz                 */
#define SWAY_MIN_N      8       /* never solve off fewer samples than this   */
/* Half a second of movement, which is what it takes to tell a right guess from
 * a wrong one against a signal this size. */
#define SWAY_PRIOR_MIN_N 4
#define SWAY_MAX_R2     0.95    /* above this the two regressors say the same
                                 * thing and the split between them is noise  */
/* The server's scalars are small: stock is 0.002 for three of them and 0.005
 * for run_roll.  Ten times the loosest of those is already a view that would
 * throw itself at the ceiling, so a solve landing outside this is a failed
 * solve and not a measurement. */
#define SWAY_MAX_COEF   0.05
/* Mean square of a regressor below which it is not movement, just noise:
 * twenty units per second of speed, squared. */
#define SWAY_MIN_ENERGY 400.0

/* Doubles.  aa*bb reaches 1e13 in normal play and the determinant is the
 * difference of two numbers that size; in float that subtraction has no
 * significant digits left, which is how the roll axis solved to -43036. */
/* id's shipped values (g_main.c: run_pitch 0.002, run_roll 0.005,
 * bob_pitch 0.002, bob_roll 0.002).  Used as the starting point, never as an
 * answer: the first samples of real movement move them, and the trust gate
 * still refuses to subtract anything until a real signal has been seen. */
#define SWAY_PRIOR_RUN_PITCH    0.002
#define SWAY_PRIOR_BOB_PITCH    0.002
#define SWAY_PRIOR_RUN_ROLL     0.005
#define SWAY_PRIOR_BOB_ROLL     0.002

typedef struct {
    double  n;          /* effective sample count                            */
    double  aa, ab, bb; /* normal equations                                  */
    double  ay, by;
    double  ca, cb;     /* solved coefficients: a = lean, b = bob            */
    bool    known_a, known_b;
    double  res2;       /* running mean square residual                      */
    double  sig2;       /* running mean square of the observation            */
    double  settled;    /* samples since this axis last had to be rebuilt    */
    bool    proven;     /* has beaten doing nothing, on real signal          */
    bool    from_prior; /* still sitting on the shipped guess                */
    bool    prior_spent;/* the guess was torn down once; do not offer it again */
    int     bad_streak; /* consecutive samples where it made things worse    */
    int     good_streak;/* consecutive samples where it beat doing nothing   */
    double  abs_y;      /* short average of |wire value|                     */
    double  abs_r;      /* short average of |what is left after subtracting| */
} sway_axis_t;

/* Seat an axis on the shipped values.  known_a/known_b are set so the very
 * first frame with real signal already predicts something sensible; `settled`
 * stays at zero, so the trust gate still has to be earned. */
static void sway_axis_seed(sway_axis_t *f, double run, double bob)
{
    if (f->prior_spent)
        return;
    f->ca = run;
    f->cb = bob;
    f->known_a = f->known_b = true;
    f->from_prior = true;
}

/* Below this there is nothing to judge: the wire quantises kick_angles to a
 * quarter of a degree, so a mean square smaller than half a step is noise, and
 * comparing two such numbers is how a good model kept being torn down - his
 * session rebuilt five times and the sway came back each time. */
#define SWAY_JUDGE_FLOOR    0.03
/* One bad sample is a kick we did not model.  A dozen in a row is a wrong
 * model. */
#define SWAY_BAD_STREAK     12

static sway_axis_t sway_pitch_fit;
static sway_axis_t sway_roll_fit;

/* ------------------------------------------------------------------------ */
/* The bob phase, tracked rather than trusted.
 *
 * bobtime is reconstructed by integration, and the client freezes it on
 * PMF_ON_GROUND out of the player state while the server freezes it on its own
 * groundentity.  One frame where those disagree - a stair, a ledge, a dropped
 * packet - leaves a permanent offset until the next full stop, and a sinusoid
 * fitted at the wrong phase correlates with nothing, which is why the roll bob
 * kept fitting at 0.0008 against a stock 0.002 and a third of the tilt stayed
 * on screen.
 *
 * Fitting sin AND cos removes the assumption entirely: their ratio IS the
 * phase, and it is measured every sample along with the amplitude. */
static bool sway_plausible(double c);

typedef struct {
    double  ss, sc, cc;     /* normal equations for the quadrature pair      */
    double  sy, cy;
    double  a, b;           /* amplitude split between sin and cos          */
    bool    known;
} sway_quad_t;

static sway_quad_t sway_roll_quad;
/* The pitch's own tracker.  It refines the term the axis already fits rather
 * than replacing it, because the rectified wave is not a pure sinusoid - the
 * pair only has to carry the part a wrong phase costs. */
static sway_quad_t sway_pitch_quad;

/* Energy below which a regressor is not movement.  The pair carries xyspeed, so
 * this is the same scale as SWAY_MIN_ENERGY. */
#define SWAY_QUAD_MIN_ENERGY    400.0

static void sway_quad_reset(sway_quad_t *q)
{
    memset(q, 0, sizeof(*q));
    /* Start on the shipped amplitude with no phase offset - the same reasoning
     * as the axis prior, and for the same reason: zero is not the best guess
     * available. */
    q->a = SWAY_PRIOR_BOB_ROLL;
    q->b = 0.0;
    q->known = true;
}

/* The pitch tracker corrects an existing fit, so it starts at nothing: with the
 * phase already right there is nothing for it to add. */
static void sway_quad_reset_zero(sway_quad_t *q)
{
    memset(q, 0, sizeof(*q));
    q->known = true;
}

static void sway_quad_add(sway_quad_t *q, double s, double c, double y)
{
    q->ss = q->ss * sway_lambda_now + sway_weight_now * s * s;
    q->sc = q->sc * sway_lambda_now + sway_weight_now * s * c;
    q->cc = q->cc * sway_lambda_now + sway_weight_now * c * c;
    q->sy = q->sy * sway_lambda_now + sway_weight_now * s * y;
    q->cy = q->cy * sway_lambda_now + sway_weight_now * c * y;

    double det = q->ss * q->cc - q->sc * q->sc;
    if (q->ss < SWAY_QUAD_MIN_ENERGY || q->cc < SWAY_QUAD_MIN_ENERGY)
        return;                 /* not enough movement to place a phase */
    if (fabs(det) < 1e-6)
        return;
    double a = (q->cc * q->sy - q->sc * q->cy) / det;
    double b = (q->ss * q->cy - q->sc * q->sy) / det;
    /* The same plausibility bound the axes use: the amplitude of a real server
     * scalar, not a failed solve. */
    if (!sway_plausible(a) || !sway_plausible(b))
        return;
    q->a = a;
    q->b = b;
    q->known = true;
}

static float sway_quad_predict(const sway_quad_t *q, double s, double c)
{
    if (!q->known)
        return 0.0f;
    return (float)(q->a * s + q->b * c);
}

/* ------------------------------------------------------------------------ */
/* Guards.  These do not gate the subtraction, only what we learn from.       */

static unsigned sway_guard_until;
static int      sway_prev_health;
static int      sway_prev_armor;
static bool     sway_prev_onground;
/* The downward speed on the previous frame, because whether a landing produced
 * a kick at all is decided by that and nothing else. */
static float    sway_prev_vz;
static bool     sway_prev_stats_valid;

static unsigned sway_samples_used;
static unsigned sway_samples_skipped;
static unsigned sway_rebuilds;
/* The command the server had acknowledged at the previous snapshot, so
 * the fire guard can ask about the frame being learned rather than about
 * whatever we have sent since. */
static unsigned sway_prev_ack_cmd;
static bool     sway_have_prev_ack;
/* Server frames that never arrived; the phase was stepped through them on a
 * guess, so the samples nearby are not trusted for learning. */
static unsigned sway_frame_gaps;
/* Why a sample was not learned from.  "It warms up slowly" is not a diagnosis;
 * these say which guard is actually spending the time. */
static unsigned sway_skip_damage, sway_skip_fall, sway_skip_fire;
static unsigned sway_skip_gap, sway_skip_state, sway_skip_angles;
static unsigned sway_skip_residual;

void Q2PX_ViewSway_Reset(void)
{
    sway_bobtime = 0;
    sway_last_framenum = 0;
    sway_last_time = 0;
    sway_have_frame = false;
    sway_lambda_now = SWAY_LAMBDA;
    sway_weight_now = 1.0;
    memset(sway_ring, 0, sizeof(sway_ring));
    memset(&sway_pitch_fit, 0, sizeof(sway_pitch_fit));
    memset(&sway_roll_fit, 0, sizeof(sway_roll_fit));
    sway_axis_seed(&sway_pitch_fit, SWAY_PRIOR_RUN_PITCH, SWAY_PRIOR_BOB_PITCH);
    sway_axis_seed(&sway_roll_fit, SWAY_PRIOR_RUN_ROLL, SWAY_PRIOR_BOB_ROLL);
    sway_quad_reset(&sway_roll_quad);
    sway_quad_reset_zero(&sway_pitch_quad);
    sway_guard_until = 0;
    sway_prev_stats_valid = false;
    sway_prev_onground = false;
    sway_prev_vz = 0.0f;
    sway_prev_health = 0;
    sway_prev_armor = 0;
    sway_samples_used = 0;
    sway_samples_skipped = 0;
    sway_rebuilds = 0;
    sway_frame_gaps = 0;
    sway_skip_damage = sway_skip_fall = sway_skip_fire = 0;
    sway_skip_gap = sway_skip_state = sway_skip_angles = sway_skip_residual = 0;
    sway_prev_ack_cmd = 0;
    sway_have_prev_ack = false;
}

/* The angles the server used for THIS snapshot: the ones we sent in the
 * command it acknowledged, not the ones the mouse is on now.  A fast flick
 * between the two would otherwise rotate `forward` out from under the
 * velocity and poison the fit. */
static bool sway_server_viewangles(const player_state_t *ps, vec3_t out,
                                   unsigned *ack_cmd_out)
{
    if (ack_cmd_out)
        *ack_cmd_out = 0;
    if (cls.demo.playback) {
        /* A demo has no command ring of ours to consult.  The recorded view
         * angles are what there is; if a demo carries none, the regressors go
         * nowhere and the residual check keeps the model unused. */
        VectorCopy(ps->viewangles, out);
        return true;
    }

    if (cls.state != ca_active)
        return false;

    unsigned seq = cls.netchan.incoming_acknowledged & CMD_MASK;
    unsigned num = cl.history[seq].cmdNumber;
    if (num == 0 || cl.cmdNumber - num >= CMD_BACKUP)
        return false;

    const usercmd_t *uc = &cl.cmds[num & CMD_MASK];
    for (int i = 0; i < 3; i++)
        out[i] = SHORT2ANGLE(uc->angles[i] + ps->pmove.delta_angles[i]);
    if (ack_cmd_out)
        *ack_cmd_out = num;
    return true;
}

/* Did the server see the trigger for THIS frame?  Weapon kick lives for a
 * single server frame, so the question is about the commands the server
 * actually processed since the previous snapshot - not about the last sixteen
 * commands we happen to have sent, which under real ping is a different set
 * entirely, and the difference is learning a weapon kick as movement bob. */
static bool sway_fired_for_frame(unsigned ack_cmd)
{
    if (!sway_have_prev_ack || ack_cmd == sway_prev_ack_cmd)
        return (cl.cmds[ack_cmd & CMD_MASK].buttons & BUTTON_ATTACK) != 0;
    unsigned span = ack_cmd - sway_prev_ack_cmd;
    if (span > CMD_BACKUP)
        span = CMD_BACKUP;      /* fell behind; check what we still hold */
    for (unsigned i = 0; i < span; i++)
        if (cl.cmds[(ack_cmd - i) & CMD_MASK].buttons & BUTTON_ATTACK)
            return true;
    return false;
}

static void sway_axis_add(sway_axis_t *f, double a, double b, double y)
{
    f->n = f->n * sway_lambda_now + sway_weight_now;
    f->aa = f->aa * sway_lambda_now + sway_weight_now * a * a;
    f->ab = f->ab * sway_lambda_now + sway_weight_now * a * b;
    f->bb = f->bb * sway_lambda_now + sway_weight_now * b * b;
    f->ay = f->ay * sway_lambda_now + sway_weight_now * a * y;
    f->by = f->by * sway_lambda_now + sway_weight_now * b * y;
}

static bool sway_plausible(double c)
{
    return c > -SWAY_MAX_COEF && c < SWAY_MAX_COEF;
}

static void sway_axis_solve(sway_axis_t *f)
{
    if (f->n < SWAY_MIN_N)
        return;

    double scale = f->aa * f->bb;

    /* Do not try to split what is not there.  Running straight ahead puts
     * almost no energy into the strafe lean; with aa near zero the
     * correlation is a ratio of two nothings and the 2x2 solve returns a
     * small plausible-looking lie - measured on his server as a bob_roll of
     * -0.00043 while the real one is 0.002, which left half the sway in
     * place.  A regressor counts only once it carries real movement. */
    double mean_a = f->n > 0 ? f->aa / f->n : 0;
    double mean_b = f->n > 0 ? f->bb / f->n : 0;
    bool has_a = mean_a > SWAY_MIN_ENERGY;
    bool has_b = mean_b > SWAY_MIN_ENERGY;

    /* Conditioning is judged on the correlation, which is a ratio of like-sized
     * quantities, and never on the determinant itself. */
    if (has_a && has_b && scale > 0) {
        double r2 = (f->ab * f->ab) / scale;
        if (r2 < SWAY_MAX_R2) {
            double det = scale - f->ab * f->ab;
            double ca = (f->bb * f->ay - f->ab * f->by) / det;
            double cb = (f->aa * f->by - f->ab * f->ay) / det;
            if (sway_plausible(ca) && sway_plausible(cb)) {
                f->ca = ca;
                f->cb = cb;
                f->known_a = f->known_b = true;
                f->from_prior = false;
            }
            return;
        }
    }

    /* One regressor is flat - running straight ahead puts no energy into the
     * roll lean, standing still puts none into the bob.  Update the one that
     * moved CONDITIONALLY on the other, so the pair stays a pair; overwriting
     * one half of a joint fit is what let the two drift apart. */
    if (has_a && (!has_b || f->aa > f->bb)) {
        double ca = (f->ay - f->cb * f->ab) / f->aa;
        if (sway_plausible(ca)) {
            f->ca = ca;
            f->known_a = true;
        }
    } else if (has_b) {
        double cb = (f->by - f->ca * f->ab) / f->bb;
        if (sway_plausible(cb)) {
            f->cb = cb;
            f->known_b = true;
        }
    }
}

/* Tear an axis down and start it again.  A model that has gone wrong rejects
 * exactly the samples that would correct it, so it has to be able to give up. */
static void sway_axis_rebuild(sway_axis_t *f)
{
    memset(f, 0, sizeof(*f));
    /* Deliberately NOT re-seeded.  An axis is torn down because what it was
     * predicting kept making things worse, and re-offering the same starting
     * point would rebuild straight back into it. */
    f->prior_spent = true;
}

/* Only subtract while the axis has shown itself better than doing nothing -
 * that is the whole safety of the feature, and at worst it does not act.  The
 * verdict is sticky: it is reached on real signal and given up only on a
 * sustained failure, because judging it afresh every frame made it flicker in
 * and out whenever he slowed down. */
static bool sway_axis_trusted(const sway_axis_t *f)
{
    return f->proven && (f->known_a || f->known_b);
}

/* Did this one sample beat doing nothing?  No memory, no warm-up: the wire
 * value and the residual left after subtracting the prediction, compared
 * directly.  Only samples carrying more than one quantisation step get a
 * verdict - below that both answers are zero and the comparison is noise. */
static void sway_axis_note_help(sway_axis_t *f, float y, float resid)
{
    /* Averaged over about four samples, not judged one at a time.
     *
     * A single-sample test had to wait for one big excursion before it would
     * say anything, and on his server the only thing that big is a strafe: two
     * runs earned trust in 0.7 s because the script happened to strafe early,
     * a third took 8.9 s because it did not.  Running straight ahead there puts
     * 0.17 degrees into the roll - real signal, just never two wire steps of it
     * at once.  A short average uses all of it.
     *
     * The floor is on the AVERAGE magnitude, so a server that sends no angular
     * sway can never clear it and is left alone. */
    f->abs_y = f->abs_y * 0.75 + fabs((double)y) * 0.25;
    f->abs_r = f->abs_r * 0.75 + fabs((double)resid) * 0.25;

    if (f->abs_y > 0.20 && f->abs_r < f->abs_y * 0.60) {
        /* Not conditioned on the coefficients still being the shipped ones.
         * They stop being that the moment the first real 2x2 solve lands, which
         * is well before the decaying means below have warmed up - so tying the
         * fast verdict to `from_prior` handed the axis straight back to the
         * slow path and put the delay back.  The evidence is the same evidence
         * wherever the numbers came from. */
        if (++f->good_streak >= 3)
            f->proven = true;
    } else {
        f->good_streak = 0;
    }
}

/* Called once per learned sample, after the residual has been updated. */
static bool sway_axis_judge(sway_axis_t *f)
{
    if (f->sig2 <= SWAY_JUDGE_FLOOR)
        return false;                   /* nothing worth judging on */
    if (f->res2 * 2.0 < f->sig2) {      /* clearly removing more than it adds */
        f->bad_streak = 0;
        /* An axis still sitting on the shipped guess has nothing to converge
         * to - it is either already right, in which case the residual says so
         * on the first samples, or it is wrong and the residual says that too.
         * Waiting the full count there is what made the first eight seconds of
         * every session do nothing. */
        if (f->settled >= (f->from_prior ? SWAY_PRIOR_MIN_N : SWAY_MIN_N))
            f->proven = true;
        return false;
    }
    if (f->res2 > f->sig2 * 2.0) {      /* clearly making it worse */
        if (++f->bad_streak >= SWAY_BAD_STREAK)
            return true;
        return false;
    }
    f->bad_streak = 0;
    return false;
}

/* kick_angles crosses the wire as a signed char of quarter-degrees, truncated
 * toward zero (OFFSET2CHAR, msg.c).  What the player is shown is therefore a
 * staircase, and the only way to leave nothing behind is to subtract the same
 * staircase rather than the smooth curve underneath it. */
static float sway_quantize(float v)
{
    return truncf(v * 4.0f) * 0.25f;
}

/* Truncation toward zero takes half a step off every sample on average, so a
 * fit against the received value measures a coefficient that is systematically
 * short - 0.0046 where the server holds 0.005.  Give the step back before
 * fitting, and the coefficients come out as the server's own. */
static double sway_debias(double y)
{
    if (y > 0)
        return y + 0.125;
    if (y < 0)
        return y - 0.125;
    return 0.0;
}

static float sway_axis_predict(const sway_axis_t *f, double a, double b)
{
    double v = 0;
    if (f->known_a)
        v += f->ca * a;
    if (f->known_b)
        v += f->cb * b;
    return (float)v;
}

/* The roll, with the bob half taken from the phase-tracking corrector instead
 * of from the axis's own single-phase coefficient. */
static float sway_roll_predict(double dr, double s, double c)
{
    double v = 0;
    if (sway_roll_fit.known_a)
        v += sway_roll_fit.ca * dr;
    return (float)v + sway_quad_predict(&sway_roll_quad, s, c);
}

/* The pitch, with the tracker added on top of what the axis already fits. */
static float sway_pitch_predict(double df, double bob, double s, double c)
{
    return sway_axis_predict(&sway_pitch_fit, df, bob)
         + sway_quad_predict(&sway_pitch_quad, s, c);
}

/*
===============
Q2PX_ViewSway_Observe

One server frame has arrived.  Advance the reconstructed bob phase by exactly
one step, work out what the movement terms must have been, learn from the frame
if nothing else was kicking the view, and remember the result so the view can
subtract it.
===============
*/
void Q2PX_ViewSway_Observe(void)
{
    const player_state_t *ps = &cl.frame.ps;

    if (!cl.frame.valid)
        return;

    /* Frames we never saw still advanced the server's accumulator.  Step it
     * with what we do know rather than let the phase slip silently; the
     * residual check downgrades the model if this guess was poor. */
    /* Beta12.1: step by elapsed SERVER time (100 ms = one 10 Hz step), so
     * the phase and the forgetting factor follow real time at any snapshot
     * rate.  The observer runs before CL_DeltaFrame stores this frame's
     * time, so it asks the clock owner for it.  Hypothesis: a variable-FPS
     * game advances its bob accumulator at the same real-time rate; the
     * residual check below downgrades the model if it does not. */
    const float nominal_ms = CL_ServerTiming_NominalIntervalMs();
    const int now_t = CL_ServerTiming_FrameTime(cl.frame.number);
    unsigned steps = 1;
    int dt = (int)(nominal_ms + 0.5f);
    if (sway_have_frame && cl.frame.number > sway_last_framenum) {
        steps = min(cl.frame.number - sway_last_framenum,
                    8u * (unsigned)CL_ServerTiming_Div());
        if (now_t > sway_last_time)
            dt = min(now_t - sway_last_time, 8 * BASE_FRAMETIME);
    }
    sway_last_framenum = cl.frame.number;
    sway_last_time = now_t;
    sway_have_frame = true;
    sway_lambda_now = st_lambda_for_dt(SWAY_LAMBDA, dt);
    sway_weight_now = (dt == BASE_FRAMETIME) ? 1.0 : (double)dt / BASE_FRAMETIME;

    vec3_t vel;
    VectorScale(ps->pmove.velocity, 0.125f, vel);
    float xyspeed = sqrtf(vel[0] * vel[0] + vel[1] * vel[1]);
    bool onground = (ps->pmove.pm_flags & PMF_ON_GROUND) != 0;
    bool ducked = (ps->pmove.pm_flags & PMF_DUCKED) != 0;

    float bobmove;
    if (xyspeed < SWAY_STILL_SPEED) {
        bobmove = 0;
        sway_bobtime = 0;
    } else if (onground) {
        if (xyspeed > 210)
            bobmove = 0.25f;
        else if (xyspeed > 100)
            bobmove = 0.125f;
        else
            bobmove = 0.0625f;
    } else {
        bobmove = 0;
    }
    for (int i = 0; i < dt / BASE_FRAMETIME; i++)
        sway_bobtime += bobmove;
    if (dt % BASE_FRAMETIME)
        sway_bobtime += bobmove * (float)(dt % BASE_FRAMETIME) / (float)BASE_FRAMETIME;

    float bobtime = sway_bobtime;
    if (ducked)
        bobtime *= 4.0f;
    int bobcycle = (int)bobtime;
    float bobfracsin = fabsf(sinf(bobtime * M_PIf));

    /* The two regressors, exactly as the server forms them. */
    float bobterm = bobfracsin * xyspeed * (ducked ? 6.0f : 1.0f);

    vec3_t va, forward, right;
    float df = 0, dr = 0;
    unsigned ack_cmd = 0;
    bool have_angles = sway_server_viewangles(ps, va, &ack_cmd);
    if (have_angles) {
        AngleVectors(va, forward, right, NULL);
        df = DotProduct(vel, forward);
        dr = DotProduct(vel, right);
    }

    float bob_pitch_term = bobterm;
    float bob_roll_term = (bobcycle & 1) ? -bobterm : bobterm;
    /* bob_roll_term is exactly sin(pi * bobtime) * xyspeed: for bobtime in
     * [0,1) the cycle is even and |sin| is already positive, and in [1,2) the
     * cycle is odd and the sign flip undoes the rectification.  So the pair
     * below is that same term and its quadrature partner, and fitting both
     * lets the phase be measured instead of assumed. */
    float duck = ducked ? 6.0f : 1.0f;
    float bob_roll_sin = sinf(bobtime * M_PIf) * xyspeed * duck;
    float bob_roll_cos = cosf(bobtime * M_PIf) * xyspeed * duck;
    /* Twice the rate, for the rectified half. */
    float bob_pitch_sin = sinf(bobtime * 2.0f * M_PIf) * xyspeed * duck;
    float bob_pitch_cos = cosf(bobtime * 2.0f * M_PIf) * xyspeed * duck;

    /* ---- guards on LEARNING ------------------------------------------- */
    unsigned now = cls.realtime;
    int health = ps->stats[STAT_HEALTH];
    int armor = ps->stats[STAT_ARMOR];

    if (sway_prev_stats_valid) {
        if (health < sway_prev_health || armor < sway_prev_armor) {
            sway_guard_until = max(sway_guard_until, now + 600);   /* DAMAGE_TIME */
            sway_skip_damage++;
        }
        /* Only a landing that actually produced a fall kick.
         *
         * P_FallingDamage sets fall_value only when the impact speed squared
         * times 0.0001 reaches 15, i.e. about 387 units per second downward -
         * a real drop.  Guarding on EVERY ground contact meant a stair step, a
         * ledge and an ordinary jump each blocked learning for 400 ms, and on a
         * live deathmatch server that is most of the time the player is moving.
         * That is why the model took nine seconds to earn trust there and under
         * a second on a quiet map. */
        if (onground && !sway_prev_onground && sway_prev_vz <= -360.0f) {
            sway_guard_until = max(sway_guard_until, now + 400);   /* FALL_TIME  */
            sway_skip_fall++;
        }
    }
    sway_prev_health = health;
    sway_prev_armor = armor;
    sway_prev_onground = onground;
    sway_prev_vz = vel[2];
    sway_prev_stats_valid = true;

    if (ack_cmd && sway_fired_for_frame(ack_cmd)) {
        sway_guard_until = max(sway_guard_until, now + 250);
        sway_skip_fire++;
    }
    if (ack_cmd) {
        sway_prev_ack_cmd = ack_cmd;
        sway_have_prev_ack = true;
    }

    /* Frames we never saw were stepped with THIS frame's bobmove, because that
     * is the only speed we know.  It is a guess, so the samples around the gap
     * are not learned from; the phase carries on rather than being reset,
     * which would be a worse guess still. */
    if (steps > 1) {
        /* Proportional to what was actually missed.
         *
         * A fixed 300 ms was the single biggest cost on his server: sixteen
         * gaps in eighteen seconds, and every one of them - usually a single
         * dropped frame - blocked learning for three server frames.  The phase
         * error from one missed frame is small, the speed rarely changes across
         * it, the lean term does not depend on the phase at all, and the whole
         * accumulator resets itself the moment he stops moving.  The residual
         * check is what catches a guess that was genuinely bad. */
        /* missed snapshots, as time: 100 ms per missed 10 Hz frame, max 300 */
        unsigned missed_ms = min((unsigned)((steps - 1) * nominal_ms + 0.5f), 300u);
        sway_guard_until = max(sway_guard_until, now + missed_ms);
        sway_frame_gaps++;
        sway_skip_gap++;
    }

    /* Only a live player on his own feet carries this.  A spectator, a corpse
     * and a frozen intermission view all get kick_angles cleared by the game
     * (p_view.c clears the whole vector when deadflag is set), so a model that
     * kept predicting through them would SUBTRACT sway that was never sent -
     * adding a lean instead of removing one - and learning from those zeros
     * would drag the coefficients toward nothing.  Measured: connecting to
     * OpenTDM leaves you a spectator, and the first run on his server read a
     * flat 0.000 on both axes for that reason alone. */
    bool normal = (ps->pmove.pm_type == PM_NORMAL) && health > 0;
    bool learn = have_angles && normal && now >= sway_guard_until;

    /* ---- residual bookkeeping and the fit ------------------------------ */
    float y_pitch = ps->kick_angles[PITCH];
    float y_roll = ps->kick_angles[ROLL];

    if (learn) {
        /* A backstop for kicks the guards did not catch, and nothing more.
         * Judging a sample against the model's own smoothed error was a trap:
         * the bob makes the largest excursions of the whole signal, so a model
         * that had only learned the smooth lean threw away exactly the frames
         * that would have taught it the oscillation, and then stayed wrong.
         * Measured on his server: the leftover roll still correlated +0.70
         * with the bob term the fit had set to zero.  The threshold is now
         * scaled by the SIGNAL, which sits far below a fall kick (17 deg was
         * seen) but far above any sway. */
        bool reject = false;
        /* Only a model that has earned it may reject samples.  An untrusted one
         * would otherwise refuse every sample that disagreed with its own
         * mistake - which is exactly how the roll axis stayed at -43036. */
        if (sway_axis_trusted(&sway_pitch_fit)) {
            float pred = sway_pitch_predict(df, bob_pitch_term,
                                            bob_pitch_sin, bob_pitch_cos);
            float r = y_pitch - pred;
            float tol = max(2.0f, 3.0f * sqrtf((float)max(sway_pitch_fit.sig2, 1e-6)));
            if (fabsf(r) > tol)
                reject = true;
        }
        if (!reject && sway_axis_trusted(&sway_roll_fit)) {
            float pred = sway_roll_predict(dr, bob_roll_sin, bob_roll_cos);
            float r = y_roll - pred;
            float tol = max(2.0f, 3.0f * sqrtf((float)max(sway_roll_fit.sig2, 1e-6)));
            if (fabsf(r) > tol)
                reject = true;
        }
        if (reject) {
            learn = false;
            sway_samples_skipped++;
            sway_skip_residual++;
        }
    } else {
        sway_samples_skipped++;
        if (!have_angles)   sway_skip_angles++;
        else if (!normal)   sway_skip_state++;
    }

    if (learn) {
        sway_axis_add(&sway_pitch_fit, df, bob_pitch_term, sway_debias(y_pitch));
        sway_axis_add(&sway_roll_fit, dr, bob_roll_term, sway_debias(y_roll));
        /* The corrector sees the roll with the lean already taken out, so it
         * only ever has the oscillation to explain. */
        if (sway_roll_fit.known_a)
            sway_quad_add(&sway_roll_quad, bob_roll_sin, bob_roll_cos,
                          sway_debias(y_roll) - sway_roll_fit.ca * dr);
        if (sway_pitch_fit.known_a || sway_pitch_fit.known_b)
            sway_quad_add(&sway_pitch_quad, bob_pitch_sin, bob_pitch_cos,
                          sway_debias(y_pitch)
                          - sway_axis_predict(&sway_pitch_fit, df, bob_pitch_term));
        sway_axis_solve(&sway_pitch_fit);
        sway_axis_solve(&sway_roll_fit);
        sway_samples_used++;

        /* The residual is measured against what the wire actually delivered,
         * because that is what is left in front of the player's eyes. */
        float rp = y_pitch - sway_quantize(sway_pitch_predict(df, bob_pitch_term,
                                                                bob_pitch_sin, bob_pitch_cos));
        float rr = y_roll - sway_quantize(sway_roll_predict(dr, bob_roll_sin, bob_roll_cos));
        sway_pitch_fit.res2 = sway_pitch_fit.res2 * 0.95 + rp * rp * 0.05;
        sway_roll_fit.res2 = sway_roll_fit.res2 * 0.95 + rr * rr * 0.05;
        sway_pitch_fit.sig2 = sway_pitch_fit.sig2 * 0.95 + y_pitch * y_pitch * 0.05;
        sway_roll_fit.sig2 = sway_roll_fit.sig2 * 0.95 + y_roll * y_roll * 0.05;
        /* The fast verdict, and the one that matters for a seeded axis.
         *
         * The slow one is an average of averages: res2 and sig2 are decaying
         * means that start at zero and need twenty-odd samples before they mean
         * anything, so even a prior that was exactly right sat unused for
         * several seconds of running - which is all the player ever saw.  This
         * asks the direct question instead, per sample and with no memory: on a
         * frame carrying real signal, did subtracting the prediction leave less
         * than leaving it alone would have?  Three in a row is a verdict. */
        sway_axis_note_help(&sway_pitch_fit, y_pitch, rp);
        sway_axis_note_help(&sway_roll_fit, y_roll, rr);

        sway_pitch_fit.settled += 1.0;
        sway_roll_fit.settled += 1.0;

        /* An axis that keeps adding more than it removes has stopped being a
         * measurement of anything.  Start it over rather than carry it. */
        if (sway_axis_judge(&sway_pitch_fit)) {
            sway_axis_rebuild(&sway_pitch_fit);
            sway_rebuilds++;
        }
        if (sway_axis_judge(&sway_roll_fit)) {
            sway_axis_rebuild(&sway_roll_fit);
            sway_rebuilds++;
        }
    }

    /* ---- what this frame's sway was ------------------------------------ */
    float e_pitch_dbg = sway_axis_trusted(&sway_pitch_fit)
                      ? sway_quantize(sway_pitch_predict(df, bob_pitch_term,
                                                         bob_pitch_sin, bob_pitch_cos)) : 0.0f;
    float e_roll_dbg = sway_axis_trusted(&sway_roll_fit)
                     ? sway_quantize(sway_roll_predict(dr, bob_roll_sin, bob_roll_cos)) : 0.0f;
    if (Cvar_VariableInteger("cl_viewbob_trace")) {
        Com_Printf("[SWAY] %u obs %.4f %.4f pred %.4f %.4f df %.2f dr %.2f bob %.3f c%d learn %d pm %d hp %d bt %.4f sp %.2f gnd %d dk %d trust %d%d gs %d%d ay %.2f ar %.2f vo %.4f\n",
                   cl.frame.number, y_pitch, y_roll,
                   e_pitch_dbg, e_roll_dbg,
                   df, dr, bobterm, bobcycle & 1, (int)learn,
                   ps->pmove.pm_type, health,
                   sway_bobtime, xyspeed, (int)onground, (int)ducked,
                   (int)sway_axis_trusted(&sway_pitch_fit),
                   (int)sway_axis_trusted(&sway_roll_fit),
                   sway_pitch_fit.good_streak, sway_roll_fit.good_streak,
                   sway_pitch_fit.abs_y, sway_pitch_fit.abs_r,
                   ps->viewoffset[2]);
    }

    sway_frame_t *e = &sway_ring[cl.frame.number & SWAY_RING_MASK];
    e->number = cl.frame.number;
    e->valid = have_angles && normal;
    /* Recorded, not acted on.  The subtraction runs through a kick exactly as
     * it runs anywhere else; this only lets a measurement say whether what was
     * left on a given frame was leftover SWAY or a kick we keep on purpose. */
    e->guarded = now < sway_guard_until;
    e->pitch = sway_axis_trusted(&sway_pitch_fit)
             ? sway_quantize(sway_pitch_predict(df, bob_pitch_term,
                                                bob_pitch_sin, bob_pitch_cos)) : 0.0f;
    e->roll = sway_axis_trusted(&sway_roll_fit)
            ? sway_quantize(sway_roll_predict(dr, bob_roll_sin, bob_roll_cos)) : 0.0f;
}

/*
===============
Q2PX_ViewSway_Strip

Take the movement sway out of one frame's kick_angles.  Weapon kick, damage
kick and fall kick are left exactly as the server sent them.
===============
*/
void Q2PX_ViewSway_Strip(unsigned framenum, vec3_t kick)
{
    /* Driven by cl_viewbob, in cl_viewbob's sense: it says how much of the
     * server's movement effect to KEEP, so 0 removes all of it and 1 leaves the
     * camera exactly as it arrived.  The vertical bounce and this tilt are the
     * same effect on the same camera and are one setting.
     *
     * cl_viewsway is a diagnostic override: below zero - its default - it means
     * "follow cl_viewbob", and 0..1 forces the angular half alone. */
    float k;
    if (cl_viewsway && cl_viewsway->value >= 0.0f) {
        k = cl_viewsway->value;
    } else {
        float keep = cl_viewbob ? cl_viewbob->value : 1.0f;
        if (keep > 1.0f) keep = 1.0f;
        if (keep < 0.0f) keep = 0.0f;
        k = 1.0f - keep;
    }
    if (k > 1.0f) k = 1.0f;
    if (k < 0.0f) k = 0.0f;
    if (k <= 0.0f)
        return;                 /* the server's value, untouched */

    const sway_frame_t *e = &sway_ring[framenum & SWAY_RING_MASK];
    if (!e->valid || e->number != framenum)
        return;

    float take = k;
    kick[PITCH] -= take * e->pitch;
    kick[ROLL] -= take * e->roll;
}

/* Was a weapon, damage or fall kick live on this frame?  For measurement only:
 * those are deliberately left in the camera, so counting them as "sway we
 * failed to remove" understates the feature by however hard the player was
 * being shot at the time. */
bool Q2PX_ViewSway_FrameWasGuarded(unsigned framenum)
{
    const sway_frame_t *e = &sway_ring[framenum & SWAY_RING_MASK];
    return e->number == framenum && e->guarded;
}

/* How much of what the server sends is movement sway, and how sure are we?
 * Reported by cl_viewbob_info, because "the model is wrong" and "this server
 * sends no angular sway" look identical from the chair. */
void Q2PX_ViewSway_Info(void)
{
    const sway_axis_t *p = &sway_pitch_fit;
    const sway_axis_t *r = &sway_roll_fit;

    if (!p->known_a && !p->known_b && !r->known_a && !r->known_b) {
        Com_Printf("  Наклон камеры от движения: пока не измерен — "
                   "пробегитесь и постройфьте пару секунд.\n");
        return;
    }

    Com_Printf("  Наклон камеры от движения, измеренные коэффициенты сервера:\n");
    Com_Printf("    run_pitch %s%.5f   bob_pitch %s%.5f%s\n",
               p->known_a ? "" : "~", p->known_a ? p->ca : 0.0,
               p->known_b ? "" : "~", p->known_b ? p->cb : 0.0,
               sway_axis_trusted(p) ? "" : "   (ещё не применяется)");
    Com_Printf("    run_roll  %s%.5f   bob_roll  %s%.5f%s\n",
               r->known_a ? "" : "~", r->known_a ? r->ca : 0.0,
               r->known_b ? "" : "~", r->known_b ? r->cb : 0.0,
               sway_axis_trusted(r) ? "" : "   (ещё не применяется)");

    float sig = sqrtf((float)max(p->sig2 + r->sig2, 0.0));
    float res = sqrtf((float)max(p->res2 + r->res2, 0.0));
    Com_Printf("    размах присылаемого угла %.3f°, остаток после вычитания "
               "%.3f° (%u кадров учтено, %u пропущено, %u пересборок, "
               "%u разрывов потока кадров)\n",
               sig, res, sway_samples_used, sway_samples_skipped, sway_rebuilds,
               sway_frame_gaps);

    Com_Printf("    отказы обучения: урон %u, приземление %u, выстрел %u, "
               "разрыв кадров %u, не игрок %u, нет углов %u, остаток %u\n",
               sway_skip_damage, sway_skip_fall, sway_skip_fire,
               sway_skip_gap, sway_skip_state, sway_skip_angles,
               sway_skip_residual);

    if (sig < 0.02f)
        Com_Printf("    Этот сервер углового покачивания не шлёт — убирать "
                   "нечего.\n");
    else if (cl_viewbob && cl_viewbob->value >= 1.0f)
        Com_Printf("    Поставьте cl_viewbob 0, чтобы его убрать.\n");
    else
        Com_Printf("    Убирается на вашей стороне.\n");
}
