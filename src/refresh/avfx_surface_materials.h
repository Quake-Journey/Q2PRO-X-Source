/*
 * Q2PRO-X 1.5 AVFX Surface Materials — refresh (GPU) half, internal API.
 *
 * Consumes the per-frame snapshot published by the client at the client->refresh
 * seam (R_AvfxSurfaceMaterials_Publish, declared in refresh.h). Owns the future
 * topology-derived metadata table, sidecar streams, material textures, the shared
 * evaluator and prewarm hooks. M1 = MOLD; cold OFF constructs nothing.
 */
#ifndef REFRESH_AVFX_SURFACE_MATERIALS_H
#define REFRESH_AVFX_SURFACE_MATERIALS_H

#include "gl.h"

typedef enum {
    R_SURFMAT_OFF = 0,
    R_SURFMAT_PREPARING,
    R_SURFMAT_READY,
    R_SURFMAT_FAILED,
} r_surfmat_state_t;

/* Read-only access to the last published snapshot (NULL before first publish). */
const r_avfx_surface_materials_t *R_AvfxSurfaceMaterials_Snapshot(void);
/* Effective request predicate — short-circuits before any GPU resource work. */
bool R_AvfxSurfaceMaterials_Requested(void);
bool R_AvfxSurfaceMaterials_DrawArmed(void);
r_surfmat_state_t R_AvfxSurfaceMaterials_State(void);
/* THE single shader-state resolver (Codex ruling 2026-08-03).  `requested_mask`
 * is always EXPLICIT: a real draw passes the currently published mask, while
 * prewarm / existence / capability queries pass the mask they are asking about.
 * The returned state carries a final specialization SLOT, and the slot names
 * the exact family mask the program is generated for.  Slot 0 is permanently
 * the all-families mask, so an exhausted table still resolves to a correct
 * (only expensive) program rather than to a wrong one. */
glStateBits_t R_AvfxSurfaceMaterials_ResolveShaderState(glStateBits_t raw,
                                                        uint32_t requested_mask);
/* The generator's side of the same seam: the exact family mask a resolved
 * slot stands for.  The source generator MUST derive its per-family compile
 * switches from this and never from the slot number itself. */
uint32_t R_AvfxSurfaceMaterials_SlotFamilyMask(unsigned slot);
/* Specialization-table diagnostics with real sinks: slots in use, evictions,
 * programs dropped by those evictions and lookups for a never-allocated slot.
 * The last one must stay 0 — an all-family fallback would show up here. */
void R_AvfxSurfaceMaterials_SlotStats(uint32_t *evictions, uint32_t *dropped,
                                      uint32_t *unknown, uint32_t *used);
/* Whether the slot omits the analytic Crawlers block because the selected
 * fixed-Snake profile is owned completely by the prepared geometric renderer. */
bool R_AvfxSurfaceMaterials_SlotOmitsAnalyticCrawlers(unsigned slot);
/* Whether the slot currently stands for a family mask.  A diagnostic that
 * regenerates a program from a remembered key needs this: a released slot
 * (map change, materials off) answers with the all-family fallback. */
bool R_AvfxSurfaceMaterials_SlotInUse(unsigned slot);
/* The mask a REAL draw must resolve with. */
uint32_t R_AvfxSurfaceMaterials_PublishedMask(void);
/* Per-face eligibility for the GLS_AVFX_SURFACE_MATERIALS statebit. */
bool R_AvfxSurfaceMaterials_WantsFace(const mface_t *surf);
/* Per-view conservative whole-face distance gate.  It only removes the
 * material shader from a local draw-state copy when the complete BSP face,
 * including the maximum supported relief allowance, lies beyond the smooth
 * fragment fade.  Boundary-crossing faces stay on the material shader. */
glStateBits_t R_AvfxSurfaceMaterials_FilterFaceDrawState(
    glStateBits_t state, const mface_t *surf, const vec3_t vieworg);
/* Per-face Brick geometry request used by the BSP tessellation owner. */
bool R_AvfxSurfaceMaterials_BrickGeometryWantsFace(const mface_t *surf);

/* The single GL_Flush3D draw seam (Codex 2026-07-22 §3): filter a LOCAL state copy,
 * begin the private material bind, run the existing draw, end (disable slot 14). */
glStateBits_t R_AvfxSurfaceMaterials_FilterDrawState(glStateBits_t state, bool is_patch);
bool R_AvfxSurfaceMaterials_BeginBspDraw(glStateBits_t filtered_state, bool is_patch);
/* ANGLE's large multi-family evaluator can legally link yet discard opaque
 * receivers.  The batcher protects the scene with one ordinary BSP underlay,
 * then replays material-bearing faces depth-read-only over that exact depth. */
bool R_AvfxSurfaceMaterials_BeginEglOpaqueUnderlay(void);
/* A Coverings / Post / Crawlers / snow-top overlay replay is being drawn. */
bool R_AvfxSurfaceMaterials_OverlayReplayActive(void);
void R_AvfxSurfaceMaterials_EndEglOpaqueUnderlay(void);
void R_AvfxSurfaceMaterials_BeginEglMaterialOverlay(void);
void R_AvfxSurfaceMaterials_EndEglMaterialOverlay(void);
/* Mirror's custom fragment program owns the historical metadata unit for its
 * planar bloom sampler.  Bind only the current generation's metadata on the
 * caller-selected non-conflicting unit; false keeps the receiver fail-closed. */
bool R_AvfxSurfaceMaterials_BindPatchMetadata(int tmu);
void R_AvfxSurfaceMaterials_EndBspDraw(bool ordinary_attr_bound);

/* WGL patch face-id sidecar (owned/attached by the tess module §4). The tess module
 * gates its build on R_AvfxSurfaceMaterials_Requested() (declared above). */
uint32_t R_AvfxSurfaceMaterials_PatchFaceRecord(int bfi);
void     R_AvfxSurfaceMaterials_SetPatchSidecarReady(bool ready);
/* Loading-time resource preparation (named shader-prewarm step; never per-frame). */
void R_AvfxSurfaceMaterials_PrepareGeneration(void);
/* Loading-only exact-program handshake. The named real BSP pass temporarily
 * authorizes one otherwise fail-closed material draw, then publishes READY only
 * after that exact production state exists in the shader cache. */
bool R_AvfxSurfaceMaterials_BeginProgramWarmDraw(bool bloom_output,
                                                 uint32_t replay_family,
                                                 bool force_no_depth_mrt,
                                                 bool force_alpha_overlay);
bool R_AvfxSurfaceMaterials_EndProgramWarmDraw(glStateBits_t actual_state,
                                               bool drew_material);
glStateBits_t R_AvfxSurfaceMaterials_ProgramWarmShaderState(glStateBits_t state);
int R_AvfxSurfaceMaterials_ProgramWarmShaderLayout(void);
/* Called at the tail of upload_world_surfaces() to keep the face-id sidecar
 * aligned to the final world vertex count. */
void R_AvfxSurfaceMaterials_WorldUploaded(void);
/* Called from GL_FreeWorld — drop the map-keyed sidecar + metadata. */
void R_AvfxSurfaceMaterials_FreeWorldResources(void);
/* Release every GL id / private state at renderer teardown or vid_restart. */
void R_AvfxSurfaceMaterials_Shutdown(void);
/* Chain diagnostic for Surface Coverings; zero cost until invoked. */
void R_AvfxSurfaceCoverings_Info_f(void);
/* Reapply live wall filtering to already resident packed texture arrays. */
void R_AvfxSurfaceMaterials_UpdateTextureFiltering(void);
/* Shared image residency only; does not enable any surface layer/evaluator. */
bool R_AvfxSurfaceMaterials_ObjectTextures(unsigned *albedo, unsigned *normal, int *base);
/* Draw geometric members of the Surface Materials family.  Kept behind this
 * deep-module seam so main.c never depends on a species-private renderer. */
void R_AvfxSurfaceMaterials_DrawGeometry(void);
/* Replay Surface Coverings over the current view's already-drawn BSP.  The
 * module owns face selection, compact shader state and complete restoration;
 * callers only choose the authoritative post-world seam. */
void R_AvfxSurfaceMaterials_DrawCoverings(void);
/* ANGLE-only ordered replay for the families which physically follow Surface
 * Coverings.  The module owns the exact requested mask and premultiplied
 * top-composite; callers only preserve the fixed compositor seam. */
void R_AvfxSurfaceMaterials_DrawPostCoverings(void);
/* ANGLE-only analytic Crawlers replay. Native WGL remains in the accepted
 * universal/tessellated compositor; callers use the same post-world seam. */
void R_AvfxSurfaceMaterials_DrawCrawlers(void);

/* Loading-only selector for BeginProgramWarmDraw.  This is deliberately outside
 * the public family byte: it asks the module for the current ordered post mask. */
#define SURFMAT_REPLAY_POST_COVERINGS 0x80000000u
/* Re-composite the existing analytic wildlife over the accepted snow material.
 * `snow_material_visible` is the material pass's observed draw result, not a
 * cvar guess. No new wildlife or alternate route simulation is created. */
void R_AvfxSurfaceMaterials_DrawSnowTopWildlife(bool snow_material_visible);

#endif /* REFRESH_AVFX_SURFACE_MATERIALS_H */
