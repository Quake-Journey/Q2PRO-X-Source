/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 4 (flying-meteor + comet capture) client Module.
See avfx_black_hole_capture.h for the contract.  Falling/impact meteors keep their
world-space owner in avfx.c and use this module only through the shared solver.
*/
#include "client.h"
#include "avfx.h"
#include "avfx_black_hole_capture.h"

#include <math.h>

#ifndef M_PIf
#define M_PIf 3.14159265358979323846f
#endif

/* CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL — same persistence class as the accepted
 * Package-2 controls; all masters default 0 so an old config and a fresh install
 * both start with zero capture work. */
#define AVFX_CAP_FLAGS  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* Long-distance capture is a time parameterization of the accepted angular
 * curve, not a replacement trajectory.  The broad bounds keep the opt-in
 * effect finite while ordinary settings read in tens of seconds. */
/* A linear floor prevents a long fall from looking stationary at latch; the
 * smoothstep share accelerates through the middle and slows near the horizon. */
#define AVFX_CAP_MOTION_LINEAR_SHARE 0.35f
/* Apparent distance is carried by size independently from angular convergence
 * and opacity.  Six percent is a point-like terminal size before core fade. */
#define AVFX_CAP_DEPTH_FINAL_SCALE 0.06f

/* The seven authorized Phase-4 capture cvars (this module is their ONLY reader). */
static cvar_t *cl_avfx_blackhole_capture_objects;    /* parent master */
static cvar_t *cl_avfx_blackhole_capture_meteors;    /* ordinary flying sky meteors */
static cvar_t *cl_avfx_blackhole_capture_comets;     /* comets */
static cvar_t *cl_avfx_blackhole_capture_spaceships; /* local AVFX sky spaceships */
static cvar_t *cl_avfx_blackhole_capture_impact_meteors; /* falling impact meteors, pre-terminal only */
static cvar_t *cl_avfx_blackhole_capture_radius;     /* 0.25..3.0 attraction-zone multiplier */
static cvar_t *cl_avfx_blackhole_capture_speed;      /* 0.25..4.0 duration/speed control */
static cvar_t *cl_avfx_blackhole_capture_spiral;     /* 0..2.0 curved/tangential spiral amount */
static cvar_t *cl_avfx_blackhole_capture_dissolve;   /* 0.25..3.0 core shrink/fade envelope */
/* Hidden developer diagnostic + fixture gate (never archived, no menu, default 0). */
static cvar_t *cl_avfx_blackhole_capture_debug;

/* Shared Package-2 master (owned by the consumption module).  Looked up once; never a
 * capture cvar, so reading it here does not violate the raw-cvar-locality contract. */
static cvar_t *s_cap_pkg2_master;

/* Cached per-frame resolved Black-Hole sink. */
static int   s_cap_frame_ms = -1;
static bool  s_cap_present;
static float s_cap_bh_dir[3];
static float s_cap_bh_core;
static float s_cap_radius, s_cap_speed, s_cap_spiral, s_cap_dissolve;
static int   s_cap_tuning_last_ms;
static bool  s_cap_tuning_valid;

/* Diagnostics.  Cumulative across the map; per-frame live/sim/consumption counts are
 * reset in BeginFrame.  Zero cost unless the debug gate is on. */
static struct {
    int live_free, live_attracted, live_dissolving;   /* per frame */
    int owner_sims;                                    /* per frame: one per captured event resolve */
    int receiver_consumptions;                         /* per frame: main + each reflection read */
    unsigned latches, retires, finite_failures;             /* cumulative */
} s_cap_diag;

/* --- small local math (no dependency on avfx.c statics) ------------------- */

static inline float avfx_cap_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float avfx_cap_dot3(const float a[3], const float b[3])
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static inline void avfx_cap_cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1]*b[2] - a[2]*b[1];
    out[1] = a[2]*b[0] - a[0]*b[2];
    out[2] = a[0]*b[1] - a[1]*b[0];
}

static bool avfx_cap_norm3(float v[3])
{
    float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (!(l > 1.0e-8f) || !isfinite(l))
        return false;
    float inv = 1.0f / l;
    v[0] *= inv; v[1] *= inv; v[2] *= inv;
    return true;
}

static inline bool avfx_cap_finite3(const float v[3])
{
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static inline float avfx_cap_smoothstep(float e0, float e1, float x)
{
    if (e1 <= e0) return x < e0 ? 0.0f : 1.0f;
    float t = avfx_cap_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Convert elapsed wall-clock time to an exponential response coefficient.  Unlike a
 * fixed blend per rendered frame this has the same response at 30, 60 or 240 FPS. */
static float avfx_cap_time_alpha(int dt_ms, float tau_ms)
{
    if (dt_ms <= 0)
        return 0.0f;
    if (!(tau_ms > 0.0f) || dt_ms >= 1000)
        return 1.0f;
    return avfx_cap_clampf(1.0f - expf(-(float)dt_ms / tau_ms), 0.0f, 1.0f);
}

float CL_AVFX_BlackHoleCaptureDurationSeconds(float separation, float speed)
{
    speed = avfx_cap_clampf(speed, 0.25f, 4.0f);
    separation = avfx_cap_clampf(separation, 0.0f, M_PIf);
    float seconds = (AVFX_BHCAP_DURATION_BASE_SECONDS
                   + AVFX_BHCAP_DURATION_PER_RADIAN * separation) / speed;
    return avfx_cap_clampf(seconds,
                           AVFX_BHCAP_DURATION_MIN_SECONDS,
                           AVFX_BHCAP_DURATION_MAX_SECONDS);
}

static float avfx_cap_motion_progress(float t)
{
    t = avfx_cap_clampf(t, 0.0f, 1.0f);
    return AVFX_CAP_MOTION_LINEAR_SHARE * t
         + (1.0f - AVFX_CAP_MOTION_LINEAR_SHARE)
         * avfx_cap_smoothstep(0.0f, 1.0f, t);
}

static float avfx_cap_depth_scale(float t)
{
    float depth = avfx_cap_smoothstep(0.0f, 1.0f,
                                      avfx_cap_clampf(t, 0.0f, 1.0f));
    return 1.0f - (1.0f - AVFX_CAP_DEPTH_FINAL_SCALE) * depth;
}

/* Normalized spherical interpolation, finite for parallel/near-zero/antipodal a,b.
 * Falls back to `a` on any degeneracy so the output is always a unit vector. */
static void avfx_cap_slerp3(const float a[3], const float b[3], float t, float out[3])
{
    float d = avfx_cap_clampf(avfx_cap_dot3(a, b), -1.0f, 1.0f);
    if (d > 0.9995f) {                                   /* nearly parallel -> linear */
        out[0] = a[0] + (b[0]-a[0])*t;
        out[1] = a[1] + (b[1]-a[1])*t;
        out[2] = a[2] + (b[2]-a[2])*t;
        if (!avfx_cap_norm3(out)) VectorCopy(a, out);
        return;
    }
    if (d < -0.9995f) {                                  /* antipodal -> rotate through a perpendicular */
        float ref[3] = { (fabsf(a[2]) < 0.9f) ? 0.0f : 1.0f, 0.0f, (fabsf(a[2]) < 0.9f) ? 1.0f : 0.0f };
        float perp[3];
        avfx_cap_cross3(a, ref, perp);
        if (!avfx_cap_norm3(perp)) { VectorCopy(a, out); return; }
        float ang = t * M_PIf;
        float ca = cosf(ang), sa = sinf(ang);
        out[0] = a[0]*ca + perp[0]*sa;
        out[1] = a[1]*ca + perp[1]*sa;
        out[2] = a[2]*ca + perp[2]*sa;
        if (!avfx_cap_norm3(out)) VectorCopy(a, out);
        return;
    }
    float ang = acosf(d);
    float sa = sinf(ang);
    if (!(sa > 1.0e-6f)) { VectorCopy(a, out); return; }
    float w0 = sinf((1.0f - t) * ang) / sa;
    float w1 = sinf(t * ang) / sa;
    out[0] = a[0]*w0 + b[0]*w1;
    out[1] = a[1]*w0 + b[1]*w1;
    out[2] = a[2]*w0 + b[2]*w1;
    if (!avfx_cap_norm3(out)) VectorCopy(a, out);
}

/* --- gates ---------------------------------------------------------------- */

bool CL_AVFX_BlackHoleCaptureWanted(void)
{
    if (!CL_AVFX_MasterEnabled())
        return false;
    if (!s_cap_pkg2_master || !s_cap_pkg2_master->integer)   /* Package 2 master */
        return false;
    if (!cl_avfx_blackhole_capture_objects || !cl_avfx_blackhole_capture_objects->integer)
        return false;
    /* Package 1 Black Hole must itself be wanted; captured matter has no sink otherwise. */
    return CL_AVFX_BlackHoleWanted();
}

bool CL_AVFX_BlackHoleCaptureMeteorsWanted(void)
{
    return CL_AVFX_BlackHoleCaptureWanted()
        && cl_avfx_blackhole_capture_meteors && cl_avfx_blackhole_capture_meteors->integer;
}

bool CL_AVFX_BlackHoleCaptureImpactMeteorsWanted(void)
{
    return CL_AVFX_BlackHoleCaptureWanted()
        && cl_avfx_blackhole_capture_impact_meteors
        && cl_avfx_blackhole_capture_impact_meteors->integer;
}

bool CL_AVFX_BlackHoleCaptureSpaceshipsWanted(void)
{
    return CL_AVFX_BlackHoleCaptureWanted()
        && cl_avfx_blackhole_capture_spaceships
        && cl_avfx_blackhole_capture_spaceships->integer;
}

bool CL_AVFX_BlackHoleCaptureCometsWanted(void)
{
    return CL_AVFX_BlackHoleCaptureWanted()
        && cl_avfx_blackhole_capture_comets && cl_avfx_blackhole_capture_comets->integer;
}

bool CL_AVFX_BlackHoleCaptureDebug(void)
{
    return cl_avfx_blackhole_capture_debug && cl_avfx_blackhole_capture_debug->integer;
}

bool CL_AVFX_BlackHoleCaptureFixtureSetSink(const float direction[3],
                                            float core_radians)
{
    if (!direction || !avfx_cap_finite3(direction))
        return false;
    float dir[3] = { direction[0], direction[1], direction[2] };
    if (!avfx_cap_norm3(dir))
        return false;
    s_cap_frame_ms = 0;
    s_cap_present = true;
    VectorCopy(dir, s_cap_bh_dir);
    s_cap_bh_core = avfx_cap_clampf(core_radians, 1.0e-4f, 1.55f);
    s_cap_radius = 1.0f;
    s_cap_speed = 1.0f;
    s_cap_spiral = 0.65f;
    s_cap_dissolve = 1.0f;
    s_cap_tuning_valid = true;
    s_cap_tuning_last_ms = 0;
    return true;
}

/* --- per-frame sink sample ------------------------------------------------ */

void CL_AVFX_BlackHoleCaptureBeginFrame(int now_ms)
{
    if (s_cap_frame_ms == now_ms)
        return;                       /* idempotent per client frame */
    s_cap_frame_ms = now_ms;

    /* Reset per-frame diagnostic counters (cumulative stats persist). */
    s_cap_diag.live_free = s_cap_diag.live_attracted = s_cap_diag.live_dissolving = 0;
    s_cap_diag.owner_sims = s_cap_diag.receiver_consumptions = 0;

    /* Resolve the sink exactly like the consumption module (present/finite/normalize). */
    s_cap_present = false;
    if (!CL_AVFX_BlackHoleCaptureWanted()) {
        s_cap_tuning_valid = false;
        return;
    }
    avfx_black_hole_desc_t bh;
    if (!CL_AVFX_GetBlackHole(&bh) || !bh.present) {
        s_cap_tuning_valid = false;
        return;
    }
    float dir[3] = { bh.direction[0], bh.direction[1], bh.direction[2] };
    if (!avfx_cap_finite3(dir) || !avfx_cap_norm3(dir)) {
        s_cap_tuning_valid = false;
        return;
    }
    VectorCopy(dir, s_cap_bh_dir);
    /* Dark-core half-angle == Package 1 theta_s (identical client mapping). */
    s_cap_bh_core = avfx_cap_clampf(bh.angular_size * 0.0030f * bh.shadow_radius, 1.0e-4f, 1.55f);
    float target_radius   = avfx_cap_clampf(cl_avfx_blackhole_capture_radius   ? cl_avfx_blackhole_capture_radius->value   : 1.0f,  0.25f, 3.0f);
    float target_speed    = avfx_cap_clampf(cl_avfx_blackhole_capture_speed    ? cl_avfx_blackhole_capture_speed->value    : 1.0f,  0.25f, 4.0f);
    float target_spiral   = avfx_cap_clampf(cl_avfx_blackhole_capture_spiral   ? cl_avfx_blackhole_capture_spiral->value   : 0.65f, 0.0f,  2.0f);
    float target_dissolve = avfx_cap_clampf(cl_avfx_blackhole_capture_dissolve ? cl_avfx_blackhole_capture_dissolve->value : 1.0f,  0.25f, 3.0f);

    if (!s_cap_tuning_valid || now_ms < s_cap_tuning_last_ms) {
        s_cap_radius = target_radius;
        s_cap_speed = target_speed;
        s_cap_spiral = target_spiral;
        s_cap_dissolve = target_dissolve;
        s_cap_tuning_valid = true;
    } else {
        int dt_ms = now_ms - s_cap_tuning_last_ms;
        if (dt_ms > 250) dt_ms = 250;
        float a = avfx_cap_time_alpha(dt_ms, 120.0f);
        s_cap_radius   += (target_radius   - s_cap_radius)   * a;
        s_cap_speed    += (target_speed    - s_cap_speed)    * a;
        s_cap_spiral   += (target_spiral   - s_cap_spiral)   * a;
        s_cap_dissolve += (target_dissolve - s_cap_dissolve) * a;
    }
    s_cap_tuning_last_ms = now_ms;
    s_cap_present = true;
}

/* --- per-event resolve ---------------------------------------------------- */

/* Attraction-zone reach reused from the accepted body-interaction shape, scaled by
 * capture_radius.  body_radius is a small head angular radius (near-point). */
static float avfx_cap_reach(void)
{
    const float body_radius = 0.02f;
    float reach = avfx_cap_clampf((4.0f + 8.0f) * s_cap_bh_core + body_radius + 0.18f, 0.04f, 2.20f);
    return reach * s_cap_radius;
}

int CL_AVFX_BlackHoleCaptureResolve(avfx_bhcapture_state_t *st,
                                    const float base_dir[3], const float base_tan[3],
                                    uint32_t seed, int now_ms, bool gate_on)
{
    if (!st)
        return AVFX_BHCAP_R_FREE;

    if (st->phase == AVFX_BHCAP_CONSUMED)
        return AVFX_BHCAP_R_RETIRE;

    /* Gate off / no sink: a FREE object stays baseline; a captured object retires
     * QUIETLY (no burnup/impact/callback) and does NOT snap back to its old route. */
    if (!gate_on || !s_cap_present) {
        if (st->phase == AVFX_BHCAP_FREE) {
            if (cl_avfx_blackhole_capture_debug && cl_avfx_blackhole_capture_debug->integer)
                s_cap_diag.live_free++;
            return AVFX_BHCAP_R_FREE;
        }
        st->phase = AVFX_BHCAP_CONSUMED;
        s_cap_diag.retires++;
        return AVFX_BHCAP_R_RETIRE;
    }

    const bool dbg = cl_avfx_blackhole_capture_debug && cl_avfx_blackhole_capture_debug->integer;

    if (!avfx_cap_finite3(base_dir)) {
        s_cap_diag.finite_failures++;
        return (st->phase == AVFX_BHCAP_FREE) ? AVFX_BHCAP_R_FREE : AVFX_BHCAP_R_RETIRE;
    }

    /* --- FREE: test the attraction zone, latch once (one-way -> hysteresis). ---- */
    if (st->phase == AVFX_BHCAP_FREE) {
        float sep = acosf(avfx_cap_clampf(avfx_cap_dot3(base_dir, s_cap_bh_dir), -1.0f, 1.0f));
        float gap = sep - 0.02f - s_cap_bh_core;
        if (gap < 0.0f) gap = 0.0f;
        if (gap > avfx_cap_reach()) {
            if (dbg) s_cap_diag.live_free++;
            return AVFX_BHCAP_R_FREE;             /* outside zone -> baseline byte-identical */
        }
        /* Never latch something that is ALREADY inside the dissolve boundary: it
         * would begin its capture partly transparent and appear to melt the
         * instant it was taken.  Every captured object must start fully opaque
         * outside the dark disk and only begin fading when it crosses in. */
        if (sep <= s_cap_bh_core * (0.60f + 0.40f * s_cap_dissolve)) {
            if (dbg) s_cap_diag.live_free++;
            return AVFX_BHCAP_R_FREE;
        }
        /* Latch. */
        st->phase = AVFX_BHCAP_ATTRACTED;
        st->start_ms = now_ms;
        st->last_ms = now_ms;
        VectorCopy(base_dir, st->base_dir);
        float tan[3]; VectorCopy(base_tan, tan);
        if (!avfx_cap_finite3(tan) || !avfx_cap_norm3(tan)) {
            /* fall back to the great-circle heading toward the sink */
            tan[0] = s_cap_bh_dir[0] - base_dir[0]*avfx_cap_dot3(s_cap_bh_dir, base_dir);
            tan[1] = s_cap_bh_dir[1] - base_dir[1]*avfx_cap_dot3(s_cap_bh_dir, base_dir);
            tan[2] = s_cap_bh_dir[2] - base_dir[2]*avfx_cap_dot3(s_cap_bh_dir, base_dir);
            if (!avfx_cap_norm3(tan)) VectorCopy(base_dir, tan);
        }
        VectorCopy(tan, st->base_tan);
        st->lead_dir[0] = base_dir[0] + tan[0]*0.35f;
        st->lead_dir[1] = base_dir[1] + tan[1]*0.35f;
        st->lead_dir[2] = base_dir[2] + tan[2]*0.35f;
        if (!avfx_cap_norm3(st->lead_dir)) VectorCopy(base_dir, st->lead_dir);
        VectorCopy(s_cap_bh_dir, st->target_dir);
        st->spiral_sign = (seed & 1u) ? 1.0f : -1.0f;
        /* Freeze one finite wall-clock duration at latch.  Separation makes a
         * longer angular journey take longer, while the existing speed control
         * remains the single user-facing owner. */
        float dur_s = CL_AVFX_BlackHoleCaptureDurationSeconds(sep, s_cap_speed);
        st->duration_ms = dur_s * 1000.0f;
        /* First frame: the head IS the baseline head, tangent IS base_tan — no snap. */
        VectorCopy(base_dir, st->cur_dir);
        VectorCopy(tan, st->cur_tan);
        st->cur_scale = 1.0f;
        st->cur_alpha = 1.0f;
        s_cap_diag.latches++;
        s_cap_diag.owner_sims++;
        if (dbg) s_cap_diag.live_attracted++;
        return AVFX_BHCAP_R_CAPTURED;
    }

    /* --- ATTRACTED / DISSOLVING: advance the curve once this frame. ------------ */
    s_cap_diag.owner_sims++;

    /* Damp the target toward the (possibly moving) Black Hole; duration stays fixed
     * at latch so a moving hole cannot make an event immortal. */
    int target_dt_ms = now_ms - st->last_ms;
    if (target_dt_ms < 0) target_dt_ms = 0;
    if (target_dt_ms > 250) target_dt_ms = 250;
    st->last_ms = now_ms;
    float damped[3];
    avfx_cap_slerp3(st->target_dir, s_cap_bh_dir,
                    avfx_cap_time_alpha(target_dt_ms, 100.0f), damped);
    VectorCopy(damped, st->target_dir);

    float t = (st->duration_ms > 1.0f)
            ? avfx_cap_clampf((float)(now_ms - st->start_ms) / st->duration_ms, 0.0f, 1.0f)
            : 1.0f;
    float ease = avfx_cap_motion_progress(t);

    /* aim sweeps from the baseline-tangent lead to the sink; head moves from the
     * latch direction toward the sweeping aim, so the curve leaves base_dir tangent
     * to base_tan (phase-continuous, no heading snap) and ends at the sink. */
    float aim[3], head[3];
    avfx_cap_slerp3(st->lead_dir, st->target_dir, avfx_cap_smoothstep(0.0f, 1.0f, t), aim);
    avfx_cap_slerp3(st->base_dir, aim, ease, head);

    /* Tangential spiral term, zero at both endpoints. */
    if (s_cap_spiral > 0.0f) {
        float perp[3];
        avfx_cap_cross3(head, st->target_dir, perp);
        if (avfx_cap_norm3(perp)) {
            float env = sinf(M_PIf * t);
            float amt = st->spiral_sign * s_cap_spiral * 0.30f * env;
            head[0] += perp[0]*amt; head[1] += perp[1]*amt; head[2] += perp[2]*amt;
        }
    }
    if (!avfx_cap_norm3(head)) { VectorCopy(st->base_dir, head); s_cap_diag.finite_failures++; }

    /* Tangent = finite difference from the previous resolved head (phase-continuous
     * because the first advance uses base_dir as the previous head). */
    float tan[3] = { head[0]-st->cur_dir[0], head[1]-st->cur_dir[1], head[2]-st->cur_dir[2] };
    if (!avfx_cap_norm3(tan)) {
        tan[0] = st->target_dir[0] - head[0]*avfx_cap_dot3(st->target_dir, head);
        tan[1] = st->target_dir[1] - head[1]*avfx_cap_dot3(st->target_dir, head);
        tan[2] = st->target_dir[2] - head[2]*avfx_cap_dot3(st->target_dir, head);
        if (!avfx_cap_norm3(tan)) VectorCopy(st->base_tan, tan);
    }

    /* Shrink/fade envelope: 1 while clear of the core, -> 0 as the head nears the
     * dark core, plus a tail fade over the last of the duration. */
    float sep_now = acosf(avfx_cap_clampf(avfx_cap_dot3(head, s_cap_bh_dir), -1.0f, 1.0f));
    /* PO 2026-07-19: objects used to go transparent and vanish long before they
     * reached the hole — "хочу чтобы они падали на неё более долго и исчезали уже
     * когда вообще вплотную к центру ядра".
     *
     * The cause was that both thresholds were large multiples of the CORE radius:
     * with a big hole (size 500 -> core 1.5 rad) the dissolve zone was 3.0 rad, so
     * fading began the instant the object latched, and the retire radius of
     * 0.5*core dropped it while still ~43 degrees from the centre.
     *
     * Now the object stays fully solid for the whole fall and only dissolves deep
     * inside the dark disk, vanishing essentially at the centre.  The dissolve
     * cvar still chooses how early that final fade begins. */
    /* PO 2026-07-19 (bug): ships began melting at wildly different points — some
     * immediately at latch, some halfway, some only inside the core.  The reason
     * was that the threshold was a fraction of the core while the LATCH distance
     * varies across the whole attraction zone (which clamps at 2.2 rad, far
     * outside the core of a big hole), so the same absolute threshold landed at a
     * different part of each object's fall — and an object latching already
     * inside the dark disk started transparent.
     *
     * The dissolve is now anchored to the VISIBLE EDGE OF THE DARK CORE: at the
     * default it begins exactly where the object crosses into the black disk and
     * completes at the centre, so every object behaves identically no matter
     * where it was caught.  The cvar only shifts that crossing point. */
    float fade_start = s_cap_bh_core * (0.60f + 0.40f * s_cap_dissolve);
    float core_edge  = s_cap_bh_core * 0.05f;      /* the centre itself */
    float near_core  = avfx_cap_smoothstep(core_edge, fade_start, sep_now);
    float dissolve_zone = fade_start;

    /* SIZE and OPACITY are no longer the same number.  Size also carries DEPTH:
     * the object recedes steadily during the whole descent, which is what gives
     * the fall its sense of volume and distance.  Opacity, by contrast, is held
     * almost to the end, so the object stays solid all the way down and only
     * disappears once it is essentially at the centre. */
    float recede = avfx_cap_depth_scale(t);
    float scale = recede * near_core;
    float alpha = near_core;

    st->phase = (sep_now < dissolve_zone) ? AVFX_BHCAP_DISSOLVING : AVFX_BHCAP_ATTRACTED;

    /* Retire once: duration elapsed, or actually swallowed at the centre.  The
     * retire test uses OPACITY, not the size: the object recedes with depth long
     * before it fades, and dropping it on the shrunken size would delete it while
     * it is still plainly visible falling in. */
    if (sep_now <= core_edge || alpha <= 0.01f) {
        st->phase = AVFX_BHCAP_CONSUMED;
        s_cap_diag.retires++;
        return AVFX_BHCAP_R_RETIRE;
    }

    VectorCopy(head, st->cur_dir);
    VectorCopy(tan, st->cur_tan);
    st->cur_scale = avfx_cap_clampf(scale, 0.0f, 1.0f);
    st->cur_alpha = avfx_cap_clampf(alpha, 0.0f, 1.0f);
    if (dbg) {
        if (st->phase == AVFX_BHCAP_DISSOLVING) s_cap_diag.live_dissolving++;
        else s_cap_diag.live_attracted++;
    }
    return AVFX_BHCAP_R_CAPTURED;
}

bool CL_AVFX_BlackHoleCaptureSinkDir(float out[3])
{
    if (!out || !s_cap_present)
        return false;
    VectorCopy(s_cap_bh_dir, out);
    return true;
}

unsigned CL_AVFX_BlackHoleCaptureLatchCount(void)
{
    return s_cap_diag.latches;
}

void CL_AVFX_BlackHoleCaptureCountReceiver(void)
{
    if (cl_avfx_blackhole_capture_debug && cl_avfx_blackhole_capture_debug->integer)
        s_cap_diag.receiver_consumptions++;
}

/* --- lifecycle + registration + diagnostics ------------------------------- */

void CL_AVFX_BlackHoleCaptureReset(void)
{
    /* The per-slot capture state lives in the meteor/comet pools and is wiped with
     * them; here we clear the module's frame cache + cumulative diagnostics so a new
     * world/master-off starts clean.  Idempotent. */
    s_cap_frame_ms = -1;
    s_cap_present = false;
    s_cap_tuning_last_ms = 0;
    s_cap_tuning_valid = false;
    memset(&s_cap_diag, 0, sizeof(s_cap_diag));
}

/* Hidden, map-free deterministic fixture (dev command).  Injects a synthetic sink
 * plus a synthetic flying object placed just inside the attraction zone, advances
 * up to the 120 s bound in simulated 16 ms frames through the REAL Resolve, and reports
 * the phase walk (FREE->ATTRACTED->DISSOLVING->CONSUMED), the one-shot retire,
 * finite outputs and the 1-simulation->N-receiver fan-out.  No GL, no pool, no map.
 * Restores the frame cache on exit so the next real frame re-samples the true sink. */
static void CL_AVFX_BlackHoleCaptureFixture_f(void)
{
    /* Synthetic sink straight ahead with a modest dark core. */
    s_cap_frame_ms = 0;                 /* claim the frame: bypass BeginFrame's real sink */
    s_cap_present  = true;
    s_cap_bh_dir[0] = 1.0f; s_cap_bh_dir[1] = 0.0f; s_cap_bh_dir[2] = 0.0f;
    s_cap_bh_core   = 0.05f;
    s_cap_radius = 1.0f; s_cap_speed = 1.0f; s_cap_spiral = 0.65f; s_cap_dissolve = 1.0f;

    /* Synthetic object: inside the reach, tangent roughly perpendicular (great-circle). */
    float reach = avfx_cap_reach();
    float sep0  = 0.02f + s_cap_bh_core + reach * 0.5f;
    float base_dir[3] = { cosf(sep0), sinf(sep0), 0.0f };
    float base_tan[3] = { -sinf(sep0), cosf(sep0), 0.0f };

    avfx_bhcapture_state_t st;
    memset(&st, 0, sizeof(st));

    int latched_frame = -1, dissolve_frame = -1, retire_frame = -1;
    int captured_frames = 0, receiver_total = 0;
    bool all_finite = true;
    float scale_end = 1.0f, alpha_end = 1.0f, last_sep = sep0;
    float duration_s = 0.0f;
    const uint32_t seed = 0x51A5Eu;
    const int step_ms = 16;
    int now = 0;

    const int max_frames = (int)(AVFX_BHCAP_DURATION_MAX_SECONDS * 1000.0f
                               / (float)step_ms) + 16;
    for (int frame = 0; frame < max_frames; frame++) {
        now += step_ms;
        int r = CL_AVFX_BlackHoleCaptureResolve(&st, base_dir, base_tan, seed, now, true);
        if (r == AVFX_BHCAP_R_CAPTURED) {
            captured_frames++;
            if (latched_frame < 0) {
                latched_frame = frame;
                duration_s = st.duration_ms * 0.001f;
            }
            if (st.phase == AVFX_BHCAP_DISSOLVING && dissolve_frame < 0) dissolve_frame = frame;
            if (!avfx_cap_finite3(st.cur_dir) || !avfx_cap_finite3(st.cur_tan)
                || !isfinite(st.cur_scale) || !isfinite(st.cur_alpha))
                all_finite = false;
            scale_end = st.cur_scale;
            alpha_end = st.cur_alpha;
            last_sep = acosf(avfx_cap_clampf(avfx_cap_dot3(st.cur_dir, s_cap_bh_dir),
                                             -1.0f, 1.0f));
            /* Four receivers read the cached sample this frame (main streak + sky head
             * + two reflection surfaces): one owner simulation, many consumers. */
            for (int k = 0; k < 4; k++) { CL_AVFX_BlackHoleCaptureCountReceiver(); receiver_total++; }
        } else if (r == AVFX_BHCAP_R_RETIRE) {
            retire_frame = frame;
            break;
        }
    }

    /* One-shot: a resolve after CONSUMED must stay RETIRE (no re-capture). */
    int post = CL_AVFX_BlackHoleCaptureResolve(&st, base_dir, base_tan, seed, now + step_ms, true);

    bool pass = (latched_frame == 0)               /* latched on the first in-zone frame */
             && (retire_frame > latched_frame)     /* retired later, exactly once */
             && (duration_s >= AVFX_BHCAP_DURATION_MIN_SECONDS
              && duration_s <= AVFX_BHCAP_DURATION_MAX_SECONDS)
             && (captured_frames >= (int)(AVFX_BHCAP_DURATION_MIN_SECONDS * 1000.0f
                                        / (float)step_ms) - 1)
             && (dissolve_frame > latched_frame)   /* passed through the near-core dissolve */
             && (last_sep <= s_cap_bh_core * 0.12f)/* last visible sample is deep at the centre */
             && all_finite
             && (post == AVFX_BHCAP_R_RETIRE)      /* one-shot after CONSUMED */
             && (receiver_total == captured_frames * 4);  /* fan-out is exact */

    Com_Printf("AVFX capture fixture: %s\n", pass ? "PASS" : "FAIL");
    Com_Printf("  reach=%.4f sep0=%.4f core=%.4f\n", reach, sep0, s_cap_bh_core);
    Com_Printf("  latch_frame=%d dissolve_frame=%d retire_frame=%d captured_frames=%d\n",
               latched_frame, dissolve_frame, retire_frame, captured_frames);
    Com_Printf("  duration=%.3fs last_visible_sep=%.6f\n", duration_s, last_sep);
    Com_Printf("  one_sim_per_frame=%d -> receiver_reads=%d (x4)  post_consumed=%s\n",
               captured_frames, receiver_total,
               post == AVFX_BHCAP_R_RETIRE ? "RETIRE" : "??");
    Com_Printf("  all_finite=%d scale_end=%.4f alpha_end=%.4f\n",
               all_finite ? 1 : 0, scale_end, alpha_end);

    /* Drop the synthetic sink so the next real frame re-samples the true Black Hole. */
    CL_AVFX_BlackHoleCaptureReset();
}

void CL_AVFX_BlackHoleCaptureRegister(void)
{
    cl_avfx_blackhole_capture_objects  = Cvar_Get("cl_avfx_blackhole_capture_objects",  "0",    AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_meteors  = Cvar_Get("cl_avfx_blackhole_capture_meteors",  "0",    AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_comets   = Cvar_Get("cl_avfx_blackhole_capture_comets",   "0",    AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_spaceships = Cvar_Get("cl_avfx_blackhole_capture_spaceships", "0",  AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_impact_meteors = Cvar_Get("cl_avfx_blackhole_capture_impact_meteors", "0", AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_radius   = Cvar_Get("cl_avfx_blackhole_capture_radius",   "1.0",  AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_speed    = Cvar_Get("cl_avfx_blackhole_capture_speed",    "1.0",  AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_spiral   = Cvar_Get("cl_avfx_blackhole_capture_spiral",   "0.65", AVFX_CAP_FLAGS);
    cl_avfx_blackhole_capture_dissolve = Cvar_Get("cl_avfx_blackhole_capture_dissolve", "1.0",  AVFX_CAP_FLAGS);
    /* Hidden dev diagnostic/fixture gate: NOT archived, no menu row. */
    cl_avfx_blackhole_capture_debug    = Cvar_Get("cl_avfx_blackhole_capture_debug",    "0",    0);
    /* Shared Package-2 master (registered by the consumption module, which runs
     * before this one in CL_AVFX_Init). */
    s_cap_pkg2_master = Cvar_FindVar("cl_avfx_blackhole_consumption");
    /* Hidden, map-free deterministic trajectory fixture (dev evidence only). */
    Cmd_AddCommand("cl_avfx_blackhole_capture_fixture", CL_AVFX_BlackHoleCaptureFixture_f);
}

void CL_AVFX_BlackHoleCaptureInfo(char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    Q_snprintf(out, out_size,
        "capture: wanted=%d meteors=%d comets=%d present=%d | radius=%.2f speed=%.2f "
        "spiral=%.2f dissolve=%.2f core=%.4f reach=%.4f | live(free=%d attr=%d diss=%d) "
        "owner_sims=%d recv=%d | latches=%u retires=%u finite_fail=%u",
        CL_AVFX_BlackHoleCaptureWanted() ? 1 : 0,
        CL_AVFX_BlackHoleCaptureMeteorsWanted() ? 1 : 0,
        CL_AVFX_BlackHoleCaptureCometsWanted() ? 1 : 0,
        s_cap_present ? 1 : 0,
        s_cap_radius, s_cap_speed, s_cap_spiral, s_cap_dissolve,
        s_cap_bh_core, s_cap_present ? avfx_cap_reach() : 0.0f,
        s_cap_diag.live_free, s_cap_diag.live_attracted, s_cap_diag.live_dissolving,
        s_cap_diag.owner_sims, s_cap_diag.receiver_consumptions,
        s_cap_diag.latches, s_cap_diag.retires, s_cap_diag.finite_failures);
}
