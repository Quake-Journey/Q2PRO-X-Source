/*
 * Q2PRO-X 1.5 AVFX Surface Coverings — client (CPU) owner.
 *
 * One deep module, one renderer family bit, two independent layer instances.
 * Owns the cvar schema, the generated catalog, the single canonical clamp of
 * every control and the CPU resolve of a Material Recipe into the constants the
 * shared evaluator consumes as uniforms.  The renderer never learns a recipe
 * name, a category or a Material ID meaning; the menu never holds its own copy
 * of the catalog.
 */
#include "client.h"
#include "avfx.h"
#include "avfx_surface_coverings.h"

/* Same archive policy as every other Surface Materials control: preset-owned
 * LOCAL state, so the AVFX preset writer picks the whole schema up by prefix. */
#define CV_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

#include "avfx_surface_coverings_catalog.inc"

/* ------------------------------------------------------------------------- */
/* Cvar schema — identical for both layers, different prefixes and defaults.  */
/* ------------------------------------------------------------------------- */
typedef struct {
    cvar_t *master;
    cvar_t *material;
    cvar_t *floors;
    cvar_t *walls;
    cvar_t *ceilings;
    cvar_t *alpha;
    cvar_t *coverage;
    cvar_t *coverage_softness;
    cvar_t *scale;
    cvar_t *rotation;
    cvar_t *stretch;
    cvar_t *tint_r;
    cvar_t *tint_g;
    cvar_t *tint_b;
    cvar_t *distribution;
    cvar_t *distribution_scale;
    cvar_t *distribution_reach;
    cvar_t *distribution_softness;
    cvar_t *distribution_direction;
    cvar_t *relief;
    cvar_t *depth;
    cvar_t *cavity;
    cvar_t *roughness;
    cvar_t *metal_reflection;
    cvar_t *metal_anisotropy;
    cvar_t *metal_antialias;
    cvar_t *motion_mode;
    cvar_t *motion_strength;
    cvar_t *motion_speed;
    cvar_t *motion_scale;
    cvar_t *motion_direction;
    cvar_t *motion_turbulence;
} coverings_cvars_t;

static coverings_cvars_t s_cv[Q2PX_COVERINGS_LAYERS];
static cvar_t *s_cv_order;
static bool    s_registered;

static const char *const s_prefix[Q2PX_COVERINGS_LAYERS] = {
    "cl_avfx_surface_materials_floor_surfaces",
    "cl_avfx_surface_materials_wall_surfaces",
};

/* Defaults differ in exactly one place — which receiver lane the layer's NAME
 * suggests.  Everything else is identical, which is what makes the two layers
 * one schema instead of two products (TZ §8). */
static const char *const s_default_floors[Q2PX_COVERINGS_LAYERS] = { "1", "0" };
static const char *const s_default_walls[Q2PX_COVERINGS_LAYERS]  = { "0", "1" };

static cvar_t *cov_get_(int layer, const char *suffix, const char *def)
{
    char name[MAX_QPATH];

    Q_snprintf(name, sizeof(name), "%s%s", s_prefix[layer], suffix);
    return Cvar_Get(name, def, CV_FLAGS);
}

void CL_AVFX_SurfaceCoverings_RegisterCvars(void)
{
    if (s_registered)
        return;
    s_registered = true;

    for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++) {
        coverings_cvars_t *c = &s_cv[i];
        c->master                 = cov_get_(i, "", "0");
        c->material               = cov_get_(i, "_material", "1");
        c->floors                 = cov_get_(i, "_floors", s_default_floors[i]);
        c->walls                  = cov_get_(i, "_walls",  s_default_walls[i]);
        c->ceilings               = cov_get_(i, "_ceilings", "0");
        c->alpha                  = cov_get_(i, "_alpha", "0.82");
        c->coverage               = cov_get_(i, "_coverage", "0.85");
        c->coverage_softness      = cov_get_(i, "_coverage_softness", "0.25");
        c->scale                  = cov_get_(i, "_scale", "1");
        c->rotation               = cov_get_(i, "_rotation", "0");
        c->stretch                = cov_get_(i, "_stretch", "1");
        c->tint_r                 = cov_get_(i, "_tint_r", "1");
        c->tint_g                 = cov_get_(i, "_tint_g", "1");
        c->tint_b                 = cov_get_(i, "_tint_b", "1");
        c->distribution           = cov_get_(i, "_distribution", "1");
        c->distribution_scale     = cov_get_(i, "_distribution_scale", "1");
        c->distribution_reach     = cov_get_(i, "_distribution_reach", "0.70");
        c->distribution_softness  = cov_get_(i, "_distribution_softness", "0.25");
        c->distribution_direction = cov_get_(i, "_distribution_direction", "0");
        c->relief                 = cov_get_(i, "_relief", "0.60");
        c->depth                  = cov_get_(i, "_depth", "0.45");
        c->cavity                 = cov_get_(i, "_cavity", "0.25");
        c->roughness              = cov_get_(i, "_roughness", "1");
        c->metal_reflection       = cov_get_(i, "_metal_reflection", "1");
        c->metal_anisotropy       = cov_get_(i, "_metal_anisotropy", "1");
        c->metal_antialias        = cov_get_(i, "_metal_antialias", "1");
        c->motion_mode            = cov_get_(i, "_motion_mode", "0");
        c->motion_strength        = cov_get_(i, "_motion_strength", "0");
        c->motion_speed           = cov_get_(i, "_motion_speed", "1");
        c->motion_scale           = cov_get_(i, "_motion_scale", "1");
        c->motion_direction       = cov_get_(i, "_motion_direction", "0");
        c->motion_turbulence      = cov_get_(i, "_motion_turbulence", "0.30");
    }
    s_cv_order = Cvar_Get("cl_avfx_surface_materials_coverings_order", "0", CV_FLAGS);
}

/* ------------------------------------------------------------------------- */
/* Reset commands                                                            */
/* ------------------------------------------------------------------------- */
static void cov_reset_layer_(int layer)
{
    cvar_t *const *p = (cvar_t *const *)&s_cv[layer];
    size_t n = sizeof(coverings_cvars_t) / sizeof(cvar_t *);

    for (size_t i = 0; i < n; i++)
        if (p[i])
            Cvar_SetByVar(p[i], p[i]->default_string, FROM_CODE);
}

static void cov_defaults_floor_f(void)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    cov_reset_layer_(Q2PX_COVERINGS_LAYER_FLOOR);
    Com_Printf("Q2PRO-X AVFX: Floor Surfaces reset to defaults.\n");
}

static void cov_defaults_wall_f(void)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    cov_reset_layer_(Q2PX_COVERINGS_LAYER_WALL);
    Com_Printf("Q2PRO-X AVFX: Wall Surfaces reset to defaults.\n");
}

static void cov_defaults_all_f(void)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++)
        cov_reset_layer_(i);
    Cvar_SetByVar(s_cv_order, s_cv_order->default_string, FROM_CODE);
    Com_Printf("Q2PRO-X AVFX: Surface Coverings reset to defaults.\n");
}

void CL_AVFX_SurfaceCoverings_RegisterCommands(void)
{
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_floor_surfaces",
                   cov_defaults_floor_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_wall_surfaces",
                   cov_defaults_wall_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_coverings",
                   cov_defaults_all_f);
}

/* ------------------------------------------------------------------------- */
/* Catalog access                                                            */
/* ------------------------------------------------------------------------- */
static const q2px_coverings_recipe_t *cov_table_(q2px_coverings_layer_id_t layer)
{
    return layer == Q2PX_COVERINGS_LAYER_WALL ? q2px_coverings_wall_recipes
                                              : q2px_coverings_floor_recipes;
}

static const q2px_coverings_category_t *cov_cats_(q2px_coverings_layer_id_t layer)
{
    return layer == Q2PX_COVERINGS_LAYER_WALL ? q2px_coverings_wall_categories
                                              : q2px_coverings_floor_categories;
}

int CL_AVFX_SurfaceCoverings_RecipeCount(void)
{
    return Q2PX_COVERINGS_RECIPES;
}

int CL_AVFX_SurfaceCoverings_CategoryCount(void)
{
    return (int)(sizeof(q2px_coverings_floor_categories)
                 / sizeof(q2px_coverings_floor_categories[0]));
}

const q2px_coverings_recipe_t *CL_AVFX_SurfaceCoverings_Recipe(
    q2px_coverings_layer_id_t layer, int id)
{
    if (id < 1 || id > Q2PX_COVERINGS_RECIPES)
        return NULL;
    return &cov_table_(layer)[id - 1];
}

const q2px_coverings_category_t *CL_AVFX_SurfaceCoverings_Category(
    q2px_coverings_layer_id_t layer, int index)
{
    if (index < 0 || index >= CL_AVFX_SurfaceCoverings_CategoryCount())
        return NULL;
    return &cov_cats_(layer)[index];
}

const char *CL_AVFX_SurfaceCoverings_LayerTitle(q2px_coverings_layer_id_t layer,
                                                bool russian)
{
    if (layer == Q2PX_COVERINGS_LAYER_WALL)
        return russian ? "Поверхности для стен" : "Wall Surfaces";
    return russian ? "Поверхности для пола" : "Floor Surfaces";
}

/* ------------------------------------------------------------------------- */
/* Normalisation                                                             */
/* ------------------------------------------------------------------------- */
static int   clampi_(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float clampf_(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* One documented rule for every enumerated selector, shared by menu, runtime,
 * reset, diagnostics and guard: round to nearest, then clamp. */
static int  sel_(const cvar_t *cv, int lo, int hi)
{
    return clampi_((int)lroundf(cv->value), lo, hi);
}

static float deg2rad_(float deg)
{
    while (deg > 180.0f)  deg -= 360.0f;
    while (deg < -180.0f) deg += 360.0f;
    return deg * (float)(M_PI / 180.0);
}

int CL_AVFX_SurfaceCoverings_SelectedMaterial(q2px_coverings_layer_id_t layer)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    return sel_(s_cv[layer].material, 1, Q2PX_COVERINGS_RECIPES);
}

void CL_AVFX_SurfaceCoverings_SetMaterial(q2px_coverings_layer_id_t layer, int id)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    Cvar_SetInteger(s_cv[layer].material,
                    clampi_(id, 1, Q2PX_COVERINGS_RECIPES), FROM_MENU);
}

/* A layer is VISIBLE when its master is on, at least one receiver lane is on,
 * and neither alpha nor coverage is zero.  This is the same predicate the
 * family bit and the renderer's per-lane gate use, so "requested" can never
 * mean "linked, ready and drawing nothing" (the trap Hard Rule #18 names). */
static bool cov_layer_visible_(int layer)
{
    const coverings_cvars_t *c = &s_cv[layer];

    if (!c->master || c->master->integer == 0)
        return false;
    if (!(c->floors->integer || c->walls->integer || c->ceilings->integer))
        return false;
    if (clampf_(c->alpha->value, 0.0f, 1.0f) <= 0.0f)
        return false;
    if (clampf_(c->coverage->value, 0.0f, 1.0f) <= 0.0f)
        return false;
    return true;
}

bool CL_AVFX_SurfaceCoverings_AnyLayerVisible(void)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++)
        if (cov_layer_visible_(i))
            return true;
    return false;
}

/* ------------------------------------------------------------------------- */
/* Module clock                                                              */
/* ------------------------------------------------------------------------- */
/* ONE unscaled accumulator owned by this module (TZ §12).  A layer's published
 * phase is this clock multiplied by that layer's own speed, so the two layers
 * are independent while only one integration site exists — and the clock never
 * enters a shader, resource or eligibility key. */
static float s_clock;

void CL_AVFX_SurfaceCoverings_AdvanceClock(float dt)
{
    if (!(dt > 0.0f))
        return;                          /* NaN / negative -> hold */
    if (dt > 0.1f)
        dt = 0.1f;                       /* clamp long hitches */
    s_clock += dt;
    if (s_clock > 100000.0f)
        s_clock -= 100000.0f;            /* wrap; every motion envelope is periodic */
}

void CL_AVFX_SurfaceCoverings_ResetTimeline(void)
{
    s_clock = 0.0f;
}

/* ------------------------------------------------------------------------- */
/* Resolve                                                                   */
/* ------------------------------------------------------------------------- */
void CL_AVFX_SurfaceCoverings_Resolve(
    r_avfx_coverings_layer_t out[Q2PX_COVERINGS_LAYERS], int *out_order)
{
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    memset(out, 0, sizeof(out[0]) * Q2PX_COVERINGS_LAYERS);
    if (out_order)
        *out_order = clampi_(s_cv_order->integer, 0, 1);

    for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++) {
        const coverings_cvars_t *c = &s_cv[i];
        r_avfx_coverings_layer_t *o = &out[i];
        bool visible = cov_layer_visible_(i);

        /* The master is folded into every lane, so an invisible layer leaves
         * ALL of them false and the evaluator branch is unreachable rather than
         * merely invisible. */
        o->floors   = visible && c->floors->integer   != 0;
        o->walls    = visible && c->walls->integer    != 0;
        o->ceilings = visible && c->ceilings->integer != 0;

        o->material = sel_(c->material, 1, Q2PX_COVERINGS_RECIPES);
        o->alpha             = clampf_(c->alpha->value, 0.0f, 1.0f);
        o->coverage          = clampf_(c->coverage->value, 0.0f, 1.0f);
        o->coverage_softness = clampf_(c->coverage_softness->value, 0.01f, 1.0f);
        o->scale             = clampf_(c->scale->value, 0.125f, 8.0f);
        o->rotation          = deg2rad_(clampf_(c->rotation->value, -180.0f, 180.0f));
        o->stretch           = clampf_(c->stretch->value, 0.25f, 4.0f);
        o->tint_r            = clampf_(c->tint_r->value, 0.0f, 3.0f);
        o->tint_g            = clampf_(c->tint_g->value, 0.0f, 3.0f);
        o->tint_b            = clampf_(c->tint_b->value, 0.0f, 3.0f);
        o->distribution      = sel_(c->distribution, 0, 6);
        o->distribution_scale = clampf_(c->distribution_scale->value, 0.125f, 8.0f);
        o->distribution_reach = clampf_(c->distribution_reach->value, 0.0f, 1.0f);
        o->distribution_softness =
            clampf_(c->distribution_softness->value, 0.01f, 1.0f);
        o->distribution_direction =
            deg2rad_(clampf_(c->distribution_direction->value, -180.0f, 180.0f));
        o->relief    = clampf_(c->relief->value, 0.0f, 1.0f);
        o->depth     = clampf_(c->depth->value, 0.0f, 1.0f);
        o->cavity    = clampf_(c->cavity->value, 0.0f, 1.0f);
        o->roughness = clampf_(c->roughness->value, 0.0f, 2.0f);
        o->metal_reflection = isfinite(c->metal_reflection->value) ? clampf_(c->metal_reflection->value, 0.0f, 2.0f) : 1.0f;
        o->metal_anisotropy = isfinite(c->metal_anisotropy->value) ? clampf_(c->metal_anisotropy->value, 0.0f, 2.0f) : 1.0f;
        o->metal_antialias = isfinite(c->metal_antialias->value) ? clampf_(c->metal_antialias->value, 0.0f, 2.0f) : 1.0f;

        o->motion_mode      = sel_(c->motion_mode, 0, 4);
        o->motion_strength  = clampf_(c->motion_strength->value, 0.0f, 2.0f);
        o->motion_speed     = clampf_(c->motion_speed->value, 0.0f, 4.0f);
        o->motion_scale     = clampf_(c->motion_scale->value, 0.125f, 8.0f);
        o->motion_direction =
            deg2rad_(clampf_(c->motion_direction->value, -180.0f, 180.0f));
        o->motion_turbulence = clampf_(c->motion_turbulence->value, 0.0f, 1.0f);
        /* Mode Off or exact zero strength is a real no-motion path, not a
         * cheap animation: the published phase is exactly zero, so the shader
         * cannot pick up a moving field through a rounding accident. */
        o->phase = (o->motion_mode > 0 && o->motion_strength > 0.0f)
                 ? s_clock * o->motion_speed : 0.0f;

        /* CPU recipe resolve — the ONLY place a Material ID is interpreted. */
        const q2px_coverings_recipe_t *r =
            CL_AVFX_SurfaceCoverings_Recipe((q2px_coverings_layer_id_t)i,
                                            o->material);
        if (!r)
            r = cov_table_((q2px_coverings_layer_id_t)i);      /* id 1 fallback */
        o->basis_layer           = r->basis;
        o->recipe_scale_m        = r->scale_m;
        o->recipe_contrast       = r->contrast;
        o->recipe_structure_gain = r->structure_gain;
        o->recipe_breakup        = r->breakup;
        o->recipe_category       = r->category;
        o->recipe_motif          = r->motif;
        o->recipe_motif_scale    = r->motif_scale;
        o->recipe_motif_amount   = r->motif_amount;
        o->recipe_motif_aspect   = r->motif_aspect;
        o->recipe_height_gain    = r->height_gain;
        o->recipe_normal_gain    = r->normal_gain;
        o->recipe_cavity_gain    = r->cavity_gain;
        o->recipe_rough_base     = r->rough_base;
        o->recipe_rough_range    = r->rough_range;
        o->recipe_anisotropy     = r->anisotropy;
        o->recipe_metalness = clampf_(r->metalness, 0.0f, 1.0f);
        o->recipe_conductor_strength = clampf_(r->conductor_strength, 0.0f, 1.0f);
        o->recipe_reflection_strength = clampf_(r->reflection_strength, 0.0f, 1.0f);
        o->recipe_oxidation = clampf_(r->oxidation, 0.0f, 1.0f);
        memcpy(o->recipe_palette, r->palette, sizeof(o->recipe_palette));
    }
}
