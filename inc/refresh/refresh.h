/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#pragma once

#include "common/cvar.h"
#include "common/error.h"
#include "common/q2prox_snake_combat.h"

#define MAX_DLIGHTS     64
#define MAX_ENTITIES    8192
#define MAX_PARTICLES   32768
#define MAX_LIGHTSTYLES 256

#define POWERSUIT_SCALE     4.0f
#define WEAPONSHELL_SCALE   0.5f

#define RF_TRACKER          BIT_ULL(32)
#define RF_ENTITY_COLOR     BIT_ULL(33)     // use entity rgba as mesh base color
#define RF_VIS_SHELL        BIT_ULL(34)     // visibility shell: use ent->vis_shell_scale
#define RF_VIS_ADDITIVE     BIT_ULL(35)     // visibility emissive: additive blend
#define RF_VIS_TINT         BIT_ULL(36)     // Q2PRO-X visibility tint overlay copy:
                                            // skip the hidden-face depth prefill in
                                            // mesh.c (the underlying base entity
                                            // already prefills depth this frame).
                                            // Same exemption applies to RF_VIS_SHELL.
#define RF_VIS_COMBINED     BIT_ULL(37)     // Q2PRO-X 2026-04-26 perf: single overlay
                                            // entity submission that mesh.c expands
                                            // into shell+tint passes after ONE
                                            // cull/frame/axis/model setup.  Driven
                                            // by entity_t.vis_shell_alpha and
                                            // entity_t.vis_tint_alpha (both must be
                                            // > 0).  rgba is the SHELL color; the
                                            // tint pass uses entity_t.vis_tint_rgba.
                                            // RF_TRANSLUCENT must also be set.
                                            // RF_VIS_SHELL / RF_VIS_TINT are
                                            // implied — mesh.c sets them per pass.
#define RF_VIS_EMIT_COMBINED BIT_ULL(38)    // Q2PRO-X 2026-05-15 perf: extends
                                            // RF_VIS_COMBINED so the brightness>1
                                            // additive emit pair runs as PASS 3
                                            // (additive shell) + PASS 4 (additive
                                            // tint) inside the same shared cull /
                                            // frame / buffer setup, instead of two
                                            // separate V_AddEntity submissions.
                                            // Requires RF_VIS_COMBINED to also be
                                            // set on the entity; mesh.c validates
                                            // and fails loud via r_vis_emit_combined_*
                                            // counters.  Driven by entity_t fields
                                            // vis_emit_shell_alpha, vis_emit_tint_alpha,
                                            // vis_emit_rgba.  Only used by the
                                            // accepted `cl_vis_overlay_batch 0`
                                            // legacy path — the V_AddVisOverlay
                                            // queue (batch=1) does not carry emit
                                            // metadata and stays on its existing
                                            // separate-entity additive path.
#define RF_VIS_FUSED_OVER   BIT_ULL(39)     // Q2PRO-X 2026-05-15 P2A perf: per-pass
                                            // marker set internally by mesh.c when
                                            // a SHELL or TINT pass replaces its
                                            // base+additive legacy pair with one
                                            // mathematically-equivalent premulti-
                                            // plied-over pass (blend GL_ONE,
                                            // GL_ONE_MINUS_SRC_ALPHA).  setup_color
                                            // multiplies rgb by (base_alpha +
                                            // emit_alpha) and leaves alpha =
                                            // base_alpha; draw_alias_mesh selects
                                            // GLS_BLEND_PREMULT_OVER instead of
                                            // GLS_BLEND_BLEND/ADD.  Math holds
                                            // exactly when the bound texture has
                                            // alpha=1 throughout — true for shell
                                            // (R_SHELLTEXTURE = TEXNUM_WHITE) and
                                            // for opaque item skins.  Caller-side
                                            // bit, never set by entity authors —
                                            // mesh.c::GL_DrawAliasModel emits it
                                            // on the per-pass mutation when the
                                            // alpha-sum + fuse-cvar guards pass.
/* P1i-F1 2026-05-22 — AVFX lightning forced post-bloom marker
 * (Codex Q2 binding: per-entity flag, not module-static mode).
 * Set by AVFX side on selected lightning RF_BEAM entities; renderer
 * splits beam batches on this flag and forces
 * GLS_BLOOM_GENERATE | GLS_BLOOM_SHELL on flagged batches even
 * when `gl_bloom 0`, provided AVFX keep-alive condition is true.
 *
 * Applies to:
 *   - AVFX lightning bloom halo beam entities (the wide low-alpha
 *     concentric layers emitted from the bloom pass), and
 *   - AVFX lightning surface arc beam entities (P1i-F1 PO follow-up
 *     2026-05-22 — electric discharges at the impact point also
 *     participate in the bloom MRT keep-alive path so they read
 *     bloom-like at `gl_bloom 0`).
 * Does NOT apply to rain beams, water rings, unrelated FX beams,
 * core/glow lightning beams (handled by the existing gl_bloom gate),
 * items, weapons, shells, or ordinary non-lightning geometry. */
#define RF_AVFX_FORCE_BLOOM BIT_ULL(42)
#define RF_VIS_PART_TINT    BIT_ULL(43)     // Q2PRO-X 2026-06-01 player part-tint
                                            // overlay copy: per-part (head / arms /
                                            // torso / legs / weapon) colour fill on
                                            // a player or attached-weapon mesh.  Like
                                            // RF_VIS_TINT it is an overlay copy and
                                            // skips the hidden-face depth prefill (the
                                            // base entity already prefilled depth this
                                            // frame).  Drives the GLS_MESH_PART_TINT
                                            // shader permutation; per-part colours and
                                            // procedural-classifier params are carried
                                            // in entity_t.vis_part_* so multiple
                                            // players in one frame stay independent
                                            // (no module-static state).  Feature is
                                            // gated by cl_vis_player_parts (default 0).
#define RF_AVFX_SKY_CROSS   BIT_ULL(44)     // Q2PRO-X AVFX 2026-07-07 sky spaceships:
                                            // draw this alias mesh with the sky-stencil
                                            // dual sub-pass in GL_DrawAliasModel so a
                                            // celestial ship placed out on the sky sphere
                                            // reads against the depth-writing skybox
                                            // cupola on SURF_SKY pixels, yet stays
                                            // occluded by walls/ceilings on world pixels.
                                            // Reuses the impact-meteor / mist-billow
                                            // AVFX_STENCIL_BIT_SKY technique — NO new
                                             // shader.  Gated at draw time on
                                             // R_AvfxSkyStencil_DrawTargetAvailable().
#define RF_Q2PX_PROJECTILE  BIT_ULL(45)     // final presented projectile/rail beam;
                                            // set on both authoritative and predicted
                                            // visuals so reflection replays the exact
                                            // handoff result instead of predicting twice.

#define RF_SHELL_MASK       (RF_SHELL_RED | RF_SHELL_GREEN | RF_SHELL_BLUE | \
                             RF_SHELL_DOUBLE | RF_SHELL_HALF_DAM | RF_SHELL_LITE_GREEN)

#define DLIGHT_CUTOFF       64

typedef enum {
#define BLOOM_CATEGORY(id, name, en, ru) BLOOM_##id,
#include "refresh/bloom_categories.inc"
#undef BLOOM_CATEGORY
    BLOOM_CATEGORY_COUNT
} bloom_category_t;

/* Semantic model group for the gl_modulate_group_* intensity factors.  Set by
 * the client from the received entity before visual substitutions; renderer
 * metadata only, never networked.  NONE (0) is neutral: factor 1. */
typedef enum {
    MODEL_GROUP_NONE,
    MODEL_GROUP_PLAYERS,
    MODEL_GROUP_PLAYER_CORPSES,
    MODEL_GROUP_MONSTERS,
    MODEL_GROUP_MONSTER_CORPSES,
    MODEL_GROUP_WEAPONS,
    MODEL_GROUP_VIEWWEAPON,
    MODEL_GROUP_ARMOR,
    MODEL_GROUP_HEALTH,
    MODEL_GROUP_AMMO,
    MODEL_GROUP_POWERUPS,
    MODEL_GROUP_KEYS,
    MODEL_GROUP_COUNT
} model_group_t;

/* Item animation (cl_item_jelly_*): the pose of ONE primary world pickup.
 *
 * The client attaches the same candidate to every draw that presents that
 * pickup (the base model, its colour shell and its highlight copies and
 * overlay records) and leaves `origin` at the ordinary pose.  Once per
 * R_RenderFrame the refresh resolves each `id`: it measures the model it really
 * draws, enforces the hard bounds and the visibility rule (item_pose.c: the
 * map's visibility from where the eye stands) and writes the result into every
 * record of that id — `vscale` and `dz`, with the
 * origin moved by `dz` from the ordinary heights `oz`/`ooz`.  So every pass
 * (main, shadows, highlights, bloom, reflections) draws one pose, and a vetoed
 * candidate draws exactly the ordinary pose.  `id == 0`: no candidate. */
typedef struct {
    uint32_t    id;         // primary pickup entity number + 1; 0 = none
    float       amount;     // requested strength 0..1 (its category)
    float       height;     // requested rise, world units
    float       lift01;     // cycle lift at this presentation time, 0..1 of height
    float       deform;     // cycle vertical scale change at amount 1
    float       stretch;    // largest stretch of the cycle at amount 1
    float       squash;     // largest squash of the cycle at amount 1
    float       bob;        // cosmetic EF_BOB offset inside origin[2]; the hop replaces it
    float       bob_amp;    // amplitude of that bob; 0 = none
    bool        occluded;   // veto enlarged overlay copies along with the animation
    bool        rotating;   // EF_ROTATE: the footprint is the yaw-invariant circle
    float       oz, ooz;    // ordinary origin[2] / oldorigin[2]
    /* written by the refresh resolver */
    float       vscale;     // 0 = ordinary pose; else vertical scale (horizontal 1/sqrt)
    float       dz;         // world-z shift from the ordinary origin
} r_item_pose_t;

typedef struct entity_s {
    bloom_category_t bloom_category; // source identity retained by visibility/reflection copies
    uint8_t     model_group;    // model_group_t; retained by highlight/linked/reflection copies
    qhandle_t           model;          // opaque type outside refresh
    vec3_t              angles;

    /* Q2PRO-X 1.6 Player Contact Effects — the SERVER entity number this
     * render entity presents, or 0.  Set once by the client when a packet
     * entity is added, so the refresh can find that entity's animated wound
     * fragments without inferring identity from skinnum (TZ 4.3). */
    int                 q2prox_contact_entnum;
    qhandle_t           item_symbol; // optional local sprite on a classified pickup
    float               item_symbol_size;
    float               item_symbol_alpha;
    bool                item_symbol_smooth;
    bool                item_symbol_visible; // resolved from ordinary geometry, never sprite size
    int                 menu_model_number; // packet entity's base draw for the on-screen settings picker

    /*
    ** most recent data
    */
    vec3_t              origin;     // also used as RF_BEAM's "from"
    unsigned            frame;      // also used as RF_BEAM's diameter

    /*
    ** previous data for lerping
    */
    vec3_t              oldorigin;  // also used as RF_BEAM's "to"
    unsigned            oldframe;

    /*
    ** misc
    */
    float   backlerp;               // 0.0 = current, 1.0 = old
    int     skinnum;                // also used as RF_BEAM's palette index,
                                    // -1 => use rgba

    float   alpha;                  // ignore if RF_TRANSLUCENT isn't set
    color_t rgba;

    uint64_t    flags;

    qhandle_t   skin;           // NULL for inline skin
    float       scale;
    float       cull_scale;      // use for culling instead of scale (0 = use scale)
    float       vis_shell_scale; // visibility shell thickness multiplier (RF_VIS_SHELL only)

    /* Q2PRO-X 2026-04-26: pass-mode parameters for the RF_VIS_COMBINED
     * overlay path.  When that flag is set, mesh.c runs a shell pass
     * using rgba + vis_shell_alpha + vis_shell_scale, then a tint
     * pass using vis_tint_rgba + vis_tint_alpha — sharing the
     * per-entity setup (cull, model lookup, frame/axis, weaponmodel,
     * depthhack).  This is structural cleanup; the per-frame-fragment
     * cost on win32egl/ANGLE is attacked separately by the
     * overlay-light state path in mesh.c::draw_alias_mesh. */
    float       vis_bloom_gain;  // authored highlight brightness, independent of fill alpha/colour
    float       vis_shell_alpha; // shell pass alpha (RF_VIS_COMBINED)
    float       vis_tint_alpha;  // tint  pass alpha (RF_VIS_COMBINED)
    color_t     vis_tint_rgba;   // tint  pass colour (RF_VIS_COMBINED)

    /* Q2PRO-X 2026-05-15 perf — RF_VIS_EMIT_COMBINED additive sub-passes
     * folded onto the combined entity.  These are independent of the
     * shell/tint base parameters above; mesh.c reads them only when
     * RF_VIS_EMIT_COMBINED is set on `flags` (which itself requires
     * RF_VIS_COMBINED).  The additive emit corresponds to the legacy
     * two-entity additive pair emitted by vis_items.c when
     * cl_vis_items_brightness > 1 — same colour, same alpha math, same
     * shell scale (read from vis_shell_scale), just amortised against
     * the base passes' setup. */
    float       vis_emit_shell_alpha; // additive shell pass alpha
    float       vis_emit_tint_alpha;  // additive tint  pass alpha
    color_t     vis_emit_rgba;        // additive shell + tint colour

    /* TZ 2026-06-01 — player part-tint overlay (RF_VIS_PART_TINT).  Carried
     * per-entity (on the part-tint overlay copy + the attached-weapon overlay)
     * so multiple players in one frame stay independent — no module-static
     * state.  Colours indexed by VIS_PART_* (0 head, 1 arms, 2 torso, 3 legs,
     * 4 weapon).  vis_part_mask is re-resolved through the engine's normal
     * image registration path; it must never hold a stale GL id across
     * vid_restart / renderer reinit (see TZ cache-safety gate). */
    color_t     vis_part_color[5];    // per-part fill colour (VIS_PART_*)
    float       vis_part_alpha;       // overlay alpha 0..1
    float       vis_part_brightness;  // overlay brightness multiplier
    float       vis_part_legs_end;    // procedural: top of legs band (norm Z)
    float       vis_part_head_start;  // procedural: bottom of head band (norm Z)
    float       vis_part_softness;    // procedural: head/torso/legs transition
    float       vis_part_arms_z_min;  // procedural: arms band low (norm Z)
    float       vis_part_arms_z_max;  // procedural: arms band high (norm Z)
    float       vis_part_arms_side;   // procedural: arms side-lobe threshold
    float       vis_part_arms_softness; // procedural: arms transition
    uint8_t     vis_part_mask_mode;   // 0 procedural / 1 mask-or-proc / 2 mask-only
    uint8_t     vis_part_bits;        // bit0 fullbright-like; bits1..5 part enables
    qhandle_t   vis_part_mask;        // UV part-mask image handle (0 = none)

    /* Q2PRO-X 2026-05-20 P2M-B — render-only alias mesh shape / proportion
     * deformation for local SP monster appearance variants.  Set per-frame
     * in Q2PROX_MonsterVariants_ApplyToEntity() only when a classified
     * monster has shape or asymmetry active and the SP gate is satisfied.
     * Cleared every frame at function entry so recycled entities cannot
     * carry stale deformation state.  variant_key == 0 disables shape
     * deformation in the refresh-side helper. */
    uint32_t    q2prox_monster_variant_key;  // 0 = inactive
    float       q2prox_monster_shape_amount; // 0..1 effective shape magnitude
    float       q2prox_monster_asym_amount;  // 0..1 effective asymmetry magnitude

    r_item_pose_t   item_pose;  // Item animation candidate / resolved pose (id 0 = none)

    struct entity_s *next;
} entity_t;

typedef struct {
    vec3_t  origin;
    vec3_t  transformed;
    vec3_t  color;
    float   intensity;
} dlight_t;

typedef struct {
    vec3_t  origin;
    int     color;              // -1 => use rgba
    float   scale;
    float   alpha;
    color_t rgba;
    /* Q2PRO-X Phase 3g — particle silhouette selector.
     *   0 = stock round soft particle (TEXNUM_PARTICLE).
     *   1..N = AVFX ash atlas slot, or procedural shape fallback
     *          when atlas image is not present.
     * Stock-Q2 paths leave this 0 so existing visuals are
     * unchanged.  Producers must initialise this field to keep
     * uninitialised stack data from leaking through as garbage
     * sprite ids. */
    uint8_t sprite_id;
    /* Final-presentation projectile FX ownership.  The renderer uses this
     * narrow semantic feed for mirrors/puddles/water after prediction dedup. */
    bool q2px_projectile_reflect;
} particle_t;

typedef struct {
    float   white;              // highest of RGB
} lightstyle_t;

// World-space quads in drawing order. The menu projects the same vertices.
typedef enum {
    TRAIL_LINE, TRAIL_HALO, TRAIL_DOT, TRAIL_RING,
    TRAIL_CLOUD, TRAIL_FLAME, TRAIL_BUBBLE, TRAIL_FLASH,
    TRAIL_TILE_COUNT
} trail_tile_t;

typedef struct {
    vec3_t pos[4];
    color_t color;
    trail_tile_t tile;
} trail_quad_t;

void R_DrawTrailPreview(const trail_quad_t *quads, int count,
                        float cx, float cy, float scale);


typedef struct {
    int         x, y, width, height;// in virtual screen coordinates
    float       fov_x, fov_y;
    vec3_t      vieworg;
    vec3_t      viewangles;
    vec4_t      screen_blend;       // rgba 0-1 full screen blend
    vec4_t      damage_blend;       // rgba 0-1 damage blend
    player_fog_t        fog;
    player_heightfog_t  heightfog;
    float       frametime;          // seconds since last video frame
    float       time;               // time is used to auto animate
    int         rdflags;            // RDF_UNDERWATER, etc
    bool        extended;

    byte        *areabits;          // if not NULL, only areas with set bits will be drawn

    lightstyle_t    *lightstyles;   // [MAX_LIGHTSTYLES]

    int         num_entities;
    entity_t    *entities;

    int         num_dlights;
    dlight_t    *dlights;

    int         num_particles;
    particle_t  *particles;

    /* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.
     *
     * Visibility-highlight overlay queue.  When `cl_vis_overlay_batch`
     * is enabled, item / weapon shell+tint highlights are submitted
     * via V_AddVisOverlay() into this list instead of as two regular
     * entity_t copies through V_AddEntity().  Refresh consumes the
     * list inside R_RenderFrame() and (Phase 2) drains it to legacy
     * per-overlay drawing for visual parity validation; (Phase 3)
     * will replace the drain with a bucket-builder + instanced
     * draw path.
     *
     * Lifecycle: client clears `num_vis_overlays` at the start of
     * each frame's V_AddEntities walk and refills it from
     * vis_items.c.  Refresh reads, never writes, except the Item animation
     * resolver, which writes the resolved pose of a record that carries one. */
    int                  num_vis_overlays;
    struct r_vis_overlay_s *vis_overlays;

    /* Pickups requesting animation or a symbol. Zero keeps the resolver idle. */
    int                  num_item_poses;

    /* Q2PRO-X AVFX Phase 3a — flat AVFX surface overlay queue.
     *
     * Decorative world-space planar quads for puddles / wet patches /
     * snow blanket cells / future surface effects.  Submitted via
     * V_AddAvfxOverlay() with a tangent basis derived from the
     * surface normal at spawn time.  Refresh consumes inside
     * R_RenderFrame and rasterizes them as alpha quads (depth test
     * on, depthmask off, no shader branch in first landing).
     *
     * Designed to NOT eat the entity_t/particle_t budget — overlays
     * have their own pool sized for ~2× the surface decal max
     * (Phase 2 AVFX_DECAL_MAX = 384) so puddles + snow caps from
     * the existing surface_decal pool can migrate one-for-one.
     *
     * Lifecycle: client clears num_avfx_overlays at V_ClearScene
     * and refills it from avfx.c each frame.  Refresh reads, never
     * writes.  Phase 3 surface_field work (sub-phase 3b) will use
     * the same primitive for blanket cells / merged puddle quads. */
    int                  num_avfx_overlays;
    struct r_avfx_overlay_s *avfx_overlays;

    /* Q2PRO-X AVFX Phase 3h — 3D snow flake batch.
     *
     * Volumetric snowflake primitives for the snow preset.  Unlike
     * `particle_t` (always camera-aligned billboard) the flake basis
     * is world-oriented — axis_u / axis_v are computed once per flake
     * at spawn and don't rotate with the camera.  When the player
     * looks around, flakes show a parallax / 3D look (some near edge-
     * on, some face-on).  Lifecycle / queue mirrors avfx_overlays:
     * client clears at V_ClearScene, refills from avfx.c, refresh
     * reads via GL_DrawAvfxFlakes() during R_RenderFrame.  Does not
     * consume entity_t / particle_t budget. */
    int                  num_avfx_flakes;
    struct r_avfx_flake_s *avfx_flakes;

    /* Q2PRO-X AVFX Phase 3h v2 — crossed-quads flag.  When non-zero,
     * each flake renders as TWO perpendicular quads (axis_u/axis_v plane
     * + axis_v/axis_w plane where axis_w = axis_u × axis_v) so flakes
     * never appear as edge-on slivers from any single view direction.
     * Costs 2× vertex bandwidth; off-frame default is single quad. */
    int                  avfx_flakes_crossed;

    /* Q2PRO-X AVFX Phase 3h v3 step 4 — runoff stream queue.
     * Submitted by avfx.c each frame after the per-frame stream
     * collector.  Refresh emits each entry as one billboarded
     * alpha quad in GL_DrawAvfxRunoffStreams. */
    int                       num_avfx_runoffs;
    struct r_avfx_runoff_s   *avfx_runoffs;

    /* Q2PRO-X AVFX 2026-05-04 — Surface Flow Path queue.  Built each
     * frame by avfx.c's surface walker.  Refresh emits each entry as
     * a fixed-geometry quad (NOT camera-facing) in
     * GL_DrawAvfxFlowSheets. */
    int                          num_avfx_flow_sheets;
    struct r_avfx_flow_sheet_s  *avfx_flow_sheets;

    /* Q2PRO-X AVFX Phase 3A 2026-05-06 — connected snow-mesh patches.
     * Replaces the per-cell `R_AVFX_OVERLAY_SNOW_VOLUME` rendering
     * inside near-range so snow no longer reads as a 32-wu tile
     * grid.  Each patch covers an 8×8 cell block of the surface
     * field as a single triangulated heightfield mesh with shared
     * vertices between adjacent cells; world-projected UVs share
     * across patches (no per-cell texture restart).  Built per
     * frame by `AVFX_Field_EmitSnowMeshes()` workers; refresh emits
     * via `GL_DrawAvfxSnowPatches()`. */
    int                            num_avfx_snow_patches;
    struct r_avfx_snow_patch_s    *avfx_snow_patches;

    /* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam bubble
     * queue.  Filled by avfx.c::avfx_emit_foam_bubbles when
     * `cl_avfx_rain_gpu_debris 1` AND foam-shader caps are OK.
     * Refresh drains via `GL_DrawAvfxFoamAnim()` (called after
     * `GL_DrawAvfxFlakes`).  Empty when the gate is off — the
     * accepted CPU foam kinematics path stays the only emitter. */
    int                            num_avfx_foam_anims;
    struct r_avfx_foam_anim_s     *avfx_foam_anims;

    /* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated puddle-dust
     * emitter queue.  Filled by avfx.c::avfx_emit_puddle_dust_particles
     * when `cl_avfx_rain_gpu_debris 1` AND dust-shader caps are OK.
     * Refresh drains via `GL_DrawAvfxDustAnim()` (called after
     * `GL_DrawAvfxFoamAnim`).  One record per active puddle decal;
     * the dust shader expands each to a 24-speck static mesh.
     * Empty when the gate is off — accepted CPU dust worker stays
     * the only emitter. */
    int                            num_avfx_dust_emitters;
    struct r_avfx_dust_emitter_s  *avfx_dust_emitters;

    /* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — packed grass blade-
     * cluster instance queue.  Filled once per frame by
     * avfx_surface_objects.c (visibility/LOD culled, interaction resolved,
     * static light cached) and read by R_AvfxGrass_Draw during
     * R_RenderFrame, which uploads it straight into the instance VBO.
     * Lifecycle mirrors avfx_overlays: client clears at V_ClearScene and
     * refills each frame; refresh reads, never writes, and retains no
     * client pointer past the matching frame.  Empty (num=0) whenever the
     * effective Surface Objects gate is off. */
    int                       num_avfx_grass;
    struct r_avfx_grass_s    *avfx_grass;
    int num_trail_quads;
    const trail_quad_t *trail_quads;
} refdef_t;

/* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.
 *
 * Single overlay record covering both shell and tint passes for one
 * highlightable item/weapon.  Phase 3 will bucket these by
 * (model, skin, frame, oldframe, backlerp, pass-type, blend) and
 * issue one glDrawElementsInstanced per bucket.
 *
 * Phase 2 expands each record back to two legacy V_AddEntity-style
 * draws inside the refresh, so capture/replay is faithful to the
 * pre-batch baseline.  Visual must be identical to legacy when
 * cl_vis_overlay_batch=1.
 *
 * Whitelist-only.  Don't pass arbitrary `entity_t.flags` through —
 * only the render behaviour we explicitly support: `RF_WEAPONMODEL`
 * for the gun-frustum hack and `RF_DEPTHHACK` for the same.  All
 * other flags must be derived from pass-type at render time. */
typedef struct r_vis_overlay_s {
    /* Identity / mesh selection */
    qhandle_t   model;
    qhandle_t   skin;           // explicit skin handle, 0 = use skinnum
    int         skinnum;
    unsigned    frame;
    unsigned    oldframe;
    float       backlerp;

    /* Transform (origin + axis matches existing alias path) */
    vec3_t      origin;
    vec3_t      oldorigin;      // for lerped cull / movement
    vec3_t      angles;
    float       scale;          // 0 = 1.0
    float       cull_scale;     // 0 = use scale

    /* Shell pass parameters (RF_VIS_SHELL) */
    color_t     shell_rgba;
    float       shell_alpha;
    float       shell_scale;    // RF_VIS_SHELL vis_shell_scale

    /* Tint pass parameters (RF_VIS_TINT) */
    color_t     tint_rgba;
    float       tint_alpha;
    float       bloom_gain;     // shared by shell/tint; part of the render bucket key
    bloom_category_t bloom_category;
    uint8_t     model_group;    // owner's model_group_t (intensity factor)

    /* Whitelisted render behaviour. */
    bool        weaponmodel;    // RF_WEAPONMODEL gun-frustum hack
    bool        depthhack;      // RF_DEPTHHACK (close-range gun)

    /* Item animation: the owner's pose candidate, resolved in place by the
     * refresh together with the owner's entity records. */
    r_item_pose_t   item_pose;
} r_vis_overlay_t;

/* Q2PRO-X AVFX Phase 3a — flat surface overlay primitive.
 *
 * Single record describing a textured / coloured alpha quad lying
 * on a world surface plane.  `axis_u` and `axis_v` are unit
 * tangent vectors orthogonal to `normal`; `radius_u` / `radius_v`
 * give the half-extents along those axes (so a perfectly round
 * puddle uses radius_u == radius_v).  `kind` selects render
 * style (puddle wet patch / snow cell / future ring annulus) and
 * `flags` carries optional behaviour bits.  `seed` lets the
 * shader / fragment path animate per-overlay without per-frame
 * CPU work.
 *
 * Origin is lifted slightly off the surface (~0.5wu) by the
 * spawner to avoid z-fighting; renderer does NOT add any further
 * offset.  Depth test stays on so overlays are correctly occluded
 * by world geometry; depthmask stays off so they don't write
 * into the depth buffer (overlays are decorative, never
 * occluders). */
typedef enum {
    AVFX_OVERLAY_PUDDLE      = 0, /* rain puddle / wet patch */
    AVFX_OVERLAY_SNOWCAP     = 1, /* snow cap / blanket cell */
    AVFX_OVERLAY_RING        = 2, /* Phase 3d ring annulus */
    AVFX_OVERLAY_FOOTPRINT   = 3, /* Phase 3f boot print on snow */
    AVFX_OVERLAY_GLOW        = 4, /* small bloom-capable AVFX glint */
    /* P1i-G1 2026-05-22 — AVFX lightning localized cloud illumination
     * blob.  Sky-facing additive translucent fan stamp positioned at
     * the strike's sky-side anchor (s->verts[0][0]).  Dedicated kind
     * (Codex Q2/Q8 binding) to avoid coupling with PUDDLE's wet-
     * material / GLS_AVFX_PUDDLE / P2G-A SP geo deform paths.  Draw
     * state: additive blend, depth-test on, depth-mask off, no cull,
     * NO puddle/snow shader bits.  Excluded from
     * V_AdjustAvfxOverlayForGeoDeform — it is not anchored to
     * deformed BSP surfaces. */
    AVFX_OVERLAY_CLOUD_ILLUM = 5,
    /* Snake blood is a dry/film colour receiver.  It intentionally does not
     * use PUDDLE: blood must not inherit wet specular or puddle SSR semantics. */
    AVFX_OVERLAY_BLOOD       = 6,
} r_avfx_overlay_kind_t;

/* Phase 3h v3 — overlay shape flag bits (in r_avfx_overlay_t.flags).
 *
 * R_AVFX_OVERLAY_FAN8: render this overlay as a "fan overlay" — a
 * triangle fan with R_AVFX_FAN_N perimeter vertices instead of an
 * axis-aligned rectangle.  fan_extents[0..R_AVFX_FAN_N-1] hold the
 * per-direction radii in directions evenly spaced around the
 * surface tangent plane (CCW from +axis_u).  The legacy
 * extent_u_pos / _neg / extent_v_pos / _neg fields stay populated
 * as a fallback / classic-renderer convenience.  Used by puddle /
 * snow-cap overlays that want their footprint to conform to
 * arbitrary surface boundaries instead of overhanging through an
 * axis-aligned corner.
 *
 * The flag name still includes "FAN8" purely for backward source
 * compatibility (it was named when v3 first cut shipped N=8); the
 * effective fan resolution is R_AVFX_FAN_N (currently 32 — bumped
 * 8 → 16 → 32 across PO 2026-05-03 playtest iterations to remove
 * visible polygonal facets on water surfaces).  Treat the flag as
 * a generic "fan overlay" toggle. */
#define R_AVFX_OVERLAY_FAN8         0x01
/* Phase 3j (B-lite, 2026-05-06) — accumulating 3D snow volume cap.
 * When set, the overlay is rendered as an extruded snow cap: the
 * base footprint (current rect) is raised by `volume_height` along
 * `normal`, and side/bevel faces are emitted only on edges marked
 * exposed in `edge_mask`.  Mid/far cells (beyond
 * `cl_avfx_snow_volume_near_wu`) and disabled volume drop back to
 * the regular flat overlay.  EGL-safe — no shader bit, standard
 * vertex array submit on TEXNUM_PARTICLE. */
#define R_AVFX_OVERLAY_SNOW_VOLUME  0x02
/* (Phase B v2 soft-shell flag retired 2026-05-07 — produced visible
 * stratified pancakes per Bugs/38 *09_47*; replaced by Phase B3
 * validated GPU snow carpet mesh under cl_avfx_snow_gpu_mesh.  Bit
 * value reserved to avoid shifting downstream flags.) */
#define R_AVFX_OVERLAY_SNOW_GPU_MESH_RESERVED 0x04
/* Phase C7B (Codex 2026-05-07) — when this flag is set on a SNOWCAP
 * overlay, the legacy `GL_DrawAvfxOverlayPass` skips it.  The
 * dedicated `R_AvfxRenderSnowMaterialStamps` pass renders these
 * records using the C4 snow material family (snow_blanket RGB,
 * Phase A noise/glitter, dithered alpha-test) so the spill snow
 * shares texture/colour with the C4 body and merges into a single
 * visible material.  Replaces the legacy particle-textured fringe
 * which read as grey translucent dirt next to white C4. */
#define R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP 0x08
/* I2b 2026-05-13 — thin annulus stroke primitive for AVFX_OVERLAY_RING.
 * Replaces the legacy 16-chord RF_BEAM polyline used for rain-on-water
 * rings in `avfx_emit_ripples_pool`.  When this flag is set on an
 * AVFX_OVERLAY_RING overlay, `GL_DrawAvfxOverlayPass` routes the entry
 * through the dedicated `GL_EmitAvfxOverlayChunkRingStroke` emit which
 * produces an annulus strip (outer arc at `extent_u_pos`, inner arc
 * at outer - stroke_w) rather than the filled fan disc.  Preserves
 * the accepted empty-center thin-outline visual contract; one overlay
 * submit replaces 16 RF_BEAM ents per ring (refresh-side win).
 *
 * Mutex with FAN8/SNOW_VOLUME/SNOW_MATERIAL_STAMP — the renderer picks
 * one geometry path per overlay; do not combine. */
#define R_AVFX_OVERLAY_RING_STROKE  0x10
/* Q2PRO-X 1.5: this overlay is anchored to real BSP water rather than a
 * puddle/solid receiver.  It is a geometry modifier, not a mutually-exclusive
 * shape: rect, fan and ring-stroke emitters sample every generated vertex onto
 * the same animated CPU water surface used by the visible world. */
#define R_AVFX_OVERLAY_WATER_CONFORM 0x20
/* Q2PRO-X 1.5 puddle tessellation conformance: this puddle / solid-receiver
 * overlay must follow the WGL-tessellated SOLID relief (the opposite anchor of
 * WATER_CONFORM, which follows animated BSP liquid water).  It is a geometry
 * modifier, not a shape: WGL/tess-on visible bodies use the world's exact GPU
 * patches, while rings, reflection receivers and the EGL/tess-off fallback use
 * the shared CPU evaluator via the cached {solid_face, solid_group, solid_gen}
 * source reference.  MUTUALLY EXCLUSIVE with WATER_CONFORM — a puddle is a
 * treatment of a solid receiver and must never sample animated liquid. */
#define R_AVFX_OVERLAY_SOLID_CONFORM 0x40
/* Snake bow-wake crest.  Unlike an annulus or two parallel rectangles, this
 * emits a pair of smooth ribbons which open backwards from the traversing
 * head, matching the V-shaped wake of a real swimming Snake.  The record is
 * born in world space and subsequently expands/fades without consulting the
 * animal again.  Only valid together with RING_STROKE. */
#define R_AVFX_OVERLAY_WAKE_CREST    0x80
/* I2b — default number of perimeter segments emitted per ring stroke.  Matches
 * the legacy `AVFX_RING_SEG = 16` visual cadence used by the pre-I2
 * RF_BEAM polyline so the silhouette is identical unless an overlay
 * asks for a smoother/chunkier stroke. */
#define R_AVFX_RING_STROKE_SEG      16
#define R_AVFX_RING_STROKE_SEG_MIN   8
#define R_AVFX_RING_STROKE_SEG_MAX  64
#define R_AVFX_FAN_N                32
/* One shared safety ceiling for every CPU fan that follows Surface Materials
 * relief.  Density still comes from Q2PX_BspTess_ConformTargetWu(); this bound
 * only caps pathological footprints and must not drift between consumers. */
#define R_AVFX_FAN_MAX_CONFORM_BANDS 16

/* Phase 3j edge mask bits (in r_avfx_overlay_t.edge_mask).  A side
 * face is emitted only when its bit is set; this skips drawing
 * vertical walls between two filled neighbour cells.  Bits map to
 * bucket tangent axes, matching the surface-field support_mask
 * layout. */
#define R_AVFX_OVERLAY_EDGE_U_POS   0x01
#define R_AVFX_OVERLAY_EDGE_U_NEG   0x02
#define R_AVFX_OVERLAY_EDGE_V_POS   0x04
#define R_AVFX_OVERLAY_EDGE_V_NEG   0x08

/* Unit direction vectors in (axis_u, axis_v) space for the fan
 * perimeter points.  CCW from +axis_u when viewed from +normal. */
extern const float r_avfx_overlay_fan_dirs[R_AVFX_FAN_N][2];

typedef struct r_avfx_overlay_s {
    vec3_t      origin;
    vec3_t      normal;     /* unit surface normal */
    vec3_t      axis_u;     /* unit tangent — long axis */
    vec3_t      axis_v;     /* unit tangent — short axis (orthogonal) */
    /* Asymmetric extents — distance from origin along ±axis in each
     * direction.  Spawned symmetrically as `radius` in all four
     * directions, then trimmed by the surface-edge probe so a
     * puddle on a stair edge stops at the edge instead of hanging
     * in the air past the geometry boundary.  When the FAN8 flag is
     * set these fields are still populated (= fan_extents[0/4/2/6])
     * but the renderer uses fan_extents instead. */
    float       extent_u_pos;   /* extent along  +axis_u */
    float       extent_u_neg;   /* extent along  -axis_u */
    float       extent_v_pos;   /* extent along  +axis_v */
    float       extent_v_neg;   /* extent along  -axis_v */
    /* Phase 3h v3 — R_AVFX_FAN_N-direction perimeter radii used
     * when R_AVFX_OVERLAY_FAN8 is set in flags.  Order is CCW from
     * +axis_u: index i is at angle (i * 2π / R_AVFX_FAN_N).  At
     * the current R_AVFX_FAN_N = 32, cardinals are at indices
     * 0 / 8 / 16 / 24. */
    float       fan_extents[R_AVFX_FAN_N];
    color_t     rgba;       /* base colour + alpha */
    uint8_t     kind;       /* r_avfx_overlay_kind_t */
    uint8_t     flags;      /* R_AVFX_OVERLAY_* bits */
    uint8_t     edge_mask;  /* R_AVFX_OVERLAY_EDGE_* — Phase 3j volume sides */
    uint8_t     stroke_segments; /* ring stroke segments; 0 = default */
    float       stroke_width_mul; /* ring stroke width multiplier; 0 = default */
    float       volume_height; /* Phase 3j — wu, used when SNOW_VOLUME set */
    uint32_t    seed;       /* per-overlay seed for shader noise */
    /* Q2PRO-X 1.5 — cached solid-relief source reference, valid only when
     * R_AVFX_OVERLAY_SOLID_CONFORM is set.  Resolved ONCE at spawn on the
     * durable client record (Q2PX_SurfaceTopology_ResolveContainingFace) and
     * copied here on each overlay submit; the renderer NEVER resolves faces in
     * the draw path — it reads these fields.  solid_face = anchor BSP face index
     * (cl.bsp->faces space); solid_group = connected coplanar group id, or -1;
     * solid_gen = topology generation the ref was resolved under (0 =
     * unresolved).  A generation mismatch means "flat, no conform" until the
     * client re-anchors. */
    int32_t     solid_face;
    int32_t     solid_group;
    uint32_t    solid_gen;
} r_avfx_overlay_t;

/* Q2PRO-X AVFX Phase 3h — instanced AVFX card.  Most real snow uses
 * world-oriented axes computed at spawn, while small legacy particle
 * bypasses (foam / puddle dust / splashes) may deliberately submit
 * camera-facing axes to preserve the old soft-sprite silhouette. */
/* TZ 2026-06-20 secondary-air mixing — per-record kind so snow flakes and MIST
 * billows can co-populate the flake pool in ONE frame (snow + mist) without a
 * frame-global billow mode.  Drives the per-instance billow flag packed into the
 * axis_v.w lane (snow = normal flake fragment; billow = procedural smoke). */
typedef enum {
    R_AVFX_AIR_CARD_SNOW        = 0,   /* ordinary / 3D / fractal snow flake */
    R_AVFX_AIR_CARD_MIST_BILLOW = 1,   /* MIST billowing-smoke lobe */
    R_AVFX_AIR_CARD_PARTICLE    = 2,   /* legacy round particle card (foam/dust/splash), never crossed */
} r_avfx_air_card_kind_t;

typedef struct r_avfx_flake_s {
    vec3_t      origin;
    vec3_t      axis_u;     /* unit basis — long axis */
    vec3_t      axis_v;     /* unit basis — short axis (orthogonal) */
    float       half_size;  /* half-extent along both axes (full quad = 2 * half_size) */
    color_t     rgba;       /* base colour + alpha */
    uint32_t    seed;       /* per-flake seed for future tumble / shader noise */
    /* TZ 2026-06-20 — SnowGlobe fractal snowflake atlas tile index for this
     * flake (stable for life).  < 0 = legacy round soft particle.  >= 0 selects
     * an atlas tile when the fractal mode is on; packed into the instance
     * axis_u.w lane and read by the GLS_AVFX_SNOW_INSTANCED fragment shader. */
    float       variant;
    /* TZ 2026-06-20 secondary-air mixing — r_avfx_air_card_kind_t.  Per-record so
     * the renderer packs the billow flag from the flake, not from a frame-global
     * mode; lets snow + mist billows coexist in one frame. */
    uint8_t     kind;
} r_avfx_flake_t;

/* Surface Materials family bits (TZ M2 §4.1). One deep module, one external
 * interface; families contribute bits to requested_family_mask after the
 * global/subsystem/family gates.  Mold contributes only when its master is on
 * and a walls/floors lane is on; Wall runoff contributes on its own master. */
#define SURFMAT_FAMILY_MOLD        1u
#define SURFMAT_FAMILY_WALL_WATER  2u
#define SURFMAT_FAMILY_GREENERY    4u
#define SURFMAT_FAMILY_CRACKS      8u
#define SURFMAT_FAMILY_BRICK      16u
#define SURFMAT_FAMILY_CRAWLERS   32u
/* Drawing / Рисование: the seventh family, composed LAST so a painted mark sits
 * above every other material.  The six bits above keep their exact meaning. */
#define SURFMAT_FAMILY_DRAWING    64u
/* Surface Coverings / Поверхности для пола + стен: the eighth family.  ONE bit
 * carries BOTH user layers — they are two instances of one evaluator, never two
 * families and never a second world pass (ADR 2026-08-11). */
#define SURFMAT_FAMILY_COVERINGS 128u

/* Every family bit that exists.  Historically also the overflow identity of the
 * shader specialization table; that fallback is GONE — the table now evicts an
 * idle slot instead, because compiling unrequested families cost 2.4 s -> 62 s
 * per program on ANGLE.  This mask is only used for range sanitation now. */
#define SURFMAT_FAMILY_ALL       255u

/* One resolved Surface Coverings layer instance.  Everything below the divider
 * is the CPU-resolved Material Recipe: the Material ID itself never reaches the
 * renderer, never enters a shader key and never selects a shader variant — it is
 * resolved once, on the client, into these constants. */
typedef struct {
    qboolean    floors;                 /* master already folded into every lane, */
    qboolean    walls;                  /* so all-false is a guaranteed no-op */
    qboolean    ceilings;
    int         material;               /* 1..128, for diagnostics only */
    int         basis_layer;            /* 0..19 within the Coverings bundle */
    float       alpha;                  /* 0..1 blend over the BSP material */
    float       coverage;               /* 0..1 area of the coverage field */
    float       coverage_softness;      /* 0.01..1 */
    float       scale;                  /* 0.125..8 user multiplier on the recipe */
    float       rotation;               /* radians, -pi..pi */
    float       stretch;                /* 0.25..4 anisotropic stretch */
    float       tint_r, tint_g, tint_b; /* 0..3, 1 = neutral */
    int         distribution;           /* 0..6 */
    float       distribution_scale;     /* 0.125..8 */
    float       distribution_reach;     /* 0..1 */
    float       distribution_softness;  /* 0.01..1 */
    float       distribution_direction; /* radians */
    float       relief;                 /* 0..1 normal/bump strength */
    float       depth;                  /* 0..1 bounded parallax/cavity depth */
    float       cavity;                 /* 0..1 crevice darkening */
    float       roughness;              /* 0..2 private material response */
    int         motion_mode;            /* 0 Off, 1 Drift, 2 Ripple, 3 Swirl, 4 Pulse */
    float       motion_strength;        /* 0..2; exact zero is a no-motion path */
    float       motion_speed;           /* 0..4 */
    float       motion_scale;           /* 0.125..8 */
    float       motion_direction;       /* radians */
    float       motion_turbulence;      /* 0..1 */
    float       phase;                  /* module clock * this layer's speed */
    /* ---- CPU-resolved recipe constants ---- */
    float       recipe_scale_m;         /* world units per basis tile */
    float       recipe_contrast;
    float       recipe_structure_gain;
    float       recipe_breakup;
    int         recipe_category;        /* owner catalog index; diagnostics only */
    int         recipe_motif;           /* 0..23 analytic macro motif */
    float       recipe_motif_scale;
    float       recipe_motif_amount;
    float       recipe_motif_aspect;
    float       recipe_height_gain;
    float       recipe_normal_gain;
    float       recipe_cavity_gain;
    float       recipe_rough_base;
    float       recipe_rough_range;
    float       recipe_anisotropy;
    float       recipe_metalness;
    float       recipe_conductor_strength;
    float       recipe_reflection_strength;
    float       metal_reflection, metal_anisotropy, metal_antialias;
    float       recipe_oxidation;
    float       recipe_palette[4][3];   /* linear RGB stops, dark -> light */
} r_avfx_coverings_layer_t;

/* Q2PRO-X 1.5 AVFX Surface Materials — the compact resolved snapshot the client
 * publishes ONCE per frame at the client->refresh seam. The refresh half and
 * every reflected/wet receiver read THIS (never raw cvars); a receiver cannot
 * resolve cvars, advance time or start a rebuild. Cold OFF (`requested` false) is
 * the zero-work path. `generation` is the client's monotonic publication id.
 * `anim_phase` is the client-integrated flow clock: published per frame but
 * EXCLUDED from all three cache keys and the configuration generation. */
typedef struct {
    qboolean    requested;              /* == (requested_family_mask != 0) */
    uint32_t    requested_family_mask;  /* SURFMAT_FAMILY_* bits after all gates */
    /* --- Mold family --- */
    qboolean    mold_walls;
    qboolean    mold_floors;
    int         mold_variant;           /* 0 Auto, 1..8 fixed Mold appearance profile */
    float       mold_alpha;             /* 0..1 */
    float       mold_coverage;          /* 0..1 */
    float       mold_coverage_softness; /* 0..1 edge softness covered->uncovered */
    float       mold_tint_r;            /* per-channel RGB tint multipliers, 1 = neutral */
    float       mold_tint_g;
    float       mold_tint_b;
    float       mold_scale;             /* 0.25..4 */
    int         mold_wall_distribution; /* 0 uniform, 1 bottom-up */
    float       mold_wall_height;       /* 0..1 */
    float       mold_wall_fade;         /* 0.01..1 */
    /* --- Wall runoff family (walls-only by product definition) --- */
    int         ww_variant;             /* 0 Auto, 1..6 fixed runoff profile */
    float       ww_alpha;               /* 0..1 blend strength */
    float       ww_coverage;            /* 0..1 occupied fraction */
    float       ww_scale;               /* 0.25..4 bead/stream scale */
    float       ww_wetness;             /* 0..1 damp/gloss response */
    float       ww_speed;               /* 0.10..4 flow speed */
    float       ww_trail_length;        /* 0.25..4 trail length */
    float       ww_droplet_balance;     /* 0 droplets .. 1 streams */
    int         ww_distribution;        /* 0 uniform, 1 top-fed */
    float       ww_wall_reach;          /* 0..1 top-fed vertical reach */
    float       ww_wall_fade;           /* 0.01..1 soft boundary width */
    /* --- Greenery family (independent walls/floors lanes) --- */
    qboolean    greenery_walls;
    qboolean    greenery_floors;
    int         greenery_variant;       /* 0 Auto, 1..6 fixed growth profile */
    float       greenery_alpha;         /* 0..1 blend strength */
    float       greenery_coverage;      /* 0..1 occupied fraction */
    float       greenery_coverage_softness; /* 0..1 island-edge softness */
    float       greenery_scale;         /* 0.25..4 world-space feature scale */
    float       greenery_thickness;     /* 0..1 bounded micro-relief strength */
    float       greenery_damp_bias;     /* 0..1 preference for low/damp loci */
    float       greenery_foliage_motion;/* 0..2 leaf-tip motion; moss/lichen stay fixed */
    float       greenery_tint_r;        /* 0..3 per-channel multipliers, 1 = neutral */
    float       greenery_tint_g;
    float       greenery_tint_b;
    int         greenery_wall_distribution; /* 0 uniform, 1 natural growth band */
    float       greenery_wall_height;   /* 0..1 wall band reach */
    float       greenery_wall_fade;     /* 0.01..1 soft irregular boundary */
    /* --- Cracks family (independent walls/floors lanes) --- */
    qboolean    cracks_walls;
    qboolean    cracks_floors;
    int         cracks_variant;         /* 0 Auto, 1..6 fixed damage profile */
    float       cracks_alpha;           /* 0..1 overall material blend */
    float       cracks_density;         /* 0..1 sparse system probability */
    float       cracks_scale;           /* 0.25..4 world feature scale */
    float       cracks_width;           /* 0..2 width around the same centreline */
    float       cracks_depth;           /* 0..1 bounded cavity/micro-height */
    float       cracks_branching;       /* 0..1 secondary-branch probability */
    float       cracks_chipping;        /* 0..1 broken rim / spall amount */
    float       cracks_edge_softness;   /* 0..1 finite rim anti-alias */
    float       cracks_cavity_darkness; /* 0..1 cavity-only darkening */
    int         cracks_wall_distribution;  /* 0 uniform, 1 bottom-up band */
    float       cracks_wall_height;     /* 0..1 wall band reach */
    float       cracks_wall_fade;       /* 0.01..1 soft irregular boundary */
    /* --- Brick family (independent walls/floors lanes) --- */
    qboolean    brick_walls;
    qboolean    brick_floors;
    int         brick_variant;          /* 0 Auto, 1..6 fixed masonry profile */
    float       brick_alpha;            /* 0..1 overall material blend */
    float       brick_coverage;         /* 0..1 broad coated area */
    float       brick_coverage_softness;/* 0.01..1 organic patch-edge feather */
    float       brick_scale;            /* 0.25..4 brick/course world scale */
    float       brick_relief;           /* 0..1 height/normal/parallax strength */
    float       brick_mortar_width;     /* 0..1 normalized joint width */
    float       brick_mortar_depth;     /* 0..1 joint recession within relief */
    float       brick_irregularity;     /* 0..1 stable course/edge variation */
    float       brick_chipping;         /* 0..1 stable corner/face damage */
    float       brick_color_variation;  /* 0..1 restrained per-brick variation */
    float       brick_tint_r;           /* 0..3 RGB multipliers, 1 = neutral */
    float       brick_tint_g;
    float       brick_tint_b;
    int         brick_wall_distribution;/* 0 uniform, 1 bottom-up broad band */
    float       brick_wall_height;      /* 0..1 wall band reach */
    float       brick_geometry;      /* 0..1 real geometric relief (tessellation) */
    float       brick_wall_fade;        /* 0.01..1 wall-band boundary softness */
    /* --- Crawlers family (independent walls/floors lanes) --- */
    qboolean    crawlers_walls;
    qboolean    crawlers_floors;
    int         crawlers_variant;       /* 0 Auto, 1 Random, 2..10 fixed species */
    float       crawlers_alpha;         /* 0..1 final overlay opacity */
    float       crawlers_density;       /* 0..1 stable route occupancy */
    float       crawlers_scale;         /* 0.25..4 physical crawler size */
    float       crawlers_speed;         /* 0..3 travel speed; 0 freezes positions */
    float       crawlers_route_wander;  /* 0..1 route curvature/direction variation */
    float       crawlers_gait_motion;   /* 0..1 leg/body gait amplitude */
    float       crawlers_clustering;    /* 0..1 stable local grouping bias */
    float       crawlers_tint_r;        /* 0..3 RGB multipliers, 1 = neutral */
    float       crawlers_tint_g;
    float       crawlers_tint_b;
    int         crawlers_wall_distribution; /* 0 uniform, 1 bottom-up band */
    float       crawlers_wall_height;   /* 0..1 bottom-up wall reach */
    float       crawlers_wall_fade;     /* 0.01..1 soft noisy wall-band boundary */
    float       crawlers_color_variation; /* 0..1 per-creature colour spread */
    float       crawlers_size_variation;  /* 0..1 per-creature size spread */
    float       crawlers_population;      /* 1..100 peak count multiplier */
    float       crawlers_contrast;        /* 0..1 how hard they read on any surface */
    qboolean    crawlers_audio_hiss;      /* tongue-flick positional hiss, default off */
    float       crawlers_audio_hiss_volume; /* 0..1 before global AVFX gain */
    qboolean    crawlers_audio_flies;     /* positional corpse-fly buzzing, default off */
    float       crawlers_audio_flies_volume; /* 0..1 before global AVFX gain */
    qboolean    crawlers_contact_lava;
    qboolean    crawlers_contact_meteors;
    qboolean    crawlers_contact_lightning;
    qboolean    crawlers_contact_weapons;
    /* --- Drawing family --- */
    qboolean    drawing_walls;          /* walls and ceilings lane */
    qboolean    drawing_floors;         /* floors and upward slopes lane */
    /* A ceiling is INACTIVE for every accepted family, so Drawing gets its own
     * lane for it rather than a class it would have to share with them. */
    qboolean    drawing_ceilings;
    /* ONE immutable document revision for the whole frame.  Main view, mirrors,
     * puddles and BSP water all read this exact value; a reflected draw can
     * never advance it, start an autosave or change page residency. */
    uint32_t    drawing_revision;
    /* --- Surface Coverings family: TWO independent layer instances ---
     * [0] = Floor Surface Layer, [1] = Wall Surface Layer.  The names select the
     * catalog and the defaults, never the receiver: each instance carries its own
     * floors/walls/ceilings lanes.  `coverings_order` swaps ONLY these two
     * relative to each other and is a uniform, never a shader variant. */
    r_avfx_coverings_layer_t coverings[2];
    int         coverings_order;        /* 0 = Floor below Wall, 1 = Wall below Floor */
    /* --- shared --- */
    int         quality;                /* 0..3 */
    int         seed;                   /* 0..16777215, mixed with per-group seed */
    float       distance;               /* 512..16384 */
    float       anim_phase;             /* Wall-runoff/Greenery flow clock (NOT in any key) */
    /* Crawlers own a SEPARATE integrated phase: the flow clock above is scaled by
     * Wall-runoff speed, so reusing it would make disabling or retuning runoff
     * change how insects walk.  Advanced by the same one client-frame publisher,
     * excluded from every cache key and from the configuration generation. */
    float       crawler_phase;
    int         debug;                  /* 0..35 diagnostic (Crawlers own 30..35) */
    uint32_t    eligibility_key;
    uint32_t    uniform_key;
    uint32_t    resource_key;
    uint32_t    generation;
} r_avfx_surface_materials_t;

/* Client publishes the resolved snapshot; refresh stores it for the frame. */
void R_AvfxSurfaceMaterials_Publish(const r_avfx_surface_materials_t *snap);

/* ------------------------------------------------------------------------
 * AVFX Surface Drawing — derived sparse raster pages.
 *
 * The VECTOR document is authoritative and lives entirely in the client
 * module.  What crosses to the renderer is this derived, disposable image:
 * a contiguous block of fixed-size pages per painted face, plus one record
 * per face saying where that block starts.  Nothing here is a source of
 * truth — losing it costs a re-rasterization, never user content.
 *
 * A page covers Q2DR_PAGE_WORLD world units of the face's canonical plane
 * basis at Q2DR_PAGE_DIM texels, so a stroke has ONE physical thickness and
 * simply looks smaller at distance.  Colour is PREMULTIPLIED so mip
 * filtering and the final composite cannot bleed a halo. */
#define Q2DR_PAGE_DIM     64        /* texels per page edge */
#define Q2DR_PAGE_WORLD   64.0f     /* world units per page edge */
#define Q2DR_PAGE_GUTTER  2         /* padded texels kept on every side */
#define Q2DR_MAX_TILES    1023      /* per axis, so (u,v) pack exactly in a float */

typedef struct {
    int32_t base_layer;     /* first atlas layer of this face's block, -1 = unpainted */
    int32_t tiles_u;        /* block extent in pages */
    int32_t tiles_v;
    int32_t origin_u;       /* signed tile coordinate of the block's first page */
    int32_t origin_v;
    /* The animated bundle, in the SAME array texture.  -1 means this face has
     * no tagged ink, which is every face of every document saved so far.
     *
     * ITS GRID BELONGS TO THE WHOLE COPLANAR SURFACE, not to this face: the
     * deformation displaces the LOOKUP, so a pixel near a seam reads ink that
     * lives on the neighbouring face.  While each face owned its own animated
     * block, that read fell outside the block and came back empty - measured
     * on the PO's flag as 7.0% of its texels over one period, which is exactly
     * the slits he reported.  Every face of one surface therefore points at
     * ONE shared block, addressed in absolute tile coordinates:
     *   pair = aux_layer + 2 * ((tile_v - aux_origin_v) * aux_tiles_u
     *                         + (tile_u - aux_origin_u))
     * with [animated ink, underlay] in that order. */
    int32_t aux_layer;
    int32_t aux_tiles_u;    /* the SURFACE grid, not this face's */
    int32_t aux_tiles_v;
    int32_t aux_origin_u;
    int32_t aux_origin_v;
    int32_t effect_index;   /* into the published effect table, -1 = none */
} r_avfx_drawing_face_t;

/* One effect group as the renderer needs it.  Presentation only: the document
 * is authoritative and this is derived, exactly like the pages themselves. */
typedef struct {
    uint32_t flags;         /* blink = 1, deform = 2 */
    float    blink_hz;
    float    blink_depth;
    float    deform_hz;
    float    deform_wu;
    uint32_t phase_seed;
} r_avfx_drawing_effect_t;

typedef struct {
    uint32_t revision;          /* the document revision these pages were built from */
    /* Live preview: the sequence advances for every in-flight re-raster of the
     * ACTIVE stroke (the document revision must not move - it is undo/save
     * identity).  While `layout_key` is unchanged the renderer may update only
     * the `dirty` layers with sub-image writes; `num_dirty` < 0 demands a full
     * update. */
    uint32_t preview_seq;
    uint32_t layout_key;
    int      num_dirty;
    const int32_t *dirty;
    int      num_faces;         /* == bsp->numfaces; index by BSP face id */
    const r_avfx_drawing_face_t *faces;
    int      num_layers;        /* total pages in `pixels` */
    const uint8_t *pixels;      /* num_layers * DIM * DIM * 4, premultiplied RGBA */
    /* Effect table.  Empty for every static document, and then the whole
     * animated path costs one comparison and an early out. */
    int      num_effects;
    const r_avfx_drawing_effect_t *effects;
    /* The presentation clock, in seconds.  The CLIENT owns it and publishes it
     * once per client frame; the renderer latches it once per 3D frame before
     * the world draw and does not move it again until every direct and
     * reflected receiver has finished, so a mirror can never show a different
     * phase from the direct view.  It is presentation-only: it is in no cache
     * key, no revision and no saved document. */
    float    anim_time;
} r_avfx_drawing_pages_t;

/* Publish a COMPLETE derived generation.  The renderer either keeps the last
 * complete revision or swaps to this one; a receiver never sees a mixture.
 * Passing NULL publishes "no pages", which is the zero-work state. */
void R_AvfxSurfaceDrawing_Publish(const r_avfx_drawing_pages_t *pages);

/* Renderer-side read-outs for the on-demand Drawing info command. */
int  R_AvfxSurfaceDrawing_ResidentLayers(void);
void R_AvfxSurfaceDrawing_AnimationInfo(int *effects, int *fx_base, float *now);
void R_AvfxSurfaceDrawing_UploadInfo(unsigned *us, int *layers);
int  R_AvfxSurfaceDrawing_MaxResidentLayers(void);
void R_AvfxSurfaceDrawing_FaceState(int bsp_face, int *out_class, bool *out_armed);
uint32_t R_AvfxSurfaceDrawing_ResidentRevision(void);
bool R_AvfxSurfaceMaterials_DrawArmed(void);

/* ---------------------------------------------------------------------------
 * Q2PRO-X 1.5 AVFX Surface Volumes — volumetric steam and smoke.
 *
 * A SEPARATE late translucent pass, NOT a Surface Materials family bit and not
 * a world-shader permutation.  The client owns the preset-bound `.q2sv`
 * document, the editor and the immutable resolved snapshot; the renderer owns
 * candidate lobes, the volume noise, the GPU buffers, one production program
 * and the draw.  The seam below is the whole contract between them.
 *
 * `Publish` is a CHEAP FRAME SEAM: it stores the immutable pointer/generation
 * and the scalars, and it may schedule the named preparation.  It may not do
 * file I/O, parse or hash a sidecar, scan BSP/topology, generate candidates or
 * noise, allocate or upload GL objects, query/create/link a program, or wait
 * for a worker.  `tools/check_avfx_surface_volumes_contract.py` enforces this
 * statically and its controlled-RED twin proves the enforcement.
 * ------------------------------------------------------------------------- */

/* Emission direction modes (stored in the document; never inferred). */
typedef enum {
    R_AVFX_SV_DIR_UP = 0,     /* world buoyancy */
    R_AVFX_SV_DIR_NORMAL,     /* push away from the marked face */
    R_AVFX_SV_DIR_MIXED,      /* normal push bending toward world up (default) */
} r_avfx_sv_direction_t;

/* One authored source point of a region, already resolved to world space by the
 * client from (bsp face, face-local u, v).  Regions own a contiguous run of
 * these in the snapshot's shared pool. */
typedef struct {
    vec3_t origin;      /* world position on the marked surface */
    vec3_t normal;      /* effective face normal at that point (unit) */
    float  radius;      /* authored source radius, world units */
    float  clearance;   /* free distance along the emission direction, world
                         * units, resolved once per generation from BSP
                         * topology.  Caps the plume so it does not push a lobe
                         * through an ordinary ceiling; never a per-frame trace. */
    bool   sky_exit;    /* the limiting BSP hit was physical sky: clearance is
                         * deliberately open and the renderer uses its existing
                         * sky stencil to split the same lobe set */
} r_avfx_sv_source_t;

/* One region as the renderer consumes it.  Every field is already clamped by
 * the single client-side clamp; the renderer never re-interprets a raw cvar or
 * a stored document value. */
typedef struct {
    int    first_source;   /* index into r_avfx_surface_volumes_t::sources */
    int    num_sources;
    int    direction;      /* r_avfx_sv_direction_t */
    uint32_t seed;         /* deterministic, non-zero */
    vec3_t mins, maxs;     /* world AABB of the emitted volume (culling) */
    int    cluster;        /* PVS cluster of the region centre, -1 if none */
    int    area;           /* BSP area of the region centre, -1 if none */
    float  color[3];
    float  intensity, density, opacity;
    float  size, size_variation, source_width, edge_softness;
    float  plume_height, lifetime, rise_speed;
    float  normal_push, buoyancy_blend, drift_speed, drift_angle;
    float  turbulence_amount, turbulence_scale, turbulence_speed;
    float  spread, dissipation, lighting_response;
} r_avfx_sv_region_t;

/* The immutable resolved generation.  The arrays are owned by the client and
 * stay alive until it publishes a DIFFERENT generation, so the renderer may
 * keep the pointers for the whole life of that generation. */
typedef struct {
    bool     requested;          /* master on AND cl_avfx on AND a non-empty doc */
    bool     has_sky_exit;       /* cached OR of immutable source sky_exit bits;
                                  * no renderer scan/trace in the keepalive */
    int      quality;            /* 0..3 Low/Balanced/High/Ultra */
    float    gpu_budget_ms;      /* legacy name: per-shape density, not GPU time */
    int      max_lobes;          /* 64 .. 8192, PER region; never shared */
    int      lod;                /* 0 = off (every figure visible), 1..3 = only
                                  * figures within a growing distance; a WHOLE
                                  * figure fades at its cutoff, never a part */
    int      debug;              /* session-only visualization, 0 by default */

    uint32_t generation;         /* STRUCTURAL: bumps when the region/source
                                  * arrays themselves change (points, regions,
                                  * seed, direction) — the candidate rebuild key */
    uint32_t params_generation;  /* SCALAR: bumps when only the per-region
                                  * values changed in place; the renderer
                                  * refreshes one small texture and nothing
                                  * else — no candidates, no preparation */
    uint32_t identity_key;       /* mod + map + bsp checksum + sidecar hash */
    uint32_t bsp_checksum;       /* exact current-map checksum */
    uint32_t sidecar_generation; /* validated `.q2sv` generation id, 0 = none */

    int      num_regions;
    const r_avfx_sv_region_t *regions;
    int      num_sources;
    const r_avfx_sv_source_t *sources;

    /* The key light, resolved once per client frame from the SAME accepted
     * celestial owner the rest of AVFX uses, so a volume is lit by the sun or
     * moon that lights the world it stands in.  `light_active` 0 means no
     * celestial owner is running and only `ambient` shades the body — the pass
     * never invents a light of its own. */
    float    light_dir[3];
    float    light_color[3];
    float    light_active;
    float    ambient;

    /* Presentation clock, seconds.  Client-owned, published once per client
     * frame; it is in NO cache key, no shader source and no saved document. */
    float    anim_time;
} r_avfx_surface_volumes_t;

/* Publish a COMPLETE generation, or NULL / `requested=false` for the zero-work
 * state (no document, no noise, no buffers, no program, no draw). */
void R_AvfxSurfaceVolumes_Publish(const r_avfx_surface_volumes_t *snap);

/* ==========================================================================
 * Q2PRO-X 1.6 — AVFX Player Contact Effects (PCE-1)
 *
 * The renderer half of the layer.  The client owns every persistent lifetime;
 * everything below is a ONE-FRAME submission that the renderer reads and never
 * writes back.  A frame with all counts zero is the exact zero-work state: no
 * bind, no upload, no draw, no program keepalive.
 * ========================================================================== */

#define R_AVFX_CONTACT_MAX_PARTICLES     2048
#define R_AVFX_CONTACT_MAX_STAINS        1024
#define R_AVFX_CONTACT_MAX_DECALS        1536
#define R_AVFX_CONTACT_MAX_WOUNDS         256
#define R_AVFX_CONTACT_MAX_VAPOR          512
/* A single wound may clip at most this many mesh triangles (TZ 6.1). */
#define R_AVFX_CONTACT_WOUND_FRAGMENTS     24

typedef enum {
    R_AVFX_CONTACT_PARTICLE_BLOOD = 0,
    R_AVFX_CONTACT_PARTICLE_VAPOR,
    R_AVFX_CONTACT_PARTICLE_DEBRIS
} r_avfx_contact_particle_kind_t;

/* Factory decal styles (TZ 7).  One per accepted weapon plus generic. */
typedef enum {
    R_AVFX_CONTACT_DECAL_PUNCTURE = 0,  /* machinegun: single ballistic chip  */
    R_AVFX_CONTACT_DECAL_CLUSTER,       /* ONE shotgun pellet hole            */
    R_AVFX_CONTACT_DECAL_CLUSTER_HEAVY, /* ONE super shotgun pellet, heavier  */
    R_AVFX_CONTACT_DECAL_PLASMA,        /* blaster: hot char with cooling rim */
    R_AVFX_CONTACT_DECAL_PLASMA_POCK,   /* hyperblaster: smaller repeats      */
    R_AVFX_CONTACT_DECAL_RAIL_GROOVE,   /* railgun: elongated entry burn      */
    R_AVFX_CONTACT_DECAL_BLAST_SOOT,    /* grenades: radial soot and chips    */
    R_AVFX_CONTACT_DECAL_SCORCH,        /* rocket: broad directional scorch   */
    R_AVFX_CONTACT_DECAL_ENERGY_SCORCH, /* BFG: energy scorch plus residue    */
    R_AVFX_CONTACT_DECAL_COUNT
} r_avfx_contact_decal_style_t;

typedef enum {
    R_AVFX_CONTACT_VAPOR_RESIDUE = 0,
    R_AVFX_CONTACT_VAPOR_SMOKE,
    R_AVFX_CONTACT_VAPOR_HAZE
} r_avfx_contact_vapor_kind_t;

/* One resolved anchor of a wound on an alias mesh.  Resolved ONCE on the
 * client against the registered model cache (stable between
 * R_BeginRegistration / R_EndRegistration, so no per-frame refresh state is
 * touched — Hard Rule #31), then replayed every frame against the currently
 * interpolated mesh so the mark follows the animation. */
typedef struct {
    bool     md5;                       /* anchored on the skeletal mesh    */
    int      mesh_index;
    int      tri_index;                 /* first fragment triangle          */
    float    bary[3];                   /* barycentric anchor on it         */
    vec3_t   local_point;
    vec3_t   local_normal;
    int      fragment_count;
    int      fragments[R_AVFX_CONTACT_WOUND_FRAGMENTS];
} r_avfx_mesh_anchor_t;

typedef struct {
    vec3_t   origin;
    vec3_t   prev_origin;
    float    size;
    float    fade;
    uint32_t seed;
    uint8_t  satellites;
    uint8_t  kind;              /* r_avfx_contact_particle_kind_t */
} r_avfx_contact_particle_t;

typedef struct {
    vec3_t   origin;
    vec3_t   normal;
    vec3_t   axis_u;
    vec3_t   axis_v;
    float    fan_extents[R_AVFX_FAN_N];
    color_t  rgba;
    uint32_t seed;
    bool     water_conform;     /* animated BSP water surface */
    bool     wet;               /* puddle or water receiver   */
    bool     reflection_owner;  /* blood owns reflection only on solid */
    uint8_t  receiver_kind;     /* q2px_stain_receiver_kind_t */
    int      solid_face;
    int      solid_group;
    uint32_t solid_gen;
    uint8_t  drip_count;
    vec3_t   drip[8];
} r_avfx_contact_stain_t;

typedef struct {
    vec3_t   origin;
    vec3_t   normal;
    vec3_t   axis_u;
    vec3_t   axis_v;
    float    fan_extents[R_AVFX_FAN_N];
    float    size;
    float    alpha;
    float    wetness;
    float    roughness;
    float    obliqueness;       /* 0 normal hit .. 1 grazing damage ray */
    uint32_t seed;
    uint8_t  style;             /* r_avfx_contact_decal_style_t */
    uint8_t  merged;
    /* Render-local Surface Materials attachment copied from the resolved
     * client receiver.  It is not network or demo protocol state. */
    bool     water_conform;
    bool     underwater;       /* rigid receiver: blend before alpha water */
    int      solid_face;
    int      solid_group;
    uint32_t solid_gen;
} r_avfx_contact_decal_t;

typedef struct {
    int       entity_number;
    qhandle_t model;
    int       frame;
    int       oldframe;
    float     backlerp;
    vec3_t    origin;
    vec3_t    angles;
    r_avfx_mesh_anchor_t anchor;
    bool      anchored;         /* resolver succeeded; false = never drawn   */
    float     size;
    float     age;              /* 0..1 */
    color_t   rgba;
    uint32_t  seed;
} r_avfx_contact_wound_t;

typedef struct {
    vec3_t   origin;
    float    size;
    float    alpha;
    float    age;
    uint32_t seed;
    uint8_t  kind;              /* r_avfx_contact_vapor_kind_t */
} r_avfx_contact_vapor_t;

typedef struct {
    color_t  blood;             /* user-controlled blood RGB + base alpha */
    float    blood_scene_reflection_strength;
    float    blood_scene_reflection_quality;
    float    blood_reflection_distort;
    float    blood_reflection_distort_speed;

    int      particle_count;
    int      stain_count;
    int      decal_count;
    int      wound_count;
    int      vapor_count;

    r_avfx_contact_particle_t particles[R_AVFX_CONTACT_MAX_PARTICLES];
    r_avfx_contact_stain_t    stains[R_AVFX_CONTACT_MAX_STAINS];
    r_avfx_contact_decal_t    decals[R_AVFX_CONTACT_MAX_DECALS];
    r_avfx_contact_wound_t    wounds[R_AVFX_CONTACT_MAX_WOUNDS];
    r_avfx_contact_vapor_t    vapor[R_AVFX_CONTACT_MAX_VAPOR];
} r_avfx_contact_frame_t;

/* Publish this frame's submission.  NULL or all-zero counts is the zero-work
 * state.  The renderer copies what it needs and never mutates client state. */
void R_AvfxContact_Publish(const r_avfx_contact_frame_t *frame);

/* Drop every renderer-side contact resource and counter. */
void R_AvfxContact_Reset(void);

/* Renderer-only counters for `avfx_contact_info`.  Prints nothing while the
 * layer is idle. */
void R_AvfxContact_Info(void);

/* Resolve one wound anchor against the registered model cache.  Client-safe:
 * it reads only registration-stable model data. */
bool R_AvfxContact_ResolveMeshAnchor(qhandle_t model, int frame,
                                     const vec3_t local_point,
                                     int max_fragments,
                                     r_avfx_mesh_anchor_t *out);

/* True when the backend can run the optional heat-shimmer variant AND its
 * program is already prewarmed.  False is a clean no-op, never a fallback that
 * changes the rest of the effect. */
bool R_AvfxContact_HeatHazeSupported(void);

/* The Factory decal style and base size for one contact weapon id. */
int   R_AvfxContact_DecalStyleForWeapon(int contact_weapon);
float R_AvfxContact_DecalBaseSize(int style);

/* The known base-monster death-frame table, keyed by EXACT model path
 * (TZ 6.4 evidence 3).  False when the model is not in the table. */
bool R_AvfxContact_MonsterDeathFrames(const char *model_path,
                                      int *first, int *last);

/* Client persistence fence for the current exact published renderer request.
 * RESIDENT requires generation/identity/params plus its effective cap/quality;
 * a control rebuild still pending can therefore never acknowledge the row.
 * Context or structural build failure is terminal for the requested identity.
 * Scalar texture failures remain PENDING so a newer params generation can
 * retry without discarding the old resident draw. */
typedef enum {
    R_AVFX_SV_GENERATION_PENDING = 0,
    R_AVFX_SV_GENERATION_RESIDENT,
    R_AVFX_SV_GENERATION_FAILED
} r_avfx_sv_generation_status_t;
r_avfx_sv_generation_status_t
R_AvfxSurfaceVolumes_GenerationStatus(uint32_t generation,
                                      uint32_t identity_key,
                                      uint32_t params_generation);

/* Renderer-side read-outs consumed only by `avfx_surface_volumes_info`.  They
 * cost nothing until that command is invoked. */
typedef struct {
    int      backend_es;             /* 1 = GLES/ANGLE header, 0 = desktop 330 */
    int      program;                /* linked production program id, 0 = none */
    int      from_binary;            /* program came from the warm binary cache */
    int      noise_tex;              /* volume noise texture id, 0 = none */
    int      noise_dim;              /* measured noise resolution */
    int      lobe_tex;               /* static lobe-record texture id */
    int      index_vbo;              /* per-frame visible-index buffer */
    uint32_t resident_generation;    /* snapshot generation the resources match */
    uint32_t resident_identity;      /* identity key the resources match */
    int      total_lobes;            /* candidates built for this generation */
    int      candidate_regions;
    int      visible_regions;        /* last drawn frame */
    int      starved_regions;        /* eligible visible regions whose final
                                        take was 0 — must settle to 0, or the
                                        common budget scale is starving a
                                        suffix of the placement list */
    int      visible_lobes;
    float    projected_pixels;       /* estimated covered pixels, last frame */
    int      draw_calls;             /* last drawn frame */
    unsigned upload_bytes;           /* last frame index upload */
    unsigned cpu_us;                 /* last frame CPU select/sort */
    unsigned gpu_us;                 /* last READY async timer result */
    unsigned timer_results;          /* completed GPU timings; 0 = deterministic
                                      * projected-pixel budget only */
    int      cull_frustum;           /* regions rejected last frame, by reason */
    int      cull_pvs;
    int      cull_area;
    int      cull_budget;
    unsigned frames_drawn;           /* frames this generation actually drew */
    int      peak_visible_lobes;     /* most lobes ever drawn in one frame */
    unsigned secondary_draws;        /* reflection draws this frame */
    unsigned secondary_steps;        /* sum of uniform ray steps */
    unsigned secondary_lobes;        /* full spatial population submitted */
    unsigned capture_scissor_tests;  /* capture regions tested this frame */
    int      cull_scissor;            /* proven outside receiver rectangle */
    int      cull_capture_clip;       /* wholly outside oblique near plane */
    unsigned capture_candidate_lobes; /* accepted k<take before lossless cull */
    unsigned capture_submitted_lobes; /* actually submitted after source cull */
    unsigned capture_source_tests;    /* unique source groups projected */
    unsigned capture_source_rejects;  /* unique groups proven outside */
    unsigned capture_lobes_rejected;  /* mapped lobes omitted, never backfilled */
    unsigned capture_empty_draws;     /* candidate passes reduced to zero */
    int      sky_exit_sources;        /* resident immutable physical-sky exits */
    unsigned direct_sky_draws;        /* submitted early halves, generation total */
    unsigned sky_gate_calls, sky_gate_wanted, sky_gate_target,
             sky_gate_alive, sky_gate_fwdvis, sky_gate_nosubmit;
    unsigned msky_gate_calls, msky_gate_wanted, msky_gate_target,
             msky_gate_alive, msky_gate_nosubmit;
    unsigned direct_world_draws;      /* paired late halves, generation total */
    unsigned mirror_sky_draws;        /* submitted capture early halves */
    unsigned mirror_world_draws;      /* paired capture late halves */
    unsigned direct_split_selections; /* one per successful direct pair */
    unsigned direct_split_uploads;    /* must equal selections, never halves */
    unsigned mirror_split_selections; /* one per successful capture pair */
    unsigned mirror_split_uploads;    /* must equal selections, never halves */
    unsigned sky_pair_mismatches;     /* stale/unpaired split tickets; must be 0 */
    unsigned prepare_requests;
    unsigned prepares_run;
    unsigned retries_blocked;        /* latched failures that did NOT retry */
    bool     draw_armed;
    const char *not_armed_reason;    /* bounded, never NULL when !draw_armed */
    const char *fail_reason;         /* latched failure, or NULL */
} r_avfx_sv_info_t;
void R_AvfxSurfaceVolumes_Info(r_avfx_sv_info_t *out);

/* Independent-population storage.  `max_lobes` is a PER-region control; this
 * reports how many enabled non-empty regions fit without ever sharing it. */
int R_AvfxSurfaceVolumes_MaxIndependentRegions(int quality, int max_lobes);

/* Per-region renderer read-out for deterministic allocation/visual-invariance
 * fixtures.  This is observational only: it never participates in drawing. */
typedef struct {
    uint32_t seed;
    uint64_t candidate_hash;       /* local lobe records; excludes pool offset */
    int      candidate_lobes;
    bool     first_frame_sampled;
    int      first_drawn_lobes;
    float    first_optical_weight;
    float    first_lod_fade;
    int      drawn_lobes;
    float    optical_weight;
    float    lod_fade;
} r_avfx_sv_region_info_t;
bool R_AvfxSurfaceVolumes_RegionInfo(int snap_index,
                                     r_avfx_sv_region_info_t *out);

/* Client-only AVFX wildlife bridge.  Contacts alter only decorative local
 * creatures; they never send damage, score or hit state to a server.  Both
 * directions are bounded queues owned by the deep Surface Materials module. */
typedef enum {
    Q2PX_WILDLIFE_CONTACT_WEAPON = 0,
    Q2PX_WILDLIFE_CONTACT_LAVA,
    Q2PX_WILDLIFE_CONTACT_METEOR,
    Q2PX_WILDLIFE_CONTACT_LIGHTNING,
} q2px_wildlife_contact_kind_t;

enum {
    Q2PX_WILDLIFE_EFFECT_NONE       = 0,
    Q2PX_WILDLIFE_EFFECT_SCORCH     = 1u << 0,
    Q2PX_WILDLIFE_EFFECT_PULVERIZE  = 1u << 1,
    Q2PX_WILDLIFE_EFFECT_VAPORIZE   = 1u << 2,
    /* Spherical Quake II radius damage.  `strength` is base damage / 50;
     * refresh applies the stock (damage - 0.5 * distance) falloff. */
    Q2PX_WILDLIFE_EFFECT_RADIUS_DAMAGE = 1u << 3,
};

typedef enum {
    Q2PX_WILDLIFE_EVENT_HISS = 0,
    Q2PX_WILDLIFE_EVENT_FLY_BUZZ,
    Q2PX_WILDLIFE_EVENT_DEATH,
    Q2PX_WILDLIFE_EVENT_SCORCH,
    Q2PX_WILDLIFE_EVENT_VAPORIZE,
    /* Q2PRO-X 1.5: one bounded event per ACCEPTED local-SP Snake bite, emitted
     * at the same head anchor the authoritative damage used.  It reuses this
     * existing queue and the existing Wildlife audio controls; it adds no new
     * playback route, no new shader family and no new pool. */
    Q2PX_WILDLIFE_EVENT_SNAKE_STRIKE,
    /* A NON-FATAL wound on a Snake from the authoritative side.  It exists so a
     * monster's hit bleeds exactly like the player's does: the player's shot
     * reaches the blood through the wildlife contact path, and without this the
     * outcome path drew particles only. */
    Q2PX_WILDLIFE_EVENT_SNAKE_WOUND,
} q2px_wildlife_event_kind_t;

typedef struct {
    q2px_wildlife_event_kind_t kind;
    vec3_t origin;
    vec3_t normal;
    uint32_t identity;
    float strength;
} r_avfx_wildlife_event_t;

void R_AvfxSurfaceMaterials_WildlifeContact(q2px_wildlife_contact_kind_t kind,
                                            const vec3_t start,
                                            const vec3_t end,
                                            float radius, float strength,
                                            uint32_t effects);
bool R_AvfxSurfaceMaterials_PopWildlifeEvent(r_avfx_wildlife_event_t *out);

/* One bounded world-space publication seam for geometric Snake contact with
 * other local AVFX surface systems.  It is produced by the Snake simulation,
 * copied once by the client on the following frame, and never exposes private
 * route objects.  All eight rendered centreline points are published: this is
 * the minimum honest shape needed for curved water wakes and local left/right
 * grass parting along the complete body. */
#define R_AVFX_SNAKE_CONTACT_POINTS 8
typedef struct {
    vec3_t point[R_AVFX_SNAKE_CONTACT_POINTS];
    vec3_t normal;
    vec2_t velocity_xy;
    float  radius;
    float  speed;
    uint32_t identity;
} r_avfx_snake_surface_contact_t;

int R_AvfxSurfaceMaterials_CopySnakeSurfaceContacts(
    r_avfx_snake_surface_contact_t *out, int capacity);

/* ---------------------------------------------------------------------------
 * Q2PRO-X 1.5 — local-SP Snake combat candidate seam.
 *
 * This is a SECOND, deliberately separate snapshot.  The accepted
 * `r_avfx_snake_surface_contact_t` above is published inside the instance
 * builder AFTER the distance gate and `GL_CullSphere`, and `Draw` runs once per
 * 3D view (direct, mirror, water reflection) — so its content and its length
 * depend on which view ran last.  That is exactly right for wakes and grass and
 * exactly wrong for gameplay: looking away from an engaged Snake must not end
 * its encounter, and a mirror must not reorder the combat set.
 *
 * So combat is serviced by ONE synchronous deep call which the client makes at
 * the Service Epoch cadence.  It reads only living route state — never `glr`,
 * never the view matrix, never a cull result — and it is therefore safe to call
 * from client world-build code (Hard Rule #31: no refresh per-frame state).
 * Already-Engaged identities are pinned into the subset BEFORE new nearest
 * candidates, so a newly visible Snake cannot evict a nearer active encounter.
 *
 * The eight body points below are renderer-internal EVIDENCE.  They are not the
 * wire format: the client/game seam carries one compact Combat Pose per
 * identity (see inc/common/q2prox_snake_combat.h).
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t identity;          /* stable Visual Snake identity */
    uint32_t topology_generation;
    vec3_t   point[R_AVFX_SNAKE_CONTACT_POINTS];
    vec3_t   normal;            /* support normal under the head */
    vec3_t   forward;           /* unit travel direction, z == 0 */
    float    speed;             /* world units per second */
    float    radius;            /* body radius, world units */
    float    half_length;       /* body half length, world units */
    uint32_t route_state;       /* Q2PX_SNAKE_ROUTE_* */
    float    distance2;         /* squared distance to the supplied player origin */
} r_avfx_snake_combat_candidate_t;

typedef struct {
    bool     enabled;           /* every combat gate is open on the client side */
    int      max_engaged;       /* runtime budget, 1..Q2PX_SNAKE_COMBAT_MAX */
    vec3_t   player_origin;     /* the ACTUAL local player origin, not the camera */
    float    admit_radius;      /* widest acquisition zone plus a margin, wu */
    int      engaged_count;     /* identities already Engaged, pinned first */
    uint32_t engaged_identity[Q2PX_SNAKE_COMBAT_MAX];
    /* Interest points from the authoritative side (nearby monster centres).  A
     * route is admitted on its distance to the NEARER of {player, closest
     * interest point}, so the engaged subset includes the Snakes that can
     * actually fight monsters and not only the ones standing next to him. */
    int      interest_count;
    vec3_t   interest[Q2PX_SNAKE_INTEREST_MAX];
} r_avfx_snake_combat_request_t;

int  R_AvfxSurfaceMaterials_ServiceSnakeCombat(
        const r_avfx_snake_combat_request_t *req,
        r_avfx_snake_combat_candidate_t *out, int capacity);

/* Apply ONE authoritative outcome to the exact Visual Snake identity.  Every
 * record is idempotent on {generation, sequence}: a duplicate or reordered
 * outcome cannot apply a second steering transition, strike, blood film or
 * carcass. */
void R_AvfxSurfaceMaterials_ApplySnakeCombatOutcome(
        const q2px_snake_outcome_t *outcome);

/* Withdraw every combat effect: no steering target, no pending strike, no
 * engaged pin.  Master-off, map change, disconnect and a renderer restart all
 * route through this one function, so "off" is one code path and not five. */
void R_AvfxSurfaceMaterials_ResetSnakeCombat(void);

/* Renderer-side counters for the session-only combat diagnostic.  They exist
 * so a status row is backed by work that PROVABLY ran this service, instead of
 * by a cvar (Q2PRO-X: "a status row must be backed by a counter"). */
void R_AvfxSurfaceMaterials_SnakeCombatInfo(int *out_services, int *out_candidates,
                                            int *out_engaged, int *out_targets,
                                            int *out_strikes, int *out_deaths,
                                            unsigned *out_service_us);
/* Q2PRO-X 2026-08-19: how hard the published-set budget is being squeezed -
 * eligible candidates this service, engaged pins the budget could NOT fit
 * (each one is a monster about to lose a live Snake), and the budget itself. */
void R_AvfxSurfaceMaterials_SnakeCombatPressure(int *out_eligible,
                                                unsigned *out_pin_dropped,
                                                int *out_budget);
/* Monsters that have a Snake DRAWN within bite range but no Snake on the
 * wire: the exact shape of "монстры бегают по змеям, а змеям похрен". */
void R_AvfxSurfaceMaterials_SnakeCombatStarvation(int *out_seen, int *out_starved,
                                                  float *out_worst_wu);

/* Whether the requested family mask needs a named loading preparation in the
 * current renderer context (a non-resident family / unlinked evaluator / unbaked
 * eligibility) vs being satisfiable with uniforms only. Drives conditional prewarm
 * arming so a resident family re-enable never re-runs the loading path. */
bool R_AvfxSurfaceMaterials_BrickGeometryRequested(void);
bool R_AvfxSurfaceMaterials_NeedsPreparation(uint32_t requested_mask);

/* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — packed per-frame grass
 * blade-cluster instance.  Filled by avfx_surface_objects.c (culled + LOD +
 * interaction resolved on the client), read once by R_AvfxGrass_Draw which
 * uploads the array straight into the instance VBO.  The field order IS the
 * GL instance attribute layout: five 16-byte vec4 lanes = 80 bytes.  Do not
 * reorder without bumping the grass shader binary cache schema; axis_v is
 * derived in the vertex shader as cross(normal, axis_u). */
typedef struct r_avfx_grass_s {
    vec3_t   origin;          /* lane0.xyz — blade-cluster root, world space */
    float    height;          /* lane0.w   — world units */
    vec3_t   normal;          /* lane1.xyz — surface normal (unit) */
    float    width;           /* lane1.w   — world units */
    vec3_t   axis_u;          /* lane2.xyz — in-plane tangent (unit) */
    float    wind_phase;      /* lane2.w   — per-instance wind phase offset */
    vec3_t   light_rgb;       /* lane3.xyz — cached static scene light (linear) */
    float    cluster_radius;  /* lane3.w   — abs=safe spread; positive=coverage anchor */
    vec2_t   interact_dir;    /* lane4.xy  — bend direction (world xy) */
    float    interact_amount; /* lane4.z   — 0..1 bend strength */
    float    lod;             /* lane4.w   — LOD bucket 0..3 (as float) */
} r_avfx_grass_t;

/* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam bubble record.
 *
 * Each record describes ONE bubble with stable spawn parameters
 * (`home`, `phase`, `omega`, `radius`, `drift_x`, `drift_y`,
 * `base_scale`, `alpha_peak_norm`, `rgb`, `seed`, `lifetime_inv`)
 * plus the per-frame `age_seconds` snapshot (CPU computes `(now -
 * start_ms) * 0.001f` once and packs it).  The vertex shader
 * reproduces `avfx_foam_compute_kinematics_` verbatim — three-phase
 * orbit/drift blend, Z bob, scale taper, alpha envelope — and builds
 * the accepted legacy camera-facing sprite card so transparent card
 * triangles do not show around water contact bubbles.
 *
 * `alpha_peak_norm` is already pre-multiplied by the LOD alpha
 * factor on CPU so the shader does NOT need to know the camera
 * position or LOD cvars.  This keeps the foam emit gate CPU-only
 * for the cull and lets the GPU path stay state-free across
 * frames.
 *
 * The CPU only writes this record when `cl_avfx_rain_gpu_debris 1`
 * AND all capability bits are set; otherwise foam continues
 * through the accepted CPU kinematics + particle/flake emit
 * path. */
typedef struct r_avfx_foam_anim_s {
    vec3_t      home;             /* spawn point (world units) */
    float       age_seconds;      /* CPU-computed (now - start_ms) * 0.001 */
    float       lifetime_inv;     /* 1.0 / (lifetime_ms * 0.001) → seconds⁻¹ */
    float       phase;            /* radians, fixed at spawn */
    float       omega;            /* radians per second, fixed at spawn */
    float       radius;           /* orbit radius (world units) */
    float       drift_x;          /* world units per second */
    float       drift_y;          /* world units per second */
    float       base_scale;       /* particle scale at age=0 */
    float       alpha_peak_norm;  /* (alpha_peak / 255) × lod_mul, 0..1 */
    uint8_t     rgb[3];           /* particle tint */
    uint32_t    seed;             /* stable per-bubble seed (drives shader basis) */
} r_avfx_foam_anim_t;

/* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated puddle-dust emitter
 * record.  One record per active puddle decal (NOT per speck).  The
 * dust-anim renderer expands each emitter into a static 24-speck
 * mesh on the GPU: vertex shader reads the emitter from per-instance
 * slots, the per-speck variation from a static vertex attribute
 * (`speck_index` 0..23), and reproduces the accepted CPU per-speck
 * kinematics (`avfx_dust_kin_worker`) verbatim:
 *
 *   sloped path  pos_along = (t_anim − 0.5) × 2;
 *                pp = pos + axis_a × pos_along × drift_radius
 *                       + axis_b × p_lat × 0.45 × drift_radius;
 *                alpha envelope: t_anim < 0.05 fade-in, > 0.85 fade-out
 *   flat path    pp = pos + axis_a × sin(t * w1 + …) × 0.55 × dr
 *                       + axis_b × cos(t * w2 + …) × 0.55 × dr
 *                alpha envelope = 1 (continuous)
 *   z lift       +0.4 along cross(axis_a, axis_b) (= surface normal)
 *
 * `axis_a` / `axis_b` are the EFFECTIVE per-emitter drift basis the
 * CPU already chooses depending on `sloped`:
 *   sloped:  axis_a = slope_dir,  axis_b = lat (cross(normal, slope_dir))
 *   flat:    axis_a = d->axis_u,  axis_b = d->axis_v
 * Shader uses identical formulas for both — only the temporal
 * trig profile differs based on `sloped`.
 *
 * `alpha_peak_norm` folds in LOD multiplier × cvar alpha factor on
 * CPU before submit so the shader stays stateless across frames.
 *
 * Liquid-edge safety: CPU pre-clamps `drift_radius` against the
 * existing I7.1 water-edge probe data so specks never drift into
 * adjacent water (replaces the per-speck `avfx_point_in_liquid_raw_`
 * BSP trace the worker did on every speck every frame). */
typedef struct r_avfx_dust_emitter_s {
    vec3_t      pos;              /* puddle center (world units) */
    float       t_now;            /* shared animation phase, seconds */
    vec3_t      axis_a;           /* primary drift basis */
    float       drift_radius;     /* clamped to water-edge-safe radius */
    vec3_t      axis_b;           /* secondary drift basis */
    float       alpha_peak_norm;  /* base alpha × LOD mul, 0..1 */
    uint32_t    seed;             /* per-emitter base seed */
    uint8_t     sloped;           /* 1 = slope path, 0 = flat path */
    uint8_t     speck_count;      /* 1..24, specks with index ≥ count clip out */
    uint8_t     _pad[2];
    float       size_mul;         /* per-speck base size multiplier */
} r_avfx_dust_emitter_t;

/* Q2PRO-X AVFX runoff stream record.  A puddle near a cliff or
 * step-down emits one stream per detected runoff candidate (top 2
 * strongest per puddle, capped globally at AVFX_RUNOFF_MAX by camera
 * distance).  Geometry: a CROSSED PAIR of world-fixed alpha quads
 * stretching from `origin` (puddle perimeter on the source surface)
 * to `landing` (where the runoff hits the lower surface).  The
 * primary side axis `axis_a` is computed at submit time from the
 * source puddle's perimeter direction (world-space stable) — NOT
 * from the camera — so the stream does NOT rotate around its length
 * axis when the player walks around it (PO 2026-05-05 long-standing
 * complaint, root-caused in round-5 ChatGPT audit).  The renderer
 * scrolls per-control-point alpha + width pulses over time so the
 * strip reads as a thin sheet of water flowing downward. */
typedef struct r_avfx_runoff_s {
    vec3_t      origin;     /* top of stream — puddle perimeter on source surface */
    vec3_t      landing;    /* bottom of stream — surface hit point */
    vec3_t      axis_a;     /* world-fixed unit side axis perpendicular to (origin→landing).
                             * If zero/degenerate, renderer falls back to a stable world basis.
                             * Used to remove the camera-billboard rotation perception. */
    color_t     rgba;       /* base colour + alpha */
    float       half_width; /* half stream width in world units */
    float       length_ratio;/* 0..1 — fraction of (origin..landing) visually extended (Q2PRO-X step 11) */
    uint32_t    seed;       /* stable per-stream seed for procedural scroll phase */
    uint8_t     dust_count; /* 0..R_AVFX_RUNOFF_DOTS_MAX dust/dirt particles flowing along stream */
    uint8_t     flags;      /* reserved */
} r_avfx_runoff_t;

#define R_AVFX_RUNOFF_DOTS_MAX  12

/* Q2PRO-X AVFX 2026-05-04 — Surface Flow Path primitive (Phase 2).
 * Replaces the camera-facing billboard rendering of cascade FALL /
 * SURFACE segments which produced "stalactites that rotate around
 * their axis when the player walks around them" on short cascade
 * drops (PO 2026-05-04 Bugs/22).  This primitive renders as a
 * FIXED-GEOMETRY quad in world space:
 *   - kind=SURFACE: quad lies ON the surface, axis_u along flow,
 *     axis_v in the surface plane perpendicular to flow.  Looks
 *     like a wet ribbon laid down on a tread / slope.  No camera
 *     dependence at all.
 *   - kind=FALL: quad oriented with axis_u along the fall direction
 *     and axis_v as the WORLD-HORIZONTAL perpendicular projected
 *     into the same plane.  Crossed-pair (a second quad rotated
 *     90° around axis_u) avoids edge-on disappearance from any
 *     single camera angle, but neither quad rotates with the
 *     camera.  Similar in spirit to r_avfx_flake_t's world-fixed
 *     orientation approach. */
typedef enum {
    R_AVFX_FLOW_SURFACE = 0,
    R_AVFX_FLOW_FALL    = 1,
} r_avfx_flow_sheet_kind_t;

typedef struct r_avfx_flow_sheet_s {
    vec3_t      p0;             /* upstream end of the ribbon / fall */
    vec3_t      p1;             /* downstream end (lower / further) */
    vec3_t      normal;         /* surface normal at p0 (used for SURFACE quad orientation) */
    color_t     rgba;           /* base colour + alpha */
    float       half_width;     /* half ribbon / stream width in world units */
    float       length_ratio;   /* 0..1 — fraction of (p0..p1) visually extended (fade-in) */
    uint32_t    seed;           /* stable per-segment seed for procedural noise / UV scroll phase */
    uint8_t     kind;           /* r_avfx_flow_sheet_kind_t */
    uint8_t     flags;          /* reserved */
} r_avfx_flow_sheet_t;

/* Q2PRO-X AVFX Phase 3A 2026-05-06 — connected snow-mesh patch.
 *
 * Replaces near-range per-cell snow-volume rectangles with a single
 * triangulated heightfield mesh per 8×8 cell block of the surface
 * field.  Vertices on the patch boundary are SHARED between
 * neighbour cells inside the patch (no internal seam), and adjacent
 * patches share UV stream via world-projected coordinates so the
 * snow texture grain wraps continuously across patch boundaries.
 *
 * Vertex grid: `(R_AVFX_SNOW_PATCH_CELLS * subdiv + 1) ^ 2`.  At
 * subdiv=2 → 17×17 = 289 verts; at subdiv=1 → 9×9 = 81 verts.
 * Triangles emitted: `(dim-1) * (dim-1) * 2`.
 *
 * Per-vertex data is packed into fixed arrays sized for the maximum
 * subdiv to keep the queue as a flat array (no dynamic allocation
 * per patch).  `dim` is the actual vertex grid dimension this patch
 * uses; the renderer iterates only the populated entries.
 *
 * Heights are in 0..255 (`height_q8`); renderer multiplies by
 * `h_max` to recover world units.  Alpha is per-vertex 0..255 from
 * the smoothed coverage sampling at vertex world position.
 *
 * Phase 3B will reuse this primitive — boot-print depressions are
 * subtracted from `height_q8` during the patch builder before the
 * descriptor is queued. */
#define R_AVFX_SNOW_PATCH_CELLS         8
#define R_AVFX_SNOW_PATCH_VERT_MAX_DIM  17    /* subdiv=2 */
#define R_AVFX_SNOW_PATCH_VERT_COUNT    (R_AVFX_SNOW_PATCH_VERT_MAX_DIM * \
                                         R_AVFX_SNOW_PATCH_VERT_MAX_DIM)

typedef struct r_avfx_snow_patch_s {
    vec3_t      origin;     /* world position of vertex (0,0) — patch corner */
    vec3_t      normal;     /* surface normal */
    vec3_t      axis_u;     /* tangent along grid X (length = cell_size × CELLS / (dim-1)) */
    vec3_t      axis_v;     /* tangent along grid Y (length = cell_size × CELLS / (dim-1)) */
    color_t     rgba;       /* base colour, per-vertex alpha modulated */
    float       cell_size;  /* world wu per cell (typically FIELD_CELL_SIZE = 32) */
    float       uv_scale;   /* world wu per texture tile (matches cl_avfx_snow_volume_uv_scale) */
    float       h_max;      /* world wu max height — `height_q8` is normalised against this */
    uint32_t    seed;       /* stable per-patch seed for noise variation */
    uint8_t     dim;        /* 9 or 17 — vertex grid dimension (rows × cols) */
    uint8_t     flags;      /* reserved */
    uint8_t     height_q8[R_AVFX_SNOW_PATCH_VERT_COUNT];  /* normalised 0..255 */
    uint8_t     alpha[R_AVFX_SNOW_PATCH_VERT_COUNT];      /* per-vertex 0..255 */
    /* Phase 3A stabilization fix #4 (Codex 2026-05-06):
     * per-vertex plane offset = `c->plane_d - bucket->plane_dist`,
     * encoded as signed int8_t with 0.5 wu / unit (range ±64 wu).
     * Lets a single bucket carry cells on slightly different brush
     * planes (relaxed `avfx_planes_match()` 16-wu tolerance) without
     * forcing every cell onto the bucket's first-hit plane.  Renderer
     * adds `plane_offset / 2.0` along `normal` per vertex on top of
     * the snow height. */
    int8_t      plane_offset[R_AVFX_SNOW_PATCH_VERT_COUNT];
    /* Phase B3 (2026-05-07) — per-quad emit gate.  Bit (j * (dim-1) + i)
     * set ⇒ emit triangles for the quad whose (i,j) origin vertex is at
     * grid index (i,j); bit clear ⇒ skip both triangles for that quad
     * (cell invalid, adjacency rejected by `plane_d` delta, missing
     * support bit, or the quad straddles a hard discontinuity such as a
     * stair riser).  Sized for the maximum 16×16 = 256-quad grid at
     * subdiv=2 → 32 bytes.  Subdiv=1 only uses the first 8 bytes. */
    uint8_t     quad_emit_mask[(R_AVFX_SNOW_PATCH_VERT_MAX_DIM - 1) *
                               (R_AVFX_SNOW_PATCH_VERT_MAX_DIM - 1) / 8];
} r_avfx_snow_patch_t;

/* Patch flag bit — Phase B3 (validated GPU snow carpet) emitter wrote
 * this descriptor; renderer should apply Phase A material state and
 * obey `quad_emit_mask`.  Without this bit, the renderer assumes the
 * legacy Phase 3A mesh layout (every quad emitted, no GLS_AVFX_SNOW). */
#define R_AVFX_SNOW_PATCH_FLAG_PHASE_B3   0x01

enum {
    QGL_PROFILE_NONE,
    QGL_PROFILE_CORE,
    QGL_PROFILE_ES,
};

typedef struct {
    uint8_t     colorbits;              // resolved ordinary-path fallback
    uint8_t     colorbits_requested;    // raw gl_colorbits (0 keeps Auto intent)
    bool        colorbits_auto;
    uint8_t     depthbits;
    uint8_t     stencilbits;
    uint8_t     multisamples;
    bool        debug;
    uint8_t     profile;
    uint8_t     major_ver;
    uint8_t     minor_ver;
} r_opengl_config_t;

typedef enum {
    QVF_FULLSCREEN      = BIT(0),
    QVF_GAMMARAMP       = BIT(1),
    QVF_VIDEOSYNC       = BIT(2),
    QVF_DESKTOPFS       = BIT(3),  // borderless desktop fullscreen (no ChangeDisplaySettings)
} vidFlags_t;

typedef struct {
    int         width;
    int         height;
    vidFlags_t  flags;
} refcfg_t;

extern refcfg_t r_config;
extern cvar_t   *gl_swapinterval;

typedef struct {
    int left, right, top, bottom;
} clipRect_t;

typedef enum {
    IF_NONE             = 0,
    IF_PERMANENT        = BIT(0),   // not freed by R_EndRegistration()
    IF_TRANSPARENT      = BIT(1),   // known to be transparent
    IF_PALETTED         = BIT(2),   // loaded from 8-bit paletted format
    IF_UPSCALED         = BIT(3),   // upscaled
    IF_SCRAP            = BIT(4),   // put in scrap texture
    IF_TURBULENT        = BIT(5),   // turbulent surface (don't desaturate, etc)
    IF_REPEAT           = BIT(6),   // tiling image
    IF_NEAREST          = BIT(7),   // don't bilerp
    IF_OPAQUE           = BIT(8),   // known to be opaque
    IF_DEFAULT_FLARE    = BIT(9),   // default flare hack
    IF_CUBEMAP          = BIT(10),  // cubemap (or part of it)
    IF_CLASSIC_SKY      = BIT(11),  // split in two halves
    IF_TILE_MIPS        = BIT(13),  // PCE-1 2026-08-28 — with IF_MIPMAP: build the
                                    // chain on the CPU with the exact 2x2 box
                                    // (IMG_MipMap), never the driver kernel, so a
                                    // power-of-two tile atlas keeps every mip texel
                                    // inside one tile (no cross-tile bleed)
    IF_MIPMAP           = BIT(12),  // TZ 2026-07-06 — force mipmap chain + trilinear
                                    // + anisotropy even for non-WALL/SKIN types
                                    // (AVFX celestial bodies rotate → limb/pole
                                    // minification aliasing without a mip chain)
    IF_MAP_SCOPED       = BIT(14),  // late-registered media explicitly unloaded
                                    // when the owning client map exits
    IF_MENU_SCENERY      = BIT(15),  // private landscape and mask of the selected menu scene

    IF_CROSSHAIR        = BIT(18),  // independent filtered HUD sprite

    // these flags only affect R_RegisterImage() behavior,
    // and are not stored in image
    IF_OPTIONAL         = BIT(16),  // don't warn if not found
    IF_KEEP_EXTENSION   = BIT(17),  // don't override extension
} imageflags_t;

typedef enum {
    IT_PIC,
    IT_FONT,
    IT_SKIN,
    IT_SPRITE,
    IT_WALL,
    IT_SKY,

    IT_MAX
} imagetype_t;

// called when the library is loaded
bool    R_Init(bool total);

// called before the library is unloaded
void    R_Shutdown(bool total);

// All data that will be used in a level should be
// registered before rendering any frames to prevent disk hits,
// but they can still be registered at a later time
// if necessary.
//
// EndRegistration will free any remaining data that wasn't registered.
// Any model_s or skin_s pointers from before the BeginRegistration
// are no longer valid after EndRegistration.
//
// Skins and images need to be differentiated, because skins
// are flood filled to eliminate mip map edge errors, and pics have
// an implicit "pics/" prepended to the name. (a pic name that starts with a
// slash will not use the "pics/" prefix or the ".pcx" postfix)
void    R_BeginRegistration(const char *map);
qhandle_t R_RegisterModel(const char *name);
/* Replace one owned menu-font image; pixels consumed synchronously. */
qhandle_t R_UpdateMenuFontAtlas(int width, int height, byte *pixels);
qhandle_t R_UpdateInterfaceFontAtlas(int role, int width, int height, byte *pixels);
qhandle_t R_UpdateMenuFontPreviewAtlas(int width, int height, byte *pixels);

qhandle_t R_RegisterPickupIcon(qhandle_t model);
qhandle_t R_ArenaMarks(void);
void R_DrawArenaIcon(qhandle_t pic, int glyph, float x, float y, float w, float h);
qhandle_t R_RegisterImage(const char *name, imagetype_t type,
                          imageflags_t flags);
void    R_SetSky(const char *name, float rotate, bool autorotate, const vec3_t axis);
void    R_EndRegistration(void);

/* Q2PRO-X AVFX map lifecycle: release map-owned CPU/GPU resources while the
 * context is live, then re-arm lazy renderer owners only after the first valid
 * frame of the next map. */
void    R_AvfxMapRuntimeTeardown(void);
void    R_AvfxMapRuntimeActivate(void);

/* Q2PRO-X 1.4 SP Mutators P2M — narrow read-only public access to a
 * registered alias model's first-frame bounds.  Used by the monster-
 * variant client hook to compute foot-planted Z anchoring under
 * scale (origin.z += (scale - 1) * abs(mins[2])).  Returns true and
 * fills `out_mins` / `out_maxs` for valid alias model handles;
 * returns false for sprite / brush / empty / missing handles (caller
 * uses the conservative fallback and counts in diagnostics).  Either
 * out pointer may be NULL if the caller doesn't need that side. */
bool    R_GetModelBounds(qhandle_t handle, vec3_t out_mins, vec3_t out_maxs);
struct crosshair_raster_s;
bool    R_CrosshairModelMightCover(const entity_t *ent, const struct crosshair_raster_s *raster);
void    R_RasterCrosshairModel(entity_t *ent, struct crosshair_raster_s *raster, bool enemy);

bool    R_PickMenuModel(entity_t *ent,const vec3_t eye,const vec3_t direction,
                        float *distance,vec3_t mins,vec3_t maxs);
bool    R_MenuViewWeaponHit(const refdef_t *fd,float x,float y,vec3_t axis[3]);

/* Item animation (item_pose.c): counters of the last resolved frame and since
 * the last reset, for `cl_item_jelly_status`. */
typedef enum {
    R_ITEM_POSE_PERMITTED,      // animated
    R_ITEM_POSE_V_AMOUNT,       // bounds left no motion for this model
    R_ITEM_POSE_V_MODEL,        // not a measurable alias model (MD5 replacement, sprite, ...)
    R_ITEM_POSE_V_TILT,         // pitched or rolled model
    R_ITEM_POSE_V_HIDDEN,       // outside the map's visibility (PVS) from the eye
    R_ITEM_POSE_V_TABLE,        // more pickups than the per-frame table
    R_ITEM_POSE_NUM_RESULTS
} r_item_pose_result_t;

typedef struct {
    unsigned    frames;                         // frames that had candidates
    unsigned    records;                        // candidate records seen
    unsigned    ids;                            // pickups resolved
    unsigned    result[R_ITEM_POSE_NUM_RESULTS];
    unsigned    room_traces;                    // ceiling sweeps through the map (once per pickup spot)
    unsigned    brush_traces;                   // ceiling sweeps through doors, lifts, trains (every frame)
    unsigned    resolve_us;                     // resolver time
    unsigned    resolve_us_max;                 // slowest single frame
    /* debug checks (gl_item_pose_debug 1) */
    unsigned    bound_violations;               // animated model left its cycle envelope
    unsigned    pose_mismatches;                // a draw of an id used another pose
    unsigned    ceiling_limited;                // pickups whose rise the room above limited
} r_item_pose_stats_t;

void    R_ItemPose_GetStats(r_item_pose_stats_t *last, r_item_pose_stats_t *total);
void    R_ItemPose_ResetStats(void);

/* Per-pickup decisions of the last resolved frame. */
typedef struct {
    uint32_t                id;         // entity number + 1
    r_item_pose_result_t    result;
    float                   vscale;     // applied vertical scale, 0 = ordinary pose
    float                   dz;         // applied world-z shift
    float                   dist;       // origin from the eye
    float                   radius;     // measured footprint radius (world units)
    float                   height;     // measured model height
    bool                    rotating;
    bool                    ceiling;    // rise limited by the room above
    float                   top;        // resting model top, world z
    float                   room;       // room above it this frame (map, doors, lifts), -1 = not asked
    float                   allowed;    // highest growth of this frame's cycle (<= room)
    float                   growth;     // drawn top now above the resting top
} r_item_pose_item_t;

int     R_ItemPose_GetLastItems(r_item_pose_item_t *out, int max);

#define R_RegisterPic(name)     R_RegisterImage(name, IT_PIC, IF_PERMANENT)
#define R_RegisterTempPic(name) R_RegisterImage(name, IT_PIC, IF_NONE)
#define R_RegisterFont(name)    R_RegisterImage(name, IT_FONT, IF_PERMANENT)
#define R_RegisterSkin(name)    R_RegisterImage(name, IT_SKIN, IF_NONE)
#define R_RegisterSprite(name)  R_RegisterImage(name, IT_SPRITE, IF_NONE)

void    R_RenderFrame(const refdef_t *fd);
void    R_DrawZoomBlur(const vrect_t *view, float cx, float cy, float clear_radius, float strength);
void    R_LightPoint(const vec3_t origin, vec3_t light);
/* Q2PRO-X 1.5 — STATIC world-only light sample (no per-frame entity list / no
 * dynamic lights); safe to call from the client outside R_RenderFrame. */
void    R_AVFX_SampleStaticWorldLight(const vec3_t origin, vec3_t light);

void    R_ClearColor(void);
void    R_SetAlpha(float clpha);
void    R_SetColor(uint32_t color);
uint32_t R_GetColor(void);
void    R_SetClipRect(const clipRect_t *clip);
// Short-lived 2D drawing snapshots used by the menu's page-turn animation.
void    R_BookCapture(const vrect_t *page);
void    R_BookEndCapture(void);
void    R_BookFreeze(void);
void    R_BookReset(void);
void    R_BookTurn(const vrect_t *page, float t, int side, bool back, bool fold, uint32_t paper);

float   R_ClampScale(cvar_t *var);
void    R_SetScale(float scale);
// Q2PRO-X: restrict 2D drawing to a sub-rectangle of the window (in physical
// pixels). After calling this with non-zero w/h, R_SetScale and 2D draw calls
// treat logical (0,0) as physical (x,y); the ortho extends from (0,0) to
// (w*scale, h*scale). Pass w<=0 or h<=0 to reset to full window. The state
// is sticky across draw calls but should be reset before R_EndFrame.
void    R_SetPresentationRect(int x, int y, int w, int h);
void    R_GetPresentationRect(int *x, int *y, int *w, int *h);
void    R_DrawChar(int x, int y, int flags, int ch, qhandle_t font);
// Q2PRO-X cvar browser: draw a 16x16 atlas cell at arbitrary w/h (not locked
// to 8x8 CONCHAR). Used by the browser-local font path so that overlays can
// render Cyrillic + ASCII at a larger readable cell size from a custom atlas.
void    R_DrawCharStretch(int x, int y, int w, int h, int flags, int ch, qhandle_t font);
int     R_DrawString(int x, int y, int flags, size_t maxChars,
                     const char *string, qhandle_t font);  // returns advanced x coord
bool    R_GetPicSize(int *w, int *h, qhandle_t pic);   // returns transparency bit
void    R_DrawPic(int x, int y, qhandle_t pic);
void    R_DrawStretchPic(int x, int y, int w, int h, qhandle_t pic);
// Q2PRO-X 2026-04-26: arbitrary atlas sub-rect draw for the menu Jost font
// renderer. (s1,t1)-(s2,t2) are normalized [0..1] UV coords into the atlas
// pic. Uses the current R_SetColor tint and respects transparent RGBA. Does
// NOT assume a 16x16 grid like R_DrawChar / R_DrawCharStretch.
//
// FLOAT x/y/w/h: per-glyph rounding to integer screen pixels makes baselines
// shift by ±1 logical pixel between adjacent letters whose source yoff lands
// near a half-pixel boundary, producing a visible "floating letters" effect.
// Passing floats straight through to the GL_StretchPic_ vertex stream keeps
// every glyph in a line on the same baseline.
void    R_DrawStretchPicUV(float x, float y, float w, float h,
                           float s1, float t1, float s2, float t2,
                           qhandle_t pic);

/* Q2PRO-X 1.5 startup-intro menu spectacle.  The UI is the authority for
 * eligibility (active intro + KEY_MENU + exact modern `main` + real logo) and
 * invokes these isolated stages around its existing panel/logo draws. */
typedef enum {
    R_STARTUP_INTRO_BEHIND_PANEL,
    R_STARTUP_INTRO_PANEL_SPILL,
    R_STARTUP_INTRO_LOGO_BLOOM,
    R_STARTUP_INTRO_LOGO_GLINT,
    R_STARTUP_MENU_LOGO_TINT = 5 /* stage 4 belongs to match echoes */
} r_startup_intro_menu_stage_t;
typedef enum {
    R_STARTUP_MENU_EFFECT_INTRO_SCENE    = 1u << 0,
    R_STARTUP_MENU_EFFECT_LOGO_LIGHT     = 1u << 1,
    R_STARTUP_MENU_EFFECT_LOGO_LIGHTNING = 1u << 2,
    R_STARTUP_MENU_EFFECT_PREVIEW       = 1u << 3 /* fade before the settings panel */
} r_startup_intro_menu_effect_flags_t;
typedef struct {
    bool custom;
    vec3_t logo, bloom, lightning;
} r_menu_logo_colors_t;
bool    R_PrewarmStartupIntroMenuEffect(void);
typedef enum {
    SKY_OFF, SKY_SNOW, SKY_RAIN, SKY_BLIZZARD, SKY_HURRICANE, SKY_THUNDER,
    SKY_MOON, SKY_SEA, SKY_FOREST, SKY_LAKE, SKY_AURORA, SKY_FORGE, SKY_REACTOR,
    SKY_BOUDOIR, SKY_ROMANCE, SKY_LOVE, SKY_GANGSTERS, SKY_WAR, SKY_PLANETS,
    SKY_CYBERPUNK, SKY_VOLCANO, SKY_LUNAR_ORBIT, SKY_EARTH_ORBIT, SKY_SUN,
    SKY_BLACK_HOLE, SKY_ICE_WORLD, SKY_TIDAL_WORLD,
    SKY_SLAG, SKY_GATE, SKY_OUTPOST, SKY_BIO, SKY_POLAR, SKY_DUNES, SKY_TWISTER,
    SKY_ERUPTION, SKY_SURF, SKY_REEF, SKY_GLACIER, SKY_FALLS, SKY_CATS, SKY_GEESE,
    SKY_FIREFLIES, SKY_BUTTERFLIES, SKY_BOLIDES, SKY_AUTUMN, SKY_INVERSION, SKY_CAVE,
    SKY_YFOREST, SKY_YTOWN, SKY_YFIR, SKY_YARENA, SKY_YTRAIN, SKY_YWORK, SKY_YRINK,
    SKY_YSLEIGH, SKY_YGLASS, SKY_YHARBOR, SKY_YGINGER, SKY_YBELL, SKY_YLAMP, SKY_YICE,
    SKY_YLETTERS, SKY_COUNT
} menu_weather_t;
void R_FreeMenuWeatherScenery(qhandle_t plate, qhandle_t mask, qhandle_t globe);
qhandle_t R_RegisterMenuOrbitSurface(menu_weather_t scene);
bool R_DrawMenuWeather(menu_weather_t scene, float seconds, float background, float effects,
                       float flash, qhandle_t plate, qhandle_t mask, qhandle_t flow, qhandle_t detail);
void    R_DrawStartupIntroMenuEffect(r_startup_intro_menu_stage_t stage,
                                     qhandle_t logo, int logical_w, int logical_h,
                                     int logo_x, int logo_y, int logo_w, int logo_h,
                                     double visual_seconds, uint64_t session_seed,
                                     double duration_seconds,
                                     float presentation_gain,
                                     double tail_seconds,
                                     unsigned effect_flags,
                                     const r_menu_logo_colors_t *colors);
void    R_GetStartupIntroMenuDiagnostics(bool *ready, bool *failed,
                                         unsigned *draw_calls_last);

/* Q2PRO-X 1.5 "match echo" text effect.
 *
 * ONE bounded additive pass that consumes real laid-out glyph geometry and
 * its existing font atlas.  It draws rim/spill light and, only as the camera
 * approaches, scale-gated bevel, grain, pits and emissive veins inside the
 * real letter mask.  The readable text stays with the ordinary 2D batcher.
 *
 * Shares the already prewarmed q2prox_startup_intro_menu_v6 program, so it
 * introduces no second resource, no lazy compile and no preparation phase. */
#define R_TEXT_ECHO_MAX_GLYPHS  24
typedef struct {
    float x, y, w, h;               /* logical-pixel glyph rect */
    float s1, t1, s2, t2;           /* matching atlas sub-rect */
} r_text_echo_glyph_t;
typedef struct {
    int         logical_w, logical_h;
    float       bound_x, bound_y;   /* logical-pixel quad the pass may paint in */
    float       bound_w, bound_h;
    const r_text_echo_glyph_t *glyphs;
    qhandle_t   glyph_atlas;         /* atlas owned by the menu-font module */
    int         num_glyphs;         /* clamped to R_TEXT_ECHO_MAX_GLYPHS */
    float       glyph_scale;        /* reveal detail as camera approaches */
    float       scene_seconds;      /* seconds since this echo began */
    float       alpha_gain;         /* whole-effect envelope, 0..1 */
    float       spread;             /* blur-like softening, 0..1 */
    float       spark_gain;         /* 0..1 */
    float       crawl_gain;         /* 0..1 */
    float       screen_light;       /* broad whole-frame light, 0..1 */
    unsigned    tint_rgb;           /* animated 0xRRGGBB */
    int         effect_variant;     /* bounded surrounding-light family */
    float       presentation_gain;  /* Intro master gain, 0..1 */
    unsigned    seed;
} r_text_echo_scene_t;
void    R_DrawStartupIntroTextEcho(const r_text_echo_scene_t *scene);
void    R_GetStartupIntroTextEchoDiagnostics(bool *ready,
                                             unsigned *draw_calls_last);
void    R_DrawKeepAspectPic(int x, int y, int w, int h, qhandle_t pic);
void    R_DrawStretchRaw(int x, int y, int w, int h);
void    R_UpdateRawPic(int pic_w, int pic_h, const uint32_t *pic);
void    R_TileClear(int x, int y, int w, int h, qhandle_t pic);
void    R_DrawFill8(int x, int y, int w, int h, int c);
void    R_DrawFill32(int x, int y, int w, int h, uint32_t color);
// Smooth UI check: evaluate coverage in physical pixels after HUD scaling.
void    R_DrawCheckMark(float x, float y, float size, uint32_t color);

// Q2PRO-X OLED Round 4c: hardware GL clear of the entire framebuffer to
// literal (0,0,0,1). Flushes any pending 2D batch first, disables the
// scissor test, then issues glClear(GL_COLOR_BUFFER_BIT). Bypasses every
// shader, blend mode, colour grading pass, sharpen, bloom composite,
// fog, polyblend, damage vignette, and any other per-pixel effect — the
// final framebuffer contents are literal hardware zero, unconditionally.
// Used by the OLED idle dim overlay at full-dim (alpha == 1.0) to
// guarantee zero emission on OLED displays and byte-identical output
// to exclusive-fullscreen driver-owned pillarbox bars.
void    R_ClearFramebufferBlack(void);

// Q2PRO-X OLED Round 4c: request the refresh layer to suppress all
// per-pixel post-processing composite passes for the current frame —
// bloom composite, colour grading, sharpen, waterwarp, polyblend/damage
// vignette. The 3D scene is still rendered to its off-screen FBO (no
// FBO rebuild churn), but the graded/bloomed result is NOT blitted to
// the backbuffer, and the polyblend/damage tint fill over the scene
// view rect is skipped. Used by the client to honor the user's
// "disable all post-processing while idle dim is active" requirement,
// and ensures that whatever the postprocess path would have written is
// never visible — the OLED idle overlay hardware-clears the whole
// framebuffer at peak dim anyway, so the skipped work is purely a
// performance saving and a guard against residual brightness leaking
// into intermediate dim phases.
//
// Call this once per frame BEFORE R_RenderFrame. Passing false restores
// normal post-processing on the same frame. The flag is not persistent
// across frames — the client must push it every frame while the
// suppression is desired, and pass false (or stop calling) when it
// should end. This design avoids accidentally leaving post-processing
// suppressed if the client forgets to clear the flag.
void    R_SetSuppressPostprocess(bool suppress);

/* Phase C2 (2026-05-07) — top-down ortho exposure FBO for the GPU
 * receiver-snow pipeline (TZ tz_2026-05-07_avfx_phase_c_gpu_receiver_snow_ru.md).
 * `R_AvfxAllocExposureFBO` allocates a depth-only FBO at the requested
 * resolution and returns true on success.  Re-allocating with a different
 * resolution implicitly frees the previous one.  `R_AvfxFreeExposureFBO`
 * tears it down (called from R_Shutdown).  `R_AvfxExposureStatus`
 * reports current alloc state for diagnostics.
 *
 * C2a (this landing) only handles allocation.  C2b will add the
 * depth-only render pass that populates the FBO. */
bool    R_AvfxAllocExposureFBO(int res);
void    R_AvfxFreeExposureFBO(void);
void    R_AvfxExposureStatus(int *out_res, bool *out_ok, unsigned *out_depth_tex);
/* Phase C2b — depth-only world render pass.  Walks BSP faces and
 * writes their depth to the FBO from a top-down ortho viewpoint.
 * Skips SKY / NODRAW / WARP / TRANS surfaces (non-occluders).  The
 * client triggers this once per map load; `R_AvfxExposureInvalidate`
 * resets the "rendered" flag so the next R_AvfxRenderExposureFBO
 * actually re-renders. */
void    R_AvfxRenderExposureFBO(void);
void    R_AvfxExposureInvalidate(void);
void    R_AvfxExposureRenderStats(int *out_faces, unsigned *out_ms, bool *out_rendered);
/* Phase C4 — snow material pass on receiver-face polygons.  Iterates
 * the C1 receiver list and draws each receiver face's vertices through
 * the C4 shader.  Step 1 of 5: solid white snow material; subsequent
 * iterations add exposure / texture / Phase A material.
 *
 * Called from R_RenderFrame AFTER the main world / models pass so
 * depth values are populated.  The pass uses GL_LEQUAL to sit at the
 * brush surface depth without z-fighting and writes depth so flakes /
 * overlays drawn after correctly depth-test against the snow surface. */
void    R_AvfxRenderMaterialPass(void);
void    R_AvfxMaterialStats(int *out_faces, unsigned *out_ms);

/* Phase C3 — world-XY snow coverage atlas (R8 sampleable texture).
 * Client allocates once per session, uploads each frame from the
 * per-cell SNOWCAP field coverage bytes (which grow naturally as
 * particles land per `cl_avfx_snow_volume_growth`).  C4 material
 * shader samples it to multiply output alpha → snow fills in
 * gradually instead of appearing instantly. */
bool    R_AvfxAllocCoverageAtlas(int w, int h);
void    R_AvfxUploadCoverageAtlas(const uint8_t *data, int w, int h);
/* P1 (Codex 2026-05-10) — sub-rect upload for the optimized
 * dirty-tile coverage path.  See R_AvfxUploadCoverageAtlasRect in
 * src/refresh/main.c for the full contract. */
void    R_AvfxUploadCoverageAtlasRect(const uint8_t *data,
                                      int atlas_w, int atlas_h,
                                      int x, int y, int w, int h);
void    R_AvfxFreeCoverageAtlas(void);
void    R_AvfxCoverageStatus(int *out_w, int *out_h, unsigned *out_tex);
/* Phase C7D (Codex 2026-05-08) — world-XY spill influence atlas. */
bool    R_AvfxAllocSpillAtlas(int w, int h);
void    R_AvfxUploadSpillAtlas(const uint8_t *data, int w, int h);
void    R_AvfxFreeSpillAtlas(void);
void    R_AvfxSpillAtlasStatus(int *out_w, int *out_h, unsigned *out_tex);

/* Phase C6 (2026-05-07) — world-XY footprint atlas.  Mirrors the
 * coverage atlas allocator/uploader API.  CPU walks the active
 * footprint records each frame and stamps soft splats; shader
 * subtracts the sampled value from snow alpha so prints carve
 * dark trails directly into the C4 material. */
bool    R_AvfxAllocFootprintAtlas(int w, int h);
void    R_AvfxUploadFootprintAtlas(const uint8_t *data, int w, int h);
void    R_AvfxFreeFootprintAtlas(void);
void    R_AvfxFootprintStatus(int *out_w, int *out_h, unsigned *out_tex);

/* Phase C7B (Codex 2026-05-07) — snow material stamp pass.  Walks
 * the AVFX overlay queue (filtered by R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP
 * flag) and renders each stamp as a fan of triangles using the C4
 * snow material family — same snow_blanket RGB + Phase A material as
 * the body, so the stamps merge into the body without a visible seam.
 * Dithered alpha-test + depth-write on for stable visuals. */
void    R_AvfxRenderSnowMaterialStamps(void);
void    R_AvfxStampStats(int *out_count, unsigned *out_render_ms);
/* Pre-build snow GPU programs when the snow profile becomes active so
 * first-use driver validation cannot land in a gameplay hotspot. */
void    R_AvfxSnowGpuPrewarm(void);
void    R_AvfxPuddleTessPrewarm(void);

/* Phase C8 (Codex 2026-05-07) — receiver-edge feather mesh.  Built
 * once per (bsp, receiver-list, feather_wu) and stored in a static
 * VBO; the C4 material pass draws from this mesh with a per-vertex
 * `edge_alpha` attribute so the snow body fades smoothly to zero
 * before the polygon boundary is reached.  Diagnostics: face
 * count, total verts/tris, build time. */
void    R_AvfxEdgeFeatherStats(int *out_faces, int *out_verts,
                               int *out_tris, unsigned *out_build_ms);

// video mode and refresh state management entry points
void    R_BeginFrame(void);
void    R_PollBackgroundWork(void);
void    R_EndFrame(void);
bool    IMG_TrueHDRActive(void);
void    R_ModeChanged(int width, int height, int flags);
bool    R_VideoSync(void);

r_opengl_config_t R_GetGLConfig(void);

/* Q2PRO-X AVFX 2026-05-16 — render-stall instrumentation hooks
 * exposed to the refresh module.  Implemented in src/client/avfx.c;
 * declared here so refresh/main.c, refresh/tess.c etc. can call them
 * via extern without pulling in src/client/avfx.h.  Stage IDs
 * duplicated below mirror `avfx_stall_stage_t` and `avfx_stall_flag_t`
 * in avfx.h — keep in sync.
 *
 * ~Zero cost when diagnostics are off: each call site does a single
 * pointer + integer test via AVFX_StallDiagActive() before timestamping. */
bool    AVFX_StallDiagActive(void);
void    AVFX_StallBegin(int stage);
void    AVFX_StallEnd(int stage);
void    AVFX_StallSetFlag(int flag, bool value);

bool    AVFX_DiagDisableSnowInstancedFlakes(void);
bool    AVFX_DiagDisableSnowMaterial(void);
bool    AVFX_DiagDisableSnowAtlasUploads(void);
bool    AVFX_DiagDisablePostprocess(void);

/* Stage IDs (mirror avfx.h::avfx_stall_stage_t). */
enum {
    R_AVFX_STALL_SCR_UPDATESCREEN = 0,
    R_AVFX_STALL_R_BEGINFRAME,
    R_AVFX_STALL_R_RENDERFRAME,
    R_AVFX_STALL_GL_DRAWSCENECONTENT,
    R_AVFX_STALL_GL_DRAWWORLD,
    R_AVFX_STALL_GL_DRAWENTITIES,
    R_AVFX_STALL_R_AVFXMATERIALPASS,
    R_AVFX_STALL_R_AVFXSNOWMATSTAMPS,
    R_AVFX_STALL_GL_DRAWAVFXOVERLAYS,
    R_AVFX_STALL_GL_DRAWAVFXSNOWPATCHES,
    R_AVFX_STALL_GL_DRAWBEAMS,
    R_AVFX_STALL_GL_DRAWPARTICLES,
    R_AVFX_STALL_GL_DRAWAVFXFLAKES,
    R_AVFX_STALL_GL_DRAWAVFXSNOWINSTANCED,
    R_AVFX_STALL_GL_DRAWAVFXFOAMANIM,
    R_AVFX_STALL_GL_DRAWAVFXDUSTANIM,
    R_AVFX_STALL_GL_DRAWAVFXRUNOFFSTREAMS,
    R_AVFX_STALL_GL_DRAWAVFXFLOWSHEETS,
    R_AVFX_STALL_POSTPROCESS,
    R_AVFX_STALL_R_ENDFRAME,
    R_AVFX_STALL_SWAP_BUFFERS,
};
/* Flag IDs (mirror avfx.h::avfx_stall_flag_t). */
enum {
    R_AVFX_STALL_FLAG_CALLED_R_RENDERFRAME = 0,
    R_AVFX_STALL_FLAG_CALLED_R_ENDFRAME,
    R_AVFX_STALL_FLAG_CALLED_SWAP_BUFFERS,
    R_AVFX_STALL_FLAG_WORLDMODEL_FRAME,
    R_AVFX_STALL_FLAG_MENU_OR_CONSOLE_ACTIVE,
};
