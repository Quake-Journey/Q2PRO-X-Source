/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Moon dust + Earth matter client module.

Owns the Package 2 cvars and builds the immutable consumption descriptor once per
client frame from the shared, resolved Package 1 Black Hole and the resolved Moon/
Earth state.  No refresh consumer rereads a raw cvar; drawing samples the finished
descriptor.

Moon dust and the three Earth material lanes share one body-generic pipeline.  The
three additive receiver switches expose those finished streams to mirrors, BSP
water and puddles.  Sun ingestion, audio, object capture and surface lift remain
future work with no control or hidden partial implementation here.
*/
#include "client.h"
#include "avfx.h"
#include "avfx_black_hole_consumption.h"
#include "avfx_black_hole_surface_lift.h"
#include "avfx_mirror_surfaces.h"

#include <math.h>

/* Shared with the refresh core-angle authority (avfx_black_hole.c
 * AVFX_BH_SIZE_TO_RAD).  The consumption contract guard asserts the two match, so
 * the event-horizon size mapping is defined once in spirit even across the
 * client/refresh translation-unit boundary. */
#define AVFX_BHC_SIZE_TO_RAD   0.0030f
#define AVFX_BHC_THETA_MAX     1.55f     /* mirrors AVFX_BH_THETA_MAX */

#define AVFX_FLAGS  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* The Module owns these.  All three effect masters default 0, so an old config
 * and a fresh install both start with zero Phase 1 work. */
static cvar_t *cl_avfx_blackhole_consumption;             /* Package 2 master */
static cvar_t *cl_avfx_blackhole_consumption_intensity;   /* 0..3 */
static cvar_t *cl_avfx_blackhole_consumption_reach;       /* 0.25..3 */
static cvar_t *cl_avfx_blackhole_consumption_quality;     /* 0..3 */
static cvar_t *cl_avfx_blackhole_consume_celestials;      /* celestial parent */
static cvar_t *cl_avfx_blackhole_consume_moon;            /* Moon-dust master */
static cvar_t *cl_avfx_blackhole_consume_moon_strength;   /* 0..3 */
static cvar_t *cl_avfx_blackhole_consume_earth;           /* Earth-matter master (Phase 2) */
static cvar_t *cl_avfx_blackhole_consume_earth_strength;  /* 0..3 */
static cvar_t *cl_avfx_blackhole_consume_sun;             /* Sun-plasma master (Phase 3) */
static cvar_t *cl_avfx_blackhole_consume_sun_strength;    /* 0..3 */
static cvar_t *cl_avfx_blackhole_consume_stream_density;  /* 0.10..2 */
static cvar_t *cl_avfx_blackhole_consume_stream_width;    /* 0.25..3 */
static cvar_t *cl_avfx_blackhole_consume_stream_speed;    /* 0.10..4 */
static cvar_t *cl_avfx_blackhole_consume_stream_turbulence; /* 0..3 */
static cvar_t *cl_avfx_blackhole_consume_reflect_mirrors; /* additive, default off */
static cvar_t *cl_avfx_blackhole_consume_reflect_water;   /* additive, default off */
static cvar_t *cl_avfx_blackhole_consume_reflect_puddles; /* additive, default off */

/* Per-quality stream budgets (TZ §11).  Quality changes COUNTS only. */
static const int avfx_bhc_stream_budget[4] = { 8, 16, 24, 40 };

/* --- small local math (no dependency on avfx.c statics) ------------------- */

static inline float avfx_bhc_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float avfx_bhc_smoothstep(float e0, float e1, float x)
{
    if (e1 <= e0)
        return x < e0 ? 0.0f : 1.0f;
    float t = avfx_bhc_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline bool avfx_bhc_finite3(const float v[3])
{
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static inline float avfx_bhc_dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static bool avfx_bhc_normalize3(float v[3])
{
    float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(len > 1.0e-6f) || !isfinite(len))
        return false;
    float inv = 1.0f / len;
    v[0] *= inv; v[1] *= inv; v[2] *= inv;
    return true;
}

/* Deterministic FNV-1a over the map identity + Moon + stream index.  Never uses
 * realtime, camera, FOV or receiver count, so anchors stay put while the camera
 * moves (TZ §6). */
static uint32_t avfx_bhc_hash_str(uint32_t h, const char *s)
{
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

static uint32_t avfx_bhc_hash_f(uint32_t h, float f)
{
    union { float f; uint32_t u; } c;
    c.f = f;
    h ^= c.u;
    return h * 16777619u;
}

static float avfx_bhc_hash_unit(uint32_t h)   /* -> [0,1) */
{
    return (float)(h & 0xFFFFFFu) / (float)0x1000000u;
}

/* Build an orthonormal tangent basis around `n` (unit).  Handles the parallel/
 * antipodal degeneracy explicitly (TZ §6). */
static void avfx_bhc_basis(const float n[3], float u[3], float v[3])
{
    float ref[3] = { 0.0f, 0.0f, 1.0f };
    if (fabsf(n[2]) > 0.9f) { ref[0] = 1.0f; ref[2] = 0.0f; }
    /* u = normalize(ref - n*(ref.n)) */
    float d = avfx_bhc_dot3(ref, n);
    u[0] = ref[0] - n[0] * d;
    u[1] = ref[1] - n[1] * d;
    u[2] = ref[2] - n[2] * d;
    if (!avfx_bhc_normalize3(u)) { u[0] = 1.0f; u[1] = 0.0f; u[2] = 0.0f; }
    /* v = n x u */
    v[0] = n[1] * u[2] - n[2] * u[1];
    v[1] = n[2] * u[0] - n[0] * u[2];
    v[2] = n[0] * u[1] - n[1] * u[0];
}

/* --- gates ---------------------------------------------------------------- */

bool CL_AVFX_BlackHoleConsumptionWanted(void)
{
    if (!CL_AVFX_MasterEnabled())
        return false;
    if (!cl_avfx_blackhole_consumption || !cl_avfx_blackhole_consumption->integer)
        return false;
    if (!cl_avfx_blackhole_consume_celestials || !cl_avfx_blackhole_consume_celestials->integer)
        return false;
    /* At least one ingestion body must be enabled (Moon dust, Earth matter or Sun plasma). */
    const bool moon  = cl_avfx_blackhole_consume_moon  && cl_avfx_blackhole_consume_moon->integer;
    const bool earth = cl_avfx_blackhole_consume_earth && cl_avfx_blackhole_consume_earth->integer;
    const bool sun   = cl_avfx_blackhole_consume_sun   && cl_avfx_blackhole_consume_sun->integer;
    if (!moon && !earth && !sun)
        return false;
    /* Package 1 Black Hole must itself be wanted; the matter has no sink otherwise. */
    return CL_AVFX_BlackHoleWanted();
}

int CL_AVFX_BlackHoleConsumptionReflectionMask(void)
{
    /* The three switches now cover both celestial ingestion streams and the
     * Package-2 surface-matter stream.  Requiring a Moon/Earth/Sun stream here
     * silently killed surface-only reflections even though its immutable
     * snapshot was live.  Individual renderers still self-gate and do zero
     * geometry work when their own stream is absent. */
    if (!CL_AVFX_BlackHoleConsumptionWanted() && !CL_AVFX_SurfaceLift_Wanted())
        return 0;

    /* Existing receiver parent + Celestial bodies category remain authoritative.
     * These three controls are additional opt-ins, never alternative masters. */
    const int parent = CL_AVFX_PlanetReflectionWanted();
    int mask = 0;
    if ((parent & AVFX_PLANET_REFLECT_PUDDLES) &&
        cl_avfx_blackhole_consume_reflect_puddles &&
        cl_avfx_blackhole_consume_reflect_puddles->integer)
        mask |= AVFX_PLANET_REFLECT_PUDDLES;
    if ((parent & AVFX_PLANET_REFLECT_WATER) &&
        cl_avfx_blackhole_consume_reflect_water &&
        cl_avfx_blackhole_consume_reflect_water->integer)
        mask |= AVFX_PLANET_REFLECT_WATER;
    if (CL_AVFX_MirrorPlanetReflectWanted() &&
        cl_avfx_blackhole_consume_reflect_mirrors &&
        cl_avfx_blackhole_consume_reflect_mirrors->integer)
        mask |= AVFX_PLANET_REFLECT_MIRRORS;
    return mask;
}

/* --- descriptor build ----------------------------------------------------- */

static avfx_bh_consumption_desc_t s_bhc_cache;
static int                        s_bhc_cache_frame = -1;
static bool                       s_bhc_cache_valid;
static const char                *s_bhc_reason = "unbuilt";

/* Bounded Earth live-disappearance drain (parent-TZ <=250 ms).  When a live Earth
 * that was being ingested disappears (drops below the horizon / body toggled off /
 * moves out of reach) while the Earth consumption master and the shared prerequisites
 * stay on and the map is unchanged, the LAST valid Earth records keep being submitted
 * with a linearly fading factor for <=250 ms, then reach exact zero.  It never
 * generates new sources and never dereferences absent/non-finite live Earth state.
 * Package/global/parent/BH/map teardown wipes it immediately. */
#define AVFX_BHC_EARTH_DRAIN_MS 250
static struct {
    bool  active;      /* have cached, still-valid-to-drain Earth records */
    int   start_ms;    /* cls.realtime at drain start; 0 = live (not draining yet) */
    char  map[MAX_QPATH];
    avfx_bh_earth_stream_t streams[AVFX_BH_DUST_MAX_STREAMS];
    int   count;
    float dir[3], radius, sep, gap, reach, nearf, factor;
} s_earth_drain;

static void avfx_bhc_earth_drain_wipe(void)
{
    s_earth_drain.active = false;
    s_earth_drain.start_ms = 0;
    s_earth_drain.count = 0;
}

/* Bounded Sun live-disappearance drain (parent-TZ <=250 ms), independent of the
 * Earth drain.  Mirrors the Earth contract exactly: the last valid Sun records keep
 * being submitted with a linearly fading factor for <=250 ms after a live Sun
 * disappears, then reach exact zero; it never regenerates sources or dereferences
 * absent/non-finite live Sun.  Package/global/parent/BH/map teardown wipes it. */
#define AVFX_BHC_SUN_DRAIN_MS 250
static struct {
    bool  active;
    int   start_ms;
    char  map[MAX_QPATH];
    avfx_bh_sun_stream_t streams[AVFX_BH_DUST_MAX_STREAMS];
    int   count;
    float dir[3], radius, sep, gap, reach, nearf, factor;
} s_sun_drain;

static void avfx_bhc_sun_drain_wipe(void)
{
    s_sun_drain.active = false;
    s_sun_drain.start_ms = 0;
    s_sun_drain.count = 0;
}

/* Shared spherical source/control anchor for one ingestion stream around a body.
 * Reproduces the accepted Moon anchor math exactly (limb majority + observer-facing
 * hemisphere via real projected sphere depth + great-circle control with bounded
 * curl).  `src_r_scale` lets Earth atmosphere lift slightly above the solid radius
 * while its water/rock lanes start on the surface; Moon always passes 1.0. */
static void avfx_bhc_anchor_stream(uint32_t base, int i, const float body_dir[3],
                                   float body_radius, const float bh_dir[3],
                                   float turbulence, float src_r_scale,
                                   float bu[3], float bv[3], float facing,
                                   float out_src[3], float out_ctrl[3],
                                   float *out_seed, float *out_bias,
                                   float *out_source_depth)
{
    uint32_t h  = avfx_bhc_hash_f(base ^ (uint32_t)(i * 2654435761u), (float)i);
    float s0 = avfx_bhc_hash_unit(h);
    float s1 = avfx_bhc_hash_unit(h * 16777619u ^ 0x9e3779b9u);
    float s2 = avfx_bhc_hash_unit(h * 2246822519u ^ 0x85ebca6bu);
    float spread = (s0 - 0.5f) * 2.6f;
    float ang    = facing + spread;
    float bias   = 1.0f - avfx_bhc_clampf(fabsf(spread) / 1.31f, 0.0f, 1.0f);
    const bool face_source = ((i + (int)(base & 3u)) % 3) == 0;
    float source_depth = face_source ? (0.28f + 0.62f * s2) : 0.0f;
    float projected_radius = face_source ? sqrtf(1.0f - source_depth * source_depth) : 1.0f;
    float src_r = face_source
                ? body_radius * projected_radius * (0.96f + 0.03f * s1) * src_r_scale
                : body_radius * (1.02f + 0.06f * s1) * src_r_scale;
    float ca = cosf(src_r), sa = sinf(src_r);
    float dirp[3] = { cosf(ang) * bu[0] + sinf(ang) * bv[0],
                      cosf(ang) * bu[1] + sinf(ang) * bv[1],
                      cosf(ang) * bu[2] + sinf(ang) * bv[2] };
    float src[3] = { ca * body_dir[0] + sa * dirp[0],
                     ca * body_dir[1] + sa * dirp[1],
                     ca * body_dir[2] + sa * dirp[2] };
    avfx_bhc_normalize3(src);
    float mid[3] = { 0.5f * (src[0] + bh_dir[0]),
                     0.5f * (src[1] + bh_dir[1]),
                     0.5f * (src[2] + bh_dir[2]) };
    if (!avfx_bhc_normalize3(mid)) { VectorCopy(src, mid); }
    float perp[3] = { src[1] * bh_dir[2] - src[2] * bh_dir[1],
                      src[2] * bh_dir[0] - src[0] * bh_dir[2],
                      src[0] * bh_dir[1] - src[1] * bh_dir[0] };
    float curl = (s1 - 0.5f) * 0.35f * turbulence;
    if (avfx_bhc_normalize3(perp)) {
        mid[0] += perp[0] * curl; mid[1] += perp[1] * curl; mid[2] += perp[2] * curl;
        avfx_bhc_normalize3(mid);
    }
    VectorCopy(src, out_src);
    VectorCopy(mid, out_ctrl);
    *out_seed = s0;
    *out_bias = bias;
    *out_source_depth = source_depth;
}

/* Monotonic size/distance interaction factor shared by both bodies.  Smaller gap
 * and larger Black-Hole core can never reduce it; body size affects both source
 * geometry (radius) and reach; all extremes stay finite. */
static float avfx_bhc_interaction(const float body_dir[3], float body_radius,
                                  const float bh_dir[3], float bh_core,
                                  float intensity, float reach_cvar, float strength,
                                  float *out_sep, float *out_gap,
                                  float *out_reach, float *out_nearf)
{
    float sep = acosf(avfx_bhc_clampf(avfx_bhc_dot3(body_dir, bh_dir), -1.0f, 1.0f));
    float gap = sep - body_radius - bh_core;
    if (gap < 0.0f) gap = 0.0f;
    float reach = avfx_bhc_clampf((4.0f + 8.0f * reach_cvar) * bh_core
                                  + body_radius + 0.18f * reach_cvar, 0.04f, 2.20f);
    float nearf = 1.0f - avfx_bhc_smoothstep(0.0f, reach, gap);
    float bhsz  = avfx_bhc_smoothstep(0.003f, 0.22f, bh_core);
    float factor = avfx_bhc_clampf(intensity * strength
                                   * powf(nearf, 0.75f) * (0.45f + 0.55f * bhsz),
                                   0.0f, 1.0f);
    *out_sep = sep; *out_gap = gap; *out_reach = reach; *out_nearf = nearf;
    return factor;
}

static bool avfx_bhc_build(avfx_bh_consumption_desc_t *out)
{
    memset(out, 0, sizeof(*out));
    s_bhc_reason = "off";

    if (!CL_AVFX_BlackHoleConsumptionWanted())
        { avfx_bhc_earth_drain_wipe(); avfx_bhc_sun_drain_wipe(); return false; }   /* package/parent/global off */

    /* Resolved Black Hole (the shared sink) — never re-derived. */
    avfx_black_hole_desc_t bh;
    if (!CL_AVFX_GetBlackHole(&bh) || !bh.present)
        { avfx_bhc_earth_drain_wipe(); avfx_bhc_sun_drain_wipe(); s_bhc_reason = "no_blackhole"; return false; }
    float bh_dir[3] = { bh.direction[0], bh.direction[1], bh.direction[2] };
    if (!avfx_bhc_finite3(bh_dir) || !avfx_bhc_normalize3(bh_dir))
        { avfx_bhc_earth_drain_wipe(); avfx_bhc_sun_drain_wipe(); s_bhc_reason = "bad_bh_dir"; return false; }
    /* Core (event-horizon shadow) half-angle == Package 1 theta_s. */
    float bh_core = avfx_bhc_clampf(bh.angular_size * AVFX_BHC_SIZE_TO_RAD * bh.shadow_radius,
                                    1.0e-4f, AVFX_BHC_THETA_MAX);

    /* Shared resolved scalars. */
    float intensity     = avfx_bhc_clampf(cl_avfx_blackhole_consumption_intensity->value, 0.0f, 3.0f);
    float reach_cvar    = avfx_bhc_clampf(cl_avfx_blackhole_consumption_reach->value, 0.25f, 3.0f);
    int   quality       = (int)avfx_bhc_clampf((float)cl_avfx_blackhole_consumption_quality->integer, 0.0f, 3.0f);

    VectorCopy(bh_dir, out->bh_dir);
    out->bh_core_angle = bh_core;
    out->stream_density    = avfx_bhc_clampf(cl_avfx_blackhole_consume_stream_density->value, 0.10f, 2.0f);
    out->stream_width      = avfx_bhc_clampf(cl_avfx_blackhole_consume_stream_width->value, 0.25f, 3.0f);
    out->stream_speed      = avfx_bhc_clampf(cl_avfx_blackhole_consume_stream_speed->value, 0.10f, 4.0f);
    out->stream_turbulence = avfx_bhc_clampf(cl_avfx_blackhole_consume_stream_turbulence->value, 0.0f, 3.0f);
    out->quality = quality;
    /* Deterministic travel phase from a stable clock (an animation parameter, NOT
     * a seed; anchors never see it). */
    out->anim_phase = (float)cls.realtime * 0.001f * out->stream_speed;

    int budget = avfx_bhc_stream_budget[quality];
    int count  = (int)(budget * avfx_bhc_clampf(out->stream_density, 0.10f, 2.0f) + 0.5f);
    if (count > budget) count = budget;
    if (count > AVFX_BH_DUST_MAX_STREAMS) count = AVFX_BH_DUST_MAX_STREAMS;
    if (count < 1) count = 1;

    bool moon_ok = false, earth_ok = false, sun_ok = false;
    uint32_t moon_base = 0;

    /* ---- Moon lane (byte-identical to the accepted Phase 1 output) ---------- */
    if (cl_avfx_blackhole_consume_moon && cl_avfx_blackhole_consume_moon->integer) {
        float sun_dir[4], sun_col[4], moon_dir4[4], moon_phase[4];
        CL_AVFX_GetCelestial(sun_dir, sun_col, moon_dir4, moon_phase);
        float moon_dir[3] = { moon_dir4[0], moon_dir4[1], moon_dir4[2] };
        float moon_size = moon_dir4[3];
        if (avfx_bhc_finite3(moon_dir) && avfx_bhc_normalize3(moon_dir)
            && moon_size > 0.0f && isfinite(moon_size)) {
            float moon_cos_core = avfx_bhc_clampf(1.0f - 0.00030f * moon_size, 0.001f, 1.0f);
            float moon_radius   = acosf(avfx_bhc_clampf(moon_cos_core, -1.0f, 1.0f));
            float moon_strength = avfx_bhc_clampf(cl_avfx_blackhole_consume_moon_strength->value, 0.0f, 3.0f);
            float sep, gap, reach, nearf;
            float factor = avfx_bhc_interaction(moon_dir, moon_radius, bh_dir, bh_core,
                                                intensity, reach_cvar, moon_strength,
                                                &sep, &gap, &reach, &nearf);
            if (factor > 1.0e-4f && isfinite(factor)) {
                VectorCopy(moon_dir, out->moon_dir);
                out->moon_radius = moon_radius;
                out->separation = sep; out->gap = gap; out->reach = reach;
                out->near_factor = nearf; out->factor = factor;

                float mu[3], mv[3];
                avfx_bhc_basis(moon_dir, mu, mv);
                float to_bh[3] = { bh_dir[0] - moon_dir[0] * avfx_bhc_dot3(bh_dir, moon_dir),
                                   bh_dir[1] - moon_dir[1] * avfx_bhc_dot3(bh_dir, moon_dir),
                                   bh_dir[2] - moon_dir[2] * avfx_bhc_dot3(bh_dir, moon_dir) };
                float facing = 0.0f;
                if (avfx_bhc_normalize3(to_bh))
                    facing = atan2f(avfx_bhc_dot3(to_bh, mv), avfx_bhc_dot3(to_bh, mu));

                uint32_t base = avfx_bhc_hash_str(2166136261u, cl.mapname[0] ? cl.mapname : "nomap");
                base = avfx_bhc_hash_f(base, moon_dir[0]);
                base = avfx_bhc_hash_f(base, moon_dir[1]);
                base = avfx_bhc_hash_f(base, moon_dir[2]);
                moon_base = base;

                for (int i = 0; i < count; i++) {
                    avfx_bhc_anchor_stream(base, i, moon_dir, moon_radius, bh_dir,
                                           out->stream_turbulence, 1.0f, mu, mv, facing,
                                           out->streams[i].src, out->streams[i].ctrl,
                                           &out->streams[i].seed, &out->streams[i].bias,
                                           &out->streams[i].source_depth);
                }
                out->stream_count = count;
                moon_ok = true;
            } else {
                s_bhc_reason = "factor_zero";
            }
        } else {
            s_bhc_reason = "no_moon";
        }
    }

    /* ---- Earth lane (Phase 2) + bounded live-disappearance drain ----------- */
    const char *mapid = cl.mapname[0] ? cl.mapname : "nomap";
    if (strcmp(s_earth_drain.map, mapid) != 0)
        avfx_bhc_earth_drain_wipe();   /* map change wipes immediately */

    if (cl_avfx_blackhole_consume_earth && cl_avfx_blackhole_consume_earth->integer) {
        bool earth_live = false;
        if (CL_AVFX_EarthEnabled()) {
            float earth_dir4[4], earth_phase4[4];
            CL_AVFX_GetEarth(earth_dir4, earth_phase4);
            float earth_dir[3] = { earth_dir4[0], earth_dir4[1], earth_dir4[2] };
            float earth_size = earth_dir4[3];
            /* Presence must match the body shaders (shader.c: `.y > 0.001 ||
             * .w > 0.001`): .y = final (horizon-gated) brightness, .w =
             * horizon-gated dark-side visibility.  A lit Earth with dark-side
             * visibility 0 is still drawn, so it must still be ingested.  Reject
             * non-finite phase. */
            float earth_bright  = earth_phase4[1];   /* .y */
            float earth_darkvis = earth_phase4[3];   /* .w */
            bool  earth_visible = isfinite(earth_bright) && isfinite(earth_darkvis)
                                && (earth_bright > 0.001f || earth_darkvis > 0.001f);
            if (avfx_bhc_finite3(earth_dir) && avfx_bhc_normalize3(earth_dir)
                && earth_size > 0.0f && isfinite(earth_size) && earth_visible) {
                /* Canonical Earth angular radius (VERIFIED shader.c:4767 cos_core). */
                float earth_cos_core = avfx_bhc_clampf(1.0f - 0.00030f * earth_size, 0.001f, 1.0f);
                float earth_radius   = acosf(avfx_bhc_clampf(earth_cos_core, -1.0f, 1.0f));
                float earth_strength = avfx_bhc_clampf(cl_avfx_blackhole_consume_earth_strength->value, 0.0f, 3.0f);
                float sep, gap, reach, nearf;
                float factor = avfx_bhc_interaction(earth_dir, earth_radius, bh_dir, bh_core,
                                                    intensity, reach_cvar, earth_strength,
                                                    &sep, &gap, &reach, &nearf);
                if (factor > 1.0e-4f && isfinite(factor)) {
                    out->earth_present = 1;
                    VectorCopy(earth_dir, out->earth_dir);
                    out->earth_radius = earth_radius;
                    out->earth_separation = sep; out->earth_gap = gap; out->earth_reach = reach;
                    out->earth_near_factor = nearf; out->earth_factor = factor;

                    float eu[3], ev[3];
                    avfx_bhc_basis(earth_dir, eu, ev);
                    float to_bh[3] = { bh_dir[0] - earth_dir[0] * avfx_bhc_dot3(bh_dir, earth_dir),
                                       bh_dir[1] - earth_dir[1] * avfx_bhc_dot3(bh_dir, earth_dir),
                                       bh_dir[2] - earth_dir[2] * avfx_bhc_dot3(bh_dir, earth_dir) };
                    float facing = 0.0f;
                    if (avfx_bhc_normalize3(to_bh))
                        facing = atan2f(avfx_bhc_dot3(to_bh, ev), avfx_bhc_dot3(to_bh, eu));

                    uint32_t ebase = avfx_bhc_hash_str(2166136261u, mapid);
                    ebase = avfx_bhc_hash_f(ebase, earth_dir[0]);
                    ebase = avfx_bhc_hash_f(ebase, earth_dir[1]);
                    ebase = avfx_bhc_hash_f(ebase, earth_dir[2]);
                    ebase = avfx_bhc_hash_str(ebase, "earth");

                    /* Earth needs at least one stream per material lane so every lane
                     * is present even at Low quality + minimum density (the Moon
                     * budget is left untouched).  Bounded by the shared max. */
                    int ecount = count;
                    if (ecount < AVFX_BH_EARTH_MAT_LANES) ecount = AVFX_BH_EARTH_MAT_LANES;
                    if (ecount > AVFX_BH_DUST_MAX_STREAMS) ecount = AVFX_BH_DUST_MAX_STREAMS;
                    for (int i = 0; i < ecount; i++) {
                        /* Deterministic material lane in the canonical domain (1..3):
                         * the first three streams always cover all lanes, the rest
                         * are hash-scattered to avoid a three-stripe pattern. */
                        int lane;
                        if (i < AVFX_BH_EARTH_MAT_LANES) {
                            lane = (i + (int)(ebase % 3u)) % AVFX_BH_EARTH_MAT_LANES;
                        } else {
                            uint32_t mh = avfx_bhc_hash_f(ebase ^ 0x1234567u, (float)(i * 3 + 1));
                            lane = (int)(avfx_bhc_hash_unit(mh) * (float)AVFX_BH_EARTH_MAT_LANES);
                            if (lane >= AVFX_BH_EARTH_MAT_LANES) lane = AVFX_BH_EARTH_MAT_LANES - 1;
                        }
                        int material = AVFX_BH_EARTH_MAT_FIRST + lane;   /* 1..3 */
                        float src_r_scale = (material == AVFX_BH_EARTH_MAT_ATMOSPHERE)
                                          ? 1.045f : 0.995f;
                        avfx_bhc_anchor_stream(ebase, i, earth_dir, earth_radius, bh_dir,
                                               out->stream_turbulence, src_r_scale, eu, ev, facing,
                                               out->earth_streams[i].src, out->earth_streams[i].ctrl,
                                               &out->earth_streams[i].seed, &out->earth_streams[i].bias,
                                               &out->earth_streams[i].source_depth);
                        out->earth_streams[i].material = material;
                    }
                    out->earth_stream_count = ecount;
                    earth_ok = true;
                    earth_live = true;

                    /* Cache the LIVE records for a future <=250 ms drain. */
                    s_earth_drain.active = true;
                    s_earth_drain.start_ms = 0;
                    Q_strlcpy(s_earth_drain.map, mapid, sizeof(s_earth_drain.map));
                    VectorCopy(earth_dir, s_earth_drain.dir);
                    s_earth_drain.radius = earth_radius; s_earth_drain.sep = sep;
                    s_earth_drain.gap = gap; s_earth_drain.reach = reach;
                    s_earth_drain.nearf = nearf; s_earth_drain.factor = factor;
                    s_earth_drain.count = ecount;
                    memcpy(s_earth_drain.streams, out->earth_streams,
                           (size_t)ecount * sizeof(out->earth_streams[0]));
                }
            }
        }
        if (!earth_live) {
            /* Earth master ON but the body is not live: drain the LAST valid
             * records for <=250 ms.  Never regenerate sources; never dereference
             * absent/non-finite live Earth. */
            if (s_earth_drain.active) {
                if (s_earth_drain.start_ms == 0)
                    s_earth_drain.start_ms = cls.realtime ? cls.realtime : 1;
                int elapsed = cls.realtime - s_earth_drain.start_ms;
                if (elapsed >= 0 && elapsed <= AVFX_BHC_EARTH_DRAIN_MS) {
                    float fade = 1.0f - (float)elapsed / (float)AVFX_BHC_EARTH_DRAIN_MS;
                    out->earth_present = 1;
                    VectorCopy(s_earth_drain.dir, out->earth_dir);
                    out->earth_radius = s_earth_drain.radius;
                    out->earth_separation = s_earth_drain.sep;
                    out->earth_gap = s_earth_drain.gap;
                    out->earth_reach = s_earth_drain.reach;
                    out->earth_near_factor = s_earth_drain.nearf;
                    out->earth_factor = s_earth_drain.factor * fade;
                    memcpy(out->earth_streams, s_earth_drain.streams,
                           (size_t)s_earth_drain.count * sizeof(out->earth_streams[0]));
                    out->earth_stream_count = s_earth_drain.count;
                    earth_ok = true;
                    if (!moon_ok) s_bhc_reason = "earth_drain";
                } else {
                    avfx_bhc_earth_drain_wipe();
                    if (!moon_ok) s_bhc_reason = "no_earth";
                }
            } else if (!moon_ok) {
                s_bhc_reason = "no_earth";
            }
        }
    } else {
        /* Earth consumption master OFF = explicit disable = immediate wipe. */
        avfx_bhc_earth_drain_wipe();
    }

    /* ---- Sun lane (Phase 3) + bounded live-disappearance drain ------------- */
    if (strcmp(s_sun_drain.map, mapid) != 0)
        avfx_bhc_sun_drain_wipe();   /* map change wipes immediately */

    if (cl_avfx_blackhole_consume_sun && cl_avfx_blackhole_consume_sun->integer) {
        bool sun_live = false;
        float sun_dir4[4], sun_col4[4], moon_dir4b[4], moon_phaseb[4];
        CL_AVFX_GetCelestial(sun_dir4, sun_col4, moon_dir4b, moon_phaseb);
        float sun_dir[3] = { sun_dir4[0], sun_dir4[1], sun_dir4[2] };
        float sun_size = sun_dir4[3];
        /* Presence matches every drawn-Sun consumer: sun_color.a (final brightness)
         * > 0.001 AND a finite non-zero direction (shader.c:4223, main.c:18571,
         * avfx_planet_reflection.c:451).  The Sun has NO dark-side channel — a Sun
         * with brightness 0 is simply absent. */
        float sun_bright = sun_col4[3];
        bool  sun_visible = isfinite(sun_bright) && sun_bright > 0.001f;
        if (avfx_bhc_finite3(sun_dir) && avfx_bhc_normalize3(sun_dir)
            && sun_size > 0.0f && isfinite(sun_size) && sun_visible) {
            /* Sun angular radius uses the DRAWN Sun-disk constant 0.00022 (NOT the
             * Moon/Earth 0.00030), so the plasma source aligns with the drawn Sun
             * silhouette (shader.c:4227 / main.c:18577). */
            float sun_cos_core = avfx_bhc_clampf(1.0f - 0.00022f * sun_size, 0.001f, 1.0f);
            float sun_radius   = acosf(avfx_bhc_clampf(sun_cos_core, -1.0f, 1.0f));
            float sun_strength = avfx_bhc_clampf(cl_avfx_blackhole_consume_sun_strength->value, 0.0f, 3.0f);
            float sep, gap, reach, nearf;
            float factor = avfx_bhc_interaction(sun_dir, sun_radius, bh_dir, bh_core,
                                                intensity, reach_cvar, sun_strength,
                                                &sep, &gap, &reach, &nearf);
            if (factor > 1.0e-4f && isfinite(factor)) {
                out->sun_present = 1;
                VectorCopy(sun_dir, out->sun_dir);
                out->sun_radius = sun_radius;
                out->sun_separation = sep; out->sun_gap = gap; out->sun_reach = reach;
                out->sun_near_factor = nearf; out->sun_factor = factor;

                float su[3], sv[3];
                avfx_bhc_basis(sun_dir, su, sv);
                float to_bh[3] = { bh_dir[0] - sun_dir[0] * avfx_bhc_dot3(bh_dir, sun_dir),
                                   bh_dir[1] - sun_dir[1] * avfx_bhc_dot3(bh_dir, sun_dir),
                                   bh_dir[2] - sun_dir[2] * avfx_bhc_dot3(bh_dir, sun_dir) };
                float facing = 0.0f;
                if (avfx_bhc_normalize3(to_bh))
                    facing = atan2f(avfx_bhc_dot3(to_bh, sv), avfx_bhc_dot3(to_bh, su));

                uint32_t sbase = avfx_bhc_hash_str(2166136261u, mapid);
                sbase = avfx_bhc_hash_f(sbase, sun_dir[0]);
                sbase = avfx_bhc_hash_f(sbase, sun_dir[1]);
                sbase = avfx_bhc_hash_f(sbase, sun_dir[2]);
                sbase = avfx_bhc_hash_str(sbase, "sun");

                /* Sun needs at least one stream per plasma lane so every lane appears
                 * even at Low quality + minimum density (Moon/Earth budgets untouched). */
                int scount = count;
                if (scount < AVFX_BH_SUN_MAT_LANES) scount = AVFX_BH_SUN_MAT_LANES;
                if (scount > AVFX_BH_DUST_MAX_STREAMS) scount = AVFX_BH_DUST_MAX_STREAMS;
                for (int i = 0; i < scount; i++) {
                    /* Deterministic plasma lane in the canonical domain (4..6): first
                     * three streams cover all lanes, the rest are hash-scattered. */
                    int lane;
                    if (i < AVFX_BH_SUN_MAT_LANES) {
                        lane = (i + (int)(sbase % 3u)) % AVFX_BH_SUN_MAT_LANES;
                    } else {
                        uint32_t mh = avfx_bhc_hash_f(sbase ^ 0x7654321u, (float)(i * 3 + 2));
                        lane = (int)(avfx_bhc_hash_unit(mh) * (float)AVFX_BH_SUN_MAT_LANES);
                        if (lane >= AVFX_BH_SUN_MAT_LANES) lane = AVFX_BH_SUN_MAT_LANES - 1;
                    }
                    int material = AVFX_BH_SUN_MAT_FIRST + lane;   /* 4..6 */
                    /* Coronal wisps lift slightly above the photosphere; filaments and
                     * hot knots launch from the surface (mirrors Earth atmosphere lift). */
                    float src_r_scale = (material == AVFX_BH_SUN_MAT_WISP) ? 1.045f : 0.995f;
                    avfx_bhc_anchor_stream(sbase, i, sun_dir, sun_radius, bh_dir,
                                           out->stream_turbulence, src_r_scale, su, sv, facing,
                                           out->sun_streams[i].src, out->sun_streams[i].ctrl,
                                           &out->sun_streams[i].seed, &out->sun_streams[i].bias,
                                           &out->sun_streams[i].source_depth);
                    out->sun_streams[i].material = material;
                }
                out->sun_stream_count = scount;
                sun_ok = true;
                sun_live = true;

                /* Cache the LIVE records for a future <=250 ms drain. */
                s_sun_drain.active = true;
                s_sun_drain.start_ms = 0;
                Q_strlcpy(s_sun_drain.map, mapid, sizeof(s_sun_drain.map));
                VectorCopy(sun_dir, s_sun_drain.dir);
                s_sun_drain.radius = sun_radius; s_sun_drain.sep = sep;
                s_sun_drain.gap = gap; s_sun_drain.reach = reach;
                s_sun_drain.nearf = nearf; s_sun_drain.factor = factor;
                s_sun_drain.count = scount;
                memcpy(s_sun_drain.streams, out->sun_streams,
                       (size_t)scount * sizeof(out->sun_streams[0]));
            }
        }
        if (!sun_live) {
            /* Sun master ON but the body is not live: drain the LAST valid records for
             * <=250 ms.  Never regenerate sources; never dereference absent Sun. */
            if (s_sun_drain.active) {
                if (s_sun_drain.start_ms == 0)
                    s_sun_drain.start_ms = cls.realtime ? cls.realtime : 1;
                int elapsed = cls.realtime - s_sun_drain.start_ms;
                if (elapsed >= 0 && elapsed <= AVFX_BHC_SUN_DRAIN_MS) {
                    float fade = 1.0f - (float)elapsed / (float)AVFX_BHC_SUN_DRAIN_MS;
                    out->sun_present = 1;
                    VectorCopy(s_sun_drain.dir, out->sun_dir);
                    out->sun_radius = s_sun_drain.radius;
                    out->sun_separation = s_sun_drain.sep;
                    out->sun_gap = s_sun_drain.gap;
                    out->sun_reach = s_sun_drain.reach;
                    out->sun_near_factor = s_sun_drain.nearf;
                    out->sun_factor = s_sun_drain.factor * fade;
                    memcpy(out->sun_streams, s_sun_drain.streams,
                           (size_t)s_sun_drain.count * sizeof(out->sun_streams[0]));
                    out->sun_stream_count = s_sun_drain.count;
                    sun_ok = true;
                    if (!moon_ok && !earth_ok) s_bhc_reason = "sun_drain";
                } else {
                    avfx_bhc_sun_drain_wipe();
                }
            }
        }
    } else {
        /* Sun consumption master OFF = explicit disable = immediate wipe. */
        avfx_bhc_sun_drain_wipe();
    }

    if (!moon_ok && !earth_ok && !sun_ok)
        return false;

    out->present = 1;

    /* Generation from every resolved STATIC instance input (never the clock).
     * The renderer now keeps immutable per-grain instances across animation
     * frames, so quality/density/width/turbulence/speed must invalidate that cache
     * explicitly when the user changes them. */
    uint32_t g;
    if (moon_ok) {
        g = moon_base;
        g = avfx_bhc_hash_f(g, bh_dir[0]); g = avfx_bhc_hash_f(g, bh_dir[1]); g = avfx_bhc_hash_f(g, bh_dir[2]);
        g = avfx_bhc_hash_f(g, bh_core);   g = avfx_bhc_hash_f(g, out->moon_radius);
        g = avfx_bhc_hash_f(g, out->factor); g = avfx_bhc_hash_f(g, (float)out->stream_count);
    } else {
        g = avfx_bhc_hash_str(2166136261u, cl.mapname[0] ? cl.mapname : "nomap");
        g = avfx_bhc_hash_f(g, bh_dir[0]); g = avfx_bhc_hash_f(g, bh_dir[1]); g = avfx_bhc_hash_f(g, bh_dir[2]);
        g = avfx_bhc_hash_f(g, bh_core);
    }
    g = avfx_bhc_hash_f(g, (float)out->quality);
    g = avfx_bhc_hash_f(g, out->stream_density);
    g = avfx_bhc_hash_f(g, out->stream_width);
    g = avfx_bhc_hash_f(g, out->stream_turbulence);
    g = avfx_bhc_hash_f(g, out->stream_speed);
    if (earth_ok) {
        g = avfx_bhc_hash_str(g, "earth");
        g = avfx_bhc_hash_f(g, out->earth_dir[0]); g = avfx_bhc_hash_f(g, out->earth_dir[1]);
        g = avfx_bhc_hash_f(g, out->earth_dir[2]); g = avfx_bhc_hash_f(g, out->earth_radius);
        g = avfx_bhc_hash_f(g, out->earth_factor); g = avfx_bhc_hash_f(g, (float)out->earth_stream_count);
    }
    if (sun_ok) {
        g = avfx_bhc_hash_str(g, "sun");
        g = avfx_bhc_hash_f(g, out->sun_dir[0]); g = avfx_bhc_hash_f(g, out->sun_dir[1]);
        g = avfx_bhc_hash_f(g, out->sun_dir[2]); g = avfx_bhc_hash_f(g, out->sun_radius);
        g = avfx_bhc_hash_f(g, out->sun_factor); g = avfx_bhc_hash_f(g, (float)out->sun_stream_count);
    }
    out->generation = g;

    s_bhc_reason = "active";
    return true;
}

bool CL_AVFX_GetBlackHoleConsumption(avfx_bh_consumption_desc_t *out)
{
    if (!out)
        return false;
    /* One build per client frame; every consumer this frame shares it. */
    if (s_bhc_cache_frame != cls.realtime) {
        s_bhc_cache_valid = avfx_bhc_build(&s_bhc_cache);
        s_bhc_cache_frame = cls.realtime;
    }
    *out = s_bhc_cache;
    return s_bhc_cache_valid && out->present;
}

/* --- registration --------------------------------------------------------- */

void CL_AVFX_BlackHoleConsumptionRegister(void)
{
    cl_avfx_blackhole_consumption             = Cvar_Get("cl_avfx_blackhole_consumption",             "0",   AVFX_FLAGS);
    cl_avfx_blackhole_consumption_intensity   = Cvar_Get("cl_avfx_blackhole_consumption_intensity",   "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consumption_reach       = Cvar_Get("cl_avfx_blackhole_consumption_reach",       "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consumption_quality     = Cvar_Get("cl_avfx_blackhole_consumption_quality",     "2",   AVFX_FLAGS);
    cl_avfx_blackhole_consume_celestials      = Cvar_Get("cl_avfx_blackhole_consume_celestials",      "0",   AVFX_FLAGS);
    cl_avfx_blackhole_consume_moon            = Cvar_Get("cl_avfx_blackhole_consume_moon",            "0",   AVFX_FLAGS);
    cl_avfx_blackhole_consume_moon_strength   = Cvar_Get("cl_avfx_blackhole_consume_moon_strength",   "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_earth           = Cvar_Get("cl_avfx_blackhole_consume_earth",           "0",   AVFX_FLAGS);
    cl_avfx_blackhole_consume_earth_strength  = Cvar_Get("cl_avfx_blackhole_consume_earth_strength",  "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_sun             = Cvar_Get("cl_avfx_blackhole_consume_sun",             "0",   AVFX_FLAGS);
    cl_avfx_blackhole_consume_sun_strength    = Cvar_Get("cl_avfx_blackhole_consume_sun_strength",    "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_stream_density  = Cvar_Get("cl_avfx_blackhole_consume_stream_density",  "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_stream_width    = Cvar_Get("cl_avfx_blackhole_consume_stream_width",    "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_stream_speed    = Cvar_Get("cl_avfx_blackhole_consume_stream_speed",    "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_stream_turbulence = Cvar_Get("cl_avfx_blackhole_consume_stream_turbulence", "1.0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_reflect_mirrors = Cvar_Get("cl_avfx_blackhole_consume_reflect_mirrors", "0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_reflect_water   = Cvar_Get("cl_avfx_blackhole_consume_reflect_water",   "0", AVFX_FLAGS);
    cl_avfx_blackhole_consume_reflect_puddles = Cvar_Get("cl_avfx_blackhole_consume_reflect_puddles", "0", AVFX_FLAGS);
}

/* --- diagnostic ----------------------------------------------------------- */

void CL_AVFX_BlackHoleConsumptionInfo(char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    avfx_bh_consumption_desc_t d;
    bool active = CL_AVFX_GetBlackHoleConsumption(&d);
    Q_snprintf(out, out_size,
        "consumption: wanted=%d present=%d reason=%s | moon_r=%.4f bh_core=%.4f "
        "sep=%.4f gap=%.4f reach=%.4f near=%.3f factor=%.3f | q=%d streams=%d "
        "density=%.2f width=%.2f speed=%.2f turb=%.2f | earth=%d earth_r=%.4f "
        "e_sep=%.4f e_gap=%.4f e_factor=%.3f e_streams=%d | sun=%d sun_r=%.4f "
        "sun_sep=%.4f sun_gap=%.4f sun_factor=%.3f sun_streams=%d",
        CL_AVFX_BlackHoleConsumptionWanted() ? 1 : 0,
        active ? 1 : 0, s_bhc_reason,
        d.moon_radius, d.bh_core_angle, d.separation, d.gap, d.reach,
        d.near_factor, d.factor, d.quality, d.stream_count,
        d.stream_density, d.stream_width, d.stream_speed, d.stream_turbulence,
        d.earth_present, d.earth_radius, d.earth_separation, d.earth_gap,
        d.earth_factor, d.earth_stream_count,
        d.sun_present, d.sun_radius, d.sun_separation, d.sun_gap,
        d.sun_factor, d.sun_stream_count);
}
