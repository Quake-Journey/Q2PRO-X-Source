/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 AVFX Surface Volumes — refresh (GPU) half.
 *
 * ONE independent late translucent pass of GPU procedural volumetric
 * impostors.  It is NOT a Surface Materials family bit, not a world-shader
 * permutation and not a second material evaluator.
 *
 * A `lobe` is an internal batched volume primitive, never an acceptable visible
 * sprite: the fragment shader integrates a short bounded ray through an
 * analytic ellipsoid modulated by a tileable 3D noise volume, with
 * density-gradient lighting, edge extinction and deterministic overlapping
 * scales, so a viewer cannot identify quads, spheres, bricks, stacked layers,
 * region bounds or a repeated short loop.
 *
 * Load-bearing structure, asserted by the contract guard:
 *
 *   - `R_AvfxSurfaceVolumes_DrawArmed()` is the ONE drawable predicate and it
 *     is derived from CONCRETE current resources plus the immutable snapshot.
 *     The diagnostic state is observational and never gates a draw.
 *   - `R_AvfxSurfaceVolumes_Publish()` only stores the pointer/generation and
 *     may SCHEDULE the named preparation; it never builds anything.
 *   - A failed exact identity is latched: one error, zero per-frame retry.
 *   - Quality / region values / preset choices never create shader source.
 */

#include "gl.h"
#include "common/cmodel.h"   /* CM_BoxLeafs_headnode: conservative PVS set */
#include "avfx_surface_volumes.h"

#include <float.h>

/* ===================================================================== */
/* Tunables                                                              */
/* ===================================================================== */

#define SV_NOISE_DIM_DEFAULT   32
#define SV_LOBE_TEXELS         5            /* RGBA32F texels per lobe record */
#define SV_REGION_TEXELS       6            /* RGBA32F texels per region row */
#define SV_REGION_TEX_H        2048         /* Q2SV_MAX_REGIONS */
#define SV_LOBE_TEX_W          1024         /* texels per row */
#define SV_MAX_LOBES_HARD      8192         /* PER authored region */
/* Enough for every possible Low-quality region, 128 independent Ultra regions,
 * and a 5120-row lobe texture.  This is a storage safety ceiling only: it is
 * never divided between regions.  Client-side mutations reject the new region
 * before this ceiling can be crossed, so an old region is never degraded. */
#define SV_MAX_LOBES_TOTAL     1048576
#define SV_VARIANT_SAVE_US     150000u      /* S-MAT-A post-draw persistence */
#define SV_TIMER_RING          4

/* Per-instance attribute slot for the visible-lobe index.  The pass owns a
 * dedicated VAO, so it is isolated from the engine's vertex-array state. */
#define SV_ATTR_CORNER   0
#define SV_ATTR_LOBE     1

/* ===================================================================== */
/* GLSL — inline named program source (Family-B cache id "avfx_surface_volumes") */
/* The compile helper prepends the version + ES precision header, so the bodies
 * carry no #version / precision lines.  There is exactly ONE production source:
 * quality, region values and preset choices are uniforms, never defines. */

static const char sv_pass_vs[] =
    "in vec2  a_corner;\n"
    "in vec2  a_lobe;\n"      /* lobe index; whole-region LOD fade */
    "uniform mat4      u_proj;\n"
    "uniform mat4      u_view;\n"
    "uniform vec3      u_cam;\n"
    "uniform float     u_time;\n"
    "uniform sampler2D u_lobes;\n"      /* STRUCTURAL per-lobe records */
    "uniform vec2      u_lobe_tex;\n"   /* width, height in texels */
    "uniform sampler2D u_regions;\n"    /* LIVE per-region scalar rows */
    "uniform vec2      u_march;\n"      /* max steps, pixels per world unit */
    "uniform vec4      u_reflect_plane;\n" /* xyz normal; w plane distance, zero xyz = direct */
    "uniform float     u_draw_alpha;\n"
    "out float v_steps;\n"
    "out vec3  v_center;\n"
    "out float v_radius;\n"
    "out vec3  v_color;\n"
    "out float v_alpha;\n"
    "out vec4  v_shape;\n"    /* density, edge_softness, turb_scale, light */
    "out vec4  v_motion;\n"   /* turb_amount, turb_speed, seed, age01 */
    "out vec3  v_world;\n"
    "vec4 lobe_texel(float base, float k) {\n"
    "    float idx = base + k;\n"
    "    float x = mod(idx, u_lobe_tex.x);\n"
    "    float y = floor(idx / u_lobe_tex.x);\n"
    "    return texelFetch(u_lobes, ivec2(int(x), int(y)), 0);\n"
    "}\n"
    "void main() {\n"
    /* A lobe record is pure STRUCTURE — anchors and per-lobe randomness.
     * Everything a slider can change lives in the region rows and is read
     * fresh every frame, which is what makes a slider a texture-row update
     * instead of a candidate rebuild and a loading screen. */
    "    float base = a_lobe.x * 5.0;\n"
    "    vec4 l0 = lobe_texel(base, 0.0);\n"   /* origin_base.xyz, rand_radius */
    "    vec4 l1 = lobe_texel(base, 1.0);\n"   /* dir_base.xyz, free_dist      */
    "    vec4 l2 = lobe_texel(base, 2.0);\n"   /* normal.xyz, seed             */
    "    vec4 l3 = lobe_texel(base, 3.0);\n"   /* offset_dir.xyz, phase        */
    "    vec4 l4 = lobe_texel(base, 4.0);\n"   /* rand_size, region, jr, mixed */
    "    int reg = int(l4.y + 0.5);\n"
    "    vec4 r0 = texelFetch(u_regions, ivec2(0, reg), 0);\n" /* rgb, opacity */
    "    vec4 r1 = texelFetch(u_regions, ivec2(1, reg), 0);\n" /* inten, dens, size, size_var */
    "    vec4 r2 = texelFetch(u_regions, ivec2(2, reg), 0);\n" /* src_w, edge, plume, life */
    "    vec4 r3 = texelFetch(u_regions, ivec2(3, reg), 0);\n" /* rise, push, buoy, spread */
    "    vec4 r4 = texelFetch(u_regions, ivec2(4, reg), 0);\n" /* drift.xy, dissip, light */
    "    vec4 r5 = texelFetch(u_regions, ivec2(5, reg), 0);\n" /* turb amt/scale/speed, - */
    "    float life  = max(r2.w, 0.05);\n"
    "    float age01 = fract(u_time / life + l3.w);\n"
    "    float age   = age01 * life;\n"
    "    float r_src = 24.0 * r2.x;\n"
    "    float jr_amp = min(r_src, 48.0);\n"
    "    vec3  origin = l0.xyz + l3.xyz * (l4.z * jr_amp);\n"
    /* Normal push tilts the trajectory away from the face; buoyancy (Mixed
     * mode only, flagged per lobe) bends it toward world up over the life. */
    "    vec3  up   = vec3(0.0, 0.0, 1.0);\n"
    "    vec3  dir0 = normalize(l1.xyz + l2.xyz * r3.y);\n"
    "    vec3  dir  = normalize(mix(dir0, up,\n"
    "                               clamp(r3.z * l4.w * age01, 0.0, 1.0)));\n"
    "    float reach = min(r3.x * age, min(r2.z, max(l1.w, 1.0)));\n"
    "    vec3  p = origin + dir * reach;\n"
    /* Drift is bounded the same way: it is a lean, not a teleport through the
     * nearest wall. */
    "    vec2  dvec = r4.xy * age;\n"
    "    float dlen = length(dvec);\n"
    "    p.xy += dvec * min(1.0, 96.0 / max(dlen, 0.001));\n"
    /* SPREAD is the plume widening into a cone as it rises — each lobe walks
     * OUTWARD along its own in-plane direction with age.  Inflating the sphere
     * in place (the first form) pushed its lower half through the painted
     * floor, and the floor clipped it with the same hard edge as the width
     * defect — «вместо логики рассеивания оно обрезает фигуру». */
    "    p += l3.xyz * (r3.w * age01 * (r_src * 0.8 + reach * 0.45));\n"
    /* Deterministic curl-like turbulence: three decorrelated sine lobes whose
     * phases come from the per-lobe seed, so neighbouring lobes never share a
     * silhouette and nothing repeats on a short loop. */
    "    float s  = l2.w;\n"
    "    float tt = u_time * r5.z;\n"
    "    vec3  q  = p * r5.y;\n"
    "    vec3  turb = vec3(\n"
    "        sin(q.y * 1.7 + tt * 1.13 + s) + 0.5 * sin(q.z * 2.9 - tt * 0.71 + s * 1.7),\n"
    "        sin(q.z * 1.3 - tt * 0.97 + s * 2.3) + 0.5 * sin(q.x * 2.3 + tt * 1.31 + s),\n"
    "        sin(q.x * 1.9 + tt * 0.83 + s * 3.1) + 0.5 * sin(q.y * 2.7 - tt * 1.07 + s * 0.7));\n"
    "    p += turb * (r5.x * 16.0 * age01);\n"
    "    if (dot(u_reflect_plane.xyz, u_reflect_plane.xyz) > 0.5)\n"
    "        p -= u_reflect_plane.xyz * 2.0\n"
    "           * (dot(p, u_reflect_plane.xyz) - u_reflect_plane.w);\n"
    "    float radius = r_src * (0.55 + 0.45 * l0.w) * r1.z\n"
    "                 * (1.0 - r1.w * 0.5 + r1.w * l4.x);\n"
    "    radius = max(radius, 2.0) * (1.0 + r3.w * 0.35 * age01);\n"
    /* Keep the WHOLE sphere on the live side of the painted face: a sphere
     * half-buried in the floor is invisible march work below and a hard clip
     * line above.  The lift also parts a wall jet from its own wall. */
    "    float above = dot(p - l0.xyz, l2.xyz) + 2.0;\n"
    "    p += l2.xyz * max(0.0, radius - above);\n"
    /* Fade in quickly, dissipate over the tail; exactly zero at both ends so a
     * lobe never pops when its cycle wraps. */
    "    float fade_in  = smoothstep(0.0, 0.18, age01);\n"
    "    float fade_out = 1.0 - smoothstep(1.0 - 0.55 / max(r4.z, 0.1), 1.0, age01);\n"
    /* A lobe that has out-travelled its plume DISSOLVES instead of hovering at
     * the top for the rest of a long lifetime — the hovering is what made the
     * lifetime slider look like nonsense. */
    "    float lim = min(r2.z, max(l1.w, 1.0));\n"
    "    float top_fade = 1.0 - smoothstep(1.0, 1.35, (r3.x * age) / lim);\n"
    /* a_lobe.y is the LOD fade: the coverage budget retires the TAIL of each
     * region's stable prefix smoothly, so moving the camera can never pop a
     * lobe in or out in one frame. */
    "    v_alpha  = r0.w * fade_in * fade_out * top_fade * a_lobe.y * u_draw_alpha;\n"
    "    v_color  = r0.xyz * r1.x;\n"
    "    v_center = p;\n"
    "    v_radius = radius;\n"
    "    v_shape  = vec4(r1.y, r2.y, r5.y, r4.w);\n"
    "    v_motion = vec4(r5.x, r5.z, s, age01);\n"
    /* Camera-facing billboard sized to the analytic volume.  The quad is only a
     * conservative bound for the ray march; nothing about it is visible. */
    "    vec3 right = vec3(u_view[0][0], u_view[1][0], u_view[2][0]);\n"
    "    vec3 upv   = vec3(u_view[0][1], u_view[1][1], u_view[2][1]);\n"
    "    vec3 world = p + (right * a_corner.x + upv * a_corner.y) * radius * 1.35;\n"
    /* Pull the billboard to the NEAR face of the sphere.  At the lobe centre
     * the quad plane sliced through world geometry and the depth test cut the
     * volume with a hard straight edge — the "обрез" the PO filmed when the
     * source width pushed lobes against walls and ledges. */
    "    float dcam = distance(p, u_cam);\n"
    "    bool inside = dcam < radius * 1.02;\n"
    "    if (inside) {\n"
    /* A billboard centred on/behind the eye cannot bound the analytic sphere:
     * it crosses the near plane and the volume disappears precisely when the
     * player enters it.  While inside, place the same four vertices on a small
     * full-frustum plane.  The fragment shader still ray-marches the same
     * sphere from t=0, so this is a conservative bound, not a second effect. */
    "        vec3 forward = -vec3(u_view[0][2], u_view[1][2], u_view[2][2]);\n"
    "        float plane_d = 4.0;\n"
    "        world = u_cam + forward * plane_d\n"
    "              + right * a_corner.x * plane_d / max(abs(u_proj[0][0]), 0.001) * 1.04\n"
    "              + upv   * a_corner.y * plane_d / max(abs(u_proj[1][1]), 0.001) * 1.04;\n"
    "    } else {\n"
    "        float pull_d = clamp(min(radius, dcam - 4.0), 0.0, radius);\n"
    "        world -= (p - u_cam) / max(dcam, 0.001) * pull_d;\n"
    "    }\n"
    "    v_world = world;\n"
    /* Cost is AREA x STEPS.  Small lobes get few steps because there is little
     * to integrate; screen-filling ones get few because their volume is
     * low-frequency at that scale and each extra step costs a full screen of
     * samples. */
    "    float r_px = radius * u_march.y / max(distance(p, u_cam), 1.0);\n"
    "    float grow = clamp(r_px / 96.0, 0.22, 1.0);\n"
    "    float pull = clamp(260.0 / max(r_px, 1.0), 0.30, 1.0);\n"
    "    v_steps = clamp(u_march.x * grow * pull, 3.0, u_march.x);\n"
    "    gl_Position = u_proj * (u_view * vec4(world, 1.0));\n"
    "}\n";

static const char sv_pass_fs[] =
    "in vec3  v_center;\n"
    "in float v_radius;\n"
    "in vec3  v_color;\n"
    "in float v_alpha;\n"
    "in vec4  v_shape;\n"
    "in vec4  v_motion;\n"
    "in vec3  v_world;\n"
    "in float v_steps;\n"
    "uniform vec3      u_cam;\n"
    "uniform float     u_time;\n"
    "uniform sampler3D u_noise;\n"
    "uniform vec4      u_light_dir;\n"   /* xyz dir toward the key light, w on */
    "uniform vec4      u_light_col;\n"   /* rgb, w = ambient level */
    "uniform vec4      u_fog_color;\n"
    "uniform float     u_fog_on;\n"
    "uniform float     u_debug;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "float vol_noise(vec3 p, float seed) {\n"
    /* Three tileable octaves plus a seed-dependent rotation: this is what turns
     * the analytic ellipsoid into a turbulent body instead of a visible sphere. */
    "    float c = cos(seed), s = sin(seed);\n"
    "    mat3 rot = mat3(c, -s, 0.0, s, c, 0.0, 0.0, 0.0, 1.0);\n"
    "    vec3 q = rot * p;\n"
    "    float n  = texture(u_noise, q).r * 0.55;\n"
    "    n += texture(u_noise, q * 2.03 + vec3(0.31, 0.17, 0.53)).g * 0.28;\n"
    "    n += texture(u_noise, q * 4.11 - vec3(0.11, 0.71, 0.23)).b * 0.17;\n"
    "    return n;\n"
    "}\n"
    "float vol_density(vec3 p, float seed, float drift) {\n"
    "    vec3 local = (p - v_center) / max(v_radius, 0.001);\n"
    "    float r2 = dot(local, local);\n"
    "    if (r2 >= 1.0) return 0.0;\n"
    /* The analytic ellipsoid is only a BOUND.  What decides where the volume
     * exists is the noise field: the radial term is folded INTO the carve
     * threshold, so the visible silhouette is torn and wispy and never the
     * sphere. */
    "    float body = 1.0 - r2;\n"
    "    body *= body;\n"
    /* LOBE-LOCAL noise coordinates.  Sampling in world space meant the noise
     * stayed at a fixed world size while the size slider grew the ellipsoid —
     * so "size" changed the SHAPE instead of scaling it (the PO: «это не
     * размер, это какие-то формы фигур»).  In local space the whole body
     * scales as one; the turbulence-scale slider owns the internal detail. */
    "    vec3 q = local * (v_shape.z * 55.0)\n"
    "           + vec3(seed * 11.7, seed * 5.3, drift);\n"
    "    float n = vol_noise(q, seed);\n"
    /* Softer edges push the threshold down, so `edge softness` widens the
     * transition band instead of scaling a fixed shape. */
    "    float band = mix(0.10, 0.42, v_shape.y);\n"
    "    float carve = smoothstep(0.52 - band, 0.52 + band, n * 0.75 + body * 0.75);\n"
    "    return body * carve * v_shape.x;\n"
    "}\n"
    "void main() {\n"
    "    vec3 rd = normalize(v_world - u_cam);\n"
    "    vec3 oc = u_cam - v_center;\n"
    "    float b = dot(oc, rd);\n"
    "    float c = dot(oc, oc) - v_radius * v_radius;\n"
    "    float h = b * b - c;\n"
    "    if (h <= 0.0) discard;\n"
    "    h = sqrt(h);\n"
    "    float t0 = max(-b - h, 0.0);\n"
    "    float t1 = -b + h;\n"
    "    if (t1 <= t0) discard;\n"

    "    int steps = int(clamp(v_steps, 3.0, 24.0));\n"
    "    float dt = (t1 - t0) / float(steps);\n"
    "    float drift = u_time * v_motion.y * 0.15;\n"
    "    float transmit = 1.0;\n"
    "    vec3  accum = vec3(0.0);\n"
    /* Extinction per world unit.  A single lobe must stay translucent — a body
     * is built by OVERLAP, not by one opaque puff. */
    "    float k = 0.35 / max(v_radius, 1.0);\n"
    "    for (int i = 0; i < 24; ++i) {\n"
    "        if (i >= steps) break;\n"
    "        vec3 p = u_cam + rd * (t0 + (float(i) + 0.5) * dt);\n"
    "        float d = vol_density(p, v_motion.z, drift);\n"
    "        if (d <= 0.001) continue;\n"
    /* Density-gradient lighting: one forward sample toward the key light gives
     * real internal extinction and a lit rim without a shadow map. */
    "        float lit = 1.0;\n"
    "        if (u_light_dir.w > 0.5) {\n"
    "            float ahead = vol_density(p + u_light_dir.xyz * (v_radius * 0.55),\n"
    "                                      v_motion.z, drift);\n"
    "            lit = exp(-ahead * v_radius * 0.9 * k);\n"
    "        }\n"
    "        vec3 lightcol = min(u_light_col.rgb, vec3(1.0));\n"
    "        float amb = clamp(u_light_col.w, 0.0, 1.0);\n"
    /* Ambient floor plus a directional term, both bounded: steam catches light,
     * it does not emit it, and a blown-out white body reads as a sprite. */
    "        vec3 shaded = v_color * clamp(vec3(amb) + lightcol * lit\n"
    "                                      * clamp(v_shape.w, 0.0, 1.5) * 0.55,\n"
    "                                      vec3(0.0), vec3(1.25));\n"
    "        float a = 1.0 - exp(-d * dt * k);\n"
    "        accum += shaded * a * transmit;\n"
    "        transmit *= 1.0 - a;\n"
    "        if (transmit < 0.04) break;\n"
    "    }\n"
    "    float raw_alpha = (1.0 - transmit) * v_alpha;\n"
    "    float alpha = raw_alpha;\n"
    "    if (alpha <= 0.002) discard;\n"
    /* PREMULTIPLIED means the colour carries the opacity too.  Scaling only
     * the alpha left the colour at full strength, so the opacity slider washed
     * the volume instead of fading it. */
    "    accum *= v_alpha;\n"
    "    if (u_fog_on > 0.5) {\n"
    "        float fd = gl_FragCoord.z / gl_FragCoord.w;\n"
    "        float dd = u_fog_color.a * fd;\n"
    "        float fog = 1.0 - exp(-(dd * dd));\n"
    "        accum = mix(accum, u_fog_color.rgb * alpha, fog);\n"
    "    }\n"
    "    if (u_debug > 0.5) accum = mix(accum, vec3(alpha, 0.2, 1.0 - alpha) * alpha, 0.5);\n"
    /* Premultiplied output; the pass blends with GL_ONE / ONE_MINUS_SRC_ALPHA. */
    "    o_color = vec4(accum, alpha);\n"
    "}\n";

/* ===================================================================== */
/* Module state                                                          */
/* ===================================================================== */

/* STRUCTURAL only: anchors and per-lobe randomness.  Every slider-editable
 * value lives in the region-params texture instead, so a scalar edit never
 * touches this record or the candidate set. */
typedef struct {
    float origin[3], rand_radius;   /* base position; radius randomness 0..1 */
    float dir[3],    free_dist;     /* mode base dir; traced free distance   */
    float normal[3], seed;          /* face normal; turbulence phase seed    */
    float offset[3], phase;         /* in-plane jitter dir; life phase 0..1  */
    float rand_size, region, jr, mixed; /* size rand; region row; jitter rand;
                                         * 1 when buoyancy applies (Mixed)   */
} sv_lobe_t;                                    /* 5 RGBA32F texels */

/* CPU-only source envelope.  It is never uploaded and never changes candidate
 * order/population.  `test_stamp/state` memoize the conservative projection
 * once per mirror plane so thousands of lobes sharing a source pay O(1). */
typedef struct {
    vec3_t mins, maxs;
    bool valid;
    bool sky_exit;                    /* immutable authored physical-sky exit */
    int owner_region;                   /* -1 unclaimed, -2 overlap => fail-open */
    unsigned test_stamp;
    unsigned char test_state;           /* 1 keep/uncertain, 2 proven outside */
} sv_capture_source_t;

/* A region is a VOLUME above many faces, so one sampled cluster is the wrong
 * PVS key (Codex BLOCK-1, 2026-08-16): probe points along the face normal do
 * not follow UP/MIXED emission, drift, spread or turbulence, and discrete
 * samples can skip interior leaves.  The membership therefore derives from
 * the CONSERVATIVE LIVE REGION AABB — the client computes it from the real
 * emission direction and every motion term — by enumerating every BSP leaf
 * the box touches.  The enumeration carries an explicit overflow sentinel
 * (cap+1 slot); an incomplete set FAILS OPEN and skips the PVS test, which
 * can only over-draw, never vanish.  The set is cached and rebuilt whenever
 * the live bounds move (scalar slider edits included). */
#define SV_REGION_CLUSTERS 16
#define SV_REGION_AREAS 8
#define SV_REGION_PVS_LEAFS 64

typedef struct {
    int   first_lobe, num_lobes;
    float mins[3], maxs[3];
    float capture_mins[3], capture_maxs[3];
    int   clusters[SV_REGION_CLUSTERS];
    int   num_clusters;
    int   areas[SV_REGION_AREAS];    /* conservative BSP-area set, same walk */
    int   num_areas;                 /* 0 = incomplete: skip area rejection */
    float pvs_mins[3], pvs_maxs[3];  /* bounds the cluster set was built for */
    bool  pvs_cached;
    int   area;
    int   snap_index;       /* row in the published snapshot / params texture */
    float center[3], radius;
    bool  capture_bounds_valid; /* conservative full-animation source envelope */
} sv_cand_region_t;

static r_avfx_surface_volumes_t s_snap;
static bool                     s_have_snap;
/* Renderer-owned committed snapshot.  Client pointers may be retired as soon
 * as a newer structural generation is published, so a failed GPU staging pass
 * must never use them to draw the previous generation. */
static r_avfx_surface_volumes_t s_resident_snap;
static r_avfx_sv_region_t      *s_resident_regions;
static bool                     s_have_resident;

static GLuint s_program, s_vao, s_quad_vbo, s_index_vbo, s_noise_tex, s_lobe_tex;
static GLuint s_region_tex;             /* live per-region scalar rows */
static uint32_t s_res_params;           /* params generation the rows match */
static int    s_from_binary, s_failed, s_supported;
static int    s_noise_dim;
static int    s_lobe_tex_h;
static GLsizeiptr s_index_vbo_bytes;
/* The resident instance store is never reallocated after publication.  Draws
 * append into it for the current renderer frame and move the VAO attribute
 * offset to their slice.  A wrap is GL-command ordered (and may stall), so it
 * is still correct without replacing the acknowledged resident data store. */

static GLint s_loc_proj, s_loc_view, s_loc_cam, s_loc_time, s_loc_lobes;
static GLint s_loc_lobe_tex, s_loc_noise, s_loc_steps, s_loc_march;
static GLint s_loc_regions;
static GLint s_loc_light_dir, s_loc_light_col, s_loc_fog_color, s_loc_fog_on;
static GLint s_loc_debug, s_loc_reflect_plane, s_loc_draw_alpha;

enum {
    SV_DRAW_DIRECT = 0,
    SV_DRAW_RECEIVER,
    SV_DRAW_CAPTURE,
    SV_DRAW_SKY,
    SV_DRAW_WORLD,
    SV_DRAW_CAPTURE_SKY,
    SV_DRAW_CAPTURE_WORLD
};
static int   s_draw_mode;
static vec4_t s_draw_reflect_plane;
static vec3_t s_draw_reflect_vieworg;
static float s_draw_alpha = 1.0f;
static bool  s_draw_capture_scissor_valid;
static GLint s_draw_capture_scissor[4];
static int   s_draw_capture_width, s_draw_capture_height;
static mat4_t s_draw_capture_proj, s_draw_capture_view;
static unsigned s_draw_capture_source_stamp;
static unsigned s_secondary_frame = ~0u;
static unsigned s_secondary_draws, s_secondary_steps, s_secondary_lobes;
static unsigned s_capture_scissor_tests;
static int      s_cull_scissor, s_cull_capture_clip;
static unsigned s_capture_candidate_lobes, s_capture_submitted_lobes;
static unsigned s_capture_source_tests, s_capture_source_rejects;
static unsigned s_capture_lobes_rejected, s_capture_empty_draws;

/* The early and late halves must consume byte-for-byte the same selected lobe
 * stream with ONE selection and ONE upload.  The resident VBO therefore owns
 * three fixed, non-overlapping lanes: a direct pair, the currently sequential
 * mirror-capture pair, and all ordinary secondary/warm draws.  A late half only
 * re-points the VAO at its protected lane; intervening captures can never
 * overwrite the pending direct pair. */
enum { SV_STREAM_DIRECT = 0, SV_STREAM_CAPTURE, SV_STREAM_SECONDARY,
       SV_STREAM_LANES };
static bool s_draw_use_preuploaded;
static int s_draw_preuploaded_count, s_draw_preuploaded_lane;
static int s_draw_preuploaded_first_instance;
static bool s_draw_submitted_this_call;
static int s_draw_submitted_count;
static int s_draw_submitted_first_instance;

typedef struct {
    bool pending;
    unsigned drawframe;
    uint32_t generation, identity, params;
    const void *world;
    int count;
} sv_direct_split_ticket_t;

typedef struct {
    unsigned drawframe;
    uint32_t generation, identity, params;
    const void *world;
    int count;
    int first_instance;               /* exact protected CAPTURE-arena slice */
    bool scissor_valid;
    GLint scissor[4];
    int width, height;
    mat4_t proj, view;
    vec3_t vieworg;
} sv_capture_split_ticket_t;

static sv_direct_split_ticket_t s_direct_split;
static sv_capture_split_ticket_t s_capture_split;
/* Preserve the pre-sky renderer's advancing upload discipline inside the
 * protected CAPTURE arena.  Reusing byte zero for every reflected plane makes
 * ANGLE/D3D11 wait for the preceding draw that still reads that range.  A pair
 * owns one fresh GL-ordered slice; its late half binds that exact slice without
 * selecting or uploading again.  Wrap remains ordered and correct, just like
 * the original resident stream. */
static unsigned s_capture_stream_frame = ~0u;
static int s_capture_stream_cursor;
static unsigned s_direct_sky_drawframe = ~0u;
static bool s_capture_sky_pending;
static int s_sky_exit_sources;
static bool s_has_sky_exit;
static unsigned s_direct_sky_draws, s_direct_world_draws;
static unsigned s_mirror_sky_draws, s_mirror_world_draws;
static unsigned s_sky_pair_mismatches;
static unsigned s_direct_split_selections, s_direct_split_uploads;
static unsigned s_mirror_split_selections, s_mirror_split_uploads;
/* Per-gate refusal counters for BOTH sky halves: a zero pair (`d=0/0`) must
 * name the gate that refused, not leave it to be guessed (PO 2026-08-15: the
 * probe read 0/0 and the deploy went ahead anyway). */
static unsigned s_sky_gate_calls, s_sky_gate_wanted, s_sky_gate_target,
                s_sky_gate_alive, s_sky_gate_fwdvis, s_sky_gate_nosubmit;
static unsigned s_msky_gate_calls, s_msky_gate_wanted, s_msky_gate_target,
                s_msky_gate_alive, s_msky_gate_nosubmit;

static sv_lobe_t        *s_lobes;
static uint32_t         *s_lobe_sources;
static sv_capture_source_t *s_capture_sources;
static int               s_num_capture_sources;
static int               s_num_lobes;
static sv_cand_region_t *s_cands;
static int               s_num_cands;
static uint32_t          s_res_generation;    /* snapshot generation resident */
static int               s_built_cap;         /* candidate cap the build used */
static uint32_t          s_res_identity;
static const void       *s_res_world;
static uint32_t          s_build_fail_generation, s_build_fail_identity;
static int               s_build_fail_cap;
static int               s_build_fail_quality;
static const void       *s_build_fail_world;
static uint32_t          s_params_fail_generation, s_params_fail_identity;
static uint32_t          s_params_fail_params;
static const void       *s_params_fail_world;
static const char       *s_params_fail_reason;

/* A dynamic upload failure is local to one pass/frame.  Keep the committed
 * resident bundle, never draw the now-undefined instance stream, and report a
 * particular error at most once for that resident identity. */
static uint32_t          s_draw_report_generation, s_draw_report_identity;
static const void       *s_draw_report_world;
static const char       *s_draw_report_reason;
static const char       *s_draw_fail_reason;

static float            *s_index_scratch;   /* lobe index, whole-region LOD fade */
static int               s_index_cap;
static GLuint            s_quad_ebo;

/* Latched failure by EXACT identity: one error, zero per-frame retry. */
static bool     s_prep_latched;
static uint32_t s_prep_latched_generation;
static uint32_t s_prep_latched_identity;
static const void *s_prep_latched_world;
static const char *s_fail_reason;
static unsigned s_prepare_requests, s_prepares_run, s_retries_blocked;

/* Observed per-frame counters (Diagnostic = observed work). */
static int      s_last_visible_regions, s_last_visible_lobes, s_last_draws;
static int      s_last_starved_regions;   /* eligible but take==0 this frame */
/* Cumulative OBSERVED work for the current resident generation.  A "last
 * frame" number is not evidence on its own: a console, a loading plaque or a
 * menu frame can be the last one, and the honest question is whether this pass
 * has actually put lobes on screen since the generation became resident. */
static unsigned s_frames_drawn;
static int      s_peak_visible_lobes;
static int      s_last_region_draw[SV_REGION_TEX_H];
static float    s_last_region_optical[SV_REGION_TEX_H];
static float    s_last_region_lod_fade[SV_REGION_TEX_H];
/* The first DIRECT allocation after a structural generation becomes drawable.
 * Retain it until the next build: querying later must expose both the transient
 * first-frame decision and the settled/latest decision without changing either. */
static bool     s_first_direct_captured;
static int      s_first_region_draw[SV_REGION_TEX_H];
static float    s_first_region_optical[SV_REGION_TEX_H];
static float    s_first_region_lod_fade[SV_REGION_TEX_H];
/* Why a candidate region did NOT contribute this frame.  Without these the
 * only observable is "0 visible", which names no link; the one link that is
 * never instrumented is the one that turns out to be broken. */
static int      s_cull_frustum, s_cull_pvs, s_cull_area, s_cull_budget;
static float    s_last_projected_px;
static unsigned s_last_upload_bytes, s_last_cpu_us, s_last_gpu_us;

/* Async GPU timing ring: created only once the pass actually draws, harvested
 * without ever blocking. */
static GLuint   s_timer_q[SV_TIMER_RING];
static bool     s_timer_busy[SV_TIMER_RING];
static int      s_timer_head;
static unsigned s_timer_results;      /* completed GPU timings, ever */

static visrow_t s_vis;
static int      s_vis_frame = -1;
static int      s_vis_cluster = -2;

/* ===================================================================== */
/* Small helpers                                                         */
/* ===================================================================== */

static float sv_clampf_(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static bool sv_draw_is_capture_(void)
{
    return s_draw_mode == SV_DRAW_CAPTURE
        || s_draw_mode == SV_DRAW_CAPTURE_SKY
        || s_draw_mode == SV_DRAW_CAPTURE_WORLD;
}

static bool sv_draw_is_direct_selection_(void)
{
    return s_draw_mode == SV_DRAW_DIRECT || s_draw_mode == SV_DRAW_SKY;
}

static bool sv_draw_is_direct_(void)
{
    return s_draw_mode == SV_DRAW_DIRECT || s_draw_mode == SV_DRAW_SKY
        || s_draw_mode == SV_DRAW_WORLD;
}

static bool sv_draw_uses_split_stencil_(void)
{
    return s_draw_mode == SV_DRAW_SKY || s_draw_mode == SV_DRAW_WORLD
        || s_draw_mode == SV_DRAW_CAPTURE_SKY
        || s_draw_mode == SV_DRAW_CAPTURE_WORLD;
}

static void sv_draw_call_finish_(int entry_mode)
{
    s_draw_mode = entry_mode;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;
}

static bool sv_split_identity_matches_(unsigned drawframe,
                                       uint32_t generation,
                                       uint32_t identity,
                                       uint32_t params,
                                       const void *world, int count)
{
    return drawframe == glr.drawframe
        && generation == s_res_generation
        && identity == s_res_identity
        && params == s_res_params
        && world == s_res_world
        && world == gl_static.world.cache
        && count > 0 && count <= s_index_cap;
}

static bool sv_scissor_equal_(bool valid_a, const GLint a[4],
                               bool valid_b, const GLint b[4])
{
    if (valid_a != valid_b)
        return false;
    return !valid_a || !memcmp(a, b, sizeof(GLint) * 4);
}

static void sv_clear_gl_errors_(void)
{
    /* Bound the drain for a broken driver; errors are sticky but finite on the
     * supported WGL/ANGLE paths. */
    for (int i = 0; i < 32 && qglGetError() != GL_NO_ERROR; i++) {}
}

static bool sv_gl_transaction_ok_(void)
{
    bool ok = true;
    for (int i = 0; i < 32; i++) {
        GLenum err = qglGetError();
        if (err == GL_NO_ERROR)
            break;
        ok = false;
    }
    return ok;
}

static void sv_draw_upload_failed_(const char *reason)
{
    bool already_reported = s_draw_report_generation == s_res_generation
                         && s_draw_report_identity == s_res_identity
                         && s_draw_report_world == s_res_world
                         && s_draw_report_reason
                         && !strcmp(s_draw_report_reason, reason);

    s_draw_fail_reason = reason;
    if (already_reported)
        return;
    s_draw_report_generation = s_res_generation;
    s_draw_report_identity = s_res_identity;
    s_draw_report_world = s_res_world;
    s_draw_report_reason = reason;
    Com_SubsystemPrintf(PRINT_ERROR, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "draw skipped: %s\n", reason);
}

static void sv_draw_upload_succeeded_(void)
{
    /* Keep the report key latched so an intermittent driver fault cannot flood
     * the console; only the live failure state is cleared after recovery. */
    s_draw_fail_reason = NULL;
}

static void sv_reflect_point_(const vec3_t normal, float dist,
                              const vec3_t in, vec3_t out)
{
    float d = DotProduct(in, normal) - dist;
    VectorMA(in, -2.0f * d, normal, out);
}

static void sv_reflect_bounds_(const vec3_t in_mins, const vec3_t in_maxs,
                               const vec3_t normal, float dist,
                               vec3_t out_bounds[2])
{
    ClearBounds(out_bounds[0], out_bounds[1]);
    for (int mask = 0; mask < 8; mask++) {
        vec3_t corner, reflected;
        for (int axis = 0; axis < 3; axis++)
            corner[axis] = (mask & (1 << axis))
                         ? in_maxs[axis] : in_mins[axis];
        sv_reflect_point_(normal, dist, corner, reflected);
        AddPointToBounds(reflected, out_bounds[0], out_bounds[1]);
    }
}

static void sv_secondary_begin_frame_(void)
{
    if (s_secondary_frame != glr.drawframe) {
        s_secondary_frame = glr.drawframe;
        s_secondary_draws = 0;
        s_secondary_steps = 0;
        s_secondary_lobes = 0;
        s_capture_scissor_tests = 0;
        s_cull_scissor = 0;
        s_cull_capture_clip = 0;
        s_capture_candidate_lobes = 0;
        s_capture_submitted_lobes = 0;
        s_capture_source_tests = 0;
        s_capture_source_rejects = 0;
        s_capture_lobes_rejected = 0;
        s_capture_empty_draws = 0;
    }
}

static uint32_t sv_hash_(uint32_t h, uint32_t v)
{
    h ^= v + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
}

static float sv_rand01_(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return (float)((*state >> 8) & 0xffffffu) / 16777216.0f;
}

static int sv_quality_steps_(int quality)
{
    switch (quality) {
    case 0:  return 5;
    case 1:  return 8;
    case 2:  return 12;
    default: return 18;
    }
}

/* ===================================================================== */
/* Program                                                               */
/* ===================================================================== */

static GLuint sv_compile_(GLenum stage, const char *body)
{
    const char *hdr = gl_config.ver_es
        ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
          "precision highp sampler3D;\n"
        : "#version 330 core\n";
    char src[32768];
    int n = Q_snprintf(src, sizeof(src), "%s%s", hdr, body);
    if (n < 0 || (size_t)n >= sizeof(src)) {
        Com_EPrintf("AVFX surface volumes shader source truncated (%d/%u)\n",
                    n, (unsigned)sizeof(src));
        return 0;
    }
    GLuint sh = qglCreateShader(stage);
    if (!sh)
        return 0;
    const char *srcs[] = { src };
    qglShaderSource(sh, 1, srcs, NULL);
    qglCompileShader(sh);
    GLint status = 0;
    qglGetShaderiv(sh, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[1024] = { 0 };
        qglGetShaderInfoLog(sh, sizeof(log), NULL, log);
        Com_EPrintf("AVFX surface volumes %s compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(sh);
        return 0;
    }
    return sh;
}

static void sv_cache_locations_(GLuint p)
{
    s_loc_proj      = qglGetUniformLocation(p, "u_proj");
    s_loc_view      = qglGetUniformLocation(p, "u_view");
    s_loc_cam       = qglGetUniformLocation(p, "u_cam");
    s_loc_time      = qglGetUniformLocation(p, "u_time");
    s_loc_lobes     = qglGetUniformLocation(p, "u_lobes");
    s_loc_lobe_tex  = qglGetUniformLocation(p, "u_lobe_tex");
    s_loc_noise     = qglGetUniformLocation(p, "u_noise");
    s_loc_steps     = qglGetUniformLocation(p, "u_steps");
    s_loc_march     = qglGetUniformLocation(p, "u_march");
    s_loc_regions   = qglGetUniformLocation(p, "u_regions");
    s_loc_light_dir = qglGetUniformLocation(p, "u_light_dir");
    s_loc_light_col = qglGetUniformLocation(p, "u_light_col");
    s_loc_fog_color = qglGetUniformLocation(p, "u_fog_color");
    s_loc_fog_on    = qglGetUniformLocation(p, "u_fog_on");
    s_loc_debug     = qglGetUniformLocation(p, "u_debug");
    s_loc_reflect_plane = qglGetUniformLocation(p, "u_reflect_plane");
    s_loc_draw_alpha = qglGetUniformLocation(p, "u_draw_alpha");
}

static bool sv_build_program_(void)
{
    if (s_program)
        return true;
    if (s_failed)
        return false;

    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_surface_volumes",
                                           sv_pass_vs, sv_pass_fs);
    if (p) {
        s_from_binary = 1;
    } else {
        s_from_binary = 0;
        GLuint v = sv_compile_(GL_VERTEX_SHADER, sv_pass_vs);
        if (!v) { s_failed = 1; s_fail_reason = "vertex shader compile"; return false; }
        GLuint f = sv_compile_(GL_FRAGMENT_SHADER, sv_pass_fs);
        if (!f) { qglDeleteShader(v); s_failed = 1; s_fail_reason = "fragment shader compile"; return false; }
        p = qglCreateProgram();
        if (!p) {
            qglDeleteShader(v); qglDeleteShader(f);
            s_failed = 1; s_fail_reason = "program create";
            return false;
        }
        qglAttachShader(p, v);
        qglAttachShader(p, f);
        qglBindAttribLocation(p, SV_ATTR_CORNER, "a_corner");
        qglBindAttribLocation(p, SV_ATTR_LOBE,   "a_lobe");
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint linked = 0;
        qglGetProgramiv(p, GL_LINK_STATUS, &linked);
        qglDeleteShader(v);
        qglDeleteShader(f);
        if (!linked) {
            char log[1024] = { 0 };
            qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX surface volumes link failed: %s\n", log);
            qglDeleteProgram(p);
            s_failed = 1;
            s_fail_reason = "program link";
            return false;
        }
        GL_ShaderBinarySaveNamed("avfx_surface_volumes", p,
                                 sv_pass_vs, sv_pass_fs);
    }
    s_program = p;
    sv_cache_locations_(p);
    return true;
}

/* ===================================================================== */
/* Geometry + noise                                                      */
/* ===================================================================== */

static const GLfloat sv_quad_corners_[8] = {
    -1.0f, -1.0f,  1.0f, -1.0f,  1.0f, 1.0f,  -1.0f, 1.0f
};
static const GLushort sv_quad_indices_[6] = { 0, 1, 2, 0, 2, 3 };

static void sv_delete_instance_stream_(GLuint *vao, GLuint *vbo)
{
    if (vao && *vao) {
        qglDeleteVertexArrays(1, vao);
        *vao = 0;
    }
    if (vbo && *vbo) {
        qglDeleteBuffers(1, vbo);
        *vbo = 0;
    }
}

/* Create an instance stream completely beside the live one.  The new VAO is
 * important: changing the live VAO's attribute binding before the VBO
 * allocation is known-good would make an otherwise recoverable GL failure
 * destroy the old draw path. */
static bool sv_create_instance_stream_(GLuint quad_vbo, GLuint quad_ebo,
                                       int capacity, bool upload_ebo,
                                       GLuint *out_vao, GLuint *out_vbo)
{
    GLuint vao = 0, vbo = 0;
    GLsizeiptr bytes;

    if (!quad_vbo || !quad_ebo || capacity <= 0 || !out_vao || !out_vbo)
        return false;
    *out_vao = 0;
    *out_vbo = 0;
    bytes = (GLsizeiptr)capacity * 2 * (GLsizeiptr)sizeof(GLfloat);

    sv_clear_gl_errors_();
    qglGenBuffers(1, &vbo);
    qglGenVertexArrays(1, &vao);
    if (!vbo || !vao || !sv_gl_transaction_ok_()) {
        sv_delete_instance_stream_(&vao, &vbo);
        return false;
    }

    sv_clear_gl_errors_();
    qglBindVertexArray(vao);
    qglBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    qglEnableVertexAttribArray(SV_ATTR_CORNER);
    qglVertexAttribPointer(SV_ATTR_CORNER, 2, GL_FLOAT, GL_FALSE,
                           sizeof(GLfloat) * 2, NULL);
    qglVertexAttribDivisor(SV_ATTR_CORNER, 0);

    qglBindBuffer(GL_ARRAY_BUFFER, vbo);
    qglBufferData(GL_ARRAY_BUFFER, bytes, NULL, GL_DYNAMIC_DRAW);
    qglEnableVertexAttribArray(SV_ATTR_LOBE);
    qglVertexAttribPointer(SV_ATTR_LOBE, 2, GL_FLOAT, GL_FALSE,
                           sizeof(GLfloat) * 2, NULL);
    qglVertexAttribDivisor(SV_ATTR_LOBE, 1);

    /* Bound while the VAO is bound, so it is captured into it. */
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, quad_ebo);
    if (upload_ebo)
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(sv_quad_indices_),
                      sv_quad_indices_, GL_STATIC_DRAW);

    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    if (!sv_gl_transaction_ok_()) {
        sv_delete_instance_stream_(&vao, &vbo);
        return false;
    }

    *out_vao = vao;
    *out_vbo = vbo;
    return true;
}

static bool sv_build_geometry_(void)
{
    GLuint quad_vbo = 0, quad_ebo = 0, vao = 0, index_vbo = 0;

    if (s_quad_vbo && s_quad_ebo && s_vao && s_index_vbo)
        return true;

    /* Initial context geometry is itself transactional.  In particular, every
     * BufferData is checked before these names become current resources. */
    sv_clear_gl_errors_();
    qglGenBuffers(1, &quad_vbo);
    qglGenBuffers(1, &quad_ebo);
    if (!quad_vbo || !quad_ebo || !sv_gl_transaction_ok_())
        goto fail;

    sv_clear_gl_errors_();
    qglBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    qglBufferData(GL_ARRAY_BUFFER, sizeof(sv_quad_corners_), sv_quad_corners_,
                  GL_STATIC_DRAW);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    if (!sv_gl_transaction_ok_())
        goto fail;

    if (!sv_create_instance_stream_(quad_vbo, quad_ebo,
                                    SV_MAX_LOBES_HARD * SV_STREAM_LANES, true,
                                    &vao, &index_vbo))
        goto fail;

    s_quad_vbo = quad_vbo;
    s_quad_ebo = quad_ebo;
    s_vao = vao;
    s_index_vbo = index_vbo;
    s_index_vbo_bytes = (GLsizeiptr)SV_MAX_LOBES_HARD
                      * SV_STREAM_LANES * 2
                      * (GLsizeiptr)sizeof(GLfloat);
    return true;

fail:
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    sv_delete_instance_stream_(&vao, &index_vbo);
    if (quad_vbo)
        qglDeleteBuffers(1, &quad_vbo);
    if (quad_ebo)
        qglDeleteBuffers(1, &quad_ebo);
    return false;
}

/* The INDEPENDENT volume-noise owner (§4 of the contract): one small tileable
 * RGBA8 volume, generated only when a valid Surface Volume generation is
 * active.  It has no cloud-cvar dependency and never turns clouds on. */
static bool sv_ensure_noise_(void)
{
    int dim = SV_NOISE_DIM_DEFAULT;
    uint8_t *data;
    GLuint noise_tex = 0;

    if (s_noise_tex)
        return true;

    data = Z_Malloc((size_t)dim * dim * dim * 4);
    if (!data)
        return false;

    for (int z = 0; z < dim; z++) {
        for (int y = 0; y < dim; y++) {
            for (int x = 0; x < dim; x++) {
                uint8_t *px = data + (((size_t)z * dim + y) * dim + x) * 4;
                for (int ch = 0; ch < 4; ch++) {
                    /* Value noise on a wrapping lattice: cheap, exactly
                     * tileable and deterministic, so the volume looks identical
                     * on every backend and every launch. */
                    int period = 4 << ch;
                    if (period > dim)
                        period = dim;
                    float sum = 0.0f, amp = 0.0f, scale = 1.0f;
                    for (int oct = 0; oct < 3 && period >= 2; oct++) {
                        int cell = dim / period;
                        if (cell < 1) cell = 1;
                        int cx = (x / cell) % period;
                        int cy = (y / cell) % period;
                        int cz = (z / cell) % period;
                        uint32_t h = sv_hash_(0x9e3779b9u + (uint32_t)ch,
                                              (uint32_t)(cx * 73856093
                                                       ^ cy * 19349663
                                                       ^ cz * 83492791));
                        float fx = (float)(x % cell) / (float)cell;
                        float fy = (float)(y % cell) / (float)cell;
                        float fz = (float)(z % cell) / (float)cell;
                        float w = (0.5f - 0.5f * cosf(fx * (float)M_PI))
                                * (0.5f - 0.5f * cosf(fy * (float)M_PI))
                                * (0.5f - 0.5f * cosf(fz * (float)M_PI));
                        sum += scale * ((float)((h >> 8) & 0xffu) / 255.0f)
                             * (0.35f + 0.65f * w);
                        amp += scale;
                        scale *= 0.5f;
                        period *= 2;
                        if (period > dim) break;
                    }
                    float v = amp > 0.0f ? sum / amp : 0.5f;
                    px[ch] = (uint8_t)(sv_clampf_(v, 0.0f, 1.0f) * 255.0f);
                }
            }
        }
    }

    /* Keep the global name unpublished until creation, storage and sampling
     * state have all succeeded.  A failed upload therefore leaves preparation
     * incomplete and retryable instead of advertising a partial texture. */
    sv_clear_gl_errors_();
    qglGenTextures(1, &noise_tex);
    bool texture_name_ok = sv_gl_transaction_ok_();
    if (!noise_tex || !texture_name_ok) {
        if (noise_tex)
            qglDeleteTextures(1, &noise_tex);
        Z_Free(data);
        return false;
    }

    sv_clear_gl_errors_();
    qglActiveTexture(GL_TEXTURE0);
    qglBindTexture(GL_TEXTURE_3D, noise_tex);
    qglTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, dim, dim, dim, 0,
                  GL_RGBA, GL_UNSIGNED_BYTE, data);
    qglTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    qglTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    qglTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_REPEAT);
    qglBindTexture(GL_TEXTURE_3D, 0);
    Z_Free(data);
    if (!sv_gl_transaction_ok_()) {
        qglDeleteTextures(1, &noise_tex);
        return false;
    }

    s_noise_tex = noise_tex;
    s_noise_dim = dim;
    return true;
}

/* ===================================================================== */
/* Region params — the LIVE scalar rows                                  */
/* ===================================================================== */

/* One small RGBA32F texture, one row per region.  A slider edit re-uploads
 * rows — nothing else: no candidates, no preparation, no compile, no loading
 * screen.  That is the uniform-only contract of TZ 11.3 in texture form,
 * because per-region uniforms cannot scale to 2048 regions. */
static void sv_fill_region_row_(const r_avfx_sv_region_t *r, float rows[24])
{
    rows[0]  = r->color[0];
    rows[1]  = r->color[1];
    rows[2]  = r->color[2];
    rows[3]  = r->opacity;
    rows[4]  = r->intensity;
    rows[5]  = r->density;
    rows[6]  = r->size;
    rows[7]  = r->size_variation;
    rows[8]  = r->source_width;
    rows[9]  = r->edge_softness;
    rows[10] = r->plume_height;
    rows[11] = r->lifetime;
    rows[12] = r->rise_speed;
    rows[13] = r->normal_push;
    rows[14] = r->buoyancy_blend;
    rows[15] = r->spread;
    rows[16] = cosf(DEG2RAD(r->drift_angle)) * r->drift_speed;
    rows[17] = sinf(DEG2RAD(r->drift_angle)) * r->drift_speed;
    rows[18] = r->dissipation;
    rows[19] = r->lighting_response;
    rows[20] = r->turbulence_amount;
    rows[21] = r->turbulence_scale;
    rows[22] = r->turbulence_speed;
    rows[23] = 0.0f;
}

/* Build a complete params texture beside the resident one.  Even scalar edits
 * swap only after the entire replacement uploads successfully, so a driver
 * error cannot leave half the old regions using new values. */
static bool sv_create_region_params_(const r_avfx_surface_volumes_t *snap,
                                     GLuint *out_tex)
{
    GLuint tex = 0;
    int count = snap ? snap->num_regions : 0;

    if (!out_tex)
        return false;
    *out_tex = 0;
    if (count > SV_REGION_TEX_H)
        count = SV_REGION_TEX_H;

    sv_clear_gl_errors_();
    qglGenTextures(1, &tex);
    if (!tex)
        return false;
    qglActiveTexture(GL_TEXTURE0);
    qglBindTexture(GL_TEXTURE_2D, tex);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, SV_REGION_TEXELS,
                  SV_REGION_TEX_H, 0, GL_RGBA, GL_FLOAT, NULL);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (snap && snap->regions) {
        float rows[SV_REGION_TEXELS * 4];
        for (int i = 0; i < count; i++) {
            sv_fill_region_row_(&snap->regions[i], rows);
            qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, i,
                             SV_REGION_TEXELS, 1, GL_RGBA, GL_FLOAT, rows);
        }
    }
    qglBindTexture(GL_TEXTURE_2D, 0);
    if (!sv_gl_transaction_ok_()) {
        qglDeleteTextures(1, &tex);
        return false;
    }
    *out_tex = tex;
    return true;
}

static bool sv_ensure_region_params_(void)
{
    if (s_region_tex)
        return true;
    return sv_create_region_params_(NULL, &s_region_tex);
}

static bool sv_replace_region_params_(const r_avfx_surface_volumes_t *snap)
{
    GLuint tex = 0;
    if (!snap || !sv_create_region_params_(snap, &tex))
        return false;
    if (s_region_tex)
        qglDeleteTextures(1, &s_region_tex);
    s_region_tex = tex;
    s_res_params = snap->params_generation;
    return true;
}

/* ===================================================================== */
/* Candidate generation                                                  */
/* ===================================================================== */

static void sv_free_candidates_(void)
{
    if (s_lobes) free(s_lobes);
    if (s_lobe_sources) free(s_lobe_sources);
    if (s_capture_sources) free(s_capture_sources);
    if (s_cands) free(s_cands);
    if (s_resident_regions) free(s_resident_regions);
    if (s_index_scratch) free(s_index_scratch);
    s_lobes = NULL;
    s_lobe_sources = NULL;
    s_capture_sources = NULL;
    s_num_capture_sources = 0;
    s_cands = NULL;
    s_resident_regions = NULL;
    s_index_scratch = NULL;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;
    memset(&s_direct_split, 0, sizeof(s_direct_split));
    memset(&s_capture_split, 0, sizeof(s_capture_split));
    s_capture_stream_frame = ~0u;
    s_capture_stream_cursor = 0;
    s_direct_sky_drawframe = ~0u;
    s_capture_sky_pending = false;
    s_sky_exit_sources = 0;
    s_has_sky_exit = false;
    s_direct_sky_draws = s_direct_world_draws = 0;
    s_mirror_sky_draws = s_mirror_world_draws = 0;
    s_direct_split_selections = s_direct_split_uploads = 0;
    s_mirror_split_selections = s_mirror_split_uploads = 0;
    s_sky_pair_mismatches = 0;
    s_index_cap = 0;
    memset(&s_resident_snap, 0, sizeof(s_resident_snap));
    s_have_resident = false;
    s_num_lobes = 0;
    s_num_cands = 0;
    if (s_lobe_tex) {
        qglDeleteTextures(1, &s_lobe_tex);
        s_lobe_tex = 0;
    }
    s_res_generation = 0;
    s_res_identity = 0;
    s_res_world = NULL;
    s_build_fail_generation = 0;
    s_build_fail_identity = 0;
    s_build_fail_cap = 0;
    s_build_fail_quality = 0;
    s_build_fail_world = NULL;
    s_params_fail_generation = 0;
    s_params_fail_identity = 0;
    s_params_fail_params = 0;
    s_params_fail_world = NULL;
    s_params_fail_reason = NULL;
    s_draw_report_generation = 0;
    s_draw_report_identity = 0;
    s_draw_report_world = NULL;
    s_draw_report_reason = NULL;
    s_draw_fail_reason = NULL;
}

/* Deterministic population.  Lobes are ordered by a stable importance rank
 * inside each region, so LOD is a PREFIX of the region's run and a moving
 * camera cannot make lobes sparkle in and out. */
/* Candidate population per quality tier.  Build-time and PER REGION: the
 * deterministic sequence is constant for its generation and never divided by
 * other shapes.  Draw chooses a view-local prefix from the per-shape density
 * control; this preserves the whole spatial/lifetime distribution while
 * keeping the accepted screen-space cost. */
static int sv_quality_cap_(int quality)
{
    switch (quality) {
    case 0:  return 500;
    case 1:  return 900;
    case 2:  return 1400;
    default: return SV_MAX_LOBES_HARD;
    }
}

static bool sv_candidate_build_failed_(const char *reason, int cap)
{
    s_fail_reason = reason;
    s_build_fail_generation = s_snap.generation;
    s_build_fail_identity = s_snap.identity_key;
    s_build_fail_cap = cap;
    s_build_fail_quality = s_snap.quality;
    s_build_fail_world = gl_static.world.cache;
    return false;
}

int R_AvfxSurfaceVolumes_MaxIndependentRegions(int quality, int max_lobes)
{
    size_t total_cap = SV_MAX_LOBES_TOTAL;
    int per_region = max_lobes;
    int qcap = sv_quality_cap_(quality);

    if (per_region > qcap) per_region = qcap;
    if (per_region < 64) per_region = 64;
    if (per_region > SV_MAX_LOBES_HARD) per_region = SV_MAX_LOBES_HARD;
    if (gl_config.max_texture_size > 0) {
        size_t texture_cap = (size_t)SV_LOBE_TEX_W
                           * (size_t)gl_config.max_texture_size
                           / (size_t)SV_LOBE_TEXELS;
        if (total_cap > texture_cap)
            total_cap = texture_cap;
    }
    return (int)(total_cap / (size_t)per_region);
}

/* One source's full-lifetime lossless envelope.  Every animated centre is
 * bounded by the 2-unit normal offset, source-disc jitter, arbitrary
 * age-varying direction over clearance, drift, spread walk and turbulence.
 * Two maximum radii cover the face lift plus the analytic sphere. */
static bool sv_source_capture_bounds_(const r_avfx_sv_region_t *r,
                                      const r_avfx_sv_source_t *src,
                                      vec3_t out_bounds[2])
{
    if (!r || !src)
        return false;
    const float scalars[] = {
        r->source_width, r->size, r->size_variation, r->spread,
        r->plume_height, r->drift_speed, r->lifetime,
        r->turbulence_amount
    };
    for (int i = 0; i < q_countof(scalars); i++)
        if (!isfinite(scalars[i]) || scalars[i] < 0.0f)
            return false;

    const float r_src = 24.0f * r->source_width;
    const float jitter = fminf(r_src, 48.0f);
    const float drift = fminf(r->drift_speed * fmaxf(r->lifetime, 0.05f),
                              96.0f);
    /* Each shader component reaches 24*turb; use the vector norm because the
     * subsequent face-lift can rotate/project that displacement onto an AABB
     * axis through an arbitrary source normal. */
    const float turb = 1.73205080757f * 24.0f * r->turbulence_amount;
    const float radius_base = r_src * r->size
                            * (1.0f + 0.5f * r->size_variation);
    const float radius_max = fmaxf(radius_base, 2.0f)
                           * (1.0f + 0.35f * r->spread);
    if (!isfinite(r_src) || !isfinite(jitter) || !isfinite(drift)
        || !isfinite(turb) || !isfinite(radius_max))
        return false;

    if (!isfinite(src->origin[0]) || !isfinite(src->origin[1])
        || !isfinite(src->origin[2]) || !isfinite(src->clearance)
        || !isfinite(src->normal[0]) || !isfinite(src->normal[1])
        || !isfinite(src->normal[2]))
        return false;
    const float normal_len2 = DotProduct(src->normal, src->normal);
    if (!isfinite(normal_len2) || normal_len2 < 0.9999f
        || normal_len2 > 1.0001f)
        return false;                   /* face-lift proof assumes unit normal */
    const float clearance = fminf(r->plume_height,
                                  fmaxf(src->clearance, 1.0f));
    const float spread_walk = r->spread
                            * (0.8f * r_src + 0.45f * clearance);
    const float half = 3.0f + jitter + clearance + drift + spread_walk
                     + turb + 2.0f * radius_max;
    if (!isfinite(half) || half < 0.0f)
        return false;
    for (int axis = 0; axis < 3; axis++) {
        out_bounds[0][axis] = src->origin[axis] - half;
        out_bounds[1][axis] = src->origin[axis] + half;
    }
    return true;
}

/* Stage a complete global-source table.  Invalid numerical inputs mark only
 * that source fail-open; allocation/topology failure rejects the transaction. */
static bool sv_stage_capture_sources_(const r_avfx_surface_volumes_t *snap,
                                      sv_capture_source_t **out)
{
    sv_capture_source_t *staged;
    if (!out)
        return false;
    *out = NULL;
    if (!snap || snap->num_sources < 0 || snap->num_regions < 0
        || (snap->num_sources > 0 && !snap->sources)
        || (snap->num_regions > 0 && !snap->regions))
        return false;
    if (snap->num_sources == 0)
        return true;
    staged = calloc((size_t)snap->num_sources, sizeof(*staged));
    if (!staged)
        return false;
    for (int source = 0; source < snap->num_sources; source++) {
        staged[source].owner_region = -1;
        staged[source].sky_exit = snap->sources[source].sky_exit;
    }
    for (int i = 0; i < snap->num_regions; i++) {
        const r_avfx_sv_region_t *r = &snap->regions[i];
        if (r->first_source < 0 || r->num_sources < 0
            || r->first_source > snap->num_sources
            || r->num_sources > snap->num_sources - r->first_source) {
            free(staged);
            return false;
        }
        for (int k = 0; k < r->num_sources; k++) {
            const int source = r->first_source + k;
            vec3_t bounds[2];
            if (staged[source].owner_region != -1) {
                staged[source].owner_region = -2;
                staged[source].valid = false;
                continue;
            }
            staged[source].owner_region = i;
            staged[source].valid = sv_source_capture_bounds_(
                r, &snap->sources[source], bounds);
            if (staged[source].valid) {
                VectorCopy(bounds[0], staged[source].mins);
                VectorCopy(bounds[1], staged[source].maxs);
            }
        }
    }
    *out = staged;
    return true;
}

static bool sv_region_bounds_from_capture_sources_(
    const r_avfx_sv_region_t *r, const sv_capture_source_t *sources,
    int num_sources, vec3_t out_bounds[2])
{
    if (!r || !sources || r->first_source < 0 || r->num_sources <= 0
        || r->first_source > num_sources
        || r->num_sources > num_sources - r->first_source)
        return false;
    ClearBounds(out_bounds[0], out_bounds[1]);
    for (int k = 0; k < r->num_sources; k++) {
        const sv_capture_source_t *src = &sources[r->first_source + k];
        if (!src->valid)
            return false;
        AddPointToBounds(src->mins, out_bounds[0], out_bounds[1]);
        AddPointToBounds(src->maxs, out_bounds[0], out_bounds[1]);
    }
    return true;
}

static bool sv_build_candidates_(void)
{
    int cap = s_snap.max_lobes;
    int qcap = sv_quality_cap_(s_snap.quality);
    int total = 0;
    int active_regions = 0;
    int new_num_cands = 0;
    int new_lobe_tex_h = 0;
    sv_cand_region_t *new_cands = NULL;
    sv_lobe_t *new_lobes = NULL;
    uint32_t *new_lobe_sources = NULL;
    sv_capture_source_t *new_capture_sources = NULL;
    r_avfx_sv_region_t *new_resident_regions = NULL;
    float *new_index_scratch = NULL;
    GLuint new_lobe_tex = 0;
    GLuint new_region_tex = 0;
    GLuint new_vao = 0;
    GLuint new_index_vbo = 0;

    if (cap > qcap)
        cap = qcap;
    if (cap < 64) cap = 64;
    if (cap > SV_MAX_LOBES_HARD) cap = SV_MAX_LOBES_HARD;

    if (s_build_fail_generation == s_snap.generation
        && s_build_fail_identity == s_snap.identity_key
        && s_build_fail_cap == cap
        && s_build_fail_quality == s_snap.quality
        && s_build_fail_world == gl_static.world.cache)
        return false;

    if (s_snap.requested && s_snap.regions) {
        for (int i = 0; i < s_snap.num_regions; i++)
            if (s_snap.regions[i].num_sources > 0)
                active_regions++;
    }
    if ((size_t)active_regions * (size_t)cap > (size_t)SV_MAX_LOBES_TOTAL) {
        return sv_candidate_build_failed_("independent-region capacity", cap);
    }

    if (!s_snap.requested || s_snap.num_regions <= 0 || !s_snap.regions
        || active_regions <= 0) {
        sv_free_candidates_();
        return true;
    }

    new_cands = calloc((size_t)s_snap.num_regions, sizeof(*new_cands));
    new_lobes = calloc((size_t)active_regions * (size_t)cap,
                       sizeof(*new_lobes));
    new_lobe_sources = malloc(sizeof(*new_lobe_sources)
                            * (size_t)active_regions * (size_t)cap);
    new_resident_regions = malloc(sizeof(*new_resident_regions)
                                  * (size_t)s_snap.num_regions);
    if (!new_cands || !new_lobes || !new_lobe_sources
        || !new_resident_regions
        || !sv_stage_capture_sources_(&s_snap, &new_capture_sources)) {
        free(new_cands);
        free(new_lobes);
        free(new_lobe_sources);
        free(new_capture_sources);
        free(new_resident_regions);
        return sv_candidate_build_failed_("candidate allocation", cap);
    }
    memcpy(new_resident_regions, s_snap.regions,
           sizeof(*new_resident_regions) * (size_t)s_snap.num_regions);

    /* `cap` is PER REGION.  A region's deterministic population is a pure
     * function of that region and the explicit quality/lobe controls; unrelated
     * regions never divide a document-wide pool and can never alter its shape. */
    for (int i = 0; i < s_snap.num_regions; i++) {
        const r_avfx_sv_region_t *r = &s_snap.regions[i];
        sv_cand_region_t *cr = &new_cands[new_num_cands];
        int want = cap;
        uint32_t rng = r->seed ? r->seed : 0x9e3779b9u;

        if (r->num_sources <= 0)
            continue;

        vec3_t capture_bounds[2];
        cr->capture_bounds_valid = sv_region_bounds_from_capture_sources_(
            r, new_capture_sources, s_snap.num_sources, capture_bounds);
        if (cr->capture_bounds_valid) {
            VectorCopy(capture_bounds[0], cr->capture_mins);
            VectorCopy(capture_bounds[1], cr->capture_maxs);
        }
        cr->first_lobe = total;
        cr->num_lobes = 0;
        cr->snap_index = i;
        VectorCopy(r->mins, cr->mins);
        VectorCopy(r->maxs, cr->maxs);
        cr->area = r->area;
        cr->num_clusters = 0;
        cr->pvs_cached = false;   /* built lazily from the LIVE bounds at the
                                   * first cull, then re-derived whenever the
                                   * bounds move (sv_region_refresh_pvs_) */
        for (int a = 0; a < 3; a++)
            cr->center[a] = (cr->mins[a] + cr->maxs[a]) * 0.5f;
        cr->radius = 0.5f * Distance(cr->maxs, cr->mins);

        for (int k = 0; k < want; k++) {
            /* Golden-ratio SOURCE shuffle, twin of the phase shuffle below.
             * With `k % num_sources`, a density prefix covered only the first
             * sources — HALF THE PAINTED AREA — which is the carved part-
             * figure the PO filmed.  With both shuffles, ANY prefix is a
             * uniform sample of the whole figure in space and in time: fewer
             * lobes reads as lighter steam, never as a cut shape. */
            int sk = (int)((double)r->num_sources
                           * fmod((double)k * 0.75487766624, 1.0));
            if (sk >= r->num_sources)
                sk = r->num_sources - 1;
            const int source_index = r->first_source + sk;
            const r_avfx_sv_source_t *src =
                &s_snap.sources[source_index];
            sv_lobe_t *lo = &new_lobes[total + k];
            new_lobe_sources[total + k] = (uint32_t)source_index;
            float jitter_a = sv_rand01_(&rng) * 6.2831853f;
            vec3_t tangent, bitangent, dir;

            /* An in-plane basis for the source disc, derived from the stored
             * face normal so a wall source spreads along the wall.  The jitter
             * DIRECTION and its random amplitude are stored; the actual offset
             * is scaled by the live source-width slider in the shader. */
            MakeNormalVectors(src->normal, tangent, bitangent);
            for (int a = 0; a < 3; a++) {
                lo->origin[a] = src->origin[a] + src->normal[a] * 2.0f;
                lo->offset[a] = tangent[a] * cosf(jitter_a)
                              + bitangent[a] * sinf(jitter_a);
                lo->normal[a] = src->normal[a];
            }
            lo->jr = sqrtf(sv_rand01_(&rng));

            /* The MODE base direction only — normal push and buoyancy are
             * sliders and are applied in the shader. */
            switch (r->direction) {
            case R_AVFX_SV_DIR_UP:
                VectorSet(dir, 0.0f, 0.0f, 1.0f);
                break;
            case R_AVFX_SV_DIR_NORMAL:
                VectorCopy(src->normal, dir);
                break;
            default:
                dir[0] = src->normal[0];
                dir[1] = src->normal[1];
                dir[2] = src->normal[2] + 1.0f;
                VectorNormalize(dir);
                break;
            }
            VectorCopy(dir, lo->dir);
            lo->free_dist = src->clearance;
            lo->rand_radius = sv_rand01_(&rng);
            lo->rand_size = sv_rand01_(&rng);
            lo->seed = sv_rand01_(&rng) * 6.2831853f;
            /* Golden-ratio phase sequence, NOT k/want.  The coverage budget
             * draws a PREFIX of this run, and with linear phases a short
             * prefix collapsed to one narrow phase band: every drawn lobe had
             * the same age, so a large size (big lobes -> small take) rose and
             * died as one synchronized clump — the PO's «периодически
             * вылетающие шары».  A golden-ratio sequence keeps EVERY prefix
             * evenly spread over the whole life cycle, so a thin take is still
             * a continuous staggered column. */
            lo->phase = (float)fmod((double)k * 0.61803398875, 1.0);
            lo->region = (float)i;
            lo->mixed = (r->direction == R_AVFX_SV_DIR_MIXED) ? 1.0f : 0.0f;
            cr->num_lobes++;
        }
        total += cr->num_lobes;
        new_num_cands++;
    }

    /* CPU scratch and the dynamic GPU stream are part of the resident bundle,
     * not first-draw conveniences.  Stage both at the complete generation's
     * maximum possible visible count while every old resource is still live. */
    new_index_scratch = malloc(sizeof(*new_index_scratch) * 2 * (size_t)total);
    if (!new_index_scratch) {
        free(new_cands);
        free(new_lobes);
        free(new_lobe_sources);
        free(new_capture_sources);
        free(new_resident_regions);
        return sv_candidate_build_failed_("index scratch allocation", cap);
    }
    if (!sv_create_instance_stream_(s_quad_vbo, s_quad_ebo,
                                    total * SV_STREAM_LANES, false,
                                    &new_vao, &new_index_vbo)) {
        free(new_index_scratch);
        free(new_cands);
        free(new_lobes);
        free(new_lobe_sources);
        free(new_capture_sources);
        free(new_resident_regions);
        return sv_candidate_build_failed_("index VBO allocation", cap);
    }

    /* Upload the STATIC record texture once per generation.  Per-frame vertex
     * motion derives from time and seed; nothing here is uploaded again. */
    if (total > 0) {
        int texels = total * SV_LOBE_TEXELS;
        int h = (texels + SV_LOBE_TEX_W - 1) / SV_LOBE_TEX_W;
        int full_rows = texels / SV_LOBE_TEX_W;
        int tail_texels = texels % SV_LOBE_TEX_W;
        if (h > gl_config.max_texture_size) {
            sv_delete_instance_stream_(&new_vao, &new_index_vbo);
            free(new_index_scratch);
            free(new_cands);
            free(new_lobes);
            free(new_lobe_sources);
            free(new_capture_sources);
            free(new_resident_regions);
            return sv_candidate_build_failed_(
                "independent-region texture capacity", cap);
        }
        sv_clear_gl_errors_();
        qglGenTextures(1, &new_lobe_tex);
        if (!new_lobe_tex) {
            sv_delete_instance_stream_(&new_vao, &new_index_vbo);
            free(new_index_scratch);
            free(new_cands);
            free(new_lobes);
            free(new_lobe_sources);
            free(new_capture_sources);
            free(new_resident_regions);
            return sv_candidate_build_failed_("lobe texture create", cap);
        }
        qglActiveTexture(GL_TEXTURE0);
        qglBindTexture(GL_TEXTURE_2D, new_lobe_tex);
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, SV_LOBE_TEX_W, h, 0,
                      GL_RGBA, GL_FLOAT, NULL);
        /* `sv_lobe_t` is exactly five contiguous RGBA32F texels.  Upload full
         * rows plus the final partial row directly from the candidate array,
         * avoiding an equally large padded staging copy at the 1M-lobe limit. */
        if (full_rows > 0)
            qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                             SV_LOBE_TEX_W, full_rows,
                             GL_RGBA, GL_FLOAT, new_lobes);
        if (tail_texels > 0) {
            const float *tail = (const float *)new_lobes
                              + (size_t)full_rows * SV_LOBE_TEX_W * 4;
            qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, full_rows,
                             tail_texels, 1, GL_RGBA, GL_FLOAT, tail);
        }
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        qglBindTexture(GL_TEXTURE_2D, 0);
        if (!sv_gl_transaction_ok_()) {
            qglDeleteTextures(1, &new_lobe_tex);
            sv_delete_instance_stream_(&new_vao, &new_index_vbo);
            free(new_index_scratch);
            free(new_cands);
            free(new_lobes);
            free(new_lobe_sources);
            free(new_capture_sources);
            free(new_resident_regions);
            return sv_candidate_build_failed_("lobe texture upload", cap);
        }
        new_lobe_tex_h = h;
    }

    {
        r_avfx_surface_volumes_t staged = s_snap;
        staged.regions = new_resident_regions;
        staged.sources = NULL;       /* no source pointer survives publication */
        staged.num_sources = 0;
        if (!sv_create_region_params_(&staged, &new_region_tex)) {
            if (new_lobe_tex) qglDeleteTextures(1, &new_lobe_tex);
            sv_delete_instance_stream_(&new_vao, &new_index_vbo);
            free(new_index_scratch);
            free(new_cands);
            free(new_lobes);
            free(new_lobe_sources);
            free(new_capture_sources);
            free(new_resident_regions);
            return sv_candidate_build_failed_("region params upload", cap);
        }
    }

    /* Transactional publication: every allocation and the complete GL upload
     * succeeded.  Only now retire the previous resident generation.  A failed
     * new stamp can therefore never erase or partially replace old effects. */
    if (s_lobes) free(s_lobes);
    if (s_lobe_sources) free(s_lobe_sources);
    if (s_capture_sources) free(s_capture_sources);
    if (s_cands) free(s_cands);
    if (s_resident_regions) free(s_resident_regions);
    if (s_index_scratch) free(s_index_scratch);
    if (s_lobe_tex) qglDeleteTextures(1, &s_lobe_tex);
    if (s_region_tex) qglDeleteTextures(1, &s_region_tex);
    sv_delete_instance_stream_(&s_vao, &s_index_vbo);
    s_lobes = new_lobes;
    s_lobe_sources = new_lobe_sources;
    s_capture_sources = new_capture_sources;
    s_num_capture_sources = s_snap.num_sources;
    s_cands = new_cands;
    s_resident_regions = new_resident_regions;
    s_index_scratch = new_index_scratch;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;
    memset(&s_direct_split, 0, sizeof(s_direct_split));
    memset(&s_capture_split, 0, sizeof(s_capture_split));
    s_capture_stream_frame = ~0u;
    s_capture_stream_cursor = 0;
    s_direct_sky_drawframe = ~0u;
    s_capture_sky_pending = false;
    s_index_cap = total;
    s_vao = new_vao;
    s_index_vbo = new_index_vbo;
    s_index_vbo_bytes = (GLsizeiptr)total * SV_STREAM_LANES * 2
                      * (GLsizeiptr)sizeof(GLfloat);
    s_lobe_tex = new_lobe_tex;
    s_region_tex = new_region_tex;
    s_num_lobes = total;
    s_num_cands = new_num_cands;
    s_lobe_tex_h = new_lobe_tex_h;
    s_build_fail_generation = 0;
    s_build_fail_identity = 0;
    s_build_fail_cap = 0;
    s_build_fail_quality = 0;
    s_build_fail_world = NULL;
    s_params_fail_generation = 0;
    s_params_fail_identity = 0;
    s_params_fail_params = 0;
    s_params_fail_world = NULL;
    s_params_fail_reason = NULL;
    s_draw_report_generation = 0;
    s_draw_report_identity = 0;
    s_draw_report_world = NULL;
    s_draw_report_reason = NULL;
    s_draw_fail_reason = NULL;

    s_sky_exit_sources = 0;
    for (int source = 0; source < s_num_capture_sources; source++)
        if (s_capture_sources[source].sky_exit)
            s_sky_exit_sources++;
    s_has_sky_exit = s_sky_exit_sources > 0;
    Q_assert(s_snap.has_sky_exit == s_has_sky_exit);
    s_direct_sky_draws = s_direct_world_draws = 0;
    s_mirror_sky_draws = s_mirror_world_draws = 0;
    s_sky_pair_mismatches = 0;
    s_direct_split_selections = s_direct_split_uploads = 0;
    s_mirror_split_selections = s_mirror_split_uploads = 0;

    s_res_generation = s_snap.generation;
    s_res_identity = s_snap.identity_key;
    s_res_world = gl_static.world.cache;
    s_built_cap = cap;
    s_resident_snap = s_snap;
    s_resident_snap.regions = s_resident_regions;
    s_resident_snap.sources = NULL;
    s_resident_snap.num_sources = 0;
    s_have_resident = true;
    s_res_params = s_resident_snap.params_generation;
    s_frames_drawn = 0;
    s_peak_visible_lobes = 0;
    memset(s_last_region_draw, 0, sizeof(s_last_region_draw));
    memset(s_last_region_optical, 0, sizeof(s_last_region_optical));
    memset(s_last_region_lod_fade, 0, sizeof(s_last_region_lod_fade));
    s_first_direct_captured = false;
    memset(s_first_region_draw, 0, sizeof(s_first_region_draw));
    memset(s_first_region_optical, 0, sizeof(s_first_region_optical));
    memset(s_first_region_lod_fade, 0, sizeof(s_first_region_lod_fade));
    return true;
}

/* Scalar texture replacement is transactional; refresh the CPU-only lifetime
 * envelopes only after that upload commits.  Structural source topology is
 * unchanged for a params generation, so the current exact snapshot owns the
 * required source array for the duration of this call. */
static void sv_refresh_resident_capture_bounds_(
    const r_avfx_surface_volumes_t *snap,
    const sv_capture_source_t *sources, int num_sources)
{
    if (!snap || !s_resident_regions)
        return;
    for (int i = 0; i < s_num_cands; i++) {
        sv_cand_region_t *cr = &s_cands[i];
        const int row = cr->snap_index;
        vec3_t bounds[2];
        if (row < 0 || row >= snap->num_regions) {
            cr->capture_bounds_valid = false;
            continue;
        }
        cr->capture_bounds_valid = sv_region_bounds_from_capture_sources_(
            &snap->regions[row], sources, num_sources, bounds);
        if (cr->capture_bounds_valid) {
            VectorCopy(bounds[0], cr->capture_mins);
            VectorCopy(bounds[1], cr->capture_maxs);
        }
        VectorCopy(s_resident_regions[row].mins, cr->mins);
        VectorCopy(s_resident_regions[row].maxs, cr->maxs);
        for (int axis = 0; axis < 3; axis++)
            cr->center[axis] = (cr->mins[axis] + cr->maxs[axis]) * 0.5f;
        cr->radius = 0.5f * Distance(cr->maxs, cr->mins);
    }
}

/* ===================================================================== */
/* THE drawable predicate                                                */
/* ===================================================================== */

/* Concrete CURRENT resources plus the immutable snapshot.  There is exactly one
 * of these and every caller uses it; the diagnostic state below is
 * observational and is never consulted here.  The Surface Coverings defect
 * proved that resident assets and a linked program can still draw zero pixels
 * when a current-world resource is missing, so every current-world resource is
 * named in this predicate. */
/* The CONTEXT half of the predicate: program, buffers and textures that exist
 * per GL context and are the ONLY things the visible preparation may be
 * scheduled for.  A stale candidate set is a cheap in-context re-bake (Hard
 * Rule #58 item 4) and must never reopen the loading screen — that reopening
 * is exactly the per-slider flash the PO filmed. */
static const char *sv_context_missing_reason_(void)
{
    if (!s_supported)             return "instancing or 3D textures unavailable";
    if (s_failed)                 return s_fail_reason ? s_fail_reason : "a previous failure is latched";
    if (!s_program)               return "production program not linked in this context";
    if (!s_vao || !s_quad_vbo || !s_quad_ebo || !s_index_vbo)
                                  return "GL buffers not built for this context";
    if (!s_noise_tex)             return "volume noise not resident";
    if (!s_region_tex)            return "region params texture not resident";
    return NULL;
}

static const char *sv_not_armed_reason_(void)
{
    const char *ctx = sv_context_missing_reason_();
    if (ctx)                      return ctx;
    if (!s_have_snap)             return "no client snapshot published yet";
    if (!s_snap.requested)        return "not requested (master off, AVFX off or empty document)";
    if (!gl_static.world.cache)   return "no static BSP world";
    if (!s_have_resident)         return "no committed candidate generation";
    if (!s_lobe_tex)              return "lobe record texture not resident";
    if (s_num_lobes <= 0)         return "no candidate lobes for this generation";
    if (s_res_world != gl_static.world.cache)
                                  return "candidates belong to another world";
    return NULL;
}

bool R_AvfxSurfaceVolumes_DrawArmed(void)
{
    return sv_not_armed_reason_() == NULL;
}

r_avfx_sv_generation_status_t
R_AvfxSurfaceVolumes_GenerationStatus(uint32_t generation,
                                      uint32_t identity_key,
                                      uint32_t params_generation)
{
    const void *world = gl_static.world.cache;
    bool snap_exact = s_have_snap && s_snap.requested
                   && s_snap.generation == generation
                   && s_snap.identity_key == identity_key;
    int snap_cap = s_snap.max_lobes;

    if (snap_cap > sv_quality_cap_(s_snap.quality))
        snap_cap = sv_quality_cap_(s_snap.quality);
    if (snap_cap > SV_MAX_LOBES_HARD)
        snap_cap = SV_MAX_LOBES_HARD;
    if (snap_cap < 64)
        snap_cap = 64;

    if (world && snap_exact && s_have_resident && s_res_world == world
        && s_res_generation == generation
        && s_res_identity == identity_key
        && s_res_params == params_generation
        && s_resident_snap.params_generation == params_generation
        && s_built_cap == snap_cap
        && s_resident_snap.quality == s_snap.quality)
        return R_AVFX_SV_GENERATION_RESIDENT;
    if (world && snap_exact && s_build_fail_world == world
        && s_build_fail_generation == generation
        && s_build_fail_identity == identity_key
        && s_build_fail_quality == s_snap.quality
        && s_build_fail_cap == snap_cap)
        return R_AVFX_SV_GENERATION_FAILED;
    if (world && snap_exact && (!s_supported || s_failed))
        return R_AVFX_SV_GENERATION_FAILED;
    return R_AVFX_SV_GENERATION_PENDING;
}

/* ===================================================================== */
/* Publish — the CHEAP frame seam                                        */
/* ===================================================================== */

bool R_AvfxSurfaceVolumes_NeedsPreparation(void)
{
    if (!s_supported || !s_have_snap || !s_snap.requested)
        return false;
    if (!gl_static.world.cache)
        return false;
    /* CONTEXT resources only.  Candidates are rebuilt in-context by the draw
     * path, so a painted point or a structural button never reopens the
     * visible loading pass. */
    return sv_context_missing_reason_() != NULL;
}

void R_AvfxSurfaceVolumes_Publish(const r_avfx_surface_volumes_t *snap)
{
    if (!snap) {
        memset(&s_snap, 0, sizeof(s_snap));
        s_have_snap = false;
        s_prep_latched = false;
        return;
    }
    s_snap = *snap;
    s_have_snap = true;

    /* Dynamic globals are safe to carry onto the committed shape even while a
     * newer structural generation is being staged.  Region rows themselves
     * are copied only after their replacement texture commits in Draw(). */
    if (s_have_resident && s_res_world == gl_static.world.cache) {
        s_resident_snap.debug = snap->debug;
        s_resident_snap.anim_time = snap->anim_time;
        s_resident_snap.ambient = snap->ambient;
        s_resident_snap.light_active = snap->light_active;
        memcpy(s_resident_snap.light_dir, snap->light_dir,
               sizeof(s_resident_snap.light_dir));
        memcpy(s_resident_snap.light_color, snap->light_color,
               sizeof(s_resident_snap.light_color));
        if (s_res_generation == snap->generation
            && s_res_identity == snap->identity_key) {
            s_resident_snap.gpu_budget_ms = snap->gpu_budget_ms;
            s_resident_snap.lod = snap->lod;
        }
    }

    if (!s_snap.requested) {
        /* Off / no document: nothing is created and any latch is released so a
         * later enable is not blocked by an older failure. */
        s_prep_latched = false;
        return;
    }

    /* Preparation is armed from the SNAPSHOT, not from a cvar `changed`
     * callback: a callback only fires on the write paths routed through it, so
     * menu / console / preset / exec / alias each needed their own fix.  This
     * removes the class (Hard Rule #58).
     *
     * Cost when nothing changed: scalar and pointer tests only.  No file, hash,
     * BSP, candidate, noise, allocation, upload, query or compile work happens
     * here — the contract guard and its controlled RED enforce that. */
    bool identity_changed = s_prep_latched_generation != s_snap.generation
                         || s_prep_latched_identity != s_snap.identity_key
                         || s_prep_latched_world != gl_static.world.cache;
    bool incomplete = sv_context_missing_reason_() != NULL;

    if (s_prep_latched && !identity_changed) {
        /* The named preparation completed (or failed) since this request.
         * Success shows up directly in the concrete readiness facts; a failure
         * stays latched and therefore cannot reopen the loading screen or
         * repeat file/CPU/GPU work every frame. */
        if (!incomplete)
            s_prep_latched = false;
        else
            s_retries_blocked++;
        return;
    }
    if (identity_changed || incomplete) {
        if (incomplete) {
            extern void R_MarkAvfxRenderWarmupDirty(void);
            R_MarkAvfxRenderWarmupDirty();
            s_prepare_requests++;
        }
        s_prep_latched = incomplete;
        s_prep_latched_generation = s_snap.generation;
        s_prep_latched_identity = s_snap.identity_key;
        s_prep_latched_world = gl_static.world.cache;
    }
}

/* ===================================================================== */
/* The single named preparation                                          */
/* ===================================================================== */

static void sv_warm_draw_(void);

void R_AvfxSurfaceVolumes_PrepareGeneration(void)
{
    if (!s_supported || !s_have_snap || !s_snap.requested)
        return;                       /* Intro / frontend / no document: nothing */
    if (!gl_static.world.cache)
        return;                       /* no static world yet */
    if (!R_AvfxSurfaceVolumes_NeedsPreparation())
        return;                       /* resident: uniforms only */

    s_prepares_run++;
    if (!sv_build_program_())
        return;
    if (!sv_build_geometry_()) {
        s_failed = 1;
        s_fail_reason = "GL buffer creation";
        return;
    }
    if (!sv_ensure_noise_()) {
        s_failed = 1;
        s_fail_reason = "volume noise creation";
        return;
    }
    if (!sv_ensure_region_params_()) {
        s_failed = 1;
        s_fail_reason = "region params texture creation";
        return;
    }
    if (!sv_build_candidates_())
        return;
    /* Where the backend materialises a draw-time pixel executable lazily
     * (ANGLE-D3D11), pay it HERE with the real production VAO / layout / state
     * behind a 1x1 scissor, never on the first gameplay frame. */
    sv_warm_draw_();
}

/* ===================================================================== */
/* Async GPU timing                                                      */
/* ===================================================================== */

#ifndef GL_TIME_ELAPSED
#define GL_TIME_ELAPSED 0x88BF
#endif

static bool sv_timer_available_(void)
{
    return qglGenQueries && qglBeginQuery && qglEndQuery && qglGetQueryObjectuiv;
}

/* Harvest whatever is ready.  GL_QUERY_RESULT_AVAILABLE never stalls; the
 * blocking GL_QUERY_RESULT is deliberately not used. */
static void sv_timer_harvest_(void)
{
    for (int i = 0; i < SV_TIMER_RING; i++) {
        if (!s_timer_busy[i] || !s_timer_q[i])
            continue;
        GLuint ready = 0;
        qglGetQueryObjectuiv(s_timer_q[i], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready)
            continue;
        GLuint ns = 0;
        qglGetQueryObjectuiv(s_timer_q[i], GL_QUERY_RESULT, &ns);
        s_timer_busy[i] = false;
        s_last_gpu_us = ns / 1000u;
        s_timer_results++;
    }
}

static bool sv_timer_begin_(void)
{
    if (!sv_timer_available_())
        return false;
    /* Harvest FIRST.  Harvesting only inside End() meant that once the head
     * slot was busy, Begin() refused, End() never ran, and nothing was ever
     * harvested again — one un-retired query silently disabled GPU timing for
     * the rest of the session, and with it the whole GPU-budget feedback. */
    sv_timer_harvest_();
    for (int n = 0; n < SV_TIMER_RING; n++) {
        int slot = (s_timer_head + n) % SV_TIMER_RING;
        if (!s_timer_q[slot]) {
            qglGenQueries(1, &s_timer_q[slot]);
            if (!s_timer_q[slot])
                return false;
        }
        if (s_timer_busy[slot])
            continue;                 /* still in flight: never block on it */
        s_timer_head = slot;
        qglBeginQuery(GL_TIME_ELAPSED, s_timer_q[slot]);
        return true;
    }
    return false;                     /* every slot in flight: skip this frame */
}

static void sv_timer_end_(bool started)
{
    if (!started)
        return;
    qglEndQuery(GL_TIME_ELAPSED);
    s_timer_busy[s_timer_head] = true;
    s_timer_head = (s_timer_head + 1) % SV_TIMER_RING;
    sv_timer_harvest_();
}

/* ===================================================================== */
/* Draw                                                                  */
/* ===================================================================== */

/* Prove a conservative AABB lies wholly outside one homogeneous capture
 * half-space: oblique near, or the one-pixel-expanded receiver scissor.  Keep
 * P and V separate to mirror the shader's two float mat-vec operations.  Each
 * centre carries an absolute error propagated from the sum of term magnitudes;
 * 64*FLT_EPSILON deliberately covers FMA/non-FMA and CPU/GPU ordering.  A box
 * is rejected only when all eight corners remain strictly outside the SAME
 * plane after that error.  No divide, positive-W assumption or near straddle
 * shortcut is used, so every uncertain case fails open. */
static bool sv_capture_bounds_outside_scissor_(
    const vec3_t mins, const vec3_t maxs,
    const mat4_t proj, const mat4_t view,
    const GLint scissor[4], int width, int height, bool *out_clip)
{
    if (out_clip)
        *out_clip = false;
    if (!mins || !maxs || !proj || !view || !scissor
        || width <= 0 || height <= 0
        || scissor[0] < 0 || scissor[1] < 0
        || scissor[2] <= 0 || scissor[3] <= 0
        || scissor[0] > width || scissor[1] > height
        || scissor[2] > width - scissor[0]
        || scissor[3] > height - scissor[1])
        return false;
    for (int axis = 0; axis < 3; axis++)
        if (!isfinite(mins[axis]) || !isfinite(maxs[axis])
            || mins[axis] > maxs[axis])
            return false;
    for (int i = 0; i < 16; i++)
        if (!isfinite(proj[i]) || !isfinite(view[i]))
            return false;

    const double pixel_x = 2.0 / (double)width;
    const double pixel_y = 2.0 / (double)height;
    const double sx0 = 2.0 * (double)scissor[0] / (double)width
                     - 1.0 - pixel_x;
    const double sy0 = 2.0 * (double)scissor[1] / (double)height
                     - 1.0 - pixel_y;
    const double sx1 = 2.0 * (double)(scissor[0] + scissor[2])
                     / (double)width - 1.0 + pixel_x;
    const double sy1 = 2.0 * (double)(scissor[1] + scissor[3])
                     / (double)height - 1.0 + pixel_y;
    const double planes[5][4] = {
        { 0.0,  0.0, 1.0,  1.0 }, /* near: z + w */
        { 1.0,  0.0, 0.0, -sx0 }, /* left: x - sx0*w */
        {-1.0,  0.0, 0.0,  sx1 }, /* right: sx1*w - x */
        { 0.0,  1.0, 0.0, -sy0 }, /* bottom */
        { 0.0, -1.0, 0.0,  sy1 }  /* top */
    };
    bool all_out[5] = { true, true, true, true, true };
    const double g = 64.0 * (double)FLT_EPSILON;
    for (int mask = 0; mask < 8; mask++) {
        const double p[4] = {
            (mask & 1) ? maxs[0] : mins[0],
            (mask & 2) ? maxs[1] : mins[1],
            (mask & 4) ? maxs[2] : mins[2], 1.0
        };
        double t[4], et[4], clip[4], eclip[4];
        for (int row = 0; row < 4; row++) {
            t[row] = 0.0;
            double sum_abs = 0.0;
            for (int col = 0; col < 4; col++) {
                const double term = (double)view[col * 4 + row] * p[col];
                t[row] += term;
                sum_abs += fabs(term);
            }
            et[row] = g * sum_abs;
        }
        for (int row = 0; row < 4; row++) {
            clip[row] = 0.0;
            double input_error = 0.0, round_scale = 0.0;
            for (int col = 0; col < 4; col++) {
                const double a = (double)proj[col * 4 + row];
                clip[row] += a * t[col];
                input_error += fabs(a) * et[col];
                round_scale += fabs(a) * (fabs(t[col]) + et[col]);
            }
            eclip[row] = input_error + g * round_scale;
            if (!isfinite(clip[row]) || !isfinite(eclip[row]))
                return false;
        }
        for (int plane = 0; plane < 5; plane++) {
            double signed_d = 0.0, signed_error = 0.0;
            double round_scale = 0.0;
            for (int axis = 0; axis < 4; axis++) {
                const double a = planes[plane][axis];
                signed_d += a * clip[axis];
                signed_error += fabs(a) * eclip[axis];
                round_scale += fabs(a * clip[axis]);
            }
            signed_error += g * round_scale;
            if (!isfinite(signed_d) || !isfinite(signed_error)
                || signed_d + signed_error >= 0.0)
                all_out[plane] = false;
        }
    }
    for (int plane = 0; plane < 5; plane++) {
        if (!all_out[plane])
            continue;
        if (out_clip)
            *out_clip = plane == 0;
        return true;
    }
    return false;
}

static bool sv_capture_source_outside_(uint32_t source)
{
    if (!s_draw_capture_scissor_valid || !s_draw_capture_source_stamp
        || !s_capture_sources || source >= (uint32_t)s_num_capture_sources)
        return false;
    sv_capture_source_t *env = &s_capture_sources[source];
    if (!env->valid)
        return false;
    if (env->test_stamp != s_draw_capture_source_stamp) {
        bool clip_out = false;
        env->test_stamp = s_draw_capture_source_stamp;
        s_capture_source_tests++;
        env->test_state = sv_capture_bounds_outside_scissor_(
            env->mins, env->maxs, s_draw_capture_proj, s_draw_capture_view,
            s_draw_capture_scissor, s_draw_capture_width,
            s_draw_capture_height, &clip_out) ? 2 : 1;
        if (env->test_state == 2)
            s_capture_source_rejects++;
    }
    return env->test_state == 2;
}

/* Rebuild one region's PVS cluster set from its conservative live AABB.
 * cap+1 leaf slots: a full list is the explicit overflow sentinel; both leaf
 * and cluster overflows clear the set, and `num_clusters == 0` skips the PVS
 * test entirely (fail open). */
static void sv_region_refresh_pvs_(sv_cand_region_t *cr, const bsp_t *bsp,
                                   const float mins[3], const float maxs[3])
{
    const mleaf_t *leafs[SV_REGION_PVS_LEAFS + 1];
    int n;

    VectorCopy(mins, cr->pvs_mins);
    VectorCopy(maxs, cr->pvs_maxs);
    cr->pvs_cached = true;
    cr->num_clusters = 0;
    cr->num_areas = 0;
    if (!bsp || !bsp->nodes)
        return;
    n = CM_BoxLeafs_headnode(mins, maxs, leafs,
                             SV_REGION_PVS_LEAFS + 1, bsp->nodes, NULL);
    if (n > SV_REGION_PVS_LEAFS) {
        cr->num_clusters = 0;
        cr->num_areas = 0;
        return;                       /* incomplete enumeration: fail open */
    }
    for (int i = 0; i < n; i++) {
        int cluster = leafs[i]->cluster;
        int area = leafs[i]->area;
        bool have;
        /* Conservative BSP-AREA set from the same complete walk (Codex
         * BLOCK-1.2): a plume spanning areas must survive an areaportal
         * rejecting any single anchor area.  Overflow empties the set,
         * which SKIPS the area rejection entirely. */
        if (area >= 0 && cr->num_areas >= 0) {
            have = false;
            for (int c = 0; c < cr->num_areas; c++)
                if (cr->areas[c] == area) { have = true; break; }
            if (!have) {
                if (cr->num_areas >= SV_REGION_AREAS)
                    cr->num_areas = -1;    /* mark overflow */
                else
                    cr->areas[cr->num_areas++] = area;
            }
        }
        if (cluster < 0)
            continue;
        have = false;
        for (int c = 0; c < cr->num_clusters; c++)
            if (cr->clusters[c] == cluster) { have = true; break; }
        if (have)
            continue;
        if (cr->num_clusters >= SV_REGION_CLUSTERS) {
            cr->num_clusters = 0;     /* set overflow: fail open */
            cr->num_areas = (cr->num_areas < 0) ? 0 : cr->num_areas;
            if (cr->num_areas < 0)
                cr->num_areas = 0;
            return;
        }
        cr->clusters[cr->num_clusters++] = cluster;
    }
    if (cr->num_areas < 0)
        cr->num_areas = 0;            /* area overflow: skip area rejection */
}

/* TEST ONLY: evaluate the production full-lifetime capture envelope for
 * one region/source pair.  The envcover fixture asserts, per motion term at
 * extreme legal values, that this envelope contains the shader's analytic
 * displacement support — mutating any term in sv_source_capture_bounds_
 * breaks a scenario. */
bool R_AvfxSurfaceVolumes_DebugCaptureBounds(const r_avfx_sv_region_t *r,
                                             const r_avfx_sv_source_t *src,
                                             float out_mins[3],
                                             float out_maxs[3])
{
    vec3_t b[2];
    if (!sv_source_capture_bounds_(r, src, b))
        return false;
    VectorCopy(b[0], out_mins);
    VectorCopy(b[1], out_maxs);
    return true;
}

/* TEST ONLY: run the production conservative-set builder on an arbitrary
 * box and hand back the clusters + the fail-open verdict.  The pvscover
 * fixture composes this with the client's authoritative live bounds to prove
 * coverage for wall+UP / ceiling+MIXED / long columns and the overflow
 * fail-open, without duplicating the production math. */
int R_AvfxSurfaceVolumes_DebugBoxClusters(const float mins[3],
                                          const float maxs[3],
                                          int *out, int cap, bool *fail_open)
{
    sv_cand_region_t scratch;
    memset(&scratch, 0, sizeof(scratch));
    sv_region_refresh_pvs_(&scratch, gl_static.world.cache, mins, maxs);
    if (fail_open)
        *fail_open = scratch.num_clusters == 0;
    for (int i = 0; i < scratch.num_clusters && i < cap; i++)
        out[i] = scratch.clusters[i];
    return scratch.num_clusters;
}

static bool sv_region_visible_(sv_cand_region_t *cr, const bsp_t *bsp,
                               const vec3_t vieworg, float *out_dist)
{
    vec3_t source_bounds[2], bounds[2], center, d;

    /* The AABB comes from the LIVE snapshot row: the client refreshes it on a
     * scalar edit (plume, spread, drift), so culling follows the sliders
     * without a candidate rebuild. */
    const r_avfx_sv_region_t *rr =
        (s_have_resident && cr->snap_index >= 0
         && cr->snap_index < s_resident_snap.num_regions)
        ? &s_resident_snap.regions[cr->snap_index] : NULL;
    VectorCopy(rr ? rr->mins : cr->mins, source_bounds[0]);
    VectorCopy(rr ? rr->maxs : cr->maxs, source_bounds[1]);
    /* EVERY rejection decision (frustum, area, PVS) uses the FULL-LIFETIME
     * capture envelope, which bounds source jitter, normal push, MIXED
     * buoyancy, drift, spread walk, turbulence and the analytic sphere —
     * the client live box does NOT (Codex BLOCK-1.1), so it stays only for
     * the non-rejecting distance/LOD math below.  An invalid envelope
     * FAILS OPEN: no rejection at all. */
    const bool reject_valid = cr->capture_bounds_valid;
    if (s_draw_mode == SV_DRAW_RECEIVER) {
        /* The receiver shader reflects the volume into the direct-camera view.
         * Cull that same reflected AABB; distance is evaluated equivalently as
         * the original AABB from the reflected camera below. */
        if (reject_valid)
            sv_reflect_bounds_(cr->capture_mins, cr->capture_maxs,
                               s_draw_reflect_plane, s_draw_reflect_plane[3],
                               bounds);
    } else if (reject_valid) {
        VectorCopy(cr->capture_mins, bounds[0]);
        VectorCopy(cr->capture_maxs, bounds[1]);
    }
    /* Capture deliberately bypasses the engine's separately reconstructed
     * frustum planes: they do not carry the numerical margin required by this
     * lossless path.  The homogeneous near/scissor proof below subsumes its
     * capture decisions; invalid envelopes remain fail-open. */
    if (!sv_draw_is_capture_() && reject_valid
        && GL_CullBox(bounds) == CULL_OUT) {
        s_cull_frustum++;
        return false;
    }
    if (sv_draw_is_capture_() && s_draw_capture_scissor_valid) {
        s_capture_scissor_tests++;
        bool clip_out = false;
        if (cr->capture_bounds_valid && sv_capture_bounds_outside_scissor_(
                cr->capture_mins, cr->capture_maxs,
                s_draw_capture_proj, s_draw_capture_view,
                s_draw_capture_scissor, s_draw_capture_width,
                s_draw_capture_height, &clip_out)) {
            if (clip_out)
                s_cull_capture_clip++;
            else
                s_cull_scissor++;
            return false;
        }
    }
    /* PVS/area remain the player's source-visibility set by design, matching
     * planar mirror captures.  A virtual eye reflected behind a floor/wall is
     * commonly inside solid and cannot safely own a BSP PVS.  Only geometric
     * frustum bounds and eye-distance use the reflected receiver view.
     * Both sets derive from the UNREFLECTED capture envelope; an invalid
     * envelope skips both rejections (fail open). */
    if (reject_valid
        && (!cr->pvs_cached
            || !VectorCompare(cr->pvs_mins, cr->capture_mins)
            || !VectorCompare(cr->pvs_maxs, cr->capture_maxs)))
        sv_region_refresh_pvs_(cr, bsp, cr->capture_mins, cr->capture_maxs);
    if (reject_valid && glr.fd.areabits && cr->pvs_cached
        && cr->num_areas > 0) {
        bool any_area = false;
        for (int c = 0; c < cr->num_areas && !any_area; c++)
            any_area = cr->areas[c] >= 0
                    && Q_IsBitSet(glr.fd.areabits, cr->areas[c]) != 0;
        if (!any_area) {
            s_cull_area++;
            return false;
        }
    }
    if (!reject_valid)
        cr->num_clusters = 0;         /* fail open while the envelope heals */
    if (bsp && bsp->vis && !gl_novis->integer && cr->num_clusters > 0
        && glr.viewcluster1 >= 0) {
        if (s_vis_frame != glr.visframe || s_vis_cluster != glr.viewcluster1) {
            BSP_ClusterVis(bsp, &s_vis, glr.viewcluster1, DVIS_PVS);
            s_vis_frame = glr.visframe;
            s_vis_cluster = glr.viewcluster1;
        }
        bool any = false;
        for (int c = 0; c < cr->num_clusters && !any; c++)
            any = Q_IsBitSet(s_vis.b, cr->clusters[c]) != 0;
        if (!any) {
            s_cull_pvs++;
            return false;
        }
    }
    for (int axis = 0; axis < 3; axis++)
        center[axis] = (source_bounds[0][axis] + source_bounds[1][axis]) * 0.5f;
    VectorSubtract(center, vieworg, d);
    *out_dist = VectorLength(d);
    return true;
}

static void sv_state_restore_(bool reset_split_stencil)
{
    qglUseProgram(0);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    GL_DepthRange(0.0f, 1.0f);
    qglEnable(GL_DEPTH_TEST);
    qglDisable(GL_BLEND);
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglFrontFace(GL_CW);
    qglCullFace(GL_BACK);
    qglEnable(GL_CULL_FACE);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (reset_split_stencil) {
        qglStencilMask(0xFF);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        qglStencilFunc(GL_ALWAYS, 0, 0xFF);
        qglDisable(GL_STENCIL_TEST);
    }
    qglActiveTexture(GL_TEXTURE0);

    /* The engine's cached GL state is stale after a raw pass; force a clean
     * re-emit by the next normal draw path (same shape as the grass pass). */
    gls.currentva = VA_NONE;
    gls.array_bits = 0;
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;
    gls.u_block_dirty = true;
    gls.server_tmu = TMU_TEXTURE;
    for (int tmu = 0; tmu < MAX_TMUS; tmu++)
        gls.texnums[tmu] = 0;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

static void sv_bind_uniforms_(int steps)
{
    float light_dir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
    float light_col[4] = { 1.0f, 1.0f, 1.0f, 0.35f };

    qglUniformMatrix4fv(s_loc_proj, 1, GL_FALSE, gls.proj_matrix);
    qglUniformMatrix4fv(s_loc_view, 1, GL_FALSE, glr.viewmatrix);
    qglUniform3fv(s_loc_cam, 1, glr.fd.vieworg);
    qglUniform1f(s_loc_time, s_resident_snap.anim_time);
    if (s_loc_steps >= 0)
        qglUniform1f(s_loc_steps, (float)steps);
    {
        /* pixels per world unit at one unit of distance.  The GPU-budget
         * feedback scales the MARCH BUDGET uniformly: cost control degrades
         * integration quality across every figure equally and never carves
         * or thins a figure (PO: drawn figures are drawn whole). */
        float screen_h = (float)(glr.scene_height > 0 ? glr.scene_height
                                                      : glr.fd.height);
        float half_fov = tanf(DEG2RAD(glr.fd.fov_y) * 0.5f);
        float march[2] = {
            (float)steps,
            (half_fov > 0.01f) ? (screen_h * 0.5f / half_fov) : screen_h
        };
        qglUniform2fv(s_loc_march, 1, march);
    }
    { const float lt[2] = { (float)SV_LOBE_TEX_W, (float)s_lobe_tex_h };
      qglUniform2fv(s_loc_lobe_tex, 1, lt); }
    qglUniform1f(s_loc_debug, (float)s_resident_snap.debug);
    if (s_loc_reflect_plane >= 0)
        qglUniform4fv(s_loc_reflect_plane, 1, s_draw_reflect_plane);
    if (s_loc_draw_alpha >= 0)
        qglUniform1f(s_loc_draw_alpha, s_draw_alpha);

    /* The key light comes from the published snapshot, which resolved it once
     * from the accepted celestial owner.  With no celestial owner running the
     * ambient level alone shades the body — never an invented light. */
    light_col[3] = s_resident_snap.ambient > 0.0f
                 ? s_resident_snap.ambient : 0.30f;
    if (s_resident_snap.light_active > 0.5f) {
        light_dir[0] = s_resident_snap.light_dir[0];
        light_dir[1] = s_resident_snap.light_dir[1];
        light_dir[2] = s_resident_snap.light_dir[2];
        light_dir[3] = 1.0f;
        light_col[0] = s_resident_snap.light_color[0];
        light_col[1] = s_resident_snap.light_color[1];
        light_col[2] = s_resident_snap.light_color[2];
    }
    qglUniform4fv(s_loc_light_dir, 1, light_dir);
    qglUniform4fv(s_loc_light_col, 1, light_col);
    qglUniform4fv(s_loc_fog_color, 1, gls.u_block.fog_color);
    qglUniform1f(s_loc_fog_on, (glr.fog_bits & GLS_FOG_GLOBAL) ? 1.0f : 0.0f);

    qglActiveTexture(GL_TEXTURE0);
    qglBindTexture(GL_TEXTURE_2D, s_lobe_tex);
    qglUniform1i(s_loc_lobes, 0);
    qglActiveTexture(GL_TEXTURE1);
    qglBindTexture(GL_TEXTURE_3D, s_noise_tex);
    qglUniform1i(s_loc_noise, 1);
    qglActiveTexture(GL_TEXTURE2);
    qglBindTexture(GL_TEXTURE_2D, s_region_tex);
    if (s_loc_regions >= 0)
        qglUniform1i(s_loc_regions, 2);
    qglActiveTexture(GL_TEXTURE0);
}

static int sv_stream_lane_for_mode_(void)
{
    if (s_draw_mode == SV_DRAW_SKY || s_draw_mode == SV_DRAW_WORLD)
        return SV_STREAM_DIRECT;
    if (sv_draw_is_capture_())
        return SV_STREAM_CAPTURE;
    return SV_STREAM_SECONDARY;
}

static bool sv_stream_slice_valid_(int lane, int first_instance, int count)
{
    const int lane_base = lane * s_index_cap;

    return lane >= 0 && lane < SV_STREAM_LANES && s_index_cap > 0
        && count > 0 && count <= s_index_cap
        && first_instance >= lane_base
        && first_instance - lane_base <= s_index_cap - count;
}

/* GL_ARRAY_BUFFER is already the resident index stream.  Keep this tiny seam
 * separate so an upload does not issue the same raw bind twice; the bind-only
 * late split half still uses the checked wrapper below. */
static void sv_set_index_stream_slice_bound_(int first_instance)
{
    const GLsizeiptr offset = (GLsizeiptr)first_instance * 2
                            * (GLsizeiptr)sizeof(GLfloat);

    qglBindVertexArray(s_vao);
    qglVertexAttribPointer(SV_ATTR_LOBE, 2, GL_FLOAT, GL_FALSE,
                           sizeof(GLfloat) * 2,
                           (const void *)(uintptr_t)offset);
    qglBindVertexArray(0);
}

static bool sv_bind_index_stream_slice_(int lane, int first_instance,
                                         int count)
{
    const GLsizeiptr offset = (GLsizeiptr)first_instance * 2
                            * (GLsizeiptr)sizeof(GLfloat);
    const GLsizeiptr used = (GLsizeiptr)count * 2
                          * (GLsizeiptr)sizeof(GLfloat);

    if (!sv_stream_slice_valid_(lane, first_instance, count)
        || !s_vao || !s_index_vbo || offset < 0
        || used > s_index_vbo_bytes - offset)
        return false;

    qglBindBuffer(GL_ARRAY_BUFFER, s_index_vbo);
    sv_set_index_stream_slice_bound_(first_instance);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

static bool sv_upload_index_stream_(const float *indices, int count,
                                    int *out_first_instance)
{
    GLsizeiptr used = (GLsizeiptr)count * 2
                    * (GLsizeiptr)sizeof(GLfloat);
    const int lane = sv_stream_lane_for_mode_();
    int first_instance;
    GLsizeiptr offset;

    if (out_first_instance)
        *out_first_instance = -1;

    first_instance = lane * s_index_cap;
    if (lane == SV_STREAM_CAPTURE) {
        if (s_capture_stream_frame != glr.drawframe) {
            s_capture_stream_frame = glr.drawframe;
            s_capture_stream_cursor = 0;
        }
        if (count > s_index_cap - s_capture_stream_cursor)
            s_capture_stream_cursor = 0;
        first_instance += s_capture_stream_cursor;
    }
    offset = (GLsizeiptr)first_instance * 2
           * (GLsizeiptr)sizeof(GLfloat);

    if (!indices || count <= 0 || count > s_index_cap
        || !s_vao || !s_index_vbo || lane < 0 || lane >= SV_STREAM_LANES
        || !sv_stream_slice_valid_(lane, first_instance, count)
        || offset < 0 || used > s_index_vbo_bytes - offset) {
        sv_draw_upload_failed_("index stream bundle invariant");
        return false;
    }

    /* The staged BufferData owns the validated three-arena store for the
     * resident lifetime.  Direct/secondary use their protected base; capture
     * pairs advance within their arena and retain the exact slice in a ticket.
     * Never orphan/resize after ACK.
     * Do not poll qglGetError here: desktop WGL may serialize each query with
     * the driver, and this path runs once per reflected plane.  All fallible
     * storage/name/format work was checked before resident publication; the
     * CPU invariants above bound this non-allocating prefix update. */
    qglBindBuffer(GL_ARRAY_BUFFER, s_index_vbo);
    qglBufferSubData(GL_ARRAY_BUFFER, offset, used, indices);
    sv_set_index_stream_slice_bound_(first_instance);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    if (lane == SV_STREAM_CAPTURE)
        s_capture_stream_cursor += count;
    if (s_draw_mode == SV_DRAW_SKY)
        s_direct_split_uploads++;
    else if (s_draw_mode == SV_DRAW_CAPTURE_SKY)
        s_mirror_split_uploads++;
    if (out_first_instance)
        *out_first_instance = first_instance;
    sv_draw_upload_succeeded_();
    return true;
}

/* One scissored production draw so a lazy backend variant is materialised in
 * the visible preparation window, never on the first gameplay frame. */
static void sv_warm_draw_(void)
{
    GLint sc[4] = { gls.viewport[0], gls.viewport[1], 1, 1 };
    float idx[2] = { 0.0f, 1.0f };

    if (!R_AvfxSurfaceVolumes_DrawArmed())
        return;
    if (!sv_upload_index_stream_(idx, 1, NULL)) {
        sv_state_restore_(false);
        return;
    }
    qglUseProgram(s_program);
    qglBindVertexArray(s_vao);
    sv_bind_uniforms_(sv_quality_steps_(s_resident_snap.quality));

    qglEnable(GL_SCISSOR_TEST);
    qglScissor(sc[0], sc[1], sc[2], sc[3]);
    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_FALSE);
    qglDisable(GL_CULL_FACE);
    qglEnable(GL_BLEND);
    qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    R_AvfxBindSceneColorDrawBuffer_();
    qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, 1);
    qglDisable(GL_SCISSOR_TEST);
    sv_state_restore_(false);

    if (!s_from_binary && s_program)
        GL_ShaderBinarySaveNamed("avfx_surface_volumes", s_program,
                                 sv_pass_vs, sv_pass_fs);
}

void R_AvfxSurfaceVolumes_Draw(void)
{
    const int entry_mode = s_draw_mode;
    /* A successful early half owns its resident textures/VBO until the late
     * consumer has validated and drawn the protected lane.  Snapshot publish
     * normally happens outside this interval, but deferring a replacement is
     * the runtime invariant that makes the ticket exact rather than timing-
     * dependent.  The newer generation remains pending for the next draw. */
    const bool protect_resident_bundle = s_direct_split.pending
                                      || s_capture_sky_pending
                                      || entry_mode == SV_DRAW_CAPTURE_WORLD;
    const bsp_t *bsp;
    vec3_t cull_vieworg;
    uint64_t t0;
    int visible = 0, vis_regions = 0, starved = 0;
    int stream_first_instance = -1;
    unsigned capture_candidates = 0;
    float projected = 0.0f;

    s_draw_submitted_this_call = false;
    s_draw_submitted_count = 0;
    s_draw_submitted_first_instance = -1;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;

    sv_secondary_begin_frame_();
    if (sv_draw_is_direct_selection_()
        && !(s_draw_mode == SV_DRAW_DIRECT && s_direct_split.pending)) {
        /* The late WORLD half enters as DIRECT while its paired ticket is
         * pending; the frame's real selection stats were already recorded by
         * the early SKY half.  Wiping them here made every split frame read
         * `0 lobes / 0 px / 1 draws` in the diagnostics while the smoke was
         * plainly on screen (cold-saved leg, 2026-08-15). */
        s_last_visible_regions = 0;
        s_last_starved_regions = 0;
        s_last_visible_lobes = 0;
        s_last_projected_px = 0.0f;
        s_last_draws = 0;
        s_last_upload_bytes = 0;
        s_last_cpu_us = 0;
        s_cull_frustum = s_cull_pvs = s_cull_area = s_cull_budget = 0;
    }

    if (glr.fd.rdflags & RDF_NOWORLDMODEL) {
        sv_draw_call_finish_(entry_mode);
        return;
    }
    /* Stage any newer structural/control generation beside the resident one.
     * A failure is latched, but the committed bundle remains drawable. */
    {
        int want_cap = s_snap.max_lobes;
        int qcap = sv_quality_cap_(s_snap.quality);
        if (want_cap > qcap)
            want_cap = qcap;
        if (want_cap > SV_MAX_LOBES_HARD)
            want_cap = SV_MAX_LOBES_HARD;
        if (want_cap < 64)
            want_cap = 64;
        bool pending = !s_have_resident
                    || s_res_generation != s_snap.generation
                    || s_res_identity != s_snap.identity_key
                    || s_res_world != gl_static.world.cache
                    || want_cap != s_built_cap
                    || s_resident_snap.quality != s_snap.quality;
        if (!protect_resident_bundle
            && pending && s_have_snap && s_snap.requested
            && gl_static.world.cache && !sv_context_missing_reason_())
            sv_build_candidates_();
        if (!R_AvfxSurfaceVolumes_DrawArmed()) {
            sv_draw_call_finish_(entry_mode);
            return;
        }
    }
    /* Scalar-only rows are a smaller transaction: build a complete replacement
     * texture, then publish both texture and owned rows together. */
    if (!protect_resident_bundle
        && s_res_generation == s_snap.generation
        && s_res_identity == s_snap.identity_key
        && s_resident_snap.num_regions == s_snap.num_regions
        && s_res_params != s_snap.params_generation) {
        bool params_failure_latched =
            s_params_fail_generation == s_snap.generation
            && s_params_fail_identity == s_snap.identity_key
            && s_params_fail_params == s_snap.params_generation
            && s_params_fail_world == gl_static.world.cache;
        if (!params_failure_latched) {
            sv_capture_source_t *staged_sources = NULL;
            const bool sources_ok =
                sv_stage_capture_sources_(&s_snap, &staged_sources);
            if (sources_ok && sv_replace_region_params_(&s_snap)) {
                /* Every fallible CPU/GL stage completed.  The remaining
                 * pointer/copy publication cannot strand half-new params. */
                memcpy(s_resident_regions, s_snap.regions,
                       sizeof(*s_resident_regions)
                       * (size_t)s_snap.num_regions);
                free(s_capture_sources);
                s_capture_sources = staged_sources;
                s_num_capture_sources = s_snap.num_sources;
                s_sky_exit_sources = 0;
                for (int source = 0; source < s_num_capture_sources; source++)
                    if (s_capture_sources[source].sky_exit)
                        s_sky_exit_sources++;
                s_has_sky_exit = s_sky_exit_sources > 0;
                Q_assert(s_snap.has_sky_exit == s_has_sky_exit);
                sv_refresh_resident_capture_bounds_(
                    &s_snap, s_capture_sources, s_num_capture_sources);
                s_resident_snap.params_generation = s_snap.params_generation;
                s_resident_snap.has_sky_exit = s_snap.has_sky_exit;
                s_params_fail_generation = 0;
                s_params_fail_identity = 0;
                s_params_fail_params = 0;
                s_params_fail_world = NULL;
                s_params_fail_reason = NULL;
            } else {
                free(staged_sources);
                s_params_fail_generation = s_snap.generation;
                s_params_fail_identity = s_snap.identity_key;
                s_params_fail_params = s_snap.params_generation;
                s_params_fail_world = gl_static.world.cache;
                s_params_fail_reason = sources_ok
                    ? "region params upload" : "capture source envelope";
            }
        }
    }

    t0 = Sys_Microseconds();
    bsp = gl_static.world.cache;

    size_t required_index_bytes = sizeof(float) * 2 * (size_t)s_num_lobes;
    if (!s_index_scratch || s_index_cap < s_num_lobes
        || s_index_vbo_bytes
           < (GLsizeiptr)(required_index_bytes * SV_STREAM_LANES)) {
        sv_draw_upload_failed_("index stream bundle invariant");
        sv_draw_call_finish_(entry_mode);
        return;
    }

    /* Consume a successful early direct ticket exactly once.  The protected
     * lane is immutable until this matching late call; a stale identity fails
     * closed to the original unsplit depth-tested draw. */
    if (entry_mode == SV_DRAW_DIRECT && s_direct_split.pending) {
        const bool match = sv_split_identity_matches_(
            s_direct_sky_drawframe, s_direct_split.generation,
            s_direct_split.identity, s_direct_split.params,
            s_direct_split.world, s_direct_split.count);
        s_direct_split.pending = false;
        if (s_direct_sky_drawframe == glr.drawframe && match) {
            Q_assert(s_direct_sky_drawframe == glr.drawframe);
            Q_assert(s_direct_split.count > 0
                     && s_direct_split.count <= s_index_cap);
            s_draw_mode = SV_DRAW_WORLD;
            s_draw_use_preuploaded = true;
            s_draw_preuploaded_count = s_direct_split.count;
            s_draw_preuploaded_lane = SV_STREAM_DIRECT;
            s_draw_preuploaded_first_instance = 0;
        } else {
            s_sky_pair_mismatches++;
        }
    } else if (entry_mode == SV_DRAW_CAPTURE_WORLD) {
        const bool identity_match = sv_split_identity_matches_(
            s_capture_split.drawframe, s_capture_split.generation,
            s_capture_split.identity, s_capture_split.params,
            s_capture_split.world, s_capture_split.count);
        const bool capture_match = identity_match
            && sv_stream_slice_valid_(SV_STREAM_CAPTURE,
                                      s_capture_split.first_instance,
                                      s_capture_split.count)
            && s_capture_split.width == s_draw_capture_width
            && s_capture_split.height == s_draw_capture_height
            && sv_scissor_equal_(s_capture_split.scissor_valid,
                                 s_capture_split.scissor,
                                 s_draw_capture_scissor_valid,
                                 s_draw_capture_scissor)
            && !memcmp(s_capture_split.proj, gls.proj_matrix,
                       sizeof(s_capture_split.proj))
            && !memcmp(s_capture_split.view, glr.viewmatrix,
                       sizeof(s_capture_split.view))
            && !memcmp(s_capture_split.vieworg, glr.fd.vieworg,
                       sizeof(s_capture_split.vieworg));
        if (capture_match) {
            Q_assert(s_capture_split.count > 0
                     && s_capture_split.count <= s_index_cap);
            s_draw_use_preuploaded = true;
            s_draw_preuploaded_count = s_capture_split.count;
            s_draw_preuploaded_lane = SV_STREAM_CAPTURE;
            s_draw_preuploaded_first_instance =
                s_capture_split.first_instance;
        } else {
            s_sky_pair_mismatches++;
            s_draw_mode = SV_DRAW_CAPTURE;
        }
    }

    if (s_draw_use_preuploaded) {
        visible = s_draw_preuploaded_count;
    } else {
    VectorCopy(glr.fd.vieworg, cull_vieworg);
    if (s_draw_mode == SV_DRAW_RECEIVER)
        VectorCopy(s_draw_reflect_vieworg, cull_vieworg);

    /* --- region visibility: user LOD + uniform density budget ------------ */
    /* PO contract (2026-08-13): a drawn figure keeps its WHOLE SHAPE.
     *   - the user LOD cvar shows/hides WHOLE figures by distance, each fading
     *     completely at its cutoff — never in pieces;
     *   - the GPU/coverage budget adjusts DENSITY: it draws a golden-ratio
     *     subsample of a figure's lobes, which is uniform across the whole
     *     painted area and the whole life cycle — lighter steam, same shape.
     *     (The carved part-figures the PO filmed were a LINEAR prefix that
     *     covered only the first painted sources.) */
    static const float lod_maxd[4] = { 0.0f, 768.0f, 1792.0f, 4096.0f };
    float maxd = lod_maxd[s_resident_snap.lod & 3];

    float screen_h = (float)(glr.scene_height > 0 ? glr.scene_height
                                                  : glr.fd.height);
    float half_fov = tanf(DEG2RAD(glr.fd.fov_y) * 0.5f);
    float proj_factor = (half_fov > 0.01f) ? (screen_h * 0.5f / half_fov)
                                           : screen_h;
    /* This is a PER-REGION projected-coverage density.  The legacy
     * gpu_budget_ms field is a dimensionless per-shape density control here,
     * not elapsed GPU time.  It deliberately has no timer/backend/visible-
     * count/document-count input: adding B cannot change any input used by A. */
    /* A projected lobe radius scales with scene height under the vertical FOV,
     * hence its pixel area scales with height squared.  Scale the allowance by
     * that same normalized scene area: take is invariant under resolution and
     * render scale (including 1280x720 versus 5156x2160).  Reference heights
     * retain the accepted calibrations: Low/Balanced/High at 720, Ultra at
     * 2160.  No viewport width or visible/document count participates. */
    float density_px_per_unit = s_resident_snap.quality >= 3
                              ? 276269.0f : 291200.0f;
    float density_reference_h = s_resident_snap.quality >= 3
                              ? 2160.0f : 720.0f;
    float normalized_scene_area = screen_h / density_reference_h;
    normalized_scene_area *= normalized_scene_area;
    float budget_px = density_px_per_unit
                    * sv_clampf_(s_resident_snap.gpu_budget_ms, 0.10f, 4.00f)
                    * normalized_scene_area;

    /* Order regions back-to-front for correct blending. */
    struct {
        int idx;
        float dist;
        float lobe_px;
        float lod_fade;
    } order[SV_REGION_TEX_H];
    int n_order = 0;
    for (int i = 0; i < s_num_cands && n_order < SV_REGION_TEX_H; i++) {
        float dist = 0.0f;
        if (!sv_region_visible_(&s_cands[i], bsp, cull_vieworg, &dist))
            continue;
        if (maxd > 0.0f && dist > maxd) {
            s_cull_budget++;              /* reported as the LOD cull */
            continue;
        }
        int at = n_order++;
        while (at > 0 && order[at - 1].dist < dist) {
            order[at] = order[at - 1];
            at--;
        }
        order[at].idx = i;
        order[at].dist = dist;
    }

    /* Compute only view-local facts for each region.  There is intentionally no
     * sum over the visible set: adding B must not change any input used by A. */
    for (int o = 0; o < n_order; o++) {
        const sv_cand_region_t *cr = &s_cands[order[o].idx];
        const r_avfx_sv_region_t *rr =
            &s_resident_snap.regions[cr->snap_index];
        float dist = order[o].dist;
        if (dist < 1.0f)
            dist = 1.0f;
        float lod_fade = 1.0f;
        if (maxd > 0.0f)
            lod_fade = 1.0f - Q_clipf((dist - maxd * 0.8f) / (maxd * 0.2f),
                                      0.0f, 1.0f);
        float mean_lobe_r = 24.0f * rr->source_width * 0.775f * rr->size
                          * (1.0f + rr->spread * 0.2f);
        float r_px = mean_lobe_r * proj_factor / dist;
        float lobe_px = 3.14159f * r_px * r_px;
        if (lobe_px < 1.0f)
            lobe_px = 1.0f;
        order[o].lobe_px = lobe_px;
        order[o].lod_fade = lod_fade;
    }

    if (sv_draw_is_direct_selection_()) {
        memset(s_last_region_draw, 0, sizeof(s_last_region_draw));
        memset(s_last_region_optical, 0, sizeof(s_last_region_optical));
        memset(s_last_region_lod_fade, 0, sizeof(s_last_region_lod_fade));
    }

    for (int o = 0; o < n_order; o++) {
        const sv_cand_region_t *cr = &s_cands[order[o].idx];

        /* The WHOLE figure fades together over the last fifth before its LOD
         * cutoff: camera motion dissolves a figure, never pops or carves it. */
        float lod_fade = order[o].lod_fade;
        if (lod_fade <= 0.0f) {
            s_cull_budget++;
            continue;
        }

        /* Uniform-density budget: how many of the figure's lobes fit the
         * projected-coverage allowance.  The subsample is golden-ratio in
         * space and time (see the candidate builder), so any count keeps the
         * whole shape. */
        float lobe_px = order[o].lobe_px;
        float region_scale = lobe_px * (float)cr->num_lobes > budget_px
                           ? budget_px / (lobe_px * (float)cr->num_lobes) : 1.0f;
        region_scale = Q_clipf(region_scale, 0.0f, 1.0f);
        int take = (int)((float)cr->num_lobes * region_scale + 0.5f);
        if (take <= 0 && budget_px > 0.0f)
            take = 1;
        if (take > cr->num_lobes)
            take = cr->num_lobes;
        if (take > cr->num_lobes)
            take = cr->num_lobes;
        if (take <= 0) {
            /* Not an LOD retire: this region is on screen and eligible. */
            starved++;
            s_cull_budget++;
            continue;
        }
        if (sv_draw_is_capture_()) {
            capture_candidates += (unsigned)take;
            s_capture_candidate_lobes += (unsigned)take;
        }
        if (sv_draw_is_direct_selection_()
            && cr->snap_index >= 0 && cr->snap_index < SV_REGION_TEX_H) {
            s_last_region_draw[cr->snap_index] = take;
            s_last_region_optical[cr->snap_index] = 1.0f;
            s_last_region_lod_fade[cr->snap_index] = lod_fade;
        }
        {
            /* The retiring quarter of the subsample fades, so a density change
             * dissolves lobes rather than blinking them. */
            float tail = (float)take * 0.25f;
            if (tail < 1.0f)
                tail = 1.0f;
            for (int k = 0; k < take && visible < s_num_lobes; k++) {
                float fade = ((float)(take - k)) / tail;
                if (fade > 1.0f)
                    fade = 1.0f;
                const int lobe_index = cr->first_lobe + k;
                /* CAPTURE-only lossless rejection.  Keep the accepted prefix,
                 * original k/fade and order; never backfill from k>=take. */
                if (sv_draw_is_capture_() && s_lobe_sources
                    && lobe_index >= 0 && lobe_index < s_num_lobes
                    && sv_capture_source_outside_(
                        s_lobe_sources[lobe_index])) {
                    s_capture_lobes_rejected++;
                    continue;
                }
                s_index_scratch[visible * 2]     = (float)lobe_index;
                s_index_scratch[visible * 2 + 1] = fade * lod_fade;
                visible++;
            }
        }
        projected += lobe_px * (float)take;
        vis_regions++;
    }
    }

    if (visible <= 0) {
        if (sv_draw_is_direct_selection_()) {
            s_last_cpu_us = (unsigned)(Sys_Microseconds() - t0);
            s_last_starved_regions = starved;
            if (!s_first_direct_captured) {
                memcpy(s_first_region_draw, s_last_region_draw,
                       sizeof(s_first_region_draw));
                memcpy(s_first_region_optical, s_last_region_optical,
                       sizeof(s_first_region_optical));
                memcpy(s_first_region_lod_fade, s_last_region_lod_fade,
                       sizeof(s_first_region_lod_fade));
                s_first_direct_captured = true;
            }
        } else if (sv_draw_is_capture_()
                   && capture_candidates > 0) {
            s_capture_empty_draws++;
        }
        sv_draw_call_finish_(entry_mode);
        return;
    }

    if (!s_draw_use_preuploaded) {
        if (s_draw_mode == SV_DRAW_SKY)
            s_direct_split_selections++;
        else if (s_draw_mode == SV_DRAW_CAPTURE_SKY)
            s_mirror_split_selections++;
    }

    /* Early/fallback draws upload once into their mode-owned fixed lane.  A
     * matching late half only rebinds that protected lane: no reselection and
     * no second BufferSubData. */
    bool stream_ready;
    if (s_draw_use_preuploaded) {
        stream_first_instance = s_draw_preuploaded_first_instance;
        stream_ready = sv_bind_index_stream_slice_(s_draw_preuploaded_lane,
                                                    stream_first_instance,
                                                    visible);
    } else {
        stream_ready = sv_upload_index_stream_(s_index_scratch, visible,
                                               &stream_first_instance);
    }
    if (!stream_ready) {
        if (sv_draw_is_direct_selection_()) {
            memset(s_last_region_draw, 0, sizeof(s_last_region_draw));
            memset(s_last_region_optical, 0, sizeof(s_last_region_optical));
            memset(s_last_region_lod_fade, 0,
                   sizeof(s_last_region_lod_fade));
            s_last_cpu_us = (unsigned)(Sys_Microseconds() - t0);
        }
        if (s_draw_use_preuploaded)
            s_sky_pair_mismatches++;
        sv_state_restore_(sv_draw_uses_split_stencil_());
        sv_draw_call_finish_(entry_mode);
        return;                         /* never draw stale/undefined indices */
    }

    if (sv_draw_is_direct_selection_()) {
        if (!s_first_direct_captured) {
            memcpy(s_first_region_draw, s_last_region_draw,
                   sizeof(s_first_region_draw));
            memcpy(s_first_region_optical, s_last_region_optical,
                   sizeof(s_first_region_optical));
            memcpy(s_first_region_lod_fade, s_last_region_lod_fade,
                   sizeof(s_first_region_lod_fade));
            s_first_direct_captured = true;
        }
        s_last_cpu_us = (unsigned)(Sys_Microseconds() - t0);
        s_last_visible_regions = vis_regions;
        s_last_starved_regions = starved;
        s_last_visible_lobes = visible;
        s_last_projected_px = projected;
        s_last_upload_bytes = (unsigned)(visible * 2 * (int)sizeof(float));
    }

    /* The early SKY half runs INSIDE GL_DrawWorld, i.e. inside the engine's
     * GPUT_WORLD query; opening our own timer there NESTS disjoint queries —
     * ANGLE/D3D11 then returns zero samples and WGL returns garbage (perf
     * legs 2026-08-15).  The late WORLD half runs outside and carries the
     * pass's own timing for the budget controller. */
    bool timed = sv_draw_is_direct_() && s_draw_mode != SV_DRAW_SKY
              && sv_timer_begin_();
    uint64_t draw_t0 = Sys_Microseconds();

    const int draw_steps = sv_quality_steps_(s_resident_snap.quality);
    if (!sv_draw_is_direct_()) {
        s_secondary_draws++;
        s_secondary_steps += (unsigned)draw_steps;
        s_secondary_lobes += (unsigned)visible;
        if (sv_draw_is_capture_())
            s_capture_submitted_lobes += (unsigned)visible;
    }

    qglUseProgram(s_program);
    qglBindVertexArray(s_vao);
    sv_bind_uniforms_(draw_steps);

    if (s_draw_mode == SV_DRAW_RECEIVER || s_draw_mode == SV_DRAW_SKY
        || s_draw_mode == SV_DRAW_CAPTURE_SKY)
        qglDisable(GL_DEPTH_TEST);
    else
        qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_FALSE);            /* translucent: never an occluder */
    qglDisable(GL_CULL_FACE);
    if (s_draw_mode == SV_DRAW_SKY
        || s_draw_mode == SV_DRAW_CAPTURE_SKY) {
        /* Match the accepted mist/surface-lift partition exactly.  SKY|SHIP
         * excludes a celestial ship from the depthless early half; the late
         * NOTEQUAL test intentionally reads SKY only.  Therefore SKY+SHIP is
         * rejected by BOTH volume halves and remains owned by the opaque ship
         * drawn between them -- it is not an uncovered screen partition. */
        qglEnable(GL_STENCIL_TEST);
        qglStencilMask(0x00);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_SKY,
                       AVFX_STENCIL_BIT_SKY | AVFX_STENCIL_BIT_SHIP);
    } else if (s_draw_mode == SV_DRAW_WORLD) {
        /* The ticket validation above is authoritative; keep this same-frame
         * guard at the actual state transition as a second fail-closed runtime
         * assertion against a future ordering regression. */
        if (s_direct_sky_drawframe == glr.drawframe) {
            qglEnable(GL_STENCIL_TEST);
            qglStencilMask(0x00);
            qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
            qglStencilFunc(GL_NOTEQUAL, AVFX_STENCIL_BIT_SKY,
                           AVFX_STENCIL_BIT_SKY);
        } else {
            qglDisable(GL_STENCIL_TEST);
            s_sky_pair_mismatches++;
        }
    } else if (s_draw_mode == SV_DRAW_CAPTURE_WORLD) {
        qglEnable(GL_STENCIL_TEST);
        qglStencilMask(0x00);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        qglStencilFunc(GL_NOTEQUAL, AVFX_STENCIL_BIT_SKY,
                       AVFX_STENCIL_BIT_SKY);
    } else if (s_draw_mode != SV_DRAW_RECEIVER) {
        qglDisable(GL_STENCIL_TEST);
    }
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglEnable(GL_BLEND);
    qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   /* premultiplied */
    /* Raw pass bypasses GL_StateBits: route back to COLOR0 only so a live
     * volfog MRT draw-buffer list (native win32wgl, sticky per-FBO) cannot
     * corrupt this output or the volfog packed depth. */
    if (!sv_draw_is_capture_())
        R_AvfxBindSceneColorDrawBuffer_();

    qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, visible);
    s_draw_submitted_this_call = true;
    s_draw_submitted_count = visible;
    s_draw_submitted_first_instance = stream_first_instance;
    GL_GpuTimerMarkWork(1);
    if (s_draw_mode == SV_DRAW_DIRECT) {
        s_last_draws = 1;
        s_frames_drawn++;
        if (visible > s_peak_visible_lobes)
            s_peak_visible_lobes = visible;
    } else if (s_draw_mode == SV_DRAW_SKY) {
        s_last_draws = 1;
        s_direct_sky_draws++;
        if (visible > s_peak_visible_lobes)
            s_peak_visible_lobes = visible;
    } else if (s_draw_mode == SV_DRAW_WORLD) {
        s_last_draws++;
        s_direct_world_draws++;
        s_frames_drawn++;
    } else if (s_draw_mode == SV_DRAW_CAPTURE_SKY) {
        s_mirror_sky_draws++;
    } else if (s_draw_mode == SV_DRAW_CAPTURE_WORLD) {
        s_mirror_world_draws++;
    }
    c.trisDrawn += 2 * visible;

    unsigned draw_us = (unsigned)(Sys_Microseconds() - draw_t0);
    sv_timer_end_(timed);
    sv_state_restore_(sv_draw_uses_split_stencil_());

    /* One-shot post-draw program-binary persistence (S-MAT-A pattern): if the
     * FIRST real production draw stalled long enough to be a lazy ANGLE-D3D11
     * pixel-executable compile, capture it once so the next launch is warm. */
    {
        static bool saved;
        if (sv_draw_is_direct_() && !saved
            && draw_us > SV_VARIANT_SAVE_US && !s_from_binary && s_program) {
            saved = true;
            GL_ShaderBinarySaveNamed("avfx_surface_volumes", s_program,
                                     sv_pass_vs, sv_pass_fs);
            Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "post-draw program binary saved "
                       "after %u us first-draw stall\n", draw_us);
        }
    }
    sv_draw_call_finish_(entry_mode);
}

bool R_AvfxSurfaceVolumes_SkyPassWanted(void)
{
    return s_resident_snap.has_sky_exit && s_has_sky_exit
        && R_AvfxSurfaceVolumes_DrawArmed();
}

bool R_AvfxSurfaceVolumes_DrawSkyPass(void)
{
    if (s_direct_split.pending) {
        /* Two early slots without the one late consumer are an ordering bug;
         * never let the old authorization leak into a new drawframe. */
        s_sky_pair_mismatches++;
        s_direct_split.pending = false;
    }
    s_sky_gate_calls++;
    if (!R_AvfxSurfaceVolumes_SkyPassWanted()) { s_sky_gate_wanted++; return false; }
    if (!R_AvfxSkyStencil_DrawTargetAvailable()) { s_sky_gate_target++; return false; }
    if (!glr.avfx_sky_stencil_alive) { s_sky_gate_alive++; return false; }
    /* NO skyfaces/visibility latch here: with the AVFX shader sky path the
     * classic counter is 0 while the SKY stencil is real.  The stencil test
     * is the coverage gate; an indoor view simply covers zero pixels. */

    s_draw_mode = SV_DRAW_SKY;
    R_AvfxSurfaceVolumes_Draw();
    s_draw_mode = SV_DRAW_DIRECT;
    if (!s_draw_submitted_this_call) {
        s_sky_gate_nosubmit++;
        return false;
    }

    Q_assert(s_draw_submitted_count > 0
             && s_draw_submitted_count <= s_index_cap);
    Q_assert(s_draw_submitted_first_instance == 0);
    Q_assert(s_direct_split_selections == s_direct_split_uploads);
    s_direct_split.pending = true;
    s_direct_sky_drawframe = glr.drawframe;
    s_direct_split.drawframe = s_direct_sky_drawframe;
    s_direct_split.generation = s_res_generation;
    s_direct_split.identity = s_res_identity;
    s_direct_split.params = s_res_params;
    s_direct_split.world = s_res_world;
    s_direct_split.count = s_draw_submitted_count;
    return s_draw_submitted_this_call;
}

static void sv_capture_scope_begin_(const GLint receiver_scissor[4],
                                    int width, int height)
{
    Vector4Clear(s_draw_reflect_plane);
    s_draw_alpha = 1.0f;
    s_draw_capture_scissor_valid = receiver_scissor && width > 0 && height > 0
        && receiver_scissor[0] >= 0 && receiver_scissor[1] >= 0
        && receiver_scissor[2] > 0 && receiver_scissor[3] > 0
        && receiver_scissor[0] <= width && receiver_scissor[1] <= height
        && receiver_scissor[2] <= width - receiver_scissor[0]
        && receiver_scissor[3] <= height - receiver_scissor[1];
    if (s_draw_capture_scissor_valid) {
        memcpy(s_draw_capture_scissor, receiver_scissor,
               sizeof(s_draw_capture_scissor));
        s_draw_capture_width = width;
        s_draw_capture_height = height;
        /* Preserve the exact separate float operations used by the shader;
         * combining VP on CPU would have a different rounding history. */
        memcpy(s_draw_capture_proj, gls.proj_matrix,
               sizeof(s_draw_capture_proj));
        memcpy(s_draw_capture_view, glr.viewmatrix,
               sizeof(s_draw_capture_view));
        if (++s_draw_capture_source_stamp == 0) {
            for (int source = 0; source < s_num_capture_sources; source++)
                s_capture_sources[source].test_stamp = 0;
            s_draw_capture_source_stamp = 1;
        }
    } else {
        memset(s_draw_capture_scissor, 0, sizeof(s_draw_capture_scissor));
        s_draw_capture_width = width;
        s_draw_capture_height = height;
        memcpy(s_draw_capture_proj, gls.proj_matrix,
               sizeof(s_draw_capture_proj));
        memcpy(s_draw_capture_view, glr.viewmatrix,
               sizeof(s_draw_capture_view));
    }
}

static void sv_capture_scope_end_(void)
{
    s_draw_mode = SV_DRAW_DIRECT;
    s_draw_capture_scissor_valid = false;
    memset(s_draw_capture_scissor, 0, sizeof(s_draw_capture_scissor));
    memset(s_draw_capture_proj, 0, sizeof(s_draw_capture_proj));
    memset(s_draw_capture_view, 0, sizeof(s_draw_capture_view));
    s_draw_capture_width = 0;
    s_draw_capture_height = 0;
}

bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(
    const GLint receiver_scissor[4], int width, int height)
{
    if (s_capture_sky_pending) {
        s_sky_pair_mismatches++;
    }
    s_capture_sky_pending = false;
    s_msky_gate_calls++;
    if (!R_AvfxSurfaceVolumes_SkyPassWanted()) { s_msky_gate_wanted++; return false; }
    if (!R_AvfxSkyStencil_DrawTargetAvailable()) { s_msky_gate_target++; return false; }
    if (!glr.avfx_sky_stencil_alive) { s_msky_gate_alive++; return false; }

    sv_capture_scope_begin_(receiver_scissor, width, height);
    s_draw_mode = SV_DRAW_CAPTURE_SKY;
    R_AvfxSurfaceVolumes_Draw();
    if (!s_draw_submitted_this_call)
        s_msky_gate_nosubmit++;
    if (s_draw_submitted_this_call) {
        Q_assert(s_draw_submitted_count > 0
                 && s_draw_submitted_count <= s_index_cap);
        Q_assert(sv_stream_slice_valid_(SV_STREAM_CAPTURE,
                                       s_draw_submitted_first_instance,
                                       s_draw_submitted_count));
        Q_assert(s_mirror_split_selections == s_mirror_split_uploads);
        s_capture_sky_pending = true;
        s_capture_split.drawframe = glr.drawframe;
        s_capture_split.generation = s_res_generation;
        s_capture_split.identity = s_res_identity;
        s_capture_split.params = s_res_params;
        s_capture_split.world = s_res_world;
        s_capture_split.count = s_draw_submitted_count;
        s_capture_split.first_instance = s_draw_submitted_first_instance;
        s_capture_split.scissor_valid = s_draw_capture_scissor_valid;
        memcpy(s_capture_split.scissor, s_draw_capture_scissor,
               sizeof(s_capture_split.scissor));
        s_capture_split.width = s_draw_capture_width;
        s_capture_split.height = s_draw_capture_height;
        memcpy(s_capture_split.proj, gls.proj_matrix,
               sizeof(s_capture_split.proj));
        memcpy(s_capture_split.view, glr.viewmatrix,
               sizeof(s_capture_split.view));
        VectorCopy(glr.fd.vieworg, s_capture_split.vieworg);
    }
    const bool submitted = s_draw_submitted_this_call;
    sv_capture_scope_end_();
    return submitted;
}

void R_AvfxSurfaceVolumes_DrawReceiverReflection(const vec3_t normal,
                                                  float dist,
                                                  float strength)
{
    if (!normal || strength <= 0.001f)
        return;
    s_draw_mode = SV_DRAW_RECEIVER;
    VectorCopy(normal, s_draw_reflect_plane);
    s_draw_reflect_plane[3] = dist;
    sv_reflect_point_(normal, dist, glr.fd.vieworg,
                      s_draw_reflect_vieworg);
    s_draw_alpha = Q_clipf(strength, 0.0f, 1.0f);
    R_AvfxSurfaceVolumes_Draw();
    s_draw_mode = SV_DRAW_DIRECT;
    Vector4Clear(s_draw_reflect_plane);
    VectorClear(s_draw_reflect_vieworg);
    s_draw_alpha = 1.0f;
}

void R_AvfxSurfaceVolumes_DrawMirrorCapture(const GLint receiver_scissor[4],
                                             int width, int height)
{
    sv_capture_scope_begin_(receiver_scissor, width, height);
    const bool paired = s_capture_sky_pending;
    s_capture_sky_pending = false;       /* one-shot ticket, consumed pre-draw */
    s_draw_mode = paired ? SV_DRAW_CAPTURE_WORLD : SV_DRAW_CAPTURE;
    R_AvfxSurfaceVolumes_Draw();
    sv_capture_scope_end_();
}

/* ===================================================================== */
/* Diagnostics + lifecycle                                               */
/* ===================================================================== */

void R_AvfxSurfaceVolumes_Info(r_avfx_sv_info_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->backend_es          = gl_config.ver_es ? 1 : 0;
    out->program             = (int)s_program;
    out->from_binary         = s_from_binary;
    out->noise_tex           = (int)s_noise_tex;
    out->noise_dim           = s_noise_dim;
    out->lobe_tex            = (int)s_lobe_tex;
    out->index_vbo           = (int)s_index_vbo;
    out->resident_generation = s_res_generation;
    out->resident_identity   = s_res_identity;
    out->total_lobes         = s_num_lobes;
    out->candidate_regions   = s_num_cands;
    out->visible_regions     = s_last_visible_regions;
    out->starved_regions     = s_last_starved_regions;
    out->visible_lobes       = s_last_visible_lobes;
    out->projected_pixels    = s_last_projected_px;
    out->draw_calls          = s_last_draws;
    out->upload_bytes        = s_last_upload_bytes;
    out->cpu_us              = s_last_cpu_us;
    out->gpu_us              = s_last_gpu_us;
    out->timer_results       = s_timer_results;
    out->cull_frustum        = s_cull_frustum;
    out->cull_pvs            = s_cull_pvs;
    out->cull_area           = s_cull_area;
    out->cull_budget         = s_cull_budget;
    out->frames_drawn        = s_frames_drawn;
    out->peak_visible_lobes  = s_peak_visible_lobes;
    out->secondary_draws     = s_secondary_draws;
    out->secondary_steps     = s_secondary_steps;
    out->secondary_lobes     = s_secondary_lobes;
    out->capture_scissor_tests = s_capture_scissor_tests;
    out->cull_scissor        = s_cull_scissor;
    out->cull_capture_clip   = s_cull_capture_clip;
    out->capture_candidate_lobes = s_capture_candidate_lobes;
    out->capture_submitted_lobes = s_capture_submitted_lobes;
    out->capture_source_tests = s_capture_source_tests;
    out->capture_source_rejects = s_capture_source_rejects;
    out->capture_lobes_rejected = s_capture_lobes_rejected;
    out->capture_empty_draws = s_capture_empty_draws;
    out->sky_exit_sources = s_sky_exit_sources;
    out->direct_sky_draws = s_direct_sky_draws;
    out->direct_world_draws = s_direct_world_draws;
    out->mirror_sky_draws = s_mirror_sky_draws;
    out->mirror_world_draws = s_mirror_world_draws;
    out->direct_split_selections = s_direct_split_selections;
    out->direct_split_uploads = s_direct_split_uploads;
    out->mirror_split_selections = s_mirror_split_selections;
    out->mirror_split_uploads = s_mirror_split_uploads;
    out->sky_pair_mismatches = s_sky_pair_mismatches;
    out->sky_gate_calls   = s_sky_gate_calls;
    out->sky_gate_wanted  = s_sky_gate_wanted;
    out->sky_gate_target  = s_sky_gate_target;
    out->sky_gate_alive   = s_sky_gate_alive;
    out->sky_gate_fwdvis  = s_sky_gate_fwdvis;
    out->sky_gate_nosubmit = s_sky_gate_nosubmit;
    out->msky_gate_calls  = s_msky_gate_calls;
    out->msky_gate_wanted = s_msky_gate_wanted;
    out->msky_gate_target = s_msky_gate_target;
    out->msky_gate_alive  = s_msky_gate_alive;
    out->msky_gate_nosubmit = s_msky_gate_nosubmit;
    out->prepare_requests    = s_prepare_requests;
    out->prepares_run        = s_prepares_run;
    out->retries_blocked     = s_retries_blocked;
    out->draw_armed          = R_AvfxSurfaceVolumes_DrawArmed();
    out->not_armed_reason    = out->draw_armed ? NULL : sv_not_armed_reason_();
    if (s_failed || s_build_fail_generation)
        out->fail_reason = s_fail_reason;
    else if (s_params_fail_reason)
        out->fail_reason = s_params_fail_reason;
    else
        out->fail_reason = s_draw_fail_reason;
}

/* FNV-1a is diagnostic here, not a renderer cache key.  Hash every LOCAL
 * structural value in candidate order, but deliberately omit the global pool
 * offset and the snapshot row: adding an unrelated region may move storage,
 * while the old region's actual procedural population must stay identical. */
static uint64_t sv_region_candidate_hash_(const sv_cand_region_t *cr)
{
    const uint64_t basis = 0xcbf29ce484222325ull;
    const uint64_t prime = 0x100000001b3ull;
    uint64_t h = basis;
    uint32_t count = (uint32_t)cr->num_lobes;

#define SV_HASH_BYTES_(ptr_, len_) do {                                      \
        const unsigned char *p_ = (const unsigned char *)(ptr_);              \
        size_t n_ = (size_t)(len_);                                           \
        while (n_--) { h ^= (uint64_t)*p_++; h *= prime; }                    \
    } while (0)

    SV_HASH_BYTES_(&count, sizeof(count));
    for (int k = 0; k < cr->num_lobes; k++) {
        const sv_lobe_t *lo = &s_lobes[cr->first_lobe + k];
        SV_HASH_BYTES_(lo->origin, sizeof(lo->origin));
        SV_HASH_BYTES_(&lo->rand_radius, sizeof(lo->rand_radius));
        SV_HASH_BYTES_(lo->dir, sizeof(lo->dir));
        SV_HASH_BYTES_(&lo->free_dist, sizeof(lo->free_dist));
        SV_HASH_BYTES_(lo->normal, sizeof(lo->normal));
        SV_HASH_BYTES_(&lo->seed, sizeof(lo->seed));
        SV_HASH_BYTES_(lo->offset, sizeof(lo->offset));
        SV_HASH_BYTES_(&lo->phase, sizeof(lo->phase));
        SV_HASH_BYTES_(&lo->rand_size, sizeof(lo->rand_size));
        SV_HASH_BYTES_(&lo->jr, sizeof(lo->jr));
        SV_HASH_BYTES_(&lo->mixed, sizeof(lo->mixed));
    }
#undef SV_HASH_BYTES_
    return h;
}

bool R_AvfxSurfaceVolumes_RegionInfo(int snap_index,
                                     r_avfx_sv_region_info_t *out)
{
    if (!out || !s_have_resident || snap_index < 0
        || snap_index >= s_resident_snap.num_regions)
        return false;
    memset(out, 0, sizeof(*out));
    out->seed = s_resident_snap.regions[snap_index].seed;
    for (int i = 0; i < s_num_cands; i++) {
        if (s_cands[i].snap_index != snap_index)
            continue;
        out->candidate_hash = sv_region_candidate_hash_(&s_cands[i]);
        out->candidate_lobes = s_cands[i].num_lobes;
        out->first_frame_sampled = s_first_direct_captured;
        out->first_drawn_lobes = s_first_region_draw[snap_index];
        out->first_optical_weight = s_first_region_optical[snap_index];
        out->first_lod_fade = s_first_region_lod_fade[snap_index];
        out->drawn_lobes = s_last_region_draw[snap_index];
        out->optical_weight = s_last_region_optical[snap_index];
        out->lod_fade = s_last_region_lod_fade[snap_index];
        return true;
    }
    return false;
}

void R_AvfxSurfaceVolumes_FreeWorldResources(void)
{
    sv_free_candidates_();
    s_prep_latched = false;
    s_prep_latched_world = NULL;
    s_vis_frame = -1;
    s_vis_cluster = -2;
}

void R_AvfxSurfaceVolumes_Init(void)
{
    s_failed = 0;
    s_from_binary = 0;
    s_fail_reason = NULL;
    memset(s_timer_q, 0, sizeof(s_timer_q));
    memset(s_timer_busy, 0, sizeof(s_timer_busy));
    s_timer_head = 0;
    s_timer_results = 0;
    s_draw_mode = SV_DRAW_DIRECT;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;
    s_draw_submitted_this_call = false;
    s_draw_submitted_count = 0;
    s_draw_submitted_first_instance = -1;
    memset(&s_direct_split, 0, sizeof(s_direct_split));
    memset(&s_capture_split, 0, sizeof(s_capture_split));
    s_capture_stream_frame = ~0u;
    s_capture_stream_cursor = 0;
    Vector4Clear(s_draw_reflect_plane);
    VectorClear(s_draw_reflect_vieworg);
    s_draw_alpha = 1.0f;
    s_draw_capture_scissor_valid = false;
    memset(s_draw_capture_scissor, 0, sizeof(s_draw_capture_scissor));
    memset(s_draw_capture_proj, 0, sizeof(s_draw_capture_proj));
    memset(s_draw_capture_view, 0, sizeof(s_draw_capture_view));
    s_draw_capture_source_stamp = 0;
    s_draw_capture_width = s_draw_capture_height = 0;
    s_secondary_frame = ~0u;
    s_secondary_draws = s_secondary_steps = s_secondary_lobes = 0;
    s_capture_scissor_tests = 0;
    s_cull_scissor = 0;
    s_cull_capture_clip = 0;
    s_capture_candidate_lobes = s_capture_submitted_lobes = 0;
    s_capture_source_tests = s_capture_source_rejects = 0;
    s_capture_lobes_rejected = s_capture_empty_draws = 0;
    s_supported = (gl_config.caps & QGL_CAP_INSTANCING)
               && qglCreateProgram && qglGenVertexArrays
               && qglVertexAttribDivisor && qglDrawElementsInstanced
               && qglTexImage3D ? 1 : 0;
}

void R_AvfxSurfaceVolumes_Shutdown(void)
{
    sv_free_candidates_();
    if (s_program)    qglDeleteProgram(s_program);
    if (s_vao)        qglDeleteVertexArrays(1, &s_vao);
    if (s_quad_vbo)   qglDeleteBuffers(1, &s_quad_vbo);
    if (s_quad_ebo)   qglDeleteBuffers(1, &s_quad_ebo);
    if (s_index_vbo)  qglDeleteBuffers(1, &s_index_vbo);
    if (s_noise_tex)  qglDeleteTextures(1, &s_noise_tex);
    if (s_region_tex) qglDeleteTextures(1, &s_region_tex);
    for (int i = 0; i < SV_TIMER_RING; i++)
        if (s_timer_q[i] && qglDeleteQueries)
            qglDeleteQueries(1, &s_timer_q[i]);
    if (s_index_scratch)
        free(s_index_scratch);

    s_program = s_vao = s_quad_vbo = s_quad_ebo = s_index_vbo = 0;
    s_noise_tex = 0;
    s_region_tex = 0;
    s_res_params = 0;
    s_noise_dim = 0;
    s_index_vbo_bytes = 0;
    s_index_scratch = NULL;
    s_index_cap = 0;
    memset(s_timer_q, 0, sizeof(s_timer_q));
    memset(s_timer_busy, 0, sizeof(s_timer_busy));
    s_timer_head = 0;
    s_failed = 0;
    s_from_binary = 0;
    s_supported = 0;
    s_fail_reason = NULL;
    s_prep_latched = false;
    s_prep_latched_generation = 0;
    s_prep_latched_identity = 0;
    s_prep_latched_world = NULL;
    s_draw_mode = SV_DRAW_DIRECT;
    s_draw_use_preuploaded = false;
    s_draw_preuploaded_count = 0;
    s_draw_preuploaded_lane = SV_STREAM_SECONDARY;
    s_draw_preuploaded_first_instance = -1;
    s_draw_submitted_this_call = false;
    s_draw_submitted_count = 0;
    s_draw_submitted_first_instance = -1;
    memset(&s_direct_split, 0, sizeof(s_direct_split));
    memset(&s_capture_split, 0, sizeof(s_capture_split));
    s_capture_stream_frame = ~0u;
    s_capture_stream_cursor = 0;
    s_draw_capture_scissor_valid = false;
    memset(s_draw_capture_scissor, 0, sizeof(s_draw_capture_scissor));
    memset(s_draw_capture_proj, 0, sizeof(s_draw_capture_proj));
    memset(s_draw_capture_view, 0, sizeof(s_draw_capture_view));
    s_draw_capture_source_stamp = 0;
    s_draw_capture_width = s_draw_capture_height = 0;
    s_secondary_frame = ~0u;
    s_secondary_draws = s_secondary_steps = s_secondary_lobes = 0;
    s_capture_scissor_tests = 0;
    s_cull_scissor = 0;
    s_cull_capture_clip = 0;
    s_capture_candidate_lobes = s_capture_submitted_lobes = 0;
    s_capture_source_tests = s_capture_source_rejects = 0;
    s_capture_lobes_rejected = s_capture_empty_draws = 0;
}
