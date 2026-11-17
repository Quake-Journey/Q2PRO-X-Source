/*
 * Q2PRO-X 1.5 — AVFX Preset Generator, pure planner core (Full Chaos v2).
 *
 * ENGINE-FREE by contract: no engine includes, no cvar access, no I/O, no
 * globals mutated by planning.  Compiled standalone by the planner harness
 * (TZ 2026-08-21 §4; TZ 2026-08-22 §6/§8.1), so every planning rule is
 * provable without rendering.
 *
 * v2 (TZ 2026-08-22, PO split 2026-08-24): adds the Chaos level and family
 * selectors, including independent Celestial Bodies and Meteors/Ships.
 * Chaos=Reasonable with every new selector at Random reproduces the ACCEPTED
 * first-generator scene choices byte-identically EXCEPT the PO-approved
 * 2026-09-05 material-ID-only metal extension and 2026-09-07 Extra Ultra
 * quality / floor-and-slope mirror policy (original golden vectors,
 * tools/data/avfx_generator_golden_reasonable.txt).  Chaos=Full layers typed,
 * quantized appearance domains (values verbatim from accepted presets) over
 * the active families only. Both modes can choose all catalog metal recipes
 * for active floor/wall layers without changing unrelated scene choices.
 *
 * PO reflection policy (corrected by the PO on 2026-08-23): MODEL reflections
 * of entities in water/puddles are eligible at Ultra AND Extra; SSR / scene
 * reflections were never part of that rule and follow the tier policy; the
 * Mirror Surfaces system (cl_avfx_surface_mirror*) stays Extra-only.
 */

#ifndef CLIENT_AVFX_PRESET_GENERATOR_CORE_H
#define CLIENT_AVFX_PRESET_GENERATOR_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Generator tiers, exactly the six TZ §3.1 states in menu order. */
typedef enum {
    APG_TIER_ULTRA_PERF = 0,
    APG_TIER_PERF       = 1,
    APG_TIER_BALANCED   = 2,   /* fresh-install default */
    APG_TIER_QUALITY    = 3,
    APG_TIER_ULTRA      = 4,   /* model reflections eligible; NO mirrors */
    APG_TIER_EXTRA      = 5,   /* Ultra effects + floor/slope mirrors at Ultra */
    APG_TIER_COUNT
} apg_tier_t;

/* Chaos level (TZ 2026-08-22 §3.1), menu order.  Full is the default. */
typedef enum {
    APG_CHAOS_FULL       = 0,
    APG_CHAOS_REASONABLE = 1,
    APG_CHAOS_COUNT
} apg_chaos_t;

/* Main atmosphere selector (§3.2 of the original TZ), menu order. */
typedef enum {
    APG_PROFILE_RANDOM = 0,
    APG_PROFILE_OFF    = 1,
    APG_PROFILE_RAIN   = 2,
    APG_PROFILE_SNOW   = 3,
    APG_PROFILE_ASH    = 4,
    APG_PROFILE_DUST   = 5,
    APG_PROFILE_MIST   = 6,
    APG_PROFILE_SEL_COUNT
} apg_profile_sel_t;

/* Airborne impurity selector (§3.3), menu order. */
typedef enum {
    APG_AIR_RANDOM = 0,
    APG_AIR_OFF    = 1,
    APG_AIR_ASH    = 2,
    APG_AIR_DUST   = 3,
    APG_AIR_MIST   = 4,
    APG_AIR_SEL_COUNT
} apg_air_sel_t;

/* Sky selector (TZ 2026-08-22 §3.3), menu order. */
typedef enum {
    APG_SKY_RANDOM  = 0,
    APG_SKY_MAP     = 1,
    APG_SKY_WEATHER = 2,
    APG_SKY_BLUE    = 3,
    APG_SKY_STARS   = 4,
    APG_SKY_SPACE   = 5,
    APG_SKY_NEBULA  = 6,
    APG_SKY_SUNNY   = 7,
    APG_SKY_MYSTIC  = 8,
    APG_SKY_SEL_COUNT
} apg_sky_sel_t;

/* Celestial-bodies selector.  The sparse values deliberately preserve the
 * already-shipped numeric identities for Sun/Planets/Black Hole while the
 * removed Stars/Moon/Meteors/Comets/Ships states are no longer valid here.
 * Stars belong to Sky; moving objects belong to apg_traffic_sel_t. */
typedef enum {
    APG_CEL_RANDOM    = 0,
    APG_CEL_OFF       = 1,
    APG_CEL_SUN       = 3,
    APG_CEL_PLANETS   = 5,
    APG_CEL_BLACKHOLE = 9,
    APG_CEL_ALL       = 10,
    APG_CEL_SEL_COUNT
} apg_cel_sel_t;

/* Meteors and ships selector, menu order.  Random is the default. */
typedef enum {
    APG_TRAFFIC_RANDOM  = 0,
    APG_TRAFFIC_OFF     = 1,
    APG_TRAFFIC_ALL     = 2,
    APG_TRAFFIC_IMPACTS = 3,
    APG_TRAFFIC_METEORS = 4,
    APG_TRAFFIC_COMETS  = 5,
    APG_TRAFFIC_SHIPS   = 6,
    APG_TRAFFIC_SEL_COUNT
} apg_traffic_sel_t;

/* Atmospheric effects selector (TZ 2026-08-22 §3.4), menu order. */
typedef enum {
    APG_ATMO_RANDOM    = 0,
    APG_ATMO_OFF       = 1,
    APG_ATMO_LIGHTNING = 2,
    APG_ATMO_VOLFOG    = 3,
    APG_ATMO_CLOUDS    = 4,
    APG_ATMO_FOGCLOUDS = 5,
    APG_ATMO_ALL       = 6,
    APG_ATMO_SEL_COUNT
} apg_atmo_sel_t;

/* Surfaces selector (TZ 2026-08-22 §3.5), menu order. */
typedef enum {
    APG_SURF_RANDOM    = 0,
    APG_SURF_OFF       = 1,
    APG_SURF_MATERIALS = 2,
    APG_SURF_COVERINGS = 3,
    APG_SURF_GRASS     = 4,
    APG_SURF_WILDLIFE  = 5,
    APG_SURF_ALL       = 6,
    APG_SURF_SEL_COUNT
} apg_surf_sel_t;

/* Independent Surface Objects selector. LEGACY is reserved for historical
 * planner fixtures; the live adapter exposes only Random through Leaves. */
typedef enum {
    APG_OBJECTS_RANDOM, APG_OBJECTS_OFF, APG_OBJECTS_ALL,
    APG_OBJECTS_GRASS, APG_OBJECTS_IVY, APG_OBJECTS_FERNS,
    APG_OBJECTS_RUBBLE, APG_OBJECTS_SOIL, APG_OBJECTS_LEAVES,
    APG_OBJECTS_SEL_COUNT,
    APG_OBJECTS_LEGACY = APG_OBJECTS_SEL_COUNT
} apg_objects_sel_t;

/* Final participation policy for a specific generated family.  The broad
 * Surfaces selector makes the preliminary choice; these selectors either
 * preserve it byte-for-byte (Random) or override it authoritatively. */
typedef enum {
    APG_PRESENCE_RANDOM = 0,
    APG_PRESENCE_ALWAYS = 1,
    APG_PRESENCE_OFF    = 2,
    APG_PRESENCE_SEL_COUNT
} apg_presence_sel_t;

/* Surface coverage zone (PO 2026-08-23), menu order.  Full is the DEFAULT:
 * every surface-material family that has a coverage amount is driven to full
 * coverage, so levels read as properly finished instead of patchy.  Wildlife
 * (crawlers), wall-water runoff and Surface Drawings are deliberately NOT
 * touched by this — runoff and wildlife keep the behaviour they have today and
 * drawings never take part in generation at all. */
typedef enum {
    APG_COVERAGE_RANDOM = 0,
    APG_COVERAGE_FULL   = 1,
    APG_COVERAGE_SEL_COUNT
} apg_coverage_sel_t;

/* Water and puddles selector (TZ 2026-08-22 §3.6), menu order. */
typedef enum {
    APG_WATER_RANDOM  = 0,
    APG_WATER_OFF     = 1,
    APG_WATER_WATER   = 2,
    APG_WATER_PUDDLES = 3,
    APG_WATER_BOTH    = 4,
    APG_WATER_SEL_COUNT
} apg_water_sel_t;

/* Resolved identities in cl_avfx_preset value space (0=Off..5=Mist). */
enum {
    APG_ID_OFF = 0, APG_ID_RAIN = 1, APG_ID_SNOW = 2,
    APG_ID_ASH = 3, APG_ID_DUST = 4, APG_ID_MIST = 5
};

/* Body-family bit indices (plan->celestial mask).  Stars are owned by the Sky
 * selector, but remain represented here because Black Hole requires them. */
enum {
    APG_BODYF_STARS = 0, APG_BODYF_SUN, APG_BODYF_MOON, APG_BODYF_PLANETS,
    APG_BODYF_BLACKHOLE, APG_BODYF_COUNT
};

/* Moving sky-object family bits (plan->traffic mask). */
enum {
    APG_TRAFFICF_IMPACTS = 0, APG_TRAFFICF_METEORS,
    APG_TRAFFICF_COMETS, APG_TRAFFICF_SHIPS, APG_TRAFFICF_COUNT
};

/* Surface-material variant bit indices (plan->mat_variants mask).
 * Corrective iteration 2026-08-22: Surfaces=All/fixed-Materials enables all
 * five; Random draws a bounded non-empty subset; each variant gates its own
 * appearance domains so a disabled variant's children never vary. */
enum {
    APG_MATV_MOLD = 0, APG_MATV_BRICK, APG_MATV_CRACKS, APG_MATV_GREENERY,
    APG_MATV_WALLWATER, APG_MATV_COUNT
};

typedef struct {
    int      tier;          /* apg_tier_t */
    int      chaos;         /* apg_chaos_t */
    int      profile_sel;   /* apg_profile_sel_t */
    int      air_sel;       /* apg_air_sel_t */
    int      sky_sel;       /* apg_sky_sel_t */
    int      celestial_sel; /* apg_cel_sel_t */
    int      traffic_sel;   /* apg_traffic_sel_t */
    int      atmosphere_sel;/* apg_atmo_sel_t */
    int      surfaces_sel;  /* apg_surf_sel_t */
    int      objects_sel;   /* apg_objects_sel_t, independent of materials */
    int      water_sel;     /* apg_water_sel_t */
    int      materials_sel; /* apg_presence_sel_t; 7 Surface Materials
                             * families, excluding Wildlife/Drawings/grass */
    int      wildlife_sel;  /* apg_presence_sel_t; Wildlife only */
    int      coverage_sel;  /* apg_coverage_sel_t (0 = Random keeps today's
                             * behaviour, so a zeroed request is unchanged) */
    uint64_t seed;
} apg_request_t;

#define APG_PLAN_MAX_ASSIGN  1024
#define APG_PLAN_MAX_PICKS   24

typedef enum {
    APG_OK = 0,
    APG_ERR_BAD_REQUEST,        /* out-of-range selector/tier */
    APG_ERR_IMPOSSIBLE_PAIR,    /* fixed Off+air / fixed identical pair (§3.3) */
    APG_ERR_TIER_UNAVAILABLE,   /* fixed family below its minimum tier */
    APG_ERR_IMPOSSIBLE_COMBO,   /* fixed lightning/puddles vs fixed profile */
    APG_ERR_VALIDATION,         /* internal plan validation failed */
} apg_result_t;

typedef struct {
    /* resolved request */
    int      tier;
    int      chaos;
    int      profile;           /* APG_ID_* effective primary identity */
    int      air;               /* 0=off 1=ash 2=dust 3=mist (cvar space) */
    bool     storm;             /* rain+storm recipe chosen */
    uint64_t seed;
    uint64_t hash;              /* stable FNV-1a-64 over the resolved plan */

    /* resolved v2 family state (summary + tests) */
    unsigned celestial;         /* bitmask of APG_BODYF_* */
    unsigned traffic;           /* bitmask of APG_TRAFFICF_* */
    int      sky_identity;      /* apg_sky_sel_t actually applied (never RANDOM) */
    bool     lightning, volfog, clouds;
    bool     volclouds_on;      /* volumetric layer family specifically */
    bool     surf_materials, surf_coverings, surf_grass, surf_wildlife;
    unsigned mat_variants;      /* APG_MATV_* bitmask actually enabled */
    bool     water_on, puddles_on;
    bool     coverage_full;     /* the full-coverage zone was applied */
    /* refl_ordinary = the MODEL-reflection slice was picked (Ultra+);
     * refl_ssr      = the tier policy turned water SSR on (Quality+);
     * refl_mirror   = the Mirror Surfaces slice was picked (Extra).
     * SSR has its own flag because it is not part of the model slice — the
     * summary would otherwise report "no reflections" on a Quality plan that
     * does render screen-space reflections. */
    bool     refl_ordinary, refl_ssr, refl_mirror;
    int      chaos_assigns;     /* how many Full-chaos overlay values landed */

    /* ordered, duplicate-free assignments (names/values point into the
     * static catalog or static literals; nothing to free) */
    int         assign_count;
    const char *names[APG_PLAN_MAX_ASSIGN];
    const char *values[APG_PLAN_MAX_ASSIGN];

    /* chosen catalog rows for the human summary */
    int         pick_count;
    const char *pick_ids[APG_PLAN_MAX_PICKS];

    int  cost_total;
    int  cost_budget;           /* tier envelope plus explicit Always costs */

    char err[192];              /* English reason text on failure */
} apg_plan_t;

/* Build and validate one complete plan in memory.  Touches nothing global.
 * On any non-OK result the plan carries zero assignments. */
apg_result_t APG_BuildPlan(const apg_request_t *req, apg_plan_t *plan);

/* Structural validation only (also called internally by APG_BuildPlan). */
bool APG_ValidatePlan(const apg_plan_t *plan, char *err, size_t err_size);

/* The generator-side exclusion predicate (TZ §6). */
bool APG_GeneratorExcludedName(const char *name);

/* PO 2026-09-07: Ultra/Extra may only turn off the excluded Surface Volumes LOD.
 * The family remains outside recipes, chaos, and lower-tier reset ownership. */
bool APG_TopTierVolumeLodOff(int tier, const char *name, const char *value);

/* Reflection families under the PO policy as corrected on 2026-08-23:
 *  - MODEL reflections (water/puddle reflections of entities): Ultra and
 *    Extra.  This is the class the mandatory rule was always about;
 *  - SCENE / SSR reflections and the shared liquid-warp parameters: NOT in
 *    that rule — the tier policy governs them (water SSR from Quality up);
 *  - Mirror Surfaces (cl_avfx_surface_mirror*): Extra only, unchanged. */
bool APG_ModelReflectionName(const char *name);
bool APG_SceneReflectionName(const char *name);
bool APG_OrdinaryReflectionName(const char *name);   /* model or scene */
bool APG_MirrorSurfaceName(const char *name);
bool APG_ReflectionName(const char *name);   /* any of the three */

/* Catalog introspection for the harness (row ids are stable). */
int         APG_CatalogRowCount(void);
const char *APG_CatalogRowId(int index);
const char *APG_CatalogRowSource(int index);
int         APG_CatalogRowTierMin(int index);
int         APG_CatalogRowCost(int index);

/* Full-chaos domain introspection for the harness. */
int         APG_DomainCount(void);
const char *APG_DomainFamily(int index);
const char *APG_DomainName(int index);
int         APG_DomainBinCount(int index);
const char *APG_DomainBin(int index, int bin);
int         APG_DomainSig(int index);        /* 1 = signature style axis */
int         APG_DomainDefBin(int index);     /* default bin index or -1 */
int         APG_PaletteCount(void);
const char *APG_PaletteFamily(int index);
const char *APG_PaletteNameR(int index);
int         APG_PaletteTupleCount(int index);
int         APG_PaletteSig(int index);       /* 1 = signature palette */
int         APG_PaletteDefTuple(int index);  /* default tuple index or -1 */
const char *APG_PaletteComp(int index, int tuple, int comp); /* r=0 g=1 b=2 */
/* Q2PRO-X 1.6 SPRGB-1: the Custom companion a particle-colour palette
 * forces on with the rolled colour (NULL when the palette has none), and
 * the size of its per-channel Full-chaos ladder. */
const char *APG_PaletteNameCustom(int index);
int         APG_PaletteChaosCount(int index);
/* Every catalog key/value pair, so a harness can prove that a whole
 * ownership domain never entered the generator data. */
int         APG_KvCount(void);
const char *APG_KvName(int index);

/* Tier budget table (harness cross-checks monotonicity). */
int APG_TierBudget(int tier);

/* The catalog data manifest (input SHA256 from the generator script). */
const char *APG_DataManifest(void);

#endif /* CLIENT_AVFX_PRESET_GENERATOR_CORE_H */
