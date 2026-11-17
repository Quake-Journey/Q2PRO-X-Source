/*
Copyright (C) 2026 Q2PRO-X

AVFX Player Contact Effects — refresh side (Q2PRO-X 1.6, PCE-1).

Three dedicated programs, all batched, none of them per-record:

  avfx_contact_particle     instanced camera-facing droplet / vapor cards
  avfx_contact_decal        world-space fan surfaces: blood stains, pools,
                            wall drips and weapon impact marks
  avfx_contact_model_decal  animated alias-mesh wound fragments

The client owns every persistent lifetime; this module reads one immutable
per-frame submission and never writes back into client state.  A frame with all
counts zero performs zero GL work: no bind, no upload, no draw, no keepalive.

The optional heat-shimmer variant is a real capability gate: when its program
cannot link on this backend it stays 0 and the family is a clean no-op, never a
fallback that changes the rest of the effect.
*/

#include "gl.h"
#include "avfx_contact.h"
#include "avfx_puddle_ssr_glsl.h"
#include "avfx_liquid_planar.h"
#include "refresh/q2prox_bsp_tess.h"
#include "refresh/q2prox_perf_telemetry.h"
#include "common/q2prox_liquid_reflection.h"
#include "avfx_contact_geo_cache.h"
#include "avfx_contact_wound_batch.h"
#include "avfx_stencil_owners.h"
#include "gl_state_diff.h"
#include "../client/avfx_contact_eligibility.h"

#include <float.h>
#include <math.h>
#include <string.h>

/* R49: the session-only debug switch is read by cc_begin_program (pass tint). */
static cvar_t *cc_debug_cvar(void);

/* Instance layouts.
 *   particle : origin[3] prev[3] size[1] fade[1] seed[1] kind[1]      = 10
 *   decal    : the fan is expanded on the CPU into a triangle list of
 *              world-space vertices, so it uploads as plain geometry.
 */
#define AVFX_CC_PARTICLE_FLOATS   10
/* A conformed Contact sheet uses the same radial density target as the
 * accepted Surface Materials puddle mesh.  A single ring is N triangles;
 * every additional ring is N quads (two triangles each). */
#define AVFX_CC_FAN_BASE_VERTS    (R_AVFX_FAN_N * 3)
#define AVFX_CC_FAN_MAX_VERTS     (AVFX_CC_FAN_BASE_VERTS \
                                   + (R_AVFX_FAN_MAX_CONFORM_BANDS - 1) \
                                   * R_AVFX_FAN_N * 6)
#define AVFX_CC_FAN_SCRATCH_VERTS ((R_AVFX_CONTACT_MAX_STAINS \
                                    + R_AVFX_CONTACT_MAX_DECALS) \
                                   * (R_AVFX_FAN_N + 2))
/* pos[3] st[2] rgba[4] style_wet_rough_seed[4] receiver_normal[3]
 * receiver_axis_u[3] = 19 floats per fan vertex.  Both frame vectors are flat
 * CPU-owned receiver data.  Reconstructing the tangent from screen derivatives
 * made the crater light basis switch when its projected area crossed an epsilon
 * and introduced triangle-fan seams; neither basis vector may depend on camera. */
#define AVFX_CC_FAN_FLOATS        19

typedef struct {
    GLuint  prog;
    GLint   loc_view_rot, loc_proj, loc_view_origin, loc_time;
    GLint   loc_atlas, loc_atlas_tiles, loc_blood;
    GLint   loc_scene, loc_screen_inv;
    GLint   loc_reflect_color, loc_reflect_depth, loc_reflect_vp;
    GLint   loc_reflect_params, loc_depth_proj;
    GLint   loc_alpha_cut;      /* >0: stencil-mask mode (blood coverage) */
    GLint   loc_pass;           /* 0 pigment, 1 reflection lift, 2 coverage */
    GLint   loc_coverage;       /* union coverage sampler (lift pass)       */
    GLint   loc_planar;         /* shared liquid planar capture (lift pass)  */
    GLint   loc_planar_params;  /* x valid, y/z 1/scene size                */
    GLint   loc_debug_tint;     /* R49: cl_avfx_contact_debug 4 pass tint   */
    /* The EXACT source strings the binary-cache key is derived from, so the
     * post-first-draw save can never key a different program than the one that
     * really drew (Family B named cache + Hard Rule #20). */
    const char *id;
    char        vsrc[8192];
    char        fsrc[32768];
    bool        saved;
} avfx_cc_program_t;

static struct {
    bool                   have_frame;
    r_avfx_contact_frame_t frame;
    /* The reflective-stain VIEW, materialized ONCE per published frame: the
     * indices of every stain that owns a reflection.  Every ordinal accessor
     * reads it directly, so enumerating S stains costs O(S) once per frame
     * instead of the old rescan-from-zero per ordinal (O(S^2) per entity,
     * orientation-sensitive - the demonstrated stall class). */
    int      reflective_idx[R_AVFX_CONTACT_MAX_STAINS];
    int      reflective_count;
    int      underwater_decal_count;
    unsigned overlay_calls;      /* accessor calls this frame (profile)  */
    unsigned overlay_scan_steps; /* underlying scan steps this frame     */

    avfx_cc_program_t particle;
    avfx_cc_program_t decal;
    avfx_cc_program_t wound;
    avfx_cc_program_t haze;

    GLuint particle_vao, particle_inst_vbo, particle_quad_vbo, particle_ebo;
    int    particle_inst_floats;

    GLuint fan_vao, fan_vbo;
    int    fan_floats;

    GLuint wound_vao, wound_vbo;
    int    wound_floats;

    GLuint haze_tex;
    GLuint haze_fbo;
    int    haze_w, haze_h;
    /* Blood coverage of the whole owner union (R8, half scene resolution):
     * the reflection weight of a pixel is the union's coverage, never the
     * first sheet's own holey mask (PO 2026-08-28 16:38 flaky pools). */
    GLuint cov_tex;
    GLuint cov_fbo;
    int    cov_w, cov_h;
    /* Persistent fan-geometry arena (dispatch C, confirmed by the PO's
     * 17:36 dump: 1031 fans / 385k conformed verts / 29 MB re-emitted and
     * re-uploaded EVERY frame, 3-4 ms CPU).  A record's fan is emitted and
     * uploaded once per change of its immutable inputs and drawn from the
     * arena by range afterwards. */
    GLuint geo_vao, geo_vbo;

    bool   init_failed;
    bool   particle_variant_persisted;
    bool   decal_variant_persisted;
    bool   wound_variant_persisted;

    /* Registered atlases. */
    int      atlas_seq;
    qhandle_t blood_atlas, impact_atlas, vapor_atlas;
    GLuint    blood_texnum, impact_texnum, vapor_texnum;

    /* Renderer-only counters. */
    struct {
        unsigned frames;
        unsigned particles_drawn;
        unsigned debris_drawn;
        unsigned stains_drawn;
        unsigned decals_drawn;
        unsigned wounds_drawn;
        unsigned wound_fragments;
        unsigned wound_refused, wound_fragments_skipped;
        unsigned wound_uploads, wound_draws, wound_verts, wound_upload_bytes;
        unsigned wound_owner_duplicates;
        unsigned vapor_drawn;
        unsigned upload_bytes;
        unsigned haze_drawn;
        unsigned anchor_resolved;
        unsigned anchor_refused;
        /* Session-only cl_avfx_contact_profile renderer timings.  The
         * current fields accumulate all fan batches in one surface pass;
         * last/max are published when that pass ends. */
        unsigned surface_passes_profiled;
        unsigned surface_us_last, surface_us_max;
        unsigned fan_upload_us_current, fan_upload_us_last, fan_upload_us_max;
        unsigned fan_draw_us_current, fan_draw_us_last, fan_draw_us_max;
        unsigned fan_batches_current, fan_batches_last;
        /* PCE-1 round 2026-08-28 (dispatch C) - profile-gated work and
         * timing evidence for the stall diagnosis.  *_current accumulate
         * inside one frame; *_last/_max are published when the next frame
         * is submitted (cc_close_frame_accounting_). */
        unsigned fans_current, fans_last;
        unsigned fan_verts_current, fan_verts_last;
        unsigned particle_us_current, particle_us_last, particle_us_max;
        unsigned wound_us_current, wound_us_last, wound_us_max;
        unsigned wound_calls_current, wound_calls_last;
        unsigned mask_stamps_current, mask_stamps_last;
        unsigned mask_fans_current, mask_fans_last;
        unsigned mask_verts_current, mask_verts_last;
        unsigned mask_us_current, mask_us_last, mask_us_max;
        unsigned replay_us_current, replay_us_last, replay_us_max;
        unsigned replay_entities_current, replay_entities_last;
        unsigned overlay_calls_last, overlay_scan_steps_last;
        unsigned lift_fans_current, lift_fans_last;
        unsigned lift_us_current, lift_us_last, lift_us_max;
        unsigned geo_hits, geo_uploads, geo_resets, geo_evictions,
                 geo_fallbacks;
        unsigned geo_runs_current, geo_runs_last;
        /* PO 2026-08-28 16:10 ("periodic floating render freeze after pools
         * and corpses appear; give me one console command"): the WHOLE
         * frame's wall-clock delta between two Contact submissions, always
         * measured (one clock read per frame), with every timer this module
         * can see attached to the slow frames.  Top-16 by frame delta over
         * CC_FRAME_SPIKE_US, dumped by avfx_contact_info. */
        struct {
            unsigned ms, frame_us;
            unsigned surface_us, particle_us, wound_us, mask_us, replay_us,
                     lift_us;
            unsigned overlays_us, puddle_refl_us;
            unsigned gpu_surface_us, gpu_reflect_us, gpu_overlays_us,
                     gpu_puddle_us;
            unsigned stains, decals, wounds, particles, reflective, entities;
        } fspikes[16];
        int      fspike_count;
        unsigned fspike_total;      /* every frame over the threshold      */
        unsigned frames_measured;
        unsigned frame_total_us_last, frame_total_us_max;
        /* Threshold-triggered bounded top-N spike ring (dumped by
         * avfx_contact_info while cl_avfx_contact_profile is on). */
        struct {
            unsigned frame, total_us, surface_us, particle_us, wound_us;
            unsigned mask_us, replay_us;
            unsigned stains, decals, reflective, entities, fans, mask_fans;
        } spikes[16];
        int spike_count;
    } diag;
} cr;

#define CC_SPIKE_THRESHOLD_US 6000u
#define CC_FRAME_SPIKE_US     25000u

extern uint64_t r_avfx_prof_overlays_us;
extern uint64_t r_avfx_prof_puddle_refl_us;

/* Stencil bit owned by the blood reflection-lift pass for the duration of the
 * surface pass only.  It SHARES the physical bit with the celestial ship
 * stamp (sky phase): the lift runs in the overlay phase, clears the bit with
 * a mask-scoped glClear before its first use and returns it to zero before
 * leaving (avfx_stencil_owners.h, Codex 2026-08-29 section 4.2). */
#define CC_STENCIL_BIT_BLOOD_LIFT ((GLuint)AVFX_STENCIL_OWNER_BLOOD_LIFT)

/* The engine-free contracts mirror engine constants; a drift is a build error. */
_Static_assert(CC_WOUND_FLOATS == AVFX_CC_FAN_FLOATS, "wound batch vertex layout");
_Static_assert(CC_WOUND_MAX_FRAGMENTS == R_AVFX_CONTACT_WOUND_FRAGMENTS, "wound fragment cap");
_Static_assert(Q2PX_ELIG_EF_ROTATE == EF_ROTATE, "EF_ROTATE mirror");
_Static_assert(Q2PX_ELIG_RF_GLOW == RF_GLOW, "RF_GLOW mirror");
_Static_assert(Q2PX_ELIG_RF_TRANSLUCENT == RF_TRANSLUCENT, "RF_TRANSLUCENT mirror");
_Static_assert(Q2PX_ELIG_RF_SHELL_MASK == RF_SHELL_MASK, "RF_SHELL_MASK mirror");
_Static_assert(Q2PX_ELIG_RF_VIS_SYNTHETIC_MASK ==
               (RF_VIS_SHELL | RF_VIS_ADDITIVE | RF_VIS_TINT | RF_VIS_COMBINED
                | RF_VIS_EMIT_COMBINED | RF_VIS_FUSED_OVER | RF_VIS_PART_TINT),
               "synthetic highlight flag mirror");

/* Scratch, sized once at file scope so no draw path allocates. */
static GLfloat cc_particle_scratch[R_AVFX_CONTACT_MAX_PARTICLES
                                   * AVFX_CC_PARTICLE_FLOATS];
static GLfloat cc_fan_scratch[AVFX_CC_FAN_SCRATCH_VERTS
                              * AVFX_CC_FAN_FLOATS];
_Static_assert(AVFX_CC_FAN_MAX_VERTS <= AVFX_CC_FAN_SCRATCH_VERTS,
               "one maximally subdivided Contact fan must fit scratch");
static GLfloat cc_wound_scratch[R_AVFX_CONTACT_WOUND_FRAGMENTS * 3
                                * AVFX_CC_FAN_FLOATS];

/* ------------------------------------------------------------------ */
/* Factory decal style tables (TZ 7).                                  */
/* ------------------------------------------------------------------ */

int R_AvfxContact_DecalStyleForWeapon(int contact_weapon)
{
    /* The mapping is data, and it is the ONLY place a weapon becomes a style;
     * tools/check_avfx_contact_contract.py proves every accepted weapon id has
     * one and that no two ordinary ballistic families collapse together. */
    switch (contact_weapon) {
    case 1:  return R_AVFX_CONTACT_DECAL_PLASMA;         /* blaster          */
    case 2:  return R_AVFX_CONTACT_DECAL_CLUSTER;        /* shotgun          */
    case 3:  return R_AVFX_CONTACT_DECAL_CLUSTER_HEAVY;  /* super shotgun    */
    case 4:  return R_AVFX_CONTACT_DECAL_PUNCTURE;       /* machinegun       */
    case 5:  return R_AVFX_CONTACT_DECAL_PUNCTURE;       /* chaingun (merged)*/
    case 6:  return R_AVFX_CONTACT_DECAL_BLAST_SOOT;     /* hand grenade     */
    case 7:  return R_AVFX_CONTACT_DECAL_BLAST_SOOT;     /* grenade launcher */
    case 8:  return R_AVFX_CONTACT_DECAL_SCORCH;         /* rocket launcher  */
    /* A hyperblaster is a blaster that fires faster: the same bolt, so the
     * same burn.  The smaller pock style stays for the generic/unknown
     * energy case. */
    case 9:  return R_AVFX_CONTACT_DECAL_PLASMA;         /* hyperblaster     */
    case 10: return R_AVFX_CONTACT_DECAL_RAIL_GROOVE;    /* railgun          */
    case 11: return R_AVFX_CONTACT_DECAL_ENERGY_SCORCH;  /* BFG              */
    default: return R_AVFX_CONTACT_DECAL_PUNCTURE;       /* generic          */
    }
}

float R_AvfxContact_DecalBaseSize(int style)
{
    /* Sized so damage reads as damage from a player's normal standing
     * distance: a bullet chip is small but not a pinprick, and an explosive
     * leaves a crater a body could lie in. */
    static const float sizes[R_AVFX_CONTACT_DECAL_COUNT] = {
        6.0f,   /* puncture        : one bullet                        */
        7.0f,   /* pellet          : one shotgun pellet                */
        9.0f,   /* pellet heavy    : one super shotgun pellet          */
        9.0f,   /* plasma          : blaster / hyperblaster burn       */
        5.0f,   /* plasma pock     : small energy pock                 */
        14.0f,  /* rail groove                                         */
        46.0f,  /* blast soot                                          */
        48.0f,  /* scorch                                              */
        104.0f  /* energy scorch                                       */
    };
    if (style < 0 || style >= R_AVFX_CONTACT_DECAL_COUNT)
        return sizes[0];
    return sizes[style];
}

/* Receiver attenuation per impact family.  Weapon marks use a multiplicative
 * blend, so these are material-retention factors rather than painted RGB:
 * 1 keeps the receiver, 0 chars it fully. */
static const float *cc_decal_tint(int style)
{
    static const float tints[R_AVFX_CONTACT_DECAL_COUNT][3] = {
        { 0.32f, 0.28f, 0.25f },  /* puncture      : dark chip             */
        { 0.36f, 0.30f, 0.25f },  /* cluster       : dark chips            */
        { 0.30f, 0.26f, 0.23f },  /* cluster heavy                          */
        { 0.55f, 0.32f, 0.18f },  /* plasma        : warm char             */
        { 0.58f, 0.35f, 0.20f },  /* plasma pock                            */
        { 0.30f, 0.34f, 0.48f },  /* rail groove   : cold burnt gouge      */
        { 0.56f, 0.49f, 0.42f },  /* blast soot    : excavated stone/soot   */
        { 0.50f, 0.44f, 0.38f },  /* scorch        : deep charred material  */
        { 0.46f, 0.52f, 0.56f },  /* energy scorch : cold energy-char      */
    };
    if (style < 0 || style >= R_AVFX_CONTACT_DECAL_COUNT)
        return tints[0];
    return tints[style];
}

/* ------------------------------------------------------------------ */
/* Base-monster death frames (TZ 6.4 evidence 3).                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *path;
    int first, last;
} cc_death_frames_t;

/* Keyed by EXACT model path.  Values are the stock base-game death animation
 * ranges; an unknown model simply has no frame evidence and falls back to the
 * other three evidence sources. */
static const cc_death_frames_t cc_death_table[] = {
    { "models/monsters/soldier/tris.md2",   246, 295 },
    { "models/monsters/infantry/tris.md2",  190, 241 },
    { "models/monsters/gunner/tris.md2",    216, 260 },
    { "models/monsters/tank/tris.md2",      241, 276 },
    { "models/monsters/gladiatr/tris.md2",  164, 186 },
    { "models/monsters/parasite/tris.md2",  102, 121 },
    { "models/monsters/flipper/tris.md2",    38,  75 },
    { "models/monsters/berserk/tris.md2",   170, 202 },
    { "models/monsters/mutant/tris.md2",    173, 199 },
    { "models/monsters/brain/tris.md2",     140, 175 },
    { "models/monsters/float/tris.md2",      36,  66 },
    { "models/monsters/flyer/tris.md2",     118, 134 },
    { "models/monsters/hover/tris.md2",     100, 120 },
    { "models/monsters/medic/tris.md2",     176, 205 },
    { "models/monsters/chick/tris.md2",     146, 191 },
    { "models/monsters/insane/tris.md2",     55, 116 },
    { "models/monsters/bitch/tris.md2",     162, 195 },
    { "models/monsters/jorg/tris.md2",       98, 148 },
    { "models/monsters/boss2/tris.md2",     169, 219 },
    { "models/monsters/boss3/rider/tris.md2", 0,   0 },
};

#define CC_DEATH_TABLE_COUNT ((int)(sizeof(cc_death_table) / sizeof(cc_death_table[0])))

bool R_AvfxContact_MonsterDeathFrames(const char *model_path,
                                      int *first, int *last)
{
    if (!model_path || !*model_path)
        return false;
    for (int i = 0; i < CC_DEATH_TABLE_COUNT; i++) {
        if (Q_stricmp(model_path, cc_death_table[i].path))
            continue;
        if (cc_death_table[i].last <= cc_death_table[i].first)
            return false;       /* no usable range for this model */
        if (first) *first = cc_death_table[i].first;
        if (last)  *last  = cc_death_table[i].last;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Shaders.                                                            */
/* ------------------------------------------------------------------ */

static const char cc_particle_vs[] =
    "layout(location = 0) in vec2 a_corner;\n"
    "layout(location = 1) in vec3 a_origin;\n"
    "layout(location = 2) in vec3 a_prev;\n"
    "layout(location = 3) in vec4 a_params;\n"   /* size, fade, seed, kind */
    "uniform mat3 u_view_rot;\n"
    "uniform mat4 u_proj;\n"
    "uniform vec3 u_view_origin;\n"
    "out vec2 v_local;\n"
    "out float v_fade;\n"
    "out float v_seed;\n"
    "out float v_kind;\n"
    "out float v_stretch;\n"
    "void main(){\n"
    "  vec3 rel = a_origin - u_view_origin;\n"
    "  vec3 vs = u_view_rot * rel;\n"
    "  vec3 motion = a_origin - a_prev;\n"
    "  vec3 mv = u_view_rot * motion;\n"
    /* A fast droplet elongates along its own screen motion: a filament, not a
     * round dot.  The stretch is bounded so it can never become a streak. */
    "  vec2 dir = vec2(mv.x, mv.y);\n"
    "  float speed = length(dir);\n"
    "  float stretch = clamp(speed * 0.35, 0.0, 2.5);\n"
    "  vec2 axis = speed > 0.001 ? dir / speed : vec2(1.0, 0.0);\n"
    "  vec2 perp = vec2(-axis.y, axis.x);\n"
    "  float s = a_params.x;\n"
    "  vec2 off = axis * (a_corner.x * s * (1.0 + stretch))\n"
    "           + perp * (a_corner.y * s);\n"
    "  vs.xy += off;\n"
    "  v_local = a_corner;\n"
    "  v_fade = a_params.y;\n"
    "  v_seed = a_params.z;\n"
    "  v_kind = a_params.w;\n"
    "  v_stretch = stretch;\n"
    "  gl_Position = u_proj * vec4(vs, 1.0);\n"
    "}\n";

static const char cc_particle_fs[] =
    "in vec2 v_local;\n"
    "in float v_fade;\n"
    "in float v_seed;\n"
    "in float v_kind;\n"
    "in float v_stretch;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform vec2 u_atlas_tiles;\n"
    "uniform vec4 u_blood;\n"
    "out vec4 o_frag;\n"
    "float h21(vec2 p){ return fract(sin(dot(p, vec2(127.1,311.7)))*43758.5453); }\n"
    "void main(){\n"
    "  float r = length(v_local);\n"
    "  if (r > 1.0) discard;\n"
    "  vec2 uv = v_local * 0.5 + 0.5;\n"
    /* One atlas tile per record, chosen deterministically from its seed, so a
     * burst is never a field of identical sprites. */
    "  float tile = floor(h21(vec2(v_seed, 3.7)) * (u_atlas_tiles.x*u_atlas_tiles.y));\n"
    "  vec2 tile_xy = vec2(mod(tile, u_atlas_tiles.x), floor(tile/u_atlas_tiles.x));\n"
    "  vec4 tex = texture(u_atlas, (uv + tile_xy) / u_atlas_tiles);\n"
    "  float mask = tex.a;\n"
    "  float alpha;\n"
    "  vec3 col;\n"
    "  if (v_kind < 0.5) {\n"                        /* blood droplet */
    "    col = u_blood.rgb * (0.72 + 0.5 * tex.r);\n"
    "    alpha = mask * u_blood.a * v_fade;\n"
    "    alpha *= 1.0 - 0.25 * v_stretch;\n"         /* a filament thins out  */
    "  } else if (v_kind < 1.5) {\n"                  /* vapor / residue mote  */
    "    col = mix(vec3(0.18,0.17,0.16), vec3(0.62,0.60,0.58), tex.r);\n"
    "    alpha = mask * 0.55 * v_fade;\n"
    "  } else {\n"                                    /* surface debris */
    "    float chip = clamp(0.18 + tex.r * 0.42 + tex.g * 0.18, 0.10, 0.70);\n"
    "    col = vec3(chip * 0.72, chip * 0.66, chip * 0.58);\n"
    "    alpha = mask * smoothstep(0.0, 0.18, v_fade);\n"
    "  }\n"
    "  if (alpha <= 0.004) discard;\n"
    "  o_frag = vec4(col, alpha);\n"
    "}\n";

/* World-space fan surfaces.  Blood stains and weapon impact marks share one
 * Interface — a clipped fan on a real receiver with a mask atlas and a wet/dry
 * material response — so they share one program (TZ 10.2: do not create a
 * redundant program merely to match a name). */
static const char cc_decal_vs[] =
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec2 a_st;\n"
    "layout(location = 2) in vec4 a_rgba;\n"
    "layout(location = 3) in vec4 a_mat;\n"   /* style, wetness, roughness, seed */
    "layout(location = 4) in vec3 a_receiver_normal;\n"
    "layout(location = 5) in vec3 a_receiver_axis_u;\n"
    "uniform mat4 u_proj;\n"
    "uniform mat3 u_view_rot;\n"
    "uniform vec3 u_view_origin;\n"
    "out vec2 v_st;\n"
    "out vec4 v_rgba;\n"
    /* Discrete identity (tile/style/seed) is decided once per fan on the
     * CPU and travels FLAT: a smoothly interpolated packed float decoded
     * with floor/fract in the fragment stage can flip identity per pixel. */
    "flat out vec4 v_mat;\n"
    "out vec3 v_vs;\n"
    "out vec3 v_world;\n"
    "flat out vec3 v_receiver_normal;\n"
    "flat out vec3 v_receiver_axis_u;\n"
    "void main(){\n"
    "  vec3 vs = u_view_rot * (a_pos - u_view_origin);\n"
    /* A blood mask is seed-rotated once per fan VERTEX.  Doing the same
     * sin/cos in the fragment shader made a large grown pool evaluate two
     * transcendental functions for every covered pixel (millions at the
     * PO's 5160x2160), which is exactly the view-dependent cost profile of
     * the reported freeze.  Linear interpolation preserves the rotation. */
    "  v_st = a_st;\n"
    "  if (a_mat.x < -0.5) {\n"
    "    float bloodSeed = fract(a_mat.w * 0.0007326);\n"
    "    float bloodCa = cos(bloodSeed * 6.2831853);\n"
    "    float bloodSa = sin(bloodSeed * 6.2831853);\n"
    "    vec2 bloodD = a_st - vec2(0.5);\n"
    "    v_st = vec2(0.5) + mat2(bloodCa, -bloodSa, bloodSa, bloodCa) * bloodD;\n"
    "  }\n"
    "  v_rgba = a_rgba;\n"
    "  v_mat = a_mat;\n"
    "  v_vs = vs;\n"
    "  v_world = a_pos;\n"
    "  v_receiver_normal = a_receiver_normal;\n"
    "  v_receiver_axis_u = a_receiver_axis_u;\n"
    "  gl_Position = u_proj * vec4(vs, 1.0);\n"
    "}\n";

/* One program serves both families on the surface fan.
 *
 * style >= 0  : a weapon impact MARK.  tex.r is a depth field (0 = the bottom
 *               of the crater, 1 = the raised chipped rim), so the mark reads
 *               as damage with depth instead of paint: the centre goes dark
 *               and an asymmetric cavity normal supplies the depth cue.  All
 *               highlights remain relative to the dark char/material tint;
 *               an explosion must never manufacture a white painted fringe.
 * style <  0  : a BLOOD sheet, and -(style) - 1 selects the atlas tile.  The
 *               outline is wobbled per seed and the disc fades before the fan
 *               boundary, so sheets differ from each other and none of them
 *               ends on the hard straight cut of a clipped ray.
 */
static const char cc_decal_fs[] =
    "in vec2 v_st;\n"
    "in vec4 v_rgba;\n"
    "flat in vec4 v_mat;\n"
    "in vec3 v_vs;\n"
    "in vec3 v_world;\n"
    "flat in vec3 v_receiver_normal;\n"
    "flat in vec3 v_receiver_axis_u;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform vec2 u_atlas_tiles;\n"
    "uniform sampler2D u_reflect_color;\n"
    "uniform sampler2D u_reflect_depth;\n"
    "uniform mat4 u_reflect_vp;\n"
    "uniform vec4 u_reflect_params;\n" /* strength, quality, valid, distort */
    "uniform vec4 u_depth_proj;\n"    /* near, far, speed, time */
    "uniform vec3 u_view_origin;\n"
    "uniform float u_alpha_cut;\n"    /* >0: blood coverage stencil stamp */
    "uniform float u_pass;\n"         /* 0 pigment, 1 lift, 2 coverage write */
    "uniform float u_debug_tint;\n"   /* R49: 1 = colour each pass (diag)  */
    "uniform sampler2D u_planar;\n"     /* shared liquid planar capture (lift)  */
    "uniform vec4 u_planar_params;\n"   /* x valid, yz 1/scene size            */
    "uniform sampler2D u_coverage;\n" /* union coverage (lift pass)          */
    "uniform vec2 u_screen_inv;\n"    /* 1 / scene size                      */
    Q2PX_AVFX_PUDDLE_SSR_GLSL
    AVFX_LP_BLEND_GLSL
    "out vec4 o_frag;\n"
    "void main(){\n"
    /* Minification level from the tile-space footprint, taken FIRST so the
     * derivatives live in uniform control flow (before any discard).  The
     * atlas keeps a driver mip chain; sampling clamps the level and insets
     * the tile by one texel OF THAT LEVEL, so no bilinear tap ever crosses
     * into a neighbouring tile at any level. */
    "  vec2 atlas_px = vec2(textureSize(u_atlas, 0));\n"
    "  vec2 st_px = v_st * (atlas_px / u_atlas_tiles);\n"
    "  vec2 st_ddx = dFdx(st_px);\n"
    "  vec2 st_ddy = dFdy(st_px);\n"
    "  float atlas_lod = clamp(0.5 * log2(max(max(dot(st_ddx, st_ddx),\n"
    "                                            dot(st_ddy, st_ddy)),\n"
    "                                        1.0e-8)), 0.0, 4.0);\n"
    "  float packed_style = v_mat.x;\n"
    "  float seedf = fract(v_mat.w * 0.0007326);\n"
    "  vec2 d = v_st - vec2(0.5);\n"
    "  float r = clamp(length(d) * 2.0, 0.0, 1.4);\n"
    "  bool blood = packed_style < -0.5;\n"
    "  float style = blood ? packed_style : floor(packed_style + 0.001);\n"
    "  float oblique = blood ? 0.0 : clamp(fract(packed_style) * 4.0, 0.0, 1.0);\n"
    "  float variant = floor(seedf * 3.0);\n"
    "  float tile = blood ? (-style - 1.0) : style;\n"
    /* Preserve enum-indexed primary tiles 0..8; the spare atlas cells contain
     * two independently authored alternatives per explosive family. */
    "  if (!blood && style == 6.0 && variant > 0.5) tile = 8.0 + variant;\n"
    "  if (!blood && style == 7.0 && variant > 0.5) tile = 10.0 + variant;\n"
    "  if (!blood && style == 8.0 && variant > 0.5) tile = 12.0 + variant;\n"
    "  vec2 st = v_st;\n"
    "  mat2 damage_transform = mat2(1.0);\n"
    "  vec2 damage_scale = vec2(1.0);\n"
    "  if (!blood) {\n"
    /* At normal incidence the authored fracture gets a stable seed rotation.
     * At grazing incidence axis_u already follows the projected damage ray:
     * suppress that random rotation and stretch the fracture along the ray. */
    "    float angle = seedf * 6.2831853 * (1.0 - oblique);\n"
    "    float ca = cos(angle);\n"
    "    float sa = sin(angle);\n"
    "    damage_transform = mat2(ca, -sa, sa, ca);\n"
    "    damage_scale = vec2(mix(1.0, 0.58, oblique),\n"
    "                        mix(1.0, 1.08, oblique));\n"
    "    vec2 damage_ray_shape = damage_scale * (damage_transform * d);\n"
    "    st = vec2(0.5) + damage_ray_shape;\n"
    "  }\n"
    "  if (any(lessThan(st, vec2(0.0))) || any(greaterThan(st, vec2(1.0)))) discard;\n"
    "  vec2 tile_xy = vec2(mod(floor(tile + 0.5), u_atlas_tiles.x),\n"
    "                      floor(floor(tile + 0.5) / u_atlas_tiles.x));\n"
    /* The Contact atlases are deliberately level-0-only.  An explicit LOD
     * removes every implicit-derivative dependency across coverage discard
     * boundaries and prevents driver-specific fan-sector seams. */
    "  vec2 lod_texel = (u_atlas_tiles / atlas_px) * exp2(atlas_lod);\n"
    "  vec2 safe_st = clamp(st, lod_texel, vec2(1.0) - lod_texel);\n"
    "  vec4 tex = textureLod(u_atlas, (safe_st + tile_xy)\n"
    "                                 / u_atlas_tiles, atlas_lod);\n"
    "  float mask = tex.a;\n"
    "  if (mask <= 0.004) discard;\n"
    "  float wet = clamp(v_mat.y, 0.0, 1.0);\n"
    "  float rough = clamp(v_mat.z, 0.0, 2.0);\n"
    "  vec3 col;\n"
    "  float alpha;\n"
    "  if (blood) {\n"
    /* The irregular silhouette is already baked into the fan radii on the
     * client, so this is a plain soft edge - no trigonometry per pixel. */
    "    float edge = smoothstep(1.0, 0.42, r);\n"
    "    float body = 0.70 + 0.42 * tex.r;\n"
    "    col = v_rgba.rgb * body * mix(1.0, 0.86, wet);\n"
    "    alpha = mask * v_rgba.a * edge * mix(1.0, 1.10, wet);\n"
    /* Stencil-stamp mode: the receiver mask for reflected models is this
     * same fan, this same atlas alpha - a reflected model can only ever show
     * through pixels that are really blood.  Colour writes are off. */
    "    if (u_alpha_cut > 0.0) {\n"
    "      if (alpha < u_alpha_cut) discard;\n"
    "      o_frag = vec4(0.0);\n"
    "      return;\n"
    "    }\n"
    /* Contact owns only material eligibility and composition here.  The rain
     * puddle kernel owns receiver eligibility, reprojection, trace/refinement,
     * strict miss, edge confidence and the animated optical sample warp. */
    /* The reflection is computed in its OWN pass (u_pass 1) that the surface
     * pass runs once per covered pixel through a stencil bit: sheets stack
     * (Extra + long lifetimes lay a carpet of merged sheets), and marching
     * the SSR for every stacked layer multiplied the work of one rain
     * puddle by the layer count (PO 2026-08-28 14:06: 260 -> 50-100 fps
     * facing a pool) and summed the lift layer by layer into blown, moving
     * patches.  The pigment pass (u_pass 0) never touches the kernel. */
    "    vec3 wn = normalize(v_receiver_normal);\n"
    /* Coverage write (u_pass 2): the sheet's own coverage into the R8 union
     * target under GL_MAX, so the lift pass can weight every pixel by the
     * union of all sheets instead of the first sheet's holey mask. */
    "    if (u_pass > 1.5) {\n"
    "      if (alpha <= 0.004) discard;\n"
    "      o_frag = vec4(alpha, 0.0, 0.0, 1.0);\n"
    "      return;\n"
    "    }\n"
    "    if (u_pass > 0.5) {\n"
    "      if (alpha <= 0.004) discard;\n"
    "      float cov = texture(u_coverage, gl_FragCoord.xy * u_screen_inv).r;\n"
    "      vec3 refl_rgb = vec3(0.0);\n"
    "      float refl_w = 0.0;\n"
    "      if (rough > 0.0 && u_reflect_params.x > 0.001\n"
    "          && u_reflect_params.z > 0.5) {\n"
    "      vec3 vd = normalize(v_world - u_view_origin);\n"
    "      vec3 rd = reflect(vd, wn);\n"
    "      int q = int(clamp(u_reflect_params.y, 0.0, 3.0) + 0.5);\n"
    "      float amt = clamp(u_reflect_params.w, 0.0, 1.0);\n"
    "      vec2 texel = 1.0 / vec2(textureSize(u_reflect_color, 0));\n"
    "      vec4 ssr = q2px_avfx_puddle_ssr(\n"
    "          u_reflect_color, u_reflect_depth, u_reflect_vp,\n"
    "          v_world, rd, wn, u_view_origin,\n"
    "          u_depth_proj.x, u_depth_proj.y, q,\n"
    "          0.0, 1.0, texel * (1.35 * amt),\n"
    "          u_depth_proj.z, u_depth_proj.w);\n"
    /* Blood is a dark dielectric liquid, not a mirror: a Schlick sheen
     * (F0 0.06, rising to the user strength only at grazing angles) keeps
     * the pigment dominant.  The same weight applies on a trace MISS
     * against the darkened pigment, so a hit/miss border moving with the
     * camera changes brightness a little and never swaps the pool between
     * blood and reflected scene (the former 0.88 mirror weight did). */
    /* The reflection is a SURFACE term added on top of the subsurface
     * pigment: it can brighten the pool with a light or a pale wall, it can
     * never darken it.  A darker-than-blood reflection (crate side, ceiling)
     * therefore adds nothing, so no dark patch slides across the pool as the
     * camera moves (PO 2026-08-28 videos 02/03); a miss adds nothing too. */
    /* The SAME Fresnel curve the accepted rain puddle uses (0.22 + 0.78 *
     * (1-cos)^2, capped 0.88), scaled by the user strength: the PO could
     * barely see blood reflections at maximum strength under the previous
     * dielectric F0 (0.06 at normal incidence).  Additive lift only, so a
     * strong reflection still never darkens the pigment. */
    "        float cosv = clamp(dot(-vd, wn), 0.0, 1.0);\n"
    "        float fresnel = 0.22 + 0.78 * pow(1.0 - cosv, 2.0);\n"
    "        float rw = clamp(fresnel * u_reflect_params.x, 0.0, 0.88);\n"
    /* The SAME composition as the accepted rain puddle: the pixel is mixed
     * toward the reflected scene by the Fresnel weight, once per pixel
     * (this pass), only where the trace hit - a miss leaves the pigment.
     * The additive-only lift of round 3 could not show grey architecture
     * over saturated red (PO 16:10 - reflections barely visible). */
    "        refl_rgb = ssr.rgb;\n"
    "        refl_w = rw * clamp(ssr.a, 0.0, 1.0);\n"
    /* Codex directive 2026-08-29 (camera-pitch reflection loss): with a valid
     * planar capture of this sheet's plane the reflected planar scene is the
     * BASE and the SSR hit only refines it; the shared confidence blend
     * (avfx_liquid_planar_policy.h) keeps the total reflection weight at 1 as
     * the ray approaches / leaves the snapshot boundary, so the pool can never
     * drop to plain pigment merely because the reflected ray is off-screen. */
    "        if (u_planar_params.x > 0.5) {\n"
    "          vec3 lp_planar = texture(u_planar, gl_FragCoord.xy * u_planar_params.yz).rgb;\n"
    "          vec2 lpw = q2px_avfx_lp_blend(u_planar_params.x, clamp(ssr.a, 0.0, 1.0));\n"
    "          float lpt = max(lpw.x + lpw.y, 0.0001);\n"
    "          refl_rgb = (ssr.rgb * lpw.x + lp_planar * lpw.y) / lpt;\n"
    "          refl_w = rw * lpt;\n"
    "        }\n"
    "      }\n"
    /* Alpha-blended target: dst = mix(dst, scene, refl_w * union coverage). */
    "      o_frag = vec4(refl_rgb, refl_w * cov);\n"
    "      if (u_debug_tint > 0.5) o_frag = vec4(1.0, 0.0, 1.0, max(refl_w * cov, 0.35));\n"
    "      return;\n"
    "    }\n"
    "  } else {\n"
    /* Damage is composed as a receiver-relative relief factor, using the same
     * accepted cross-section cues as Surface Cracks: paired lit/shadow walls,
     * a narrow lip, contact AO, and a wider slab step.  It remains
     * multiplicative, so the receiver supplies the colour and lighting. */
    "    vec3 receiverNormal = normalize(v_receiver_normal);\n"
    "    vec3 tangent = normalize(v_receiver_axis_u);\n"
    "    vec3 bitangent = normalize(cross(receiverNormal,tangent));\n"
    /* A surface decal cannot change geometric silhouette.  The former
     * view-ray UV shift only moved its coverage/depth as the camera moved,
     * creating a camera-dependent strip; depth is now an invariant height
     * field and affects lighting only. */
    "    float depth = tex.r;\n"
    /* Relief taps step one texel of the SAME level and stay one texel
     * inside the tile, so the height gradient never reads a neighbour. */
    "    vec2 local_texel = lod_texel;\n"
    "    vec2 lo_st = 2.0 * local_texel;\n"
    "    vec2 hi_st = vec2(1.0) - 2.0 * local_texel;\n"
    "    vec2 sx0 = clamp(st - vec2(local_texel.x, 0.0), lo_st, hi_st);\n"
    "    vec2 sx1 = clamp(st + vec2(local_texel.x, 0.0), lo_st, hi_st);\n"
    "    vec2 sy0 = clamp(st - vec2(0.0, local_texel.y), lo_st, hi_st);\n"
    "    vec2 sy1 = clamp(st + vec2(0.0, local_texel.y), lo_st, hi_st);\n"
    "    float hx0 = textureLod(u_atlas, (sx0 + tile_xy) / u_atlas_tiles, atlas_lod).r;\n"
    "    float hx1 = textureLod(u_atlas, (sx1 + tile_xy) / u_atlas_tiles, atlas_lod).r;\n"
    "    float hy0 = textureLod(u_atlas, (sy0 + tile_xy) / u_atlas_tiles, atlas_lod).r;\n"
    "    float hy1 = textureLod(u_atlas, (sy1 + tile_xy) / u_atlas_tiles, atlas_lod).r;\n"
    /* st = S*R*local, so a height gradient sampled in st-space returns to
     * the receiver basis through (S*R)^T = R^T*S.  Using it untransformed
     * made the lit/shadow wall disagree with the rotated, grazing-hit shape. */
    "    vec2 depth_grad_st = vec2(hx1 - hx0, hy1 - hy0) * 8.5;\n"
    "    vec2 depth_grad = transpose(damage_transform)\n"
    "                    * (damage_scale * depth_grad_st);\n"
    "    vec3 worldLight = normalize(vec3(-0.42, -0.55, 0.72));\n"
    "    vec2 lightPlane = vec2(dot(worldLight,tangent),\n"
    "                           dot(worldLight,bitangent));\n"
    "    float lightPlaneLen = length(lightPlane);\n"
    "    lightPlane = lightPlaneLen > 1e-4\n"
    "               ? lightPlane/lightPlaneLen : vec2(1.0,0.0);\n"
    "    float gradLen = length(depth_grad);\n"
    "    vec2 gradDir = gradLen > 1e-5\n"
    "                 ? depth_grad/gradLen : vec2(0.0);\n"
    "    float wallSide = dot(gradDir,lightPlane);\n"
    "    float recession = clamp((0.50 - depth) * 2.0, 0.0, 1.0);\n"
    "    float rimRelief = clamp((depth - 0.50) * 4.0, 0.0, 1.0);\n"
    "    float wallSlope = clamp(gradLen * 0.72, 0.0, 1.0);\n"
    "    float damageR = clamp(length(st - vec2(0.5)) * 2.0, 0.0, 1.4);\n"
    "    float litWall = wallSlope*clamp(-wallSide,0.0,1.0);\n"
    "    float shadowWall = wallSlope*clamp(wallSide,0.0,1.0);\n"
    /* Soot/char owns the weapon tint.  The intact receiver and exposed walls
     * start neutral, otherwise a 0.5 tint suppresses every highlight before
     * the multiplicative blend reaches the framebuffer. */
    "    float charAmount = clamp(tex.b*(1.0-recession)*(1.0-rimRelief)*0.58,\n"
    "                             0.0,0.82);\n"
    "    vec3 baseAtten = mix(vec3(1.0), v_rgba.rgb, charAmount);\n"
    /* Broad bowl occlusion plus paired walls produce a readable section even
     * at normal incidence; neither term depends on the camera direction. */
    "    float craterCore = pow(recession,0.72)*(0.48+0.22*(1.0-tex.g));\n"
    "    baseAtten *= 1.0-craterCore;\n"
    "    baseAtten *= 1.0-0.48*shadowWall;\n"
    /* Height owns every volume cue.  Alpha is coverage only; deriving a fake
     * fracture graph from its edge produced the repeated signature-like marks. */
    "    float craterLip = rimRelief*clamp(-wallSide,0.0,1.0)\n"
    "                    *(0.20+0.80*wallSlope);\n"
    "    float craterAO = 0.22*shadowWall*(0.30+0.70*recession);\n"
    /* Surface Cracks also carries a wide low-amplitude step across the break.
     * Here the authored HEIGHT field owns its support: only a real slope/rim
     * can create the step, and the fixed world-light side makes it camera
     * invariant.  The opposite side receives the matching restrained shade. */
    "    float craterSlab = (-wallSide)*0.075*wallSlope\n"
    "                      *(0.35+0.65*rimRelief)\n"
    "                      *(1.0-0.65*recession);\n"
    "    baseAtten *= 1.0-clamp(craterAO,0.0,0.34);\n"
    "    baseAtten *= 0.94+0.12*tex.g;\n"
    "    baseAtten *= mix(1.0,0.84,wet);\n"
    "    baseAtten *= mix(1.0,0.94,\n"
    "        clamp(rough-1.0,0.0,1.0)*tex.b);\n"
    /* Preserve the paired lit/shadow walls which make Surface Cracks read as
     * a cavity.  This is receiver-relative multiplication, not additive white
     * paint; the 1.25 ceiling is deliberately below the accepted Cracks
     * family's 1.60 wall-light bound. */
    "    float reliefGain = max(0.0,1.0+0.58*litWall\n"
    "                           +0.32*craterLip+craterSlab);\n"
    "    vec3 receiverFactor = baseAtten*reliefGain;\n"
    "    col = receiverFactor;\n"
    "    float damageOpacity = clamp(0.30+0.46*sqrt(recession)\n"
    "                              +0.18*wallSlope+0.18*rimRelief,\n"
    "                              0.30,0.86);\n"
    "    alpha = mask*v_rgba.a*(1.0 - smoothstep(0.86, 1.02, damageR))\n"
    "          * damageOpacity;\n"
    "  }\n"
    "  if (alpha <= 0.004) discard;\n"
    /* The decal draw uses DST_COLOR.  Premultiply an attenuation factor by
     * coverage so the blend becomes dst*(1-alpha + alpha*factor): every
     * receiver keeps its own albedo and even a nearly black wall can never
     * be painted into the PO's milk-white plate. */
    /* A multiplicative mark may carry bounded directional relief, but it can
     * never paint a fixed white fringe: all lift remains proportional to the
     * already-lit receiver destination. */
    "  if (!blood) col = clamp(col,vec3(0.0),vec3(1.25))*alpha;\n"
    "  o_frag = vec4(col, clamp(alpha, 0.0, 1.0));\n"
    "  if (u_debug_tint > 0.5) o_frag = vec4(0.0, 1.0, 0.0, clamp(alpha, 0.0, 1.0));\n"
    "}\n";

/* The wound program consumes already-transformed world positions, so the mark
 * follows whatever pose the alias path produced this frame. */
static const char cc_wound_fs[] =
    "in vec2 v_st;\n"
    "in vec4 v_rgba;\n"
    "flat in vec4 v_mat;\n"   /* pairs with the shared decal vertex stage */
    "uniform sampler2D u_atlas;\n"
    "uniform float u_debug_tint;\n"
    "uniform vec2 u_atlas_tiles;\n"
    "out vec4 o_frag;\n"
    "void main(){\n"
    "  vec2 tile_xy = vec2(mod(floor(v_mat.x + 0.5), u_atlas_tiles.x),\n"
    "                      floor(floor(v_mat.x + 0.5) / u_atlas_tiles.x));\n"
    "  vec4 tex = texture(u_atlas, (v_st + tile_xy) / u_atlas_tiles);\n"
    "  float mask = tex.a;\n"
    "  if (mask <= 0.01) discard;\n"
    /* A fresh wound is wet and glossy; it dries and darkens with age. */
    "  float age = clamp(v_mat.y, 0.0, 1.0);\n"
    "  vec3 col = v_rgba.rgb * (0.55 + 0.6 * tex.r) * mix(1.15, 0.62, age);\n"
    "  float alpha = mask * v_rgba.a;\n"
    "  if (alpha <= 0.004) discard;\n"
    "  o_frag = vec4(col, alpha);\n"
    "  if (u_debug_tint > 0.5) o_frag = vec4(0.0, 1.0, 1.0, alpha);\n"
    "}\n";

static const char cc_haze_fs[] =
    "in vec2 v_local;\n"
    "in float v_fade;\n"
    "in float v_seed;\n"
    "in float v_kind;\n"
    "in float v_stretch;\n"
    "uniform sampler2D u_scene;\n"
    "uniform vec2 u_screen_inv;\n"
    "out vec4 o_frag;\n"
    "float h21(vec2 p){ return fract(sin(dot(p, vec2(127.1,311.7)))*43758.5453); }\n"
    "float vn(vec2 p){ vec2 i=floor(p),f=fract(p); f=f*f*(3.0-2.0*f);\n"
    "  float a=h21(i),b=h21(i+vec2(1,0)),c=h21(i+vec2(0,1)),d=h21(i+vec2(1,1));\n"
    "  return mix(mix(a,b,f.x),mix(c,d,f.x),f.y); }\n"
    "void main(){\n"
    "  float r = length(v_local);\n"
    "  if (r > 1.0) discard;\n"
    "  float body = smoothstep(1.0, 0.25, r);\n"
    "  float n = vn(v_local * 6.0 + v_seed * 11.0) - 0.5;\n"
    "  vec2 uv = gl_FragCoord.xy * u_screen_inv;\n"
    "  uv += vec2(n, vn(v_local*7.0 + v_seed*3.0) - 0.5) * 0.012 * body * v_fade;\n"
    "  vec3 col = texture(u_scene, clamp(uv, 0.001, 0.999)).rgb;\n"
    "  float a = body * v_fade * 0.85;\n"
    "  if (a <= 0.004) discard;\n"
    "  o_frag = vec4(col, a);\n"
    "}\n";

/* ------------------------------------------------------------------ */
/* Program construction.                                               */
/* ------------------------------------------------------------------ */

static GLuint cc_compile(GLenum stage, const char *const *parts, int n,
                         const char *label)
{
    GLuint s = qglCreateShader(stage);
    GLint ok = 0;

    if (!s)
        return 0;
    qglShaderSource(s, n, parts, NULL);
    qglCompileShader(s);
    qglGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        qglGetShaderInfoLog(s, sizeof(log), NULL, log);
        Com_EPrintf("AVFX contact: %s %s shader compile failed: %s\n", label,
                    stage == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        qglDeleteShader(s);
        return 0;
    }
    return s;
}

static bool cc_link(avfx_cc_program_t *out, const char *vs_src,
                    const char *fs_src, const char *const *attribs,
                    int attrib_count, const char *label)
{
    const char *ver = gl_config.ver_es ? "#version 300 es\n"
                                       : "#version 330 core\n";
    const char *vs_parts[2] = { ver, vs_src };
    const char *fs_parts[3] = { ver, "precision highp float;\n", fs_src };
    GLuint v, f, p;
    GLint ok = 0;

    if (out->prog)
        return true;

    /* Record the exact full source ONCE; both the cache lookup and the later
     * post-first-draw save use these strings, so the binary key can never
     * drift from the program that actually drew (Family B named cache). */
    out->id = label;
    Q_snprintf(out->vsrc, sizeof(out->vsrc), "%s%s", ver, vs_src);
    Q_snprintf(out->fsrc, sizeof(out->fsrc), "%s%s%s", ver,
               "precision highp float;\n", fs_src);

    /* A saved binary skips the whole compile and link on a warm start. */
    p = GL_ShaderBinaryTryLoadNamed(out->id, out->vsrc, out->fsrc);
    if (p) {
        out->prog = p;
        out->saved = true;
        goto resolve_locations;
    }

    v = cc_compile(GL_VERTEX_SHADER, vs_parts, 2, label);
    f = v ? cc_compile(GL_FRAGMENT_SHADER, fs_parts, 3, label) : 0;
    if (!v || !f) {
        if (v) qglDeleteShader(v);
        if (f) qglDeleteShader(f);
        return false;
    }
    p = qglCreateProgram();
    qglAttachShader(p, v);
    qglAttachShader(p, f);
    for (int i = 0; i < attrib_count; i++)
        qglBindAttribLocation(p, (GLuint)i, attribs[i]);
    GL_ShaderBinaryRetrievableHint(p);
    qglLinkProgram(p);
    qglGetProgramiv(p, GL_LINK_STATUS, &ok);
    qglDeleteShader(v);
    qglDeleteShader(f);
    if (!ok) {
        char log[1024];
        qglGetProgramInfoLog(p, sizeof(log), NULL, log);
        Com_EPrintf("AVFX contact: %s link failed: %s\n", label, log);
        qglDeleteProgram(p);
        return false;
    }
    out->prog = p;
    GL_ShaderBinarySaveNamed(out->id, p, out->vsrc, out->fsrc);
    out->saved = true;

resolve_locations:
    p = out->prog;
    out->loc_view_rot    = qglGetUniformLocation(p, "u_view_rot");
    out->loc_proj        = qglGetUniformLocation(p, "u_proj");
    out->loc_view_origin = qglGetUniformLocation(p, "u_view_origin");
    out->loc_time        = qglGetUniformLocation(p, "u_time");
    out->loc_atlas       = qglGetUniformLocation(p, "u_atlas");
    out->loc_atlas_tiles = qglGetUniformLocation(p, "u_atlas_tiles");
    out->loc_blood       = qglGetUniformLocation(p, "u_blood");
    out->loc_scene       = qglGetUniformLocation(p, "u_scene");
    out->loc_screen_inv  = qglGetUniformLocation(p, "u_screen_inv");
    out->loc_reflect_color = qglGetUniformLocation(p, "u_reflect_color");
    out->loc_reflect_depth = qglGetUniformLocation(p, "u_reflect_depth");
    out->loc_reflect_vp = qglGetUniformLocation(p, "u_reflect_vp");
    out->loc_reflect_params = qglGetUniformLocation(p, "u_reflect_params");
    out->loc_depth_proj = qglGetUniformLocation(p, "u_depth_proj");
    out->loc_alpha_cut = qglGetUniformLocation(p, "u_alpha_cut");
    out->loc_pass = qglGetUniformLocation(p, "u_pass");
    out->loc_coverage = qglGetUniformLocation(p, "u_coverage");
    out->loc_planar = qglGetUniformLocation(p, "u_planar");
    out->loc_planar_params = qglGetUniformLocation(p, "u_planar_params");
    out->loc_debug_tint = qglGetUniformLocation(p, "u_debug_tint");
    return true;
}

static bool cc_build_programs(void)
{
    static const char *particle_attribs[4] =
        { "a_corner", "a_origin", "a_prev", "a_params" };
    static const char *fan_attribs[6] = {
        "a_pos", "a_st", "a_rgba", "a_mat", "a_receiver_normal",
        "a_receiver_axis_u"
    };

    if (cr.init_failed)
        return false;
    if (!qglCreateProgram || !qglGenVertexArrays || !qglVertexAttribDivisor
        || !qglDrawElementsInstanced) {
        cr.init_failed = true;
        return false;
    }

    if (!cc_link(&cr.particle, cc_particle_vs, cc_particle_fs,
                 particle_attribs, 4, "avfx_contact_particle")
        || !cc_link(&cr.decal, cc_decal_vs, cc_decal_fs, fan_attribs, 6,
                    "avfx_contact_decal")
        || !cc_link(&cr.wound, cc_decal_vs, cc_wound_fs, fan_attribs, 6,
                    "avfx_contact_model_decal")) {
        cr.init_failed = true;
        return false;
    }

    /* Optional heat shimmer.  A failure here is NOT a family failure: the
     * capability simply stays unavailable and nothing else changes. */
    if (!cr.haze.prog)
        cc_link(&cr.haze, cc_particle_vs, cc_haze_fs, particle_attribs, 4,
                "avfx_contact_heat_haze");
    return true;
}

/* The heat shimmer is a REAL screen-space refraction: it needs a snapshot of
 * the live scene colour, which needs the postprocess framebuffer chain and the
 * blit entry points.  When any of that is unavailable the program stays unused
 * and the family behaves exactly as if the shimmer had never been requested —
 * a clean no-op, never a fallback that changes the rest of the effect
 * (TZ 10.2).
 *
 * This is the BACKEND CAPABILITY, which is stable and therefore honest to
 * report from the console.  Whether the snapshot can be taken on a PARTICULAR
 * frame additionally needs a bound framebuffer, and that is checked at draw
 * time instead — mirroring a per-frame condition into a status row would make
 * the diagnostic say "unsupported" merely because it was typed outside a
 * render frame. */
bool R_AvfxContact_HeatHazeSupported(void)
{
    return cr.haze.prog != 0 && cr.haze_fbo != 0 && cr.haze_tex != 0
        && qglBlitFramebuffer != NULL && qglReadBuffer != NULL;
}

/* ------------------------------------------------------------------ */
/* Buffers.                                                            */
/* ------------------------------------------------------------------ */

static bool cc_ensure_particle_buffers(int need_floats)
{
    if (!cr.particle_vao) {
        qglGenVertexArrays(1, &cr.particle_vao);
        qglGenBuffers(1, &cr.particle_inst_vbo);
        qglGenBuffers(1, &cr.particle_quad_vbo);
        qglGenBuffers(1, &cr.particle_ebo);
        cr.particle_inst_floats = 0;
    }
    if (!cr.particle_vao || !cr.particle_inst_vbo || !cr.particle_quad_vbo
        || !cr.particle_ebo)
        return false;

    qglBindVertexArray(cr.particle_vao);
    if (cr.particle_inst_floats == 0) {
        static const GLfloat corners[8] = { -1,-1,  1,-1,  1,1,  -1,1 };
        static const GLushort indices[6] = { 0,1,2, 0,2,3 };
        qglBindBuffer(GL_ARRAY_BUFFER, cr.particle_quad_vbo);
        qglBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners,
                      GL_STATIC_DRAW);
        qglEnableVertexAttribArray(0);
        qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE,
                               2 * sizeof(GLfloat), (void *)0);
        qglVertexAttribDivisor(0, 0);
        qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, cr.particle_ebo);
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices,
                      GL_STATIC_DRAW);
    }

    qglBindBuffer(GL_ARRAY_BUFFER, cr.particle_inst_vbo);
    if (need_floats > cr.particle_inst_floats) {
        qglBufferData(GL_ARRAY_BUFFER,
                      (GLsizeiptr)need_floats * sizeof(GLfloat), NULL,
                      GL_DYNAMIC_DRAW);
        cr.particle_inst_floats = need_floats;
    }
    {
        const GLsizei stride = AVFX_CC_PARTICLE_FLOATS * sizeof(GLfloat);
        static const GLint widths[3] = { 3, 3, 4 };
        static const size_t offs[3] = { 0, 3, 6 };
        for (GLuint slot = 1; slot <= 3; slot++) {
            qglEnableVertexAttribArray(slot);
            qglVertexAttribPointer(slot, widths[slot - 1], GL_FLOAT, GL_FALSE,
                                   stride,
                                   (void *)(offs[slot - 1] * sizeof(GLfloat)));
            qglVertexAttribDivisor(slot, 1);
        }
    }
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    return true;
}

static void cc_fan_layout(void)
{
    const GLsizei stride = AVFX_CC_FAN_FLOATS * sizeof(GLfloat);
    static const GLint widths[6] = { 3, 2, 4, 4, 3, 3 };
    static const size_t offs[6] = { 0, 3, 5, 9, 13, 16 };
    for (GLuint slot = 0; slot < 6; slot++) {
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, widths[slot], GL_FLOAT, GL_FALSE, stride,
                               (void *)(offs[slot] * sizeof(GLfloat)));
        qglVertexAttribDivisor(slot, 0);
    }
}

static bool cc_ensure_fan_buffers(int need_floats)
{
    if (!cr.fan_vao) {
        qglGenVertexArrays(1, &cr.fan_vao);
        qglGenBuffers(1, &cr.fan_vbo);
        cr.fan_floats = 0;
    }
    if (!cr.fan_vao || !cr.fan_vbo)
        return false;
    qglBindVertexArray(cr.fan_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.fan_vbo);
    if (need_floats > cr.fan_floats) {
        qglBufferData(GL_ARRAY_BUFFER,
                      (GLsizeiptr)need_floats * sizeof(GLfloat), NULL,
                      GL_DYNAMIC_DRAW);
        cr.fan_floats = need_floats;
    }
    cc_fan_layout();
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

static bool cc_ensure_wound_buffers(int need_floats)
{
    if (!cr.wound_vao) {
        qglGenVertexArrays(1, &cr.wound_vao);
        qglGenBuffers(1, &cr.wound_vbo);
        cr.wound_floats = 0;
    }
    if (!cr.wound_vao || !cr.wound_vbo)
        return false;
    qglBindVertexArray(cr.wound_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.wound_vbo);
    if (need_floats > cr.wound_floats) {
        qglBufferData(GL_ARRAY_BUFFER,
                      (GLsizeiptr)need_floats * sizeof(GLfloat), NULL,
                      GL_DYNAMIC_DRAW);
        cr.wound_floats = need_floats;
    }
    cc_fan_layout();
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

/* ------------------------------------------------------------------ */
/* Atlases.                                                            */
/* ------------------------------------------------------------------ */

static GLuint cc_texnum_of(qhandle_t h)
{
    const image_t *img = h > 0 ? IMG_ForHandle(h) : NULL;
    if (img && img->texnum > 0 && img->texnum != TEXNUM_DEFAULT)
        return img->texnum;
    return TEXNUM_PARTICLE;
}

static void cc_register_atlases(void)
{
    if (cr.atlas_seq == r_registration_sequence)
        return;
    cr.atlas_seq = r_registration_sequence;
    /* Level 0 is the authored art, byte for byte; the mip chain exists only
     * for minified sheets/marks, and the decal shader isolates each tile at
     * every level (one-texel-of-that-level inset), so no cross-tile bleed. */
    cr.blood_atlas = R_RegisterImage(
        "/q2pro-x/data/contact_fx/blood_masks.png", IT_PIC,
        IF_PERMANENT | IF_MAP_SCOPED | IF_OPTIONAL | IF_KEEP_EXTENSION | IF_MIPMAP
        | IF_TILE_MIPS);
    cr.impact_atlas = R_RegisterImage(
        "/q2pro-x/data/contact_fx/impact_masks.png", IT_PIC,
        IF_PERMANENT | IF_MAP_SCOPED | IF_OPTIONAL | IF_KEEP_EXTENSION | IF_MIPMAP
        | IF_TILE_MIPS);
    cr.vapor_atlas = R_RegisterImage(
        "/q2pro-x/data/contact_fx/vapor_noise.png", IT_PIC,
        IF_PERMANENT | IF_MAP_SCOPED | IF_OPTIONAL | IF_KEEP_EXTENSION);
    cr.blood_texnum = cc_texnum_of(cr.blood_atlas);
    cr.impact_texnum = cc_texnum_of(cr.impact_atlas);
    cr.vapor_texnum = cc_texnum_of(cr.vapor_atlas);
}

/* ------------------------------------------------------------------ */
/* Submission.                                                         */
/* ------------------------------------------------------------------ */

static bool cc_profile_enabled(void);

/* Publish the previous frame's accumulated work/timing, feed the spike ring
 * and clear the accumulators.  Runs once per submitted frame, never per draw;
 * every field it reads was gathered behind cl_avfx_contact_profile. */
static unsigned cc_gpu_slot_us_(int slot)
{
    return GL_GpuTimerLastUs((glGpuTimerSlot_t)slot);
}

/* Whole-frame spike capture: independent of cl_avfx_contact_profile so the
 * PO's one command always has the frame deltas; the per-pass fields are
 * whatever the profile flag let this frame gather (zero when off). */
static void cc_note_frame_delta_(void)
{
    static uint64_t last_us;
    const uint64_t now_us = Sys_Microseconds();
    unsigned delta;
    int slot = -1;

    if (!last_us) {
        last_us = now_us;
        return;
    }
    delta = (unsigned)(now_us - last_us);
    last_us = now_us;
    cr.diag.frames_measured++;
    if (delta > 5000000u)
        return;
    /* Relative trigger as well as the absolute one: at the PO's 111 fps a
     * judder is a 9 ms frame that suddenly takes 20 ms - invisible to a
     * fixed 25 ms gate, visible against the running average.  The GPU
     * trigger catches the presentation-side class the CPU delta cannot see:
     * the last-ready GPU time of the Contact/overlay passes. */
    {
        static unsigned ema_us;
        unsigned gpu_us = cc_gpu_slot_us_(GPUT_CONTACT_SURFACE)
                        + cc_gpu_slot_us_(GPUT_CONTACT_REFLECT)
                        + cc_gpu_slot_us_(GPUT_OVERLAYS)
                        + cc_gpu_slot_us_(GPUT_PUDDLE_MODEL_REFLECT);
        const bool cpu_spike = delta >= CC_FRAME_SPIKE_US
                            || (ema_us && delta >= 12000u
                                && delta >= ema_us * 5u / 2u);
        const bool gpu_spike = gpu_us >= 12000u;
        if (!ema_us)
            ema_us = delta;
        else
            ema_us = (ema_us * 15u + delta) / 16u;
        if (!cpu_spike && !gpu_spike)
            return;
        if (gpu_spike && !cpu_spike)
            delta |= 0x80000000u;   /* flagged: GPU-triggered, see print */
    }
    cr.diag.fspike_total++;
    if (cr.diag.fspike_count < (int)q_countof(cr.diag.fspikes)) {
        slot = cr.diag.fspike_count++;
    } else {
        unsigned lowest = ~0u;
        for (int i = 0; i < (int)q_countof(cr.diag.fspikes); i++)
            if (cr.diag.fspikes[i].frame_us < lowest) {
                lowest = cr.diag.fspikes[i].frame_us;
                slot = i;
            }
        if (delta <= lowest)
            slot = -1;
    }
    if (slot < 0)
        return;
    cr.diag.fspikes[slot].ms = (unsigned)Sys_Milliseconds();
    cr.diag.fspikes[slot].frame_us = delta;
    cr.diag.fspikes[slot].surface_us = cr.diag.surface_us_last;
    cr.diag.fspikes[slot].particle_us = cr.diag.particle_us_current;
    cr.diag.fspikes[slot].wound_us = cr.diag.wound_us_current;
    cr.diag.fspikes[slot].mask_us = cr.diag.mask_us_current;
    cr.diag.fspikes[slot].replay_us = cr.diag.replay_us_current;
    cr.diag.fspikes[slot].lift_us = cr.diag.lift_us_current;
    cr.diag.fspikes[slot].overlays_us = (unsigned)r_avfx_prof_overlays_us;
    cr.diag.fspikes[slot].puddle_refl_us = (unsigned)r_avfx_prof_puddle_refl_us;
    cr.diag.fspikes[slot].gpu_surface_us = cc_gpu_slot_us_(GPUT_CONTACT_SURFACE);
    cr.diag.fspikes[slot].gpu_reflect_us = cc_gpu_slot_us_(GPUT_CONTACT_REFLECT);
    cr.diag.fspikes[slot].gpu_overlays_us = cc_gpu_slot_us_(GPUT_OVERLAYS);
    cr.diag.fspikes[slot].gpu_puddle_us = cc_gpu_slot_us_(GPUT_PUDDLE_MODEL_REFLECT);
    cr.diag.fspikes[slot].stains = cr.have_frame ? (unsigned)cr.frame.stain_count : 0;
    cr.diag.fspikes[slot].decals = cr.have_frame ? (unsigned)cr.frame.decal_count : 0;
    cr.diag.fspikes[slot].wounds = cr.have_frame ? (unsigned)cr.frame.wound_count : 0;
    cr.diag.fspikes[slot].particles = cr.have_frame ? (unsigned)cr.frame.particle_count : 0;
    cr.diag.fspikes[slot].reflective = (unsigned)cr.reflective_count;
    cr.diag.fspikes[slot].entities = cr.diag.replay_entities_current;
}

static void cc_close_frame_accounting_(void)
{
    unsigned total;

    cc_note_frame_delta_();

    cr.diag.fans_last = cr.diag.fans_current;
    cr.diag.fan_verts_last = cr.diag.fan_verts_current;
    cr.diag.particle_us_last = cr.diag.particle_us_current;
    cr.diag.particle_us_max = max(cr.diag.particle_us_max,
                                  cr.diag.particle_us_current);
    cr.diag.wound_us_last = cr.diag.wound_us_current;
    cr.diag.wound_us_max = max(cr.diag.wound_us_max, cr.diag.wound_us_current);
    cr.diag.wound_calls_last = cr.diag.wound_calls_current;
    cr.diag.mask_stamps_last = cr.diag.mask_stamps_current;
    cr.diag.mask_fans_last = cr.diag.mask_fans_current;
    cr.diag.mask_verts_last = cr.diag.mask_verts_current;
    cr.diag.mask_us_last = cr.diag.mask_us_current;
    cr.diag.mask_us_max = max(cr.diag.mask_us_max, cr.diag.mask_us_current);
    cr.diag.replay_us_last = cr.diag.replay_us_current;
    cr.diag.replay_us_max = max(cr.diag.replay_us_max,
                                cr.diag.replay_us_current);
    cr.diag.replay_entities_last = cr.diag.replay_entities_current;
    cr.diag.overlay_calls_last = cr.overlay_calls;
    cr.diag.overlay_scan_steps_last = cr.overlay_scan_steps;
    cr.diag.lift_fans_last = cr.diag.lift_fans_current;
    cr.diag.lift_us_last = cr.diag.lift_us_current;
    cr.diag.lift_us_max = max(cr.diag.lift_us_max, cr.diag.lift_us_current);
    cr.diag.lift_fans_current = 0;
    cr.diag.lift_us_current = 0;
    cr.diag.geo_runs_last = cr.diag.geo_runs_current;
    cr.diag.geo_runs_current = 0;

    total = cr.diag.surface_us_last + cr.diag.particle_us_current
          + cr.diag.wound_us_current + cr.diag.mask_us_current
          + cr.diag.replay_us_current;
    cr.diag.frame_total_us_last = total;
    cr.diag.frame_total_us_max = max(cr.diag.frame_total_us_max, total);
    if (cr.have_frame && cc_profile_enabled()
        && total >= CC_SPIKE_THRESHOLD_US) {
        int slot = -1;
        if (cr.diag.spike_count < (int)q_countof(cr.diag.spikes)) {
            slot = cr.diag.spike_count++;
        } else {
            unsigned lowest = ~0u;
            for (int i = 0; i < (int)q_countof(cr.diag.spikes); i++)
                if (cr.diag.spikes[i].total_us < lowest) {
                    lowest = cr.diag.spikes[i].total_us;
                    slot = i;
                }
            if (total <= lowest)
                slot = -1;
        }
        if (slot >= 0) {
            cr.diag.spikes[slot].frame = cr.diag.frames;
            cr.diag.spikes[slot].total_us = total;
            cr.diag.spikes[slot].surface_us = cr.diag.surface_us_last;
            cr.diag.spikes[slot].particle_us = cr.diag.particle_us_current;
            cr.diag.spikes[slot].wound_us = cr.diag.wound_us_current;
            cr.diag.spikes[slot].mask_us = cr.diag.mask_us_current;
            cr.diag.spikes[slot].replay_us = cr.diag.replay_us_current;
            cr.diag.spikes[slot].stains = (unsigned)cr.frame.stain_count;
            cr.diag.spikes[slot].decals = (unsigned)cr.frame.decal_count;
            cr.diag.spikes[slot].reflective = (unsigned)cr.reflective_count;
            cr.diag.spikes[slot].entities = cr.diag.replay_entities_current;
            cr.diag.spikes[slot].fans = cr.diag.fans_current;
            cr.diag.spikes[slot].mask_fans = cr.diag.mask_fans_current;
        }
    }

    cr.diag.fans_current = 0;
    cr.diag.fan_verts_current = 0;
    cr.diag.particle_us_current = 0;
    cr.diag.wound_us_current = 0;
    cr.diag.wound_calls_current = 0;
    cr.diag.mask_stamps_current = 0;
    cr.diag.mask_fans_current = 0;
    cr.diag.mask_verts_current = 0;
    cr.diag.mask_us_current = 0;
    cr.diag.replay_us_current = 0;
    cr.diag.replay_entities_current = 0;
}

void R_AvfxContact_Publish(const r_avfx_contact_frame_t *frame)
{
    if (!frame
        || (frame->particle_count | frame->stain_count | frame->decal_count
            | frame->wound_count | frame->vapor_count) == 0) {
        cr.have_frame = false;
        return;
    }
    cc_close_frame_accounting_();
    cr.frame = *frame;
    cr.have_frame = true;
    cr.diag.frames++;
    cr.reflective_count = 0;
    cr.underwater_decal_count = 0;
    for (int i = 0; i < cr.frame.decal_count; i++)
        cr.underwater_decal_count += cr.frame.decals[i].underwater;
    cr.overlay_calls = 0;
    cr.overlay_scan_steps = 0;
    for (int i = 0; i < cr.frame.stain_count; i++) {
        const r_avfx_contact_stain_t *s = &cr.frame.stains[i];
        cr.overlay_scan_steps++;
        if (s->reflection_owner
            && Q2PX_PuddleReflectionReceiverEligible(s->normal)
            && s->rgba.u8[3] > 8)
            cr.reflective_idx[cr.reflective_count++] = i;
    }
}

bool R_AvfxContact_Active(void)
{
    return cr.have_frame;
}

void R_AvfxContact_Reset(void)
{
    cr.have_frame = false;
    memset(&cr.diag, 0, sizeof(cr.diag));
    cr.particle_variant_persisted = false;
    cr.decal_variant_persisted = false;
    cr.wound_variant_persisted = false;
}

/* ------------------------------------------------------------------ */
/* Mesh anchor resolution (client-safe, registration-stable data only). */
/* ------------------------------------------------------------------ */

static void cc_vert_position(const maliasmesh_t *mesh, const maliasframe_t *fr,
                             int vert, vec3_t out)
{
    const maliasvert_t *v = &(mesh->cpu_verts ? mesh->cpu_verts
                                              : mesh->verts)[vert];
    out[0] = (float)v->pos[0] * fr->scale[0] + fr->translate[0];
    out[1] = (float)v->pos[1] * fr->scale[1] + fr->translate[1];
    out[2] = (float)v->pos[2] * fr->scale[2] + fr->translate[2];
}

bool R_AvfxContact_ResolveMeshAnchor(qhandle_t model, int frame,
                                     const vec3_t local_point,
                                     int max_fragments,
                                     r_avfx_mesh_anchor_t *out)
{
    const model_t *mod;
    const maliasmesh_t *mesh;
    const maliasframe_t *fr;
    const uint16_t *indices;
    int best_tri = -1;
    float best_d2 = FLT_MAX;
    vec3_t best_centre = { 0, 0, 0 };

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));

    mod = MOD_ForHandle(model);
    if (!mod || mod->type != MOD_ALIAS) {
        cr.diag.anchor_refused++;
        return false;
    }
#if USE_MD5
    /* The renderer draws the skeleton whenever one is loaded, so the wound
     * anchors on it too; the MD2 fallback below serves models without one. */
    if (R_AvfxMd5ResolveWoundAnchor(mod, frame, local_point, max_fragments,
                                    out)) {
        cr.diag.anchor_resolved++;
        return true;
    }
#endif
    if (mod->nummeshes <= 0 || !mod->meshes) {
        cr.diag.anchor_refused++;
        return false;
    }
    mesh = &mod->meshes[0];
    indices = mesh->cpu_indices ? mesh->cpu_indices : mesh->indices;
    if (!indices || mesh->numindices < 3 || mesh->numverts <= 0
        || !(mesh->cpu_verts ? mesh->cpu_verts : mesh->verts)) {
        cr.diag.anchor_refused++;
        return false;
    }
    if (mod->numframes <= 0 || !mod->frames) {
        cr.diag.anchor_refused++;
        return false;
    }
    fr = &mod->frames[Q_clip(frame, 0, mod->numframes - 1)];

    /* Find the closest triangle centre to the hit point.  This is a bounded
     * scan of ONE mesh at spawn time only; the per-frame path never scans. */
    for (int t = 0; t + 2 < mesh->numindices; t += 3) {
        vec3_t a, b, c, centre, delta;
        float d2;
        cc_vert_position(mesh, fr, indices[t + 0], a);
        cc_vert_position(mesh, fr, indices[t + 1], b);
        cc_vert_position(mesh, fr, indices[t + 2], c);
        VectorAvg(a, b, centre);
        VectorAvg(centre, c, centre);
        VectorSubtract(centre, local_point, delta);
        d2 = DotProduct(delta, delta);
        if (d2 < best_d2) {
            best_d2 = d2;
            best_tri = t / 3;
            VectorCopy(centre, best_centre);
        }
    }
    if (best_tri < 0) {
        cr.diag.anchor_refused++;
        return false;
    }

    out->mesh_index = 0;
    out->tri_index = best_tri;
    out->bary[0] = out->bary[1] = out->bary[2] = 1.0f / 3.0f;
    VectorCopy(best_centre, out->local_point);
    VectorSet(out->local_normal, 0.0f, 0.0f, 1.0f);

    /* A LOCAL sparse adjacency walk from the closest triangle, never a whole
     * model rescan: take the closest triangles by centre distance, bounded by
     * the caller's fragment budget (TZ 6.1, at most 24). */
    {
        int budget = Q_clip(max_fragments, 1, R_AVFX_CONTACT_WOUND_FRAGMENTS);
        float radius2 = best_d2 + 64.0f;   /* a small neighbourhood in wu^2  */
        int n = 0;
        out->fragments[n++] = best_tri;
        for (int t = 0; t + 2 < mesh->numindices && n < budget; t += 3) {
            vec3_t a, b, c, centre, delta;
            float d2;
            if (t / 3 == best_tri)
                continue;
            cc_vert_position(mesh, fr, indices[t + 0], a);
            cc_vert_position(mesh, fr, indices[t + 1], b);
            cc_vert_position(mesh, fr, indices[t + 2], c);
            VectorAvg(a, b, centre);
            VectorAvg(centre, c, centre);
            VectorSubtract(centre, best_centre, delta);
            d2 = DotProduct(delta, delta);
            if (d2 <= radius2)
                out->fragments[n++] = t / 3;
        }
        out->fragment_count = n;
    }
    cr.diag.anchor_resolved++;
    return true;
}

/* ------------------------------------------------------------------ */
/* Draw helpers.                                                       */
/* ------------------------------------------------------------------ */

static void cc_view_rot(GLfloat m[9])
{
    m[0] = glr.viewmatrix[0]; m[1] = glr.viewmatrix[1]; m[2] = glr.viewmatrix[2];
    m[3] = glr.viewmatrix[4]; m[4] = glr.viewmatrix[5]; m[5] = glr.viewmatrix[6];
    m[6] = glr.viewmatrix[8]; m[7] = glr.viewmatrix[9]; m[8] = glr.viewmatrix[10];
}

/* the lift group currently being drawn owns a valid planar capture */
static bool cc_lift_planar_valid;

static void cc_begin_program(const avfx_cc_program_t *p, GLuint texnum,
                             float tiles_x, float tiles_y)
{
    GLfloat view_rot[9];
    GLfloat vo[3] = { glr.fd.vieworg[0], glr.fd.vieworg[1], glr.fd.vieworg[2] };

    cc_view_rot(view_rot);
    qglUseProgram(p->prog);
    if (p->loc_view_rot >= 0)
        qglUniformMatrix3fv(p->loc_view_rot, 1, GL_FALSE, view_rot);
    if (p->loc_proj >= 0)
        qglUniformMatrix4fv(p->loc_proj, 1, GL_FALSE, gls.proj_matrix);
    if (p->loc_view_origin >= 0)
        qglUniform3fv(p->loc_view_origin, 1, vo);
    if (p->loc_time >= 0)
        qglUniform1f(p->loc_time, glr.fd.time);
    if (p->loc_atlas >= 0)
        qglUniform1i(p->loc_atlas, TMU_TEXTURE);
    if (p->loc_atlas_tiles >= 0) {
        const GLfloat tiles[2] = { tiles_x, tiles_y };
        qglUniform2fv(p->loc_atlas_tiles, 1, tiles);
    }
    if (p->loc_blood >= 0) {
        const GLfloat blood[4] = {
            cr.frame.blood.u8[0] / 255.0f, cr.frame.blood.u8[1] / 255.0f,
            cr.frame.blood.u8[2] / 255.0f, cr.frame.blood.u8[3] / 255.0f
        };
        qglUniform4fv(p->loc_blood, 1, blood);
    }
    if (p->loc_reflect_params >= 0) {
        const GLfloat reflect[4] = {
            cr.frame.blood_scene_reflection_strength,
            cr.frame.blood_scene_reflection_quality,
            glr.avfx_reflect_snapshot_valid ? 1.0f : 0.0f,
            cr.frame.blood_reflection_distort
        };
        qglUniform4fv(p->loc_reflect_params, 1, reflect);
    }
    if (p->loc_depth_proj >= 0) {
        const GLfloat depth[4] = {
            gls.u_block.avfx_water_depth_proj[0],
            gls.u_block.avfx_water_depth_proj[1],
            /* Blood is viscous: the optical sample warp is STATIC (speed 0).
             * An animated warp reads as something moving inside the pool
             * (PO 2026-08-28 "spinning junk" with model reflections off). */
            0.0f,
            glr.fd.time
        };
        qglUniform4fv(p->loc_depth_proj, 1, depth);
    }
    if (p->loc_reflect_vp >= 0)
        qglUniformMatrix4fv(p->loc_reflect_vp, 1, GL_FALSE,
                            gls.u_block.m_avfx_reflect_vp);
    if (p->loc_alpha_cut >= 0)
        qglUniform1f(p->loc_alpha_cut, 0.0f);   /* visible draw by default */
    if (p->loc_pass >= 0)
        qglUniform1f(p->loc_pass, 0.0f);        /* pigment pass by default */
    if (p->loc_debug_tint >= 0)
        qglUniform1f(p->loc_debug_tint,
                     cc_debug_cvar()->integer >= 4 ? 1.0f : 0.0f);
    if (p->loc_reflect_color >= 0) {
        qglUniform1i(p->loc_reflect_color, TMU_AVFX_REFLECT_COLOR);
        GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    }
    if (p->loc_reflect_depth >= 0) {
        qglUniform1i(p->loc_reflect_depth, TMU_AVFX_REFLECT_DEPTH);
        GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);
    }
    /* The tracked bind is a CACHE decision, and this pass runs after a
     * dozen raw AVFX passes; one unreconciled raw bind on this unit and
     * every fan samples a random map texture instead of the atlas - the
     * PO's glowing circuit-board crater, coal-black blood sheets and
     * per-camera flicker are all that one skipped bind.  Own the unit:
     * poison the cache slot, then bind for real. */
    gls.texnums[TMU_TEXTURE] = ~(GLuint)0;
    GL_BindTexture(TMU_TEXTURE, texnum);
    /* shared liquid planar capture of the lift group being drawn (Codex
     * 2026-08-29): valid only for the plane captured for THIS group */
    if (p->loc_planar >= 0) {
        GLfloat lpp[4] = { 0.0f,
            glr.scene_width  > 0 ? 1.0f / (GLfloat)glr.scene_width : 0.0f,
            glr.scene_height > 0 ? 1.0f / (GLfloat)glr.scene_height : 0.0f, 0.0f };
        qglUniform1i(p->loc_planar, TMU_AVFX_MODEL_MIRROR);
        if (cc_lift_planar_valid && R_AvfxLiquidPlanar_BindCapture(TMU_AVFX_MODEL_MIRROR)) {
            lpp[0] = 1.0f;
        } else {
            gls.texnums[TMU_AVFX_MODEL_MIRROR] = ~(GLuint)0;
            GL_ForceTexture(TMU_AVFX_MODEL_MIRROR, TEXNUM_PP_REFLECT_COLOR);
        }
        if (p->loc_planar_params >= 0)
            qglUniform4fv(p->loc_planar_params, 1, lpp);
    }
}

static void cc_end_program(void)
{
    qglBindVertexArray(0);
    qglUseProgram(0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
}

/* Stencil-stamp variant used INSIDE the model-reflection replay.  The stamp
 * worked in its own VAO, so the engine VAO's attribute state is untouched
 * and its currentva/array_bits caches are still honest.  Resetting them to
 * VA_NONE here would lie to the replay that follows: its
 * q2prox_rebind_md2_reflection_arrays() early-outs on VA_NONE and the mirror
 * then draws a degenerate mesh (Bugs/77).  Mirror R_AvfxReflectMaskDraw:
 * rebind the engine VAO, drop the program, dirty ONLY the buffer caches. */
static void cc_end_program_raw_(void)
{
    qglBindVertexArray(gl_static.array_object);
    qglUseProgram(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;
}

/* Narrow renderer attachment shared by blood sheets, wall drips and impact
 * decals.  The client resolves topology once when the persistent record is
 * born; the draw path only consumes that generation-checked authority. */
typedef struct {
    const vec_t *normal;
    bool         water_conform;
    int          solid_face;
    int          solid_group;
    uint32_t     solid_gen;
    float        solid_lift;
} cc_fan_receiver_t;

static bool cc_prepare_solid_conform(const cc_fan_receiver_t *receiver,
                                     r_avfx_overlay_t *conform)
{
    if (!receiver || !receiver->normal || receiver->solid_face < 0
        || receiver->solid_gen == 0)
        return false;

    memset(conform, 0, sizeof(*conform));
    VectorCopy(receiver->normal, conform->normal);
    conform->flags = R_AVFX_OVERLAY_SOLID_CONFORM;
    conform->solid_face = receiver->solid_face;
    conform->solid_group = receiver->solid_group;
    conform->solid_gen = receiver->solid_gen;
    return R_AvfxOverlaySolidConformActive(conform);
}

/* Match the accepted Surface Materials puddle density.  Without interior
 * rings, a large rocket/BFG crater touches relief only at its centre and rim,
 * so its huge triangles bridge hills and cracks even though all metadata is
 * correct.  Non-conformed and water-only receivers keep one ring. */
static int cc_fan_bands(const float extents[R_AVFX_FAN_N], float scale,
                        const cc_fan_receiver_t *receiver)
{
    r_avfx_overlay_t conform;
    float target, rmax = 0.0f;
    int bands;

    if (!cc_prepare_solid_conform(receiver, &conform))
        return 1;

    target = Q2PX_BspTess_ConformTargetWu();
    if (target < 1.0f)
        target = 1.0f;
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        rmax = max(rmax, extents[i] * scale);
    bands = (int)ceilf(rmax / target);
    return Q_clip(bands, 1, R_AVFX_FAN_MAX_CONFORM_BANDS);
}

static int cc_fan_vertex_count(const float extents[R_AVFX_FAN_N], float scale,
                               const cc_fan_receiver_t *receiver)
{
    const int bands = cc_fan_bands(extents, scale, receiver);
    return AVFX_CC_FAN_BASE_VERTS
         + (bands - 1) * R_AVFX_FAN_N * 6;
}

/* Expand one clipped fan into an independent triangle list. */
static int cc_emit_fan(GLfloat *dst, const vec3_t origin, const vec3_t axis_u,
                       const vec3_t axis_v, const float extents[R_AVFX_FAN_N],
                       float scale, const color_t rgba, float style,
                       float wetness, float roughness, float seed,
                       const cc_fan_receiver_t *receiver)
{
    int n = 0;
    vec3_t receiver_normal, receiver_axis_u, fallback_axis_v;
    r_avfx_overlay_t conform = { 0 };
    const bool solid_conform = cc_prepare_solid_conform(receiver, &conform);
    const int bands = solid_conform
                    ? cc_fan_bands(extents, scale, receiver) : 1;

    CrossProduct(axis_u, axis_v, receiver_normal);
    if (VectorNormalize(receiver_normal) < 0.001f)
        VectorSet(receiver_normal, 0.0f, 0.0f, 1.0f);
    VectorCopy(axis_u, receiver_axis_u);
    VectorMA(receiver_axis_u,
             -DotProduct(receiver_axis_u, receiver_normal),
             receiver_normal, receiver_axis_u);
    if (VectorNormalize(receiver_axis_u) < 0.001f)
        MakeNormalVectors(receiver_normal, receiver_axis_u, fallback_axis_v);

    #define CC_CONFORM(point)                                             \
        do {                                                              \
            if (solid_conform) {                                          \
                VectorMA((point), -receiver->solid_lift,                  \
                         receiver->normal, (point));                      \
                (void)R_AvfxConformOverlayPoint(&conform, (point));        \
            } else if (receiver && receiver->water_conform                \
                       && receiver->normal) {                              \
                vec3_t cc_water_point;                                    \
                if (Q2PX_BspTess_SampleWaterPoint((point),                 \
                                                   receiver->normal,       \
                                                   cc_water_point))        \
                    VectorCopy(cc_water_point, (point));                   \
            }                                                             \
        } while (0)

    #define CC_PUT(px, py, pz, s, t)                          \
        do {                                                  \
            dst[n * AVFX_CC_FAN_FLOATS + 0] = (px);           \
            dst[n * AVFX_CC_FAN_FLOATS + 1] = (py);           \
            dst[n * AVFX_CC_FAN_FLOATS + 2] = (pz);           \
            dst[n * AVFX_CC_FAN_FLOATS + 3] = (s);            \
            dst[n * AVFX_CC_FAN_FLOATS + 4] = (t);            \
            dst[n * AVFX_CC_FAN_FLOATS + 5] = rgba.u8[0] / 255.0f; \
            dst[n * AVFX_CC_FAN_FLOATS + 6] = rgba.u8[1] / 255.0f; \
            dst[n * AVFX_CC_FAN_FLOATS + 7] = rgba.u8[2] / 255.0f; \
            dst[n * AVFX_CC_FAN_FLOATS + 8] = rgba.u8[3] / 255.0f; \
            dst[n * AVFX_CC_FAN_FLOATS + 9] = (style);        \
            dst[n * AVFX_CC_FAN_FLOATS + 10] = (wetness);     \
            dst[n * AVFX_CC_FAN_FLOATS + 11] = (roughness);   \
            dst[n * AVFX_CC_FAN_FLOATS + 12] = (seed);        \
            dst[n * AVFX_CC_FAN_FLOATS + 13] = receiver_normal[0]; \
            dst[n * AVFX_CC_FAN_FLOATS + 14] = receiver_normal[1]; \
            dst[n * AVFX_CC_FAN_FLOATS + 15] = receiver_normal[2]; \
            dst[n * AVFX_CC_FAN_FLOATS + 16] = receiver_axis_u[0]; \
            dst[n * AVFX_CC_FAN_FLOATS + 17] = receiver_axis_u[1]; \
            dst[n * AVFX_CC_FAN_FLOATS + 18] = receiver_axis_u[2]; \
            n++;                                              \
        } while (0)

    {
        vec3_t ctr;
        vec3_t ring[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];
        float ring_s[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];
        float ring_t[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];

        VectorCopy(origin, ctr);
        CC_CONFORM(ctr);
        for (int b = 1; b <= bands; b++) {
            const float fraction = (float)b / (float)bands;
            for (int i = 0; i < R_AVFX_FAN_N; i++) {
                const float du = r_avfx_overlay_fan_dirs[i][0];
                const float dv = r_avfx_overlay_fan_dirs[i][1];
                const float r = extents[i] * scale * fraction;
                vec3_t p;
                VectorMA(origin, du * r, axis_u, p);
                VectorMA(p, dv * r, axis_v, p);
                CC_CONFORM(p);
                VectorCopy(p, ring[b][i]);
                ring_s[b][i] = 0.5f + du * 0.5f * fraction;
                ring_t[b][i] = 0.5f + dv * 0.5f * fraction;
            }
        }

        /* Inner disc.  This order reproduces the old triangle-fan winding. */
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            const int j = (i + 1) % R_AVFX_FAN_N;
            CC_PUT(ctr[0], ctr[1], ctr[2], 0.5f, 0.5f);
            CC_PUT(ring[1][i][0], ring[1][i][1], ring[1][i][2],
                   ring_s[1][i], ring_t[1][i]);
            CC_PUT(ring[1][j][0], ring[1][j][1], ring[1][j][2],
                   ring_s[1][j], ring_t[1][j]);
        }

        /* Concentric annuli.  Interior vertices now sample the same relief
         * authority as the puddle mesh instead of linearly bridging it. */
        for (int b = 1; b < bands; b++) {
            for (int i = 0; i < R_AVFX_FAN_N; i++) {
                const int j = (i + 1) % R_AVFX_FAN_N;
                CC_PUT(ring[b][i][0], ring[b][i][1], ring[b][i][2],
                       ring_s[b][i], ring_t[b][i]);
                CC_PUT(ring[b + 1][i][0], ring[b + 1][i][1],
                       ring[b + 1][i][2], ring_s[b + 1][i],
                       ring_t[b + 1][i]);
                CC_PUT(ring[b + 1][j][0], ring[b + 1][j][1],
                       ring[b + 1][j][2], ring_s[b + 1][j],
                       ring_t[b + 1][j]);

                CC_PUT(ring[b][i][0], ring[b][i][1], ring[b][i][2],
                       ring_s[b][i], ring_t[b][i]);
                CC_PUT(ring[b + 1][j][0], ring[b + 1][j][1],
                       ring[b + 1][j][2], ring_s[b + 1][j],
                       ring_t[b + 1][j]);
                CC_PUT(ring[b][j][0], ring[b][j][1], ring[b][j][2],
                       ring_s[b][j], ring_t[b][j]);
            }
        }
    }
    #undef CC_CONFORM
    #undef CC_PUT
    return n;
}

/* ------------------------------------------------------------------ */
/* Passes.                                                             */
/* ------------------------------------------------------------------ */

/* This is the same session-only switch that already profiles Contact
 * simulation/submission on the client.  Looking it up once adds no hot-path
 * clock work while off; every Sys_Microseconds call below is behind it. */
static bool cc_profile_enabled(void)
{
    static cvar_t *var;
    if (!var)
        var = Cvar_FindVar("cl_avfx_contact_profile");
    return var && var->integer != 0;
}

int R_AvfxContact_ReflectiveStainCount(void)
{
    return cr.have_frame ? cr.reflective_count : 0;
}

bool R_AvfxContact_ReflectiveStainOverlay(int ordinal,
                                          r_avfx_overlay_t *out)
{
    if (!out || ordinal < 0 || !cr.have_frame)
        return false;
    cr.overlay_calls++;
    if (ordinal >= cr.reflective_count)
        return false;
    {
        const r_avfx_contact_stain_t *s =
            &cr.frame.stains[cr.reflective_idx[ordinal]];
        float radius = 0.0f;
        memset(out, 0, sizeof(*out));
        VectorCopy(s->origin, out->origin);
        /* The shared stencil emitter expects an unlifted footprint and owns
         * its clearance.  Contact's visible sheet already includes its own
         * anti-z-fight lift, so remove exactly that receiver-specific lift. */
        VectorMA(out->origin, s->water_conform ? -0.35f : -1.35f,
                 s->normal, out->origin);
        VectorCopy(s->normal, out->normal);
        VectorCopy(s->axis_u, out->axis_u);
        VectorCopy(s->axis_v, out->axis_v);
        out->kind = AVFX_OVERLAY_PUDDLE;
        out->flags = R_AVFX_OVERLAY_FAN8;
        if (s->water_conform)
            out->flags |= R_AVFX_OVERLAY_WATER_CONFORM;
        if (s->solid_face >= 0 && s->solid_gen != 0) {
            out->flags |= R_AVFX_OVERLAY_SOLID_CONFORM;
            out->solid_face = s->solid_face;
            out->solid_group = s->solid_group;
            out->solid_gen = s->solid_gen;
        }
        for (int k = 0; k < R_AVFX_FAN_N; k++) {
            out->fan_extents[k] = s->fan_extents[k];
            radius = max(radius, s->fan_extents[k]);
        }
        out->extent_u_pos = out->extent_u_neg = radius;
        out->extent_v_pos = out->extent_v_neg = radius;
        out->rgba = s->rgba;
        out->seed = s->seed;
        return true;
    }
    return false;
}

static void cc_draw_fan_batch(GLfloat *scratch, int verts,
                              GLuint texnum, float tiles_x, float tiles_y,
                              const avfx_cc_program_t *prog, float alpha_cut,
                              bool raw_end, float pass_mode)
{
    const bool profile = cc_profile_enabled();
    uint64_t t0;

    if (verts <= 0)
        return;
    cr.diag.fan_verts_current += (unsigned)verts;
    if (!cc_ensure_fan_buffers(verts * AVFX_CC_FAN_FLOATS))
        return;

    qglBindVertexArray(cr.fan_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.fan_vbo);
    t0 = profile ? Sys_Microseconds() : 0;
    /* The previous implementation overwrote offset zero of the same dynamic
     * store every frame.  When a large visible pool kept the GPU behind, the
     * driver was allowed to block BufferSubData until the prior draw released
     * that store.  Orphan it first, matching the accepted AVFX grass/overlay
     * streaming contract, so this frame never waits on last frame's puddle. */
    qglBufferData(GL_ARRAY_BUFFER,
                  (GLsizeiptr)cr.fan_floats * sizeof(GLfloat), NULL,
                  GL_STREAM_DRAW);
    qglBufferSubData(GL_ARRAY_BUFFER, 0,
                     (GLsizeiptr)verts * AVFX_CC_FAN_FLOATS * sizeof(GLfloat),
                     scratch);
    if (profile)
        cr.diag.fan_upload_us_current +=
            (unsigned)(Sys_Microseconds() - t0);
    cr.diag.upload_bytes +=
        (unsigned)(verts * AVFX_CC_FAN_FLOATS * sizeof(GLfloat));
    cc_fan_layout();
    cc_begin_program(prog, texnum, tiles_x, tiles_y);
    if (alpha_cut > 0.0f && prog->loc_alpha_cut >= 0)
        qglUniform1f(prog->loc_alpha_cut, alpha_cut);
    if (pass_mode > 0.0f && prog->loc_pass >= 0)
        qglUniform1f(prog->loc_pass, pass_mode);
    if (prog->loc_coverage >= 0) {
        /* The union coverage is READ only by the lift pass; while the
         * coverage target itself is the draw target (pass 2) the sampler
         * must not alias it (feedback), so bind white instead. */
        const bool lift = pass_mode > 0.5f && pass_mode < 1.5f;
        qglUniform1i(prog->loc_coverage, TMU_LIGHTMAP);
        gls.texnums[TMU_LIGHTMAP] = ~(GLuint)0;
        GL_ForceTexture(TMU_LIGHTMAP,
                        lift && cr.cov_tex ? cr.cov_tex : TEXNUM_WHITE);
        if (prog->loc_screen_inv >= 0) {
            const GLfloat inv[2] = {
                glr.scene_width  > 0 ? 1.0f / (GLfloat)glr.scene_width : 0.0f,
                glr.scene_height > 0 ? 1.0f / (GLfloat)glr.scene_height : 0.0f
            };
            qglUniform2fv(prog->loc_screen_inv, 1, inv);
        }
    }
    t0 = profile ? Sys_Microseconds() : 0;
    qglDrawArrays(GL_TRIANGLES, 0, verts);
    c.batchesDrawn++;       /* the GPU timer slots count engine batches */
    if (profile) {
        cr.diag.fan_draw_us_current +=
            (unsigned)(Sys_Microseconds() - t0);
        cr.diag.fan_batches_current++;
    }
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    if (raw_end)
        cc_end_program_raw_();
    else
        cc_end_program();
}


/* ------------------------------------------------------------------ */
/* Persistent fan-geometry cache.                                      */
/* ------------------------------------------------------------------ */

#define CC_GEO_ARENA_VERTS (1536 * 1024)    /* x 76 B = ~114 MB of GPU arena */
/* CC_GEO_ENTRIES / CC_GEO_PROBE / CC_GEO_CLASSES / CC_GEO_FREE_MAX live in
 * avfx_contact_geo_cache.h - the table itself is the shipped engine-free
 * module proven by tools/pce1_freeze_triangle_fixture.c. */


/* Size-class slot allocator inside the persistent arena.  A slot is never
 * orphaned: freed slots return to their class queue and are reused only
 * CC_GEO_REUSE_FRAMES later, when no in-flight draw can still read them.
 * The former append-and-orphan arena replaced a 114 MB store every ~0.8 s
 * on the PO's machine (170 resets / 15692 frames, dump 18:21) - the driver
 * stall of that reallocation is the periodic freeze the Contact timers
 * could not see. */
static const int cc_geo_class_verts[CC_GEO_CLASSES] = {
    AVFX_CC_FAN_BASE_VERTS,                             /* 1 band   */
    AVFX_CC_FAN_BASE_VERTS + 2  * R_AVFX_FAN_N * 6,     /* 3 bands  */
    AVFX_CC_FAN_BASE_VERTS + 6  * R_AVFX_FAN_N * 6,     /* 7 bands  */
    AVFX_CC_FAN_BASE_VERTS + 10 * R_AVFX_FAN_N * 6,     /* 11 bands */
    AVFX_CC_FAN_BASE_VERTS + 15 * R_AVFX_FAN_N * 6      /* 16 bands */
};
static cc_geo_cache_t cc_geo;      /* the shipped tombstone/serial table */
static bool cc_geo_table_fault;     /* last cc_geo_range_ failed on the table */

/* GPU completion serials for arena-range retirement (Codex 2026-08-29
 * section 1.2): one fence after every surface pass; a released range
 * retires against the serial of the pass that last drew it and is reused
 * only once that fence has signalled.  Fences are POLLED with a zero
 * timeout - never waited on; without fence support the completed serial
 * lags the submitted one by a fixed three passes (counted). */
#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#endif
#ifndef GL_CONDITION_SATISFIED
#define GL_CONDITION_SATISFIED 0x911C
#endif
#define CC_FENCE_RING 8
static struct { GLsync sync; uint64_t serial; } cc_fences[CC_FENCE_RING];
static uint64_t cc_submit_serial;      /* serial of the pass being built    */
static uint64_t cc_completed_serial;   /* highest serial known complete     */
static unsigned cc_fence_unsupported, cc_fence_ring_full, cc_fence_polls;

static void cc_fence_poll_(void)
{
    if (!qglClientWaitSync || !qglDeleteSync)
        return;
    for (int i = 0; i < CC_FENCE_RING; i++) {
        GLenum r;
        if (!cc_fences[i].sync)
            continue;
        cc_fence_polls++;
        r = qglClientWaitSync(cc_fences[i].sync, 0, 0);   /* zero timeout */
        if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED) {
            if (cc_fences[i].serial > cc_completed_serial)
                cc_completed_serial = cc_fences[i].serial;
            qglDeleteSync(cc_fences[i].sync);
            cc_fences[i].sync = 0;
        }
    }
}

static void cc_fence_submit_(void)
{
    if (!qglFenceSync) {
        cc_fence_unsupported++;
        if (cc_submit_serial > 3)
            cc_completed_serial = cc_submit_serial - 3;
        return;
    }
    for (int i = 0; i < CC_FENCE_RING; i++) {
        if (cc_fences[i].sync)
            continue;
        cc_fences[i].sync = qglFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        cc_fences[i].serial = cc_submit_serial;
        return;
    }
    /* No free fence: this serial completes with a later fence (the GPU
     * retires in order), so ranges simply wait a little longer. */
    cc_fence_ring_full++;
}

static void cc_fences_reset_(void)
{
    if (qglDeleteSync)
        for (int i = 0; i < CC_FENCE_RING; i++)
            if (cc_fences[i].sync)
                qglDeleteSync(cc_fences[i].sync);
    memset(cc_fences, 0, sizeof(cc_fences));
    cc_submit_serial = cc_completed_serial = 0;
}
static int cc_geo_first[R_AVFX_CONTACT_MAX_STAINS + R_AVFX_CONTACT_MAX_DECALS];
static int cc_geo_count[R_AVFX_CONTACT_MAX_STAINS + R_AVFX_CONTACT_MAX_DECALS];

static uint64_t cc_hash_bytes_(const void *data, size_t n, uint64_t h)
{
    const unsigned char *b = data;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static bool cc_ensure_geo_buffer_(void)
{
    if (cr.geo_vao && cr.geo_vbo)
        return true;
    if (!qglGenVertexArrays)
        return false;
    qglGenVertexArrays(1, &cr.geo_vao);
    qglGenBuffers(1, &cr.geo_vbo);
    if (!cr.geo_vao || !cr.geo_vbo)
        return false;
    qglBindVertexArray(cr.geo_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.geo_vbo);
    qglBufferData(GL_ARRAY_BUFFER,
                  (GLsizeiptr)CC_GEO_ARENA_VERTS * AVFX_CC_FAN_FLOATS
                  * sizeof(GLfloat), NULL, GL_DYNAMIC_DRAW);
    cc_fan_layout();
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    cc_geo_cache_init(&cc_geo, CC_GEO_ARENA_VERTS, cc_geo_class_verts);
    cc_fences_reset_();
    return true;
}


/* Resolve one fan: a cached range (no CPU work) or a fresh emission through
 * `emit` into the scratch, uploaded once into the arena.  Returns false when
 * the fan has no geometry (fully clipped). */
typedef int (*cc_geo_emit_fn)(GLfloat *dst, const void *rec, float param);

static bool cc_geo_range_(uint64_t key, int need, cc_geo_emit_fn emit,
                          const void *rec, float param,
                          int *first, int *count)
{
    cc_geo_entry_t *e = cc_geo_cache_lookup(&cc_geo, key, cr.diag.frames);
    int n;

    cc_geo_table_fault = false;
    if (e) {
        cr.diag.geo_hits++;
        *first = e->first;
        *count = e->count;
        return e->count > 0;
    }
    {
        const int cls = cc_geo_cache_class_for(&cc_geo, need);
        int slot_first;
        if (cls < 0) {
            cc_geo_table_fault = true;
            return false;
        }
        /* A retired range is reused only once the fence of the pass that
         * last drew it has signalled; else fresh arena; else this fan
         * streams (counted) - never a wait, never an overwrite in flight. */
        slot_first = cc_geo_cache_alloc(&cc_geo, cls, cc_completed_serial);
        if (slot_first < 0) {
            cc_geo_table_fault = true;
            return false;
        }
        e = cc_geo_cache_slot(&cc_geo, key, cr.diag.frames, cc_submit_serial);
        if (!e) {
            cc_geo_table_fault = true;
            return false;
        }
        n = emit(cc_fan_scratch, rec, param);
        e->key = key;
        e->state = CC_GEO_LIVE;
        e->last_frame = cr.diag.frames;
        e->first = slot_first;
        e->count = n;
        e->cls = cls;
        if (n > 0) {
            qglBindBuffer(GL_ARRAY_BUFFER, cr.geo_vbo);
            qglBufferSubData(GL_ARRAY_BUFFER,
                             (GLintptr)slot_first * AVFX_CC_FAN_FLOATS
                             * sizeof(GLfloat),
                             (GLsizeiptr)n * AVFX_CC_FAN_FLOATS * sizeof(GLfloat),
                             cc_fan_scratch);
            qglBindBuffer(GL_ARRAY_BUFFER, 0);
            cr.diag.upload_bytes +=
                (unsigned)(n * AVFX_CC_FAN_FLOATS * sizeof(GLfloat));
            cr.diag.geo_uploads++;
        }
        *first = e->first;
        *count = n;
        return n > 0;
    }
}

static int cc_geo_cmp_(const void *a, const void *b)
{
    const int *x = a, *y = b;
    return (*x > *y) - (*x < *y);
}

/* Draw `n` cached ranges (first[]/count[]) with one program/state setup:
 * ranges are sorted and merged into contiguous runs so a settled scene is a
 * handful of glDrawArrays calls. */
static void cc_draw_geo_ranges_(int *firsts, int *counts, int n,
                                GLuint texnum, const avfx_cc_program_t *prog,
                                float alpha_cut, float pass_mode, bool raw_end)
{
    static int order[R_AVFX_CONTACT_MAX_STAINS + R_AVFX_CONTACT_MAX_DECALS][2];
    const bool profile = cc_profile_enabled();
    uint64_t t0;
    int runs = 0;

    if (n <= 0 || !cr.geo_vao)
        return;
    for (int i = 0; i < n; i++) {
        order[i][0] = firsts[i];
        order[i][1] = counts[i];
    }
    qsort(order, (size_t)n, sizeof(order[0]), cc_geo_cmp_);

    qglBindVertexArray(cr.geo_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.geo_vbo);
    cc_fan_layout();
    cc_begin_program(prog, texnum, 4.0f, 4.0f);
    if (alpha_cut > 0.0f && prog->loc_alpha_cut >= 0)
        qglUniform1f(prog->loc_alpha_cut, alpha_cut);
    if (pass_mode > 0.0f && prog->loc_pass >= 0)
        qglUniform1f(prog->loc_pass, pass_mode);
    if (prog->loc_coverage >= 0) {
        const bool lift = pass_mode > 0.5f && pass_mode < 1.5f;
        qglUniform1i(prog->loc_coverage, TMU_LIGHTMAP);
        gls.texnums[TMU_LIGHTMAP] = ~(GLuint)0;
        GL_ForceTexture(TMU_LIGHTMAP,
                        lift && cr.cov_tex ? cr.cov_tex : TEXNUM_WHITE);
        if (prog->loc_screen_inv >= 0) {
            const GLfloat inv[2] = {
                glr.scene_width  > 0 ? 1.0f / (GLfloat)glr.scene_width : 0.0f,
                glr.scene_height > 0 ? 1.0f / (GLfloat)glr.scene_height : 0.0f
            };
            qglUniform2fv(prog->loc_screen_inv, 1, inv);
        }
    }
    t0 = profile ? Sys_Microseconds() : 0;
    {
        int run_first = order[0][0], run_count = order[0][1];
        for (int i = 1; i <= n; i++) {
            if (i < n && order[i][0] == run_first + run_count) {
                run_count += order[i][1];
                continue;
            }
            qglDrawArrays(GL_TRIANGLES, run_first, run_count);
            c.batchesDrawn++;
            runs++;
            if (i < n) {
                run_first = order[i][0];
                run_count = order[i][1];
            }
        }
    }
    if (profile) {
        cr.diag.fan_draw_us_current += (unsigned)(Sys_Microseconds() - t0);
        cr.diag.fan_batches_current += (unsigned)runs;
    }
    cr.diag.geo_runs_current += (unsigned)runs;
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    if (raw_end)
        cc_end_program_raw_();
    else
        cc_end_program();
}

/* Emit adapters for the cache. */
static int cc_geo_emit_stain_(GLfloat *dst, const void *rec, float rough)
{
    const r_avfx_contact_stain_t *s = rec;
    const cc_fan_receiver_t fan_receiver = {
        s->normal, s->water_conform, s->solid_face,
        s->solid_group, s->solid_gen, 1.35f
    };
    color_t rgba = s->rgba;
    float extents[R_AVFX_FAN_N];
    /* Quantised alpha (1/32) and extents (0.5 wu): a fading sheet re-emits
     * ~32 times over its fade and a spreading one every few frames instead
     * of every frame; the key hashes the same quantised values. */
    rgba.u8[3] &= (uint8_t)~15u;
    for (int k = 0; k < R_AVFX_FAN_N; k++)
        extents[k] = floorf(s->fan_extents[k]);
    return cc_emit_fan(dst, s->origin, s->axis_u, s->axis_v, extents,
                       1.0f, rgba, -1.0f - (float)((s->seed >> 5) & 15u),
                       s->wet ? 1.0f : 0.0f, rough,
                       (float)(s->seed & 0xFFFF), &fan_receiver);
}

static int cc_geo_emit_decal_(GLfloat *dst, const void *rec, float unused)
{
    const r_avfx_contact_decal_t *d = rec;
    const cc_fan_receiver_t fan_receiver = {
        d->normal, d->water_conform, d->solid_face,
        d->solid_group, d->solid_gen, 1.35f
    };
    float extents[R_AVFX_FAN_N];
    color_t rgba;
    const float *tint = cc_decal_tint(d->style);
    (void)unused;
    for (int k = 0; k < R_AVFX_FAN_N; k++)
        extents[k] = min(d->fan_extents[k], d->size);
    rgba.u8[0] = (uint8_t)Q_clipf(tint[0] * 255.0f, 0.0f, 255.0f);
    rgba.u8[1] = (uint8_t)Q_clipf(tint[1] * 255.0f, 0.0f, 255.0f);
    rgba.u8[2] = (uint8_t)Q_clipf(tint[2] * 255.0f, 0.0f, 255.0f);
    rgba.u8[3] = (uint8_t)Q_clipf(d->alpha * 255.0f, 0.0f, 255.0f) & (uint8_t)~7u;
    return cc_emit_fan(dst, d->origin, d->axis_u, d->axis_v, extents, 1.0f,
                       rgba, (float)d->style + d->obliqueness * 0.25f,
                       d->wetness, d->roughness, (float)(d->seed & 0xFFFF),
                       &fan_receiver);
}

static uint64_t cc_geo_key_stain_(const r_avfx_contact_stain_t *s, float rough)
{
    uint64_t h = 0xCBF29CE484222325ull;
    h = cc_hash_bytes_(s->origin, sizeof(s->origin), h);
    h = cc_hash_bytes_(s->axis_u, sizeof(s->axis_u), h);
    h = cc_hash_bytes_(s->axis_v, sizeof(s->axis_v), h);
    h = cc_hash_bytes_(s->normal, sizeof(s->normal), h);
    {
        float extents[R_AVFX_FAN_N];
        for (int k = 0; k < R_AVFX_FAN_N; k++)
            extents[k] = floorf(s->fan_extents[k]);
        h = cc_hash_bytes_(extents, sizeof(extents), h);
    }
    {
        color_t rgba = s->rgba;
        rgba.u8[3] &= (uint8_t)~15u;    /* same quantisation as the emit */
        h = cc_hash_bytes_(&rgba, sizeof(rgba), h);
    }
    h = cc_hash_bytes_(&s->seed, sizeof(s->seed), h);
    h = cc_hash_bytes_(&s->solid_gen, sizeof(s->solid_gen), h);
    h = cc_hash_bytes_(&s->solid_face, sizeof(s->solid_face), h);
    h = cc_hash_bytes_(&rough, sizeof(rough), h);
    h ^= (uint64_t)s->wet << 1 | (uint64_t)s->water_conform << 2 | 1u;
    /* the receiver relief itself can change (tess generation) */
    h = cc_hash_bytes_(&cr.frame.blood.u32, sizeof(cr.frame.blood.u32), h);
    return h ? h : 1;
}

static uint64_t cc_geo_key_decal_(const r_avfx_contact_decal_t *d)
{
    uint64_t h = 0x84222325CBF29CE4ull;
    h = cc_hash_bytes_(d->origin, sizeof(d->origin), h);
    h = cc_hash_bytes_(d->axis_u, sizeof(d->axis_u), h);
    h = cc_hash_bytes_(d->axis_v, sizeof(d->axis_v), h);
    h = cc_hash_bytes_(d->normal, sizeof(d->normal), h);
    h = cc_hash_bytes_(d->fan_extents, sizeof(d->fan_extents), h);
    h = cc_hash_bytes_(&d->size, sizeof(d->size), h);
    {
        const uint8_t qa = (uint8_t)Q_clipf(d->alpha * 255.0f, 0.0f, 255.0f)
                         & (uint8_t)~7u;
        h = cc_hash_bytes_(&qa, sizeof(qa), h);
    }
    h = cc_hash_bytes_(&d->wetness, sizeof(d->wetness), h);
    h = cc_hash_bytes_(&d->roughness, sizeof(d->roughness), h);
    h = cc_hash_bytes_(&d->obliqueness, sizeof(d->obliqueness), h);
    h = cc_hash_bytes_(&d->seed, sizeof(d->seed), h);
    h = cc_hash_bytes_(&d->solid_gen, sizeof(d->solid_gen), h);
    h = cc_hash_bytes_(&d->solid_face, sizeof(d->solid_face), h);
    h ^= (uint64_t)d->style << 8 | (uint64_t)d->water_conform << 1 | 1u;
    return h ? h : 1;
}

/* Coverage a blood pixel needs before a reflected model may show through it. */
#define CC_MASK_ALPHA_CUT 0.30f

/* Half-resolution R8 target holding the blood union coverage for one frame.
 * Re-created only when the scene size changes. */
/* PCE-1 R48 (2026-08-28, PO live dump 23:17): while the PO "stood in the
 * freeze" every frame rendered in 5-9 ms, no sleep, no activation change -
 * the frames were drawn but the SCREEN did not change.  The coverage pass
 * of the blood reflection lift re-bound `FBO_SCENE` when it was done, but
 * the scene is not always FBO_SCENE (render-scale path: glr.scale_fbo;
 * mirror-model captures: FBO_MODEL_MIRROR_MODELS), so everything drawn
 * after the pass went into a buffer nobody presents - exactly while
 * reflective sheets were in view (a corpse in its pool), gone the moment
 * the PO looked away.  Every Contact rebind now returns to the framebuffer
 * that owned the scene when the pass started, never to a constant. */
static GLuint cc_owner_fb_(void)
{
    return glr.framebuffer_bound ? gls.framebuffer : 0;
}

static bool cc_ensure_coverage_target_(void)
{
    const int w = max(1, glr.scene_width / 2);
    const int h = max(1, glr.scene_height / 2);
    const GLuint owner_fb = cc_owner_fb_();

    if (!qglGenFramebuffers || !glr.framebuffer_bound)
        return false;
    if (cr.cov_tex && cr.cov_fbo && cr.cov_w == w && cr.cov_h == h)
        return true;
    if (cr.cov_fbo) { qglDeleteFramebuffers(1, &cr.cov_fbo); cr.cov_fbo = 0; }
    if (cr.cov_tex) { qglDeleteTextures(1, &cr.cov_tex); cr.cov_tex = 0; }

    qglGenTextures(1, &cr.cov_tex);
    if (!cr.cov_tex)
        return false;
    gls.texnums[TMU_TEXTURE] = ~(GLuint)0;
    GL_ForceTexture(TMU_TEXTURE, cr.cov_tex);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE,
                  NULL);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    qglGenFramebuffers(1, &cr.cov_fbo);
    if (!cr.cov_fbo) {
        qglDeleteTextures(1, &cr.cov_tex);
        cr.cov_tex = 0;
        return false;
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, cr.cov_fbo);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, cr.cov_tex, 0);
    if (qglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
        qglDeleteFramebuffers(1, &cr.cov_fbo);
        qglDeleteTextures(1, &cr.cov_tex);
        cr.cov_fbo = cr.cov_tex = 0;
        return false;
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
    cr.cov_w = w;
    cr.cov_h = h;
    return true;
}

/* Reflected-model receiver mask for blood: stamps (or un-stamps) the stencil
 * bit through the SAME fans, the SAME atlas alpha and the SAME depth state as
 * the visible blood sheet, colour writes off.  The reflection replay in mesh.c
 * therefore can only paint where a pixel really is blood: no white FAN8 union
 * that lets a model or the distortion warp show through the transparent parts
 * of a sheet (the PO's "rotating junk").  `centre`/`radius` bound the work to
 * the stains near the reflected model; returns the number of fans stamped. */
int R_AvfxContact_StampReceiverMask(bool clear, unsigned stencil_mask,
                                    unsigned stencil_ref, const vec3_t centre,
                                    float radius)
{
    const bool profile = cc_profile_enabled();
    const uint64_t t0 = profile ? Sys_Microseconds() : 0;
    int verts = 0, fans = 0;

    if (!cr.have_frame || cr.reflective_count <= 0)
        return 0;
    if (!cc_build_programs() || cr.decal.loc_alpha_cut < 0)
        return 0;
    cc_register_atlases();

    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_FALSE);
    qglDisable(GL_BLEND);
    qglDisable(GL_CULL_FACE);
    qglEnable(GL_STENCIL_TEST);
    qglStencilMask(stencil_mask);
    qglStencilFunc(GL_ALWAYS, stencil_ref, stencil_mask);
    qglStencilOp(GL_KEEP, GL_KEEP, clear ? GL_ZERO : GL_REPLACE);
    qglColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-1.0f, -1.0f);

    for (int k = 0; k < cr.reflective_count; k++) {
        const r_avfx_contact_stain_t *s =
            &cr.frame.stains[cr.reflective_idx[k]];
        const cc_fan_receiver_t fan_receiver = {
            s->normal, s->water_conform, s->solid_face,
            s->solid_group, s->solid_gen, 1.35f
        };
        float rmax = 0.0f;
        int need, n;
        for (int i = 0; i < R_AVFX_FAN_N; i++)
            rmax = max(rmax, s->fan_extents[i]);
        if (centre && radius > 0.0f
            && Distance(s->origin, centre) > radius + rmax)
            continue;
        need = cc_fan_vertex_count(s->fan_extents, 1.0f, &fan_receiver);
        if (verts + need > AVFX_CC_FAN_SCRATCH_VERTS) {
            cc_draw_fan_batch(cc_fan_scratch, verts, cr.blood_texnum,
                              4.0f, 4.0f, &cr.decal, CC_MASK_ALPHA_CUT, true, 0.0f);
            verts = 0;
        }
        n = cc_emit_fan(&cc_fan_scratch[verts * AVFX_CC_FAN_FLOATS],
                        s->origin, s->axis_u, s->axis_v, s->fan_extents,
                        1.0f, s->rgba,
                        -1.0f - (float)((s->seed >> 5) & 15u),
                        s->wet ? 1.0f : 0.0f, 0.0f,
                        (float)(s->seed & 0xFFFF), &fan_receiver);
        verts += n;
        fans++;
    }
    cc_draw_fan_batch(cc_fan_scratch, verts, cr.blood_texnum,
                      4.0f, 4.0f, &cr.decal, CC_MASK_ALPHA_CUT, true, 0.0f);
    qglDisable(GL_POLYGON_OFFSET_FILL);

    cr.diag.mask_stamps_current++;
    cr.diag.mask_fans_current += (unsigned)fans;
    cr.diag.mask_verts_current += (unsigned)verts;
    if (profile)
        cr.diag.mask_us_current += (unsigned)(Sys_Microseconds() - t0);
    return fans;
}

/* mesh.c reports the CPU time of one Contact reflection replay (mask + mirror
 * draws for every eligible model) so the spike ring can attribute a stall. */
void R_AvfxContact_NoteReflectionReplay(unsigned us, int entities)
{
    cr.diag.replay_us_current += us;
    if (entities > 0)
        cr.diag.replay_entities_current += (unsigned)entities;
}

/* The session-only diagnostic gate.  Value 3+ additionally disables the
 * depth test for the surface pass alone - the one-variable lever for the
 * round-4 flicker: if flickering blood becomes rock-solid at 3, whatever an
 * earlier pass left in the depth buffer is the killer; if it keeps
 * flickering, the kill is in blend or overwrite.  No readbacks, no queries -
 * a state-bits change only. */
static cvar_t *cc_debug_cvar(void)
{
    static cvar_t *var;
    if (!var)
        var = Cvar_Get("cl_avfx_contact_debug", "0", 0);
    return var;
}

/* One lift group (Codex directive 2026-08-29): the three lift passes for the
 * reflective sheets `list[0..n)` (indices into cr.reflective_idx) with or
 * without a valid planar capture of their canonical plane bound.  The
 * stencil bit is cleared per group so coplanar sheets of different groups
 * never gate each other.  Returns the fans marched in pass 1. */
static int cc_lift_group_(const int *list, int n, bool planar_valid,
                          GLuint owner_fb, bool have_cov)
{
    const GLuint lift_bit = CC_STENCIL_BIT_BLOOD_LIFT;
    int fans = 0;
    if (n <= 0)
        return 0;
    cc_lift_planar_valid = planar_valid;
    /* A planar capture just hopped through the mirror FBO and left the
     * cache invalidated with GLS_DEFAULT (blend OFF): re-establish the
     * surface pass state the lift relies on, else the lift writes the
     * reflection OPAQUELY over the pigment (PO 2026-08-29: "blood reflects
     * nothing"). */
    {
        glStateBits_t pass_bits = GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE
                                | GLS_BLEND_BLEND;
        if (cc_debug_cvar()->integer >= 3)
            pass_bits |= GLS_DEPTHTEST_DISABLE;
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
        GL_InvalidateStateBits();
        GL_StateBits(pass_bits);
        R_AvfxBindSceneColorDrawBuffer_();
        qglViewport(gls.viewport[0], gls.viewport[1], gls.viewport[2], gls.viewport[3]);
        if (qglBlendEquation)
            qglBlendEquation(GL_FUNC_ADD);
        qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        qglEnable(GL_POLYGON_OFFSET_FILL);
        qglPolygonOffset(-1.0f, -1.0f);
        qglDisable(GL_SCISSOR_TEST);
        qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    /* The bit is shared with the sky-phase ship stamp: clear it (mask
     * scoped) before the first lift use so a ship pixel never gates the
     * lift, and the un-stamp pass returns it to zero afterwards. */
    qglStencilMask(CC_STENCIL_BIT_BLOOD_LIFT);
    qglClear(GL_STENCIL_BUFFER_BIT);
    /* pass 0: union coverage into the R8 target (GL_MAX, no depth);
     * pass 1: reflection lift (rain composition, stencil-gated, once per
     *         pixel, weight = union coverage);
     * pass 2: un-stamp (mask mode, colour off, GL_ZERO). */
    for (int pass = have_cov ? 0 : 1; pass < 3; pass++) {
        const float pass_mode = pass == 0 ? 2.0f : pass == 1 ? 1.0f : 0.0f;
        const float alpha_cut = pass == 2 ? 0.004f : 0.0f;

        if (pass == 0) {
            static const GLenum att0[1] = { GL_COLOR_ATTACHMENT0 };
            GL_BindFramebufferTracked(GL_FRAMEBUFFER, cr.cov_fbo);
            qglDrawBuffers(1, att0);
            qglViewport(0, 0, cr.cov_w, cr.cov_h);
            qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            qglClear(GL_COLOR_BUFFER_BIT);
            if (qglBlendEquation)
                qglBlendEquation(GL_MAX);
            qglBlendFunc(GL_ONE, GL_ONE);
            qglDisable(GL_DEPTH_TEST);
        } else if (pass == 1) {
            if (have_cov) {
                if (qglBlendEquation)
                    qglBlendEquation(GL_FUNC_ADD);
                GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
                R_AvfxBindSceneColorDrawBuffer_();
                qglViewport(gls.viewport[0], gls.viewport[1],
                            gls.viewport[2], gls.viewport[3]);
                qglEnable(GL_DEPTH_TEST);
            }
            /* Rain composition: alpha-blend toward the reflected scene by
             * the per-pixel Fresnel weight times the union coverage. */
            qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            qglEnable(GL_STENCIL_TEST);
            qglStencilMask(lift_bit);
            /* Pass where the bit is still clear (NOTEQUAL ref=bit under
             * mask=bit); REPLACE writes the reference, i.e. sets the bit. */
            qglStencilFunc(GL_NOTEQUAL, (GLint)lift_bit, lift_bit);
            qglStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        } else {
            qglStencilFunc(GL_ALWAYS, 0, lift_bit);
            qglStencilOp(GL_KEEP, GL_KEEP, GL_ZERO);
            qglColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        }
        {
            int nranges = 0;
            for (int li = 0; li < n; li++) {
                const int k = list[li];
                const r_avfx_contact_stain_t *s =
                    &cr.frame.stains[cr.reflective_idx[k]];
                const cc_fan_receiver_t fan_receiver = {
                    s->normal, s->water_conform, s->solid_face,
                    s->solid_group, s->solid_gen, 1.35f
                };
                const float rough = Q_clipf(s->normal[2], 0.0f, 1.0f);
                const int need = cc_fan_vertex_count(s->fan_extents, 1.0f,
                                                     &fan_receiver);
                int first, count;
                /* Same key as the pigment pass for an owner sheet, so
                 * this is a cache hit - no emission in these passes. */
                if (cc_geo_range_(cc_geo_key_stain_(s, rough), need,
                                  cc_geo_emit_stain_, s, rough,
                                  &first, &count)) {
                    cc_geo_first[nranges] = first;
                    cc_geo_count[nranges] = count;
                    nranges++;
                }
                if (pass == 1)
                    fans++;
            }
            cc_draw_geo_ranges_(cc_geo_first, cc_geo_count, nranges,
                                cr.blood_texnum, &cr.decal, alpha_cut,
                                pass_mode, false);
        }
    }
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglStencilMask(0xFF);
    qglStencilFunc(GL_ALWAYS, 0, 0xFF);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    qglDisable(GL_STENCIL_TEST);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    cc_lift_planar_valid = false;
    return fans;
}

/* footprint weight of a sheet for the planar plane ranking (wu^2) */
static float cc_sheet_area_(const r_avfx_contact_stain_t *s)
{
    float r = 0.0f;
    for (int j = 0; j < R_AVFX_FAN_N; j++)
        r += s->fan_extents[j];
    r /= (float)R_AVFX_FAN_N;
    return 3.14159265f * r * r;
}

void R_DrawAvfxContactSurfacePass(bool before_water)
{
    int verts;
    bool profile;
    uint64_t pass_t0;

    if (!cr.have_frame)
        return;
    if (cr.frame.stain_count <= 0 && cr.frame.decal_count <= 0)
        return;
    if (before_water ? cr.underwater_decal_count == 0
        : cr.frame.stain_count == 0 &&
          cr.frame.decal_count == cr.underwater_decal_count)
        return;
    if (!cc_build_programs())
        return;
    cc_register_atlases();

    profile = cc_profile_enabled();
    pass_t0 = profile ? Sys_Microseconds() : 0;
    if (profile && (before_water || cr.underwater_decal_count == 0)) {
        cr.diag.fan_upload_us_current = 0;
        cr.diag.fan_draw_us_current = 0;
        cr.diag.fan_batches_current = 0;
        cr.diag.surface_us_last = 0;
    }

    /* World decals: depth test on, depth writes OFF, receiver-aware normal
     * bias already applied by the client receiver. */
    /* Diag >= 3: the depth-content experiment - one variable, nothing
     * else.  If the flicker's dead frames come alive with the depth
     * test off, the killer is what an earlier pass left in the depth
     * buffer, not the fans, the program or the blend. */
    glStateBits_t pass_bits = GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE
                            | GLS_BLEND_BLEND;
    if (cc_debug_cvar()->integer >= 3)
        pass_bits |= GLS_DEPTHTEST_DISABLE;
    GL_StateBits(pass_bits);
    R_AvfxBindSceneColorDrawBuffer_();
    /* Contact owns its blend algebra explicitly.  A previous subtract/max
     * pass must not change blood alpha or the crater multiplicative equation. */
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    /* Same stable receiver clearance the accepted wet-sheen overlay pass
     * uses (tess.c GL_DrawAvfxOverlays): a translucent depth-tested layer
     * nearly coplanar with a tessellated floor flips its depth equality per
     * fragment at grazing angles and reads as camera-dependent bare-floor
     * chunks.  The normal lift alone cannot cover the CPU-conformed fan vs
     * GPU-displaced floor difference; polygon offset does, without touching
     * the depth test itself. */
    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-1.0f, -1.0f);

    /* Each selected pass owns a fence serial, including the early pass when
     * there are no blood sheets. Never upload/reclaim against a late-only
     * serial while an underwater draw is still in flight. */
    const bool geo = cc_ensure_geo_buffer_();
    if (geo) {
        cc_fence_poll_();
        cc_submit_serial++;
        cc_geo_cache_gc(&cc_geo, cr.diag.frames, cc_submit_serial);
        cc_geo_cache_poll(&cc_geo, cc_submit_serial, cc_completed_serial);
    }

    if (!before_water) {
    /* --- blood stains, pools and wall drips ---
     * Sheets come from the persistent geometry cache: a sheet whose inputs
     * did not change since the last frame costs no CPU emission and no
     * upload; the drips (small, few) keep the streaming scratch path. */
    {
        int nranges = 0, fb_verts = 0;
        for (int i = 0; i < cr.frame.stain_count && geo; i++) {
            const r_avfx_contact_stain_t *s = &cr.frame.stains[i];
            const cc_fan_receiver_t fan_receiver = {
                s->normal, s->water_conform, s->solid_face,
                s->solid_group, s->solid_gen, 1.35f
            };
            const float rough = s->reflection_owner
                && Q2PX_PuddleReflectionReceiverEligible(s->normal)
                    ? Q_clipf(s->normal[2], 0.0f, 1.0f) : 0.0f;
            const int need = cc_fan_vertex_count(s->fan_extents, 1.0f,
                                                 &fan_receiver);
            int first, count;
            if (cc_geo_range_(cc_geo_key_stain_(s, rough), need,
                              cc_geo_emit_stain_, s, rough, &first, &count)) {
                cc_geo_first[nranges] = first;
                cc_geo_count[nranges] = count;
                nranges++;
            } else if (need > 0 && cc_geo_table_fault) {
                /* The cache could not serve this sheet: stream it.  A cache
                 * is an optimisation, never a reason for a missing sheet. */
                if (fb_verts + need > AVFX_CC_FAN_SCRATCH_VERTS) {
                    cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.blood_texnum,
                                      4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
                    fb_verts = 0;
                }
                fb_verts += cc_geo_emit_stain_(
                    &cc_fan_scratch[fb_verts * AVFX_CC_FAN_FLOATS], s, rough);
                cr.diag.geo_fallbacks++;
            }
            cr.diag.stains_drawn++;
        }
        cc_draw_geo_ranges_(cc_geo_first, cc_geo_count, nranges,
                            cr.blood_texnum, &cr.decal, 0.0f, 0.0f, false);
        if (fb_verts > 0)
            cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.blood_texnum,
                              4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
        if (!geo) {
            /* No arena at all (no VAO support): the whole pass streams. */
            for (int i = 0; i < cr.frame.stain_count; i++) {
                const r_avfx_contact_stain_t *s = &cr.frame.stains[i];
                const float rough = s->reflection_owner
                    && Q2PX_PuddleReflectionReceiverEligible(s->normal)
                        ? Q_clipf(s->normal[2], 0.0f, 1.0f) : 0.0f;
                if (fb_verts + AVFX_CC_FAN_MAX_VERTS > AVFX_CC_FAN_SCRATCH_VERTS) {
                    cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.blood_texnum,
                                      4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
                    fb_verts = 0;
                }
                fb_verts += cc_geo_emit_stain_(
                    &cc_fan_scratch[fb_verts * AVFX_CC_FAN_FLOATS], s, rough);
                cr.diag.stains_drawn++;
            }
            cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.blood_texnum,
                              4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
        }
        cr.diag.fans_current += (unsigned)nranges;
    }
    verts = 0;
    for (int i = 0; i < cr.frame.stain_count; i++) {
        const r_avfx_contact_stain_t *s = &cr.frame.stains[i];
        const cc_fan_receiver_t drip_receiver = {
            s->normal, s->water_conform, s->solid_face,
            s->solid_group, s->solid_gen, 1.0f
        };
        int n, need;

        /* Wall drips are short fans strung down the same receiver. */
        for (int d = 0; d < s->drip_count; d++) {
            float small[R_AVFX_FAN_N];
            for (int k = 0; k < R_AVFX_FAN_N; k++)
                small[k] = s->fan_extents[k] * 0.22f;
            need = cc_fan_vertex_count(small, 1.0f - 0.08f * (float)d,
                                       &drip_receiver);
            if (verts + need > AVFX_CC_FAN_SCRATCH_VERTS) {
                cc_draw_fan_batch(cc_fan_scratch, verts, cr.blood_texnum,
                                  4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
                verts = 0;
            }
            n = cc_emit_fan(&cc_fan_scratch[verts * AVFX_CC_FAN_FLOATS],
                            s->drip[d], s->axis_u, s->axis_v, small,
                            1.0f - 0.08f * (float)d, s->rgba,
                            -1.0f - (float)((s->seed + (uint32_t)d * 7u) & 15u),
                            s->wet ? 1.0f : 0.0f, 1.0f,
                            (float)((s->seed + (uint32_t)d) & 0xFFFF),
                            &drip_receiver);
            verts += n;
        }
    }
    cc_draw_fan_batch(cc_fan_scratch, verts, cr.blood_texnum,
                      4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);

    /* --- blood reflection lift: ONCE per covered pixel, per canonical plane ---
     * Only reflection-owner sheets (the materialised view), gated by a free
     * stencil bit: the first sheet to cover a pixel sets the bit and runs the
     * SSR march, every stacked sheet behind it is rejected by the stencil test
     * before its fragment runs; a cheap un-stamp returns the bit to zero.
     * Codex directive 2026-08-29 (camera-pitch reflection loss): the sheets
     * are grouped by canonical receiver plane through the shared liquid
     * planar engine; every selected plane (bounded by the scene-reflection
     * quality) gets ONE reflected planar scene capture (Mirror Surfaces
     * capture, real reflected BSP world including off-screen geometry) that
     * its coplanar sheets consume as the reflection BASE, SSR refining it
     * where the trace has a valid hit; unselected planes keep the SSR-only
     * path.  Vertical sheets never reach the lift (reflection_owner). */
    if (cr.reflective_count > 0 && gl_config.stencilbits && cr.geo_vao
        && cr.frame.blood_scene_reflection_strength > 0.001f
        && glr.avfx_reflect_snapshot_valid) {
        static avfx_lp_receiver_t lp_recv[R_AVFX_CONTACT_MAX_STAINS];
        static avfx_lp_group_t lp_groups[AVFX_LP_MAX_GROUPS];
        static int lp_member[R_AVFX_CONTACT_MAX_STAINS];
        static int lp_list[R_AVFX_CONTACT_MAX_STAINS];
        const uint64_t lift_t0 = profile ? Sys_Microseconds() : 0;
        const GLuint owner_fb = cc_owner_fb_();
        const bool have_cov = cc_ensure_coverage_target_();
        int lift_fans = 0;
        unsigned planar_sheets = 0, ssr_only_sheets = 0;
        for (int k = 0; k < cr.reflective_count; k++) {
            const r_avfx_contact_stain_t *s = &cr.frame.stains[cr.reflective_idx[k]];
            VectorCopy(s->normal, lp_recv[k].normal);
            lp_recv[k].dist = DotProduct(s->normal, s->origin);
            lp_recv[k].area = cc_sheet_area_(s);
        }
        const int lp_quality = (int)(cr.frame.blood_scene_reflection_quality + 0.5f);
        const avfx_lp_plan_t plan = R_AvfxLiquidPlanar_Plan(lp_recv, cr.reflective_count,
                                                          lp_quality, lp_groups);
        for (int k = 0; k < cr.reflective_count; k++)
            lp_member[k] = avfx_lp_group_of(lp_groups, plan.groups,
                                            lp_recv[k].normal, lp_recv[k].dist);
        /* selected planes: capture, then their sheets; then the remainder SSR-only */
        for (int g = 0; g <= plan.groups; g++) {
            const bool remainder = g == plan.groups;
            if (!remainder && !lp_groups[g].selected)
                continue;
            int n = 0;
            for (int k = 0; k < cr.reflective_count; k++) {
                const int m = lp_member[k];
                const bool mine = remainder ? (m < 0 || !lp_groups[m].selected) : (m == g);
                if (mine)
                    lp_list[n++] = k;
            }
            if (n <= 0)
                continue;
            bool planar = false;
            if (!remainder) {
                /* the group's receiver faces drive the reflected PVS of the capture */
                static int lp_faces[R_AVFX_CONTACT_MAX_STAINS];
                int nf = 0;
                for (int li = 0; li < n; li++) {
                    const int f = cr.frame.stains[cr.reflective_idx[lp_list[li]]].solid_face;
                    if (f < 0)
                        continue;
                    int dup = 0;
                    for (int k = 0; k < nf; k++)
                        if (lp_faces[k] == f) { dup = 1; break; }
                    if (!dup)
                        lp_faces[nf++] = f;
                }
                planar = R_AvfxLiquidPlanar_Capture(lp_groups[g].normal, lp_groups[g].dist,
                                                    lp_faces, nf, false, NULL);
            }
            lift_fans += cc_lift_group_(lp_list, n, planar, owner_fb, have_cov);
            if (planar)
                planar_sheets += (unsigned)n;
            else
                ssr_only_sheets += (unsigned)n;
        }
        R_AvfxLiquidPlanar_NoteReceivers(planar_sheets, ssr_only_sheets, 0);
        cr.diag.lift_fans_current += (unsigned)lift_fans;
        if (profile)
            cr.diag.lift_us_current +=
                (unsigned)(Sys_Microseconds() - lift_t0);
    }

    } /* blood films and their reflections are late-only */

    /* --- weapon impact marks ---
     * Their shader outputs alpha-weighted attenuation.  GL_DST_COLOR turns
     * that into dst*(1-alpha + alpha*factor), so weapon impact marks multiply
     * the receiver instead of painting a fixed gray RGB over every material. */
    qglBlendFunc(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA);
    {
        int nranges = 0, fb_verts = 0;
        for (int i = 0; i < cr.frame.decal_count && geo; i++) {
            const r_avfx_contact_decal_t *d = &cr.frame.decals[i];
            if (d->underwater != before_water)
                continue;
            const cc_fan_receiver_t fan_receiver = {
                d->normal, d->water_conform, d->solid_face,
                d->solid_group, d->solid_gen, 1.35f
            };
            float extents[R_AVFX_FAN_N];
            int first, count, need;
            for (int k = 0; k < R_AVFX_FAN_N; k++)
                extents[k] = min(d->fan_extents[k], d->size);
            need = cc_fan_vertex_count(extents, 1.0f, &fan_receiver);
            if (cc_geo_range_(cc_geo_key_decal_(d), need, cc_geo_emit_decal_,
                              d, 0.0f, &first, &count)) {
                cc_geo_first[nranges] = first;
                cc_geo_count[nranges] = count;
                nranges++;
            } else if (need > 0 && cc_geo_table_fault) {
                if (fb_verts + need > AVFX_CC_FAN_SCRATCH_VERTS) {
                    cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.impact_texnum,
                                      4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
                    fb_verts = 0;
                }
                fb_verts += cc_geo_emit_decal_(
                    &cc_fan_scratch[fb_verts * AVFX_CC_FAN_FLOATS], d, 0.0f);
                cr.diag.geo_fallbacks++;
            }
            cr.diag.decals_drawn++;
        }
        cc_draw_geo_ranges_(cc_geo_first, cc_geo_count, nranges,
                            cr.impact_texnum, &cr.decal, 0.0f, 0.0f, false);
        if (fb_verts > 0)
            cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.impact_texnum,
                              4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
        if (!geo) {
            for (int i = 0; i < cr.frame.decal_count; i++) {
                const r_avfx_contact_decal_t *d = &cr.frame.decals[i];
                if (d->underwater != before_water)
                    continue;
                if (fb_verts + AVFX_CC_FAN_MAX_VERTS > AVFX_CC_FAN_SCRATCH_VERTS) {
                    cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.impact_texnum,
                                      4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
                    fb_verts = 0;
                }
                fb_verts += cc_geo_emit_decal_(
                    &cc_fan_scratch[fb_verts * AVFX_CC_FAN_FLOATS], d, 0.0f);
                cr.diag.decals_drawn++;
            }
            cc_draw_fan_batch(cc_fan_scratch, fb_verts, cr.impact_texnum,
                              4.0f, 4.0f, &cr.decal, 0.0f, false, 0.0f);
        }
        cr.diag.fans_current += (unsigned)nranges;
    }
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    if (cr.geo_vbo)
        cc_fence_submit_();

    if (profile) {
        const unsigned surface_us =
            (unsigned)(Sys_Microseconds() - pass_t0);
        cr.diag.surface_passes_profiled++;
        cr.diag.surface_us_last += surface_us;
        cr.diag.surface_us_max = max(cr.diag.surface_us_max, cr.diag.surface_us_last);
        cr.diag.fan_upload_us_last = cr.diag.fan_upload_us_current;
        cr.diag.fan_upload_us_max = max(cr.diag.fan_upload_us_max,
                                        cr.diag.fan_upload_us_current);
        cr.diag.fan_draw_us_last = cr.diag.fan_draw_us_current;
        cr.diag.fan_draw_us_max = max(cr.diag.fan_draw_us_max,
                                      cr.diag.fan_draw_us_current);
        cr.diag.fan_batches_last = cr.diag.fan_batches_current;
    }

}

void R_DrawAvfxContactParticlePass(void)
{
    int n = 0;
    int blood_n, debris_n, vapor_n, haze_n;
    const bool pass_profile = cc_profile_enabled();
    const uint64_t pass_t0 = pass_profile ? Sys_Microseconds() : 0;

    if (!cr.have_frame)
        return;
    if (cr.frame.particle_count <= 0 && cr.frame.vapor_count <= 0)
        return;
    if (!cc_build_programs())
        return;
    cc_register_atlases();

    /* Blood is alpha/material blended; the vapor family keeps its own bucket.
     * There is deliberately NO global additive blend for the whole layer. */
    blood_n = 0;
    for (int i = 0; i < cr.frame.particle_count; i++) {
        const r_avfx_contact_particle_t *p = &cr.frame.particles[i];
        GLfloat *o;
        if (p->kind != R_AVFX_CONTACT_PARTICLE_BLOOD)
            continue;
        if (n >= R_AVFX_CONTACT_MAX_PARTICLES)
            break;
        o = &cc_particle_scratch[n * AVFX_CC_PARTICLE_FLOATS];
        o[0] = p->origin[0]; o[1] = p->origin[1]; o[2] = p->origin[2];
        o[3] = p->prev_origin[0]; o[4] = p->prev_origin[1];
        o[5] = p->prev_origin[2];
        o[6] = p->size;
        o[7] = p->fade;
        o[8] = (float)(p->seed & 0xFFFF);
        o[9] = 0.0f;
        n++;
        blood_n++;
    }
    debris_n = 0;
    for (int i = 0; i < cr.frame.particle_count; i++) {
        const r_avfx_contact_particle_t *p = &cr.frame.particles[i];
        GLfloat *o;
        if (p->kind != R_AVFX_CONTACT_PARTICLE_DEBRIS)
            continue;
        if (n >= R_AVFX_CONTACT_MAX_PARTICLES)
            break;
        o = &cc_particle_scratch[n * AVFX_CC_PARTICLE_FLOATS];
        o[0] = p->origin[0]; o[1] = p->origin[1]; o[2] = p->origin[2];
        o[3] = p->prev_origin[0]; o[4] = p->prev_origin[1];
        o[5] = p->prev_origin[2];
        o[6] = p->size;
        o[7] = p->fade;
        o[8] = (float)(p->seed & 0xFFFF);
        o[9] = 2.0f;
        n++;
        debris_n++;
    }
    vapor_n = 0;
    haze_n = 0;
    for (int i = 0; i < cr.frame.vapor_count; i++) {
        const r_avfx_contact_vapor_t *v = &cr.frame.vapor[i];
        GLfloat *o;
        if (v->kind == R_AVFX_CONTACT_VAPOR_HAZE) {
            haze_n++;
            continue;
        }
        if (n >= R_AVFX_CONTACT_MAX_PARTICLES)
            break;
        o = &cc_particle_scratch[n * AVFX_CC_PARTICLE_FLOATS];
        o[0] = v->origin[0]; o[1] = v->origin[1]; o[2] = v->origin[2];
        o[3] = v->origin[0]; o[4] = v->origin[1]; o[5] = v->origin[2];
        o[6] = v->size;
        o[7] = v->alpha;
        o[8] = (float)(v->seed & 0xFFFF);
        o[9] = 1.0f;
        n++;
        vapor_n++;
    }

    if (n <= 0)
        return;
    if (!cc_ensure_particle_buffers(n * AVFX_CC_PARTICLE_FLOATS))
        return;

    GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE | GLS_BLEND_BLEND);
    R_AvfxBindSceneColorDrawBuffer_();

    qglBindVertexArray(cr.particle_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.particle_inst_vbo);
    /* Orphan first (same contract as the fan stream): a SubData into the
     * store the previous frame's draw may still be reading makes the driver
     * WAIT for that draw - a CPU<->GPU serialisation that shows as low GPU
     * load with a collapsed frame rate exactly when the scene is heavy
     * (PO 2026-08-28 14:26/14:38 judder facing pools with corpses). */
    qglBufferData(GL_ARRAY_BUFFER,
                  (GLsizeiptr)cr.particle_inst_floats * sizeof(GLfloat), NULL,
                  GL_STREAM_DRAW);
    qglBufferSubData(GL_ARRAY_BUFFER, 0,
                     (GLsizeiptr)n * AVFX_CC_PARTICLE_FLOATS * sizeof(GLfloat),
                     cc_particle_scratch);
    cr.diag.upload_bytes +=
        (unsigned)(n * AVFX_CC_PARTICLE_FLOATS * sizeof(GLfloat));

    if (blood_n > 0) {
        cc_begin_program(&cr.particle, cr.blood_texnum, 4.0f, 4.0f);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                                 blood_n);
        cr.diag.particles_drawn += (unsigned)blood_n;
    }
    if (debris_n > 0) {
        const GLsizei stride = AVFX_CC_PARTICLE_FLOATS * sizeof(GLfloat);
        const size_t base = (size_t)blood_n * (size_t)stride;
        static const GLint widths[3] = { 3, 3, 4 };
        static const size_t offs[3] = { 0, 3, 6 };
        for (GLuint slot = 1; slot <= 3; slot++)
            qglVertexAttribPointer(slot, widths[slot - 1], GL_FLOAT, GL_FALSE,
                                   stride,
                                   (void *)(base + offs[slot - 1]
                                            * sizeof(GLfloat)));
        cc_begin_program(&cr.particle, cr.impact_texnum, 4.0f, 4.0f);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                                 debris_n);
        cr.diag.particles_drawn += (unsigned)debris_n;
        cr.diag.debris_drawn += (unsigned)debris_n;
    }
    if (vapor_n > 0) {
        /* The vapor bucket starts after the blood run; rebind the instance
         * pointer base instead of a second upload. */
        const GLsizei stride = AVFX_CC_PARTICLE_FLOATS * sizeof(GLfloat);
        const size_t base = (size_t)(blood_n + debris_n) * (size_t)stride;
        static const GLint widths[3] = { 3, 3, 4 };
        static const size_t offs[3] = { 0, 3, 6 };
        for (GLuint slot = 1; slot <= 3; slot++)
            qglVertexAttribPointer(slot, widths[slot - 1], GL_FLOAT, GL_FALSE,
                                   stride,
                                   (void *)(base + offs[slot - 1]
                                            * sizeof(GLfloat)));
        cc_begin_program(&cr.particle, cr.vapor_texnum, 2.0f, 2.0f);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                                 vapor_n);
        cr.diag.vapor_drawn += (unsigned)vapor_n;
    }
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    cc_end_program();

    /* ---- optional heat shimmer ---- */
    if (haze_n > 0 && R_AvfxContact_HeatHazeSupported()
        && glr.framebuffer_bound && glr.scene_width > 0
        && glr.scene_height > 0) {
        static const GLenum att0[1] = { GL_COLOR_ATTACHMENT0 };
        int hn = 0;

        /* Snapshot the live scene colour into our own small target with a
         * plain blit: no program, VAO, draw-buffer or draw-state change, so
         * nothing that follows inherits a torn-down state (the accepted
         * reflect-snapshot pattern). */
        const GLuint owner_fb = cc_owner_fb_();
        GL_BindFramebufferTracked(GL_READ_FRAMEBUFFER, owner_fb);
        GL_BindFramebufferTracked(GL_DRAW_FRAMEBUFFER, cr.haze_fbo);
        qglReadBuffer(GL_COLOR_ATTACHMENT0);
        qglDrawBuffers(1, att0);
        qglBlitFramebuffer(0, 0, glr.scene_width, glr.scene_height,
                           0, 0, cr.haze_w, cr.haze_h,
                           GL_COLOR_BUFFER_BIT, GL_LINEAR);
        GL_BindFramebufferTracked(GL_READ_FRAMEBUFFER, 0);
        GL_BindFramebufferTracked(GL_DRAW_FRAMEBUFFER, 0);
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
        R_AvfxBindSceneColorDrawBuffer_();

        for (int i = 0; i < cr.frame.vapor_count
                        && hn < R_AVFX_CONTACT_MAX_PARTICLES; i++) {
            const r_avfx_contact_vapor_t *v = &cr.frame.vapor[i];
            GLfloat *o;
            if (v->kind != R_AVFX_CONTACT_VAPOR_HAZE)
                continue;
            o = &cc_particle_scratch[hn * AVFX_CC_PARTICLE_FLOATS];
            o[0] = v->origin[0]; o[1] = v->origin[1]; o[2] = v->origin[2];
            o[3] = v->origin[0]; o[4] = v->origin[1]; o[5] = v->origin[2];
            o[6] = v->size;
            o[7] = v->alpha;
            o[8] = (float)(v->seed & 0xFFFF);
            o[9] = 2.0f;
            hn++;
        }
        if (hn > 0 && cc_ensure_particle_buffers(hn * AVFX_CC_PARTICLE_FLOATS)) {
            GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE
                         | GLS_BLEND_BLEND);
            qglBindVertexArray(cr.particle_vao);
            qglBindBuffer(GL_ARRAY_BUFFER, cr.particle_inst_vbo);
            qglBufferData(GL_ARRAY_BUFFER,
                          (GLsizeiptr)cr.particle_inst_floats * sizeof(GLfloat),
                          NULL, GL_STREAM_DRAW);   /* orphan, never wait */
            qglBufferSubData(GL_ARRAY_BUFFER, 0,
                             (GLsizeiptr)hn * AVFX_CC_PARTICLE_FLOATS
                             * sizeof(GLfloat), cc_particle_scratch);
            cc_begin_program(&cr.haze, cr.haze_tex, 1.0f, 1.0f);
            if (cr.haze.loc_scene >= 0)
                qglUniform1i(cr.haze.loc_scene, TMU_TEXTURE);
            if (cr.haze.loc_screen_inv >= 0) {
                const GLfloat inv[2] = {
                    glr.scene_width  > 0 ? 1.0f / (GLfloat)glr.scene_width : 0.0f,
                    glr.scene_height > 0 ? 1.0f / (GLfloat)glr.scene_height : 0.0f
                };
                qglUniform2fv(cr.haze.loc_screen_inv, 1, inv);
            }
            qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                                     hn);
            qglBindBuffer(GL_ARRAY_BUFFER, 0);
            cc_end_program();
            cr.diag.haze_drawn += (unsigned)hn;
        }
    }
    if (pass_profile)
        cr.diag.particle_us_current +=
            (unsigned)(Sys_Microseconds() - pass_t0);
}

bool R_AvfxContact_EntityHasWounds(int entity_number)
{
    if (!cr.have_frame)
        return false;
    for (int i = 0; i < cr.frame.wound_count; i++)
        if (cr.frame.wounds[i].entity_number == entity_number)
            return true;
    return false;
}

/* ------------------------------------------------------------------ */
/* Model wounds: ONE batched pass per view (Codex 2026-08-29 1.3/1.4).  */
/*                                                                      */
/* The old path ran inside GL_DrawAliasModel for every alias draw that  */
/* carried the actor's number - the physical body AND every highlight,  */
/* shell, linked-model and reflection copy - orphaning the VBO per wound */
/* and issuing one draw per fragment (98 wounds x 24 = 2,352 draws per   */
/* copy), outside every timer.  Now: the owning render entity is claimed */
/* exactly once per view through the shared predicate, its wounds are   */
/* gathered by the shipped batcher into contiguous storage, uploaded     */
/* once per actor into a VBO orphaned once per VIEW, and drawn with one  */
/* call, under GPUT_CONTACT_WOUNDS and c.batchesDrawn.                   */
/* ------------------------------------------------------------------ */
typedef struct {
    const r_avfx_contact_wound_t *w;
    const model_t *mod;
    const maliasmesh_t *mesh;      /* MD2/MD3 mesh, NULL on the skeleton */
    const maliasframe_t *fr, *ofr;
    const uint16_t *indices;
    bool skel;
} cc_wound_src_t;

/* Model-space triangle of one fragment, or false (out of range / no data).
 * Every index is proven before any model array is read. */
static bool cc_wound_tri_src_(void *ctx, const cc_wound_batch_item_t *item,
                              int fragment, float out[3][3])
{
    const cc_wound_src_t *s = ctx;
    const r_avfx_contact_wound_t *w = s->w;
    int tri;
    (void)item;
    if (fragment < 0 || fragment >= w->anchor.fragment_count
        || fragment >= R_AVFX_CONTACT_WOUND_FRAGMENTS)
        return false;
    tri = w->anchor.fragments[fragment];
    if (tri < 0)
        return false;
    if (s->skel) {
#if USE_MD5
        vec3_t skinned[3];
        if (!R_AvfxMd5SampleWoundTri(s->mod, w->anchor.mesh_index, tri,
                                     w->frame, w->oldframe, w->backlerp,
                                     skinned))
            return false;
        for (int k = 0; k < 3; k++)
            VectorCopy(skinned[k], out[k]);
        return true;
#else
        return false;
#endif
    }
    if (!s->mesh || !s->indices || !s->fr || !s->ofr)
        return false;
    if (tri * 3 + 2 >= s->mesh->numindices)
        return false;
    for (int k = 0; k < 3; k++) {
        const int vi = s->indices[tri * 3 + k];
        vec3_t cur, old;
        if (vi < 0 || vi >= s->mesh->numverts)
            return false;
        cc_vert_position(s->mesh, s->fr, vi, cur);
        cc_vert_position(s->mesh, s->ofr, vi, old);
        LerpVector(cur, old, w->backlerp, out[k]);
    }
    return true;
}

static q2px_contact_wound_owner_state_t cc_wound_owner;

/* Draws the batch of `entity_number` (already claimed).  Returns draws. */
static int cc_wound_draw_entity_(int entity_number, bool orphan, int *vbo_verts)
{
    static cc_wound_batch_item_t items[R_AVFX_CONTACT_MAX_WOUNDS];
    int n = 0, drawn = 0;
    /* Gather in TWO steps: the batcher wants one item per wound with a
     * triangle source; the source needs the resolved model, so each item's
     * context is its own record. */
    for (int i = 0; i < cr.frame.wound_count && n < R_AVFX_CONTACT_MAX_WOUNDS; i++) {
        const r_avfx_contact_wound_t *w = &cr.frame.wounds[i];
        if (w->entity_number != entity_number)
            continue;
        cc_wound_batch_item_t *it = &items[n];
        vec3_t axis[3];
        memset(it, 0, sizeof(*it));
        it->entity_number = w->entity_number;
        it->anchored = w->anchored;
        it->fragment_count = w->anchor.fragment_count;
        VectorCopy(w->origin, it->origin);
        AnglesToAxis(w->angles, axis);
        for (int a = 0; a < 3; a++)
            VectorCopy(axis[a], it->axis[a]);
        it->rgba[0] = w->rgba.u8[0]; it->rgba[1] = w->rgba.u8[1];
        it->rgba[2] = w->rgba.u8[2]; it->rgba[3] = w->rgba.u8[3];
        it->seed = w->seed;
        it->age = w->age;
        n++;
    }
    if (!n)
        return 0;
    /* One item = one record; the batcher calls the source per fragment with
     * the item, and the source resolves the record by position. */
    int verts_total = 0;
    for (int i = 0; i < n; i++) {
        cc_wound_src_t src;
        const r_avfx_contact_wound_t *w = NULL;
        int seen = 0;
        for (int j = 0; j < cr.frame.wound_count; j++) {
            if (cr.frame.wounds[j].entity_number != entity_number)
                continue;
            if (seen++ == i) { w = &cr.frame.wounds[j]; break; }
        }
        if (!w)
            continue;
        memset(&src, 0, sizeof(src));
        src.w = w;
        src.mod = MOD_ForHandle(w->model);
        if (!src.mod || src.mod->type != MOD_ALIAS) {
            cr.diag.wound_refused++;
            continue;
        }
        src.skel = w->anchor.md5;
        if (!src.skel) {
            if (!src.mod->meshes || !src.mod->frames || src.mod->nummeshes <= 0
                || w->anchor.mesh_index < 0
                || w->anchor.mesh_index >= src.mod->nummeshes
                || src.mod->numframes <= 0) {
                cr.diag.wound_refused++;
                continue;
            }
            src.mesh = &src.mod->meshes[w->anchor.mesh_index];
            src.indices = src.mesh->cpu_indices ? src.mesh->cpu_indices
                                                : src.mesh->indices;
            src.fr = &src.mod->frames[Q_clip(w->frame, 0, src.mod->numframes - 1)];
            src.ofr = &src.mod->frames[Q_clip(w->oldframe, 0, src.mod->numframes - 1)];
        }
        const int cap = (int)(sizeof(cc_wound_scratch) / sizeof(cc_wound_scratch[0]))
                        / AVFX_CC_FAN_FLOATS;
        if (verts_total + R_AVFX_CONTACT_WOUND_FRAGMENTS * 3 > cap)
            break;
        cc_wound_batch_plan_t plan = cc_wound_batch_build(
            &items[i], 1, entity_number, cc_wound_tri_src_, &src,
            &cc_wound_scratch[verts_total * AVFX_CC_FAN_FLOATS],
            cap - verts_total);
        verts_total += plan.verts;
        cr.diag.wound_fragments += (unsigned)plan.triangles;
        cr.diag.wound_refused += (unsigned)plan.wounds_refused;
        cr.diag.wound_fragments_skipped += (unsigned)plan.fragments_skipped;
    }
    if (verts_total <= 0)
        return 0;
    /* One upload per actor into the view VBO (orphaned once per view by the
     * caller), one draw per actor. */
    const GLsizeiptr bytes = (GLsizeiptr)verts_total * AVFX_CC_FAN_FLOATS * sizeof(GLfloat);
    const GLintptr offset = (GLintptr)(*vbo_verts) * AVFX_CC_FAN_FLOATS * sizeof(GLfloat);
    if (!cc_ensure_wound_buffers((*vbo_verts + verts_total) * AVFX_CC_FAN_FLOATS))
        return 0;
    qglBindVertexArray(cr.wound_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, cr.wound_vbo);
    if (orphan)
        qglBufferData(GL_ARRAY_BUFFER,
                      (GLsizeiptr)cr.wound_floats * sizeof(GLfloat), NULL,
                      GL_STREAM_DRAW);
    qglBufferSubData(GL_ARRAY_BUFFER, offset, bytes, cc_wound_scratch);
    cr.diag.upload_bytes += (unsigned)bytes;
    cr.diag.wound_upload_bytes += (unsigned)bytes;
    cr.diag.wound_uploads++;
    cc_fan_layout();
    cc_begin_program(&cr.wound, cr.blood_texnum, 4.0f, 4.0f);
    qglDrawArrays(GL_TRIANGLES, *vbo_verts, verts_total);
    c.batchesDrawn++;
    drawn++;
    cr.diag.wound_draws++;
    cr.diag.wound_verts += (unsigned)verts_total;
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    cc_end_program();
    cr.diag.wounds_drawn++;
    *vbo_verts += verts_total;
    return drawn;
}

void R_DrawAvfxContactWoundsPass(void)
{
    const bool pass_profile = cc_profile_enabled();
    const uint64_t pass_t0 = pass_profile ? Sys_Microseconds() : 0;
    int vbo_verts = 0;
    bool orphaned = false;

    cr.diag.wound_calls_current++;
    if (!cr.have_frame || cr.frame.wound_count <= 0)
        return;
    if (!cc_build_programs())
        return;
    cc_register_atlases();
    cc_wound_owner.view_generation++;
    /* Exactly one owner per physical actor per view: the first render entity
     * that names the actor AND is not a synthetic copy (highlight, shell,
     * additive, part tint, fold companion, reflection tint) draws its
     * wounds; every later one is a counted duplicate. */
    for (int i = 0; i < glr.fd.num_entities; i++) {
        const entity_t *ent = &glr.fd.entities[i];
        if (!q2px_contact_wound_owner_claim(&cc_wound_owner,
                                            ent->q2prox_contact_entnum,
                                            ent->flags,
                                            cc_wound_owner.view_generation))
            continue;
        if (!R_AvfxContact_EntityHasWounds(ent->q2prox_contact_entnum))
            continue;
        GL_StateBits(GLS_DEPTHMASK_FALSE | GLS_BLEND_BLEND);
        R_AvfxBindSceneColorDrawBuffer_();
        cc_wound_draw_entity_(ent->q2prox_contact_entnum, !orphaned, &vbo_verts);
        orphaned = true;
    }
    cr.diag.wound_owner_duplicates = cc_wound_owner.duplicates;
    if (pass_profile)
        cr.diag.wound_us_current +=
            (unsigned)(Sys_Microseconds() - pass_t0);
}

/* ------------------------------------------------------------------ */
/* Prewarm, variant persistence, shutdown, diagnostics.                */
/* ------------------------------------------------------------------ */

bool R_AvfxContact_Prewarm(void)
{
    if (!cc_build_programs())
        return true;    /* backend cannot carry the family: a clean no-op */
    cc_register_atlases();
    cc_ensure_particle_buffers(AVFX_CC_PARTICLE_FLOATS);
    cc_ensure_fan_buffers(AVFX_CC_FAN_MAX_VERTS * AVFX_CC_FAN_FLOATS);
    cc_ensure_wound_buffers(3 * AVFX_CC_FAN_FLOATS);
    if (cr.haze.prog && !cr.haze_tex && qglBlitFramebuffer && qglGenFramebuffers) {
        const int w = 320, h = 200;     /* a shimmer needs no full resolution */
        qglGenTextures(1, &cr.haze_tex);
        if (cr.haze_tex) {
            gls.texnums[TMU_TEXTURE] = ~(GLuint)0;
            GL_ForceTexture(TMU_TEXTURE, cr.haze_tex);
            qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                          GL_UNSIGNED_BYTE, NULL);
            qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            cr.haze_w = w;
            cr.haze_h = h;
            qglGenFramebuffers(1, &cr.haze_fbo);
            if (cr.haze_fbo) {
                const GLuint owner_fb = cc_owner_fb_();
                GL_BindFramebufferTracked(GL_FRAMEBUFFER, cr.haze_fbo);
                qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                        GL_TEXTURE_2D, cr.haze_tex, 0);
                if (qglCheckFramebufferStatus(GL_FRAMEBUFFER)
                    != GL_FRAMEBUFFER_COMPLETE) {
                    qglDeleteFramebuffers(1, &cr.haze_fbo);
                    cr.haze_fbo = 0;
                }
                GL_BindFramebufferTracked(GL_FRAMEBUFFER, owner_fb);
            }
        }
    }
    return true;
}

void R_AvfxContact_PersistDrawVariants(void)
{
    /* Hard Rule #20: a link is not a draw-time pixel executable.  Persist each
     * program's binary ONCE after its first real in-draw-loop use, through the
     * shared named binary cache. */
    if (!cr.have_frame)
        return;
    if (cr.particle.prog && !cr.particle_variant_persisted
        && cr.diag.particles_drawn + cr.diag.vapor_drawn > 0) {
        GL_ShaderBinarySaveNamed(cr.particle.id, cr.particle.prog,
                                 cr.particle.vsrc, cr.particle.fsrc);
        cr.particle_variant_persisted = true;
    }
    if (cr.decal.prog && !cr.decal_variant_persisted
        && cr.diag.stains_drawn + cr.diag.decals_drawn > 0) {
        GL_ShaderBinarySaveNamed(cr.decal.id, cr.decal.prog,
                                 cr.decal.vsrc, cr.decal.fsrc);
        cr.decal_variant_persisted = true;
    }
    if (cr.wound.prog && !cr.wound_variant_persisted
        && cr.diag.wounds_drawn > 0) {
        GL_ShaderBinarySaveNamed(cr.wound.id, cr.wound.prog,
                                 cr.wound.vsrc, cr.wound.fsrc);
        cr.wound_variant_persisted = true;
    }
}

void R_AvfxContact_Shutdown(void)
{
    if (cr.particle.prog) { qglDeleteProgram(cr.particle.prog); }
    if (cr.decal.prog)    { qglDeleteProgram(cr.decal.prog); }
    if (cr.wound.prog)    { qglDeleteProgram(cr.wound.prog); }
    if (cr.haze.prog)     { qglDeleteProgram(cr.haze.prog); }
    if (cr.particle_vao)  qglDeleteVertexArrays(1, &cr.particle_vao);
    if (cr.fan_vao)       qglDeleteVertexArrays(1, &cr.fan_vao);
    if (cr.wound_vao)     qglDeleteVertexArrays(1, &cr.wound_vao);
    if (cr.particle_inst_vbo) qglDeleteBuffers(1, &cr.particle_inst_vbo);
    if (cr.particle_quad_vbo) qglDeleteBuffers(1, &cr.particle_quad_vbo);
    if (cr.particle_ebo)  qglDeleteBuffers(1, &cr.particle_ebo);
    if (cr.fan_vbo)       qglDeleteBuffers(1, &cr.fan_vbo);
    if (cr.wound_vbo)     qglDeleteBuffers(1, &cr.wound_vbo);
    if (cr.haze_fbo)      qglDeleteFramebuffers(1, &cr.haze_fbo);
    if (cr.haze_tex)      qglDeleteTextures(1, &cr.haze_tex);
    if (cr.cov_fbo)       qglDeleteFramebuffers(1, &cr.cov_fbo);
    if (cr.cov_tex)       qglDeleteTextures(1, &cr.cov_tex);
    if (cr.geo_vao)       qglDeleteVertexArrays(1, &cr.geo_vao);
    if (cr.geo_vbo)       qglDeleteBuffers(1, &cr.geo_vbo);
    cc_fences_reset_();
    memset(&cr, 0, sizeof(cr));
    memset(&cc_geo, 0, sizeof(cc_geo));
}

/* R49 (2026-08-28): one dump must separate the frozen-picture hypotheses:
 * (1) a degenerate / huge sheet fan (place-bound: one BSP face) whose
 *     reflection lift paints a stale snapshot over the whole screen;
 * (2) a depth-only reflect snapshot (valid=1, colour not captured) - the
 *     lift mixes an OLD colour snapshot;
 * (3) a GL state leak (framebuffer / draw buffer / viewport / colour mask /
 *     stencil / scissor / depth mask / blend) left after the last frame;
 * (4) a presentation fault (the screenshot taken by the probe is live while
 *     the screen is not).  Everything here is read at dump time, no
 *     per-frame cost. */
#ifndef GL_COLOR_WRITEMASK
#define GL_COLOR_WRITEMASK 0x0C23
#endif
#ifndef GL_DRAW_BUFFER0
#define GL_DRAW_BUFFER0 0x8825
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_BLEND_EQUATION_RGB
#define GL_BLEND_EQUATION_RGB 0x8009
#endif
#ifndef GL_BLEND_SRC_RGB
#define GL_BLEND_SRC_RGB 0x80C9
#endif
#ifndef GL_BLEND_DST_RGB
#define GL_BLEND_DST_RGB 0x80CA
#endif
static void cc_info_frozen_picture_probe_(void)
{
    GLint fb = -1, db = -1, vp[4] = { 0 }, sc[4] = { 0 };
    GLint cm[4] = { -1, -1, -1, -1 }, sfunc = 0, sref = 0, smask = 0, swmask = 0;
    GLint dmask = -1, beq = 0, bsrc = 0, bdst = 0;
    float ext_max = 0.0f, org_max = 0.0f;
    int bad = 0, huge = 0, refl = 0;

    if (qglGetIntegerv) {
        qglGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
        qglGetIntegerv(GL_DRAW_BUFFER0, &db);
        qglGetIntegerv(GL_VIEWPORT, vp);
        qglGetIntegerv(GL_SCISSOR_BOX, sc);
        qglGetIntegerv(GL_COLOR_WRITEMASK, cm);
        qglGetIntegerv(GL_STENCIL_FUNC, &sfunc);
        qglGetIntegerv(GL_STENCIL_REF, &sref);
        qglGetIntegerv(GL_STENCIL_VALUE_MASK, &smask);
        qglGetIntegerv(GL_STENCIL_WRITEMASK, &swmask);
        qglGetIntegerv(GL_DEPTH_WRITEMASK, &dmask);
        qglGetIntegerv(GL_BLEND_EQUATION_RGB, &beq);
        qglGetIntegerv(GL_BLEND_SRC_RGB, &bsrc);
        qglGetIntegerv(GL_BLEND_DST_RGB, &bdst);
    }
    Com_Printf("avfx_contact_info: gl_state fbo=%d (scene=%u tracked=%u bound=%d) "
               "draw_buffer=0x%x viewport=%d,%d,%d,%d (tracked %d,%d,%d,%d) "
               "scissor=%d box=%d,%d,%d,%d colormask=%d%d%d%d depthmask=%d "
               "depth_test=%d stencil_test=%d func=0x%x ref=%d vmask=0x%x "
               "wmask=0x%x blend=%d eq=0x%x src=0x%x dst=0x%x\n",
               fb, (unsigned)FBO_SCENE, (unsigned)gls.framebuffer,
               glr.framebuffer_bound ? 1 : 0, (unsigned)db,
               vp[0], vp[1], vp[2], vp[3],
               gls.viewport[0], gls.viewport[1], gls.viewport[2], gls.viewport[3],
               qglIsEnabled(GL_SCISSOR_TEST) ? 1 : 0, sc[0], sc[1], sc[2], sc[3],
               cm[0], cm[1], cm[2], cm[3], dmask,
               qglIsEnabled(GL_DEPTH_TEST) ? 1 : 0,
               qglIsEnabled(GL_STENCIL_TEST) ? 1 : 0,
               (unsigned)sfunc, sref, (unsigned)smask, (unsigned)swmask,
               qglIsEnabled(GL_BLEND) ? 1 : 0, (unsigned)beq, (unsigned)bsrc,
               (unsigned)bdst);
    Com_Printf("avfx_contact_info: reflect_snapshot alive=%d valid=%d "
               "color_captured=%d strength=%.3f reflective=%d "
               "bmodels_in_snapshot=%u (total %u) "
               "bmodels_planar_submitted=%u (total %u)\n",
               glr.avfx_scene_reflect_alive ? 1 : 0,
               glr.avfx_reflect_snapshot_valid ? 1 : 0,
               glr.avfx_reflect_snapshot_color_captured ? 1 : 0,
               cr.have_frame ? cr.frame.blood_scene_reflection_strength : 0.0f,
               cr.reflective_count,
               glr.avfx_bmodels_before_capture, glr.avfx_bmodels_before_capture_total,
               glr.avfx_bmodels_reflected, glr.avfx_bmodels_reflected_total);
    R_AvfxLiquidPlanar_PrintInfo();
    if (cr.have_frame) {
        for (int i = 0; i < cr.frame.stain_count; i++) {
            const r_avfx_contact_stain_t *s = &cr.frame.stains[i];
            bool s_bad = false;
            for (int k = 0; k < R_AVFX_FAN_N; k++) {
                const float e = s->fan_extents[k];
                if (!(e == e) || e > 1.0e6f || e < -1.0e6f) { s_bad = true; break; }
                if (e > ext_max) ext_max = e;
            }
            for (int k = 0; k < 3; k++) {
                const float o = s->origin[k];
                if (!(o == o) || o > 1.0e6f || o < -1.0e6f) s_bad = true;
                else if (fabsf(o) > org_max) org_max = fabsf(o);
            }
            if (s_bad) bad++;
            else if (ext_max > 512.0f) huge++;
        }
        refl = cr.reflective_count;
    }
    Com_Printf("avfx_contact_info: sheet_geometry stains=%d bad=%d huge=%d "
               "ext_max=%.1f origin_max=%.0f reflective=%d\n",
               cr.have_frame ? cr.frame.stain_count : 0, bad, huge, ext_max,
               org_max, refl);
}

void R_AvfxContact_Info(void)
{
    cc_info_frozen_picture_probe_();
    /* The program and capability state is a STANDING fact of this backend: it
     * is decided at prewarm and does not depend on whether a frame happened to
     * carry records, so it is reported unconditionally.  The counters below it
     * are per-frame work and are only shown when work actually ran — a number
     * that is really "nothing happened" must read as idle, not as a value. */
    Com_Printf("avfx_contact_info: renderer programs=%d/%d/%d/%d "
               "haze_capable=%d\n",
               cr.particle.prog ? 1 : 0, cr.decal.prog ? 1 : 0,
               cr.wound.prog ? 1 : 0, cr.haze.prog ? 1 : 0,
               R_AvfxContact_HeatHazeSupported() ? 1 : 0);
    /* The atlas row states whether the REAL authored image was found.  A
     * missing atlas still draws, because cc_texnum_of() falls back to the
     * stock particle texture, so reporting a texture number would say
     * "present" for a package that shipped without a single mask.  Before the
     * first draw nothing has been registered at all, and that is a third
     * answer, not a zero. */
    if (!cr.atlas_seq) {
        Com_Printf("avfx_contact_info: renderer atlases not registered yet - "
                   "no contact draw has happened in this session\n");
    } else {
        Com_Printf("avfx_contact_info: renderer atlases blood=%d impact=%d "
                   "vapor=%d (0 = missing file, drawing on the stock "
                   "particle fallback)\n",
                   cr.blood_atlas > 0 ? 1 : 0, cr.impact_atlas > 0 ? 1 : 0,
                   cr.vapor_atlas > 0 ? 1 : 0);
    }
    if (!cr.have_frame) {
        Com_Printf("avfx_contact_info: renderer idle - no program bound, "
                   "no buffer uploaded, no draw issued\n");
        return;
    }
    Com_Printf("avfx_contact_info: renderer last frame particles=%d stains=%d "
               "decals=%d wounds=%d vapor=%d\n",
               cr.frame.particle_count, cr.frame.stain_count,
               cr.frame.decal_count, cr.frame.wound_count,
               cr.frame.vapor_count);
    Com_Printf("avfx_contact_info: renderer frames=%u particles=%u debris=%u "
               "vapor=%u stains=%u decals=%u wounds=%u fragments=%u\n",
               cr.diag.frames, cr.diag.particles_drawn,
               cr.diag.debris_drawn, cr.diag.vapor_drawn,
               cr.diag.stains_drawn, cr.diag.decals_drawn,
               cr.diag.wounds_drawn, cr.diag.wound_fragments);
    Com_Printf("avfx_contact_info: renderer wound_pass uploads=%u draws=%u "
               "verts=%u bytes=%u refused=%u fragments_skipped=%u "
               "owner_duplicates=%u\n",
               cr.diag.wound_uploads, cr.diag.wound_draws, cr.diag.wound_verts,
               cr.diag.wound_upload_bytes, cr.diag.wound_refused,
               cr.diag.wound_fragments_skipped, cr.diag.wound_owner_duplicates);

    Com_Printf("avfx_contact_info: renderer upload=%uB haze=%u "
               "anchors=%u/%u\n",
               cr.diag.upload_bytes, cr.diag.haze_drawn,
               cr.diag.anchor_resolved, cr.diag.anchor_refused);
    /* Always printed: the frame deltas are measured regardless of the
     * profile flag; only the per-pass columns need it. */
    Com_Printf("avfx_contact_info: frame_spikes measured=%u over_%ums=%u "
               "(gpu columns need gl_gpu_timers 1; pass columns need "
               "cl_avfx_contact_profile 1)\n",
               cr.diag.frames_measured, CC_FRAME_SPIKE_US / 1000u,
               cr.diag.fspike_total);
    for (int i = 0; i < cr.diag.fspike_count; i++) {
        Com_Printf("avfx_contact_info: frame_spike[%d] at %ums frame=%uus%s "
                   "contact: surface=%u particles=%u wounds=%u mask=%u "
                   "replay=%u lift=%u | overlays=%u puddle_refl=%u | gpu: "
                   "surface=%u reflect=%u overlays=%u puddle=%u | "
                   "stains=%u decals=%u wounds=%u particles=%u "
                   "reflective=%u entities=%u\n",
                   i, cr.diag.fspikes[i].ms,
                   cr.diag.fspikes[i].frame_us & 0x7FFFFFFFu,
                   (cr.diag.fspikes[i].frame_us & 0x80000000u)
                       ? " (gpu-triggered)" : "",
                   cr.diag.fspikes[i].surface_us,
                   cr.diag.fspikes[i].particle_us,
                   cr.diag.fspikes[i].wound_us, cr.diag.fspikes[i].mask_us,
                   cr.diag.fspikes[i].replay_us, cr.diag.fspikes[i].lift_us,
                   cr.diag.fspikes[i].overlays_us,
                   cr.diag.fspikes[i].puddle_refl_us,
                   cr.diag.fspikes[i].gpu_surface_us,
                   cr.diag.fspikes[i].gpu_reflect_us,
                   cr.diag.fspikes[i].gpu_overlays_us,
                   cr.diag.fspikes[i].gpu_puddle_us,
                   cr.diag.fspikes[i].stains, cr.diag.fspikes[i].decals,
                   cr.diag.fspikes[i].wounds, cr.diag.fspikes[i].particles,
                   cr.diag.fspikes[i].reflective,
                   cr.diag.fspikes[i].entities);
    }
    if (cc_profile_enabled()) {
        Com_Printf("avfx_contact_info: renderer surface_profile passes=%u "
                   "surface=%u/%uus upload=%u/%uus draw=%u/%uus batches=%u\n",
                   cr.diag.surface_passes_profiled,
                   cr.diag.surface_us_last, cr.diag.surface_us_max,
                   cr.diag.fan_upload_us_last, cr.diag.fan_upload_us_max,
                   cr.diag.fan_draw_us_last, cr.diag.fan_draw_us_max,
                   cr.diag.fan_batches_last);
        Com_Printf("avfx_contact_info: renderer geo_cache hits=%u uploads=%u "
                   "misses=%u tombstones=%u probe_max=%u evictions=%u "
                   "fallbacks=%u/%u arena=%d/%d verts runs_last=%u\n",
                   cr.diag.geo_hits, cr.diag.geo_uploads, cc_geo.diag.misses,
                   cc_geo.diag.tombstones_live, cc_geo.diag.probe_len_max,
                   cc_geo.diag.evictions, cr.diag.geo_fallbacks,
                   cc_geo.diag.alloc_fallbacks, cc_geo.arena_used,
                   CC_GEO_ARENA_VERTS, cr.diag.geo_runs_last);
        Com_Printf("avfx_contact_info: renderer geo_retire serial=%llu "
                   "completed=%llu pending=%u oldest_age=%llu forced_waits=%u "
                   "fence_polls=%u fence_ring_full=%u fence_unsupported=%u\n",
                   (unsigned long long)cc_submit_serial,
                   (unsigned long long)cc_completed_serial,
                   cc_geo.diag.pending_retire,
                   (unsigned long long)cc_geo.diag.oldest_retire_age,
                   cc_geo.diag.forced_waits, cc_fence_polls,
                   cc_fence_ring_full, cc_fence_unsupported);
        Com_Printf("avfx_contact_info: renderer work_profile fans=%u "
                   "fan_verts=%u particles=%u/%uus wounds=%u calls %u/%uus "
                   "reflective=%d overlay_calls=%u scan_steps=%u\n",
                   cr.diag.fans_last, cr.diag.fan_verts_last,
                   cr.diag.particle_us_last, cr.diag.particle_us_max,
                   cr.diag.wound_calls_last, cr.diag.wound_us_last,
                   cr.diag.wound_us_max, cr.reflective_count,
                   cr.diag.overlay_calls_last,
                   cr.diag.overlay_scan_steps_last);
        Com_Printf("avfx_contact_info: renderer reflect_profile "
                   "mask_stamps=%u mask_fans=%u mask_verts=%u "
                   "mask=%u/%uus replay_entities=%u replay=%u/%uus "
                   "lift_fans=%u lift=%u/%uus frame_total=%u/%uus\n",
                   cr.diag.mask_stamps_last, cr.diag.mask_fans_last,
                   cr.diag.mask_verts_last, cr.diag.mask_us_last,
                   cr.diag.mask_us_max, cr.diag.replay_entities_last,
                   cr.diag.replay_us_last, cr.diag.replay_us_max,
                   cr.diag.lift_fans_last, cr.diag.lift_us_last,
                   cr.diag.lift_us_max,
                   cr.diag.frame_total_us_last, cr.diag.frame_total_us_max);
        if (cr.diag.spike_count <= 0) {
            Com_Printf("avfx_contact_info: renderer spike_ring empty "
                       "(no contact frame reached %uus)\n",
                       CC_SPIKE_THRESHOLD_US);
        } else {
            for (int i = 0; i < cr.diag.spike_count; i++) {
                Com_Printf("avfx_contact_info: spike[%d] frame=%u total=%uus "
                           "surface=%u particles=%u wounds=%u mask=%u "
                           "replay=%u stains=%u decals=%u reflective=%u "
                           "entities=%u fans=%u mask_fans=%u\n",
                           i, cr.diag.spikes[i].frame,
                           cr.diag.spikes[i].total_us,
                           cr.diag.spikes[i].surface_us,
                           cr.diag.spikes[i].particle_us,
                           cr.diag.spikes[i].wound_us,
                           cr.diag.spikes[i].mask_us,
                           cr.diag.spikes[i].replay_us,
                           cr.diag.spikes[i].stains,
                           cr.diag.spikes[i].decals,
                           cr.diag.spikes[i].reflective,
                           cr.diag.spikes[i].entities,
                           cr.diag.spikes[i].fans,
                           cr.diag.spikes[i].mask_fans);
            }
        }
    }
}
