/*
Copyright (C) 2026 Q2PRO-X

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

/*
 * Q2PRO-X 1.5 — AVFX Black Hole field module (TZ 2026-07-15).
 * Architecture rationale and the binding depth contract live in the header.
 */

#include "gl.h"
#include "../client/avfx.h"
#include "avfx_black_hole.h"
#include <limits.h>   /* INT_MAX for the timing-history counter */

/* main.c owns the production draw-variant warmup gate (0 off / 1 auto /
 * 2 aggressive).  Share it rather than adding a second cvar for the same
 * decision — the accepted sky/water real-draw warmup is gated on this one. */
extern cvar_t *gl_shader_variant_warmup;

/* ------------------------------------------------------------------ */
/* Quality ladder                                                      */
/* ------------------------------------------------------------------ */
/* Compile-time bounded variants (TZ 6.1).  `max_steps` and `octaves` are
 * SAFETY BUDGETS selected by the quality enum, never raw user loop counts: the
 * reference exposes an accretion-noise LOD up to 12 straight to the UI, which is
 * exactly how a slider becomes a multi-second shader.  A slider change must
 * never trigger a shader compile, so each row is its own prewarmed program. */
typedef struct {
    const char *name;
    int   field_size;
    int   max_steps;
    int   octaves;
} avfx_bh_quality_t;

#define AVFX_BH_QUALITY_LEVELS 4

static const avfx_bh_quality_t s_quality[AVFX_BH_QUALITY_LEVELS] = {
    { "Low",      192,  0, 1 },   /* analytic lens/disk, no march */
    { "Balanced", 320, 24, 2 },
    { "High",     512, 40, 3 },   /* default */
    { "Ultra",    768, 64, 5 },
};

/* Impact parameter of the photon capture cross-section in horizon radii
 * (sqrt(27)/2).  The user's "shadow radius" is expressed in SHADOW radii, so the
 * virtual camera distance is derived from this constant and the requested shadow
 * angle — which makes the marched horizon land exactly on the configured
 * angular size instead of approximately near it. */
#define AVFX_BH_SHADOW_B            2.59807621f

/* Angular scale of one size unit, in radians.  Chosen so the default size 8.0
 * gives a ~1.4 deg shadow radius, i.e. a prominent but not screen-filling
 * object, and so the engine tail (size 3000) still clips gracefully rather than
 * degenerating (TZ 15.3-17). */
#define AVFX_BH_SIZE_TO_RAD         0.0030f
#define AVFX_BH_THETA_MAX           1.55f    /* 88.8 deg. The patch is azimuthal
                                              * EQUIDISTANT, so this is a real
                                              * usable angle, not the point where
                                              * tan() explodes. It bounds the field
                                              * of view only; the object's size is
                                              * theta_s, which is clamped
                                              * separately. */
#define AVFX_BH_PATCH_MARGIN        1.35f    /* How much wider than the disk's
                                              * geometric edge the patch must be to
                                              * hold the LENSED image. Measured off
                                              * the field's own emission (see r95 in
                                              * the diagnostic), not guessed: the
                                              * image runs ~35% past that edge. */
#define AVFX_BH_TAN_GUARD           1.5533f  /* 89 deg: tan() past this is useless
                                              * and changes sign at 90. Patch
                                              * CORNERS reach theta_p*sqrt(2), so
                                              * the per-texel tangent radius must
                                              * be bounded even though theta_p is
                                              * not. */

/* Frames of GPU timing history kept for the median/p95/max report. */
#define AVFX_BH_STAT_MAX            512

/* Capability verdict.  UNPROBED must be 0: the module lives in a zeroed static
 * that Shutdown memsets, and both of those moments mean "a context may have
 * changed, ask again at the next load boundary". */
enum {
    AVFX_BH_CAPS_UNPROBED = 0,
    AVFX_BH_CAPS_OK,
    AVFX_BH_CAPS_REFUSED,
};

/* History weight for `temporal_stability`.  Modest on purpose: enough to damp
 * per-frame procedural noise on an animating disk, low enough that a fast disk
 * does not visibly smear. */
#define AVFX_BH_TEMPORAL_WEIGHT     0.50f

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static struct {
    bool     init_failed;
    GLuint   prog[AVFX_BH_QUALITY_LEVELS];
    bool     prog_failed[AVFX_BH_QUALITY_LEVELS];

    /* uniform locations, per quality variant */
    struct {
        GLint dir, bu, bv, theta_p, theta_s;
        GLint lens, shadow, photon, disk_geo, disk_mat, disk_anim;
        GLint stream_shape, stream_anim, jet_shape, jet_anim;
        GLint inner_col, outer_col, stream_col, photon_col, jet_col;
        GLint noise, post, disk_frame, aa, texel;
        GLint hist_emis, hist_resolv, temporal;
    } loc[AVFX_BH_QUALITY_LEVELS];

    GLuint   field_fbo;

    /* Explicit texture ROLES.
     *
     * The previous design kept two arrays and swapped names between them, which
     * left three questions unanswerable at any instant: which object is being
     * written, which is being sampled, and which one do consumers get.  A live
     * quality / render_scale change made all three wrong at once — the draw
     * sampled its own attachments, and consumers were handed the set that was NOT
     * just rendered (Codex review, 2026-07-17).  So name the roles.
     *
     *   meta_tex        COLOR0.  Never ping-ponged: the lens/transmittance/shadow
     *                   metadata carries no temporal history.
     *   pair_tex[s][0]  COLOR1, emission, for slot s.
     *   pair_tex[s][1]  COLOR2, resolved, for slot s.
     *   neutral_tex     complete storage that is NEVER attached to the FBO.  It is
     *                   what the history samplers get when there is no usable
     *                   history, so a sampler can never alias an attachment.
     *   published_slot  the ONLY set consumers may bind.  -1 means nothing valid
     *                   exists at the current size yet.
     *
     * Each build writes slot `1 - published_slot` and samples history from
     * `published_slot`, so written and sampled objects are disjoint BY
     * CONSTRUCTION — not by a latch a resize can switch off. */
    GLuint   meta_tex;
    GLuint   pair_tex[2][2];
    GLuint   neutral_tex;
    int      published_slot;      /* -1 = nothing published at field_size */
    int         caps_state;       /* AVFX_BH_CAPS_*; 0 = unprobed, which is what a
                                   * zeroed static and Shutdown's memset both mean —
                                   * "ask again at the next load boundary". */
    const char *caps_reason;      /* why the probe refused, for the diagnostic */
    int      warm_force_q1;       /* prewarm only: 0 = follow the cvar, else
                                   * quality+1.  Stored +1 SO THAT ZERO IS SAFE:
                                   * s_bh is a zeroed static and Shutdown memsets
                                   * it, so a -1 sentinel would silently become
                                   * "force Low" on every path that skips the
                                   * prewarm.  Lets the warmup draw every quality's
                                   * production signature without touching the PO's
                                   * cvar. */
    int      field_size;

    /* Temporal stability history.
     *
     * Ordinary temporal AA needs motion vectors and reprojection because the
     * image moves with the camera.  This field does not: its frame is built from
     * the black-hole direction and a tangent basis derived from that direction
     * alone, so between two frames whose PATCH GEOMETRY is unchanged the uv space
     * is identical.  "Reprojection" therefore degenerates to a same-uv blend —
     * no motion vectors, no disocclusion handling.
     *
     * The history is only valid while the patch frame is unchanged; a moved or
     * resized black hole invalidates it, so it can never ghost.  Allocated only
     * when the user actually enables the control. */
    bool     hist_seeded;         /* one post-reset production set was written */
    bool     hist_valid;          /* the published slot holds history worth blending */
    uint32_t hist_patch_key;      /* patch frame the history belongs to */


    GLuint   vao, vbo;

    /* frame/caching state */
    int      frame;               /* glr.drawframe of the last EnsureField */
    unsigned built_gen;           /* descriptor generation the field was built for */
    unsigned built_sky_gen;       /* world/sky identity the field was built for */
    bool     have_field;

    avfx_black_hole_desc_t desc;
    avfx_bh_patch_t        patch;
    float    theta_s;             /* shadow angular radius, rad */
    float    theta_p;             /* patch half-angle, rad */

    /* GPU timing history.  TZ 6.2 states the budget as a p95 over at least 300
     * settled frames, so a "last ready frame" number cannot answer it: one lucky
     * frame proves nothing and one unlucky frame condemns nothing.  The ring is
     * fed once per drawframe from the nonblocking query results, so it never
     * waits on the GPU and never reads a same-frame query. */
    struct {
        unsigned s[AVFX_BH_STAT_MAX];
        int      n;      /* total pushed (may exceed the ring) */
        int      head;
    } stat[3];           /* 0 stage, 1 field, 2 composite */

    /* diagnostics */
    int      warm_drawn;          /* real production draws completed at prewarm; the
                                   * prewarm FAILS below AVFX_BH_QUALITY_LEVELS */
    int      warm_failed_q;       /* first quality that did not draw-warm; -1 = none.
                                   * WHICH one, not just how many: "3 of 4" tells the
                                   * next reader nothing they can act on. */
    float    probe_transmit[4];  /* field readback: centre, mid, rim, corner */
    float    probe_shadow[4];
    /* Emission structure, measured from the built field (see the probe below). */
    float    probe_emis_aspect;  /* horizontal extent / vertical extent */
    float    probe_emis_above;   /* mean emission in the band ABOVE the shadow */
    float    probe_emis_through; /* mean emission in the band THROUGH the shadow */
    float    probe_emis_r95;     /* patch radius holding 95% of the emitted energy */
    float    probe_emis_edge;    /* mean emission in the patch's cut-off rim */
    /* WHAT the probes measured.  Recorded at readback time, so the diagnostic
     * names a GL object rather than an array index whose meaning changes. */
    GLuint   probe_obj;          /* the emission texture name that was read */
    GLint    probe_obj_w;        /* its queried level-0 width */
    int      probe_slot;         /* the slot that object belonged to */
    int      probe_fsize;        /* the effective field size of that build */
    avfx_bh_path_t path;
    const char    *fallback_reason;
    int      builds_this_frame;
    int      consumers_this_frame;
    unsigned last_stage_ns, last_field_ns;
    /* CPU wall time, which the GPU scope timers cannot see: a readback stall is
     * the CPU waiting on the GPU, so it lands here and nowhere else. */
    unsigned last_cpu_us;        /* whole EnsureField */
    unsigned last_probe_us;      /* just the readback probes */
} s_bh;

/* ------------------------------------------------------------------ */
/* Shader source                                                       */
/* ------------------------------------------------------------------ */

static const char avfx_bh_field_vs[] =
    "in vec2 a_pos;\n"
    "out vec2 v_p;\n"
    "void main(){ v_p = a_pos; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

/* The field fragment body.  Compiled once per quality level with AVFX_BH_STEPS /
 * AVFX_BH_OCTAVES injected as compile-time constants, so every loop bound is a
 * literal the driver can unroll and no runtime value can extend it. */
static const char avfx_bh_field_fs_body[] =
    "precision highp float;\n"
    "in vec2 v_p;\n"
    "layout(location = 0) out vec4 o_field;\n"
    "layout(location = 1) out vec4 o_emis;\n"
    "layout(location = 2) out vec4 o_resolv;\n"
    "uniform vec3 u_bh_dir; uniform vec3 u_bh_bu; uniform vec3 u_bh_bv;\n"
    "uniform float u_bh_theta_p; uniform float u_bh_theta_s;\n"
    "uniform vec4 u_bh_lens;        /* x=strength y=radius z=falloff w=shadow_radius */\n"
    "uniform vec4 u_bh_shadow;      /* x=softness yzw=tint */\n"
    "uniform vec4 u_bh_photon;      /* x=on y=radius z=width w=brightness */\n"
    "uniform vec4 u_bh_disk_geo;    /* x=on y=inner z=outer w=thickness */\n"
    "uniform vec4 u_bh_disk_mat;    /* x=opacity y=brightness z=density w=radial_falloff */\n"
    "uniform vec4 u_bh_disk_anim;   /* x=rot_speed y=speed_var z=turbulence w=doppler */\n"
    "uniform vec4 u_bh_stream_shape;/* x=on y=density z=width w=length */\n"
    "uniform vec4 u_bh_stream_anim; /* x=speed y=speed_var z=contrast */\n"
    "uniform vec4 u_bh_jet_shape;   /* x=on y=length z=width w=density */\n"
    "uniform vec4 u_bh_jet_anim;    /* x=speed y=turbulence z=pulse w=brightness */\n"
    "uniform vec4 u_bh_inner_col; uniform vec4 u_bh_outer_col; uniform vec4 u_bh_stream_col;\n"
    "uniform vec4 u_bh_photon_col; uniform vec4 u_bh_jet_col;\n"
    "uniform vec4 u_bh_noise;       /* x=scale y=detail z=seed w=time */\n"
    "uniform vec4 u_bh_post;        /* x=brightness y=emissive_peak */\n"
    "uniform mat3 u_bh_disk_frame;\n"
    "uniform float u_bh_aa;         /* 0 off, 1 analytic, 2 = 2x, 3 = 4x */\n"
    /* Temporal stability.  0 = off, and then the result is byte-identical to the
     * untemporal path.  The blend is a plain same-uv mix because the field lives
     * in direction space: with the patch frame unchanged, frame N and frame N-1
     * describe the SAME directions, so there is nothing to reproject.  The C side
     * feeds 0 on the first build after any patch change, so it cannot ghost. */
    "uniform sampler2D u_bh_hist_emis;\n"
    "uniform sampler2D u_bh_hist_resolv;\n"
    "uniform float u_bh_temporal;   /* history weight, 0 = disabled */\n"
    "uniform float u_bh_texel;      /* 1.0 / effective field size (render_scale in) */\n"
    "\n"
    /* Native WGL and ANGLE are allowed to propagate invalid floating-point
     * results differently.  Temporal history makes a single invalid texel
     * persistent, so guard it before it enters the ping-pong pair.  These helpers
     * are identity operations for every finite production value. */
    "vec3 bh_safe_normalize_(vec3 v, vec3 fallback){\n"
    "    float l2 = dot(v, v);\n"
    "    if (isnan(l2) || isinf(l2) || l2 <= 1.0e-20) return fallback;\n"
    "    return v * inversesqrt(l2);\n"
    "}\n"
    "vec4 bh_finite_or_(vec4 v, vec4 fallback){\n"
    "    if (isnan(v.x) || isinf(v.x)) v.x = fallback.x;\n"
    "    if (isnan(v.y) || isinf(v.y)) v.y = fallback.y;\n"
    "    if (isnan(v.z) || isinf(v.z)) v.z = fallback.z;\n"
    "    if (isnan(v.w) || isinf(v.w)) v.w = fallback.w;\n"
    "    return v;\n"
    "}\n"
    "\n"
    /* --- deterministic value noise; seeded, never per-frame reseeded --- */
    "float bh_hash(vec3 p){\n"
    "    p = fract(p * 0.3183099 + vec3(0.1, 0.2, 0.3) + u_bh_noise.z * 0.0173);\n"
    "    p *= 17.0;\n"
    "    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));\n"
    "}\n"
    "float bh_vnoise(vec3 x){\n"
    "    vec3 i = floor(x), f = fract(x);\n"
    "    f = f * f * (3.0 - 2.0 * f);\n"
    "    return mix(mix(mix(bh_hash(i + vec3(0,0,0)), bh_hash(i + vec3(1,0,0)), f.x),\n"
    "                   mix(bh_hash(i + vec3(0,1,0)), bh_hash(i + vec3(1,1,0)), f.x), f.y),\n"
    "               mix(mix(bh_hash(i + vec3(0,0,1)), bh_hash(i + vec3(1,0,1)), f.x),\n"
    "                   mix(bh_hash(i + vec3(0,1,1)), bh_hash(i + vec3(1,1,1)), f.x), f.y), f.z);\n"
    "}\n"
    /* Octave count is the compile-time budget: `detail` is an AMPLITUDE. */
    "float bh_fbm(vec3 x){\n"
    "    float s = 0.0, a = 0.5, n = 0.0;\n"
    "    for (int o = 0; o < AVFX_BH_OCTAVES; o++) {\n"
    "        s += a * bh_vnoise(x); n += a; x *= 2.02; a *= mix(0.5, 0.62, clamp(u_bh_noise.y, 0.0, 2.0) * 0.5);\n"
    "    }\n"
    "    return (n > 0.0) ? s / n : 0.0;\n"
    "}\n"
    "\n"
    /* --- deep background: DELIBERATELY EMPTY ---------------------------
     * This used to sample a staging texture holding the real sky re-rendered
     * through a virtual camera.  That cannot be made correct: the sky
     * composites volumetric clouds from a SCREEN-SPACE buffer indexed by
     * gl_FragCoord, so re-rendering it into an off-screen viewport samples the
     * cloud buffer at unrelated screen positions — the patch carried different
     * clouds from the sky around it and read as a rectangle (PO Bugs/92 #1).
     * God rays and bloom are screen-space for the same reason.  No virtual
     * camera can reproduce a screen-space pass.
     *
     * TZ 3.3 anticipates exactly this: metadata (lens offset, transmittance,
     * shadow, emission) is sufficient for a consumer that already owns a
     * seam-safe background sampler.  The main sky owns one, so it now bends,
     * attenuates and adds IN PLACE and never replaces its background — there is
     * nothing left to mismatch. */
    "vec3 bh_deep_background(vec3 d){ return vec3(0.0); }\n"
    /* --- accretion disk / streams sample at a local-space point --------- */
    /* Returns linear HDR emission for a point in BH-local space (horizon radius
     * = 1).  `dsk` is the point expressed in the disk frame. */
    "vec4 bh_disk_sample(vec3 p, float dt){\n"
    "    if (u_bh_disk_geo.x < 0.5) return vec4(0.0);\n"
    "    vec3 dsk = u_bh_disk_frame * p;\n"
    "    float r = length(dsk.xy);\n"
    "    float inner = u_bh_disk_geo.y * AVFX_BH_SHADOW_B_GLSL;\n"
    "    float outer = u_bh_disk_geo.z * AVFX_BH_SHADOW_B_GLSL;\n"
    "    if (r < inner || r > outer) return vec4(0.0);\n"
    "    float thick = max(u_bh_disk_geo.w, 0.001) * AVFX_BH_SHADOW_B_GLSL;\n"
    "    float vfade = 1.0 - smoothstep(0.0, thick, abs(dsk.z));\n"
    "    if (vfade <= 0.001) return vec4(0.0);\n"
    "\n"
    "    float rn = clamp((r - inner) / max(outer - inner, 0.001), 0.0, 1.0);\n"
    "    float radial = pow(1.0 - rn, max(u_bh_disk_mat.w, 0.05));\n"
    /* Keplerian-style shear: inner material orbits faster.  `speed_variation`
     * spreads it; the spread is a stable function of radius, never random. */
    "    float ang = atan(dsk.y, dsk.x);\n"
    "    float kep = pow(max(r, 0.05), -1.5);\n"
    "    float shear = mix(1.0, kep * 3.0, clamp(u_bh_disk_anim.y, 0.0, 1.0));\n"
    "    float phase = ang + u_bh_noise.w * u_bh_disk_anim.x * shear;\n"
    "    vec3 np = vec3(cos(phase) * r, sin(phase) * r, dsk.z * 2.0) * max(u_bh_noise.x, 0.05);\n"
    "    float turb = bh_fbm(np * 1.7 + vec3(0.0, 0.0, u_bh_noise.w * 0.15));\n"
    "    float dens = mix(1.0, turb, clamp(u_bh_disk_anim.z * 0.5, 0.0, 1.0));\n"
    "\n"
    /* Concentric orbital bands — the reference's "разные кольца".  A smooth radial
     * falloff alone reads as one featureless smear; real accretion disks are banded
     * because material clumps at different orbital radii.  The turbulence term
     * warps the bands so they are organic arcs, not perfect circles, and they are
     * a function of RADIUS only, so they hold still while the material shears
     * through them. */
    "    float bands = 0.60 + 0.40 * sin(rn * 34.0 + turb * 2.2);\n"
    "    dens *= mix(1.0, bands, clamp(u_bh_disk_anim.z, 0.0, 1.0));\n"
    "\n"
    /* Flow strands: a procedural GPU density structure inside the patch, not one
     * engine particle per point (TZ 5.4). */
    "    if (u_bh_stream_shape.x > 0.5) {\n"
    "        float sw = max(u_bh_stream_shape.z, 0.01);\n"
    "        float sl = max(u_bh_stream_shape.w, 0.05);\n"
    /* Tangential wisps: dominated by the orbital ANGLE with only a slow radial
     * drift.  The old r-term was strong enough to turn the strands into concentric
     * rings — which is what the PO photographed beside the shadow.
     *
     * The strand COUNT must be a whole number, and that is not cosmetic rounding —
     * it is what makes the pattern close on itself.  `ang` is atan(y,x), which
     * jumps from +pi to -pi along one radius; sin(ang * K) survives that jump only
     * when K is an integer, because only then is the 2*pi*K step a whole number of
     * turns.  With `stream_width` 0.12 the old K was 8.33, so the strands
     * reconnected a third of a turn out of phase and drew a visible SEAM straight
     * out from the centre (PO, 2026-07-17).  A ring cannot have 8.33 strands. */
    "        float scount = max(floor(1.0 / sw + 0.5), 1.0);\n"
    "        float sphase = ang * scount\n"
    "                     + r * (1.0 / sl) * 0.30\n"
    "                     - u_bh_noise.w * u_bh_stream_anim.x\n"
    "                       * mix(1.0, kep * 3.0, clamp(u_bh_stream_anim.y, 0.0, 1.0));\n"
    "        float strand = 0.5 + 0.5 * sin(sphase);\n"
    "        strand = pow(strand, 1.0 + u_bh_stream_anim.z * 2.0);\n"
    "        dens = mix(dens, dens * strand, clamp(u_bh_stream_shape.y * 0.5, 0.0, 1.0));\n"
    "    }\n"
    "    dens *= u_bh_disk_mat.z * radial * vfade * u_bh_disk_mat.x;\n"
    "    if (dens <= 0.0005) return vec4(0.0);\n"
    "\n"
    "    vec3 col = mix(u_bh_inner_col.rgb, u_bh_outer_col.rgb, rn);\n"
    "    if (u_bh_stream_shape.x > 0.5)\n"
    "        col = mix(col, u_bh_stream_col.rgb, 0.25 * clamp(u_bh_stream_shape.y * 0.5, 0.0, 1.0));\n"
    /* Relativistic-style beaming: the side of the disk moving toward the virtual
     * camera brightens.  Artistic control, not a physical Doppler solver. */
    "    if (u_bh_disk_anim.w > 0.001) {\n"
    "        vec3 orb = u_bh_disk_frame * vec3(0.0, 0.0, 1.0);\n"
    "        vec3 vdir = bh_safe_normalize_(cross(orb, p) + vec3(1.0e-6), u_bh_bu);\n"
    "        float beam = dot(vdir, bh_safe_normalize_(u_bh_dir, vec3(0.0, 0.0, 1.0))) * sign(u_bh_disk_anim.x);\n"
    "        col *= 1.0 + u_bh_disk_anim.w * beam;\n"
    "        col = max(col, vec3(0.0));\n"
    "    }\n"
    /* `opacity` is a real absorption coefficient now, not a brightness knob:
     * alpha over this segment, colour premultiplied by it.  The compositor
     * below then converges instead of growing without bound. */
    /* `dens` already carries u_bh_disk_mat.x (opacity) — do not fold it in twice.
     * At dt ~0.34 this gives ~0.3 alpha per step, so a ray crossing the thin disk
     * head-on stays translucent while one running along the plane saturates, which
     * is what produces a bright core with structure instead of a uniform slab. */
    "    float aseg = clamp(dens * dt, 0.0, 1.0);\n"
    "    return vec4(col * u_bh_disk_mat.y * aseg, aseg);\n"
    "}\n"
    "\n"
    "vec4 bh_jet_sample(vec3 p, float dt){\n"
    "    if (u_bh_jet_shape.x < 0.5) return vec4(0.0);\n"
    "    vec3 dsk = u_bh_disk_frame * p;\n"
    "    float len = u_bh_jet_shape.y * AVFX_BH_SHADOW_B_GLSL;\n"
    "    float az = abs(dsk.z);\n"
    "    if (az > len) return vec4(0.0);\n"
    "    float t = az / max(len, 0.001);\n"
    "    float w = max(u_bh_jet_shape.z, 0.02) * AVFX_BH_SHADOW_B_GLSL * (0.35 + t * 1.4);\n"
    "    float rr = length(dsk.xy);\n"
    "    if (rr > w) return vec4(0.0);\n"
    "    float core = 1.0 - smoothstep(0.0, w, rr);\n"
    "    float fade = 1.0 - t;\n"
    "    float turb = mix(1.0, bh_fbm(vec3(dsk.xy * 3.0, dsk.z * 0.7 - u_bh_noise.w * u_bh_jet_anim.x)),\n"
    "                     clamp(u_bh_jet_anim.y * 0.5, 0.0, 1.0));\n"
    "    float pulse = 1.0 - u_bh_jet_anim.z * 0.5 * (0.5 + 0.5 * sin(u_bh_noise.w * 2.2 - az * 1.5));\n"
    "    float dens = core * fade * turb * pulse * u_bh_jet_shape.w;\n"
    "    if (dens <= 0.0005) return vec4(0.0);\n"
    "    float ajet = clamp(dens * dt * 1.2, 0.0, 1.0);\n"
    "    return vec4(u_bh_jet_col.rgb * u_bh_jet_anim.w * ajet, ajet);\n"
    "}\n"
    "\n"
    /* --- one patch sample --------------------------------------------- */
    /* `p` is the patch tangent coordinate in [-1,1]^2.  Returns the field
     * quantities for that direction.  Called once per texel (AA off/analytic) or
     * a bounded 2/4 times with sub-texel offsets — the AA modes reconstruct
     * EDGES, they do not multiply the integration budget per output sample and
     * cannot change the disk's radius, thickness or average brightness. */
    "void bh_eval(vec2 p, out vec2 lens_off, out float transmit, out float shadow,\n"
    "             out vec3 emis, out float ecov, out vec3 resolved)\n"
    "{\n"
    /* Azimuthal equidistant: |p| = 1 is theta_p radians off the axis, linearly.
     * `ptan` reconstructs the tangent radius the gnomonic patch used to hand the
     * formulas below, so their meaning is unchanged — only the mapping from texel
     * to angle is. `g` is the old (p * tan_p). */
    "    float pr   = length(p);\n"
    "    vec2  phat = (pr > 1.0e-8) ? p / pr : vec2(0.0);\n"
    "    float pth  = pr * u_bh_theta_p;\n"
    "    float ptan = tan(min(pth, AVFX_BH_TAN_GUARD_GLSL));\n"
    "    vec2  g    = phat * ptan;\n"
    "    vec3 D = bh_safe_normalize_(cos(pth) * u_bh_dir\n"
    "                              + sin(pth) * (phat.x * u_bh_bu + phat.y * u_bh_bv),\n"
    "                              u_bh_dir);\n"
    "    lens_off = vec2(0.0); transmit = 1.0; shadow = 0.0; emis = vec3(0.0); ecov = 0.0;\n"
    "\n"
    /* Virtual local frame: horizon radius = 1, camera on -Z at the distance that
     * makes the capture cross-section subtend exactly the configured shadow
     * angle.  The marched horizon therefore lands ON the configured angular
     * size instead of near it. */
    "    float d_cam = AVFX_BH_SHADOW_B_GLSL / max(tan(u_bh_theta_s), 1.0e-5);\n"
    "    vec3 cam = vec3(0.0, 0.0, -d_cam);\n"
    "    vec3 rd  = vec3(sin(pth) * phat, cos(pth));\n"
    "    float b_shadow = u_bh_lens.w * AVFX_BH_SHADOW_B_GLSL;\n"
    "\n"
    "    vec3 bent = D;\n"
    "    bool captured = false;\n"
    "#if AVFX_BH_STEPS > 0\n"
    "    {\n"
    "        vec3 pos = cam, vel = rd;\n"
    "        float trans_acc = 1.0;\n"
    "        vec3 hvec = cross(pos, vel);\n"
    "        float h2 = dot(hvec, hvec) * u_bh_lens.x;\n"
    /* The virtual camera sits d_cam = b_shadow/tan(theta_s) horizon radii away —
     * ~108 at the default size — but everything worth integrating lives inside a
     * few tens of radii.  Marching that gap wastes the entire step budget: it
     * forced dt up to ~5.4 while the accretion disk is ~0.57 thick, so a single
     * sample inside the disk contributed ~10x its real path length (a blown-out
     * white blob) and the ray stepped straight past the r<1.09 horizon without
     * ever registering a capture (no shadow at all).  That is PO Bugs/92 #2:
     * "a deformed sun, not a black hole".
     *
     * Gravity is negligible out there (acc ~ 1/r^5), so skip the approach
     * ANALYTICALLY along the straight ray and spend every step where curvature and
     * emission actually are. */
    "        float r_start = max(max(u_bh_disk_geo.z, u_bh_lens.y) * AVFX_BH_SHADOW_B_GLSL,\n"
    "                            u_bh_jet_shape.x > 0.5 ? u_bh_jet_shape.y * AVFX_BH_SHADOW_B_GLSL : 0.0)\n"
    "                      + 1.0;\n"
    "        {\n"
    "            float t_ca = -dot(pos, vel);              /* closest-approach parameter */\n"
    "            float b2   = dot(hvec, hvec);             /* squared impact parameter */\n"
    "            float disc = r_start * r_start - b2;\n"
    "            float t0   = (disc > 0.0) ? max(t_ca - sqrt(disc), 0.0) : max(t_ca, 0.0);\n"
    "            pos += vel * t0;\n"
    "        }\n"
    "        for (int i = 0; i < AVFX_BH_STEPS; i++) {\n"
    "            float r2 = dot(pos, pos);\n"
    "            float r = sqrt(r2);\n"
    "            if (r < b_shadow * 0.42) { captured = true; break; }\n"
    /* Step fine enough to RESOLVE the disk — but ONLY where the disk is.
     *
     * Bounding dt by the thickness EVERYWHERE pinned it to ~0.34 at defaults, so
     * 40 steps bought ~13.7 units of travel from a start radius of 14: the ray
     * reached the hole and ran out of budget there.  It never wrapped around, so
     * the lensed FAR SIDE of the disk — the arc rising over the shadow that gives
     * the reference its silhouette — was never marched at all.
     *
     * Coarse out in the empty field, fine near the disk plane: same 40 steps now
     * cover ~28 units, enough for the full wrap-around. */
    "            float thick = max(u_bh_disk_geo.w, 0.01) * AVFX_BH_SHADOW_B_GLSL;\n"
    "            float dt = clamp(r * 0.10, 0.02, 0.9);\n"
    "            if (u_bh_disk_geo.x > 0.5) {\n"
    "                vec3 dp = u_bh_disk_frame * pos;\n"
    "                if (abs(dp.z) < thick * 3.0 &&\n"
    "                    length(dp.xy) < u_bh_disk_geo.z * AVFX_BH_SHADOW_B_GLSL * 1.15)\n"
    "                    dt = min(dt, thick * 0.55);\n"
    "            }\n"
    "            vec3 acc = -1.5 * h2 * pos / (r2 * r2 * r);\n"
    "            vel += acc * dt;\n"
    "            pos += vel * dt;\n"
    "            if (u_bh_disk_geo.x > 0.5 || u_bh_jet_shape.x > 0.5) {\n"
    "                vec4 e = bh_disk_sample(pos, dt) + bh_jet_sample(pos, dt);\n"
    "                if (e.a > 0.0) {\n"
    "                    float av = clamp(e.a, 0.0, 1.0);\n"
    "                    emis += e.rgb * trans_acc;\n"
    "                    ecov = min(ecov + av * trans_acc, 1.0);\n"
    "                    trans_acc *= (1.0 - av);\n"
    "                    if (trans_acc < 0.01) break;\n"
    "                }\n"
    "            }\n"
    "            if (r > r_start * 1.6 && dot(pos, vel) > 0.0) break;\n"
    "        }\n"
    "        if (!captured) {\n"
    "            vec3 v = bh_safe_normalize_(vel, rd);\n"
    "            bent = bh_safe_normalize_(v.x * u_bh_bu + v.y * u_bh_bv + v.z * u_bh_dir, D);\n"
    "        }\n"
    "    }\n"
    "#else\n"
    /* Low: the classic analytic point-lens image equation beta = theta -
     * theta_E^2/theta.  Continuous, closed-form, no fold discontinuity and no
     * march at all. */
    "    {\n"
    "        float th = ptan;\n"
    "        float th_e = tan(u_bh_theta_s) * u_bh_lens.x;\n"
    "        if (th > 1.0e-6) {\n"
    "            float beta = th - (th_e * th_e) / th;\n"
    /* beta is already a tangent radius, so it IS the gnomonic offset from the
     * axis; no round trip through the patch parameterisation. */
    "            bent = bh_safe_normalize_(u_bh_dir\n"
    "                                    + beta * (phat.x * u_bh_bu + phat.y * u_bh_bv), D);\n"
    "        }\n"
    "        float rr = ptan / max(tan(u_bh_theta_s) * u_bh_lens.w, 1.0e-6);\n"
    "        captured = (rr < 1.0);\n"
    "        emis += bh_disk_sample(vec3(g * d_cam, 0.0), 1.0).rgb;\n"
    "        if (emis.r + emis.g + emis.b > 0.0) ecov = 1.0;\n"
    "    }\n"
    "#endif\n"
    "\n"
    /* Radial falloff of the lens influence + user strength.  Outside
     * `lens_radius` shadow radii the bend converges to zero, so the patch edge
     * cannot show a warp discontinuity. */
    "    {\n"
    "        float rr = ptan / max(tan(u_bh_theta_s), 1.0e-6);\n"
    "        float fall = pow(clamp(1.0 - rr / max(u_bh_lens.y, 1.0), 0.0, 1.0), max(u_bh_lens.z, 0.05));\n"
    "        bent = bh_safe_normalize_(mix(D, bent, fall), D);\n"
    /* Project the bent ray back into patch space with the SAME equidistant map
     * the consumers use, so lens_off stays a patch-space delta they can add to
     * their own p and invert exactly. */
    "        float bw  = dot(bent, u_bh_dir);\n"
    "        vec2  bs  = vec2(dot(bent, u_bh_bu), dot(bent, u_bh_bv));\n"
    "        float bsl = length(bs);\n"
    "        vec2  bp  = ((bsl > 1.0e-8) ? bs / bsl : vec2(0.0))\n"
    "                  * (atan(bsl, bw) / max(u_bh_theta_p, 1.0e-6));\n"
    "        lens_off = bp - p;\n"
    "\n"
    /* Analytic limb coverage: softness is AA, it must not change the shadow's
     * physical size (TZ 5.1). */
    "        float soft = max(u_bh_shadow.x, 0.0005);\n"
    "        float sr = rr / max(u_bh_lens.w, 0.05);\n"
    "        shadow = 1.0 - smoothstep(1.0 - soft, 1.0 + soft, sr);\n"
    "        if (captured) shadow = max(shadow, 1.0);\n"
    "        transmit = 1.0 - shadow;\n"
    "\n"
    /* Photon ring: emissive, independent controls, participates in HDR/bloom. */
    "        if (u_bh_photon.x > 0.5 && u_bh_photon.w > 0.0) {\n"
    "            float pr = u_bh_photon.y;\n"
    "            float pw = max(u_bh_photon.z, 0.002);\n"
    "            float ring = exp(-pow((sr - pr) / pw, 2.0));\n"
    "            if (ring > 0.0015) {\n"
    "                emis += u_bh_photon_col.rgb * u_bh_photon.w * ring;\n"
    "                ecov = min(ecov + ring, 1.0);\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "\n"
    "    emis *= max(u_bh_post.x, 0.0);\n"
    "    ecov = clamp(ecov, 0.0, 1.0);\n"
    /* The event horizon emits nothing: no bloom, no god-rays energy, no light.
     * It only removes the deep background behind it and shows its tint. */
    "    vec3 bg = u_bh_shadow.yzw * shadow;\n"
    "    resolved = bg + emis;\n"
    "}\n"
    "\n"
    "void main(){\n"
    /* Analytic patch coverage.  It converges to 0 at the patch rim, which is
     * what makes the boundary dissolve into the unchanged background instead of
     * showing a rectangle (TZ 3.3 / 15.1-2). */
    "    vec2 a = abs(v_p);\n"
    "    float cover = (1.0 - smoothstep(0.86, 1.0, max(a.x, a.y)));\n"
    "    if (cover <= 0.0005) {\n"
    "        o_field = vec4(0.0, 0.0, 1.0, 0.0);\n"
    "        o_emis = vec4(0.0);\n"
    "        o_resolv = vec4(0.0);\n"
    "        return;\n"
    "    }\n"
    "\n"
    "    vec2 lo; float tr, sh, ec; vec3 em, rs;\n"
    "    bh_eval(v_p, lo, tr, sh, em, ec, rs);\n"
    "\n"
    /* AA 2x/4x: bounded EDGE reconstruction.  It re-evaluates only the cheap\n"
     * analytic coverage terms at sub-texel offsets and blends the shadow limb;\n"
     * it never re-runs the march per sample (a Grass-AA regression: AA there\n"
     * grew the geometry and multiplied the cost). */
    "    if (u_bh_aa > 1.5) {\n"
    "        float texel = u_bh_texel;   /* EFFECTIVE 1/fsize, render_scale included */\n"
    "        float acc = sh; float n = 1.0;\n"
    "        int taps = (u_bh_aa > 2.5) ? 4 : 2;\n"
    "        for (int i = 0; i < 4; i++) {\n"
    "            if (i >= taps) break;\n"
    "            vec2 off = vec2((i == 0 || i == 3) ? texel : -texel,\n"
    "                            (i < 2) ? texel : -texel) * 0.5;\n"
    "            vec2 q = v_p + off;\n"
    "            float rr = tan(min(length(q) * u_bh_theta_p, AVFX_BH_TAN_GUARD_GLSL))\n"
    "                     / max(tan(u_bh_theta_s), 1.0e-6);\n"
    "            float sr = rr / max(u_bh_lens.w, 0.05);\n"
    "            float soft = max(u_bh_shadow.x, 0.0005);\n"
    "            acc += 1.0 - smoothstep(1.0 - soft, 1.0 + soft, sr);\n"
    "            n += 1.0;\n"
    "        }\n"
    "        float sh_aa = acc / n;\n"
    "        rs += (sh_aa - sh) * (u_bh_shadow.yzw - rs) * 0.5;\n"
    "        sh = sh_aa; tr = 1.0 - sh;\n"
    "    }\n"
    "\n"
    "    o_field  = bh_finite_or_(vec4(lo, tr, sh), vec4(0.0, 0.0, 1.0, 0.0));\n"
    "    vec4 out_emis   = bh_finite_or_(vec4(em, ec * cover), vec4(0.0));\n"
    "    vec4 out_resolv = bh_finite_or_(vec4(rs, cover), vec4(0.0));\n"
    /* Damp per-frame procedural noise on an animating disk.  Only the EMISSIVE
     * and RESOLVED outputs blend: the field metadata is analytic and stable, so
     * blending it would only add lag.  `u_bh_temporal` is 0 whenever the patch
     * frame changed, so a moved black hole starts clean instead of smearing. */
    "    if (u_bh_temporal > 0.0) {\n"
    "        vec2 huv = v_p * 0.5 + 0.5;\n"
    "        vec4 hist_emis   = bh_finite_or_(texture(u_bh_hist_emis, huv), out_emis);\n"
    "        vec4 hist_resolv = bh_finite_or_(texture(u_bh_hist_resolv, huv), out_resolv);\n"
    "        out_emis   = bh_finite_or_(mix(out_emis, hist_emis, u_bh_temporal), out_emis);\n"
    "        out_resolv = bh_finite_or_(mix(out_resolv, hist_resolv, u_bh_temporal), out_resolv);\n"
    "    }\n"
    /* Preserve the PO-accepted finite HDR output mapping byte-for-byte.  This is
     * a storage-range/artistic clamp, NOT a NaN sanitizer: GLSL min/max does not
     * provide a portable NaN guarantee.  Invalid-operation prevention belongs at
     * each source operation; this final mapping only keeps ordinary finite output
     * in the accepted non-negative RGBA16F range. */
    "    o_emis   = min(max(out_emis,   vec4(0.0)), vec4(65504.0));\n"
    "    o_resolv = min(max(out_resolv, vec4(0.0)), vec4(65504.0));\n"
    "}\n";

/* ------------------------------------------------------------------ */
/* GPU timing statistics                                               */
/* ------------------------------------------------------------------ */

static void avfx_bh_stat_push_(int slot, unsigned ns)
{
    if (slot < 0 || slot >= 3)
        return;
    s_bh.stat[slot].s[s_bh.stat[slot].head] = ns;
    s_bh.stat[slot].head = (s_bh.stat[slot].head + 1) % AVFX_BH_STAT_MAX;
    if (s_bh.stat[slot].n < INT_MAX)
        s_bh.stat[slot].n++;
}

static int avfx_bh_stat_cmp_(const void *a, const void *b)
{
    const unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return (x > y) - (x < y);
}

/* Returns the number of samples and fills median / p95 / max in microseconds. */
static int avfx_bh_stat_get_(int slot, float *med, float *p95, float *mx)
{
    *med = *p95 = *mx = 0.0f;
    if (slot < 0 || slot >= 3)
        return 0;
    const int n = s_bh.stat[slot].n < AVFX_BH_STAT_MAX
                ? s_bh.stat[slot].n : AVFX_BH_STAT_MAX;
    if (n <= 0)
        return 0;
    static unsigned tmp[AVFX_BH_STAT_MAX];
    memcpy(tmp, s_bh.stat[slot].s, sizeof(unsigned) * (size_t)n);
    qsort(tmp, (size_t)n, sizeof(unsigned), avfx_bh_stat_cmp_);
    *med = tmp[n / 2] / 1000.0f;
    *p95 = tmp[(int)((n - 1) * 0.95f)] / 1000.0f;
    *mx  = tmp[n - 1] / 1000.0f;
    return n;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static GLuint avfx_bh_compile_(GLenum stage, const char *const *parts, int nparts,
                               const char *label)
{
    GLuint sh = qglCreateShader(stage);
    if (!sh)
        return 0;
    qglShaderSource(sh, nparts, parts, NULL);
    qglCompileShader(sh);
    GLint ok = 0;
    qglGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 };
        qglGetShaderInfoLog(sh, sizeof(log), NULL, log);
        Com_EPrintf("AVFX black hole %s %s compile failed: %s\n",
                    label, stage == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(sh);
        return 0;
    }
    return sh;
}

/* Every normal renderer path assumes gl_static.array_object is current and
 * trusts gls.currentbuffer[].  A private VAO must therefore be followed by a
 * PHYSICAL rebind, not merely a cache invalidation: on native WGL the element
 * buffer binding is VAO state, so an invalidated cache still leaves the next
 * indexed draw reading this module's EBO-less VAO.  That exact mistake produced
 * the accepted mirror work's WGL-only crashes and missing textures. */
static void avfx_bh_restore_engine_vertex_bindings_(void)
{
    qglBindVertexArray(gl_static.array_object ? gl_static.array_object : 0);
    qglBindBuffer(GL_ARRAY_BUFFER, gls.currentbuffer[GLB_VBO]);
}

static void avfx_bh_bind_tex_(glTmu_t tmu, GLuint tex)
{
    /* This module alternates history and newly-published textures on dedicated
     * high TMUs inside a raw private pass.  Do not trust the cached active unit:
     * several neighbouring raw/prewarm passes use qglActiveTexture directly, so
     * after a live EGL->WGL restart the cache can name one unit while native GL
     * has another active.  A target-based bind would then update gls.texnums[tmu]
     * but physically bind a different unit; the sky would keep sampling the old
     * history object and recycle its bright disk into a solid yellow patch.
     *
     * Desktop WGL has DSA, which names the destination unit explicitly.  The ES
     * fallback also names it explicitly and repairs the cache before binding. */
    if (qglBindTextureUnit) {
        qglBindTextureUnit(tmu, tex);
    } else {
        qglActiveTexture(GL_TEXTURE0 + tmu);
        gls.server_tmu = tmu;
        qglBindTexture(GL_TEXTURE_2D, tex);
    }
    gls.texnums[tmu] = tex;
}

/* Target-based texture operations (TexImage/GetTexLevelParameter) act on the
 * physically ACTIVE unit even when DSA binding is available.  Keep this
 * deliberately separate from the exact-unit draw binding above. */
static void avfx_bh_bind_tex_target_(glTmu_t tmu, GLuint tex)
{
    qglActiveTexture(GL_TEXTURE0 + tmu);
    gls.server_tmu = tmu;
    qglBindTexture(GL_TEXTURE_2D, tex);
    gls.texnums[tmu] = tex;
}

static bool avfx_bh_alloc_tex_(GLuint *tex, int size, glTmu_t tmu)
{
    if (!*tex)
        qglGenTextures(1, tex);
    if (!*tex)
        return false;
    avfx_bh_bind_tex_target_(tmu, *tex);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, size, size, 0, GL_RGBA, GL_FLOAT, NULL);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return true;
}

/* Capability PROBE — load-time only, never per frame.
 *
 * This is the only place that asks GL anything about its limits.  It is called
 * from the world-load and prewarm boundaries, so it is not reachable from
 * R_AvfxBlackHole_EnsureField: `memory/feedback_no_gpu_sync_in_perframe_passes_angle.md`
 * forbids a synchronous state read on a per-frame AVFX path outright, and I do not
 * get to grade my own violation by whether I think the query is cheap.
 *
 * It used to live inside the per-frame check, where every active drawframe issued
 * it — cached field or not.  My own guard was green while it ran, because a check
 * that reads one function body cannot see a helper (Codex review, 2026-07-17).
 *
 * `caps_state` 0 = not probed; a zeroed static and Shutdown's memset therefore both
 * mean "probe again", which is exactly right — those are the moments a context can
 * have changed underneath us. */
static void avfx_bh_caps_probe_(void)
{
    s_bh.caps_reason = NULL;
    if (!qglCreateProgram || !qglGenVertexArrays || !qglGenFramebuffers) {
        s_bh.caps_reason = "no_gl_entrypoints";
        s_bh.caps_state = AVFX_BH_CAPS_REFUSED;
        return;
    }
    if (!qglDrawBuffers) {
        s_bh.caps_reason = "no_mrt";
        s_bh.caps_state = AVFX_BH_CAPS_REFUSED;
        return;
    }
    GLint max_draw = 0;
    qglGetIntegerv(GL_MAX_DRAW_BUFFERS, &max_draw);
    if (max_draw < 3) {
        s_bh.caps_reason = "mrt_lt_3";
        s_bh.caps_state = AVFX_BH_CAPS_REFUSED;
        return;
    }
    s_bh.caps_state = AVFX_BH_CAPS_OK;
}

/* Real capability check (TZ 10.2): a lower effective quality is only ever
 * selected after a measured failure, never as a silent "this backend looks
 * slow" guess, and the reason is always reportable.  Reads the probe's verdict —
 * it must never touch GL, because this runs every drawframe. */
static bool avfx_bh_caps_ok_(const char **reason)
{
    if (s_bh.caps_state == AVFX_BH_CAPS_UNPROBED) {
        /* No load-time boundary has run yet.  Refuse THIS frame rather than probe
         * here: the world load always precedes the first frame, so this is a
         * transient, and probing from the hot path is the defect being fixed. */
        *reason = "caps_unprobed";
        return false;
    }
    if (s_bh.caps_state != AVFX_BH_CAPS_OK) {
        *reason = s_bh.caps_reason ? s_bh.caps_reason : "caps_refused";
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Program build (one per quality level)                               */
/* ------------------------------------------------------------------ */

static bool avfx_bh_build_prog_(int q)
{
    if (s_bh.prog[q])
        return true;
    if (s_bh.prog_failed[q])
        return false;

    char defines[256];
    Q_snprintf(defines, sizeof(defines),
               "#define AVFX_BH_STEPS %d\n"
               "#define AVFX_BH_OCTAVES %d\n"
               "#define AVFX_BH_SHADOW_B_GLSL %f\n"
               /* tan() is useless past this and flips sign at 90 deg.  The patch is
                * equidistant so theta_p itself may approach 90, but its CORNERS reach
                * theta_p*sqrt(2) — every per-texel tangent radius must be bounded. */
               "#define AVFX_BH_TAN_GUARD_GLSL 1.5533\n",
               s_quality[q].max_steps, s_quality[q].octaves,
               AVFX_BH_SHADOW_B);

    const char *ver = gl_config.ver_es ? "#version 300 es\n" : "#version 330 core\n";
    const char *vs_parts[3] = { ver, "", avfx_bh_field_vs };
    const char *fs_parts[3] = { ver, defines, avfx_bh_field_fs_body };

    char id[64];
    Q_snprintf(id, sizeof(id), "avfx_black_hole_field_q%d", q);

    /* Family B named binary cache: the field program is expensive to compile and
     * must never appear as a draw-time stall (Hard Rule #17). */
    char vs_full[sizeof(avfx_bh_field_vs) + 64];
    Q_snprintf(vs_full, sizeof(vs_full), "%s%s", ver, avfx_bh_field_vs);
    static char fs_full[sizeof(avfx_bh_field_fs_body) + 512];
    Q_snprintf(fs_full, sizeof(fs_full), "%s%s%s", ver, defines, avfx_bh_field_fs_body);

    GLuint p = GL_ShaderBinaryTryLoadNamed(id, vs_full, fs_full);
    if (!p) {
        GLuint v = avfx_bh_compile_(GL_VERTEX_SHADER, vs_parts, 3, id);
        if (!v) { s_bh.prog_failed[q] = true; return false; }
        GLuint f = avfx_bh_compile_(GL_FRAGMENT_SHADER, fs_parts, 3, id);
        if (!f) { qglDeleteShader(v); s_bh.prog_failed[q] = true; return false; }
        p = qglCreateProgram();
        if (!p) { qglDeleteShader(v); qglDeleteShader(f); s_bh.prog_failed[q] = true; return false; }
        qglAttachShader(p, v);
        qglAttachShader(p, f);
        qglBindAttribLocation(p, 0, "a_pos");
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint linked = 0;
        qglGetProgramiv(p, GL_LINK_STATUS, &linked);
        qglDeleteShader(v);
        qglDeleteShader(f);
        if (!linked) {
            char log[1024] = { 0 };
            qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX black hole field (%s) link failed: %s\n", id, log);
            qglDeleteProgram(p);
            s_bh.prog_failed[q] = true;
            return false;
        }
        GL_ShaderBinarySaveNamed(id, p, vs_full, fs_full);
    }
    s_bh.prog[q] = p;

#define BHLOC(f, n) s_bh.loc[q].f = qglGetUniformLocation(p, n)
    BHLOC(dir, "u_bh_dir");          BHLOC(bu, "u_bh_bu");            BHLOC(bv, "u_bh_bv");
    BHLOC(theta_p, "u_bh_theta_p");
    BHLOC(theta_s, "u_bh_theta_s");
    BHLOC(lens, "u_bh_lens");        BHLOC(shadow, "u_bh_shadow");
    BHLOC(photon, "u_bh_photon");    BHLOC(disk_geo, "u_bh_disk_geo");
    BHLOC(disk_mat, "u_bh_disk_mat");BHLOC(disk_anim, "u_bh_disk_anim");
    BHLOC(stream_shape, "u_bh_stream_shape"); BHLOC(stream_anim, "u_bh_stream_anim");
    BHLOC(jet_shape, "u_bh_jet_shape");       BHLOC(jet_anim, "u_bh_jet_anim");
    BHLOC(inner_col, "u_bh_inner_col");       BHLOC(outer_col, "u_bh_outer_col");
    BHLOC(stream_col, "u_bh_stream_col");     BHLOC(photon_col, "u_bh_photon_col");
    BHLOC(jet_col, "u_bh_jet_col");           BHLOC(noise, "u_bh_noise");
    BHLOC(post, "u_bh_post");                 BHLOC(disk_frame, "u_bh_disk_frame");
    BHLOC(aa, "u_bh_aa");
    BHLOC(hist_emis, "u_bh_hist_emis");
    BHLOC(hist_resolv, "u_bh_hist_resolv");
    BHLOC(temporal, "u_bh_temporal");
    BHLOC(texel, "u_bh_texel");
#undef BHLOC

    qglUseProgram(p);
    if (s_bh.loc[q].hist_emis >= 0)
        qglUniform1i(s_bh.loc[q].hist_emis, TMU_AVFX_BH_EMISSION);
    if (s_bh.loc[q].hist_resolv >= 0)
        qglUniform1i(s_bh.loc[q].hist_resolv, TMU_AVFX_BH_RESOLVED);
    qglUseProgram(0);
    /* qglUseProgram bypassed GL_StateBits: invalidate only the program/state
     * cache.  The vertex-array caches stay honest because the private VAO is
     * physically restored by the caller. */
    GL_InvalidateStateBits();
    return true;
}

/* ------------------------------------------------------------------ */
/* Public: prewarm                                                     */
/* ------------------------------------------------------------------ */

bool R_AvfxBlackHole_Prewarm(void)
{
    /* No AVFX work when the master is off — including no prewarm (Hard Rule #18). */
    if (!CL_AVFX_BlackHoleWanted())
        return true;
    avfx_bh_caps_probe_();   /* load-time boundary: the only place GL is queried */
    const char *reason = NULL;
    if (!avfx_bh_caps_ok_(&reason))
        return true;
    bool ok = true;
    /* Every FIXED quality variant must link now, not on the first draw that
     * happens to select it: a quality change must never compile (TZ 10.1). */
    for (int q = 0; q < AVFX_BH_QUALITY_LEVELS; q++)
        ok = avfx_bh_build_prog_(q) && ok;
    avfx_bh_restore_engine_vertex_bindings_();

    /* LINKING IS NOT ENOUGH — do one real field build now, behind the loading UI.
     *
     * Hard Rule #20 / the accepted snow-material (S-MAT-A) lesson:
     * `lazy_after_prewarm_count=0` proves the GLSL LINK was prewarmed; it does NOT
     * prove the backend has compiled the pixel executable for every framebuffer
     * OUTPUT-LAYOUT signature.  ANGLE/D3D11 compiles one per signature, lazily, on
     * the first real draw that selects it.
     *
     * The field draw puts an MRT3 program into this module's private FBO — a layout
     * it had never been drawn into — so the specialization landed on the first
     * PRESENTED frame: measured 9.10 s for frame 1 with the black hole on versus
     * 0.18 s with it off (PO Bugs/92 #5, the 5-10 s black screen after the shader
     * bar completes).
     *
     * Building here moves that cost inside the prewarm window, where the heartbeat
     * thread keeps the UI animated, and the signature warmed is the production one.
     * EVERY quality is drawn, not just the selected one: linking four and drawing
     * one leaves three to specialize on the PO's first live switch. */
    if (ok && (!gl_shader_variant_warmup || gl_shader_variant_warmup->integer > 0)) {
        /* Draw EVERY quality, not just the selected one.
         *
         * Linking all four (above) and then warm-drawing only the current one
         * leaves three programs that have never executed their production
         * output-layout signature — so the PO's first live switch to any of them
         * pays the backend specialization as a stall, which is exactly the class of
         * defect Hard Rule #20 exists for. The loop forces each quality through a
         * real build; the override is private, so the PO's cvar is
         * never touched and never written back to their cfg. */
        s_bh.warm_drawn = 0;
        s_bh.warm_failed_q = -1;
        for (int wq = 0; wq < AVFX_BH_QUALITY_LEVELS; wq++) {
            s_bh.warm_force_q1 = wq + 1;
            s_bh.frame = -1;   /* EnsureField is idempotent per drawframe */
            R_AvfxBlackHole_EnsureField();
            if (s_bh.path == AVFX_BH_PATH_FIELD) {
                s_bh.warm_drawn++;
            } else if (s_bh.warm_failed_q < 0) {
                /* WHICH quality failed, not just how many: "3 of 4" tells the next
                 * reader nothing they can act on. */
                s_bh.warm_failed_q = wq;
                Com_WPrintf("AVFX black hole: quality %d (%s) did not draw-warm (%s).\n",
                            wq, s_quality[wq].name,
                            s_bh.fallback_reason ? s_bh.fallback_reason : "unknown");
            }
        }
        s_bh.warm_force_q1 = 0;

        /* Four real draws or this prewarm FAILED.  Linking all four and drawing one
         * is what the old code did, and it is exactly the gap Hard Rule #20 exists
         * for: the backend specialises per output-layout signature on the first real
         * draw, so an un-drawn variant pays that as a stall the moment the PO
         * switches to it.  Reporting success with fewer is reporting a warmup that
         * did not happen. */
        if (s_bh.warm_drawn != AVFX_BH_QUALITY_LEVELS) {
            Com_WPrintf("AVFX black hole: prewarm drew %d of %d qualities; "
                        "a live quality change may stall.\n",
                        s_bh.warm_drawn, AVFX_BH_QUALITY_LEVELS);
            ok = false;
        }

        /* Leave NOTHING production-shaped behind: the sizes just cycled through four
         * different fsizes, so whatever is published belongs to the last warm
         * quality, not to the PO's. Retire it and let the first real frame build
         * from scratch with a real camera. */
        s_bh.published_slot = -1;
        s_bh.hist_seeded    = false;
        s_bh.hist_valid     = false;
        s_bh.have_field     = false;
        s_bh.built_gen      = 0;
        s_bh.frame          = -1;
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void R_AvfxBlackHole_WorldChanged(void)
{
    /* Hold nothing from the previous map: force a rebuild rather than letting one
     * frame of the old background survive a map change. */
    s_bh.built_sky_gen = 0;
    s_bh.built_gen = 0;
    s_bh.have_field = false;
    s_bh.published_slot = -1;
    s_bh.hist_seeded = false;
    s_bh.hist_valid = false;

    /* GL_LoadWorld also calls this while the post-map gate is closed.  Resetting
     * ownership is legal there, but even capability initialization belongs to
     * the explicit activation transaction. */
    if (CL_AVFX_MapRuntimeEnabled())
        avfx_bh_caps_probe_();
}

void R_AvfxBlackHole_Shutdown(void)
{
    /* Free while the context is still valid; after context loss just drop the
     * handles (deleting them would be a use-after-context-loss). */
    if (qglDeleteProgram) {
        for (int q = 0; q < AVFX_BH_QUALITY_LEVELS; q++)
            if (s_bh.prog[q])
                qglDeleteProgram(s_bh.prog[q]);
    }
    if (qglDeleteFramebuffers) {
        if (s_bh.field_fbo) qglDeleteFramebuffers(1, &s_bh.field_fbo);
    }
    if (qglDeleteTextures) {
        if (s_bh.meta_tex)    qglDeleteTextures(1, &s_bh.meta_tex);
        if (s_bh.neutral_tex) qglDeleteTextures(1, &s_bh.neutral_tex);
        for (int sl = 0; sl < 2; sl++)
            for (int i = 0; i < 2; i++)
                if (s_bh.pair_tex[sl][i]) qglDeleteTextures(1, &s_bh.pair_tex[sl][i]);
    }
    if (qglDeleteVertexArrays && s_bh.vao) qglDeleteVertexArrays(1, &s_bh.vao);
    if (qglDeleteBuffers && s_bh.vbo) qglDeleteBuffers(1, &s_bh.vbo);
    memset(&s_bh, 0, sizeof(s_bh));   /* caps_state 0 == "unprobed", by design */
}


/* ------------------------------------------------------------------ */
/* Resources                                                           */
/* ------------------------------------------------------------------ */

static bool avfx_bh_ensure_resources_(int field_size)
{
    /* COMPLETE LOCAL SCOPE.
     *
     * Everything below can mutate renderer state the CALLER owns: the bound
     * framebuffer, the draw-buffer routing and the viewport.  This helper used to
     * leak all three, and EnsureField calls it BEFORE it snapshots that state — so
     * on a live quality/render_scale change the values EnsureField "restored" were
     * this module's own private FBO at the field's size, and the next GL_DrawWorld
     * could rasterise the world into it (Codex review, 2026-07-17).
     *
     * Snapshot before the first possible mutation, restore on every exit, including
     * the allocation failures.  The engine's tracked setters are the authority for
     * what the caller had; never guess at FBO_SCENE. */
    const GLuint entry_fbo = gls.framebuffer;
    GLint entry_vp[4];
    memcpy(entry_vp, gls.viewport, sizeof(entry_vp));

#define BH_RESOURCES_RETURN(v) \
    do { \
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, entry_fbo); \
        GL_ViewportTracked(entry_vp[0], entry_vp[1], entry_vp[2], entry_vp[3]); \
        return (v); \
    } while (0)

    /* The field owns one fullscreen-triangle VAO/VBO.  This allocation used to
     * live at the top of this helper and was accidentally dropped when the FBO /
     * viewport restore scope above was introduced.  The draw below still bound
     * s_bh.vao/s_bh.vbo, so both names stayed zero after the static memset: the
     * CPU diagnostic counted an attempted draw as `builds=1`, while core GL had
     * no private geometry state to execute it with.
     *
     * Keep the accepted triangle bytes and attribute layout unchanged.  The
     * split name checks also make a partial allocation retryable instead of
     * treating a non-zero VAO with a failed VBO allocation as complete. */
    if (!s_bh.vao || !s_bh.vbo) {
        static const GLfloat quad[8] = { -1, -1,  3, -1, -1,  3,  0, 0 };
        if (!s_bh.vao)
            qglGenVertexArrays(1, &s_bh.vao);
        if (!s_bh.vbo)
            qglGenBuffers(1, &s_bh.vbo);
        if (!s_bh.vao || !s_bh.vbo) {
            avfx_bh_restore_engine_vertex_bindings_();
            BH_RESOURCES_RETURN(false);
        }
        qglBindVertexArray(s_bh.vao);
        qglBindBuffer(GL_ARRAY_BUFFER, s_bh.vbo);
        qglBufferData(GL_ARRAY_BUFFER, 6 * sizeof(GLfloat), quad, GL_STATIC_DRAW);
        qglEnableVertexAttribArray(0);
        qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE,
                               2 * sizeof(GLfloat), (void *)0);
        avfx_bh_restore_engine_vertex_bindings_();
    }

    /* One size change re-specifies EVERY object, unconditionally, and retires
     * whatever was published.  There is no "size only what we think is stale"
     * shortcut here: the previous attempt sized one array off a scalar it had
     * just updated for another, and shipped a texture that stayed at its boot-time
     * size forever.
     *
     * `neutral_tex` is allocated with the rest even when temporal stability is off,
     * because it is not history — it is what makes the sampler binding in the draw
     * safe to do unconditionally. */
    if (s_bh.field_size != field_size
        || !s_bh.meta_tex || !s_bh.neutral_tex
        || !s_bh.pair_tex[0][0] || !s_bh.pair_tex[0][1]
        || !s_bh.pair_tex[1][0] || !s_bh.pair_tex[1][1]) {
        if (!avfx_bh_alloc_tex_(&s_bh.meta_tex, field_size, TMU_AVFX_BH_SCRATCH))
            BH_RESOURCES_RETURN(false);
        if (!avfx_bh_alloc_tex_(&s_bh.neutral_tex, field_size, TMU_AVFX_BH_SCRATCH))
            BH_RESOURCES_RETURN(false);
        for (int sl = 0; sl < 2; sl++)
            for (int i = 0; i < 2; i++)
                if (!avfx_bh_alloc_tex_(&s_bh.pair_tex[sl][i], field_size,
                                        TMU_AVFX_BH_SCRATCH))
                    BH_RESOURCES_RETURN(false);
        /* Every temporal surface must be DEFINED, not merely allocated.  The
         * neutral sampler is read on the first draw; defining both ping-pong sets
         * as well makes a context/backend transition fail black instead of feeding
         * arbitrary driver storage into history if publication is ever delayed or
         * interrupted.  Allocation-time clears are outside the per-frame steady
         * path and do not alter a single finite production pixel. */
        if (!s_bh.field_fbo)
            qglGenFramebuffers(1, &s_bh.field_fbo);
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bh.field_fbo);
        for (int i = 1; i < 3; i++)
            qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i,
                                    GL_TEXTURE_2D, 0, 0);
        static const GLenum one_buf[1] = { GL_COLOR_ATTACHMENT0 };
        qglDrawBuffers(1, one_buf);
        GL_ViewportTracked(0, 0, field_size, field_size);
        /* glClearBufferfv takes its value as an argument, so the GLOBAL clear colour
         * is never touched — nothing to restore, and no glGet* to read it back
         * with, which the per-frame no-sync rule would forbid anyway. */
        {
            static const GLfloat zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            const GLuint clear_tex[] = {
                s_bh.meta_tex, s_bh.neutral_tex,
                s_bh.pair_tex[0][0], s_bh.pair_tex[0][1],
                s_bh.pair_tex[1][0], s_bh.pair_tex[1][1],
            };
            for (int i = 0; i < q_countof(clear_tex); i++) {
                qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                        GL_TEXTURE_2D, clear_tex[i], 0);
                qglClearBufferfv(GL_COLOR, 0, zero);
            }
        }
        /* Detach again immediately: neutral_tex must never be an attachment at
         * draw time — that is the whole point of it. */
        qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, 0, 0);

        s_bh.field_size      = field_size;
        s_bh.published_slot  = -1;   /* nothing valid exists at this size yet */
        s_bh.hist_seeded     = false;
        s_bh.hist_valid      = false;

        /* The draw-buffer routing was changed above; the engine caches it, so tell
         * it the cache is stale rather than leaving the next pass on one buffer. */
        gls.drawbuffers_dirty = true;
    }

    BH_RESOURCES_RETURN(true);
#undef BH_RESOURCES_RETURN
}

/* ------------------------------------------------------------------ */
/* Field generation                                                    */
/* ------------------------------------------------------------------ */

/* Publish the field's projection frame into the shared UBO.
 *
 * The lanes are written HERE rather than in shader_setup_3d because the field is
 * consumer branches on: a zero presence lane is the ONLY thing between a consumer
 * and a set that does not exist yet.  A
 * single publisher, called at EVERY exit of EnsureField, is what guarantees that
 * "not present" is a real off-state for every consumer branch instead of a stale
 * frame's frame leaking into the next one. */
static void avfx_bh_publish_ubo_(bool active)
{
    if (active) {
        VectorCopy(s_bh.patch.dir, gls.u_block.avfx_bh_dir);
        gls.u_block.avfx_bh_dir[3] = s_bh.patch.theta_p;
        VectorCopy(s_bh.patch.bu, gls.u_block.avfx_bh_bu);
        gls.u_block.avfx_bh_bu[3] = s_bh.patch.cos_guard;
        VectorCopy(s_bh.patch.bv, gls.u_block.avfx_bh_bv);
        gls.u_block.avfx_bh_bv[3] = 1.0f;
        Vector4Copy(s_bh.patch.post, gls.u_block.avfx_bh_post);
        /* Screen anchor for the OPTIONAL black-hole god rays.  Only the rays need
         * a screen position — everything else in this feature is direction-space,
         * which is why this lane is separate and why `w` (the strength) is 0
         * whenever the user has not enabled the source. */
        {
            float sx = 0.5f, sy = 0.5f, fwd = 0.0f;
            const bool in_front = R_ProjectWorldDirToScreen(s_bh.patch.dir, &sx, &sy, &fwd);
            gls.u_block.avfx_bh_screen[0] = sx;
            gls.u_block.avfx_bh_screen[1] = sy;
            gls.u_block.avfx_bh_screen[2] = (in_front && fwd > 0.0f) ? 1.0f : 0.0f;
            gls.u_block.avfx_bh_screen[3] = s_bh.patch.post[3];   /* 0 = rays off */
        }
    } else {
        Vector4Clear(gls.u_block.avfx_bh_dir);
        Vector4Clear(gls.u_block.avfx_bh_bu);
        Vector4Clear(gls.u_block.avfx_bh_bv);   /* .w = 0 => every consumer branch collapses */
        Vector4Clear(gls.u_block.avfx_bh_post);
        Vector4Clear(gls.u_block.avfx_bh_screen);
    }
    gls.u_block_dirty = true;
    if (active) {
        /* The first consumer is the sky, which is a RAW qglDrawArrays and never
         * calls GL_LoadUniforms itself.  It normally inherits the upload from the
         * world's indexed draw earlier in GL_DrawWorld — but a frame with no
         * visible solid faces has no indexed draw to inherit from, and the lanes
         * would then be a frame stale.  One buffer upload, only while the black
         * hole is actually present, removes that ordering dependency; the
         * not-present path deliberately does no GL work at all. */
        GL_LoadUniforms();
    }
}

/* Stable tangent basis from the direction ALONE.  Nothing about the camera may
 * enter here: this is the property that makes "turning cannot move the black
 * hole relative to the sky" and "the field is identical for the main view and
 * for every reflection" true by construction (TZ 4.2). */
static uint32_t avfx_bh_hash_f_(uint32_t h, float v)
{
    union { float f; uint32_t u; } c;
    c.f = v;
    h ^= c.u + 0x9E3779B9u + (h << 6) + (h >> 2);
    return h;
}

static void avfx_bh_basis_(const vec3_t dir, vec3_t bu, vec3_t bv)
{
    vec3_t ref;
    if (fabsf(dir[2]) < 0.92f)
        VectorSet(ref, 0.0f, 0.0f, 1.0f);
    else
        VectorSet(ref, 1.0f, 0.0f, 0.0f);
    CrossProduct(ref, dir, bu);
    VectorNormalize(bu);
    CrossProduct(dir, bu, bv);
    VectorNormalize(bv);
}

void R_AvfxBlackHole_EnsureField(void)
{
    const uint64_t ef_t0 = Sys_Microseconds();
    /* Idempotent per drawframe.  A mirror capture, the wet composite and the
     * main sky all call through the same entry point; only the first call in a
     * frame can do work, and none of them may generate a field from inside a
     * per-receiver or per-plane loop (TZ 4.6 / 12.2-7). */
    if (s_bh.frame == glr.drawframe)
        return;
    s_bh.frame = glr.drawframe;
    s_bh.builds_this_frame = 0;
    s_bh.consumers_this_frame = 0;

    /* Harvest the PREVIOUS frame's query results (the ring is several frames
     * deep, so this never blocks) before this frame overwrites them.  A cached
     * frame contributes its real ~0 cost: excluding it would make the p95
     * describe only rebuild frames and overstate the steady state. */
    if (s_bh.have_field) {
        avfx_bh_stat_push_(0, GL_GpuTimerLastNs(GPUT_BLACKHOLE_STAGE));
        avfx_bh_stat_push_(1, GL_GpuTimerLastNs(GPUT_BLACKHOLE_FIELD));
        avfx_bh_stat_push_(2, GL_GpuTimerLastNs(GPUT_BLACKHOLE_COMPOSITE));
    }

    if (!CL_AVFX_GetBlackHole(&s_bh.desc)) {
        /* Master off / not present: no pass, no allocation, no bind, no compile.
         * Exactly the baseline of a client without the feature. */
        s_bh.path = AVFX_BH_PATH_DISABLED;
        s_bh.have_field = false;
        s_bh.published_slot = -1;
        s_bh.hist_seeded = false;
        s_bh.hist_valid = false;
        avfx_bh_publish_ubo_(false);
        return;
    }

    const char *reason = NULL;
    if (s_bh.init_failed || !avfx_bh_caps_ok_(&reason)) {
        s_bh.path = AVFX_BH_PATH_UNSUPPORTED;
        s_bh.fallback_reason = reason ? reason : "init_failed";
        s_bh.have_field = false;
        avfx_bh_publish_ubo_(false);
        return;
    }

    /* Angular geometry.  `render_scale` scales the field TEXTURE only; it must
     * never touch these, or an advanced performance override would silently
     * resize the object (TZ 6.1). */
    s_bh.theta_s = Q_clipf(s_bh.desc.angular_size * AVFX_BH_SIZE_TO_RAD
                           * s_bh.desc.shadow_radius, 1.0e-4f, AVFX_BH_THETA_MAX);
    {
        float units = s_bh.desc.lens_radius;
        if (s_bh.desc.disk_geometry[0] > 0.5f && s_bh.desc.disk_geometry[2] > units)
            units = s_bh.desc.disk_geometry[2];
        if (s_bh.desc.jet_shape[0] > 0.5f && s_bh.desc.jet_shape[1] > units)
            units = s_bh.desc.jet_shape[1];
        /* The margin is MEASURED, not guessed.  Reading the emission back and
         * asking for the patch radius holding 95% of its energy (`r95` in the
         * diagnostic) shows the image running ~35% past the disk's geometric edge:
         * gravitational lensing magnifies the far side, and the photon ring and
         * glow sit outside it.  The old 1.15 "AA guard border" was sized for the
         * fade, not for the object, so light was cut off at the rim (`edge` > 0)
         * from size ~30 up. */
        /* The object projects through a pinhole at d_cam = B/tan(theta_s), so a
         * feature `units` horizon-radii out subtends atan(units * tan theta_s) —
         * NOT the small-angle theta_s * units. The two agree below ~15 deg; above
         * it the linear form runs away (193 deg at the PO's size=100), pins
         * theta_p to the ceiling, and the object then grows straight through its
         * own patch and is cropped at a fixed cone while its internals keep
         * scaling. That is exactly what the PO photographed. */
        s_bh.theta_p = Q_clipf(atanf(units * tanf(s_bh.theta_s)) * AVFX_BH_PATCH_MARGIN,
                               1.0e-4f, AVFX_BH_THETA_MAX);
    }

    /* Fixed-variant fallback ladder: Ultra -> High -> Balanced -> Low.  The
     * object is NEVER silently disabled and never substituted by a flat opaque
     * circle (TZ 10.2). */
    int q = Q_clip(s_bh.warm_force_q1 > 0 ? s_bh.warm_force_q1 - 1
                                         : s_bh.desc.quality_requested,
                   0, AVFX_BH_QUALITY_LEVELS - 1);
    while (q >= 0 && !avfx_bh_build_prog_(q)) {
        s_bh.fallback_reason = "program_link_failed";
        q--;
    }
    if (q < 0) {
        s_bh.path = AVFX_BH_PATH_ERROR;
        s_bh.init_failed = true;
        s_bh.have_field = false;
        avfx_bh_publish_ubo_(false);
        avfx_bh_restore_engine_vertex_bindings_();
        return;
    }
    s_bh.desc.quality_effective = q;

    int fsize = s_quality[q].field_size;
    switch (s_bh.desc.render_scale) {
    case 1: fsize = (int)(fsize * 0.50f); break;
    case 2: fsize = (int)(fsize * 0.75f); break;
    default: break;   /* 0 Auto and 3 (1.00x) keep the quality's base size */
    }
    if (fsize < 64)
        fsize = 64;

    /* Publish the patch before any early-out so a cached field still hands
     * consumers a valid projection. */
    VectorCopy(s_bh.desc.direction, s_bh.patch.dir);
    avfx_bh_basis_(s_bh.desc.direction, s_bh.patch.bu, s_bh.patch.bv);
    s_bh.patch.theta_p = s_bh.theta_p;
    s_bh.patch.theta_s = s_bh.theta_s;   /* additive read-only core-angle authority
                                          * for Package 2 (Moon dust); no consumer
                                          * re-derives horizon math from cvars */
    s_bh.patch.cos_guard   = cosf(min(s_bh.theta_p * 1.5f, AVFX_BH_THETA_MAX));
    /* Consumer-facing post lanes.  `desc.post[0]` is the artistic brightness and
     * is deliberately NOT forwarded: the field's emission already has it baked
     * in, so publishing it would invite a consumer to apply it a second time.
     * Slot x carries cloud occlusion instead, which only a consumer can apply
     * (clouds are nearer than the black hole and are not in the field). */
    s_bh.patch.post[0] = s_bh.desc.cloud_occlusion;
    s_bh.patch.post[1] = s_bh.desc.post[1];   /* emissive peak */
    s_bh.patch.post[2] = s_bh.desc.post[2];   /* bloom strength (0 = off) */
    s_bh.patch.post[3] = s_bh.desc.post[3];   /* god-rays strength (0 = off) */
    s_bh.patch.cloud_occlusion = s_bh.desc.cloud_occlusion;

    /* History validity key: the patch FRAME only (direction + angular extent).
     * Keying it on the full descriptor generation would invalidate the history on
     * every animated frame, which is exactly the case it exists to smooth. */
    {
        uint32_t hk = 2166136261u;
        for (int i = 0; i < 3; i++)
            hk = avfx_bh_hash_f_(hk, s_bh.patch.dir[i]);
        hk = avfx_bh_hash_f_(hk, s_bh.patch.theta_p);
        hk = avfx_bh_hash_f_(hk, (float)fsize);
        if (hk != s_bh.hist_patch_key) {
            s_bh.hist_seeded = false;
            s_bh.hist_valid = false;      /* the hole moved/resized: never ghost */
            s_bh.hist_patch_key = hk;
        }
    }

    /* Reuse the cached field when nothing that affects it changed.  With
     * `animation_speed 0` the descriptor generation is constant, so a frozen
     * black hole costs literally zero GPU work per frame (TZ 6.2). */
    const unsigned sky_gen = gl_static.world.cache
                           ? (unsigned)gl_static.world.cache->checksum : 0u;
    if (s_bh.have_field && s_bh.built_gen == s_bh.desc.generation
     && s_bh.built_sky_gen == sky_gen && s_bh.field_size == fsize) {
        s_bh.path = AVFX_BH_PATH_CACHED;
        avfx_bh_publish_ubo_(true);
        return;
    }

    if (!avfx_bh_ensure_resources_(fsize)) {
        s_bh.path = AVFX_BH_PATH_UNSUPPORTED;
        if (!s_bh.fallback_reason)
            s_bh.fallback_reason = "resource_alloc_failed";
        s_bh.have_field = false;
        avfx_bh_publish_ubo_(false);
        avfx_bh_restore_engine_vertex_bindings_();
        return;
    }

    /* ---------------- renderer-state scope opens here ------------------- */
    /* A nested pass must scope the CPU per-frame COLLECTIONS as well as GL
     * state.  This pass re-enters the sky/stars draw, not GL_WorldNode_r, and it
     * runs before GL_DrawWorld builds the forward chain — but the alpha chain is
     * threaded through the BSP's own mface_t::next, so a re-add makes it cyclic
     * and GL_DrawAlphaFaces spins forever (a frozen black screen plus a driver
     * fault, Bugs/91 #5/#6).  Scoping is cheap; diagnosing that class of hang is
     * not, and only maps with TRANSPARENT world faces expose it, so a q2dm1
     * check would be a false green. */
    GL_PushAlphaFaceScope();
    const int saved_water_recv = R_AvfxWaterReflectPushScope();
    const bool saved_alpha_queued = glr.avfx_water_depth_alpha_queued;

    glUniformBlock_t saved_block;
    memcpy(&saved_block, &gls.u_block, sizeof(saved_block));
    GLfloat saved_view[16], saved_proj[16];
    memcpy(saved_view, glr.viewmatrix, sizeof(saved_view));
    memcpy(saved_proj, gls.proj_matrix, sizeof(saved_proj));
    vec3_t saved_axis[3];
    for (int i = 0; i < 3; i++)
        VectorCopy(glr.viewaxis[i], saved_axis[i]);
    const float saved_fov_x = glr.fd.fov_x, saved_fov_y = glr.fd.fov_y;
    const GLuint saved_fbo = gls.framebuffer;
    GLint saved_vp[4];
    memcpy(saved_vp, gls.viewport, sizeof(saved_vp));
    entity_t *const saved_ent = glr.ent;
    const int saved_drawframe = glr.drawframe;

    glr.ent = &gl_world;
    glr.drawframe++;   /* so the nested draw does not dedup against the forward frame */

    /* --- resolve ------------------------------------------------------- */
    /* A texture that is both a bound attachment and a bound sampler is undefined
     * behaviour, and on real drivers it reads back garbage on one backend while
     * working on the other. The write/published slot split makes that unreachable
     * by addressing rather than by care. */
    /* Pick the WRITE slot: never the published one.  With published_slot == -1
     * (nothing valid at this size) slot 0 is free by definition.  This single line
     * is what makes the attachments and the history samplers disjoint objects — a
     * property of the addressing, not of a runtime flag that a resize can clear. */
    const int write_slot = (s_bh.published_slot < 0) ? 0 : 1 - s_bh.published_slot;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bh.field_fbo);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, s_bh.meta_tex, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1,
                            GL_TEXTURE_2D, s_bh.pair_tex[write_slot][0], 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2,
                            GL_TEXTURE_2D, s_bh.pair_tex[write_slot][1], 0);
    {
        static const GLenum bufs[3] = {
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2
        };
        qglDrawBuffers(3, bufs);
    }
    if (qglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        /* ONE cleanup path, shared with the normal exit.
         *
         * This branch used to restore the framebuffer and the entity/drawframe and
         * return — leaving the alpha-face scope, the water-reflect scope and
         * `avfx_water_depth_alpha_queued` open. An unbalanced alpha-face scope makes
         * the alpha chain cyclic: a hang plus a driver crash that writes no report
         * (memory/feedback_nested_world_pass_must_scope_frame_collections.md). The
         * branch is rare, but production correctness must not rest on that. */
        s_bh.fallback_reason = "field_fbo_incomplete";
        goto bh_field_cleanup;
    }
    GL_ViewportTracked(0, 0, fsize, fsize);

    GL_StateBits(GLS_DEFAULT | GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE);
    qglDisable(GL_DEPTH_TEST);
    qglDepthMask(GL_FALSE);
    qglDisable(GL_BLEND);
    qglDisable(GL_STENCIL_TEST);

    const bool t_field = GL_GpuTimerBeginScoped(GPUT_BLACKHOLE_FIELD);
    qglUseProgram(s_bh.prog[q]);
    {
        const avfx_black_hole_desc_t *d = &s_bh.desc;
#define BHU(n) (s_bh.loc[q].n)
        if (BHU(dir)   >= 0) qglUniform3fv(BHU(dir), 1, s_bh.patch.dir);
        if (BHU(bu)    >= 0) qglUniform3fv(BHU(bu), 1, s_bh.patch.bu);
        if (BHU(bv)    >= 0) qglUniform3fv(BHU(bv), 1, s_bh.patch.bv);
        if (BHU(theta_p) >= 0) qglUniform1f(BHU(theta_p), s_bh.patch.theta_p);
        if (BHU(theta_s)   >= 0) qglUniform1f(BHU(theta_s), s_bh.theta_s);
        if (BHU(lens) >= 0) {
            const GLfloat v[4] = { d->lens_strength, d->lens_radius,
                                   d->lens_falloff, d->shadow_radius };
            qglUniform4fv(BHU(lens), 1, v);
        }
        if (BHU(shadow) >= 0) {
            const GLfloat v[4] = { d->shadow_softness, d->shadow_color[0],
                                   d->shadow_color[1], d->shadow_color[2] };
            qglUniform4fv(BHU(shadow), 1, v);
        }
        if (BHU(photon)    >= 0) qglUniform4fv(BHU(photon), 1, d->photon_ring);
        if (BHU(disk_geo)  >= 0) qglUniform4fv(BHU(disk_geo), 1, d->disk_geometry);
        if (BHU(disk_mat)  >= 0) qglUniform4fv(BHU(disk_mat), 1, d->disk_material);
        if (BHU(disk_anim) >= 0) qglUniform4fv(BHU(disk_anim), 1, d->disk_animation);
        if (BHU(stream_shape) >= 0) qglUniform4fv(BHU(stream_shape), 1, d->stream_shape);
        if (BHU(stream_anim)  >= 0) qglUniform4fv(BHU(stream_anim), 1, d->stream_animation);
        if (BHU(jet_shape)    >= 0) qglUniform4fv(BHU(jet_shape), 1, d->jet_shape);
        if (BHU(jet_anim)     >= 0) qglUniform4fv(BHU(jet_anim), 1, d->jet_animation);
        if (BHU(inner_col)  >= 0) qglUniform4fv(BHU(inner_col), 1, d->inner_color);
        if (BHU(outer_col)  >= 0) qglUniform4fv(BHU(outer_col), 1, d->outer_color);
        if (BHU(stream_col) >= 0) qglUniform4fv(BHU(stream_col), 1, d->stream_color);
        if (BHU(photon_col) >= 0) qglUniform4fv(BHU(photon_col), 1, d->photon_color);
        if (BHU(jet_col)    >= 0) qglUniform4fv(BHU(jet_col), 1, d->jet_color);
        if (BHU(noise) >= 0) qglUniform4fv(BHU(noise), 1, d->noise);
        if (BHU(post)  >= 0) qglUniform4fv(BHU(post), 1, d->post);
        if (BHU(disk_frame) >= 0)
            qglUniformMatrix3fv(BHU(disk_frame), 1, GL_TRUE, d->disk_orientation);
        if (BHU(aa) >= 0) qglUniform1f(BHU(aa), (float)d->aa_effective);
        if (BHU(texel) >= 0) qglUniform1f(BHU(texel), 1.0f / (float)fsize);
        /* 0 when the control is off OR the history is not usable, which keeps the
         * off-state byte-identical and makes ghosting after a move impossible. */
        const bool use_hist = d->temporal_stability && s_bh.hist_valid
                           && s_bh.published_slot >= 0;
        const float temporal = use_hist ? AVFX_BH_TEMPORAL_WEIGHT : 0.0f;
        if (BHU(temporal) >= 0) qglUniform1f(BHU(temporal), temporal);

        /* Bind the history samplers UNCONDITIONALLY.
         *
         * These two units are TMU_AVFX_BH_EMISSION / TMU_AVFX_BH_RESOLVED — the
         * same units the CONSUMERS leave the published textures bound to. The old
         * code only rebound them when temporal > 0, so on the first draw after a
         * resize (history invalid => temporal 0) the units still held textures that
         * were, by then, this draw's own FBO attachments. That is an OpenGL
         * texture feedback loop: undefined output, recycled straight back into
         * history, and cached by generation when animation is frozen — only a
         * restart cleared it. A `u_bh_temporal` of 0 does NOT make an
         * attachment/sampler alias safe; the shader branch is not what GL is
         * complaining about.
         *
         * `neutral_tex` is complete, defined and never attached, so this binding is
         * safe in every state: temporal off, temporal on, history invalid, first
         * frame at a new size. */
        avfx_bh_bind_tex_(TMU_AVFX_BH_EMISSION,
                          use_hist ? s_bh.pair_tex[s_bh.published_slot][0]
                                   : s_bh.neutral_tex);
        avfx_bh_bind_tex_(TMU_AVFX_BH_RESOLVED,
                          use_hist ? s_bh.pair_tex[s_bh.published_slot][1]
                                   : s_bh.neutral_tex);
#undef BHU
    }
    qglBindVertexArray(s_bh.vao);
    qglBindBuffer(GL_ARRAY_BUFFER, s_bh.vbo);
    qglDrawArrays(GL_TRIANGLES, 0, 3);
    GL_GpuTimerMarkWork(1);
    GL_GpuTimerEndScoped(t_field);

    /* Drop the program and the target so nothing downstream can read a texture
     * that is still an attachment. */
    qglUseProgram(0);

    /* ---------------- renderer-state scope closes here ------------------ */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    /* The scene is single-output here; restore COLOR0 before anything else
     * draws, or the WGL sticky draw-buffer state corrupts volfog's MRT. */
    R_AvfxBindSceneColorDrawBuffer_();

    glr.fd.fov_x = saved_fov_x;
    glr.fd.fov_y = saved_fov_y;
    for (int i = 0; i < 3; i++)
        VectorCopy(saved_axis[i], glr.viewaxis[i]);
    memcpy(glr.viewmatrix, saved_view, sizeof(saved_view));
    GL_ForceMatrix(glr.viewmatrix);
    memcpy(gls.proj_matrix, saved_proj, sizeof(saved_proj));
    GL_MultMatrix(gls.u_block.m_vp, gls.proj_matrix, gls.view_matrix);
    /* Byte-for-byte UBO restore: this pass scoped the celestial view lanes and
     * zeroed the foreground bodies/clouds, and the very next real draw must not
     * observe a trace of either.
     *
     * Upload it immediately, for the reason this pass exists at all: marking the
     * block dirty is not an upload, and the next consumer may be another RAW
     * qglDrawArrays pass (the real R_DrawSkyBox is exactly that) which would
     * otherwise render with the STAGING block still resident on the GPU — virtual
     * camera, no Moon, no Sun. */
    memcpy(&gls.u_block, &saved_block, sizeof(saved_block));
    gls.u_block_dirty = true;
    GL_LoadUniforms();

    glr.drawframe = saved_drawframe;
    glr.ent = saved_ent;

    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    /* Physical restore, not just cache invalidation: on native WGL the EBO
     * binding lives in the active VAO, so an invalidated cache still leaves the
     * next indexed draw pointed at this module's private VAO. */
    avfx_bh_restore_engine_vertex_bindings_();
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();

bh_field_cleanup:
    /* Every exit after the scopes are opened lands here.  `goto` on purpose: the
     * alternative is duplicating the teardown per exit, which is precisely how the
     * FBO-incomplete branch came to leak three of them. */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    glr.ent = saved_ent;
    glr.drawframe = saved_drawframe;
    GL_PopAlphaFaceScope();
    R_AvfxWaterReflectPopScope(saved_water_recv);
    glr.avfx_water_depth_alpha_queued = saved_alpha_queued;
    GL_ClearSolidFaces();

    if (s_bh.fallback_reason && !strcmp(s_bh.fallback_reason, "field_fbo_incomplete")) {
        /* Publish an INACTIVE state: consumers must not keep binding a set from a
         * build that never happened. */
        s_bh.have_field = false;
        s_bh.path = AVFX_BH_PATH_ERROR;
        avfx_bh_publish_ubo_(false);
        avfx_bh_restore_engine_vertex_bindings_();
        s_bh.last_cpu_us = (unsigned)(Sys_Microseconds() - ef_t0);
        return;
    }

    s_bh.last_stage_ns = GL_GpuTimerLastNs(GPUT_BLACKHOLE_STAGE);
    s_bh.last_field_ns = GL_GpuTimerLastNs(GPUT_BLACKHOLE_FIELD);
    /* This build's emission/resolved become the next build's history at zero
     * bandwidth cost — not by swapping names (that published the set consumers did
     * NOT receive), but because the next build simply writes the other slot and
     * samples this one. */

    const uint64_t probe_t0 = Sys_Microseconds();

    /* READBACK PROBES — diagnostics only, and OFF unless asked for.
     *
     * These are GPU->CPU sync points. They used to run on every build, ungated,
     * issuing one glReadPixels per grid cell: 4 metadata texels + a 32x32 grid =
     * 1028 stalls per frame. Measured on win32wgl, per build:
     *
     *     Ultra (768^2)  gpu_field 0us   cpu 14976us   of which probes 14942us
     *     Low   (192^2)  gpu_field 0us   cpu 14185us   of which probes 14157us
     *
     * 100% of the build's CPU time, and IDENTICAL at Low and Ultra — a stall costs
     * the same whatever it waits for. That is why the PO measured 160+ fps with the
     * black hole off and under 50 with it on at BOTH the highest and the lowest
     * quality: the ladder was never the cost. The GPU scope timers reported
     * gpu_field=0us the whole time, because they bracket the draw and a readback
     * stall is the CPU waiting.
     *
     * memory/feedback_no_gpu_sync_in_perframe_passes_angle.md forbids exactly this,
     * and I did it anyway; contract check 27 now enforces it mechanically.
     *
     * When they DO run, one glReadPixels for the whole attachment, not one per
     * sample: a thousand stalls buy nothing a single transfer cannot.
     */
    if (s_bh.desc.debug) {
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bh.field_fbo);

        static float *px_meta, *px_emis;
        static int    px_cap;
        const int     n_px = fsize * fsize;
        if (px_cap < n_px) {
            px_meta = Z_Realloc(px_meta, (size_t)n_px * 4 * sizeof(float));
            px_emis = Z_Realloc(px_emis, (size_t)n_px * 4 * sizeof(float));
            px_cap  = n_px;
        }
        qglReadBuffer(GL_COLOR_ATTACHMENT0);
        qglReadPixels(0, 0, fsize, fsize, GL_RGBA, GL_FLOAT, px_meta);
        qglReadBuffer(GL_COLOR_ATTACHMENT1);
        qglReadPixels(0, 0, fsize, fsize, GL_RGBA, GL_FLOAT, px_emis);
        qglReadBuffer(GL_COLOR_ATTACHMENT0);
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);

#define BH_TEXEL(buf, x, y) ((buf) + (((size_t)(y) * fsize + (x)) * 4))
        /* Four metadata texels: centre (the shadow), mid-patch, rim, corner. */
        {
            const int mid = fsize / 2;
            const struct { int x, y; } probe[4] = {
                { mid, mid }, { mid + fsize / 4, mid }, { 4, mid }, { 4, 4 },
            };
            for (int i = 0; i < 4; i++) {
                const float *t = BH_TEXEL(px_meta, probe[i].x, probe[i].y);
                s_bh.probe_transmit[i] = t[2];
                s_bh.probe_shadow[i]   = t[3];
            }
        }

        /* Structure of the emission: does the disk look like the reference, and does
         * it FIT in its patch?  `aspect` alone cannot answer the second question —
         * it reads 1.00 both when the emission is square and when it is clipped to
         * the square patch, and those mean opposite things. */
        enum { PG = 32 };
        static float grid[PG * PG];
        const int cell = fsize / PG;
        float lo_x = 1.0f, hi_x = 0.0f, lo_y = 1.0f, hi_y = 0.0f;
        float sum_above = 0.0f, sum_through = 0.0f, total = 0.0f;
        float edge_sum = 0.0f;
        int   n_above = 0, n_through = 0, edge_n = 0;
        for (int gy = 0; gy < PG; gy++) {
            for (int gx = 0; gx < PG; gx++) {
                const float *t = BH_TEXEL(px_emis, gx * cell + cell / 2,
                                                   gy * cell + cell / 2);
                const float lum = t[0] * 0.2126f + t[1] * 0.7152f + t[2] * 0.0722f;
                grid[gy * PG + gx] = lum;
                total += lum;
                const float u = (gx + 0.5f) / PG, v = (gy + 0.5f) / PG;
                if (lum > 0.02f) {
                    if (u < lo_x) lo_x = u;
                    if (u > hi_x) hi_x = u;
                    if (v < lo_y) lo_y = v;
                    if (v > hi_y) hi_y = v;
                }
                if (fabsf(u - 0.5f) < 0.10f && v > 0.58f && v < 0.80f) {
                    sum_above += lum; n_above++;      /* the lensed far-side arc */
                }
                if (fabsf(v - 0.5f) < 0.05f && fabsf(u - 0.5f) > 0.14f
                 && fabsf(u - 0.5f) < 0.42f) {
                    sum_through += lum; n_through++;  /* the near side, crossing */
                }
                const float px_ = u * 2.0f - 1.0f, py_ = v * 2.0f - 1.0f;
                if (max(fabsf(px_), fabsf(py_)) > 0.86f) {
                    edge_sum += lum; edge_n++;        /* the rim: light being cut */
                }
            }
        }
#undef BH_TEXEL
        const float ext_x = (hi_x > lo_x) ? hi_x - lo_x : 0.0f;
        const float ext_y = (hi_y > lo_y) ? hi_y - lo_y : 0.0f;
        s_bh.probe_emis_aspect  = (ext_y > 0.001f) ? ext_x / ext_y : 0.0f;
        s_bh.probe_emis_above   = n_above   ? sum_above   / n_above   : 0.0f;
        s_bh.probe_emis_through = n_through ? sum_through / n_through : 0.0f;
        s_bh.probe_emis_edge    = edge_n    ? edge_sum    / edge_n    : 0.0f;

        /* Radius holding 95% of the emitted energy, in patch units (1 = theta_p). */
        float r95 = 0.0f;
        if (total > 1.0e-6f) {
            for (int step = 1; step <= 40; step++) {
                const float rad = step / 40.0f * 1.42f;   /* 1.42 ~ the square's corner */
                float acc = 0.0f;
                for (int gy = 0; gy < PG; gy++)
                    for (int gx = 0; gx < PG; gx++) {
                        const float ux = (gx + 0.5f) / PG * 2.0f - 1.0f;
                        const float uy = (gy + 0.5f) / PG * 2.0f - 1.0f;
                        if (sqrtf(ux * ux + uy * uy) <= rad)
                            acc += grid[gy * PG + gx];
                    }
                r95 = rad;
                if (acc >= total * 0.95f)
                    break;
            }
        }
        s_bh.probe_emis_r95 = r95;

        /* Name the object, do not describe it: the defect class being closed here is
         * "the scalar said one thing and the GL object was another". */
        s_bh.probe_obj   = s_bh.pair_tex[write_slot][0];
        s_bh.probe_slot  = write_slot;
        s_bh.probe_fsize = fsize;
        /* glGetTexLevelParameteriv is desktop GL, or ES 3.1+. ANGLE hands us ES 3.0,
         * where it does not exist — -1 means "not asked", a different fact from
         * "asked and got the wrong answer". */
        s_bh.probe_obj_w = -1;
        if (qglGetTexLevelParameteriv
         && (gl_config.ver_gl >= QGL_VER(1, 0) || gl_config.ver_es >= QGL_VER(3, 1))) {
            avfx_bh_bind_tex_target_(TMU_AVFX_BH_SCRATCH, s_bh.probe_obj);
            qglGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH,
                                      &s_bh.probe_obj_w);
        }
    }

    s_bh.last_probe_us = (unsigned)(Sys_Microseconds() - probe_t0);

    /* PUBLICATION — after validation, never before.
     *
     * No swap.  The set this draw wrote becomes the published set, by name.  The
     * old code exchanged names so the just-rendered objects landed in the HISTORY
     * array while consumers went on binding the other one: a one-build lag in a
     * settled run, but straight after a resize that other one is freshly-specified
     * undefined storage, so the first consumer after a quality/render_scale change
     * was guaranteed garbage.
     *
     * The probes above are DIAGNOSTIC and default-off: publication does NOT depend
     * on them. When enabled they read `write_slot` through the FBO, so they measure
     * the set that is about to be published rather than one consumers never receive
     * — which is how the old design hid its own bug. Correctness rests on the slot
     * addressing, not on a check: write_slot != published_slot by construction. */
    s_bh.published_slot = write_slot;
    if (!s_bh.desc.temporal_stability) {
        s_bh.hist_seeded = false;
        s_bh.hist_valid = false;
    } else if (!s_bh.hist_seeded) {
        /* The first real draw after a context/size/frame reset seeds one defined
         * set but is never fed back immediately.  The next production draw seeds
         * the other slot, and only then may temporal blending begin.  This closes
         * the EGL->WGL first-frame contamination without changing settled output. */
        s_bh.hist_seeded = true;
        s_bh.hist_valid = false;
    } else {
        s_bh.hist_valid = true;
    }

    s_bh.built_gen = s_bh.desc.generation;
    s_bh.built_sky_gen = sky_gen;
    s_bh.have_field = true;
    s_bh.builds_this_frame = 1;
    s_bh.path = AVFX_BH_PATH_FIELD;
    avfx_bh_publish_ubo_(true);
    s_bh.last_cpu_us = (unsigned)(Sys_Microseconds() - ef_t0);
}

/* ------------------------------------------------------------------ */
/* Consumer interface                                                  */
/* ------------------------------------------------------------------ */

bool R_AvfxBlackHole_Active(void)
{
    /* published_slot >= 0 is part of "active": between a size change and the first
     * completed build there IS no valid set, and a consumer that binds one anyway
     * samples freshly-specified undefined storage. */
    return s_bh.have_field && s_bh.published_slot >= 0 && s_bh.desc.present
        && (s_bh.path == AVFX_BH_PATH_FIELD || s_bh.path == AVFX_BH_PATH_CACHED);
}

bool R_AvfxBlackHole_GetPatch(avfx_bh_patch_t *out)
{
    if (!out || !R_AvfxBlackHole_Active())
        return false;
    *out = s_bh.patch;
    s_bh.consumers_this_frame++;
    return true;
}

void R_AvfxBlackHole_BindResolved(void)
{
    if (!R_AvfxBlackHole_Active())
        return;
    avfx_bh_bind_tex_(TMU_AVFX_BH_RESOLVED, s_bh.pair_tex[s_bh.published_slot][1]);
}

void R_AvfxBlackHole_BindEmission(void)
{
    if (!R_AvfxBlackHole_Active())
        return;
    avfx_bh_bind_tex_(TMU_AVFX_BH_EMISSION, s_bh.pair_tex[s_bh.published_slot][0]);
}

void R_AvfxBlackHole_BindField(void)
{
    if (!R_AvfxBlackHole_Active())
        return;
    avfx_bh_bind_tex_(TMU_AVFX_BH_FIELD, s_bh.meta_tex);
}

void R_AvfxBlackHole_Info(char *out, size_t out_size)
{
    const char *path;
    if (!out || out_size == 0)
        return;
    switch (s_bh.path) {
    case AVFX_BH_PATH_FIELD:       path = "field";       break;
    case AVFX_BH_PATH_CACHED:      path = "cached";      break;
    case AVFX_BH_PATH_UNSUPPORTED: path = "unsupported"; break;
    case AVFX_BH_PATH_ERROR:       path = "error";       break;
    default:                       path = "disabled";    break;
    }
    const int qe = Q_clip(s_bh.desc.quality_effective, 0, AVFX_BH_QUALITY_LEVELS - 1);
    Q_snprintf(out, out_size,
               "path=%s wanted=%d present=%d backend=%s q_req=%d q_eff=%d(%s) "
               "aa_req=%d aa_eff=%d field=%dx%d steps=%d oct=%d "
               "dir=%.3f/%.3f/%.3f size=%.2f theta_s=%.3fdeg theta_p=%.3fdeg "
               "gen=%u builds=%d consumers=%d warm_drawn=%d published_slot=%d hist=%d gpu_stage=%uus gpu_field=%uus cpu=%uus probe=%uus reason=%s "
               "| field transmit c/m/r/x=%.3f/%.3f/%.3f/%.3f shadow=%.3f/%.3f/%.3f/%.3f | disk aspect=%.2f above=%.4f through=%.4f r95=%.2f edge=%.4f %s | probe read tex=%u slot=%d fsize=%d w=%s%s%s",
               path, CL_AVFX_BlackHoleWanted() ? 1 : 0, s_bh.desc.present,
               gl_config.ver_es ? "egl" : "wgl",
               s_bh.desc.quality_requested, s_bh.desc.quality_effective, s_quality[qe].name,
               s_bh.desc.aa_requested, s_bh.desc.aa_effective,
               s_bh.field_size, s_bh.field_size,
               s_quality[qe].max_steps, s_quality[qe].octaves,
               s_bh.desc.direction[0], s_bh.desc.direction[1], s_bh.desc.direction[2],
               s_bh.desc.angular_size,
               RAD2DEG(s_bh.theta_s), RAD2DEG(s_bh.theta_p),
               s_bh.built_gen, s_bh.builds_this_frame, s_bh.consumers_this_frame,
               s_bh.warm_drawn, s_bh.published_slot, s_bh.hist_valid ? 1 : 0,
               s_bh.last_stage_ns / 1000u, s_bh.last_field_ns / 1000u,
               s_bh.last_cpu_us, s_bh.last_probe_us,
               s_bh.fallback_reason ? s_bh.fallback_reason : "none",
               s_bh.probe_transmit[0], s_bh.probe_transmit[1],
               s_bh.probe_transmit[2], s_bh.probe_transmit[3],
               s_bh.probe_shadow[0], s_bh.probe_shadow[1],
               s_bh.probe_shadow[2], s_bh.probe_shadow[3],
               s_bh.probe_emis_aspect, s_bh.probe_emis_above,
               s_bh.probe_emis_through, s_bh.probe_emis_r95,
               s_bh.probe_emis_edge,
               s_bh.probe_emis_edge > 0.002f
                   ? (s_bh.theta_p >= AVFX_BH_THETA_MAX - 1.0e-3f
                        ? "CROPPED: the disk wraps past what one patch can hold - "
                          "lower disk_outer_radius/lens_radius to grow size further"
                        : "CROPPED: object exceeds its patch")
                   : "fits",
               s_bh.probe_obj, s_bh.probe_slot, s_bh.probe_fsize,
               s_bh.probe_obj_w < 0 ? "n/a(es3.0)" : va("%d", s_bh.probe_obj_w),
               s_bh.probe_slot == s_bh.published_slot ? ""
                   : " <<< PROBE MEASURED A SET THAT WAS NOT PUBLISHED",
               (s_bh.probe_obj_w >= 0 && s_bh.probe_obj_w != s_bh.probe_fsize)
                   ? " <<< TEXTURE SIZE != EFFECTIVE FIELD SIZE" : "");
}

/* ------------------------------------------------------------------ */
/* avfx_blackhole_info                                                 */
/* ------------------------------------------------------------------ */
/* The binding budget (TZ 6.2) is stated as a p95 over at least 300 settled
 * frames, PER STAGE.  The shared renderer diagnostic only reports the last ready
 * frame, which cannot answer that: one lucky frame proves nothing and one
 * unlucky frame condemns nothing.  Kept as its own developer command rather than
 * growing cl_avfx_info, which is already dense. */
void R_AvfxBlackHole_ReportTimings(void)
{
    char line[1024];
    R_AvfxBlackHole_Info(line, sizeof(line));
    Com_Printf("AVFX black hole:\n  %s\n", line);

    static const char *const names[3] = { "field_stage", "field_generate", "composite" };
    float med, p95, mx;
    int n_any = 0;
    float tot_med = 0.0f, tot_p95 = 0.0f, tot_max = 0.0f;

    Com_Printf("  gpu timings over the sampled history "
               "(nonblocking queries, never a same-frame wait):\n");
    for (int i = 0; i < 3; i++) {
        const int n = avfx_bh_stat_get_(i, &med, &p95, &mx);
        if (n > n_any)
            n_any = n;
        Com_Printf("    %-15s n=%-4d median=%.3f ms  p95=%.3f ms  max=%.3f ms\n",
                   names[i], n, med / 1000.0f, p95 / 1000.0f, mx / 1000.0f);
        tot_med += med;
        tot_p95 += p95;
        tot_max += mx;
    }
    /* TOTAL sums the per-stage percentiles.  That is deliberately CONSERVATIVE:
     * the true p95 of a sum is <= the sum of the p95s, so a pass here cannot be a
     * false green. */
    Com_Printf("    %-15s n=%-4d median=%.3f ms  p95=%.3f ms  max=%.3f ms"
               "  (sum of stages; conservative)\n",
               "TOTAL", n_any, tot_med / 1000.0f, tot_p95 / 1000.0f, tot_max / 1000.0f);
    if (n_any < 300)
        Com_Printf("    NOTE: only %d frames sampled; the budget is defined over "
                   ">= 300 settled frames.\n", n_any);
    if (!gl_gpu_timers_enabled_for_diag_())
        Com_Printf("    NOTE: gl_gpu_timers is off or unsupported on this backend "
                   "— the numbers above are NOT real measurements.\n");
}
