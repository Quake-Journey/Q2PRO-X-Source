/*
 * Q2PRO-X 1.5 AVFX Surface Coverings — client (CPU) owner, internal API.
 *
 * ONE deep module behind ONE renderer family bit, holding TWO independent layer
 * instances: the Floor Surface Layer and the Wall Surface Layer.  The layer name
 * selects its catalog and its defaults; it does NOT restrict geometry — either
 * layer can be enabled on floors, walls and ceilings independently.
 *
 * The module owns the 128+128 Material Recipe catalogs (generated from the
 * built assets into avfx_surface_coverings_catalog.inc), the cvar schema, the
 * CPU recipe resolve and the per-frame immutable layer snapshots.  The menu
 * picker, the cvar normalizer, the preset writer and the renderer all read the
 * catalog through this module, so no second table can drift from the assets.
 */
#ifndef AVFX_SURFACE_COVERINGS_H
#define AVFX_SURFACE_COVERINGS_H

#include "shared/shared.h"
#include "refresh/refresh.h"

#define Q2PX_COVERINGS_LAYERS 2          /* 0 = Floor Surface, 1 = Wall Surface */

typedef enum {
    Q2PX_COVERINGS_LAYER_FLOOR = 0,
    Q2PX_COVERINGS_LAYER_WALL  = 1,
} q2px_coverings_layer_id_t;

/* One catalog entry.  Everything here is authored by the asset builder from an
 * exact reference photograph; nothing is tuned at runtime. */
typedef struct {
    int         id;                 /* stable catalog id; old 1..128 never move */
    int         basis;              /* basis layer index within the bundle */
    int         category;           /* index into the catalog's category table */
    const char *name_en;
    const char *name_ru;
    float       scale_m;            /* world units covered by one basis tile */
    float       contrast;
    float       structure_gain;
    float       breakup;
    int         motif;              /* analytic macro motif kind */
    float       motif_scale;
    float       motif_amount;
    float       motif_aspect;
    float       height_gain;
    float       normal_gain;
    float       cavity_gain;
    float       rough_base;
    float       rough_range;
    float       anisotropy;
    int         motion;             /* recommended motion policy (not a default) */
    float       metalness;          /* 0..1; old designated recipes default to 0 */
    float       conductor_strength; /* 0..1 multiplier of conductor F0 */
    float       reflection_strength;/* 0..1 bounded analytic environment response */
    float       oxidation;          /* 0..1 local dielectric fraction from mask */
    float       palette[4][3];      /* linear RGB stops, dark -> light */
} q2px_coverings_recipe_t;

typedef struct {
    const char *name_en;
    const char *name_ru;
    int         first_id;           /* 1-based id of the first recipe */
    int         count;
} q2px_coverings_category_t;

void CL_AVFX_SurfaceCoverings_RegisterCvars(void);
void CL_AVFX_SurfaceCoverings_RegisterCommands(void);

/* Contribution to the Surface Materials family mask: non-zero only when at
 * least one layer is genuinely visible on at least one receiver lane, i.e.
 * master on, a lane on, alpha > 0 and coverage > 0.  The caller still gates on
 * the global AVFX master and the Surface Materials subsystem master. */
bool CL_AVFX_SurfaceCoverings_AnyLayerVisible(void);

/* Resolve both layers into the renderer-facing snapshot.  Every control is
 * clamped exactly once here, and the Material ID is resolved on the CPU into
 * the recipe constants the shader consumes as uniforms. */
void CL_AVFX_SurfaceCoverings_Resolve(r_avfx_coverings_layer_t out[Q2PX_COVERINGS_LAYERS],
                                      int *out_order);

/* Advance the module's single unscaled clock; per-layer phase is that clock
 * multiplied by the layer's own speed, so the two layers move independently
 * while only one accumulator exists.  Excluded from every cache key. */
void CL_AVFX_SurfaceCoverings_AdvanceClock(float dt);
void CL_AVFX_SurfaceCoverings_ResetTimeline(void);

/* Catalog access for the picker / diagnostics.  `layer` selects the catalog. */
int  CL_AVFX_SurfaceCoverings_RecipeCount(void);
int  CL_AVFX_SurfaceCoverings_CategoryCount(void);
const q2px_coverings_recipe_t *CL_AVFX_SurfaceCoverings_Recipe(
    q2px_coverings_layer_id_t layer, int id);
const q2px_coverings_category_t *CL_AVFX_SurfaceCoverings_Category(
    q2px_coverings_layer_id_t layer, int index);
/* Current / new Material ID of a layer, through the owning cvar. */
int  CL_AVFX_SurfaceCoverings_SelectedMaterial(q2px_coverings_layer_id_t layer);
void CL_AVFX_SurfaceCoverings_SetMaterial(q2px_coverings_layer_id_t layer, int id);
const char *CL_AVFX_SurfaceCoverings_LayerTitle(q2px_coverings_layer_id_t layer,
                                                bool russian);

#endif /* AVFX_SURFACE_COVERINGS_H */
