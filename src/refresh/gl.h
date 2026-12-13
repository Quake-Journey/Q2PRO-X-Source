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

#pragma once

#include "shared/shared.h"
#include "gl_state_diff.h"
#include "avfx_stencil_owners.h"
#include "common/bsp.h"
#include "common/cmd.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/files.h"
#include "common/hash_map.h"
#include "common/intreadwrite.h"
#include "common/math.h"
#include "common/q2prox_surface_quality.h"
#include "client/video.h"
#include "client/esports.h"
#include "client/client.h"
#include "refresh/refresh.h"
#include "refresh/q2prox_perf_telemetry.h"
#include "system/hunk.h"
#include "images.h"
#include "qgl.h"

/*
 * gl_main.c
 *
 */

#define R_Malloc(size)  Z_TagMalloc(size, TAG_RENDERER)
#define R_Mallocz(size) Z_TagMallocz(size, TAG_RENDERER)

#if USE_GLES
#define QGL_INDEX_TYPE  GL_UNSIGNED_SHORT
typedef GLushort glIndex_t;
#else
#define QGL_INDEX_TYPE  GL_UNSIGNED_INT
typedef GLuint glIndex_t;
#endif

typedef uint64_t glStateBits_t;

#define TAB_SIN(x)  gl_static.sintab[(x) & 255]
#define TAB_COS(x)  gl_static.sintab[((x) + 64) & 255]

// auto textures
#include "refresh/crosshair.h"
typedef struct crosshair_image_s {
    GLuint inverse;
    byte weights[CH_WEIGHT_GRID * CH_WEIGHT_GRID];
} crosshair_image_t;
#define CROSSHAIR_TEXTURES      3   // normal, zoom and frozen menu comparison
#define TEXNUM_CROSSHAIR(i)     AUTO_TEX(25 + (i))
#define TEXNUM_CROSSHAIR_INVERT(i) AUTO_TEX(25 + CROSSHAIR_TEXTURES + (i))
#define TEXNUM_ZOOM_BLUR        AUTO_TEX(25 + 2 * CROSSHAIR_TEXTURES)
#define TEXNUM_TRAIL            AUTO_TEX(26 + 2 * CROSSHAIR_TEXTURES)
#define NUM_AUTO_TEXTURES       (27 + 2 * CROSSHAIR_TEXTURES)
#define AUTO_TEX(n)             gl_static.texnums[n]

#define TEXNUM_DEFAULT          AUTO_TEX(0)
#define TEXNUM_SCRAP            AUTO_TEX(1)
#define TEXNUM_PARTICLE         AUTO_TEX(2)
#define TEXNUM_BEAM             AUTO_TEX(3)
#define TEXNUM_WHITE            AUTO_TEX(4)
#define TEXNUM_BLACK            AUTO_TEX(5)
#define TEXNUM_RAW              AUTO_TEX(6)
#define TEXNUM_CUBEMAP_DEFAULT  AUTO_TEX(7)
#define TEXNUM_CUBEMAP_BLACK    AUTO_TEX(8)
#define TEXNUM_PP_SCENE         AUTO_TEX(9)
#define TEXNUM_PP_BLOOM         AUTO_TEX(10)
#define TEXNUM_PP_BLUR_0        AUTO_TEX(11)
#define TEXNUM_PP_BLUR_1        AUTO_TEX(12)
/* P1j-D1 2026-05-25 hotfix #2 — packed-RGBA8 scene-depth color
 * texture for AVFX volumetric fog raymarch.  Originally a depth
 * texture; ANGLE GL ES 3.0 does not return correct values when
 * sampling depth textures via `sampler2D` (see the comment on
 * `avfx_exposure_depth_rb` below for the established workaround).
 * Codex Q-A2 fallback path: every scene fragment shader writes
 * `gl_FragCoord.z` into this RGBA8 texture's RGBA channels via the
 * standard 32-bit pack (`fract(d * vec4(1, 255, 65025, 16581375))`)
 * through an MRT output at `GL_COLOR_ATTACHMENT2` of FBO_SCENE; the
 * volfog raymarch in `GLS_BLOOM_OUTPUT` unpacks it with the same
 * `(1, 1/255, 1/65025, 1/16581375)` dot product as the flashlight
 * shadow path — full float precision recovered.  Bound on
 * TMU_AVFX_VOLFOG_DEPTH only when volfog is active; texture object
 * stays allocated either way (cheap). */
#define TEXNUM_PP_DEPTH         AUTO_TEX(13)

/* P1j-D2 F3 2026-05-26 — half-res color attachment that captures the
 * volumetric-clouds raymarch result.  Allocated at
 * `scene_w/h × render_scale` when `PP_VOLCLOUDS` is active, then
 * bilinear-sampled inside the GLS_AVFX_SKY composite to compose over
 * base sky.  Off-state (master off OR render_scale == 1.0) skips both
 * the texture allocation and the FBO bind, falling back to the inline
 * accepted-baseline raymarch in GLS_AVFX_SKY. */
#define TEXNUM_PP_VOLCLOUDS     AUTO_TEX(14)

/* TZ 2026-06-19 P1b — pre-water OPAQUE packed-depth snapshot.  Codex direction:
 * the realistic-water depth features (depth coloration / shore foam) must read
 * the floor depth BEHIND the water, but the live packed-depth attachment
 * (TEXNUM_PP_DEPTH at COLOR_ATTACHMENT2) is the active scene target during the
 * water draw (feedback loop).  So before water/alpha BSP faces draw, the opaque
 * packed depth is copied once into this immutable snapshot; the realistic water
 * shader samples THIS, never the active TEXNUM_PP_DEPTH. */
#define TEXNUM_PP_WATER_DEPTH   AUTO_TEX(15)
/* TZ 2026-06-20 — star-free God Rays source: stars excluded from god-ray
 * streaks are rendered into this overlay texture and composited after the
 * radial blur has sampled TEXNUM_PP_SCENE. */
#define TEXNUM_PP_STARS         AUTO_TEX(16)
#define TEXNUM_PP_STAR_RAYS     AUTO_TEX(17)
/* TZ 2026-06-20 — SnowGlobe-style fractal 3D snowflake atlas.  A runtime-
 * generated RGBA8 tile grid of 6-fold-symmetric snowflake alpha masks; the
 * GLS_AVFX_SNOW_INSTANCED fragment samples one tile per flake (chosen by the
 * per-instance variant) instead of the round TEXNUM_PARTICLE when the optional
 * fractal mode is on.  Generated once at init / cvar-change, never per-frame. */
#define TEXNUM_AVFX_SNOWFLAKE_ATLAS  AUTO_TEX(18)
/* TZ 2026-06-24 — scene-color snapshot for AVFX water/puddle screen-space
 * reflections.  Before water/puddle draw, the live scene color (TEXNUM_PP_SCENE)
 * is copied here via glCopyTexSubImage2D so the SSR pass samples a snapshot, not
 * the active render target (no FBO feedback).  Allocated only when a scene
 * reflection cvar is on; the packed-depth snapshot reuses TEXNUM_PP_WATER_DEPTH. */
#define TEXNUM_PP_REFLECT_COLOR  AUTO_TEX(19)
/* TZ 2026-06-24 (Codex architecture) — DEDICATED reflection packed-depth snapshot,
 * captured at the world/BSP boundary BEFORE opaque alias entities so dynamic
 * models (pickups/players/monsters) are NOT in the SSR depth source.  Separate
 * from TEXNUM_PP_WATER_DEPTH (which keeps its post-opaque-entity timing for the
 * accepted realistic-water depth features) — no regression, matched colour+depth. */
#define TEXNUM_PP_REFLECT_DEPTH  AUTO_TEX(20)
/* TZ 2026-06-24 (Codex phase 2) — planar MODEL reflection target.  Dynamic alias
 * entities (weapons/armor/items/players/monsters) are re-rendered MIRRORED about
 * the puddle plane into this RGBA texture (alpha=1 where a model drew); the puddle
 * shader samples it at screen UV for a true colour model reflection (no SSR clone).
 * Allocated only when cl_avfx_rain_puddle_model_reflection is on. */
#define TEXNUM_PP_MODEL_MIRROR   AUTO_TEX(21)
/* TZ 2026-06-24 (Codex phase 2) — MRT attachments for FBO_MODEL_MIRROR
 * so it mirrors the scene FBO's layout (att0 colour, att1 bloom, att2 packed
 * depth).  This lets the model-reflection pass re-render the opaque entities
 * through their NORMAL path (framebuffer_bound stays true) — no special-casing,
 * which is what crashed native WGL / ghosted ANGLE.  The mirror capture keeps
 * static scene and dynamic/model colour in independent attachment pairs so the
 * two user strengths have real, non-overlapping ownership. */
#define TEXNUM_PP_MIRROR_BLOOM       AUTO_TEX(22) /* reflected scene bloom */
#define TEXNUM_PP_MIRROR_MODEL       AUTO_TEX(23) /* independent dynamic/model colour */
#define TEXNUM_PP_MIRROR_MODEL_BLOOM AUTO_TEX(24) /* independent dynamic/model bloom */
// framebuffers
#define FBO_COUNT   15
#define FBO_ZOOM_BLUR gl_static.framebuffers[14]
#define FBO_SCENE     gl_static.framebuffers[0]
#define FBO_BLUR_0    gl_static.framebuffers[1]
#define FBO_BLUR_1    gl_static.framebuffers[2]
/* P1j-D2 F3 2026-05-26 — dedicated half-res framebuffer that captures
 * the volcloud raymarch via the GLS_AVFX_VOLCLOUDS_PASS shader bit.
 * Color attachment 0 = TEXNUM_PP_VOLCLOUDS.  Allocated and rebuilt
 * alongside FBO_SCENE whenever `PP_VOLCLOUDS` is set; left at GL_NONE
 * otherwise (the texture object stays allocated cheaply so the
 * pointer is always valid). */
#define FBO_VOLCLOUDS gl_static.framebuffers[3]
/* TZ 2026-06-19 P1b — copy framebuffer for the pre-water opaque depth snapshot.
 * Color attachment 0 = TEXNUM_PP_WATER_DEPTH.  A tiny fullscreen-shader copy
 * pass writes the opaque packed depth into it at the opaque->water boundary. */
#define FBO_WATER_DEPTH_COPY gl_static.framebuffers[4]
#define FBO_STARS gl_static.framebuffers[5]
#define FBO_STAR_RAYS gl_static.framebuffers[6]
/* TZ 2026-06-24 — scene-color reflection snapshot blit target.  Color
 * attachment 0 = TEXNUM_PP_REFLECT_COLOR.  FBO_SCENE colour is blitted here
 * before the water/puddle draw so the SSR pass samples a snapshot. */
#define FBO_REFLECT_COLOR gl_static.framebuffers[7]
/* TZ 2026-06-24 — copy target for the dedicated reflection packed-depth snapshot
 * (TEXNUM_PP_REFLECT_DEPTH).  The water depth-copy shader writes the world/BSP
 * packed depth here at the pre-alias-entity boundary. */
#define FBO_REFLECT_DEPTH gl_static.framebuffers[8]
/* TZ 2026-06-24 — read-only view of the LIVE packed depth (TEXNUM_PP_DEPTH) with
 * that texture attached at COLOR_ATTACHMENT0, so the reflection depth snapshot can
 * be taken with a plain glBlitFramebuffer (default read buffer = attachment0; no
 * glReadBuffer needed).  A blit needs no program/VAO/drawbuffers switch, so unlike
 * a fullscreen-shader depth copy it does NOT disturb the opaque model draw that
 * follows it at the pre-alias capture point. */
#define FBO_DEPTH_READ gl_static.framebuffers[9]
/* TZ 2026-06-24 (Codex phase 2) — render target for the planar MODEL reflection
 * pass.  Colour attachment 0 = TEXNUM_PP_MODEL_MIRROR; depth via
 * gl_static.mirror_renderbuffer (its own depth, so the puddle overlay still
 * depth-tests against the real scene depth). */
#define FBO_MODEL_MIRROR gl_static.framebuffers[10]
/* OpenGL ES draw-buffer routing is positional: fragment output 0 cannot be
 * redirected to COLOR_ATTACHMENT2.  This view binds the same model textures
 * at attachments 0/1 while sharing the scene capture's depth/stencil buffer. */
#define FBO_MODEL_MIRROR_MODELS gl_static.framebuffers[11]
/* GLES cannot route fragment output location 0 to attachment 1. These two
 * attachment-0 views preserve the existing single-output AVFX bloom passes
 * without changing the desktop MRT layout or duplicating bloom textures. */
#define FBO_SCENE_BLOOM_VIEW gl_static.framebuffers[12]
#define FBO_MODEL_MIRROR_MODELS_BLOOM gl_static.framebuffers[13]

typedef struct {
    GLuint query;
    float frac;
    unsigned timestamp;
    bool pending;
    bool visible;
} glquery_t;

typedef struct {
    bool            registering;
    bool            use_shaders;
    bool            use_cubemaps;
    bool            use_bmodel_skies;
    bool            use_gpu_lerp;
    /* Q2PRO-X 1.4 HDR-6B — the ACTIVE window surface is FP16 (true-HDR scRGB
     * output).  Lives in gl_static, NOT glr: R_BeginRegistration memsets glr
     * on EVERY map load, which wiped the flag set at R_Init → the scRGB
     * encode silently stopped in-game while the surface stayed FP16 → raw
     * sRGB-encoded values composed as linear scRGB → washed-out "night looks
     * like day" (PO condumps 1/2.txt 2026-06-10, with the give-away ladder
     * contradiction reason=backend_no_fp16_surface vs surface-config FLOAT).
     * gl_static is memset only at R_Shutdown(total) — exactly the surface
     * lifetime.  Latched once per R_Init from the vid backend confirmation. */
    bool            true_hdr_surface;
    /* Q2PRO-X 1.4 HDR WGL presentation parity (2026-06-14):
     * ANGLE/EGL FP16 live output has been observed to receive the Windows
     * SDR-white presentation scale outside the app, while native WGL FP16
     * readback is correct but live presentation is not boosted.  Keep the
     * scale split explicit:
     *   true_hdr_app_present_scale  — applied by our terminal scRGB shader.
     *   true_hdr_jxr_present_scale  — extra scale screenshotjxr applies to
     *                                match live presentation.
     * Mode: 0 none/fixed, 1 external compositor scale, 2 app-applied scale. */
    float           true_hdr_app_present_scale;
    float           true_hdr_jxr_present_scale;
    int             true_hdr_present_scale_mode;
    struct {
        bsp_t       *cache;
        vec_t       *vertices;
        GLuint      buffer;
        size_t      buffer_size;
        int         numverts;
        vec_t       size;
    } world;
    GLuint          renderbuffer;
    GLuint          mirror_renderbuffer;   /* TZ 2026-06-24: depth for FBO_MODEL_MIRROR */
    GLuint          framebuffers[FBO_COUNT];
    int             zoom_blur_width, zoom_blur_height;
    GLuint          uniform_buffer;
#if USE_MD5
    GLuint          skeleton_buffer;
    GLuint          skeleton_tex[2];
#endif
    /* P1j-B4.1 Stage 2 2026-05-30 — real catalog point-star SSBO.
     * Allocated lazily on first AVFX-stars-with-real-catalog frame;
     * contents populated once from
     * `q2prox_star_catalog_real.h` (CPU computes unit vectors from
     * RA/Dec at upload time).  Size = `Q2PROX_REAL_STARS_MAX *
     * 32 bytes` (vec4 dir_mag + vec4 color).  `real_stars_count`
     * tracks how many records are populated. */
    GLuint          avfx_real_stars_buffer;
    int             avfx_real_stars_count;
    /* P1j-B4.1 Stage 3 2026-05-30 — real constellation lines SSBO.
     * Same lifecycle pattern as the real-stars SSBO above.  Size =
     * `Q2PROX_REAL_LINES_MAX * 32 bytes` (vec4 a_dir + vec4 b_dir). */
    GLuint          avfx_real_lines_buffer;
    int             avfx_real_lines_total_count;   /* all 674 segments */
    int             avfx_real_lines_major_count;   /* leading [0, X) span */
    GLuint          array_object;
    GLuint          index_buffer;
    GLuint          vertex_buffer;
    GLuint          warp_program;
    GLuint          texnums[NUM_AUTO_TEXTURES];
    GLenum          samples_passed;
    GLbitfield      stencil_buffer_bit;
    /* HF31 (Codex round-7 binding) — AVFX dedicated stars pass on
     * instanced billboard quads.  `R_AvfxStarsPass_BindIfNeeded` lazily
     * creates the scene + bloom programs, the static unit-quad VBO,
     * the per-instance star VBO, and a dedicated VAO; the prewarm
     * runner calls this at map-load.  `R_AvfxStarsPass_DropCache`
     * releases on shutdown.  Sky draws mark stencil with
     * AVFX_STENCIL_BIT_SKY when the pass is active; the stars draw
     * tests against that mask.
     *
     * HF28 attempted GL_POINTS + gl_PointSize per Codex round-6 binding
     * but ANGLE D3D11's geometry-shader-based point sprite path
     * collapses to 30 FPS on 13 625 stars; HF31 is back on explicit
     * instanced quads with the HF28 no-discard fragment kernel. */
    GLuint          avfx_stars_pass_program;        /* scene-color pass */
    GLuint          avfx_stars_pass_program_bloom;  /* bloom-source pass (Codex round-2) */
    GLuint          avfx_stars_pass_quad_vbo;       /* HF31: 4 corners */
    GLuint          avfx_stars_pass_quad_ebo;       /* HF31: 6 indices (two triangles) */
    GLuint          avfx_stars_pass_inst_vbo;       /* per-instance star data */
    GLuint          avfx_stars_pass_vao;
    int             avfx_stars_pass_inst_capacity;
    int             avfx_stars_pass_scene_draws_last_frame;
    int             avfx_stars_pass_bloom_draws_last_frame;
    /* HF31 (Codex round-7) per-frame CPU timing.  Sampled by
     * R_DrawAvfxStarsPass using Sys_Microseconds; reported in
     * cl_avfx_info renderer line. */
    unsigned        avfx_stars_pass_us_last_frame;
    unsigned        avfx_stars_pass_upload_us_last_frame;
    /* Codex round-4 Fix B: upload-only-on-change.  Renderer uploads
     * the instance VBO only when generation/count/pointer changes,
     * not every frame.  At HF23 baseline this was 436 KB orphan +
     * respec per frame at 60 fps = 26 MB/s churn — visible on
     * ANGLE D3D11 translation. */
    int             avfx_stars_pass_uploaded_generation;
    int             avfx_stars_pass_uploaded_count;
    int             avfx_stars_pass_upload_bytes_this_frame;
    /* Uniform locations cached at link time. */
    int             avfx_stars_pass_loc_u_orientation;
    int             avfx_stars_pass_loc_u_view_rot;
    int             avfx_stars_pass_loc_u_proj;
    int             avfx_stars_pass_loc_u_viewport_size;
    int             avfx_stars_pass_loc_u_size_mul;
    int             avfx_stars_pass_loc_u_real_size_mul;
    int             avfx_stars_pass_loc_u_real_bright_size;
    int             avfx_stars_pass_loc_u_brightness;
    int             avfx_stars_pass_loc_u_real_brightness;
    int             avfx_stars_pass_loc_u_real_color;
    int             avfx_stars_pass_loc_u_fade;
    int             avfx_stars_pass_loc_u_horizon_clip;   /* PO 2026-06-06 — cull stars below horizon when >0.5 */
    int             avfx_stars_pass_loc_u_moon_dir;       /* Q2PRO-X 2026-06-16 — full moon disk occlusion */
    int             avfx_stars_pass_loc_u_moon_phase;
    int             avfx_stars_pass_loc_u_earth_dir;      /* TZ 2026-07-06 — Earth disk star occlusion */
    int             avfx_stars_pass_loc_u_earth_phase;
    int             avfx_stars_pass_loc_u_volclouds_tex;      /* PO 2026-06-06 — per-pixel cloud occlusion */
    int             avfx_stars_pass_loc_u_celestial_viewport; /* PO 2026-06-06 */
    int             avfx_stars_pass_loc_u_celestial_screen;   /* PO 2026-07-01 — per-pixel giant moon occlusion */
    int             avfx_stars_pass_loc_u_celestial_forward;
    /* TZ 2026-07-15 (AVFX Black Hole) — the field patch frame, so the stars pass
     * can stand down where the resolved patch already shows these stars lensed. */
    int             avfx_stars_pass_loc_u_bh_dir;
    int             avfx_stars_pass_loc_u_bh_bu;
    int             avfx_stars_pass_loc_u_bh_bv;
    int             avfx_stars_pass_loc_u_bh_resolved;
    int             avfx_stars_pass_loc_u_celestial_left;
    int             avfx_stars_pass_loc_u_celestial_up;
    int             avfx_stars_pass_loc_u_cloud_occ;          /* PO 2026-06-06 */
    int             avfx_stars_pass_loc_u_godray_emit_real;   /* TZ 2026-06-20 — real-catalog star god-ray streak toggle */
    int             avfx_stars_pass_loc_u_godray_emit_bg;     /* TZ 2026-06-20 — procedural background star god-ray streak toggle */
    int             avfx_stars_pass_loc_u_star_route;          /* 0=godray-source scene, 1=post-godray overlay, 2=all scene */
    int             avfx_stars_pass_loc_u_time;
    int             avfx_stars_pass_loc_u_size_var_cap;
    int             avfx_stars_pass_loc_u_real_min_diameter_px;   /* HF28 */
    int             avfx_stars_pass_loc_u_kernel_sharpness;       /* HF28 */
    int             avfx_stars_pass_loc_u_twinkle_strength;
    int             avfx_stars_pass_loc_u_colorful;                /* TZ 2026-06-14 colourful stars */
    int             avfx_stars_pass_loc_u_colorful_fraction;
    int             avfx_stars_pass_loc_u_colorful_intensity;
    int             avfx_stars_pass_loc_u_colorful_twinkle;
    int             avfx_stars_pass_loc_u_twinkle_period;
    int             avfx_stars_pass_loc_u_twinkle_floor;
    int             avfx_stars_pass_loc_u_white_twinkle_fraction;
    int             avfx_stars_pass_loc_u_bloom_intensity;        /* unused in scene FS; kept for symmetry */
    int             avfx_stars_pass_loc_u_bloom_threshold;        /* unused in scene FS; kept for symmetry */
    /* Bloom-source program owns the same vertex stage uniforms.  All
     * cached here for fast per-frame uniform updates. */
    int             avfx_stars_pass_bloom_loc_u_orientation;
    int             avfx_stars_pass_bloom_loc_u_view_rot;
    int             avfx_stars_pass_bloom_loc_u_proj;
    int             avfx_stars_pass_bloom_loc_u_viewport_size;
    int             avfx_stars_pass_bloom_loc_u_size_mul;
    int             avfx_stars_pass_bloom_loc_u_real_size_mul;
    int             avfx_stars_pass_bloom_loc_u_real_bright_size;
    int             avfx_stars_pass_bloom_loc_u_brightness;
    int             avfx_stars_pass_bloom_loc_u_real_brightness;
    int             avfx_stars_pass_bloom_loc_u_real_color;
    int             avfx_stars_pass_bloom_loc_u_fade;
    int             avfx_stars_pass_bloom_loc_u_horizon_clip;   /* PO 2026-06-06 */
    int             avfx_stars_pass_bloom_loc_u_moon_dir;       /* Q2PRO-X 2026-06-16 */
    int             avfx_stars_pass_bloom_loc_u_moon_phase;
    int             avfx_stars_pass_bloom_loc_u_earth_dir;      /* TZ 2026-07-06 — Earth disk star occlusion */
    int             avfx_stars_pass_bloom_loc_u_earth_phase;
    int             avfx_stars_pass_bloom_loc_u_volclouds_tex;      /* PO 2026-06-06 */
    int             avfx_stars_pass_bloom_loc_u_celestial_viewport; /* PO 2026-06-06 */
    int             avfx_stars_pass_bloom_loc_u_celestial_screen;   /* PO 2026-07-01 — per-pixel giant moon occlusion */
    int             avfx_stars_pass_bloom_loc_u_celestial_forward;
    int             avfx_stars_pass_bloom_loc_u_bh_dir;
    int             avfx_stars_pass_bloom_loc_u_bh_bu;
    int             avfx_stars_pass_bloom_loc_u_bh_bv;
    int             avfx_stars_pass_bloom_loc_u_bh_resolved;
    int             avfx_stars_pass_bloom_loc_u_celestial_left;
    int             avfx_stars_pass_bloom_loc_u_celestial_up;
    int             avfx_stars_pass_bloom_loc_u_cloud_occ;          /* PO 2026-06-06 */
    int             avfx_stars_pass_bloom_loc_u_time;
    int             avfx_stars_pass_bloom_loc_u_size_var_cap;
    int             avfx_stars_pass_bloom_loc_u_real_min_diameter_px;   /* HF28 */
    int             avfx_stars_pass_bloom_loc_u_point_size_max;         /* HF28 */
    int             avfx_stars_pass_bloom_loc_u_kernel_sharpness;       /* HF28 */
    int             avfx_stars_pass_bloom_loc_u_twinkle_strength;
    int             avfx_stars_pass_bloom_loc_u_colorful;                /* TZ 2026-06-14 colourful stars */
    int             avfx_stars_pass_bloom_loc_u_colorful_fraction;
    int             avfx_stars_pass_bloom_loc_u_colorful_intensity;
    int             avfx_stars_pass_bloom_loc_u_colorful_twinkle;
    int             avfx_stars_pass_bloom_loc_u_twinkle_period;
    int             avfx_stars_pass_bloom_loc_u_twinkle_floor;
    int             avfx_stars_pass_bloom_loc_u_white_twinkle_fraction;
    int             avfx_stars_pass_bloom_loc_u_bloom_intensity;
    int             avfx_stars_pass_bloom_loc_u_bloom_threshold;
    int             avfx_stars_pass_failed;        /* set if program create / link failed; suppresses retries */

    /* Q2PRO-X 1.5 Surface Objects / GRASS 2026-07-11 — instanced blade-cluster
     * renderer (src/refresh/avfx_grass.c).  Raw named program + dedicated VAO,
     * peer of the stars pass.  R_AvfxGrass_BindIfNeeded lazily builds the
     * program (Family-B binary cache id "avfx_grass_pass"), the static 4-tier
     * blade mesh VBO + EBO, the dynamic per-instance VBO, and the VAO;
     * R_AvfxGrass_Shutdown releases them and clears the latches. */
    GLuint          avfx_grass_pass_program;
    GLuint          avfx_grass_pass_mesh_vbo;       /* static blade-cluster verts (4 tiers) */
    GLuint          avfx_grass_pass_ebo;            /* static indices (4 tiers) */
    GLuint          avfx_grass_pass_inst_vbo;       /* dynamic per-frame instance VBO */
    GLuint          avfx_grass_pass_vao;
    int             avfx_grass_pass_inst_capacity;  /* instance VBO capacity in records */
    int             avfx_grass_pass_failed;         /* sticky compile/link fail latch */
    int             avfx_grass_pass_from_binary;    /* 1 = program came from the warm binary cache */
    int             avfx_grass_pass_supported;      /* caps gate resolved at init */
    int             avfx_grass_pass_loc_u_proj;
    int             avfx_grass_pass_loc_u_view;
    int             avfx_grass_pass_loc_u_time;
    int             avfx_grass_pass_loc_u_wind;
    int             avfx_grass_pass_loc_u_lift;
    int             avfx_grass_pass_loc_u_bend;
    int             avfx_grass_pass_loc_u_viewport;
    int             avfx_grass_pass_loc_u_jitter_px;
    int             avfx_grass_pass_loc_u_width_floor;
    int             avfx_grass_pass_loc_u_cam_pos;
    int             avfx_grass_pass_loc_u_cover_range;
    int             avfx_grass_pass_loc_u_color_var;
    int             avfx_grass_pass_loc_u_base_color;
    int             avfx_grass_pass_loc_u_fog_color;
    int             avfx_grass_pass_loc_u_fog_on;
    int             avfx_grass_pass_loc_u_pass_mode;
    int             avfx_grass_pass_loc_u_aa_level;

    /* P1k-M1 2026-06-02 — AVFX meteors pass GL state.  M1 lands the
     * field declarations + DropCache + BindIfNeeded skeleton; actual
     * program compile/link/uniform-cache + VBO/EBO/VAO geometry
     * uploads land in M1-leaf.  Field layout mirrors the stars-pass
     * fields directly above so the two passes share book-keeping
     * shape (Codex Q-F2 binding: mirror stars-pass shader prewarm
     * pattern). */
    GLuint          avfx_meteors_pass_program;        /* scene-color pass (live meteors) */
    GLuint          avfx_meteors_pass_program_bloom;  /* bloom-MRT variant when meteor_force_bloom on */
    GLuint          avfx_meteors_pass_program_trains; /* M1-leaf: separate FS for after-image trains */
    GLuint          avfx_meteors_pass_inst_vbo;       /* per-instance meteor head VBO  (16 records, ~44 bytes each) */
    GLuint          avfx_meteors_pass_train_vbo;      /* per-instance meteor train VBO (16 records) */
    GLuint          avfx_meteors_pass_quad_vbo;       /* 4-vertex unit billboard quad (a_quad_offset, {-1,+1}^2) */
    GLuint          avfx_meteors_pass_quad_ebo;       /* 6 uint16 indices (two triangles) */
    GLuint          avfx_meteors_pass_vao;            /* head program VAO   (quad VBO + head VBO + EBO) */
    GLuint          avfx_meteors_pass_train_vao;      /* trains program VAO (quad VBO + train VBO + EBO) */
    int             avfx_meteors_pass_failed;         /* set if program create / link failed; suppresses retries */
    int             avfx_meteors_pass_uploaded_generation;
    int             avfx_meteors_pass_uploaded_count;
    int             avfx_meteors_pass_upload_bytes_this_frame;
    int             avfx_meteors_pass_scene_draws_last_frame;
    int             avfx_meteors_pass_bloom_draws_last_frame;
    unsigned        avfx_meteors_pass_us_last_frame;
    unsigned        avfx_meteors_pass_upload_us_last_frame;
    /* P1k-M1-leaf — cached uniform locations for the three meteor programs.
     * Same naming scheme as the stars-pass uniform cache directly above. */
    int             avfx_meteors_pass_loc_u_orientation;
    int             avfx_meteors_pass_loc_u_view_rot;
    int             avfx_meteors_pass_loc_u_proj;
    int             avfx_meteors_pass_loc_u_viewport_size;
    int             avfx_meteors_pass_loc_u_size_mul;
    int             avfx_meteors_pass_loc_u_brightness;
    int             avfx_meteors_pass_loc_u_fade;
    int             avfx_meteors_pass_loc_u_time;
    int             avfx_meteors_pass_loc_u_trail_length;
    int             avfx_meteors_pass_loc_u_streak_width_frac;
    int             avfx_meteors_pass_loc_u_cloud_atten;
    int             avfx_meteors_pass_loc_u_softness;
    /* Trains FS owns u_cloud_atten / u_time only; the VS shares the cache
     * shape above so we only need to cache the FS uniforms here. */
    int             avfx_meteors_pass_trains_loc_u_orientation;
    int             avfx_meteors_pass_trains_loc_u_view_rot;
    int             avfx_meteors_pass_trains_loc_u_proj;
    int             avfx_meteors_pass_trains_loc_u_viewport_size;
    int             avfx_meteors_pass_trains_loc_u_size_mul;
    int             avfx_meteors_pass_trains_loc_u_brightness;
    int             avfx_meteors_pass_trains_loc_u_fade;
    int             avfx_meteors_pass_trains_loc_u_time;
    int             avfx_meteors_pass_trains_loc_u_trail_length;
    int             avfx_meteors_pass_trains_loc_u_streak_width_frac;
    int             avfx_meteors_pass_trains_loc_u_cloud_atten;
    int             avfx_meteors_pass_trains_loc_u_distort_amt;
    int             avfx_meteors_pass_trains_loc_u_distort_speed;
    /* Bloom-MRT variant uniforms. */
    int             avfx_meteors_pass_bloom_loc_u_orientation;
    int             avfx_meteors_pass_bloom_loc_u_view_rot;
    int             avfx_meteors_pass_bloom_loc_u_proj;
    int             avfx_meteors_pass_bloom_loc_u_viewport_size;
    int             avfx_meteors_pass_bloom_loc_u_size_mul;
    int             avfx_meteors_pass_bloom_loc_u_brightness;
    int             avfx_meteors_pass_bloom_loc_u_fade;
    int             avfx_meteors_pass_bloom_loc_u_time;
    int             avfx_meteors_pass_bloom_loc_u_trail_length;
    int             avfx_meteors_pass_bloom_loc_u_streak_width_frac;
    int             avfx_meteors_pass_bloom_loc_u_cloud_atten;
    int             avfx_meteors_pass_bloom_loc_u_softness;
    int             avfx_meteors_pass_bloom_loc_u_bloom_intensity;
    int             avfx_meteors_pass_bloom_loc_u_bloom_threshold;
    /* Visual redesign 2026-06-02 — meteor PARTICLE (ember) pass.
     * Separate program (own VS, own FS), separate per-instance VBO
     * (up to 256 records), separate VAO.  Sky-stencil + additive same
     * as the head pass.  No bloom variant. */
    GLuint          avfx_meteors_pass_program_particles;
    GLuint          avfx_meteors_pass_particle_vbo;     /* per-instance particle VBO (256 records) */
    GLuint          avfx_meteors_pass_particle_vao;     /* particle program VAO (quad VBO + particle VBO + EBO) */
    int             avfx_meteors_pass_particle_scene_draws_last_frame;
    int             avfx_meteors_pass_particle_upload_bytes_this_frame;
    int             avfx_meteors_pass_particles_loc_u_orientation;
    int             avfx_meteors_pass_particles_loc_u_view_rot;
    int             avfx_meteors_pass_particles_loc_u_proj;
    int             avfx_meteors_pass_particles_loc_u_viewport_size;
    int             avfx_meteors_pass_particles_loc_u_size_mul;
    int             avfx_meteors_pass_particles_loc_u_brightness;
    int             avfx_meteors_pass_particles_loc_u_fade;
    int             avfx_meteors_pass_particles_loc_u_time;
    int             avfx_meteors_pass_particles_loc_u_cloud_atten;
    int             avfx_meteors_pass_particles_loc_u_distort_amt;
    int             avfx_meteors_pass_particles_loc_u_distort_speed;
    /* M2 IMPACT MOTOR DESCENT pass — Codex 2026-06-02 Option E.
     * Dedicated program, VBO, VAO.  Renders pre-impact meteor head +
     * tail under AVFX_STENCIL_BIT_SKY so the descent paints OVER the
     * skybox / AVFX sky shader (which was hiding RF_BEAM / sprite
     * entities from inside the playable BSP envelope). */
    GLuint          avfx_meteor_impacts_pass_program;
    GLuint          avfx_meteor_impacts_pass_inst_vbo;
    GLuint          avfx_meteor_impacts_pass_vao;
    /* M2.1 — unit octahedron sphere mesh (6 verts / 8 faces / 24 indices)
     * shared between all M2 impact meteors as the visible 3D head. */
    GLuint          avfx_meteor_impacts_pass_sphere_vbo;
    GLuint          avfx_meteor_impacts_pass_sphere_ebo;
    int             avfx_meteor_impacts_pass_sphere_index_count;
    int             avfx_meteor_impacts_pass_failed;
    int             avfx_meteor_impacts_pass_scene_draws_last_frame;
    int             avfx_meteor_impacts_pass_submitted_heads_last_frame;
    int             avfx_meteor_impacts_pass_upload_bytes_this_frame;
    /* TZ 2026-07-08 — AVFX celestial-bodies (Earth/Moon) puddle/water REFLECTION.
     * Standalone fullscreen-quad program: reconstructs a MIRRORED sky ray and re-draws
     * the Earth+Moon disks (math ported from the sky shader) clipped to the reflection
     * receiver bit.  Its OWN program so the shared primary sky path is never touched. */
    GLuint          avfx_celestial_reflect_program;
    GLuint          avfx_celestial_reflect_vao;
    GLuint          avfx_celestial_reflect_quad_vbo;
    int             avfx_celestial_reflect_failed;
    int             avfx_celestial_reflect_loc_u_forward;
    int             avfx_celestial_reflect_loc_u_left;
    int             avfx_celestial_reflect_loc_u_up;
    int             avfx_celestial_reflect_loc_u_vieworg;
    int             avfx_celestial_reflect_loc_u_plane_origin;
    int             avfx_celestial_reflect_loc_u_plane_normal;
    int             avfx_celestial_reflect_loc_u_axis_u;
    int             avfx_celestial_reflect_loc_u_axis_v;
    int             avfx_celestial_reflect_loc_u_anchor_origin;
    int             avfx_celestial_reflect_loc_u_receiver_radius;
    int             avfx_celestial_reflect_loc_u_screen;
    int             avfx_celestial_reflect_loc_u_viewport;
    int             avfx_celestial_reflect_loc_u_hdr;
    int             avfx_celestial_reflect_loc_u_distort_amt;
    int             avfx_celestial_reflect_loc_u_distort_speed;
    int             avfx_celestial_reflect_loc_u_time;
    int             avfx_celestial_reflect_loc_u_earth_dir;
    int             avfx_celestial_reflect_loc_u_earth_phase;
    int             avfx_celestial_reflect_loc_u_earth_color;
    int             avfx_celestial_reflect_loc_u_earth_rotation;
    int             avfx_celestial_reflect_loc_u_moon_dir;
    int             avfx_celestial_reflect_loc_u_moon_phase;
    int             avfx_celestial_reflect_loc_u_moon_color;
    int             avfx_celestial_reflect_loc_u_moon_rotation;
    int             avfx_celestial_reflect_loc_u_earth_tex;
    int             avfx_celestial_reflect_loc_u_moon_tex;
    /* TZ 2026-07-09 — AVFX Planet Reflection composite (its OWN program; NOT the
     * retired fullscreen avfx_celestial_reflect above).  Draws the receiver group
     * quads with a per-pixel reflected-ray disk hit + BSP visibility-mask gate. */
    GLuint          avfx_planet_reflect_program;
    GLuint          avfx_planet_reflect_vao;
    GLuint          avfx_planet_reflect_vbo;
    GLuint          avfx_planet_reflect_mask_tex;        /* BSP visibility mask atlas */
    unsigned        avfx_planet_reflect_mask_generation; /* last uploaded atlas generation */
    int             avfx_planet_reflect_mask_dim;        /* uploaded tile DIM (0 = none yet) */
    int             avfx_planet_reflect_mask_count;      /* uploaded receiver-tile count */
    int             avfx_planet_reflect_failed;
    int             avfx_planet_reflect_loc_u_view_proj;
    int             avfx_planet_reflect_loc_u_vieworg;
    int             avfx_planet_reflect_loc_u_mask;
    int             avfx_planet_reflect_loc_u_num_receivers;
    int             avfx_planet_reflect_loc_u_mask_dim;
    int             avfx_planet_reflect_loc_u_earth_dir;
    int             avfx_planet_reflect_loc_u_earth_phase;
    int             avfx_planet_reflect_loc_u_earth_color;
    int             avfx_planet_reflect_loc_u_earth_rotation;
    int             avfx_planet_reflect_loc_u_earth_detail;
    int             avfx_planet_reflect_loc_u_moon_dir;
    int             avfx_planet_reflect_loc_u_moon_phase;
    int             avfx_planet_reflect_loc_u_moon_color;
    int             avfx_planet_reflect_loc_u_moon_rotation;
    int             avfx_planet_reflect_loc_u_moon_detail;
    int             avfx_planet_reflect_loc_u_earth_halo;
    int             avfx_planet_reflect_loc_u_moon_halo;
    int             avfx_planet_reflect_loc_u_hdr;
    int             avfx_planet_reflect_loc_u_body_transmittance;
    int             avfx_planet_reflect_loc_u_sun_dir;
    int             avfx_planet_reflect_loc_u_sun_color;
    int             avfx_planet_reflect_loc_u_sun_halo;
    int             avfx_planet_reflect_loc_u_earth_tex;
    int             avfx_planet_reflect_loc_u_moon_tex;
    int             avfx_planet_reflect_loc_u_time;
    /* TZ 2026-07-15 — the shared Black Hole field patch, sampled by the wet
     * composite through the same gnomonic contract the sky uses. */
    int             avfx_planet_reflect_loc_u_bh_dir;
    int             avfx_planet_reflect_loc_u_bh_bu;
    int             avfx_planet_reflect_loc_u_bh_bv;
    int             avfx_planet_reflect_loc_u_bh_resolved;
    int             avfx_planet_reflect_loc_u_bh_consumption;      /* single packed body atlas */
    int             avfx_planet_reflect_loc_u_bhc_center;          /* vec3[AVFX_BHC_BODY_COUNT] */
    int             avfx_planet_reflect_loc_u_bhc_axis_u;          /* vec3[] */
    int             avfx_planet_reflect_loc_u_bhc_axis_v;          /* vec3[] */
    int             avfx_planet_reflect_loc_u_bhc_half_angle;      /* float[] */
    int             avfx_planet_reflect_loc_u_bhc_tile;            /* int[]: atlas tile row per body, -1 off */
    int             avfx_planet_reflect_loc_u_bhc_active_tiles;    /* int: tiles packed */
    int             avfx_planet_reflect_loc_u_bhc_tile_inset;      /* float: half-texel tile inset */
    int             avfx_planet_reflect_loc_u_bhc_receiver_enable;
    int             avfx_planet_reflect_loc_u_farsky_sky_clouds;
    int             avfx_meteor_impacts_loc_u_orientation;
    int             avfx_meteor_impacts_loc_u_view_rot;
    int             avfx_meteor_impacts_loc_u_proj;
    int             avfx_meteor_impacts_loc_u_view_origin;
    int             avfx_meteor_impacts_loc_u_viewport_size;
    int             avfx_meteor_impacts_loc_u_size_mul;
    int             avfx_meteor_impacts_loc_u_brightness;
    int             avfx_meteor_impacts_loc_u_fade;
    int             avfx_meteor_impacts_loc_u_time;
    int             avfx_meteor_impacts_loc_u_pass_mode;
    /* M2.2 v2 — tail particle program & buffers.  Camera-facing
     * world-space quads, rendered inside the same sky-stencil pass
     * so embers paint over the q2dm1 sky brush exactly like the head
     * sphere. */
    GLuint          avfx_meteor_impacts_tail_program;
    GLuint          avfx_meteor_impacts_tail_vao;
    GLuint          avfx_meteor_impacts_tail_inst_vbo;
    GLuint          avfx_meteor_impacts_tail_quad_vbo;
    GLuint          avfx_meteor_impacts_tail_quad_ebo;
    int             avfx_meteor_impacts_tail_loc_u_view_rot;
    int             avfx_meteor_impacts_tail_loc_u_proj;
    int             avfx_meteor_impacts_tail_loc_u_view_origin;
    int             avfx_meteor_impacts_tail_loc_u_brightness;
    int             avfx_meteor_impacts_tail_loc_u_fade;
    int             avfx_meteor_impacts_tail_submitted_last_frame;
    /* M1 sky-head sphere pass (Codex 2026-06-03 followup — replaces
     * old streak-quad + bloom path that PO smoke kept reading as a
     * rectangle).  Shares the M2 impacts pass sphere VBO/EBO; only
     * the program, VAO, instance VBO, and uniform locations are
     * unique here. */
    GLuint          avfx_meteor_sky_heads_program;
    GLuint          avfx_meteor_sky_heads_vao;
    GLuint          avfx_meteor_sky_heads_inst_vbo;
    int             avfx_meteor_sky_heads_loc_u_orientation;
    int             avfx_meteor_sky_heads_loc_u_view_rot;
    int             avfx_meteor_sky_heads_loc_u_proj;
    int             avfx_meteor_sky_heads_loc_u_view_origin;
    int             avfx_meteor_sky_heads_loc_u_brightness;
    int             avfx_meteor_sky_heads_loc_u_size_mul;
    int             avfx_meteor_sky_heads_loc_u_sky_radius;
    int             avfx_meteor_sky_heads_loc_u_time;
    int             avfx_meteor_sky_heads_loc_u_pass_mode;
    int             avfx_meteor_sky_heads_submitted_last_frame;
    /* M2.2.2 Phase 3a heat-shimmer pass — per-meteor billboard with
     * noise-displaced alpha shell (NOT real screen-space refraction).
     * Codex Q3 path: avoids FBO feedback hazard by not sampling the
     * scene texture.  Each of the 4 strongest meteors gets a single
     * camera-facing quad draw call. */
    GLuint          avfx_meteor_shimmer_program;
    GLuint          avfx_meteor_shimmer_vao;
    GLuint          avfx_meteor_shimmer_quad_vbo;
    int             avfx_meteor_shimmer_loc_u_proj;
    int             avfx_meteor_shimmer_loc_u_view_rot;
    int             avfx_meteor_shimmer_loc_u_view_origin;
    int             avfx_meteor_shimmer_loc_u_time;
    int             avfx_meteor_shimmer_loc_u_strength;
    int             avfx_meteor_shimmer_loc_u_meteor_pos;
    int             avfx_meteor_shimmer_loc_u_meteor_radius;
    int             avfx_meteor_shimmer_loc_u_intensity;
    int             avfx_meteor_shimmer_submitted_last_frame;
    /* P1j-CM1 Phase 3 2026-06-04 — AVFX celestial comets pass.
     * Per-comet billboard rendering (coma + dust tail + ion tail).
     * Each draw call sets `u_pass_kind` to select which sub-element
     * the shader emits (0 = coma, 1 = dust, 2 = ion).  Reuses the
     * same sky-stencil bound stencil bit as M1 stars / meteors so
     * depth ordering vs SURF_SKY is consistent. */
    GLuint          avfx_comets_pass_program;
    GLuint          avfx_comets_pass_vao;
    GLuint          avfx_comets_pass_quad_vbo;
    GLuint          avfx_comets_pass_quad_ebo;
    GLuint          avfx_comets_pass_inst_vbo;
    int             avfx_comets_pass_loc_u_orientation;
    int             avfx_comets_pass_loc_u_view_rot;
    int             avfx_comets_pass_loc_u_proj;
    int             avfx_comets_pass_loc_u_time;
    int             avfx_comets_pass_loc_u_brightness_mul;
    int             avfx_comets_pass_loc_u_size_mul;
    int             avfx_comets_pass_loc_u_tail_length_mul;
    int             avfx_comets_pass_loc_u_tail_width_mul;
    int             avfx_comets_pass_loc_u_distort_amt;
    int             avfx_comets_pass_loc_u_distort_speed;
    int             avfx_comets_pass_loc_u_pass_kind;
    int             avfx_comets_pass_submitted_last_frame;

    /* P3 — GPU rain-streak pass (main/background rain off the RF_BEAM path). */
    GLuint          avfx_rain_streaks_program;
    GLuint          avfx_rain_streaks_vao;
    GLuint          avfx_rain_streaks_quad_vbo;
    GLuint          avfx_rain_streaks_quad_ebo;
    GLuint          avfx_rain_streaks_inst_vbo;
    int             avfx_rain_streaks_inst_capacity;   /* records the VBO can hold */
    bool            avfx_rain_streaks_failed;
    int             avfx_rain_streaks_loc_u_view_rot;
    int             avfx_rain_streaks_loc_u_view_origin;
    int             avfx_rain_streaks_loc_u_proj;
    int             avfx_rain_streaks_loc_u_softness;
    int             avfx_rain_streaks_submitted_last_frame;

    /* TZ 2026-06-19 P1b — fullscreen copy program that snapshots the opaque
     * packed depth (TEXNUM_PP_DEPTH) into TEXNUM_PP_WATER_DEPTH before water. */
    GLuint          avfx_water_depth_copy_program;
    GLuint          avfx_water_depth_copy_vao;
    int             avfx_water_depth_copy_loc_u_src;
    bool            avfx_water_depth_copy_failed;

    GLsync          sync;
    float           entity_modulate;
    float           model_group_factor[MODEL_GROUP_COUNT]; // gl_modulate_group_*; [NONE] = 1
    float           bloom_sigma;
    uint32_t        inverse_intensity_33;
    uint32_t        inverse_intensity_66;
    uint32_t        inverse_intensity_100;
    int             nolm_mask;
    int             hunk_align;
    float           sintab[256];
    byte            latlngtab[NUMVERTEXNORMALS][2];
    byte            lightstylemap[MAX_LIGHTSTYLES];
    vec4_t          clearcolor;
    hash_map_t      *queries;
    hash_map_t      *programs;
} glStatic_t;

typedef struct {
    refdef_t        fd;
    vec3_t          viewaxis[3];
    mat4_t          viewmatrix;
    unsigned        visframe;
    unsigned        drawframe;
    unsigned        dlightframe;
    int             viewcluster1;
    int             viewcluster2;
    int             nodes_visible;
    cplane_t        frustumPlanes[4];
    entity_t        *ent;
    bool            entrotated;
    float           entscale;
    float           entcullscale;   // cull at this scale (0 = use entscale)
    vec3_t          entaxis[3];
    mat4_t          entmatrix;
    mat4_t          skymatrix[2];
    lightpoint_t    lightpoint;
    struct {
        entity_t    *opaque;
        entity_t    *beams;
        entity_t    *flares;
        entity_t    *bmodels;
        entity_t    *alpha_back;
        entity_t    *alpha_front;
    } ents;
    glStateBits_t   fog_bits, fog_bits_sky;
    int             framebuffer_rebuild_count;  /* Codex round-5: bumps on every GL_ApplyRenderScale path entry */
    int             framebuffer_width;
    int             framebuffer_height;
    bool            framebuffer_ok;
    bool            framebuffer_bound;
    bool            framebuffer_bloom_on;   // bloom was on when FBOs were last built
    bool            framebuffer_pp_on;     // postprocess (grading/sharpen) was active
    /* Q2PRO-X 1.4 HDR-1 — HDR scene buffer (RGBA16F) state when FBOs were
     * last built.  Needed because gl_hdr can toggle while PP_BLOOM /
     * PP_POSTPROCESS stay set (e.g. bloom on), so pp_changed alone would miss
     * the scene-format change and leave a stale RGBA16F/RGBA8 buffer. */
    bool            framebuffer_hdr_on;
    /* P1j-D2 F3b hotfix 2026-05-26 — last-built volclouds FBO state.
     * Used by the FBO rebuild trigger to detect when `cl_avfx_volclouds_*`
     * changes flip the half-res cloud attachment on/off so storage is
     * actually (re)allocated (without this, the keep-alive flag flips
     * but FBO_VOLCLOUDS stays with GL_NONE color attachment from the
     * previous build → composite samples a black/empty texture). */
    bool            framebuffer_volclouds_on;
    int             framebuffer_volclouds_w;
    int             framebuffer_volclouds_h;
    bool            framebuffer_stars_overlay_on;
    bool            framebuffer_stars_rays_on;
    bool            framebuffer_scene_reflect_on;
    bool            framebuffer_puddle_screen_body_on;
    bool            framebuffer_model_reflect_on;
    /* P1i-F1 2026-05-22 — AVFX lightning forced post-bloom keep-alive
     * (Codex Q3 binding: per cvar state, NOT per strike).  When true,
     * the bloom MRT attachment + post composite stay alive even when
     * `gl_bloom 0`, so RF_AVFX_FORCE_BLOOM-flagged beam batches can
     * write into it and produce true post-process glow.  Updated by
     * R_AvfxLightning_RefreshForcePostKeepalive() before scene draw. */
    bool            avfx_lightning_force_post_alive;
    /* P1j-C 2026-05-23 — same idea for AVFX celestial god rays.  When
     * true, the scene FBO + blur ping-pong textures stay allocated
     * even when `gl_bloom 0`, so `GL_DrawGodRays()` can run.  Updated
     * by `R_AvfxGodRays_RefreshActiveKeepalive()` before scene draw,
     * independent from the lightning keep-alive — Codex Q-G2/Q-G8
     * binding: separate gates, may share low-level blur FBO. */
    bool            avfx_godrays_post_alive;
    /* P1j-B3.4 2026-05-29 — AVFX celestial stars + planets forced bloom.
     * When true, the scene FBO + bloom MRT + blur pool stay allocated
     * even when `gl_bloom 0`, so the GLS_BLOOM_GENERATE branch of the
     * AVFX sky shader can write star/planet emissive contributions into
     * o_bloom and the composite pass produces a true post-process glow
     * for bright catalog stars + Venus/Mars.
     *
     * Star-pixel-only contribution per Codex Q-S9.1: the bloom MRT
     * write happens inside the GLS_AVFX_SKY star block, gated on the
     * per-pixel threshold check.  Other geometry / procedural background /
     * Milky Way do NOT contribute.  Updated by
     * `R_AvfxStars_RefreshActiveKeepalive()` before scene draw,
     * independent from lightning / god-rays / volfog keep-alives. */
    bool            avfx_stars_post_alive;
    /* Package 2 Phase 3 — AVFX Black-Hole Sun-plasma ingestion forced bloom.
     * True when Sun plasma is present this frame; keeps the scene FBO + bloom MRT
     * attachment + blur + composite alive even at `gl_bloom 0` so the Sun bloom
     * pass (u_bloom_mode=1) can write a bounded emissive into COLOR1.  Moon/Earth
     * lanes never contribute; ordinary geometry stays bloom-ineligible.  Set in the
     * pre-FBO keepalive cluster from the resolved consumption descriptor. */
    bool            avfx_bhc_sun_post_alive;
    /* 2026-05-31 — AVFX dedicated stars geometry pass keep-alive.
     * True when `R_DrawAvfxStarsPass` will actually emit draw calls
     * this frame.  Set during scene setup BEFORE sky draw so the sky
     * pass knows to mark stencil with `AVFX_STENCIL_BIT_SKY` only when
     * the stars pass will read it back.  Independent from
     * `avfx_stars_post_alive` (which gates forced-bloom keep-alive). */
    bool            avfx_stars_pass_alive;
    /* HF37 (Codex round-10B): set only when R_DrawAvfxStarsPass
     * actually issued a scene draw with count > 0 this frame.  Gates
     * the sync_debug post-stars / post-swap diagnostic modes so they
     * never perturb a frame where stars didn't actually submit. */
    bool            avfx_stars_pass_submitted_this_frame;
    /* 2026-06-20 — when true, star types that are not allowed to emit
     * god-ray streaks render into TEXNUM_PP_STARS and are composited after
     * the radial pass.  Keeps TEXNUM_PP_SCENE star-free for those stars. */
    bool            avfx_stars_overlay_alive;
    bool            avfx_stars_rays_alive;
    /* P1k-M1 2026-06-02 — AVFX celestial meteors / comets.
     * `avfx_meteors_pass_alive`: dedicated meteors-geometry pass
     * keep-alive.  True when `R_DrawAvfxMeteorsPass` / `R_DrawAvfxMeteorTrainsPass`
     * will emit draws this frame.  Set BEFORE sky draw so the sky
     * stencil mark covers the meteor pass too (shared
     * AVFX_STENCIL_BIT_SKY with the stars pass — Codex C3 / M1 binding
     * rule #3).  Lifecycle keeps running underwater, but the render/pass
     * keep-alive is suppressed for underwater refdefs because M1 meteors are
     * sky-only content and must not force their post path there.
     * `avfx_meteors_post_alive`: forced-bloom keep-alive — true when
     * master ON, meteors ON, cl_avfx_meteor_force_bloom ON, and at
     * least one live meteor or active train.  Mirrors the
     * `avfx_stars_post_alive` PP_BLOOM contribution.
     * `avfx_sky_stencil_alive`: Q-F1 binding — single helper flag
     * refreshed after both stars + meteors pass keep-alives so
     * `sky.c` doesn't grow an inline OR-chain.  It means a sky overlay
     * wants the mask; `R_AvfxSkyStencil_DrawTargetAvailable()` decides
     * whether the current target provides stencil via the window
     * backbuffer or the forced scene FBO. */
    bool            avfx_meteors_pass_alive;
    bool            avfx_meteors_post_alive;
    bool            avfx_sky_stencil_alive;
    /* M2 impact-meteor descent pass — per Codex 2026-06-02 Option E
     * binding.  Separate from `avfx_meteors_pass_alive` so M2
     * descent can render even when M1 sky-burnup master is off.
     * Same sky stencil bit AVFX_STENCIL_BIT_SKY so the descent
     * paints over the skybox / AVFX sky shader correctly.
     * `_post_alive` feeds PP_BLOOM keepalive when force_bloom is on. */
    bool            avfx_meteor_impacts_pass_alive;
    bool            avfx_meteor_impacts_post_alive;
    /* Real catalog point-star SSBO / UBO-fallback readiness flag.
     * True once the renderer has allocated and uploaded the real
     * catalog data and the shader's loop has a valid backing store.
     * On SSBO-capable renderers this becomes true after the
     * `gl_static.avfx_real_stars_buffer` is created and populated; on
     * UBO-fallback renderers it is true unconditionally because the
     * UBO arrays are always written each frame.  Surfaced to the
     * client via `R_AvfxRealStars_Ready()` for `cl_avfx_info`. */
    bool            avfx_real_stars_ready;
    /* P1j-D1 2026-05-25 — AVFX volumetric fog / mist postprocess
     * keep-alive.  When true, the scene FBO + depth texture
     * (TEXNUM_PP_DEPTH) + blur pool stay allocated even when
     * gl_bloom 0, so the volfog raymarch branch inside
     * GLS_BLOOM_OUTPUT can sample real per-pixel scene depth.
     * Independent from PP_BLOOM / PP_GODRAYS keep-alives per
     * Codex Q-A1 binding: separate flag, separate gate.  Updated
     * by `R_AvfxVolfog_RefreshActiveKeepalive()` before the FBO
     * rebuild decision (same hoisted-refresh rule as god rays
     * Fix 1). */
    bool            avfx_volfog_post_alive;
    /* TZ 2026-06-19 P1b — realistic-water depth features (depth coloration /
     * shore foam) want the opaque packed depth.  When this is set, opaque scene
     * geometry writes the packed depth (same machinery as volfog) so the
     * pre-water snapshot has valid data, even with volfog off.  Set by
     * R_AvfxWaterDepth_RefreshActiveKeepalive() before the FBO rebuild decision. */
    bool            avfx_water_depth_capture_alive;
    bool            avfx_scene_reflect_alive;     /* TZ 2026-06-24: water/puddle SSR snapshot wanted */
    bool            avfx_puddle_screen_body_alive;/* WGL tess puddles need the exact world-depth snapshot */
    bool            avfx_reflect_snapshot_valid;  /* set true once the pre-puddle reflect snapshot is taken this frame */
    bool            avfx_reflect_snapshot_color_captured; /* R49: the COLOUR blit ran this frame (valid can be depth-only) */
    /* SSR-MOVERS-1: scene snapshot follows inline BSP, precedes alias models.
     * These are submission counts, not a visible-pixel guarantee. */
    bool            avfx_reflect_captured_this_frame;
    bool            avfx_environment_capture; /* scoped shared local-environment target */
    unsigned        avfx_bmodels_before_capture;
    unsigned        avfx_bmodels_before_capture_total;
    unsigned        avfx_bmodels_reflected;
    unsigned        avfx_bmodels_reflected_total;
    bool            avfx_model_reflect_alive;     /* TZ 2026-06-24: planar model-mirror pass wanted */
    /* TZ 2026-07-10 (Mirror Surfaces P2/P3): the mirror-surface reflected-SCENE
     * capture wants the planar capture target.  Independent of the (retired)
     * puddle model-mirror flag above — gates FBO_MODEL_MIRROR allocation.
     * Follows the mirror's SCENE reflection, not the model categories: the
     * reflected world IS the mirror (Bugs/91 #1/#3/#4). */
    bool            avfx_mirror_capture_alive;
    /* Scoped only while Mirror Surfaces writes its independent dynamic/model
     * layer.  The shared draw-buffer authorities route ordinary alias and raw
     * AVFX passes to attachments 2/3 instead of overwriting scene 0/1. */
    bool            avfx_mirror_model_layer;
    /* True only while Mirror Surfaces draws the reflected scene sky without
     * Sun/Moon/Earth/Black-Hole.  The immediately-following replay restores
     * those bodies into the independently regulated model layer. */
    bool            avfx_mirror_celestial_bodyless;
    /* Scoped to the accepted reflected sky draw.  The sky shader keeps its
     * exact RGB and stores only celestial ownership in its private alpha lane,
     * allowing the mirror receiver to route those pixels to model strength. */
    bool            avfx_mirror_celestial_marker;
    bool            avfx_mirror_celestial_replay;
    /* TZ 2026-06-19 perf acceptance: set by GL_AddAlphaFace when the current
     * frame actually queues transparent realistic-water faces.  Opaque BSP water
     * (q2dm1 class) is a 1.4 limitation for shore foam, so it must not pay the
     * fullscreen depth snapshot cost. */
    bool            avfx_water_depth_alpha_queued;
    /* TZ 2026-06-19 P1b — set true for the current frame only when the pre-water
     * opaque depth snapshot was actually captured (resources complete, normal
     * scene path).  The realistic-water shader's depth branch gates on this; if
     * false, water keeps the accepted P1a v2 surface (graceful fallback). */
    bool            avfx_water_depth_snapshot_valid;
    /* P1j-D2 F3 2026-05-26 — volumetric clouds render-scale FBO
     * lifecycle.  Set when both: volclouds master is ON AND
     * `cl_avfx_volclouds_render_scale < 1.0` (the scaled-render path
     * pays raymarch at fractional resolution then bilinear-upsamples
     * into the sky composite).  When render_scale == 1.0 the inline
     * sky-shader raymarch remains active (accepted P1j-D2 visual
     * baseline) and this flag stays false — no FBO allocated.
     * Updated by `R_AvfxVolclouds_RefreshActiveKeepalive()` before the
     * FBO rebuild decision (same hoisted-refresh rule as volfog /
     * god rays). */
    bool            avfx_volclouds_post_alive;
    // Internal render scale (supersampling).
    int             scene_width;        // actual internal FBO width (>= fd.width)
    int             scene_height;       // actual internal FBO height (>= fd.height)
    int             render_scale_requested; // last requested percent used to build FBOs
    int             render_scale_applied;   // effective percent after clamping
    int             render_scale_max;       // max for active path
    int             render_scale_max_tex;   // texture-path max
    int             render_scale_max_blit;  // blit-path max
    int             render_scale_max_tiled; // tiled-path max
    int             render_scale_path;      // active path (RS_PATH_*)
    // Blit/tiled path FBO resources.
    GLuint          scale_fbo;          // blit/tiled scene FBO
    GLuint          scale_color_rb;     // color renderbuffer
    GLuint          scale_depth_rb;     // depth/stencil renderbuffer
    // Tiled state.
    int             tile_cols;
    int             tile_rows;
    int             tile_width;         // tile FBO width
    int             tile_height;        // tile FBO height
    int             tile_guard;         // guard-band pixels per side (tiled quality mode)
    // Progressive resolve chain (2 ping-pong FBOs).
    GLuint          resolve_fbo[2];
    GLuint          resolve_rb[2];      // color renderbuffers
    int             resolve_stages;     // number of 2x downsample stages used
    // Phase C2 (2026-05-07) — top-down ortho exposure FBO for the
    // GPU receiver-snow pipeline.  Depth-only attachment, sampled by
    // the future Phase C4 snow material pass.  C2a allocates; C2b
    // populates via a custom depth render pass.
    GLuint          avfx_exposure_fbo;
    /* Phase C2 v2 (2026-05-07) — ANGLE GL ES 3.0 doesn't return
     * correct values when sampling GL_DEPTH_COMPONENT24 textures via
     * sampler2D, even with TEXTURE_COMPARE_MODE = NONE (Bugs/condumps,
     * debug_mode 5 returned 0 with fixed UV).  Workaround: store
     * depth as a regular RGBA8 COLOR texture written by the C2b
     * fragment shader (gl_FragCoord.z → .r channel).  C4 then reads
     * it as a normal sampler2D — universally portable. */
    GLuint          avfx_exposure_depth_rb;     // depth renderbuffer (depth-test only, not sampled)
    GLuint          avfx_exposure_tex;          // RGBA8 color texture (sampleable, holds depth values in .r)
    int             avfx_exposure_res;          // 0 → not allocated
    bool            avfx_exposure_fbo_ok;       // FRAMEBUFFER_COMPLETE on last alloc
    /* AVFX Player Flashlight Dynamic GPU Shadows 2026-05-24 — RGBA8
     * packed-depth shadow map (Codex Q-FLS1).  Lazy-allocated on the
     * first frame the shadow pass goes active; rebuilt when
     * `cl_avfx_flashlight_shadow_quality` changes; freed in
     * `GL_Shutdown`.  Resolution driven by the quality cvar (Codex
     * review 2026-05-24 follow-up — the "once at GL init" wording in
     * the initial Phase 1 doc was inaccurate; lazy alloc is by
     * design). */
    GLuint          avfx_flashlight_shadow_fbo;
    GLuint          avfx_flashlight_shadow_depth_rb;
    GLuint          avfx_flashlight_shadow_tex;
    int             avfx_flashlight_shadow_res;
    bool            avfx_flashlight_shadow_fbo_ok;
    bool            avfx_flashlight_shadow_plant_atlas; /* right tile, same resolution */
    /* Phase C3 (2026-05-07) — world-XY snow coverage atlas.  CPU
     * builds it each frame from the existing AVFX_FIELD_SNOWCAP field
     * (per-cell coverage byte already tracks accumulation over time
     * via AVFX_Field_AddHit).  C4 shader samples it to multiply
     * output alpha → snow fills in gradually as particles land,
     * instead of appearing instantly.  Single-channel R8 texture. */
    GLuint          avfx_coverage_tex;
    int             avfx_coverage_w;            // 0 → not allocated
    int             avfx_coverage_h;
    /* Phase C6 (2026-05-07) — world-XY footprint atlas mirroring the
     * coverage atlas.  CPU-built per-frame from active footprint
     * records; shader subtracts it from snow alpha to carve boot
     * prints directly into the C4 material. */
    GLuint          avfx_footprint_tex;
    int             avfx_footprint_w;           // 0 → not allocated
    int             avfx_footprint_h;
    /* Phase C7D (Codex 2026-05-08) — world-XY spill influence atlas
     * mirroring the coverage atlas (same AABB and resolution).  CPU
     * field is seeded from C9 exposed receiver edges and rasterized
     * with distance-to-source falloff; the C4 fragment shader samples
     * this atlas for spill-mode faces and uses it as the per-fragment
     * snow alpha instead of the coverage=1.0 path that face-granular
     * C7C tried.  Single-channel R8 texture. */
    GLuint          avfx_spill_tex;
    int             avfx_spill_w;               // 0 → not allocated
    int             avfx_spill_h;
} glRefdef_t;

typedef enum {
    QGL_CAP_LEGACY                      = BIT(0),
    QGL_CAP_SHADER                      = BIT(1),
    QGL_CAP_TEXTURE_BITS                = BIT(2),
    QGL_CAP_TEXTURE_CLAMP_TO_EDGE       = BIT(3),
    QGL_CAP_TEXTURE_MAX_LEVEL           = BIT(4),
    QGL_CAP_TEXTURE_LOD_BIAS            = BIT(5),
    QGL_CAP_TEXTURE_NON_POWER_OF_TWO    = BIT(6),
    QGL_CAP_TEXTURE_ANISOTROPY          = BIT(7),
    QGL_CAP_UNPACK_SUBIMAGE             = BIT(8),
    QGL_CAP_ELEMENT_INDEX_UINT          = BIT(9),
    QGL_CAP_QUERY_RESULT_NO_WAIT        = BIT(10),
    QGL_CAP_CLIENT_VA                   = BIT(11),
    QGL_CAP_LINE_SMOOTH                 = BIT(12),
    QGL_CAP_BUFFER_TEXTURE              = BIT(13),
    QGL_CAP_SHADER_STORAGE              = BIT(14),
    QGL_CAP_SKELETON_MASK               = QGL_CAP_BUFFER_TEXTURE | QGL_CAP_SHADER_STORAGE,
    QGL_CAP_INSTANCING                  = BIT(15),  /* Q2PRO-X 2026-04-27 perf — Phase 3 of Option O */
    QGL_CAP_TEXTURE_STORAGE             = BIT(16),  /* Q2PRO-X 1.4 G4a — immutable 2D texture storage (GL 4.2 / ARB_texture_storage / ES 3.0) */
    QGL_CAP_DIRECT_STATE_ACCESS_FULL    = BIT(17),  /* Q2PRO-X 1.4 G4a — full DSA entrypoints (GL 4.5 / ARB_direct_state_access) */
    QGL_CAP_TESSELLATION                = BIT(18),  /* Q2PRO-X 1.5 — hardware tessellation (desktop GL 4.0 / ARB_tessellation_shader; NEVER assigned an ES version) */
} glcap_t;

#define QGL_VER(major, minor)   ((major) * 100 + (minor))
#define QGL_UNPACK_VER(ver)     (ver) / 100, (ver) % 100

typedef struct {
    int     ver_gl;
    int     ver_es;
    int     ver_sl;
    glcap_t caps;
    int     colorbits;
    int     depthbits;
    int     stencilbits;
    int     max_texture_size_log2;
    int     max_texture_size;
    int     max_renderbuffer_size;
    int     max_viewport_dim;
    int     ssbo_align;
    /* Q2PRO-X 1.5 general WGL BSP tessellation - hardware tessellation limits,
     * queried once in GL_SetupConfig when QGL_CAP_TESSELLATION is present
     * (desktop only; all zero on GLES/EGL). */
    int     max_patch_vertices;
    int     max_tess_gen_level;
    int     max_tess_ctrl_out_components;
    int     max_tess_eval_out_components;
    const char *tessellation_block_reason; /* context-local; before any shader/cache work */
    /* Q2PRO-X 1.5 AVFX Surface Materials — sampler/attribute/array-layer limits
     * queried once in GL_SetupConfig, needed before assigning material sampler
     * TMUs (ordinary 3/4/5, mirror 0/1/2) and the ordinary/patch face-id integer
     * attribute slots (14/6 — see VERT_ATTR_SURFMAT_FACE_ID). Zero = not queried. */
    int     max_texture_image_units;
    int     max_combined_texture_image_units;
    int     max_vertex_attribs;
    int     max_array_texture_layers;
    bool    webgl;
    /* Q2PRO-X 1.4 HDR pipeline (Phase HDR-0) — float / sRGB color-renderable
     * FBO probe results.  Set once in GL_SetupConfig() via real
     * glCheckFramebufferStatus() checks, because a GL/GLES version string is
     * NOT sufficient proof of float-color-renderable FBO support on
     * ANGLE/GLES (float TEXTURE support and float COLOR-RENDERABLE support
     * are separate caps; see EXT_color_buffer_float / _half_float). */
    bool    hdr_rgba16f_renderable;
    bool    hdr_r11f_g11f_b10f_renderable;
    bool    hdr_srgb8_renderable;
    /* Q2PRO-X 1.4 HDR-1 — half-float LINEAR filtering is a SEPARATE cap from
     * color-renderability on GLES/ANGLE/WebGL2 (sampling RGBA16F with GL_LINEAR
     * where unsupported returns black); the HDR scene texture falls back to
     * GL_NEAREST when this is false. */
    bool    hdr_half_float_linear;
    /* Q2PRO-X 1.4 HDR-1 — one-shot latch set when the REAL mixed-format scene
     * MRT (RGBA16F + RGBA8 + RGBA8 + depth/stencil) proves incomplete even
     * though the single-attachment RGBA16F probe passed.  GL_HDRSceneActive()
     * consults it so HDR falls back to the LDR buffer instead of disabling all
     * postprocess forever.  Re-armed (cleared) on every GL_SetupConfig. */
    bool    hdr_scene_incomplete;
} glConfig_t;

extern glStatic_t gl_static;

void GL_ModelGroupRefresh(void);

/* gl_modulate_group_* intensity of a semantic model group (neutral = 1). */
static inline float GL_ModelGroupFactor(unsigned group)
{
    if (group == MODEL_GROUP_NONE || group >= MODEL_GROUP_COUNT)
        return 1.0f;
    return gl_static.model_group_factor[group];
}
extern glConfig_t gl_config;
void QGL_ValidateTessellation(void);
void GL_TessProbeBegin(void);
void GL_TessProbePoll(void);
const char *R_AvfxSnowTessProbeSource(void);
const char *R_AvfxMirrorTessProbeSource(void);
extern glRefdef_t glr;

extern entity_t gl_world;

extern unsigned r_registration_sequence;

typedef struct {
    int nodesDrawn;
    int leavesDrawn;
    int facesMarked;
    int facesDrawn;
    int facesTris;
    int texSwitches;
    int texUploads;
    int lightTexels;
    int trisDrawn;
    int batchesDrawn;
    int nodesCulled;
    int facesCulled;
    int boxesCulled;
    int spheresCulled;
    int rotatedBoxesCulled;
    int shadowsCulled;
    int batchesDrawn2D;
    int uniformUploads;
    int uniformUploadsPartial;          /* Bugs/77 — partial (m_vp-only) UBO uploads via GL_LoadUniformsRange */
    int vertexArrayBinds;
    int occlusionQueries;
} statCounters_t;

extern statCounters_t c;

// regular variables
extern cvar_t *gl_partscale;
extern cvar_t *gl_partstyle;
extern cvar_t *gl_beamstyle;
extern cvar_t *gl_celshading;
extern cvar_t *gl_dotshading;
extern cvar_t *gl_shadows;
extern cvar_t *gl_shadows_light_occlusion;  /* Q2PRO-X 1.4 — suppress legacy gl_shadows under solid ceilings */
extern cvar_t *gl_modulate;
extern cvar_t *gl_modulate_world;
extern cvar_t *gl_coloredlightmaps;
extern cvar_t *gl_lightmap_bits;
extern cvar_t *gl_brightness;
extern cvar_t *gl_dynamic;
extern cvar_t *gl_dynamic_dark_boost;  /* Q2PRO-X 1.4 — adaptive dlight boost in locally dark receivers */
extern cvar_t *gl_dynamic_radius;      /* Q2PRO-X 1.4 — global dlight radius scale (0.2..10, default 1) */
extern cvar_t *gl_dynamic_softness;    /* Q2PRO-X 1.4 — dlight falloff softness exponent (0.1..5, default 1) */
extern cvar_t *gl_dynamic_alpha;       /* Q2PRO-X 1.4 — dlight contribution alpha scale (0..1, default 1) */
extern cvar_t *gl_dlight_falloff;
extern cvar_t *gl_modulate_entities;
extern cvar_t *gl_doublelight_entities;
extern cvar_t *gl_glowmap_intensity;
extern cvar_t *gl_flarespeed;
extern cvar_t *gl_fontshadow;
extern cvar_t *gl_shaders;
#if USE_MD5
extern cvar_t *gl_md5_load;
extern cvar_t *gl_md5_use;
extern cvar_t *gl_md5_distance;
#endif
extern cvar_t *gl_damageblend_frac;
extern cvar_t *gl_waterwarp;
extern cvar_t *gl_bloom;
extern cvar_t *gl_bloom_strength;
extern cvar_t *gl_bloom_threshold;
extern cvar_t *gl_vis_overlay_lite;        /* Q2PRO-X 2026-04-26 perf bitmask, see main.c */
extern cvar_t *r_vis_overlay_debug_mode;   /* Q2PRO-X 2026-04-26 perf-debug, see main.c */
extern cvar_t *r_vis_overlay_quality_fuse; /* Q2PRO-X 2026-05-15 P2A perf, see main.c */
extern cvar_t *cl_vis_overlay_batch;        /* Q2PRO-X 2026-04-26 perf: planned Option O gate */
extern cvar_t *gl_sharpen;
extern cvar_t *gl_post_profile;
extern cvar_t *gl_post_contrast;
extern cvar_t *gl_post_vibrance;
extern cvar_t *gl_post_temperature;
/* Q2PRO-X 1.4 — HDR / tone-mapping pipeline (Phase HDR-0 scaffolding).
 * Inert until the HDR scene float-FBO path lands in HDR-1; registered now so
 * the cvar surface, menu and cvar-browser stay stable across phases. */
extern cvar_t *gl_hdr;
extern cvar_t *gl_hdr_output;
extern cvar_t *gl_hdr_output_mode;
extern cvar_t *gl_hdr_output_debug;
extern cvar_t *gl_hdr_scene_format;
extern cvar_t *gl_hdr_peak_nits;
extern cvar_t *gl_hdr_paper_white_nits;
extern cvar_t *gl_hdr_exposure;
extern cvar_t *gl_hdr_auto_exposure;
extern cvar_t *gl_hdr_auto_exposure_speed;
extern cvar_t *gl_hdr_auto_exposure_min_ev;
extern cvar_t *gl_hdr_auto_exposure_max_ev;
extern cvar_t *gl_hdr_tonemap;
extern cvar_t *gl_hdr_bloom_threshold_nits;
extern cvar_t *gl_hdr_bloom_strength;
extern cvar_t *gl_hdr_emissive_peak_scale;
extern cvar_t *gl_hdr_celestial_peak_scale;
extern cvar_t *gl_hdr_fx_peak_scale;
extern cvar_t *gl_hdr_saturation;
extern cvar_t *gl_hdr_contrast;
extern cvar_t *gl_hdr_debug;
/* Q2PRO-X 1.4 HDR-1 — true when the HDR scene float-FBO path is active for the
 * current frame (gl_hdr > 0 + RGBA16F renderable + shader pipeline + an
 * RGBA16F-resolvable scene_format).  Drives scene-FBO format, the forced
 * postprocess composite, the rebuild trigger, and the tone-map uniforms. */
bool GL_HDRSceneActive(void);
extern cvar_t *gl_render_scale;
static inline int R_EffectiveWaterwarp(void)
{
    return cl_esports_mode == ESPORTS_OFF ? gl_waterwarp->integer : 0;
}
static inline int R_EffectiveBloom(void)
{
    return cl_esports_mode == ESPORTS_OFF ? gl_bloom->integer : 0;
}
static inline int R_EffectiveRenderScale(void)
{
    return cl_esports_mode == ESPORTS_OFF ? gl_render_scale->integer : 100;
}
static inline int R_EffectiveDynamic(void)
{
    return cl_esports_mode == ESPORTS_MAXIMUM ? 0 : gl_dynamic->integer;
}
extern cvar_t *gl_render_scale_mode;
extern cvar_t *gl_render_scale_filter;

// Render scale path identifiers.
#define RS_PATH_DIRECT  0
#define RS_PATH_TEXTURE 1
#define RS_PATH_BLIT    2
#define RS_PATH_TILED   3

// Render scale mode cvars.
#define RS_MODE_AUTO    0
#define RS_MODE_TEXTURE 1
#define RS_MODE_BLIT    2
#define RS_MODE_TILED   3

// development variables
extern cvar_t *gl_znear;
extern cvar_t *gl_drawsky;
extern cvar_t *gl_showtris;
#if USE_DEBUG
extern cvar_t *gl_nobind;
extern cvar_t *gl_novbo;
extern cvar_t *gl_test;
#endif
extern cvar_t *gl_cull_nodes;
extern cvar_t *gl_cull_models;
extern cvar_t *gl_clear;
extern cvar_t *gl_novis;
extern cvar_t *gl_lockpvs;
extern cvar_t *gl_lightmap;
extern cvar_t *gl_fullbright;
extern cvar_t *gl_vertexlight;
extern cvar_t *gl_lightgrid;
extern cvar_t *gl_showerrors;

typedef enum {
    CULL_OUT,
    CULL_IN,
    CULL_CLIP
} glCullResult_t;

glCullResult_t GL_CullBox(const vec3_t bounds[2]);
glCullResult_t GL_CullSphere(const vec3_t origin, float radius);
glCullResult_t GL_CullLocalBox(const vec3_t origin, const vec3_t bounds[2]);

bool GL_AllocBlock(int width, int height, uint16_t *inuse,
                   int w, int h, int *s, int *t);

void GL_MultMatrix(GLfloat *restrict out, const GLfloat *restrict a, const GLfloat *restrict b);
void GL_SetEntityAxis(void);
void GL_RotationMatrix(GLfloat *matrix);
void GL_RotateForEntity(void);

void GL_ClearErrors(void);
bool GL_ShowErrors(const char *func);

void GL_InitQueries(void);
void GL_DeleteQueries(void);

static inline void GL_AdvanceValue(float *restrict val, float target, float speed)
{
    if (speed <= 0) {
        *val = target;
    } else if (*val < target) {
        *val += speed * glr.fd.frametime;
        if (*val > target)
            *val = target;
    } else if (*val > target) {
        *val -= speed * glr.fd.frametime;
        if (*val < target)
            *val = target;
    }
}

/*
 * gl_model.c
 *
 */

#define MOD_MAXSIZE_GPU     0x1000000

#if (defined _WIN32) && !(defined _WIN64)
#define MOD_MAXSIZE_CPU     0x400000
#else
#define MOD_MAXSIZE_CPU     0x800000
#endif

typedef struct {
    float   st[2];
} maliastc_t;

typedef struct {
    int16_t     pos[3];
    uint8_t     norm[2]; // lat, lng
} maliasvert_t;

typedef struct {
    vec3_t  scale;
    vec3_t  translate;
    vec3_t  bounds[2];
    vec_t   radius;
} maliasframe_t;

typedef char maliasskinname_t[MAX_QPATH];

typedef struct {
    int             numverts;
    int             numtris;
    int             numindices;
    int             numskins;
    uint16_t        *indices;
    maliasvert_t    *verts;
    maliastc_t      *tcoords;
    /*
     * Q2PRO-X AVFX flashlight shadows: when GPU lerp is active, verts /
     * indices are fixed up to VBO offsets after upload.  Keep optional
     * CPU copies for the standalone shadow-caster CPU tess path.
     */
    uint16_t        *cpu_indices;
    maliasvert_t    *cpu_verts;
    maliastc_t      *cpu_tcoords;   /* CPU copy for CPU-tess draws (tcoords are FIXUP'd to VBO offsets) */
#if USE_MD5
    maliasskinname_t *skinnames;
#endif
    image_t         **skins;
} maliasmesh_t;

typedef struct {
    int             width;
    int             height;
    int             origin_x;
    int             origin_y;
    image_t         *image;
} mspriteframe_t;

#if USE_MD5

// the total amount of joints the renderer will bother handling
#define MD5_MAX_JOINTS      256
#define MD5_MAX_JOINTNAME   48
#define MD5_MAX_MESHES      32
#define MD5_MAX_WEIGHTS     8192
#define MD5_MAX_FRAMES      1024

#define MD5_VIS_PART_HEAD   0
#define MD5_VIS_PART_ARMS   1
#define MD5_VIS_PART_TORSO  2
#define MD5_VIS_PART_LEGS   3
#define MD5_VIS_PART_NONE   255

/* Joint */
typedef struct {
    vec4_t pos;
    /* xyz are the three rotation axes. axis[0].w carries the loader's
     * MD5_VIS_PART_* id for GPU part tint; the three w lanes were already
     * std140 padding, so Joint remains exactly 64 bytes. */
    vec4_t axis[3];
} glJoint_t;

typedef struct {
    vec3_t pos;
    float scale;
    quat_t orient;
    vec3_t axis[3];
} md5_joint_t;

/* Vertex */
typedef struct {
    vec3_t normal;

    uint16_t start; /* start weight */
    uint16_t count; /* weight count */
} md5_vertex_t;

/* Weight */
typedef struct {
    vec3_t pos;
    float bias;
} md5_weight_t;

/* Mesh */
typedef struct {
    int num_verts;
    int num_indices;
    int num_weights;

    md5_vertex_t *vertices;
    maliastc_t *tcoords;
    uint16_t *indices;
    md5_weight_t *weights;
    uint8_t *jointnums;

    /* See maliasmesh_t CPU-copy note above. */
    md5_vertex_t *cpu_vertices;
    maliastc_t *cpu_tcoords;   /* CPU copy for CPU-tess draws (tcoords FIXUP'd to VBO offsets) */
    uint16_t *cpu_indices;
    md5_weight_t *cpu_weights;
    uint8_t *cpu_jointnums;
} md5_mesh_t;

/* MD5 model + animation structure */
typedef struct {
    int num_meshes;
    int num_joints;
    int num_frames; // may not match model_t::numframes, but not fatal
    int num_skins;

    md5_mesh_t *meshes;
    md5_joint_t *skeleton_frames; // [num_joints][num_frames]
    uint8_t joint_parts[MD5_MAX_JOINTS];
    image_t **skins;
} md5_model_t;

#endif

typedef struct {
    enum {
        MOD_FREE,
        MOD_ALIAS,
        MOD_SPRITE,
        MOD_EMPTY
    } type;

    char name[MAX_QPATH];
    unsigned registration_sequence;
    memhunk_t hunk;

    int nummeshes;
    int numframes;

    maliasmesh_t *meshes; // MD2 / MD3
#if USE_MD5
    md5_model_t *skeleton; // MD5
#endif
    union {
        maliasframe_t *frames;
        mspriteframe_t *spriteframes;
    };

    GLuint buffers[2];
} model_t;

/* Q2PRO-X 1.6 Player Contact - wound overlays on skeleton-rendered models.
 * The wound must sample the SAME surface the renderer draws: when the
 * rerelease MD5 skeleton replaces the MD2 mesh, MD2 frame positions are a
 * differently-animated hull around the body.  Implemented in mesh.c, which
 * owns the skinning math. */
bool R_AvfxMd5WoundEligible(const model_t *mod);
/* Item animation: model-space bounds of the MD5 replacement at one frame,
 * every vertex skinned with the CPU draw path's math.  False without the CPU
 * copies of the mesh. */
bool R_Md5FrameBounds(const model_t *mod, unsigned frame, vec3_t mins, vec3_t maxs);
bool R_AvfxMd5ResolveWoundAnchor(const model_t *mod, int frame,
                                 const vec3_t local_point, int max_fragments,
                                 r_avfx_mesh_anchor_t *out);
bool R_AvfxMd5SampleWoundTri(const model_t *mod, int mesh_index,
                             int tri, int frame, int oldframe, float backlerp,
                             vec3_t out[3]);

// xyz[3] | color[1]  | st[2]    | lmst[2]
// xyz[3] | unused[1] | color[4]
#define VERTEX_SIZE 8

#define SURF_DRAWMODE_FAN       0
#define SURF_DRAWMODE_TRIANGLES 1

static inline int GL_FaceNumVerts(const mface_t *face)
{
    return face->numverts ? face->numverts : face->numsurfedges;
}

void MOD_FreeUnused(void);
void MOD_FreeAll(void);
void MOD_Init(void);
void MOD_Shutdown(void);

model_t *MOD_ForHandle(qhandle_t h);
qhandle_t R_RegisterModel(const char *name);

/*
 * gl_surf.c
 *
 */
#define LIGHT_STYLE(i) \
    &glr.fd.lightstyles[gl_static.lightstylemap[(i)]]

#define LM_MAX_LIGHTMAPS    128
#define LM_MAX_BLOCK_WIDTH  (1 << 10)

typedef struct lightmap_s {
    uint16_t    mins[2];
    uint16_t    maxs[2];
    byte        *buffer;
} lightmap_t;

typedef struct {
    bool        dirty;
    int         comp, block_size, block_shift;
    float       add, modulate, scale;
    int         nummaps, maxmaps, block_bytes;
    uint16_t    inuse[LM_MAX_BLOCK_WIDTH];
    GLuint      texnums[LM_MAX_LIGHTMAPS];
    lightmap_t  lightmaps[LM_MAX_LIGHTMAPS];
} lightmap_builder_t;

extern lightmap_builder_t lm;

void GL_AdjustColor(vec3_t color);
void GL_PushLights(mface_t *surf);
void GL_UploadLightmaps(void);

void GL_RebuildLighting(void);
void GL_FreeWorld(void);
void GL_LoadWorld(const char *name);

/* Q2PRO-X 1.4 P2G-A S1 — lightweight world-surface rebuild used by
 * sp_geo_deform_apply.  Wraps the internal upload_world_surfaces()
 * path (same one GL_RebuildLighting() uses for fullbright /
 * vertexlight changes).  No-op when no world is loaded. */
void GL_RebuildWorldSurfaces(void);
void GL_AddGeoRoundFaces(void);
bool GL_IsGeoRoundFace(const mface_t *face);

/*
 * gl_state.c
 *
 */
#define GLS_DEFAULT             0ULL

#define GLS_DEPTHMASK_FALSE     BIT_ULL(0)
#define GLS_DEPTHTEST_DISABLE   BIT_ULL(1)
#define GLS_CULL_DISABLE        BIT_ULL(2)
#define GLS_BLEND_BLEND         BIT_ULL(3)
#define GLS_BLEND_ADD           BIT_ULL(4)
#define GLS_BLEND_MODULATE      BIT_ULL(5)
/* Q2PRO-X 2026-05-15 P2A perf — premultiplied-over blend func.  Maps
 * to qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA).  Used by the
 * RF_VIS_FUSED_OVER mesh path to collapse base + additive overlay
 * passes into one mathematically-equivalent pass.  Mutually exclusive
 * with GLS_BLEND_BLEND / GLS_BLEND_ADD via GLS_BLEND_MASK. */
#define GLS_BLEND_PREMULT_OVER  BIT_ULL(43)

#define GLS_ALPHATEST_ENABLE    BIT_ULL(6)
#define GLS_TEXTURE_REPLACE     BIT_ULL(7)
#define GLS_SCROLL_ENABLE       BIT_ULL(8)
#define GLS_LIGHTMAP_ENABLE     BIT_ULL(9)
#define GLS_WARP_ENABLE         BIT_ULL(10)
#define GLS_INTENSITY_ENABLE    BIT_ULL(11)
#define GLS_GLOWMAP_ENABLE      BIT_ULL(12)
#define GLS_CLASSIC_SKY         BIT_ULL(13)
#define GLS_DEFAULT_SKY         BIT_ULL(14)
#define GLS_DEFAULT_FLARE       BIT_ULL(15)

#define GLS_MESH_MD2            BIT_ULL(16)
#define GLS_MESH_MD5            BIT_ULL(17)
#define GLS_MESH_LERP           BIT_ULL(18)
#define GLS_MESH_SHELL          BIT_ULL(19)
#define GLS_MESH_SHADE          BIT_ULL(20)

#define GLS_SHADE_SMOOTH        BIT_ULL(21)
#define GLS_SCROLL_X            BIT_ULL(22)
#define GLS_SCROLL_Y            BIT_ULL(23)
#define GLS_SCROLL_FLIP         BIT_ULL(24)
#define GLS_SCROLL_SLOW         BIT_ULL(25)

#define GLS_FOG_GLOBAL          BIT_ULL(26)
#define GLS_FOG_HEIGHT          BIT_ULL(27)
#define GLS_FOG_SKY             BIT_ULL(28)

#define GLS_BLOOM_GENERATE      BIT_ULL(29)
#define GLS_BLOOM_OUTPUT        BIT_ULL(30)
#define GLS_BLOOM_SHELL         BIT_ULL(31)

#define GLS_BLUR_GAUSS          BIT_ULL(32)
#define GLS_BLUR_BOX            BIT_ULL(33)

/* Q2PRO-X 2026-04-27 perf — Phase 3 of Option O.  Instanced visibility-
 * overlay alias-mesh variant.  When set together with GLS_MESH_MD2,
 * write_mesh_shader emits an instanced variant that consumes per-
 * instance attribute streams (origin / 3-row axis*scale / rgba / alpha
 * / shellscale) so a bucket of overlays sharing the same model + skin +
 * resolved frame indices + exact backlerp + pass type can be rendered
 * in one glDrawElementsInstanced call.  Mutually exclusive with
 * GLS_MESH_SHADE — overlays are flat-coloured, no dotshading. */
#define GLS_MESH_VIS_INSTANCED  BIT_ULL(34)

/* Q2PRO-X 2026-04-30 — Phase 2b2-B: enhanced water shader path.
 * Set on water surfaces (SURF_WARP + name not lava/slime) at map
 * load.  When the bit is in the shader program key, the warp
 * fragment runs an extra mix-with-tint and (later) animated wave /
 * specular / foam passes, all driven by the per-frame
 * u_avfx_water_tint uniform.  Lava / slime keep the stock warp
 * path (no mix, no extra animation). */
#define GLS_AVFX_WATER          BIT_ULL(35)

/* Q2PRO-X 2026-04-30 — Phase 2e-A: weather-driven sky path.
 * Set on SKY surfaces (GLS_SKY_MASK) when AVFX sky is enabled.
 * When the bit is in the shader program key, the sky fragment
 * runs an extra mix-with-tint (darkening / cooling) and
 * procedural cloud-noise overlay, both driven by the per-frame
 * u_avfx_sky_tint and u_avfx_sky_clouds uniforms.  Effective
 * intensity ramps up with weather strength when
 * cl_avfx_sky_auto is on. */
#define GLS_AVFX_SKY            BIT_ULL(36)

/* Q2PRO-X 2026-05-01 — Phase 3e: fake puddle wet specular.
 * Set on AVFX overlay quads of kind PUDDLE when
 * cl_avfx_puddle_specular is enabled.  Shader adds a view-angle
 * driven specular highlight + sky-tint mix on top of the base
 * puddle colour, producing a glossy "wet floor" look without
 * needing a real reflection FBO. */
#define GLS_AVFX_PUDDLE         BIT_ULL(37)

/* Q2PRO-X 2026-05-01 — Phase 3g: AVFX particle silhouette shapes.
 * Set on the AVFX particle batch (sprite_id > 0).  Shader decodes
 * an encoded sprite_id from per-vertex UV offsets and applies a
 * procedural mask (rect / triangle / fragment / etc.) to produce
 * non-round particle silhouettes — used by the ash preset for
 * shape variety.  When an atlas image is loaded the renderer
 * binds it instead and the procedural masks fall through unused. */
#define GLS_AVFX_PARTICLE_SHAPES BIT_ULL(38)

/* Q2PRO-X AVFX Phase A 2026-05-06 — GPU-first snow material.
 * When set, the fragment shader applies snow noise / cold tint /
 * subtle relief illusion / optional glitter on top of the bound
 * snow texture.  Uses uniforms `avfx_snow_params0/1` (see
 * `gls.u_block`) fed by `CL_AVFX_GetSnowGpuParams()`.  Bound only
 * on AVFX snow primitives (per-cell flat overlays + Шапки
 * billboards); never on the BSP world. */
#define GLS_AVFX_SNOW            BIT_ULL(39)

/* Q2PRO-X AVFX Perf P3C 2026-05-10 — instanced volume-snow renderer.
 * When set, the vertex shader expands a unit-quad with per-instance
 * origin / axis_u / axis_v / half_size / rgba pulled from a
 * dynamic VBO; one glDrawElementsInstanced call renders the entire
 * bulk snow population (target ≤4 calls per frame total).  Replaces
 * the legacy V_AddParticle path under
 * `cl_avfx_weather_renderer 2 + active_path=instanced`.  Texture is
 * TEXNUM_PARTICLE so the per-flake silhouette matches the
 * accepted P3B / Native AVFX visual. */
#define GLS_AVFX_SNOW_INSTANCED  BIT_ULL(40)

/* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam bubbles.
 * Vertex shader receives per-instance home / age / phase / omega /
 * radius / drift / scale / alpha / rgb / seed (slots 9..12, shared
 * with GLS_AVFX_SNOW_INSTANCED — never co-bound in a single draw)
 * and reproduces `avfx_foam_compute_kinematics_` verbatim: three-
 * phase orbit→drift blend, Z bob, scale taper, alpha envelope.
 * Builds a world-oriented quad from a seed-derived orthonormal
 * basis matching the legacy `avfx_emit_flake_from_particle_` so
 * the per-bubble silhouette is unchanged from the CPU path.  When
 * `cl_avfx_rain_gpu_debris 0` (default) this bit is never set —
 * the accepted CPU foam pipeline owns the draw. */
#define GLS_AVFX_FOAM_ANIM       BIT_ULL(41)

/* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated puddle-dust.
 * Same per-instance slot range as snow/foam (9..12) — dust and
 * foam never co-bind in a single draw, divisor=1 persistence on
 * slots 9..12 from GL_InitAvfxSnowInstancing applies.  Per-emitter
 * data: pos+t_now / axis_a+drift_radius / axis_b+alpha_peak / seed+sloped+size+count.
 * Vertex shader reads (corner.xy + speck_index) from a STATIC
 * 24-speck mesh on slot 0 and reproduces `avfx_dust_kin_worker`
 * verbatim per (emitter, speck_index): slope or flat drift,
 * alpha envelope, size jitter, 0.4-wu lift along surface normal. */
#define GLS_AVFX_DUST_ANIM       BIT_ULL(42)

/* AVFX Player Flashlight v2 2026-05-24 — marks a common BSP world draw
 * as a flashlight cone receiver.  Set ONLY by the CPU shader-state
 * assembly when the flashlight master is on AND the surface is an
 * ordinary BSP world fragment (no AVFX material / sky / mesh / bloom /
 * blur / postprocess bits — see Codex Q-FL2v2-5 exclusion list).
 * Off-state must not select this variant — that keeps every BSP draw
 * byte-identical to v1 when the flashlight is disabled.
 *
 * Hotfix 2026-05-24: moved from BIT_ULL(43) → BIT_ULL(45) per Codex
 * review (`MD/reports/2026-05/report_chatgpt_2026-05-24_avfx_player_flashlight_v2_world_cone_review_followup.md`)
 * because BIT_ULL(43) is already used by `GLS_BLEND_PREMULT_OVER` —
 * collision risk between premult-over blend state and flashlight world
 * cone variant.  BIT_ULL(44) remains unused. */
#define GLS_AVFX_FLASHLIGHT_WORLD BIT_ULL(45)

/* World appearance (world_style.c): an eligible architectural BSP face draw
 * restyles its base colour and architectural lighting.  Set ONLY by
 * GL_DrawFace through R_WorldStyle_FaceBits while the feature is active and
 * never stored in BSP statebits; absent while it is off or at strength 0, so
 * those draws keep their original programs.  Takes the one free bit, 44. */
#define GLS_WORLD_STYLE          BIT_ULL(44)

/* AVFX Player Flashlight Dynamic GPU Shadows 2026-05-24 — marks an
 * alias / MD5 caster draw that should write into the flashlight depth
 * texture (RGBA8 packed-depth path per Codex Q-FLS1).  Set ONLY by
 * the renderer when dispatching the caster pass; never on regular
 * world/entity draws. */
#define GLS_AVFX_FLASHLIGHT_SHADOW_CASTER BIT_ULL(46)

/* AVFX Volumetric Fog 2026-05-25 hotfix #6 (Codex review-followup Fix 3)
 * — marks a scene draw call whose fragment shader should emit the packed-
 * RGBA8 scene-depth MRT output to `COLOR_ATTACHMENT2` (`o_packed_depth`).
 * Set centrally in `shader_state_bits` when `glr.avfx_volfog_post_alive`
 * is true AND the draw is OPAQUE (no `GLS_DEPTHMASK_FALSE`, no
 * `GLS_BLEND_MASK`).  Acts as a shader permutation bit so the depth
 * pack + write does not appear in the off-state shader binary; restores
 * the "disabled = no meaningful shader cost" guarantee from the TZ
 * Hard Constraints.  Shaders that don't see this bit don't declare
 * `o_packed_depth` and don't compute the pack expression. */
#define GLS_AVFX_VOLFOG_DEPTH_MRT BIT_ULL(47)

/* P1j-D2 F3 2026-05-26 — half-res volumetric-clouds render pass.
 * Fragment shader entry that runs ONLY the cloud raymarch on a
 * full-screen quad and outputs `(cloud_inscatter_rgb, cloud_alpha)`
 * into FBO_VOLCLOUDS (TEXNUM_PP_VOLCLOUDS color attachment).  The
 * GLS_AVFX_SKY composite later samples that texture bilinearly to
 * paint the cloud body over the base sky.  Active only when
 * `glr.avfx_volclouds_post_alive` is true — i.e., volclouds master is
 * on AND `cl_avfx_volclouds_render_scale < 1.0`.  When the flag is
 * false the inline GLS_AVFX_SKY raymarch path is used (accepted
 * P1j-D2 baseline) and this shader is never instantiated. */
#define GLS_AVFX_VOLCLOUDS_PASS BIT_ULL(48)

/* Q2PRO-X 1.4 HDR-4b 2026-06-09 — lightning HDR peak routing for the
 * SHARED GLS_BLOOM_SHELL highlight-bloom write.  GLS_BLOOM_SHELL is set by
 * many unrelated producers (model/powerup shells, vis-tint overlays, AVFX
 * glints, lightning cloud-illum, AND all game beams), so a global
 * `* u_hdr_peaks.z` multiply on that write would scale every one of them.
 * This bit is set ONLY by the AVFX-lightning force-bloom beam batches and
 * the lightning cloud-illum overlay; the fragment shader multiplies the
 * bloom write by u_hdr_peaks.z (gl_hdr_fx_peak_scale) only in the variant
 * that carries this bit, leaving shells / tints / glints / plain beams as
 * the byte-identical `vec4(v_color.rgb, 1.0)`.  Consumes existing UBO data
 * (u_hdr_peaks.z), so it is a shader-key permutation bit but NOT a
 * GLS_UNIFORM_MASK / GLS_BLOOM_MASK member. */
#define GLS_HDR_LIGHTNING_PEAK  BIT_ULL(49)

/* Q2PRO-X 1.4 HDR-6B 2026-06-10 — terminal scRGB encode for draws that hit
 * the DEFAULT framebuffer while the window surface is FP16 (true-HDR mode).
 * Set ONLY by the 2D flush (GL_Flush2D in tess.c — console/menu/HUD/
 * crosshair/text batches) and the polyblend, when gl_static.true_hdr_surface is
 * live.  The fragment tail clamps to 0..1 FIRST (UI must never be
 * HDR-boosted), then applies the sRGB EOTF (UI texels/vertex colors are
 * sRGB-encoded bytes; a linear FP16 backbuffer gets no OS decode, so without
 * linearization mid-tones wash out) and multiplies by the paper-white scale
 * u_hdr_output.y, anchoring UI white exactly at paper white.  The 3D
 * composite does NOT use this bit — its encode is a u_hdr_output.x-gated
 * tail inside GLS_BLOOM_OUTPUT.  In GLS_UNIFORM_MASK (the plain 2D shader
 * has no UBO otherwise) AND GLS_SHADER_MASK; never set on fixed surfaces →
 * the 2D pipeline stays byte-identical when true HDR is off. */
#define GLS_SCRGB_ENCODE        BIT_ULL(50)

/* TZ 2026-06-01 — player part-tint overlay permutation.  Set on the
 * RF_VIS_PART_TINT overlay copy: the fragment classifies head/arms/torso/
 * legs (+ weapon on attached-weapon overlays) from normalized model-local
 * position (or a UV mask, later) and paints the per-part colour.  Bit 51
 * (44 unused, 45..50 are AVFX/HDR; 51+ free). */
#define GLS_MESH_PART_TINT       BIT_ULL(51)

/* TZ 2026-06-19 — optional realistic-water variant.  Set ONLY alongside
 * GLS_AVFX_WATER, and only when `cl_avfx_water_realistic` is on, so the
 * accepted baseline water variant (GLS_AVFX_WATER without this bit) stays
 * byte-identical.  Selects a dedicated shader permutation that layers
 * view-angle fresnel/specular + procedural waves/normals (P1a) on top of the
 * enhanced water path; depth-dependent features (depth colour / refraction /
 * shore foam) come in P1b.  Codex arch sign-off 2026-06-19. */
#define GLS_AVFX_WATER_REALISTIC BIT_ULL(52)

/* TZ 2026-06-20 — AVFX lit particles (Ash / Dust / Mist parity with Snow).
 * Set on the AVFX shaped-particle pass alongside GLS_AVFX_PARTICLE_SHAPES so
 * those non-snow falling particles get the same world-position fragment
 * lighting snow flakes already have: celestial darken/tint + flashlight + local
 * lightning boost + dynamic lights + emissive lift.  Combines cleanly with
 * GLS_AVFX_PARTICLE_SHAPES (shape mask) — when both are set the fragment applies
 * the mask AND the lighting.  Stock Quake particles (sprite_id 0) never get this
 * bit, so they stay byte-identical. */
#define GLS_AVFX_PARTICLE_LIT    BIT_ULL(53)
/* TZ 2026-06-24 Codex hotfix — optional planar model mirror sampling for
 * AVFX puddles.  Kept as a separate shader permutation so the ordinary puddle
 * shader, including the accepted world-only SSR path, does not even declare or
 * bind the model-mirror sampler when model reflections are off. */
#define GLS_AVFX_MODEL_MIRROR    BIT_ULL(54)
/* Q2PRO-X 1.5 WGL SP-Geo hardware tessellation — internal permutation bit for
 * eligible static-world faces drawn as GL_PATCHES through a four-stage
 * VS+TCS+TES+FS Family-A program.  Emitted ONLY when every WGL effective gate
 * is true (desktop GL, QGL_CAP_TESSELLATION, READY patch resources); masked
 * out otherwise so ordinary/EGL keys are byte-identical.  Never stored in a
 * persistent surface's material statebits. */
#define GLS_BSP_TESS             BIT_ULL(55)
/* Internal WGL-only puddle body/ring tile pass.  Non-overlapping occupied
 * screen tiles reconstruct the exact tessellated BSP surface from the immutable
 * packed-depth snapshot; no second GL_PATCHES submission and no independently
 * triangulated CPU fan/ring in the active tessellated-solid path. */
#define GLS_AVFX_PUDDLE_SCREEN   BIT_ULL(56)
/* Simple solid-ground ring tile composite paired with PUDDLE_SCREEN.  SCREEN
 * without this bit is the full puddle-material tile path. */
#define GLS_AVFX_PUDDLE_MASK     BIT_ULL(57)
/* WGL-only GPU-instanced water-contact annuli.  The vertex shader evaluates
 * the canonical tessellated-water wave, replacing the legacy CPU expansion of
 * hundreds of WATER_CONFORM rings while preserving their requested segments. */
#define GLS_AVFX_WATER_RING_INSTANCED BIT_ULL(58)
/* AVFX Mirror Surfaces receiver material (sibling of GLS_AVFX_SNOW): the world
 * VS/TCS/TES stages + a mirror FS drawn over the accepted patch domain, so the
 * visible mirror sits on the exact displaced surface.  Emits v_world_pos in the
 * TES; the FS derives the local normal from screen-space derivatives.  Bit 58 is
 * GLS_AVFX_WATER_RING_INSTANCED, so this must be bit 59. */
#define GLS_AVFX_MIRROR          BIT_ULL(59)
/* Q2PRO-X 1.5 AVFX Surface Materials (M1 Mold): the world/tess/mirror FS samples
 * the face-metadata table + face-id sidecar and blends the shared material
 * evaluator over the unlit base color. Set only on eligible opaque static-world
 * walls/floors when the subsystem is configured + a generation is published; NOT
 * yet in GLS_SHADER_MASK/UNIFORM_MASK (added with the FS handler) so setting the
 * statebit is inert until the evaluator lands. */
#define GLS_AVFX_SURFACE_MATERIALS BIT_ULL(60)
/* Surface-material fragment-program specialization.  These three top bits are
 * shader-cache identity only: 1..6 select one exact family, 7 is the generic
 * multi-family compositor.  They are injected centrally from the published
 * family mask and never stored in BSP statebits or the uniform-presence mask. */
#define GLS_SURFMAT_MODE_SHIFT 61
#define GLS_SURFMAT_MODE_MASK  (BIT_ULL(61) | BIT_ULL(62) | BIT_ULL(63))
/* The three specialization bits are pass-local: Surface Materials and the
 * standalone Volcloud pass are mutually exclusive shader families. */
#define GLS_VOLCLOUD_MODE_SHIFT GLS_SURFMAT_MODE_SHIFT
#define GLS_VOLCLOUD_MODE_MASK  GLS_SURFMAT_MODE_MASK
#define GLS_BLEND_MASK          (GLS_BLEND_BLEND | GLS_BLEND_ADD | GLS_BLEND_MODULATE | GLS_BLEND_PREMULT_OVER)
#define GLS_COMMON_MASK         (GLS_DEPTHMASK_FALSE | GLS_DEPTHTEST_DISABLE | GLS_CULL_DISABLE | GLS_BLEND_MASK)
#define GLS_SKY_MASK            (GLS_CLASSIC_SKY | GLS_DEFAULT_SKY)
#define GLS_FOG_MASK            (GLS_FOG_GLOBAL | GLS_FOG_HEIGHT | GLS_FOG_SKY)
#define GLS_MESH_ANY            (GLS_MESH_MD2 | GLS_MESH_MD5)
#define GLS_MESH_MASK           (GLS_MESH_ANY | GLS_MESH_LERP | GLS_MESH_SHELL | GLS_MESH_SHADE | GLS_MESH_VIS_INSTANCED | GLS_MESH_PART_TINT)
#define GLS_BLOOM_MASK          (GLS_BLOOM_GENERATE | GLS_BLOOM_OUTPUT | GLS_BLOOM_SHELL)
#define GLS_BLUR_MASK           (GLS_BLUR_GAUSS | GLS_BLUR_BOX)
// The two blur bits encode three mutually exclusive filters.
#define GLS_BLUR_ZOOM           (GLS_BLUR_GAUSS | GLS_BLUR_BOX)
#define GLS_SHADER_MASK         (GLS_ALPHATEST_ENABLE | GLS_TEXTURE_REPLACE | GLS_SCROLL_ENABLE | \
                                 GLS_LIGHTMAP_ENABLE | GLS_WARP_ENABLE | GLS_INTENSITY_ENABLE | \
                                 GLS_GLOWMAP_ENABLE | GLS_SKY_MASK | GLS_DEFAULT_FLARE | GLS_MESH_MASK | \
                                 GLS_FOG_MASK | GLS_BLOOM_MASK | GLS_BLUR_MASK | GLS_AVFX_WATER | GLS_AVFX_SKY | \
                                 GLS_AVFX_PUDDLE | GLS_AVFX_PARTICLE_SHAPES | GLS_AVFX_SNOW | \
                                 GLS_AVFX_SNOW_INSTANCED | GLS_AVFX_FOAM_ANIM | GLS_AVFX_DUST_ANIM | \
                                 GLS_AVFX_FLASHLIGHT_WORLD | GLS_AVFX_FLASHLIGHT_SHADOW_CASTER | \
                                 GLS_AVFX_VOLFOG_DEPTH_MRT | GLS_AVFX_VOLCLOUDS_PASS | \
                                 GLS_HDR_LIGHTNING_PEAK | GLS_SCRGB_ENCODE | GLS_AVFX_WATER_REALISTIC | \
                                 GLS_AVFX_PARTICLE_LIT | GLS_AVFX_MODEL_MIRROR | GLS_BSP_TESS | \
                                 GLS_AVFX_PUDDLE_SCREEN | GLS_AVFX_PUDDLE_MASK | \
                                 GLS_AVFX_WATER_RING_INSTANCED | GLS_AVFX_MIRROR | \
                                 GLS_AVFX_SURFACE_MATERIALS | GLS_SURFMAT_MODE_MASK | \
                                 GLS_WORLD_STYLE)
#define GLS_UNIFORM_MASK        (GLS_WARP_ENABLE | GLS_LIGHTMAP_ENABLE | GLS_INTENSITY_ENABLE | \
                                 GLS_SKY_MASK | GLS_FOG_MASK | GLS_BLUR_MASK | GLS_BLOOM_MASK | GLS_AVFX_WATER | GLS_AVFX_SKY | \
                                 GLS_AVFX_PUDDLE | GLS_AVFX_SNOW | GLS_AVFX_SNOW_INSTANCED | \
                                 GLS_AVFX_FLASHLIGHT_WORLD | GLS_AVFX_VOLCLOUDS_PASS | GLS_SCRGB_ENCODE | GLS_AVFX_WATER_REALISTIC | \
                                 GLS_AVFX_PARTICLE_LIT | GLS_AVFX_PARTICLE_SHAPES | GLS_AVFX_MODEL_MIRROR | \
                                 GLS_AVFX_PUDDLE_SCREEN | GLS_AVFX_PUDDLE_MASK | \
                                 GLS_AVFX_WATER_RING_INSTANCED | GLS_AVFX_MIRROR | \
                                 GLS_AVFX_SURFACE_MATERIALS)
#define GLS_SCROLL_MASK         (GLS_SCROLL_ENABLE | GLS_SCROLL_X | GLS_SCROLL_Y | GLS_SCROLL_FLIP | GLS_SCROLL_SLOW)

/* Q2PRO-X 1.5 general WGL BSP tessellation - patch control-vertex attribute
 * locations.  These live in a DEDICATED patch VAO (they never coexist with the
 * ordinary world/model/instanced attribute streams), so the numeric slots are
 * private and cannot collide with VERT_ATTR_* / grass instance slots. */
#define TESS_ATTR_BASE_POS  0    /* vec3 CPU-baked (deformed) world position */
#define TESS_ATTR_TC        1    /* vec2 diffuse texcoord */
#define TESS_ATTR_LMTC      2    /* vec2 lightmap texcoord (GLS_LIGHTMAP_ENABLE) */
#define TESS_ATTR_FACE_NORMAL 3 /* vec3 effective BSP face normal */
#define TESS_ATTR_SHAPE_META  4 /* vec4 x=surface kind, yzw=fixed-edge flags */
#define TESS_ATTR_COLOR       5 /* packed normalized RGBA for transparent water */
#define TESS_ATTR_SURFMAT_FACE_ID 6 /* Q2PRO-X 1.5 AVFX Surface Materials: per-CP
                                     * uint32 face-id, second immutable sidecar owned
                                     * by the patch VAO (divisor 0), set once at patch
                                     * construction; never grows q2px_tess_cp_t. */

typedef enum {
    VERT_ATTR_POS,
    VERT_ATTR_TC,
    VERT_ATTR_LMTC,
    VERT_ATTR_COLOR,
    VERT_ATTR_COUNT,

    // MD2
    VERT_ATTR_MESH_TC = 0,
    VERT_ATTR_MESH_NEW_POS = 1,
    VERT_ATTR_MESH_OLD_POS = 2,

    // MD5
    VERT_ATTR_MESH_NORM = 1,
    VERT_ATTR_MESH_VERT = 2,

    /* Q2PRO-X 2026-04-27 perf — Phase 3 of Option O.  Per-instance
     * attribute slots used only by the GLS_MESH_VIS_INSTANCED shader
     * variant.  Slots start at 4 — past VERT_ATTR_COUNT (4) so they
     * never overlap with regular vertex attribute streams.  GL/ES 3.0
     * guarantees at least 16 attribute locations; the instanced layout
     * needs slots 4..8 (5 slots) which is well under the limit.
     *
     * Divisor-1 enable/disable is owned by GL_RenderVisOverlays in
     * src/refresh/main.c — these slots are NOT touched by the regular
     * shader_array_bits machinery, so they cannot leak divisor=1 into
     * the regular MD2/MD5 mesh paths.
     *
     * v9.1 — alpha is folded into a_inst_rgba.w (per-instance still),
     * shellscale is moved to u_shellscale uniform set per-bucket
     * (within one bucket all overlays share the same shellscale —
     * POWERSUIT_SCALE × cl_vis_items_shell_scale, a single global
     * cvar).  Eliminates two single-component float attributes that
     * were producing the v9 visual regression where the shell pass
     * looked like a flat fill (shellscale read as ~0 instead of 4.0
     * under ANGLE/win32egl). */
    VERT_ATTR_INST_ORIGIN     = 4,
    VERT_ATTR_INST_AXIS_X     = 5,
    VERT_ATTR_INST_AXIS_Y     = 6,
    VERT_ATTR_INST_AXIS_Z     = 7,
    VERT_ATTR_INST_RGBA       = 8,
    VERT_ATTR_INST_FIRST      = VERT_ATTR_INST_ORIGIN,
    VERT_ATTR_INST_LAST       = VERT_ATTR_INST_RGBA,

    /* Q2PRO-X AVFX Perf P3C 2026-05-10 — per-instance attribute slots
     * for the GLS_AVFX_SNOW_INSTANCED bulk-snow renderer.  Slots
     * 9..12 are exclusive to that path and never overlap with the
     * GLS_MESH_VIS_INSTANCED overlay path (which owns 4..8) or
     * regular vertex streams (0..3).  GL/ES 3.0 guarantees ≥16
     * attribute locations; we use 0..12 in the worst case (corner
     * + overlay-instance + snow-instance never bind in the same
     * draw, but the *enums* coexist statically).
     *
     * Layout per snow instance (64 bytes total):
     *   a_inst_snow_origin_size (vec4) = origin.xyz + half_size
     *   a_inst_snow_axis_u      (vec4) = axis_u.xyz + 0
     *   a_inst_snow_axis_v      (vec4) = axis_v.xyz + 0
     *   a_inst_snow_rgba        (vec4) = colour rgba (0..1)
     *
     * Divisor=1 is established once in GL_InitAvfxSnowInstancing
     * and never reset over the GL context lifetime — same pattern
     * the overlay path uses for its slots 4..8 (avoids ANGLE
     * D3D11 input-layout reconfiguration thrash). */
    VERT_ATTR_INST_SNOW_ORIGIN_SIZE = 9,
    VERT_ATTR_INST_SNOW_AXIS_U      = 10,
    VERT_ATTR_INST_SNOW_AXIS_V      = 11,
    VERT_ATTR_INST_SNOW_RGBA        = 12,
    VERT_ATTR_INST_SNOW_FIRST       = VERT_ATTR_INST_SNOW_ORIGIN_SIZE,
    VERT_ATTR_INST_SNOW_LAST        = VERT_ATTR_INST_SNOW_RGBA,

    /* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — per-instance attribute
     * slots for the GLS_AVFX_FOAM_ANIM shader.  Share the same
     * numeric slots as the snow instanced renderer (9..12) — the
     * two never co-bind in a single draw and the persistent
     * divisor=1 already established by GL_InitAvfxSnowInstancing
     * works for foam too.  Attribute *names* differ per shader so
     * the GLSL link layer reads the per-instance vec4s correctly.
     *
     * Layout per foam instance (64 bytes total):
     *   a_inst_foam_home_age      (vec4) = home.xyz + age_seconds
     *   a_inst_foam_phase_orbit   (vec4) = phase + omega + radius + lifetime_inv
     *   a_inst_foam_drift_env     (vec4) = drift_x + drift_y + base_scale + alpha_peak_norm
     *   a_inst_foam_rgba_seed     (vec4) = rgb.xyz + seed_f */
    VERT_ATTR_INST_FOAM_HOME_AGE      = VERT_ATTR_INST_SNOW_ORIGIN_SIZE,
    VERT_ATTR_INST_FOAM_PHASE_ORBIT   = VERT_ATTR_INST_SNOW_AXIS_U,
    VERT_ATTR_INST_FOAM_DRIFT_ENV     = VERT_ATTR_INST_SNOW_AXIS_V,
    VERT_ATTR_INST_FOAM_RGBA_SEED     = VERT_ATTR_INST_SNOW_RGBA,

    /* Q2PRO-X AVFX Perf I8b 2026-05-14 — per-instance attribute slot
     * aliases for the GLS_AVFX_DUST_ANIM shader.  Same numeric slots
     * as snow/foam (9..12); dust and foam never co-bind in a single
     * draw, persistent divisor=1 already applies.
     *
     * Layout per dust emitter instance (64 bytes total):
     *   a_inst_dust_home_t          (vec4) = pos.xyz + t_now
     *   a_inst_dust_axis_a_radius   (vec4) = axis_a.xyz + drift_radius
     *   a_inst_dust_axis_b_alpha    (vec4) = axis_b.xyz + alpha_peak_norm
     *   a_inst_dust_misc            (vec4) = seed_f + sloped + size_mul + count
     *
     * Static per-vertex layout on slot 0 (vec3):
     *   a_pos.xy   = corner offset in (-1, +1)² unit-quad
     *   a_pos.z    = speck_index 0..23 within the emitter's mesh */
    VERT_ATTR_INST_DUST_HOME_T        = VERT_ATTR_INST_SNOW_ORIGIN_SIZE,
    VERT_ATTR_INST_DUST_AXIS_A_RADIUS = VERT_ATTR_INST_SNOW_AXIS_U,
    VERT_ATTR_INST_DUST_AXIS_B_ALPHA  = VERT_ATTR_INST_SNOW_AXIS_V,
    VERT_ATTR_INST_DUST_MISC          = VERT_ATTR_INST_SNOW_RGBA,

    /* Q2PRO-X 1.5 Surface Objects / GRASS 2026-07-11 — five per-instance vec4
     * lanes (80-byte r_avfx_grass_t) for the instanced blade-cluster renderer
     * (src/refresh/avfx_grass.c).  The grass pass owns a DEDICATED VAO (raw
     * named program, like the stars pass), so these locations are isolated in
     * that VAO and never collide with the engine's non-VAO attribute state;
     * slots 9..13 also match the AVFX instanced-attribute naming convention.
     * Per-instance divisor=1 is set once when the grass VAO is configured.
     *   a_l0 (vec4) = origin.xyz + height
     *   a_l1 (vec4) = normal.xyz + width
     *   a_l2 (vec4) = axis_u.xyz + wind_phase
     *   a_l3 (vec4) = light_rgb.xyz + safe cluster radius
     *   a_l4 (vec4) = interact_dir.xy + interact_amount + lod
     * The per-vertex blade attribute (a_blade, vec3) rides slot 0 in the VAO. */
    VERT_ATTR_INST_GRASS_L0 = 9,
    VERT_ATTR_INST_GRASS_L1 = 10,
    VERT_ATTR_INST_GRASS_L2 = 11,
    VERT_ATTR_INST_GRASS_L3 = 12,
    VERT_ATTR_INST_GRASS_L4 = 13,
    VERT_ATTR_INST_GRASS_FIRST = VERT_ATTR_INST_GRASS_L0,
    VERT_ATTR_INST_GRASS_LAST  = VERT_ATTR_INST_GRASS_L4,

    /* Q2PRO-X 1.5 AVFX Surface Materials (Codex 2026-07-22 ruling) — ordinary-world
     * per-vertex uint32 face-id sidecar. Slots 4..13 are ALL taken by the vis
     * (4..8), snow/foam (9..12) and grass (9..13) instanced streams whose divisor-1
     * is set once and must never be toggled per batch (ANGLE/D3D11 layout thrash).
     * So the ordinary face-id gets slot 14 (divisor 0, set once). Requires
     * gl_config.max_vertex_attribs > 14 (fail-closed to original BSP otherwise).
     * Slot 15 stays free. (Patch face-id is TESS_ATTR_SURFMAT_FACE_ID = 6.) */
    VERT_ATTR_SURFMAT_FACE_ID = 14,
} glVertexAttr_t;

typedef enum {
    GLA_NONE        = 0,
    GLA_VERTEX      = BIT(VERT_ATTR_POS),
    GLA_TC          = BIT(VERT_ATTR_TC),
    GLA_LMTC        = BIT(VERT_ATTR_LMTC),
    GLA_COLOR       = BIT(VERT_ATTR_COLOR),
    GLA_MESH_STATIC = MASK(2),
    GLA_MESH_LERP   = MASK(3),
} glArrayBits_t;

typedef enum {
    VA_NONE,

    VA_SPRITE,
    VA_EFFECT,
    VA_NULLMODEL,
    VA_OCCLUDE,
    VA_POSTPROCESS,
    VA_MESH_SHADE,
    VA_MESH_FLAT,
    VA_2D,
    VA_3D,
    VA_3D_DYNAMIC,

    VA_TOTAL
} glVertexArray_t;

typedef enum {
    TMU_TEXTURE,
    TMU_LIGHTMAP,
    TMU_GLOWMAP,

    // MD5
    TMU_SKEL_WEIGHTS = 4,
    TMU_SKEL_JOINTNUMS,

    /* AVFX Player Flashlight Dynamic GPU Shadows 2026-05-24 (Codex Q-FLS4).
     * Dedicated TMU slot for the flashlight shadow map; only bound when
     * the world-cone branch is active AND shadows are active.  Keep it
     * outside the legacy BSP texture/lightmap/glowmap trio and outside
     * the MD5 fallback texture-buffer units, because GL_BindTexture()
     * indexes gls.texnums[] by this enum value. */
    TMU_AVFX_FLASHLIGHT_SHADOWMAP,

    /* AVFX Volumetric Fog 2026-05-25 (Codex Q-A2 binding).  Dedicated
     * TMU slot for the sampleable scene-depth texture (TEXNUM_PP_DEPTH)
     * used by the volfog raymarch branch inside GLS_BLOOM_OUTPUT.
     * Only bound when PP_VOLFOG is active. */
    TMU_AVFX_VOLFOG_DEPTH,

    /* P1j-D2 F3 2026-05-26 — half-res volcloud color texture.  Bound
     * when `glr.avfx_volclouds_post_alive` is true so the GLS_AVFX_SKY
     * composite samples the half-res cloud render from
     * TEXNUM_PP_VOLCLOUDS bilinear-filtered.  Off-state: not bound,
     * sky shader keeps its inline raymarch path. */
    TMU_AVFX_VOLCLOUDS,

    /* Dedicated AVFX sky texture slot.  Originally allocated for an
     * equirectangular real-star atlas; that runtime path was rejected
     * during P1j-B4.1, and the stable slot is now reused by the real
     * moon albedo map sampled by GLS_AVFX_SKY.  Keeping the existing
     * index avoids renumbering later TMUs. */
    TMU_AVFX_SKY_RESERVED_0,

    /* Star overlay texture sampled by GLS_BLOOM_OUTPUT after the God Rays
     * radial source pass.  Separate from TMU_AVFX_SKY_RESERVED_0 because the
     * moon/water helpers reuse that slot inside sky/water programs. */
    TMU_AVFX_STARS_OVERLAY,
    TMU_AVFX_STARS_RAYS,

    /* D4-A.Perf-1 2026-06-06 — dedicated TMUs for the two tileable 3D cloud
     * noise textures (GL_TEXTURE_3D, GL_REPEAT) that replace per-pixel hash
     * FBM in the cloud raymarch.  Bound via GL_ActiveTexture + qglBindTexture
     * (GL_TEXTURE_3D) like the skeletal TEXTURE_BUFFER units; the 2D binding
     * cache (gls.texnums) is not used for these. */
    TMU_AVFX_CLOUD_SHAPE,
    TMU_AVFX_CLOUD_DETAIL,

    /* TZ 2026-06-24 — selectable AVFX water / puddle surface-style tiles.
     * Dedicated 2D slots so the water and puddle style textures can both be
     * bound once per 3D frame (R_AvfxBindSurfaceStyleTextures) without racing
     * the foam/moon reuse of TMU_AVFX_SKY_RESERVED_0.  Sampled only when the
     * matching style index in u_avfx_surface_style is > 0. */
    TMU_AVFX_WATER_STYLE,
    TMU_AVFX_PUDDLE_STYLE,

    /* TZ 2026-06-24 — scene-color reflection snapshot (TEXNUM_PP_REFLECT_COLOR),
     * sampled by the water/puddle SSR pass.  Depth reuses TMU_AVFX_VOLFOG_DEPTH
     * (TEXNUM_PP_WATER_DEPTH). */
    TMU_AVFX_REFLECT_COLOR,
    /* Dedicated reflection packed-depth snapshot (world/BSP only, no alias models). */
    TMU_AVFX_REFLECT_DEPTH,
    /* TZ 2026-06-24 (Codex phase 2) — planar model reflection (TEXNUM_PP_MODEL_MIRROR). */
    TMU_AVFX_MODEL_MIRROR,

    /* TZ 2026-07-06 — dedicated 2D slot for the real Earth albedo map sampled by
     * GLS_AVFX_SKY. Separate from TMU_AVFX_SKY_RESERVED_0 (Moon/foam) so Earth and
     * Moon can render simultaneously. Appended at the end so no TMU renumbers. */
    TMU_AVFX_EARTH,
    /* TZ 2026-07-09 — dedicated Moon albedo slot for water/puddle surface
     * reflection shaders. The historical reserved slot is shared with water foam,
     * so surface programs need their own moon sampler to avoid a texture race. */
    TMU_AVFX_MOON,
    /* Codex 2026-07-10 — per-receiver BSP visibility mask atlas (DIM x DIM*N RGB8)
     * sampled by the planet-reflection composite so a wall hides only the occluded
     * part of a puddle/water face, not the whole receiver. */
    TMU_AVFX_PLANET_MASK,

    /* WGL tessellated-puddle screen tiles sample the original soft particle
     * footprint while TMU_TEXTURE is bound to white for the one-shot material
     * resolve.  Dedicated so model-reflection and surface-style samplers remain
     * untouched. */
    TMU_AVFX_PUDDLE_SHAPE,

    /* TZ 2026-07-15 (AVFX Black Hole) — the finished bounded direction-space
     * field.  RESOLVED carries the lensed deep background + black-hole emission
     * with analytic patch coverage in alpha and is sampled by the main sky, the
     * wet-reflection composite and (through the sky) the mirror capture;
     * EMISSION carries the emissive term alone so bloom / optional god rays take
     * the object's own light without blooming the background stars.  Dedicated
     * units: the field outlives individual passes and must not fight the sky,
     * body, surface-style or planet-mask samplers for a slot. */
    TMU_AVFX_BH_RESOLVED,
    TMU_AVFX_BH_EMISSION,
    /* The field METADATA (lens offset, background transmittance, shadow cover).
     * The main sky consumes this rather than the resolved patch: it owns its own
     * background, so it bends/attenuates/adds IN PLACE instead of replacing —
     * which is what keeps the patch from reading as a rectangle (TZ 3.3). */
    TMU_AVFX_BH_FIELD,
    /* Scratch unit for the module's own glTexImage2D allocations. */
    TMU_AVFX_BH_SCRATCH,
    /* Package-2 ingestion particles in camera-independent direction space;
     * sampled only by puddle/BSP-water reflected-ray composites.  ONE unit carries
     * the body-indexed packed atlas (Moon/Earth/Sun tiles); the wet composite gates
     * each source by its own BSP line-of-sight (Moon vis.y, Earth vis.x, Sun vis.z).
     * No dedicated per-body unit (dispatch §8). */
    TMU_AVFX_BH_CONSUMPTION,

    MAX_TMUS,
} glTmu_t;

/* Q2PRO-X 1.5 AVFX Surface Materials — the material draw reuses TMUs that are
 * inert during BSP world surfaces (slot 3 is the historical gap; 4/5 are the
 * MD5-skeletal buffer units, never bound for world geometry).  Shared here so
 * both the refresh module and the shader generator agree on the units. */
#define SURFMAT_TMU_ALBEDO      3
#define SURFMAT_TMU_NORMAL      TMU_SKEL_WEIGHTS    /* 4 */
#define SURFMAT_TMU_METADATA    TMU_SKEL_JOINTNUMS  /* 5 */
#define SURFMAT_TMU_ENVIRONMENT TMU_AVFX_VOLCLOUDS  /* 8, sky/post mutually exclusive */
void R_BloomCategoriesInit(void);
void R_BloomSetup3D(void);
float R_BloomCategoryGain(bloom_category_t category);
bool R_BloomCategoriesAny(void);
float R_BloomSource(float gain);
float R_BloomEntityGain(const entity_t *ent);
bloom_category_t R_BloomSurfaceCategory(const mface_t *face, bool to_lava);
float R_BloomSurfaceGain(const mface_t *face, bool to_lava);
void R_AvfxEnvironment_Reset(void);
void R_AvfxEnvironment_Bind(void);
void R_AvfxEnvironment_Info(void);

/* Drawing's derived page atlas: PASS-LOCAL aliases, deliberately NOT a new
 * entry at the end of glTmu_t (Codex ruling 2026-08-03, Q2).  A high global
 * index measured on today's two devices is not a portable contract — the base
 * fragment-unit limit can be lower than MAX_TMUS — so the atlas borrows a unit
 * that is provably free inside each program it is bound for:
 *
 *   world (flat + tessellated)  unit 7, TMU_AVFX_VOLFOG_DEPTH.  The world
 *       program can own the flashlight sampler on unit 6, which is why the
 *       original TMU 6 expectation was wrong; unit 7 is only WRITTEN as an
 *       extra MRT output here and its sampler lives in the mutually exclusive
 *       GLS_BLOOM_OUTPUT postprocess.
 *   mirror receiver (flat + tess)  unit 3.  The receiver never links the
 *       ordinary Surface Materials albedo array, and its metadata already moved
 *       to TMU_LIGHTMAP, so its local unit 3 is free.
 *
 * One atlas texture object, bound into the right alias at the matching draw
 * seam — never a second atlas and never a global bind that could clobber a
 * neighbouring pass. */
#define SURFMAT_TMU_DRAWING_WORLD   TMU_AVFX_VOLFOG_DEPTH   /* 7 */
#define SURFMAT_TMU_DRAWING_MIRROR  SURFMAT_TMU_ALBEDO      /* 3 */

typedef enum {
    GLB_VBO,
    GLB_EBO,
    GLB_UBO,

    GLB_COUNT
} glBufferBinding_t;

enum { UBO_UNIFORMS, UBO_SKELETON, UBO_WORLD_STYLE };
enum {
    SSBO_WEIGHTS,
    SSBO_JOINTNUMS,
    /* P1j-B4.1 Stage 2 2026-05-30 — real catalog point-star table.
     * Holds up to 1625 records of `{vec4 dir_mag, vec4 color}` packed
     * `std430`.  Allocated once at boot from
     * `q2prox_star_catalog_real.h` (B4.0-generated, 1625 anchors at
     * Vmag <= 5.0), bound when `cl_avfx_stars_real_catalog` is on.
     * Bind helper: `R_AvfxRealStars_BindSSBO()` in `main.c`. */
    SSBO_AVFX_REAL_STARS,
    /* P1j-B4.1 Stage 3 2026-05-30 — real constellation line segments.
     * Holds up to 1024 records of `{vec4 a_dir, vec4 b_dir}` packed
     * `std430`.  Allocated once at boot from
     * `q2prox_constellation_lines_real.h` (B4.0-generated, 674
     * segments / 88 Western constellations, with the 13 TZ-required
     * "major" constellations at indices [0, MAJOR_COUNT) so mode 1
     * caps at MAJOR_COUNT without filtering).  Bound when
     * `cl_avfx_constellations_real` is on AND mode != 0. */
    SSBO_AVFX_REAL_LINES,
    /* WGL tessellated puddle screen descriptors (16 vec4 rows/overlay). */
    SSBO_AVFX_PUDDLE_SCREEN,
    /* Per-batch tile headers, descriptor indices and occupied-tile list. */
    SSBO_AVFX_PUDDLE_TILES,
};

typedef struct {
    vec4_t      oldscale;
    vec4_t      newscale;
    vec4_t      translate;
    vec4_t      shadedir;
    vec4_t      color;
    vec4_t      item_nscale;    // Item animation normal correction (w = active)
    GLfloat     pad_1;
    GLfloat     pad_2;
    GLfloat     pad_3;
    GLuint      weight_ofs;
    GLuint      jointnum_ofs;
    GLfloat     shellscale;
    GLfloat     backlerp;
    GLfloat     frontlerp;
} glMeshBlock_t;

typedef struct {
    mat4_t      m_vp;
    mat4_t      m_model;
    union {
        mat4_t          m_sky[2];
        glMeshBlock_t   mesh;
    };
    /* TZ 2026-06-01 — player part-tint (GLS_MESH_PART_TINT).  In the SHARED
     * trailing section, NOT glMeshBlock_t (which is unioned with m_sky[2] at
     * a fixed 128 B — growing it would shift these offsets for sky shaders).
     * All vec4 -> std140 alignment-safe.  Colours resolved CPU-side
     * (base x value x brightness; .w = part enable).  Bounds normalise model-
     * local position to 0..1 in the vertex shader. */
    vec4_t      part_color[5];   // head, arms, torso, legs, weapon (rgb, .w=enable)
    vec4_t      part_bounds_min; // model-local mins.xyz (.w pad)
    vec4_t      part_bounds_inv; // 1/extent.xyz (.w pad)
    vec4_t      part_class;      // legs_end, head_start, softness, arms_side
    vec4_t      part_class2;     // arms_z_min, arms_z_max, arms_softness, fullbright
    vec4_t      part_misc;       // overlay_alpha, mask_mode, debug, pad
    vec4_t      bloom_source;    // draw source gain, Sun, stars, black hole
    vec4_t      vis_bloom;       // enabled, authored gain, additive companion, material (-1 parts/0 normal/1 player tint); draw-local
    /* TZ 2026-06-11 — post-process effects (shared trailing UBO section). */
    vec4_t      postfx_a;        // enable*mode, strength, mix, pixel_virtual_y
    vec4_t      postfx_pixel;    // grid, levels, flags(palette bit0|filter bit1), dither
    vec4_t      postfx_crt;      // scanlines, mask, vignette, chroma
    vec4_t      postfx_crt2;     // curvature, flicker, display_gamma, pad
    vec4_t      postfx_film;     // grain, vignette, chroma, dirt
    vec4_t      postfx_vhs;      // noise, chroma_bleed, jitter, tracking
    GLfloat     time;
    GLfloat     modulate;
    GLfloat     add;
    GLfloat     intensity;
    GLfloat     intensity2;
    GLfloat     fog_sky_factor;
    vec2_t      w_amp;
    vec2_t      w_phase;
    vec2_t      scroll;
    vec4_t      fog_color;
    vec4_t      heightfog_start;
    vec4_t      heightfog_end;
    GLfloat     heightfog_density;
    GLfloat     heightfog_falloff;
    // Postprocess parameters (used only in GLS_BLOOM_OUTPUT composite pass).
    GLfloat     pp_bloom_strength;
    GLfloat     pp_sharpen;
    vec4_t      vieworg;
    // Color grading: [contrast, vibrance, temperature, lift]
    vec4_t      pp_grading;
    GLfloat     pp_bloom_threshold;
    /* Q2PRO-X 1.4 HDR-1 — tone-map composite params (GLS_BLOOM_OUTPUT pass).
     * Repurposed from former std140 padding, so the block layout/size is
     * unchanged.  hdr_enable: 0/1 gate (0 => composite byte-identical to the
     * accepted LDR baseline); hdr_exposure: linear multiplier exp2(EV);
     * hdr_tonemap: 0 linear/clamp, 1 Reinhard, 2 ACES (Narkowicz), 3 Uncharted2
     * (Hable).  Modes 1/2/3 are anchored so the scene value W maps to display
     * white (1.0); W is the white point packed in hdr_peaks.w (see below).  At
     * the factory nits default W=1, reproducing the original 1.0->1.0 anchor. */
    GLfloat     hdr_enable;
    GLfloat     hdr_exposure;
    GLfloat     hdr_tonemap;
    /* Q2PRO-X Phase 2b2-B — enhanced water shader.
     *   .rgb = tint colour for the GLS_AVFX_WATER shader path
     *   .a   = blend factor (0..1) — 0 = no tint, 1 = full
     *
     * Set per-frame from cl_avfx_water + cl_avfx_water_color +
     * cl_avfx_water_strength so the user can dial water hue live
     * via the menu without a vid_restart. */
    vec4_t      avfx_water_tint;
    /* Q2PRO-X Phase 2b2-C — water animation / highlights.
     *   .x = ripple amplitude boost (0 = stock w_amp, 3 = strong)
     *   .y = specular highlight intensity (0..1)
     *   .z = foam intensity (0..1; gated by cl_avfx_water_foam)
     *   .w = quality tier (0=low / 1=normal / 2=high) — controls
     *        wave-octave count and specular sample richness */
    vec4_t      avfx_water_params;
    /* Q2PRO-X Phase 2e-A — weather-driven sky tint.
     *   .rgb = tint colour the sky is mixed toward (typically a
     *          cool dark blue-grey for storms)
     *   .a   = blend strength (0 = no tint, 1 = full) */
    vec4_t      avfx_sky_tint;
    /* Q2PRO-X Phase 2e-A — sky cloud overlay parameters.
     *   .x = cloud overlay intensity (0..1; 0 = no clouds)
     *   .y = cloud drift / noise speed multiplier
     *   .z = cloud density bias (-0.3..+0.3)
     *   .w = lightning flash intensity (0..~0.6) — drives a
     *        bright cloud illumination during the active flash
     *        window so clouds light up like real thunderstorms. */
    vec4_t      avfx_sky_clouds;
    /* Q2PRO-X Phase 2e-B — volumetric fog around / below the
     * cloud layer.  Shader applies fog as a horizon-weighted
     * gradient (strongest near v_dir.z=0, fades to zenith).
     *   .rgb = fog colour
     *   .a   = fog opacity multiplier (0 = off) */
    vec4_t      avfx_sky_fog;
    /* P1i-H1 2026-05-22 — broad sky-flash (sheet lightning) per
     * TZ `tz_2026-05-22_avfx_lightning_sky_flash.md` (Codex Q4
     * binding).  Shader applies on `GLS_AVFX_SKY` pixels only:
     * cloud overlay active → reveal / brighten cloud body via
     * the same `u_avfx_sky_clouds.w` legacy slot (kept in sync
     * for compatibility); cloud overlay off but AVFX sky on →
     * subtler broad sky-pixel brightening.
     *   .x = flash scalar 0..1 after intensity * realistic /
     *        legacy envelope and clamp (also mirrored into
     *        avfx_sky_clouds.w for the existing cloud body /
     *        fog mix paths)
     *   .y = coverage 0.25..4.00 — spatial spread of the flash
     *        across the sky/cloud body (broader/narrower light)
     *   .z = tint 0.00..1.00 — color bias from cool white-blue
     *        (0.0) toward violet-blue (1.0)
     *   .w = reserved (1.0 when sky flash effective, 0.0 when
     *        suppressed — diagnostic / debug). */
    vec4_t      avfx_sky_flash;
    /* P1j-A 2026-05-22 — AVFX celestial sun + moon uniforms.
     * Filled per-frame by `CL_AVFX_GetCelestial()` in `src/client/
     * avfx.c`.  Drives sky-shader disk rendering on `GLS_AVFX_SKY`
     * pixels (extends existing sky fragment shader; no new draw
     * pass for P1j-A).  All zeros when `cl_avfx 0` or both bodies
     * off — shader disk pass becomes a no-op.
     *   avfx_sun_dir.xyz   = unit world/sky direction vector to sun
     *   avfx_sun_dir.w     = angular size multiplier
     *   avfx_sun_color.rgb = sun tint color (warm by default)
     *   avfx_sun_color.a   = final brightness (horizon × bright ×
     *                        cloud_T); 0 = no-op
     *   avfx_sun_halo.x    = local sun halo radius multiplier 0..4
     *   avfx_sun_halo.y    = local sun halo brightness multiplier 0..5
     *   avfx_sun_halo.z    = local sun halo opacity multiplier 0..1
     *   avfx_sun_halo.w    = reserved
     *   avfx_moon_dir.xyz  = unit sky-direction vector to moon
     *   avfx_moon_dir.w    = angular size multiplier
     *   avfx_moon_phase.x  = moon phase 0..1 (0=new, 1=full)
     *   avfx_moon_phase.y  = final brightness (horizon × brightness;
     *                        phase is a shader terminator mask); 0 = no-op
     *   avfx_moon_phase.z  = moon sky-brightness scalar; controls how
     *                        strongly the moon lifts the surrounding sky
     *                        / local halo without changing the disk
     *   avfx_moon_phase.w  = dark-side disk visibility 0..1; 0 removes
     *                        the unlit half and its star mask, non-zero
     *                        keeps the visible dark body star-occluding
     *   avfx_moon_halo.x   = local moon halo radius multiplier 0..4
     *   avfx_moon_halo.y   = local moon halo brightness multiplier 0..5
     *   avfx_moon_halo.z   = local moon halo opacity multiplier 0..1
     *   avfx_moon_halo.w   = phase-shape mask toggle.
     *   avfx_moon_color.rgb = user moon tint (cl_avfx_moon_color_r/g/b),
     *                         default 0.78/0.86/1.00 = shader-identity.
     *   avfx_moon_color.a   = 1.0 reserved.
     *   avfx_moon_detail.x  = phase-edge ray fringe toggle, 0 = tight clean
     *                         lit edge, 1 = textured fringe.
     *   avfx_moon_detail.y  = optional edge smoothing inset, 0..0.30 radius
     *                         fraction; 0 = no smoothing. */
    vec4_t      avfx_sun_dir;
    vec4_t      avfx_sun_color;
    vec4_t      avfx_sun_halo;
    vec4_t      avfx_moon_dir;
    vec4_t      avfx_moon_phase;
    vec4_t      avfx_moon_halo;
    vec4_t      avfx_moon_color;
    vec4_t      avfx_moon_detail;
    /* TZ 2026-07-06 — Earth celestial body (mirrors moon packing) + Moon/Earth
     * body-surface rotation. Kept in std140 lockstep with the GLSL Uniforms block.
     *   avfx_earth_dir.xyz   = unit sky-direction to earth, .w = angular size mult
     *   avfx_earth_phase.x   = phase 0..1, .y = final brightness, .z = sky-brightness
     *                          scalar, .w = dark-side disk visibility 0..1
     *   avfx_earth_halo.x    = halo radius mult, .y = brightness mult, .z = opacity
     *                          mult, .w = phase-shape mask toggle
     *   avfx_earth_color.rgb = user earth tint, .w = cloud occlusion strength 0..1
     *   avfx_earth_detail.x  = edge smoothing inset 0..0.30, .y = earth enabled 0/1,
     *                          .zw = reserved
     *   avfx_{moon,earth}_rotation.xyz = body yaw/pitch/roll in radians, .w reserved */
    vec4_t      avfx_earth_dir;
    vec4_t      avfx_earth_phase;
    vec4_t      avfx_earth_halo;
    vec4_t      avfx_earth_color;
    vec4_t      avfx_earth_detail;
    vec4_t      avfx_moon_rotation;
    vec4_t      avfx_earth_rotation;
    /* TZ 2026-06-24 — AVFX surface-style selection.
     *   avfx_surface_style.x = BSP water style index (0 = Standard/no-op, 1..12)
     *   avfx_surface_style.y = AVFX puddle style index (0 = Standard/no-op, 1..12)
     *   .z = water motion disturbance (rain), .w = puddle motion disturbance.
     *   0 in x/y makes that branch's style sampling a no-op. */
    vec4_t      avfx_surface_style;
    /* TZ 2026-06-24 — style MOTION SPEED multipliers.
     *   .x = BSP water speed x (0.1..10, default 1), .y = puddle speed x.  .zw 0. */
    vec4_t      avfx_surface_style2;
    /* TZ 2026-06-24 — scene reflection (SSR) state.
     *   .x = puddle scene-reflection strength (0 = off/no-op),
     *   .y = water scene-reflection strength (0 = off/no-op),
     *   .z = snapshot valid (1 when the color+depth snapshot is bound this frame),
     *   .w = quality (0..3). */
    vec4_t      avfx_scene_reflect;
    /* TZ 2026-06-24 (Codex phase 2) — planar MODEL reflection state.
     *   .x = model-reflection strength (0 = off/no-op),
     *   .y = mirror texture valid (1 when the model-mirror pass ran this frame),
     *   .z = 1/scene_width, .w = 1/scene_height (screen UV from gl_FragCoord). */
    vec4_t      avfx_model_reflect;
    /* Bugs/89 retired path — the experimental Earth/Moon reflection gate is kept
     * in the UBO for layout/source compatibility, but shader_setup_3d keeps it
     * neutral. Fullscreen/decal and material-ray variants are both rejected until
     * a real occlusion-capable implementation exists.
     *   .xyzw = forced 0 / reserved */
    vec4_t      avfx_celestial_reflect;
    /* TZ 2026-06-24 (Codex local-footprint fix) — selected puddle gate for the
     * single planar model-mirror pass.  The pass is intentionally valid only for
     * this footprint; otherwise one screen-space mirror buffer leaks models into
     * unrelated puddles/water at other heights.
     *   puddle0.xyz = origin, .w = +U extent + shader margin
     *   puddle1.xyz = axis_u, .w = -U extent + shader margin
     *   puddle2.xyz = axis_v, .w = +V extent + shader margin
     *   puddle3.xyz = normal, .w = -V extent + shader margin */
    vec4_t      avfx_model_reflect_puddle0;
    vec4_t      avfx_model_reflect_puddle1;
    vec4_t      avfx_model_reflect_puddle2;
    vec4_t      avfx_model_reflect_puddle3;
    /* P1j-A hotfix 2026-05-23 — view-ray sky-sphere support for
     * celestial disks.  Classic Q2 skies are finite BSP sky polygons,
     * not a dome; drawing the sun by dot(v_dir,sun_dir) makes noon crawl
     * along side sky walls, while a pure screen sprite follows the mouse.
     * The shader reconstructs a world ray for each sky pixel from the
     * current view axes/FOV and compares it to the global sun/moon
     * direction, still masked by GLS_AVFX_SKY pixels only.
     *   avfx_celestial_screen.x = viewplane half-width scale tan(fov_x/2)
     *   avfx_celestial_screen.y = viewplane half-height scale tan(fov_y/2)
     *   avfx_celestial_screen.z = sun cloud occlusion strength 0..1
     *   avfx_celestial_screen.w = moon cloud occlusion strength 0..1 */
    vec4_t      avfx_celestial_screen;
    /* TZ 2026-07-15 (AVFX Black Hole) — the bounded direction-space field's
     * projection frame.  Every consumer (main sky, dedicated stars pass, wet
     * composite and, through the sky, the mirror capture) maps its own
     * world/sky ray into the finished patch with the SAME gnomonic contract:
     *
     *     w  = dot(R, avfx_bh_dir.xyz);          // reject if w <= avfx_bh_bu.w
     *     q  = vec2(dot(R, avfx_bh_bu.xyz), dot(R, avfx_bh_bv.xyz)) / w;
     *     theta = atan(length(q_perp), dot(R, dir));   // avfx_bh_dir.w = theta_p, RADIANS
 *     uv    = normalize(q_perp) * theta / avfx_bh_dir.w * 0.5 + 0.5;
     *
     * Exact, seam-free and camera-independent in both directions, so there is
     * no six-face adapter and no face seam anywhere in the feature.
     *   avfx_bh_dir.xyz = unit sky direction, .w = tan(patch half-angle)
     *   avfx_bh_bu.xyz  = tangent basis U,   .w = cos(guard cone)
     *   avfx_bh_bv.xyz  = tangent basis V,   .w = 1 when a finished field exists
     *                     (0 disables every consumer branch, and is what the
     *                      staging draw sets to break render-to-sampler
     *                      feedback while the field is being generated)
     *   avfx_bh_post    = x cloud occlusion, y emissive peak, z bloom strength,
     *                     w god-rays strength (z/w are 0 when their toggle is
     *                     off, so a disabled source leaves no emission behind).
     *                     The artistic `brightness` is deliberately absent: it is
     *                     consumed once when the field's emission is generated,
     *                     so no consumer can re-apply it and double-scale. */
    vec4_t      avfx_bh_dir;
    vec4_t      avfx_bh_bu;
    vec4_t      avfx_bh_bv;
    vec4_t      avfx_bh_post;
    /* TZ 2026-07-15 — the black hole's OWN projected screen anchor, for its
     * optional god rays.  The accepted god-rays effect is a radial blur centred
     * on the SUN; black-hole rays are a SECOND accumulator centred here instead,
     * sourcing the field's EMISSION attachment so they cannot smear the
     * background stars into streaks.  The event horizon is never used to cut the
     * accepted sun-anchored cloth field.
     *   .xy = screen uv, .z = 1 when the object is in front of the camera,
     *   .w  = god-rays strength (0 = the whole branch collapses) */
    vec4_t      avfx_bh_screen;
    /* .x/.y = active viewport origin in GL pixel coordinates used by
     * gl_FragCoord, .z/.w = 1 / viewport width/height. */
    vec4_t      avfx_celestial_viewport;
    vec4_t      avfx_celestial_forward;
    vec4_t      avfx_celestial_left;
    vec4_t      avfx_celestial_up;
    /* P1j-B 2026-05-23 — Raster Celestial Lighting Physics.
     *   avfx_celestial_world.rgb = world-surface lightmap multiplier
     *                              (identity (1,1,1) when off, so the
     *                              world fragment shader's branchless
     *                              multiply is a no-op);
     *   avfx_celestial_world.a   = strength flag 0/1 for diagnostics. */
    vec4_t      avfx_celestial_world;
    /* P1j-B 2026-05-23 — opt-in procedural sky multiplier (separate
     * from `avfx_celestial_world` because the sky needs an aggressive
     * curve that can bottom near zero at night, while the world layer
     * must stay playable).
     *   avfx_celestial_sky.rgb = sky-pixel multiplier; (1,1,1) when
     *                            `cl_avfx_sky_procedural_brightness` is 0.
     *   avfx_celestial_sky.a   = 0 when disabled, 1 when active. */
    vec4_t      avfx_celestial_sky;
    /* P1j-C 2026-05-23 — God Rays / Sun Shafts.  Two vec4 packed
     * params consumed by the GLS_BLOOM_OUTPUT composite shader's
     * additive radial-blur block.  All zero when off — radial loop
     * branch is `samples > 0` so disabled cost is one extra `if`. */
    vec4_t      avfx_godrays_p0;       /* (sun_screen.x, sun_screen.y, density, weight) */
    vec4_t      avfx_godrays_p1;       /* (decay, exposure, intensity_smooth, samples_f) */
    vec4_t      avfx_godrays_p2;       /* D4-D cloud sunbeams: (beams_intensity[0=off], gap_power, presence, softness) */
    vec4_t      avfx_volclouds_sunbeams_p0; /* D4-D-SKY in-sky shafts: (strength[0=off], gap_power, presence, softness) */
    vec4_t      avfx_volclouds_sunbeams_p1; /* D4-D-SKY: (hg_g, air_haze, lane_contrast, reserved) */
    /* TZ 2026-06-20 (Codex) — God Rays VIEW-STABLE base sky/atmosphere brightness.
     * Decoupled from screen_t/front_t/in_frustum so the sky/cloud illumination no
     * longer behaves like a camera-dependent global dimmer; the screen-space
     * radial blur stays only as a near-sun shaft accent (demoted by accent_mul). */
    vec4_t      avfx_godrays_sky_p0;   /* (base_sky_strength[0=off], radial_accent_mul, phase_floor, stars_overlay_active) */
    vec4_t      avfx_godrays_sky_p1;   /* (air_haze, sun_phase_g, max_add, stars_rays_active) */
    /* P1j-D1 2026-05-25 — AVFX volumetric fog / mist params for the
     * raymarch block inside GLS_BLOOM_OUTPUT.  All zero when fog is
     * disabled (in particular `volfog_p0.x == 0` collapses the entire
     * branch to a single `if` check).
     *
     *   p0      = (master_alpha, density, opacity, extinction)
     *   p1      = (view_distance, start_distance, near_fade, steps)
     *   p2      = (base_height, height_thickness, falloff, ground_hug)
     *   p3      = (noise_amt, noise_scale, patchiness, anisotropy)
     *   p4      = (wind_dir_x, wind_dir_y, evolution_time, wind_speed)
     *   color   = (r, g, b, lightning_clamp)
     *   scatter = (sun_on, moon_on, lightning_on, flashlight_on)   [each 0/1]
     *   camera  = (cam_world_x, cam_world_y, cam_world_z, debug_mode_int_as_float)
     *   proj    = (znear, zfar, horizon_haze_band, _pad)
     *
     * Filled by `CL_AVFX_GetVolfogParams()` (in avfx.c). */
    vec4_t      avfx_volfog_p0;
    vec4_t      avfx_volfog_p1;
    vec4_t      avfx_volfog_p2;
    vec4_t      avfx_volfog_p3;
    vec4_t      avfx_volfog_p4;
    vec4_t      avfx_volfog_color;
    vec4_t      avfx_volfog_scatter;
    vec4_t      avfx_volfog_camera;
    vec4_t      avfx_volfog_proj;
    /* P1j-D2 2026-05-25 — AVFX volumetric clouds params for the
     * raymarch block inside GLS_AVFX_SKY (Codex Q-C1 binding —
     * sky-shader composition, no new PP_VOLCLOUDS, no FBO lifecycle).
     * All zero when clouds are disabled; `volclouds_p0.x == 0` short-
     * circuits the whole branch with a single `if` check.
     *
     *   p0      = (master_alpha, density, opacity, fluffiness)
     *   p1      = (base_height, thickness, horizon_fade, steps_f)
     *   p2      = (coverage, count_density, size, size_variation)
     *   p3      = (shape_scale, detail_scale, erosion, turbulence)
     *   p4      = (wind_x, wind_y, evolution_time, wind_speed)
     *   p5      = (sun_on, moon_on, silver_lining_g, ambient)
     *   p6      = (storm_darkening, storm_factor, sun_occlusion_on, shadow_steps_f)
     *   p7      = (randomness, seed_shift, debug_mode_f, wind_time_s)
     *   camera  = (vieworg_x, vieworg_y, vieworg_z, _pad)
     *
     *
     * P1j-D2 hotfix #3 — `p7.w` is the REAL-TIME wind-drift clock
     * (raw seconds, NOT scaled by evolution_speed and NOT dependent on
     * feeder-call cadence).  Decouples user-tuned `wind_speed` from
     * `evolution_speed`: wind_speed is the actual world drift speed,
     * evolution_speed only drives orthogonal shape morphing through
     * `p4.z` (evolution_time).
     *
     * Filled by `CL_AVFX_GetVolcloudsParams()` (in avfx.c) for slots
     * p0..p8 (36-float buffer); the 4 strike sky-anchors are filled by
     * the separate `CL_AVFX_GetVolcloudsStrikes()` feeder.  Refresh
     * side fills `camera.xyz` from `glr.fd.vieworg`. */
    vec4_t      avfx_volclouds_p0;
    vec4_t      avfx_volclouds_p1;
    vec4_t      avfx_volclouds_p2;
    vec4_t      avfx_volclouds_p3;
    vec4_t      avfx_volclouds_p4;
    vec4_t      avfx_volclouds_p5;
    vec4_t      avfx_volclouds_p6;
    vec4_t      avfx_volclouds_p7;
    vec4_t      avfx_volclouds_p8;   /* P1j-D2 F2: (lightning_local_on, radius, strength, falloff) */
    /* P1j-D2 F2 — top-4 active lightning strike SKY ANCHORS (verts[0][0]
     * — top of bolt 0, where the bolt emerges from the sky) plus the
     * per-strike brightness envelope packed in .w.  Filled by
     * `CL_AVFX_GetVolcloudsStrikes`.  Used by the volclouds raymarch
     * loop to locally brighten the cloud body around each strike.  All
     * zero when no strikes active. */
    vec4_t      avfx_volclouds_strikes[4];
    vec4_t      avfx_volclouds_camera;
    /* P1j-D2 F3b 2026-05-26 — half-res pass viewport + pass-active flag.
     *   avfx_volclouds_pass_viewport.xy = (scaled_w, scaled_h)
     *   avfx_volclouds_pass_viewport.zw = (1/scaled_w, 1/scaled_h)
     *   avfx_volclouds_pass_active.x    = 1.0 when keep-alive on AND
     *                                      render_scale<0.999, else 0.0.
     *                                      GLS_AVFX_SKY composite branch
     *                                      reads this to choose between
     *                                      TEXNUM_PP_VOLCLOUDS bilinear
     *                                      sample (F3 scaled path) and
     *                                      the inline raymarch (F3a
     *                                      accepted baseline).
     * Codex Q-D3.F3.M3a / M4a / M6 bindings. */
    vec4_t      avfx_volclouds_pass_viewport;
    vec4_t      avfx_volclouds_pass_active;
    /* P1j-D3 F5 v1 2026-05-26 — temporal jitter strength + per-frame phase.
     *   .x = jitter strength multiplier (0..1, from cvar)
     *   .y = per-frame golden-ratio phase in [0,1)
     *   .z = reserved
     *   .w = reserved
     * Helper uses (.x, .y) to perturb the raymarch start phase only. */
    vec4_t      avfx_volclouds_temporal;
    /* TZ 2026-05-30 D4-A — AVFX blue-sky color model (GLS_AVFX_SKY).
     *   avfx_sky_blue   = (model_on, intensity, saturation, horizon_fade)
     *   avfx_sky_blue2  = (cloud_preserve, storm_morph_eff, reserved, reserved)
     * Filled by `CL_AVFX_GetSkyBlue()`.  Zero when off → blue block in
     * GLS_AVFX_SKY short-circuits on `u_avfx_sky_blue.x <= 0.5`. */
    vec4_t      avfx_sky_blue;
    vec4_t      avfx_sky_blue2;
    /* TZ 2026-05-30 D4-A — multi-layer volumetric clouds (GLS_AVFX_SKY /
     * GLS_AVFX_VOLCLOUDS_PASS).  Filled by `CL_AVFX_GetVolcloudsLayers()`.
     *   avfx_volclouds_layer_ctrl = (layers_on, count, band_base_z, band_top_z)
     *   avfx_volclouds_layers[3*i+0] = (base_z, thick, coverage, density_eff)
     *   avfx_volclouds_layers[3*i+1] = (opacity, shape_sc_eff, detail_sc_eff, erosion)
     *   avfx_volclouds_layers[3*i+2] = (wind_cos, wind_sin, windspeed_eff, evo_time_eff)
     * Zero (layers_on=0) → raymarch uses the accepted single-field path. */
    vec4_t      avfx_volclouds_layer_ctrl;
    vec4_t      avfx_volclouds_layers[9];
    /* D4-A.Perf-2 2026-06-06 — adaptive raymarch perf controls.
     *   .x = empty-space coarse-step multiplier (1 = accepted fixed-dt)
     *   .y = transmittance early-exit cutoff
     *   .z/.w reserved (future temporal accumulation params) */
    vec4_t      avfx_volclouds_perf;
    /* Q2PRO-X Phase 3e — fake puddle wet specular shader.
     *   .x = wet specular intensity (0..1; 0 = no highlight)
     *   .y = sky-tint mix amount (0..1; how strongly the
     *        puddle's base colour blends toward the avfx sky
     *        tint, simulating a sky reflection without real
     *        FBO sampling)
     *   .z = noise scale for the highlight wobble (~0.5..2.0)
     *   .w = quality tier (0=low / 1=normal / 2=high) */
    vec4_t      avfx_puddle_params;

    /* Q2PRO-X Phase 3e v5 — debug uniform for puddle/water
     * specular branch.  Lets PO/dev iterate on calibration
     * without recompiling the shader; not user-facing.
     *   .x = debug mode (0=normal, 1=marker, 2=gate, 3=cloud_body, 4=force max);
     *   .y..w = reserved.
     * See `cl_avfx_rain_puddle_specular_debug` cvar in avfx.c. */
    vec4_t      avfx_puddle_debug;
    /* Q2PRO-X AVFX Phase A 2026-05-06 — GPU snow material params.
     * Activated when the draw uses `GLS_AVFX_SNOW`.  Fed each
     * frame by `CL_AVFX_GetSnowGpuParams()` from the cvars
     * `cl_avfx_snow_gpu*` in avfx.c.
     *
     *   params0.x = master strength (0=off, 1=full)
     *   params0.y = world-noise amplitude (0..1)
     *   params0.z = relief illusion strength (0..1)
     *   params0.w = glitter / sparkle amount (0..1)
     *
     *   params1.x = animation time (sec) for slow drift
     *   params1.y = quality tier (0=low / 1=normal / 2=high)
     *   params1.z = exposure-map enable (Phase C, 0 in Phase A)
     *   params1.w = debug visualisation mode (0 = normal) */
    vec4_t      avfx_snow_params0;
    vec4_t      avfx_snow_params1;
    /* P1j-B Snow Celestial Lighting 2026-05-23 — snow surfaces, 3D
     * flakes, ordinary particles and snow caps/field/volume overlays
     * consume this multiplier to react to celestial state.
     *   avfx_snow_celestial.rgb = snow RGB multiplier (max 1.0;
     *                             min `base × cold_color` at night);
     *   avfx_snow_celestial.a   = glitter / sparkle scalar (0..1).
     * Identity (1,1,1,1) when off so all consumers collapse to no-op.
     * Filled by `CL_AVFX_GetSnowCelestialLighting()`. */
    vec4_t      avfx_snow_celestial;
    /* TZ 2026-06-20 — generic AVFX lit-particle celestial multiplier for the
     * Ash / Dust / Mist falling particles (GLS_AVFX_PARTICLE_LIT).  Same sun/moon
     * brightness response as snow but WITHOUT snow's cold-blue night tint, so
     * grey dust / soft mist / charcoal ash darken in the dark and warm under
     * sky light without turning blue.  rgb = neutral RGB multiplier (<=1),
     * a = unused (reserved).  Identity (1,1,1,1) when off.
     * Filled by `CL_AVFX_GetParticleCelestialLighting()`. */
    vec4_t      avfx_particle_celestial;
    /* TZ 2026-06-20 — SnowGlobe-style fractal 3D snowflake atlas params.
     *   avfx_snow_fractal.x = atlas grid columns/rows (square grid; tile uv =
     *                         (tile_xy + local_uv) / grid)
     *   avfx_snow_fractal.y = forms count (number of valid tiles; variant is
     *                         taken mod this)
     *   avfx_snow_fractal.z = reserved
     *   avfx_snow_fractal.w = enabled (1 = sample the fractal atlas tile per the
     *                         per-instance variant; 0 = legacy round soft particle
     *                         sampled at the full quad uv).  0 when the optional
     *                         fractal mode is off -> snow-instanced byte-identical. */
    vec4_t      avfx_snow_fractal;
    /* TZ 2026-05-28 — Snow flashlight surface response (anti-washout).
     *   avfx_snow_flashlight.x = response   (0..1, master blend
     *                             legacy ↔ snow-specific compression)
     *   avfx_snow_flashlight.y = gain       (0..2, multiplier on the
     *                             flashlight contribution to snow)
     *   avfx_snow_flashlight.z = soft_knee  (0..1, highlight rolloff
     *                             strength against snow albedo)
     *   avfx_snow_flashlight.w = white_preserve (0..1, push the lit
     *                             color toward its own luminance so
     *                             the result stays snow-white instead
     *                             of clipping to a flat overbright blob)
     * Identity (0,0,0,0) when off → legacy behavior, no compression. */
    vec4_t      avfx_snow_flashlight;
    /* TZ 2026-06-02 — snow existing-light / luminance headroom gate.
     *   avfx_snow_flashlight2.x = headroom_response (0..2; existing snow luma
     *                              suppresses flashlight, pow() exponent)
     *   avfx_snow_flashlight2.y = luma_ceiling (0.50..1.20; local LDR target
     *                              the flashlight approaches, not pure white;
     *                              also the apply-gate: <=0 → term disabled)
     *   avfx_snow_flashlight2.z = detail_preserve (0..1; keep snow relief)
     *   avfx_snow_flashlight2.w = active (1 when snow flashlight response on)
     * Identity (0,0,0,0) when off → no headroom term, accepted look unchanged. */
    vec4_t      avfx_snow_flashlight2;
    /* P1j-B Water Celestial Lighting 2026-05-23 — water (BSP) +
     * puddle shader branches consume this for end-of-block RGB
     * multiply.  Same shape as snow_celestial but cooler/deeper
     * cold color and lower brightness floor.
     *   avfx_water_celestial.rgb = water RGB multiplier;
     *   avfx_water_celestial.a   = spec/foam scalar (0..1).
     * Identity (1,1,1,1) when off.  Filled by
     * `CL_AVFX_GetWaterCelestialLighting()`. */
    vec4_t      avfx_water_celestial;
    /* P1j-B Lightning Local Surface Illumination 2026-05-23 — bounded
     * per-strike local light source list consumed by snow/water
     * celestial shader paths.  Two parallel vec4 arrays + a meta
     * vec4 (Codex Q-LL2 — std140-friendly, no raw int packing).
     *   avfx_lightning_local_origins[i].xyz = impact_origin world pos
     *   avfx_lightning_local_origins[i].w   = radius (per-source; usually shared cvar)
     *   avfx_lightning_local_strength[i].x  = normalized intensity (env × impact_norm × cvar_strength)
     *   avfx_lightning_local_strength[i].y  = 1.0 active flag, 0.0 inactive (for shader's "skip empty slot")
     *   avfx_lightning_local_strength[i].zw = reserved
     *   avfx_lightning_local_meta.x         = count as float (cast to int in shader loop)
     *   avfx_lightning_local_meta.y         = falloff cvar (0.25..4)
     *   avfx_lightning_local_meta.zw        = reserved
     * Off-state: count = 0 → shader loop skipped.  Filled by
     * `CL_AVFX_GetLightningLocalLightsUBO()`. */
    vec4_t      avfx_lightning_local_origins[8];
    vec4_t      avfx_lightning_local_strength[8];
    vec4_t      avfx_lightning_local_meta;
    /* TZ #1 v3 2026-05-27 — engine dynamic lights local boost.  Top-N
     * (8) entries from `glr.fd.dlights[]` packed for shader consumption
     * by snow/water/puddle material paths (and per-particle paths via
     * the local-boost-combined helper).  Same shape as lightning local
     * lights so that snow/water shaders can call a similar helper.
     *   gl_dynamic_local_origins[i].xyz = world-space origin
     *   gl_dynamic_local_origins[i].w   = radius (intensity * gl_dynamic_radius)
     *   gl_dynamic_local_colors[i].rgb  = light color
     *   gl_dynamic_local_colors[i].a    = active flag (1.0/0.0)
     *   gl_dynamic_local_meta.x         = count as float
     *   gl_dynamic_local_meta.y         = softness (gl_dynamic_softness, 0..2)
     *   gl_dynamic_local_meta.z         = alpha   (gl_dynamic_alpha,    0..2)
     *   gl_dynamic_local_meta.w         = dark_boost (gl_dynamic_dark_boost)
     * Off-state: count = 0 → shader loop skipped.  Filled by
     * shader_setup_3d() from `glr.fd.dlights[]`. */
    vec4_t      gl_dynamic_local_origins[16];
    vec4_t      gl_dynamic_local_colors[16];
    vec4_t      gl_dynamic_local_meta;
    /* TZ #2 E1 v4 2026-05-27 — dedicated static-emissive AVFX material
     * UBO channel (Codex Option B-prime).  Separate from gameplay
     * `gl_dynamic_local_*` so map lamps and spawn markers never
     * compete with projectile / muzzle / spark / explosion dlights
     * for slots, AND so map-light family never dims spawn-marker
     * family when both are toggled on.
     *
     * Filled directly from `CL_EmissiveLights` source cache (no
     * `r_dlights[]` competition, no camera-proximity selection
     * because static = always-on).  Used by snow / water / puddle /
     * snow_instanced material lift paths via additive composition:
     *   lift_target = vec3(2.0) + gameplay_tint + emissive_tint
     *   lift_amount = max(combined_gameplay, emissive_boost)
     *
     * Two independent families:
     *   _map_*    — visible non-warp SURF_LIGHT faces only
     *   _spawn_*  — info_player_* + misc_teleporter_dest markers
     *
     * Meta layout (per family):
     *   .x = count as float (map 0..128, spawn 0..32)
     *   .y = softness shaping (mirrors gl_dynamic_softness role)
     *   .z = alpha contribution scale
     *   .w = reserved
     * Off-state: count = 0 → shader loop short-circuits. */
    vec4_t      avfx_emissive_map_origins[128];
    vec4_t      avfx_emissive_map_colors[128];
    vec4_t      avfx_emissive_map_meta;
    vec4_t      avfx_emissive_spawn_origins[32];
    vec4_t      avfx_emissive_spawn_colors[32];
    vec4_t      avfx_emissive_spawn_meta;
    /* AVFX Player Flashlight 2026-05-24 — single local-view cone source.
     * Codex Q-FL3 binding shape, plus one softness/extras slot because
     * the CPU helper uses softness in the cone falloff and shapes must
     * match between CPU emitters and GPU shader paths.
     *   avfx_flashlight_origin_range.xyz = camera/view origin (world)
     *   avfx_flashlight_origin_range.w   = range (wu)
     *   avfx_flashlight_dir_cone.xyz     = normalized view forward
     *   avfx_flashlight_dir_cone.w       = cos(half_angle)
     *   avfx_flashlight_color_intensity.rgb = tint
     *   avfx_flashlight_color_intensity.a   = final intensity envelope
     *   avfx_flashlight_softness_extras.x   = softness 0..1
     *   avfx_flashlight_softness_extras.yzw = reserved
     * Off-state: intensity ≤ 0.001 → shader path returns identity (zero boost).
     * Filled by `CL_AVFX_GetFlashlightUBO()`. */
    vec4_t      avfx_flashlight_origin_range;
    vec4_t      avfx_flashlight_dir_cone;
    vec4_t      avfx_flashlight_color_intensity;
    vec4_t      avfx_flashlight_softness_extras;
    /* AVFX Player Flashlight Dynamic GPU Shadows 2026-05-24 — Codex
     * Q-FLS3 binding.  `m_avfx_flashlight_vp` is the column-major mat4
     * projecting world position into the flashlight depth-map clip space.
     * `avfx_flashlight_shadow_meta`:
     *   .x = active flag (0 / 1)
     *   .y = strength (`cl_avfx_flashlight_shadow_strength`, 0..1)
     *   .z = softness — PCF kernel offset scale in texels (0..1)
     *   .w = bias    (subtracted from receiver depth before compare)
     * Off-state: meta.x = 0 → shader skips the shadow branch. */
    mat4_t      m_avfx_flashlight_vp;
    vec4_t      avfx_flashlight_shadow_meta;
    /* Phase 2 2026-05-24 — additional shadow metadata.  Split from
     * meta to keep .x as the binary shader-active flag (Codex Q-FLS2-P2-6).
     *   meta2.x = PCF tap count (1 / 4 / 9 / 16 by quality)
     *   meta2.y = debug; z = atlas width (1/2); w = plant tile active */
    vec4_t      avfx_flashlight_shadow_meta2;
    /* Phase 2c fallback/assist — bounded GPU ray-vs-sphere caster
     * data.  This gives stable dynamic shadows on all backends even
     * when the packed-depth map projection path is too coarse or a
     * model path does not line up perfectly.  .xyz = caster center,
     * .w = conservative radius in world units. */
    vec4_t      avfx_flashlight_shadow_spheres[16];
    vec4_t      avfx_flashlight_shadow_sphere_meta; /* .x=count */
    /* Q2PRO-X 2026-05-13 — rain-on-eyes wet lens postprocess.
     * .x wetness/blur amount, .y time, .z haze, .w exposed flag. */
    vec4_t      avfx_rain_lens_params;
    /* Q2PRO-X 2026-05-29 P1j-B3.1 — AVFX celestial stars.
     *
     *   avfx_stars_params.x = master      (0 = off, 1 = on)
     *   avfx_stars_params.y = brightness  (global multiplier on star
     *                                      magnitude-derived intensity)
     *   avfx_stars_params.z = size_mul    (global multiplier on
     *                                      magnitude-derived disk size)
     *   avfx_stars_params.w = active count (number of valid slots in
     *                                       avfx_stars_dir_mag[])
     *
     *   avfx_stars_fade.x = cloud_occlusion (0..1; 0 = ignore clouds,
     *                                        1 = clouds fully hide stars)
     *   avfx_stars_fade.y = day_fade        (already-applied scalar from
     *                                        CPU; sun-brightness-driven
     *                                        attenuation; 1 = full night,
     *                                        0 = full daylight hidden)
     *   avfx_stars_fade.z = moon_fade       (already-applied scalar from
     *                                        CPU; full-moon attenuation;
     *                                        1 = no fade, < 1 = dimmer)
     *   avfx_stars_fade.w = procedural_density (0..1; multiplier on the
     *                                           procedural noise-based
     *                                           faint background field)
     *
     *   avfx_stars_dir_mag[i].xyz = unit sky direction
     *   avfx_stars_dir_mag[i].w   = apparent magnitude (lower = brighter)
     *   avfx_stars_color[i].rgb   = spectral RGB approximation
     *   avfx_stars_color[i].a     = reserved (future twinkle seed) */
    vec4_t      avfx_stars_params;
    vec4_t      avfx_stars_fade;
    vec4_t      avfx_stars_dir_mag[256];
    vec4_t      avfx_stars_color[256];
    /* Q2PRO-X 2026-05-29 P1j-B3.2 — AVFX celestial Milky Way + planets +
     * horizon-strength twinkle.
     *
     *   avfx_milky_way_params.x = master         (0 = off, 1 = on)
     *   avfx_milky_way_params.y = brightness     (0..3 multiplier)
     *   avfx_milky_way_params.z = width          (0.05..2 angular band thickness)
     *   avfx_milky_way_params.w = contrast       (0..2 noise contrast)
     *
     *   avfx_milky_way_pole.xyz = galactic-north-pole unit direction
     *   avfx_milky_way_pole.w   = reserved
     *
     *   avfx_milky_way_centre.xyz = galactic-centre unit direction
     *   avfx_milky_way_centre.w   = reserved
     *
     *   avfx_planets_params.x = master      (0 = off, 1 = on)
     *   avfx_planets_params.y = brightness  (0..3 global multiplier)
     *   avfx_planets_params.z = size        (0.25..4 angular footprint multiplier)
     *   avfx_planets_params.w = active count (always Q2PROX_PLANETS_UBO_MAX
     *                                          when master on, 0 otherwise)
     *   avfx_planets_glow.x   = glow radius multiplier 0..4
     *   avfx_planets_glow.y   = glow brightness multiplier 0..5
     *   avfx_planets_glow.z   = glow opacity multiplier 0..1
     *   avfx_planets_glow.w   = reserved
     *
     *   avfx_planet_dir_mag[i].xyz = unit sky direction (CPU computed at boot)
     *   avfx_planet_dir_mag[i].w   = apparent magnitude
     *   avfx_planet_color[i].rgb   = white-gold (Venus) / red-orange (Mars)
     *   avfx_planet_color[i].a     = reserved (B3.4 forced bloom slot flag) */
    vec4_t      avfx_milky_way_params;
    vec4_t      avfx_milky_way_pole;
    vec4_t      avfx_milky_way_centre;
    vec4_t      avfx_planets_params;
    vec4_t      avfx_planets_glow;
    vec4_t      avfx_planet_dir_mag[5];
    vec4_t      avfx_planet_color[5];
    /* Q2PRO-X 2026-05-29 P1j-B3.3 — AVFX constellation lines.
     *
     *   avfx_constellation_params.x = master    (0 = off, 1 = on)
     *   avfx_constellation_params.y = alpha     (0..1 line alpha)
     *   avfx_constellation_params.z = count     (number of valid segment slots)
     *   avfx_constellation_params.w = reserved
     *
     *   avfx_constellation_seg_a[i].xyz = endpoint A unit direction
     *   avfx_constellation_seg_b[i].xyz = endpoint B unit direction
     *
     * Endpoints resolved by name from `q2prox_star_catalog[]` at boot
     * by `CL_AVFX_GetConstellationParams`.  Shader computes angular
     * line distance per fragment + endpoint extent check; no world-
     * space geometry, no RF_BEAM, no new shader program. */
    vec4_t      avfx_constellation_params;
    vec4_t      avfx_constellation_seg_a[32];
    vec4_t      avfx_constellation_seg_b[32];
    /* Q2PRO-X 2026-05-29 P1j-B3.4 — AVFX stars forced bloom.
     *
     *   avfx_stars_bloom_params.x = master    (0 = off, 1 = on)
     *   avfx_stars_bloom_params.y = intensity (multiplier on bloom_weight)
     *   avfx_stars_bloom_params.z = threshold (emissive minimum for bloom)
     *   avfx_stars_bloom_params.w = reserved
     *
     * Per Codex Q-S9.1/Q-S9.3: writes additively to o_bloom MRT only
     * for bright catalog stars + Venus + Mars pixels above threshold;
     * procedural background and Milky Way do NOT contribute (Codex
     * explicit direction: "Procedural background stars should not bloom
     * by default. Only bright catalog stars and Venus/Mars should bloom").
     * Works when `gl_bloom 0` via separate `glr.avfx_stars_post_alive`
     * keep-alive flag mirroring the accepted lightning forced-bloom
     * pattern. */
    vec4_t      avfx_stars_bloom_params;
    /* P1j-B4.1 Stage 2 revised 2026-05-30 — AVFX real catalog
     * point-star params (was atlas params, now repurposed for the
     * SSBO-backed procedural point-star path).
     *
     *   avfx_stars_real_params.x = active star count (0..256 for the
     *                              current fragment-shader path;
     *                              0 = off — shader loop short-circuits)
     *   avfx_stars_real_params.y = brightness scalar (0..3, default 1.0)
     *   avfx_stars_real_params.z = angular size multiplier (0.25..4, default 1.0)
     *   avfx_stars_real_params.w = use_spectral_color (0 = pure white,
     *                              1 = B-V bucketed RGB tint, default 1)
     *
     * `.x` is set to the live `cl_avfx_stars_real_count` cvar (clipped
     * to the uploaded SSBO row count) only when all gates pass:
     * `cl_avfx` ON, `cl_avfx_stars` ON, `cl_avfx_stars_real_catalog`
     * ON, `cl_avfx_stars_background_mode != 0`, AND the SSBO has been
     * allocated and uploaded.  Off-state: `.x = 0`, shader loop
     * doesn't iterate.  Bound to `SSBO_AVFX_REAL_STARS` from
     * `R_AvfxRealStars_BindIfNeeded()` in main.c.  Sampling happens
     * inside `GLS_AVFX_SKY` only — state-bit gating in `surf.c`
     * ensures this never touches non-SURF_SKY geometry. */
    vec4_t      avfx_stars_real_params;
    /* P1j-B4.1 Stage 3 2026-05-30 — Real constellation line params.
     *
     *   avfx_constellations_real_params.x = active segment count
     *                                       (0 = off / loop skipped)
     *   avfx_constellations_real_params.y = line alpha (0..1)
     *   avfx_constellations_real_params.z = reserved
     *   avfx_constellations_real_params.w = reserved
     *
     * `.x` reflects: cvars enabled (master + parent + mode != 0) AND
     * SSBO uploaded AND clipped to the appropriate cap based on mode
     * (mode 1 caps at major_count, mode 2 caps at user
     * `cl_avfx_constellations_real_count` clamped to total).  Off-state
     * (.x = 0): shader loop iterates zero times, legacy B3.3 27-segment
     * path can still draw. */
    vec4_t      avfx_constellations_real_params;
    /* P1j-B4.1 Stage 2/3 HF3 2026-05-30 — UBO fallback arrays for the
     * real catalog point-star + constellation line paths on
     * renderers without `QGL_CAP_SHADER_STORAGE` (PO's ANGLE/win32egl
     * GLES 3.0 default — SSBO requires GLES 3.1+).  When the SSBO
     * path is available, these arrays stay zeroed and the shader uses
     * the SSBO loop; when SSBO isn't available, the shader uses the
     * smaller UBO loop (capped at 128 stars / 128 lines) and these
     * arrays carry the catalog data.  Each pair is std140-aligned
     * `vec4[128]` = 2 KB; total UBO add ≈ 8 KB (well under any UBO
     * size limit).  Codex revised B4.1 Q-2 fallback. */
    vec4_t      avfx_stars_real_dir_mag_ubo[128];
    vec4_t      avfx_stars_real_color_ubo[128];
    vec4_t      avfx_real_lines_seg_a_ubo[160];
    vec4_t      avfx_real_lines_seg_b_ubo[160];
    /* P3 2026-06-08 — legacy SP water<->lava liquid-swap uniform.  Kept at the
     * END of the std140 block so existing offsets stay stable, but intentionally
     * zero after Bugs/67: visual liquid swap is now routed per-face in tess.c /
     * surf.c so simultaneous original-BSP swaps do not chain through a global
     * GLS_AVFX_WATER lava branch. */
    vec4_t      avfx_liquid_swap;
    /* Q2PRO-X 1.4 HDR-3b — emissive peak-scale knobs (HDR-only multipliers,
     * neutral 1.0 = no change).  .x = gl_hdr_emissive_peak_scale (map/spawn
     * emissive lights); .y = gl_hdr_celestial_peak_scale (sun/moon discs + sun/
     * star bloom); .z = gl_hdr_fx_peak_scale — the HDR FX/lightning peak lane:
     * lightning sky flash (GLS_AVFX_SKY) plus, since HDR-4b, the scoped
     * AVFX-lightning bloom paths that carry GLS_HDR_LIGHTNING_PEAK (force-bloom
     * lightning beam/halo/surface-arc segments + cloud-illum); other
     * GLS_BLOOM_SHELL producers are not scaled.
     * .w (HDR nits white point, 1.4): the per-mode tone-map white scale
     * 1/curve(W), packed in GL_BindFramebuffer from W = clamp((gl_hdr_peak_nits/
     * gl_hdr_paper_white_nits)/5, 0.5, 4) via GL_HDRWhiteScale_().  The GLSL
     * tone-map multiplies its curve by .w so input W maps to display white; at
     * the factory nits default W=1 and .w equals the original per-mode anchor.
     * All four lanes are packed to 1.0 when HDR is inactive so the GLSL multiply
     * is an exact identity in LDR. */
    vec4_t      hdr_peaks;
    /* Q2PRO-X 1.4 HDR-6B — true-HDR scRGB FP16 output transform (appended at
     * the block tail, offset-stable like hdr_peaks before it).
     *   .x = 1.0 iff the ACTIVE window surface is FP16 (tracks the SURFACE,
     *        not gl_hdr: a live FP16 surface must always be scRGB-encoded or
     *        the frame washes out, even with gl_hdr 0); 0.0 on fixed surfaces.
     *   .y = paper-white scale = max(gl_hdr_paper_white_nits,1) / 80 (scRGB
     *        reference white is 80 nits; Codex binding scRGB = nits/80).
     *   .z = display-referred ceiling before encode: 1.0 in output mode 0
     *        (paper-white parity), max(peak/paper,1) in mode 1 (extended
     *        highlights — tone-curve values >1.0 survive as >paper-white).
     *   .w = gl_hdr_output_debug (2 = heatmap tint of >paper-white pixels).
     * Identity pack (.x=0,.y=1,.z=1,.w=0) whenever the surface is fixed, so
     * gl_hdr_output 0 stays byte-compatible with the accepted SDR path. */
    vec4_t      hdr_output;
    /* TZ 2026-06-19 — optional realistic-water params (GLS_AVFX_WATER_REALISTIC).
     * fresnel: (fresnel_strength, fresnel_power, specular_strength, sky_reflection)
     * waves:   (wave_scale, wave_speed, normal_strength, wind_coupling) */
    vec4_t      avfx_water_realistic_fresnel;
    vec4_t      avfx_water_realistic_waves;
    /* TZ 2026-06-19 P1b — realistic-water depth features (see shader.c block). */
    vec4_t      avfx_water_depth_a;
    vec4_t      avfx_water_depth_b;
    vec4_t      avfx_water_depth_c;
    vec4_t      avfx_water_depth_d;
    vec4_t      avfx_water_depth_proj;
    /* TZ 2026-06-27 — reflection DISTORTION (liquid-warp of the reflection image).
     *   .x = puddle effective distort (cl_avfx_rain_puddle_reflection_distort *
     *        puddle surface speed), .y = water effective distort
     *        (cl_avfx_water_reflection_distort * water surface speed).  .zw = 0.
     *   0 = no distortion (byte-identical to the accepted look). */
    vec4_t      avfx_reflect_distort;
    /* TZ 2026-06-27/28 — reflection aux lanes.  .x = puddle distortion speed,
     * .y = water distortion speed (0..10, default 1).  .z = render LOD distance
     * for SSR/model-reflection fade (0 = LOD off).  .w = SSR march quality factor
     * derived from the LOD distance (1 = full quality). */
    vec4_t      avfx_reflect_distort2;
    /* TZ 2026-06-26 (phase 2) — view-projection matrix that MATCHES the bound
     * reflect snapshot: current m_vp for transparent water / puddles, LAST frame's
     * for opaque water (q2dm1, drawn before this frame's snapshot).  The water SSR
     * march samples the snapshot with THIS matrix so the reflection stays stable
     * when the camera moves (no last-frame misregistration flicker).  Kept LAST in
     * the block; std140 mat4 is 16-aligned so it appends cleanly after a vec4. */
    mat4_t      m_avfx_reflect_vp;
    /* General WGL BSP tessellation parameters.  Appended to preserve every
     * existing std140 offset: target edge length, hardware soft cap, LOD gate,
     * and LOD end distance. */
    vec4_t      bsp_tess_params;
    vec4_t      bsp_tess_shape_params;
    vec4_t      bsp_tess_water_params;
    vec4_t      bsp_tess_architecture; /* generic walls, generic floors, pad, pad */
    /* Mirror-only celestial delta replay. .x=1 only for the immediate second
     * draw of the same reflected sky geometry; all ordinary draws keep zero. */
    vec4_t      avfx_mirror_capture;
    /* Q2PRO-X 1.5 AVFX Surface Materials (M1 mold) — appended at the tail to
     * preserve every existing std140 offset.  .x = master enable (0/1),
     * .y = mold coverage 0..1, .z = mold alpha 0..1, .w = debug mode (0 = off,
     * 1..6 = diagnostic visualizations).  All zero ⇒ evaluator is a no-op even
     * if a material program is somehow bound. */
    vec4_t      avfx_surfmat_params;
    /* AVFX Surface Materials metadata addressing + sampling.  .x = metadata
     * table width in texels (linear texelFetch decode), .y = material array
     * layer count, .z = colony cell size in world units (from colony scale),
     * .w = detail texture size in world units. */
    vec4_t      avfx_surfmat_table;
    /* Mold family gating + wall distribution.  .x = walls enabled (0/1),
     * .y = floors enabled (0/1), .z = normalized wall height limit 0..1 (bottom-
     * up), .w = wall fade width.  Gated per-fragment so a walls/floors toggle is
     * an instant uniform change — no statebit recompute or resource rebuild. */
    vec4_t      avfx_surfmat_mold;
    /* .x = wall distribution (0 uniform, 1 bottom-up), .y = seed, .z = detail LOD
     * distance, .w = coverage edge softness 0..1 (covered->uncovered falloff). */
    vec4_t      avfx_surfmat_mold2;
    /* .x = Mold appearance variant (0 Auto, 1..8 fixed profile); .yzw = per-channel
     * RGB tint multipliers (1 = neutral).  Uniform-only live selector/tint — never
     * touches resource/statebit/prewarm keys. */
    vec4_t      avfx_surfmat_mold3;
    /* Q2PRO-X 1.5 AVFX Surface Materials — Wall runoff (Стекание воды) family,
     * appended at the tail to preserve every existing std140 offset.  Walls-only.
     * .x = family master enable (0/1, also requires the bundle resident),
     * .y = packed array layer_base for this family, .z = layer_count,
     * .w = alpha 0..1 blend strength. */
    vec4_t      avfx_surfmat_water;
    /* .x = coverage 0..1, .y = bead/stream scale 0.25..4, .z = wetness 0..1,
     * .w = appearance variant (0 Auto, 1..6 fixed profile). */
    vec4_t      avfx_surfmat_water2;
    /* .x = flow speed 0.10..4, .y = trail length 0.25..4, .z = droplet/stream
     * balance (0 droplets..1 streams), .w = animation phase (client flow clock;
     * NOT a configuration input). */
    vec4_t      avfx_surfmat_water3;
    /* .x = distribution (0 uniform, 1 top-fed), .y = top-fed vertical reach 0..1,
     * .z = soft boundary width 0.01..1, .w = 0. */
    vec4_t      avfx_surfmat_water4;
    /* Greenery (Зелень) family.  x=walls lane, y=floors lane (family master is
     * folded into BOTH lanes so a family-off frame is a guaranteed no-op),
     * z=packed layer_base, w=layer_count. */
    vec4_t      avfx_surfmat_green;
    /* x=alpha, y=coverage, z=coverage edge softness, w=world feature scale. */
    vec4_t      avfx_surfmat_green2;
    /* x=thickness, y=damp bias, z=foliage motion, w=variant (0 Auto, 1..6). */
    vec4_t      avfx_surfmat_green3;
    /* x/y/z=RGB tint multipliers, w=wall distribution (0 uniform, 1 band). */
    vec4_t      avfx_surfmat_green4;
    /* x=wall band reach, y=wall band fade, z=animation phase, w=0. */
    vec4_t      avfx_surfmat_green5;
    /* Cracks (Трещины) family.  x=walls lane, y=floors lane (family master folded
     * into both), z=packed layer_base, w=layer_count. */
    vec4_t      avfx_surfmat_cracks0;
    /* x=alpha, y=density, z=world feature scale, w=width. */
    vec4_t      avfx_surfmat_cracks1;
    /* x=depth, y=branching, z=chipping, w=edge softness. */
    vec4_t      avfx_surfmat_cracks2;
    /* x=cavity darkness, y=variant (0 Auto, 1..6), z=wall distribution,
     * w=wall band reach. */
    vec4_t      avfx_surfmat_cracks3;
    /* x=wall band fade; y=runtime-only snow-top wildlife compositor scope;
     * zw reserved 0.  Reusing this already-reserved lane keeps the common UBO
     * shape stable, so one local material change cannot invalidate every EGL
     * shader binary. */
    vec4_t      avfx_surfmat_cracks4;
    /* Brick: walls/floors/base/count | alpha/coverage/softness/scale |
     * relief/mortar_w/mortar_d/irregularity | chip/colorvar/variant/dist |
     * wall_height/wall_fade/geometry/reserved | tint RGB/reserved */
    vec4_t      avfx_surfmat_brick0;
    vec4_t      avfx_surfmat_brick1;
    vec4_t      avfx_surfmat_brick2;
    vec4_t      avfx_surfmat_brick3;
    vec4_t      avfx_surfmat_brick4;
    vec4_t      avfx_surfmat_brick5;
    /* Crawlers (Ползающие) family, appended at the tail so every existing std140
     * offset is preserved.  The family master is represented by the wall/floor
     * lanes exactly like Greenery/Cracks/Brick: both are zero when the family bit
     * is absent OR its bundle is not resident, so the evaluator branch is
     * unreachable rather than merely invisible.
     *   crawler0 = walls, floors, layer_base, layer_count
     *   crawler1 = alpha, density, scale, speed
     *   crawler2 = route_wander, gait_motion, clustering, variant
     *   crawler3 = tint_r, tint_g, tint_b, wall_distribution
     *   crawler4 = wall_height, wall_fade, crawler_phase, geometric Snake ready
     * crawler4.z is the family-PRIVATE integrated phase: it is a timeline, never a
     * configuration input, and never enters a resource/eligibility/uniform key. */
    vec4_t      avfx_surfmat_crawler0;
    vec4_t      avfx_surfmat_crawler1;
    vec4_t      avfx_surfmat_crawler2;
    vec4_t      avfx_surfmat_crawler3;
    vec4_t      avfx_surfmat_crawler4;
    /*   crawler5 = colour_variation, size_variation, population, contrast */
    vec4_t      avfx_surfmat_crawler5;
    /* Bounded wildlife bridge owned by the deep Snake module.  pos.xyz is the
     * world position and pos.w is 0=off, 0..1=active swallow, 2=temporarily
     * consumed, 3=weapon/hazard field, 4=carcass food target.  The parallel
     * data lane is interpreted by that event kind. */
#define SNAKE_PREDATION_EVENTS Q2PX_SURFACE_PREDATION_CAPACITY
#define SNAKE_EXISTING_FEEDERS Q2PX_SURFACE_FEEDER_CAPACITY
    vec4_t      avfx_surfmat_predation_pos[SNAKE_PREDATION_EVENTS];
    vec4_t      avfx_surfmat_predation_data[SNAKE_PREDATION_EVENTS];
    /* A corpse never manufactures wildlife.  These records redirect exact
     * ordinary analytic-route identities which already existed at death time.
     * source_route_key.xyz = captured source position, w = exact route key;
     * source_plane/current_plane = world normal.xyz + plane distance;
     * current.xyz = current world position, w = visible/alive;
     * tangent.xyz = current forward, w = material profile 1..8;
     * data = half-size world units, gait, shell glint, feeding amount.
     * Records are packed; a zero source-plane normal terminates the list (the
     * valid route key itself may legitimately be zero at cell 0,0). */
    vec4_t      avfx_surfmat_existing_feeder_source_route_key[SNAKE_EXISTING_FEEDERS];
    vec4_t      avfx_surfmat_existing_feeder_source_plane[SNAKE_EXISTING_FEEDERS];
    vec4_t      avfx_surfmat_existing_feeder_current[SNAKE_EXISTING_FEEDERS];
    vec4_t      avfx_surfmat_existing_feeder_current_plane[SNAKE_EXISTING_FEEDERS];
    vec4_t      avfx_surfmat_existing_feeder_tangent[SNAKE_EXISTING_FEEDERS];
    vec4_t      avfx_surfmat_existing_feeder_data[SNAKE_EXISTING_FEEDERS];
    /* Drawing / Рисование — appended at the UBO TAIL so every accepted lane
     * keeps its offset.
     * draw0: x=walls lane, y=floors lane, z=page-directory base texel,
     *        w=resident atlas layers (0 = nothing resident, evaluator inert).
     * draw1: x=world units per page, y=texels per page, z=gutter texels,
     *        w=document opacity. */
    vec4_t      avfx_surfmat_draw0;
    vec4_t      avfx_surfmat_draw1;
    /* draw2: x=frozen animation time in seconds, y=effect-table base texel,
     *        z=resident effect records, w=ceiling lane.
     * The time is resolved ONCE per frame before the world draw and does not
     * move again until every direct and reflected receiver has finished, which
     * is what makes a mirror show the same phase as the direct view. */
    vec4_t      avfx_surfmat_draw2;
    /* Surface Coverings — appended at the UBO TAIL so every accepted lane keeps
     * its std140 offset.  TWO layer instances share ONE evaluator and ONE family
     * bit; [0] is the Floor Surface Layer and [1] the Wall Surface Layer.
     *   cov[i][ 0] floors, walls, ceilings, absolute basis layer in the array
     *   cov[i][ 1] alpha, coverage, coverage softness, user scale
     *   cov[i][ 2] rotation(rad), stretch, tint r, tint g
     *   cov[i][ 3] tint b, distribution mode, distribution scale, reach
     *   cov[i][ 4] distribution softness, direction(rad), relief, depth
     *   cov[i][ 5] cavity, roughness, motion mode, motion strength
     *   cov[i][ 6] motion speed, motion scale, motion direction(rad), turbulence
     *   cov[i][ 7] phase, recipe scale (world units/tile), contrast, structure gain
     *   cov[i][ 8] breakup, motif kind, motif scale, motif amount
     *   cov[i][ 9] motif aspect, height gain, normal gain, cavity gain
     *   cov[i][10] roughness base, roughness range, anisotropy, family resident
     *   cov[i][11..14] the four linear palette stops (rgb, w unused)
     * The phase in [7].x is a TIMELINE, never a configuration input: it is
     * excluded from every eligibility/uniform/resource key. */
    vec4_t      avfx_surfmat_cov[2][15];
    /* x = layer order (0 = Floor below Wall), y = quality tier 0..3,
     * z/w reserved 0. */
    vec4_t      avfx_surfmat_cov_shared;
    /* Shared liquid planar reflection (Codex 2026-08-29): x = capture valid
     * for the plane below, y = 1, z/w = 1 / scene size; plane = normal.xyz,
     * dist.  Appended in C and GLSL together. */
    vec4_t      avfx_liquid_planar;
    vec4_t      avfx_liquid_planar_plane;
    vec4_t      avfx_environment; /* w: complete fixed-world probe count */
    vec4_t      avfx_environment_mins; /* w: capture resolution */
    vec4_t      avfx_environment_maxs; /* w: maximum mip */
    vec4_t      avfx_environment_probes[128][3]; /* origin/bank, bounds/previous/blend */
    vec4_t      avfx_environment_blend; /* x: initial whole-field publication */
    vec4_t      avfx_metal_controls[2]; /* reflection, anisotropy, specular AA */
} glUniformBlock_t;

/* WGL and the ANGLE/EGL path expose a 64 KiB uniform-block ceiling.  Keep the
 * quality-scaled wildlife pool inside that common contract at compile time;
 * otherwise a future innocent-looking capacity bump could compile on one
 * backend and fail program linkage on the other. */
_Static_assert(sizeof(glUniformBlock_t) <= 65536,
               "glUniformBlock_t exceeds the WGL/EGL 64 KiB contract");

typedef struct {
    glTmu_t             client_tmu;
    glTmu_t             server_tmu;
    GLuint              texnums[MAX_TMUS];
    /* Q2PRO-X 1.5 AVFX Surface Materials (Codex 2026-07-22 §5): a SEPARATE cache
     * for GL_TEXTURE_2D_ARRAY bindings — a target the 2D-only GL_(Force|Bind)Texture
     * helpers cannot serve, and whose bindings must never share gls.texnums[] with
     * 2D textures (same GLuint on different targets is not one cache entry). */
    GLuint              texnum_arrays[MAX_TMUS];
    GLuint              texnumcube;
    glStateBits_t       state_bits;
    glStateBits_t       shader_bits; // effective bits after runtime MRT/material selection
    /* `avfx_mirror_model_layer` changes blend-alpha ownership without changing
     * the numeric state bits.  Cache that scope beside the bits so an equal-bit
     * draw still reaches GL_CommonStateBits at each capture boundary. */
    bool                cached_mirror_model_layer;
    glArrayBits_t       array_bits;
    GLuint              currentbuffer[GLB_COUNT];
    glVertexArray_t     currentva;
    const GLfloat      *currentmatrix;
    mat4_t              view_matrix;
    mat4_t              proj_matrix;
    glUniformBlock_t    u_block;
    bool                u_block_dirty;
    /* G1 (TZ 2026-05-26): renderer-tracked draw-FBO + viewport so hot-path passes
     * can save/restore without a frame-time glGet readback (sync hazard). Updated
     * by GL_BindFramebufferTracked / GL_ViewportTracked below. */
    GLuint              framebuffer;
    GLint               viewport[4];
    /* Set by any pass that calls qglDrawBuffers directly (every
     * R_AvfxBindSceneColorDrawBuffer_ caller does).  shader_state_bits normally
     * re-applies draw buffers only when GLS_BLOOM_GENERATE /
     * GLS_AVFX_VOLFOG_DEPTH_MRT CHANGE — which is unsound once something else has
     * moved them behind the cache's back: `gls.state_bits = ~0` makes
     * diff = ~bits, so for a draw that HAS those bits the diff does NOT contain
     * them and the re-apply is skipped.  The scene then keeps the foreign
     * single-buffer state and silently stops writing bloom (COLOR1) and the
     * volfog packed depth (COLOR2) — PO Bugs/92: magenta surfaces and world
     * ghosting, both only with volumetric fog on. */
    bool                drawbuffers_dirty;
} glState_t;

/* The ONE state-cache invalidation.  gls.state_bits == GLS_STATE_INVALID is
 * a validity sentinel: GL_StateDiff() answers "every bit differs" for it,
 * so the next GL_StateBits re-applies everything a draw REQUESTS.  The old
 * raw `gls.state_bits = ~0` was arithmetic, not a sentinel: `bits ^ ~0`
 * drops every requested bit from the diff (Codex 2026-08-29 section 4.1). */
#define GL_InvalidateStateBits() \
    ((void)(gls.state_bits = (glStateBits_t)GLS_STATE_INVALID))

extern glState_t gls;

/* G1: thin tracked wrappers — identical GL call plus a recorded copy of the bound
 * draw framebuffer / viewport. All FBO/viewport sets in the refresh module route
 * through these (main.c / texture.c / state.c) so gls.framebuffer / gls.viewport
 * stay authoritative and hot-path passes need no glGet. Behavior-neutral. */
static inline void GL_BindFramebufferTracked(GLenum target, GLuint fb)
{
    qglBindFramebuffer(target, fb);
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
        gls.framebuffer = fb;
}
static inline void GL_ViewportTracked(GLint x, GLint y, GLsizei w, GLsizei h)
{
    qglViewport(x, y, w, h);
    gls.viewport[0] = x; gls.viewport[1] = y;
    gls.viewport[2] = w; gls.viewport[3] = h;
}

#define VBO_OFS(n)  ((void *)(n))

typedef struct {
    uint8_t size;
    bool type;
    uint8_t stride;
    uint8_t offset;
} glVaDesc_t;

typedef struct {
    const char *name;

    void (*init)(void);
    void (*shutdown)(void);
    void (*clear_state)(void);
    void (*setup_2d)(void);
    void (*setup_3d)(void);

    void (*load_matrix)(GLenum mode, const GLfloat *matrix);
    void (*load_uniforms)(void);
    void (*update_blur)(void);

    void (*state_bits)(glStateBits_t bits);
    void (*array_bits)(glArrayBits_t bits);

    void (*array_pointers)(const glVaDesc_t *desc, const GLfloat *ptr);
    void (*tex_coord_pointer)(const GLfloat *ptr);

    void (*color)(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
} glbackend_t;

extern const glbackend_t *gl_backend;

extern const mat4_t gl_identity;

static inline void GL_ActiveTexture(glTmu_t tmu)
{
    if (gls.server_tmu != tmu) {
        qglActiveTexture(GL_TEXTURE0 + tmu);
        gls.server_tmu = tmu;
    }
}

static inline void GL_ClientActiveTexture(glTmu_t tmu)
{
    if (gls.client_tmu != tmu) {
        qglClientActiveTexture(GL_TEXTURE0 + tmu);
        gls.client_tmu = tmu;
    }
}

static inline void GL_StateBits(glStateBits_t bits)
{
    if (gls.state_bits != bits
        || gls.cached_mirror_model_layer != glr.avfx_mirror_model_layer) {
        gl_backend->state_bits(bits);
        gls.state_bits = bits;
        gls.cached_mirror_model_layer = glr.avfx_mirror_model_layer;
    }
}

static inline void GL_ArrayBits(glArrayBits_t bits)
{
    if (gls.array_bits != bits) {
        gl_backend->array_bits(bits);
        gls.array_bits = bits;
    }
}

static inline void GL_ForceMatrix(const GLfloat *matrix)
{
    gl_backend->load_matrix(GL_MODELVIEW, matrix);
    gls.currentmatrix = matrix;
}

static inline void GL_LoadMatrix(const GLfloat *matrix)
{
    if (gls.currentmatrix != matrix) {
        gl_backend->load_matrix(GL_MODELVIEW, matrix);
        gls.currentmatrix = matrix;
    }
}

static inline void GL_LoadUniforms(void)
{
    if (gls.u_block_dirty && gl_backend->load_uniforms) {
        gl_backend->load_uniforms();
        gls.u_block_dirty = false;
    }
}

/* Bugs/77 (Codex) — partial UBO upload: refresh only [ofs, ofs+len) of gls.u_block instead of the
 * whole block.  Used by the reflection receiver-mask stamp/un-stamp, which only change m_vp, to skip
 * re-uploading the entire uniform block per model.  The CALLER owns gls.u_block_dirty (it knows the
 * rest of the block is clean). */
void GL_LoadUniformsRange(size_t ofs, size_t len);

static inline glBufferBinding_t GL_BindingForTarget(GLenum target)
{
    switch (target) {
    case GL_ARRAY_BUFFER:
        return GLB_VBO;
    case GL_ELEMENT_ARRAY_BUFFER:
        return GLB_EBO;
    case GL_UNIFORM_BUFFER:
        return GLB_UBO;
    default:
        q_unreachable();
    }
}

static inline void GL_BindBuffer(GLenum target, GLuint buffer)
{
    glBufferBinding_t i = GL_BindingForTarget(target);
    if (i == GLB_EBO) {
        // The index buffer binding belongs to the current VAO.
        if (qglBindBuffer)
            qglBindBuffer(target, buffer);
        gls.currentbuffer[i] = buffer;
    } else if (gls.currentbuffer[i] != buffer) {
        qglBindBuffer(target, buffer);
        gls.currentbuffer[i] = buffer;
    }
}

static inline void GL_BindBufferBase(GLenum target, GLuint index, GLuint buffer)
{
    glBufferBinding_t i = GL_BindingForTarget(target);
    qglBindBufferBase(target, index, buffer);
    gls.currentbuffer[i] = buffer;
}

static inline void GL_ClearDepth(GLfloat d)
{
    if (qglClearDepthf)
        qglClearDepthf(d);
    else
        qglClearDepth(d);
}

static inline void GL_DepthRange(GLfloat n, GLfloat f)
{
    if (qglDepthRangef)
        qglDepthRangef(n, f);
    else
        qglDepthRange(n, f);
}

#define GL_Color(r, g, b, a) gl_backend->color(r, g, b, a)

typedef enum {
    SHOWTRIS_NONE   = 0,
    SHOWTRIS_WORLD  = BIT(0),
    SHOWTRIS_MESH   = BIT(1),
    SHOWTRIS_PIC    = BIT(2),
    SHOWTRIS_FX     = BIT(3),
} showtris_t;

void GL_ForceTexture(glTmu_t tmu, GLuint texnum);
void GL_BindTexture(glTmu_t tmu, GLuint texnum);
/* GL_TEXTURE_2D_ARRAY variants (separate cache) — Surface Materials mold arrays. */
void GL_BindTextureArray(glTmu_t tmu, GLuint texnum);
void GL_ForceTextureArray(glTmu_t tmu, GLuint texnum);
/* Current clamped wall-material anisotropy.  Packed Surface Materials arrays
 * use the same live authority as ordinary BSP textures. */
float GL_SurfaceMaterialArrayAnisotropy(void);
bool  GL_DisplayGammaActive(void);
float GL_DisplayGammaValue(void);
void GL_ForceCubemap(GLuint texnum);
void GL_BindCubemap(GLuint texnum);
void GL_DeleteBuffers(GLsizei n, const GLuint *buffers);
void GL_CommonStateBits(glStateBits_t bits);
void GL_ScrollPos(vec2_t scroll, glStateBits_t bits);
void GL_DrawOutlines(GLsizei count, GLenum type, const void *indices);
void GL_Ortho(GLfloat xmin, GLfloat xmax, GLfloat ymin, GLfloat ymax, GLfloat znear, GLfloat zfar);
void GL_Frustum(GLfloat fov_x, GLfloat fov_y, GLfloat reflect_x);
void GL_TileFrustum(GLfloat fov_x, GLfloat fov_y, GLfloat reflect_x,
                    float tile_x0, float tile_y0, float tile_x1, float tile_y1);
void GL_RotateForViewer(void);
void GL_Setup2D(void);
void GL_Setup3D(void);
void GL_ClearState(void);
void GL_InitState(void);
void GL_ShutdownState(void);

/* Codex Option E P2 — shader prewarm public API.  Compiles a GLSL
 * program permutation by key without drawing anything, so first real
 * draw of that key never blocks on a synchronous compile.  Reuses the
 * same lazy-compile path as `shader_use_program`. */
/* Codex 0i.1 audit 2026-05-28 — canonical shader-cache key derivation.
 * Masks `state` to `GLS_SHADER_MASK` and strips known-invalid bit
 * combinations (currently: any AVFX particle bit clears all mesh bits,
 * because the vertex/fragment generators early-return on particle bits
 * before the MD5/MD2 branches while `create_and_use_program` binds the
 * Skeleton UBO first — the asymmetry produced "Skeleton block not
 * found" link errors + wasted compiles when a key combined both).
 * Use this everywhere a key is derived for HashMap_Lookup / Insert
 * into `gl_static.programs` so lookup and store keys always agree. */
glStateBits_t GL_ShaderCacheKey(glStateBits_t state);
glStateBits_t GL_ShaderRuntimeStateBits(glStateBits_t state);

void GL_PrewarmShaderProgram(glStateBits_t bits);
void GL_PrewarmShaderPrograms(const glStateBits_t *bits, size_t count);
bool GL_ShaderProgramExists(glStateBits_t bits);
/* Evict every cached program built for one Surface Materials specialization
 * slot; returns how many were dropped.  Only keys carrying
 * GLS_AVFX_SURFACE_MATERIALS are affected (Volcloud aliases the same bits). */
int  GL_DropSurfmatSlotPrograms(unsigned slot);
/* AVFX snow conformance: VS+TCS+TES(world tess stages)+FS(provided C4 source). */
GLuint GL_BuildAvfxSnowTessProgram(const char *fs_src);
GLuint GL_BuildAvfxMirrorTessProgram(const char *fs_src);
GLuint GL_BuildAvfxMirrorBaseTessProgram(const char *fs_src);
GLuint R_AvfxSharedTessMaterialProgram(void);
void GL_AvfxPuddlePatchUniformCacheReset(void);
bool GL_AvfxPuddleScreenBodiesWanted(void);

/* Q2PRO-X 1.4 P2 (Option B, 2026-06-07) — async prewarm-only compile/link
 * queue.  A SEPARATE path used only by the shader prewarm for cache-miss
 * source compiles; the accepted create_and_use_program() stays the sync
 * runtime + fallback path, and binary-cache hits stay synchronous.  See
 * src/refresh/shader.c. */
bool GL_PrewarmAsyncCapable(void);
bool GL_ShaderParallelCompileWanted(void);
int  GL_ShaderParallelCompileAutoThreads(void);
unsigned GL_ShaderBinarySchemaVersion(void);   /* G0b diagnostics (shader.c) */
void GL_PrewarmAsyncBeginPass(void);
bool GL_PrewarmAsyncPassActive(void);
int  GL_PrewarmAsyncInflight(void);
int  GL_PrewarmAsyncCap(void);
int  GL_PrewarmAsyncCollectKeys(glStateBits_t *out_keys, int capacity);
int  GL_PrewarmAsyncSubmit(glStateBits_t bits);   /* 1 = inflight, 0 = done sync */
int  GL_PrewarmAsyncPollFinish(void);             /* returns # finished this call */
void GL_PrewarmAsyncEndPass(void);                /* block-drain any remaining */
void GL_PrewarmAsyncGetStats(bool *capable, bool *pass_on, int *submitted,
                             int *peak, int *serial_fb, const char **reason);
void GL_PrewarmAsyncGetStats2(int *cap_resolved, const char **cap_src,
                             uint64_t *sum_task_us, uint64_t *longest_us,
                             int *poll_cycles, int *zero_polls, uint64_t *drain_us);
void GL_PrewarmStageSourceAudit(const glStateBits_t *keys, int count,
                             int *out_total, int *out_unique_vs, int *out_unique_fs);
int  GL_PrewarmAsyncStageReused(void);   /* P2.1 — stage compiles avoided by reuse last pass */

/* Q2PRO-X 1.4 persistent shader binary cache — Family B (named dedicated AVFX
 * pass programs in main.c).  See src/refresh/shader.c.  Try-load returns a
 * linked program (caller still does its own uniform/VAO setup) or 0 to compile
 * from source; set the retrievable hint before linking the source program;
 * save after a successful link. */
GLuint GL_ShaderBinaryTryLoadNamed(const char *id, const char *vsrc, const char *fsrc);
void GL_ShaderBinarySaveNamed(const char *id, GLuint program, const char *vsrc, const char *fsrc);
void GL_ShaderBinaryRetrievableHint(GLuint program);
void GL_ShaderBinarySaveCurrentStateBitsPostDraw(glStateBits_t bits);
void GL_PrewarmStatsReset(void);
void GL_PrewarmStatsGet(int *attempted, int *compiled_new, int *already_cached,
                       int *failed, unsigned *total_us, unsigned *longest_us);

/* HFS-A1 (TZ 2026-06-07 heavy-fragment cold-compile optimization) — top-N
 * slowest SOURCE-COMPILED prewarm programs from the last cold pass.  Binary-cache
 * hits and already-cached lookups are excluded (they do no compile work).  Timing
 * is submit-to-finish wall per program (the reliable metric under drivers that
 * defer VS/FS work to link/status-query time); there is no per-stage split. */
typedef struct {
    glStateBits_t key;        /* effective GL_ShaderCacheKey */
    unsigned      task_us;    /* wall-clock compile/link for this program */
    uint64_t      vs_hash;    /* FNV-1a of emitted VS GLSL */
    uint64_t      fs_hash;    /* FNV-1a of emitted FS GLSL */
    unsigned      vs_bytes;
    unsigned      fs_bytes;
    unsigned      vs_lines;
    unsigned      fs_lines;
    int           async;      /* 1 = async link path, 0 = serial */
} gl_pw_longest_t;

int  GL_PrewarmLongestGet(gl_pw_longest_t *out, int max);   /* returns count, descending */
/* HFS-A3 — write VS/FS/meta of the single slowest program to
 * baseq2/q2pro-x/shcache/debug_shader_dump/.  `decoded` is the human-readable
 * state-bit string for the meta file (built by the caller).  Returns false and a
 * message if no cold pass has run.  On-demand only. */
bool GL_PrewarmDumpLongest(const char *decoded, char *outmsg, size_t outcap);

/* Codex F1 follow-up — post-prewarm lazy compile diagnostics.  Every
 * shader compile that escapes the prewarm (i.e. happens inside
 * `shader_use_program` during normal rendering) is recorded; reset
 * happens at every prewarm run. */
void GL_LazyCompileStatsReset(void);
void GL_LazyCompileStatsGet(int *count, unsigned *total_us, unsigned *longest_us,
                            glStateBits_t *last_key);
int  GL_LazyCompileRingDump(glStateBits_t *out_keys, unsigned *out_us);

/* Codex Option E P5 — re-evaluate the AVFX state bits (GLS_AVFX_SKY,
 * GLS_AVFX_WATER) on every loaded BSP face so a `cl_avfx` cvar flip
 * applies live without `vid_restart`. */
void R_RecomputeWorldSurfaceStatebits(void);

/* P3-tex — SP liquid swap real-texture resolver.  Returns the lava/water image
 * to draw a warp face with under an active swap (NULL = no swap for this face).
 * *out_to_lava set when a former-water face must render as lava. */
image_t *R_Q2ProX_LiquidSwapFaceImage(const mface_t *surf, bool *out_to_lava);
bool R_Q2ProX_IsWaterSurface(const mface_t *surf);
bool R_Q2ProX_IsLavaSurface(const mface_t *surf);

/* P3-tex — per-frame: recompute world statebits when the SP liquid-swap
 * eligibility changes (latched deathmatch applying after a reload, or a live
 * cvar toggle).  Called from GL_DrawWorld. */
void R_Q2ProX_LiquidSwapFrameCheck(void);

/* Codex Option E — public marker the client / cvar-changed hooks call
 * to request a render warmup at the next safe frame boundary. */
void R_MarkAvfxRenderWarmupDirty(void);

/* Phase 4 (Codex Option A 2026-06-05) — chunked, client-driven shader prewarm.
 * The client loading sequence (CL_PrepRefresh, ca_loading) drives these so a
 * visible "Loading shaders..." progress can be repainted via
 * CL_LoadState(LOAD_SHADERS) — never from inside R_RenderFrame.
 *   Begin returns the total step count (0 = nothing to do / prewarm disabled);
 *   Step performs one program/pass and returns true while work remains;
 *   End finalizes stats and marks the world as prewarmed.
 * GetProgress / ProgressEnabled are read by the loading-screen draw. */
int  R_ShaderPrewarmBegin(const char *reason);
glStateBits_t R_AvfxVolclouds_ResolveShaderState(glStateBits_t raw);
struct cl_avfx_volcloud_shader_shape_s;
bool R_AvfxVolclouds_GetShaderProfile(unsigned slot,
    struct cl_avfx_volcloud_shader_shape_s *out);
bool R_ShaderPrewarmStep(void);
void R_ShaderPrewarmEnd(void);
bool R_ShaderPrewarmGetProgress(int *cur, int *total, const char **label);
bool R_ShaderPrewarmCurrentIsProgram(void);
int  R_ShaderPrewarmGetActiveProgramGroups(const char *const **labels,
                                           int *total_programs);
bool R_ShaderPrewarmProgressEnabled(void);
bool R_ShaderPrewarmShouldRepaint(void);
/* True when a mid-game cvar change (e.g. enabling AVFX) left prewarm work due
 * that the client should run with a visible loading screen. */
bool R_ShaderPrewarmPending(void);

/*
 * gl_draw.c
 *
 */
typedef struct {
    color_t     colors[2]; // 0 - actual color, 1 - transparency (for text drawing)
    bool        scissor;
    float       scale;
    // Q2PRO-X presentation rect: when active, restricts 2D viewport+ortho to a
    // sub-rect of the window for aspect-preserving (pillarbox) desktop fullscreen.
    bool        present_active;
    int         present_x;
    int         present_y;
    int         present_w;
    int         present_h;
} drawStatic_t;

extern drawStatic_t draw;

#if USE_DEBUG
extern qhandle_t r_charset;

void Draw_Stats(void);
void Draw_Lightmaps(void);
void Draw_Scrap(void);
#endif

void GL_Blend(void);


/*
 * gl_images.c
 *
 */

void Scrap_Upload(void);

void GL_InitImages(void);
void GL_ResetCrosshairCache(void);
void GL_ShutdownImages(void);
void GL_SetTextureSmoothing(bool smooth);   /* TZ 2026-07-06 — live AVFX moon/earth per-body texture smoothing; target texture must be bound on the active TMU */
void R_AvfxBuildSnowflakeAtlas(int forms, int tile_px);
bool R_AvfxSnowflakeAtlasInfo(int *out_forms, int *out_grid, int *out_tile);
void R_AvfxReleaseSnowflakeAtlas(void);

bool GL_InitFramebuffers(void);
bool GL_NeedPostProcess(void);
bool R_BindAdaptation(void);

extern cvar_t *gl_intensity;

/*
 * gl_tess.c
 *
 */
#define TESS_MAX_VERTICES   6144
#define TESS_MAX_INDICES    (3 * TESS_MAX_VERTICES)

/* World batch primitive/source.  TRIANGLES streams indices into the world VBO;
 * PATCHES streams control-vertex indices into the dedicated WGL SP-Geo patch
 * VBO and draws GL_PATCHES.  GL_DrawFace flushes when this changes so eligible
 * and ineligible faces never share a batch. */
#define GL_PRIM_TRIANGLES    0
#define GL_PRIM_PATCHES      1
#define GL_PRIM_WATER_CPU    2

typedef struct {
    GLfloat         vertices[VERTEX_SIZE * TESS_MAX_VERTICES];
    glIndex_t       indices[TESS_MAX_INDICES];
    GLuint          texnum[MAX_TMUS];
    int             numverts;
    int             numindices;
    glStateBits_t   flags;
    int             primitive;   /* GL_PRIM_TRIANGLES / PATCHES / WATER_CPU */
} tesselator_t;

extern tesselator_t tess;

void GL_Flush2D(void);
void GL_FlushInverse2D(void);
void GL_UploadInverseReticle(GLuint texture, const byte *rgba, int width, int height, byte *weights, bool bitmap);
void GL_StartupIntroMenuShutdown(void);
void GL_DrawParticles(void);
void GL_DrawAvfxOverlays(void);
/* EGL/ANGLE can defer the exact lightning cloud-illumination bloom-shell
 * executable until its first fragment-producing overlay draw.  Materialise
 * that production state during the visible map preparation; native WGL is a
 * strict no-op. */
bool GL_AvfxWarmCloudIllumFirstDraw(glStateBits_t *state_out);
/* Q2PRO-X 1.5 — the shared per-vertex puddle solid-relief conform authority
 * (definition in tess.c).  Puddle body/ring emitters and the mesh.c/main.c
 * reflection/stencil/sky/planet receivers all route their world positions
 * through this so their displaced footprints match exactly.  Returns true and
 * displaces `point` onto the relief when the overlay is SOLID_CONFORM-tagged and
 * conformance is effective; otherwise leaves `point` unchanged. */
bool R_AvfxConformOverlayPoint(const r_avfx_overlay_t *ov, vec3_t point);
/* True when solid conform is EFFECTIVE for this overlay this frame (flag +
 * generation match + FrameEffective + architecture).  Every consumer's
 * unlifted-vs-lifted base decision must use this, not the raw flag. */
bool R_AvfxOverlaySolidConformActive(const r_avfx_overlay_t *ov);
extern int avfx_puddle_conformed_last;
extern int avfx_puddle_unresolved_last;
extern int avfx_puddle_screen_bodies_last;
extern int avfx_puddle_screen_fallback_last;
extern int avfx_puddle_screen_rings_last;
extern int avfx_puddle_screen_ring_fallback_last;
extern int avfx_puddle_screen_desc_last[2];
extern int avfx_puddle_screen_occupied_last[2];
extern int avfx_puddle_screen_indices_last[2];
extern int avfx_puddle_screen_tile_px_last[2];
extern uint64_t avfx_puddle_screen_prepare_us_last;
extern uint64_t avfx_puddle_screen_build_us_last[2];
extern uint64_t avfx_puddle_screen_upload_us_last[2];
extern uint64_t avfx_puddle_screen_draw_us_last[2];
extern uint64_t avfx_overlay_pass_us_last[7];
extern int avfx_legacy_ring_count_last;
extern int avfx_legacy_ring_water_last;
extern int avfx_legacy_ring_solid_last;
extern int avfx_legacy_ring_vertices_last;
extern int avfx_water_ring_instanced_last;
extern int avfx_water_ring_fallback_last;
extern uint64_t avfx_water_ring_prepare_us_last;
extern uint64_t avfx_water_ring_draw_us_last;
void GL_DrawAvfxSnowPatches(void);
void GL_DrawAvfxFlakes(void);
/* Q2PRO-X AVFX Perf P3C 2026-05-10 — GPU-instanced bulk snow draw.
 * Returns true if the instanced path took the draw (caller skips
 * legacy CPU path); false to defer.  Defined in main.c. */
bool GL_DrawAvfxSnowInstanced(void);
void GL_DrawAvfxMistBillowsSkyPass(void);
/* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam draw.
 * Drains glr.fd.avfx_foam_anims through the foam-anim shader.
 * Silently no-ops when the queue is empty or caps are missing.
 * Defined in main.c. */
void GL_DrawAvfxFoamAnim(void);
/* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated dust draw.
 * Drains glr.fd.avfx_dust_emitters through the dust-anim shader
 * (one record per active puddle decal, expanded to a static
 * 24-speck mesh on the GPU).  Silently no-ops when the queue is
 * empty or caps are missing.  Defined in main.c. */
void GL_DrawAvfxDustAnim(void);
int  GL_GetAvfxSnowBlanketTexnum(void);
int  GL_GetAvfxSnowSurfaceTexnum(int style);    /* TZ 2026-06-22 — style 0=classic, 1..20 reference tiles */
int  GL_GetAvfxSelectedSnowSurfaceTexnum(void); /* reads cl_avfx_snow_surface_style live */
void GL_AvfxResetSnowBlanketCache(void);   /* renderer-restart cache reset (PO Bugs/66; also style tiles) */
void GL_DrawAvfxRunoffStreams(void);
void GL_DrawAvfxFlowSheets(void);
void GL_DrawBeams(void);
void GL_DrawTrailQuads(const vec4_t plane, float strength);
void GL_TrailTexture(void);
static inline void GL_TrailUV(trail_tile_t tile, float uv[4])
{
    // One texel of separation at the tile boundaries.
    uv[0] = ((tile % 4) + 0.005f) * 0.25f;
    uv[1] = ((tile / 4) + 0.005f) * 0.50f;
    uv[2] = uv[0] + 0.99f * 0.25f;
    uv[3] = uv[1] + 0.99f * 0.50f;
}
void GL_DrawProjectileBeamsReflection(const vec4_t plane, float strength);
void GL_DrawProjectileParticlesReflection(const vec4_t plane, float strength);
void GL_DrawProjectileSpritesReflection(const vec4_t plane, float strength);
/* Observed dynamic-reflection submissions for the current rendered frame. */
void R_AvfxDynamicReflectionFrameBegin(void);
extern unsigned q2px_reflection_alias_submitted;
extern unsigned q2px_reflection_particles_submitted;
extern unsigned q2px_reflection_particle_draws;
extern unsigned q2px_reflection_sprites_submitted;
extern unsigned q2px_reflection_beams_submitted;
extern unsigned q2px_reflection_captures;
extern uint64_t q2px_reflection_alias_total;
extern uint64_t q2px_reflection_particles_total;
extern uint64_t q2px_reflection_particle_draws_total;
extern uint64_t q2px_reflection_sprites_total;
extern uint64_t q2px_reflection_beams_total;
extern uint64_t q2px_reflection_captures_total;
void GL_DrawFlares(void);

void GL_BindArrays(glVertexArray_t va);
void GL_RebindArrays(glVertexArray_t va);
void GL_RestoreEngineVertexArrays(void);

/* Q2PRO-X 2026-08-09 — startup-Intro present trace (Codex review §5).
 * Implemented in main.c, called from the private compositor in draw.c. */
bool R_StartupIntroTrace_Active(void);
bool R_StartupIntroTrace_SkipRestore(void);
void R_StartupIntroTrace_Stage(int slot);
void R_StartupIntroTrace_VerifyState(void);
void GL_LockArrays(GLsizei count);
void GL_UnlockArrays(void);
void GL_DrawIndexed(showtris_t showtris);
void GL_InitArrays(void);
void GL_ShutdownArrays(void);

void GL_Flush3D(void);
void GL_ResetFlush3DDiag(void);
extern unsigned r_tess_diag_flush3d_long_us_last;
extern unsigned r_tess_diag_flush3d_state_us_last;
extern unsigned r_tess_diag_flush3d_tex_us_last;
extern unsigned r_tess_diag_flush3d_draw_us_last;
extern unsigned r_tess_diag_flush3d_indices_last;
extern unsigned r_tess_diag_flush3d_verts_last;
extern unsigned r_tess_diag_flush3d_array_last;
extern unsigned r_tess_diag_flush3d_tex0_last;
extern unsigned r_tess_diag_flush3d_lm_last;
extern unsigned long long r_tess_diag_flush3d_state_last;
extern unsigned long long r_tess_diag_flush3d_shader_state_last;

void GL_AddAlphaFace(mface_t *face);
void GL_AddSolidFace(mface_t *face);
/* Replay an already-visible solid face without re-registering it in reflection
 * inventories.  Used by late material compositors that reuse the exact BSP
 * draw path while remaining side-effect free. */
void GL_AddSolidFaceReplay(mface_t *face);
bool R_AvfxWorldHasTransparentRealisticWater(void);
void GL_DrawAlphaFaces(void);
void GL_DrawSolidFaces(void);
void GL_DrawSolidFacesSkyLast(void);
void GL_ClearSolidFaces(void);
/* Bugs/91 — isolate the forward frame's alpha chain around a NESTED world walk.
 * The chain runs through mface_t::next, so a nested walk re-adding a face that
 * is already in it makes the chain cyclic and GL_DrawAlphaFaces loops forever
 * (black-screen hang / driver fault).  See GL_PushAlphaFaceScope in tess.c. */
void GL_PushAlphaFaceScope(void);
void GL_PopAlphaFaceScope(void);

/*
 * gl_world.c
 *
 */
void GL_DrawBspModel(mmodel_t *model);
void GL_DrawBspModelsReflected(void);
void GL_DrawWorld(void);
void GL_PrintWorldLightReuse(void);
void GL_InvalidateWorldLights(void);
/* Latched immediately after the forward world's own skybox draw, before any
 * nested AVFX pass can reuse the shared sky-face collector. */
/* TZ 2026-07-10 (AVFX Mirror Surfaces P2) — draw the world through proj*(view*Rm).
 * Receiver-face-adjacent BSP clusters own a stable capture PVS; the ordinary
 * player PVS and forward frustum do not clip reflected content.  Caller owns
 * the target FBO, CCW winding, viewport and state restore. */
typedef void (*r_reflected_world_sky_callback_t)(void *opaque);
void GL_DrawWorldReflected(const GLfloat *mirror_view,
                           const int *receiver_faces, int num_receiver_faces,
                           r_reflected_world_sky_callback_t sky_complete,
                           void *sky_opaque);

/* Shared alias-layer replay for off-screen planar captures.  It reproduces the
 * accepted direct/puddle order: opaque bases, alpha-list visual tint companions,
 * then held weapons.  The caller supplies only category/ownership filtering. */
typedef bool (*r_alias_capture_filter_t)(const entity_t *ent,
                                         const model_t *model,
                                         void *opaque);
void R_AvfxDrawAliasCaptureLayers(r_alias_capture_filter_t filter, void *opaque);
void R_AvfxDrawProjectileAlphaCaptureLayers(r_alias_capture_filter_t filter,
                                             void *opaque);

/* G3 (TZ 2026-05-26) — non-stalling per-pass GPU timers (GL_TIME_ELAPSED,
 * ring-buffered, cvar gl_gpu_timers, capability-gated).  See main.c. */
typedef enum {
    GPUT_WORLD,
    GPUT_MATERIAL,
    GPUT_VOLCLOUDS,
    GPUT_FLASHLIGHT_SHADOW,
    /* Q2PRO-X Bugs/77 2026-06-29 (Codex FPS-perf TZ) — active AVFX reflection /
     * overlay / postprocess passes, to localise the flat-FPS CPU<->GPU serialization.
     * Wrap the ACTIVE in-scene replay calls (NOT the dead FBO_MODEL_MIRROR path). */
    GPUT_REFLECT_CAPTURE,
    GPUT_PUDDLE_MODEL_REFLECT,
    GPUT_WATER_MODEL_REFLECT,
    GPUT_OVERLAYS,
    GPUT_POSTPROCESS,
    /* AVFX Mirror Surfaces (TZ 2026-07-10) — split the mirror cost into the
     * arbitrary-normal SSR receiver draw, the P2 reflected planar capture and
     * the P2 receiver composite, so the freeze diagnosis has a real GPU-side
     * (not CPU issue-time) measurement per Codex §4. */
    GPUT_MIRROR_SSR,
    GPUT_MIRROR_PLANAR_CAPTURE,
    GPUT_MIRROR_COMPOSITE,
    /* AVFX Black Hole (TZ 2026-07-15) — the binding budget is stated per stage
     * (field generation vs composition vs total), so measure them separately.
     * STAGE = the deep-background staging draw, FIELD = the bounded march and
     * resolve, COMPOSITE = the wet-reflection black-hole contribution. */
    GPUT_BLACKHOLE_STAGE,
    GPUT_BLACKHOLE_FIELD,
    GPUT_BLACKHOLE_COMPOSITE,
    /* TZ 2026-07-30 (Performance & Budget HUD) - AVFX surface grass owns a
     * dedicated instanced draw, so its GPU cost CAN be isolated honestly.  This
     * measures the existing pass; it does not add one. */
    GPUT_AVFX_GRASS,
    /* PCE-1 2026-08-28 (dispatch C) - Contact surface pass and Contact model
     * reflection replay measured on the GPU side, separately from OVERLAYS. */
    GPUT_CONTACT_SURFACE,
    GPUT_CONTACT_REFLECT,
    GPUT_CONTACT_WOUNDS,
    GPUT_AVFX_FOLIAGE,
    GPUT_COUNT
} glGpuTimerSlot_t;
void GL_GpuTimerBegin(glGpuTimerSlot_t slot);
unsigned GL_GpuTimerLastUs(glGpuTimerSlot_t slot);
void GL_GpuTimerEnd(void);
/* Record a raw/custom GL submission made inside the active timer scope.  The
 * renderer's normal batched path is counted through c.batchesDrawn; dedicated
 * AVFX passes often submit qglDraw* directly and must report that work too. */
void GL_GpuTimerMarkWork(unsigned submissions);
/* Nesting-safe pair: End only closes what this Begin actually opened, so a
 * nested pass cannot truncate the outer stage's measurement. */
bool GL_GpuTimerBeginScoped(glGpuTimerSlot_t slot);
void GL_GpuTimerEndScoped(bool started);
void GL_GpuTimersFrame(void);
void GL_GpuTimersShutdown(void);
void GL_GpuTimersReportToFile(qhandle_t f);
void R_PrintAvfxGpuTimers(void);
/* Last-ready GPU time (ns) for a slot; 0 if unavailable.  Nonblocking (the ring
 * harvest in GL_GpuTimersFrame checks availability).  Used by the mirror
 * benchmark to collect per-mode GPU-time distributions. */
unsigned GL_GpuTimerLastNs(glGpuTimerSlot_t slot);
bool gl_gpu_timers_enabled_for_diag_(void);

/* TZ 2026-07-30 (Performance & Budget HUD) — refresh-internal side of the typed
 * telemetry seam declared in `refresh/q2prox_perf_telemetry.h`.  Implemented in
 * main.c and consumed by the CPU-interval owners in tess.c / main.c / shader.c.
 *
 * `CpuTimingWanted` is the UNION gate that replaces each producer's private
 * `cl_avfx_perf` lookup: one clock-read pair now serves both consumers.
 * `ManualPerfOn` keeps the manual diagnostic's storage writes exactly as
 * before, so `cl_avfx_perf_snapshot` still reports values frozen at the last
 * `cl_avfx_perf 1` frame; `PublishProducer` writes the HUD's separate storage.
 * With neither consumer active every one of these is a single branch. */
bool R_PerfTelemetry_CpuTimingWanted(void);
bool R_PerfTelemetry_ManualPerfOn(void);
bool R_PerfTelemetry_HudCpuWanted(void);
void R_PerfTelemetry_CountDraw(int producer, int draws);
void R_PerfTelemetry_PublishProducer(int producer, uint64_t us, int count);
bool R_PerfTelemetry_LightingWanted(void);
void R_PerfTelemetry_PublishLighting(const q2px_perf_lighting_t *src);
/* Bugs/77 — tiny stencil-only reflection face-mask program (avoids the shared-UBO upload in
 * the puddle/water reflection stamp/un-stamp).  Defined in main.c, used by mesh.c. */
GLuint R_AvfxReflectMaskProgram(GLint *out_vp_loc);
void   R_AvfxReflectMaskDropCache(void);
void   R_AvfxReflectMaskDraw(const GLfloat *uvp, const GLfloat *verts, int recv_verts,
                             bool clear, GLuint stencil_mask, GLuint stencil_ref);
void   R_AvfxReflectMaskClearBits(GLuint stencil_mask);

extern unsigned r_world_diag_markleaves_us_last;
extern unsigned r_world_diag_marklights_us_last;
extern unsigned r_world_diag_clear_sky_us_last;
extern unsigned r_world_diag_setup_us_last;
extern unsigned r_world_diag_traverse_us_last;
extern unsigned r_world_diag_geo_us_last;
extern unsigned r_world_diag_lightmaps_us_last;
extern unsigned r_world_diag_drawsolid_us_last;
extern unsigned r_world_diag_flushsolid_us_last;
extern unsigned r_world_diag_skybox_us_last;
extern unsigned r_world_diag_sky_overlays_us_last;
void GL_SampleLightPoint(vec3_t color);
/* Render-frame only: traverses glr.ents.bmodels and refreshes glr.lightpoint. */
bool GL_QueryLightPoint(const vec3_t origin);
void GL_LightPoint(const vec3_t origin, vec3_t color);

/* 2026-05-31 — AVFX dedicated stars geometry pass.
 *
 * `R_DrawAvfxStarsPass` is invoked from `GL_DrawWorld` immediately
 * after `R_DrawSkyBox` (and after the GLS_AVFX_SKY composite has
 * already painted the procedural sky body), but before bloom resolve.
 * It uploads the CPU instance array prepared by
 * `CL_AVFX_GetStarsPassInstances` and emits one instanced-quad draw
 * with stencil-test == AVFX_STENCIL_BIT_SKY so star pixels only land
 * on real rendered SURF_SKY area.
 *
 * Stencil mark is written by `R_DrawSkyBox` when the active render
 * target has stencil.  win32wgl can expose a stencil-less window
 * backbuffer on some drivers; in that case GL_BindFramebuffer forces
 * the scene FBO, whose depth/stencil renderbuffer is GL_DEPTH24_STENCIL8,
 * so the same sky-mask discipline remains available without changing
 * the user-visible render path. */
#define AVFX_STENCIL_BIT_SKY  0x01
#define AVFX_STENCIL_BIT_SHIP AVFX_STENCIL_OWNER_SHIP /* TZ 2026-07-07 — AVFX celestial ships stamp sky
                                        pixels they cover; the later star/comet/meteor
                                        sky passes skip them so ships occlude those.
                                        MUST NOT reuse 0x02 (mesh.c
                                        Q2PROX_STENCIL_BIT_PUDDLE_REFLECT) or 0x04
                                        (…_FACE) or 0x08 (mesh.c CEL_STENCIL_BIT):
                                        0x02 collided with the puddle/water model
                                        reflection receiver and silently killed item
                                        (weapon/armor/ammo) reflections, because the
                                        widened celestial test masks (SKY|SHIP) then
                                        tested the reflect bit on every frame. 0x10 is
                                        the first free bit. */
#define AVFX_STENCIL_BIT_REFLECT_RECV AVFX_STENCIL_OWNER_PUDDLE_REFLECT   /* TZ 2026-07-08 — mirror of mesh.c's
                                        Q2PROX_STENCIL_BIT_PUDDLE_REFLECT (0x02), the
                                        puddle/water reflection RECEIVER bit.  Exposed
                                        here so the AVFX sky passes (trains / particles /
                                        comets) can test it — instead of AVFX_STENCIL_BIT_SKY
                                        — when re-rendered as a puddle/water reflection
                                        (r_avfx_sky_reflect_active).  Same value; keep in
                                        sync with mesh.c. */
/* TZ 2026-07-08 — AVFX CELESTIAL reflections (sky meteors + comets in puddles/water).
 * When set by R_AvfxDrawCelestialReflections (mesh.c), the sky billboard passes render
 * with the mirrored view already loaded in glr.viewmatrix and clip to the reflection
 * receiver bit (0x02) instead of the on-screen sky bit.  Read by main.c's sky passes. */
extern int r_avfx_sky_reflect_active;
extern int r_avfx_sky_reflect_water_mode;      /* water-only quality LOD; puddles stay unchanged */
extern int r_avfx_sky_reflect_draws;          /* sky-dome mirror billboards — cl_avfx_info "sky_dr" */
extern int r_avfx_sky_reflect_impact_draws;   /* impact-bolide mirror draws — cl_avfx_info "imp_dr" */
extern int r_avfx_sky_reflect_planet_draws;   /* Earth/Moon disk reflection draws — cl_avfx_info "pl_dr" */
extern int r_avfx_sky_reflect_planet_receivers; /* puddle/water receivers accepted for Earth/Moon — "pl_recv" */
extern float r_avfx_sky_reflect_distort_amt;    /* liquid-ripple amount for sky reflections (0 on-screen) */
extern float r_avfx_sky_reflect_distort_speed;  /* liquid-ripple speed for sky reflections */
extern float r_avfx_sky_reflect_strength;       /* reflection strength for sky (meteor/comet) reflections (1 on-screen) */
extern int r_avfx_sky_reflect_puddles;        /* puddle receivers stamped for sky reflection — "sky_pud" */
extern int r_avfx_sky_reflect_puddles_seen;   /* horizontal puddle overlays visible — "sky_pud" denominator */

bool R_AvfxShipBeginBloomMRT(void);   /* AVFX ship sky sub-pass → scene+bloom MRT (erase star bloom) */
void R_AvfxShipEndBloomMRT(void);
/* Raw AVFX scene-colour passes (stars/meteors/comets/grass/...) that bypass
 * GL_StateBits must route back to COLOR0 only before drawing, or a live volfog
 * MRT draw-buffer list (sticky per-FBO on native win32wgl) corrupts them. */
void R_AvfxBindSceneColorDrawBuffer_(void);
/* Opaque raw world geometry which must also occlude the packed-depth consumers
 * (volumetric fog / the pre-water depth snapshot).  Falls back to COLOR0 only
 * when the scene has no live packed-depth attachment. */
void R_AvfxBindSceneColorDepthDrawBuffers_(void);
bool R_AvfxMirrorModelAttachmentMap(GLenum *color, GLenum *bloom);
/* Bind ONLY the scene bloom attachment (COLOR1) as draw buffer 0, so a fragment
 * program's location-0 output lands in the bloom MRT.  Returns false (and binds
 * nothing) when the bloom attachment is unavailable (no keepalive / BLIT / TILED
 * render-scale).  Pair every success with R_AvfxBindSceneColorDrawBuffer_(). */
bool R_AvfxBindSceneBloomDrawBuffer_(void);
/* Bind scene colour+bloom together for a shader with location-0/1 outputs.
 * Used by reflected Sun-plasma consumers after their final receiver transform;
 * false means the caller must fall back to COLOR0-only. */
bool R_AvfxBindSceneColorBloomDrawBuffers_(void);
void R_AvfxStarsPass_DropCache(void);
bool R_AvfxStarsPass_BindIfNeeded(void);
/* No-preset AVFX bootstrap: force re-upload on next draw. */
void R_AvfxStarsPass_ForceUploadNext(void);
void R_DrawAvfxStarsPass(void);
void R_AvfxStarsPass_RefreshActiveKeepalive(void);
bool R_AvfxStarsPass_HasStencilMask(void);   /* true when a default/FBO stencil path can back the pass */
bool R_AvfxSkyStencil_DrawTargetAvailable(void);
int  R_AvfxStarsPass_DrawnCount(void);       /* last-frame drawn count for diag */

/* P1k-M1 2026-06-02 — AVFX celestial meteors / comets dedicated pass.
 * Same stencil bit as stars (Codex M1 binding rule #3:
 * AVFX_STENCIL_BIT_SKY shared, no new stencil bit allocated).  Two
 * draw functions: `R_DrawAvfxMeteorTrainsPass` walks the train pool
 * (post-burnup fading streaks), `R_DrawAvfxMeteorsPass` walks the
 * live meteor pool (instanced quad billboards aligned to
 * end_dir-start_dir).  Both gated on `glr.avfx_meteors_pass_alive`.
 * `R_AvfxMeteors_RefreshActiveKeepalive` handles cvar dirty / wipe
 * lifecycle.  `R_AvfxMeteorsPass_RefreshActiveKeepalive` sets the
 * draw keep-alive (wanted && ready, additionally view-gated by the renderer for
 * underwater refdefs; active target stencil is checked at draw time).
 * `R_AvfxSkyStencil_RefreshActiveKeepalive`
 * recomputes the shared sky-stencil helper (Q-F1 binding). */
bool R_AvfxMeteorsPass_BindIfNeeded(void);
void R_AvfxMeteorsPass_DropCache(void);
void R_DrawAvfxMeteorsPass(void);
void R_DrawAvfxMeteorTrainsPass(void);
void R_DrawAvfxMeteorParticlesPass(void);
int  R_AvfxMeteorParticlesPass_DrawnCount(void);
void R_DrawAvfxMeteorImpactsPass(void);
void R_DrawAvfxMeteorImpactsTailPass(void);
void R_DrawAvfxMeteorSkyHeadsPass(void);
bool R_AvfxMeteorSkyHeadsPass_BindIfNeeded(void);
void R_AvfxMeteorSkyHeadsPass_DropCache(void);
void R_DrawAvfxMeteorImpactShimmerPass(void);
bool R_AvfxMeteorImpactShimmerPass_BindIfNeeded(void);
void R_AvfxMeteorImpactShimmerPass_DropCache(void);
/* P1j-CM1 Phase 3 2026-06-04 — AVFX comets pass. */
void R_DrawAvfxCometsPass(void);
bool R_AvfxCometsPass_BindIfNeeded(void);
void R_AvfxCometsPass_DropCache(void);
int  R_AvfxMeteorImpactsPass_DrawnCount(void);
void R_AvfxMeteorImpactsPass_RefreshActiveKeepalive(void);
void R_AvfxMeteorImpactsPass_DropCache(void);
bool R_AvfxMeteorImpactsPass_BindIfNeeded(void);
void R_AvfxMeteors_RefreshActiveKeepalive(void);
void R_AvfxMeteorsPass_RefreshActiveKeepalive(void);
void R_AvfxSkyStencil_RefreshActiveKeepalive(void);
int  R_AvfxMeteorsPass_DrawnCount(void);     /* last-frame drawn count for diag */

/*
 * gl_sky.c
 *
 */
void R_AddSkySurface(const mface_t *surf);
void R_ClearSkyBox(void);
typedef struct {
    float mins[2][6], maxs[2][6];
    vec3_t matrix[3];
    int faces;
} glSkyScope_t;
void R_SaveSkyBoxScope(glSkyScope_t *scope);
void R_RestoreSkyBoxScope(const glSkyScope_t *scope);
/* P1j-B 2026-05-23 — current sky-face accumulator value for AVFX
 * lighting outdoor gate.  Returns the most recent `skyfaces` count
 * (the count of sky polygons added since the last `R_ClearSkyBox`).
 * Called from `shader_setup_3d` BEFORE `R_ClearSkyBox` runs for this
 * frame, so the value reflects the PREVIOUS frame's accumulation —
 * acceptable because the AVFX side low-passes the signal over ~300 ms. */
int R_AvfxGetSkyVisibility(void);

/* P1j-C 2026-05-23 — project a world-space direction (unit vector or
 * any non-zero direction, e.g. sun_dir from the AVFX celestial struct)
 * to normalized screen coordinates [0..1] using the current view
 * axes + FOV (`glr.viewaxis[0..2]`, `glr.fd.fov_x/y`).  Returns true
 * when the direction is in front of the camera (forward dot > tiny
 * epsilon), false when it's behind (in which case the screen
 * coordinates are clamped to (0.5, 0.5) and `out_fwd_dot` is set).
 *
 * Public so AVFX code (which must not include `gl.h`) can compute
 * sun screen position for god rays without reaching into `glr`. */
bool R_ProjectWorldDirToScreen(const float dir[3],
                               float *out_screen_x,
                               float *out_screen_y,
                               float *out_fwd_dot);
void R_DrawSkyBox(void);
/* TZ 2026-07-15 (AVFX Black Hole) — all six sky faces at full extent with the
 * caller's virtual camera, for the field's deep-background staging.  Bypasses the
 * forward frame's screen-space skymins/skymaxs and never touches the SKY stencil. */
glStateBits_t R_AvfxSkyBox_ComputeStateBits(void);
void R_RotateForSky(void);
void R_SetSky(const char *name, float rotate, bool autorotate, const vec3_t axis);
void R_ShutdownSkyImages(void);   /* HDR-era GL-static-latch audit 2026-06-10 */

/*
 * gl_mesh.c
 *
 */
void GL_DrawAliasModel(const model_t *model);
void GL_DrawAliasModelDeferredCel(const model_t *model);
void GL_DrawAliasModelCel(const model_t *model);
void R_AvfxPuddleModelReflections_BeginFrame(void);
void R_AvfxDrawPuddleModelReflections(void);
void R_AvfxDrawContactBloodModelReflections(void);
/* TZ 2026-06-26 (phase 2) — BSP water model reflections.  AddFace is called from
 * tess.c per visible water face during world traversal; the draw pass runs right
 * after the puddle pass (world-depth slot, before opaque alias entities). */
void R_AvfxWaterReflectAddFace(const mface_t *face);
/* Bugs/91 — scope a nested reflected world walk out of this frame's water
 * receiver list (see R_AvfxWaterReflectPushScope in mesh.c). */
int  R_AvfxWaterReflectPushScope(void);
void R_AvfxWaterReflectPopScope(int saved);
void R_AvfxDrawWaterModelReflections(void);
void R_AvfxDrawDynamicReceiverReflections(bool water_mode);
/* TZ 2026-07-09 / PO 2026-07-10 — expose the collected visible BSP water faces as
 * flat receivers (centroid + up-normal + in-plane axes + per-axis half-extents) so
 * the AVFX Planet Reflection module reflects Earth/Moon in water like puddles. */
int  R_AvfxWaterReflectReceiverCount(void);
bool R_AvfxWaterReflectGetReceiver(int index, vec3_t origin, vec3_t normal,
                                   vec3_t axis_u, vec3_t axis_v,
                                   float *ru_out, float *rv_out);
/* Codex #2 — actual face polygon (world verts + centroid) for exact clipping. */
int  R_AvfxWaterReflectGetFacePolygon(int index, vec3_t centroid,
                                      vec3_t *verts, int max_verts);
/* Exact animated triangle sheet used by visible WGL tessellated water.  The
 * compact output is xyz + the canonical analytic smooth wave normal (6 floats
 * per vertex); zero selects the normal flat-face fallback. */
int  R_AvfxWaterReflectEmitTessVertices(int index, vec_t *dst, int capacity);
/* TZ 2026-07-08 / Bugs/89 — AVFX celestial reflections into the same puddle
 * (water_mode=false) / water (water_mode=true) receiver.  planets_only=false is
 * the early world-depth slot for sky meteors/comets; planets_only=true is the
 * late pass for Earth/Moon after wet overlays, so the puddle material cannot hide
 * the direct clipped planet draw. */
void R_AvfxDrawCelestialReflections(bool water_mode, bool planets_only);
/* TZ 2026-07-08 — Earth/Moon disk reflection (own program), called from the harness. */
#define AVFX_CELESTIAL_REFLECT_BODY_EARTH 0x01
#define AVFX_CELESTIAL_REFLECT_BODY_MOON  0x02
void R_DrawAvfxCelestialBodiesReflection(const vec3_t plane_origin,
                                         const vec3_t plane_normal,
                                         const vec3_t axis_u,
                                         const vec3_t axis_v,
                                         float receiver_radius,
                                         int visible_body_mask,
                                         const vec3_t anchor_origin);

/* AVFX Player Flashlight Dynamic GPU Shadows Phase 2b 2026-05-24 —
 * caster mesh dispatch.  Submits one entity's alias/MD5 mesh geometry
 * into the currently-bound shadow FBO using a single world-space caster
 * program (vec3 a_pos input → gl_Position = u_vp * vec4(a_pos, 1.0)).
 * Issues only depth writes (RGBA8 packed-depth) via the dedicated caster
 * shader; does NOT touch skin, tint, shell, cel-shading, glow, fog,
 * gl_shadows, or highlight overlay state.
 *
 * The dispatcher computes world-space vertex positions CPU-side (MD2
 * frame lerp OR MD5 weighted skinning), uploads them to a shared
 * dynamic VBO + EBO, then submits a single qglDrawElements per mesh.
 * This avoids reliance on the engine's per-model GPU buffers (which
 * are absent when `gl_static.use_gpu_lerp == false`, the default on
 * common ANGLE / win32egl setups that lack SHADER_STORAGE).  CPU cost
 * is bounded by the caster cap × per-mesh vertex count and is
 * negligible (~16 entities × ~500 verts × ~20 ns each = ~150 μs/frame).
 *
 * Caller (R_AvfxFlashlightShadowPass) must:
 *   - bind the caster FBO + set GL state (depth on/write/LEQUAL,
 *     blend off, cull back, color mask all-on);
 *   - bind the caster program + upload u_vp;
 *   - restore engine cache state after the pass.
 *
 * Codex Q-FLS2-P2-2 / P2-3 binding: lives in mesh.c so it can reuse
 * the per-entity setup logic (frame index resolution, MD5 skeleton
 * lerp) without duplicating it.  Codex Q-FLS2-P2-3 explicit "do not
 * call mesh_draw_all directly" satisfied — caster uses its own minimal
 * draw loop. */
struct entity_s;
typedef struct {
    GLuint program;           /* world-space caster program */
    GLuint vao;               /* dedicated VAO — isolates attribute state */
    GLuint vbo;               /* dynamic vec3 position scratch VBO */
    GLuint ebo;               /* dynamic uint16 index   scratch EBO */
    size_t vbo_capacity;      /* current allocated bytes */
    size_t ebo_capacity;
} avfx_flashlight_shadow_caster_resources_t;

bool R_AvfxFlashlightShadowDrawCaster(
        struct entity_s *ent,
        const model_t *model,
        const float *flashlight_vp_mat,
        avfx_flashlight_shadow_caster_resources_t *res,
        int *out_meshes);

/*
 * hq2x.c
 *
 */
void HQ2x_Render(uint32_t *output, const uint32_t *input, int width, int height);
void HQ4x_Render(uint32_t *output, const uint32_t *input, int width, int height);
void HQ2x_Init(void);

/*
 * debug.c
 *
 */
#if USE_DEBUG
void GL_InitDebugDraw(void);
void GL_ShutdownDebugDraw(void);
void GL_DrawDebugObjects(void);
#else
#define GL_InitDebugDraw()      (void)0
#define GL_ShutdownDebugDraw()  (void)0
#define GL_DrawDebugObjects()   (void)0
#endif
