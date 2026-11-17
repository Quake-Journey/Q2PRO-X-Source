/*
Q2PRO-X AVFX Phase 3b — shared surface field foundation.

A surface_field is a CPU-side coverage / wetness / depth grid
keyed by the (normal, plane-distance) of a world plane and a
material type (puddle / snow).  Multiple per-frame spawn hits on
nearby positions of the same plane accumulate into the same
field's cells, building a continuous wet patch / snow blanket
that the renderer can rasterize as merged geometry instead of a
swarm of independent overlay quads.

Lifetime: fields live as long as their type is active (rain
preset for puddles, snow preset for snow caps).  The reset
helper is called on map change, preset switch, world-gate flip,
and cl_avfx_defaults.

Phase 3b lands the API surface and the cell storage model;
Phase 3c (uniform snow blanket) and Phase 3d (puddle rings on
puddles) consume it for actual rendering.
*/
#pragma once

#include "shared/shared.h"

typedef enum {
    AVFX_FIELD_PUDDLE  = 0,
    AVFX_FIELD_RUNOFF  = 1, /* runoff-fed lower puddles — rendered as blanket overlays
                             * separate from rain puddle decals to avoid mixing visual
                             * styles (ChatGPT design review 2026-05-04 cascade A-lite) */
    AVFX_FIELD_SNOWCAP = 2,
    AVFX_FIELD_TYPE_COUNT
} avfx_field_type_t;

/* Reset every cell of every field for the given material, or
 * for all materials when type == AVFX_FIELD_TYPE_COUNT.
 * Caller passes the diagnostic reason (shows up in
 * `cl_avfx_info`'s last clear reason). */
void AVFX_Field_Reset(avfx_field_type_t type, const char *reason);

/* Submit a single accumulation hit to the surface field of the
 * specified material.  Locates (or allocates) a field bucket
 * matching the (normal, distance) plane, then bumps the coverage
 * value of the cell containing `pos`.  `radius` is the apparent
 * footprint of one drop; `amount` is the per-hit increment in
 * normalised 0..1 units. */
void AVFX_Field_AddHit(avfx_field_type_t type,
                       const vec3_t pos, const vec3_t normal,
                       float radius, float amount, uint32_t seed);

/* Query the current coverage at a world position on a plane
 * (used by the puddle-ring spawn path to decide whether the
 * impact point is "wet enough" to spawn a ring overlay).
 * Returns 0..1; 0 if no field bucket covers the query. */
float AVFX_Field_QueryCoverage(avfx_field_type_t type,
                               const vec3_t pos, const vec3_t normal);

/* Phase 3f — snow footprint carve.  Reduces coverage of snow
 * field cells within (`half_extent_u`, `half_extent_v`) of
 * `center` on the matching plane.  `strength_01` is the per-step
 * carve depth in 0..1 normalised units (0.6 ≈ takes a deep boot
 * print out of an accumulated snow cell).  No-op if no snow field
 * bucket covers the position; safe to call from the AVFX frame
 * loop without checking field state. */
void AVFX_Field_CarveSnow(const vec3_t center, const vec3_t normal,
                          float half_extent_u, float half_extent_v,
                          float strength_01, uint32_t seed);

/* Per-frame age-out: drops stale fields whose last-touch is
 * older than `keep_ms` and clears cells whose individual
 * touch ages past the type's fade window.  Called from the
 * AVFX frame loop; cheap because it only touches the active
 * field list, not every cell. */
void AVFX_Field_Tick(int now_ms, int keep_ms);

/* Phase 3c hook — emit one V_AddAvfxOverlay per dirty cell of
 * the given type.  Phase 3b ships this as a stub (no-op);
 * Phase 3c implements coalesced strip/quad emission. */
void AVFX_Field_EmitOverlays(avfx_field_type_t type);

/* Phase 3A 2026-05-06 — connected snow-mesh patches.  Walks the
 * SNOWCAP buckets, groups cells into 8×8 patches, and emits one
 * `r_avfx_snow_patch_t` descriptor per patch via
 * `V_AddAvfxSnowPatch`.  Replaces per-cell SNOW_VOLUME rendering
 * inside `cl_avfx_snow_mesh_near_wu`.  Workers build patch
 * descriptors; main thread submits to refresh queue.  This is the
 * QUARANTINED legacy path; production GPU snow uses the V2 entry
 * below. */
void AVFX_Field_EmitSnowMeshes(void);

/* Phase B3 2026-05-07 — validated GPU snow carpet mesh.  Builds
 * `r_avfx_snow_patch_t` descriptors with strict cell-validity +
 * adjacency gates: triangles only emit between cells that share a
 * mutual support bit AND have `plane_d` delta below the configured
 * threshold (default 1.5 wu).  Stair/ledge/discontinuity edges are
 * topologically split — the mesh fades to nothing instead of bridging
 * across.  Writes the `R_AVFX_SNOW_PATCH_FLAG_PHASE_B3` flag so the
 * renderer applies `GLS_AVFX_SNOW` (Phase A material) and obeys the
 * per-quad `quad_emit_mask`.  Gated by `cl_avfx_snow_gpu_mesh`. */
void AVFX_Field_EmitSnowMeshesV2(void);

/* Test whether a SNOWCAP cell at (b, gx, gy) has been claimed by the
 * V2 mesh path this frame (i.e. the cell falls inside an emitted patch
 * with at least one connectable quad covering it).  The flat-overlay
 * worker calls this to suppress its own per-cell quads on those cells
 * — preventing double-bright top + base z-fighting.  Returns false
 * when `cl_avfx_snow_gpu_mesh` is off. */
bool AVFX_Field_IsCellMeshOwned(int bucket, int gx, int gy);

/* Phase C4 (2026-05-07) — receiver face-index list export for the
 * refresh-side material pass.  Returns the per-frame snapshot of
 * BSP face indices the C1 inventory considers valid receivers
 * (upward normal, not sky/liquid/transparent, sky-gate accepted).
 * `*out_indices` points to internal storage owned by the AVFX module
 * — the caller does not free it; the data is valid until the next
 * `avfx_receivers_build` call (map change / vid_restart / cvar
 * toggle).  Returns 0 if `cl_avfx_snow_gpu_receivers` is off. */
int CL_AVFX_GetReceiverFaceIndices(const int **out_indices);

/* Phase C4 — world AABB used by the C2 ortho exposure FBO render and
 * needed by the C4 material shader to map fragment world XY/Z back
 * into the FBO sampling space.  Mirrors the padding applied in
 * R_AvfxRenderExposureFBO so client-side and refresh-side stay in
 * sync.  Returns false if `cl.bsp` is null. */
bool CL_AVFX_GetExposureWorldAabb(vec3_t out_mins, vec3_t out_maxs);

/* Phase C7G (Codex 2026-05-08 directive — debug9 or stop) — diagnostic
 * face overlay.  Builds an enriched per-face reason list spanning both
 * the production material list AND faces that were rejected before
 * production (excluded by surf flags / normal / submodel / atlas).
 * Refresh side draws the list when `cl_avfx_snow_gpu_material_debug_mode 9`
 * is active so PO can see — per face — exactly why a tile gets snow,
 * gets weak snow, or gets nothing.  No production rendering is altered;
 * mode 9 is the only consumer. */
typedef enum {
    AVFX_DBG9_RECEIVER              = 0,
    AVFX_DBG9_SPILL_CONNECTED       = 1,
    AVFX_DBG9_SPILL_ATLAS_WEAK      = 2,
    AVFX_DBG9_SPILL_ATLAS_ZERO      = 3,
    AVFX_DBG9_SPILL_NOT_IN_MATERIAL = 4,
    AVFX_DBG9_EXCLUDED_SURF_FLAGS   = 5,
    AVFX_DBG9_EXCLUDED_NORMAL       = 6,
    AVFX_DBG9_EXCLUDED_SUBMODEL     = 7,
    AVFX_DBG9_EXCLUDED_WARP_LIQUID  = 8,
    AVFX_DBG9_OUTSIDE_ATLAS_AABB    = 9,
    AVFX_DBG9_SMALL_FACE_NO_C9      = 10,
    AVFX_DBG9_REASON_COUNT
} avfx_dbg9_reason_t;

typedef struct {
    int     face_index;       /* index into bsp->faces */
    uint8_t reason;           /* avfx_dbg9_reason_t */
    uint8_t is_submodel;      /* 1 = part of bsp->models[1..N] */
    uint8_t is_small_face;    /* set by refresh-side C9 builder */
    uint8_t pad;
} avfx_dbg9_face_t;

typedef struct {
    int receiver;
    int spill_connected;
    int spill_atlas_weak;
    int spill_atlas_zero;
    int spill_not_material;
    int excluded_flags;
    int excluded_normal;
    int excluded_submodel;
    int excluded_warp_liquid;
    int outside_atlas;
    int small_faces;
    /* Edge counters — owned by refresh-side C9 builder, populated via
     * `CL_AVFX_SetDebug9EdgeCounters`. */
    int bsp_shared_edges;
    int small_step_edges;
    int geom_upward_edges;
    int wall_adjacent_edges;
    int exposed_void_edges;
    int hard_step_edges;
    int spill_bridge_edges;
    int submodel_cut_edges;
    int build_ms;
} avfx_dbg9_counters_t;

int CL_AVFX_GetDebug9Faces(const avfx_dbg9_face_t **out_faces);
const avfx_dbg9_counters_t *CL_AVFX_GetDebug9Counters(void);
void CL_AVFX_SetDebug9SmallFaceFlag(int bsp_face_index);
void CL_AVFX_ClearDebug9SmallFaceFlags(void);
void CL_AVFX_SetDebug9EdgeCounters(int bsp_shared, int small_step,
                                   int geom_upward, int wall_adjacent,
                                   int exposed_void, int hard_step,
                                   int spill_bridge, int submodel_cut);

/* Phase C7 (2026-05-07, Codex-directed) — receiver-aware fluffy
 * fringe overlay emission.  Walks SNOWCAP buckets and emits soft
 * surface-aligned FAN8 overlays only at boundary cells (mid-fill +
 * adjacent snow), giving the GPU material mode the organic
 * silhouette the legacy "Шапки" mode had — without re-introducing
 * the per-cell flicker that suppressing the full Шапки emit fixed.
 *
 * Called per-frame after `AVFX_Field_EmitOverlays` when the C4
 * material is on AND `cl_avfx_snow_gpu_fringe 1`.  `fringe_alpha_max`
 * is the peak alpha (0..1) and `fringe_size_wu` is the splat half-
 * width in world units (matches Codex defaults: 0.45 alpha / 56 wu). */
void AVFX_Field_EmitFringeOverlays(float fringe_alpha_max,
                                   float fringe_size_wu);

/* C7 emission counters — per-frame, reset at the start of each
 * `AVFX_Field_EmitFringeOverlays` call.  Read by cl_avfx_info. */
extern int volatile avfx_field_fringe_emitted_tier1;
extern int volatile avfx_field_fringe_emitted_tier2;
extern int volatile avfx_field_fringe_skipped_cap;

/* Phase C3 (2026-05-07) — world-XY snow coverage atlas builder.
 * Walks the active SNOWCAP field buckets and rasterises each cell's
 * coverage byte (0..255) into a single-channel R8 atlas pixel keyed
 * by the cell's world XY mapped through the supplied AABB (which
 * mirrors the C2 exposure FBO's AABB so the same fragment UV samples
 * both textures).  Cells whose plane normal is not upward enough are
 * skipped — only ground-aligned snow contributes coverage.  Atlas
 * memory is owned by the caller; this routine writes coverage bytes
 * via max-blend so multiple fields on the same XY do not clobber
 * each other.  Pixels outside any field stay at their existing
 * value (caller is expected to memset to 0 before each rebuild). */
void AVFX_Field_BuildCoverageAtlas(uint8_t *atlas, int w, int h,
                                   const vec3_t mins, const vec3_t maxs);

/* P1 (Codex 2026-05-10) — coverage atlas dirty-tile path.  Caller
 * provides a tile_dirty bitmap (1 byte/tile, 0=clean / 1=dirty) and
 * tile geometry; PromoteDirty walks all SNOWCAP fields, marks every
 * tile that any dirty cell can splat into, and clears each field's
 * dirty list (bumping its serial).  Returns false if any field
 * overflowed its dirty cap — caller must do a full rebuild instead. */
bool AVFX_Field_CoveragePromoteDirty(uint8_t *tile_dirty,
                                     int tile_w, int tile_h,
                                     int tile_size_px,
                                     int atlas_w, int atlas_h,
                                     const vec3_t mins, const vec3_t maxs,
                                     int *out_dirty_tile_count,
                                     int *out_dirty_pixel_count);

/* P1C/P1D/P1E — per-build telemetry returned by BuildCoverageAtlasCluster.
 * Fields named *_pixels_tested count loop iterations entering the
 * inner-pixel test (after AABB clip); *_pixels_inside count pixels
 * where d² < 1.0 (passed the cheap reject); *_pixels_written count
 * actual atlas writes.  pixels_clipped counts pixels removed from
 * the body+halo iteration AABB by cluster-rect clipping (work avoided).
 * sqrt_calls counts sqrtf invocations (P1E reduces these via d²
 * rejection without changing the visual result). */
typedef struct {
    int candidates;          /* sum of (gx_max-gx_min)*(gy_max-gy_min)
                              * across visited fields */
    int active_candidates;   /* P1D — bits popped from active_rows
                              * inside the candidate range */
    int scanned;             /* passed cov + AABB compute */
    int stamped;             /* passed per-cell tile-AABB intersect */
    int deduped;             /* P1E — always 0 (cross-cluster skip
                              * was unsafe with clipping; removed) */
    int body_pixels_tested;  /* pixels entered body splat inner loop */
    int body_pixels_inside;  /* P1E — passed d² < 1.0 reject */
    int halo_pixels_tested;  /* pixels entered halo splat inner loop */
    int halo_pixels_inside;  /* P1E — passed d² < 1.0 reject */
    int body_pixels_written; /* pixels updated by body splat */
    int halo_pixels_written; /* pixels updated by halo splat */
    int pixels_clipped;      /* pixels removed by cluster-rect clip */
    int tile_intersect_tests;/* avfx_tile_aabb_dirty_ calls */
    int sqrt_calls;          /* P1E — sqrtf invocations */
} avfx_cluster_build_stats_t;

/* P1C (Codex 2026-05-10), updated by P1D — cluster-aware coverage
 * build with active-row iteration + cluster-rect pixel clip + dirty-
 * tile row bitmap.  Caller computes connected-component clusters of
 * the dirty tile bitmap and invokes us once per cluster.
 *
 * Inputs:
 *   atlas / w / h               — destination atlas (CPU staging buf).
 *   mins / maxs                 — same world AABB framing all cells use.
 *   tile_dirty / tile_w / tile_h / tile_size_px
 *                               — full dirty-tile bitmap (kept for
 *                                 backwards compat / debug; the row
 *                                 bitmap below is the hot path).
 *   dirty_tile_rows             — P1D — pre-built row bitmap.
 *                                 Each entry is a uint32_t mask;
 *                                 bit (tx) is 1 iff tile_dirty[ty*tw+tx]
 *                                 is set.  Length: tile_h.  Caller
 *                                 builds once per dirty update, passes
 *                                 to every cluster invocation.
 *   cluster_min_tx..cluster_max_tx, cluster_min_ty..cluster_max_ty
 *                               — cluster's tile-coord bbox (inclusive).
 *
 * Output: *out_stats accumulates this cluster's telemetry.  Caller
 * sums across the cluster loop.  Pass NULL to discard stats.
 *
 * Cross-cluster dedup: cells stamped by a previous cluster carry
 * AVFX_DIRTY_BIT_STAMPED in coverage_dirty_flag; subsequent visits
 * within the same coverage build are skipped.  Caller MUST invoke
 * AVFX_Field_CoverageClearStampMarks() after the last cluster so the
 * STAMPED bits don't leak into the next build.
 *
 * Caller is expected to have already memset the dirty tiles (in
 * `atlas`) to prefill_byte before invoking us. */
void AVFX_Field_BuildCoverageAtlasCluster(
    uint8_t *atlas, int w, int h,
    const vec3_t mins, const vec3_t maxs,
    const uint8_t *tile_dirty, int tile_w, int tile_h, int tile_size_px,
    const uint32_t *dirty_tile_rows,
    int cluster_min_tx, int cluster_min_ty,
    int cluster_max_tx, int cluster_max_ty,
    avfx_cluster_build_stats_t *out_stats);

/* P1C — clear AVFX_DIRTY_BIT_STAMPED on every cell touched by the
 * cluster loop.  Walks each SNOWCAP field's stamped list (or the
 * full grid on per-field overflow) and zeros the STAMPED bit, leaving
 * the INLIST bit untouched.  Call EXACTLY ONCE per coverage build
 * after the last cluster's BuildCoverageAtlasCluster invocation. */
void AVFX_Field_CoverageClearStampMarks(void);

/* P1 — global force-full-rebuild flag, set by AVFX_Field_Reset and
 * by client-side state changes (resolution / prefill / backend
 * switch / first build).  Optimized coverage builder consumes via
 * AVFX_Field_CoverageConsumeFullRebuild() at the start of each
 * build pass. */
void AVFX_Field_CoverageMarkFullRebuildNeeded(void);
bool AVFX_Field_CoverageConsumeFullRebuild(void);

/* P1B (Codex 2026-05-10) — clear all SNOWCAP dirty state.  Called
 * from avfx.c's coverage build after every full-rebuild path:
 *   - Native full rebuild
 *   - Optimized force_full full rebuild
 *   - Optimized overflow fallback full rebuild
 * After this call: every field has count=0, overflow=false, and
 * every cell has coverage_dirty_flag=0.  Without this, dirty state
 * accumulated during Native mode (or during the rebuild itself)
 * would leak into the next Optimized dirty pass. */
void AVFX_Field_CoverageClearDirtyState(void);

/* P1B/P1C telemetry accessors — read by avfx.c's perf snapshot.
 * Cumulative counters (marks/overflows) reset by perf_reset; the
 * last-build candidate/scanned/stamped/deduped/rect_area counters
 * are now owned by avfx.c (returned via BuildCoverageAtlasCluster's
 * out_* pointers and accumulated across the cluster loop).  Only
 * marks/overflows + full_reason cross the module boundary here. */
uint64_t AVFX_Field_CoverageDirtyCellMarks(void);
uint64_t AVFX_Field_CoverageDirtyOverflows(void);
int      AVFX_Field_CoverageFullReasonLast(void);
void     AVFX_Field_CoverageSetFullReason(int reason);
void     AVFX_Field_CoverageResetTelemetry(void);

/* P4B (Codex 2026-05-10) — direct dirty-cell stamping path.
 *
 * P4A's blind cadence batched dirty work into much larger tile/cluster
 * rebuilds, moving cost rather than removing it.  P4B classifies dirty
 * operations:
 *
 *   additive    — coverage byte INCREASED (AddHit-style accumulation).
 *                 Existing atlas pixels only need max-blend restamp
 *                 of the changed cell's splat — no tile clear, no
 *                 candidate-range scan.  Direct path stamps each
 *                 cell exactly once and walks no extra geometry.
 *
 *   destructive — coverage byte DECREASED (CarveSnow / footprint /
 *                 prefill change).  Old max-stamped pixels may need
 *                 to disappear, so direct max-blend isn't enough.
 *                 Caller falls back to the existing P1E cluster
 *                 build, which clears + restamps neighbours.
 *
 * Has/Clear/Has-overflow APIs let avfx.c choose the path before
 * doing any expensive work. */
bool AVFX_Field_CoverageHasDestructive(void);
void AVFX_Field_CoverageClearDestructive(void);
bool AVFX_Field_CoverageHasOverflow(void);
int  AVFX_Field_CoverageCountDirtyCells(void);

/* P4B (Codex 2026-05-10) — direct additive stamp.  Walks each in-use
 * SNOWCAP field's dirty-cell list, stamps body+halo of each cell into
 * the existing CPU atlas using max-blend (P1E d²-reject + plateau
 * sqrt-skip preserved), and tracks the union of touched splat AABBs
 * in *out_upload_*.  After processing, each field's dirty list is
 * cleared via the existing promote helper.
 *
 * Returns false if any in-use SNOWCAP field has the dirty overflow
 * latched — caller must take the cluster fallback in that case
 * (the overflowed list isn't trustworthy).  Caller should pre-check
 * via AVFX_Field_CoverageHasOverflow() to avoid wasted work.
 *
 * Caller must also have decided this batch is purely additive
 * (AVFX_Field_CoverageHasDestructive() == false) before invoking;
 * destructive cells need the cluster fallback for correctness.
 *
 * Outputs (any may be NULL):
 *   *out_cells_stamped   — cells touched (body+halo splat ran).
 *   *out_pixels_tested   — per-pixel inner-loop iterations.
 *   *out_pixels_inside   — passed d² < 1.0 reject.
 *   *out_pixels_written  — atlas writes (max-blend won).
 *   *out_sqrt_calls      — sqrtf invocations.
 *   *out_upload_x0/y0/x1/y1 — bounding rect of touched halo AABBs.
 *                              Caller passes to R_AvfxUploadCoverage-
 *                              AtlasRect.  All zero if nothing stamped. */
bool AVFX_Field_CoverageDirectAdditiveStamp(
    uint8_t *atlas, int w, int h,
    const vec3_t mins, const vec3_t maxs,
    int *out_cells_stamped,
    int *out_pixels_tested, int *out_pixels_inside,
    int *out_pixels_written, int *out_sqrt_calls,
    int *out_upload_x0, int *out_upload_y0,
    int *out_upload_x1, int *out_upload_y1);

/* P1B reason-codes for AVFX_Field_CoverageSetFullReason / FullReasonLast.
 * 0 = none (last build was a dirty update, not a full rebuild).
 * 1 = native    (cl_avfx_backend 0, every-frame full rebuild)
 * 2 = force     (force flag latched: prefill change, alloc, etc.)
 * 3 = overflow  (PromoteDirty returned false → fallback full rebuild)
 * 4 = first     (first frame after coverage atlas (re-)allocation)
 * 5 = backend_flip (cl_avfx_backend changed value this frame). */
#define AVFX_COVERAGE_FULL_REASON_NONE      0
#define AVFX_COVERAGE_FULL_REASON_NATIVE    1
#define AVFX_COVERAGE_FULL_REASON_FORCE     2
#define AVFX_COVERAGE_FULL_REASON_OVERFLOW  3
#define AVFX_COVERAGE_FULL_REASON_FIRST     4
#define AVFX_COVERAGE_FULL_REASON_BACKEND   5

/* Diagnostics counters visible through `cl_avfx_info` under
 * `cl_avfx_world_debug 1`. */
typedef struct {
    int active_fields[AVFX_FIELD_TYPE_COUNT];
    int active_cells [AVFX_FIELD_TYPE_COUNT];
    int dirty_rebuilds;
    int draw_items;
    int hits_accepted;
    int hits_rejected_full;
} avfx_field_stats_t;

extern avfx_field_stats_t avfx_field_stats;

/* Phase 3j (B-lite, 2026-05-06) — snow volume diagnostics, read by
 * `cl_avfx_info`.  Updated atomically by EmitOverlays workers; reset
 * on every EmitOverlays(SNOWCAP) call.  Heights are kept in
 * fixed-point to avoid float-atomic plumbing. */
extern int volatile avfx_field_snow_volume_count;
extern int volatile avfx_field_snow_flat_count;
extern int volatile avfx_field_snow_height_sum_q12;   /* sum of h*4096 over volume cells */
extern int volatile avfx_field_snow_height_max_q8;    /* max h*256 over volume cells */

/* Phase 3A — snow-mesh diagnostics (atomic, read by `cl_avfx_info`).
 * Reset at the start of every `AVFX_Field_EmitSnowMeshes()` call. */
extern int volatile avfx_field_snow_mesh_patches;
extern int volatile avfx_field_snow_mesh_verts;
extern int volatile avfx_field_snow_mesh_culled;
extern int volatile avfx_field_snow_mesh_overflow;

/* Phase B3 V2 — adjacency-gate diagnostics (atomic, read by
 * `cl_avfx_info` when `cl_avfx_snow_gpu_mesh_debug 1`).  Reset at
 * the start of every `AVFX_Field_EmitSnowMeshesV2()` call. */
extern int volatile avfx_field_v2_mesh_patches;
extern int volatile avfx_field_v2_mesh_quads_emitted;
extern int volatile avfx_field_v2_mesh_quads_skipped_invalid_cell;
extern int volatile avfx_field_v2_mesh_quads_skipped_planed;
extern int volatile avfx_field_v2_mesh_quads_skipped_support;
extern int volatile avfx_field_v2_mesh_cells_owned;

/* Phase B — per-cell SNOWCAP displacement diagnostics.  Reset at
 * the start of every `AVFX_Field_EmitOverlays(SNOWCAP)` call.
 * `reach`     = times the worker's Phase B disp_on block was entered;
 * `displaced` = SNOWCAP overlays that received `volume_height > 0`;
 * `max_h_q8`  = peak displacement height × 256 (wu × 256 fixed);
 * `max_dep`   = peak `c->depth` byte seen at the disp block. */
extern int volatile avfx_field_snowcap_disp_reach_count;
extern int volatile avfx_field_snowcap_displaced_count;
extern int volatile avfx_field_snowcap_max_h_q8;
extern int volatile avfx_field_snowcap_max_depth;
/* Snapshot of the Setup-side ctx.disp_on / disp_h_max_wu values so
 * cl_avfx_info can prove the snapshot was correct independent of any
 * worker-side gate.  Updated at the START of every EmitOverlays(SNOWCAP). */
extern int   volatile avfx_field_snowcap_setup_disp_on;
extern int   volatile avfx_field_snowcap_setup_h_max_q8;
extern int   volatile avfx_field_snowcap_setup_emit_calls;
extern int   volatile avfx_field_snowcap_setup_in_use;
/* Z-range of emitted patches in fixed-point Q4 (×16 wu/unit) so the
 * `cl_avfx_info` line can show whether mesh patches actually sit on
 * world surfaces vs tracking player altitude. */
extern int volatile avfx_field_snow_mesh_z_min_q4;
extern int volatile avfx_field_snow_mesh_z_max_q4;
