/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_surface_topology.h — neutral, immutable, map-keyed static-world
 * BSP surface topology (Q2PRO-X 1.5).
 *
 * This is the single common owner of exact static-world BSP topology facts:
 *
 *   - the accepted static-world face set (submodel / plane / degenerate /
 *     sky / nodraw / warp / trans fence);
 *   - exact perimeter polygons (shared vertex pool);
 *   - the effective (DSURF_PLANEBACK-applied) plane per face;
 *   - canonical BSP edge identity + face/edge incidence (up to two eligible
 *     incident faces per canonical edge; non-manifold edges flagged);
 *   - connected coplanar groups (union-find over shared BSP edges,
 *     coplanar-gated);
 *   - PVS cluster / area and a rough projected area for budgeting;
 *   - map-generation identity (keyed only by the BSP pointer + schema).
 *
 * It is intentionally BROADER than any one consumer and encodes NO
 * feature-private policy (no grass slope/outdoor/height, no tessellation
 * quality/patch state).  There are exactly two consumers today:
 *
 *   - src/client/avfx_surface_inventory.c  (AVFX Surface Objects / Grass) —
 *     copies this snapshot into its own public avfx_surface_inventory_t;
 *   - src/refresh/q2prox_bsp_tess.c     (general WGL BSP tessellation) -
 *     builds crack-free triangle patches from the faces + canonical edges.
 *
 * Having ONE builder means there is exactly one raw-BSP edge-adjacency scan
 * in the whole engine.  A second scanner is a hard architecture regression.
 *
 * The snapshot is keyed ONLY by BSP/map generation.  It is never rebuilt for
 * consumer cvars.  Rebuilt only on map change / disconnect / reset or a
 * schema bump.  The builder takes an explicit `const bsp_t *` and never reads
 * client (`cl.bsp`) or refresh (`gl_static.world.cache`) globals, so both a
 * client and a refresh caller can share the one cached generation.
 */

#pragma once

#include "shared/shared.h"
#include "common/bsp.h"

/* Bump when the neutral topology record layout / build semantics change.
 * v3: added orientation-independent surface_area (valid for walls/slopes). */
#define Q2PX_SURFACE_TOPOLOGY_SCHEMA 3u

/* Sentinels for q2px_topo_edge_t::face_b. */
#define Q2PX_TOPO_EDGE_BOUNDARY   (-1)   /* only one eligible incident face */
#define Q2PX_TOPO_EDGE_NONMANIFOLD (-2)  /* three or more eligible incident faces */

typedef struct {
    int      bsp_face_index;   /* index into bsp->faces */
    vec3_t   normal;           /* effective normal (DSURF_PLANEBACK applied) */
    float    dist;             /* plane dist for the effective normal */
    vec3_t   center;           /* perimeter vertex centroid */
    vec3_t   mins, maxs;       /* world-space AABB */
    int      first_vert;       /* index into the shared perimeter vertex pool */
    int      num_verts;        /* perimeter vertex count (>= 3) */
    /* Per-face boundary edge lookup: face_edges[first_vert + e] is the
     * topo-edge slot for the boundary segment vert[e] -> vert[(e+1)%n].
     * (first_vert doubles as the base into face_edges, whose length equals
     * num_verts total; there is one boundary edge per perimeter vertex.) */
    int      group;            /* connected-group id, or -1 */
    uint32_t surf_flags;       /* texinfo->c.flags snapshot */
    int      cluster;          /* BSP cluster of center (PVS), -1 if none */
    int      area;             /* BSP area of center (areabits), -1 if none */
    float    area_xy;          /* projected XY area (rough), Grass budgeting only */
    float    surface_area;     /* true orientation-independent polygon area
                                * (planar cross-sum projected onto N_plane);
                                * valid for walls/slopes unlike area_xy */
} q2px_topo_face_t;

typedef struct {
    int bsp_edge_index;        /* canonical BSP edge index (undirected) */
    int face_a;                /* first eligible incident topo-face */
    int face_b;                /* second eligible incident topo-face, or a
                                * Q2PX_TOPO_EDGE_* sentinel */
} q2px_topo_edge_t;

typedef struct {
    int    first_face;         /* index into group_faces[] */
    int    num_faces;
    vec3_t normal;             /* representative (first face) normal */
    vec3_t mins, maxs;         /* group AABB */
} q2px_topo_group_t;

typedef struct {
    uint32_t    generation;    /* increments each successful (re)build */
    uint32_t    schema;        /* Q2PX_SURFACE_TOPOLOGY_SCHEMA */
    const void *built_bsp;     /* bsp identity this was built against */
    char        mapname[MAX_QPATH];

    q2px_topo_face_t *faces;
    int               num_faces;

    vec3_t           *verts;        /* shared perimeter vertex pool */
    int              *vert_indices; /* matching indices into bsp->vertices */
    int               num_verts;

    q2px_topo_edge_t *edges;        /* canonical edges incident to >=1 face */
    int               num_edges;

    int              *face_edges;   /* per-face boundary edge -> edge slot;
                                     * length == num_verts, indexed by
                                     * faces[f].first_vert + e */
    int               num_face_edges;

    int              *group_faces;  /* face-index membership lists, per group */
    int               num_group_faces;
    q2px_topo_group_t *groups;
    int               num_groups;

    /* diagnostics */
    int      scanned;              /* total bsp faces examined */
    int      accepted;
    int      rej_submodel;
    int      rej_no_plane;
    int      rej_flags;            /* SKY/NODRAW/WARP/TRANS/drawflag-nodraw */
    int      rej_degenerate;       /* < 3 surfedges */
    int      merged_faces;         /* faces that ended up in a >1-face group */
    int      nonmanifold_edges;    /* canonical edges with >2 incident faces */
    uint32_t build_count;
    unsigned build_us;
    const char *build_reason;
} q2px_surface_topology_t;

/* Ensure the topology is built for `bsp`.  Cheap no-op if already current for
 * that exact bsp identity + schema.  Returns the snapshot, or NULL if bsp is
 * NULL / has no faces to accept (empty-but-valid returns a non-NULL snapshot
 * with num_faces == 0).  Runs on the calling thread; reads BSP read-only. */
const q2px_surface_topology_t *Q2PX_SurfaceTopology_Ensure(const bsp_t *bsp,
                                                           const char *reason);

/* The current snapshot (may be NULL / stale for a different bsp). */
const q2px_surface_topology_t *Q2PX_SurfaceTopology_Get(void);

/* Current generation (0 = never built). */
uint32_t Q2PX_SurfaceTopology_Generation(void);

/* Discard the snapshot (map change / disconnect / reset). */
void Q2PX_SurfaceTopology_Reset(const char *reason);

/* Free all heap (shutdown). */
void Q2PX_SurfaceTopology_Shutdown(void);

/* Neutral primitive: is (x,y) inside the XY projection of topo face face_idx? */
bool Q2PX_SurfaceTopology_PointInFaceXY(const q2px_surface_topology_t *topo,
                                        int face_idx, float x, float y);

/* Neutral primitive: min XY distance from an interior point to the face
 * perimeter; 0 for an invalid face or a point outside the polygon. */
float Q2PX_SurfaceTopology_PointClearanceXY(const q2px_surface_topology_t *topo,
                                            int face_idx, float x, float y);

/* Resolve a walkable support at world XY near reference_z.  This is a neutral
 * topology query used by moving surface-bound objects: it distinguishes a
 * nearby step/slope from a deep void without rescanning raw BSP data.  The
 * closest eligible plane in [-max_drop, +max_step_up] wins. */
bool Q2PX_SurfaceTopology_FindWalkableSupportXY(
    const q2px_surface_topology_t *topo,
    float x, float y, float reference_z,
    float max_step_up, float max_drop, float min_normal_z,
    int *out_face, float *out_z, vec3_t out_normal);

/* Exact ray/face hit against the accepted static-world faces.
 *
 * Unlike every helper above, this one is ORIENTATION-INDEPENDENT: containment is
 * evaluated inside the face's own plane, projected onto the dominant axis pair of
 * its effective normal.  The XY helpers collapse a vertical wall to a line and
 * can never resolve one, which is why a second, exact entry point exists here
 * rather than in a consumer (there is still exactly one raw-BSP scan).
 *
 * `dir` need not be normalized; `max_dist` is measured in units of `dir`'s
 * length when `dir` is normalized (callers pass a normalized ray).  Only faces
 * whose effective normal opposes the ray are eligible, so a face is never hit
 * from behind.  `normal_hint` (may be NULL/zero) and `hint_dist` (< 0 to skip)
 * let a caller demand agreement with an independent collision result: the hit is
 * rejected unless the plane normals agree and the distances match within the
 * documented epsilon.  Among coplanar candidates that tie within that epsilon
 * the LOWEST BSP face index wins, so the answer is deterministic and never
 * depends on iteration order.  Returns false and leaves *out zeroed when nothing
 * qualifies — the caller must then treat the target as invalid, never guess. */
typedef struct {
    int    topo_face;      /* index into topo->faces */
    int    bsp_face;       /* index into bsp->faces  */
    int    group;          /* connected coplanar group id, or -1 */
    vec3_t point;          /* exact world-space hit position */
    vec3_t normal;         /* effective face normal at the hit */
    float  dist;           /* distance along `dir` */
} q2px_topo_rayhit_t;

bool Q2PX_SurfaceTopology_ResolveRayHit(const q2px_surface_topology_t *topo,
                                        const vec3_t start, const vec3_t dir,
                                        float max_dist,
                                        const vec3_t normal_hint,
                                        float hint_dist,
                                        q2px_topo_rayhit_t *out);

/* Canonical in-plane basis for a face, shared by picking, anchoring and the
 * renderer's world mapping so a stored (u,v) means the same thing everywhere.
 * Deterministic from the effective normal alone — never from the camera, the
 * clicked vertex order or the polygon winding. */
void Q2PX_SurfaceTopology_FaceBasis(const q2px_surface_topology_t *topo,
                                    int face_idx, vec3_t out_origin,
                                    vec3_t out_t, vec3_t out_b);

/* --- face interior queries, in the canonical FaceBasis (u,v) frame ---------
 *
 * These exist so a consumer that has to cover a WHOLE face (the Drawing fill
 * tool) never grows its own polygon scan: the perimeter, the projection axis
 * and the winding rule stay owned here.  All three take the face index in
 * topology space and are valid only for the current snapshot. */

/* Exact in-plane extent of the face perimeter, in the canonical (u,v) frame.
 * Returns false for an invalid face and leaves the outputs untouched. */
bool Q2PX_SurfaceTopology_FaceExtentUV(const q2px_surface_topology_t *topo,
                                       int face_idx,
                                       float *out_min_u, float *out_min_v,
                                       float *out_max_u, float *out_max_v);

/* Is this world point inside the face polygon?  Uses the same dominant-axis
 * projection and crossing rule the ray resolver uses, so "inside" means the
 * same thing to picking and to filling. */
bool Q2PX_SurfaceTopology_FaceContainsPoint(const q2px_surface_topology_t *topo,
                                            int face_idx, const vec3_t point);

/* The face perimeter, already projected into the canonical (u,v) frame: two
 * floats per vertex, in perimeter order.  Returns the vertex count written, or
 * 0 for an invalid face / too small a buffer.
 *
 * Asking for the polygon ONCE and walking it locally is what turns a fill from
 * "project every vertex again for every texel row" into a flat loop; the
 * perimeter, the projection and the winding rule still come from here. */
int Q2PX_SurfaceTopology_FacePolygonUV(const q2px_surface_topology_t *topo,
                                       int face_idx, float *out_uv,
                                       int max_verts);

/* Where a horizontal line at `v` enters and leaves the face polygon, in the
 * canonical (u,v) frame of Q2PX_SurfaceTopology_FaceBasis.
 *
 * This exists so a texel-by-texel "is this point inside?" loop can become one
 * question per ROW.  A fill that asked per texel cost seconds on a document
 * with a few large pours (PO, 2026-08-05).  The perimeter, the projection and
 * the winding rule stay owned here — the caller never grows its own scan.
 *
 * Returns the number of sorted u-crossings written (0 when the line misses). */
int Q2PX_SurfaceTopology_FaceScanlineUV(const q2px_surface_topology_t *topo,
                                        int face_idx, float v,
                                        float *out_u, int max_u);

/* Is every boundary edge of this face shared with another face of `in_set`?
 * Such a face lies strictly INSIDE the fill group, so the feather that belongs
 * to the group's outer boundary cannot reach any of its texels — and the
 * expensive per-texel distance can be skipped for the whole face. */
bool Q2PX_SurfaceTopology_FaceInteriorToSet(const q2px_surface_topology_t *topo,
                                            int face_idx, const uint8_t *in_set);

/* In-plane distance from a world point to the nearest perimeter segment.
 * Always >= 0; the caller decides what to do with inside/outside (it already
 * knows from FaceContainsPoint).  This is what gives a fill a real soft edge
 * instead of a hard polygon cut. */
float Q2PX_SurfaceTopology_FaceEdgeDistance(const q2px_surface_topology_t *topo,
                                            int face_idx, const vec3_t point);

/* Same, but boundary segments SHARED with a face marked in `in_set` are
 * treated as interior and ignored.  That is what lets a fill spread across a
 * coplanar group and feather only at the outside of the whole group, instead
 * of fading out at every seam between two faces of the same floor.
 * `in_set` is indexed by topology face index and may be NULL (same as the
 * plain call above). */
float Q2PX_SurfaceTopology_FaceOuterEdgeDistance(const q2px_surface_topology_t *topo,
                                                 int face_idx, const vec3_t point,
                                                 const uint8_t *in_set);

/* Exact size of the connected coplanar group this face belongs to.  Callers
 * which need the whole group use this to size their storage before copying;
 * silently taking an arbitrary prefix is never equivalent to the group. */
int Q2PX_SurfaceTopology_GroupFaceCount(const q2px_surface_topology_t *topo,
                                        int face_idx);

/* Faces of the connected coplanar group this face belongs to.  Returns the
 * number written (0 when the face has no group), never more than `max`.
 * Compare the result with GroupFaceCount when completeness is required. */
int Q2PX_SurfaceTopology_GroupFaces(const q2px_surface_topology_t *topo,
                                    int face_idx, int *out, int max);

/* Resolve which accepted static-world face contains `point`: returns its BSP
 * face index (cl.bsp->faces space) in *out_bsp_face and its connected coplanar
 * group id in *out_group.  Resolution requires ALL of exact XY polygon
 * containment, effective-plane coincidence (|normal·p - dist| within a small
 * tolerance), and — when `normal_hint` is non-zero — plane-normal agreement.  It
 * is exact support resolution, never a nearest-face / nearest-center /
 * first-plane guess; among stacked candidates the closest plane wins.
 * Accelerated by a generation-keyed XY bucket grid built lazily over the
 * existing face AABBs, so this is cheap enough for spawn-time use on the hot
 * rain path and reuses the ONE topology snapshot (no second BSP adjacency scan).
 * `topo` must be the current snapshot (from Ensure/Get).  Returns false and
 * writes -1s when nothing qualifies; the caller then keeps planar behavior. */
bool Q2PX_SurfaceTopology_ResolveContainingFace(const q2px_surface_topology_t *topo,
                                                const vec3_t point,
                                                const vec3_t normal_hint,
                                                int *out_bsp_face,
                                                int *out_group);
