/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_mirror_surfaces.h — Q2PRO-X 1.5 AVFX Mirror Surfaces (Surface Treatment)
 * client module.  Selected static-world BSP floors/slopes and walls become true
 * mirrors: arbitrary-normal SSR + planar off-screen capture of the reflected
 * world, models, Grass and sky/celestials.
 *
 * This module is the CLIENT half.  It owns:
 *   - the mirror cvar family (register/reset/info);
 *   - the configured/active effective state (master + world + mirror + demo/mp
 *     policy; NEVER cl_avfx_preset);
 *   - floor/wall classification + connected coplanar receiver groups over the
 *     shared neutral avfx_surface_inventory (NO second raw-BSP scan);
 *   - the immutable per-frame receiver candidate descriptors the refresh half
 *     consumes (source identity only — never a private displaced mesh);
 *   - the single source-level puddle/snow conflict policy;
 *   - the mirror-only local first-person body feed;
 *   - diagnostics appended to cl_avfx_info.
 *
 * The refresh-side GL renderer lives in src/refresh/avfx_mirror_surfaces.c and
 * consumes the candidate descriptors + inventory face ids; it owns visible
 * scoring, the reflected camera/clip plane, the planar capture FBO and the
 * arbitrary-normal SSR / patch receiver material.
 *
 * Mirror surfaces are independent of cl_avfx_preset.  Master defaults OFF.
 * Original BSP normals own class/group/capture plane; local displaced normals
 * own SSR (never reclassify a floor from a micro-triangle normal).
 */

#pragma once

#include "shared/shared.h"
#include "common/net/net.h"

struct entity_s;

/* Receiver surface class from the immutable original-BSP (N_plane) normal. */
typedef enum {
    AVFX_MIRROR_CLASS_NONE = 0,
    AVFX_MIRROR_CLASS_FLOOR_SLOPE,
    AVFX_MIRROR_CLASS_WALL,
    AVFX_MIRROR_CLASS_CEILING,   /* excluded from this task */
} avfx_mirror_class_t;

/* One immutable receiver candidate = one connected coplanar inventory group.
 * It carries STABLE SOURCE IDENTITY only.  The exact face list (and therefore
 * the exact drawn geometry) is re-derived from the shared inventory group via
 * first_face_ref/num_face_refs; this descriptor never stores or regenerates a
 * private displaced mesh.  `normal`/`plane_dist` are the canonical original-BSP
 * plane (DSURF_PLANEBACK already applied by the shared inventory). */
typedef struct {
    uint32_t             stable_id;              /* group id, stable within a generation */
    uint32_t             inventory_generation;   /* the inventory gen this was built under */
    int                  connected_group;        /* inventory group index */
    avfx_mirror_class_t  surface_class;          /* from N_plane; never from N_local */
    vec3_t               normal;                 /* immutable N_plane (canonical sign) */
    float                plane_dist;             /* canonical d_plane */
    vec3_t               bounds[2];              /* world-space mins/maxs */
    float                area;                   /* summed TRUE polygon surface area
                                                  * (orientation-independent; valid
                                                  * for walls, unlike XY projection) */
    int                  first_face_ref;         /* index into inventory group_faces[] */
    int                  num_face_refs;
    int                  cluster_hint;           /* PVS cluster of the group's first face */
} avfx_mirror_candidate_t;

/* Lifecycle (called from avfx.c). */
void CL_AVFX_MirrorSurfaces_RegisterCvars(void);
void CL_AVFX_MirrorSurfaces_RegisterCommands(void);
void CL_AVFX_MirrorSurfaces_Reset(const char *reason);   /* map/disconnect/avfx_reset */
void CL_AVFX_MirrorSurfaces_AddFrame(void);              /* per-frame from CL_AVFX_AddFrameVisuals */
void CL_AVFX_MirrorSurfaces_PrintInfo(void);             /* appended to cl_avfx_info */
void CL_AVFX_MirrorSurfaces_Shutdown(void);

/* Hard anti-cheat context policy for mirror floors/walls.  It is deliberately
 * independent of user-controlled cl_avfx_multiplayer.  Demo Player and a
 * loopback server are allowed directly; a remote server is fail-closed until
 * its standard q2pro/r1q2 status infostring authoritatively reports
 * deathmatch=0.  Puddle/water reflections do not use this policy. */
bool CL_AVFX_SurfaceMirrorContextAllowed(void);
void CL_AVFX_MirrorSurfaces_OnServerStatus(const netadr_t *from,
                                           const char *infostring);
void CL_MirrorPolicySendStatus(const netadr_t *adr);

/* Mirror-only local first-person body feed (from src/client/entities.c, right
 * before the first-person `goto skip`).  Stores a private copy of the local
 * player body (+ its linked third-person world weapon) that the mirror capture
 * replays; it is NEVER added to the ordinary scene, so it cannot draw through
 * the eyes.  The first-person view weapon must NOT be passed here. */
void CL_AVFX_MirrorSurfaces_AddLocalPlayer(const struct entity_s *body,
                                           const struct entity_s *linked_weapon);

/* Effective gates.
 *   Configured = master + cl_avfx_world + cl_avfx_surface_mirror + (floors||walls)
 *                + hard demo/local/remote-DM0 context policy.  Used for Auto
 *                prewarm before the first draw.
 *   Active     = Configured && ca_active && cl.bsp.  Owns selection/capture/
 *                composite/conflicts.  NEITHER gate reads cl_avfx_preset. */
bool CL_AVFX_SurfaceMirrorConfigured(void);
bool CL_AVFX_SurfaceMirrorActive(void);

/* Refresh-facing prewarm gate — folds the master (Hard Rule #18). */
bool CL_AVFX_MirrorSurfaceWanted(void);

/* Refresh-facing: mirror mode wants the world/static SSR snapshot this frame
 * (configured + scene reflection on).  ORed into glr.avfx_scene_reflect_alive. */
bool CL_AVFX_MirrorSceneReflectWanted(void);

/* Refresh-facing: the planar capture target is needed when either the static
 * scene layer or at least one dynamic/model category is enabled. */
bool CL_AVFX_MirrorCaptureWanted(void);

/* Refresh-facing: mirror mode wants the reflected-MODEL capture pass (P3).
 * Parent + >=1 category; every category off => the pass is exactly zero work. */
bool CL_AVFX_MirrorModelReflectWanted(void);

/* Refresh-facing: mirrors want celestial bodies in their planar reflected
 * camera.  Not part of the late puddle/water planet composite. */
bool CL_AVFX_MirrorPlanetReflectWanted(void);

/* Central source-level surface conflict policy.  Mirror floors/slopes replace
 * puddle and snow-cover receivers, while wall-only mirrors remain compatible
 * with both.  Weather, BSP water and Grass stay live.  These are the only
 * functions the AVFX chokepoints call, avoiding divergent direct cvar checks. */
bool CL_AVFX_SurfaceMirrorFloorConflictActive(void);
bool CL_AVFX_SurfacePuddlesPermittedByMirror(void);
bool CL_AVFX_SurfaceSnowCoverPermittedByMirror(void);

/* Immutable per-frame receiver candidates (refresh consumer).  The pointer is
 * stable until the next AddFrame; the generation bumps whenever the candidate
 * set is rebuilt (inventory generation or floor/slope threshold change). */
uint32_t CL_AVFX_MirrorSurfaces_CandidateGeneration(void);
int      CL_AVFX_MirrorSurfaces_GetCandidateCount(void);
const avfx_mirror_candidate_t *CL_AVFX_MirrorSurfaces_GetCandidates(void);

/* Map a candidate's ref-th face (0..num_face_refs-1) to a BSP face index
 * (gl_static.world.cache->faces space).  -1 if out of range or the inventory
 * generation no longer matches the candidate (stale). */
int CL_AVFX_MirrorSurfaces_CandidateFace(const avfx_mirror_candidate_t *c, int ref);

/* Exact immutable source perimeter for the same face reference.  The pointer
 * belongs to the map-keyed Surface Inventory and remains valid for the current
 * candidate generation.  The refresh selector projects and clips this polygon
 * to rank real screen coverage instead of a whole-group AABB approximation. */
int CL_AVFX_MirrorSurfaces_CandidateFacePolygon(const avfx_mirror_candidate_t *c,
                                                int ref, const vec3_t **out_verts);

/* Effective quality/distance (competitive clamp applied), for the refresh
 * selection/capture. Raw values are the user cvars; eff values include the
 * competitive clamp. Returns false when not configured. */
typedef struct {
    int   quality_raw, quality_eff;         /* 0..4 */
    float distance_raw, distance_eff;       /* receiver distance limit (wu) */
    float scene_strength;                   /* 0..1 */
    float model_strength;                   /* 0..1 */
    float roughness;                        /* 0..1 */
    int   scene_reflection;                 /* SSR/planar master */
    int   floors, walls;                    /* class toggles */
    float floor_slope_max;                  /* degrees */
    int   surface_objects;                  /* reflect Grass */
    int   model_parent;                     /* model reflection master */
    /* per-category model reflection toggles */
    int   cat_weapons, cat_armor, cat_items, cat_actors;
    int   cat_ships, cat_meteors, cat_comets, cat_planets;
    int   cat_surface_volumes, cat_projectiles;
    int   competitive;                      /* competitive clamp applied */
} avfx_mirror_effective_t;

bool CL_AVFX_MirrorSurfaces_GetEffective(avfx_mirror_effective_t *out);

/* The mirror-only local body feed (refresh consumer).  Returns false when no
 * body is armed this frame (not first-person, actors category off, etc.).
 * *out_weapon is NULL when there is no linked world weapon.  Pointers are
 * stable until the next AddLocalPlayer / AddFrame. */
bool CL_AVFX_MirrorSurfaces_GetLocalBody(const struct entity_s **out_body,
                                         const struct entity_s **out_weapon);
