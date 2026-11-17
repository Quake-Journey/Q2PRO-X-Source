/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_mirror_surfaces.c — Q2PRO-X 1.5 AVFX Mirror Surfaces (refresh half).
 * See avfx_mirror_surfaces.h.
 *
 * P1: exact flat (EGL / WGL-tess-off) and exact patch (WGL-tess) receivers +
 * arbitrary-normal screen-space reflection.  The receiver is a SIBLING material
 * of the accepted snow material (GLS_AVFX_MIRROR bit 59): a flat program drawn
 * from the world VBO, and a tess program built via GL_BuildAvfxMirrorTessProgram
 * over the accepted patch domain so the visible mirror sits on the exact
 * displaced surface.  Both share ONE fragment shader that reflects the view ray
 * about the LOCAL surface normal (derived from screen-space derivatives of the
 * drawn world position, so it is correct for flat AND tessellated receivers) and
 * marches the world/static SSR snapshot (TEXNUM_PP_REFLECT_COLOR/DEPTH).  The
 * original-BSP N_plane (per-group uniform) owns class/orientation; N_local owns
 * the SSR ray.  A wall reflection ray may point horizontally (no R.z reject).
 *
 * P2 adds the reflected planar off-screen capture for SSR misses + off-screen
 * content; P3 adds reflected models / local body / Grass / sky-celestials.  The
 * planar-capture private scoped context (NOT a shared protocol RDF bit) lands
 * with P2.
 */

#include "gl.h"
#include "gl_mirror_sample_bounds.h"
#include "common/q2prox_liquid_reflection.h"
#include "../client/avfx.h"
#include "../client/avfx_mirror_surfaces.h"
#include "avfx_mirror_surfaces.h"
#include "avfx_liquid_planar.h"
#include "avfx_stencil_owners.h"
#include "avfx_surface_materials.h"
#include "avfx_surface_volumes.h"
#include "avfx_grass.h"                      /* P3: reflected Surface Objects / Grass */
#include "avfx_foliage.h"
#include "avfx_object_shadows.h"
#include "avfx_black_hole_consumption.h"     /* Package 2: shared Moon-dust stream */
#include "avfx_black_hole_surface_lift.h"    /* Package 2: shared surface matter */
#include "refresh/q2prox_bsp_tess.h"
#include "common/bsp.h"

/* --------------------------------------------------------------------- */
/* Shaders (header-free bodies; the flat compile helper prepends the version;
 * the tess builder consumes the same body with a #version 400 core prefix). */

static const char mirror_flat_vs[] =
    "layout(location = 0) in vec3 a_pos;\n"
    "uniform mat4 u_ms_view_proj;\n"
    "out vec3 v_world_pos;\n"
    "void main() {\n"
    "    v_world_pos = a_pos;\n"
    "    gl_Position = u_ms_view_proj * vec4(a_pos, 1.0);\n"
    "}\n";

/* Shared fragment shader: arbitrary-normal SSR.  Also emitted (with a #version
 * 400 core prefix) as the tess sibling's FS. */
static const char mirror_fs_body[] =
    "in vec3 v_world_pos;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "layout(location = 1) out vec4 o_bloom;\n"
    "uniform mat4  u_ms_reflect_vp;\n"
    "uniform vec3  u_ms_vieworg;\n"
    "uniform vec4  u_ms_depth_proj;\n"   /* znear, zfar, 1/w, 1/h */
    "uniform vec4  u_ms_mirror;\n"       /* strength, roughness, quality, snapshot_valid */
    "uniform vec3  u_ms_plane_normal;\n" /* canonical original-BSP N_plane */
    "uniform float u_ms_time;\n"
    "uniform int  u_ms_mode;\n"      /* 0=SSR, 1=benchmark receiver+const (no march) */
    "uniform vec4 u_ms_model;\n"     /* P3: planar blend(this plane), strength, 1/w, 1/h */
    "uniform sampler2D u_ms_reflect_color;\n"
    "uniform sampler2D u_ms_reflect_depth;\n"
    "uniform sampler2D u_ms_scene_color;\n"
    "uniform sampler2D u_ms_scene_bloom;\n"
    "uniform sampler2D u_ms_model_color;\n"
    "uniform sampler2D u_ms_model_bloom;\n"
    "float ms_lin(float win, float zn, float zf) {\n"
    "    return (2.0*zn*zf) / (zf + zn - (win*2.0 - 1.0)*(zf - zn));\n"
    "}\n"
    "void main() {\n"
    "    o_bloom = vec4(0.0);\n"
    "    /* N_local from derivatives of the ACTUAL drawn surface (flat + tess);\n"
    "       computed BEFORE any discard so control flow stays uniform. */\n"
    "    vec3 dpx = dFdx(v_world_pos);\n"
    "    vec3 dpy = dFdy(v_world_pos);\n"
    "    vec3 nl  = cross(dpx, dpy);\n"
    "    float nlen = length(nl);\n"
    "    vec3 N = (nlen > 1e-6 && nlen == nlen) ? nl / nlen : normalize(u_ms_plane_normal);\n"
    "    if (dot(N, u_ms_plane_normal) < 0.0) N = -N;\n"
    "    if (u_ms_mode == 1) { o_color = vec4(0.30, 0.30, 0.36, 0.55); return; }\n"  /* bench B: receiver+const, no SSR march */
    "    if (u_ms_mirror.x <= 0.001 && u_ms_model.y <= 0.001) discard;\n"
    "    /* Every plane starts from the same SSR path. A selected plane then uses\n"
    "       its authoritative full planar capture without time-dependent mixing. */\n"
    "    vec3 vd = v_world_pos - u_ms_vieworg;\n"
    "    float vlen = length(vd);\n"
    "    vd = (vlen > 1e-6) ? vd / vlen : vec3(0.0, 0.0, -1.0);\n"
    "    vec3 R = reflect(vd, N);\n"   /* arbitrary normal: no floor-only R.z reject */
    "    float ndv = clamp(abs(dot(-vd, N)), 0.0, 1.0);\n"
    "    float fr = mix(0.15, 1.0, pow(1.0 - ndv, 2.0));\n"
    "    /* A captured plane has a complete reflected-camera image. It is the\n"
    "       authoritative answer and must never be mixed with forward-screen SSR. */\n"
    "    if (u_ms_model.x > 0.5) {\n"
    "        vec2 puv = gl_FragCoord.xy * u_ms_model.zw;\n"
    "        vec4 scene_sample = texture(u_ms_scene_color, puv);\n"
    "        float celestial_owner_alpha = scene_sample.a;\n"
    "        vec3 scene = scene_sample.rgb;\n"
    "        vec4 scene_bloom = texture(u_ms_scene_bloom, puv);\n"
    "        vec4 model = texture(u_ms_model_color, puv);\n"
    "        vec4 model_bloom = texture(u_ms_model_bloom, puv);\n"
    "        if (u_ms_mirror.y > 0.001) {\n"
    "            vec2 px = u_ms_model.zw * (2.0 + 6.0 * u_ms_mirror.y);\n"
    "            scene_sample = 0.5 * scene_sample\n"
    "                  + 0.125 * (texture(u_ms_scene_color, puv + vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_scene_color, puv - vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_scene_color, puv + vec2(0.0, px.y))\n"
    "                           + texture(u_ms_scene_color, puv - vec2(0.0, px.y)));\n"
    "            scene = scene_sample.rgb;\n"
    "            scene_bloom = 0.5 * scene_bloom\n"
    "                  + 0.125 * (texture(u_ms_scene_bloom, puv + vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_scene_bloom, puv - vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_scene_bloom, puv + vec2(0.0, px.y))\n"
    "                           + texture(u_ms_scene_bloom, puv - vec2(0.0, px.y)));\n"
    "            model = 0.5 * model\n"
    "                  + 0.125 * (texture(u_ms_model_color, puv + vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_model_color, puv - vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_model_color, puv + vec2(0.0, px.y))\n"
    "                           + texture(u_ms_model_color, puv - vec2(0.0, px.y)));\n"
    "            model_bloom = 0.5 * model_bloom\n"
    "                  + 0.125 * (texture(u_ms_model_bloom, puv + vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_model_bloom, puv - vec2(px.x, 0.0))\n"
    "                           + texture(u_ms_model_bloom, puv + vec2(0.0, px.y))\n"
    "                           + texture(u_ms_model_bloom, puv - vec2(0.0, px.y)));\n"
    "        }\n"
    "        /* Scene and model are independent user-owned layers.  Compose\n"
    "           their raw strengths first, then apply the receiver Fresnel once.\n"
    "           Applying fr to each layer before composition made 1/1 more opaque\n"
    "           than the accepted single scene and broke celestial separation. */\n"
    "        /* The accepted single sky draw stores a small mirror-private\n"
    "           ownership mask in alpha. Opaque world alpha remains 1 and\n"
    "           ordinary sky remains 0, so only celestial pixels move from\n"
    "           scene strength to model strength. */\n"
    "        float celestial_owner = clamp(celestial_owner_alpha * 16.0, 0.0, 1.0)\n"
    "                              * (1.0 - smoothstep(0.08, 0.16, celestial_owner_alpha));\n"
    "        float scene_scale = mix(clamp(u_ms_mirror.x, 0.0, 1.0),\n"
    "                                clamp(u_ms_model.y, 0.0, 1.0),\n"
    "                                celestial_owner);\n"
    "        float model_scale = clamp(u_ms_model.y, 0.0, 1.0);\n"
    "        float model_a = clamp(model.a * model_scale, 0.0, 1.0);\n"
    "        float layer_a = model_a + scene_scale * (1.0 - model_a);\n"
    "        vec3 receiver_pm = model.rgb * model_scale\n"
    "                         + scene * scene_scale * (1.0 - model_a);\n"
    "        float receiver_a = layer_a * fr;\n"
    "        if (receiver_a <= 0.0001) discard;\n"
    "        o_color = vec4(receiver_pm / max(layer_a, 0.0001), receiver_a);\n"
    /* Both capture bloom attachments are premultiplied.  Compose them with the
     * same independent strengths, then recover straight colour for the receiver's
     * straight-alpha blend into the main scene bloom target. */
    "        float scene_bloom_a = clamp(scene_bloom.a * scene_scale, 0.0, 1.0);\n"
    "        float model_bloom_a = clamp(model_bloom.a * model_scale, 0.0, 1.0);\n"
    "        float bloom_layer_a = model_bloom_a + scene_bloom_a * (1.0 - model_bloom_a);\n"
    "        float bloom_a = bloom_layer_a * fr;\n"
    "        vec3 bloom_pm = model_bloom.rgb * model_scale\n"
    "                      + scene_bloom.rgb * scene_scale * (1.0 - model_bloom_a);\n"
    "        if (bloom_a > 0.0001)\n"
    "            o_bloom = vec4(bloom_pm / max(bloom_layer_a, 0.0001), bloom_a);\n"
    "        return;\n"
    "    }\n"
    "    if (u_ms_mirror.w < 0.5 || u_ms_mirror.x <= 0.001) discard;\n"
    "    /* Planar base (Codex §5.2 whole-surface, never-discard): the reflected ray\n"
    "       projected far = the sky/distant reflection; SSR refines the exact near hit\n"
    "       OVER it, and a miss falls back to it instead of leaving a hole. */\n"
    "    vec4 bp = u_ms_reflect_vp * vec4(v_world_pos + R * 4096.0, 1.0);\n"
    "    vec2 base_raw = bp.xy / max(bp.w, 0.0001) * 0.5 + 0.5;\n"
    "    /* PO Bugs/91 #1/#3/#4 (radial RAYS + stretched window/sky when looking down):\n"
    "       this base used to CLAMP the projected uv into [0,1].  When the reflected ray\n"
    "       leaves the snapshot frustum, clamping makes a whole fan of neighbouring\n"
    "       fragments sample the SAME border texel — which is exactly a smeared streak.\n"
    "       Looking down swings the ray off-screen, which is why it appeared on pitch.\n"
    "       An off-screen ray has NO valid screen-space answer, so do not invent one:\n"
    "       fade the base out over a small margin instead (soft, never a smear).  The\n"
    "       true off-screen content is what the planar capture above exists to show. */\n"
    "    vec2 base_over = max(vec2(0.0) - base_raw, base_raw - vec2(1.0));\n"
    "    float base_out = max(max(base_over.x, base_over.y), 0.0);\n"
    "    float base_edge = 1.0 - smoothstep(0.0, 0.04, base_out);\n"
    "    float base_ok = (bp.w > 0.0001) ? base_edge : 0.0;\n"
    "    vec2 base_uv = clamp(base_raw, 0.0, 1.0);\n"
    "    float zn = max(u_ms_depth_proj.x, 0.5);\n"
    "    float zf = max(u_ms_depth_proj.y, zn + 1.0);\n"
    "    int   q = int(clamp(u_ms_mirror.z, 0.0, 3.0) + 0.5);\n"
    "    int   max_steps = 18 + q * 24;\n"
    "    float mstep = 11.0 - float(q) * 2.0;\n"
    "    float thick = 46.0 - float(q) * 9.0;\n"
    "    int   refine = 4 + q * 2;\n"
    "    float found = 0.0;\n"
    "    vec2  hit_uv = vec2(0.5);\n"
    "    float prev_t = 0.0;\n"
    "    int   sky = 0;\n"   /* consecutive open-sky (far) samples along the ray */
    "    for (int si = 1; si <= 114; ++si) {\n"
    "        if (si > max_steps) break;\n"
    "        float t = float(si) * mstep;\n"
    "        vec4 sc = u_ms_reflect_vp * vec4(v_world_pos + R * t, 1.0);\n"
    "        if (sc.w <= 0.0001) break;\n"
    "        vec3 ndc = sc.xyz / sc.w;\n"
    "        vec2 uv = ndc.xy * 0.5 + 0.5;\n"
    "        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) break;\n"
    "        float win = ndc.z * 0.5 + 0.5;\n"
    "        float scene = dot(texture(u_ms_reflect_depth, uv).rgb, vec3(1.0, 1.0/255.0, 1.0/65025.0));\n"
    "        if (scene >= 0.99995) { prev_t = t; if (++sky > 5) break; continue; }\n"  /* §5.3 open-sky early-out -> base */
    "        sky = 0;\n"
    "        float diff = ms_lin(win, zn, zf) - ms_lin(scene, zn, zf);\n"
    "        if (diff > 0.0 && diff < thick) {\n"
    "            float lo = prev_t, hi = t; hit_uv = uv;\n"
    "            for (int sb = 0; sb < 12; ++sb) {\n"
    "                if (sb >= refine) break;\n"
    "                float mt = 0.5 * (lo + hi);\n"
    "                vec4 mc = u_ms_reflect_vp * vec4(v_world_pos + R * mt, 1.0);\n"
    "                vec3 mndc = mc.xyz / max(mc.w, 0.0001);\n"
    "                vec2 muv = mndc.xy * 0.5 + 0.5;\n"
    "                float mwin = mndc.z * 0.5 + 0.5;\n"
    "                float msc = dot(texture(u_ms_reflect_depth, muv).rgb, vec3(1.0, 1.0/255.0, 1.0/65025.0));\n"
    "                if (ms_lin(mwin, zn, zf) - ms_lin(msc, zn, zf) > 0.0) { hi = mt; hit_uv = muv; }\n"
    "                else { lo = mt; }\n"
    "            }\n"
    "            found = 1.0; break;\n"
    "        }\n"
    "        prev_t = t;\n"
    "    }\n"
    "    float conf = 1.0;\n"
    "    float neutral_mix = 0.0;\n"
    "    if (found < 0.5) {\n"
    "        if (q < 1) discard;\n"   /* Performance remains the explicit SSR-only tier. */
    "        hit_uv = base_uv;\n"
    "        neutral_mix = 1.0 - base_ok;\n"
    "        float miss_conf = (q >= 3) ? 0.90 : ((q == 2) ? 0.75 : 0.58);\n"
    "        conf = max(miss_conf, 0.60 * base_ok);\n"
    "    }\n"
    "    vec3 refl = texture(u_ms_reflect_color, hit_uv).rgb;\n"
    "    if (neutral_mix > 0.001) {\n"
    "        vec2 self_uv = gl_FragCoord.xy * u_ms_depth_proj.zw;\n"
    "        vec3 self_col = texture(u_ms_reflect_color, self_uv).rgb;\n"
    "        refl = mix(refl, self_col, neutral_mix);\n"
    "    }\n"
    "    if (u_ms_mirror.y > 0.001) {\n"
    "        vec2 px = u_ms_depth_proj.zw * (2.0 + 6.0 * u_ms_mirror.y);\n"
    "        refl = 0.5 * refl\n"
    "             + 0.125 * (texture(u_ms_reflect_color, hit_uv + vec2(px.x, 0.0)).rgb\n"
    "                      + texture(u_ms_reflect_color, hit_uv - vec2(px.x, 0.0)).rgb\n"
    "                      + texture(u_ms_reflect_color, hit_uv + vec2(0.0, px.y)).rgb\n"
    "                      + texture(u_ms_reflect_color, hit_uv - vec2(0.0, px.y)).rgb);\n"
    "    }\n"
    "    vec2 ec = abs(hit_uv - 0.5) * 2.0;\n"
    "    float ssr_edge = (found > 0.5) ? (1.0 - smoothstep(0.82, 1.0, max(ec.x, ec.y))) : 1.0;\n"
    "    float amt = clamp(u_ms_mirror.x * ssr_edge * fr * conf, 0.0, 1.0);\n"
    "    o_color = vec4(refl, amt);\n"  /* alpha-blends the reflection over the drawn world */
    "}\n";

/* --------------------------------------------------------------------- */
/* Programs + state */

typedef struct {
    int view_proj, reflect_vp, vieworg, depth_proj, mirror, plane_normal, time, mode;
    int model;                         /* P3 vec4: planar blend, strength, 1/w, 1/h */
    int reflect_color, reflect_depth;
    int scene_color, scene_bloom, model_color, model_bloom;
} ms_loc_t;

static GLuint  ms_flat_program;
static GLuint  ms_tess_program;
static GLuint  ms_tess_surfmat_program;
static int     ms_flat_failed;
static int     ms_tess_failed;
static bool    ms_flat_from_binary;
static bool    ms_flat_variant_saved;
static ms_loc_t ms_flat_loc;
static ms_loc_t ms_tess_loc;
static ms_loc_t ms_tess_surfmat_loc;

static struct {
    int      candidates;
    int      visible_groups;
    int      faces_patch;
    int      faces_flat;
    int      active_planes;   /* P2: planes selected for capture (budget) */
    int      active_planes_captured;  /* P3: planes whose model capture drew */
    int      capture_failures;
    int      fbo_rebuilds;
    unsigned model_candidates; /* category-admitted replays, NOT visible pixels */
    float    receiver_camera_error;
    unsigned select_us;
    unsigned draw_us;
    uint64_t capture_pixels;       /* sum of receiver-bounded capture rectangles */
    uint64_t capture_full_pixels;  /* same captures at the old full-scene size */
    uint64_t world_raster_pixels;  /* conservative world sample support only */
    unsigned world_bounded_captures;
    unsigned world_frustum_captures;
    const char *last_skip;
} r_ms;

/* Observed final GPU submissions.  Client-side ownership flags are intent;
 * these values prove that the accepted post-prediction feed reached a real
 * reflection draw. */
unsigned q2px_reflection_alias_submitted;
unsigned q2px_reflection_particles_submitted;
unsigned q2px_reflection_particle_draws;
unsigned q2px_reflection_sprites_submitted;
unsigned q2px_reflection_beams_submitted;
unsigned q2px_reflection_captures;
uint64_t q2px_reflection_alias_total;
uint64_t q2px_reflection_particles_total;
uint64_t q2px_reflection_particle_draws_total;
uint64_t q2px_reflection_sprites_total;
uint64_t q2px_reflection_beams_total;
uint64_t q2px_reflection_captures_total;
static unsigned q2px_reflection_stats_frame = ~0u;

void R_AvfxDynamicReflectionFrameBegin(void)
{
    if (q2px_reflection_stats_frame == glr.drawframe)
        return;
    q2px_reflection_stats_frame = glr.drawframe;
    q2px_reflection_alias_submitted = 0;
    q2px_reflection_particles_submitted = 0;
    q2px_reflection_particle_draws = 0;
    q2px_reflection_sprites_submitted = 0;
    q2px_reflection_beams_submitted = 0;
    q2px_reflection_captures = 0;
}

/* FS mode for the current draw (0=SSR, 1=benchmark receiver+const). */
static int ms_cur_fs_mode;

/* --------------------------------------------------------------------- */
/* Benchmark (Codex §4 RED->GREEN loop): cycle A(disabled)/B(receiver+const)/
 * C(full SSR) at the CURRENT fixed view and collect the nonblocking
 * GPUT_MIRROR_SSR distribution per mode.  Developer-only; not archived, not for
 * the PO.  Modes D(planar-only)/E(planar+bounded SSR) are added with P2. */
#define MS_BENCH_MODES   3
#define MS_BENCH_WARMUP  24
#define MS_BENCH_FRAMES  160
static struct {
    bool     active;
    int      mode;                 /* 0=A 1=B 2=C */
    int      frame;                /* frame index within the current mode */
    unsigned samp[MS_BENCH_MODES][MS_BENCH_FRAMES];   /* GPU ns, measured frames */
    int      nsamp[MS_BENCH_MODES];
    int      scene_w, scene_h;
    int      groups, faces;
} ms_bench;

static int ms_bench_cmp_(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}
static void ms_bench_stats_(unsigned *s, int n, double *p50, double *p95, double *pmax)
{
    *p50 = *p95 = *pmax = 0.0;
    if (n <= 0) return;
    qsort(s, n, sizeof(unsigned), ms_bench_cmp_);
    *p50  = s[(n * 50) / 100]        / 1.0e6;
    *p95  = s[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1] / 1.0e6;
    *pmax = s[n - 1]                 / 1.0e6;
}

static void ms_bench_report_(void)
{
    static const char *const names[MS_BENCH_MODES] =
        { "A disabled          ", "B receiver+const     ", "C full SSR          " };
    double p95[MS_BENCH_MODES] = { 0 };
    Com_Printf("Q2PRO-X AVFX mirror benchmark (GPUT_MIRROR_SSR, view %dx%d, "
               "visible_groups=%d faces=%d):\n",
               ms_bench.scene_w, ms_bench.scene_h, ms_bench.groups, ms_bench.faces);
    for (int m = 0; m < MS_BENCH_MODES; m++) {
        double p50, pm;
        ms_bench_stats_(ms_bench.samp[m], ms_bench.nsamp[m], &p50, &p95[m], &pm);
        Com_Printf("  %s n=%3d  p50=%.3f ms  p95=%.3f ms  max=%.3f ms\n",
                   names[m], ms_bench.nsamp[m], p50, p95[m], pm);
    }
    Com_Printf("  RED signal: C/B p95 ratio = %.1fx (SSR march cost over the bare "
               "receiver draw); C/A = %.1fx\n",
               p95[1] > 0.001 ? p95[2] / p95[1] : 0.0,
               p95[0] > 0.001 ? p95[2] / p95[0] : 0.0);
}

/* --------------------------------------------------------------------- */
/* Program build */

static GLuint ms_compile_(GLenum stage, const char *body)
{
    const char *hdr = gl_config.ver_es
        ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
        : "#version 330 core\n";
    char src[16384];
    int n = Q_snprintf(src, sizeof(src), "%s%s", hdr, body);
    if (n < 0 || (size_t)n >= sizeof(src)) {
        Com_EPrintf("AVFX mirror shader source truncated (%d/%u)\n",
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
        Com_EPrintf("AVFX mirror %s compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(sh);
        return 0;
    }
    return sh;
}

static void ms_query_uniforms_(GLuint p, ms_loc_t *loc)
{
    loc->view_proj     = qglGetUniformLocation(p, "u_ms_view_proj");
    loc->reflect_vp    = qglGetUniformLocation(p, "u_ms_reflect_vp");
    loc->vieworg       = qglGetUniformLocation(p, "u_ms_vieworg");
    loc->depth_proj    = qglGetUniformLocation(p, "u_ms_depth_proj");
    loc->mirror        = qglGetUniformLocation(p, "u_ms_mirror");
    loc->plane_normal  = qglGetUniformLocation(p, "u_ms_plane_normal");
    loc->time          = qglGetUniformLocation(p, "u_ms_time");
    loc->mode          = qglGetUniformLocation(p, "u_ms_mode");
    loc->model         = qglGetUniformLocation(p, "u_ms_model");
    loc->reflect_color = qglGetUniformLocation(p, "u_ms_reflect_color");
    loc->reflect_depth = qglGetUniformLocation(p, "u_ms_reflect_depth");
    loc->scene_color   = qglGetUniformLocation(p, "u_ms_scene_color");
    loc->scene_bloom   = qglGetUniformLocation(p, "u_ms_scene_bloom");
    loc->model_color   = qglGetUniformLocation(p, "u_ms_model_color");
    loc->model_bloom   = qglGetUniformLocation(p, "u_ms_model_bloom");
    qglUseProgram(p);
    if (loc->scene_color >= 0) qglUniform1i(loc->scene_color, TMU_AVFX_MODEL_MIRROR);
    if (loc->scene_bloom >= 0) qglUniform1i(loc->scene_bloom, TMU_AVFX_BH_CONSUMPTION);
    if (loc->model_color >= 0) qglUniform1i(loc->model_color, TMU_AVFX_REFLECT_COLOR);
    if (loc->model_bloom >= 0) qglUniform1i(loc->model_bloom, TMU_AVFX_REFLECT_DEPTH);
    if (loc->reflect_color >= 0) qglUniform1i(loc->reflect_color, TMU_AVFX_REFLECT_COLOR);
    if (loc->reflect_depth >= 0) qglUniform1i(loc->reflect_depth, TMU_AVFX_REFLECT_DEPTH);
    qglUseProgram(0);
}

static bool ms_build_flat_(void)
{
    if (ms_flat_program) return true;
    if (ms_flat_failed)  return false;
    if (!qglCreateProgram) { ms_flat_failed = 1; return false; }

    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_mirror_flat",
                                           mirror_flat_vs, mirror_fs_body);
    if (!p) {
        GLuint v = ms_compile_(GL_VERTEX_SHADER,   mirror_flat_vs);
        GLuint f = ms_compile_(GL_FRAGMENT_SHADER, mirror_fs_body);
        if (!v || !f) {
            if (v) qglDeleteShader(v);
            if (f) qglDeleteShader(f);
            ms_flat_failed = 1;
            return false;
        }
        p = qglCreateProgram();
        if (!p) { qglDeleteShader(v); qglDeleteShader(f); ms_flat_failed = 1; return false; }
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
            Com_EPrintf("AVFX mirror flat link failed: %s\n", log);
            qglDeleteProgram(p);
            ms_flat_failed = 1;
            return false;
        }
        GL_ShaderBinarySaveNamed("avfx_mirror_flat", p, mirror_flat_vs, mirror_fs_body);
    } else {
        ms_flat_from_binary = true;
    }
    ms_flat_program = p;
    ms_query_uniforms_(p, &ms_flat_loc);
    GL_InvalidateStateBits();
    return true;
}

const char *R_AvfxMirrorTessProbeSource(void)
{
    static char fs400[16384];
    int n = Q_snprintf(fs400, sizeof(fs400), "#version 400 core\n%s", mirror_fs_body);
    return n > 0 && (size_t)n < sizeof(fs400) ? fs400 : NULL;
}

static bool ms_build_tess_(void)
{
    if (!Q2PX_BspTess_CompileAllowed()) return false;
    if (ms_tess_program && ms_tess_surfmat_program) return true;
    if (ms_tess_failed)   return false;

    char fs400[16384];
    int n = Q_snprintf(fs400, sizeof(fs400), "#version 400 core\n%s", mirror_fs_body);
    if (n < 0 || (size_t)n >= sizeof(fs400)) { ms_tess_failed = 1; return false; }

    GLuint base = GL_BuildAvfxMirrorBaseTessProgram(fs400);
    GLuint surfmat = GL_BuildAvfxMirrorTessProgram(fs400);
    if (!base || !surfmat) {
        if (base) qglDeleteProgram(base);
        if (surfmat) qglDeleteProgram(surfmat);
        ms_tess_failed = 1;
        return false;
    }
    ms_tess_program = base;
    ms_tess_surfmat_program = surfmat;
    ms_query_uniforms_(base, &ms_tess_loc);
    ms_query_uniforms_(surfmat, &ms_tess_surfmat_loc);
    GL_InvalidateStateBits();
    return true;
}

static bool ms_bind_if_needed_(void)
{
    bool flat_ok = ms_build_flat_();
    (void)ms_build_tess_();   /* WGL-only; flat is the required baseline */
    return flat_ok;
}

/* --------------------------------------------------------------------- */
/* Per-program common uniform upload */

static void ms_set_common_uniforms_(const ms_loc_t *loc,
                                     const avfx_mirror_effective_t *e)
{
    if (loc->view_proj >= 0)
        qglUniformMatrix4fv(loc->view_proj, 1, GL_FALSE, gls.u_block.m_vp);
    if (loc->reflect_vp >= 0)
        qglUniformMatrix4fv(loc->reflect_vp, 1, GL_FALSE, gls.u_block.m_avfx_reflect_vp);
    if (loc->vieworg >= 0)
        qglUniform3fv(loc->vieworg, 1, glr.fd.vieworg);
    if (loc->depth_proj >= 0)
        qglUniform4fv(loc->depth_proj, 1, gls.u_block.avfx_water_depth_proj);
    if (loc->mirror >= 0) {
        vec4_t m = { e->scene_strength, e->roughness, (float)e->quality_eff,
                     glr.avfx_reflect_snapshot_valid ? 1.0f : 0.0f };
        qglUniform4fv(loc->mirror, 1, m);
    }
    if (loc->time >= 0)
        qglUniform1f(loc->time, glr.fd.time);
    if (loc->mode >= 0)
        qglUniform1i(loc->mode, ms_cur_fs_mode);
}

/* --------------------------------------------------------------------- */
/* Receiver selection + draw */

/* --------------------------------------------------------------------- */
/* Selection + plane budget (Codex §5.1) */

typedef struct {
    int   cand;
    float score;
    int   capture_slot;   /* -1 = SSR-only; otherwise canonical plane slot */
    float ndc_bounds[4];  /* exact visible receiver union: xmin,ymin,xmax,ymax */
} ms_sel_t;

typedef struct {
    int   rep_cand;
    float rep_score;
    float score;
    vec3_t normal;
    float plane_dist;
} ms_plane_sel_t;

#define MS_SEL_MAX 2048          /* BSP receiver groups are far fewer in practice */
static ms_sel_t  ms_sel[MS_SEL_MAX];
static int       ms_sel_count, ms_sel_capture_n;
static ms_plane_sel_t ms_planes[MS_SEL_MAX];
static int       ms_plane_count;
#define MS_CAPTURE_ACTIVE_MAX MS_SEL_MAX
typedef struct {
    bool     valid;
    vec3_t   normal;
    float    plane_dist;
} ms_capture_slot_t;

static ms_capture_slot_t ms_capture_slots[MS_CAPTURE_ACTIVE_MAX];
static ms_plane_sel_t ms_planes_ordered[MS_SEL_MAX];
static bool ms_planes_used[MS_SEL_MAX];
static float ms_capture_blend[MS_CAPTURE_ACTIVE_MAX];
static uint32_t ms_capture_generation;

/* Quality and Ultra are bounded performance profiles. Extra preserves the
 * accepted no-degradation result and captures every selected canonical plane.
 * Competitive mode lowers quality_eff before this point and therefore still
 * receives its strict one-plane cap. */
static int ms_plane_budget_(const avfx_mirror_effective_t *e)
{
    static const int qcap[5] = { 0, 1, 8, 16, MS_SEL_MAX };
    int q = e->quality_eff < 0 ? 0 : (e->quality_eff > 4 ? 4 : e->quality_eff);
    return qcap[q];
}

static bool ms_plane_capture_eligible_(const ms_plane_sel_t *plane)
{
    return plane && isfinite(plane->score) && plane->score > 0.0f;
}

static bool ms_plane_match_(const vec3_t na, float da,
                            const vec3_t nb, float db)
{
    return DotProduct(na, nb) > 0.99999f && fabsf(da - db) < 0.05f;
}

/* Capture slots are persistent resources, not a per-frame top-N result. A plane
 * keeps its slot for as long as it remains meaningfully visible. New planes
 * receive an authoritative planar image immediately: blending planar and SSR
 * over time makes a fixed world point change merely because the camera rotated. */
static void ms_stabilize_capture_planes_(int budget)
{
    const uint32_t generation = CL_AVFX_MirrorSurfaces_CandidateGeneration();
    if (generation != ms_capture_generation) {
        memset(ms_capture_slots, 0, sizeof(ms_capture_slots));
        ms_capture_generation = generation;
    }

    if (budget < 0) budget = 0;
    if (budget > MS_CAPTURE_ACTIVE_MAX) budget = MS_CAPTURE_ACTIVE_MAX;
    if (budget > ms_plane_count) budget = ms_plane_count;
    for (int s = budget; s < MS_CAPTURE_ACTIVE_MAX; s++)
        ms_capture_slots[s].valid = false;

    /* Extra covers the complete selected set, so there is no scarce-resource
     * ownership to stabilize. Assign every visible plane in this first frame.
     * This is linear-time; the sticky top-N matcher would add O(n^2) work for
     * no visual or temporal benefit when no plane can be displaced. */
    if (budget == ms_plane_count && budget > 0) {
        for (int p = 0; p < ms_plane_count; p++) {
            ms_capture_slots[p].valid = true;
            VectorCopy(ms_planes[p].normal, ms_capture_slots[p].normal);
            ms_capture_slots[p].plane_dist = ms_planes[p].plane_dist;
            ms_planes_ordered[p] = ms_planes[p];
            ms_capture_blend[p] = 1.0f;
        }
        ms_sel_capture_n = ms_plane_count;
        return;
    }

    memset(ms_planes_used, 0, (size_t)ms_plane_count * sizeof(ms_planes_used[0]));
    int slot_plane[MS_CAPTURE_ACTIVE_MAX];
    for (int s = 0; s < MS_CAPTURE_ACTIVE_MAX; s++)
        slot_plane[s] = -1;

    /* Preserve every still-visible incumbent in its logical slot. A plane kept
     * only by Extra's 0.001-pixel precision fallback is still drawn, but it is
     * not on screen meaningfully enough to pin a scarce planar capture. */
    for (int s = 0; s < budget; s++) {
        if (!ms_capture_slots[s].valid)
            continue;
        int found = -1;
        for (int p = 0; p < ms_plane_count; p++) {
            if (!ms_planes_used[p] && ms_plane_capture_eligible_(&ms_planes[p])
                && ms_plane_match_(ms_capture_slots[s].normal,
                                   ms_capture_slots[s].plane_dist,
                                   ms_planes[p].normal,
                                   ms_planes[p].plane_dist)) {
                found = p;
                break;
            }
        }
        if (found < 0) {
            ms_capture_slots[s].valid = false;
            continue;
        }
        ms_planes_used[found] = true;
        slot_plane[s] = found;
    }

    /* Fill only genuinely vacant slots, choosing the best currently visible
     * unassigned plane. Existing visible slots are never displaced by camera-
     * dependent score changes; a replacement happens only after the incumbent
     * has actually left meaningful visibility. */
    for (int s = 0; s < budget; s++) {
        if (ms_capture_slots[s].valid)
            continue;
        int found = -1;
        for (int p = 0; p < ms_plane_count; p++) {
            if (!ms_planes_used[p] && ms_plane_capture_eligible_(&ms_planes[p])) {
                found = p;
                break;
            }
        }
        if (found < 0)
            break;
        ms_capture_slots[s].valid = true;
        VectorCopy(ms_planes[found].normal, ms_capture_slots[s].normal);
        ms_capture_slots[s].plane_dist = ms_planes[found].plane_dist;
        ms_planes_used[found] = true;
        slot_plane[s] = found;
    }

    int captured = 0;
    for (int s = 0; s < budget; s++) {
        const int p = slot_plane[s];
        if (p < 0)
            continue;
        ms_planes_ordered[captured] = ms_planes[p];
        ms_capture_blend[captured] = 1.0f;
        captured++;
    }

    int out = captured;
    for (int p = 0; p < ms_plane_count; p++) {
        if (!ms_planes_used[p])
            ms_planes_ordered[out++] = ms_planes[p];
    }
    memcpy(ms_planes, ms_planes_ordered,
           (size_t)ms_plane_count * sizeof(ms_planes[0]));
    ms_sel_capture_n = captured;
}

static int ms_plane_cmp_(const void *a, const void *b)
{
    const ms_plane_sel_t *x = a;
    const ms_plane_sel_t *y = b;
    if (x->score != y->score)
        return x->score < y->score ? 1 : -1;   /* descending */
    if (x->plane_dist != y->plane_dist)
        return x->plane_dist < y->plane_dist ? -1 : 1;
    for (int i = 0; i < 3; i++) {
        if (x->normal[i] != y->normal[i])
            return x->normal[i] < y->normal[i] ? -1 : 1;
    }
    return 0;
}

/* Captured groups are contiguous by canonical plane so one capture can feed
 * every exact connected receiver on that plane.  SSR-only groups follow. */
static int ms_sel_draw_cmp_(const void *a, const void *b)
{
    const ms_sel_t *x = a, *y = b;
    const bool xc = x->capture_slot >= 0;
    const bool yc = y->capture_slot >= 0;
    if (xc != yc)
        return xc ? -1 : 1;
    if (xc && x->capture_slot != y->capture_slot)
        return x->capture_slot < y->capture_slot ? -1 : 1;
    return x->score < y->score ? 1 : (x->score > y->score ? -1 : 0);
}

/* Exact projected receiver coverage.  Surface Inventory owns the immutable
 * source perimeter; clip it in homogeneous space before the perspective divide
 * so a huge face with only a tiny on-screen sliver cannot steal a capture slot. */
#define MS_PROJECT_VERT_MAX 256
typedef struct {
    float x, y, z, w;
} ms_clip_vert_t;

static float ms_clip_distance_(const ms_clip_vert_t *v, int plane)
{
    switch (plane) {
    case 0: return v->x + v->w;           /* left */
    case 1: return v->w - v->x;           /* right */
    case 2: return v->y + v->w;           /* bottom */
    case 3: return v->w - v->y;           /* top */
    case 4: return v->z + v->w;           /* near */
    case 5: return v->w - v->z;           /* far */
    default:return v->w - 0.0001f;        /* behind the eye */
    }
}

static int ms_clip_projected_polygon_(const ms_clip_vert_t *in, int in_count,
                                      ms_clip_vert_t *out, int plane)
{
    if (in_count < 3)
        return 0;
    int out_count = 0;
    ms_clip_vert_t prev = in[in_count - 1];
    float prev_d = ms_clip_distance_(&prev, plane);
    bool prev_in = prev_d >= 0.0f;

    for (int i = 0; i < in_count; i++) {
        const ms_clip_vert_t cur = in[i];
        const float cur_d = ms_clip_distance_(&cur, plane);
        const bool cur_in = cur_d >= 0.0f;
        if (cur_in != prev_in) {
            const float denom = prev_d - cur_d;
            const float t = fabsf(denom) > 1e-12f ? prev_d / denom : 0.0f;
            if (out_count >= MS_PROJECT_VERT_MAX)
                return 0;
            out[out_count++] = (ms_clip_vert_t) {
                prev.x + (cur.x - prev.x) * t,
                prev.y + (cur.y - prev.y) * t,
                prev.z + (cur.z - prev.z) * t,
                prev.w + (cur.w - prev.w) * t
            };
        }
        if (cur_in) {
            if (out_count >= MS_PROJECT_VERT_MAX)
                return 0;
            out[out_count++] = cur;
        }
        prev = cur;
        prev_d = cur_d;
        prev_in = cur_in;
    }
    return out_count;
}

static float ms_project_face_pixels_(const vec3_t *verts, int count,
                                     int sw, int sh, float *out_center_weight,
                                     vec3_t out_world_center,
                                     float out_ndc_bounds[4])
{
    if (out_center_weight)
        *out_center_weight = 0.0f;
    if (out_ndc_bounds) {
        out_ndc_bounds[0] = out_ndc_bounds[1] = 1.0f;
        out_ndc_bounds[2] = out_ndc_bounds[3] = -1.0f;
    }
    VectorClear(out_world_center);
    if (!verts || count < 3 || count > MS_PROJECT_VERT_MAX - 8)
        return 0.0f;

    ms_clip_vert_t buf_a[MS_PROJECT_VERT_MAX];
    ms_clip_vert_t buf_b[MS_PROJECT_VERT_MAX];
    const float *m = gls.u_block.m_vp;
    for (int i = 0; i < count; i++) {
        const float x = verts[i][0], y = verts[i][1], z = verts[i][2];
        buf_a[i].x = m[0] * x + m[4] * y + m[8]  * z + m[12];
        buf_a[i].y = m[1] * x + m[5] * y + m[9]  * z + m[13];
        buf_a[i].z = m[2] * x + m[6] * y + m[10] * z + m[14];
        buf_a[i].w = m[3] * x + m[7] * y + m[11] * z + m[15];
        VectorAdd(out_world_center, verts[i], out_world_center);
    }
    VectorScale(out_world_center, 1.0f / (float)count, out_world_center);

    ms_clip_vert_t *in = buf_a;
    ms_clip_vert_t *out = buf_b;
    int clipped = count;
    for (int plane = 0; plane < 7; plane++) {
        clipped = ms_clip_projected_polygon_(in, clipped, out, plane);
        if (clipped < 3)
            return 0.0f;
        ms_clip_vert_t *tmp = in;
        in = out;
        out = tmp;
    }

    double cross_sum = 0.0, center_x_sum = 0.0, center_y_sum = 0.0;
    for (int i = 0; i < clipped; i++) {
        const int j = (i + 1) % clipped;
        const double xi = (double)in[i].x / (double)in[i].w;
        const double yi = (double)in[i].y / (double)in[i].w;
        const double xj = (double)in[j].x / (double)in[j].w;
        const double yj = (double)in[j].y / (double)in[j].w;
        const double cross = xi * yj - xj * yi;
        cross_sum += cross;
        center_x_sum += (xi + xj) * cross;
        center_y_sum += (yi + yj) * cross;
        if (out_ndc_bounds) {
            out_ndc_bounds[0] = min(out_ndc_bounds[0], (float)xi);
            out_ndc_bounds[1] = min(out_ndc_bounds[1], (float)yi);
            out_ndc_bounds[2] = max(out_ndc_bounds[2], (float)xi);
            out_ndc_bounds[3] = max(out_ndc_bounds[3], (float)yi);
        }
    }
    if (!isfinite(cross_sum) || fabs(cross_sum) <= 1e-12)
        return 0.0f;

    const double ndc_area = 0.5 * fabs(cross_sum);
    double pixels = ndc_area * 0.25 * (double)sw * (double)sh;
    const double screen_pixels = (double)sw * (double)sh;
    if (pixels > screen_pixels)
        pixels = screen_pixels;
    if (!isfinite(pixels) || pixels <= 0.0)
        return 0.0f;

    if (out_center_weight) {
        const double cx = center_x_sum / (3.0 * cross_sum);
        const double cy = center_y_sum / (3.0 * cross_sum);
        const float radial = Q_clipf((float)(sqrt(cx * cx + cy * cy) * 0.70710678118),
                                     0.0f, 1.0f);
        *out_center_weight = 0.80f + 0.20f * (1.0f - radial);
    }
    return (float)pixels;
}

/* Build the stable per-frame selected-group list: class toggle, distance,
 * front-facing (camera on the reflective side), at least one exact face drawn
 * this frame (visible + in-frustum), and exact clipped projected pixel area.
 * A mild screen-centre weight and relative previous-frame hysteresis rank the
 * bounded capture set. The exact face list stays authoritative; groups are
 * never split and Extra never drops one merely because it is over budget. */
static void ms_select_groups_(const avfx_mirror_effective_t *e,
                              const bsp_t *bsp, int cand_count,
                              const avfx_mirror_candidate_t *cands)
{
    ms_sel_count = 0;
    ms_sel_capture_n = 0;
    ms_plane_count = 0;
    if (!cands || cand_count <= 0 || !bsp || !bsp->faces)
        return;

    const int sw = glr.scene_width > 0 ? glr.scene_width
                 : (glr.fd.width > 0 ? glr.fd.width : 1);
    const int sh = glr.scene_height > 0 ? glr.scene_height
                 : (glr.fd.height > 0 ? glr.fd.height : 1);
    for (int i = 0; i < cand_count; i++) {
        const avfx_mirror_candidate_t *c = &cands[i];
        if (c->surface_class == AVFX_MIRROR_CLASS_FLOOR_SLOPE && !e->floors) continue;
        if (c->surface_class == AVFX_MIRROR_CLASS_WALL && !e->walls) continue;

        /* Front-facing: the camera must be on the reflective (+N_plane) side. */
        if (DotProduct(c->normal, glr.fd.vieworg) - c->plane_dist <= 1.0f) continue;

        float projected_area = 0.0f;
        float weighted_relevance = 0.0f;
        float ndc_bounds[4] = { 1.0f, 1.0f, -1.0f, -1.0f };
        int visible_faces = 0;
        vec3_t visible_center;
        VectorClear(visible_center);
        for (int fr = 0; fr < c->num_face_refs; fr++) {
            int fi = CL_AVFX_MirrorSurfaces_CandidateFace(c, fr);
            if (fi < 0 || fi >= bsp->numfaces
                || bsp->faces[fi].drawframe != glr.drawframe)
                continue;
            visible_faces++;
            const vec3_t *verts = NULL;
            const int num_verts =
                CL_AVFX_MirrorSurfaces_CandidateFacePolygon(c, fr, &verts);
            float center_weight = 0.0f;
            float face_ndc[4];
            vec3_t face_center;
            const float pixels = ms_project_face_pixels_(verts, num_verts, sw, sh,
                                                         &center_weight, face_center,
                                                         face_ndc);
            if (pixels <= 0.0f)
                continue;
            ndc_bounds[0] = min(ndc_bounds[0], face_ndc[0]);
            ndc_bounds[1] = min(ndc_bounds[1], face_ndc[1]);
            ndc_bounds[2] = max(ndc_bounds[2], face_ndc[2]);
            ndc_bounds[3] = max(ndc_bounds[3], face_ndc[3]);
            VectorMA(visible_center, pixels, face_center, visible_center);
            weighted_relevance += pixels * center_weight;
            projected_area += pixels;
        }
        if (visible_faces <= 0)
            continue;
        if (projected_area > 0.0f && isfinite(projected_area)) {
            VectorScale(visible_center, 1.0f / projected_area, visible_center);
        } else {
            /* drawframe is the renderer's authoritative exact-face visibility.
             * Homogeneous projection is only capture RANKING: on Extra it must
             * never turn a visible source face into a missing receiver because
             * of a precision/clip-boundary zero.  Keep it at negligible rank;
             * the GPU applies the final exact clipping during the draw. */
            if (e->quality_eff < 4)
                continue;
            for (int k = 0; k < 3; k++)
                visible_center[k] = 0.5f * (c->bounds[0][k] + c->bounds[1][k]);
            projected_area = 0.001f;
            weighted_relevance = 0.0008f;
            ndc_bounds[0] = ndc_bounds[1] = -1.0f;
            ndc_bounds[2] = ndc_bounds[3] = 1.0f;
        }
        float dist = Distance(glr.fd.vieworg, visible_center);
        if (dist > e->distance_eff) continue;

        if (e->quality_eff < 4 && projected_area < 9.0f)
            continue;

        /* Exact clipped pixel area is primary; a mild screen-centre preference
         * only breaks close calls and cannot promote an off-edge sliver. */
        float score = weighted_relevance;

        if (ms_sel_count >= MS_SEL_MAX) continue;
        ms_sel[ms_sel_count].cand = i;
        ms_sel[ms_sel_count].score = score;
        ms_sel[ms_sel_count].capture_slot = -1;
        memcpy(ms_sel[ms_sel_count].ndc_bounds, ndc_bounds,
               sizeof(ms_sel[ms_sel_count].ndc_bounds));
        ms_sel_count++;
    }

    /* A planar capture is determined solely by the canonical BSP plane, not by
     * the connected receiver id.  q2dm1's arena floor is several disconnected
     * inventory groups on z=768: spending one budget slot per group made only
     * one patch a real mirror while its coplanar neighbours fell back to SSR.
     * Build unique capture families, preserving exact group identity only for
     * receiver coverage and occlusion. */
    for (int i = 0; i < ms_sel_count; i++) {
        const avfx_mirror_candidate_t *c = &cands[ms_sel[i].cand];
        int p = 0;
        for (; p < ms_plane_count; p++) {
            if (ms_plane_match_(c->normal, c->plane_dist,
                                ms_planes[p].normal, ms_planes[p].plane_dist))
                break;
        }
        if (p == ms_plane_count) {
            if (ms_plane_count >= MS_SEL_MAX)
                continue;
            ms_planes[p].rep_cand = ms_sel[i].cand;
            ms_planes[p].rep_score = ms_sel[i].score;
            ms_planes[p].score = ms_sel[i].score;
            VectorCopy(c->normal, ms_planes[p].normal);
            ms_planes[p].plane_dist = c->plane_dist;
            ms_plane_count++;
        } else {
            ms_planes[p].score += ms_sel[i].score;
            if (ms_sel[i].score > ms_planes[p].rep_score) {
                ms_planes[p].rep_cand = ms_sel[i].cand;
                ms_planes[p].rep_score = ms_sel[i].score;
            }
        }
    }

    qsort(ms_planes, ms_plane_count, sizeof(ms_planes[0]), ms_plane_cmp_);

    const int capture_budget = ms_plane_budget_(e);
    int budget = capture_budget;
    ms_stabilize_capture_planes_(budget);
    budget = ms_sel_capture_n;

    for (int i = 0; i < ms_sel_count; i++) {
        const avfx_mirror_candidate_t *c = &cands[ms_sel[i].cand];
        for (int p = 0; p < budget; p++) {
            if (ms_plane_match_(c->normal, c->plane_dist,
                                ms_planes[p].normal, ms_planes[p].plane_dist)) {
                ms_sel[i].capture_slot = p;
                break;
            }
        }
    }

    qsort(ms_sel, ms_sel_count, sizeof(ms_sel[0]), ms_sel_draw_cmp_);

}


/* --------------------------------------------------------------------- */
/* P3 reflected-MODEL capture.
 *
 * Adapted from the RETIRED puddle model-mirror (main.c R_AvfxRenderModelMirror-
 * IfNeeded, now dead + uncalled), which already solved every native-WGL / ANGLE
 * state hazard of hopping through a foreign FBO: full shared-UBO save/restore
 * (alias draws clobber it -> whole-screen tinted ghost), saving the ACTUAL bound
 * FBO + viewport (the HDR / render-scale route does not live in FBO_SCENE at
 * 0,0,scene_w,scene_h), CCW winding inside the pass, comprehensive cache dirty
 * afterwards, re-asserting the scene MRT draw buffers (else the composite
 * resolves the wrong attachments and the effect blanks), and resetting the
 * untracked polygon-offset / blend-equation that some model paths leak.
 * We REUSE its 3-MRT target for the same reason it was built that way: the
 * re-render then runs its NORMAL MRT path, no framebuffer_bound hack.
 *
 * The geometry trick: models are drawn with proj * (view * Rm) — the SAME
 * projection, only the view reflected — so each model rasterises exactly onto
 * the screen pixel where its reflection belongs.  The receiver then samples the
 * capture at its OWN screen UV; no reflected-camera projection is needed.
 */

static bool     ms_capture_valid;   /* the capture holds this plane's reflected scene */
static int ms_liquid_reject=-1;
static float ms_liquid_camera_side;
static vec3_t   ms_capture_normal;
static float    ms_capture_dist;
static float    ms_capture_mix;
/* Scoped owner-known rectangle for dynamic capture layers.  The alias replay
 * reaches those layers through a callback, so carry the already-computed
 * receiver scissor here instead of querying GL state in the hot path. */
static bool     ms_dynamic_capture_scissor_valid;
static GLint    ms_dynamic_capture_scissor[4];
/* Loading-only owner scope for the exact ANGLE reflected-world output layout.
 * Kept here, beside the normal capture owner, so the generic renderer never
 * guesses mirror attachment routing or sampler-feedback cleanup. */
static bool     ms_world_warm_active;
static GLuint   ms_world_warm_saved_fbo;
static bool     ms_world_warm_saved_model_layer;

static bool ms_entity_category_allowed_(const entity_t *e, const model_t *m,
                               void *opaque)
{
    const avfx_mirror_effective_t *ef = opaque;
    if (!e || !m || !m->name[0])
        return false;
    if (!ef)
        return false;

    if (e->flags & RF_Q2PX_PROJECTILE)
        return ef->cat_projectiles;

    /* AVFX celestial SHIPS are MD2 entities carrying RF_AVFX_SKY_CROSS and go
     * through V_AddEntity, so they land in glr.ents.opaque like any alias mesh.
     * Checked FIRST: their sky-shell flags would otherwise trip the generic
     * reject list below.  (Comets / meteors / Sun / Moon / Earth instead draw
     * via dedicated renderer passes that never touch the entity path — they
     * need their own reflected draw and are NOT handled here.) */
    if (e->flags & RF_AVFX_SKY_CROSS)
        return ef->cat_ships;

    /* The shared alias-layer replay admits only opaque bases plus the accepted
     * RF_VIS_* alpha companions.  Category ownership is model-name based, so a
     * tint companion follows the same gate as its physical model. */
    if (e->flags & (RF_WEAPONMODEL | RF_DEPTHHACK | RF_BEAM))
        return false;

    const char *name = m->name;
    /* First-person weapon models live in camera space even when a path drops
     * RF_WEAPONMODEL/RF_DEPTHHACK; reflecting them about a world plane turns
     * the weapon into a huge screen-space sheet (proven in the retired pass). */
    if (Q_stristr(name, "models/weapons/v_") || Q_stristr(name, "/v_"))
        return false;

    const bool is_actor  = !Q_stricmpn(name, "players/", 8) || Q_stristr(name, "models/monsters/");
    const bool is_weapon = Q_stristr(name, "models/weapons/g_") || Q_stristr(name, "models/weapons/w_");
    const bool is_armor  = Q_stristr(name, "models/items/armor/");
    const bool is_item   = !is_armor && Q_stristr(name, "models/items/");

    if (is_actor)  return ef->cat_actors;
    if (is_weapon) return ef->cat_weapons;
    if (is_armor)  return ef->cat_armor;
    if (is_item)   return ef->cat_items;
    return false;
}

static bool ms_entity_allowed_(const entity_t *e, const model_t *m, void *opaque)
{
    const bool allowed = ms_entity_category_allowed_(e, m, opaque);
    if (allowed)
        r_ms.model_candidates++;
    return allowed;
}

/* A capture belongs to its canonical geometric plane.  Disconnected exact
 * receiver groups on that same plane share the image safely; their own face
 * lists still provide independent coverage and occlusion. */
static void ms_set_group_capture_uniform_(const ms_loc_t *loc,
                                          const avfx_mirror_candidate_t *c,
                                          const avfx_mirror_effective_t *ef)
{
    if (loc->model < 0)
        return;
    vec4_t mv;
    mv[0] = (ms_capture_valid
             && ms_plane_match_(c->normal, c->plane_dist,
                                ms_capture_normal, ms_capture_dist))
          ? ms_capture_mix : 0.0f;
    mv[1] = ef->model_strength;
    mv[2] = 1.0f / (float)(glr.scene_width  > 0 ? glr.scene_width  : 1);
    mv[3] = 1.0f / (float)(glr.scene_height > 0 ? glr.scene_height : 1);
    qglUniform4fv(loc->model, 1, mv);
}

/* The receiver pass uses the capture colour as a sampler and later invalidates
 * the engine texture cache because it binds through raw GL.  Consequently a
 * cached GL_ForceTexture(..., 0) is not an unbind: the cache can already claim
 * zero while the real context still has TEXNUM_PP_MODEL_MIRROR attached.  Reusing
 * FBO_MODEL_MIRROR in that state is a render-to-sampler feedback loop. */
static void ms_unbind_capture_sampler_(void)
{
    static const int capture_tmus[] = {
        TMU_AVFX_MODEL_MIRROR, TMU_AVFX_BH_CONSUMPTION,
        TMU_AVFX_REFLECT_COLOR, TMU_AVFX_REFLECT_DEPTH
    };
    for (int i = 0; i < q_countof(capture_tmus); i++) {
        const int tmu = capture_tmus[i];
        if (qglBindTextureUnit) {
            qglBindTextureUnit(tmu, 0);
        } else {
            qglActiveTexture(GL_TEXTURE0 + tmu);
            qglBindTexture(GL_TEXTURE_2D, 0);
            gls.server_tmu = tmu;
        }
        gls.texnums[tmu] = 0;
    }
}

bool R_AvfxMirrorSurfaces_BeginWorldWarmTarget(void)
{
    /* Native WGL does not exhibit the deferred ANGLE/D3D executable build and
     * must not pay an extra loading draw. */
    if (!gl_config.ver_es || ms_world_warm_active)
        return false;
    if (!glr.framebuffer_bound || !glr.avfx_mirror_capture_alive
        || !FBO_MODEL_MIRROR)
        return false;

    /* The receiver may have left this texture bound on a prior map.  Rendering
     * into a texture that is simultaneously attached to a sampler is undefined
     * even when the warm shader does not intentionally read that unit. */
    ms_unbind_capture_sampler_();

    ms_world_warm_saved_fbo = gls.framebuffer;
    ms_world_warm_saved_model_layer = glr.avfx_mirror_model_layer;
    ms_world_warm_active = true;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_MODEL_MIRROR);
    glr.avfx_mirror_model_layer = false;
    /* Exact production reflected-SCENE routing from ms_capture_plane_:
     * colour+bloom are owned here; attachment 2 belongs to the model layer. */
    static const GLenum mirror_scene_mrt[3] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_NONE
    };
    qglDrawBuffers(3, mirror_scene_mrt);
    gls.drawbuffers_dirty = true;
    return true;
}

void R_AvfxMirrorSurfaces_EndWorldWarmTarget(void)
{
    if (!ms_world_warm_active)
        return;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, ms_world_warm_saved_fbo);
    glr.avfx_mirror_model_layer = ms_world_warm_saved_model_layer;
    /* glDrawBuffers is FBO state on native GL and sticky driver state on ANGLE.
     * Force the next ordinary state application to reassert its own authority. */
    gls.drawbuffers_dirty = true;
    ms_world_warm_saved_fbo = 0;
    ms_world_warm_active = false;
}

/* Single ownership seam for the independent mirror-model layer.  Desktop GL
 * keeps the accepted attachment 2/3 routing in the combined capture FBO;
 * GLES uses a second FBO view because its draw-buffer mapping is positional. */
bool R_AvfxMirrorModelAttachmentMap(GLenum *color, GLenum *bloom)
{
    if (!glr.avfx_mirror_model_layer)
        return false;
    if (gls.framebuffer == FBO_MODEL_MIRROR) {
        if (color) *color = GL_COLOR_ATTACHMENT2;
        if (bloom) *bloom = GL_COLOR_ATTACHMENT3;
        return true;
    }
    if (gls.framebuffer == FBO_MODEL_MIRROR_MODELS) {
        if (color) *color = GL_COLOR_ATTACHMENT0;
        if (bloom) *bloom = GL_COLOR_ATTACHMENT1;
        return true;
    }
    return false;
}

void R_AvfxMirrorSurfaces_DrawDynamicCapture(const void *opaque)
{
    const avfx_mirror_effective_t *ef = opaque;
    if (!ef || !ef->model_parent)
        return;
    R_AvfxDynamicReflectionFrameBegin();
    q2px_reflection_captures++;
    q2px_reflection_captures_total++;

    /* Physical translucent projectiles are outside the accepted shared alias
     * replay.  The same category filter admits only the final presentation
     * entity marked after client prediction/server handoff. */
    if (ef->cat_projectiles)
        R_AvfxDrawProjectileAlphaCaptureLayers(ms_entity_allowed_, (void *)ef);

    /* The reflected BSP and ordinary alias meshes need CCW because the mirror
     * matrix reverses their winding.  Particles, sprites and poly-beams are
     * different: they are rebuilt from the already-reflected camera axes, so
     * their final screen-space winding remains the engine's native CW.  Leaving
     * CCW active submitted every trail/BFG draw but culled all of its pixels.
     * Scope CW only around camera-generated dynamic geometry, then restore CCW
     * before the caller replays the local body/weapon alias meshes. */
    qglFrontFace(GL_CW);

    /* Dynamic non-alias layers share the capture's reflected camera and world
     * depth.  Keep Surface Volumes on their single production program; only the
     * output target and reflection plane differ, so EGL/WGL gain no variants. */
    if (ef->cat_surface_volumes) {
        GLenum model_mrt[2];
        if (R_AvfxMirrorModelAttachmentMap(&model_mrt[0], &model_mrt[1])) {
            qglDrawBuffers(1, &model_mrt[0]);
            gls.drawbuffers_dirty = true;
            R_AvfxSurfaceVolumes_DrawMirrorCapture(
                ms_dynamic_capture_scissor_valid
                    ? ms_dynamic_capture_scissor : NULL,
                glr.scene_width, glr.scene_height);
            qglDrawBuffers(2, model_mrt);
            gls.drawbuffers_dirty = true;
        }
    }
    if (ef->cat_projectiles) {
        GL_DrawProjectileBeamsReflection(NULL, 1.0f);
        GL_DrawProjectileParticlesReflection(NULL, 1.0f);
        GL_DrawProjectileSpritesReflection(NULL, 1.0f);
    }

    qglFrontFace(GL_CCW);
}

/* Draw non-entity celestial layers while the reflected camera/FBO is active.
 * The reflected BSP world has already stamped AVFX_STENCIL_BIT_SKY and cleared
 * it wherever a ceiling/wall wins depth.  Keep reflection mode OFF so every sky
 * pass tests that real SKY bit instead of the broad liquid receiver bit. */
static void ms_capture_celestial_(const avfx_mirror_effective_t *ef)
{
    extern bool CL_AVFX_CometsPassWanted(void);

    if (!ef || !ef->model_parent)
        return;

    const bool want_meteors = ef->cat_meteors
        && (glr.avfx_meteors_pass_alive || glr.avfx_meteor_impacts_pass_alive);
    const bool want_comets = ef->cat_comets && CL_AVFX_CometsPassWanted();
    if (!want_meteors && !want_comets)
        return;

    const int saved_reflect_active = r_avfx_sky_reflect_active;
    const float saved_reflect_strength = r_avfx_sky_reflect_strength;
    const float saved_distort_amt = r_avfx_sky_reflect_distort_amt;
    const float saved_distort_speed = r_avfx_sky_reflect_distort_speed;

    r_avfx_sky_reflect_active = 0;
    r_avfx_sky_reflect_strength = 1.0f;
    r_avfx_sky_reflect_distort_amt = 0.0f;
    r_avfx_sky_reflect_distort_speed = 0.0f;

    if (want_meteors) {
        R_DrawAvfxMeteorTrainsPass();
        R_DrawAvfxMeteorParticlesPass();
        R_DrawAvfxMeteorImpactsPass();
    }
    if (want_comets)
        R_DrawAvfxCometsPass();

    r_avfx_sky_reflect_active = saved_reflect_active;
    r_avfx_sky_reflect_strength = saved_reflect_strength;
    r_avfx_sky_reflect_distort_amt = saved_distort_amt;
    r_avfx_sky_reflect_distort_speed = saved_distort_speed;

    /* Raw sky passes deliberately own direct GL state. Re-establish the capture
     * baseline before alias models/Grass continue in the same FBO. */
    R_AvfxBindSceneColorDrawBuffer_();
    qglStencilMask(0xFF);
    qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_BLEND);
    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    qglFrontFace(GL_CCW);
    gls.currentva = VA_NONE;
    gls.array_bits = ~(glArrayBits_t)0;
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = ~(GLuint)0;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
    qglFrontFace(GL_CCW);
}

static void ms_reflect_point_(const GLfloat *m, const vec3_t in, vec3_t out)
{
    out[0] = m[0] * in[0] + m[4] * in[1] + m[8]  * in[2] + m[12];
    out[1] = m[1] * in[0] + m[5] * in[1] + m[9]  * in[2] + m[13];
    out[2] = m[2] * in[0] + m[6] * in[1] + m[10] * in[2] + m[14];
}

static void ms_reflect_direction_(const GLfloat *m, const vec3_t in, vec3_t out)
{
    out[0] = m[0] * in[0] + m[4] * in[1] + m[8]  * in[2];
    out[1] = m[1] * in[0] + m[5] * in[1] + m[9]  * in[2];
    out[2] = m[2] * in[0] + m[6] * in[1] + m[10] * in[2];
}

typedef struct {
    vec4_t sun_dir, sun_color, sun_halo;
    vec4_t moon_dir, moon_phase, moon_halo, moon_color, moon_detail;
    vec4_t earth_dir, earth_phase, earth_halo, earth_color, earth_detail;
    vec4_t moon_rotation, earth_rotation;
    vec4_t bh_dir, bh_bu, bh_bv, bh_post, bh_screen;
} ms_celestial_body_ubo_t;

static ms_celestial_body_ubo_t ms_capture_bodies;

#define MS_SAVE_BODY_LANE(field) \
    memcpy(ms_capture_bodies.field, gls.u_block.avfx_##field, \
           sizeof(ms_capture_bodies.field))
#define MS_RESTORE_BODY_LANE(field) \
    memcpy(gls.u_block.avfx_##field, ms_capture_bodies.field, \
           sizeof(ms_capture_bodies.field))

static void ms_save_celestial_bodies_(void)
{
    MS_SAVE_BODY_LANE(sun_dir);
    MS_SAVE_BODY_LANE(sun_color);
    MS_SAVE_BODY_LANE(sun_halo);
    MS_SAVE_BODY_LANE(moon_dir);
    MS_SAVE_BODY_LANE(moon_phase);
    MS_SAVE_BODY_LANE(moon_halo);
    MS_SAVE_BODY_LANE(moon_color);
    MS_SAVE_BODY_LANE(moon_detail);
    MS_SAVE_BODY_LANE(earth_dir);
    MS_SAVE_BODY_LANE(earth_phase);
    MS_SAVE_BODY_LANE(earth_halo);
    MS_SAVE_BODY_LANE(earth_color);
    MS_SAVE_BODY_LANE(earth_detail);
    MS_SAVE_BODY_LANE(moon_rotation);
    MS_SAVE_BODY_LANE(earth_rotation);
    MS_SAVE_BODY_LANE(bh_dir);
    MS_SAVE_BODY_LANE(bh_bu);
    MS_SAVE_BODY_LANE(bh_bv);
    MS_SAVE_BODY_LANE(bh_post);
    MS_SAVE_BODY_LANE(bh_screen);
}

static void ms_restore_celestial_bodies_(void)
{
    MS_RESTORE_BODY_LANE(sun_dir);
    MS_RESTORE_BODY_LANE(sun_color);
    MS_RESTORE_BODY_LANE(sun_halo);
    MS_RESTORE_BODY_LANE(moon_dir);
    MS_RESTORE_BODY_LANE(moon_phase);
    MS_RESTORE_BODY_LANE(moon_halo);
    MS_RESTORE_BODY_LANE(moon_color);
    MS_RESTORE_BODY_LANE(moon_detail);
    MS_RESTORE_BODY_LANE(earth_dir);
    MS_RESTORE_BODY_LANE(earth_phase);
    MS_RESTORE_BODY_LANE(earth_halo);
    MS_RESTORE_BODY_LANE(earth_color);
    MS_RESTORE_BODY_LANE(earth_detail);
    MS_RESTORE_BODY_LANE(moon_rotation);
    MS_RESTORE_BODY_LANE(earth_rotation);
    MS_RESTORE_BODY_LANE(bh_dir);
    MS_RESTORE_BODY_LANE(bh_bu);
    MS_RESTORE_BODY_LANE(bh_bv);
    MS_RESTORE_BODY_LANE(bh_post);
    MS_RESTORE_BODY_LANE(bh_screen);
}

#undef MS_SAVE_BODY_LANE
#undef MS_RESTORE_BODY_LANE

/* The first reflected sky draw owns the bodyless scene layer.  The callback
 * immediately following that exact draw restores these body lanes and emits
 * only full-minus-bodyless into the model layer. */
static void ms_hide_celestial_bodies_from_scene_(void)
{

    gls.u_block.avfx_sun_color[3] = 0.0f;
    Vector4Clear(gls.u_block.avfx_sun_halo);

    gls.u_block.avfx_moon_phase[1] = 0.0f;
    gls.u_block.avfx_moon_phase[3] = 0.0f;
    Vector4Clear(gls.u_block.avfx_moon_halo);

    gls.u_block.avfx_earth_phase[1] = 0.0f;
    gls.u_block.avfx_earth_phase[3] = 0.0f;
    Vector4Clear(gls.u_block.avfx_earth_halo);

    /* TZ 2026-07-15 — the Black Hole is a celestial object and obeys the SAME
     * mirror gate: with the model-reflection parent or the celestial category off,
     * it must be absent from this capture entirely.
     *
     * Clearing `avfx_bh_bv.w` here is what makes that true for every consumer
     * inside the reflected sky at once, because that lane is the single presence
     * flag the sky and the stars pass both branch on.  This is a SCOPED edit of
     * the capture's UBO copy; ms_capture_plane_ restores the block byte-for-byte
     * afterwards, so the main view is unaffected.
     *
     * Note this does NOT need a black-hole mirror decal or a second LOS atlas: the
     * capture already draws the real sky through the real reflected camera, so the
     * Black Hole renders exactly ONCE inside it, under real reflected BSP depth and
     * the SKY stencil (TZ 11.4). */
    Vector4Clear(gls.u_block.avfx_bh_dir);
    Vector4Clear(gls.u_block.avfx_bh_bu);
    Vector4Clear(gls.u_block.avfx_bh_bv);
    Vector4Clear(gls.u_block.avfx_bh_post);
    Vector4Clear(gls.u_block.avfx_bh_screen);
}

typedef struct {
    bool draw_celestial;
    bool model_attachments_cleared;
    int debug_x, debug_y, debug_w, debug_h;
} ms_world_sky_callback_t;

/* TEMP diagnosing-bugs probe.  Hidden debug level 2 only; removed after the
 * celestial-layer repro goes RED then GREEN. */
static void ms_debug_celestial_layer_readback_(const ms_world_sky_callback_t *ctx)
{
    static int attempts;
    static bool found;
    cvar_t *debug = Cvar_FindVar("cl_avfx_surface_mirror_debug");
    if (!debug || debug->integer < 2 || found || attempts >= 16)
        return;

    const bool full = debug->integer >= 7;
    const int x = full ? 0 : (ctx ? ctx->debug_x : 0);
    const int y = full ? 0 : (ctx ? ctx->debug_y : 0);
    const int w = full ? glr.scene_width
                       : (ctx ? ctx->debug_w : glr.scene_width);
    const int h = full ? glr.scene_height
                       : (ctx ? ctx->debug_h : glr.scene_height);
    if (w <= 0 || h <= 0)
        return;
    const size_t bytes = (size_t)w * (size_t)h * 4u;
    byte *pixels = Z_Malloc(bytes);
    qglReadBuffer(GL_COLOR_ATTACHMENT2);
    qglReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    qglReadBuffer(GL_COLOR_ATTACHMENT0);

    size_t covered = 0;
    size_t colored = 0;
    byte max_alpha = 0;
    byte max_rgb = 0;
    for (size_t i = 0; i < bytes; i += 4) {
        if (pixels[i + 3] > 0)
            covered++;
        if (pixels[i] || pixels[i + 1] || pixels[i + 2])
            colored++;
        if (pixels[i + 3] > max_alpha)
            max_alpha = pixels[i + 3];
        max_rgb = max(max_rgb, max(pixels[i], max(pixels[i + 1], pixels[i + 2])));
    }
    Z_Free(pixels);
    attempts++;
    if (covered > 0)
        found = true;
}

/* Runs from GL_DrawWorldReflected immediately after its first R_DrawSkyBox,
 * while that exact reflected sky geometry is still authoritative.  This
 * avoids reconstructing or replaying stale sky bounds after the nested world
 * walk has restored its outer state. */
static void ms_capture_celestial_sky_layer_(void *opaque)
{
    ms_world_sky_callback_t *ctx = opaque;
    if (!ctx)
        return;

    const bool saved_model_layer = glr.avfx_mirror_model_layer;
    glr.avfx_mirror_model_layer = true;
    GLenum model_mrt[2];
    if (!R_AvfxMirrorModelAttachmentMap(&model_mrt[0], &model_mrt[1])) {
        glr.avfx_mirror_model_layer = saved_model_layer;
        return;
    }
    qglDrawBuffers(2, model_mrt);
    gls.drawbuffers_dirty = true;
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    qglClear(GL_COLOR_BUFFER_BIT);
    ctx->model_attachments_cleared = true;

    if (ctx->draw_celestial) {
        ms_restore_celestial_bodies_();
        const bool saved_bodyless = glr.avfx_mirror_celestial_bodyless;
        glr.avfx_mirror_celestial_bodyless = false;
        glr.avfx_mirror_celestial_replay = true;
        gls.u_block_dirty = true;

        /* COLOR0/1 are sampled by the replay shader, so detach them before
         * binding.  COLOR2/3 remain the active model outputs. */
        qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, GL_NONE, 0);
        qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1,
                                GL_TEXTURE_2D, GL_NONE, 0);
        GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_MODEL_MIRROR);
        GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_MIRROR_BLOOM);

        /* R_DrawSkyBox selects the same shader bits as the bodyless draw, so
         * GL_StateBits intentionally does not rerun shader_setup_3d().  Publish
         * the replay lane explicitly and upload the restored body UBO now;
         * otherwise the GPU keeps the bodyless block and the replay writes no
         * celestial pixels at all. */
        Vector4Clear(gls.u_block.avfx_mirror_capture);
        gls.u_block.avfx_mirror_capture[0] = 1.0f;
        cvar_t *debug = Cvar_FindVar("cl_avfx_surface_mirror_debug");
        if (debug && debug->integer >= 4)
            gls.u_block.avfx_mirror_capture[1] = 1.0f;
        if (debug && debug->integer >= 3) {
            const float cx = (float)(ctx->debug_x + ctx->debug_w / 2);
            const float cy = (float)(ctx->debug_y + ctx->debug_h / 2);
            const float ndc_x = cx * (2.0f / (float)glr.scene_width) - 1.0f;
            const float ndc_y = cy * (2.0f / (float)glr.scene_height) - 1.0f;
            vec3_t forced_dir;
            VectorCopy(gls.u_block.avfx_celestial_forward, forced_dir);
            VectorMA(forced_dir,
                     -ndc_x * gls.u_block.avfx_celestial_screen[0],
                     gls.u_block.avfx_celestial_left, forced_dir);
            VectorMA(forced_dir,
                     ndc_y * gls.u_block.avfx_celestial_screen[1],
                     gls.u_block.avfx_celestial_up, forced_dir);
            VectorNormalize(forced_dir);
            VectorCopy(forced_dir, gls.u_block.avfx_earth_dir);
            gls.u_block.avfx_earth_dir[3] = 300.0f;
            gls.u_block.avfx_earth_phase[0] = 1.0f;
            gls.u_block.avfx_earth_phase[1] = 1.0f;
            gls.u_block.avfx_earth_phase[3] = 1.0f;
        }
        gls.u_block_dirty = true;
        GL_LoadUniforms();

        const bool debug_no_depth = debug && debug->integer >= 5;
        const bool debug_full = debug && debug->integer >= 7;
        if (debug_full) {
            qglDisable(GL_SCISSOR_TEST);
            qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            qglClear(GL_COLOR_BUFFER_BIT);
        }
        if (debug_no_depth)
            qglDisable(GL_DEPTH_TEST);
        R_DrawSkyBox();
        if (debug_no_depth)
            qglEnable(GL_DEPTH_TEST);
        if (debug && debug->integer == 6) {
            qglClearColor(1.0f, 0.0f, 1.0f, 1.0f);
            qglClear(GL_COLOR_BUFFER_BIT);
        }
        ms_debug_celestial_layer_readback_(ctx);
        if (debug_full && ctx->debug_w > 0 && ctx->debug_h > 0) {
            qglEnable(GL_SCISSOR_TEST);
            qglScissor(ctx->debug_x, ctx->debug_y, ctx->debug_w, ctx->debug_h);
        }

        glr.avfx_mirror_celestial_replay = false;
        glr.avfx_mirror_celestial_bodyless = saved_bodyless;
        gls.u_block_dirty = true;
        ms_unbind_capture_sampler_();
        qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, TEXNUM_PP_MODEL_MIRROR, 0);
        qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1,
                                GL_TEXTURE_2D, TEXNUM_PP_MIRROR_BLOOM, 0);
    }

    glr.avfx_mirror_model_layer = saved_model_layer;
    static const GLenum scene_mrt[3] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2
    };
    qglDrawBuffers(3, scene_mrt);
    gls.drawbuffers_dirty = true;

    /* The replay used the sprite VAO and raw sky state.  The caller continues
     * with reflected Grass/model work, so invalidate and physically restore
     * the engine bindings before returning. */
    GL_RestoreEngineVertexArrays();
    gls.currentva = VA_NONE;
    gls.array_bits = ~(glArrayBits_t)0;
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = ~(GLuint)0;
    qglStencilMask(0xFF);
    qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_BLEND);
    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    qglFrontFace(GL_CCW);
}

/* A canonical plane can contain several disconnected inventory groups.  Its
 * reflected-world visibility is anchored to every real receiver face on that
 * plane, not to whichever group happened to rank highest this frame. */
static int      *ms_receiver_faces;
static uint32_t *ms_receiver_face_marks;
static int       ms_receiver_face_cap;
static uint32_t  ms_receiver_face_stamp;

static int ms_build_plane_receiver_faces_(const avfx_mirror_candidate_t *plane,
                                          const avfx_mirror_candidate_t *cands,
                                          int cand_count, const bsp_t *bsp)
{
    if (!plane || !cands || cand_count <= 0 || !bsp || bsp->numfaces <= 0)
        return 0;

    if (ms_receiver_face_cap < bsp->numfaces) {
        ms_receiver_faces = Z_Realloc(ms_receiver_faces,
                                      (size_t)bsp->numfaces * sizeof(*ms_receiver_faces));
        ms_receiver_face_marks = Z_Realloc(ms_receiver_face_marks,
                                           (size_t)bsp->numfaces * sizeof(*ms_receiver_face_marks));
        ms_receiver_face_cap = bsp->numfaces;
        memset(ms_receiver_face_marks, 0,
               (size_t)ms_receiver_face_cap * sizeof(*ms_receiver_face_marks));
        ms_receiver_face_stamp = 0;
    }

    if (++ms_receiver_face_stamp == 0) {
        memset(ms_receiver_face_marks, 0,
               (size_t)ms_receiver_face_cap * sizeof(*ms_receiver_face_marks));
        ms_receiver_face_stamp = 1;
    }

    int count = 0;
    for (int i = 0; i < cand_count; i++) {
        const avfx_mirror_candidate_t *c = &cands[i];
        if (!ms_plane_match_(plane->normal, plane->plane_dist,
                             c->normal, c->plane_dist))
            continue;
        for (int fr = 0; fr < c->num_face_refs; fr++) {
            const int fi = CL_AVFX_MirrorSurfaces_CandidateFace(c, fr);
            if (fi < 0 || fi >= bsp->numfaces
                || ms_receiver_face_marks[fi] == ms_receiver_face_stamp)
                continue;
            ms_receiver_face_marks[fi] = ms_receiver_face_stamp;
            ms_receiver_faces[count++] = fi;
        }
    }
    return count;
}

/* Dynamic colour is sampled only at this plane's visible receiver pixels.
 * Keep the reflected WORLD and every attachment clear full-target (the old
 * bounded clear leaked the previous plane), then bound only the later dynamic
 * layers.  Padding covers roughness taps, bloom and fast projectile trails. */
static bool ms_dynamic_scissor_from_ndc_(const float ndc[4], GLint out[4])
{
    if (!ndc || !out || glr.scene_width <= 0 || glr.scene_height <= 0
        || !isfinite(ndc[0]) || !isfinite(ndc[1])
        || !isfinite(ndc[2]) || !isfinite(ndc[3])
        || ndc[0] > ndc[2] || ndc[1] > ndc[3])
        return false;

    const int sw = glr.scene_width;
    const int sh = glr.scene_height;
    const int pad = max(32, min(sw, sh) / 40);
    int x0 = (int)floorf((ndc[0] * 0.5f + 0.5f) * (float)sw) - pad;
    int y0 = (int)floorf((ndc[1] * 0.5f + 0.5f) * (float)sh) - pad;
    int x1 = (int)ceilf ((ndc[2] * 0.5f + 0.5f) * (float)sw) + pad;
    int y1 = (int)ceilf ((ndc[3] * 0.5f + 0.5f) * (float)sh) + pad;
    x0 = max(0, min(x0, sw));
    y0 = max(0, min(y0, sh));
    x1 = max(x0, min(x1, sw));
    y1 = max(y0, min(y1, sh));
    if (x1 <= x0 || y1 <= y0)
        return false;
    out[0] = x0;
    out[1] = y0;
    out[2] = x1 - x0;
    out[3] = y1 - y0;
    return true;
}

/* Bound ALL faces that ms_draw_selection_ will submit, including faces whose
 * flat polygon had zero projected ranking area. The ranking rectangle is not
 * a coverage proof: displaced receivers can rasterise beyond it. */
static bool ms_world_sample_rect_(const bsp_t *bsp,
                                  const avfx_mirror_candidate_t *cands,
                                  bool tess_on, int first, int end, int rect[4])
{
    float ndc[4] = {1.0f, 1.0f, -1.0f, -1.0f};
    const float expand = tess_on
        ? Q2PX_BspTess_MaxOutwardDisplacement() + 1.0f : 1.0f;
    int faces = 0;
    for (int s = first; s < end; s++) {
        const avfx_mirror_candidate_t *c = &cands[ms_sel[s].cand];
        for (int fr = 0; fr < c->num_face_refs; fr++) {
            const int fi = CL_AVFX_MirrorSurfaces_CandidateFace(c, fr);
            if (fi < 0 || fi >= bsp->numfaces
                || bsp->faces[fi].drawframe != glr.drawframe)
                continue;
            const vec3_t *verts = NULL;
            const int count = CL_AVFX_MirrorSurfaces_CandidateFacePolygon(c, fr, &verts);
            if (!verts || count < 3)
                return false;
            vec3_t mins, maxs;
            VectorCopy(verts[0], mins); VectorCopy(verts[0], maxs);
            for (int v = 1; v < count; v++)
                for (int a = 0; a < 3; a++) {
                    mins[a] = min(mins[a], verts[v][a]);
                    maxs[a] = max(maxs[a], verts[v][a]);
                }
            if (!mirror_sample_bounds_add(ndc, gls.u_block.m_vp, mins, maxs, expand))
                return false;
            faces++;
        }
    }
    return faces > 0 && mirror_sample_bounds_rect(
        ndc, glr.scene_width, glr.scene_height, rect);
}

/* Everything the reflected Surface Volumes SKY half needs at its
 * authoritative point (inside GL_DrawWorldReflected, right after the
 * reflected R_DrawSkyBox, before Grass/opaque aliases). */
typedef struct {
    bool  enabled;
    bool  scissor_valid;
    GLint scissor[4];
    int   scene_width, scene_height;
    bool  ran;
} ms_reflected_sky_ctx_t;

static void ms_reflected_sky_complete_(void *opaque)
{
    ms_reflected_sky_ctx_t *ctx = opaque;

    if (!ctx || !ctx->enabled)
        return;
    /* ZERO GL work when the family will refuse anyway: this callback runs
     * inside GL_DrawWorldReflected for EVERY captured plane, and touching
     * scissor/blend/stencil state here with the master off starved the
     * remaining planes (projectile-proof captures fell 4x, reflected beams
     * to 0 — 2026-08-15 sweep). */
    if (!R_AvfxSurfaceVolumes_SkyPassWanted())
        return;
    /* The reflected SKY stencil was just written by this nested pass; the
     * classic skyfaces counter is NOT consulted — with the AVFX shader sky
     * path it stays 0 while the stencil is real (the exact false zero that
     * kept this half dead, SVSKYGATE mc=0). */
    if (ctx->scissor_valid) {
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(ctx->scissor[0], ctx->scissor[1],
                   ctx->scissor[2], ctx->scissor[3]);
    }
    ctx->ran = R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(
        ctx->scissor_valid ? ctx->scissor : NULL,
        ctx->scene_width, ctx->scene_height);
    qglDisable(GL_SCISSOR_TEST);
    /* The raw pass restores the engine's forward baseline; this nested
     * reflected pass is still the owner of CCW winding and depth state. */
    qglFrontFace(GL_CCW);
    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    qglStencilMask(0xFF);
    qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_BLEND);
}

/* Build an OpenGL oblique near-plane projection for one planar capture. The
 * reflected camera lives behind the physical mirror, but only geometry on the
 * original viewer side may appear in the mirror. Applying the world plane as
 * the hardware near plane clips complete and crossing BSP polygons uniformly,
 * including models, without per-shader discard paths. */
static bool ms_build_oblique_projection_(const GLfloat *base_proj,
                                         const GLfloat *mirror_view,
                                         const vec3_t normal, float plane_dist,
                                         mat4_t out)
{
    if (!base_proj || !mirror_view || !normal || !out)
        return false;

    /* World plane dot(N,X) - D = 0 -> camera plane transpose(inv(V))*P. */
    vec4_t clip;
    clip[0] = mirror_view[0] * normal[0]
            + mirror_view[4] * normal[1]
            + mirror_view[8] * normal[2];
    clip[1] = mirror_view[1] * normal[0]
            + mirror_view[5] * normal[1]
            + mirror_view[9] * normal[2];
    clip[2] = mirror_view[2] * normal[0]
            + mirror_view[6] * normal[1]
            + mirror_view[10] * normal[2];
    /* A small front-side bias removes the receiver itself from its capture. */
    clip[3] = -(plane_dist + 0.25f)
            - clip[0] * mirror_view[12]
            - clip[1] * mirror_view[13]
            - clip[2] * mirror_view[14];

    /* The reflected eye must be on the rejected (negative) side. */
    if (!isfinite(clip[0]) || !isfinite(clip[1])
        || !isfinite(clip[2]) || !isfinite(clip[3]) || clip[3] >= -0.001f)
        return false;
    if (fabsf(base_proj[0]) < 1.0e-8f || fabsf(base_proj[5]) < 1.0e-8f
        || fabsf(base_proj[14]) < 1.0e-8f)
        return false;

    vec4_t q;
    q[0] = ((clip[0] >= 0.0f ? 1.0f : -1.0f) + base_proj[8]) / base_proj[0];
    q[1] = ((clip[1] >= 0.0f ? 1.0f : -1.0f) + base_proj[9]) / base_proj[5];
    q[2] = -1.0f;
    q[3] = (1.0f + base_proj[10]) / base_proj[14];

    const float denom = Dot4Product(clip, q);
    if (!isfinite(denom) || fabsf(denom) < 1.0e-8f)
        return false;

    /* row2 + row3 becomes scale * clip. The desired world side is clip>0,
     * therefore scale must stay positive. The textbook corner formula can
     * produce a negative denominator while the reflected camera looks almost
     * parallel to a wall; using that sign inverts the half-space and exposes
     * exactly the geometry behind the mirror. */
    const float scale = fabsf(2.0f / denom);
    memcpy(out, base_proj, sizeof(mat4_t));
    out[2]  = clip[0] * scale - base_proj[3];
    out[6]  = clip[1] * scale - base_proj[7];
    out[10] = clip[2] * scale - base_proj[11];
    out[14] = clip[3] * scale - base_proj[15];
    return isfinite(out[2]) && isfinite(out[6])
        && isfinite(out[10]) && isfinite(out[14]);
}

/* Render the reflected SCENE for ONE plane into the capture target.
 *
 * Bugs/91 #1/#3/#4 — this used to be "the reflected MODEL capture" with the
 * world re-render buried inside it, so it inherited the model gates: with every
 * model category off it did nothing, and even with them on it declared the
 * capture INVALID unless a model happened to draw (`drew_any`).  The receiver
 * then fell back to the screen-space base, which can only ever address geometry
 * already on screen — the smeared band / radial rays the PO reported.  The
 * reflected WORLD is the mirror's foundation and always runs; models, Grass and
 * the local body are optional layers ON TOP, each still zero work when off. */
static bool ms_world_sample_stencil;

/* The sample mask and the sky marker are independent owners of one stencil.
 * Keep sample rejection active when world batches update their sky bit. */
void R_AvfxMirrorSurfaces_WorldStencil(bool write_sky, bool sky)
{
    const unsigned sample = ms_world_sample_stencil
        && gls.framebuffer == FBO_MODEL_MIRROR ? AVFX_STENCIL_OWNER_LIQUID_SAMPLE : 0;
    if (write_sky || sample) {
        qglEnable(GL_STENCIL_TEST);
        qglStencilFunc(sample ? GL_EQUAL : GL_ALWAYS,
            sample | (sky ? AVFX_STENCIL_OWNER_SKY : 0), sample ? sample : 0xFF);
        qglStencilOp(GL_KEEP, GL_KEEP,
            write_sky ? (sky ? GL_REPLACE : GL_ZERO) : GL_KEEP);
        qglStencilMask(write_sky ? AVFX_STENCIL_OWNER_SKY : 0);
    } else {
        qglDisable(GL_STENCIL_TEST);
        qglStencilMask(0xFF);
    }
}

static void ms_capture_plane_(const avfx_mirror_effective_t *ef,
                              const avfx_mirror_candidate_t *plane,
                              const bsp_t *bsp,
                              const int *receiver_faces, int num_receiver_faces,
                              const float receiver_ndc[4],
                              const int *world_sample_rect,
                              const avfx_lp_sample_bounds_t *liquid_samples)
{
    ms_capture_valid = false;
    ms_dynamic_capture_scissor_valid = false;
    if (!glr.avfx_mirror_capture_alive) return;
    if (!FBO_MODEL_MIRROR)      return;
    if (!glr.framebuffer_bound) return;
    if (glr.scene_width <= 0 || glr.scene_height <= 0) return;
    if (!gl_static.world.buffer || !bsp || !bsp->faces || !bsp->nodes) return;
    R_AvfxLiquidPlanar_CostMark(NULL);

    /* Alias/world subpasses mutate renderer-global entity state.  In
     * particular the local first-person body uses a stack entity; leaving
     * glr.ent pointing at it made the next plane capture consume a dangling
     * pointer and produced the deterministic 0xC0000409 fast-fail. */
    entity_t *const saved_ent = glr.ent;
    const bool saved_mirror_model_layer = glr.avfx_mirror_model_layer;
    const bool saved_mirror_celestial_bodyless =
        glr.avfx_mirror_celestial_bodyless;
    const bool saved_mirror_celestial_marker =
        glr.avfx_mirror_celestial_marker;
    const bool saved_mirror_celestial_replay = glr.avfx_mirror_celestial_replay;
    vec3_t saved_entaxis[3];
    for (int i = 0; i < 3; i++)
        VectorCopy(glr.entaxis[i], saved_entaxis[i]);
    const bool saved_entrotated = glr.entrotated;
    const float saved_entscale = glr.entscale;
    const float saved_entcullscale = glr.entcullscale;
    mat4_t saved_entmatrix;
    memcpy(saved_entmatrix, glr.entmatrix, sizeof(saved_entmatrix));

    /* Reflection about the group's canonical original-BSP plane.  The plane is
     * dot(N,X) = plane_dist, so a point on it is N*plane_dist and the retired
     * pass's pd = -dot(N,P0) is simply -plane_dist.  Column-major. */
    const float Nx = plane->normal[0], Ny = plane->normal[1], Nz = plane->normal[2];
    const float pd = -plane->plane_dist;
    GLfloat Rm[16];
    Rm[0]=1.0f-2.0f*Nx*Nx; Rm[4]=-2.0f*Nx*Ny;     Rm[8]=-2.0f*Nx*Nz;      Rm[12]=-2.0f*Nx*pd;
    Rm[1]=-2.0f*Ny*Nx;     Rm[5]=1.0f-2.0f*Ny*Ny; Rm[9]=-2.0f*Ny*Nz;      Rm[13]=-2.0f*Ny*pd;
    Rm[2]=-2.0f*Nz*Nx;     Rm[6]=-2.0f*Nz*Ny;     Rm[10]=1.0f-2.0f*Nz*Nz; Rm[14]=-2.0f*Nz*pd;
    Rm[3]=0.0f;            Rm[7]=0.0f;            Rm[11]=0.0f;            Rm[15]=1.0f;

    GLfloat saved_view[16], mirror_view[16];
    mat4_t saved_proj, mirror_proj;
    memcpy(saved_view, glr.viewmatrix, sizeof(saved_view));
    memcpy(saved_proj, gls.proj_matrix, sizeof(saved_proj));
    GL_MultMatrix(mirror_view, saved_view, Rm);          /* view * reflect */
    if (!ms_build_oblique_projection_(saved_proj, mirror_view,
                                      plane->normal, plane->plane_dist,
                                      mirror_proj))
        return;
    /* A reflected view matrix alone is not a reflected camera.  The BSP sky
     * clipper/skybox, Grass and alias culling read these renderer globals
     * directly.  Keeping the forward eye here made the capture projection and
     * its sky/culling origin disagree, so merely changing pitch/yaw could swap
     * large pieces of the image on a mirror receiver (Bugs/92). */
    vec3_t saved_vieworg, reflected_vieworg;
    vec3_t saved_viewaxis[3], reflected_viewaxis[3];
    cplane_t saved_frustum[4];
    mat4_t saved_skymatrix[2];
    VectorCopy(glr.fd.vieworg, saved_vieworg);
    ms_reflect_point_(Rm, saved_vieworg, reflected_vieworg);
    for (int i = 0; i < 3; i++) {
        VectorCopy(glr.viewaxis[i], saved_viewaxis[i]);
        ms_reflect_direction_(Rm, saved_viewaxis[i], reflected_viewaxis[i]);
    }
    memcpy(saved_frustum, glr.frustumPlanes, sizeof(saved_frustum));
    memcpy(saved_skymatrix, glr.skymatrix, sizeof(saved_skymatrix));

    static unsigned char saved_ublock[sizeof(gls.u_block)];
    memcpy(saved_ublock, &gls.u_block, sizeof(gls.u_block));
    const GLuint saved_fbo = gls.framebuffer;
    GLint saved_viewport[4];
    memcpy(saved_viewport, gls.viewport, sizeof(saved_viewport));

    /* The previous receiver sampled COLOR0 from this same FBO.  Before reusing
     * the target for another canonical plane, detach that texture from the
     * sampler unit explicitly.  Leaving it bound creates an undefined
     * render-to-texture feedback loop; native WGL survives the world draw but
     * faults in nvoglv64 as soon as an alias shader runs in capture #2. */
    ms_unbind_capture_sampler_();

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_MODEL_MIRROR);
    glr.avfx_mirror_model_layer = false;
    GL_ViewportTracked(0, 0, glr.scene_width, glr.scene_height);
    /* The mirror scene owns colour+bloom only.  Attachment 2 belongs to the
     * independent model layer; routing the ordinary packed-depth output there
     * needlessly aliases two semantic owners and breaks the RGBA16F MRT on
     * ANGLE.  Real occlusion is carried by the shared depth/stencil buffer. */
    static const GLenum mm_mrt[3] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_NONE
    };
    qglDrawBuffers(3, mm_mrt);
    gls.drawbuffers_dirty = true;
    /* FULL-TARGET CLEAR INVARIANT. Every plane reuses this target: no pixel may
     * retain a previous plane. The retired flat-ranking rectangle bounded both
     * clear and draw and did not enclose displaced receivers (2026-07-25).
     * Clear unconditionally, then optionally bound WORLD raster work using
     * separately proven displaced-receiver + filter support. Uncertain bounds
     * fall back to a full world draw. Viewport, resolution and samples stay
     * unchanged; the later dynamic/model layers retain their own scope. */
    qglDisable(GL_SCISSOR_TEST);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDepthMask(GL_TRUE);
    qglStencilMask(0xFF);
    qglDisable(GL_BLEND);
    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    GL_DepthRange(0.0f, 1.0f);
    GL_ClearDepth(1.0f);
    qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    R_AvfxLiquidPlanar_CostMark("setup-clear");

    /* Enter one coherent reflected-camera scope for every layer of this
     * capture.  PVS remains the player's PVS by design; only eye-relative
     * traversal, sky clipping, shader camera data and model/Grass culling are
     * reflected. */
    VectorCopy(reflected_vieworg, glr.fd.vieworg);
    for (int i = 0; i < 3; i++)
        VectorCopy(reflected_viewaxis[i], glr.viewaxis[i]);

    for (int i = 0; i < 4; i++) {
        vec3_t plane_point, reflected_point;
        glr.frustumPlanes[i] = saved_frustum[i];
        VectorScale(saved_frustum[i].normal, saved_frustum[i].dist, plane_point);
        ms_reflect_point_(Rm, plane_point, reflected_point);
        ms_reflect_direction_(Rm, saved_frustum[i].normal,
                              glr.frustumPlanes[i].normal);
        glr.frustumPlanes[i].dist =
            DotProduct(glr.frustumPlanes[i].normal, reflected_point);
        glr.frustumPlanes[i].type = PLANE_NON_AXIAL;
        SetPlaneSignbits(&glr.frustumPlanes[i]);
    }

    VectorCopy(glr.fd.vieworg, gls.u_block.vieworg);
    VectorCopy(glr.fd.vieworg, gls.u_block.avfx_volfog_camera);
    VectorCopy(glr.fd.vieworg, gls.u_block.avfx_volclouds_camera);
    /* The forward half-resolution cloud texture and forward celestial axes
     * belong to the main camera. Sampling them in a reflected capture glues
     * AVFX sky/cloud shapes to screen pixels, so rotating in place makes the
     * reflection crawl across a fixed wall. Force the sky shader's inline
     * path and feed the reflected camera basis instead. */
    VectorCopy(glr.viewaxis[0], gls.u_block.avfx_celestial_forward);
    gls.u_block.avfx_celestial_forward[3] = 0.0f;
    VectorCopy(glr.viewaxis[1], gls.u_block.avfx_celestial_left);
    gls.u_block.avfx_celestial_left[3] = 0.0f;
    VectorCopy(glr.viewaxis[2], gls.u_block.avfx_celestial_up);
    gls.u_block.avfx_celestial_up[3] = 0.0f;
    gls.u_block.avfx_volclouds_pass_active[0] = 0.0f;
    R_RotateForSky();
    memcpy(gls.u_block.m_sky, glr.skymatrix, sizeof(gls.u_block.m_sky));
    const bool celestial_layer = ef && ef->model_parent && ef->cat_planets
                               && ef->model_strength > 0.001f;
    glr.avfx_mirror_celestial_bodyless = !celestial_layer;
    glr.avfx_mirror_celestial_marker = celestial_layer;
    gls.u_block_dirty = true;

    /* All capture layers share the same physical mirror clip plane. */
    gl_backend->load_matrix(GL_PROJECTION, mirror_proj);

    /* (1) The reflected WORLD — colour AND depth.  This IS the planar base: a
     * mirror is a mirror, so it must show the real room including what the
     * forward camera cannot see (geometry behind the player reflects into the
     * frustum).  It doubles as the occluder depth for the models below, which is
     * what stops the through-wall leak that forced the retired puddle mirror
     * down to a tiny local cluster.  The reflection reverses winding -> CCW. */
    qglFrontFace(GL_CCW);
    ms_reflected_sky_ctx_t reflected_sky_ctx = {0};
    reflected_sky_ctx.enabled = ef->model_parent && ef->cat_surface_volumes;
    reflected_sky_ctx.scissor_valid =
        ms_dynamic_scissor_from_ndc_(receiver_ndc, reflected_sky_ctx.scissor);
    reflected_sky_ctx.scene_width = glr.scene_width;
    reflected_sky_ctx.scene_height = glr.scene_height;
    cplane_t full_reflected_frustum[4];
    memcpy(full_reflected_frustum, glr.frustumPlanes, sizeof(full_reflected_frustum));
    if (world_sample_rect) {
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(world_sample_rect[0], world_sample_rect[1],
                   world_sample_rect[2], world_sample_rect[3]);
        r_ms.world_raster_pixels += (uint64_t)world_sample_rect[2] * world_sample_rect[3];
        r_ms.world_bounded_captures++;
        mat4_t world_vp;
        float crop_planes[4][4], max_abs[3];
        GL_MultMatrix(world_vp, mirror_proj, mirror_view);
        const float expand = Q2PX_BspTess_WorldCullExpansion();
        for (int a = 0; a < 3; a++)
            max_abs[a] = max(fabsf(bsp->nodes->mins[a]), fabsf(bsp->nodes->maxs[a]))
                       + expand + 1.0f;
        if (mirror_sample_frustum(crop_planes, world_vp, world_sample_rect,
                                  glr.scene_width, glr.scene_height, max_abs)) {
            r_ms.world_frustum_captures++;
            for (int i = 0; i < 4; i++) {
                VectorCopy(crop_planes[i], glr.frustumPlanes[i].normal);
                glr.frustumPlanes[i].dist = crop_planes[i][3];
                glr.frustumPlanes[i].type = PLANE_NON_AXIAL;
                SetPlaneSignbits(&glr.frustumPlanes[i]);
            }
        }
    } else {
        r_ms.world_raster_pixels += (uint64_t)glr.scene_width * glr.scene_height;
    }
    /* Sparse rain support: shade the union of actual receiver rectangles,
     * not the empty gaps inside their common rectangle. The private target
     * has just been fully cleared. World and sky batches preserve this sample owner while updating
     * their separate sky marker. */
    const bool sparse_liquid=liquid_samples && liquid_samples->count>0;
    if(sparse_liquid){
        qglStencilMask(AVFX_STENCIL_OWNER_LIQUID_SAMPLE);
        qglClearStencil(AVFX_STENCIL_OWNER_LIQUID_SAMPLE);
        qglEnable(GL_SCISSOR_TEST);
        for(unsigned i=0;i<liquid_samples->count;i++){
            const int *r=liquid_samples->pieces[i];
            qglScissor(r[0],r[1],r[2],r[3]);
            qglClear(GL_STENCIL_BUFFER_BIT);
        }
        qglClearStencil(0);
        qglScissor(world_sample_rect[0],world_sample_rect[1],world_sample_rect[2],world_sample_rect[3]);
        ms_world_sample_stencil=true;
        R_AvfxMirrorSurfaces_WorldStencil(false,false);
    }
    GL_DrawWorldReflected(mirror_view, receiver_faces, num_receiver_faces,
                          ms_reflected_sky_complete_, &reflected_sky_ctx);
    R_AvfxLiquidPlanar_CostMark("world");
    if(sparse_liquid){
        ms_world_sample_stencil=false;
        qglDisable(GL_STENCIL_TEST);qglDisable(GL_SCISSOR_TEST);
        qglStencilMask(AVFX_STENCIL_OWNER_LIQUID_SAMPLE);
        qglClearStencil(0);qglClear(GL_STENCIL_BUFFER_BIT);qglStencilMask(0xFF);
    }
    /* The bounded world is only one layer. Grass, movers and alias layers
     * retain their complete reflected-camera frustum and existing bounds. */
    memcpy(glr.frustumPlanes, full_reflected_frustum, sizeof(full_reflected_frustum));
    qglDisable(GL_SCISSOR_TEST);
    glr.avfx_mirror_celestial_bodyless = false;
    glr.avfx_mirror_celestial_marker = false;

    memcpy(glr.viewmatrix, mirror_view, sizeof(mirror_view));
    GL_ForceMatrix(glr.viewmatrix);

    /* SSR-MOVERS-1: same architectural entities as the forward scene; before
     * model attachments, independent of model categories and their strength. */
    GL_DrawBspModelsReflected();

    /* The reflected Surface Volumes SKY half already ran inside the
     * sky_complete callback above, at its authoritative point.  The scissor
     * stays computed for the dynamic model callback below. */
    GLint dynamic_scissor[4];
    const bool dynamic_scissor_valid =
        ms_dynamic_scissor_from_ndc_(receiver_ndc, dynamic_scissor);

    /* Grass is static scene content.  Draw it before switching attachment
     * ownership so the scene strength controls it with the reflected room. */
    /* The same proven receiver/filter support bounds grass colour and its
     * canonical depth. SSAA uses point-sampled same-pixel accumulation: none
     * of its centered jitter samples reads neighbouring output pixels.
     * Keep this scissor through all sample clears, depth blits and resolves;
     * otherwise every small mirror pays several full-target grass passes.
     * Target size, grass population, jitter and sample count stay identical. */
    if (world_sample_rect) {
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(world_sample_rect[0], world_sample_rect[1],
                   world_sample_rect[2], world_sample_rect[3]);
    }
    if (ef->surface_objects) {
        R_AvfxObjectShadows_PrepareView();
        R_AvfxGrass_Draw();
        R_AvfxLiquidPlanar_CostMark("grass");
        R_AvfxFoliage_Draw(true);
        R_AvfxLiquidPlanar_CostMark("foliage");
    }
    qglDisable(GL_SCISSOR_TEST);

    /* Preserve reflected-world depth/stencil, but start dynamic/model colour on
     * transparent attachments.  Desktop routes into attachments 2/3 of the
     * combined FBO; GLES uses the positional 0/1 view of the same textures. */
    glr.avfx_mirror_model_layer = true;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER,
        gl_config.ver_es ? FBO_MODEL_MIRROR_MODELS : FBO_MODEL_MIRROR);
    GLenum model_mrt[2];
    const bool model_target_ok =
        R_AvfxMirrorModelAttachmentMap(&model_mrt[0], &model_mrt[1]);
    Q_assert(model_target_ok);
    if (!model_target_ok) {
        model_mrt[0] = GL_COLOR_ATTACHMENT0;
        model_mrt[1] = GL_COLOR_ATTACHMENT1;
    }
    qglDrawBuffers(2, model_mrt);
    gls.drawbuffers_dirty = true;
    qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    qglClear(GL_COLOR_BUFFER_BIT);
    R_AvfxLiquidPlanar_CostMark("objects-model-clear");

    if (dynamic_scissor_valid) {
        memcpy(ms_dynamic_capture_scissor, dynamic_scissor,
               sizeof(ms_dynamic_capture_scissor));
        ms_dynamic_capture_scissor_valid = true;
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(dynamic_scissor[0], dynamic_scissor[1],
                   dynamic_scissor[2], dynamic_scissor[3]);
    } else {
        qglDisable(GL_SCISSOR_TEST);
    }

    /* (2) Reflected non-entity sky objects. They draw inside the capture and are
     * clipped by the reflected world's real SKY stencil, so indoor mirrors cannot
     * receive meteors/comets through a closed ceiling. */
    ms_capture_celestial_(ef);
    /* Package-2 ingestion particles are a separate opt-in below the mirror's
     * model-reflection parent + Celestial bodies category.  Draw the SAME cached
     * stream with this capture's reflected camera and physical SKY stencil; the
     * call deliberately leaves this mirror FBO/draw buffer owned by the capture. */
    R_DrawAvfxBlackHoleConsumptionMirrorCapture(1.0f);
    R_DrawAvfxBlackHoleSurfaceLiftMirrorCapture(1.0f);

    /* (3) Reflected models, depth-tested against the reflected world.  Optional
     * layer: with the model parent off (or every category off) this loop draws
     * nothing and the capture still holds the correct reflected world. */
    const int saved_shadows = gl_shadows ? gl_shadows->integer : 0;
    if (gl_shadows) gl_shadows->integer = 0;   /* shadows are pointless in a reflection */
    if (ef->model_parent) {
        /* Grass and other raw passes restore the forward CW baseline. The
         * reflected alias camera still reverses winding: reassert ownership
         * before bases and their coplanar highlight companions are replayed.
         * Otherwise back faces occlude the fill and leave only shell outlines. */
        qglFrontFace(GL_CCW);
        R_AvfxDrawAliasCaptureLayers(ms_entity_allowed_, ef);
        ms_dynamic_capture_scissor_valid = false;
        /* (3b) The LOCAL first-person body (+ its linked weapon).  In first person the
         * client never adds your own body to the entity list, so it can never appear in
         * the loop above — the client module feeds it separately.  Reflecting it is the
         * whole point of "including your own body in first person (mirror only)": you
         * see YOURSELF in the mirror, but nothing changes on the direct view. */
        if (ef->cat_actors) {
            const entity_t *lbody = NULL, *lweap = NULL;
            if (CL_AVFX_MirrorSurfaces_GetLocalBody(&lbody, &lweap) && lbody) {
                const entity_t *feed[2] = { lbody, lweap };
                for (int k = 0; k < 2; k++) {
                    if (!feed[k])
                        continue;
                    model_t *lm = MOD_ForHandle(feed[k]->model);
                    if (!lm || lm->type != MOD_ALIAS)
                        continue;
                    entity_t le = *feed[k];   /* local copy: glr.ent is non-const */
                    /* The feed carries the WORLD-space body; strip the first-person
                     * flags so it is not treated as camera-space geometry. */
                    le.flags &= ~(RF_WEAPONMODEL | RF_DEPTHHACK);
                    glr.ent = &le;
                    GL_SetEntityAxis();
                    GL_DrawAliasModel(lm);
                }
            }
        }
    }

    if (gl_shadows) gl_shadows->integer = saved_shadows;
    R_AvfxLiquidPlanar_CostMark("models");

    /* The callback scope ended.  Never let a later capture inherit this
     * plane's receiver rectangle, including model-parent-off captures. */
    ms_dynamic_capture_scissor_valid = false;

    /* No later restore path may inherit the receiver-bounded target. */
    qglDisable(GL_SCISSOR_TEST);

    /* --- Restore (mirrors the proven retired pass step for step) --- */
    VectorCopy(saved_vieworg, glr.fd.vieworg);
    for (int i = 0; i < 3; i++)
        VectorCopy(saved_viewaxis[i], glr.viewaxis[i]);
    memcpy(glr.frustumPlanes, saved_frustum, sizeof(saved_frustum));
    memcpy(glr.skymatrix, saved_skymatrix, sizeof(saved_skymatrix));
    memcpy(&gls.u_block, saved_ublock, sizeof(gls.u_block));
    gls.u_block_dirty = true;
    memcpy(glr.viewmatrix, saved_view, sizeof(saved_view));
    qglFrontFace(GL_CW);
    qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glr.avfx_mirror_model_layer = saved_mirror_model_layer;
    glr.avfx_mirror_celestial_bodyless = saved_mirror_celestial_bodyless;
    glr.avfx_mirror_celestial_marker = saved_mirror_celestial_marker;
    glr.avfx_mirror_celestial_replay = saved_mirror_celestial_replay;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_viewport[0], saved_viewport[1],
                       saved_viewport[2], saved_viewport[3]);
    gl_backend->load_matrix(GL_PROJECTION, saved_proj);
    GL_ForceMatrix(glr.viewmatrix);

    /* The pass hopped through a foreign FBO and ran the alias path: the real GL
     * program/VAO/VBO/texture/draw-buffer state may differ from the cache. */
    qglActiveTexture(GL_TEXTURE0);
    for (int tmu = 0; tmu < MAX_TMUS; tmu++)
        gls.texnums[tmu] = ~(GLuint)0;
    gls.texnumcube = ~(GLuint)0;
    gls.server_tmu = MAX_TMUS;
    gls.client_tmu = MAX_TMUS;
    gls.currentva   = VA_NONE;
    gls.currentmatrix = NULL;
    gls.array_bits  = ~(glArrayBits_t)0;
    gls.state_bits  = (glStateBits_t)~(glStateBits_t)0;
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = ~(GLuint)0;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);

    /* GLS_DEFAULT does not touch glDrawBuffers.  The mirror target always owns
     * three attachments, but the restored scene target does not: with
     * gl_bloom 0 its COLOR1 exists only while an AVFX bloom keepalive (for
     * example Stars) is active.  Reusing the mirror's three-MRT list after
     * Stars is disabled makes FBO_SCENE incomplete and native NVIDIA WGL can
     * fault on the next draw.  Every receiver writes only scene colour, so use
     * the shared COLOR0 authority for every restored texture-backed target. */
    if (saved_fbo != 0)
        R_AvfxBindSceneColorDrawBuffer_();
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDepthMask(GL_TRUE);
    qglDisable(GL_SCISSOR_TEST);
    /* Untracked states some alias paths (item glow / decals / additive) leak. */
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);

    glr.ent = saved_ent;
    for (int i = 0; i < 3; i++)
        VectorCopy(saved_entaxis[i], glr.entaxis[i]);
    glr.entrotated = saved_entrotated;
    glr.entscale = saved_entscale;
    glr.entcullscale = saved_entcullscale;
    memcpy(glr.entmatrix, saved_entmatrix, sizeof(saved_entmatrix));

    /* The reflected world always draws, so the capture is always usable for the
     * plane it was rendered about.  (It used to require a MODEL draw, which threw
     * the whole reflected room away whenever no model happened to be in it.) */
    ms_capture_valid = true;
    VectorCopy(plane->normal, ms_capture_normal);
    ms_capture_dist = plane->plane_dist;
    r_ms.active_planes_captured++;
    GL_ForceTexture(TMU_AVFX_MODEL_MIRROR, TEXNUM_PP_MODEL_MIRROR);
    GL_ForceTexture(TMU_AVFX_BH_CONSUMPTION, TEXNUM_PP_MIRROR_BLOOM);
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_MIRROR_MODEL);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_MIRROR_MODEL_BLOOM);
    R_AvfxLiquidPlanar_CostMark("restore");
}

/* --------------------------------------------------------------------- */
/* Receiver draw.
 *
 * Each capture is a full-screen reflection about ONE plane, so the receiver draw
 * is sliced by selection range: [first, first+count) shares one capture state.
 * Program switches stay per-range (not per-group) so face batching survives. */

/* Coplanar with the already-drawn world: depth-test LEQUAL, no depth write,
 * polygon offset toward the eye, alpha-blend the reflection over the surface,
 * back-face culling like the world.  Re-established before every draw range —
 * a capture in between restores GLS_DEFAULT and clobbers all of it. */
static void ms_begin_receiver_state_(void)
{
    /* A valid planar capture carries Sun plasma in its own COLOR1.  Route both
     * receiver outputs into the scene MRT; SSR-only/failed captures retain the
     * exact accepted COLOR0-only path. */
    const bool reflected_sun_bloom = ms_capture_valid
        && glr.avfx_bhc_sun_post_alive
        && R_AvfxBindSceneColorBloomDrawBuffers_();
    if (reflected_sun_bloom)
        R_AvfxBlackHoleConsumption_RecordMirrorBloom(1);
    else
        R_AvfxBindSceneColorDrawBuffer_();

    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_FALSE);
    qglEnable(GL_BLEND);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglEnable(GL_CULL_FACE);
    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-1.0f, -1.0f);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static void ms_draw_selection_(const avfx_mirror_effective_t *e, const bsp_t *bsp,
                               const avfx_mirror_candidate_t *cands,
                               bool tess_on, int first, int count)
{
    if (count <= 0)
        return;
    const int end = first + count;

    /* --- Pass A: tessellated (WGL patch) receiver faces --- */
    if (tess_on) {
        bool surfmat_receiver = ms_tess_surfmat_program != 0
            && R_AvfxSurfaceMaterials_BrickGeometryRequested()
            && (R_AvfxSurfaceMaterials_FilterDrawState(
                    GLS_AVFX_SURFACE_MATERIALS, true)
                & GLS_AVFX_SURFACE_MATERIALS) != 0;
        if (surfmat_receiver)
            surfmat_receiver =
                R_AvfxSurfaceMaterials_BindPatchMetadata(TMU_LIGHTMAP);
        const GLuint tess_program = surfmat_receiver
            ? ms_tess_surfmat_program : ms_tess_program;
        const ms_loc_t *tess_loc = surfmat_receiver
            ? &ms_tess_surfmat_loc : &ms_tess_loc;
        qglUseProgram(tess_program);
        ms_set_common_uniforms_(tess_loc, e);
        Q2PX_BspTess_BeginPatchDraw();
        for (int s = first; s < end; s++) {
            const avfx_mirror_candidate_t *c = &cands[ms_sel[s].cand];
            if (tess_loc->plane_normal >= 0)
                qglUniform3fv(tess_loc->plane_normal, 1, c->normal);
            ms_set_group_capture_uniform_(tess_loc, c, e);
            for (int fr = 0; fr < c->num_face_refs; fr++) {
                int fi = CL_AVFX_MirrorSurfaces_CandidateFace(c, fr);
                if (fi < 0 || fi >= bsp->numfaces)
                    continue;
                const mface_t *fc = &bsp->faces[fi];
                if (fc->drawframe != glr.drawframe)
                    continue;
                uint32_t pf = 0, pc = 0;
                if (!Q2PX_BspTess_GetFaceRange(fc, &pf, &pc))
                    continue;
                Q2PX_BspTess_DrawPatchRange(pf, pc);
                GL_GpuTimerMarkWork(1);
                r_ms.faces_patch++;
            }
        }
        Q2PX_BspTess_EndPatchDraw();
    }

    /* --- Pass B: flat receiver faces (world VBO) --- */
    qglUseProgram(ms_flat_program);
    ms_set_common_uniforms_(&ms_flat_loc, e);
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.world.buffer);
    qglEnableVertexAttribArray(0);
    qglDisableVertexAttribArray(1);
    qglDisableVertexAttribArray(2);
    qglDisableVertexAttribArray(3);
    qglVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
                           VERTEX_SIZE * sizeof(GLfloat), (void *)0);
    for (int s = first; s < end; s++) {
        const avfx_mirror_candidate_t *c = &cands[ms_sel[s].cand];
        if (ms_flat_loc.plane_normal >= 0)
            qglUniform3fv(ms_flat_loc.plane_normal, 1, c->normal);
        ms_set_group_capture_uniform_(&ms_flat_loc, c, e);
        for (int fr = 0; fr < c->num_face_refs; fr++) {
            int fi = CL_AVFX_MirrorSurfaces_CandidateFace(c, fr);
            if (fi < 0 || fi >= bsp->numfaces)
                continue;
            const mface_t *fc = &bsp->faces[fi];
            if (fc->drawframe != glr.drawframe)
                continue;
            uint32_t pf = 0, pc = 0;
            if (tess_on && Q2PX_BspTess_GetFaceRange(fc, &pf, &pc))
                continue;   /* already drawn as a patch in pass A */
            int nv = GL_FaceNumVerts(fc);
            if (nv < 3)
                continue;
            qglDrawArrays(fc->drawmode == 1 ? GL_TRIANGLES : GL_TRIANGLE_FAN,
                          fc->firstvert, nv);
            GL_GpuTimerMarkWork(1);
            r_ms.faces_flat++;
        }
    }
}

void R_AvfxMirrorSurfaces_Draw(void)
{
    R_AvfxDynamicReflectionFrameBegin();
    r_ms.candidates = 0;
    r_ms.visible_groups = 0;
    r_ms.faces_patch = 0;
    r_ms.faces_flat = 0;
    r_ms.capture_pixels = 0;
    r_ms.capture_full_pixels = 0;
    r_ms.world_raster_pixels = 0;
    r_ms.world_bounded_captures = 0;
    r_ms.world_frustum_captures = 0;
    r_ms.last_skip = NULL;
    r_ms.model_candidates = 0;
    r_ms.receiver_camera_error = 0.0f;

    if (!CL_AVFX_SurfaceMirrorActive())          { r_ms.last_skip = "inactive"; return; }
    if (glr.fd.rdflags & RDF_NOWORLDMODEL)        { r_ms.last_skip = "noworld";  return; }

    avfx_mirror_effective_t e;
    if (!CL_AVFX_MirrorSurfaces_GetEffective(&e)) { r_ms.last_skip = "no_effective"; return; }
    const bool scene_content = e.scene_reflection && e.scene_strength > 0.001f;
    const bool model_content = e.model_parent && e.model_strength > 0.001f
        && (e.cat_weapons || e.cat_armor || e.cat_items || e.cat_actors
            || e.cat_ships || e.cat_meteors || e.cat_comets || e.cat_planets
            || e.cat_projectiles || e.cat_surface_volumes);
    if (!scene_content && !model_content)          { r_ms.last_skip = "no_content"; return; }

    const int cand_count = CL_AVFX_MirrorSurfaces_GetCandidateCount();
    const avfx_mirror_candidate_t *cands = CL_AVFX_MirrorSurfaces_GetCandidates();
    r_ms.candidates = cand_count;
    if (cand_count <= 0 || !cands)                { r_ms.last_skip = "no_candidates"; return; }

    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || !gl_static.world.buffer) { r_ms.last_skip = "no_world"; return; }

    if (!ms_bind_if_needed_())                    { r_ms.last_skip = "no_program"; return; }

    /* Numeric diagnostic at the real world-space receiver boundary.  Checking
     * the configured quality alone cannot expose a stale brush model matrix. */
    mat4_t receiver_vp;
    GL_MultMatrix(receiver_vp, gls.proj_matrix, glr.viewmatrix);
    for (int k = 0; k < 16; k++)
        r_ms.receiver_camera_error = max(r_ms.receiver_camera_error,
            fabsf(receiver_vp[k] - gls.u_block.m_vp[k]));

    const unsigned t0 = Sys_Microseconds();
    const bool tess_on = Q2PX_BspTess_FrameEffective()
                      && Q2PX_BspTess_ArchitectureEnabled()
                      && ms_tess_program != 0;

    /* Benchmark mode override (Codex §4): A=disabled (no draw), B=receiver+const
     * (no SSR march), C=full SSR.  Normal play is C (fs_mode 0). */
    int fs_mode = 0;
    bool do_draw = true;
    if (ms_bench.active) {
        if (ms_bench.mode == 0)      do_draw = false;
        else if (ms_bench.mode == 1) fs_mode = 1;
    }
    ms_cur_fs_mode = fs_mode;

    /* Selection + plane budget (Codex §5.1): a stable, scored, front-facing,
     * projected-area-thresholded, budget-capped list; the draw and (P2) the
    * planar captures both consume it. */
    ms_select_groups_(&e, bsp, cand_count, cands);
    r_ms.visible_groups = ms_sel_count;
    r_ms.active_planes  = ms_sel_capture_n;
    if (ms_sel_count <= 0) {
        r_ms.last_skip = "no_selection";
        r_ms.draw_us = Sys_Microseconds() - t0;
        if (ms_bench.active) {   /* still advance the bench clock at an empty view */
            if (++ms_bench.frame >= MS_BENCH_WARMUP + MS_BENCH_FRAMES) {
                ms_bench.frame = 0;
                if (++ms_bench.mode >= MS_BENCH_MODES) { ms_bench_report_(); ms_bench.active = false; }
            }
        }
        return;
    }

    ms_capture_valid = false;
    ms_dynamic_capture_scissor_valid = false;
    memset(ms_dynamic_capture_scissor, 0,
           sizeof(ms_dynamic_capture_scissor));
    r_ms.active_planes_captured = 0;

    /* One capture per selected CANONICAL PLANE, followed immediately by every
     * visible exact receiver group on that plane.  q2dm1 splits one arena floor
     * into several disconnected BSP groups; they need distinct masks but the
     * reflected camera/FBO is identical and must be shared. */
    int first_uncaptured = 0;
    while (first_uncaptured < ms_sel_count
           && ms_sel[first_uncaptured].capture_slot >= 0)
        first_uncaptured++;

    if (do_draw) {
        GL_GpuTimerBegin(GPUT_MIRROR_PLANAR_CAPTURE);
        int first = 0;
        for (int slot = 0; slot < ms_sel_capture_n; slot++) {
            while (first < first_uncaptured
                   && ms_sel[first].capture_slot < slot)
                first++;
            int end = first;
            while (end < first_uncaptured
                   && ms_sel[end].capture_slot == slot)
                end++;
            if (end <= first)
                continue;

            const avfx_mirror_candidate_t *plane =
                &cands[ms_planes[slot].rep_cand];
            const int receiver_face_count =
                ms_build_plane_receiver_faces_(plane, cands, cand_count, bsp);
            float receiver_ndc[4] = { 1.0f, 1.0f, -1.0f, -1.0f };
            for (int s = first; s < end; s++) {
                receiver_ndc[0] = min(receiver_ndc[0], ms_sel[s].ndc_bounds[0]);
                receiver_ndc[1] = min(receiver_ndc[1], ms_sel[s].ndc_bounds[1]);
                receiver_ndc[2] = max(receiver_ndc[2], ms_sel[s].ndc_bounds[2]);
                receiver_ndc[3] = max(receiver_ndc[3], ms_sel[s].ndc_bounds[3]);
            }
            /* All attachments are still cleared at full resolution. Bound only
             * world raster work by actual displaced receiver sample support.
             * Reflected volume/Sun post passes can read neighbouring capture
             * pixels themselves, so retain full world coverage for those paths. */
            int world_sample_rect[4];
            const bool world_bounded = !e.cat_surface_volumes
                && !glr.avfx_bhc_sun_post_alive
                && ms_world_sample_rect_(bsp, cands, tess_on, first, end,
                                         world_sample_rect);
            const uint64_t full_pixels = (uint64_t)glr.scene_width
                                       * (uint64_t)glr.scene_height;
            r_ms.capture_full_pixels += full_pixels;
            r_ms.capture_pixels += full_pixels;
            ms_capture_mix = ms_capture_blend[slot];
            ms_capture_plane_(&e, plane, bsp,
                              ms_receiver_faces, receiver_face_count,
                              receiver_ndc, world_bounded ? world_sample_rect : NULL, NULL);
            if (!ms_capture_valid) {
                r_ms.capture_failures++;
                /* The exact receivers still draw through SSR/base this frame;
                 * never leave a hole merely because the FBO capture failed. */
                ms_begin_receiver_state_();
                ms_draw_selection_(&e, bsp, cands, tess_on, first, end - first);
                first = end;
                continue;
            }
            ms_begin_receiver_state_();
            ms_draw_selection_(&e, bsp, cands, tess_on, first, end - first);
            first = end;
        }
        GL_GpuTimerEnd();
    }

    /* --- Pass 2: planes over the capture budget — SSR + screen-space base. --- */
    ms_capture_valid = false;   /* no capture belongs to these groups */

    /* Selected planar groups temporarily reuse the SSR texture units for their
     * independent model pair.  Over-budget groups return to the immutable
     * forward scene snapshots and must never sample the last plane's models. */
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);

    ms_begin_receiver_state_();

    /* GPU timer wraps the over-budget receiver fragment work.  Selected planes
     * perform the same SSR-first hybrid inside the capture timer above because
     * their one reusable FBO must be consumed before the next plane overwrites it. */
    GL_GpuTimerBegin(GPUT_MIRROR_SSR);
    if (do_draw)
        ms_draw_selection_(&e, bsp, cands, tess_on, first_uncaptured,
                           ms_sel_count - first_uncaptured);
    GL_GpuTimerEnd();   /* end GPUT_MIRROR_SSR */

    /* --- Self-contained GL restore (snow-material pattern) --- */
    /* Receiver draws finish on a private mirror VAO.  The direct entity list is
     * next in GL_DrawSceneContent; physically restore the engine VAO before
     * declaring currentva=VA_NONE, otherwise native WGL can reuse the private
     * VAO for player UV/colour attributes and make the model sparkle. */
    GL_RestoreEngineVertexArrays();
    qglUseProgram(0);
    qglDepthFunc(GL_LESS);
    qglDepthMask(GL_TRUE);
    qglEnable(GL_DEPTH_TEST);
    qglDisable(GL_BLEND);
    qglEnable(GL_CULL_FACE);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglActiveTexture(GL_TEXTURE0);
    gls.server_tmu = TMU_TEXTURE;
    for (int tmu = 0; tmu < MAX_TMUS; tmu++)
        gls.texnums[tmu] = ~(GLuint)0;
    gls.currentva = VA_NONE;
    gls.array_bits = ~(glArrayBits_t)0;
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = ~(GLuint)0;
    gls.u_block_dirty = true;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
    R_AvfxBindSceneColorDrawBuffer_();

    r_ms.draw_us = Sys_Microseconds() - t0;

    /* Persist the ANGLE draw-time pixel variant once (Hard Rule #20, S-MAT-A). */
    if (!ms_flat_variant_saved && !ms_flat_from_binary && ms_flat_program
        && (r_ms.faces_flat + r_ms.faces_patch) > 0 && r_ms.draw_us > 120000) {
        ms_flat_variant_saved = true;
        GL_ShaderBinarySaveNamed("avfx_mirror_flat", ms_flat_program,
                                 mirror_flat_vs, mirror_fs_body);
    }

    /* Benchmark sample collection + mode advance (Codex §4). */
    if (ms_bench.active) {
        ms_bench.scene_w = glr.scene_width;
        ms_bench.scene_h = glr.scene_height;
        ms_bench.groups = r_ms.visible_groups;
        ms_bench.faces = r_ms.faces_patch + r_ms.faces_flat;
        if (ms_bench.frame >= MS_BENCH_WARMUP && ms_bench.mode < MS_BENCH_MODES
            && ms_bench.nsamp[ms_bench.mode] < MS_BENCH_FRAMES)
            ms_bench.samp[ms_bench.mode][ms_bench.nsamp[ms_bench.mode]++] =
                GL_GpuTimerLastNs(GPUT_MIRROR_SSR);
        if (++ms_bench.frame >= MS_BENCH_WARMUP + MS_BENCH_FRAMES) {
            ms_bench.frame = 0;
            if (++ms_bench.mode >= MS_BENCH_MODES) {
                ms_bench_report_();
                ms_bench.active = false;
            }
        }
    }
}

static void ms_bench_f(void)
{
    if (!CL_AVFX_SurfaceMirrorActive()) {
        Com_Printf("avfx mirror bench: mirror is not active (need cl_avfx + "
                   "cl_avfx_world + cl_avfx_surface_mirror in a running map).\n");
        return;
    }
    Cvar_Set("gl_gpu_timers", "1");   /* nonblocking GL_TIME_ELAPSED queries */
    memset(&ms_bench, 0, sizeof(ms_bench));
    ms_bench.active = true;
    Com_Printf("avfx mirror bench: %d modes x (%d warmup + %d frames) at the "
               "current view — hold the camera still...\n",
               MS_BENCH_MODES, MS_BENCH_WARMUP, MS_BENCH_FRAMES);
}

/* --------------------------------------------------------------------- */
/* Lifecycle */

void R_AvfxMirrorSurfaces_Init(void)
{
    /* Fresh GL context: drop handles WITHOUT GL-deleting (old names invalid). */
    ms_flat_program = 0;
    ms_tess_program = 0;
    ms_tess_surfmat_program = 0;
    ms_flat_failed = 0;
    ms_tess_failed = 0;
    ms_flat_from_binary = false;
    ms_flat_variant_saved = false;
    ms_capture_valid = false;
    ms_dynamic_capture_scissor_valid = false;
    memset(ms_dynamic_capture_scissor, 0,
           sizeof(ms_dynamic_capture_scissor));
    VectorClear(ms_capture_normal);
    ms_capture_dist = 0.0f;
    ms_capture_mix = 0.0f;
    ms_world_warm_active = false;
    ms_world_warm_saved_fbo = 0;
    ms_world_warm_saved_model_layer = false;
    memset(ms_capture_slots, 0, sizeof(ms_capture_slots));
    memset(ms_capture_blend, 0, sizeof(ms_capture_blend));
    ms_capture_generation = 0;
    memset(&r_ms, 0, sizeof(r_ms));
    memset(&ms_bench, 0, sizeof(ms_bench));
    q2px_reflection_alias_total = 0;
    q2px_reflection_particles_total = 0;
    q2px_reflection_particle_draws_total = 0;
    q2px_reflection_sprites_total = 0;
    q2px_reflection_beams_total = 0;
    q2px_reflection_captures_total = 0;

    /* Developer-only GPU benchmark command (not archived, not for the PO).
     * Registered once; Init also runs on vid_restart. */
    static bool cmd_registered;
    if (!cmd_registered) {
        Cmd_AddCommand("avfx_surface_mirror_bench", ms_bench_f);
        cmd_registered = true;
    }
}

void R_AvfxMirrorSurfaces_FreeMapResources(void)
{
    /* Ordinary map exit keeps the context alive, so delete the programs before
     * clearing their file-static names.  The old Shutdown-only path merely
     * zeroed those names and would leak one program set per map. */
    if (qglDeleteProgram) {
        if (ms_flat_program)
            qglDeleteProgram(ms_flat_program);
        if (ms_tess_program)
            qglDeleteProgram(ms_tess_program);
        if (ms_tess_surfmat_program)
            qglDeleteProgram(ms_tess_surfmat_program);
    }
    ms_flat_program = 0;
    ms_tess_program = 0;
    ms_tess_surfmat_program = 0;
    R_AvfxMirrorSurfaces_Shutdown();
}

void R_AvfxMirrorSurfaces_Shutdown(void)
{
    /* Called before QGL_Shutdown/context loss: reset latches; do NOT GL-delete
     * (the context may be gone).  vid_restart rebuilds via BindIfNeeded. */
    ms_flat_program = 0;
    ms_tess_program = 0;
    ms_tess_surfmat_program = 0;
    ms_flat_failed = 0;
    ms_tess_failed = 0;
    ms_flat_from_binary = false;
    ms_flat_variant_saved = false;
    ms_capture_valid = false;
    ms_dynamic_capture_scissor_valid = false;
    memset(ms_dynamic_capture_scissor, 0,
           sizeof(ms_dynamic_capture_scissor));
    ms_capture_mix = 0.0f;
    ms_world_warm_active = false;
    ms_world_warm_saved_fbo = 0;
    ms_world_warm_saved_model_layer = false;
    memset(ms_capture_slots, 0, sizeof(ms_capture_slots));
    memset(ms_capture_blend, 0, sizeof(ms_capture_blend));
    ms_capture_generation = 0;
    memset(&r_ms, 0, sizeof(r_ms));
}

bool R_AvfxMirrorSurfaces_Prewarm(void)
{
    if (!CL_AVFX_MirrorSurfaceWanted())
        return false;

    return ms_bind_if_needed_();
}

void R_AvfxMirrorSurfaces_PrintInfo(void)
{
    Com_Printf("  liquid capture: reject=%d camera_side=%.3f fbo=%u alive=%d\n",
               ms_liquid_reject,ms_liquid_camera_side,FBO_MODEL_MIRROR,
               glr.avfx_mirror_capture_alive);
    GL_PrintWorldLightReuse();
    Com_Printf("  mirror(gl): programs flat=%u tess=%u tess_surfmat=%u from_binary=%d candidates=%d "
               "visible=%d\n",
               ms_flat_program, ms_tess_program, ms_tess_surfmat_program,
               ms_flat_from_binary ? 1 : 0,
               r_ms.candidates, r_ms.visible_groups);
    Com_Printf("  mirror(gl): planes budget=%d captured=%d fail=%d "
               "capture_alive=%d\n",
               r_ms.active_planes, r_ms.active_planes_captured,
               r_ms.capture_failures,
               glr.avfx_mirror_capture_alive ? 1 : 0);
    Com_Printf("  mirror(gl): capture_pixels=%" PRIu64 "/%" PRIu64 " (%.1f%%)\n",
               r_ms.capture_pixels, r_ms.capture_full_pixels,
               r_ms.capture_full_pixels
                   ? 100.0 * (double)r_ms.capture_pixels
                     / (double)r_ms.capture_full_pixels : 0.0);
    Com_Printf("  mirror(gl): faces patch=%d flat=%d draw_us=%u last_skip=%s\n",
               r_ms.faces_patch, r_ms.faces_flat, r_ms.draw_us,
               r_ms.last_skip ? r_ms.last_skip : "-");
    Com_Printf("  mirror(gl): world_raster_pixels=%" PRIu64 "/%" PRIu64
               " bounded_captures=%u frustum_captures=%u (full clears unchanged)\n",
               r_ms.world_raster_pixels, r_ms.capture_full_pixels,
               r_ms.world_bounded_captures, r_ms.world_frustum_captures);
    Com_Printf("  mirror(gl): receiver_camera_error=%.9g model_candidates=%u (not pixel coverage)\n",
               r_ms.receiver_camera_error, r_ms.model_candidates);
    Com_Printf("  mirror(gl): dynamic captures=%u alias=%u sprites=%u "
               "particles=%u/%u draws beams=%u\n",
               q2px_reflection_captures,
               q2px_reflection_alias_submitted,
               q2px_reflection_sprites_submitted,
               q2px_reflection_particles_submitted,
               q2px_reflection_particle_draws,
               q2px_reflection_beams_submitted);
    Com_Printf("  mirror(gl): dynamic total captures=%" PRIu64
               " alias=%" PRIu64 " sprites=%" PRIu64
               " particles=%" PRIu64 "/%" PRIu64
               " draws beams=%" PRIu64 "\n",
               q2px_reflection_captures_total,
               q2px_reflection_alias_total,
               q2px_reflection_sprites_total,
               q2px_reflection_particles_total,
               q2px_reflection_particle_draws_total,
               q2px_reflection_beams_total);
}

/* --------------------------------------------------------------------- */
/* Shared LIQUID planar capture (Codex directive 2026-08-29, PCE-1 Bugs/5).
 *
 * Rain puddles and Contact blood reuse THIS module's reflected planar scene
 * capture (reflected camera, oblique clip plane, real reflected BSP world
 * colour + depth including off-screen geometry, full-target clear, one
 * reusable target, complete restoration) for a canonical liquid receiver
 * plane.  The liquid consumer draws its own receivers with its own material
 * composition and samples COLOR0 (TEXNUM_PP_MODEL_MIRROR) at its screen UV
 * before the next plane overwrites the target.  No model / celestial layers:
 * callers explicitly select Surface Objects; other consumers retain the
 * reflected static world only. The shared capture keeps its depth/AA/lighting. */
bool R_AvfxMirrorSurfaces_CaptureLiquidPlane(const vec3_t normal, float dist,
                                             const int *receiver_faces, int num_receiver_faces,
                                             bool surface_objects, const avfx_lp_sample_bounds_t *sample_bounds)
{
    ms_capture_valid = false;
    ms_liquid_camera_side=DotProduct(normal,glr.fd.vieworg)-dist;
    ms_liquid_reject=1;
    if (!glr.avfx_mirror_capture_alive || !FBO_MODEL_MIRROR || !glr.framebuffer_bound)
        return false;
    const bsp_t *bsp = gl_static.world.cache;
    ms_liquid_reject=2;
    if (!bsp || !bsp->faces || !gl_static.world.buffer)
        return false;
    ms_liquid_reject=3;
    if (glr.scene_width <= 0 || glr.scene_height <= 0)
        return false;
    ms_liquid_reject=4;
    if (!Q2PX_PuddleReflectionReceiverEligible(normal))
        return false;
    /* the camera must be on the reflective side of the plane */
    ms_liquid_reject=5;
    if (DotProduct(normal, glr.fd.vieworg) - dist <= 1.0f)
        return false;

    avfx_mirror_effective_t ef;
    memset(&ef, 0, sizeof(ef));
    ef.quality_eff = 4;
    ef.distance_eff = 1.0e9f;
    ef.model_strength = 0.0f;
    ef.surface_objects = surface_objects;
    ef.floors = 1;

    avfx_mirror_candidate_t plane;
    memset(&plane, 0, sizeof(plane));
    plane.surface_class = AVFX_MIRROR_CLASS_FLOOR_SLOPE;
    VectorCopy(normal, plane.normal);
    plane.plane_dist = dist;
    for (int k = 0; k < 3; k++) {
        plane.bounds[0][k] = -4096.0f;
        plane.bounds[1][k] =  4096.0f;
    }
    plane.first_face_ref = 0;
    plane.num_face_refs = 0;
    plane.cluster_hint = -1;

    static const float full_ndc[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
    ms_capture_plane_(&ef, &plane, bsp, receiver_faces, num_receiver_faces, full_ndc, sample_bounds ? sample_bounds->rect : NULL, sample_bounds);
    ms_liquid_reject=ms_capture_valid?0:6;
    return ms_capture_valid;
}
