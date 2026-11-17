/*
Copyright (C) 2003-2006 Andrey Nazarov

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
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

/*
 * Q2PRO-X 1.5 — AVFX Planet Reflection module (TZ 2026-07-09, Codex-hardened
 * 2026-07-10).
 *
 * TRUE Earth/Moon/Sun reflections into puddle/water receivers.  For EACH receiver
 * SURFACE PIXEL two conditions must both hold to draw a planet pixel:
 *   1) the reflected view ray hits the body angular disk (composite shader), AND
 *   2) the BSP line-of-sight from THAT world surface point toward the body is OPEN.
 *
 * Condition (2) is a real SPATIAL mask, not one scalar per receiver: each receiver
 * carries a DIM×DIM grid of BSP line-of-sight samples over its footprint, packed
 * R=Earth G=Moon B=Sun A=Black Hole, uploaded as a texture atlas and sampled per
 * fragment.  A wall covering half of a large puddle/water face therefore hides only
 * that half.
 *
 * TZ 2026-07-15 added the Black Hole as the fourth channel of THIS service rather
 * than as a second receiver scan / cache / scalar gate, so it inherits the stable
 * receiver identity, the staged trace budget, the atomic swap and the fail-closed
 * pending state instead of re-deriving them.  Mirror receivers keep alpha at zero:
 * their Black Hole visibility is owned by the accepted planar reflected capture.
 *
 * The masks are cached with STABLE receiver identity: a persistent table keyed by
 * quantized receiver geometry keeps each receiver's mask across frames while the
 * near-set churns, and a mask is (re)built only when the map, that receiver's
 * geometry, or the quantized body directions change.  Rebuilds are staged over
 * frames under a trace budget and atomically swapped, so no frame traces every
 * receiver/body.  Disabled paths do zero build/upload/draw work.
 *
 * Not the rejected screen-space sky-mirror / stencil / world-plane decal /
 * material-ray path.  See:
 *   memory/reference_avfx_celestial_reflection_is_screenspace_skymirror_not_planar.md
 *   doc/archive/specifications/tz_2026-07-09_q2prox_1_5_avfx_earth_moon_real_reflections.md
 * Enforced by tools/check_avfx_planet_reflection_architecture.py.
 */

#include "gl.h"
#include "../client/avfx.h"
#include "common/cmodel.h"   /* CM_BoxTrace / MASK_SOLID for the BSP line-of-sight */
#include "avfx_planet_reflection.h"
#include "avfx_black_hole.h"        /* TZ 2026-07-15: the 4th LOS channel */

#define AVFX_PLANET_REFL_REQUIRE_DISK_TEST        1
#define AVFX_PLANET_REFL_REQUIRE_VISIBILITY_MASK  1

#define AVFX_PLANET_MAX_RECV          64     /* receivers drawn per frame */
#define AVFX_PLANET_WATER_RESERVE     24     /* min water slots when both kinds present */
#define AVFX_PLANET_PUDDLE_RESERVE    24     /* min puddle slots when both kinds present */
#define AVFX_PLANET_RECV_NORMAL_Z_MIN 0.45f
#define AVFX_PLANET_TRACE_EPS         2.0f
#define AVFX_PLANET_TRACE_FAR         32768.0f

#define AVFX_PLANET_MASK_CELLS  (AVFX_PLANET_MASK_DIM * AVFX_PLANET_MASK_DIM)
#define AVFX_PLANET_MASK_BYTES  (AVFX_PLANET_MASK_CELLS * 4)   /* RGBA per cell */
#define AVFX_PLANET_CACHE_MAX   192     /* persistent mask entries (near-set churn headroom) */
#define AVFX_PLANET_TRACE_BUDGET 2048   /* max BSP mask traces per frame (staged rebuilds) */

/* ------------------------------------------------------------------ */
/* Persistent per-receiver mask cache (stable identity across frames) */
/* ------------------------------------------------------------------ */

typedef struct {
    bool     used;
    uint32_t geo_key;                        /* quantized geometry identity */
    vec3_t   origin, normal, axis_u, axis_v;
    float    ru, rv;
    int      kind;
    /* live mask = last fully-built result (sampled/uploaded); back = in progress */
    uint8_t  mask[AVFX_PLANET_MASK_BYTES];
    bool     complete;                       /* `mask` valid for `built_sig` */
    uint32_t built_sig;                      /* body-direction sig `mask` was built for */
    uint8_t  back[AVFX_PLANET_MASK_BYTES];
    uint32_t back_sig;                       /* sig the back buffer is building for */
    int      back_progress;                  /* next cell to build, 0..CELLS */
    int      last_frame;
} avfx_planet_cache_t;

static avfx_planet_cache_t s_cache[AVFX_PLANET_CACHE_MAX];

/* Per-frame near set: index into s_cache + the public receiver view. */
static avfx_planet_recv_t s_recv[AVFX_PLANET_MAX_RECV];
static int   s_recv_cache_idx[AVFX_PLANET_MAX_RECV];
static float s_recv_score[AVFX_PLANET_MAX_RECV];
static int   s_recv_count;

/* Packed composite mask atlas (receiver order), rebuilt each frame from the
 * complete cache masks; incomplete receivers contribute an all-zero (occluded)
 * tile so a not-yet-built receiver never shows a through-wall planet. */
static uint8_t  s_atlas[AVFX_PLANET_MAX_RECV * AVFX_PLANET_MASK_BYTES];
static unsigned s_atlas_generation;
static int      s_atlas_count;   /* persistent packed tile count; never frame-reset */

/* Frame state / diagnostics. */
static avfx_planet_refl_path_t s_planet_refl_path = AVFX_PLANET_REFL_PATH_DISABLED;
static int  s_planet_refl_recv;
static int  s_planet_refl_water;
static int  s_planet_refl_water_candidates;
static int  s_planet_refl_water_limit;
static int  s_planet_refl_skipped;
static int  s_planet_refl_traces;      /* mask BSP traces this frame */
static int  s_planet_refl_vis;
static int  s_planet_refl_planets;
static int  s_planet_refl_cells_visible; /* mask cells with any body open (this frame's near set) */
static int  s_planet_refl_cells_total;   /* total mask cells across the near set */
static int  s_planet_refl_bh_cells;      /* receivers with ANY Black Hole cell open */
static int  s_planet_refl_rebuilds;    /* cache entries (re)building this frame */
static const char *s_planet_refl_rebuild_reason = "none";
static bool s_body_earth, s_body_moon, s_body_sun, s_body_bh;
static uint32_t s_body_sig;

/* Body strength/distortion feeders (separate puddle vs water ownership). */
static float s_puddle_strength = 1.0f, s_puddle_distort, s_puddle_distort_speed;
static float s_water_strength  = 1.0f, s_water_distort,  s_water_distort_speed;

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static void avfx_planet_reset_frame_(void)
{
    s_planet_refl_path    = AVFX_PLANET_REFL_PATH_DISABLED;
    s_planet_refl_recv    = 0;
    s_planet_refl_water   = 0;
    s_planet_refl_water_candidates = 0;
    s_planet_refl_water_limit = 0;
    s_planet_refl_skipped = 0;
    s_planet_refl_traces  = 0;
    s_planet_refl_vis     = 0;
    s_planet_refl_planets = 0;
    s_planet_refl_cells_visible = 0;
    s_planet_refl_cells_total   = 0;
    s_planet_refl_bh_cells      = 0;
    s_planet_refl_rebuilds = 0;
    s_planet_refl_rebuild_reason = "none";
    s_body_earth = s_body_moon = s_body_sun = s_body_bh = false;
    s_recv_count = 0;
}

/* BSP line-of-sight from a surface point toward a body direction.  Open when the
 * ray escapes the world or hits a SURF_SKY brush; blocked by solid non-sky
 * geometry.  Fail-open when no world is loaded. */
static bool avfx_planet_los_open_(const vec3_t P, const vec3_t Nrm, const vec3_t D)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;

    vec3_t start, end;
    VectorMA(P, AVFX_PLANET_TRACE_EPS, Nrm, start);
    VectorMA(start, AVFX_PLANET_TRACE_FAR, D, end);

    trace_t tr;
    CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                bsp->nodes, MASK_SOLID, glr.fd.extended);

    if (tr.fraction >= 1.0f)
        return true;
    if (tr.surface && (tr.surface->flags & SURF_SKY))
        return true;
    return false;
}

static uint32_t avfx_planet_hash_(uint32_t h, int32_t v)
{
    h ^= (uint32_t)v + 0x9E3779B9u + (h << 6) + (h >> 2);
    return h;
}

/* Stable geometry identity: quantized origin (8 wu) + normal/axes (0.05) so tiny
 * per-frame jitter maps to the same key and reuses the same cached mask. */
static uint32_t avfx_planet_geo_key_(const vec3_t o, const vec3_t n,
                                     const vec3_t u, const vec3_t v,
                                     float ru, float rv, int kind)
{
    uint32_t h = 2166136261u;
    h = avfx_planet_hash_(h, (int32_t)floorf(o[0] / 8.0f));
    h = avfx_planet_hash_(h, (int32_t)floorf(o[1] / 8.0f));
    h = avfx_planet_hash_(h, (int32_t)floorf(o[2] / 8.0f));
    h = avfx_planet_hash_(h, (int32_t)lroundf(n[0] * 20.0f));
    h = avfx_planet_hash_(h, (int32_t)lroundf(n[1] * 20.0f));
    h = avfx_planet_hash_(h, (int32_t)lroundf(n[2] * 20.0f));
    for (int i = 0; i < 3; i++)
        h = avfx_planet_hash_(h, (int32_t)lroundf(u[i] * 20.0f));
    for (int i = 0; i < 3; i++)
        h = avfx_planet_hash_(h, (int32_t)lroundf(v[i] * 20.0f));
    h = avfx_planet_hash_(h, (int32_t)lroundf(ru));
    h = avfx_planet_hash_(h, (int32_t)lroundf(rv));
    h = avfx_planet_hash_(h, kind);
    return h ? h : 1u;
}

/* Body-direction signature: map identity (BSP checksum) + present bodies + coarsely
 * quantized directions (~1.4°).  A rebuild fires only when this changes. */
static uint32_t avfx_planet_body_sig_(const vec3_t e, const vec3_t m, const vec3_t s,
                                      const vec3_t bh)
{
    uint32_t h = 2166136261u;
    const bsp_t *bsp = gl_static.world.cache;
    h = avfx_planet_hash_(h, bsp ? (int32_t)bsp->checksum : 0);
    h = avfx_planet_hash_(h, (s_body_earth ? 1 : 0) | (s_body_moon ? 2 : 0)
                           | (s_body_sun ? 4 : 0) | (s_body_bh ? 8 : 0));
    if (s_body_earth) { h = avfx_planet_hash_(h, (int32_t)lroundf(e[0]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(e[1]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(e[2]*40)); }
    if (s_body_moon)  { h = avfx_planet_hash_(h, (int32_t)lroundf(m[0]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(m[1]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(m[2]*40)); }
    if (s_body_sun)   { h = avfx_planet_hash_(h, (int32_t)lroundf(s[0]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(s[1]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(s[2]*40)); }
    /* Black Hole PRESENCE + quantized direction only: a change to its disk, colors
     * or animation phase cannot move its line of sight, so it must not force a
     * mask rebuild.  Camera/FOV contribute nothing here, by the same rule. */
    if (s_body_bh)    { h = avfx_planet_hash_(h, (int32_t)lroundf(bh[0]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(bh[1]*40)); h = avfx_planet_hash_(h, (int32_t)lroundf(bh[2]*40)); }
    return h ? h : 1u;
}

/* Body directions for this frame (valid only for present bodies). */
static vec3_t s_earth_dir, s_moon_dir, s_sun_dir, s_bh_dir;

/* World point of mask cell (cx,cy) on a cache entry's footprint. */
static void avfx_planet_cell_point_(const avfx_planet_cache_t *c, int cx, int cy, vec3_t out)
{
    float fu = ((cx + 0.5f) / AVFX_PLANET_MASK_DIM) * 2.0f - 1.0f;
    float fv = ((cy + 0.5f) / AVFX_PLANET_MASK_DIM) * 2.0f - 1.0f;
    VectorCopy(c->origin, out);
    VectorMA(out, fu * c->ru, c->axis_u, out);
    VectorMA(out, fv * c->rv, c->axis_v, out);
}

/* Find or insert a cache entry for this receiver geometry.  Evicts the
 * least-recently-used slot when full. */
static avfx_planet_cache_t *avfx_planet_cache_get_(uint32_t key,
        const vec3_t o, const vec3_t n, const vec3_t u, const vec3_t v,
        float ru, float rv, int kind)
{
    int free_slot = -1, lru = -1, lru_frame = 0x7fffffff;
    for (int i = 0; i < AVFX_PLANET_CACHE_MAX; i++) {
        if (s_cache[i].used && s_cache[i].geo_key == key)
            return &s_cache[i];
        if (!s_cache[i].used) { if (free_slot < 0) free_slot = i; }
        else if (s_cache[i].last_frame < lru_frame) { lru_frame = s_cache[i].last_frame; lru = i; }
    }
    int idx = (free_slot >= 0) ? free_slot : lru;
    avfx_planet_cache_t *c = &s_cache[idx];
    memset(c, 0, sizeof(*c));
    c->used = true;
    c->geo_key = key;
    VectorCopy(o, c->origin); VectorCopy(n, c->normal);
    VectorCopy(u, c->axis_u); VectorCopy(v, c->axis_v);
    c->ru = ru; c->rv = rv; c->kind = kind;
    c->complete = false;
    c->built_sig = 0;
    c->back_sig = 0;
    c->back_progress = AVFX_PLANET_MASK_CELLS;   /* nothing pending yet */
    return c;
}

/* Advance one cache entry's staged mask build under the frame trace budget.
 * Returns the number of traces consumed. */
static int avfx_planet_stage_build_(avfx_planet_cache_t *c, uint32_t sig, int budget_traces)
{
    /* (Re)start the back buffer when the target signature changes. */
    if (c->back_sig != sig) {
        c->back_sig = sig;
        c->back_progress = 0;
    }
    if (c->back_progress >= AVFX_PLANET_MASK_CELLS)
        return 0;

    const bool trace_bh = s_body_bh;
    int per_cell = (s_body_earth ? 1 : 0) + (s_body_moon ? 1 : 0) + (s_body_sun ? 1 : 0)
                 + (trace_bh ? 1 : 0);
    if (per_cell <= 0) { c->back_progress = AVFX_PLANET_MASK_CELLS; return 0; }

    int used = 0;
    while (c->back_progress < AVFX_PLANET_MASK_CELLS && used + per_cell <= budget_traces) {
        int cell = c->back_progress++;
        int cx = cell % AVFX_PLANET_MASK_DIM;
        int cy = cell / AVFX_PLANET_MASK_DIM;
        vec3_t P;
        avfx_planet_cell_point_(c, cx, cy, P);
        uint8_t *dst = &c->back[cell * 4];
        dst[0] = (s_body_earth && avfx_planet_los_open_(P, c->normal, s_earth_dir)) ? 255 : 0;
        dst[1] = (s_body_moon  && avfx_planet_los_open_(P, c->normal, s_moon_dir))  ? 255 : 0;
        dst[2] = (s_body_sun   && avfx_planet_los_open_(P, c->normal, s_sun_dir))   ? 255 : 0;
        dst[3] = (trace_bh     && avfx_planet_los_open_(P, c->normal, s_bh_dir))    ? 255 : 0;
        used += per_cell;
    }
    s_planet_refl_traces += used;

    /* Atomically swap the completed back buffer into the live mask. */
    if (c->back_progress >= AVFX_PLANET_MASK_CELLS) {
        memcpy(c->mask, c->back, AVFX_PLANET_MASK_BYTES);
        c->built_sig = sig;
        c->complete = true;
    }
    return used;
}

/* Nearest-N insertion into the per-frame near set, tagged with its cache slot.
 * `src` is the CURRENT-FRAME source index (puddle overlay index / water face index)
 * the composite uses to fetch this receiver's exact geometry (fan_extents / face
 * polygon) for exact clipping — distinct from the STABLE geo_key used for the mask. */
static void avfx_planet_add_receiver_(const vec3_t o, const vec3_t n,
        const vec3_t u, const vec3_t v, float ru, float rv, int kind, int src, float score)
{
    if (ru < 1.0f) ru = 1.0f;
    if (rv < 1.0f) rv = 1.0f;

    int slot = -1;
    if (s_recv_count < AVFX_PLANET_MAX_RECV) {
        slot = s_recv_count++;
    } else {
        int worst = 0;
        for (int k = 1; k < s_recv_count; k++)
            if (s_recv_score[k] > s_recv_score[worst]) worst = k;
        s_planet_refl_skipped++;
        if (score < s_recv_score[worst]) slot = worst;
    }
    if (slot < 0)
        return;

    uint32_t key = avfx_planet_geo_key_(o, n, u, v, ru, rv, kind);
    avfx_planet_cache_t *c = avfx_planet_cache_get_(key, o, n, u, v, ru, rv, kind);
    c->last_frame = glr.drawframe;

    avfx_planet_recv_t *r = &s_recv[slot];
    VectorCopy(o, r->origin); VectorCopy(n, r->normal);
    VectorCopy(u, r->axis_u); VectorCopy(v, r->axis_v);
    r->ru = ru; r->rv = rv; r->kind = kind; r->src_index = src;
    r->earth_vis = r->moon_vis = r->sun_vis = r->bh_vis = 0.0f;
    s_recv_cache_idx[slot] = (int)(c - s_cache);
    s_recv_score[slot] = score;
    if (kind == AVFX_PLANET_RECV_WATER)
        s_planet_refl_water++;
}

/* ------------------------------------------------------------------ */
/* Collection (per-kind budgets so neither type starves the other)     */
/* ------------------------------------------------------------------ */

typedef struct { vec3_t o, n, u, v; float ru, rv, score; int kind; int src; } avfx_planet_cand_t;
static avfx_planet_cand_t s_cand[AVFX_PLANET_RECV_KINDS][AVFX_PLANET_MAX_RECV];
static int s_cand_kind_count[AVFX_PLANET_RECV_KINDS];

static void avfx_planet_cand_add_(const vec3_t o, const vec3_t n, const vec3_t u,
        const vec3_t v, float ru, float rv, int kind, int src)
{
    if (kind < 0 || kind >= AVFX_PLANET_RECV_KINDS)
        return;
    vec3_t d; VectorSubtract(o, glr.fd.vieworg, d);
    const float score = DotProduct(d, d);
    int slot;
    if (s_cand_kind_count[kind] < AVFX_PLANET_MAX_RECV) {
        slot = s_cand_kind_count[kind]++;
    } else {
        int worst = 0;
        for (int i = 1; i < AVFX_PLANET_MAX_RECV; i++)
            if (s_cand[kind][i].score > s_cand[kind][worst].score)
                worst = i;
        s_planet_refl_skipped++;
        if (score >= s_cand[kind][worst].score)
            return;
        slot = worst;
    }
    avfx_planet_cand_t *c = &s_cand[kind][slot];
    c->src = src;
    VectorCopy(o, c->o); VectorCopy(n, c->n); VectorCopy(u, c->u); VectorCopy(v, c->v);
    c->ru = ru; c->rv = rv; c->kind = kind; c->score = score;
}

static void avfx_planet_collect_puddles_(void)
{
    const int n = glr.fd.num_avfx_overlays;
    const r_avfx_overlay_t *ovs = glr.fd.avfx_overlays;
    if (!ovs || n <= 0) return;
    for (int i = 0; i < n; i++) {
        const r_avfx_overlay_t *ov = &ovs[i];
        if (ov->kind != AVFX_OVERLAY_PUDDLE) continue;
        if (ov->normal[2] < AVFX_PLANET_RECV_NORMAL_Z_MIN) continue;
        float ru = ov->extent_u_pos; if (ov->extent_u_neg > ru) ru = ov->extent_u_neg;
        float rv = ov->extent_v_pos; if (ov->extent_v_neg > rv) rv = ov->extent_v_neg;
        avfx_planet_cand_add_(ov->origin, ov->normal, ov->axis_u, ov->axis_v,
                              ru, rv, AVFX_PLANET_RECV_PUDDLE, i);
    }
}

static void avfx_planet_collect_water_(void)
{
    const int n = R_AvfxWaterReflectReceiverCount();
    for (int i = 0; i < n; i++) {
        vec3_t o, nrm, u, v; float ru = 1.0f, rv = 1.0f;
        if (!R_AvfxWaterReflectGetReceiver(i, o, nrm, u, v, &ru, &rv)) continue;
        if (nrm[2] < AVFX_PLANET_RECV_NORMAL_Z_MIN) continue;
        avfx_planet_cand_add_(o, nrm, u, v, ru, rv, AVFX_PLANET_RECV_WATER, i);
    }
}

/* Take the nearest `want` candidates of `kind`, marking taken ones. */
static int avfx_planet_take_kind_(int kind, int want,
                                  bool taken[AVFX_PLANET_RECV_KINDS][AVFX_PLANET_MAX_RECV])
{
    int selected = 0;
    for (int t = 0; t < want; t++) {
        int best = -1; float bs = 1e30f;
        for (int i = 0; i < s_cand_kind_count[kind]; i++) {
            if (taken[kind][i]) continue;
            if (s_cand[kind][i].score < bs) {
                bs = s_cand[kind][i].score;
                best = i;
            }
        }
        if (best < 0) break;
        taken[kind][best] = true;
        const avfx_planet_cand_t *c = &s_cand[kind][best];
        avfx_planet_add_receiver_(c->o, c->n, c->u, c->v, c->ru, c->rv, c->kind, c->src, c->score);
        selected++;
    }
    return selected;
}

/* ------------------------------------------------------------------ */
/* Interface                                                          */
/* ------------------------------------------------------------------ */

void R_AvfxPlanetReflections_BeginFrame(void)
{
    avfx_planet_reset_frame_();
}

void R_AvfxPlanetReflections_BuildMasks(void)
{
    /* This late receiver-local composite is only for puddles and BSP water.
     * Mirror Surfaces render celestial bodies once inside their planar reflected
     * camera, where reflected BSP depth and the SKY stencil remain authoritative. */
    int wanted = CL_AVFX_PlanetReflectionWanted();
    if (!(wanted & 3))
        return;

    float sun_dir[4], sun_col[4], moon_dir4[4], moon_phase[4];
    CL_AVFX_GetCelestial(sun_dir, sun_col, moon_dir4, moon_phase);
    float earth_dir4[4], earth_phase[4];
    CL_AVFX_GetEarth(earth_dir4, earth_phase);
    s_body_moon  = (moon_dir4[0] || moon_dir4[1] || moon_dir4[2]);
    s_body_earth = CL_AVFX_EarthEnabled() && (earth_dir4[0] || earth_dir4[1] || earth_dir4[2]);
    s_body_sun   = (sun_col[3] > 0.001f) && (sun_dir[0] || sun_dir[1] || sun_dir[2]);
    /* The Black Hole's direction comes from the renderer module's FINISHED field,
     * never from a private re-read of the cvars: one descriptor is the whole point,
     * and `Active()` is also false while the field is being generated, so a
     * half-built field can never authorize a reflection. */
    avfx_bh_patch_t bh_patch;
    s_body_bh = R_AvfxBlackHole_GetPatch(&bh_patch);
    if (s_body_bh)
        VectorCopy(bh_patch.dir, s_bh_dir);

    s_planet_refl_planets = (s_body_earth?1:0) + (s_body_moon?1:0) + (s_body_sun?1:0)
                          + (s_body_bh?1:0);
    if (s_planet_refl_planets == 0)
        return;
    VectorCopy(earth_dir4, s_earth_dir);
    VectorCopy(moon_dir4,  s_moon_dir);
    VectorCopy(sun_dir,    s_sun_dir);
    s_body_sig = avfx_planet_body_sig_(s_earth_dir, s_moon_dir, s_sun_dir, s_bh_dir);

    /* Strength/distortion ownership: puddle receivers follow the puddle model
     * reflection; water receivers follow the water model reflection + water ripple. */
    float pp[4]; CL_AVFX_GetPlanetReflectionParams(pp);
    s_puddle_strength = Q_clipf(pp[0], 0.0f, 1.0f);
    s_puddle_distort = pp[1]; s_puddle_distort_speed = pp[2];
    float wpp[4]; CL_AVFX_GetWaterPlanetReflectionParams(wpp);
    s_water_strength = Q_clipf(wpp[0], 0.0f, 1.0f);
    s_water_distort = wpp[1]; s_water_distort_speed = wpp[2];
    /* Collect candidates, then take nearest per kind with reserved budgets so one
     * enabled wet-receiver type cannot crowd the other out; fill the remainder by
     * global nearest. */
    memset(s_cand_kind_count, 0, sizeof(s_cand_kind_count));
    if (wanted & 1) avfx_planet_collect_puddles_();
    if (wanted & 2) avfx_planet_collect_water_();
    if (s_cand_kind_count[AVFX_PLANET_RECV_PUDDLE] <= 0 &&
        s_cand_kind_count[AVFX_PLANET_RECV_WATER]  <= 0) {
        s_planet_refl_path = AVFX_PLANET_REFL_PATH_UNSUPPORTED;
        return;
    }

    static bool taken[AVFX_PLANET_RECV_KINDS][AVFX_PLANET_MAX_RECV];
    memset(taken, 0, sizeof(taken));
    const int pud = s_cand_kind_count[AVFX_PLANET_RECV_PUDDLE];
    const int wat = s_cand_kind_count[AVFX_PLANET_RECV_WATER];
    const int water_limit = Q_clip(CL_AVFX_WaterReflectPlanetReceiverLimit(),
                                   1, AVFX_PLANET_MAX_RECV);
    s_planet_refl_water_candidates = wat;
    s_planet_refl_water_limit = water_limit;
    int kinds_present = (pud > 0) + (wat > 0);
    int both = (kinds_present > 1);
    int water_first = both ? (wat < AVFX_PLANET_WATER_RESERVE ? wat : AVFX_PLANET_WATER_RESERVE) : 0;
    if (water_first > water_limit)
        water_first = water_limit;
    int pud_first   = both ? (pud < AVFX_PLANET_PUDDLE_RESERVE ? pud : AVFX_PLANET_PUDDLE_RESERVE) : 0;
    int water_selected = avfx_planet_take_kind_(AVFX_PLANET_RECV_WATER, water_first, taken);
    avfx_planet_take_kind_(AVFX_PLANET_RECV_PUDDLE, pud_first,   taken);
    /* Fill any remaining slots by overall nearest (either kind). */
    while (s_recv_count < AVFX_PLANET_MAX_RECV) {
        int best_kind = -1, best = -1;
        float bs = 1e30f;
        for (int kind = 0; kind < AVFX_PLANET_RECV_KINDS; kind++) {
            if (kind == AVFX_PLANET_RECV_WATER && water_selected >= water_limit)
                continue;
            for (int i = 0; i < s_cand_kind_count[kind]; i++) {
                if (!taken[kind][i] && s_cand[kind][i].score < bs) {
                    bs = s_cand[kind][i].score;
                    best_kind = kind;
                    best = i;
                }
            }
        }
        if (best_kind < 0) break;
        taken[best_kind][best] = true;
        const avfx_planet_cand_t *c = &s_cand[best_kind][best];
        avfx_planet_add_receiver_(c->o, c->n, c->u, c->v, c->ru, c->rv, c->kind, c->src, c->score);
        if (best_kind == AVFX_PLANET_RECV_WATER)
            water_selected++;
    }
    /* Lower water-reflection quality tiers deliberately omit the farthest BSP
     * water receivers. Puddle receivers keep their own complete budget. */
    if (wat > water_selected)
        s_planet_refl_skipped += wat - water_selected;
    if (s_recv_count <= 0) { s_planet_refl_path = AVFX_PLANET_REFL_PATH_UNSUPPORTED; return; }

    /* Stage mask (re)builds for this frame's receivers under the trace budget.
     * Prefer entries that are not yet complete for the current body signature. */
    int budget = AVFX_PLANET_TRACE_BUDGET;
    for (int pass = 0; pass < 2 && budget > 0; pass++) {
        for (int i = 0; i < s_recv_count && budget > 0; i++) {
            avfx_planet_cache_t *c = &s_cache[s_recv_cache_idx[i]];
            bool dirty = !(c->complete && c->built_sig == s_body_sig);
            /* pass 0: only dirty entries; pass 1: also top up in-progress ones */
            if (pass == 0 && !dirty) continue;
            int before = c->back_progress;
            int used = avfx_planet_stage_build_(c, s_body_sig, budget);
            if (used > 0) {
                budget -= used;
                if (before == 0) {
                    s_planet_refl_rebuilds++;
                    s_planet_refl_rebuild_reason = (c->built_sig == 0) ? "first" : "body_moved";
                }
            }
        }
    }

    /* Pack the composite mask atlas from the completed live masks (incomplete =
     * fully occluded so a not-yet-built receiver never leaks a through-wall body).
     * Bump the generation only when the packed content changes. */
    bool changed = false;
    for (int i = 0; i < s_recv_count; i++) {
        avfx_planet_cache_t *c = &s_cache[s_recv_cache_idx[i]];
        uint8_t *dst = &s_atlas[i * AVFX_PLANET_MASK_BYTES];
        if (c->complete && c->built_sig == s_body_sig) {
            if (memcmp(dst, c->mask, AVFX_PLANET_MASK_BYTES)) { memcpy(dst, c->mask, AVFX_PLANET_MASK_BYTES); changed = true; }
        } else {
            /* zero (occluded) tile until this receiver's mask completes */
            for (int b = 0; b < AVFX_PLANET_MASK_BYTES; b++) if (dst[b]) { dst[b] = 0; changed = true; }
        }
        /* summary averages for the diagnostic line only */
        int se = 0, sm = 0, ss = 0, sb = 0;
        for (int cell = 0; cell < AVFX_PLANET_MASK_CELLS; cell++) {
            se += dst[cell*4+0]; sm += dst[cell*4+1];
            ss += dst[cell*4+2]; sb += dst[cell*4+3];
            s_planet_refl_cells_total++;
            if (dst[cell*4+0] || dst[cell*4+1] || dst[cell*4+2] || dst[cell*4+3])
                s_planet_refl_cells_visible++;   /* at least one body open in this cell */
        }
        s_recv[i].earth_vis = se / (255.0f * AVFX_PLANET_MASK_CELLS);
        s_recv[i].moon_vis  = sm / (255.0f * AVFX_PLANET_MASK_CELLS);
        s_recv[i].sun_vis   = ss / (255.0f * AVFX_PLANET_MASK_CELLS);
        s_recv[i].bh_vis    = sb / (255.0f * AVFX_PLANET_MASK_CELLS);
        if (s_recv[i].earth_vis > 0.0f || s_recv[i].moon_vis > 0.0f
         || s_recv[i].sun_vis > 0.0f || s_recv[i].bh_vis > 0.0f)
            s_planet_refl_vis++;
        if (s_recv[i].bh_vis > 0.0f)
            s_planet_refl_bh_cells++;
    }
    if (changed || s_recv_count != s_atlas_count)
        s_atlas_generation++;
    s_atlas_count = s_recv_count;

    s_planet_refl_recv = s_recv_count;
    s_planet_refl_path = AVFX_PLANET_REFL_PATH_BSP_MASK;
}

void R_AvfxPlanetReflections_BindForComposite(void)
{
    /* Nothing to bind while the planet path is disabled or not a live BSP mask. */
    if (s_planet_refl_path == AVFX_PLANET_REFL_PATH_DISABLED)
        return;
    if (s_planet_refl_path != AVFX_PLANET_REFL_PATH_BSP_MASK)
        return;
    if (s_recv_count <= 0)
        return;
}

bool R_AvfxPlanetReflections_GetComposite(avfx_planet_composite_t *out)
{
    if (!out)
        return false;
    if (s_planet_refl_path != AVFX_PLANET_REFL_PATH_BSP_MASK)
        return false;
    if (s_recv_count <= 0)
        return false;
    if (!s_body_earth && !s_body_moon && !s_body_sun && !s_body_bh)
        return false;

    out->have_earth = s_body_earth ? 1 : 0;
    out->have_moon  = s_body_moon ? 1 : 0;
    out->have_sun   = s_body_sun ? 1 : 0;
    out->have_bh    = s_body_bh ? 1 : 0;
    out->receivers  = s_recv;
    out->num_receivers = s_recv_count;
    out->mask = s_atlas;
    out->mask_dim = AVFX_PLANET_MASK_DIM;
    out->mask_generation = s_atlas_generation;
    out->puddle_strength = s_puddle_strength;
    out->puddle_distort = s_puddle_distort;
    out->puddle_distort_speed = s_puddle_distort_speed;
    out->water_strength = s_water_strength;
    out->water_distort = s_water_distort;
    out->water_distort_speed = s_water_distort_speed;
    return true;
}

void R_AvfxPlanetReflections_Info(char *out, size_t out_size)
{
    const char *path_name;
    if (!out || out_size == 0)
        return;

    switch (s_planet_refl_path) {
    case AVFX_PLANET_REFL_PATH_BSP_MASK:    path_name = "bsp_mask";    break;
    case AVFX_PLANET_REFL_PATH_SHADOW_MASK: path_name = "shadow_mask"; break;
    case AVFX_PLANET_REFL_PATH_UNSUPPORTED: path_name = "unsupported"; break;
    case AVFX_PLANET_REFL_PATH_ERROR:       path_name = "error";       break;
    default:                                path_name = "disabled";    break;
    }

    char body_buf[32];
    body_buf[0] = '\0';
    if (s_body_earth) Q_strlcat(body_buf, "earth", sizeof(body_buf));
    if (s_body_moon)  { if (body_buf[0]) Q_strlcat(body_buf, "+", sizeof(body_buf)); Q_strlcat(body_buf, "moon", sizeof(body_buf)); }
    if (s_body_sun)   { if (body_buf[0]) Q_strlcat(body_buf, "+", sizeof(body_buf)); Q_strlcat(body_buf, "sun", sizeof(body_buf)); }
    if (s_body_bh)    { if (body_buf[0]) Q_strlcat(body_buf, "+", sizeof(body_buf)); Q_strlcat(body_buf, "blackhole", sizeof(body_buf)); }
    if (!body_buf[0]) Q_strlcpy(body_buf, "none", sizeof(body_buf));

    Q_snprintf(out, out_size,
               "path=%s recv=%d water=%d water_src=%d water_limit=%d skipped=%d mask=%dx%dx4 gen=%u rebuild=%d(%s) traces=%d vis=%d cells=%d/%d bh_recv=%d pl=%d body=%s dyn=cached",
               path_name, s_planet_refl_recv, s_planet_refl_water,
               s_planet_refl_water_candidates, s_planet_refl_water_limit,
               s_planet_refl_skipped,
               AVFX_PLANET_MASK_DIM, AVFX_PLANET_MASK_DIM, s_atlas_generation,
               s_planet_refl_rebuilds, s_planet_refl_rebuild_reason,
               s_planet_refl_traces, s_planet_refl_vis,
               s_planet_refl_cells_visible, s_planet_refl_cells_total,
               s_planet_refl_bh_cells, s_planet_refl_planets, body_buf);
}
