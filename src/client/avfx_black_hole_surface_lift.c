/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 7 (Surface Matter Lift) client owner.
See avfx_black_hole_surface_lift.h for the module contract. This first slice
lifts dust/soil, clumps and rocks from valid static world surfaces; grass and
snow adapters follow, puddles are deferred by the PO.
*/
#include "client.h"
#include "avfx.h"
#include "avfx_black_hole_capture.h"
#include "avfx_black_hole_surface_lift.h"
#include "avfx_surface_inventory.h"

#include <float.h>
#include <math.h>

#define AVFX_SL_FLAGS   (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* Hard bounded pool: enabling all three material children never multiplies three
 * unbounded pools (TZ §11). */
#define AVFX_SL_MAX_GRAINS   640
/* Fixed-rate owner scheduling: source sampling/spawn runs at ~20 Hz, so a high
 * FPS never multiplies sampling/spawn (TZ §11). GPU interpolates between. */
#define AVFX_SL_TICK_MS      50
/* World distance the grains recede along bh_dir toward the hole. */
#define AVFX_SL_FAR_DIST     9000.0f
/* Governor: hold the live field near this fraction of the pool, and never fill by
 * more than AVFX_SL_EMIT_CAP grains in one tick.  Emitting a flat rate saturated
 * the pool in ~3 s then starved as slots freed — the burst/iteration artifact the
 * PO saw (2026-07-20).  Topping up toward a target and, once full, emitting only
 * what retirement freed, yields a continuous stream. */
#define AVFX_SL_TARGET_FRAC  0.75f
/* Keep the cap low: it is the max grains launched per tick, so a small value both
 * spreads the initial fill into a steady ground-launch stream (no startup puff)
 * and, at equilibrium, lets `want` taper smoothly to the retirement rate. */
#define AVFX_SL_EMIT_CAP     4

/* --- cvars (this module is their ONLY reader; consumers get the snapshot) --- */
static cvar_t *cl_avfx_blackhole_surface_lift;         /* master */
static cvar_t *cl_avfx_blackhole_surface_dust;
static cvar_t *cl_avfx_blackhole_surface_clumps;
static cvar_t *cl_avfx_blackhole_surface_rocks;
static cvar_t *cl_avfx_blackhole_surface_min_core_degrees;
static cvar_t *cl_avfx_blackhole_surface_overhead_cone;
static cvar_t *cl_avfx_blackhole_surface_density;
static cvar_t *cl_avfx_blackhole_surface_speed;
static cvar_t *cl_avfx_blackhole_surface_turbulence;
static cvar_t *cl_avfx_blackhole_surface_rock_size;

/* Package-2 master (owned by the consumption module); resolved once by name. */
static cvar_t *s_sl_pkg2_master;

/* --- grain pool ---------------------------------------------------------- */
typedef struct {
    bool  active;
    int   start_ms;
    int   dur_ms;
    avfx_sl_instance_t inst;
} avfx_sl_grain_t;

static avfx_sl_grain_t s_sl_grains[AVFX_SL_MAX_GRAINS];
static int             s_sl_count;
static avfx_sl_instance_t s_sl_pack[AVFX_SL_MAX_GRAINS];   /* packed live set for the snapshot */
static int             s_sl_pack_count;
static unsigned        s_sl_generation;
static int             s_sl_frame_id;
static int             s_sl_last_tick_ms;
static uint32_t        s_sl_rng = 0x9E3779B9u;
static bool            s_sl_prefill_initialized;
static int             s_sl_prefill_remaining;

/* Map-generation cache of every eligible static-world source.  Entries are
 * weighted by true polygon area, so a square world unit has the same chance to
 * shed matter anywhere on the level; face tessellation density cannot bias it. */
typedef struct {
    int   face_index;
    float cumulative_area;
} avfx_sl_source_t;

static avfx_sl_source_t *s_sl_sources;
static int               s_sl_source_count;
static uint32_t          s_sl_sources_generation;
static float             s_sl_source_total_area;
static float             s_sl_source_mins[2], s_sl_source_maxs[2];
static uint16_t          s_sl_spawn_bins;

/* One latest-event mailbox is enough: the audio owner runs every frame and its
 * cooldown intentionally aggregates all large chunks detached in one tick. */
static avfx_sl_break_event_t s_sl_latest_break;
static unsigned              s_sl_break_serial;

/* Cached resolved sink + gate, sampled once per frame. */
static bool  s_sl_present;
static float s_sl_bh_dir[3];
static float s_sl_activity;
static float s_sl_turbulence;

/* diagnostics */
static unsigned s_sl_spawned_total, s_sl_retired_total, s_sl_skipped_budget;
static float s_sl_dbg_core, s_sl_dbg_overhead, s_sl_dbg_large, s_sl_dbg_opensky;
static unsigned s_sl_dbg_addframe_calls;   /* proves the owner tick runs */
static int s_sl_dbg_bh_present, s_sl_dbg_wanted, s_sl_dbg_inv_faces;

/* --- small math ---------------------------------------------------------- */
static inline float sl_clampf(float v, float lo, float hi)
{ return v < lo ? lo : (v > hi ? hi : v); }

static inline float sl_rand01(void)
{
    s_sl_rng ^= s_sl_rng << 13; s_sl_rng ^= s_sl_rng >> 17; s_sl_rng ^= s_sl_rng << 5;
    return (float)(s_sl_rng & 0xFFFFFFu) / (float)0x1000000u;
}

static inline float sl_smoothstep(float e0, float e1, float x)
{
    if (e1 <= e0) return x < e0 ? 0.0f : 1.0f;
    float t = sl_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* --- gate ---------------------------------------------------------------- */
bool CL_AVFX_SurfaceLift_Wanted(void)
{
    if (!CL_AVFX_MasterEnabled())
        return false;
    if (!s_sl_pkg2_master || !s_sl_pkg2_master->integer)
        return false;
    if (!cl_avfx_blackhole_surface_lift || !cl_avfx_blackhole_surface_lift->integer)
        return false;
    if (!cl.bsp)
        return false;
    return CL_AVFX_BlackHoleWanted();
}

/* Resolve the sink + the cheap size/overhead/open-sky activity once per frame.
 * Returns the activity in [0,1]; 0 means: no new samples/traces/spawns. */
static float sl_resolve_activity_(void)
{
    s_sl_present = false;
    s_sl_dbg_wanted = CL_AVFX_SurfaceLift_Wanted() ? 1 : 0;
    if (!s_sl_dbg_wanted)
        return 0.0f;

    avfx_black_hole_desc_t bh;
    bool got = CL_AVFX_GetBlackHole(&bh);
    s_sl_dbg_bh_present = (got && bh.present) ? 1 : 0;
    if (!got || !bh.present)
        return 0.0f;
    float dir[3] = { bh.direction[0], bh.direction[1], bh.direction[2] };
    float dl = sqrtf(dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2]);
    if (!(dl > 1e-6f))
        return 0.0f;
    dir[0] /= dl; dir[1] /= dl; dir[2] /= dl;

    /* Apparent core half-angle == Package-1 mapping. */
    float core = sl_clampf(bh.angular_size * 0.0030f * bh.shadow_radius, 1e-4f, 1.55f);
    float min_core = cl_avfx_blackhole_surface_min_core_degrees
                   ? cl_avfx_blackhole_surface_min_core_degrees->value : 6.0f;
    float min_core_rad = sl_clampf(min_core, 0.5f, 80.0f) * (float)M_PI / 180.0f;
    float large = sl_smoothstep(min_core_rad, 1.5f * min_core_rad, core);
    s_sl_dbg_core = core;
    s_sl_dbg_large = large;
    if (large <= 0.0f)
        return 0.0f;

    /* Overhead cone: the hole must be roughly above the level. */
    float cone_deg = cl_avfx_blackhole_surface_overhead_cone
                   ? cl_avfx_blackhole_surface_overhead_cone->value : 35.0f;
    cone_deg = sl_clampf(cone_deg, 5.0f, 89.0f);
    float cos_cone = cosf(cone_deg * (float)M_PI / 180.0f);
    float overhead = sl_smoothstep(cos_cone, cosf(0.35f * cone_deg * (float)M_PI / 180.0f),
                                   dir[2]);
    s_sl_dbg_overhead = overhead;
    if (overhead <= 0.0f)
        return 0.0f;

    /* Open-sky exposure is a SOFT modulator, never a hard zero: the shared
     * celestial-lighting cache reports sky_exposure only when its own lighting
     * path is active, so keying the whole feature off it wrongly silenced a huge
     * overhead hole on open maps (PO 2026-07-20).  A big overhead hole tears
     * matter loose regardless; open sky only shapes how much. */
    cl_avfx_celestial_lighting_t cel;
    CL_AVFX_GetCelestialLighting(&cel);
    float open_sky = cel.active ? sl_clampf(cel.sky_exposure, 0.0f, 1.0f) : 1.0f;
    s_sl_dbg_opensky = open_sky;

    VectorCopy(dir, s_sl_bh_dir);
    s_sl_present = true;
    return sl_clampf(overhead * large * (0.55f + 0.45f * open_sky), 0.0f, 1.0f);
}

/* --- source sampling ----------------------------------------------------- */
/* Static eligibility is cached once per map. SKY/NODRAW/WARP/TRANS are already
 * rejected by the immutable Surface Inventory at build time. */
static bool sl_face_static_source_ok_(const avfx_inv_face_t *f)
{
    if (f->normal[2] < 0.40f)
        return false;
    return isfinite(f->surface_area) && f->surface_area > 1.0f;
}

/* Dynamic eligibility retains only the lit-side test.  It deliberately has no
 * camera/radius input: the PO contract is an even source field over the whole
 * static level, not a ring travelling with the observer. */
static bool sl_face_source_ok_(const avfx_inv_face_t *f, const float bh_dir[3])
{
    if (!sl_face_static_source_ok_(f))
        return false;
    /* the hole must be on the lit side of the surface (soft) */
    if (bh_dir[0]*f->normal[0] + bh_dir[1]*f->normal[1] + bh_dir[2]*f->normal[2] < 0.05f)
        return false;
    return true;
}

static void sl_free_source_cache_(void)
{
    if (s_sl_sources)
        Z_Free(s_sl_sources);
    s_sl_sources = NULL;
    s_sl_source_count = 0;
    s_sl_sources_generation = 0;
    s_sl_source_total_area = 0.0f;
    s_sl_source_mins[0] = s_sl_source_mins[1] = 0.0f;
    s_sl_source_maxs[0] = s_sl_source_maxs[1] = 0.0f;
}

static void sl_rebuild_source_cache_(const avfx_surface_inventory_t *inv)
{
    if (!inv || s_sl_sources_generation == inv->generation)
        return;

    sl_free_source_cache_();
    s_sl_sources_generation = inv->generation;

    int count = 0;
    for (int i = 0; i < inv->num_faces; i++)
        if (sl_face_static_source_ok_(&inv->faces[i]))
            count++;
    if (count <= 0)
        return;

    s_sl_sources = Z_Malloc(sizeof(*s_sl_sources) * (size_t)count);
    s_sl_source_mins[0] = s_sl_source_mins[1] =  FLT_MAX;
    s_sl_source_maxs[0] = s_sl_source_maxs[1] = -FLT_MAX;
    float cumulative = 0.0f;
    for (int i = 0; i < inv->num_faces; i++) {
        const avfx_inv_face_t *f = &inv->faces[i];
        if (!sl_face_static_source_ok_(f))
            continue;
        cumulative += f->surface_area;
        avfx_sl_source_t *dst = &s_sl_sources[s_sl_source_count++];
        dst->face_index = i;
        dst->cumulative_area = cumulative;
        if (f->mins[0] < s_sl_source_mins[0]) s_sl_source_mins[0] = f->mins[0];
        if (f->mins[1] < s_sl_source_mins[1]) s_sl_source_mins[1] = f->mins[1];
        if (f->maxs[0] > s_sl_source_maxs[0]) s_sl_source_maxs[0] = f->maxs[0];
        if (f->maxs[1] > s_sl_source_maxs[1]) s_sl_source_maxs[1] = f->maxs[1];
    }
    s_sl_source_total_area = cumulative;
}

/* Weighted roulette over the cached prefix sum. Rejection is only for the
 * current hole-side relation; with an overhead hole practically every cached
 * up-facing surface remains eligible. */
static int sl_pick_source_by_area_(const avfx_surface_inventory_t *inv,
                                   const float bh_dir[3])
{
    if (!inv || !s_sl_sources || s_sl_source_count <= 0
     || !(s_sl_source_total_area > 0.0f))
        return -1;

    for (int attempt = 0; attempt < 24; attempt++) {
        float needle = sl_rand01() * s_sl_source_total_area;
        int lo = 0, hi = s_sl_source_count - 1;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (needle < s_sl_sources[mid].cumulative_area) hi = mid;
            else lo = mid + 1;
        }
        int fi = s_sl_sources[lo].face_index;
        if (fi >= 0 && fi < inv->num_faces
         && sl_face_source_ok_(&inv->faces[fi], bh_dir))
            return fi;
    }
    return -1;
}

static void sl_spawn_from_face_(const avfx_inv_face_t *f, int inv_face_index, int now_ms,
                                int mat, float base_radius, bool prefill)
{
    if (s_sl_count >= AVFX_SL_MAX_GRAINS) { s_sl_skipped_budget++; return; }

    /* Jittered point inside the exact source polygon (XY), kept clear of edges. */
    float px = 0.0f, py = 0.0f, pz = f->center[2];
    for (int attempt = 0; attempt < 6; attempt++) {
        px = f->mins[0] + sl_rand01() * (f->maxs[0] - f->mins[0]);
        py = f->mins[1] + sl_rand01() * (f->maxs[1] - f->mins[1]);
        if (CL_AVFX_SurfaceInventory_PointInFaceXY(inv_face_index, px, py))
            break;
        if (attempt == 5) { px = f->center[0]; py = f->center[1]; }
    }
    /* AABB-centre Z is not a point on a sloped face.  Recover Z from the
     * effective inventory plane so both the visual lift point and its texture
     * sample come from the actual polygon surface. */
    if (fabsf(f->normal[2]) > 1e-5f)
        pz = (f->dist - f->normal[0] * px - f->normal[1] * py) / f->normal[2];

    avfx_sl_grain_t *g = &s_sl_grains[s_sl_count++];
    g->active = true;
    /* Same astronomical-distance lifetime authority as accepted ships.  The
     * separation is the actual apparent journey from this source as seen by the
     * spawn observer, not the surface normal (which made an overhead hole look
     * artificially adjacent and collapsed the lifetime to 6..9 seconds). */
    float source_dir[3] = { px - cl.refdef.vieworg[0],
                            py - cl.refdef.vieworg[1],
                            pz - cl.refdef.vieworg[2] };
    float source_len = sqrtf(source_dir[0]*source_dir[0]
                           + source_dir[1]*source_dir[1]
                           + source_dir[2]*source_dir[2]);
    if (source_len > 1.0e-4f) {
        source_dir[0] /= source_len; source_dir[1] /= source_len; source_dir[2] /= source_len;
    } else {
        source_dir[0] = -f->normal[0]; source_dir[1] = -f->normal[1]; source_dir[2] = -f->normal[2];
    }
    float sep = acosf(sl_clampf(source_dir[0]*s_sl_bh_dir[0]
                              + source_dir[1]*s_sl_bh_dir[1]
                              + source_dir[2]*s_sl_bh_dir[2], -1.0f, 1.0f));
    float speed = cl_avfx_blackhole_surface_speed
                ? sl_clampf(cl_avfx_blackhole_surface_speed->value, 0.25f, 4.0f) : 1.0f;
    float dur_s = CL_AVFX_BlackHoleCaptureDurationSeconds(sep, speed);
    g->dur_ms = (int)(dur_s * 1000.0f);
    /* A long 12..120 s pool must not fill from age zero and then stop producing
     * ground detachments for a minute. During the one bounded warm-up, distribute
     * ages over 0..96% of each route; after that every replacement is a genuine
     * new ground break with only sub-second de-lockstep jitter. */
    int back_ms = prefill ? (int)(sl_rand01() * 0.96f * (float)g->dur_ms)
                          : (int)(sl_rand01() * 700.0f);
    g->start_ms = now_ms - back_ms;
    if (now_ms - g->start_ms >= g->dur_ms)   /* stagger never exceeds the lifetime */
        g->start_ms = now_ms - g->dur_ms + 1;

    avfx_sl_instance_t *in = &g->inst;
    in->origin[0] = px; in->origin[1] = py; in->origin[2] = pz + 1.0f;

    /* Publish only real large detachments.  Dust never owns an audio event;
     * rare heavy clumps and every rock compete for one latest aggregate which
     * the audio owner later rate-limits. */
    if (!prefill && (mat == AVFX_SL_MAT_ROCK
     || (mat == AVFX_SL_MAT_CLUMP && base_radius >= 4.0f && sl_rand01() > 0.75f))) {
        s_sl_break_serial++;
        if (s_sl_break_serial == 0) s_sl_break_serial++;
        s_sl_latest_break.serial = s_sl_break_serial;
        VectorCopy(in->origin, s_sl_latest_break.origin);
        s_sl_latest_break.magnitude = sl_clampf(base_radius / 24.0f, 0.20f, 1.0f);
        s_sl_latest_break.material = mat;
    }

    /* Diagnostic spatial coverage: sixteen XY bins across the cached full-map
     * source bounds, updated only on spawn and read only by cl_avfx_info. */
    float span_x = s_sl_source_maxs[0] - s_sl_source_mins[0];
    float span_y = s_sl_source_maxs[1] - s_sl_source_mins[1];
    int bx = span_x > 1.0f ? (int)(4.0f * (px - s_sl_source_mins[0]) / span_x) : 0;
    int by = span_y > 1.0f ? (int)(4.0f * (py - s_sl_source_mins[1]) / span_y) : 0;
    if (bx < 0) bx = 0; else if (bx > 3) bx = 3;
    if (by < 0) by = 0; else if (by > 3) by = 3;
    s_sl_spawn_bins |= (uint16_t)(1u << (by * 4 + bx));
    /* Lift direction: mostly the surface normal, biased toward the hole. */
    in->up[0] = f->normal[0] * 0.6f + s_sl_bh_dir[0] * 0.4f;
    in->up[1] = f->normal[1] * 0.6f + s_sl_bh_dir[1] * 0.4f;
    in->up[2] = f->normal[2] * 0.6f + s_sl_bh_dir[2] * 0.4f;
    float ul = sqrtf(in->up[0]*in->up[0] + in->up[1]*in->up[1] + in->up[2]*in->up[2]);
    if (ul > 1e-6f) { in->up[0]/=ul; in->up[1]/=ul; in->up[2]/=ul; }
    in->motion[0] = (float)g->start_ms * 0.001f; /* start seconds (staggered) */
    in->motion[1] = 1000.0f / (float)g->dur_ms;  /* inv duration (1/sec) */
    in->motion[2] = sl_rand01() * 6.2831853f;    /* curl angle */
    in->motion[3] = 0.4f + 0.6f * sl_rand01();   /* curl scale */
    in->appearance[0] = base_radius;
    in->appearance[1] = (mat == AVFX_SL_MAT_DUST) ? 0.55f
                      : (mat == AVFX_SL_MAT_CLUMP) ? 0.80f : 1.0f;
    in->appearance[2] = (float)mat;
    in->appearance[3] = (float)f->bsp_face_index;
    in->seed = sl_rand01();

    /* Freeze both endpoints' observer frame at spawn.  The far leg interpolates
     * direction in that immutable frame (constant visible angular progress),
     * while depth continues to a real distant world point.  Later camera/FOV
     * changes therefore re-project the same grain instead of steering/reseeding it. */
    VectorCopy(cl.refdef.vieworg, in->anchor);
    in->sink[0] = cl.refdef.vieworg[0] + s_sl_bh_dir[0] * AVFX_SL_FAR_DIST;
    in->sink[1] = cl.refdef.vieworg[1] + s_sl_bh_dir[1] * AVFX_SL_FAR_DIST;
    in->sink[2] = cl.refdef.vieworg[2] + s_sl_bh_dir[2] * AVFX_SL_FAR_DIST;

    in->source_st[0] = in->source_st[1] = 0.0f;
    if (cl.bsp && f->bsp_face_index >= 0 && f->bsp_face_index < cl.bsp->numfaces) {
        const mface_t *src_face = &cl.bsp->faces[f->bsp_face_index];
        if (src_face->texinfo) {
            const float source[3] = { px, py, pz };
            in->source_st[0] = DotProduct(source, src_face->texinfo->axis[0])
                             + src_face->texinfo->offset[0];
            in->source_st[1] = DotProduct(source, src_face->texinfo->axis[1])
                             + src_face->texinfo->offset[1];
        }
    }

    s_sl_spawned_total++;
}

static void sl_sample_sources_(int now_ms, float activity)
{
    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Ensure("surface lift");
    s_sl_dbg_inv_faces = inv ? inv->num_faces : -1;
    if (!inv || inv->num_faces <= 0)
        return;

    sl_rebuild_source_cache_(inv);
    if (s_sl_source_count <= 0)
        return;
    float density = cl_avfx_blackhole_surface_density
                  ? sl_clampf(cl_avfx_blackhole_surface_density->value, 0.10f, 2.0f) : 1.0f;
    float rock_size = cl_avfx_blackhole_surface_rock_size
                    ? sl_clampf(cl_avfx_blackhole_surface_rock_size->value, 0.25f, 3.0f) : 1.0f;

    bool dust_on  = cl_avfx_blackhole_surface_dust  && cl_avfx_blackhole_surface_dust->integer;
    bool clump_on = cl_avfx_blackhole_surface_clumps && cl_avfx_blackhole_surface_clumps->integer;
    bool rock_on  = cl_avfx_blackhole_surface_rocks && cl_avfx_blackhole_surface_rocks->integer;
    if (!dust_on && !clump_on && !rock_on)
        return;

    /* Headroom-governed emission: fill toward a target occupancy, capped per tick.
     * Once the field is at target, `want` collapses to whatever retirement freed
     * this tick, so the stream is continuous instead of flood-then-starve.  A
     * stride over the inventory keeps the face scan amortized. */
    int target = (int)(AVFX_SL_MAX_GRAINS * AVFX_SL_TARGET_FRAC
                       * sl_clampf(activity * density, 0.0f, 1.0f));
    if (!s_sl_prefill_initialized) {
        s_sl_prefill_initialized = true;
        s_sl_prefill_remaining = target;
    }
    int want = target - s_sl_count;
    if (want <= 0) return;
    if (want > AVFX_SL_EMIT_CAP) want = AVFX_SL_EMIT_CAP;
    bool prefill = s_sl_prefill_remaining > 0;

    int emitted = 0;
    for (int attempted = 0; attempted < want * 8 && emitted < want; attempted++) {
        int fi = sl_pick_source_by_area_(inv, s_sl_bh_dir);
        if (fi < 0)
            break;
        const avfx_inv_face_t *f = &inv->faces[fi];

        /* Material choice: dust common, clumps some, rocks rare — only enabled ones. */
        float r = sl_rand01();
        int mat; float base_radius;
        if (rock_on && r > 0.90f) { mat = AVFX_SL_MAT_ROCK;  base_radius = (5.0f + 7.0f*sl_rand01()) * rock_size; }
        else if (clump_on && r > 0.65f) { mat = AVFX_SL_MAT_CLUMP; base_radius = 2.5f + 2.5f*sl_rand01(); }
        else if (dust_on) { mat = AVFX_SL_MAT_DUST; base_radius = 1.1f + 1.4f*sl_rand01(); }
        else if (clump_on) { mat = AVFX_SL_MAT_CLUMP; base_radius = 2.5f + 2.5f*sl_rand01(); }
        else if (rock_on) { mat = AVFX_SL_MAT_ROCK; base_radius = (5.0f + 7.0f*sl_rand01()) * rock_size; }
        else continue;

        /* Warm-up is three distributed-age records plus one genuine age-zero
         * detachment per four launches.  The real launch keeps ground motion and
         * rupture audio alive immediately; the other three populate the long
         * route without a startup column or fake sound burst. */
        bool this_prefill = prefill && ((emitted & 3) != 0);
        sl_spawn_from_face_(f, fi, now_ms, mat, base_radius, this_prefill);
        if (this_prefill && s_sl_prefill_remaining > 0)
            s_sl_prefill_remaining--;
        emitted++;
    }
    if (s_sl_count >= target)
        s_sl_prefill_remaining = 0;
}

/* --- owner tick ---------------------------------------------------------- */
void CL_AVFX_SurfaceLift_AddFrame(void)
{
    int now_ms = cls.realtime;
    s_sl_frame_id++;
    s_sl_dbg_addframe_calls++;

    float activity = sl_resolve_activity_();
    s_sl_activity = activity;
    s_sl_turbulence = cl_avfx_blackhole_surface_turbulence
                    ? sl_clampf(cl_avfx_blackhole_surface_turbulence->value, 0.0f, 3.0f) : 1.0f;

    /* Off-state / gate off: retire any airborne matter quietly (no snap-back),
     * clear depletion, and return the exact default-off baseline. */
    if (!s_sl_present || activity <= 0.0f) {
        if (s_sl_count > 0) { s_sl_count = 0; s_sl_generation++; }
        s_sl_pack_count = 0;
        memset(&s_sl_latest_break, 0, sizeof(s_sl_latest_break));
        s_sl_prefill_initialized = false;
        s_sl_prefill_remaining = 0;
        return;
    }

    /* Retire finished grains (coordinate-at-centre: t>=1 places the grain exactly
     * at the hole by construction of the far endpoint). */
    int dst = 0;
    for (int i = 0; i < s_sl_count; i++) {
        avfx_sl_grain_t *g = &s_sl_grains[i];
        if (!g->active) continue;
        if (now_ms - g->start_ms >= g->dur_ms) { s_sl_retired_total++; continue; }
        if (dst != i) s_sl_grains[dst] = *g;
        dst++;
    }
    if (dst != s_sl_count) { s_sl_count = dst; s_sl_generation++; }

    /* Fixed-rate source sampling. */
    if (s_sl_last_tick_ms <= 0 || now_ms - s_sl_last_tick_ms >= AVFX_SL_TICK_MS) {
        s_sl_last_tick_ms = now_ms;
        int before = s_sl_count;
        sl_sample_sources_(now_ms, activity);
        if (s_sl_count != before) s_sl_generation++;
    }

    /* Publish the packed live set for the snapshot. */
    s_sl_pack_count = 0;
    for (int i = 0; i < s_sl_count && s_sl_pack_count < AVFX_SL_MAX_GRAINS; i++)
        if (s_sl_grains[i].active)
            s_sl_pack[s_sl_pack_count++] = s_sl_grains[i].inst;
}

bool CL_AVFX_GetSurfaceLift(avfx_sl_snapshot_t *out)
{
    if (!out) return false;
    if (!s_sl_present || s_sl_pack_count <= 0) return false;
    out->present = 1;
    out->generation = s_sl_generation;
    out->frame_id = s_sl_frame_id;
    out->instances = s_sl_pack;
    out->count = s_sl_pack_count;
    VectorCopy(s_sl_bh_dir, out->bh_dir);
    out->far_dist = AVFX_SL_FAR_DIST;
    out->now_seconds = (float)cls.realtime * 0.001f;
    out->turbulence = s_sl_turbulence;
    return true;
}

bool CL_AVFX_SurfaceLift_GetBreakEvent(avfx_sl_break_event_t *out)
{
    if (!out || s_sl_latest_break.serial == 0)
        return false;
    *out = s_sl_latest_break;
    return true;
}

/* --- lifecycle ----------------------------------------------------------- */
void CL_AVFX_SurfaceLift_Reset(const char *reason)
{
    (void)reason;
    s_sl_count = 0;
    s_sl_pack_count = 0;
    s_sl_present = false;
    s_sl_last_tick_ms = 0;
    s_sl_prefill_initialized = false;
    s_sl_prefill_remaining = 0;
    sl_free_source_cache_();
    memset(&s_sl_latest_break, 0, sizeof(s_sl_latest_break));
    s_sl_spawn_bins = 0;
    s_sl_generation++;
    s_sl_spawned_total = s_sl_retired_total = s_sl_skipped_budget = 0;
}

void CL_AVFX_SurfaceLift_Shutdown(void)
{
    CL_AVFX_SurfaceLift_Reset("shutdown");
}

void CL_AVFX_SurfaceLift_Info(char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    /* Sample the owner pool only for the explicit info command.  This remains a
     * zero-cost normal-frame diagnostic for distinguishing source starvation
     * from receiver/render failures. */
    int age_world = 0, age_far_early = 0, age_far_middle = 0, age_far_late = 0;
    const int now_ms = cls.realtime;
    for (int i = 0; i < s_sl_count; i++) {
        const avfx_sl_grain_t *g = &s_sl_grains[i];
        if (!g->active || g->dur_ms <= 0)
            continue;
        float t = (float)(now_ms - g->start_ms) / (float)g->dur_ms;
        float hand = sl_clampf(3000.0f / (float)g->dur_ms, 0.025f, 0.25f);
        if (t < hand) age_world++;
        else {
            float far_t = (t - hand) / (1.0f - hand);
            if (far_t < 0.34f) age_far_early++;
            else if (far_t < 0.67f) age_far_middle++;
            else age_far_late++;
        }
    }
    int draw_sky = 0, draw_world = 0, texture_batches = 0, upload_bytes = 0;
    int reflect_mirror = 0, reflect_puddle = 0, reflect_water = 0;
    extern void R_AvfxBlackHoleSurfaceLift_GetDiagnostics(int *, int *, int *, int *);
    extern void R_AvfxBlackHoleSurfaceLift_GetReflectionDiagnostics(int *, int *, int *);
    R_AvfxBlackHoleSurfaceLift_GetDiagnostics(&draw_sky, &draw_world,
                                              &texture_batches, &upload_bytes);
    R_AvfxBlackHoleSurfaceLift_GetReflectionDiagnostics(&reflect_mirror,
                                                        &reflect_puddle,
                                                        &reflect_water);
    int covered_bins = 0;
    for (uint16_t bits = s_sl_spawn_bins; bits; bits >>= 1)
        covered_bins += bits & 1u;
    Q_snprintf(out, out_size,
        "surface_lift: wanted=%d present=%d activity=%.2f live=%d/%d | "
        "ticks=%u bh_present=%d wanted_at_tick=%d inv_faces=%d | "
        "core=%.3f overhead=%.2f large=%.2f opensky=%.2f | "
        "sources=%d area=%.0f span=%.0fx%.0f bins=%d/16 | "
        "spawned=%u retired=%u skipped=%u breaks=%u prefill=%d gen=%u | age=%d/%d/%d/%d | "
        "draw=%d/%d tex_batches=%d upload=%d refl=%d/%d/%d",
        CL_AVFX_SurfaceLift_Wanted() ? 1 : 0, s_sl_present ? 1 : 0, s_sl_activity,
        s_sl_pack_count, AVFX_SL_MAX_GRAINS,
        s_sl_dbg_addframe_calls, s_sl_dbg_bh_present, s_sl_dbg_wanted, s_sl_dbg_inv_faces,
        s_sl_dbg_core, s_sl_dbg_overhead, s_sl_dbg_large, s_sl_dbg_opensky,
        s_sl_source_count, s_sl_source_total_area,
        s_sl_source_maxs[0] - s_sl_source_mins[0],
        s_sl_source_maxs[1] - s_sl_source_mins[1], covered_bins,
        s_sl_spawned_total, s_sl_retired_total, s_sl_skipped_budget,
        s_sl_break_serial, s_sl_prefill_remaining, s_sl_generation,
        age_world, age_far_early, age_far_middle, age_far_late,
        draw_sky, draw_world, texture_batches, upload_bytes,
        reflect_mirror, reflect_puddle, reflect_water);
}

void CL_AVFX_SurfaceLift_Register(void)
{
    cl_avfx_blackhole_surface_lift  = Cvar_Get("cl_avfx_blackhole_surface_lift",  "0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_dust  = Cvar_Get("cl_avfx_blackhole_surface_dust",  "0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_clumps= Cvar_Get("cl_avfx_blackhole_surface_clumps","0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_rocks = Cvar_Get("cl_avfx_blackhole_surface_rocks", "0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_min_core_degrees = Cvar_Get("cl_avfx_blackhole_surface_min_core_degrees", "6.0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_overhead_cone    = Cvar_Get("cl_avfx_blackhole_surface_overhead_cone",    "35",  AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_density  = Cvar_Get("cl_avfx_blackhole_surface_density",  "1.0",  AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_speed    = Cvar_Get("cl_avfx_blackhole_surface_speed",    "1.0",  AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_turbulence = Cvar_Get("cl_avfx_blackhole_surface_turbulence", "1.0", AVFX_SL_FLAGS);
    cl_avfx_blackhole_surface_rock_size  = Cvar_Get("cl_avfx_blackhole_surface_rock_size",  "1.0", AVFX_SL_FLAGS);
    s_sl_pkg2_master = Cvar_FindVar("cl_avfx_blackhole_consumption");
}
