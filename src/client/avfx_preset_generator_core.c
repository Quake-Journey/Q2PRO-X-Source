/*
 * Q2PRO-X 1.5 — AVFX Preset Generator, pure planner core.
 *
 * ENGINE-FREE by contract (see avfx_preset_generator_core.h): stdlib only,
 * no cvar layer, no I/O, no mutable globals.  Compiled twice — into the
 * client and into the standalone 10,000-seed planner harness.
 *
 * Design (TZ 2026-08-21 §4/§7/§8):
 *   - appearance data comes from accepted shipped presets, compressed as
 *     deltas against captured runtime defaults; the metal-ID extension
 *     comes from the complete covering recipe manifest;
 *   - a plan is layered: [chassis] -> [weather recipe] -> [identity extras]
 *     -> [air layer] -> [theme slices], later layers override earlier ones,
 *     then the layers are flattened into one duplicate-free ordered list;
 *   - all randomness is a local PCG32 stream seeded from the request; the
 *     same request+seed yields byte-identical assignments and hash;
 *   - selection is bounded: fixed pick counts, no unbounded rerolls.
 */

#include "avfx_preset_generator_core.h"
#include <stdlib.h>

#include <string.h>
#include <stdio.h>

typedef struct { const char *name; const char *value; } apg_kv_t;

typedef enum {
    APG_ROW_RECIPE,     /* full weather delta of one accepted tier preset */
    APG_ROW_CHASSIS,    /* global performance knobs of one tier (for ADM) */
    APG_ROW_SLICE,      /* family-scoped theme overlay */
} apg_row_kind_t;

typedef struct {
    apg_row_kind_t kind;
    const char *id;
    const char *identity;   /* recipes/chassis: rain|rainstorm|snow|adm */
    int tier;               /* recipes/chassis: exact tier; slices: -1 */
    int tier_min;
    int cost;
    int first, count;       /* range in apg_kv_pool */
    const char *source;     /* source cfg name (evidence) */
} apg_row_t;

/* Full-chaos data (generated): quantized bins, correlated palettes and the
 * driver->driven correlation caps.  Bin/tuple strings live in apg_bin_pool. */
typedef struct {
    const char *family;
    const char *name;
    int first, count;       /* bins in apg_bin_pool */
    int cost_weight;        /* plan cost += weight * bin_index when nonzero */
    int sig;                /* 1 = signature style axis: always assigned for an
                             * active family, prefers a non-default bin */
    int def_bin;            /* bin index of the registration default, or -1 */
} apg_domain_t;

typedef struct {
    const char *family;
    const char *name_r, *name_g, *name_b;   /* stable component cvar names */
    int first, count;       /* count tuples of 3 strings in apg_bin_pool */
    int sig;                /* 1 = signature palette (always, non-default) */
    int def_tuple;          /* tuple index of the registration default, or -1 */
    /* PO 2026-08-23 — "в хаосе должен быть ХАОС цвета": in FULL chaos every
     * RGB triple is rolled PER CHANNEL over this ladder, which spans the whole
     * guided range of the control.  The curated tuples above stay in use for
     * the frozen Reasonable path, which this change does not touch. */
    int chaos_first, chaos_count;
    /* Q2PRO-X 1.6 SPRGB-1: an ordinary-AVFX particle colour is inert unless
     * its own Custom toggle is on, so a palette that owns one names it here
     * and the planner sets it to 1 in the same assignment.  NULL for every
     * palette whose colour applies unconditionally. */
    const char *name_custom;
} apg_palette_t;

typedef struct {
    const char *driver;     /* top-half bin here ... */
    const char *driven;     /* ... caps this axis to its bottom half */
} apg_corr_t;

typedef struct {
    const char *master, *selector;
    const char *const *ids;
    int count, catalog_count;
} apg_material_extension_t;

#include "avfx_preset_generator_data.inc"

#define APG_ROWS ((int)(sizeof(apg_rows) / sizeof(apg_rows[0])))

/* ---------------------------------------------------------------- PCG32 -- */

typedef struct { uint64_t state, inc; } apg_pcg_t;

static uint32_t apg_pcg_next(apg_pcg_t *r)
{
    uint64_t old = r->state;
    r->state = old * 6364136223846793005ULL + r->inc;
    uint32_t xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    uint32_t rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((-(int32_t)rot) & 31));
}

static void apg_pcg_seed(apg_pcg_t *r, uint64_t seed)
{
    r->state = 0u;
    r->inc = (0xda3e39cb94b95bdbULL << 1u) | 1u;
    apg_pcg_next(r);
    r->state += seed;
    apg_pcg_next(r);
}

/* Unbiased bounded draw (Lemire-style rejection, bounded in practice). */
static uint32_t apg_pcg_below(apg_pcg_t *r, uint32_t bound)
{
    if (bound <= 1)
        return 0;
    uint32_t threshold = (uint32_t)(-(int32_t)bound) % bound;
    for (int i = 0; i < 64; i++) {
        uint32_t x = apg_pcg_next(r);
        if (x >= threshold)
            return x % bound;
    }
    return apg_pcg_next(r) % bound;   /* negligible bias fallback, bounded */
}

static bool apg_pcg_chance(apg_pcg_t *r, int percent)
{
    return (int)apg_pcg_below(r, 100) < percent;
}

/* ---------------------------------------------------------- exclusions -- */

static const char *const apg_excluded_prefixes[] = {
    "cl_avfx_surface_materials_drawing",
    "cl_avfx_surface_volumes",
    "cl_sp_avfx_",
    "cl_sp_monster_avfx_",
};

static const char *const apg_excluded_exact[] = {
    "cl_avfx_backend",
    "cl_avfx_weather_renderer",
    "cl_avfx_cpu_affinity",
    "cl_avfx_cpu_ecores",
    "cl_avfx_cpu_workers",
    "cl_avfx_competitive_limit",
    "cl_avfx_multiplayer",
    "cl_avfx_demo",
    "cl_avfx_overlay_path",
    "cl_avfx_no_contact_hurt_dmg",
    "cl_avfx_no_preset_bootstrap_mode",
    "cl_avfx_coverage_update_hz",
    "cl_avfx_global_disable",          /* global policy, never preset-owned */
};

bool APG_TopTierVolumeLodOff(int tier, const char *name, const char *value)
{
    return (tier == APG_TIER_ULTRA || tier == APG_TIER_EXTRA) && name && value
        && !strcmp(name, "cl_avfx_surface_volumes_lod") && !strcmp(value, "0");
}

bool APG_GeneratorExcludedName(const char *name)
{
    size_t i;
    if (!name)
        return true;
    for (i = 0; i < sizeof(apg_excluded_exact) / sizeof(apg_excluded_exact[0]); i++)
        if (!strcmp(name, apg_excluded_exact[i]))
            return true;
    for (i = 0; i < sizeof(apg_excluded_prefixes) / sizeof(apg_excluded_prefixes[0]); i++)
        if (!strncmp(name, apg_excluded_prefixes[i], strlen(apg_excluded_prefixes[i])))
            return true;
    return false;
}

/* PO quality correction (TZ 2026-08-22 §4) refined by the PO on 2026-08-23:
 * there are THREE reflection classes, not two.
 *
 *   MODEL reflections  — planar reflections of actual entities (players,
 *                        weapons, items, armor, ships...).  This is what the
 *                        PO's mandatory rule was always about: Ultra Quality
 *                        and Extra Quality only.
 *   SCENE / SSR        — screen-space reflection of the scene itself, plus the
 *                        liquid-warp parameters shared by both classes.  NOT
 *                        covered by that rule; governed by the tier policy
 *                        (Addendum 5: water SSR on from Quality upward).
 *   MIRROR SURFACES    — the separate Mirror Surfaces system, Extra only,
 *                        unchanged.
 */
static const char *const apg_model_refl_prefixes[] = {
    "cl_avfx_rain_puddle_model_reflection",
    "cl_avfx_water_model_reflection",
};

/* SSR plus the distort parameters, which warp whichever reflection is drawn
 * (source comment: "liquid-warp of BSP water reflections (SSR+model)") and are
 * inert when nothing reflects, so they follow the permissive class. */
static const char *const apg_scene_refl_prefixes[] = {
    "cl_avfx_rain_puddle_scene_reflection",
    "cl_avfx_rain_puddle_reflection_",
    "cl_avfx_water_scene_reflection",
    "cl_avfx_water_reflection_",
};

bool APG_ModelReflectionName(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof(apg_model_refl_prefixes) / sizeof(apg_model_refl_prefixes[0]); i++)
        if (!strncmp(name, apg_model_refl_prefixes[i], strlen(apg_model_refl_prefixes[i])))
            return true;
    return false;
}

bool APG_SceneReflectionName(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof(apg_scene_refl_prefixes) / sizeof(apg_scene_refl_prefixes[0]); i++)
        if (!strncmp(name, apg_scene_refl_prefixes[i], strlen(apg_scene_refl_prefixes[i])))
            return true;
    return false;
}

bool APG_OrdinaryReflectionName(const char *name)
{
    return APG_ModelReflectionName(name) || APG_SceneReflectionName(name);
}

bool APG_MirrorSurfaceName(const char *name)
{
    return !strncmp(name, "cl_avfx_surface_mirror", 22);
}

bool APG_ReflectionName(const char *name)
{
    return APG_OrdinaryReflectionName(name) || APG_MirrorSurfaceName(name);
}

/* --------------------------------------------------------------- budget -- */

/* Curated per-tier slice budgets (§8 envelopes): monotonically expanding. */
static const int apg_tier_budget[APG_TIER_COUNT] = { 15, 30, 60, 100, 160, 250 };

int APG_TierBudget(int tier)
{
    if (tier < 0 || tier >= APG_TIER_COUNT)
        return 0;
    return apg_tier_budget[tier];
}

/* ------------------------------------------------------------- catalog -- */

int APG_CatalogRowCount(void) { return APG_ROWS; }
const char *APG_CatalogRowId(int index)
{ return (index >= 0 && index < APG_ROWS) ? apg_rows[index].id : NULL; }
const char *APG_CatalogRowSource(int index)
{ return (index >= 0 && index < APG_ROWS) ? apg_rows[index].source : NULL; }
int APG_CatalogRowTierMin(int index)
{ return (index >= 0 && index < APG_ROWS) ? apg_rows[index].tier_min : -1; }
int APG_CatalogRowCost(int index)
{ return (index >= 0 && index < APG_ROWS) ? apg_rows[index].cost : -1; }
const char *APG_DataManifest(void) { return APG_DATA_MANIFEST; }

static const apg_row_t *apg_find_row(apg_row_kind_t kind,
                                     const char *identity, int tier)
{
    int i;
    for (i = 0; i < APG_ROWS; i++)
        if (apg_rows[i].kind == kind && apg_rows[i].tier == tier
            && !strcmp(apg_rows[i].identity, identity))
            return &apg_rows[i];
    return NULL;
}

static const apg_row_t *apg_find_slice(const char *id)
{
    int i;
    for (i = 0; i < APG_ROWS; i++)
        if (apg_rows[i].kind == APG_ROW_SLICE && !strcmp(apg_rows[i].id, id))
            return &apg_rows[i];
    return NULL;
}

/* -------------------------------------------------------------- layers -- */

typedef struct {
    int         count;
    const char *names[APG_PLAN_MAX_ASSIGN];
    const char *values[APG_PLAN_MAX_ASSIGN];
} apg_accum_t;

static bool apg_accum_put(apg_accum_t *a, const char *name, const char *value)
{
    int i;
    for (i = 0; i < a->count; i++) {
        if (!strcmp(a->names[i], name)) {
            a->values[i] = value;      /* later layer overrides, keeps order */
            return true;
        }
    }
    if (a->count >= APG_PLAN_MAX_ASSIGN)
        return false;
    a->names[a->count] = name;
    a->values[a->count] = value;
    a->count++;
    return true;
}

static const char *apg_accum_value_(const apg_accum_t *a, const char *name)
{
    for (int i = 0; i < a->count; i++)
        if (!strcmp(a->names[i], name))
            return a->values[i];
    return "0";     /* both the material parent and layer masters default off */
}

/* PO 2026-09-05: both modes must reach every accepted metal recipe. This is
 * a categorical extension, not a re-roll of density/tint/quality or a new
 * family. Independent per-layer PCG streams leave all previous scene choices
 * untouched. The category gets its catalog share (32/160 today), so adding
 * 32 recipes does not drown the small curated legacy pool. No new shader key,
 * draw, reflection toggle or tier cost is introduced by selecting a recipe. */
static bool apg_extend_coverings_(const apg_request_t *req, apg_accum_t *acc)
{
    if (!strcmp(apg_accum_value_(acc, "cl_avfx_surface_materials"), "0"))
        return true;
    for (int side = 0; side < (int)(sizeof(apg_material_extensions)
                                   / sizeof(apg_material_extensions[0])); side++) {
        const apg_material_extension_t *ext = &apg_material_extensions[side];
        if (!strcmp(apg_accum_value_(acc, ext->master), "0"))
            continue;
        apg_pcg_t rng;
        apg_pcg_seed(&rng, req->seed ^ (0x4d4554414c464c52ULL
                                      + (uint64_t)side * 0x9e3779b97f4a7c15ULL));
        if ((int)apg_pcg_below(&rng, (uint32_t)ext->catalog_count) >= ext->count)
            continue;
        const char *id = ext->ids[apg_pcg_below(&rng, (uint32_t)ext->count)];
        if (!apg_accum_put(acc, ext->selector, id))
            return false;
    }
    return true;
}

static bool apg_accum_row(apg_accum_t *a, const apg_row_t *row)
{
    int i;
    for (i = 0; i < row->count; i++)
        if (!apg_accum_put(a, apg_kv_pool[row->first + i].name,
                           apg_kv_pool[row->first + i].value))
            return false;
    return true;
}

/* ---------------------------------------------------------------- hash -- */

static uint64_t apg_fnv1a(uint64_t h, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t apg_plan_hash(const apg_plan_t *plan)
{
    uint64_t h = 1469598103934665603ULL;
    int i;
    h = apg_fnv1a(h, &plan->tier, sizeof(plan->tier));
    h = apg_fnv1a(h, &plan->profile, sizeof(plan->profile));
    h = apg_fnv1a(h, &plan->air, sizeof(plan->air));
    for (i = 0; i < plan->assign_count; i++) {
        h = apg_fnv1a(h, plan->names[i], strlen(plan->names[i]) + 1);
        h = apg_fnv1a(h, plan->values[i], strlen(plan->values[i]) + 1);
    }
    return h;
}

/* ---------------------------------------------------------- validation -- */

static void apg_seterr(char *err, size_t size, const char *msg)
{
    if (err && size) {
        strncpy(err, msg, size - 1);
        err[size - 1] = 0;
    }
}

bool APG_ValidatePlan(const apg_plan_t *plan, char *err, size_t err_size)
{
    int i, j;

    if (!plan)
        { apg_seterr(err, err_size, "null plan"); return false; }
    if (plan->tier < 0 || plan->tier >= APG_TIER_COUNT)
        { apg_seterr(err, err_size, "tier out of range"); return false; }
    if (plan->profile < APG_ID_OFF || plan->profile > APG_ID_MIST)
        { apg_seterr(err, err_size, "profile out of range"); return false; }
    if (plan->air < 0 || plan->air > 3)
        { apg_seterr(err, err_size, "air out of range"); return false; }

    /* §3.3 matrix: air off when primary off; air never duplicates primary. */
    if (plan->profile == APG_ID_OFF && plan->air != 0)
        { apg_seterr(err, err_size, "air layer with primary off"); return false; }
    if (plan->air != 0 && (plan->air + 2) == plan->profile)
        { apg_seterr(err, err_size, "air duplicates primary identity"); return false; }

    if (plan->assign_count < 0 || plan->assign_count > APG_PLAN_MAX_ASSIGN)
        { apg_seterr(err, err_size, "assignment count out of range"); return false; }

    for (i = 0; i < plan->assign_count; i++) {
        const char *n = plan->names[i];
        if (!n || !plan->values[i])
            { apg_seterr(err, err_size, "null assignment"); return false; }
        if (APG_GeneratorExcludedName(n)
            && !APG_TopTierVolumeLodOff(plan->tier, n, plan->values[i]))
            { apg_seterr(err, err_size, "excluded family name in plan"); return false; }
        /* PO reflection matrix, as corrected by the PO on 2026-08-23:
         * Mirror Surfaces strictly Extra (unchanged); MODEL reflections Ultra
         * and Extra; SSR / scene reflections are NOT in that rule and are
         * governed by the tier policy instead. */
        if (APG_MirrorSurfaceName(n) && strcmp(plan->values[i], "0")
            && plan->tier != APG_TIER_EXTRA)
            { apg_seterr(err, err_size, "Mirror Surfaces enabled below Extra"); return false; }
        if (APG_ModelReflectionName(n) && strcmp(plan->values[i], "0")
            && plan->tier < APG_TIER_ULTRA)
            { apg_seterr(err, err_size, "model reflection enabled below Ultra"); return false; }
        for (j = i + 1; j < plan->assign_count; j++)
            if (!strcmp(n, plan->names[j]))
                { apg_seterr(err, err_size, "duplicate assignment"); return false; }
    }

    if (plan->cost_total > plan->cost_budget)
        { apg_seterr(err, err_size, "cost exceeds tier budget"); return false; }

    return true;
}

/* ------------------------------------------------------------ planning -- */

/* Static literals for identity/air assignments (stable pointers). */
static const char *const apg_digit[6] = { "0", "1", "2", "3", "4", "5" };

/* Random primary identity weights, percent (curated; Off kept small so a
 * random press usually yields visible weather; §7 empty rule still adds a
 * sky/surface theme when Off wins). */
static const int apg_profile_weights[6] = {
    /* off */ 8, /* rain */ 24, /* snow */ 24, /* ash */ 15, /* dust */ 14,
    /* mist */ 15
};

/* Storm chance for a random/fixed Rain primary, percent per tier. */
static const int apg_storm_chance[APG_TIER_COUNT] = { 25, 30, 35, 40, 45, 45 };

/* Inclusion chance per optional family, percent per tier. */
static const int apg_sky_chance[APG_TIER_COUNT]     = { 45, 55, 65, 70, 75, 80 };
static const int apg_clouds_chance[APG_TIER_COUNT]  = {  0,  0, 35, 45, 55, 60 };
static const int apg_surface_chance[APG_TIER_COUNT] = {  0, 25, 45, 55, 65, 70 };
static const int apg_bh_chance[APG_TIER_COUNT]      = {  0,  0,  0,  0, 25, 30 };
static const int apg_refl_chance[APG_TIER_COUNT]    = {  0,  0,  0,  0,  0, 45 };
static const int apg_adm_palette_chance = 50;

/* Candidate slice ids per family group (order is selection-stable). */
static const char *const apg_sky_slices[] = {
    "sky_stars", "sky_stars_moon", "sky_full_space", "sky_foggy_space",
    "sky_blue_nebula", "sky_sunny", "sky_red_space", "sky_green_space",
    "sky_mystic",
};
static const char *const apg_cloud_slices[] = {
    "clouds_summer", "clouds_grass_house", "clouds_godrays_haze",
};
static const char *const apg_surface_slices[] = {
    "surf_grass_cosmos", "surf_grass_house", "surf_weathered", "surf_ancient",
    "surf_serpent", "surf_egyptian", "surf_frost", "surf_brick_mayhem",
    "surf_curvy_brick", "surf_acid_brick", "surf_wet_spiders", "surf_fantasy",
    "surf_living_world",
};
static const char *const apg_adm_slices[] = { "adm_cold_ash", "adm_haze" };

/* Pick one eligible slice from a candidate list under the remaining budget.
 * Bounded: one uniform draw over the eligible subset, no rerolls. */
static const apg_row_t *apg_pick_slice(apg_pcg_t *rng,
                                       const char *const *ids, int id_count,
                                       int tier, int budget_left)
{
    const apg_row_t *eligible[32];
    int n = 0, i;
    for (i = 0; i < id_count && n < 32; i++) {
        const apg_row_t *row = apg_find_slice(ids[i]);
        if (!row)
            continue;
        if (tier < row->tier_min)
            continue;
        if (row->cost > budget_left)
            continue;
        eligible[n++] = row;
    }
    if (!n)
        return NULL;
    return eligible[apg_pcg_below(rng, (uint32_t)n)];
}

static bool apg_take(apg_plan_t *plan, apg_accum_t *acc,
                     const apg_row_t *row)
{
    if (!row)
        return true;
    if (!apg_accum_row(acc, row))
        return false;
    if (plan->pick_count < APG_PLAN_MAX_PICKS)
        plan->pick_ids[plan->pick_count++] = row->id;
    plan->cost_total += row->cost;
    return true;
}

/* The ACCEPTED first-generator planning path, frozen as Reasonable mode.
 * Its PCG draw sequence must never change: the committed golden vectors
 * (tools/data/avfx_generator_golden_reasonable.txt) pin every plan it can
 * produce, except the explicit material-ID-only metal extension at flatten
 * (PO 2026-09-05) and the final Extra Ultra-quality policy (PO 2026-09-07).
 * The original golden corpus remains unchanged; its check permits only
 * those exact deltas. It reads tier/profile_sel/air_sel/seed. */
/* Binding PO tier policies (Codex addenda 1-5, 2026-08-23).  Shared by BOTH
 * plan builders: the addenda bind Full chaos AND Reasonable, so the frozen
 * legacy path applies them too — its golden corpus is re-pinned once by this
 * deliberate, reviewed policy change.  Runs LAST in each builder so it also
 * overwrites values inherited from an earlier higher-tier generation. */
/* Surface coverage zone (PO 2026-08-23).  "Полное" drives every surface
 * material that HAS a coverage amount to full, so a generated level reads as
 * properly finished instead of patchy.  The two coverings layers additionally
 * get the Uniform distribution, because a non-uniform layout is by definition
 * a partial field — with a band or island mode "full" would not be full.
 *
 * Deliberately NOT touched, per the PO: crawlers (Живность) and wall-water
 * runoff (Стекание воды) keep exactly the behaviour they have today, and
 * Surface Drawings never take part in generation at all. */
static void apg_apply_coverage_zone_(const apg_request_t *req, apg_accum_t *acc,
                                     const bool matv[APG_MATV_COUNT],
                                     bool coverings_active)
{
    if (req->coverage_sel != APG_COVERAGE_FULL)
        return;
    if (matv[APG_MATV_MOLD])
        apg_accum_put(acc, "cl_avfx_surface_materials_mold_coverage", "1");
    if (matv[APG_MATV_BRICK])
        apg_accum_put(acc, "cl_avfx_surface_materials_brick_coverage", "1");
    if (matv[APG_MATV_GREENERY])
        apg_accum_put(acc, "cl_avfx_surface_materials_greenery_coverage", "1");
    if (matv[APG_MATV_CRACKS])
        apg_accum_put(acc, "cl_avfx_surface_materials_cracks_density", "1");
    if (coverings_active) {
        apg_accum_put(acc, "cl_avfx_surface_materials_floor_surfaces_coverage", "1");
        apg_accum_put(acc, "cl_avfx_surface_materials_floor_surfaces_distribution", "0");
        apg_accum_put(acc, "cl_avfx_surface_materials_wall_surfaces_coverage", "1");
        apg_accum_put(acc, "cl_avfx_surface_materials_wall_surfaces_distribution", "0");
    }
}

static bool apg_apply_tier_policies_(const apg_request_t *req,
                                     apg_accum_t *acc, apg_pcg_t *rng,
                                     bool brick_active)
{

    const int tier = req->tier;
    const bool q_up = tier >= APG_TIER_QUALITY;      /* Quality and above */
    const bool uq_up = tier >= APG_TIER_ULTRA;       /* Ultra Quality up  */
    const bool bal_up = tier >= APG_TIER_BALANCED;   /* Balanced and up   */

    /* Addendum 1 — Brick geometry is an Extra-only cost.  Extra may pick
     * ANY valid value in [0,1] including fractions; every lower tier is
     * pinned to exactly 0 while Brick itself stays available. */
    if (tier != APG_TIER_EXTRA) {
        apg_accum_put(acc, "cl_avfx_surface_materials_brick_geometry", "0");
    } else if (brick_active) {
        static const char *const bg[8] = {
            "0", "0.15", "0.3", "0.45", "0.6", "0.75", "0.9", "1"
        };
        apg_accum_put(acc, "cl_avfx_surface_materials_brick_geometry",
                      bg[apg_pcg_below(rng, 8)]);
    }

    /* Addendum 2 — God Rays only from Quality upward.  Below it every
     * generator-owned enabling master is forced off; numeric tuning may
     * stay but must not activate rendering. */
    if (!q_up) {
        apg_accum_put(acc, "cl_avfx_sun_godrays", "0");
        apg_accum_put(acc, "cl_avfx_sun_godrays_cloud_beams", "0");
        apg_accum_put(acc, "cl_avfx_stars_bg_godrays", "0");
        apg_accum_put(acc, "cl_avfx_stars_real_godrays", "0");
        apg_accum_put(acc, "cl_avfx_blackhole_godrays", "0");
    }

    /* Addendum 3 — Volumetric Fog: master off below Balanced; render
     * scale and steps capped below Ultra Quality even where the master
     * is already off (a later lower-tier plan must not keep the budget). */
    if (!bal_up)
        apg_accum_put(acc, "cl_avfx_volfog", "0");
    if (!uq_up) {
        apg_accum_put(acc, "cl_avfx_volfog_render_scale", "0.5");
        apg_accum_put(acc, "cl_avfx_volfog_steps", "8");
    }

    /* Addendum 4 — Volumetric Clouds: same shape, steps cap 10. */
    if (!bal_up)
        apg_accum_put(acc, "cl_avfx_volclouds", "0");
    if (!uq_up) {
        apg_accum_put(acc, "cl_avfx_volclouds_render_scale", "0.5");
        apg_accum_put(acc, "cl_avfx_volclouds_steps", "10");
    }

    /* Addendum 5 — Water: the master is ON at every tier.  From Quality
     * upward the realistic water stack is mandatory; below it realistic
     * stays random and quality/reflection keep their tier policy. */
    apg_accum_put(acc, "cl_avfx_water", "1");
    if (q_up) {
        apg_accum_put(acc, "cl_avfx_water_realistic", "1");
        apg_accum_put(acc, "cl_avfx_water_quality", "2");
        /* PO 2026-08-23: the earlier mandatory reflection rule covers MODEL
         * reflections only, never SSR, so Addendum 5 applies as written —
         * water SSR is on from Quality upward.  Mirror Surfaces stay Extra
         * and model reflections stay Ultra+; both are enforced by the plan
         * validator. */
        apg_accum_put(acc, "cl_avfx_water_scene_reflection", "1");
    }
    return q_up;   /* water SSR is on exactly from Quality upward */
}

/* PO 2026-09-07: Extra uses Ultra quality; Ultra uses Quality/High
 * for its active families. Both tiers disable every distance LOD switch.
 * Apply AFTER all recipes, chaos and presence overrides
 * in both builders. No RNG draws or master changes: participation and style
 * keep their existing decisions. Families without an Ultra enum use their
 * highest existing level (weather/water/snow High, 3D flakes Rich).
 *
 * Mirrors are limited to floors/up-facing slopes and Ultra's bounded planar
 * budget; a recipe must never restore walls or unlimited Extra captures. */
static bool apg_apply_top_tier_quality_(const apg_request_t *req, apg_accum_t *acc)
{
    static const struct {
        const char *master;
        const char *name;
        const char *extra_value;
        const char *ultra_value;
    } levels[] = {
        { "cl_avfx_surface_materials", "cl_avfx_surface_materials_quality", "3", "2" },
        { "cl_avfx_surface_grass", "cl_avfx_surface_grass_quality", "3", "2" },
        { "cl_avfx_volfog", "cl_avfx_volfog_quality", "2", "1" },
        { "cl_avfx_volclouds", "cl_avfx_volclouds_quality", "2", "1" },
        { "cl_avfx_blackhole", "cl_avfx_blackhole_quality", "3", "2" },
        { "cl_avfx_blackhole", "cl_avfx_blackhole_consumption_quality", "3", "2" },
        { "cl_avfx_water_model_reflection", "cl_avfx_water_model_reflection_quality", "3", "2" },
        { "cl_avfx_rain_puddle_scene_reflection", "cl_avfx_rain_puddle_scene_reflection_quality", "3", "2" },
        { "cl_avfx_surface_mirror", "cl_avfx_surface_mirror_walls", "0", "0" },
        { "cl_avfx_surface_mirror", "cl_avfx_surface_mirror_floors", "1", "1" },
        { "cl_avfx_surface_mirror", "cl_avfx_surface_mirror_scene_reflection_quality", "3", "2" },
    };
    if (req->tier != APG_TIER_EXTRA && req->tier != APG_TIER_ULTRA)
        return true;
    for (int i = 0; i < (int)(sizeof(levels) / sizeof(levels[0])); i++) {
        if (atoi(apg_accum_value_(acc, levels[i].master)) != 0
            && !apg_accum_put(acc, levels[i].name,
                              req->tier == APG_TIER_EXTRA ? levels[i].extra_value : levels[i].ultra_value))
            return false;
    }
    if (atoi(apg_accum_value_(acc, "cl_avfx_preset")) == APG_ID_SNOW
        && (!apg_accum_put(acc, "cl_avfx_snow_gpu_quality", "2")
            || !apg_accum_put(acc, "cl_avfx_snow_flakes_3d_quality", "3")))
        return false;
    /* Final unconditional writes also clear stale values of unselected
     * effects. Runoff Full=0; volumes Off=0. Distance fields stay inert. */
    return apg_accum_put(acc, "cl_avfx_quality", "2")
        && apg_accum_put(acc, "cl_avfx_render_lod", "0")
        && apg_accum_put(acc, "cl_avfx_surface_grass_lod", "0")
        && apg_accum_put(acc, "cl_avfx_rain_puddle_runoff_lod", "0")
        && apg_accum_put(acc, "cl_avfx_surface_volumes_lod", "0");
}

#include "avfx_generator_objects.inc"

/* Surface-object contact and flashlight shadows share one strength. Keep
 * expensive casters out of lower tiers, even when a recipe carries a value.
 * A separate stream preserves all existing family/style choices. */
static bool apg_apply_object_shadows_(const apg_request_t *req, apg_accum_t *acc)
{
    static const char *masters[] = {
        "cl_avfx_surface_grass", "cl_avfx_surface_ivy",
        "cl_avfx_surface_ferns", "cl_avfx_surface_rubble"
    };
    static const char *strengths[] = {
        "cl_avfx_surface_grass_shadow_strength", "cl_avfx_surface_ivy_shadow_strength",
        "cl_avfx_surface_ferns_shadow_strength", "cl_avfx_surface_rubble_shadow_strength"
    };
    static const char *values[] = { "0.15", "0.25", "0.35", "0.45", "0.55", "0.65", "0.75", "0.85" };
    apg_pcg_t rng;
    apg_pcg_seed(&rng, req->seed ^ 0x534841444F574F42ULL);
    for (int i = 0; i < 4; i++) {
        const char *value = "0";
        if (req->tier >= APG_TIER_QUALITY
            && atoi(apg_accum_value_(acc, "cl_avfx_surface_objects")) != 0
            && atoi(apg_accum_value_(acc, masters[i])) != 0)
            value = values[apg_pcg_below(&rng, 8)];
        if (!apg_accum_put(acc, strengths[i], value))
            return false;
    }
    return true;
}

static apg_result_t apg_build_reasonable_legacy_(const apg_request_t *req,
                                                 apg_plan_t *plan)
{
    apg_pcg_t rng;
    apg_accum_t acc;
    int i;

    if (!plan)
        return APG_ERR_BAD_REQUEST;
    memset(plan, 0, sizeof(*plan));
    if (!req || req->tier < 0 || req->tier >= APG_TIER_COUNT
        || req->profile_sel < 0 || req->profile_sel >= APG_PROFILE_SEL_COUNT
        || req->air_sel < 0 || req->air_sel >= APG_AIR_SEL_COUNT) {
        apg_seterr(plan->err, sizeof(plan->err), "request out of range");
        return APG_ERR_BAD_REQUEST;
    }

    plan->tier = req->tier;
    plan->seed = req->seed;
    plan->cost_budget = apg_tier_budget[req->tier];
    apg_pcg_seed(&rng, req->seed);
    memset(&acc, 0, sizeof(acc));

    /* 1. resolve the primary identity (fixed choices honored exactly). */
    if (req->profile_sel == APG_PROFILE_RANDOM) {
        int total = 0, draw, k;
        for (k = 0; k < 6; k++)
            total += apg_profile_weights[k];
        draw = (int)apg_pcg_below(&rng, (uint32_t)total);
        for (k = 0; k < 6; k++) {
            draw -= apg_profile_weights[k];
            if (draw < 0)
                break;
        }
        plan->profile = k;
    } else {
        plan->profile = req->profile_sel - 1;   /* OFF..MIST -> 0..5 */
    }

    /* 2. §3.3: refuse an explicitly impossible fixed pair, changing nothing. */
    if (req->air_sel != APG_AIR_RANDOM) {
        int fixed_air = req->air_sel - 1;       /* 0=off 1=ash 2=dust 3=mist */
        if (fixed_air != 0 && req->profile_sel == APG_PROFILE_OFF) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible pair: main Off with a fixed air impurity");
            return APG_ERR_IMPOSSIBLE_PAIR;
        }
        if (fixed_air != 0 && (fixed_air + 2) == plan->profile
            && req->profile_sel != APG_PROFILE_RANDOM) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible pair: air impurity equals the fixed main profile");
            return APG_ERR_IMPOSSIBLE_PAIR;
        }
        plan->air = fixed_air;
        /* fixed air over a RANDOM primary that collided: reroll the primary
         * away from the duplicate, bounded to the 5 remaining identities. */
        if (plan->air != 0 && (plan->air + 2) == plan->profile) {
            static const int alts[4][5] = {
                /* ash  */ { APG_ID_OFF, APG_ID_RAIN, APG_ID_SNOW, APG_ID_DUST, APG_ID_MIST },
                /* dust */ { APG_ID_OFF, APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_MIST },
                /* mist */ { APG_ID_OFF, APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_DUST },
                { 0, 0, 0, 0, 0 }
            };
            const int *alt = alts[plan->air - 1];
            plan->profile = alt[apg_pcg_below(&rng, 5)];
        }
        if (plan->air != 0 && plan->profile == APG_ID_OFF && req->profile_sel == APG_PROFILE_RANDOM) {
            /* random primary resolved Off under a fixed non-off air: the
             * engine would not emit the layer; honor the fixed choice by
             * moving the primary to a real identity (bounded single draw
             * over the four non-off, non-duplicate identities). */
            static const int alts2[3][4] = {
                /* ash  */ { APG_ID_RAIN, APG_ID_SNOW, APG_ID_DUST, APG_ID_MIST },
                /* dust */ { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_MIST },
                /* mist */ { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_DUST },
            };
            plan->profile = alts2[plan->air - 1][apg_pcg_below(&rng, 4)];
        }
    } else {
        /* random air: Off when primary Off; else Off or a non-duplicate
         * impurity — one bounded draw over the explicit candidate set. */
        if (plan->profile == APG_ID_OFF) {
            plan->air = 0;
        } else {
            /* Off twice + up to three non-duplicate impurities = max 5. */
            int cands[5], n = 0, a;
            cands[n++] = 0;                    /* Off is always a candidate */
            cands[n++] = 0;                    /* double weight for Off */
            for (a = 1; a <= 3; a++)
                if ((a + 2) != plan->profile)
                    cands[n++] = a;
            plan->air = cands[apg_pcg_below(&rng, (uint32_t)n)];
        }
    }

    /* 3. weather base layer. */
    plan->storm = false;
    if (plan->profile == APG_ID_RAIN
        && apg_pcg_chance(&rng, apg_storm_chance[plan->tier])) {
        plan->storm = true;
    }
    {
        const apg_row_t *base = NULL;
        if (plan->profile == APG_ID_RAIN)
            base = apg_find_row(APG_ROW_RECIPE,
                                plan->storm ? "rainstorm" : "rain", plan->tier);
        else if (plan->profile == APG_ID_SNOW)
            base = apg_find_row(APG_ROW_RECIPE, "snow", plan->tier);
        else
            base = apg_find_row(APG_ROW_CHASSIS, "adm", plan->tier);
        if (!base) {
            apg_seterr(plan->err, sizeof(plan->err), "missing base recipe row");
            return APG_ERR_VALIDATION;
        }
        if (!apg_take(plan, &acc, base)) {
            apg_seterr(plan->err, sizeof(plan->err), "plan overflow");
            return APG_ERR_VALIDATION;
        }
    }

    /* identity + air assignments override whatever the base carried. */
    apg_accum_put(&acc, "cl_avfx_preset", apg_digit[plan->profile]);
    apg_accum_put(&acc, "cl_avfx_air_profile", apg_digit[plan->air]);

    /* ADM aesthetic palette (identity variants use accepted palettes). */
    if (plan->profile >= APG_ID_ASH && plan->profile <= APG_ID_MIST
        && apg_pcg_chance(&rng, apg_adm_palette_chance)) {
        const apg_row_t *pal = apg_pick_slice(&rng, apg_adm_slices,
                                              (int)(sizeof(apg_adm_slices) / sizeof(apg_adm_slices[0])),
                                              plan->tier,
                                              plan->cost_budget - plan->cost_total);
        if (pal && !apg_take(plan, &acc, pal)) {
            apg_seterr(plan->err, sizeof(plan->err), "plan overflow");
            return APG_ERR_VALIDATION;
        }
    }

    /* 4. optional theme families (each at most once, budget-bounded). */
    {
        const apg_row_t *sky = NULL, *clouds = NULL, *surf = NULL;
        if (apg_pcg_chance(&rng, apg_sky_chance[plan->tier]))
            sky = apg_pick_slice(&rng, apg_sky_slices,
                                 (int)(sizeof(apg_sky_slices) / sizeof(apg_sky_slices[0])),
                                 plan->tier, plan->cost_budget - plan->cost_total);
        if (!apg_take(plan, &acc, sky))
            goto overflow;

        if (apg_pcg_chance(&rng, apg_clouds_chance[plan->tier]))
            clouds = apg_pick_slice(&rng, apg_cloud_slices,
                                    (int)(sizeof(apg_cloud_slices) / sizeof(apg_cloud_slices[0])),
                                    plan->tier, plan->cost_budget - plan->cost_total);
        if (!apg_take(plan, &acc, clouds))
            goto overflow;

        if (apg_pcg_chance(&rng, apg_surface_chance[plan->tier]))
            surf = apg_pick_slice(&rng, apg_surface_slices,
                                  (int)(sizeof(apg_surface_slices) / sizeof(apg_surface_slices[0])),
                                  plan->tier, plan->cost_budget - plan->cost_total);
        if (!apg_take(plan, &acc, surf))
            goto overflow;

        /* black hole rides on a chosen sky theme only (needs a sky scene). */
        if (sky && apg_pcg_chance(&rng, apg_bh_chance[plan->tier])) {
            const apg_row_t *bh = apg_find_slice("black_hole");
            if (bh && plan->tier >= bh->tier_min
                && bh->cost <= plan->cost_budget - plan->cost_total) {
                if (!apg_take(plan, &acc, bh))
                    goto overflow;
            }
        }

        /* reflections: exactly Extra Quality only (§8). */
        if (plan->tier == APG_TIER_EXTRA
            && apg_pcg_chance(&rng, apg_refl_chance[plan->tier])) {
            const apg_row_t *refl = apg_find_slice("refl_mirror_hell");
            if (refl && refl->cost <= plan->cost_budget - plan->cost_total) {
                if (!apg_take(plan, &acc, refl))
                    goto overflow;
            }
        }

        /* §7 empty rule: a random Off primary without any theme would be a
         * statistically empty scene — force the cheapest eligible sky theme. */
        if (plan->profile == APG_ID_OFF && !sky && !clouds && !surf) {
            const apg_row_t *cheapest = NULL;
            int k;
            for (k = 0; k < (int)(sizeof(apg_sky_slices) / sizeof(apg_sky_slices[0])); k++) {
                const apg_row_t *row = apg_find_slice(apg_sky_slices[k]);
                if (!row || plan->tier < row->tier_min)
                    continue;
                if (row->cost > plan->cost_budget - plan->cost_total)
                    continue;
                if (!cheapest || row->cost < cheapest->cost)
                    cheapest = row;
            }
            if (!cheapest) {
                apg_seterr(plan->err, sizeof(plan->err),
                           "no eligible sky theme for empty-plan rule");
                return APG_ERR_VALIDATION;
            }
            if (!apg_take(plan, &acc, cheapest))
                goto overflow;
        }
    }

    /* 5. flatten (already duplicate-free by accumulation). */
    plan->refl_ssr = apg_apply_tier_policies_(req, &acc, &rng, true);
    {
        bool all[APG_MATV_COUNT];
        int mi;
        for (mi = 0; mi < APG_MATV_COUNT; mi++)
            all[mi] = true;
        apg_apply_coverage_zone_(req, &acc, all, true);
    }
    plan->coverage_full = (req->coverage_sel == APG_COVERAGE_FULL);

    if (!apg_extend_coverings_(req, &acc)
        || !apg_apply_surface_objects_(req, &acc)
        || !apg_apply_top_tier_quality_(req, &acc)
        || !apg_apply_object_shadows_(req, &acc)
        || !apg_accum_put(&acc, "cl_avfx_rain_puddle_surface_objects",
                          req->tier >= APG_TIER_ULTRA ? "1" : "0"))
        goto overflow;
    plan->surf_grass = atoi(apg_accum_value_(&acc, "cl_avfx_surface_grass")) != 0;
    plan->assign_count = acc.count;
    for (i = 0; i < acc.count; i++) {
        plan->names[i] = acc.names[i];
        plan->values[i] = acc.values[i];
    }

    plan->hash = apg_plan_hash(plan);

    if (!APG_ValidatePlan(plan, plan->err, sizeof(plan->err))) {
        plan->assign_count = 0;
        return APG_ERR_VALIDATION;
    }
    return APG_OK;

overflow:
    apg_seterr(plan->err, sizeof(plan->err), "plan overflow");
    plan->assign_count = 0;
    return APG_ERR_VALIDATION;
}

/* ======================================================================= */
/*  Full Chaos v2 (TZ 2026-08-22)                                          */
/* ======================================================================= */

#define APG_DOMAINS ((int)(sizeof(apg_domains) / sizeof(apg_domains[0])))
#define APG_PALETTES ((int)(sizeof(apg_palettes) / sizeof(apg_palettes[0])))
#define APG_KVS      ((int)(sizeof(apg_kv_pool) / sizeof(apg_kv_pool[0])))
#define APG_CORRS ((int)(sizeof(apg_correlations) / sizeof(apg_correlations[0])))

int APG_DomainCount(void) { return APG_DOMAINS; }
const char *APG_DomainFamily(int i)
{ return (i >= 0 && i < APG_DOMAINS) ? apg_domains[i].family : NULL; }
const char *APG_DomainName(int i)
{ return (i >= 0 && i < APG_DOMAINS) ? apg_domains[i].name : NULL; }
int APG_DomainBinCount(int i)
{ return (i >= 0 && i < APG_DOMAINS) ? apg_domains[i].count : 0; }
const char *APG_DomainBin(int i, int bin)
{
    if (i < 0 || i >= APG_DOMAINS || bin < 0 || bin >= apg_domains[i].count)
        return NULL;
    return apg_bin_pool[apg_domains[i].first + bin];
}
int APG_DomainSig(int i)
{ return (i >= 0 && i < APG_DOMAINS) ? apg_domains[i].sig : 0; }
int APG_DomainDefBin(int i)
{ return (i >= 0 && i < APG_DOMAINS) ? apg_domains[i].def_bin : -1; }
int APG_PaletteCount(void) { return APG_PALETTES; }
const char *APG_PaletteFamily(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].family : NULL; }
const char *APG_PaletteNameR(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].name_r : NULL; }
int APG_PaletteTupleCount(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].count : 0; }
int APG_PaletteSig(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].sig : 0; }
const char *APG_PaletteNameCustom(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].name_custom : NULL; }
int APG_PaletteChaosCount(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].chaos_count : 0; }
int APG_KvCount(void)
{ return APG_KVS; }
const char *APG_KvName(int i)
{ return (i >= 0 && i < APG_KVS) ? apg_kv_pool[i].name : NULL; }
int APG_PaletteDefTuple(int i)
{ return (i >= 0 && i < APG_PALETTES) ? apg_palettes[i].def_tuple : -1; }
const char *APG_PaletteComp(int i, int tuple, int comp)
{
    if (i < 0 || i >= APG_PALETTES || comp < 0 || comp > 2)
        return NULL;
    if (tuple < 0 || tuple >= apg_palettes[i].count)
        return NULL;
    return apg_bin_pool[apg_palettes[i].first + tuple * 3 + comp];
}

/* Body and moving-sky-object tables.  Keeping these as two tables makes the
 * user-facing selector split the planner's actual interface: no caller has to
 * know that meteors once shared the Celestial selector. */
typedef struct {
    const char *family;     /* domain-family key */
    int bit;
    int tier_min;
    int cost;
    const char *master;
    const char *master2;    /* optional second master (earth for planets) */
} apg_family_t;

static const apg_family_t apg_body_families[APG_BODYF_COUNT] = {
    { "stars",     APG_BODYF_STARS,     0,  6, "cl_avfx_stars",     NULL },
    { "sun",       APG_BODYF_SUN,       0,  4, "cl_avfx_sun",       NULL },
    { "moon",      APG_BODYF_MOON,      0,  4, "cl_avfx_moon",      NULL },
    { "planets",   APG_BODYF_PLANETS,   2,  6, "cl_avfx_planets",   "cl_avfx_earth" },
    { "blackhole", APG_BODYF_BLACKHOLE, 4, 60, "cl_avfx_blackhole", NULL },
};

static const apg_family_t apg_traffic_families[APG_TRAFFICF_COUNT] = {
    { "impact_meteors", APG_TRAFFICF_IMPACTS, 1, 5, "cl_avfx_meteor_impact", NULL },
    { "meteors",        APG_TRAFFICF_METEORS, 1, 5, "cl_avfx_meteors",       NULL },
    { "comets",         APG_TRAFFICF_COMETS,  1, 4, "cl_avfx_comets",        NULL },
    { "ships",          APG_TRAFFICF_SHIPS,   2, 6, "cl_avfx_spaceships",    NULL },
};

static int apg_body_index_for_selector(int sel)
{
    switch (sel) {
    case APG_CEL_SUN:       return APG_BODYF_SUN;
    case APG_CEL_PLANETS:   return APG_BODYF_PLANETS;
    case APG_CEL_BLACKHOLE: return APG_BODYF_BLACKHOLE;
    default:                return -1;
    }
}

static bool apg_valid_celestial_selector(int sel)
{
    return sel == APG_CEL_RANDOM || sel == APG_CEL_OFF
        || sel == APG_CEL_SUN || sel == APG_CEL_PLANETS
        || sel == APG_CEL_BLACKHOLE
        || sel == APG_CEL_ALL;
}

static int apg_traffic_index_for_selector(int sel)
{
    switch (sel) {
    case APG_TRAFFIC_IMPACTS: return APG_TRAFFICF_IMPACTS;
    case APG_TRAFFIC_METEORS: return APG_TRAFFICF_METEORS;
    case APG_TRAFFIC_COMETS:  return APG_TRAFFICF_COMETS;
    case APG_TRAFFIC_SHIPS:   return APG_TRAFFICF_SHIPS;
    default:                  return -1;
    }
}

/* v2 inclusion chances, percent per tier (bounded single draws). */
static const int apg2_cel_chance[APG_TIER_COUNT]      = { 20, 30, 40, 45, 50, 55 };
static const int apg2_volfog_chance[APG_TIER_COUNT]   = {  0, 15, 30, 40, 50, 55 };
static const int apg2_clouds_chance[APG_TIER_COUNT]   = { 10, 20, 40, 50, 60, 65 };
static const int apg2_mat_chance[APG_TIER_COUNT]      = {  0,  0, 35, 45, 55, 60 };
static const int apg2_cov_chance[APG_TIER_COUNT]      = {  0,  0, 30, 40, 50, 55 };
static const int apg2_grass_chance[APG_TIER_COUNT]    = {  0,  0, 35, 45, 55, 60 };
static const int apg2_wild_chance[APG_TIER_COUNT]     = {  0,  0,  0, 35, 45, 50 };
static const int apg2_reflo_chance[APG_TIER_COUNT]    = {  0,  0,  0,  0, 50, 50 };
static const int apg2_mirror_chance[APG_TIER_COUNT]   = {  0,  0,  0,  0,  0, 45 };
static const int apg2_domain_vary_percent = 60;
/* Full-chaos bin caps per tier: ascending bins, low tiers stay in the low
 * (cheap/subtle) part of every quantized domain. */
static const int apg2_bin_cap_percent[APG_TIER_COUNT] = { 40, 60, 80, 100, 100, 100 };

typedef struct {
    bool rain, snow, adm, sky, water, puddles;
    bool body[APG_BODYF_COUNT];
    bool traffic[APG_TRAFFICF_COUNT];
    bool lightning, volfog, volclouds, flatclouds;
    bool materials, coverings, grass, wildlife;
    bool matv[APG_MATV_COUNT];   /* per-variant material masters (stage 7) */
    bool reflo, mirror;
} apg2_active_t;

typedef struct {
    bool materials, coverings, grass, wildlife;
} apg_surface_required_t;

/* Families which are mandatory, rather than budget-droppable Random/All
 * candidates.  The two narrow selectors are final: Materials=Off suppresses
 * both material variants and the two covering layers, while Wildlife is
 * resolved independently.  Surface Objects / 3D grass are deliberately not
 * part of the Materials policy. */
static void apg_surface_required_(const apg_request_t *req,
                                  apg_surface_required_t *out)
{
    memset(out, 0, sizeof(*out));
    switch (req->surfaces_sel) {
    case APG_SURF_MATERIALS: out->materials = true; break;
    case APG_SURF_COVERINGS: out->coverings = true; break;
    case APG_SURF_GRASS:     out->grass = true; break;
    case APG_SURF_WILDLIFE:  out->wildlife = true; break;
    default: break;          /* Random, Off and All are not fixed families. */
    }

    if (req->materials_sel == APG_PRESENCE_ALWAYS)
        out->materials = true;
    else if (req->materials_sel == APG_PRESENCE_OFF)
        out->materials = out->coverings = false;

    if (req->wildlife_sel == APG_PRESENCE_ALWAYS)
        out->wildlife = true;
    else if (req->wildlife_sel == APG_PRESENCE_OFF)
        out->wildlife = false;
}

/* The final specific policies run after Full-chaos domains, tier policies and
 * the independent coverage-zone policy.  Thus Always opacity cannot be
 * randomized back down, while Random adds no assignment and remains the old
 * byte-identical behavior. */
static bool apg_apply_surface_presence_policy_(const apg_request_t *req,
                                               apg_accum_t *acc,
                                               const apg2_active_t *act)
{
    static const char *const masters[APG_MATV_COUNT] = {
        "cl_avfx_surface_materials_mold",
        "cl_avfx_surface_materials_brick",
        "cl_avfx_surface_materials_cracks",
        "cl_avfx_surface_materials_greenery",
        "cl_avfx_surface_materials_wall_water",
    };
    static const char *const alphas[APG_MATV_COUNT] = {
        "cl_avfx_surface_materials_mold_alpha",
        "cl_avfx_surface_materials_brick_alpha",
        "cl_avfx_surface_materials_cracks_alpha",
        "cl_avfx_surface_materials_greenery_alpha",
        "cl_avfx_surface_materials_wall_water_alpha",
    };
    int i;

    if (req->materials_sel != APG_PRESENCE_RANDOM) {
        for (i = 0; i < APG_MATV_COUNT; i++) {
            if (!apg_accum_put(acc, masters[i], act->matv[i] ? "1" : "0"))
                return false;
            if (req->materials_sel == APG_PRESENCE_ALWAYS && act->matv[i]
                && !apg_accum_put(acc, alphas[i], "1"))
                return false;
        }
        if (!apg_accum_put(acc, "cl_avfx_surface_materials_floor_surfaces",
                           act->coverings ? "1" : "0")
            || !apg_accum_put(acc, "cl_avfx_surface_materials_wall_surfaces",
                              act->coverings ? "1" : "0"))
            return false;
        if (req->materials_sel == APG_PRESENCE_ALWAYS && act->coverings
            && (!apg_accum_put(acc,
                    "cl_avfx_surface_materials_floor_surfaces_alpha", "1")
                || !apg_accum_put(acc,
                    "cl_avfx_surface_materials_wall_surfaces_alpha", "1")))
            return false;
    }

    if (req->wildlife_sel != APG_PRESENCE_RANDOM) {
        if (!apg_accum_put(acc, "cl_avfx_surface_materials_crawlers",
                           act->wildlife ? "1" : "0"))
            return false;
        if (req->wildlife_sel == APG_PRESENCE_ALWAYS
            && (!apg_accum_put(acc,
                    "cl_avfx_surface_materials_crawlers_alpha", "1")
                || !apg_accum_put(acc,
                    "cl_avfx_surface_materials_crawlers_variant", "1")))
            return false;
    }

    if ((req->materials_sel != APG_PRESENCE_RANDOM
         || req->wildlife_sel != APG_PRESENCE_RANDOM)
        && !apg_accum_put(acc, "cl_avfx_surface_materials",
                          act->materials || act->coverings || act->wildlife
                          ? "1" : "0"))
        return false;
    return true;
}

static bool apg2_family_active(const apg2_active_t *a, const char *family,
                               const char *name)
{
    if (!strcmp(family, "rain"))      return a->rain;
    if (!strcmp(family, "snow"))      return a->snow;
    if (!strcmp(family, "adm"))       return a->adm;
    if (!strcmp(family, "sky"))       return a->sky;
    if (!strcmp(family, "stars"))     return a->body[APG_BODYF_STARS];
    if (!strcmp(family, "sun"))       return a->body[APG_BODYF_SUN];
    if (!strcmp(family, "moon"))      return a->body[APG_BODYF_MOON];
    if (!strcmp(family, "planets"))   return a->body[APG_BODYF_PLANETS];
    if (!strcmp(family, "meteors")) {
        if (name && !strncmp(name, "cl_avfx_meteor_impact",
                             strlen("cl_avfx_meteor_impact")))
            return a->traffic[APG_TRAFFICF_IMPACTS];
        return a->traffic[APG_TRAFFICF_METEORS];
    }
    if (!strcmp(family, "comets"))    return a->traffic[APG_TRAFFICF_COMETS];
    if (!strcmp(family, "ships"))     return a->traffic[APG_TRAFFICF_SHIPS];
    if (!strcmp(family, "blackhole")) return a->body[APG_BODYF_BLACKHOLE];
    if (!strcmp(family, "lightning")) return a->lightning;
    if (!strcmp(family, "volfog"))    return a->volfog;
    if (!strcmp(family, "volclouds")) return a->volclouds;
    if (!strcmp(family, "grass"))     return a->grass;
    if (!strcmp(family, "materials")) return a->materials;
    if (!strcmp(family, "mold"))      return a->matv[APG_MATV_MOLD];
    if (!strcmp(family, "brick"))     return a->matv[APG_MATV_BRICK];
    if (!strcmp(family, "cracks"))    return a->matv[APG_MATV_CRACKS];
    if (!strcmp(family, "greenery"))  return a->matv[APG_MATV_GREENERY];
    if (!strcmp(family, "wallwater")) return a->matv[APG_MATV_WALLWATER];
    if (!strcmp(family, "coverings")) return a->coverings;
    if (!strcmp(family, "floorcov"))  return a->coverings;
    if (!strcmp(family, "wallcov"))   return a->coverings;
    if (!strcmp(family, "wildlife"))  return a->wildlife;
    if (!strcmp(family, "surfall"))
        return a->materials || a->coverings || a->wildlife;
    if (!strcmp(family, "water"))     return a->water;
    if (!strcmp(family, "puddles"))   return a->puddles;
    /* Q2PRO-X 1.6 SPRGB-1: the ordinary-AVFX particle COLOUR families are not
     * gated by a weather/celestial selector.  The particle streams they colour
     * belong to effects switched elsewhere, and Full chaos only rolls their
     * colour - never their Enable - so the family is always available. */
    if (!strcmp(family, "particles")) return true;
    return false;
}

/* One nebula identity randomly picks among the accepted colored variants. */
static const char *const apg2_nebula_slices[] = {
    "sky_blue_nebula", "sky_red_space", "sky_green_space",
};

static const char *apg2_sky_slice_for(int identity, apg_pcg_t *rng)
{
    switch (identity) {
    case APG_SKY_STARS:  return "sky_stars";
    case APG_SKY_SPACE:  return apg_pcg_chance(rng, 50) ? "sky_full_space"
                                                        : "sky_foggy_space";
    case APG_SKY_NEBULA: return apg2_nebula_slices[apg_pcg_below(rng, 3)];
    case APG_SKY_SUNNY:  return "sky_sunny";
    case APG_SKY_MYSTIC: return "sky_mystic";
    default:             return NULL;   /* map/weather/blue: no slice */
    }
}

static int apg2_sky_identity_tier_min(int identity)
{
    switch (identity) {
    case APG_SKY_SPACE: case APG_SKY_NEBULA: case APG_SKY_MYSTIC:
        return 2;
    case APG_SKY_SUNNY:
        return 1;
    default:
        return 0;                       /* map/weather/blue/stars */
    }
}

/* Numeric-aware bin index of a value inside a domain, or -1. */
static int apg2_domain_index_of(const apg_domain_t *d, const char *value)
{
    int i;
    for (i = 0; i < d->count; i++)
        if (!strcmp(apg_bin_pool[d->first + i], value))
            return i;
    return -1;
}

static const apg_domain_t *apg2_find_domain(const char *name)
{
    int i;
    for (i = 0; i < APG_DOMAINS; i++)
        if (!strcmp(apg_domains[i].name, name))
            return &apg_domains[i];
    return NULL;
}

static apg_result_t apg_build_full_v2_(const apg_request_t *req,
                                       apg_plan_t *plan)
{
    apg_pcg_t rng;
    apg_accum_t acc;
    apg2_active_t act;
    int i, k;

    memset(plan, 0, sizeof(*plan));
    plan->tier = req->tier;
    plan->chaos = req->chaos;
    plan->seed = req->seed;
    plan->cost_budget = apg_tier_budget[req->tier];
    /* An explicit Always is a mandatory policy above the quality envelope,
     * not a Random family competing inside it.  Add exactly its own cost to
     * the effective budget, then reserve that cost below; the original tier
     * budget remains fully available to the rest of the scene.  With both
     * selectors Random this adds zero and preserves the accepted planner. */
    if (req->materials_sel == APG_PRESENCE_ALWAYS)
        plan->cost_budget += 20;
    if (req->wildlife_sel == APG_PRESENCE_ALWAYS)
        plan->cost_budget += 30;
    apg_pcg_seed(&rng, req->seed ^ 0x9e3779b97f4a7c15ULL);   /* own stream */
    memset(&acc, 0, sizeof(acc));
    memset(&act, 0, sizeof(act));

    /* ---- 1. fixed-request incompatibilities (refuse before anything) ---- */
    {
        bool fixed_lightning = (req->atmosphere_sel == APG_ATMO_LIGHTNING);
        bool fixed_puddles = (req->water_sel == APG_WATER_PUDDLES
                              || req->water_sel == APG_WATER_BOTH);
        bool fixed_profile = (req->profile_sel != APG_PROFILE_RANDOM);
        bool fixed_rain = (req->profile_sel == APG_PROFILE_RAIN);

        if (fixed_lightning && fixed_profile && !fixed_rain) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible combination: fixed Lightning requires the "
                       "Rain main atmosphere");
            return APG_ERR_IMPOSSIBLE_COMBO;
        }
        if (fixed_puddles && fixed_profile && !fixed_rain) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible combination: fixed Puddles require the "
                       "Rain main atmosphere");
            return APG_ERR_IMPOSSIBLE_COMBO;
        }
        {
            int fi = apg_body_index_for_selector(req->celestial_sel);
            const apg_family_t *f = fi >= 0 ? &apg_body_families[fi] : NULL;
            if (f && req->tier < f->tier_min) {
                apg_seterr(plan->err, sizeof(plan->err),
                           "this celestial family needs a higher quality tier");
                return APG_ERR_TIER_UNAVAILABLE;
            }
        }
        {
            int fi = apg_traffic_index_for_selector(req->traffic_sel);
            const apg_family_t *f = fi >= 0 ? &apg_traffic_families[fi] : NULL;
            if (f && req->tier < f->tier_min) {
                apg_seterr(plan->err, sizeof(plan->err),
                           "this meteor or ship family needs a higher quality tier");
                return APG_ERR_TIER_UNAVAILABLE;
            }
        }
    }

    /* ---- 2. primary identity + §3.3 air matrix (v2 stream) -------------- */
    if (req->profile_sel == APG_PROFILE_RANDOM) {
        bool force_rain = (req->atmosphere_sel == APG_ATMO_LIGHTNING)
                       || (req->water_sel == APG_WATER_PUDDLES)
                       || (req->water_sel == APG_WATER_BOTH);
        if (force_rain) {
            plan->profile = APG_ID_RAIN;
        } else {
            int total = 0, draw;
            for (k = 0; k < 6; k++)
                total += apg_profile_weights[k];
            draw = (int)apg_pcg_below(&rng, (uint32_t)total);
            for (k = 0; k < 6; k++) {
                draw -= apg_profile_weights[k];
                if (draw < 0)
                    break;
            }
            plan->profile = k;
        }
    } else {
        plan->profile = req->profile_sel - 1;
    }

    if (req->air_sel != APG_AIR_RANDOM) {
        int fixed_air = req->air_sel - 1;
        if (fixed_air != 0 && req->profile_sel == APG_PROFILE_OFF) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible pair: main Off with a fixed air impurity");
            return APG_ERR_IMPOSSIBLE_PAIR;
        }
        if (fixed_air != 0 && (fixed_air + 2) == plan->profile
            && req->profile_sel != APG_PROFILE_RANDOM) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible pair: air impurity equals the fixed main profile");
            return APG_ERR_IMPOSSIBLE_PAIR;
        }
        plan->air = fixed_air;
        if (plan->air != 0 && (plan->air + 2) == plan->profile) {
            static const int alts[3][4] = {
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_DUST, APG_ID_MIST },
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_MIST },
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_DUST },
            };
            plan->profile = alts[plan->air - 1][apg_pcg_below(&rng, 4)];
        }
        if (plan->air != 0 && plan->profile == APG_ID_OFF) {
            static const int alts2[3][4] = {
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_DUST, APG_ID_MIST },
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_MIST },
                { APG_ID_RAIN, APG_ID_SNOW, APG_ID_ASH,  APG_ID_DUST },
            };
            plan->profile = alts2[plan->air - 1][apg_pcg_below(&rng, 4)];
        }
    } else {
        if (plan->profile == APG_ID_OFF) {
            plan->air = 0;
        } else {
            int cands[5], n = 0, a;
            cands[n++] = 0;
            cands[n++] = 0;
            for (a = 1; a <= 3; a++)
                if ((a + 2) != plan->profile)
                    cands[n++] = a;
            plan->air = cands[apg_pcg_below(&rng, (uint32_t)n)];
        }
    }

    /* ---- 2b. reserve the costs of FIXED families before any random draw
     * can spend the budget (a fixed choice must never lose to randomness). */
    {
        apg_surface_required_t required;
        int reserve = 0;
        switch (req->atmosphere_sel) {
        case APG_ATMO_VOLFOG:    reserve += 10; break;
        case APG_ATMO_CLOUDS:    reserve += 6 + (req->tier >= APG_TIER_BALANCED ? 30 : 0); break;
        case APG_ATMO_FOGCLOUDS: reserve += 16 + (req->tier >= APG_TIER_BALANCED ? 30 : 0); break;
        default: break;
        }
        apg_surface_required_(req, &required);
        if (required.grass && req->tier < APG_TIER_BALANCED) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "3D grass needs Balanced quality or higher");
            return APG_ERR_TIER_UNAVAILABLE;
        }
        if ((required.materials || required.coverings)
            && req->materials_sel != APG_PRESENCE_ALWAYS
            && req->tier < APG_TIER_BALANCED) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "surface materials need Balanced quality or higher");
            return APG_ERR_TIER_UNAVAILABLE;
        }
        /* The old broad fixed choice retains its Quality floor.  The new
         * explicit Always policy is mandatory at every generator tier and
         * carries its own budget above. */
        if (required.wildlife
            && req->wildlife_sel != APG_PRESENCE_ALWAYS
            && req->tier < APG_TIER_QUALITY) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "wildlife needs a higher quality tier");
            return APG_ERR_TIER_UNAVAILABLE;
        }
        if (required.materials) reserve += 20;
        if (required.coverings) reserve += 16;
        if (required.grass)     reserve += 24;
        if (required.wildlife)  reserve += 30;
        if (reserve > plan->cost_budget) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "the fixed family does not fit the tier budget");
            return APG_ERR_TIER_UNAVAILABLE;
        }
        plan->cost_total += reserve;   /* stages 7/9 will not charge again */
    }

    /* ---- 3. atmospheric families (lightning decides the storm recipe) --- */
    {
        int sel = req->atmosphere_sel;
        bool can_lightning = (plan->profile == APG_ID_RAIN);
        switch (sel) {
        case APG_ATMO_OFF:
            break;
        case APG_ATMO_LIGHTNING:
            act.lightning = true;                  /* validated above */
            break;
        case APG_ATMO_VOLFOG:
            act.volfog = true;
            break;
        case APG_ATMO_CLOUDS:
            act.flatclouds = true;
            act.volclouds = (req->tier >= APG_TIER_BALANCED);
            break;
        case APG_ATMO_FOGCLOUDS:
            act.volfog = true;
            act.flatclouds = true;
            act.volclouds = (req->tier >= APG_TIER_BALANCED);
            break;
        case APG_ATMO_ALL:
            act.lightning = can_lightning;
            act.volfog = (req->tier >= APG_TIER_PERF);
            act.flatclouds = true;
            act.volclouds = (req->tier >= APG_TIER_BALANCED);
            break;
        default: /* RANDOM */
            act.lightning = can_lightning
                          && apg_pcg_chance(&rng, apg_storm_chance[req->tier]);
            act.volfog = apg_pcg_chance(&rng, apg2_volfog_chance[req->tier]);
            if (apg_pcg_chance(&rng, apg2_clouds_chance[req->tier])) {
                act.flatclouds = true;
                act.volclouds = (req->tier >= APG_TIER_BALANCED)
                              && apg_pcg_chance(&rng, 70);
            }
            break;
        }
        /* the storm identity (rain+storm recipe) is exactly the lightning
         * family: it carries the accepted lightning/thunder tuning. */
        plan->storm = act.lightning;
    }

    /* ---- 4. base weather layer ------------------------------------------ */
    {
        const apg_row_t *base = NULL;
        if (plan->profile == APG_ID_RAIN)
            base = apg_find_row(APG_ROW_RECIPE,
                                plan->storm ? "rainstorm" : "rain", plan->tier);
        else if (plan->profile == APG_ID_SNOW)
            base = apg_find_row(APG_ROW_RECIPE, "snow", plan->tier);
        else
            base = apg_find_row(APG_ROW_CHASSIS, "adm", plan->tier);
        if (!base) {
            apg_seterr(plan->err, sizeof(plan->err), "missing base recipe row");
            return APG_ERR_VALIDATION;
        }
        if (!apg_take(plan, &acc, base))
            goto overflow;
    }
    apg_accum_put(&acc, "cl_avfx_preset", apg_digit[plan->profile]);
    apg_accum_put(&acc, "cl_avfx_air_profile", apg_digit[plan->air]);

    act.rain = (plan->profile == APG_ID_RAIN);
    act.snow = (plan->profile == APG_ID_SNOW);
    act.adm  = (plan->profile >= APG_ID_ASH) || (plan->air != 0);
    if (act.adm && plan->profile >= APG_ID_ASH
        && apg_pcg_chance(&rng, apg_adm_palette_chance)) {
        const apg_row_t *pal = apg_pick_slice(&rng, apg_adm_slices, 2,
                                              plan->tier,
                                              plan->cost_budget - plan->cost_total);
        if (!apg_take(plan, &acc, pal))
            goto overflow;
    }

    /* ---- 5. sky identity ------------------------------------------------ */
    {
        int identity = req->sky_sel;
        if (identity == APG_SKY_RANDOM) {
            int cand[8], n = 0;
            int id;
            for (id = APG_SKY_MAP; id <= APG_SKY_MYSTIC; id++)
                if (req->tier >= apg2_sky_identity_tier_min(id))
                    cand[n++] = id;
            identity = cand[apg_pcg_below(&rng, (uint32_t)n)];
        } else if (req->tier < apg2_sky_identity_tier_min(identity)) {
            apg_seterr(plan->err, sizeof(plan->err),
                       "this sky family needs a higher quality tier");
            return APG_ERR_TIER_UNAVAILABLE;
        }
        plan->sky_identity = identity;
        act.sky = (identity != APG_SKY_MAP);
        act.body[APG_BODYF_STARS] =
            identity == APG_SKY_STARS || identity == APG_SKY_SPACE
            || identity == APG_SKY_NEBULA || identity == APG_SKY_MYSTIC;
        {
            const char *slice_id = apg2_sky_slice_for(identity, &rng);
            if (slice_id) {
                const apg_row_t *row = apg_find_slice(slice_id);
                if (row && plan->tier >= row->tier_min
                    && row->cost <= plan->cost_budget - plan->cost_total) {
                    if (!apg_take(plan, &acc, row))
                        goto overflow;
                }
            }
        }
        /* explicit base-sky mode for the three plain identities */
        if (identity == APG_SKY_MAP) {
            apg_accum_put(&acc, "cl_avfx_sky_auto", "0");
            apg_accum_put(&acc, "cl_avfx_sky_clouds", "0");
        } else if (identity == APG_SKY_WEATHER || identity == APG_SKY_BLUE) {
            apg_accum_put(&acc, "cl_avfx_sky_auto", "1");
        }
    }

    /* ---- 6. celestial bodies -------------------------------------------- */
    {
        int sel = req->celestial_sel;
        int fixed = apg_body_index_for_selector(sel);
        unsigned mask = act.body[APG_BODYF_STARS]
                      ? (1u << APG_BODYF_STARS) : 0;
        if (sel == APG_CEL_OFF) {
            mask &= 1u << APG_BODYF_STARS; /* Sky, not Bodies, owns stars. */
        } else if (fixed >= 0) {
            mask |= 1u << fixed;
        } else if (sel == APG_CEL_ALL) {
            for (i = APG_BODYF_SUN; i < APG_BODYF_COUNT; i++)
                if (i != APG_BODYF_MOON
                    && req->tier >= apg_body_families[i].tier_min
                    && apg_body_families[i].cost
                       <= plan->cost_budget - plan->cost_total)
                    mask |= 1u << i;
        } else { /* RANDOM: independent bounded draws, none..all */
            for (i = APG_BODYF_SUN; i < APG_BODYF_COUNT; i++) {
                if (i == APG_BODYF_MOON)
                    continue;
                if (req->tier < apg_body_families[i].tier_min)
                    continue;
                if (apg_body_families[i].cost
                    > plan->cost_budget - plan->cost_total)
                    continue;
                if (apg_pcg_chance(&rng, apg2_cel_chance[req->tier]))
                    mask |= 1u << i;
            }
        }
        /* Black Hole needs a star scene behind it. */
        if (mask & (1u << APG_BODYF_BLACKHOLE)) {
            if (req->tier < 4)
                mask &= ~(1u << APG_BODYF_BLACKHOLE);
            else
                mask |= 1u << APG_BODYF_STARS;
        }
        /* charge activation costs (skip what no longer fits) */
        for (i = 0; i < APG_BODYF_COUNT; i++) {
            if (!(mask & (1u << i)))
                continue;
            if (apg_body_families[i].cost > plan->cost_budget - plan->cost_total) {
                if (i == fixed) {
                    apg_seterr(plan->err, sizeof(plan->err),
                               "the fixed celestial family does not fit the "
                               "tier budget");
                    return APG_ERR_TIER_UNAVAILABLE;
                }
                mask &= ~(1u << i);
                continue;
            }
            plan->cost_total += apg_body_families[i].cost;
            act.body[i] = true;
        }
        plan->celestial = mask;
        /* black-hole appearance slice when the family is on */
        if (act.body[APG_BODYF_BLACKHOLE]) {
            const apg_row_t *bh = apg_find_slice("black_hole");
            if (bh && bh->cost <= plan->cost_budget - plan->cost_total) {
                if (!apg_take(plan, &acc, bh))
                    goto overflow;
            }
        }
    }

    /* ---- 6b. meteors and ships ------------------------------------------ */
    {
        int sel = req->traffic_sel;
        int fixed = apg_traffic_index_for_selector(sel);
        unsigned mask = 0;
        if (sel == APG_TRAFFIC_OFF) {
            mask = 0;
        } else if (fixed >= 0) {
            mask = 1u << fixed;
        } else if (sel == APG_TRAFFIC_ALL) {
            for (i = 0; i < APG_TRAFFICF_COUNT; i++)
                if (req->tier >= apg_traffic_families[i].tier_min
                    && apg_traffic_families[i].cost
                       <= plan->cost_budget - plan->cost_total)
                    mask |= 1u << i;
        } else { /* RANDOM */
            for (i = 0; i < APG_TRAFFICF_COUNT; i++) {
                if (req->tier < apg_traffic_families[i].tier_min)
                    continue;
                if (apg_traffic_families[i].cost
                    > plan->cost_budget - plan->cost_total)
                    continue;
                if (apg_pcg_chance(&rng, apg2_cel_chance[req->tier]))
                    mask |= 1u << i;
            }
        }
        for (i = 0; i < APG_TRAFFICF_COUNT; i++) {
            if (!(mask & (1u << i)))
                continue;
            if (apg_traffic_families[i].cost
                > plan->cost_budget - plan->cost_total) {
                if (i == fixed) {
                    apg_seterr(plan->err, sizeof(plan->err),
                               "the fixed meteor or ship family does not fit "
                               "the tier budget");
                    return APG_ERR_TIER_UNAVAILABLE;
                }
                mask &= ~(1u << i);
                continue;
            }
            plan->cost_total += apg_traffic_families[i].cost;
            act.traffic[i] = true;
        }
        plan->traffic = mask;
    }

    /* ---- 7. surfaces ----------------------------------------------------- */
    {
        apg_surface_required_t required;
        int sel = req->surfaces_sel;
        bool want_mat = false, want_cov = false, want_grass = false,
             want_wild = false;
        switch (sel) {
        case APG_SURF_OFF: break;
        case APG_SURF_MATERIALS: want_mat = true; break;
        case APG_SURF_COVERINGS: want_cov = true; break;
        case APG_SURF_GRASS:     want_grass = true; break;
        case APG_SURF_WILDLIFE:  want_wild = true; break;
        case APG_SURF_ALL:
            want_mat = req->tier >= 2; want_cov = req->tier >= 2;
            want_grass = req->tier >= 2; want_wild = req->tier >= 3;
            break;
        default:
            want_mat = apg_pcg_chance(&rng, apg2_mat_chance[req->tier]);
            want_cov = apg_pcg_chance(&rng, apg2_cov_chance[req->tier]);
            want_grass = apg_pcg_chance(&rng, apg2_grass_chance[req->tier]);
            want_wild = apg_pcg_chance(&rng, apg2_wild_chance[req->tier]);
            break;
        }
        if (req->materials_sel == APG_PRESENCE_ALWAYS)
            want_mat = true;
        else if (req->materials_sel == APG_PRESENCE_OFF)
            want_mat = want_cov = false;
        if (req->wildlife_sel == APG_PRESENCE_ALWAYS)
            want_wild = true;
        else if (req->wildlife_sel == APG_PRESENCE_OFF)
            want_wild = false;

        /* Mandatory choices were reserved in stage 2b.  Every remaining
         * Random/All candidate may be dropped if the tier envelope is full. */
        apg_surface_required_(req, &required);
        {
            static const int costs[4] = { 20, 16, 24, 30 };
            bool *wants[4] = { &want_mat, &want_cov, &want_grass, &want_wild };
            const bool fixed[4] = { required.materials, required.coverings,
                                    required.grass, required.wildlife };
            for (i = 0; i < 4; i++) {
                if (!*wants[i] || fixed[i])
                    continue;
                if (costs[i] > plan->cost_budget - plan->cost_total) {
                    *wants[i] = false;
                    continue;
                }
                plan->cost_total += costs[i];
            }
        }
        act.materials = want_mat;
        act.coverings = want_cov;
        act.grass = want_grass;
        act.wildlife = want_wild;
        /* per-variant material masters (corrective 2026-08-22): a fixed or
         * All selection keeps EVERY variant enabled (a requested family is
         * never silently turned off); Random draws a bounded non-empty
         * subset so scenes differ in which materials appear.
         *
         * The subset comes from a CURATED table, not five independent
         * rolls: the surface-materials evaluator links one shader
         * permutation per requested-family mask, and free 31-way masks
         * made almost every generation a cold multi-minute d3dcompiler
         * pass on EGL/ANGLE (probe 2026-08-22: wall_water alone =
         * 118472 ms prewarm).  Four masks keep the permutation space at
         * the accepted build's cardinality while every variant stays
         * reachable both on and off. */
        if (want_mat) {
            if (sel != APG_SURF_MATERIALS && sel != APG_SURF_ALL) {
                static const unsigned apg2_matv_sets[4] = {
                    /* all five */
                    (1u << APG_MATV_MOLD) | (1u << APG_MATV_BRICK)
                        | (1u << APG_MATV_CRACKS) | (1u << APG_MATV_GREENERY)
                        | (1u << APG_MATV_WALLWATER),
                    /* the accepted classic four */
                    (1u << APG_MATV_MOLD) | (1u << APG_MATV_BRICK)
                        | (1u << APG_MATV_CRACKS) | (1u << APG_MATV_GREENERY),
                    /* damp decay */
                    (1u << APG_MATV_MOLD) | (1u << APG_MATV_CRACKS)
                        | (1u << APG_MATV_WALLWATER),
                    /* overgrown masonry */
                    (1u << APG_MATV_BRICK) | (1u << APG_MATV_GREENERY)
                        | (1u << APG_MATV_WALLWATER),
                };
                unsigned set = apg2_matv_sets[apg_pcg_below(&rng, 4)];
                for (i = 0; i < APG_MATV_COUNT; i++)
                    act.matv[i] = (set >> i) & 1u;
            } else {
                for (i = 0; i < APG_MATV_COUNT; i++)
                    act.matv[i] = true;
            }
        }
        plan->mat_variants = 0;
        for (i = 0; i < APG_MATV_COUNT; i++)
            if (act.matv[i])
                plan->mat_variants |= 1u << i;
        if (req->materials_sel == APG_PRESENCE_ALWAYS) {
            int variants = 0;
            unsigned mask = plan->mat_variants;
            while (mask) {
                variants += (int)(mask & 1u);
                mask >>= 1;
            }
            if (variants < 2) {
                apg_seterr(plan->err, sizeof(plan->err),
                           "Materials=Always resolved fewer than two variants");
                return APG_ERR_VALIDATION;
            }
        }
        /* masters (accepted values; children vary through domains) */
        if (want_mat || want_wild || want_cov)
            apg_accum_put(&acc, "cl_avfx_surface_materials", "1");
        else if (sel != APG_SURF_RANDOM)
            apg_accum_put(&acc, "cl_avfx_surface_materials", "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_mold",
                      act.matv[APG_MATV_MOLD] ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_brick",
                      act.matv[APG_MATV_BRICK] ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_cracks",
                      act.matv[APG_MATV_CRACKS] ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_greenery",
                      act.matv[APG_MATV_GREENERY] ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_wall_water",
                      act.matv[APG_MATV_WALLWATER] ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_floor_surfaces",
                      want_cov ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_materials_wall_surfaces",
                      want_cov ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_objects",
                      want_grass ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_surface_grass",
                      want_grass ? "1" : "0");
        /* New opt-in families are not part of accepted generator recipes yet.
         * Never inherit a manually enabled category into an unrelated recipe. */
        apg_accum_put(&acc, "cl_avfx_surface_ivy", "0");
        apg_accum_put(&acc, "cl_avfx_surface_ferns", "0");
        apg_accum_put(&acc, "cl_avfx_surface_rubble", "0");
        apg_accum_put(&acc, "cl_avfx_surface_soil", "0");
        apg_accum_put(&acc, "cl_avfx_surface_leaves", "0");

        apg_accum_put(&acc, "cl_avfx_surface_materials_crawlers",
                      want_wild ? "1" : "0");
    }

    /* ---- 8. water and puddles ------------------------------------------- */
    {
        int sel = req->water_sel;
        bool want_water, want_puddles;
        switch (sel) {
        case APG_WATER_OFF:     want_water = false; want_puddles = false; break;
        case APG_WATER_WATER:   want_water = true;  want_puddles = false; break;
        case APG_WATER_PUDDLES: want_water = false; want_puddles = true;  break;
        case APG_WATER_BOTH:    want_water = true;  want_puddles = true;  break;
        default:
            want_water = apg_pcg_chance(&rng, 85);
            want_puddles = (plan->profile == APG_ID_RAIN)
                         && apg_pcg_chance(&rng, 70);
            break;
        }
        if (want_puddles && plan->profile != APG_ID_RAIN) {
            /* only reachable through fixed selectors; §3.6 refusal */
            apg_seterr(plan->err, sizeof(plan->err),
                       "impossible combination: fixed Puddles require the "
                       "Rain main atmosphere");
            return APG_ERR_IMPOSSIBLE_COMBO;
        }
        act.water = want_water;
        act.puddles = want_puddles;
        apg_accum_put(&acc, "cl_avfx_water", want_water ? "1" : "0");
        apg_accum_put(&acc, "cl_avfx_rain_puddles", want_puddles ? "1" : "0");
    }

    /* ---- 9. atmosphere masters (budget-honest; fixed selections were
     * already reserved in stage 2b, so they charge nothing here) ----------- */
    if (req->atmosphere_sel == APG_ATMO_RANDOM
        || req->atmosphere_sel == APG_ATMO_ALL
        || req->atmosphere_sel == APG_ATMO_OFF) {
        struct { bool *flag; int cost; } charges[3] = {
            { &act.flatclouds, 6 }, { &act.volfog, 10 }, { &act.volclouds, 30 },
        };
        for (i = 0; i < 3; i++) {
            if (!*charges[i].flag)
                continue;
            if (charges[i].cost > plan->cost_budget - plan->cost_total) {
                *charges[i].flag = false;
                continue;
            }
            plan->cost_total += charges[i].cost;
        }
    }
    apg_accum_put(&acc, "cl_avfx_lightning", act.lightning ? "1" : "0");
    apg_accum_put(&acc, "cl_avfx_volfog", act.volfog ? "1" : "0");
    apg_accum_put(&acc, "cl_avfx_volclouds", act.volclouds ? "1" : "0");
    if (req->atmosphere_sel != APG_ATMO_RANDOM || act.flatclouds)
        apg_accum_put(&acc, "cl_avfx_sky_clouds", act.flatclouds ? "1" : "0");
    plan->lightning = act.lightning;
    plan->volfog = act.volfog;
    plan->clouds = act.flatclouds || act.volclouds;
    plan->volclouds_on = act.volclouds;
    plan->surf_materials = act.materials;
    plan->surf_coverings = act.coverings;
    plan->surf_grass = act.grass;
    plan->surf_wildlife = act.wildlife;
    plan->water_on = act.water;
    plan->puddles_on = act.puddles;

    /* ---- 10. reflections (PO matrix: ordinary >= Ultra, mirror = Extra) -- */
    {
        const apg_row_t *row;
        if (req->tier >= APG_TIER_ULTRA
            && apg_pcg_chance(&rng, apg2_reflo_chance[req->tier])) {
            row = apg_find_slice("refl_ordinary");
            if (row && row->cost <= plan->cost_budget - plan->cost_total) {
                if (!apg_take(plan, &acc, row))
                    goto overflow;
                act.reflo = true;
            }
        }
        if (req->tier == APG_TIER_EXTRA
            && apg_pcg_chance(&rng, apg2_mirror_chance[req->tier])) {
            row = apg_find_slice("refl_mirror_hell");
            if (row && row->cost <= plan->cost_budget - plan->cost_total) {
                if (!apg_take(plan, &acc, row))
                    goto overflow;
                act.mirror = true;
            }
        }
        plan->refl_ordinary = act.reflo;
        plan->refl_mirror = act.mirror;
    }

    /* ---- 11. §7 empty rule ----------------------------------------------- */
    /* only when every involved selector was RANDOM: a user's explicit Off
     * choices legitimately request an empty scene (§7). */
    if (req->celestial_sel == APG_CEL_RANDOM
        && req->traffic_sel == APG_TRAFFIC_RANDOM
        && req->sky_sel == APG_SKY_RANDOM
        && req->surfaces_sel == APG_SURF_RANDOM
        && req->atmosphere_sel == APG_ATMO_RANDOM
        && plan->profile == APG_ID_OFF && plan->celestial == 0
        && plan->traffic == 0
        && plan->sky_identity == APG_SKY_MAP && !act.flatclouds
        && !act.materials && !act.coverings && !act.grass && !act.wildlife
        && apg_body_families[APG_BODYF_STARS].cost
           <= plan->cost_budget - plan->cost_total) {
        act.body[APG_BODYF_STARS] = true;
        plan->celestial |= 1u << APG_BODYF_STARS;
        plan->cost_total += apg_body_families[APG_BODYF_STARS].cost;
        apg_accum_put(&acc, "cl_avfx_stars", "1");
    }

    /* ---- 12. Full-chaos appearance overlays over ACTIVE families ---------
     * Signature axes (d->sig / p->sig) are the primary style bundle of a
     * family: they are ALWAYS assigned when the family is active and prefer
     * a non-default bin/tuple, so every active family makes at least one
     * visible style decision per generation (Codex corrective C1).  The
     * blanket vary-percent gate applies to secondary axes only. */
    if (req->chaos == APG_CHAOS_FULL) {
        int cap_pct = apg2_bin_cap_percent[req->tier];
        for (i = 0; i < APG_DOMAINS; i++) {
            const apg_domain_t *d = &apg_domains[i];
            int cap, idx;
            if (!apg2_family_active(&act, d->family, d->name))
                continue;
            if (!d->sig && !apg_pcg_chance(&rng, apg2_domain_vary_percent))
                continue;
            cap = (d->count * cap_pct + 99) / 100;
            if (cap < 1) cap = 1;
            if (cap > d->count) cap = d->count;
            if (d->sig) {
                /* prefer any tier-allowed non-default bin */
                int cand[10], n = 0, b;
                for (b = 0; b < cap; b++)
                    if (b != d->def_bin)
                        cand[n++] = b;
                idx = n ? cand[apg_pcg_below(&rng, (uint32_t)n)]
                        : (int)apg_pcg_below(&rng, (uint32_t)cap);
            } else {
                idx = (int)apg_pcg_below(&rng, (uint32_t)cap);
            }
            /* budget-honest: a costly high bin falls back to the cheapest */
            if (d->cost_weight * idx > plan->cost_budget - plan->cost_total)
                idx = 0;
            if (!apg_accum_put(&acc, d->name, apg_bin_pool[d->first + idx]))
                goto overflow;
            plan->cost_total += d->cost_weight * idx;
            plan->chaos_assigns++;
        }
        for (i = 0; i < APG_PALETTES; i++) {
            const apg_palette_t *p = &apg_palettes[i];
            int idx;
            if (!apg2_family_active(&act, p->family, p->name_r))
                continue;
            if (!p->sig && !apg_pcg_chance(&rng, apg2_domain_vary_percent))
                continue;
            /* PO 2026-08-23 — "в хаосе должен быть ХАОС цвета", everywhere
             * there is RGB.  Full chaos rolls each channel independently over
             * the control's whole guided range instead of picking a curated
             * tuple, so grass is no longer almost always green and the same
             * goes for every other colour in the plan.  The only thing still
             * refused is landing exactly on the registration default of a
             * SIGNATURE palette, because a signature axis must visibly move. */
            if (p->chaos_count > 1) {
                const char *cr, *cg, *cb;
                int guard;
                for (guard = 0; guard < 4; guard++) {
                    cr = apg_bin_pool[p->chaos_first
                            + (int)apg_pcg_below(&rng, (uint32_t)p->chaos_count)];
                    cg = apg_bin_pool[p->chaos_first
                            + (int)apg_pcg_below(&rng, (uint32_t)p->chaos_count)];
                    cb = apg_bin_pool[p->chaos_first
                            + (int)apg_pcg_below(&rng, (uint32_t)p->chaos_count)];
                    if (!p->sig || p->def_tuple < 0)
                        break;
                    if (strcmp(cr, apg_bin_pool[p->first + p->def_tuple * 3])
                     || strcmp(cg, apg_bin_pool[p->first + p->def_tuple * 3 + 1])
                     || strcmp(cb, apg_bin_pool[p->first + p->def_tuple * 3 + 2]))
                        break;
                }
                if (!apg_accum_put(&acc, p->name_r, cr)
                    || !apg_accum_put(&acc, p->name_g, cg)
                    || !apg_accum_put(&acc, p->name_b, cb))
                    goto overflow;
                plan->chaos_assigns += 3;
                if (p->name_custom) {
                    if (!apg_accum_put(&acc, p->name_custom, "1"))
                        goto overflow;
                    plan->chaos_assigns++;
                }
                continue;
            }
            if (p->sig && p->count > 1 && p->def_tuple >= 0) {
                /* fallback (a palette with no ladder): whole non-default tuple */
                idx = (int)apg_pcg_below(&rng, (uint32_t)(p->count - 1));
                if (idx >= p->def_tuple)
                    idx++;
                if (idx >= p->count)
                    idx = p->count - 1;
            } else {
                idx = (int)apg_pcg_below(&rng, (uint32_t)p->count);
            }
            if (!apg_accum_put(&acc, p->name_r, apg_bin_pool[p->first + idx * 3])
                || !apg_accum_put(&acc, p->name_g, apg_bin_pool[p->first + idx * 3 + 1])
                || !apg_accum_put(&acc, p->name_b, apg_bin_pool[p->first + idx * 3 + 2]))
                goto overflow;
            plan->chaos_assigns += 3;
            if (p->name_custom) {
                if (!apg_accum_put(&acc, p->name_custom, "1"))
                    goto overflow;
                plan->chaos_assigns++;
            }
        }
        /* correlation caps: a top-half driver forces the driven axis into
         * its bottom half (deterministic remap of the already-drawn bin). */
        for (i = 0; i < APG_CORRS; i++) {
            const apg_domain_t *dr = apg2_find_domain(apg_correlations[i].driver);
            const apg_domain_t *dn = apg2_find_domain(apg_correlations[i].driven);
            int vi, di, half;
            const char *val = NULL;
            if (!dr || !dn)
                continue;
            for (vi = 0; vi < acc.count; vi++)
                if (!strcmp(acc.names[vi], dr->name)) {
                    val = acc.values[vi];
                    break;
                }
            if (!val)
                continue;
            di = apg2_domain_index_of(dr, val);
            if (di < 0 || di <= (dr->count - 1) / 2)
                continue;               /* driver in its bottom half: no cap */
            for (vi = 0; vi < acc.count; vi++)
                if (!strcmp(acc.names[vi], dn->name)) {
                    int cur = apg2_domain_index_of(dn, acc.values[vi]);
                    half = (dn->count + 1) / 2;
                    if (cur > (dn->count - 1) / 2)
                        acc.values[vi] = apg_bin_pool[dn->first + (cur % half)];
                    break;
                }
        }
        /* lane guard: an active family whose placement lanes were ALL
         * rolled to 0 would render nothing while its master stays on —
         * force the primary lane back to 1 (deterministic fix-up). */
        {
            static const char *const lane_sets[][4] = {
                { "cl_avfx_surface_materials_mold_walls",
                  "cl_avfx_surface_materials_mold_floors", NULL, NULL },
                { "cl_avfx_surface_materials_brick_walls",
                  "cl_avfx_surface_materials_brick_floors", NULL, NULL },
                { "cl_avfx_surface_materials_cracks_walls",
                  "cl_avfx_surface_materials_cracks_floors", NULL, NULL },
                { "cl_avfx_surface_materials_greenery_walls",
                  "cl_avfx_surface_materials_greenery_floors", NULL, NULL },
                { "cl_avfx_volclouds_l1_enable",
                  "cl_avfx_volclouds_l2_enable",
                  "cl_avfx_volclouds_l3_enable", NULL },
            };
            int s, li, vi2;
            for (s = 0; s < (int)(sizeof(lane_sets) / sizeof(lane_sets[0])); s++) {
                int assigned = 0, zero = 0, first_vi = -1;
                for (li = 0; lane_sets[s][li]; li++) {
                    for (vi2 = 0; vi2 < acc.count; vi2++) {
                        if (strcmp(acc.names[vi2], lane_sets[s][li]))
                            continue;
                        assigned++;
                        if (!strcmp(acc.values[vi2], "0"))
                            zero++;
                        if (first_vi < 0)
                            first_vi = vi2;
                        break;
                    }
                }
                if (assigned && assigned == li && zero == assigned)
                    acc.values[first_vi] = "1";
            }
        }
    }

    plan->refl_ssr = apg_apply_tier_policies_(req, &acc, &rng,
                                             act.matv[APG_MATV_BRICK]);
    apg_apply_coverage_zone_(req, &acc, act.matv, act.coverings);
    plan->coverage_full = (req->coverage_sel == APG_COVERAGE_FULL);
    if (!apg_apply_surface_presence_policy_(req, &acc, &act))
        goto overflow;

    /* ---- 13. exact body/traffic masters, LAST ----------------------------
     * Recipes, tier policies and Full-chaos domains may carry historical
     * values for these names.  The two selectors own the final decision, so
     * this override must be the last writer before flattening. */
    for (i = 0; i < APG_BODYF_COUNT; i++) {
        apg_accum_put(&acc, apg_body_families[i].master,
                      act.body[i] ? "1" : "0");
        if (apg_body_families[i].master2)
            apg_accum_put(&acc, apg_body_families[i].master2,
                          act.body[i] ? "1" : "0");
    }
    for (i = 0; i < APG_TRAFFICF_COUNT; i++)
        apg_accum_put(&acc, apg_traffic_families[i].master,
                      act.traffic[i] ? "1" : "0");
    apg_accum_put(&acc, "cl_avfx_meteors_comets",
                  act.traffic[APG_TRAFFICF_IMPACTS]
                  || act.traffic[APG_TRAFFICF_METEORS]
                  || act.traffic[APG_TRAFFICF_COMETS] ? "1" : "0");

    /* ---- 14. flatten, hash, validate ------------------------------------- */
    if (!apg_extend_coverings_(req, &acc)
        || !apg_apply_surface_objects_(req, &acc)
        || !apg_apply_top_tier_quality_(req, &acc)
        || !apg_apply_object_shadows_(req, &acc)
        || !apg_accum_put(&acc, "cl_avfx_rain_puddle_surface_objects",
                          req->tier >= APG_TIER_ULTRA ? "1" : "0"))
        goto overflow;
    plan->surf_grass = atoi(apg_accum_value_(&acc, "cl_avfx_surface_grass")) != 0;
    plan->assign_count = acc.count;
    for (i = 0; i < acc.count; i++) {
        plan->names[i] = acc.names[i];
        plan->values[i] = acc.values[i];
    }
    plan->hash = apg_plan_hash(plan);
    if (!APG_ValidatePlan(plan, plan->err, sizeof(plan->err))) {
        plan->assign_count = 0;
        return APG_ERR_VALIDATION;
    }
    return APG_OK;

overflow:
    apg_seterr(plan->err, sizeof(plan->err), "plan overflow");
    plan->assign_count = 0;
    return APG_ERR_VALIDATION;
}

apg_result_t APG_BuildPlan(const apg_request_t *req, apg_plan_t *plan)
{
    if (!plan)
        return APG_ERR_BAD_REQUEST;
    memset(plan, 0, sizeof(*plan));
    if (!req || req->tier < 0 || req->tier >= APG_TIER_COUNT
        || req->chaos < 0 || req->chaos >= APG_CHAOS_COUNT
        || req->profile_sel < 0 || req->profile_sel >= APG_PROFILE_SEL_COUNT
        || req->air_sel < 0 || req->air_sel >= APG_AIR_SEL_COUNT
        || req->sky_sel < 0 || req->sky_sel >= APG_SKY_SEL_COUNT
        || !apg_valid_celestial_selector(req->celestial_sel)
        || req->traffic_sel < 0 || req->traffic_sel >= APG_TRAFFIC_SEL_COUNT
        || req->atmosphere_sel < 0 || req->atmosphere_sel >= APG_ATMO_SEL_COUNT
        || req->surfaces_sel < 0 || req->surfaces_sel >= APG_SURF_SEL_COUNT
        || req->objects_sel < 0 || req->objects_sel > APG_OBJECTS_LEGACY
        || req->water_sel < 0 || req->water_sel >= APG_WATER_SEL_COUNT
        || req->materials_sel < 0
        || req->materials_sel >= APG_PRESENCE_SEL_COUNT
        || req->wildlife_sel < 0
        || req->wildlife_sel >= APG_PRESENCE_SEL_COUNT
        || req->coverage_sel < 0
        || req->coverage_sel >= APG_COVERAGE_SEL_COUNT) {
        apg_seterr(plan->err, sizeof(plan->err), "request out of range");
        return APG_ERR_BAD_REQUEST;
    }

    if (req->objects_sel >= APG_OBJECTS_GRASS && req->objects_sel < APG_OBJECTS_SEL_COUNT
        && req->tier < APG_TIER_BALANCED) {
        apg_seterr(plan->err, sizeof(plan->err), "surface objects need Balanced quality or higher");
        return APG_ERR_VALIDATION;
    }

    /* Reasonable + every family selector at Random == the accepted scene
     * planner, with the same narrowly-scoped catalog metal extension. */
    if (req->chaos == APG_CHAOS_REASONABLE
        && req->sky_sel == APG_SKY_RANDOM
        && req->celestial_sel == APG_CEL_RANDOM
        && req->traffic_sel == APG_TRAFFIC_RANDOM
        && req->atmosphere_sel == APG_ATMO_RANDOM
        && req->surfaces_sel == APG_SURF_RANDOM
        && req->water_sel == APG_WATER_RANDOM
        && req->materials_sel == APG_PRESENCE_RANDOM
        && req->wildlife_sel == APG_PRESENCE_RANDOM
        && req->coverage_sel == APG_COVERAGE_RANDOM) {
        apg_result_t r = apg_build_reasonable_legacy_(req, plan);
        plan->chaos = APG_CHAOS_REASONABLE;
        plan->sky_identity = APG_SKY_RANDOM;   /* legacy does not resolve it */
        return r;
    }

    /* Reasonable with FIXED family selectors: curated rows only — run the
     * v2 resolver with the chaos overlays disabled (chaos stays REASONABLE
     * inside apg_build_full_v2_, which skips stage 13). */
    return apg_build_full_v2_(req, plan);
}
