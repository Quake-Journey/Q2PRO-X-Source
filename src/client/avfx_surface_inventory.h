/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_inventory.h — neutral, immutable, map-keyed static-world
 * surface inventory (Q2PRO-X 1.5 Surface Objects P0).
 *
 * This module records safe static-world BSP face facts ONCE per map:
 * exact perimeter polygons, effective (PLANEBACK-applied) plane, world
 * AABB, PVS cluster/area, and connected coplanar groups (edge-adjacency).
 * It is intentionally BROADER than grass eligibility — it does NOT encode
 * grass slope/outdoor/liquid/height cvars.  Grass (avfx_surface_objects)
 * is its first consumer and applies its own private eligibility over this
 * snapshot; a later, separate Mirror Surfaces task may reuse the same
 * immutable face/group snapshot without depending on grass being enabled.
 *
 * Keyed ONLY by BSP/map generation.  It is never rebuilt for grass
 * pack/shader cvars.  Rebuilt only on map change / disconnect / avfx_reset
 * or a schema bump.
 */

#pragma once

#include "shared/shared.h"

/* Bump when the neutral inventory record layout / build semantics change.
 * v2: added orientation-independent surface_area (valid for walls/slopes). */
#define AVFX_SURFACE_INVENTORY_SCHEMA 2u

typedef struct {
    int      bsp_face_index;   /* index into cl.bsp->faces */
    vec3_t   normal;           /* effective normal (DSURF_PLANEBACK applied) */
    float    dist;             /* plane dist for the effective normal */
    vec3_t   center;           /* perimeter vertex centroid */
    vec3_t   mins, maxs;       /* world-space AABB */
    int      first_vert;       /* index into the shared perimeter vertex pool */
    int      num_verts;        /* perimeter vertex count (>= 3) */
    int      group;            /* connected-group id, or -1 */
    uint32_t surf_flags;       /* texinfo->c.flags snapshot */
    int      cluster;          /* BSP cluster of center (PVS), -1 if none */
    int      area;             /* BSP area of center (areabits), -1 if none */
    float    area_xy;          /* projected XY area (rough), Grass budgeting only */
    float    surface_area;     /* true orientation-independent polygon area
                                * (valid for walls/slopes); mirror receivers */
} avfx_inv_face_t;

typedef struct {
    int    first_face;         /* index into group_faces[] */
    int    num_faces;
    vec3_t normal;             /* representative (first face) normal */
    vec3_t mins, maxs;         /* group AABB */
} avfx_inv_group_t;

typedef struct {
    uint32_t    generation;    /* increments each successful (re)build */
    uint32_t    schema;        /* AVFX_SURFACE_INVENTORY_SCHEMA */
    const void *built_bsp;     /* cl.bsp identity this was built against */
    char        mapname[MAX_QPATH];

    avfx_inv_face_t  *faces;
    int               num_faces;

    vec3_t           *verts;       /* shared perimeter vertex pool */
    int               num_verts;

    int              *group_faces; /* face-index membership lists, per group */
    int               num_group_faces;
    avfx_inv_group_t *groups;
    int               num_groups;

    /* diagnostics */
    int      scanned;              /* total bsp faces examined */
    int      accepted;
    int      rej_submodel;
    int      rej_no_plane;
    int      rej_flags;            /* SKY/NODRAW/WARP/TRANS/drawflag-nodraw */
    int      rej_degenerate;       /* < 3 surfedges or degenerate polygon */
    int      merged_faces;         /* faces that ended up in a >1-face group */
    uint32_t build_count;
    unsigned build_us;
    const char *build_reason;
} avfx_surface_inventory_t;

/* Read-only accessor for the current (possibly not-yet-built) inventory. */
const avfx_surface_inventory_t *CL_AVFX_SurfaceInventory_Get(void);

/* Current generation (0 = never built for this map). */
uint32_t CL_AVFX_SurfaceInventory_Generation(void);

/* Ensure the inventory is built for the current cl.bsp.  Cheap no-op if it
 * is already current.  Returns the inventory, or NULL if there is no bsp.
 * Runs on the calling (main) thread; reads BSP data read-only. */
const avfx_surface_inventory_t *CL_AVFX_SurfaceInventory_Ensure(const char *reason);

/* Discard the inventory (map change / disconnect / avfx_reset). */
void CL_AVFX_SurfaceInventory_Reset(const char *reason);

/* Free all heap owned by the inventory (shutdown). */
void CL_AVFX_SurfaceInventory_Shutdown(void);

/* Shared low-level neutral primitive, exported for the grass placement layer
 * so it can validate jittered blade points against the exact source polygon
 * without a second raw-BSP scan.  Tests whether (x,y) is inside the XY
 * projection of inventory face `face_idx`. */
bool CL_AVFX_SurfaceInventory_PointInFaceXY(int face_idx, float x, float y);

/* Minimum XY distance from an interior point to the exact face perimeter.
 * Returns 0 for an invalid face or a point outside the polygon.  Surface
 * objects use this once per packed root to keep multi-blade clusters inside
 * their source BSP face instead of spilling across walls or ledges. */
float CL_AVFX_SurfaceInventory_PointClearanceXY(int face_idx, float x, float y);
