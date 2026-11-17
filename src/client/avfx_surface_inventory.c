/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_inventory.c — neutral map-keyed static-world surface
 * inventory (Q2PRO-X 1.5 Surface Objects P0).  See avfx_surface_inventory.h
 * for the contract.  Built ONCE per BSP generation on the main thread; all
 * BSP access is read-only.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_surface_inventory.h"
#include "common/bsp.h"
#include "common/cmodel.h"
#include "common/q2prox_surface_topology.h"
#include "system/system.h"

#include <float.h>

static avfx_surface_inventory_t s_inv;
static bool s_inv_valid;

const avfx_surface_inventory_t *CL_AVFX_SurfaceInventory_Get(void)
{
    return s_inv_valid ? &s_inv : NULL;
}

uint32_t CL_AVFX_SurfaceInventory_Generation(void)
{
    return s_inv_valid ? s_inv.generation : 0;
}

/* ------------------------------------------------------------------ */
/* The neutral static-world fence, exact perimeter polygons, effective
 * PLANEBACK plane, canonical edge adjacency and connected coplanar groups now
 * live in the shared common module (src/common/q2prox_surface_topology.c).
 * This inventory is a thin consumer that copies that neutral snapshot into
 * its public avfx_surface_inventory_t layout; general WGL BSP tessellation
 * patch builder consumes the same snapshot.  There is one raw-BSP scan. */

/* ------------------------------------------------------------------ */
/* Point-in-polygon (XY projection) against a stored inventory face. */

bool CL_AVFX_SurfaceInventory_PointInFaceXY(int face_idx, float x, float y)
{
    if (!s_inv_valid || face_idx < 0 || face_idx >= s_inv.num_faces)
        return false;
    const avfx_inv_face_t *f = &s_inv.faces[face_idx];
    const vec3_t *v = &s_inv.verts[f->first_vert];
    int n = f->num_verts;
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float xi = v[i][0], yi = v[i][1];
        float xj = v[j][0], yj = v[j][1];
        if (((yi > y) != (yj > y)) &&
            (x < (xj - xi) * (y - yi) / (yj - yi + 1e-6f) + xi))
            inside = !inside;
    }
    return inside;
}

float CL_AVFX_SurfaceInventory_PointClearanceXY(int face_idx, float x, float y)
{
    if (!CL_AVFX_SurfaceInventory_PointInFaceXY(face_idx, x, y))
        return 0.0f;

    const avfx_inv_face_t *f = &s_inv.faces[face_idx];
    const vec3_t *v = &s_inv.verts[f->first_vert];
    float best2 = FLT_MAX;

    for (int i = 0, j = f->num_verts - 1; i < f->num_verts; j = i++) {
        float ax = v[j][0], ay = v[j][1];
        float dx = v[i][0] - ax, dy = v[i][1] - ay;
        float len2 = dx * dx + dy * dy;
        float t = len2 > 1e-8f
            ? ((x - ax) * dx + (y - ay) * dy) / len2
            : 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        float ex = x - (ax + t * dx);
        float ey = y - (ay + t * dy);
        float d2 = ex * ex + ey * ey;
        if (d2 < best2)
            best2 = d2;
    }

    return best2 < FLT_MAX ? sqrtf(best2) : 0.0f;
}

/* ------------------------------------------------------------------ */

static void inv_free_heap_(void)
{
    if (s_inv.faces)       Z_Free(s_inv.faces);
    if (s_inv.verts)       Z_Free(s_inv.verts);
    if (s_inv.group_faces) Z_Free(s_inv.group_faces);
    if (s_inv.groups)      Z_Free(s_inv.groups);
    s_inv.faces = NULL;
    s_inv.verts = NULL;
    s_inv.group_faces = NULL;
    s_inv.groups = NULL;
}

void CL_AVFX_SurfaceInventory_Reset(const char *reason)
{
    /* Reset only this client's derived inventory.  The neutral topology is a
     * map-keyed shared owner also consumed by renderer tessellation; a preset
     * or AVFX runtime reset must not invalidate it underneath live immutable
     * patch resources.  Ensure() replaces it automatically when BSP identity
     * changes, and shutdown remains the final heap owner. */

    if (!s_inv_valid && !s_inv.faces)
        return;
    inv_free_heap_();
    uint32_t keep_gen = s_inv.generation;   /* keep monotonic across resets */
    memset(&s_inv, 0, sizeof(s_inv));
    s_inv.generation = keep_gen;
    s_inv_valid = false;
    if (reason)
        Com_DPrintf("AVFX surface inventory reset: %s\n", reason);
}

void CL_AVFX_SurfaceInventory_Shutdown(void)
{
    Q2PX_SurfaceTopology_Shutdown();
    inv_free_heap_();
    memset(&s_inv, 0, sizeof(s_inv));
    s_inv_valid = false;
}

static void inv_build_(const char *reason)
{
    const bsp_t *bsp = cl.bsp;
    unsigned t0 = Sys_Microseconds();

    inv_free_heap_();
    uint32_t next_gen = s_inv.generation + 1;
    uint32_t keep_count = s_inv.build_count;
    memset(&s_inv, 0, sizeof(s_inv));
    s_inv.generation = next_gen;
    s_inv.build_count = keep_count + 1;
    s_inv.schema = AVFX_SURFACE_INVENTORY_SCHEMA;
    s_inv.built_bsp = bsp;
    s_inv.build_reason = reason;
    Q_strlcpy(s_inv.mapname, bsp->name, sizeof(s_inv.mapname));

    /* Consume the shared neutral topology.  The fence, exact perimeter
     * polygons, effective plane and connected coplanar groups are the same
     * algorithm this inventory used before extraction, so faces/verts/groups
     * (and therefore Grass placement) are byte-identical; the WGL SP-Geo
     * tessellation patch builder consumes the same snapshot. */
    const q2px_surface_topology_t *topo =
        Q2PX_SurfaceTopology_Ensure(bsp, reason);
    if (!topo) {
        s_inv.build_us = Sys_Microseconds() - t0;
        s_inv_valid = true;   /* no bsp faces */
        return;
    }

    s_inv.scanned       = topo->scanned;
    s_inv.rej_submodel  = topo->rej_submodel;
    s_inv.rej_no_plane  = topo->rej_no_plane;
    s_inv.rej_flags     = topo->rej_flags;
    s_inv.rej_degenerate = topo->rej_degenerate;
    s_inv.merged_faces  = topo->merged_faces;

    if (topo->num_faces == 0) {
        s_inv.accepted = 0;
        s_inv.build_us = Sys_Microseconds() - t0;
        s_inv_valid = true;   /* valid but empty — no static-world floors */
        return;
    }

    const int nf = topo->num_faces;
    const int nv = topo->num_verts;
    const int ng = topo->num_groups;

    s_inv.faces = Z_Malloc(sizeof(avfx_inv_face_t) * nf);
    s_inv.verts = Z_Malloc(sizeof(vec3_t) * nv);
    s_inv.groups = Z_Malloc(sizeof(avfx_inv_group_t) * (ng > 0 ? ng : 1));
    s_inv.group_faces = Z_Malloc(sizeof(int) * nf);
    memset(s_inv.faces, 0, sizeof(avfx_inv_face_t) * nf);

    for (int i = 0; i < nf; i++) {
        const q2px_topo_face_t *tf = &topo->faces[i];
        avfx_inv_face_t *of = &s_inv.faces[i];
        of->bsp_face_index = tf->bsp_face_index;
        VectorCopy(tf->normal, of->normal);
        of->dist = tf->dist;
        VectorCopy(tf->center, of->center);
        VectorCopy(tf->mins, of->mins);
        VectorCopy(tf->maxs, of->maxs);
        of->first_vert = tf->first_vert;
        of->num_verts = tf->num_verts;
        of->group = tf->group;
        of->surf_flags = tf->surf_flags;
        of->cluster = tf->cluster;
        of->area = tf->area;
        of->area_xy = tf->area_xy;
        of->surface_area = tf->surface_area;
    }
    memcpy(s_inv.verts, topo->verts, sizeof(vec3_t) * nv);
    memcpy(s_inv.group_faces, topo->group_faces, sizeof(int) * nf);
    for (int g = 0; g < ng; g++) {
        const q2px_topo_group_t *tg = &topo->groups[g];
        avfx_inv_group_t *og = &s_inv.groups[g];
        og->first_face = tg->first_face;
        og->num_faces = tg->num_faces;
        VectorCopy(tg->normal, og->normal);
        VectorCopy(tg->mins, og->mins);
        VectorCopy(tg->maxs, og->maxs);
    }

    s_inv.num_faces = nf;
    s_inv.num_verts = nv;
    s_inv.num_group_faces = topo->num_group_faces;
    s_inv.num_groups = ng;
    s_inv.accepted = nf;

    s_inv.build_us = Sys_Microseconds() - t0;
    s_inv_valid = true;

    Com_DPrintf("AVFX surface inventory built (%s): faces=%d verts=%d groups=%d "
                "merged=%d in %u us (gen %u)\n",
                reason ? reason : "?", s_inv.num_faces, s_inv.num_verts,
                s_inv.num_groups, s_inv.merged_faces, s_inv.build_us,
                s_inv.generation);
}

const avfx_surface_inventory_t *CL_AVFX_SurfaceInventory_Ensure(const char *reason)
{
    if (!cl.bsp)
        return NULL;

    if (s_inv_valid &&
        s_inv.built_bsp == cl.bsp &&
        s_inv.schema == AVFX_SURFACE_INVENTORY_SCHEMA)
        return &s_inv;

    inv_build_(reason ? reason : "ensure");
    return s_inv_valid ? &s_inv : NULL;
}
