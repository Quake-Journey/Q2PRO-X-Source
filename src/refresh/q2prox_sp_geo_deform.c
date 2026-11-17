/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.4 — SP Mutators Visual P2G-A Session 1:
 *   BSP / world visual geometry deformation prototype.
 *
 *   TZ:
 *     doc/archive/specifications/tz_2026-05-19_sp_mutators_p2g_bsp_visual_geometry_deformation.md
 *   Codex S1 binding answers:
 *     MD/reports/2026-05/report_chatgpt_2026-05-19_sp_geo_deform_p2ga_phasing_answers.md
 *
 * Scope (S1 only):
 *   - render-only world vertex bake at map load;
 *   - LOCAL single-player only: gates on cls.state == ca_active,
 *     !cls.demo.playback, cl.maxclients == 1, master cvar != 0;
 *   - no AVFX integration (Session 2 deliverable);
 *   - no menu / cvar-browser rows (Session 3 deliverable);
 *   - UV / lightmap coords are computed from the original BSP vertex
 *     position and locked to the original surface parameterization
 *     (Codex Q1 = option b);
 *   - apply via lightweight upload_world_surfaces() rebuild,
 *     wrapped here as GL_RebuildWorldSurfaces() (Codex Q2 = option i).
 *
 * Hard rules:
 *   - cmodel / collision / PVS / traces / hitboxes are untouched.
 *   - When disabled, build_surface_poly() skips the deform call
 *     entirely (single bool check per vertex) — the on-disk vertex
 *     output is byte-identical to a vanilla build.
 *   - Deformation magnitude is clamped to TZ-mandated safe ranges
 *     (strength <= 8 wu, tilt <= 5 deg, noise mostly cosmetic).
 */

#include "gl.h"
#include "refresh/q2prox_sp_geo_deform.h"

/* ---------------- cvars ---------------- */

static cvar_t *cl_sp_geo_deform;
static cvar_t *cl_sp_geo_deform_preset;
static cvar_t *cl_sp_geo_deform_seed;
static cvar_t *cl_sp_geo_deform_strength;
static cvar_t *cl_sp_geo_deform_tilt;
static cvar_t *cl_sp_geo_deform_noise;
static cvar_t *cl_sp_geo_deform_avfx_sync;     /* stored only in S1; consumed by S2 */
static cvar_t *cl_sp_geo_round_edges;
static cvar_t *cl_sp_geo_round_edges_amount;
static cvar_t *cl_sp_geo_round_edges_radius;
static cvar_t *cl_sp_geo_round_edges_segments;
static cvar_t *cl_sp_geo_round_edges_angle_threshold;

/* ---------------- preset table (Codex Q6 conservative numbers) ---------------- */

typedef struct {
    const char *strength;
    const char *tilt;
    const char *noise;
} q2px_geo_preset_t;

static const q2px_geo_preset_t q2px_geo_presets[] = {
    { "0",   "0",   "0"   },   /* 0 none */
    { "1.0", "0.3", "0.2" },   /* 1 subtle */
    { "2.5", "1.0", "0.4" },   /* 2 uneven */
    /* S2a.4 — preset 3 magnitudes reduced from 4.0/2.0/0.7 to
     * 3.0/1.5/0.4 after PO smoke `Bugs/58/18_19_27` showed within-
     * face wedges at the original strengths.  Stays visibly stronger
     * than preset 2 (broad strength step 2.5 → 3.0 wu, tilt 1° → 1.5°)
     * while keeping within-face spread under ~0.6 wu. */
    { "3.0", "1.5", "0.4" },   /* 3 old base / rough */
    { "1.5", "0.8", "0.4" },   /* 4 random subtle */
};
#define Q2PX_GEO_PRESET_TABLE_MAX  ((int)q_countof(q2px_geo_presets) - 1)

/* P2G-A S2c — PO wants a much wider user-facing deformation range
 * without maintaining 100 hard-coded rows.  Presets 0..4 keep their
 * exact legacy meanings; presets 5..100 are a continuous "impact"
 * scale that smoothly ramps to the existing hard safety clamps. */
#define Q2PX_GEO_PRESET_MAX  100

/* TZ-mandated safety clamps for S1. */
#define Q2PX_GEO_STRENGTH_MAX   8.0f
#define Q2PX_GEO_TILT_MAX_DEG   5.0f
#define Q2PX_GEO_NOISE_MAX      2.0f

/* S2a liquid-adjacent solid-face protection (Codex Q3 = option α).
 * MAX_WATER_PLANES is a per-map cap — Q2 maps virtually never have
 * more than a couple dozen distinct water/lava/slime visible Z
 * planes. */
#define Q2PX_GEO_MAX_WATER_PLANES   64

/* Maximum per-vertex displacement envelope per axis.  Used as the
 * Z-proximity threshold around water planes — a solid face whose Z
 * is within ±Q2PX_GEO_LIQUID_SLAB_WU of any water plane Z is treated
 * as liquid-adjacent and skipped to prevent floor-pokes-through-water
 * artifacts.  Conservative: 2× the worst-case strength clamp gives
 * a comfortable safety margin. */
#define Q2PX_GEO_LIQUID_SLAB_WU     16.0f

/* Extra horizontal guard around each liquid face footprint.  This
 * keeps water edges stable even when the pool rim / bottom is drawn
 * through a transparent SURF_WARP surface. */
#define Q2PX_GEO_LIQUID_FOOTPRINT_MARGIN_WU 32.0f

/* ---------------- per-build snapshot ---------------- */

typedef struct {
    float z;
    vec2_t mins;
    vec2_t maxs;
} q2px_geo_water_plane_t;

typedef enum {
    Q2PX_GEO_GATE_ACTIVE,
    Q2PX_GEO_GATE_DISABLED_CVAR,
    Q2PX_GEO_GATE_DISABLED_PRESET_ZERO_PARAMS,
    Q2PX_GEO_GATE_NOT_IN_LEVEL,
    Q2PX_GEO_GATE_DEMO_PLAYBACK,
    Q2PX_GEO_GATE_MULTIPLAYER,
} q2px_geo_gate_t;

typedef struct {
    bool        active;
    q2px_geo_gate_t gate_reason;

    /* snapshot values used during the current/last bake. */
    int         preset;
    int         user_seed;
    float       strength;       /* clamped */
    float       tilt_deg;       /* clamped */
    float       noise;          /* clamped */
    bool        avfx_sync_requested;   /* user-facing intent; S1 cannot honor */

    /* derived */
    uint32_t    map_hash;
    char        mapname[64];

    /* diagnostics */
    int         deformed_faces;
    int         deformed_verts;
    int         skipped_warp_faces;             /* last build — SURF_WARP face count */
    int         skipped_warp_verts;             /* last build — vertices on those faces */
    int         attenuated_liquid_adjacent_verts;  /* last build — vertices that received
                                                       * sub-full deformation due to water-plane
                                                       * proximity taper (S2a.1 smooth attenuation). */
    int         adjusted_visual_anchors;        /* last AVFX frame batch — helper hit count */
    int         last_rebuild_ms;
    int         round_candidate_faces;          /* P2G-B diagnostics: source vertical wall faces */
    int         round_vertical_entries;         /* P2G-B diagnostics: vertical edge-line entries */
    int         round_line_groups;              /* P2G-B diagnostics: shared XY vertical-line groups */
    int         round_raw_pairs;                /* P2G-B diagnostics: possible same-line entry pairs */
    int         round_overlap_pairs;            /* P2G-B diagnostics: pairs surviving Z-overlap guard */
    int         round_valid_edges;              /* P2G-B diagnostics: pairs surviving angle/radius guard */
    int         round_prepared_edges;           /* P2G-B diagnostics: candidates prepared before clipping */
    int         round_safe_edges;               /* P2G-B diagnostics: paired edges passing final prevalidation */
    int         round_clip_attempts;            /* P2G-B diagnostics: faces touched by prepared candidates */
    int         round_clip_success;             /* P2G-B diagnostics: faces clipped safely */
    int         round_clip_fail;                /* P2G-B diagnostics: clipping produced no safe polygon */
    int         round_basic_fail;               /* P2G-B diagnostics: finite/on-plane validation failed */
    int         round_lm_fail;                  /* P2G-B diagnostics: lightmap validation failed */
    int         rounded_edges;                  /* P2G-B rounded vertical corners rebuilt */
    int         rounded_verts;                  /* P2G-B rebuilt corner vertices emitted */

    /* S2a — generation counter bumped on relevant cvar changes.
     * AVFX runtime caches keyed off this counter invalidate when
     * it advances. */
    uint32_t    generation;
    uint32_t    avfx_reset_count;

    /* S2a — upward SURF_WARP liquid footprints collected at BeginBuild.
     * Early builds stored only the Z plane; that protected shared
     * water-edge vertices but still allowed visible geometry below a
     * transparent pool to deform.  Footprints let us protect the actual
     * under-water area without globally freezing every lower surface at
     * the same Z. */
    q2px_geo_water_plane_t water_planes[Q2PX_GEO_MAX_WATER_PLANES];
    int         water_plane_count;

    /* cached BSP pointer for face-index math (valid only between
     * BeginBuild and EndBuild). */
    const bsp_t *bsp;
} q2px_geo_state_t;

static q2px_geo_state_t q2px_geo_state;

/* Hot flag exposed to surf.c — single-bool check per vertex when
 * disabled, so vanilla bake cost is unchanged. */
bool q2px_geo_deform_build_active;

bool Q2PX_SpGeoDeform_MaySubdivideWorld(void)
{
    /* S2a.8: independent per-face render tessellation was rejected by
     * PO smoke because it creates T-junctions/black cracks where one
     * BSP face subdivides a shared edge differently from its neighbor.
     * Keep the plumbing compiled for a future shared-edge tessellator,
     * but do not use it in the product path. */
    return false;
}

/* ---------------- forward decls ---------------- */

extern void GL_RebuildWorldSurfaces(void);

static void Q2PX_SpGeoDeform_PresetChanged(cvar_t *self);
static void Q2PX_SpGeoRound_ParamsChanged(cvar_t *self);
static const mvertex_t *q2px_geo_surface_vertex_for_edge(const bsp_t *bsp,
                                                         const msurfedge_t *se);
static bool q2px_geo_aabb2_near_or_overlap(const vec2_t a_mins,
                                           const vec2_t a_maxs,
                                           const vec2_t b_mins,
                                           const vec2_t b_maxs,
                                           float margin);

/* ---------------- hash helpers ---------------- */

/* FNV-1a 32-bit. */
static uint32_t q2px_fnv1a32_bytes(uint32_t seed, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed;
    while (n--) {
        h ^= *p++;
        h *= 0x01000193U;
    }
    return h;
}

static uint32_t q2px_fnv1a32_str(uint32_t seed, const char *s)
{
    return q2px_fnv1a32_bytes(seed, s, strlen(s));
}

static uint32_t q2px_geo_hash_mix(uint32_t a, uint32_t b)
{
    /* xxhash32-style avalanche mix.  Cheap and well-distributed. */
    uint32_t h = a + b * 0x9E3779B1U;
    h ^= h >> 15;
    h *= 0x85EBCA77U;
    h ^= h >> 13;
    h *= 0xC2B2AE3DU;
    h ^= h >> 16;
    return h;
}

/* Returns a deterministic float in (-1, +1) from a 32-bit hash. */
static float q2px_geo_unit_signed(uint32_t h)
{
    /* Use the top 24 bits for the magnitude; sign from bit 0. */
    uint32_t mag = (h >> 8) & 0x00FFFFFFU;
    float    u   = (float)mag * (1.0f / 16777216.0f);   /* [0, 1) */
    return (h & 1U) ? -u : u;
}

/* ---------------- evaluator ---------------- */

/* Quantize a world coordinate to a stable integer cell for hashing.
 * 4 wu cells give a low-frequency variation pattern; smaller cells
 * give a noisier look.  We use both for low- and high-frequency. */
static inline int32_t q2px_geo_quant(float v, float cell)
{
    return (int32_t)floorf(v / cell);
}

/* S2a.2 smooth-noise redesign 2026-05-19 — replaces the piecewise-
 * constant cell-hash sampling with trilinear-interpolated value
 * noise (smoothstep fade) per Codex S2a math escalation answer
 * («Option B: smooth-noise redesign now as S2a.2, mandatory»).
 *
 * Each octave samples the 8 corner positions of the surrounding cell,
 * hashes them deterministically against (map, seed, axis), and
 * trilinear-blends the 8 corner offsets with a smoothstep
 * (3t² − 2t³) fade.  Result: offset varies CONTINUOUSLY across cell
 * boundaries → adjacent BSP vertices on the same face get similar
 * offsets → no per-face polygon twist → no faceted triangulation
 * seams at preset 2/3 (PO smoke `Bugs/58/17_28_11`, `17_28_37`,
 * `17_31_26`, `17_31_49`).
 *
 * Shared-vertex invariant preserved: the same world coordinate
 * (and the same axis index) always produces the same offset.  Two
 * face-slots of a BSP-shared vertex receive identical displacement.
 *
 * Per-axis cost: 8 corner hashes × 3 octaves = 24 hash mixes + 21
 * lerps + smoothstep fades.  ~4× more expensive per vertex than
 * the piecewise sampler, but bake runs once per map load so the
 * 4ms → ~15ms per-bake cost is acceptable.
 */
static float q2px_geo_value_noise_octave(float fx, float fy, float fz,
                                          int32_t cx, int32_t cy, int32_t cz,
                                          uint32_t base_seed,
                                          uint32_t axis_index)
{
    /* Smoothstep fade (cubic Hermite).  Smoother than linear, simple
     * enough that the compiler folds tightly. */
    const float sx = fx * fx * (3.0f - 2.0f * fx);
    const float sy = fy * fy * (3.0f - 2.0f * fy);
    const float sz = fz * fz * (3.0f - 2.0f * fz);

    /* Corner hash: deterministic from (base_seed, axis, world cell).
     * Macro-form to keep the inner loop body inline-friendly. */
    #define Q2PX_GEO_CORNER(dx, dy, dz) \
        q2px_geo_unit_signed( \
            q2px_geo_hash_mix( \
                q2px_geo_hash_mix( \
                    q2px_geo_hash_mix( \
                        q2px_geo_hash_mix(base_seed, axis_index), \
                        (uint32_t)(cx + (dx))), \
                    (uint32_t)(cy + (dy))), \
                (uint32_t)(cz + (dz))))

    const float c000 = Q2PX_GEO_CORNER(0, 0, 0);
    const float c100 = Q2PX_GEO_CORNER(1, 0, 0);
    const float c010 = Q2PX_GEO_CORNER(0, 1, 0);
    const float c110 = Q2PX_GEO_CORNER(1, 1, 0);
    const float c001 = Q2PX_GEO_CORNER(0, 0, 1);
    const float c101 = Q2PX_GEO_CORNER(1, 0, 1);
    const float c011 = Q2PX_GEO_CORNER(0, 1, 1);
    const float c111 = Q2PX_GEO_CORNER(1, 1, 1);

    #undef Q2PX_GEO_CORNER

    /* Trilinear blend with the smoothstep-faded local fractions. */
    const float c00 = c000 + (c100 - c000) * sx;
    const float c10 = c010 + (c110 - c010) * sx;
    const float c01 = c001 + (c101 - c001) * sx;
    const float c11 = c011 + (c111 - c011) * sx;

    const float c0  = c00  + (c10  - c00 ) * sy;
    const float c1  = c01  + (c11  - c01 ) * sy;

    return c0 + (c1 - c0) * sz;
}

/* The shared deformation evaluator.  Computes a world-space offset to
 * add to the original BSP vertex position.  Inputs are taken from
 * q2px_geo_state, so callers must have run BeginBuild first.
 *
 * Position-only by design: offset depends ONLY on `(map_hash,
 * user_seed, world_position)` → two face-slots of the same BSP-shared
 * vertex receive identical displacement.  Surface plane normal is not
 * used (S1.1 redesign reason; preserved through S2a.2).
 *
 * S2a.2: each octave is now smooth (trilinear value noise) rather
 * than piecewise-constant.  High-frequency octave widened from 8 wu
 * to 16 wu cells per Codex direction («reduce high-frequency
 * damage»).  Final per-axis sum is clamped to ±strength_max to
 * prevent extreme cumulative offsets.
 */
static void q2px_geo_eval_offset(const vec3_t pos, vec3_t out_offset)
{
    if (!q2px_geo_state.active) {
        VectorClear(out_offset);
        return;
    }

    /* Base seed combines map identity and user seed. */
    uint32_t base = q2px_geo_state.map_hash;
    base = q2px_geo_hash_mix(base, (uint32_t)q2px_geo_state.user_seed);

    /* Per-octave base seeds (xor with distinct constants so the three
     * octaves don't collapse to the same noise pattern). */
    const uint32_t low_base  = base ^ 0x11111111U;
    const uint32_t mid_base  = base ^ 0x22222222U;
    const uint32_t high_base = base ^ 0x33333333U;

    /* S2a.4 cell pyramid 2026-05-19 — S2a.3 (256/96/32 wu) was not
     * aggressive enough at preset 3.  PO retest `Bugs/58/18_19_27`
     * showed a visible wedge at a doorway/step boundary even with
     * smooth-noise + per-axis clamps.  Within-face spread analysis
     * showed ~1.8 wu max at preset 3, dominated by the LOW octave
     * (4 × 64 / 256 = 1 wu) plus the HIGH octave (full ±0.7 wu when
     * a 64 wu face spans two 32 wu cells).
     *
     * S2a.4 widens cells × 2 to shrink within-face spread further:
     *
     *   low   512 wu cells, amplitude = strength    (broad regions)
     *   mid   192 wu cells, amplitude = tilt scale  (medium wobble)
     *   high   64 wu cells, amplitude = noise       (fine jitter)
     *
     * A 64 wu BSP face now fits inside 1/8 of a low cell → low
     * within-face spread ≤ amplitude × face_size / cell_size =
     * 4 × 64 / 512 = ±0.5 wu.  64 wu face fits inside one high cell
     * → smoothstep blend gives sub-amplitude spread for high.
     *
     * Combined with the preset 3 magnitude reduction below this
     * brings worst-case within-face spread under ±0.6 wu at preset 3
     * — small enough to avoid visible per-face wedges. */
    const float LOW_CELL  = 512.0f;
    const float MID_CELL  = 192.0f;
    const float HIGH_CELL = 64.0f;

    /* Compute cell integer coords + local fractions per octave. */
    const float low_x_f = pos[0] / LOW_CELL;
    const float low_y_f = pos[1] / LOW_CELL;
    const float low_z_f = pos[2] / LOW_CELL;
    const int32_t low_cx = (int32_t)floorf(low_x_f);
    const int32_t low_cy = (int32_t)floorf(low_y_f);
    const int32_t low_cz = (int32_t)floorf(low_z_f);
    const float low_fx = low_x_f - (float)low_cx;
    const float low_fy = low_y_f - (float)low_cy;
    const float low_fz = low_z_f - (float)low_cz;

    const float mid_x_f = pos[0] / MID_CELL;
    const float mid_y_f = pos[1] / MID_CELL;
    const float mid_z_f = pos[2] / MID_CELL;
    const int32_t mid_cx = (int32_t)floorf(mid_x_f);
    const int32_t mid_cy = (int32_t)floorf(mid_y_f);
    const int32_t mid_cz = (int32_t)floorf(mid_z_f);
    const float mid_fx = mid_x_f - (float)mid_cx;
    const float mid_fy = mid_y_f - (float)mid_cy;
    const float mid_fz = mid_z_f - (float)mid_cz;

    const float high_x_f = pos[0] / HIGH_CELL;
    const float high_y_f = pos[1] / HIGH_CELL;
    const float high_z_f = pos[2] / HIGH_CELL;
    const int32_t high_cx = (int32_t)floorf(high_x_f);
    const int32_t high_cy = (int32_t)floorf(high_y_f);
    const int32_t high_cz = (int32_t)floorf(high_z_f);
    const float high_fx = high_x_f - (float)high_cx;
    const float high_fy = high_y_f - (float)high_cy;
    const float high_fz = high_z_f - (float)high_cz;

    /* Tilt magnitude: tan(tilt_deg) keeps small-angle ~ rad.
     * Planar scale converts the radian amount into a wu offset
     * comparable to strength wu. */
    const float tilt_rad   = DEG2RAD(q2px_geo_state.tilt_deg);
    const float tilt_amp_x = tanf(tilt_rad) * 4.0f;

    for (int axis = 0; axis < 3; axis++) {
        const float low_n = q2px_geo_value_noise_octave(
            low_fx, low_fy, low_fz, low_cx, low_cy, low_cz,
            low_base, (uint32_t)axis);
        const float mid_n = q2px_geo_value_noise_octave(
            mid_fx, mid_fy, mid_fz, mid_cx, mid_cy, mid_cz,
            mid_base, (uint32_t)axis);
        const float high_n = q2px_geo_value_noise_octave(
            high_fx, high_fy, high_fz, high_cx, high_cy, high_cz,
            high_base, (uint32_t)axis);

        float v = low_n  * q2px_geo_state.strength
                + mid_n  * tilt_amp_x
                + high_n * q2px_geo_state.noise;

        /* S2a.2 per-axis clamp (Codex Q3 «clamp total per-axis
         * contribution after blending»).  Even if all three octaves
         * happen to align constructively, the total displacement on
         * any axis cannot exceed the strength hard cap. */
        v = Q_clipf(v, -Q2PX_GEO_STRENGTH_MAX, Q2PX_GEO_STRENGTH_MAX);

        out_offset[axis] = v;
    }
}

/* ---------------- surf.c-facing hook ---------------- */

/* S2a.1 hotfix 2026-05-19 — smooth attenuation around water planes.
 *
 * Returns a deformation scale factor in [0, 1] based on `world_z`'s
 * proximity to any collected water plane.  Vertex exactly at water Z
 * gets scale 0 (no deformation — matches the SURF_WARP-skipped water
 * surface so shared vertices stay coherent).  Vertex at or beyond
 * Q2PX_GEO_LIQUID_SLAB_WU from every water plane gets scale 1 (full
 * deformation).  Vertex in between gets a linear taper.
 *
 * The previous S2a release used binary skip-or-full inside the slab,
 * which produced visible kinks where a face's vertices straddled the
 * slab boundary (PO smoke `Bugs/58/2026-05-19 17_08_27`, `17_11_19`).
 *
 * Codex S2 TZ §"Liquid / Water Safety" explicitly permits "skip or
 * tightly bound"; the smooth taper is the bounded variant. */
static bool q2px_geo_point_in_water_footprint(const vec3_t pos,
                                              const q2px_geo_water_plane_t *plane)
{
    const float margin = Q2PX_GEO_LIQUID_FOOTPRINT_MARGIN_WU;
    return pos[0] >= plane->mins[0] - margin
        && pos[0] <= plane->maxs[0] + margin
        && pos[1] >= plane->mins[1] - margin
        && pos[1] <= plane->maxs[1] + margin;
}

static float q2px_geo_water_proximity_scale(const vec3_t pos)
{
    if (q2px_geo_state.water_plane_count == 0)
        return 1.0f;

    float scale = 1.0f;
    for (int i = 0; i < q2px_geo_state.water_plane_count; i++) {
        const q2px_geo_water_plane_t *plane = &q2px_geo_state.water_planes[i];
        if (!q2px_geo_point_in_water_footprint(pos, plane))
            continue;

        const float dz = pos[2] - plane->z;

        /* Transparent water shows the pool bottom.  If that bottom is
         * deformed while the water plane itself is skipped, the water
         * reads as broken glass.  Freeze all geometry below the liquid
         * footprint; collision remains original BSP, this is render-only. */
        if (dz <= 0.0f)
            return 0.0f;

        /* Geometry slightly above the water surface, such as a rim vertex,
         * still gets the old smooth taper to avoid hard kinks at the edge. */
        if (dz < Q2PX_GEO_LIQUID_SLAB_WU)
            scale = min(scale, dz / Q2PX_GEO_LIQUID_SLAB_WU);
    }

    return scale;
}

static float q2px_geo_surface_water_scale(const mface_t *surf)
{
    const bsp_t *bsp = q2px_geo_state.bsp;
    if (!surf || !bsp || q2px_geo_state.water_plane_count == 0)
        return 1.0f;
    if (surf->numsurfedges < 3 || !surf->firstsurfedge)
        return 1.0f;

    vec2_t mins = {  999999.0f,  999999.0f };
    vec2_t maxs = { -999999.0f, -999999.0f };
    float zmin =  999999.0f;

    for (int e = 0; e < surf->numsurfedges; e++) {
        const mvertex_t *v = q2px_geo_surface_vertex_for_edge(
            bsp, surf->firstsurfedge + e);
        mins[0] = min(mins[0], v->point[0]);
        mins[1] = min(mins[1], v->point[1]);
        maxs[0] = max(maxs[0], v->point[0]);
        maxs[1] = max(maxs[1], v->point[1]);
        zmin = min(zmin, v->point[2]);
    }

    for (int i = 0; i < q2px_geo_state.water_plane_count; i++) {
        const q2px_geo_water_plane_t *plane = &q2px_geo_state.water_planes[i];
        if (!q2px_geo_aabb2_near_or_overlap(
                mins, maxs, plane->mins, plane->maxs,
                Q2PX_GEO_LIQUID_FOOTPRINT_MARGIN_WU))
            continue;

        /* Without shared-edge tessellation, mixing "frozen" and "deformed"
         * vertices on one large face creates diagonal cuts through the face.
         * If the face touches a liquid footprint and reaches the liquid rim
         * slab / under-water area, freeze the whole face instead. */
        if (zmin <= plane->z + Q2PX_GEO_LIQUID_SLAB_WU)
            return 0.0f;
    }

    return 1.0f;
}

void Q2PX_SpGeoDeform_DeformVertex(const mface_t *surf, vec_t *vbo)
{
    /* Caller already gated on q2px_geo_deform_build_active.  Defensive
     * re-check costs nothing in the disabled fast path because the
     * caller won't enter this function in the first place. */
    if (!q2px_geo_state.active)
        return;

    /* S2a — keep liquid visible surfaces (water / lava / slime) at
     * their original BSP Z so the water plane stays stable.  Codex
     * S2 TZ §"Liquid / Water Safety": do not deform SURF_WARP water
     * planes.  Also defensive against texinfo flags in case
     * drawflags didn't pick up SURF_WARP (the surf.c init at line
     * ~1280 should propagate it, but the extra check costs nothing). */
    if (surf) {
        if (surf->drawflags & SURF_WARP) {
            q2px_geo_state.skipped_warp_verts++;
            return;
        }
        if (surf->texinfo && (surf->texinfo->c.flags & SURF_WARP)) {
            q2px_geo_state.skipped_warp_verts++;
            return;
        }
        if (q2px_geo_surface_water_scale(surf) <= 0.0f) {
            q2px_geo_state.attenuated_liquid_adjacent_verts++;
            return;
        }
    }

    /* S2a.1 hotfix 2026-05-19 — smooth attenuation near water planes.
     * Replaces the previous binary slab skip that produced kinks at
     * the slab boundary (PO smoke `Bugs/58/17_08_27`, `17_11_19`).
     * Vertex at water Z → scale 0 (no deformation; matches the
     * SURF_WARP-skipped water surface so shared edges stay coherent).
     * Vertex at slab boundary → scale 1 (full deformation).  Linear
     * taper in between. */
    vec3_t pos;
    VectorCopy(vbo, pos);   /* vbo[0..2] is still the ORIGINAL position */

    vec3_t offset;
    q2px_geo_eval_offset(pos, offset);

    const float scale = q2px_geo_water_proximity_scale(pos);
    if (scale < 1.0f)
        q2px_geo_state.attenuated_liquid_adjacent_verts++;

    vbo[0] += offset[0] * scale;
    vbo[1] += offset[1] * scale;
    vbo[2] += offset[2] * scale;

    q2px_geo_state.deformed_verts++;
}

/* ---------------- public helper: AVFX visual anchor adjustment ----------------
 *
 * Codex S2 TZ §"Geo Deform Helper API" — narrow public helper that
 * AVFX callers use ONLY for final visual emission points.  Reset /
 * route / probe / support / cache logic stays in original BSP space.
 *
 * S2a binding decision (Codex Q2): only DEFAULT flag is supported.
 * FORCE / BOUND_NEAR_LIQUID slots are reserved for future sessions.
 */
bool Q2PX_SpGeoDeform_AdjustVisualPoint(const vec3_t in, vec3_t out,
                                         int flags)
{
    (void)flags;   /* S2a accepts DEFAULT only; reserved bits ignored. */

    /* Always write output before any short-circuit so the caller
     * can use `out == in` aliasing safely. */
    if (out != in)
        VectorCopy(in, out);

    /* Gate: SP-only active, evaluator ready, AVFX sync requested. */
    if (!q2px_geo_state.active)
        return false;
    if (!cl_sp_geo_deform_avfx_sync || !cl_sp_geo_deform_avfx_sync->integer)
        return false;

    vec3_t offset;
    q2px_geo_eval_offset(in, offset);

    out[0] = in[0] + offset[0];
    out[1] = in[1] + offset[1];
    out[2] = in[2] + offset[2];

    q2px_geo_state.adjusted_visual_anchors++;
    return true;
}

uint32_t Q2PX_SpGeoDeform_Generation(void)
{
    return q2px_geo_state.generation;
}

bool Q2PX_SpGeoDeform_Active(void)
{
    return q2px_geo_state.active;
}

/* ---------------- gate + snapshot ---------------- */

/* Client-state bridge.  Lives in src/client/q2prox_sp_geo_deform_bridge.c
 * because refresh-side TUs do not pull in src/client/client.h (only
 * the public inc/client/client.h, which doesn't extern cl / cls).
 * Matches the existing pattern used by CL_AVFX_* hooks. */
typedef enum {
    Q2PX_CL_GATE_OK = 0,
    Q2PX_CL_GATE_NOT_IN_LEVEL,
    Q2PX_CL_GATE_DEMO_PLAYBACK,
    Q2PX_CL_GATE_MULTIPLAYER,
} q2px_cl_gate_t;

extern int CL_SpGeoDeform_ClientGate(void);

static bool q2px_geo_gate_check(q2px_geo_gate_t *out_reason)
{
    if (!cl_sp_geo_deform || cl_sp_geo_deform->integer == 0) {
        *out_reason = Q2PX_GEO_GATE_DISABLED_CVAR;
        return false;
    }

    switch ((q2px_cl_gate_t)CL_SpGeoDeform_ClientGate()) {
    case Q2PX_CL_GATE_OK:
        break;
    case Q2PX_CL_GATE_NOT_IN_LEVEL:
        *out_reason = Q2PX_GEO_GATE_NOT_IN_LEVEL;
        return false;
    case Q2PX_CL_GATE_DEMO_PLAYBACK:
        *out_reason = Q2PX_GEO_GATE_DEMO_PLAYBACK;
        return false;
    case Q2PX_CL_GATE_MULTIPLAYER:
        *out_reason = Q2PX_GEO_GATE_MULTIPLAYER;
        return false;
    }

    *out_reason = Q2PX_GEO_GATE_ACTIVE;
    return true;
}

static bool q2px_geo_round_requested(void)
{
    if (!cl_sp_geo_round_edges || !cl_sp_geo_round_edges->integer)
        return false;
    if (!cl_sp_geo_round_edges_amount || cl_sp_geo_round_edges_amount->value <= 0.0f)
        return false;
    if (!cl_sp_geo_round_edges_radius || cl_sp_geo_round_edges_radius->value <= 0.0f)
        return false;
    return true;
}

static const mvertex_t *q2px_geo_surface_vertex_for_edge(const bsp_t *bsp,
                                                         const msurfedge_t *se)
{
    const medge_t *edge = bsp->edges + se->edge;
    return bsp->vertices + edge->v[se->vert];
}

static bool q2px_geo_aabb2_near_or_overlap(const vec2_t a_mins,
                                           const vec2_t a_maxs,
                                           const vec2_t b_mins,
                                           const vec2_t b_maxs,
                                           float margin)
{
    return a_mins[0] <= b_maxs[0] + margin
        && a_maxs[0] >= b_mins[0] - margin
        && a_mins[1] <= b_maxs[1] + margin
        && a_maxs[1] >= b_mins[1] - margin;
}

static void q2px_geo_merge_water_plane(q2px_geo_water_plane_t *dst,
                                       const q2px_geo_water_plane_t *src)
{
    dst->mins[0] = min(dst->mins[0], src->mins[0]);
    dst->mins[1] = min(dst->mins[1], src->mins[1]);
    dst->maxs[0] = max(dst->maxs[0], src->maxs[0]);
    dst->maxs[1] = max(dst->maxs[1], src->maxs[1]);
}

/* S2a — collect upward-facing SURF_WARP liquid footprints.  These are
 * the visible top surfaces of water / lava / slime pools.  The guard
 * protects both the shared liquid edge and the transparent under-water
 * geometry from render-only deformation.  One-time per build. */
static void q2px_geo_collect_water_planes(void)
{
    q2px_geo_state.water_plane_count = 0;
    const bsp_t *bsp = q2px_geo_state.bsp;
    if (!bsp || bsp->numfaces <= 0 || !bsp->faces)
        return;

    for (int i = 0; i < bsp->numfaces; i++) {
        const mface_t *face = &bsp->faces[i];
        if (!(face->drawflags & SURF_WARP) && !(face->texinfo
            && (face->texinfo->c.flags & SURF_WARP)))
            continue;
        if (!face->plane)
            continue;

        /* Only count near-horizontal upward planes.  A vertical
         * water-fall surface (SURF_WARP with horizontal normal) is
         * not a "floor that gets poked through". */
        if (face->plane->normal[2] < 0.7f)
            continue;

        /* Z of the plane.  cplane_t::dist is the world-space distance
         * along the normal — for a near-horizontal upward plane that
         * is essentially the Z coordinate of the plane. */
        q2px_geo_water_plane_t plane;
        plane.z = face->plane->dist;
        plane.mins[0] = plane.mins[1] =  999999.0f;
        plane.maxs[0] = plane.maxs[1] = -999999.0f;

        for (int e = 0; e < face->numsurfedges; e++) {
            const mvertex_t *v = q2px_geo_surface_vertex_for_edge(
                bsp, face->firstsurfedge + e);
            plane.mins[0] = min(plane.mins[0], v->point[0]);
            plane.mins[1] = min(plane.mins[1], v->point[1]);
            plane.maxs[0] = max(plane.maxs[0], v->point[0]);
            plane.maxs[1] = max(plane.maxs[1], v->point[1]);
        }

        bool merged = false;
        for (int j = 0; j < q2px_geo_state.water_plane_count; j++) {
            q2px_geo_water_plane_t *dst = &q2px_geo_state.water_planes[j];
            if (fabsf(dst->z - plane.z) >= 0.5f)
                continue;
            if (!q2px_geo_aabb2_near_or_overlap(
                    dst->mins, dst->maxs, plane.mins, plane.maxs,
                    Q2PX_GEO_LIQUID_FOOTPRINT_MARGIN_WU))
                continue;

            q2px_geo_merge_water_plane(dst, &plane);
            merged = true;
            break;
        }

        if (!merged && q2px_geo_state.water_plane_count < Q2PX_GEO_MAX_WATER_PLANES)
            q2px_geo_state.water_planes[q2px_geo_state.water_plane_count++] = plane;
    }
}

void Q2PX_SpGeoDeform_BeginBuild(const char *mapname)
{
    /* Reset counters regardless of gate outcome. */
    q2px_geo_state.deformed_faces = 0;
    q2px_geo_state.deformed_verts = 0;
    q2px_geo_state.skipped_warp_faces = 0;
    q2px_geo_state.skipped_warp_verts = 0;
    q2px_geo_state.attenuated_liquid_adjacent_verts = 0;
    q2px_geo_state.round_candidate_faces = 0;
    q2px_geo_state.round_vertical_entries = 0;
    q2px_geo_state.round_line_groups = 0;
    q2px_geo_state.round_raw_pairs = 0;
    q2px_geo_state.round_overlap_pairs = 0;
    q2px_geo_state.round_valid_edges = 0;
    q2px_geo_state.round_prepared_edges = 0;
    q2px_geo_state.round_safe_edges = 0;
    q2px_geo_state.round_clip_attempts = 0;
    q2px_geo_state.round_clip_success = 0;
    q2px_geo_state.round_clip_fail = 0;
    q2px_geo_state.round_basic_fail = 0;
    q2px_geo_state.round_lm_fail = 0;
    q2px_geo_state.rounded_edges = 0;
    q2px_geo_state.rounded_verts = 0;
    q2px_geo_state.bsp = gl_static.world.cache;

    /* S2a — always collect water planes so the liquid-adjacent skip
     * fires regardless of whether deformation is active this build.
     * Cost is one BSP face walk per map load (~few µs). */
    q2px_geo_collect_water_planes();

    if (mapname && *mapname)
        Q_strlcpy(q2px_geo_state.mapname, mapname,
                  sizeof(q2px_geo_state.mapname));
    else
        q2px_geo_state.mapname[0] = '\0';

    q2px_geo_gate_t reason;
    bool gate_open = q2px_geo_gate_check(&reason);
    q2px_geo_state.gate_reason = reason;

    if (!gate_open) {
        q2px_geo_state.active            = false;
        q2px_geo_deform_build_active     = false;
        return;
    }

    /* Snapshot cvar values, clamped. */
    int   preset   = cl_sp_geo_deform_preset->integer;
    float strength = cl_sp_geo_deform_strength->value;
    float tilt     = cl_sp_geo_deform_tilt->value;
    float noise    = cl_sp_geo_deform_noise->value;

    if (preset < 0) preset = 0;
    if (preset > Q2PX_GEO_PRESET_MAX) preset = Q2PX_GEO_PRESET_MAX;

    strength = Q_clipf(strength, 0.0f, Q2PX_GEO_STRENGTH_MAX);
    tilt     = Q_clipf(tilt,     0.0f, Q2PX_GEO_TILT_MAX_DEG);
    noise    = Q_clipf(noise,    0.0f, Q2PX_GEO_NOISE_MAX);

    /* If all three numeric params are zero the snapshot is "active"
     * but produces zero offsets — report this as a distinct state so
     * the user can tell the gate is open but the numbers are off. */
    if (strength == 0.0f && tilt == 0.0f && noise == 0.0f
        && !q2px_geo_round_requested()) {
        q2px_geo_state.active            = false;
        q2px_geo_state.gate_reason       = Q2PX_GEO_GATE_DISABLED_PRESET_ZERO_PARAMS;
        q2px_geo_deform_build_active     = false;
        q2px_geo_state.preset            = preset;
        q2px_geo_state.user_seed         = cl_sp_geo_deform_seed->integer;
        q2px_geo_state.strength          = strength;
        q2px_geo_state.tilt_deg          = tilt;
        q2px_geo_state.noise             = noise;
        q2px_geo_state.avfx_sync_requested = !!cl_sp_geo_deform_avfx_sync->integer;
        return;
    }

    q2px_geo_state.preset            = preset;
    q2px_geo_state.user_seed         = cl_sp_geo_deform_seed->integer;
    q2px_geo_state.strength          = strength;
    q2px_geo_state.tilt_deg          = tilt;
    q2px_geo_state.noise             = noise;
    q2px_geo_state.avfx_sync_requested = !!cl_sp_geo_deform_avfx_sync->integer;

    q2px_geo_state.map_hash = q2px_fnv1a32_str(0x811C9DC5U,
                                                q2px_geo_state.mapname);

    q2px_geo_state.active            = true;
    q2px_geo_deform_build_active     = true;
}

void Q2PX_SpGeoDeform_EndBuild(void)
{
    /* Counter tally is finalized by per-vertex calls; here we just
     * close the build window for cached pointers. */
    q2px_geo_state.bsp = NULL;
    /* Keep `active` for sp_geo_deform_info reporting; reset only the
     * hot-path flag.  Next BeginBuild rewrites both. */
    q2px_geo_deform_build_active = false;
}

/* Called by build_surface_poly() at the start of a face's bake so the
 * per-face counters can be maintained in one place.  Increments the
 * deformed-face counter for solid faces and the skipped-warp-face
 * counter for liquid visible surfaces. */
void Q2PX_SpGeoDeform_NoteFaceBake(const mface_t *surf)
{
    if (!q2px_geo_state.active)
        return;
    if (surf) {
        bool is_warp = (surf->drawflags & SURF_WARP) ||
                        (surf->texinfo &&
                         (surf->texinfo->c.flags & SURF_WARP));
        if (is_warp) {
            q2px_geo_state.skipped_warp_faces++;
            return;
        }
    }
    q2px_geo_state.deformed_faces++;
}

/* ---------------- P2G-B edge-rounding public hooks for surf.c ---------------- */

bool Q2PX_SpGeoRound_BuildActive(void)
{
    q2px_geo_gate_t reason;

    if (!q2px_geo_gate_check(&reason))
        return false;
    return q2px_geo_round_requested();
}

float Q2PX_SpGeoRound_Amount01(void)
{
    if (!cl_sp_geo_round_edges_amount)
        return 0.0f;
    return Q_clipf(cl_sp_geo_round_edges_amount->value, 0.0f, 100.0f) * 0.01f;
}

float Q2PX_SpGeoRound_Radius(void)
{
    if (!cl_sp_geo_round_edges_radius)
        return 0.0f;
    return Q_clipf(cl_sp_geo_round_edges_radius->value, 0.0f, 32.0f);
}

int Q2PX_SpGeoRound_Segments(void)
{
    if (!cl_sp_geo_round_edges_segments)
        return 1;
    return Q_clip(cl_sp_geo_round_edges_segments->integer, 1, 8);
}

float Q2PX_SpGeoRound_AngleThresholdCos(void)
{
    float deg = cl_sp_geo_round_edges_angle_threshold
        ? cl_sp_geo_round_edges_angle_threshold->value : 30.0f;
    deg = Q_clipf(deg, 30.0f, 170.0f);
    return cosf(DEG2RAD(deg));
}

static float q2px_geo_round_angle_threshold_deg(void)
{
    float deg = cl_sp_geo_round_edges_angle_threshold
        ? cl_sp_geo_round_edges_angle_threshold->value : 30.0f;
    return Q_clipf(deg, 30.0f, 170.0f);
}

void Q2PX_SpGeoRound_NotePrepare(int candidate_faces,
                                  int vertical_entries,
                                  int line_groups,
                                  int raw_pairs,
                                  int overlap_pairs,
                                  int valid_edges,
                                  int prepared_edges)
{
    q2px_geo_state.round_candidate_faces = candidate_faces;
    q2px_geo_state.round_vertical_entries = vertical_entries;
    q2px_geo_state.round_line_groups = line_groups;
    q2px_geo_state.round_raw_pairs = raw_pairs;
    q2px_geo_state.round_overlap_pairs = overlap_pairs;
    q2px_geo_state.round_valid_edges = valid_edges;
    q2px_geo_state.round_prepared_edges = prepared_edges;
}

void Q2PX_SpGeoRound_NotePrevalidate(int safe_edges)
{
    q2px_geo_state.round_safe_edges = safe_edges;
}

void Q2PX_SpGeoRound_NoteClip(int attempts,
                               int clipped,
                               int clip_fail,
                               int basic_fail,
                               int lm_fail)
{
    q2px_geo_state.round_clip_attempts = attempts;
    q2px_geo_state.round_clip_success = clipped;
    q2px_geo_state.round_clip_fail = clip_fail;
    q2px_geo_state.round_basic_fail = basic_fail;
    q2px_geo_state.round_lm_fail = lm_fail;
}

void Q2PX_SpGeoRound_NoteBuild(int edges, int verts)
{
    q2px_geo_state.rounded_edges = edges;
    q2px_geo_state.rounded_verts = verts;
}

/* ---------------- preset writer ---------------- */

static bool q2px_geo_in_preset_apply;

static float q2px_geo_preset_ramp(int preset)
{
    float t;

    if (preset <= Q2PX_GEO_PRESET_TABLE_MAX)
        return 0.0f;

    t = (float)(preset - Q2PX_GEO_PRESET_TABLE_MAX) /
        (float)(Q2PX_GEO_PRESET_MAX - Q2PX_GEO_PRESET_TABLE_MAX);
    t = Q_clipf(t, 0.0f, 1.0f);

    /* Smoothstep: keeps preset 5 close to existing "rough" while
     * still making 100 land at the maximum allowed deformation. */
    return t * t * (3.0f - 2.0f * t);
}

static void q2px_geo_preset_values(int preset,
                                   float *strength, float *tilt, float *noise)
{
    if (preset <= Q2PX_GEO_PRESET_TABLE_MAX) {
        const q2px_geo_preset_t *p = &q2px_geo_presets[preset];
        *strength = (float)atof(p->strength);
        *tilt     = (float)atof(p->tilt);
        *noise    = (float)atof(p->noise);
        return;
    }

    const float t = q2px_geo_preset_ramp(preset);

    *strength = 3.0f + (Q2PX_GEO_STRENGTH_MAX - 3.0f) * t;
    *tilt     = 1.5f + (Q2PX_GEO_TILT_MAX_DEG - 1.5f) * t;
    *noise    = 0.4f + (Q2PX_GEO_NOISE_MAX    - 0.4f) * t;
}

static void Q2PX_SpGeoDeform_ApplyPreset(int preset)
{
    float strength, tilt, noise;
    char buf[32];

    if (preset < 0) preset = 0;
    if (preset > Q2PX_GEO_PRESET_MAX) preset = Q2PX_GEO_PRESET_MAX;

    q2px_geo_preset_values(preset, &strength, &tilt, &noise);

    /* Mark the recursion guard so the changed-callback on
     * cl_sp_geo_deform_preset doesn't loop when we Cvar_Set numeric
     * cvars below. */
    q2px_geo_in_preset_apply = true;

    Q_snprintf(buf, sizeof(buf), "%.3f", strength);
    Cvar_Set("cl_sp_geo_deform_strength", buf);
    Q_snprintf(buf, sizeof(buf), "%.3f", tilt);
    Cvar_Set("cl_sp_geo_deform_tilt", buf);
    Q_snprintf(buf, sizeof(buf), "%.3f", noise);
    Cvar_Set("cl_sp_geo_deform_noise", buf);

    /* Preset 0 is an explicit OFF shortcut.  Non-zero preset values
     * must not auto-enable the master: users may tune the strength
     * sliders while `cl_sp_geo_deform 0` without changing the live map. */
    if (preset == 0)
        Cvar_Set("cl_sp_geo_deform", "0");

    q2px_geo_in_preset_apply = false;
}

/* S2a — generation bump + AVFX notify bridge.
 *
 * Codex S2 Q5 binding: do NOT unconditionally reset AVFX on every
 * GL_RebuildWorldSurfaces() call.  Instead, increment a geo-deform
 * generation counter on actual cvar changes and call the AVFX-side
 * `CL_AVFX_GeoDeformChanged()` once per generation transition.
 * That client function debounces on its own to avoid duplicate
 * resets if the same generation is reported twice (e.g. preset 0
 * selection triggers preset callback → forces master 0 → master
 * callback fires too).
 *
 * `q2px_geo_notify_avfx` is a one-line wrapper that bumps the
 * generation and asks AVFX to reset.  AVFX's own debounce check
 * makes the helper safe to call multiple times in a row. */
extern void CL_AVFX_GeoDeformChanged(const char *reason, uint32_t generation);

static void q2px_geo_notify_avfx(const char *reason)
{
    q2px_geo_state.generation++;
    q2px_geo_state.avfx_reset_count++;
    CL_AVFX_GeoDeformChanged(reason ? reason : "geo_change",
                              q2px_geo_state.generation);
}

static void Q2PX_SpGeoDeform_PresetChanged(cvar_t *self)
{
    if (q2px_geo_in_preset_apply)
        return;   /* avoid re-entry from our own Cvar_Set calls */
    Q2PX_SpGeoDeform_ApplyPreset(self->integer);

    /* S2a — bump generation + notify AVFX before the world rebuild
     * so AVFX caches invalidate first, then the new bake fires under
     * a fresh generation. */
    q2px_geo_notify_avfx("preset_changed");

    /* S1.1 hotfix — auto-rebuild when preset changes so the new
     * preset values take effect immediately.  Cheap (~few ms per
     * verify output) and matches PO mental model that preset
     * selection IS the apply. */
    if (gl_static.world.cache)
        GL_RebuildWorldSurfaces();
}

static void Q2PX_SpGeoDeform_ParamsChanged(cvar_t *self)
{
    (void)self;

    if (q2px_geo_in_preset_apply)
        return;   /* preset callback owns the single rebuild */

    q2px_geo_notify_avfx("params_changed");

    if (gl_static.world.cache)
        GL_RebuildWorldSurfaces();
}

static void Q2PX_SpGeoRound_ParamsChanged(cvar_t *self)
{
    Q2PX_SpGeoDeform_ParamsChanged(self);
}

static void Q2PX_SpGeoDeform_MasterChanged(cvar_t *self)
{
    (void)self;

    /* S2a — bump generation + notify AVFX so on-master-off the
     * AVFX-side visual-anchor caches drop their adjusted positions
     * and on-master-on the next AVFX frame samples a fresh state. */
    q2px_geo_notify_avfx("master_changed");

    /* S1.1 hotfix — toggling cl_sp_geo_deform 0/1 auto-rebuilds so
     * the disabled state actually clears the deformed VBO without
     * the user needing to remember sp_geo_deform_apply. */
    if (gl_static.world.cache)
        GL_RebuildWorldSurfaces();
}

static void Q2PX_SpGeoDeform_AvfxSyncChanged(cvar_t *self)
{
    (void)self;

    /* S2a — toggling cl_sp_geo_deform_avfx_sync invalidates AVFX
     * visual-anchor caches but does NOT require a world VBO rebuild
     * (the renderer-side bake is independent of AVFX sync state).
     * Cheaper than a full geometry rebuild. */
    q2px_geo_notify_avfx("avfx_sync_changed");
}

/* ---------------- commands ---------------- */

static const char *q2px_geo_gate_string(q2px_geo_gate_t r)
{
    switch (r) {
    case Q2PX_GEO_GATE_ACTIVE:                       return "active";
    case Q2PX_GEO_GATE_DISABLED_CVAR:                return "disabled (cl_sp_geo_deform 0)";
    case Q2PX_GEO_GATE_DISABLED_PRESET_ZERO_PARAMS:  return "disabled (all params zero)";
    case Q2PX_GEO_GATE_NOT_IN_LEVEL:                 return "no active level";
    case Q2PX_GEO_GATE_DEMO_PLAYBACK:                return "demo playback (S1 gate)";
    case Q2PX_GEO_GATE_MULTIPLAYER:                  return "multiplayer (maxclients > 1)";
    }
    return "?";
}

static const char *q2px_geo_preset_name(int p)
{
    static char dynamic_name[32];

    switch (p) {
    case 0: return "none";
    case 1: return "subtle";
    case 2: return "uneven";
    case 3: return "old base / rough";
    case 4: return "random subtle";
    default:
        if (p > Q2PX_GEO_PRESET_MAX)
            p = Q2PX_GEO_PRESET_MAX;
        Q_snprintf(dynamic_name, sizeof(dynamic_name),
                   "impact scale %d/100", p);
        return dynamic_name;
    }
}

static void Q2PX_SpGeoDeform_Info_f(void)
{
    const bool verify = Cmd_Argc() >= 2 &&
                         !Q_stricmp(Cmd_Argv(1), "verify");

    /* Sync state derived from gate + cvar.  `requested` is the
     * raw cvar; `effective` is what AdjustVisualPoint will actually
     * apply (gate must be open AND active state from the last build
     * must be true). */
    int sync_requested = cl_sp_geo_deform_avfx_sync
                          ? cl_sp_geo_deform_avfx_sync->integer : 0;
    bool sync_effective = q2px_geo_state.active && sync_requested;

    Com_Printf("--- SP Geometry Info ---\n");
    Com_Printf("master:           %d (%s)\n",
               cl_sp_geo_deform ? cl_sp_geo_deform->integer : 0,
               q2px_geo_gate_string(q2px_geo_state.gate_reason));
    Com_Printf("preset:           %d (%s)\n",
               cl_sp_geo_deform_preset ? cl_sp_geo_deform_preset->integer : 0,
               q2px_geo_preset_name(cl_sp_geo_deform_preset
                                     ? cl_sp_geo_deform_preset->integer
                                     : 0));
    Com_Printf("seed:             %d\n",
               cl_sp_geo_deform_seed ? cl_sp_geo_deform_seed->integer : 0);
    Com_Printf("strength:         %.3f wu (clamp %.1f)\n",
               cl_sp_geo_deform_strength ? cl_sp_geo_deform_strength->value : 0,
               Q2PX_GEO_STRENGTH_MAX);
    Com_Printf("tilt:             %.3f deg (clamp %.1f)\n",
               cl_sp_geo_deform_tilt ? cl_sp_geo_deform_tilt->value : 0,
               Q2PX_GEO_TILT_MAX_DEG);
    Com_Printf("noise:            %.3f (clamp %.1f)\n",
               cl_sp_geo_deform_noise ? cl_sp_geo_deform_noise->value : 0,
               Q2PX_GEO_NOISE_MAX);
    Com_Printf("avfx sync:        requested=%d effective=%s\n",
               sync_requested, sync_effective ? "yes" : "no");
    Com_Printf("                  (visual AVFX overlays follow the changed surface;"
               " safety checks stay in original map space)\n");

    Com_Printf("\n");
    Com_Printf("map:              %s\n",
               q2px_geo_state.mapname[0] ? q2px_geo_state.mapname : "<none>");
    Com_Printf("renderer path:    %s\n",
               q2px_geo_state.active ? "baked (map-load CPU bake)"
                                      : "disabled / vanilla");
    Com_Printf("generation:       %u (avfx reset_count=%u)\n",
               q2px_geo_state.generation,
               q2px_geo_state.avfx_reset_count);
    Com_Printf("water planes:     %d liquid footprints collected this build\n",
               q2px_geo_state.water_plane_count);
    Com_Printf("last build:       deformed_faces=%d deformed_verts=%d "
               "rebuild_ms=%d\n",
               q2px_geo_state.deformed_faces,
               q2px_geo_state.deformed_verts,
               q2px_geo_state.last_rebuild_ms);
    Com_Printf("                  skipped_warp_faces=%d "
               "skipped_warp_verts=%d\n",
               q2px_geo_state.skipped_warp_faces,
               q2px_geo_state.skipped_warp_verts);
    Com_Printf("                  attenuated_liquid_adjacent_verts=%d "
               "(footprint guard, %.0f wu XY margin, %.0f wu rim slab)\n",
               q2px_geo_state.attenuated_liquid_adjacent_verts,
               Q2PX_GEO_LIQUID_FOOTPRINT_MARGIN_WU,
               Q2PX_GEO_LIQUID_SLAB_WU);
    Com_Printf("edge rounding:    requested=%d active=%s amount=%.1f radius=%.1f "
               "segments=%d angle>=%.1f deg\n",
               cl_sp_geo_round_edges ? cl_sp_geo_round_edges->integer : 0,
               Q2PX_SpGeoRound_BuildActive() ? "yes" : "no",
               Q2PX_SpGeoRound_Amount01() * 100.0f,
               Q2PX_SpGeoRound_Radius(),
               Q2PX_SpGeoRound_Segments(),
               q2px_geo_round_angle_threshold_deg());
    Com_Printf("                  candidates: faces=%d vertical_entries=%d "
               "line_groups=%d raw_pairs=%d overlap_pairs=%d "
               "valid_edges=%d prepared_edges=%d safe_edges=%d\n",
               q2px_geo_state.round_candidate_faces,
               q2px_geo_state.round_vertical_entries,
               q2px_geo_state.round_line_groups,
               q2px_geo_state.round_raw_pairs,
               q2px_geo_state.round_overlap_pairs,
               q2px_geo_state.round_valid_edges,
               q2px_geo_state.round_prepared_edges,
               q2px_geo_state.round_safe_edges);
    Com_Printf("                  clipping: attempts=%d clipped=%d "
               "clip_fail=%d basic_fail=%d lm_fail=%d\n",
               q2px_geo_state.round_clip_attempts,
               q2px_geo_state.round_clip_success,
               q2px_geo_state.round_clip_fail,
               q2px_geo_state.round_basic_fail,
               q2px_geo_state.round_lm_fail);
    Com_Printf("                  emitted: rounded_edges=%d rounded_verts=%d\n",
               q2px_geo_state.rounded_edges,
               q2px_geo_state.rounded_verts);
    Com_Printf("avfx anchors:     adjusted_visual_anchors_last_batch=%d "
               "(visual overlay anchor sync)\n",
               q2px_geo_state.adjusted_visual_anchors);

    if (verify) {
        Com_Printf("\n");
        Com_Printf("verify:\n");
        Com_Printf("  S1 disabled-state contract: when cl_sp_geo_deform 0,\n"
                    "  build_surface_poly() skips the deform call entirely\n"
                    "  (bool gate q2px_geo_deform_build_active == false),\n"
                    "  so the world vertex buffer is byte-identical to\n"
                    "  a vanilla build.  The previous build's\n"
                    "  deformed_verts counter is the audit: it must be 0\n"
                    "  whenever the master cvar was off at apply time.\n");
        Com_Printf("  last deformed_verts: %d %s\n",
                   q2px_geo_state.deformed_verts,
                   (q2px_geo_state.deformed_verts == 0)
                     ? "(OK — vanilla bake)"
                     : "(deformation was active last build)");
    }
    Com_Printf("---------------------------------------------------\n");

}

static void Q2PX_SpGeoDeform_Apply_f(void)
{
    if (!gl_static.world.cache) {
        Com_Printf("sp_geo_deform_apply: no world loaded.\n");
        return;
    }

    q2px_geo_gate_t reason;
    bool gate_open = q2px_geo_gate_check(&reason);
    const char *gate_text = q2px_geo_gate_string(reason);

    /* Allow apply when gate is closed too — the user explicitly wants
     * the world rebuilt (possibly to RETURN to vanilla after a previous
     * deformed build).  Just print what gate state we're rebuilding
     * under. */
    if (!gate_open) {
        Com_Printf("sp_geo_deform_apply: gate %s; rebuilding world surfaces "
                    "in vanilla state.\n", gate_text);
    } else {
        Com_Printf("sp_geo_deform_apply: rebuilding world surfaces (gate %s, "
                    "preset %d, seed %d, strength %.2f, tilt %.2f, noise %.2f).\n",
                    gate_text,
                    cl_sp_geo_deform_preset->integer,
                    cl_sp_geo_deform_seed->integer,
                    cl_sp_geo_deform_strength->value,
                    cl_sp_geo_deform_tilt->value,
                    cl_sp_geo_deform_noise->value);
    }

    /* Lightweight rebuild — see Codex Q2 = option (i).  Mirrors the
     * gl_fullbright / gl_vertexlight path in GL_RebuildLighting. */
    const unsigned start = Sys_Milliseconds();
    GL_RebuildWorldSurfaces();
    q2px_geo_state.last_rebuild_ms = (int)(Sys_Milliseconds() - start);

    Com_Printf("sp_geo_deform_apply: rebuild took %d ms; "
                "deformed_faces=%d deformed_verts=%d\n",
                q2px_geo_state.last_rebuild_ms,
                q2px_geo_state.deformed_faces,
                q2px_geo_state.deformed_verts);
}

/* ---------------- registration ---------------- */

void Q2PX_SpGeoDeform_Register(void)
{
    /* User-facing cvars.  CVAR_ARCHIVE + CVAR_Q2PROXCFG_GLOBAL so
     * they save into baseq2/q2pro-x/q2pro-x.cfg and persist across
     * mods like the rest of the SP-mutator family. */
    cl_sp_geo_deform = Cvar_Get("cl_sp_geo_deform", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_preset = Cvar_Get("cl_sp_geo_deform_preset", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_seed = Cvar_Get("cl_sp_geo_deform_seed", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_strength = Cvar_Get("cl_sp_geo_deform_strength", "1.0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_tilt = Cvar_Get("cl_sp_geo_deform_tilt", "0.3",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_noise = Cvar_Get("cl_sp_geo_deform_noise", "0.2",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_deform_avfx_sync = Cvar_Get("cl_sp_geo_deform_avfx_sync", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_round_edges = Cvar_Get("cl_sp_geo_round_edges", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_round_edges_amount = Cvar_Get("cl_sp_geo_round_edges_amount", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_round_edges_radius = Cvar_Get("cl_sp_geo_round_edges_radius", "8",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_round_edges_segments = Cvar_Get("cl_sp_geo_round_edges_segments", "3",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_geo_round_edges_angle_threshold = Cvar_Get("cl_sp_geo_round_edges_angle_threshold", "30",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    cl_sp_geo_deform_preset->changed    = Q2PX_SpGeoDeform_PresetChanged;
    cl_sp_geo_deform->changed           = Q2PX_SpGeoDeform_MasterChanged;
    cl_sp_geo_deform_seed->changed      = Q2PX_SpGeoDeform_ParamsChanged;
    cl_sp_geo_deform_strength->changed  = Q2PX_SpGeoDeform_ParamsChanged;
    cl_sp_geo_deform_tilt->changed      = Q2PX_SpGeoDeform_ParamsChanged;
    cl_sp_geo_deform_noise->changed     = Q2PX_SpGeoDeform_ParamsChanged;
    cl_sp_geo_deform_avfx_sync->changed = Q2PX_SpGeoDeform_AvfxSyncChanged;
    cl_sp_geo_round_edges->changed      = Q2PX_SpGeoRound_ParamsChanged;
    cl_sp_geo_round_edges_amount->changed = Q2PX_SpGeoRound_ParamsChanged;
    cl_sp_geo_round_edges_radius->changed = Q2PX_SpGeoRound_ParamsChanged;
    cl_sp_geo_round_edges_segments->changed = Q2PX_SpGeoRound_ParamsChanged;
    cl_sp_geo_round_edges_angle_threshold->changed = Q2PX_SpGeoRound_ParamsChanged;

    Cmd_AddCommand("sp_geo_deform_info", Q2PX_SpGeoDeform_Info_f);
    Cmd_AddCommand("sp_geo_deform_apply", Q2PX_SpGeoDeform_Apply_f);

    /* Initial gate snapshot for sp_geo_deform_info before any map
     * load. */
    q2px_geo_gate_t reason;
    q2px_geo_gate_check(&reason);
    q2px_geo_state.gate_reason = reason;
    q2px_geo_deform_build_active = false;
}

void Q2PX_SpGeoDeform_Unregister(void)
{
    Cmd_RemoveCommand("sp_geo_deform_info");
    Cmd_RemoveCommand("sp_geo_deform_apply");
}
