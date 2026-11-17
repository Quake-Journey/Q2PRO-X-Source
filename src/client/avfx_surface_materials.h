/*
 * Q2PRO-X 1.5 AVFX Surface Materials — client (CPU) half.
 *
 * Owns cvars, the ONE canonical normalize/resolve helper and the compact resolved
 * snapshot the refresh (GPU) half consumes. Gates and diagnostics read the resolved
 * snapshot, never raw cvars. M1 slice = MOLD on eligible static-world walls/floors.
 */
#ifndef AVFX_SURFACE_MATERIALS_H
#define AVFX_SURFACE_MATERIALS_H

#include "shared/shared.h"
#include "common/q2prox_surface_quality.h"
#include "refresh/refresh.h"

typedef enum {
    Q2PX_SURFMAT_OFF = 0,
    Q2PX_SURFMAT_PREPARING,
    Q2PX_SURFMAT_READY,
    Q2PX_SURFMAT_FAILED,
} q2px_surfmat_state_t;

/* Compact resolved snapshot. Exactly the normalized values + three separate cache
 * identities (TZ 5.1) and one monotonic publication generation. `requested` is
 * exactly (requested_family_mask != 0). `anim_phase` is the client-integrated
 * flow clock: published but excluded from all keys and the generation. */
typedef struct {
    bool     requested;                 /* == (requested_family_mask != 0) */
    uint32_t requested_family_mask;     /* SURFMAT_FAMILY_* after global/subsystem/family gates */
    /* --- Mold family --- */
    bool     mold_walls;
    bool     mold_floors;
    int      mold_variant;              /* 0 Auto, 1..8 fixed Mold appearance profile */
    float    mold_alpha;                /* 0..1 */
    float    mold_coverage;             /* 0..1 */
    float    mold_coverage_softness;    /* 0..1 edge softness of covered->uncovered */
    float    mold_tint_r;               /* per-channel RGB tint multipliers, 1 = neutral */
    float    mold_tint_g;
    float    mold_tint_b;
    float    mold_scale;                /* 0.25..4 */
    int      mold_wall_distribution;    /* 0 uniform, 1 bottom-up */
    float    mold_wall_height;          /* 0..1 */
    float    mold_wall_fade;            /* 0.01..1 */
    /* --- Wall runoff family (walls-only by product definition) --- */
    int      ww_variant;                /* 0 Auto, 1..6 fixed runoff profile */
    float    ww_alpha;                  /* 0..1 blend strength */
    float    ww_coverage;               /* 0..1 occupied fraction */
    float    ww_scale;                  /* 0.25..4 bead/stream scale */
    float    ww_wetness;                /* 0..1 damp/gloss response */
    float    ww_speed;                  /* 0.10..4 flow speed */
    float    ww_trail_length;           /* 0.25..4 trail length */
    float    ww_droplet_balance;        /* 0 droplets .. 1 streams */
    int      ww_distribution;           /* 0 uniform, 1 top-fed */
    float    ww_wall_reach;             /* 0..1 top-fed vertical reach */
    float    ww_wall_fade;              /* 0.01..1 soft boundary width */
    /* --- Greenery family (independent walls/floors lanes) --- */
    bool     greenery_walls;
    bool     greenery_floors;
    int      greenery_variant;          /* 0 Auto, 1..6 fixed growth profile */
    float    greenery_alpha;            /* 0..1 blend strength */
    float    greenery_coverage;         /* 0..1 occupied fraction */
    float    greenery_coverage_softness;/* 0..1 island-edge softness */
    float    greenery_scale;            /* 0.25..4 world-space feature scale */
    float    greenery_thickness;        /* 0..1 bounded micro-relief strength */
    float    greenery_damp_bias;        /* 0..1 preference for low/damp loci */
    float    greenery_foliage_motion;   /* 0..2 leaf-tip motion; moss/lichen stay fixed */
    float    greenery_tint_r;           /* 0..3 per-channel multipliers, 1 = neutral */
    float    greenery_tint_g;
    float    greenery_tint_b;
    int      greenery_wall_distribution;/* 0 uniform, 1 natural profile growth band */
    float    greenery_wall_height;      /* 0..1 wall band reach */
    float    greenery_wall_fade;        /* 0.01..1 soft irregular boundary */
    /* --- Cracks family (independent walls/floors lanes) --- */
    bool     cracks_walls;
    bool     cracks_floors;
    int      cracks_variant;            /* 0 Auto, 1..6 fixed damage profile */
    float    cracks_alpha;              /* 0..1 overall material blend */
    float    cracks_density;            /* 0..1 sparse system probability */
    float    cracks_scale;              /* 0.25..4 world feature scale */
    float    cracks_width;              /* 0..2 width around the same centreline */
    float    cracks_depth;              /* 0..1 bounded cavity/micro-height */
    float    cracks_branching;          /* 0..1 secondary-branch probability */
    float    cracks_chipping;           /* 0..1 broken rim / spall amount */
    float    cracks_edge_softness;      /* 0..1 finite rim anti-alias */
    float    cracks_cavity_darkness;    /* 0..1 cavity-only darkening */
    int      cracks_wall_distribution;  /* 0 uniform, 1 bottom-up damage band */
    float    cracks_wall_height;        /* 0..1 wall band reach */
    float    cracks_wall_fade;          /* 0.01..1 soft irregular boundary */
    /* --- Brick family (independent walls/floors lanes) --- */
    bool     brick_walls;
    bool     brick_floors;
    int      brick_variant;          /* 0 Auto, 1..6 fixed masonry profile */
    float    brick_alpha;            /* 0..1 overall material blend */
    float    brick_coverage;         /* 0..1 broad coated area */
    float    brick_coverage_softness;/* 0.01..1 organic patch-edge feather */
    float    brick_scale;            /* 0.25..4 brick/course world scale */
    float    brick_relief;           /* 0..1 height/normal/parallax strength */
    float    brick_mortar_width;     /* 0..1 normalized joint width */
    float    brick_mortar_depth;     /* 0..1 joint recession within relief */
    float    brick_irregularity;     /* 0..1 stable course/edge variation */
    float    brick_chipping;         /* 0..1 stable corner/face damage */
    float    brick_color_variation;  /* 0..1 restrained per-brick variation */
    float    brick_tint_r;           /* 0..3 RGB multipliers, 1 = neutral */
    float    brick_tint_g;
    float    brick_tint_b;
    int      brick_wall_distribution;/* 0 uniform, 1 bottom-up broad band */
    float    brick_wall_height;      /* 0..1 wall band reach */
    float    brick_geometry;      /* 0..1 real geometric relief (tessellation) */
    float    brick_wall_fade;        /* 0.01..1 wall-band boundary softness */
    /* --- Crawlers family (independent walls/floors lanes) --- */
    bool     crawlers_walls;
    bool     crawlers_floors;
    int      crawlers_variant;       /* 0 Auto, 1 Random, 2..10 fixed species */
    float    crawlers_alpha;         /* 0..1 final overlay opacity */
    float    crawlers_density;       /* 0..1 stable route occupancy */
    float    crawlers_scale;         /* 0.25..4 physical crawler size */
    float    crawlers_speed;         /* 0..3 travel speed; 0 freezes positions */
    float    crawlers_route_wander;  /* 0..1 route curvature/direction variation */
    float    crawlers_gait_motion;   /* 0..1 leg/body gait amplitude */
    float    crawlers_clustering;    /* 0..1 stable local grouping bias */
    float    crawlers_tint_r;        /* 0..3 RGB multipliers, 1 = neutral */
    float    crawlers_tint_g;
    float    crawlers_tint_b;
    int      crawlers_wall_distribution; /* 0 uniform, 1 bottom-up band */
    float    crawlers_wall_height;   /* 0..1 bottom-up wall reach */
    float    crawlers_wall_fade;     /* 0.01..1 soft noisy wall-band boundary */
    float    crawlers_color_variation; /* 0..1 per-creature colour spread */
    float    crawlers_size_variation;  /* 0..1 per-creature size spread */
    float    crawlers_population;      /* 1..100 peak count multiplier */
    float    crawlers_contrast;        /* 0..1 how hard they read on any surface */
    bool     crawlers_audio_hiss;      /* tongue-flick positional hiss, default off */
    float    crawlers_audio_hiss_volume; /* 0..1 family volume before global AVFX gain */
    bool     crawlers_audio_flies;     /* positional corpse-fly buzzing, default off */
    float    crawlers_audio_flies_volume; /* 0..1 family volume before global AVFX gain */
    bool     crawlers_contact_lava;    /* decorative local wildlife contacts, default off */
    bool     crawlers_contact_meteors;
    bool     crawlers_contact_lightning;
    bool     crawlers_contact_weapons;
    /* --- Drawing family (independent walls+ceilings / floors+slopes lanes) --- */
    bool     drawing_walls;             /* walls and ceilings lane */
    bool     drawing_floors;            /* floors and upward slopes lane */
    /* Ceilings are INACTIVE for every accepted family, so Drawing carries
     * its own lane for them instead of a shared class. */
    bool     drawing_ceilings;
    uint32_t drawing_revision;          /* ONE immutable document revision per frame;
                                         * every direct view and every reflected
                                         * receiver reads this exact value */
    /* --- Surface Coverings: two independent layer instances, one family bit.
     * Resolved by the deep owner module (avfx_surface_coverings.c); this half
     * only carries them into the published snapshot and into the keys. */
    r_avfx_coverings_layer_t coverings[2];
    int      coverings_order;           /* 0 = Floor below Wall, 1 = Wall below Floor */
    /* --- shared --- */
    int      quality;                   /* 0..3 */
    int      seed;                      /* 0..16777215 */
    float    distance;                  /* 512..16384 */
    float    anim_phase;                /* Wall-runoff/Greenery flow clock (NOT in any key) */
    float    crawler_phase;             /* Crawlers-only flow clock (NOT in any key) */
    int      debug;                     /* 0..35 (Crawlers own lanes 30..35) */
    uint32_t eligibility_key;           /* gates only */
    uint32_t uniform_key;               /* quality/distance/seed + every live family param */
    uint32_t resource_key;              /* asset/sidecar/shader schema (+ backend/map gen, refresh) */
    uint32_t generation;                /* bumps once per changed combined signature */
} q2px_surfmat_snapshot_t;

/* Surface reactions owned by Wildlife but consumed by existing puddle/grass
 * systems.  Resolve once per client frame; consumers never read raw cvars. */
typedef struct {
    int   quality;
    bool  puddle_wake;
    float puddle_wake_strength;
    float puddle_wake_width;
    float puddle_wake_thickness;
    float puddle_wake_alpha;
    float puddle_wake_trail;
    float puddle_wake_fade;
    bool  snow_tracks;
    bool  grass_interaction;
    float grass_strength;
    float grass_radius;
    float grass_recovery;
    bool  blood;
    float blood_alpha;
    float blood_size;
    float blood_spread_speed;
    float blood_persistence;
} q2px_wildlife_surface_fx_t;

void CL_AVFX_SurfaceMaterials_RegisterCvars(void);
void CL_AVFX_SurfaceMaterials_RegisterCommands(void);

/* The single canonical normalize: reads every cvar once, clamps exactly to the
 * registered ranges, fills `out`, and bumps a monotonic generation when the
 * combined signature changes. No gate/diagnostic compares raw vs clamped. */
void CL_AVFX_SurfaceMaterials_Resolve(q2px_surfmat_snapshot_t *out);
void CL_AVFX_SurfaceMaterials_ResolveWildlifeSurfaceFx(
    q2px_wildlife_surface_fx_t *out);

/* Effective request predicate (short-circuits before any topology/resource work). */
bool CL_AVFX_SurfaceMaterials_Configured(void);

/* True iff a construction-gate change needs a named loading preparation (cold
 * non-resident family / unlinked evaluator / unbaked eligibility). Resident
 * re-enable, disable and uniform-only controls return false. */
bool CL_AVFX_SurfaceMaterials_PreparationRequired(void);

/* Resolve + publish the snapshot to the refresh half, once per frame before render. */
void CL_AVFX_SurfaceMaterials_PublishFrame(void);

/* Reset the animation flow clock (map load, demo seek, effect timeline clear).
 * Called from CL_AVFX_ClearTransientTimeline — not from receivers or per-draw. */
void CL_AVFX_SurfaceMaterials_ResetTimeline(void);

#endif /* AVFX_SURFACE_MATERIALS_H */
