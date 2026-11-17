/*
Q2PRO-X AVFX Phase 3b — shared surface field implementation.

This is the foundation primitive recommended by ChatGPT's Phase 3
architecture response (see
`O:\Claude2\q2pro\doc\research\research_2026-04-30_avfx_phase3_architecture_response_ru.md`).

Phase 3b ships:
  - field bucket storage with per-plane keying;
  - hit accumulation API (AddHit) that bumps cell coverage;
  - query API (QueryCoverage) for puddle-ring spawning (3d);
  - tick / age-out;
  - diagnostics counters.

Rendering (EmitOverlays) is a stub here — Phase 3c (uniform snow
blanket) and Phase 3d (puddle rings on puddles) implement it
type-specifically.

Cell sizing follows the architecture brief: 32 wu cells, 64×64
grid per field bucket = 2048×2048 wu coverage per field.  q2dm1-
sized maps fit in 1-2 fields per type; larger maps may use 3-4.
Hard cap on active fields per type is 8 — beyond that we drop
the oldest least-touched bucket.
*/
#include "client.h"
#include "refresh/refresh.h"
#include "avfx_surface_field.h"
#include "avfx.h"        /* CL_AVFX_PointInNoContactVolume — no-contact gate */
#include "avfx_jobs.h"
#include <float.h>      /* P1B — FLT_MAX for candidate-range projection */

/* -- knobs ----------------------------------------------------- */

#define FIELD_GRID         128              /* cells per axis */
#define FIELD_CELL_SIZE    32.0f             /* world units per cell */
#define FIELD_AREA_WU      (FIELD_GRID * FIELD_CELL_SIZE)
/* 128×128 grid × 32 wu cells = 4096 × 4096 wu coverage per
 * bucket — q2dm1 (~3000×3000 wu) fits in ONE bucket per plane,
 * and large outdoor maps still need few buckets per plane.
 * With ~30-50 floor planes × ~4 region buckets, 128 fields per
 * type easily covers q2dm1-style geometry without running out
 * of pool slots and triggering rejection at the EVICT_GRACE
 * gate.  Memory: 128 × 16384 cells × ~6 bytes = 12 MB per
 * type, 24 MB total. */
#define FIELDS_PER_TYPE    128
/* Eviction grace — see PO 2026-05-01 flicker fix. */
#define FIELD_EVICT_GRACE_MS 30000

/* -- types ----------------------------------------------------- */

typedef struct {
    /* coverage in 0..255 (0 = dry, 255 = fully wet/snowy) */
    uint8_t coverage;
    /* depth/wetness — Phase 3 pump for fake reflection / footprint
     * carving uses this orthogonally to coverage */
    uint8_t depth;
    /* Q2PRO-X Phase 3a v2 (per ChatGPT 2026-05-01 design input) —
     * support mask: 5 trace-probe results captured at first AddHit
     * and frozen for the cell's lifetime.  Bit layout:
     *   bit 0 = center (cell origin) probe hit walkable surface
     *   bit 1 = +axis_u corner probe valid
     *   bit 2 = -axis_u corner probe valid
     *   bit 3 = +axis_v corner probe valid
     *   bit 4 = -axis_v corner probe valid
     * EmitOverlays uses these bits to clip per-direction extents
     * instead of just looking at neighbour coverage — the latter
     * gave висячие лужи / snow caps hanging past stair edges
     * because empty neighbour was conflated with "edge of
     * surface" when it could just be "neighbour cell hasn't
     * accumulated yet". */
    uint8_t support_mask;
    /* P1B/P1C (Codex 2026-05-10) — coverage-atlas dirty + stamp flags.
     * Slots into existing pad byte; struct size unchanged.
     *
     * Two independent bits:
     *   bit 0 (AVFX_DIRTY_BIT_INLIST):
     *     1 = cell is in this field's dirty list (set by AddHit /
     *         CarveSnow, cleared by PromoteDirty / ClearDirtyState).
     *     Lifecycle: AddHit/CarveSnow → PromoteDirty (between calls
     *     to coverage_maybe_build).
     *
     *   bit 1 (AVFX_DIRTY_BIT_STAMPED):
     *     1 = cell has already been stamped this build pass.  Used
     *         to dedupe across overlapping cluster expansions in P1C.
     *     Lifecycle: BuildCoverageAtlasCluster → ClearStampMarks
     *     (within one coverage_maybe_build invocation).  Always 0
     *     between builds so it never collides with INLIST. */
    uint8_t coverage_dirty_flag;
    /* time of last hit, milliseconds — drives the per-cell fade
     * window when the preset stops refreshing this cell */
    int     last_touch_ms;
    /* World-space height of the actual surface this cell
     * represents.  Buckets unify slightly-different plane
     * distances (relaxed `avfx_planes_match` for q2dm1
     * brushwork tolerances), but the cell still needs to
     * render at the height of THIS cell's hit, not the
     * bucket's first-hit anchor — otherwise quads sink into
     * higher-elevation tiles and disappear behind the floor.
     * Stored as the projection along bucket plane normal so
     * any normal direction works. */
    float   plane_d;
} avfx_field_cell_t;

/* Phase 3a v2 — support_mask bit layout. */
#define AVFX_SUPPORT_CENTER  0x01u
#define AVFX_SUPPORT_U_POS   0x02u
#define AVFX_SUPPORT_U_NEG   0x04u
#define AVFX_SUPPORT_V_POS   0x08u
#define AVFX_SUPPORT_V_NEG   0x10u

/* P1B/P1C — bit layout of avfx_field_cell_t.coverage_dirty_flag.
 * INLIST and STAMPED never coexist (INLIST is set/cleared between
 * coverage_maybe_build calls; STAMPED is set/cleared inside one). */
#define AVFX_DIRTY_BIT_INLIST    0x01u
#define AVFX_DIRTY_BIT_STAMPED   0x02u

typedef struct {
    /* plane key — exact match required for AddHit / Query to land
     * in this bucket.  Distance is the world-space d in the plane
     * equation `normal · p = d`. */
    vec3_t  plane_normal;
    float   plane_dist;

    /* origin of the (gx=0, gy=0) cell in world XY of the plane —
     * derived from the first hit that allocated this field, then
     * frozen for the field's lifetime so cells stay coherent. */
    vec3_t  origin_xy;

    /* tangent basis on the plane.  For typical floor planes
     * (normal ≈ +Z), axis_u and axis_v are world-X and world-Y;
     * sloped planes get arbitrary tangents from
     * `avfx_build_tangent_basis_loc()`. */
    vec3_t  axis_u;
    vec3_t  axis_v;

    int     active_cells;
    int     last_touch_ms;
    bool    in_use;

    /* P1B (Codex 2026-05-10) — coverage-atlas dirty tracking, used by
     * SNOWCAP type only.  Other field types ignore these fields.
     *
     * Each entry in `coverage_dirty_cells` is `(gy << 7) | gx` — the
     * cell's flat code.  The cell's own `coverage_dirty_flag` byte is
     * the dedupe lookup ("is this cell already in this field's list").
     * On promote/clear we walk the list and zero each referenced cell's
     * flag in O(dirty_count) — no per-cell serial wrap, no full-cell
     * scan.  `coverage_dirty_overflow` latches when the list fills;
     * caller must do a full rebuild then call the public Clear helper. */
#define AVFX_FIELD_DIRTY_CAP 256
    uint16_t coverage_dirty_cells[AVFX_FIELD_DIRTY_CAP];  /* (gy<<7)|gx */
    int      coverage_dirty_count;
    bool     coverage_dirty_overflow;

    /* P1C (Codex 2026-05-10) — per-build stamped-cell list for cross-
     * cluster dedupe.  When the optimized builder visits the same cell
     * via multiple cluster expansions, the second+ visits are skipped.
     * After all clusters processed, the caller invokes
     * AVFX_Field_CoverageClearStampMarks() which walks this list and
     * zeros every cell's STAMPED bit.  Cap > DIRTY_CAP because in heavy
     * snow the stamp list can exceed the dirty list (cluster expansions
     * include cells that weren't dirty themselves).  If overflow
     * happens, dedup degrades to "no dedup" — splat math is idempotent
     * (max-blend), so duplicate stamps are correct, just slower. */
#define AVFX_FIELD_STAMPED_CAP 1024
    uint16_t coverage_stamped_cells[AVFX_FIELD_STAMPED_CAP];
    int      coverage_stamped_count;
    bool     coverage_stamped_overflow;

    /* P1D (Codex 2026-05-10) — per-row active-cell bitset for SNOWCAP.
     * 128 bits/row × 128 rows = 2 KB per field.  Bit (gx) of row gy
     * is 1 iff cells[gy][gx].coverage > 0.  Maintained by AddHit
     * (set on 0→nonzero) and CarveSnow (clear on nonzero→0).  Used
     * by BuildCoverageAtlasCluster to skip empty cells in the
     * conservative (gx, gy) candidate range without per-cell coverage
     * loads — typical heavy-snow scenes have ~1-2% active cells in
     * any candidate region, so iterating bits via __builtin_ctzll
     * cuts traversal by 50-100x.
     *
     * Word layout: row[0] = gx 0..63, row[1] = gx 64..127. */
    uint64_t coverage_active_rows[FIELD_GRID][2];

    avfx_field_cell_t cells[FIELD_GRID][FIELD_GRID];
} avfx_field_t;

/* P1D — small inline helpers for the active-row bitset. */
static inline void avfx_active_set_(avfx_field_t *f, int gx, int gy)
{
    f->coverage_active_rows[gy][gx >> 6] |= (1ULL << (gx & 63));
}
static inline void avfx_active_clr_(avfx_field_t *f, int gx, int gy)
{
    f->coverage_active_rows[gy][gx >> 6] &= ~(1ULL << (gx & 63));
}

/* -- state ----------------------------------------------------- */

static avfx_field_t g_fields[AVFX_FIELD_TYPE_COUNT][FIELDS_PER_TYPE];
avfx_field_stats_t  avfx_field_stats;

/* P1 (Codex 2026-05-10) — global dirty-tracking telemetry.  These
 * are read/reset by avfx_coverage_maybe_build via the new accessor
 * functions below; client side bumps them when promoting a dirty
 * pass to a coverage atlas update.  Native path bypasses entirely. */
static int g_avfx_coverage_full_rebuilds;
static int g_avfx_coverage_dirty_tiles_last;
static int g_avfx_coverage_dirty_rects_last;
static int g_avfx_coverage_dirty_pixels_last;
static int g_avfx_coverage_skipped_frames;
static uint64_t g_avfx_coverage_uploaded_bytes_actual;

/* P1B/P1C — cumulative dirty/overflow counters owned by this module
 * (set by mark_coverage_dirty_ → caller resets via the public reset).
 * Last-build telemetry (candidate/scanned/stamped/deduped/rect_area)
 * is now accumulated in avfx.c across the cluster loop, since this
 * module's BuildCoverageAtlasCluster only sees one cluster at a time.
 *   `_full_reason_last` is owned here for symmetry with the helper
 * setter; it is set by avfx.c's full-rebuild / dirty-update branches. */
static uint64_t g_avfx_coverage_dirty_cell_marks;
static uint64_t g_avfx_coverage_dirty_overflows;
static int      g_avfx_coverage_full_reason_last;

/* P4B (Codex 2026-05-10) — global flag set when a destructive coverage
 * change is queued in any SNOWCAP field's dirty list.  AddHit (snow
 * accumulation) does NOT set this — it's purely additive.  CarveSnow
 * (footprints / preset reset) sets it because old max-stamped pixels
 * may need to disappear, which max-blend direct stamping can't do.
 * avfx.c's Optimized path peeks via HasDestructive / clears via
 * ClearDestructive; when set, the build falls back to the existing
 * P1E cluster path which clears + restamps. */
static bool g_avfx_coverage_destructive_dirty;

/* P1 — global "force full rebuild on next coverage build" flag.
 * Set on AVFX_Field_Reset (any type), and by client-side changes
 * (resolution / prefill / backend switch).  Consumed and cleared
 * by avfx_coverage_maybe_build's Optimized path. */
static bool g_avfx_coverage_force_full_rebuild = true;

void AVFX_Field_CoverageMarkFullRebuildNeeded(void)
{
    g_avfx_coverage_force_full_rebuild = true;
}

bool AVFX_Field_CoverageConsumeFullRebuild(void)
{
    bool was = g_avfx_coverage_force_full_rebuild;
    g_avfx_coverage_force_full_rebuild = false;
    return was;
}

/* P1 — forward decl for the promote helper used by PromoteDirty
 * below.  Real `static inline` definition lives further down. */
static inline void avfx_field_promote_dirty_(avfx_field_t *f);

/* P1 — per-tile dirty bitmap promotion.  Walks all SNOWCAP fields,
 * collects dirty cells into the caller-provided uint8 tile bitmap
 * (1 byte per atlas tile, 0=clean / 1=dirty), and promotes each
 * field's dirty list (so subsequent marks land in a fresh list).
 *
 * Returns false (and the caller must do a full rebuild) if any
 * field has overflowed its dirty cap or carries stale state.
 *
 * Cell→tile mapping: each cell's worst-case splat AABB radius is
 * `FIELD_CELL_SIZE * 1.4` wu (max splat outer radius from the
 * Build_CoverageAtlas formula), expanded by jitter (~0.25 cell) and
 * a 1-cell safety margin.  We project that AABB into atlas pixels
 * using the same mins/maxs the build pass uses, then mark every
 * tile the AABB touches. */
bool AVFX_Field_CoveragePromoteDirty(uint8_t *tile_dirty,
                                     int tile_w, int tile_h,
                                     int tile_size_px,
                                     int atlas_w, int atlas_h,
                                     const vec3_t mins, const vec3_t maxs,
                                     int *out_dirty_tile_count,
                                     int *out_dirty_pixel_count)
{
    int dirty_tiles = 0;
    if (out_dirty_tile_count) *out_dirty_tile_count = 0;
    if (out_dirty_pixel_count) *out_dirty_pixel_count = 0;

    if (!tile_dirty || tile_w <= 0 || tile_h <= 0) return false;

    float span_x = maxs[0] - mins[0];
    float span_y = maxs[1] - mins[1];
    if (span_x < 1.0f || span_y < 1.0f) return false;
    float pix_per_wu_x = (float)atlas_w / span_x;
    float pix_per_wu_y = (float)atlas_h / span_y;

    /* Worst-case splat radius in world units (matches the Build
     * formula: outer radius = FIELD_CELL_SIZE * 1.4 + jitter +
     * 1-cell safety margin = 2.65 * FIELD_CELL_SIZE). */
    const float splat_wu = FIELD_CELL_SIZE * 2.65f;

    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use) continue;
        if (f->plane_normal[2] < 0.5f) continue;
        if (f->coverage_dirty_overflow) {
            /* This field can't enumerate its dirty cells reliably. */
            return false;
        }
        for (int i = 0; i < f->coverage_dirty_count; i++) {
            uint16_t code = f->coverage_dirty_cells[i];
            int gx = code & 0x7F;
            int gy = (code >> 7) & 0x7F;
            /* Cell origin in world XY. */
            float u = ((float)gx + 0.5f) * FIELD_CELL_SIZE;
            float v = ((float)gy + 0.5f) * FIELD_CELL_SIZE;
            float wx = f->origin_xy[0]
                     + f->axis_u[0] * u + f->axis_v[0] * v;
            float wy = f->origin_xy[1]
                     + f->axis_u[1] * u + f->axis_v[1] * v;
            /* Project AABB into atlas pixels. */
            float cx_px = (wx - mins[0]) * pix_per_wu_x;
            float cy_px = (wy - mins[1]) * pix_per_wu_y;
            float r_px_x = splat_wu * pix_per_wu_x;
            float r_px_y = splat_wu * pix_per_wu_y;
            int x0 = (int)floorf(cx_px - r_px_x);
            int x1 = (int)ceilf (cx_px + r_px_x);
            int y0 = (int)floorf(cy_px - r_px_y);
            int y1 = (int)ceilf (cy_px + r_px_y);
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > atlas_w) x1 = atlas_w;
            if (y1 > atlas_h) y1 = atlas_h;
            if (x0 >= x1 || y0 >= y1) continue;
            int tx0 = x0 / tile_size_px;
            int ty0 = y0 / tile_size_px;
            int tx1 = (x1 - 1) / tile_size_px;
            int ty1 = (y1 - 1) / tile_size_px;
            if (tx0 < 0) tx0 = 0;
            if (ty0 < 0) ty0 = 0;
            if (tx1 >= tile_w) tx1 = tile_w - 1;
            if (ty1 >= tile_h) ty1 = tile_h - 1;
            for (int ty = ty0; ty <= ty1; ty++) {
                for (int tx = tx0; tx <= tx1; tx++) {
                    if (!tile_dirty[ty * tile_w + tx]) {
                        tile_dirty[ty * tile_w + tx] = 1;
                        dirty_tiles++;
                    }
                }
            }
        }
        avfx_field_promote_dirty_(f);
    }

    if (out_dirty_tile_count) *out_dirty_tile_count = dirty_tiles;
    if (out_dirty_pixel_count) *out_dirty_pixel_count = dirty_tiles * tile_size_px * tile_size_px;
    return true;
}

/* (forward decl for avfx_field_promote_dirty_ already declared
 * earlier in the file alongside the public dirty-tracking API.) */

/* P1B/P1C — helper: mark a SNOWCAP cell as coverage-dirty.  Called
 * from AddHit / CarveSnow when c->coverage actually changes value.
 *
 * Bit-flag dedupe (P1C update — INLIST bit only; STAMPED bit is
 * orthogonal and lives within build passes):
 *   (flag & INLIST) → cell already pushed since last promote, skip.
 *   else            → set INLIST, push (gy<<7|gx) to dirty list. */
static inline void avfx_field_mark_coverage_dirty_(avfx_field_t *f,
                                                   int gx, int gy)
{
    if (gx < 0 || gx >= FIELD_GRID || gy < 0 || gy >= FIELD_GRID) return;
    if (f->coverage_dirty_overflow) return;     /* already forces full */
    avfx_field_cell_t *c = &f->cells[gy][gx];
    if (c->coverage_dirty_flag & AVFX_DIRTY_BIT_INLIST)
        return;     /* already in current dirty list — dedupe */
    if (f->coverage_dirty_count >= AVFX_FIELD_DIRTY_CAP) {
        f->coverage_dirty_overflow = true;
        g_avfx_coverage_dirty_overflows++;
        return;
    }
    c->coverage_dirty_flag |= AVFX_DIRTY_BIT_INLIST;
    f->coverage_dirty_cells[f->coverage_dirty_count++]
        = (uint16_t)((gy << 7) | gx);
    g_avfx_coverage_dirty_cell_marks++;
}

/* P1B/P1C — promote: caller (atlas builder) finished consuming this
 * field's dirty list.  Walk the list and clear each referenced cell's
 * INLIST bit (preserves STAMPED bit — though STAMPED should already
 * be 0 between builds).  Reset count and overflow.  O(dirty_count). */
static inline void avfx_field_promote_dirty_(avfx_field_t *f)
{
    int n = f->coverage_dirty_count;
    for (int i = 0; i < n; i++) {
        uint16_t code = f->coverage_dirty_cells[i];
        int gx = code & 0x7F;
        int gy = (code >> 7) & 0x7F;
        f->cells[gy][gx].coverage_dirty_flag &= ~AVFX_DIRTY_BIT_INLIST;
    }
    f->coverage_dirty_count = 0;
    f->coverage_dirty_overflow = false;
}

/* P1B Fix A — clear ALL SNOWCAP dirty state.  Called by the public
 * AVFX_Field_CoverageClearDirtyState() after every full-rebuild path
 * (Native, Optimized force_full, overflow fallback, field/map reset
 * side effects).  Required so:
 *
 *   1. Native mode never accumulates a stale dirty list (its full
 *      rebuild already covered everything).
 *   2. Switching Native → Optimized starts with a clean slate.
 *   3. After overflow fallback, the next frame doesn't immediately
 *      re-overflow because of pre-existing latched state.
 *
 * Two cases per field:
 *   - Normal (no overflow): walk the dirty list, clear flags via
 *     promote_dirty_.  Same O(dirty_count) work as a regular promote.
 *   - Overflow latched: the list is unreliable, so we must scan all
 *     cells once to ensure every flag is reset.  Acceptable cost since
 *     this only happens on full-rebuild paths (not in steady-state
 *     dirty updates).
 *
 * Either way, after this call: every field has count=0, overflow=false,
 * and every cell has flag=0. */
static void avfx_field_coverage_clear_dirty_state_internal_(void)
{
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use) {
            /* Empty slot — list is already empty after memset; just
             * make sure overflow is cleared (could be set if an old
             * tenant overflowed and the slot was evicted later). */
            f->coverage_dirty_count = 0;
            f->coverage_dirty_overflow = false;
            f->coverage_stamped_count = 0;
            f->coverage_stamped_overflow = false;
            continue;
        }
        if (f->coverage_dirty_overflow) {
            /* Overflow latched → list unreliable.  Scan all cells.
             * Clear BOTH bits (INLIST + STAMPED) so stale STAMPED
             * marks from a partial build don't persist. */
            for (int gy = 0; gy < FIELD_GRID; gy++)
                for (int gx = 0; gx < FIELD_GRID; gx++)
                    f->cells[gy][gx].coverage_dirty_flag = 0;
            f->coverage_dirty_count = 0;
            f->coverage_dirty_overflow = false;
        } else {
            /* Normal — clear INLIST bit via dirty list walk. */
            avfx_field_promote_dirty_(f);
        }
        /* P1C — also clear STAMPED bits via stamped list (or all-cells
         * scan on overflow) so a fresh build pass starts clean. */
        if (f->coverage_stamped_overflow) {
            for (int gy = 0; gy < FIELD_GRID; gy++)
                for (int gx = 0; gx < FIELD_GRID; gx++)
                    f->cells[gy][gx].coverage_dirty_flag &=
                        ~AVFX_DIRTY_BIT_STAMPED;
        } else {
            int n = f->coverage_stamped_count;
            for (int i = 0; i < n; i++) {
                uint16_t code = f->coverage_stamped_cells[i];
                int gx = code & 0x7F;
                int gy = (code >> 7) & 0x7F;
                f->cells[gy][gx].coverage_dirty_flag &=
                    ~AVFX_DIRTY_BIT_STAMPED;
            }
        }
        f->coverage_stamped_count = 0;
        f->coverage_stamped_overflow = false;
    }
}

void AVFX_Field_CoverageClearDirtyState(void)
{
    avfx_field_coverage_clear_dirty_state_internal_();
}

/* P1C — clear STAMPED bits at end of one build pass (after all
 * clusters processed).  Fast path: walk each field's stamped list
 * and clear bits.  Overflow path: walk all cells.  Caller invokes
 * once per coverage_maybe_build, after the last cluster's stamps. */
void AVFX_Field_CoverageClearStampMarks(void)
{
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (f->coverage_stamped_overflow) {
            for (int gy = 0; gy < FIELD_GRID; gy++)
                for (int gx = 0; gx < FIELD_GRID; gx++)
                    f->cells[gy][gx].coverage_dirty_flag &=
                        ~AVFX_DIRTY_BIT_STAMPED;
        } else {
            int n = f->coverage_stamped_count;
            for (int i = 0; i < n; i++) {
                uint16_t code = f->coverage_stamped_cells[i];
                int gx = code & 0x7F;
                int gy = (code >> 7) & 0x7F;
                f->cells[gy][gx].coverage_dirty_flag &=
                    ~AVFX_DIRTY_BIT_STAMPED;
            }
        }
        f->coverage_stamped_count = 0;
        f->coverage_stamped_overflow = false;
    }
}

/* -- helpers --------------------------------------------------- */

/* Same orientation rule as `avfx_build_tangent_basis()` in
 * avfx.c, redeclared here so this module doesn't pull avfx.c's
 * static helper.  Output u, v are unit-length and mutually
 * orthogonal to each other and to normal. */
static void avfx_field_basis(const vec3_t normal,
                             vec3_t out_u, vec3_t out_v)
{
    vec3_t seed;
    float ax = fabsf(normal[0]);
    float ay = fabsf(normal[1]);
    float az = fabsf(normal[2]);
    if (ax <= ay && ax <= az)
        VectorSet(seed, 1.0f, 0.0f, 0.0f);
    else if (ay <= az)
        VectorSet(seed, 0.0f, 1.0f, 0.0f);
    else
        VectorSet(seed, 0.0f, 0.0f, 1.0f);
    CrossProduct(seed, normal, out_u);
    VectorNormalize(out_u);
    CrossProduct(normal, out_u, out_v);
    VectorNormalize(out_v);
}

/* Phase 2A.4 — surface-tangent basis derived from the BSP texinfo
 * at the hit position.  Casts a tiny vertical trace from `pos` to
 * find the actual world surface, extracts the texture s/t axes
 * (`mtexinfo_t::axis[2]`), projects the s axis onto the bucket
 * plane and uses it as `out_u`; `out_v` = normal × out_u for an
 * orthonormal right-handed basis on the plane.
 *
 * Returns false if (a) the BSP is missing, (b) the trace hits no
 * surface or only the engine's `nulltexinfo`, or (c) the s axis is
 * degenerate after projection (parallel to normal).  Caller must
 * fall back to `avfx_field_basis(normal, ...)` in that case.
 *
 * Visual benefit: on rotated geometry (curved spiral staircases,
 * diagonal corridors) the cell grid follows the texture grain
 * direction instead of being world-axis-aligned, eliminating the
 * "ромбы на повёрнутой ступеньке" effect from Phase 1. */
static bool avfx_field_basis_from_surface(const vec3_t pos,
                                          const vec3_t normal,
                                          vec3_t out_u, vec3_t out_v)
{
    if (!cl.bsp)
        return false;

    /* Probe a few units above and below the hit position to land
     * exactly on the surface plane, in case the caller's pos sits
     * a few wu off the actual world surface. */
    const float lift = 8.0f;
    const float drop = 8.0f;
    vec3_t start = {
        pos[0] + normal[0] * lift,
        pos[1] + normal[1] * lift,
        pos[2] + normal[2] * lift
    };
    vec3_t end = {
        pos[0] - normal[0] * drop,
        pos[1] - normal[1] * drop,
        pos[2] - normal[2] * drop
    };
    trace_t tr;
    CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
    if (tr.startsolid || tr.fraction >= 1.0f || !tr.surface)
        return false;

    /* `tr.surface` points to `&mtexinfo->c`, the FIRST member of
     * mtexinfo_t — direct cast is layout-safe. */
    const mtexinfo_t *mtex = (const mtexinfo_t *)tr.surface;

    /* Reject the engine's null surface (`nulltexinfo` in cmodel.c
     * has zero axes). */
    vec3_t s, v;
    VectorCopy(mtex->axis[0], s);
    if (VectorLength(s) < 0.001f)
        return false;

    /* Project s onto the bucket plane: u = s - normal*(s·normal). */
    float ds = DotProduct(s, normal);
    s[0] -= normal[0] * ds;
    s[1] -= normal[1] * ds;
    s[2] -= normal[2] * ds;
    if (VectorLength(s) < 0.001f)
        return false;
    VectorNormalize(s);

    /* v = normal × u (right-handed orthonormal basis on the plane). */
    CrossProduct(normal, s, v);
    if (VectorLength(v) < 0.001f)
        return false;
    VectorNormalize(v);

    VectorCopy(s, out_u);
    VectorCopy(v, out_v);
    return true;
}

static bool avfx_planes_match(const vec3_t na, float da,
                              const vec3_t nb, float db)
{
    /* Relaxed tolerances — q2dm1 wooden plank floors are built
     * from many brushes with ~1° normal variance and a few
     * units of plane-distance variance.  Tight thresholds
     * fragmented every plank into its own field bucket and
     * blew through FIELDS_PER_TYPE = 128 → eviction grace
     * locked out new allocations → coverage concentrated only
     * on the first few planes hit.  dot >= 0.92 ≈ within ~23°
     * (still excludes walls / ceilings) and d-tol = 16 wu
     * unifies adjacent same-elevation brushes. */
    if (DotProduct(na, nb) < 0.92f)
        return false;
    return fabsf(da - db) < 16.0f;
}

static bool avfx_field_world_to_cell(const avfx_field_t *f,
                                     const vec3_t pos,
                                     int *out_gx, int *out_gy);

/* Find an existing field bucket whose plane matches AND whose
 * grid contains the hit position.  q2dm1 has multiple wide
 * floors at the same elevation that span > 2048 wu — locating
 * by plane alone meant the second half of the floor produced
 * "rejected_full" hits because they fell outside the first
 * bucket's grid, even though the pool had room for another
 * bucket on the same plane.  This version walks all buckets
 * on the matching plane and returns the first one whose grid
 * already contains the hit; if none does, allocates a new
 * bucket so each region of a wide plane gets its own grid. */
static avfx_field_t *avfx_field_locate(avfx_field_type_t type,
                                       const vec3_t pos,
                                       const vec3_t normal)
{
    if (type >= AVFX_FIELD_TYPE_COUNT) return NULL;
    avfx_field_t *pool = g_fields[type];

    /* Compute plane distance from the hit point. */
    float d = DotProduct(pos, normal);

    /* Phase 2A.4 — candidate basis, computed lazily (only if needed
     * for matching or allocation).  Cached after first compute so
     * the same trace isn't repeated for every existing-bucket
     * comparison in this AddHit call.
     *
     * Source selection: gated on `cl_avfx_snow_volume_align_surface`
     * (default 0 = normal-derived world axes, 1 = experimental
     * texinfo-derived).  The texinfo path was tried in Phase 2A
     * but on q2dm1 many floor brushes have rotated textures, so
     * texinfo s/t axes don't match the visible brush edges — cells
     * end up rotated 45° away from the actual stair / platform
     * direction.  Real edge-direction alignment will need brushwork
     * analysis (Codex Q2 option β), out of scope for this round. */
    vec3_t cand_u, cand_v;
    bool cand_have = false;
#define AVFX_LOCATE_BASIS_DOT_MIN 0.92f

    cvar_t *align_cv = Cvar_FindVar("cl_avfx_snow_volume_align_surface");
    bool align_use_surface = align_cv && align_cv->integer;

    /* Existing match — by plane AND bucket grid coverage AND basis
     * compatibility.  Surface-aligned basis means buckets on the
     * same plane but in different texture orientations (rotated
     * stair steps, diagonal corridors) get separate buckets so
     * each renders with its own world-projected UV stream. */
    for (int i = 0; i < FIELDS_PER_TYPE; i++) {
        if (!pool[i].in_use) continue;
        if (!avfx_planes_match(pool[i].plane_normal, pool[i].plane_dist,
                               normal, d))
            continue;
        int gx, gy;
        if (!avfx_field_world_to_cell(&pool[i], pos, &gx, &gy)) {
            /* Same plane, position out of this bucket's grid —
             * keep scanning for another bucket on the same plane
             * that does cover this region. */
            continue;
        }
        /* Plane + grid match.  Now check basis compatibility. */
        if (!cand_have) {
            bool got_surface = align_use_surface
                && avfx_field_basis_from_surface(pos, normal,
                                                 cand_u, cand_v);
            if (!got_surface)
                avfx_field_basis(normal, cand_u, cand_v);
            cand_have = true;
        }
        if (fabsf(DotProduct(pool[i].axis_u, cand_u))
                >= AVFX_LOCATE_BASIS_DOT_MIN) {
            return &pool[i];
        }
        /* Plane + grid match but visibly different surface
         * orientation — keep scanning, allocate a new bucket if
         * none matches the candidate basis. */
    }

    /* Allocate.  Prefer an empty slot; otherwise evict the
     * oldest, but ONLY if it's been idle past
     * FIELD_EVICT_GRACE_MS — refusing to thrash recently-active
     * buckets is what fixed the rotation-flicker (PO 2026-05-01:
     * "при кручении мышкой покрытые поверхности пляшут").
     * If every bucket is fresh, drop the new hit. */
    int oldest = -1;
    int oldest_ms = INT_MAX;
    for (int i = 0; i < FIELDS_PER_TYPE; i++) {
        if (!pool[i].in_use) {
            oldest = i;
            break;
        }
        if (pool[i].last_touch_ms < oldest_ms) {
            oldest_ms = pool[i].last_touch_ms;
            oldest = i;
        }
    }
    if (oldest < 0) return NULL;
    if (pool[oldest].in_use
     && (cls.realtime - oldest_ms) < FIELD_EVICT_GRACE_MS) {
        /* All buckets fresh — refuse rather than thrash. */
        return NULL;
    }

    avfx_field_t *f = &pool[oldest];
    memset(f, 0, sizeof(*f));
    /* P1B — coverage dirty state is all-zero after memset:
     * coverage_dirty_count = 0, coverage_dirty_overflow = false,
     * every cell's coverage_dirty_flag = 0.  Boolean scheme has no
     * "serial = 1 sentinel" requirement (P1 used a non-zero serial
     * to distinguish "first mark" from "stale wrap"). */
    VectorCopy(normal, f->plane_normal);
    f->plane_dist = d;

    /* Anchor the (0,0) cell so the hit position sits roughly in
     * the middle of the grid, giving the bucket symmetric room
     * to grow before being unable to absorb future hits in any
     * direction.  Phase 2A.4: prefer surface-aligned basis when
     * available (aligns cell grid to texture s/t direction so
     * snow plates follow the geometry edges instead of the world
     * axes); fall back to normal-derived basis otherwise. */
    if (!cand_have) {
        bool got_surface = align_use_surface
            && avfx_field_basis_from_surface(pos, normal,
                                             cand_u, cand_v);
        if (!got_surface)
            avfx_field_basis(normal, cand_u, cand_v);
        cand_have = true;
    }
    VectorCopy(cand_u, f->axis_u);
    VectorCopy(cand_v, f->axis_v);
    float u = DotProduct(pos, f->axis_u);
    float v = DotProduct(pos, f->axis_v);
    float origin_u = u - (FIELD_AREA_WU * 0.5f);
    float origin_v = v - (FIELD_AREA_WU * 0.5f);
    /* Reconstruct the world-space origin from the (u, v, plane)
     * coordinates so future AddHit / Query can compute (gx, gy). */
    f->origin_xy[0] = f->axis_u[0] * origin_u + f->axis_v[0] * origin_v
                    + f->plane_normal[0] * d;
    f->origin_xy[1] = f->axis_u[1] * origin_u + f->axis_v[1] * origin_v
                    + f->plane_normal[1] * d;
    f->origin_xy[2] = f->axis_u[2] * origin_u + f->axis_v[2] * origin_v
                    + f->plane_normal[2] * d;
    f->in_use = true;
    return f;
#undef AVFX_LOCATE_BASIS_DOT_MIN
}

static bool avfx_field_world_to_cell(const avfx_field_t *f,
                                     const vec3_t pos,
                                     int *out_gx, int *out_gy)
{
    vec3_t rel;
    VectorSubtract(pos, f->origin_xy, rel);
    float u = DotProduct(rel, f->axis_u);
    float v = DotProduct(rel, f->axis_v);
    int gx = (int)(u / FIELD_CELL_SIZE);
    int gy = (int)(v / FIELD_CELL_SIZE);
    if (gx < 0 || gx >= FIELD_GRID || gy < 0 || gy >= FIELD_GRID)
        return false;
    *out_gx = gx;
    *out_gy = gy;
    return true;
}

/* -- public API ------------------------------------------------ */

void AVFX_Field_Reset(avfx_field_type_t type, const char *reason)
{
    (void)reason;   /* Phase 3b: caller-side last_clear_reason wiring */
    /* P1B (Codex 2026-05-10) — any reset that touches SNOWCAP forces
     * a full coverage atlas rebuild on the next build pass.  memset()
     * zeroes the dirty list, the overflow flag, AND every cell's
     * coverage_dirty_flag — so post-reset, no stale list state can
     * make future marks skip incorrectly.  The global force flag
     * makes the Optimized builder do a full rebuild and call
     * AVFX_Field_CoverageClearDirtyState() to keep the contract
     * (which is a no-op here since memset already cleared, but
     * makes the contract robust to future call sites). */
    if (type == AVFX_FIELD_TYPE_COUNT) {
        memset(g_fields, 0, sizeof(g_fields));
        memset(&avfx_field_stats, 0, sizeof(avfx_field_stats));
        g_avfx_coverage_force_full_rebuild = true;
        return;
    }
    if (type >= AVFX_FIELD_TYPE_COUNT) return;
    memset(g_fields[type], 0, sizeof(g_fields[type]));
    avfx_field_stats.active_fields[type] = 0;
    avfx_field_stats.active_cells [type] = 0;
    if (type == AVFX_FIELD_SNOWCAP)
        g_avfx_coverage_force_full_rebuild = true;
}

/* Q2PRO-X Phase 3a v2 — per-cell support probe.  Casts 5 short
 * vertical traces (center + 4 ±axis offsets at 0.45 cell size)
 * and returns a bitmask of which probes hit a same-ish plane.
 * Only called once per cell, on first AddHit, then the result
 * is frozen in cell->support_mask for the cell's lifetime. */
static uint8_t avfx_field_probe_support(const avfx_field_t *f,
                                        const vec3_t cell_origin)
{
    if (!cl.bsp)
        return 0xFFu;   /* no BSP available — assume fully supported */

    /* Same-ish plane match thresholds: dot ≥ 0.90 to plane normal,
     * |Δd| ≤ 6 wu.  Tightened from 8 to 6 so probes don't
     * accidentally accept a slightly different elevation surface
     * (e.g. an adjacent step) as "this cell continues that way".
     *
     * Probe offset = 2 × FIELD_CELL_SIZE (= 64 wu).  Renderer's
     * `quad_extent` is 1.5 × cell = 48 wu.  By probing at 64 wu
     * (well past the quad edge) we require the surface to extend
     * 16 wu MORE than the quad would reach — that slop covers
     * the case where the surface ends 47 wu away (probe at 48 wu
     * would just barely hit but the visible 1 wu of quad still
     * hangs over the edge).  v2 used 14 wu (way too short), v3
     * used 48 wu (no slop, quad still hung in PO repro on q2dm1
     * — `O:\Claude2\q2pro\Bugs\12`). */
    const float plane_dot_min = 0.90f;
    const float plane_d_tol   = 6.0f;
    const float probe_offset  = 2.0f * FIELD_CELL_SIZE;
    /* Center probe stays close to the cell origin — it's only
     * checking "does the cell sit on a walkable surface at all";
     * the surrounding 4 probes carry the edge-detection load. */
    const float center_probe_offset = 0.0f;
    const float lift          = 6.0f;
    const float drop          = 12.0f;

    static const struct { float du, dv; uint8_t bit; bool is_center; } probes[5] = {
        { 0.0f,  0.0f, AVFX_SUPPORT_CENTER, true  },
        { +1.0f, 0.0f, AVFX_SUPPORT_U_POS,  false },
        { -1.0f, 0.0f, AVFX_SUPPORT_U_NEG,  false },
        { 0.0f, +1.0f, AVFX_SUPPORT_V_POS,  false },
        { 0.0f, -1.0f, AVFX_SUPPORT_V_NEG,  false },
    };

    uint8_t mask = 0;
    for (int i = 0; i < 5; i++) {
        float dist = probes[i].is_center ? center_probe_offset : probe_offset;
        vec3_t p = {
            cell_origin[0] + f->axis_u[0] * probes[i].du * dist
                           + f->axis_v[0] * probes[i].dv * dist,
            cell_origin[1] + f->axis_u[1] * probes[i].du * dist
                           + f->axis_v[1] * probes[i].dv * dist,
            cell_origin[2] + f->axis_u[2] * probes[i].du * dist
                           + f->axis_v[2] * probes[i].dv * dist
        };
        vec3_t start = { p[0] + f->plane_normal[0] * lift,
                         p[1] + f->plane_normal[1] * lift,
                         p[2] + f->plane_normal[2] * lift };
        vec3_t end   = { p[0] - f->plane_normal[0] * drop,
                         p[1] - f->plane_normal[1] * drop,
                         p[2] - f->plane_normal[2] * drop };
        trace_t tr;
        CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                    cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
        if (tr.startsolid || tr.fraction >= 1.0f)
            continue;
        if (DotProduct(tr.plane.normal, f->plane_normal) < plane_dot_min)
            continue;
        float td = DotProduct(tr.endpos, f->plane_normal);
        if (fabsf(td - f->plane_dist) > plane_d_tol)
            continue;
        mask |= probes[i].bit;
    }
    return mask;
}

void AVFX_Field_AddHit(avfx_field_type_t type,
                       const vec3_t pos, const vec3_t normal,
                       float radius, float amount, uint32_t seed)
{
    (void)radius;
    (void)seed;
    if (type >= AVFX_FIELD_TYPE_COUNT) return;
    /* No-contact lethal trigger void (Codex TZ 2026-06-26): the last
     * safety gate — never let a puddle/snow field be born inside a
     * lethal kill volume even if an upstream caller missed the check. */
    if (CL_AVFX_PointInNoContactVolume(pos)) {
        cl_avfx_nc_rej_field++;
        return;
    }
    avfx_field_t *f = avfx_field_locate(type, pos, normal);
    if (!f) {
        avfx_field_stats.hits_rejected_full++;
        return;
    }

    int gx, gy;
    if (!avfx_field_world_to_cell(f, pos, &gx, &gy)) {
        /* Hit is on this plane but outside this bucket's 2048-wu
         * grid.  Phase 3b ships a single bucket per plane match;
         * Phase 3c can split the bucket range or allocate a
         * neighbour bucket if the architecture review prefers
         * multi-bucket per plane.  Until then: silently drop. */
        avfx_field_stats.hits_rejected_full++;
        return;
    }

    avfx_field_cell_t *c = &f->cells[gy][gx];
    if (c->coverage == 0) {
        f->active_cells++;
        /* Phase 3a v2 — probe cell support on first fill.  Compute
         * cell origin from grid index + bucket basis, send 5 short
         * probes, freeze result.  If center probe failed (no
         * walkable surface under cell origin) reject this hit
         * entirely — it shouldn't accumulate at all. */
        vec3_t cell_origin = {
            f->origin_xy[0] + f->axis_u[0] * (gx + 0.5f) * FIELD_CELL_SIZE
                            + f->axis_v[0] * (gy + 0.5f) * FIELD_CELL_SIZE,
            f->origin_xy[1] + f->axis_u[1] * (gx + 0.5f) * FIELD_CELL_SIZE
                            + f->axis_v[1] * (gy + 0.5f) * FIELD_CELL_SIZE,
            f->origin_xy[2] + f->axis_u[2] * (gx + 0.5f) * FIELD_CELL_SIZE
                            + f->axis_v[2] * (gy + 0.5f) * FIELD_CELL_SIZE
        };
        c->support_mask = avfx_field_probe_support(f, cell_origin);
        if (!(c->support_mask & AVFX_SUPPORT_CENTER)) {
            /* Cell origin doesn't sit on a walkable surface in
             * this plane — this hit happened to land in a cell
             * that's mostly off-geometry.  Don't accumulate;
             * undo the active_cells bump. */
            f->active_cells--;
            c->support_mask = 0;
            avfx_field_stats.hits_rejected_full++;
            return;
        }
        /* Phase 3A stabilization fix #4 (Codex 2026-05-06): record
         * the per-cell plane distance from the actual hit position.
         * The bucket's `plane_dist` is anchored to the FIRST hit in
         * the bucket; subsequent hits on slightly different brush
         * elevations within the relaxed `avfx_planes_match()` 16-wu
         * tolerance share the bucket but sit on different real-world
         * Z.  Without per-cell `plane_d`, the connected mesh forces
         * every vertex onto the bucket's first-hit plane → snow
         * appears to "follow the player" as new buckets allocate at
         * new floor elevations.  Recording per-cell plane keeps the
         * mesh world-fixed across stair / lift / ramp variations. */
        c->plane_d = DotProduct(pos, f->plane_normal);
    }

    /* Saturating add.  amount in 0..1 maps to 0..255. */
    int add = (int)(amount * 255.0f);
    if (add < 1) add = 1;
    int next = (int)c->coverage + add;
    if (next > 255) next = 255;
    /* P1 (Codex 2026-05-10) — coverage atlas dirty tracking.  Mark
     * SNOWCAP cells dirty only when the coverage byte ACTUALLY
     * changes value.  Saturated cells (coverage already 255) skip
     * the mark — they don't change visually so the atlas doesn't
     * need an update.  Non-SNOWCAP types skip too. */
    if (type == AVFX_FIELD_SNOWCAP && (uint8_t)next != c->coverage)
        avfx_field_mark_coverage_dirty_(f, gx, gy);
    c->coverage = (uint8_t)next;
    /* P1D — maintain SNOWCAP active-row bitset.  After this assignment
     * coverage > 0 (add >= 1, next clamped to 255), so the cell is
     * always active here.  Idempotent OR — already-active cells stay
     * active without extra work. */
    if (type == AVFX_FIELD_SNOWCAP)
        avfx_active_set_(f, gx, gy);
    /* Phase 3j (B-lite, 2026-05-06) — for SNOWCAP cells reuse the
     * `depth` byte as material snow height, growing slower than
     * coverage.  Coverage reaches readability quickly; snow depth
     * keeps building up over the session.  PUDDLE / RUNOFF keep
     * the legacy placeholder semantics (used for fake reflection
     * intensity by the puddle path). */
    if (type == AVFX_FIELD_SNOWCAP) {
        static cvar_t *cv_growth_cached = NULL;
        static cvar_t *cv_gpu_growth_cached = NULL;
        static cvar_t *cv_gpu_on_cached = NULL;
        if (!cv_growth_cached)
            cv_growth_cached = Cvar_FindVar("cl_avfx_snow_volume_growth");
        if (!cv_gpu_growth_cached)
            cv_gpu_growth_cached = Cvar_FindVar("cl_avfx_snow_gpu_thickness_growth");
        if (!cv_gpu_on_cached)
            cv_gpu_on_cached = Cvar_FindVar("cl_avfx_snow_gpu");
        bool gpu_on = cv_gpu_on_cached && cv_gpu_on_cached->integer;
        /* Phase B v2 2026-05-07 — when GPU snow is on, depth byte
         * drives the soft-shell thickness signal.  Codex: depth must
         * NOT saturate within ~30 s of play, otherwise all cells
         * reach `c->depth=255` and the shell heights collapse to
         * uniform tall pillows with no spatial buildup.  Use a
         * separate slow growth (default 0.10) instead of the legacy
         * 0.35 so the visible blanket grows organically over a
         * minute or two.  Legacy SNOW_VOLUME path keeps 0.35. */
        float growth;
        if (gpu_on) {
            growth = cv_gpu_growth_cached ? cv_gpu_growth_cached->value : 0.10f;
        } else {
            growth = cv_growth_cached ? cv_growth_cached->value : 0.35f;
        }
        if (growth < 0.02f) growth = 0.02f;
        if (growth > 4.0f)  growth = 4.0f;
        int dep_add = (int)(amount * 255.0f * growth);
        if (dep_add < 1) dep_add = 1;
        int dep_next = (int)c->depth + dep_add;
        if (dep_next > 255) dep_next = 255;
        c->depth = (uint8_t)dep_next;
    } else {
        c->depth = (uint8_t)((next * 4) / 16);
    }
    c->last_touch_ms = cls.realtime;

    f->last_touch_ms = cls.realtime;
    avfx_field_stats.hits_accepted++;
}

/* Phase 3f — snow footprint carve.  Walks all snow field buckets
 * matching the plane and subtracts `strength_01 * 255` from cells
 * within (half_extent_u, half_extent_v) of `center` along the
 * bucket's tangent axes.  Cells whose coverage drops to 0 are
 * removed from active_cells so the field's eviction logic sees
 * accurate population.  Seed is reserved for future per-foot
 * irregularity (left/right boot variance); currently unused. */
void AVFX_Field_CarveSnow(const vec3_t center, const vec3_t normal,
                          float half_extent_u, float half_extent_v,
                          float strength_01, uint32_t seed)
{
    (void)seed;
    if (strength_01 <= 0.0f) return;
    if (half_extent_u <= 0.0f || half_extent_v <= 0.0f) return;

    int sub = (int)(strength_01 * 255.0f);
    if (sub < 1) sub = 1;
    if (sub > 255) sub = 255;

    float d = DotProduct(center, normal);
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];

    for (int i = 0; i < FIELDS_PER_TYPE; i++) {
        if (!pool[i].in_use) continue;
        if (!avfx_planes_match(pool[i].plane_normal, pool[i].plane_dist,
                               normal, d))
            continue;

        avfx_field_t *f = &pool[i];

        /* Convert the carve extents from world units to cell
         * indices, with a 1-cell pad so a half-cell overlap on the
         * boundary still hits the cell. */
        vec3_t rel;
        VectorSubtract(center, f->origin_xy, rel);
        float cu = DotProduct(rel, f->axis_u);
        float cv = DotProduct(rel, f->axis_v);

        int gx_min = (int)((cu - half_extent_u) / FIELD_CELL_SIZE);
        int gx_max = (int)((cu + half_extent_u) / FIELD_CELL_SIZE);
        int gy_min = (int)((cv - half_extent_v) / FIELD_CELL_SIZE);
        int gy_max = (int)((cv + half_extent_v) / FIELD_CELL_SIZE);
        if (gx_min < 0) gx_min = 0;
        if (gy_min < 0) gy_min = 0;
        if (gx_max >= FIELD_GRID) gx_max = FIELD_GRID - 1;
        if (gy_max >= FIELD_GRID) gy_max = FIELD_GRID - 1;
        if (gx_min > gx_max || gy_min > gy_max)
            continue;

        bool any = false;
        for (int gy = gy_min; gy <= gy_max; gy++) {
            for (int gx = gx_min; gx <= gx_max; gx++) {
                avfx_field_cell_t *c = &f->cells[gy][gx];
                if (c->coverage == 0)
                    continue;
                /* P1 (Codex 2026-05-10) — coverage carve is a real
                 * coverage byte change → mark the cell dirty for the
                 * Optimized atlas update path.  Skipped under
                 * SNOWCAP only via the outer pool selection above. */
                avfx_field_mark_coverage_dirty_(f, gx, gy);
                /* P4B — coverage decreased.  Old max-stamped pixels
                 * for this cell may need to disappear; max-blend
                 * direct stamping cannot remove them.  Flag the
                 * batch as destructive so avfx.c falls back to the
                 * cluster path (which clears + restamps neighbours). */
                g_avfx_coverage_destructive_dirty = true;
                int next = (int)c->coverage - sub;
                if (next <= 0) {
                    c->coverage = 0;
                    c->depth    = 0;
                    f->active_cells--;
                    if (f->active_cells < 0) f->active_cells = 0;
                    /* P1D — coverage just transitioned to 0; clear
                     * the active-row bit so the cluster builder
                     * skips this cell. */
                    avfx_active_clr_(f, gx, gy);
                } else {
                    c->coverage = (uint8_t)next;
                    /* Phase 3j — snow depth carved proportionally to
                     * the coverage carve.  Without this, footsteps
                     * would punch the alpha but the volume cap kept
                     * its full height (boot prints in flat snow over
                     * a tall cap = visual mismatch). */
                    int dep_next = (int)c->depth - sub;
                    if (dep_next < 0) dep_next = 0;
                    c->depth = (uint8_t)dep_next;
                }
                c->last_touch_ms = cls.realtime;
                any = true;
            }
        }
        if (any)
            f->last_touch_ms = cls.realtime;
    }
}

float AVFX_Field_QueryCoverage(avfx_field_type_t type,
                               const vec3_t pos, const vec3_t normal)
{
    if (type >= AVFX_FIELD_TYPE_COUNT) return 0.0f;
    float d = DotProduct(pos, normal);
    avfx_field_t *pool = g_fields[type];
    for (int i = 0; i < FIELDS_PER_TYPE; i++) {
        if (!pool[i].in_use) continue;
        if (!avfx_planes_match(pool[i].plane_normal, pool[i].plane_dist,
                               normal, d))
            continue;
        int gx, gy;
        if (!avfx_field_world_to_cell(&pool[i], pos, &gx, &gy))
            continue;
        return pool[i].cells[gy][gx].coverage / 255.0f;
    }
    return 0.0f;
}

void AVFX_Field_Tick(int now_ms, int keep_ms)
{
    int total_active[AVFX_FIELD_TYPE_COUNT] = { 0 };
    int total_cells [AVFX_FIELD_TYPE_COUNT] = { 0 };

    for (int t = 0; t < AVFX_FIELD_TYPE_COUNT; t++) {
        avfx_field_t *pool = g_fields[t];
        for (int i = 0; i < FIELDS_PER_TYPE; i++) {
            if (!pool[i].in_use) continue;

            /* Drop the whole bucket if its last touch is older
             * than the keep window — saves us scanning empty
             * cells later. */
            if (now_ms - pool[i].last_touch_ms > keep_ms) {
                memset(&pool[i], 0, sizeof(pool[i]));
                continue;
            }

            total_active[t]++;
            total_cells [t] += pool[i].active_cells;
        }
    }

    for (int t = 0; t < AVFX_FIELD_TYPE_COUNT; t++) {
        avfx_field_stats.active_fields[t] = total_active[t];
        avfx_field_stats.active_cells [t] = total_cells [t];
    }
}

/* Q2 perf 2026-05-06: parallel field overlay emit.
 *
 * Old code walked all 128 buckets × 16384 cells sequentially in main
 * thread.  Most cells skip the threshold check (coverage<threshold)
 * cheaply.  Dispatch overhead was ~209 µs/frame in PO's perf log on
 * dense rain scenes.
 *
 * v1 (2026-05-06): per-bucket output buffer with cap 256.  Failed
 * for open arenas where a single bucket has 1000+ active cells —
 * cells past 256 dropped (PO Bugs/28: snow blanket sparse on q2dm1
 * central arena).
 *
 * v2 (2026-05-06): global shared output buffer with __atomic_fetch_add
 * counter.  Workers claim slot indices atomically, write their
 * overlay there.  No per-bucket cap — total cap = MAX_AVFX_OVERLAYS
 * (16384) which matches the engine's overall overlay budget.  Memory:
 * 16384 × ~210B ≈ 3.4 MB BSS. */
#define AVFX_FIELD_OVERLAY_OUT_MAX 16384
static r_avfx_overlay_t avfx_field_overlay_out[AVFX_FIELD_OVERLAY_OUT_MAX];
static int volatile     avfx_field_overlay_out_count;

typedef struct {
    avfx_field_type_t type;
    uint8_t           threshold;
    float             quad_extent;
    color_t           base_color;
    /* List of in-use bucket indices for this type, populated by main
     * before dispatch.  Workers index into this. */
    int               in_use_count;
    int               in_use_indices[FIELDS_PER_TYPE];
    /* Q1 LOD snapshot — workers can't read cvars; main snapshots
     * cl_avfx_render_lod_wu × cl_avfx_render_lod into ctx. */
    float             lod_far_wu;            /* 0 = LOD disabled */
    float             lod_fade_start_wu;
    float             lod_fade_band_inv;
    vec3_t            cam_pos;
    /* Phase 3j (B-lite, 2026-05-06) — snow volume snapshot.  Only
     * applies when type == AVFX_FIELD_SNOWCAP and volume_on is true.
     * volume_far is min(volume_near_wu, lod_far_wu) when LOD is on,
     * else volume_near_wu.  volume_h_max in wu, growth not needed
     * here (already applied at AddHit). */
    bool              volume_on;
    float             volume_far_wu;
    float             volume_h_max_wu;
    /* Phase 3A 2026-05-06: when the mesh primitive owns near-range
     * SNOWCAP rendering, the per-cell flat overlay would double-paint
     * (mesh on top, flat overlay underneath at z=plane+0.5).  As the
     * player moves and cells cross `mesh_far_wu`, that double layer
     * becomes a visible flicker / height-pop.  Suppress per-cell flat
     * overlay for SNOWCAP cells whose distance to camera < mesh_far_wu.
     * Outside that radius the flat path resumes (covers far cells the
     * mesh doesn't reach). */
    bool              mesh_suppress_snowcap_near;
    float             mesh_far_wu;
    /* Phase B 2026-05-07 — per-cell vertex displacement for valid
     * SNOWCAP overlay quads.  When on, the worker fills
     * `ov->volume_height` with smoothstep(depth/255) × h_max × jitter;
     * the renderer then displaces overlay vertices along
     * `ov->normal` by that amount.  Strictly visual; never invents
     * geometry over invalid cells (cells without AddHit don't emit
     * overlays in the first place). */
    bool              disp_on;
    float             disp_h_max_wu;
    /* Phase B3 (2026-05-07) — flat-overlay policy when V2 mesh is on:
     *   0  = always render flat (mesh + flat; Codex §6 second option,
     *        the production path).
     *   1  = always render flat (alias of 0; reserved).
     *   2  = suppress flat on mesh-owned cells (Codex §6 first option,
     *        kept as A/B-debug fallback). */
    int               v2_mesh_suppress_owned;
} avfx_field_emit_ctx_t;

/* Phase 3j — counters for cl_avfx_info diagnostics.  Reset at the
 * start of each EmitOverlays(SNOWCAP) call; populated atomically by
 * workers.  Read by avfx.c's cl_avfx_info handler. */
int volatile     avfx_field_snow_volume_count;
int volatile     avfx_field_snow_flat_count;
int volatile     avfx_field_snow_height_sum_q12;   /* fixed-point sum (height*4096) */
int volatile     avfx_field_snow_height_max_q8;    /* fixed-point max (height*256) */

/* Phase 3j — small uniform-ish hash to derive per-cell jitter from
 * (bucket, gx, gy).  Cheap; avoids float lookups.  Returns 0..1. */
static inline float avfx_field_hash01(uint32_t k)
{
    k ^= k >> 16;
    k *= 0x7feb352du;
    k ^= k >> 15;
    k *= 0x846ca68bu;
    k ^= k >> 16;
    return (float)(k & 0xFFFFFFu) * (1.0f / 16777216.0f);
}

static inline float avfx_field_smoothstep(float x)
{
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return x * x * (3.0f - 2.0f * x);
}

/* Phase B v2 — correlated low-frequency world-XY noise for shell
 * height variation.  Returns 0..1.  Uses a 2D integer-grid hash with
 * bilinear smoothing across cell corners so adjacent samples a few
 * world units apart produce CORRELATED values (smooth drift), not
 * random per-cell noise.  Wavelength ≈ 192 wu so a typical 32-wu
 * SNOWCAP cell sits well within one noise lobe — neighbour cells get
 * similar height multipliers, the silhouette across them reads as
 * one continuous gentle drift instead of independent random bumps. */
static inline float avfx_field_world_noise01(float wx, float wy)
{
    const float scale = 1.0f / 192.0f;
    float fx = wx * scale;
    float fy = wy * scale;
    int   ix = (int)floorf(fx);
    int   iy = (int)floorf(fy);
    float tx = fx - (float)ix;
    float ty = fy - (float)iy;
    /* smoothstep on grid fraction so corners blend smoothly */
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    float n00 = avfx_field_hash01((uint32_t)((ix * 73856093) ^ (iy * 19349663)));
    float n10 = avfx_field_hash01((uint32_t)(((ix + 1) * 73856093) ^ (iy * 19349663)));
    float n01 = avfx_field_hash01((uint32_t)((ix * 73856093) ^ ((iy + 1) * 19349663)));
    float n11 = avfx_field_hash01((uint32_t)(((ix + 1) * 73856093) ^ ((iy + 1) * 19349663)));
    float n0 = n00 + (n10 - n00) * tx;
    float n1 = n01 + (n11 - n01) * tx;
    return n0 + (n1 - n0) * ty;
}

static void avfx_field_emit_worker(void *user, int worker_id, int slice_lo, int slice_hi)
{
    (void)worker_id;
    const avfx_field_emit_ctx_t *ctx = (const avfx_field_emit_ctx_t *)user;
    avfx_field_t *pool = g_fields[ctx->type];
    uint8_t threshold = ctx->threshold;
    float quad_extent = ctx->quad_extent;
    float small_extent = FIELD_CELL_SIZE * 0.5f;
    color_t base_color = ctx->base_color;

    for (int idx = slice_lo; idx < slice_hi; idx++) {
        int b = ctx->in_use_indices[idx];
        const avfx_field_t *f = &pool[b];

        for (int gy = 0; gy < FIELD_GRID; gy++) {
            for (int gx = 0; gx < FIELD_GRID; gx++) {
                const avfx_field_cell_t *c = &f->cells[gy][gx];
                if (c->coverage < threshold) continue;

                /* Compute origin BEFORE LOD check — needed for
                 * distance test.  No atomic claim yet. */
                float u = (gx + 0.5f) * FIELD_CELL_SIZE;
                float v = (gy + 0.5f) * FIELD_CELL_SIZE;
                vec3_t origin;
                origin[0] = f->origin_xy[0]
                          + f->axis_u[0] * u
                          + f->axis_v[0] * v
                          + f->plane_normal[0] * 0.5f;
                origin[1] = f->origin_xy[1]
                          + f->axis_u[1] * u
                          + f->axis_v[1] * v
                          + f->plane_normal[1] * 0.5f;
                origin[2] = f->origin_xy[2]
                          + f->axis_u[2] * u
                          + f->axis_v[2] * v
                          + f->plane_normal[2] * 0.5f;

                /* Q1 LOD: distance-fade.  Cells beyond lod_far_wu
                 * fully culled (no atomic claim); cells in fade band
                 * get alpha multiplier.  Disabled when lod_far_wu==0.
                 * v9.25 (PO Bugs/28 flicker): LOD check moved BEFORE
                 * atomic claim — old code did fetch_add then fetch_sub
                 * to undo, racing with other workers' claims and
                 * causing slot mis-assignment → flicker. */
                float lod_mul = 1.0f;
                if (ctx->lod_far_wu > 0.0f) {
                    float dx = origin[0] - ctx->cam_pos[0];
                    float dy = origin[1] - ctx->cam_pos[1];
                    float dz = origin[2] - ctx->cam_pos[2];
                    float dist2 = dx*dx + dy*dy + dz*dz;
                    float far2  = ctx->lod_far_wu * ctx->lod_far_wu;
                    if (dist2 >= far2) continue;     /* skip without claim */
                    float fade2 = ctx->lod_fade_start_wu * ctx->lod_fade_start_wu;
                    if (dist2 > fade2) {
                        float dist = sqrtf(dist2);
                        float t = (ctx->lod_far_wu - dist)
                                * ctx->lod_fade_band_inv;
                        if (t < 0.0f) t = 0.0f;
                        if (t > 1.0f) t = 1.0f;
                        lod_mul = t;
                    }
                }

                /* Phase 3A — when the snow mesh primitive is on, the
                 * mesh OWNS all SNOWCAP rendering (near + far).  Flat
                 * overlay is disabled entirely to eliminate the
                 * boundary pop / flicker when the player crosses
                 * mesh_far_wu (Bugs/35).  Far cells the mesh doesn't
                 * cover simply don't render — but with default
                 * `cl_avfx_snow_mesh_near_wu = 4096` the mesh covers
                 * the entire visible map under typical play. */
                if (ctx->mesh_suppress_snowcap_near
                 && ctx->type == AVFX_FIELD_SNOWCAP) {
                    continue;
                }

                /* Phase B3 (2026-05-07) — mesh ownership policy.
                 * Codex §6 offers TWO options: suppress flat on
                 * mesh-owned cells, OR keep flat AND draw mesh slightly
                 * above with mesh opaque enough that base doesn't read
                 * as a second layer.  The first option (suppression)
                 * was tried and rejected — without flat under, the
                 * mesh reads as floating "paper sheets" with no body
                 * between mesh top and floor (Bugs/38 *10_25_*).
                 *
                 * Switched to the second option: flat ALWAYS renders
                 * (provides the dense overlapping-quad blanket PO
                 * accepted as Phase A "ТОП"); mesh sits above and
                 * adds 3D height variation on top.  The mesh-suppress
                 * path is retained as `v2_mesh_suppress_owned == 2`
                 * for A/B testing only. */
                if (ctx->type == AVFX_FIELD_SNOWCAP
                 && ctx->v2_mesh_suppress_owned >= 2
                 && AVFX_Field_IsCellMeshOwned(b, gx, gy)) {
                    continue;
                }

                /* Now claim slot atomically.  No undo path. */
                int slot = __atomic_fetch_add(&avfx_field_overlay_out_count,
                                              1, __ATOMIC_RELAXED);
                if (slot >= AVFX_FIELD_OVERLAY_OUT_MAX) {
                    __atomic_fetch_sub(&avfx_field_overlay_out_count,
                                       1, __ATOMIC_RELAXED);
                    goto bucket_done;
                }
                r_avfx_overlay_t *ov = &avfx_field_overlay_out[slot];
                memset(ov, 0, sizeof(*ov));
                VectorCopy(origin,             ov->origin);
                VectorCopy(f->plane_normal,    ov->normal);
                VectorCopy(f->axis_u,          ov->axis_u);
                VectorCopy(f->axis_v,          ov->axis_v);

                bool nbr_u_pos_filled = (gx + 1 < FIELD_GRID)
                                     && (f->cells[gy][gx + 1].coverage >= threshold);
                bool nbr_u_neg_filled = (gx > 0)
                                     && (f->cells[gy][gx - 1].coverage >= threshold);
                bool nbr_v_pos_filled = (gy + 1 < FIELD_GRID)
                                     && (f->cells[gy + 1][gx].coverage >= threshold);
                bool nbr_v_neg_filled = (gy > 0)
                                     && (f->cells[gy - 1][gx].coverage >= threshold);

                bool sup_u_pos = (c->support_mask & AVFX_SUPPORT_U_POS) != 0;
                bool sup_u_neg = (c->support_mask & AVFX_SUPPORT_U_NEG) != 0;
                bool sup_v_pos = (c->support_mask & AVFX_SUPPORT_V_POS) != 0;
                bool sup_v_neg = (c->support_mask & AVFX_SUPPORT_V_NEG) != 0;

                ov->extent_u_pos = (sup_u_pos || nbr_u_pos_filled) ? quad_extent : small_extent;
                ov->extent_u_neg = (sup_u_neg || nbr_u_neg_filled) ? quad_extent : small_extent;
                ov->extent_v_pos = (sup_v_pos || nbr_v_pos_filled) ? quad_extent : small_extent;
                ov->extent_v_neg = (sup_v_neg || nbr_v_neg_filled) ? quad_extent : small_extent;

                ov->rgba       = base_color;
                /* Phase 3j Bugs/33 polish + Bugs/34 retune: SNOWCAP
                 * coverage byte remapped onto a high alpha range so
                 * snow renders as nearly opaque and doesn't read as
                 * "translucent glass shelf" at hanging pit edges.
                 * Coverage `[16..255]` → alpha `[215..255]`.  Volume
                 * sub-pass also writes depth, so distant particles
                 * are properly occluded — alpha-blend just smooths
                 * the visible edge of solid snow. */
                if (ctx->type == AVFX_FIELD_SNOWCAP) {
                    int cov = c->coverage;
                    if (cov < 16) cov = 16;
                    int a = 215 + ((cov - 16) * 40) / (255 - 16);
                    if (a > 255) a = 255;
                    ov->rgba.u8[3] = (uint8_t)((float)a * lod_mul);
                } else {
                    ov->rgba.u8[3] = (uint8_t)((float)c->coverage * lod_mul);
                }
                ov->kind       = (ctx->type == AVFX_FIELD_SNOWCAP) ? 1 : 0;
                ov->flags      = 0;
                ov->edge_mask  = 0;
                ov->volume_height = 0.0f;
                ov->seed       = (uint32_t)((b << 16) | (gy << 8) | gx);

                /* Phase B v2 2026-05-07 — soft-shell thickness target.
                 * Computes a per-cell `volume_height` that the renderer
                 * uses to draw 2-3 translucent shells ABOVE the accepted
                 * base rect (which stays at surface height).  Height
                 * combines slow accumulated depth × correlated low-
                 * frequency world-XY noise × tiny per-cell jitter, so:
                 *   - thickness grows visibly during snowfall (depth);
                 *   - even at saturation, neighbour cells sit at slightly
                 *     different heights → silhouette across shells reads
                 *     as one continuous gentle drift, not independent
                 *     random bumps;
                 *   - per-cell jitter ±5% breaks any visible noise-grid
                 *     pattern without dominating the shape.
                 * Per Codex 2026-05-07 (report _codex_response.md §6):
                 * world noise is multiplicative on h_max, depth-byte
                 * stays as the time-driven term, no replacement. */
                /* Phase B v2 soft-shell flat-rect path retired 2026-05-07.
                 * Visible stratified pancakes per Bugs/38 *09_47*; new
                 * Phase B3 validated GPU mesh path replaces it via
                 * AVFX_Field_EmitSnowMeshesV2 / cl_avfx_snow_gpu_mesh.
                 * Diag counters retained so cl_avfx_info still reports
                 * field-emit-side health even when mesh path is on. */

                /* Phase 3j (B-lite) — promote near-range SNOWCAP cells
                 * to extruded volume geometry.  All gating already
                 * happened above: cell is past coverage threshold,
                 * within global LOD radius, sky-gate accepted at
                 * AddHit time.  Now check volume-near radius and
                 * compute height from depth byte. */
                if (ctx->volume_on) {
                    float dx = origin[0] - ctx->cam_pos[0];
                    float dy = origin[1] - ctx->cam_pos[1];
                    float dz = origin[2] - ctx->cam_pos[2];
                    float dist2 = dx*dx + dy*dy + dz*dz;
                    float vfar2 = ctx->volume_far_wu * ctx->volume_far_wu;
                    if (dist2 < vfar2) {
                        float depth01 = c->depth * (1.0f / 255.0f);
                        float h = ctx->volume_h_max_wu
                                * avfx_field_smoothstep(depth01);
                        /* Per-cell jitter ±20% from cell hash, keyed
                         * by (bucket << 16) | (gy << 8) | gx so the
                         * value is stable across frames.  Phase 2A
                         * retune: with snow blanket texture providing
                         * material variation, ±30% (Bugs/33) felt too
                         * blocky between neighbour cells; ±20% keeps
                         * the natural drift silhouette without the
                         * stepped checkerboard look. */
                        uint32_t k = (uint32_t)((b << 16) | (gy << 8) | gx);
                        float jitter = 0.80f + 0.40f * avfx_field_hash01(k);
                        h *= jitter;
                        if (h > ctx->volume_h_max_wu) h = ctx->volume_h_max_wu;
                        if (h >= 0.25f) {
                            ov->flags |= R_AVFX_OVERLAY_SNOW_VOLUME;
                            ov->volume_height = h;
                            /* edge_mask: side faces only on edges
                             * adjacent to an unfilled neighbour OR
                             * past a missing support bit.  Drawing
                             * sides between two filled neighbours
                             * would create a buried wall, costing
                             * fill rate without any silhouette win.
                             *
                             * Phase 3j Bugs/30 fix: extents stay at
                             * full quad_extent (48 wu, 1.5× overlap
                             * design) so the round-alpha top quad
                             * still blends smoothly between adjacent
                             * volume cells.  Side faces in the
                             * renderer use a fixed cell-edge offset
                             * (FIELD_CELL_SIZE/2 = 16 wu) instead of
                             * extent_X, so walls sit on the actual
                             * cell boundary and don't hang past
                             * geometry.  This split fixes both:
                             *  - Bugs/29 sides hanging in mid-air
                             *  - Bugs/30 isolated round blobs on
                             *    stair steps where my over-trim
                             *    broke top-quad overlap blending. */
                            uint8_t em = 0;
                            if (!nbr_u_pos_filled || !sup_u_pos) em |= R_AVFX_OVERLAY_EDGE_U_POS;
                            if (!nbr_u_neg_filled || !sup_u_neg) em |= R_AVFX_OVERLAY_EDGE_U_NEG;
                            if (!nbr_v_pos_filled || !sup_v_pos) em |= R_AVFX_OVERLAY_EDGE_V_POS;
                            if (!nbr_v_neg_filled || !sup_v_neg) em |= R_AVFX_OVERLAY_EDGE_V_NEG;
                            ov->edge_mask = em;
                            __atomic_fetch_add(&avfx_field_snow_volume_count, 1, __ATOMIC_RELAXED);
                            int hq12 = (int)(h * 4096.0f);
                            __atomic_fetch_add(&avfx_field_snow_height_sum_q12, hq12, __ATOMIC_RELAXED);
                            int hq8 = (int)(h * 256.0f);
                            int prev_max = __atomic_load_n(&avfx_field_snow_height_max_q8, __ATOMIC_RELAXED);
                            while (hq8 > prev_max
                                && !__atomic_compare_exchange_n(&avfx_field_snow_height_max_q8,
                                                                &prev_max, hq8, false,
                                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                                /* prev_max updated by CAS, retry */
                            }
                        } else {
                            __atomic_fetch_add(&avfx_field_snow_flat_count, 1, __ATOMIC_RELAXED);
                        }
                    } else {
                        __atomic_fetch_add(&avfx_field_snow_flat_count, 1, __ATOMIC_RELAXED);
                    }
                } else if (ctx->type == AVFX_FIELD_SNOWCAP) {
                    __atomic_fetch_add(&avfx_field_snow_flat_count, 1, __ATOMIC_RELAXED);
                }
            }
        }
bucket_done:
        ;
    }
}

void AVFX_Field_EmitOverlays(avfx_field_type_t type)
{
    if (type >= AVFX_FIELD_TYPE_COUNT) return;

    /* Per-type render parameters — inlined here instead of in a
     * static const struct so we can be confident the values
     * actually arrive at the renderer (designated initialisers
     * for unions inside arrays-of-structs have proven fragile in
     * past iterations).
     *
     * quad_extent vs FIELD_CELL_SIZE = 1.5× — each quad covers
     * 3× cell width.  TEXNUM_PARTICLE has a round soft-alpha
     * falloff, so a quad equal to the cell size renders as
     * isolated disks with visible gaps between cells (PO-observed
     * polka-dot pattern, q2dm1 snow).  3× cell extent makes
     * adjacent cells overlap heavily so the union of round alpha
     * blobs reads as a continuous blanket. */
    avfx_field_emit_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.type = type;
    ctx.base_color.u32 = 0;
    if (type == AVFX_FIELD_SNOWCAP) {
        ctx.threshold      = 16;
        ctx.quad_extent    = FIELD_CELL_SIZE * 1.5f;
        ctx.base_color.u8[0] = 240;
        ctx.base_color.u8[1] = 245;
        ctx.base_color.u8[2] = 255;
    } else if (type == AVFX_FIELD_RUNOFF) {
        ctx.threshold      = 4;
        ctx.quad_extent    = FIELD_CELL_SIZE * 1.5f;
        ctx.base_color.u8[0] = 60;
        ctx.base_color.u8[1] = 90;
        ctx.base_color.u8[2] = 140;
    } else {
        ctx.threshold      = 16;
        ctx.quad_extent    = FIELD_CELL_SIZE * 1.5f;
        ctx.base_color.u8[0] = 70;
        ctx.base_color.u8[1] = 95;
        ctx.base_color.u8[2] = 130;
    }

    /* Build in-use bucket index list — only buckets with in_use=true
     * have any cells to scan.  Reduces worker iterations to actual
     * work units. */
    avfx_field_t *pool = g_fields[type];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        if (pool[b].in_use && ctx.in_use_count < FIELDS_PER_TYPE) {
            ctx.in_use_indices[ctx.in_use_count++] = b;
        }
    }
    if (type == AVFX_FIELD_SNOWCAP) {
        __atomic_store_n(&avfx_field_snowcap_setup_in_use,
                         ctx.in_use_count, __ATOMIC_RELAXED);
    }
    if (ctx.in_use_count == 0) {
        avfx_field_stats.draw_items = 0;
        return;
    }

    /* Q1 LOD snapshot — read cvars by name (cvars in avfx.c are
     * file-static, look up via Cvar_FindVar to keep this TU
     * decoupled). */
    {
        cvar_t *lod_on_cv = Cvar_FindVar("cl_avfx_render_lod");
        cvar_t *lod_wu_cv = Cvar_FindVar("cl_avfx_render_lod_wu");
        bool   lod_on    = lod_on_cv && lod_on_cv->integer;
        float  lod_wu    = lod_on && lod_wu_cv ? lod_wu_cv->value : 0.0f;
        if (lod_wu < 0.0f) lod_wu = 0.0f;
        ctx.lod_far_wu        = lod_wu;
        ctx.lod_fade_start_wu = lod_wu * 0.70f;
        float band = lod_wu - ctx.lod_fade_start_wu;
        ctx.lod_fade_band_inv = (band > 0.0f) ? (1.0f / band) : 0.0f;
        VectorCopy(cl.refdef.vieworg, ctx.cam_pos);
    }

    /* TZ 2026-06-24 — emit NEAREST field buckets first.  All buckets' cells
     * share the single 16384-overlay budget with NO distance priority; on a
     * large map (cor_ffa_d) with Distance LOD OFF, far/old buckets behind the
     * camera could exhaust that budget before the bucket the player is standing
     * in emitted, so the wet floor under the player vanished while walking/
     * looking (PO).  Order in_use_indices by bucket-centre distance to the
     * camera so the player's own floor always claims overlay slots first; only
     * the farthest (least visible) coverage drops if the budget fills.  Pure
     * reordering — no coverage is culled. */
    if (ctx.in_use_count > 1) {
        const float half = FIELD_AREA_WU * 0.5f;
        float bdist2[FIELDS_PER_TYPE];
        for (int k = 0; k < ctx.in_use_count; k++) {
            const avfx_field_t *f = &pool[ctx.in_use_indices[k]];
            float cx = f->origin_xy[0] + (f->axis_u[0] + f->axis_v[0]) * half - ctx.cam_pos[0];
            float cy = f->origin_xy[1] + (f->axis_u[1] + f->axis_v[1]) * half - ctx.cam_pos[1];
            float cz = f->origin_xy[2] + (f->axis_u[2] + f->axis_v[2]) * half - ctx.cam_pos[2];
            bdist2[k] = cx * cx + cy * cy + cz * cz;
        }
        for (int a = 1; a < ctx.in_use_count; a++) {
            float dkey = bdist2[a];
            int   ikey = ctx.in_use_indices[a];
            int   j    = a - 1;
            while (j >= 0 && bdist2[j] > dkey) {
                bdist2[j + 1]            = bdist2[j];
                ctx.in_use_indices[j + 1] = ctx.in_use_indices[j];
                j--;
            }
            bdist2[j + 1]            = dkey;
            ctx.in_use_indices[j + 1] = ikey;
        }
    }

    /* Phase 3j (B-lite) — snow volume snapshot.  Volume only emitted
     * for AVFX_FIELD_SNOWCAP, only within volume_far_wu of camera,
     * only when toggle is on.  When LOD is enabled, the effective
     * far range is min(snow_volume_near_wu, lod_far_wu) so distant
     * cells fall back to the cheap flat overlay regardless of the
     * volume toggle.
     *
     * Phase 3A 2026-05-06: when `cl_avfx_snow_mesh` is on, the
     * connected mesh primitive replaces the per-cell volume
     * rectangles entirely; volume_on is forced off here so the
     * worker only emits flat overlays outside mesh range (mesh
     * pass handles near range). */
    ctx.volume_on       = false;
    ctx.volume_far_wu   = 0.0f;
    ctx.volume_h_max_wu = 0.0f;
    if (type == AVFX_FIELD_SNOWCAP) {
        cvar_t *vol_on_cv  = Cvar_FindVar("cl_avfx_snow_volume");
        cvar_t *vol_h_cv   = Cvar_FindVar("cl_avfx_snow_volume_h_max");
        cvar_t *vol_near_cv= Cvar_FindVar("cl_avfx_snow_volume_near_wu");
        cvar_t *mesh_on_cv = Cvar_FindVar("cl_avfx_snow_mesh");
        cvar_t *mesh_fb_cv = Cvar_FindVar("cl_avfx_snow_mesh_fallback");
        cvar_t *mesh_near_cv = Cvar_FindVar("cl_avfx_snow_mesh_near_wu");
        cvar_t *gpu_on_cv  = Cvar_FindVar("cl_avfx_snow_gpu");
        bool mesh_on = mesh_on_cv && mesh_on_cv->integer;
        bool mesh_fb = mesh_fb_cv && mesh_fb_cv->integer;
        bool gpu_on  = gpu_on_cv  && gpu_on_cv->integer;
        bool vol_on  = vol_on_cv && vol_on_cv->integer;
        /* Suppress per-cell volume entirely when mesh is on (no
         * fallback by default).  PO can re-enable via
         * `cl_avfx_snow_mesh_fallback 1` for A/B comparison. */
        if (mesh_on && !mesh_fb)
            vol_on = false;
        /* Phase A 2026-05-07 — when the GPU snow material is
         * enabled it OWNS SNOWCAP rendering: every cell goes
         * through the flat rect overlay path so `GLS_AVFX_SNOW`
         * applies and Phase B vertex displacement (if any) can
         * lift each cell along its normal.  The Phase 3j volume
         * sub-pass (extruded boxes — the old "tile" look) is
         * superseded; if a cell is flagged SNOW_VOLUME, it goes
         * to that sub-pass and bypasses the GPU material. */
        if (gpu_on)
            vol_on = false;
        /* Phase 3A — suppress per-cell flat overlay too in mesh
         * near-range when mesh is on.  Outside mesh range the flat
         * overlay still emits.  This eliminates the flicker / height-
         * pop seen when cells cross the mesh radius (Bugs/35). */
        ctx.mesh_suppress_snowcap_near = mesh_on && !mesh_fb;
        ctx.mesh_far_wu = 0.0f;
        if (ctx.mesh_suppress_snowcap_near) {
            float mesh_near = mesh_near_cv ? mesh_near_cv->value : 1280.0f;
            if (mesh_near < 0.0f) mesh_near = 0.0f;
            if (mesh_near > 4096.0f) mesh_near = 4096.0f;
            if (ctx.lod_far_wu > 0.0f && ctx.lod_far_wu < mesh_near)
                mesh_near = ctx.lod_far_wu;
            ctx.mesh_far_wu = mesh_near;
        }

        /* Phase B 2026-05-07 — per-cell SNOWCAP overlay vertex
         * displacement.  Snapshot cvars in main thread; worker
         * applies per-cell.  Capped to `cl_avfx_snow_volume_h_max`.
         * Reuses `gpu_on` from the volume-suppress block above. */
        cvar_t *disp_cv  = Cvar_FindVar("cl_avfx_snow_gpu_displace");
        bool disp_on = gpu_on && disp_cv && disp_cv->integer;
        ctx.disp_on = disp_on;
        ctx.disp_h_max_wu = 0.0f;
        if (disp_on) {
            float h_max = vol_h_cv ? vol_h_cv->value : 5.0f;
            if (h_max < 0.5f)  h_max = 0.5f;
            if (h_max > 32.0f) h_max = 32.0f;
            ctx.disp_h_max_wu = h_max;
        }
        /* Phase B3 — flat-overlay policy (0/1 = keep flat, 2 = suppress).
         * Driven by `cl_avfx_snow_gpu_mesh_suppress_flat` debug cvar
         * for A/B comparison; production keeps flat under mesh so the
         * blanket reads as a body, not a sheet. */
        cvar_t *gpu_mesh_supp = Cvar_FindVar("cl_avfx_snow_gpu_mesh_suppress_flat");
        ctx.v2_mesh_suppress_owned = gpu_mesh_supp ? gpu_mesh_supp->integer : 0;
        /* Diag — record the snapshot values straight from Setup so
         * cl_avfx_info can prove whether the issue is at snapshot time
         * (gpu_on / disp_cv read-back) vs worker-side. */
        __atomic_store_n(&avfx_field_snowcap_setup_disp_on,
                         disp_on ? 1 : 0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snowcap_setup_h_max_q8,
                         (int)(ctx.disp_h_max_wu * 256.0f), __ATOMIC_RELAXED);
        __atomic_fetch_add(&avfx_field_snowcap_setup_emit_calls, 1,
                           __ATOMIC_RELAXED);
        if (vol_on) {
            float h_max = vol_h_cv ? vol_h_cv->value : 5.0f;
            if (h_max < 0.0f)  h_max = 0.0f;
            if (h_max > 32.0f) h_max = 32.0f;
            float near_wu = vol_near_cv ? vol_near_cv->value : 768.0f;
            if (near_wu < 0.0f) near_wu = 0.0f;
            if (near_wu > 4096.0f) near_wu = 4096.0f;
            float vol_far = near_wu;
            if (ctx.lod_far_wu > 0.0f && ctx.lod_far_wu < vol_far)
                vol_far = ctx.lod_far_wu;
            if (h_max >= 0.25f && vol_far > 0.0f) {
                ctx.volume_on       = true;
                ctx.volume_far_wu   = vol_far;
                ctx.volume_h_max_wu = h_max;
            }
        }
        /* Reset snow-volume diagnostic counters for this frame. */
        __atomic_store_n(&avfx_field_snow_volume_count,    0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snow_flat_count,      0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snow_height_sum_q12,  0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snow_height_max_q8,   0, __ATOMIC_RELAXED);
        /* Phase B — per-cell displacement diagnostics. */
        __atomic_store_n(&avfx_field_snowcap_disp_reach_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snowcap_displaced_count,  0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snowcap_max_h_q8,         0, __ATOMIC_RELAXED);
        __atomic_store_n(&avfx_field_snowcap_max_depth,        0, __ATOMIC_RELAXED);
    }

    /* Reset shared output counter before parallel write phase. */
    avfx_field_overlay_out_count = 0;

    /* Phase 1 (parallel): worker writes overlays into shared atomic
     * buffer.  min_items_per_worker=2 — a single bucket is hefty
     * work (16384 cells), so each worker gets at least 2 buckets
     * before dispatching.  RunRangeEx falls back to inline main-
     * thread when total < min_items×2. */
    AVFX_Jobs_RunRangeEx(avfx_field_emit_worker, &ctx,
                         ctx.in_use_count, 2);

    /* Phase 2 (main): merge shared overlay buffer into engine pool. */
    int emitted = avfx_field_overlay_out_count;
    if (emitted > AVFX_FIELD_OVERLAY_OUT_MAX) emitted = AVFX_FIELD_OVERLAY_OUT_MAX;
    for (int k = 0; k < emitted; k++) {
        V_AddAvfxOverlay(&avfx_field_overlay_out[k]);
    }
    avfx_field_stats.draw_items = emitted;
}

/* ============================================================
 * Phase 3A — connected snow-mesh patches.
 *
 * Replaces the per-cell SNOW_VOLUME path inside near range so the
 * blanket reads as a smooth surface, not a 32-wu tile floor.
 *
 * Patch sizing: 8×8 cells = 256×256 wu world coverage.
 * Vertex grid: (8 × subdiv + 1)² = 9² (subdiv=1) or 17² (subdiv=2).
 * Heights: smoothstep(depth/255) × h_max × per-vertex jitter, with
 *          a small world-position noise breaking the cell-grid
 *          regularity.  Adjacent vertices share heights so the
 *          surface is genuinely connected.
 *
 * Sky-gate: cells already accepted by the strict v9.22 sky cache
 * via AddHit are the only ones that contribute to vertex height.
 * Vertices over un-covered cells get alpha 0 (invisible).
 * ============================================================ */

int volatile avfx_field_snow_mesh_patches;
int volatile avfx_field_snow_mesh_verts;
int volatile avfx_field_snow_mesh_culled;
int volatile avfx_field_snow_mesh_overflow;
int volatile avfx_field_snow_mesh_z_min_q4;
int volatile avfx_field_snow_mesh_z_max_q4;

int volatile avfx_field_snowcap_disp_reach_count;
int volatile avfx_field_snowcap_displaced_count;
int volatile avfx_field_snowcap_max_h_q8;
int volatile avfx_field_snowcap_max_depth;
int volatile avfx_field_snowcap_setup_disp_on;
int volatile avfx_field_snowcap_setup_h_max_q8;
int volatile avfx_field_snowcap_setup_emit_calls;
int volatile avfx_field_snowcap_setup_in_use;

#define AVFX_MESH_OUT_MAX 1024
static r_avfx_snow_patch_t avfx_mesh_out[AVFX_MESH_OUT_MAX];
static int volatile        avfx_mesh_out_count;

typedef struct {
    /* Patch grouping: each 8×8 cell block forms one patch. */
    int               patch_dim_cells;    /* 8 */
    int               patches_per_axis;   /* FIELD_GRID / 8 = 16 */
    int               vert_dim;           /* 9 (subdiv=1) or 17 (subdiv=2) */
    int               subdiv;             /* 1 or 2 */
    /* Per-bucket list of in-use buckets to scan. */
    int               in_use_count;
    int               in_use_indices[FIELDS_PER_TYPE];
    /* Snapshot snow rendering state. */
    float             h_max_wu;
    float             noise_amp_wu;
    float             uv_scale_wu;
    color_t           base_color;
    /* LOD / mesh-near snapshots. */
    float             mesh_far_wu;        /* effective near radius (clamped by LOD) */
    vec3_t            cam_pos;
    /* Coverage threshold below which a cell is considered "no snow". */
    uint8_t           threshold;
} avfx_mesh_emit_ctx_t;

/* Per-cell sample for vertex bilinear lookup.  Returns coverage and
 * depth from the SNOWCAP cell at world-XY position; zero if the
 * cell is empty / below threshold / not in any bucket grid. */
static inline void avfx_mesh_sample_cell(const avfx_field_t *f,
                                         int gx, int gy,
                                         uint8_t threshold,
                                         uint8_t *out_cov,
                                         uint8_t *out_dep)
{
    if (gx < 0 || gx >= FIELD_GRID || gy < 0 || gy >= FIELD_GRID) {
        *out_cov = 0; *out_dep = 0; return;
    }
    const avfx_field_cell_t *c = &f->cells[gy][gx];
    if (c->coverage < threshold) {
        *out_cov = 0; *out_dep = 0; return;
    }
    *out_cov = c->coverage;
    *out_dep = c->depth;
}

/* Bilinear interpolation of a uint8_t field at fractional (fx, fy) in
 * cell-grid space, where (cx0, cy0) is the integer cell containing
 * the sample point and (sx, sy) are the fractional offsets in [0, 1].
 * Returns float in [0, 255]. */
static inline float avfx_mesh_bilinear_u8(const avfx_field_t *f,
                                          int cx0, int cy0,
                                          float sx, float sy,
                                          uint8_t threshold,
                                          bool is_depth)
{
    uint8_t c00, c01, c10, c11;
    uint8_t d00, d01, d10, d11;
    avfx_mesh_sample_cell(f, cx0,     cy0,     threshold, &c00, &d00);
    avfx_mesh_sample_cell(f, cx0 + 1, cy0,     threshold, &c10, &d10);
    avfx_mesh_sample_cell(f, cx0,     cy0 + 1, threshold, &c01, &d01);
    avfx_mesh_sample_cell(f, cx0 + 1, cy0 + 1, threshold, &c11, &d11);
    float v00 = is_depth ? d00 : c00;
    float v01 = is_depth ? d01 : c01;
    float v10 = is_depth ? d10 : c10;
    float v11 = is_depth ? d11 : c11;
    float vx0 = v00 * (1.0f - sx) + v10 * sx;
    float vx1 = v01 * (1.0f - sx) + v11 * sx;
    return vx0 * (1.0f - sy) + vx1 * sy;
}

/* Phase 3A stabilization fix #4: bilinear sample of per-cell
 * `plane_d` over the patch cell area.  Cells with coverage below
 * threshold contribute the bucket's own `plane_dist` as a sane
 * fallback (so a vertex over an empty cell on the same bucket plane
 * doesn't snap to z=0).  Returns world-units distance along the
 * bucket normal. */
static inline float avfx_mesh_bilinear_plane_d(const avfx_field_t *f,
                                               int cx0, int cy0,
                                               float sx, float sy,
                                               uint8_t threshold)
{
    float p00, p01, p10, p11;
    {
        uint8_t cv, dp;
        avfx_mesh_sample_cell(f, cx0,     cy0,     threshold, &cv, &dp);
        p00 = (cv >= threshold && cx0 >= 0 && cx0 < FIELD_GRID
                                && cy0 >= 0 && cy0 < FIELD_GRID)
              ? f->cells[cy0][cx0].plane_d : f->plane_dist;
    }
    {
        uint8_t cv, dp;
        int gx = cx0 + 1, gy = cy0;
        avfx_mesh_sample_cell(f, gx, gy, threshold, &cv, &dp);
        p10 = (cv >= threshold && gx >= 0 && gx < FIELD_GRID
                                && gy >= 0 && gy < FIELD_GRID)
              ? f->cells[gy][gx].plane_d : f->plane_dist;
    }
    {
        uint8_t cv, dp;
        int gx = cx0, gy = cy0 + 1;
        avfx_mesh_sample_cell(f, gx, gy, threshold, &cv, &dp);
        p01 = (cv >= threshold && gx >= 0 && gx < FIELD_GRID
                                && gy >= 0 && gy < FIELD_GRID)
              ? f->cells[gy][gx].plane_d : f->plane_dist;
    }
    {
        uint8_t cv, dp;
        int gx = cx0 + 1, gy = cy0 + 1;
        avfx_mesh_sample_cell(f, gx, gy, threshold, &cv, &dp);
        p11 = (cv >= threshold && gx >= 0 && gx < FIELD_GRID
                                && gy >= 0 && gy < FIELD_GRID)
              ? f->cells[gy][gx].plane_d : f->plane_dist;
    }
    float px0 = p00 * (1.0f - sx) + p10 * sx;
    float px1 = p01 * (1.0f - sx) + p11 * sx;
    return px0 * (1.0f - sy) + px1 * sy;
}

/* Lightweight 2D value noise from a world-space position.  Used to
 * break up the regular cell-grid pattern in vertex heights without
 * requiring a noise texture.  Output range: roughly [-1, 1]. */
static inline float avfx_mesh_world_noise(float x, float y)
{
    /* Two-octave hash-driven value noise.  Scales tuned so the
     * dominant frequency is ~12 wu (visible texture-like ripples
     * at typical viewing distance), with a smaller higher-frequency
     * component for fine detail. */
    float n = 0.0f;
    {
        int xi = (int)floorf(x * (1.0f / 12.0f));
        int yi = (int)floorf(y * (1.0f / 12.0f));
        float fx = x * (1.0f / 12.0f) - xi;
        float fy = y * (1.0f / 12.0f) - yi;
        fx = fx * fx * (3.0f - 2.0f * fx);
        fy = fy * fy * (3.0f - 2.0f * fy);
        float a = avfx_field_hash01((uint32_t)((xi & 0xFFFF) | ((yi & 0xFFFF) << 16))) * 2.0f - 1.0f;
        float b = avfx_field_hash01((uint32_t)(((xi + 1) & 0xFFFF) | ((yi & 0xFFFF) << 16))) * 2.0f - 1.0f;
        float c = avfx_field_hash01((uint32_t)((xi & 0xFFFF) | (((yi + 1) & 0xFFFF) << 16))) * 2.0f - 1.0f;
        float d = avfx_field_hash01((uint32_t)(((xi + 1) & 0xFFFF) | (((yi + 1) & 0xFFFF) << 16))) * 2.0f - 1.0f;
        float ab = a * (1.0f - fx) + b * fx;
        float cd = c * (1.0f - fx) + d * fx;
        n += (ab * (1.0f - fy) + cd * fy) * 0.7f;
    }
    {
        int xi = (int)floorf(x * (1.0f / 4.0f));
        int yi = (int)floorf(y * (1.0f / 4.0f));
        float fx = x * (1.0f / 4.0f) - xi;
        float fy = y * (1.0f / 4.0f) - yi;
        fx = fx * fx * (3.0f - 2.0f * fx);
        fy = fy * fy * (3.0f - 2.0f * fy);
        float a = avfx_field_hash01((uint32_t)((xi & 0xFFFF) | ((yi & 0xFFFF) << 16)) ^ 0x9E3779B9u) * 2.0f - 1.0f;
        float b = avfx_field_hash01((uint32_t)(((xi + 1) & 0xFFFF) | ((yi & 0xFFFF) << 16)) ^ 0x9E3779B9u) * 2.0f - 1.0f;
        float c = avfx_field_hash01((uint32_t)((xi & 0xFFFF) | (((yi + 1) & 0xFFFF) << 16)) ^ 0x9E3779B9u) * 2.0f - 1.0f;
        float d = avfx_field_hash01((uint32_t)(((xi + 1) & 0xFFFF) | (((yi + 1) & 0xFFFF) << 16)) ^ 0x9E3779B9u) * 2.0f - 1.0f;
        float ab = a * (1.0f - fx) + b * fx;
        float cd = c * (1.0f - fx) + d * fx;
        n += (ab * (1.0f - fy) + cd * fy) * 0.3f;
    }
    return n;
}

static void avfx_mesh_emit_worker(void *user, int worker_id, int slice_lo, int slice_hi)
{
    (void)worker_id;
    const avfx_mesh_emit_ctx_t *ctx = (const avfx_mesh_emit_ctx_t *)user;
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];

    const int patch_dim_cells = ctx->patch_dim_cells;
    const int patches_per_axis = ctx->patches_per_axis;
    const int vert_dim = ctx->vert_dim;
    const float patch_size_wu = patch_dim_cells * FIELD_CELL_SIZE;
    const float far2 = ctx->mesh_far_wu * ctx->mesh_far_wu;

    for (int idx = slice_lo; idx < slice_hi; idx++) {
        int b = ctx->in_use_indices[idx];
        const avfx_field_t *f = &pool[b];

        for (int py = 0; py < patches_per_axis; py++) {
            for (int px = 0; px < patches_per_axis; px++) {
                int cell_x0 = px * patch_dim_cells;
                int cell_y0 = py * patch_dim_cells;

                /* Cheap empty check: skip patch if no covered cell
                 * inside the 8×8 block.  Avoids most patch work on
                 * partially-populated buckets. */
                bool any = false;
                for (int dy = 0; dy < patch_dim_cells && !any; dy++) {
                    for (int dx = 0; dx < patch_dim_cells; dx++) {
                        if (f->cells[cell_y0 + dy][cell_x0 + dx].coverage
                                >= ctx->threshold) {
                            any = true; break;
                        }
                    }
                }
                if (!any) continue;

                /* Patch origin in world: cell (cell_x0, cell_y0)
                 * lower corner.  axis_u/v are scaled to vertex
                 * spacing so origin + i*axis_u + j*axis_v lands on
                 * vertex (i, j). */
                float u0 = cell_x0 * FIELD_CELL_SIZE;
                float v0 = cell_y0 * FIELD_CELL_SIZE;
                vec3_t patch_origin;
                patch_origin[0] = f->origin_xy[0]
                                + f->axis_u[0] * u0
                                + f->axis_v[0] * v0
                                + f->plane_normal[0] * 0.5f;
                patch_origin[1] = f->origin_xy[1]
                                + f->axis_u[1] * u0
                                + f->axis_v[1] * v0
                                + f->plane_normal[1] * 0.5f;
                patch_origin[2] = f->origin_xy[2]
                                + f->axis_u[2] * u0
                                + f->axis_v[2] * v0
                                + f->plane_normal[2] * 0.5f;

                /* Patch center for LOD distance check (origin +
                 * half-extent in each tangent direction). */
                vec3_t patch_center;
                patch_center[0] = patch_origin[0]
                                + f->axis_u[0] * (patch_size_wu * 0.5f)
                                + f->axis_v[0] * (patch_size_wu * 0.5f);
                patch_center[1] = patch_origin[1]
                                + f->axis_u[1] * (patch_size_wu * 0.5f)
                                + f->axis_v[1] * (patch_size_wu * 0.5f);
                patch_center[2] = patch_origin[2]
                                + f->axis_u[2] * (patch_size_wu * 0.5f)
                                + f->axis_v[2] * (patch_size_wu * 0.5f);

                float dx = patch_center[0] - ctx->cam_pos[0];
                float dy = patch_center[1] - ctx->cam_pos[1];
                float dz = patch_center[2] - ctx->cam_pos[2];
                if (dx*dx + dy*dy + dz*dz >= far2) {
                    __atomic_fetch_add(&avfx_field_snow_mesh_culled, 1, __ATOMIC_RELAXED);
                    continue;
                }

                /* Claim a slot in the output buffer atomically. */
                int slot = __atomic_fetch_add(&avfx_mesh_out_count, 1, __ATOMIC_RELAXED);
                if (slot >= AVFX_MESH_OUT_MAX) {
                    __atomic_fetch_sub(&avfx_mesh_out_count, 1, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&avfx_field_snow_mesh_overflow, 1, __ATOMIC_RELAXED);
                    continue;
                }

                r_avfx_snow_patch_t *p = &avfx_mesh_out[slot];
                memset(p, 0, sizeof(*p));
                VectorCopy(patch_origin, p->origin);
                VectorCopy(f->plane_normal, p->normal);
                /* axis_u/v scaled to vertex spacing. */
                float vert_step_wu = patch_size_wu / (float)(vert_dim - 1);
                p->axis_u[0] = f->axis_u[0] * vert_step_wu;
                p->axis_u[1] = f->axis_u[1] * vert_step_wu;
                p->axis_u[2] = f->axis_u[2] * vert_step_wu;
                p->axis_v[0] = f->axis_v[0] * vert_step_wu;
                p->axis_v[1] = f->axis_v[1] * vert_step_wu;
                p->axis_v[2] = f->axis_v[2] * vert_step_wu;
                p->rgba       = ctx->base_color;
                p->cell_size  = FIELD_CELL_SIZE;
                p->uv_scale   = ctx->uv_scale_wu;
                p->h_max      = ctx->h_max_wu;
                p->dim        = (uint8_t)vert_dim;
                p->flags      = 0;
                p->seed       = (uint32_t)((b << 16) | (py << 8) | px);

                /* Per-vertex height + alpha: bilinear sample of
                 * coverage/depth from the underlying cell field at
                 * vertex world XY, plus a small world-noise wobble. */
                int vert_count = vert_dim * vert_dim;
                for (int j = 0; j < vert_dim; j++) {
                    for (int i = 0; i < vert_dim; i++) {
                        /* Fractional cell position of this vertex
                         * within the patch.  Range [0, patch_dim_cells]. */
                        float vu = (float)i / (float)(vert_dim - 1) * (float)patch_dim_cells;
                        float vv = (float)j / (float)(vert_dim - 1) * (float)patch_dim_cells;
                        /* Subtract 0.5 so vertex positions sit
                         * between cell centers (cell center is at
                         * (cx + 0.5, cy + 0.5) in cell-index space).
                         * Vertex (0,0) of the patch maps to the
                         * upper-left CORNER of cell (cell_x0,
                         * cell_y0) — sampling at (cell_x0 - 0.5,
                         * cell_y0 - 0.5) in cell space. */
                        float gx_f = (float)cell_x0 + vu - 0.5f;
                        float gy_f = (float)cell_y0 + vv - 0.5f;
                        int   gx0  = (int)floorf(gx_f);
                        int   gy0  = (int)floorf(gy_f);
                        float sx   = gx_f - (float)gx0;
                        float sy   = gy_f - (float)gy0;

                        float cov_f = avfx_mesh_bilinear_u8(f, gx0, gy0, sx, sy,
                                                            ctx->threshold, false);
                        float dep_f = avfx_mesh_bilinear_u8(f, gx0, gy0, sx, sy,
                                                            ctx->threshold, true);
                        float plane_d = avfx_mesh_bilinear_plane_d(f, gx0, gy0, sx, sy,
                                                                   ctx->threshold);

                        /* Smoothstep on depth01 for height; keep
                         * alpha proportional to coverage. */
                        float depth01 = dep_f * (1.0f / 255.0f);
                        float h_t = avfx_field_smoothstep(depth01);

                        /* World position for noise sampling so
                         * adjacent patches share a continuous noise
                         * stream (no per-patch restart). */
                        float wx = patch_origin[0]
                                 + f->axis_u[0] * (vu * FIELD_CELL_SIZE)
                                 + f->axis_v[0] * (vv * FIELD_CELL_SIZE);
                        float wy = patch_origin[1]
                                 + f->axis_u[1] * (vu * FIELD_CELL_SIZE)
                                 + f->axis_v[1] * (vv * FIELD_CELL_SIZE);
                        float noise = avfx_mesh_world_noise(wx, wy);

                        /* Final height in world units, then
                         * normalised to 0..255 for storage. */
                        float h_wu = h_t * ctx->h_max_wu
                                   + noise * ctx->noise_amp_wu;
                        if (h_wu < 0.0f) h_wu = 0.0f;
                        if (h_wu > ctx->h_max_wu) h_wu = ctx->h_max_wu;

                        int hq = (int)(h_wu / ctx->h_max_wu * 255.0f + 0.5f);
                        if (hq < 0) hq = 0;
                        if (hq > 255) hq = 255;

                        int idx_v = j * vert_dim + i;
                        p->height_q8[idx_v] = (uint8_t)hq;
                        /* Phase 3A stabilization fix #3 (Codex
                         * 2026-05-06): under the alpha-test pass,
                         * raw coverage byte (0..255) drops vertices
                         * with alpha around the 0.666 cutoff in a
                         * way that depends on per-frame texture
                         * sample variance → vertex pop / flicker.
                         * Remap covered cells to a stable opaque
                         * range matching Phase 2A's snow alpha
                         * floor `[215..255]`; sub-threshold cells
                         * stay at 0 (alpha-tested out cleanly). */
                        if (cov_f < (float)ctx->threshold) {
                            p->alpha[idx_v] = 0;
                        } else {
                            float t = (cov_f - (float)ctx->threshold)
                                    / (255.0f - (float)ctx->threshold);
                            if (t < 0.0f) t = 0.0f;
                            if (t > 1.0f) t = 1.0f;
                            float ts = t * t * (3.0f - 2.0f * t);
                            int a = 215 + (int)(40.0f * ts + 0.5f);
                            if (a > 255) a = 255;
                            p->alpha[idx_v] = (uint8_t)a;
                        }
                        /* Phase 3A stabilization fix #4: encode
                         * per-vertex plane offset relative to the
                         * bucket's first-hit plane, in 0.5-wu units
                         * (signed int8 → ±64 wu range, well past
                         * the 16-wu `avfx_planes_match()` tolerance).
                         * Renderer adds (offset / 2.0) along normal
                         * per vertex. */
                        float delta_d = plane_d - f->plane_dist;
                        int   po = (int)(delta_d * 2.0f + (delta_d >= 0 ? 0.5f : -0.5f));
                        if (po < -127) po = -127;
                        if (po >  127) po =  127;
                        p->plane_offset[idx_v] = (int8_t)po;
                    }
                }

                __atomic_fetch_add(&avfx_field_snow_mesh_patches, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&avfx_field_snow_mesh_verts, vert_count, __ATOMIC_RELAXED);

                /* Diagnostic: track world-Z range of emitted patches.
                 * Should be world-fixed (== floor surfaces) regardless
                 * of camera position.  If this range moves with player
                 * altitude, vertex placement is leaking cam.z. */
                int patch_z_min_q4 = (int)(patch_origin[2] * 16.0f);
                int patch_z_max_q4 = patch_z_min_q4
                                   + (int)(ctx->h_max_wu * 16.0f);
                int prev_min = __atomic_load_n(&avfx_field_snow_mesh_z_min_q4, __ATOMIC_RELAXED);
                while (patch_z_min_q4 < prev_min
                    && !__atomic_compare_exchange_n(&avfx_field_snow_mesh_z_min_q4,
                                                    &prev_min, patch_z_min_q4, false,
                                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                    ;
                int prev_max = __atomic_load_n(&avfx_field_snow_mesh_z_max_q4, __ATOMIC_RELAXED);
                while (patch_z_max_q4 > prev_max
                    && !__atomic_compare_exchange_n(&avfx_field_snow_mesh_z_max_q4,
                                                    &prev_max, patch_z_max_q4, false,
                                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                    ;
            }
        }
    }
}

/* qsort comparator over patch `seed` field for deterministic drain
 * order (Phase 3A stabilization fix #2). */
static int avfx_mesh_patch_key_cmp(const void *a, const void *b)
{
    uint32_t ka = ((const r_avfx_snow_patch_t *)a)->seed;
    uint32_t kb = ((const r_avfx_snow_patch_t *)b)->seed;
    if (ka < kb) return -1;
    if (ka > kb) return  1;
    return 0;
}

void AVFX_Field_EmitSnowMeshes(void)
{
    /* Master toggle. */
    cvar_t *mesh_on_cv = Cvar_FindVar("cl_avfx_snow_mesh");
    if (!mesh_on_cv || !mesh_on_cv->integer) return;

    avfx_mesh_emit_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    cvar_t *near_cv  = Cvar_FindVar("cl_avfx_snow_mesh_near_wu");
    cvar_t *subdiv_cv = Cvar_FindVar("cl_avfx_snow_mesh_subdiv");
    cvar_t *noise_cv = Cvar_FindVar("cl_avfx_snow_mesh_noise");
    cvar_t *h_max_cv = Cvar_FindVar("cl_avfx_snow_volume_h_max");
    cvar_t *uv_cv    = Cvar_FindVar("cl_avfx_snow_volume_uv_scale");
    cvar_t *lod_on_cv = Cvar_FindVar("cl_avfx_render_lod");
    cvar_t *lod_wu_cv = Cvar_FindVar("cl_avfx_render_lod_wu");

    float near_wu = near_cv ? near_cv->value : 1280.0f;
    if (near_wu < 0.0f) near_wu = 0.0f;
    if (near_wu > 4096.0f) near_wu = 4096.0f;

    int subdiv = subdiv_cv ? subdiv_cv->integer : 2;
    if (subdiv < 1) subdiv = 1;
    if (subdiv > 2) subdiv = 2;
    int vert_dim = 8 * subdiv + 1;

    float noise_mult = noise_cv ? noise_cv->value : 0.35f;
    if (noise_mult < 0.0f) noise_mult = 0.0f;
    if (noise_mult > 2.0f) noise_mult = 2.0f;

    float h_max = h_max_cv ? h_max_cv->value : 5.0f;
    if (h_max < 0.5f) h_max = 0.5f;
    if (h_max > 32.0f) h_max = 32.0f;

    /* Apply LOD clamp on near radius. */
    if (lod_on_cv && lod_on_cv->integer && lod_wu_cv && lod_wu_cv->value > 0.0f) {
        float lod_wu = lod_wu_cv->value;
        if (near_wu > lod_wu) near_wu = lod_wu;
    }

    if (near_wu <= 0.0f) return;

    ctx.patch_dim_cells   = R_AVFX_SNOW_PATCH_CELLS;
    ctx.patches_per_axis  = FIELD_GRID / R_AVFX_SNOW_PATCH_CELLS;
    ctx.vert_dim          = vert_dim;
    ctx.subdiv            = subdiv;
    ctx.h_max_wu          = h_max;
    /* Noise amplitude: small but visible.  Codex spec: amp =
     * min(1.0 wu, h_max * 0.20) × noise_mult. */
    float amp_max = h_max * 0.20f;
    if (amp_max > 1.0f) amp_max = 1.0f;
    ctx.noise_amp_wu      = amp_max * noise_mult;
    ctx.uv_scale_wu       = uv_cv ? uv_cv->value : 64.0f;
    if (ctx.uv_scale_wu < 16.0f)  ctx.uv_scale_wu = 16.0f;
    if (ctx.uv_scale_wu > 256.0f) ctx.uv_scale_wu = 256.0f;
    ctx.mesh_far_wu       = near_wu;
    VectorCopy(cl.refdef.vieworg, ctx.cam_pos);
    ctx.threshold         = 16;
    ctx.base_color.u32    = 0;
    ctx.base_color.u8[0]  = 240;
    ctx.base_color.u8[1]  = 245;
    ctx.base_color.u8[2]  = 255;
    ctx.base_color.u8[3]  = 255;

    /* Build in-use bucket list. */
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        if (pool[b].in_use && ctx.in_use_count < FIELDS_PER_TYPE) {
            ctx.in_use_indices[ctx.in_use_count++] = b;
        }
    }
    if (ctx.in_use_count == 0) return;

    /* Reset diagnostics + output counter. */
    __atomic_store_n(&avfx_field_snow_mesh_patches, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_snow_mesh_verts,   0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_snow_mesh_culled,  0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_snow_mesh_overflow,0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_snow_mesh_z_min_q4,  INT_MAX,  __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_snow_mesh_z_max_q4, -INT_MAX,  __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_mesh_out_count,          0, __ATOMIC_RELAXED);

    /* Worker dispatch — one bucket per worker slice; min items 1 so
     * each in-use bucket is its own work unit. */
    AVFX_Jobs_RunRangeEx(avfx_mesh_emit_worker, &ctx,
                         ctx.in_use_count, 1);

    /* Phase 3A stabilization (Codex 2026-05-06 fix #2): sort
     * patches by their stable per-patch key before draining to the
     * refresh queue.  Worker race order is non-deterministic — without
     * sort, the V_AddAvfxSnowPatch truncation (if any) drops a
     * different subset every frame → visible whole-surface shimmer
     * even with cap 1024 if heavy scene exceeds.  Patch `seed` is
     * already `(bucket << 16) | (py << 8) | px` so it doubles as the
     * deterministic key. */
    int emitted = avfx_mesh_out_count;
    if (emitted > AVFX_MESH_OUT_MAX) emitted = AVFX_MESH_OUT_MAX;
    if (emitted > 1) {
        qsort(avfx_mesh_out, emitted, sizeof(avfx_mesh_out[0]),
              avfx_mesh_patch_key_cmp);
    }
    for (int k = 0; k < emitted; k++) {
        V_AddAvfxSnowPatch(&avfx_mesh_out[k]);
    }
}

/* ============================================================
 * Phase B3 — Validated GPU Snow Carpet Mesh (2026-05-07)
 *
 * New mesh path under `cl_avfx_snow_gpu_mesh`.  Builds connected
 * snow surface only inside validated islands of the SNOWCAP field.
 * Adjacency between cells is gated by:
 *   - cell validity   (coverage ≥ threshold, support_mask CENTER, depth > 0)
 *   - mutual support  (e.g. A.SUPPORT_U_POS && B.SUPPORT_U_NEG for u-edge)
 *   - plane_d delta   (≤ ~1.5 wu — stair / ledge / brush step rejected)
 *
 * Quads that fail adjacency are TOPOLOGICALLY skipped via the
 * `quad_emit_mask` bitmap on the patch descriptor — not hidden behind
 * vertex alpha.  Renderer obeys the mask, so stair treads stay as
 * separate snow islands instead of bridging across the riser.
 *
 * Per-vertex height uses a macro (~192 wu wavelength) + mid (~64 wu)
 * world-XY noise mix, capped to 1 wu geometric amplitude — fine
 * detail belongs in Phase A's fragment shader, not in the mesh.
 *
 * Cells covered by an emitted quad are marked in `avfx_v2_cell_owned`
 * so the flat overlay path can suppress its own per-cell emission on
 * those cells (no double-bright top + base z-fight).
 * ============================================================ */

int volatile avfx_field_v2_mesh_patches;
int volatile avfx_field_v2_mesh_quads_emitted;
int volatile avfx_field_v2_mesh_quads_skipped_invalid_cell;
int volatile avfx_field_v2_mesh_quads_skipped_planed;
int volatile avfx_field_v2_mesh_quads_skipped_support;
int volatile avfx_field_v2_mesh_cells_owned;

/* Per-frame ownership bitmap.  1 bit per (bucket, gx, gy).  Reset to
 * 0 at the start of every EmitSnowMeshesV2 call.  The flat overlay
 * worker calls AVFX_Field_IsCellMeshOwned to check whether to skip
 * its own per-cell quad on a SNOWCAP cell. */
#define AVFX_V2_OWNERSHIP_BYTES_PER_BUCKET ((FIELD_GRID * FIELD_GRID) / 8)
static uint8_t avfx_v2_cell_owned[FIELDS_PER_TYPE]
                                 [AVFX_V2_OWNERSHIP_BYTES_PER_BUCKET];

static inline void avfx_v2_set_cell_owned(int b, int gx, int gy)
{
    if ((unsigned)b >= FIELDS_PER_TYPE) return;
    if ((unsigned)gx >= FIELD_GRID || (unsigned)gy >= FIELD_GRID) return;
    int idx = gy * FIELD_GRID + gx;
    avfx_v2_cell_owned[b][idx >> 3] |= (uint8_t)(1u << (idx & 7));
}

bool AVFX_Field_IsCellMeshOwned(int bucket, int gx, int gy)
{
    if ((unsigned)bucket >= FIELDS_PER_TYPE) return false;
    if ((unsigned)gx >= FIELD_GRID || (unsigned)gy >= FIELD_GRID) return false;
    int idx = gy * FIELD_GRID + gx;
    return (avfx_v2_cell_owned[bucket][idx >> 3] >> (idx & 7)) & 1u;
}

/* Macro noise — wavelength ≈ 192 wu, multiplicative on h_max via
 * mix(0.65, 1.0, n).  Drives the slow continental drift across
 * floors. */
static inline float avfx_v2_macro_noise(float wx, float wy)
{
    const float scale = 1.0f / 192.0f;
    float fx = wx * scale, fy = wy * scale;
    int   ix = (int)floorf(fx), iy = (int)floorf(fy);
    float tx = fx - ix, ty = fy - iy;
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    float n00 = avfx_field_hash01((uint32_t)((ix * 73856093) ^ (iy * 19349663)));
    float n10 = avfx_field_hash01((uint32_t)(((ix + 1) * 73856093) ^ (iy * 19349663)));
    float n01 = avfx_field_hash01((uint32_t)((ix * 73856093) ^ ((iy + 1) * 19349663)));
    float n11 = avfx_field_hash01((uint32_t)(((ix + 1) * 73856093) ^ ((iy + 1) * 19349663)));
    float n0 = n00 + (n10 - n00) * tx;
    float n1 = n01 + (n11 - n01) * tx;
    return n0 + (n1 - n0) * ty;
}

/* Mid noise — wavelength ≈ 64 wu, additive small_amp ≤ 1 wu.  Adds
 * gentle drifts inside the macro shape. */
static inline float avfx_v2_mid_noise(float wx, float wy)
{
    const float scale = 1.0f / 64.0f;
    float fx = wx * scale, fy = wy * scale;
    int   ix = (int)floorf(fx), iy = (int)floorf(fy);
    float tx = fx - ix, ty = fy - iy;
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    uint32_t saltK = 0x9E3779B9u;
    float n00 = avfx_field_hash01(((uint32_t)((ix * 73856093) ^ (iy * 19349663))) ^ saltK);
    float n10 = avfx_field_hash01(((uint32_t)(((ix + 1) * 73856093) ^ (iy * 19349663))) ^ saltK);
    float n01 = avfx_field_hash01(((uint32_t)((ix * 73856093) ^ ((iy + 1) * 19349663))) ^ saltK);
    float n11 = avfx_field_hash01(((uint32_t)(((ix + 1) * 73856093) ^ ((iy + 1) * 19349663))) ^ saltK);
    float n0 = n00 + (n10 - n00) * tx;
    float n1 = n01 + (n11 - n01) * tx;
    return (n0 + (n1 - n0) * ty) * 2.0f - 1.0f;   /* range −1..+1 */
}

typedef struct {
    int               patch_dim_cells;
    int               patches_per_axis;
    int               vert_dim;            /* 9 or 17 */
    int               subdiv;              /* 1 or 2 */
    int               in_use_count;
    int               in_use_indices[FIELDS_PER_TYPE];
    float             h_max_wu;
    float             noise_mid_amp_wu;    /* ≤ 1 wu */
    float             uv_scale_wu;
    color_t           base_color;
    float             mesh_far_wu;         /* 0 = no LOD cull */
    vec3_t            cam_pos;
    uint8_t           threshold;           /* coverage threshold */
    float             plane_delta_max_wu;  /* hard discontinuity gate */
} avfx_v2_emit_ctx_t;

static void avfx_v2_emit_worker(void *user, int worker_id, int slice_lo, int slice_hi)
{
    (void)worker_id;
    const avfx_v2_emit_ctx_t *ctx = (const avfx_v2_emit_ctx_t *)user;
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];

    const int pdc = ctx->patch_dim_cells;
    const int ppa = ctx->patches_per_axis;
    const int vert_dim = ctx->vert_dim;
    const int subdiv = ctx->subdiv;
    const float patch_size_wu = pdc * FIELD_CELL_SIZE;
    const float far2 = (ctx->mesh_far_wu > 0.0f)
                      ? (ctx->mesh_far_wu * ctx->mesh_far_wu) : 0.0f;
    const float plane_delta_max = ctx->plane_delta_max_wu;

    for (int idx = slice_lo; idx < slice_hi; idx++) {
        int b = ctx->in_use_indices[idx];
        const avfx_field_t *f = &pool[b];

        for (int py = 0; py < ppa; py++) {
            for (int px = 0; px < ppa; px++) {
                int cell_x0 = px * pdc;
                int cell_y0 = py * pdc;

                /* Quick empty-block check. */
                bool any = false;
                for (int dy = 0; dy < pdc && !any; dy++) {
                    for (int dx = 0; dx < pdc; dx++) {
                        if (f->cells[cell_y0 + dy][cell_x0 + dx].coverage
                                >= ctx->threshold) {
                            any = true;
                            break;
                        }
                    }
                }
                if (!any) continue;

                /* Per-cell validity for this 8×8 block. */
                bool cv[8][8];
                for (int cy = 0; cy < 8; cy++) {
                    for (int cx = 0; cx < 8; cx++) {
                        const avfx_field_cell_t *c = &f->cells[cell_y0 + cy][cell_x0 + cx];
                        cv[cy][cx] = (c->coverage >= ctx->threshold)
                                  && ((c->support_mask & AVFX_SUPPORT_CENTER) != 0)
                                  && (c->depth > 0);
                    }
                }

                /* Patch origin (vertex (0,0) world position). */
                float u0 = cell_x0 * FIELD_CELL_SIZE;
                float v0 = cell_y0 * FIELD_CELL_SIZE;
                vec3_t patch_origin;
                patch_origin[0] = f->origin_xy[0] + f->axis_u[0] * u0
                                + f->axis_v[0] * v0 + f->plane_normal[0] * 0.5f;
                patch_origin[1] = f->origin_xy[1] + f->axis_u[1] * u0
                                + f->axis_v[1] * v0 + f->plane_normal[1] * 0.5f;
                patch_origin[2] = f->origin_xy[2] + f->axis_u[2] * u0
                                + f->axis_v[2] * v0 + f->plane_normal[2] * 0.5f;

                /* LOD distance check on patch center. */
                if (far2 > 0.0f) {
                    vec3_t pc;
                    pc[0] = patch_origin[0]
                          + f->axis_u[0] * (patch_size_wu * 0.5f)
                          + f->axis_v[0] * (patch_size_wu * 0.5f);
                    pc[1] = patch_origin[1]
                          + f->axis_u[1] * (patch_size_wu * 0.5f)
                          + f->axis_v[1] * (patch_size_wu * 0.5f);
                    pc[2] = patch_origin[2]
                          + f->axis_u[2] * (patch_size_wu * 0.5f)
                          + f->axis_v[2] * (patch_size_wu * 0.5f);
                    float dx = pc[0] - ctx->cam_pos[0];
                    float dy = pc[1] - ctx->cam_pos[1];
                    float dz = pc[2] - ctx->cam_pos[2];
                    if (dx*dx + dy*dy + dz*dz >= far2) continue;
                }

                /* Claim output slot. */
                int slot = __atomic_fetch_add(&avfx_mesh_out_count, 1, __ATOMIC_RELAXED);
                if (slot >= AVFX_MESH_OUT_MAX) {
                    __atomic_fetch_sub(&avfx_mesh_out_count, 1, __ATOMIC_RELAXED);
                    continue;
                }
                r_avfx_snow_patch_t *p = &avfx_mesh_out[slot];
                memset(p, 0, sizeof(*p));
                VectorCopy(patch_origin, p->origin);
                VectorCopy(f->plane_normal, p->normal);
                float vert_step_wu = patch_size_wu / (float)(vert_dim - 1);
                p->axis_u[0] = f->axis_u[0] * vert_step_wu;
                p->axis_u[1] = f->axis_u[1] * vert_step_wu;
                p->axis_u[2] = f->axis_u[2] * vert_step_wu;
                p->axis_v[0] = f->axis_v[0] * vert_step_wu;
                p->axis_v[1] = f->axis_v[1] * vert_step_wu;
                p->axis_v[2] = f->axis_v[2] * vert_step_wu;
                p->rgba       = ctx->base_color;
                p->cell_size  = FIELD_CELL_SIZE;
                p->uv_scale   = ctx->uv_scale_wu;
                p->h_max      = ctx->h_max_wu;
                p->dim        = (uint8_t)vert_dim;
                p->flags      = R_AVFX_SNOW_PATCH_FLAG_PHASE_B3;
                p->seed       = (uint32_t)((b << 16) | (py << 8) | px);

                /* Per-vertex: macro-noise multiplier on h, additive
                 * mid-noise (≤ noise_mid_amp_wu).  Bilinear sample of
                 * coverage/depth/plane_d from underlying cells. */
                for (int j = 0; j < vert_dim; j++) {
                    for (int i = 0; i < vert_dim; i++) {
                        float vu = (float)i / (float)(vert_dim - 1) * (float)pdc;
                        float vv = (float)j / (float)(vert_dim - 1) * (float)pdc;
                        float gx_f = (float)cell_x0 + vu - 0.5f;
                        float gy_f = (float)cell_y0 + vv - 0.5f;
                        int   gx0  = (int)floorf(gx_f);
                        int   gy0  = (int)floorf(gy_f);
                        float sx   = gx_f - (float)gx0;
                        float sy   = gy_f - (float)gy0;

                        float cov_f = avfx_mesh_bilinear_u8(f, gx0, gy0, sx, sy,
                                                            ctx->threshold, false);
                        float dep_f = avfx_mesh_bilinear_u8(f, gx0, gy0, sx, sy,
                                                            ctx->threshold, true);
                        float plane_d = avfx_mesh_bilinear_plane_d(f, gx0, gy0, sx, sy,
                                                                   ctx->threshold);

                        float depth01 = dep_f * (1.0f / 255.0f);
                        float h_t = avfx_field_smoothstep(depth01);

                        float wx = patch_origin[0]
                                 + f->axis_u[0] * (vu * FIELD_CELL_SIZE)
                                 + f->axis_v[0] * (vv * FIELD_CELL_SIZE);
                        float wy = patch_origin[1]
                                 + f->axis_u[1] * (vu * FIELD_CELL_SIZE)
                                 + f->axis_v[1] * (vv * FIELD_CELL_SIZE);

                        float macro = avfx_v2_macro_noise(wx, wy);   /* 0..1 */
                        float macro_mul = 0.65f + 0.35f * macro;     /* mix(0.65, 1.0, macro) */
                        float mid   = avfx_v2_mid_noise(wx, wy);     /* −1..+1 */

                        float h_wu = ctx->h_max_wu * h_t * macro_mul
                                   + mid * ctx->noise_mid_amp_wu;
                        if (h_wu < 0.0f) h_wu = 0.0f;
                        if (h_wu > ctx->h_max_wu) h_wu = ctx->h_max_wu;

                        int hq = (int)(h_wu / ctx->h_max_wu * 255.0f + 0.5f);
                        if (hq < 0) hq = 0;
                        if (hq > 255) hq = 255;
                        int idx_v = j * vert_dim + i;
                        p->height_q8[idx_v] = (uint8_t)hq;

                        if (cov_f < (float)ctx->threshold) {
                            p->alpha[idx_v] = 0;
                        } else {
                            float t = (cov_f - (float)ctx->threshold)
                                    / (255.0f - (float)ctx->threshold);
                            if (t < 0.0f) t = 0.0f;
                            if (t > 1.0f) t = 1.0f;
                            float ts = t * t * (3.0f - 2.0f * t);
                            int a = 215 + (int)(40.0f * ts + 0.5f);
                            if (a > 255) a = 255;
                            p->alpha[idx_v] = (uint8_t)a;
                        }

                        float delta_d = plane_d - f->plane_dist;
                        int   po = (int)(delta_d * 2.0f + (delta_d >= 0 ? 0.5f : -0.5f));
                        if (po < -127) po = -127;
                        if (po >  127) po =  127;
                        p->plane_offset[idx_v] = (int8_t)po;
                    }
                }

                /* Per-quad emit decisions.  For subdiv=1 (dim=9), every
                 * quad spans one cell entirely (cell-aligned).  For
                 * subdiv=2 (dim=17), 2×2 sub-quads sit inside each cell;
                 * boundary sub-quads (q%subdiv == subdiv-1) coincide
                 * with cell edges and need the adjacency check. */
                int dim_m1 = vert_dim - 1;
                int patches_emitted_in_this = 0;
                for (int qj = 0; qj < dim_m1; qj++) {
                    for (int qi = 0; qi < dim_m1; qi++) {
                        int cqi = qi / subdiv;
                        int cqj = qj / subdiv;
                        if (cqi >= 8 || cqj >= 8) continue;

                        if (!cv[cqj][cqi]) {
                            __atomic_fetch_add(&avfx_field_v2_mesh_quads_skipped_invalid_cell,
                                               1, __ATOMIC_RELAXED);
                            continue;
                        }

                        const avfx_field_cell_t *c =
                            &f->cells[cell_y0 + cqj][cell_x0 + cqi];

                        bool ok = true;

                        /* Adjacency to right neighbour — only at the
                         * cell's right edge sub-quad, AND only when
                         * neighbour is valid (boundary cells: alpha
                         * fades on right side, no quad gate needed). */
                        bool right_edge = ((qi % subdiv) == subdiv - 1);
                        if (ok && right_edge && cqi + 1 < 8 && cv[cqj][cqi + 1]) {
                            const avfx_field_cell_t *cR =
                                &f->cells[cell_y0 + cqj][cell_x0 + cqi + 1];
                            if (!(c->support_mask & AVFX_SUPPORT_U_POS) ||
                                !(cR->support_mask & AVFX_SUPPORT_U_NEG)) {
                                ok = false;
                                __atomic_fetch_add(&avfx_field_v2_mesh_quads_skipped_support,
                                                   1, __ATOMIC_RELAXED);
                            } else if (fabsf(c->plane_d - cR->plane_d) > plane_delta_max) {
                                ok = false;
                                __atomic_fetch_add(&avfx_field_v2_mesh_quads_skipped_planed,
                                                   1, __ATOMIC_RELAXED);
                            }
                        }

                        bool top_edge = ((qj % subdiv) == subdiv - 1);
                        if (ok && top_edge && cqj + 1 < 8 && cv[cqj + 1][cqi]) {
                            const avfx_field_cell_t *cT =
                                &f->cells[cell_y0 + cqj + 1][cell_x0 + cqi];
                            if (!(c->support_mask & AVFX_SUPPORT_V_POS) ||
                                !(cT->support_mask & AVFX_SUPPORT_V_NEG)) {
                                ok = false;
                                __atomic_fetch_add(&avfx_field_v2_mesh_quads_skipped_support,
                                                   1, __ATOMIC_RELAXED);
                            } else if (fabsf(c->plane_d - cT->plane_d) > plane_delta_max) {
                                ok = false;
                                __atomic_fetch_add(&avfx_field_v2_mesh_quads_skipped_planed,
                                                   1, __ATOMIC_RELAXED);
                            }
                        }

                        if (ok) {
                            int q_idx = qj * dim_m1 + qi;
                            p->quad_emit_mask[q_idx >> 3] |=
                                (uint8_t)(1u << (q_idx & 7));
                            patches_emitted_in_this++;
                        }
                    }
                }

                /* Mark covered cells as mesh-owned for flat-overlay
                 * suppression.  Walk the cells whose quads emitted at
                 * least once. */
                for (int cy = 0; cy < 8; cy++) {
                    for (int cx = 0; cx < 8; cx++) {
                        if (!cv[cy][cx]) continue;
                        /* Any quad inside this cell that emitted? */
                        bool any_quad = false;
                        for (int sj = 0; sj < subdiv && !any_quad; sj++) {
                            int qj = cy * subdiv + sj;
                            if (qj >= dim_m1) break;
                            for (int si = 0; si < subdiv; si++) {
                                int qi = cx * subdiv + si;
                                if (qi >= dim_m1) break;
                                int q_idx = qj * dim_m1 + qi;
                                if (p->quad_emit_mask[q_idx >> 3]
                                        & (uint8_t)(1u << (q_idx & 7))) {
                                    any_quad = true;
                                    break;
                                }
                            }
                        }
                        if (any_quad) {
                            avfx_v2_set_cell_owned(b,
                                                    cell_x0 + cx, cell_y0 + cy);
                            __atomic_fetch_add(&avfx_field_v2_mesh_cells_owned,
                                               1, __ATOMIC_RELAXED);
                        }
                    }
                }

                __atomic_fetch_add(&avfx_field_v2_mesh_patches, 1, __ATOMIC_RELAXED);
                (void)patches_emitted_in_this;
                __atomic_fetch_add(&avfx_field_v2_mesh_quads_emitted,
                                   patches_emitted_in_this, __ATOMIC_RELAXED);
            }
        }
    }
}

void AVFX_Field_EmitSnowMeshesV2(void)
{
    cvar_t *gpu_mesh_cv = Cvar_FindVar("cl_avfx_snow_gpu_mesh");
    if (!gpu_mesh_cv || !gpu_mesh_cv->integer) return;

    cvar_t *q_cv     = Cvar_FindVar("cl_avfx_snow_gpu_mesh_quality");
    cvar_t *h_cv     = Cvar_FindVar("cl_avfx_snow_gpu_mesh_h_max");
    cvar_t *noise_cv = Cvar_FindVar("cl_avfx_snow_gpu_mesh_noise");
    cvar_t *uv_cv    = Cvar_FindVar("cl_avfx_snow_volume_uv_scale");
    cvar_t *lod_on_cv = Cvar_FindVar("cl_avfx_render_lod");
    cvar_t *lod_wu_cv = Cvar_FindVar("cl_avfx_render_lod_wu");

    avfx_v2_emit_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    int q = q_cv ? q_cv->integer : 1;
    if (q < 0) q = 0;
    if (q > 2) q = 2;
    int subdiv = (q == 0) ? 1 : 2;
    int vert_dim = 8 * subdiv + 1;
    ctx.patch_dim_cells  = R_AVFX_SNOW_PATCH_CELLS;
    ctx.patches_per_axis = FIELD_GRID / R_AVFX_SNOW_PATCH_CELLS;
    ctx.vert_dim         = vert_dim;
    ctx.subdiv           = subdiv;

    float h_max = h_cv ? h_cv->value : 4.0f;
    if (h_max < 0.5f)  h_max = 0.5f;
    if (h_max > 32.0f) h_max = 32.0f;
    ctx.h_max_wu = h_max;

    float noise_mult = noise_cv ? noise_cv->value : 0.35f;
    if (noise_mult < 0.0f) noise_mult = 0.0f;
    if (noise_mult > 2.0f) noise_mult = 2.0f;
    /* Mid-noise additive amplitude capped to 1 wu per Codex §7. */
    float mid_amp = 1.0f * noise_mult;
    if (mid_amp > 1.0f) mid_amp = 1.0f;
    ctx.noise_mid_amp_wu = mid_amp;

    ctx.uv_scale_wu = uv_cv ? uv_cv->value : 64.0f;
    if (ctx.uv_scale_wu < 16.0f)  ctx.uv_scale_wu = 16.0f;
    if (ctx.uv_scale_wu > 256.0f) ctx.uv_scale_wu = 256.0f;

    /* Use global LOD as the upper bound; 0 == no LOD cull. */
    if (lod_on_cv && lod_on_cv->integer && lod_wu_cv && lod_wu_cv->value > 0.0f) {
        ctx.mesh_far_wu = lod_wu_cv->value;
    } else {
        ctx.mesh_far_wu = 0.0f;
    }
    VectorCopy(cl.refdef.vieworg, ctx.cam_pos);

    ctx.threshold = 16;
    ctx.base_color.u32 = 0;
    ctx.base_color.u8[0] = 240;
    ctx.base_color.u8[1] = 245;
    ctx.base_color.u8[2] = 255;
    ctx.base_color.u8[3] = 255;

    /* Codex §5.2 default plane_d delta limit — stair / lift / brush
     * step bigger than this is treated as a hard discontinuity. */
    ctx.plane_delta_max_wu = 1.5f;

    /* In-use bucket list. */
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        if (pool[b].in_use && ctx.in_use_count < FIELDS_PER_TYPE) {
            ctx.in_use_indices[ctx.in_use_count++] = b;
        }
    }
    if (ctx.in_use_count == 0) return;

    /* Reset diagnostics + ownership bitmap + output queue. */
    __atomic_store_n(&avfx_field_v2_mesh_patches,                  0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_v2_mesh_quads_emitted,            0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_v2_mesh_quads_skipped_invalid_cell, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_v2_mesh_quads_skipped_planed,     0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_v2_mesh_quads_skipped_support,    0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_v2_mesh_cells_owned,              0, __ATOMIC_RELAXED);
    memset(avfx_v2_cell_owned, 0, sizeof(avfx_v2_cell_owned));
    __atomic_store_n(&avfx_mesh_out_count,                         0, __ATOMIC_RELAXED);

    /* Worker dispatch — one bucket per chunk. */
    AVFX_Jobs_RunRangeEx(avfx_v2_emit_worker, &ctx,
                         ctx.in_use_count, 1);

    /* Drain to refresh queue with deterministic order. */
    int emitted = avfx_mesh_out_count;
    if (emitted > AVFX_MESH_OUT_MAX) emitted = AVFX_MESH_OUT_MAX;
    if (emitted > 1) {
        qsort(avfx_mesh_out, emitted, sizeof(avfx_mesh_out[0]),
              avfx_mesh_patch_key_cmp);
    }
    for (int k = 0; k < emitted; k++) {
        V_AddAvfxSnowPatch(&avfx_mesh_out[k]);
    }
}

/* Phase C3 (2026-05-07) — world-XY coverage atlas builder.
 *
 * Walks every active SNOWCAP bucket and writes each cell's `coverage`
 * byte into the atlas via an **elliptical soft splat** keyed to the
 * cell's world-XY footprint.  Atlas spans the world AABB [mins..maxs]
 * — same AABB as the C2 exposure FBO so the C4 fragment shader uses
 * the same XY UV for both textures.
 *
 * Only floor-ish buckets contribute (`plane_normal.z > 0.5`).
 *
 * Splat shape (per PO 2026-05-07 — "не сетка, неравномерные фигуры
 * как в случае дождя"): per-cell hash-driven ellipse with radius
 * scaling with the coverage byte.  At low coverage individual cells
 * read as small isolated blobs; as coverage rises the blobs grow
 * and overlap into neighbouring cells, eliminating the grid pattern
 * during fill.  At full saturation (cov=255 across many cells) the
 * elliptical splats overlap heavily enough that max-blend produces
 * a smooth uniform plateau.
 *
 * Hash perturbation: per-cell deterministic LCG seeded by
 * (bucket, gx, gy) gives:
 *   - radius x/y aspect ratio in 0.65..1.55 (squashed circles → ovals)
 *   - centre offset in ±25 % of cell pitch (breaks grid alignment so
 *     the eye stops reading 32-wu rows/columns)
 *
 * Falloff curve: smoothstep flat-plateau-with-soft-edge.  Plateau
 * radius scales with coverage so the centre saturates first and the
 * edge feathers in over time.  At cov=255 plateau ≈ 0.71×cell so own
 * cell + diagonal-neighbour splats fully cover corners via max-blend.
 *
 * Caller clears the atlas (memset 0) before each rebuild.
 *
 * Time complexity: each cell stamps O(splat_extent²) atlas pixels.
 * Typical q2dm1: ~3-6 active buckets × <300 active cells × ~25 atlas
 * pixels per splat = ~50 K pixel writes → <0.5 ms on default 256². */
static inline uint32_t avfx_cov_hash(int b, int gx, int gy)
{
    uint32_t h = ((uint32_t)b * 73856093u)
               ^ ((uint32_t)gx * 19349663u)
               ^ ((uint32_t)gy * 83492791u);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}

void AVFX_Field_BuildCoverageAtlas(uint8_t *atlas, int w, int h,
                                   const vec3_t mins, const vec3_t maxs)
{
    if (!atlas || w <= 0 || h <= 0) return;

    float span_x = maxs[0] - mins[0];
    float span_y = maxs[1] - mins[1];
    if (span_x < 1.0f || span_y < 1.0f) return;

    float pix_per_wu_x = (float)w / span_x;
    float pix_per_wu_y = (float)h / span_y;

    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use || f->active_cells <= 0) continue;
        if (f->plane_normal[2] < 0.5f) continue;

        for (int gy = 0; gy < FIELD_GRID; gy++) {
            for (int gx = 0; gx < FIELD_GRID; gx++) {
                const avfx_field_cell_t *c = &f->cells[gy][gx];
                uint8_t cov = c->coverage;
                if (cov == 0) continue;

                /* Per-cell hash → splat shape parameters.  Same hash
                 * across frames so a given cell's blob looks stable —
                 * only its size changes as coverage grows. */
                uint32_t hh = avfx_cov_hash(b, gx, gy);
                float aspect_x = 0.65f + ((hh >>  0) & 0xFF) / 255.0f * 0.90f;  /* 0.65..1.55 */
                float aspect_y = 0.65f + ((hh >>  8) & 0xFF) / 255.0f * 0.90f;
                float jit_u    = (((int)((hh >> 16) & 0xFF)) - 128) / 512.0f;   /* ±0.25 */
                float jit_v    = (((int)((hh >> 24) & 0xFF)) - 128) / 512.0f;   /* ±0.25 */

                /* Cell-centre + jitter in plane-tangent space, then
                 * project to world XY so sloped buckets still get the
                 * right footprint. */
                float u = ((float)gx + 0.5f + jit_u) * FIELD_CELL_SIZE;
                float v = ((float)gy + 0.5f + jit_v) * FIELD_CELL_SIZE;
                float wx = f->origin_xy[0]
                         + f->axis_u[0] * u + f->axis_v[0] * v;
                float wy = f->origin_xy[1]
                         + f->axis_u[1] * u + f->axis_v[1] * v;

                float cx_px = (wx - mins[0]) * pix_per_wu_x;
                float cy_px = (wy - mins[1]) * pix_per_wu_y;

                /* Radius scales with coverage:
                 *   t=0      → r_outer=0.50 cell  (small isolated blob)
                 *   t=0.5    → r_outer=0.95 cell  (just touches own cell edge)
                 *   t=1.0    → r_outer=1.40 cell  (overlaps diagonal neighbours)
                 * Plateau radius (full peak) goes 0..0.71 cell so corner
                 * coverage saturates at full t via overlap. */
                float t = cov / 255.0f;
                float r_outer_wu = FIELD_CELL_SIZE * (0.50f + 0.90f * t);
                float r_inner_wu = FIELD_CELL_SIZE * 0.71f * t;
                if (r_inner_wu > r_outer_wu * 0.90f)
                    r_inner_wu = r_outer_wu * 0.90f;

                float rx_outer_px = r_outer_wu * aspect_x * pix_per_wu_x;
                float ry_outer_px = r_outer_wu * aspect_y * pix_per_wu_y;
                float rx_inner_px = r_inner_wu * aspect_x * pix_per_wu_x;
                float ry_inner_px = r_inner_wu * aspect_y * pix_per_wu_y;
                if (rx_outer_px < 0.5f) rx_outer_px = 0.5f;
                if (ry_outer_px < 0.5f) ry_outer_px = 0.5f;

                int x0 = (int)floorf(cx_px - rx_outer_px);
                int x1 = (int)ceilf (cx_px + rx_outer_px);
                int y0 = (int)floorf(cy_px - ry_outer_px);
                int y1 = (int)ceilf (cy_px + ry_outer_px);
                if (x0 < 0) x0 = 0;
                if (y0 < 0) y0 = 0;
                if (x1 > w) x1 = w;
                if (y1 > h) y1 = h;
                if (x0 >= x1 || y0 >= y1) continue;

                /* Inverse radii so the inner-loop math is multiplies. */
                float inv_rx_outer = 1.0f / rx_outer_px;
                float inv_ry_outer = 1.0f / ry_outer_px;
                /* Plateau test uses normalized-to-outer ratio. */
                float plateau_ratio = (rx_outer_px > 0.5f)
                                    ? rx_inner_px / rx_outer_px : 0.0f;
                if (plateau_ratio > 0.99f) plateau_ratio = 0.99f;

                for (int py = y0; py < y1; py++) {
                    float dy = ((float)py + 0.5f - cy_px) * inv_ry_outer;
                    if (dy < -1.0f || dy > 1.0f) continue;
                    uint8_t *row = atlas + py * w;
                    for (int px = x0; px < x1; px++) {
                        float dx = ((float)px + 0.5f - cx_px) * inv_rx_outer;
                        float d = sqrtf(dx * dx + dy * dy);
                        if (d >= 1.0f) continue;
                        float fall;
                        if (d <= plateau_ratio) {
                            fall = 1.0f;
                        } else {
                            /* smoothstep from plateau edge → 1.0 (zero). */
                            float u01 = (1.0f - d) / (1.0f - plateau_ratio);
                            fall = u01 * u01 * (3.0f - 2.0f * u01);
                        }
                        int v_int = (int)(cov * fall + 0.5f);
                        if (v_int > 255) v_int = 255;
                        if ((uint8_t)v_int > row[px])
                            row[px] = (uint8_t)v_int;
                    }
                }

                /* PO 2026-05-07 v3 — re-add small halo at 1.5 cell.
                 * The 4-cell version cost ~10M writes/frame; this
                 * smaller halo at 1024² costs ~270K writes/frame
                 * (~1ms).  Purpose: give the atlas a smooth fall-off
                 * at the snow patch perimeter so C4 body's
                 * smoothstep(0.35, 0.75, fill) ramp produces a
                 * soft edge instead of a hard polygon-clipped edge.
                 * C7B stamps then layer on top of the soft body
                 * gradient, giving the user the seamless boundary
                 * that polygon-clipped C4 alone can't produce. */
                float halo_r_wu = FIELD_CELL_SIZE * (1.0f + 0.5f * t);
                float halo_rx_px = halo_r_wu * aspect_x * pix_per_wu_x;
                float halo_ry_px = halo_r_wu * aspect_y * pix_per_wu_y;
                if (halo_rx_px < 0.5f) halo_rx_px = 0.5f;
                if (halo_ry_px < 0.5f) halo_ry_px = 0.5f;

                int hx0 = (int)floorf(cx_px - halo_rx_px);
                int hx1 = (int)ceilf (cx_px + halo_rx_px);
                int hy0 = (int)floorf(cy_px - halo_ry_px);
                int hy1 = (int)ceilf (cy_px + halo_ry_px);
                if (hx0 < 0) hx0 = 0;
                if (hy0 < 0) hy0 = 0;
                if (hx1 > w) hx1 = w;
                if (hy1 > h) hy1 = h;
                if (hx0 >= hx1 || hy0 >= hy1) continue;

                float inv_hrx = 1.0f / halo_rx_px;
                float inv_hry = 1.0f / halo_ry_px;
                float halo_peak = (float)cov * 0.50f;
                for (int py = hy0; py < hy1; py++) {
                    float dy = ((float)py + 0.5f - cy_px) * inv_hry;
                    if (dy < -1.0f || dy > 1.0f) continue;
                    uint8_t *row = atlas + py * w;
                    for (int px = hx0; px < hx1; px++) {
                        float dx = ((float)px + 0.5f - cx_px) * inv_hrx;
                        float d = sqrtf(dx * dx + dy * dy);
                        if (d >= 1.0f) continue;
                        /* smoothstep falloff to 0 at the perimeter. */
                        float f = 1.0f - d;
                        f = f * f * (3.0f - 2.0f * f);
                        int v_int = (int)(halo_peak * f + 0.5f);
                        if (v_int > 255) v_int = 255;
                        if ((uint8_t)v_int > row[px])
                            row[px] = (uint8_t)v_int;
                    }
                }
            }
        }
    }
}

/* P1B (Codex 2026-05-10) — dirty-tile builder using LOCAL candidate
 * ranges instead of an all-cells scan.  See README block below the
 * tile-AABB helper for the algorithm.  Caller is expected to have
 * already memset the dirty tiles in `atlas` to prefill_byte before
 * invoking us. */
static inline bool avfx_tile_aabb_dirty_(const uint8_t *tile_dirty,
                                         int tile_w, int tile_h,
                                         int tile_size_px,
                                         int x0, int y0, int x1, int y1)
{
    int tx0 = x0 / tile_size_px;
    int ty0 = y0 / tile_size_px;
    int tx1 = (x1 - 1) / tile_size_px;
    int ty1 = (y1 - 1) / tile_size_px;
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 >= tile_w) tx1 = tile_w - 1;
    if (ty1 >= tile_h) ty1 = tile_h - 1;
    for (int ty = ty0; ty <= ty1; ty++) {
        for (int tx = tx0; tx <= tx1; tx++) {
            if (tile_dirty[ty * tile_w + tx]) return true;
        }
    }
    return false;
}

/* Compute the tile-bbox of the dirty bitmap.  Returns false if no
 * dirty tile exists (caller should not have called us in that case). */
static bool avfx_dirty_tile_bbox_(const uint8_t *tile_dirty,
                                  int tile_w, int tile_h,
                                  int *out_min_tx, int *out_min_ty,
                                  int *out_max_tx, int *out_max_ty)
{
    int min_tx = INT_MAX, min_ty = INT_MAX;
    int max_tx = INT_MIN, max_ty = INT_MIN;
    for (int ty = 0; ty < tile_h; ty++) {
        for (int tx = 0; tx < tile_w; tx++) {
            if (!tile_dirty[ty * tile_w + tx]) continue;
            if (tx < min_tx) min_tx = tx;
            if (ty < min_ty) min_ty = ty;
            if (tx > max_tx) max_tx = tx;
            if (ty > max_ty) max_ty = ty;
        }
    }
    if (min_tx == INT_MAX) return false;
    *out_min_tx = min_tx; *out_min_ty = min_ty;
    *out_max_tx = max_tx; *out_max_ty = max_ty;
    return true;
}

/* P1B candidate-range derivation.  For an in-use SNOWCAP field f and
 * a world XY rectangle (ex_min_*, ex_max_*) already expanded by the
 * worst-case splat radius, compute the cell range (gx_min..gx_max,
 * gy_min..gy_max) that conservatively covers every cell whose splat
 * AABB could touch the rectangle.
 *
 * Method: project the 4 corners of the world rectangle onto the
 * field's tangent basis.  axis_u and axis_v are unit-length 3-vectors
 * (from avfx_field_basis); we use only their X/Y components — this
 * approximation is exact for axis-aligned floor fields (axis.z = 0)
 * and conservative for sloped fields, where it still bounds correctly
 * because every cell that COULD splat into the rectangle has its
 * (u,v) inside the projected rect ± a small slope-induced slop that
 * the per-cell tile-AABB intersect test rejects anyway.
 *
 * Returns false if the projected range is entirely outside [0, FIELD_GRID).
 */
static bool avfx_field_local_range_for_world_aabb_(
    const avfx_field_t *f,
    float ex_min_x, float ex_max_x, float ex_min_y, float ex_max_y,
    int *out_gx_min, int *out_gx_max,
    int *out_gy_min, int *out_gy_max)
{
    const float corners_wx[4] = { ex_min_x, ex_max_x, ex_min_x, ex_max_x };
    const float corners_wy[4] = { ex_min_y, ex_min_y, ex_max_y, ex_max_y };

    float u_min = FLT_MAX, u_max = -FLT_MAX;
    float v_min = FLT_MAX, v_max = -FLT_MAX;
    for (int i = 0; i < 4; i++) {
        float dx = corners_wx[i] - f->origin_xy[0];
        float dy = corners_wy[i] - f->origin_xy[1];
        /* axis_u, axis_v are unit-length; for floor-ish planes we
         * use their X/Y components (z is small).  For sloped planes
         * the result is a conservative overestimate, which the
         * downstream per-cell tile-AABB check filters. */
        float u = dx * f->axis_u[0] + dy * f->axis_u[1];
        float v = dx * f->axis_v[0] + dy * f->axis_v[1];
        if (u < u_min) u_min = u;
        if (u > u_max) u_max = u;
        if (v < v_min) v_min = v;
        if (v > v_max) v_max = v;
    }

    int gx_min = (int)floorf(u_min / FIELD_CELL_SIZE);
    int gx_max = (int)ceilf (u_max / FIELD_CELL_SIZE);
    int gy_min = (int)floorf(v_min / FIELD_CELL_SIZE);
    int gy_max = (int)ceilf (v_max / FIELD_CELL_SIZE);
    if (gx_min < 0) gx_min = 0;
    if (gy_min < 0) gy_min = 0;
    if (gx_max > FIELD_GRID) gx_max = FIELD_GRID;
    if (gy_max > FIELD_GRID) gy_max = FIELD_GRID;
    if (gx_min >= gx_max || gy_min >= gy_max) return false;

    *out_gx_min = gx_min; *out_gx_max = gx_max;
    *out_gy_min = gy_min; *out_gy_max = gy_max;
    return true;
}

/* P1D — fast row-bitmap tile-AABB intersection test.  Replaces the
 * P1C nested tx/ty loop with a single AND of the dirty-tile row
 * masks against a tx-range mask.  Inputs are pixel-coordinate AABBs
 * (caller has already clamped to atlas).  dirty_tile_rows[ty] is a
 * uint32_t mask where bit (tx) is set iff the (tx, ty) tile is dirty. */
static inline bool avfx_tile_aabb_dirty_rows_(
    const uint32_t *dirty_tile_rows, int tile_w, int tile_h,
    int tile_size_px, int x0, int y0, int x1, int y1)
{
    int tx0 = x0 / tile_size_px;
    int ty0 = y0 / tile_size_px;
    int tx1 = (x1 - 1) / tile_size_px;
    int ty1 = (y1 - 1) / tile_size_px;
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 >= tile_w) tx1 = tile_w - 1;
    if (ty1 >= tile_h) ty1 = tile_h - 1;
    if (tx0 > tx1 || ty0 > ty1) return false;

    /* Build tx range mask: bits tx0..tx1 inclusive, 32 bits enough
     * for tile_w up to 32 (we always have that). */
    uint32_t range_mask;
    int span = tx1 - tx0 + 1;
    if (span >= 32) range_mask = 0xFFFFFFFFu;
    else            range_mask = ((1u << span) - 1u) << tx0;

    for (int ty = ty0; ty <= ty1; ty++) {
        if (dirty_tile_rows[ty] & range_mask) return true;
    }
    return false;
}

void AVFX_Field_BuildCoverageAtlasCluster(
    uint8_t *atlas, int w, int h,
    const vec3_t mins, const vec3_t maxs,
    const uint8_t *tile_dirty, int tile_w, int tile_h, int tile_size_px,
    const uint32_t *dirty_tile_rows,
    int cluster_min_tx, int cluster_min_ty,
    int cluster_max_tx, int cluster_max_ty,
    avfx_cluster_build_stats_t *out_stats)
{
    avfx_cluster_build_stats_t s = {0};

    if (!atlas || w <= 0 || h <= 0) goto done;
    if (!tile_dirty || !dirty_tile_rows
     || tile_w <= 0 || tile_h <= 0 || tile_size_px <= 0) goto done;
    if (cluster_min_tx > cluster_max_tx || cluster_min_ty > cluster_max_ty)
        goto done;

    /* Clamp cluster bounds defensively. */
    if (cluster_min_tx < 0) cluster_min_tx = 0;
    if (cluster_min_ty < 0) cluster_min_ty = 0;
    if (cluster_max_tx >= tile_w) cluster_max_tx = tile_w - 1;
    if (cluster_max_ty >= tile_h) cluster_max_ty = tile_h - 1;

    float span_x = maxs[0] - mins[0];
    float span_y = maxs[1] - mins[1];
    if (span_x < 1.0f || span_y < 1.0f) goto done;
    float pix_per_wu_x = (float)w / span_x;
    float pix_per_wu_y = (float)h / span_y;
    float wu_per_pix_x = 1.0f / pix_per_wu_x;
    float wu_per_pix_y = 1.0f / pix_per_wu_y;

    /* Cluster bbox in atlas pixels — also the upload rect bounds.
     * P1D: body/halo splat loops are clipped to this rect since
     * pixels outside cannot be uploaded this frame. */
    int cluster_px_x0 = cluster_min_tx * tile_size_px;
    int cluster_px_y0 = cluster_min_ty * tile_size_px;
    int cluster_px_x1 = (cluster_max_tx + 1) * tile_size_px;
    int cluster_px_y1 = (cluster_max_ty + 1) * tile_size_px;
    if (cluster_px_x1 > w) cluster_px_x1 = w;
    if (cluster_px_y1 > h) cluster_px_y1 = h;
    if (cluster_px_x0 < 0) cluster_px_x0 = 0;
    if (cluster_px_y0 < 0) cluster_px_y0 = 0;

    /* Cluster bbox in world XY. */
    float dirty_wx_min = mins[0] + (float)cluster_px_x0 * wu_per_pix_x;
    float dirty_wx_max = mins[0] + (float)cluster_px_x1 * wu_per_pix_x;
    float dirty_wy_min = mins[1] + (float)cluster_px_y0 * wu_per_pix_y;
    float dirty_wy_max = mins[1] + (float)cluster_px_y1 * wu_per_pix_y;

    /* Expand by worst-case splat radius (matches PromoteDirty's
     * splat_wu = 2.65 * cell-size).  Cells whose centre falls outside
     * (cluster ± splat) cannot splat into any tile in the cluster bbox. */
    const float splat_wu = FIELD_CELL_SIZE * 2.65f;
    float ex_min_x = dirty_wx_min - splat_wu;
    float ex_max_x = dirty_wx_max + splat_wu;
    float ex_min_y = dirty_wy_min - splat_wu;
    float ex_max_y = dirty_wy_max + splat_wu;

    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use || f->active_cells <= 0) continue;
        if (f->plane_normal[2] < 0.5f) continue;

        /* P1B — early reject: field's world AABB doesn't intersect
         * expanded cluster AABB.  Approximated from 4 grid corners. */
        const float N = (float)FIELD_GRID * FIELD_CELL_SIZE;
        float field_corner_x[4] = {
            f->origin_xy[0],
            f->origin_xy[0] + N * f->axis_u[0],
            f->origin_xy[0] + N * f->axis_v[0],
            f->origin_xy[0] + N * (f->axis_u[0] + f->axis_v[0])
        };
        float field_corner_y[4] = {
            f->origin_xy[1],
            f->origin_xy[1] + N * f->axis_u[1],
            f->origin_xy[1] + N * f->axis_v[1],
            f->origin_xy[1] + N * (f->axis_u[1] + f->axis_v[1])
        };
        float fmin_x = field_corner_x[0], fmax_x = field_corner_x[0];
        float fmin_y = field_corner_y[0], fmax_y = field_corner_y[0];
        for (int i = 1; i < 4; i++) {
            if (field_corner_x[i] < fmin_x) fmin_x = field_corner_x[i];
            if (field_corner_x[i] > fmax_x) fmax_x = field_corner_x[i];
            if (field_corner_y[i] < fmin_y) fmin_y = field_corner_y[i];
            if (field_corner_y[i] > fmax_y) fmax_y = field_corner_y[i];
        }
        if (fmax_x < ex_min_x || fmin_x > ex_max_x ||
            fmax_y < ex_min_y || fmin_y > ex_max_y)
            continue;

        /* P1B — derive local cell range from expanded cluster AABB. */
        int gx_min, gx_max, gy_min, gy_max;
        if (!avfx_field_local_range_for_world_aabb_(
                f, ex_min_x, ex_max_x, ex_min_y, ex_max_y,
                &gx_min, &gx_max, &gy_min, &gy_max))
            continue;

        s.candidates += (gx_max - gx_min) * (gy_max - gy_min);

        /* P1D — pre-build gx range mask once per field (same range
         * for every gy row).  Pair of uint64_t masks for word0/word1. */
        uint64_t gx_mask0 = (uint64_t)-1;
        uint64_t gx_mask1 = (uint64_t)-1;
        if (gx_min > 0) {
            if (gx_min < 64) gx_mask0 &= ~((1ULL << gx_min) - 1ULL);
            else { gx_mask0 = 0; gx_mask1 &= ~((1ULL << (gx_min - 64)) - 1ULL); }
        }
        if (gx_max < FIELD_GRID) {
            if (gx_max <= 64) {
                gx_mask0 &= (gx_max < 64) ? ((1ULL << gx_max) - 1ULL) : (uint64_t)-1;
                gx_mask1 = 0;
            } else {
                gx_mask1 &= ((gx_max - 64) < 64)
                    ? ((1ULL << (gx_max - 64)) - 1ULL) : (uint64_t)-1;
            }
        }

        for (int gy = gy_min; gy < gy_max; gy++) {
            uint64_t row0 = f->coverage_active_rows[gy][0] & gx_mask0;
            uint64_t row1 = f->coverage_active_rows[gy][1] & gx_mask1;

            /* Walk word0 active bits. */
            for (uint64_t bits = row0; bits; bits &= bits - 1) {
                int gx = __builtin_ctzll(bits);
                avfx_field_cell_t *c = &f->cells[gy][gx];
                uint8_t cov = c->coverage;
                /* coverage > 0 invariant from the bitset; defensive
                 * guard in case AddHit/CarveSnow ever fall out of sync. */
                if (cov == 0) continue;
                s.active_candidates++;

                /* P1E — cross-cluster STAMPED dedupe removed.  P1D's
                 * cluster-rect clip made the dedupe unsafe: cluster A
                 * would clip cell X's halo to rect A and mark STAMPED;
                 * cluster B would then skip cell X even though rect B
                 * needs X's max-blend contribution clipped to rect B.
                 * Each cluster now restamps cells whose splat reaches
                 * its rect — splat math is idempotent under max-blend,
                 * so the same cell processed twice produces identical
                 * pixel writes per cluster. */

                uint32_t hh = avfx_cov_hash(b, gx, gy);
                float aspect_x = 0.65f + ((hh >>  0) & 0xFF) / 255.0f * 0.90f;
                float aspect_y = 0.65f + ((hh >>  8) & 0xFF) / 255.0f * 0.90f;
                float jit_u    = (((int)((hh >> 16) & 0xFF)) - 128) / 512.0f;
                float jit_v    = (((int)((hh >> 24) & 0xFF)) - 128) / 512.0f;

                float u = ((float)gx + 0.5f + jit_u) * FIELD_CELL_SIZE;
                float v = ((float)gy + 0.5f + jit_v) * FIELD_CELL_SIZE;
                float wx = f->origin_xy[0]
                         + f->axis_u[0] * u + f->axis_v[0] * v;
                float wy = f->origin_xy[1]
                         + f->axis_u[1] * u + f->axis_v[1] * v;

                float cx_px = (wx - mins[0]) * pix_per_wu_x;
                float cy_px = (wy - mins[1]) * pix_per_wu_y;

                float t = cov / 255.0f;
                float r_outer_wu = FIELD_CELL_SIZE * (0.50f + 0.90f * t);
                float r_inner_wu = FIELD_CELL_SIZE * 0.71f * t;
                if (r_inner_wu > r_outer_wu * 0.90f)
                    r_inner_wu = r_outer_wu * 0.90f;
                float rx_outer_px = r_outer_wu * aspect_x * pix_per_wu_x;
                float ry_outer_px = r_outer_wu * aspect_y * pix_per_wu_y;
                float rx_inner_px = r_inner_wu * aspect_x * pix_per_wu_x;
                float ry_inner_px = r_inner_wu * aspect_y * pix_per_wu_y;
                if (rx_outer_px < 0.5f) rx_outer_px = 0.5f;
                if (ry_outer_px < 0.5f) ry_outer_px = 0.5f;

                float halo_r_wu = FIELD_CELL_SIZE * (1.0f + 0.5f * t);
                float halo_rx_px = halo_r_wu * aspect_x * pix_per_wu_x;
                float halo_ry_px = halo_r_wu * aspect_y * pix_per_wu_y;
                if (halo_rx_px < 0.5f) halo_rx_px = 0.5f;
                if (halo_ry_px < 0.5f) halo_ry_px = 0.5f;

                int aabb_x0 = (int)floorf(cx_px - halo_rx_px);
                int aabb_x1 = (int)ceilf (cx_px + halo_rx_px);
                int aabb_y0 = (int)floorf(cy_px - halo_ry_px);
                int aabb_y1 = (int)ceilf (cy_px + halo_ry_px);
                if (aabb_x0 < 0) aabb_x0 = 0;
                if (aabb_y0 < 0) aabb_y0 = 0;
                if (aabb_x1 > w) aabb_x1 = w;
                if (aabb_y1 > h) aabb_y1 = h;
                if (aabb_x0 >= aabb_x1 || aabb_y0 >= aabb_y1) continue;
                s.scanned++;

                /* P1D — row-bitmap intersection. */
                s.tile_intersect_tests++;
                if (!avfx_tile_aabb_dirty_rows_(
                        dirty_tile_rows, tile_w, tile_h, tile_size_px,
                        aabb_x0, aabb_y0, aabb_x1, aabb_y1))
                    continue;
                s.stamped++;

                /* P1E — STAMPED bit no longer set (see comment above). */

                /* P1D — body splat with cluster-rect clipping.  The
                 * pre-clip AABB is what P1C iterated; the post-clip
                 * AABB drops pixels outside the upload rect. */
                int x0 = (int)floorf(cx_px - rx_outer_px);
                int x1 = (int)ceilf (cx_px + rx_outer_px);
                int y0 = (int)floorf(cy_px - ry_outer_px);
                int y1 = (int)ceilf (cy_px + ry_outer_px);
                int pre_clip_body = 0;
                if (x0 < x1 && y0 < y1)
                    pre_clip_body = (x1 - x0) * (y1 - y0);
                if (x0 < cluster_px_x0) x0 = cluster_px_x0;
                if (y0 < cluster_px_y0) y0 = cluster_px_y0;
                if (x1 > cluster_px_x1) x1 = cluster_px_x1;
                if (y1 > cluster_px_y1) y1 = cluster_px_y1;
                if (x0 < 0) x0 = 0;
                if (y0 < 0) y0 = 0;
                if (x1 > w) x1 = w;
                if (y1 > h) y1 = h;
                int post_clip_body = (x0 < x1 && y0 < y1)
                    ? (x1 - x0) * (y1 - y0) : 0;
                s.pixels_clipped += (pre_clip_body - post_clip_body);

                if (x0 < x1 && y0 < y1) {
                    float inv_rx_outer = 1.0f / rx_outer_px;
                    float inv_ry_outer = 1.0f / ry_outer_px;
                    float plateau_ratio = (rx_outer_px > 0.5f)
                                        ? rx_inner_px / rx_outer_px : 0.0f;
                    if (plateau_ratio > 0.99f) plateau_ratio = 0.99f;
                    /* P1E — pre-square the plateau cutoff so the inner
                     * loop can compare d² without a sqrt. */
                    float plateau2 = plateau_ratio * plateau_ratio;
                    float one_minus_plat = 1.0f - plateau_ratio;
                    float inv_one_minus_plat = (one_minus_plat > 1e-6f)
                        ? (1.0f / one_minus_plat) : 0.0f;
                    for (int py = y0; py < y1; py++) {
                        float dy = ((float)py + 0.5f - cy_px) * inv_ry_outer;
                        float dy2 = dy * dy;
                        if (dy2 >= 1.0f) continue;
                        uint8_t *row = atlas + py * w;
                        for (int px = x0; px < x1; px++) {
                            s.body_pixels_tested++;
                            float dx = ((float)px + 0.5f - cx_px) * inv_rx_outer;
                            float d2 = dx * dx + dy2;
                            /* P1E — d² reject before sqrt: corners of
                             * AABB outside the unit ellipse get nothing. */
                            if (d2 >= 1.0f) continue;
                            s.body_pixels_inside++;
                            float fall;
                            if (d2 <= plateau2) {
                                /* Plateau region — no sqrt needed. */
                                fall = 1.0f;
                            } else {
                                /* Ramp region — sqrt only here. */
                                float d = sqrtf(d2);
                                s.sqrt_calls++;
                                float u01 = (1.0f - d) * inv_one_minus_plat;
                                fall = u01 * u01 * (3.0f - 2.0f * u01);
                            }
                            int v_int = (int)(cov * fall + 0.5f);
                            if (v_int > 255) v_int = 255;
                            if ((uint8_t)v_int > row[px]) {
                                row[px] = (uint8_t)v_int;
                                s.body_pixels_written++;
                            }
                        }
                    }
                }

                /* P1D — halo splat with cluster-rect clipping. */
                int hx0 = (int)floorf(cx_px - halo_rx_px);
                int hx1 = (int)ceilf (cx_px + halo_rx_px);
                int hy0 = (int)floorf(cy_px - halo_ry_px);
                int hy1 = (int)ceilf (cy_px + halo_ry_px);
                int pre_clip_halo = 0;
                if (hx0 < hx1 && hy0 < hy1)
                    pre_clip_halo = (hx1 - hx0) * (hy1 - hy0);
                if (hx0 < cluster_px_x0) hx0 = cluster_px_x0;
                if (hy0 < cluster_px_y0) hy0 = cluster_px_y0;
                if (hx1 > cluster_px_x1) hx1 = cluster_px_x1;
                if (hy1 > cluster_px_y1) hy1 = cluster_px_y1;
                if (hx0 < 0) hx0 = 0;
                if (hy0 < 0) hy0 = 0;
                if (hx1 > w) hx1 = w;
                if (hy1 > h) hy1 = h;
                int post_clip_halo = (hx0 < hx1 && hy0 < hy1)
                    ? (hx1 - hx0) * (hy1 - hy0) : 0;
                s.pixels_clipped += (pre_clip_halo - post_clip_halo);

                if (hx0 < hx1 && hy0 < hy1) {
                    float inv_hrx = 1.0f / halo_rx_px;
                    float inv_hry = 1.0f / halo_ry_px;
                    float halo_peak = (float)cov * 0.50f;
                    for (int py = hy0; py < hy1; py++) {
                        float dy = ((float)py + 0.5f - cy_px) * inv_hry;
                        float dy2 = dy * dy;
                        if (dy2 >= 1.0f) continue;
                        uint8_t *row = atlas + py * w;
                        for (int px = hx0; px < hx1; px++) {
                            s.halo_pixels_tested++;
                            float dx = ((float)px + 0.5f - cx_px) * inv_hrx;
                            float d2 = dx * dx + dy2;
                            /* P1E — d² reject before sqrt. */
                            if (d2 >= 1.0f) continue;
                            s.halo_pixels_inside++;
                            float d = sqrtf(d2);
                            s.sqrt_calls++;
                            float fl = 1.0f - d;
                            fl = fl * fl * (3.0f - 2.0f * fl);
                            int v_int = (int)(halo_peak * fl + 0.5f);
                            if (v_int > 255) v_int = 255;
                            if ((uint8_t)v_int > row[px]) {
                                row[px] = (uint8_t)v_int;
                                s.halo_pixels_written++;
                            }
                        }
                    }
                }
            }     /* end word0 active-bits loop */

            /* Walk word1 active bits (gx 64..127). */
            for (uint64_t bits = row1; bits; bits &= bits - 1) {
                int gx = 64 + __builtin_ctzll(bits);
                avfx_field_cell_t *c = &f->cells[gy][gx];
                uint8_t cov = c->coverage;
                if (cov == 0) continue;
                s.active_candidates++;

                /* P1E — STAMPED dedupe removed; see word0 comment. */

                uint32_t hh = avfx_cov_hash(b, gx, gy);
                float aspect_x = 0.65f + ((hh >>  0) & 0xFF) / 255.0f * 0.90f;
                float aspect_y = 0.65f + ((hh >>  8) & 0xFF) / 255.0f * 0.90f;
                float jit_u    = (((int)((hh >> 16) & 0xFF)) - 128) / 512.0f;
                float jit_v    = (((int)((hh >> 24) & 0xFF)) - 128) / 512.0f;

                float u = ((float)gx + 0.5f + jit_u) * FIELD_CELL_SIZE;
                float v = ((float)gy + 0.5f + jit_v) * FIELD_CELL_SIZE;
                float wx = f->origin_xy[0]
                         + f->axis_u[0] * u + f->axis_v[0] * v;
                float wy = f->origin_xy[1]
                         + f->axis_u[1] * u + f->axis_v[1] * v;

                float cx_px = (wx - mins[0]) * pix_per_wu_x;
                float cy_px = (wy - mins[1]) * pix_per_wu_y;

                float t = cov / 255.0f;
                float r_outer_wu = FIELD_CELL_SIZE * (0.50f + 0.90f * t);
                float r_inner_wu = FIELD_CELL_SIZE * 0.71f * t;
                if (r_inner_wu > r_outer_wu * 0.90f)
                    r_inner_wu = r_outer_wu * 0.90f;
                float rx_outer_px = r_outer_wu * aspect_x * pix_per_wu_x;
                float ry_outer_px = r_outer_wu * aspect_y * pix_per_wu_y;
                float rx_inner_px = r_inner_wu * aspect_x * pix_per_wu_x;
                float ry_inner_px = r_inner_wu * aspect_y * pix_per_wu_y;
                if (rx_outer_px < 0.5f) rx_outer_px = 0.5f;
                if (ry_outer_px < 0.5f) ry_outer_px = 0.5f;

                float halo_r_wu = FIELD_CELL_SIZE * (1.0f + 0.5f * t);
                float halo_rx_px = halo_r_wu * aspect_x * pix_per_wu_x;
                float halo_ry_px = halo_r_wu * aspect_y * pix_per_wu_y;
                if (halo_rx_px < 0.5f) halo_rx_px = 0.5f;
                if (halo_ry_px < 0.5f) halo_ry_px = 0.5f;

                int aabb_x0 = (int)floorf(cx_px - halo_rx_px);
                int aabb_x1 = (int)ceilf (cx_px + halo_rx_px);
                int aabb_y0 = (int)floorf(cy_px - halo_ry_px);
                int aabb_y1 = (int)ceilf (cy_px + halo_ry_px);
                if (aabb_x0 < 0) aabb_x0 = 0;
                if (aabb_y0 < 0) aabb_y0 = 0;
                if (aabb_x1 > w) aabb_x1 = w;
                if (aabb_y1 > h) aabb_y1 = h;
                if (aabb_x0 >= aabb_x1 || aabb_y0 >= aabb_y1) continue;
                s.scanned++;

                s.tile_intersect_tests++;
                if (!avfx_tile_aabb_dirty_rows_(
                        dirty_tile_rows, tile_w, tile_h, tile_size_px,
                        aabb_x0, aabb_y0, aabb_x1, aabb_y1))
                    continue;
                s.stamped++;

                /* P1E — STAMPED bit no longer set. */

                int x0 = (int)floorf(cx_px - rx_outer_px);
                int x1 = (int)ceilf (cx_px + rx_outer_px);
                int y0 = (int)floorf(cy_px - ry_outer_px);
                int y1 = (int)ceilf (cy_px + ry_outer_px);
                int pre_clip_body = 0;
                if (x0 < x1 && y0 < y1)
                    pre_clip_body = (x1 - x0) * (y1 - y0);
                if (x0 < cluster_px_x0) x0 = cluster_px_x0;
                if (y0 < cluster_px_y0) y0 = cluster_px_y0;
                if (x1 > cluster_px_x1) x1 = cluster_px_x1;
                if (y1 > cluster_px_y1) y1 = cluster_px_y1;
                if (x0 < 0) x0 = 0;
                if (y0 < 0) y0 = 0;
                if (x1 > w) x1 = w;
                if (y1 > h) y1 = h;
                int post_clip_body = (x0 < x1 && y0 < y1)
                    ? (x1 - x0) * (y1 - y0) : 0;
                s.pixels_clipped += (pre_clip_body - post_clip_body);

                if (x0 < x1 && y0 < y1) {
                    float inv_rx_outer = 1.0f / rx_outer_px;
                    float inv_ry_outer = 1.0f / ry_outer_px;
                    float plateau_ratio = (rx_outer_px > 0.5f)
                                        ? rx_inner_px / rx_outer_px : 0.0f;
                    if (plateau_ratio > 0.99f) plateau_ratio = 0.99f;
                    /* P1E — pre-square plateau cutoff. */
                    float plateau2 = plateau_ratio * plateau_ratio;
                    float one_minus_plat = 1.0f - plateau_ratio;
                    float inv_one_minus_plat = (one_minus_plat > 1e-6f)
                        ? (1.0f / one_minus_plat) : 0.0f;
                    for (int py = y0; py < y1; py++) {
                        float dy = ((float)py + 0.5f - cy_px) * inv_ry_outer;
                        float dy2 = dy * dy;
                        if (dy2 >= 1.0f) continue;
                        uint8_t *row = atlas + py * w;
                        for (int px = x0; px < x1; px++) {
                            s.body_pixels_tested++;
                            float dx = ((float)px + 0.5f - cx_px) * inv_rx_outer;
                            float d2 = dx * dx + dy2;
                            if (d2 >= 1.0f) continue;
                            s.body_pixels_inside++;
                            float fall;
                            if (d2 <= plateau2) {
                                fall = 1.0f;
                            } else {
                                float d = sqrtf(d2);
                                s.sqrt_calls++;
                                float u01 = (1.0f - d) * inv_one_minus_plat;
                                fall = u01 * u01 * (3.0f - 2.0f * u01);
                            }
                            int v_int = (int)(cov * fall + 0.5f);
                            if (v_int > 255) v_int = 255;
                            if ((uint8_t)v_int > row[px]) {
                                row[px] = (uint8_t)v_int;
                                s.body_pixels_written++;
                            }
                        }
                    }
                }

                int hx0 = (int)floorf(cx_px - halo_rx_px);
                int hx1 = (int)ceilf (cx_px + halo_rx_px);
                int hy0 = (int)floorf(cy_px - halo_ry_px);
                int hy1 = (int)ceilf (cy_px + halo_ry_px);
                int pre_clip_halo = 0;
                if (hx0 < hx1 && hy0 < hy1)
                    pre_clip_halo = (hx1 - hx0) * (hy1 - hy0);
                if (hx0 < cluster_px_x0) hx0 = cluster_px_x0;
                if (hy0 < cluster_px_y0) hy0 = cluster_px_y0;
                if (hx1 > cluster_px_x1) hx1 = cluster_px_x1;
                if (hy1 > cluster_px_y1) hy1 = cluster_px_y1;
                if (hx0 < 0) hx0 = 0;
                if (hy0 < 0) hy0 = 0;
                if (hx1 > w) hx1 = w;
                if (hy1 > h) hy1 = h;
                int post_clip_halo = (hx0 < hx1 && hy0 < hy1)
                    ? (hx1 - hx0) * (hy1 - hy0) : 0;
                s.pixels_clipped += (pre_clip_halo - post_clip_halo);

                if (hx0 < hx1 && hy0 < hy1) {
                    float inv_hrx = 1.0f / halo_rx_px;
                    float inv_hry = 1.0f / halo_ry_px;
                    float halo_peak = (float)cov * 0.50f;
                    for (int py = hy0; py < hy1; py++) {
                        float dy = ((float)py + 0.5f - cy_px) * inv_hry;
                        float dy2 = dy * dy;
                        if (dy2 >= 1.0f) continue;
                        uint8_t *row = atlas + py * w;
                        for (int px = hx0; px < hx1; px++) {
                            s.halo_pixels_tested++;
                            float dx = ((float)px + 0.5f - cx_px) * inv_hrx;
                            float d2 = dx * dx + dy2;
                            if (d2 >= 1.0f) continue;
                            s.halo_pixels_inside++;
                            float d = sqrtf(d2);
                            s.sqrt_calls++;
                            float fl = 1.0f - d;
                            fl = fl * fl * (3.0f - 2.0f * fl);
                            int v_int = (int)(halo_peak * fl + 0.5f);
                            if (v_int > 255) v_int = 255;
                            if ((uint8_t)v_int > row[px]) {
                                row[px] = (uint8_t)v_int;
                                s.halo_pixels_written++;
                            }
                        }
                    }
                }
            }     /* end word1 active-bits loop */
        }     /* end gy loop */
    }     /* end field loop */

done:
    if (out_stats) *out_stats = s;
}

/* P4B (Codex 2026-05-10) — direct additive stamp.  Walks each in-use
 * SNOWCAP field's dirty-cell list and stamps body+halo of each cell
 * directly into the existing CPU atlas using max-blend.  No tile
 * clear, no candidate-range scan, no per-cell tile-AABB-intersect
 * filter — the dirty list IS the work list, and every entry was
 * already known to be a real coverage change at AddHit time.
 *
 * For purely additive batches (no destructive flag set) this is
 * exactly correct: the cell's coverage byte ONLY increased, so the
 * new splat at every pixel position is ≥ the old splat (smaller
 * radius / lower cov produced lower values).  Max-blend preserves
 * the higher value and preserves any contribution from neighbour
 * cells that haven't changed.
 *
 * Splat math is identical to AVFX_Field_BuildCoverageAtlas /
 * BuildCoverageAtlasCluster — same hash-driven aspect/jitter, same
 * body/halo radii, same plateau ramp, same P1E d²-reject and plateau
 * sqrt-skip.  No cluster-rect clip (the cell's full splat is the
 * "rect" — we trust the caller is doing additive, no upload-rect
 * clipping needed for correctness). */
bool AVFX_Field_CoverageDirectAdditiveStamp(
    uint8_t *atlas, int w, int h,
    const vec3_t mins, const vec3_t maxs,
    int *out_cells_stamped,
    int *out_pixels_tested, int *out_pixels_inside,
    int *out_pixels_written, int *out_sqrt_calls,
    int *out_upload_x0, int *out_upload_y0,
    int *out_upload_x1, int *out_upload_y1)
{
    if (out_cells_stamped) *out_cells_stamped = 0;
    if (out_pixels_tested) *out_pixels_tested = 0;
    if (out_pixels_inside) *out_pixels_inside = 0;
    if (out_pixels_written) *out_pixels_written = 0;
    if (out_sqrt_calls) *out_sqrt_calls = 0;
    if (out_upload_x0) *out_upload_x0 = 0;
    if (out_upload_y0) *out_upload_y0 = 0;
    if (out_upload_x1) *out_upload_x1 = 0;
    if (out_upload_y1) *out_upload_y1 = 0;

    if (!atlas || w <= 0 || h <= 0) return false;

    float span_x = maxs[0] - mins[0];
    float span_y = maxs[1] - mins[1];
    if (span_x < 1.0f || span_y < 1.0f) return false;
    float pix_per_wu_x = (float)w / span_x;
    float pix_per_wu_y = (float)h / span_y;

    int cells_stamped = 0;
    int pixels_tested = 0;
    int pixels_inside = 0;
    int pixels_written = 0;
    int sqrt_calls = 0;
    int up_x0 = INT_MAX, up_y0 = INT_MAX;
    int up_x1 = INT_MIN, up_y1 = INT_MIN;

    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use) continue;
        if (f->plane_normal[2] < 0.5f) continue;
        if (f->coverage_dirty_overflow) {
            /* Caller pre-checks via HasOverflow; defensive fallback. */
            return false;
        }

        int n = f->coverage_dirty_count;
        for (int i = 0; i < n; i++) {
            uint16_t code = f->coverage_dirty_cells[i];
            int gx = code & 0x7F;
            int gy = (code >> 7) & 0x7F;
            avfx_field_cell_t *c = &f->cells[gy][gx];
            uint8_t cov = c->coverage;
            /* Post-carve cells with cov=0 carry destructive semantics
             * and shouldn't reach this path (caller checks the flag).
             * Defensive: skip them (no splat to stamp). */
            if (cov == 0) continue;

            cells_stamped++;

            /* Splat math — same as AVFX_Field_BuildCoverageAtlas. */
            uint32_t hh = avfx_cov_hash(b, gx, gy);
            float aspect_x = 0.65f + ((hh >>  0) & 0xFF) / 255.0f * 0.90f;
            float aspect_y = 0.65f + ((hh >>  8) & 0xFF) / 255.0f * 0.90f;
            float jit_u    = (((int)((hh >> 16) & 0xFF)) - 128) / 512.0f;
            float jit_v    = (((int)((hh >> 24) & 0xFF)) - 128) / 512.0f;

            float u = ((float)gx + 0.5f + jit_u) * FIELD_CELL_SIZE;
            float v = ((float)gy + 0.5f + jit_v) * FIELD_CELL_SIZE;
            float wx = f->origin_xy[0] + f->axis_u[0] * u + f->axis_v[0] * v;
            float wy = f->origin_xy[1] + f->axis_u[1] * u + f->axis_v[1] * v;
            float cx_px = (wx - mins[0]) * pix_per_wu_x;
            float cy_px = (wy - mins[1]) * pix_per_wu_y;

            float t = cov / 255.0f;
            float r_outer_wu = FIELD_CELL_SIZE * (0.50f + 0.90f * t);
            float r_inner_wu = FIELD_CELL_SIZE * 0.71f * t;
            if (r_inner_wu > r_outer_wu * 0.90f)
                r_inner_wu = r_outer_wu * 0.90f;

            float rx_outer_px = r_outer_wu * aspect_x * pix_per_wu_x;
            float ry_outer_px = r_outer_wu * aspect_y * pix_per_wu_y;
            float rx_inner_px = r_inner_wu * aspect_x * pix_per_wu_x;
            float ry_inner_px = r_inner_wu * aspect_y * pix_per_wu_y;
            if (rx_outer_px < 0.5f) rx_outer_px = 0.5f;
            if (ry_outer_px < 0.5f) ry_outer_px = 0.5f;

            float halo_r_wu = FIELD_CELL_SIZE * (1.0f + 0.5f * t);
            float halo_rx_px = halo_r_wu * aspect_x * pix_per_wu_x;
            float halo_ry_px = halo_r_wu * aspect_y * pix_per_wu_y;
            if (halo_rx_px < 0.5f) halo_rx_px = 0.5f;
            if (halo_ry_px < 0.5f) halo_ry_px = 0.5f;

            /* Body splat (P1E d²-reject + plateau sqrt-skip). */
            int bx0 = (int)floorf(cx_px - rx_outer_px);
            int bx1 = (int)ceilf (cx_px + rx_outer_px);
            int by0 = (int)floorf(cy_px - ry_outer_px);
            int by1 = (int)ceilf (cy_px + ry_outer_px);
            if (bx0 < 0) bx0 = 0;
            if (by0 < 0) by0 = 0;
            if (bx1 > w) bx1 = w;
            if (by1 > h) by1 = h;
            if (bx0 < bx1 && by0 < by1) {
                float inv_rx_outer = 1.0f / rx_outer_px;
                float inv_ry_outer = 1.0f / ry_outer_px;
                float plateau_ratio = (rx_outer_px > 0.5f)
                    ? rx_inner_px / rx_outer_px : 0.0f;
                if (plateau_ratio > 0.99f) plateau_ratio = 0.99f;
                float plateau2 = plateau_ratio * plateau_ratio;
                float one_minus_plat = 1.0f - plateau_ratio;
                float inv_one_minus_plat = (one_minus_plat > 1e-6f)
                    ? (1.0f / one_minus_plat) : 0.0f;
                for (int py = by0; py < by1; py++) {
                    float dy = ((float)py + 0.5f - cy_px) * inv_ry_outer;
                    float dy2 = dy * dy;
                    if (dy2 >= 1.0f) continue;
                    uint8_t *row = atlas + py * w;
                    for (int px = bx0; px < bx1; px++) {
                        pixels_tested++;
                        float dx = ((float)px + 0.5f - cx_px) * inv_rx_outer;
                        float d2 = dx * dx + dy2;
                        if (d2 >= 1.0f) continue;
                        pixels_inside++;
                        float fall;
                        if (d2 <= plateau2) {
                            fall = 1.0f;
                        } else {
                            float d = sqrtf(d2);
                            sqrt_calls++;
                            float u01 = (1.0f - d) * inv_one_minus_plat;
                            fall = u01 * u01 * (3.0f - 2.0f * u01);
                        }
                        int v_int = (int)(cov * fall + 0.5f);
                        if (v_int > 255) v_int = 255;
                        if ((uint8_t)v_int > row[px]) {
                            row[px] = (uint8_t)v_int;
                            pixels_written++;
                        }
                    }
                }
            }

            /* Halo splat (P1E d²-reject; halo has no plateau). */
            int hx0 = (int)floorf(cx_px - halo_rx_px);
            int hx1 = (int)ceilf (cx_px + halo_rx_px);
            int hy0 = (int)floorf(cy_px - halo_ry_px);
            int hy1 = (int)ceilf (cy_px + halo_ry_px);
            if (hx0 < 0) hx0 = 0;
            if (hy0 < 0) hy0 = 0;
            if (hx1 > w) hx1 = w;
            if (hy1 > h) hy1 = h;
            if (hx0 < hx1 && hy0 < hy1) {
                /* Track upload bbox = halo AABB (always >= body). */
                if (hx0 < up_x0) up_x0 = hx0;
                if (hy0 < up_y0) up_y0 = hy0;
                if (hx1 > up_x1) up_x1 = hx1;
                if (hy1 > up_y1) up_y1 = hy1;

                float inv_hrx = 1.0f / halo_rx_px;
                float inv_hry = 1.0f / halo_ry_px;
                float halo_peak = (float)cov * 0.50f;
                for (int py = hy0; py < hy1; py++) {
                    float dy = ((float)py + 0.5f - cy_px) * inv_hry;
                    float dy2 = dy * dy;
                    if (dy2 >= 1.0f) continue;
                    uint8_t *row = atlas + py * w;
                    for (int px = hx0; px < hx1; px++) {
                        pixels_tested++;
                        float dx = ((float)px + 0.5f - cx_px) * inv_hrx;
                        float d2 = dx * dx + dy2;
                        if (d2 >= 1.0f) continue;
                        pixels_inside++;
                        float d = sqrtf(d2);
                        sqrt_calls++;
                        float fl = 1.0f - d;
                        fl = fl * fl * (3.0f - 2.0f * fl);
                        int v_int = (int)(halo_peak * fl + 0.5f);
                        if (v_int > 255) v_int = 255;
                        if ((uint8_t)v_int > row[px]) {
                            row[px] = (uint8_t)v_int;
                            pixels_written++;
                        }
                    }
                }
            }
        }

        /* Clear field's dirty list (resets INLIST bits + count). */
        avfx_field_promote_dirty_(f);
    }

    if (out_cells_stamped)  *out_cells_stamped  = cells_stamped;
    if (out_pixels_tested)  *out_pixels_tested  = pixels_tested;
    if (out_pixels_inside)  *out_pixels_inside  = pixels_inside;
    if (out_pixels_written) *out_pixels_written = pixels_written;
    if (out_sqrt_calls)     *out_sqrt_calls     = sqrt_calls;

    if (up_x0 == INT_MAX) {
        /* Nothing stamped — return empty rect. */
        if (out_upload_x0) *out_upload_x0 = 0;
        if (out_upload_y0) *out_upload_y0 = 0;
        if (out_upload_x1) *out_upload_x1 = 0;
        if (out_upload_y1) *out_upload_y1 = 0;
    } else {
        if (out_upload_x0) *out_upload_x0 = up_x0;
        if (out_upload_y0) *out_upload_y0 = up_y0;
        if (out_upload_x1) *out_upload_x1 = up_x1;
        if (out_upload_y1) *out_upload_y1 = up_y1;
    }
    return true;
}

/* P1B/P1C telemetry accessors (read by avfx.c's snapshot output). */
uint64_t AVFX_Field_CoverageDirtyCellMarks(void)   { return g_avfx_coverage_dirty_cell_marks; }
uint64_t AVFX_Field_CoverageDirtyOverflows(void)   { return g_avfx_coverage_dirty_overflows; }
int      AVFX_Field_CoverageFullReasonLast(void)   { return g_avfx_coverage_full_reason_last; }
void     AVFX_Field_CoverageSetFullReason(int reason) { g_avfx_coverage_full_reason_last = reason; }
void     AVFX_Field_CoverageResetTelemetry(void)
{
    g_avfx_coverage_dirty_cell_marks = 0;
    g_avfx_coverage_dirty_overflows  = 0;
}

/* P4B — destructive flag accessors. */
bool AVFX_Field_CoverageHasDestructive(void)   { return g_avfx_coverage_destructive_dirty; }
void AVFX_Field_CoverageClearDestructive(void) { g_avfx_coverage_destructive_dirty = false; }

/* P4B — overflow peek: any in-use SNOWCAP field with overflow latched? */
bool AVFX_Field_CoverageHasOverflow(void)
{
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        if (pool[b].in_use && pool[b].coverage_dirty_overflow)
            return true;
    }
    return false;
}

/* P4B — dirty cell count peek (sum across in-use SNOWCAP fields). */
int AVFX_Field_CoverageCountDirtyCells(void)
{
    int total = 0;
    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE; b++) {
        if (pool[b].in_use) total += pool[b].coverage_dirty_count;
    }
    return total;
}

/* Phase C7 diagnostic counters — read by `cl_avfx_info`. */
int volatile avfx_field_fringe_emitted_tier1;
int volatile avfx_field_fringe_emitted_tier2;
int volatile avfx_field_fringe_skipped_cap;

/* Phase C7 (2026-05-07) — receiver-aware fluffy fringe overlay
 * emission.  Walks every SNOWCAP cell with non-trivial coverage and
 * emits a soft FAN8 overlay only when the cell is at the snow ↔ bare
 * BOUNDARY (Codex formula `near * not_body`):
 *
 *   near     = smoothstep(0.03, 0.25, neighbour_fill_avg)
 *   not_body = 1 - smoothstep(0.45, 0.80, center_fill)
 *   alpha    = near * not_body * fringe_alpha_max
 *
 * Cells deep inside the snow body (center_fill ≈ 1.0) get not_body ≈ 0
 * and emit nothing — so the C4 body underneath stays unobscured.
 * Cells at the edge (center_fill ~ 0.4 + neighbour_fill > 0) get the
 * full fringe alpha contribution.  Cells far from any snow get
 * neighbour_fill ≈ 0 and emit nothing.  Self-regulating.
 *
 * Per-cell hash drives the splat shape (elliptical aspect + per-fan-
 * direction perturbation) and the overlay seed so adjacent cells
 * have different irregular shapes — gives the organic Шапки feel
 * without the polygon-aligned look of the C4 material body. */
void AVFX_Field_EmitFringeOverlays(float fringe_alpha_max,
                                   float fringe_size_wu)
{
    /* Reset diagnostics so cl_avfx_info shows the *this-frame* count. */
    __atomic_store_n(&avfx_field_fringe_emitted_tier1, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_fringe_emitted_tier2, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&avfx_field_fringe_skipped_cap,   0, __ATOMIC_RELAXED);

    if (fringe_alpha_max <= 0.001f) return;
    if (fringe_size_wu  <= 1.0f)    return;

    color_t base_color;
    base_color.u32 = 0;
    base_color.u8[0] = 240;
    base_color.u8[1] = 245;
    base_color.u8[2] = 255;
    base_color.u8[3] = 255;

    int max_emit = 1024;     /* hard cap to avoid blowing the overlay queue */
    int emitted  = 0;

    /* PO 2026-05-07 condump 1.txt — earlier version capped at 1024
     * overlays + did 8 traces per boundary cell across the whole
     * map, dropping FPS to 10-20 even when GPU was idle.  Add LOD
     * cull so we only emit fringe for cells within camera radius;
     * far cells are not visible enough to justify the trace cost. */
    cvar_t *lod_on_cv = Cvar_FindVar("cl_avfx_render_lod");
    cvar_t *lod_wu_cv = Cvar_FindVar("cl_avfx_render_lod_wu");
    bool   lod_on    = lod_on_cv && lod_on_cv->integer;
    float  lod_far   = lod_on && lod_wu_cv ? lod_wu_cv->value : 0.0f;
    float  lod_far2  = (lod_far > 0.0f) ? lod_far * lod_far : 0.0f;
    vec3_t cam_pos;
    VectorCopy(cl.refdef.vieworg, cam_pos);

    avfx_field_t *pool = g_fields[AVFX_FIELD_SNOWCAP];
    for (int b = 0; b < FIELDS_PER_TYPE && emitted < max_emit; b++) {
        avfx_field_t *f = &pool[b];
        if (!f->in_use || f->active_cells <= 0) continue;
        /* Floor-ish only — fringe doesn't render on walls (the failed
         * drip-receiver expansion proved that's a dead end for now). */
        if (f->plane_normal[2] < 0.55f) continue;

        for (int gy = 0; gy < FIELD_GRID && emitted < max_emit; gy++) {
            for (int gx = 0; gx < FIELD_GRID && emitted < max_emit; gx++) {
                const avfx_field_cell_t *c = &f->cells[gy][gx];
                /* Skip dead cells.  Also skip near-zero coverage —
                 * fringe needs at least *some* snow at the centre to
                 * anchor the overlay. */
                if (c->coverage < 4) continue;

                float center_fill = (float)c->coverage / 255.0f;

                /* Neighbour fill — average of the 8 adjacent cells. */
                float neighbour_sum = 0.0f;
                int   neighbour_n   = 0;
                for (int dy = -1; dy <= 1; dy++) {
                    int ny = gy + dy;
                    if (ny < 0 || ny >= FIELD_GRID) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        if (dx == 0 && dy == 0) continue;
                        int nx = gx + dx;
                        if (nx < 0 || nx >= FIELD_GRID) continue;
                        neighbour_sum += (float)f->cells[ny][nx].coverage;
                        neighbour_n++;
                    }
                }
                float neighbour_fill = (neighbour_n > 0)
                                     ? neighbour_sum / (255.0f * (float)neighbour_n)
                                     : 0.0f;

                /* Codex fringe formula evaluated AT the source cell
                 * for Tier-1 emit.  Tier-2 spill is gated and
                 * coloured via a SEPARATE formula evaluated at the
                 * target neighbour cell (see below) so deep-body
                 * cells with bare neighbours still produce spill. */
                float near_t = 0.0f;
                if (neighbour_fill > 0.03f) {
                    float s = (neighbour_fill - 0.03f) / 0.22f;
                    if (s > 1.0f) s = 1.0f;
                    near_t = s * s * (3.0f - 2.0f * s);
                }
                float not_body = 1.0f;
                if (center_fill > 0.45f) {
                    float s = (center_fill - 0.45f) / 0.35f;
                    if (s > 1.0f) s = 1.0f;
                    not_body = 1.0f - s * s * (3.0f - 2.0f * s);
                }
                float intensity = near_t * not_body;
                /* Skip cell entirely only if BOTH Tier-1 alpha is
                 * negligible AND there's no snow at all (so Tier-2
                 * has nothing to spill from). */
                bool tier1_emit = (intensity >= 0.05f);
                bool tier2_eligible = (center_fill > 0.10f);
                if (!tier1_emit && !tier2_eligible) continue;

                /* Per-cell hash drives splat shape + sub-cell jitter. */
                uint32_t h = avfx_cov_hash(b, gx, gy);
                float jit_u = ((int)((h >> 16) & 0xFF) - 128) / 256.0f;
                float jit_v = ((int)((h >> 24) & 0xFF) - 128) / 256.0f;
                float aspect_x = 0.70f + ((h >>  0) & 0xFF) / 255.0f * 0.60f;
                float aspect_y = 0.70f + ((h >>  8) & 0xFF) / 255.0f * 0.60f;

                /* Cell world position with sub-cell jitter (Codex Q5
                 * — break the cell-grid topology). */
                float u = ((float)gx + 0.5f + jit_u) * FIELD_CELL_SIZE;
                float v = ((float)gy + 0.5f + jit_v) * FIELD_CELL_SIZE;
                vec3_t pos;
                pos[0] = f->origin_xy[0]
                       + f->axis_u[0] * u + f->axis_v[0] * v;
                pos[1] = f->origin_xy[1]
                       + f->axis_u[1] * u + f->axis_v[1] * v;
                pos[2] = c->plane_d + 0.6f;     /* small normal lift */

                /* LOD cull: skip cells too far from camera.  Saves
                 * the 8-trace Tier-2 cost which dominates frame time
                 * at heavy snow density. */
                if (lod_far2 > 0.0f) {
                    float dxc = pos[0] - cam_pos[0];
                    float dyc = pos[1] - cam_pos[1];
                    float dzc = pos[2] - cam_pos[2];
                    if (dxc * dxc + dyc * dyc + dzc * dzc > lod_far2)
                        continue;
                }

                /* Tier-1 emit only when the source-cell formula gives
                 * a non-trivial intensity (mid-fill cells with snowy
                 * neighbours).  Saturated body cells skip Tier-1
                 * (handled by C4 body) but still flow into Tier-2
                 * spill below if they have bare neighbours. */
                if (tier1_emit) {
                    r_avfx_overlay_t ov;
                    memset(&ov, 0, sizeof(ov));
                    VectorCopy(pos, ov.origin);
                    VectorCopy(f->plane_normal, ov.normal);
                    VectorCopy(f->axis_u, ov.axis_u);
                    VectorCopy(f->axis_v, ov.axis_v);

                    float r_long  = fringe_size_wu * aspect_x;
                    float r_short = fringe_size_wu * aspect_y;
                    ov.extent_u_pos = r_long;
                    ov.extent_u_neg = r_long;
                    ov.extent_v_pos = r_short;
                    ov.extent_v_neg = r_short;

                    for (int fi = 0; fi < R_AVFX_FAN_N; fi++) {
                        float du = r_avfx_overlay_fan_dirs[fi][0];
                        float dv = r_avfx_overlay_fan_dirs[fi][1];
                        float r_ellipse = sqrtf(du * r_long * du * r_long
                                              + dv * r_short * dv * r_short);
                        uint32_t hh = h ^ ((uint32_t)fi * 2654435761u);
                        float jit = 0.78f + (hh & 0x3F) / 63.0f * 0.40f;
                        ov.fan_extents[fi] = r_ellipse * jit;
                    }

                    ov.rgba = base_color;
                    float a = intensity * fringe_alpha_max;
                    if (a < 0.0f) a = 0.0f;
                    if (a > 1.0f) a = 1.0f;
                    ov.rgba.u8[3] = (uint8_t)(a * 255.0f + 0.5f);

                    ov.kind  = 1;
                    /* C7B: FAN8 (0x01) | SNOW_MATERIAL_STAMP (0x08) so
                     * the new R_AvfxRenderSnowMaterialStamps pass picks
                     * this up and the legacy particle-overlay path
                     * skips it. */
                    ov.flags = 0x01 | 0x08;
                    ov.seed  = h;

                    V_AddAvfxOverlay(&ov);
                    emitted++;
                    __atomic_add_fetch(&avfx_field_fringe_emitted_tier1, 1,
                                       __ATOMIC_RELAXED);
                }

                /* Tier 2 spill (Codex §8) — for a SUBSET of neighbours
                 * (3 hashed directions).  Source can be a saturated
                 * body cell (Tier-1 skipped); we still spill outward
                 * to bare neighbours, evaluating the fringe formula
                 * AT the target.  Z search range -48 wu lets spill
                 * find adjacent step or floor a bit below. */
                if (tier2_eligible && cl.bsp) {
                    static const int neighbour_off[8][2] = {
                        { 1, 0}, {-1, 0}, { 0, 1}, { 0,-1},
                        { 1, 1}, { 1,-1}, {-1, 1}, {-1,-1},
                    };
                    /* Pick 3 directions out of 8 deterministically
                     * via the cell hash so different cells favour
                     * different spill directions, accumulating to a
                     * full coverage pattern over multiple cells but
                     * paying only 3 traces each. */
                    int dir_seq[3];
                    dir_seq[0] = (int)((h >>  0) & 7);
                    dir_seq[1] = (int)((h >>  3) & 7);
                    dir_seq[2] = (int)((h >>  6) & 7);
                    /* Disambiguate duplicates so we get 3 distinct
                     * directions (cheap & dirty). */
                    if (dir_seq[1] == dir_seq[0]) dir_seq[1] = (dir_seq[1] + 3) & 7;
                    if (dir_seq[2] == dir_seq[0] || dir_seq[2] == dir_seq[1])
                        dir_seq[2] = (dir_seq[2] + 5) & 7;

                    for (int sd = 0; sd < 3; sd++) {
                        int ni = dir_seq[sd];
                        if (emitted >= max_emit) {
                            __atomic_add_fetch(
                                &avfx_field_fringe_skipped_cap, 1,
                                __ATOMIC_RELAXED);
                            break;
                        }
                        int dxn = neighbour_off[ni][0];
                        int dyn = neighbour_off[ni][1];
                        int nx2 = gx + dxn;
                        int ny2 = gy + dyn;
                        float n_fill = 0.0f;
                        if (nx2 >= 0 && nx2 < FIELD_GRID
                         && ny2 >= 0 && ny2 < FIELD_GRID) {
                            n_fill = (float)f->cells[ny2][nx2].coverage
                                   / 255.0f;
                        }
                        /* Spill ONLY toward bare neighbours. */
                        if (n_fill > center_fill * 0.45f) continue;

                        /* Spill world XY = current cell + 0.5 cell
                         * offset so the stamp CENTRE lands right at
                         * the seam between snow body and bare cell.
                         * Stamp's outer radius (~56 wu) then extends
                         * into both the body and the bare side,
                         * giving the soft halo across the boundary
                         * (not 1.5 cell deep into the bare side
                         * where the stamp's centre alpha was wasted
                         * far from the seam). */
                        float spill_u = ((float)gx + 0.5f
                                       + (float)dxn * 0.5f)
                                      * FIELD_CELL_SIZE;
                        float spill_v = ((float)gy + 0.5f
                                       + (float)dyn * 0.5f)
                                      * FIELD_CELL_SIZE;
                        vec3_t spill_xy;
                        spill_xy[0] = f->origin_xy[0]
                                    + f->axis_u[0] * spill_u
                                    + f->axis_v[0] * spill_v;
                        spill_xy[1] = f->origin_xy[1]
                                    + f->axis_u[1] * spill_u
                                    + f->axis_v[1] * spill_v;
                        spill_xy[2] = c->plane_d;

                        /* Trace down from above the source plane to
                         * find the receiver surface at this XY.  Z
                         * range -48 wu lets the fringe land on a
                         * lower indoor step or floor that the snow
                         * source plane doesn't share. */
                        vec3_t ts, te;
                        VectorCopy(spill_xy, ts);
                        ts[2] += 16.0f;
                        VectorCopy(spill_xy, te);
                        te[2] -= 48.0f;
                        trace_t tr;
                        CM_BoxTrace(&tr, ts, te,
                                    vec3_origin, vec3_origin,
                                    cl.bsp->nodes, MASK_SOLID,
                                    cl.csr.extended);
                        if (tr.startsolid) continue;
                        if (tr.fraction >= 1.0f) continue;
                        if (tr.plane.normal[2] < 0.55f) continue;
                        /* Skip liquids — Tier 0 hard deny. */
                        if (tr.contents & (CONTENTS_LAVA | CONTENTS_SLIME
                                         | CONTENTS_WATER))
                            continue;
                        if (tr.surface) {
                            uint32_t sf = (uint32_t)tr.surface->flags;
                            if (sf & (SURF_SKY | SURF_NODRAW
                                    | SURF_WARP | SURF_TRANS_MASK))
                                continue;
                        }

                        /* Build Tier-2 overlay aligned to traced plane. */
                        uint32_t hh = h ^ ((uint32_t)ni * 0x9E3779B9u);
                        float spill_aspect_x = 0.70f
                                             + (hh & 0xFF) / 255.0f * 0.55f;
                        float spill_aspect_y = 0.70f
                                             + ((hh >> 8) & 0xFF) / 255.0f * 0.55f;

                        r_avfx_overlay_t ov2;
                        memset(&ov2, 0, sizeof(ov2));
                        VectorCopy(tr.endpos, ov2.origin);
                        VectorMA(ov2.origin, 0.6f, tr.plane.normal,
                                 ov2.origin);
                        VectorCopy(tr.plane.normal, ov2.normal);
                        avfx_field_basis(tr.plane.normal,
                                         ov2.axis_u, ov2.axis_v);

                        float r_long2  = fringe_size_wu * spill_aspect_x
                                       * 0.85f;
                        float r_short2 = fringe_size_wu * spill_aspect_y
                                       * 0.85f;
                        ov2.extent_u_pos = r_long2;
                        ov2.extent_u_neg = r_long2;
                        ov2.extent_v_pos = r_short2;
                        ov2.extent_v_neg = r_short2;

                        for (int fi = 0; fi < R_AVFX_FAN_N; fi++) {
                            float du = r_avfx_overlay_fan_dirs[fi][0];
                            float dv = r_avfx_overlay_fan_dirs[fi][1];
                            float r_e = sqrtf(du * r_long2 * du * r_long2
                                            + dv * r_short2 * dv * r_short2);
                            uint32_t fhh = hh ^ ((uint32_t)fi
                                              * 2654435761u);
                            float jit2 = 0.78f
                                       + (fhh & 0x3F) / 63.0f * 0.40f;
                            ov2.fan_extents[fi] = r_e * jit2;
                        }

                        ov2.rgba = base_color;
                        /* Codex §9 — fringe formula evaluated at the
                         * TARGET cell (the bare neighbour), not the
                         * SOURCE.  Earlier Tier-2 used `intensity`
                         * from the source, which collapsed to 0 when
                         * the source was a saturated body cell — so
                         * fringe never spilled out from the dense
                         * interior of the snow.  Now:
                         *   target_center_fill = neighbour coverage
                         *     (low / zero — that's what we want
                         *      `not_body` to be ~1 for).
                         *   target_neighbour_fill = source coverage
                         *     (high — drives `near` ≈ 1).
                         * Spill alpha = near(src) * not_body(target). */
                        float t_center = n_fill;
                        float t_neigh  = center_fill;
                        float t_near = 0.0f;
                        if (t_neigh > 0.03f) {
                            float s = (t_neigh - 0.03f) / 0.22f;
                            if (s > 1.0f) s = 1.0f;
                            t_near = s * s * (3.0f - 2.0f * s);
                        }
                        float t_notbody = 1.0f;
                        if (t_center > 0.45f) {
                            float s = (t_center - 0.45f) / 0.35f;
                            if (s > 1.0f) s = 1.0f;
                            t_notbody = 1.0f - s * s * (3.0f - 2.0f * s);
                        }
                        float t_intensity = t_near * t_notbody;
                        /* Tier 2 max alpha = Tier 1 * 0.50 per Codex §11. */
                        float spill_a = t_intensity * fringe_alpha_max
                                      * 0.50f;
                        if (spill_a < 0.0f) spill_a = 0.0f;
                        if (spill_a > 1.0f) spill_a = 1.0f;
                        ov2.rgba.u8[3] = (uint8_t)(spill_a * 255.0f
                                                 + 0.5f);

                        ov2.kind  = 1;
                        ov2.flags = 0x01 | 0x08;  /* FAN8 | SNOW_MATERIAL_STAMP */
                        ov2.seed  = hh;

                        V_AddAvfxOverlay(&ov2);
                        emitted++;
                        __atomic_add_fetch(
                            &avfx_field_fringe_emitted_tier2, 1,
                            __ATOMIC_RELAXED);
                    }
                }
            }
        }
    }

    avfx_field_stats.draw_items = emitted;
}
