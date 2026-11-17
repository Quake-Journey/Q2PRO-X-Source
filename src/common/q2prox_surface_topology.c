/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_surface_topology.c — the single neutral static-world BSP topology
 * builder.  See inc/common/q2prox_surface_topology.h for the contract.
 *
 * The face fence and the coplanar union-find here are the extraction of the
 * accepted avfx_surface_inventory build (2026-07 Grass P0).  They are kept
 * byte-for-byte equivalent so the AVFX Surface Inventory — and therefore the
 * accepted Grass placement — is unchanged.  The one addition is a first-class
 * canonical-edge + face/edge-incidence table, needed by general WGL BSP
 * tessellation patch builder for crack-free shared-edge continuity.  Both the
 * inventory and the patch builder consume this one snapshot; there is no
 * second raw-BSP adjacency scan anywhere.
 *
 * Built ONCE per BSP generation on the calling (main / world-build) thread;
 * all BSP access is read-only.
 */

#include "shared/shared.h"

/* Guarded: the whole builder dereferences USE_REF-only BSP render structs
 * (mface_t / medge_t / msurfedge_t / mvertex_t).  On a no-USE_REF build
 * (q2proded) neither consumer is linked, so this compiles to nothing but a
 * harmless dummy that keeps the translation unit non-empty. */
#if USE_REF

#include "common/bsp.h"
#include "common/common.h"
#include "common/zone.h"
#include "common/q2prox_surface_topology.h"
#include "system/system.h"

#include <float.h>

static q2px_surface_topology_t s_topo;
static bool                     s_topo_valid;

/* ------------------------------------------------------------------ */
/* Generation-keyed XY bucket grid over the built face AABBs.  It exists only to
 * make point->face resolution at spawn O(candidates-in-cell) instead of an
 * all-face scan on the hot rain path.  It reuses the already-built topology
 * faces — it is NOT a second BSP scan — and is rebuilt lazily only when the
 * topology generation advances (map change / rebuild). */
#define TOPO_GRID_MAX_DIM   96
#define TOPO_GRID_TARGET_WU 256.0f
static uint32_t s_grid_gen;        /* topology generation the grid was built for */
static int      s_grid_nx, s_grid_ny;
static float    s_grid_min[2];
static float    s_grid_inv_cell;
static int     *s_grid_first;      /* CSR offsets, length nx*ny + 1 */
static int     *s_grid_faces;      /* topo-face indices per cell */
static bool     s_grid_disabled;   /* pathological fan-out => linear fallback */

static void topo_grid_free_(void)
{
    if (s_grid_first) Z_Free(s_grid_first);
    if (s_grid_faces) Z_Free(s_grid_faces);
    s_grid_first = NULL;
    s_grid_faces = NULL;
    s_grid_nx = s_grid_ny = 0;
    s_grid_gen = 0;
    s_grid_disabled = false;
}

const q2px_surface_topology_t *Q2PX_SurfaceTopology_Get(void)
{
    return s_topo_valid ? &s_topo : NULL;
}

uint32_t Q2PX_SurfaceTopology_Generation(void)
{
    return s_topo_valid ? s_topo.generation : 0;
}

/* ------------------------------------------------------------------ */
/* Neutral static-world fence — must match avfx_surface_inventory's
 * inv_face_neutral_ok_ exactly (same accept set, same reject codes). */

static bool topo_face_is_submodel_(const bsp_t *bsp, int face_index)
{
    for (int m = 1; m < bsp->nummodels; m++) {
        const mmodel_t *mod = &bsp->models[m];
        if (!mod->firstface || mod->numfaces <= 0)
            continue;
        int first = (int)(mod->firstface - bsp->faces);
        if (face_index >= first && face_index < first + mod->numfaces)
            return true;
    }
    return false;
}

static bool topo_face_neutral_ok_(const bsp_t *bsp, int face_index, int *out_rej)
{
    const mface_t *fc = &bsp->faces[face_index];

    if (topo_face_is_submodel_(bsp, face_index)) { *out_rej = 0; return false; }
    if (!fc->plane || !fc->texinfo)              { *out_rej = 1; return false; }
    if (fc->numsurfedges < 3)                    { *out_rej = 3; return false; }

    uint32_t flags = fc->texinfo->c.flags;
    if (flags & (SURF_SKY | SURF_NODRAW | SURF_WARP | SURF_TRANS_MASK)) {
        *out_rej = 2; return false;
    }
    if (fc->drawflags & SURF_NODRAW) { *out_rej = 2; return false; }

    return true;
}

static void topo_effective_normal_(const mface_t *fc, vec3_t out_n, float *out_d)
{
    VectorCopy(fc->plane->normal, out_n);
    *out_d = fc->plane->dist;
    if (fc->drawflags & DSURF_PLANEBACK) {
        VectorNegate(out_n, out_n);
        *out_d = -*out_d;
    }
}

static const mvertex_t *topo_vertex_for_edge_(const bsp_t *bsp,
                                              const msurfedge_t *se)
{
    const medge_t *me = &bsp->edges[se->edge];
    return &bsp->vertices[me->v[se->vert]];
}

/* ------------------------------------------------------------------ */
/* Point-in-polygon (XY projection). */

bool Q2PX_SurfaceTopology_PointInFaceXY(const q2px_surface_topology_t *topo,
                                        int face_idx, float x, float y)
{
    if (!topo || face_idx < 0 || face_idx >= topo->num_faces)
        return false;
    const q2px_topo_face_t *f = &topo->faces[face_idx];
    const vec3_t *v = &topo->verts[f->first_vert];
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

float Q2PX_SurfaceTopology_PointClearanceXY(const q2px_surface_topology_t *topo,
                                            int face_idx, float x, float y)
{
    if (!Q2PX_SurfaceTopology_PointInFaceXY(topo, face_idx, x, y))
        return 0.0f;

    const q2px_topo_face_t *f = &topo->faces[face_idx];
    const vec3_t *v = &topo->verts[f->first_vert];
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
/* Union-find over shared BSP edges (coplanar-gated). */

static int topo_uf_find_(int *parent, int a)
{
    while (parent[a] != a) {
        parent[a] = parent[parent[a]];
        a = parent[a];
    }
    return a;
}

static void topo_uf_union_(int *parent, int a, int b)
{
    int ra = topo_uf_find_(parent, a);
    int rb = topo_uf_find_(parent, b);
    if (ra != rb)
        parent[ra] = rb;
}

/* ------------------------------------------------------------------ */

static void topo_free_heap_(void)
{
    topo_grid_free_();
    if (s_topo.faces)       Z_Free(s_topo.faces);
    if (s_topo.verts)       Z_Free(s_topo.verts);
    if (s_topo.vert_indices) Z_Free(s_topo.vert_indices);
    if (s_topo.edges)       Z_Free(s_topo.edges);
    if (s_topo.face_edges)  Z_Free(s_topo.face_edges);
    if (s_topo.group_faces) Z_Free(s_topo.group_faces);
    if (s_topo.groups)      Z_Free(s_topo.groups);
    s_topo.faces = NULL;
    s_topo.verts = NULL;
    s_topo.vert_indices = NULL;
    s_topo.edges = NULL;
    s_topo.face_edges = NULL;
    s_topo.group_faces = NULL;
    s_topo.groups = NULL;
}

void Q2PX_SurfaceTopology_Reset(const char *reason)
{
    if (!s_topo_valid && !s_topo.faces)
        return;
    topo_free_heap_();
    uint32_t keep_gen = s_topo.generation;   /* keep monotonic across resets */
    uint32_t keep_count = s_topo.build_count;
    memset(&s_topo, 0, sizeof(s_topo));
    s_topo.generation = keep_gen;
    s_topo.build_count = keep_count;
    s_topo_valid = false;
    if (reason)
        Com_DPrintf("Q2PX surface topology reset: %s\n", reason);
}

void Q2PX_SurfaceTopology_Shutdown(void)
{
    topo_free_heap_();
    memset(&s_topo, 0, sizeof(s_topo));
    s_topo_valid = false;
}

static void topo_build_(const bsp_t *bsp, const char *reason)
{
    unsigned t0 = Sys_Microseconds();

    topo_free_heap_();
    uint32_t next_gen = s_topo.generation + 1;
    uint32_t keep_count = s_topo.build_count;
    memset(&s_topo, 0, sizeof(s_topo));
    s_topo.generation = next_gen;
    s_topo.build_count = keep_count + 1;
    s_topo.schema = Q2PX_SURFACE_TOPOLOGY_SCHEMA;
    s_topo.built_bsp = bsp;
    s_topo.build_reason = reason;
    Q_strlcpy(s_topo.mapname, bsp->name, sizeof(s_topo.mapname));

    /* Pass 1: count accepted faces + total perimeter verts (== boundary
     * edges). */
    int n_accept = 0, n_verts = 0;
    int rej_sub = 0, rej_np = 0, rej_fl = 0, rej_deg = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        int rej = -1;
        if (!topo_face_neutral_ok_(bsp, i, &rej)) {
            switch (rej) {
            case 0: rej_sub++; break;
            case 1: rej_np++;  break;
            case 2: rej_fl++;  break;
            default: rej_deg++; break;
            }
            continue;
        }
        n_accept++;
        n_verts += bsp->faces[i].numsurfedges;
    }

    s_topo.scanned = bsp->numfaces;
    s_topo.rej_submodel = rej_sub;
    s_topo.rej_no_plane = rej_np;
    s_topo.rej_flags = rej_fl;
    s_topo.rej_degenerate = rej_deg;

    if (n_accept == 0) {
        s_topo.accepted = 0;
        s_topo.build_us = Sys_Microseconds() - t0;
        s_topo_valid = true;   /* valid but empty — no static-world faces */
        return;
    }

    s_topo.faces = Z_Malloc(sizeof(q2px_topo_face_t) * n_accept);
    s_topo.verts = Z_Malloc(sizeof(vec3_t) * n_verts);
    s_topo.vert_indices = Z_Malloc(sizeof(int) * n_verts);
    s_topo.face_edges = Z_Malloc(sizeof(int) * n_verts);
    memset(s_topo.faces, 0, sizeof(q2px_topo_face_t) * n_accept);
    for (int i = 0; i < n_verts; i++)
        s_topo.face_edges[i] = -1;

    /* Pass 2: fill face records + perimeter verts + neutral facts. */
    int fi = 0, vi = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        int rej = -1;
        if (!topo_face_neutral_ok_(bsp, i, &rej))
            continue;

        const mface_t *fc = &bsp->faces[i];
        q2px_topo_face_t *out = &s_topo.faces[fi];
        out->bsp_face_index = i;
        out->surf_flags = fc->texinfo->c.flags;
        out->group = -1;

        vec3_t n; float d;
        topo_effective_normal_(fc, n, &d);
        VectorCopy(n, out->normal);
        out->dist = d;

        out->first_vert = vi;
        out->num_verts = fc->numsurfedges;

        vec3_t mins = { 99999, 99999, 99999 };
        vec3_t maxs = { -99999, -99999, -99999 };
        vec3_t center = { 0, 0, 0 };
        for (int e = 0; e < fc->numsurfedges; e++) {
            const mvertex_t *vp = topo_vertex_for_edge_(bsp,
                                                        &fc->firstsurfedge[e]);
            VectorCopy(vp->point, s_topo.verts[vi]);
            s_topo.vert_indices[vi] = (int)(vp - bsp->vertices);
            for (int k = 0; k < 3; k++) {
                if (vp->point[k] < mins[k]) mins[k] = vp->point[k];
                if (vp->point[k] > maxs[k]) maxs[k] = vp->point[k];
            }
            VectorAdd(center, vp->point, center);
            vi++;
        }
        float inv_n = 1.0f / (float)fc->numsurfedges;
        VectorScale(center, inv_n, out->center);
        VectorCopy(mins, out->mins);
        VectorCopy(maxs, out->maxs);

        /* Rough XY area (shoelace) for Grass budgeting. */
        float area2 = 0.0f;
        const vec3_t *poly = &s_topo.verts[out->first_vert];
        for (int a = 0, b = fc->numsurfedges - 1; a < fc->numsurfedges; b = a++)
            area2 += (poly[b][0] + poly[a][0]) * (poly[b][1] - poly[a][1]);
        out->area_xy = fabsf(area2) * 0.5f;

        /* True orientation-independent polygon surface area: the planar
         * cross-sum projected onto the canonical N_plane.  Valid for vertical
         * walls and slopes (area_xy collapses to ~0 there).  Mirror receiver
         * eligibility/scoring uses this; Grass keeps area_xy unchanged. */
        vec3_t xsum = { 0, 0, 0 };
        for (int a = 0, b = fc->numsurfedges - 1; a < fc->numsurfedges; b = a++) {
            vec3_t cx;
            CrossProduct(poly[b], poly[a], cx);
            VectorAdd(xsum, cx, xsum);
        }
        out->surface_area = 0.5f * fabsf(DotProduct(xsum, out->normal));

        /* PVS cluster / area from a point just off the surface. */
        vec3_t probe;
        VectorMA(out->center, 2.0f, out->normal, probe);
        const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes, probe);
        out->cluster = leaf ? leaf->cluster : -1;
        out->area = leaf ? leaf->area : -1;

        fi++;
    }
    s_topo.num_faces = fi;
    s_topo.num_verts = vi;
    s_topo.num_face_edges = vi;
    s_topo.accepted = fi;

    /* Grouping + canonical edge table in ONE scan over shared BSP edges.
     * `edge_slot[bsp edge] -> topo edge index (or -1)`.  The grouping logic
     * is identical to the accepted inventory scan (union the current face
     * with the first face previously seen on the shared edge, coplanar-gated);
     * the edge/incidence bookkeeping is layered on top without altering the
     * union order, so group ids stay byte-identical. */
    int *parent = Z_Malloc(sizeof(int) * fi);
    for (int a = 0; a < fi; a++)
        parent[a] = a;

    int *edge_slot = Z_Malloc(sizeof(int) * bsp->numedges);
    for (int e = 0; e < bsp->numedges; e++)
        edge_slot[e] = -1;

    /* Worst case: every boundary edge is a distinct canonical edge. */
    s_topo.edges = Z_Malloc(sizeof(q2px_topo_edge_t) * n_verts);
    int num_edges = 0;
    int nonmanifold = 0;

    for (int a = 0; a < fi; a++) {
        const q2px_topo_face_t *fa = &s_topo.faces[a];
        const mface_t *fc = &bsp->faces[fa->bsp_face_index];
        for (int e = 0; e < fc->numsurfedges; e++) {
            uint32_t edge = fc->firstsurfedge[e].edge;
            int slot = edge_slot[edge];
            if (slot < 0) {
                slot = num_edges++;
                s_topo.edges[slot].bsp_edge_index = (int)edge;
                s_topo.edges[slot].face_a = a;
                s_topo.edges[slot].face_b = Q2PX_TOPO_EDGE_BOUNDARY;
                edge_slot[edge] = slot;
            } else {
                q2px_topo_edge_t *te = &s_topo.edges[slot];
                if (te->face_a != a) {
                    if (te->face_b == Q2PX_TOPO_EDGE_BOUNDARY) {
                        te->face_b = a;
                        /* coplanar gate: near-identical plane only. */
                        const q2px_topo_face_t *fb = &s_topo.faces[te->face_a];
                        if (DotProduct(fa->normal, fb->normal) >= 0.9990f &&
                            fabsf(fa->dist - fb->dist) <= 2.0f) {
                            topo_uf_union_(parent, a, te->face_a);
                        }
                    } else if (te->face_b != Q2PX_TOPO_EDGE_NONMANIFOLD) {
                        /* third distinct eligible face on this edge */
                        te->face_b = Q2PX_TOPO_EDGE_NONMANIFOLD;
                        nonmanifold++;
                    }
                }
            }
            s_topo.face_edges[fa->first_vert + e] = slot;
        }
    }
    Z_Free(edge_slot);
    s_topo.num_edges = num_edges;
    s_topo.nonmanifold_edges = nonmanifold;

    /* Assign compact group ids to roots, in face order (matches inventory). */
    int *root_group = Z_Malloc(sizeof(int) * fi);
    for (int a = 0; a < fi; a++)
        root_group[a] = -1;
    int num_groups = 0;
    for (int a = 0; a < fi; a++) {
        int r = topo_uf_find_(parent, a);
        if (root_group[r] < 0)
            root_group[r] = num_groups++;
        s_topo.faces[a].group = root_group[r];
    }

    s_topo.num_groups = num_groups;
    s_topo.groups = Z_Malloc(sizeof(q2px_topo_group_t) * (num_groups > 0 ? num_groups : 1));
    s_topo.group_faces = Z_Malloc(sizeof(int) * fi);
    memset(s_topo.groups, 0, sizeof(q2px_topo_group_t) * (num_groups > 0 ? num_groups : 1));

    for (int g = 0; g < num_groups; g++) {
        s_topo.groups[g].num_faces = 0;
        VectorSet(s_topo.groups[g].mins, 99999, 99999, 99999);
        VectorSet(s_topo.groups[g].maxs, -99999, -99999, -99999);
    }
    for (int a = 0; a < fi; a++)
        s_topo.groups[s_topo.faces[a].group].num_faces++;
    int off = 0;
    for (int g = 0; g < num_groups; g++) {
        s_topo.groups[g].first_face = off;
        off += s_topo.groups[g].num_faces;
        s_topo.groups[g].num_faces = 0;  /* reused as fill cursor below */
    }
    s_topo.num_group_faces = off;

    int merged = 0;
    for (int a = 0; a < fi; a++) {
        q2px_topo_face_t *f = &s_topo.faces[a];
        q2px_topo_group_t *grp = &s_topo.groups[f->group];
        s_topo.group_faces[grp->first_face + grp->num_faces] = a;
        if (grp->num_faces == 0)
            VectorCopy(f->normal, grp->normal);
        grp->num_faces++;
        for (int k = 0; k < 3; k++) {
            if (f->mins[k] < grp->mins[k]) grp->mins[k] = f->mins[k];
            if (f->maxs[k] > grp->maxs[k]) grp->maxs[k] = f->maxs[k];
        }
    }
    for (int g = 0; g < num_groups; g++)
        if (s_topo.groups[g].num_faces > 1)
            merged += s_topo.groups[g].num_faces;
    s_topo.merged_faces = merged;

    Z_Free(root_group);
    Z_Free(parent);

    s_topo.build_us = Sys_Microseconds() - t0;
    s_topo_valid = true;

    Com_DPrintf("Q2PX surface topology built (%s): faces=%d verts=%d edges=%d "
                "groups=%d merged=%d nonmanifold=%d in %u us (gen %u)\n",
                reason ? reason : "?", s_topo.num_faces, s_topo.num_verts,
                s_topo.num_edges, s_topo.num_groups, s_topo.merged_faces,
                s_topo.nonmanifold_edges, s_topo.build_us, s_topo.generation);
}

const q2px_surface_topology_t *Q2PX_SurfaceTopology_Ensure(const bsp_t *bsp,
                                                           const char *reason)
{
    if (!bsp)
        return NULL;

    if (s_topo_valid &&
        s_topo.built_bsp == bsp &&
        s_topo.schema == Q2PX_SURFACE_TOPOLOGY_SCHEMA)
        return &s_topo;

    topo_build_(bsp, reason ? reason : "ensure");
    return s_topo_valid ? &s_topo : NULL;
}

/* ------------------------------------------------------------------ */
/* Point -> face resolution (accelerated by the XY bucket grid). */

static int topo_grid_clampi_(int v, int hi)
{
    if (v < 0)  return 0;
    if (v > hi) return hi;
    return v;
}

static int topo_grid_cx_(float x)
{
    return topo_grid_clampi_((int)floorf((x - s_grid_min[0]) * s_grid_inv_cell),
                             s_grid_nx - 1);
}

static int topo_grid_cy_(float y)
{
    return topo_grid_clampi_((int)floorf((y - s_grid_min[1]) * s_grid_inv_cell),
                             s_grid_ny - 1);
}

static void topo_grid_ensure_(void)
{
    if (!s_topo_valid || s_topo.num_faces <= 0)
        return;
    if (s_grid_gen == s_topo.generation && (s_grid_first || s_grid_disabled))
        return;   /* already current for this generation */

    topo_grid_free_();
    s_grid_gen = s_topo.generation;

    float mn[2] = { FLT_MAX, FLT_MAX };
    float mx[2] = { -FLT_MAX, -FLT_MAX };
    for (int i = 0; i < s_topo.num_faces; i++) {
        const q2px_topo_face_t *f = &s_topo.faces[i];
        for (int k = 0; k < 2; k++) {
            if (f->mins[k] < mn[k]) mn[k] = f->mins[k];
            if (f->maxs[k] > mx[k]) mx[k] = f->maxs[k];
        }
    }
    if (mx[0] <= mn[0] || mx[1] <= mn[1]) {
        s_grid_disabled = true;    /* degenerate extent — resolve linearly */
        return;
    }

    float cell = TOPO_GRID_TARGET_WU;
    int nx = (int)ceilf((mx[0] - mn[0]) / cell);
    int ny = (int)ceilf((mx[1] - mn[1]) / cell);
    while (nx > TOPO_GRID_MAX_DIM || ny > TOPO_GRID_MAX_DIM) {
        cell *= 2.0f;
        nx = (int)ceilf((mx[0] - mn[0]) / cell);
        ny = (int)ceilf((mx[1] - mn[1]) / cell);
    }
    if (nx < 1) nx = 1;
    if (ny < 1) ny = 1;

    s_grid_min[0] = mn[0];
    s_grid_min[1] = mn[1];
    s_grid_inv_cell = 1.0f / cell;
    s_grid_nx = nx;
    s_grid_ny = ny;
    int ncells = nx * ny;

    /* Two-pass CSR fill, binning each face into every cell its XY AABB overlaps.
     * A huge floor face can fan out over many cells; cap total entries and fall
     * back to a linear resolve on overflow (still correct, just slower). */
    int *counts = Z_Malloc(sizeof(int) * (ncells + 1));
    memset(counts, 0, sizeof(int) * (ncells + 1));
    long total = 0;
    const long cap = (long)ncells * 64 + 8192;
    for (int i = 0; i < s_topo.num_faces; i++) {
        const q2px_topo_face_t *f = &s_topo.faces[i];
        int cx0 = topo_grid_cx_(f->mins[0]), cx1 = topo_grid_cx_(f->maxs[0]);
        int cy0 = topo_grid_cy_(f->mins[1]), cy1 = topo_grid_cy_(f->maxs[1]);
        for (int cy = cy0; cy <= cy1; cy++)
            for (int cx = cx0; cx <= cx1; cx++) {
                counts[cy * nx + cx]++;
                if (++total > cap) {
                    Z_Free(counts);
                    topo_grid_free_();
                    s_grid_gen = s_topo.generation;
                    s_grid_disabled = true;
                    return;
                }
            }
    }

    s_grid_first = Z_Malloc(sizeof(int) * (ncells + 1));
    int acc = 0;
    for (int c = 0; c < ncells; c++) {
        s_grid_first[c] = acc;
        acc += counts[c];
    }
    s_grid_first[ncells] = acc;
    s_grid_faces = Z_Malloc(sizeof(int) * (acc > 0 ? acc : 1));

    memset(counts, 0, sizeof(int) * (ncells + 1));   /* reuse as fill cursor */
    for (int i = 0; i < s_topo.num_faces; i++) {
        const q2px_topo_face_t *f = &s_topo.faces[i];
        int cx0 = topo_grid_cx_(f->mins[0]), cx1 = topo_grid_cx_(f->maxs[0]);
        int cy0 = topo_grid_cy_(f->mins[1]), cy1 = topo_grid_cy_(f->maxs[1]);
        for (int cy = cy0; cy <= cy1; cy++)
            for (int cx = cx0; cx <= cx1; cx++) {
                int c = cy * nx + cx;
                s_grid_faces[s_grid_first[c] + counts[c]] = i;
                counts[c]++;
            }
    }
    Z_Free(counts);
}

static bool topo_face_candidate_(int fi, const vec3_t point, const vec3_t nh,
                                 bool have_hint, float plane_tol, float norm_min,
                                 float *out_pdist)
{
    const q2px_topo_face_t *f = &s_topo.faces[fi];
    if (have_hint && DotProduct(f->normal, nh) < norm_min)
        return false;
    float pdist = fabsf(DotProduct(f->normal, point) - f->dist);
    if (pdist > plane_tol)
        return false;
    if (!Q2PX_SurfaceTopology_PointInFaceXY(&s_topo, fi, point[0], point[1]))
        return false;
    *out_pdist = pdist;
    return true;
}

static void topo_walkable_candidate_(int fi, float x, float y, float reference_z,
                                     float max_step_up, float max_drop,
                                     float min_normal_z, int *best,
                                     float *best_abs_delta, float *best_z)
{
    const q2px_topo_face_t *f = &s_topo.faces[fi];
    if (f->normal[2] < min_normal_z
        || !Q2PX_SurfaceTopology_PointInFaceXY(&s_topo, fi, x, y))
        return;
    float z = (f->dist - f->normal[0] * x - f->normal[1] * y)
            / max(f->normal[2], 1e-6f);
    float delta = z - reference_z;
    if (delta > max_step_up || delta < -max_drop)
        return;
    float ad = fabsf(delta);
    if (ad < *best_abs_delta
        || (fabsf(ad - *best_abs_delta) < 1e-4f && z > *best_z)) {
        *best = fi;
        *best_abs_delta = ad;
        *best_z = z;
    }
}

bool Q2PX_SurfaceTopology_FindWalkableSupportXY(
    const q2px_surface_topology_t *topo,
    float x, float y, float reference_z,
    float max_step_up, float max_drop, float min_normal_z,
    int *out_face, float *out_z, vec3_t out_normal)
{
    if (out_face) *out_face = -1;
    if (out_z) *out_z = reference_z;
    if (out_normal) VectorClear(out_normal);
    if (!topo || topo != &s_topo || !s_topo_valid || s_topo.num_faces <= 0)
        return false;

    topo_grid_ensure_();
    int best = -1;
    float best_abs_delta = FLT_MAX;
    float best_z = reference_z;
    min_normal_z = max(min_normal_z, 0.001f);
    max_step_up = max(max_step_up, 0.0f);
    max_drop = max(max_drop, 0.0f);

    if (s_grid_first && !s_grid_disabled) {
        int cx = topo_grid_cx_(x);
        int cy = topo_grid_cy_(y);
        int c = cy * s_grid_nx + cx;
        for (int e = s_grid_first[c]; e < s_grid_first[c + 1]; e++)
            topo_walkable_candidate_(s_grid_faces[e], x, y, reference_z,
                                     max_step_up, max_drop, min_normal_z,
                                     &best, &best_abs_delta, &best_z);
    } else {
        for (int fi = 0; fi < s_topo.num_faces; fi++)
            topo_walkable_candidate_(fi, x, y, reference_z,
                                     max_step_up, max_drop, min_normal_z,
                                     &best, &best_abs_delta, &best_z);
    }

    if (best < 0)
        return false;
    if (out_face) *out_face = best;
    if (out_z) *out_z = best_z;
    if (out_normal) VectorCopy(s_topo.faces[best].normal, out_normal);
    return true;
}

bool Q2PX_SurfaceTopology_ResolveContainingFace(const q2px_surface_topology_t *topo,
                                                const vec3_t point,
                                                const vec3_t normal_hint,
                                                int *out_bsp_face,
                                                int *out_group)
{
    if (out_bsp_face) *out_bsp_face = -1;
    if (out_group)    *out_group = -1;
    if (!topo || topo != &s_topo || !s_topo_valid || s_topo.num_faces <= 0)
        return false;

    topo_grid_ensure_();

    const float plane_tol = 4.0f;   /* wu: a puddle sits ~on the BSP plane */
    const float norm_min  = 0.5f;   /* accept slopes, reject opposite faces */
    bool have_hint = normal_hint &&
                     (normal_hint[0] != 0.0f || normal_hint[1] != 0.0f ||
                      normal_hint[2] != 0.0f);

    int   best = -1;
    float best_dist = plane_tol + 1.0f;

    if (s_grid_first && !s_grid_disabled) {
        int cx = topo_grid_cx_(point[0]);
        int cy = topo_grid_cy_(point[1]);
        int c = cy * s_grid_nx + cx;
        for (int e = s_grid_first[c]; e < s_grid_first[c + 1]; e++) {
            int fi = s_grid_faces[e];
            float pd;
            if (topo_face_candidate_(fi, point, normal_hint, have_hint,
                                     plane_tol, norm_min, &pd) && pd < best_dist) {
                best = fi;
                best_dist = pd;
            }
        }
    } else {
        for (int fi = 0; fi < s_topo.num_faces; fi++) {
            float pd;
            if (topo_face_candidate_(fi, point, normal_hint, have_hint,
                                     plane_tol, norm_min, &pd) && pd < best_dist) {
                best = fi;
                best_dist = pd;
            }
        }
    }

    if (best < 0)
        return false;
    if (out_bsp_face) *out_bsp_face = s_topo.faces[best].bsp_face_index;
    if (out_group)    *out_group = s_topo.faces[best].group;
    return true;
}

/* ------------------------------------------------------------------ */
/* Exact orientation-independent ray/face resolution.
 *
 * Everything above projects onto XY, which collapses a vertical wall to a line.
 * Drawing must anchor a stroke on walls, ceilings and arbitrary slopes, so the
 * containment test below runs inside the face's own plane, on the DOMINANT axis
 * pair of its effective normal.  This deepens the one topology authority instead
 * of adding a second scanner: it reads the already-built face polygons and the
 * already-built XY bucket grid and touches no raw BSP data. */

/* World-unit tolerances, named because the contract quotes them. */
#define Q2PX_TOPO_RAYHIT_EPS        0.5f   /* coplanar tie window */
#define Q2PX_TOPO_RAYHIT_AABB_EPS   1.0f   /* AABB slack before the exact test */
#define Q2PX_TOPO_RAYHIT_HINT_EPS   2.0f   /* agreement with an independent collision distance */
#define Q2PX_TOPO_RAYHIT_NORM_MIN   0.5f   /* plane-normal agreement with a hint */

static bool topo_point_in_face_plane_(int face_idx, const vec3_t p)
{
    const q2px_topo_face_t *f = &s_topo.faces[face_idx];

    /* Drop the axis the effective normal points along; the remaining pair is the
     * projection with the largest area, so the polygon can never be degenerate. */
    float ax = fabsf(f->normal[0]);
    float ay = fabsf(f->normal[1]);
    float az = fabsf(f->normal[2]);
    int i0, i1;
    if (az >= ax && az >= ay)   { i0 = 0; i1 = 1; }   /* drop Z: floor/ceiling */
    else if (ay >= ax)          { i0 = 0; i1 = 2; }   /* drop Y: wall */
    else                        { i0 = 1; i1 = 2; }   /* drop X: wall */

    const vec3_t *v = &s_topo.verts[f->first_vert];
    int n = f->num_verts;
    float x = p[i0], y = p[i1];
    bool inside = false;

    for (int i = 0, j = n - 1; i < n; j = i++) {
        float xi = v[i][i0], yi = v[i][i1];
        float xj = v[j][i0], yj = v[j][i1];
        /* The crossing test itself proves yi != yj, so no epsilon is needed in
         * the divisor (the XY helper's 1e-6 fudge shifts real boundaries). */
        if ((yi > y) != (yj > y)) {
            float t = (y - yi) / (yj - yi);
            if (x < xi + t * (xj - xi))
                inside = !inside;
        }
    }
    return inside;
}

void Q2PX_SurfaceTopology_FaceBasis(const q2px_surface_topology_t *topo,
                                    int face_idx, vec3_t out_origin,
                                    vec3_t out_t, vec3_t out_b)
{
    if (out_origin) VectorClear(out_origin);
    if (out_t)      VectorClear(out_t);
    if (out_b)      VectorClear(out_b);
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];

    /* Same deterministic reference-axis rule the accepted material world mapping
     * uses, so an anchor and its rendered position agree by construction. */
    vec3_t ref;
    if (fabsf(f->normal[2]) < 0.999f)
        VectorSet(ref, 0.0f, 0.0f, 1.0f);
    else
        VectorSet(ref, 1.0f, 0.0f, 0.0f);

    vec3_t T, B;
    CrossProduct(ref, f->normal, T);
    if (VectorNormalize(T) <= 0.0f)
        VectorSet(T, 1.0f, 0.0f, 0.0f);
    CrossProduct(f->normal, T, B);

    /* Plane point closest to the world origin: independent of the camera, of the
     * clicked vertex and of the polygon winding. */
    if (out_origin) VectorScale(f->normal, f->dist, out_origin);
    if (out_t)      VectorCopy(T, out_t);
    if (out_b)      VectorCopy(B, out_b);
}

static void topo_rayhit_candidate_(int fi, const vec3_t start, const vec3_t d,
                                   float max_dist, const vec3_t nh, bool have_hint,
                                   float hint_dist, int *best, float *best_t)
{
    const q2px_topo_face_t *f = &s_topo.faces[fi];

    if (have_hint && DotProduct(f->normal, nh) < Q2PX_TOPO_RAYHIT_NORM_MIN)
        return;

    float denom = DotProduct(f->normal, d);
    if (denom > -1e-4f)
        return;                     /* parallel, or the back side of the face */

    float t = (f->dist - DotProduct(f->normal, start)) / denom;
    if (t < 0.0f || t > max_dist)
        return;
    if (hint_dist >= 0.0f && fabsf(t - hint_dist) > Q2PX_TOPO_RAYHIT_HINT_EPS)
        return;                     /* disagrees with the independent collision hit */

    vec3_t p;
    VectorMA(start, t, d, p);
    for (int k = 0; k < 3; k++) {
        if (p[k] < f->mins[k] - Q2PX_TOPO_RAYHIT_AABB_EPS
            || p[k] > f->maxs[k] + Q2PX_TOPO_RAYHIT_AABB_EPS)
            return;
    }
    if (!topo_point_in_face_plane_(fi, p))
        return;                     /* inside the AABB but outside the polygon */

    if (*best < 0 || t < *best_t - Q2PX_TOPO_RAYHIT_EPS) {
        *best = fi;
        *best_t = t;
        return;
    }
    /* Coplanar/stacked tie: one deterministic winner, never iteration order. */
    if (fabsf(t - *best_t) <= Q2PX_TOPO_RAYHIT_EPS
        && f->bsp_face_index < s_topo.faces[*best].bsp_face_index) {
        *best = fi;
        if (t < *best_t)
            *best_t = t;
    }
}

/* --- face interior queries (see the header for why they live here) ------- */

bool Q2PX_SurfaceTopology_FaceExtentUV(const q2px_surface_topology_t *topo,
                                       int face_idx,
                                       float *out_min_u, float *out_min_v,
                                       float *out_max_u, float *out_max_v)
{
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return false;

    vec3_t o, T, B;
    Q2PX_SurfaceTopology_FaceBasis(topo, face_idx, o, T, B);

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    const vec3_t *v = &s_topo.verts[f->first_vert];
    float lo_u = 0.0f, lo_v = 0.0f, hi_u = 0.0f, hi_v = 0.0f;

    for (int i = 0; i < f->num_verts; i++) {
        vec3_t rel;
        VectorSubtract(v[i], o, rel);
        float u = DotProduct(rel, T);
        float w = DotProduct(rel, B);
        if (!i) { lo_u = hi_u = u; lo_v = hi_v = w; continue; }
        if (u < lo_u) lo_u = u;
        if (u > hi_u) hi_u = u;
        if (w < lo_v) lo_v = w;
        if (w > hi_v) hi_v = w;
    }
    if (out_min_u) *out_min_u = lo_u;
    if (out_min_v) *out_min_v = lo_v;
    if (out_max_u) *out_max_u = hi_u;
    if (out_max_v) *out_max_v = hi_v;
    return f->num_verts >= 3;
}

bool Q2PX_SurfaceTopology_FaceContainsPoint(const q2px_surface_topology_t *topo,
                                            int face_idx, const vec3_t point)
{
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return false;
    return topo_point_in_face_plane_(face_idx, point);
}

int Q2PX_SurfaceTopology_FacePolygonUV(const q2px_surface_topology_t *topo,
                                       int face_idx, float *out_uv,
                                       int max_verts)
{
    if (!topo || topo != &s_topo || !s_topo_valid || !out_uv
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return 0;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    const vec3_t *verts = &s_topo.verts[f->first_vert];
    vec3_t o, T, B;

    if (f->num_verts > max_verts)
        return 0;
    Q2PX_SurfaceTopology_FaceBasis(topo, face_idx, o, T, B);
    for (int i = 0; i < f->num_verts; i++) {
        vec3_t r;
        VectorSubtract(verts[i], o, r);
        out_uv[i * 2 + 0] = DotProduct(r, T);
        out_uv[i * 2 + 1] = DotProduct(r, B);
    }
    return f->num_verts;
}

int Q2PX_SurfaceTopology_FaceScanlineUV(const q2px_surface_topology_t *topo,
                                        int face_idx, float v,
                                        float *out_u, int max_u)
{
    if (!topo || topo != &s_topo || !s_topo_valid || !out_u || max_u < 2
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return 0;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    const vec3_t *verts = &s_topo.verts[f->first_vert];
    int n = f->num_verts;
    vec3_t o, T, B;
    int cnt = 0;

    Q2PX_SurfaceTopology_FaceBasis(topo, face_idx, o, T, B);

    for (int i = 0, j = n - 1; i < n; j = i++) {
        vec3_t ri, rj;
        float ui, vi, uj, vj;
        VectorSubtract(verts[i], o, ri);
        VectorSubtract(verts[j], o, rj);
        ui = DotProduct(ri, T); vi = DotProduct(ri, B);
        uj = DotProduct(rj, T); vj = DotProduct(rj, B);
        if ((vi > v) == (vj > v))
            continue;
        if (cnt >= max_u)
            break;
        out_u[cnt++] = ui + (v - vi) / (vj - vi) * (uj - ui);
    }
    for (int i = 1; i < cnt; i++) {      /* a face polygon has few vertices */
        float t = out_u[i];
        int k = i - 1;
        while (k >= 0 && out_u[k] > t) { out_u[k + 1] = out_u[k]; k--; }
        out_u[k + 1] = t;
    }
    return cnt;
}

bool Q2PX_SurfaceTopology_FaceInteriorToSet(const q2px_surface_topology_t *topo,
                                            int face_idx, const uint8_t *in_set)
{
    if (!topo || topo != &s_topo || !s_topo_valid || !in_set
        || face_idx < 0 || face_idx >= s_topo.num_faces || !s_topo.face_edges)
        return false;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    for (int i = 0; i < f->num_verts; i++) {
        int es = s_topo.face_edges[f->first_vert + i];
        if (es < 0 || es >= s_topo.num_edges)
            return false;
        const q2px_topo_edge_t *e = &s_topo.edges[es];
        int other = (e->face_a == face_idx) ? e->face_b : e->face_a;
        if (other < 0 || other >= s_topo.num_faces || !in_set[other])
            return false;
    }
    return true;
}

float Q2PX_SurfaceTopology_FaceOuterEdgeDistance(const q2px_surface_topology_t *topo,
                                                 int face_idx, const vec3_t point,
                                                 const uint8_t *in_set)
{
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return 0.0f;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    const vec3_t *v = &s_topo.verts[f->first_vert];
    int n = f->num_verts;
    float best = 1.0e30f;

    for (int i = 0; i < n; i++) {
        /* Segment i runs vert[i] -> vert[(i+1)%n] and its canonical edge slot
         * is face_edges[first_vert + i].  A segment whose OTHER incident face
         * is part of the same fill is interior: ignoring it is what removes
         * the seam between two faces of one floor. */
        if (in_set && s_topo.face_edges) {
            int es = s_topo.face_edges[f->first_vert + i];
            if (es >= 0 && es < s_topo.num_edges) {
                const q2px_topo_edge_t *e = &s_topo.edges[es];
                int other = (e->face_a == face_idx) ? e->face_b : e->face_a;
                if (other >= 0 && other < s_topo.num_faces && in_set[other])
                    continue;
            }
        }
        int j = (i + 1) % n;
        vec3_t ev, w, proj, d;
        VectorSubtract(v[j], v[i], ev);
        VectorSubtract(point, v[i], w);
        float len2 = DotProduct(ev, ev);
        float t = (len2 > 1e-9f) ? DotProduct(w, ev) / len2 : 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        VectorMA(v[i], t, ev, proj);
        VectorSubtract(point, proj, d);
        float dist = VectorLength(d);
        if (dist < best)
            best = dist;
    }
    return (best < 1.0e29f) ? best : 0.0f;
}

int Q2PX_SurfaceTopology_GroupFaceCount(const q2px_surface_topology_t *topo,
                                        int face_idx)
{
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return 0;
    int g = s_topo.faces[face_idx].group;
    if (g < 0 || g >= s_topo.num_groups || !s_topo.group_faces)
        return 0;
    return s_topo.groups[g].num_faces;
}

int Q2PX_SurfaceTopology_GroupFaces(const q2px_surface_topology_t *topo,
                                    int face_idx, int *out, int max)
{
    int total = Q2PX_SurfaceTopology_GroupFaceCount(topo, face_idx);
    if (total <= 0 || !out || max <= 0)
        return 0;
    int g = s_topo.faces[face_idx].group;
    const q2px_topo_group_t *grp = &s_topo.groups[g];
    int n = 0;
    for (int i = 0; i < total && n < max; i++)
        out[n++] = s_topo.group_faces[grp->first_face + i];
    return n;
}

float Q2PX_SurfaceTopology_FaceEdgeDistance(const q2px_surface_topology_t *topo,
                                            int face_idx, const vec3_t point)
{
    if (!topo || topo != &s_topo || !s_topo_valid
        || face_idx < 0 || face_idx >= s_topo.num_faces)
        return 0.0f;

    const q2px_topo_face_t *f = &s_topo.faces[face_idx];
    const vec3_t *v = &s_topo.verts[f->first_vert];
    int n = f->num_verts;
    float best = 1.0e30f;

    for (int i = 0, j = n - 1; i < n; j = i++) {
        vec3_t e, w, proj;
        VectorSubtract(v[i], v[j], e);
        VectorSubtract(point, v[j], w);
        float len2 = DotProduct(e, e);
        float t = (len2 > 1e-9f) ? DotProduct(w, e) / len2 : 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        VectorMA(v[j], t, e, proj);
        vec3_t d;
        VectorSubtract(point, proj, d);
        float dist = VectorLength(d);
        if (dist < best)
            best = dist;
    }
    return (best < 1.0e29f) ? best : 0.0f;
}

bool Q2PX_SurfaceTopology_ResolveRayHit(const q2px_surface_topology_t *topo,
                                        const vec3_t start, const vec3_t dir,
                                        float max_dist,
                                        const vec3_t normal_hint,
                                        float hint_dist,
                                        q2px_topo_rayhit_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->topo_face = -1;
        out->bsp_face  = -1;
        out->group     = -1;
    }
    if (!topo || topo != &s_topo || !s_topo_valid || s_topo.num_faces <= 0)
        return false;
    if (!start || !dir || !(max_dist > 0.0f))
        return false;

    vec3_t d;
    VectorCopy(dir, d);
    if (VectorNormalize(d) <= 0.0f)
        return false;

    bool have_hint = normal_hint != NULL
                  && (normal_hint[0] != 0.0f || normal_hint[1] != 0.0f
                      || normal_hint[2] != 0.0f);

    topo_grid_ensure_();

    int   best = -1;
    float best_t = 0.0f;

    if (s_grid_first && !s_grid_disabled) {
        /* Walk the grid cells the ray crosses in XY order (Amanatides & Woo).
         * The cell containing the hit necessarily contains the hit face, because
         * faces are binned by their own AABB — so cell-ordered traversal is
         * exact, not an approximation, and lets a near hit stop the walk. */
        const float cell = 1.0f / s_grid_inv_cell;
        int cx  = topo_grid_cx_(start[0]);
        int cy  = topo_grid_cy_(start[1]);
        int cxe = topo_grid_cx_(start[0] + d[0] * max_dist);
        int cye = topo_grid_cy_(start[1] + d[1] * max_dist);

        int stepx = (d[0] > 0.0f) - (d[0] < 0.0f);
        int stepy = (d[1] > 0.0f) - (d[1] < 0.0f);

        float tmax_x = FLT_MAX, tdelta_x = FLT_MAX;
        float tmax_y = FLT_MAX, tdelta_y = FLT_MAX;
        if (stepx != 0) {
            float bx = s_grid_min[0] + (float)(cx + (stepx > 0 ? 1 : 0)) * cell;
            tmax_x = (bx - start[0]) / d[0];
            tdelta_x = cell / fabsf(d[0]);
        }
        if (stepy != 0) {
            float by = s_grid_min[1] + (float)(cy + (stepy > 0 ? 1 : 0)) * cell;
            tmax_y = (by - start[1]) / d[1];
            tdelta_y = cell / fabsf(d[1]);
        }

        int steps = 2 * (s_grid_nx + s_grid_ny) + 4;   /* bounded walk */
        for (;;) {
            int c = cy * s_grid_nx + cx;
            for (int e = s_grid_first[c]; e < s_grid_first[c + 1]; e++)
                topo_rayhit_candidate_(s_grid_faces[e], start, d, max_dist,
                                       normal_hint, have_hint, hint_dist,
                                       &best, &best_t);

            float cell_exit = tmax_x < tmax_y ? tmax_x : tmax_y;
            if (best >= 0 && best_t <= cell_exit)
                break;                              /* nothing nearer can follow */
            if (cx == cxe && cy == cye)
                break;
            if (--steps <= 0)
                break;

            if (tmax_x < tmax_y) { cx += stepx; tmax_x += tdelta_x; }
            else                 { cy += stepy; tmax_y += tdelta_y; }
            if (cx < 0 || cx >= s_grid_nx || cy < 0 || cy >= s_grid_ny)
                break;
        }
    } else {
        for (int fi = 0; fi < s_topo.num_faces; fi++)
            topo_rayhit_candidate_(fi, start, d, max_dist, normal_hint,
                                   have_hint, hint_dist, &best, &best_t);
    }

    if (best < 0)
        return false;

    if (out) {
        const q2px_topo_face_t *f = &s_topo.faces[best];
        out->topo_face = best;
        out->bsp_face  = f->bsp_face_index;
        out->group     = f->group;
        out->dist      = best_t;
        VectorMA(start, best_t, d, out->point);
        VectorCopy(f->normal, out->normal);
    }
    return true;
}

#else  /* !USE_REF — keep the translation unit non-empty for q2proded */

typedef int q2px_surface_topology_unused_t;

#endif  /* USE_REF */
