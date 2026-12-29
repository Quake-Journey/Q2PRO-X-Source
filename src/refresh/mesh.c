/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "gl.h"
#include "avfx_contact.h"
#include "../client/avfx.h"
#include "../client/avfx_contact_preset.h"
#include "../client/avfx_black_hole_consumption.h"
#include "../client/avfx_jobs.h"
#include "../client/avfx_surface_field.h"
#include "avfx_black_hole_surface_lift.h"
#include "avfx_mirror_surfaces.h"
#include "avfx_surface_volumes.h"
#include "item_pose.h"
#include "vis_highlight_composer.h"
#include "common/cmodel.h"  /* Q2PRO-X 1.4 — CM_BoxTrace for gl_shadows_light_occlusion */
#include "common/q2prox_liquid_reflection.h"
#include "refresh/q2prox_bsp_tess.h"

#include <float.h>

typedef enum {
    SHADOW_NO,
    SHADOW_YES,
    SHADOW_ONLY
} drawshadow_t;

static unsigned         oldframenum;
static unsigned         newframenum;
static float            frontlerp;
static float            backlerp;
static vec3_t           origin;
static vec3_t           oldscale;
static vec3_t           newscale;
static vec3_t           translate;
static vec_t            shellscale;
static vec4_t           color;
static glStateBits_t    meshbits;
static GLuint           buffer;
static GLuint           index_buffer;
static vec3_t           part_bounds_min;
static vec3_t           part_bounds_inv;

static vec3_t   shadedir;
/* Item animation: inverse-transpose scale of the drawn pickup's squash
 * (w = 1 when active); every normal that shades or pushes a shell goes
 * through it, so a squashed pickup keeps its light and shell thickness. */
static vec4_t   item_nscale;
static bool     dotshading;

static float    celscale;
static bool     alias_cel_deferred;
static bool     alias_cel_only;
static float    shadowalpha;
static float    shadowradius;
static float    aliasradius;

/* Q2PRO-X 2026-04-26 perf: counters for the visibility-highlight overlay
 * draw path.  Surfaced via the `vis_perf` console command (defined in
 * src/client/vis_items.c) and reset by `vis_perf_reset`.  Declared up
 * here at file scope so functions earlier in the file (draw_alias_mesh)
 * can reference them. */
unsigned r_vis_combined_drawn;          /* RF_VIS_COMBINED entities that took two-pass path */
unsigned r_vis_combined_fallback;       /* combined entities that failed validation */
unsigned r_vis_overlay_seen;            /* GL_DrawAliasModel entries for overlays */
unsigned r_vis_overlay_culled;          /* CULL_OUT short-circuited an overlay */
unsigned r_vis_overlay_draw_calls;      /* qglDrawElements calls actually issued for overlays */
unsigned r_vis_overlay_noop_skipped;    /* draws skipped under r_vis_overlay_debug_mode 1 */

/* Q2PRO-X 2026-05-15 perf — RF_VIS_EMIT_COMBINED counters.  Used to
 * prove the brightness>1 additive pair is no longer submitted as two
 * separate entities for the accepted shell+tint legacy path; instead
 * it runs as PASS 3 + PASS 4 inside the same RF_VIS_COMBINED setup. */
unsigned r_vis_emit_combined_drawn;         /* RF_VIS_EMIT_COMBINED entries that ran both emit sub-passes */
unsigned r_vis_emit_combined_shell_passes;  /* additive PASS 3 firings */
unsigned r_vis_emit_combined_tint_passes;   /* additive PASS 4 firings */
unsigned r_vis_emit_combined_fallback;      /* validation failed — emit sub-passes skipped */

/* Q2PRO-X 2026-05-15 P2A perf — premultiplied-over fusion counters.
 * Prove that the combined+emit_combined 4-pass path collapsed to
 * 2 fused passes per item when guards passed.  When fusion is on but
 * a guard rejects (alpha sum > 1, validation, etc.), `_skipped`
 * increments and the path falls back to the legacy 4-pass route. */
unsigned r_vis_fused_drawn;          /* entries that ran the 2-pass fused path */
unsigned r_vis_fused_shell_passes;   /* fused shell PASS 1f firings */
unsigned r_vis_fused_tint_passes;    /* fused tint  PASS 2f firings */
unsigned r_vis_fused_skipped_alpha;  /* alpha-sum guard rejected fusion (saturation risk) */
unsigned r_vis_fused_skipped_cvar;   /* r_vis_overlay_quality_fuse 0 — fusion disabled by cvar */
unsigned r_vis_plan_contract_failures; /* semantic operation omitted/duplicated */

unsigned r_avfx_puddle_model_reflect_entries;
unsigned r_avfx_puddle_model_reflect_candidates;
unsigned r_avfx_puddle_model_reflect_allowed;
unsigned r_avfx_puddle_model_reflect_puddles;
unsigned r_avfx_puddle_model_reflect_setup;
unsigned r_avfx_puddle_model_reflect_stencil;
unsigned r_avfx_puddle_model_reflect_draws;
int r_avfx_ship_reflect_draws;   /* AVFX sky-object (RF_AVFX_SKY_CROSS) mirror draws — cl_avfx_info "ship_dr". */
unsigned r_avfx_ship_reflect_setup_us;
unsigned r_avfx_ship_reflect_mask_us;
unsigned r_avfx_ship_reflect_draw_us;
unsigned r_avfx_ship_reflect_clear_us;
unsigned r_avfx_ship_reflect_sky_traces;
unsigned r_avfx_ship_reflect_sky_queries;
unsigned r_avfx_ship_reflect_query_cache_hits;
unsigned r_avfx_ship_reflect_query_cache_builds;
unsigned r_avfx_ship_reflect_query_cache_stale_hits;
unsigned r_avfx_ship_reflect_batch_participants;
unsigned r_avfx_ship_reflect_batch_wall_us;
unsigned r_avfx_ordinary_reflect_cache_hits;
unsigned r_avfx_ordinary_reflect_cache_builds;
unsigned r_avfx_reflect_prepare_us;
unsigned r_avfx_reflect_setup_us;
unsigned r_avfx_reflect_mask_us;
unsigned r_avfx_reflect_rebind_us;
unsigned r_avfx_reflect_draw_us;
unsigned r_avfx_reflect_clear_us;
unsigned r_avfx_sky_vis_persistent_hits;
unsigned r_avfx_sky_vis_persistent_misses;
unsigned r_avfx_ship_reflect_context_hits;
/* TZ 2026-06-26 (phase 2) — BSP water model-reflection diagnostics (cl_avfx_info).
 * faces = water faces collected this run; setup = models that found a water body;
 * draws = water mirror draws.  Separate from the puddle counters so the water
 * pass can be confirmed independently of an enabled puddle pass. */
unsigned r_avfx_water_model_reflect_faces;
unsigned r_avfx_water_model_reflect_setup;
unsigned r_avfx_water_model_reflect_draws;
unsigned r_avfx_water_mask_cache_hits;
unsigned r_avfx_water_mask_cache_builds;
unsigned r_avfx_water_mask_cache_fallbacks;
unsigned r_avfx_water_quality_mask_faces;
unsigned r_avfx_water_quality_mask_skipped;
/* TZ 2026-06-24 (SSR/reflection §132-148) — model reflections culled by the
 * distance LOD (cl_avfx_render_lod 1) before the mirror draw.  Always 0 when
 * cl_avfx_render_lod is off. */
unsigned r_avfx_reflect_lod_culled;

static drawshadow_t drawshadow;
static mat4_t       m_shadow_view;
static mat4_t       m_shadow_model;     // fog hack
static mat4_t       m_puddle_reflect_view;
static mat4_t       m_puddle_reflect_model;
static const r_avfx_overlay_t *m_puddle_reflect_overlay;
static vec3_t       m_puddle_reflect_mask_origin;
static vec3_t       m_puddle_reflect_mask_normal;
static vec3_t       m_puddle_reflect_mask_axis_u;
static vec3_t       m_puddle_reflect_mask_axis_v;
static float        m_puddle_reflect_mask_radius;
static const mface_t *m_puddle_reflect_contact_surf;
static bool         m_puddle_reflect_planet_anchor_open;
static int          m_puddle_reflect_planet_body_mask;
static bool         q2prox_celestial_receiver_planet_gate;
static bool         q2prox_celestial_puddle_anchor_valid;
static vec3_t       q2prox_celestial_puddle_anchor_origin;
static vec3_t       q2prox_celestial_puddle_anchor_normal;
static bool         q2prox_celestial_water_anchor_valid;
static vec3_t       q2prox_celestial_water_anchor_origin;
static vec3_t       q2prox_celestial_water_anchor_normal;

typedef bool (*q2prox_puddle_reflect_rebind_t)(void *ctx);
typedef bool (*q2prox_cel_shell_rebind_t)(void *ctx, bool shell);

#define Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS 64
static bool q2prox_puddle_reflect_late_replay;
static bool q2prox_reflect_scissor_owned;
static unsigned q2prox_reflect_stencil_tag_index;
static GLuint q2prox_reflect_stencil_tag;
static bool q2prox_reflect_stencil_tags_active;
static r_avfx_overlay_t q2prox_puddle_reflect_receivers[Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
static float q2prox_puddle_reflect_receiver_scores[Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
static int q2prox_puddle_reflect_receiver_count;

/* TZ 2026-06-26 (phase 2) — BSP WATER model reflections.  Visible water faces are
 * collected per frame during world traversal (GL_AddSolidFace / GL_AddAlphaFace)
 * so BOTH opaque (q2dm1, drawn inline) and transparent (base1, alpha-queued)
 * water faces are known before the deferred water-reflection pass, which runs at
 * the SAME world-depth slot as the puddle pass (after the SSR snapshot, before
 * opaque alias entities).  The receiver is the actual visible water polygon
 * (depth-tested → no wallhack), not a transient wet stamp. */
#define Q2PROX_WATER_REFLECT_MAX_FACES 512
typedef struct {
    const mface_t *face;
    vec3_t         normal;   /* up-corrected face plane normal */
    float          dist;     /* plane const: normal·x = dist */
    vec3_t         center;   /* cached once during the forward world walk */
    float          view_dist2;
} q2prox_water_reflect_face_t;
static q2prox_water_reflect_face_t q2prox_water_reflect_faces[Q2PROX_WATER_REFLECT_MAX_FACES];
static int    q2prox_water_reflect_face_count;
static bool   q2prox_water_reflect_want;       /* CL_AVFX_WaterModelReflectWanted, set at BeginFrame */
static bool   q2prox_reflect_water_mode;       /* true while the water replay pass runs */
static bool   q2prox_reflect_contact_mode;     /* blood-sheet receiver replay */
static float  m_puddle_reflect_water_dist;     /* chosen water body plane const */
static vec3_t m_puddle_reflect_water_normal;   /* chosen water body plane normal */

/* Codex 2026-07-10 (#4) — SKY-OBJECT water reflection filtering.  When reflecting a
 * sky object (ship / meteor / comet) into water, the coplanar-face emit must stamp
 * ONLY the faces that actually see the open sky, else a covered pool at the same
 * height leaks the sky object through its ceiling.  Ordinary indoor MODEL
 * reflections (items/actors) leave sky_mode false and are camera-occlusion tested
 * per model instead, so their look is unchanged. */
static bool   m_puddle_reflect_water_sky_mode;
static vec3_t m_puddle_reflect_water_sky_dir;  /* specific sky-object dir (ship); {0,0,0} = generic zenith fan */

/* The visible BSP-water receiver is invariant for consecutive reflected meshes
 * that select the same water plane and sky-visibility mode.  Keep only the
 * latest exact key: reusing multiple overlapping stencil-value masks would be
 * incorrect because a later stamp replaces the earlier value in overlap.  The
 * latest-key cache is enough for the contiguous AVFX ship block (and multi-mesh
 * models) while preserving the accepted draw order and overlap semantics. */
typedef struct {
    bool valid;
    bool sky_mode;
    vec3_t normal;
    vec3_t sky_dir;
    float dist;
    GLuint stencil_tag;
} q2prox_water_mask_cache_t;

static q2prox_water_mask_cache_t q2prox_water_mask_cache;

/* Codex/PO 2026-07-10 — the PUDDLE twin of the water sky filter.  A puddle overlay
 * is a SINGLE un-subdivided fan (no per-face granularity), so admitting it on one
 * centre sky trace and then stamping the whole fan let a large puddle straddling a
 * sky/covered boundary reflect a ship/meteor/comet under a solid ceiling.  In
 * sky-object mode the fan stamp is subdivided and only sky-seeing sub-cells are
 * emitted.  The reflected direction reuses m_puddle_reflect_water_sky_dir (ship =
 * contact->ship; meteors/comets = {0} = generic zenith).  Off for item/actor
 * reflections (their look is unchanged). */
static bool   m_puddle_reflect_puddle_sky_mode;

static void q2prox_reset_ship_reflection_batch(void);
static void q2prox_prepare_ship_reflection_batch(void);
static void q2prox_prepare_ship_water_reflection_mask(void);
static bool q2prox_puddle_reflect_sees_sky(const vec3_t origin,
                                            const vec3_t normal);

/* Sky-ship BSP-water visibility is invariant across ships in one replay: each
 * ship origin is projected onto the selected water plane, so the tested vector
 * is the same plane normal.  Keep the exact per-cell mask geometry once per
 * frame instead of repeating all BSP traces for every ship mesh. */
static bool    q2prox_ship_water_mask_ready;
static int     q2prox_ship_water_mask_face;
static vec3_t  q2prox_ship_water_mask_normal;
static vec3_t  q2prox_ship_water_mask_dir;
static float   q2prox_ship_water_mask_dist;
static int     q2prox_ship_water_mask_geometry_count;
static GLfloat q2prox_ship_water_mask_geometry[TESS_MAX_VERTICES * 6];

/* Stamp and un-stamp must use identical receiver geometry, but alias rendering
 * reuses tess.vertices between them.  Preserve the emitted mask so the clear
 * half does not repeat the sky object's 6x6 BSP visibility traces. */
static GLfloat q2prox_reflect_mask_geometry[6 * TESS_MAX_VERTICES];
static int     q2prox_reflect_mask_geometry_count;
static bool    q2prox_reflect_mask_geometry_water;
static bool    q2prox_reflect_mask_geometry_valid;

/* Base model + visibility-tint companion replays have identical contact,
 * receiver and mirror transforms.  Cache those immutable per-frame results so
 * the companion does not repeat GL_LightPoint, BSP visibility, wet-field scan
 * and receiver emission. */
#define Q2PROX_ORDINARY_REFLECT_CACHE_MAX 32
typedef struct {
    bool valid;
    const model_t *model;
    vec3_t setup_origin;
    vec3_t ent_origin;
    vec3_t entaxis[3];
    float aliasradius;
    float alpha;
    mat4_t reflect_model;
    mat4_t reflect_view;
    vec3_t mask_origin;
    vec3_t mask_normal;
    vec3_t mask_axis_u;
    vec3_t mask_axis_v;
    float mask_radius;
    int geometry_count;
    GLfloat geometry[TESS_MAX_VERTICES * 6];
} q2prox_ordinary_reflect_cache_t;

static q2prox_ordinary_reflect_cache_t
    q2prox_ordinary_reflect_cache[Q2PROX_ORDINARY_REFLECT_CACHE_MAX];
static int q2prox_ordinary_reflect_cache_count;
static q2prox_ordinary_reflect_cache_t *q2prox_ordinary_reflect_cache_current;

extern const float r_avfx_overlay_fan_dirs[R_AVFX_FAN_N][2];

#define Q2PROX_STENCIL_BIT_PUDDLE_REFLECT      0x02
#define Q2PROX_STENCIL_BIT_PUDDLE_REFLECT_FACE 0x04
#define Q2PROX_STENCIL_MASK_MODEL_REFLECT_TAG   0xE0
#define Q2PROX_STENCIL_BITS_PUDDLE_REFLECT \
    (Q2PROX_STENCIL_BIT_PUDDLE_REFLECT | Q2PROX_STENCIL_BIT_PUDDLE_REFLECT_FACE)

static void q2prox_puddle_reflection_touch_frame(void)
{
    /* Intentionally cumulative for cl_avfx_info. Scripted smoke often runs
     * tiny follow-up refdefs after the main scene; per-frame counters would
     * report that last refdef instead of the gameplay frame. */
}

#if USE_MD5
static md5_joint_t  temp_skeleton[MD5_MAX_JOINTS];
#endif

/* ---------------- Q2PRO-X 2026-05-20 P2M-B alias mesh shape deformation ----------------
 *
 * Render-only mild body/proportion variation for local-SP monster
 * appearance variants.  Activated per draw when the current entity
 * carries `q2prox_monster_variant_key != 0` and at least one of the
 * shape/asym amounts > 0 (populated client-side in
 * Q2PROX_MonsterVariants_ApplyToEntity()).
 *
 * The helper is a pure function of `(variant_key, local_xyz, model
 * bounds)`, so the same anatomical mesh point always deforms the same
 * way on the same monster regardless of which animation frame is being
 * lerped — frame-to-frame stability is automatic.
 *
 * Hooks: 6 MD2 CPU tess paths + 3 MD5 CPU skel paths.  GPU lerp / GPU
 * skel paths are bypassed per-entity via `q2prox_shape_force_cpu_tess`
 * (set in `q2prox_shape_setup_for_draw()` at the top of GL_DrawAliasModel)
 * so the rest of the engine continues running the optimized GPU path
 * for non-shape entities.
 *
 * SHELL paths deform the BASE local position only, then add
 * `normal * shellscale`, so shell thickness stays uniform on a
 * deformed mesh.
 */

static uint32_t q2prox_shape_key;
static float    q2prox_shape_amount;
static float    q2prox_shape_asym_amount;
static bool     q2prox_shape_force_cpu_tess;
/* Set by the prepare/skeleton paths just before draw_alias_mesh: this draw is a
 * CPU-tess draw (positions in tess.vertices, CPU tcoords/indices) rather than a
 * GPU/VBO-offset draw. draw_alias_mesh uses it to drop the model EBO so the CPU
 * index pointer is not misread as an offset on VBO backends (win32wgl). */
static bool     q2prox_mesh_cpu_tess_draw;
static glVertexArray_t q2prox_mesh_cpu_tess_va;

static void mesh_bind_cpu_tess_arrays(glVertexArray_t va)
{
    q2prox_mesh_cpu_tess_va = va;

    /* GL_DrawAliasModel binds the model VBO before each pass.  If the last
     * draw used the same VA_MESH_* layout, the normal GL_BindArrays cache can
     * early-out and leave vertex attribs latched to that model VBO instead of
     * client tess.vertices.  Force pointer reinstall for CPU-tess draws. */
    GL_RebindArrays(va);
}

static void mesh_restore_model_buffers(void)
{
    GL_BindBuffer(GL_ARRAY_BUFFER, buffer);
    GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer);
}

/* CPU-tess meshes pass a real CPU index pointer.  The private reflection-mask
 * VAO and the model rebind both disturb ELEMENT_ARRAY_BUFFER state, so every
 * post-mask CPU rebind must re-establish the same index authority as
 * GL_DrawIndexed: EBO 0 for CLIENT_VA, or a fresh upload to the dynamic EBO. */
static void mesh_bind_cpu_tess_indices(const uint16_t *indices, int num_indices)
{
    if (gl_config.caps & QGL_CAP_CLIENT_VA) {
        GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        return;
    }

    GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl_static.index_buffer);
    if (indices && num_indices > 0) {
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER,
                      (GLsizeiptr)num_indices * sizeof(indices[0]),
                      indices, GL_STREAM_DRAW);
    }
}

static void mesh_restore_model_buffers_after_cpu_tess(void)
{
    if (!q2prox_mesh_cpu_tess_draw)
        return;

    /* CPU-tess draws temporarily bind client/dynamic array and index buffers.
     * Restore the model VBO/EBO so the next GPU-lerp mesh/pass in the same
     * GL_DrawAliasModel call can safely use VBO offsets again. */
    mesh_restore_model_buffers();
}

/* Per-draw normalization basis derived from model first-frame bounds. */
static float    q2prox_shape_z_min;
static float    q2prox_shape_z_span;
static float    q2prox_shape_x_half;
static float    q2prox_shape_y_half;
/* P2M-B.1 2026-05-20 — centroid of the model's XY bounds.  Radial scale
 * happens around (cx, cy), not around (0,0), because most Q2 monsters
 * are NOT centered on local origin (the weapon/forward axis pushes the
 * X centerline off-zero).  Scaling around (0,0) translated the body in
 * X as a side effect and made the deformation visually unclear. */
static float    q2prox_shape_cx;
static float    q2prox_shape_cy;

/* Per-draw deterministic shape parameters derived from variant_key. */
static float    q2prox_shape_torso_radial;   /* radial XY scale on torso band */
static float    q2prox_shape_head_radial;    /* radial XY scale on head band */
static float    q2prox_shape_leg_radial;     /* radial XY scale on leg band */
static float    q2prox_shape_asym_y_amp;     /* signed lean amplitude (Y per unit z01) */

/* Q2PRO-X 2026-05-20 P2M-B — same hash mixer as the client-side variant
 * key derivation in `q2prox_sp_monster_variants.c`.  Kept private here
 * since the math is one-line. */
static inline uint32_t q2prox_shape_mix(uint32_t a, uint32_t b)
{
    uint32_t h = a + b * 0x9E3779B1U;
    h ^= h >> 15;
    h *= 0x85EBCA77U;
    h ^= h >> 13;
    h *= 0xC2B2AE3DU;
    h ^= h >> 16;
    return h;
}

static inline float q2prox_shape_signed_unit(uint32_t h)
{
    const uint32_t mag = (h >> 8) & 0x00FFFFFFU;
    const float    u   = (float)mag * (1.0f / 16777216.0f);
    return (h & 1U) ? -u : u;
}

/* Compute the per-draw shape state from the current entity + model.
 * Called once at the top of GL_DrawAliasModel before any pass.  Clears
 * to inactive when shape isn't active for this entity so the per-vertex
 * helper short-circuits in one cheap branch. */
static void q2prox_shape_setup_for_draw(const model_t *model, const entity_t *ent)
{
    q2prox_shape_key             = 0;
    q2prox_shape_amount          = 0.0f;
    q2prox_shape_asym_amount     = 0.0f;
    q2prox_shape_force_cpu_tess  = false;

    if (!ent || ent->q2prox_monster_variant_key == 0)
        return;
    const float sa = ent->q2prox_monster_shape_amount;
    const float aa = ent->q2prox_monster_asym_amount;
    if (sa <= 0.0f && aa <= 0.0f)
        return;
    if (!model || model->type != MOD_ALIAS)
        return;
    if (model->numframes < 1 || !model->frames)
        return;

    /* Read first-frame bounds for region/normalization basis.  Note:
     * Q2 monsters animate within a per-frame bbox; using frame[0] keeps
     * the band weights stable across all frames of the same model. */
    const float xmin = model->frames[0].bounds[0][0];
    const float ymin = model->frames[0].bounds[0][1];
    const float zmin = model->frames[0].bounds[0][2];
    const float xmax = model->frames[0].bounds[1][0];
    const float ymax = model->frames[0].bounds[1][1];
    const float zmax = model->frames[0].bounds[1][2];

    const float zspan = zmax - zmin;
    if (zspan < 1.0f)
        return;     /* degenerate or non-character mesh */

    q2prox_shape_z_min  = zmin;
    q2prox_shape_z_span = zspan;
    /* P2M-B.1 hotfix 2026-05-20 — XY centroid + half-extents *from*
     * the centroid.  Most Q2 monsters are offset in X (forward-facing
     * weapon pushes the centerline off zero), so radial scale must
     * happen around (cx, cy), not around (0, 0). */
    q2prox_shape_cx     = (xmin + xmax) * 0.5f;
    q2prox_shape_cy     = (ymin + ymax) * 0.5f;
    q2prox_shape_x_half = (xmax - xmin) * 0.5f;
    q2prox_shape_y_half = (ymax - ymin) * 0.5f;
    if (q2prox_shape_x_half < 1.0f) q2prox_shape_x_half = 1.0f;
    if (q2prox_shape_y_half < 1.0f) q2prox_shape_y_half = 1.0f;

    q2prox_shape_key         = ent->q2prox_monster_variant_key;
    q2prox_shape_amount      = sa;
    q2prox_shape_asym_amount = aa;
    q2prox_shape_force_cpu_tess = true;

    /* Derive per-region deterministic radial scales + asymmetry direction
     * from the variant_key.
     *
     * P2M-B.1 hotfix 2026-05-20 — amplitudes bumped 2-3x from Codex Q7
     * baseline because PO smoke at strength=100/shape=25 was «почти не
     * вижу» / «тоже мало заметно».  Codex Q7 magnitudes were a starting
     * guideline; PO eyes are the binding signal.  New amplitudes:
     *   torso ±0.45 * shape_amount  (was ±0.20)
     *   head  ±0.55 * shape_amount  (was ±0.28)
     *   leg   ±0.35 * shape_amount  (was ±0.14)
     *   asym  ±0.30 * asym_amount   (was ±0.10) — scaled by x_half
     * Clamp widened 0.50..1.50 → 0.40..1.70 so strong settings can reach
     * obvious-but-still-bounded territory. */
    const uint32_t k = ent->q2prox_monster_variant_key;
    const float u_torso = q2prox_shape_signed_unit(q2prox_shape_mix(k, 0x5A));
    const float u_head  = q2prox_shape_signed_unit(q2prox_shape_mix(k, 0x5B));
    const float u_leg   = q2prox_shape_signed_unit(q2prox_shape_mix(k, 0x5C));
    const float u_asym  = q2prox_shape_signed_unit(q2prox_shape_mix(k, 0x5D));

    float ts = 1.0f + u_torso * 0.45f * sa;
    float hs = 1.0f + u_head  * 0.55f * sa;
    float ls = 1.0f + u_leg   * 0.35f * sa;

    if (ts < 0.40f) ts = 0.40f;
    if (hs < 0.40f) hs = 0.40f;
    if (ls < 0.40f) ls = 0.40f;
    if (ts > 1.70f) ts = 1.70f;
    if (hs > 1.70f) hs = 1.70f;
    if (ls > 1.70f) ls = 1.70f;

    q2prox_shape_torso_radial = ts;
    q2prox_shape_head_radial  = hs;
    q2prox_shape_leg_radial   = ls;

    /* Asym Y amplitude — peak Y offset (in model wu) at z01=1.  Bounded
     * to the local-radius via x_half so it can't push a vertex outside
     * a sane envelope. */
    q2prox_shape_asym_y_amp = u_asym * 0.30f * aa * q2prox_shape_x_half;
}

/* Per-vertex deformer.  Cheap when inactive (one branch on key=0).
 * Codex Q2: applied to the LERPED local position; shell paths deform
 * the base then add normal*shellscale themselves. */
static inline void q2prox_shape_deform_local(float *xyz)
{
    if (!q2prox_shape_key)
        return;

    const float z01raw = (xyz[2] - q2prox_shape_z_min) / q2prox_shape_z_span;
    const float z01    = Q_clipf(z01raw, 0.0f, 1.0f);

    /* Smooth Hermite region weights — Codex Q6 binding requires smooth
     * cross-fade, no hard z slices.  Region boundaries at 0.35 / 0.78
     * (TZ); smoothing windows ±0.075 around each boundary. */
    const float t_leg_raw  = (z01 - 0.275f) / 0.150f;
    const float t_leg      = Q_clipf(t_leg_raw, 0.0f, 1.0f);
    const float h_leg_off  = t_leg * t_leg * (3.0f - 2.0f * t_leg);
    const float w_leg      = 1.0f - h_leg_off;                  /* 1 below band, 0 above */

    const float t_head_raw = (z01 - 0.705f) / 0.150f;
    const float t_head     = Q_clipf(t_head_raw, 0.0f, 1.0f);
    const float w_head     = t_head * t_head * (3.0f - 2.0f * t_head);

    float w_torso = 1.0f - w_leg - w_head;
    if (w_torso < 0.0f) w_torso = 0.0f;

    const float radial = w_leg   * q2prox_shape_leg_radial
                       + w_torso * q2prox_shape_torso_radial
                       + w_head  * q2prox_shape_head_radial;

    /* P2M-B.1 hotfix 2026-05-20 — radial scale around the body's XY
     * centroid, not around (0,0).  Q2 monsters are NOT centered in X
     * (forward-facing weapon offsets the local origin), and scaling
     * around the wrong point translated the body sideways rather than
     * widening/narrowing it.  PO smoke caught this as "barely visible". */
    xyz[0] = q2prox_shape_cx + (xyz[0] - q2prox_shape_cx) * radial;
    xyz[1] = q2prox_shape_cy + (xyz[1] - q2prox_shape_cy) * radial;

    /* Asymmetric lean: small signed Y offset scaling with z01 (no
     * displacement at feet, max at head).  Codex Q4 "side-dependent
     * offset" + Q5 "no Z change" constraints satisfied. */
    if (q2prox_shape_asym_y_amp != 0.0f)
        xyz[1] += q2prox_shape_asym_y_amp * z01;
}

/* ---------------- end P2M-B helper block ---------------- */

static bool fullbright_held_weapon(const entity_t *ent)
{
    return ent && ent->bloom_category == BLOOM_PLAYER_WEAPON
        && (ent->flags & RF_VIS_TINT) && !(ent->flags & RF_VIS_SHELL)
        && (ent->vis_part_bits & 1u);
}

static void setup_dotshading(void)
{
    float cp, cy, sp, sy;
    vec_t yaw;

    dotshading = false;

    if (!gl_dotshading->integer || fullbright_held_weapon(glr.ent))
        return;

    if (glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL | RF_TRACKER))
        return;

    if (drawshadow == SHADOW_ONLY)
        return;

    dotshading = true;

    // matches the anormtab.h precalculations
    yaw = -DEG2RAD(glr.ent->angles[YAW]);
    cy = cosf(yaw);
    sy = sinf(yaw);
    cp = cosf(-M_PIf / 4);
    sp = sinf(-M_PIf / 4);
    shadedir[0] = cp * cy;
    shadedir[1] = cp * sy;
    shadedir[2] = -sp;
}

static inline vec_t shadedot(const vec3_t normal)
{
    vec_t d;

    if (item_nscale[3]) {
        vec3_t n = { normal[0] * item_nscale[0], normal[1] * item_nscale[1],
                     normal[2] * item_nscale[2] };
        VectorNormalize(n);
        d = DotProduct(n, shadedir);
    } else {
        d = DotProduct(normal, shadedir);
    }

    // matches the anormtab.h precalculations
    if (d < 0)
        d *= 0.3f;

    return d + 1;
}

/* Shell offset along the squashed surface's normal with the ordinary world
 * thickness: D^-1 * normalize(D^-1 * n) in model space. */
static inline void item_shell_normal(vec3_t n)
{
    if (!item_nscale[3])
        return;
    n[0] *= item_nscale[0];
    n[1] *= item_nscale[1];
    n[2] *= item_nscale[2];
    VectorNormalize(n);
    n[0] *= item_nscale[0];
    n[1] *= item_nscale[1];
    n[2] *= item_nscale[2];
}

static inline vec_t *get_static_normal(vec3_t normal, const maliasvert_t *vert)
{
    unsigned lat = vert->norm[0];
    unsigned lng = vert->norm[1];

    normal[0] = TAB_SIN(lat) * TAB_COS(lng);
    normal[1] = TAB_SIN(lat) * TAB_SIN(lng);
    normal[2] = TAB_COS(lat);

    return normal;
}

/* TZ 2026-06-01 — CPU part-tint tess functions (defined later, near
 * mesh_draw_all); forward-declared so the pass-setup helper can reference
 * them. */
static void tess_static_part(const maliasmesh_t *mesh);
static void tess_lerped_part(const maliasmesh_t *mesh);
static void q2prox_part_classify_(const vec3_t np, vec4_t out);
static void q2prox_part_color_from_weights_(const float in_w[4], vec4_t out);
static q_forceinline void q2prox_part_normalize_local_(const vec3_t local, vec3_t np);

static void tess_static_shell(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_vert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    vec3_t normal;

    while (count--) {
        get_static_normal(normal, src_vert);
        item_shell_normal(normal);

        /* Q2PRO-X P2M-B: deform the BASE local vertex; shell expansion
         * is added afterwards so shell thickness stays uniform. */
        vec3_t base;
        base[0] = src_vert->pos[0] * newscale[0] + translate[0];
        base[1] = src_vert->pos[1] * newscale[1] + translate[1];
        base[2] = src_vert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = normal[0] * shellscale + base[0];
        dst_vert[1] = normal[1] * shellscale + base[1];
        dst_vert[2] = normal[2] * shellscale + base[2];
        dst_vert += 4;

        src_vert++;
    }
}

static void tess_static_shade(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_vert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    vec3_t normal;

    while (count--) {
        vec_t d = shadedot(get_static_normal(normal, src_vert));

        /* Q2PRO-X P2M-B */
        vec3_t base;
        base[0] = src_vert->pos[0] * newscale[0] + translate[0];
        base[1] = src_vert->pos[1] * newscale[1] + translate[1];
        base[2] = src_vert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        dst_vert[4] = color[0] * d;
        dst_vert[5] = color[1] * d;
        dst_vert[6] = color[2] * d;
        dst_vert[7] = color[3];
        dst_vert += VERTEX_SIZE;

        src_vert++;
    }
}

static void tess_static_plain(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_vert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;

    while (count--) {
        /* Q2PRO-X P2M-B */
        vec3_t base;
        base[0] = src_vert->pos[0] * newscale[0] + translate[0];
        base[1] = src_vert->pos[1] * newscale[1] + translate[1];
        base[2] = src_vert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        dst_vert += 4;

        src_vert++;
    }
}

static inline vec_t *get_lerped_normal(vec3_t normal,
                                       const maliasvert_t *oldvert,
                                       const maliasvert_t *newvert)
{
    vec3_t oldnorm, newnorm, tmp;
    vec_t scale;

    get_static_normal(oldnorm, oldvert);
    get_static_normal(newnorm, newvert);

    LerpVector2(oldnorm, newnorm, backlerp, frontlerp, tmp);

    // normalize result
    scale = 1.0f / VectorLength(tmp);
    VectorScale(tmp, scale, normal);

    return normal;
}

static void tess_lerped_shell(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_oldvert = &mesh->verts[oldframenum * mesh->numverts];
    const maliasvert_t *src_newvert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    vec3_t normal;

    while (count--) {
        get_lerped_normal(normal, src_oldvert, src_newvert);
        item_shell_normal(normal);

        /* Q2PRO-X P2M-B: deform the lerped base; add shell after. */
        vec3_t base;
        base[0] = src_oldvert->pos[0] * oldscale[0] +
                  src_newvert->pos[0] * newscale[0] + translate[0];
        base[1] = src_oldvert->pos[1] * oldscale[1] +
                  src_newvert->pos[1] * newscale[1] + translate[1];
        base[2] = src_oldvert->pos[2] * oldscale[2] +
                  src_newvert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = normal[0] * shellscale + base[0];
        dst_vert[1] = normal[1] * shellscale + base[1];
        dst_vert[2] = normal[2] * shellscale + base[2];
        dst_vert += 4;

        src_oldvert++;
        src_newvert++;
    }
}

static void tess_lerped_shade(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_oldvert = &mesh->verts[oldframenum * mesh->numverts];
    const maliasvert_t *src_newvert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    vec3_t normal;

    while (count--) {
        vec_t oldd = shadedot(get_static_normal(normal, src_oldvert));
        vec_t newd = shadedot(get_static_normal(normal, src_newvert));
        vec_t d = oldd * backlerp + newd * frontlerp;

        /* Q2PRO-X P2M-B */
        vec3_t base;
        base[0] = src_oldvert->pos[0] * oldscale[0] +
                  src_newvert->pos[0] * newscale[0] + translate[0];
        base[1] = src_oldvert->pos[1] * oldscale[1] +
                  src_newvert->pos[1] * newscale[1] + translate[1];
        base[2] = src_oldvert->pos[2] * oldscale[2] +
                  src_newvert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        dst_vert[4] = color[0] * d;
        dst_vert[5] = color[1] * d;
        dst_vert[6] = color[2] * d;
        dst_vert[7] = color[3];
        dst_vert += VERTEX_SIZE;

        src_oldvert++;
        src_newvert++;
    }
}

static void tess_lerped_plain(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_oldvert = &mesh->verts[oldframenum * mesh->numverts];
    const maliasvert_t *src_newvert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;

    while (count--) {
        /* Q2PRO-X P2M-B */
        vec3_t base;
        base[0] = src_oldvert->pos[0] * oldscale[0] +
                  src_newvert->pos[0] * newscale[0] + translate[0];
        base[1] = src_oldvert->pos[1] * oldscale[1] +
                  src_newvert->pos[1] * newscale[1] + translate[1];
        base[2] = src_oldvert->pos[2] * oldscale[2] +
                  src_newvert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);

        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        dst_vert += 4;

        src_oldvert++;
        src_newvert++;
    }
}

/* Q2PRO-X AVFX 2026-07-07 — celestial ships (RF_AVFX_SKY_CROSS) must NOT be
 * side-frustum culled.  The accepted celestial objects (comets / meteors) draw
 * via dedicated renderer passes that never touch the entity-cull path, so they
 * are never frustum-dropped; ships are MD2 models drawn through V_AddEntity, so
 * we reproduce that "no frustum cull" behavior here with a flag.  They live out
 * on the sky shell (~3000 wu) with a small scaled bounding sphere, so the
 * ordinary 4-plane cull (GL_CullBox / GL_CullSphere over glr.frustumPlanes[0..3])
 * drops them on a slight yaw or on fov zoom (the planes tighten with fov in
 * GL_SetupFrustum) even while they read as on-screen against open sky.  Bypass
 * the side-plane frustum cull, but still reject ships fully behind the camera so
 * we don't spend the two sky/world draw calls on invisible geometry. */
static glCullResult_t cull_avfx_sky_cross(void)
{
    vec3_t to_ent;
    VectorSubtract(origin, glr.fd.vieworg, to_ent);
    if (DotProduct(to_ent, glr.viewaxis[0]) < -aliasradius)
        return CULL_OUT;   /* fully behind the eye plane */
    return CULL_IN;
}

static glCullResult_t cull_static_model(const model_t *model)
{
    const maliasframe_t *newframe = &model->frames[newframenum];
    vec3_t bounds[2];
    glCullResult_t cull;

    if (glr.ent->flags & RF_AVFX_SKY_CROSS)
        return cull_avfx_sky_cross();

    if (glr.ent->flags & RF_WEAPONMODEL) {
        cull = CULL_IN;
    } else if (glr.entrotated) {
        cull = GL_CullSphere(origin, newframe->radius);
        if (cull == CULL_OUT) {
            c.spheresCulled++;
            return cull;
        }
        if (cull == CULL_CLIP) {
            cull = GL_CullLocalBox(origin, newframe->bounds);
            if (cull == CULL_OUT) {
                c.rotatedBoxesCulled++;
                return cull;
            }
        }
    } else {
        VectorAdd(newframe->bounds[0], origin, bounds[0]);
        VectorAdd(newframe->bounds[1], origin, bounds[1]);
        cull = GL_CullBox(bounds);
        if (cull == CULL_OUT) {
            c.boxesCulled++;
            return cull;
        }
    }

    return cull;
}

static glCullResult_t cull_lerped_model(const model_t *model)
{
    const maliasframe_t *newframe = &model->frames[newframenum];
    const maliasframe_t *oldframe = &model->frames[oldframenum];
    vec3_t bounds[2];
    glCullResult_t cull;

    if (glr.ent->flags & RF_AVFX_SKY_CROSS)
        return cull_avfx_sky_cross();

    if (glr.ent->flags & RF_WEAPONMODEL) {
        cull = CULL_IN;
    } else if (glr.entrotated) {
        cull = GL_CullSphere(origin, max(newframe->radius, oldframe->radius));
        if (cull == CULL_OUT) {
            c.spheresCulled++;
            return cull;
        }
        UnionBounds(newframe->bounds, oldframe->bounds, bounds);
        if (cull == CULL_CLIP) {
            cull = GL_CullLocalBox(origin, bounds);
            if (cull == CULL_OUT) {
                c.rotatedBoxesCulled++;
                return cull;
            }
        }
    } else {
        UnionBounds(newframe->bounds, oldframe->bounds, bounds);
        VectorAdd(bounds[0], origin, bounds[0]);
        VectorAdd(bounds[1], origin, bounds[1]);
        cull = GL_CullBox(bounds);
        if (cull == CULL_OUT) {
            c.boxesCulled++;
            return cull;
        }
    }

    return cull;
}

static void setup_frame_scale(const model_t *model)
{
    const maliasframe_t *newframe = &model->frames[newframenum];
    const maliasframe_t *oldframe = &model->frames[oldframenum];

    if (oldframenum == newframenum) {
        VectorCopy(newframe->scale, newscale);
        VectorCopy(newframe->translate, translate);
    } else {
        VectorScale(oldframe->scale, backlerp, oldscale);
        VectorScale(newframe->scale, frontlerp, newscale);

        LerpVector2(oldframe->translate, newframe->translate,
                    backlerp, frontlerp, translate);
    }
}

static void setup_part_bounds(const model_t *model)
{
    const maliasframe_t *newframe = &model->frames[newframenum];
    const maliasframe_t *oldframe = &model->frames[oldframenum];
    vec3_t bounds[2];

    if (oldframenum == newframenum) {
        VectorCopy(newframe->bounds[0], bounds[0]);
        VectorCopy(newframe->bounds[1], bounds[1]);
    } else {
        UnionBounds(newframe->bounds, oldframe->bounds, bounds);
    }

    for (int i = 0; i < 3; i++) {
        float extent = bounds[1][i] - bounds[0][i];
        part_bounds_min[i] = bounds[0][i];
        part_bounds_inv[i] = extent > 1e-6f ? 1.0f / extent : 0.0f;
    }
}

/* Intensity factor of the entity's semantic model group (neutral = 1). */
static float model_group_factor(const entity_t *ent)
{
    return ent ? GL_ModelGroupFactor(ent->model_group) : 1.0f;
}

static void setup_color(void)
{
    uint64_t flags = glr.ent->flags;
    float f, m;
    int i;

    memset(&glr.lightpoint, 0, sizeof(glr.lightpoint));

    if (flags & RF_VIS_SHELL) {
        // Visibility highlight shell: use exact RGB from entity rgba.
        // Boost saturation so shell texture doesn't wash out the color.
        color[0] = glr.ent->rgba.u8[0] / 255.0f;
        color[1] = glr.ent->rgba.u8[1] / 255.0f;
        color[2] = glr.ent->rgba.u8[2] / 255.0f;
        float max_c = max(color[0], max(color[1], color[2]));
        if (max_c > 0.01f) {
            for (int i = 0; i < 3; i++) {
                float ratio = color[i] / max_c;
                color[i] = max_c * ratio * ratio;  // square ratio → stronger saturation
            }
        }
    } else if (flags & RF_SHELL_MASK) {
        VectorClear(color);
        if (flags & RF_SHELL_LITE_GREEN)
            VectorSet(color, 0.56f, 0.93f, 0.56f);
        if (flags & RF_SHELL_HALF_DAM)
            VectorSet(color, 0.56f, 0.59f, 0.45f);
        if (flags & RF_SHELL_DOUBLE) {
            color[0] = 0.9f;
            color[1] = 0.7f;
        }
        if (flags & RF_SHELL_RED)
            color[0] = 1;
        if (flags & RF_SHELL_GREEN)
            color[1] = 1;
        if (flags & RF_SHELL_BLUE)
            color[2] = 1;
    } else if (flags & RF_ENTITY_COLOR) {
        color[0] = glr.ent->rgba.u8[0] / 255.0f;
        color[1] = glr.ent->rgba.u8[1] / 255.0f;
        color[2] = glr.ent->rgba.u8[2] / 255.0f;
    } else if (flags & RF_FULLBRIGHT) {
        VectorSet(color, 1, 1, 1);
    } else if ((flags & RF_IR_VISIBLE) && (glr.fd.rdflags & RDF_IRGOGGLES)) {
        VectorSet(color, 1, 0, 0);
    } else if (flags & RF_TRACKER) {
        VectorClear(color);
    } else {
        GL_LightPoint(origin, color);

        if (flags & RF_MINLIGHT) {
            f = VectorLength(color);
            if (!f)
                VectorSet(color, 0.1f, 0.1f, 0.1f);
            else if (f < 0.1f)
                VectorScale(color, 0.1f / f, color);
        }

        if (flags & RF_GLOW) {
            f = 0.1f * sinf(glr.fd.time * 7);
            for (i = 0; i < 3; i++) {
                m = color[i] * 0.8f;
                color[i] += f;
                if (color[i] < m)
                    color[i] = m;
            }
        }

        color[0] = Q_clipf(color[0], 0, 1);
        color[1] = Q_clipf(color[1], 0, 1);
        color[2] = Q_clipf(color[2], 0, 1);
    }

    /* gl_modulate_group_*: this model's light, once, after every decision of
     * the master/entity chain above and before the fused premultiply below.
     * Alpha is coverage, not light, and stays as selected. */
    f = model_group_factor(glr.ent);
    if (f != 1.0f)
        VectorScale(color, f, color);

    /* Fused-over deliberately removes RF_TRANSLUCENT while retaining an
     * explicit source alpha.  Alpha ownership belongs to the resolved
     * highlight operation, never to the survival of an unrelated flag. */
    if (flags & (RF_TRANSLUCENT | RF_VIS_ADDITIVE | RF_VIS_FUSED_OVER))
        color[3] = glr.ent->alpha;
    else
        color[3] = 1;

    /* Q2PRO-X 2026-05-15 P2A perf — premultiplied-over fused pass.
     *
     * RF_VIS_FUSED_OVER is set per-pass by mesh.c::GL_DrawAliasModel's
     * combined-fused branch (NOT by entity authors).  It tells
     * setup_color to emit a premultiplied source colour so the new
     * GLS_BLEND_PREMULT_OVER blend func (GL_ONE, GL_ONE_MINUS_SRC_ALPHA)
     * reproduces the legacy base+additive sum in one draw:
     *
     *   legacy 2-pass (assuming tex.a == 1, true for shell texture
     *   R_SHELLTEXTURE = TEXNUM_WHITE and for opaque item skins):
     *     base pass (SRC_ALPHA over):
     *       dst = sat_color * base_alpha + dst * (1 - base_alpha)
     *     additive pass (SRC_ALPHA add):
     *       dst' = sat_color * emit_alpha + dst
     *     sum: dst = sat_color * (base + emit) + dst_orig * (1 - base)
     *
     *   fused pass (GLS_BLEND_PREMULT_OVER):
     *     shader_output.rgb = sat_color * (base + emit)
     *     shader_output.a   = base
     *     blend: dst = src.rgb + dst * (1 - src.a)
     *          = sat_color * (base + emit) + dst * (1 - base)
     *
     *   ⇒ byte-identical.
     *
     * `base_alpha` is already in color[3] from the RF_TRANSLUCENT
     * assignment above (entity_t.alpha was set to vis_shell_alpha or
     * vis_tint_alpha by the combined-fused branch).  The matching
     * `emit_alpha` was stashed on the entity by vis_items.c — read
     * the right one per pass type. */
    if (flags & RF_VIS_FUSED_OVER) {
        float base_alpha = color[3];
        float emit_alpha = (flags & RF_VIS_SHELL)
                         ? glr.ent->vis_emit_shell_alpha
                         : glr.ent->vis_emit_tint_alpha;
        float sum_alpha  = base_alpha + emit_alpha;
        color[0] *= sum_alpha;
        color[1] *= sum_alpha;
        color[2] *= sum_alpha;
        /* color[3] stays at base_alpha for GL_ONE_MINUS_SRC_ALPHA. */
    }
}

static void setup_celshading(void)
{
    float value = Cvar_ClampValue(gl_celshading, 0, 10);

    if (value == 0 || (glr.ent->flags & (RF_TRANSLUCENT | RF_SHELL_MASK | RF_VIS_SHELL | RF_TRACKER)))
        celscale = 0;
    else
        celscale = 1.0f - Distance(origin, glr.fd.vieworg) / 700.0f;
}

/* Source identity survives override skins and reflected/combined copies.
 * Only the whole-player fill replaces skin chroma; items, shells and the
 * separately configured part-tint material retain their own colour policy. */
static bool player_skin_tint(const entity_t *ent)
{
    return ent && ent->bloom_category == BLOOM_PLAYERS
        && (ent->flags & RF_VIS_TINT)
        && !(ent->flags & (RF_VIS_SHELL | RF_VIS_PART_TINT));
}

/* Draw-local material policy, independent of the CPU/GPU mesh route.  Parts
 * already carry their authored palette; they must not inherit the ordinary
 * skin's intensity/glow treatment on the generic (ANGLE CPU-tess) path. */
static float player_highlight_material(const entity_t *ent)
{
    if ((ent && (ent->flags & RF_VIS_PART_TINT)) || fullbright_held_weapon(ent))
        return -1.0f;
    return player_skin_tint(ent) ? 1.0f : 0.0f;
}

/* gl_modulate_group_* for the contributions that do not pass through `color`
 * (setup_color): the skin glow map, unless the player-tint material already
 * multiplies it by v_color, and the luminance-normalised highlight bloom, which
 * cancels any colour scale.  One factor each, once. */
static void group_draw_scales(const entity_t *ent, float *glow, float *bloom_gain)
{
    const float f = model_group_factor(ent);

    *glow = player_highlight_material(ent) > 0.5f ? 1.0f : f;
    *bloom_gain = max(ent->vis_bloom_gain, 0.0f) * f;
}

static void uniform_mesh_color(float r, float g, float b, float a)
{
    if (gls.currentva) {
        GL_Color(r, g, b, a);
    } else {
        Vector4Set(gls.u_block.mesh.color, r, g, b, a);
        gls.u_block_dirty = true;
    }
}

static bool celshading_has_polygon_lines(void)
{
    return !gl_config.ver_es && qglPolygonMode && qglLineWidth;
}

/* GLES has neither polygon mode nor reliable wide lines. Rasterize the SAME
 * back-face triangle edges as desktop GL, with screen-pixel width. A world-space
 * inflated shell is not equivalent: it balloons near the camera and has no
 * concave edges. Input is the authoritative interpolated/skinned CPU pose. */
static void cel_flush_edges(int *count)
{
    if (!*count)
        return;
    GL_LockArrays(*count);
    qglDrawArrays(GL_TRIANGLES, 0, *count);
    GL_UnlockArrays();
    *count = 0;
}

static bool cel_clip_edge(vec4_t a, vec4_t b)
{
    /* Clip before perspective divide; crossing the near plane must not turn
     * a nearby model into a screen-filling spike. Far clipping keeps depth sane. */
    for (int plane = 0; plane < 3; plane++) {
        float da = plane == 0 ? a[3] - 0.0001f
                 : plane == 1 ? a[2] + a[3] : a[3] - a[2];
        float db = plane == 0 ? b[3] - 0.0001f
                 : plane == 1 ? b[2] + b[3] : b[3] - b[2];
        if (da < 0 && db < 0)
            return false;
        if ((da < 0) != (db < 0)) {
            float t = da / (da - db);
            for (int k = 0; k < 4; k++) {
                float v = a[k] + t * (b[k] - a[k]);
                if (da < 0) a[k] = v;
                else b[k] = v;
            }
        }
    }
    return true;
}

static bool draw_celshading_fallback_shell(const maliasmesh_t *mesh,
                                           void (*tessfunc)(const maliasmesh_t *),
                                           const uint16_t *indices,
                                           int num_indices, int num_verts,
                                           glStateBits_t normal_state,
                                           q2prox_cel_shell_rebind_t cel_rebind,
                                           void *cel_rebind_ctx)
{
    static vec4_t clip[TESS_MAX_VERTICES];
    if (celscale < 0.01f || celshading_has_polygon_lines() || !gls.currentva
        || !indices || num_verts > TESS_MAX_VERTICES)
        return false;

    const glVertexArray_t saved_va = gls.currentva;
    const int stride = saved_va == VA_MESH_SHADE ? VERTEX_SIZE : 4;
    mat4_t saved_mvp;
    memcpy(saved_mvp, gls.u_block.m_vp, sizeof(saved_mvp));
    for (int i = 0; i < num_verts; i++) {
        const float *v = tess.vertices + i * stride;
        for (int k = 0; k < 4; k++)
            clip[i][k] = saved_mvp[k] * v[0] + saved_mvp[4+k] * v[1]
                       + saved_mvp[8+k] * v[2] + saved_mvp[12+k];
    }

    GLint viewport[4], front_face;
    qglGetIntegerv(GL_VIEWPORT, viewport);
    qglGetIntegerv(GL_FRONT_FACE, &front_face);
    const float width = max(1.0f, gl_celshading->value * celscale);
    const float sx = max(1, viewport[2]) * 0.5f;
    const float sy = max(1, viewport[3]) * 0.5f;
    GL_RebindArrays(VA_MESH_FLAT);
    GL_ArrayBits(GLA_VERTEX);
    GL_BindTexture(TMU_TEXTURE, TEXNUM_BLACK);
    GL_StateBits(GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE);
    memset(gls.u_block.m_vp, 0, sizeof(mat4_t));
    for (int i = 0; i < 4; i++) gls.u_block.m_vp[i * 5] = 1;
    uniform_mesh_color(0, 0, 0, color[3] * celscale);
    gls.u_block_dirty = true;
    GL_LoadUniforms();

    int count = 0;
    for (int i = 0; i + 2 < num_indices; i += 3) {
        const float *p = clip[indices[i]], *q = clip[indices[i+1]], *r = clip[indices[i+2]];
        float area = p[0]*(q[1]*r[3]-r[1]*q[3])
                   - p[1]*(q[0]*r[3]-r[0]*q[3])
                   + p[3]*(q[0]*r[1]-r[0]*q[1]);
        if (front_face == GL_CW ? area <= 0 : area >= 0)
            continue; /* GL_FRONT culling, as in q2pro-m. */
        for (int edge = 0; edge < 3; edge++) {
            vec4_t a, b;
            Vector4Copy(clip[indices[i+edge]], a);
            Vector4Copy(clip[indices[i+(edge+1)%3]], b);
            if (!cel_clip_edge(a, b)) continue;
            for (int k = 0; k < 3; k++) { a[k] /= a[3]; b[k] /= b[3]; }
            float dx = (b[0]-a[0])*sx, dy = (b[1]-a[1])*sy;
            float length = sqrtf(dx*dx+dy*dy);
            if (length < 0.0001f) continue;
            float ox = -dy / length * width * 0.5f / sx;
            float oy =  dx / length * width * 0.5f / sy;
            if (count + 6 > TESS_MAX_VERTICES) cel_flush_edges(&count);
            const int endpoint[6] = {0,1,1,0,1,0};
            const int side[6] = {-1,-1,1,-1,1,1};
            for (int k = 0; k < 6; k++) {
                const float *v = endpoint[k] ? b : a;
                float *dst = tess.vertices + 4 * count++;
                Vector4Set(dst, v[0]+side[k]*ox, v[1]+side[k]*oy, v[2], 1);
            }
        }
    }
    cel_flush_edges(&count);

    memcpy(gls.u_block.m_vp, saved_mvp, sizeof(saved_mvp));
    gls.u_block_dirty = true;
    /* Subsequent shadows/meshes still own the original tess stream. */
    if (cel_rebind) cel_rebind(cel_rebind_ctx, false);
    else if (mesh && tessfunc) tessfunc(mesh);
    mesh_bind_cpu_tess_arrays(saved_va);
    mesh_bind_cpu_tess_indices(indices, num_indices);
    GL_StateBits(normal_state);
    uniform_mesh_color(color[0], color[1], color[2], color[3]);
    GL_LoadUniforms();
    return true;
}

static void draw_celshading(const uint16_t *indices, int num_indices)
{
    if (celscale < 0.01f || !celshading_has_polygon_lines())
        return;

    GL_BindTexture(TMU_TEXTURE, TEXNUM_BLACK);
    GL_StateBits(GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE
                 | (meshbits & ~(GLS_MESH_SHADE | GLS_MESH_PART_TINT | GLS_MESH_SHELL)));
    if (gls.currentva)
        GL_ArrayBits(GLA_VERTEX);

    uniform_mesh_color(0, 0, 0, color[3] * celscale);
    GL_LoadUniforms();

    qglLineWidth(gl_celshading->value * celscale);
    qglPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    qglCullFace(GL_FRONT);
    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
    qglCullFace(GL_BACK);
    qglPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    qglLineWidth(1);
}

/* Q2PRO-X 1.4 — gl_shadows_light_occlusion check.  Traces from above the
 * model upward to see if there is an open-sky / open-light path; returns
 * true if any of 5 sample points hits sky (`SURF_SKY`) or escapes the
 * world (fraction==1.0).  Suppresses the legacy fake `gl_shadows`
 * projected decal under solid ceilings (TZ tz_2026-05-25_gl_shadows_light_occlusion.md).
 *
 * Multiple sample points avoid a single thin beam / trim deciding the
 * whole model: a model standing under an overhang with one open
 * direction should still cast a shadow.
 *
 * Cheap by construction:
 *   - only runs after all the existing cull_shadow() rejection tests pass;
 *   - 5 fixed `CM_BoxTrace` calls with `MASK_SOLID`;
 *   - no per-frame heap allocations, no caching, no console spam.
 *
 * Independent from the accepted AVFX flashlight dynamic GPU shadows
 * (which run their own shadow-map pass with real light-source visibility). */
static bool q2prox_model_shadow_has_open_light_path(const float ent_origin[3], float radius)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;  /* fail-open: no world loaded, trust the legacy path. */

    /* Sample at center + 4 cardinal offsets at radius * 0.35
     * (clamped sane), traced straight up. */
    float off = radius * 0.35f;
    if (off < 4.0f)   off = 4.0f;
    if (off > 48.0f)  off = 48.0f;
    const float head = radius * 0.5f;

    const float dxs[5] = { 0.0f,  off,  -off,  0.0f,  0.0f };
    const float dys[5] = { 0.0f,  0.0f,  0.0f,  off,  -off };

    for (int i = 0; i < 5; i++) {
        vec3_t start, end;
        start[0] = ent_origin[0] + dxs[i];
        start[1] = ent_origin[1] + dys[i];
        start[2] = ent_origin[2] + head;
        end[0] = start[0];
        end[1] = start[1];
        end[2] = start[2] + 8192.0f;

        trace_t tr;
        CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                    bsp->nodes, MASK_SOLID, glr.fd.extended);

        if (tr.fraction >= 1.0f)
            return true;  /* clean escape upward — open light path */
        if (tr.surface && (tr.surface->flags & SURF_SKY))
            return true;  /* hit a sky brush — open light path */
    }

    return false;  /* all 5 samples blocked by solid non-sky geometry */
}

static drawshadow_t cull_shadow(const model_t *model)
{
    const cplane_t *plane;
    float radius, w;

    if (cl_esports_mode != ESPORTS_OFF || !gl_shadows->integer)
        return SHADOW_NO;

    if (glr.ent->flags & (RF_WEAPONMODEL | RF_NOSHADOW))
        return SHADOW_NO;

    setup_color();

    if (!glr.lightpoint.surf)
        return SHADOW_NO;

    // check steepness
    plane = &glr.lightpoint.plane;
    w = plane->normal[2];
    if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
       w = -w;
    if (w < 0.5f)
        return SHADOW_NO;   // too steep

    radius = (model->frames[newframenum].radius * frontlerp + model->frames[oldframenum].radius * backlerp) * glr.entscale;
    shadowradius = radius;

    shadowalpha = 0.5f;

    // check if faded out
    if (gl_shadows->integer >= 2) {
        float dist = origin[2] - glr.lightpoint.pos[2] - radius;
        if (dist > radius * 4.0f)
            return SHADOW_NO;
        if (dist > 0)
            shadowalpha = 0.5f - dist / (radius * 8.0f);
    }

    /* Q2PRO-X AVFX 1.4 — legacy projected alias shadows should follow
     * the actual celestial/level illumination, not the player's local
     * flashlight.  In dark night scenes a flashlight beam must not reveal
     * the old fake floor-shadow decal. */
    {
        cl_avfx_celestial_lighting_t L;
        CL_AVFX_GetCelestialLighting(&L);
        if (L.active) {
            float lit = 1.0f - Q_clipf(L.ambient_darkness, 0.0f, 1.0f);
            if (lit <= 0.01f)
                return SHADOW_NO;
            shadowalpha *= lit;
        }
    }

    if (gl_cull_models->integer) {
        float min_d = -radius / w;
        for (int i = 0; i < 4; i++) {
            if (PlaneDiff(glr.lightpoint.pos, &glr.frustumPlanes[i]) < min_d) {
                c.shadowsCulled++;
                return SHADOW_NO;   // culled out
            }
        }
    }

    /* Q2PRO-X 1.4 — gl_shadows_light_occlusion gate.  After all cheap
     * existing rejection tests have passed, suppress the projected
     * shadow when the overhead light path is blocked by solid
     * non-sky geometry.  Default-on; set the cvar to 0 to restore
     * exact legacy behavior. */
    if (gl_shadows_light_occlusion && gl_shadows_light_occlusion->integer) {
        if (!q2prox_model_shadow_has_open_light_path(glr.ent->origin, radius)) {
            c.shadowsCulled++;
            return SHADOW_NO;
        }
    }

    return SHADOW_YES;
}

static bool shadow_on_avfx_snow_material(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mface_t *surf = glr.lightpoint.surf;
    static cvar_t *s_gpu_cv;
    static cvar_t *s_mat_cv;
    const int *mat_idx = NULL;
    static const bsp_t *s_cache_bsp;
    static const int *s_cache_idx;
    static int s_cache_count;
    static unsigned s_cache_drawframe;
    static byte *s_cache_bits;
    static int s_cache_bytes;

    if (!bsp || !surf)
        return false;

    if (!s_gpu_cv)
        s_gpu_cv = Cvar_FindVar("cl_avfx_snow_gpu");
    if (!s_mat_cv)
        s_mat_cv = Cvar_FindVar("cl_avfx_snow_gpu_material");
    if (!CL_AVFX_SnowCoverEffectiveNow()
     || !s_gpu_cv  || !s_gpu_cv->integer
     || !s_mat_cv  || !s_mat_cv->integer)
        return false;

    if (surf < bsp->faces || surf >= bsp->faces + bsp->numfaces)
        return false;
    int face_idx = (int)(surf - bsp->faces);

    extern int CL_AVFX_GetMaterialFaceIndices(const int **out_idx,
                                              const float **out_alpha_mul);
    int mat_count = CL_AVFX_GetMaterialFaceIndices(&mat_idx, NULL);
    if (mat_count <= 0 || !mat_idx)
        return false;

    /* Q2PRO-X 2026-05-16: this function is called from the alias-model
     * shadow path, potentially once per visible item/model.  The old
     * implementation linearly scanned every AVFX snow material face for
     * every shadow, which made GPU snow deterministically hitch in map
     * spots that show several models/boxes at once.  Build a face bitset
     * once per frame instead. */
    int needed_bytes = (bsp->numfaces + 7) >> 3;
    if (needed_bytes <= 0)
        return false;
    if (s_cache_bytes < needed_bytes) {
        if (s_cache_bits)
            Z_Free(s_cache_bits);
        s_cache_bits = Z_Malloc(needed_bytes);
        s_cache_bytes = needed_bytes;
        s_cache_bsp = NULL;
        s_cache_idx = NULL;
        s_cache_count = 0;
        s_cache_drawframe = 0;
    }

    if (s_cache_bsp != bsp
     || s_cache_idx != mat_idx
     || s_cache_count != mat_count
     || s_cache_drawframe != glr.drawframe) {
        memset(s_cache_bits, 0, needed_bytes);
        for (int i = 0; i < mat_count; i++) {
            int idx = mat_idx[i];
            if (idx >= 0 && idx < bsp->numfaces)
                s_cache_bits[idx >> 3] |= (byte)(1u << (idx & 7));
        }
        s_cache_bsp = bsp;
        s_cache_idx = mat_idx;
        s_cache_count = mat_count;
        s_cache_drawframe = glr.drawframe;
    }

    return (s_cache_bits[face_idx >> 3] & (byte)(1u << (face_idx & 7))) != 0;
}

static void proj_matrix(mat4_t matrix, const cplane_t *plane, const vec3_t dir)
{
    matrix[ 0] =  plane->normal[1] * dir[1] + plane->normal[2] * dir[2];
    matrix[ 4] = -plane->normal[1] * dir[0];
    matrix[ 8] = -plane->normal[2] * dir[0];
    matrix[12] =  plane->dist * dir[0];

    matrix[ 1] = -plane->normal[0] * dir[1];
    matrix[ 5] =  plane->normal[0] * dir[0] + plane->normal[2] * dir[2];
    matrix[ 9] = -plane->normal[2] * dir[1];
    matrix[13] =  plane->dist * dir[1];

    matrix[ 2] = -plane->normal[0] * dir[2];
    matrix[ 6] = -plane->normal[1] * dir[2];
    matrix[10] =  plane->normal[0] * dir[0] + plane->normal[1] * dir[1];
    matrix[14] =  plane->dist * dir[2];

    matrix[ 3] = 0;
    matrix[ 7] = 0;
    matrix[11] = 0;
    matrix[15] = DotProduct(plane->normal, dir);
}

static void setup_shadow(void)
{
    mat4_t m_proj, m_rot;
    vec3_t dir;

    if (!drawshadow)
        return;

    // position fake light source straight over the model
    if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
        VectorSet(dir, 0, 0, -1);
    else
        VectorSet(dir, 0, 0, 1);

    // project shadow on ground plane
    proj_matrix(m_proj, &glr.lightpoint.plane, dir);

    // rotate for entity
    GL_RotationMatrix(m_rot);

    GL_MultMatrix(m_shadow_model, m_proj, m_rot);
    GL_MultMatrix(m_shadow_view, glr.viewmatrix, m_shadow_model);
}

static void draw_shadow(const uint16_t *indices, int num_indices)
{
    if (!drawshadow)
        return;

    // fog hack
    if (glr.fog_bits)
        memcpy(gls.u_block.m_model, m_shadow_model, sizeof(gls.u_block.m_model));

    // load shadow projection matrix
    GL_LoadMatrix(m_shadow_view);

    // eliminate z-fighting by utilizing stencil buffer, if available
    if (gl_config.stencilbits) {
        qglEnable(GL_STENCIL_TEST);
        qglStencilMask(0xFF & ~Q2PROX_STENCIL_BIT_PUDDLE_REFLECT);
        qglStencilFunc(GL_EQUAL, 0, 0xFF & ~Q2PROX_STENCIL_BIT_PUDDLE_REFLECT);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
    }

    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    GL_StateBits(GLS_BLEND_BLEND | (meshbits & ~GLS_MESH_SHADE) | glr.fog_bits);
    if (gls.currentva)
        GL_ArrayBits(GLA_VERTEX);

    uniform_mesh_color(0, 0, 0, color[3] * shadowalpha);
    GL_LoadUniforms();

    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-1.0f, -2.0f);
    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
    qglDisable(GL_POLYGON_OFFSET_FILL);

    // once we have drawn something to stencil buffer, continue to clear it for
    // the lifetime of OpenGL context. leaving stencil buffer "dirty" and
    // clearing just depth is slower (verified for Nvidia and ATI drivers).
    if (gl_config.stencilbits) {
        qglStencilMask(0xFF);
        qglDisable(GL_STENCIL_TEST);
        gl_static.stencil_buffer_bit |= GL_STENCIL_BUFFER_BIT;
    }

    // fog hack
    if (glr.fog_bits)
        GL_RotationMatrix(gls.u_block.m_model);
}

static void draw_snow_mesh_shadow(const uint16_t *indices, int num_indices)
{
    if (!drawshadow)
        return;

    /* Q2PRO-X AVFX C7V: keep the original projected mesh shadow on
     * snow (model-shaped and rotating with the entity), but avoid the
     * legacy stencil path that produced hard black scratches over the
     * AVFX snow material pass. */
    if (glr.fog_bits)
        memcpy(gls.u_block.m_model, m_shadow_model, sizeof(gls.u_block.m_model));

    GL_LoadMatrix(m_shadow_view);

    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    GL_StateBits(GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE
               | (meshbits & ~GLS_MESH_SHADE) | glr.fog_bits);
    if (gls.currentva)
        GL_ArrayBits(GLA_VERTEX);

    float alpha = color[3] * shadowalpha * 0.62f;
    if (alpha > 0.34f) alpha = 0.34f;
    if (alpha < 0.10f) alpha = 0.10f;
    uniform_mesh_color(0, 0, 0, alpha);
    GL_LoadUniforms();

    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-3.0f, -6.0f);
    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
    qglDisable(GL_POLYGON_OFFSET_FILL);

    if (glr.fog_bits)
        GL_RotationMatrix(gls.u_block.m_model);
}

static void shadow_translate_matrix(mat4_t matrix, float x, float y, float z)
{
    matrix[ 0] = 1; matrix[ 4] = 0; matrix[ 8] = 0; matrix[12] = x;
    matrix[ 1] = 0; matrix[ 5] = 1; matrix[ 9] = 0; matrix[13] = y;
    matrix[ 2] = 0; matrix[ 6] = 0; matrix[10] = 1; matrix[14] = z;
    matrix[ 3] = 0; matrix[ 7] = 0; matrix[11] = 0; matrix[15] = 1;
}

static void draw_soft_shadow_pass(const uint16_t *indices, int num_indices,
                                  float x, float y, float alpha)
{
    mat4_t m_translate, m_model, m_view;

    if (alpha <= 0.0f)
        return;

    if (x || y) {
        shadow_translate_matrix(m_translate, x, y, 0.0f);
        GL_MultMatrix(m_model, m_translate, m_shadow_model);
        GL_MultMatrix(m_view, glr.viewmatrix, m_model);
    } else {
        memcpy(m_model, m_shadow_model, sizeof(m_model));
        memcpy(m_view, m_shadow_view, sizeof(m_view));
    }

    if (glr.fog_bits)
        memcpy(gls.u_block.m_model, m_model, sizeof(gls.u_block.m_model));

    GL_ForceMatrix(m_view);
    uniform_mesh_color(0, 0, 0, alpha);
    GL_LoadUniforms();

    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
}

static void draw_soft_shadow(const uint16_t *indices, int num_indices)
{
    if (!drawshadow)
        return;

    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    GL_StateBits(GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE
               | (meshbits & ~GLS_MESH_SHADE) | glr.fog_bits);
    if (gls.currentva)
        GL_ArrayBits(GLA_VERTEX);

    float alpha = color[3] * shadowalpha * 0.38f;
    if (alpha <= 0.01f)
        return;
    if (alpha > 0.22f)
        alpha = 0.22f;

    float blur = shadowradius * 0.025f;
    if (blur < 0.75f)
        blur = 0.75f;
    if (blur > 2.5f)
        blur = 2.5f;

    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-3.0f, -6.0f);

    draw_soft_shadow_pass(indices, num_indices, 0.0f, 0.0f, alpha * 0.56f);
    draw_soft_shadow_pass(indices, num_indices,  blur, 0.0f, alpha * 0.11f);
    draw_soft_shadow_pass(indices, num_indices, -blur, 0.0f, alpha * 0.11f);
    draw_soft_shadow_pass(indices, num_indices, 0.0f,  blur, alpha * 0.11f);
    draw_soft_shadow_pass(indices, num_indices, 0.0f, -blur, alpha * 0.11f);

    qglDisable(GL_POLYGON_OFFSET_FILL);

    if (glr.fog_bits)
        GL_RotationMatrix(gls.u_block.m_model);
}

static void draw_model_shadow(const uint16_t *indices, int num_indices)
{
    if (gl_shadows->integer >= 3) {
        draw_soft_shadow(indices, num_indices);
        return;
    }

    if (shadow_on_avfx_snow_material())
        draw_snow_mesh_shadow(indices, num_indices);
    else
        draw_shadow(indices, num_indices);
}

static bool q2prox_puddle_reflection_cvar_on(const char *name)
{
    cvar_t *cv = Cvar_FindVar(name);
    return cv && cv->integer != 0;
}

/* Set while the overlay-replay pass runs: allow the vis-highlight companion
 * entities (the translucent per-part-tint overlay) to reflect.  Cleared for the
 * opaque base pass, which must still reject them so they don't fight the base. */
static bool q2prox_reflect_overlay_pass;

static bool q2prox_puddle_reflection_entity_allowed(const model_t *model)
{
    const entity_t *ent = glr.ent;

    if (!model || !model->name[0] || !ent)
        return false;

    if (ent->flags & RF_Q2PX_PROJECTILE)
        return q2prox_puddle_reflection_cvar_on(q2prox_reflect_water_mode
            ? "cl_avfx_water_model_reflection_projectiles"
            : q2prox_reflect_contact_mode
              ? "cl_avfx_contact_blood_model_reflection_projectiles"
              : "cl_avfx_rain_puddle_model_reflection_projectiles");

    /* TZ 2026-07-08 — AVFX sky spaceships are their own reflection category.  They
     * are far celestial MD2s (RF_AVFX_SKY_CROSS), not near-world items, so they take
     * a dedicated sky-object reflection path (reflect about a VISIBLE puddle/water
     * plane, no near-contact gate).  Gate on the per-mode ships category; skip the
     * item reject/model-path logic below (none of it applies to ships). */
    if (ent->flags & RF_AVFX_SKY_CROSS)
        if (q2prox_reflect_contact_mode)
            return false;
    if (ent->flags & RF_AVFX_SKY_CROSS)
        return q2prox_puddle_reflection_cvar_on(q2prox_reflect_water_mode
            ? "cl_avfx_water_model_reflection_ships"
            : "cl_avfx_rain_puddle_model_reflection_ships");

    const bool vis_overlay = (ent->flags & (RF_VIS_SHELL | RF_VIS_TINT |
                                            RF_VIS_ADDITIVE | RF_VIS_PART_TINT |
                                            RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED |
                                            RF_VIS_FUSED_OVER)) != 0;

    /* Reflect only the physical alias entity.  VIS highlight shell/tint/additive
     * companion entities are rendered in later overlay passes and can otherwise
     * fight the base model for the same local receiver mask, producing pulsing
     * or alternating item reflections. */
    if (vis_overlay && !q2prox_reflect_overlay_pass)
        return false;

    if (ent->flags & (RF_WEAPONMODEL | RF_DEPTHHACK | RF_NOSHADOW |
                      RF_BEAM))
        return false;

    /* Blood (Contact) receivers never mirror the LOCAL player's own body
     * (RF_VIEWERMODEL: drawn only in mirrors).  A dark, run-cycling figure
     * sliding under the camera in a pool is what the PO reads as "something
     * looping rushes over the pools" (2026-08-28 videos 02/03); rain puddles
     * keep their accepted self-reflection. */
    if (q2prox_reflect_contact_mode && (ent->flags & RF_VIEWERMODEL))
        return false;

    if ((ent->flags & RF_TRANSLUCENT) && !q2prox_reflect_overlay_pass)
        return false;

    const char *name = model->name;
    if (Q_stristr(name, "models/weapons/v_") || Q_stristr(name, "/v_"))
        return false;

    /* Water and puddle reflections have independent per-category gates (Codex:
     * "add water-specific model-reflection cvars instead of reusing puddle UI"). */
    const bool w = q2prox_reflect_water_mode;
    const bool c = q2prox_reflect_contact_mode;
    const bool allow_weapons = q2prox_puddle_reflection_cvar_on(w ? "cl_avfx_water_model_reflection_weapons" : c ? "cl_avfx_contact_blood_model_reflection_weapons" : "cl_avfx_rain_puddle_model_reflection_weapons");
    const bool allow_armor   = q2prox_puddle_reflection_cvar_on(w ? "cl_avfx_water_model_reflection_armor"   : c ? "cl_avfx_contact_blood_model_reflection_armor"   : "cl_avfx_rain_puddle_model_reflection_armor");
    const bool allow_items   = q2prox_puddle_reflection_cvar_on(w ? "cl_avfx_water_model_reflection_items"   : c ? "cl_avfx_contact_blood_model_reflection_items"   : "cl_avfx_rain_puddle_model_reflection_items");
    const bool allow_actors  = q2prox_puddle_reflection_cvar_on(w ? "cl_avfx_water_model_reflection_actors"  : c ? "cl_avfx_contact_blood_model_reflection_actors"  : "cl_avfx_rain_puddle_model_reflection_actors");

    const bool is_actor  = !Q_stricmpn(name, "players/", 8) || Q_stristr(name, "models/monsters/");
    const bool is_weapon = Q_stristr(name, "models/weapons/g_") || Q_stristr(name, "models/weapons/w_");
    const bool is_armor  = Q_stristr(name, "models/items/armor/");
    const bool is_item   = !is_armor && Q_stristr(name, "models/items/");

    if (is_actor)  return allow_actors;
    if (is_weapon) return allow_weapons;
    if (is_armor)  return allow_armor;
    if (is_item)   return allow_items;

    return false;
}

void R_AvfxPuddleModelReflections_BeginFrame(void)
{
    q2prox_puddle_reflect_late_replay = false;
    q2prox_reflect_scissor_owned = false;
    q2prox_reflect_stencil_tag_index = 0;
    q2prox_reflect_stencil_tag = 0;
    q2prox_reflect_stencil_tags_active = false;
    q2prox_reflect_mask_geometry_valid = false;
    q2prox_ordinary_reflect_cache_count = 0;
    q2prox_ordinary_reflect_cache_current = NULL;
    r_avfx_ship_reflect_setup_us = 0;
    r_avfx_ship_reflect_mask_us = 0;
    r_avfx_ship_reflect_draw_us = 0;
    r_avfx_ship_reflect_clear_us = 0;
    r_avfx_ship_reflect_sky_traces = 0;
    r_avfx_ship_reflect_sky_queries = 0;
    r_avfx_ship_reflect_query_cache_hits = 0;
    r_avfx_ship_reflect_query_cache_builds = 0;
    r_avfx_ship_reflect_query_cache_stale_hits = 0;
    r_avfx_ship_reflect_batch_participants = 0;
    r_avfx_ship_reflect_batch_wall_us = 0;
    r_avfx_ordinary_reflect_cache_hits = 0;
    r_avfx_ordinary_reflect_cache_builds = 0;
    r_avfx_reflect_prepare_us = 0;
    r_avfx_reflect_setup_us = 0;
    r_avfx_reflect_mask_us = 0;
    r_avfx_reflect_rebind_us = 0;
    r_avfx_reflect_draw_us = 0;
    r_avfx_reflect_clear_us = 0;
    r_avfx_sky_vis_persistent_hits = 0;
    r_avfx_sky_vis_persistent_misses = 0;
    r_avfx_ship_reflect_context_hits = 0;
    q2prox_reset_ship_reflection_batch();
    q2prox_ship_water_mask_ready = false;
    q2prox_ship_water_mask_face = -1;
    q2prox_ship_water_mask_geometry_count = 0;
    q2prox_water_mask_cache.valid = false;
    r_avfx_water_mask_cache_hits = 0;
    r_avfx_water_mask_cache_builds = 0;
    r_avfx_water_mask_cache_fallbacks = 0;
    r_avfx_water_quality_mask_faces = 0;
    r_avfx_water_quality_mask_skipped = 0;
    m_puddle_reflect_contact_surf = NULL;
    /* Codex hardening 2026-06-26 — also clear the overlay-pass flag for frame-bound
     * safety (it is normally reset at the end of the replay, but a frame that never
     * runs the replay must not inherit a stale value). */
    q2prox_reflect_overlay_pass = false;
    /* TZ 2026-06-26 (phase 2) — arm BSP water-face collection for THIS frame only
     * when water model reflections are actually wanted (no per-face overhead when
     * the feature is off). */
    q2prox_water_reflect_face_count = 0;
    q2prox_reflect_water_mode = false;
    q2prox_reflect_contact_mode = false;
    /* Arm BSP water-face collection when the water model reflection is wanted OR the
     * planet-water reflection (bit1) is wanted — the AVFX Planet Reflection module
     * reflects Earth/Moon in the same visible water faces, independent of the water
     * model-reflection master (PO 2026-07-10: water planets = puddle planets). */
    q2prox_water_reflect_want = CL_AVFX_WaterModelReflectWanted() ||
                                (CL_AVFX_PlanetReflectionWanted() & 2);
    m_puddle_reflect_planet_anchor_open = false;
    m_puddle_reflect_planet_body_mask = 0;
    q2prox_celestial_receiver_planet_gate = false;
}

/* Resolve BSP polygon vertex `i` of a water face to its world-space position via
 * the BSP edge/vertex lumps (always CPU-resident, so this is VBO-safe — unlike
 * gl_static.world.vertices, which is empty on large >65536-vert VBO worlds). */
static const mvertex_t *q2prox_water_face_vertex(const bsp_t *bsp,
                                                 const mface_t *f, int i)
{
    const msurfedge_t *se = &f->firstsurfedge[i];
    const medge_t *edge = bsp->edges + se->edge;
    return bsp->vertices + edge->v[se->vert];
}

static bool q2prox_water_reflect_face_entry_center_radius(
        const q2prox_water_reflect_face_t *entry,
        vec3_t center,
        float *radius_out)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !entry)
        return false;

    const mface_t *f = entry->face;
    if (!f || f->numsurfedges < 3)
        return false;

    VectorClear(center);
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = q2prox_water_face_vertex(bsp, f, i);
        VectorAdd(center, v->point, center);
    }
    VectorScale(center, 1.0f / (float)f->numsurfedges, center);

    float radius = 1.0f;
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = q2prox_water_face_vertex(bsp, f, i);
        vec3_t d;
        VectorSubtract(v->point, center, d);
        radius = max(radius, VectorLength(d));
    }
    if (radius_out)
        *radius_out = radius;
    return true;
}

static bool q2prox_water_reflect_face_center_radius(int index,
                                                    vec3_t center,
                                                    float *radius_out)
{
    if (index < 0 || index >= q2prox_water_reflect_face_count)
        return false;
    return q2prox_water_reflect_face_entry_center_radius(
        &q2prox_water_reflect_faces[index], center, radius_out);
}

/* Called from tess.c::GL_AddSolidFace / GL_AddAlphaFace for every visible BSP
 * face during world traversal.  Records the ~horizontal real-water faces (the
 * GLS_AVFX_WATER bit is set only for water rendered through the AVFX path, so
 * lava/slime and water→lava swaps are already excluded) so the deferred water
 * reflection pass has the visible water footprint before opaque entities draw. */
void R_AvfxWaterReflectAddFace(const mface_t *face)
{
    if (!q2prox_water_reflect_want || !face || !face->plane)
        return;
    if (!(face->statebits & GLS_AVFX_WATER))
        return;
    if (q2prox_water_reflect_face_count >= Q2PROX_WATER_REFLECT_MAX_FACES)
        return;

    vec3_t n;
    float  d;
    VectorCopy(face->plane->normal, n);
    d = face->plane->dist;
    if (face->drawflags & DSURF_PLANEBACK) {
        VectorNegate(n, n);
        d = -d;
    }
    if (n[2] < 0.7f)        /* only ~horizontal water surfaces act as mirrors */
        return;

    q2prox_water_reflect_face_t *e =
        &q2prox_water_reflect_faces[q2prox_water_reflect_face_count++];
    e->face = face;
    VectorCopy(n, e->normal);
    e->dist = d;
    float radius_unused;
    if (!q2prox_water_reflect_face_entry_center_radius(e, e->center,
                                                        &radius_unused)) {
        const float vd = DotProduct(glr.fd.vieworg, e->normal) - e->dist;
        VectorMA(glr.fd.vieworg, -vd, e->normal, e->center);
    }
    vec3_t view_delta;
    VectorSubtract(e->center, glr.fd.vieworg, view_delta);
    e->view_dist2 = DotProduct(view_delta, view_delta);
    r_avfx_water_model_reflect_faces++;
}

/* Bugs/91 — the mirror-surface reflected capture re-walks the world inside the
 * frame, so it re-runs GL_AddSolidFace/GL_AddAlphaFace over faces this frame
 * already collected.  This list must describe the FORWARD frame (it feeds the
 * water model-reflection replay and the planet receivers), so the nested walk's
 * additions are scoped away instead of duplicating receivers and burning the
 * fixed cap. */
int R_AvfxWaterReflectPushScope(void)
{
    return q2prox_water_reflect_face_count;
}

void R_AvfxWaterReflectPopScope(int saved)
{
    if (saved >= 0 && saved <= q2prox_water_reflect_face_count)
        q2prox_water_reflect_face_count = saved;
}

/* Replay one alias list into an off-screen/in-scene reflection. vis_only=true
 * limits it to the visual-highlight companion copies in the alpha lists.  This
 * is the single authority shared by puddles, water and mirror-surface captures. */
/* The held weapon (players/<m>/w_*.md2) is an opaque entity replayed BEFORE the
 * part-tint overlay; the mirror has no depth test, so the part-tint paints over
 * it and it vanishes from the reflection.  Detect it so it can be replayed last
 * (on top of the part-tint), matching its on-screen in-front-of-body position. */
static bool q2prox_mr_is_held_weapon(const model_t *model)
{
    return model && model->name[0] && Q_stristr(model->name, "/w_") != NULL;
}

/* weapon_mode: 0 = all, 1 = skip held weapons, 2 = held weapons only. */
static bool q2prox_puddle_capture_filter_(const entity_t *ent,
                                          const model_t *model,
                                          void *opaque)
{
    (void)opaque;
    if (!q2prox_puddle_reflection_entity_allowed(model))
        return false;
    /* Water quality must reject a fully faded candidate BEFORE axis setup,
     * contact traces, receiver-mask work and the model replay.  Extra returns
     * exactly 1, preserving the previous path byte-for-byte. */
    if (q2prox_reflect_water_mode && ent) {
        const bool sky = (ent->flags & RF_AVFX_SKY_CROSS) != 0;
        if (CL_AVFX_GetWaterReflectQualityFactor(ent->origin, sky) <= 0.001f)
            return false;
    }
    return true;
}

static void q2prox_alias_capture_replay_list_(entity_t *list, bool vis_only,
                                              int weapon_mode,
                                              bool puddle_mode,
                                              r_alias_capture_filter_t filter,
                                              void *opaque)
{
    /* Allow every selected highlight layer in the liquid overlay pass, while
     * the opaque pass continues to reject companion entities. */
    q2prox_reflect_overlay_pass = puddle_mode && vis_only;
    /* Shell-only is a complete selected style, not an optional tint companion.
     * Combined entities retain their own shell/fill/emit metadata and are
     * expanded by the same model draw as the direct view. */
    const uint64_t vis_tint_mask = RF_VIS_SHELL | RF_VIS_ADDITIVE
                                 | RF_VIS_PART_TINT | RF_VIS_TINT
                                 | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED
                                 | RF_VIS_FUSED_OVER;
    for (entity_t *ent = list; ent; ent = ent->next) {
        if (ent->model & BIT(31))
            continue;
        if (vis_only && !(ent->flags & vis_tint_mask))
            continue;

        model_t *model = MOD_ForHandle(ent->model);
        if (!model || model->type != MOD_ALIAS)
            continue;
        if (weapon_mode) {
            const bool w = q2prox_mr_is_held_weapon(model);
            if ((weapon_mode == 1 && w) || (weapon_mode == 2 && !w))
                continue;
        }

        /* Replay the complete original style, just as planar mirrors do.
         * GL_DrawAliasModel already expands combined shell/fill/emit entities;
         * stripping them here loses both the contour and its selected alpha. */
        entity_t *draw_ent = ent;
        glr.ent = draw_ent;
        if (filter && !filter(draw_ent, model, opaque))
            continue;

        GL_SetEntityAxis();
        GL_DrawAliasModel(model);
        if (ent->flags & RF_Q2PX_PROJECTILE)
        {
            q2px_reflection_alias_submitted++;
            q2px_reflection_alias_total++;
        }
    }
}

static void q2prox_alias_capture_replay_layers_(bool puddle_mode,
                                                r_alias_capture_filter_t filter,
                                                void *opaque)
{
    /* A reflected-world/celestial pass may have left a private VAO bound.
     * Restore the real engine VAO once for the complete alias replay so MD2 UVs
     * and skins survive in mirrors as well as in the direct entity pass. */
    GL_RestoreEngineVertexArrays();
    q2prox_alias_capture_replay_list_(glr.ents.opaque, false, 1,
                                      puddle_mode, filter, opaque);
    q2prox_alias_capture_replay_list_(glr.ents.alpha_back, true, 0,
                                      puddle_mode, filter, opaque);
    q2prox_alias_capture_replay_list_(glr.ents.alpha_front, true, 0,
                                      puddle_mode, filter, opaque);
    q2prox_alias_capture_replay_list_(glr.ents.opaque, false, 2,
                                      puddle_mode, filter, opaque);
    q2prox_reflect_overlay_pass = false;
}

void R_AvfxDrawAliasCaptureLayers(r_alias_capture_filter_t filter, void *opaque)
{
    if (!filter)
        return;
    q2prox_alias_capture_replay_layers_(false, filter, opaque);
    /* The mirror contract deliberately freezes its capture state machine and
     * this shared replay body.  Extend dynamic categories through this narrow
     * post-replay seam so neither accepted path is forked. */
    R_AvfxMirrorSurfaces_DrawDynamicCapture(opaque);
}

void R_AvfxDrawProjectileAlphaCaptureLayers(r_alias_capture_filter_t filter,
                                             void *opaque)
{
    if (!filter)
        return;
    q2prox_alias_capture_replay_list_(glr.ents.alpha_back, false, 0,
                                      false, filter, opaque);
    q2prox_alias_capture_replay_list_(glr.ents.alpha_front, false, 0,
                                      false, filter, opaque);
}

/* TZ 2026-06-27 — restore GL state after the model-reflection replay so later passes
 * (puddle SSR overlays, celestial/meteor sky-stencil passes) do NOT inherit a stale
 * polygon offset / depth func / stencil / state-bits and render in chunks.  PO
 * 2026-06-27: with meteors active (render_path=sky_stencil_pass) the leftover state
 * from this pass broke the puddle SSR into jittering chunks.  Class of bug:
 * render-side direct-GL pass leaving state dirty (feedback_direct_gl_state_leak_diagnosis). */
static void q2prox_reflect_restore_gl_state(void)
{
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);   /* the face mask set (-1,-2) and only disabled FILL */
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDisable(GL_SCISSOR_TEST);
    qglFrontFace(GL_CW);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_TRUE);          /* restore the baseline; the pass forced it OFF */
    GL_DepthRange(0.0f, 1.0f);
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    /* Clear the model-reflection distortion flag so the next NORMAL model draw does
     * not get warped (.z/.w gate the vertex distortion). */
    gls.u_block.avfx_reflect_distort[2] = 0.0f;
    gls.u_block.avfx_reflect_distort[3] = 0.0f;
    gls.u_block_dirty = true;
    qglStencilMask(0xFF);
    qglStencilFunc(GL_ALWAYS, 0, 0xFF);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    qglDisable(GL_STENCIL_TEST);
    /* The mask helpers and mirror receiver use private VAOs.  Cache invalidation
     * cannot change the physical binding; restore the engine VAO before setting
     * currentva=VA_NONE so the next world/model bind cannot falsely early-out. */
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
    gls.array_bits = ~(glArrayBits_t)0;
    gls.currentva = VA_NONE;
    gls.currentmatrix = NULL;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

static GLuint q2prox_reflect_next_stencil_tag(void)
{
    if (!q2prox_reflect_stencil_tags_active ||
        q2prox_reflect_stencil_tag_index >= 7) {
        R_AvfxReflectMaskClearBits(Q2PROX_STENCIL_MASK_MODEL_REFLECT_TAG);
        q2prox_reflect_stencil_tag_index = 0;
        q2prox_reflect_stencil_tags_active = true;
    }
    q2prox_reflect_stencil_tag =
        (GLuint)(++q2prox_reflect_stencil_tag_index << 5);
    return q2prox_reflect_stencil_tag;
}

static void q2prox_reflect_finish_stencil_tags(void)
{
    if (q2prox_reflect_stencil_tags_active)
        R_AvfxReflectMaskClearBits(Q2PROX_STENCIL_MASK_MODEL_REFLECT_TAG);
    q2prox_reflect_stencil_tag_index = 0;
    q2prox_reflect_stencil_tag = 0;
    q2prox_reflect_stencil_tags_active = false;
}

static void q2prox_draw_puddle_model_reflections(bool contact_mode)
{
    entity_t *saved_ent = glr.ent;
    vec3_t saved_entaxis[3];
    for (int i = 0; i < 3; i++)
        VectorCopy(glr.entaxis[i], saved_entaxis[i]);
    const bool saved_entrotated = glr.entrotated;
    const float saved_entscale = glr.entscale;
    const float saved_entcullscale = glr.entcullscale;
    q2prox_puddle_reflect_late_replay = true;
    q2prox_reflect_contact_mode = contact_mode;
    q2prox_reflect_scissor_owned = true;
    qglDisable(GL_SCISSOR_TEST);
    if (!contact_mode) {
        const uint64_t reflect_prepare_t0 = Sys_Microseconds();
        q2prox_prepare_ship_reflection_batch();
        r_avfx_reflect_prepare_us +=
            (unsigned)(Sys_Microseconds() - reflect_prepare_t0);
    }

    /* Bugs/69 (PO 2026-06-27) — the raw-GL meteor BODY passes (R_DrawAvfxMeteor*Pass)
     * end with real depth-WRITE ON (main.c:17092) and then poison the state cache with
     * gls.state_bits = ~0 (main.c:17096) — the "all-bits sentinel" the engine itself
     * warns against (main.c:16076-16087).  The face mask + mirror below request
     * GLS_DEPTHMASK_FALSE, but GL_StateBits diffs against that poisoned cache and SKIPS
     * disabling depth-write, so the depth-tested receiver/mirror WRITE depth into the
     * wet floor — cutting the later depth-tested puddle overlay fans into chunks/shards.
     * Force depth-write OFF directly (bypass the cache) for the whole replay; restored
     * by q2prox_reflect_restore_gl_state.  Both passes here always want depth-write OFF,
     * so this is the intended state, just made cache-poison-proof. */
    qglDepthMask(GL_FALSE);

    /* One replay engine, with material-owned distortion inputs.  Blood keeps
     * model geometry rigid; its optional optical distortion is sampled by the
     * shared scene-SSR kernel.  This prevents an animated alias triangle from
     * being converted into a rotating liquid wedge. */
    gls.u_block.avfx_reflect_distort[2] = contact_mode
        ? 0.0f : gls.u_block.avfx_reflect_distort[0];
    gls.u_block.avfx_reflect_distort[3] = contact_mode
        ? 0.0f : gls.u_block.avfx_reflect_distort2[0];
    gls.u_block_dirty = true;

    /* On-screen the model is: opaque base/skin, then the translucent vis-highlight
     * overlays (per-part tint) on top, then the held weapon in front of the body.
     * The mirror has no depth test, so paint order = front-to-back: replay the
     * opaque base/items/monsters (NOT held weapons), then the part-tint overlays
     * (which cover the player body), then the held weapons LAST so they sit on
     * top of the part-tint exactly like on screen. */
    q2prox_alias_capture_replay_layers_(true, q2prox_puddle_capture_filter_, NULL);
    R_AvfxDrawProjectileAlphaCaptureLayers(q2prox_puddle_capture_filter_, NULL);

    glr.ent = saved_ent;
    for (int i = 0; i < 3; i++)
        VectorCopy(saved_entaxis[i], glr.entaxis[i]);
    glr.entrotated = saved_entrotated;
    glr.entscale = saved_entscale;
    glr.entcullscale = saved_entcullscale;
    q2prox_reflect_contact_mode = false;
    q2prox_reflect_finish_stencil_tags();
    q2prox_reflect_scissor_owned = false;
    q2prox_puddle_reflect_late_replay = false;
    q2prox_reflect_restore_gl_state();
    GL_LoadMatrix(glr.viewmatrix);
}

void R_AvfxDrawPuddleModelReflections(void)
{
    if (!gl_config.stencilbits || !CL_AVFX_ModelReflectWanted()
        || q2prox_puddle_reflect_late_replay)
        return;
    q2prox_draw_puddle_model_reflections(false);
}

void R_AvfxDrawContactBloodModelReflections(void)
{
    if (!gl_config.stencilbits || !CL_AVFX_ContactModelReflectWanted())
        return;
    if (R_AvfxContact_ReflectiveStainCount() <= 0
        || q2prox_puddle_reflect_late_replay)
        return;
    {
        const uint64_t t0 = Sys_Microseconds();
        const unsigned draws0 = c.batchesDrawn;
        q2prox_draw_puddle_model_reflections(true);
        R_AvfxContact_NoteReflectionReplay(
            (unsigned)(Sys_Microseconds() - t0),
            (int)(c.batchesDrawn - draws0));
    }
}

/* Every sky ship selects the same first visible water body: receiver visibility
 * depends on the static water face and open sky, not on the ship.  Keep this in
 * one helper so the per-frame shared-mask preparation and the per-entity setup
 * cannot drift to different receiver planes. */
static int q2prox_find_ship_reflection_water_face_(void)
{
    for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
        const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
        vec3_t fc;
        float fr = 128.0f;
        if (!q2prox_water_reflect_face_center_radius(i, fc, &fr)) {
            const float wd = DotProduct(glr.fd.vieworg, e->normal) - e->dist;
            VectorMA(glr.fd.vieworg, -wd, e->normal, fc);
        }
        if (q2prox_puddle_reflect_sees_sky(fc, e->normal))
            return i;
    }
    return -1;
}

/* TZ 2026-06-26 (phase 2) — BSP WATER model reflections.  Same in-scene stencil
 * replay architecture as the accepted puddle pass, but the receiver/plane is the
 * actual visible BSP water face (collected this frame) instead of a wet stamp.
 * Runs right after the puddle pass (world-depth slot, after the SSR snapshot,
 * before opaque alias entities): for OPAQUE water (q2dm1, already drawn inline)
 * the mirror lands on the water surface; for TRANSPARENT water (base1, drawn
 * later in GL_DrawAlphaFaces) the alpha water blends over the mirror naturally. */
void R_AvfxDrawWaterModelReflections(void)
{
    if (!gl_config.stencilbits)
        return;
    if (!CL_AVFX_WaterModelReflectWanted())
        return;
    if (q2prox_water_reflect_face_count <= 0)
        return;
    if (q2prox_puddle_reflect_late_replay)
        return;

    entity_t *saved_ent = glr.ent;
    vec3_t saved_entaxis[3];
    for (int i = 0; i < 3; i++)
        VectorCopy(glr.entaxis[i], saved_entaxis[i]);
    const bool saved_entrotated = glr.entrotated;
    const float saved_entscale = glr.entscale;
    const float saved_entcullscale = glr.entcullscale;
    q2prox_puddle_reflect_late_replay = true;
    q2prox_reflect_water_mode = true;
    q2prox_reflect_scissor_owned = true;
    qglDisable(GL_SCISSOR_TEST);
    const uint64_t ship_water_prepare_t0 = Sys_Microseconds();
    q2prox_prepare_ship_water_reflection_mask();
    r_avfx_reflect_prepare_us +=
        (unsigned)(Sys_Microseconds() - ship_water_prepare_t0);

    /* Bugs/69 — force depth-write OFF (bypass the meteor-poisoned gls.state_bits=~0
     * cache) so the receiver/mirror cannot write depth into the floor and shard the
     * later puddle/water overlay.  See the matching note in the puddle pass above. */
    qglDepthMask(GL_FALSE);

    /* TZ 2026-06-27 — model-reflection liquid distortion: .z = water effective amount,
     * .w = water ripple speed.  Reset to 0 in q2prox_reflect_restore_gl_state. */
    gls.u_block.avfx_reflect_distort[2] = gls.u_block.avfx_reflect_distort[1];
    gls.u_block.avfx_reflect_distort[3] = gls.u_block.avfx_reflect_distort2[1];
    gls.u_block_dirty = true;

    /* Same front-to-back replay order as the puddle pass (the mirror has no depth
     * test): opaque base/items/monsters (NOT held weapons), then translucent
     * vis-highlight overlays, then held weapons last. */
    q2prox_alias_capture_replay_layers_(true, q2prox_puddle_capture_filter_, NULL);
    R_AvfxDrawProjectileAlphaCaptureLayers(q2prox_puddle_capture_filter_, NULL);

    glr.ent = saved_ent;
    for (int i = 0; i < 3; i++)
        VectorCopy(saved_entaxis[i], glr.entaxis[i]);
    glr.entrotated = saved_entrotated;
    glr.entscale = saved_entscale;
    glr.entcullscale = saved_entcullscale;
    q2prox_reflect_water_mode = false;
    q2prox_reflect_finish_stencil_tags();
    q2prox_reflect_scissor_owned = false;
    q2prox_puddle_reflect_late_replay = false;
    q2prox_reflect_restore_gl_state();
    GL_LoadMatrix(glr.viewmatrix);
}

static float q2prox_puddle_overlay_radius(const r_avfx_overlay_t *ov)
{
    float r = max(max(ov->extent_u_pos, ov->extent_u_neg),
                  max(ov->extent_v_pos, ov->extent_v_neg));
    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        for (int i = 0; i < R_AVFX_FAN_N; i++)
            r = max(r, ov->fan_extents[i]);
    }
    return max(r, 1.0f);
}

static int q2prox_reflect_anchor_celestial_body_mask(const vec3_t center,
                                                     const vec3_t normal,
                                                     const vec3_t axis_u,
                                                     const vec3_t axis_v,
                                                     float radius);

static bool q2prox_point_in_puddle_overlay(const r_avfx_overlay_t *ov,
                                           const vec3_t point,
                                           const cplane_t *plane,
                                           float margin)
{
    if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE)
        return false;

    vec3_t d;
    VectorSubtract(point, ov->origin, d);

    if (fabsf(DotProduct(d, ov->normal)) > 12.0f)
        return false;
    if (plane && fabsf(DotProduct(ov->normal, plane->normal)) < 0.90f)
        return false;

    const float u = DotProduct(d, ov->axis_u);
    const float v = DotProduct(d, ov->axis_v);

    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        const float len = sqrtf(u * u + v * v);
        if (len <= margin)
            return true;
        float du = u / len, dv = v / len;
        int best = 0;
        float best_dot = -2.0f;
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            const float dot = du * r_avfx_overlay_fan_dirs[i][0]
                            + dv * r_avfx_overlay_fan_dirs[i][1];
            if (dot > best_dot) {
                best_dot = dot;
                best = i;
            }
        }
        return len <= ov->fan_extents[best] + margin;
    }

    if (u > ov->extent_u_pos + margin) return false;
    if (-u > ov->extent_u_neg + margin) return false;
    if (v > ov->extent_v_pos + margin) return false;
    if (-v > ov->extent_v_neg + margin) return false;
    return true;
}

static void q2prox_puddle_reflection_receivers_reset(void)
{
    q2prox_puddle_reflect_receiver_count = 0;
}

static void q2prox_puddle_reflection_receiver_add(const r_avfx_overlay_t *ov,
                                                  float score)
{
    if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE
        || !Q2PX_PuddleReflectionReceiverEligible(ov->normal))
        return;

    int slot = q2prox_puddle_reflect_receiver_count;
    if (slot >= Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS) {
        int worst = 0;
        float worst_score = q2prox_puddle_reflect_receiver_scores[0];
        for (int i = 1; i < Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS; i++) {
            if (q2prox_puddle_reflect_receiver_scores[i] > worst_score) {
                worst_score = q2prox_puddle_reflect_receiver_scores[i];
                worst = i;
            }
        }
        if (score >= worst_score)
            return;
        slot = worst;
    } else {
        q2prox_puddle_reflect_receiver_count++;
    }

    q2prox_puddle_reflect_receivers[slot] = *ov;
    q2prox_puddle_reflect_receiver_scores[slot] = score;
}

static void q2prox_puddle_reflection_receiver_add_fallback(
        const vec3_t center, const vec3_t normal,
        const vec3_t axis_u, const vec3_t axis_v,
        float radius)
{
    r_avfx_overlay_t ov = { 0 };
    VectorCopy(center, ov.origin);
    VectorCopy(normal, ov.normal);
    VectorCopy(axis_u, ov.axis_u);
    VectorCopy(axis_v, ov.axis_v);
    ov.kind = AVFX_OVERLAY_PUDDLE;
    ov.flags = R_AVFX_OVERLAY_FAN8;
    ov.extent_u_pos = radius;
    ov.extent_u_neg = radius;
    ov.extent_v_pos = radius;
    ov.extent_v_neg = radius;
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        ov.fan_extents[i] = radius;
    ov.rgba.u32 = U32_WHITE;
    q2prox_puddle_reflection_receiver_add(&ov, 0.0f);
}

/* TZ 2026-07-08 — collect EVERY visible horizontal puddle overlay into the receiver
 * union (nearest-first; the 64-cap keeps the closest).  Used for SKY-object reflections
 * (ships/meteors/comets/bolides), which — unlike item reflections that sit in one puddle
 * — must appear in ALL puddles the player can see, not just the largest.  `*rep_out` gets
 * a stable largest retained puddle (for the shared sky/planet plane anchor).  Returns
 * the receiver count. */
/* PO 2026-07-09 — a puddle only reflects SKY objects (meteors / comets / ships)
 * when it can actually SEE the open sky.  Trace from the surface toward the
 * zenith + a spread of high directions; open when a ray escapes the world or
 * hits a SURF_SKY brush, blocked when every ray hits solid non-sky (an enclosed
 * room / ceiling).  Fail-open when no world is loaded.  This is the through-wall
 * occlusion for the sky reflection categories, mirroring the AVFX Planet
 * Reflection module's per-puddle BSP visibility. */
static bool q2prox_puddle_reflect_sees_sky_trace_(const vec3_t origin,
                                                  const vec3_t normal)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;

    /* Zenith + a 35deg cone + a shallower ~60deg-off-vertical ring, so a puddle
     * that only sees open sky through a low/side window (roof edge, arch) is not
     * mis-classified as an enclosed room.  Returns true on the FIRST open ray, so
     * extra rays only reduce false negatives. */
    static const vec3_t dirs[9] = {
        {  0.000f,  0.000f, 1.000f },
        {  0.574f,  0.000f, 0.819f },
        { -0.574f,  0.000f, 0.819f },
        {  0.000f,  0.574f, 0.819f },
        {  0.000f, -0.574f, 0.819f },
        {  0.866f,  0.000f, 0.500f },
        { -0.866f,  0.000f, 0.500f },
        {  0.000f,  0.866f, 0.500f },
        {  0.000f, -0.866f, 0.500f },
    };
    vec3_t start;
    VectorMA(origin, 2.0f, normal, start);
    for (int i = 0; i < 9; i++) {
        vec3_t end;
        VectorMA(start, 8192.0f, dirs[i], end);
        trace_t tr;
        CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                    bsp->nodes, MASK_SOLID, glr.fd.extended);
        if (tr.fraction >= 1.0f)
            return true;
        if (tr.surface && (tr.surface->flags & SURF_SKY))
            return true;
    }
    return false;
}

#define Q2PROX_SKY_VIS_PERSISTENT_SIZE 16384
typedef struct {
    uint32_t hash;
    vec3_t origin;
    vec3_t normal;
    uint8_t valid;
    uint8_t sees_sky;
} q2prox_sky_vis_persistent_t;

static q2prox_sky_vis_persistent_t
    q2prox_sky_vis_persistent[Q2PROX_SKY_VIS_PERSISTENT_SIZE];
static const mnode_t *q2prox_sky_vis_persistent_world;
static unsigned q2prox_sky_vis_persistent_sequence;

static uint32_t q2prox_sky_vis_hash_(const vec3_t origin, const vec3_t normal)
{
    uint32_t words[6];
    memcpy(words, origin, sizeof(vec3_t));
    memcpy(words + 3, normal, sizeof(vec3_t));
    uint32_t h = 2166136261u;
    for (int i = 0; i < 6; i++) {
        h ^= words[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static bool q2prox_puddle_reflect_sees_sky(const vec3_t origin,
                                            const vec3_t normal)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mnode_t *world = bsp ? bsp->nodes : NULL;
    if (q2prox_sky_vis_persistent_world != world ||
        q2prox_sky_vis_persistent_sequence != r_registration_sequence) {
        memset(q2prox_sky_vis_persistent, 0,
               sizeof(q2prox_sky_vis_persistent));
        q2prox_sky_vis_persistent_world = world;
        q2prox_sky_vis_persistent_sequence = r_registration_sequence;
    }

    const uint32_t hash = q2prox_sky_vis_hash_(origin, normal);
    const unsigned base = hash & (Q2PROX_SKY_VIS_PERSISTENT_SIZE - 1);
    q2prox_sky_vis_persistent_t *slot = NULL;
    for (unsigned probe = 0; probe < 8; probe++) {
        q2prox_sky_vis_persistent_t *entry =
            &q2prox_sky_vis_persistent[(base + probe) &
                                       (Q2PROX_SKY_VIS_PERSISTENT_SIZE - 1)];
        if (!entry->valid) {
            slot = entry;
            break;
        }
        if (entry->hash == hash &&
            !memcmp(entry->origin, origin, sizeof(vec3_t)) &&
            !memcmp(entry->normal, normal, sizeof(vec3_t))) {
            r_avfx_sky_vis_persistent_hits++;
            return entry->sees_sky != 0;
        }
    }

    r_avfx_sky_vis_persistent_misses++;
    const bool sees = q2prox_puddle_reflect_sees_sky_trace_(origin, normal);
    if (!slot)
        slot = &q2prox_sky_vis_persistent[base];
    slot->hash = hash;
    VectorCopy(origin, slot->origin);
    VectorCopy(normal, slot->normal);
    slot->valid = 1;
    slot->sees_sky = sees ? 1 : 0;
    return sees;
}

/* Per-frame cache: the sky-visibility of an overlay is a property of its world
 * location, so compute it once per frame and reuse it across the several
 * collect/ship reflection passes (keyed by overlay index, stable within a
 * frame). */
#define Q2PROX_SKY_VIS_CACHE_MAX 16384   /* == MAX_AVFX_OVERLAYS: cover every overlay index */
static uint8_t  q2prox_sky_vis_cache[Q2PROX_SKY_VIS_CACHE_MAX];  /* 0=unknown 1=sky 2=blocked */
static unsigned q2prox_sky_vis_cache_frame = ~0u;

static bool q2prox_puddle_reflect_sees_sky_i(int idx, const vec3_t origin, const vec3_t normal)
{
    if (q2prox_sky_vis_cache_frame != glr.drawframe) {
        memset(q2prox_sky_vis_cache, 0, sizeof(q2prox_sky_vis_cache));
        q2prox_sky_vis_cache_frame = glr.drawframe;
    }
    if (idx >= 0 && idx < Q2PROX_SKY_VIS_CACHE_MAX) {
        if (q2prox_sky_vis_cache[idx])
            return q2prox_sky_vis_cache[idx] == 1;
        bool sees = q2prox_puddle_reflect_sees_sky(origin, normal);
        q2prox_sky_vis_cache[idx] = sees ? 1 : 2;
        return sees;
    }
    return q2prox_puddle_reflect_sees_sky(origin, normal);
}

/* Trace ONE specific direction from a face surface point (the actual reflected
 * direction to a ship), open = escapes world or hits SURF_SKY. */
static bool q2prox_water_dir_open(const vec3_t origin, const vec3_t normal, const vec3_t dir)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;
    vec3_t start, end;
    VectorMA(origin, 2.0f, normal, start);
    VectorMA(start, 8192.0f, dir, end);
    trace_t tr;
    CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin, bsp->nodes, MASK_SOLID, glr.fd.extended);
    if (tr.fraction >= 1.0f)
        return true;
    if (tr.surface && (tr.surface->flags & SURF_SKY))
        return true;
    return false;
}

static int q2prox_collect_all_visible_puddles(const r_avfx_overlay_t **rep_out)
{
    q2prox_puddle_reflection_receivers_reset();
    r_avfx_sky_reflect_puddles_seen = 0;
    if (glr.fd.num_avfx_overlays && glr.fd.avfx_overlays) {
        for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
            const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
            if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE)
                continue;
            if (!Q2PX_PuddleReflectionReceiverEligible(ov->normal))
                continue;
            /* Reflections cannot contribute through a receiver that is wholly
             * outside the current view.  Cull it before the BSP sky query: the
             * old order spent both the sky test and all per-ship directional
             * traces on PVS-visible puddles behind the camera/side planes. */
            const float ov_radius = q2prox_puddle_overlay_radius(ov);
            if (GL_CullSphere(ov->origin, ov_radius) == CULL_OUT)
                continue;
            /* PO 2026-07-09 — skip puddles that cannot see the open sky, so sky
             * reflections (meteors/comets/ships) do not leak through ceilings. */
            if (!q2prox_puddle_reflect_sees_sky_i(i, ov->origin, ov->normal))
                continue;
            if (q2prox_celestial_receiver_planet_gate
             && !q2prox_reflect_anchor_celestial_body_mask(ov->origin, ov->normal,
                                                           ov->axis_u, ov->axis_v,
                                                           ov_radius))
                continue;
            r_avfx_sky_reflect_puddles_seen++;
            vec3_t d;
            VectorSubtract(ov->origin, glr.fd.vieworg, d);
            const float d2 = DotProduct(d, d);
            /* score = dist^2 so the 64-receiver cap keeps the NEAREST puddles. */
            q2prox_puddle_reflection_receiver_add(ov, d2);
        }
    }
    r_avfx_sky_reflect_puddles = q2prox_puddle_reflect_receiver_count;
    if (rep_out) {
        const r_avfx_overlay_t *rep = NULL;
        float best_r = 0.0f;
        for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
            const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
            const float r = q2prox_puddle_overlay_radius(ov);
            if (!rep || r > best_r) {
                rep = ov;
                best_r = r;
            }
        }
        *rep_out = rep;
    }
    return q2prox_puddle_reflect_receiver_count;
}

static float q2prox_puddle_reflection_receiver_cluster_radius(const r_avfx_overlay_t *anchor)
{
    if (!anchor)
        return 64.0f;

    float radius = q2prox_puddle_overlay_radius(anchor);
    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
        const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
        vec3_t d;
        VectorSubtract(ov->origin, anchor->origin, d);
        radius = max(radius, VectorLength(d) + q2prox_puddle_overlay_radius(ov));
    }
    return Q_clipf(radius, 64.0f, 512.0f);
}

static bool q2prox_celestial_puddle_anchor_still_visible(void)
{
    if (!q2prox_celestial_puddle_anchor_valid)
        return false;

    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
        const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
        if (DotProduct(ov->normal, q2prox_celestial_puddle_anchor_normal) < 0.90f)
            continue;

        vec3_t d;
        VectorSubtract(ov->origin, q2prox_celestial_puddle_anchor_origin, d);
        const float hold = max(q2prox_puddle_overlay_radius(ov) + 128.0f, 192.0f);
        if (DotProduct(d, d) <= hold * hold)
            return true;
    }

    return false;
}

static void q2prox_celestial_select_puddle_anchor(const r_avfx_overlay_t *fallback,
                                                  vec3_t out_anchor)
{
    if (q2prox_celestial_puddle_anchor_still_visible()) {
        VectorCopy(q2prox_celestial_puddle_anchor_origin, out_anchor);
        return;
    }

    if (fallback) {
        q2prox_celestial_puddle_anchor_valid = true;
        VectorCopy(fallback->origin, q2prox_celestial_puddle_anchor_origin);
        VectorCopy(fallback->normal, q2prox_celestial_puddle_anchor_normal);
        VectorCopy(q2prox_celestial_puddle_anchor_origin, out_anchor);
        return;
    }

    q2prox_celestial_puddle_anchor_valid = false;
    VectorClear(out_anchor);
}

static bool q2prox_celestial_water_anchor_still_visible(
        const q2prox_water_reflect_face_t *faces, int count)
{
    if (!q2prox_celestial_water_anchor_valid)
        return false;

    for (int i = 0; i < count; i++) {
        const q2prox_water_reflect_face_t *e = &faces[i];
        if (DotProduct(e->normal, q2prox_celestial_water_anchor_normal) < 0.90f)
            continue;
        if (fabsf(DotProduct(q2prox_celestial_water_anchor_origin, e->normal) - e->dist) <= 24.0f) {
            vec3_t center, d;
            float radius = 128.0f;
            if (!q2prox_water_reflect_face_entry_center_radius(e, center, &radius))
                return true;
            VectorSubtract(center, q2prox_celestial_water_anchor_origin, d);
            const float hold = max(radius + 256.0f, 512.0f);
            if (DotProduct(d, d) <= hold * hold)
                return true;
        }
    }

    return false;
}

static void q2prox_celestial_select_water_anchor(
        const q2prox_water_reflect_face_t *faces, int count,
        const vec3_t fallback_anchor, vec3_t out_anchor)
{
    if (q2prox_celestial_water_anchor_still_visible(faces, count)) {
        VectorCopy(q2prox_celestial_water_anchor_origin, out_anchor);
        return;
    }

    if (count > 0) {
        q2prox_celestial_water_anchor_valid = true;
        VectorCopy(fallback_anchor, q2prox_celestial_water_anchor_origin);
        VectorCopy(faces[0].normal, q2prox_celestial_water_anchor_normal);
        VectorCopy(q2prox_celestial_water_anchor_origin, out_anchor);
        return;
    }

    q2prox_celestial_water_anchor_valid = false;
    VectorClear(out_anchor);
}

static bool q2prox_reflect_body_phase_present(const vec4_t phase)
{
    return phase[1] > 0.001f || phase[3] > 0.001f;
}

static bool q2prox_reflect_anchor_sees_body_dir(const vec3_t center,
                                                const vec3_t normal,
                                                const vec3_t axis_u,
                                                const vec3_t axis_v,
                                                float radius,
                                                const vec4_t body_dir)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;

    vec3_t dir;
    VectorCopy(body_dir, dir);
    if (VectorNormalize(dir) < 0.001f)
        return false;
    if (DotProduct(dir, normal) <= 0.001f)
        return false;

    const float off = Q_clipf(radius * 0.38f, 16.0f, 160.0f);
    const float lift = Q_clipf(radius * 0.03f, 4.0f, 16.0f);
    const float samples[9][2] = {
        {  0.0f,  0.0f },
        {  1.0f,  0.0f },
        { -1.0f,  0.0f },
        {  0.0f,  1.0f },
        {  0.0f, -1.0f },
        {  0.707f,  0.707f },
        { -0.707f,  0.707f },
        {  0.707f, -0.707f },
        { -0.707f, -0.707f },
    };

    for (int i = 0; i < 9; i++) {
        vec3_t start, end;
        VectorMA(center, samples[i][0] * off, axis_u, start);
        VectorMA(start,  samples[i][1] * off, axis_v, start);
        VectorMA(start, lift, normal, start);
        VectorMA(start, 8192.0f, dir, end);

        trace_t tr;
        CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                    bsp->nodes, MASK_SOLID, glr.fd.extended);
        if (tr.fraction >= 1.0f)
            return true;
        if (tr.surface && (tr.surface->flags & SURF_SKY))
            return true;
    }

    return false;
}

static int q2prox_reflect_anchor_celestial_body_mask(const vec3_t center,
                                                     const vec3_t normal,
                                                     const vec3_t axis_u,
                                                     const vec3_t axis_v,
                                                     float radius)
{
    int mask = 0;
    if (q2prox_reflect_body_phase_present(gls.u_block.avfx_earth_phase)
     && q2prox_reflect_anchor_sees_body_dir(center, normal, axis_u, axis_v,
                                            radius, gls.u_block.avfx_earth_dir))
        mask |= AVFX_CELESTIAL_REFLECT_BODY_EARTH;
    if (q2prox_reflect_body_phase_present(gls.u_block.avfx_moon_phase)
     && q2prox_reflect_anchor_sees_body_dir(center, normal, axis_u, axis_v,
                                            radius, gls.u_block.avfx_moon_dir))
        mask |= AVFX_CELESTIAL_REFLECT_BODY_MOON;
    return mask;
}

/* One spatial acceptance contract for every finite liquid footprint.  Rain
 * puddles and Contact blood differ only in where their overlay records come
 * from; a model may reach either receiver only through its projected local
 * footprint, on the same plane, with an unobstructed BSP segment. */
static bool q2prox_liquid_receiver_candidate_(
        const r_avfx_overlay_t *ov, const r_avfx_overlay_t *preferred,
        const vec3_t contact, const vec3_t surf_normal,
        const vec3_t axis_u, const vec3_t axis_v,
        float local_radius, float plane_slop, float *dist2_out)
{
    vec3_t d_contact, d_center;

    if (!ov || ov == preferred || ov->kind != AVFX_OVERLAY_PUDDLE
        || !Q2PX_PuddleReflectionReceiverEligible(ov->normal)
        || DotProduct(ov->normal, surf_normal) < 0.92f)
        return false;
    if (preferred && ov->seed == preferred->seed
        && DistanceSquared(ov->origin, preferred->origin) < 0.01f)
        return false;

    VectorSubtract(contact, ov->origin, d_contact);
    if (fabsf(DotProduct(d_contact, ov->normal)) > plane_slop)
        return false;

    VectorSubtract(ov->origin, m_puddle_reflect_mask_origin, d_center);
    if (fabsf(DotProduct(d_center, surf_normal)) > plane_slop)
        return false;

    const float u = DotProduct(d_center, axis_u);
    const float v = DotProduct(d_center, axis_v);
    const float dist2 = u * u + v * v;
    const float reach = local_radius + q2prox_puddle_overlay_radius(ov) + 28.0f;
    if (dist2 > reach * reach)
        return false;

    /* A coplanar receiver behind a step, wall or overhang is not part of the
     * model's liquid footprint.  Keep the same trace threshold for every
     * provider so Contact cannot widen the accepted rain-puddle region. */
    const bsp_t *bsp = gl_static.world.cache;
    if (bsp && bsp->nodes) {
        trace_t tr;
        CM_BoxTrace(&tr, contact, ov->origin, vec3_origin, vec3_origin,
                    bsp->nodes, MASK_SOLID, glr.fd.extended);
        if (tr.fraction < 0.92f)
            return false;
    }

    if (dist2_out)
        *dist2_out = dist2;
    return true;
}

static int q2prox_puddle_reflection_collect_receivers(const vec3_t contact,
                                                      const vec3_t surf_normal,
                                                      const vec3_t fallback_axis_u,
                                                      const vec3_t fallback_axis_v,
                                                      const r_avfx_overlay_t *preferred)
{
    q2prox_puddle_reflection_receivers_reset();

    /* Use actual wet receivers near this model/reflection footprint when the
     * overlay list exposes them.  The later stencil pass intersects these
     * receivers with the BSP contact face, so nearby same-floor puddle stamps are
     * stable without reopening the old whole-cluster wallhack. */
    const float local_radius = max(m_puddle_reflect_mask_radius,
                                   Q_clipf(aliasradius, 12.0f, 48.0f));
    /* PO 2026-06-26: a model on a raised step reflected into a LOWER puddle in
     * front of the step — the old 16u height tolerance pulled that different-level
     * puddle into the receiver union, and the depth-test-free mirror bled down into
     * it.  A real same-floor puddle is at the SAME height as the contact (≈0u off),
     * so a tight tolerance keeps same-floor stamps while rejecting a step/ledge
     * puddle one level down. */
    const float plane_slop = 8.0f;

    if (preferred) {
        /* The selected wet stamp is evidence, not an exemption: it must pass
         * the same plane/reach/BSP barrier policy as every other receiver. */
        if (!q2prox_liquid_receiver_candidate_(preferred, NULL, contact,
                                               surf_normal,
                                               fallback_axis_u,
                                               fallback_axis_v,
                                               local_radius, plane_slop,
                                               NULL))
            return 0;
        q2prox_puddle_reflection_receiver_add(preferred, -1.0f);
    }

    if (glr.fd.num_avfx_overlays && glr.fd.avfx_overlays) {
        for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
            const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
            float dist2;
            if (!q2prox_liquid_receiver_candidate_(ov, preferred, contact,
                                                    surf_normal,
                                                    fallback_axis_u,
                                                    fallback_axis_v,
                                                    local_radius, plane_slop,
                                                    &dist2))
                continue;
            q2prox_puddle_reflection_receiver_add(ov, dist2);
        }
    }

    /* Keep a stable local receiver under this model even when real organic
     * overlay stamps are available.  The stamp list can churn as rain/runoff
     * updates; making it the sole receiver let two nearby pickups alternate
     * which one had a stencil mask.  Wetness was already proven by
     * q2prox_find_puddle_under_model(), while the BSP face/depth stencil below
     * keeps this local receiver from becoming a distant/wallhack projection. */
    vec3_t axis_u, axis_v;
    if (preferred) {
        VectorCopy(preferred->axis_u, axis_u);
        VectorCopy(preferred->axis_v, axis_v);
    } else {
        VectorCopy(fallback_axis_u, axis_u);
        VectorCopy(fallback_axis_v, axis_v);
    }

    const float radius = Q_clipf(m_puddle_reflect_mask_radius,
                                 Q_clipf(aliasradius, 12.0f, 40.0f),
                                 Q_clipf(aliasradius * 2.5f, 48.0f, 112.0f));
    q2prox_puddle_reflection_receiver_add_fallback(m_puddle_reflect_mask_origin,
                                                   surf_normal,
                                                   axis_u,
                                                   axis_v,
                                                   radius);

    return q2prox_puddle_reflect_receiver_count;
}

static void q2prox_plane_reflect_matrix(mat4_t matrix, const cplane_t *plane)
{
    const float nx = plane->normal[0];
    const float ny = plane->normal[1];
    const float nz = plane->normal[2];
    const float d2 = 2.0f * plane->dist;

    matrix[ 0] = 1.0f - 2.0f * nx * nx;
    matrix[ 4] =       - 2.0f * nx * ny;
    matrix[ 8] =       - 2.0f * nx * nz;
    matrix[12] = d2 * nx;

    matrix[ 1] =       - 2.0f * ny * nx;
    matrix[ 5] = 1.0f - 2.0f * ny * ny;
    matrix[ 9] =       - 2.0f * ny * nz;
    matrix[13] = d2 * ny;

    matrix[ 2] =       - 2.0f * nz * nx;
    matrix[ 6] =       - 2.0f * nz * ny;
    matrix[10] = 1.0f - 2.0f * nz * nz;
    matrix[14] = d2 * nz;

    matrix[ 3] = 0.0f;
    matrix[ 7] = 0.0f;
    matrix[11] = 0.0f;
    matrix[15] = 1.0f;
}

static bool q2prox_puddle_reflection_receiver_scissor(GLint box[4])
{
    if (!box || gls.viewport[2] <= 0 || gls.viewport[3] <= 0)
        return false;

    /* Scissor is only a performance hint.  It must not decide whether a
     * reflection exists: tying it to projected receiver corners made pickup
     * reflections appear/disappear when the player merely tilted the camera.
     * Locality is handled by the world-space stencil receiver plus BSP
     * face/depth intersection, so use the whole viewport here. */
    box[0] = gls.viewport[0];
    box[1] = gls.viewport[1];
    box[2] = gls.viewport[2];
    box[3] = gls.viewport[3];
    return true;
}

static vec_t *q2prox_emit_puddle_reflection_mask_vertex(vec_t *dst,
                                                        const vec3_t pos,
                                                        float s, float t)
{
    VectorCopy(pos, dst);
    dst[3] = s;
    dst[4] = t;
    WN32(dst + 5, U32_WHITE);
    return dst + 6;
}

/* Existing full-fan emit (FAN8 octagon or asymmetric extent quad), extracted so
 * both the ordinary path and the uniform-sky fast path share it.  `origin` is the
 * already-lifted receiver centre; `cap` bounds the vertices written. */
static int q2prox_emit_puddle_full_fan_(const r_avfx_overlay_t *ov,
                                        const vec3_t origin, vec_t *dst, int cap)
{
    /* Q2PRO-X 1.5 — when this receiver's overlay is solid-conform tagged, build
     * from the UNLIFTED plane origin and displace every vertex through the SAME
     * shared authority the visible body uses (R_AvfxConformOverlayPoint), so the
     * reflection/stencil footprint coincides with the visible puddle instead of
     * sitting on the flat plane under the risen floor. */
    bool solid = R_AvfxOverlaySolidConformActive(ov);
    vec3_t base;
    if (solid) VectorCopy(ov->origin, base);
    else       VectorCopy(origin, base);

    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        vec3_t pts[R_AVFX_FAN_N], ctr;
        float  tc_s[R_AVFX_FAN_N], tc_t[R_AVFX_FAN_N];

        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            const float u = r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i];
            const float v = r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i];
            VectorMA(base, u, ov->axis_u, pts[i]);
            VectorMA(pts[i], v, ov->axis_v, pts[i]);
            if (solid) R_AvfxConformOverlayPoint(ov, pts[i]);
            tc_s[i] = 0.5f + 0.5f * r_avfx_overlay_fan_dirs[i][0];
            tc_t[i] = 0.5f + 0.5f * r_avfx_overlay_fan_dirs[i][1];
        }
        VectorCopy(base, ctr);
        if (solid) R_AvfxConformOverlayPoint(ov, ctr);

        int nv = 0;
        for (int i = 0; i < R_AVFX_FAN_N && nv + 3 <= cap; i++) {
            int j = (i + 1) % R_AVFX_FAN_N;
            dst = q2prox_emit_puddle_reflection_mask_vertex(dst, ctr, 0.5f, 0.5f);
            dst = q2prox_emit_puddle_reflection_mask_vertex(dst, pts[j], tc_s[j], tc_t[j]);
            dst = q2prox_emit_puddle_reflection_mask_vertex(dst, pts[i], tc_s[i], tc_t[i]);
            nv += 3;
        }
        return nv;
    }

    if (cap < 6)
        return 0;

    vec3_t pu, nu, pv, nv2;
    VectorScale(ov->axis_u,  ov->extent_u_pos, pu);
    VectorScale(ov->axis_u, -ov->extent_u_neg, nu);
    VectorScale(ov->axis_v,  ov->extent_v_pos, pv);
    VectorScale(ov->axis_v, -ov->extent_v_neg, nv2);

    vec3_t c0, c1, c2, c3;
    VectorAdd(base, nu, c0); VectorAdd(c0, nv2, c0);
    VectorAdd(base, pu, c1); VectorAdd(c1, nv2, c1);
    VectorAdd(base, pu, c2); VectorAdd(c2, pv, c2);
    VectorAdd(base, nu, c3); VectorAdd(c3, pv, c3);
    if (solid) {
        R_AvfxConformOverlayPoint(ov, c0);
        R_AvfxConformOverlayPoint(ov, c1);
        R_AvfxConformOverlayPoint(ov, c2);
        R_AvfxConformOverlayPoint(ov, c3);
    }

    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c0, 0.0f, 0.0f);
    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c3, 0.0f, 1.0f);
    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c2, 1.0f, 1.0f);
    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c0, 0.0f, 0.0f);
    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c2, 1.0f, 1.0f);
    dst = q2prox_emit_puddle_reflection_mask_vertex(dst, c1, 1.0f, 0.0f);

    return 6;
}

#define AVFX_PUDDLE_SKY_GRID 6
#define AVFX_SKY_POLY_MAX    64
#define AVFX_SHIP_SKY_QUERY_MAX \
    (Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS * AVFX_PUDDLE_SKY_GRID * AVFX_PUDDLE_SKY_GRID)
#define AVFX_SHIP_SKY_CELL_VERTS_MAX 128

#define AVFX_SHIP_REFLECT_BATCH_MAX 128
#define AVFX_SHIP_TRACE_WORKSPACES 17

typedef struct { vec3_t start; } q2prox_ship_sky_query_t;

static q2prox_ship_sky_query_t q2prox_ship_sky_queries[AVFX_SHIP_SKY_QUERY_MAX];
static cm_point_trace_workspace_t
    q2prox_ship_trace_workspaces[AVFX_SHIP_TRACE_WORKSPACES];
static GLfloat q2prox_ship_sky_cell_geometry
    [AVFX_SHIP_SKY_QUERY_MAX * AVFX_SHIP_SKY_CELL_VERTS_MAX * 6];
static uint16_t q2prox_ship_sky_cell_counts[AVFX_SHIP_SKY_QUERY_MAX];
static const entity_t *q2prox_ship_sky_batch_entities[AVFX_SHIP_REFLECT_BATCH_MAX];
static vec3_t q2prox_ship_sky_batch_dirs[AVFX_SHIP_REFLECT_BATCH_MAX];
static bool q2prox_ship_sky_batch_results
    [AVFX_SHIP_REFLECT_BATCH_MAX * AVFX_SHIP_SKY_QUERY_MAX];
static GLfloat q2prox_ship_sky_batch_geometry
    [AVFX_SHIP_REFLECT_BATCH_MAX * TESS_MAX_VERTICES * 6];
static uint16_t q2prox_ship_sky_batch_geometry_counts[AVFX_SHIP_REFLECT_BATCH_MAX];
static int  q2prox_ship_sky_query_count;
static int  q2prox_ship_sky_batch_count;
static bool q2prox_ship_sky_query_collecting;
static bool q2prox_ship_sky_batch_ready;
static bool q2prox_ship_sky_query_cache_valid;
static bool q2prox_ship_sky_query_cache_stale_allowed;
static uint64_t q2prox_ship_sky_query_cache_signature;
static uint64_t q2prox_ship_sky_query_cache_topology;
static int q2prox_ship_sky_query_cache_count;
static bool q2prox_ship_reflect_context_ready;
static lightpoint_t q2prox_ship_reflect_context_lightpoint;
static r_avfx_overlay_t q2prox_ship_reflect_context_anchor;
static r_avfx_overlay_t q2prox_ship_reflect_context_receivers
    [Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
static float q2prox_ship_reflect_context_scores
    [Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
static int q2prox_ship_reflect_context_receiver_count;

static void q2prox_reset_ship_reflection_batch(void)
{
    q2prox_ship_sky_batch_ready = false;
    q2prox_ship_sky_batch_count = 0;
    q2prox_ship_sky_query_count = 0;
    q2prox_ship_sky_query_collecting = false;
    q2prox_ship_reflect_context_ready = false;
    q2prox_ship_reflect_context_receiver_count = 0;
}

typedef struct {
    const mnode_t *headnode;
    bool extended;
    int query_count;
} q2prox_ship_sky_job_t;

static void q2prox_ship_sky_trace_worker_(void *user, int worker_id,
                                          int slice_lo, int slice_hi)
{
    const q2prox_ship_sky_job_t *job = user;
    const int workspace_index = worker_id >= 0 && worker_id < 16
        ? worker_id : AVFX_SHIP_TRACE_WORKSPACES - 1;
    cm_point_trace_workspace_t *workspace =
        &q2prox_ship_trace_workspaces[workspace_index];
    for (int i = slice_lo; i < slice_hi; i++) {
        const int ship_index = i / job->query_count;
        const int query_index = i - ship_index * job->query_count;
        const q2prox_ship_sky_query_t *query =
            &q2prox_ship_sky_queries[query_index];
        vec3_t delta;
        VectorScale(q2prox_ship_sky_batch_dirs[ship_index], 8192.0f, delta);
        trace_t tr;
        CM_PointTraceStaticDeltaWorkspace(&tr, query->start, delta,
            job->headnode, MASK_SOLID, job->extended, workspace);
        q2prox_ship_sky_batch_results
            [ship_index * AVFX_SHIP_SKY_QUERY_MAX + query_index] =
            tr.fraction >= 1.0f ||
            (tr.surface && (tr.surface->flags & SURF_SKY));
    }
}

static void q2prox_ship_sky_build_mask_worker_(void *user, int worker_id,
                                               int slice_lo, int slice_hi)
{
    (void)user;
    (void)worker_id;
    for (int ship = slice_lo; ship < slice_hi; ship++) {
        GLfloat *dst = &q2prox_ship_sky_batch_geometry
            [ship * TESS_MAX_VERTICES * 6];
        int numverts = 0;
        const bool *visible = &q2prox_ship_sky_batch_results
            [ship * AVFX_SHIP_SKY_QUERY_MAX];
        for (int q = 0; q < q2prox_ship_sky_query_count &&
                        numverts + 6 <= TESS_MAX_VERTICES; q++) {
            if (!visible[q])
                continue;
            int count = q2prox_ship_sky_cell_counts[q];
            count = min(count, TESS_MAX_VERTICES - numverts);
            count -= count % 3;
            if (count <= 0)
                continue;
            memcpy(dst + numverts * 6,
                   &q2prox_ship_sky_cell_geometry
                       [q * AVFX_SHIP_SKY_CELL_VERTS_MAX * 6],
                   (size_t)count * 6 * sizeof(GLfloat));
            numverts += count;
        }
        q2prox_ship_sky_batch_geometry_counts[ship] = (uint16_t)numverts;
    }
}

static int q2prox_ship_sky_query_add_(const vec3_t p, const vec3_t n)
{
    if (q2prox_ship_sky_query_count >= AVFX_SHIP_SKY_QUERY_MAX)
        return -1;
    const int index = q2prox_ship_sky_query_count++;
    q2prox_ship_sky_query_t *query =
        &q2prox_ship_sky_queries[index];
    VectorMA(p, 2.0f, n, query->start);
    q2prox_ship_sky_cell_counts[index] = 0;
    return index;
}

/* Per-cell sky test for a puddle sub-cell: a ship uses its actual reflected
 * direction (contact->ship); meteors/comets have no single instance direction and
 * use the conservative direct-overhead test for their shared batch. */
static bool q2prox_puddle_cell_sees_sky_obj_(const vec3_t p, const vec3_t n)
{
    if (m_puddle_reflect_water_sky_dir[0] || m_puddle_reflect_water_sky_dir[1] ||
        m_puddle_reflect_water_sky_dir[2]) {
        r_avfx_ship_reflect_sky_traces++;
        return q2prox_water_dir_open(p, n, m_puddle_reflect_water_sky_dir);
    }
    /* Meteors/comets share one sky batch and have no single direction here.
     * Use the direct overhead ray, not the old permissive nine-ray "any sky"
     * cone: a side opening must not make a cell directly under a solid ceiling
     * receive the whole sky batch. */
    static const vec3_t zenith = { 0.0f, 0.0f, 1.0f };
    return q2prox_water_dir_open(p, n, zenith);
}

typedef struct { float u, v; } q2prox_sky_uv_t;

/* Clip one convex UV polygon against one axis-aligned half-plane. */
static int q2prox_clip_sky_poly_edge_(const q2prox_sky_uv_t *in, int nin,
                                      q2prox_sky_uv_t *out, int axis,
                                      float bound, bool keep_greater)
{
    int nout = 0;
    for (int i = 0; i < nin; i++) {
        const q2prox_sky_uv_t a = in[i];
        const q2prox_sky_uv_t b = in[(i + 1) % nin];
        const float av = axis ? a.v : a.u;
        const float bv = axis ? b.v : b.u;
        const bool ain = keep_greater ? av >= bound : av <= bound;
        const bool bin = keep_greater ? bv >= bound : bv <= bound;
        if (ain)
            out[nout++] = a;
        if (ain != bin) {
            const float den = bv - av;
            const float t = fabsf(den) > 1.0e-8f ? (bound - av) / den : 0.0f;
            q2prox_sky_uv_t p = { a.u + (b.u - a.u) * t,
                                  a.v + (b.v - a.v) * t };
            out[nout++] = p;
        }
    }
    return nout;
}

/* Intersect one sky-visibility grid cell with the exact star-shaped receiver fan.
 * The fan is represented as centre + perimeter triangles, so this remains exact
 * even when unequal radial extents make the perimeter concave. */
static int q2prox_clip_sky_cell_to_fan_(const vec3_t origin,
                                        const vec3_t normal,
                                        const vec3_t axis_u,
                                        const vec3_t axis_v,
                                        const float (*poly)[2], int np,
                                        float u0, float u1, float v0, float v1,
                                        vec_t *dst, int cap)
{
    q2prox_sky_uv_t pieces[AVFX_SKY_POLY_MAX][8];
    uint8_t counts[AVFX_SKY_POLY_MAX];
    int first_piece = -1;

    for (int k = 0; k < np; k++) {
        const int k1 = (k + 1) % np;
        q2prox_sky_uv_t a[8] = {
            { 0.0f, 0.0f }, { poly[k][0], poly[k][1] },
            { poly[k1][0], poly[k1][1] }
        };
        q2prox_sky_uv_t b[8];
        int n = q2prox_clip_sky_poly_edge_(a, 3, b, 0, u0, true);
        if (n >= 3) n = q2prox_clip_sky_poly_edge_(b, n, a, 0, u1, false);
        if (n >= 3) n = q2prox_clip_sky_poly_edge_(a, n, b, 1, v0, true);
        if (n >= 3) n = q2prox_clip_sky_poly_edge_(b, n, a, 1, v1, false);
        if (n < 3) {
            counts[k] = 0;
            continue;
        }
        counts[k] = (uint8_t)n;
        memcpy(pieces[k], a, n * sizeof(a[0]));
        if (first_piece < 0)
            first_piece = k;
    }
    if (first_piece < 0)
        return 0;

    /* Sample a point guaranteed to lie inside the actual clipped receiver part. */
    q2prox_sky_uv_t sample = { 0.0f, 0.0f };
    for (int j = 0; j < counts[first_piece]; j++) {
        sample.u += pieces[first_piece][j].u;
        sample.v += pieces[first_piece][j].v;
    }
    sample.u /= counts[first_piece];
    sample.v /= counts[first_piece];
    vec3_t sample_world;
    VectorMA(origin, sample.u, axis_u, sample_world);
    VectorMA(sample_world, sample.v, axis_v, sample_world);
    int collected_query = -1;
    if (q2prox_ship_sky_query_collecting) {
        collected_query = q2prox_ship_sky_query_add_(sample_world, normal);
        if (collected_query < 0)
            return 0;
        dst = &q2prox_ship_sky_cell_geometry
            [collected_query * AVFX_SHIP_SKY_CELL_VERTS_MAX * 6];
        cap = AVFX_SHIP_SKY_CELL_VERTS_MAX;
    } else if (!q2prox_puddle_cell_sees_sky_obj_(sample_world, normal)) {
        return 0;
    }

    int nv = 0;
    for (int k = 0; k < np; k++) {
        const int n = counts[k];
        if (n < 3)
            continue;
        for (int j = 1; j + 1 < n && nv + 3 <= cap; j++) {
            const int ids[3] = { 0, j, j + 1 };
            for (int q = 0; q < 3; q++) {
                const q2prox_sky_uv_t uv = pieces[k][ids[q]];
                vec3_t p;
                VectorMA(origin, uv.u, axis_u, p);
                VectorMA(p, uv.v, axis_v, p);
                dst = q2prox_emit_puddle_reflection_mask_vertex(dst, p, 0.0f, 0.0f);
            }
            nv += 3;
        }
    }
    if (collected_query >= 0) {
        q2prox_ship_sky_cell_counts[collected_query] = (uint16_t)nv;
        return 0;
    }
    return nv;
}

static void q2prox_puddle_sky_grid_(const r_avfx_overlay_t *ov,
                                    const vec3_t origin, float hu, float hv,
                                    int *nu_out, int *nv_out)
{
    int nu = AVFX_PUDDLE_SKY_GRID;
    int nv = AVFX_PUDDLE_SKY_GRID;
    const float tan_x = tanf(glr.fd.fov_x * (float)M_PI / 360.0f);
    const float tan_y = tanf(glr.fd.fov_y * (float)M_PI / 360.0f);
    if (glr.fd.width > 0 && glr.fd.height > 0 &&
        tan_x > 0.0001f && tan_y > 0.0001f) {
        float sx[4], sy[4];
        bool projected = true;
        for (int i = 0; i < 4; i++) {
            const float su = (i == 0 || i == 3) ? -hu : hu;
            const float sv = (i < 2) ? -hv : hv;
            vec3_t p, d;
            VectorMA(origin, su, ov->axis_u, p);
            VectorMA(p, sv, ov->axis_v, p);
            VectorSubtract(p, glr.fd.vieworg, d);
            const float z = DotProduct(d, glr.viewaxis[0]);
            if (z <= 1.0f) {
                projected = false;
                break;
            }
            sx[i] = (0.5f - 0.5f * DotProduct(d, glr.viewaxis[1]) /
                              (z * tan_x)) * glr.fd.width;
            sy[i] = (0.5f + 0.5f * DotProduct(d, glr.viewaxis[2]) /
                              (z * tan_y)) * glr.fd.height;
        }
        if (projected) {
            const float u0 = hypotf(sx[1] - sx[0], sy[1] - sy[0]);
            const float u1 = hypotf(sx[2] - sx[3], sy[2] - sy[3]);
            const float v0 = hypotf(sx[3] - sx[0], sy[3] - sy[0]);
            const float v1 = hypotf(sx[2] - sx[1], sy[2] - sy[1]);
            const float upx = max(u0, u1);
            const float vpx = max(v0, v1);
            nu = upx <= 8.0f ? 1 : upx <= 16.0f ? 2 : upx <= 32.0f ? 4 : 6;
            nv = vpx <= 8.0f ? 1 : vpx <= 16.0f ? 2 : vpx <= 32.0f ? 4 : 6;
        }
    }
    *nu_out = nu;
    *nv_out = nv;
}

static void q2prox_puddle_sky_half_extents_(const r_avfx_overlay_t *ov,
                                             float *hu_out, float *hv_out)
{
    float hu = max(ov->extent_u_pos, ov->extent_u_neg);
    float hv = max(ov->extent_v_pos, ov->extent_v_neg);
    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        hu = hv = 0.0f;
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            hu = max(hu, fabsf(r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i]));
            hv = max(hv, fabsf(r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i]));
        }
    }
    *hu_out = max(hu, 1.0f);
    *hv_out = max(hv, 1.0f);
}

static uint64_t q2prox_ship_query_hash_bytes_(uint64_t hash,
                                               const void *data, size_t size)
{
    const byte *bytes = data;
    for (size_t i = 0; i < size; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t q2prox_ship_query_geometry_signature_(void)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = q2prox_ship_query_hash_bytes_(hash,
        &q2prox_puddle_reflect_receiver_count,
        sizeof(q2prox_puddle_reflect_receiver_count));
    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
        const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
        float hu, hv;
        int grid[2];
        vec3_t lifted;
        q2prox_puddle_sky_half_extents_(ov, &hu, &hv);
        VectorMA(ov->origin, 2.0f, ov->normal, lifted);
        q2prox_puddle_sky_grid_(ov, lifted, hu, hv, &grid[0], &grid[1]);
        hash = q2prox_ship_query_hash_bytes_(hash, ov->origin, sizeof(ov->origin));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->normal, sizeof(ov->normal));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->axis_u, sizeof(ov->axis_u));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->axis_v, sizeof(ov->axis_v));
        hash = q2prox_ship_query_hash_bytes_(hash, &ov->extent_u_pos,
            sizeof(float) * 4);
        hash = q2prox_ship_query_hash_bytes_(hash, &ov->flags, sizeof(ov->flags));
        if (ov->flags & R_AVFX_OVERLAY_FAN8)
            hash = q2prox_ship_query_hash_bytes_(hash, ov->fan_extents,
                sizeof(ov->fan_extents));
        hash = q2prox_ship_query_hash_bytes_(hash, grid, sizeof(grid));
    }
    return hash;
}

static uint64_t q2prox_ship_query_topology_signature_(void)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = q2prox_ship_query_hash_bytes_(hash,
        &q2prox_puddle_reflect_receiver_count,
        sizeof(q2prox_puddle_reflect_receiver_count));
    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
        const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
        hash = q2prox_ship_query_hash_bytes_(hash, ov->origin, sizeof(ov->origin));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->normal, sizeof(ov->normal));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->axis_u, sizeof(ov->axis_u));
        hash = q2prox_ship_query_hash_bytes_(hash, ov->axis_v, sizeof(ov->axis_v));
        hash = q2prox_ship_query_hash_bytes_(hash, &ov->seed, sizeof(ov->seed));
    }
    return hash;
}

/* SKY-OBJECT mode emit (PO 2026-07-10): stamp only the sky-seeing part of the
 * puddle so a ship/meteor/comet does not reflect under a locally solid ceiling.
 * Every cell is clipped to the exact receiver fan before its BSP test.  The pass
 * is deterministic, so stamp and un-stamp emit identical geometry. */
static int q2prox_emit_puddle_sky_masked_(const r_avfx_overlay_t *ov,
                                          const vec3_t origin, vec_t *dst, int cap)
{
    float poly[R_AVFX_FAN_N][2];
    int   np;
    float hu = 0.0f, hv = 0.0f;
    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        np = R_AVFX_FAN_N;
        for (int i = 0; i < np; i++) {
            poly[i][0] = r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i];
            poly[i][1] = r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i];
            if (fabsf(poly[i][0]) > hu) hu = fabsf(poly[i][0]);
            if (fabsf(poly[i][1]) > hv) hv = fabsf(poly[i][1]);
        }
    } else {
        np = 4;
        poly[0][0] = -ov->extent_u_neg; poly[0][1] = -ov->extent_v_neg;
        poly[1][0] =  ov->extent_u_pos; poly[1][1] = -ov->extent_v_neg;
        poly[2][0] =  ov->extent_u_pos; poly[2][1] =  ov->extent_v_pos;
        poly[3][0] = -ov->extent_u_neg; poly[3][1] =  ov->extent_v_pos;
        hu = ov->extent_u_pos > ov->extent_u_neg ? ov->extent_u_pos : ov->extent_u_neg;
        hv = ov->extent_v_pos > ov->extent_v_neg ? ov->extent_v_pos : ov->extent_v_neg;
    }
    if (hu < 1.0f) hu = 1.0f;
    if (hv < 1.0f) hv = 1.0f;

    /* Classify at screen-space resolution.  Six cells per axis remain mandatory
     * for a large receiver; tiny/distant puddles cannot display that much mask
     * detail and no longer create dozens of invisible BSP rays per ship.  The
     * projected edge lengths are taken from all four corners, which remains
     * conservative for tilted receivers and permits independent U/V grids. */
    int nu, nv_grid;
    q2prox_puddle_sky_grid_(ov, origin, hu, hv, &nu, &nv_grid);
    const float cw = (2.0f * hu) / nu;
    const float ch = (2.0f * hv) / nv_grid;
    vec_t *start = dst;
    int nv = 0;
    for (int gy = 0; gy < nv_grid; gy++) {
        for (int gx = 0; gx < nu && nv + 6 <= cap; gx++) {
            const float u0 = -hu + gx * cw, u1 = u0 + cw;
            const float v0 = -hv + gy * ch, v1 = v0 + ch;
            const int added = q2prox_clip_sky_cell_to_fan_(origin, ov->normal,
                ov->axis_u, ov->axis_v, poly, np, u0, u1, v0, v1,
                dst, cap - nv);
            dst += added * 6;
            nv += added;
        }
    }
    /* Displace every emitted sky-mask vertex onto the same relief as the visible
     * body (the caller passes the UNLIFTED origin when solid conform is active,
     * so these plane points sample correctly and land on the same surface).
     * NOTE: this covers the serial (non-batched) sky-mask path.  The ship-batch
     * collection path (q2prox_ship_sky_query_collecting) returns 0 cells here and
     * assembles/consumes its own geometry elsewhere — that path is conformed at
     * consume time in q2prox_emit_puddle_reflection_receiver_mask. */
    if (R_AvfxOverlaySolidConformActive(ov)) {
        for (int k = 0; k < nv; k++)
            R_AvfxConformOverlayPoint(ov, start + (size_t)k * 6);
    }
    return nv;
}

static int q2prox_emit_puddle_reflection_receiver_overlay(const r_avfx_overlay_t *ov,
                                                          vec_t *dst,
                                                          float normal_lift,
                                                          int cap)
{
    vec3_t origin;
    /* Solid conform builds from the UNLIFTED plane origin (it adds its own
     * clearance); the flat path keeps the caller's normal lift.  Gate on the
     * EFFECTIVE predicate (not the raw flag) so a set-but-ineffective flag keeps
     * the lift and never sinks the mask below the still-lifted body. */
    if (R_AvfxOverlaySolidConformActive(ov))
        VectorCopy(ov->origin, origin);
    else
        VectorMA(ov->origin, normal_lift, ov->normal, origin);

    if (m_puddle_reflect_puddle_sky_mode)
        return q2prox_emit_puddle_sky_masked_(ov, origin, dst, cap);
    return q2prox_emit_puddle_full_fan_(ov, origin, dst, cap);
}

static int q2prox_emit_puddle_reflection_receiver_mask_raw_(vec_t *dst,
                                                            float normal_lift)
{
    int numverts = 0;

    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++) {
        const r_avfx_overlay_t *ov = &q2prox_puddle_reflect_receivers[i];
        /* Room for at least one triangle-pair; the emit caps itself to `cap`
         * verts (a sky-masked straddling puddle may want up to GRID*GRID*6). */
        const int cap = TESS_MAX_VERTICES - numverts;
        if (cap < 6)
            break;
        numverts += q2prox_emit_puddle_reflection_receiver_overlay(ov,
            dst + numverts * 6, normal_lift, cap);
    }

    if (numverts > 0 || q2prox_ship_sky_query_collecting)
        return numverts;

    vec3_t origin;
    r_avfx_overlay_t fallback = { 0 };
    VectorCopy(m_puddle_reflect_mask_origin, fallback.origin);
    VectorCopy(m_puddle_reflect_mask_normal, fallback.normal);
    VectorCopy(m_puddle_reflect_mask_axis_u, fallback.axis_u);
    VectorCopy(m_puddle_reflect_mask_axis_v, fallback.axis_v);
    fallback.kind = AVFX_OVERLAY_PUDDLE;
    fallback.flags = R_AVFX_OVERLAY_FAN8;
    fallback.extent_u_pos = m_puddle_reflect_mask_radius;
    fallback.extent_u_neg = m_puddle_reflect_mask_radius;
    fallback.extent_v_pos = m_puddle_reflect_mask_radius;
    fallback.extent_v_neg = m_puddle_reflect_mask_radius;
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        fallback.fan_extents[i] = m_puddle_reflect_mask_radius;
    fallback.rgba.u32 = U32_WHITE;
    VectorMA(fallback.origin, normal_lift, fallback.normal, origin);
    (void)origin;

    return q2prox_emit_puddle_reflection_receiver_overlay(&fallback,
                                                          dst,
                                                          normal_lift,
                                                          TESS_MAX_VERTICES);
}

static int q2prox_emit_puddle_reflection_receiver_mask(vec_t *dst,
                                                       float normal_lift)
{
    const bool directional_ship = m_puddle_reflect_puddle_sky_mode &&
        (m_puddle_reflect_water_sky_dir[0] ||
         m_puddle_reflect_water_sky_dir[1] ||
         m_puddle_reflect_water_sky_dir[2]);
    /* The ship-sky batch geometry is collected FLAT (the collecting pass returns
     * 0 cells from the serial emit, so its per-vertex solid conform never runs)
     * and mixes cells from several puddle receivers, so it cannot be conformed at
     * consume time with a single ref.  When any receiver is solid-conform-active,
     * skip the batch cache and take the serial path, which conforms each vertex
     * correctly.  Off-by-default directional-ship puddle reflections only, so the
     * lost batch reuse costs nothing in the shipped config. */
    bool any_solid_receiver = false;
    for (int i = 0; i < q2prox_puddle_reflect_receiver_count; i++)
        if (R_AvfxOverlaySolidConformActive(&q2prox_puddle_reflect_receivers[i])) {
            any_solid_receiver = true;
            break;
        }
    if (directional_ship && q2prox_ship_sky_batch_ready && glr.ent
     && !any_solid_receiver) {
        for (int i = 0; i < q2prox_ship_sky_batch_count; i++) {
            if (q2prox_ship_sky_batch_entities[i] != glr.ent)
                continue;
            /* The common batch anchor must match the setup direction.  If a
             * dynamic receiver change makes it differ, fall back to the exact
             * serial path for this ship instead of consuming a stale mask. */
            if (DotProduct(q2prox_ship_sky_batch_dirs[i],
                           m_puddle_reflect_water_sky_dir) < 0.99999f)
                break;
            const int numverts = q2prox_ship_sky_batch_geometry_counts[i];
            if (numverts > 0) {
                memcpy(dst,
                       &q2prox_ship_sky_batch_geometry
                           [i * TESS_MAX_VERTICES * 6],
                       (size_t)numverts * 6 * sizeof(GLfloat));
            }
            return numverts;
        }
    }
    return q2prox_emit_puddle_reflection_receiver_mask_raw_(dst, normal_lift);
}

static bool q2prox_puddle_reflection_source_visible(float radius)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return true;

    const float off = Q_clipf(radius * 0.35f, 4.0f, 36.0f);
    const float z0 = Q_clipf(radius * 0.20f, 6.0f, 28.0f);
    const float z1 = Q_clipf(radius * 0.65f, 12.0f, 64.0f);
    const vec3_t offsets[] = {
        {  0.0f,  0.0f, z0 },
        {  0.0f,  0.0f, z1 },
        {  off,   0.0f, z0 },
        { -off,   0.0f, z0 },
        {  0.0f,  off,  z0 },
        {  0.0f, -off,  z0 },
    };

    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        vec3_t end;
        VectorAdd(origin, offsets[i], end);

        trace_t tr;
        CM_BoxTrace(&tr, glr.fd.vieworg, end, vec3_origin, vec3_origin,
                    bsp->nodes, MASK_SOLID, glr.fd.extended);
        if (tr.fraction >= 0.985f)
            return true;
    }

    return false;
}

static void q2prox_puddle_reflection_axes_from_normal(const vec3_t normal,
                                                      vec3_t axis_u,
                                                      vec3_t axis_v)
{
    MakeNormalVectors(normal, axis_u, axis_v);
    if (VectorNormalize(axis_u) < 0.001f)
        VectorSet(axis_u, 1.0f, 0.0f, 0.0f);
    if (VectorNormalize(axis_v) < 0.001f)
        VectorSet(axis_v, 0.0f, 1.0f, 0.0f);
}

/* AVFX Planet Reflection — expose the collected visible BSP water faces as flat
 * receivers so the planet module (avfx_planet_reflection.c) can reflect Earth/Moon
 * in water with the SAME per-pixel reflected-ray + BSP visibility as puddles (PO
 * 2026-07-10: water must look identical to puddles).  Each receiver is the water
 * face's centroid + up-normal + in-plane axes + per-axis half-extents (tight box in
 * the water plane so the soft quad hugs the polygon).  The faces are collected by
 * R_AvfxWaterReflectAddFace when water model reflection OR planet-water is wanted. */
int R_AvfxWaterReflectReceiverCount(void)
{
    return q2prox_water_reflect_face_count;
}

bool R_AvfxWaterReflectGetReceiver(int index, vec3_t origin, vec3_t normal,
                                   vec3_t axis_u, vec3_t axis_v,
                                   float *ru_out, float *rv_out)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || index < 0 || index >= q2prox_water_reflect_face_count)
        return false;
    const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[index];
    const mface_t *f = e->face;
    if (!f || f->numsurfedges < 3)
        return false;

    VectorCopy(e->normal, normal);
    q2prox_puddle_reflection_axes_from_normal(e->normal, axis_u, axis_v);

    vec3_t c;
    VectorClear(c);
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = q2prox_water_face_vertex(bsp, f, i);
        VectorAdd(c, v->point, c);
    }
    VectorScale(c, 1.0f / (float)f->numsurfedges, c);
    VectorCopy(c, origin);

    float ru = 1.0f, rv = 1.0f;
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = q2prox_water_face_vertex(bsp, f, i);
        vec3_t d;
        VectorSubtract(v->point, c, d);
        const float au = fabsf(DotProduct(d, axis_u));
        const float av = fabsf(DotProduct(d, axis_v));
        if (au > ru) ru = au;
        if (av > rv) rv = av;
    }
    if (ru_out) *ru_out = ru;
    if (rv_out) *rv_out = rv;
    return true;
}

/* Codex 2026-07-10 (#2) — expose a water receiver's ACTUAL face polygon (world-space
 * verts in winding order + centroid) so the planet composite can clip the reflection
 * to the real polygon (a center fan from the centroid) instead of an axis-aligned
 * bounding quad that would spill onto dry floor / outside triangular faces.  Returns
 * the vertex count (0 = invalid index / too many verts for the caller buffer). */
int R_AvfxWaterReflectGetFacePolygon(int index, vec3_t centroid,
                                     vec3_t *verts, int max_verts)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || index < 0 || index >= q2prox_water_reflect_face_count)
        return 0;
    const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[index];
    const mface_t *f = e->face;
    if (!f || f->numsurfedges < 3 || !verts || max_verts < f->numsurfedges)
        return 0;

    vec3_t c;
    VectorClear(c);
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = q2prox_water_face_vertex(bsp, f, i);
        VectorCopy(v->point, verts[i]);
        VectorAdd(c, v->point, c);
    }
    VectorScale(c, 1.0f / (float)f->numsurfedges, c);
    if (centroid)
        VectorCopy(c, centroid);
    return f->numsurfedges;
}

int R_AvfxWaterReflectEmitTessVertices(int index, vec_t *dst, int capacity)
{
    if (index < 0 || index >= q2prox_water_reflect_face_count || !dst
        || capacity <= 0)
        return 0;
    const mface_t *face = q2prox_water_reflect_faces[index].face;
    return face ? Q2PX_BspTess_EmitWaterReflectionVertices(face, dst, capacity) : 0;
}

static float q2prox_query_puddle_field_coverage(const vec3_t center,
                                                const vec3_t normal,
                                                float radius,
                                                const vec3_t axis_u,
                                                const vec3_t axis_v)
{
    const float sample_r = Q_clipf(radius * 0.20f, 4.0f, 16.0f);
    static const float samples[][2] = {
        {  0.0f,  0.0f },
        {  1.0f,  0.0f }, { -1.0f,  0.0f },
        {  0.0f,  1.0f }, {  0.0f, -1.0f },
        {  0.7f,  0.7f }, { -0.7f,  0.7f },
        {  0.7f, -0.7f }, { -0.7f, -0.7f },
    };

    float best = 0.0f;
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        vec3_t p;
        VectorMA(center, samples[i][0] * sample_r, axis_u, p);
        VectorMA(p,      samples[i][1] * sample_r, axis_v, p);
        best = max(best, AVFX_Field_QueryCoverage(AVFX_FIELD_PUDDLE, p, normal));
        best = max(best, AVFX_Field_QueryCoverage(AVFX_FIELD_RUNOFF, p, normal));
    }
    return Q_clipf(best, 0.0f, 1.0f);
}

static void q2prox_alias_local_to_world(const vec3_t local, vec3_t out)
{
    out[0] = glr.entaxis[0][0] * local[0] + glr.entaxis[1][0] * local[1]
           + glr.entaxis[2][0] * local[2] + glr.ent->origin[0];
    out[1] = glr.entaxis[0][1] * local[0] + glr.entaxis[1][1] * local[1]
           + glr.entaxis[2][1] * local[2] + glr.ent->origin[1];
    out[2] = glr.entaxis[0][2] * local[0] + glr.entaxis[1][2] * local[1]
           + glr.entaxis[2][2] * local[2] + glr.ent->origin[2];
}

/* Signed distance from the receiver plane to the lowest point of the alias
 * model's actual frame bounds.  aliasradius is a culling sphere: subtracting it
 * from the entity origin puts tall actors far below their real feet and rejects
 * otherwise valid rain/Contact reflections.  Union old/new frame bounds so an
 * animated extremity cannot cross the plane between selector and replay. */
static float q2prox_alias_receiver_bottom_height(const model_t *model,
                                                  const vec3_t plane_point,
                                                  const vec3_t plane_normal)
{
    if (!model || model->type != MOD_ALIAS || !glr.ent)
        return FLT_MAX;

    const maliasframe_t *newframe = &model->frames[newframenum];
    const maliasframe_t *oldframe = &model->frames[oldframenum];
    vec3_t mins, maxs;
    if (oldframenum == newframenum) {
        VectorCopy(newframe->bounds[0], mins);
        VectorCopy(newframe->bounds[1], maxs);
    } else {
        for (int i = 0; i < 3; i++) {
            mins[i] = min(newframe->bounds[0][i], oldframe->bounds[0][i]);
            maxs[i] = max(newframe->bounds[1][i], oldframe->bounds[1][i]);
        }
    }

    float bottom_height = FLT_MAX;
    for (int xi = 0; xi < 2; xi++) {
        for (int yi = 0; yi < 2; yi++) {
            for (int zi = 0; zi < 2; zi++) {
                const vec3_t local = {
                    xi ? maxs[0] : mins[0],
                    yi ? maxs[1] : mins[1],
                    zi ? maxs[2] : mins[2]
                };
                vec3_t world, from_plane;
                q2prox_alias_local_to_world(local, world);
                VectorSubtract(world, plane_point, from_plane);
                bottom_height = min(bottom_height,
                                    DotProduct(from_plane, plane_normal));
            }
        }
    }
    return bottom_height;
}

static void q2prox_puddle_reflection_expand_receiver_point(
        const vec3_t p, const vec3_t plane_point,
        float *min_u, float *min_v, float *max_u, float *max_v, int *hits)
{
    vec3_t d;
    VectorSubtract(p, plane_point, d);
    const float u = DotProduct(d, m_puddle_reflect_mask_axis_u);
    const float v = DotProduct(d, m_puddle_reflect_mask_axis_v);
    *min_u = min(*min_u, u); *min_v = min(*min_v, v);
    *max_u = max(*max_u, u); *max_v = max(*max_v, v);
    (*hits)++;
}

static void q2prox_update_puddle_reflection_receiver_from_model(const model_t *model,
                                                                const vec3_t plane_normal,
                                                                const vec3_t plane_point)
{
    if (!model || model->type != MOD_ALIAS)
        return;

    const maliasframe_t *newframe = &model->frames[newframenum];
    const maliasframe_t *oldframe = &model->frames[oldframenum];
    vec3_t mins, maxs;
    if (oldframenum == newframenum) {
        VectorCopy(newframe->bounds[0], mins);
        VectorCopy(newframe->bounds[1], maxs);
    } else {
        for (int i = 0; i < 3; i++) {
            mins[i] = min(newframe->bounds[0][i], oldframe->bounds[0][i]);
            maxs[i] = max(newframe->bounds[1][i], oldframe->bounds[1][i]);
        }
    }

    float min_u =  999999.0f, min_v =  999999.0f;
    float max_u = -999999.0f, max_v = -999999.0f;
    int hits = 0;

    for (int xi = 0; xi < 2; xi++) {
        for (int yi = 0; yi < 2; yi++) {
            for (int zi = 0; zi < 2; zi++) {
                vec3_t local = {
                    xi ? maxs[0] : mins[0],
                    yi ? maxs[1] : mins[1],
                    zi ? maxs[2] : mins[2]
                };
                vec3_t world, on_plane;
                q2prox_alias_local_to_world(local, world);
                const float plane_dist = DotProduct(world, plane_normal)
                                       - DotProduct(plane_point, plane_normal);
                VectorMA(world, -plane_dist, plane_normal, on_plane);
                q2prox_puddle_reflection_expand_receiver_point(on_plane, plane_point,
                                                               &min_u, &min_v,
                                                               &max_u, &max_v,
                                                               &hits);

                /* Q2PRO-X AVFX 1.4 — the receiver footprint is the model's own
                 * silhouette projected straight DOWN onto the contact plane,
                 * exactly where the shadow lands.  The old code additionally
                 * projected the mirrored bbox toward the eye (t up to 8x the
                 * contact distance), which slid the footprint with the player
                 * and let it reach into distant / lower-floor puddles — the
                 * source of the 21:53 cross-floor wallhack and of the wide,
                 * overlapping footprints that made nearby pickups fight.  PO
                 * rule: a reflection may exist ONLY in the puddle directly
                 * under the model (same X-Y as the shadow), so the receiver
                 * must NOT grow toward the viewer. */
            }
        }
    }

    if (hits < 2)
        return;

    /* Keep X/Y anchored at the model's contact point, like projected shadows do,
     * and keep the radius TIGHT — it is the model's own silhouette extent over
     * the contact point (the shadow footprint), plus a small margin.  Never the
     * old 640-unit disk: that spread the reflection far past the shadow, slid it
     * with the player, and reached other puddles.  The mirrored alias mesh that
     * draws through this receiver is model-sized, so this only needs to contain
     * the model's own projection — anything wider violates the PO rule and lets
     * pickups fight. */
    const float max_u_abs = max(fabsf(min_u), fabsf(max_u));
    const float max_v_abs = max(fabsf(min_v), fabsf(max_v));
    const float projected_radius = sqrtf(max_u_abs * max_u_abs
                                       + max_v_abs * max_v_abs);
    const float footprint = Q_clipf(projected_radius + Q_clipf(aliasradius * 0.35f, 6.0f, 18.0f),
                                    Q_clipf(aliasradius, 12.0f, 40.0f),
                                    Q_clipf(aliasradius * 2.5f, 48.0f, 112.0f));
    VectorCopy(plane_point, m_puddle_reflect_mask_origin);
    m_puddle_reflect_mask_radius = footprint;
}

/* ---- Q2PRO-X AVFX 1.4: puddle model-reflection wetness stability + trace ----
 *
 * The condump proved the reflection drops out at puddle DETECTION
 * (candidates -> puddles), not at the GL draw (stencil==draws).  The organic
 * runoff puddle overlays churn every frame (spawn/move/expire), so the per-frame
 * lookup can momentarily lose the stamp under a pickup that is plainly over a
 * puddle -> its reflection flickers, and two nearby pickups alternate.  Persist a
 * small ring of recently-confirmed wet contact points and treat a model as wet if
 * it sits on one, debouncing the churn.  This only ADDS persistence; it never
 * removes a reflection that currently qualifies, so it cannot worsen any existing
 * bug. */
#define Q2PROX_WET_CACHE_N       48
#define Q2PROX_WET_CACHE_FRAMES  12u     /* ~0.2 s @ 60 fps */
#define Q2PROX_WET_CACHE_RADIUS  40.0f
static struct {
    vec3_t   pos;
    vec3_t   normal;
    unsigned expiry_frame;
    float    coverage;
} q2prox_wet_cache[Q2PROX_WET_CACHE_N];
static int q2prox_wet_cache_head;

static void q2prox_wet_cache_store(const vec3_t pos, const vec3_t normal, float coverage)
{
    const int i = q2prox_wet_cache_head;
    VectorCopy(pos, q2prox_wet_cache[i].pos);
    VectorCopy(normal, q2prox_wet_cache[i].normal);
    q2prox_wet_cache[i].expiry_frame = glr.drawframe + Q2PROX_WET_CACHE_FRAMES;
    q2prox_wet_cache[i].coverage = coverage;
    q2prox_wet_cache_head = (i + 1) % Q2PROX_WET_CACHE_N;
}

static bool q2prox_wet_cache_lookup(const vec3_t pos, const vec3_t normal, float *coverage_out)
{
    float best = 0.0f;
    bool hit = false;
    for (int i = 0; i < Q2PROX_WET_CACHE_N; i++) {
        if (q2prox_wet_cache[i].expiry_frame < glr.drawframe)
            continue;
        if (DotProduct(q2prox_wet_cache[i].normal, normal) < 0.90f)
            continue;
        vec3_t d;
        VectorSubtract(pos, q2prox_wet_cache[i].pos, d);
        if (VectorLength(d) > Q2PROX_WET_CACHE_RADIUS)
            continue;
        hit = true;
        best = max(best, q2prox_wet_cache[i].coverage);
    }
    if (hit && coverage_out)
        *coverage_out = best;
    return hit;
}

/* Bounded per-candidate detection trace: `set cl_avfx_mr_trace 200` logs the next
 * 200 detection decisions then auto-stops (no console spam), so the exact reason a
 * given rocket/ammo flickers is captured instead of guessed. */
static cvar_t      *q2prox_mr_trace_cv;
static int          q2prox_mr_trace_seen;
static int          q2prox_mr_trace_budget;
static const char  *q2prox_mr_trace_name;

static bool q2prox_mr_trace_on(void)
{
    if (!q2prox_mr_trace_cv)
        q2prox_mr_trace_cv = Cvar_FindVar("cl_avfx_mr_trace");
    const int v = q2prox_mr_trace_cv ? q2prox_mr_trace_cv->integer : 0;
    if (v != q2prox_mr_trace_seen) {
        q2prox_mr_trace_seen = v;
        q2prox_mr_trace_budget = (v > 0) ? min(v, 4000) : 0;
    }
    return q2prox_mr_trace_budget > 0;
}

/* Visual diagnostic.  `set cl_avfx_mr_debug 1` paints every reflected model a
 * distinct solid bright colour (skin ignored) so it is instantly visible which
 * models actually draw a reflection and where.  `2` additionally ignores the
 * stencil window (raw mirror geometry) — comparing 1 vs 2 separates an empty
 * stencil from a missing geometry/draw. */
static int q2prox_mr_debug_value(void)
{
    static cvar_t *cv;
    if (!cv)
        cv = Cvar_FindVar("cl_avfx_mr_debug");
    return cv ? cv->integer : 0;
}

/* Footprint widening for the contact floor-face stencil window.  The reflection
 * of an ELEVATED pickup spans several floor tiles, but the single contact BSP
 * tile clips it (the reported "reflection cut by an invisible line at a tile
 * seam").  Scaling the contact face UP about the contact point — in-plane, so
 * the LEQUAL depth test still rejects walls / higher floors (no wallhack) —
 * widens the window across neighbouring same-floor tiles.  Live-tunable:
 * `set cl_avfx_mr_face_scale 4` (0/unset -> default 3.0; 1 = original tile). */
static float q2prox_mr_face_scale(void)
{
    static cvar_t *cv;
    if (!cv)
        cv = Cvar_FindVar("cl_avfx_mr_face_scale");
    const float v = cv ? cv->value : 0.0f;
    if (v < 0.5f)
        return 1.0f;          /* default: natural wet-receiver-union size */
    return min(v, 16.0f);
}

static bool q2prox_find_puddle_under_model(float *coverage_out,
                                           const r_avfx_overlay_t **overlay_out,
                                           const vec3_t surf_normal,
                                           const vec3_t fallback_axis_u,
                                           const vec3_t fallback_axis_v)
{
    if (coverage_out)
        *coverage_out = 0.0f;
    if (overlay_out)
        *overlay_out = NULL;
    if (!glr.lightpoint.surf)
        return false;

    const float strict_margin = Q_clipf(aliasradius * 0.30f, 6.0f, 20.0f);
    const float max_plane_dist = 18.0f;
    const r_avfx_overlay_t *best = NULL;
    float best_score = 0.0f;
    const float field_cov = q2prox_query_puddle_field_coverage(glr.lightpoint.pos,
                                                               surf_normal,
                                                               aliasradius,
                                                               fallback_axis_u,
                                                               fallback_axis_v);

    if (glr.fd.num_avfx_overlays && glr.fd.avfx_overlays) {
        for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
            const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
            if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE)
                continue;
            if (!Q2PX_PuddleReflectionReceiverEligible(ov->normal))
                continue;
            if (fabsf(DotProduct(ov->normal, surf_normal)) < 0.90f)
                continue;

            vec3_t plane_delta;
            VectorSubtract(glr.lightpoint.pos, ov->origin, plane_delta);
            if (fabsf(DotProduct(plane_delta, ov->normal)) > max_plane_dist)
                continue;

            float dist2 = 0.0f;
            const bool strict_hit = q2prox_point_in_puddle_overlay(ov,
                                                                   glr.lightpoint.pos,
                                                                   &glr.lightpoint.plane,
                                                                   strict_margin);
            if (!strict_hit)
                continue;

            const float r = q2prox_puddle_overlay_radius(ov) + strict_margin;
            float score = 1.0f - Q_clipf(dist2 / max(r * r, 1.0f), 0.0f, 1.0f);
            score = Q_clipf(score, 0.35f, 1.0f);

            if (!best || score > best_score) {
                best = ov;
                best_score = score;
            }
        }
    }

    bool cache_hit = false;
    if (field_cov > 0.02f) {
        /* The wetness field is sampled only inside the model's own contact
         * footprint.  It may confirm a valid reflection even when the current
         * organic overlay fan list does not expose a stable exact-hit stamp;
         * the receiver remains local, so this cannot draw into a distant
         * foreground puddle. */
        best_score = max(best_score, 0.40f + 0.45f * field_cov);
    } else if (!best) {
        /* Neither a live overlay stamp nor the field confirms wet THIS frame.
         * Before giving up, consult the temporal hysteresis cache: if this exact
         * contact spot was confirmed wet within the last ~0.2 s, keep reflecting
         * so the organic-overlay churn cannot flicker / alternate the pickups. */
        float cached_cov = 0.0f;
        if (q2prox_wet_cache_lookup(glr.lightpoint.pos, surf_normal, &cached_cov)) {
            best_score = max(best_score, cached_cov);
            cache_hit = true;
        } else {
            if (q2prox_mr_trace_on()) {
                q2prox_mr_trace_budget--;
                Com_Printf("MRTRACE %s: NO-PUDDLE overlay=n fieldcov=%.3f cache=n\n",
                           q2prox_mr_trace_name ? q2prox_mr_trace_name : "?", field_cov);
            }
            return false;
        }
    }

    const float final_cov = Q_clipf(best_score, 0.35f, 1.0f);
    /* Record this confirmed-wet contact so a momentary detection miss next frame
     * is bridged by the hysteresis window above. */
    q2prox_wet_cache_store(glr.lightpoint.pos, surf_normal, final_cov);

    if (q2prox_mr_trace_on()) {
        q2prox_mr_trace_budget--;
        Com_Printf("MRTRACE %s: PUDDLE overlay=%s fieldcov=%.3f cache=%s cov=%.2f\n",
                   q2prox_mr_trace_name ? q2prox_mr_trace_name : "?",
                   best ? "y" : "n", field_cov, cache_hit ? "y" : "n", final_cov);
    }

    if (coverage_out)
        *coverage_out = final_cov;
    if (overlay_out)
        *overlay_out = best;
    return true;
}

/* TZ 2026-07-08 — AVFX sky spaceships reflect as SKY objects: they fly high in the
 * sky with no puddle "under" them (the item contact mechanism can't find one), so
 * we reflect them about a VISIBLE puddle's plane instead.  v1: pick the largest
 * horizontal puddle overlay this frame (the one the player is most likely looking
 * into).  Returns NULL when no puddle is visible. */
static const r_avfx_overlay_t *q2prox_find_ship_reflection_puddle(void)
{
    const r_avfx_overlay_t *best = NULL;
    float best_r = 0.0f;
    if (glr.fd.num_avfx_overlays && glr.fd.avfx_overlays) {
        for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
            const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
            if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE)
                continue;
            if (!Q2PX_PuddleReflectionReceiverEligible(ov->normal))
                continue;
            if (!q2prox_puddle_reflect_sees_sky_i(i, ov->origin, ov->normal))
                continue;                        /* ships mirror only about sky-seeing puddles */
            const float r = q2prox_puddle_overlay_radius(ov);
            if (!best || r > best_r) { best = ov; best_r = r; }
        }
    }
    return best;
}

/* Build all directional ship visibility in one worker dispatch.  The old path
 * dispatched and joined the pool once per ship, so synchronization dominated
 * the BSP work as ship count rose.  Receiver sample points are common to every
 * ship; only the direction differs. */
static void q2prox_prepare_ship_reflection_batch(void)
{
    q2prox_reset_ship_reflection_batch();
    if (AVFX_Jobs_GetWorkerCount() <= 0 ||
        !q2prox_puddle_reflection_cvar_on(
            "cl_avfx_rain_puddle_model_reflection_ships"))
        return;

    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->nodes)
        return;

    for (entity_t *ent = glr.ents.opaque; ent; ent = ent->next) {
        if (!(ent->flags & RF_AVFX_SKY_CROSS) || (ent->model & BIT(31)))
            continue;
        if (q2prox_ship_sky_batch_count >= AVFX_SHIP_REFLECT_BATCH_MAX)
            break;
        q2prox_ship_sky_batch_entities[q2prox_ship_sky_batch_count++] = ent;
    }
    if (q2prox_ship_sky_batch_count <= 0)
        return;

    const r_avfx_overlay_t *anchor = q2prox_find_ship_reflection_puddle();
    if (!anchor) {
        q2prox_ship_sky_batch_count = 0;
        return;
    }

    const lightpoint_t saved_lightpoint = glr.lightpoint;
    GL_QueryLightPoint(anchor->origin);
    const int receiver_count = glr.lightpoint.surf
        ? q2prox_collect_all_visible_puddles(NULL) : 0;
    if (!glr.lightpoint.surf || receiver_count <= 0) {
        glr.lightpoint = saved_lightpoint;
        q2prox_ship_sky_batch_count = 0;
        return;
    }

    q2prox_ship_reflect_context_lightpoint = glr.lightpoint;
    q2prox_ship_reflect_context_anchor = *anchor;
    q2prox_ship_reflect_context_receiver_count = receiver_count;
    memcpy(q2prox_ship_reflect_context_receivers,
           q2prox_puddle_reflect_receivers,
           (size_t)receiver_count * sizeof(q2prox_puddle_reflect_receivers[0]));
    memcpy(q2prox_ship_reflect_context_scores,
           q2prox_puddle_reflect_receiver_scores,
           (size_t)receiver_count * sizeof(q2prox_puddle_reflect_receiver_scores[0]));
    q2prox_ship_reflect_context_ready = true;

    int retained = 0;
    for (int i = 0; i < q2prox_ship_sky_batch_count; i++) {
        vec3_t dir;
        VectorSubtract(q2prox_ship_sky_batch_entities[i]->origin,
                       glr.lightpoint.pos, dir);
        if (VectorNormalize(dir) <= 0.001f)
            continue;
        q2prox_ship_sky_batch_entities[retained] =
            q2prox_ship_sky_batch_entities[i];
        VectorCopy(dir, q2prox_ship_sky_batch_dirs[retained]);
        retained++;
    }
    q2prox_ship_sky_batch_count = retained;
    glr.lightpoint = saved_lightpoint;
    if (q2prox_ship_sky_batch_count <= 0)
        return;

    const bool saved_sky_mode = m_puddle_reflect_puddle_sky_mode;
    vec3_t saved_sky_dir;
    VectorCopy(m_puddle_reflect_water_sky_dir, saved_sky_dir);
    m_puddle_reflect_puddle_sky_mode = true;
    VectorSet(m_puddle_reflect_water_sky_dir, 0.0f, 0.0f, 1.0f);
    const uint64_t query_signature =
        q2prox_ship_query_geometry_signature_();
    const uint64_t query_topology =
        q2prox_ship_query_topology_signature_();
    if (q2prox_ship_sky_query_cache_valid &&
        q2prox_ship_sky_query_cache_signature == query_signature) {
        q2prox_ship_sky_query_count =
            q2prox_ship_sky_query_cache_count;
        r_avfx_ship_reflect_query_cache_hits++;
    } else if (q2prox_ship_sky_query_cache_valid &&
               q2prox_ship_sky_query_cache_stale_allowed &&
               q2prox_ship_sky_query_cache_topology == query_topology) {
        q2prox_ship_sky_query_count =
            q2prox_ship_sky_query_cache_count;
        q2prox_ship_sky_query_cache_stale_allowed = false;
        r_avfx_ship_reflect_query_cache_stale_hits++;
    } else {
        q2prox_ship_sky_query_count = 0;
        q2prox_ship_sky_query_collecting = true;
        q2prox_emit_puddle_reflection_receiver_mask_raw_(tess.vertices, 2.0f);
        q2prox_ship_sky_query_collecting = false;
        q2prox_ship_sky_query_cache_signature = query_signature;
        q2prox_ship_sky_query_cache_topology = query_topology;
        q2prox_ship_sky_query_cache_count = q2prox_ship_sky_query_count;
        q2prox_ship_sky_query_cache_valid =
            q2prox_ship_sky_query_count > 0;
        q2prox_ship_sky_query_cache_stale_allowed =
            q2prox_ship_sky_query_cache_valid;
        r_avfx_ship_reflect_query_cache_builds++;
    }
    r_avfx_ship_reflect_sky_queries =
        (unsigned)q2prox_ship_sky_query_count;
    m_puddle_reflect_puddle_sky_mode = saved_sky_mode;
    VectorCopy(saved_sky_dir, m_puddle_reflect_water_sky_dir);
    if (q2prox_ship_sky_query_count <= 0) {
        q2prox_ship_sky_batch_count = 0;
        return;
    }

    q2prox_ship_sky_job_t job = { 0 };
    job.headnode = bsp->nodes;
    job.extended = glr.fd.extended;
    job.query_count = q2prox_ship_sky_query_count;
    const int total = q2prox_ship_sky_batch_count * q2prox_ship_sky_query_count;
    const uint64_t t0 = Sys_Microseconds();
    AVFX_Jobs_RunRangeEx(q2prox_ship_sky_trace_worker_, &job, total, 128);
    r_avfx_ship_reflect_batch_participants =
        (unsigned)AVFX_Jobs_LastJobActiveCount();
    AVFX_Jobs_RunRangeEx(q2prox_ship_sky_build_mask_worker_, NULL,
                         q2prox_ship_sky_batch_count, 1);
    const unsigned batch_us = (unsigned)(Sys_Microseconds() - t0);
    r_avfx_ship_reflect_mask_us += batch_us;
    r_avfx_ship_reflect_batch_wall_us = batch_us;
    r_avfx_ship_reflect_sky_traces += (unsigned)total;
    q2prox_ship_sky_batch_ready = true;
}

static q2prox_ordinary_reflect_cache_t *
q2prox_ordinary_reflect_cache_find_(const model_t *model)
{
    if (!glr.ent)
        return NULL;
    for (int i = 0; i < q2prox_ordinary_reflect_cache_count; i++) {
        q2prox_ordinary_reflect_cache_t *entry =
            &q2prox_ordinary_reflect_cache[i];
        if (!entry->valid || entry->model != model ||
            entry->aliasradius != aliasradius)
            continue;
        if (memcmp(entry->setup_origin, origin, sizeof(vec3_t)) ||
            memcmp(entry->ent_origin, glr.ent->origin, sizeof(vec3_t)) ||
            memcmp(entry->entaxis, glr.entaxis, sizeof(entry->entaxis)))
            continue;
        return entry;
    }
    return NULL;
}

static void q2prox_ordinary_reflect_cache_restore_(
        q2prox_ordinary_reflect_cache_t *entry, float *alpha_out)
{
    memcpy(m_puddle_reflect_model, entry->reflect_model,
           sizeof(m_puddle_reflect_model));
    memcpy(m_puddle_reflect_view, entry->reflect_view,
           sizeof(m_puddle_reflect_view));
    VectorCopy(entry->mask_origin, m_puddle_reflect_mask_origin);
    VectorCopy(entry->mask_normal, m_puddle_reflect_mask_normal);
    VectorCopy(entry->mask_axis_u, m_puddle_reflect_mask_axis_u);
    VectorCopy(entry->mask_axis_v, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius = entry->mask_radius;
    m_puddle_reflect_puddle_sky_mode = false;
    VectorClear(m_puddle_reflect_water_sky_dir);
    *alpha_out = entry->alpha;
    q2prox_ordinary_reflect_cache_current = entry;
}

static void q2prox_ordinary_reflect_cache_store_(const model_t *model,
                                                 float alpha)
{
    if (!glr.ent ||
        q2prox_ordinary_reflect_cache_count >= Q2PROX_ORDINARY_REFLECT_CACHE_MAX)
        return;
    q2prox_ordinary_reflect_cache_t *entry =
        &q2prox_ordinary_reflect_cache[q2prox_ordinary_reflect_cache_count];
    entry->valid = false;
    entry->model = model;
    VectorCopy(origin, entry->setup_origin);
    VectorCopy(glr.ent->origin, entry->ent_origin);
    memcpy(entry->entaxis, glr.entaxis, sizeof(entry->entaxis));
    entry->aliasradius = aliasradius;
    entry->alpha = alpha;
    memcpy(entry->reflect_model, m_puddle_reflect_model,
           sizeof(entry->reflect_model));
    memcpy(entry->reflect_view, m_puddle_reflect_view,
           sizeof(entry->reflect_view));
    VectorCopy(m_puddle_reflect_mask_origin, entry->mask_origin);
    VectorCopy(m_puddle_reflect_mask_normal, entry->mask_normal);
    VectorCopy(m_puddle_reflect_mask_axis_u, entry->mask_axis_u);
    VectorCopy(m_puddle_reflect_mask_axis_v, entry->mask_axis_v);
    entry->mask_radius = m_puddle_reflect_mask_radius;
    entry->geometry_count = q2prox_emit_puddle_reflection_receiver_mask_raw_(
        entry->geometry, 2.0f);
    if (entry->geometry_count <= 0)
        return;
    entry->valid = true;
    q2prox_ordinary_reflect_cache_count++;
    r_avfx_ordinary_reflect_cache_builds++;
    q2prox_ordinary_reflect_cache_current = entry;
}

typedef struct {
    r_avfx_overlay_t preferred_storage;
    const r_avfx_overlay_t *preferred;
    const mface_t *contact_surf;
    cplane_t plane;
    vec3_t contact;
    vec3_t normal;
    vec3_t axis_u;
    vec3_t axis_v;
    float mask_radius;
    float coverage;
    float height;
    float quality_fade;
    int contact_stain_count;
    int contact_receiver_cap;
    bool ship;
    bool shared_ship_context;
} q2prox_puddle_model_receiver_t;

/* Contact supplies blood footprints, rain supplies wet overlays, but neither
 * owns a renderer.  This selector only adapts Contact records into the common
 * puddle receiver contract; stencil, mirror matrix, contact fade, LOD and model
 * replay are all performed once below. */
static bool q2prox_select_contact_puddle_receiver(
        const model_t *model, const float reflect[4],
        q2prox_puddle_model_receiver_t *receiver)
{
    bool have_selected = false;
    float best_score = FLT_MAX;
    const int quality = Q_clip((int)(reflect[1] + 0.5f), 0, 4);

    /* Use the same authoritative BSP contact as rain.  A blood footprint is a
     * material receiver, not permission to invent a second plane beneath the
     * model; the exported stain must overlap this real contact to qualify. */
    if (!GL_QueryLightPoint(origin))
        return false;
    receiver->contact_surf = glr.lightpoint.surf;
    VectorCopy(glr.lightpoint.pos, receiver->contact);
    VectorCopy(glr.lightpoint.plane.normal, receiver->normal);
    if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
        VectorNegate(receiver->normal, receiver->normal);
    if (!Q2PX_PuddleReflectionReceiverEligible(receiver->normal))
        return false;
    q2prox_puddle_reflection_axes_from_normal(receiver->normal,
                                               receiver->axis_u,
                                               receiver->axis_v);
    if (!q2prox_puddle_reflection_source_visible(aliasradius))
        return false;

    receiver->contact_stain_count = R_AvfxContact_ReflectiveStainCount();
    receiver->contact_receiver_cap = 8 + quality * 14; /* 8,22,36,50,64 */

    for (int i = 0; i < receiver->contact_stain_count; i++) {
        r_avfx_overlay_t ov;
        vec3_t delta, projected;
        float centre_height, bottom_height, score;
        if (!R_AvfxContact_ReflectiveStainOverlay(i, &ov)
            || !Q2PX_PuddleReflectionReceiverEligible(ov.normal)
            || DotProduct(ov.normal, receiver->normal) < 0.92f)
            continue;
        VectorSubtract(origin, receiver->contact, delta);
        centre_height = DotProduct(delta, receiver->normal);
        bottom_height = q2prox_alias_receiver_bottom_height(model,
                                                             receiver->contact,
                                                             receiver->normal);
        if (bottom_height < -8.0f
            || bottom_height > Q_clipf(aliasradius * 2.0f, 24.0f, 42.0f))
            continue;
        VectorMA(origin, -centre_height, receiver->normal, projected);
        if (!q2prox_point_in_puddle_overlay(&ov, projected, NULL,
                                             aliasradius * 0.45f))
            continue;
        score = fabsf(bottom_height) + DistanceSquared(projected, ov.origin)
                                      * 0.0005f;
        if (score >= best_score)
            continue;
        receiver->preferred_storage = ov;
        receiver->height = bottom_height;
        best_score = score;
        have_selected = true;
    }
    if (!have_selected)
        return false;

    receiver->preferred = &receiver->preferred_storage;
    VectorCopy(receiver->preferred->axis_u, receiver->axis_u);
    VectorCopy(receiver->preferred->axis_v, receiver->axis_v);
    receiver->mask_radius = q2prox_puddle_overlay_radius(receiver->preferred);
    receiver->coverage = 1.0f;
    VectorCopy(receiver->normal, receiver->plane.normal);
    receiver->plane.dist = DotProduct(receiver->normal, receiver->contact);

    /* Quality remains Contact-owned population/distance policy, not a second
     * reflection implementation. */
    static const float quality_dist[5] = { 640.0f, 960.0f, 1400.0f,
                                           2048.0f, 8192.0f };
    const float dist = Distance(origin, glr.fd.vieworg);
    receiver->quality_fade = 1.0f;
    if (dist > quality_dist[quality] * 0.72f)
        receiver->quality_fade = 1.0f - Q_clipf(
            (dist - quality_dist[quality] * 0.72f)
                / (quality_dist[quality] * 0.28f), 0.0f, 1.0f);
    return receiver->quality_fade > 0.001f;
}

static bool q2prox_collect_contact_puddle_receivers(
        const model_t *model, const q2prox_puddle_model_receiver_t *receiver)
{
    q2prox_update_puddle_reflection_receiver_from_model(model,
                                                        receiver->normal,
                                                        receiver->contact);
    q2prox_puddle_reflection_receivers_reset();
    const float local_radius = max(m_puddle_reflect_mask_radius,
                                   Q_clipf(aliasradius, 12.0f, 48.0f));
    const float plane_slop = 8.0f;
    if (!q2prox_liquid_receiver_candidate_(receiver->preferred, NULL,
                                           receiver->contact,
                                           receiver->normal,
                                           receiver->axis_u,
                                           receiver->axis_v,
                                           local_radius, plane_slop,
                                           NULL))
        return false;
    q2prox_puddle_reflection_receiver_add(receiver->preferred, 0.0f);
    for (int i = 0; i < receiver->contact_stain_count
                    && q2prox_puddle_reflect_receiver_count
                         < receiver->contact_receiver_cap; i++) {
        r_avfx_overlay_t ov;
        float dist2;
        if (!R_AvfxContact_ReflectiveStainOverlay(i, &ov))
            continue;
        if (!q2prox_liquid_receiver_candidate_(&ov, receiver->preferred,
                                               receiver->contact,
                                               receiver->normal,
                                               receiver->axis_u,
                                               receiver->axis_v,
                                               local_radius, plane_slop,
                                               &dist2))
            continue;
        q2prox_puddle_reflection_receiver_add(&ov, dist2);
    }
    return q2prox_puddle_reflect_receiver_count > 0;
}

static bool q2prox_select_rain_puddle_receiver(
        const model_t *model, q2prox_puddle_model_receiver_t *receiver)
{
    receiver->ship = glr.ent && (glr.ent->flags & RF_AVFX_SKY_CROSS);
    receiver->shared_ship_context = receiver->ship
                                 && q2prox_ship_reflect_context_ready;
    if (receiver->shared_ship_context) {
        glr.lightpoint = q2prox_ship_reflect_context_lightpoint;
        r_avfx_ship_reflect_context_hits++;
    } else {
        vec3_t probe_pos;
        if (receiver->ship) {
            const r_avfx_overlay_t *ship_pud =
                q2prox_find_ship_reflection_puddle();
            if (!ship_pud)
                return false;
            VectorCopy(ship_pud->origin, probe_pos);
        } else {
            VectorCopy(origin, probe_pos);
        }
        GL_QueryLightPoint(probe_pos);
    }
    if (!glr.lightpoint.surf)
        return false;

    receiver->contact_surf = glr.lightpoint.surf;
    VectorCopy(glr.lightpoint.plane.normal, receiver->normal);
    if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
        VectorNegate(receiver->normal, receiver->normal);
    if (!Q2PX_PuddleReflectionReceiverEligible(receiver->normal))
        return false;
    if (!receiver->ship
        && !q2prox_puddle_reflection_source_visible(aliasradius))
        return false;

    q2prox_puddle_reflection_axes_from_normal(receiver->normal,
                                              receiver->axis_u,
                                              receiver->axis_v);
    q2prox_mr_trace_name = model ? model->name : NULL;
    if (receiver->shared_ship_context) {
        receiver->coverage = 1.0f;
        receiver->preferred = &q2prox_ship_reflect_context_anchor;
    } else if (!q2prox_find_puddle_under_model(&receiver->coverage,
                                               &receiver->preferred,
                                               receiver->normal,
                                               receiver->axis_u,
                                               receiver->axis_v)) {
        return false;
    }

    VectorCopy(glr.lightpoint.pos, receiver->contact);
    if (receiver->preferred) {
        VectorCopy(receiver->preferred->axis_u, receiver->axis_u);
        VectorCopy(receiver->preferred->axis_v, receiver->axis_v);
    }
    receiver->mask_radius = Q_clipf(aliasradius * 2.25f, 48.0f, 128.0f);
    VectorCopy(receiver->normal, receiver->plane.normal);
    receiver->plane.dist = DotProduct(receiver->normal, receiver->contact);
    receiver->height = q2prox_alias_receiver_bottom_height(model,
                                                            receiver->contact,
                                                            receiver->normal);
    receiver->quality_fade = 1.0f;
    return true;
}

static bool q2prox_collect_rain_puddle_receivers(
        const model_t *model, const q2prox_puddle_model_receiver_t *receiver)
{
    q2prox_update_puddle_reflection_receiver_from_model(model,
                                                        receiver->normal,
                                                        receiver->contact);
    if (receiver->ship) {
        if (receiver->shared_ship_context) {
            q2prox_puddle_reflect_receiver_count =
                q2prox_ship_reflect_context_receiver_count;
            memcpy(q2prox_puddle_reflect_receivers,
                   q2prox_ship_reflect_context_receivers,
                   (size_t)q2prox_puddle_reflect_receiver_count
                       * sizeof(q2prox_puddle_reflect_receivers[0]));
            memcpy(q2prox_puddle_reflect_receiver_scores,
                   q2prox_ship_reflect_context_scores,
                   (size_t)q2prox_puddle_reflect_receiver_count
                       * sizeof(q2prox_puddle_reflect_receiver_scores[0]));
            return q2prox_puddle_reflect_receiver_count > 0;
        }
        return q2prox_collect_all_visible_puddles(NULL) > 0;
    }
    return q2prox_puddle_reflection_collect_receivers(receiver->contact,
                                                       receiver->normal,
                                                       receiver->axis_u,
                                                       receiver->axis_v,
                                                       receiver->preferred) > 0;
}

static bool q2prox_setup_puddle_model_reflection(const model_t *model,
                                                  float *alpha_out)
{
    const bool contact_mode = q2prox_reflect_contact_mode;
    const bool ship = !contact_mode && glr.ent
                   && (glr.ent->flags & RF_AVFX_SKY_CROSS);
    float reflect[4];
    if (contact_mode)
        CL_AVFX_ContactModelReflectParams(reflect);
    else
        CL_AVFX_GetModelReflect(reflect);
    if (reflect[0] <= 0.001f || !gl_config.stencilbits
        || !q2prox_puddle_reflection_entity_allowed(model))
        return false;

    r_avfx_puddle_model_reflect_allowed++;
    q2prox_ordinary_reflect_cache_current = NULL;
    if (!contact_mode && !ship) {
        q2prox_ordinary_reflect_cache_t *cached =
            q2prox_ordinary_reflect_cache_find_(model);
        if (cached) {
            r_avfx_puddle_model_reflect_puddles++;
            r_avfx_ordinary_reflect_cache_hits++;
            q2prox_ordinary_reflect_cache_restore_(cached, alpha_out);
            return true;
        }
    }

    q2prox_puddle_model_receiver_t receiver = { 0 };
    const bool selected = contact_mode
        ? q2prox_select_contact_puddle_receiver(model, reflect, &receiver)
        : q2prox_select_rain_puddle_receiver(model, &receiver);
    if (!selected
        || !Q2PX_PuddleReflectionReceiverEligible(receiver.normal))
        return false;

    /* From this point onward blood and rain use exactly one mirror engine. */
    m_puddle_reflect_overlay = contact_mode ? NULL : receiver.preferred;
    m_puddle_reflect_contact_surf = receiver.contact_surf;
    VectorCopy(receiver.contact, m_puddle_reflect_mask_origin);
    VectorCopy(receiver.normal, m_puddle_reflect_mask_normal);
    VectorCopy(receiver.axis_u, m_puddle_reflect_mask_axis_u);
    VectorCopy(receiver.axis_v, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius = receiver.mask_radius;
    m_puddle_reflect_puddle_sky_mode = receiver.ship;
    VectorClear(m_puddle_reflect_water_sky_dir);
    if (receiver.ship) {
        vec3_t sky_dir;
        VectorSubtract(origin, receiver.contact, sky_dir);
        if (VectorNormalize(sky_dir) > 0.001f)
            VectorCopy(sky_dir, m_puddle_reflect_water_sky_dir);
    }

    const bool have_receivers = contact_mode
        ? q2prox_collect_contact_puddle_receivers(model, &receiver)
        : q2prox_collect_rain_puddle_receivers(model, &receiver);
    if (!have_receivers)
        return false;
    r_avfx_puddle_model_reflect_puddles++;

    /* The rain-puddle contact rule is now the only model-to-liquid rule too. */
    const float max_contact = Q_clipf(aliasradius * 2.0f, 24.0f,
                                      contact_mode ? 42.0f : 40.0f);
    if (!receiver.ship && (receiver.height < -8.0f
                           || receiver.height > max_contact))
        return false;
    float height_fade = 1.0f;
    if (!receiver.ship && receiver.height > max_contact * 0.60f)
        height_fade = 1.0f - Q_clipf(
            (receiver.height - max_contact * 0.60f) / (max_contact * 0.40f),
            0.0f, 1.0f);

    mat4_t m_reflect, m_rot;
    q2prox_plane_reflect_matrix(m_reflect, &receiver.plane);
    GL_RotationMatrix(m_rot);
    GL_MultMatrix(m_puddle_reflect_model, m_reflect, m_rot);
    GL_MultMatrix(m_puddle_reflect_view, glr.viewmatrix,
                  m_puddle_reflect_model);
    const bool is_actor = model && model->name[0]
        && (!Q_stricmpn(model->name, "players/", 8)
            || Q_stristr(model->name, "models/monsters/"));
    /* Blood is a dark liquid: its mirrored figure is a faint dark sheen, not
     * a 55-90% solid double.  Matches the F0/grazing bound the blood SSR
     * composition uses (src/refresh/avfx_contact.c decal fragment stage). */
    const float material_alpha = contact_mode
        ? (is_actor ? 0.30f : 0.42f)
        : 0.90f * (is_actor ? 0.55f : 1.0f);
    *alpha_out = Q_clipf(reflect[0] * receiver.coverage
                          * receiver.quality_fade * height_fade
                          * material_alpha, 0.0f, 0.75f);
    const float lod_factor = CL_AVFX_GetReflectLodFactor(origin);
    if (lod_factor <= 0.001f) {
        r_avfx_reflect_lod_culled++;
        return false;
    }
    *alpha_out *= lod_factor;
    if (*alpha_out <= 0.02f)
        return false;
    if (!contact_mode && !receiver.ship)
        q2prox_ordinary_reflect_cache_store_(model, *alpha_out);
    return true;
}

/* TZ 2026-06-26 (phase 2) — water analogue of q2prox_setup_puddle_model_reflection.
 * Finds the visible water body under the model (a collected ~horizontal water face
 * whose plane the model sits near/above), sets the shared reflection globals from
 * the WATER plane (not GL_LightPoint), and builds the mirror matrix about it.  The
 * stencil (the actual water polygons) + depth test clip the reflection to the
 * visible water, so a generous height band is enough to reject cross-floor models. */
static bool q2prox_setup_water_model_reflection(const model_t *model, float *alpha_out)
{
    float reflect[4];
    CL_AVFX_GetWaterModelReflect(reflect);
    if (reflect[0] <= 0.001f)
        return false;
    if (!gl_config.stencilbits)
        return false;
    if (!q2prox_puddle_reflection_entity_allowed(model))
        return false;
    r_avfx_puddle_model_reflect_allowed++;
    if (q2prox_water_reflect_face_count <= 0)
        return false;
    const bool mr_is_ship = glr.ent && (glr.ent->flags & RF_AVFX_SKY_CROSS);
    /* Anti-wallhack (PO 2026-06-26 cheat report): reject models the camera cannot
     * see (occluded by BSP).  A planar water mirror would otherwise reveal items /
     * players lying behind a thick wall in the water surface.  Same camera-to-model
     * trace the accepted puddle pass uses.  Ships fly far OUTSIDE the world bounds
     * (vieworg+dir*3000..18000), so the trace always fails for them — skip it. */
    if (!mr_is_ship && !q2prox_puddle_reflection_source_visible(aliasradius))
        return false;

    /* Pick the water body whose plane is nearest the model's base within the
     * allowed band (slightly submerged ... a short hop above).  h>0 = base above
     * the surface; the band floor admits wading feet, the ceiling rejects a model
     * resting on a higher ledge above the pool (cross-floor wallhack). */
    /* TZ 2026-07-08 — a sky ship has no water "under" it; reflect it about a VISIBLE
     * water body (v1: the first collected visible water face) rather than the near
     * band selection used for items. */
    const float band_lo = -48.0f;
    const float band_hi = 96.0f;
    int   best = -1;
    if (mr_is_ship) {
        /* PO 2026-07-10 — a sky ship must reflect only in water that can SEE the
         * open sky, else it leaks through a solid ceiling into an indoor pool
         * (same through-ceiling class as puddles).  Pick the first collected water
         * face whose surface sees the sky; reject if none does. */
        best = q2prox_ship_water_mask_ready
            ? q2prox_ship_water_mask_face
            : q2prox_find_ship_reflection_water_face_();
    } else {
        float best_abs = 1.0e30f;
        for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
            const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
            const float h = DotProduct(origin, e->normal) - e->dist - aliasradius;
            if (h < band_lo || h > band_hi)
                continue;
            const float ah = fabsf(h);
            if (ah < best_abs) {
                best_abs = ah;
                best = i;
            }
        }
    }
    if (best < 0)
        return false;
    r_avfx_puddle_model_reflect_puddles++;
    r_avfx_water_model_reflect_setup++;

    vec3_t surf_normal;
    VectorCopy(q2prox_water_reflect_faces[best].normal, surf_normal);
    const float plane_dist = q2prox_water_reflect_faces[best].dist;

    /* Contact point = model origin projected onto the water plane. */
    const float dd = DotProduct(origin, surf_normal) - plane_dist;
    VectorMA(origin, -dd, surf_normal, m_puddle_reflect_mask_origin);
    VectorCopy(surf_normal, m_puddle_reflect_mask_normal);

    /* The model must sit DIRECTLY above this water with a clear drop — no solid
     * floor/ledge between it and the water surface — otherwise a crate resting on
     * an opaque platform ABOVE the water reflects into the water below it (PO
     * 2026-06-26: ammo box reflected through a non-transparent surface).  Water is
     * CONTENTS_WATER (not MASK_SOLID), so the trace passes through the water itself
     * and only an intervening SOLID brush blocks it. */
    if (!mr_is_ship) {   /* the ship is far above; no floor-between-model-and-water trace */
        const bsp_t *bsp = gl_static.world.cache;
        if (bsp && bsp->nodes) {
            trace_t tr;
            CM_BoxTrace(&tr, origin, m_puddle_reflect_mask_origin,
                        vec3_origin, vec3_origin, bsp->nodes, MASK_SOLID,
                        glr.fd.extended);
            if (tr.fraction < 0.98f)
                return false;
        }
    }
    vec3_t au, av;
    q2prox_puddle_reflection_axes_from_normal(surf_normal, au, av);
    VectorCopy(au, m_puddle_reflect_mask_axis_u);
    VectorCopy(av, m_puddle_reflect_mask_axis_v);
    /* Remember the chosen plane so the water face mask emits ONLY its coplanar
     * water faces (this body), not every collected water surface in the map. */
    VectorCopy(surf_normal, m_puddle_reflect_water_normal);
    m_puddle_reflect_water_dist = plane_dist;
    m_puddle_reflect_contact_surf = q2prox_water_reflect_faces[best].face;

    /* Codex 2026-07-10 (#4) — a ship is a SKY OBJECT: filter the coplanar-face emit
     * by per-face sky visibility, using the actual reflected direction to the ship
     * (contact -> ship).  Items/actors are indoor model reflections and keep the
     * generic camera-occlusion path (sky_mode off) so their look is unchanged. */
    m_puddle_reflect_water_sky_mode = mr_is_ship;
    VectorClear(m_puddle_reflect_water_sky_dir);
    if (mr_is_ship) {
        vec3_t sd;
        VectorSubtract(origin, m_puddle_reflect_mask_origin, sd);
        if (VectorNormalize(sd) > 0.001f)
            VectorCopy(sd, m_puddle_reflect_water_sky_dir);
    }

    cplane_t wp;
    memset(&wp, 0, sizeof(wp));
    VectorCopy(surf_normal, wp.normal);
    wp.dist = plane_dist;
    mat4_t m_reflect, m_rot;
    q2prox_plane_reflect_matrix(m_reflect, &wp);
    GL_RotationMatrix(m_rot);
    GL_MultMatrix(m_puddle_reflect_model, m_reflect, m_rot);
    GL_MultMatrix(m_puddle_reflect_view, glr.viewmatrix, m_puddle_reflect_model);
    /* Soft height fade near the top of the band so a model at the surface keeps
     * full strength while one well above the pool fades out.  Ships fly far above
     * the water (a sky object reflected about the surface), so — like the puddle
     * path — they skip this near-contact fade; otherwise their huge height zeroes
     * height_fade and the reflection is rejected (PO 2026-07-09: ships reflected in
     * puddles but not in water). */
    float height_fade = 1.0f;
    const float h = DotProduct(origin, surf_normal) - plane_dist - aliasradius;
    const float fade_start = band_hi * 0.5f;
    if (!mr_is_ship && h > fade_start)
        height_fade = 1.0f - Q_clipf((h - fade_start) / (band_hi - fade_start),
                                     0.0f, 1.0f);

    /* PO 2026-06-27: match actor (player/monster) reflection opacity to items —
     * actors stack base + solid part-tint, items are base + a faint tint. */
    const bool mr_is_actor = model && model->name[0] &&
        (!Q_stricmpn(model->name, "players/", 8) ||
         Q_stristr(model->name, "models/monsters/"));
    *alpha_out = Q_clipf(reflect[0] * height_fade * 0.90f
                         * (mr_is_actor ? 0.55f : 1.0f), 0.0f, 0.80f);
    /* TZ 2026-06-24 (SSR/reflection §132-148) — distance LOD: same fade+cull as
     * the puddle path.  Distance is camera -> reflected MODEL position
     * (`origin`).  No-op when cl_avfx_render_lod is 0. */
    const float lod_factor = CL_AVFX_GetReflectLodFactor(origin);
    if (lod_factor <= 0.001f) {
        r_avfx_reflect_lod_culled++;
        return false;
    }
    *alpha_out *= lod_factor;
    /* Separate water-reflection profile: smooth opacity over the tier's far
     * band, after the optional global AVFX LOD.  Extra is exactly 1. */
    const float water_quality_factor =
        CL_AVFX_GetWaterReflectQualityFactor(origin, mr_is_ship);
    if (water_quality_factor <= 0.001f)
        return false;
    *alpha_out *= water_quality_factor;
    return *alpha_out > 0.02f;
}

/* Build the lower-tier receiver set once per emitted water mask.  The selected
 * contact face always survives; the remaining slots go to the nearest coplanar
 * visible faces.  Extra bypasses selection entirely, preserving the accepted
 * complete receiver geometry and its original iteration order. */
static int q2prox_water_reflect_quality_select_faces_(
        bool selected[Q2PROX_WATER_REFLECT_MAX_FACES])
{
    if (CL_AVFX_WaterReflectQualityTier() >= 4)
        return -1;

    memset(selected, 0,
           (size_t)q2prox_water_reflect_face_count * sizeof(selected[0]));
    const int limit = Q_clip(CL_AVFX_WaterReflectPlanetReceiverLimit(),
                             1, Q2PROX_WATER_REFLECT_MAX_FACES);
    int selected_count = 0;

    /* Reserve one slot for the exact receiver chosen by model/ship/sky setup so
     * quality reduction never keeps work while clipping the object out of its
     * own water surface. */
    for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
        const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
        if (e->face != m_puddle_reflect_contact_surf)
            continue;
        if (fabsf(e->dist - m_puddle_reflect_water_dist) > 1.0f ||
            DotProduct(e->normal, m_puddle_reflect_water_normal) < 0.999f)
            continue;
        selected[i] = true;
        selected_count = 1;
        break;
    }

    while (selected_count < limit) {
        int best = -1;
        float best_score = 1.0e30f;
        for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
            const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
            if (selected[i])
                continue;
            if (fabsf(e->dist - m_puddle_reflect_water_dist) > 1.0f ||
                DotProduct(e->normal, m_puddle_reflect_water_normal) < 0.999f)
                continue;
            if (e->view_dist2 < best_score) {
                best_score = e->view_dist2;
                best = i;
            }
        }
        if (best < 0)
            break;
        selected[best] = true;
        selected_count++;
    }
    return selected_count;
}

static bool q2prox_water_reflect_quality_face_selected_(
        const bool selected[Q2PROX_WATER_REFLECT_MAX_FACES],
        int selected_count, int index)
{
    return selected_count < 0 || selected[index];
}

/* TZ 2026-06-26 (phase 2) — emit the chosen water BODY (all collected water faces
 * coplanar with the selected plane) as triangle fans into tess for the stencil
 * window.  Polygons are reconstructed from the BSP edge lumps (VBO-safe).  TC is
 * ignored by the mask (colorMask off), so 0.5/0.5 is fine. */
static int q2prox_emit_water_reflection_face_mask(vec_t *dst)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp)
        return 0;

    bool quality_selected[Q2PROX_WATER_REFLECT_MAX_FACES];
    const int quality_selected_count =
        q2prox_water_reflect_quality_select_faces_(quality_selected);

    /* The exact masked water geometry was built once immediately before this
     * replay.  Projection makes every sky ship's test direction the same plane
     * normal, so reusing it changes no visible/covered cell decision. */
    if (m_puddle_reflect_water_sky_mode &&
        q2prox_ship_water_mask_ready && glr.ent &&
        (glr.ent->flags & RF_AVFX_SKY_CROSS) &&
        fabsf(m_puddle_reflect_water_dist - q2prox_ship_water_mask_dist) <= 1.0f &&
        DotProduct(m_puddle_reflect_water_normal,
                   q2prox_ship_water_mask_normal) >= 0.999f &&
        DotProduct(m_puddle_reflect_water_sky_dir,
                   q2prox_ship_water_mask_dir) >= 0.99999f) {
        const int count = q2prox_ship_water_mask_geometry_count;
        if (count > 0)
            memcpy(dst, q2prox_ship_water_mask_geometry,
                   (size_t)count * 6 * sizeof(GLfloat));
        return count;
    }

    int numverts = 0;
    for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
        const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
        if (fabsf(e->dist - m_puddle_reflect_water_dist) > 1.0f)
            continue;
        if (DotProduct(e->normal, m_puddle_reflect_water_normal) < 0.999f)
            continue;
        if (!q2prox_water_reflect_quality_face_selected_(quality_selected,
                                                         quality_selected_count,
                                                         i)) {
            r_avfx_water_quality_mask_skipped++;
            continue;
        }
        r_avfx_water_quality_mask_faces++;
        const mface_t *f = e->face;
        const int nv = f->numsurfedges;
        if (nv < 3)
            continue;
        if (m_puddle_reflect_water_sky_mode) {
            if (nv > AVFX_SKY_POLY_MAX)
                continue;
            vec3_t center, axis_u, axis_v;
            VectorClear(center);
            for (int k = 0; k < nv; k++) {
                const mvertex_t *v = q2prox_water_face_vertex(bsp, f, k);
                VectorAdd(center, v->point, center);
            }
            VectorScale(center, 1.0f / (float)nv, center);
            q2prox_puddle_reflection_axes_from_normal(e->normal, axis_u, axis_v);

            float poly[AVFX_SKY_POLY_MAX][2];
            float umin = 1.0e30f, umax = -1.0e30f;
            float vmin = 1.0e30f, vmax = -1.0e30f;
            for (int k = 0; k < nv; k++) {
                const mvertex_t *v = q2prox_water_face_vertex(bsp, f, k);
                vec3_t d;
                VectorSubtract(v->point, center, d);
                poly[k][0] = DotProduct(d, axis_u);
                poly[k][1] = DotProduct(d, axis_v);
                umin = min(umin, poly[k][0]); umax = max(umax, poly[k][0]);
                vmin = min(vmin, poly[k][1]); vmax = max(vmax, poly[k][1]);
            }
            const float cw = max((umax - umin) / AVFX_PUDDLE_SKY_GRID, 1.0f);
            const float ch = max((vmax - vmin) / AVFX_PUDDLE_SKY_GRID, 1.0f);
            for (int gy = 0; gy < AVFX_PUDDLE_SKY_GRID; gy++) {
                for (int gx = 0; gx < AVFX_PUDDLE_SKY_GRID; gx++) {
                    const int cap = TESS_MAX_VERTICES - numverts;
                    if (cap < 3)
                        return numverts;
                    const float u0 = umin + gx * cw;
                    const float v0 = vmin + gy * ch;
                    const int added = q2prox_clip_sky_cell_to_fan_(center, e->normal,
                        axis_u, axis_v, poly, nv, u0, min(u0 + cw, umax),
                        v0, min(v0 + ch, vmax), dst + numverts * 6, cap);
                    for (int v = 0; v < added; v++) {
                        vec_t *mv = dst + (numverts + v) * 6;
                        vec3_t conformed;
                        if (Q2PX_BspTess_SampleWaterPoint(mv, e->normal, conformed))
                            VectorCopy(conformed, mv);
                    }
                    numverts += added;
                }
            }
            continue;
        }

        /* The visible WGL water is a CPU-subdivided animated triangle sheet.
         * Stamp that exact sheet so reflected models remain on the wave instead
         * of being hidden underneath it by the later transparent-water draw. */
        const int conformed = Q2PX_BspTess_EmitWaterMaskVertices(
            f, dst + (size_t)numverts * 6, TESS_MAX_VERTICES - numverts);
        if (conformed > 0) {
            numverts += conformed;
            continue;
        }
        if (numverts + (nv - 2) * 3 > TESS_MAX_VERTICES)
            break;
        const mvertex_t *v0 = q2prox_water_face_vertex(bsp, f, 0);
        for (int t = 1; t + 1 < nv; t++) {
            const mvertex_t *vi  = q2prox_water_face_vertex(bsp, f, t);
            const mvertex_t *vi1 = q2prox_water_face_vertex(bsp, f, t + 1);
            vec_t *out = dst + (size_t)numverts * 6;
            out = q2prox_emit_puddle_reflection_mask_vertex(out, v0->point,  0.5f, 0.5f);
            out = q2prox_emit_puddle_reflection_mask_vertex(out, vi->point,  0.5f, 0.5f);
            (void)q2prox_emit_puddle_reflection_mask_vertex(out, vi1->point, 0.5f, 0.5f);
            numverts += 3;
        }
    }
    return numverts;
}

/* Build the ship-specific BSP-water receiver mask once for the complete water
 * replay.  Unlike puddles, the selected plane projects every ship to a vector
 * parallel to the same plane normal, so one exact serial result serves all ship
 * meshes.  Dynamic/tessellated water vertices are still sampled every frame;
 * only the redundant per-ship BSP visibility work is removed. */
static void q2prox_prepare_ship_water_reflection_mask(void)
{
    q2prox_ship_water_mask_ready = false;
    q2prox_ship_water_mask_face = -1;
    q2prox_ship_water_mask_geometry_count = 0;

    if (!q2prox_puddle_reflection_cvar_on(
            "cl_avfx_water_model_reflection_ships"))
        return;

    const entity_t *ship = NULL;
    for (entity_t *ent = glr.ents.opaque; ent; ent = ent->next) {
        if ((ent->flags & RF_AVFX_SKY_CROSS) && !(ent->model & BIT(31))) {
            ship = ent;
            break;
        }
    }
    if (!ship)
        return;

    const int best = q2prox_find_ship_reflection_water_face_();
    if (best < 0)
        return;

    const q2prox_water_reflect_face_t *receiver =
        &q2prox_water_reflect_faces[best];
    q2prox_ship_water_mask_face = best;
    VectorCopy(receiver->normal, q2prox_ship_water_mask_normal);
    q2prox_ship_water_mask_dist = receiver->dist;

    /* Reproduce setup's projection-derived direction exactly, including the
     * sign for an unusual back-facing water plane. */
    const float dd = DotProduct(ship->origin, receiver->normal) - receiver->dist;
    VectorScale(receiver->normal, dd, q2prox_ship_water_mask_dir);
    if (VectorNormalize(q2prox_ship_water_mask_dir) <= 0.001f)
        VectorCopy(receiver->normal, q2prox_ship_water_mask_dir);

    VectorCopy(receiver->normal, m_puddle_reflect_water_normal);
    m_puddle_reflect_water_dist = receiver->dist;
    m_puddle_reflect_contact_surf = receiver->face;
    m_puddle_reflect_water_sky_mode = true;
    VectorCopy(q2prox_ship_water_mask_dir, m_puddle_reflect_water_sky_dir);

    const uint64_t t0 = Sys_Microseconds();
    q2prox_ship_water_mask_geometry_count =
        q2prox_emit_water_reflection_face_mask(
            q2prox_ship_water_mask_geometry);
    r_avfx_ship_reflect_mask_us +=
        (unsigned)(Sys_Microseconds() - t0);
    /* A zero-vertex result is still authoritative: no cell sees this direction,
     * so per-ship fallback would only repeat the same traces and draw nothing. */
    q2prox_ship_water_mask_ready = true;
}

/* Bugs/77 (Codex) — toggle the partial (m_vp-only) receiver-mask UBO upload for same-scene A/B
 * profiling.  1 = subdata only m_vp (the perf path); 0 = full GL_LoadUniforms (baseline).  Visually
 * identical either way; only the upload size differs.  Watch avfx_profile puddle_model_refl µs +
 * avfx_churn ubo/ubo_part while toggling. */
static bool avfx_reflect_mask_partial_ubo(void)
{
    static cvar_t *cv;
    if (!cv) cv = Cvar_Get("gl_avfx_reflect_mask_partial_ubo", "1", 0);
    return cv && cv->integer;
}

static q2prox_water_mask_cache_t *q2prox_water_mask_cache_find_(void)
{
    q2prox_water_mask_cache_t *entry = &q2prox_water_mask_cache;
    if (!entry->valid || entry->sky_mode != m_puddle_reflect_water_sky_mode)
        return NULL;
    if (fabsf(entry->dist - m_puddle_reflect_water_dist) > 1.0f ||
        DotProduct(entry->normal, m_puddle_reflect_water_normal) < 0.999f)
        return NULL;
    if (entry->sky_mode &&
        DotProduct(entry->sky_dir, m_puddle_reflect_water_sky_dir) < 0.99999f)
        return NULL;
    return entry;
}

static void q2prox_water_mask_cache_store_(GLuint stencil_tag)
{
    if (!stencil_tag)
        return;

    q2prox_water_mask_cache_t *entry = &q2prox_water_mask_cache;
    entry->valid = true;
    entry->sky_mode = m_puddle_reflect_water_sky_mode;
    VectorCopy(m_puddle_reflect_water_normal, entry->normal);
    VectorCopy(m_puddle_reflect_water_sky_dir, entry->sky_dir);
    entry->dist = m_puddle_reflect_water_dist;
    entry->stencil_tag = stencil_tag;
    r_avfx_water_mask_cache_builds++;
}

/* Water analogue of draw_puddle_reflection_face_mask: stamp the visible water
 * polygon(s) into stencil bit Q2PROX_STENCIL_BIT_PUDDLE_REFLECT, depth-tested
 * (LEQUAL + polygon offset) against the already-drawn world so a wall/ledge that
 * occludes the water rejects the mask there (no wallhack).  Verts are world-space
 * so it forces the plain view matrix (no in-plane face-scale widen).  The puddle
 * and water passes run separately in time and each rebuilds + clears the stencil
 * per model, so they safely reuse the same stencil bit. */
static bool draw_water_reflection_face_mask(bool clear)
{
    if (!gl_config.stencilbits)
        return false;

    /* The late water replay owns high stencil bits.  A cache hit means the
     * immediately preceding reflected mesh stamped the exact same current-frame
     * receiver, so no geometry, VAO or UBO work is needed.  After seven distinct
     * masks the three tag bits are exhausted; retain the original exact
     * stamp/un-stamp path on bit 0x02 instead of aliasing an old tag. */
    bool cache_new = false;
    if (!clear && q2prox_reflect_scissor_owned && q2prox_reflect_water_mode) {
        q2prox_water_mask_cache_t *cached = q2prox_water_mask_cache_find_();
        if (cached) {
            q2prox_reflect_stencil_tag = cached->stencil_tag;
            q2prox_reflect_mask_geometry_valid = false;
            r_avfx_water_mask_cache_hits++;
            return true;
        }
        if (q2prox_reflect_stencil_tag_index < 7) {
            q2prox_reflect_stencil_tag = q2prox_reflect_next_stencil_tag();
            cache_new = true;
        } else {
            q2prox_reflect_stencil_tag = 0;
            q2prox_water_mask_cache.valid = false;
            r_avfx_water_mask_cache_fallbacks++;
        }
    }

    const bool use_tag = q2prox_reflect_scissor_owned &&
        q2prox_reflect_stencil_tag != 0;
    if (clear && use_tag) {
        q2prox_reflect_mask_geometry_valid = false;
        return true;
    }

    int recv_verts;
    if (clear) {
        if (!q2prox_reflect_mask_geometry_valid ||
            !q2prox_reflect_mask_geometry_water)
            return false;
        recv_verts = q2prox_reflect_mask_geometry_count;
        memcpy(tess.vertices, q2prox_reflect_mask_geometry,
               (size_t)recv_verts * 6 * sizeof(GLfloat));
    } else {
        q2prox_reflect_mask_geometry_valid = false;
        recv_verts = q2prox_emit_water_reflection_face_mask(tess.vertices);
        if (recv_verts > 0 && recv_verts <= TESS_MAX_VERTICES) {
            memcpy(q2prox_reflect_mask_geometry, tess.vertices,
                   (size_t)recv_verts * 6 * sizeof(GLfloat));
            q2prox_reflect_mask_geometry_count = recv_verts;
            q2prox_reflect_mask_geometry_water = true;
            q2prox_reflect_mask_geometry_valid = true;
        }
    }
    if (recv_verts <= 0 || recv_verts > TESS_MAX_VERTICES)
        return false;

    GLboolean prev_scissor = GL_FALSE;
    GLint prev_box[4] = { 0, 0, 0, 0 };
    if (!q2prox_reflect_scissor_owned) {
        prev_scissor = qglIsEnabled(GL_SCISSOR_TEST);
        if (prev_scissor)
            qglGetIntegerv(GL_SCISSOR_BOX, prev_box);
    }
    qglEnable(GL_SCISSOR_TEST);
    qglScissor(gls.viewport[0], gls.viewport[1], gls.viewport[2], gls.viewport[3]);

    /* Stamp (clear=false -> GL_REPLACE) or UN-stamp (clear=true -> GL_ZERO) the
     * visible water polygon(s) into stencil bit 0x02, masked so bit 0x01 (sky, used
     * by meteor bodies) is NEVER touched.  Each model stamps before its mirror and
     * un-stamps the same receiver after, so the bit returns to 0 between models with
     * NO glClear — a masked qglClear is unreliable on this ANGLE backend and wiped
     * the sky bit (meteor bodies then drew as chunks; PO 2026-06-27). */
    const GLuint stencil_mask = use_tag
        ? Q2PROX_STENCIL_MASK_MODEL_REFLECT_TAG
        : Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    const GLuint stencil_ref = use_tag
        ? q2prox_reflect_stencil_tag
        : Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    qglEnable(GL_STENCIL_TEST);
    qglStencilMask(stencil_mask);
    qglStencilFunc(GL_ALWAYS, stencil_ref, stencil_mask);
    qglStencilOp(GL_KEEP, GL_KEEP, clear ? GL_ZERO : GL_REPLACE);
    qglColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    /* Bugs/77 2026-06-29 (Codex fix shape) — LOCAL: fully-isolated raw mask draw (own VAO+VBO+
     * manual state, no engine VA / shared UBO); water receiver is world-space so the transform
     * is proj * view.  FALLBACK: the accepted shared-UBO path. */
    GLint  mask_vp_loc = -1;
    GLuint mask_prog   = R_AvfxReflectMaskProgram(&mask_vp_loc);
    if (mask_prog && mask_vp_loc >= 0) {
        GLfloat uvp[16];
        GL_MultMatrix(uvp, gls.proj_matrix, glr.viewmatrix);
        R_AvfxReflectMaskDraw(uvp, tess.vertices, recv_verts, clear,
                              stencil_mask, stencil_ref);
    } else {
        GL_RebindArrays(VA_EFFECT);
        GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE | GLS_TEXTURE_REPLACE);
        GL_ArrayBits(GLA_VERTEX | GLA_TC);
        /* Bugs/77 (Codex) — keep the proven VA_EFFECT path; only SHRINK the per-model UBO upload.
         * Capture the dirty flag AFTER GL_StateBits/GL_ArrayBits (GL_StateBits can dirty u_block via
         * scroll for scrolling-texture bits — the mask sets none, but capturing here is robust) and
         * BEFORE GL_ForceMatrix, which dirties ONLY m_vp.  If nothing else was pending, upload just the
         * 64-byte m_vp range instead of the whole gls.u_block. */
        const bool ublock_was_dirty = gls.u_block_dirty;
        GL_ForceMatrix(glr.viewmatrix);              /* world-space water polygons */
        if (ublock_was_dirty || !avfx_reflect_mask_partial_ubo()) {
            GL_LoadUniforms();                       /* other block fields pending, or A/B baseline */
        } else {
            GL_LoadUniformsRange(offsetof(glUniformBlock_t, m_vp), sizeof(gls.u_block.m_vp));
            gls.u_block_dirty = false;
        }
        qglDepthFunc(GL_LEQUAL);
        qglEnable(GL_POLYGON_OFFSET_FILL);
        qglPolygonOffset(-1.0f, -2.0f);
        GL_LockArrays(recv_verts);
        qglDrawArrays(GL_TRIANGLES, 0, recv_verts);
        GL_UnlockArrays();
    }

    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglStencilMask(0xFF);
    if (prev_scissor) {
        qglScissor(prev_box[0], prev_box[1], prev_box[2], prev_box[3]);
    } else {
        qglDisable(GL_SCISSOR_TEST);
    }
    gl_static.stencil_buffer_bit |= GL_STENCIL_BUFFER_BIT;
    if (!clear && cache_new)
        q2prox_water_mask_cache_store_(stencil_ref);
    if (clear)
        q2prox_reflect_mask_geometry_valid = false;
    return true;
}

/* Build the per-model reflection window from the WET RECEIVER UNION
 * (q2prox_puddle_reflect_receivers[] — the actual puddle stamps near the model
 * plus an under-model fallback disk), which is the SAME wet-floor footprint the
 * SSR reflection covers.  It is WORLD-SPACE geometry, so it is VIEW-INDEPENDENT
 * (no moving clip line) and covers the full on-floor mirror projection exactly
 * like SSR — unlike the single BSP contact tile, which clipped at tile seams and
 * behaved erratically when scaled (more scale -> LESS coverage as the scaled
 * tile's corners crossed the floor-depth boundary).  Depth test (LEQUAL +
 * polygon offset) clips the union to the VISIBLE floor, so a wall / higher floor
 * occluding it rejects the mask there (no wallhack).  Returns true if written.
 *
 * Emitted into tess and drawn via VA_EFFECT (a proven CLIENT_VA/ANGLE-safe path),
 * rebuilt per-model so each gets its own fresh window.  Works on heap-world AND
 * GPU-VBO maps: it never reads gl_static.world.vertices, so there is no silent
 * silhouette fallback on large (>65536-vert) maps.
 *
 * MUST run BEFORE the per-model attrib re-assert + GL_LockArrays: VA_EFFECT
 * re-points the shared slots 0/1 into the dynamic tess buffer; the re-assert just
 * below restores THIS model's pointers for the mirror draw. */
static bool draw_puddle_reflection_face_mask(bool clear)
{
    if (!gl_config.stencilbits)
        return false;

    /* Contact (blood) receivers: the mask IS the blood - the same fans and
     * the same atlas alpha the visible sheet draws with, stamped by the
     * Contact module (colour off).  A white FAN8 union here let the mirrored
     * model and the optical warp show through every transparent part of a
     * sheet and beyond its 32-ray outline (PO 2026-08-28: "junk rotating in
     * the pools").  Same stencil bit, same REPLACE/ZERO pairing, same
     * scissor/colour-mask restoration as the rain path below. */
    if (q2prox_reflect_contact_mode) {
        static int contact_mask_fans;
        GLboolean prev_scissor_c = GL_FALSE;
        GLint prev_box_c[4] = { 0, 0, 0, 0 };
        if (!q2prox_reflect_scissor_owned) {
            prev_scissor_c = qglIsEnabled(GL_SCISSOR_TEST);
            if (prev_scissor_c)
                qglGetIntegerv(GL_SCISSOR_BOX, prev_box_c);
        }
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(gls.viewport[0], gls.viewport[1],
                   gls.viewport[2], gls.viewport[3]);
        q2prox_reflect_stencil_tag = 0;
        const float reach = max(m_puddle_reflect_mask_radius,
                                Q_clipf(aliasradius, 12.0f, 48.0f)) * 2.0f
                          + 64.0f;
        const int fans = R_AvfxContact_StampReceiverMask(
            clear, Q2PROX_STENCIL_BIT_PUDDLE_REFLECT,
            Q2PROX_STENCIL_BIT_PUDDLE_REFLECT,
            m_puddle_reflect_mask_origin, reach);
        if (!clear)
            contact_mask_fans = fans;
        qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        qglStencilMask(0xFF);
        if (prev_scissor_c) {
            qglScissor(prev_box_c[0], prev_box_c[1],
                       prev_box_c[2], prev_box_c[3]);
        } else if (!q2prox_reflect_scissor_owned) {
            qglDisable(GL_SCISSOR_TEST);
        }
        GL_InvalidateStateBits();
        return clear ? contact_mask_fans > 0 : fans > 0;
    }

    int recv_verts;
    if (clear) {
        if (!q2prox_reflect_mask_geometry_valid ||
            q2prox_reflect_mask_geometry_water)
            return false;
        recv_verts = q2prox_reflect_mask_geometry_count;
        memcpy(tess.vertices, q2prox_reflect_mask_geometry,
               (size_t)recv_verts * 6 * sizeof(GLfloat));
    } else {
        q2prox_reflect_mask_geometry_valid = false;
        if (q2prox_ordinary_reflect_cache_current &&
            q2prox_ordinary_reflect_cache_current->valid &&
            !m_puddle_reflect_puddle_sky_mode) {
            recv_verts = q2prox_ordinary_reflect_cache_current->geometry_count;
            memcpy(tess.vertices,
                   q2prox_ordinary_reflect_cache_current->geometry,
                   (size_t)recv_verts * 6 * sizeof(GLfloat));
        } else {
            recv_verts = q2prox_emit_puddle_reflection_receiver_mask(
                tess.vertices, 2.0f);
        }
        if (recv_verts > 0 && recv_verts <= TESS_MAX_VERTICES) {
            memcpy(q2prox_reflect_mask_geometry, tess.vertices,
                   (size_t)recv_verts * 6 * sizeof(GLfloat));
            q2prox_reflect_mask_geometry_count = recv_verts;
            q2prox_reflect_mask_geometry_water = false;
            q2prox_reflect_mask_geometry_valid = true;
        }
    }
    if (recv_verts <= 0 || recv_verts > TESS_MAX_VERTICES)
        return false;

    GLboolean prev_scissor = GL_FALSE;
    GLint prev_box[4] = { 0, 0, 0, 0 };
    if (!q2prox_reflect_scissor_owned) {
        prev_scissor = qglIsEnabled(GL_SCISSOR_TEST);
        if (prev_scissor)
            qglGetIntegerv(GL_SCISSOR_BOX, prev_box);
    }
    qglEnable(GL_SCISSOR_TEST);
    qglScissor(gls.viewport[0], gls.viewport[1], gls.viewport[2], gls.viewport[3]);

    /* Stamp (clear=false -> GL_REPLACE) or UN-stamp (clear=true -> GL_ZERO) the
     * wet-receiver union into stencil bit 0x02, masked so bit 0x01 (sky, used by
     * meteor bodies) is NEVER touched.  Each model stamps before its mirror and
     * un-stamps the same receiver after, so the bit returns to 0 between models with
     * NO glClear — a masked qglClear is unreliable on this ANGLE backend and wiped
     * the sky bit (meteor bodies then drew as chunks; PO 2026-06-27). */
    /* Puddles and Contact always use the exact paired bit.  The former tagged
     * optimisation skipped this GL_ZERO un-stamp and relied on a fullscreen
     * tag clear whose program is deliberately hard-disabled; rain tag 0x20
     * therefore survived into Contact tag 0x20 in the same frame. */
    q2prox_reflect_stencil_tag = 0;
    const GLuint stencil_mask = Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    const GLuint stencil_ref = Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    qglEnable(GL_STENCIL_TEST);
    qglStencilMask(stencil_mask);
    qglStencilFunc(GL_ALWAYS, stencil_ref, stencil_mask);
    qglStencilOp(GL_KEEP, GL_KEEP, clear ? GL_ZERO : GL_REPLACE);
    qglColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
    /* Force (not cached) VA_EFFECT reinstall: the prior replayed model left slots
     * 0/1 latched to its VBO; a cached bind would read stale geometry on ANGLE and
     * leave the 2nd+ model's window empty (the old alternation bug). */
    GL_RebindArrays(VA_EFFECT);
    /* Optional live-tunable in-plane widening of the whole receiver union about
     * the contact point (cl_avfx_mr_face_scale, default 1.0 = natural wet size).
     * The union is coplanar fans centred near the contact, so the in-plane map
     * L = fs*I + (1-fs)*n n^T grows it symmetrically and keeps it EXACTLY on the
     * floor plane (depth test still rejects walls) — none of the single-tile
     * corner/erratic behaviour.  fs=1 -> L=identity -> plain world matrix. */
    GLfloat m_face_view[16];   /* Bugs/77 — used after the block by the local mask program */
    {
        const float fs = q2prox_mr_face_scale();
        const float *n = m_puddle_reflect_mask_normal;
        const float *c = m_puddle_reflect_mask_origin;
        const float a = 1.0f - fs;
        GLfloat L[16] = { 0 };
        L[0]  = fs + a * n[0] * n[0];
        L[1]  =      a * n[1] * n[0];
        L[2]  =      a * n[2] * n[0];
        L[4]  =      a * n[0] * n[1];
        L[5]  = fs + a * n[1] * n[1];
        L[6]  =      a * n[2] * n[1];
        L[8]  =      a * n[0] * n[2];
        L[9]  =      a * n[1] * n[2];
        L[10] = fs + a * n[2] * n[2];
        L[15] = 1.0f;
        /* translation t = c - L*c keeps the contact point fixed */
        L[12] = c[0] - (L[0] * c[0] + L[4] * c[1] + L[8]  * c[2]);
        L[13] = c[1] - (L[1] * c[0] + L[5] * c[1] + L[9]  * c[2]);
        L[14] = c[2] - (L[2] * c[0] + L[6] * c[1] + L[10] * c[2]);
        GL_MultMatrix(m_face_view, glr.viewmatrix, L);   /* widened face, still coplanar */
    }
    /* Bugs/77 2026-06-29 (Codex fix shape) — drop the two per-model mask UBO uploads (stamp +
     * un-stamp).  LOCAL path: a FULLY ISOLATED raw draw (own VAO+VBO+manual state, no engine VA /
     * shared UBO) — proj*m_face_view reproduces the widened-face transform exactly.  FALLBACK:
     * the accepted shared-UBO path, unchanged. */
    GLint  mask_vp_loc = -1;
    GLuint mask_prog   = R_AvfxReflectMaskProgram(&mask_vp_loc);
    if (mask_prog && mask_vp_loc >= 0) {
        GLfloat uvp[16];
        GL_MultMatrix(uvp, gls.proj_matrix, m_face_view);
        R_AvfxReflectMaskDraw(uvp, tess.vertices, recv_verts, clear,
                              stencil_mask, stencil_ref);
    } else {
        GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE | GLS_TEXTURE_REPLACE);
        GL_ArrayBits(GLA_VERTEX | GLA_TC);            /* VA_EFFECT layout: pos + tc */
        /* Bugs/77 (Codex) — proven VA_EFFECT path; shrink the per-model UBO upload to m_vp.  Capture
         * dirty AFTER state/array bits, BEFORE the matrix change (which dirties only m_vp). */
        const bool ublock_was_dirty = gls.u_block_dirty;
        GL_ForceMatrix(m_face_view);
        if (ublock_was_dirty || !avfx_reflect_mask_partial_ubo()) {
            GL_LoadUniforms();                       /* other block fields pending, or A/B baseline */
        } else {
            GL_LoadUniformsRange(offsetof(glUniformBlock_t, m_vp), sizeof(gls.u_block.m_vp));
            gls.u_block_dirty = false;
        }
        qglDepthFunc(GL_LEQUAL);
        qglEnable(GL_POLYGON_OFFSET_FILL);
        qglPolygonOffset(-1.0f, -2.0f);
        GL_LockArrays(recv_verts);
        qglDrawArrays(GL_TRIANGLES, 0, recv_verts);
        GL_UnlockArrays();
    }

    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglStencilMask(0xFF);
    if (prev_scissor) {
        qglScissor(prev_box[0], prev_box[1], prev_box[2], prev_box[3]);
    } else {
        qglDisable(GL_SCISSOR_TEST);
    }
    gl_static.stencil_buffer_bit |= GL_STENCIL_BUFFER_BIT;
    if (clear)
        q2prox_reflect_mask_geometry_valid = false;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Surface Volumes + rail-core receiver reflections                          */

#define Q2PX_DYNAMIC_REFLECT_MAX_PLANES 8
typedef struct {
    vec3_t normal;
    float dist;
    const r_avfx_overlay_t *puddles[Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
    int num_puddles;
} q2px_dynamic_reflect_plane_t;

static bool q2px_dynamic_beam_wanted_(void)
{
    for (const entity_t *e = glr.ents.beams; e; e = e->next)
        if (e->flags & RF_Q2PX_PROJECTILE)
            return true;
    return false;
}

static bool q2px_dynamic_projectile_wanted_(void)
{
    if (q2px_dynamic_beam_wanted_())
        return true;
    for (int i = 0; i < glr.fd.num_particles; i++)
        if (glr.fd.particles[i].q2px_projectile_reflect)
            return true;
    const entity_t *lists[] = { glr.ents.opaque, glr.ents.alpha_back,
                                glr.ents.alpha_front };
    for (int i = 0; i < q_countof(lists); i++)
        for (const entity_t *e = lists[i]; e; e = e->next)
            if (e->flags & RF_Q2PX_PROJECTILE)
                return true;
    return false;
}

static void q2px_dynamic_receiver_stencil_(void)
{
    qglEnable(GL_STENCIL_TEST);
    qglStencilFunc(GL_EQUAL, Q2PROX_STENCIL_BIT_PUDDLE_REFLECT,
                   Q2PROX_STENCIL_BIT_PUDDLE_REFLECT);
    qglStencilMask(0x00);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
}

static int q2px_dynamic_puddle_planes_(q2px_dynamic_reflect_plane_t *groups)
{
    int count = 0;
    if (!glr.fd.avfx_overlays)
        return 0;
    for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
        const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
        if (ov->kind != AVFX_OVERLAY_PUDDLE
            || !Q2PX_PuddleReflectionReceiverEligible(ov->normal))
            continue;
        float radius = q2prox_puddle_overlay_radius(ov);
        if (GL_CullSphere(ov->origin, radius) == CULL_OUT)
            continue;
        float dist = DotProduct(ov->normal, ov->origin);
        int g;
        for (g = 0; g < count; g++)
            if (DotProduct(groups[g].normal, ov->normal) > 0.995f
                && fabsf(groups[g].dist - dist) < 2.0f)
                break;
        if (g == count) {
            if (count >= Q2PX_DYNAMIC_REFLECT_MAX_PLANES)
                continue;
            memset(&groups[count], 0, sizeof(groups[count]));
            VectorCopy(ov->normal, groups[count].normal);
            groups[count].dist = dist;
            count++;
        }
        if (groups[g].num_puddles < Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS)
            groups[g].puddles[groups[g].num_puddles++] = ov;
    }
    return count;
}

static int q2px_dynamic_water_planes_(q2px_dynamic_reflect_plane_t *groups)
{
    int count = 0;
    for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
        const q2prox_water_reflect_face_t *f = &q2prox_water_reflect_faces[i];
        int g;
        for (g = 0; g < count; g++)
            if (DotProduct(groups[g].normal, f->normal) > 0.999f
                && fabsf(groups[g].dist - f->dist) < 1.0f)
                break;
        if (g == count) {
            if (count >= Q2PX_DYNAMIC_REFLECT_MAX_PLANES)
                continue;
            memset(&groups[count], 0, sizeof(groups[count]));
            VectorCopy(f->normal, groups[count].normal);
            groups[count].dist = f->dist;
            count++;
        }
    }
    return count;
}

void R_AvfxDrawDynamicReceiverReflections(bool water_mode)
{
    R_AvfxDynamicReflectionFrameBegin();
    const char *parent_name = water_mode
        ? "cl_avfx_water_model_reflection"
        : "cl_avfx_rain_puddle_model_reflection";
    const char *volume_name = water_mode
        ? "cl_avfx_water_model_reflection_surface_volumes"
        : "cl_avfx_rain_puddle_model_reflection_surface_volumes";
    const char *projectile_name = water_mode
        ? "cl_avfx_water_model_reflection_projectiles"
        : "cl_avfx_rain_puddle_model_reflection_projectiles";
    const char *strength_name = water_mode
        ? "cl_avfx_water_model_reflection_strength"
        : "cl_avfx_rain_puddle_model_reflection_strength";

    if (!gl_config.stencilbits || !q2prox_puddle_reflection_cvar_on(parent_name))
        return;
    bool volumes = q2prox_puddle_reflection_cvar_on(volume_name)
                && R_AvfxSurfaceVolumes_DrawArmed();
    bool projectiles = q2prox_puddle_reflection_cvar_on(projectile_name)
                    && q2px_dynamic_projectile_wanted_();
    if (!volumes && !projectiles)
        return;
    cvar_t *strength_cv = Cvar_FindVar(strength_name);
    float strength = strength_cv ? Q_clipf(strength_cv->value, 0.0f, 1.0f) : 0.8f;
    if (strength <= 0.001f)
        return;

    q2px_dynamic_reflect_plane_t groups[Q2PX_DYNAMIC_REFLECT_MAX_PLANES];
    memset(groups, 0, sizeof(groups));
    int num_groups = water_mode ? q2px_dynamic_water_planes_(groups)
                                : q2px_dynamic_puddle_planes_(groups);
    for (int g = 0; g < num_groups; g++) {
        q2prox_reflect_scissor_owned = false;
        q2prox_reflect_water_mode = water_mode;
        q2prox_reflect_mask_geometry_valid = false;
        q2prox_reflect_stencil_tag = 0;

        if (water_mode) {
            VectorCopy(groups[g].normal, m_puddle_reflect_water_normal);
            m_puddle_reflect_water_dist = groups[g].dist;
            m_puddle_reflect_water_sky_mode = false;
            VectorClear(m_puddle_reflect_water_sky_dir);
            m_puddle_reflect_contact_surf = NULL;
            for (int i = 0; i < q2prox_water_reflect_face_count; i++)
                if (DotProduct(q2prox_water_reflect_faces[i].normal,
                               groups[g].normal) > 0.999f
                    && fabsf(q2prox_water_reflect_faces[i].dist
                              - groups[g].dist) < 1.0f) {
                    m_puddle_reflect_contact_surf = q2prox_water_reflect_faces[i].face;
                    break;
                }
        } else {
            q2prox_puddle_reflection_receivers_reset();
            for (int i = 0; i < groups[g].num_puddles; i++)
                q2prox_puddle_reflection_receiver_add(groups[g].puddles[i],
                                                       (float)i);
            if (!q2prox_puddle_reflect_receiver_count)
                continue;
            const r_avfx_overlay_t *anchor = &q2prox_puddle_reflect_receivers[0];
            VectorCopy(anchor->origin, m_puddle_reflect_mask_origin);
            VectorCopy(groups[g].normal, m_puddle_reflect_mask_normal);
            VectorCopy(anchor->axis_u, m_puddle_reflect_mask_axis_u);
            VectorCopy(anchor->axis_v, m_puddle_reflect_mask_axis_v);
            m_puddle_reflect_mask_radius = q2prox_puddle_overlay_radius(anchor);
            m_puddle_reflect_puddle_sky_mode = false;
            q2prox_ordinary_reflect_cache_current = NULL;
        }

        bool masked = water_mode ? draw_water_reflection_face_mask(false)
                                 : draw_puddle_reflection_face_mask(false);
        if (!masked)
            continue;
        vec4_t plane = { groups[g].normal[0], groups[g].normal[1],
                         groups[g].normal[2], groups[g].dist };
        if (volumes) {
            q2px_dynamic_receiver_stencil_();
            R_AvfxSurfaceVolumes_DrawReceiverReflection(groups[g].normal,
                                                         groups[g].dist,
                                                         strength);
        }
        if (projectiles) {
            q2px_dynamic_receiver_stencil_();
            GL_DrawProjectileBeamsReflection(plane, strength);
            q2px_dynamic_receiver_stencil_();
            GL_DrawProjectileParticlesReflection(plane, strength);
            q2px_dynamic_receiver_stencil_();
            GL_DrawProjectileSpritesReflection(plane, strength);
        }
        (void)(water_mode ? draw_water_reflection_face_mask(true)
                          : draw_puddle_reflection_face_mask(true));
    }
    q2prox_reflect_water_mode = false;
    q2prox_reflect_mask_geometry_valid = false;
    q2prox_reflect_restore_gl_state();
    GL_LoadMatrix(glr.viewmatrix);
}

static bool q2prox_part_tint_force_white_(const entity_t *ent)
{
    if (fullbright_held_weapon(ent))
        return true;
    return ent && (ent->flags & RF_VIS_PART_TINT)
        && ((ent->vis_part_bits & 1u)
            || (((ent->vis_part_bits >> 6) & 3u) != 0));
}

/* Shared tess.vertices belongs to the ordinary entity path too.  Native WGL
 * exposes EXT_compiled_vertex_array, so reflection must scale part alpha before
 * locking and restore the bytes exactly after unlocking. */
static GLfloat q2prox_reflect_saved_alpha[TESS_MAX_VERTICES];

static void draw_puddle_model_reflection(const model_t *model,
                                          const uint16_t *indices, int num_indices,
                                          int num_verts,
                                          const image_t *skin,
                                          const maliastc_t *tcoords,
                                          float alpha,
                                          const GLint reflect_box[4])
{
    if (!model || alpha <= 0.01f || !reflect_box || !gl_config.stencilbits)
        return;

    /* Far sky ships must keep the same sky-fog policy as their direct draw.
     * World fog at sky-sphere distance saturates to 1 and replaces the complete
     * ship skin with one flat fog colour — the reported "untextured" water
     * reflection.  Ordinary world models retain the established world fog. */
    const glStateBits_t reflect_fog_bits =
        (glr.ent && (glr.ent->flags & RF_AVFX_SKY_CROSS))
        ? glr.fog_bits_sky : glr.fog_bits;
    if (reflect_fog_bits)
        memcpy(gls.u_block.m_model, m_puddle_reflect_model, sizeof(gls.u_block.m_model));

    GLboolean prev_scissor = GL_FALSE;
    GLint prev_scissor_box[4] = { 0, 0, 0, 0 };
    if (!q2prox_reflect_scissor_owned) {
        prev_scissor = qglIsEnabled(GL_SCISSOR_TEST);
        if (prev_scissor)
            qglGetIntegerv(GL_SCISSOR_BOX, prev_scissor_box);
    }

    qglEnable(GL_SCISSOR_TEST);
    qglScissor(reflect_box[0], reflect_box[1], reflect_box[2], reflect_box[3]);
    qglEnable(GL_STENCIL_TEST);
    const bool use_tag = q2prox_reflect_scissor_owned &&
        q2prox_reflect_stencil_tag != 0;
    const GLuint stencil_ref = use_tag
        ? q2prox_reflect_stencil_tag
        : Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    const GLuint stencil_mask = use_tag
        ? Q2PROX_STENCIL_MASK_MODEL_REFLECT_TAG
        : Q2PROX_STENCIL_BIT_PUDDLE_REFLECT;
    if (q2prox_mr_debug_value() >= 2)
        qglStencilFunc(GL_ALWAYS, stencil_ref, 0x00); /* DIAG: bypass stencil window */
    else
        qglStencilFunc(GL_EQUAL, stencil_ref, stencil_mask);
    qglStencilMask(0x00);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);

    /* Match the direct player draw exactly: ordinary part colouring multiplies
     * the real skin, while explicit fullbright/debug visualisation alone uses
     * white.  The old unconditional white path erased all player texture detail
     * in puddles even though the direct model and planar wall mirror were fine. */
    const bool mr_part_tint = glr.ent && (glr.ent->flags & RF_VIS_PART_TINT);
    const bool mr_part_force_white = q2prox_part_tint_force_white_(glr.ent);
    float saved_player_tint = gls.u_block.vis_bloom[3];
    gls.u_block.vis_bloom[3] = player_highlight_material(glr.ent);
    gls.u_block_dirty = true;
    GL_ForceMatrix(m_puddle_reflect_view);
    GL_BindTexture(TMU_TEXTURE,
                   mr_part_force_white ? TEXNUM_WHITE
                                       : (skin && skin->texnum ? skin->texnum : TEXNUM_WHITE));
    /* meshbits==0 on the CPU-tess (MD5) path -> generic program; it does
     * diffuse *= v_color, so the per-vertex part colours paint the mirror.
     * ENABLE back-face culling (drop GLS_CULL_DISABLE): without it the mirror
     * drew the model's front AND back faces with no depth test, so the inside
     * faces showed through -> the reflection read as a crystal of triangles. */
    /* Blood is a dark absorbing liquid: a model reflected in it can only ADD
     * light (a faint sheen of the bright parts), never paint a dark double
     * over the pigment.  Rain keeps its accepted alpha composition. */
    const uint64_t flags = glr.ent ? glr.ent->flags : 0;
    const bool overlay = q2prox_reflect_overlay_pass;
    const float receiver_alpha = alpha;
    /* Contact receivers use additive light only. Fused RGB already contains
     * the source alpha, so that case needs just the receiver alpha below. */
    if (overlay && !mr_part_tint
        && !(q2prox_reflect_contact_mode && (flags & RF_VIS_FUSED_OVER)))
        alpha *= color[3];
    const glStateBits_t reflect_blend = (q2prox_reflect_contact_mode
        || (flags & RF_VIS_ADDITIVE)) ? GLS_BLEND_ADD
        : (flags & RF_VIS_FUSED_OVER) ? GLS_BLEND_PREMULT_OVER : GLS_BLEND_BLEND;
    GL_StateBits(reflect_blend
               | GLS_DEPTHMASK_FALSE | GLS_DEPTHTEST_DISABLE
               | GLS_INTENSITY_ENABLE
               | (meshbits & ~GLS_MESH_SHADE)
               | reflect_fog_bits);

    /* Re-assert the attribute stream AFTER GL_StateBits (the program switch
     * re-latches COLOR stale on ANGLE — same reason the on-screen draw reasserts
     * it, mesh.c ~3101-3123).  Feed the per-vertex COLOUR ONLY for the part-tint
     * overlay (white*part_colour = solid fill).  For the plain base model force a
     * flat WHITE colour constant: feeding the per-vertex SHADE colour rendered as
     * faceted per-triangle shading in the mirror, whereas the smooth skin (no
     * per-vertex colour) is what was originally accepted.  GL_LockArrays is a
     * no-op here, so this post-lock re-point is safe; every slot has a valid
     * pointer. */
    /* The CPU-tess (MD5) reflection uses the generic program, which ignores
     * u_color — so the menu strength (baked into `alpha`) must reach the blend
     * through the per-vertex COLOR's alpha, else the player reflection is binary
     * (on/off) while MD2/GPU models (monsters/items) fade via u_color.  Base
     * model: flat-white colour with alpha = strength.  Part-tint: scale each
     * part colour's alpha by the strength, preserving the 0/1 per-part mask. */
    if (gls.currentva) {
        if (mr_part_tint) {
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);
            if (tcoords)
                gl_backend->tex_coord_pointer((const GLfloat *)tcoords);
            const void *color_ptr = (gl_config.caps & QGL_CAP_CLIENT_VA)
                ? (const void *)(tess.vertices + 4)
                : VBO_OFS(4 * sizeof(GLfloat));
            qglVertexAttribPointer(VERT_ATTR_COLOR, 4, GL_FLOAT, GL_FALSE,
                                   VERTEX_SIZE * sizeof(GLfloat), color_ptr);
        } else {
            /* This constant is the whole colour of the CPU reflection (the
             * generic program ignores u_color): gl_modulate_group_* once. */
            const float group_factor = model_group_factor(glr.ent);
            GL_ArrayBits(GLA_VERTEX | GLA_TC);
            if (tcoords)
                gl_backend->tex_coord_pointer((const GLfloat *)tcoords);
            qglVertexAttrib4f(VERT_ATTR_COLOR, group_factor, group_factor, group_factor, alpha);
        }
    }

    const bool entity_colored = (flags & (RF_SHELL_MASK | RF_ENTITY_COLOR |
                                          RF_VIS_SHELL | RF_VIS_TINT |
                                          RF_VIS_ADDITIVE | RF_VIS_PART_TINT |
                                          RF_VIS_FUSED_OVER)) != 0;
    const float reflection_alpha = alpha;
    /* GPU MD2/MD3/MD5 part tint takes alpha from u_part_misc rather than
     * u_color.  Scale it for this reflected replay and restore the direct-view
     * value immediately afterwards.  CPU part tint keeps the vertex-alpha
     * path below. */
    const float saved_part_alpha = gls.u_block.part_misc[0];
    const bool scaled_gpu_part_alpha = !gls.currentva && mr_part_tint
                                    && (meshbits & GLS_MESH_PART_TINT);
    if (scaled_gpu_part_alpha) {
        gls.u_block.part_misc[0] = saved_part_alpha * reflection_alpha;
        gls.u_block_dirty = true;
    }
    if (q2prox_mr_debug_value() >= 1) {
        /* DIAG: distinct solid bright colour per model (skin ignored) so it is
         * visually obvious which models draw a reflection and where. */
        static const float dbg_palette[6][3] = {
            { 1.0f, 0.15f, 0.15f }, { 0.15f, 1.0f, 0.15f }, { 0.25f, 0.5f, 1.0f },
            { 1.0f, 1.0f,  0.15f }, { 1.0f,  0.2f, 1.0f  }, { 0.2f,  1.0f, 1.0f },
        };
        unsigned h = 0;
        if (glr.ent) {
            h  = (unsigned)(int)(glr.ent->origin[0] * 0.5f);
            h ^= (unsigned)(int)(glr.ent->origin[1] * 0.5f) * 3u;
            h ^= (unsigned)(int)(glr.ent->origin[2] * 0.5f) * 7u;
        }
        const float *dc = dbg_palette[h % 6];
        GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
        uniform_mesh_color(dc[0], dc[1], dc[2], max(reflection_alpha, 0.75f));
    } else if (entity_colored) {
        /* Premultiplied/fused RGB already includes the layer opacity.
         * Apply receiver attenuation once, not again via SRC_ALPHA. */
        const float gain = reflect_blend == GLS_BLEND_PREMULT_OVER ? receiver_alpha : 1.0f;
        uniform_mesh_color(color[0]*gain, color[1]*gain, color[2]*gain, reflection_alpha);
    } else {
        /* Coloured copies carry the group factor in `color` already. */
        const float group_factor = model_group_factor(glr.ent);
        uniform_mesh_color(group_factor, group_factor, group_factor, reflection_alpha);
    }
    GL_LoadUniforms();

    bool scaled_part_alpha = false;
    if (gls.currentva && mr_part_tint && alpha < 0.999f
        && num_verts > 0 && num_verts <= TESS_MAX_VERTICES) {
        for (int v = 0; v < num_verts; v++) {
            q2prox_reflect_saved_alpha[v] =
                tess.vertices[v * VERTEX_SIZE + 7];
            tess.vertices[v * VERTEX_SIZE + 7] =
                q2prox_reflect_saved_alpha[v] * alpha;
        }
        scaled_part_alpha = true;
    }

    /* The engine's convention is glFrontFace(GL_CW)+cull GL_BACK (state.c:497).
     * The reflection matrix has negative determinant (it mirrors), flipping the
     * model's winding, so its front faces become CCW here -> set GL_CCW to keep
     * THEM and cull the inside faces, then restore the engine default GL_CW.
     * (Restoring to GL_CCW instead inverted the whole world -> the ghosting.) */
    qglFrontFace(GL_CCW);
    /* All state, pointers, CPU index authority and shared-tess edits are final
     * before this lock.  Changing any of them between Lock/Unlock is undefined
     * with native WGL's EXT_compiled_vertex_array and caused nvoglv64 faults. */
    GL_LockArrays(num_verts);
    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
    GL_UnlockArrays();
    qglFrontFace(GL_CW);
    if (scaled_part_alpha) {
        for (int v = 0; v < num_verts; v++) {
            tess.vertices[v * VERTEX_SIZE + 7] =
                q2prox_reflect_saved_alpha[v];
        }
    }
    if (scaled_gpu_part_alpha) {
        gls.u_block.part_misc[0] = saved_part_alpha;
        gls.u_block_dirty = true;
    }
    r_avfx_puddle_model_reflect_draws++;
    gls.u_block.vis_bloom[3] = saved_player_tint;
    gls.u_block_dirty = true;
    if (glr.ent && (glr.ent->flags & RF_AVFX_SKY_CROSS))
        r_avfx_ship_reflect_draws++;
    if (q2prox_reflect_water_mode)
        r_avfx_water_model_reflect_draws++;

    qglStencilMask(0xFF);
    qglStencilFunc(GL_ALWAYS, 0, 0xFF);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    qglDisable(GL_STENCIL_TEST);

    if (prev_scissor) {
        qglScissor(prev_scissor_box[0], prev_scissor_box[1],
                   prev_scissor_box[2], prev_scissor_box[3]);
    } else {
        qglDisable(GL_SCISSOR_TEST);
    }

    if (reflect_fog_bits)
        GL_RotationMatrix(gls.u_block.m_model);
}

static bool q2prox_rebind_md2_reflection_arrays(const maliasmesh_t *mesh,
                                                void (*tessfunc)(const maliasmesh_t *))
{
    if (!mesh || !tessfunc)
        return false;

    /* draw_puddle_reflection_face_mask() draws the wet-receiver puddle mask
     * through VA_EFFECT, which binds the shared dynamic vertex buffer on VBO
     * backends.  GPU alias replay uses VBO offsets, so VA_NONE alone is not
     * enough here: put the current alias model's buffers back before installing
     * MD2 attributes, or nearby reflected pickups will read each other's/dynamic
     * geometry and flicker or disappear. */
    mesh_restore_model_buffers();
    GL_BindArrays(VA_NONE);
    tessfunc(mesh);
    if (q2prox_mesh_cpu_tess_draw && q2prox_mesh_cpu_tess_va != VA_NONE) {
        GL_RebindArrays(q2prox_mesh_cpu_tess_va);
        mesh_bind_cpu_tess_indices(mesh->indices, mesh->numindices);
    }
    return true;
}

static const image_t *skin_for_mesh(image_t **skins, int num_skins)
{
    const entity_t *ent = glr.ent;

    if (ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL))
        return R_SHELLTEXTURE;

    if (ent->skin)
        return IMG_ForHandle(ent->skin);

    if (!num_skins)
        return R_NOTEXTURE;

    if (ent->skinnum < 0 || ent->skinnum >= num_skins) {
        Com_DPrintf("GL_DrawAliasModel: no such skin: %d\n", ent->skinnum);
        return skins[0];
    }

    if (skins[ent->skinnum] == R_NOTEXTURE)
        return skins[0];

    return skins[ent->skinnum];
}

static void bind_alias_arrays(const maliasmesh_t *mesh)
{
    uintptr_t base = (uintptr_t)mesh->verts;
    uintptr_t old_ofs = base + oldframenum * mesh->numverts * sizeof(mesh->verts[0]);
    uintptr_t new_ofs = base + newframenum * mesh->numverts * sizeof(mesh->verts[0]);

    qglVertexAttribPointer(VERT_ATTR_MESH_TC, 2, GL_FLOAT, GL_FALSE, 0, mesh->tcoords);
    qglVertexAttribIPointer(VERT_ATTR_MESH_NEW_POS, 4, GL_SHORT, 0, VBO_OFS(new_ofs));

    if (oldframenum == newframenum) {
        GL_ArrayBits(GLA_MESH_STATIC);
    } else {
        qglVertexAttribIPointer(VERT_ATTR_MESH_OLD_POS, 4, GL_SHORT, 0, VBO_OFS(old_ofs));
        GL_ArrayBits(GLA_MESH_LERP);
    }
}

/* Q2PRO-X AVFX sky-cross ships (TZ 2026-07-07): extra GLS bits ORed into the
 * alias mesh state by draw_alias_mesh().  GL_DrawAliasModel sets this for the
 * RF_AVFX_SKY_CROSS dual sub-pass — the SKY sub-pass forces depth-test + depth-
 * write off so the ship paints over the depth-writing skybox cupola, exactly
 * like R_DrawAvfxMeteorImpactsPass.  Zero for every ordinary draw. */
static glStateBits_t mesh_avfx_sky_cross_extra_state;

static void draw_alias_mesh(const model_t *model,
                            const maliasmesh_t *mesh,
                            void (*tessfunc)(const maliasmesh_t *),
                            const uint16_t *indices, int num_indices,
                            const maliastc_t *tcoords, int num_verts,
                            image_t **skins, int num_skins,
                            q2prox_puddle_reflect_rebind_t reflect_rebind,
                            void *reflect_rebind_ctx,
                            q2prox_cel_shell_rebind_t cel_rebind,
                            void *cel_rebind_ctx)
{
    glStateBits_t state;
    const image_t *skin;
    const uint16_t *cpu_indices = indices;
    float puddle_reflect_alpha = 0.0f;
    GLint puddle_reflect_box[4] = { 0, 0, 0, 0 };
    bool puddle_reflect_ready = false;

    if (alias_cel_only) {
        GL_LoadMatrix(glr.entmatrix);
        if (q2prox_mesh_cpu_tess_draw) {
            GL_RebindArrays(q2prox_mesh_cpu_tess_va);
            mesh_bind_cpu_tess_indices(cpu_indices, num_indices);
            if (!(gl_config.caps & QGL_CAP_CLIENT_VA)) indices = NULL;
        }
        if (!draw_celshading_fallback_shell(mesh, tessfunc, cpu_indices,
                num_indices, num_verts, 0, cel_rebind, cel_rebind_ctx)) {
            GL_LockArrays(num_verts);
            GL_UnlockArrays();
            draw_celshading(indices, num_indices);
        }
        mesh_restore_model_buffers_after_cpu_tess();
        return;
    }

    q2prox_puddle_reflection_touch_frame();
    r_avfx_puddle_model_reflect_entries++;
    c.trisDrawn += num_indices / 3;

    const bool reflect_can_rebind = (mesh && tessfunc) || reflect_rebind;
    const bool ship_reflect_draw = glr.ent && (glr.ent->flags & RF_AVFX_SKY_CROSS);

    if (q2prox_puddle_reflect_late_replay && drawshadow != SHADOW_ONLY && reflect_can_rebind) {
        r_avfx_puddle_model_reflect_candidates++;
        const uint64_t setup_t0 = Sys_Microseconds();
        const bool reflect_setup_ok = q2prox_reflect_water_mode
            ? q2prox_setup_water_model_reflection(model, &puddle_reflect_alpha)
            : q2prox_setup_puddle_model_reflection(model,
                                                    &puddle_reflect_alpha);
        const unsigned setup_us = (unsigned)(Sys_Microseconds() - setup_t0);
        r_avfx_reflect_setup_us += setup_us;
        if (ship_reflect_draw)
            r_avfx_ship_reflect_setup_us += setup_us;
        if (reflect_setup_ok) {
            r_avfx_puddle_model_reflect_setup++;
            /* Stencil window is built by draw_puddle_reflection_face_mask()
             * (the wet-receiver union) right before the mirror draw.  Just keep
             * the full-viewport scissor + the per-model array rebind. */
            if (q2prox_puddle_reflection_receiver_scissor(puddle_reflect_box)) {
                const bool rebound = reflect_rebind
                    ? reflect_rebind(reflect_rebind_ctx)
                    : q2prox_rebind_md2_reflection_arrays(mesh, tessfunc);
                if (rebound) {
                    r_avfx_puddle_model_reflect_stencil++;
                    puddle_reflect_ready = true;
                }
            }
        }
    }

    /* CPU-tess draw: positions/colors live in tess.vertices and `indices` is a
     * CPU pointer.  On VBO backends GL_DrawAliasModel has just bound the model
     * VBO/EBO.  Vertex attrib pointers capture the GL_ARRAY_BUFFER binding when
     * qglVertexAttribPointer is called, so we must force-reinstall VA_MESH_*
     * after that model VBO bind; rebinding buffer 0 at draw time is too late.
     * Then mirror GL_DrawIndexed for indices: client indices with EBO 0, else a
     * dynamic EBO.  The GPU/VBO-offset path keeps the model buffers bound. */
    if (q2prox_mesh_cpu_tess_draw) {
        if (q2prox_mesh_cpu_tess_va != VA_NONE)
            GL_RebindArrays(q2prox_mesh_cpu_tess_va);

        mesh_bind_cpu_tess_indices(indices, num_indices);
        if (!(gl_config.caps & QGL_CAP_CLIENT_VA))
            indices = NULL;
    }

    if (q2prox_puddle_reflect_late_replay) {
        if (puddle_reflect_ready) {
            skin = skin_for_mesh(skins, num_skins);
            /* PRIMARY reflection window: the CONTACT FLOOR FACE (world VBO,
             * VA_3D), built BEFORE re-asserting this model's attribs and before
             * the lock.  VA_3D shares attribute slots 0/1/2 with the mesh layout,
             * so it clobbers them — the re-assert just below restores THIS model's
             * pointers for the mirror draw.  The face footprint is broad and
             * world-static, so it covers the elevated-pickup mirror projection
             * without clipping or rotating with the model, and works on heap- and
             * VBO-world alike (it never reads the world vertex array).  Water mode
             * stamps the visible BSP water polygon(s) instead of the wet union. */
            const uint64_t mask_t0 = Sys_Microseconds();
            const bool mask_ok = q2prox_reflect_water_mode
                ? draw_water_reflection_face_mask(false)
                : draw_puddle_reflection_face_mask(false);
            const unsigned mask_us = (unsigned)(Sys_Microseconds() - mask_t0);
            r_avfx_reflect_mask_us += mask_us;
            if (ship_reflect_draw)
                r_avfx_ship_reflect_mask_us += mask_us;
            /* Q2PRO-X AVFX 1.4 — ANGLE attrib re-latch guard (same class as the
             * COLOR-attrib reassert in the normal mesh draw, mesh.c ~2607-2620).
             * The stencil pass binds VA_EFFECT, re-pointing the SHARED attrib
             * slots 0/1 (POS/TC, which MD2 reuses as MESH_TC/MESH_NEW_POS) into
             * the dynamic buffer.  The earlier rebind re-points them to THIS
             * model's VBO, but skin_for_mesh + the path switches between then and
             * the draw let ANGLE/D3D11 keep slots 0/1 latched to the previous
             * model's / the dynamic buffer's pointers — so the 2nd+ reflected
             * model in a frame sampled stale geometry and rasterized nothing
             * inside its stencil window.  That is the observed "only the FIRST
             * model reflects; others (and other categories) starve; near-equal
             * pairs alternate as their list order flips" bug.  Re-assert THIS
             * model's own attrib pointers against its VBO immediately before the
             * mirror draw — deterministically, every model. */
            const uint64_t rebind_t0 = Sys_Microseconds();
            if (reflect_rebind)
                reflect_rebind(reflect_rebind_ctx);
            else if (mesh && tessfunc)
                q2prox_rebind_md2_reflection_arrays(mesh, tessfunc);
            /* CPU-tess (MD5) skin colour: reflect_rebind installed VA_MESH_FLAT/
             * SHADE (POS[,COLOR]) but NOT the skin texcoord slot, and meshbits==0
             * so the mirror uses the SAME generic program as the normal draw —
             * which enables TC + points it at the per-mesh tcoords.  Without that
             * the shader reads the default TC -> greyscale.  Do it HERE, BEFORE
             * GL_LockArrays: on CLIENT_VA that lock compiles the current arrays, so
             * changing them inside the mirror draw (after the lock) faulted ANGLE
             * (the previous 0xc0000005).  `tcoords` is the model's own skin coords
             * (valid pointer), so no stale fetch.  The mask ignores TC (colorMask
             * off); the mirror samples the skin.  GPU MD2 keeps currentva==VA_NONE
             * and its rebind already set MESH_TC, so it's skipped here. */
            if (gls.currentva && tcoords) {
                const bool need_color =
                    dotshading || (glr.ent && (glr.ent->flags & RF_VIS_PART_TINT));
                GL_ArrayBits(need_color ? (GLA_VERTEX | GLA_TC | GLA_COLOR)
                                        : (GLA_VERTEX | GLA_TC));
                gl_backend->tex_coord_pointer((const GLfloat *)tcoords);
                if (need_color) {
                    const void *color_ptr = (gl_config.caps & QGL_CAP_CLIENT_VA)
                        ? (const void *)(tess.vertices + 4)
                        : VBO_OFS(4 * sizeof(GLfloat));
                    qglVertexAttribPointer(VERT_ATTR_COLOR, 4, GL_FLOAT, GL_FALSE,
                                           VERTEX_SIZE * sizeof(GLfloat), color_ptr);
                }
            }
            r_avfx_reflect_rebind_us +=
                (unsigned)(Sys_Microseconds() - rebind_t0);
            /* Window is the wet receiver union (puddle) or the visible water body
             * (water), drawn above before the re-assert; it works on every map so
             * there is no rotation-dependent silhouette fallback to clip.  Codex
             * hardening 2026-06-26: skip the mirror draw when the stencil mask
             * failed to emit, so it can't sample the previous model's stale
             * stencil window. */
            const uint64_t draw_t0 = Sys_Microseconds();
            if (mask_ok)
                draw_puddle_model_reflection(model, indices, num_indices, num_verts,
                                             skin, tcoords,
                                             puddle_reflect_alpha, puddle_reflect_box);
            const unsigned draw_us = (unsigned)(Sys_Microseconds() - draw_t0);
            r_avfx_reflect_draw_us += draw_us;
            if (ship_reflect_draw)
                r_avfx_ship_reflect_draw_us += draw_us;
            /* UN-stamp THIS model's receiver from stencil bit 0x02 (world-space ZERO
             * draw, mask 0x02) so the next model starts with a clean window WITHOUT a
             * glClear/fullscreen pass that would disturb the sky-stencil bit (0x01)
             * meteor bodies test.  The mirror never writes depth (GLS_DEPTHMASK_FALSE
             * | GLS_DEPTHTEST_DISABLE), so the same depth test (LEQUAL) un-stamps
             * exactly the pixels the pre-mirror stamp set. */
            if (mask_ok) {
                const uint64_t clear_t0 = Sys_Microseconds();
                if (q2prox_reflect_water_mode)
                    draw_water_reflection_face_mask(true);
                else
                    draw_puddle_reflection_face_mask(true);
                const unsigned clear_us =
                    (unsigned)(Sys_Microseconds() - clear_t0);
                r_avfx_reflect_clear_us += clear_us;
                if (ship_reflect_draw)
                    r_avfx_ship_reflect_clear_us += clear_us;
            }
        }
        mesh_restore_model_buffers_after_cpu_tess();
        return;
    }

    // if the model was culled, just draw the shadow
    if (drawshadow == SHADOW_ONLY) {
        /* Upload/lock the source stream, then release native WGL's compiled
         * array before the shadow pass changes matrices and array state. */
        GL_LockArrays(num_verts);
        GL_UnlockArrays();
        draw_model_shadow(indices, num_indices);
        mesh_restore_model_buffers_after_cpu_tess();
        return;
    }

    // fall back to entity matrix
    GL_LoadMatrix(glr.entmatrix);

    /* This draw owns the bloom policy; restore it before any other producer.
     * Fill colour/alpha and depth behaviour remain exactly as selected. */
    float saved_bloom_source = R_BloomSource(R_BloomEntityGain(glr.ent));
    const bool vis_bloom_overlay = (glr.ent->flags & (RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_PART_TINT)) != 0;
    vec4_t saved_vis_bloom;
    Vector4Copy(gls.u_block.vis_bloom, saved_vis_bloom);
    /* gl_modulate_group_* outside `color` (group_draw_scales); restored with
     * the bloom policy after the draw. */
    float group_glow, group_bloom_gain;
    group_draw_scales(glr.ent, &group_glow, &group_bloom_gain);
    const float saved_intensity2 = gls.u_block.intensity2;
    gls.u_block.intensity2 = saved_intensity2 * group_glow;
    Vector4Set(gls.u_block.vis_bloom, vis_bloom_overlay ? 1.0f : 0.0f,
               vis_bloom_overlay ? group_bloom_gain : 0.0f,
               (glr.ent->flags & RF_VIS_ADDITIVE) ? 1.0f : 0.0f,
               player_highlight_material(glr.ent));
    gls.u_block_dirty = true;

    uniform_mesh_color(color[0], color[1], color[2], color[3]);
    GL_LoadUniforms();

    // avoid drawing hidden faces by pre-filling depth buffer, but not for
    // explosions and muzzleflashes.
    //
    // Q2PRO-X 2026-04-26 perf: also skip for visibility-highlight overlay
    // copies (RF_VIS_SHELL / RF_VIS_TINT).  The base entity that the
    // overlay duplicates already runs through this loop the same frame and
    // pre-fills depth itself, so a second prefill on the overlay is
    // redundant work.  On a deathmatch map with ~30 highlightable items
    // this halves the highlight-related draw count (was 4 GL draws per
    // item: shell-prefill + shell + tint-prefill + tint; now 2: shell +
    // tint).  Additive overlays (RF_VIS_ADDITIVE) lack RF_TRANSLUCENT and
    // never entered this branch anyway.
    if ((glr.ent->flags & (RF_FULLBRIGHT | RF_TRANSLUCENT)) == RF_TRANSLUCENT
     && !(glr.ent->flags & (RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_PART_TINT))) {
        if (gls.currentva) {
            GL_StateBits(GLS_DEFAULT);
            GL_ArrayBits(GLA_VERTEX);
        } else {
            GL_StateBits(meshbits & ~GLS_MESH_SHADE);
        }
        GL_BindTexture(TMU_TEXTURE, TEXNUM_WHITE);
        qglColorMask(0, 0, 0, 0);

        GL_LockArrays(num_verts);
        qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);
        GL_UnlockArrays();

        qglColorMask(1, 1, 1, 1);
    }

    /* Q2PRO-X 2026-04-26 perf — Option H "overlay-light fragment path".
     *
     * Visibility-highlight overlay copies (RF_VIS_SHELL / RF_VIS_TINT,
     * including the per-pass mutated state of an RF_VIS_COMBINED
     * entity) don't need fog tinting, glowmap multiply, bloom output,
     * or cel-shading edge passes.  Those features are visually
     * irrelevant on a translucent overlay and add real fragment-shader
     * + MRT-attachment cost — particularly painful on win32egl/ANGLE
     * where each fragment-side feature multiplies the GL→D3D shader
     * variant cost.
     *
     * `gl_vis_overlay_lite` is a bitmask so PO can isolate each
     * stripped feature in the diagnostic matrix:
     *   bit 0 (1)  = strip fog
     *   bit 1 (2)  = strip glowmap
     *   bit 2 (4)  = strip bloom MRT writes
     *   bit 3 (8)  = skip cel-shading on overlays
     *   bit 4 (16) = swap tint-pass skin texture for TEXNUM_WHITE
     *
     * Default 0 — legacy visual baseline.  v3 isolation matrix
     * (condump 3) showed every bit produces zero measurable fps win
     * on PO's win32egl/ANGLE config, so the bitmask is purely a
     * diagnostic surface now.  Setting 31 enables the full strip
     * suite (all five features off) for visual comparison. */
    bool is_vis_overlay = (glr.ent->flags & (RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_PART_TINT)) != 0;
    bool is_vis_tint    = (glr.ent->flags & (RF_VIS_TINT | RF_VIS_PART_TINT)) != 0
                       && !(glr.ent->flags & RF_VIS_SHELL);
    bool is_part_tint   = (glr.ent->flags & RF_VIS_PART_TINT) != 0;
    /* fullbright / debug viz want the raw per-vertex part colour, not the
     * skin-modulated one — swap the skin for TEXNUM_WHITE in those cases. */
    bool part_force_white = q2prox_part_tint_force_white_(glr.ent);
    int  lite_bits      = is_vis_overlay && gl_vis_overlay_lite
                          ? gl_vis_overlay_lite->integer : 0;
    bool strip_fog   = (lite_bits & 1)  != 0;
    bool strip_glow  = (lite_bits & 2)  != 0 || fullbright_held_weapon(glr.ent);
    bool strip_bloom = (lite_bits & 4)  != 0;
    bool strip_cel   = (lite_bits & 8)  != 0;
    bool strip_skin  = (lite_bits & 16) != 0 && is_vis_tint;

    /* Q2PRO-X 2026-04-26 perf-debug: r_vis_overlay_debug_mode-driven
     * overlay-only behaviour modifications.  Active only on overlay
     * draws — base-entity rendering untouched. */
    int dbg_mode = is_vis_overlay && r_vis_overlay_debug_mode
                   ? r_vis_overlay_debug_mode->integer : 0;
    bool dbg_skip_draw     = dbg_mode == 1;  // skip qglDrawElements
    bool dbg_colormask_off = dbg_mode == 2;  // draw with no colour writes
    bool dbg_force_opaque  = dbg_mode == 3;  // skip GLS_BLEND_BLEND

    state = GLS_INTENSITY_ENABLE;
    if (!strip_fog) {
        /* RF_AVFX_SKY_CROSS entities live on the far celestial shell.  Feeding
         * that distance to ordinary world fog drives its quadratic factor to
         * almost 1 and replaces the complete MD2 skin with the fog colour
         * (typically the flat yellow/olive "untextured" ships reported by PO).
         * Treat them like the sky they occupy: only the explicit sky-fog factor
         * applies.  Ordinary alias entities retain the world-fog path. */
        state |= (glr.ent->flags & RF_AVFX_SKY_CROSS)
               ? glr.fog_bits_sky : glr.fog_bits;
    }
    if (!gls.currentva)
        state |= meshbits;
    else if ((dotshading && !is_vis_overlay) || is_part_tint)
        state |= GLS_SHADE_SMOOTH;   /* part-tint feeds per-vertex part colour */

    if (glr.ent->flags & RF_VIS_FUSED_OVER)
        state |= GLS_BLEND_PREMULT_OVER | GLS_DEPTHMASK_FALSE;
    else if (glr.ent->flags & RF_VIS_ADDITIVE)
        state |= GLS_BLEND_ADD | GLS_DEPTHMASK_FALSE;
    else if ((glr.ent->flags & RF_TRANSLUCENT) && !dbg_force_opaque)
        state |= GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE;

    skin = skin_for_mesh(skins, num_skins);
    if (skin->texnum2 && !strip_glow)
        state |= GLS_GLOWMAP_ENABLE;

    if (glr.framebuffer_bound && glr.framebuffer_bloom_on && R_EffectiveBloom() && !strip_bloom) {
        state |= GLS_BLOOM_GENERATE;
        /* Q2PRO-X 2026-04-27 v9.3 — extend bloom-shell trigger to
         * RF_VIS_TINT so tint pass also contributes to bloom over
         * the full overlay area (not just thin DM-clamped shell
         * silhouette).  Confirmed working by PO. */
        if (glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_PART_TINT))
            state |= GLS_BLOOM_SHELL;
    }

    /* AVFX sky-cross ships: sky sub-pass forces depth off (paint over cupola). */
    state |= mesh_avfx_sky_cross_extra_state;

    GL_StateBits(state);

    /* Tint pass: skin is invisible behind the flat colour, swap to
     * TEXNUM_WHITE so the fragment fetch is a cache-friendly 1×1
     * lookup instead of the model's full skin texture. */
    GL_BindTexture(TMU_TEXTURE,
                   (strip_skin || part_force_white) ? TEXNUM_WHITE : skin->texnum);

    if (skin->texnum2 && !strip_glow)
        GL_BindTexture(TMU_GLOWMAP, skin->texnum2);

    if (gls.currentva) {
        if (dotshading || is_part_tint)
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);
        else
            GL_ArrayBits(GLA_VERTEX | GLA_TC);
        gl_backend->tex_coord_pointer((const GLfloat *)tcoords);
        if (dotshading || is_part_tint) {
            const void *color_ptr;
            /* VA_MESH_SHADE's color attribute points at tess.vertices + 4 when
             * GL_BindArrays() installs the default layout.  draw_alias_mesh()
             * then overrides the texcoord pointer with per-mesh tcoords, and
             * after several overlay/mesh path switches ANGLE can keep the
             * COLOR attribute latched to a stale constant/pointer.  Reassert
             * the interleaved CPU-tess color stream immediately before draw so
             * CPU-generated dotshading and RF_VIS_PART_TINT part colors reach
             * the generic v_color shader input. */
            if (gl_config.caps & QGL_CAP_CLIENT_VA)
                color_ptr = (const void *)(tess.vertices + 4);
            else
                color_ptr = VBO_OFS(4 * sizeof(GLfloat));
            qglVertexAttribPointer(VERT_ATTR_COLOR, 4, GL_FLOAT, GL_FALSE,
                                   VERTEX_SIZE * sizeof(GLfloat), color_ptr);
        }
    }

    GL_LockArrays(num_verts);

    /* Q2PRO-X 2026-04-26 perf-debug:
     *   mode 1 — skip the actual GL draw entirely; counts as
     *            r_vis_overlay_noop_skipped so PO can confirm the
     *            test mode took effect.  Tells us how much of the
     *            overlay cost was the qglDrawElements vs everything
     *            around it.
     *   mode 2 — draw with colour writes disabled.  Same vertex
     *            transform + raster + depth test, no fragment-shader
     *            colour output.  Splits raster/depth cost from
     *            fragment-shader+blend cost. */
    if (dbg_skip_draw) {
        r_vis_overlay_noop_skipped++;
    } else {
        if (dbg_colormask_off)
            qglColorMask(0, 0, 0, 0);

        qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, indices);

        if (dbg_colormask_off)
            qglColorMask(1, 1, 1, 1);

        if (is_vis_overlay)
            r_vis_overlay_draw_calls++;
    }

    /* EXT_compiled_vertex_array forbids changing client-array state between
     * LockArrays/UnlockArrays.  Cel, showtris and especially soft shadows do
     * exactly that, so the ordinary mesh draw owns the lock only until its
     * qglDrawElements has completed.  The cel fallback owns any later lock it
     * needs for its temporary shell stream. */
    GL_UnlockArrays();

    R_BloomSource(saved_bloom_source);
    Vector4Copy(saved_vis_bloom, gls.u_block.vis_bloom);
    gls.u_block.intensity2 = saved_intensity2;
    gls.u_block_dirty = true;

    /* Cel-shading is a per-edge geometry pass that sits on top of the
     * mesh.  Overlays already saturate the silhouette via the
     * shell/tint passes themselves; no need to add another outline. */
    if (!alias_cel_deferred && !strip_cel && !draw_celshading_fallback_shell(mesh, tessfunc, cpu_indices,
            num_indices, num_verts, state, cel_rebind, cel_rebind_ctx))
        draw_celshading(indices, num_indices);

    if (gl_showtris->integer & SHOWTRIS_MESH)
        GL_DrawOutlines(num_indices, GL_UNSIGNED_SHORT, indices);

    draw_model_shadow(indices, num_indices);
    mesh_restore_model_buffers_after_cpu_tess();
}

#if USE_MD5

#if (defined __OPTIMIZE__) && (defined __GNUC__) && !(defined __clang__)
#pragma GCC optimize("O3")
#endif

// for the given vertex, set of weights & skeleton, calculate
// the output vertex (and optionally normal).
static q_forceinline void calc_skel_vert(const md5_vertex_t *vert,
                                         const md5_mesh_t *mesh,
                                         const md5_joint_t *skeleton,
                                         float *restrict out_position,
                                         float *restrict out_normal)
{
    VectorClear(out_position);

    if (out_normal)
        VectorClear(out_normal);

    for (int i = 0; i < vert->count; i++) {
        const md5_weight_t *weight = &mesh->weights[vert->start + i];
        const md5_joint_t *joint = &skeleton[mesh->jointnums[vert->start + i]];

        vec3_t wv;
        VectorRotate(weight->pos, joint->axis, wv);

        VectorMA(joint->pos, joint->scale, wv, wv);
        VectorMA(out_position, weight->bias, wv, out_position);

        if (out_normal) {
            VectorRotate(vert->normal, joint->axis, wv);
            VectorMA(out_normal, weight->bias, wv, out_normal);
        }
    }
}

static void tess_plain_skel(const md5_mesh_t *mesh, const md5_joint_t *skeleton)
{
    for (int i = 0; i < mesh->num_verts; i++) {
        /* Q2PRO-X P2M-B: deform skinned local position post-skinning,
         * Codex Q3 binding direction. */
        vec3_t skinned;
        calc_skel_vert(&mesh->vertices[i], mesh, skeleton, skinned, NULL);
        q2prox_shape_deform_local(skinned);
        tess.vertices[i * 4 + 0] = skinned[0];
        tess.vertices[i * 4 + 1] = skinned[1];
        tess.vertices[i * 4 + 2] = skinned[2];
    }
}

static void tess_shade_skel(const md5_mesh_t *mesh, const md5_joint_t *skeleton)
{
    vec_t *dst_vert = tess.vertices;

    for (int i = 0; i < mesh->num_verts; i++) {
        vec3_t skinned, normal;
        calc_skel_vert(&mesh->vertices[i], mesh, skeleton, skinned, normal);

        /* Q2PRO-X P2M-B */
        q2prox_shape_deform_local(skinned);

        vec_t d = shadedot(normal);
        dst_vert[0] = skinned[0];
        dst_vert[1] = skinned[1];
        dst_vert[2] = skinned[2];
        dst_vert[4] = color[0] * d;
        dst_vert[5] = color[1] * d;
        dst_vert[6] = color[2] * d;
        dst_vert[7] = color[3];

        dst_vert += VERTEX_SIZE;
    }
}

static void tess_shell_skel(const md5_mesh_t *mesh, const md5_joint_t *skeleton)
{
    for (int i = 0; i < mesh->num_verts; i++) {
        vec3_t position, normal;
        calc_skel_vert(&mesh->vertices[i], mesh, skeleton, position, normal);

        /* Q2PRO-X P2M-B: deform skinned base, then add shell offset
         * along normal — same precedence as MD2 shell. */
        q2prox_shape_deform_local(position);

        item_shell_normal(normal);
        VectorMA(position, shellscale, normal, &tess.vertices[i * 4]);
    }
}

static bool md5_cpu_mesh_view(const md5_mesh_t *mesh, md5_mesh_t *out)
{
    *out = *mesh;
    out->vertices  = mesh->cpu_vertices  ? mesh->cpu_vertices  : mesh->vertices;
    out->tcoords   = mesh->cpu_tcoords   ? mesh->cpu_tcoords   : mesh->tcoords;
    out->indices   = mesh->cpu_indices   ? mesh->cpu_indices   : mesh->indices;
    out->weights   = mesh->cpu_weights   ? mesh->cpu_weights   : mesh->weights;
    out->jointnums = mesh->cpu_jointnums ? mesh->cpu_jointnums : mesh->jointnums;
    /* complete CPU view: every array CPU-tess + the CPU-index draw needs */
    return out->vertices && out->tcoords && out->indices && out->weights && out->jointnums;
}

static void setup_part_bounds_md5(const md5_model_t *model, const md5_joint_t *skel)
{
    vec3_t mins, maxs;
    bool any = false;

    ClearBounds(mins, maxs);
    for (int m = 0; m < model->num_meshes; m++) {
        md5_mesh_t cpu_mesh;
        if (!md5_cpu_mesh_view(&model->meshes[m], &cpu_mesh))
            continue;
        for (int i = 0; i < cpu_mesh.num_verts; i++) {
            vec3_t skinned;
            calc_skel_vert(&cpu_mesh.vertices[i], &cpu_mesh, skel, skinned, NULL);
            q2prox_shape_deform_local(skinned);
            AddPointToBounds(skinned, mins, maxs);
            any = true;
        }
    }

    if (!any) {
        VectorClear(part_bounds_min);
        VectorSet(part_bounds_inv, 1.0f, 1.0f, 1.0f);
        return;
    }

    for (int i = 0; i < 3; i++) {
        float extent = maxs[i] - mins[i];
        part_bounds_min[i] = mins[i];
        part_bounds_inv[i] = extent > 1e-6f ? 1.0f / extent : 0.0f;
    }
}

static void tess_part_skel(const md5_model_t *model, const md5_mesh_t *mesh, const md5_joint_t *skeleton)
{
    md5_mesh_t cpu_mesh;
    if (!md5_cpu_mesh_view(mesh, &cpu_mesh))
        return;

    vec_t *dst_vert = tess.vertices;
    for (int i = 0; i < cpu_mesh.num_verts; i++) {
        vec3_t skinned, np;
        vec4_t pc;

        calc_skel_vert(&cpu_mesh.vertices[i], &cpu_mesh, skeleton, skinned, NULL);
        q2prox_shape_deform_local(skinned);

        float weights[4] = { 0, 0, 0, 0 };
        float wsum = 0.0f;
        const md5_vertex_t *vert = &cpu_mesh.vertices[i];
        for (int j = 0; j < vert->count; j++) {
            int wi = vert->start + j;
            int joint = cpu_mesh.jointnums[wi];
            uint8_t part = MD5_VIS_PART_TORSO;
            if (joint >= 0 && joint < model->num_joints)
                part = model->joint_parts[joint];
            if (part > MD5_VIS_PART_LEGS)
                part = MD5_VIS_PART_TORSO;
            float bias = cpu_mesh.weights[wi].bias;
            weights[part] += bias;
            wsum += bias;
        }

        if (wsum > 0.001f && (((glr.ent->vis_part_bits >> 6) & 3) != 2)) {
            q2prox_part_color_from_weights_(weights, pc);
        } else {
            q2prox_part_normalize_local_(skinned, np);
            q2prox_part_classify_(np, pc);
        }

        dst_vert[0] = skinned[0];
        dst_vert[1] = skinned[1];
        dst_vert[2] = skinned[2];
        dst_vert[4] = pc[0];
        dst_vert[5] = pc[1];
        dst_vert[6] = pc[2];
        dst_vert[7] = pc[3];
        dst_vert += VERTEX_SIZE;
    }
}

static void lerp_alias_skeleton(const md5_model_t *model)
{
    unsigned frame_a = oldframenum % model->num_frames;
    unsigned frame_b = newframenum % model->num_frames;
    const md5_joint_t *skel_a = &model->skeleton_frames[frame_a * model->num_joints];
    const md5_joint_t *skel_b = &model->skeleton_frames[frame_b * model->num_joints];
    md5_joint_t *out = temp_skeleton;

    for (int i = 0; i < model->num_joints; i++, skel_a++, skel_b++, out++) {
        out->scale = skel_b->scale;
        LerpVector2(skel_a->pos, skel_b->pos, backlerp, frontlerp, out->pos);
        Quat_SLerp(skel_a->orient, skel_b->orient, backlerp, frontlerp, out->orient);
        Quat_ToAxis(out->orient, out->axis);
    }
}

#if (defined __OPTIMIZE__) && (defined __GNUC__) && !(defined __clang__)
#pragma GCC reset_options
#endif

/* ------------------------------------------------------------------ */
/* Q2PRO-X 1.6 Player Contact - wound sampling on the skeletal mesh.   */
/* ------------------------------------------------------------------ */

bool R_AvfxMd5WoundEligible(const model_t *mod)
{
    return mod && mod->skeleton && gl_md5_use && gl_md5_use->integer;
}

/* The interpolated skeleton for one (frame, oldframe, backlerp) triple, in a
 * buffer of our own - temp_skeleton belongs to the model draw and this runs
 * outside it.  Memoised: one wound has many fragments, and every fragment of
 * every wound on the same entity shares the pose. */
static const md5_joint_t *avfx_wound_skeleton(const md5_model_t *model,
                                              int frame, int oldframe,
                                              float lerp_back)
{
    static md5_joint_t   skel[MD5_MAX_JOINTS];
    static const md5_model_t *last_model;
    static int   last_frame = -1, last_oldframe = -1;
    static float last_back = -1.0f;

    unsigned frame_a, frame_b;
    const md5_joint_t *skel_a, *skel_b;
    md5_joint_t *out;
    float lerp_front = 1.0f - lerp_back;

    if (model->num_frames <= 0 || model->num_joints <= 0
        || model->num_joints > MD5_MAX_JOINTS)
        return NULL;

    if (model == last_model && frame == last_frame
        && oldframe == last_oldframe && lerp_back == last_back)
        return skel;

    frame_a = (unsigned)oldframe % model->num_frames;
    frame_b = (unsigned)frame % model->num_frames;
    skel_a = &model->skeleton_frames[frame_a * model->num_joints];
    skel_b = &model->skeleton_frames[frame_b * model->num_joints];
    out = skel;
    for (int i = 0; i < model->num_joints; i++, skel_a++, skel_b++, out++) {
        out->scale = skel_b->scale;
        LerpVector2(skel_a->pos, skel_b->pos, lerp_back, lerp_front, out->pos);
        Quat_SLerp(skel_a->orient, skel_b->orient, lerp_back, lerp_front,
                   out->orient);
        Quat_ToAxis(out->orient, out->axis);
    }
    last_model = model;
    last_frame = frame;
    last_oldframe = oldframe;
    last_back = lerp_back;
    return skel;
}

bool R_Md5FrameBounds(const model_t *mod, unsigned frame, vec3_t mins, vec3_t maxs)
{
    const md5_model_t *model = mod ? mod->skeleton : NULL;
    const md5_joint_t *skel;

    if (!model || model->num_frames < 1 || model->num_joints < 1)
        return false;
    skel = &model->skeleton_frames[frame % model->num_frames * model->num_joints];
    ClearBounds(mins, maxs);
    for (int m = 0; m < model->num_meshes; m++) {
        const md5_mesh_t *mesh = &model->meshes[m];
        md5_mesh_t cpu = *mesh;

        /* After VBO upload only the cpu_* copies are dereferenceable; without
         * an upload (no GPU lerp) the arrays themselves are. */
        if (gl_static.use_gpu_lerp
            && (!mesh->cpu_vertices || !mesh->cpu_weights || !mesh->cpu_jointnums))
            return false;
        cpu.vertices = mesh->cpu_vertices ? mesh->cpu_vertices : mesh->vertices;
        cpu.weights = mesh->cpu_weights ? mesh->cpu_weights : mesh->weights;
        cpu.jointnums = mesh->cpu_jointnums ? mesh->cpu_jointnums : mesh->jointnums;
        if (!cpu.vertices || !cpu.weights || !cpu.jointnums)
            return false;
        for (int i = 0; i < cpu.num_verts; i++) {
            vec3_t p;
            calc_skel_vert(&cpu.vertices[i], &cpu, skel, p, NULL);
            AddPointToBounds(p, mins, maxs);
        }
    }
    return mins[0] <= maxs[0];
}

bool R_AvfxMd5SampleWoundTri(const model_t *mod, int mesh_index, int tri,
                             int frame, int oldframe, float lerp_back,
                             vec3_t out[3])
{
    const md5_model_t *model;
    const md5_mesh_t *mesh;
    const uint16_t *indices;
    const md5_joint_t *skel;

    if (!R_AvfxMd5WoundEligible(mod))
        return false;
    model = mod->skeleton;
    if (mesh_index < 0 || mesh_index >= model->num_meshes)
        return false;
    mesh = &model->meshes[mesh_index];
    indices = mesh->cpu_indices ? mesh->cpu_indices : mesh->indices;
    if (!indices || tri < 0 || tri * 3 + 2 >= mesh->num_indices)
        return false;
    /* After VBO upload vertices/weights/jointnums may be FIXED UP to buffer
     * offsets; only the cpu_* copies are dereferenceable (the caster's
     * pattern above). */
    md5_mesh_t cpu = *mesh;
    cpu.vertices  = mesh->cpu_vertices  ? mesh->cpu_vertices  : mesh->vertices;
    cpu.weights   = mesh->cpu_weights   ? mesh->cpu_weights   : mesh->weights;
    cpu.jointnums = mesh->cpu_jointnums ? mesh->cpu_jointnums
                                        : mesh->jointnums;
    if (!mesh->cpu_vertices || !mesh->cpu_weights || !mesh->cpu_jointnums)
        return false;
    skel = avfx_wound_skeleton(model, frame, oldframe, lerp_back);
    if (!skel)
        return false;
    for (int k = 0; k < 3; k++)
        calc_skel_vert(&cpu.vertices[indices[tri * 3 + k]], &cpu, skel,
                       out[k], NULL);
    return true;
}

/* Skinned-pose cache for the wound resolver.  One skinning per (model,
 * frame): every vertex exactly once, shared by every wound of the same
 * server message and by both scans of the resolver.  Before this, every
 * wound skinned every triangle CORNER of every mesh, twice - about twelve
 * skinnings per vertex per wound - on the client thread inside the message
 * parse, so twelve shotgun pellets on one HD skeleton cost tens of
 * milliseconds between two renders (PO host_speeds 2026-08-28 18:49:
 * all 34 cl 29 rf 5, the render itself clean). */
#define AVFX_WOUND_POSE_VERTS 65536
static struct {
    const md5_model_t *model;
    int      frame;
    unsigned seq;                       /* r_registration_sequence */
    int      first[MD5_MAX_MESHES];
    vec3_t   pos[AVFX_WOUND_POSE_VERTS];
} avfx_wound_pose;

static void avfx_wound_pose_skin_(const md5_mesh_t *mesh,
                                  const md5_joint_t *skel, vec3_t *dst)
{
    md5_mesh_t cpu = *mesh;
    cpu.vertices  = mesh->cpu_vertices;
    cpu.weights   = mesh->cpu_weights;
    cpu.jointnums = mesh->cpu_jointnums;
    for (int v = 0; v < mesh->num_verts; v++)
        calc_skel_vert(&cpu.vertices[v], &cpu, skel, dst[v], NULL);
}

static bool avfx_wound_pose_mesh_ok_(const md5_mesh_t *mesh)
{
    return mesh->cpu_vertices && mesh->cpu_weights && mesh->cpu_jointnums
        && mesh->num_verts > 0;
}

/* Every vertex of `model` posed in `frame`, or NULL when the model does not
 * fit the cache; the caller then poses one mesh at a time through
 * avfx_wound_pose_one_. */
static const vec3_t *avfx_wound_pose_(const md5_model_t *model, int frame,
                                      const md5_joint_t *skel)
{
    int total = 0;

    if (model->num_meshes > MD5_MAX_MESHES)
        return NULL;
    for (int m = 0; m < model->num_meshes; m++)
        total += model->meshes[m].num_verts;
    if (total > AVFX_WOUND_POSE_VERTS)
        return NULL;
    if (avfx_wound_pose.model == model && avfx_wound_pose.frame == frame
        && avfx_wound_pose.seq == r_registration_sequence)
        return avfx_wound_pose.pos;

    total = 0;
    for (int m = 0; m < model->num_meshes; m++) {
        const md5_mesh_t *mesh = &model->meshes[m];
        avfx_wound_pose.first[m] = total;
        if (avfx_wound_pose_mesh_ok_(mesh))
            avfx_wound_pose_skin_(mesh, skel, &avfx_wound_pose.pos[total]);
        else if (mesh->num_verts > 0)
            memset(&avfx_wound_pose.pos[total], 0,
                   (size_t)mesh->num_verts * sizeof(vec3_t));
        total += mesh->num_verts;
    }
    avfx_wound_pose.model = model;
    avfx_wound_pose.frame = frame;
    avfx_wound_pose.seq = r_registration_sequence;
    return avfx_wound_pose.pos;
}

/* Chunk mode for a model too large for the whole-model cache: one mesh
 * posed into the scratch, the cache invalidated. */
static const vec3_t *avfx_wound_pose_one_(const md5_mesh_t *mesh,
                                          const md5_joint_t *skel)
{
    if (!avfx_wound_pose_mesh_ok_(mesh)
        || mesh->num_verts > AVFX_WOUND_POSE_VERTS)
        return NULL;
    avfx_wound_pose.model = NULL;
    avfx_wound_pose_skin_(mesh, skel, avfx_wound_pose.pos);
    return avfx_wound_pose.pos;
}

static const vec3_t *avfx_wound_pose_for_(const md5_model_t *model, int m,
                                          const vec3_t *pose,
                                          const md5_joint_t *skel)
{
    const md5_mesh_t *mesh = &model->meshes[m];
    if (pose)
        return avfx_wound_pose_mesh_ok_(mesh) ? &pose[avfx_wound_pose.first[m]]
                                              : NULL;
    return avfx_wound_pose_one_(mesh, skel);
}

bool R_AvfxMd5ResolveWoundAnchor(const model_t *mod, int frame,
                                 const vec3_t local_point, int max_fragments,
                                 r_avfx_mesh_anchor_t *out)
{
    const md5_model_t *model;
    const md5_joint_t *skel;
    const vec3_t *pose;
    int best_mesh = -1, best_tri = -1;
    float best_d2 = 1e30f;
    vec3_t best_centre = { 0, 0, 0 };

    if (!out || !R_AvfxMd5WoundEligible(mod))
        return false;
    model = mod->skeleton;
    skel = avfx_wound_skeleton(model, frame, frame, 0.0f);
    if (!skel)
        return false;
    pose = avfx_wound_pose_(model, frame, skel);

    for (int m = 0; m < model->num_meshes; m++) {
        const md5_mesh_t *mesh = &model->meshes[m];
        const uint16_t *indices = mesh->cpu_indices ? mesh->cpu_indices
                                                    : mesh->indices;
        const vec3_t *p;
        if (!indices)
            continue;
        p = avfx_wound_pose_for_(model, m, pose, skel);
        if (!p)
            continue;
        for (int t3 = 0; t3 + 2 < mesh->num_indices; t3 += 3) {
            vec3_t centre, delta;
            float d2;
            VectorAvg(p[indices[t3 + 0]], p[indices[t3 + 1]], centre);
            VectorAvg(centre, p[indices[t3 + 2]], centre);
            VectorSubtract(centre, local_point, delta);
            d2 = DotProduct(delta, delta);
            if (d2 < best_d2) {
                best_d2 = d2;
                best_mesh = m;
                best_tri = t3 / 3;
                VectorCopy(centre, best_centre);
            }
        }
    }
    if (best_tri < 0)
        return false;

    memset(out, 0, sizeof(*out));
    out->md5 = true;
    out->mesh_index = best_mesh;
    out->tri_index = best_tri;
    out->bary[0] = out->bary[1] = out->bary[2] = 1.0f / 3.0f;
    VectorCopy(best_centre, out->local_point);
    VectorSet(out->local_normal, 0.0f, 0.0f, 1.0f);

    /* The same bounded neighbourhood the MD2 anchor takes: closest triangle
     * centres inside a small radius, capped by the caller's budget. */
    {
        const md5_mesh_t *mesh = &model->meshes[best_mesh];
        const uint16_t *indices = mesh->cpu_indices ? mesh->cpu_indices
                                                    : mesh->indices;
        const vec3_t *p = avfx_wound_pose_for_(model, best_mesh, pose, skel);
        int budget = Q_clip(max_fragments, 1, R_AVFX_CONTACT_WOUND_FRAGMENTS);
        float radius2 = best_d2 + 64.0f;
        int n = 0;
        out->fragments[n++] = best_tri;
        for (int t3 = 0; p && t3 + 2 < mesh->num_indices && n < budget;
             t3 += 3) {
            vec3_t centre, delta;
            float d2;
            if (t3 / 3 == best_tri)
                continue;
            VectorAvg(p[indices[t3 + 0]], p[indices[t3 + 1]], centre);
            VectorAvg(centre, p[indices[t3 + 2]], centre);
            VectorSubtract(centre, best_centre, delta);
            d2 = DotProduct(delta, delta);
            if (d2 <= radius2)
                out->fragments[n++] = t3 / 3;
        }
        out->fragment_count = n;
    }
    return true;
}

static void bind_skel_arrays(const md5_mesh_t *mesh)
{
    if (gl_config.caps & QGL_CAP_SHADER_STORAGE) {
        qglBindBufferRange(GL_SHADER_STORAGE_BUFFER, SSBO_WEIGHTS, buffer,
                           (uintptr_t)mesh->weights, mesh->num_weights * sizeof(mesh->weights[0]));
        qglBindBufferRange(GL_SHADER_STORAGE_BUFFER, SSBO_JOINTNUMS, buffer,
                           (uintptr_t)mesh->jointnums, Q_ALIGN(mesh->num_weights, sizeof(uint32_t)));
    } else {
        Q_assert(gl_config.caps & QGL_CAP_BUFFER_TEXTURE);

        gls.u_block.mesh.weight_ofs   = (uintptr_t)mesh->weights / sizeof(mesh->weights[0]);
        gls.u_block.mesh.jointnum_ofs = (uintptr_t)mesh->jointnums;

        GL_ActiveTexture(TMU_SKEL_WEIGHTS);
        qglBindTexture(GL_TEXTURE_BUFFER, gl_static.skeleton_tex[0]);
        qglTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buffer);

        GL_ActiveTexture(TMU_SKEL_JOINTNUMS);
        qglBindTexture(GL_TEXTURE_BUFFER, gl_static.skeleton_tex[1]);
        qglTexBuffer(GL_TEXTURE_BUFFER, GL_R8UI, buffer);
    }

    uintptr_t base = (uintptr_t)mesh->vertices;
    qglVertexAttribPointer (VERT_ATTR_MESH_TC,   2, GL_FLOAT, GL_FALSE, 0, mesh->tcoords);
    qglVertexAttribPointer (VERT_ATTR_MESH_NORM, 3, GL_FLOAT, GL_FALSE, sizeof(mesh->vertices[0]), VBO_OFS(base));
    qglVertexAttribIPointer(VERT_ATTR_MESH_VERT, 2, GL_UNSIGNED_SHORT,  sizeof(mesh->vertices[0]), VBO_OFS(base + sizeof(vec3_t)));

    GL_ArrayBits(GLA_MESH_LERP);
}

typedef struct {
    const md5_model_t *model;
    const md5_mesh_t  *mesh;
    const md5_mesh_t  *draw_mesh;
    const md5_joint_t *skel;
    bool               use_cpu_tess;
    bool               part_tint;
} q2prox_md5_reflect_ctx_t;

static bool q2prox_rebind_md5_reflection_arrays(void *opaque)
{
    q2prox_md5_reflect_ctx_t *ctx = opaque;
    if (!ctx || !ctx->model || !ctx->mesh || !ctx->draw_mesh || !ctx->skel)
        return false;

    mesh_restore_model_buffers();
    if (!ctx->use_cpu_tess) {
        bind_skel_arrays(ctx->mesh);
        /* Bugs — WGL invisible MD5 puddle reflections.  The mask stamp
         * (draw_puddle_reflection_face_mask) left gls.currentva == VA_EFFECT; the GPU
         * skel path is a VA_NONE (offset) draw, exactly like the MD2 re-latch which
         * calls GL_BindArrays(VA_NONE).  Without resetting it,
         * draw_puddle_model_reflection sees currentva != 0, treats this as the
         * CPU-tess path and re-points CLIENT vertex/TC arrays over the skeletal VBO
         * attributes -> degenerate geometry -> 0 fragments -> invisible mirror.  This
         * only bites native win32wgl (GPU-lerp path => use_cpu_tess=false); ANGLE/EGL
         * takes the CPU-tess branch below and was always correct. */
        gls.currentva = VA_NONE;
        return true;
    }

    mesh_bind_cpu_tess_arrays((dotshading || ctx->part_tint) ? VA_MESH_SHADE : VA_MESH_FLAT);
    if (ctx->part_tint)
        tess_part_skel(ctx->model, ctx->mesh, ctx->skel);
    else if (glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL))
        tess_shell_skel(ctx->draw_mesh, ctx->skel);
    else if (dotshading)
        tess_shade_skel(ctx->draw_mesh, ctx->skel);
    else
        tess_plain_skel(ctx->draw_mesh, ctx->skel);
    mesh_bind_cpu_tess_indices(ctx->draw_mesh->indices,
                               ctx->draw_mesh->num_indices);
    return true;
}

static bool q2prox_rebind_md5_cel_shell(void *opaque, bool shell)
{
    q2prox_md5_reflect_ctx_t *ctx = opaque;
    if (!ctx || !ctx->model || !ctx->mesh || !ctx->draw_mesh || !ctx->skel)
        return false;
    if (!ctx->use_cpu_tess)
        return false;

    mesh_bind_cpu_tess_arrays(shell || !ctx->part_tint ? VA_MESH_FLAT : VA_MESH_SHADE);
    if (shell) {
        tess_shell_skel(ctx->draw_mesh, ctx->skel);
    } else if (ctx->part_tint) {
        tess_part_skel(ctx->model, ctx->mesh, ctx->skel);
    } else if (glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL)) {
        tess_shell_skel(ctx->draw_mesh, ctx->skel);
    } else if (dotshading) {
        tess_shade_skel(ctx->draw_mesh, ctx->skel);
    } else {
        tess_plain_skel(ctx->draw_mesh, ctx->skel);
    }
    return true;
}

static void draw_skeleton_mesh(const model_t *alias_model,
                               const md5_model_t *model,
                               const md5_mesh_t *mesh,
                               const md5_joint_t *skel)
{
    /* Q2PRO-X 2026-05-20 P2M-B: shape-active monsters take the CPU-skinned
     * tess path even when the GPU buffer path is otherwise available, so
     * `q2prox_shape_deform_local()` can deform the skinned position.
     * Non-shape entities keep the optimized GPU skel pipeline.  MD5
     * model/skeleton/animation/skins are preserved either way — Codex
     * binding rule "do not silently force MD5 monsters back to MD2". */
    bool part_tint = (glr.ent->flags & RF_VIS_PART_TINT) != 0;

    /* The GPU branch draws with raw mesh->* (VBO/EBO offsets, model buffers bound).
     * Every CPU-tess branch must instead skin AND draw from the retained CPU copies:
     * after MOD_UploadVertexBuffer's FIXUP_OFFSET, mesh->weights/jointnums/tcoords/
     * indices are GPU buffer OFFSETS, not pointers — feeding them to CPU skinning
     * (calc_skel_vert) or to a client-array draw dereferences an offset and crashes
     * on backends that ran the upload (win32wgl SSBO/buffer-texture). md5_cpu_mesh_view
     * yields a complete CPU view (cpu_* when present, else the still-valid mesh->*). */
    const md5_mesh_t *draw_mesh = mesh;
    md5_mesh_t cpu_mesh;

    if (buffer && !q2prox_shape_force_cpu_tess) {
        bind_skel_arrays(mesh);                 // GPU skinning — model VBO/EBO offsets
    } else {
        md5_cpu_mesh_view(mesh, &cpu_mesh);
        draw_mesh = &cpu_mesh;                   // draw from CPU indices/tcoords too
        /* CPU-tess client-array state (Codex #5): mesh_prepare_pass set VA_NONE +
         * GLS_MESH_MD2 for the GPU path when use_gpu_lerp is on (win32wgl). The CPU
         * branch must switch to the client mesh arrays + drop the GPU-skin bits, or
         * the draw fetches client vertices through GPU-array state -> driver crash.
         * Mirrors the MD2 CPU-tess setup. */
        mesh_bind_cpu_tess_arrays((dotshading || part_tint) ? VA_MESH_SHADE : VA_MESH_FLAT);
        meshbits = 0;
        if (part_tint)
            tess_part_skel(model, mesh, skel);  // re-views internally; idempotent
        else if (glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL))
            tess_shell_skel(&cpu_mesh, skel);
        else if (dotshading)
            tess_shade_skel(&cpu_mesh, skel);
        else
            tess_plain_skel(&cpu_mesh, skel);
    }

    q2prox_mesh_cpu_tess_draw = (draw_mesh != mesh);   // CPU view => CPU-index draw
    q2prox_md5_reflect_ctx_t reflect_ctx = {
        model, mesh, draw_mesh, skel, q2prox_mesh_cpu_tess_draw, part_tint
    };
    draw_alias_mesh(alias_model, NULL, NULL,
                    draw_mesh->indices, draw_mesh->num_indices,
                    draw_mesh->tcoords, draw_mesh->num_verts,
                    model->skins, model->num_skins,
                    q2prox_rebind_md5_reflection_arrays, &reflect_ctx,
                    q2prox_rebind_md5_cel_shell, &reflect_ctx);
}

static void draw_alias_skeleton(const model_t *alias_model, const md5_model_t *model)
{
    const md5_joint_t *skel = temp_skeleton;
    bool part_tint = (glr.ent->flags & RF_VIS_PART_TINT) != 0;

    if (newframenum == oldframenum)
        skel = &model->skeleton_frames[newframenum % model->num_frames * model->num_joints];
    else
        lerp_alias_skeleton(model);

    if (part_tint)
        setup_part_bounds_md5(model, skel);

    /* Shape deformation remains CPU-skinned.  Every ordinary WGL MD5 pass,
     * including RF_VIS_PART_TINT, uploads one identical skeleton and uses the
     * same GPU geometry as the opaque base model.  This depth parity prevents
     * the coplanar base/overlay flicker caused by mixed GPU/CPU skinning. */
    if (buffer && !q2prox_shape_force_cpu_tess) {
        glJoint_t joints[MD5_MAX_JOINTS];

        for (int i = 0; i < model->num_joints; i++) {
            const md5_joint_t *in = &skel[i];
            glJoint_t *out = &joints[i];
            VectorCopy(in->pos, out->pos);
            out->pos[3] = in->scale;
            VectorCopy(in->axis[0], out->axis[0]);
            VectorCopy(in->axis[1], out->axis[1]);
            VectorCopy(in->axis[2], out->axis[2]);
            uint8_t part = model->joint_parts[i];
            if (part > MD5_VIS_PART_LEGS)
                part = MD5_VIS_PART_TORSO;
            /* std140 mat3 padding was already present in glJoint_t.  The MD5
             * shader now exposes the rows as vec4 and consumes only this .w as
             * anatomical metadata; xyz rotation and block size are unchanged. */
            out->axis[0][3] = (float)part;
            out->axis[1][3] = 0.0f;
            out->axis[2][3] = 0.0f;
        }

        GL_BindBuffer(GL_UNIFORM_BUFFER, gl_static.skeleton_buffer);
        qglBufferData(GL_UNIFORM_BUFFER, sizeof(joints), NULL, GL_STREAM_DRAW);
        qglBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(joints[0]) * model->num_joints, joints);

        meshbits &= ~GLS_MESH_MD2;
        meshbits |=  GLS_MESH_MD5 | GLS_MESH_LERP;
    }

    for (int i = 0; i < model->num_meshes; i++)
        draw_skeleton_mesh(alias_model, model, &model->meshes[i], skel);
}

#endif  // USE_MD5

// extra ugly. this needs to be done on the client, but to avoid complexity of
// rendering gun model in its own refdef, and to preserve compatibility with
// existing RF_WEAPONMODEL flag, we do it here.
static float weapon_projection(float *horizontal,float *vertical)
{
    extern cvar_t   *info_hand;
    extern cvar_t   *cl_adjustfov;
    extern cvar_t   *cl_gunfov;
    extern cvar_t   *cl_gun;

    float fov_x = glr.fd.fov_x;
    float fov_y = glr.fd.fov_y;
    float reflect_x = 1.0f;

    if (cl_gunfov->value > 0) {
        fov_x = Cvar_ClampValue(cl_gunfov, 30, 160);
        if (cl_adjustfov->integer) {
            fov_y = V_CalcFov(fov_x, 4, 3);
            fov_x = V_CalcFov(fov_y, glr.fd.height, glr.fd.width);
        } else {
            fov_y = V_CalcFov(fov_x, glr.fd.width, glr.fd.height);
        }
    }

    if ((info_hand->integer == 1 && cl_gun->integer == 1) || cl_gun->integer == 3) {
        reflect_x = -1.0f;
    }
    *horizontal=fov_x;
    *vertical=fov_y;
    return reflect_x;
}

static void setup_weaponmodel(void)
{
    float fov_x,fov_y;
    float reflect_x=weapon_projection(&fov_x,&fov_y);
    if (reflect_x<0) qglFrontFace(GL_CCW);
    GL_Frustum(fov_x, fov_y, reflect_x);
}

/* (counter definitions moved to file-top so functions earlier in the
 * file can reference them — see r_vis_combined_drawn et al above.) */

/* Per-pass setup that depends on entity flags / pass mode.  Called
 * once per pass for RF_VIS_COMBINED, once total otherwise.  Reads
 * glr.ent->flags (so caller mutates flags between passes for
 * combined). */
static void mesh_prepare_pass(void (**tessfunc)(const maliasmesh_t *))
{
    if (!drawshadow)
        setup_color();

    /* shellscale depends on RF_VIS_SHELL / RF_SHELL_MASK; clear when
     * neither is set (tint pass). */
    if ((glr.ent->flags & RF_VIS_SHELL) || (glr.ent->flags & RF_SHELL_MASK)) {
        shellscale = (glr.ent->flags & RF_WEAPONMODEL) ? WEAPONSHELL_SCALE : POWERSUIT_SCALE;
        if (glr.ent->flags & RF_VIS_SHELL)
            shellscale *= max(glr.ent->vis_shell_scale, 0.005f);
    } else {
        shellscale = 0;
    }

    /* Mode 4: skip shell vertex expansion on overlay shell passes —
     * isolates GLS_MESH_SHELL / tess_*_shell vertex transform cost. */
    bool dbg_skip_shell_expansion =
        (glr.ent->flags & (RF_VIS_SHELL | RF_VIS_TINT))
        && r_vis_overlay_debug_mode
        && r_vis_overlay_debug_mode->integer == 4;

    bool part_tint = (glr.ent->flags & RF_VIS_PART_TINT) != 0;
    /* Q2PRO-X 2026-05-20 P2M-B: when the current entity is a shape-
     * active monster, force the CPU tess path for this draw so the
     * per-vertex shape helper runs. Non-shape entities, including stock MD2
     * celestial ships, keep the proven model-owned GPU position/UV stream. */
    if (gl_static.use_gpu_lerp && !q2prox_shape_force_cpu_tess) {
        q2prox_mesh_cpu_tess_draw = false;   // GPU lerp: model VBO/EBO offset draw
        q2prox_mesh_cpu_tess_va = VA_NONE;
        GL_BindArrays(VA_NONE);
        *tessfunc = bind_alias_arrays;

        meshbits = GLS_MESH_MD2;
        if (oldframenum != newframenum)
            meshbits |= GLS_MESH_LERP;
        if ((glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL))
         && !dbg_skip_shell_expansion)
            meshbits |= GLS_MESH_SHELL;
        else if (dotshading)
            meshbits |= GLS_MESH_SHADE;
        /* Player part-tint overlay permutation.  MD2/MD3 use the positional
         * classifier; WGL MD5 preserves this bit while replacing MD2 with MD5
         * and uses joint-weight anatomy in write_skel_shader. */
        if (glr.ent->flags & RF_VIS_PART_TINT)
            meshbits |= GLS_MESH_PART_TINT;

        VectorCopy(oldscale, gls.u_block.mesh.oldscale);
        VectorCopy(newscale, gls.u_block.mesh.newscale);
        VectorCopy(translate, gls.u_block.mesh.translate);
        VectorCopy(shadedir, gls.u_block.mesh.shadedir);
        Vector4Copy(color, gls.u_block.mesh.color);
        Vector4Copy(item_nscale, gls.u_block.mesh.item_nscale);
        gls.u_block.mesh.shellscale = shellscale;
        gls.u_block.mesh.backlerp = backlerp;
        gls.u_block.mesh.frontlerp = frontlerp;

        /* TZ 2026-06-01 — part-tint uniforms (shared trailing UBO section).
         * Use the actual local frame bounds, not vertex-storage assumptions:
         * MD2 stores byte-style positions, MD3 stores signed shorts.  The
         * shader normalizes the final local `pos` through this min/inv pair. */
        if (glr.ent->flags & RF_VIS_PART_TINT) {
            for (int pi = 0; pi < 5; pi++) {
                gls.u_block.part_color[pi][0] = glr.ent->vis_part_color[pi].u8[0] / 255.0f;
                gls.u_block.part_color[pi][1] = glr.ent->vis_part_color[pi].u8[1] / 255.0f;
                gls.u_block.part_color[pi][2] = glr.ent->vis_part_color[pi].u8[2] / 255.0f;
                gls.u_block.part_color[pi][3] = (glr.ent->vis_part_bits & (1u << (pi + 1))) ? 1.0f : 0.0f;
            }
            for (int k = 0; k < 3; k++) {
                gls.u_block.part_bounds_min[k] = part_bounds_min[k];
                gls.u_block.part_bounds_inv[k] = part_bounds_inv[k];
            }
            gls.u_block.part_bounds_min[3] = 0;
            gls.u_block.part_bounds_inv[3] = 0;
            gls.u_block.part_class[0]  = glr.ent->vis_part_legs_end;
            gls.u_block.part_class[1]  = glr.ent->vis_part_head_start;
            gls.u_block.part_class[2]  = glr.ent->vis_part_softness;
            gls.u_block.part_class[3]  = glr.ent->vis_part_arms_side;
            gls.u_block.part_class2[0] = glr.ent->vis_part_arms_z_min;
            gls.u_block.part_class2[1] = glr.ent->vis_part_arms_z_max;
            gls.u_block.part_class2[2] = glr.ent->vis_part_arms_softness;
            gls.u_block.part_class2[3] = (glr.ent->vis_part_bits & 1u) ? 1.0f : 0.0f;
            gls.u_block.part_misc[0]   = glr.ent->vis_part_alpha;
            gls.u_block.part_misc[1]   = (float)glr.ent->vis_part_mask_mode;
            gls.u_block.part_misc[2]   = (float)((glr.ent->vis_part_bits >> 6) & 3); /* debug viz mode */
            /* Part fill replaces diffuse and ignores u_color, so the
             * gl_modulate_group_* factor reaches it here, once. */
            gls.u_block.part_misc[3]   = model_group_factor(glr.ent);
        }
    } else {
        q2prox_mesh_cpu_tess_draw = true;    // CPU tess: client/dynamic index draw
        mesh_bind_cpu_tess_arrays((dotshading || part_tint) ? VA_MESH_SHADE : VA_MESH_FLAT);
        meshbits = 0;

        if (part_tint) {
            *tessfunc = newframenum == oldframenum ?
                tess_static_part : tess_lerped_part;
        } else if ((glr.ent->flags & (RF_SHELL_MASK | RF_VIS_SHELL))
         && !dbg_skip_shell_expansion) {
            *tessfunc = newframenum == oldframenum ?
                tess_static_shell : tess_lerped_shell;
        } else if (dotshading) {
            *tessfunc = newframenum == oldframenum ?
                tess_static_shade : tess_lerped_shade;
        } else {
            *tessfunc = newframenum == oldframenum ?
                tess_static_plain : tess_lerped_plain;
        }
    }
}

/* TZ 2026-06-01 (Codex Option A) — CPU-tess player part-tint classifier.
 * Runs on the win32egl/ANGLE CPU-tess route where the GPU GLS_MESH_PART_TINT
 * shader path is unavailable (use_gpu_lerp == false).  Classifies each vertex
 * by its normalized model-local position (byte vertex / 255 — lerp-INDEPENDENT
 * and stable across animation) into head/arms/torso/legs and writes the
 * resolved per-vertex RGBA into the VA_MESH_SHADE colour, which the shade
 * shader multiplies by the skin texel (or TEXNUM_WHITE for fullbright/debug).
 * Mirrors the GPU GLSL classifier so the two paths match. */
static inline float q2prox_part_smoothstep_(float a, float b, float x)
{
    if (a >= b)
        return x >= b ? 1.0f : 0.0f;
    float t = Q_clipf((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void q2prox_part_color_from_weights_(const float in_w[4], vec4_t out)
{
    const entity_t *e = glr.ent;
    int dbg = (e->vis_part_bits >> 6) & 3;
    if (dbg == 2) {
        out[0] = Q_clipf(in_w[0], 0.0f, 1.0f);
        out[1] = Q_clipf(in_w[1], 0.0f, 1.0f);
        out[2] = Q_clipf(in_w[3], 0.0f, 1.0f);
        out[3] = e->vis_part_alpha;
        return;
    }

    float w[4];
    w[0] = in_w[0] * ((e->vis_part_bits & (1u << 1)) ? 1.0f : 0.0f);
    w[1] = in_w[1] * ((e->vis_part_bits & (1u << 2)) ? 1.0f : 0.0f);
    w[2] = in_w[2] * ((e->vis_part_bits & (1u << 3)) ? 1.0f : 0.0f);
    w[3] = in_w[3] * ((e->vis_part_bits & (1u << 4)) ? 1.0f : 0.0f);

    float wsum = w[0] + w[1] + w[2] + w[3];
    out[0] = out[1] = out[2] = 1.0f;
    if (wsum > 0.001f) {
        out[0] = out[1] = out[2] = 0.0f;
        for (int i = 0; i < 4; i++) {
            out[0] += (e->vis_part_color[i].u8[0] / 255.0f) * w[i];
            out[1] += (e->vis_part_color[i].u8[1] / 255.0f) * w[i];
            out[2] += (e->vis_part_color[i].u8[2] / 255.0f) * w[i];
        }
        out[0] /= wsum;
        out[1] /= wsum;
        out[2] /= wsum;
    }
    /* CPU twin of the GPU u_part_misc.w multiply: the part fill is the
     * whole contribution of this copy (gl_modulate_group_*); the developer
     * colour views stay raw, as on the GPU. */
    if (!dbg)
        VectorScale(out, model_group_factor(e), out);
    out[3] = e->vis_part_alpha;
}

static void q2prox_part_classify_(const vec3_t np, vec4_t out)
{
    const entity_t *e = glr.ent;
    float pz = Q_clipf(np[2], 0.0f, 1.0f);
    int dbg = (e->vis_part_bits >> 6) & 3;
    if (dbg == 2) {          /* height visualization */
        out[0] = out[1] = out[2] = pz;
        out[3] = 1.0f;
        return;
    }

    float soft = max(e->vis_part_softness, 0.001f);
    float w_legs  = 1.0f - q2prox_part_smoothstep_(e->vis_part_legs_end - soft,  e->vis_part_legs_end + soft,  pz);
    float w_head  = q2prox_part_smoothstep_(e->vis_part_head_start - soft, e->vis_part_head_start + soft, pz);
    float w_torso = Q_clipf(1.0f - w_legs - w_head, 0.0f, 1.0f);
    float asoft = max(e->vis_part_arms_softness, 0.001f);
    float arm_band = q2prox_part_smoothstep_(e->vis_part_arms_z_min - asoft, e->vis_part_arms_z_min + asoft, pz)
                   * (1.0f - q2prox_part_smoothstep_(e->vis_part_arms_z_max - asoft, e->vis_part_arms_z_max + asoft, pz));
    float dx = np[0] - 0.5f, dy = np[1] - 0.5f;
    float lat = sqrtf(dx * dx + dy * dy) * 2.0f;
    float w_arms = arm_band * q2prox_part_smoothstep_(e->vis_part_arms_side - 0.12f, e->vis_part_arms_side + 0.12f, lat);
    w_torso = max(w_torso - w_arms, 0.0f);

    float w[4] = { w_head, w_arms, w_torso, w_legs };
    q2prox_part_color_from_weights_(w, out);
}

static q_forceinline void q2prox_part_normalize_local_(const vec3_t local, vec3_t np)
{
    np[0] = (local[0] - part_bounds_min[0]) * part_bounds_inv[0];
    np[1] = (local[1] - part_bounds_min[1]) * part_bounds_inv[1];
    np[2] = (local[2] - part_bounds_min[2]) * part_bounds_inv[2];
}

static void tess_static_part(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_vert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    while (count--) {
        vec3_t base;
        base[0] = src_vert->pos[0] * newscale[0] + translate[0];
        base[1] = src_vert->pos[1] * newscale[1] + translate[1];
        base[2] = src_vert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);
        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        vec3_t np;
        q2prox_part_normalize_local_(base, np);
        vec4_t pc;
        q2prox_part_classify_(np, pc);
        dst_vert[4] = pc[0];
        dst_vert[5] = pc[1];
        dst_vert[6] = pc[2];
        dst_vert[7] = pc[3];
        dst_vert += VERTEX_SIZE;
        src_vert++;
    }
}

static void tess_lerped_part(const maliasmesh_t *mesh)
{
    const maliasvert_t *src_oldvert = &mesh->verts[oldframenum * mesh->numverts];
    const maliasvert_t *src_newvert = &mesh->verts[newframenum * mesh->numverts];
    vec_t *dst_vert = tess.vertices;
    int count = mesh->numverts;
    while (count--) {
        vec3_t base;
        base[0] = src_oldvert->pos[0] * oldscale[0] + src_newvert->pos[0] * newscale[0] + translate[0];
        base[1] = src_oldvert->pos[1] * oldscale[1] + src_newvert->pos[1] * newscale[1] + translate[1];
        base[2] = src_oldvert->pos[2] * oldscale[2] + src_newvert->pos[2] * newscale[2] + translate[2];
        q2prox_shape_deform_local(base);
        dst_vert[0] = base[0];
        dst_vert[1] = base[1];
        dst_vert[2] = base[2];
        vec3_t np;
        q2prox_part_normalize_local_(base, np);
        vec4_t pc;
        q2prox_part_classify_(np, pc);
        dst_vert[4] = pc[0];
        dst_vert[5] = pc[1];
        dst_vert[6] = pc[2];
        dst_vert[7] = pc[3];
        dst_vert += VERTEX_SIZE;
        src_oldvert++;
        src_newvert++;
    }
}

/* Draw all meshes with the currently-prepared pass state.  Same body
 * for normal entities and for each pass of RF_VIS_COMBINED. */
static bool mesh_draw_uses_skeleton(const model_t *model)
{
#if USE_MD5
    return model->skeleton && gl_md5_use->integer &&
           (glr.ent->flags & RF_NO_LOD || gl_md5_distance->value <= 0 ||
            Distance(origin, glr.fd.vieworg) <= gl_md5_distance->value);
#else
    (void)model;
    return false;
#endif
}

static const image_t *vhc_material_skin(const entity_t *ent,
                                        image_t **skins, int num_skins)
{
    if (ent->skin)
        return IMG_ForHandle(ent->skin);
    if (!num_skins)
        return R_NOTEXTURE;
    if (ent->skinnum < 0 || ent->skinnum >= num_skins ||
        skins[ent->skinnum] == R_NOTEXTURE)
        return skins[0];
    return skins[ent->skinnum];
}

static bool vhc_model_materials_are_opaque(const model_t *model)
{
    const entity_t *ent = glr.ent;
#if USE_MD5
    if (mesh_draw_uses_skeleton(model)) {
        const image_t *skin = vhc_material_skin(ent, model->skeleton->skins,
                                                model->skeleton->num_skins);
        return skin && (skin->flags & IF_OPAQUE);
    }
#endif
    for (int i = 0; i < model->nummeshes; i++) {
        const maliasmesh_t *mesh = &model->meshes[i];
        const image_t *skin = vhc_material_skin(ent, mesh->skins, mesh->numskins);
        if (!skin || !(skin->flags & IF_OPAQUE))
            return false;
    }
    return model->nummeshes > 0;
}

static const vhc_operation_t *vhc_find_operation(const vhc_plan_t *plan,
                                                  vhc_operation_kind_t kind)
{
    for (unsigned i = 0; i < plan->operation_count; i++)
        if (plan->operations[i].kind == kind)
            return &plan->operations[i];
    return NULL;
}

static void mesh_draw_all(const model_t *model,
                          void (*tessfunc)(const maliasmesh_t *))
{
#if USE_MD5
    if (mesh_draw_uses_skeleton(model)) {
        draw_alias_skeleton(model, model->skeleton);
        return;
    }
#endif
    for (int i = 0; i < model->nummeshes; i++) {
        const maliasmesh_t *source_mesh = &model->meshes[i];
        const maliasmesh_t *mesh = source_mesh;
        maliasmesh_t cpu_mesh;

        /* GPU upload rewrites verts/tcoords/indices into buffer offsets. A
         * forced CPU-tess draw must present a coherent CPU view to both the
         * tessellator and the later reflection rebind; mixing one CPU pointer
         * with two GPU offsets produces either a flat sampled texel or a fault. */
        if (q2prox_mesh_cpu_tess_draw && source_mesh->cpu_verts) {
            cpu_mesh = *source_mesh;
            cpu_mesh.verts = source_mesh->cpu_verts;
            if (source_mesh->cpu_tcoords)
                cpu_mesh.tcoords = source_mesh->cpu_tcoords;
            if (source_mesh->cpu_indices)
                cpu_mesh.indices = source_mesh->cpu_indices;
            mesh = &cpu_mesh;
        }

        tessfunc(mesh);
        draw_alias_mesh(model, mesh, tessfunc,
                        mesh->indices, mesh->numindices,
                        mesh->tcoords, mesh->numverts,
                        mesh->skins, mesh->numskins,
                        NULL, NULL,
                        NULL, NULL);
    }
}

/* ===================================================================
 * TZ 2026-07-08 — AVFX CELESTIAL reflections (sky meteors + comets)
 * ===================================================================
 * Ships reflect as ENTITIES in the model-mirror replay above.  Meteors and comets
 * are NOT entities — they are GPU-instanced sky-dome billboard passes (meteor trains
 * / particles + comets) drawn at the end of GL_DrawWorld, clipped to the on-screen
 * SKY stencil bit.  To reflect them we pick the SAME receiver a ship would (largest
 * visible puddle / first visible water face), stamp it into bit 0x02, then re-run
 * those passes ONCE with glr.viewmatrix replaced by the plane-mirror view.  Every
 * active sky pass is pure sky-dome (billboard center = u_proj*u_view_rot*dir with no
 * view origin / world translation), so a mirrored view rotation reflects the apparent
 * sky direction correctly with NO change to instance data; the passes swap their
 * stencil test from the SKY bit to the receiver bit 0x02 while r_avfx_sky_reflect_active
 * is set (R_AvfxSkyPassStencil_ in main.c). */

/* Stamp the puddle receiver (largest visible horizontal puddle overlay) into bit 0x02
 * and return the plane-reflection matrix about it.  Mirrors the puddle side of
 * q2prox_setup_puddle_model_reflection but WITHOUT a model (sky objects have none). */
static bool q2prox_celestial_stamp_puddle_receiver(mat4_t out_reflect)
{
    /* Sky reflections are POSITION-INDEPENDENT (sky-dome billboards reflect the same
     * about ANY horizontal plane), so stamp EVERY visible horizontal puddle — not just
     * the largest — and the single mirror draw appears correctly in all of them.  The old
     * "largest puddle + its ~250u neighbours" reach (q2prox_find_ship_reflection_puddle +
     * collect_receivers) left every other puddle un-reflected; items still reflected there
     * per-model, so ONLY the sky objects went missing (PO 2026-07-08: sky in one puddle
     * of many). */
    const r_avfx_overlay_t *rep = NULL;   /* largest retained puddle -> stable shared sky/planet anchor */
    if (q2prox_collect_all_visible_puddles(&rep) <= 0 || !rep)
        return false;

    /* PO 2026-07-10 — meteors/comets are sky objects: mask each puddle stamp to its
     * sky-seeing sub-cells (generic zenith cone, no single instance direction) so a
     * large puddle straddling a solid ceiling doesn't reflect them under the covered
     * part.  Cleared direction => q2prox_puddle_cell_sees_sky_obj_ uses the omni cone. */
    m_puddle_reflect_puddle_sky_mode = true;
    VectorClear(m_puddle_reflect_water_sky_dir);

    /* Mirror plane + mask globals from the shared retained puddle's actual floor
     * (GL_QueryLightPoint gives the BSP plane).  Planet reflections use this as a stable
     * world anchor; meteors/comets still use the mirrored sky view clipped by the
     * receiver union. */
    vec3_t surf_normal;
    GL_QueryLightPoint(rep->origin);
    if (glr.lightpoint.surf) {
        VectorCopy(glr.lightpoint.plane.normal, surf_normal);
        if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
            VectorNegate(surf_normal, surf_normal);
        VectorCopy(glr.lightpoint.pos, m_puddle_reflect_mask_origin);
    } else {
        VectorCopy(rep->normal, surf_normal);
        VectorCopy(rep->origin, m_puddle_reflect_mask_origin);
    }
    VectorCopy(surf_normal, m_puddle_reflect_mask_normal);
    VectorCopy(rep->axis_u, m_puddle_reflect_mask_axis_u);
    VectorCopy(rep->axis_v, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius =
        q2prox_puddle_reflection_receiver_cluster_radius(rep);
    m_puddle_reflect_planet_body_mask =
        q2prox_reflect_anchor_celestial_body_mask(m_puddle_reflect_mask_origin,
                                                  m_puddle_reflect_mask_normal,
                                                  m_puddle_reflect_mask_axis_u,
                                                  m_puddle_reflect_mask_axis_v,
                                                  m_puddle_reflect_mask_radius);
    m_puddle_reflect_planet_anchor_open = m_puddle_reflect_planet_body_mask != 0;

    if (!draw_puddle_reflection_face_mask(false))
        return false;

    cplane_t p;
    memset(&p, 0, sizeof(p));
    VectorCopy(surf_normal, p.normal);
    p.dist = DotProduct(surf_normal, m_puddle_reflect_mask_origin);
    q2prox_plane_reflect_matrix(out_reflect, &p);
    return true;
}

/* Water twin — stamp the first SKY-SEEING water face's body into bit 0x02 and return
 * its reflection matrix.  Mirrors the ship path in q2prox_setup_water_model_reflection:
 * pick the first collected water face whose surface can SEE the open sky (through-ceiling
 * gated), and reject if none does. */
static bool q2prox_celestial_stamp_water_receiver(mat4_t out_reflect)
{
    if (q2prox_water_reflect_face_count <= 0)
        return false;
    /* Codex 2026-07-10 (#4) — meteors/comets are sky objects drawn as a whole-sky
     * billboard pass; filter the coplanar-face emit by per-face sky visibility
     * (generic zenith fan — no single instance direction) so covered coplanar pools
     * do not leak them through a ceiling. */
    m_puddle_reflect_water_sky_mode = true;
    VectorClear(m_puddle_reflect_water_sky_dir);
    /* PO 2026-07-10 — sky-object (meteor/comet/ship) water reflections must obey
     * the same through-ceiling occlusion as puddles: pick the first collected
     * water face that can SEE the open sky, reject if none. */
    int best = -1;
    for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
        const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
        vec3_t fc; float fr = 128.0f;
        if (!q2prox_water_reflect_face_center_radius(i, fc, &fr)) {
            const float wd = DotProduct(glr.fd.vieworg, e->normal) - e->dist;
            VectorMA(glr.fd.vieworg, -wd, e->normal, fc);
        }
        if (q2prox_puddle_reflect_sees_sky(fc, e->normal)) { best = i; break; }
    }
    if (best < 0)
        return false;
    int best_body_mask = 0;
    if (q2prox_celestial_receiver_planet_gate) {
        best = -1;
        float best_radius = 0.0f;
        for (int i = 0; i < q2prox_water_reflect_face_count; i++) {
            const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[i];
            vec3_t candidate_center, candidate_axis_u, candidate_axis_v;
            float candidate_radius = 128.0f;
            if (!q2prox_water_reflect_face_center_radius(i, candidate_center,
                                                         &candidate_radius)) {
                const float dd = DotProduct(glr.fd.vieworg, e->normal) - e->dist;
                VectorMA(glr.fd.vieworg, -dd, e->normal, candidate_center);
            }
            q2prox_puddle_reflection_axes_from_normal(e->normal,
                                                      candidate_axis_u,
                                                      candidate_axis_v);
            const int body_mask =
                q2prox_reflect_anchor_celestial_body_mask(candidate_center,
                                                          e->normal,
                                                          candidate_axis_u,
                                                          candidate_axis_v,
                                                          candidate_radius);
            if (!body_mask)
                continue;
            if (best < 0 || candidate_radius > best_radius) {
                best = i;
                best_radius = candidate_radius;
                best_body_mask = body_mask;
            }
        }
        if (best < 0)
            return false;
    }

    vec3_t surf_normal;
    VectorCopy(q2prox_water_reflect_faces[best].normal, surf_normal);
    const float plane_dist = q2prox_water_reflect_faces[best].dist;

    float water_radius = 128.0f;
    if (!q2prox_water_reflect_face_center_radius(best, m_puddle_reflect_mask_origin,
                                                 &water_radius)) {
        const float dd = DotProduct(glr.fd.vieworg, surf_normal) - plane_dist;
        VectorMA(glr.fd.vieworg, -dd, surf_normal, m_puddle_reflect_mask_origin);
    }
    VectorCopy(surf_normal, m_puddle_reflect_mask_normal);
    vec3_t au, av;
    q2prox_puddle_reflection_axes_from_normal(surf_normal, au, av);
    VectorCopy(au, m_puddle_reflect_mask_axis_u);
    VectorCopy(av, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius = Q_clipf(water_radius, 64.0f, 512.0f);
    m_puddle_reflect_planet_body_mask = q2prox_celestial_receiver_planet_gate
        ? best_body_mask
        : q2prox_reflect_anchor_celestial_body_mask(m_puddle_reflect_mask_origin,
                                                    m_puddle_reflect_mask_normal,
                                                    m_puddle_reflect_mask_axis_u,
                                                    m_puddle_reflect_mask_axis_v,
                                                    m_puddle_reflect_mask_radius);
    m_puddle_reflect_planet_anchor_open = m_puddle_reflect_planet_body_mask != 0;
    VectorCopy(surf_normal, m_puddle_reflect_water_normal);
    m_puddle_reflect_water_dist = plane_dist;
    m_puddle_reflect_contact_surf = q2prox_water_reflect_faces[best].face;

    if (!draw_water_reflection_face_mask(false))
        return false;

    cplane_t wp;
    memset(&wp, 0, sizeof(wp));
    VectorCopy(surf_normal, wp.normal);
    wp.dist = plane_dist;
    q2prox_plane_reflect_matrix(out_reflect, &wp);
    return true;
}

/* Bugs/89 follow-up — Earth/Moon are NOT sky billboards.  They are giant
 * world-direction disks, so the puddle/water planet reflection must be stamped
 * per receiver.  A single "representative" puddle either leaked the body into
 * unrelated wet patches or, after stricter BSP gating, rejected all visible
 * reflections. */
static bool q2prox_celestial_setup_puddle_planet_receiver(const r_avfx_overlay_t *ov)
{
    if (!ov)
        return false;

    q2prox_puddle_reflection_receivers_reset();
    q2prox_puddle_reflection_receiver_add(ov, 0.0f);

    vec3_t surf_normal;
    GL_QueryLightPoint(ov->origin);
    if (glr.lightpoint.surf) {
        VectorCopy(glr.lightpoint.plane.normal, surf_normal);
        if (glr.lightpoint.surf->drawflags & DSURF_PLANEBACK)
            VectorNegate(surf_normal, surf_normal);
        VectorCopy(glr.lightpoint.pos, m_puddle_reflect_mask_origin);
    } else {
        VectorCopy(ov->normal, surf_normal);
        VectorCopy(ov->origin, m_puddle_reflect_mask_origin);
    }

    VectorCopy(surf_normal, m_puddle_reflect_mask_normal);
    VectorCopy(ov->axis_u, m_puddle_reflect_mask_axis_u);
    VectorCopy(ov->axis_v, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius = Q_clipf(q2prox_puddle_overlay_radius(ov),
                                           16.0f, 512.0f);
    m_puddle_reflect_planet_body_mask =
        q2prox_reflect_anchor_celestial_body_mask(m_puddle_reflect_mask_origin,
                                                  m_puddle_reflect_mask_normal,
                                                  m_puddle_reflect_mask_axis_u,
                                                  m_puddle_reflect_mask_axis_v,
                                                  m_puddle_reflect_mask_radius);
    m_puddle_reflect_planet_anchor_open = m_puddle_reflect_planet_body_mask != 0;
    return m_puddle_reflect_planet_anchor_open;
}

static void q2prox_celestial_draw_puddle_planet_receivers(void)
{
    r_avfx_overlay_t receivers[Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS];
    const r_avfx_overlay_t *rep = NULL;
    const bool saved_gate = q2prox_celestial_receiver_planet_gate;
    vec3_t anchor_origin;
    VectorClear(anchor_origin);

    q2prox_celestial_receiver_planet_gate = false;
    int count = q2prox_collect_all_visible_puddles(&rep);
    q2prox_celestial_receiver_planet_gate = saved_gate;
    if (count <= 0) {
        q2prox_celestial_puddle_anchor_valid = false;
        return;
    }
    q2prox_celestial_select_puddle_anchor(rep, anchor_origin);
    if (count > Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS)
        count = Q2PROX_PUDDLE_REFLECT_MAX_RECEIVERS;
    memcpy(receivers, q2prox_puddle_reflect_receivers,
           (size_t)count * sizeof(receivers[0]));

    for (int i = 0; i < count; i++) {
        if (!q2prox_celestial_setup_puddle_planet_receiver(&receivers[i]))
            continue;
        if (!draw_puddle_reflection_face_mask(false))
            continue;

        R_DrawAvfxCelestialBodiesReflection(m_puddle_reflect_mask_origin,
                                            m_puddle_reflect_mask_normal,
                                            m_puddle_reflect_mask_axis_u,
                                            m_puddle_reflect_mask_axis_v,
                                            m_puddle_reflect_mask_radius,
                                            m_puddle_reflect_planet_body_mask,
                                            anchor_origin);
        r_avfx_sky_reflect_planet_receivers++;
        draw_puddle_reflection_face_mask(true);
    }
}

static bool q2prox_celestial_setup_water_planet_receiver(int index)
{
    if (index < 0 || index >= q2prox_water_reflect_face_count)
        return false;

    const q2prox_water_reflect_face_t *e = &q2prox_water_reflect_faces[index];
    vec3_t surf_normal;
    VectorCopy(e->normal, surf_normal);
    const float plane_dist = e->dist;

    float water_radius = 128.0f;
    if (!q2prox_water_reflect_face_center_radius(index, m_puddle_reflect_mask_origin,
                                                 &water_radius)) {
        const float dd = DotProduct(glr.fd.vieworg, surf_normal) - plane_dist;
        VectorMA(glr.fd.vieworg, -dd, surf_normal, m_puddle_reflect_mask_origin);
    }

    VectorCopy(surf_normal, m_puddle_reflect_mask_normal);
    vec3_t au, av;
    q2prox_puddle_reflection_axes_from_normal(surf_normal, au, av);
    VectorCopy(au, m_puddle_reflect_mask_axis_u);
    VectorCopy(av, m_puddle_reflect_mask_axis_v);
    m_puddle_reflect_mask_radius = Q_clipf(water_radius, 16.0f, 512.0f);
    m_puddle_reflect_planet_body_mask =
        q2prox_reflect_anchor_celestial_body_mask(m_puddle_reflect_mask_origin,
                                                  m_puddle_reflect_mask_normal,
                                                  m_puddle_reflect_mask_axis_u,
                                                  m_puddle_reflect_mask_axis_v,
                                                  m_puddle_reflect_mask_radius);
    m_puddle_reflect_planet_anchor_open = m_puddle_reflect_planet_body_mask != 0;
    VectorCopy(surf_normal, m_puddle_reflect_water_normal);
    m_puddle_reflect_water_dist = plane_dist;
    m_puddle_reflect_contact_surf = e->face;
    return m_puddle_reflect_planet_anchor_open;
}

static void q2prox_celestial_draw_water_planet_receivers(void)
{
    if (q2prox_water_reflect_face_count <= 0) {
        q2prox_celestial_water_anchor_valid = false;
        return;
    }

    q2prox_water_reflect_face_t saved_faces[Q2PROX_WATER_REFLECT_MAX_FACES];
    const int saved_count = q2prox_water_reflect_face_count;
    vec3_t anchor_origin;
    VectorClear(anchor_origin);
    memcpy(saved_faces, q2prox_water_reflect_faces,
           (size_t)saved_count * sizeof(saved_faces[0]));

    q2prox_water_reflect_faces[0] = saved_faces[0];
    q2prox_water_reflect_face_count = 1;
    vec3_t fallback_anchor;
    VectorClear(fallback_anchor);
    {
        float anchor_radius = 128.0f;
        if (!q2prox_water_reflect_face_center_radius(0, fallback_anchor,
                                                     &anchor_radius)) {
            const float dd = DotProduct(glr.fd.vieworg, saved_faces[0].normal)
                           - saved_faces[0].dist;
            VectorMA(glr.fd.vieworg, -dd, saved_faces[0].normal, fallback_anchor);
        }
    }
    q2prox_celestial_select_water_anchor(saved_faces, saved_count,
                                         fallback_anchor, anchor_origin);

    for (int i = 0; i < saved_count; i++) {
        q2prox_water_reflect_faces[0] = saved_faces[i];
        q2prox_water_reflect_face_count = 1;

        if (!q2prox_celestial_setup_water_planet_receiver(0))
            continue;
        if (!draw_water_reflection_face_mask(false))
            continue;

        R_DrawAvfxCelestialBodiesReflection(m_puddle_reflect_mask_origin,
                                            m_puddle_reflect_mask_normal,
                                            m_puddle_reflect_mask_axis_u,
                                            m_puddle_reflect_mask_axis_v,
                                            m_puddle_reflect_mask_radius,
                                            m_puddle_reflect_planet_body_mask,
                                            anchor_origin);
        r_avfx_sky_reflect_planet_receivers++;
        draw_water_reflection_face_mask(true);
    }

    memcpy(q2prox_water_reflect_faces, saved_faces,
           (size_t)saved_count * sizeof(saved_faces[0]));
    q2prox_water_reflect_face_count = saved_count;
}

void R_AvfxDrawCelestialReflections(bool water_mode, bool planets_only)
{
    extern bool CL_AVFX_CometsPassWanted(void);

    /* Fail-safe reset before every early return.  Only the active WATER replay
     * enables secondary-pass population limiting; on-screen sky and puddles are
     * never affected by the water quality selector. */
    r_avfx_sky_reflect_water_mode = 0;

    /* Earth/Moon are intentionally NOT drawn through this fullscreen/stencil sky
     * replay anymore.  They are disabled until a real occlusion-capable
     * reflection path exists; material reflected rays also leaked through BSP. */
    if (planets_only)
        return;

    if (!water_mode && !planets_only) {
        r_avfx_sky_reflect_draws = 0;        /* reset once per frame (the puddle call runs first) */
        r_avfx_sky_reflect_impact_draws = 0;
        r_avfx_sky_reflect_planet_draws = 0;
        r_avfx_sky_reflect_planet_receivers = 0;
    }

    if (!gl_config.stencilbits)
        return;
    /* Base gate: master + world/water + parent + ANY category (meteors/comets included
     * in the any-category test in CL_AVFX_*ModelReflectWanted). */
    if (water_mode ? !CL_AVFX_WaterModelReflectWanted() : !CL_AVFX_ModelReflectWanted())
        return;

    /* "meteors" category covers BOTH kinds: sky meteors (trains/particles, gated by
     * avfx_meteors_pass_alive) AND world-space impact bolides (avfx_meteor_impacts_pass_alive).
     * Each pass self-gates on its own aliveness, so want it if EITHER is live. */
    const bool want_meteors = !planets_only
        && q2prox_puddle_reflection_cvar_on(water_mode ? "cl_avfx_water_model_reflection_meteors"
                                                       : "cl_avfx_rain_puddle_model_reflection_meteors")
        && (glr.avfx_meteors_pass_alive || glr.avfx_meteor_impacts_pass_alive);
    const bool want_comets = !planets_only
        && q2prox_puddle_reflection_cvar_on(water_mode ? "cl_avfx_water_model_reflection_comets"
                                                        : "cl_avfx_rain_puddle_model_reflection_comets")
        && CL_AVFX_CometsPassWanted();
    const bool want_planets = false;
    const int consumption_reflect_mask = CL_AVFX_BlackHoleConsumptionReflectionMask();
    const int surface_reflect_bit = water_mode ? AVFX_PLANET_REFLECT_WATER
                                               : AVFX_PLANET_REFLECT_PUDDLES;
    const bool want_surface_lift = !planets_only
        && (consumption_reflect_mask & surface_reflect_bit)
        && R_AvfxBlackHoleSurfaceLift_WillMarkSky();
    if (!want_meteors && !want_comets && !want_planets && !want_surface_lift)
        return;

    /* Bugs/69 — the sky billboard passes below end with depth-WRITE ON and poison
     * gls.state_bits = ~0, which makes the cached GL_StateBits in the receiver
     * stamp/un-stamp SKIP disabling depth-write.  Force it OFF directly (bypass the
     * cache) so the stencil-only receiver can never write depth into the wet floor and
     * shard the later puddle/water overlay fans.  Restored by
     * q2prox_reflect_restore_gl_state.  (Same guard R_AvfxDrawPuddleModelReflections uses.) */
    qglDepthMask(GL_FALSE);

    /* Liquid-ripple: feed the sky passes the same distort amount + speed the model
     * reflections use (puddle = distort[0]/speed[0], water = distort[1]/speed[1]) so
     * meteors/comets/planets ripple in the puddle/water too.  The passes apply it only
     * while r_avfx_sky_reflect_active (0 on-screen). */
    r_avfx_sky_reflect_distort_amt   = water_mode ? gls.u_block.avfx_reflect_distort[1]
                                                  : gls.u_block.avfx_reflect_distort[0];
    r_avfx_sky_reflect_distort_speed = water_mode ? gls.u_block.avfx_reflect_distort2[1]
                                                  : gls.u_block.avfx_reflect_distort2[0];

    /* Reflection strength (PO 2026-07-10): dim reflected sky objects by the same
     * model-reflection strength slider that dims model/SSR reflections, so "сила
     * отражения" affects them too (they used to always draw full-bright).
     * Codex 2026-07-10 — water receivers must follow the WATER strength slider, not
     * the puddle one.  In water_mode we already passed CL_AVFX_WaterModelReflectWanted
     * (early return above), so CL_AVFX_GetWaterModelReflect returns the real value.
     * PO 2026-07-11 — additive meteor plasma remains visually hotter than ordinary
     * models/comets at the same value, so the meteor family gets a local 0.5 scale. */
    float sky_refl_params[4];
    if (water_mode)
        CL_AVFX_GetWaterModelReflect(sky_refl_params);
    else
        CL_AVFX_GetModelReflect(sky_refl_params);
    const float sky_refl_strength = Q_clipf(sky_refl_params[0], 0.0f, 1.0f);
    r_avfx_sky_reflect_strength = sky_refl_strength;

    r_avfx_sky_reflect_active = 1;
    r_avfx_sky_reflect_water_mode = water_mode ? 1 : 0;
    if (want_meteors || want_comets || want_surface_lift) {
        /* First pass: broad receiver mask for sky billboard objects.  Do not filter
         * it by Earth/Moon visibility; those bodies get their own mask below. */
        q2prox_celestial_receiver_planet_gate = false;
        mat4_t m_reflect;
        const bool stamped = water_mode ? q2prox_celestial_stamp_water_receiver(m_reflect)
                                        : q2prox_celestial_stamp_puddle_receiver(m_reflect);
        if (stamped) {
            /* Swap in the plane-mirror view only for the sky-dome /
             * impact-bolide passes.  Earth/Moon are drawn in the second pass by
             * their reflected-ray shader and planet-only receiver mask. */
            GLfloat saved_view[16];
            memcpy(saved_view, glr.viewmatrix, sizeof(saved_view));
            GL_MultMatrix(glr.viewmatrix, saved_view, m_reflect);

            vec3_t saved_vieworg;
            VectorCopy(glr.fd.vieworg, saved_vieworg);
            const float *R = m_reflect;   /* column-major: reflect(P)[r] = R[0*4+r]*Px + R[1*4+r]*Py + R[2*4+r]*Pz + R[3*4+r] */
            glr.fd.vieworg[0] = R[0]*saved_vieworg[0] + R[4]*saved_vieworg[1] + R[8]*saved_vieworg[2]  + R[12];
            glr.fd.vieworg[1] = R[1]*saved_vieworg[0] + R[5]*saved_vieworg[1] + R[9]*saved_vieworg[2]  + R[13];
            glr.fd.vieworg[2] = R[2]*saved_vieworg[0] + R[6]*saved_vieworg[1] + R[10]*saved_vieworg[2] + R[14];

            if (want_meteors) {
                r_avfx_sky_reflect_strength = sky_refl_strength * 0.5f;
                R_DrawAvfxMeteorTrainsPass();
                R_DrawAvfxMeteorParticlesPass();
                R_DrawAvfxMeteorImpactsPass();   /* 2nd meteor kind: world-space bolides (+ their tail) */
                r_avfx_sky_reflect_strength = sky_refl_strength;
            }
            if (want_comets)
                R_DrawAvfxCometsPass();
            if (want_surface_lift)
                R_DrawAvfxBlackHoleSurfaceLiftWetCapture(sky_refl_strength,
                    r_avfx_sky_reflect_distort_amt,
                    r_avfx_sky_reflect_distort_speed, water_mode);

            memcpy(glr.viewmatrix, saved_view, sizeof(saved_view));
            VectorCopy(saved_vieworg, glr.fd.vieworg);
            GL_LoadMatrix(glr.viewmatrix);
            qglDepthMask(GL_FALSE);
            if (water_mode)
                draw_water_reflection_face_mask(true);
            else
                draw_puddle_reflection_face_mask(true);
        }
    }
    if (want_planets) {
        if (water_mode)
            q2prox_celestial_draw_water_planet_receivers();
        else
            q2prox_celestial_draw_puddle_planet_receivers();
    }
    q2prox_celestial_receiver_planet_gate = false;
    r_avfx_sky_reflect_active = 0;
    r_avfx_sky_reflect_water_mode = 0;
    r_avfx_sky_reflect_strength = 1.0f;

    q2prox_reflect_restore_gl_state();
    GL_LoadMatrix(glr.viewmatrix);
}

void GL_DrawAliasModel(const model_t *model)
{
    /* glr.ent is `entity_t *` (gl.h:144), not const — we mutate flags
     * in-place between passes for RF_VIS_COMBINED then restore.  All
     * mutation/restore is local to this function call; no other code
     * sees the entity in a half-state. */
    entity_t *ent = glr.ent;
    glCullResult_t cull;
    void (*tessfunc)(const maliasmesh_t *);

    if (glr.fd.extended) {
        newframenum = ent->frame % model->numframes;
        oldframenum = ent->oldframe % model->numframes;
    } else {
        newframenum = ent->frame;
        if (newframenum >= model->numframes) {
            Com_DPrintf("%s: no such frame: %u\n", __func__, newframenum);
            newframenum = 0;
        }

        oldframenum = ent->oldframe;
        if (oldframenum >= model->numframes) {
            Com_DPrintf("%s: no such oldframe: %u\n", __func__, oldframenum);
            oldframenum = 0;
        }
    }

    backlerp = ent->backlerp;
    frontlerp = 1.0f - backlerp;

    // optimized case
    if (backlerp == 0)
        oldframenum = newframenum;

    VectorCopy(ent->origin, origin);
    aliasradius = (model->frames[newframenum].radius * frontlerp
                 + model->frames[oldframenum].radius * backlerp) * glr.entscale;
    R_ItemPose_NormalScale(ent, item_nscale);

    /* Q2PRO-X 2026-05-20 P2M-B: prepare shape deformation state once per
     * draw.  When shape is inactive this resolves to a single branch in
     * `q2prox_shape_deform_local()`; when active it also flips the GPU
     * lerp / GPU skel bypass flag so this entity falls through to the
     * CPU tess paths where the helper actually runs. */
    q2prox_shape_setup_for_draw(model, ent);
    if (alias_cel_only && !celshading_has_polygon_lines())
        q2prox_shape_force_cpu_tess = true;

    /* Q2PRO-X 2026-04-26 perf-debug: count overlay entities reaching
     * GL_DrawAliasModel + how many got CULL_OUT.  Includes the COMBINED
     * pre-mutation flag (the per-pass code below mutates flags but the
     * entity arrives here with the original RF_VIS_COMBINED). */
    bool is_overlay_ent = (ent->flags & (RF_VIS_SHELL | RF_VIS_TINT
                                       | RF_VIS_COMBINED)) != 0;
    if (is_overlay_ent)
        r_vis_overlay_seen++;

    // cull the shadow
    drawshadow = cull_shadow(model);

    /* Puddle model-reflection replay has its own BSP visibility + wet-contact
     * gates.  Do not let the ordinary camera-frustum alias cull decide whether
     * the reflection exists: the visible floor receiver can need the mirrored
     * model even when the source bbox is clipped by pitch/near-plane tests. */
    if (q2prox_puddle_reflect_late_replay) {
        cull = CULL_IN;
    } else {
        // cull the model
        if (newframenum == oldframenum)
            cull = cull_static_model(model);
        else
            cull = cull_lerped_model(model);
        if (cull == CULL_OUT) {
            if (is_overlay_ent)
                r_vis_overlay_culled++;
            if (!drawshadow)
                return;
            drawshadow = SHADOW_ONLY;   // still need to draw the shadow
        }
    }

    // setup parameters common for all meshes (shared across COMBINED passes)
    setup_celshading();
    if (alias_cel_only && (celscale < 0.01f || cull == CULL_OUT))
        return;
    setup_dotshading();
    setup_shadow();

    // setup scale and translate vectors
    setup_frame_scale(model);
    setup_part_bounds(model);

    buffer = model->buffers[0];
    index_buffer = model->buffers[1];
    GL_BindBuffer(GL_ARRAY_BUFFER, buffer);
    GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, index_buffer);

    GL_RotateForEntity();

    if (ent->flags & RF_WEAPONMODEL)
        setup_weaponmodel();

    if (ent->flags & RF_DEPTHHACK)
        GL_DepthRange(0, 0.25f);

    if (alias_cel_only) {
        mesh_prepare_pass(&tessfunc);
        mesh_draw_all(model, tessfunc);
        goto done;
    }

    /* Q2PRO-X 2026-04-26 perf: RF_VIS_COMBINED expands to shell+tint
     * after one shared cull/frame/buffer-bind setup.  Validate then
     * mutate ent->flags between passes.
     *
     * Q2PRO-X 2026-05-15 perf: RF_VIS_EMIT_COMBINED (additive emit
     * pair) folds onto the same entity as PASS 3 + PASS 4 when the
     * caller (vis_items.c::VI_AddHighlightEntity, brightness > 1,
     * style shell+tint, batch=0) sets it.  Order is the legacy
     * order: base shell -> base tint -> additive shell -> additive
     * tint.  Validated independently of the COMBINED check; on emit
     * validation failure we still draw the accepted base passes and
     * just skip the additive sub-passes, with a fail-loud counter. */
    if (ent->flags & RF_VIS_COMBINED) {
        bool valid = (ent->vis_shell_alpha > 0.0f
                   && ent->vis_tint_alpha > 0.0f
                   && (ent->flags & RF_TRANSLUCENT));
        bool wants_emit = (ent->flags & RF_VIS_EMIT_COMBINED) != 0;
        bool emit_valid = wants_emit
                       && ent->vis_emit_shell_alpha > 0.0f
                       && ent->vis_emit_tint_alpha > 0.0f;

        const bool fuse_cvar_on = r_vis_overlay_quality_fuse
                               && r_vis_overlay_quality_fuse->integer != 0;
        const bool physical_md5 = mesh_draw_uses_skeleton(model);
        const vhc_intent_t vhc_intent = {
            .style = VHC_STYLE_OUTLINE_FILL,
            .fill_alpha = ent->vis_tint_alpha,
            .outline_alpha = ent->vis_shell_alpha,
            .emit_fill_alpha = emit_valid ? ent->vis_emit_tint_alpha : 0.0f,
            .emit_outline_alpha = emit_valid ? ent->vis_emit_shell_alpha : 0.0f,
            .outline_scale = ent->vis_shell_scale,
            .physical_geometry = physical_md5 ? VHC_GEOMETRY_MD5 : VHC_GEOMETRY_MD2,
            .geometry_identity = (uint64_t)(uintptr_t)model,
            .pose_identity = ((uint64_t)newframenum << 32) | oldframenum,
            .batch_requested = false,
            .batch_supports_physical_geometry = true,
            .fusion_requested = wants_emit && emit_valid && fuse_cvar_on,
            .material_alpha_known_opaque = vhc_model_materials_are_opaque(model),
        };
        const vhc_plan_t vhc_plan = VHC_Resolve(&vhc_intent);
        const vhc_operation_t *outline_op =
            vhc_find_operation(&vhc_plan, VHC_OP_OUTLINE);
        const vhc_operation_t *fill_op =
            vhc_find_operation(&vhc_plan, VHC_OP_FILL);
        const vhc_operation_t *emit_outline_op =
            vhc_find_operation(&vhc_plan, VHC_OP_EMIT_OUTLINE);
        const vhc_operation_t *emit_fill_op =
            vhc_find_operation(&vhc_plan, VHC_OP_EMIT_FILL);

        valid = valid && vhc_plan.valid && outline_op && fill_op
             && vhc_plan.semantic_outline_count == 1
             && vhc_plan.semantic_fill_count == 1
             && outline_op->geometry_identity == fill_op->geometry_identity
             && outline_op->pose_identity == fill_op->pose_identity;

        if (!valid) {
            r_vis_combined_fallback++;
            if (wants_emit)
                r_vis_emit_combined_fallback++;
            /* Strip the COMBINED bits and fall through to the normal
             * single-pass below — keeps RF_VIS_TINT (if set) so the
             * depth-prefill skip still applies. */
            ent->flags &= ~(RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED);
        } else {
            r_vis_combined_drawn++;
            if (wants_emit && !emit_valid)
                r_vis_emit_combined_fallback++;

            uint64_t saved_flags = ent->flags;
            color_t  saved_rgba  = ent->rgba;
            float    saved_alpha = ent->alpha;

            /* Q2PRO-X 2026-05-15 P2A perf — try to collapse the 4-pass
             * RF_VIS_COMBINED + RF_VIS_EMIT_COMBINED path to 2 fused
             * passes via premultiplied-over blend.  Math is byte-exact
             * when:
             *   - r_vis_overlay_quality_fuse is enabled,
             *   - emit_combined is valid for this entity, and
             *   - alpha sums stay <= 1 (premultiplied source rgb stays
             *     in [0,1] so the fragment pipeline doesn't clamp).
             *
             * On any reject the fall-through is the existing 4-pass
             * path below — fail-soft, no visual change. */
            const bool do_fuse = wants_emit && emit_valid
                              && outline_op->fused_emit && fill_op->fused_emit;
            vhc_completion_t completion;
            VHC_CompletionBegin(&completion, 0, 0,
                                (uint64_t)(uintptr_t)ent,
                                vhc_plan.requested_mask);

            if (wants_emit && emit_valid) {
                if (!fuse_cvar_on)
                    r_vis_fused_skipped_cvar++;
                else if (!do_fuse)
                    r_vis_fused_skipped_alpha++;
            }

            if (do_fuse) {
                r_vis_fused_drawn++;

                /* PASS 1f — FUSED shell (base + additive).  rgba +
                 * SHELL_MASK + vis_shell_scale match the legacy base
                 * shell pass; setup_color multiplies rgb by
                 * (vis_shell_alpha + vis_emit_shell_alpha) and leaves
                 * alpha = vis_shell_alpha.  Blend func is GL_ONE,
                 * GL_ONE_MINUS_SRC_ALPHA via GLS_BLEND_PREMULT_OVER. */
                ent->flags = (saved_flags & ~(RF_TRANSLUCENT | RF_VIS_TINT
                                              | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED
                                              | RF_ENTITY_COLOR))
                           | RF_VIS_FUSED_OVER | RF_VIS_SHELL;
                ent->alpha = outline_op->source_alpha;
                mesh_prepare_pass(&tessfunc);
                mesh_draw_all(model, tessfunc);
                r_vis_fused_shell_passes++;
                VHC_CompletionRecord(&completion, VHC_OP_OUTLINE);

                /* PASS 2f — FUSED tint (base + additive).  rgba swaps
                 * to vis_tint_rgba; alpha = vis_tint_alpha.  setup_color
                 * multiplies rgb by (vis_tint_alpha + vis_emit_tint_alpha).
                 * Same SHELL_MASK strip as the legacy PASS 2 (v9.2 fix)
                 * so setup_color picks the RF_ENTITY_COLOR branch. */
                ent->flags = (saved_flags & ~(RF_TRANSLUCENT | RF_VIS_SHELL
                                              | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED
                                              | RF_SHELL_MASK))
                           | RF_VIS_FUSED_OVER | RF_ENTITY_COLOR | RF_VIS_TINT;
                ent->rgba  = ent->vis_tint_rgba;
                ent->alpha = fill_op->source_alpha;
                mesh_prepare_pass(&tessfunc);
                mesh_draw_all(model, tessfunc);
                r_vis_fused_tint_passes++;
                VHC_CompletionRecord(&completion, VHC_OP_FILL);

                /* Restore. */
                ent->flags = saved_flags;
                ent->rgba  = saved_rgba;
                ent->alpha = saved_alpha;

                if (!VHC_CompletionValid(&completion)) {
                    r_vis_plan_contract_failures++;
                    Com_DPrintf("VISHL: combined fused completion contract failed\n");
                }

                goto done;
            }

            /* PASS 1 — SHELL.  Use ent->rgba (shell colour from
             * caller) + vis_shell_alpha + vis_shell_scale. */
            ent->flags = (saved_flags & ~(RF_VIS_TINT | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED)) | RF_VIS_SHELL;
            ent->alpha = outline_op->source_alpha;
            mesh_prepare_pass(&tessfunc);
            mesh_draw_all(model, tessfunc);
            VHC_CompletionRecord(&completion, VHC_OP_OUTLINE);

            /* PASS 2 — TINT.  Switch rgba/alpha to tint values.
             *
             * Q2PRO-X 2026-04-27 v9.2 — strip RF_SHELL_MASK as well
             * as RF_VIS_SHELL/RF_VIS_COMBINED.  vis_items.c sets
             * SET_SHELL_BITS() on the COMBINED entity so the SHELL
             * pass picks the right shell-color hint, but those bits
             * leaked into the TINT pass and made setup_color() match
             * the RF_SHELL_MASK branch (which uses hardcoded
             * primary colors) BEFORE reaching the RF_ENTITY_COLOR
             * branch — so the tint pass rendered with the dominant
             * shell-color primary instead of vis_tint_rgba.  Per
             * ChatGPT's v9.1 review, fix locally here rather than
             * reordering setup_color globally. */
            ent->flags = (saved_flags & ~(RF_VIS_SHELL | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED | RF_SHELL_MASK)) | RF_ENTITY_COLOR | RF_VIS_TINT;
            ent->rgba  = ent->vis_tint_rgba;
            ent->alpha = fill_op->source_alpha;
            mesh_prepare_pass(&tessfunc);
            mesh_draw_all(model, tessfunc);
            VHC_CompletionRecord(&completion, VHC_OP_FILL);

            /* PASS 3 + PASS 4 — additive emit pair, RF_VIS_EMIT_COMBINED.
             *
             * Equivalent to vis_items.c's legacy two-entity additive
             * submission (`emit.flags = RF_VIS_ADDITIVE | RF_VIS_SHELL`
             * then `emit.flags = RF_VIS_ADDITIVE | RF_ENTITY_COLOR |
             * RF_VIS_TINT`), but reusing the cull / frame setup /
             * buffer bind / weaponmodel / depthhack state already
             * established for the base passes.  RF_TRANSLUCENT is
             * stripped — additive blend takes over.  SHELL_MASK is
             * preserved on PASS 3 (so setup_color picks the correct
             * shell primary just like the legacy path) and stripped on
             * PASS 4 (same v9.2 fix as PASS 2). */
            if (emit_valid) {
                r_vis_emit_combined_drawn++;

                /* PASS 3 — additive emit SHELL. */
                ent->flags = (saved_flags & ~(RF_TRANSLUCENT | RF_VIS_TINT
                                              | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED
                                              | RF_ENTITY_COLOR))
                           | RF_VIS_ADDITIVE | RF_VIS_SHELL;
                ent->rgba  = ent->vis_emit_rgba;
                ent->alpha = emit_outline_op
                           ? emit_outline_op->source_alpha
                           : ent->vis_emit_shell_alpha;
                mesh_prepare_pass(&tessfunc);
                mesh_draw_all(model, tessfunc);
                r_vis_emit_combined_shell_passes++;
                VHC_CompletionRecord(&completion, VHC_OP_EMIT_OUTLINE);

                /* PASS 4 — additive emit TINT. */
                ent->flags = (saved_flags & ~(RF_TRANSLUCENT | RF_VIS_SHELL
                                              | RF_VIS_COMBINED | RF_VIS_EMIT_COMBINED
                                              | RF_SHELL_MASK))
                           | RF_VIS_ADDITIVE | RF_ENTITY_COLOR | RF_VIS_TINT;
                ent->rgba  = ent->vis_emit_rgba;
                ent->alpha = emit_fill_op
                           ? emit_fill_op->source_alpha
                           : ent->vis_emit_tint_alpha;
                mesh_prepare_pass(&tessfunc);
                mesh_draw_all(model, tessfunc);
                r_vis_emit_combined_tint_passes++;
                VHC_CompletionRecord(&completion, VHC_OP_EMIT_FILL);
            }

            /* Restore. */
            ent->flags = saved_flags;
            ent->rgba  = saved_rgba;
            ent->alpha = saved_alpha;

            if (!VHC_CompletionValid(&completion)) {
                r_vis_plan_contract_failures++;
                Com_DPrintf("VISHL: combined completion contract failed\n");
            }

            goto done;
        }
    }

    /* AVFX celestial ships (TZ 2026-07-07): the skybox cupola writes depth at
     * radius gl_static.world.size (sky.c:MakeSkyVec), so an ordinary depth-
     * tested world entity out on the sky sphere fails depth on real SURF_SKY
     * pixels and is occluded — the exact problem impact meteors / mist billows
     * solved with a sky-stencil dual sub-pass.  Reuse it here on the MESH path
     * (no new shader): sub-pass A (SKY pixels, stencil==sky-bit) draws with depth
     * test + depth write OFF so the ship paints over the cupola and reads as a
     * celestial object; sub-pass B (WORLD pixels, stencil!=sky-bit) uses normal
     * depth so walls / ceilings occlude it (no RF_DEPTHHACK, no wallhack) and it
     * can fly real trajectories through the level. */
    if ((ent->flags & RF_AVFX_SKY_CROSS)
     && !q2prox_puddle_reflect_late_replay   /* TZ 2026-07-08 — in the puddle/water reflection replay a ship must draw as a stencil-clipped MIRROR (below), NOT its celestial sky dual sub-pass, which uses GL_ALWAYS depth and would paint the ship straight through the floor ("copy through the floor" bug). */
     && R_AvfxSkyStencil_DrawTargetAvailable() && glr.avfx_sky_stencil_alive) {
        qglEnable(GL_STENCIL_TEST);

        /* sub-pass A — SKY pixels.  We must paint over the skybox cupola (which
         * write depth at radius gl_static.world.size) AND write the ship's own depth
         * so it becomes a solid celestial occluder that depth-aware post (god-rays /
         * bloom / stars-overlay / volfog) respects — that is what stops the zoom/turn
         * "pop".  GLS_DEPTHTEST_DISABLE cannot do this: with the depth test disabled
         * GL writes NO depth (spec), so the ship stayed depth-less and post overwrote
         * it on view change.  Instead keep the depth test ENABLED with func GL_ALWAYS
         * (always passes → paints over the cupola) and depth WRITE on (base opaque
         * mesh state) → the ship silhouette writes depth.  The generic mesh draw path
         * does not touch the depth func, so the raw GL_ALWAYS persists across the draw;
         * restore GL_LEQUAL before sub-pass B.  Stamp AVFX_STENCIL_BIT_SHIP on covered
         * sky pixels: ref carries SKY|SHIP so GL_EQUAL still keys on the SKY bit while
         * REPLACE (write-masked to SHIP) sets only the ship bit — the SKY bit is
         * untouched, so the ship's overlapping triangles keep passing and the
         * silhouette fills solid. */
        qglStencilMask(AVFX_STENCIL_BIT_SHIP);
        qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_SKY | AVFX_STENCIL_BIT_SHIP,
                       AVFX_STENCIL_BIT_SKY);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        qglDepthFunc(GL_ALWAYS);              /* pass over the cupola; base state writes depth */
        /* Route this sub-pass to the scene+bloom MRT so the ship overwrites the
         * star BLOOM accumulated in COLOR1 under its silhouette (else star-bloom
         * halos bleed through the ship in the final GLS_BLOOM_OUTPUT composite).
         * GLS_BLOOM_GENERATE makes the shader emit o_bloom -> COLOR1; COLOR0 keeps
         * the ship visible / occluding direct stars. */
        /* A Mirror Surfaces capture owns FBO_MODEL_MIRROR.  The ordinary ship
         * bloom helper targets FBO_SCENE, so calling it from this nested alias
         * draw silently abandons the mirror target and corrupts both capture
         * contents and subsequent entity state.  The capture needs COLOR0 only;
         * the direct-view ship keeps its normal scene+bloom MRT path. */
        bool ship_bloom_mrt = gls.framebuffer != FBO_MODEL_MIRROR
                           && R_AvfxShipBeginBloomMRT();
        mesh_avfx_sky_cross_extra_state = ship_bloom_mrt ? GLS_BLOOM_GENERATE : 0;  /* depth TEST enabled (NOT disabled) */
        mesh_prepare_pass(&tessfunc);
        mesh_draw_all(model, tessfunc);
        if (ship_bloom_mrt)
            R_AvfxShipEndBloomMRT();          /* back to COLOR0 only for sub-pass B */
        qglDepthFunc(GL_LEQUAL);              /* restore baseline for sub-pass B + all later passes */

        /* sub-pass B — WORLD pixels: normal depth so walls/ceilings occlude. */
        qglStencilMask(0x00);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        qglStencilFunc(GL_NOTEQUAL, AVFX_STENCIL_BIT_SKY, AVFX_STENCIL_BIT_SKY);
        mesh_avfx_sky_cross_extra_state = 0;
        mesh_prepare_pass(&tessfunc);
        mesh_draw_all(model, tessfunc);

        qglStencilMask(0xFF);
        qglDisable(GL_STENCIL_TEST);
        goto done;
    }

    /* Normal single-pass path. */
    mesh_prepare_pass(&tessfunc);
    mesh_draw_all(model, tessfunc);

done:
    /* Q2PRO-X 1.6 Player Contact Effects — animated wound fragments for THIS
     * entity, drawn from inside the owning alias-mesh context so the marks
     * follow the pose the model was just drawn in.  A single fast rejection
     * for every model without a submitted wound; every GL state it touches is
     * restored inside the pass. */
    /* Wounds are no longer drawn here: every alias copy of an actor (highlight,
     * shell, linked model, reflection tint) reached this point and replayed
     * the same wounds with one draw per fragment.  R_DrawAvfxContactWoundsPass
     * draws them once per physical actor per view (Codex 2026-08-29 1.3/1.4). */

    if (ent->flags & RF_DEPTHHACK)
        GL_DepthRange(0, 1);

    if (ent->flags & RF_WEAPONMODEL) {
        GL_Frustum(glr.fd.fov_x, glr.fd.fov_y, 1.0f);
        qglFrontFace(GL_CW);
    }
}

/* Main-view contours resolve after the highlight layers. Other private model
 * views retain their local contour draw and do not enter this deferred list. */
void GL_DrawAliasModelDeferredCel(const model_t *model)
{
    alias_cel_deferred = true;
    GL_DrawAliasModel(model);
    alias_cel_deferred = false;
}

void GL_DrawAliasModelCel(const model_t *model)
{
    alias_cel_only = true;
    GL_DrawAliasModel(model);
    alias_cel_only = false;
}

/* ============================================================
 * AVFX Player Flashlight Dynamic GPU Shadows Phase 2b — caster
 * mesh dispatcher.  Per Codex Q-FLS2-P2-2 / P2-3 binding: lives
 * next to GL_DrawAliasModel so it can reuse the file-static helpers
 * (setup_frame_scale, lerp_alias_skeleton, calc_skel_vert) without
 * exposing them.
 *
 * Codex Q-FLS2-P2-3 explicit: do NOT call mesh_draw_all() /
 * draw_alias_mesh() — those paths set skin / tint / glow / cel /
 * shell / fog / gl_shadows / highlight state on every mesh.  The
 * caster uses a minimal qglDrawElements loop into a private dynamic
 * VBO holding world-space vec3 positions for the current frame.
 *
 * Codex Q-FLS2-P2-1: P2M shape deformation is intentionally NOT
 * applied to caster depth (the CPU q2prox_shape_deform_local vertex
 * deformer is omitted here for simplicity — caster uses standard
 * pose).  Visible model still shape-deforms via the production CPU
 * tess path; "shadow does not obviously use a different undeformed
 * model" satisfied at the silhouette level — baseline pose is
 * identical, only ±10% radial widening on torso/head/leg bands
 * and a small lean offset differ.
 *
 * CPU vertex generation rationale: PO smoke (condump 7 2026-05-24)
 * confirmed the GPU caster path emits GL_INVALID_OPERATION on common
 * ANGLE / win32egl backends where `gl_static.use_gpu_lerp == false`
 * and CLIENT_VA is reported but actually rejected by the ES context.
 * CPU lerp + dynamic VBO works on any backend and adds bounded cost
 * (~150 us / frame at the default 16-caster cap).
 * ============================================================ */

/* Per-frame scratch arrays for the CPU-side vertex generation.  Sized
 * to the worst plausible alias mesh — MD2 supports up to ~2048 verts
 * and stock Q2 monsters max out around ~1000.  Static-sized to avoid
 * malloc per-mesh. */
#define AVFX_CASTER_MAX_VERTS    8192
static vec3_t avfx_caster_world_positions[AVFX_CASTER_MAX_VERTS];

static void avfx_caster_transform_to_world(const float local[3], float out[3])
{
    /* Apply glr.entaxis (rotation+scale, set by GL_SetEntityAxis) +
     * glr.ent->origin (translation).  Mirrors GL_RotationMatrix's
     * effect on a model-local position. */
    out[0] = glr.entaxis[0][0] * local[0] + glr.entaxis[1][0] * local[1]
           + glr.entaxis[2][0] * local[2] + glr.ent->origin[0];
    out[1] = glr.entaxis[0][1] * local[0] + glr.entaxis[1][1] * local[1]
           + glr.entaxis[2][1] * local[2] + glr.ent->origin[1];
    out[2] = glr.entaxis[0][2] * local[0] + glr.entaxis[1][2] * local[1]
           + glr.entaxis[2][2] * local[2] + glr.ent->origin[2];
}

static int avfx_caster_emit_md2_mesh(const maliasmesh_t *mesh)
{
    if (mesh->numverts <= 0 || mesh->numverts > AVFX_CASTER_MAX_VERTS)
        return 0;

    const maliasvert_t *base_verts = mesh->cpu_verts ? mesh->cpu_verts : mesh->verts;
    if (!base_verts)
        return 0;

    const maliasvert_t *new_verts = base_verts + newframenum * mesh->numverts;
    const maliasvert_t *old_verts = base_verts + oldframenum * mesh->numverts;
    const bool lerp = (oldframenum != newframenum);

    for (int v = 0; v < mesh->numverts; v++) {
        float local[3];
        if (lerp) {
            local[0] = old_verts[v].pos[0] * oldscale[0]
                     + new_verts[v].pos[0] * newscale[0] + translate[0];
            local[1] = old_verts[v].pos[1] * oldscale[1]
                     + new_verts[v].pos[1] * newscale[1] + translate[1];
            local[2] = old_verts[v].pos[2] * oldscale[2]
                     + new_verts[v].pos[2] * newscale[2] + translate[2];
        } else {
            local[0] = new_verts[v].pos[0] * newscale[0] + translate[0];
            local[1] = new_verts[v].pos[1] * newscale[1] + translate[1];
            local[2] = new_verts[v].pos[2] * newscale[2] + translate[2];
        }
        q2prox_shape_deform_local(local);
        avfx_caster_transform_to_world(local, avfx_caster_world_positions[v]);
    }
    return mesh->numverts;
}

#if USE_MD5
static int avfx_caster_emit_md5_mesh(const md5_mesh_t *mesh,
                                     const md5_joint_t *skel)
{
    if (mesh->num_verts <= 0 || mesh->num_verts > AVFX_CASTER_MAX_VERTS)
        return 0;
    md5_mesh_t cpu_mesh = *mesh;
    cpu_mesh.vertices  = mesh->cpu_vertices  ? mesh->cpu_vertices  : mesh->vertices;
    cpu_mesh.weights   = mesh->cpu_weights   ? mesh->cpu_weights   : mesh->weights;
    cpu_mesh.jointnums = mesh->cpu_jointnums ? mesh->cpu_jointnums : mesh->jointnums;
    if (!cpu_mesh.vertices || !cpu_mesh.weights || !cpu_mesh.jointnums)
        return 0;
    for (int v = 0; v < mesh->num_verts; v++) {
        vec3_t local;
        /* calc_skel_vert is file-static at mesh.c:1382 — computes the
         * weighted-skin local position.  NULL out_normal because the
         * caster shader doesn't use normals. */
        calc_skel_vert(&cpu_mesh.vertices[v], &cpu_mesh, skel, local, NULL);
        q2prox_shape_deform_local(local);
        avfx_caster_transform_to_world(local, avfx_caster_world_positions[v]);
    }
    return mesh->num_verts;
}
#endif

/* Upload `num_verts` world positions to the shared dynamic VBO and
 * `num_indices` uint16 indices to the shared dynamic EBO.  Grows
 * capacity on demand via qglBufferData (orphans previous storage). */
static void avfx_caster_upload_and_draw(
    avfx_flashlight_shadow_caster_resources_t *res,
    int num_verts, const uint16_t *indices, int num_indices)
{
    const size_t vbo_bytes = (size_t)num_verts   * sizeof(vec3_t);
    const size_t ebo_bytes = (size_t)num_indices * sizeof(uint16_t);

    qglBindBuffer(GL_ARRAY_BUFFER,         res->vbo);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, res->ebo);

    if (vbo_bytes > res->vbo_capacity) {
        qglBufferData(GL_ARRAY_BUFFER, vbo_bytes, NULL, GL_STREAM_DRAW);
        res->vbo_capacity = vbo_bytes;
    }
    qglBufferSubData(GL_ARRAY_BUFFER, 0, vbo_bytes,
                     &avfx_caster_world_positions[0][0]);

    if (ebo_bytes > res->ebo_capacity) {
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, ebo_bytes, NULL, GL_STREAM_DRAW);
        res->ebo_capacity = ebo_bytes;
    }
    qglBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, ebo_bytes, indices);

    qglEnableVertexAttribArray(0);
    qglVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
                           sizeof(vec3_t), VBO_OFS(0));

    qglDrawElements(GL_TRIANGLES, num_indices, GL_UNSIGNED_SHORT, VBO_OFS(0));
}

typedef struct {
    vec3_t eye, direction, mins, maxs;
    float distance;
} menu_pick_ray_t;

// Use face interiors. Neither the empty corners of a model's bounding box
// nor the raised corners of a billboard are evidence of visibility.
static void item_surface_mesh(item_surface_t *s, const uint16_t *indices, int count)
{
    for (int i = 0; i + 2 < count; i += 3) {
        const float *a = avfx_caster_world_positions[indices[i]];
        const float *b = avfx_caster_world_positions[indices[i+1]];
        const float *c = avfx_caster_world_positions[indices[i+2]];
        vec3_t ab, ac, normal, view, center;
        VectorSubtract(b, a, ab);
        VectorSubtract(c, a, ac);
        CrossProduct(ab, ac, normal);
        VectorSubtract(glr.fd.vieworg, a, view);
        float area = fabsf(DotProduct(normal, view));
        if (!(area > 0.0001f)) continue;
        VectorAdd3(a, b, c, center);
        VectorScale(center, 1.0f / 3.0f, center);
        float side = DotProduct(center, s->side);
        const float score[] = { area, center[2], -center[2], side, -side };
        for (int k = 0; k < (int)q_countof(s->point); k++) {
            if (score[k] > s->score[k]) {
                s->score[k] = score[k];
                VectorCopy(center, s->point[k]);
            }
        }
    }
}

// The picker and flashlight read the same animated world-space triangle mesh.
static void pick_mesh(menu_pick_ray_t *ray,int nv,const uint16_t *indices,int count)
{
    for (int i=0;i<nv;i++)
        AddPointToBounds(avfx_caster_world_positions[i],ray->mins,ray->maxs);
    for (int i=0;i+2<count;i+=3) {
        const float *a=avfx_caster_world_positions[indices[i]];
        const float *b=avfx_caster_world_positions[indices[i+1]];
        const float *c=avfx_caster_world_positions[indices[i+2]];
        vec3_t ab,ac,perp,offset,cross;
        VectorSubtract(b,a,ab);
        VectorSubtract(c,a,ac);
        CrossProduct(ray->direction,ac,perp);
        float det=DotProduct(ab,perp);
        if (fabsf(det)<0.00001f) continue;
        VectorSubtract(ray->eye,a,offset);
        float u=DotProduct(offset,perp)/det;
        if (u<0 || u>1) continue;
        CrossProduct(offset,ab,cross);
        float v=DotProduct(ray->direction,cross)/det;
        if (v<0 || u+v>1) continue;
        float distance=DotProduct(ac,cross)/det;
        if (distance>0 && distance<ray->distance) ray->distance=distance;
    }
}

#include "crosshair_target_mesh.inc"

static int visit_world_meshes(entity_t *ent,const model_t *model,
                              avfx_flashlight_shadow_caster_resources_t *res,menu_pick_ray_t *ray, crosshair_raster_t *raster, bool enemy,
                              item_surface_t *surface)
{
    if (model->type != MOD_ALIAS || model->numframes<=0 || !model->frames) return 0;

    /* Mirror GL_DrawAliasModel's per-entity setup (subset that's safe
     * for the caster: frame indices, lerp, origin, scale/translate). */
    entity_t *saved_ent = glr.ent;
    glr.ent = ent;
    GL_SetEntityAxis();
    q2prox_shape_setup_for_draw(model, ent);

    if (glr.fd.extended) {
        newframenum = ent->frame % model->numframes;
        oldframenum = ent->oldframe % model->numframes;
    } else {
        newframenum = ent->frame;
        if (newframenum >= model->numframes) newframenum = 0;
        oldframenum = ent->oldframe;
        if (oldframenum >= model->numframes) oldframenum = 0;
    }

    backlerp  = ent->backlerp;
    frontlerp = 1.0f - backlerp;
    if (backlerp == 0)
        oldframenum = newframenum;

    VectorCopy(ent->origin, origin);

    setup_frame_scale(model);

    /* Decide MD5 vs MD2 caster path.  Mirrors mesh_draw_all's MD5 gate
     * at mesh.c:1716 so a model that takes the MD5 visible path also
     * casts via MD5 silhouette.  No GPU-cap check needed — we do
     * everything CPU-side. */
    bool use_md5 = false;
#if USE_MD5
    if (model->skeleton && gl_md5_use && gl_md5_use->integer &&
        (ent->flags & RF_NO_LOD || !gl_md5_distance || gl_md5_distance->value <= 0 ||
         Distance(origin, glr.fd.vieworg) <= gl_md5_distance->value)) {
        use_md5 = true;
    }
#endif

    int meshes = 0;

#if USE_MD5
    if (use_md5) {
        const md5_model_t *smodel = model->skeleton;
        const md5_joint_t *skel   = temp_skeleton;
        if (newframenum == oldframenum)
            skel = &smodel->skeleton_frames[newframenum % smodel->num_frames * smodel->num_joints];
        else
            lerp_alias_skeleton(smodel);

        for (int i = 0; i < smodel->num_meshes; i++) {
            const md5_mesh_t *mesh = &smodel->meshes[i];
            int nv = avfx_caster_emit_md5_mesh(mesh, skel);
            if (nv <= 0) continue;
            const uint16_t *indices = mesh->cpu_indices ? mesh->cpu_indices : mesh->indices;
            if (!indices) continue;
            if (raster) raster_crosshair_mesh(raster, nv, indices, mesh->num_indices, enemy);
            else if (surface) item_surface_mesh(surface, indices, mesh->num_indices);
            else if (ray) pick_mesh(ray,nv,indices,mesh->num_indices);
            else avfx_caster_upload_and_draw(res, nv, indices, mesh->num_indices);
            meshes++;
        }
    } else
#endif
    {
        for (int i = 0; i < model->nummeshes; i++) {
            const maliasmesh_t *mesh = &model->meshes[i];
            int nv = avfx_caster_emit_md2_mesh(mesh);
            if (nv <= 0) continue;
            const uint16_t *indices = mesh->cpu_indices ? mesh->cpu_indices : mesh->indices;
            if (!indices) continue;
            if (raster) raster_crosshair_mesh(raster, nv, indices, mesh->numindices, enemy);
            else if (surface) item_surface_mesh(surface, indices, mesh->numindices);
            else if (ray) pick_mesh(ray,nv,indices,mesh->numindices);
            else avfx_caster_upload_and_draw(res, nv, indices, mesh->numindices);
            meshes++;
        }
    }

    glr.ent = saved_ent;
    return meshes;
}

bool R_ItemBaseSurface(entity_t *base, item_surface_t *out)
{
    if (base->model <= 0 || ((base->flags & RF_TRANSLUCENT) && base->alpha <= 0))
        return false;
    const model_t *model = MOD_ForHandle(base->model);
    if (!model || model->type != MOD_ALIAS)
        return false;

    VectorSet(out->side, glr.fd.vieworg[1] - base->origin[1],
              base->origin[0] - glr.fd.vieworg[0], 0);
    for (int k = 0; k < (int)q_countof(out->score); k++)
        out->score[k] = -FLT_MAX;
    visit_world_meshes(base, model, NULL, NULL, NULL, false, out);
    return out->score[0] > 0;
}

bool R_AvfxFlashlightShadowDrawCaster(entity_t *ent,const model_t *model,const float *flashlight_vp_mat,
        avfx_flashlight_shadow_caster_resources_t *res,int *out_meshes)
{
    (void)flashlight_vp_mat;
    int meshes=0;
    if (ent && model && res && res->program && res->vbo && res->ebo)
        meshes=visit_world_meshes(ent,model,res,NULL,NULL,false,NULL);
    if (out_meshes) *out_meshes=meshes;
    return meshes > 0;
}

static bool pick_alias_surface(entity_t *ent,const vec3_t eye,const vec3_t direction,
                               float *distance,vec3_t mins,vec3_t maxs)
{
    if (ent->model<=0 || (ent->model & BIT(31)) ||
        ((ent->flags & RF_TRANSLUCENT) && ent->alpha<=0)) return false;
    const model_t *model=MOD_ForHandle(ent->model);
    if (!model || model->type!=MOD_ALIAS || !model->numframes) return false;
    // A generous sphere includes interpolated poses, item squash and monster variants.
    float radius=max(model->frames[ent->frame%model->numframes].radius,
                     model->frames[ent->oldframe%model->numframes].radius);
    radius=2*radius*(ent->scale?fabsf(ent->scale):1)+Distance(ent->origin,ent->oldorigin)*ent->backlerp+8;
    vec3_t delta,normal;
    VectorSubtract(ent->origin,eye,delta);
    float depth=DotProduct(delta,direction);
    if (depth+radius<0 || depth-radius>*distance) return false;
    VectorMA(delta,-depth,direction,normal);
    if (DotProduct(normal,normal)>radius*radius) return false;
    menu_pick_ray_t ray={.distance=*distance};
    VectorCopy(eye,ray.eye);
    VectorCopy(direction,ray.direction);
    ClearBounds(ray.mins,ray.maxs);
    visit_world_meshes(ent,model,NULL,&ray,NULL,false,NULL);
    if (ray.distance>=*distance) return false;
    *distance=ray.distance;
    VectorCopy(ray.mins,mins);
    VectorCopy(ray.maxs,maxs);
    return true;
}

static bool model_near_reticle(const entity_t *ent,const model_t *m,const crosshair_raster_t *r)
{
    float radius = 2 * max(m->frames[ent->frame % m->numframes].radius, m->frames[ent->oldframe % m->numframes].radius);
    radius = radius * (ent->scale ? fabsf(ent->scale) : 1) + Distance(ent->origin, ent->oldorigin) * ent->backlerp + 8;
    vec3_t d;
    VectorSubtract(ent->origin, r->eye, d);
    float z = DotProduct(d, r->axis[0]);
    if (z + radius <= .01f) return false;
    for (int i=0; i<2; i++) {
        float origin = i ? r->cy : r->cx, focal = i ? r->fy : r->fx;
        float start = i ? r->mask.top : r->mask.left, size = i ? r->mask.h : r->mask.w;
        float lo = (start-origin)/focal, hi = (start+size-origin)/focal;
        float side = DotProduct(d, r->axis[i+1]) * (i ? -1 : 1);
        if (side-z*lo < -radius*sqrtf(1+lo*lo) || z*hi-side < -radius*sqrtf(1+hi*hi)) return false;
    }
    return true;
}

bool R_CrosshairModelMightCover(const entity_t *ent,const crosshair_raster_t *r)
{
    if (!ent->model || (ent->model & BIT(31))) return false;
    const model_t *m=MOD_ForHandle(ent->model);
    return m && m->type==MOD_ALIAS && m->numframes && model_near_reticle(ent,m,r);
}

void R_RasterCrosshairModel(entity_t *ent, crosshair_raster_t *r, bool enemy)
{
    if (!ent->model || (ent->model & BIT(31)) || (ent->flags & (RF_VIEWERMODEL | RF_BEAM | RF_FLARE)) ||
        ((ent->flags & RF_TRANSLUCENT) && ent->alpha <= 0)) return;
    const model_t *m = MOD_ForHandle(ent->model);
    if (!m || m->type != MOD_ALIAS || !m->numframes) return;
    if (ent->flags & RF_WEAPONMODEL) {
        crosshair_raster_t gun=*r;
        float fov_x,fov_y;
        float mirror=weapon_projection(&fov_x,&fov_y);
        gun.fx=mirror*glr.fd.width/(2*tanf(DEG2RAD(fov_x)*.5f));
        gun.fy=glr.fd.height/(2*tanf(DEG2RAD(fov_y)*.5f));
        visit_world_meshes(ent,m,NULL,NULL,&gun,false,NULL);
        return;
    }
    if (!model_near_reticle(ent,m,r)) return;
    visit_world_meshes(ent,m,NULL,NULL,r,enemy,NULL);
}

bool R_PickMenuModel(entity_t *ent,const vec3_t eye,const vec3_t direction,
                     float *distance,vec3_t mins,vec3_t maxs)
{
    if (!ent->menu_model_number || (ent->flags & (RF_VIEWERMODEL|RF_WEAPONMODEL|RF_BEAM|RF_FLARE)))
        return false;
    if (ent->item_symbol && ent->item_symbol_alpha <= 0) return false;
    if (ent->item_symbol && ent->item_symbol_visible) {
        vec3_t center,axis[3],delta;
        float hw,hh;
        if (!R_ItemSymbolRect(ent,center,&hw,&hh)) return false;
        AnglesToAxis(glr.fd.viewangles,axis);
        VectorSubtract(center,eye,delta);
        float denom=DotProduct(direction,axis[0]);
        if (denom<=.001f) return false;
        float t=DotProduct(delta,axis[0])/denom;
        if (t<=0 || t>=*distance) return false;
        VectorMA(delta,-t,direction,delta);
        if (fabsf(DotProduct(delta,axis[1]))>hw || fabsf(DotProduct(delta,axis[2]))>hh) return false;
        *distance=t;
        for (int j=0;j<3;j++) {
            float reach=fabsf(axis[1][j])*hw+fabsf(axis[2][j])*hh;
            mins[j]=center[j]-reach;
            maxs[j]=center[j]+reach;
        }
        return true;
    }
    return pick_alias_surface(ent,eye,direction,distance,mins,maxs);
}

bool R_MenuViewWeaponHit(const refdef_t *fd,float x,float y,vec3_t axis[3])
{
    float fov_x,fov_y;
    float reflect=weapon_projection(&fov_x,&fov_y);
    vec3_t dir,mins,maxs;
    VectorMA(axis[0],reflect*x*tanf(fov_x*(float)M_PI/360),axis[1],dir);
    VectorMA(dir,y*tanf(fov_y*(float)M_PI/360),axis[2],dir);
    VectorNormalize(dir);
    for (int i=0;i<fd->num_entities;i++) {
        entity_t *e=&fd->entities[i];
        float distance=8192;
        if ((e->flags & RF_WEAPONMODEL) && e->model_group==MODEL_GROUP_VIEWWEAPON &&
            pick_alias_surface(e,fd->vieworg,dir,&distance,mins,maxs)) return true;
    }
    return false;
}

/* r_model_group_fixture: the REAL setup_color / draw-scale / part-colour code
 * of this file on synthetic entities at the current view point of a loaded
 * map, for the gl_modulate_group_* contract.  Every cvar it touches is put
 * back.  Prints `MGFX ok:`/`FAIL:` per check and `MGFX RESULT: N asserted,
 * M failed`. */
static int mgfx_asserted, mgfx_failed;

static void mgfx_check(bool ok, const char *name)
{
    mgfx_asserted++;
    if (!ok)
        mgfx_failed++;
    Com_Printf("MGFX %s: %s\n", ok ? "ok" : "FAIL", name);
}

static void mgfx_color(entity_t *ent, vec4_t out)
{
    glr.ent = ent;
    VectorCopy(ent->origin, origin);
    setup_color();
    Vector4Copy(color, out);
}

static bool mgfx_scaled(const vec4_t base, const vec4_t got, float f)
{
    for (int i = 0; i < 3; i++)
        if (fabsf(got[i] - base[i] * f) > 1e-5f * max(1.0f, base[i] * f))
            return false;
    return got[3] == base[3];
}

/* As the player sets it (console/menu origin: the change callback runs). */
static void mgfx_set(const char *name, const char *value)
{
    Cvar_UserSet(name, value);
}

extern cvar_t *gl_modulate_group[MODEL_GROUP_COUNT];

static const char *mgfx_cvar(int group)
{
    return gl_modulate_group[group]->name;
}

void GL_ModelGroupFixture_f(void)
{
    static const struct { uint64_t flags; const char *name; } kinds[] = {
        { 0,                                        "lit" },
        { RF_MINLIGHT | RF_GLOW,                    "minlight+glow" },
        { RF_FULLBRIGHT,                            "fullbright" },
        { RF_SHELL_RED | RF_TRANSLUCENT,            "powerup shell" },
        { RF_VIS_SHELL | RF_TRANSLUCENT,            "highlight shell" },
        { RF_ENTITY_COLOR | RF_VIS_TINT | RF_TRANSLUCENT, "highlight tint" },
        { RF_VIS_SHELL | RF_VIS_FUSED_OVER,         "fused highlight" },
        { RF_VIS_ADDITIVE | RF_ENTITY_COLOR | RF_VIS_TINT, "additive emit" },
    };
    static const char *const factors[] = { "0", "0.5", "1", "2" };
    char saved[MODEL_GROUP_COUNT][MAX_QPATH], saved_mod[MAX_QPATH], saved_dbl[MAX_QPATH];
    entity_t *saved_ent = glr.ent, ent;
    vec4_t saved_color, base, got, master1, master2;
    vec3_t saved_origin;
    char name[256];
    float glow, gain;

    mgfx_asserted = mgfx_failed = 0;
    if (!gl_static.world.cache || !gl_modulate_group[1]) {
        Com_Printf("MGFX RESULT: 0 asserted, 1 failed (needs a loaded map)\n");
        return;
    }
    Vector4Copy(color, saved_color);
    VectorCopy(origin, saved_origin);
    for (int g = 1; g < MODEL_GROUP_COUNT; g++)
        Q_strlcpy(saved[g], Cvar_VariableString(mgfx_cvar(g)), MAX_QPATH);
    Q_strlcpy(saved_mod, Cvar_VariableString("gl_modulate"), sizeof(saved_mod));
    Q_strlcpy(saved_dbl, Cvar_VariableString("gl_doublelight_entities"), sizeof(saved_dbl));

    memset(&ent, 0, sizeof(ent));
    VectorCopy(glr.fd.vieworg, ent.origin);
    ent.origin[2] -= 16.0f;
    ent.alpha = 0.3f;
    ent.rgba.u32 = MakeColor(200, 120, 40, 255);
    ent.vis_emit_shell_alpha = 0.2f;
    ent.vis_bloom_gain = 1.5f;

    for (int dbl = 0; dbl < 2; dbl++) {
        mgfx_set("gl_doublelight_entities", dbl ? "1" : "0");
        for (int mod = 1; mod <= 2; mod++) {
            mgfx_set("gl_modulate", mod == 1 ? "1" : "2");
            for (int k = 0; k < (int)q_countof(kinds); k++) {
                ent.flags = kinds[k].flags;
                ent.model_group = MODEL_GROUP_NONE;
                for (int g = 1; g < MODEL_GROUP_COUNT; g++)
                    mgfx_set(mgfx_cvar(g), "0");
                mgfx_color(&ent, base);
                for (int g = 1; g < MODEL_GROUP_COUNT; g++)
                    mgfx_set(mgfx_cvar(g), "1");
                mgfx_color(&ent, got);
                Q_snprintf(name, sizeof(name), "%s, doublelight %d, gl_modulate %d: unclassified ignores every factor",
                           kinds[k].name, dbl, mod);
                mgfx_check(!memcmp(base, got, sizeof(base)), name);
                for (int f = 0; f < (int)q_countof(factors); f++) {
                    mgfx_set("gl_modulate_group_player_corpses", factors[f]);
                    ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
                    mgfx_color(&ent, got);
                    Q_snprintf(name, sizeof(name), "%s, doublelight %d, gl_modulate %d: corpses at %s = colour x %s, alpha kept%s",
                               kinds[k].name, dbl, mod, factors[f], factors[f],
                               f == 2 ? ", identical bytes" : "");
                    mgfx_check(f == 2 ? !memcmp(base, got, sizeof(base))
                                      : mgfx_scaled(base, got, Q_atof(factors[f])), name);
                }
                mgfx_set("gl_modulate_group_player_corpses", "1");
            }
        }
    }

    /* Changing the master afterwards changes the group with it. */
    mgfx_set("gl_doublelight_entities", "1");
    ent.flags = 0;
    ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
    mgfx_set("gl_modulate_group_player_corpses", "0.5");
    mgfx_set("gl_modulate", "1");
    ent.model_group = MODEL_GROUP_NONE;
    mgfx_color(&ent, base);
    ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
    mgfx_color(&ent, master1);
    mgfx_set("gl_modulate", "2");
    ent.model_group = MODEL_GROUP_NONE;
    mgfx_color(&ent, got);
    ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
    mgfx_color(&ent, master2);
    mgfx_check(mgfx_scaled(base, master1, 0.5f) && mgfx_scaled(got, master2, 0.5f),
               "master modulation 1 -> 2: corpses stay half of whatever the master chain gives");

    /* Mixed groups in one frame: each its own factor, nothing carried over. */
    mgfx_set("gl_modulate_group_players", "2");
    mgfx_set("gl_modulate_group_player_corpses", "0.5");
    mgfx_set("gl_modulate_group_ammo", "0");
    {
        static const model_group_t seq[] = {
            MODEL_GROUP_PLAYERS, MODEL_GROUP_PLAYER_CORPSES, MODEL_GROUP_NONE, MODEL_GROUP_AMMO,
            MODEL_GROUP_PLAYERS, MODEL_GROUP_NONE
        };
        static const float want[] = { 2, 0.5f, 1, 0, 2, 1 };
        bool ok = true;
        ent.model_group = MODEL_GROUP_NONE;
        mgfx_color(&ent, base);
        for (int i = 0; i < (int)q_countof(seq); i++) {
            ent.model_group = seq[i];
            mgfx_color(&ent, got);
            ok &= mgfx_scaled(base, got, want[i]);
        }
        mgfx_check(ok, "players 2, corpses 0.5, unclassified, ammo 0, players, unclassified: each its own factor");
    }

    /* Contributions outside `color`. */
    ent.flags = RF_VIS_SHELL | RF_TRANSLUCENT;
    ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
    group_draw_scales(&ent, &glow, &gain);
    mgfx_check(glow == 0.5f && gain == 0.75f, "glow map and highlight bloom: x0.5 once");
    ent.flags = RF_VIS_TINT | RF_ENTITY_COLOR | RF_TRANSLUCENT;
    ent.bloom_category = BLOOM_PLAYERS;
    group_draw_scales(&ent, &glow, &gain);
    mgfx_check(glow == 1.0f && gain == 0.75f,
               "player-tint material: glow already carries v_color (not scaled again), bloom x0.5");
    ent.bloom_category = 0;
    ent.model_group = MODEL_GROUP_NONE;
    group_draw_scales(&ent, &glow, &gain);
    mgfx_check(glow == 1.0f && gain == 1.5f, "unclassified: glow and bloom untouched");

    /* CPU part-tint colours (the GPU twin is u_part_misc.w). */
    {
        float w[4] = { 0.25f, 0.25f, 0.25f, 0.25f };
        vec4_t p0, p1;
        ent.flags = RF_VIS_PART_TINT | RF_ENTITY_COLOR | RF_TRANSLUCENT;
        ent.vis_part_bits = 0x1e;
        ent.vis_part_alpha = 0.4f;
        for (int i = 0; i < 4; i++)
            ent.vis_part_color[i].u32 = MakeColor(40 * (i + 1), 200, 90, 255);
        ent.model_group = MODEL_GROUP_NONE;
        glr.ent = &ent;
        q2prox_part_color_from_weights_(w, p0);
        ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
        q2prox_part_color_from_weights_(w, p1);
        mgfx_check(mgfx_scaled(p0, p1, 0.5f), "CPU part tint: part colours x0.5, alpha kept");
        ent.vis_part_bits = 0;
        ent.model_group = MODEL_GROUP_NONE;
        q2prox_part_color_from_weights_(w, p0);
        ent.model_group = MODEL_GROUP_PLAYER_CORPSES;
        q2prox_part_color_from_weights_(w, p1);
        mgfx_check(mgfx_scaled(p0, p1, 0.5f), "CPU part tint, no part enabled: white fallback x0.5 too");
    }

    /* Clamp and reset scope. */
    mgfx_set("gl_modulate_group_keys", "3");
    mgfx_check(GL_ModelGroupFactor(MODEL_GROUP_KEYS) == 2.0f
               && Cvar_VariableValue("gl_modulate_group_keys") == 2.0f, "console 3 -> clamped to 2");
    mgfx_set("gl_modulate_group_keys", "-1");
    mgfx_check(GL_ModelGroupFactor(MODEL_GROUP_KEYS) == 0.0f, "console -1 -> clamped to 0");
    mgfx_set("gl_modulate_group_keys", "1");
    mgfx_set("gl_modulate_group_keys", "nan");
    mgfx_check(GL_ModelGroupFactor(MODEL_GROUP_KEYS) == 0.0f
               && Cvar_VariableValue("gl_modulate_group_keys") == 0.0f,
               "console nan -> 0, the engine's parse of any non-finite cvar string (no NaN factor)");
    /* q2prox_cfg_defaults* resets FROM_CODE, which runs no callback: the
     * per-frame refresh still picks the value up. */
    Cvar_Set("gl_modulate_group_monsters", "0.25");
    GL_ModelGroupRefresh();
    mgfx_check(GL_ModelGroupFactor(MODEL_GROUP_MONSTERS) == 0.25f,
               "assignment without the change callback: picked up by the per-frame refresh");
    mgfx_set("gl_modulate", "1.5");
    Cmd_ExecuteString(&cmd_buffer, "gl_modulate_groups_reset");
    {
        bool all = true;
        for (int g = 1; g < MODEL_GROUP_COUNT; g++)
            all &= GL_ModelGroupFactor(g) == 1.0f;
        mgfx_check(all && Cvar_VariableValue("gl_modulate") == 1.5f,
                   "gl_modulate_groups_reset: eleven factors back to 1, master untouched");
    }

    for (int g = 1; g < MODEL_GROUP_COUNT; g++)
        mgfx_set(mgfx_cvar(g), saved[g]);
    mgfx_set("gl_modulate", saved_mod);
    mgfx_set("gl_doublelight_entities", saved_dbl);
    Vector4Copy(saved_color, color);
    VectorCopy(saved_origin, origin);
    glr.ent = saved_ent;
    Com_Printf("MGFX RESULT: %d asserted, %d failed\n", mgfx_asserted, mgfx_failed);
}
