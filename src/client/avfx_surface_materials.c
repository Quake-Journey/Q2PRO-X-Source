/*
 * Q2PRO-X 1.5 AVFX Surface Materials — client (CPU) half.
 * Cvar registration + the ONE canonical normalize/resolve helper. The refresh
 * (GPU) half consumes only the resolved snapshot published by CL_AVFX_..._Resolve.
 * Authorized families = MOLD + WALL RUNOFF (Стекание воды), combined through one
 * deep module; later families are not registered here.  Third family = GREENERY
 * (Зелень) with its own independent walls/floors lanes.  Fourth family =
 * CRACKS (Трещины), also with independent walls/floors lanes.
 */
#include "client.h"
#include "avfx.h"
#include "avfx_surface_materials.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_coverings.h"
#include "q2prox_sp_snake_combat_bridge.h"

/* Established local Q2PRO-X archive policy (matches mirror/surface-objects). */
#define SM_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* --- shared / subsystem --- */
static cvar_t *sm_master;
static cvar_t *sm_quality;
static cvar_t *sm_distance;
static cvar_t *sm_seed;
/* --- Mold family --- */
static cvar_t *sm_mold;
static cvar_t *sm_mold_walls;
static cvar_t *sm_mold_floors;
static cvar_t *sm_mold_alpha;
static cvar_t *sm_mold_coverage;
static cvar_t *sm_mold_coverage_softness;
static cvar_t *sm_mold_variant;
static cvar_t *sm_mold_tint_r;
static cvar_t *sm_mold_tint_g;
static cvar_t *sm_mold_tint_b;
static cvar_t *sm_mold_scale;
static cvar_t *sm_mold_wall_distribution;
static cvar_t *sm_mold_wall_height;
static cvar_t *sm_mold_wall_fade;
/* --- Wall runoff family (walls-only) --- */
static cvar_t *sm_ww;
static cvar_t *sm_ww_variant;
static cvar_t *sm_ww_alpha;
static cvar_t *sm_ww_coverage;
static cvar_t *sm_ww_scale;
static cvar_t *sm_ww_wetness;
static cvar_t *sm_ww_speed;
static cvar_t *sm_ww_trail_length;
static cvar_t *sm_ww_droplet_balance;
static cvar_t *sm_ww_distribution;
static cvar_t *sm_ww_wall_reach;
static cvar_t *sm_ww_wall_fade;
/* --- Greenery family (independent walls/floors lanes) --- */
static cvar_t *sm_green;
static cvar_t *sm_green_walls;
static cvar_t *sm_green_floors;
static cvar_t *sm_green_variant;
static cvar_t *sm_green_alpha;
static cvar_t *sm_green_coverage;
static cvar_t *sm_green_coverage_softness;
static cvar_t *sm_green_scale;
static cvar_t *sm_green_thickness;
static cvar_t *sm_green_damp_bias;
static cvar_t *sm_green_foliage_motion;
static cvar_t *sm_green_tint_r;
static cvar_t *sm_green_tint_g;
static cvar_t *sm_green_tint_b;
static cvar_t *sm_green_wall_distribution;
static cvar_t *sm_green_wall_height;
static cvar_t *sm_green_wall_fade;
/* --- Cracks family (independent walls/floors lanes) --- */
static cvar_t *sm_cr;
static cvar_t *sm_cr_walls;
static cvar_t *sm_cr_floors;
static cvar_t *sm_cr_variant;
static cvar_t *sm_cr_alpha;
static cvar_t *sm_cr_density;
static cvar_t *sm_cr_scale;
static cvar_t *sm_cr_width;
static cvar_t *sm_cr_depth;
static cvar_t *sm_cr_branching;
static cvar_t *sm_cr_chipping;
static cvar_t *sm_cr_edge_softness;
static cvar_t *sm_cr_cavity_darkness;
static cvar_t *sm_cr_wall_distribution;
static cvar_t *sm_cr_wall_height;
static cvar_t *sm_cr_wall_fade;
/* --- Brick family (independent walls/floors lanes) --- */
static cvar_t *sm_br;
static cvar_t *sm_br_walls;
static cvar_t *sm_br_floors;
static cvar_t *sm_br_variant;
static cvar_t *sm_br_alpha;
static cvar_t *sm_br_coverage;
static cvar_t *sm_br_coverage_softness;
static cvar_t *sm_br_scale;
static cvar_t *sm_br_relief;
static cvar_t *sm_br_mortar_width;
static cvar_t *sm_br_mortar_depth;
static cvar_t *sm_br_irregularity;
static cvar_t *sm_br_chipping;
static cvar_t *sm_br_color_variation;
static cvar_t *sm_br_tint_r;
static cvar_t *sm_br_tint_g;
static cvar_t *sm_br_tint_b;
static cvar_t *sm_br_wall_distribution;
static cvar_t *sm_br_wall_height;
static cvar_t *sm_br_wall_fade;
static cvar_t *sm_br_geometry;
/* --- Crawlers family (independent walls/floors lanes) --- */
static cvar_t *sm_cw;
static cvar_t *sm_cw_walls;
static cvar_t *sm_cw_floors;
static cvar_t *sm_cw_variant;
static cvar_t *sm_cw_alpha;
static cvar_t *sm_cw_density;
static cvar_t *sm_cw_scale;
static cvar_t *sm_cw_speed;
static cvar_t *sm_cw_route_wander;
static cvar_t *sm_cw_gait_motion;
static cvar_t *sm_cw_clustering;
static cvar_t *sm_cw_tint_r;
static cvar_t *sm_cw_tint_g;
static cvar_t *sm_cw_tint_b;
static cvar_t *sm_cw_wall_distribution;
static cvar_t *sm_cw_wall_height;
static cvar_t *sm_cw_wall_fade;
static cvar_t *sm_cw_color_variation;
static cvar_t *sm_cw_size_variation;
static cvar_t *sm_cw_population;
static cvar_t *sm_cw_contrast;
static cvar_t *sm_cw_audio_hiss;
static cvar_t *sm_cw_audio_hiss_volume;
static cvar_t *sm_cw_audio_flies;
static cvar_t *sm_cw_audio_flies_volume;
static cvar_t *sm_cw_contact_lava;
static cvar_t *sm_cw_contact_meteors;
static cvar_t *sm_cw_contact_lightning;
static cvar_t *sm_cw_contact_weapons;
static cvar_t *sm_cw_puddle_wake;
static cvar_t *sm_cw_puddle_wake_strength;
static cvar_t *sm_cw_puddle_wake_width;
static cvar_t *sm_cw_puddle_wake_thickness;
static cvar_t *sm_cw_puddle_wake_alpha;
static cvar_t *sm_cw_puddle_wake_trail;
static cvar_t *sm_cw_puddle_wake_fade;
static cvar_t *sm_cw_grass_interaction;
static cvar_t *sm_cw_grass_strength;
static cvar_t *sm_cw_grass_radius;
static cvar_t *sm_cw_grass_recovery;
static cvar_t *sm_cw_blood;
static cvar_t *sm_cw_blood_alpha;
static cvar_t *sm_cw_blood_size;
static cvar_t *sm_cw_blood_spread_speed;
static cvar_t *sm_cw_blood_persistence;
/* --- Drawing / Рисование (family bit 64) --- */
static cvar_t *sm_dr;
static cvar_t *sm_dr_walls;
static cvar_t *sm_dr_floors;
static cvar_t *sm_dr_ceilings;
/* --- diagnostic --- */
static cvar_t *sm_debug;                                  /* non-archive diagnostic */

void CL_AVFX_SurfaceMaterials_RegisterCvars(void)
{
    if (sm_master)
        return;                                          /* idempotent */
    sm_master                = Cvar_Get("cl_avfx_surface_materials",                     "0",    SM_FLAGS);
    sm_quality               = Cvar_Get("cl_avfx_surface_materials_quality",             "2",    SM_FLAGS);
    sm_distance              = Cvar_Get("cl_avfx_surface_materials_distance",            "4096", SM_FLAGS);
    sm_seed                  = Cvar_Get("cl_avfx_surface_materials_seed",                "1337", SM_FLAGS);
    sm_mold                  = Cvar_Get("cl_avfx_surface_materials_mold",                "0",    SM_FLAGS);
    sm_mold_walls            = Cvar_Get("cl_avfx_surface_materials_mold_walls",          "1",    SM_FLAGS);
    sm_mold_floors           = Cvar_Get("cl_avfx_surface_materials_mold_floors",         "1",    SM_FLAGS);
    sm_mold_alpha            = Cvar_Get("cl_avfx_surface_materials_mold_alpha",          "0.65", SM_FLAGS);
    sm_mold_coverage         = Cvar_Get("cl_avfx_surface_materials_mold_coverage",       "0.45", SM_FLAGS);
    sm_mold_coverage_softness= Cvar_Get("cl_avfx_surface_materials_mold_coverage_softness","0.5", SM_FLAGS);
    sm_mold_variant          = Cvar_Get("cl_avfx_surface_materials_mold_variant",        "0",    SM_FLAGS);
    sm_mold_tint_r           = Cvar_Get("cl_avfx_surface_materials_mold_tint_r",         "1.0",  SM_FLAGS);
    sm_mold_tint_g           = Cvar_Get("cl_avfx_surface_materials_mold_tint_g",         "1.0",  SM_FLAGS);
    sm_mold_tint_b           = Cvar_Get("cl_avfx_surface_materials_mold_tint_b",         "1.0",  SM_FLAGS);
    sm_mold_scale            = Cvar_Get("cl_avfx_surface_materials_mold_scale",          "1.0",  SM_FLAGS);
    sm_mold_wall_distribution= Cvar_Get("cl_avfx_surface_materials_mold_wall_distribution","1",  SM_FLAGS);
    sm_mold_wall_height      = Cvar_Get("cl_avfx_surface_materials_mold_wall_height",    "0.45", SM_FLAGS);
    sm_mold_wall_fade        = Cvar_Get("cl_avfx_surface_materials_mold_wall_fade",      "0.15", SM_FLAGS);
    /* Wall runoff / Стекание воды — family master OFF by default, walls-only. */
    sm_ww                    = Cvar_Get("cl_avfx_surface_materials_wall_water",          "0",    SM_FLAGS);
    sm_ww_variant            = Cvar_Get("cl_avfx_surface_materials_wall_water_variant",  "0",    SM_FLAGS);
    sm_ww_alpha              = Cvar_Get("cl_avfx_surface_materials_wall_water_alpha",    "0.70", SM_FLAGS);
    sm_ww_coverage           = Cvar_Get("cl_avfx_surface_materials_wall_water_coverage", "0.40", SM_FLAGS);
    sm_ww_scale              = Cvar_Get("cl_avfx_surface_materials_wall_water_scale",    "1.00", SM_FLAGS);
    sm_ww_wetness            = Cvar_Get("cl_avfx_surface_materials_wall_water_wetness",  "0.65", SM_FLAGS);
    sm_ww_speed              = Cvar_Get("cl_avfx_surface_materials_wall_water_speed",    "1.00", SM_FLAGS);
    sm_ww_trail_length       = Cvar_Get("cl_avfx_surface_materials_wall_water_trail_length","1.00", SM_FLAGS);
    sm_ww_droplet_balance    = Cvar_Get("cl_avfx_surface_materials_wall_water_droplet_balance","0.50", SM_FLAGS);
    sm_ww_distribution       = Cvar_Get("cl_avfx_surface_materials_wall_water_distribution","0",  SM_FLAGS);
    sm_ww_wall_reach         = Cvar_Get("cl_avfx_surface_materials_wall_water_wall_reach","0.75", SM_FLAGS);
    sm_ww_wall_fade          = Cvar_Get("cl_avfx_surface_materials_wall_water_wall_fade","0.15", SM_FLAGS);
    /* Greenery / Зелень - family master OFF by default; both lanes eligible. */
    sm_green                 = Cvar_Get("cl_avfx_surface_materials_greenery",            "0",    SM_FLAGS);
    sm_green_walls           = Cvar_Get("cl_avfx_surface_materials_greenery_walls",      "1",    SM_FLAGS);
    sm_green_floors          = Cvar_Get("cl_avfx_surface_materials_greenery_floors",     "1",    SM_FLAGS);
    sm_green_variant         = Cvar_Get("cl_avfx_surface_materials_greenery_variant",    "0",    SM_FLAGS);
    sm_green_alpha           = Cvar_Get("cl_avfx_surface_materials_greenery_alpha",      "0.70", SM_FLAGS);
    sm_green_coverage        = Cvar_Get("cl_avfx_surface_materials_greenery_coverage",   "0.45", SM_FLAGS);
    sm_green_coverage_softness = Cvar_Get("cl_avfx_surface_materials_greenery_coverage_softness", "0.35", SM_FLAGS);
    sm_green_scale           = Cvar_Get("cl_avfx_surface_materials_greenery_scale",      "1.00", SM_FLAGS);
    sm_green_thickness       = Cvar_Get("cl_avfx_surface_materials_greenery_thickness",  "0.55", SM_FLAGS);
    sm_green_damp_bias       = Cvar_Get("cl_avfx_surface_materials_greenery_damp_bias",  "0.50", SM_FLAGS);
    sm_green_foliage_motion  = Cvar_Get("cl_avfx_surface_materials_greenery_foliage_motion", "0.35", SM_FLAGS);
    sm_green_tint_r          = Cvar_Get("cl_avfx_surface_materials_greenery_tint_r",     "1.00", SM_FLAGS);
    sm_green_tint_g          = Cvar_Get("cl_avfx_surface_materials_greenery_tint_g",     "1.00", SM_FLAGS);
    sm_green_tint_b          = Cvar_Get("cl_avfx_surface_materials_greenery_tint_b",     "1.00", SM_FLAGS);
    sm_green_wall_distribution = Cvar_Get("cl_avfx_surface_materials_greenery_wall_distribution", "1", SM_FLAGS);
    sm_green_wall_height     = Cvar_Get("cl_avfx_surface_materials_greenery_wall_height","0.60", SM_FLAGS);
    sm_green_wall_fade       = Cvar_Get("cl_avfx_surface_materials_greenery_wall_fade",  "0.15", SM_FLAGS);
    /* Cracks / Трещины - family master OFF by default; both lanes eligible. */
    sm_cr                    = Cvar_Get("cl_avfx_surface_materials_cracks",              "0",    SM_FLAGS);
    sm_cr_walls              = Cvar_Get("cl_avfx_surface_materials_cracks_walls",        "1",    SM_FLAGS);
    sm_cr_floors             = Cvar_Get("cl_avfx_surface_materials_cracks_floors",       "1",    SM_FLAGS);
    sm_cr_variant            = Cvar_Get("cl_avfx_surface_materials_cracks_variant",      "0",    SM_FLAGS);
    sm_cr_alpha              = Cvar_Get("cl_avfx_surface_materials_cracks_alpha",        "0.70", SM_FLAGS);
    sm_cr_density            = Cvar_Get("cl_avfx_surface_materials_cracks_density",      "0.32", SM_FLAGS);
    sm_cr_scale              = Cvar_Get("cl_avfx_surface_materials_cracks_scale",        "1.00", SM_FLAGS);
    sm_cr_width              = Cvar_Get("cl_avfx_surface_materials_cracks_width",        "0.45", SM_FLAGS);
    sm_cr_depth              = Cvar_Get("cl_avfx_surface_materials_cracks_depth",        "0.55", SM_FLAGS);
    sm_cr_branching          = Cvar_Get("cl_avfx_surface_materials_cracks_branching",    "0.50", SM_FLAGS);
    sm_cr_chipping           = Cvar_Get("cl_avfx_surface_materials_cracks_chipping",     "0.30", SM_FLAGS);
    sm_cr_edge_softness      = Cvar_Get("cl_avfx_surface_materials_cracks_edge_softness","0.20", SM_FLAGS);
    sm_cr_cavity_darkness    = Cvar_Get("cl_avfx_surface_materials_cracks_cavity_darkness","0.65", SM_FLAGS);
    sm_cr_wall_distribution  = Cvar_Get("cl_avfx_surface_materials_cracks_wall_distribution","0", SM_FLAGS);
    sm_cr_wall_height        = Cvar_Get("cl_avfx_surface_materials_cracks_wall_height",  "0.70", SM_FLAGS);
    sm_cr_wall_fade          = Cvar_Get("cl_avfx_surface_materials_cracks_wall_fade",    "0.18", SM_FLAGS);
    /* Brick / Кирпичные поверхности - family master OFF by default;
     * both lanes eligible, so the first click already shows a result. */
    sm_br                       = Cvar_Get("cl_avfx_surface_materials_brick",                                       "0", SM_FLAGS);
    sm_br_walls                 = Cvar_Get("cl_avfx_surface_materials_brick_walls",                                 "1", SM_FLAGS);
    sm_br_floors                = Cvar_Get("cl_avfx_surface_materials_brick_floors",                                "1", SM_FLAGS);
    sm_br_variant               = Cvar_Get("cl_avfx_surface_materials_brick_variant",                               "0", SM_FLAGS);
    sm_br_alpha                 = Cvar_Get("cl_avfx_surface_materials_brick_alpha",                                 "0.78", SM_FLAGS);
    sm_br_coverage              = Cvar_Get("cl_avfx_surface_materials_brick_coverage",                              "0.85", SM_FLAGS);
    sm_br_coverage_softness     = Cvar_Get("cl_avfx_surface_materials_brick_coverage_softness",                     "0.25", SM_FLAGS);
    sm_br_scale                 = Cvar_Get("cl_avfx_surface_materials_brick_scale",                                 "1.00", SM_FLAGS);
    sm_br_relief                = Cvar_Get("cl_avfx_surface_materials_brick_relief",                                "0.60", SM_FLAGS);
    sm_br_mortar_width          = Cvar_Get("cl_avfx_surface_materials_brick_mortar_width",                          "0.45", SM_FLAGS);
    sm_br_mortar_depth          = Cvar_Get("cl_avfx_surface_materials_brick_mortar_depth",                          "0.55", SM_FLAGS);
    sm_br_irregularity          = Cvar_Get("cl_avfx_surface_materials_brick_irregularity",                          "0.35", SM_FLAGS);
    sm_br_chipping              = Cvar_Get("cl_avfx_surface_materials_brick_chipping",                              "0.25", SM_FLAGS);
    sm_br_color_variation       = Cvar_Get("cl_avfx_surface_materials_brick_color_variation",                       "0.25", SM_FLAGS);
    sm_br_tint_r                = Cvar_Get("cl_avfx_surface_materials_brick_tint_r",                                "1.00", SM_FLAGS);
    sm_br_tint_g                = Cvar_Get("cl_avfx_surface_materials_brick_tint_g",                                "1.00", SM_FLAGS);
    sm_br_tint_b                = Cvar_Get("cl_avfx_surface_materials_brick_tint_b",                                "1.00", SM_FLAGS);
    sm_br_wall_distribution     = Cvar_Get("cl_avfx_surface_materials_brick_wall_distribution",                     "0", SM_FLAGS);
    sm_br_wall_height           = Cvar_Get("cl_avfx_surface_materials_brick_wall_height",                           "0.70", SM_FLAGS);
    sm_br_wall_fade             = Cvar_Get("cl_avfx_surface_materials_brick_wall_fade",                             "0.18", SM_FLAGS);
    /* Real geometric relief on the tessellated world.  Shading relief can
     * never change a silhouette; this moves vertices, so bricks actually
     * stand out of the wall.  Default off: it costs real geometry. */
    sm_br_geometry              = Cvar_Get("cl_avfx_surface_materials_brick_geometry",                              "0",    SM_FLAGS);
    /* Crawlers / Ползающие - family master OFF by default; both lanes eligible,
     * so the first click already shows a result without a second toggle. */
    sm_cw                    = Cvar_Get("cl_avfx_surface_materials_crawlers",                    "0",    SM_FLAGS);
    sm_cw_walls              = Cvar_Get("cl_avfx_surface_materials_crawlers_walls",              "1",    SM_FLAGS);
    sm_cw_floors             = Cvar_Get("cl_avfx_surface_materials_crawlers_floors",             "1",    SM_FLAGS);
    sm_cw_variant            = Cvar_Get("cl_avfx_surface_materials_crawlers_variant",            "0",    SM_FLAGS);
    sm_cw_alpha              = Cvar_Get("cl_avfx_surface_materials_crawlers_alpha",              "0.85", SM_FLAGS);
    sm_cw_density            = Cvar_Get("cl_avfx_surface_materials_crawlers_density",            "0.35", SM_FLAGS);
    sm_cw_scale              = Cvar_Get("cl_avfx_surface_materials_crawlers_scale",              "1.00", SM_FLAGS);
    sm_cw_speed              = Cvar_Get("cl_avfx_surface_materials_crawlers_speed",              "1.00", SM_FLAGS);
    sm_cw_route_wander       = Cvar_Get("cl_avfx_surface_materials_crawlers_route_wander",       "0.55", SM_FLAGS);
    sm_cw_gait_motion        = Cvar_Get("cl_avfx_surface_materials_crawlers_gait_motion",        "0.70", SM_FLAGS);
    sm_cw_clustering         = Cvar_Get("cl_avfx_surface_materials_crawlers_clustering",         "0.35", SM_FLAGS);
    sm_cw_tint_r             = Cvar_Get("cl_avfx_surface_materials_crawlers_tint_r",             "1.00", SM_FLAGS);
    sm_cw_tint_g             = Cvar_Get("cl_avfx_surface_materials_crawlers_tint_g",             "1.00", SM_FLAGS);
    sm_cw_tint_b             = Cvar_Get("cl_avfx_surface_materials_crawlers_tint_b",             "1.00", SM_FLAGS);
    sm_cw_wall_distribution  = Cvar_Get("cl_avfx_surface_materials_crawlers_wall_distribution",  "0",    SM_FLAGS);
    sm_cw_wall_height        = Cvar_Get("cl_avfx_surface_materials_crawlers_wall_height",        "0.75", SM_FLAGS);
    sm_cw_wall_fade          = Cvar_Get("cl_avfx_surface_materials_crawlers_wall_fade",          "0.18", SM_FLAGS);
    sm_cw_color_variation    = Cvar_Get("cl_avfx_surface_materials_crawlers_color_variation",    "0.35", SM_FLAGS);
    sm_cw_size_variation     = Cvar_Get("cl_avfx_surface_materials_crawlers_size_variation",     "0.35", SM_FLAGS);
    sm_cw_population         = Cvar_Get("cl_avfx_surface_materials_crawlers_population",         "1",    SM_FLAGS);
    sm_cw_contrast           = Cvar_Get("cl_avfx_surface_materials_crawlers_contrast",           "0.55", SM_FLAGS);
    sm_cw_audio_hiss         = Cvar_Get("cl_avfx_surface_materials_crawlers_audio_hiss",         "0",    SM_FLAGS);
    sm_cw_audio_hiss_volume  = Cvar_Get("cl_avfx_surface_materials_crawlers_audio_hiss_volume",  "0.70", SM_FLAGS);
    sm_cw_audio_flies        = Cvar_Get("cl_avfx_surface_materials_crawlers_audio_flies",        "0",    SM_FLAGS);
    sm_cw_audio_flies_volume = Cvar_Get("cl_avfx_surface_materials_crawlers_audio_flies_volume", "0.42", SM_FLAGS);
    sm_cw_contact_lava       = Cvar_Get("cl_avfx_surface_materials_crawlers_contact_lava",       "0",    SM_FLAGS);
    sm_cw_contact_meteors    = Cvar_Get("cl_avfx_surface_materials_crawlers_contact_meteors",    "0",    SM_FLAGS);
    sm_cw_contact_lightning  = Cvar_Get("cl_avfx_surface_materials_crawlers_contact_lightning",  "0",    SM_FLAGS);
    sm_cw_contact_weapons    = Cvar_Get("cl_avfx_surface_materials_crawlers_contact_weapons",    "0",    SM_FLAGS);
    sm_cw_puddle_wake        = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake",        "1",    SM_FLAGS);
    sm_cw_puddle_wake_strength = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_strength", "1.00", SM_FLAGS);
    sm_cw_puddle_wake_width  = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_width",  "1.00", SM_FLAGS);
    sm_cw_puddle_wake_thickness = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_thickness", "1.00", SM_FLAGS);
    sm_cw_puddle_wake_alpha  = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_alpha",  "0.65", SM_FLAGS);
    sm_cw_puddle_wake_trail  = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_trail",  "1.00", SM_FLAGS);
    sm_cw_puddle_wake_fade   = Cvar_Get("cl_avfx_surface_materials_crawlers_puddle_wake_fade",   "1.00", SM_FLAGS);
    sm_cw_grass_interaction  = Cvar_Get("cl_avfx_surface_materials_crawlers_grass_interaction",  "1",    SM_FLAGS);
    sm_cw_grass_strength     = Cvar_Get("cl_avfx_surface_materials_crawlers_grass_strength",     "0.70", SM_FLAGS);
    sm_cw_grass_radius       = Cvar_Get("cl_avfx_surface_materials_crawlers_grass_radius",       "1.00", SM_FLAGS);
    sm_cw_grass_recovery     = Cvar_Get("cl_avfx_surface_materials_crawlers_grass_recovery",     "1.25", SM_FLAGS);
    sm_cw_blood              = Cvar_Get("cl_avfx_surface_materials_crawlers_blood",              "1",    SM_FLAGS);
    sm_cw_blood_alpha        = Cvar_Get("cl_avfx_surface_materials_crawlers_blood_alpha",        "0.82", SM_FLAGS);
    sm_cw_blood_size         = Cvar_Get("cl_avfx_surface_materials_crawlers_blood_size",         "1.00", SM_FLAGS);
    sm_cw_blood_spread_speed = Cvar_Get("cl_avfx_surface_materials_crawlers_blood_spread_speed", "1.00", SM_FLAGS);
    sm_cw_blood_persistence  = Cvar_Get("cl_avfx_surface_materials_crawlers_blood_persistence",  "1.00", SM_FLAGS);
    /* Drawing / Рисование — the seventh family.  The master is OFF by default;
     * both lanes stay eligible so enabling the master is immediately useful.
     * A lane gates presentation AND whether a face is a valid paint target; it
     * NEVER deletes stored vector data, so turning a lane back on restores
     * exactly the drawings that were already there. */
    sm_dr                    = Cvar_Get("cl_avfx_surface_materials_drawing",              "0",    SM_FLAGS);
    sm_dr_walls              = Cvar_Get("cl_avfx_surface_materials_drawing_walls",        "1",    SM_FLAGS);
    sm_dr_floors             = Cvar_Get("cl_avfx_surface_materials_drawing_floors",       "1",    SM_FLAGS);
    sm_dr_ceilings           = Cvar_Get("cl_avfx_surface_materials_drawing_ceilings",     "1",    SM_FLAGS);
    sm_debug                 = Cvar_Get("cl_avfx_surface_materials_debug",               "0",    0);
}

/* Module-scope flow clock (Codex A6): the ONE animation accumulator, reset through
 * the map/effect timeline lifecycle (CL_AVFX_ClearTransientTimeline), never from a
 * reflection receiver or per-draw. */
static float s_anim_phase = 0.0f;

/* Crawlers own a SEPARATE integrated phase.  s_anim_phase above is integrated as
 * dt * wall-runoff speed, so reusing it would mean that disabling Wall runoff, or
 * simply retuning its speed slider, silently changed how the insects walk — a
 * family reaching into another family's clock.  Both phases have exactly ONE
 * integration site (the publish function below) and both are reset here. */
static float s_crawler_phase = 0.0f;

void CL_AVFX_SurfaceMaterials_ResetTimeline(void)
{
    s_anim_phase = 0.0f;
    s_crawler_phase = 0.0f;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static uint32_t mix32(uint32_t h, uint32_t v)
{
    h ^= v + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
}
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, sizeof(u)); return u; }

void CL_AVFX_SurfaceMaterials_Resolve(q2px_surfmat_snapshot_t *out)
{
    static uint32_t s_generation = 0;
    static uint32_t s_last_sig = 0;
    static bool     s_have_sig = false;

    memset(out, 0, sizeof(*out));
    if (!sm_master)
        CL_AVFX_SurfaceMaterials_RegisterCvars();
    bool global     = CL_AVFX_MasterEnabled();
    bool master     = sm_master->integer != 0;
    bool mold       = sm_mold->integer != 0;
    bool wall_water = sm_ww->integer != 0;
    bool greenery   = sm_green->integer != 0;
    bool cracks     = sm_cr->integer != 0;
    bool brick      = sm_br->integer != 0;
    bool crawlers   = sm_cw->integer != 0;
    out->mold_walls  = sm_mold_walls->integer != 0;
    out->mold_floors = sm_mold_floors->integer != 0;
    out->greenery_walls  = sm_green_walls->integer != 0;
    out->greenery_floors = sm_green_floors->integer != 0;
    out->cracks_walls    = sm_cr_walls->integer != 0;
    out->brick_walls     = sm_br_walls->integer != 0;
    out->cracks_floors   = sm_cr_floors->integer != 0;
    out->brick_floors    = sm_br_floors->integer != 0;
    out->crawlers_walls  = sm_cw_walls->integer != 0;
    out->crawlers_floors = sm_cw_floors->integer != 0;
    bool drawing         = sm_dr->integer != 0;
    out->drawing_walls   = sm_dr_walls->integer != 0;
    out->drawing_floors  = sm_dr_floors->integer != 0;
    out->drawing_ceilings = sm_dr_ceilings->integer != 0;

    /* Family mask (TZ §4.1): Mold contributes only with a live wall/floor lane;
     * Wall runoff contributes on its own master. The whole mask is gated by the
     * global AVFX + Surface Materials subsystem masters. */
    uint32_t fam = 0;
    if (mold && (out->mold_walls || out->mold_floors)) fam |= SURFMAT_FAMILY_MOLD;
    if (wall_water)                                     fam |= SURFMAT_FAMILY_WALL_WATER;
    if (greenery && (out->greenery_walls || out->greenery_floors))
        fam |= SURFMAT_FAMILY_GREENERY;
    if (cracks && (out->cracks_walls || out->cracks_floors))
        fam |= SURFMAT_FAMILY_CRACKS;
    if (brick && (out->brick_walls || out->brick_floors))
        fam |= SURFMAT_FAMILY_BRICK;
    if (crawlers && (out->crawlers_walls || out->crawlers_floors))
        fam |= SURFMAT_FAMILY_CRAWLERS;
    if (drawing && (out->drawing_walls || out->drawing_floors
                    || out->drawing_ceilings))
        fam |= SURFMAT_FAMILY_DRAWING;
    /* Surface Coverings: ONE bit for BOTH user layers.  The deep module answers
     * with a real visibility predicate (master on, a lane on, alpha > 0 and
     * coverage > 0), so the bit can never mean "linked, ready and drawing
     * nothing" — the exact trap Hard Rule #18 names. */
    if (CL_AVFX_SurfaceCoverings_AnyLayerVisible())
        fam |= SURFMAT_FAMILY_COVERINGS;
    out->requested_family_mask = (global && master) ? fam : 0u;
    out->requested = out->requested_family_mask != 0;

    /* Surface Coverings resolve — the deep module clamps every control once and
     * turns the Material ID into recipe constants.  When the family bit is not
     * set (global/subsystem master off, or neither layer visible) the lanes are
     * forced false here as well, so nothing downstream can revive a layer the
     * mask already excluded. */
    CL_AVFX_SurfaceCoverings_Resolve(out->coverings, &out->coverings_order);
    if (!(out->requested_family_mask & SURFMAT_FAMILY_COVERINGS)) {
        for (int ci = 0; ci < 2; ci++) {
            out->coverings[ci].floors = false;
            out->coverings[ci].walls = false;
            out->coverings[ci].ceilings = false;
            out->coverings[ci].phase = 0.0f;
        }
    }

    out->quality               = clampi(sm_quality->integer, 0, 3);
    out->seed                  = clampi(sm_seed->integer, 0, 16777215);
    out->distance              = clampf(sm_distance->value, 512.0f, 16384.0f);
    /* Mold family */
    out->mold_alpha            = clampf(sm_mold_alpha->value, 0.0f, 1.0f);
    out->mold_coverage         = clampf(sm_mold_coverage->value, 0.0f, 1.0f);
    out->mold_coverage_softness= clampf(sm_mold_coverage_softness->value, 0.0f, 1.0f);
    /* Uniform-only appearance selector: 0 = Auto, 1..8 = fixed Mold profile.
     * A fractional value resolves by rounding to nearest, then clamps to 0..8 —
     * one documented rule shared by menu, runtime, diagnostics, reset and guard. */
    out->mold_variant          = clampi((int)lroundf(sm_mold_variant->value), 0, 8);
    /* Per-channel RGB tint multipliers (like cl_avfx_sun_color_*): 1 = neutral. */
    out->mold_tint_r           = clampf(sm_mold_tint_r->value, 0.0f, 3.0f);
    out->mold_tint_g           = clampf(sm_mold_tint_g->value, 0.0f, 3.0f);
    out->mold_tint_b           = clampf(sm_mold_tint_b->value, 0.0f, 3.0f);
    out->mold_scale            = clampf(sm_mold_scale->value, 0.25f, 4.0f);
    out->mold_wall_distribution= clampi(sm_mold_wall_distribution->integer, 0, 1);
    out->mold_wall_height      = clampf(sm_mold_wall_height->value, 0.0f, 1.0f);
    out->mold_wall_fade        = clampf(sm_mold_wall_fade->value, 0.01f, 1.0f);
    /* Wall runoff family — same round-to-nearest-then-clamp rule for the variant. */
    out->ww_variant            = clampi((int)lroundf(sm_ww_variant->value), 0, 6);
    out->ww_alpha              = clampf(sm_ww_alpha->value, 0.0f, 1.0f);
    out->ww_coverage           = clampf(sm_ww_coverage->value, 0.0f, 1.0f);
    out->ww_scale              = clampf(sm_ww_scale->value, 0.25f, 4.0f);
    out->ww_wetness            = clampf(sm_ww_wetness->value, 0.0f, 1.0f);
    out->ww_speed              = clampf(sm_ww_speed->value, 0.10f, 4.0f);
    out->ww_trail_length       = clampf(sm_ww_trail_length->value, 0.25f, 4.0f);
    out->ww_droplet_balance    = clampf(sm_ww_droplet_balance->value, 0.0f, 1.0f);
    out->ww_distribution       = clampi(sm_ww_distribution->integer, 0, 1);
    out->ww_wall_reach         = clampf(sm_ww_wall_reach->value, 0.0f, 1.0f);
    out->ww_wall_fade          = clampf(sm_ww_wall_fade->value, 0.01f, 1.0f);
    /* Greenery family - same round-to-nearest-then-clamp rule for the variant. */
    out->greenery_variant      = clampi((int)lroundf(sm_green_variant->value), 0, 6);
    out->greenery_alpha        = clampf(sm_green_alpha->value, 0.0f, 1.0f);
    out->greenery_coverage     = clampf(sm_green_coverage->value, 0.0f, 1.0f);
    out->greenery_coverage_softness = clampf(sm_green_coverage_softness->value, 0.0f, 1.0f);
    out->greenery_scale        = clampf(sm_green_scale->value, 0.25f, 4.0f);
    out->greenery_thickness    = clampf(sm_green_thickness->value, 0.0f, 1.0f);
    out->greenery_damp_bias    = clampf(sm_green_damp_bias->value, 0.0f, 1.0f);
    out->greenery_foliage_motion = clampf(sm_green_foliage_motion->value, 0.0f, 2.0f);
    out->greenery_tint_r       = clampf(sm_green_tint_r->value, 0.0f, 3.0f);
    out->greenery_tint_g       = clampf(sm_green_tint_g->value, 0.0f, 3.0f);
    out->greenery_tint_b       = clampf(sm_green_tint_b->value, 0.0f, 3.0f);
    out->greenery_wall_distribution = clampi(sm_green_wall_distribution->integer, 0, 1);
    out->greenery_wall_height  = clampf(sm_green_wall_height->value, 0.0f, 1.0f);
    out->greenery_wall_fade    = clampf(sm_green_wall_fade->value, 0.01f, 1.0f);
    /* Cracks family - same round-to-nearest-then-clamp rule for the variant. */
    out->cracks_variant        = clampi((int)lroundf(sm_cr_variant->value), 0, 6);
    out->cracks_alpha          = clampf(sm_cr_alpha->value, 0.0f, 1.0f);
    out->cracks_density        = clampf(sm_cr_density->value, 0.0f, 1.0f);
    out->cracks_scale          = clampf(sm_cr_scale->value, 0.25f, 4.0f);
    out->cracks_width          = clampf(sm_cr_width->value, 0.0f, 2.0f);
    out->cracks_depth          = clampf(sm_cr_depth->value, 0.0f, 1.0f);
    out->cracks_branching      = clampf(sm_cr_branching->value, 0.0f, 1.0f);
    out->cracks_chipping       = clampf(sm_cr_chipping->value, 0.0f, 1.0f);
    out->cracks_edge_softness  = clampf(sm_cr_edge_softness->value, 0.0f, 1.0f);
    out->cracks_cavity_darkness= clampf(sm_cr_cavity_darkness->value, 0.0f, 1.0f);
    out->cracks_wall_distribution = clampi(sm_cr_wall_distribution->integer, 0, 1);
    out->cracks_wall_height    = clampf(sm_cr_wall_height->value, 0.0f, 1.0f);
    out->cracks_wall_fade      = clampf(sm_cr_wall_fade->value, 0.01f, 1.0f);
    /* Brick family - same round-to-nearest-then-clamp rule for the variant. */
    out->brick_variant         = clampi((int)lroundf(sm_br_variant->value), 0, 6);
    out->brick_alpha           = clampf(sm_br_alpha->value, 0.0f, 1.0f);
    out->brick_coverage        = clampf(sm_br_coverage->value, 0.0f, 1.0f);
    out->brick_coverage_softness = clampf(sm_br_coverage_softness->value, 0.01f, 1.0f);
    out->brick_scale           = clampf(sm_br_scale->value, 0.25f, 4.0f);
    out->brick_relief          = clampf(sm_br_relief->value, 0.0f, 1.0f);
    out->brick_mortar_width    = clampf(sm_br_mortar_width->value, 0.0f, 1.0f);
    out->brick_mortar_depth    = clampf(sm_br_mortar_depth->value, 0.0f, 1.0f);
    out->brick_irregularity    = clampf(sm_br_irregularity->value, 0.0f, 1.0f);
    out->brick_chipping        = clampf(sm_br_chipping->value, 0.0f, 1.0f);
    out->brick_color_variation = clampf(sm_br_color_variation->value, 0.0f, 1.0f);
    out->brick_tint_r          = clampf(sm_br_tint_r->value, 0.0f, 3.0f);
    out->brick_tint_g          = clampf(sm_br_tint_g->value, 0.0f, 3.0f);
    out->brick_tint_b          = clampf(sm_br_tint_b->value, 0.0f, 3.0f);
    out->brick_wall_distribution = clampi(sm_br_wall_distribution->integer, 0, 1);
    out->brick_wall_height     = clampf(sm_br_wall_height->value, 0.0f, 1.0f);
    out->brick_wall_fade       = clampf(sm_br_wall_fade->value, 0.01f, 1.0f);
    out->brick_geometry        = clampf(sm_br_geometry->value, 0.0f, 1.0f);
    /* Crawlers family - stable public enum: 0 Auto, 1 Random, then fixed
     * species from 2 upward.  New species append without renumbering either
     * of the two modes or any already published species. */
    out->crawlers_variant      = clampi((int)lroundf(sm_cw_variant->value), 0, 10);
    out->crawlers_alpha        = clampf(sm_cw_alpha->value, 0.0f, 1.0f);
    out->crawlers_density      = clampf(sm_cw_density->value, 0.0f, 1.0f);
    out->crawlers_scale        = clampf(sm_cw_scale->value, 0.25f, 4.0f);
    /* Speed 0 FREEZES the current world positions; it does not disable the
     * family.  The freeze is implemented by not integrating the phase, so the
     * exact positions hold and restoring speed continues from that phase. */
    out->crawlers_speed        = clampf(sm_cw_speed->value, 0.0f, 3.0f);
    out->crawlers_route_wander = clampf(sm_cw_route_wander->value, 0.0f, 1.0f);
    out->crawlers_gait_motion  = clampf(sm_cw_gait_motion->value, 0.0f, 1.0f);
    out->crawlers_clustering   = clampf(sm_cw_clustering->value, 0.0f, 1.0f);
    out->crawlers_tint_r       = clampf(sm_cw_tint_r->value, 0.0f, 3.0f);
    out->crawlers_tint_g       = clampf(sm_cw_tint_g->value, 0.0f, 3.0f);
    out->crawlers_tint_b       = clampf(sm_cw_tint_b->value, 0.0f, 3.0f);
    out->crawlers_wall_distribution = clampi(sm_cw_wall_distribution->integer, 0, 1);
    out->crawlers_wall_height  = clampf(sm_cw_wall_height->value, 0.0f, 1.0f);
    out->crawlers_wall_fade    = clampf(sm_cw_wall_fade->value, 0.01f, 1.0f);
    out->crawlers_color_variation = clampf(sm_cw_color_variation->value, 0.0f, 1.0f);
    out->crawlers_size_variation  = clampf(sm_cw_size_variation->value, 0.0f, 1.0f);
    /* Peak population multiplier over the 64-unit baseline lattice: the count per
     * unit area grows linearly with it, so 100 is one hundred times the peak. */
    out->crawlers_population   = clampf(sm_cw_population->value, 1.0f, 100.0f);
    out->crawlers_contrast     = clampf(sm_cw_contrast->value, 0.0f, 1.0f);
    out->crawlers_audio_hiss   = sm_cw_audio_hiss->integer != 0;
    out->crawlers_audio_hiss_volume = clampf(sm_cw_audio_hiss_volume->value, 0.0f, 1.0f);
    out->crawlers_audio_flies  = sm_cw_audio_flies->integer != 0;
    out->crawlers_audio_flies_volume = clampf(sm_cw_audio_flies_volume->value, 0.0f, 1.0f);
    out->crawlers_contact_lava = sm_cw_contact_lava->integer != 0;
    out->crawlers_contact_meteors = sm_cw_contact_meteors->integer != 0;
    out->crawlers_contact_lightning = sm_cw_contact_lightning->integer != 0;
    out->crawlers_contact_weapons = sm_cw_contact_weapons->integer != 0;

    /* 0..35 are the accepted families; 36..38 belong to Drawing (coverage,
     * tiles, and where the animated bundle actually runs).  The clamp was
     * left at 35 when Drawing added its views, so they silently did
     * nothing and a diagnostic capture proved nothing at all. */
    out->debug                 = clampi(sm_debug->integer, 0, 38);

    /* key 1: eligibility gates only — the effective family gates that decide
     * whether the subsystem is topology-eligible (bit 60). Variants/params are
     * excluded; those are uniform-only. */
    uint32_t ek = 2166136261u;
    ek = mix32(ek, out->requested_family_mask);
    ek = mix32(ek, out->mold_walls ? 1u : 0u);
    ek = mix32(ek, out->mold_floors ? 1u : 0u);
    ek = mix32(ek, out->greenery_walls ? 1u : 0u);
    ek = mix32(ek, out->greenery_floors ? 1u : 0u);
    ek = mix32(ek, out->cracks_walls ? 1u : 0u);
    ek = mix32(ek, out->cracks_floors ? 1u : 0u);
    ek = mix32(ek, out->brick_walls ? 1u : 0u);
    ek = mix32(ek, out->brick_floors ? 1u : 0u);
    ek = mix32(ek, out->crawlers_walls ? 1u : 0u);
    ek = mix32(ek, out->crawlers_floors ? 1u : 0u);
    ek = mix32(ek, out->drawing_walls ? 1u : 0u);
    ek = mix32(ek, out->drawing_ceilings ? 1u : 0u);
    ek = mix32(ek, out->drawing_ceilings ? 1u : 0u);
    ek = mix32(ek, out->drawing_floors ? 1u : 0u);
    for (int ci = 0; ci < 2; ci++) {
        ek = mix32(ek, out->coverings[ci].floors ? 1u : 0u);
        ek = mix32(ek, out->coverings[ci].walls ? 1u : 0u);
        ek = mix32(ek, out->coverings[ci].ceilings ? 1u : 0u);
    }
    out->eligibility_key = ek;

    /* key 3: uniform snapshot — shared + every live per-family parameter.
     * Excludes anim_phase (published but not a configuration input). */
    uint32_t uk = 2166136261u;
    uk = mix32(uk, (uint32_t)out->quality);
    uk = mix32(uk, (uint32_t)out->seed);
    uk = mix32(uk, fbits(out->distance));
    /* Mold */
    uk = mix32(uk, fbits(out->mold_alpha));
    uk = mix32(uk, fbits(out->mold_coverage));
    uk = mix32(uk, fbits(out->mold_coverage_softness));
    uk = mix32(uk, (uint32_t)out->mold_variant);   /* uniform-only: NOT in eligibility/resource key */
    uk = mix32(uk, fbits(out->mold_tint_r));
    uk = mix32(uk, fbits(out->mold_tint_g));
    uk = mix32(uk, fbits(out->mold_tint_b));
    uk = mix32(uk, fbits(out->mold_scale));
    uk = mix32(uk, (uint32_t)out->mold_wall_distribution);
    uk = mix32(uk, fbits(out->mold_wall_height));
    uk = mix32(uk, fbits(out->mold_wall_fade));
    /* Wall runoff */
    uk = mix32(uk, (uint32_t)out->ww_variant);     /* uniform-only */
    uk = mix32(uk, fbits(out->ww_alpha));
    uk = mix32(uk, fbits(out->ww_coverage));
    uk = mix32(uk, fbits(out->ww_scale));
    uk = mix32(uk, fbits(out->ww_wetness));
    uk = mix32(uk, fbits(out->ww_speed));
    uk = mix32(uk, fbits(out->ww_trail_length));
    uk = mix32(uk, fbits(out->ww_droplet_balance));
    uk = mix32(uk, (uint32_t)out->ww_distribution);
    uk = mix32(uk, fbits(out->ww_wall_reach));
    uk = mix32(uk, fbits(out->ww_wall_fade));
    /* Greenery - foliage_motion IS a uniform input but never a resource/statebit
     * key: motion may not trigger preparation or a program rebuild. */
    uk = mix32(uk, (uint32_t)out->greenery_variant);   /* uniform-only */
    uk = mix32(uk, fbits(out->greenery_alpha));
    uk = mix32(uk, fbits(out->greenery_coverage));
    uk = mix32(uk, fbits(out->greenery_coverage_softness));
    uk = mix32(uk, fbits(out->greenery_scale));
    uk = mix32(uk, fbits(out->greenery_thickness));
    uk = mix32(uk, fbits(out->greenery_damp_bias));
    uk = mix32(uk, fbits(out->greenery_foliage_motion));
    uk = mix32(uk, fbits(out->greenery_tint_r));
    uk = mix32(uk, fbits(out->greenery_tint_g));
    uk = mix32(uk, fbits(out->greenery_tint_b));
    uk = mix32(uk, (uint32_t)out->greenery_wall_distribution);
    uk = mix32(uk, fbits(out->greenery_wall_height));
    uk = mix32(uk, fbits(out->greenery_wall_fade));
    /* Cracks - every appearance control is uniform-only: none of them may enter
     * the resource or statebit keys, so a live change never prepares again. */
    uk = mix32(uk, (uint32_t)out->cracks_variant);
    uk = mix32(uk, fbits(out->cracks_alpha));
    uk = mix32(uk, fbits(out->cracks_density));
    uk = mix32(uk, fbits(out->cracks_scale));
    uk = mix32(uk, fbits(out->cracks_width));
    uk = mix32(uk, fbits(out->cracks_depth));
    uk = mix32(uk, fbits(out->cracks_branching));
    uk = mix32(uk, fbits(out->cracks_chipping));
    uk = mix32(uk, fbits(out->cracks_edge_softness));
    uk = mix32(uk, fbits(out->cracks_cavity_darkness));
    uk = mix32(uk, (uint32_t)out->cracks_wall_distribution);
    uk = mix32(uk, fbits(out->cracks_wall_height));
    uk = mix32(uk, fbits(out->cracks_wall_fade));
    uk = mix32(uk, (uint32_t)out->brick_variant);
    uk = mix32(uk, fbits(out->brick_alpha));
    uk = mix32(uk, fbits(out->brick_coverage));
    uk = mix32(uk, fbits(out->brick_coverage_softness));
    uk = mix32(uk, fbits(out->brick_scale));
    uk = mix32(uk, fbits(out->brick_relief));
    uk = mix32(uk, fbits(out->brick_mortar_width));
    uk = mix32(uk, fbits(out->brick_mortar_depth));
    uk = mix32(uk, fbits(out->brick_irregularity));
    uk = mix32(uk, fbits(out->brick_chipping));
    uk = mix32(uk, fbits(out->brick_color_variation));
    uk = mix32(uk, fbits(out->brick_tint_r));
    uk = mix32(uk, fbits(out->brick_tint_g));
    uk = mix32(uk, fbits(out->brick_tint_b));
    uk = mix32(uk, (uint32_t)out->brick_wall_distribution);
    uk = mix32(uk, fbits(out->brick_wall_height));
    uk = mix32(uk, fbits(out->brick_wall_fade));
    uk = mix32(uk, fbits(out->brick_geometry));
    /* Crawlers - every appearance/motion control is uniform-only.  The crawler
     * PHASE is deliberately absent: it is a timeline, not a configuration input,
     * so it may never enter this key, the eligibility key, the resource key or
     * the monotonic generation. */
    uk = mix32(uk, (uint32_t)out->crawlers_variant);
    uk = mix32(uk, fbits(out->crawlers_alpha));
    uk = mix32(uk, fbits(out->crawlers_density));
    uk = mix32(uk, fbits(out->crawlers_scale));
    uk = mix32(uk, fbits(out->crawlers_speed));
    uk = mix32(uk, fbits(out->crawlers_route_wander));
    uk = mix32(uk, fbits(out->crawlers_gait_motion));
    uk = mix32(uk, fbits(out->crawlers_clustering));
    uk = mix32(uk, fbits(out->crawlers_tint_r));
    uk = mix32(uk, fbits(out->crawlers_tint_g));
    uk = mix32(uk, fbits(out->crawlers_tint_b));
    uk = mix32(uk, (uint32_t)out->crawlers_wall_distribution);
    uk = mix32(uk, fbits(out->crawlers_wall_height));
    uk = mix32(uk, fbits(out->crawlers_wall_fade));
    uk = mix32(uk, fbits(out->crawlers_color_variation));
    uk = mix32(uk, fbits(out->crawlers_size_variation));
    uk = mix32(uk, fbits(out->crawlers_population));
    uk = mix32(uk, fbits(out->crawlers_contrast));
    uk = mix32(uk, out->crawlers_audio_hiss ? 1u : 0u);
    uk = mix32(uk, fbits(out->crawlers_audio_hiss_volume));
    uk = mix32(uk, out->crawlers_audio_flies ? 1u : 0u);
    uk = mix32(uk, fbits(out->crawlers_audio_flies_volume));
    uk = mix32(uk, out->crawlers_contact_lava ? 1u : 0u);
    uk = mix32(uk, out->crawlers_contact_meteors ? 1u : 0u);
    uk = mix32(uk, out->crawlers_contact_lightning ? 1u : 0u);
    uk = mix32(uk, out->crawlers_contact_weapons ? 1u : 0u);
    uk = mix32(uk, (uint32_t)out->debug);
    /* Surface Coverings: every control has a measurable sink, so every control
     * must move the uniform key.  `phase` is deliberately absent — it is a
     * timeline, not a configuration input. */
    uk = mix32(uk, (uint32_t)out->coverings_order);
    for (int ci = 0; ci < 2; ci++) {
        const r_avfx_coverings_layer_t *cl = &out->coverings[ci];
        uk = mix32(uk, (uint32_t)cl->material);
        uk = mix32(uk, (uint32_t)cl->basis_layer);
        /* Recipe optics are uniform inputs, never eligibility/resource keys. */
        uk = mix32(uk, fbits(cl->recipe_metalness));
        uk = mix32(uk, fbits(cl->recipe_conductor_strength));
        uk = mix32(uk, fbits(cl->recipe_reflection_strength));
        uk = mix32(uk, fbits(cl->recipe_oxidation));
        uk = mix32(uk, (cl->floors ? 1u : 0u) | (cl->walls ? 2u : 0u)
                       | (cl->ceilings ? 4u : 0u));
        uk = mix32(uk, fbits(cl->alpha));
        uk = mix32(uk, fbits(cl->coverage));
        uk = mix32(uk, fbits(cl->coverage_softness));
        uk = mix32(uk, fbits(cl->scale));
        uk = mix32(uk, fbits(cl->rotation));
        uk = mix32(uk, fbits(cl->stretch));
        uk = mix32(uk, fbits(cl->tint_r));
        uk = mix32(uk, fbits(cl->tint_g));
        uk = mix32(uk, fbits(cl->tint_b));
        uk = mix32(uk, (uint32_t)cl->distribution);
        uk = mix32(uk, fbits(cl->distribution_scale));
        uk = mix32(uk, fbits(cl->distribution_reach));
        uk = mix32(uk, fbits(cl->distribution_softness));
        uk = mix32(uk, fbits(cl->distribution_direction));
        uk = mix32(uk, fbits(cl->relief));
        uk = mix32(uk, fbits(cl->depth));
        uk = mix32(uk, fbits(cl->cavity));
        uk = mix32(uk, fbits(cl->roughness));
        uk = mix32(uk, (uint32_t)cl->motion_mode);
        uk = mix32(uk, fbits(cl->motion_strength));
        uk = mix32(uk, fbits(cl->motion_speed));
        uk = mix32(uk, fbits(cl->motion_scale));
        uk = mix32(uk, fbits(cl->motion_direction));
        uk = mix32(uk, fbits(cl->motion_turbulence));
    }
    out->uniform_key = uk;

    /* key 2: resource identity — the SET of family asset schemas the current
     * request needs resident. The refresh half owns monotonic residency and
     * mixes backend/renderer + map/topology generation into its own copy; it
     * prepares a candidate only for a requested-but-not-resident family. Mold-only
     * keeps the accepted 0x00010001 value byte-for-byte. */
    out->resource_key = 0x00010000u | (out->requested_family_mask & 0xFFu);

    uint32_t sig = mix32(mix32(ek, uk), out->resource_key);
    if (!s_have_sig || sig != s_last_sig) {
        s_last_sig = sig;
        s_have_sig = true;
        s_generation++;
    }
    out->generation = s_generation;
    /* Both phases are integrated once per frame at the publish seam, not here:
     * Resolve() is a pure idempotent function of the cvars. */
    out->anim_phase = 0.0f;
    out->crawler_phase = 0.0f;
}

bool CL_AVFX_SurfaceMaterials_Configured(void)
{
    q2px_surfmat_snapshot_t s;
    CL_AVFX_SurfaceMaterials_Resolve(&s);
    return s.requested;
}

/* Whether a construction-gate change actually needs a named loading preparation
 * (a non-resident requested family / unlinked evaluator / unbaked eligibility) —
 * used by the refresh prewarm hook so a RESIDENT family re-enable, a disable, or a
 * uniform-only control never re-runs the loading path (Codex A4). */
bool CL_AVFX_SurfaceMaterials_PreparationRequired(void)
{
    q2px_surfmat_snapshot_t s;
    CL_AVFX_SurfaceMaterials_Resolve(&s);
    return R_AvfxSurfaceMaterials_NeedsPreparation(s.requested_family_mask);
}

/* Publish the resolved snapshot to the refresh half — ONCE per frame at the
 * client->refresh seam, before rendering. The refresh side and every reflected
 * receiver read only this. */
void CL_AVFX_SurfaceMaterials_PublishFrame(void)
{
    /* Single client-side scalar flow clock (TZ §8.2). Integrated once per client
     * frame from resolved speed so a live speed change alters velocity without
     * teleporting beads. Excluded from every cache key and the generation.
     * Pathological frame deltas are clamped; the accumulator wraps to keep GLSL
     * precision bounded.  It lives in MODULE state (not a function-local static)
     * so the map/effect timeline lifecycle can reset it (Codex A6). */
    q2px_surfmat_snapshot_t s;
    CL_AVFX_SurfaceMaterials_Resolve(&s);

    float dt = cls.frametime;
    if (!(dt > 0.0f)) dt = 0.0f;          /* NaN / negative -> hold */
    if (dt > 0.1f)    dt = 0.1f;          /* clamp long hitches */
    s_anim_phase += dt * s.ww_speed;
    if (s_anim_phase > 100000.0f)
        s_anim_phase -= 100000.0f;        /* wrap; profile envelopes are periodic */

    /* The Crawlers timeline: the SECOND and last integration in this module, and
     * the only one for this family.  It is deliberately NOT s_anim_phase * speed:
     * that accumulator already carries Wall-runoff speed, so an insect's gait
     * would change when the user retuned water.  Speed 0 skips the integration
     * entirely, which freezes the exact current world positions instead of
     * disabling the family; restoring speed continues from this same phase, so a
     * live speed change alters velocity and never teleports a crawler. */
    s_crawler_phase += dt * s.crawlers_speed;
    if (s_crawler_phase > 100000.0f)
        s_crawler_phase -= 100000.0f;     /* wrap; every route envelope is periodic */

    /* The Coverings module owns ONE unscaled clock; a layer's phase is that
     * clock times its own speed, resolved above.  Advancing here — the single
     * client-frame publisher — keeps mirrors, puddles and BSP water on exactly
     * the same phase as the direct view. */
    CL_AVFX_SurfaceCoverings_AdvanceClock(dt);

    r_avfx_surface_materials_t r;
    memset(&r, 0, sizeof(r));
    r.requested              = s.requested;
    r.requested_family_mask  = s.requested_family_mask;
    /* Mold */
    r.mold_walls             = s.mold_walls;
    r.mold_floors            = s.mold_floors;
    r.mold_variant           = s.mold_variant;
    r.mold_alpha             = s.mold_alpha;
    r.mold_coverage          = s.mold_coverage;
    r.mold_coverage_softness = s.mold_coverage_softness;
    r.mold_tint_r            = s.mold_tint_r;
    r.mold_tint_g            = s.mold_tint_g;
    r.mold_tint_b            = s.mold_tint_b;
    r.mold_scale             = s.mold_scale;
    r.mold_wall_distribution = s.mold_wall_distribution;
    r.mold_wall_height       = s.mold_wall_height;
    r.mold_wall_fade         = s.mold_wall_fade;
    /* Wall runoff */
    r.ww_variant             = s.ww_variant;
    r.ww_alpha               = s.ww_alpha;
    r.ww_coverage            = s.ww_coverage;
    r.ww_scale               = s.ww_scale;
    r.ww_wetness             = s.ww_wetness;
    r.ww_speed               = s.ww_speed;
    r.ww_trail_length        = s.ww_trail_length;
    r.ww_droplet_balance     = s.ww_droplet_balance;
    r.ww_distribution        = s.ww_distribution;
    r.ww_wall_reach          = s.ww_wall_reach;
    r.ww_wall_fade           = s.ww_wall_fade;
    /* Greenery */
    r.greenery_walls              = s.greenery_walls;
    r.greenery_floors             = s.greenery_floors;
    r.greenery_variant            = s.greenery_variant;
    r.greenery_alpha              = s.greenery_alpha;
    r.greenery_coverage           = s.greenery_coverage;
    r.greenery_coverage_softness  = s.greenery_coverage_softness;
    r.greenery_scale              = s.greenery_scale;
    r.greenery_thickness          = s.greenery_thickness;
    r.greenery_damp_bias          = s.greenery_damp_bias;
    r.greenery_foliage_motion     = s.greenery_foliage_motion;
    r.greenery_tint_r             = s.greenery_tint_r;
    r.greenery_tint_g             = s.greenery_tint_g;
    r.greenery_tint_b             = s.greenery_tint_b;
    r.greenery_wall_distribution  = s.greenery_wall_distribution;
    r.greenery_wall_height        = s.greenery_wall_height;
    r.greenery_wall_fade          = s.greenery_wall_fade;
    /* Cracks */
    r.cracks_walls             = s.cracks_walls;
    r.cracks_floors            = s.cracks_floors;
    r.cracks_variant           = s.cracks_variant;
    r.cracks_alpha             = s.cracks_alpha;
    r.cracks_density           = s.cracks_density;
    r.cracks_scale             = s.cracks_scale;
    r.cracks_width             = s.cracks_width;
    r.cracks_depth             = s.cracks_depth;
    r.cracks_branching         = s.cracks_branching;
    r.cracks_chipping          = s.cracks_chipping;
    r.cracks_edge_softness     = s.cracks_edge_softness;
    r.cracks_cavity_darkness   = s.cracks_cavity_darkness;
    r.cracks_wall_distribution = s.cracks_wall_distribution;
    r.cracks_wall_height       = s.cracks_wall_height;
    r.cracks_wall_fade         = s.cracks_wall_fade;
    r.brick_walls              = s.brick_walls;
    r.brick_floors             = s.brick_floors;
    r.brick_variant            = s.brick_variant;
    r.brick_alpha              = s.brick_alpha;
    r.brick_coverage           = s.brick_coverage;
    r.brick_coverage_softness  = s.brick_coverage_softness;
    r.brick_scale              = s.brick_scale;
    r.brick_relief             = s.brick_relief;
    r.brick_mortar_width       = s.brick_mortar_width;
    r.brick_mortar_depth       = s.brick_mortar_depth;
    r.brick_irregularity       = s.brick_irregularity;
    r.brick_chipping           = s.brick_chipping;
    r.brick_color_variation    = s.brick_color_variation;
    r.brick_tint_r             = s.brick_tint_r;
    r.brick_tint_g             = s.brick_tint_g;
    r.brick_tint_b             = s.brick_tint_b;
    r.brick_wall_distribution  = s.brick_wall_distribution;
    r.brick_wall_height        = s.brick_wall_height;
    r.brick_wall_fade          = s.brick_wall_fade;
    r.brick_geometry           = s.brick_geometry;
    /* Crawlers */
    r.crawlers_walls             = s.crawlers_walls;
    r.crawlers_floors            = s.crawlers_floors;
    r.crawlers_variant           = s.crawlers_variant;
    r.crawlers_alpha             = s.crawlers_alpha;
    r.crawlers_density           = s.crawlers_density;
    r.crawlers_scale             = s.crawlers_scale;
    r.crawlers_speed             = s.crawlers_speed;
    r.crawlers_route_wander      = s.crawlers_route_wander;
    r.crawlers_gait_motion       = s.crawlers_gait_motion;
    r.crawlers_clustering        = s.crawlers_clustering;
    r.crawlers_tint_r            = s.crawlers_tint_r;
    r.crawlers_tint_g            = s.crawlers_tint_g;
    r.crawlers_tint_b            = s.crawlers_tint_b;
    r.crawlers_wall_distribution = s.crawlers_wall_distribution;
    r.crawlers_wall_height       = s.crawlers_wall_height;
    r.crawlers_wall_fade         = s.crawlers_wall_fade;
    r.crawlers_color_variation   = s.crawlers_color_variation;
    r.crawlers_size_variation    = s.crawlers_size_variation;
    r.crawlers_population        = s.crawlers_population;
    r.crawlers_contrast          = s.crawlers_contrast;
    r.crawlers_audio_hiss        = s.crawlers_audio_hiss;
    r.crawlers_audio_hiss_volume = s.crawlers_audio_hiss_volume;
    r.crawlers_audio_flies       = s.crawlers_audio_flies;
    r.crawlers_audio_flies_volume = s.crawlers_audio_flies_volume;
    r.crawlers_contact_lava      = s.crawlers_contact_lava;
    r.crawlers_contact_meteors   = s.crawlers_contact_meteors;
    r.crawlers_contact_lightning = s.crawlers_contact_lightning;
    r.crawlers_contact_weapons   = s.crawlers_contact_weapons;
    /* Drawing — lanes plus the ONE document revision every receiver reads. */
    r.drawing_walls              = s.drawing_walls;
    r.drawing_ceilings           = s.drawing_ceilings;
    r.drawing_floors             = s.drawing_floors;
    r.drawing_revision           = CL_AvfxSurfaceDrawing_Revision();
    /* Shared */
    r.quality                = s.quality;
    r.seed                   = s.seed;
    r.distance               = s.distance;
    r.anim_phase             = s_anim_phase;
    r.crawler_phase          = s_crawler_phase;
    r.debug                  = s.debug;
    memcpy(r.coverings, s.coverings, sizeof(r.coverings));
    r.coverings_order        = s.coverings_order;
    r.eligibility_key        = s.eligibility_key;
    r.uniform_key            = s.uniform_key;
    r.resource_key           = s.resource_key;
    r.generation             = s.generation;
    R_AvfxSurfaceMaterials_Publish(&r);
}

/* Scoped resets — each cvar returns to its own registered default_string, so the
 * reset can never drift from the registration schema (TZ §8 one-schema rule). */
static void sm_reset_mold(void)
{
    Cvar_Reset(sm_mold);
    Cvar_Reset(sm_mold_walls);
    Cvar_Reset(sm_mold_floors);
    Cvar_Reset(sm_mold_alpha);
    Cvar_Reset(sm_mold_coverage);
    Cvar_Reset(sm_mold_coverage_softness);
    Cvar_Reset(sm_mold_variant);
    Cvar_Reset(sm_mold_tint_r);
    Cvar_Reset(sm_mold_tint_g);
    Cvar_Reset(sm_mold_tint_b);
    Cvar_Reset(sm_mold_scale);
    Cvar_Reset(sm_mold_wall_distribution);
    Cvar_Reset(sm_mold_wall_height);
    Cvar_Reset(sm_mold_wall_fade);
}

static void sm_reset_wall_water(void)
{
    Cvar_Reset(sm_ww);
    Cvar_Reset(sm_ww_variant);
    Cvar_Reset(sm_ww_alpha);
    Cvar_Reset(sm_ww_coverage);
    Cvar_Reset(sm_ww_scale);
    Cvar_Reset(sm_ww_wetness);
    Cvar_Reset(sm_ww_speed);
    Cvar_Reset(sm_ww_trail_length);
    Cvar_Reset(sm_ww_droplet_balance);
    Cvar_Reset(sm_ww_distribution);
    Cvar_Reset(sm_ww_wall_reach);
    Cvar_Reset(sm_ww_wall_fade);
}

static void sm_reset_greenery(void)
{
    Cvar_Reset(sm_green);
    Cvar_Reset(sm_green_walls);
    Cvar_Reset(sm_green_floors);
    Cvar_Reset(sm_green_variant);
    Cvar_Reset(sm_green_alpha);
    Cvar_Reset(sm_green_coverage);
    Cvar_Reset(sm_green_coverage_softness);
    Cvar_Reset(sm_green_scale);
    Cvar_Reset(sm_green_thickness);
    Cvar_Reset(sm_green_damp_bias);
    Cvar_Reset(sm_green_foliage_motion);
    Cvar_Reset(sm_green_tint_r);
    Cvar_Reset(sm_green_tint_g);
    Cvar_Reset(sm_green_tint_b);
    Cvar_Reset(sm_green_wall_distribution);
    Cvar_Reset(sm_green_wall_height);
    Cvar_Reset(sm_green_wall_fade);
}

static void sm_reset_cracks(void)
{
    Cvar_Reset(sm_cr);
    Cvar_Reset(sm_cr_walls);
    Cvar_Reset(sm_cr_floors);
    Cvar_Reset(sm_cr_variant);
    Cvar_Reset(sm_cr_alpha);
    Cvar_Reset(sm_cr_density);
    Cvar_Reset(sm_cr_scale);
    Cvar_Reset(sm_cr_width);
    Cvar_Reset(sm_cr_depth);
    Cvar_Reset(sm_cr_branching);
    Cvar_Reset(sm_cr_chipping);
    Cvar_Reset(sm_cr_edge_softness);
    Cvar_Reset(sm_cr_cavity_darkness);
    Cvar_Reset(sm_cr_wall_distribution);
    Cvar_Reset(sm_cr_wall_height);
    Cvar_Reset(sm_cr_wall_fade);
}

static void sm_reset_brick(void)
{
    Cvar_Reset(sm_br);
    Cvar_Reset(sm_br_walls);
    Cvar_Reset(sm_br_floors);
    Cvar_Reset(sm_br_variant);
    Cvar_Reset(sm_br_alpha);
    Cvar_Reset(sm_br_coverage);
    Cvar_Reset(sm_br_coverage_softness);
    Cvar_Reset(sm_br_scale);
    Cvar_Reset(sm_br_relief);
    Cvar_Reset(sm_br_mortar_width);
    Cvar_Reset(sm_br_mortar_depth);
    Cvar_Reset(sm_br_irregularity);
    Cvar_Reset(sm_br_chipping);
    Cvar_Reset(sm_br_color_variation);
    Cvar_Reset(sm_br_tint_r);
    Cvar_Reset(sm_br_tint_g);
    Cvar_Reset(sm_br_tint_b);
    Cvar_Reset(sm_br_wall_distribution);
    Cvar_Reset(sm_br_wall_height);
    Cvar_Reset(sm_br_wall_fade);
    Cvar_Reset(sm_br_geometry);
}

static void sm_reset_registered_name_(const char *name)
{
    cvar_t *var = Cvar_FindVar(name);
    if (var)
        Cvar_Reset(var);
}

static void sm_reset_crawlers(void)
{
    Cvar_Reset(sm_cw);
    Cvar_Reset(sm_cw_walls);
    Cvar_Reset(sm_cw_floors);
    Cvar_Reset(sm_cw_variant);
    Cvar_Reset(sm_cw_alpha);
    Cvar_Reset(sm_cw_density);
    Cvar_Reset(sm_cw_scale);
    Cvar_Reset(sm_cw_speed);
    Cvar_Reset(sm_cw_route_wander);
    Cvar_Reset(sm_cw_gait_motion);
    Cvar_Reset(sm_cw_clustering);
    Cvar_Reset(sm_cw_tint_r);
    Cvar_Reset(sm_cw_tint_g);
    Cvar_Reset(sm_cw_tint_b);
    Cvar_Reset(sm_cw_wall_distribution);
    Cvar_Reset(sm_cw_wall_height);
    Cvar_Reset(sm_cw_wall_fade);
    Cvar_Reset(sm_cw_color_variation);
    Cvar_Reset(sm_cw_size_variation);
    Cvar_Reset(sm_cw_population);
    Cvar_Reset(sm_cw_contrast);
    Cvar_Reset(sm_cw_audio_hiss);
    Cvar_Reset(sm_cw_audio_hiss_volume);
    Cvar_Reset(sm_cw_audio_flies);
    Cvar_Reset(sm_cw_audio_flies_volume);
    Cvar_Reset(sm_cw_contact_lava);
    Cvar_Reset(sm_cw_contact_meteors);
    Cvar_Reset(sm_cw_contact_lightning);
    Cvar_Reset(sm_cw_contact_weapons);
    Cvar_Reset(sm_cw_puddle_wake);
    Cvar_Reset(sm_cw_puddle_wake_strength);
    Cvar_Reset(sm_cw_puddle_wake_width);
    Cvar_Reset(sm_cw_puddle_wake_thickness);
    Cvar_Reset(sm_cw_puddle_wake_alpha);
    Cvar_Reset(sm_cw_puddle_wake_trail);
    Cvar_Reset(sm_cw_puddle_wake_fade);
    Cvar_Reset(sm_cw_grass_interaction);
    Cvar_Reset(sm_cw_grass_strength);
    Cvar_Reset(sm_cw_grass_radius);
    Cvar_Reset(sm_cw_grass_recovery);
    Cvar_Reset(sm_cw_blood);
    Cvar_Reset(sm_cw_blood_alpha);
    Cvar_Reset(sm_cw_blood_size);
    Cvar_Reset(sm_cw_blood_spread_speed);
    Cvar_Reset(sm_cw_blood_persistence);
    /* The airborne wildlife-blood family is shown inside the Wildlife
     * subtree and belongs to the same ordinary-AVFX preset domain.  Keep the
     * broad Reset Wildlife promise complete even though this deep family is
     * registered by q2prox_particle_family.c rather than this module. */
    sm_reset_registered_name_("cl_avfx_particle_wildlife_blood_enable");
    sm_reset_registered_name_("cl_avfx_particle_rgb_wildlife_blood_custom");
    sm_reset_registered_name_("cl_avfx_particle_rgb_wildlife_blood_r");
    sm_reset_registered_name_("cl_avfx_particle_rgb_wildlife_blood_g");
    sm_reset_registered_name_("cl_avfx_particle_rgb_wildlife_blood_b");
    /* Reset Wildlife owns the optional local-SP Snake combat controls too.  They
     * are registered in their own deep module, so without this call they would
     * silently survive the reset the menu row promises. */
    CL_Q2PX_SnakeCombat_ResetCvars();
}

void CL_AVFX_SurfaceMaterials_ResolveWildlifeSurfaceFx(
    q2px_wildlife_surface_fx_t *out)
{
    if (!out) return;
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    memset(out, 0, sizeof(*out));
    out->quality = clampi(sm_quality->integer, 0, 3);
    /* The family/global masters are intentionally part of this resolved gate:
     * a live wake or blood record fades out naturally, but no new work starts
     * while Wildlife is disabled. */
    bool enabled = sm_master->integer && sm_cw->integer
                && sm_cw_floors->integer;
    out->puddle_wake = enabled && sm_cw_puddle_wake->integer;
    out->puddle_wake_strength = clampf(sm_cw_puddle_wake_strength->value, 0.0f, 3.0f);
    out->puddle_wake_width = clampf(sm_cw_puddle_wake_width->value, 0.25f, 4.0f);
    out->puddle_wake_thickness = clampf(sm_cw_puddle_wake_thickness->value, 0.10f, 4.0f);
    out->puddle_wake_alpha = clampf(sm_cw_puddle_wake_alpha->value, 0.0f, 1.0f);
    out->puddle_wake_trail = clampf(sm_cw_puddle_wake_trail->value, 0.25f, 4.0f);
    out->puddle_wake_fade = clampf(sm_cw_puddle_wake_fade->value, 0.25f, 4.0f);
    out->snow_tracks = enabled;
    out->grass_interaction = enabled && sm_cw_grass_interaction->integer;
    out->grass_strength = clampf(sm_cw_grass_strength->value, 0.0f, 3.0f);
    out->grass_radius = clampf(sm_cw_grass_radius->value, 0.25f, 4.0f);
    out->grass_recovery = clampf(sm_cw_grass_recovery->value, 0.10f, 5.0f);
    out->blood = enabled && sm_cw_blood->integer;
    out->blood_alpha = clampf(sm_cw_blood_alpha->value, 0.0f, 1.0f);
    out->blood_size = clampf(sm_cw_blood_size->value, 0.25f, 4.0f);
    out->blood_spread_speed = clampf(sm_cw_blood_spread_speed->value, 0.10f, 4.0f);
    out->blood_persistence = clampf(sm_cw_blood_persistence->value, 0.10f, 4.0f);
}

static void sm_defaults_crawlers_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_crawlers();
}

static void sm_defaults_brick_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_brick();
}

static void sm_defaults_mold_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_mold();
}

static void sm_defaults_wall_water_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_wall_water();
}

static void sm_defaults_greenery_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_greenery();
}

static void sm_defaults_cracks_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    sm_reset_cracks();
}

static void sm_defaults_all_f(void)
{
    CL_AVFX_SurfaceMaterials_RegisterCvars();
    Cvar_Reset(sm_master);
    Cvar_Reset(sm_quality);
    Cvar_Reset(sm_distance);
    Cvar_Reset(sm_seed);
    sm_reset_mold();
    sm_reset_wall_water();
    sm_reset_greenery();
    sm_reset_cracks();
    sm_reset_brick();
    sm_reset_crawlers();
    Cvar_Reset(sm_debug);
}

void CL_AVFX_SurfaceMaterials_RegisterCommands(void)
{
    Cmd_AddCommand("cl_avfx_defaults_surface_materials", sm_defaults_all_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_mold", sm_defaults_mold_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_wall_water", sm_defaults_wall_water_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_greenery", sm_defaults_greenery_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_cracks", sm_defaults_cracks_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_brick", sm_defaults_brick_f);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_crawlers", sm_defaults_crawlers_f);
}
