/*
Copyright (C) 1997-2001 Id Software, Inc.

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
// cl_view.c -- player rendering positioning

#include "client.h"
#include "trail_fx.h"
#include "client/esports.h"
#include "avfx.h"        /* CL_AVFX_PointInNoContactVolume — no-contact overlay gate */
#include "vis_items.h"
#include "item_jelly.h"
#include "refresh/q2prox_sp_geo_deform.h"
#include "common/q2prox_surface_topology.h"

/* Client-safe tessellation status queries (declared in refresh/q2prox_bsp_tess.h,
 * which is not includable here — it references render-only types like glIndex_t).
 * Both read only persistent cvar/capability state, never render-frame state. */
bool Q2PX_BspTess_CapabilityAvailable(void);
bool Q2PX_BspTess_ArchitectureEnabled(void);

//=============
//
// development tools for weapons
//
int         gun_frame;
qhandle_t   gun_model;

//=============

static cvar_t   *cl_add_particles;
static cvar_t   *cl_add_lights;
static cvar_t   *cl_add_entities;
static cvar_t   *cl_add_blend;

#if USE_DEBUG
static cvar_t   *cl_testparticles;
static cvar_t   *cl_testentities;
static cvar_t   *cl_testlights;
static cvar_t   *cl_testblend;

static cvar_t   *cl_stats;
#endif

cvar_t   *cl_adjustfov;

int         r_numdlights;
dlight_t    r_dlights[MAX_DLIGHTS];

int         r_numentities;
entity_t    r_entities[MAX_ENTITIES];

int         r_numparticles;
particle_t  r_particles[MAX_PARTICLES];

lightstyle_t    r_lightstyles[MAX_LIGHTSTYLES];

/* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.
 *
 * Visibility-overlay queue.  vis_items.c emits item/weapon shell+tint
 * highlights here when cl_vis_overlay_batch is enabled, instead of
 * adding two regular entity_t copies via V_AddEntity().  Refresh
 * consumes refdef.vis_overlays / refdef.num_vis_overlays inside
 * R_RenderFrame and (Phase 2) drains them through legacy
 * VI_AddHighlightEntity-equivalent rendering.  Phase 3 will replace
 * the drain with a bucketed glDrawElementsInstanced path.
 *
 * Sized for ~3× the worst observed per-frame overlay count from the
 * v5 matrix (53 items × 2 passes ≈ 106 records but we store one
 * record per item, not per pass; so 53 + headroom).  Overflow
 * silently drops the overlay and increments a counter so PO can spot
 * undersized buffers in `vis_perf`. */
#define MAX_VIS_OVERLAYS    256

int                 r_num_vis_overlays;
r_vis_overlay_t     r_vis_overlays[MAX_VIS_OVERLAYS];
unsigned            r_vis_overlay_overflow;     /* cumulative since vis_perf_reset */

/* Q2PRO-X AVFX Phase 3c — flat surface overlay queue.  Bumped
 * from 768 to 16384 so the surface_field renderer can emit one
 * overlay per active cell across multiple buckets without
 * silently dropping the tail.  PO observed coverage capped at
 * ~1/10 of expected because 8700 active snow cells were getting
 * truncated to the first 768.  Memory cost: 16384 ×
 * sizeof(r_avfx_overlay_t) ≈ 1.3 MB; tolerable.  Per-frame
 * iteration cost is unchanged (the renderer batches up to
 * TESS_MAX_VERTICES / 6 = ~1024 overlays per draw call). */
#define MAX_AVFX_OVERLAYS   16384
int                 r_num_avfx_overlays;
r_avfx_overlay_t    r_avfx_overlays[MAX_AVFX_OVERLAYS];
unsigned            r_avfx_overlay_overflow;

/* Q2PRO-X AVFX Phase 3h — 3D snow flake batch.  Pool sized to v1's
 * cap target (~256) plus headroom so density / weather quality
 * scaling can push higher in v2 without pool resize.  Memory cost
 * 1024 × sizeof(r_avfx_flake_t) ≈ 56 KB.
 *
 * AVFX Perf P3C 2026-05-10 — bumped 1024 → 16384 to host bulk
 * volume snow when `cl_avfx_weather_renderer 2` activates the
 * GPU-instanced path (avfx_p3a_active_path_last_ ==
 * AVFX_P3B_PATH_INSTANCED).  Bulk snow then fills the flake pool
 * instead of calling V_AddParticle, and the refresh-side
 * GL_DrawAvfxSnowInstanced renders the whole pool in one
 * glDrawElementsInstanced call.  Static cost: 16384 × 52 bytes ≈
 * 850 KB, fits in BSS without runtime growth. */
#define MAX_AVFX_FLAKES     16384
int                 r_num_avfx_flakes;
r_avfx_flake_t      r_avfx_flakes[MAX_AVFX_FLAKES];
unsigned            r_avfx_flake_overflow;
/* Q2PRO-X AVFX Phase 3h v2 — set by avfx.c each frame from
 * cl_avfx_snow_flakes_3d_crossed.  Copied into refdef just below. */
int                 r_avfx_flakes_crossed;

/* Q2PRO-X AVFX Phase 3h v3 step 4 — runoff stream pool.  Filled by
 * avfx.c via V_AddAvfxRunoff after the per-frame stream collector
 * decides which streams survive the global cap.  Cap at 256 — well
 * above AVFX_RUNOFF_MAX (128) so the rare edge case where future
 * cascade depth > 0 emits more than the cap'd active count still
 * has headroom.  Memory cost: ~52 bytes × 256 ≈ 13 KB. */
#define MAX_AVFX_RUNOFFS    2048    /* must be ≥ AVFX_RUNOFF_MAX (384, see avfx.c)
                                     * with headroom for cascade depth > 0
                                     * (PO 2026-05-05 Bugs/27 — bumped 192→384
                                     * to reduce cascade flow flicker on player
                                     * movement; renderer pool follows).  TZ
                                     * 2026-06-06 — bumped 512→2048 so the organic
                                     * runoff variant can emit up to ~4 strands +
                                     * specular per stream without dropping.
                                     * Memory: ~60 B × 2048 ≈ 120 KB. */
int                 r_num_avfx_runoffs;
r_avfx_runoff_t     r_avfx_runoffs[MAX_AVFX_RUNOFFS];
unsigned            r_avfx_runoff_overflow;

/* Q2PRO-X AVFX 2026-05-04 — Surface Flow Path pool.  Filled per frame
 * by avfx.c's surface walker.  Cap 768 covers heavy scenes (many
 * concurrent stream landings × 6+ segments / path).  Memory: ~64 B
 * × 768 ≈ 48 KB. */
#define MAX_AVFX_FLOW_SHEETS 768
int                 r_num_avfx_flow_sheets;
r_avfx_flow_sheet_t r_avfx_flow_sheets[MAX_AVFX_FLOW_SHEETS];
unsigned            r_avfx_flow_sheet_overflow;

/* Q2PRO-X AVFX Phase 3A 2026-05-06 — connected snow-mesh patch pool.
 * Filled per frame by AVFX_Field_EmitSnowMeshes.  Each patch descriptor
 * is ~600 bytes (header + 17×17 height/alpha bytes).
 *
 * Cap 1024 (was 256 → caused flicker per Codex 2026-05-06 phase3a
 * stabilization response: worker output buffer was sized 1024 but
 * the view-side queue still capped at 256, so each frame's drain
 * dropped a non-deterministic subset → visible flicker as worker
 * race order shuffled which patches survived).  Memory: ~600 B ×
 * 1024 ≈ 600 KB. */
#define MAX_AVFX_SNOW_PATCHES 1024
int                  r_num_avfx_snow_patches;
r_avfx_snow_patch_t  r_avfx_snow_patches[MAX_AVFX_SNOW_PATCHES];
unsigned             r_avfx_snow_patch_overflow;

/* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam bubble pool.
 * Filled by avfx.c::avfx_emit_foam_bubbles when
 * `cl_avfx_rain_gpu_debris 1` AND foam-shader caps are OK; otherwise
 * stays empty (and the GPU draw is a zero-cost early-out).  Cap
 * matches the host-side AVFX_FOAM_ANIM_HOST_CAP (16384) in
 * src/refresh/main.c — instances beyond that get dropped at upload
 * time, so the view-side cap matches to avoid wasted V_AddAvfxFoamAnim
 * work.  The avfx.c foam-bubble pool itself goes higher
 * (AVFX_FOAM_BUBBLE_MAX = 24576) under heavy rain bursts, but Q1 LOD
 * culling typically keeps the rendered subset well below 16384 even
 * at Ultra preset.  Memory: ~64 B × 16384 = 1 MB. */
#define MAX_AVFX_FOAM_ANIMS  16384
int                  r_num_avfx_foam_anims;
r_avfx_foam_anim_t   r_avfx_foam_anims[MAX_AVFX_FOAM_ANIMS];
unsigned             r_avfx_foam_anim_overflow;

/* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated puddle-dust emitter
 * pool.  One record per active puddle decal — far smaller cap than
 * foam since PO's heaviest captures show ~450 emitters/frame even
 * under saturating rain.  Cap 2048 gives 4× headroom.  Memory:
 * ~64 B × 2048 = 128 KB BSS. */
#define MAX_AVFX_DUST_EMITTERS  2048
int                     r_num_avfx_dust_emitters;
r_avfx_dust_emitter_t   r_avfx_dust_emitters[MAX_AVFX_DUST_EMITTERS];
unsigned                r_avfx_dust_emitter_overflow;

/* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — module-owned packed grass
 * instance buffer handed to refresh via V_SetAvfxGrass().  Unlike the pooled
 * queues above, view.c only holds the pointer + count; the buffer memory
 * lives in avfx_surface_objects.c and is grown/reused across frames so the
 * up-to-96000-instance cap never becomes a permanent BSS array. */
int                     r_num_avfx_grass;
const r_avfx_grass_t   *r_avfx_grass_ptr;

/*
====================
V_ClearScene

Specifies the model that will be used as the world
====================
*/
static void V_ClearScene(void)
{
    r_numdlights = 0;
    r_numentities = 0;
    r_numparticles = 0;
    r_num_vis_overlays = 0;
    r_num_avfx_overlays = 0;
    IJ_FrameBegin();
    cl_avfx_sky_probe_lookups = 0;   /* Codex #6 — per-frame sky-floor probe accounting */
    cl_avfx_sky_probe_traces = 0;
    cl_avfx_sky_probe_cache_replacements = 0;
    r_num_avfx_flakes = 0;
    r_avfx_flakes_crossed = 0;
    r_num_avfx_runoffs = 0;
    r_num_avfx_flow_sheets = 0;
    r_num_avfx_snow_patches = 0;
    r_num_avfx_foam_anims = 0;
    r_num_avfx_dust_emitters = 0;
    r_num_avfx_grass = 0;
    r_avfx_grass_ptr = NULL;
}

/*
====================
V_SetAvfxGrass

Q2PRO-X 1.5 Surface Objects / Grass — avfx_surface_objects.c hands its
reusable, already-packed one-frame grass instance buffer to refresh here
each frame it is active.  view.c retains only the pointer + count; the
buffer stays owned by the client module and must remain valid through the
matching R_RenderFrame.  Empty-zero-cost when grass is inactive.
====================
*/
void V_SetAvfxGrass(const r_avfx_grass_t *buf, int count)
{
    if (!buf || count <= 0) {
        r_avfx_grass_ptr = NULL;
        r_num_avfx_grass = 0;
        return;
    }
    r_avfx_grass_ptr = buf;
    r_num_avfx_grass = count;
}

/*
=====================
V_AddEntity

=====================
*/
void V_AddEntity(const entity_t *ent)
{
    entity_t *added;

    if (r_numentities >= MAX_ENTITIES)
        return;
    added = &r_entities[r_numentities++];
    *added = *ent;
    IJ_FilterAdded(added);
    /* gl_modulate_group_*: RF_WEAPONMODEL is only ever the first-person gun,
     * its shell pass and highlight copies (VIEWWEAPON) or the muzzle flash, an
     * effect (neutral).  Beams and flares are never alias models: neutral. */
    if (ent->flags & RF_WEAPONMODEL)
        added->model_group = (cl.weapon.muzzle.model && ent->model == cl.weapon.muzzle.model)
            ? MODEL_GROUP_NONE : MODEL_GROUP_VIEWWEAPON;
    else if (ent->flags & (RF_BEAM | RF_FLARE))
        added->model_group = MODEL_GROUP_NONE;
}

/*
=====================
V_AddVisOverlay  (Q2PRO-X 2026-04-26 perf — Phase 2 of Option O)

Submit a single visibility-highlight overlay record.  vis_items.c
calls this in place of two V_AddEntity copies (shell + tint) when
the overlay-batch path is enabled.  Refresh side consumes the
collected list out of refdef.vis_overlays inside R_RenderFrame.
=====================
*/
void V_AddVisOverlay(const r_vis_overlay_t *ov)
{
    if (r_num_vis_overlays >= MAX_VIS_OVERLAYS) {
        r_vis_overlay_overflow++;
        return;
    }
    r_vis_overlays[r_num_vis_overlays++] = *ov;
}

/*
=====================
V_AddAvfxOverlay  (Q2PRO-X AVFX Phase 3a)

Submit a single flat AVFX surface overlay record (puddle / snow
cell / ring annulus) to be rasterized as an alpha quad inside
R_RenderFrame.  Has its own pool — never touches r_numentities /
r_numparticles, so storm/lightning/gameplay rendering is
unaffected.  Overflow silently drops the overlay and increments
a counter so PO can spot undersized buffers via cl_avfx_info.
=====================
*/
static float V_AvfxOverlayGeoSampleStep(const r_avfx_overlay_t *ov, int use_u)
{
    float step = 16.0f;

    if (use_u) {
        if (ov->extent_u_pos > step) step = ov->extent_u_pos;
        if (ov->extent_u_neg > step) step = ov->extent_u_neg;
        if (ov->flags & R_AVFX_OVERLAY_FAN8) {
            if (ov->fan_extents[0]  > step) step = ov->fan_extents[0];
            if (ov->fan_extents[16] > step) step = ov->fan_extents[16];
        }
    } else {
        if (ov->extent_v_pos > step) step = ov->extent_v_pos;
        if (ov->extent_v_neg > step) step = ov->extent_v_neg;
        if (ov->flags & R_AVFX_OVERLAY_FAN8) {
            if (ov->fan_extents[8]  > step) step = ov->fan_extents[8];
            if (ov->fan_extents[24] > step) step = ov->fan_extents[24];
        }
    }

    if (step < 8.0f)
        step = 8.0f;
    if (step > 64.0f)
        step = 64.0f;
    return step;
}

static void V_AdjustAvfxOverlayForGeoDeform(r_avfx_overlay_t *out)
{
    vec3_t origin;
    vec3_t probe_u, probe_v;
    vec3_t adj_origin, adj_u, adj_v;
    vec3_t new_u, new_v, new_n;
    float sample_u, sample_v;
    float len_u, len_v, len_n, dot;
    qboolean moved_origin, moved_u, moved_v;

    VectorCopy(out->origin, origin);

    moved_origin = Q2PX_SpGeoDeform_AdjustVisualPoint(origin, adj_origin,
                                                       Q2PX_GEO_VISUAL_DEFAULT);

    sample_u = V_AvfxOverlayGeoSampleStep(out, 1);
    sample_v = V_AvfxOverlayGeoSampleStep(out, 0);

    VectorMA(origin, sample_u, out->axis_u, probe_u);
    VectorMA(origin, sample_v, out->axis_v, probe_v);

    moved_u = Q2PX_SpGeoDeform_AdjustVisualPoint(probe_u, adj_u,
                                                 Q2PX_GEO_VISUAL_DEFAULT);
    moved_v = Q2PX_SpGeoDeform_AdjustVisualPoint(probe_v, adj_v,
                                                 Q2PX_GEO_VISUAL_DEFAULT);

    if (!moved_origin && !moved_u && !moved_v)
        return;

    VectorCopy(adj_origin, out->origin);

    /* S2b.2 — keep overlays tangent to the render-deformed surface:
     * sample two neighbouring visual points in the overlay basis,
     * then rebuild an orthonormal basis.  This is still a final
     * render-only adjustment; AVFX support/probe math stays in
     * original BSP coordinates. */
    VectorSubtract(adj_u, adj_origin, new_u);
    len_u = VectorNormalize(new_u);
    if (len_u < 0.001f)
        return;

    VectorSubtract(adj_v, adj_origin, new_v);
    dot = DotProduct(new_v, new_u);
    VectorMA(new_v, -dot, new_u, new_v);
    len_v = VectorNormalize(new_v);
    if (len_v < 0.001f)
        return;

    CrossProduct(new_u, new_v, new_n);
    len_n = VectorNormalize(new_n);
    if (len_n < 0.001f)
        return;

    if (DotProduct(new_n, out->normal) < 0.0f) {
        VectorInverse(new_n);
        VectorInverse(new_v);
    }

    VectorCopy(new_u, out->axis_u);
    VectorCopy(new_v, out->axis_v);
    VectorCopy(new_n, out->normal);
}

/* Codex 2026-07-10 (#6) — bounded dead-zone SURF_SKY-floor verdict cache.
 *
 * The out-of-bounds "sky sea" floor (cor_ffa_d) is a SOLID SURF_SKY brush at fixed
 * X-Y cells; thousands of AVFX overlays land on the same few spots every frame.  A
 * per-overlay CM_BoxTrace therefore scaled with the 16384-overlay pool — a real CPU
 * regression (Codex #6).  The verdict (is the surface directly under this overlay a
 * sky brush?) is a property of the static contact cell, so cache it by quantized
 * (position cell, normal) and only trace on a cache miss.  Trace count is bounded by
 * the number of DISTINCT contact cells, not the overlay count.  The cache is dropped
 * only when the map (bsp) changes; overlays never rest on moving geometry here. */
#define AVFX_SKY_FLOOR_CACHE_SETS 4096   /* power of two */
#define AVFX_SKY_FLOOR_CACHE_WAYS 8
typedef struct {
    int32_t kx, ky, kz, kn;
    bool    used;
    uint8_t verdict;   /* 1 = rests on a SURF_SKY brush */
    uint32_t last_use;
} avfx_sky_floor_entry_t;
static avfx_sky_floor_entry_t
    avfx_sky_floor_cache[AVFX_SKY_FLOOR_CACHE_SETS][AVFX_SKY_FLOOR_CACHE_WAYS];
static const void *avfx_sky_floor_cache_bsp;
static uint32_t avfx_sky_floor_cache_clock;

static bool V_AvfxOverlayOnSkyFloor(const vec3_t origin, const vec3_t normal)
{
    cl_avfx_sky_probe_lookups++;
    if (!cl.bsp)
        return false;
    if (avfx_sky_floor_cache_bsp != (const void *)cl.bsp) {
        memset(avfx_sky_floor_cache, 0, sizeof(avfx_sky_floor_cache));
        avfx_sky_floor_cache_bsp = (const void *)cl.bsp;
        avfx_sky_floor_cache_clock = 0;
    }

    vec3_t sn;
    VectorCopy(normal, sn);
    if (VectorNormalize(sn) < 0.25f)
        VectorSet(sn, 0.0f, 0.0f, 1.0f);

    /* 4-unit position cells + coarse per-axis normal (distinguishes floor/wall/
     * ceiling contacts that could share a cell). */
    const int32_t kx = (int32_t)floorf(origin[0] / 4.0f);
    const int32_t ky = (int32_t)floorf(origin[1] / 4.0f);
    const int32_t kz = (int32_t)floorf(origin[2] / 4.0f);
    const int32_t kn = ((int32_t)lroundf(sn[0] * 4.0f) + 8)
                     | (((int32_t)lroundf(sn[1] * 4.0f) + 8) << 6)
                     | (((int32_t)lroundf(sn[2] * 4.0f) + 8) << 12);

    uint32_t h = (uint32_t)kx * 73856093u ^ (uint32_t)ky * 19349663u
               ^ (uint32_t)kz * 83492791u ^ (uint32_t)kn * 2654435761u;
    avfx_sky_floor_entry_t *set =
        avfx_sky_floor_cache[h & (AVFX_SKY_FLOOR_CACHE_SETS - 1)];
    avfx_sky_floor_entry_t *e = NULL;
    avfx_sky_floor_entry_t *lru = &set[0];
    for (int way = 0; way < AVFX_SKY_FLOOR_CACHE_WAYS; way++) {
        avfx_sky_floor_entry_t *cur = &set[way];
        if (cur->used && cur->kx == kx && cur->ky == ky &&
            cur->kz == kz && cur->kn == kn) {
            cur->last_use = ++avfx_sky_floor_cache_clock;
            return cur->verdict != 0;
        }
        if (!cur->used && !e)
            e = cur;
        if (cur->last_use < lru->last_use)
            lru = cur;
    }
    if (!e) {
        e = lru;
        cl_avfx_sky_probe_cache_replacements++;
    }

    /* Miss (or hash collision with a different cell): trace once, then memoize. */
    vec3_t ss, se;
    VectorMA(origin,  4.0f, sn, ss);
    VectorMA(origin, -8.0f, sn, se);
    trace_t str;
    CM_BoxTrace(&str, ss, se, vec3_origin, vec3_origin,
                cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
    cl_avfx_sky_probe_traces++;
    bool sky = (str.fraction < 1.0f && str.surface
             && (str.surface->flags & SURF_SKY));

    e->used = true;
    e->kx = kx; e->ky = ky; e->kz = kz; e->kn = kn;
    e->verdict = sky ? 1 : 0;
    e->last_use = ++avfx_sky_floor_cache_clock;
    return sky;
}

/* Puddle/liquid fence cache.  CM_PointContents below reads the static
 * world BSP only.  A mature puddle submits identical geometry every frame,
 * so repeating up to 51 point queries cannot produce a different verdict.
 * Exact geometry comparison keeps growing puddles honest: any changed fan
 * extent misses and is checked again before the new footprint is accepted. */
#define AVFX_PUDDLE_LIQ_CACHE_SETS 2048
#define AVFX_PUDDLE_LIQ_CACHE_WAYS 4
typedef struct {
    r_avfx_overlay_t geometry;
    uint32_t last_use;
    bool used;
    bool blocked;
} avfx_puddle_liq_cache_entry_t;
static avfx_puddle_liq_cache_entry_t
    avfx_puddle_liq_cache[AVFX_PUDDLE_LIQ_CACHE_SETS][AVFX_PUDDLE_LIQ_CACHE_WAYS];
static const void *avfx_puddle_liq_cache_bsp;
static uint32_t avfx_puddle_liq_cache_clock;

static uint64_t V_AvfxPuddleLiquidHash(const r_avfx_overlay_t *ov)
{
    uint64_t h = UINT64_C(1469598103934665603);
#define AVFX_HASH_BYTES(P_, N_) do {                                      \
        const uint8_t *_b = (const uint8_t *)(P_);                         \
        for (size_t _i = 0; _i < (N_); _i++) {                            \
            h ^= _b[_i];                                                   \
            h *= UINT64_C(1099511628211);                                  \
        }                                                                  \
    } while (0)
    AVFX_HASH_BYTES(ov->origin, sizeof(ov->origin));
    AVFX_HASH_BYTES(ov->normal, sizeof(ov->normal));
    AVFX_HASH_BYTES(ov->axis_u, sizeof(ov->axis_u));
    AVFX_HASH_BYTES(ov->axis_v, sizeof(ov->axis_v));
    AVFX_HASH_BYTES(&ov->extent_u_pos, sizeof(float) * 4);
    if (ov->flags & R_AVFX_OVERLAY_FAN8)
        AVFX_HASH_BYTES(ov->fan_extents, sizeof(ov->fan_extents));
    h ^= (uint64_t)(ov->flags & R_AVFX_OVERLAY_FAN8);
#undef AVFX_HASH_BYTES
    return h;
}

static bool V_AvfxPuddleLiquidGeometryEqual(const r_avfx_overlay_t *a,
                                             const r_avfx_overlay_t *b)
{
    if ((a->flags & R_AVFX_OVERLAY_FAN8) !=
        (b->flags & R_AVFX_OVERLAY_FAN8))
        return false;
    if (memcmp(a->origin, b->origin, sizeof(a->origin)) != 0
     || memcmp(a->normal, b->normal, sizeof(a->normal)) != 0
     || memcmp(a->axis_u, b->axis_u, sizeof(a->axis_u)) != 0
     || memcmp(a->axis_v, b->axis_v, sizeof(a->axis_v)) != 0
     || memcmp(&a->extent_u_pos, &b->extent_u_pos, sizeof(float) * 4) != 0)
        return false;
    return !(a->flags & R_AVFX_OVERLAY_FAN8)
        || memcmp(a->fan_extents, b->fan_extents,
                  sizeof(a->fan_extents)) == 0;
}

static bool V_AvfxPuddleTouchesLiquidRaw(const r_avfx_overlay_t *ov)
{
    vec3_t n;
    VectorCopy(ov->normal, n);
    if (VectorNormalize(n) < 0.25f)
        VectorSet(n, 0.0f, 0.0f, 1.0f);

    const float probe_offsets[] = { 0.0f, -2.0f, -6.0f };
    bool touches_liquid = false;

#define AVFX_PUDDLE_LIQUID_SAMPLE(P_) do {                                \
        for (size_t _k = 0; _k < q_countof(probe_offsets); _k++) {        \
            vec3_t _probe;                                                 \
            VectorMA((P_), probe_offsets[_k], n, _probe);                 \
            if (CM_PointContents(_probe, cl.bsp->nodes,                   \
                                 cl.csr.extended) & MASK_WATER) {         \
                touches_liquid = true;                                    \
                break;                                                    \
            }                                                              \
        }                                                                  \
    } while (0)

    AVFX_PUDDLE_LIQUID_SAMPLE(ov->origin);
    if (!touches_liquid && (ov->flags & R_AVFX_OVERLAY_FAN8)) {
        for (int i = 0; i < R_AVFX_FAN_N && !touches_liquid; i += 2) {
            vec3_t p;
            float u = r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i];
            float v = r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i];
            VectorMA(ov->origin, u, ov->axis_u, p);
            VectorMA(p, v, ov->axis_v, p);
            AVFX_PUDDLE_LIQUID_SAMPLE(p);
        }
    } else if (!touches_liquid) {
        const float corners[4][2] = {
            {  ov->extent_u_pos,  ov->extent_v_pos },
            {  ov->extent_u_pos, -ov->extent_v_neg },
            { -ov->extent_u_neg,  ov->extent_v_pos },
            { -ov->extent_u_neg, -ov->extent_v_neg },
        };
        for (int i = 0; i < 4 && !touches_liquid; i++) {
            vec3_t p;
            VectorMA(ov->origin, corners[i][0], ov->axis_u, p);
            VectorMA(p, corners[i][1], ov->axis_v, p);
            AVFX_PUDDLE_LIQUID_SAMPLE(p);
        }
    }
#undef AVFX_PUDDLE_LIQUID_SAMPLE
    return touches_liquid;
}

static bool V_AvfxPuddleTouchesLiquid(const r_avfx_overlay_t *ov)
{
    if (avfx_puddle_liq_cache_bsp != (const void *)cl.bsp) {
        memset(avfx_puddle_liq_cache, 0, sizeof(avfx_puddle_liq_cache));
        avfx_puddle_liq_cache_bsp = (const void *)cl.bsp;
        avfx_puddle_liq_cache_clock = 0;
    }

    uint64_t hash = V_AvfxPuddleLiquidHash(ov);
    avfx_puddle_liq_cache_entry_t *set =
        avfx_puddle_liq_cache[hash & (AVFX_PUDDLE_LIQ_CACHE_SETS - 1)];
    avfx_puddle_liq_cache_entry_t *slot = NULL;
    avfx_puddle_liq_cache_entry_t *lru = &set[0];
    for (int way = 0; way < AVFX_PUDDLE_LIQ_CACHE_WAYS; way++) {
        avfx_puddle_liq_cache_entry_t *cur = &set[way];
        if (cur->used &&
            V_AvfxPuddleLiquidGeometryEqual(&cur->geometry, ov)) {
            cur->last_use = ++avfx_puddle_liq_cache_clock;
            return cur->blocked;
        }
        if (!cur->used && !slot)
            slot = cur;
        if (cur->last_use < lru->last_use)
            lru = cur;
    }
    if (!slot)
        slot = lru;

    bool blocked = V_AvfxPuddleTouchesLiquidRaw(ov);
    slot->geometry = *ov;
    slot->last_use = ++avfx_puddle_liq_cache_clock;
    slot->used = true;
    slot->blocked = blocked;
    return blocked;
}

/* Q2PRO-X 1.5 — cached puddle -> solid BSP face resolution for tessellated-relief
 * conformance.  Like the sky-floor verdict cache above, this is keyed by contact
 * cell, so the topology resolve count is bounded by DISTINCT contact cells, not
 * the overlay pool (thousands of rain rings on the same wet patch resolve once).
 * Invalidated whenever the topology generation advances (map change / rebuild),
 * so a stale face can never survive.  Negative results are cached too. */
#define AVFX_PUDDLE_FACE_CACHE_SETS 4096   /* power of two */
#define AVFX_PUDDLE_FACE_CACHE_WAYS 4
typedef struct {
    int32_t  kx, ky, kz, kn;
    bool     used;
    int32_t  face, group;
    uint32_t last_use;
} avfx_puddle_face_entry_t;
static avfx_puddle_face_entry_t
    avfx_puddle_face_cache[AVFX_PUDDLE_FACE_CACHE_SETS][AVFX_PUDDLE_FACE_CACHE_WAYS];
static uint32_t avfx_puddle_face_cache_gen;
static uint32_t avfx_puddle_face_cache_clock;

bool V_AvfxResolveSolidFace(const vec3_t origin, const vec3_t normal,
                            int *out_face, int *out_group,
                            uint32_t *out_gen)
{
    *out_face = -1;
    *out_group = -1;
    *out_gen = 0;

    const q2px_surface_topology_t *topo =
        Q2PX_SurfaceTopology_Ensure(cl.bsp, "avfx puddle conform");
    if (!topo || topo->num_faces <= 0)
        return false;

    uint32_t gen = topo->generation;
    if (avfx_puddle_face_cache_gen != gen) {
        memset(avfx_puddle_face_cache, 0, sizeof(avfx_puddle_face_cache));
        avfx_puddle_face_cache_gen = gen;
        avfx_puddle_face_cache_clock = 0;
    }

    vec3_t sn;
    VectorCopy(normal, sn);
    if (VectorNormalize(sn) < 0.25f)
        VectorSet(sn, 0.0f, 0.0f, 1.0f);

    int32_t kx = (int32_t)floorf(origin[0] / 8.0f);
    int32_t ky = (int32_t)floorf(origin[1] / 8.0f);
    int32_t kz = (int32_t)floorf(origin[2] / 8.0f);
    int32_t kn = (int32_t)floorf((sn[2] + 1.0f) * 8.0f);
    uint32_t h = (uint32_t)(kx * 73856093) ^ (uint32_t)(ky * 19349663)
               ^ (uint32_t)(kz * 83492791) ^ (uint32_t)(kn * 2654435761u);

    avfx_puddle_face_entry_t *set =
        avfx_puddle_face_cache[h & (AVFX_PUDDLE_FACE_CACHE_SETS - 1)];
    avfx_puddle_face_entry_t *lru = &set[0];
    for (int w = 0; w < AVFX_PUDDLE_FACE_CACHE_WAYS; w++) {
        avfx_puddle_face_entry_t *e = &set[w];
        if (e->used && e->kx == kx && e->ky == ky && e->kz == kz && e->kn == kn) {
            e->last_use = ++avfx_puddle_face_cache_clock;
            if (e->face < 0)
                return false;
            *out_face = e->face;
            *out_group = e->group;
            *out_gen = gen;
            return true;
        }
        if (e->last_use < lru->last_use)
            lru = e;
    }

    int face = -1, group = -1;
    bool ok = Q2PX_SurfaceTopology_ResolveContainingFace(topo, origin, sn,
                                                         &face, &group);
    lru->used = true;
    lru->kx = kx; lru->ky = ky; lru->kz = kz; lru->kn = kn;
    lru->face = ok ? face : -1;
    lru->group = ok ? group : -1;
    lru->last_use = ++avfx_puddle_face_cache_clock;
    if (!ok)
        return false;
    *out_face = face;
    *out_group = group;
    *out_gen = gen;
    return true;
}

void V_AddAvfxOverlay(const r_avfx_overlay_t *ov)
{
    r_avfx_overlay_t out;

    if (r_num_avfx_overlays >= MAX_AVFX_OVERLAYS) {
        r_avfx_overlay_overflow++;
        return;
    }

    out = *ov;
    /* The chokepoint owns the solid-relief source reference; producers need not
     * set it.  Default to "unresolved" (planar) until resolved below. */
    out.solid_face = -1;
    out.solid_group = -1;
    out.solid_gen = 0;

    /* No-contact lethal trigger void (Codex TZ 2026-06-26): this is the
     * single chokepoint every AVFX surface overlay passes through (puddle
     * wet sheen, snow caps, runoff, rings, splashes — from any emitter).
     * Drop overlays anchored inside a lethal kill volume so the death pit
     * shows no AVFX contact visual at all.  High sky/cloud overlays are
     * unaffected: the predicate only matches at the kill-floor level and
     * below. */
    if (cl.bsp && CL_AVFX_PointInNoContactVolume(out.origin)) {
        cl_avfx_nc_rej_overlay++;
        return;
    }

    /* Dead-zone SKY-floor reject (PO 2026-07-10, cor_ffa_d "puddles/runoff in the
     * dead zone").  The out-of-bounds "sky sea" floor between the scattered kill
     * columns is a SOLID brush textured with SURF_SKY.  It sits at the kill-floor
     * level but in the X-Y GAPS ("проплешины") that no trigger_hurt covers, and
     * ABOVE the global dead-floor cutoff — so NEITHER no-contact test catches it
     * (condump: floor_below sky=1, in_no_contact=0).  A SURF_SKY brush is never a
     * real receiver, so drop any surface overlay resting on one.  This is map-aware
     * (keys on the sky material, not a height threshold), so valid floors at any
     * height on any map are unaffected; high sky/cloud overlays never rest on a
     * solid brush so the short trace leaves them alone. */
    /* The verdict traces along the overlay's OWN normal, so it hits the surface the
     * overlay rests on — floor puddle OR wall runoff.  SURF_SKY there = the void
     * skybox brush (never a real receiver); nothing legitimate rests on it.  Cached
     * by contact cell so the trace count does not scale with the overlay pool. */
    if (V_AvfxOverlayOnSkyFloor(out.origin, out.normal)) {
        cl_avfx_nc_rej_sky++;
        return;
    }

    /* Render LOD (PO 2026-06-28): cull RING overlays beyond the LOD distance.
     * Rain rings accumulate over the whole wet area (1500+ active) and render as
     * alpha fill every frame regardless of distance — at aggressive LOD that was
     * the dominant remaining cost.  The rain-ring SPAWN is already LOD-thinned
     * (avfx.c), so this mainly catches the step / runoff rings that bypass that
     * gate.  Puddle/snow SURFACE overlays are intentionally exempt so far floors
     * stay visible (their SSR already early-outs at distance); cloud illumination
     * is exempt too.  No-op when LOD is off (factor 1.0). */
    if (cl.bsp && out.kind == AVFX_OVERLAY_RING
     && CL_AVFX_GetReflectLodFactor(out.origin) <= 0.001f)
        return;

    if (out.kind == AVFX_OVERLAY_PUDDLE && cl.bsp
     && V_AvfxPuddleTouchesLiquid(&out))
        return;

    /* Q2PRO-X 1.5 — pin the solid source face for WGL tessellated-relief
     * conformance.  Puddle bodies AND rings both anchor to a solid receiver, so
     * both get the ref (rings are contacts ON the puddle, not on liquid water —
     * WATER_CONFORM overlays are excluded, they follow animated liquid instead).
     * Gated on the desktop tessellation CAPABILITY (never true on EGL/GLES) so
     * EGL / tess-off / architecture-off do ZERO resolution work; the renderer's
     * per-vertex conform independently no-ops if tessellation is not effective
     * this frame, so a resolved ref is always safe. */
    if (cl.bsp
     && (out.kind == AVFX_OVERLAY_PUDDLE || out.kind == AVFX_OVERLAY_RING
         || out.kind == AVFX_OVERLAY_BLOOD)
     && !(out.flags & R_AVFX_OVERLAY_WATER_CONFORM)
     && Q2PX_BspTess_CapabilityAvailable()
     && Q2PX_BspTess_ArchitectureEnabled()) {
        int face = -1, group = -1;
        uint32_t gen = 0;
        if (V_AvfxResolveSolidFace(out.origin, out.normal,
                                   &face, &group, &gen) && face >= 0) {
            out.solid_face = face;
            out.solid_group = group;
            out.solid_gen = gen;
            out.flags |= R_AVFX_OVERLAY_SOLID_CONFORM;
        }
    }

    /* Q2PRO-X 1.4 SP Geo Deform P2G-A S2b — AVFX remains in
     * original BSP space for traces/accumulation, but final overlay
     * anchors and local basis must follow the render-deformed world
     * or puddles look clipped/stuck on the old plane.
     *
     * PO 2026-05-22 — water surface rings (`AVFX_OVERLAY_RING`)
     * must NOT be deform-adjusted: P2G-A S2 «bounded liquid
     * safety» explicitly excludes liquid brushes from the
     * deformation, so the rendered water plane stays at undeformed
     * Z while the AVFX offset field at the ring's xy is non-zero.
     * Adjusting the ring origin by that offset moves the ring off
     * the water plane (typically above it), and when the swimmer
     * looks up from underwater the rendered water surface occludes
     * the lifted ring.  Side-by-side condump verified that
     * `deathmatch 0` + active deform = 96 rings submitted, none
     * visually visible underwater; `deathmatch 1` = same 96 rings
     * + deform inactive = rings visually visible.  Same code path,
     * different geo-deform state.  Rings are on the liquid plane
     * which P2G-A keeps un-deformed, so skip the adjustment for
     * this overlay kind. */
    /* P1i-G1 2026-05-22 (Codex Q2/Q8 watch item) — AVFX_OVERLAY_RING
     * and AVFX_OVERLAY_CLOUD_ILLUM are NOT anchored to deformed BSP
     * surfaces, so the SP geo-deform adjustment must skip them.
     * Rings live on the liquid plane (P2G-A keeps liquids
     * un-deformed); cloud illumination blobs live at the sky cap
     * above all geometry. */
    if (out.kind != AVFX_OVERLAY_RING
     && out.kind != AVFX_OVERLAY_CLOUD_ILLUM)
        V_AdjustAvfxOverlayForGeoDeform(&out);

    r_avfx_overlays[r_num_avfx_overlays++] = out;
}

/*
=====================
V_AddAvfxFlake  (Q2PRO-X AVFX Phase 3h)

Submit a single 3D snow flake to the world-oriented batch.  Pool is
independent of entity_t / particle_t.  Refresh consumes via
GL_DrawAvfxFlakes() inside R_RenderFrame.  Overflow silently drops
the flake and increments a counter for diagnostics.
=====================
*/
void V_AddAvfxFlake(const r_avfx_flake_t *fl)
{
    if (r_num_avfx_flakes >= MAX_AVFX_FLAKES) {
        r_avfx_flake_overflow++;
        return;
    }
    r_avfx_flakes[r_num_avfx_flakes++] = *fl;
}

/*
=====================
V_AddAvfxFoamAnim  (Q2PRO-X AVFX Perf I8a-2 2026-05-14)

Submit one GPU-animated foam bubble record (rain-water contact
splash cluster, when `cl_avfx_rain_gpu_debris 1` AND foam-shader
caps are OK).  Pool independent of entity_t / particle_t — the
record carries enough state (home, age, phase, omega, radius,
drift, scale, alpha_peak, rgb, seed, lifetime_inv) for the
foam-anim shader to reproduce the accepted CPU kinematics
visually.  Refresh consumes via `GL_DrawAvfxFoamAnim` inside
R_RenderFrame.  Overflow silently drops the bubble and bumps a
counter for diagnostics.
=====================
*/
void V_AddAvfxFoamAnim(const r_avfx_foam_anim_t *fa)
{
    if (r_num_avfx_foam_anims >= MAX_AVFX_FOAM_ANIMS) {
        r_avfx_foam_anim_overflow++;
        return;
    }
    r_avfx_foam_anims[r_num_avfx_foam_anims++] = *fa;
}

/*
=====================
V_AddAvfxDustEmitter  (Q2PRO-X AVFX Perf I8b 2026-05-14)

Submit one GPU-animated puddle-dust emitter record.  The dust-anim
shader expands each emitter into a 24-speck static mesh on the
GPU, so a single submit covers what the legacy CPU
`avfx_dust_kin_worker` + V_AddParticle/V_AddAvfxFlake merge chain
produced through ~10K particle records per frame.  Pool independent
of entity_t / particle_t.  Refresh consumes via
`GL_DrawAvfxDustAnim` inside R_RenderFrame.  Overflow silently
drops the emitter and bumps a counter for diagnostics.
=====================
*/
void V_AddAvfxDustEmitter(const r_avfx_dust_emitter_t *de)
{
    if (r_num_avfx_dust_emitters >= MAX_AVFX_DUST_EMITTERS) {
        r_avfx_dust_emitter_overflow++;
        return;
    }
    r_avfx_dust_emitters[r_num_avfx_dust_emitters++] = *de;
}

/*
=====================
V_AddAvfxRunoff  (Q2PRO-X AVFX Phase 3h v3 step 4)

Submit one runoff stream record (alpha quad from puddle perimeter
to the lower surface where the runoff lands).  Pool independent of
entity_t / particle_t.  Refresh consumes via
GL_DrawAvfxRunoffStreams() inside R_RenderFrame.  Overflow silently
drops the stream and increments a counter for diagnostics.
=====================
*/
void V_AddAvfxRunoff(const r_avfx_runoff_t *ru)
{
    if (r_num_avfx_runoffs >= MAX_AVFX_RUNOFFS) {
        r_avfx_runoff_overflow++;
        return;
    }
    r_avfx_runoffs[r_num_avfx_runoffs++] = *ru;
}

/*
=====================
V_AddAvfxFlowSheet  (Q2PRO-X AVFX 2026-05-04 Surface Flow Path)

Submit one Surface Flow Path segment record (SURFACE wet ribbon or
FALL waterfall).  Pool independent of entity_t / particle_t.  Refresh
consumes via GL_DrawAvfxFlowSheets inside R_RenderFrame.  Each entry
renders as a FIXED-GEOMETRY quad (NOT camera-facing), eliminating the
"stalactites that rotate around their axis" billboard artifact PO
flagged in Bugs/22.
=====================
*/
void V_AddAvfxFlowSheet(const r_avfx_flow_sheet_t *sh)
{
    if (r_num_avfx_flow_sheets >= MAX_AVFX_FLOW_SHEETS) {
        r_avfx_flow_sheet_overflow++;
        return;
    }
    r_avfx_flow_sheets[r_num_avfx_flow_sheets++] = *sh;
}

/*
=====================
V_AddAvfxSnowPatch  (Q2PRO-X AVFX Phase 3A 2026-05-06)

Submit one connected snow-mesh patch descriptor (8×8 cell block of
the SNOWCAP surface field rendered as a single triangulated
heightfield).  Built per frame by AVFX_Field_EmitSnowMeshes
workers; refresh consumes via GL_DrawAvfxSnowPatches in
R_RenderFrame.  Pool independent of entity_t / particle_t.
=====================
*/
void V_AddAvfxSnowPatch(const r_avfx_snow_patch_t *patch)
{
    if (r_num_avfx_snow_patches >= MAX_AVFX_SNOW_PATCHES) {
        r_avfx_snow_patch_overflow++;
        return;
    }
    r_avfx_snow_patches[r_num_avfx_snow_patches++] = *patch;
}

/*
=====================
V_Avfx*Capacity  (TZ 2026-07-30 — Performance & Budget HUD)

The per-frame AVFX queues above are hard-capped arrays, so their depth is a
REAL occupancy with a REAL named capacity.  The counters are already extern in
client.h; these three return the matching bounds so the HUD never has to
duplicate a `MAX_AVFX_*` value that could later drift away from the array it
claims to describe.
=====================
*/
int V_AvfxOverlayCapacity(void)    { return MAX_AVFX_OVERLAYS; }
int V_AvfxFlakeCapacity(void)      { return MAX_AVFX_FLAKES; }
int V_AvfxSnowPatchCapacity(void)  { return MAX_AVFX_SNOW_PATCHES; }

/*
=====================
V_AddParticle

=====================
*/
void V_AddParticle(const particle_t *p)
{
    if (r_numparticles >= MAX_PARTICLES)
        return;
    r_particles[r_numparticles++] = *p;
    /* Direct AVFX/UI producers are outside the deduplicated weapon-effect
     * pool.  Clear the semantic bit at this boundary even if a legacy stack
     * producer did not zero a newly extended particle_t. */
    r_particles[r_numparticles - 1].q2px_projectile_reflect = false;
}

/*
=====================
V_AddLight

=====================
*/
void V_AddLight(const vec3_t org, float intensity, float r, float g, float b)
{
    dlight_t    *dl;

    if (cl_esports_mode == ESPORTS_MAXIMUM || r_numdlights >= MAX_DLIGHTS)
        return;
    dl = &r_dlights[r_numdlights++];
    VectorCopy(org, dl->origin);
    dl->intensity = intensity;
    dl->color[0] = r;
    dl->color[1] = g;
    dl->color[2] = b;
}

/*
=====================
V_LightSlotsAvailable

Q2PRO-X 1.4 TZ #2 (E1 corrective) 2026-05-27 — returns the number of free
slots in r_dlights[] for the current frame.  Used by `CL_EmissiveLights_*`
to bound static-emissive emission strictly to leftover gameplay slots so
projectile / muzzle / explosion / spark dlights never get starved.
=====================
*/
int V_LightSlotsAvailable(void)
{
    int avail = MAX_DLIGHTS - r_numdlights;
    return avail > 0 ? avail : 0;
}

/*
=====================
V_AddLightStyle

=====================
*/
void V_AddLightStyle(int style, float value)
{
    lightstyle_t    *ls;

    Q_assert(style >= 0 && style < MAX_LIGHTSTYLES);
    ls = &r_lightstyles[style];
    ls->white = value;
}

#if USE_DEBUG

/*
================
V_TestParticles

If cl_testparticles is set, create 4096 particles in the view
================
*/
static void V_TestParticles(void)
{
    particle_t  *p;
    int         i, j;
    float       d, r, u;

    r_numparticles = MAX_PARTICLES;
    for (i = 0; i < r_numparticles; i++) {
        d = i * 0.25f;
        r = 4 * ((i & 7) - 3.5f);
        u = 4 * (((i >> 3) & 7) - 3.5f);
        p = &r_particles[i];

        for (j = 0; j < 3; j++)
            p->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * d +
                           cl.v_right[j] * r + cl.v_up[j] * u;

        p->color = 8;
        p->alpha = 1;
    }
}

/*
================
V_TestEntities

If cl_testentities is set, create 32 player models
================
*/
static void V_TestEntities(void)
{
    int         i, j;
    float       f, r;
    entity_t    *ent;

    r_numentities = 32;
    memset(r_entities, 0, sizeof(r_entities));

    for (i = 0; i < r_numentities; i++) {
        ent = &r_entities[i];

        r = 64 * ((i % 4) - 1.5f);
        f = 64 * (i / 4) + 128;

        for (j = 0; j < 3; j++)
            ent->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * f +
                             cl.v_right[j] * r;

        ent->model = cl.baseclientinfo.model;
        ent->skin = cl.baseclientinfo.skin;
    }
}

/*
================
V_TestLights

If cl_testlights is set, create 32 lights models
================
*/
static void V_TestLights(void)
{
    int         i, j;
    float       f, r;
    dlight_t    *dl;

    if (cl_testlights->integer != 1) {
        dl = &r_dlights[0];
        r_numdlights = 1;

        VectorMA(cl.refdef.vieworg, 256, cl.v_forward, dl->origin);
        if (cl_testlights->integer == -1)
            VectorSet(dl->color, -1, -1, -1);
        else
            VectorSet(dl->color, 1, 1, 1);
        dl->intensity = 256;
        return;
    }

    r_numdlights = MAX_DLIGHTS;
    memset(r_dlights, 0, sizeof(r_dlights));

    for (i = 0; i < r_numdlights; i++) {
        dl = &r_dlights[i];

        r = 64 * ((i % 4) - 1.5f);
        f = 64 * (i / 4) + 128;

        for (j = 0; j < 3; j++)
            dl->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * f +
                            cl.v_right[j] * r;
        dl->color[0] = ((i % 6) + 1) & 1;
        dl->color[1] = (((i % 6) + 1) & 2) >> 1;
        dl->color[2] = (((i % 6) + 1) & 4) >> 2;
        dl->intensity = 200;
    }
}

#endif

//===================================================================

void CL_UpdateBlendSetting(void)
{
    if (cls.netchan.protocol < PROTOCOL_VERSION_R1Q2) {
        return;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOBLEND);
    MSG_WriteShort(!cl_add_blend->integer);
    MSG_FlushTo(&cls.netchan.message);
}

//============================================================================

// gun frame debugging functions
static void V_Gun_Next_f(void)
{
    gun_frame++;
    Com_Printf("frame %i\n", gun_frame);
}

static void V_Gun_Prev_f(void)
{
    gun_frame--;
    if (gun_frame < 0)
        gun_frame = 0;
    Com_Printf("frame %i\n", gun_frame);
}

static void V_Gun_Model_f(void)
{
    char    name[MAX_QPATH];

    if (Cmd_Argc() != 2) {
        gun_model = 0;
        return;
    }
    Q_concat(name, sizeof(name), "models/", Cmd_Argv(1), "/tris.md2");
    gun_model = R_RegisterModel(name);
}

//============================================================================

// renderer will iterate the list backwards, so sorting order must be reversed
static int entitycmpfnc(const void *_a, const void *_b)
{
    const entity_t *a = (const entity_t *)_a;
    const entity_t *b = (const entity_t *)_b;

    bool a_trans = a->flags & RF_TRANSLUCENT;
    bool b_trans = b->flags & RF_TRANSLUCENT;
    if (a_trans != b_trans)
        return b_trans - a_trans;
    if (a_trans) {
        float dist_a = DistanceSquared(a->origin, cl.refdef.vieworg);
        float dist_b = DistanceSquared(b->origin, cl.refdef.vieworg);
        if (dist_a > dist_b)
            return 1;
        if (dist_a < dist_b)
            return -1;
    }

    bool a_shell = a->flags & RF_SHELL_MASK;
    bool b_shell = b->flags & RF_SHELL_MASK;
    if (a_shell != b_shell)
        return b_shell - a_shell;

    // all other models are sorted by model then skin
    if (a->model > b->model)
        return -1;
    if (a->model < b->model)
        return 1;

    if (a->skin > b->skin)
        return -1;
    if (a->skin < b->skin)
        return 1;

    return 0;
}

static void V_SetLightLevel(void)
{
    vec3_t shadelight;

    // save off light value for server to look at (BIG HACK!)
    R_LightPoint(cl.refdef.vieworg, shadelight);

    // pick the greatest component, which should be the same
    // as the mono value returned by software
    if (shadelight[0] > shadelight[1]) {
        if (shadelight[0] > shadelight[2]) {
            cl.lightlevel = 150.0f * shadelight[0];
        } else {
            cl.lightlevel = 150.0f * shadelight[2];
        }
    } else {
        if (shadelight[1] > shadelight[2]) {
            cl.lightlevel = 150.0f * shadelight[1];
        } else {
            cl.lightlevel = 150.0f * shadelight[2];
        }
    }
}

/*
====================
CL_SanitizeFov

Q2PRO-X 2026-05-01 — recoverable fallback for bad FOV values that
used to fatally drop the client at connect / map-change boundaries
(`bad fov: 0.000000` from `V_CalcFov`).  Root cause: transient
`ps.fov == 0` on the first valid frame after delta-base reset;
`lerp_client_fov` could pass that 0 (or NaN/inf from corrupted
state) into `V_CalcFov`, which used to call `Com_Error(ERR_DROP)`
and disconnect the user.

Returns a value guaranteed safe for `tanf(fov_x * pi / 360)`:
strictly within `(0.75, 179)`.  Fallback ladder:
  1. caller's `prefer` value if valid (used to keep continuity
     across endpoint sanitisation in `lerp_client_fov`);
  2. user's `info_fov` cvar if valid (typical case = 90);
  3. literal 90.

Logs corrected values rate-limited (one per second) at the call
site for diagnostic purposes; silent under normal operation. */
static bool fov_is_valid(float v)
{
    /* `< 0.75 || > 179` matches the historical V_CalcFov fatal
     * range; isnan/isinf guard against protocol corruption that
     * could feed NaN into the tan/atan math. */
    if (isnan(v) || isinf(v))
        return false;
    return v > 0.75f && v < 179.0f;
}

float CL_SanitizeFov(float fov, float prefer)
{
    if (fov_is_valid(fov))
        return fov;
    if (fov_is_valid(prefer))
        return prefer;
    if (info_fov && fov_is_valid((float)info_fov->value))
        return (float)info_fov->value;
    return 90.0f;
}

/* Diagnostic — rate-limited log of the first corrected FOV per
 * connect / map-change window.  `where` identifies the call site
 * (e.g. "CL_CalcViewValues") so the line is actionable for repro
 * if one path keeps emitting bad values. */
void CL_FovCorrectedLog(const char *where, float bad, float good)
{
    static int last_log_ms = -10000;
    int now = cls.realtime;
    if (now - last_log_ms < 1000)
        return;
    last_log_ms = now;
    Com_DPrintf("CL: corrected bad fov %f at %s to %f\n", bad, where, good);
}

/*
====================
V_CalcFov
====================
*/
float V_CalcFov(float fov_x, float width, float height)
{
    float    a;
    float    x;

    /* Q2PRO-X 2026-05-01 — was Com_Error(ERR_DROP, ...).  Now a
     * recoverable sanitize: fall back to user's fov cvar / 90
     * when an upstream caller hands us a bad value (transient
     * ps.fov == 0 at connect, NaN from corrupted delta).
     * Callers that want to detect "I had to recover" can check
     * the return value vs. their input; main paths just keep
     * rendering with a safe FOV instead of disconnecting. */
    if (!fov_is_valid(fov_x)) {
        float fallback = CL_SanitizeFov(fov_x, 0.0f);
        CL_FovCorrectedLog("V_CalcFov", fov_x, fallback);
        fov_x = fallback;
    }

    x = width / tanf(fov_x * (M_PIf / 360));

    a = atanf(height / x);
    a = a * (360 / M_PIf);

    return a;
}


/*
==================
V_RenderView

==================
*/
void V_RenderView(void)
{
    // an invalid frame will just use the exact previous refdef
    // we can't use the old frame if the video mode has changed, though...
    if (cl.frame.valid) {
        V_ClearScene();

        // build a refresh entity list and calc cl.sim*
        // this also calls CL_CalcViewValues which loads
        // v_forward, etc.
        CL_AddEntities();

#if USE_DEBUG
        if (cl_testparticles->integer)
            V_TestParticles();
        if (cl_testentities->integer)
            V_TestEntities();
        if (cl_testlights->integer)
            V_TestLights();
        if (cl_testblend->integer & 1)
            Vector4Set(cl.refdef.screen_blend, 1, 0.5f, 0.25f, 0.5f);
        if (cl_testblend->integer & 2)
            Vector4Set(cl.refdef.damage_blend, 0.25f, 0.5f, 0.7f, 0.5f);
#endif

        VI_AddHighlightFixture();

        // never let it sit exactly on a node line, because a water plane can
        // disappear when viewed with the eye exactly on it.
        // the server protocol only specifies to 1/8 pixel, so add 1/16 in each axis
        cl.refdef.vieworg[0] += 1.0f / 16;
        cl.refdef.vieworg[1] += 1.0f / 16;
        cl.refdef.vieworg[2] += 1.0f / 16;

        // Q2PRO-X: scr_vrect is content-local (origin = content rect top-left).
        // cl.refdef.x/y stay content-local; GL_Setup3D adds the presentation
        // offset for the GL viewport so 3D rendering lands inside the content
        // area, while 2D postprocess passes (which run after GL_Setup2D and
        // therefore in the content-local 2D ortho) keep using glr.fd.x/y as is.
        cl.refdef.x = scr_vrect.x;
        cl.refdef.y = scr_vrect.y;
        cl.refdef.width = scr_vrect.width;
        cl.refdef.height = scr_vrect.height;

        // adjust for non-4/3 screens
        if (cl_adjustfov->integer) {
            cl.refdef.fov_y = cl.fov_y;
            cl.refdef.fov_x = V_CalcFov(cl.refdef.fov_y, cl.refdef.height, cl.refdef.width);
        } else {
            cl.refdef.fov_x = cl.fov_x;
            cl.refdef.fov_y = V_CalcFov(cl.refdef.fov_x, cl.refdef.width, cl.refdef.height);
        }

        /* Q2PRO-X hold-to-zoom — render-local overlay on top of the
         * resolved base FOV. Never touches cl.fov_x / cl.fov_y / the
         * `fov` cvar / userinfo, so demos, mods, and server-driven
         * FOV paths behave as-is while zoom is idle. When the shared
         * transition state reports progress, scale fov_x to the
         * blended value and re-derive fov_y from it through the
         * same aspect-correcting `V_CalcFov` the renderer uses, so
         * the X/Y FOV pair stays consistent under both `cl_adjustfov`
         * branches. Returns base unchanged when zoom is idle. */
        float zoomed_fov_x = CL_ZoomEffectiveFovX(cl.refdef.fov_x);
        if (zoomed_fov_x != cl.refdef.fov_x) {
            cl.refdef.fov_x = zoomed_fov_x;
            cl.refdef.fov_y = V_CalcFov(cl.refdef.fov_x,
                                        cl.refdef.width, cl.refdef.height);
        }

        cl.refdef.frametime = cls.frametime;
        cl.refdef.time = cl.time * 0.001f;

        if (cl.frame.areabytes) {
            cl.refdef.areabits = cl.frame.areabits;
        } else {
            cl.refdef.areabits = NULL;
        }

        if (!cl_add_entities->integer)
            r_numentities = 0;
        if (!cl_add_particles->integer)
            r_numparticles = 0;
        if (!cl_add_lights->integer)
            r_numdlights = 0;
        if (!cl_add_blend->integer) {
            Vector4Clear(cl.refdef.screen_blend);
            Vector4Clear(cl.refdef.damage_blend);
        }
        if (cl.custom_fog.density) {
            cl.refdef.fog = cl.custom_fog;
            cl.refdef.heightfog = (player_heightfog_t){ 0 };
        }

        cl.refdef.num_entities = r_numentities;
        cl.refdef.entities = r_entities;
        cl.refdef.num_particles = r_numparticles;
        cl.refdef.particles = r_particles;
        Trail_Render(&cl.refdef,cl_add_entities->integer,cl_add_particles->integer);
        cl.refdef.num_dlights = r_numdlights;
        cl.refdef.dlights = r_dlights;
        cl.refdef.lightstyles = r_lightstyles;
        cl.refdef.rdflags = cl.frame.ps.rdflags;
        cl.refdef.extended = cl.csr.extended;

        /* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.  Hand the
         * client-owned overlay queue to refresh.  Phase 2 drains
         * each entry through legacy per-overlay drawing for visual
         * parity validation; Phase 3 will replace the drain with
         * bucketed glDrawElementsInstanced.  Queue is empty (zero
         * cost) when cl_vis_overlay_batch is disabled. */
        cl.refdef.num_vis_overlays = r_num_vis_overlays;
        cl.refdef.vis_overlays = r_vis_overlays;
        cl.refdef.num_item_poses = IJ_FrameCandidates();

        /* Q2PRO-X AVFX Phase 3a — flat surface overlay queue.
         * Hand the client-owned avfx overlay pool to refresh.
         * Empty-zero-cost when avfx is off or in legacy fallback. */
        cl.refdef.num_avfx_overlays = r_num_avfx_overlays;
        cl.refdef.avfx_overlays = r_avfx_overlays;

        /* Q2PRO-X AVFX Phase 3h — 3D flake batch.  Empty-zero-cost
         * when cl_avfx_snow_flakes_3d is off (default). */
        cl.refdef.num_avfx_flakes = r_num_avfx_flakes;
        cl.refdef.avfx_flakes = r_avfx_flakes;
        /* Phase 3h v2 — propagate the crossed-quads flag set by avfx.c
         * from `cl_avfx_snow_flakes_3d_crossed` to the renderer. */
        cl.refdef.avfx_flakes_crossed = r_avfx_flakes_crossed;
        /* Phase 3h v3 step 4 — runoff stream queue. */
        cl.refdef.num_avfx_runoffs = r_num_avfx_runoffs;
        cl.refdef.avfx_runoffs = r_avfx_runoffs;

        /* AVFX 2026-05-04 — Surface Flow Path queue. */
        cl.refdef.num_avfx_flow_sheets = r_num_avfx_flow_sheets;
        cl.refdef.avfx_flow_sheets = r_avfx_flow_sheets;

        /* AVFX Phase 3A 2026-05-06 — connected snow-mesh patch queue. */
        cl.refdef.num_avfx_snow_patches = r_num_avfx_snow_patches;
        cl.refdef.avfx_snow_patches = r_avfx_snow_patches;

        /* AVFX Perf I8a-2 2026-05-14 — GPU-animated foam queue.
         * Empty-zero-cost when `cl_avfx_rain_gpu_debris 0`. */
        cl.refdef.num_avfx_foam_anims = r_num_avfx_foam_anims;
        cl.refdef.avfx_foam_anims = r_avfx_foam_anims;

        /* AVFX Perf I8b 2026-05-14 — GPU-animated dust emitters.
         * Empty-zero-cost when `cl_avfx_rain_gpu_debris 0`. */
        cl.refdef.num_avfx_dust_emitters = r_num_avfx_dust_emitters;
        cl.refdef.avfx_dust_emitters = r_avfx_dust_emitters;

        /* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — hand the module-
         * owned packed grass instance buffer to refresh.  Empty-zero-cost
         * when the effective Surface Objects gate is off. */
        cl.refdef.num_avfx_grass = r_num_avfx_grass;
        cl.refdef.avfx_grass = (r_avfx_grass_t *)r_avfx_grass_ptr;

        // sort entities for better cache locality
        qsort(cl.refdef.entities, cl.refdef.num_entities, sizeof(cl.refdef.entities[0]), entitycmpfnc);
    }

    R_RenderFrame(&cl.refdef);
#if USE_DEBUG
    if (cl_stats->integer)
        Com_Printf("ent:%i  lt:%i  part:%i\n", r_numentities, r_numdlights, r_numparticles);
#endif

    V_SetLightLevel();
}


/*
=============
V_Viewpos_f
=============
*/
bool CL_ScreenshotCoordinates(char *out, size_t size)
{
    if (cls.state != ca_active || !cl.frame.valid || !cl.refdef.width || !cl.refdef.height)
        return false;
    return Q_snprintf(out, size, "_%s %.f", vtos(cl.refdef.vieworg), cl.refdef.viewangles[YAW]) < size;
}

static void V_Viewpos_f(void)
{
    Com_Printf("%s : %.f\n", vtos(cl.refdef.vieworg), cl.refdef.viewangles[YAW]);
}

/*
=============
V_Fog_f
=============
*/
static void dump_fog(const player_fog_t *fog)
{
    Com_Printf("(%.3f %.3f %.3f) %f %f\n",
               fog->color[0], fog->color[1], fog->color[2],
               fog->density, fog->sky_factor);
}

static void dump_heightfog(const player_heightfog_t *fog)
{
    Com_Printf("Start  : (%.3f %.3f %.3f) %.f\n",
               fog->start.color[0], fog->start.color[1], fog->start.color[2], fog->start.dist);
    Com_Printf("End    : (%.3f %.3f %.3f) %.f\n",
               fog->end.color[0], fog->end.color[1], fog->end.color[2], fog->end.dist);
    Com_Printf("Density: %f\n", fog->density);
    Com_Printf("Falloff: %f\n", fog->falloff);
}

static void V_Fog_f(void)
{
    int argc = Cmd_Argc();
    float args[5];

    if (argc == 1) {
        if (cl.custom_fog.density || cl.custom_fog.sky_factor) {
            Com_Printf("User set global fog:\n");
            dump_fog(&cl.custom_fog);
            return;
        }
        if (cl.frame.ps.fog.density || cl.frame.ps.fog.sky_factor) {
            Com_Printf("Global fog:\n");
            dump_fog(&cl.frame.ps.fog);
        }
        if (cl.frame.ps.heightfog.density) {
            Com_Printf("Height fog:\n");
            dump_heightfog(&cl.frame.ps.heightfog);
        }
        if (!(cl.frame.ps.fog.density || cl.frame.ps.fog.sky_factor || cl.frame.ps.heightfog.density))
            Com_Printf("No fog.\n");
        return;
    }

    if (argc < 5) {
        Com_Printf("Usage: %s <r g b density> [sky_factor]\n", Cmd_Argv(0));
        return;
    }

    for (int i = 0; i < 5; i++)
        args[i] = Q_clipf(Q_atof(Cmd_Argv(i + 1)), 0, 1);

    cl.custom_fog.color[0]   = args[0];
    cl.custom_fog.color[1]   = args[1];
    cl.custom_fog.color[2]   = args[2];
    cl.custom_fog.density    = args[3];
    cl.custom_fog.sky_factor = args[4];

    cl.refdef.fog = cl.custom_fog;
    cl.refdef.heightfog = (player_heightfog_t){ 0 };
}

static const cmdreg_t v_cmds[] = {
    { "gun_next", V_Gun_Next_f },
    { "gun_prev", V_Gun_Prev_f },
    { "gun_model", V_Gun_Model_f },
    { "viewpos", V_Viewpos_f },
    { "fog", V_Fog_f },
    { NULL }
};

static void cl_add_blend_changed(cvar_t *self)
{
    CL_UpdateBlendSetting();
}

/*
=============
V_Init
=============
*/
void V_Init(void)
{
    Cmd_Register(v_cmds);

#if USE_DEBUG
    cl_testblend = Cvar_Get("cl_testblend", "0", 0);
    cl_testparticles = Cvar_Get("cl_testparticles", "0", 0);
    cl_testentities = Cvar_Get("cl_testentities", "0", 0);
    cl_testlights = Cvar_Get("cl_testlights", "0", CVAR_CHEAT);

    cl_stats = Cvar_Get("cl_stats", "0", 0);
#endif

    cl_add_lights = Cvar_Get("cl_lights", "1", 0);
    cl_add_particles = Cvar_Get("cl_particles", "1", 0);
    cl_add_entities = Cvar_Get("cl_entities", "1", 0);
    cl_add_blend = Cvar_Get("cl_blend", "1", 0);
    cl_add_blend->changed = cl_add_blend_changed;

    cl_adjustfov = Cvar_Get("cl_adjustfov", "1", 0);
}

void V_Shutdown(void)
{
    Cmd_Deregister(v_cmds);
}
