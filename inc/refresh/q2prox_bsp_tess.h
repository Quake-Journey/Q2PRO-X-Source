/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_bsp_tess.h - general WGL BSP hardware tessellation.
 *
 * A deep module: callers ask a small question set — is tessellation the
 * effective render path, does this face have a patch range, bind/restore the
 * patch arrays — while BSP topology consumption, patch packing, WGL resources,
 * shader-stage integration, edge policy, fallback reasoning and diagnostics
 * stay behind the interface.
 *
 * Backend contract (intentional asymmetry):
 *   win32wgl + capability + successful prewarm -> hardware triangle patches;
 *   win32wgl without a required gate           -> accepted CPU-baked fallback;
 *   win32egl / any GLES context                 -> accepted CPU-baked fallback,
 *                                                  reason "gles_backend" (not an error).
 *
 * The normal CPU world VBO is always built and remains the immediate fallback
 * even on a capable WGL context; nothing here replaces it.
 */

#pragma once

#include "common/bsp.h"
#include "shared/shared.h"

/* Requested vs effective are different states (research §"Rendering And
 * Fallback State").  Rendering uses the patch path only in READY. */
typedef enum {
    Q2PX_TESS_OFF,        /* user disabled */
    Q2PX_TESS_FALLBACK,   /* expected unsupported backend/capability (EGL etc.) */
    Q2PX_TESS_CANDIDATE,  /* capability present; patch resources/programs preparing */
    Q2PX_TESS_READY,      /* resources and every required program are valid */
    Q2PX_TESS_FAILED,     /* context-local failure; CPU fallback locked until vid_restart */
} q2px_tess_state_t;

void Q2PX_BspTess_Register(void);
void Q2PX_BspTess_Unregister(void);

/* True when the desktop WGL context can actually run tessellation shaders
 * (desktop GL, QGL_CAP_TESSELLATION, qglPatchParameteri, GLSL >= 4.00, and the
 * queried patch/gen-level limits).  Never true on GLES/EGL. */
bool Q2PX_BspTess_CapabilityAvailable(void);
/* All four-stage compiler/cache entry points must obey this context gate. */
bool Q2PX_BspTess_CompileAllowed(void);

/* NULL when capable; otherwise a short machine reason ("gles_backend",
 * "no_tess_capability", "glsl_too_old", "patch_vertices_limit", ...). */
const char *Q2PX_BspTess_CapabilityReason(void);

/* The full effective-state resolution (cvar + capability + resources). */
q2px_tess_state_t Q2PX_BspTess_State(void);
const char *Q2PX_BspTess_StateString(void);
const char *Q2PX_BspTess_ReasonString(void);

/* Shared renderer request: general master OR independent Brick geometry.
 * Feature permissions still require their own master/child gates. */
bool Q2PX_BspTess_Requested(void);

/* Shorthand for State() == READY — the only state that draws patches. */
bool Q2PX_BspTess_Effective(void);

/* Quality / LOD / debug accessors consumed by the patch shader path. */
int   Q2PX_BspTess_Quality(void);       /* 0=Performance 1=Balanced 2=High 3=Ultra */
bool  Q2PX_BspTess_ArchitectureEnabled(void); /* solid BSP relief child master */
bool  Q2PX_BspTess_LodEnabled(void);
float Q2PX_BspTess_LodDistance(void);
float Q2PX_BspTess_Smoothing(void);       /* 0..1 */
float Q2PX_BspTess_Radius(void);
float Q2PX_BspTess_MaxOutwardDisplacement(void);
/* The same bound split by surface kind: solid faces (generic relief plus brick
 * volume) and liquid surfaces (water / lava waves).  The total above is the
 * larger of the two. */
float Q2PX_BspTess_MaxSolidOutwardDisplacement(void);
float Q2PX_BspTess_MaxLiquidOutwardDisplacement(void);
          /* 0..32 world units */
float Q2PX_BspTess_DetailScale(void);     /* 8..256 world units */
float Q2PX_BspTess_EdgeGuard(void);       /* 0.5..32 world units */
bool  Q2PX_BspTess_WaterEnabled(void);  /* general master AND water child */
float Q2PX_BspTess_WaterHeight(void);     /* 0..16 world units */
float Q2PX_BspTess_WaterScale(void);      /* 16..512 world units */
float Q2PX_BspTess_WaterSpeed(void);      /* 0..4 */
bool  Q2PX_BspTess_LavaEnabled(void);   /* general master AND lava child */
float Q2PX_BspTess_LavaHeight(void);      /* 0..16 world units */
float Q2PX_BspTess_LavaScale(void);       /* 16..512 world units */
float Q2PX_BspTess_LavaSpeed(void);       /* 0..4 */
int   Q2PX_BspTess_Debug(void);         /* 0..3, non-archive */

/* Standalone renderer diagnostics used by `bsp_tess_info`. */
void Q2PX_BspTess_PrintInfo(bool verify);

/* ---- render-side (refresh) ---- */

/* GL (re)init / teardown — owns all patch GL objects. */
void Q2PX_BspTess_Init(void);
void Q2PX_BspTess_Shutdown(void);

/* The world VBO changed (map load / rebuild / free): drop patch resources so
 * they rebuild against the fresh geometry. */
void Q2PX_BspTess_WorldChanged(void);

/* Build the immutable patch topology/VBO while the map-loading preparation
 * window still owns the screen.  This is idempotent and capability/request
 * gated; BeginFrameWorld remains the safety fallback, never the normal owner
 * of a multi-second first-frame build. */
void Q2PX_BspTess_PrewarmResources(void);
void Q2PX_BspTess_RefreshSurfaceMaterialSidecar(void);

/* Called at the start of the main static-world draw.  Lazily builds patch
 * resources when the feature should be effective and latches the per-frame
 * effective flag for GL_DrawFace. */
void Q2PX_BspTess_BeginFrameWorld(void);

/* Cached "effective this frame" — cheap per-face query for the world batcher. */
bool Q2PX_BspTess_FrameEffective(void);

/* Returns the patch control-vertex range for an eligible static-world face, or
 * false for an ineligible/CPU face.  first_control/control_count index the
 * dedicated patch VBO. */
bool Q2PX_BspTess_GetFaceRange(const mface_t *surf,
                                 uint32_t *first_control,
                                 uint32_t *control_count);

/* True only for a solid patch face that must retain its exact textured CPU
 * BSP face as an occlusion underlay before the displaced overlay is drawn.
 * Water is intentionally false: it remains a single patch/material pass. */
bool Q2PX_BspTess_FaceNeedsUnderlay(const mface_t *surf);

/* Bounded silhouette continuation for displaced solid relief. The ordinary
 * BSP/PVS traversal remains the only owner of flat world geometry.  These
 * calls derive at most one canonical shared-edge neighbour ring from the
 * faces that traversal actually selected; callers submit the returned faces
 * as patch overlays only.  A face already present in the visible set is never
 * returned.  The ring is empty unless generic architecture or Brick geometry
 * is active; pre-refined patches and protected real creases keep the bounded
 * neighbour safe without expanding the rest of the hidden world. */
void Q2PX_BspTess_SilhouetteRingBegin(void);
void Q2PX_BspTess_SilhouetteRingMarkVisible(const mface_t *surf);
int Q2PX_BspTess_SilhouetteRingCount(void);
const mface_t *Q2PX_BspTess_SilhouetteRingFace(int index);

/* Maximum enabled solid/liquid displacement that the normal BSP node frustum
 * traversal must include this frame. Zero unless WGL tessellation is effective;
 * distance LOD changes density but never removes this physical envelope. */
float Q2PX_BspTess_WorldCullExpansion(void);

/* Draw a batch of eligible faces as GL_PATCHES.  Called from GL_Flush3D after
 * the four-stage program + textures are bound; binds the dedicated patch
 * VAO/EBO, streams the control indices, issues the patch draw, and restores the
 * engine VAO + GL binding caches. */
void Q2PX_BspTess_DrawPatchBatch(const glIndex_t *indices, int numindices);

/* Emit map-load-subdivided, CPU-animated water or lava into the engine's
 * ordinary 8-float dynamic world layout.  Both liquids use the same proven
 * fixed micro-triangle topology and union-aware shore seal; their live wave
 * controls remain independent. */
int Q2PX_BspTess_EmitLiquidVertices(const mface_t *surf, vec_t *dst,
                                    int capacity);
/* Compact equivalent for the visible WGL liquid draw: writes every distinct
 * 8x8 grid point once and preserves the accepted expanded triangle topology
 * through indices. */
int Q2PX_BspTess_LiquidUniqueVertexCount(const mface_t *surf);
int Q2PX_BspTess_EmitLiquidGeometry(const mface_t *surf, vec_t *dst,
                                    int vertex_capacity,
                                    glIndex_t *out_indices,
                                    int index_capacity, int base_vertex,
                                    int *out_vertex_count);

/* Water-only compatibility entry point.  Reflection/contact users deliberately
 * remain water-only and must not start accepting lava through this API. */
int Q2PX_BspTess_EmitWaterVertices(const mface_t *surf, vec_t *dst,
                                   int capacity);

/* Emit the same animated water triangles in the compact 6-float effect layout
 * used by reflection stencil masks (xyz, uv, packed RGBA).  This keeps model and
 * celestial reflections attached to the visible wave instead of the authored
 * flat BSP plane. */
int Q2PX_BspTess_EmitWaterMaskVertices(const mface_t *surf, vec_t *dst,
                                       int capacity);

/* Emit the same animated triangle positions plus the canonical analytic smooth
 * height-field normal (xyz + normal xyz) for celestial/Black-Hole reflection.
 * Strictly requires both the effective global tessellation path and its water
 * child switch; otherwise returns zero and the caller uses the planar fallback. */
int Q2PX_BspTess_EmitWaterReflectionVertices(const mface_t *surf, vec_t *dst,
                                             int capacity);

/* Move one BSP-water contact point onto the exact animated surface used by
 * Q2PX_BspTess_EmitWaterVertices this frame.  The input may already contain a
 * small normal lift for depth separation; that lift is preserved above the
 * wave.  Returns false and copies the input unchanged when geometric water is
 * inactive.  Intended for explicitly tagged rain/snow/weapon contact overlays,
 * never for puddle rings. */
bool Q2PX_BspTess_SampleWaterPoint(const vec3_t original_point,
                                   const vec3_t normal,
                                   vec3_t displaced_point);

/* External patch draw for an AVFX material that renders on the same tessellated
 * relief as the world.  Caller binds its own program + textures + uniforms;
 * Begin binds the dedicated patch VAO (+ GL_PATCH_VERTICES) and uploads the
 * shared uniform block, DrawRange issues GL_PATCHES over a face's control-point
 * range from Q2PX_BspTess_GetFaceRange, End restores the engine VAO + VA_3D. */
void Q2PX_BspTess_BeginPatchDraw(void);
void Q2PX_BspTess_DrawPatchRange(uint32_t first, uint32_t count);
void Q2PX_BspTess_EndPatchDraw(void);

/* ---- CPU solid-relief conformance (shared with the world TES) ---- */

/* Displace a world point that lies on an eligible solid BSP face onto the exact
 * same relief the world tessellation-evaluation shader produces (shared
 * q2prox_bsp_relief.h contract: same source fan triangle, same protected-edge
 * weight, outward-only along the effective face normal).  Returns false and
 * leaves displaced_point = original_point when the face is not an eligible solid
 * patch face, the point is outside it, tessellation is not READY, or
 * gl_bsp_tess_architecture is off — in every such case the caller keeps its
 * current planar behavior.  displaced_point / out_displacement may be NULL. */
bool Q2PX_BspTess_SampleSolidFace(int bsp_face_index, const vec3_t original_point,
                                  vec3_t displaced_point, float *out_displacement);

/* Group-aware per-vertex solid conform used by every AVFX puddle consumer (body,
 * rings, stencil/SSR/model/celestial reflection receivers) so they share ONE
 * displacement authority.  Displaces an UNLIFTED footprint `point` onto the same
 * solid relief as the world — trying `anchor_face` (a cl.bsp->faces index) then
 * the sibling faces of connected coplanar `group` (or -1) so a footprint
 * crossing an internal BSP split stays continuous — then adds a small clearance
 * `offset` along `normal`.  `ref_gen` is the topology generation the caller's
 * ref was resolved under; a mismatch (or ineffective conformance) yields false
 * with out_point = point, i.e. the caller keeps planar behavior.  Never
 * resolves faces itself (no BSP scan): the anchor/group come from the cached
 * overlay ref pinned at spawn. */
bool Q2PX_BspTess_ConformSolidPoint(int anchor_face, int group, uint32_t ref_gen,
                                    const vec3_t point, const vec3_t normal,
                                    float offset, vec3_t out_point);

/* Target micro-triangle edge length (wu) the world floor is tessellated to at the
 * current quality tier; AVFX puddle body subdivision matches this so its mesh is
 * no coarser than the GPU floor.  Returns 0 when tessellation is not ready. */
float Q2PX_BspTess_ConformTargetWu(void);

/* Emit (dst != NULL) or size (dst == NULL) the CPU fine-tessellated + displaced
 * triangle list for a solid face's exact patch domain, so an AVFX material can
 * be drawn ON the displaced relief with an unchanged flat vertex shader.
 * Positions are GL_CW front-facing GL_TRIANGLES, three vec3 (9 floats) per
 * micro-triangle, using the same displacement contract and subdivision layout as
 * the world path.  Returns the float count written/needed (verts*3), or 0 for an
 * ineligible face or a capacity overflow.  Call once with dst==NULL to size. */
int Q2PX_BspTess_EmitConformMesh(int bsp_face_index, vec_t *dst, int capacity);

/* Monotonic key that changes whenever the conformance geometry would differ
 * (topology generation + quality + smoothing/radius/detail_scale/edge_guard +
 * architecture flag).  Consumers cache CPU conformance meshes keyed on this and
 * on their own overlay/face identity; camera motion and FOV never change it. */
uint32_t Q2PX_BspTess_ShapeGeneration(void);
