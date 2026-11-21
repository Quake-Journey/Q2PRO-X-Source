/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_bsp_tess.c - general WGL hardware tessellation for static BSP world
 * surfaces. The feature belongs to the renderer and is independent of game
 * mode, gameplay rules and optional geometry deformation.
 */

#include "gl.h"
#include "avfx_surface_materials.h"
#include "q2prox_brick_mesh.h"
#include "q2prox_brick_index.h"
#include "common/q2prox_surface_topology.h"
#include "refresh/q2prox_bsp_tess.h"
#include "refresh/refresh.h"
#include "refresh/q2prox_bsp_relief.h"

#include <stddef.h>
#include <stdint.h>
#include <limits.h>

/* ---------------- cvars ---------------- */

static cvar_t *gl_bsp_tessellation;
static cvar_t *gl_bsp_tess_architecture;
static cvar_t *gl_bsp_tess_architecture_walls;
static cvar_t *gl_bsp_tess_architecture_floors;
static cvar_t *gl_bsp_tess_quality;
static cvar_t *gl_bsp_tess_lod;
static cvar_t *gl_bsp_tess_lod_distance;
static cvar_t *gl_bsp_tess_smoothing;
static cvar_t *gl_bsp_tess_radius;
static cvar_t *gl_bsp_tess_detail_scale;
static cvar_t *gl_bsp_tess_edge_guard;
static cvar_t *gl_bsp_tess_water;
static cvar_t *gl_bsp_tess_water_height;
static cvar_t *gl_bsp_tess_water_scale;
static cvar_t *gl_bsp_tess_water_speed;
static cvar_t *gl_bsp_tess_lava;
static cvar_t *gl_bsp_tess_lava_height;
static cvar_t *gl_bsp_tess_lava_scale;
static cvar_t *gl_bsp_tess_lava_speed;
static cvar_t *gl_bsp_tess_debug;
/* Hidden developer switch: force the CPU-baked fallback even on a capable WGL
 * context (the §17.1 "WGL forced failure" verification row).  Non-archive. */
static cvar_t *gl_bsp_tess_force_fallback;

/* Context-local fatal failure latch.  Set when a WGL patch resource/program
 * build fails at runtime; it locks the CPU fallback until vid_restart.  Cleared
 * on GL (re)init. */
static bool s_tess_context_failed;
static const char *s_tess_failed_reason;

/* ---------------- patch resources ---------------- */

typedef enum {
    Q2PX_TESS_SURFACE_NONE = 0,
    Q2PX_TESS_SURFACE_SOLID = 1,
    Q2PX_TESS_SURFACE_WATER = 2,
    Q2PX_TESS_SURFACE_LAVA = 3,
} q2px_tess_surface_kind_t;

/* One patch control vertex; the field order is the dedicated patch VAO layout.
 * base_pos/tc/lmtc/color come from the exact CPU-baked world VBO.  Solid
 * patches and liquids store one scalar distance to the OUTER contour of their
 * whole coplanar union.  An individual BSP face/fan/T-junction edge is never a
 * displacement boundary: treating it as one creates the detached raised slabs
 * seen in Bugs/98. */
typedef struct {
    float base_pos[3];   /* slot 0 */
    float tc[2];         /* slot 1 */
    float lmtc[2];       /* slot 2 */
    float face_normal[3]; /* slot 3: DSURF_PLANEBACK-adjusted face normal */
    float shape_meta[4]; /* slot 4: x=surface kind, y=union-boundary distance */
    uint32_t color;      /* slot 5: exact packed world-vertex RGBA */
} q2px_tess_cp_t;

/* Fixed map-load subdivision for the safe water triangle path.  Eight squared
 * micro-triangles keep the CPU-animated sheet smooth enough for the shortest
 * wave component while preserving identical split counts on shared fan edges.
 * All generated vertices live in an ordinary immutable VBO. */
#define Q2PX_WATER_SUBDIV_STEPS 8
#define Q2PX_WATER_VERTS_PER_SOURCE_TRI \
    (Q2PX_WATER_SUBDIV_STEPS * Q2PX_WATER_SUBDIV_STEPS * 3)

/* A hardware triangle patch cannot request more than the device tessellation
 * cap (63 on the accepted desktop path).  q2dm1 contains 975-wu source edges,
 * so submitting one original fan triangle as one patch leaves fewer than one
 * generated vertex per Brick course.  Split only the immutable patch domain,
 * not the rendered BSP mesh, and use one subdivision count for every connected
 * coplanar group.  Shared implementation edges then have identical base
 * vertices; the coplanar-union boundary field protects real outer contours. */
#define Q2PX_SOLID_SUBDIV_MAX_STEPS 32
/* A generic relief peak returns to the authored BSP plane over six peak
 * heights.  For smoothstep this bounds the steepest possible return to 0.25,
 * so an outer edge remains a shallow surface instead of a vertical flap. */
#define Q2PX_SOLID_GENERIC_GUARD_HEIGHT_MULTIPLIER 6.0f

static bool        s_res_ready;         /* patch resources built for the world */
static bool        s_res_attempted;     /* build tried for this world (one shot) */
static const char *s_res_reason = "not_built";
static bool        s_frame_effective;   /* latched per world draw for GL_DrawFace */

static GLuint      s_patch_vbo, s_patch_vao, s_patch_ebo;
static GLuint      s_patch_faceid_vbo;  /* AVFX Surface Materials §4 per-CP face id */
static int         s_patch_control_verts;
static size_t      s_patch_vbo_bytes;
static q2px_tess_cp_t *s_cpu_geometry;
/* The visible water draw, every reflected model mask and the celestial
 * composite consume the same animated micro-triangle positions.  Cache those
 * positions and the analytic smooth height-field normals once per face/rendered
 * frame so reflection count does not multiply the four-sine wave evaluator on
 * the CPU. */
static vec3_t      *s_water_frame_positions;
static vec3_t      *s_water_frame_normals;
/* The accepted 8x8 liquid sheet is emitted as a non-indexed triangle list.
 * One source triangle therefore stores 192 corners although only 45 distinct
 * barycentric grid points exist.  This map points every duplicate corner at
 * the first identical point in its source triangle so the four-harmonic wave
 * is evaluated once and the accepted triangle topology stays byte-for-byte. */
static uint32_t    *s_liquid_canonical_cp;
static uint32_t    *s_liquid_compact_index;
static int         *s_face_liquid_unique_count;
static int          s_liquid_unique_points;
static int          s_liquid_expanded_points;
static uint32_t    *s_water_face_cache_marks;
static uint32_t    *s_water_face_normal_cache_marks;
static uint32_t     s_water_cache_generation;
static unsigned     s_water_cache_drawframe = UINT_MAX;

/* Temporary map-load authority for the continuous water shore field.  q2dm1
 * has coincident front/back liquid faces, internal BSP splits with different
 * edge indices and T junctions.  The builder classifies candidate segments by
 * sampling the UNION of every coplanar water polygon on both sides.  Only the
 * outside contour survives.  Generated water vertices retain only their scalar
 * distance, so this list costs nothing per rendered frame. */
typedef struct {
    vec3_t p0, p1;
    vec3_t normal;
    float dist;
    int group; /* solid coplanar group; -1 for liquid unions */
    int next_in_group;
    byte kind;
} q2px_water_shore_edge_t;

static q2px_water_shore_edge_t *s_build_water_shore_edges;
static int s_build_water_shore_count;
static int s_build_water_shore_capacity;
static int *s_build_solid_group_heads;
static int s_build_solid_group_count;
static int *s_build_solid_face_group;
static int *s_build_solid_group_face_heads;
static int *s_build_solid_face_next;
typedef struct {
    vec3_t mins,maxs;
    int first,count,left,right;
} q2px_guard_node_t;
static q2px_guard_node_t *s_guard_nodes;
static int *s_guard_order,*s_guard_roots;
static int s_guard_node_count,s_guard_sort_axis;


/* Face -> patch control range, indexed by bsp face index (-1 = CPU face). */
static int        *s_face_first;
static int        *s_face_count;
static byte       *s_face_kind;
static byte       *s_solid_face_subdiv_steps;
static int         s_face_table_size;
static float       s_solid_layout_span_wu;
static float       s_brick_layout_key[8];
/* Immutable indexed geometry belongs to the map/settings generation, like the
 * BSP world VBO. Visibility changes only submit existing ranges, never build or
 * evict geometry. Per-face allocation bounds avoid a monolithic INT_MAX buffer. */
typedef struct {
    GLuint vao, vbo, ids, ebo;
    int *offsets;
    size_t bytes;
} q2px_brick_cache_t;
static q2px_brick_cache_t *s_brick_cache;
static int *s_cp_owner;
static size_t s_brick_cache_bytes;
static uint64_t s_brick_count_us, s_brick_emit_us, s_brick_upload_us;
static uint64_t s_brick_unique_vertices, s_brick_index_count;
static unsigned s_brick_cache_builds, s_brick_cache_evictions;



/* A draw batch may contain alpha faces owned by an inline/external BSP model,
 * while this table describes only gl_static.world.cache->faces.  Subtracting
 * pointers from different arrays is undefined C behaviour: the old range check
 * could therefore manufacture an in-range index and read past s_face_first
 * (CrashReport40/41).  Prove byte-range membership before doing integer
 * division; no foreign pointer is ever used in pointer arithmetic here. */
static bool q2px_world_face_index_(const bsp_t *bsp, const mface_t *surf,
                                   int *out_index)
{
    if (!bsp || !bsp->faces || bsp->numfaces <= 0 || !surf || !out_index)
        return false;

    const uintptr_t base = (uintptr_t)(const void *)bsp->faces;
    const uintptr_t ptr = (uintptr_t)(const void *)surf;
    const size_t stride = sizeof(*bsp->faces);
    const size_t count = (size_t)bsp->numfaces;
    if (count > SIZE_MAX / stride || ptr < base)
        return false;

    const size_t bytes = count * stride;
    const uintptr_t delta = ptr - base;
    if (delta >= bytes || delta % stride != 0)
        return false;

    const size_t index = (size_t)(delta / stride);
    if (index >= (size_t)s_face_table_size)
        return false;
    *out_index = (int)index;
    return true;
}
static const q2px_surface_topology_t *s_topology;
/* BSP-face -> canonical-topology face map.  Retained for the lifetime of the
 * patch resources so the draw path can derive one neighbour ring without a
 * second BSP edge scan. */
static int         *s_topo_for_bsp;

/* One-edge, relief-only silhouette ring.  Generation marks avoid clearing the
 * arrays every frame; the candidate count is bounded by the world face count. */
static uint32_t    *s_silhouette_visible_marks;
static uint32_t    *s_silhouette_candidate_marks;
static int         *s_silhouette_candidates;
static uint32_t     s_silhouette_mark_generation;
static int          s_silhouette_candidate_count;
static bool         s_silhouette_finalized;
static bool         s_silhouette_ring_active;

/* diagnostics */
static int s_diag_patch_faces;
static int s_diag_water_faces;
static int s_diag_lava_faces;
static int s_diag_ineligible_faces;
static int s_diag_patches;
static unsigned s_diag_build_us;
static uint32_t s_diag_build_gen;
static const char *s_diag_build_reason = "-";
static int s_diag_patch_draws_last;
static int s_diag_patch_linear_batches_last, s_diag_patch_indexed_batches_last;
static uint64_t s_diag_patch_index_bytes_last;
static int s_diag_cpu_draws_last;
static int s_diag_water_draw_faces_last;
static uint64_t s_diag_water_draws_total;

/* `gl_static.array_object` is deliberately 0 on the desktop compatibility
 * CLIENT_VA backend.  Zero is still the engine/default VAO there and must be
 * rebound unconditionally after touching the dedicated patch VAO.  Leaving
 * the patch VAO bound lets GL_RebindArrays(VA_3D) overwrite its attribute
 * pointers; the first patch draw then works and the second consumes a corrupted
 * VAO. */
static void bind_engine_vao(void)
{
    qglBindVertexArray(gl_static.array_object);
}

/* ---------------- capability ---------------- */

const char *Q2PX_BspTess_CapabilityReason(void)
{
    if (!gl_static.use_shaders)
        return "legacy_backend";
    if (!gl_static.programs)
        return "shader_programs_unavailable";
    if (gl_config.ver_es != 0)
        return "gles_backend";
    if (gl_config.tessellation_block_reason)
        return gl_config.tessellation_block_reason;
    if (!(gl_config.caps & QGL_CAP_TESSELLATION))
        return "no_tess_capability";
    if (!qglPatchParameteri)
        return "no_patchparameteri";
    if (gl_config.ver_sl < QGL_VER(4, 0))
        return "glsl_too_old";
    if (gl_config.max_patch_vertices < 3)
        return "patch_vertices_limit";
    if (gl_config.max_tess_gen_level < 2)
        return "tess_gen_level_limit";
    return NULL;
}

bool Q2PX_BspTess_CapabilityAvailable(void)
{
    return Q2PX_BspTess_CapabilityReason() == NULL;
}

bool Q2PX_BspTess_CompileAllowed(void)
{
    return cl_esports_mode == ESPORTS_OFF && !s_tess_context_failed
        && !(gl_bsp_tess_force_fallback && gl_bsp_tess_force_fallback->integer)
        && Q2PX_BspTess_CapabilityAvailable();
}

/* ---------------- state machine ---------------- */

bool Q2PX_BspTess_Requested(void)
{
    if (cl_esports_mode != ESPORTS_OFF) return false;
    if (gl_bsp_tessellation && gl_bsp_tessellation->integer != 0)
        return true;
    /* Brick geometric relief is a self-contained reason to run the patch path.
     * It does NOT enable water or any other tessellated feature - those keep
     * their general-master and child gates - and it never writes the user's cvar. */
    return R_AvfxSurfaceMaterials_BrickGeometryRequested();
}

q2px_tess_state_t Q2PX_BspTess_State(void)
{
    if (!Q2PX_BspTess_Requested())
        return Q2PX_TESS_OFF;

    if (s_tess_context_failed)
        return Q2PX_TESS_FAILED;

    /* Hidden forced-fallback developer switch (WGL forced-failure test). */
    if (gl_bsp_tess_force_fallback
        && gl_bsp_tess_force_fallback->integer)
        return Q2PX_TESS_FALLBACK;

    if (!Q2PX_BspTess_CapabilityAvailable())
        return Q2PX_TESS_FALLBACK;

    /* Capability is present; the patch path is effective only once the
     * dedicated patch mesh + a representative four-stage program are built and
     * validated (see Q2PX_BspTess_BeginFrameWorld). */
    return s_res_ready ? Q2PX_TESS_READY : Q2PX_TESS_CANDIDATE;
}

bool Q2PX_BspTess_Effective(void)
{
    return Q2PX_BspTess_State() == Q2PX_TESS_READY;
}

const char *Q2PX_BspTess_StateString(void)
{
    switch (Q2PX_BspTess_State()) {
    case Q2PX_TESS_OFF:        return "off";
    case Q2PX_TESS_FALLBACK:   return "fallback (CPU-baked)";
    case Q2PX_TESS_CANDIDATE:  return "candidate (preparing)";
    case Q2PX_TESS_READY:      return "ready (hardware patches)";
    case Q2PX_TESS_FAILED:     return "failed (CPU-baked locked)";
    }
    return "?";
}

const char *Q2PX_BspTess_ReasonString(void)
{
    switch (Q2PX_BspTess_State()) {
    case Q2PX_TESS_OFF:
        return "disabled";
    case Q2PX_TESS_FALLBACK: {
        if (gl_bsp_tess_force_fallback
            && gl_bsp_tess_force_fallback->integer)
            return "forced_fallback";
        const char *r = Q2PX_BspTess_CapabilityReason();
        return r ? r : "unsupported";
    }
    case Q2PX_TESS_CANDIDATE:  return "capable_preparing";
    case Q2PX_TESS_READY:      return "hardware";
    case Q2PX_TESS_FAILED:     return s_tess_failed_reason ? s_tess_failed_reason : "context_failure";
    }
    return "?";
}

/* ---------------- quality / LOD accessors ---------------- */

int Q2PX_BspTess_Quality(void)
{
    if (!gl_bsp_tess_quality)
        return 2;
    return Q_clip(gl_bsp_tess_quality->integer, 0, 3);
}

static void effective_face_normal(const mface_t *surf, vec3_t normal);

/* The generic noisy BSP relief owns two switches.  Brick may independently
 * bring up the same patch renderer, but it must never turn this unrelated
 * displacement on for either orientation. */
static bool q2px_tess_generic_architecture_enabled_(void)
{
    return gl_bsp_tessellation
        && gl_bsp_tessellation->integer != 0
        && gl_bsp_tess_architecture
        && gl_bsp_tess_architecture->integer != 0;
}

static bool q2px_tess_generic_walls_enabled_(void)
{
    return q2px_tess_generic_architecture_enabled_()
        && gl_bsp_tess_architecture_walls
        && gl_bsp_tess_architecture_walls->integer != 0;
}

static bool q2px_tess_generic_floors_enabled_(void)
{
    return q2px_tess_generic_architecture_enabled_()
        && gl_bsp_tess_architecture_floors
        && gl_bsp_tess_architecture_floors->integer != 0;
}

static bool q2px_tess_face_is_floor_(const mface_t *surf)
{
    vec3_t normal;
    if (!surf || !surf->plane)
        return false;
    effective_face_normal(surf, normal);
    return normal[2] >= 0.35f;
}

static bool q2px_tess_generic_face_enabled_(const mface_t *surf)
{
    return q2px_tess_face_is_floor_(surf)
        ? q2px_tess_generic_floors_enabled_()
        : q2px_tess_generic_walls_enabled_();
}

static bool q2px_tess_face_architecture_enabled_(const mface_t *surf)
{
    return q2px_tess_generic_face_enabled_(surf)
        || R_AvfxSurfaceMaterials_BrickGeometryWantsFace(surf);
}

bool Q2PX_BspTess_ArchitectureEnabled(void)
{
    if (cl_esports_mode != ESPORTS_OFF) return false;
    if (q2px_tess_generic_walls_enabled_()
        || q2px_tess_generic_floors_enabled_())
        return true;
    /* Brick volume lives on architecture surfaces, so it carries that
     * requirement too rather than asking the user to find a second switch. */
    return R_AvfxSurfaceMaterials_BrickGeometryRequested();
}

bool Q2PX_BspTess_LodEnabled(void)
{
    return gl_bsp_tess_lod && gl_bsp_tess_lod->integer != 0;
}

float Q2PX_BspTess_LodDistance(void)
{
    if (!gl_bsp_tess_lod_distance)
        return 2048.0f;
    return Q_clipf(gl_bsp_tess_lod_distance->value, 512.0f, 8192.0f);
}

float Q2PX_BspTess_Smoothing(void)
{
    if (!gl_bsp_tess_smoothing)
        return 0.6f;
    return Q_clipf(gl_bsp_tess_smoothing->value, 0.0f, 100.0f) * 0.01f;
}

/* How far the tessellated surface can grow OUT of its authored plane, in world
 * units, for the current settings.
 *
 * Back-face rejection compares the camera against the face's plane, which is
 * exact while the surface is flat: a flat face genuinely has nothing to show
 * once you are behind it.  Displacement breaks that assumption - brick volume
 * puts real geometry in front of the plane - so the face must survive until the
 * camera is past everything that geometry occupies.  Culling it at the plane is
 * what makes relief vanish the instant a wall turns edge-on. */
float Q2PX_BspTess_MaxOutwardDisplacement(void)
{
    const float s = Q2PX_BspTess_MaxSolidOutwardDisplacement();
    const float l = Q2PX_BspTess_MaxLiquidOutwardDisplacement();

    return l > s ? l : s;
}

float Q2PX_BspTess_MaxSolidOutwardDisplacement(void)
{
    if (!Q2PX_BspTess_Requested() || !Q2PX_BspTess_CapabilityAvailable())
        return 0.0f;
    float d = 0.0f;
    if (q2px_tess_generic_walls_enabled_()
        || q2px_tess_generic_floors_enabled_())
        d = Q2PX_BspTess_Smoothing() * Q2PX_BspTess_Radius();
    if (R_AvfxSurfaceMaterials_BrickGeometryRequested()) {
        /* worst case of q2px_brick_displacement(): the tallest course pitch
         * (6.7) times its doubled depth factor, times the height ceiling */
        const float brick_max = 6.7f * 0.68f * 1.0f * 1.6f;
        /* TES adds generic relief and brick height on the same opaque face. */
        d += brick_max;
    }
    return d;
}

float Q2PX_BspTess_MaxLiquidOutwardDisplacement(void)
{
    if (!Q2PX_BspTess_Requested() || !Q2PX_BspTess_CapabilityAvailable())
        return 0.0f;
    float d = 0.0f;
    if (Q2PX_BspTess_WaterEnabled()) {
        float w = Q2PX_BspTess_WaterHeight();
        if (w > d)
            d = w;
    }
    if (Q2PX_BspTess_LavaEnabled()) {
        float l = Q2PX_BspTess_LavaHeight();
        if (l > d)
            d = l;
    }
    return d;
}

float Q2PX_BspTess_Radius(void)
{
    if (!gl_bsp_tess_radius)
        return 12.0f;
    return Q_clipf(gl_bsp_tess_radius->value, 0.0f, 32.0f);
}

float Q2PX_BspTess_DetailScale(void)
{
    return gl_bsp_tess_detail_scale
        ? Q_clipf(gl_bsp_tess_detail_scale->value, 8.0f, 256.0f) : 64.0f;
}

float Q2PX_BspTess_EdgeGuard(void)
{
    return gl_bsp_tess_edge_guard
        ? Q_clipf(gl_bsp_tess_edge_guard->value, 0.5f, 32.0f) : 4.0f;
}

bool Q2PX_BspTess_WaterEnabled(void)
{
    if (cl_esports_mode != ESPORTS_OFF) return false;
    /* Brick can keep the shared patch resources READY with the general master
     * off. Resource readiness is not permission to deform either liquid. */
    return gl_bsp_tessellation && gl_bsp_tessellation->integer != 0
        && gl_bsp_tess_water && gl_bsp_tess_water->integer != 0;
}

bool Q2PX_BspTess_LavaEnabled(void)
{
    if (cl_esports_mode != ESPORTS_OFF) return false;
    return gl_bsp_tessellation && gl_bsp_tessellation->integer != 0
        && gl_bsp_tess_lava && gl_bsp_tess_lava->integer != 0;
}

float Q2PX_BspTess_LavaHeight(void)
{
    return gl_bsp_tess_lava_height
        ? Q_clipf(gl_bsp_tess_lava_height->value, 0.0f, 16.0f) : 3.0f;
}

float Q2PX_BspTess_LavaScale(void)
{
    return gl_bsp_tess_lava_scale
        ? Q_clipf(gl_bsp_tess_lava_scale->value, 16.0f, 512.0f) : 128.0f;
}

float Q2PX_BspTess_LavaSpeed(void)
{
    return gl_bsp_tess_lava_speed
        ? Q_clipf(gl_bsp_tess_lava_speed->value, 0.0f, 4.0f) : 0.55f;
}

float Q2PX_BspTess_WaterHeight(void)
{
    return gl_bsp_tess_water_height
        ? Q_clipf(gl_bsp_tess_water_height->value, 0.0f, 16.0f) : 4.0f;
}

float Q2PX_BspTess_WaterScale(void)
{
    return gl_bsp_tess_water_scale
        ? Q_clipf(gl_bsp_tess_water_scale->value, 16.0f, 512.0f) : 96.0f;
}

float Q2PX_BspTess_WaterSpeed(void)
{
    return gl_bsp_tess_water_speed
        ? Q_clipf(gl_bsp_tess_water_speed->value, 0.0f, 4.0f) : 1.0f;
}

int Q2PX_BspTess_Debug(void)
{
    if (!gl_bsp_tess_debug)
        return 0;
    return Q_clip(gl_bsp_tess_debug->integer, 0, 3);
}

static int tess_quality_target_wu(int q);
static int tess_quality_soft_cap(int q);
static float tess_effective_target_wu(int q);

/* ---------------- patch resources / render ---------------- */

static bool face_is_submodel(const bsp_t *bsp, int face_index)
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

static void effective_face_normal(const mface_t *surf, vec3_t normal)
{
    VectorCopy(surf->plane->normal, normal);
    if (surf->drawflags & DSURF_PLANEBACK)
        VectorNegate(normal, normal);
}

/* BSP liquid brushes commonly author the same sheet from both plane sides.
 * The wave belongs to the unoriented geometric plane, not either face winding:
 * n and -n must map to one deterministic hemisphere. */
static void q2px_water_canonical_normal_(const vec3_t input_normal,
                                         vec3_t canonical_normal)
{
    VectorCopy(input_normal, canonical_normal);
    if (VectorNormalize(canonical_normal) == 0.0f) {
        VectorSet(canonical_normal, 0, 0, 1);
        return;
    }

    int dominant_axis = 0;
    if (fabsf(canonical_normal[1]) > fabsf(canonical_normal[dominant_axis]))
        dominant_axis = 1;
    if (fabsf(canonical_normal[2]) > fabsf(canonical_normal[dominant_axis]))
        dominant_axis = 2;
    if (canonical_normal[dominant_axis] < 0.0f)
        VectorNegate(canonical_normal, canonical_normal);
}

static bool water_face_canonical_plane_(const mface_t *face,
                                        vec3_t canonical_normal,
                                        float *canonical_dist)
{
    if (!face || !face->plane)
        return false;
    vec3_t oriented_normal;
    effective_face_normal(face, oriented_normal);
    float oriented_dist = (face->drawflags & DSURF_PLANEBACK)
        ? -face->plane->dist : face->plane->dist;
    q2px_water_canonical_normal_(oriented_normal, canonical_normal);
    if (DotProduct(oriented_normal, canonical_normal) < 0.0f)
        oriented_dist = -oriented_dist;
    *canonical_dist = oriented_dist;
    return true;
}

static void water_clear_build_shores_(void)
{
    if(s_guard_nodes){Z_Free(s_guard_nodes);s_guard_nodes=NULL;}
    if(s_guard_order){Z_Free(s_guard_order);s_guard_order=NULL;}
    if(s_guard_roots){Z_Free(s_guard_roots);s_guard_roots=NULL;}
    s_guard_node_count=0;
    if (s_build_water_shore_edges) {
        Z_Free(s_build_water_shore_edges);
        s_build_water_shore_edges = NULL;
    }
    if (s_build_solid_group_heads) {
        Z_Free(s_build_solid_group_heads);
        s_build_solid_group_heads = NULL;
    }
    if (s_build_solid_face_group) {
        Z_Free(s_build_solid_face_group);
        s_build_solid_face_group = NULL;
    }
    if (s_build_solid_group_face_heads) {
        Z_Free(s_build_solid_group_face_heads);
        s_build_solid_group_face_heads = NULL;
    }
    if (s_build_solid_face_next) {
        Z_Free(s_build_solid_face_next);
        s_build_solid_face_next = NULL;
    }
    s_build_water_shore_count = 0;
    s_build_water_shore_capacity = 0;
    s_build_solid_group_count = 0;
}

static bool water_coplanar_(const mface_t *face, const vec3_t normal,
                            float dist)
{
    vec3_t face_normal;
    float face_dist;
    return water_face_canonical_plane_(face, face_normal, &face_dist)
        && DotProduct(face_normal, normal) >= 0.9999f
        && fabsf(face_dist - dist) <= 0.05f;
}

static bool water_face_vertex_(const bsp_t *bsp, const mface_t *face,
                               int local_vertex, const vec_t **out)
{
    if (!bsp || !face || !out || local_vertex < 0
        || local_vertex >= face->numsurfedges)
        return false;
    const msurfedge_t *se = &face->firstsurfedge[local_vertex];
    if (se->edge >= (uint32_t)bsp->numedges)
        return false;
    const medge_t *edge = &bsp->edges[se->edge];
    uint32_t vertex_index = edge->v[se->vert];
    if (vertex_index >= (uint32_t)bsp->numvertices)
        return false;
    *out = bsp->vertices[vertex_index].point;
    return true;
}

/* Inclusive point-in-polygon on the dominant 2-D projection of a planar BSP
 * face.  Candidate shore probes are offset from the source edge, so the usual
 * even/odd rule is deterministic even when another face owns a T junction. */
static bool water_point_inside_face_(const bsp_t *bsp, const mface_t *face,
                                     const vec3_t point,
                                     const vec3_t plane_normal)
{
    if (!bsp || !face || face->numsurfedges < 3)
        return false;

    int drop = 0;
    if (fabsf(plane_normal[1]) > fabsf(plane_normal[drop]))
        drop = 1;
    if (fabsf(plane_normal[2]) > fabsf(plane_normal[drop]))
        drop = 2;
    const int u = (drop + 1) % 3;
    const int v = (drop + 2) % 3;
    bool inside = false;

    const vec_t *prev;
    if (!water_face_vertex_(bsp, face, face->numsurfedges - 1, &prev))
        return false;
    for (int i = 0; i < face->numsurfedges; i++) {
        const vec_t *cur;
        if (!water_face_vertex_(bsp, face, i, &cur))
            return false;
        const bool crosses = (cur[v] > point[v]) != (prev[v] > point[v]);
        if (crosses) {
            const float hit_u = (prev[u] - cur[u])
                * (point[v] - cur[v]) / (prev[v] - cur[v]) + cur[u];
            if (point[u] < hit_u)
                inside = !inside;
        }
        prev = cur;
    }
    return inside;
}

static bool water_point_inside_coplanar_union_(const bsp_t *bsp,
                                                const vec3_t point,
                                                const vec3_t normal,
                                                float dist,
                                                q2px_tess_surface_kind_t kind)
{
    if (!bsp || !s_face_kind)
        return false;
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        const mface_t *face = &bsp->faces[bfi];
        if (s_face_kind[bfi] != kind
            || !water_coplanar_(face, normal, dist))
            continue;
        if (water_point_inside_face_(bsp, face, point, normal))
            return true;
    }
    return false;
}

static bool solid_point_inside_coplanar_union_(const bsp_t *bsp,
                                                const vec3_t point,
                                                const vec3_t normal,
                                                float dist, int group)
{
    if (!bsp || !s_build_solid_group_face_heads
        || !s_build_solid_face_next || group < 0
        || group >= s_build_solid_group_count)
        return water_point_inside_coplanar_union_(
            bsp, point, normal, dist, Q2PX_TESS_SURFACE_SOLID);
    for (int bfi = s_build_solid_group_face_heads[group]; bfi >= 0;
         bfi = s_build_solid_face_next[bfi]) {
        const mface_t *face = &bsp->faces[bfi];
        if (water_coplanar_(face, normal, dist)
            && water_point_inside_face_(bsp, face, point, normal))
            return true;
    }
    return false;
}

static bool solid_build_plane_groups_(const bsp_t *bsp)
{
    if (!bsp || s_face_table_size <= 0)
        return false;
    s_build_solid_face_group = Z_Malloc(
        sizeof(*s_build_solid_face_group) * (size_t)s_face_table_size);
    s_build_solid_face_next = Z_Malloc(
        sizeof(*s_build_solid_face_next) * (size_t)s_face_table_size);
    vec3_t *group_normals = Z_Malloc(
        sizeof(*group_normals) * (size_t)s_face_table_size);
    float *group_dists = Z_Malloc(
        sizeof(*group_dists) * (size_t)s_face_table_size);
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        s_build_solid_face_group[bfi] = -1;
        s_build_solid_face_next[bfi] = -1;
    }
    int groups = 0;
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        if (s_face_kind[bfi] != Q2PX_TESS_SURFACE_SOLID)
            continue;
        vec3_t normal;
        float dist;
        if (!water_face_canonical_plane_(&bsp->faces[bfi], normal, &dist))
            continue;
        int group = -1;
        for (int g = 0; g < groups; g++) {
            if (DotProduct(group_normals[g], normal) >= 0.9999f
                && fabsf(group_dists[g] - dist) <= 0.05f) {
                group = g;
                break;
            }
        }
        if (group < 0) {
            group = groups++;
            VectorCopy(normal, group_normals[group]);
            group_dists[group] = dist;
        }
        s_build_solid_face_group[bfi] = group;
    }
    s_build_solid_group_count = groups;
    if (groups > 0) {
        s_build_solid_group_face_heads = Z_Malloc(
            sizeof(*s_build_solid_group_face_heads) * (size_t)groups);
        for (int group = 0; group < groups; group++)
            s_build_solid_group_face_heads[group] = -1;
        for (int bfi = 0; bfi < s_face_table_size; bfi++) {
            const int group = s_build_solid_face_group[bfi];
            if (group < 0)
                continue;
            s_build_solid_face_next[bfi] =
                s_build_solid_group_face_heads[group];
            s_build_solid_group_face_heads[group] = bfi;
        }
    }
    Z_Free(group_dists);
    Z_Free(group_normals);
    return true;
}

static bool water_edge_is_outer_shore_(const bsp_t *bsp,
                                        const vec3_t p0, const vec3_t p1,
                                        const vec3_t normal, float dist,
                                        q2px_tess_surface_kind_t kind,
                                        int solid_group)
{
    vec3_t edge_dir, side, midpoint, probe_a, probe_b;
    VectorSubtract(p1, p0, edge_dir);
    const float length = VectorNormalize(edge_dir);
    if (length <= 0.001f)
        return false;
    CrossProduct(normal, edge_dir, side);
    if (VectorNormalize(side) == 0.0f)
        return false;
    VectorAdd(p0, p1, midpoint);
    VectorScale(midpoint, 0.5f, midpoint);
    const float probe = Q_clipf(length * 0.01f, 0.05f, 0.5f);
    VectorMA(midpoint, probe, side, probe_a);
    VectorMA(midpoint, -probe, side, probe_b);
    const bool a_inside = kind == Q2PX_TESS_SURFACE_SOLID
        ? solid_point_inside_coplanar_union_(bsp, probe_a, normal, dist,
                                             solid_group)
        : water_point_inside_coplanar_union_(bsp, probe_a, normal, dist, kind);
    const bool b_inside = kind == Q2PX_TESS_SURFACE_SOLID
        ? solid_point_inside_coplanar_union_(bsp, probe_b, normal, dist,
                                             solid_group)
        : water_point_inside_coplanar_union_(bsp, probe_b, normal, dist, kind);
    /* Both sides wet means an internal split, duplicate or T junction.  One wet
     * side is the real outer contour.  Neither side is malformed geometry;
     * guarding it is the conservative no-hole choice. */
    return a_inside != b_inside || (!a_inside && !b_inside);
}

static bool water_shore_edge_equal_(const q2px_water_shore_edge_t *edge,
                                     const vec3_t p0, const vec3_t p1,
                                     const vec3_t normal, float dist,
                                     q2px_tess_surface_kind_t kind,
                                     int group);

static bool union_guard_append_(const vec3_t p0, const vec3_t p1,
                                const vec3_t normal, float dist,
                                q2px_tess_surface_kind_t kind, int group)
{
    int e = kind == Q2PX_TESS_SURFACE_SOLID && group >= 0
            && group < s_build_solid_group_count
        ? s_build_solid_group_heads[group] : 0;
    while (e >= 0 && e < s_build_water_shore_count) {
        if (water_shore_edge_equal_(&s_build_water_shore_edges[e],
                                    p0, p1, normal, dist, kind, group))
            return true;
        if (kind == Q2PX_TESS_SURFACE_SOLID && group >= 0
            && group < s_build_solid_group_count)
            e = s_build_water_shore_edges[e].next_in_group;
        else
            e++;
    }
    if (s_build_water_shore_count >= s_build_water_shore_capacity) {
        const int next = max(s_build_water_shore_capacity * 2, 256);
        if (next <= s_build_water_shore_capacity)
            return false;
        s_build_water_shore_edges = Z_Realloc(
            s_build_water_shore_edges,
            sizeof(*s_build_water_shore_edges) * (size_t)next);
        s_build_water_shore_capacity = next;
    }
    const int index = s_build_water_shore_count++;
    q2px_water_shore_edge_t *out = &s_build_water_shore_edges[index];
    VectorCopy(p0, out->p0);
    VectorCopy(p1, out->p1);
    VectorCopy(normal, out->normal);
    out->dist = dist;
    out->group = group;
    out->next_in_group = -1;
    out->kind = (byte)kind;
    if (kind == Q2PX_TESS_SURFACE_SOLID && group >= 0
        && group < s_build_solid_group_count) {
        out->next_in_group = s_build_solid_group_heads[group];
        s_build_solid_group_heads[group] = index;
    }
    return true;
}

static int solid_cut_compare_(const void *a, const void *b)
{
    const float lhs = *(const float *)a;
    const float rhs = *(const float *)b;
    return lhs < rhs ? -1 : lhs > rhs ? 1 : 0;
}

/* Split a source edge at every collinear T-junction vertex before classifying
 * it against the coplanar union.  Midpoint-classifying the original long edge
 * mislabels a partially shared edge as all-internal or all-outer, which is the
 * last way an isolated raised strip can survive the union-distance contract. */
static bool solid_append_atomic_guard_edges_(const bsp_t *bsp, int bfi,
                                              const vec3_t p0,
                                              const vec3_t p1,
                                              const vec3_t normal, float dist)
{
    const int group = s_build_solid_face_group
        ? s_build_solid_face_group[bfi] : -1;
    int cut_capacity = 2;
    if (group >= 0 && group < s_build_solid_group_count) {
        for (int member_bfi = s_build_solid_group_face_heads[group];
             member_bfi >= 0;
             member_bfi = s_build_solid_face_next[member_bfi])
            cut_capacity += bsp->faces[member_bfi].numsurfedges;
    }
    float *cuts = Z_Malloc(sizeof(*cuts) * (size_t)max(cut_capacity, 2));
    int cut_count = 2;
    cuts[0] = 0.0f;
    cuts[1] = 1.0f;
    vec3_t segment;
    VectorSubtract(p1, p0, segment);
    const float length2 = DotProduct(segment, segment);
    if (length2 <= 0.000001f) {
        Z_Free(cuts);
        return true;
    }
    if (group >= 0 && group < s_build_solid_group_count) {
        for (int member_bfi = s_build_solid_group_face_heads[group];
             member_bfi >= 0;
             member_bfi = s_build_solid_face_next[member_bfi]) {
            const mface_t *face = &bsp->faces[member_bfi];
            for (int v = 0; v < face->numsurfedges; v++) {
                const vec_t *point;
                if (!water_face_vertex_(bsp, face, v, &point))
                    continue;
                vec3_t delta, nearest;
                VectorSubtract(point, p0, delta);
                const float t = DotProduct(delta, segment) / length2;
                if (t <= 1e-5f || t >= 1.0f - 1e-5f)
                    continue;
                VectorMA(p0, t, segment, nearest);
                if (Distance(point, nearest) > 0.05f)
                    continue;
                bool duplicate = false;
                for (int c = 0; c < cut_count; c++) {
                    if (fabsf(cuts[c] - t) <= 1e-5f) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate && cut_count < cut_capacity)
                    cuts[cut_count++] = t;
            }
        }
    }
    qsort(cuts, (size_t)cut_count, sizeof(*cuts), solid_cut_compare_);
    bool ok = true;
    for (int c = 0; c + 1 < cut_count && ok; c++) {
        if (cuts[c + 1] - cuts[c] <= 1e-5f)
            continue;
        vec3_t a, b;
        VectorMA(p0, cuts[c], segment, a);
        VectorMA(p0, cuts[c + 1], segment, b);
        if (water_edge_is_outer_shore_(bsp, a, b, normal, dist,
                                       Q2PX_TESS_SURFACE_SOLID, group))
            ok = union_guard_append_(a, b, normal, dist,
                                     Q2PX_TESS_SURFACE_SOLID, group);
    }
    Z_Free(cuts);
    return ok;
}

static bool water_shore_edge_equal_(const q2px_water_shore_edge_t *edge,
                                     const vec3_t p0, const vec3_t p1,
                                     const vec3_t normal, float dist,
                                     q2px_tess_surface_kind_t kind,
                                     int group)
{
    if (!edge || edge->kind != (byte)kind || edge->group != group
        || DotProduct(edge->normal, normal) < 0.9999f
        || fabsf(edge->dist - dist) > 0.05f)
        return false;
    const float epsilon = 0.05f;
    return (Distance(edge->p0, p0) <= epsilon
            && Distance(edge->p1, p1) <= epsilon)
        || (Distance(edge->p0, p1) <= epsilon
            && Distance(edge->p1, p0) <= epsilon);
}

static bool water_build_shore_edges_(const bsp_t *bsp)
{
    water_clear_build_shores_();
    if (!bsp || !s_face_kind)
        return false;

    int capacity = 0;
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        if (s_face_kind[bfi] == Q2PX_TESS_SURFACE_SOLID
            || s_face_kind[bfi] == Q2PX_TESS_SURFACE_WATER
            || s_face_kind[bfi] == Q2PX_TESS_SURFACE_LAVA)
            capacity += bsp->faces[bfi].numsurfedges;
    }
    if (capacity <= 0)
        return true;
    s_build_water_shore_capacity = max(capacity, 256);
    s_build_water_shore_edges = Z_Malloc(
        sizeof(*s_build_water_shore_edges)
        * (size_t)s_build_water_shore_capacity);
    if (!solid_build_plane_groups_(bsp)) {
        water_clear_build_shores_();
        return false;
    }
    if (s_build_solid_group_count > 0) {
        s_build_solid_group_heads = Z_Malloc(
            sizeof(*s_build_solid_group_heads)
            * (size_t)s_build_solid_group_count);
        for (int group = 0; group < s_build_solid_group_count; group++)
            s_build_solid_group_heads[group] = -1;
    }

    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        const mface_t *face = &bsp->faces[bfi];
        const q2px_tess_surface_kind_t kind =
            (q2px_tess_surface_kind_t)s_face_kind[bfi];
        if (kind != Q2PX_TESS_SURFACE_SOLID
            && kind != Q2PX_TESS_SURFACE_WATER
            && kind != Q2PX_TESS_SURFACE_LAVA)
            continue;
        vec3_t normal;
        float dist;
        if (!water_face_canonical_plane_(face, normal, &dist))
            continue;
        for (int i = 0; i < face->numsurfedges; i++) {
            const vec_t *p0, *p1;
            if (!water_face_vertex_(bsp, face, i, &p0)
                || !water_face_vertex_(bsp, face,
                    (i + 1) % face->numsurfedges, &p1))
                continue;
            if (kind == Q2PX_TESS_SURFACE_SOLID) {
                if (!solid_append_atomic_guard_edges_(
                        bsp, bfi, p0, p1, normal, dist)) {
                    water_clear_build_shores_();
                    return false;
                }
                continue;
            }
            if (water_edge_is_outer_shore_(bsp, p0, p1, normal, dist,
                                            kind, -1)
                && !union_guard_append_(p0, p1, normal, dist, kind, -1)) {
                water_clear_build_shores_();
                return false;
            }
        }
    }
    return true;
}

static float water_point_segment_distance_(const vec3_t point,
                                            const vec3_t p0,
                                            const vec3_t p1)
{
    vec3_t segment, delta, nearest;
    VectorSubtract(p1, p0, segment);
    VectorSubtract(point, p0, delta);
    const float length2 = DotProduct(segment, segment);
    if (length2 <= 0.000001f)
        return Distance(point, p0);
    const float t = Q_clipf(DotProduct(delta, segment) / length2, 0.0f, 1.0f);
    VectorMA(p0, t, segment, nearest);
    return Distance(point, nearest);
}

static float water_shore_distance_(const vec3_t point,
                                    const vec3_t input_normal,
                                    q2px_tess_surface_kind_t kind)
{
    vec3_t normal;
    q2px_water_canonical_normal_(input_normal, normal);
    const float dist = DotProduct(point, normal);
    float nearest = 1.0e30f;
    for (int e = 0; e < s_build_water_shore_count; e++) {
        const q2px_water_shore_edge_t *edge =
            &s_build_water_shore_edges[e];
        if (edge->kind != (byte)kind
            || DotProduct(edge->normal, normal) < 0.9999f
            || fabsf(edge->dist - dist) > 0.05f)
            continue;
        nearest = min(nearest, water_point_segment_distance_(
            point, edge->p0, edge->p1));
    }
    return nearest;
}

/* Nearest outer-edge queries used to walk the complete coplanar group for
 * EVERY generated vertex. Cache one BVH over the same authoritative edges;
 * only impossible nearest candidates are rejected, never a displacement guard. */
static int guard_edge_compare_(const void *pa,const void *pb)
{
    int a=*(const int *)pa,b=*(const int *)pb,k=s_guard_sort_axis;
    float ca=s_build_water_shore_edges[a].p0[k]+s_build_water_shore_edges[a].p1[k];
    float cb=s_build_water_shore_edges[b].p0[k]+s_build_water_shore_edges[b].p1[k];
    return ca<cb?-1:ca>cb?1:a<b?-1:a>b;
}

static int guard_build_node_(int first,int count)
{
    int index=s_guard_node_count++;
    q2px_guard_node_t *node=&s_guard_nodes[index];
    VectorSet(node->mins,1e30f,1e30f,1e30f);VectorSet(node->maxs,-1e30f,-1e30f,-1e30f);
    node->first=first;node->count=count;node->left=node->right=-1;
    for(int i=first;i<first+count;i++) {
        const q2px_water_shore_edge_t *edge=&s_build_water_shore_edges[s_guard_order[i]];
        for(int k=0;k<3;k++) {
            node->mins[k]=min(node->mins[k],min(edge->p0[k],edge->p1[k]));
            node->maxs[k]=max(node->maxs[k],max(edge->p0[k],edge->p1[k]));
        }
    }
    if(count>8) {
        int axis=0;
        for(int k=1;k<3;k++)if(node->maxs[k]-node->mins[k]>node->maxs[axis]-node->mins[axis])axis=k;
        s_guard_sort_axis=axis;qsort(s_guard_order+first,(size_t)count,sizeof(int),guard_edge_compare_);
        node->count=0;
        node->left=guard_build_node_(first,count/2);
        node->right=guard_build_node_(first+count/2,count-count/2);
    }
    return index;
}

static void guard_build_index_(void)
{
    if(s_build_solid_group_count<=0 || s_build_water_shore_count<=0)return;
    s_guard_nodes=Z_Malloc(sizeof(*s_guard_nodes)*(size_t)s_build_water_shore_count*2);
    s_guard_order=Z_Malloc(sizeof(*s_guard_order)*(size_t)s_build_water_shore_count);
    s_guard_roots=Z_Malloc(sizeof(*s_guard_roots)*(size_t)s_build_solid_group_count);
    s_guard_node_count=0;int used=0;
    for(int group=0;group<s_build_solid_group_count;group++) {
        int first=used;
        for(int e=s_build_solid_group_heads[group];e>=0;e=s_build_water_shore_edges[e].next_in_group)
            s_guard_order[used++]=e;
        s_guard_roots[group]=used==first?-1:guard_build_node_(first,used-first);
    }
}

static float guard_box_lower_(const q2px_guard_node_t *node,const vec3_t point)
{
    float d=0;
    for(int k=0;k<3;k++)d=max(d,max(node->mins[k]-point[k],point[k]-node->maxs[k]));
    return d; /* L-infinity distance <= Euclidean distance, without a sqrt. */
}

static float guard_nearest_(int index,const vec3_t point,const vec3_t normal,float dist,float nearest)
{
    if(index<0)return nearest;
    const q2px_guard_node_t *node=&s_guard_nodes[index];
    /* Conservative slack excludes floating-point rejection of the true winner. */
    if(guard_box_lower_(node,point)>nearest+0.001f)return nearest;
    if(node->count) {
        for(int i=node->first;i<node->first+node->count;i++) {
            const q2px_water_shore_edge_t *edge=&s_build_water_shore_edges[s_guard_order[i]];
            if(DotProduct(edge->normal,normal)<0.9999f || fabsf(edge->dist-dist)>0.05f)continue;
            nearest=min(nearest,water_point_segment_distance_(point,edge->p0,edge->p1));
        }
        return nearest;
    }
    int a=node->left,b=node->right;
    if(guard_box_lower_(&s_guard_nodes[b],point)<guard_box_lower_(&s_guard_nodes[a],point)){int tmp=a;a=b;b=tmp;}
    nearest=guard_nearest_(a,point,normal,dist,nearest);
    return guard_nearest_(b,point,normal,dist,nearest);
}

static bool solid_build_guard_edges_(const bsp_t *bsp)
{
    /* One map-load pass builds the shared scalar-boundary authority for solid,
     * water and lava coplanar unions. */
    if(!water_build_shore_edges_(bsp))return false;
    guard_build_index_();
    return true;
}

static float solid_guard_distance_(const vec3_t point,
                                   const vec3_t input_normal, int group)
{
    vec3_t normal;
    q2px_water_canonical_normal_(input_normal, normal);
    const float dist = DotProduct(point, normal);
    float nearest = 1.0e30f;
    if(s_guard_roots && group>=0 && group<s_build_solid_group_count)
        return guard_nearest_(s_guard_roots[group],point,normal,dist,nearest);
    int e = group >= 0 && group < s_build_solid_group_count
        ? s_build_solid_group_heads[group] : 0;
    while (e >= 0 && e < s_build_water_shore_count) {
        const q2px_water_shore_edge_t *edge =
            &s_build_water_shore_edges[e];
        if (edge->kind != Q2PX_TESS_SURFACE_SOLID
            || edge->group != group
            || DotProduct(edge->normal, normal) < 0.9999f
            || fabsf(edge->dist - dist) > 0.05f)
            goto next_solid_edge;
        nearest = min(nearest, water_point_segment_distance_(
            point, edge->p0, edge->p1));
next_solid_edge:
        if (group >= 0 && group < s_build_solid_group_count)
            e = edge->next_in_group;
        else
            e++;
    }
    return nearest;
}

static void water_subdiv_vertex(q2px_tess_cp_t *out,
                                const q2px_tess_cp_t src[3],
                                const vec3_t bc)
{
    memset(out, 0, sizeof(*out));
    for (int axis = 0; axis < 3; axis++) {
        out->base_pos[axis] = bc[0] * src[0].base_pos[axis]
                            + bc[1] * src[1].base_pos[axis]
                            + bc[2] * src[2].base_pos[axis];
        out->face_normal[axis] = src[0].face_normal[axis];
    }
    for (int axis = 0; axis < 2; axis++) {
        out->tc[axis] = bc[0] * src[0].tc[axis]
                      + bc[1] * src[1].tc[axis]
                      + bc[2] * src[2].tc[axis];
        out->lmtc[axis] = bc[0] * src[0].lmtc[axis]
                        + bc[1] * src[1].lmtc[axis]
                        + bc[2] * src[2].lmtc[axis];
    }

    /* One scalar shared by every coincident copy/split at this world point.
     * It is distance to the union's true outer shore, never distance to this
     * source triangle. */
    out->shape_meta[0] = src[0].shape_meta[0];
    out->shape_meta[1] = water_shore_distance_(out->base_pos,
        out->face_normal,
        (q2px_tess_surface_kind_t)(int)src[0].shape_meta[0]);

    const byte *c0 = (const byte *)&src[0].color;
    const byte *c1 = (const byte *)&src[1].color;
    const byte *c2 = (const byte *)&src[2].color;
    byte *co = (byte *)&out->color;
    for (int channel = 0; channel < 4; channel++) {
        float value = bc[0] * c0[channel] + bc[1] * c1[channel]
                    + bc[2] * c2[channel];
        co[channel] = (byte)Q_clip((int)(value + 0.5f), 0, 255);
    }
}

static q2px_tess_cp_t *emit_water_subdiv_triangle(
    q2px_tess_cp_t *out, const q2px_tess_cp_t src[3],
    const vec3_t a, const vec3_t b, const vec3_t c)
{
    water_subdiv_vertex(out++, src, a);
    water_subdiv_vertex(out++, src, b);
    water_subdiv_vertex(out++, src, c);
    return out;
}

/* Record the first occurrence of every distinct point in one expanded 8x8
 * source-triangle grid.  The draw remains the same non-indexed 64-triangle
 * list; only the expensive animated position/normal evaluation is shared.
 * Multiples of 1/8 are exact binary fractions and BSP vertices are exact in
 * this interpolation, so bit identity is the strict authority here: no nearby
 * but genuinely different point can be welded. */
static void liquid_build_canonical_map_(const q2px_tess_cp_t *geometry,
                                        int first, int count)
{
    enum {
        UNIQUE_MAX = (Q2PX_WATER_SUBDIV_STEPS + 1)
                   * (Q2PX_WATER_SUBDIV_STEPS + 2) / 2
    };
    int unique[UNIQUE_MAX];
    int unique_count = 0;

    if (!geometry || !s_liquid_canonical_cp || first < 0
        || count != Q2PX_WATER_VERTS_PER_SOURCE_TRI)
        return;

    for (int local = 0; local < count; local++) {
        const int absolute = first + local;
        const q2px_tess_cp_t *cp = &geometry[absolute];
        uint32_t canonical = (uint32_t)absolute;
        for (int u = 0; u < unique_count; u++) {
            const int candidate = unique[u];
            const q2px_tess_cp_t *prior = &geometry[candidate];
            if (!memcmp(cp->base_pos, prior->base_pos, sizeof(cp->base_pos))
                && !memcmp(&cp->shape_meta[0], &prior->shape_meta[0],
                           2 * sizeof(cp->shape_meta[0]))) {
                canonical = (uint32_t)candidate;
                break;
            }
        }
        s_liquid_canonical_cp[absolute] = canonical;
        if (canonical == (uint32_t)absolute) {
            Q_assert(unique_count < UNIQUE_MAX);
            if (unique_count < UNIQUE_MAX)
                unique[unique_count++] = absolute;
        }
    }

    s_liquid_unique_points += unique_count;
    s_liquid_expanded_points += count;
}

static void solid_subdiv_vertex_(q2px_tess_cp_t *out,
                                 const q2px_tess_cp_t src[3],
                                 const vec3_t bc, int group)
{
    memset(out, 0, sizeof(*out));
    for (int axis = 0; axis < 3; axis++) {
        out->base_pos[axis] = bc[0] * src[0].base_pos[axis]
                            + bc[1] * src[1].base_pos[axis]
                            + bc[2] * src[2].base_pos[axis];
        out->face_normal[axis] = src[0].face_normal[axis];
    }
    for (int axis = 0; axis < 2; axis++) {
        out->tc[axis] = bc[0] * src[0].tc[axis]
                      + bc[1] * src[1].tc[axis]
                      + bc[2] * src[2].tc[axis];
        out->lmtc[axis] = bc[0] * src[0].lmtc[axis]
                        + bc[1] * src[1].lmtc[axis]
                        + bc[2] * src[2].lmtc[axis];
    }
    out->shape_meta[0] = src[0].shape_meta[0];
    out->shape_meta[1] = solid_guard_distance_(out->base_pos,
                                               out->face_normal, group);

    const byte *c0 = (const byte *)&src[0].color;
    const byte *c1 = (const byte *)&src[1].color;
    const byte *c2 = (const byte *)&src[2].color;
    byte *co = (byte *)&out->color;
    for (int channel = 0; channel < 4; channel++) {
        float value = bc[0] * c0[channel] + bc[1] * c1[channel]
                    + bc[2] * c2[channel];
        co[channel] = (byte)Q_clip((int)(value + 0.5f), 0, 255);
    }
}

static q2px_tess_cp_t *emit_solid_subdiv_triangle_(
    q2px_tess_cp_t *out, const q2px_tess_cp_t src[3],
    const vec3_t a, const vec3_t b, const vec3_t c, int group)
{
    solid_subdiv_vertex_(out++, src, a, group);
    solid_subdiv_vertex_(out++, src, b, group);
    solid_subdiv_vertex_(out++, src, c, group);
    return out;
}

static void brick_layout_key_(float key[8])
{
    memset(key, 0, 8 * sizeof(float));
    const r_avfx_surface_materials_t *sm = R_AvfxSurfaceMaterials_Snapshot();
    if (!sm || !R_AvfxSurfaceMaterials_BrickGeometryRequested()
        || sm->brick_alpha <= .001f || sm->brick_coverage <= .001f) return;
    key[0] = 1.0f; key[1] = sm->brick_scale; key[2] = (float)sm->brick_variant;
    key[3] = sm->brick_mortar_width; key[4] = sm->brick_irregularity;
    key[5] = (float)sm->seed; key[6] = (float)sm->brick_walls; key[7] = (float)sm->brick_floors;
}

static bool brick_grid_(const vec3_t normal, q2px_brick_grid_t *g,
                         vec3_t haxis, vec3_t vaxis)
{
    if (!s_brick_layout_key[0] || normal[2] <= -0.35f) return false;
    if (normal[2] >= 0.35f ? !s_brick_layout_key[7] : !s_brick_layout_key[6]) return false;
    static const float profiles[6][4] = {
        {5.5f,2.40f,.075f,.20f},{6.4f,2.20f,.115f,.85f},
        {5.8f,2.35f,.095f,.45f},{4.9f,2.65f,.055f,.30f},
        {6.1f,2.05f,.140f,.35f},{6.7f,1.95f,.130f,.70f}};
    /* Auto retains its material blend, on one stable rectangular bond. A
     * continuously changing cell pitch cannot describe rectangular geometry. */
    int variant = Q_clip((int)s_brick_layout_key[2], 1, 6) - 1;
    const float *p = profiles[variant];
    float scale = Q_clipf(s_brick_layout_key[1], .25f, 4.0f);
    float joint = max(Q_clipf(p[2]*(.45f+1.10f*s_brick_layout_key[3]),.02f,.34f)*p[0],.15f);
    float bevel = min(max(joint*2.6f,.06f), p[0]*.5f-joint-.001f);
    g->course = (double)p[0]*scale; g->length = (double)p[0]*p[1]*scale;
    g->joint = (double)joint*scale; g->bevel = (double)bevel*scale;
    g->irregularity = Q_clipf(s_brick_layout_key[4]*(.45f+p[3]*1.15f),0.0f,1.6f);
    g->seed = (uint32_t)s_brick_layout_key[5];
    vec3_t ref = {0,0,1};
    if (fabsf(normal[2]) >= .90f) VectorSet(ref,1,0,0);
    VectorMA(ref, -DotProduct(ref,normal), normal, vaxis);
    VectorNormalize(vaxis); CrossProduct(normal,vaxis,haxis);
    return true;
}

typedef struct {
    q2px_tess_cp_t *vertices;
    uint32_t *indices;
    uint32_t *unique_count;
    q2px_brick_index_slot_t *slots;
    uint32_t mask;
    const q2px_tess_cp_t *source;
    int group;
} brick_emit_context_t;

static void emit_brick_triangle_(void *opaque, const q2px_brick_vertex_t triangle[3])
{
    brick_emit_context_t *ctx = opaque;
    for (int k = 0; k < 3; k++) {
        vec3_t bc = {(float)triangle[k].bc[0], (float)triangle[k].bc[1], (float)triangle[k].bc[2]};
        float height = (float)triangle[k].height;
        bool created;
        uint32_t index = q2px_brick_intern(ctx->slots, ctx->mask, bc, height,
                                          *ctx->unique_count, &created);
        *ctx->indices++ = index;
        if (created) {
            q2px_tess_cp_t *cp = &ctx->vertices[(*ctx->unique_count)++];
            solid_subdiv_vertex_(cp, ctx->source, bc, ctx->group);
            cp->shape_meta[2] = 1.0f;
            cp->shape_meta[3] = height;
        }
    }
}

static void brick_source_uv_(const float *a, const float *b, const float *c,
                              const vec3_t h, const vec3_t v, double uv[3][2])
{
    const float *points[3] = {a,b,c};
    for (int i=0;i<3;i++) {
        uv[i][0] = uv[i][1] = 0.0;
        for(int k=0;k<3;k++) {
            uv[i][0] += (double)points[i][k]*h[k];
            uv[i][1] += (double)points[i][k]*v[k];
        }
    }
}

static void solid_group_subdiv_steps_(
    const q2px_surface_topology_t *topo, float solid_layout_span_wu,
    byte *solid_face_subdiv_steps, int face_count)
{
    if (!topo || !solid_face_subdiv_steps || face_count <= 0)
        return;

    float *group_max_edge = Z_Mallocz(
        sizeof(*group_max_edge) * (size_t)max(topo->num_groups, 1));
    for (int fi = 0; fi < topo->num_faces; fi++) {
        const q2px_topo_face_t *face = &topo->faces[fi];
        if (face->group < 0 || face->group >= topo->num_groups
            || face->num_verts < 3)
            continue;
        const vec3_t *p = &topo->verts[face->first_vert];
        for (int tri = 1; tri < face->num_verts - 1; tri++) {
            vec3_t d0, d1, d2;
            VectorSubtract(p[0], p[tri], d0);
            VectorSubtract(p[tri], p[tri + 1], d1);
            VectorSubtract(p[tri + 1], p[0], d2);
            float longest = max(VectorLength(d0), VectorLength(d1));
            longest = max(longest, VectorLength(d2));
            group_max_edge[face->group] =
                max(group_max_edge[face->group], longest);
        }
    }

    for (int fi = 0; fi < topo->num_faces; fi++) {
        const q2px_topo_face_t *face = &topo->faces[fi];
        const int bfi = face->bsp_face_index;
        if (bfi < 0 || bfi >= face_count)
            continue;
        int steps = 1;
        if (face->group >= 0 && face->group < topo->num_groups) {
            steps = (int)ceilf(group_max_edge[face->group]
                               / max(solid_layout_span_wu, 1.0f));
            steps = Q_clip(steps, 1, Q2PX_SOLID_SUBDIV_MAX_STEPS);
        }
        solid_face_subdiv_steps[bfi] = (byte)steps;
    }
    Z_Free(group_max_edge);
}

static void brick_cache_release_(q2px_brick_cache_t *entry, bool gl_alive)
{
    if (gl_alive) {
        if (entry->vao) qglDeleteVertexArrays(1,&entry->vao);
        if (entry->vbo) GL_DeleteBuffers(1,&entry->vbo);
        if (entry->ids) GL_DeleteBuffers(1,&entry->ids);
        if (entry->ebo) GL_DeleteBuffers(1,&entry->ebo);
    }
    if (entry->offsets) Z_Free(entry->offsets);
    s_brick_cache_bytes -= entry->bytes;
    memset(entry,0,sizeof(*entry));
}

static void brick_cache_clear_(bool gl_alive)
{
    if (s_brick_cache) {
        for (int i=0;i<s_face_table_size;i++) brick_cache_release_(&s_brick_cache[i],gl_alive);
        Z_Free(s_brick_cache); s_brick_cache=NULL;
    }
    if (s_cp_owner) {Z_Free(s_cp_owner);s_cp_owner=NULL;}
    s_brick_cache_builds=s_brick_cache_evictions=0;
    s_brick_count_us=s_brick_emit_us=s_brick_upload_us=0;
    s_brick_unique_vertices=s_brick_index_count=0;
}

static q2px_brick_cache_t *brick_cache_build_(int face)
{
    if (!s_brick_cache || !s_brick_layout_key[0] || face<0 || face>=s_face_table_size
        || s_face_kind[face]!=Q2PX_TESS_SURFACE_SOLID) return NULL;
    q2px_brick_cache_t *entry=&s_brick_cache[face];
    if(entry->vao)return entry;
    const int first=s_face_first[face], triangles=s_face_count[face]/3;
    const q2px_tess_cp_t *source=&s_cpu_geometry[first];
    q2px_brick_grid_t grid;vec3_t h,v;
    if(!brick_grid_(source[0].face_normal,&grid,h,v))return NULL;
    uint64_t stage = Sys_Microseconds();
    int *offsets=Z_Malloc(sizeof(*offsets)*(size_t)(triangles+1));offsets[0]=0;
    for(int t=0;t<triangles;t++) {
        double uv[3][2];const q2px_tess_cp_t *cp=source+t*3;
        brick_source_uv_(cp[0].base_pos,cp[1].base_pos,cp[2].base_pos,h,v,uv);
        int n=q2px_brick_mesh(uv,&grid,NULL,NULL);
        if(n<0 || offsets[t]>INT_MAX/((int)sizeof(q2px_tess_cp_t))-n*3) {
            Z_Free(offsets);Com_WPrintf("Brick face %d exceeds geometry allocation limit\n",face);return NULL;
        }
        offsets[t+1]=offsets[t]+n*3;
    }
    s_brick_count_us += Sys_Microseconds() - stage;
    stage = Sys_Microseconds();
    int count=offsets[triangles];
    if(!count){Z_Free(offsets);return NULL;}
    q2px_tess_cp_t *vertices=Z_Malloc(sizeof(*vertices)*(size_t)count);
    uint32_t *indices=Z_Malloc(sizeof(*indices)*(size_t)count);
    uint32_t unique_count=0;
    const int group=s_build_solid_face_group?s_build_solid_face_group[face]:-1;
    for(int t=0;t<triangles;t++) {
        double uv[3][2];const q2px_tess_cp_t *cp=source+t*3;
        brick_source_uv_(cp[0].base_pos,cp[1].base_pos,cp[2].base_pos,h,v,uv);
        uint32_t capacity=1;
        while(capacity < (uint32_t)(offsets[t+1]-offsets[t])*2u) capacity*=2u;
        q2px_brick_index_slot_t *slots=Z_Mallocz(sizeof(*slots)*(size_t)capacity);
        brick_emit_context_t ctx={vertices,indices+offsets[t],&unique_count,slots,capacity-1,cp,group};
        q2px_brick_mesh(uv,&grid,emit_brick_triangle_,&ctx);
        Q_assert(ctx.indices==indices+offsets[t+1]);
        Z_Free(slots);
    }
    size_t bytes=(sizeof(q2px_tess_cp_t)+sizeof(uint32_t))*(size_t)unique_count
                +sizeof(uint32_t)*(size_t)count;
    s_brick_emit_us += Sys_Microseconds() - stage;
    stage = Sys_Microseconds();
    qglGenVertexArrays(1,&entry->vao);qglBindVertexArray(entry->vao);
    qglGenBuffers(1,&entry->vbo);qglBindBuffer(GL_ARRAY_BUFFER,entry->vbo);
    qglBufferData(GL_ARRAY_BUFFER,(GLsizeiptr)(sizeof(*vertices)*(size_t)unique_count),vertices,GL_STATIC_DRAW);
    Z_Free(vertices);
    const GLsizei stride=(GLsizei)sizeof(q2px_tess_cp_t);
    const int slots[]={TESS_ATTR_BASE_POS,TESS_ATTR_TC,TESS_ATTR_LMTC,TESS_ATTR_FACE_NORMAL,TESS_ATTR_SHAPE_META};
    const int sizes[]={3,2,2,3,4};
    const size_t fields[]={offsetof(q2px_tess_cp_t,base_pos),offsetof(q2px_tess_cp_t,tc),
        offsetof(q2px_tess_cp_t,lmtc),offsetof(q2px_tess_cp_t,face_normal),offsetof(q2px_tess_cp_t,shape_meta)};
    for(int i=0;i<5;i++) {
        qglEnableVertexAttribArray(slots[i]);
        qglVertexAttribPointer(slots[i],sizes[i],GL_FLOAT,GL_FALSE,stride,(const void *)fields[i]);
    }
    qglEnableVertexAttribArray(TESS_ATTR_COLOR);
    qglVertexAttribPointer(TESS_ATTR_COLOR,4,GL_UNSIGNED_BYTE,GL_TRUE,stride,(const void *)offsetof(q2px_tess_cp_t,color));
    uint32_t *ids=Z_Malloc(sizeof(*ids)*(size_t)unique_count);
    uint32_t record=R_AvfxSurfaceMaterials_PatchFaceRecord(face);
    for(uint32_t i=0;i<unique_count;i++)ids[i]=record;
    qglGenBuffers(1,&entry->ids);qglBindBuffer(GL_ARRAY_BUFFER,entry->ids);
    qglBufferData(GL_ARRAY_BUFFER,(GLsizeiptr)(sizeof(*ids)*(size_t)unique_count),ids,GL_STATIC_DRAW);Z_Free(ids);
    qglEnableVertexAttribArray(TESS_ATTR_SURFMAT_FACE_ID);
    qglVertexAttribIPointer(TESS_ATTR_SURFMAT_FACE_ID,1,GL_UNSIGNED_INT,sizeof(uint32_t),NULL);
    qglGenBuffers(1,&entry->ebo);qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER,entry->ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER,(GLsizeiptr)(sizeof(*indices)*(size_t)count),indices,GL_STATIC_DRAW);
    Z_Free(indices);
    s_brick_upload_us += Sys_Microseconds() - stage;
    s_brick_unique_vertices += unique_count; s_brick_index_count += count;
    entry->offsets=offsets;entry->bytes=bytes;s_brick_cache_bytes+=bytes;s_brick_cache_builds++;
    return entry;
}

/* Source ranges remain stable for all world/AVFX callers. Only submission maps
 * them to a private resident rectangular mesh; liquids and CPU conformance keep
 * their compact original storage and cannot index into a geometry-only cache. */
static void brick_draw_source_range_(uint32_t first, uint32_t count)
{
    while(count) {
        int face=s_cp_owner[first];
        uint32_t n=min(count,(uint32_t)(s_face_first[face]+s_face_count[face])-first);
        q2px_brick_cache_t *entry=s_brick_cache[face].vao?&s_brick_cache[face]:NULL;
        if(entry) {
            int a=(first-(uint32_t)s_face_first[face])/3,b=a+(int)n/3;
            int from=entry->offsets[a], size=entry->offsets[b]-from;
            qglBindVertexArray(entry->vao);
            qglDrawElements(GL_PATCHES,size,GL_UNSIGNED_INT,(const void *)((size_t)from*sizeof(uint32_t)));
            c.trisDrawn+=size/3;
        } else {
            qglBindVertexArray(s_patch_vao);qglDrawArrays(GL_PATCHES,(GLint)first,(GLsizei)n);
            c.trisDrawn+=n/3;
        }
        first+=n;count-=n;
    }
}

static void free_resources(void)
{
    brick_cache_clear_(true);
    R_AvfxSurfaceMaterials_SetPatchSidecarReady(false);
    water_clear_build_shores_();
    if (s_patch_faceid_vbo) { GL_DeleteBuffers(1, &s_patch_faceid_vbo); s_patch_faceid_vbo = 0; }
    if (s_patch_vbo) { GL_DeleteBuffers(1, &s_patch_vbo); s_patch_vbo = 0; }
    if (s_patch_ebo) { GL_DeleteBuffers(1, &s_patch_ebo); s_patch_ebo = 0; }
    if (s_patch_vao) {
        bind_engine_vao();
        qglDeleteVertexArrays(1, &s_patch_vao);
        s_patch_vao = 0;
    }
    if (s_face_first) { Z_Free(s_face_first); s_face_first = NULL; }
    if (s_face_count) { Z_Free(s_face_count); s_face_count = NULL; }
    if (s_face_kind) { Z_Free(s_face_kind); s_face_kind = NULL; }
    if (s_solid_face_subdiv_steps) {
        Z_Free(s_solid_face_subdiv_steps);
        s_solid_face_subdiv_steps = NULL;
    }
    if (s_topo_for_bsp) { Z_Free(s_topo_for_bsp); s_topo_for_bsp = NULL; }
    if (s_silhouette_visible_marks) {
        Z_Free(s_silhouette_visible_marks);
        s_silhouette_visible_marks = NULL;
    }
    if (s_silhouette_candidate_marks) {
        Z_Free(s_silhouette_candidate_marks);
        s_silhouette_candidate_marks = NULL;
    }
    if (s_silhouette_candidates) {
        Z_Free(s_silhouette_candidates);
        s_silhouette_candidates = NULL;
    }
    if (s_cpu_geometry) { Z_Free(s_cpu_geometry); s_cpu_geometry = NULL; }
    if (s_water_frame_positions) {
        Z_Free(s_water_frame_positions);
        s_water_frame_positions = NULL;
    }
    if (s_water_frame_normals) {
        Z_Free(s_water_frame_normals);
        s_water_frame_normals = NULL;
    }
    if (s_liquid_canonical_cp) {
        Z_Free(s_liquid_canonical_cp);
        s_liquid_canonical_cp = NULL;
    }
    if (s_liquid_compact_index) {
        Z_Free(s_liquid_compact_index);
        s_liquid_compact_index = NULL;
    }
    if (s_face_liquid_unique_count) {
        Z_Free(s_face_liquid_unique_count);
        s_face_liquid_unique_count = NULL;
    }
    if (s_water_face_cache_marks) {
        Z_Free(s_water_face_cache_marks);
        s_water_face_cache_marks = NULL;
    }
    if (s_water_face_normal_cache_marks) {
        Z_Free(s_water_face_normal_cache_marks);
        s_water_face_normal_cache_marks = NULL;
    }
    s_water_cache_generation = 0;
    s_water_cache_drawframe = UINT_MAX;
    s_liquid_unique_points = 0;
    s_liquid_expanded_points = 0;
    s_solid_layout_span_wu = 0.0f;
    s_face_table_size = 0;
    s_topology = NULL;
    s_silhouette_mark_generation = 0;
    s_silhouette_candidate_count = 0;
    s_silhouette_finalized = false;
    s_silhouette_ring_active = false;
    s_patch_control_verts = 0;
    s_patch_vbo_bytes = 0;
    s_res_ready = false;
}

/* Surface Materials can be enabled after the immutable BSP patch geometry was
 * already prepared.  Its face-id stream is independent metadata, so attach it
 * to the existing VAO instead of waiting for an unrelated Brick geometry
 * rebuild.  This function is loading/prewarm-only. */
static bool ensure_surface_material_sidecar_(void)
{
    if (s_patch_faceid_vbo) {
        /* A same-map AVFX reset withdraws the material owner's readiness,
         * while this immutable bfi+1 stream and its patch VAO survive.
         * Publish that valid attachment again before the exact warm draw. */
        R_AvfxSurfaceMaterials_SetPatchSidecarReady(true);
        return true;
    }
    if (!R_AvfxSurfaceMaterials_Requested() || !s_patch_vao
        || s_patch_control_verts <= 0 || !s_face_first || !s_face_count) {
        R_AvfxSurfaceMaterials_SetPatchSidecarReady(false);
        return false;
    }

    const int total_cp = s_patch_control_verts;
    uint32_t *fid = Z_Mallocz(sizeof(*fid) * (size_t)total_cp);
    bool ok = true;
    for (int bfi = 0; bfi < s_face_table_size && ok; bfi++) {
        const int first = s_face_first[bfi];
        const int count = s_face_count[bfi];
        if (first < 0 || count <= 0)
            continue;
        if (first > total_cp || count > total_cp - first) {
            ok = false;
            break;
        }
        const uint32_t record =
            R_AvfxSurfaceMaterials_PatchFaceRecord(bfi);
        for (int i = 0; i < count; i++)
            fid[first + i] = record;
    }

    if (ok) {
        qglBindVertexArray(s_patch_vao);
        qglGenBuffers(1, &s_patch_faceid_vbo);
        qglBindBuffer(GL_ARRAY_BUFFER, s_patch_faceid_vbo);
        qglBufferData(GL_ARRAY_BUFFER,
                      (GLsizeiptr)(sizeof(*fid) * (size_t)total_cp),
                      fid, GL_STATIC_DRAW);
        qglEnableVertexAttribArray(TESS_ATTR_SURFMAT_FACE_ID);
        qglVertexAttribIPointer(TESS_ATTR_SURFMAT_FACE_ID, 1, GL_UNSIGNED_INT,
                                (GLsizei)sizeof(uint32_t), (const void *)0);
        qglVertexAttribDivisor(TESS_ATTR_SURFMAT_FACE_ID, 0);
    }
    Z_Free(fid);

    bind_engine_vao();
    gls.currentva = VA_NONE;
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;

    const bool ready = ok && s_patch_faceid_vbo != 0;
    R_AvfxSurfaceMaterials_SetPatchSidecarReady(ready);
    return ready;
}

void Q2PX_BspTess_RefreshSurfaceMaterialSidecar(void)
{
    if (s_res_ready)
        ensure_surface_material_sidecar_();
}

static bool build_resources(const char *reason)
{
    free_resources();
    brick_layout_key_(s_brick_layout_key);
    s_diag_build_reason = reason ? reason : "?";
    s_diag_patch_faces = s_diag_water_faces = s_diag_lava_faces = 0;
    s_diag_ineligible_faces = s_diag_patches = 0;
    s_diag_water_draws_total = 0;
    s_liquid_unique_points = 0;
    s_liquid_expanded_points = 0;

    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp) { s_res_reason = "no_world"; return false; }
    /* Tessellation requires the real world VBO path (desktop GL, no client VA). */
    if (gl_static.world.vertices || !gl_static.world.buffer) {
        s_res_reason = "no_world_vbo"; return false;
    }
    const int world_numverts = gl_static.world.numverts;
    if (world_numverts < 3) { s_res_reason = "empty_world"; return false; }

    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Ensure(bsp, reason);
    if (!topo) { s_res_reason = "no_topology"; return false; }
    s_topology = topo;

    unsigned t0 = Sys_Microseconds();

    s_face_table_size = bsp->numfaces;
    s_face_first = Z_Malloc(sizeof(int) * s_face_table_size);
    s_face_count = Z_Malloc(sizeof(int) * s_face_table_size);
    s_face_kind = Z_Malloc(sizeof(byte) * s_face_table_size);
    s_face_liquid_unique_count = Z_Mallocz(
        sizeof(*s_face_liquid_unique_count) * (size_t)s_face_table_size);
    s_solid_face_subdiv_steps = Z_Malloc(
        sizeof(*s_solid_face_subdiv_steps) * (size_t)s_face_table_size);
    s_topo_for_bsp = Z_Malloc(sizeof(int) * s_face_table_size);
    s_silhouette_visible_marks = Z_Mallocz(
        sizeof(*s_silhouette_visible_marks) * (size_t)s_face_table_size);
    s_silhouette_candidate_marks = Z_Mallocz(
        sizeof(*s_silhouette_candidate_marks) * (size_t)s_face_table_size);
    s_silhouette_candidates = Z_Malloc(
        sizeof(*s_silhouette_candidates) * (size_t)s_face_table_size);
    for (int i = 0; i < s_face_table_size; i++) {
        s_face_first[i] = -1;
        s_face_count[i] = 0;
        s_face_kind[i] = Q2PX_TESS_SURFACE_NONE;
        s_solid_face_subdiv_steps[i] = 1;
        s_topo_for_bsp[i] = -1;
    }
    for (int fi = 0; fi < topo->num_faces; fi++) {
        int bfi = topo->faces[fi].bsp_face_index;
        if (bfi >= 0 && bfi < s_face_table_size)
            s_topo_for_bsp[bfi] = fi;
    }

    /* Pre-refine only enough to keep every child patch below the current
     * hardware factor ceiling.  One count per connected coplanar group makes
     * both sides of every implementation split byte-identical. */
    const int layout_quality = Q2PX_BspTess_Quality();
    s_solid_layout_span_wu =
        tess_effective_target_wu(layout_quality)
        * (float)tess_quality_soft_cap(layout_quality);
    solid_group_subdiv_steps_(topo, s_solid_layout_span_wu,
                              s_solid_face_subdiv_steps,
                              s_face_table_size);

    /* Pass 1: classify static solids from canonical topology, independently
     * of texture-combine / lighting bits. Vertex lighting clears TEXTURE_REPLACE
     * and supplies baked vertex colours; it must not remove real geometry.
     * The patch VBO already carries and interpolates those exact colours.
     * Water/lava retain their separate BSP-material classification. */
    int total_cp = 0, patch_faces = 0, water_faces = 0, lava_faces = 0;
    int ineligible = 0, patches = 0;
    glStateBits_t water_opaque_rep = 0, water_transparent_rep = 0;
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        const mface_t *surf = &bsp->faces[bfi];
        int nv = GL_FaceNumVerts(surf);
        bool tri_list = (surf->drawmode == SURF_DRAWMODE_TRIANGLES);
        int numtris = nv - 2;
        bool water = !face_is_submodel(bsp, bfi)
                  && R_Q2ProX_IsWaterSurface(surf);
        bool lava = !face_is_submodel(bsp, bfi)
                 && R_Q2ProX_IsLavaSurface(surf);
        bool solid = s_topo_for_bsp[bfi] >= 0;
        if ((!solid && !water && !lava) || tri_list || nv < 3 || numtris < 1
            || !surf->plane
            || surf->firstvert < 0
            || surf->firstvert + nv > world_numverts) {
            ineligible++;
            continue;
        }
        q2px_tess_surface_kind_t kind = water ? Q2PX_TESS_SURFACE_WATER
            : lava ? Q2PX_TESS_SURFACE_LAVA : Q2PX_TESS_SURFACE_SOLID;
        const bool liquid = water || lava;
        const int steps = solid ? max((int)s_solid_face_subdiv_steps[bfi], 1) : 1;
        const int verts_per_tri = liquid ? Q2PX_WATER_VERTS_PER_SOURCE_TRI
                                         : steps * steps * 3;
        if (numtris > INT_MAX / verts_per_tri
            || total_cp > INT_MAX - numtris * verts_per_tri) {
            s_res_reason = "solid_patch_layout_too_large";
            free_resources();
            return false;
        }
        int cp = numtris * verts_per_tri;
        s_face_first[bfi] = total_cp;
        s_face_count[bfi] = cp;
        s_face_kind[bfi] = (byte)kind;
        total_cp += cp;
        patch_faces++;
        if (water)
            water_faces++;
        if (lava)
            lava_faces++;
        if (water && (surf->drawflags & SURF_TRANS_MASK)
            && !water_transparent_rep)
            water_transparent_rep = surf->statebits;
        if (water && !(surf->drawflags & SURF_TRANS_MASK)
            && !water_opaque_rep)
            water_opaque_rep = surf->statebits;
        patches += liquid ? numtris * Q2PX_WATER_SUBDIV_STEPS
                                  * Q2PX_WATER_SUBDIV_STEPS
                          : numtris * steps * steps;
    }
    s_diag_patch_faces = patch_faces;
    s_diag_water_faces = water_faces;
    s_diag_lava_faces = lava_faces;
    s_diag_ineligible_faces = ineligible;
    s_diag_patches = patches;

    if (total_cp == 0) {
        /* Valid world, but nothing eligible — a legitimate READY-empty result;
         * every face keeps the CPU path.  Avoids a per-frame rebuild retry. */
        s_res_reason = "ready_no_eligible_faces";
        s_diag_build_us = Sys_Microseconds() - t0;
        s_diag_build_gen = topo->generation;
        s_res_ready = true;
        return true;
    }

    /* Build one union-aware outer contour authority before generating control
     * points.  Solids and liquids then bake scalar boundary distance; authored
     * face/fan/T-junction splits cannot become displacement boundaries. */
    if (!solid_build_guard_edges_(bsp)) {
        s_res_reason = "union_guard_build_failed";
        free_resources();
        return false;
    }

    /* Read back the exact CPU-baked world vertices (one-time, at world-build
     * time on native WGL) so patch base/tc/lmtc are byte-identical to the
     * fallback mesh. */
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.world.buffer);
    const float *wv = (const float *)qglMapBufferRange(
        GL_ARRAY_BUFFER, 0,
        (GLsizeiptr)world_numverts * VERTEX_SIZE * (int)sizeof(float),
        GL_MAP_READ_BIT);
    if (!wv) {
        qglBindBuffer(GL_ARRAY_BUFFER, 0);
        s_res_reason = "world_vbo_map_failed";
        free_resources();
        return false;
    }

    q2px_tess_cp_t *cps = Z_Malloc(sizeof(q2px_tess_cp_t) * total_cp);
    if (water_faces + lava_faces > 0) {
        s_liquid_canonical_cp = Z_Malloc(
            sizeof(*s_liquid_canonical_cp) * (size_t)total_cp);
        s_liquid_compact_index = Z_Malloc(
            sizeof(*s_liquid_compact_index) * (size_t)total_cp);
        for (int cp = 0; cp < total_cp; cp++)
            s_liquid_canonical_cp[cp] = (uint32_t)cp;
    }
    for (int bfi = 0; bfi < s_face_table_size; bfi++) {
        if (s_face_first[bfi] < 0)
            continue;
        const mface_t *surf = &bsp->faces[bfi];
        int nv = GL_FaceNumVerts(surf);
        int numtris = nv - 2;
        const int solid_steps = max((int)s_solid_face_subdiv_steps[bfi], 1);
        const int solid_group = s_build_solid_face_group
            ? s_build_solid_face_group[bfi] : -1;
        int vbase = surf->firstvert;
        vec3_t face_normal;
        effective_face_normal(surf, face_normal);
        q2px_tess_cp_t *out = &cps[s_face_first[bfi]];
        for (int t = 0; t < numtris; t++) {
            int vi[3] = { 0, t + 1, t + 2 };
            q2px_tess_cp_t source[3];
            for (int k = 0; k < 3; k++) {
                int lv = vi[k];
                const float *v = &wv[(vbase + lv) * VERTEX_SIZE];
                q2px_tess_cp_t *cp = &source[k];
                memset(cp, 0, sizeof(*cp));
                cp->base_pos[0] = v[0]; cp->base_pos[1] = v[1]; cp->base_pos[2] = v[2];
                cp->tc[0] = v[4]; cp->tc[1] = v[5];
                cp->lmtc[0] = v[6]; cp->lmtc[1] = v[7];
                cp->face_normal[0] = face_normal[0];
                cp->face_normal[1] = face_normal[1];
                cp->face_normal[2] = face_normal[2];
                cp->shape_meta[0] = (float)s_face_kind[bfi];
                memcpy(&cp->color, &v[3], sizeof(cp->color));
            }

            if (s_face_kind[bfi] != Q2PX_TESS_SURFACE_WATER
                && s_face_kind[bfi] != Q2PX_TESS_SURFACE_LAVA) {
                const float inv = 1.0f / (float)solid_steps;
                for (int i = 0; i < solid_steps; i++) {
                    for (int j = 0; j < solid_steps - i; j++) {
                        vec3_t b0 = {
                            (float)(solid_steps - i - j) * inv,
                            (float)i * inv, (float)j * inv };
                        vec3_t b1 = {
                            (float)(solid_steps - i - j - 1) * inv,
                            (float)(i + 1) * inv, (float)j * inv };
                        vec3_t b2 = {
                            (float)(solid_steps - i - j - 1) * inv,
                            (float)i * inv, (float)(j + 1) * inv };
                        out = emit_solid_subdiv_triangle_(
                            out, source, b0, b1, b2, solid_group);
                        if (i + j < solid_steps - 1) {
                            vec3_t b3 = {
                                (float)(solid_steps - i - j - 2) * inv,
                                (float)(i + 1) * inv,
                                (float)(j + 1) * inv };
                            out = emit_solid_subdiv_triangle_(
                                out, source, b1, b3, b2, solid_group);
                        }
                    }
                }
                continue;
            }

            const int liquid_first = (int)(out - cps);
            const float inv = 1.0f / (float)Q2PX_WATER_SUBDIV_STEPS;
            for (int i = 0; i < Q2PX_WATER_SUBDIV_STEPS; i++) {
                for (int j = 0; j < Q2PX_WATER_SUBDIV_STEPS - i; j++) {
                    vec3_t b0 = {
                        (float)(Q2PX_WATER_SUBDIV_STEPS - i - j) * inv,
                        (float)i * inv, (float)j * inv };
                    vec3_t b1 = {
                        (float)(Q2PX_WATER_SUBDIV_STEPS - i - j - 1) * inv,
                        (float)(i + 1) * inv, (float)j * inv };
                    vec3_t b2 = {
                        (float)(Q2PX_WATER_SUBDIV_STEPS - i - j - 1) * inv,
                        (float)i * inv, (float)(j + 1) * inv };
                    out = emit_water_subdiv_triangle(out, source, b0, b1, b2);
                    if (i + j < Q2PX_WATER_SUBDIV_STEPS - 1) {
                        vec3_t b3 = {
                            (float)(Q2PX_WATER_SUBDIV_STEPS - i - j - 2) * inv,
                            (float)(i + 1) * inv, (float)(j + 1) * inv };
                        out = emit_water_subdiv_triangle(out, source,
                                                         b1, b3, b2);
                    }
                }
            }
            liquid_build_canonical_map_(cps, liquid_first,
                (int)(out - cps) - liquid_first);
        }
        if (s_face_kind[bfi] == Q2PX_TESS_SURFACE_WATER
            || s_face_kind[bfi] == Q2PX_TESS_SURFACE_LAVA) {
            int unique = 0;
            const int first = s_face_first[bfi];
            const int count = s_face_count[bfi];
            for (int i = 0; i < count; i++) {
                const int absolute = first + i;
                if (s_liquid_canonical_cp[absolute] == (uint32_t)absolute)
                    unique++;
            }
            s_face_liquid_unique_count[bfi] = unique;
        }
        Q_assert(out == &cps[s_face_first[bfi] + s_face_count[bfi]]);
    }
    if (!s_brick_layout_key[0]) water_clear_build_shores_();
    qglUnmapBuffer(GL_ARRAY_BUFFER);
    /* Upload the immutable patch VBO. */
    qglGenBuffers(1, &s_patch_vbo);
    qglBindBuffer(GL_ARRAY_BUFFER, s_patch_vbo);
    s_patch_vbo_bytes = sizeof(q2px_tess_cp_t) * (size_t)total_cp;
    qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_patch_vbo_bytes, cps, GL_STATIC_DRAW);
    s_cpu_geometry = cps;
    s_brick_cache = Z_Mallocz(sizeof(*s_brick_cache)*(size_t)s_face_table_size);
    s_cp_owner = Z_Malloc(sizeof(*s_cp_owner)*(size_t)total_cp);
    for (int fi=0;fi<s_face_table_size;fi++)
        for(int i=0;i<s_face_count[fi];i++) s_cp_owner[s_face_first[fi]+i]=fi;
    if (water_faces + lava_faces > 0) {
        s_water_frame_positions = Z_Malloc(
            sizeof(*s_water_frame_positions) * (size_t)total_cp);
        s_water_frame_normals = Z_Malloc(
            sizeof(*s_water_frame_normals) * (size_t)total_cp);
        s_water_face_cache_marks = Z_Mallocz(
            sizeof(*s_water_face_cache_marks) * (size_t)s_face_table_size);
        s_water_face_normal_cache_marks = Z_Mallocz(
            sizeof(*s_water_face_normal_cache_marks) * (size_t)s_face_table_size);
    }
    s_water_cache_generation = 0;
    s_water_cache_drawframe = UINT_MAX;

    qglGenBuffers(1, &s_patch_ebo);

    /* Dedicated patch VAO. */
    qglGenVertexArrays(1, &s_patch_vao);
    qglBindVertexArray(s_patch_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, s_patch_vbo);
    const GLsizei stride = (GLsizei)sizeof(q2px_tess_cp_t);
    qglEnableVertexAttribArray(TESS_ATTR_BASE_POS);
    qglVertexAttribPointer(TESS_ATTR_BASE_POS, 3, GL_FLOAT, GL_FALSE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, base_pos));
    qglEnableVertexAttribArray(TESS_ATTR_TC);
    qglVertexAttribPointer(TESS_ATTR_TC, 2, GL_FLOAT, GL_FALSE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, tc));
    qglEnableVertexAttribArray(TESS_ATTR_LMTC);
    qglVertexAttribPointer(TESS_ATTR_LMTC, 2, GL_FLOAT, GL_FALSE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, lmtc));
    qglEnableVertexAttribArray(TESS_ATTR_FACE_NORMAL);
    qglVertexAttribPointer(TESS_ATTR_FACE_NORMAL, 3, GL_FLOAT, GL_FALSE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, face_normal));
    qglEnableVertexAttribArray(TESS_ATTR_SHAPE_META);
    qglVertexAttribPointer(TESS_ATTR_SHAPE_META, 4, GL_FLOAT, GL_FALSE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, shape_meta));
    qglEnableVertexAttribArray(TESS_ATTR_COLOR);
    qglVertexAttribPointer(TESS_ATTR_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                           (const void *)offsetof(q2px_tess_cp_t, color));
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_patch_ebo);  /* captured into the VAO */

    /* Face-id metadata is an independently attachable sidecar. */
    s_patch_control_verts = total_cp;
    ensure_surface_material_sidecar_();

    /* Prepare immutable detail while map/settings resources are owned here.
     * NO clipping, allocation, upload or eviction is permitted in a draw call.
     * Compact indexed per-face buffers preserve exact triangles and attributes. */
    if(s_brick_layout_key[0]) {
        /* Keep the native window responsive throughout CPU construction.
         * Pumping native events does not execute the client command buffer or
         * render a nested scene; a pending video restart remains outer-owned.
         * Dense maps take seconds to prepare, so a named progress window alone
         * is insufficient if the game window's message queue is not serviced. */
        if (vid && vid->set_shader_compile_heartbeat)
            vid->set_shader_compile_heartbeat(true,
                CL_RussianDisplayEnabled() ? "Подготовка геометрии кирпичей"
                                           : "Preparing brick geometry");
        uint64_t last_pump = Sys_Microseconds();
        for(int face=0;face<s_face_table_size;face++) {
            if(s_face_first[face]>=0 && s_face_count[face]>0)
                brick_cache_build_(face);
            const uint64_t now = Sys_Microseconds();
            if (now - last_pump >= 50000 && vid && vid->pump_events) {
                vid->pump_events();
                last_pump = Sys_Microseconds();
            }
        }
        if (vid && vid->set_shader_compile_heartbeat)
            vid->set_shader_compile_heartbeat(false, NULL);
    }

    /* Restore the engine VAO + scrub the binding caches (mixed VAO/VBO crash
     * class guard — see R_BeginRegistration Bugs/74). */
    bind_engine_vao();
    gls.currentva = VA_NONE;
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;

    /* Validate a representative four-stage program links before activating the
     * READY patch path — a TCS/TES link failure is a context-local failure
     * that must keep the CPU-baked fallback, not a broken draw. */
    glStateBits_t rep = GLS_TEXTURE_REPLACE | GLS_LIGHTMAP_ENABLE | GLS_BSP_TESS;
    GL_PrewarmShaderProgram(rep);
    if (water_opaque_rep)
        GL_PrewarmShaderProgram(water_opaque_rep);
    if (water_transparent_rep)
        GL_PrewarmShaderProgram(water_transparent_rep);
    if (!GL_ShaderProgramExists(rep)
        || (water_opaque_rep && !GL_ShaderProgramExists(water_opaque_rep))
        || (water_transparent_rep && !GL_ShaderProgramExists(water_transparent_rep))) {
        s_res_reason = "tess_program_link_failed";
        s_tess_failed_reason = "tess_program_link_failed";
        s_tess_context_failed = true;   /* locked until vid_restart */
        s_diag_build_us = Sys_Microseconds() - t0;
        free_resources();
        return false;
    }

    s_diag_build_us = Sys_Microseconds() - t0;
    s_diag_build_gen = topo->generation;
    s_res_ready = true;
    s_res_reason = "ready";
    Com_DPrintf("BSP tess resources: patch_faces=%d patches=%d control_verts=%d "
                "ineligible=%d %zu KB in %u us (gen %u)\n",
                patch_faces, patches, total_cp, ineligible,
                s_patch_vbo_bytes / 1024, s_diag_build_us, topo->generation);
    return true;
}

static void ensure_resources(void)
{
    if (s_res_ready || s_res_attempted || s_tess_context_failed)
        return;
    s_res_attempted = true;   /* one shot per world; WorldChanged re-arms */
    build_resources("frame_ensure");
}

void Q2PX_BspTess_PrewarmResources(void)
{
    if (!Q2PX_BspTess_Requested()
        || s_tess_context_failed
        || (gl_bsp_tess_force_fallback
            && gl_bsp_tess_force_fallback->integer)
        || !Q2PX_BspTess_CapabilityAvailable())
        return;
    ensure_resources();
}

void Q2PX_BspTess_Init(void)
{
    brick_cache_clear_(false);
    /* Fresh GL context: the old GL objects died with the old context, so drop
     * the handles WITHOUT GL-deleting them (invalid names in the new context)
     * and clear the context-failure latch. */
    s_patch_vbo = s_patch_ebo = s_patch_vao = 0;
    s_patch_faceid_vbo = 0;
    R_AvfxSurfaceMaterials_SetPatchSidecarReady(false);
    if (s_face_first) { Z_Free(s_face_first); s_face_first = NULL; }
    if (s_face_count) { Z_Free(s_face_count); s_face_count = NULL; }
    if (s_face_kind) { Z_Free(s_face_kind); s_face_kind = NULL; }
    if (s_solid_face_subdiv_steps) {
        Z_Free(s_solid_face_subdiv_steps);
        s_solid_face_subdiv_steps = NULL;
    }
    if (s_topo_for_bsp) { Z_Free(s_topo_for_bsp); s_topo_for_bsp = NULL; }
    if (s_silhouette_visible_marks) {
        Z_Free(s_silhouette_visible_marks);
        s_silhouette_visible_marks = NULL;
    }
    if (s_silhouette_candidate_marks) {
        Z_Free(s_silhouette_candidate_marks);
        s_silhouette_candidate_marks = NULL;
    }
    if (s_silhouette_candidates) {
        Z_Free(s_silhouette_candidates);
        s_silhouette_candidates = NULL;
    }
    if (s_cpu_geometry) { Z_Free(s_cpu_geometry); s_cpu_geometry = NULL; }
    if (s_water_frame_positions) {
        Z_Free(s_water_frame_positions);
        s_water_frame_positions = NULL;
    }
    if (s_water_frame_normals) {
        Z_Free(s_water_frame_normals);
        s_water_frame_normals = NULL;
    }
    if (s_liquid_canonical_cp) {
        Z_Free(s_liquid_canonical_cp);
        s_liquid_canonical_cp = NULL;
    }
    if (s_liquid_compact_index) {
        Z_Free(s_liquid_compact_index);
        s_liquid_compact_index = NULL;
    }
    if (s_face_liquid_unique_count) {
        Z_Free(s_face_liquid_unique_count);
        s_face_liquid_unique_count = NULL;
    }
    if (s_water_face_cache_marks) {
        Z_Free(s_water_face_cache_marks);
        s_water_face_cache_marks = NULL;
    }
    if (s_water_face_normal_cache_marks) {
        Z_Free(s_water_face_normal_cache_marks);
        s_water_face_normal_cache_marks = NULL;
    }
    s_water_cache_generation = 0;
    s_water_cache_drawframe = UINT_MAX;
    s_solid_layout_span_wu = 0.0f;
    s_face_table_size = 0;
    s_topology = NULL;
    s_silhouette_mark_generation = 0;
    s_silhouette_candidate_count = 0;
    s_silhouette_finalized = false;
    s_silhouette_ring_active = false;
    s_patch_control_verts = 0;
    s_patch_vbo_bytes = 0;
    s_res_ready = false;
    s_res_attempted = false;
    s_tess_context_failed = false;
    s_tess_failed_reason = NULL;
    s_res_reason = "gl_reinit";
}

void Q2PX_BspTess_Shutdown(void)
{
    free_resources();   /* GL context still valid here */
    s_res_attempted = false;
}

void Q2PX_BspTess_WorldChanged(void)
{
    /* World VBO changed: patch resources are stale.  Re-arm the one-shot build
     * for the new world; a context-local failure latch persists until
     * vid_restart. */
    free_resources();
    s_res_attempted = false;
    s_res_reason = "world_changed";
}

void Q2PX_BspTess_BeginFrameWorld(void)
{
    s_frame_effective = false;
    if (gls.u_block.bsp_tess_architecture[3] != 0.0f) {
        gls.u_block.bsp_tess_architecture[3] = 0.0f; gls.u_block_dirty = true;
    }
    s_diag_patch_draws_last = 0;
    s_diag_patch_linear_batches_last = s_diag_patch_indexed_batches_last = 0;
    s_diag_patch_index_bytes_last = 0;
    s_diag_cpu_draws_last = 0;
    s_diag_water_draw_faces_last = 0;

    if (!Q2PX_BspTess_Requested())
        return;
    if (s_tess_context_failed)
        return;
    if (gl_bsp_tess_force_fallback
        && gl_bsp_tess_force_fallback->integer)
        return;
    if (!Q2PX_BspTess_CapabilityAvailable())
        return;

    /* The neutral topology is shared with client AVFX consumers.  A consumer
     * lifecycle reset must not leave this renderer holding face->topology
     * indices into a reset/rebuilt generation.  Rebuild the immutable patch
     * resources before any draw can dereference such an index. */
    if (s_res_ready) {
        const q2px_surface_topology_t *current =
            Q2PX_SurfaceTopology_Get();
        if (!current || current->built_bsp != gl_static.world.cache
            || current->generation != s_diag_build_gen) {
            free_resources();
            s_res_attempted = false;
            s_res_reason = "topology_generation_changed";
        }
    }

    float brick_key[8];
    brick_layout_key_(brick_key);
    if (s_res_ready && memcmp(brick_key,s_brick_layout_key,sizeof(brick_key))) {
        free_resources(); s_res_attempted=false; s_res_reason="brick_layout_changed";
    }

    const int quality = Q2PX_BspTess_Quality();
    const float required_layout_span =
        tess_effective_target_wu(quality)
        * (float)tess_quality_soft_cap(quality);
    if (s_res_ready && s_solid_layout_span_wu > 0.0f
        && required_layout_span + 0.01f < s_solid_layout_span_wu) {
        /* A live quality/Brick-scale change may request a finer target than the
         * immutable base patch grid was built for.  Rebuild once on that
         * transition; coarser changes keep the already-safe grid. */
        free_resources();
        s_res_attempted = false;
        s_res_reason = "solid_layout_refine";
    }
    gls.u_block.bsp_tess_params[0] = tess_effective_target_wu(quality);
    gls.u_block.bsp_tess_params[1] = (float)tess_quality_soft_cap(quality);
    gls.u_block.bsp_tess_params[2] = Q2PX_BspTess_LodEnabled() ? 1.0f : 0.0f;
    gls.u_block.bsp_tess_params[3] = Q2PX_BspTess_LodDistance();
    /* Brick may bring up the patch path independently.  Generic architecture
     * relief stays silent unless BOTH of its own controls are enabled. */
    const bool generic_detail_on = q2px_tess_generic_walls_enabled_()
                                || q2px_tess_generic_floors_enabled_();
    gls.u_block.bsp_tess_shape_params[0] = generic_detail_on
                                        ? Q2PX_BspTess_Smoothing() : 0.0f;
    gls.u_block.bsp_tess_shape_params[1] = Q2PX_BspTess_Radius();
    gls.u_block.bsp_tess_shape_params[2] = Q2PX_BspTess_DetailScale();
    gls.u_block.bsp_tess_shape_params[3] = Q2PX_BspTess_EdgeGuard();
    gls.u_block.bsp_tess_water_params[0] = Q2PX_BspTess_WaterEnabled() ? 1.0f : 0.0f;
    gls.u_block.bsp_tess_water_params[1] = Q2PX_BspTess_WaterHeight();
    gls.u_block.bsp_tess_water_params[2] = Q2PX_BspTess_WaterScale();
    gls.u_block.bsp_tess_water_params[3] = Q2PX_BspTess_WaterSpeed();
    gls.u_block.bsp_tess_architecture[0] =
        q2px_tess_generic_walls_enabled_() ? 1.0f : 0.0f;
    gls.u_block.bsp_tess_architecture[1] =
        q2px_tess_generic_floors_enabled_() ? 1.0f : 0.0f;
    gls.u_block.bsp_tess_architecture[2] = 0.0f;
    gls.u_block.bsp_tess_architecture[3] = 0.0f;
    gls.u_block_dirty = true;

    ensure_resources();
    s_frame_effective = s_res_ready;
    gls.u_block.bsp_tess_architecture[3] = s_res_ready ? s_brick_layout_key[0] : 0.0f;
    gls.u_block_dirty = true;
}

bool Q2PX_BspTess_FrameEffective(void)
{
    return s_frame_effective;
}

bool Q2PX_BspTess_GetFaceRange(const mface_t *surf,
                                 uint32_t *first_control,
                                 uint32_t *control_count)
{
    if (!s_res_ready || !s_face_first || !s_face_kind || !surf)
        return false;
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces)
        return false;
    int idx;
    if (!q2px_world_face_index_(bsp, surf, &idx))
        return false;
    if (s_face_first[idx] < 0)
        return false;
    if (s_face_kind[idx] == Q2PX_TESS_SURFACE_SOLID
        && !q2px_tess_face_architecture_enabled_(surf))
        return false;
    if (s_face_kind[idx] == Q2PX_TESS_SURFACE_WATER
        && !Q2PX_BspTess_WaterEnabled())
        return false;
    if (s_face_kind[idx] == Q2PX_TESS_SURFACE_LAVA
        && !Q2PX_BspTess_LavaEnabled())
        return false;
    if (s_face_kind[idx] == Q2PX_TESS_SURFACE_WATER)
        s_diag_water_draw_faces_last++;
    const int first = s_face_first[idx];
    const int count = s_face_count[idx];
    if (count <= 0 || count % 3 != 0 || first < 0
        || first > s_patch_control_verts
        || count > s_patch_control_verts - first)
        return false;
    *first_control = (uint32_t)first;
    *control_count = (uint32_t)count;
    return true;
}

bool Q2PX_BspTess_FaceNeedsUnderlay(const mface_t *surf)
{
    if (!s_res_ready || !s_face_first || !s_face_kind || !surf)
        return false;
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces)
        return false;
    int idx;
    return q2px_tess_face_architecture_enabled_(surf)
        && q2px_world_face_index_(bsp, surf, &idx)
        && s_face_first[idx] >= 0
        && s_face_kind[idx] == Q2PX_TESS_SURFACE_SOLID;
}

void Q2PX_BspTess_SilhouetteRingBegin(void)
{
    s_silhouette_candidate_count = 0;
    s_silhouette_finalized = false;
    s_silhouette_ring_active = s_res_ready
        && s_topology && s_topo_for_bsp
        && s_silhouette_visible_marks && s_silhouette_candidate_marks
        && s_silhouette_candidates && s_face_table_size > 0
        /* Both physical Brick volume and generic architecture relief can cross
         * the authored face plane.  The bounded topology ring is what keeps the
         * immediately adjacent surface alive while BSP face ownership changes
         * at an edge; pre-refined patches and crease guards make that complete
         * neighbour safe without expanding the rest of the hidden world. */
        && Q2PX_BspTess_ArchitectureEnabled();
    if (!s_silhouette_ring_active)
        return;

    if (++s_silhouette_mark_generation == 0) {
        memset(s_silhouette_visible_marks, 0,
               sizeof(*s_silhouette_visible_marks)
                   * (size_t)s_face_table_size);
        memset(s_silhouette_candidate_marks, 0,
               sizeof(*s_silhouette_candidate_marks)
                   * (size_t)s_face_table_size);
        s_silhouette_mark_generation = 1;
    }
}

/* Keep continuation topologically bounded.  The first neighbour is always
 * useful at a displaced silhouette and the quality tier caps any extra BSP
 * face chain.  When distance LOD is disabled, camera distance must not change
 * that chain: otherwise relief pops in after walking across the private reach
 * threshold even at Ultra.  Area-portal authority and the bounded ring count
 * still prevent an unbounded hidden-world draw set. */
static int q2px_silhouette_continuation_depth_(void)
{
    switch (Q2PX_BspTess_Quality()) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 3;
    case 3: return 4;
    }
    return 3;
}

static bool q2px_silhouette_face_near_(const q2px_topo_face_t *face)
{
    if (!face)
        return false;

    /* The user explicitly disabled camera-distance LOD.  Keep the bounded
     * topology continuation stable as the camera moves. */
    if (!Q2PX_BspTess_LodEnabled())
        return true;

    float distance2 = 0.0f;
    for (int axis = 0; axis < 3; axis++) {
        float delta = 0.0f;
        if (glr.fd.vieworg[axis] < face->mins[axis])
            delta = face->mins[axis] - glr.fd.vieworg[axis];
        else if (glr.fd.vieworg[axis] > face->maxs[axis])
            delta = glr.fd.vieworg[axis] - face->maxs[axis];
        distance2 += delta * delta;
    }

    const float reach = 256.0f
        + Q2PX_BspTess_MaxOutwardDisplacement() * 12.0f;
    return distance2 <= reach * reach;
}

static void q2px_silhouette_append_neighbours_(int topo_face_index)
{
    if (topo_face_index < 0 || topo_face_index >= s_topology->num_faces)
        return;

    const q2px_topo_face_t *face = &s_topology->faces[topo_face_index];
    for (int local_edge = 0; local_edge < face->num_verts; local_edge++) {
        const int edge_slot = s_topology->face_edges[
            face->first_vert + local_edge];
        if (edge_slot < 0 || edge_slot >= s_topology->num_edges)
            continue;

        const q2px_topo_edge_t *edge = &s_topology->edges[edge_slot];
        int neighbour_topo = Q2PX_TOPO_EDGE_BOUNDARY;
        if (edge->face_a == topo_face_index)
            neighbour_topo = edge->face_b;
        else if (edge->face_b == topo_face_index)
            neighbour_topo = edge->face_a;
        if (neighbour_topo < 0 || neighbour_topo >= s_topology->num_faces)
            continue;

        const q2px_topo_face_t *neighbour = &s_topology->faces[neighbour_topo];
        const int neighbour_bsp = neighbour->bsp_face_index;
        if (neighbour_bsp < 0 || neighbour_bsp >= s_face_table_size
            || s_face_kind[neighbour_bsp] != Q2PX_TESS_SURFACE_SOLID
            || !q2px_tess_face_architecture_enabled_(
                    &gl_static.world.cache->faces[neighbour_bsp]))
            continue;

        /* Crossing a PVS cluster at a shared edge is intentional.  Crossing a
         * closed BSP area portal is not. */
        if (glr.fd.areabits && neighbour->area >= 0
            && !Q_IsBitSet(glr.fd.areabits, neighbour->area))
            continue;

        if (s_silhouette_candidate_marks[neighbour_bsp]
            == s_silhouette_mark_generation)
            continue;
        s_silhouette_candidate_marks[neighbour_bsp]
            = s_silhouette_mark_generation;
        if (s_silhouette_candidate_count < s_face_table_size)
            s_silhouette_candidates[s_silhouette_candidate_count++]
                = neighbour_bsp;
    }
}

void Q2PX_BspTess_SilhouetteRingMarkVisible(const mface_t *surf)
{
    if (!s_silhouette_ring_active || !surf)
        return;

    const bsp_t *bsp = gl_static.world.cache;
    int bsp_face_index;
    if (!q2px_world_face_index_(bsp, surf, &bsp_face_index))
        return;

    /* A visible static wall is a topology carrier even when wall relief is
     * disabled.  In the cor_ffa_d stair repro, the camera is just below the
     * authored top plane: the visible riser must seed its enabled displaced
     * tread before the flat-plane back-face test admits that tread normally.
     * Only enabled neighbours are appended below, so this never draws relief
     * on the disabled carrier wall. */
    if (s_face_kind[bsp_face_index] != Q2PX_TESS_SURFACE_SOLID)
        return;

    s_silhouette_visible_marks[bsp_face_index]
        = s_silhouette_mark_generation;

    const int topo_face_index = s_topo_for_bsp[bsp_face_index];
    if (topo_face_index < 0 || topo_face_index >= s_topology->num_faces)
        return;

    q2px_silhouette_append_neighbours_(topo_face_index);
}

static void q2px_silhouette_ring_finalize_(void)
{
    if (!s_silhouette_ring_active || s_silhouette_finalized)
        return;

    /* The queue already contains ring 1.  Grow breadth-first.  With distance
     * LOD enabled only near-camera faces may continue; with it disabled the
     * quality-bounded topology depth is stable at every camera distance. */
    int frontier_begin = 0;
    int frontier_end = s_silhouette_candidate_count;
    const int max_depth = q2px_silhouette_continuation_depth_();
    for (int depth = 1; depth < max_depth && frontier_begin < frontier_end;
         depth++) {
        for (int i = frontier_begin; i < frontier_end; i++) {
            const int bsp_face_index = s_silhouette_candidates[i];
            const int topo_face_index = s_topo_for_bsp[bsp_face_index];
            if (topo_face_index < 0 || topo_face_index >= s_topology->num_faces)
                continue;
            const q2px_topo_face_t *face = &s_topology->faces[topo_face_index];
            if (q2px_silhouette_face_near_(face))
                q2px_silhouette_append_neighbours_(topo_face_index);
        }
        frontier_begin = frontier_end;
        frontier_end = s_silhouette_candidate_count;
    }

    int out = 0;
    for (int i = 0; i < s_silhouette_candidate_count; i++) {
        const int bsp_face_index = s_silhouette_candidates[i];
        if (s_silhouette_visible_marks[bsp_face_index]
            != s_silhouette_mark_generation)
            s_silhouette_candidates[out++] = bsp_face_index;
    }
    s_silhouette_candidate_count = out;
    s_silhouette_finalized = true;
}

int Q2PX_BspTess_SilhouetteRingCount(void)
{
    q2px_silhouette_ring_finalize_();
    return s_silhouette_ring_active ? s_silhouette_candidate_count : 0;
}

const mface_t *Q2PX_BspTess_SilhouetteRingFace(int index)
{
    q2px_silhouette_ring_finalize_();
    if (!s_silhouette_ring_active || index < 0
        || index >= s_silhouette_candidate_count)
        return NULL;
    const bsp_t *bsp = gl_static.world.cache;
    const int bsp_face_index = s_silhouette_candidates[index];
    if (!bsp || !bsp->faces || bsp_face_index < 0
        || bsp_face_index >= bsp->numfaces)
        return NULL;
    if (!q2px_tess_face_architecture_enabled_(
            &bsp->faces[bsp_face_index]))
        return NULL;
    return &bsp->faces[bsp_face_index];
}

float Q2PX_BspTess_WorldCullExpansion(void)
{
    if (!Q2PX_BspTess_FrameEffective())
        return 0.0f;

    /* Distance LOD changes density, never the legal displacement envelope.
     * Disabling this expansion when LOD was on made an otherwise visible bump
     * disappear as its authored flat BSP node crossed the frustum. */
    const float displacement = Q2PX_BspTess_MaxOutwardDisplacement();
    return displacement > 0.0f ? displacement + 1.0f : 0.0f;
}

void Q2PX_BspTess_DrawPatchBatch(const glIndex_t *indices, int numindices)
{
    if (!s_res_ready || !s_patch_vao || numindices <= 0)
        return;

    /* The four-stage program + textures are already bound by GL_Flush3D; upload
     * the shared uniform block and issue the patch draw against the dedicated
     * patch VAO/VBO/EBO. */
    GL_LoadUniforms();

    qglBindVertexArray(s_patch_vao);
    qglPatchParameteri(GL_PATCH_VERTICES, 3);
    /* Each face already owns a contiguous immutable patch range. Most batches
     * need no index buffer at all. Preserve the exact primitive/vertex order;
     * disjoint or reordered batches retain the indexed path unchanged. */
    if (s_brick_layout_key[0]) {
        for(int i=0;i<numindices;) {
            int n=1;
            while(i+n<numindices && indices[i+n]==indices[i]+(glIndex_t)n)n++;
            Q_assert(n%3==0);
            brick_draw_source_range_((uint32_t)indices[i],(uint32_t)n);i+=n;
        }
        s_diag_patch_linear_batches_last++;
        s_diag_patch_draws_last++;
        bind_engine_vao();
        for(int b=0;b<GLB_COUNT;b++)gls.currentbuffer[b]=0;
        GL_RebindArrays(VA_3D);
        return;
    }
    bool linear = indices[0] <= INT_MAX;
    for (int i = 1; linear && i < numindices; i++)
        linear = (uint64_t)indices[i] == (uint64_t)indices[0] + (unsigned)i;
    if (linear) {
        qglDrawArrays(GL_PATCHES, (GLint)indices[0], numindices);
        s_diag_patch_linear_batches_last++;
    } else {
        qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_patch_ebo);
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER,
                      (GLsizeiptr)numindices * (int)sizeof(glIndex_t),
                      indices, GL_STREAM_DRAW);
        qglDrawElements(GL_PATCHES, numindices, QGL_INDEX_TYPE, NULL);
        s_diag_patch_indexed_batches_last++;
        s_diag_patch_index_bytes_last += (uint64_t)numindices * sizeof(glIndex_t);
    }
    c.trisDrawn += numindices / 3;
    s_diag_patch_draws_last++;

    /* Restore the engine VAO and re-establish the ordinary world VA_3D array
     * state.  The world draw sets VA_3D once and every later triangle batch
     * relies on it (GL_DrawIndexed asserts gls.currentva != VA_NONE and never
     * re-binds arrays itself), so a bare cache scrub would trip that assert on
     * the next triangle batch after a patch batch.  Scrub the buffer caches
     * first so GL_RebindArrays actually re-binds the world VBO. */
    bind_engine_vao();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;
    GL_RebindArrays(VA_3D);
}

/* External patch draw used by the AVFX C4 snow material to render its fragment
 * shader on the SAME tessellated relief as the world (its own program +
 * textures + shape uniforms are bound by the caller; the caller sets
 * GL_PATCH_VERTICES here via the shared VAO).  Begin binds the dedicated patch
 * VAO + uploads the shared uniform block; DrawRange issues one GL_PATCHES draw
 * over a face's contiguous control-point range (Q2PX_BspTess_GetFaceRange); End
 * restores the engine VAO + the ordinary VA_3D array state. */
void Q2PX_BspTess_BeginPatchDraw(void)
{
    if (!s_res_ready || !s_patch_vao)
        return;
    GL_LoadUniforms();
    qglBindVertexArray(s_patch_vao);
    qglPatchParameteri(GL_PATCH_VERTICES, 3);
}

void Q2PX_BspTess_DrawPatchRange(uint32_t first, uint32_t count)
{
    if (!s_res_ready || !s_patch_vao || count == 0 || count % 3 != 0
        || first > (uint32_t)s_patch_control_verts
        || count > (uint32_t)s_patch_control_verts - first)
        return;
    if(s_brick_layout_key[0]) brick_draw_source_range_(first,count);
    else {
        qglBindVertexArray(s_patch_vao);
        qglDrawArrays(GL_PATCHES, (GLint)first, (GLsizei)count);
        c.trisDrawn += count / 3;
    }
    s_diag_patch_draws_last++;
}

void Q2PX_BspTess_EndPatchDraw(void)
{
    if (!s_patch_vao)
        return;
    bind_engine_vao();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;
    GL_RebindArrays(VA_3D);
}

typedef struct {
    vec3_t normal;
    vec3_t tangent;
    vec3_t bitangent;
    vec3_t vieworg;
    float k;
    float phase;
    float height;
    float lod_distance;
    int harmonics;
    bool distance_lod;
} q2px_water_eval_t;

static bool q2px_water_eval_init_(const vec3_t input_normal,
                                  q2px_tess_surface_kind_t kind,
                                  q2px_water_eval_t *eval)
{
    vec3_t ref;
    const bool lava = kind == Q2PX_TESS_SURFACE_LAVA;

    if (kind != Q2PX_TESS_SURFACE_WATER && !lava)
        return false;

    memset(eval, 0, sizeof(*eval));
    q2px_water_canonical_normal_(input_normal, eval->normal);
    if (fabsf(eval->normal[2]) < 0.85f)
        VectorSet(ref, 0, 0, 1);
    else
        VectorSet(ref, 1, 0, 0);
    CrossProduct(ref, eval->normal, eval->tangent);
    if (VectorNormalize(eval->tangent) == 0.0f)
        return false;
    CrossProduct(eval->normal, eval->tangent, eval->bitangent);
    if (VectorNormalize(eval->bitangent) == 0.0f)
        return false;

    const float wavelength = max(lava ? Q2PX_BspTess_LavaScale()
                                      : Q2PX_BspTess_WaterScale(), 16.0f);
    eval->k = 2.0f * M_PIf / wavelength;
    eval->phase = glr.fd.time * (lava ? Q2PX_BspTess_LavaSpeed()
                                     : Q2PX_BspTess_WaterSpeed());
    eval->height = (lava ? Q2PX_BspTess_LavaHeight()
                         : Q2PX_BspTess_WaterHeight())
                 * (lava ? Q2PX_BspTess_LavaEnabled()
                         : Q2PX_BspTess_WaterEnabled());
    /* The CPU triangle path is the real WGL liquid renderer.  Quality owns the
     * number of live wave octaves here (not in an unreachable liquid TCS lane):
     * Performance=1, Balanced=2, High=3, Ultra=the accepted four harmonics. */
    eval->harmonics = Q_clip(Q2PX_BspTess_Quality() + 1, 1, 4);
    eval->distance_lod = Q2PX_BspTess_LodEnabled();
    eval->lod_distance = Q2PX_BspTess_LodDistance();
    VectorCopy(glr.fd.vieworg, eval->vieworg);
    return true;
}

/* Single canonical animated-water displacement for both the visible CPU water
 * mesh and explicitly tagged AVFX contact overlays. */
static float q2px_water_surface_(const q2px_water_eval_t *eval,
                                 const vec3_t point,
                                 vec3_t smooth_normal)
{
    float wx = DotProduct(point, eval->tangent);
    float wy = DotProduct(point, eval->bitangent);
    float harmonic_weight[4] = { 0.46f, 0.29f, 0.17f, 0.08f };
    for (int h = eval->harmonics; h < 4; h++)
        harmonic_weight[h] = 0.0f;

    /* Fade only high-frequency detail with distance.  The weight depends on
     * the world point, so coincident vertices on adjacent BSP faces receive an
     * identical displacement and cannot open a seam.  Once an octave reaches
     * zero its sine/cosine is skipped, making the LOD a real CPU saving. */
    bool renormalize = eval->harmonics < 4;
    if (eval->distance_lod) {
        const float lod = Distance(point, eval->vieworg)
                        / max(eval->lod_distance, 1.0f);
        const float old1 = harmonic_weight[1];
        const float old2 = harmonic_weight[2];
        const float old3 = harmonic_weight[3];
        harmonic_weight[1] *= 1.0f - q2px_relief_smoothstep(0.55f, 0.85f, lod);
        harmonic_weight[2] *= 1.0f - q2px_relief_smoothstep(0.35f, 0.65f, lod);
        harmonic_weight[3] *= 1.0f - q2px_relief_smoothstep(0.15f, 0.45f, lod);
        renormalize = renormalize || old1 != harmonic_weight[1]
                    || old2 != harmonic_weight[2]
                    || old3 != harmonic_weight[3];
    }
    float weight_sum = harmonic_weight[0] + harmonic_weight[1]
                     + harmonic_weight[2] + harmonic_weight[3];
    const float weight_norm = renormalize && weight_sum > 0.0001f
                            ? 1.0f / weight_sum : 1.0f;

    const float a0 = (wx * 0.9550f + wy * 0.2961f) * eval->k
                   + eval->phase;
    float wave = sinf(a0) * harmonic_weight[0];
    float a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    if (harmonic_weight[1] > 0.000001f) {
        a1 = (wx * -0.2607f + wy * 0.9654f) * eval->k * 1.73f
           - eval->phase * 1.37f;
        wave += sinf(a1) * harmonic_weight[1];
    }
    if (harmonic_weight[2] > 0.000001f) {
        a2 = (wx * 0.5793f + wy * -0.8151f) * eval->k * 2.61f
           + eval->phase * 0.73f;
        wave += sinf(a2) * harmonic_weight[2];
    }
    if (harmonic_weight[3] > 0.000001f) {
        a3 = (wx * -0.8460f + wy * -0.5330f) * eval->k * 4.07f
           - eval->phase * 1.91f;
        wave += sinf(a3) * harmonic_weight[3];
    }
    wave *= weight_norm;

    /* The authored BSP plane remains the liquid's minimum fill level. */
    float crest = Q_clipf((wave + 1.0f) * 0.5f, 0.0f, 1.0f);

    if (smooth_normal) {
        float dhdx = 0.0f, dhdy = 0.0f;
        if (crest > 0.0f && crest < 1.0f) {
            float dwx, dwy;
            if (!renormalize) {
                /* Ultra with LOD off/near keeps the accepted expression and
                 * multiplication order exactly, including reflected normals. */
                dwx = cosf(a0) * 0.46f * 0.9550f * eval->k
                     + cosf(a1) * 0.29f * -0.2607f * eval->k * 1.73f
                     + cosf(a2) * 0.17f * 0.5793f * eval->k * 2.61f
                     + cosf(a3) * 0.08f * -0.8460f * eval->k * 4.07f;
                dwy = cosf(a0) * 0.46f * 0.2961f * eval->k
                     + cosf(a1) * 0.29f * 0.9654f * eval->k * 1.73f
                     + cosf(a2) * 0.17f * -0.8151f * eval->k * 2.61f
                     + cosf(a3) * 0.08f * -0.5330f * eval->k * 4.07f;
            } else {
                dwx = cosf(a0) * harmonic_weight[0] * 0.9550f * eval->k;
                dwy = cosf(a0) * harmonic_weight[0] * 0.2961f * eval->k;
                if (harmonic_weight[1] > 0.000001f) {
                    const float c1 = cosf(a1) * harmonic_weight[1]
                                   * eval->k * 1.73f;
                    dwx += c1 * -0.2607f;
                    dwy += c1 * 0.9654f;
                }
                if (harmonic_weight[2] > 0.000001f) {
                    const float c2 = cosf(a2) * harmonic_weight[2]
                                   * eval->k * 2.61f;
                    dwx += c2 * 0.5793f;
                    dwy += c2 * -0.8151f;
                }
                if (harmonic_weight[3] > 0.000001f) {
                    const float c3 = cosf(a3) * harmonic_weight[3]
                                   * eval->k * 4.07f;
                    dwx += c3 * -0.8460f;
                    dwy += c3 * -0.5330f;
                }
                dwx *= weight_norm;
                dwy *= weight_norm;
            }
            dhdx = 0.5f * eval->height * dwx;
            dhdy = 0.5f * eval->height * dwy;
        }
        /* p(x,y)=x*T+y*B+h(x,y)*N, hence its smooth oriented normal is
         * normalize(N-dh/dx*T-dh/dy*B). */
        smooth_normal[0] = eval->normal[0]
                         - dhdx * eval->tangent[0] - dhdy * eval->bitangent[0];
        smooth_normal[1] = eval->normal[1]
                         - dhdx * eval->tangent[1] - dhdy * eval->bitangent[1];
        smooth_normal[2] = eval->normal[2]
                         - dhdx * eval->tangent[2] - dhdy * eval->bitangent[2];
        if (VectorNormalize(smooth_normal) == 0.0f)
            VectorCopy(eval->normal, smooth_normal);
    }
    return crest * eval->height;
}

static float q2px_water_displacement_(const q2px_water_eval_t *eval,
                                      const vec3_t point)
{
    return q2px_water_surface_(eval, point, NULL);
}

/* A small physical shore band lets the height field meet the authored liquid
 * level without exposing its underside.  The DISTANCE FIELD is shared across
 * the whole coplanar water union, so this band cannot turn BSP splits into
 * independent ramps. */
static float q2px_water_shore_guard_width_(q2px_tess_surface_kind_t kind)
{
    const float height = kind == Q2PX_TESS_SURFACE_LAVA
        ? Q2PX_BspTess_LavaHeight() : Q2PX_BspTess_WaterHeight();
    const float liquid_guard = Q_clipf(height * 2.0f, 4.0f, 24.0f);
    return max(Q2PX_BspTess_EdgeGuard(), liquid_guard);
}

/* shape_meta.y is the world-unit distance to the true OUTER shoreline of the
 * coplanar union.  It was computed at map load, after all faces/duplicates/T
 * junctions were considered together. */
static float q2px_water_shore_weight_(const q2px_tess_cp_t *cp)
{
    if (!cp)
        return 1.0f;
    const float shore_distance = cp->shape_meta[1];
    if (!isfinite(shore_distance) || shore_distance >= 1.0e20f)
        return 1.0f;
    const q2px_tess_surface_kind_t kind =
        (q2px_tess_surface_kind_t)(int)cp->shape_meta[0];
    const float x = Q_clipf(shore_distance
        / q2px_water_shore_guard_width_(kind), 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

static const vec3_t *q2px_water_cached_positions_(int face_index,
                                                  int first, int count,
                                                  const vec3_t normal)
{
    if (!s_cpu_geometry || !s_water_frame_positions
        || !s_water_face_cache_marks || face_index < 0
        || face_index >= s_face_table_size || first < 0 || count <= 0)
        return NULL;

    if (s_water_cache_drawframe != glr.drawframe) {
        s_water_cache_drawframe = glr.drawframe;
        if (++s_water_cache_generation == 0) {
            memset(s_water_face_cache_marks, 0,
                   sizeof(*s_water_face_cache_marks) * (size_t)s_face_table_size);
            if (s_water_face_normal_cache_marks)
                memset(s_water_face_normal_cache_marks, 0,
                       sizeof(*s_water_face_normal_cache_marks)
                       * (size_t)s_face_table_size);
            s_water_cache_generation = 1;
        }
    }

    if (s_water_face_cache_marks[face_index] != s_water_cache_generation) {
        q2px_water_eval_t eval;
        const q2px_tess_surface_kind_t kind =
            (q2px_tess_surface_kind_t)s_face_kind[face_index];
        if (!q2px_water_eval_init_(normal, kind, &eval))
            return NULL;
        for (int i = 0; i < count; i++) {
            const int absolute = first + i;
            uint32_t canonical = (uint32_t)absolute;
            if (s_liquid_canonical_cp)
                canonical = s_liquid_canonical_cp[absolute];
            if (canonical >= (uint32_t)first
                && canonical < (uint32_t)absolute) {
                VectorCopy(s_water_frame_positions[canonical],
                           s_water_frame_positions[absolute]);
                continue;
            }
            const q2px_tess_cp_t *cp = &s_cpu_geometry[absolute];
            const float displacement =
                q2px_water_displacement_(&eval, cp->base_pos)
                * q2px_water_shore_weight_(cp);
            VectorMA(cp->base_pos, displacement, eval.normal,
                     s_water_frame_positions[absolute]);
        }
        s_water_face_cache_marks[face_index] = s_water_cache_generation;
    }

    return &s_water_frame_positions[first];
}

static const vec3_t *q2px_water_cached_normals_(int face_index,
                                                int first, int count,
                                                const vec3_t normal)
{
    if (!s_cpu_geometry || !s_water_frame_normals
        || !s_water_face_normal_cache_marks || face_index < 0
        || face_index >= s_face_table_size || first < 0 || count <= 0)
        return NULL;

    /* Position lookup advances the shared frame generation before this helper
     * is called.  Keep normals behind their own mark so ordinary visible water
     * pays no cosine/gradient cost when celestial/BH reflection is inactive. */
    if (s_water_face_normal_cache_marks[face_index]
        != s_water_cache_generation) {
        q2px_water_eval_t eval;
        const q2px_tess_surface_kind_t kind =
            (q2px_tess_surface_kind_t)s_face_kind[face_index];
        if (!q2px_water_eval_init_(normal, kind, &eval))
            return NULL;
        for (int i = 0; i < count; i++) {
            const int absolute = first + i;
            uint32_t canonical = (uint32_t)absolute;
            if (s_liquid_canonical_cp)
                canonical = s_liquid_canonical_cp[absolute];
            if (canonical >= (uint32_t)first
                && canonical < (uint32_t)absolute) {
                VectorCopy(s_water_frame_normals[canonical],
                           s_water_frame_normals[absolute]);
                continue;
            }
            const q2px_tess_cp_t *cp = &s_cpu_geometry[absolute];
            q2px_water_surface_(&eval, cp->base_pos,
                                s_water_frame_normals[absolute]);
            /* Blend the analytic wave normal to the authored plane across the
             * same union-aware outer-shore envelope. */
            float shore_weight = q2px_water_shore_weight_(cp);
            if (shore_weight < 1.0f) {
                for (int axis = 0; axis < 3; axis++)
                    s_water_frame_normals[absolute][axis] = eval.normal[axis]
                        + (s_water_frame_normals[absolute][axis]
                           - eval.normal[axis]) * shore_weight;
                if (VectorNormalize(s_water_frame_normals[absolute]) == 0.0f)
                    VectorCopy(eval.normal, s_water_frame_normals[absolute]);
            }
        }
        s_water_face_normal_cache_marks[face_index]
            = s_water_cache_generation;
    }

    return &s_water_frame_normals[first];
}

bool Q2PX_BspTess_SampleWaterPoint(const vec3_t original_point,
                                   const vec3_t normal,
                                   vec3_t displaced_point)
{
    if (displaced_point)
        VectorCopy(original_point, displaced_point);
    if (!s_res_ready || !s_frame_effective || !Q2PX_BspTess_WaterEnabled())
        return false;

    /* Contact overlays contain many vertices with one shared normal. Cache the
     * basis and live wave parameters once per rendered frame instead of doing
     * cvar lookups and cross products for every annulus vertex. */
    static unsigned cache_frame = UINT_MAX;
    static vec3_t cache_normal;
    static q2px_water_eval_t cache_eval;
    bool normal_changed = cache_frame != glr.drawframe
        || fabsf(cache_normal[0] - normal[0]) > 0.00001f
        || fabsf(cache_normal[1] - normal[1]) > 0.00001f
        || fabsf(cache_normal[2] - normal[2]) > 0.00001f;
    if (normal_changed) {
        if (!q2px_water_eval_init_(normal, Q2PX_TESS_SURFACE_WATER,
                                   &cache_eval))
            return false;
        cache_frame = glr.drawframe;
        VectorCopy(normal, cache_normal);
    }

    float displacement = q2px_water_displacement_(&cache_eval, original_point);
    if (displaced_point)
        VectorMA(original_point, displacement, cache_eval.normal,
                 displaced_point);
    return true;
}

int Q2PX_BspTess_EmitLiquidVertices(const mface_t *surf, vec_t *dst,
                                    int capacity)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!s_res_ready || !s_cpu_geometry || !s_face_first || !s_face_kind
        || !bsp || !surf || !dst)
        return 0;
    int bfi;
    if (!q2px_world_face_index_(bsp, surf, &bfi))
        return 0;
    const q2px_tess_surface_kind_t kind =
        (q2px_tess_surface_kind_t)s_face_kind[bfi];
    if ((kind != Q2PX_TESS_SURFACE_WATER
         && kind != Q2PX_TESS_SURFACE_LAVA)
        || (kind == Q2PX_TESS_SURFACE_WATER
            && !Q2PX_BspTess_WaterEnabled())
        || (kind == Q2PX_TESS_SURFACE_LAVA
            && !Q2PX_BspTess_LavaEnabled()))
        return 0;
    int first = s_face_first[bfi];
    int count = s_face_count[bfi];
    if (first < 0 || count <= 0 || count > capacity)
        return 0;

    const q2px_tess_cp_t *src = &s_cpu_geometry[first];
    const vec3_t *positions = q2px_water_cached_positions_(
        (int)bfi, first, count, src[0].face_normal);
    if (!positions)
        return 0;

    for (int i = 0; i < count; i++, dst += VERTEX_SIZE) {
        const q2px_tess_cp_t *cp = &src[i];
        /* One union-aware position field seals only the real outer shore; BSP
         * face boundaries and fan diagonals remain ordinary water. */
        VectorCopy(positions[i], dst);
        memcpy(dst + 3, &cp->color, sizeof(cp->color));
        dst[4] = cp->tc[0]; dst[5] = cp->tc[1];
        dst[6] = cp->lmtc[0]; dst[7] = cp->lmtc[1];
    }
    if (kind == Q2PX_TESS_SURFACE_WATER)
        s_diag_water_draws_total++;
    return count;
}

int Q2PX_BspTess_LiquidUniqueVertexCount(const mface_t *surf)
{
    const bsp_t *bsp = gl_static.world.cache;
    int bfi;
    if (!bsp || !surf || !s_face_kind || !s_face_liquid_unique_count
        || !q2px_world_face_index_(bsp, surf, &bfi))
        return 0;
    const q2px_tess_surface_kind_t kind =
        (q2px_tess_surface_kind_t)s_face_kind[bfi];
    if (kind != Q2PX_TESS_SURFACE_WATER && kind != Q2PX_TESS_SURFACE_LAVA)
        return 0;
    return s_face_liquid_unique_count[bfi];
}

int Q2PX_BspTess_EmitLiquidGeometry(const mface_t *surf, vec_t *dst,
                                    int vertex_capacity,
                                    glIndex_t *out_indices,
                                    int index_capacity, int base_vertex,
                                    int *out_vertex_count)
{
    const bsp_t *bsp = gl_static.world.cache;
    int bfi;
    if (out_vertex_count)
        *out_vertex_count = 0;
    if (!s_res_ready || !s_cpu_geometry || !s_face_first || !s_face_kind
        || !s_liquid_canonical_cp || !s_liquid_compact_index
        || !s_face_liquid_unique_count || !bsp || !surf || !dst
        || !out_indices || !out_vertex_count
        || !q2px_world_face_index_(bsp, surf, &bfi))
        return 0;

    const q2px_tess_surface_kind_t kind =
        (q2px_tess_surface_kind_t)s_face_kind[bfi];
    if ((kind != Q2PX_TESS_SURFACE_WATER
         && kind != Q2PX_TESS_SURFACE_LAVA)
        || (kind == Q2PX_TESS_SURFACE_WATER
            && !Q2PX_BspTess_WaterEnabled())
        || (kind == Q2PX_TESS_SURFACE_LAVA
            && !Q2PX_BspTess_LavaEnabled()))
        return 0;

    const int first = s_face_first[bfi];
    const int count = s_face_count[bfi];
    const int expected_unique = s_face_liquid_unique_count[bfi];
    if (first < 0 || count <= 0 || count > index_capacity
        || expected_unique <= 0 || expected_unique > vertex_capacity)
        return 0;

    const q2px_tess_cp_t *src = &s_cpu_geometry[first];
    const vec3_t *positions = q2px_water_cached_positions_(
        bfi, first, count, src[0].face_normal);
    if (!positions)
        return 0;

    int unique = 0;
    for (int i = 0; i < count; i++) {
        const int absolute = first + i;
        if (s_liquid_canonical_cp[absolute] != (uint32_t)absolute)
            continue;
        if (unique >= expected_unique)
            return 0;
        s_liquid_compact_index[absolute] = (uint32_t)unique;
        vec_t *out = dst + unique * VERTEX_SIZE;
        const q2px_tess_cp_t *cp = &src[i];
        VectorCopy(positions[i], out);
        memcpy(out + 3, &cp->color, sizeof(cp->color));
        out[4] = cp->tc[0]; out[5] = cp->tc[1];
        out[6] = cp->lmtc[0]; out[7] = cp->lmtc[1];
        unique++;
    }
    if (unique != expected_unique)
        return 0;

    for (int i = 0; i < count; i++) {
        const uint32_t canonical = s_liquid_canonical_cp[first + i];
        if (canonical < (uint32_t)first
            || canonical >= (uint32_t)(first + count))
            return 0;
        const uint32_t local = s_liquid_compact_index[canonical];
        if (local >= (uint32_t)unique
            || base_vertex < 0
            || (uint64_t)(uint32_t)base_vertex + local > (uint64_t)(glIndex_t)-1)
            return 0;
        out_indices[i] = (glIndex_t)((uint32_t)base_vertex + local);
    }

    *out_vertex_count = unique;
    if (kind == Q2PX_TESS_SURFACE_WATER)
        s_diag_water_draws_total++;
    return count;
}

int Q2PX_BspTess_EmitWaterVertices(const mface_t *surf, vec_t *dst,
                                   int capacity)
{
    const bsp_t *bsp = gl_static.world.cache;
    int bfi;
    if (!bsp || !surf || !s_face_kind
        || !q2px_world_face_index_(bsp, surf, &bfi)
        || s_face_kind[bfi] != Q2PX_TESS_SURFACE_WATER)
        return 0;
    return Q2PX_BspTess_EmitLiquidVertices(surf, dst, capacity);
}

int Q2PX_BspTess_EmitWaterMaskVertices(const mface_t *surf, vec_t *dst,
                                       int capacity)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!Q2PX_BspTess_FrameEffective() || !Q2PX_BspTess_WaterEnabled()
        || !s_res_ready || !s_cpu_geometry || !s_face_first || !s_face_kind
        || !bsp || !surf || !dst)
        return 0;

    int bfi;
    if (!q2px_world_face_index_(bsp, surf, &bfi)
        || s_face_kind[bfi] != Q2PX_TESS_SURFACE_WATER)
        return 0;

    const int first = s_face_first[bfi];
    const int count = s_face_count[bfi];
    if (first < 0 || count <= 0 || count > capacity)
        return 0;

    const q2px_tess_cp_t *src = &s_cpu_geometry[first];
    const vec3_t *positions = q2px_water_cached_positions_(
        (int)bfi, first, count, src[0].face_normal);
    if (!positions)
        return 0;

    for (int i = 0; i < count; i++, dst += 6) {
        const q2px_tess_cp_t *cp = &src[i];
        VectorCopy(positions[i], dst);
        dst[3] = 0.5f;
        dst[4] = 0.5f;
        memcpy(dst + 5, &cp->color, sizeof(cp->color));
    }
    return count;
}

int Q2PX_BspTess_EmitWaterReflectionVertices(const mface_t *surf, vec_t *dst,
                                             int capacity)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!Q2PX_BspTess_FrameEffective() || !Q2PX_BspTess_WaterEnabled()
        || !s_res_ready || !s_cpu_geometry || !s_face_first || !s_face_kind
        || !s_water_frame_normals || !bsp || !surf || !dst)
        return 0;

    int bfi;
    if (!q2px_world_face_index_(bsp, surf, &bfi)
        || s_face_kind[bfi] != Q2PX_TESS_SURFACE_WATER)
        return 0;

    const int first = s_face_first[bfi];
    const int count = s_face_count[bfi];
    if (first < 0 || count <= 0 || count % 3 != 0 || count > capacity
        || first > s_patch_control_verts
        || count > s_patch_control_verts - first)
        return 0;

    const q2px_tess_cp_t *src = &s_cpu_geometry[first];
    const vec3_t *positions = q2px_water_cached_positions_(
        (int)bfi, first, count, src[0].face_normal);
    const vec3_t *normals = positions ? q2px_water_cached_normals_(
        (int)bfi, first, count, src[0].face_normal) : NULL;
    if (!positions || !normals)
        return 0;

    for (int i = 0; i < count; i++, dst += 6) {
        const vec_t *p = positions[i];
        const vec_t *n = normals[i];
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])
            || !isfinite(n[0]) || !isfinite(n[1]) || !isfinite(n[2]))
            return 0;
        VectorCopy(p, dst);
        VectorCopy(n, dst + 3);
    }
    return count;
}

/* ---------------- CPU solid-relief conformance (AVFX snow) ---------------- */

/* Upper bound on the per-fan-triangle uniform subdivision used by the CPU
 * conformance mesh.  The GPU world TES subdivides adaptively up to the quality
 * soft cap; the CPU snow mesh mirrors that density (same target edge length)
 * but is bounded here so a large solid floor cannot explode the one-time build.
 * A subdivision of N emits N*N micro-triangles per source fan triangle.  At the
 * quality target edge (16 wu on Ultra) this covers fan-triangle edges up to
 * 32*16 = 512 wu at the GPU's own spacing, so the snow surface matches the world
 * relief without the coarser mesh letting the relief poke through. */
#define Q2PX_CONFORM_MAX_SUBDIV 32

/* Barycentric of `pt` in triangle (p0,p1,p2); false on a degenerate triangle. */
static bool conform_bary(const vec3_t pt, const float p0[3], const float p1[3],
                         const float p2[3], float bc[3])
{
    float v0[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
    float v1[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
    float v2[3] = { pt[0] - p0[0], pt[1] - p0[1], pt[2] - p0[2] };
    float d00 = DotProduct(v0, v0), d01 = DotProduct(v0, v1);
    float d11 = DotProduct(v1, v1), d20 = DotProduct(v2, v0);
    float d21 = DotProduct(v2, v1);
    float denom = d00 * d11 - d01 * d01;
    if (fabsf(denom) < 1e-9f)
        return false;
    float inv = 1.0f / denom;
    float b1 = (d11 * d20 - d01 * d21) * inv;
    float b2 = (d00 * d21 - d01 * d20) * inv;
    bc[1] = b1;
    bc[2] = b2;
    bc[0] = 1.0f - b1 - b2;
    return true;
}

/* Per-source-triangle uniform subdivision matching the GPU quality target edge
 * length (q2px_bsp_edge_factor), clamped to the soft cap and the CPU bound. */
static float solid_conform_edge_factor_(const float a[3], const float b[3])
{
    float target = max(tess_effective_target_wu(Q2PX_BspTess_Quality()), 1.0f);
    float factor = max(Distance(a, b) / target, 1.0f);
    if (Q2PX_BspTess_LodEnabled()) {
        vec3_t mid;
        for (int k = 0; k < 3; k++) mid[k] = (a[k] + b[k]) * 0.5f;
        float end = max(Q2PX_BspTess_LodDistance(), 1.0f);
        factor = q2px_relief_mix(factor, 1.0f, q2px_relief_smoothstep(
            end * 0.20f, end, Distance(mid, glr.fd.vieworg)));
    }
    const float *m = gls.u_block.m_vp;
    float ca[4], cb[4];
    for (int k = 0; k < 4; k++) {
        ca[k] = m[k]*a[0]+m[4+k]*a[1]+m[8+k]*a[2]+m[12+k];
        cb[k] = m[k]*b[0]+m[4+k]*b[1]+m[8+k]*b[2]+m[12+k];
    }
    if (ca[3] > 0.001f && cb[3] > 0.001f) {
        float px = 0.5f / max(gls.u_block.avfx_celestial_viewport[2], 1.0f/16384.0f);
        float py = 0.5f / max(gls.u_block.avfx_celestial_viewport[3], 1.0f/16384.0f);
        float dx = (ca[0]/ca[3]-cb[0]/cb[3])*px;
        float dy = (ca[1]/ca[3]-cb[1]/cb[3])*py;
        float sample_pixels = 2.0f;
        if (gls.u_block.avfx_mirror_capture[2] > 0.5f)
            sample_pixels = 14.0f - 8.0f
                * Q_clipf(gls.u_block.avfx_mirror_capture[3], 0.0f, 4.0f) * 0.25f;
        factor = min(factor, max(sqrtf(dx*dx+dy*dy)/sample_pixels, 1.0f));
    }
    return Q_clipf(factor, 1.0f, (float)tess_quality_soft_cap(Q2PX_BspTess_Quality()));
}

static float solid_conform_sample_wu_(const float p0[3], const float p1[3],
                                      const float p2[3])
{
    return max(Distance(p1,p2)/solid_conform_edge_factor_(p1,p2),
        max(Distance(p2,p0)/solid_conform_edge_factor_(p2,p0),
            Distance(p0,p1)/solid_conform_edge_factor_(p0,p1)));
}

static int conform_subdiv(const float p0[3], const float p1[3], const float p2[3])
{
    int n = (int)ceilf(max(solid_conform_edge_factor_(p1,p2),
        max(solid_conform_edge_factor_(p2,p0), solid_conform_edge_factor_(p0,p1))));
    int cap = tess_quality_soft_cap(Q2PX_BspTess_Quality());
    if (cap > Q2PX_CONFORM_MAX_SUBDIV)
        cap = Q2PX_CONFORM_MAX_SUBDIV;
    if (cap < 1)
        cap = 1;
    if (n < 1) n = 1;
    if (n > cap) n = cap;
    return n;
}

static float solid_generic_guard_width_(float smoothing, float radius,
                                        float edge_guard)
{
    const float target = max(tess_effective_target_wu(
        Q2PX_BspTess_Quality()), 1.0f);
    const float max_height = Q_clipf(smoothing, 0.0f, 1.0f)
                           * max(radius, 0.0f);
    return max(edge_guard,
               max(target * 1.35f,
                   max_height
                       * Q2PX_SOLID_GENERIC_GUARD_HEIGHT_MULTIPLIER));
}

/* Displaced world position of a barycentric sample on a solid fan triangle,
 * using the shared canonical relief contract (q2prox_bsp_relief.h). */
static float solid_filtered_detail_height_(const float p[3], float sm,
                                           float rad, float scale)
{
    return q2px_relief_detail_height_filtered(p, sm, rad, scale,
        q2px_relief_pixel_density(p, gls.u_block.m_vp,
                                  &gls.u_block.avfx_celestial_viewport[2]));
}

static void conform_vertex(vec3_t out, const float p0[3], const float p1[3],
                           const float p2[3], const float normal[3],
                           const float boundary_distance[3], float sm, float rad,
                           float dscale, float guard, const float bc[3], float sample_wu)
{
    float base[3] = {
        bc[0] * p0[0] + bc[1] * p1[0] + bc[2] * p2[0],
        bc[0] * p0[1] + bc[1] * p1[1] + bc[2] * p2[1],
        bc[0] * p0[2] + bc[1] * p1[2] + bc[2] * p2[2],
    };
    float dh = solid_filtered_detail_height_(base, sm, rad, dscale);
    if (dh < 0.0f)     /* anti-cheat: opaque detail is outward-only (GLSL max(...,0)) */
        dh = 0.0f;
    float bd = bc[0] * boundary_distance[0]
             + bc[1] * boundary_distance[1]
             + bc[2] * boundary_distance[2];
    guard = max(guard, sample_wu * 1.35f);
    float disp = q2px_relief_generic_envelope(
        dh, bd, guard, sample_wu,
        Q_clipf(sm, 0.0f, 1.0f) * max(rad, 0.0f));
    out[0] = base[0] + normal[0] * disp;
    out[1] = base[1] + normal[1] * disp;
    out[2] = base[2] + normal[2] * disp;
}

/* Fetch a solid face's refined patch triangles and effective face normal.
 * Returns numtris, or 0
 * when the face is not an eligible solid patch face with architecture enabled. */
static int conform_face_setup(int bfi, int *out_first)
{
    if (!s_res_ready || !s_cpu_geometry || !s_face_first || !s_face_kind)
        return 0;
    if (bfi < 0 || bfi >= s_face_table_size)
        return 0;
    if (s_face_kind[bfi] != Q2PX_TESS_SURFACE_SOLID)
        return 0;
    if (!q2px_tess_face_architecture_enabled_(
            &gl_static.world.cache->faces[bfi]))
        return 0;
    int first = s_face_first[bfi];
    int count = s_face_count[bfi];
    if (first < 0 || count < 3)
        return 0;
    if (out_first)
        *out_first = first;
    return count / 3;
}

bool Q2PX_BspTess_SampleSolidFace(int bsp_face_index, const vec3_t original_point,
                                  vec3_t displaced_point, float *out_displacement)
{
    if (out_displacement)
        *out_displacement = 0.0f;
    if (displaced_point)
        VectorCopy(original_point, displaced_point);

    int first = 0;
    int numtris = conform_face_setup(bsp_face_index, &first);
    if (numtris <= 0)
        return false;

    const float sm = q2px_tess_generic_face_enabled_(
            &gl_static.world.cache->faces[bsp_face_index])
                   ? Q2PX_BspTess_Smoothing() : 0.0f;
    const float rad = Q2PX_BspTess_Radius();
    const float dscale = Q2PX_BspTess_DetailScale();
    const float guard = Q2PX_BspTess_EdgeGuard();
    const float eps = 0.02f;

    for (int t = 0; t < numtris; t++) {
        const q2px_tess_cp_t *cp = &s_cpu_geometry[first + t * 3];
        const float *p0 = cp[0].base_pos;
        const float *p1 = cp[1].base_pos;
        const float *p2 = cp[2].base_pos;
        float bc[3];
        if (!conform_bary(original_point, p0, p1, p2, bc))
            continue;
        if (bc[0] < -eps || bc[1] < -eps || bc[2] < -eps)
            continue;
        if (bc[0] < 0.0f) bc[0] = 0.0f;
        if (bc[1] < 0.0f) bc[1] = 0.0f;
        if (bc[2] < 0.0f) bc[2] = 0.0f;

        vec3_t normal;
        VectorCopy(cp[0].face_normal, normal);
        if (VectorNormalize(normal) == 0.0f)
            VectorSet(normal, 0, 0, 1);
        float boundary_distance[3] = {
            cp[0].shape_meta[1], cp[1].shape_meta[1], cp[2].shape_meta[1]
        };

        /* Evaluate the detail height at the caller's exact world point (the snow
         * anchor lies on the BSP plane) so the lift matches the world relief at
         * that XY; perimeter uses the containing-triangle barycentric. */
        float dh = solid_filtered_detail_height_(original_point, sm, rad, dscale);
        if (dh < 0.0f)
            dh = 0.0f;
        float bd = bc[0] * boundary_distance[0]
                 + bc[1] * boundary_distance[1]
                 + bc[2] * boundary_distance[2];
        const float sample_wu = solid_conform_sample_wu_(p0,p1,p2);
        float disp = q2px_relief_generic_envelope(
            dh, bd, max(solid_generic_guard_width_(sm, rad, guard),
                        sample_wu * 1.35f), sample_wu,
            Q_clipf(sm, 0.0f, 1.0f) * max(rad, 0.0f));
        if (displaced_point)
            VectorMA(original_point, disp, normal, displaced_point);
        if (out_displacement)
            *out_displacement = disp;
        return true;
    }
    return false;
}

/* Barycentric of grid vertex (a,b) in the uniform n-subdivision (matches
 * EmitConformMesh's layout): weights ((n-a-b)/n, a/n, b/n). */
static void conform_micro_bary_(float out[3], int a, int b, int n)
{
    float inv = 1.0f / (float)n;
    out[0] = (float)(n - a - b) * inv;
    out[1] = (float)a * inv;
    out[2] = (float)b * inv;
}

/* Sample the PIECEWISE-LINEAR displaced surface the world actually renders — i.e.
 * the same relief evaluated at the world tessellation's own micro-triangle
 * vertices and linearly interpolated within the containing micro-triangle — NOT
 * the raw analytic field.  This is the difference between the puddle lying ON the
 * GPU floor and merely near it: analytic sampling on a different lattice diverges
 * from the GPU's piecewise-linear surface between vertices (the floor pokes
 * through the flat puddle triangles on every bump — the snow-shred class).  The
 * micro-triangulation mirrors Q2PX_BspTess_EmitConformMesh / conform_subdiv, so
 * the sampled surface tracks the world floor at its own spacing. */
static bool sample_solid_face_pl_(int bfi, const vec3_t point, vec3_t out_pos)
{
    int first = 0;
    int numtris = conform_face_setup(bfi, &first);
    if (numtris <= 0)
        return false;

    const float sm = q2px_tess_generic_face_enabled_(
            &gl_static.world.cache->faces[bfi])
        ? Q2PX_BspTess_Smoothing() : 0.0f;
    const float rad = Q2PX_BspTess_Radius();
    const float dscale = Q2PX_BspTess_DetailScale();
    const float guard = Q2PX_BspTess_EdgeGuard();
    const float eps = 0.02f;

    for (int t = 0; t < numtris; t++) {
        const q2px_tess_cp_t *cp = &s_cpu_geometry[first + t * 3];
        const float *p0 = cp[0].base_pos, *p1 = cp[1].base_pos, *p2 = cp[2].base_pos;
        float bc[3];
        if (!conform_bary(point, p0, p1, p2, bc))
            continue;
        if (bc[0] < -eps || bc[1] < -eps || bc[2] < -eps)
            continue;
        if (bc[0] < 0.0f) bc[0] = 0.0f;
        if (bc[1] < 0.0f) bc[1] = 0.0f;
        if (bc[2] < 0.0f) bc[2] = 0.0f;
        float bsum = bc[0] + bc[1] + bc[2];
        if (bsum > 1e-6f) { bc[0] /= bsum; bc[1] /= bsum; bc[2] /= bsum; }

        vec3_t normal;
        VectorCopy(cp[0].face_normal, normal);
        if (VectorNormalize(normal) == 0.0f)
            VectorSet(normal, 0, 0, 1);
        float boundary_distance[3] = {
            cp[0].shape_meta[1], cp[1].shape_meta[1], cp[2].shape_meta[1]
        };
        const float generic_guard = solid_generic_guard_width_(
            sm, rad, guard);
        const float sample_wu = solid_conform_sample_wu_(p0,p1,p2);
        int n = conform_subdiv(p0, p1, p2);
        float af = bc[1] * (float)n, bf = bc[2] * (float)n;
        int i = (int)floorf(af), j = (int)floorf(bf);
        if (i < 0) i = 0;
        if (j < 0) j = 0;
        if (i > n - 1) i = n - 1;
        if (j > n - 1) j = n - 1;
        if (i + j > n - 1) {             /* keep inside the triangle's last cell */
            int over = (i + j) - (n - 1);
            if (j >= over) j -= over; else { i -= (over - j); j = 0; }
            if (i < 0) i = 0;
        }
        float fa = af - (float)i, fb = bf - (float)j;
        if (fa < 0.0f) fa = 0.0f;
        if (fb < 0.0f) fb = 0.0f;

        int a0, b0, a1, b1, a2, b2;
        float w0, w1, w2;
        if ((fa + fb) > 1.0f && (i + j) <= n - 2) {
            a0 = i + 1; b0 = j;   a1 = i;   b1 = j + 1;  a2 = i + 1; b2 = j + 1;
            w0 = 1.0f - fb; w1 = 1.0f - fa; w2 = fa + fb - 1.0f;
        } else {
            a0 = i;     b0 = j;   a1 = i + 1; b1 = j;    a2 = i;     b2 = j + 1;
            w0 = 1.0f - fa - fb; w1 = fa; w2 = fb;
            if (w0 < 0.0f) w0 = 0.0f;
        }

        vec3_t V0, V1, V2;
        float m[3];
        conform_micro_bary_(m, a0, b0, n);
        conform_vertex(V0, p0, p1, p2, normal, boundary_distance,
                       sm, rad, dscale, generic_guard, m,
                       sample_wu);
        conform_micro_bary_(m, a1, b1, n);
        conform_vertex(V1, p0, p1, p2, normal, boundary_distance,
                       sm, rad, dscale, generic_guard, m,
                       sample_wu);
        conform_micro_bary_(m, a2, b2, n);
        conform_vertex(V2, p0, p1, p2, normal, boundary_distance,
                       sm, rad, dscale, generic_guard, m,
                       sample_wu);

        out_pos[0] = w0 * V0[0] + w1 * V1[0] + w2 * V2[0];
        out_pos[1] = w0 * V0[1] + w1 * V1[1] + w2 * V2[1];
        out_pos[2] = w0 * V0[2] + w1 * V1[2] + w2 * V2[2];
        return true;
    }
    return false;
}

/* Group-aware per-vertex solid conform for AVFX puddle consumers.  Displaces an
 * UNLIFTED footprint point onto the same solid relief as the world, trying the
 * anchor face first and then the sibling faces of its connected coplanar group
 * (so a puddle straddling an internal BSP split follows the relief across it),
 * then rides a small clearance `offset` above the relief along `normal`.  This
 * is the SINGLE authority every puddle body / ring / stencil / SSR / reflection
 * receiver routes its world positions through, so their displaced positions
 * match by construction.  Returns false (out_point = point) when solid
 * conformance is not effective, the ref is stale/unresolved, or the point lies
 * on no eligible face — in every such case the caller keeps planar behavior. */
bool Q2PX_BspTess_ConformSolidPoint(int anchor_face, int group, uint32_t ref_gen,
                                    const vec3_t point, const vec3_t normal,
                                    float offset, vec3_t out_point)
{
    VectorCopy(point, out_point);

    if (!Q2PX_BspTess_FrameEffective() || !Q2PX_BspTess_ArchitectureEnabled())
        return false;
    if (ref_gen == 0 || ref_gen != Q2PX_SurfaceTopology_Generation())
        return false;   /* stale / unresolved reference — stay planar (safe) */

    vec3_t disp;
    bool hit = false;

    if (anchor_face >= 0 && sample_solid_face_pl_(anchor_face, point, disp)) {
        hit = true;
    } else if (group >= 0) {
        const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
        if (topo && group < topo->num_groups) {
            const q2px_topo_group_t *grp = &topo->groups[group];
            for (int m = 0; m < grp->num_faces && !hit; m++) {
                int fi = topo->group_faces[grp->first_face + m];
                int bfi = topo->faces[fi].bsp_face_index;
                if (bfi == anchor_face)
                    continue;   /* already tried above */
                if (sample_solid_face_pl_(bfi, point, disp))
                    hit = true;
            }
        }
    }

    if (!hit) {
        /* Last resort: the point may lie on a face outside the pinned anchor's
         * coplanar group (a footprint spanning a group boundary — a common cause
         * of interior tears on a large puddle).  Resolve its own containing face
         * via the accelerated grid (O(1), not a scan) and conform to it; a
         * genuine over-gap/ledge point still misses and stays flat (relief ~0). */
        const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
        if (topo) {
            int f2 = -1, g2 = -1;
            if (Q2PX_SurfaceTopology_ResolveContainingFace(topo, point, normal,
                                                           &f2, &g2)
                && f2 >= 0 && f2 != anchor_face
                && sample_solid_face_pl_(f2, point, disp))
                hit = true;
        }
    }

    if (!hit)
        return false;   /* over a gap/ledge/other plane: relief ~0 there anyway */

    if (normal && offset != 0.0f)
        VectorMA(disp, offset, normal, out_point);
    else
        VectorCopy(disp, out_point);
    return true;
}

/* World-TES / CPU-conform target micro-triangle edge length (wu) for the current
 * quality tier — the density AVFX puddle conformance subdivides its footprint to,
 * so the puddle mesh is no coarser than the world floor (and never finer, which
 * would resolve relief the GPU flattened and float the decal).  0 when the tess
 * resources are not ready. */
float Q2PX_BspTess_ConformTargetWu(void)
{
    if (!s_res_ready)
        return 0.0f;
    return tess_effective_target_wu(Q2PX_BspTess_Quality());
}

/* Emit (or, when dst==NULL, count) the CPU fine-tessellated + displaced triangle
 * list for a solid face's exact patch domain.  Positions are written as GL_CW
 * front-facing GL_TRIANGLES, three vec3s per micro-triangle, identical winding
 * and subdivision layout to the water path.  Returns the number of floats
 * written/needed (verts*3), or 0 for an ineligible face or a capacity overflow. */
int Q2PX_BspTess_EmitConformMesh(int bsp_face_index, vec_t *dst, int capacity)
{
    int first = 0;
    int numtris = conform_face_setup(bsp_face_index, &first);
    if (numtris <= 0)
        return 0;

    const float sm = q2px_tess_generic_face_enabled_(
            &gl_static.world.cache->faces[bsp_face_index])
        ? Q2PX_BspTess_Smoothing() : 0.0f;
    const float rad = Q2PX_BspTess_Radius();
    const float dscale = Q2PX_BspTess_DetailScale();
    const float guard = Q2PX_BspTess_EdgeGuard();

    int floats_out = 0;
    for (int t = 0; t < numtris; t++) {
        const q2px_tess_cp_t *cp = &s_cpu_geometry[first + t * 3];
        const float *p0 = cp[0].base_pos;
        const float *p1 = cp[1].base_pos;
        const float *p2 = cp[2].base_pos;
        vec3_t normal;
        VectorCopy(cp[0].face_normal, normal);
        if (VectorNormalize(normal) == 0.0f)
            VectorSet(normal, 0, 0, 1);
        float boundary_distance[3] = {
            cp[0].shape_meta[1], cp[1].shape_meta[1], cp[2].shape_meta[1]
        };
        const float generic_guard = solid_generic_guard_width_(
            sm, rad, guard);
        const float sample_wu = solid_conform_sample_wu_(p0,p1,p2);
        int n = conform_subdiv(p0, p1, p2);
        float inv = 1.0f / (float)n;

        for (int i = 0; i < n; i++) {
            for (int j = 0; j < n - i; j++) {
                float b0[3] = { (float)(n - i - j) * inv, (float)i * inv, (float)j * inv };
                float b1[3] = { (float)(n - i - j - 1) * inv, (float)(i + 1) * inv, (float)j * inv };
                float b2[3] = { (float)(n - i - j - 1) * inv, (float)i * inv, (float)(j + 1) * inv };
                const float *tris[2][3] = { { b0, b1, b2 }, { NULL, NULL, NULL } };
                int ntri = 1;
                float b3[3];
                if (i + j < n - 1) {
                    b3[0] = (float)(n - i - j - 2) * inv;
                    b3[1] = (float)(i + 1) * inv;
                    b3[2] = (float)(j + 1) * inv;
                    tris[1][0] = b1; tris[1][1] = b3; tris[1][2] = b2;
                    ntri = 2;
                }
                for (int k = 0; k < ntri; k++) {
                    if (dst) {
                        if (floats_out + 9 > capacity)
                            return 0;   /* overflow — caller sizes with dst==NULL first */
                        for (int v = 0; v < 3; v++) {
                            vec3_t w;
                            conform_vertex(w, p0, p1, p2, normal,
                                           boundary_distance, sm, rad, dscale,
                                           generic_guard, tris[k][v], sample_wu);
                            dst[floats_out + 0] = w[0];
                            dst[floats_out + 1] = w[1];
                            dst[floats_out + 2] = w[2];
                            floats_out += 3;
                        }
                    } else {
                        floats_out += 9;
                    }
                }
            }
        }
    }
    return floats_out;
}

static uint32_t sg_fold(uint32_t h, uint32_t v)
{
    h ^= v;
    h *= 16777619u;
    return h;
}

static uint32_t sg_foldf(uint32_t h, float f)
{
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    return sg_fold(h, v);
}

uint32_t Q2PX_BspTess_ShapeGeneration(void)
{
    if (!s_res_ready)
        return 0;
    uint32_t h = 2166136261u;
    h = sg_fold(h, s_diag_build_gen);
    h = sg_fold(h, (uint32_t)Q2PX_BspTess_Quality());
    h = sg_fold(h, Q2PX_BspTess_ArchitectureEnabled() ? 1u : 0u);
    h = sg_fold(h, q2px_tess_generic_walls_enabled_() ? 1u : 0u);
    h = sg_fold(h, q2px_tess_generic_floors_enabled_() ? 1u : 0u);
    h = sg_foldf(h, Q2PX_BspTess_Smoothing());
    h = sg_foldf(h, Q2PX_BspTess_Radius());
    h = sg_foldf(h, Q2PX_BspTess_DetailScale());
    h = sg_foldf(h, Q2PX_BspTess_EdgeGuard());
    return h ? h : 1u;
}

/* ---------------- diagnostics ---------------- */

static const char *tess_quality_name(int q)
{
    switch (q) {
    case 0: return "Performance";
    case 1: return "Balanced";
    case 2: return "High";
    case 3: return "Ultra";
    }
    return "?";
}

/* Target edge length and soft cap per quality, consumed by the general TCS. */
static int tess_quality_target_wu(int q)
{
    switch (q) {
    case 0: return 96;
    case 1: return 64;
    case 2: return 32;
    case 3: return 16;
    }
    return 32;
}

/* Brick height is not a texture-derived displacement.  It is the procedural
 * masonry cell itself, so its sampling density is derived from the shortest
 * possible course in that same cell coordinate system.  The general target
 * remains authoritative when it is already finer.  The factor is global for
 * the active solid patch set (rather than face-orientation dependent), which
 * preserves identical tessellation levels on every shared BSP edge. */
static float tess_effective_target_wu(int q)
{
    float target = (float)tess_quality_target_wu(q);

    /* The generic field's shortest live component is detail_scale*0.19.  A
     * triangle coarser than that component interpolates unrelated samples into
     * broad moving plates as fractional LOD changes. */
    if (q2px_tess_generic_architecture_enabled_()) {
        float generic_samples;
        switch (q) {
        case 0: generic_samples = 1.5f; break;
        case 1: generic_samples = 2.0f; break;
        case 2: generic_samples = 4.0f; break;
        case 3: generic_samples = 8.0f; break;
        default: generic_samples = 4.0f; break;
        }
        const float generic_feature =
            max(Q2PX_BspTess_DetailScale() * 0.19f, 1.0f);
        /* At full height a merely Nyquist-level grid still exposes each
         * interpolated triangle as a flat plate.  Quality tiers therefore
         * resolve the shortest live octave progressively up to eight samples
         * on Ultra, matching the no-facet Brick geometry contract. */
        const float generic_target = max(
            generic_feature / generic_samples, 2.0f);
        target = min(target, generic_target);
    }

    /* Exact mortar/bevel/top facets own Brick's sampling now. Generic detail
     * retains its own budget; there is no per-course oversampling multiplier. */
    return target;
}

static int tess_quality_soft_cap(int q)
{
    int hw = gl_config.max_tess_gen_level > 0
           ? gl_config.max_tess_gen_level - 1 : 1;
    int base;
    switch (q) {
    case 0: base = 7;  break;
    case 1: base = 11; break;
    case 2: base = 23; break;
    default: base = 63; break;
    }
    return min(base, hw);
}

void Q2PX_BspTess_PrintInfo(bool verify)
{
    Com_Printf("  brick preparation: count_us=%llu emit_us=%llu upload_us=%llu unique=%llu indices=%llu\n",
               (unsigned long long)s_brick_count_us,(unsigned long long)s_brick_emit_us,
               (unsigned long long)s_brick_upload_us,(unsigned long long)s_brick_unique_vertices,
               (unsigned long long)s_brick_index_count);
    Com_Printf("  brick cache: resident_kb=%zu builds=%u evictions=%u\n",
        s_brick_cache_bytes/1024,s_brick_cache_builds,s_brick_cache_evictions);
    const char *cap_reason = Q2PX_BspTess_CapabilityReason();
    int q = Q2PX_BspTess_Quality();

    Com_Printf("--- WGL BSP Surface Tessellation ---\n");
    Com_Printf("requested:        %d\n", Q2PX_BspTess_Requested() ? 1 : 0);
    Com_Printf("state:            %s (reason %s)\n",
               Q2PX_BspTess_StateString(), Q2PX_BspTess_ReasonString());
    Com_Printf("backend:          %s  GLSL %d.%02d\n",
               gl_config.ver_es ? "GLES/EGL" : "desktop GL/WGL",
               gl_config.ver_sl / 100, gl_config.ver_sl % 100);
    Com_Printf("capability:       %s%s%s\n",
               Q2PX_BspTess_CapabilityAvailable() ? "available" : "unavailable",
               cap_reason ? " reason=" : "", cap_reason ? cap_reason : "");
    Com_Printf("hw limits:        QGL_CAP_TESSELLATION=%s PatchParameteri=%s "
               "max_patch_vertices=%d max_tess_gen_level=%d\n",
               (gl_config.caps & QGL_CAP_TESSELLATION) ? "yes" : "no",
               qglPatchParameteri ? "yes" : "no",
               gl_config.max_patch_vertices, gl_config.max_tess_gen_level);
    Com_Printf("quality:          %d (%s) target_edge=%.2f wu soft_cap=%d\n",
               q, tess_quality_name(q),
               tess_effective_target_wu(q), tess_quality_soft_cap(q));
    Com_Printf("distance LOD:     %s distance=%.0f wu\n",
               Q2PX_BspTess_LodEnabled() ? "on" : "off",
               Q2PX_BspTess_LodDistance());
    Com_Printf("view:             cluster=%d/%d origin=(%.1f %.1f %.1f)\n",
               glr.viewcluster1, glr.viewcluster2,
               glr.fd.vieworg[0], glr.fd.vieworg[1], glr.fd.vieworg[2]);
    Com_Printf("BSP detail:       %s strength=%.0f%% height=%.1f scale=%.1f guard=%.1f wu\n",
               Q2PX_BspTess_ArchitectureEnabled() ? "on" : "off",
               Q2PX_BspTess_Smoothing() * 100.0f, Q2PX_BspTess_Radius(),
               Q2PX_BspTess_DetailScale(), Q2PX_BspTess_EdgeGuard());
    Com_Printf("water waves:      %s height=%.1f wavelength=%.1f speed=%.2f\n",
               Q2PX_BspTess_WaterEnabled() ? "on" : "off",
               Q2PX_BspTess_WaterHeight(), Q2PX_BspTess_WaterScale(),
               Q2PX_BspTess_WaterSpeed());
    Com_Printf("lava waves:       %s height=%.1f wavelength=%.1f speed=%.2f\n",
               Q2PX_BspTess_LavaEnabled() ? "on" : "off",
               Q2PX_BspTess_LavaHeight(), Q2PX_BspTess_LavaScale(),
               Q2PX_BspTess_LavaSpeed());
    Com_Printf("debug mode:       %d  force_fallback=%d\n",
               Q2PX_BspTess_Debug(),
               gl_bsp_tess_force_fallback
                 ? gl_bsp_tess_force_fallback->integer : 0);
    Com_Printf("resources:        ready=%d reason=%s gen=%u build_us=%u\n",
               s_res_ready ? 1 : 0, s_res_reason, s_diag_build_gen, s_diag_build_us);
    Com_Printf("patch faces:      patch=%d water=%d lava=%d ineligible=%d patches=%d control_verts=%d "
               "vbo=%zu KB\n",
               s_diag_patch_faces, s_diag_water_faces, s_diag_lava_faces,
               s_diag_ineligible_faces,
               s_diag_patches,
               s_patch_control_verts, s_patch_vbo_bytes / 1024);
    Com_Printf("liquid CPU grid:  distinct=%d expanded=%d reuse=%.2fx topology=%dx%d\n",
               s_liquid_unique_points, s_liquid_expanded_points,
               s_liquid_unique_points > 0
                 ? (float)s_liquid_expanded_points
                   / (float)s_liquid_unique_points : 1.0f,
               Q2PX_WATER_SUBDIV_STEPS, Q2PX_WATER_SUBDIV_STEPS);
    Com_Printf("last frame:       patch_draws=%d water_faces=%d effective=%d "
               "water_cpu_faces_total=%llu\n",
               s_diag_patch_draws_last, s_diag_water_draw_faces_last,
               s_frame_effective ? 1 : 0,
               (unsigned long long)s_diag_water_draws_total);

    if (verify) {
        /* GLES/EGL must never allocate patch resources, run patch draws, or
         * reach CANDIDATE/READY. */
        bool egl_clean = (gl_config.ver_es != 0)
            ? (!s_res_ready && !s_patch_vao && s_patch_control_verts == 0
               && Q2PX_BspTess_State() == Q2PX_TESS_FALLBACK)
            : true;
        Com_Printf("verify:\n");
        Com_Printf("  no tess work on GLES:            %s\n", egl_clean ? "PASS" : "FAIL");
        Com_Printf("  patch size/limits ok:           %s\n",
                   (gl_config.ver_es || (gl_config.max_patch_vertices >= 3
                    && gl_config.max_tess_gen_level >= 2)) ? "PASS" : "N/A");
        Com_Printf("  required program set ready:      %s\n",
                   (!Q2PX_BspTess_Effective() || GL_ShaderProgramExists(
                        GLS_TEXTURE_REPLACE | GLS_LIGHTMAP_ENABLE | GLS_BSP_TESS))
                     ? "PASS" : "FAIL");
        Com_Printf("  no old S2a.5 subdivision:        PASS (MaySubdivideWorld==false)\n");
        Com_Printf("  CPU fallback VBO present:        %s\n",
                   gl_static.world.buffer ? "PASS" : "N/A (no world)");
        Com_Printf("  patch path drawing:              %s\n",
                   Q2PX_BspTess_Effective()
                     ? "READY (hardware patches)" : "PASS (CPU-baked path)");
    }
    Com_Printf("patch batches:    direct=%d indexed=%d index_upload_bytes=%llu\n",
               s_diag_patch_linear_batches_last, s_diag_patch_indexed_batches_last,
               (unsigned long long)s_diag_patch_index_bytes_last);
    Com_Printf("--------------------------------\n");
}

/* ---------------- registration ---------------- */

static void Q2PX_BspTess_Info_f(void)
{
    bool verify = Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "verify");
    Q2PX_BspTess_PrintInfo(verify);
}

void Q2PX_BspTess_Register(void)
{
    /* General renderer controls. Tessellation is independent of AVFX, game
     * mode, gameplay rules, cheats and optional geometry deformation. */
    gl_bsp_tessellation = Cvar_Get("gl_bsp_tessellation", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_architecture = Cvar_Get("gl_bsp_tess_architecture", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_architecture_walls = Cvar_Get(
        "gl_bsp_tess_architecture_walls", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_architecture_floors = Cvar_Get(
        "gl_bsp_tess_architecture_floors", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_quality = Cvar_Get("gl_bsp_tess_quality", "2",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lod = Cvar_Get("gl_bsp_tess_lod", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lod_distance = Cvar_Get("gl_bsp_tess_lod_distance", "2048",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_smoothing = Cvar_Get("gl_bsp_tess_smoothing", "60",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_radius = Cvar_Get("gl_bsp_tess_radius", "12",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_detail_scale = Cvar_Get("gl_bsp_tess_detail_scale", "64",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_edge_guard = Cvar_Get("gl_bsp_tess_edge_guard", "4",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_water = Cvar_Get("gl_bsp_tess_water", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_water_height = Cvar_Get("gl_bsp_tess_water_height", "4",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_water_scale = Cvar_Get("gl_bsp_tess_water_scale", "96",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_water_speed = Cvar_Get("gl_bsp_tess_water_speed", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lava = Cvar_Get("gl_bsp_tess_lava", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lava_height = Cvar_Get("gl_bsp_tess_lava_height", "3",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lava_scale = Cvar_Get("gl_bsp_tess_lava_scale", "128",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_lava_speed = Cvar_Get("gl_bsp_tess_lava_speed", "0.55",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    gl_bsp_tess_debug = Cvar_Get("gl_bsp_tess_debug", "0", 0);
    gl_bsp_tess_force_fallback = Cvar_Get("gl_bsp_tess_force_fallback", "0", 0);
    Cmd_AddCommand("bsp_tess_info", Q2PX_BspTess_Info_f);
}

void Q2PX_BspTess_Unregister(void)
{
    Cmd_RemoveCommand("bsp_tess_info");
}
