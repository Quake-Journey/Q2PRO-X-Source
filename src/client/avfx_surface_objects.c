/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_objects.c — Q2PRO-X 1.5 AVFX Surface Objects (grass).
 * See avfx_surface_objects.h.  Consumes the neutral Surface Inventory,
 * builds grass-eligible world-anchored cells, packs a per-frame instance
 * buffer for the refresh renderer, and owns bounded actor interaction.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_surface_inventory.h"
#include "avfx_surface_objects.h"
#include "avfx_surface_foliage.h"
#include "avfx_surface_materials.h"
#include "avfx_jobs.h"
#include "common/bsp.h"
#include "common/cmodel.h"
#include "system/system.h"

/* --------------------------------------------------------------------- */
/* Cvars */

#define SO_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

static cvar_t *cl_avfx_surface_objects;
static cvar_t *cl_avfx_surface_grass;
static cvar_t *cl_avfx_surface_grass_quality;
static cvar_t *cl_avfx_surface_grass_density;
static cvar_t *cl_avfx_surface_grass_distance;
static cvar_t *cl_avfx_surface_grass_lod;
static cvar_t *cl_avfx_surface_grass_max_instances;
static cvar_t *cl_avfx_surface_grass_cell_size;
static cvar_t *cl_avfx_surface_grass_slope_max;
static cvar_t *cl_avfx_surface_grass_outdoor_only;
static cvar_t *cl_avfx_surface_grass_height;
static cvar_t *cl_avfx_surface_grass_height_variation;
static cvar_t *cl_avfx_surface_grass_width;
static cvar_t *cl_avfx_surface_grass_antialiasing;
static cvar_t *cl_avfx_surface_grass_color_r;
static cvar_t *cl_avfx_surface_grass_color_g;
static cvar_t *cl_avfx_surface_grass_color_b;
static cvar_t *cl_avfx_surface_grass_color_variation;
static cvar_t *cl_avfx_surface_grass_lighting;
static cvar_t *cl_avfx_surface_grass_shadow_strength;
static cvar_t *cl_avfx_surface_grass_light_static_strength;
static cvar_t *cl_avfx_surface_grass_light_min_brightness;
static cvar_t *cl_avfx_surface_grass_light_local_lift;
static cvar_t *cl_avfx_surface_grass_light_celestial;
static cvar_t *cl_avfx_surface_grass_light_celestial_strength;
static cvar_t *cl_avfx_surface_grass_light_celestial_min_brightness;
static cvar_t *cl_avfx_surface_grass_light_celestial_night_tint;
static cvar_t *cl_avfx_surface_grass_light_flashlight;
static cvar_t *cl_avfx_surface_grass_light_flashlight_strength;
static cvar_t *cl_avfx_surface_grass_light_lightning;
static cvar_t *cl_avfx_surface_grass_light_lightning_strength;
static cvar_t *cl_avfx_surface_grass_light_dynamic;
static cvar_t *cl_avfx_surface_grass_light_dynamic_strength;
static cvar_t *cl_avfx_surface_grass_light_dynamic_color;
static cvar_t *cl_avfx_surface_grass_light_emissive;
static cvar_t *cl_avfx_surface_grass_light_emissive_strength;
static cvar_t *cl_avfx_surface_grass_light_emissive_color;
static cvar_t *cl_avfx_surface_grass_wind;
static cvar_t *cl_avfx_surface_grass_wind_angle;
static cvar_t *cl_avfx_surface_grass_wind_strength;
static cvar_t *cl_avfx_surface_grass_wind_speed;
static cvar_t *cl_avfx_surface_grass_wind_turbulence;
static cvar_t *cl_avfx_surface_grass_interaction;
static cvar_t *cl_avfx_surface_grass_interact_player;
static cvar_t *cl_avfx_surface_grass_interact_monsters;
static cvar_t *cl_avfx_surface_grass_interact_players;
static cvar_t *cl_avfx_surface_grass_interact_radius;
static cvar_t *cl_avfx_surface_grass_interact_strength;
static cvar_t *cl_avfx_surface_grass_interact_recovery;
static cvar_t *cl_avfx_surface_grass_interact_max;

/* --------------------------------------------------------------------- */
/* Quality profiles (TZ initial mapping — keep in sync with cvar_info and
 * the landed report if tuned). */

typedef struct {
    float dist_mul;
    float density_mul;
    int   mesh;         /* 0 single, 1 crossed, 2 3-blade, 3 4-blade */
    int   blade_cap;
    int   actors;
    int   bend_cells;
    int   traces;
    int   wind_detail;  /* 0 simple sway, 1 low turb, 2 full */
} so_quality_t;

static const so_quality_t k_quality[4] = {
    { 0.65f, 0.45f, 0,    8000,  4,  256, 16, 0 }, /* Performance */
    { 1.00f, 1.00f, 1,   48000,  8,  512, 32, 1 }, /* Balanced    */
    { 1.35f, 1.45f, 2,  250000, 16, 1024, 64, 2 }, /* High        */
    { 1.75f, 2.00f, 3, 8000000, 24, 2048, 96, 2 }, /* Ultra       */
};

/* --------------------------------------------------------------------- */
/* Effective (per-frame resolved) settings. */

typedef struct {
    int    quality;
    float  density;
    float  distance;
    int    lod;
    bool   shadow_wanted;
    int    max_blades;
    int    max_instances;
    int    cards_per_instance;
    float  cell_size;
    float  slope_cos;       /* cos(slope_max) via canonical helper */
    int    outdoor_only;
    float  height, height_var, width;
    vec3_t color;
    float  color_var;
    int    wind;
    float  wind_angle, wind_strength, wind_speed, wind_turb;
    int    interaction, interact_player, interact_monsters, interact_players;
    float  interact_radius, interact_strength, interact_recovery;
    int    interact_max;
    int    mesh, wind_detail, bend_cells, traces;
    bool   competitive;
} so_effective_t;

/* --------------------------------------------------------------------- */
/* Cells + pack state */

typedef struct {
    int      inv_face;         /* representative inventory face index */
    int      group;            /* inventory group id */
    int      cluster, area;
    vec3_t   center;           /* world cell center on the surface */
    vec3_t   normal;
    vec3_t   axis_u, axis_v;
    vec3_t   light_rgb;        /* cached static scene light */
    uint32_t seed;
    float    plane_d;          /* plane dist for the effective normal */
    float    radius;           /* cull radius */
    int      cellx, celly, cellz;
    /* interaction (P2) */
    vec2_t   bend_dir;
    float    bend_amount;
    float    bend_target;
    unsigned last_touch_ms;
    float    recovery_seconds;
    int      active_slot;      /* index in active list, -1 if inactive */
} so_cell_t;

static so_cell_t *so_cells;
static int        so_num_cells;
static int        so_max_cells;

/* Cell-membership rebuild signature. */
typedef struct {
    uint32_t inv_gen;
    int      cell_size_q;
    int      slope_cos_q;
    int      outdoor;
    uint32_t schema;
} so_cell_sig_t;
#define SO_CELL_SCHEMA 1u

/* Ultra explicitly supports the smallest 4 wu grid across a large level.  This
 * is a world-inventory allocation guard, independent of the rendered-card cap. */
#define SO_MAX_GRASS_CELLS 2000000u
static so_cell_sig_t so_cell_sig;
static bool          so_cells_valid;

/* Packed instance buffer (module-owned, reused). */
static r_avfx_grass_t *so_pack;
static int             so_pack_cap;

/* Active interaction cell list (bounded). */
static int  *so_active;         /* indices into so_cells */
static int   so_num_active;
static int   so_active_cap;

/* Fixed-rate interaction tick accumulator. */
static unsigned so_tick_accum_ms;
static unsigned so_tick_last_ms;
#define SO_TICK_HZ 15

/* --------------------------------------------------------------------- */
/* Diagnostics snapshot */

typedef struct {
    bool   active;
    const char *why;
    int    quality;
    uint32_t inv_gen;
    int    inv_faces, inv_groups;
    uint32_t cell_build_count;
    unsigned cell_build_us;
    const char *cell_build_reason;
    int    cells_total, cells_visible, cells_selected, cells_covered;
    int    culled_pvs, culled_dist, culled_frustum;
    int    inst_candidate, inst_packed, inst_clamped;
    int    max_blades, max_instances, cards_per_instance, mesh;
    int    infl_player, infl_monsters, infl_players;
    int    infl_rej_wall;
    int    cells_active, cells_decaying;
    int    vis_traces;
    int    sim_ticks, cells_updated;
    unsigned pack_us, interact_us, light_us;
    int    workers_active;
    int    unexpected_rebuild;
} so_diag_t;
static so_diag_t so_diag;

/* Persistent build stats (survive the per-frame so_diag memset). */
static uint32_t    so_p_cell_build_count;
static unsigned    so_p_cell_build_us;
static unsigned    so_p_light_us;
static const char *so_p_cell_build_reason;


/* --------------------------------------------------------------------- */
/* Small deterministic hash / RNG (world-anchored, camera-independent). */

static inline uint32_t so_hash_u32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
static inline uint32_t so_hash2(uint32_t a, uint32_t b)
{
    return so_hash_u32(a ^ (b * 0x9e3779b9U));
}
static inline float so_frand01(uint32_t s)   /* [0,1) */
{
    return (so_hash_u32(s) & 0xffffffu) * (1.0f / (float)0x1000000);
}
static inline float so_frand11(uint32_t s)   /* [-1,1) */
{
    return so_frand01(s) * 2.0f - 1.0f;
}

/* Canonical degrees->cosine helper — used by BOTH cell build and the rebuild
 * signature so quantization is symmetric and cannot create a rebuild loop. */
static float so_slope_cos(float deg)
{
    if (deg < 0.0f)  deg = 0.0f;
    if (deg > 75.0f) deg = 75.0f;
    return cosf(deg * ((float)M_PI / 180.0f));
}

/* --------------------------------------------------------------------- */
/* Gates */

bool CL_AVFX_SurfaceObjects_Configured(void)
{
    return CL_AVFX_DemoMpPolicyAllows()
        && cl_avfx_surface_objects && cl_avfx_surface_objects->integer
        && ((cl_avfx_surface_grass && cl_avfx_surface_grass->integer)
            || CL_AVFX_Foliage_Configured());
}

bool CL_AVFX_SurfaceObjects_Active(void)
{
    return CL_AVFX_SurfaceObjects_Configured()
        && cls.state == ca_active
        && cl.bsp != NULL;
}

/* Refresh-facing prewarm gate (declared in avfx.h). */
bool CL_AVFX_GrassPrewarmWanted(void)
{
    return CL_AVFX_DemoMpPolicyAllows()
        && cl_avfx_surface_objects && cl_avfx_surface_objects->integer
        && cl_avfx_surface_grass && cl_avfx_surface_grass->integer;
}

/* --------------------------------------------------------------------- */
/* Effective settings resolve (per frame). */

static float so_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static int so_clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int so_cards_per_instance(int quality, float effective_density)
{
    static const int base[4] = { 1, 2, 3, 4 };
    int cards = base[so_clampi(quality, 0, 3)];

    if (effective_density < 1.0f) {
        cards = (int)(cards * sqrtf(so_clampf(effective_density, 0.05f, 1.0f)) + 0.5f);
    } else {
        float d = effective_density;
        while (d >= 2.0f && cards < 12) {
            cards += 2;
            d *= 0.5f;
        }
    }
    return so_clampi(cards, 1, 12);
}

static void so_resolve_effective(so_effective_t *e)
{
    memset(e, 0, sizeof(*e));
    int q = so_clampi(cl_avfx_surface_grass_quality->integer, 0, 3);
    const so_quality_t *qp = &k_quality[q];

    e->quality = q;
    e->density  = so_clampf(cl_avfx_surface_grass_density->value, 0.05f, 20.0f) * qp->density_mul;
    e->distance = so_clampf(cl_avfx_surface_grass_distance->value, 128.0f, 8192.0f) * qp->dist_mul;
    e->lod      = cl_avfx_surface_grass_lod->integer ? 1 : 0;
    e->shadow_wanted = isfinite(cl_avfx_surface_grass_shadow_strength->value)
                    && cl_avfx_surface_grass_shadow_strength->value > 0;
    e->max_blades = so_clampi(cl_avfx_surface_grass_max_instances->integer, 1024, 8000000);
    if (e->max_blades > qp->blade_cap) e->max_blades = qp->blade_cap;
    e->cell_size = so_clampf(cl_avfx_surface_grass_cell_size->value, 4.0f, 512.0f);
    e->slope_cos = so_slope_cos(cl_avfx_surface_grass_slope_max->value);
    e->outdoor_only = cl_avfx_surface_grass_outdoor_only->integer ? 1 : 0;
    e->height = so_clampf(cl_avfx_surface_grass_height->value, 1.0f, 128.0f);
    e->height_var = so_clampf(cl_avfx_surface_grass_height_variation->value, 0.0f, 1.0f);
    e->width = so_clampf(cl_avfx_surface_grass_width->value, 0.25f, 16.0f);
    e->color[0] = so_clampf(cl_avfx_surface_grass_color_r->value, 0.0f, 2.0f);
    e->color[1] = so_clampf(cl_avfx_surface_grass_color_g->value, 0.0f, 2.0f);
    e->color[2] = so_clampf(cl_avfx_surface_grass_color_b->value, 0.0f, 2.0f);
    e->color_var = so_clampf(cl_avfx_surface_grass_color_variation->value, 0.0f, 1.0f);
    e->wind = cl_avfx_surface_grass_wind->integer ? 1 : 0;
    e->wind_angle = so_clampf(cl_avfx_surface_grass_wind_angle->value, 0.0f, 359.0f);
    e->wind_strength = so_clampf(cl_avfx_surface_grass_wind_strength->value, 0.0f, 2.0f);
    e->wind_speed = so_clampf(cl_avfx_surface_grass_wind_speed->value, 0.0f, 8.0f);
    e->wind_turb = so_clampf(cl_avfx_surface_grass_wind_turbulence->value, 0.0f, 1.0f);
    e->interaction = cl_avfx_surface_grass_interaction->integer ? 1 : 0;
    e->interact_player = cl_avfx_surface_grass_interact_player->integer ? 1 : 0;
    e->interact_monsters = cl_avfx_surface_grass_interact_monsters->integer ? 1 : 0;
    e->interact_players = cl_avfx_surface_grass_interact_players->integer ? 1 : 0;
    e->interact_radius = so_clampf(cl_avfx_surface_grass_interact_radius->value, 8.0f, 192.0f);
    e->interact_strength = so_clampf(cl_avfx_surface_grass_interact_strength->value, 0.0f, 2.0f);
    e->interact_recovery = so_clampf(cl_avfx_surface_grass_interact_recovery->value, 0.05f, 10.0f);
    e->interact_max = so_clampi(cl_avfx_surface_grass_interact_max->integer, 1, 64);
    if (e->interact_max > qp->actors) e->interact_max = qp->actors;
    e->mesh = qp->mesh;
    e->wind_detail = qp->wind_detail;
    e->bend_cells = qp->bend_cells;
    e->traces = qp->traces;

    /* Competitive clamp (no raw cvar rewrite). */
    e->competitive = CL_AVFX_CompetitiveActive();
    if (e->competitive) {
        e->quality = 0; e->mesh = k_quality[0].mesh; e->wind_detail = k_quality[0].wind_detail;
        /* The explicit grass LOD switch owns all distance reductions, even
         * when the opt-in competitive budget limits other grass resources. */
        if (e->density > 0.35f) e->density = 0.35f;
        if (e->height > 12.0f) e->height = 12.0f;
        if (e->distance > 768.0f) e->distance = 768.0f;
        if (e->max_blades > 8000) e->max_blades = 8000;
        e->interact_players = 0;
    }

    /* The public cap counts actual rendered cards.  One compact CPU record
     * owns up to twelve GPU cards so the Ultra maximum does not upload one
     * 80-byte record per individual blade every frame. */
    e->cards_per_instance = so_cards_per_instance(e->quality, e->density);
    e->max_instances = e->max_blades / e->cards_per_instance;
    if (e->max_instances < 128) e->max_instances = 128;
}

/* --------------------------------------------------------------------- */
/* Grass eligibility over an inventory face (private predicate). */

static bool so_point_in_liquid(const vec3_t p)
{
    int c = CM_PointContents(p, cl.bsp->nodes, cl.csr.extended);
    return (c & MASK_WATER) != 0;   /* water | lava | slime */
}

/* Reject a candidate cell root whose blade column would be submerged. */
static bool so_column_liquid_blocked(const vec3_t root, const vec3_t normal, float height)
{
    vec3_t p;
    VectorCopy(root, p);
    if (so_point_in_liquid(p)) return true;
    VectorMA(root, height * 0.5f, normal, p);
    if (so_point_in_liquid(p)) return true;
    VectorMA(root, height, normal, p);
    if (so_point_in_liquid(p)) return true;
    return false;
}

/* Per-cell outdoor gate: straight-up trace reaches sky. */
static bool so_cell_sees_sky(const vec3_t center, const vec3_t normal)
{
    vec3_t start, end;
    VectorMA(center, 4.0f, normal, start);
    VectorSet(end, start[0], start[1], start[2] + 8192.0f);
    trace_t tr;
    CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
    if (tr.fraction >= 1.0f)
        return true;   /* nothing solid overhead */
    if (tr.surface && (tr.surface->flags & SURF_SKY))
        return true;
    return false;
}

/* --------------------------------------------------------------------- */
/* Cell array management */

static void so_cells_free(void)
{
    if (so_cells) Z_Free(so_cells);
    so_cells = NULL;
    so_num_cells = 0;
    so_max_cells = 0;
    so_cells_valid = false;
    so_num_active = 0;
}

static void so_cells_reserve(int need)
{
    if (need <= so_max_cells) return;
    int cap = so_max_cells ? so_max_cells * 2 : 4096;
    while (cap < need) cap *= 2;
    so_cell_t *n = Z_Malloc(sizeof(so_cell_t) * cap);
    if (so_cells) {
        memcpy(n, so_cells, sizeof(so_cell_t) * so_num_cells);
        Z_Free(so_cells);
    }
    so_cells = n;
    so_max_cells = cap;
}

/* Simple open-addressing dedup hash for (cellx,celly,cellz). */
typedef struct { int64_t key; int cell; } so_hkv_t;

static int64_t so_cell_key(int x, int y, int z)
{
    const uint64_t mask = (1ull << 21) - 1ull;
    uint64_t ux = (uint64_t)(uint32_t)x & mask;
    uint64_t uy = (uint64_t)(uint32_t)y & mask;
    uint64_t uz = (uint64_t)(uint32_t)z & mask;
    return (int64_t)(ux | (uy << 21) | (uz << 42));
}

/* --------------------------------------------------------------------- */
/* Cell build from the neutral inventory. */

static void so_build_cells(const so_effective_t *e, const char *reason)
{
    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Ensure("grass_cells");
    unsigned t0 = Sys_Microseconds();

    so_num_cells = 0;
    so_num_active = 0;
    if (!inv || inv->num_faces == 0) {
        so_cells_valid = true;
        so_p_cell_build_us = Sys_Microseconds() - t0;
        so_p_cell_build_reason = reason;
        so_p_cell_build_count++;
        return;
    }

    float cs = e->cell_size;
    float inv_cs = 1.0f / cs;

    /* Estimate cell count for the dedup hash. */
    int est = 0;
    for (int i = 0; i < inv->num_faces; i++) {
        const avfx_inv_face_t *f = &inv->faces[i];
        if (f->normal[2] < e->slope_cos) continue;
        float w = (f->maxs[0] - f->mins[0]) * inv_cs + 1.0f;
        float h = (f->maxs[1] - f->mins[1]) * inv_cs + 1.0f;
        est += (int)(w * h);
    }
    if (est < 16) est = 16;
    int hcap = 1;
    while (hcap < est * 2) hcap <<= 1;
    so_hkv_t *hash = Z_Malloc(sizeof(so_hkv_t) * hcap);
    for (int i = 0; i < hcap; i++) { hash[i].key = INT64_MIN; hash[i].cell = -1; }

    unsigned light_us = 0;
    bool cells_capped = false;
    for (int i = 0; i < inv->num_faces; i++) {
        const avfx_inv_face_t *f = &inv->faces[i];
        if (f->normal[2] < e->slope_cos) continue;   /* slope filter (floor/ramp) */

        /* Tangent basis from texinfo-independent build. */
        vec3_t axis_u, axis_v;
        vec3_t up = { 0, 0, 1 };
        CrossProduct(f->normal, up, axis_u);
        if (VectorLength(axis_u) < 0.01f)
            VectorSet(axis_u, 1, 0, 0);
        VectorNormalize(axis_u);
        CrossProduct(f->normal, axis_u, axis_v);
        VectorNormalize(axis_v);

        int x0 = (int)floorf(f->mins[0] * inv_cs);
        int x1 = (int)floorf(f->maxs[0] * inv_cs);
        int y0 = (int)floorf(f->mins[1] * inv_cs);
        int y1 = (int)floorf(f->maxs[1] * inv_cs);

        for (int cy = y0; cy <= y1; cy++) {
            for (int cx = x0; cx <= x1; cx++) {
                float wx = (cx + 0.5f) * cs;
                float wy = (cy + 0.5f) * cs;
                if (!CL_AVFX_SurfaceInventory_PointInFaceXY(i, wx, wy))
                    continue;

                /* Z on the face plane. */
                float nz = f->normal[2];
                if (fabsf(nz) < 0.1f) continue;   /* too vertical for a floor cell */
                float wz = (f->dist - f->normal[0] * wx - f->normal[1] * wy) / nz;

                int cz = (int)floorf(wz * inv_cs);
                int64_t key = so_cell_key(cx, cy, cz);

                /* dedup */
                uint32_t hs = so_hash_u32((uint32_t)key ^ (uint32_t)(key >> 32)) & (hcap - 1);
                bool dup = false;
                for (int probe = 0; probe < hcap; probe++) {
                    int idx = (hs + probe) & (hcap - 1);
                    if (hash[idx].cell < 0) break;
                    if (hash[idx].key == key) { dup = true; break; }
                }
                if (dup) continue;

                vec3_t root = { wx, wy, wz };

                if (so_column_liquid_blocked(root, f->normal, e->height))
                    continue;
                if (CL_AVFX_StaticSurfacePointInNoContactVolume(root))
                    continue;
                if (e->outdoor_only && !so_cell_sees_sky(root, f->normal))
                    continue;

                /* insert */
                for (int probe = 0; probe < hcap; probe++) {
                    int idx = (hs + probe) & (hcap - 1);
                    if (hash[idx].cell < 0) {
                        hash[idx].key = key;
                        hash[idx].cell = so_num_cells;
                        break;
                    }
                }

                if ((uint32_t)so_num_cells >= SO_MAX_GRASS_CELLS) {
                    cells_capped = true;
                    goto cells_done;
                }
                so_cells_reserve(so_num_cells + 1);
                so_cell_t *c = &so_cells[so_num_cells++];
                memset(c, 0, sizeof(*c));
                c->inv_face = i;
                c->group = f->group;
                /* A BSP face can span several leaves.  Reusing the cluster of
                 * its centroid made visible pieces of large floors disappear
                 * whenever that one centroid leaf was outside the viewer PVS.
                 * Classify the actual world-anchored cell once at build time. */
                vec3_t leaf_point;
                VectorMA(root, 2.0f, f->normal, leaf_point);
                const mleaf_t *leaf = BSP_PointLeaf(cl.bsp->nodes, leaf_point);
                c->cluster = leaf ? leaf->cluster : -1;
                c->area = leaf ? leaf->area : -1;
                VectorCopy(root, c->center);
                VectorCopy(f->normal, c->normal);
                VectorCopy(axis_u, c->axis_u);
                VectorCopy(axis_v, c->axis_v);
                c->plane_d = f->dist;
                c->cellx = cx; c->celly = cy; c->cellz = cz;
                c->radius = cs * 0.75f + e->height;
                c->active_slot = -1;
                c->seed = so_hash2(cl.bsp->checksum,
                                   so_hash2((uint32_t)(f->group + 1),
                                            so_hash2((uint32_t)cx, (uint32_t)cy ^ (uint32_t)cz)));

                /* cached static light (once per cell).  Uses the STATIC
                 * world-only sampler, NOT R_LightPoint: the latter's lightmap
                 * sample reads glr.lightstyles (a refresh per-frame array, NULL
                 * here in CL_AddEntities before R_RenderFrame) and would crash. */
                unsigned lt0 = Sys_Microseconds();
                vec3_t lp;
                VectorMA(root, e->height * 0.5f, f->normal, lp);
                R_AVFX_SampleStaticWorldLight(lp, c->light_rgb);
                light_us += Sys_Microseconds() - lt0;
            }
        }
    }

cells_done:
    Z_Free(hash);

    so_cells_valid = true;
    so_p_cell_build_us = Sys_Microseconds() - t0;
    so_p_light_us = light_us;
    so_p_cell_build_reason = reason;
    so_p_cell_build_count++;

    if (cells_capped)
        Com_Printf("AVFX grass: cell cap %u reached (cell_size too small for this "
                   "map); increase cl_avfx_surface_grass_cell_size.\n",
                   SO_MAX_GRASS_CELLS);
    Com_DPrintf("AVFX grass cells built (%s): cells=%d in %u us (light %u us)\n",
                reason ? reason : "?", so_num_cells, so_p_cell_build_us, light_us);
}

static bool so_cell_sig_changed(const so_effective_t *e, uint32_t inv_gen)
{
    so_cell_sig_t s;
    s.inv_gen = inv_gen;
    s.cell_size_q = (int)(e->cell_size + 0.5f);
    s.slope_cos_q = (int)(e->slope_cos * 1000.0f);
    s.outdoor = e->outdoor_only;
    s.schema = SO_CELL_SCHEMA;
    if (!so_cells_valid || memcmp(&s, &so_cell_sig, sizeof(s)) != 0) {
        so_cell_sig = s;
        return true;
    }
    return false;
}

/* --------------------------------------------------------------------- */
/* Interaction (P2) — bounded per-cell bend field, fixed-rate tick. */

typedef struct {
    vec3_t origin;
    float  radius;
    vec2_t vel_dir;
    float  strength;
    float  recovery;
    int    kind;   /* 0 player, 1 monster, 2 player-model */
    bool   lateral_only; /* Snake: part strictly left/right of local torso */
} so_actor_t;

static bool so_is_monster_model(int modelindex)
{
    if (modelindex <= 0)
        return false;
    const char *cs = cl.configstrings[cl.csr.models + modelindex];
    return cs && !Q_strncasecmp(cs, "models/monsters/", 16);
}

/* Bounded LOS from an actor contact to a cell center; respects trace budget. */
static bool so_cell_los_open(const vec3_t a, const vec3_t b, int *trace_budget)
{
    if (*trace_budget <= 0)
        return false;   /* fail closed for unverified cells */
    (*trace_budget)--;
    so_diag.vis_traces++;
    trace_t tr;
    CM_BoxTrace(&tr, a, b, vec3_origin, vec3_origin,
                cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
    return tr.fraction >= 0.98f && !tr.startsolid;
}

static void so_gather_actors(const so_effective_t *e,
                             const q2px_wildlife_surface_fx_t *wildlife_fx,
                             const r_avfx_snake_surface_contact_t *snake_contacts,
                             int snake_contact_count,
                             so_actor_t *out, int *out_n)
{
    int n = 0;
    q2px_surface_quality_budget_t quality_budget =
        Q2PX_SurfaceQualityBudget(e->quality);
    int actor_cap = min(quality_budget.grass_actor_records,
                        Q2PX_SURFACE_GRASS_ACTOR_CAPACITY);
    int cap = min(e->interact_max, actor_cap);

    /* Local player. */
    if (e->interaction && e->interact_player) {
        vec3_t org;
        VectorCopy(cl.refdef.vieworg, org);
        /* trace down to feet/ground */
        vec3_t end = { org[0], org[1], org[2] - 4096.0f };
        trace_t tr;
        CM_BoxTrace(&tr, org, end, vec3_origin, vec3_origin,
                    cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
        if (tr.fraction < 1.0f && n < cap) {
            so_actor_t *a = &out[n++];
            VectorCopy(tr.endpos, a->origin);
            a->radius = e->interact_radius;
            a->strength = e->interact_strength;
            a->recovery = e->interact_recovery;
            a->kind = 0;
            a->lateral_only = false;
            /* velocity dir from view velocity (predicted) */
            vec3_t vel;
            VectorCopy(cl.predicted_velocity, vel);
            float sp = sqrtf(vel[0]*vel[0] + vel[1]*vel[1]);
            if (sp > 1.0f) { a->vel_dir[0] = vel[0]/sp; a->vel_dir[1] = vel[1]/sp; }
            else { a->vel_dir[0] = 0; a->vel_dir[1] = 0; }
            so_diag.infl_player++;
        }
    }

    /* Monsters (local SP/DM-training only) and visible players. */
    bool allow_monsters = e->interaction && e->interact_monsters
                       && cl.maxclients <= 1 && !cls.demo.playback;
    bool allow_players = e->interaction && e->interact_players && !e->competitive;
    if (allow_monsters || allow_players) {
        for (int i = 0; i < cl.frame.numEntities && n < cap; i++) {
            int pidx = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
            const centity_state_t *st = &cl.entityStates[pidx];
            int enum_ = st->number;
            if (enum_ <= 0 || enum_ >= MAX_EDICTS)
                continue;
            if (enum_ == cl.frame.clientNum + 1)
                continue;
            centity_t *cent = &cl_entities[enum_];
            if (cent->serverframe != cl.frame.number)
                continue;

            bool is_monster = allow_monsters && so_is_monster_model(st->modelindex);
            bool is_player = false;
            if (!is_monster && allow_players) {
                const char *cs = cl.configstrings[cl.csr.models + st->modelindex];
                is_player = cs && !Q_strncasecmp(cs, "players/", 8);
            }
            if (!is_monster && !is_player)
                continue;

            vec3_t org;
            LerpVector(cent->prev.origin, cent->current.origin, cl.lerpfrac, org);
            /* ground trace */
            vec3_t end = { org[0], org[1], org[2] - 512.0f };
            trace_t tr;
            CM_BoxTrace(&tr, org, end, vec3_origin, vec3_origin,
                        cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
            if (tr.fraction >= 1.0f)
                continue;   /* flying/hovering — not grounded, no ground bend */

            so_actor_t *a = &out[n++];
            VectorCopy(tr.endpos, a->origin);
            a->radius = e->interact_radius;
            a->strength = e->interact_strength;
            a->recovery = e->interact_recovery;
            a->kind = is_monster ? 1 : 2;
            a->lateral_only = false;
            vec3_t vel;
            VectorSubtract(cent->current.origin, cent->prev.origin, vel);
            float sp = sqrtf(vel[0]*vel[0] + vel[1]*vel[1]);
            if (sp > 0.5f) { a->vel_dir[0] = vel[0]/sp; a->vel_dir[1] = vel[1]/sp; }
            else { a->vel_dir[0] = 0; a->vel_dir[1] = 0; }
            if (is_monster) so_diag.infl_monsters++;
            else so_diag.infl_players++;
        }
    }

    /* Geometric Snakes use the same bounded actor field as players/monsters.
     * Sample every rendered centreline point so long curved bodies part grass
     * along their full route.  Each actor carries its LOCAL torso tangent;
     * global travel direction cannot tell grass which side of a bend it is on.
     * Existing actor slots are never displaced; Snake samples use the remaining
     * fixed budget and recover with their own user-controlled time constant. */
    if (wildlife_fx && wildlife_fx->grass_interaction && snake_contacts) {
        int snake_cap = min(snake_contact_count,
                            quality_budget.grass_snake_contacts);
        for (int si = 0; si < snake_cap && n < actor_cap; si++) {
            const r_avfx_snake_surface_contact_t *sc = &snake_contacts[si];
            for (int pi = 0;
                 pi < R_AVFX_SNAKE_CONTACT_POINTS && n < actor_cap; pi++) {
                so_actor_t *a = &out[n++];
                VectorCopy(sc->point[pi], a->origin);
                a->radius = max(6.0f, sc->radius * 2.6f)
                          * wildlife_fx->grass_radius;
                a->strength = wildlife_fx->grass_strength;
                a->recovery = wildlife_fx->grass_recovery;
                a->kind = 3;
                a->lateral_only = true;
                int prev = pi > 0 ? pi - 1 : pi;
                int next = pi + 1 < R_AVFX_SNAKE_CONTACT_POINTS ? pi + 1 : pi;
                float tx = sc->point[next][0] - sc->point[prev][0];
                float ty = sc->point[next][1] - sc->point[prev][1];
                float tl = sqrtf(tx * tx + ty * ty);
                if (tl > 0.001f) {
                    a->vel_dir[0] = tx / tl;
                    a->vel_dir[1] = ty / tl;
                } else {
                    a->vel_dir[0] = sc->velocity_xy[0];
                    a->vel_dir[1] = sc->velocity_xy[1];
                }
            }
        }
    }
    *out_n = n;
}

static void so_interaction_tick(
    const so_effective_t *e, unsigned now_ms,
    const q2px_wildlife_surface_fx_t *wildlife_fx,
    const r_avfx_snake_surface_contact_t *snake_contacts,
    int snake_contact_count)
{
    if ((!e->interaction
         && (!wildlife_fx || !wildlife_fx->grass_interaction))
        || so_num_cells == 0)
        return;

    static so_actor_t actors[Q2PX_SURFACE_GRASS_ACTOR_CAPACITY];
    int na = 0;
    so_gather_actors(e, wildlife_fx, snake_contacts, snake_contact_count,
                     actors, &na);

    int trace_budget = e->traces;
    int bend_cell_budget = e->bend_cells;

    /* Bend cells near each actor (same connected group + LOS). */
    for (int ai = 0; ai < na && bend_cell_budget > 0; ai++) {
        so_actor_t *a = &actors[ai];
        float r = a->radius;
        float r2 = r * r;
        for (int ci = 0; ci < so_num_cells && bend_cell_budget > 0; ci++) {
            so_cell_t *c = &so_cells[ci];
            float dx = c->center[0] - a->origin[0];
            float dy = c->center[1] - a->origin[1];
            float dz = c->center[2] - a->origin[2];
            if (fabsf(dz) > 64.0f) continue;   /* different floor level */
            float d2 = dx*dx + dy*dy;
            if (d2 > r2) continue;

            if (!so_cell_los_open(a->origin, c->center, &trace_budget)) {
                so_diag.infl_rej_wall++;
                continue;
            }

            float dist = sqrtf(d2);
            float fall = 1.0f - (dist / r);
            if (fall < 0) fall = 0;
            float target = a->strength * fall;
            if (target <= c->bend_target && c->active_slot >= 0)
                continue;   /* keep the strongest influence this tick */

            /* Ordinary actors push radially with a movement bias.  A Snake is
             * different: grass must open into two banks perpendicular to the
             * local head/torso tangent, never smear along its travel vector. */
            vec2_t bd;
            if (a->lateral_only) {
                vec2_t side = { -a->vel_dir[1], a->vel_dir[0] };
                float side_dot = dx * side[0] + dy * side[1];
                float sign = side_dot < 0.0f ? -1.0f : 1.0f;
                bd[0] = side[0] * sign;
                bd[1] = side[1] * sign;
            } else {
                if (dist > 1.0f) { bd[0] = dx/dist; bd[1] = dy/dist; }
                else { bd[0] = a->vel_dir[0]; bd[1] = a->vel_dir[1]; }
                bd[0] = bd[0] * 0.6f + a->vel_dir[0] * 0.4f;
                bd[1] = bd[1] * 0.6f + a->vel_dir[1] * 0.4f;
            }

            c->bend_target = target;
            c->bend_dir[0] = bd[0];
            c->bend_dir[1] = bd[1];
            c->last_touch_ms = now_ms;
            c->recovery_seconds = max(a->recovery, 0.10f);
            if (c->active_slot < 0 && so_num_active < so_active_cap) {
                c->active_slot = so_num_active;
                so_active[so_num_active++] = ci;
                bend_cell_budget--;
            }
            so_diag.cells_updated++;
        }
    }

    /* Approach target / exponential recovery on the active list; evict at 0. */
    float dt = 1.0f / (float)SO_TICK_HZ;
    int decaying = 0;
    for (int s = 0; s < so_num_active; ) {
        int ci = so_active[s];
        so_cell_t *c = &so_cells[ci];
        bool touched = (c->last_touch_ms == now_ms);
        if (!touched)
            c->bend_target = 0.0f;
        /* time-constant recovery toward target */
        float recovery = c->recovery_seconds > 0.0f
                       ? c->recovery_seconds : e->interact_recovery;
        float k = 1.0f - expf(-dt / recovery);
        c->bend_amount += (c->bend_target - c->bend_amount) * (touched ? 0.5f : k);
        if (c->bend_target > 0.001f || c->bend_amount > 0.01f) {
            if (!touched) decaying++;
            s++;
        } else {
            /* evict */
            c->bend_amount = 0.0f;
            c->active_slot = -1;
            so_active[s] = so_active[--so_num_active];
            if (so_active[s] < so_num_cells)
                so_cells[so_active[s]].active_slot = s;
        }
    }
    so_diag.cells_active = so_num_active;
    so_diag.cells_decaying = decaying;
}

/* --------------------------------------------------------------------- */
/* Per-frame visibility + pack. */

typedef struct {
    int   cell;
    float d2;
    int   desired;
    int   quota;
} so_visref_t;
static so_visref_t *so_vis;
static int          so_vis_cap;

static int so_desired_records(const so_effective_t *e, float d2, int cards_per_instance)
{
    float cs = e->cell_size;
    float blades = e->density * (cs * cs) / (12.0f * 12.0f);
    int desired = (int)(blades / (float)cards_per_instance + 0.5f);
    if (desired < 1) desired = 1;
    if (desired > 256) desired = 256;

    if (e->lod) {
        float t = sqrtf(d2) / e->distance;
        float keep = 1.0f - t * 0.75f;
        if (keep < 0.1f) keep = 0.1f;
        desired = (int)(desired * keep + 0.5f);
        if (desired < 1) desired = 1;
    }
    return desired;
}

static bool so_pack_record(const so_effective_t *e, so_cell_t *c,
                           int record_index, int cards_per_instance,
                           r_avfx_grass_t *g)
{
    uint32_t bs = so_hash2(c->seed, (uint32_t)record_index);
    vec3_t pos;
    bool inside = false;

    /* Record zero anchors far coverage at the proven cell centre.  Additional
     * density records keep deterministic in-face jitter. */
    if (record_index == 0) {
        VectorCopy(c->center, pos);
        inside = true;
    }
    for (int attempt = 0; !inside && attempt < 4; attempt++) {
        uint32_t as = so_hash2(bs, (uint32_t)attempt + 0x6d2b79f5u);
        float ru = so_frand11(as);
        float rv = so_frand11(as ^ 0x1234u);
        VectorMA(c->center, ru * e->cell_size * 0.5f, c->axis_u, pos);
        VectorMA(pos, rv * e->cell_size * 0.5f, c->axis_v, pos);
        if (CL_AVFX_SurfaceInventory_PointInFaceXY(c->inv_face, pos[0], pos[1])) {
            bs = as;
            inside = true;
            break;
        }
    }
    if (!inside) {
        if (record_index != 0)
            return false;
        VectorCopy(c->center, pos);
    }

    if (fabsf(c->normal[2]) > 0.1f)
        pos[2] = (c->plane_d - c->normal[0] * pos[0]
                - c->normal[1] * pos[1]) / c->normal[2];

    VectorCopy(pos, g->origin);
    float hj = 1.0f + so_frand11(bs ^ 0x55u) * e->height_var;
    g->height = e->height * hj;
    VectorCopy(c->normal, g->normal);
    g->width = e->width;
    VectorCopy(c->axis_u, g->axis_u);
    g->wind_phase = so_frand01(bs ^ 0xA5u) * 6.2831853f;
    VectorCopy(c->light_rgb, g->light_rgb);

    float clearance = CL_AVFX_SurfaceInventory_PointClearanceXY(
        c->inv_face, pos[0], pos[1]);
    float radius = e->cell_size * 0.42f;
    if (radius > clearance * 0.72f)
        radius = clearance * 0.72f;
    radius = radius > 0.05f ? radius : 0.0f;
    g->cluster_radius = record_index == 0 ? radius : -radius;

    if (c->active_slot >= 0) {
        g->interact_dir[0] = c->bend_dir[0];
        g->interact_dir[1] = c->bend_dir[1];
        g->interact_amount = c->bend_amount;
    } else {
        g->interact_dir[0] = 0.0f;
        g->interact_dir[1] = 0.0f;
        g->interact_amount = 0.0f;
    }
    /* Integer part is quality, hundredths encode the renderer card count. */
    g->lod = (float)e->quality + (float)cards_per_instance * 0.01f;
    return true;
}

static void so_pack_frame(const so_effective_t *e)
{
    unsigned t0 = Sys_Microseconds();
    so_diag.cells_visible = 0;
    so_diag.cells_selected = 0;
    so_diag.cells_covered = 0;
    so_diag.culled_pvs = 0;
    so_diag.culled_dist = 0;
    so_diag.culled_frustum = 0;
    so_diag.inst_candidate = 0;
    so_diag.inst_packed = 0;
    so_diag.inst_clamped = 0;
    so_diag.mesh = e->mesh;
    so_diag.max_blades = e->max_blades;
    so_diag.max_instances = e->max_instances;
    so_diag.cards_per_instance = e->cards_per_instance;

    if (so_num_cells == 0) {
        V_SetAvfxGrass(NULL, 0);
        so_diag.pack_us = Sys_Microseconds() - t0;
        return;
    }

    if (so_vis_cap < so_num_cells) {
        if (so_vis) Z_Free(so_vis);
        so_vis_cap = so_num_cells;
        so_vis = Z_Malloc(sizeof(so_visref_t) * so_vis_cap);
    }

    /* View + frustum basis. */
    vec3_t vorg, fwd, right, up;
    VectorCopy(cl.refdef.vieworg, vorg);
    AngleVectors(cl.refdef.viewangles, fwd, right, up);
    float fov = cl.refdef.fov_x;
    if (fov < 1.0f) fov = 90.0f;
    float cos_half = cosf((fov * 0.5f + 15.0f) * ((float)M_PI / 180.0f));

    /* PVS of the viewer. */
    visrow_t pvs;
    bool have_pvs = false;
    const mleaf_t *vleaf = BSP_PointLeaf(cl.bsp->nodes, vorg);
    if (vleaf && vleaf->cluster >= 0) {
        BSP_ClusterVis(cl.bsp, &pvs, vleaf->cluster, DVIS_PVS);
        have_pvs = true;
    }

    float dist = e->distance;
    float dist2 = dist * dist;

    int nvis = 0;
    for (int ci = 0; ci < so_num_cells; ci++) {
        so_cell_t *c = &so_cells[ci];
        float dx = c->center[0] - vorg[0];
        float dy = c->center[1] - vorg[1];
        float dz = c->center[2] - vorg[2];
        float d2 = dx*dx + dy*dy + dz*dz;
        if (e->lod && d2 > dist2) { so_diag.culled_dist++; continue; }

        if (have_pvs && c->cluster >= 0 && !Q_IsBitSet(pvs.b, c->cluster)) {
            so_diag.culled_pvs++;
            continue;
        }

        /* LOD-off is the reference path: never let a camera-angle heuristic
         * change submitted grass membership.  Hardware clipping owns it. */
        if (e->lod && !e->shadow_wanted
            && d2 > c->radius * c->radius) {
            float inv_d = 1.0f / sqrtf(d2 + 1e-3f);
            float dot = (dx*fwd[0] + dy*fwd[1] + dz*fwd[2]) * inv_d;
            if (dot < cos_half) { so_diag.culled_frustum++; continue; }
        }

        so_vis[nvis].cell = ci;
        so_vis[nvis].d2 = d2;
        nvis++;
    }
    so_diag.cells_visible = nvis;

    /* Card count is a world-quality property, never a view-budget property.
     * Changing FOV/zoom must not alter grass density inside the shared view. */
    int frame_cards = e->cards_per_instance;
    int frame_max_instances = e->max_instances;
    so_diag.cards_per_instance = frame_cards;
    so_diag.max_instances = frame_max_instances;

    /* Keep inventory/cell order.  Distance LOD is evaluated per cell below;
     * sorting 100k+ entries was wasted CPU, and camera-relative ordering made
     * the capped membership change while the player moved. */

    int packed = 0;
    uint64_t total_desired = 0;
    for (int v = 0; v < nvis; v++) {
        so_vis[v].desired = so_desired_records(e, so_vis[v].d2, frame_cards);
        so_vis[v].quota = 0;
        total_desired += (uint64_t)so_vis[v].desired;
    }
    so_diag.inst_candidate = total_desired > INT_MAX
        ? INT_MAX : (int)total_desired;

    int cap = frame_max_instances;
    if ((uint64_t)cap > total_desired)
        cap = (int)total_desired;
    if (cap <= 0) {
        V_SetAvfxGrass(NULL, 0);
        so_diag.pack_us = Sys_Microseconds() - t0;
        return;
    }
    if (so_pack_cap < cap) {
        if (so_pack) Z_Free(so_pack);
        so_pack_cap = cap;
        so_pack = Z_Malloc(sizeof(r_avfx_grass_t) * so_pack_cap);
    }

    if (!e->lod) {
        /* LOD off owns one camera-independent population. Reserving records
         * over only the current PVS resampled even the COMMON visible cells
         * whenever another room entered or left visibility. Reserve the hard
         * budget over the complete world grid, then submit visible quotas.
         * Hidden cells keep their share; it must not move to visible cells.
         * Desired records are identical for every cell when LOD is off. */
        uint64_t world_cap = (uint64_t)so_num_cells
            * (uint64_t)so_desired_records(e, 0.0f, frame_cards);
        if (world_cap > (uint64_t)frame_max_instances)
            world_cap = (uint64_t)frame_max_instances;
        uint64_t nworld = (uint64_t)so_num_cells;
        for (int v = 0; v < nvis; v++) {
            uint64_t ci = (uint64_t)so_vis[v].cell;
            uint64_t before = (ci * world_cap + nworld - 1) / nworld;
            uint64_t after = ((ci + 1) * world_cap + nworld - 1) / nworld;
            so_vis[v].quota = (int)(after - before);
            if (so_vis[v].quota > 0)
                so_diag.cells_selected++;
        }
    } else if (nvis > cap) {
        /* LOD-on shares the view budget across visible cells at an even
         * stride, instead of dropping complete far regions nearest-first. */
        for (int k = 0; k < cap; k++) {
            int v = (int)(((uint64_t)k * (uint64_t)nvis) / (uint64_t)cap);
            so_vis[v].quota = 1;
        }
        so_diag.cells_selected = cap;
    } else {
        uint64_t total_extra = 0;
        for (int v = 0; v < nvis; v++) {
            so_vis[v].quota = 1;
            total_extra += (uint64_t)(so_vis[v].desired - 1);
        }
        so_diag.cells_selected = nvis;

        int remaining = cap - nvis;
        if ((uint64_t)remaining > total_extra)
            remaining = (int)total_extra;
        if (remaining > 0 && total_extra > 0) {
            uint64_t accum = 0, assigned = 0;
            for (int v = 0; v < nvis; v++) {
                accum += (uint64_t)(so_vis[v].desired - 1)
                       * (uint64_t)remaining;
                uint64_t target = accum / total_extra;
                int add = (int)(target - assigned);
                so_vis[v].quota += add;
                assigned = target;
            }
        }
    }

    for (int v = 0; v < nvis && packed < cap; v++) {
        int quota = so_vis[v].quota;
        if (quota <= 0)
            continue;
        so_cell_t *c = &so_cells[so_vis[v].cell];
        int before = packed;
        for (int b = 0; b < quota && packed < cap; b++) {
            if (so_pack_record(e, c, b, frame_cards, &so_pack[packed]))
                packed++;
        }
        if (packed > before)
            so_diag.cells_covered++;
    }

    uint64_t clamped = total_desired > (uint64_t)packed
        ? total_desired - (uint64_t)packed : 0;
    so_diag.inst_clamped = clamped > INT_MAX ? INT_MAX : (int)clamped;
    so_diag.inst_packed = packed;

    V_SetAvfxGrass(packed > 0 ? so_pack : NULL, packed);
    so_diag.pack_us = Sys_Microseconds() - t0;
}

/* --------------------------------------------------------------------- */
/* Public lifecycle */

void CL_AVFX_SurfaceObjects_Reset(const char *reason)
{
    CL_AVFX_Foliage_Reset();
    so_cells_free();
    memset(&so_cell_sig, 0, sizeof(so_cell_sig));
    so_num_active = 0;
    so_tick_accum_ms = 0;
    so_tick_last_ms = 0;
    V_SetAvfxGrass(NULL, 0);
    CL_AVFX_SurfaceInventory_Reset(reason);
    if (reason)
        Com_DPrintf("AVFX surface objects reset: %s\n", reason);
}

void CL_AVFX_SurfaceObjects_AddFrame(
    const q2px_wildlife_surface_fx_t *wildlife_fx,
    const r_avfx_snake_surface_contact_t *snake_contacts,
    int snake_contact_count)
{
    memset(&so_diag, 0, sizeof(so_diag));
    so_diag.workers_active = AVFX_Jobs_GetWorkerCount();

    CL_AVFX_Foliage_AddFrame();
    if (!CL_AVFX_GrassPrewarmWanted() || !CL_AVFX_SurfaceObjects_Active()) {
        so_diag.active = false;
        so_diag.why = CL_AVFX_MasterEnabled() ? "surface objects/grass off" : "master off";
        V_SetAvfxGrass(NULL, 0);
        return;
    }
    so_diag.active = true;
    so_diag.why = "active";

    so_effective_t e;
    so_resolve_effective(&e);
    so_diag.quality = e.quality;

    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Ensure("grass_frame");
    uint32_t inv_gen = inv ? inv->generation : 0;
    if (inv) {
        so_diag.inv_gen = inv->generation;
        so_diag.inv_faces = inv->num_faces;
        so_diag.inv_groups = inv->num_groups;
    }

    if (so_cell_sig_changed(&e, inv_gen))
        so_build_cells(&e, "sig_change");
    so_diag.cells_total = so_num_cells;
    so_diag.cell_build_count = so_p_cell_build_count;
    so_diag.cell_build_us = so_p_cell_build_us;
    so_diag.cell_build_reason = so_p_cell_build_reason;
    so_diag.light_us = so_p_light_us;

    /* Fixed-rate interaction tick (bounded; high FPS does not multiply work). */
    unsigned now = cls.realtime;
    if (so_tick_last_ms == 0) so_tick_last_ms = now;
    unsigned dt = now - so_tick_last_ms;
    so_tick_last_ms = now;
    so_tick_accum_ms += dt;
    unsigned period = 1000 / SO_TICK_HZ;
    unsigned interact_t0 = Sys_Microseconds();
    int guard = 0;
    while (so_tick_accum_ms >= period && guard < 4) {
        so_interaction_tick(&e, now, wildlife_fx,
                            snake_contacts, snake_contact_count);
        so_tick_accum_ms -= period;
        so_diag.sim_ticks++;
        guard++;
    }
    if (so_tick_accum_ms > period * 4)
        so_tick_accum_ms = 0;   /* avoid spiral of death after a long stall */
    so_diag.interact_us = Sys_Microseconds() - interact_t0;

    so_pack_frame(&e);
}

void CL_AVFX_SurfaceObjects_Shutdown(void)
{
    CL_AVFX_Foliage_Reset();
    so_cells_free();
    if (so_pack) { Z_Free(so_pack); so_pack = NULL; so_pack_cap = 0; }
    if (so_vis)  { Z_Free(so_vis);  so_vis = NULL;  so_vis_cap = 0; }
    if (so_active) { Z_Free(so_active); so_active = NULL; so_active_cap = 0; }
    CL_AVFX_SurfaceInventory_Shutdown();
}

/* --------------------------------------------------------------------- */
/* Diagnostics */

void CL_AVFX_SurfaceObjects_PrintInfo(void)
{
    CL_AVFX_Foliage_Info();
    cvar_t *raw_avfx = Cvar_FindVar("cl_avfx");
    Com_Printf("  surfaces: raw_avfx=%d global_disable=%d effective=%d\n",
               raw_avfx ? raw_avfx->integer : 0,
               CL_AVFX_GlobalDisabled() ? 1 : 0,
               CL_AVFX_MasterEnabled() ? 1 : 0);
    Com_Printf("    objects_master=%d grass=%d active=%d why=%s quality=%d\n",
               cl_avfx_surface_objects ? cl_avfx_surface_objects->integer : 0,
               cl_avfx_surface_grass ? cl_avfx_surface_grass->integer : 0,
               so_diag.active ? 1 : 0, so_diag.why ? so_diag.why : "?", so_diag.quality);
    Com_Printf("    lighting master=%d celestial=%d flashlight=%d lightning=%d "
               "dynamic=%d emissive=%d\n",
               cl_avfx_surface_grass_lighting ? cl_avfx_surface_grass_lighting->integer : 0,
               cl_avfx_surface_grass_light_celestial ? cl_avfx_surface_grass_light_celestial->integer : 0,
               cl_avfx_surface_grass_light_flashlight ? cl_avfx_surface_grass_light_flashlight->integer : 0,
               cl_avfx_surface_grass_light_lightning ? cl_avfx_surface_grass_light_lightning->integer : 0,
               cl_avfx_surface_grass_light_dynamic ? cl_avfx_surface_grass_light_dynamic->integer : 0,
               cl_avfx_surface_grass_light_emissive ? cl_avfx_surface_grass_light_emissive->integer : 0);
    Com_Printf("    inv gen=%u faces=%d groups=%d | cells total=%d visible=%d "
               "culled pvs=%d dist=%d frustum=%d\n",
               so_diag.inv_gen, so_diag.inv_faces, so_diag.inv_groups,
               so_diag.cells_total, so_diag.cells_visible,
               so_diag.culled_pvs, so_diag.culled_dist, so_diag.culled_frustum);
    Com_Printf("    coverage selected=%d covered=%d/%d\n",
               so_diag.cells_selected, so_diag.cells_covered,
               so_diag.cells_visible);
    Com_Printf("    blades max=%d rendered=%d cards/instance=%d | instances candidate=%d "
               "packed=%d clamped=%d max=%d mesh=%d\n",
               so_diag.max_blades,
               so_diag.inst_packed * so_diag.cards_per_instance,
               so_diag.cards_per_instance,
               so_diag.inst_candidate, so_diag.inst_packed, so_diag.inst_clamped,
               so_diag.max_instances, so_diag.mesh);
    Com_Printf("    influences player=%d monsters=%d players=%d rej_wall=%d\n",
               so_diag.infl_player, so_diag.infl_monsters, so_diag.infl_players,
               so_diag.infl_rej_wall);
    Com_Printf("    interaction cells active=%d decaying=%d traces=%d | "
               "sim ticks=%d updated=%d workers=%d\n",
               so_diag.cells_active, so_diag.cells_decaying, so_diag.vis_traces,
               so_diag.sim_ticks, so_diag.cells_updated, so_diag.workers_active);
    Com_Printf("    us: cellbuild=%u pack=%u interact=%u light=%u\n",
               so_diag.cell_build_us, so_diag.pack_us, so_diag.interact_us,
               so_diag.light_us);
}

static void so_info_f(void)
{
    CL_AVFX_SurfaceObjects_PrintInfo();
}

static void so_defaults_f(void)
{
    CL_AVFX_Foliage_Defaults();
    static const char *const names[] = {
        "cl_avfx_surface_objects", "cl_avfx_surface_grass",
        "cl_avfx_surface_grass_quality", "cl_avfx_surface_grass_density",
        "cl_avfx_surface_grass_shadow_strength",
        "cl_avfx_surface_grass_distance", "cl_avfx_surface_grass_lod",
        "cl_avfx_surface_grass_max_instances", "cl_avfx_surface_grass_cell_size",
        "cl_avfx_surface_grass_slope_max", "cl_avfx_surface_grass_outdoor_only",
        "cl_avfx_surface_grass_height", "cl_avfx_surface_grass_height_variation",
        "cl_avfx_surface_grass_width", "cl_avfx_surface_grass_antialiasing",
        "cl_avfx_surface_grass_color_r",
        "cl_avfx_surface_grass_color_g", "cl_avfx_surface_grass_color_b",
        "cl_avfx_surface_grass_color_variation", "cl_avfx_surface_grass_wind",
        "cl_avfx_surface_grass_lighting",
        "cl_avfx_surface_grass_light_static_strength",
        "cl_avfx_surface_grass_light_min_brightness",
        "cl_avfx_surface_grass_light_local_lift",
        "cl_avfx_surface_grass_light_celestial",
        "cl_avfx_surface_grass_light_celestial_strength",
        "cl_avfx_surface_grass_light_celestial_min_brightness",
        "cl_avfx_surface_grass_light_celestial_night_tint",
        "cl_avfx_surface_grass_light_flashlight",
        "cl_avfx_surface_grass_light_flashlight_strength",
        "cl_avfx_surface_grass_light_lightning",
        "cl_avfx_surface_grass_light_lightning_strength",
        "cl_avfx_surface_grass_light_dynamic",
        "cl_avfx_surface_grass_light_dynamic_strength",
        "cl_avfx_surface_grass_light_dynamic_color",
        "cl_avfx_surface_grass_light_emissive",
        "cl_avfx_surface_grass_light_emissive_strength",
        "cl_avfx_surface_grass_light_emissive_color",
        "cl_avfx_surface_grass_wind_angle", "cl_avfx_surface_grass_wind_strength",
        "cl_avfx_surface_grass_wind_speed", "cl_avfx_surface_grass_wind_turbulence",
        "cl_avfx_surface_grass_interaction", "cl_avfx_surface_grass_interact_player",
        "cl_avfx_surface_grass_interact_monsters", "cl_avfx_surface_grass_interact_players",
        "cl_avfx_surface_grass_interact_radius", "cl_avfx_surface_grass_interact_strength",
        "cl_avfx_surface_grass_interact_recovery", "cl_avfx_surface_grass_interact_max",
        NULL
    };
    for (int i = 0; names[i]; i++) {
        cvar_t *v = Cvar_FindVar(names[i]);
        if (v)
            Cvar_SetByVar(v, v->default_string, FROM_CODE);
    }
    Com_Printf("Q2PRO-X AVFX: Surface Objects controls reset to defaults.\n");
}

void CL_AVFX_SurfaceObjects_RegisterCommands(void)
{
    Cmd_AddCommand("avfx_surface_grass_info", so_info_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_objects", so_defaults_f);
}

void CL_AVFX_SurfaceObjects_RegisterCvars(void)
{
    CL_AVFX_Foliage_Register();
    cl_avfx_surface_grass_shadow_strength = Cvar_Get("cl_avfx_surface_grass_shadow_strength", "0", SO_FLAGS);
    cl_avfx_surface_objects = Cvar_Get("cl_avfx_surface_objects", "0", SO_FLAGS);
    cl_avfx_surface_grass = Cvar_Get("cl_avfx_surface_grass", "0", SO_FLAGS);
    cl_avfx_surface_grass_quality = Cvar_Get("cl_avfx_surface_grass_quality", "1", SO_FLAGS);
    cl_avfx_surface_grass_density = Cvar_Get("cl_avfx_surface_grass_density", "1.0", SO_FLAGS);
    cl_avfx_surface_grass_distance = Cvar_Get("cl_avfx_surface_grass_distance", "1400", SO_FLAGS);
    cl_avfx_surface_grass_lod = Cvar_Get("cl_avfx_surface_grass_lod", "1", SO_FLAGS);
    cl_avfx_surface_grass_max_instances = Cvar_Get("cl_avfx_surface_grass_max_instances", "24000", SO_FLAGS);
    cl_avfx_surface_grass_cell_size = Cvar_Get("cl_avfx_surface_grass_cell_size", "128", SO_FLAGS);
    cl_avfx_surface_grass_slope_max = Cvar_Get("cl_avfx_surface_grass_slope_max", "65", SO_FLAGS);
    cl_avfx_surface_grass_outdoor_only = Cvar_Get("cl_avfx_surface_grass_outdoor_only", "1", SO_FLAGS);
    cl_avfx_surface_grass_height = Cvar_Get("cl_avfx_surface_grass_height", "22", SO_FLAGS);
    cl_avfx_surface_grass_height_variation = Cvar_Get("cl_avfx_surface_grass_height_variation", "0.45", SO_FLAGS);
    cl_avfx_surface_grass_width = Cvar_Get("cl_avfx_surface_grass_width", "3.0", SO_FLAGS);
    cl_avfx_surface_grass_antialiasing = Cvar_Get("cl_avfx_surface_grass_antialiasing", "3", SO_FLAGS);
    cl_avfx_surface_grass_color_r = Cvar_Get("cl_avfx_surface_grass_color_r", "0.30", SO_FLAGS);
    cl_avfx_surface_grass_color_g = Cvar_Get("cl_avfx_surface_grass_color_g", "0.55", SO_FLAGS);
    cl_avfx_surface_grass_color_b = Cvar_Get("cl_avfx_surface_grass_color_b", "0.18", SO_FLAGS);
    cl_avfx_surface_grass_color_variation = Cvar_Get("cl_avfx_surface_grass_color_variation", "0.35", SO_FLAGS);
    cl_avfx_surface_grass_lighting = Cvar_Get("cl_avfx_surface_grass_lighting", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_static_strength = Cvar_Get("cl_avfx_surface_grass_light_static_strength", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_min_brightness = Cvar_Get("cl_avfx_surface_grass_light_min_brightness", "0.02", SO_FLAGS);
    cl_avfx_surface_grass_light_local_lift = Cvar_Get("cl_avfx_surface_grass_light_local_lift", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_celestial = Cvar_Get("cl_avfx_surface_grass_light_celestial", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_celestial_strength = Cvar_Get("cl_avfx_surface_grass_light_celestial_strength", "1.20", SO_FLAGS);
    cl_avfx_surface_grass_light_celestial_min_brightness = Cvar_Get("cl_avfx_surface_grass_light_celestial_min_brightness", "0.04", SO_FLAGS);
    cl_avfx_surface_grass_light_celestial_night_tint = Cvar_Get("cl_avfx_surface_grass_light_celestial_night_tint", "0.35", SO_FLAGS);
    cl_avfx_surface_grass_light_flashlight = Cvar_Get("cl_avfx_surface_grass_light_flashlight", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_flashlight_strength = Cvar_Get("cl_avfx_surface_grass_light_flashlight_strength", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_lightning = Cvar_Get("cl_avfx_surface_grass_light_lightning", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_lightning_strength = Cvar_Get("cl_avfx_surface_grass_light_lightning_strength", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_dynamic = Cvar_Get("cl_avfx_surface_grass_light_dynamic", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_dynamic_strength = Cvar_Get("cl_avfx_surface_grass_light_dynamic_strength", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_dynamic_color = Cvar_Get("cl_avfx_surface_grass_light_dynamic_color", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_emissive = Cvar_Get("cl_avfx_surface_grass_light_emissive", "1", SO_FLAGS);
    cl_avfx_surface_grass_light_emissive_strength = Cvar_Get("cl_avfx_surface_grass_light_emissive_strength", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_light_emissive_color = Cvar_Get("cl_avfx_surface_grass_light_emissive_color", "1.00", SO_FLAGS);
    cl_avfx_surface_grass_wind = Cvar_Get("cl_avfx_surface_grass_wind", "1", SO_FLAGS);
    cl_avfx_surface_grass_wind_angle = Cvar_Get("cl_avfx_surface_grass_wind_angle", "0", SO_FLAGS);
    cl_avfx_surface_grass_wind_strength = Cvar_Get("cl_avfx_surface_grass_wind_strength", "0.55", SO_FLAGS);
    cl_avfx_surface_grass_wind_speed = Cvar_Get("cl_avfx_surface_grass_wind_speed", "1.0", SO_FLAGS);
    cl_avfx_surface_grass_wind_turbulence = Cvar_Get("cl_avfx_surface_grass_wind_turbulence", "0.35", SO_FLAGS);
    cl_avfx_surface_grass_interaction = Cvar_Get("cl_avfx_surface_grass_interaction", "1", SO_FLAGS);
    cl_avfx_surface_grass_interact_player = Cvar_Get("cl_avfx_surface_grass_interact_player", "1", SO_FLAGS);
    cl_avfx_surface_grass_interact_monsters = Cvar_Get("cl_avfx_surface_grass_interact_monsters", "1", SO_FLAGS);
    cl_avfx_surface_grass_interact_players = Cvar_Get("cl_avfx_surface_grass_interact_players", "0", SO_FLAGS);
    cl_avfx_surface_grass_interact_radius = Cvar_Get("cl_avfx_surface_grass_interact_radius", "42", SO_FLAGS);
    cl_avfx_surface_grass_interact_strength = Cvar_Get("cl_avfx_surface_grass_interact_strength", "0.70", SO_FLAGS);
    cl_avfx_surface_grass_interact_recovery = Cvar_Get("cl_avfx_surface_grass_interact_recovery", "1.5", SO_FLAGS);
    cl_avfx_surface_grass_interact_max = Cvar_Get("cl_avfx_surface_grass_interact_max", "24", SO_FLAGS);

    /* Active interaction cell list (bounded by the largest profile bend cap). */
    so_active_cap = k_quality[3].bend_cells;
    so_active = Z_Malloc(sizeof(int) * so_active_cap);
    so_num_active = 0;
}
