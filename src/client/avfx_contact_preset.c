/*
 * avfx_contact_preset.c -- Q2PRO-X 1.6 Player Contact Effects preset domain.
 *
 * One descriptor registry drives everything here (see the header and
 * src/client/avfx_contact_preset_data.inc).  Registration, defaults, the
 * schema dump, the snapshot writer, the Factory catalog, the twelve global
 * user slots and the live configuration snapshot all walk THAT table; there is
 * no second name list, and nothing in this file reads or writes an ordinary
 * AVFX cvar, music state, mod policy or a surface dataset.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_contact.h"
#include "avfx_contact_preset.h"

#include <math.h>

/* Established local Q2PRO-X archive policy. */
#define CP_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

#define Q2PX_CONTACT_OWN_OWNED   true
#define Q2PX_CONTACT_OWN_SESSION false

/* ------------------------------------------------------------------ */
/* The descriptor table.                                               */
/* ------------------------------------------------------------------ */

#define Q2PX_CONTACT_CVAR(n, d, t, lo, hi, g, own) \
    { n, d, Q2PX_CPT_##t, lo, hi, Q2PX_CPG_##g, Q2PX_CONTACT_OWN_##own, \
      Q2PX_CW_COUNT },

#define Q2PX_CONTACT_WEAPON(id, ENUM, en, live, corpse, decal, vapor, debris, debris_size) \
    { "cl_avfx_contact_weapon_" #id "_enable",       en,     Q2PX_CPT_BOOL,  \
      0.00f, 1.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_live_blood",   live,   Q2PX_CPT_FLOAT, \
      0.00f, 4.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_corpse_blood", corpse, Q2PX_CPT_FLOAT, \
      0.00f, 4.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_decal",        decal,  Q2PX_CPT_FLOAT, \
      0.00f, 4.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_vaporize",     vapor,  Q2PX_CPT_BOOL,  \
      0.00f, 1.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_debris",       debris, Q2PX_CPT_FLOAT, \
      0.00f, 4.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },                 \
    { "cl_avfx_contact_weapon_" #id "_debris_size", debris_size, Q2PX_CPT_FLOAT, \
      0.25f, 4.00f, Q2PX_CPG_WEAPON, true, Q2PX_CW_##ENUM },

static const q2px_contact_desc_t cp_desc[] = {
#include "avfx_contact_preset_data.inc"
};

#undef Q2PX_CONTACT_CVAR
#undef Q2PX_CONTACT_WEAPON

#define CP_DESC_COUNT ((int)(sizeof(cp_desc) / sizeof(cp_desc[0])))

static cvar_t *cp_var[CP_DESC_COUNT];
static bool    cp_registered;

/* ------------------------------------------------------------------ */
/* Factory catalog (TZ 9.2).  Ids only; no arbitrary path is accepted. */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *id;
    const char *path;
} cp_factory_t;

static const cp_factory_t cp_factory[] = {
    { "balanced",        "q2pro-x/contact_fx/factory/basic/cf_b_balanced.cfg"  },
    { "cinematic_extra", "q2pro-x/contact_fx/factory/extra/cf_x_cinematic.cfg" },
    /* PO 2026-08-29: the PO's own snapshot shipped as an Extra profile. */
    { "bloody_world",    "q2pro-x/contact_fx/factory/extra/cf_x_bloody_world.cfg" },
};

#define CP_FACTORY_COUNT ((int)(sizeof(cp_factory) / sizeof(cp_factory[0])))

int CL_AVFX_ContactPreset_FactoryCount(void) { return CP_FACTORY_COUNT; }

const char *CL_AVFX_ContactPreset_FactoryId(int index)
{
    if (index < 0 || index >= CP_FACTORY_COUNT)
        return NULL;
    return cp_factory[index].id;
}

const char *CL_AVFX_ContactPreset_FactoryPath(int index)
{
    if (index < 0 || index >= CP_FACTORY_COUNT)
        return NULL;
    return cp_factory[index].path;
}

/* ------------------------------------------------------------------ */
/* Registry access.                                                    */
/* ------------------------------------------------------------------ */

int CL_AVFX_ContactPreset_DescCount(void) { return CP_DESC_COUNT; }

const q2px_contact_desc_t *CL_AVFX_ContactPreset_Desc(int index)
{
    if (index < 0 || index >= CP_DESC_COUNT)
        return NULL;
    return &cp_desc[index];
}

const q2px_contact_desc_t *CL_AVFX_ContactPreset_FindDesc(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < CP_DESC_COUNT; i++)
        if (!strcmp(cp_desc[i].name, name))
            return &cp_desc[i];
    return NULL;
}

void CL_AVFX_ContactPreset_Register(void)
{
    if (cp_registered)
        return;
    for (int i = 0; i < CP_DESC_COUNT; i++)
        cp_var[i] = Cvar_Get(cp_desc[i].name, cp_desc[i].def, CP_FLAGS);
    cp_registered = true;
}

/* ------------------------------------------------------------------ */
/* Value resolution.  Invalid / NaN falls back to the Factory default. */
/* ------------------------------------------------------------------ */

static float cp_clamped(int index)
{
    const q2px_contact_desc_t *d = &cp_desc[index];
    cvar_t *var = cp_var[index];
    float v;

    if (!var)
        return (float)atof(d->def);
    v = var->value;
    if (!(v == v))                      /* NaN never reaches a budget */
        v = (float)atof(d->def);
    if (v < d->min_value)
        v = d->min_value;
    if (v > d->max_value)
        v = d->max_value;
    return v;
}

/* Named lookups are resolved ONCE into these indices so the per-frame
 * configuration snapshot never walks the whole table by string. */
static struct {
    bool ready;
    int  master, quality, distance, lod;
    int source_player, source_demos, source_monsters, source_multiplayer;
    int  blood, blood_model, blood_spray, blood_surface, blood_corpse, blood_water;
    int  blood_amount, blood_sustained, corpse_flow;
    int  model_lifetime, surface_lifetime, corpse_lifetime;
    int  blood_r, blood_g, blood_b, blood_alpha;
    int  blood_velocity, blood_spread, blood_size, blood_gravity, blood_drag,
         blood_viscosity;
    int  decals, decal_lifetime, decal_size, decal_alpha, decal_roughness;
    int  debris, debris_amount, debris_size, debris_lifetime, debris_gravity;
    int  blood_scene_reflection, blood_scene_reflection_strength,
         blood_scene_reflection_quality;
    int  blood_model_reflection, blood_model_reflection_strength,
         blood_model_reflection_quality;
    int  blood_model_reflection_weapons, blood_model_reflection_armor,
         blood_model_reflection_items, blood_model_reflection_actors,
         blood_model_reflection_projectiles;
    int  blood_reflection_distort, blood_reflection_distort_speed;
    int  vaporize, vapor_residue_lifetime, vapor_smoke_lifetime;
    int  vapor_residue, vapor_smoke, vapor_smoke_height, vapor_heat_haze;
    int  max_targets, max_droplets, max_probes, max_model, max_surface,
         max_decals, max_vapor, max_debris;
    int  weapon_enable[Q2PX_CW_COUNT];
    int  weapon_live[Q2PX_CW_COUNT];
    int  weapon_corpse[Q2PX_CW_COUNT];
    int  weapon_decal[Q2PX_CW_COUNT];
    int  weapon_vapor[Q2PX_CW_COUNT];
    int  weapon_debris[Q2PX_CW_COUNT];
    int  weapon_debris_size[Q2PX_CW_COUNT];
} cp_idx;

static int cp_index_of(const char *suffix)
{
    char full[128];
    Q_snprintf(full, sizeof(full), "cl_avfx_contact%s%s",
               suffix[0] ? "_" : "", suffix);
    for (int i = 0; i < CP_DESC_COUNT; i++)
        if (!strcmp(cp_desc[i].name, full))
            return i;
    return -1;
}

static void cp_build_index(void)
{
    if (cp_idx.ready)
        return;

    cp_idx.master           = cp_index_of("");
    cp_idx.source_player = cp_index_of("source_player");
    cp_idx.source_demos = cp_index_of("source_demos");
    cp_idx.source_monsters = cp_index_of("source_monsters");
    cp_idx.source_multiplayer = cp_index_of("source_multiplayer");
    cp_idx.quality          = cp_index_of("quality");
    cp_idx.distance         = cp_index_of("distance");
    cp_idx.lod              = cp_index_of("lod");
    cp_idx.blood            = cp_index_of("blood");
    cp_idx.blood_model      = cp_index_of("blood_model");
    cp_idx.blood_spray      = cp_index_of("blood_spray");
    cp_idx.blood_surface    = cp_index_of("blood_surface");
    cp_idx.blood_corpse     = cp_index_of("blood_corpse");
    cp_idx.blood_water      = cp_index_of("blood_water");
    cp_idx.blood_amount     = cp_index_of("blood_amount");
    cp_idx.blood_sustained  = cp_index_of("blood_sustained");
    cp_idx.corpse_flow      = cp_index_of("blood_corpse_flow");
    cp_idx.model_lifetime   = cp_index_of("blood_model_lifetime");
    cp_idx.surface_lifetime = cp_index_of("blood_surface_lifetime");
    cp_idx.corpse_lifetime  = cp_index_of("blood_corpse_lifetime");
    cp_idx.blood_r          = cp_index_of("blood_r");
    cp_idx.blood_g          = cp_index_of("blood_g");
    cp_idx.blood_b          = cp_index_of("blood_b");
    cp_idx.blood_alpha      = cp_index_of("blood_alpha");
    cp_idx.blood_velocity   = cp_index_of("blood_velocity");
    cp_idx.blood_spread     = cp_index_of("blood_spread");
    cp_idx.blood_size       = cp_index_of("blood_size");
    cp_idx.blood_gravity    = cp_index_of("blood_gravity");
    cp_idx.blood_drag       = cp_index_of("blood_drag");
    cp_idx.blood_viscosity  = cp_index_of("blood_viscosity");
    cp_idx.decals           = cp_index_of("decals");
    cp_idx.decal_lifetime   = cp_index_of("decal_lifetime");
    cp_idx.decal_size       = cp_index_of("decal_size");
    cp_idx.decal_alpha      = cp_index_of("decal_alpha");
    cp_idx.decal_roughness  = cp_index_of("decal_roughness");
    cp_idx.debris           = cp_index_of("debris");
    cp_idx.debris_amount    = cp_index_of("debris_amount");
    cp_idx.debris_size      = cp_index_of("debris_size");
    cp_idx.debris_lifetime  = cp_index_of("debris_lifetime");
    cp_idx.debris_gravity   = cp_index_of("debris_gravity");
    cp_idx.blood_scene_reflection = cp_index_of("blood_scene_reflection");
    cp_idx.blood_scene_reflection_strength =
        cp_index_of("blood_scene_reflection_strength");
    cp_idx.blood_scene_reflection_quality =
        cp_index_of("blood_scene_reflection_quality");
    cp_idx.blood_model_reflection = cp_index_of("blood_model_reflection");
    cp_idx.blood_model_reflection_strength =
        cp_index_of("blood_model_reflection_strength");
    cp_idx.blood_model_reflection_quality =
        cp_index_of("blood_model_reflection_quality");
    cp_idx.blood_model_reflection_weapons =
        cp_index_of("blood_model_reflection_weapons");
    cp_idx.blood_model_reflection_armor =
        cp_index_of("blood_model_reflection_armor");
    cp_idx.blood_model_reflection_items =
        cp_index_of("blood_model_reflection_items");
    cp_idx.blood_model_reflection_actors =
        cp_index_of("blood_model_reflection_actors");
    cp_idx.blood_model_reflection_projectiles =
        cp_index_of("blood_model_reflection_projectiles");
    cp_idx.blood_reflection_distort = cp_index_of("blood_reflection_distort");
    cp_idx.blood_reflection_distort_speed =
        cp_index_of("blood_reflection_distort_speed");
    cp_idx.vapor_residue    = cp_index_of("vapor_residue");
    cp_idx.vapor_smoke      = cp_index_of("vapor_smoke");
    cp_idx.vapor_smoke_height = cp_index_of("vapor_smoke_height");
    cp_idx.vapor_heat_haze  = cp_index_of("vapor_heat_haze");
    cp_idx.vaporize         = cp_index_of("vaporize");
    cp_idx.vapor_residue_lifetime = cp_index_of("vapor_residue_lifetime");
    cp_idx.vapor_smoke_lifetime   = cp_index_of("vapor_smoke_lifetime");
    cp_idx.max_targets      = cp_index_of("max_targets");
    cp_idx.max_droplets     = cp_index_of("max_droplets");
    cp_idx.max_probes       = cp_index_of("max_collision_probes");
    cp_idx.max_model        = cp_index_of("max_model_marks");
    cp_idx.max_surface      = cp_index_of("max_surface_blood");
    cp_idx.max_decals       = cp_index_of("max_decals");
    cp_idx.max_vapor        = cp_index_of("max_vapor");
    cp_idx.max_debris       = cp_index_of("max_debris");

    for (int w = 0; w < Q2PX_CW_COUNT; w++) {
        cp_idx.weapon_enable[w] = -1;
        cp_idx.weapon_live[w]   = -1;
        cp_idx.weapon_corpse[w] = -1;
        cp_idx.weapon_decal[w]  = -1;
        cp_idx.weapon_vapor[w]  = -1;
        cp_idx.weapon_debris[w] = -1;
        cp_idx.weapon_debris_size[w] = -1;
    }
    for (int i = 0; i < CP_DESC_COUNT; i++) {
        const q2px_contact_desc_t *d = &cp_desc[i];
        const char *tail;
        if (d->weapon >= Q2PX_CW_COUNT)
            continue;
        tail = strrchr(d->name, '_');
        if (!tail)
            continue;
        if (!strcmp(d->name + strlen(d->name) - 7, "_enable"))
            cp_idx.weapon_enable[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 11, "_live_blood"))
            cp_idx.weapon_live[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 13, "_corpse_blood"))
            cp_idx.weapon_corpse[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 6, "_decal"))
            cp_idx.weapon_decal[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 9, "_vaporize"))
            cp_idx.weapon_vapor[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 12, "_debris_size"))
            cp_idx.weapon_debris_size[d->weapon] = i;
        else if (!strcmp(d->name + strlen(d->name) - 7, "_debris"))
            cp_idx.weapon_debris[d->weapon] = i;
    }
    cp_idx.ready = true;
}

/* Immutable per-tier safety ceilings (TZ 8.3).  The effective cap is always
 * the LOWER of the user's cap and the tier ceiling. */
typedef struct {
    int droplets, probes, model, surface, decals, vapor, debris;
} cp_tier_t;

static const cp_tier_t cp_tier[4] = {
    {  192,  48,  32, 128,  192,  48, 128 },   /* Low   */
    {  384,  96,  64, 256,  384,  96, 256 },   /* Basic */
    {  768, 192,  96, 384,  512, 128, 512 },   /* High  */
    { 1536, 320, 160, 768, 1024, 256, 1024 },  /* Extra */
};

static int cp_min_i(int a, int b) { return a < b ? a : b; }

void CL_AVFX_ContactPreset_Config(q2px_contact_config_t *out)
{
    const cp_tier_t *tier;
    int q;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    CL_AVFX_ContactPreset_Register();
    cp_build_index();

    /* The effective AVFX master, including the global disable. */
    out->master_avfx = CL_AVFX_MasterEnabled();
    out->layer = cp_clamped(cp_idx.master) != 0.0f;

    /* Nothing below is read when the layer is off: the caller's zero-work
     * contract is the master gate, and the core refuses every entry point. */
    if (!out->master_avfx || !out->layer)
        return;
    out->source_player = cp_clamped(cp_idx.source_player) != 0.0f;
    out->source_demos = cp_clamped(cp_idx.source_demos) != 0.0f;
    out->source_monsters = cp_clamped(cp_idx.source_monsters) != 0.0f;
    out->source_multiplayer = cp_clamped(cp_idx.source_multiplayer) != 0.0f;

    q = (int)cp_clamped(cp_idx.quality);
    if (q < 0) q = 0;
    if (q > 3) q = 3;
    tier = &cp_tier[q];

    out->quality  = q;
    out->distance = cp_clamped(cp_idx.distance);
    out->lod      = cp_clamped(cp_idx.lod);

    out->blood         = cp_clamped(cp_idx.blood) != 0.0f;
    out->blood_model   = cp_clamped(cp_idx.blood_model) != 0.0f;
    out->blood_spray   = cp_clamped(cp_idx.blood_spray) != 0.0f;
    out->blood_surface = cp_clamped(cp_idx.blood_surface) != 0.0f;
    out->blood_corpse  = cp_clamped(cp_idx.blood_corpse) != 0.0f;
    out->blood_water   = cp_clamped(cp_idx.blood_water) != 0.0f;
    out->decals        = cp_clamped(cp_idx.decals) != 0.0f;
    out->debris        = cp_clamped(cp_idx.debris) != 0.0f;
    out->vaporize      = cp_clamped(cp_idx.vaporize) != 0.0f;

    out->debris_amount = cp_clamped(cp_idx.debris_amount);
    out->debris_size = cp_clamped(cp_idx.debris_size);
    out->debris_gravity = cp_clamped(cp_idx.debris_gravity);
    out->debris_lifetime_ms =
        (uint32_t)(cp_clamped(cp_idx.debris_lifetime) * 1000.0f);
    out->blood_scene_reflection =
        cp_clamped(cp_idx.blood_scene_reflection) != 0.0f;
    out->blood_scene_reflection_strength =
        cp_clamped(cp_idx.blood_scene_reflection_strength);
    out->blood_scene_reflection_quality =
        (int)cp_clamped(cp_idx.blood_scene_reflection_quality);
    out->blood_model_reflection =
        cp_clamped(cp_idx.blood_model_reflection) != 0.0f;
    out->blood_model_reflection_strength =
        cp_clamped(cp_idx.blood_model_reflection_strength);
    out->blood_model_reflection_quality =
        (int)cp_clamped(cp_idx.blood_model_reflection_quality);
    out->blood_reflection_distort =
        cp_clamped(cp_idx.blood_reflection_distort);
    out->blood_reflection_distort_speed =
        cp_clamped(cp_idx.blood_reflection_distort_speed);

    out->blood_amount    = cp_clamped(cp_idx.blood_amount);
    out->blood_sustained = cp_clamped(cp_idx.blood_sustained);
    out->corpse_flow     = cp_clamped(cp_idx.corpse_flow);

    out->model_lifetime_ms   = (uint32_t)(cp_clamped(cp_idx.model_lifetime) * 1000.0f);
    out->surface_lifetime_ms = (uint32_t)(cp_clamped(cp_idx.surface_lifetime) * 1000.0f);
    out->corpse_lifetime_ms  = (uint32_t)(cp_clamped(cp_idx.corpse_lifetime) * 1000.0f);
    out->decal_lifetime_ms   = (uint32_t)(cp_clamped(cp_idx.decal_lifetime) * 1000.0f);
    out->vapor_residue_lifetime_ms =
        (uint32_t)(cp_clamped(cp_idx.vapor_residue_lifetime) * 1000.0f);
    out->vapor_smoke_lifetime_ms =
        (uint32_t)(cp_clamped(cp_idx.vapor_smoke_lifetime) * 1000.0f);

    out->max_targets = (int)cp_clamped(cp_idx.max_targets);
    out->max_droplets =
        cp_min_i((int)cp_clamped(cp_idx.max_droplets), tier->droplets);
    out->max_collision_probes =
        cp_min_i((int)cp_clamped(cp_idx.max_probes), tier->probes);
    out->max_model_marks =
        cp_min_i((int)cp_clamped(cp_idx.max_model), tier->model);
    out->max_surface_blood =
        cp_min_i((int)cp_clamped(cp_idx.max_surface), tier->surface);
    out->max_decals =
        cp_min_i((int)cp_clamped(cp_idx.max_decals), tier->decals);
    out->max_vapor =
        cp_min_i((int)cp_clamped(cp_idx.max_vapor), tier->vapor);
    out->max_debris =
        cp_min_i((int)cp_clamped(cp_idx.max_debris), tier->debris);

    for (int w = 0; w < Q2PX_CW_COUNT; w++) {
        out->weapon_enable[w] = cp_idx.weapon_enable[w] >= 0
            ? cp_clamped(cp_idx.weapon_enable[w]) != 0.0f : false;
        out->weapon_live_blood[w] = cp_idx.weapon_live[w] >= 0
            ? cp_clamped(cp_idx.weapon_live[w]) : 0.0f;
        out->weapon_corpse_blood[w] = cp_idx.weapon_corpse[w] >= 0
            ? cp_clamped(cp_idx.weapon_corpse[w]) : 0.0f;
        out->weapon_decal[w] = cp_idx.weapon_decal[w] >= 0
            ? cp_clamped(cp_idx.weapon_decal[w]) : 0.0f;
        out->weapon_vaporize[w] = cp_idx.weapon_vapor[w] >= 0
            ? cp_clamped(cp_idx.weapon_vapor[w]) != 0.0f : false;
        out->weapon_debris[w] = cp_idx.weapon_debris[w] >= 0
            ? cp_clamped(cp_idx.weapon_debris[w]) : 0.0f;
        out->weapon_debris_size[w] = cp_idx.weapon_debris_size[w] >= 0
            ? cp_clamped(cp_idx.weapon_debris_size[w]) : 1.0f;
    }
}

/* ------------------------------------------------------------------ */
/* Typed reads for the Adapter.  Every one is clamped by the registry.  */
/* ------------------------------------------------------------------ */

/* One helper so every typed read goes through the registry index, never
 * through a repeated cvar-name literal. */
static float cp_indexed(int index)
{
    CL_AVFX_ContactPreset_Register();
    cp_build_index();
    return index >= 0 ? cp_clamped(index) : 0.0f;
}

void CL_AVFX_ContactPreset_BloodColor(float *r, float *g, float *b, float *a)
{
    cp_build_index();
    if (r) *r = cp_indexed(cp_idx.blood_r);
    if (g) *g = cp_indexed(cp_idx.blood_g);
    if (b) *b = cp_indexed(cp_idx.blood_b);
    if (a) *a = cp_indexed(cp_idx.blood_alpha);
}

void CL_AVFX_ContactPreset_SprayScales(float *velocity, float *spread,
                                       float *size)
{
    cp_build_index();
    if (velocity) *velocity = cp_indexed(cp_idx.blood_velocity);
    if (spread)   *spread   = cp_indexed(cp_idx.blood_spread);
    if (size)     *size     = cp_indexed(cp_idx.blood_size);
}

void CL_AVFX_ContactPreset_PhysicsScales(float *gravity, float *drag)
{
    cp_build_index();
    if (gravity) *gravity = cp_indexed(cp_idx.blood_gravity);
    if (drag)    *drag    = cp_indexed(cp_idx.blood_drag);
}

void CL_AVFX_ContactPreset_DecalScales(float *size, float *alpha,
                                       float *roughness)
{
    cp_build_index();
    if (size)      *size      = cp_indexed(cp_idx.decal_size);
    if (alpha)     *alpha     = cp_indexed(cp_idx.decal_alpha);
    if (roughness) *roughness = cp_indexed(cp_idx.decal_roughness);
}

void CL_AVFX_ContactPreset_VaporScales(float *residue, float *smoke,
                                       float *height)
{
    cp_build_index();
    if (residue) *residue = cp_indexed(cp_idx.vapor_residue);
    if (smoke)   *smoke   = cp_indexed(cp_idx.vapor_smoke);
    if (height)  *height  = cp_indexed(cp_idx.vapor_smoke_height);
}

float CL_AVFX_ContactPreset_Viscosity(void)
{
    cp_build_index();
    return cp_indexed(cp_idx.blood_viscosity);
}

bool CL_AVFX_ContactPreset_HeatHazeWanted(void)
{
    cp_build_index();
    return cp_indexed(cp_idx.vapor_heat_haze) != 0.0f;
}

bool CL_AVFX_ContactSceneReflectWanted(void)
{
    cp_build_index();
    return CL_AVFX_MasterEnabled()
        && cp_indexed(cp_idx.master) != 0.0f
        && cp_indexed(cp_idx.blood_surface) != 0.0f
        && cp_indexed(cp_idx.blood_scene_reflection) != 0.0f
        && cp_indexed(cp_idx.blood_scene_reflection_strength) > 0.001f;
}

void CL_AVFX_ContactSceneReflectParams(float out[4])
{
    if (!out)
        return;
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (!CL_AVFX_ContactSceneReflectWanted())
        return;
    out[0] = cp_indexed(cp_idx.blood_scene_reflection_strength);
    out[1] = cp_indexed(cp_idx.blood_scene_reflection_quality);
    out[2] = cp_indexed(cp_idx.blood_reflection_distort);
    out[3] = cp_indexed(cp_idx.blood_reflection_distort_speed);
}

bool CL_AVFX_ContactModelReflectWanted(void)
{
    cp_build_index();
    if (!CL_AVFX_MasterEnabled()
        || cp_indexed(cp_idx.master) == 0.0f
        || cp_indexed(cp_idx.blood_surface) == 0.0f
        || cp_indexed(cp_idx.blood_model_reflection) == 0.0f
        || cp_indexed(cp_idx.blood_model_reflection_strength) <= 0.001f)
        return false;
    return cp_indexed(cp_idx.blood_model_reflection_weapons) != 0.0f
        || cp_indexed(cp_idx.blood_model_reflection_armor) != 0.0f
        || cp_indexed(cp_idx.blood_model_reflection_items) != 0.0f
        || cp_indexed(cp_idx.blood_model_reflection_actors) != 0.0f
        || cp_indexed(cp_idx.blood_model_reflection_projectiles) != 0.0f;
}

void CL_AVFX_ContactModelReflectParams(float out[4])
{
    if (!out)
        return;
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (!CL_AVFX_ContactModelReflectWanted())
        return;
    out[0] = cp_indexed(cp_idx.blood_model_reflection_strength);
    out[1] = cp_indexed(cp_idx.blood_model_reflection_quality);
    out[2] = cp_indexed(cp_idx.blood_reflection_distort);
    out[3] = cp_indexed(cp_idx.blood_reflection_distort_speed);
}

/* ------------------------------------------------------------------ */
/* Defaults.                                                           */
/* ------------------------------------------------------------------ */

void CL_AVFX_ContactPreset_Defaults(void)
{
    int reset = 0;

    CL_AVFX_ContactPreset_Register();
    for (int i = 0; i < CP_DESC_COUNT; i++) {
        if (!cp_desc[i].preset_owned || !cp_var[i])
            continue;
        Cvar_SetByVar(cp_var[i], cp_desc[i].def, FROM_CODE);
        reset++;
    }
    CL_Q2ProxCfgArmTrustedReset();
    /* Contact transient state only.  The ordinary AVFX weather/sky/water/snow
     * runtime reset is a DIFFERENT domain and is deliberately not touched. */
    CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_PRESET_LOAD);
    Com_Printf("Q2PRO-X Player Contact: %d cvar%s reset to defaults.\n",
               reset, reset == 1 ? "" : "s");
}

/* ------------------------------------------------------------------ */
/* Slot storage.  Twelve GLOBAL slots; real baseq2 files, mod-agnostic. */
/* ------------------------------------------------------------------ */

#define CP_READ_FLAGS   (FS_TYPE_REAL | FS_PATH_BASE)
#define CP_WRITE_FLAGS  (FS_PATH_BASE)

static cvar_t *cp_slot_name[Q2PX_CONTACT_GLOBAL_SLOTS];

bool CL_AVFX_ContactPreset_SlotValid(int slot)
{
    return slot >= 1 && slot <= Q2PX_CONTACT_GLOBAL_SLOTS;
}

static void cp_slot_path(int slot, char *path, size_t size)
{
    Q_snprintf(path, size, "q2pro-x/contact_fx/cf_global_user_%d.cfg", slot);
}

static void cp_slot_temp_path(int slot, char *path, size_t size)
{
    char target[MAX_OSPATH];
    cp_slot_path(slot, target, sizeof(target));
    Q_snprintf(path, size, "%s.tmp", target);
}

static const char *cp_slot_name_cvar(int slot)
{
    return va("cl_avfx_contact_user_preset_name_%d", slot);
}

static cvar_t *cp_slot_name_var(int slot)
{
    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return NULL;
    if (!cp_slot_name[slot - 1])
        cp_slot_name[slot - 1] = Cvar_Get(cp_slot_name_cvar(slot), "", 0);
    return cp_slot_name[slot - 1];
}

/* The PO's preset names are CP1251 bytes by the inputField_t contract.  This
 * helper strips control bytes and trims, and never re-encodes: every byte
 * >= 32 passes through unchanged (Hard Rule #60). */
static void cp_name_clean(const char *src, char *dst, size_t size)
{
    const unsigned char *s = (const unsigned char *)(src ? src : "");
    size_t n = 0;

    if (!dst || size == 0)
        return;
    while (*s && *s <= 32)
        s++;
    for (; *s && n + 1 < size; s++) {
        if (*s < 32 || *s == 127)
            continue;
        dst[n++] = (char)*s;
    }
    while (n > 0 && (unsigned char)dst[n - 1] <= 32)
        n--;
    dst[n] = '\0';
}

static void cp_write_quoted(qhandle_t f, const char *value)
{
    const unsigned char *s = (const unsigned char *)(value ? value : "");

    FS_FPrintf(f, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            FS_FPrintf(f, "\\%c", *s);
        else if (*s >= 32 && *s != 127)
            FS_FPrintf(f, "%c", *s);
    }
    FS_FPrintf(f, "\"");
}

static void cp_write_set(qhandle_t f, const char *name, const char *value)
{
    FS_FPrintf(f, "set %s ", name);
    cp_write_quoted(f, value);
    FS_FPrintf(f, "\n");
}

static int cp_name_cmp(const void *a, const void *b)
{
    const q2px_contact_desc_t *const *da = a;
    const q2px_contact_desc_t *const *db = b;
    return Q_strcasecmp((*da)->name, (*db)->name);
}

/* The ONE ownership collector: every preset-owned descriptor, sorted, exactly
 * once.  The writer and the schema dump both call this. */
static int cp_collect(const q2px_contact_desc_t **out, int max)
{
    int n = 0;
    CL_AVFX_ContactPreset_Register();
    for (int i = 0; i < CP_DESC_COUNT && n < max; i++)
        if (cp_desc[i].preset_owned)
            out[n++] = &cp_desc[i];
    qsort(out, n, sizeof(*out), cp_name_cmp);
    return n;
}

static void cp_write_name_metadata(qhandle_t f, int slot, const char *name)
{
    FS_FPrintf(f, "cl_avfx_contact_preset_set_global_custom_name %d ", slot);
    cp_write_quoted(f, name ? name : "");
    FS_FPrintf(f, "\n");
    FS_FPrintf(f, "// Preset: %s\n",
               (name && *name) ? name : va("Contact %d", slot));
}

static void cp_write_snapshot(qhandle_t f, int slot, const char *custom_name)
{
    const q2px_contact_desc_t *owned[CP_DESC_COUNT];
    int count;

    FS_FPrintf(f, "// Q2PRO-X Player Contact preset: allow this trusted mass "
                  "cvar change through the autosave guard.\n");
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
    if (slot > 0)
        cp_write_name_metadata(f, slot, custom_name);
    FS_FPrintf(f, "// Player Contact Effects snapshot from the current "
                  "settings.  This domain is independent of the ordinary AVFX "
                  "presets and touches nothing outside it.\n\n");

    /* The layer needs the AVFX umbrella on to do anything.  This is an
     * activation prerequisite only: `cl_avfx` stays owned by the ordinary
     * domain and never appears in this domain's schema (TZ 9.1). */
    cp_write_set(f, "cl_avfx", "1");

    count = cp_collect(owned, CP_DESC_COUNT);
    for (int i = 0; i < count; i++) {
        const q2px_contact_desc_t *d = owned[i];
        cvar_t *var = Cvar_Get(d->name, d->def, CP_FLAGS);
        cp_write_set(f, d->name, var ? var->string : d->def);
    }

    FS_FPrintf(f, "\n// Clear the contact transient state after the cvar "
                  "load.  Contact only: no weather, sky, water, snow or "
                  "surface state is touched.\n");
    FS_FPrintf(f, "avfx_contact_reset\n");
    FS_FPrintf(f, "// Let the autosave guard keep this trusted mass change.\n");
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
}

bool CL_AVFX_ContactPreset_SlotExists(int slot)
{
    char path[MAX_OSPATH];
    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return false;
    cp_slot_path(slot, path, sizeof(path));
    return FS_FileExistsEx(path, CP_READ_FLAGS);
}

bool CL_AVFX_ContactPreset_SlotLoadable(int slot)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    int len;
    bool loadable;

    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return false;
    cp_slot_path(slot, path, sizeof(path));
    len = FS_LoadFileEx(path, &raw, CP_READ_FLAGS, TAG_FILESYSTEM);
    loadable = len > 0 && raw
            && strstr((const char *)raw, "avfx_contact_reset") != NULL;
    if (raw)
        FS_FreeFile(raw);
    return loadable;
}

static bool cp_parse_slot_name(const char *text, int slot,
                               char *out, size_t out_size)
{
    const char *p = text;

    if (!text || !out || out_size == 0)
        return false;
    while (p && *p) {
        char *tok = COM_Parse(&p);
        if (!tok || !*tok)
            break;
        if (strcmp(tok, "cl_avfx_contact_preset_set_global_custom_name"))
            continue;
        tok = COM_Parse(&p);
        if (!tok || !*tok)
            return false;
        if (atoi(tok) != slot)
            continue;
        tok = COM_Parse(&p);
        cp_name_clean(tok ? tok : "", out, out_size);
        return out[0] != '\0';
    }
    return false;
}

static bool cp_load_slot_name(int slot, char *out, size_t out_size)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    int len;
    bool ok;

    cp_slot_path(slot, path, sizeof(path));
    len = FS_LoadFileEx(path, &raw, CP_READ_FLAGS, TAG_FILESYSTEM);
    if (len < 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        if (out && out_size)
            out[0] = '\0';
        return false;
    }
    ok = cp_parse_slot_name((const char *)raw, slot, out, out_size);
    FS_FreeFile(raw);
    return ok;
}

void CL_AVFX_ContactPreset_RefreshSlotNames(void)
{
    for (int slot = 1; slot <= Q2PX_CONTACT_GLOBAL_SLOTS; slot++) {
        cvar_t *var = cp_slot_name_var(slot);
        char name[Q2PX_CONTACT_PRESET_NAME_MAX];
        if (!var)
            continue;
        if (cp_load_slot_name(slot, name, sizeof(name)))
            Cvar_SetByVar(var, name, FROM_CODE);
        else
            Cvar_SetByVar(var, "", FROM_CODE);
    }
}

bool CL_AVFX_ContactPreset_SlotDisplayName(int slot, char *out, size_t size)
{
    char clean[Q2PX_CONTACT_PRESET_NAME_MAX];
    cvar_t *var;

    if (!out || size == 0)
        return false;
    out[0] = '\0';
    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return false;

    clean[0] = '\0';
    var = cp_slot_name_var(slot);
    if (var)
        cp_name_clean(var->string, clean, sizeof(clean));
    if (!clean[0])
        cp_load_slot_name(slot, clean, sizeof(clean));
    if (!clean[0])
        Q_strlcpy(clean, va("Contact %d", slot), sizeof(clean));
    Q_strlcpy(out, clean, size);
    return true;
}

/* ------------------------------------------------------------------ */
/* Commands (TZ 9.3).                                                  */
/* ------------------------------------------------------------------ */

static void cp_defaults_f(void)
{
    CL_AVFX_ContactPreset_Defaults();
}

static void cp_schema_dump_f(void)
{
    const q2px_contact_desc_t *owned[CP_DESC_COUNT];
    int count = cp_collect(owned, CP_DESC_COUNT);
    int offset = Cmd_Argc() > 1 ? atoi(Cmd_Argv(1)) : 0;
    int limit = Cmd_Argc() > 2 ? atoi(Cmd_Argv(2)) : count;

    if (offset < 0)
        offset = 0;
    if (limit <= 0 || limit > count)
        limit = count;

    Com_Printf("contact_schema total=%d offset=%d\n", count, offset);
    for (int i = offset; i < count && i < offset + limit; i++) {
        const q2px_contact_desc_t *d = owned[i];
        cvar_t *var = Cvar_Get(d->name, d->def, CP_FLAGS);
        Com_Printf("contact_schema %d %s default=\"%s\" value=\"%s\" "
                   "min=%.4f max=%.4f group=%d owned=1\n",
                   i, d->name, d->def, var ? var->string : d->def,
                   d->min_value, d->max_value, (int)d->group);
    }
    Com_Printf("contact_schema end=%d\n", count);
}

static void cp_load_factory_f(void)
{
    const char *id;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <", Cmd_Argv(0));
        for (int i = 0; i < CP_FACTORY_COUNT; i++)
            Com_Printf("%s%s", i ? "|" : "", cp_factory[i].id);
        Com_Printf(">\n");
        return;
    }
    id = Cmd_Argv(1);
    for (int i = 0; i < CP_FACTORY_COUNT; i++) {
        if (Q_strcasecmp(id, cp_factory[i].id))
            continue;
        /* Only a catalog id is ever accepted; the path is ours, never the
         * user's (TZ 9.3). */
        Cbuf_AddText(&cmd_buffer, va("exec \"%s\"\n", cp_factory[i].path));
        return;
    }
    Com_Printf("%s: unknown Factory preset '%s'\n", Cmd_Argv(0), id);
}

/* Apply Factory defaults to the contact-owned names that a slot written by an
 * older build does not carry.  Existing values in an old slot stay intact. */
static int cp_apply_compat_defaults(const char *text)
{
    int reset = 0;

    CL_AVFX_ContactPreset_Register();
    for (int i = 0; i < CP_DESC_COUNT; i++) {
        const char *p = text;
        bool present = false;
        if (!cp_desc[i].preset_owned || !cp_var[i])
            continue;
        while (p && *p) {
            char *tok = COM_Parse(&p);
            if (!tok || !*tok)
                break;
            if (strcmp(tok, "set") && strcmp(tok, "reset"))
                continue;
            tok = COM_Parse(&p);
            if (tok && !strcmp(tok, cp_desc[i].name)) {
                present = true;
                break;
            }
        }
        if (present)
            continue;
        Cvar_SetByVar(cp_var[i], cp_desc[i].def, FROM_CODE);
        reset++;
    }
    if (reset)
        CL_Q2ProxCfgArmTrustedReset();
    return reset;
}

static void cp_load_global_custom_f(void)
{
    int slot;
    char path[MAX_OSPATH];
    void *raw = NULL;
    int len;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <1..%d>\n", Cmd_Argv(0),
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    if (!CL_AVFX_ContactPreset_SlotValid(slot)) {
        Com_Printf("%s: slot must be 1..%d\n", Cmd_Argv(0),
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return;
    }

    cp_slot_path(slot, path, sizeof(path));
    len = FS_LoadFileEx(path, &raw, CP_READ_FLAGS, TAG_FILESYSTEM);
    if (len <= 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        Com_Printf("%s: slot %d is empty\n", Cmd_Argv(0), slot);
        return;
    }
    if (!strstr((const char *)raw, "avfx_contact_reset")) {
        /* A metadata-only rename stub.  Report it and change nothing. */
        FS_FreeFile(raw);
        Com_Printf("%s: slot %d only carries a name - save this slot first\n",
                   Cmd_Argv(0), slot);
        return;
    }
    cp_apply_compat_defaults((const char *)raw);
    FS_FreeFile(raw);
    Cbuf_AddText(&cmd_buffer, va("exec \"%s\"\n", path));
}

/* Rewrite ONLY the name metadata line of an existing slot, atomically.  When
 * the slot has no file yet a metadata-only stub is created, so a rename made
 * before the first save is not lost.  The rest of the file is copied through
 * byte for byte: a rename must never re-render the user's stored values.
 *
 * The PO's names are CP1251 bytes; nothing here re-encodes them (Hard Rule
 * #60).  The temp is opened in BINARY mode for the same reason the save is
 * (Hard Rule #51). */
static bool cp_rewrite_slot_name(int slot, const char *name)
{
    char path[MAX_OSPATH];
    char temp[MAX_OSPATH];
    void *raw = NULL;
    int len;
    qhandle_t f = 0;
    bool existed;

    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return false;
    cp_slot_path(slot, path, sizeof(path));
    cp_slot_temp_path(slot, temp, sizeof(temp));

    len = FS_LoadFileEx(path, &raw, CP_READ_FLAGS, TAG_FILESYSTEM);
    existed = len > 0 && raw != NULL;

    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | CP_WRITE_FLAGS) < 0 || !f) {
        if (raw)
            FS_FreeFile(raw);
        return false;
    }

    if (!existed) {
        FS_FPrintf(f, "// Q2PRO-X Player Contact preset slot %d - name only.\n",
                   slot);
        cp_write_name_metadata(f, slot, name);
    } else {
        const char *p = (const char *)raw;
        bool wrote_name = false;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl - p) : strlen(p);
            char line[512];
            if (n >= sizeof(line))
                n = sizeof(line) - 1;
            memcpy(line, p, n);
            line[n] = '\0';
            if (!strncmp(line, "cl_avfx_contact_preset_set_global_custom_name",
                         44)) {
                if (!wrote_name) {
                    cp_write_name_metadata(f, slot, name);
                    wrote_name = true;
                }
            } else if (!strncmp(line, "// Preset:", 10)) {
                /* emitted by cp_write_name_metadata above */
            } else {
                FS_FPrintf(f, "%s\n", line);
            }
            if (!nl)
                break;
            p = nl + 1;
        }
        if (!wrote_name)
            cp_write_name_metadata(f, slot, name);
    }
    FS_CloseFile(f);
    if (raw)
        FS_FreeFile(raw);

    if (FS_ReplaceFileEx(temp, path, CP_WRITE_FLAGS)) {
        FS_RemoveFileEx(temp, CP_WRITE_FLAGS);
        return false;
    }
    return true;
}

int CL_AVFX_ContactPreset_SlotCount(void)
{
    return Q2PX_CONTACT_GLOBAL_SLOTS;
}

const char *CL_AVFX_ContactPreset_SlotNameCvar(int slot)
{
    return cp_slot_name_cvar(slot);
}

/* Two slots may not carry the same display name: a duplicate makes the list
 * unreadable and turns Save into a guess.  The modal repairs it instead. */
int CL_AVFX_ContactPreset_FindNameDuplicate(int slot, const char *name)
{
    char clean[Q2PX_CONTACT_PRESET_NAME_MAX];

    cp_name_clean(name, clean, sizeof(clean));
    if (!clean[0])
        return 0;
    for (int other = 1; other <= Q2PX_CONTACT_GLOBAL_SLOTS; other++) {
        char have[Q2PX_CONTACT_PRESET_NAME_MAX];
        if (other == slot || !CL_AVFX_ContactPreset_SlotExists(other))
            continue;
        if (!CL_AVFX_ContactPreset_SlotDisplayName(other, have, sizeof(have)))
            continue;
        if (!Q_strcasecmp(have, clean))
            return other;
    }
    return 0;
}

void CL_AVFX_ContactPreset_CommitSlotName(int slot, const char *name)
{
    char clean[Q2PX_CONTACT_PRESET_NAME_MAX];
    cvar_t *var;

    if (!CL_AVFX_ContactPreset_SlotValid(slot))
        return;
    cp_name_clean(name, clean, sizeof(clean));
    var = cp_slot_name_var(slot);
    if (var)
        Cvar_SetByVar(var, clean, FROM_CODE);
    /* A slot that already has a file keeps its name IN the file, so a rename
     * survives a restart even without a re-save.  A metadata-only stub is
     * created when the slot is still empty; loading one reports "save this
     * slot first" and changes no live cvar. */
    cp_rewrite_slot_name(slot, clean);
}

bool CL_AVFX_ContactPreset_SaveSlot(int slot, bool allow_overwrite)
{
    char target[MAX_OSPATH];
    char temp[MAX_OSPATH];
    char custom_name[Q2PX_CONTACT_PRESET_NAME_MAX];
    cvar_t *name_var;
    qhandle_t f = 0;
    void *check = NULL;
    int check_len;
    bool good;
    int ret;

    /* Slot validation happens BEFORE any filesystem action (TZ 9.3). */
    if (!CL_AVFX_ContactPreset_SlotValid(slot)) {
        Com_Printf("contact preset: slot must be 1..%d\n",
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return false;
    }
    if (!allow_overwrite && CL_AVFX_ContactPreset_SlotExists(slot)) {
        Com_Printf("contact preset: slot %d already exists\n", slot);
        return false;
    }

    cp_slot_path(slot, target, sizeof(target));
    cp_slot_temp_path(slot, temp, sizeof(temp));

    custom_name[0] = '\0';
    name_var = cp_slot_name_var(slot);
    if (name_var)
        cp_name_clean(name_var->string, custom_name, sizeof(custom_name));
    if (!custom_name[0])
        cp_load_slot_name(slot, custom_name, sizeof(custom_name));

    /* Binary mode ONLY.  The commit below compares the temp byte-for-byte
     * against what was rendered, so a text-mode LF -> CRLF translation would
     * refuse every save (Hard Rule #51). */
    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | CP_WRITE_FLAGS) < 0 || !f) {
        Com_Printf("contact preset: failed to open temp %s\n", temp);
        return false;
    }
    cp_write_snapshot(f, slot, custom_name);
    FS_CloseFile(f);

    /* Read the temp back before it becomes the preset: a short write or a
     * full disk is caught while the live slot is still untouched. */
    check_len = FS_LoadFileEx(temp, &check, CP_READ_FLAGS, TAG_FILESYSTEM);
    good = check_len > 0 && check
        && strstr((const char *)check, "avfx_contact_reset") != NULL
        && strstr((const char *)check, "q2prox_cfg_preset_apply") != NULL;
    if (check)
        FS_FreeFile(check);
    if (!good) {
        FS_RemoveFileEx(temp, CP_WRITE_FLAGS);
        Com_Printf("contact preset: the temp failed read-back validation\n");
        return false;
    }

    ret = allow_overwrite ? FS_ReplaceFileEx(temp, target, CP_WRITE_FLAGS)
                          : FS_RenameFileEx(temp, target, CP_WRITE_FLAGS);
    if (ret) {
        /* The live target is untouched; remove only our own temp sibling. */
        FS_RemoveFileEx(temp, CP_WRITE_FLAGS);
        Com_Printf("contact preset: failed to commit slot %d\n", slot);
        return false;
    }
    CL_AVFX_ContactPreset_RefreshSlotNames();
    return true;
}

static void cp_save_global_custom_f(void)
{
    int slot;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <1..%d>\n", Cmd_Argv(0),
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    /* The console path always allows an overwrite; the menu path routes
     * through the confirmation modal instead. */
    if (CL_AVFX_ContactPreset_SaveSlot(slot, true))
        Com_Printf("%s: slot %d saved\n", Cmd_Argv(0), slot);
}

static void cp_set_global_custom_name_f(void)
{
    int slot;

    if (Cmd_Argc() < 3) {
        Com_Printf("usage: %s <1..%d> \"name\"\n", Cmd_Argv(0),
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    if (!CL_AVFX_ContactPreset_SlotValid(slot)) {
        Com_Printf("%s: slot must be 1..%d\n", Cmd_Argv(0),
                   Q2PX_CONTACT_GLOBAL_SLOTS);
        return;
    }
    CL_AVFX_ContactPreset_CommitSlotName(slot, Cmd_Argv(2));
}

static void cp_reset_f(void)
{
    CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);
}

void CL_AVFX_ContactPreset_RegisterCommands(void)
{
    CL_AVFX_ContactPreset_Register();
    Cmd_AddCommand("cl_avfx_contact_defaults", cp_defaults_f);
    Cmd_AddCommand("cl_avfx_contact_preset_schema_dump", cp_schema_dump_f);
    Cmd_AddCommand("cl_avfx_contact_preset_load_factory", cp_load_factory_f);
    Cmd_AddCommand("cl_avfx_contact_preset_load_global_custom",
                   cp_load_global_custom_f);
    Cmd_AddCommand("cl_avfx_contact_preset_save_global_custom",
                   cp_save_global_custom_f);
    Cmd_AddCommand("cl_avfx_contact_preset_set_global_custom_name",
                   cp_set_global_custom_name_f);
    Cmd_AddCommand("avfx_contact_reset", cp_reset_f);
    CL_AVFX_ContactPreset_RefreshSlotNames();
}
