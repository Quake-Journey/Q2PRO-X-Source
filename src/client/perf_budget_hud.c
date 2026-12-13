/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * perf_budget_hud.c — Q2PRO-X 1.5 real-time Performance & Budget HUD.
 * Production contract: TO-DO/active/tz_2026-07-30_q2prox_1_5_performance_budget_hud.md
 * Evidence ledger:     memory/project_performance_budget_hud_evidence_ledger.md
 *
 * Three stages, one direction:
 *
 *      effective cvars/counters + selected timers   (producers)
 *                        |
 *              typed producer snapshot
 *                        |
 *          interval aggregation / immutable cache   (this module)
 *                        |
 *              localized presenter                  (this module)
 *
 * Everything the HUD shows is a number some subsystem already maintains.  The
 * module adds exactly two kinds of new work, both bounded and both gated:
 *
 *   1. a four-frame CPU sample burst per publication interval, which turns on
 *      the AVFX/refresh interval timers that are otherwise skipped;
 *   2. GL_TIME_ELAPSED queries for the SELECTED slots on those burst frames,
 *      harvested nonblocking over the following ring-depth drain frames.
 *
 * With `cl_perf_hud 0` neither happens and the per-frame path is one branch.
 *
 * Honesty rules encoded here, each of which has cost this project real time:
 *   - occupancy is a real count over a real named capacity; a cvar position is
 *     a SETTING and is drawn with an explicit marker, never as a budget;
 *   - a value with no valid sample renders as warming / unsupported / shared /
 *     unavailable, never as `0.000 ms`;
 *   - a sample carries the renderer generation, so an EGL number can never be
 *     drawn after a switch to WGL;
 *   - a burst is consumed exactly once; re-drawing a published snapshot does
 *     not re-average anything and does not grow a sample count;
 *   - the sign of a number is never an event type.  `-1` appears only as the
 *     documented auto-position sentinel, exactly as in the accepted LagHax
 *     widget, and never as a status or a value.
 */

#include "client.h"
#include "arena_hud.h"
#include "perf_budget_hud.h"
#include "avfx.h"
#include "avfx_jobs.h"
#include "interface_font.h"
#include "scr_oled.h"          /* SCR_OledGetUiAlpha — OLED UI-protection breathing */
#include "refresh/q2prox_perf_telemetry.h"
#include "common/cvar.h"
#include "common/cmd.h"
#include "system/system.h"

/* ------------------------------------------------------------------ */
/* Cvars                                                               */
/* ------------------------------------------------------------------ */

static cvar_t *cl_perf_hud;
static cvar_t *cl_perf_hud_interval;
static cvar_t *cl_perf_hud_alpha;
static cvar_t *cl_perf_hud_scale;
static cvar_t *cl_perf_hud_x;
static cvar_t *cl_perf_hud_y;
static cvar_t *cl_perf_hud_pillarbox_workspace;

static cvar_t *cl_perf_hud_ingame_only;
static cvar_t *cl_perf_hud_show_in_menu;
static cvar_t *cl_perf_hud_active_only;
static cvar_t *cl_perf_hud_show_cost;
static cvar_t *cl_perf_hud_show_budget;
static cvar_t *cl_perf_hud_show_cpu;
static cvar_t *cl_perf_hud_show_gpu;
static cvar_t *cl_perf_hud_show_general;
static cvar_t *cl_perf_hud_show_lighting;
static cvar_t *cl_perf_hud_show_avfx;

static cvar_t *cl_perf_hud_metrics_weather_particles;
static cvar_t *cl_perf_hud_metrics_water_puddles;
static cvar_t *cl_perf_hud_metrics_reflections;
static cvar_t *cl_perf_hud_metrics_sky_celestial;
static cvar_t *cl_perf_hud_metrics_fog_clouds;
static cvar_t *cl_perf_hud_metrics_blackhole;
static cvar_t *cl_perf_hud_metrics_surface_materials;
static cvar_t *cl_perf_hud_metrics_player_contact;
static cvar_t *cl_perf_hud_metrics_postprocess_misc;

#define PBH_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)

#define PBH_INTERVAL_MIN   0.5f
#define PBH_INTERVAL_MAX  10.0f
#define PBH_ALPHA_MIN      0.0f
#define PBH_ALPHA_MAX      1.0f
#define PBH_SCALE_MIN      0.5f
#define PBH_SCALE_MAX      2.0f

/* Bounded, scene-independent sample burst.  Four frames is enough for a stable
 * CPU average without a visible publication spike; the GPU drain window is the
 * query ring depth, because a GL_TIME_ELAPSED result cannot be ready earlier. */
#define PBH_BURST_FRAMES   4

/* How many publications a row survives after its last activity.  Without this
 * hold, a family that produces nothing for a single interval would vanish and
 * come back, and every row below it would jump — which is exactly the noise the
 * active-only filter exists to remove. */
#define PBH_ACTIVE_HOLD_PUBS  3

/* ------------------------------------------------------------------ */
/* Sections, groups, classes, statuses                                 */
/* ------------------------------------------------------------------ */

typedef enum {
    PBH_SEC_GENERAL,
    PBH_SEC_LIGHTING,
    PBH_SEC_AVFX,
    PBH_SEC_COUNT
} pbh_section_t;

typedef enum {
    PBH_GRP_CORE,            /* belongs to its section, not to a metric group */
    PBH_GRP_WEATHER,
    PBH_GRP_WATER,
    PBH_GRP_REFLECT,
    PBH_GRP_SKY,
    PBH_GRP_FOG,
    PBH_GRP_BLACKHOLE,
    PBH_GRP_SURFACE,
    PBH_GRP_CONTACT,
    PBH_GRP_POST,
    PBH_GRP_COUNT
} pbh_group_t;

typedef enum {
    PBH_CLASS_OCCUPANCY,     /* value over a real named capacity */
    PBH_CLASS_COUNT,         /* real count, no named capacity */
    PBH_CLASS_SETTING,       /* cvar position — drawn with the SET marker */
    PBH_CLASS_STATUS,        /* state only */
    PBH_CLASS_TIME           /* a measured duration in ms */
} pbh_class_t;

typedef enum {
    PBH_ST_OK,
    PBH_ST_OFF,
    PBH_ST_BLOCKED,
    PBH_ST_WARMING,
    PBH_ST_UNSUPPORTED,
    PBH_ST_SHARED_WORLD,
    PBH_ST_SHARED_MATERIAL,
    PBH_ST_NOT_ISOLATED,
    PBH_ST_NO_MAP,
    PBH_ST_UNAVAILABLE,
    PBH_ST_AVFX_GLOBAL_OFF,
    PBH_ST_AVFX_MASTER_OFF,
    PBH_ST_AVFX_POLICY,
    /* Subscribed, supported and measured - and the pass still did nothing:
     * zero draw batches inside its own timed scope and a time below the
     * display resolution.  "0.00 ms" reads as "runs, costs nothing"; the truth
     * is "did not run this frame", which is a different fact. */
    PBH_ST_IDLE,
    PBH_ST_COUNT
} pbh_status_t;

/* Stable metric identifiers.  The registry is bounded and every id below has
 * exactly one descriptor; the guard asserts that coverage. */
typedef enum {
    /* General / Frame */
    PBH_M_FRAME,
    PBH_M_ENTITIES,
    PBH_M_PARTICLES,
    PBH_M_AVFX_OVERLAY_QUEUE,
    PBH_M_JOB_WORKERS,
    PBH_M_JOB_WALL,
    PBH_M_AVFX_CPU_TOTAL,
    PBH_M_GPU_WORLD,
    PBH_M_GPU_MATERIAL,
    PBH_M_CPU_MATERIAL,
    PBH_M_CPU_PARTICLES,
    PBH_M_CPU_BEAMS,

    /* Dynamic Lighting */
    PBH_M_LIGHT_MODE,
    PBH_M_LIGHT_DLIGHTS,
    PBH_M_LIGHT_SHADER_LOCALS,
    PBH_M_LIGHT_LIGHTNING,
    PBH_M_LIGHT_EMISSIVE_MAP,
    PBH_M_LIGHT_EMISSIVE_SPAWN,
    PBH_M_LIGHT_FLASHLIGHT,
    PBH_M_LIGHT_SHADOW_CASTERS,
    PBH_M_LIGHT_GPU_SHADOW,
    PBH_M_LIGHT_SET_RADIUS,
    PBH_M_LIGHT_SET_SOFTNESS,
    PBH_M_LIGHT_SET_ALPHA,
    PBH_M_LIGHT_SET_DARK_BOOST,

    /* AVFX — status */
    PBH_M_AVFX_STATE,

    /* AVFX — weather / particles */
    PBH_M_AVFX_RAIN,
    PBH_M_AVFX_RAIN_DROPS,
    PBH_M_AVFX_RAIN_IMPACTS,
    PBH_M_AVFX_SNOW,
    PBH_M_AVFX_SNOW_FIELD,
    PBH_M_AVFX_ASH,
    PBH_M_AVFX_LAVA_STEAM,
    PBH_M_AVFX_CONTACTS,
    PBH_M_AVFX_LIGHTNING,

    /* AVFX — water / puddles */
    PBH_M_AVFX_PUDDLES,
    PBH_M_AVFX_PUDDLE_RINGS,
    PBH_M_AVFX_RUNOFF,
    PBH_M_AVFX_FOAM,
    PBH_M_AVFX_RIPPLES,
    PBH_M_AVFX_SPLASHES,
    PBH_M_AVFX_FLOW,
    PBH_M_AVFX_WATER,

    /* AVFX — reflections */
    PBH_M_AVFX_MIRROR,
    PBH_M_AVFX_GPU_MIRROR_SSR,
    PBH_M_AVFX_GPU_MIRROR_PLANAR,
    PBH_M_AVFX_GPU_MIRROR_COMPOSITE,
    PBH_M_AVFX_GPU_REFLECT_CAPTURE,
    PBH_M_AVFX_GPU_PUDDLE_REFLECT,
    PBH_M_AVFX_GPU_WATER_REFLECT,

    /* AVFX — sky / celestial */
    PBH_M_AVFX_METEORS,
    PBH_M_AVFX_METEOR_TRAINS,
    PBH_M_AVFX_METEOR_PARTICLES,
    PBH_M_AVFX_METEOR_IMPACTS,
    PBH_M_AVFX_COMETS,
    PBH_M_AVFX_SHIPS,
    PBH_M_AVFX_STARS,
    PBH_M_AVFX_GODRAYS,

    /* AVFX — fog / clouds */
    PBH_M_AVFX_VOLFOG,
    PBH_M_AVFX_VOLCLOUDS,
    PBH_M_AVFX_GPU_VOLCLOUDS,

    /* AVFX — black hole */
    PBH_M_AVFX_BLACKHOLE,
    PBH_M_AVFX_BH_CONSUMPTION,
    PBH_M_AVFX_GPU_BH_STAGE,
    PBH_M_AVFX_GPU_BH_FIELD,
    PBH_M_AVFX_GPU_BH_COMPOSITE,

    /* AVFX — surface materials */
    PBH_M_AVFX_SURFACE_MATERIALS,
    PBH_M_AVFX_SURFACE_DRAWING,
    PBH_M_AVFX_GRASS,
    PBH_M_AVFX_GPU_FOLIAGE,

    /* AVFX — player contact effects (PCE-1) */
    PBH_M_CONTACT_RECORDS,
    PBH_M_CONTACT_GPU_SURFACE,
    PBH_M_CONTACT_GPU_REFLECT,
    PBH_M_CONTACT_GPU_WOUNDS,

    /* AVFX — postprocess / misc */
    PBH_M_AVFX_GPU_OVERLAYS,
    PBH_M_AVFX_GPU_POSTPROCESS,
    PBH_M_AVFX_AUDIO_LOOPS,
    PBH_M_AVFX_UPLOADS,

    PBH_M_COUNT
} pbh_metric_id_t;

/* A row descriptor.  `gpu_slot` < 0 means the row has no isolated GPU interval;
 * `gpu_shared` then states WHY, which is what keeps a shared cost labelled
 * shared instead of being divided into a fiction. */
typedef struct {
    uint16_t      id;
    uint8_t       section;
    uint8_t       group;
    uint8_t       cls;
    int8_t        gpu_slot;
    uint8_t       gpu_shared;
    int16_t       cpu_pass;       /* AVFX pass index, -1 = none */
    int8_t        cpu_producer;   /* refresh producer, -1 = none */
    /* SETTING rows only: the cvar's own supported range, taken from the same
     * numbers the menu enforces.  A setting bar shows where the value sits in
     * ITS range; normalising everything to 0..1 would have drawn a full bar for
     * any radius above 1.0 and quietly told the user his lighting was maxed. */
    float         set_min;
    float         set_max;
    const char   *label_en;
    const char   *label_ru;
} pbh_metric_t;

#define PBH_NO_SLOT      (-1)
#define PBH_NO_PASS      (-1)
#define PBH_NO_PRODUCER  (-1)

/* GPU slot indices mirror `glGpuTimerSlot_t` in src/refresh/gl.h.  They are
 * validated against `Q2PX_PerfTelemetry_GpuSlotCount()` at init, and the guard
 * additionally checks the names, so a reordered enum cannot silently retarget a
 * row at the wrong pass. */
enum {
    PBH_SLOT_WORLD = 0,
    PBH_SLOT_MATERIAL,
    PBH_SLOT_VOLCLOUDS,
    PBH_SLOT_FLASHLIGHT_SHADOW,
    PBH_SLOT_REFLECT_CAPTURE,
    PBH_SLOT_PUDDLE_MODEL_REFLECT,
    PBH_SLOT_WATER_MODEL_REFLECT,
    PBH_SLOT_OVERLAYS,
    PBH_SLOT_POSTPROCESS,
    PBH_SLOT_MIRROR_SSR,
    PBH_SLOT_MIRROR_PLANAR_CAPTURE,
    PBH_SLOT_MIRROR_COMPOSITE,
    PBH_SLOT_BLACKHOLE_STAGE,
    PBH_SLOT_BLACKHOLE_FIELD,
    PBH_SLOT_BLACKHOLE_COMPOSITE,
    PBH_SLOT_AVFX_GRASS,
    /* PCE-1 2026-08-28/29 - the Player Contact surface pass, its model
     * reflection replay and the freeze/wound batch each own a GPU interval.
     * They are APPENDED, exactly as the renderer appends them, so no existing
     * row moves; the name check below is what proves that. */
    PBH_SLOT_CONTACT_SURFACE,
    PBH_SLOT_CONTACT_REFLECT,
    PBH_SLOT_CONTACT_WOUNDS,
    PBH_SLOT_AVFX_FOLIAGE,
    PBH_SLOT_EXPECTED_COUNT
};

/* The renderer's own name for every slot this registry claims.  The count
 * alone cannot catch a REORDERED enum - two swapped slots keep the count and
 * silently relabel one pass as another - so the init-time check compares these
 * names against `Q2PX_PerfTelemetry_GpuSlotName()` position by position. */
static const char *const pbh_slot_names_[PBH_SLOT_EXPECTED_COUNT] = {
    "world", "material", "volclouds", "flashlight_shadow",
    "reflect_capture", "puddle_model_reflect", "water_model_reflect",
    "overlays", "postprocess",
    "mirror_ssr", "mirror_planar_capture", "mirror_composite",
    "blackhole_stage", "blackhole_field", "blackhole_composite",
    "avfx_grass", "contact_surface", "contact_reflect", "contact_wounds", "avfx_foliage"
};

/* AVFX CPU pass indices used by the rows below.  They mirror `avfx_perf_pass_t`
 * in avfx.c; the init-time check compares the resolved names, so a renumbered
 * enum is caught instead of silently mislabelling a cost. */
enum {
    PBH_PASS_FRAME_TOTAL = 0,
    PBH_PASS_RAIN = 1,
    PBH_PASS_RAIN_CLOSE = 2,
    PBH_PASS_RAIN_IMPACT = 3,
    PBH_PASS_PUDDLE_DUST = 10,
    PBH_PASS_FOAM_BUBBLES = 12,
    PBH_PASS_FIELD_OVERLAYS = 13,
    PBH_PASS_SNOW_EMIT = 18,
    PBH_PASS_PUDDLE_RINGS = 28,
    PBH_PASS_FIELD_TICK = 29,
    PBH_PASS_PUDDLE_WORLD = 30,
    PBH_PASS_FLOW_RENDER = 31
};

static const pbh_metric_t pbh_metrics[] = {
/*   id                          section          group             class                slot                          shared                 cpu pass                 producer                    EN                       RU */
{ PBH_M_FRAME,                 PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Frame",                 "Кадр" },
{ PBH_M_ENTITIES,              PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Entities",              "Сущности" },
{ PBH_M_PARTICLES,             PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             Q2PX_PERF_PROD_PARTICLES,  0.0f, 0.0f, "Particles",             "Частицы" },
{ PBH_M_AVFX_OVERLAY_QUEUE,    PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_SLOT_OVERLAYS,            PBH_ST_OK,             PBH_NO_PASS,             Q2PX_PERF_PROD_OVERLAYS,   0.0f, 0.0f, "Overlay queue",         "Очередь оверлеев" },
{ PBH_M_JOB_WORKERS,           PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "AVFX workers",          "Потоки AVFX" },
{ PBH_M_JOB_WALL,              PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "AVFX job wall",         "Задание AVFX" },
{ PBH_M_AVFX_CPU_TOTAL,        PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_PASS_FRAME_TOTAL,    PBH_NO_PRODUCER,           0.0f, 0.0f, "AVFX CPU total",        "AVFX всего CPU" },
{ PBH_M_GPU_WORLD,             PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_SLOT_WORLD,               PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "World GPU",             "Мир GPU" },
{ PBH_M_GPU_MATERIAL,          PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_SLOT_MATERIAL,            PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Material GPU",          "Материал GPU" },
{ PBH_M_CPU_MATERIAL,          PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_COUNT,     PBH_SLOT_MATERIAL,            PBH_ST_OK,             PBH_NO_PASS,             Q2PX_PERF_PROD_MATERIAL,   0.0f, 0.0f, "Material faces",        "Грани материала" },
{ PBH_M_CPU_PARTICLES,         PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             Q2PX_PERF_PROD_PARTICLES,  0.0f, 0.0f, "Particle draws",        "Отрисовки частиц" },
{ PBH_M_CPU_BEAMS,             PBH_SEC_GENERAL,  PBH_GRP_CORE,  PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             Q2PX_PERF_PROD_BEAMS,      0.0f, 0.0f, "Beams",                 "Лучи" },

{ PBH_M_LIGHT_MODE,            PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Dynamic lighting",      "Динамический свет" },
{ PBH_M_LIGHT_DLIGHTS,         PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Dynamic lights",        "Динамические источники" },
{ PBH_M_LIGHT_SHADER_LOCALS,   PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Moving lights",         "Подвижные источники" },
{ PBH_M_LIGHT_LIGHTNING,       PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Lightning lights",      "Свет молний" },
{ PBH_M_LIGHT_EMISSIVE_MAP,    PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Map emissive",          "Свет карты" },
{ PBH_M_LIGHT_EMISSIVE_SPAWN,  PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Spawn emissive",        "Свет точек возрождения" },
{ PBH_M_LIGHT_FLASHLIGHT,      PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Flashlight",            "Фонарик" },
{ PBH_M_LIGHT_SHADOW_CASTERS,  PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_MATERIAL,PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Shadow casters",        "Источники теней" },
{ PBH_M_LIGHT_GPU_SHADOW,      PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_TIME,      PBH_SLOT_FLASHLIGHT_SHADOW,   PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Shadow map GPU",        "Карта теней GPU" },
{ PBH_M_LIGHT_SET_RADIUS,      PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_SETTING,   PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.2f, 10.0f, "Radius",                "Радиус" },
{ PBH_M_LIGHT_SET_SOFTNESS,    PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_SETTING,   PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.1f, 5.0f, "Softness",              "Мягкость" },
{ PBH_M_LIGHT_SET_ALPHA,       PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_SETTING,   PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 1.0f, "Alpha",                 "Прозрачность" },
{ PBH_M_LIGHT_SET_DARK_BOOST,  PBH_SEC_LIGHTING, PBH_GRP_CORE,  PBH_CLASS_SETTING,   PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 10.0f, "Dark boost",            "Усиление в темноте" },

{ PBH_M_AVFX_STATE,            PBH_SEC_AVFX,     PBH_GRP_CORE,  PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "AVFX",                  "AVFX" },

{ PBH_M_AVFX_RAIN,             PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_RAIN,           PBH_NO_PRODUCER,           0.0f, 0.0f, "Rain streaks",          "Струи дождя" },
{ PBH_M_AVFX_RAIN_DROPS,       PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_RAIN_CLOSE,     PBH_NO_PRODUCER,           0.0f, 0.0f, "Close drops",           "Ближние капли" },
{ PBH_M_AVFX_RAIN_IMPACTS,     PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_RAIN_IMPACT,    PBH_NO_PRODUCER,           0.0f, 0.0f, "Rain impacts",          "Удары капель" },
{ PBH_M_AVFX_SNOW,             PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_SNOW_EMIT,      PBH_NO_PRODUCER,           0.0f, 0.0f, "Snow flakes",           "Снежинки" },
{ PBH_M_AVFX_SNOW_FIELD,       PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_FIELD_TICK,     PBH_NO_PRODUCER,           0.0f, 0.0f, "Snow patches",          "Снежные участки" },
{ PBH_M_AVFX_ASH,              PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Ash / mist",            "Пепел и дымка" },
{ PBH_M_AVFX_LAVA_STEAM,       PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Lava steam",            "Пар над лавой" },
{ PBH_M_AVFX_CONTACTS,         PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Contacts",              "Контакты" },
{ PBH_M_AVFX_LIGHTNING,        PBH_SEC_AVFX, PBH_GRP_WEATHER,   PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Lightning",             "Молнии" },

{ PBH_M_AVFX_PUDDLES,          PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_PUDDLE_WORLD,   PBH_NO_PRODUCER,           0.0f, 0.0f, "Puddles",               "Лужи" },
{ PBH_M_AVFX_PUDDLE_RINGS,     PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_PUDDLE_RINGS,   PBH_NO_PRODUCER,           0.0f, 0.0f, "Puddle rings",          "Круги на лужах" },
{ PBH_M_AVFX_RUNOFF,           PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Runoff streams",        "Стекающие струи" },
{ PBH_M_AVFX_FOAM,             PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_FOAM_BUBBLES,   PBH_NO_PRODUCER,           0.0f, 0.0f, "Foam bubbles",          "Пузырьки пены" },
{ PBH_M_AVFX_RIPPLES,          PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Ripples",               "Рябь" },
{ PBH_M_AVFX_SPLASHES,         PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Splashes",              "Всплески" },
{ PBH_M_AVFX_FLOW,             PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_PASS_FLOW_RENDER,    PBH_NO_PRODUCER,           0.0f, 0.0f, "Flow sheets",           "Потоки по поверхности" },
{ PBH_M_AVFX_WATER,            PBH_SEC_AVFX, PBH_GRP_WATER,     PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Enhanced water",        "Улучшенная вода" },

{ PBH_M_AVFX_MIRROR,           PBH_SEC_AVFX, PBH_GRP_REFLECT,   PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Mirror surfaces",       "Зеркальные поверхности" },
{ PBH_M_AVFX_GPU_MIRROR_SSR,   PBH_SEC_AVFX, PBH_GRP_REFLECT,   PBH_CLASS_TIME,      PBH_SLOT_MIRROR_SSR,          PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Mirror SSR",            "Зеркала SSR" },
{ PBH_M_AVFX_GPU_MIRROR_PLANAR,PBH_SEC_AVFX, PBH_GRP_REFLECT,   PBH_CLASS_TIME,      PBH_SLOT_MIRROR_PLANAR_CAPTURE,PBH_ST_OK,            PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Mirror capture+blend",  "Захват+сведение зеркала" },
{ PBH_M_AVFX_GPU_MIRROR_COMPOSITE,PBH_SEC_AVFX,PBH_GRP_REFLECT, PBH_CLASS_TIME,      PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Mirror blend",          "Сведение зеркала" },
{ PBH_M_AVFX_GPU_REFLECT_CAPTURE,PBH_SEC_AVFX,PBH_GRP_REFLECT,  PBH_CLASS_TIME,      PBH_SLOT_REFLECT_CAPTURE,     PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Reflection capture",    "Захват отражений" },
{ PBH_M_AVFX_GPU_PUDDLE_REFLECT,PBH_SEC_AVFX, PBH_GRP_REFLECT,  PBH_CLASS_TIME,      PBH_SLOT_PUDDLE_MODEL_REFLECT,PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Puddle reflections",    "Отражения в лужах" },
{ PBH_M_AVFX_GPU_WATER_REFLECT,PBH_SEC_AVFX,  PBH_GRP_REFLECT,  PBH_CLASS_TIME,      PBH_SLOT_WATER_MODEL_REFLECT, PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Water reflections",     "Отражения в воде" },

{ PBH_M_AVFX_METEORS,          PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Meteors",               "Метеоры" },
{ PBH_M_AVFX_METEOR_TRAINS,    PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Meteor trains",         "Хвосты метеоров" },
{ PBH_M_AVFX_METEOR_PARTICLES, PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Meteor particles",      "Частицы метеоров" },
{ PBH_M_AVFX_METEOR_IMPACTS,   PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Meteor impacts",        "Падения метеоров" },
{ PBH_M_AVFX_COMETS,           PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Comets",                "Кометы" },
{ PBH_M_AVFX_SHIPS,            PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Spaceships",            "Корабли" },
{ PBH_M_AVFX_STARS,            PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Stars",                 "Звёзды" },
{ PBH_M_AVFX_GODRAYS,          PBH_SEC_AVFX, PBH_GRP_SKY,       PBH_CLASS_STATUS,    PBH_SLOT_POSTPROCESS,         PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "God rays",              "Лучи солнца" },

{ PBH_M_AVFX_VOLFOG,           PBH_SEC_AVFX, PBH_GRP_FOG,       PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Volumetric fog",        "Объёмный туман" },
{ PBH_M_AVFX_VOLCLOUDS,        PBH_SEC_AVFX, PBH_GRP_FOG,       PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Volumetric clouds",     "Объёмные облака" },
{ PBH_M_AVFX_GPU_VOLCLOUDS,    PBH_SEC_AVFX, PBH_GRP_FOG,       PBH_CLASS_TIME,      PBH_SLOT_VOLCLOUDS,           PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Clouds GPU",            "Облака GPU" },

{ PBH_M_AVFX_BLACKHOLE,        PBH_SEC_AVFX, PBH_GRP_BLACKHOLE, PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Black hole",            "Чёрная дыра" },
{ PBH_M_AVFX_BH_CONSUMPTION,   PBH_SEC_AVFX, PBH_GRP_BLACKHOLE, PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Consumption",           "Поглощение" },
{ PBH_M_AVFX_GPU_BH_STAGE,     PBH_SEC_AVFX, PBH_GRP_BLACKHOLE, PBH_CLASS_TIME,      PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Black hole sky",        "Дыра в небе" },
{ PBH_M_AVFX_GPU_BH_FIELD,     PBH_SEC_AVFX, PBH_GRP_BLACKHOLE, PBH_CLASS_TIME,      PBH_SLOT_BLACKHOLE_FIELD,     PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Black hole field",      "Поле дыры" },
{ PBH_M_AVFX_GPU_BH_COMPOSITE, PBH_SEC_AVFX, PBH_GRP_BLACKHOLE, PBH_CLASS_TIME,      PBH_SLOT_BLACKHOLE_COMPOSITE, PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Black hole composite",  "Сведение дыры" },

{ PBH_M_AVFX_SURFACE_MATERIALS,PBH_SEC_AVFX, PBH_GRP_SURFACE,   PBH_CLASS_STATUS,    PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Surface materials",     "Материалы поверхностей" },
{ PBH_M_AVFX_SURFACE_DRAWING,  PBH_SEC_AVFX, PBH_GRP_SURFACE,   PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Drawing pages",         "Страницы рисунков" },
{ PBH_M_AVFX_GPU_FOLIAGE, PBH_SEC_AVFX, PBH_GRP_SURFACE, PBH_CLASS_TIME, PBH_SLOT_AVFX_FOLIAGE, PBH_ST_OK, PBH_NO_PASS, PBH_NO_PRODUCER, 0, 0, "Foliage GPU", "Листва и папоротники GPU" },
{ PBH_M_AVFX_GRASS,            PBH_SEC_AVFX, PBH_GRP_SURFACE,   PBH_CLASS_COUNT,     PBH_SLOT_AVFX_GRASS,          PBH_ST_OK,             PBH_NO_PASS,             Q2PX_PERF_PROD_GRASS,      0.0f, 0.0f, "Grass instances",       "Экземпляры травы" },

{ PBH_M_CONTACT_RECORDS,       PBH_SEC_AVFX, PBH_GRP_CONTACT,   PBH_CLASS_OCCUPANCY, PBH_NO_SLOT,                  PBH_ST_SHARED_WORLD,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Contact records",       "Записи контактов" },
{ PBH_M_CONTACT_GPU_SURFACE,   PBH_SEC_AVFX, PBH_GRP_CONTACT,   PBH_CLASS_TIME,      PBH_SLOT_CONTACT_SURFACE,     PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Contact surfaces GPU",  "Поверхности контактов GPU" },
{ PBH_M_CONTACT_GPU_REFLECT,   PBH_SEC_AVFX, PBH_GRP_CONTACT,   PBH_CLASS_TIME,      PBH_SLOT_CONTACT_REFLECT,     PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Contact reflect GPU",   "Отражения контактов GPU" },
{ PBH_M_CONTACT_GPU_WOUNDS,    PBH_SEC_AVFX, PBH_GRP_CONTACT,   PBH_CLASS_TIME,      PBH_SLOT_CONTACT_WOUNDS,      PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Contact wounds GPU",    "Раны контактов GPU" },

{ PBH_M_AVFX_GPU_OVERLAYS,     PBH_SEC_AVFX, PBH_GRP_POST,      PBH_CLASS_TIME,      PBH_SLOT_OVERLAYS,            PBH_ST_OK,             PBH_PASS_FIELD_OVERLAYS, PBH_NO_PRODUCER,           0.0f, 0.0f, "Overlays GPU",          "Оверлеи GPU" },
{ PBH_M_AVFX_GPU_POSTPROCESS,  PBH_SEC_AVFX, PBH_GRP_POST,      PBH_CLASS_TIME,      PBH_SLOT_POSTPROCESS,         PBH_ST_OK,             PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Postprocess GPU",       "Постобработка GPU" },
{ PBH_M_AVFX_AUDIO_LOOPS,      PBH_SEC_AVFX, PBH_GRP_POST,      PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_NO_PASS,             PBH_NO_PRODUCER,           0.0f, 0.0f, "Ambient loops",         "Фоновые звуки" },
{ PBH_M_AVFX_UPLOADS,          PBH_SEC_AVFX, PBH_GRP_POST,      PBH_CLASS_COUNT,     PBH_NO_SLOT,                  PBH_ST_NOT_ISOLATED,   PBH_PASS_PUDDLE_DUST,    PBH_NO_PRODUCER,           0.0f, 0.0f, "Atlas uploads KiB",     "Загрузка атласов, КиБ" },
};

_Static_assert(q_countof(pbh_metrics) == PBH_M_COUNT,
               "pbh_metrics must describe every pbh_metric_id_t exactly once");

/* ------------------------------------------------------------------ */
/* Published snapshot                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    uint16_t id;
    uint8_t  section;
    uint8_t  group;
    uint8_t  cls;
    uint8_t  status;

    int      value;
    int      capacity;        /* 0 = no named capacity */
    float    fvalue;          /* SETTING / TIME rows */
    float    set_min;         /* SETTING rows: the cvar's own supported range, */
    float    set_max;         /* carried into the snapshot so the presenter     */
                              /* needs nothing but the published row.           */

    bool     is_sum;          /* this row's cost aggregates the ones below it */
    bool     have_cpu;
    float    cpu_ms;
    uint32_t cpu_samples;

    uint8_t  gpu_status;
    float    gpu_ms;
    uint32_t gpu_draws;      /* draw batches inside the measured scope */
    uint32_t gpu_samples;
    uint32_t gpu_age_frames;
} pbh_row_t;

#define PBH_MAX_ROWS  PBH_M_COUNT

typedef struct {
    bool     valid;
    uint32_t generation;
    unsigned publish_ms;
    uint32_t frame_serial;
    uint32_t burst_id;
    int      burst_frames;

    bool     have_frame;
    float    frame_ms;
    int      fps;

    int      row_count;
    pbh_row_t rows[PBH_MAX_ROWS];
} pbh_snapshot_t;

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static struct {
    bool     initialized;

    /* schedule */
    unsigned last_publish_ms;
    uint32_t burst_id;
    int      burst_frame;        /* 0..PBH_BURST_FRAMES-1 while sampling */
    bool     burst_open;
    int      drain_frames;       /* GPU harvest window after the burst */
    uint32_t request_mask;       /* the mask published for the open burst */
    uint32_t scene_frames;       /* PBH_FrameBegin calls, for no-scene detection */
    uint32_t scene_frames_at_draw;

    /* frame-time sampling inside the burst */
    uint64_t frame_prev_us;
    uint64_t frame_sum_us;
    uint32_t frame_samples;

    /* identity */
    uint32_t generation;

    /* published snapshot, double buffered so the presenter never reads a
     * half-built one */
    pbh_snapshot_t snap[2];
    int            snap_cur;
    uint32_t       published_burst;   /* burst id already turned into a snapshot */

    /* Active-only presentation.  `pub_serial` counts publications; a row stays
     * visible for PBH_ACTIVE_HOLD_PUBS publications after it was last active,
     * so a family that idles for one interval does not blink out and back and
     * make the whole column jump.  Reset by PBH_Invalidate. */
    uint32_t       pub_serial;
    uint32_t       last_active_pub[PBH_M_COUNT];

    /* Slots worth measuring: a family that is switched off or blocked by a
     * parent cannot cost anything, so its query is never issued at all.  Built
     * at publication from the rows that RESOLVED (before the active-only
     * filter, so a row hidden for having no sample yet can still be measured
     * and become visible).  All-ones until the first publication, so the first
     * interval discovers the world instead of guessing. */
    uint32_t       live_slot_mask;
    bool           live_mask_valid;

    /* structural zero-work counters — assertable, printed by perf_hud_info */
    uint64_t publications;
    uint64_t bursts_opened;
    uint64_t bursts_cancelled;
    uint64_t draws;
    uint64_t frame_ticks;

    /* edit mode / rects */
    bool edit_active;
    bool edit_dragging;
    int  edit_mouse_x, edit_mouse_y;
    int  edit_drag_mx, edit_drag_my;
    int  edit_drag_hud_x, edit_drag_hud_y;

    bool rect_valid;
    int  rect_x, rect_y, rect_w, rect_h;
    bool cfg_rect_valid;
    int  cfg_x, cfg_y, cfg_w, cfg_h;

    int  overflow_rows;          /* rows that did not fit the workspace */
} pbh;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static bool pbh_ru(void)
{
    return CL_RussianDisplayEnabled();
}

static const char *pbh_label(const pbh_metric_t *m)
{
    return pbh_ru() ? m->label_ru : m->label_en;
}

static bool pbh_master_on(void)
{
    return cl_perf_hud && cl_perf_hud->integer;
}

static float pbh_interval_sec(void)
{
    float v = cl_perf_hud_interval ? cl_perf_hud_interval->value : 1.0f;
    return Q_clipf(v, PBH_INTERVAL_MIN, PBH_INTERVAL_MAX);
}

static bool pbh_section_selected(int section)
{
    switch (section) {
    case PBH_SEC_GENERAL:  return cl_perf_hud_show_general  && cl_perf_hud_show_general->integer;
    case PBH_SEC_LIGHTING: return cl_perf_hud_show_lighting && cl_perf_hud_show_lighting->integer;
    case PBH_SEC_AVFX:     return cl_perf_hud_show_avfx     && cl_perf_hud_show_avfx->integer;
    default:               return false;
    }
}

static bool pbh_group_selected(int group)
{
    switch (group) {
    case PBH_GRP_CORE:      return true;
    case PBH_GRP_WEATHER:   return cl_perf_hud_metrics_weather_particles && cl_perf_hud_metrics_weather_particles->integer;
    case PBH_GRP_WATER:     return cl_perf_hud_metrics_water_puddles     && cl_perf_hud_metrics_water_puddles->integer;
    case PBH_GRP_REFLECT:   return cl_perf_hud_metrics_reflections       && cl_perf_hud_metrics_reflections->integer;
    case PBH_GRP_SKY:       return cl_perf_hud_metrics_sky_celestial     && cl_perf_hud_metrics_sky_celestial->integer;
    case PBH_GRP_FOG:       return cl_perf_hud_metrics_fog_clouds        && cl_perf_hud_metrics_fog_clouds->integer;
    case PBH_GRP_BLACKHOLE: return cl_perf_hud_metrics_blackhole         && cl_perf_hud_metrics_blackhole->integer;
    case PBH_GRP_SURFACE:   return cl_perf_hud_metrics_surface_materials && cl_perf_hud_metrics_surface_materials->integer;
    case PBH_GRP_CONTACT:   return cl_perf_hud_metrics_player_contact     && cl_perf_hud_metrics_player_contact->integer;
    case PBH_GRP_POST:      return cl_perf_hud_metrics_postprocess_misc  && cl_perf_hud_metrics_postprocess_misc->integer;
    default:                return false;
    }
}

static bool pbh_row_selected(const pbh_metric_t *m)
{
    return pbh_section_selected(m->section) && pbh_group_selected(m->group);
}

/* One switch for the whole cost column - everything to the right of the bars.
 * The PO asked for it because that block is the least self-explanatory part of
 * the widget, and the per-CPU/per-GPU switches are a refinement inside it. */
static bool pbh_show_cost(void)
{
    return cl_perf_hud_show_cost && cl_perf_hud_show_cost->integer;
}

static bool pbh_show_gpu(void)
{
    return pbh_show_cost() && cl_perf_hud_show_gpu && cl_perf_hud_show_gpu->integer;
}

static bool pbh_show_cpu(void)
{
    return pbh_show_cost() && cl_perf_hud_show_cpu && cl_perf_hud_show_cpu->integer;
}

static bool pbh_show_budget(void)
{
    return cl_perf_hud_show_budget && cl_perf_hud_show_budget->integer;
}

/* Defined with the presentation code below; the schedule needs it above. */
bool PBH_IsActive(void);

static bool pbh_active_only(void)
{
    return cl_perf_hud_active_only && cl_perf_hud_active_only->integer;
}

/* Is this row DOING something right now?
 *
 * This is a presentation question, not a collection one: a hidden row is still
 * measured, otherwise the HUD could never notice that rain started. Metric
 * GROUPS control collection; this controls what is worth looking at.
 *
 * A row is inactive when it has nothing to say: its family is off, blocked by a
 * parent, has no map, has no valid sample yet, or is simply empty this frame —
 * which is what makes puddle and snow rows disappear when it is neither raining
 * nor snowing. */
static bool pbh_row_is_active_(const pbh_row_t *r)
{
    if (r->status != PBH_ST_OK)
        return false;

    switch (r->cls) {
    case PBH_CLASS_OCCUPANCY:
    case PBH_CLASS_COUNT:
        return r->value > 0;
    case PBH_CLASS_TIME:
        /* A measured zero IS a measurement, so a ready GPU sample or a timed
         * CPU interval keeps the row; a row with neither has no content. */
        return r->have_cpu || r->gpu_status == PBH_ST_OK || r->fvalue > 0.0f;
    case PBH_CLASS_SETTING:
    case PBH_CLASS_STATUS:
    default:
        /* Reaching PBH_ST_OK already means the owning subsystem is effective. */
        return true;
    }
}

/* The exact set of GPU slots the current selection needs.  A slot nobody
 * selected is never issued, which is what makes "deselected group = zero query
 * activity" a fact rather than a claim about a hidden row. */
static uint32_t pbh_wanted_gpu_mask(void)
{
    if (!pbh_show_gpu())
        return 0;
    uint32_t mask = 0;
    for (int i = 0; i < PBH_M_COUNT; i++) {
        const pbh_metric_t *m = &pbh_metrics[i];
        if (m->gpu_slot < 0)
            continue;
        if (!pbh_row_selected(m))
            continue;
        mask |= 1u << (unsigned)m->gpu_slot;
    }
    /* AND with what actually exists in the world: a feature that is off or
     * blocked cannot have a cost, so measuring it is pure waste.  The mask is
     * all-ones until the first publication so nothing is missed at startup. */
    if (pbh.live_mask_valid)
        mask &= pbh.live_slot_mask;
    return mask;
}

/* True when at least one selected row needs a refresh-side CPU interval. */
static bool pbh_wanted_cpu_producers(void)
{
    if (!pbh_show_cpu())
        return false;
    for (int i = 0; i < PBH_M_COUNT; i++) {
        const pbh_metric_t *m = &pbh_metrics[i];
        if (m->cpu_producer < 0 && m->cpu_pass < 0)
            continue;
        if (pbh_row_selected(m))
            return true;
    }
    return false;
}

static bool pbh_wanted_lighting(void)
{
    return pbh_section_selected(PBH_SEC_LIGHTING);
}

/* ------------------------------------------------------------------ */
/* Schedule                                                            */
/* ------------------------------------------------------------------ */

/* OWNERSHIP is held for as long as the HUD is on and the metric is selected, so
 * a result harvested during a burst survives until the snapshot that publishes
 * it.  WORK is requested only on the frames of the open burst, so the cost stays
 * bounded.  Conflating the two silently wiped every harvested GPU result at the
 * end of the drain window, which is why the first build published only
 * "unavailable" for slots it had genuinely measured. */
static void pbh_publish_request_(void)
{
    q2px_perf_request_t req = { 0 };
    if (PBH_IsActive()) {
        req.gpu_slot_mask   = pbh_wanted_gpu_mask();
        req.cpu_owned       = pbh_wanted_cpu_producers() || pbh_wanted_lighting();
        req.gpu_issue       = pbh.burst_open && pbh.request_mask != 0;
        req.cpu_sample      = pbh.burst_open && pbh_wanted_cpu_producers();
        req.lighting_sample = pbh.burst_open && pbh_wanted_lighting();
        req.burst_id        = pbh.burst_id;
    }
    Q2PX_PerfTelemetry_SetRequest(&req);
}

static void pbh_cancel_burst_(const char *reason)
{
    (void)reason;
    if (pbh.burst_open || pbh.drain_frames > 0)
        pbh.bursts_cancelled++;
    pbh.burst_open   = false;
    pbh.burst_frame  = 0;
    pbh.drain_frames = 0;
    pbh.request_mask = 0;
    pbh.frame_samples = 0;
    pbh.frame_sum_us  = 0;
    pbh.frame_prev_us = 0;
    CL_AVFX_PerfHudResetPassUs();
    Q2PX_PerfTelemetry_ClearRequest();
}

void PBH_Invalidate(const char *reason)
{
    if (!pbh.initialized)
        return;
    pbh_cancel_burst_(reason);
    pbh.snap[0].valid = false;
    pbh.snap[1].valid = false;
    pbh.last_publish_ms = 0;
    /* Activity history describes a world that no longer exists. */
    memset(pbh.last_active_pub, 0, sizeof(pbh.last_active_pub));
    pbh.live_slot_mask  = 0;
    pbh.live_mask_valid = false;
}

bool PBH_AvfxBurstFrame(uint32_t *out_burst_id)
{
    if (!pbh.initialized || !pbh.burst_open)
        return false;
    if (out_burst_id)
        *out_burst_id = pbh.burst_id;
    return true;
}

void PBH_FrameBegin(void)
{
    if (!pbh.initialized)
        return;

    /* Not visible means not collecting: the master being off, "only in game"
     * outside a live map, and a menu covering a HUD told to step aside all stop
     * the schedule, not just the drawing.  The single cancel below is
     * idempotent and returns immediately once clean. */
    if (!PBH_IsActive()) {
        if (pbh.burst_open || pbh.drain_frames > 0)
            pbh_cancel_burst_("hidden");
        else
            Q2PX_PerfTelemetry_ClearRequest();   /* idempotent once clean */
        return;
    }

    pbh.frame_ticks++;
    pbh.scene_frames++;

    /* Renderer identity: a new generation owns nothing from the old one. */
    const uint32_t gen = Q2PX_PerfTelemetry_Generation();
    if (gen != pbh.generation) {
        pbh.generation = gen;
        pbh_cancel_burst_("renderer generation");
        pbh.snap[0].valid = false;
        pbh.snap[1].valid = false;
    }

    const unsigned now = Sys_Milliseconds();

    if (pbh.burst_open) {
        /* Frame-to-frame wall time, measured only inside the burst. */
        const uint64_t now_us = Sys_Microseconds();
        if (pbh.burst_frame > 0 && pbh.frame_prev_us) {
            pbh.frame_sum_us += now_us - pbh.frame_prev_us;
            pbh.frame_samples++;
        }
        pbh.frame_prev_us = now_us;

        pbh.burst_frame++;
        if (pbh.burst_frame >= PBH_BURST_FRAMES) {
            pbh.burst_open   = false;
            /* A GL_TIME_ELAPSED result cannot land earlier than the ring depth,
             * so keep harvesting (without issuing) for exactly that long. */
            pbh.drain_frames = pbh.request_mask
                             ? Q2PX_PerfTelemetry_GpuRingDepth() : 0;
        }
    } else if (pbh.drain_frames > 0) {
        pbh.drain_frames--;
    } else {
        const unsigned due_ms = (unsigned)(pbh_interval_sec() * 1000.0f);
        if (!pbh.last_publish_ms || now - pbh.last_publish_ms >= due_ms) {
            pbh.burst_id++;
            if (!pbh.burst_id)
                pbh.burst_id = 1;         /* 0 means "no burst" */
            pbh.burst_open    = true;
            pbh.burst_frame   = 0;
            pbh.request_mask  = pbh_wanted_gpu_mask();
            pbh.frame_sum_us  = 0;
            pbh.frame_samples = 0;
            pbh.frame_prev_us = 0;
            pbh.bursts_opened++;
            CL_AVFX_PerfHudResetPassUs();
        }
    }

    pbh_publish_request_();
}

/* ------------------------------------------------------------------ */
/* Publication                                                         */
/* ------------------------------------------------------------------ */

/* Everything gathered once per publication.  Nothing here searches a cvar by
 * name, allocates, hashes or touches the filesystem. */
typedef struct {
    bool                  have_scene;
    q2px_avfx_hud_state_t avfx;
    q2px_perf_lighting_t  light;
    q2px_perf_producer_sample_t prod[Q2PX_PERF_PROD_COUNT];
    uint64_t              pass_us[64];
    uint32_t              pass_calls[64];
    int                   pass_count;
    bool                  have_passes;
    uint32_t              frame_serial;
} pbh_gather_t;

static void pbh_gather_(pbh_gather_t *g)
{
    memset(g, 0, sizeof(*g));
    g->frame_serial = Q2PX_PerfTelemetry_FrameSerial();
    g->have_scene   = (cls.state == ca_active);

    CL_AVFX_GetPerfHudState(&g->avfx);
    Q2PX_PerfTelemetry_GetLighting(&g->light);
    for (int i = 0; i < Q2PX_PERF_PROD_COUNT; i++)
        Q2PX_PerfTelemetry_GetProducer(i, &g->prod[i]);

    g->pass_count = CL_AVFX_PerfHudPassCount();
    if (g->pass_count > (int)q_countof(g->pass_us))
        g->pass_count = (int)q_countof(g->pass_us);
    /* Consumed exactly once, and only for THIS burst id: a foreign or late
     * sample set is rejected instead of being folded into the average. */
    g->have_passes = CL_AVFX_PerfHudTakePassUs(pbh.burst_id, g->pass_us,
                                               g->pass_calls, g->pass_count);
}

static void pbh_row_set_status_(pbh_row_t *r, pbh_status_t st)
{
    r->status = (uint8_t)st;
}

/* Resolve one AVFX family row from its typed state.  Returns false when the row
 * must be omitted: a family the user has switched OFF is not drawn as a grey
 * catalogue entry, while a family the user REQUESTED but a parent blocks is
 * kept with its exact reason. */
static bool pbh_family_row_(pbh_row_t *r, const q2px_avfx_hud_family_t *f)
{
    if (!f->requested)
        return false;
    r->value    = f->value;
    r->capacity = f->capacity;
    pbh_row_set_status_(r, f->effective ? PBH_ST_OK : PBH_ST_BLOCKED);
    return true;
}

static void pbh_apply_gpu_(pbh_row_t *r, const pbh_metric_t *m,
                           const pbh_gather_t *g)
{
    r->gpu_status = PBH_ST_UNAVAILABLE;
    r->gpu_ms = 0.0f;
    r->gpu_draws = 0;
    r->gpu_samples = 0;
    r->gpu_age_frames = 0;

    if (!pbh_show_gpu()) {
        r->gpu_status = PBH_ST_UNAVAILABLE;
        return;
    }
    if (m->gpu_slot < 0) {
        r->gpu_status = m->gpu_shared;   /* shared with world / material / not isolated */
        return;
    }

    q2px_perf_gpu_sample_t s;
    if (!Q2PX_PerfTelemetry_TakeGpu(m->gpu_slot, &s)) {
        r->gpu_status = PBH_ST_UNAVAILABLE;
        return;
    }
    switch (s.state) {
    case Q2PX_PERF_GPU_UNSUPPORTED:
        r->gpu_status = PBH_ST_UNSUPPORTED;
        break;
    case Q2PX_PERF_GPU_NOT_COLLECTED:
        r->gpu_status = PBH_ST_UNAVAILABLE;
        break;
    case Q2PX_PERF_GPU_WARMING:
        r->gpu_status = PBH_ST_WARMING;
        break;
    case Q2PX_PERF_GPU_READY: {
        /* Average over the results actually harvested since the previous
         * publication; a zero sample count can never reach the formatter. */
        const uint32_t n = s.samples ? s.samples : 0;
        if (!n) {
            r->gpu_status = PBH_ST_WARMING;
            break;
        }
        r->gpu_ms         = (float)((double)s.sum_ns / (double)n / 1.0e6);
        /* PO 2026-07-30: a profiler must report what actually RAN.  Zero draw
         * batches inside the scope AND a time under the 0.01 ms we can print
         * means the pass had nothing to do - report that, do not print a zero
         * that looks like a free feature. */
        r->gpu_status     = (s.draws == 0 && r->gpu_ms < 0.005f)
                          ? PBH_ST_IDLE : PBH_ST_OK;
        r->gpu_draws      = s.draws;
        r->gpu_samples    = n;
        r->gpu_age_frames = (g->frame_serial >= s.ready_frame)
                          ? (g->frame_serial - s.ready_frame) : 0;
        break;
    }
    default:
        r->gpu_status = PBH_ST_UNAVAILABLE;
        break;
    }
}

static void pbh_apply_cpu_(pbh_row_t *r, const pbh_metric_t *m,
                           const pbh_gather_t *g, int burst_frames)
{
    r->have_cpu = false;
    r->cpu_ms = 0.0f;
    r->cpu_samples = 0;

    if (!pbh_show_cpu() || burst_frames <= 0)
        return;

    if (m->cpu_producer >= 0 && m->cpu_producer < Q2PX_PERF_PROD_COUNT) {
        const q2px_perf_producer_sample_t *p = &g->prod[m->cpu_producer];
        if (p->valid) {
            r->have_cpu    = true;
            r->cpu_ms      = (float)((double)p->us / 1000.0);
            r->cpu_samples = 1;           /* last-frame interval, not an average */
        }
        return;
    }
    if (m->cpu_pass >= 0 && g->have_passes && m->cpu_pass < g->pass_count) {
        const uint64_t us = g->pass_us[m->cpu_pass];
        if (g->pass_calls[m->cpu_pass]) {
            r->have_cpu    = true;
            r->cpu_ms      = (float)((double)us / (double)burst_frames / 1000.0);
            r->cpu_samples = (uint32_t)burst_frames;
        }
    }
}

/* Fill the value/capacity/status of one row.  Returns false when the row must
 * not be shown at all this publication. */
static bool pbh_resolve_row_(pbh_row_t *r, const pbh_metric_t *m,
                             const pbh_gather_t *g)
{
    const q2px_avfx_hud_state_t *a = &g->avfx;
    const q2px_perf_lighting_t  *L = &g->light;

    r->id      = m->id;
    r->section = m->section;
    r->group   = m->group;
    r->cls     = m->cls;
    r->set_min = m->set_min;
    r->set_max = m->set_max;
    r->value    = 0;
    r->capacity = 0;
    r->fvalue   = 0.0f;
    pbh_row_set_status_(r, PBH_ST_OK);

    switch (m->id) {
    /* ---- General ---- */
    case PBH_M_FRAME:
        return true;                 /* filled from the burst below */
    case PBH_M_ENTITIES:
        if (!g->have_scene) { pbh_row_set_status_(r, PBH_ST_NO_MAP); return true; }
        r->value = cl.refdef.num_entities;
        r->capacity = MAX_ENTITIES;
        return true;
    case PBH_M_PARTICLES:
        if (!g->have_scene) { pbh_row_set_status_(r, PBH_ST_NO_MAP); return true; }
        r->value = cl.refdef.num_particles;
        r->capacity = MAX_PARTICLES;
        return true;
    case PBH_M_AVFX_OVERLAY_QUEUE:
        if (!g->have_scene) { pbh_row_set_status_(r, PBH_ST_NO_MAP); return true; }
        r->value = r_num_avfx_overlays;
        r->capacity = V_AvfxOverlayCapacity();
        return true;
    case PBH_M_JOB_WORKERS:
        r->value = a->jobs_workers;
        /* `cl_avfx_cpu_workers -1` means "auto": there is no configured
         * ceiling, so this row is a COUNT, not an occupancy.  A negative
         * capacity would be a nonsense denominator and a negative bar. */
        r->capacity = (a->jobs_workers_configured > 0)
                    ? a->jobs_workers_configured : 0;
        if (a->jobs_workers <= 0) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_JOB_WALL:
        r->fvalue = (float)((double)a->jobs_last_wall_us / 1000.0);
        if (!a->jobs_workers) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_AVFX_CPU_TOTAL:
        if (a->gate != Q2PX_AVFX_HUD_ENABLED) { pbh_row_set_status_(r, PBH_ST_OFF); return true; }
        return true;
    case PBH_M_GPU_WORLD:
    case PBH_M_GPU_MATERIAL:
        return true;
    case PBH_M_CPU_MATERIAL:
        r->value = g->prod[Q2PX_PERF_PROD_MATERIAL].count;
        if (!g->prod[Q2PX_PERF_PROD_MATERIAL].valid) pbh_row_set_status_(r, PBH_ST_UNAVAILABLE);
        return true;
    case PBH_M_CPU_PARTICLES:
        r->value = g->prod[Q2PX_PERF_PROD_PARTICLES].draws;
        if (!g->prod[Q2PX_PERF_PROD_PARTICLES].valid) pbh_row_set_status_(r, PBH_ST_UNAVAILABLE);
        return true;
    case PBH_M_CPU_BEAMS:
        r->value = g->prod[Q2PX_PERF_PROD_BEAMS].count;
        if (!g->prod[Q2PX_PERF_PROD_BEAMS].valid) pbh_row_set_status_(r, PBH_ST_UNAVAILABLE);
        return true;

    /* ---- Dynamic Lighting ---- */
    case PBH_M_LIGHT_MODE:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->gl_dynamic_mode;
        if (!L->gl_dynamic_mode) pbh_row_set_status_(r, PBH_ST_OFF);
        /* Dynamic lighting DOES own one isolated CPU interval - marking which
         * surfaces each dlight touches - even though its shading is inside the
         * world/material shaders and stays shared. */
        /* A measured zero IS a measurement: dlight marking really can cost
         * under a microsecond, and hiding that behind "none" would be the same
         * dishonesty as printing a zero for something never measured. */
        r->have_cpu    = true;
        r->cpu_ms      = (float)((double)L->marklights_us / 1000.0);
        r->cpu_samples = 1;
        return true;
    case PBH_M_LIGHT_DLIGHTS:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->dlights_effective;
        r->capacity = L->dlights_capacity;
        if (L->gl_dynamic_mode != 1) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_LIGHT_SHADER_LOCALS:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->shader_locals; r->capacity = L->shader_locals_capacity;
        return true;
    case PBH_M_LIGHT_LIGHTNING:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->lightning_locals; r->capacity = L->lightning_locals_capacity;
        return true;
    case PBH_M_LIGHT_EMISSIVE_MAP:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->emissive_map; r->capacity = L->emissive_map_capacity;
        return true;
    case PBH_M_LIGHT_EMISSIVE_SPAWN:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->emissive_spawn; r->capacity = L->emissive_spawn_capacity;
        return true;
    case PBH_M_LIGHT_FLASHLIGHT:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->flashlight_active ? 1 : 0;
        if (!L->flashlight_active) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_LIGHT_SHADOW_CASTERS:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->value = L->shadow_casters; r->capacity = L->shadow_casters_capacity;
        if (!L->flashlight_shadow_active) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_LIGHT_GPU_SHADOW:
        if (L->valid && !L->flashlight_shadow_active) pbh_row_set_status_(r, PBH_ST_OFF);
        return true;
    case PBH_M_LIGHT_SET_RADIUS:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->fvalue = L->radius;   return true;
    case PBH_M_LIGHT_SET_SOFTNESS:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->fvalue = L->softness; return true;
    case PBH_M_LIGHT_SET_ALPHA:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->fvalue = L->alpha;    return true;
    case PBH_M_LIGHT_SET_DARK_BOOST:
        if (!L->valid) { pbh_row_set_status_(r, PBH_ST_UNAVAILABLE); return true; }
        r->fvalue = L->dark_boost; return true;

    /* ---- AVFX ---- */
    case PBH_M_AVFX_STATE:
        switch (a->gate) {
        case Q2PX_AVFX_HUD_GLOBAL_DISABLED: pbh_row_set_status_(r, PBH_ST_AVFX_GLOBAL_OFF); break;
        case Q2PX_AVFX_HUD_MASTER_OFF:      pbh_row_set_status_(r, PBH_ST_AVFX_MASTER_OFF); break;
        case Q2PX_AVFX_HUD_POLICY_BLOCKED:  pbh_row_set_status_(r, PBH_ST_AVFX_POLICY);     break;
        default:                            pbh_row_set_status_(r, PBH_ST_OK);              break;
        }
        r->value = a->preset;
        return true;

    case PBH_M_AVFX_RAIN:             return pbh_family_row_(r, &a->rain);
    case PBH_M_AVFX_RAIN_DROPS:       return pbh_family_row_(r, &a->rain_drops);
    case PBH_M_AVFX_RAIN_IMPACTS:     return pbh_family_row_(r, &a->rain_impacts);
    case PBH_M_AVFX_SNOW:             return pbh_family_row_(r, &a->snow);
    case PBH_M_AVFX_SNOW_FIELD:       return pbh_family_row_(r, &a->snow_field);
    case PBH_M_AVFX_ASH:              return pbh_family_row_(r, &a->ash);
    case PBH_M_AVFX_LAVA_STEAM:       return pbh_family_row_(r, &a->lava_steam);
    case PBH_M_AVFX_CONTACTS:         return pbh_family_row_(r, &a->contacts);
    case PBH_M_AVFX_LIGHTNING:        return pbh_family_row_(r, &a->lightning);

    case PBH_M_AVFX_PUDDLES:          return pbh_family_row_(r, &a->puddles);
    case PBH_M_AVFX_PUDDLE_RINGS:     return pbh_family_row_(r, &a->puddle_rings);
    case PBH_M_AVFX_RUNOFF:           return pbh_family_row_(r, &a->runoff);
    case PBH_M_AVFX_FOAM:             return pbh_family_row_(r, &a->foam);
    case PBH_M_AVFX_RIPPLES:          return pbh_family_row_(r, &a->ripples);
    case PBH_M_AVFX_SPLASHES:         return pbh_family_row_(r, &a->splashes);
    case PBH_M_AVFX_FLOW:             return pbh_family_row_(r, &a->flow);
    case PBH_M_AVFX_WATER:            return pbh_family_row_(r, &a->water);

    case PBH_M_AVFX_MIRROR:           return pbh_family_row_(r, &a->mirror);
    case PBH_M_AVFX_GPU_MIRROR_SSR:
    case PBH_M_AVFX_GPU_MIRROR_PLANAR:
    case PBH_M_AVFX_GPU_MIRROR_COMPOSITE:
        return a->mirror.requested;
    case PBH_M_AVFX_GPU_REFLECT_CAPTURE:
        return pbh_family_row_(r, &a->reflections);
    case PBH_M_AVFX_GPU_PUDDLE_REFLECT:
        return pbh_family_row_(r, &a->puddle_reflections);
    case PBH_M_AVFX_GPU_WATER_REFLECT:
        return pbh_family_row_(r, &a->water_reflections);

    case PBH_M_AVFX_METEORS:          return pbh_family_row_(r, &a->meteors);
    case PBH_M_AVFX_METEOR_TRAINS:    return pbh_family_row_(r, &a->meteor_trains);
    case PBH_M_AVFX_METEOR_PARTICLES: return pbh_family_row_(r, &a->meteor_particles);
    case PBH_M_AVFX_METEOR_IMPACTS:   return pbh_family_row_(r, &a->meteor_impacts);
    case PBH_M_AVFX_COMETS:           return pbh_family_row_(r, &a->comets);
    case PBH_M_AVFX_SHIPS:            return pbh_family_row_(r, &a->ships);
    case PBH_M_AVFX_STARS:            return pbh_family_row_(r, &a->stars);
    case PBH_M_AVFX_GODRAYS:          return pbh_family_row_(r, &a->godrays);

    case PBH_M_AVFX_VOLFOG:           return pbh_family_row_(r, &a->volfog);
    case PBH_M_AVFX_VOLCLOUDS:        return pbh_family_row_(r, &a->volclouds);
    case PBH_M_AVFX_GPU_VOLCLOUDS:    return a->volclouds.requested;

    case PBH_M_AVFX_BLACKHOLE:        return pbh_family_row_(r, &a->blackhole);
    case PBH_M_AVFX_BH_CONSUMPTION:   return pbh_family_row_(r, &a->blackhole_consumption);
    case PBH_M_AVFX_GPU_BH_STAGE:
    case PBH_M_AVFX_GPU_BH_FIELD:
    case PBH_M_AVFX_GPU_BH_COMPOSITE:
        return a->blackhole.requested;

    case PBH_M_AVFX_SURFACE_MATERIALS: return pbh_family_row_(r, &a->surface_materials);
    case PBH_M_AVFX_SURFACE_DRAWING:   return pbh_family_row_(r, &a->surface_drawing);
    case PBH_M_AVFX_GRASS:             return pbh_family_row_(r, &a->grass);

    case PBH_M_CONTACT_RECORDS:       return pbh_family_row_(r, &a->player_contact);
    /* The three Contact GPU intervals are present while the layer is asked
     * for; whether they did any work this frame is the GPU sample's answer
     * (an interval with no draws formats as idle, never as a measured 0). */
    case PBH_M_CONTACT_GPU_SURFACE:
    case PBH_M_CONTACT_GPU_REFLECT:
    case PBH_M_CONTACT_GPU_WOUNDS:
        return a->player_contact.requested;

    case PBH_M_AVFX_GPU_FOLIAGE:
    case PBH_M_AVFX_GPU_OVERLAYS:
    case PBH_M_AVFX_GPU_POSTPROCESS:
        return true;
    case PBH_M_AVFX_AUDIO_LOOPS:       return pbh_family_row_(r, &a->audio_loops);
    case PBH_M_AVFX_UPLOADS:
        r->value = (int)(a->upload_bytes_last / 1024u);
        return true;

    default:
        return false;
    }
}

static void pbh_publish_(void)
{
    pbh_gather_t g;
    pbh_gather_(&g);

    /* Publication serial starts at 1, so a zero in `last_active_pub[]` means
     * "never active" and cannot be mistaken for "active at publication 0". */
    pbh.pub_serial++;
    if (!pbh.pub_serial)
        pbh.pub_serial = 1;

    pbh_snapshot_t *s = &pbh.snap[pbh.snap_cur ^ 1];
    memset(s, 0, sizeof(*s));
    s->generation   = pbh.generation;
    s->publish_ms   = Sys_Milliseconds();
    s->frame_serial = g.frame_serial;
    s->burst_id     = pbh.burst_id;
    s->burst_frames = pbh.frame_samples ? (int)pbh.frame_samples + 1 : PBH_BURST_FRAMES;

    if (pbh.frame_samples) {
        s->have_frame = true;
        s->frame_ms   = (float)((double)pbh.frame_sum_us /
                                (double)pbh.frame_samples / 1000.0);
        s->fps        = (s->frame_ms > 0.0001f) ? (int)(1000.0f / s->frame_ms + 0.5f) : 0;
    }

    const bool avfx_off = (g.avfx.gate != Q2PX_AVFX_HUD_ENABLED);
    uint32_t live_mask = 0;

    for (int i = 0; i < PBH_M_COUNT; i++) {
        const pbh_metric_t *m = &pbh_metrics[i];
        if (!pbh_row_selected(m))
            continue;
        /* With AVFX effectively off the section collapses to one truthful
         * status row: no feature rows, and no invented zeros. */
        if (m->section == PBH_SEC_AVFX && avfx_off && m->id != PBH_M_AVFX_STATE)
            continue;

        pbh_row_t row;
        memset(&row, 0, sizeof(row));
        if (!pbh_resolve_row_(&row, m, &g))
            continue;

        /* Worth measuring next interval?  Only if the thing exists: a row whose
         * family is off or blocked by a parent contributes no slot, and its
         * query is never issued.  Computed BEFORE the active-only filter so a
         * row that is merely warming up can still be measured. */
        if (m->gpu_slot >= 0 && row.status != PBH_ST_OFF &&
            row.status != PBH_ST_BLOCKED && row.status != PBH_ST_NO_MAP)
            live_mask |= 1u << (unsigned)m->gpu_slot;

        pbh_apply_cpu_(&row, m, &g, PBH_BURST_FRAMES);
        pbh_apply_gpu_(&row, m, &g);

        if (row.id == PBH_M_FRAME) {
            if (!s->have_frame) {
                pbh_row_set_status_(&row, PBH_ST_WARMING);
            } else {
                row.fvalue = s->frame_ms;
                row.value  = s->fps;
            }
        }
        if (row.id == PBH_M_AVFX_CPU_TOTAL && row.have_cpu)
            row.fvalue = row.cpu_ms;
        if (row.id == PBH_M_JOB_WALL && row.status == PBH_ST_OK && row.fvalue <= 0.0f)
            pbh_row_set_status_(&row, PBH_ST_WARMING);

        /* A TIME row must show ITS OWN measurement, not a leftover zero.  The
         * first build printed "Мир GPU 0.00 ms" in the value column while the
         * cost column next to it read G 5.38 for the same row, because only a
         * few rows ever had `fvalue` filled.  A row with no measurement at all
         * now says so instead of printing a plausible 0.00. */
        if (row.cls == PBH_CLASS_TIME && row.id != PBH_M_FRAME &&
            row.status == PBH_ST_OK && row.gpu_status == PBH_ST_IDLE &&
            !row.have_cpu && row.fvalue <= 0.0f)
            pbh_row_set_status_(&row, PBH_ST_IDLE);

        if (row.cls == PBH_CLASS_TIME && row.id != PBH_M_FRAME &&
            row.status == PBH_ST_OK && row.fvalue <= 0.0f) {
            if (row.gpu_status == PBH_ST_OK)
                row.fvalue = row.gpu_ms;
            else if (row.have_cpu)
                row.fvalue = row.cpu_ms;
            else
                pbh_row_set_status_(&row,
                    row.gpu_status == PBH_ST_OK ? PBH_ST_OK
                                                : (uint8_t)row.gpu_status);
        }

        /* Activity bookkeeping runs even when the filter is off, so switching
         * it on shows a settled column instead of an empty one. */
        if (row.id < PBH_M_COUNT && pbh_row_is_active_(&row))
            pbh.last_active_pub[row.id] = pbh.pub_serial;

        if (pbh_active_only() && row.id < PBH_M_COUNT) {
            const uint32_t seen = pbh.last_active_pub[row.id];
            if (!seen || pbh.pub_serial - seen > PBH_ACTIVE_HOLD_PUBS)
                continue;                 /* nothing to say - do not draw it */
        }

        if (s->row_count < PBH_MAX_ROWS)
            s->rows[s->row_count++] = row;
    }

    /* Section aggregates.  The PO asked why the master rows said "CPU none":
     * a general row must state the general cost.  Rules that keep it honest:
     *   - GPU sums each measured slot ONCE, so a slot shown by two rows is not
     *     counted twice;
     *   - General/Frame never receives that partial sum: the renderer has no
     *     non-nesting full-frame GPU query, so World + Material is not allowed
     *     to masquerade as the whole frame.  Those owned intervals remain on
     *     their explicitly named rows and Frame keeps `not isolated` for GPU;
     *   - the AVFX master takes its CPU from the AVFX frame-total pass, which
     *     already aggregates its children - summing them would double count;
     *   - the other sections sum their own disjoint measured intervals;
     *   - a sum is only shown when something under it was actually measured,
     *     and the rest of the section stays labelled shared. */
    for (int sec = 0; sec < PBH_SEC_COUNT; sec++) {
        const int master_id = (sec == PBH_SEC_GENERAL)  ? PBH_M_FRAME
                            : (sec == PBH_SEC_LIGHTING) ? PBH_M_LIGHT_MODE
                                                        : PBH_M_AVFX_STATE;
        pbh_row_t *master = NULL;
        uint32_t counted = 0;
        float gpu_sum = 0.0f, cpu_sum = 0.0f;
        bool have_gpu = false, have_cpu = false;

        for (int i = 0; i < s->row_count; i++) {
            pbh_row_t *rr = &s->rows[i];
            if (rr->section != sec)
                continue;
            if (rr->id == master_id) { master = rr; continue; }

            const pbh_metric_t *mm = &pbh_metrics[rr->id];
            if (rr->gpu_status == PBH_ST_OK && mm->gpu_slot >= 0 &&
                !(counted & (1u << (unsigned)mm->gpu_slot))) {
                counted |= 1u << (unsigned)mm->gpu_slot;
                gpu_sum += rr->gpu_ms;
                have_gpu = true;
            }
            if (rr->have_cpu && sec != PBH_SEC_AVFX) {
                cpu_sum += rr->cpu_ms;
                have_cpu = true;
            }
        }
        if (!master)
            continue;
        if (have_gpu && sec != PBH_SEC_GENERAL) {
            master->gpu_status = PBH_ST_OK;
            master->gpu_ms     = gpu_sum;
            master->gpu_samples = 1;
            master->is_sum      = true;
        }
        if (sec == PBH_SEC_AVFX) {
            /* the AVFX frame-total pass is the authoritative CPU aggregate */
            for (int i = 0; i < s->row_count; i++) {
                if (s->rows[i].id == PBH_M_AVFX_CPU_TOTAL && s->rows[i].have_cpu) {
                    master->have_cpu = true;
                    master->cpu_ms   = s->rows[i].cpu_ms;
                    master->is_sum   = true;
                }
            }
        } else if (have_cpu && !master->have_cpu) {
            master->have_cpu = true;
            master->cpu_ms   = cpu_sum;
            master->is_sum   = true;
        }
    }

    pbh.live_slot_mask  = live_mask;
    pbh.live_mask_valid = true;

    s->valid = true;
    pbh.snap_cur ^= 1;
    pbh.publications++;
    pbh.last_publish_ms = s->publish_ms;
    /* One burst produces exactly one snapshot.  Re-drawing the cache cannot
     * republish it, and a second publication cannot re-consume the samples the
     * first one already took. */
    pbh.published_burst = pbh.burst_id;
}

static const pbh_snapshot_t *pbh_current_(void)
{
    const pbh_snapshot_t *s = &pbh.snap[pbh.snap_cur];
    return s->valid ? s : NULL;
}

/* ------------------------------------------------------------------ */
/* Presentation                                                        */
/* ------------------------------------------------------------------ */

#define PBH_CELLS       12          /* fixed segmented cells, stable comparison */
#define PBH_PAD          3
#define PBH_CELL_W       5
#define PBH_CELL_GAP     1
/* Column widths are MEASURED from the content each publication (see PBH_Draw);
 * this is only the ceiling used for whole-line rows such as the title. */
#define PBH_LINE_CHARS  96

/* Count UTF-8 codepoints, which is what one glyph cell costs on the smooth-font
 * path.  strlen() would over-measure every Cyrillic label by a factor of two
 * and make the widget twice as wide as its text. */
static int pbh_utf8_chars_(const char *s)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80)
            n++;
    return n;
}

/* Local copy of the screen.c-static colour helper, same shape as the accepted
 * OpenTDM team HUD keeps: scale an RGBA colour's alpha and clamp. */
static inline uint32_t pbh_scale_alpha_(uint32_t color, float scale)
{
    color_t c = { .u32 = color };
    float a = (float)c.u8[3] * scale;
    if (a < 0.0f)   a = 0.0f;
    if (a > 255.0f) a = 255.0f;
    c.u8[3] = (byte)(a + 0.5f);
    return c.u32;
}

/* Column budgets are CHARACTER counts, but the smooth-font path takes a BYTE
 * length.  Passing the character count directly would cut a Cyrillic codepoint
 * in half — which is what hung the game the first time this HUD drew a row.
 * Return the byte length of at most `max_chars` whole codepoints. */
static size_t pbh_utf8_bytes_for_chars_(const char *s, int max_chars)
{
    if (!s || max_chars <= 0)
        return 0;
    const unsigned char *p = (const unsigned char *)s;
    size_t bytes = 0;
    int chars = 0;
    while (p[bytes] && chars < max_chars) {
        const unsigned char c = p[bytes];
        size_t step = 1;
        if      ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        /* A truncated tail is never split: stop before it. */
        for (size_t k = 1; k < step; k++) {
            if (!p[bytes + k])
                return bytes;
        }
        bytes += step;
        chars++;
    }
    return bytes;
}

/* `max_chars` is a column budget in CHARACTERS; both draw paths receive a
 * length in the units they actually expect. */
static void pbh_format_value_(const pbh_row_t *r, char *buf, size_t size);
static void pbh_format_cost_(const pbh_row_t *r, char *buf, size_t size);
static const char *pbh_section_title_(int section);

static int pbh_draw_text_(int x, int y, int flags, int max_chars,
                          const char *s, qhandle_t font_pic)
{
    if (!s || !*s || max_chars <= 0)
        return x;
    if (IFaceFont_HudEnabled())
        return IFaceFont_DrawHudString(x, y, flags,
                                    pbh_utf8_bytes_for_chars_(s, max_chars),
                                    s, font_pic);
    return R_DrawString(x, y, flags, (size_t)max_chars, s, font_pic);
}

static const char *pbh_status_text_(int status)
{
    const bool ru = pbh_ru();
    switch (status) {
    case PBH_ST_OK:              return "";
    case PBH_ST_OFF:             return ru ? "выкл"           : "off";
    case PBH_ST_BLOCKED:         return ru ? "заблок."        : "blocked";
    case PBH_ST_WARMING:         return ru ? "прогрев"        : "warming";
    case PBH_ST_UNSUPPORTED:     return ru ? "нет поддержки"  : "unsupported";
    case PBH_ST_SHARED_WORLD:    return ru ? "общий с миром"  : "shared: world";
    case PBH_ST_SHARED_MATERIAL: return ru ? "общий с матер." : "shared: material";
    case PBH_ST_NOT_ISOLATED:    return ru ? "не изолирован"  : "not isolated";
    case PBH_ST_NO_MAP:          return ru ? "нет карты"      : "no map";
    case PBH_ST_UNAVAILABLE:     return ru ? "нет данных"     : "unavailable";
    case PBH_ST_AVFX_GLOBAL_OFF: return ru ? "выкл глобально" : "globally off";
    case PBH_ST_AVFX_MASTER_OFF: return ru ? "мастер выкл"    : "master off";
    case PBH_ST_AVFX_POLICY:     return ru ? "запрещено политикой" : "policy blocked";
    case PBH_ST_IDLE:            return ru ? "не работает"     : "idle";
    default:                     return "?";
    }
}

/* Section accents: General cyan, Dynamic Lighting amber, AVFX violet.  Load
 * warnings use their own green/amber/red so they never read as a section. */
static uint32_t pbh_section_color_(int section)
{
    switch (section) {
    case PBH_SEC_GENERAL:  return MakeColor(110, 220, 235, 255);
    case PBH_SEC_LIGHTING: return MakeColor(240, 185,  85, 255);
    case PBH_SEC_AVFX:     return MakeColor(190, 150, 245, 255);
    default:               return MakeColor(200, 200, 220, 255);
    }
}

static const char *pbh_section_title_(int section)
{
    const bool ru = pbh_ru();
    switch (section) {
    case PBH_SEC_GENERAL:  return ru ? "ОБЩЕЕ"       : "GENERAL";
    case PBH_SEC_LIGHTING: return ru ? "ДИНАМ. СВЕТ" : "DYNAMIC LIGHTING";
    case PBH_SEC_AVFX:     return "AVFX";
    default:               return "?";
    }
}

/* Fill level in cells.  Zero fills none; any positive value fills at least one;
 * at or above capacity fills all and the row is coloured as an overflow. */
static int pbh_fill_cells_(int value, int capacity)
{
    if (value <= 0)
        return 0;
    if (capacity <= 0)
        return 1;
    if (value >= capacity)
        return PBH_CELLS;
    int cells = (int)(((int64_t)value * PBH_CELLS + capacity - 1) / capacity);
    if (cells < 1) cells = 1;
    if (cells > PBH_CELLS) cells = PBH_CELLS;
    return cells;
}

static uint32_t pbh_load_color_(int value, int capacity);

/* Per-category colouring.  The first build drew almost every value in white and
 * the PO could not tell the three sections apart at a glance.  Labels carry a
 * dimmed section accent, values are coloured by what they MEAN, and the cost
 * column has its own subdued tone so it never competes with the data. */
static uint32_t pbh_dim_(uint32_t c, float f)
{
    color_t v = { .u32 = c };
    for (int i = 0; i < 3; i++)
        v.u8[i] = (byte)Q_clipf((float)v.u8[i] * f, 0.0f, 255.0f);
    return v.u32;
}

static uint32_t pbh_label_color_(int section)
{
    return pbh_dim_(pbh_section_color_(section), 0.72f);
}

static uint32_t pbh_value_color_(const pbh_row_t *r)
{
    if (r->status != PBH_ST_OK)
        return MakeColor(150, 152, 165, 255);          /* a reason, not a number */
    switch (r->cls) {
    case PBH_CLASS_OCCUPANCY:
        return pbh_load_color_(r->value, r->capacity); /* green -> amber -> red */
    case PBH_CLASS_COUNT:
        return MakeColor(225, 228, 240, 255);
    case PBH_CLASS_TIME:
        return MakeColor(150, 215, 255, 255);          /* measured duration */
    case PBH_CLASS_SETTING:
        return MakeColor(165, 172, 205, 255);          /* a knob, not a load */
    case PBH_CLASS_STATUS:
    default:
        return MakeColor(120, 210, 140, 255);          /* effective right now */
    }
}

static uint32_t pbh_cost_color_(const pbh_row_t *r)
{
    const bool measured = r->have_cpu || r->gpu_status == PBH_ST_OK;
    return measured ? MakeColor(150, 190, 225, 255)
                    : MakeColor(120, 124, 138, 255);
}

static uint32_t pbh_load_color_(int value, int capacity)
{
    if (capacity <= 0)
        return MakeColor(150, 190, 210, 255);
    const float f = (float)value / (float)capacity;
    if (f >= 1.0f)  return MakeColor(230,  70,  60, 255);
    if (f >= 0.75f) return MakeColor(235, 175,  60, 255);
    return MakeColor(90, 205, 120, 255);
}

static void pbh_format_value_(const pbh_row_t *r, char *buf, size_t size)
{
    const bool ru = pbh_ru();

    /* A non-OK status is the value.  Nothing below may replace it with a
     * plausible-looking number. */
    if (r->status != PBH_ST_OK) {
        Q_strlcpy(buf, pbh_status_text_(r->status), size);
        return;
    }

    switch (r->cls) {
    case PBH_CLASS_OCCUPANCY:
        if (r->capacity > 0)
            Q_snprintf(buf, size, "%d/%d", r->value, r->capacity);
        else
            Q_snprintf(buf, size, "%d", r->value);
        break;
    case PBH_CLASS_COUNT:
        Q_snprintf(buf, size, "%d", r->value);
        break;
    case PBH_CLASS_SETTING:
        /* "SET"/"УСТ" meant nothing to the reader.  Showing the value next to
         * its own supported range says "this is a setting, not a budget"
         * without any jargon at all. */
        if (r->set_max > r->set_min)
            Q_snprintf(buf, size, "%.2f  (%.2g..%.2g)", r->fvalue,
                       r->set_min, r->set_max);
        else
            Q_snprintf(buf, size, "%.2f", r->fvalue);
        break;
    case PBH_CLASS_TIME:
        Q_snprintf(buf, size, "%.2f ms", r->fvalue);
        break;
    case PBH_CLASS_STATUS:
    default:
        Q_strlcpy(buf, ru ? "вкл" : "on", size);
        break;
    }
}

static void pbh_format_cost_(const pbh_row_t *r, char *buf, size_t size)
{
    char cpu[24] = "";
    char gpu[32] = "";

    /* Spelled out rather than "C"/"G": the PO could not tell what the column
     * was.  Milliseconds are stated once per value for the same reason. */
    const char *cpu_tag = pbh_ru() ? "ЦП" : "CPU";
    const char *gpu_tag = pbh_ru() ? "ГП" : "GPU";

    if (pbh_show_cpu()) {
        if (r->have_cpu)
            Q_snprintf(cpu, sizeof(cpu), "%s %.2f %s", cpu_tag, r->cpu_ms,
                       pbh_ru() ? "мс" : "ms");
        else
            Q_snprintf(cpu, sizeof(cpu), "%s %s", cpu_tag, pbh_ru() ? "нет" : "n/a");
    }
    if (pbh_show_gpu()) {
        if (r->gpu_status == PBH_ST_OK)
            Q_snprintf(gpu, sizeof(gpu), "%s %.2f %s", gpu_tag, r->gpu_ms,
                       pbh_ru() ? "мс" : "ms");
        else
            Q_snprintf(gpu, sizeof(gpu), "%s %s", gpu_tag,
                       pbh_status_text_(r->gpu_status));
    }
    const char *sum = r->is_sum ? (pbh_ru() ? "сумма: " : "total: ") : "";
    if (cpu[0] && gpu[0])
        Q_snprintf(buf, size, "%s%s  %s", sum, cpu, gpu);
    else
        Q_snprintf(buf, size, "%s%s", sum, cpu[0] ? cpu : gpu);
}

static void pbh_draw_gear_(int x, int y, int w, int h, uint32_t bg, uint32_t fg)
{
    int size = min(w, h) - 4;
    if (size < 7) size = min(w, h) - 2;
    if (size < 5) return;
    const int gx = x + (w - size) / 2;
    const int gy = y + (h - size) / 2;
    const int tooth = max(1, size / 5);
    const int core = max(2, size / 3);
    const int cx = gx + (size - core) / 2;
    const int cy = gy + (size - core) / 2;
    R_DrawFill32(x, y, w, h, bg);
    R_DrawFill32(cx, gy, core, tooth, fg);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, fg);
    R_DrawFill32(gx, cy, tooth, core, fg);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, fg);
    R_DrawFill32(cx, cy, core, core, fg);
}

/* The one visibility policy, used by the draw path, the input path AND the
 * per-frame tick — so a widget that is not on screen also stops collecting.
 * Keeping these in one place is what prevents the classic split where the HUD
 * is invisible but still paying for samples. */
bool PBH_IsActive(void)
{
    if (!pbh.initialized || !pbh_master_on())
        return false;

    /* "Only in game": a loaded, playing map. Not the main menu, not a loading
     * screen, not a disconnected console. */
    if (cl_perf_hud_ingame_only && cl_perf_hud_ingame_only->integer &&
        cls.state != ca_active)
        return false;

    /* "Show in menu": this widget draws after UI_Draw, so it sits ON TOP of an
     * open menu. When the option is off it steps aside for the menu even on a
     * loaded map, and comes back when the menu closes. */
    if (cl_perf_hud_show_in_menu && !cl_perf_hud_show_in_menu->integer &&
        (cls.key_dest & KEY_MENU) && !AH_Picking())
        return false;

    return true;
}

float PBH_GetScale(void)
{
    float s = cl_perf_hud_scale ? cl_perf_hud_scale->value : 1.0f;
    s = Q_clipf(s, PBH_SCALE_MIN, PBH_SCALE_MAX);
    return 1.0f / s;
}

bool PBH_IsHudWorkspaceFull(void)
{
    if (!cl_perf_hud_pillarbox_workspace || !cl_perf_hud_pillarbox_workspace->integer)
        return false;
    return scr_present.active;
}

bool PBH_GetHudPosition(int *x, int *y)
{
    if (!cl_perf_hud_x || !cl_perf_hud_y)
        return false;
    /* -1 is the documented AUTO sentinel, exactly as in the accepted LagHax
     * widget.  It is a position sentinel — never a status and never a value. */
    if (cl_perf_hud_x->integer < 0 || cl_perf_hud_y->integer < 0)
        return false;
    if (x) *x = cl_perf_hud_x->integer;
    if (y) *y = cl_perf_hud_y->integer;
    return true;
}

void PBH_SetHudPosition(int x, int y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    Cvar_SetInteger(cl_perf_hud_x, x, FROM_MENU);
    Cvar_SetInteger(cl_perf_hud_y, y, FROM_MENU);
}

void PBH_ResetHudPosition(void)
{
    Cvar_SetInteger(cl_perf_hud_x, -1, FROM_MENU);
    Cvar_SetInteger(cl_perf_hud_y, -1, FROM_MENU);
}

void PBH_Draw(int hud_w, int hud_h, qhandle_t font_pic)
{
    if (!PBH_IsActive())
        return;

    /* Publication.  Two cases, both interval-driven:
     *   - a scene is running: publish once the burst and its GPU drain window
     *     have closed, so the snapshot contains real harvested samples;
     *   - no scene frame happened since the last draw (menu / disconnected):
     *     keep the schedule alive with a status-only publication instead of
     *     freezing on the last in-game values. */
    if (pbh.scene_frames == pbh.scene_frames_at_draw) {
        const unsigned now = Sys_Milliseconds();
        const unsigned due = (unsigned)(pbh_interval_sec() * 1000.0f);
        if (!pbh.last_publish_ms || now - pbh.last_publish_ms >= due) {
            pbh_cancel_burst_("no scene");
            pbh_publish_();
        }
    } else if (!pbh.burst_open && pbh.drain_frames == 0 && pbh.burst_id &&
               pbh.published_burst != pbh.burst_id) {
        pbh_publish_();
    }
    pbh.scene_frames_at_draw = pbh.scene_frames;

    const pbh_snapshot_t *s = pbh_current_();
    if (!s)
        return;

    pbh.draws++;

    const int CW = CONCHAR_WIDTH;
    const int CH = CONCHAR_HEIGHT;

    const float alpha = cl_perf_hud_alpha
        ? Cvar_ClampValue(cl_perf_hud_alpha, PBH_ALPHA_MIN, PBH_ALPHA_MAX)
        : 0.85f;
    const float a = alpha * SCR_OledGetUiAlpha();

    /* Width follows the CONTENT.  The first build used fixed column budgets and
     * clipped the cost column mid-word ("не изолирова", "общий с миро"), which
     * the PO rightly rejected: a diagnostic that cuts its own words is not a
     * diagnostic.  Measure every string this snapshot will actually draw, then
     * size the frame to the widest one. */
    int label_chars = 0, value_chars = 0, cost_chars = 0;
    {
        char probe[160];
        for (int i = 0; i < s->row_count; i++) {
            const pbh_row_t *rr = &s->rows[i];
            const pbh_metric_t *mm = &pbh_metrics[rr->id];
            int n = pbh_utf8_chars_(pbh_label(mm));
            if (n > label_chars) label_chars = n;
            pbh_format_value_(rr, probe, sizeof(probe));
            n = pbh_utf8_chars_(probe);
            if (n > value_chars) value_chars = n;
            if (pbh_show_cost()) {
                pbh_format_cost_(rr, probe, sizeof(probe));
                n = pbh_utf8_chars_(probe);
                if (n > cost_chars) cost_chars = n;
            }
        }
        /* The title and the section headers share the label column. */
        for (int sec = 0; sec < PBH_SEC_COUNT; sec++) {
            const int n = pbh_utf8_chars_(pbh_section_title_(sec));
            if (n > label_chars) label_chars = n;
        }
        if (label_chars < 8) label_chars = 8;
    }

    const int bar_w = pbh_show_budget() ? PBH_CELLS * (PBH_CELL_W + PBH_CELL_GAP) + CW : 0;
    int OW = (label_chars + 1 + value_chars + 1) * CW + bar_w;
    if (cost_chars > 0)
        OW += cost_chars * CW;

    /* Height follows exactly what will be drawn.  If the selection does not
     * fit, the tail is replaced by one localized "+N metrics" line — never a
     * silently dropped middle row and never a draw past the workspace. */
    int sections_drawn = 0;
    int last_section = -1;
    for (int i = 0; i < s->row_count; i++) {
        if (s->rows[i].section != last_section) {
            last_section = s->rows[i].section;
            sections_drawn++;
        }
    }
    /* +1 title, one header per section, and one BLANK line before every section
     * after the first so the three groups read as three groups. */
    const int gap_lines = sections_drawn > 1 ? sections_drawn - 1 : 0;
    const int wanted_lines = s->row_count + sections_drawn + gap_lines + 1;
    int max_lines = (hud_h - PBH_PAD * 4) / CH;
    if (max_lines < 4) max_lines = 4;

    int lines = wanted_lines;
    int hidden = 0;
    if (lines > max_lines) {
        hidden = wanted_lines - max_lines + 1;   /* one line becomes the "+N" */
        lines = max_lines;
    }
    pbh.overflow_rows = hidden;

    const int OH     = lines * CH;
    const int FULL_W = OW + PBH_PAD * 2;
    const int FULL_H = OH + PBH_PAD * 2;

    int ox, oy, cx, cy;
    if (PBH_GetHudPosition(&cx, &cy)) {
        ox = cx + PBH_PAD;
        oy = cy + PBH_PAD;
    } else {
        ox = 4 + PBH_PAD;
        oy = 4 + PBH_PAD;
    }
    if (ox - PBH_PAD < 0) ox = PBH_PAD;
    if (oy - PBH_PAD < 0) oy = PBH_PAD;
    if (ox - PBH_PAD + FULL_W > hud_w) ox = hud_w - FULL_W + PBH_PAD;
    if (oy - PBH_PAD + FULL_H > hud_h) oy = hud_h - FULL_H + PBH_PAD;

    R_DrawFill32(ox - PBH_PAD, oy - PBH_PAD, FULL_W, FULL_H,
                 pbh_scale_alpha_(MakeColor(0, 0, 0, 185), a));

    if (pbh.edit_active) {
        const uint32_t edge = pbh_scale_alpha_(MakeColor(120, 200, 255, 220), a);
        const int bx = ox - PBH_PAD, by = oy - PBH_PAD;
        R_DrawFill32(bx, by, FULL_W, 1, edge);
        R_DrawFill32(bx, by + FULL_H - 1, FULL_W, 1, edge);
        R_DrawFill32(bx, by, 1, FULL_H, edge);
        R_DrawFill32(bx + FULL_W - 1, by, 1, FULL_H, edge);
    }

    const int cfg_w = CH + 4;
    const int cfg_h = CH + 2;
    const int cfg_x = ox - PBH_PAD + FULL_W - cfg_w - 3;
    const int cfg_y = oy - PBH_PAD + 3;
    pbh_draw_gear_(cfg_x, cfg_y, cfg_w, cfg_h,
                   pbh_scale_alpha_(MakeColor(40, 45, 65, 210), a),
                   pbh_scale_alpha_(MakeColor(200, 220, 255, 255), a));

    int x = ox, y = oy;
    char buf[96];

    /* The title carries the publication age, so a frozen widget is visibly
     * frozen instead of quietly stale. */
    {
        const unsigned age = Sys_Milliseconds() - s->publish_ms;
        Q_snprintf(buf, sizeof(buf), "%s  %s %.1f%s",
                   pbh_ru() ? "ПРОИЗВОДИТЕЛЬНОСТЬ" : "PERFORMANCE",
                   pbh_ru() ? "обновл." : "upd.",
                   age / 1000.0f, pbh_ru() ? " с" : "s");
        R_SetColor(pbh_scale_alpha_(MakeColor(225, 230, 245, 255), a));
        pbh_draw_text_(x, y, 0, PBH_LINE_CHARS, buf, font_pic);
        R_ClearColor();
        y += CH;
        lines--;
    }

    const int reserve = hidden ? 1 : 0;
    last_section = -1;
    for (int i = 0; i < s->row_count && lines > reserve; i++) {
        const pbh_row_t *r = &s->rows[i];
        const pbh_metric_t *m = &pbh_metrics[r->id];

        if (r->section != last_section) {
            if (lines <= reserve + 1)
                break;
            if (last_section >= 0) {
                y += CH;              /* blank separator between sections */
                lines--;
                if (lines <= reserve + 1)
                    break;
            }
            last_section = r->section;
            R_SetColor(pbh_scale_alpha_(pbh_section_color_(r->section), a));
            pbh_draw_text_(x, y, 0, PBH_LINE_CHARS,
                           pbh_section_title_(r->section), font_pic);
            R_ClearColor();
            y += CH;
            lines--;
        }

        R_SetColor(pbh_scale_alpha_(pbh_label_color_(r->section), a));
        pbh_draw_text_(x, y, 0, label_chars, pbh_label(m), font_pic);
        R_ClearColor();

        const int vx = x + (label_chars + 1) * CW;
        pbh_format_value_(r, buf, sizeof(buf));
        R_SetColor(pbh_scale_alpha_(pbh_value_color_(r), a));
        pbh_draw_text_(vx, y, 0, value_chars, buf, font_pic);
        R_ClearColor();

        int bx = vx + (value_chars + 1) * CW;
        if (pbh_show_budget()) {
            const bool is_bar = (r->cls == PBH_CLASS_OCCUPANCY ||
                                 r->cls == PBH_CLASS_SETTING);
            if (is_bar && r->status == PBH_ST_OK) {
                int filled;
                uint32_t fill_col;
                if (r->cls == PBH_CLASS_SETTING) {
                    /* A setting bar shows where the cvar sits in ITS OWN range,
                     * and the SET marker in the value column says exactly that.
                     * It never borrows the load colours. */
                    const float lo = m->set_min;
                    const float hi = (m->set_max > m->set_min) ? m->set_max : (m->set_min + 1.0f);
                    const float f = Q_clipf((r->fvalue - lo) / (hi - lo), 0.0f, 1.0f);
                    filled = (int)(f * PBH_CELLS + 0.5f);
                    fill_col = MakeColor(150, 160, 200, 255);
                } else {
                    filled = pbh_fill_cells_(r->value, r->capacity);
                    fill_col = pbh_load_color_(r->value, r->capacity);
                }
                for (int c = 0; c < PBH_CELLS; c++) {
                    const int cxp = bx + c * (PBH_CELL_W + PBH_CELL_GAP);
                    R_DrawFill32(cxp, y + 1, PBH_CELL_W, CH - 3,
                                 pbh_scale_alpha_(c < filled ? fill_col
                                     : MakeColor(70, 72, 80, 255), a));
                }
            }
            bx += bar_w;
        }

        if (cost_chars > 0) {
            pbh_format_cost_(r, buf, sizeof(buf));
            R_SetColor(pbh_scale_alpha_(pbh_cost_color_(r), a));
            pbh_draw_text_(bx, y, 0, cost_chars, buf, font_pic);
            R_ClearColor();
        }

        y += CH;
        lines--;
    }

    if (hidden > 0) {
        Q_snprintf(buf, sizeof(buf), "+%d %s", hidden,
                   pbh_ru() ? "метрик" : "metrics");
        R_SetColor(pbh_scale_alpha_(MakeColor(235, 175, 60, 255), a));
        pbh_draw_text_(x, y, 0, PBH_LINE_CHARS, buf, font_pic);
        R_ClearColor();
    }

    /* Cache the drawn rectangles in RAW WINDOW pixels so the input side never
     * recomputes the layout.  They are refreshed by every draw, so a frame that
     * did not draw cannot leave a clickable ghost behind. */
    {
        const float eff = PBH_GetScale() * SCR_GetHudScale();
        const float inv = eff > 0 ? 1.0f / eff : 1.0f;
        const int wx = PBH_IsHudWorkspaceFull() ? 0 : scr_present.x;
        const int wy = PBH_IsHudWorkspaceFull() ? 0 : scr_present.y;
        pbh.rect_x = (int)((ox - PBH_PAD) * inv + 0.5f) + wx;
        pbh.rect_y = (int)((oy - PBH_PAD) * inv + 0.5f) + wy;
        pbh.rect_w = (int)(FULL_W * inv + 0.5f);
        pbh.rect_h = (int)(FULL_H * inv + 0.5f);
        pbh.rect_valid = true;
        if (a>0) AH_PickWindow(AH_PERF,(vrect_t){pbh.rect_x,pbh.rect_y,pbh.rect_w,pbh.rect_h});
        pbh.cfg_x = (int)(cfg_x * inv + 0.5f) + wx;
        pbh.cfg_y = (int)(cfg_y * inv + 0.5f) + wy;
        pbh.cfg_w = (int)(cfg_w * inv + 0.5f);
        pbh.cfg_h = (int)(cfg_h * inv + 0.5f);
        pbh.cfg_rect_valid = true;
    }
}

/* ------------------------------------------------------------------ */
/* Edit mode / input                                                   */
/* ------------------------------------------------------------------ */

static void pbh_open_settings_(void)
{
    pbh.edit_active = false;
    pbh.edit_dragging = false;
    UI_OpenMenu(UIMENU_DEFAULT);
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_perf_hud\n");
}

static bool pbh_point_in_(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

bool PBH_HudEditActive(void)
{
    return pbh.edit_active;
}

void PBH_HudEditToggle(void)
{
    pbh.edit_active = !pbh.edit_active;
    pbh.edit_dragging = false;
    IN_Activate();
}

bool PBH_HudKeyEvent(int key, bool down)
{
    if (!pbh.edit_active)
        return false;
    if (!down) {
        if (key == K_MOUSE1)
            pbh.edit_dragging = false;
        return true;
    }
    switch (key) {
    case K_MOUSE1:
        if (pbh.cfg_rect_valid &&
            pbh_point_in_(pbh.edit_mouse_x, pbh.edit_mouse_y,
                          pbh.cfg_x, pbh.cfg_y, pbh.cfg_w, pbh.cfg_h)) {
            pbh_open_settings_();
            return true;
        }
        if (pbh.rect_valid &&
            pbh_point_in_(pbh.edit_mouse_x, pbh.edit_mouse_y,
                          pbh.rect_x, pbh.rect_y, pbh.rect_w, pbh.rect_h)) {
            pbh.edit_dragging = true;
            pbh.edit_drag_mx = pbh.edit_mouse_x;
            pbh.edit_drag_my = pbh.edit_mouse_y;
            int hx = 0, hy = 0;
            PBH_GetHudPosition(&hx, &hy);
            pbh.edit_drag_hud_x = hx;
            pbh.edit_drag_hud_y = hy;
        }
        return true;
    case K_ENTER:
    case K_KP_ENTER:
    case K_ESCAPE:
        PBH_HudEditToggle();
        Com_Printf("perf HUD edit mode OFF.\n");
        return true;
    default:
        return true;                 /* swallow gameplay binds while editing */
    }
}

void PBH_HudMouseEvent(int mx, int my)
{
    pbh.edit_mouse_x = mx;
    pbh.edit_mouse_y = my;
    if (!pbh.edit_active || !pbh.edit_dragging)
        return;

    float scale = SCR_GetHudScale();
    if (scale <= 0.0f) scale = 1.0f;
    const int nx = pbh.edit_drag_hud_x + Q_rint((mx - pbh.edit_drag_mx) * scale);
    const int ny = pbh.edit_drag_hud_y + Q_rint((my - pbh.edit_drag_my) * scale);
    PBH_SetHudPosition(nx < 0 ? 0 : nx, ny < 0 ? 0 : ny);
}

bool PBH_HudContainsWindowPoint(int mx, int my)
{
    if (!pbh.rect_valid)
        return false;
    return pbh_point_in_(mx, my, pbh.rect_x, pbh.rect_y, pbh.rect_w, pbh.rect_h);
}

bool PBH_HudHandleClick(void)
{
    if (!PBH_IsActive())
        return false;
    if (!pbh.cfg_rect_valid)
        return false;
    if (!pbh_point_in_(pbh.edit_mouse_x, pbh.edit_mouse_y,
                       pbh.cfg_x, pbh.cfg_y, pbh.cfg_w, pbh.cfg_h))
        return false;
    pbh_open_settings_();
    return true;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

/* Bindable master toggle.  Registered in the global bind table in keys.c, and
 * deliberately NOT bound to any key by default. */
static void PBH_ToggleCmd_f(void)
{
    if (!cl_perf_hud)
        return;
    const bool on = !cl_perf_hud->integer;
    Cvar_SetInteger(cl_perf_hud, on ? 1 : 0, FROM_CONSOLE);
    Com_Printf("Performance HUD %s.\n", on ? "ON" : "OFF");
}

static void PBH_EditCmd_f(void)
{
    PBH_HudEditToggle();
    Com_Printf(pbh.edit_active
               ? "perf HUD edit mode ON - left-drag to move, Enter/Escape to exit.\n"
               : "perf HUD edit mode OFF.\n");
}

static void PBH_ResetPositionCmd_f(void)
{
    PBH_ResetHudPosition();
    Com_Printf("perf HUD position reset to default placement.\n");
}

/* Compact typed-state diagnostic for THIS module only.  It never calls
 * cl_avfx_info, never activates a probe and never resets a sample.  Its
 * structural counters are what make the off-state contract assertable. */
static void PBH_InfoCmd_f(void)
{
    q2px_perf_work_counters_t w;
    Q2PX_PerfTelemetry_GetWorkCounters(&w);
    const pbh_snapshot_t *s = pbh_current_();

    Com_Printf("---- perf_hud_info ----\n");
    Com_Printf("  master=%d interval=%.2f alpha=%.2f scale=%.2f\n",
               pbh_master_on() ? 1 : 0, pbh_interval_sec(),
               cl_perf_hud_alpha ? Cvar_ClampValue(cl_perf_hud_alpha, PBH_ALPHA_MIN, PBH_ALPHA_MAX) : 0.0f,
               cl_perf_hud_scale ? Cvar_ClampValue(cl_perf_hud_scale, PBH_SCALE_MIN, PBH_SCALE_MAX) : 0.0f);
    Com_Printf("  generation=%u renderer_generation=%u gpu_slots=%d ring=%d\n",
               pbh.generation, Q2PX_PerfTelemetry_Generation(),
               Q2PX_PerfTelemetry_GpuSlotCount(), Q2PX_PerfTelemetry_GpuRingDepth());
    Com_Printf("  active_only=%d hold=%d pub_serial=%u\n",
               pbh_active_only() ? 1 : 0, PBH_ACTIVE_HOLD_PUBS, pbh.pub_serial);
    Com_Printf("  visible=%d ingame_only=%d show_in_menu=%d cls_state=%d menu_open=%d\n",
               PBH_IsActive() ? 1 : 0,
               (cl_perf_hud_ingame_only && cl_perf_hud_ingame_only->integer) ? 1 : 0,
               (cl_perf_hud_show_in_menu && cl_perf_hud_show_in_menu->integer) ? 1 : 0,
               (int)cls.state, (cls.key_dest & KEY_MENU) ? 1 : 0);
    Com_Printf("  sections general=%d lighting=%d avfx=%d columns budget=%d cpu=%d gpu=%d\n",
               pbh_section_selected(PBH_SEC_GENERAL) ? 1 : 0,
               pbh_section_selected(PBH_SEC_LIGHTING) ? 1 : 0,
               pbh_section_selected(PBH_SEC_AVFX) ? 1 : 0,
               pbh_show_budget() ? 1 : 0, pbh_show_cpu() ? 1 : 0,
               pbh_show_gpu() ? 1 : 0);
    Com_Printf("  groups weather=%d water=%d reflect=%d sky=%d fog=%d blackhole=%d surface=%d contact=%d post=%d\n",
               pbh_group_selected(PBH_GRP_WEATHER) ? 1 : 0,
               pbh_group_selected(PBH_GRP_WATER) ? 1 : 0,
               pbh_group_selected(PBH_GRP_REFLECT) ? 1 : 0,
               pbh_group_selected(PBH_GRP_SKY) ? 1 : 0,
               pbh_group_selected(PBH_GRP_FOG) ? 1 : 0,
               pbh_group_selected(PBH_GRP_BLACKHOLE) ? 1 : 0,
               pbh_group_selected(PBH_GRP_SURFACE) ? 1 : 0,
               pbh_group_selected(PBH_GRP_CONTACT) ? 1 : 0,
               pbh_group_selected(PBH_GRP_POST) ? 1 : 0);
    Com_Printf("  schedule burst_id=%u open=%d frame=%d drain=%d mask=0x%08x wanted_mask=0x%08x\n",
               pbh.burst_id, pbh.burst_open ? 1 : 0, pbh.burst_frame,
               pbh.drain_frames, pbh.request_mask, pbh_wanted_gpu_mask());
    Com_Printf("  module_counters publications=%llu bursts=%llu cancelled=%llu draws=%llu frame_ticks=%llu\n",
               (unsigned long long)pbh.publications,
               (unsigned long long)pbh.bursts_opened,
               (unsigned long long)pbh.bursts_cancelled,
               (unsigned long long)pbh.draws,
               (unsigned long long)pbh.frame_ticks);
    Com_Printf("  telemetry_counters gpu_issued=%llu gpu_taken=%llu cpu_samples=%llu lighting=%llu requests=%llu\n",
               (unsigned long long)w.gpu_queries_issued,
               (unsigned long long)w.gpu_results_taken,
               (unsigned long long)w.cpu_producer_samples,
               (unsigned long long)w.lighting_captures,
               (unsigned long long)w.requests_applied);
    if (!s) {
        Com_Printf("  snapshot none\n");
        Com_Printf("  overflow_rows=%d rect_valid=%d edit=%d\n",
                   pbh.overflow_rows, pbh.rect_valid ? 1 : 0,
                   pbh.edit_active ? 1 : 0);
        return;
    }
    Com_Printf("  snapshot rows=%d generation=%u age_ms=%u frame_serial=%u burst=%u frame_ms=%s\n",
               s->row_count, s->generation,
               Sys_Milliseconds() - s->publish_ms, s->frame_serial, s->burst_id,
               s->have_frame ? va("%.2f", s->frame_ms) : "unavailable");
    for (int i = 0; i < s->row_count; i++) {
        const pbh_row_t *r = &s->rows[i];
        const pbh_metric_t *m = &pbh_metrics[r->id];
        Com_Printf("    row id=%u name=%s section=%u group=%u class=%u status=%s "
                   "value=%d capacity=%d fvalue=%.3f cpu_ms=%s gpu_ms=%s gpu_samples=%u gpu_age_frames=%u\n",
                   r->id, m->label_en, r->section, r->group, r->cls,
                   r->status == PBH_ST_OK ? "ok" : pbh_status_text_(r->status),
                   r->value, r->capacity, r->fvalue,
                   r->have_cpu ? va("%.3f", r->cpu_ms) : "none",
                   r->gpu_status == PBH_ST_OK ? va("%.3f", r->gpu_ms)
                                              : pbh_status_text_(r->gpu_status),
                   r->gpu_samples, r->gpu_age_frames);
    }
    Com_Printf("  overflow_rows=%d rect_valid=%d edit=%d\n",
               pbh.overflow_rows, pbh.rect_valid ? 1 : 0, pbh.edit_active ? 1 : 0);
}

static const cmdreg_t pbh_cmds[] = {
    { "perf_hud_toggle",         PBH_ToggleCmd_f        },
    { "perf_hud_edit",           PBH_EditCmd_f          },
    { "perf_hud_reset_position", PBH_ResetPositionCmd_f },
    { "perf_hud_info",           PBH_InfoCmd_f          },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

void PBH_Init(void)
{
    cl_perf_hud            = Cvar_Get("cl_perf_hud",            "0",    PBH_FLAGS);
    cl_perf_hud_interval   = Cvar_Get("cl_perf_hud_interval",   "1.0",  PBH_FLAGS);
    cl_perf_hud_alpha      = Cvar_Get("cl_perf_hud_alpha",      "0.85", PBH_FLAGS);
    cl_perf_hud_scale      = Cvar_Get("cl_perf_hud_scale",      "1.0",  PBH_FLAGS);
    cl_perf_hud_x          = Cvar_Get("cl_perf_hud_x",          "-1",   PBH_FLAGS);
    cl_perf_hud_y          = Cvar_Get("cl_perf_hud_y",          "-1",   PBH_FLAGS);
    cl_perf_hud_pillarbox_workspace =
        Cvar_Get("cl_perf_hud_pillarbox_workspace", "0", PBH_FLAGS);

    cl_perf_hud_ingame_only   = Cvar_Get("cl_perf_hud_ingame_only",   "1", PBH_FLAGS);
    cl_perf_hud_show_in_menu  = Cvar_Get("cl_perf_hud_show_in_menu",  "1", PBH_FLAGS);
    cl_perf_hud_active_only   = Cvar_Get("cl_perf_hud_active_only",   "1", PBH_FLAGS);
    cl_perf_hud_show_cost     = Cvar_Get("cl_perf_hud_show_cost",     "1", PBH_FLAGS);
    cl_perf_hud_show_budget   = Cvar_Get("cl_perf_hud_show_budget",   "1", PBH_FLAGS);
    cl_perf_hud_show_cpu      = Cvar_Get("cl_perf_hud_show_cpu",      "1", PBH_FLAGS);
    cl_perf_hud_show_gpu      = Cvar_Get("cl_perf_hud_show_gpu",      "1", PBH_FLAGS);
    cl_perf_hud_show_general  = Cvar_Get("cl_perf_hud_show_general",  "1", PBH_FLAGS);
    cl_perf_hud_show_lighting = Cvar_Get("cl_perf_hud_show_lighting", "1", PBH_FLAGS);
    cl_perf_hud_show_avfx     = Cvar_Get("cl_perf_hud_show_avfx",     "1", PBH_FLAGS);

    cl_perf_hud_metrics_weather_particles =
        Cvar_Get("cl_perf_hud_metrics_weather_particles", "1", PBH_FLAGS);
    cl_perf_hud_metrics_water_puddles =
        Cvar_Get("cl_perf_hud_metrics_water_puddles", "1", PBH_FLAGS);
    cl_perf_hud_metrics_reflections =
        Cvar_Get("cl_perf_hud_metrics_reflections", "1", PBH_FLAGS);
    cl_perf_hud_metrics_sky_celestial =
        Cvar_Get("cl_perf_hud_metrics_sky_celestial", "1", PBH_FLAGS);
    cl_perf_hud_metrics_fog_clouds =
        Cvar_Get("cl_perf_hud_metrics_fog_clouds", "1", PBH_FLAGS);
    cl_perf_hud_metrics_blackhole =
        Cvar_Get("cl_perf_hud_metrics_blackhole", "1", PBH_FLAGS);
    cl_perf_hud_metrics_surface_materials =
        Cvar_Get("cl_perf_hud_metrics_surface_materials", "1", PBH_FLAGS);
    cl_perf_hud_metrics_player_contact =
        Cvar_Get("cl_perf_hud_metrics_player_contact", "1", PBH_FLAGS);
    cl_perf_hud_metrics_postprocess_misc =
        Cvar_Get("cl_perf_hud_metrics_postprocess_misc", "1", PBH_FLAGS);

    Cmd_Register(pbh_cmds);

    memset(pbh.snap, 0, sizeof(pbh.snap));
    pbh.snap_cur = 0;
    pbh.initialized = true;

    /* Registry integrity: the row table indexes the GPU slot enum directly, so
     * a renumbered `glGpuTimerSlot_t` has to be caught here rather than
     * silently relabelling one pass as another. */
    if (Q2PX_PerfTelemetry_GpuSlotCount() != PBH_SLOT_EXPECTED_COUNT) {
        Com_WPrintf("perf HUD: GPU timer slot count is %d, expected %d - "
                    "GPU rows will report unavailable until the registry is updated.\n",
                    Q2PX_PerfTelemetry_GpuSlotCount(), PBH_SLOT_EXPECTED_COUNT);
    } else {
        /* Same count is not the same registry: a swap keeps the count and
         * relabels a pass.  Compare the names position by position. */
        for (int i = 0; i < PBH_SLOT_EXPECTED_COUNT; i++) {
            const char *have = Q2PX_PerfTelemetry_GpuSlotName(i);
            if (strcmp(have ? have : "?", pbh_slot_names_[i])) {
                Com_WPrintf("perf HUD: GPU timer slot %d is \"%s\", expected "
                            "\"%s\" - GPU rows would report the wrong pass, so "
                            "the registry must be updated.\n",
                            i, have ? have : "?", pbh_slot_names_[i]);
                break;
            }
        }
    }
}
