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
#include "avfx_mirror_surfaces.h"
#include "avfx_liquid_planar.h"
#include "refresh/q2prox_bsp_tess.h"
#include "common/q2prox_surface_topology.h"
#include "world_style.h"

tesselator_t tess;

/* Q2PRO-X 1.5 — per-frame count of AVFX puddle vertices displaced onto the WGL
 * tessellated solid relief vs left planar (ref stale / over a gap).  Read by the
 * avfx_puddle_conform_info diagnostic; reset at the start of GL_DrawAvfxOverlays. */
int avfx_puddle_conformed_last;
int avfx_puddle_unresolved_last;
int avfx_puddle_screen_bodies_last;
int avfx_puddle_screen_fallback_last;
int avfx_puddle_screen_rings_last;
int avfx_puddle_screen_ring_fallback_last;
uint64_t avfx_puddle_screen_prepare_us_last;

#define AVFX_PUDDLE_SCREEN_MAX       16384
#define AVFX_PUDDLE_SCREEN_ROWS      16
#define AVFX_PUDDLE_SCREEN_RING      3
#define AVFX_PUDDLE_SCREEN_TILE_PX   16
#define AVFX_PUDDLE_TILE_HEADER_WORDS 8
#define AVFX_PUDDLE_TILE_INDEX_SOFT_MAX (8u * 1024u * 1024u)
#define AVFX_WATER_RING_MAX          16384
#define AVFX_WATER_RING_ROWS         5
#define AVFX_WATER_RING_VERTS        (R_AVFX_RING_STROKE_SEG_MAX * 6)

enum {
    AVFX_PUDDLE_SCREEN_BODY,
    AVFX_PUDDLE_SCREEN_RINGS,
    AVFX_PUDDLE_SCREEN_BATCHES
};

int avfx_puddle_screen_desc_last[AVFX_PUDDLE_SCREEN_BATCHES];
int avfx_puddle_screen_occupied_last[AVFX_PUDDLE_SCREEN_BATCHES];
int avfx_puddle_screen_indices_last[AVFX_PUDDLE_SCREEN_BATCHES];
int avfx_puddle_screen_tile_px_last[AVFX_PUDDLE_SCREEN_BATCHES];
uint64_t avfx_puddle_screen_build_us_last[AVFX_PUDDLE_SCREEN_BATCHES];
uint64_t avfx_puddle_screen_upload_us_last[AVFX_PUDDLE_SCREEN_BATCHES];
uint64_t avfx_puddle_screen_draw_us_last[AVFX_PUDDLE_SCREEN_BATCHES];

typedef struct {
    vec4_t rows[AVFX_PUDDLE_SCREEN_ROWS];
} avfx_puddle_screen_desc_t;

typedef struct {
    vec4_t rows[AVFX_WATER_RING_ROWS];
} avfx_water_ring_inst_desc_t;

static avfx_puddle_screen_desc_t s_avfx_puddle_screen_desc[AVFX_PUDDLE_SCREEN_MAX];
static avfx_puddle_screen_desc_t s_avfx_puddle_ring_desc[AVFX_PUDDLE_SCREEN_MAX];
static GLuint s_avfx_puddle_screen_vao;
static GLuint s_avfx_puddle_screen_vbo;
static GLuint s_avfx_puddle_screen_ebo;

typedef struct {
    avfx_puddle_screen_desc_t *descriptors;
    GLuint descriptor_ssbo[AVFX_PUDDLE_SCREEN_RING];
    GLuint tile_ssbo[AVFX_PUDDLE_SCREEN_RING];
    int descriptor_count;
    int occupied_count;
    int tile_count;
    uint32_t index_count;
    int tile_px;
    int ssbo_index;
    bool replace_cpu;
} avfx_puddle_screen_batch_t;

static avfx_puddle_screen_batch_t s_avfx_puddle_screen_batches[AVFX_PUDDLE_SCREEN_BATCHES] = {
    [AVFX_PUDDLE_SCREEN_BODY]  = { .descriptors = s_avfx_puddle_screen_desc },
    [AVFX_PUDDLE_SCREEN_RINGS] = { .descriptors = s_avfx_puddle_ring_desc },
};

static uint32_t *s_avfx_puddle_tile_counts;
static uint32_t *s_avfx_puddle_tile_offsets;
static uint32_t *s_avfx_puddle_tile_cursor;
static uint32_t *s_avfx_puddle_tile_upload;
static size_t s_avfx_puddle_tile_capacity;
static size_t s_avfx_puddle_tile_upload_capacity;
static bool s_avfx_puddle_screen_prepared;
static bool s_avfx_puddle_screen_perf_on;

static avfx_water_ring_inst_desc_t
    s_avfx_water_ring_desc[AVFX_WATER_RING_MAX];
static GLuint s_avfx_water_ring_vao;
static GLuint s_avfx_water_ring_vbo;
static GLuint s_avfx_water_ring_ebo;
static GLuint s_avfx_water_ring_ssbo[AVFX_PUDDLE_SCREEN_RING];
static int s_avfx_water_ring_count;
static int s_avfx_water_ring_ssbo_index;
static bool s_avfx_water_ring_prepared;
static bool s_avfx_water_ring_replace_cpu;

int avfx_water_ring_instanced_last;
int avfx_water_ring_fallback_last;
uint64_t avfx_water_ring_prepare_us_last;
uint64_t avfx_water_ring_draw_us_last;

#define FACE_HASH_SIZE  256

static mface_t  *faces_head[FACE_HASH_SIZE];
static mface_t  **faces_next[FACE_HASH_SIZE];
static mface_t  *faces_alpha;

unsigned r_tess_diag_flush3d_long_us_last;
unsigned r_tess_diag_flush3d_state_us_last;
unsigned r_tess_diag_flush3d_tex_us_last;
unsigned r_tess_diag_flush3d_draw_us_last;
unsigned r_tess_diag_flush3d_indices_last;
unsigned r_tess_diag_flush3d_verts_last;
unsigned r_tess_diag_flush3d_array_last;
unsigned r_tess_diag_flush3d_tex0_last;
unsigned r_tess_diag_flush3d_lm_last;
unsigned long long r_tess_diag_flush3d_state_last;
unsigned long long r_tess_diag_flush3d_shader_state_last;

void GL_ResetFlush3DDiag(void)
{
    r_tess_diag_flush3d_long_us_last = 0;
    r_tess_diag_flush3d_state_us_last = 0;
    r_tess_diag_flush3d_tex_us_last = 0;
    r_tess_diag_flush3d_draw_us_last = 0;
    r_tess_diag_flush3d_indices_last = 0;
    r_tess_diag_flush3d_verts_last = 0;
    r_tess_diag_flush3d_array_last = 0;
    r_tess_diag_flush3d_tex0_last = 0;
    r_tess_diag_flush3d_lm_last = 0;
    r_tess_diag_flush3d_state_last = 0;
    r_tess_diag_flush3d_shader_state_last = 0;
}

static void flush_2d(bool inverse)
{
    glStateBits_t bits;

    if (!tess.numverts)
        return;

    bits = GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE | tess.flags;
    if (bits & GLS_BLEND_BLEND)
        bits &= ~GLS_ALPHATEST_ENABLE;

    /* Q2PRO-X 1.4 HDR-6B — on a live FP16 (true-HDR scRGB) window surface
     * every 2D/UI batch (console/menu/HUD/crosshair/text) gets the terminal
     * scRGB encode: clamp to 0..1 (no UI HDR-boost), sRGB EOTF, then
     * * paper_white/80 so UI white lands exactly at paper white.  Never set
     * on fixed surfaces -> the 2D pipeline stays byte-identical there. */
    if (gl_static.true_hdr_surface)
        bits |= GLS_SCRGB_ENCODE;

    Scrap_Upload();

    GL_BindTexture(TMU_TEXTURE, tess.texnum[TMU_TEXTURE]);
    GL_BindArrays(VA_2D);
    GL_StateBits(bits);
    GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);
    if (inverse) {
        // Premultiplied white ink: out = coverage * (1 - destination) + (1 - alpha) * destination.
        qglBlendFunc(GL_ONE_MINUS_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA);
    }
    GL_DrawIndexed(SHOWTRIS_PIC);
    if (inverse) qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    c.batchesDrawn2D++;

    tess.numindices = 0;
    tess.numverts = 0;
    tess.texnum[TMU_TEXTURE] = 0;
    tess.flags = 0;
}

void GL_Flush2D(void) { flush_2d(false); }
void GL_FlushInverse2D(void) { flush_2d(true); }

#define PARTICLE_SIZE   (1 + M_SQRT1_2f)
#define PARTICLE_SCALE  (1 / (2 * PARTICLE_SIZE))

/*
=====================
GL_DrawParticles  (Q2PRO-X Phase 3g — sprite_id pass split)

Particles are emitted in TWO sequential passes:

- pass 1: stock (sprite_id == 0) → standard `TEXNUM_PARTICLE`,
          no extra state bits.  Existing visuals unchanged for
          all of vanilla Q2's particle paths.
- pass 2: AVFX shaped (sprite_id > 0) → `GLS_AVFX_PARTICLE_SHAPES`
          state bit so the fragment shader applies a procedural
          mask matching the encoded sprite_id (decoded from
          per-vertex UV offset of `t * 10.0`, invisible to texture
          sampling because TEXNUM_PARTICLE wraps).  Used by the
          AVFX ash preset for non-round flake silhouettes.

A static MAX_PARTICLES-sized bucket pre-sorts each pass to keep
the existing `TESS_MAX_VERTICES / 3` chunking; geometry emit
helper shared between both passes.  The bucket was originally
8192 (matching the pre-2026-05-04 MAX_PARTICLES) but is now sized
to MAX_PARTICLES (32768) so high-quality dense rain + foam don't
truncate at the bucket boundary (PO 2026-05-04 invisible-foam
bug — root-cause fix).
=====================
*/
static void GL_EmitParticleChunk(const particle_t *p, int count,
                                 vec_t *dst_vert, const vec4_t plane,
                                 float strength)
{
    do {
        vec3_t transformed, origin;
        vec_t scale, scale2, dist;
        color_t color;
        VectorCopy(p->origin, origin);
        if (plane) {
            float d = DotProduct(origin, plane) - plane[3];
            VectorMA(origin, -2.0f * d, plane, origin);
        }
        VectorSubtract(origin, glr.fd.vieworg, transformed);
        dist = DotProduct(transformed, glr.viewaxis[0]);

        if (p->scale < 0.0f) {
            scale = gl_partscale->value;
            if (dist > 20)
                scale += dist * 0.01f;
            if (scale < 1.0f)
                scale = 1.0f;
            scale *= -p->scale;
        } else {
            scale = 1.0f;
            if (dist > 20)
                scale += dist * 0.004f;
            scale *= gl_partscale->value * p->scale;
        }
        scale2 = scale * PARTICLE_SCALE;

        VectorMA(origin, scale2, glr.viewaxis[1], dst_vert);
        VectorMA(dst_vert, -scale2, glr.viewaxis[2], dst_vert);
        VectorMA(dst_vert,  scale,  glr.viewaxis[2], dst_vert +  6);
        VectorMA(dst_vert, -scale,  glr.viewaxis[1], dst_vert + 12);

        /* Phase 3g: encode sprite_id into v_tc.t with a *10.0
         * offset.  TEXNUM_PARTICLE wraps so the offset is
         * invisible to texture sampling, but the fragment shader
         * recovers it with `int sid = int(floor(v_tc.t / 10.0))`
         * to pick the appropriate procedural mask shape. */
        float sid_off = (float)p->sprite_id * 10.0f;
        dst_vert[ 3] = 0;               dst_vert[ 4] = 0 + sid_off;
        dst_vert[ 9] = 0;               dst_vert[10] = PARTICLE_SIZE + sid_off;
        dst_vert[15] = PARTICLE_SIZE;   dst_vert[16] = 0 + sid_off;

        if (p->color == -1)
            color.u32 = p->rgba.u32;
        else
            color.u32 = d_8to24table[p->color & 0xff];
        color.u8[3] *= p->alpha * strength;

        WN32(dst_vert +  5, color.u32);
        WN32(dst_vert + 11, color.u32);
        WN32(dst_vert + 17, color.u32);

        dst_vert += 18;
        p++;
    } while (--count);
}

static void GL_DrawParticlePass(int sid_min, int sid_max, glStateBits_t bits,
                                bool projectile_only, const vec4_t plane,
                                float strength, bool count_telemetry)
{
    const particle_t *src = glr.fd.particles;
    int src_total = glr.fd.num_particles;

    /* Bucket-pre-sort by sprite_id matching.  Sized to MAX_PARTICLES
     * so we never truncate the render set.  PO 2026-05-03: at high
     * quality with dense rain (9000+ particles) + foam bubbles
     * (15000+), the original 8192 bucket filled with rain only —
     * foam was added to r_particles[] but never copied into the
     * bucket → invisible.  At MAX_PARTICLES = 32768 this is 1 MB
     * BSS, fine on any modern target. */
    static particle_t bucket[MAX_PARTICLES];
    int n = 0;
    for (int i = 0; i < src_total && n < (int)(sizeof(bucket) / sizeof(bucket[0])); i++) {
        int sid = src[i].sprite_id;
        if (sid >= sid_min && sid <= sid_max
            && (!projectile_only || src[i].q2px_projectile_reflect))
            bucket[n++] = src[i];
    }
    if (!n)
        return;

    int total = n;
    int chunk_cap = TESS_MAX_VERTICES / 3;
    int idx = 0;
    do {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(bits);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        int count = min(total, chunk_cap);
        total -= count;

        int numverts = count * 3;
        GL_EmitParticleChunk(&bucket[idx], count, tess.vertices, plane,
                             strength);
        idx += count;

        GL_LockArrays(numverts);
        qglDrawArrays(GL_TRIANGLES, 0, numverts);
        if (projectile_only) {
            q2px_reflection_particles_submitted += (unsigned)count;
            q2px_reflection_particle_draws++;
            q2px_reflection_particles_total += (uint64_t)count;
            q2px_reflection_particle_draws_total++;
        }
        /* P0 telemetry — count actual chunk submissions per frame.
         * Gated so a disabled mode pays nothing.
         *
         * TZ 2026-07-30: two independent destinations, never one shared
         * counter.  `avfx_particles_draw_calls_last` belongs to the manual
         * `cl_avfx_perf` diagnostic and `cl_avfx_perf_snapshot` promises it is
         * frozen while that cvar is off, so the HUD counts into its own
         * accumulator instead of borrowing this one. */
        extern int avfx_particles_draw_calls_last;
        if (count_telemetry && R_PerfTelemetry_ManualPerfOn())
            avfx_particles_draw_calls_last++;
        if (count_telemetry)
            R_PerfTelemetry_CountDraw(Q2PX_PERF_PROD_PARTICLES, 1);

        if (gl_showtris->integer & SHOWTRIS_FX)
            GL_DrawOutlines(numverts, 0, NULL);

        GL_UnlockArrays();
    } while (total);
}

/* P0 telemetry — Codex 2026-05-10: per-frame CPU cost + count for the
 * particle renderer.  CPU expand path is one of the suspected hot
 * loops on heavy snow/rain.  Two passes (stock / AVFX-shape) sum
 * into the same totals; chunk-submission count is incremented from
 * the inner GL_EmitParticleChunk path (real qglDrawArrays count). */
uint64_t  avfx_particles_render_us;
int       avfx_particles_count_last;
int       avfx_particles_draw_calls_last;     /* real chunk submissions */

void GL_DrawParticles(void)
{
    if (!glr.fd.num_particles) {
        avfx_particles_render_us       = 0;
        avfx_particles_count_last      = 0;
        avfx_particles_draw_calls_last = 0;
        return;
    }
    /* Codex P0 review #4 — refresh-side timers are gated so a disabled mode
     * doesn't pay any Sys_Microseconds cost.
     *
     * TZ 2026-07-30: the gate is now the UNION of the manual diagnostic and the
     * HUD's bounded sample burst, so one clock-read pair serves both consumers
     * and neither writes the other's storage. */
    const bool timing_on = R_PerfTelemetry_CpuTimingWanted();
    const bool perf_on   = R_PerfTelemetry_ManualPerfOn();
    uint64_t _t0 = timing_on ? Sys_Microseconds() : 0;

    GL_LoadMatrix(glr.viewmatrix);
    /* Surface flow sheets use GLS_AVFX_PUDDLE just like ordinary
     * puddle overlays.  Keep m_model identity here as well: the
     * puddle shader derives v_world_pos from a_pos, and a stale
     * entity/model matrix makes the wet/reflection layer depend on
     * camera direction or the previous draw. */
    extern const GLfloat gl_identity[16];
    memcpy(gls.u_block.m_model, gl_identity, sizeof(gls.u_block.m_model));
    gls.u_block_dirty = true;
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    glStateBits_t base_bits = (gl_partstyle->integer ? GLS_BLEND_ADD : GLS_BLEND_BLEND)
                            | GLS_DEPTHMASK_FALSE | glr.fog_bits;

    if (perf_on) avfx_particles_draw_calls_last = 0;     /* incremented inside passes */
    /* Pass 1: stock particles (sprite_id == 0). */
    GL_DrawParticlePass(0, 0, base_bits, false, NULL, 1.0f, true);

    /* Pass 2: AVFX shaped particles (ash 1..8, dust/mist 10..29).  TZ 2026-06-20 — add
     * GLS_AVFX_PARTICLE_LIT so the fragment shader applies snow-parity world lighting.
     * Stock Quake particles (sprite_id 0) stay in pass 1, unlit and byte-identical. */
    GL_DrawParticlePass(1, 29,
        base_bits | GLS_AVFX_PARTICLE_SHAPES | GLS_AVFX_PARTICLE_LIT,
        false, NULL, 1.0f, true);

    /* Pass 3 (Bugs/80): STEAM (sprite_id 30..255).  ALWAYS alpha-blended — translucent
     * vapour, never additive glowing balls regardless of gl_partstyle — and UNLIT so the
     * lava glow does not blow it out.  The turbulent, time-churning, top-dissolving steam
     * mask lives in GLS_AVFX_PARTICLE_SHAPES. */
    GL_DrawParticlePass(30, 255,
        GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | GLS_AVFX_PARTICLE_SHAPES,
        false, NULL, 1.0f, true);

    if (timing_on) {
        const uint64_t us = Sys_Microseconds() - _t0;
        if (perf_on) {
            avfx_particles_render_us  = us;
            avfx_particles_count_last = glr.fd.num_particles;
        }
        R_PerfTelemetry_PublishProducer(Q2PX_PERF_PROD_PARTICLES, us,
                                        glr.fd.num_particles);
    }
}

/* Replay the semantic final-presentation projectile particle feed.  A mirror
 * capture already owns a reflected camera (`plane == NULL`); puddle/water
 * receivers reflect positions here and retain the caller's stencil. */
void GL_DrawProjectileParticlesReflection(const vec4_t plane, float strength)
{
    strength = Q_clipf(strength, 0.0f, 1.0f);
    if (!glr.fd.num_particles || strength <= 0.001f)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    extern const GLfloat gl_identity[16];
    memcpy(gls.u_block.m_model, gl_identity, sizeof(gls.u_block.m_model));
    gls.u_block_dirty = true;
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    glStateBits_t depth = GLS_DEPTHMASK_FALSE
                        | (plane ? GLS_DEPTHTEST_DISABLE : 0);
    glStateBits_t stock = (gl_partstyle->integer ? GLS_BLEND_ADD
                                                 : GLS_BLEND_BLEND)
                        | depth | glr.fog_bits;
    GL_DrawParticlePass(0, 0, stock, true, plane, strength, false);
    GL_DrawParticlePass(1, 29,
        stock | GLS_AVFX_PARTICLE_SHAPES | GLS_AVFX_PARTICLE_LIT,
        true, plane, strength, false);
    GL_DrawParticlePass(30, 255,
        GLS_BLEND_BLEND | depth | GLS_AVFX_PARTICLE_SHAPES,
        true, plane, strength, false);
}

void R_AvfxParticlesPerf(uint64_t *out_us, int *out_count, int *out_draws)
{
    if (out_us)    *out_us    = avfx_particles_render_us;
    if (out_count) *out_count = avfx_particles_count_last;
    if (out_draws) *out_draws = avfx_particles_draw_calls_last;
}

#if 0   /* Phase 3g: superseded by GL_DrawParticlePass two-pass split. */
static void GL_DrawParticles_Legacy(void)
{
    const particle_t *p;
    int total, count;
    vec3_t transformed;
    vec_t scale, scale2, dist;
    color_t color;
    int numverts;
    vec_t *dst_vert;
    glStateBits_t bits;

    if (!glr.fd.num_particles)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    bits = (gl_partstyle->integer ? GLS_BLEND_ADD : GLS_BLEND_BLEND) | GLS_DEPTHMASK_FALSE | glr.fog_bits;

    p = glr.fd.particles;
    total = glr.fd.num_particles;
    do {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(bits);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        count = min(total, TESS_MAX_VERTICES / 3);
        total -= count;

        dst_vert = tess.vertices;
        numverts = count * 3;
        do {
            VectorSubtract(p->origin, glr.fd.vieworg, transformed);
            dist = DotProduct(transformed, glr.viewaxis[0]);

            if (p->scale < 0.0f) {
                /* Rail-only compat floor for migrated q2pro_m-style classic
                 * rail when gl_partscale is zero. Negative particle scale is a
                 * local marker emitted only by CL_OldRailTrailCompat(). Use a
                 * q2pro_m-like distance term and skip the global partscale
                 * multiply so classic rail dots/spiral remain visible. */
                scale = gl_partscale->value;
                if (dist > 20)
                    scale += dist * 0.01f;
                if (scale < 1.0f)
                    scale = 1.0f;
                scale *= -p->scale;
            } else {
                scale = 1.0f;
                if (dist > 20)
                    scale += dist * 0.004f;
                scale *= gl_partscale->value * p->scale;
            }
            scale2 = scale * PARTICLE_SCALE;

            VectorMA(p->origin, scale2, glr.viewaxis[1], dst_vert);
            VectorMA(dst_vert, -scale2, glr.viewaxis[2], dst_vert);
            VectorMA(dst_vert,  scale,  glr.viewaxis[2], dst_vert +  6);
            VectorMA(dst_vert, -scale,  glr.viewaxis[1], dst_vert + 12);

            dst_vert[ 3] = 0;               dst_vert[ 4] = 0;
            dst_vert[ 9] = 0;               dst_vert[10] = PARTICLE_SIZE;
            dst_vert[15] = PARTICLE_SIZE;   dst_vert[16] = 0;

            if (p->color == -1)
                color.u32 = p->rgba.u32;
            else
                color.u32 = d_8to24table[p->color & 0xff];
            color.u8[3] *= p->alpha;

            WN32(dst_vert +  5, color.u32);
            WN32(dst_vert + 11, color.u32);
            WN32(dst_vert + 17, color.u32);

            dst_vert += 18;
            p++;
        } while (--count);

        GL_LockArrays(numverts);
        qglDrawArrays(GL_TRIANGLES, 0, numverts);

        if (gl_showtris->integer & SHOWTRIS_FX)
            GL_DrawOutlines(numverts, 0, NULL);

        GL_UnlockArrays();
    } while (total);
}
#endif  /* legacy GL_DrawParticles */

/*
=====================
GL_DrawAvfxOverlays  (Q2PRO-X AVFX Phase 3a / 3e)

Rasterize the AVFX flat surface overlay queue (puddles / snow
cells / future rings) as world-space alpha quads.  Each overlay
becomes a 4-corner rectangle on its surface plane built from the
unit tangent axes axis_u / axis_v stored at spawn time.  Drawn
after world alpha faces so they layer over wet decals correctly,
but before particles so airborne effects (rain streaks, splashes)
still composite over them.  Depth test ON, depth WRITE off — the
overlay is decorative and never occludes anything else.

Geometry: 2 triangles × 3 verts = 6 verts per overlay.  TESS chunks
cap at TESS_MAX_VERTICES / 6 to avoid overflowing the shared tess
buffer.

Phase 3a used a single VA_EFFECT batch with TEXNUM_PARTICLE for
all overlay kinds.  Phase 3e splits the queue into TWO passes:
  pass 1 — AVFX_OVERLAY_PUDDLE only, with GLS_AVFX_PUDDLE bit
           so the fragment shader adds fake wet specular shimmer +
           sky-tint mix (CL_AVFX_GetPuddleParams uniform feeder).
  pass 2 — all other kinds (SNOWCAP / RING), without that bit, so
           snow caps stay flat-white and rings stay clean
           annuli.  Same texture / blend state otherwise.

Both passes share TEXNUM_PARTICLE — the soft round alpha handles
the falloff for free; the puddle branch additionally modulates
the highlight by `diffuse.a` so the shimmer disappears at the
soft-particle edge instead of leaking onto dry geometry.
=====================
*/
/* Phase 3h v3 — unit direction vectors in (axis_u, axis_v) for the
 * R_AVFX_FAN_N=32 fan perimeter points.  CCW from +axis_u when
 * viewed from +normal.  Cardinals at indices 0/8/16/24 with 11.25°
 * step between consecutive directions.  Bumped from N=16 to N=32
 * in the v3 same-day follow-up because PO playtest found triangular
 * facets/spikes still visible at N=16 where adjacent extents differ
 * sharply.  N=32 halves the angular step again (~11.25° vs 22.5°)
 * for rounder water-surface footprints.  Cost: 96 verts/overlay
 * (was 48), still well within tess buffer; chunk_cap = 64. */
const float r_avfx_overlay_fan_dirs[R_AVFX_FAN_N][2] = {
    {  1.00000000f,  0.00000000f }, /*  0:    0.00° (+u)        */
    {  0.98078528f,  0.19509032f }, /*  1:   11.25°             */
    {  0.92387953f,  0.38268343f }, /*  2:   22.50°             */
    {  0.83146961f,  0.55557023f }, /*  3:   33.75°             */
    {  0.70710678f,  0.70710678f }, /*  4:   45.00° (+u+v)      */
    {  0.55557023f,  0.83146961f }, /*  5:   56.25°             */
    {  0.38268343f,  0.92387953f }, /*  6:   67.50°             */
    {  0.19509032f,  0.98078528f }, /*  7:   78.75°             */
    {  0.00000000f,  1.00000000f }, /*  8:   90.00° (+v)        */
    { -0.19509032f,  0.98078528f }, /*  9:  101.25°             */
    { -0.38268343f,  0.92387953f }, /* 10:  112.50°             */
    { -0.55557023f,  0.83146961f }, /* 11:  123.75°             */
    { -0.70710678f,  0.70710678f }, /* 12:  135.00° (-u+v)      */
    { -0.83146961f,  0.55557023f }, /* 13:  146.25°             */
    { -0.92387953f,  0.38268343f }, /* 14:  157.50°             */
    { -0.98078528f,  0.19509032f }, /* 15:  168.75°             */
    { -1.00000000f,  0.00000000f }, /* 16:  180.00° (-u)        */
    { -0.98078528f, -0.19509032f }, /* 17:  191.25°             */
    { -0.92387953f, -0.38268343f }, /* 18:  202.50°             */
    { -0.83146961f, -0.55557023f }, /* 19:  213.75°             */
    { -0.70710678f, -0.70710678f }, /* 20:  225.00° (-u-v)      */
    { -0.55557023f, -0.83146961f }, /* 21:  236.25°             */
    { -0.38268343f, -0.92387953f }, /* 22:  247.50°             */
    { -0.19509032f, -0.98078528f }, /* 23:  258.75°             */
    {  0.00000000f, -1.00000000f }, /* 24:  270.00° (-v)        */
    {  0.19509032f, -0.98078528f }, /* 25:  281.25°             */
    {  0.38268343f, -0.92387953f }, /* 26:  292.50°             */
    {  0.55557023f, -0.83146961f }, /* 27:  303.75°             */
    {  0.70710678f, -0.70710678f }, /* 28:  315.00° (+u-v)      */
    {  0.83146961f, -0.55557023f }, /* 29:  326.25°             */
    {  0.92387953f, -0.38268343f }, /* 30:  337.50°             */
    {  0.98078528f, -0.19509032f }  /* 31:  348.75°             */
};

static void GL_AvfxConformWaterOverlayPoint_(const r_avfx_overlay_t *ov,
                                              vec3_t point);

/* ---------------- AVFX puddle solid-relief conformance ---------------- */

/* Small clearance a conformed puddle rides above the displaced relief (wu).  A
 * translucent decal legitimately sits just above the floor; this covers the
 * bounded residual between the CPU footprint mesh and the GPU floor's own
 * piecewise-linear surface without floating as a slab. */
#define AVFX_SOLID_CONFORM_OFFSET 2.0f
/* The shared upper bound keeps one overlay within TESS_MAX_VERTICES
 * (N*3*(2K-1) <= 6144 at N=32). */

/* True when this overlay must follow the WGL-tessellated solid relief this frame.
 * Mirrors the gates inside Q2PX_BspTess_ConformSolidPoint so EVERY consumer's
 * lifted-vs-unlifted base decision stays consistent with what actually conforms.
 * The reflection/stencil/sky/planet receivers MUST use this, not the raw flag:
 * the flag is set at add-time on the weaker (ArchitectureEnabled) condition, so
 * with tessellation master off / force-fallback / a topology-gen mismatch the
 * flag is set but conform is ineffective — building receivers from the unlifted
 * origin then would drop their clearance and z-fight the (still-lifted) body. */
bool R_AvfxOverlaySolidConformActive(const r_avfx_overlay_t *ov)
{
    return (ov->flags & R_AVFX_OVERLAY_SOLID_CONFORM)
        && ov->solid_gen != 0
        && ov->solid_gen == Q2PX_SurfaceTopology_Generation()
        && Q2PX_BspTess_FrameEffective()
        && Q2PX_BspTess_ArchitectureEnabled();
}

static bool GL_AvfxOverlaySolidConformActive_(const r_avfx_overlay_t *ov)
{
    return R_AvfxOverlaySolidConformActive(ov);
}

static bool GL_AvfxPuddleBodyBaseEligible_(const r_avfx_overlay_t *ov)
{
    if (!ov || ov->kind != AVFX_OVERLAY_PUDDLE)
        return false;
    if (ov->flags & (R_AVFX_OVERLAY_RING_STROKE
                   | R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP
                   | R_AVFX_OVERLAY_SNOW_VOLUME
                   | R_AVFX_OVERLAY_WATER_CONFORM))
        return false;
    return true;
}

static bool GL_AvfxPuddleRingBaseEligible_(const r_avfx_overlay_t *ov)
{
    return ov && ov->kind == AVFX_OVERLAY_RING
        && (ov->flags & (R_AVFX_OVERLAY_RING_STROKE | R_AVFX_OVERLAY_FAN8))
        && !(ov->flags & R_AVFX_OVERLAY_WATER_CONFORM);
}

static bool GL_AvfxWaterRingInstBaseEligible_(const r_avfx_overlay_t *ov)
{
    return ov && ov->kind == AVFX_OVERLAY_RING
        && (ov->flags & R_AVFX_OVERLAY_RING_STROKE)
        && (ov->flags & R_AVFX_OVERLAY_WATER_CONFORM);
}

bool GL_AvfxPuddleScreenBodiesWanted(void)
{
    if (gl_config.ver_es
        || !(gl_config.caps & QGL_CAP_SHADER_STORAGE)
        || !(gl_config.caps & QGL_CAP_INSTANCING)
        || !qglDrawElementsInstanced || !qglBindBufferBase
        || !Q2PX_BspTess_Requested()
        || !Q2PX_BspTess_CapabilityAvailable()
        || !Q2PX_BspTess_ArchitectureEnabled())
        return false;

    for (int i = 0; i < glr.fd.num_avfx_overlays; i++)
        if (GL_AvfxPuddleBodyBaseEligible_(&glr.fd.avfx_overlays[i])
            || GL_AvfxPuddleRingBaseEligible_(&glr.fd.avfx_overlays[i]))
            return true;
    return false;
}

static bool GL_AvfxPuddleBodyScreenEligible_(const r_avfx_overlay_t *ov)
{
    return GL_AvfxPuddleBodyBaseEligible_(ov)
        && glr.avfx_puddle_screen_body_alive
        && glr.avfx_reflect_snapshot_valid;
}

static bool GL_AvfxPuddleBodyScreenReplaced_(const r_avfx_overlay_t *ov)
{
    return s_avfx_puddle_screen_prepared
        && s_avfx_puddle_screen_batches[AVFX_PUDDLE_SCREEN_BODY].replace_cpu
        && GL_AvfxPuddleBodyScreenEligible_(ov);
}

static bool GL_AvfxPuddleRingScreenEligible_(const r_avfx_overlay_t *ov)
{
    return GL_AvfxPuddleRingBaseEligible_(ov)
        && glr.avfx_puddle_screen_body_alive
        && glr.avfx_reflect_snapshot_valid;
}

static bool GL_AvfxPuddleRingScreenReplaced_(const r_avfx_overlay_t *ov)
{
    return s_avfx_puddle_screen_prepared
        && s_avfx_puddle_screen_batches[AVFX_PUDDLE_SCREEN_RINGS].replace_cpu
        && GL_AvfxPuddleRingScreenEligible_(ov);
}

static bool GL_AvfxWaterRingInstReplaced_(const r_avfx_overlay_t *ov)
{
    return s_avfx_water_ring_prepared
        && s_avfx_water_ring_replace_cpu
        && GL_AvfxWaterRingInstBaseEligible_(ov);
}

/* The ONE per-vertex solid-conform authority every puddle consumer routes
 * through — the body/rect/ring emitters here, and the reflection / stencil /
 * sky / planet receivers in mesh.c and main.c.  Displaces an UNLIFTED footprint
 * point onto the same relief as the world via the cached {solid_face,
 * solid_group, solid_gen} reference plus the standard clearance offset; no-op
 * (returns false, point unchanged) unless the overlay is tagged
 * R_AVFX_OVERLAY_SOLID_CONFORM and conformance is effective this frame.  Because
 * it is a pure function of (ref, point), any two consumers passing the same ref
 * and the same footprint point get byte-identical displaced positions, so the
 * reflection/mask footprints match the visible body by construction. */
bool R_AvfxConformOverlayPoint(const r_avfx_overlay_t *ov, vec3_t point)
{
    if (!(ov->flags & R_AVFX_OVERLAY_SOLID_CONFORM))
        return false;
    vec3_t out;
    if (Q2PX_BspTess_ConformSolidPoint(ov->solid_face, ov->solid_group,
                                       ov->solid_gen, point, ov->normal,
                                       AVFX_SOLID_CONFORM_OFFSET, out)) {
        VectorCopy(out, point);
        avfx_puddle_conformed_last++;
        return true;
    }
    avfx_puddle_unresolved_last++;
    return false;
}

/* Sibling of GL_AvfxConformWaterOverlayPoint_ for the tess.c overlay emitters. */
static void GL_AvfxConformSolidOverlayPoint_(const r_avfx_overlay_t *ov,
                                             vec3_t point)
{
    (void)R_AvfxConformOverlayPoint(ov, point);
}

static vec_t *GL_AvfxOverlayPut_(vec_t *dst, const vec3_t p, float s, float t,
                                 uint32_t color)
{
    VectorCopy(p, dst);
    dst[3] = s;
    dst[4] = t;
    WN32(dst + 5, color);
    return dst + 6;
}

/* Radial subdivision band count for a conformed body fan: match the world floor's
 * micro-triangle edge length so the puddle mesh is never coarser than the GPU
 * surface.  1 (the legacy single-ring fan) whenever solid conform is inactive, so
 * EGL / tess-off / non-puddle FAN8 overlays are byte-identical. */
static int GL_AvfxOverlayFanBands_(const r_avfx_overlay_t *ov)
{
    if (!GL_AvfxOverlaySolidConformActive_(ov))
        return 1;
    float target = Q2PX_BspTess_ConformTargetWu();
    if (target < 1.0f)
        target = 1.0f;
    float rmax = 0.0f;
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        if (ov->fan_extents[i] > rmax)
            rmax = ov->fan_extents[i];
    int k = (int)ceilf(rmax / target);
    if (k < 1) k = 1;
    if (k > R_AVFX_FAN_MAX_CONFORM_BANDS)
        k = R_AVFX_FAN_MAX_CONFORM_BANDS;
    return k;
}

/* Vertices GL_EmitAvfxOverlayChunkFan emits for one overlay (innermost band = N
 * triangles; each further band = N quads). */
static int GL_AvfxOverlayFanVerts(const r_avfx_overlay_t *ov)
{
    int k = GL_AvfxOverlayFanBands_(ov);
    return R_AVFX_FAN_N * 3 + (k - 1) * R_AVFX_FAN_N * 6;
}

/* Rectangle emit — 6 verts per overlay (2 triangles).  Used for
 * non-FAN8 overlays (rings, footprints, and any future kinds that
 * keep the axis-aligned quad shape).
 *
 * Phase B v2 2026-05-07 — base rect stays AT SURFACE HEIGHT.  The
 * accepted opaque snow body lives here; thickness/displacement is a
 * separate soft-shell sub-pass above this rect (see
 * R_AVFX_OVERLAY_SNOW_SOFTSHELL).  Earlier Phase B / Phase B+
 * lifted these vertices by `volume_height` and added side skirts;
 * that produced ice-plate silhouettes (Bugs/38) and was rejected.
 * `volume_height` here is informational only for the soft-shell
 * pass and does NOT move the base quad. */
static void GL_EmitAvfxOverlayChunkRect(const r_avfx_overlay_t *ov, int count,
                                        vec_t *dst_vert, float normal_lift)
{
    do {
        vec3_t origin;
        vec3_t pu, nu, pv, nv;
        /* When solid conform is active the per-vertex hook rides the relief with
         * its own clearance offset, so drop the flat normal lift (and feed the
         * hook the UNLIFTED plane point — the relief samples the plane z). */
        float lift = GL_AvfxOverlaySolidConformActive_(ov) ? 0.0f : normal_lift;
        if (lift != 0.0f)
            VectorMA(ov->origin, lift, ov->normal, origin);
        else
            VectorCopy(ov->origin, origin);
        VectorScale(ov->axis_u,  ov->extent_u_pos, pu);
        VectorScale(ov->axis_u, -ov->extent_u_neg, nu);
        VectorScale(ov->axis_v,  ov->extent_v_pos, pv);
        VectorScale(ov->axis_v, -ov->extent_v_neg, nv);

        vec3_t c0, c1, c2, c3;
        /* Winding chosen so the front face points along +normal
         * (up for floors).  GL default is CCW front-face — when
         * looking down at a floor from above, vertices must go
         * counter-clockwise: c0 (back-left) → c3 (back-right)
         * → c2 (front-right) → c1 (front-left). */
        VectorAdd(origin, nu, c0); VectorAdd(c0, nv, c0);
        VectorAdd(origin, pu, c1); VectorAdd(c1, nv, c1);
        VectorAdd(origin, pu, c2); VectorAdd(c2, pv, c2);
        VectorAdd(origin, nu, c3); VectorAdd(c3, pv, c3);
        GL_AvfxConformWaterOverlayPoint_(ov, c0);
        GL_AvfxConformWaterOverlayPoint_(ov, c1);
        GL_AvfxConformWaterOverlayPoint_(ov, c2);
        GL_AvfxConformWaterOverlayPoint_(ov, c3);
        GL_AvfxConformSolidOverlayPoint_(ov, c0);
        GL_AvfxConformSolidOverlayPoint_(ov, c1);
        GL_AvfxConformSolidOverlayPoint_(ov, c2);
        GL_AvfxConformSolidOverlayPoint_(ov, c3);

        uint32_t color = ov->rgba.u32;

        /* triangle 1: c0, c3, c2 (CCW from +normal side) */
        VectorCopy(c0, dst_vert);
        dst_vert[3] = 0.0f; dst_vert[4] = 0.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        VectorCopy(c3, dst_vert);
        dst_vert[3] = 0.0f; dst_vert[4] = 1.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        VectorCopy(c2, dst_vert);
        dst_vert[3] = 1.0f; dst_vert[4] = 1.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        /* triangle 2: c0, c2, c1 (CCW from +normal side) */
        VectorCopy(c0, dst_vert);
        dst_vert[3] = 0.0f; dst_vert[4] = 0.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        VectorCopy(c2, dst_vert);
        dst_vert[3] = 1.0f; dst_vert[4] = 1.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        VectorCopy(c1, dst_vert);
        dst_vert[3] = 1.0f; dst_vert[4] = 0.0f;
        WN32(dst_vert + 5, color);
        dst_vert += 6;

        ov++;
    } while (--count);
}

/* Phase 3h v3 — fan emit, (R_AVFX_FAN_N * 3) verts per overlay
 * (R_AVFX_FAN_N triangles fanning from origin to perimeter points).
 * Each perimeter point is at (origin + fan_extents[i] * (axis_u *
 * dir.x + axis_v * dir.y)).  TC mapping: origin = (0.5, 0.5);
 * perimeter[i] TC = (0.5 + 0.5*dir).  This gives circular UV
 * coverage on the soft round particle texture so the fan reads as
 * a smooth-edged blob, not N hard radial seams. */
/* Returns the total vertices emitted (variable per overlay: 96 for the legacy
 * single-ring fan, more when solid conform subdivides it radially).  The caller
 * sizes chunks with GL_AvfxOverlayFanVerts, which uses the identical band count. */
static int GL_EmitAvfxOverlayChunkFan(const r_avfx_overlay_t *ov, int count,
                                      vec_t *dst_vert, float normal_lift)
{
    int emitted = 0;
    do {
        /* Solid conform rides the relief with its own clearance, so drop the
         * flat lift and feed the hook UNLIFTED plane points (the relief samples
         * the plane z). */
        float lift = GL_AvfxOverlaySolidConformActive_(ov) ? 0.0f : normal_lift;
        vec3_t origin;
        if (lift != 0.0f)
            VectorMA(ov->origin, lift, ov->normal, origin);
        else
            VectorCopy(ov->origin, origin);

        uint32_t color = ov->rgba.u32;
        int k = GL_AvfxOverlayFanBands_(ov);

        if (k <= 1) {
            /* Legacy single-ring fan — byte-identical output when not
             * conforming; conformed in place when solid conform is active but
             * the footprint is small enough to need no radial subdivision.
             * R_AVFX_FAN_N triangles (origin, pts[j], pts[i]) CW from +normal. */
            vec3_t pts[R_AVFX_FAN_N], ctr;
            float  tc_s[R_AVFX_FAN_N], tc_t[R_AVFX_FAN_N];
            for (int i = 0; i < R_AVFX_FAN_N; i++) {
                float us = r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i];
                float vs = r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i];
                VectorMA(origin, us, ov->axis_u, pts[i]);
                VectorMA(pts[i], vs, ov->axis_v, pts[i]);
                tc_s[i] = 0.5f + 0.5f * r_avfx_overlay_fan_dirs[i][0];
                tc_t[i] = 0.5f + 0.5f * r_avfx_overlay_fan_dirs[i][1];
                GL_AvfxConformWaterOverlayPoint_(ov, pts[i]);
                GL_AvfxConformSolidOverlayPoint_(ov, pts[i]);
            }
            VectorCopy(origin, ctr);
            GL_AvfxConformWaterOverlayPoint_(ov, ctr);
            GL_AvfxConformSolidOverlayPoint_(ov, ctr);
            for (int i = 0; i < R_AVFX_FAN_N; i++) {
                int j = (i + 1) % R_AVFX_FAN_N;
                dst_vert = GL_AvfxOverlayPut_(dst_vert, ctr, 0.5f, 0.5f, color);
                dst_vert = GL_AvfxOverlayPut_(dst_vert, pts[j], tc_s[j], tc_t[j], color);
                dst_vert = GL_AvfxOverlayPut_(dst_vert, pts[i], tc_s[i], tc_t[i], color);
                emitted += 3;
            }
        } else {
            /* Radially subdivided concentric-band lattice.  ring[b][i] is the
             * footprint point at radial fraction b/k toward rim direction i,
             * displaced onto the relief; every vertex hugs the same displacement
             * field at the world floor's own micro-triangle spacing, so the GPU
             * floor cannot poke through between vertices.  Interior TC scales
             * radially (0.5 + 0.5*f*dir) so the soft round-blob particle texture
             * and the SSR fragment branch read undistorted. */
            static vec3_t ring[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];
            static float  rs[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];
            static float  rt[R_AVFX_FAN_MAX_CONFORM_BANDS + 1][R_AVFX_FAN_N];
            vec3_t ctr;
            VectorCopy(origin, ctr);
            GL_AvfxConformSolidOverlayPoint_(ov, ctr);
            for (int b = 1; b <= k; b++) {
                float f = (float)b / (float)k;
                for (int i = 0; i < R_AVFX_FAN_N; i++) {
                    float r = ov->fan_extents[i] * f;
                    float us = r_avfx_overlay_fan_dirs[i][0] * r;
                    float vs = r_avfx_overlay_fan_dirs[i][1] * r;
                    vec3_t p;
                    VectorMA(origin, us, ov->axis_u, p);
                    VectorMA(p, vs, ov->axis_v, p);
                    GL_AvfxConformSolidOverlayPoint_(ov, p);
                    VectorCopy(p, ring[b][i]);
                    rs[b][i] = 0.5f + 0.5f * f * r_avfx_overlay_fan_dirs[i][0];
                    rt[b][i] = 0.5f + 0.5f * f * r_avfx_overlay_fan_dirs[i][1];
                }
            }
            /* Innermost band: N triangles (ctr, ring[1][j], ring[1][i]) CW. */
            for (int i = 0; i < R_AVFX_FAN_N; i++) {
                int j = (i + 1) % R_AVFX_FAN_N;
                dst_vert = GL_AvfxOverlayPut_(dst_vert, ctr, 0.5f, 0.5f, color);
                dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[1][j], rs[1][j], rt[1][j], color);
                dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[1][i], rs[1][i], rt[1][i], color);
                emitted += 3;
            }
            /* Outer bands: N quads each, annulus CW winding (matches the ring
             * stroke emitter): (out_i, in_j, out_j) + (out_i, in_i, in_j). */
            for (int b = 1; b < k; b++) {
                for (int i = 0; i < R_AVFX_FAN_N; i++) {
                    int j = (i + 1) % R_AVFX_FAN_N;
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b+1][i], rs[b+1][i], rt[b+1][i], color);
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b][j],   rs[b][j],   rt[b][j],   color);
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b+1][j], rs[b+1][j], rt[b+1][j], color);
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b+1][i], rs[b+1][i], rt[b+1][i], color);
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b][i],   rs[b][i],   rt[b][i],   color);
                    dst_vert = GL_AvfxOverlayPut_(dst_vert, ring[b][j],   rs[b][j],   rt[b][j],   color);
                    emitted += 6;
                }
            }
        }

        ov++;
    } while (--count);
    return emitted;
}

/* I2b 2026-05-13 — thin annulus stroke emit for AVFX_OVERLAY_RING with
 * the R_AVFX_OVERLAY_RING_STROKE flag.  Produces an annulus strip
 * tracing the ring perimeter (outer arc at `extent_u_pos`, inner arc
 * at outer - stroke_w) with the interior empty.  This replaces the
 * pre-I2 16-chord RF_BEAM polyline path for rain/FX ripple rings
 * while keeping the same visual cadence (R_AVFX_RING_STROKE_SEG = 16
 * segments, per-ring seed-derived rotation jitter).
 *
 * Stroke width defaults to clamp(extent_u_pos * 0.10, 1.5 wu, 4.0 wu)
 * — analog of the pre-I2 RF_BEAM line thickness.  An optional
 * per-overlay stroke_width_mul lets selected producers expose tuning
 * without changing the default for every ring source.
 *
 * UV mapping: every vertex samples TEXNUM_PARTICLE at (0.5, 0.5) —
 * the brightest center texel — so the stroke renders as a uniform-
 * alpha annulus stripe modulated only by the per-vertex color.  This
 * matches the solid-alpha look of pre-I2 RF_BEAM segments and avoids
 * the soft-radial falloff that turned the I2 filled-fan path into a
 * puddle-like blob.
 *
 * Vert count per overlay: R_AVFX_RING_STROKE_SEG * 6 = 16 * 6 = 96
 * (same magnitude as the fan path's R_AVFX_FAN_N * 3 = 96).
 *
 * Winding chosen to match GL_EmitAvfxOverlayChunkRect's CCW-from-
 * +normal pattern (the engine accepts both windings here because
 * overlays draw with culling-relaxed state). */
static int GL_AvfxOverlayRingStrokeSegments(const r_avfx_overlay_t *ov)
{
    int n_seg = ov->stroke_segments ? ov->stroke_segments : R_AVFX_RING_STROKE_SEG;
    /* A conformed ring bends onto the relief; raise the tangential segment count
     * so a large ring's chord stays within the relief feature scale (no chord
     * poke-through), clamped to the buffer-safe maximum. */
    if (GL_AvfxOverlaySolidConformActive_(ov)) {
        float target = Q2PX_BspTess_ConformTargetWu();
        if (target >= 1.0f) {
            int need = (int)ceilf((float)(2.0 * M_PI) * ov->extent_u_pos / target);
            if (need > n_seg) n_seg = need;
        }
    }
    if (n_seg < R_AVFX_RING_STROKE_SEG_MIN) n_seg = R_AVFX_RING_STROKE_SEG_MIN;
    if (n_seg > R_AVFX_RING_STROKE_SEG_MAX) n_seg = R_AVFX_RING_STROKE_SEG_MAX;
    return n_seg;
}

static int GL_AvfxOverlayRingStrokeVerts(const r_avfx_overlay_t *ov)
{
    if (ov->flags & R_AVFX_OVERLAY_WAKE_CREST)
        return 120; /* two curved arms, ten quads each */
    return GL_AvfxOverlayRingStrokeSegments(ov) * 6;
}

static float GL_AvfxOverlayRingStrokeWidth_(const r_avfx_overlay_t *ov)
{
    float stroke_w = ov->extent_u_pos * 0.10f;
    if (stroke_w < 1.5f) stroke_w = 1.5f;
    if (stroke_w > 4.0f) stroke_w = 4.0f;
    if (ov->stroke_width_mul > 0.0f) {
        float mul = ov->stroke_width_mul;
        if (mul < 0.10f) mul = 0.10f;
        if (mul > 4.00f) mul = 4.00f;
        stroke_w *= mul;
    }
    return stroke_w;
}

static void GL_AvfxConformWaterOverlayPoint_(const r_avfx_overlay_t *ov,
                                              vec3_t point)
{
    if (ov->flags & R_AVFX_OVERLAY_WATER_CONFORM) {
        vec3_t conformed;
        if (Q2PX_BspTess_SampleWaterPoint(point, ov->normal, conformed))
            VectorCopy(conformed, point);
    }
}

/* A swimming Snake's immutable bow wave.  axis_u points in the historical
 * travel direction, extent_u_neg is its backward reach, extent_v_neg is the
 * near-head half-width and extent_v_pos is the final lateral spread.  Every
 * generated point depends only on this record and age-resolved extents: once
 * born, the crest cannot follow a later Snake pose or camera movement. */
static vec_t *GL_EmitAvfxOverlayWakeCrest_(
    const r_avfx_overlay_t *ov, vec_t *dst_vert, int *emitted)
{
    const int segments = 10;
    float half_w = GL_AvfxOverlayRingStrokeWidth_(ov) * 0.5f;
    float near_side = max(ov->extent_v_neg, half_w + 0.1f);
    float far_side = max(ov->extent_v_pos, near_side + half_w);
    for (int arm = 0; arm < 2; arm++) {
        float sign = arm ? -1.0f : 1.0f;
        for (int seg = 0; seg < segments; seg++) {
            float t0 = (float)seg / (float)segments;
            float t1 = (float)(seg + 1) / (float)segments;
            /* Lateral opening starts promptly at the snout, while backward
             * travel accelerates along the arm.  This gives a soft, curved V
             * instead of straight bars or mathematical circles. */
            float open0 = sqrtf(t0) * (0.82f + 0.18f * t0);
            float open1 = sqrtf(t1) * (0.82f + 0.18f * t1);
            float back0 = ov->extent_u_neg * (0.22f * t0 + 0.78f * t0 * t0);
            float back1 = ov->extent_u_neg * (0.22f * t1 + 0.78f * t1 * t1);
            float side0 = near_side + (far_side - near_side) * open0;
            float side1 = near_side + (far_side - near_side) * open1;
            vec3_t c0, c1, tangent, ribbon_side;
            for (int k = 0; k < 3; k++) {
                c0[k] = ov->origin[k] - ov->axis_u[k] * back0
                      + ov->axis_v[k] * (sign * side0);
                c1[k] = ov->origin[k] - ov->axis_u[k] * back1
                      + ov->axis_v[k] * (sign * side1);
            }
            VectorSubtract(c1, c0, tangent);
            if (VectorNormalize(tangent) < 1e-5f)
                continue;
            CrossProduct(ov->normal, tangent, ribbon_side);
            if (VectorNormalize(ribbon_side) < 1e-5f)
                VectorCopy(ov->axis_v, ribbon_side);
            vec3_t p00, p01, p10, p11;
            VectorMA(c0, -half_w, ribbon_side, p00);
            VectorMA(c0,  half_w, ribbon_side, p01);
            VectorMA(c1, -half_w, ribbon_side, p10);
            VectorMA(c1,  half_w, ribbon_side, p11);
            GL_AvfxConformWaterOverlayPoint_(ov, p00);
            GL_AvfxConformWaterOverlayPoint_(ov, p01);
            GL_AvfxConformWaterOverlayPoint_(ov, p10);
            GL_AvfxConformWaterOverlayPoint_(ov, p11);
            GL_AvfxConformSolidOverlayPoint_(ov, p00);
            GL_AvfxConformSolidOverlayPoint_(ov, p01);
            GL_AvfxConformSolidOverlayPoint_(ov, p10);
            GL_AvfxConformSolidOverlayPoint_(ov, p11);
            color_t color0 = ov->rgba, color1 = ov->rgba;
            color0.u8[3] = (uint8_t)((float)color0.u8[3]
                                   * (1.0f - 0.42f * t0));
            color1.u8[3] = (uint8_t)((float)color1.u8[3]
                                   * (1.0f - 0.42f * t1));
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p00, 0.5f, 0.5f,
                                          color0.u32);
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p11, 0.5f, 0.5f,
                                          color1.u32);
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p10, 0.5f, 0.5f,
                                          color1.u32);
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p00, 0.5f, 0.5f,
                                          color0.u32);
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p01, 0.5f, 0.5f,
                                          color0.u32);
            dst_vert = GL_AvfxOverlayPut_(dst_vert, p11, 0.5f, 0.5f,
                                          color1.u32);
            *emitted += 6;
        }
    }
    return dst_vert;
}

static int GL_EmitAvfxOverlayChunkRingStroke(const r_avfx_overlay_t *ov, int count, vec_t *dst_vert)
{
    int emitted = 0;
    do {
        if (ov->flags & R_AVFX_OVERLAY_WAKE_CREST) {
            dst_vert = GL_EmitAvfxOverlayWakeCrest_(ov, dst_vert, &emitted);
            ov++;
            continue;
        }
        const int n_seg = GL_AvfxOverlayRingStrokeSegments(ov);
        const float arc = (float)(2.0 * M_PI) / (float)n_seg;
        float outer_r = ov->extent_u_pos;
        float stroke_w = GL_AvfxOverlayRingStrokeWidth_(ov);
        float inner_r = outer_r - stroke_w;
        if (inner_r < 0.0f) inner_r = 0.0f;
        /* Per-ring rotation jitter from seed — analog of pre-I2
         * `avfx_rand01(r->seed, 0u) * arc * 0.5f`.  Deterministic
         * per-ring so the silhouette is stable frame-to-frame. */
        float jitter = (float)(ov->seed & 0xFFFFFFu)
                     / (float)0x1000000 * arc * 0.5f;

        uint32_t color = ov->rgba.u32;

        for (int s = 0; s < n_seg; s++) {
            float theta1 = (float)s       * arc + jitter;
            float theta2 = (float)(s + 1) * arc + jitter;
            float c1 = cosf(theta1), s1 = sinf(theta1);
            float c2 = cosf(theta2), s2 = sinf(theta2);

            float outer1_r = outer_r, outer2_r = outer_r;
            float inner1_r = inner_r, inner2_r = inner_r;

            vec3_t outer1, outer2, inner1, inner2;
            for (int k = 0; k < 3; k++) {
                outer1[k] = ov->origin[k]
                          + outer1_r * (c1 * ov->axis_u[k] + s1 * ov->axis_v[k]);
                outer2[k] = ov->origin[k]
                          + outer2_r * (c2 * ov->axis_u[k] + s2 * ov->axis_v[k]);
                inner1[k] = ov->origin[k]
                          + inner1_r * (c1 * ov->axis_u[k] + s1 * ov->axis_v[k]);
                inner2[k] = ov->origin[k]
                          + inner2_r * (c2 * ov->axis_u[k] + s2 * ov->axis_v[k]);
            }
            GL_AvfxConformWaterOverlayPoint_(ov, outer1);
            GL_AvfxConformWaterOverlayPoint_(ov, outer2);
            GL_AvfxConformWaterOverlayPoint_(ov, inner1);
            GL_AvfxConformWaterOverlayPoint_(ov, inner2);
            /* Solid conform lifts the annulus onto the displaced relief (+ a
             * small clearance) so rain-drop circles that currently sink below
             * the risen floor and get depth-culled reappear, conformed. */
            GL_AvfxConformSolidOverlayPoint_(ov, outer1);
            GL_AvfxConformSolidOverlayPoint_(ov, outer2);
            GL_AvfxConformSolidOverlayPoint_(ov, inner1);
            GL_AvfxConformSolidOverlayPoint_(ov, inner2);

            /* triangle 1: outer1, inner2, outer2 (CW from +normal —
             * matches rect/fan emit winding for back-face culling). */
            VectorCopy(outer1, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;

            VectorCopy(inner2, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;

            VectorCopy(outer2, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;

            /* triangle 2: outer1, inner1, inner2 (CW from +normal). */
            VectorCopy(outer1, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;

            VectorCopy(inner1, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;

            VectorCopy(inner2, dst_vert);
            dst_vert[3] = 0.5f; dst_vert[4] = 0.5f;
            WN32(dst_vert + 5, color);
            dst_vert += 6;
            emitted += 6;
        }

        ov++;
    } while (--count);
    return emitted;
}

/* Phase 3j (B-lite, 2026-05-06) — volume snow cap emit.  Top and
 * side walls share a single cell-edge ring (FIELD_CELL_SIZE/2 = 16
 * wu half-extent), so adjacent cells abut edge-to-edge (no overlap,
 * no overhang) and the top quad doesn't occlude the side walls.
 * Each exposed side (per `edge_mask`) emits a 6-vert quad joining
 * the base to the top.  Side vertex count varies per overlay
 * (0..4 exposed sides), so this routine returns the actual vertex
 * count written for the caller to extend the GL draw range.
 *
 * History — round-alpha overlap was tried for blanket smoothing
 * but caused two regressions: (Bugs/29) sides hanging past
 * stair edges, (Bugs/32) the wide opaque top occluded the side
 * walls and read as a floating glass plate.  Cell-edge-tight
 * geometry with solid TC at (0.5, 0.5) gives clean continuous
 * blanket from above + visible bevel walls from the side.
 *
 * Phase 2A (2026-05-06) — top + side use a real snow blanket
 * texture sampled with world-projected UVs.  Adjacent cells share
 * the same world UV stream, so the texture grain wraps seamlessly
 * across the cell boundary instead of restarting at every cell. */
#define R_AVFX_VOLUME_SIDE_HALF_WU 16.0f
#define R_AVFX_VOLUME_DEFAULT_UV_SCALE 64.0f

/* Phase 2A — UV scale read from `cl_avfx_snow_volume_uv_scale`
 * (cached pointer, looked up on first use).  Clamped to a safe
 * range so a misconfigured cvar can't divide by zero or sample
 * an absurdly tiny tile. */
static cvar_t *s_avfx_snow_uv_scale_cv;
static float GL_GetAvfxSnowVolumeUVScale(void)
{
    if (!s_avfx_snow_uv_scale_cv)
        s_avfx_snow_uv_scale_cv = Cvar_FindVar("cl_avfx_snow_volume_uv_scale");
    float v = s_avfx_snow_uv_scale_cv ? s_avfx_snow_uv_scale_cv->value
                                      : R_AVFX_VOLUME_DEFAULT_UV_SCALE;
    if (v < 16.0f)  v = 16.0f;
    if (v > 256.0f) v = 256.0f;
    return v;
}

/* Lazy-registered handle for the snow-blanket material texture.
 * Re-resolves when r_registration_sequence changes (map load).  NOTE
 * (PO Bugs/66, 2026-06-11): a `vid_restart` does NOT bump
 * r_registration_sequence yet destroys+recreates the GL context, so the
 * seq-gate cannot self-heal there — GL_AvfxResetSnowBlanketCache() is
 * called from R_Shutdown (after GL_ShutdownImages) to force a fresh
 * re-register on every renderer/image restart, total OR partial.
 * Falls back to TEXNUM_WHITE (NOT TEXNUM_PARTICLE) when the asset is
 * absent so a missing blanket can never render the snow black. */
static qhandle_t s_avfx_snow_blanket_handle;
static unsigned  s_avfx_snow_blanket_seq;
static int       s_avfx_snow_blanket_texnum_cached;

/* AVFX snow surface STYLE family (TZ 2026-06-22) — selectable textured snow.
 * Style 0 = the classic snow_blanket above; styles 1..20 are reference-derived
 * powder/crystal/drift tiles installed at pics/q2prox/avfx/ss/ by
 * tools/install_snow_surface_pack.py.  Same lazy-register + seq-gate + explicit
 * renderer-restart reset discipline as the blanket so a vid_restart can never
 * strand a dead texnum (PO Bugs/66 class).  A missing style tile falls back to
 * the classic blanket (never black). */
#define AVFX_SNOW_SURFACE_STYLE_COUNT 20
/* SHORT runtime names `s1`..`s20` (PO-requested) — the descriptive pack names
 * overflowed MAX_QPATH (64) once `pics/` + `.png` were added ("Filename too long"
 * → silent classic fallback).  Descriptive style names (Frost filigree, Fine
 * powder, …) live in the menu, the cvar metadata and
 * SnowRefs_Work\…\snow_surface_pack_catalog.md. */
static const char *const s_avfx_snow_surface_names[AVFX_SNOW_SURFACE_STYLE_COUNT] = {
    "q2prox/avfx/ss/s1",    /* Frost filigree */
    "q2prox/avfx/ss/s2",    /* Fine powder */
    "q2prox/avfx/ss/s3",    /* Wind brushed crust */
    "q2prox/avfx/ss/s4",    /* Soft pillow mounds */
    "q2prox/avfx/ss/s5",    /* Granular packed crust */
    "q2prox/avfx/ss/s6",    /* Dimpled drift */
    "q2prox/avfx/ss/s7",    /* Blue ice granules */
    "q2prox/avfx/ss/s8",    /* Crushed crystals */
    "q2prox/avfx/ss/s9",    /* Dense snow crust */
    "q2prox/avfx/ss/s10",   /* Sparse dimple field */
    "q2prox/avfx/ss/s11",   /* Smooth wind waves */
    "q2prox/avfx/ss/s12",   /* Sharp drift ridges */
    "q2prox/avfx/ss/s13",   /* Fresh fluffy powder */
    "q2prox/avfx/ss/s14",   /* Deep drift ridges */
    "q2prox/avfx/ss/s15",   /* Frosted clumps */
    "q2prox/avfx/ss/s16",   /* Cold velvet powder */
    "q2prox/avfx/ss/s17",   /* Ice pellet grain */
    "q2prox/avfx/ss/s18",   /* Wind ripple */
    "q2prox/avfx/ss/s19",   /* Chunky packed snow */
    "q2prox/avfx/ss/s20",   /* Blue dune drift */
};
static qhandle_t s_avfx_snow_surface_handle[AVFX_SNOW_SURFACE_STYLE_COUNT];
static int       s_avfx_snow_surface_texnum[AVFX_SNOW_SURFACE_STYLE_COUNT];
static bool      s_avfx_snow_surface_tried[AVFX_SNOW_SURFACE_STYLE_COUNT];
static bool      s_avfx_snow_surface_warned[AVFX_SNOW_SURFACE_STYLE_COUNT];
static unsigned  s_avfx_snow_surface_seq;

/* PO Bugs/66 (2026-06-11) — reset the snow-blanket image cache so the next
 * GL_GetAvfxSnowBlanketTexnum re-registers from scratch.  Called from
 * R_Shutdown (right after GL_ShutdownImages, before the total/partial gate)
 * on EVERY renderer/image restart: vid_restart destroys+recreates the GL
 * context but does NOT bump r_registration_sequence (and a partial restart
 * even resets it), so the seq-gated re-register never self-heals and the
 * cached texnum points at a dead/recycled name → black snow.  Same file-
 * static-id-survives-context-death class as the 2026-06-10 audit; the blanket
 * lives in tess.c and was missed then. */
void GL_AvfxResetSnowBlanketCache(void)
{
    s_avfx_snow_blanket_seq           = 0;
    s_avfx_snow_blanket_handle        = 0;
    s_avfx_snow_blanket_texnum_cached = 0;

    /* Same renderer-restart invalidation for the selectable style tiles. */
    s_avfx_snow_surface_seq = 0;
    for (int i = 0; i < AVFX_SNOW_SURFACE_STYLE_COUNT; i++) {
        s_avfx_snow_surface_handle[i] = 0;
        s_avfx_snow_surface_texnum[i] = 0;
        s_avfx_snow_surface_tried[i]  = false;
        s_avfx_snow_surface_warned[i] = false;
    }
}

int GL_GetAvfxSnowBlanketTexnum(void)
{
    if (s_avfx_snow_blanket_seq != r_registration_sequence) {
        s_avfx_snow_blanket_seq    = r_registration_sequence;
        s_avfx_snow_blanket_handle = R_RegisterImage(
            "q2prox/avfx/snow_blanket",
            IT_PIC,
            IF_PERMANENT | IF_MAP_SCOPED | IF_OPTIONAL | IF_REPEAT);
        s_avfx_snow_blanket_texnum_cached = 0;
        if (s_avfx_snow_blanket_handle > 0) {
            const image_t *img = IMG_ForHandle(s_avfx_snow_blanket_handle);
            if (img && img->texnum > 0
             && img->texnum != TEXNUM_DEFAULT)
                s_avfx_snow_blanket_texnum_cached = img->texnum;
        }
    }
    /* PO Bugs/66 (2026-06-11) — vid_restart does NOT bump r_registration_sequence
     * (verified: the re-register fires once on map load and never again across a
     * vid_restart), yet it DESTROYS+recreates the GL context.  So the cached
     * texnum here is a stale name from the dead context and samples BLACK (mode-13
     * diag confirmed a black snow blanket; only the flashlight re-whitened it).
     * The fix is the explicit cache reset in GL_AvfxResetSnowBlanketCache(), called
     * from R_Shutdown right after GL_ShutdownImages (covers total AND partial
     * restarts) so the next call here fully re-registers in the fresh context.  Fallback is
     * now TEXNUM_WHITE (not TEXNUM_PARTICLE) so a missing blanket can never render
     * the snow BLACK — worst case it is flat white, which reads as snow. */
    return s_avfx_snow_blanket_texnum_cached
         ? s_avfx_snow_blanket_texnum_cached
         : TEXNUM_WHITE;
}

/* TZ 2026-06-22 — resolve the texnum for a snow surface style.  style 0 (or any
 * out-of-range value) returns the classic snow_blanket; styles 1..20 lazily
 * register the matching reference-derived tile and cache its texnum, retrying
 * once per registration sequence.  A missing/invalid style tile warns once and
 * falls back to the classic blanket so snow is never black/see-through. */
int GL_GetAvfxSnowSurfaceTexnum(int style)
{
    if (style <= 0 || style > AVFX_SNOW_SURFACE_STYLE_COUNT)
        return GL_GetAvfxSnowBlanketTexnum();

    int idx = style - 1;
    if (s_avfx_snow_surface_seq != r_registration_sequence) {
        s_avfx_snow_surface_seq = r_registration_sequence;
        for (int i = 0; i < AVFX_SNOW_SURFACE_STYLE_COUNT; i++) {
            s_avfx_snow_surface_handle[i] = 0;
            s_avfx_snow_surface_texnum[i] = 0;
            s_avfx_snow_surface_tried[i]  = false;
            s_avfx_snow_surface_warned[i] = false;
        }
    }
    if (!s_avfx_snow_surface_tried[idx]) {
        s_avfx_snow_surface_tried[idx]  = true;
        s_avfx_snow_surface_handle[idx] = R_RegisterImage(
            s_avfx_snow_surface_names[idx],
            IT_PIC,
            IF_PERMANENT | IF_MAP_SCOPED | IF_OPTIONAL | IF_REPEAT);
        if (s_avfx_snow_surface_handle[idx] > 0) {
            const image_t *img = IMG_ForHandle(s_avfx_snow_surface_handle[idx]);
            if (img && img->texnum > 0 && img->texnum != TEXNUM_DEFAULT)
                s_avfx_snow_surface_texnum[idx] = img->texnum;
        }
    }
    if (s_avfx_snow_surface_texnum[idx])
        return s_avfx_snow_surface_texnum[idx];

    if (!s_avfx_snow_surface_warned[idx]) {
        s_avfx_snow_surface_warned[idx] = true;
        Com_WPrintf("AVFX snow surface style %d asset missing (%s) — "
                    "using classic snow blanket.\n",
                    style, s_avfx_snow_surface_names[idx]);
    }
    return GL_GetAvfxSnowBlanketTexnum();
}

/* Live-selected snow surface texnum: reads cl_avfx_snow_surface_style each call
 * (same pattern as the uv_scale lookups) so menu/console changes apply on the
 * next material draw with no vid_restart / map reload. */
int GL_GetAvfxSelectedSnowSurfaceTexnum(void)
{
    static cvar_t *s_style_cv;
    if (!s_style_cv)
        s_style_cv = Cvar_FindVar("cl_avfx_snow_surface_style");
    return GL_GetAvfxSnowSurfaceTexnum(s_style_cv ? s_style_cv->integer : 1);
}

/* Compute the cell-edge ring (sb / st) for a volume overlay.  Both
 * top and side emitters share this geometry; pulled out into a
 * helper so the two sub-passes (depth-writing top, alpha-only side)
 * do not duplicate the per-vertex math. */
static void GL_AvfxSnowVolumeRing(const r_avfx_overlay_t *ov,
                                  vec3_t sb0, vec3_t sb1, vec3_t sb2, vec3_t sb3,
                                  vec3_t st0, vec3_t st1, vec3_t st2, vec3_t st3)
{
    vec3_t lift;
    VectorScale(ov->normal, ov->volume_height, lift);

    vec3_t spu, snu, spv, snv;
    VectorScale(ov->axis_u,  R_AVFX_VOLUME_SIDE_HALF_WU, spu);
    VectorScale(ov->axis_u, -R_AVFX_VOLUME_SIDE_HALF_WU, snu);
    VectorScale(ov->axis_v,  R_AVFX_VOLUME_SIDE_HALF_WU, spv);
    VectorScale(ov->axis_v, -R_AVFX_VOLUME_SIDE_HALF_WU, snv);

    VectorAdd(ov->origin, snu, sb0); VectorAdd(sb0, snv, sb0);
    VectorAdd(ov->origin, spu, sb1); VectorAdd(sb1, snv, sb1);
    VectorAdd(ov->origin, spu, sb2); VectorAdd(sb2, spv, sb2);
    VectorAdd(ov->origin, snu, sb3); VectorAdd(sb3, spv, sb3);
    VectorAdd(sb0, lift, st0);
    VectorAdd(sb1, lift, st1);
    VectorAdd(sb2, lift, st2);
    VectorAdd(sb3, lift, st3);
}

/* Top of the volume cap.  Always 6 verts (one quad / two triangles).
 * Drawn with depth-write enabled so the solid snow body occludes
 * distant particles falling behind a hanging pit-edge cell. */
static int GL_EmitAvfxOverlaySnowVolumeTop(const r_avfx_overlay_t *ov, vec_t *dst_vert)
{
    vec3_t sb0, sb1, sb2, sb3;
    vec3_t st0, st1, st2, st3;
    GL_AvfxSnowVolumeRing(ov, sb0, sb1, sb2, sb3, st0, st1, st2, st3);
    (void)sb0; (void)sb1; (void)sb2; (void)sb3;

    uint32_t top_color = ov->rgba.u32;

    /* Phase 2A — world-projected UV per vertex.  Texture wraps
     * seamlessly across cell boundaries because adjacent cells
     * share the same axis_u/axis_v projection (within a bucket
     * → identical, between buckets with same basis → also
     * identical).  Default scale 64 wu / tile means a 32-wu
     * cell covers half a tile diagonally; controlled at runtime
     * by `cl_avfx_snow_volume_uv_scale`. */
    const float uv_inv = 1.0f / GL_GetAvfxSnowVolumeUVScale();
#define VOL_TC_TOP(P, _S, _T) do {                                   \
        (_S) = DotProduct((P), ov->axis_u) * uv_inv;                 \
        (_T) = DotProduct((P), ov->axis_v) * uv_inv;                 \
    } while (0)

    /* --- top quad (uses the side top ring st0..st3): world-projected
     * UV from each vertex's tangent-plane position.  Texture grain
     * spans cells without per-cell restart. */
    float ts0_s, ts0_t, ts1_s, ts1_t, ts2_s, ts2_t, ts3_s, ts3_t;
    VOL_TC_TOP(st0, ts0_s, ts0_t);
    VOL_TC_TOP(st1, ts1_s, ts1_t);
    VOL_TC_TOP(st2, ts2_s, ts2_t);
    VOL_TC_TOP(st3, ts3_s, ts3_t);

    VectorCopy(st0, dst_vert);
    dst_vert[3] = ts0_s; dst_vert[4] = ts0_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

    VectorCopy(st3, dst_vert);
    dst_vert[3] = ts3_s; dst_vert[4] = ts3_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

    VectorCopy(st2, dst_vert);
    dst_vert[3] = ts2_s; dst_vert[4] = ts2_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

    VectorCopy(st0, dst_vert);
    dst_vert[3] = ts0_s; dst_vert[4] = ts0_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

    VectorCopy(st2, dst_vert);
    dst_vert[3] = ts2_s; dst_vert[4] = ts2_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

    VectorCopy(st1, dst_vert);
    dst_vert[3] = ts1_s; dst_vert[4] = ts1_t;
    WN32(dst_vert + 5, top_color);
    dst_vert += 6;

#undef VOL_TC_TOP
    return 6;
}

/* Side bevel faces of the volume cap — 0..4 quads of 6 verts each
 * depending on `edge_mask`.  Drawn WITHOUT depth-write so adjacent
 * volume cells visible through a translucent sidewall are not
 * occluded behind a near sidewall's depth value.  Top of this side
 * doesn't need to occlude — top quad already wrote depth in its own
 * sub-pass. */
static int GL_EmitAvfxOverlaySnowVolumeSides(const r_avfx_overlay_t *ov, vec_t *dst_vert)
{
    int vcount = 0;
    if (!ov->edge_mask)
        return 0;

    vec3_t sb0, sb1, sb2, sb3;
    vec3_t st0, st1, st2, st3;
    GL_AvfxSnowVolumeRing(ov, sb0, sb1, sb2, sb3, st0, st1, st2, st3);

    const float uv_inv = 1.0f / GL_GetAvfxSnowVolumeUVScale();
    uint32_t top_color = ov->rgba.u32;

    /* Side alpha: top vertices at full top alpha (matches the top
     * cap so the wall reads opaque from any angle), base vertices
     * at 0.85× for a tiny softening at the wall-to-ground join.
     * Bugs/34 followup: previous 0.85/0.55 left walls translucent
     * enough to expose pit-wall geometry behind sidewalls hanging
     * over a chasm — looked like flicker because z-fight with the
     * world wall at the cell-edge boundary made the sidewall blink
     * between visible and not.  Near-opaque sides hide that. */
    color_t top_c, side_top_c, side_bot_c;
    top_c.u32      = top_color;
    side_top_c     = top_c;
    side_bot_c     = top_c;
    int side_top_a = top_c.u8[3];                        /* ×1.00 */
    int side_bot_a = (top_c.u8[3] * 242 + 128) >> 8;     /* ×0.95 */
    if (side_top_a > 255) side_top_a = 255;
    if (side_bot_a > 255) side_bot_a = 255;
    side_top_c.u8[3] = (uint8_t)side_top_a;
    side_bot_c.u8[3] = (uint8_t)side_bot_a;
    uint32_t st_col = side_top_c.u32;
    uint32_t sb_col = side_bot_c.u32;

    /* Side TC: world-projected with along-edge × vertical-height
     * mapping.  S axis = the wall's tangent component (axis_u for
     * V-aligned walls, axis_v for U-aligned walls), T axis =
     * vertical projection along the surface normal.  Texture wraps
     * smoothly along the wall length and within the wall's
     * vertical band, so adjacent walls on the same row of cells
     * meet without a UV restart. */
#define EMIT_SIDE_QUAD(BL, BR, TL, TR, EDGE_AXIS) do {              \
        float bls = DotProduct(BL, EDGE_AXIS) * uv_inv;             \
        float blt = DotProduct(BL, ov->normal) * uv_inv;            \
        float brs = DotProduct(BR, EDGE_AXIS) * uv_inv;             \
        float brt = DotProduct(BR, ov->normal) * uv_inv;            \
        float tls = DotProduct(TL, EDGE_AXIS) * uv_inv;             \
        float tlt = DotProduct(TL, ov->normal) * uv_inv;            \
        float trs = DotProduct(TR, EDGE_AXIS) * uv_inv;             \
        float trt = DotProduct(TR, ov->normal) * uv_inv;            \
        VectorCopy(BL, dst_vert);                                    \
        dst_vert[3] = bls; dst_vert[4] = blt;                        \
        WN32(dst_vert + 5, sb_col); dst_vert += 6;                   \
        VectorCopy(TL, dst_vert);                                    \
        dst_vert[3] = tls; dst_vert[4] = tlt;                        \
        WN32(dst_vert + 5, st_col); dst_vert += 6;                   \
        VectorCopy(TR, dst_vert);                                    \
        dst_vert[3] = trs; dst_vert[4] = trt;                        \
        WN32(dst_vert + 5, st_col); dst_vert += 6;                   \
        VectorCopy(BL, dst_vert);                                    \
        dst_vert[3] = bls; dst_vert[4] = blt;                        \
        WN32(dst_vert + 5, sb_col); dst_vert += 6;                   \
        VectorCopy(TR, dst_vert);                                    \
        dst_vert[3] = trs; dst_vert[4] = trt;                        \
        WN32(dst_vert + 5, st_col); dst_vert += 6;                   \
        VectorCopy(BR, dst_vert);                                    \
        dst_vert[3] = brs; dst_vert[4] = brt;                        \
        WN32(dst_vert + 5, sb_col); dst_vert += 6;                   \
        vcount += 6;                                                 \
    } while (0)

    /* Side faces use the sb / st rings (cell-edge offset), NOT the
     * t ring (which is at the round-alpha top extent and would
     * hang past geometry). */
    if (ov->edge_mask & R_AVFX_OVERLAY_EDGE_U_POS) {
        EMIT_SIDE_QUAD(sb1, sb2, st1, st2, ov->axis_v);
    }
    if (ov->edge_mask & R_AVFX_OVERLAY_EDGE_U_NEG) {
        EMIT_SIDE_QUAD(sb3, sb0, st3, st0, ov->axis_v);
    }
    if (ov->edge_mask & R_AVFX_OVERLAY_EDGE_V_POS) {
        EMIT_SIDE_QUAD(sb2, sb3, st2, st3, ov->axis_u);
    }
    if (ov->edge_mask & R_AVFX_OVERLAY_EDGE_V_NEG) {
        EMIT_SIDE_QUAD(sb0, sb1, st0, st1, ov->axis_u);
    }

#undef EMIT_SIDE_QUAD
    return vcount;
}

#define R_AVFX_VOLUME_TOP_VERTS    6
#define R_AVFX_VOLUME_SIDE_VERTS_MAX  24   /* 4 sides × 6 verts each */
#define R_AVFX_VOLUME_VERTS_MAX  30   /* legacy combined cap (unused) */

/* Developer-console fixture registered privately by refresh/main.c.  Keep it
 * out of the public renderer interface while still giving the compiler a
 * declaration before the external definition. */
void GL_AvfxOverlayTextureOwnershipFixture_f(void);

/* One seam for the texture ownership of every legacy AVFX overlay batch.
 * The fixture below exercises this exact call rather than a copied model of
 * the draw path. */
static void GL_AvfxOverlayBindTexture_(glTmu_t tmu, GLuint texnum)
{
    /* AVFX contains private/raw GL passes that are intentionally outside the
     * normal texture-state machine.  A stale cache hit here turns the soft
     * particle/puddle mask into whichever map or effect texture a prior pass
     * left physically bound.  This module owns every sampler it consumes:
     * invalidate the shared observation, then establish real state. */
    gls.texnums[tmu] = ~(GLuint)0;
    GL_BindTexture(tmu, texnum);
}

void GL_AvfxOverlayTextureOwnershipFixture_f(void)
{
    const glTmu_t tmu = TMU_TEXTURE;
    const GLuint expected = TEXNUM_PARTICLE;
    const GLuint wrong = TEXNUM_DEFAULT;
    const glTmu_t saved_tmu = gls.server_tmu;
    GLint actual = 0;
    int checks = 0, failures = 0;

    /* Establish a coherent starting point without trusting the cache. */
    gls.texnums[tmu] = ~(GLuint)0;
    GL_BindTexture(tmu, expected);

    /* Model the real bug class: a private/raw AVFX pass changes physical GL
     * state without reconciling the shared q2pro texture cache. */
    if (qglBindTextureUnit) {
        qglBindTextureUnit(tmu, wrong);
    } else {
        GL_ActiveTexture(tmu);
        qglBindTexture(GL_TEXTURE_2D, wrong);
    }
    GL_ActiveTexture(tmu);
    qglGetIntegerv(GL_TEXTURE_BINDING_2D, &actual);
    checks++;
    if ((GLuint)actual == expected)
        failures++;
    checks++;
    if (gls.texnums[tmu] != expected)
        failures++;

    /* This is the production legacy-overlay bind seam. */
    GL_AvfxOverlayBindTexture_(tmu, expected);
    GL_ActiveTexture(tmu);
    qglGetIntegerv(GL_TEXTURE_BINDING_2D, &actual);
    checks++;
    if ((GLuint)actual != expected)
        failures++;

    /* Never leave the deliberate corruption in the renderer. */
    gls.texnums[tmu] = ~(GLuint)0;
    GL_BindTexture(tmu, expected);
    GL_ActiveTexture(saved_tmu);

    Com_Printf("avfx_overlay_texture_fixture: checks=%d failures=%d "
               "expected=%u actual=%u result=%s\n",
               checks, failures, (unsigned)expected, (unsigned)actual,
               failures ? "FAIL" : "PASS");
}

#include "gl_avfx_overlay_visibility.h"

static void GL_DrawAvfxOverlayPass(uint8_t kind, bool match_equal,
                                   glStateBits_t bits, bool depth_bias)
{
    const r_avfx_overlay_t *src = glr.fd.avfx_overlays;
    int src_total = glr.fd.num_avfx_overlays;
    const float render_lift = depth_bias ? 2.0f : 0.0f;

    /* Phase 3h v3 / I2b 2026-05-13 — partition matching overlays into
     * rect (6 verts), fan (R_AVFX_FAN_N * 3 verts), volume (≤30 verts)
     * and I2b ring-stroke (R_AVFX_RING_STROKE_SEG * 6 = 96 verts)
     * sub-buckets.  Each geometry flag is mutually exclusive — an
     * overlay carries at most one of SNOW_MATERIAL_STAMP, SNOW_VOLUME,
     * FAN8, or RING_STROKE; otherwise it lands in the rect path. */
    static r_avfx_overlay_t bucket[16384];
    const int bucket_cap = (int)(sizeof(bucket) / sizeof(bucket[0]));
    if (kind == AVFX_OVERLAY_RING && match_equal) {
        avfx_legacy_ring_count_last = 0;
        avfx_legacy_ring_water_last = 0;
        avfx_legacy_ring_solid_last = 0;
        avfx_legacy_ring_vertices_last = 0;
    }
    int rect_count = 0;
    for (int i = 0; i < src_total && rect_count < bucket_cap; i++) {
        bool matches = (src[i].kind == kind);
        if (matches != match_equal) continue;
        if (!R_AvfxLiquidPlanar_RainAcceptOverlay(&src[i])) continue;
        if (GL_AvfxPuddleBodyScreenReplaced_(&src[i])) continue;
        if (GL_AvfxPuddleRingScreenReplaced_(&src[i])) continue;
        if (GL_AvfxWaterRingInstReplaced_(&src[i])) continue;
        /* Phase C7B (Codex 2026-05-07) — material stamps render in a
         * separate pass via R_AvfxRenderSnowMaterialStamps; the legacy
         * particle-textured overlay path skips them entirely. */
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_VOLUME) continue;
        if (src[i].flags & R_AVFX_OVERLAY_FAN8)        continue;
        if (src[i].flags & R_AVFX_OVERLAY_RING_STROKE) continue;
        if (!GL_AvfxOverlayVisible_(&src[i], render_lift)) continue;
        bucket[rect_count++] = src[i];
    }
    int fan_start = rect_count;
    int fan_count = 0;
    for (int i = 0; i < src_total && (fan_start + fan_count) < bucket_cap; i++) {
        bool matches = (src[i].kind == kind);
        if (matches != match_equal) continue;
        if (!R_AvfxLiquidPlanar_RainAcceptOverlay(&src[i])) continue;
        if (GL_AvfxPuddleBodyScreenReplaced_(&src[i])) continue;
        if (GL_AvfxPuddleRingScreenReplaced_(&src[i])) continue;
        if (GL_AvfxWaterRingInstReplaced_(&src[i])) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_VOLUME) continue;
        if (!(src[i].flags & R_AVFX_OVERLAY_FAN8))     continue;
        if (!GL_AvfxOverlayVisible_(&src[i], render_lift)) continue;
        bucket[fan_start + fan_count++] = src[i];
    }
    int vol_start = fan_start + fan_count;
    int vol_count = 0;
    for (int i = 0; i < src_total && (vol_start + vol_count) < bucket_cap; i++) {
        bool matches = (src[i].kind == kind);
        if (matches != match_equal) continue;
        if (!R_AvfxLiquidPlanar_RainAcceptOverlay(&src[i])) continue;
        if (GL_AvfxPuddleRingScreenReplaced_(&src[i])) continue;
        if (GL_AvfxWaterRingInstReplaced_(&src[i])) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP) continue;
        if (!(src[i].flags & R_AVFX_OVERLAY_SNOW_VOLUME)) continue;
        bucket[vol_start + vol_count++] = src[i];
    }
    int stroke_start = vol_start + vol_count;
    int stroke_count = 0;
    for (int i = 0; i < src_total && (stroke_start + stroke_count) < bucket_cap; i++) {
        bool matches = (src[i].kind == kind);
        if (matches != match_equal) continue;
        if (!R_AvfxLiquidPlanar_RainAcceptOverlay(&src[i])) continue;
        if (GL_AvfxPuddleRingScreenReplaced_(&src[i])) continue;
        if (GL_AvfxWaterRingInstReplaced_(&src[i])) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_MATERIAL_STAMP) continue;
        if (src[i].flags & R_AVFX_OVERLAY_SNOW_VOLUME) continue;
        if (!(src[i].flags & R_AVFX_OVERLAY_RING_STROKE)) continue;
        if (!GL_AvfxOverlayVisible_(&src[i], 0)) continue;
        bucket[stroke_start + stroke_count++] = src[i];
    }
    if (kind == AVFX_OVERLAY_RING && match_equal) {
        int end = stroke_start + stroke_count;
        avfx_legacy_ring_count_last = end;
        for (int i = 0; i < end; i++) {
            const r_avfx_overlay_t *ov = &bucket[i];
            if (ov->flags & R_AVFX_OVERLAY_WATER_CONFORM)
                avfx_legacy_ring_water_last++;
            if (ov->flags & R_AVFX_OVERLAY_SOLID_CONFORM)
                avfx_legacy_ring_solid_last++;
            if (ov->flags & R_AVFX_OVERLAY_RING_STROKE)
                avfx_legacy_ring_vertices_last += GL_AvfxOverlayRingStrokeVerts(ov);
            else if (ov->flags & R_AVFX_OVERLAY_FAN8)
                avfx_legacy_ring_vertices_last += GL_AvfxOverlayFanVerts(ov);
            else
                avfx_legacy_ring_vertices_last += 6;
        }
    }
    if (!rect_count && !fan_count && !vol_count && !stroke_count)
        return;

    GL_LoadUniforms();  /* Per-category gain may have changed since the outer pass. */

    /* 2026-06-08 — puddle overlays are translucent, depth-tested
     * surface layers.  At Ultra density hundreds of fan stamps can sit
     * nearly coplanar with the floor; at grazing view angles the depth
     * equality can flip per fragment and read as camera-dependent bare
     * floor chunks.  Pull only the puddle pass slightly toward the
     * viewer (polygon offset + a tiny normal lift in emitted vertices),
     * just like the accepted snow material pass does, while keeping
     * depth writes disabled so overlays never become occluders. */
    if (depth_bias) {
        qglEnable(GL_POLYGON_OFFSET_FILL);
        qglPolygonOffset(-1.0f, -1.0f);
    }

    /* Rect sub-pass — 6 verts/overlay, classic chunk size. */
    if (rect_count) {
        int total    = rect_count;
        int chunk_cap = TESS_MAX_VERTICES / 6;
        int idx       = 0;
        do {
            GL_AvfxOverlayBindTexture_(TMU_TEXTURE, TEXNUM_PARTICLE);
            GL_StateBits(bits);
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

            int count    = min(total, chunk_cap);
            total       -= count;
            int numverts = count * 6;

            GL_EmitAvfxOverlayChunkRect(&bucket[idx], count,
                                        tess.vertices, render_lift);
            idx += count;

            GL_LockArrays(numverts);
            qglDrawArrays(GL_TRIANGLES, 0, numverts);
            GL_GpuTimerMarkWork(1);

            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(numverts, 0, NULL);

            GL_UnlockArrays();
        } while (total);
    }

    /* Fan sub-pass — (R_AVFX_FAN_N * 3) verts/overlay; chunk_cap
     * scales accordingly so a single chunk never exceeds the tess
     * vertex buffer.  At N=16 → 48 verts/overlay → chunk_cap = 128. */
    if (fan_count) {
        /* Variable vertex count per overlay (a solid-conformed body subdivides
         * radially), so pack chunks by accumulating GL_AvfxOverlayFanVerts up to
         * the buffer bound — same shape as the ring-stroke sub-pass. */
        int total = fan_count;
        int idx   = fan_start;
        while (total > 0) {
            GL_AvfxOverlayBindTexture_(TMU_TEXTURE, TEXNUM_PARTICLE);
            GL_StateBits(bits);
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

            int count = 0;
            int numverts = 0;
            while (count < total) {
                int next_verts = GL_AvfxOverlayFanVerts(&bucket[idx + count]);
                if (next_verts > TESS_MAX_VERTICES)
                    next_verts = TESS_MAX_VERTICES;
                if (count > 0 && numverts + next_verts > TESS_MAX_VERTICES)
                    break;
                numverts += next_verts;
                count++;
                if (numverts >= TESS_MAX_VERTICES)
                    break;
            }
            if (count <= 0)
                break;

            numverts = GL_EmitAvfxOverlayChunkFan(&bucket[idx], count,
                                                  tess.vertices, render_lift);
            idx   += count;
            total -= count;

            GL_LockArrays(numverts);
            qglDrawArrays(GL_TRIANGLES, 0, numverts);
            GL_GpuTimerMarkWork(1);

            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(numverts, 0, NULL);

            GL_UnlockArrays();
        }
    }

    /* I2b 2026-05-13 — ring stroke sub-pass for AVFX_OVERLAY_RING +
     * R_AVFX_OVERLAY_RING_STROKE.  Thin annulus stripe geometry
     * (stroke_segments × 6 verts; default 16 × 6 = 96 verts/overlay).
     * Same texture binding and state bits as rect/fan — TEXNUM_PARTICLE
     * sampled at the center (0.5, 0.5) for every vertex so the stroke
     * carries uniform alpha modulated only by per-vertex color.  This
     * is the path that gives the accepted thin-O rain ring outline
     * with one overlay submit replacing 16 RF_BEAM ents. */
    if (stroke_count) {
        int total     = stroke_count;
        int idx       = stroke_start;
        while (total > 0) {
            GL_AvfxOverlayBindTexture_(TMU_TEXTURE, TEXNUM_PARTICLE);
            GL_StateBits(bits);
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

            int count = 0;
            int numverts = 0;
            while (count < total) {
                int next_verts = GL_AvfxOverlayRingStrokeVerts(&bucket[idx + count]);
                if (count > 0 && numverts + next_verts > TESS_MAX_VERTICES)
                    break;
                if (next_verts > TESS_MAX_VERTICES)
                    next_verts = TESS_MAX_VERTICES;
                numverts += next_verts;
                count++;
                if (numverts >= TESS_MAX_VERTICES)
                    break;
            }
            if (count <= 0)
                break;

            numverts = GL_EmitAvfxOverlayChunkRingStroke(&bucket[idx], count, tess.vertices);
            idx += count;
            total -= count;

            GL_LockArrays(numverts);
            qglDrawArrays(GL_TRIANGLES, 0, numverts);
            GL_GpuTimerMarkWork(1);

            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(numverts, 0, NULL);

            GL_UnlockArrays();
        }
    }

    /* Phase 3j (B-lite, 2026-05-06) — snow volume sub-pass.
     * Bugs/34 split: top quads (depth-write ON) and side quads
     * (depth-write OFF) emit as TWO separate batches.
     *
     * Why split: the volume cap should occlude distant particles
     * (snowflakes falling far behind a hanging pit-edge cell would
     * otherwise visibly bleed through the snow body — fixed by
     * writing depth on the top).  But the same depth-write on the
     * partially-transparent side bevel walls caused the OPPOSITE
     * problem — adjacent volume cells visible through a translucent
     * sidewall were being depth-culled, so the player saw bare wall
     * behind the sidewall instead of the next cell's snow.  Sides
     * therefore keep the legacy `GLS_DEPTHMASK_FALSE` so they
     * compose over distant geometry (and other snow cells) without
     * occluding them.
     *
     * Texture is the registered snow blanket (q2prox/avfx/
     * snow_blanket); falls back to TEXNUM_PARTICLE if the asset is
     * missing. */
    int vol_texnum = GL_GetAvfxSelectedSnowSurfaceTexnum();

    /* Bugs/34 v3 — switch volume top + side to alpha-test instead
     * of alpha-blend.  Alpha blending was leaking 16-30% of the
     * background through every snow pixel (vertex × texture alpha
     * × blend math), and the result was repeatedly flagged by PO
     * as "стеклянная плита" / "мигает прозрачно".  Alpha-test
     * with the engine's 0.666 cutoff makes snow opaque where the
     * texture alpha is high (which is everywhere, since the snow
     * texture is mostly opaque), discards a thin strip of pixels
     * where vertex×texture alpha drops below threshold (gives a
     * soft natural fade at the wall-to-floor join), and writes
     * depth properly so distant geometry / particles get
     * occluded by the snow body. */
    glStateBits_t vol_bits =
        (bits & ~GLS_DEPTHMASK_FALSE & ~GLS_BLEND_MASK)
        | GLS_ALPHATEST_ENABLE;

    /* --- Pass A: tops ----------------------------------------- */
    if (vol_count) {
        int total     = vol_count;
        int chunk_cap = TESS_MAX_VERTICES / R_AVFX_VOLUME_TOP_VERTS;
        int idx       = vol_start;
        do {
            GL_AvfxOverlayBindTexture_(TMU_TEXTURE, vol_texnum);
            GL_StateBits(vol_bits);
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

            int count = min(total, chunk_cap);
            total    -= count;
            int numverts = 0;
            vec_t *dst = tess.vertices;
            for (int k = 0; k < count; k++) {
                int written = GL_EmitAvfxOverlaySnowVolumeTop(&bucket[idx + k], dst);
                dst      += written * 6;
                numverts += written;
            }
            idx += count;

            if (numverts) {
                GL_LockArrays(numverts);
                qglDrawArrays(GL_TRIANGLES, 0, numverts);
                GL_GpuTimerMarkWork(1);

                if (gl_showtris->integer & SHOWTRIS_FX)
                    GL_DrawOutlines(numverts, 0, NULL);

                GL_UnlockArrays();
            }
        } while (total);
    }

    /* --- Pass B: sides --------------------------------------- */
    if (vol_count) {
        int total     = vol_count;
        int chunk_cap = TESS_MAX_VERTICES / R_AVFX_VOLUME_SIDE_VERTS_MAX;
        if (chunk_cap < 1) chunk_cap = 1;
        int idx       = vol_start;
        do {
            GL_AvfxOverlayBindTexture_(TMU_TEXTURE, vol_texnum);
            GL_StateBits(vol_bits);
            GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

            int count = min(total, chunk_cap);
            total    -= count;
            int numverts = 0;
            vec_t *dst = tess.vertices;
            for (int k = 0; k < count; k++) {
                int written = GL_EmitAvfxOverlaySnowVolumeSides(&bucket[idx + k], dst);
                dst      += written * 6;
                numverts += written;
            }
            idx += count;

            if (numverts) {
                GL_LockArrays(numverts);
                qglDrawArrays(GL_TRIANGLES, 0, numverts);
                GL_GpuTimerMarkWork(1);

                if (gl_showtris->integer & SHOWTRIS_FX)
                    GL_DrawOutlines(numverts, 0, NULL);

                GL_UnlockArrays();
            }
        } while (total);
    }

    if (depth_bias)
        qglDisable(GL_POLYGON_OFFSET_FILL);
}

/* Materialise the exact EGL/ANGLE pixel executable used by the first
 * lightning cloud-illumination blob.  Link prewarm already owns this key, but
 * ANGLE creates the COLOR0+COLOR1 backend variant only after a real draw that
 * produces fragments.  A tiny synthetic FAN8 record goes through the same
 * production emitter, VA_EFFECT layout, particle texture and state-bit route
 * while the loading helper owns the screen.  WGL is deliberately untouched.
 */
bool GL_AvfxWarmCloudIllumFirstDraw(glStateBits_t *state_out)
{
    if (state_out)
        *state_out = 0;

    if (!gl_config.ver_es || !glr.framebuffer_bound
        || !glr.framebuffer_bloom_on)
        return false;

    /* Keep Auto prewarm reachability-based: this overlay cannot be emitted
     * unless the complete configured feature chain is enabled. */
    static const char *const required_cvars[] = {
        "cl_avfx",
        "cl_avfx_storm",
        "cl_avfx_lightning",
        "cl_avfx_lightning_realistic",
        "cl_avfx_lightning_cloud_illum",
    };
    for (int i = 0; i < q_countof(required_cvars); i++) {
        cvar_t *cv = Cvar_FindVar(required_cvars[i]);
        if (!cv || !cv->integer)
            return false;
    }
    cvar_t *intensity = Cvar_FindVar("cl_avfx_lightning_cloud_illum_intensity");
    if (intensity && intensity->value <= 0.001f)
        return false;

    r_avfx_overlay_t warm = { 0 };
    warm.kind = AVFX_OVERLAY_CLOUD_ILLUM;
    warm.flags = R_AVFX_OVERLAY_FAN8;
    warm.rgba.u8[0] = 220;
    warm.rgba.u8[1] = 225;
    warm.rgba.u8[2] = 255;
    warm.rgba.u8[3] = 255;

    /* Deterministic camera-facing production geometry with guaranteed
     * coverage inside the scoped 128x128 scene target. */
    VectorClear(glr.fd.vieworg);
    VectorClear(glr.fd.viewangles);
    glr.fd.fov_x = 90.0f;
    glr.fd.fov_y = 90.0f;
    GL_Setup3D();
    VectorMA(glr.fd.vieworg, 64.0f, glr.viewaxis[0], warm.origin);
    VectorNegate(glr.viewaxis[0], warm.normal);
    VectorCopy(glr.viewaxis[1], warm.axis_u);
    VectorCopy(glr.viewaxis[2], warm.axis_v);
    warm.extent_u_pos = warm.extent_u_neg = 32.0f;
    warm.extent_v_pos = warm.extent_v_neg = 32.0f;
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        warm.fan_extents[i] = 32.0f;

    r_avfx_overlay_t *saved_overlays = glr.fd.avfx_overlays;
    int saved_overlay_count = glr.fd.num_avfx_overlays;
    glr.fd.avfx_overlays = &warm;
    glr.fd.num_avfx_overlays = 1;

    GLboolean saved_scissor = qglIsEnabled(GL_SCISSOR_TEST);
    GLint saved_scissor_box[4] = { 0, 0, 0, 0 };
    qglGetIntegerv(GL_SCISSOR_BOX, saved_scissor_box);
    qglEnable(GL_SCISSOR_TEST);
    qglScissor(0, 0, glr.fd.width, glr.fd.height);
    qglStencilMask(0xFF);
    qglDepthMask(GL_TRUE);
    qglClearDepthf(1.0f);
    qglClearStencil(0);
    qglClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    /* The runtime cloud pass starts with the ordinary overlay state, replaces
     * alpha blend with additive blend, disables culling and, for its forced
     * post path, writes the lightning bloom-shell MRT output. */
    const glStateBits_t bits = GLS_BLEND_ADD | GLS_DEPTHMASK_FALSE
        | glr.fog_bits | GLS_CULL_DISABLE | GLS_BLOOM_GENERATE
        | GLS_BLOOM_SHELL | GLS_HDR_LIGHTNING_PEAK;
    GL_InvalidateStateBits();
    GL_LoadMatrix(glr.viewmatrix);
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_CLOUD_ILLUM, true, bits, false);
    qglFinish();
    GL_ShaderBinarySaveCurrentStateBitsPostDraw(bits);

    glr.fd.avfx_overlays = saved_overlays;
    glr.fd.num_avfx_overlays = saved_overlay_count;
    if (saved_scissor) {
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(saved_scissor_box[0], saved_scissor_box[1],
                   saved_scissor_box[2], saved_scissor_box[3]);
    } else {
        qglDisable(GL_SCISSOR_TEST);
    }
    GL_InvalidateStateBits();
    gls.u_block_dirty = true;
    if (state_out)
        *state_out = bits;
    return true;
}

/* P0 telemetry — Codex 2026-05-10 review #5: rename `draw_calls` to
 * `passes_last` because the value is the count of overlay sub-passes
 * (puddle / snowcap / ring / footprint / glint = 5), not real GL
 * submissions inside each pass. */
uint64_t  avfx_overlays_render_us;
int       avfx_overlays_count_last;
int       avfx_overlays_passes_last;
uint64_t  avfx_overlay_pass_us_last[7];
int       avfx_legacy_ring_count_last;
int       avfx_legacy_ring_water_last;
int       avfx_legacy_ring_solid_last;
int       avfx_legacy_ring_vertices_last;

/* Native WGL cannot safely submit a second external puddle GL_PATCHES draw.
 * The screen-depth implementation below is the sole tessellated body path. */

/* Legacy name retained at the renderer lifecycle call sites; it now owns the
 * screen-depth body's context-local GL objects. */
void GL_AvfxPuddlePatchUniformCacheReset(void)
{
    if (qglDeleteBuffers) {
        for (int i = 0; i < AVFX_PUDDLE_SCREEN_BATCHES; i++) {
            avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[i];
            if (batch->descriptor_ssbo[0])
                qglDeleteBuffers(AVFX_PUDDLE_SCREEN_RING, batch->descriptor_ssbo);
            if (batch->tile_ssbo[0])
                qglDeleteBuffers(AVFX_PUDDLE_SCREEN_RING, batch->tile_ssbo);
        }
        if (s_avfx_water_ring_ssbo[0])
            qglDeleteBuffers(AVFX_PUDDLE_SCREEN_RING, s_avfx_water_ring_ssbo);
    }
    if (s_avfx_water_ring_ebo && qglDeleteBuffers)
        qglDeleteBuffers(1, &s_avfx_water_ring_ebo);
    if (s_avfx_water_ring_vbo && qglDeleteBuffers)
        qglDeleteBuffers(1, &s_avfx_water_ring_vbo);
    if (s_avfx_water_ring_vao && qglDeleteVertexArrays)
        qglDeleteVertexArrays(1, &s_avfx_water_ring_vao);
    if (s_avfx_puddle_screen_ebo && qglDeleteBuffers)
        qglDeleteBuffers(1, &s_avfx_puddle_screen_ebo);
    if (s_avfx_puddle_screen_vbo && qglDeleteBuffers)
        qglDeleteBuffers(1, &s_avfx_puddle_screen_vbo);
    if (s_avfx_puddle_screen_vao && qglDeleteVertexArrays)
        qglDeleteVertexArrays(1, &s_avfx_puddle_screen_vao);
    for (int i = 0; i < AVFX_PUDDLE_SCREEN_BATCHES; i++) {
        avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[i];
        memset(batch->descriptor_ssbo, 0, sizeof(batch->descriptor_ssbo));
        memset(batch->tile_ssbo, 0, sizeof(batch->tile_ssbo));
        batch->descriptor_count = 0;
        batch->occupied_count = 0;
        batch->tile_count = 0;
        batch->index_count = 0;
        batch->tile_px = 0;
        batch->ssbo_index = 0;
        batch->replace_cpu = false;
    }
    s_avfx_puddle_screen_ebo = 0;
    s_avfx_puddle_screen_vbo = 0;
    s_avfx_puddle_screen_vao = 0;
    s_avfx_puddle_screen_prepared = false;
    memset(s_avfx_water_ring_ssbo, 0, sizeof(s_avfx_water_ring_ssbo));
    s_avfx_water_ring_vao = 0;
    s_avfx_water_ring_vbo = 0;
    s_avfx_water_ring_ebo = 0;
    s_avfx_water_ring_count = 0;
    s_avfx_water_ring_ssbo_index = 0;
    s_avfx_water_ring_prepared = false;
    s_avfx_water_ring_replace_cpu = false;

    Z_Free(s_avfx_puddle_tile_counts);
    Z_Free(s_avfx_puddle_tile_offsets);
    Z_Free(s_avfx_puddle_tile_cursor);
    Z_Free(s_avfx_puddle_tile_upload);
    s_avfx_puddle_tile_counts = NULL;
    s_avfx_puddle_tile_offsets = NULL;
    s_avfx_puddle_tile_cursor = NULL;
    s_avfx_puddle_tile_upload = NULL;
    s_avfx_puddle_tile_capacity = 0;
    s_avfx_puddle_tile_upload_capacity = 0;
}

static bool GL_AvfxPuddleScreenResources_(void)
{
    if (s_avfx_puddle_screen_vao && s_avfx_puddle_screen_vbo
        && s_avfx_puddle_screen_ebo) {
        bool complete = true;
        for (int i = 0; i < AVFX_PUDDLE_SCREEN_BATCHES; i++) {
            const avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[i];
            for (int j = 0; j < AVFX_PUDDLE_SCREEN_RING; j++)
                complete = complete && batch->descriptor_ssbo[j]
                    && batch->tile_ssbo[j];
        }
        if (complete)
            return true;
    }
    if (!qglGenVertexArrays || !qglGenBuffers || !qglDrawElementsInstanced)
        return false;

    static const GLfloat quad[8] = {
        -1.0f, -1.0f,  1.0f, -1.0f,
         1.0f,  1.0f, -1.0f,  1.0f
    };
    static const GLushort indices[6] = { 0, 1, 2, 0, 2, 3 };

    qglGenVertexArrays(1, &s_avfx_puddle_screen_vao);
    qglGenBuffers(1, &s_avfx_puddle_screen_vbo);
    qglGenBuffers(1, &s_avfx_puddle_screen_ebo);
    for (int i = 0; i < AVFX_PUDDLE_SCREEN_BATCHES; i++) {
        qglGenBuffers(AVFX_PUDDLE_SCREEN_RING,
                      s_avfx_puddle_screen_batches[i].descriptor_ssbo);
        qglGenBuffers(AVFX_PUDDLE_SCREEN_RING,
                      s_avfx_puddle_screen_batches[i].tile_ssbo);
    }
    bool complete = s_avfx_puddle_screen_vao && s_avfx_puddle_screen_vbo
        && s_avfx_puddle_screen_ebo;
    for (int i = 0; i < AVFX_PUDDLE_SCREEN_BATCHES; i++) {
        const avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[i];
        for (int j = 0; j < AVFX_PUDDLE_SCREEN_RING; j++)
            complete = complete && batch->descriptor_ssbo[j]
                && batch->tile_ssbo[j];
    }
    if (!complete) {
        GL_AvfxPuddlePatchUniformCacheReset();
        return false;
    }

    qglBindVertexArray(s_avfx_puddle_screen_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, s_avfx_puddle_screen_vbo);
    qglBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    qglEnableVertexAttribArray(VERT_ATTR_POS);
    qglVertexAttribPointer(VERT_ATTR_POS, 2, GL_FLOAT, GL_FALSE,
                           2 * sizeof(GLfloat), NULL);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_avfx_puddle_screen_ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    gls.currentva = VA_NONE;
    gls.currentbuffer[GLB_VBO] = 0;
    gls.currentbuffer[GLB_EBO] = 0;
    return true;
}

static bool GL_AvfxWaterRingResources_(void)
{
    if (s_avfx_water_ring_vao && s_avfx_water_ring_vbo
        && s_avfx_water_ring_ebo && s_avfx_water_ring_ssbo[0]
        && s_avfx_water_ring_ssbo[1] && s_avfx_water_ring_ssbo[2])
        return true;
    if (!qglGenVertexArrays || !qglGenBuffers || !qglDrawElementsInstanced)
        return false;

    GLfloat vertex_ids[AVFX_WATER_RING_VERTS];
    GLushort indices[AVFX_WATER_RING_VERTS];
    for (int i = 0; i < AVFX_WATER_RING_VERTS; i++) {
        vertex_ids[i] = (GLfloat)i;
        indices[i] = (GLushort)i;
    }

    qglGenVertexArrays(1, &s_avfx_water_ring_vao);
    qglGenBuffers(1, &s_avfx_water_ring_vbo);
    qglGenBuffers(1, &s_avfx_water_ring_ebo);
    qglGenBuffers(AVFX_PUDDLE_SCREEN_RING, s_avfx_water_ring_ssbo);
    if (!s_avfx_water_ring_vao || !s_avfx_water_ring_vbo
        || !s_avfx_water_ring_ebo || !s_avfx_water_ring_ssbo[0]
        || !s_avfx_water_ring_ssbo[1] || !s_avfx_water_ring_ssbo[2]) {
        GL_AvfxPuddlePatchUniformCacheReset();
        return false;
    }

    qglBindVertexArray(s_avfx_water_ring_vao);
    qglBindBuffer(GL_ARRAY_BUFFER, s_avfx_water_ring_vbo);
    qglBufferData(GL_ARRAY_BUFFER, sizeof(vertex_ids), vertex_ids, GL_STATIC_DRAW);
    qglEnableVertexAttribArray(VERT_ATTR_POS);
    qglVertexAttribPointer(VERT_ATTR_POS, 1, GL_FLOAT, GL_FALSE,
                           sizeof(GLfloat), NULL);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_avfx_water_ring_ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gls.currentva = VA_NONE;
    gls.currentbuffer[GLB_VBO] = 0;
    gls.currentbuffer[GLB_EBO] = 0;
    return true;
}

static bool GL_AvfxPuddleScreenBounds_(const r_avfx_overlay_t *ov,
                                        vec4_t bounds)
{
    vec3_t points[R_AVFX_FAN_N + 1];
    int count = 1;
    VectorCopy(ov->origin, points[0]);

    if (ov->flags & R_AVFX_OVERLAY_FAN8) {
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            float u = r_avfx_overlay_fan_dirs[i][0] * ov->fan_extents[i];
            float v = r_avfx_overlay_fan_dirs[i][1] * ov->fan_extents[i];
            VectorMA(ov->origin, u, ov->axis_u, points[count]);
            VectorMA(points[count], v, ov->axis_v, points[count]);
            count++;
        }
    } else {
        const float us[4] = {
            -ov->extent_u_neg, ov->extent_u_pos,
             ov->extent_u_pos, -ov->extent_u_neg
        };
        const float vs[4] = {
            -ov->extent_v_neg, -ov->extent_v_neg,
             ov->extent_v_pos,  ov->extent_v_pos
        };
        for (int i = 0; i < 4; i++) {
            VectorMA(ov->origin, us[i], ov->axis_u, points[count]);
            VectorMA(points[count], vs[i], ov->axis_v, points[count]);
            count++;
        }
    }

    const float tan_x = tanf(glr.fd.fov_x * (float)M_PI / 360.0f);
    const float tan_y = tanf(glr.fd.fov_y * (float)M_PI / 360.0f);
    if (tan_x <= 0.0001f || tan_y <= 0.0001f
        || glr.fd.width <= 0 || glr.fd.height <= 0)
        return false;

    float min_x = 1.0e30f, min_y = 1.0e30f;
    float max_x = -1.0e30f, max_y = -1.0e30f;
    int front = 0, behind = 0;
    const float lifts[2] = { -2.0f, Q2PX_BspTess_Radius() + 2.0f };
    for (int l = 0; l < 2; l++) {
        for (int i = 0; i < count; i++) {
            vec3_t p, d;
            VectorMA(points[i], lifts[l], ov->normal, p);
            VectorSubtract(p, glr.fd.vieworg, d);
            float z = DotProduct(d, glr.viewaxis[0]);
            if (z <= 1.0f) {
                behind++;
                continue;
            }
            front++;
            float x = -DotProduct(d, glr.viewaxis[1]) / (z * tan_x);
            float y =  DotProduct(d, glr.viewaxis[2]) / (z * tan_y);
            min_x = min(min_x, x); max_x = max(max_x, x);
            min_y = min(min_y, y); max_y = max(max_y, y);
        }
    }
    if (!front)
        return false;
    if (behind) {
        Vector4Set(bounds, -1.0f, -1.0f, 1.0f, 1.0f);
        return true;
    }

    const float pad_x = 4.0f / (float)glr.fd.width;
    const float pad_y = 4.0f / (float)glr.fd.height;
    min_x -= pad_x; min_y -= pad_y;
    max_x += pad_x; max_y += pad_y;
    if (max_x < -1.0f || min_x > 1.0f || max_y < -1.0f || min_y > 1.0f)
        return false;
    Vector4Set(bounds, Q_clipf(min_x, -1.0f, 1.0f),
               Q_clipf(min_y, -1.0f, 1.0f),
               Q_clipf(max_x, -1.0f, 1.0f),
               Q_clipf(max_y, -1.0f, 1.0f));
    return bounds[0] < bounds[2] && bounds[1] < bounds[3];
}

static void GL_AvfxPuddleScreenDescriptor_(const r_avfx_overlay_t *ov,
                                            const vec4_t bounds,
                                            bool ring,
                                            avfx_puddle_screen_desc_t *desc)
{
    memset(desc, 0, sizeof(*desc));
    VectorCopy(ov->origin, desc->rows[0]);
    desc->rows[0][3] = ring
        ? ((ov->flags & R_AVFX_OVERLAY_FAN8) ? 3.0f : 2.0f)
        : (ov->flags & R_AVFX_OVERLAY_FAN8) ? 1.0f : 0.0f;
    VectorCopy(ov->axis_u, desc->rows[1]);
    VectorCopy(ov->axis_v, desc->rows[2]);
    VectorCopy(ov->normal, desc->rows[3]);
    if (ring && (ov->flags & R_AVFX_OVERLAY_RING_STROKE)) {
        float outer = ov->extent_u_pos;
        float inner = max(outer - GL_AvfxOverlayRingStrokeWidth_(ov), 0.0f);
        Vector4Set(desc->rows[4], outer, inner, 0.0f, 0.0f);
    } else {
        Vector4Set(desc->rows[4], ov->extent_u_pos, ov->extent_u_neg,
                   ov->extent_v_pos, ov->extent_v_neg);
    }
    for (int i = 0; i < R_AVFX_FAN_N; i++)
        desc->rows[5 + i / 4][i & 3] = ov->fan_extents[i];
    for (int i = 0; i < 4; i++)
        desc->rows[13][i] = ov->rgba.u8[i] * (1.0f / 255.0f);
    Vector4Copy(bounds, desc->rows[14]);
    Vector4Set(desc->rows[15], -2.0f, Q2PX_BspTess_Radius() + 2.0f,
               0.0f, 0.0f);
}

static void GL_AvfxPuddleTileScratch_(size_t tile_count, size_t upload_words)
{
    if (s_avfx_puddle_tile_capacity < tile_count) {
        s_avfx_puddle_tile_counts = Z_Realloc(s_avfx_puddle_tile_counts,
                                               tile_count * sizeof(uint32_t));
        s_avfx_puddle_tile_offsets = Z_Realloc(s_avfx_puddle_tile_offsets,
                                                tile_count * sizeof(uint32_t));
        s_avfx_puddle_tile_cursor = Z_Realloc(s_avfx_puddle_tile_cursor,
                                               tile_count * sizeof(uint32_t));
        s_avfx_puddle_tile_capacity = tile_count;
    }
    if (s_avfx_puddle_tile_upload_capacity < upload_words) {
        s_avfx_puddle_tile_upload = Z_Realloc(s_avfx_puddle_tile_upload,
                                               upload_words * sizeof(uint32_t));
        s_avfx_puddle_tile_upload_capacity = upload_words;
    }
}

static bool GL_AvfxPuddleDescriptorTileRange_(
    const avfx_puddle_screen_desc_t *desc, int tile_px, int cols, int rows,
    int *tx0, int *ty0, int *tx1, int *ty1)
{
    const vec4_t bounds = {
        desc->rows[14][0], desc->rows[14][1],
        desc->rows[14][2], desc->rows[14][3]
    };
    int px0 = (int)floorf((bounds[0] * 0.5f + 0.5f) * glr.scene_width);
    int py0 = (int)floorf((bounds[1] * 0.5f + 0.5f) * glr.scene_height);
    int px1 = (int)ceilf ((bounds[2] * 0.5f + 0.5f) * glr.scene_width) - 1;
    int py1 = (int)ceilf ((bounds[3] * 0.5f + 0.5f) * glr.scene_height) - 1;
    if (px1 < 0 || py1 < 0 || px0 >= glr.scene_width || py0 >= glr.scene_height)
        return false;
    px0 = max(px0, 0); py0 = max(py0, 0);
    px1 = min(px1, glr.scene_width - 1);
    py1 = min(py1, glr.scene_height - 1);
    *tx0 = Q_clip(px0 / tile_px, 0, cols - 1);
    *ty0 = Q_clip(py0 / tile_px, 0, rows - 1);
    *tx1 = Q_clip(px1 / tile_px, 0, cols - 1);
    *ty1 = Q_clip(py1 / tile_px, 0, rows - 1);
    return *tx0 <= *tx1 && *ty0 <= *ty1;
}

/* Count/prefix/fill binning.  The fragment shader runs once per occupied tile
 * pixel and loops only descriptors whose conservative bounds touch that tile.
 * Tile size grows only under pathological index pressure; this changes work
 * grouping, never coverage or LOD. */
static bool GL_BuildAvfxPuddleScreenTiles_(avfx_puddle_screen_batch_t *batch)
{
    const int which = (int)(batch - s_avfx_puddle_screen_batches);
    const uint64_t build_t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;
    batch->occupied_count = 0;
    batch->tile_count = 0;
    batch->index_count = 0;
    batch->tile_px = 0;
    if (batch->descriptor_count <= 0)
        return true;
    if (glr.scene_width <= 0 || glr.scene_height <= 0)
        return false;

    int tile_px = AVFX_PUDDLE_SCREEN_TILE_PX;
    int cols = 0, rows = 0, tile_count = 0;
    uint64_t index_count64 = 0;
    for (;;) {
        cols = (glr.scene_width + tile_px - 1) / tile_px;
        rows = (glr.scene_height + tile_px - 1) / tile_px;
        if (cols <= 0 || rows <= 0 || (uint64_t)cols * (uint64_t)rows > INT_MAX)
            return false;
        tile_count = cols * rows;
        GL_AvfxPuddleTileScratch_((size_t)tile_count, 0);
        memset(s_avfx_puddle_tile_counts, 0, (size_t)tile_count * sizeof(uint32_t));
        index_count64 = 0;
        for (int i = 0; i < batch->descriptor_count; i++) {
            int tx0, ty0, tx1, ty1;
            if (!GL_AvfxPuddleDescriptorTileRange_(&batch->descriptors[i], tile_px,
                                                    cols, rows,
                                                    &tx0, &ty0, &tx1, &ty1))
                continue;
            for (int y = ty0; y <= ty1; y++) {
                uint32_t *counts = s_avfx_puddle_tile_counts + y * cols;
                for (int x = tx0; x <= tx1; x++) {
                    counts[x]++;
                    index_count64++;
                }
            }
        }
        if (index_count64 <= AVFX_PUDDLE_TILE_INDEX_SOFT_MAX || tile_px >= 256)
            break;
        tile_px *= 2;
    }
    if (index_count64 > UINT32_MAX)
        return false;

    uint32_t index_count = (uint32_t)index_count64;
    uint32_t occupied_count = 0;
    uint32_t cursor = 0;
    for (int i = 0; i < tile_count; i++) {
        s_avfx_puddle_tile_offsets[i] = cursor;
        cursor += s_avfx_puddle_tile_counts[i];
        if (s_avfx_puddle_tile_counts[i])
            occupied_count++;
    }

    size_t index_base = AVFX_PUDDLE_TILE_HEADER_WORDS + (size_t)tile_count * 2;
    size_t occupied_base = index_base + index_count;
    size_t upload_words = occupied_base + occupied_count;
    GL_AvfxPuddleTileScratch_((size_t)tile_count, upload_words);
    memset(s_avfx_puddle_tile_upload, 0, upload_words * sizeof(uint32_t));
    memcpy(s_avfx_puddle_tile_cursor, s_avfx_puddle_tile_offsets,
           (size_t)tile_count * sizeof(uint32_t));

    s_avfx_puddle_tile_upload[0] = (uint32_t)cols;
    s_avfx_puddle_tile_upload[1] = (uint32_t)rows;
    s_avfx_puddle_tile_upload[2] = (uint32_t)tile_count;
    s_avfx_puddle_tile_upload[3] = index_count;
    s_avfx_puddle_tile_upload[4] = (uint32_t)tile_px;
    for (int i = 0; i < tile_count; i++) {
        s_avfx_puddle_tile_upload[AVFX_PUDDLE_TILE_HEADER_WORDS + i * 2 + 0]
            = s_avfx_puddle_tile_offsets[i];
        s_avfx_puddle_tile_upload[AVFX_PUDDLE_TILE_HEADER_WORDS + i * 2 + 1]
            = s_avfx_puddle_tile_counts[i];
    }

    for (int i = 0; i < batch->descriptor_count; i++) {
        int tx0, ty0, tx1, ty1;
        if (!GL_AvfxPuddleDescriptorTileRange_(&batch->descriptors[i], tile_px,
                                                cols, rows,
                                                &tx0, &ty0, &tx1, &ty1))
            continue;
        for (int y = ty0; y <= ty1; y++) {
            for (int x = tx0; x <= tx1; x++) {
                int tile = y * cols + x;
                uint32_t at = s_avfx_puddle_tile_cursor[tile]++;
                s_avfx_puddle_tile_upload[index_base + at] = (uint32_t)i;
            }
        }
    }
    uint32_t occupied = 0;
    for (int i = 0; i < tile_count; i++)
        if (s_avfx_puddle_tile_counts[i])
            s_avfx_puddle_tile_upload[occupied_base + occupied++] = (uint32_t)i;

    batch->occupied_count = (int)occupied_count;
    batch->tile_count = tile_count;
    batch->index_count = index_count;
    batch->tile_px = tile_px;
    batch->ssbo_index = (int)(glr.drawframe % AVFX_PUDDLE_SCREEN_RING);

    if (s_avfx_puddle_screen_perf_on)
        avfx_puddle_screen_build_us_last[which]
            = Sys_Microseconds() - build_t0;
    const uint64_t upload_t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER,
                  batch->descriptor_ssbo[batch->ssbo_index]);
    qglBufferData(GL_SHADER_STORAGE_BUFFER,
                  (GLsizeiptr)batch->descriptor_count
                    * (GLsizeiptr)sizeof(batch->descriptors[0]),
                  batch->descriptors, GL_STREAM_DRAW);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER, batch->tile_ssbo[batch->ssbo_index]);
    qglBufferData(GL_SHADER_STORAGE_BUFFER,
                  (GLsizeiptr)upload_words * (GLsizeiptr)sizeof(uint32_t),
                  s_avfx_puddle_tile_upload, GL_STREAM_DRAW);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (s_avfx_puddle_screen_perf_on)
        avfx_puddle_screen_upload_us_last[which]
            = Sys_Microseconds() - upload_t0;
    return true;
}

static void GL_PrepareAvfxPuddleScreenOverlays_(void)
{
    const uint64_t prepare_t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;
    s_avfx_puddle_screen_prepared = false;
    avfx_puddle_screen_bodies_last = 0;
    avfx_puddle_screen_fallback_last = 0;
    avfx_puddle_screen_rings_last = 0;
    avfx_puddle_screen_ring_fallback_last = 0;
    memset(avfx_puddle_screen_desc_last, 0,
           sizeof(avfx_puddle_screen_desc_last));
    memset(avfx_puddle_screen_occupied_last, 0,
           sizeof(avfx_puddle_screen_occupied_last));
    memset(avfx_puddle_screen_indices_last, 0,
           sizeof(avfx_puddle_screen_indices_last));
    memset(avfx_puddle_screen_tile_px_last, 0,
           sizeof(avfx_puddle_screen_tile_px_last));
    memset(avfx_puddle_screen_build_us_last, 0,
           sizeof(avfx_puddle_screen_build_us_last));
    memset(avfx_puddle_screen_upload_us_last, 0,
           sizeof(avfx_puddle_screen_upload_us_last));
    memset(avfx_puddle_screen_draw_us_last, 0,
           sizeof(avfx_puddle_screen_draw_us_last));
    avfx_puddle_screen_prepare_us_last = 0;
    bool overflow[AVFX_PUDDLE_SCREEN_BATCHES] = { false, false };
    for (int b = 0; b < AVFX_PUDDLE_SCREEN_BATCHES; b++) {
        s_avfx_puddle_screen_batches[b].descriptor_count = 0;
        s_avfx_puddle_screen_batches[b].occupied_count = 0;
        s_avfx_puddle_screen_batches[b].replace_cpu = false;
    }

    for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
        if (GL_AvfxPuddleBodyBaseEligible_(&glr.fd.avfx_overlays[i])) {
            avfx_puddle_screen_fallback_last++;
        } else if (GL_AvfxPuddleRingBaseEligible_(&glr.fd.avfx_overlays[i])) {
            avfx_puddle_screen_ring_fallback_last++;
        }
    }

    if (!glr.avfx_puddle_screen_body_alive
        || !glr.avfx_reflect_snapshot_valid
        || !Q2PX_BspTess_FrameEffective()
        || !Q2PX_BspTess_ArchitectureEnabled()
        || !GL_AvfxPuddleScreenResources_()) {
        if (s_avfx_puddle_screen_perf_on)
            avfx_puddle_screen_prepare_us_last
                = Sys_Microseconds() - prepare_t0;
        return;
    }

    s_avfx_puddle_screen_prepared = true;
    for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
        const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
        if (!R_AvfxLiquidPlanar_RainAcceptOverlay(ov)) continue;
        int which = -1;
        bool ring = false;
        if (GL_AvfxPuddleBodyScreenEligible_(ov)) {
            which = AVFX_PUDDLE_SCREEN_BODY;
            avfx_puddle_screen_bodies_last++;
        } else if (GL_AvfxPuddleRingScreenEligible_(ov)) {
            which = AVFX_PUDDLE_SCREEN_RINGS;
            ring = true;
            avfx_puddle_screen_rings_last++;
        } else {
            continue;
        }
        avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[which];
        if (batch->descriptor_count >= AVFX_PUDDLE_SCREEN_MAX) {
            overflow[which] = true;
            continue;
        }
        vec4_t bounds;
        if (!GL_AvfxPuddleScreenBounds_(ov, bounds))
            continue;
        GL_AvfxPuddleScreenDescriptor_(ov, bounds, ring,
            &batch->descriptors[batch->descriptor_count++]);
    }

    for (int b = 0; b < AVFX_PUDDLE_SCREEN_BATCHES; b++) {
        avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[b];
        if (!overflow[b] && GL_BuildAvfxPuddleScreenTiles_(batch))
            batch->replace_cpu = true;
        avfx_puddle_screen_desc_last[b] = batch->descriptor_count;
        avfx_puddle_screen_occupied_last[b] = batch->occupied_count;
        avfx_puddle_screen_indices_last[b] = (int)batch->index_count;
        avfx_puddle_screen_tile_px_last[b] = batch->tile_px;
    }
    if (s_avfx_puddle_screen_batches[AVFX_PUDDLE_SCREEN_BODY].replace_cpu)
        avfx_puddle_screen_fallback_last -= avfx_puddle_screen_bodies_last;
    if (s_avfx_puddle_screen_batches[AVFX_PUDDLE_SCREEN_RINGS].replace_cpu)
        avfx_puddle_screen_ring_fallback_last -= avfx_puddle_screen_rings_last;
    if (s_avfx_puddle_screen_perf_on)
        avfx_puddle_screen_prepare_us_last = Sys_Microseconds() - prepare_t0;
}

static void GL_DrawAvfxPuddleScreenOverlays_(int which, glStateBits_t bits)
{
    avfx_puddle_screen_batch_t *batch = &s_avfx_puddle_screen_batches[which];
    if (!s_avfx_puddle_screen_prepared || !batch->replace_cpu
        || batch->descriptor_count <= 0 || batch->occupied_count <= 0)
        return;
    const uint64_t draw_t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;

    GL_AvfxOverlayBindTexture_(TMU_TEXTURE, TEXNUM_WHITE);
    GL_AvfxOverlayBindTexture_(TMU_AVFX_PUDDLE_SHAPE, TEXNUM_PARTICLE);
    GL_AvfxOverlayBindTexture_(TMU_AVFX_REFLECT_DEPTH,
                               TEXNUM_PP_REFLECT_DEPTH);
    GL_StateBits(bits | GLS_AVFX_PUDDLE_SCREEN);
    GL_LoadUniforms();

    qglBindVertexArray(s_avfx_puddle_screen_vao);
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_SCREEN,
                      batch->descriptor_ssbo[batch->ssbo_index]);
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_TILES,
                      batch->tile_ssbo[batch->ssbo_index]);
    qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                             batch->occupied_count);
    GL_GpuTimerMarkWork(1);
    c.trisDrawn += batch->occupied_count * 2;
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_TILES, 0);
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_SCREEN, 0);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    gls.currentva = VA_NONE;
    gls.array_bits = 0;
    gls.currentbuffer[GLB_VBO] = 0;
    gls.currentbuffer[GLB_EBO] = 0;
    GL_BindArrays(VA_EFFECT);
    if (s_avfx_puddle_screen_perf_on)
        avfx_puddle_screen_draw_us_last[which]
            = Sys_Microseconds() - draw_t0;
}

static void GL_PrepareAvfxWaterRingInstances_(void)
{
    const uint64_t t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;
    s_avfx_water_ring_count = 0;
    s_avfx_water_ring_prepared = false;
    s_avfx_water_ring_replace_cpu = false;
    avfx_water_ring_instanced_last = 0;
    avfx_water_ring_fallback_last = 0;
    avfx_water_ring_prepare_us_last = 0;
    avfx_water_ring_draw_us_last = 0;

    for (int i = 0; i < glr.fd.num_avfx_overlays; i++)
        if (GL_AvfxWaterRingInstBaseEligible_(&glr.fd.avfx_overlays[i]))
            avfx_water_ring_fallback_last++;

    if (gl_config.ver_es
        || !(gl_config.caps & QGL_CAP_SHADER_STORAGE)
        || !(gl_config.caps & QGL_CAP_INSTANCING)
        || !qglBindBufferBase || !qglDrawElementsInstanced
        || !Q2PX_BspTess_FrameEffective()
        || !Q2PX_BspTess_WaterEnabled()
        || !GL_AvfxWaterRingResources_()) {
        if (s_avfx_puddle_screen_perf_on)
            avfx_water_ring_prepare_us_last = Sys_Microseconds() - t0;
        return;
    }

    bool overflow = false;
    for (int i = 0; i < glr.fd.num_avfx_overlays; i++) {
        const r_avfx_overlay_t *ov = &glr.fd.avfx_overlays[i];
        if (!GL_AvfxWaterRingInstBaseEligible_(ov))
            continue;
        if (s_avfx_water_ring_count >= AVFX_WATER_RING_MAX) {
            overflow = true;
            break;
        }

        avfx_water_ring_inst_desc_t *desc
            = &s_avfx_water_ring_desc[s_avfx_water_ring_count++];
        memset(desc, 0, sizeof(*desc));
        const int segments = GL_AvfxOverlayRingStrokeSegments(ov);
        const float outer = ov->extent_u_pos;
        const float inner = max(outer - GL_AvfxOverlayRingStrokeWidth_(ov), 0.0f);
        const float arc = (float)(2.0 * M_PI) / (float)segments;
        const float jitter = (float)(ov->seed & 0xFFFFFFu)
                           / (float)0x1000000 * arc * 0.5f;
        VectorCopy(ov->origin, desc->rows[0]);
        desc->rows[0][3] = outer;
        VectorCopy(ov->axis_u, desc->rows[1]);
        desc->rows[1][3] = inner;
        VectorCopy(ov->axis_v, desc->rows[2]);
        desc->rows[2][3] = jitter;
        VectorCopy(ov->normal, desc->rows[3]);
        desc->rows[3][3] = (float)segments;
        for (int k = 0; k < 4; k++)
            desc->rows[4][k] = ov->rgba.u8[k] * (1.0f / 255.0f);
    }

    if (overflow || s_avfx_water_ring_count <= 0) {
        s_avfx_water_ring_count = 0;
        if (s_avfx_puddle_screen_perf_on)
            avfx_water_ring_prepare_us_last = Sys_Microseconds() - t0;
        return;
    }

    s_avfx_water_ring_ssbo_index
        = (int)(glr.drawframe % AVFX_PUDDLE_SCREEN_RING);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER,
                  s_avfx_water_ring_ssbo[s_avfx_water_ring_ssbo_index]);
    qglBufferData(GL_SHADER_STORAGE_BUFFER,
                  (GLsizeiptr)s_avfx_water_ring_count
                    * (GLsizeiptr)sizeof(s_avfx_water_ring_desc[0]),
                  s_avfx_water_ring_desc, GL_STREAM_DRAW);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    s_avfx_water_ring_prepared = true;
    s_avfx_water_ring_replace_cpu = true;
    avfx_water_ring_instanced_last = s_avfx_water_ring_count;
    avfx_water_ring_fallback_last -= s_avfx_water_ring_count;
    if (s_avfx_puddle_screen_perf_on)
        avfx_water_ring_prepare_us_last = Sys_Microseconds() - t0;
}

static void GL_DrawAvfxWaterRingInstances_(glStateBits_t bits)
{
    if (!s_avfx_water_ring_prepared || !s_avfx_water_ring_replace_cpu
        || s_avfx_water_ring_count <= 0)
        return;
    const uint64_t t0 = s_avfx_puddle_screen_perf_on
        ? Sys_Microseconds() : 0;

    GL_AvfxOverlayBindTexture_(TMU_TEXTURE, TEXNUM_PARTICLE);
    GL_StateBits(bits | GLS_AVFX_WATER_RING_INSTANCED);
    GL_LoadUniforms();
    qglBindVertexArray(s_avfx_water_ring_vao);
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_SCREEN,
                      s_avfx_water_ring_ssbo[s_avfx_water_ring_ssbo_index]);
    qglDrawElementsInstanced(GL_TRIANGLES, AVFX_WATER_RING_VERTS,
                             GL_UNSIGNED_SHORT, NULL,
                             s_avfx_water_ring_count);
    GL_GpuTimerMarkWork(1);
    c.trisDrawn += R_AVFX_RING_STROKE_SEG_MAX
                 * 2 * s_avfx_water_ring_count;
    qglBindBufferBase(GL_SHADER_STORAGE_BUFFER, SSBO_AVFX_PUDDLE_SCREEN, 0);
    qglBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gls.currentva = VA_NONE;
    gls.array_bits = 0;
    gls.currentbuffer[GLB_VBO] = 0;
    gls.currentbuffer[GLB_EBO] = 0;
    GL_BindArrays(VA_EFFECT);

    if (s_avfx_puddle_screen_perf_on)
        avfx_water_ring_draw_us_last = Sys_Microseconds() - t0;
}

void GL_DrawAvfxOverlays(void)
{
    /* Per-frame puddle conformance diagnostics reset at the start of AVFX
     * surface drawing (bodies/rings here, reflection receivers add to it). */
    avfx_puddle_conformed_last = 0;
    avfx_puddle_unresolved_last = 0;
    avfx_puddle_screen_bodies_last = 0;
    avfx_puddle_screen_fallback_last = 0;

    /* Keep the world-space uniform state deterministic even on frames
     * with no overlay records.  Snow weapon hits used to "fix" a
     * deterministic GPU-snow freeze because the new hit mark made this
     * function run the matrix reset below.  Without any overlays, later
     * AVFX passes could inherit an entity/view-space model matrix from
     * the preceding scene draws. */
    GL_LoadMatrix(glr.viewmatrix);
    extern const GLfloat gl_identity[16];
    memcpy(gls.u_block.m_model, gl_identity, sizeof(gls.u_block.m_model));
    gls.u_block_dirty = true;
    GL_LoadUniforms();

    /* Direct AVFX/model-reflection passes use raw GL stencil/scissor/masks.
     * Puddle overlays must start from a deterministic baseline on every backend,
     * especially native WGL where those passes now run with a real stencil buffer. */
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDisable(GL_SCISSOR_TEST);
    qglDisable(GL_STENCIL_TEST);
    qglStencilMask(0xFF);
    qglStencilFunc(GL_ALWAYS, 0, 0xFF);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    qglDepthFunc(GL_LEQUAL);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);

    if (!glr.fd.num_avfx_overlays || !glr.fd.avfx_overlays) {
        avfx_overlays_render_us   = 0;
        avfx_overlays_count_last  = 0;
        avfx_overlays_passes_last = 0;
        return;
    }
    /* Codex P0 review #4 — gate refresh-side microsecond timer.
     *
     * TZ 2026-07-30: `perf_on` stays the MANUAL diagnostic's gate and keeps
     * owning the fine-grained per-pass and per-stage breakdown, so
     * `cl_avfx_perf_snapshot` is unchanged.  The HUD only needs the total for
     * this producer, so it adds exactly one clock-read pair via `timing_on`. */
    const bool timing_on = R_PerfTelemetry_CpuTimingWanted();
    const bool perf_on   = R_PerfTelemetry_ManualPerfOn();
    s_avfx_puddle_screen_perf_on = perf_on;
    uint64_t _t0 = timing_on ? Sys_Microseconds() : 0;
    memset(avfx_overlay_pass_us_last, 0, sizeof(avfx_overlay_pass_us_last));

    /* Force `m_model` = identity so the GLS_AVFX_SNOW vertex shader
     * computes v_world_pos = a_pos = the actual world coordinate
     * stored in the overlay descriptor.  Without this, m_model can
     * be stale from the previous entity draw (`view * entity_xform`),
     * making v_world_pos a view-space coord — and the snow noise
     * sample then drifts as the camera rotates, producing the
     * "несётся" perception PO reported (Bugs/37 mp4).  Identity also
     * keeps the puddle/water reflection branches honest. */
    GL_BindArrays(VA_EFFECT);

    glStateBits_t bits = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | glr.fog_bits;
    qglDepthFunc(GL_LEQUAL);

    /* Pass 1 — puddles only, with GLS_AVFX_PUDDLE bit so the
     * fragment shader adds fake wet specular + sky-tint mix.
     * Draw puddle sheets two-sided: when the camera is almost in the
     * same plane as a large floor puddle, near-plane clipping can
     * flip/drop clipped fan triangles under normal back-face culling
     * and read as a hard, view-dependent dry patch. */
    glStateBits_t puddle_bits = bits | GLS_AVFX_PUDDLE | GLS_CULL_DISABLE;
    GL_PrepareAvfxWaterRingInstances_();
    uint64_t _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    while (R_AvfxLiquidPlanar_RainNextOverlays()) {
        /* Capture restores the renderer, but owns raw GL state and textures.
         * Re-establish this consumer's geometry and world-space uniforms. */
        GL_LoadMatrix(glr.viewmatrix);
        memcpy(gls.u_block.m_model,gl_identity,sizeof(gls.u_block.m_model));
        gls.u_block_dirty=true;
        GL_BindArrays(VA_EFFECT);
        GL_PrepareAvfxPuddleScreenOverlays_();
        GL_DrawAvfxOverlayPass(AVFX_OVERLAY_PUDDLE, true, puddle_bits, true);
        GL_DrawAvfxPuddleScreenOverlays_(AVFX_PUDDLE_SCREEN_BODY, puddle_bits);
    }
    if (perf_on)
        avfx_overlay_pass_us_last[0] = Sys_Microseconds() - _pass_t0;

    /* Pass 2 — snow caps only, with GLS_AVFX_SNOW bit so the
     * fragment shader applies the Phase A 2026-05-06 snow
     * material (world-noise + cold tint + relief + glitter).
     * GLS_AVFX_SNOW does nothing if `cl_avfx_snow_gpu 0`
     * (uniforms zero out → all branch contributions collapse). */
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_SNOWCAP, true,
                           bits | GLS_AVFX_SNOW, false);
    if (perf_on)
        avfx_overlay_pass_us_last[1] = Sys_Microseconds() - _pass_t0;

    /* Pass 3 — puddle/water rings (no shader bit).  Rings can be
     * viewed from below on transparent water surfaces, so match the
     * runoff stream path and disable culling for this pass. */
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_RING, true, bits | GLS_CULL_DISABLE, false);
    if (perf_on)
        avfx_overlay_pass_us_last[2] = Sys_Microseconds() - _pass_t0;
    GL_DrawAvfxWaterRingInstances_(bits | GLS_CULL_DISABLE);
    glStateBits_t ring_screen_bits = (bits & ~GLS_BLEND_MASK)
        | GLS_BLEND_PREMULT_OVER | GLS_CULL_DISABLE | GLS_AVFX_PUDDLE_MASK;
    GL_DrawAvfxPuddleScreenOverlays_(AVFX_PUDDLE_SCREEN_RINGS,
                                     ring_screen_bits);

    /* Pass 4 — boot-shape footprints (no shader bit). */
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_FOOTPRINT, true, bits, false);
    if (perf_on)
        avfx_overlay_pass_us_last[3] = Sys_Microseconds() - _pass_t0;

    /* Pass 5 — tiny AVFX glints.  Used by snow-on-water melt specks;
     * colour stays small in the scene pass, but when bloom is enabled
     * the shell-style bloom write gives the glint a real halo. */
    glStateBits_t glow_bits = (bits & ~GLS_BLEND_MASK) | GLS_BLEND_ADD;
    if (glr.framebuffer_bound && glr.framebuffer_bloom_on && R_EffectiveBloom())
        glow_bits |= GLS_BLOOM_GENERATE | GLS_BLOOM_SHELL;
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    float saved_bloom_source = R_BloomSource(R_BloomCategoryGain(BLOOM_GLINTS));
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_GLOW, true, glow_bits, false);
    R_BloomSource(saved_bloom_source);
    if (perf_on)
        avfx_overlay_pass_us_last[4] = Sys_Microseconds() - _pass_t0;

    /* Pass 6 — P1i-G1 2026-05-22 AVFX lightning cloud illumination.
     * Dedicated kind (Codex Q2/Q8 binding) — NO puddle/snow shader
     * bits, NO ring stroke path.  Additive blend so cloud blobs
     * brighten the rendered sky/cloud layer wherever they project.
     * Cull disabled so the blob renders from any viewer angle.
     * Depth-test ON (default), depth-mask OFF.  Like AVFX_OVERLAY_GLOW
     * the cloud-illum batch participates in the bloom MRT when
     * gl_bloom is enabled OR when the AVFX force-post keep-alive
     * holds the attachment alive (P1i-F1 — same condition the beam
     * batch split uses; cloud blobs benefit from bloom amplification
     * exactly like the bolt halo). */
    glStateBits_t cloud_bits = (bits & ~GLS_BLEND_MASK) | GLS_BLEND_ADD | GLS_CULL_DISABLE;
    if (glr.framebuffer_bound && glr.framebuffer_bloom_on
     && (R_EffectiveBloom() || glr.avfx_lightning_force_post_alive))
        /* Q2PRO-X 1.4 HDR-4b — cloud-illum is part of the AVFX-lightning visual
         * family, so it carries GLS_HDR_LIGHTNING_PEAK and scales with
         * gl_hdr_fx_peak_scale alongside the bolt/flash (Codex sub-answer (b)).
         * The neighbouring AVFX glint pass (AVFX_OVERLAY_GLOW) does NOT. */
        cloud_bits |= GLS_BLOOM_GENERATE | GLS_BLOOM_SHELL | GLS_HDR_LIGHTNING_PEAK;
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    saved_bloom_source = R_BloomSource(R_BloomCategoryGain(BLOOM_LIGHTNING));
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_CLOUD_ILLUM, true, cloud_bits, false);
    R_BloomSource(saved_bloom_source);
    if (perf_on)
        avfx_overlay_pass_us_last[5] = Sys_Microseconds() - _pass_t0;

    /* Pass 7 — Snake blood film.  It is ordinary alpha-blended colour with
     * solid-relief conformance, deliberately without wet/puddle shader bits. */
    _pass_t0 = perf_on ? Sys_Microseconds() : 0;
    GL_DrawAvfxOverlayPass(AVFX_OVERLAY_BLOOD, true,
                           bits | GLS_CULL_DISABLE, false);
    if (perf_on)
        avfx_overlay_pass_us_last[6] = Sys_Microseconds() - _pass_t0;

    if (timing_on) {
        /* Publish the HUD's own copy from the same clock read; the manual
         * variables below still move only under `cl_avfx_perf`. */
        R_PerfTelemetry_PublishProducer(Q2PX_PERF_PROD_OVERLAYS,
                                        Sys_Microseconds() - _t0,
                                        glr.fd.num_avfx_overlays);
    }
    if (perf_on) {
        avfx_overlays_render_us  = Sys_Microseconds() - _t0;
        avfx_overlays_count_last = glr.fd.num_avfx_overlays;
        /* P0 — overlay pass count is fixed at 6 (puddle / snowcap /
         * ring / footprint / glint / cloud_illum) regardless of how
         * many overlays each pass draws.  Codex review #5 — renamed
         * from `draw_calls` to `passes_last` to avoid implying these
         * are real qglDrawArrays counts.  P1i-G1 2026-05-22 — bumped
         * 5→6 for the new AVFX_OVERLAY_CLOUD_ILLUM pass (Codex
         * cloud-illum review §1 required cleanup).  Per-pass real
         * submission instrumentation can be added in a later phase
         * if needed. */
        avfx_overlays_passes_last = 7;
    }
}

/* Codex P0 review #5: `out_passes` instead of `out_draws` for clarity. */
void R_AvfxOverlaysPerf(uint64_t *out_us, int *out_count, int *out_passes)
{
    if (out_us)     *out_us     = avfx_overlays_render_us;
    if (out_count)  *out_count  = avfx_overlays_count_last;
    if (out_passes) *out_passes = avfx_overlays_passes_last;
}

/*
=====================
GL_DrawAvfxSnowPatches  (Q2PRO-X AVFX Phase 3A 2026-05-06)

Rasterise connected snow-mesh patches submitted by
`AVFX_Field_EmitSnowMeshes`.  Each patch is a (dim × dim) vertex
heightfield over a 256×256 wu cell block of the snow surface
field.  Vertices on the patch boundary share heights so the
surface is genuinely connected; world-projected UVs share across
patches so the snow texture grain wraps continuously without per-
patch restart.

Render state mirrors the Phase 2A volume top pass: alpha-test
(cutoff 0.666) without alpha-blend, depth-write enabled.  Snow
body is opaque where present (no see-through to background) and
naturally fades at coverage edges where vertex alpha drops below
the test threshold.  No custom shader required — VA_EFFECT layout
binding, standard ubyte-color path.
=====================
*/
void GL_DrawAvfxSnowPatches(void)
{
    if (!glr.fd.num_avfx_snow_patches || !glr.fd.avfx_snow_patches)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    /* Phase B3 (2026-05-07) — force m_model identity so the
     * GLS_AVFX_SNOW vertex shader gets v_world_pos = a_pos = the actual
     * world coord stored in the patch descriptor.  Without this, m_model
     * inherited from the previous entity draw makes snow noise drift
     * with camera rotation (Bugs/37 root cause).  Same fix applied to
     * the overlay path. */
    extern const GLfloat gl_identity[16];
    memcpy(gls.u_block.m_model, gl_identity, sizeof(gls.u_block.m_model));
    gls.u_block_dirty = true;
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    glStateBits_t base_bits = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | glr.fog_bits;
    /* Phase B3 — apply Phase A snow material via GLS_AVFX_SNOW.  The
     * fragment-shader branch reads `avfx_snow_params0/1` and adds the
     * world-noise / cold-tint / relief / glitter that PO accepted on
     * the flat overlay; same look on the validated mesh top. */
    glStateBits_t mesh_bits = (base_bits & ~GLS_DEPTHMASK_FALSE & ~GLS_BLEND_MASK)
                            | GLS_ALPHATEST_ENABLE
                            | GLS_AVFX_SNOW;

    int snow_texnum = GL_GetAvfxSelectedSnowSurfaceTexnum();
    GL_BindTexture(TMU_TEXTURE, snow_texnum);
    GL_StateBits(mesh_bits);
    GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

    const r_avfx_snow_patch_t *src = glr.fd.avfx_snow_patches;
    int total = glr.fd.num_avfx_snow_patches;

    /* Each patch emits (dim-1)² × 2 triangles × 3 verts.  At
     * dim=17: 16² × 2 × 3 = 1536 verts/patch.  At dim=9: 8² × 2 ×
     * 3 = 384 verts/patch.  TESS_MAX_VERTICES is the per-chunk
     * cap; each patch is drawn in its own chunk to keep the
     * staging buffer simple and avoid per-patch state churn. */
    for (int idx = 0; idx < total; idx++) {
        const r_avfx_snow_patch_t *p = &src[idx];
        int dim = p->dim;
        if (dim < 2 || dim > R_AVFX_SNOW_PATCH_VERT_MAX_DIM)
            continue;

        int tri_per_quad = 2;
        int quads = (dim - 1) * (dim - 1);
        int numverts = quads * tri_per_quad * 3;
        if (numverts > TESS_MAX_VERTICES)
            continue;   /* shouldn't happen with current sizing */

        float h_max = p->h_max;
        float uv_inv = (p->uv_scale > 0.0f) ? (1.0f / p->uv_scale) : (1.0f / 64.0f);
        uint32_t base_color = p->rgba.u32;

        /* Pre-compute vertex world positions, alpha-modulated
         * colors, and UVs once per patch to avoid recomputing for
         * each shared vertex.  Stored in stack-local arrays sized
         * for the maximum dim. */
        vec3_t pos[R_AVFX_SNOW_PATCH_VERT_COUNT];
        uint32_t col[R_AVFX_SNOW_PATCH_VERT_COUNT];
        float    uv_s[R_AVFX_SNOW_PATCH_VERT_COUNT];
        float    uv_t[R_AVFX_SNOW_PATCH_VERT_COUNT];
        for (int j = 0; j < dim; j++) {
            for (int i = 0; i < dim; i++) {
                int v = j * dim + i;
                float h_norm = p->height_q8[v] * (1.0f / 255.0f);
                float h_wu = h_norm * h_max;
                /* Phase 3A stabilization fix #4: per-vertex plane
                 * offset relative to bucket plane (0.5 wu / unit).
                 * Lets a single bucket carry cells on slightly
                 * different brush planes without forcing every
                 * vertex onto the bucket's first-hit plane (which
                 * was making snow appear to follow the player as
                 * new buckets allocated at his current floor Z). */
                float plane_off_wu = (float)p->plane_offset[v] * 0.5f;
                float total_lift   = h_wu + plane_off_wu;
                pos[v][0] = p->origin[0]
                          + p->axis_u[0] * (float)i
                          + p->axis_v[0] * (float)j
                          + p->normal[0] * total_lift;
                pos[v][1] = p->origin[1]
                          + p->axis_u[1] * (float)i
                          + p->axis_v[1] * (float)j
                          + p->normal[1] * total_lift;
                pos[v][2] = p->origin[2]
                          + p->axis_u[2] * (float)i
                          + p->axis_v[2] * (float)j
                          + p->normal[2] * total_lift;
                /* Per-vertex color: base RGB × patch alpha
                 * (already 255 in worker) × per-vertex alpha. */
                color_t c;
                c.u32 = base_color;
                c.u8[3] = p->alpha[v];
                col[v] = c.u32;
                /* UV: world-projected onto the patch tangent axes.
                 * Use the unscaled bucket-tangent direction for a
                 * stable world UV; reconstruct by dividing the
                 * vertex-spacing-scaled axis_u/axis_v by their
                 * length once per vertex sample. */
                uv_s[v] = pos[v][0] * uv_inv;
                /* Project on world XY for the simplest case (most
                 * floors have +Z normal); for sloped surfaces this
                 * still gives a continuous UV stream across the
                 * patch but isn't strictly bucket-tangent.  The
                 * Phase 2A overlay path used the same shortcut and
                 * was visually accepted. */
                uv_t[v] = pos[v][1] * uv_inv;
            }
        }

        /* Emit triangles into the tess vertex buffer.  Phase B3 patches
         * carry a per-quad emit mask that topologically gates which
         * quads emit triangles — quads spanning a stair riser, a brush
         * step, or any plane_d-discontinuity stay un-emitted (no
         * bridging fake ramp).  Legacy (Phase 3A) patches set the
         * mask flag bit OFF, so the renderer treats every quad as
         * always-emit. */
        bool b3_gated = (p->flags & R_AVFX_SNOW_PATCH_FLAG_PHASE_B3) != 0;
        int  dim_m1   = dim - 1;
        vec_t *dst_vert = tess.vertices;
        int actual_verts = 0;
        for (int j = 0; j < dim_m1; j++) {
            for (int i = 0; i < dim_m1; i++) {
                if (b3_gated) {
                    int q_idx = j * dim_m1 + i;
                    if (!(p->quad_emit_mask[q_idx >> 3]
                            & (uint8_t)(1u << (q_idx & 7))))
                        continue;
                }

                int v00 = j * dim + i;
                int v10 = j * dim + (i + 1);
                int v11 = (j + 1) * dim + (i + 1);
                int v01 = (j + 1) * dim + i;

                /* Triangle 1: v00 -> v01 -> v11 (CCW from +normal). */
                VectorCopy(pos[v00], dst_vert);
                dst_vert[3] = uv_s[v00]; dst_vert[4] = uv_t[v00];
                WN32(dst_vert + 5, col[v00]);
                dst_vert += 6;

                VectorCopy(pos[v01], dst_vert);
                dst_vert[3] = uv_s[v01]; dst_vert[4] = uv_t[v01];
                WN32(dst_vert + 5, col[v01]);
                dst_vert += 6;

                VectorCopy(pos[v11], dst_vert);
                dst_vert[3] = uv_s[v11]; dst_vert[4] = uv_t[v11];
                WN32(dst_vert + 5, col[v11]);
                dst_vert += 6;

                /* Triangle 2: v00 -> v11 -> v10 (CCW from +normal). */
                VectorCopy(pos[v00], dst_vert);
                dst_vert[3] = uv_s[v00]; dst_vert[4] = uv_t[v00];
                WN32(dst_vert + 5, col[v00]);
                dst_vert += 6;

                VectorCopy(pos[v11], dst_vert);
                dst_vert[3] = uv_s[v11]; dst_vert[4] = uv_t[v11];
                WN32(dst_vert + 5, col[v11]);
                dst_vert += 6;

                VectorCopy(pos[v10], dst_vert);
                dst_vert[3] = uv_s[v10]; dst_vert[4] = uv_t[v10];
                WN32(dst_vert + 5, col[v10]);
                dst_vert += 6;

                actual_verts += 6;
            }
        }

        if (actual_verts) {
            GL_LockArrays(actual_verts);
            qglDrawArrays(GL_TRIANGLES, 0, actual_verts);

            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(actual_verts, 0, NULL);

            GL_UnlockArrays();
        }
    }
}

/*
=====================
GL_DrawAvfxFlakes  (Q2PRO-X AVFX Phase 3h)

Rasterise the AVFX 3D snow flake batch as world-oriented alpha quads.
Flake basis (axis_u / axis_v) is computed at spawn from a per-flake
seed and stays fixed in world space — flakes do NOT rotate with the
camera, so looking around shows them at varying angles (some near
edge-on, some face-on) which is the signature 3D-snow look.

Geometry depends on `glr.fd.avfx_flakes_crossed`:
- 0 (single quad, v1 / low-end): 2 tris × 3 verts = 6 verts per flake.
- 1 (crossed quads, Phase 3h v2): 4 tris × 3 verts = 12 verts per flake.
  Second quad lies in the (axis_v, axis_w) plane where
  axis_w = axis_u × axis_v, so the two quads form a perpendicular
  cross sharing axis_v.  Eliminates edge-on slivers — there is no
  single view direction where BOTH quads collapse to a line.

Same chunk cap as overlays except divided by per-flake vert count
(TESS_MAX_VERTICES / 6 in single mode, / 12 in crossed mode).
Single pass, single TEXNUM_PARTICLE binding — soft round alpha gives
the flake silhouette without needing a custom snow texture.

Depth test ON, depth WRITE off — flakes are decorative and don't
occlude gameplay.  Drawn after particles so legacy particle_t snow
fallback composites cleanly with 3D flakes when both are active.
=====================
*/

/* Helper: emit one quad's 6 vertices.  `axis_a` / `axis_b` are the
 * already-scaled half-extents along two orthogonal flake axes.  Same
 * TC mapping (0..1 box) as the v1 single-quad path so the soft-alpha
 * silhouette reads correctly on each face. */
static inline vec_t *GL_EmitAvfxQuad(const vec3_t origin,
                                     const vec3_t axis_a_pos, const vec3_t axis_a_neg,
                                     const vec3_t axis_b_pos, const vec3_t axis_b_neg,
                                     uint32_t color, vec_t *dst_vert)
{
    vec3_t c0, c1, c2, c3;
    VectorAdd(origin,    axis_a_neg, c0); VectorAdd(c0, axis_b_neg, c0);
    VectorAdd(origin,    axis_a_pos, c1); VectorAdd(c1, axis_b_neg, c1);
    VectorAdd(origin,    axis_a_pos, c2); VectorAdd(c2, axis_b_pos, c2);
    VectorAdd(origin,    axis_a_neg, c3); VectorAdd(c3, axis_b_pos, c3);

    /* triangle 1: c0, c3, c2 */
    VectorCopy(c0, dst_vert); dst_vert[3] = 0.0f; dst_vert[4] = 0.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;
    VectorCopy(c3, dst_vert); dst_vert[3] = 0.0f; dst_vert[4] = 1.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;
    VectorCopy(c2, dst_vert); dst_vert[3] = 1.0f; dst_vert[4] = 1.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;

    /* triangle 2: c0, c2, c1 */
    VectorCopy(c0, dst_vert); dst_vert[3] = 0.0f; dst_vert[4] = 0.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;
    VectorCopy(c2, dst_vert); dst_vert[3] = 1.0f; dst_vert[4] = 1.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;
    VectorCopy(c1, dst_vert); dst_vert[3] = 1.0f; dst_vert[4] = 0.0f;
    WN32(dst_vert + 5, color); dst_vert += 6;

    return dst_vert;
}

static void GL_EmitAvfxFlakeChunk(const r_avfx_flake_t *fl, int count,
                                  bool crossed, vec_t *dst_vert)
{
    do {
        vec3_t pu, nu, pv, nv;
        VectorScale(fl->axis_u,  fl->half_size, pu);
        VectorScale(fl->axis_u, -fl->half_size, nu);
        VectorScale(fl->axis_v,  fl->half_size, pv);
        VectorScale(fl->axis_v, -fl->half_size, nv);

        uint32_t color = fl->rgba.u32;

        /* Quad 1 — original (axis_u, axis_v) plane.  CCW from the
         * +cross(axis_u, axis_v) side; back-face culling is off so
         * winding is purely cosmetic. */
        dst_vert = GL_EmitAvfxQuad(fl->origin, pu, nu, pv, nv, color, dst_vert);

        if (crossed && fl->kind != R_AVFX_AIR_CARD_PARTICLE) {
            /* Quad 2 — perpendicular plane sharing axis_v.  Build
             * axis_w = axis_u × axis_v (already orthogonal because
             * axis_u and axis_v form an orthonormal pair at spawn);
             * second quad lies in (axis_w, axis_v) plane.  This cross
             * shape never collapses entirely from any single view
             * angle — at worst one of the two quads goes edge-on
             * while the other stays full-area. */
            vec3_t axis_w, pw, nw;
            CrossProduct(fl->axis_u, fl->axis_v, axis_w);
            VectorScale(axis_w,  fl->half_size, pw);
            VectorScale(axis_w, -fl->half_size, nw);
            dst_vert = GL_EmitAvfxQuad(fl->origin, pw, nw, pv, nv, color, dst_vert);
        }

        fl++;
    } while (--count);
}

void GL_DrawAvfxFlakes(void)
{
    if (!glr.fd.num_avfx_flakes || !glr.fd.avfx_flakes)
        return;

    /* Q2PRO-X AVFX Perf P3C 2026-05-10 — try the GPU-instanced path
     * first.  Returns true if it took over the draw (caps available
     * + shader compiled + buffers live); false for any fallback
     * condition, in which case the legacy CPU per-quad expansion
     * below stays as the safe path.  When instanced is active, the
     * client-side bulk snow loop in avfx.c funnels its emit through
     * V_AddAvfxFlake (instead of V_AddParticle), so glr.fd.avfx_flakes
     * holds the bulk volume snow. */
    if (GL_DrawAvfxSnowInstanced())
        return;

    GL_LoadMatrix(glr.viewmatrix);
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    /* GLS_CULL_DISABLE — flake basis is randomly oriented in 3D, so a
     * naive winding makes ~half the quads back-face the camera and
     * disappear under default GL_CULL_FACE.  AVFX overlays don't need
     * this because they're always CCW from world-up on a horizontal
     * floor; flakes have arbitrary orientation, must render two-sided. */
    glStateBits_t bits = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE
                       | GLS_CULL_DISABLE | glr.fog_bits;

    bool crossed = glr.fd.avfx_flakes_crossed != 0;
    int verts_per_flake = crossed ? 12 : 6;
    int chunk_cap = TESS_MAX_VERTICES / verts_per_flake;

    const r_avfx_flake_t *src = glr.fd.avfx_flakes;
    int total = glr.fd.num_avfx_flakes;
    int idx = 0;
    do {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(bits);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        int count = min(total, chunk_cap);
        total -= count;

        int numverts = count * verts_per_flake;
        GL_EmitAvfxFlakeChunk(&src[idx], count, crossed, tess.vertices);
        idx += count;

        GL_LockArrays(numverts);
        qglDrawArrays(GL_TRIANGLES, 0, numverts);

        if (gl_showtris->integer & SHOWTRIS_FX)
            GL_DrawOutlines(numverts, 0, NULL);

        GL_UnlockArrays();
    } while (total);
}

/*
=====================
GL_DrawAvfxRunoffStreams  (Q2PRO-X AVFX Phase 3h v3 step 4)

Render the AVFX runoff streams as crossed multi-segment alpha
strips with WORLD-FIXED axes (Phase 2 final 2026-05-05; previously
camera-billboarded).  Each stream extends from `origin` (puddle
perimeter on the source surface) downward to `landing` (where the
runoff hits the lower surface).

- 7 segments along the stream length (8 control points).  Per-control-point alpha + width pulse
  scrolls down the stream over time, reading as water flowing.
- 2 perpendicular crossed strips (axis_a + axis_b in the plane
  perpendicular to the down direction).  axis_a comes from
  src->axis_a — set by client `avfx_collect_runoff_streams()` from
  the source puddle's runoff fan direction, projected onto the
  plane perpendicular to flow.  Both axes are world-fixed; the
  stream does NOT rotate around its length axis as the player
  walks around it.  Crossed strip ensures at least one face is
  non-edge-on from any single view angle.

Verts per stream: 7 segments × 2 strips × 2 triangles × 3 verts = 84
plus fixed dust quads.  The extra segments let the stream bend and
break up like falling water instead of a rigid rod.

Animation (PO 2026-05-03 follow-up): without per-fragment shader
scroll the strip would otherwise hold a static silhouette while
hanging on the wall.  CPU-side per-control-point lateral sin()
wiggle reads as living water that visibly shimmers and snakes
downward.  Cost: 5 sinf + 5 cosf per stream (10 trig calls total
per stream per frame, ~2K trig calls at cap — sub-millisecond).
=====================
*/

#define AVFX_RUNOFF_SEGMENTS    7
#define AVFX_RUNOFF_CTRL_POINTS (AVFX_RUNOFF_SEGMENTS + 1)

static inline void GL_EmitAvfxRunoffStripQuad(const vec3_t corners[4],
                                              const float tc[4][2],
                                              const uint32_t colors[4],
                                              vec_t **dst_vert_p)
{
    vec_t *dst = *dst_vert_p;
    /* CW winding from front side: tl, tr, br for triangle 1;
     * tl, br, bl for triangle 2.  Indices: 0=tl 1=tr 2=br 3=bl. */
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };
    for (int v = 0; v < 6; v++) {
        int i = order[v];
        VectorCopy(corners[i], dst);
        dst[3] = tc[i][0];
        dst[4] = tc[i][1];
        WN32(dst + 5, colors[i]);
        dst += 6;
    }
    *dst_vert_p = dst;
}

static void GL_EmitAvfxRunoffChunk(const r_avfx_runoff_t *src, int count,
                                   const vec3_t view_org, vec_t *dst_vert)
{
    /* Per-frame animation phase derived from realtime; uniform across
     * the chunk so all streams in this frame are wiggle-synced.
     * Frequency 4 rad/s = ~0.64 Hz visible cadence. */
    float t_anim = (float)(com_localTime2 & 0xFFFF) * 0.001f;

    do {
        vec3_t down, axis_a, axis_b;
        VectorSubtract(src->landing, src->origin, down);
        /* Q2PRO-X step 11: clip stream length by length_ratio so a
         * freshly-spilling puddle's stream extends visually from
         * the lip downward over time, reaching the landing only
         * after AVFX_RUNOFF_FLOW_TIME_MS.  length_ratio == 1 →
         * full stream geometry, ratio < 1 → shorter stream that
         * doesn't reach the landing yet. */
        float lr = src->length_ratio;
        if (lr < 0.0f) lr = 0.0f;
        if (lr > 1.0f) lr = 1.0f;
        if (lr < 1.0f) {
            down[0] *= lr;
            down[1] *= lr;
            down[2] *= lr;
        }

        /* PO/ChatGPT 2026-05-05 round-5: axis_a is now WORLD-FIXED,
         * not camera-derived.  Submitter computes a stable side axis
         * from the puddle's runoff fan direction (in
         * avfx_collect_runoff_streams) and passes it as src->axis_a;
         * we project that onto the plane perpendicular to `down` and
         * use it as the primary side axis.  Removes the long-standing
         * "vertical streams rotate as I walk around them" complaint
         * (PO Bugs/26 + multiple rounds).  Camera-derived axis was
         * the root cause across all 5 rounds of this fix attempt. */
        vec3_t down_n;
        VectorCopy(down, down_n);
        if (VectorNormalize(down_n) < 1e-6f) {
            VectorSet(down_n, 0.0f, 0.0f, -1.0f);
        }

        VectorCopy(src->axis_a, axis_a);
        float dn_dot = DotProduct(axis_a, down_n);
        VectorMA(axis_a, -dn_dot, down_n, axis_a);
        if (VectorNormalize(axis_a) < 1e-6f) {
            /* submit-side axis_a was zero/degenerate — fall back
             * to a stable world basis perpendicular to flow. */
            vec3_t up = { 0.0f, 0.0f, 1.0f };
            CrossProduct(down_n, up, axis_a);
            if (VectorNormalize(axis_a) < 1e-6f) {
                vec3_t east = { 1.0f, 0.0f, 0.0f };
                CrossProduct(down_n, east, axis_a);
                if (VectorNormalize(axis_a) < 1e-6f) {
                    vec3_t north = { 0.0f, 1.0f, 0.0f };
                    CrossProduct(down_n, north, axis_a);
                    VectorNormalize(axis_a);
                }
            }
        }
        /* Secondary axis_b = down × axis_a — the perpendicular
         * crossed strip's plane.  Both axes now world-fixed. */
        CrossProduct(down_n, axis_a, axis_b);
        VectorNormalize(axis_b);

        /* Per-stream phase derived from seed so different streams
         * pulse out of sync.  Mod 2*pi to avoid float blow-up. */
        uint32_t s = src->seed;
        float phase_seed = (float)(s & 0xFFFF) * (1.0f / 10430.378f); /* ~0..2π */

        /* Pre-compute the AVFX_RUNOFF_CTRL_POINTS control points.
         * The old path kept every control point on one perfect line;
         * on the accepted q2dm1 rain setup that read as white rods.
         * Keep the top anchored to the puddle lip, but add a tiny
         * world-fixed procedural meander lower down and make the two
         * crossed strips asymmetric.  This preserves the no-camera-
         * rotation fix while turning the silhouette into thin water
         * streams instead of rigid bars. */
        vec3_t pts[AVFX_RUNOFF_CTRL_POINTS];
        float  widths[AVFX_RUNOFF_CTRL_POINTS];  /* per-point half_width (tapered + travelling pulse) */
        uint8_t alphas[AVFX_RUNOFF_CTRL_POINTS]; /* per-point alpha (travelling pulse + length fade) */
        const uint8_t base_alpha = src->rgba.u8[3];

        for (int p = 0; p < AVFX_RUNOFF_CTRL_POINTS; p++) {
            float t = (float)p / (float)AVFX_RUNOFF_SEGMENTS;     /* 0..1 down stream */

            /* Travelling pulse: sin(ω·t_anim − k·t + seed).
             * Negative spatial coefficient → contour of constant
             * phase shifts DOWN as t_anim grows.  ω = 4 rad/s gives
             * a ~0.6 Hz visible cadence; k = 6 ≈ one full wave per
             * stream length so a moving "blob" of water reads
             * clearly even on short streams. */
            float wphase = t_anim * 4.0f - t * 6.0f + phase_seed;
            float pulse  = 0.5f + 0.5f * sinf(wphase);

            /* "Top anchor" weight: 1 at the puddle lip (t=0), 0 by
             * the lower third of the stream.  Used to pin the top of
             * the strip to full base alpha + base width regardless of
             * pulse phase, so the stream always visually attaches to
             * the puddle perimeter.  PO 2026-05-03 follow-up: at
             * distance the top control point lost visibility on its
             * pulse minimum (alpha drop + MIP attenuation on the
             * thinning far end of TEXNUM_PARTICLE), making streams
             * appear to start mid-surface from afar.  Pinning the
             * top removes this without killing the travelling water
             * blob below. */
            float anchor = 1.0f - 3.0f * t;
            if (anchor < 0.0f) anchor = 0.0f;
            anchor = anchor * anchor;          /* eased: strong only in top ~33% */

            /* Tapered half_width — full at top, 0.55 at bottom so
             * stream visually thins toward landing.  Plus the
             * travelling pulse adds ±15% width fattening so the
             * "blob" travels down with both alpha and visible
             * thickness — like real water. */
            float taper = 1.0f - 0.45f * t;
            float w_pulse  = 0.85f + 0.15f * pulse;
            float w_factor = w_pulse * (1.0f - anchor) + 1.0f * anchor;
            widths[p] = src->half_width * taper * w_factor * 0.58f;
            if (widths[p] < 0.42f)
                widths[p] = 0.42f;

            /* Position on the down axis.  The z-fight avoidance bias is
             * faded in below the lip; Bugs/74 showed that offsetting the
             * top control point itself made streams look detached from the
             * puddle surface. */
            VectorMA(src->origin, t, down, pts[p]);
            VectorMA(pts[p], 0.75f * (1.0f - anchor), axis_a, pts[p]);

            /* Soft, stable meander below the anchored lip.  Amplitude
             * is capped in world units so close-up streams shimmer
             * without drifting off the wall/floor edge. */
            {
                float wiggle_gate = 1.0f - anchor;
                float wphase2 = t_anim * 2.75f - t * 8.5f + phase_seed * 1.73f;
                float wa = sinf(wphase2) + 0.42f * sinf(wphase2 * 1.91f + 0.8f);
                float wb = cosf(wphase2 * 1.37f + 0.4f);
                float amp = src->half_width * 0.24f * wiggle_gate;
                if (amp > 0.85f) amp = 0.85f;
                VectorMA(pts[p], wa * amp,        axis_a, pts[p]);
                VectorMA(pts[p], wb * amp * 0.45f, axis_b, pts[p]);
            }

            /* Alpha pulse along stream + linear fade toward bottom.
             * Combination: bright "blob" travels down (pulse term)
             * while overall stream fades into landing splash (fade
             * term).  Source streams (depth 0) ride on a higher
             * baseline alpha than cascaded streams.  Top is pinned
             * to full alpha by the anchor weight so the stream
             * always visibly originates at the puddle perimeter. */
            float fade     = 1.0f - 0.5f * t;     /* full at top, 50% at bottom */
            float a_pulse  = 0.55f + 0.45f * pulse;
            float a_factor = a_pulse * (1.0f - anchor) + 1.0f * anchor;
            float a        = (float)base_alpha * fade * a_factor;
            if (a < 0.0f)   a = 0.0f;
            if (a > 255.0f) a = 255.0f;
            alphas[p] = (uint8_t)a;
        }

        /* Emit quads per strip × 2 strips.  Each quad is
         * (top control point ± half_width axis, bottom control point
         * ± half_width axis) — 4 corners.  Both strips share the
         * meandered control points, but the secondary strip is dimmer
         * so the pair reads as a stream volume, not two bright rails. */
        for (int strip = 0; strip < 2; strip++) {
            const vec3_t *axis = (strip == 0) ? &axis_a : &axis_b;

            for (int seg = 0; seg < AVFX_RUNOFF_SEGMENTS; seg++) {
                vec3_t corners[4];
                float tc[4][2];
                uint32_t colors[4];

                vec3_t side_top, side_bot;
                VectorScale(*axis, widths[seg],     side_top);
                VectorScale(*axis, widths[seg + 1], side_bot);

                /* corners: 0=top-left, 1=top-right, 2=bot-right, 3=bot-left */
                VectorSubtract(pts[seg],     side_top, corners[0]);
                VectorAdd     (pts[seg],     side_top, corners[1]);
                VectorAdd     (pts[seg + 1], side_bot, corners[2]);
                VectorSubtract(pts[seg + 1], side_bot, corners[3]);

                /* Sample near the particle centre band, but not at a
                 * single constant v.  That keeps the lip visible while
                 * preventing one uniform white stripe along the whole
                 * stream. */
                float v0 = 0.44f + 0.035f * sinf(t_anim * 3.1f + phase_seed + (float)seg * 0.73f);
                float v1 = 0.56f + 0.035f * cosf(t_anim * 2.7f + phase_seed + (float)seg * 0.61f);
                tc[0][0] = 0.0f; tc[0][1] = v0;
                tc[1][0] = 1.0f; tc[1][1] = v0;
                tc[2][0] = 1.0f; tc[2][1] = v1;
                tc[3][0] = 0.0f; tc[3][1] = v1;

                float strip_alpha_mul = (strip == 0) ? 0.82f : 0.50f;
                color_t c_top = src->rgba;
                color_t c_bot = src->rgba;
                c_top.u8[3] = (uint8_t)((float)alphas[seg] * strip_alpha_mul);
                c_bot.u8[3] = (uint8_t)((float)alphas[seg + 1] * strip_alpha_mul);
                colors[0] = c_top.u32;
                colors[1] = c_top.u32;
                colors[2] = c_bot.u32;
                colors[3] = c_bot.u32;

                GL_EmitAvfxRunoffStripQuad(corners, tc, colors, &dst_vert);
            }
        }

        /* ---- Dust / dirt particles flowing inside the stream ----
         * PO 2026-05-03: small dark soft-round dots that originate
         * at the puddle lip (t=0), travel down with the water, and
         * fade out near the landing.  They sit STRICTLY inside the
         * current stream half-width (stream-relative lateral offset
         * scaled by the runtime taper) so when the user widens or
         * narrows the stream via cl_avfx_rain_puddle_runoff_scale
         * the dust column rescales with it.  Per-stream count is
         * src->dust_count, capped at R_AVFX_RUNOFF_DOTS_MAX so the
         * verts_per_stream allocation is fixed.  Slots beyond
         * dust_count emit zero-alpha quads — no fragment cost. */
        {
            vec3_t down_n;
            VectorCopy(down, down_n);
            VectorNormalize(down_n);
            const float stream_len = VectorLength(down);
            const uint8_t base_a = src->rgba.u8[3];

            for (int dot = 0; dot < R_AVFX_RUNOFF_DOTS_MAX; dot++) {
                vec3_t corners[4];
                float  tc[4][2];
                uint32_t colors[4];

                if (dot >= src->dust_count) {
                    /* Inactive slot: emit a degenerate (alpha=0)
                     * quad to keep verts_per_stream constant. */
                    VectorCopy(src->origin, corners[0]);
                    VectorCopy(src->origin, corners[1]);
                    VectorCopy(src->origin, corners[2]);
                    VectorCopy(src->origin, corners[3]);
                    tc[0][0]=0;tc[0][1]=0; tc[1][0]=1;tc[1][1]=0;
                    tc[2][0]=1;tc[2][1]=1; tc[3][0]=0;tc[3][1]=1;
                    colors[0]=colors[1]=colors[2]=colors[3]=0;
                    GL_EmitAvfxRunoffStripQuad(corners, tc, colors, &dst_vert);
                    continue;
                }

                /* Per-dot stable seed mixed from stream seed + index
                 * → independent phase, lateral, speed for each dot. */
                uint32_t dseed = src->seed ^ ((uint32_t)dot * 0x85EBCA77u);
                float    p_off = (float)(dseed         & 0xFFFF) * (1.0f / 65535.0f);     /* 0..1 phase */
                float    lat   = (float)((dseed >>  8) & 0xFF)   * (2.0f / 255.0f) - 1.0f;/* -1..1 lateral seed */
                float    spd   = 0.25f
                               + (float)((dseed >> 16) & 0xFF) * (0.20f / 255.0f);          /* 0.25..0.45 cycles/s */

                /* Travel parameter t_dot ∈ [0..1) along the stream;
                 * cycles continuously so a steady dust train flows. */
                float t_dot = t_anim * spd + p_off;
                t_dot      -= floorf(t_dot);

                /* Match the strip's taper so dust shrinks with
                 * water column toward landing.  Same formula as the
                 * strip width path above. */
                float taper = 1.0f - 0.45f * t_dot;
                float w_at  = src->half_width * taper;

                /* Dot world position: walk down by t_dot, lateral
                 * inside the stream column (70% of half-width keeps
                 * dots clearly INSIDE the visible water).  Round-5:
                 * axis_a/axis_b are now world-fixed; bias by axis_a
                 * (same as control points) plus a small axis_b
                 * lateral so dots distribute across both crossed
                 * strips without z-fight against the source wall. */
                vec3_t dpos;
                VectorMA(src->origin, t_dot, down, dpos);
                VectorMA(dpos, 0.75f, axis_a, dpos);
                VectorMA(dpos, lat * w_at * 0.7f, axis_a, dpos);
                VectorMA(dpos, lat * w_at * 0.4f, axis_b, dpos);

                /* Alpha envelope: fade-in tiny window at top so dots
                 * "appear" in the puddle rather than pop, then full,
                 * linear fade to 0 over last 30% so they dissolve
                 * smoothly into the landing instead of vanishing. */
                float a_env = 1.0f;
                if (t_dot < 0.06f) a_env = t_dot * (1.0f / 0.06f);
                if (t_dot > 0.70f) {
                    float k = 1.0f - (t_dot - 0.70f) * (1.0f / 0.30f);
                    if (k < 0.0f) k = 0.0f;
                    a_env *= k;
                }
                /* Riding the stream's own alpha so disabled / faint
                 * cascaded streams have proportionally faint dust. */
                float a_eff = (float)base_a * 0.85f * a_env;
                if (a_eff > 230.0f) a_eff = 230.0f;
                if (a_eff < 0.0f)   a_eff = 0.0f;
                uint8_t da = (uint8_t)a_eff;

                /* Dot half-size scales with current local stream
                 * width (~30% of half-width, bounded), so dust
                 * silhouettes always read as "inside the water". */
                float dot_w = 0.30f * w_at;
                if (dot_w < 0.4f) dot_w = 0.4f;
                if (dot_w > 1.6f) dot_w = 1.6f;

                /* Build a camera-aligned dot quad.  Use axis_a
                 * (horizontal in screen) and -down_n (vertical along
                 * gravity) — close enough to a billboard, naturally
                 * orientated for "falling water dust". */
                vec3_t side_dx, side_dy;
                VectorScale(axis_a, dot_w, side_dx);
                VectorScale(down_n, dot_w, side_dy);

                VectorCopy(dpos, corners[0]);
                VectorMA(corners[0], -1.0f, side_dx, corners[0]);
                VectorMA(corners[0], -1.0f, side_dy, corners[0]);     /* tl */

                VectorCopy(dpos, corners[1]);
                VectorMA(corners[1],  1.0f, side_dx, corners[1]);
                VectorMA(corners[1], -1.0f, side_dy, corners[1]);     /* tr */

                VectorCopy(dpos, corners[2]);
                VectorMA(corners[2],  1.0f, side_dx, corners[2]);
                VectorMA(corners[2],  1.0f, side_dy, corners[2]);     /* br */

                VectorCopy(dpos, corners[3]);
                VectorMA(corners[3], -1.0f, side_dx, corners[3]);
                VectorMA(corners[3],  1.0f, side_dy, corners[3]);     /* bl */

                /* Full TEXNUM_PARTICLE — gives soft round shape. */
                tc[0][0]=0.0f;tc[0][1]=0.0f;
                tc[1][0]=1.0f;tc[1][1]=0.0f;
                tc[2][0]=1.0f;tc[2][1]=1.0f;
                tc[3][0]=0.0f;tc[3][1]=1.0f;

                color_t dc;
                dc.u8[0] = 38;
                dc.u8[1] = 30;
                dc.u8[2] = 22;        /* dark earthy brown */
                dc.u8[3] = da;
                colors[0]=colors[1]=colors[2]=colors[3] = dc.u32;

                GL_EmitAvfxRunoffStripQuad(corners, tc, colors, &dst_vert);
                (void)stream_len;
            }
        }

        src++;
    } while (--count);
}

/*
=====================
GL_DrawAvfxFlowSheets  (Q2PRO-X AVFX 2026-05-04 Surface Flow Path)

Render Surface Flow Path segments as FIXED-GEOMETRY quads.  Critical
distinction from GL_DrawAvfxRunoffStreams (which is camera-billboarded):
flow sheets do NOT rotate with the camera.  Phase-2 fix for the
"stalactites that rotate around their axis" PO complaint in Bugs/22 —
short cascade FALL streams looked like vertical spikes that turned to
face the player.

Geometry per sheet:
- SURFACE: a quad lying ON the surface plane.  axis_u = (p1-p0)
  projected onto sheet->normal plane (already projected at submit
  time on the client side).  axis_v = normal × axis_u.  Quad
  corners: p0 ± half_width * axis_v, p1 ± half_width * axis_v.
- FALL: a CROSSED PAIR of quads, both anchored to (p0, p1):
  axis_a = horizontal-perpendicular to the fall direction (or world
  Y if fall is purely vertical), and axis_b = axis_a × down (= the
  third orthogonal in 3D).  Two quads at 90° around the fall axis
  guarantee at least one face is non-edge-on from any view, but
  neither rotates with the camera so the PO "вращается" issue is
  gone.

Verts per sheet:
- SURFACE: 1 quad × 6 verts = 6
- FALL:    2 quads × 6 verts = 12
We always allocate 12 verts per sheet for chunk uniformity (SURFACE
emits a degenerate second quad at zero alpha — same trick the runoff
stream renderer uses for inactive dust slots).
=====================
*/

/* SURFACE renders as ONE quad lying flat on the surface (no rotation
 * issues because the quad lies on the floor itself).  FALL renders as
 * a STRAND CLUSTER — 4 narrow strands offset around the fall axis,
 * each strand being 3 thin planes at 0/60/120 degrees (PO 2026-05-05
 * Bugs/24 + ChatGPT round-2: a wide multi-plane column reads as a
 * rotating sail; thin trickles resist that perception because each
 * strand is too narrow to dominate the silhouette).  Surface and FALL
 * use different vertex counts and different render state, so they're
 * dispatched as separate sub-passes. */
#define AVFX_FLOW_SURFACE_VERTS_PER_SHEET   6
#define AVFX_FLOW_FALL_STRANDS              4
#define AVFX_FLOW_FALL_PLANES_PER_STRAND    3
#define AVFX_FLOW_FALL_VERTS_PER_SHEET      (AVFX_FLOW_FALL_STRANDS \
                                             * AVFX_FLOW_FALL_PLANES_PER_STRAND \
                                             * 6)

static inline void GL_EmitFlowSheetQuad(const vec3_t corners[4],
                                        const float tc[4][2],
                                        uint32_t color,
                                        vec_t **dst_vert_p)
{
    vec_t *dst = *dst_vert_p;
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };
    for (int v = 0; v < 6; v++) {
        int i = order[v];
        VectorCopy(corners[i], dst);
        dst[3] = tc[i][0];
        dst[4] = tc[i][1];
        WN32(dst + 5, color);
        dst += 6;
    }
    *dst_vert_p = dst;
}

/* Per-corner colour variant for FALL top/bottom alpha+width ramp.
 * 0=tl, 1=tr, 2=br, 3=bl. */
static inline void GL_EmitFlowSheetQuadColors(const vec3_t corners[4],
                                              const float tc[4][2],
                                              const uint32_t colors[4],
                                              vec_t **dst_vert_p)
{
    vec_t *dst = *dst_vert_p;
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };
    for (int v = 0; v < 6; v++) {
        int i = order[v];
        VectorCopy(corners[i], dst);
        dst[3] = tc[i][0];
        dst[4] = tc[i][1];
        WN32(dst + 5, colors[i]);
        dst += 6;
    }
    *dst_vert_p = dst;
}

static inline void GL_EmitDegenerateFlowQuad(const vec3_t at,
                                             vec_t **dst_vert_p)
{
    vec3_t corners[4];
    float  tc[4][2] = { {0,0},{0,0},{0,0},{0,0} };
    VectorCopy(at, corners[0]);
    VectorCopy(at, corners[1]);
    VectorCopy(at, corners[2]);
    VectorCopy(at, corners[3]);
    GL_EmitFlowSheetQuad(corners, tc, 0, dst_vert_p);
}


/* SURFACE flow ribbon — single quad lying flat on the surface plane.
 * Center-band UV across width (0..1) at constant v=0.5 so the alpha
 * doesn't drop out along the length the way it did with scrolling
 * texcoords across TEXNUM_PARTICLE's vertical alpha gradient (PO
 * 2026-05-05 Bugs/24: SURFACE strips read as faint shadow streaks
 * instead of puddle-blue). */
static void GL_EmitFlowSheetSurfaceOne(const r_avfx_flow_sheet_t *src,
                                       vec_t **dst_vert_p)
{
    vec3_t flow, axis_u;
    VectorSubtract(src->p1, src->p0, flow);
    float flow_len_full = VectorLength(flow);
    float lr = src->length_ratio;
    if (lr < 0.0f) lr = 0.0f;
    if (lr > 1.0f) lr = 1.0f;
    float flow_len_now = flow_len_full * lr;
    if (flow_len_now < 0.5f || flow_len_full < 0.5f) {
        GL_EmitDegenerateFlowQuad(src->p0, dst_vert_p);
        return;
    }
    VectorScale(flow, 1.0f / flow_len_full, axis_u);

    /* axis_v = normal × axis_u (in plane). */
    vec3_t axis_v;
    CrossProduct(src->normal, axis_u, axis_v);
    if (VectorNormalize(axis_v) < 1e-6f) {
        vec3_t up = { 0, 0, 1 };
        CrossProduct(up, axis_u, axis_v);
        if (VectorNormalize(axis_v) < 1e-6f) {
            vec3_t east = { 1, 0, 0 };
            CrossProduct(east, axis_u, axis_v);
            VectorNormalize(axis_v);
        }
    }

    /* Lift 1 wu off floor for z-fighting. */
    vec3_t lift_p0;
    VectorMA(src->p0, 1.0f, src->normal, lift_p0);
    vec3_t end_pt;
    VectorMA(lift_p0, flow_len_now, axis_u, end_pt);

    vec3_t corners[4];
    float  tc[4][2];
    VectorMA(lift_p0, -src->half_width, axis_v, corners[0]);
    VectorMA(lift_p0,  src->half_width, axis_v, corners[1]);
    VectorMA(end_pt,   src->half_width, axis_v, corners[2]);
    VectorMA(end_pt,  -src->half_width, axis_v, corners[3]);

    /* Center-band UVs — sample the bright horizontal stripe of
     * TEXNUM_PARTICLE.  No v-axis variation along length so the
     * ribbon reads as uniform wet sheen instead of a periodic
     * round-particle pattern (PO/ChatGPT 2026-05-05 round 2). */
    tc[0][0] = 0.0f; tc[0][1] = 0.5f;
    tc[1][0] = 1.0f; tc[1][1] = 0.5f;
    tc[2][0] = 1.0f; tc[2][1] = 0.5f;
    tc[3][0] = 0.0f; tc[3][1] = 0.5f;

    GL_EmitFlowSheetQuad(corners, tc, src->rgba.u32, dst_vert_p);
}

/* FALL strand cluster — N=4 narrow strands offset radially around
 * the fall axis, each strand emitting M=3 thin planes at 0/60/120
 * degrees rotated by a stable seed offset per strand (PO 2026-05-05
 * Bugs/24 + ChatGPT round-2: a wide multi-plane column reads as a
 * rotating sail; thin trickles resist that perception because each
 * strand is too narrow to dominate the silhouette).
 *
 * Total visible radius stays inside src->half_width.  Per-strand
 * width 0.45..0.75 wu so individual strands look like droplets
 * lining up in the air, not a glass shelf. */
static void GL_EmitFlowSheetFallOne(const r_avfx_flow_sheet_t *src,
                                    vec_t **dst_vert_p)
{
    vec3_t flow, axis_u;
    VectorSubtract(src->p1, src->p0, flow);
    float flow_len_full = VectorLength(flow);
    float lr = src->length_ratio;
    if (lr < 0.0f) lr = 0.0f;
    if (lr > 1.0f) lr = 1.0f;
    float flow_len_now = flow_len_full * lr;

    /* Bugs/74: keep the rendered top exactly at p0.  The previous
     * 20%/4wu top-skip made fall strands start below the wet surface,
     * which read as detached white rods near ledges and walls. */
    float top_skip = 0.0f;
    float visible_len = flow_len_now - top_skip;

    int n_planes = AVFX_FLOW_FALL_STRANDS * AVFX_FLOW_FALL_PLANES_PER_STRAND;
    if (flow_len_full < 0.5f || visible_len < 1.0f) {
        for (int i = 0; i < n_planes; i++)
            GL_EmitDegenerateFlowQuad(src->p0, dst_vert_p);
        return;
    }
    VectorScale(flow, 1.0f / flow_len_full, axis_u);

    /* Reference axis_v0: project src->normal onto plane perpendicular
     * to axis_u, with fallback chain.  World-fixed; no view influence. */
    vec3_t axis_v0;
    {
        vec3_t ref;
        VectorCopy(src->normal, ref);
        float dot = DotProduct(ref, axis_u);
        VectorMA(ref, -dot, axis_u, axis_v0);
        if (VectorNormalize(axis_v0) < 1e-6f) {
            vec3_t up = { 0, 0, 1 };
            dot = DotProduct(up, axis_u);
            VectorMA(up, -dot, axis_u, axis_v0);
            if (VectorNormalize(axis_v0) < 1e-6f) {
                vec3_t east = { 1, 0, 0 };
                dot = DotProduct(east, axis_u);
                VectorMA(east, -dot, axis_u, axis_v0);
                VectorNormalize(axis_v0);
            }
        }
    }
    /* radial_b = axis_u × axis_v0 — the second basis for radial
     * offsets perpendicular to axis_u. */
    vec3_t radial_b;
    CrossProduct(axis_u, axis_v0, radial_b);
    VectorNormalize(radial_b);

    vec3_t render_p0, end_pt;
    VectorMA(src->p0, top_skip, axis_u, render_p0);
    VectorMA(render_p0, visible_len, axis_u, end_pt);

    /* Per-vertex top/bottom alpha + width ramp so the lip doesn't
     * read as a bright horizontal bar. */
    const float top_a_mul   = 0.20f;
    const float bot_a_mul   = 0.85f;
    const float plane_alpha = 0.55f;     /* per-plane mul; 4×3=12 planes
                                          * times 0.55 average alpha →
                                          * still soft, water-like */

    uint8_t base_a = src->rgba.u8[3];
    color_t c_top = src->rgba; c_top.u8[3] = (uint8_t)((float)base_a * plane_alpha * top_a_mul);
    color_t c_bot = src->rgba; c_bot.u8[3] = (uint8_t)((float)base_a * plane_alpha * bot_a_mul);
    uint32_t corner_colors[4] = {
        c_top.u32, c_top.u32, c_bot.u32, c_bot.u32
    };

    /* Strand cluster geometry constants. */
    const float STRAND_RADIUS_FRAC = 0.65f;     /* offset = half_width * 0.65 */
    const float STRAND_HALFWIDTH   = 0.55f;     /* per-strand quad half_width */

    float center_radius = src->half_width * STRAND_RADIUS_FRAC;

    /* Stable seed phase so adjacent FALLs aren't identical. */
    uint32_t s = src->seed;
    float strand_phase = (float)(s & 0xFFFF) * (2.0f * (float)M_PI / 65535.0f);

    /* Center-band UVs (same trick as runoff renderer + SURFACE) */
    float tc[4][2] = {
        { 0.0f, 0.5f }, { 1.0f, 0.5f }, { 1.0f, 0.5f }, { 0.0f, 0.5f }
    };

    for (int strand_i = 0; strand_i < AVFX_FLOW_FALL_STRANDS; strand_i++) {
        float strand_angle = strand_phase
                           + (2.0f * (float)M_PI * (float)strand_i)
                             / (float)AVFX_FLOW_FALL_STRANDS;
        vec3_t strand_off;
        float ca = cosf(strand_angle), sa = sinf(strand_angle);
        VectorScale(axis_v0, center_radius * ca, strand_off);
        VectorMA(strand_off, center_radius * sa, radial_b, strand_off);

        vec3_t strand_p0, strand_p1;
        VectorCopy(render_p0, strand_p0);
        /* Strand's lower endpoint converges 50% toward center —
         * gives natural "trickle gathering at the bottom" feel while
         * all strands share the real lip at the top. */
        vec3_t conv_off;
        VectorScale(strand_off, 0.5f, conv_off);
        VectorAdd(end_pt, conv_off, strand_p1);

        /* Per-strand seed-driven small angle offset for plane fan,
         * so 4 strands' planes don't visually align. */
        /* simple inline hash — same constants as avfx_hash() in
         * client/avfx.c, kept here so tess.c doesn't pull a client
         * symbol */
        uint32_t ss = (s ^ (uint32_t)strand_i) * 0x85EBCA77u;
        ss ^= ss >> 13;
        ss *= 0xC2B2AE3Du;
        ss ^= ss >> 16;
        float plane_angle_base = (float)(ss & 0xFFFF)
                               * (60.0f / 65535.0f);     /* 0..60° */

        for (int p = 0; p < AVFX_FLOW_FALL_PLANES_PER_STRAND; p++) {
            float ang_deg = plane_angle_base
                          + (float)p * (180.0f / AVFX_FLOW_FALL_PLANES_PER_STRAND);
            vec3_t axis_v;
            RotatePointAroundVector(axis_v, axis_u, axis_v0, ang_deg);
            VectorNormalize(axis_v);

            vec3_t corners[4];
            VectorMA(strand_p0, -STRAND_HALFWIDTH, axis_v, corners[0]);
            VectorMA(strand_p0,  STRAND_HALFWIDTH, axis_v, corners[1]);
            VectorMA(strand_p1,  STRAND_HALFWIDTH, axis_v, corners[2]);
            VectorMA(strand_p1, -STRAND_HALFWIDTH, axis_v, corners[3]);

            GL_EmitFlowSheetQuadColors(corners, tc, corner_colors, dst_vert_p);
        }
    }
}

void GL_DrawAvfxFlowSheets(void)
{
    if (!glr.fd.num_avfx_flow_sheets || !glr.fd.avfx_flow_sheets)
        return;

    int total = glr.fd.num_avfx_flow_sheets;
    const r_avfx_flow_sheet_t *pool = glr.fd.avfx_flow_sheets;

    /* Quick first scan: is there at least one of each kind? */
    int n_surface = 0, n_fall = 0;
    for (int i = 0; i < total; i++) {
        if (pool[i].kind == R_AVFX_FLOW_SURFACE) n_surface++;
        else if (pool[i].kind == R_AVFX_FLOW_FALL) n_fall++;
    }
    if (n_surface == 0 && n_fall == 0)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    glStateBits_t base_bits = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE
                            | GLS_CULL_DISABLE | glr.fog_bits;

    /* SURFACE pass — uses GLS_AVFX_PUDDLE shader branch so the wet
     * patch reads with the same wet/specular treatment native puddle
     * decals get instead of as a faint particle-tinted ribbon. */
    if (n_surface > 0) {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(base_bits | GLS_AVFX_PUDDLE);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        int chunk_cap = TESS_MAX_VERTICES / AVFX_FLOW_SURFACE_VERTS_PER_SHEET;
        int chunk_count = 0;
        vec_t *dst = tess.vertices;

        for (int i = 0; i < total; i++) {
            if (pool[i].kind != R_AVFX_FLOW_SURFACE) continue;
            GL_EmitFlowSheetSurfaceOne(&pool[i], &dst);
            chunk_count++;
            if (chunk_count >= chunk_cap) {
                int verts = chunk_count * AVFX_FLOW_SURFACE_VERTS_PER_SHEET;
                GL_LockArrays(verts);
                qglDrawArrays(GL_TRIANGLES, 0, verts);
                if (gl_showtris->integer & SHOWTRIS_FX)
                    GL_DrawOutlines(verts, 0, NULL);
                GL_UnlockArrays();
                dst = tess.vertices;
                chunk_count = 0;
            }
        }
        if (chunk_count > 0) {
            int verts = chunk_count * AVFX_FLOW_SURFACE_VERTS_PER_SHEET;
            GL_LockArrays(verts);
            qglDrawArrays(GL_TRIANGLES, 0, verts);
            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(verts, 0, NULL);
            GL_UnlockArrays();
        }
    }

    /* FALL pass — ordinary alpha blend (no PUDDLE bit; this is a
     * water column in air, not a wet floor patch). */
    if (n_fall > 0) {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(base_bits);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        int chunk_cap = TESS_MAX_VERTICES / AVFX_FLOW_FALL_VERTS_PER_SHEET;
        int chunk_count = 0;
        vec_t *dst = tess.vertices;

        for (int i = 0; i < total; i++) {
            if (pool[i].kind != R_AVFX_FLOW_FALL) continue;
            GL_EmitFlowSheetFallOne(&pool[i], &dst);
            chunk_count++;
            if (chunk_count >= chunk_cap) {
                int verts = chunk_count * AVFX_FLOW_FALL_VERTS_PER_SHEET;
                GL_LockArrays(verts);
                qglDrawArrays(GL_TRIANGLES, 0, verts);
                if (gl_showtris->integer & SHOWTRIS_FX)
                    GL_DrawOutlines(verts, 0, NULL);
                GL_UnlockArrays();
                dst = tess.vertices;
                chunk_count = 0;
            }
        }
        if (chunk_count > 0) {
            int verts = chunk_count * AVFX_FLOW_FALL_VERTS_PER_SHEET;
            GL_LockArrays(verts);
            qglDrawArrays(GL_TRIANGLES, 0, verts);
            if (gl_showtris->integer & SHOWTRIS_FX)
                GL_DrawOutlines(verts, 0, NULL);
            GL_UnlockArrays();
        }
    }
}

void GL_DrawAvfxRunoffStreams(void)
{
    if (!glr.fd.num_avfx_runoffs || !glr.fd.avfx_runoffs)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    GL_LoadUniforms();
    GL_BindArrays(VA_EFFECT);

    glStateBits_t bits = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE
                       | GLS_CULL_DISABLE | glr.fog_bits;

    const r_avfx_runoff_t *src = glr.fd.avfx_runoffs;
    int total = glr.fd.num_avfx_runoffs;
    /* Verts per stream: 4 segments × 2 strips × 6 verts/quad = 48,
     * plus R_AVFX_RUNOFF_DOTS_MAX dust quads × 6 verts = 72.
     * Inactive dust slots emit zero-alpha degenerate quads to keep
     * the per-stream stride constant for chunk batching. */
    const int verts_per_stream = AVFX_RUNOFF_SEGMENTS * 2 * 6
                                 + R_AVFX_RUNOFF_DOTS_MAX * 6;
    int chunk_cap = TESS_MAX_VERTICES / verts_per_stream;
    int idx = 0;
    do {
        GL_BindTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
        GL_StateBits(bits);
        GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);

        int count    = min(total, chunk_cap);
        total       -= count;
        int numverts = count * verts_per_stream;

        GL_EmitAvfxRunoffChunk(&src[idx], count, glr.fd.vieworg, tess.vertices);
        idx += count;

        GL_LockArrays(numverts);
        qglDrawArrays(GL_TRIANGLES, 0, numverts);

        if (gl_showtris->integer & SHOWTRIS_FX)
            GL_DrawOutlines(numverts, 0, NULL);

        GL_UnlockArrays();
    } while (total);
}

/* P1i-F1 2026-05-22 — current beam batch's force-bloom state.
 * Set by `GL_DrawBeams` when an RF_AVFX_FORCE_BLOOM entity is about
 * to be appended to the tess batch; cleared when a non-flagged
 * entity follows.  `GL_DrawBeams` MUST flush before changing the
 * value so state never leaks between batches.  Read in
 * `GL_FlushBeamSegments` to decide whether to OR in
 * GLS_BLOOM_GENERATE|GLS_BLOOM_SHELL even with `gl_bloom 0`. */
static bool s_beam_batch_force_bloom = false;
static bool s_beam_receiver_reflection = false;

static void GL_FlushBeamSegments(void)
{
    if (!tess.numindices)
        return;

    glStateBits_t state = GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | glr.fog_bits;
    if (s_beam_receiver_reflection)
        state |= GLS_DEPTHTEST_DISABLE;
    glArrayBits_t array = GLA_VERTEX | GLA_COLOR;
    GLuint texnum = TEXNUM_BEAM;

    if (gl_beamstyle->integer)
        texnum = TEXNUM_WHITE;
    else
        array |= GLA_TC;

    /* Bloom MRT write conditions (Codex Q2/Q3/Q6 bindings):
     *   - global `gl_bloom` enabled OR
     *   - this batch is force-bloom (AVFX lightning halo) AND the
     *     AVFX keep-alive path has the bloom attachment alive.
     * When `gl_bloom 1`, the AVFX force flag is a no-op increment —
     * existing global path already writes to MRT. */
    if (glr.framebuffer_bound && glr.framebuffer_bloom_on &&
        (R_EffectiveBloom()
         || (s_beam_batch_force_bloom && glr.avfx_lightning_force_post_alive))) {
        state |= GLS_BLOOM_GENERATE | GLS_BLOOM_SHELL;
        /* Q2PRO-X 1.4 HDR-4b — only an AVFX-lightning force-bloom batch gets the
         * HDR lightning peak (u_hdr_peaks.z) on its bloom write.  Keyed on
         * s_beam_batch_force_bloom (NOT gl_bloom, NOT the keep-alive): a plain
         * grapple/BFG beam writes bloom under gl_bloom 1 but is NOT lightning, so
         * it must stay byte-identical; an AVFX-lightning beam under gl_bloom 1
         * still gets the peak even though the keep-alive is not why the MRT
         * exists (Codex sub-answer (a)). */
        if (s_beam_batch_force_bloom)
            state |= GLS_HDR_LIGHTNING_PEAK;
    }

    GL_BindTexture(TMU_TEXTURE, texnum);
    float saved_bloom_source = R_BloomSource(R_BloomCategoryGain(
        s_beam_batch_force_bloom ? BLOOM_LIGHTNING : BLOOM_WEAPON_FX));
    GL_StateBits(state);
    GL_ArrayBits(array);
    GL_DrawIndexed(SHOWTRIS_FX);

    tess.numverts = tess.numindices = 0;
    R_BloomSource(saved_bloom_source);
}

#define BEAM_POINTS   12

static void GL_DrawPolyBeam(const vec3_t *segments, int num_segments, color_t color, float width)
{
    int i, j, k, firstvert;
    vec3_t points[BEAM_POINTS];
    vec3_t dir, right, up;
    vec_t *dst_vert;
    glIndex_t *dst_indices;

    VectorSubtract(segments[num_segments], segments[0], dir);
    if (VectorNormalize(dir) < 0.1f)
        return;

    MakeNormalVectors(dir, right, up);
    VectorScale(right, width, right);

    if (q_unlikely(tess.numverts + BEAM_POINTS * (num_segments + 1) > TESS_MAX_VERTICES ||
                   tess.numindices + BEAM_POINTS * 6 * num_segments > TESS_MAX_INDICES))
        GL_FlushBeamSegments();

    dst_vert = tess.vertices + tess.numverts * 4;

    for (i = 0; i < BEAM_POINTS; i++) {
        RotatePointAroundVector(points[i], dir, right, (360.0f / BEAM_POINTS) * i);
        VectorAdd(points[i], segments[0], dst_vert);
        WN32(dst_vert + 3, color.u32);
        dst_vert += 4;
    }

    dst_indices = tess.indices + tess.numindices;
    firstvert = tess.numverts;

    for (i = 1; i <= num_segments; i++) {
        for (j = 0; j < BEAM_POINTS; j++) {
            VectorAdd(points[j], segments[i], dst_vert);
            WN32(dst_vert + 3, color.u32);
            dst_vert += 4;

            k = (j + 1) % BEAM_POINTS;
            dst_indices[0] = firstvert + j;
            dst_indices[1] = firstvert + j + BEAM_POINTS;
            dst_indices[2] = firstvert + k + BEAM_POINTS;
            dst_indices[3] = firstvert + j;
            dst_indices[4] = firstvert + k + BEAM_POINTS;
            dst_indices[5] = firstvert + k;
            dst_indices += 6;
        }
        firstvert += BEAM_POINTS;
    }

    tess.numverts += BEAM_POINTS * (num_segments + 1);
    tess.numindices += BEAM_POINTS * 6 * num_segments;
}

static void GL_DrawSimpleBeam(const vec3_t start, const vec3_t end, color_t color, float width)
{
    vec3_t d1, d2, d3;
    vec_t *dst_vert;
    glIndex_t *dst_indices;

    VectorSubtract(end, start, d1);
    VectorSubtract(glr.fd.vieworg, start, d2);
    CrossProduct(d1, d2, d3);
    if (VectorNormalize(d3) < 0.1f)
        return;
    VectorScale(d3, width, d3);

    if (q_unlikely(tess.numverts + 4 > TESS_MAX_VERTICES ||
                   tess.numindices + 6 > TESS_MAX_INDICES))
        GL_FlushBeamSegments();

    dst_vert = tess.vertices + tess.numverts * 6;
    VectorAdd(start, d3, dst_vert);
    VectorSubtract(start, d3, dst_vert + 6);
    VectorSubtract(end, d3, dst_vert + 12);
    VectorAdd(end, d3, dst_vert + 18);

    dst_vert[ 3] = 0; dst_vert[ 4] = 0;
    dst_vert[ 9] = 1; dst_vert[10] = 0;
    dst_vert[15] = 1; dst_vert[16] = 1;
    dst_vert[21] = 0; dst_vert[22] = 1;

    WN32(dst_vert +  5, color.u32);
    WN32(dst_vert + 11, color.u32);
    WN32(dst_vert + 17, color.u32);
    WN32(dst_vert + 23, color.u32);

    dst_indices = tess.indices + tess.numindices;
    dst_indices[0] = tess.numverts + 0;
    dst_indices[1] = tess.numverts + 2;
    dst_indices[2] = tess.numverts + 3;
    dst_indices[3] = tess.numverts + 0;
    dst_indices[4] = tess.numverts + 1;
    dst_indices[5] = tess.numverts + 2;

    tess.numverts += 4;
    tess.numindices += 6;
}

#define MIN_LIGHTNING_SEGMENTS      3
#define MAX_LIGHTNING_SEGMENTS      7
#define MIN_SEGMENT_LENGTH          16

static void GL_DrawLightningBeam(const vec3_t start, const vec3_t end, color_t color, float width)
{
    vec3_t dir, segments[MAX_LIGHTNING_SEGMENTS + 1];
    vec3_t right, up;
    vec_t length, segment_length;
    int i, num_segments, max_segments;

    VectorSubtract(end, start, dir);
    length = VectorNormalize(dir);

    max_segments = Q_clip(length / MIN_SEGMENT_LENGTH, 1, MAX_LIGHTNING_SEGMENTS);

    if (max_segments <= MIN_LIGHTNING_SEGMENTS)
        num_segments = max_segments;
    else
        num_segments = MIN_LIGHTNING_SEGMENTS + Com_SlowRand() % (max_segments - MIN_LIGHTNING_SEGMENTS + 1);

    if (num_segments > 1)
        MakeNormalVectors(dir, right, up);

    segment_length = length / num_segments;
    for (i = 1; i < num_segments; i++) {
        vec3_t point;
        float offs;

        VectorMA(start, i * segment_length, dir, point);

        offs = Com_SlowCrand() * (segment_length * 0.35f);
        VectorMA(point, offs, right, point);

        offs = Com_SlowCrand() * (segment_length * 0.35f);
        VectorMA(point, offs, up, segments[i]);
    }

    VectorCopy(start, segments[0]);
    VectorCopy(end, segments[i]);

    if (gl_beamstyle->integer) {
        GL_DrawPolyBeam(segments, num_segments, color, width);
    } else {
        for (i = 0; i < num_segments; i++)
            GL_DrawSimpleBeam(segments[i], segments[i + 1], color, width);
    }
}

/* P0 telemetry — Codex 2026-05-10 review #5: rename `draw_calls` to
 * `entities` here because the per-beam increments count entities
 * processed, not actual GL draw submissions (`GL_DrawSimpleBeam`
 * batches into `GL_FlushBeamSegments`).  Real GL submission count
 * would require instrumenting the flush path; entities count is the
 * useful signal for CPU-side rain beam pressure regardless. */
uint64_t  avfx_beams_render_us;
int       avfx_beams_count_last;
int       avfx_beams_entities_last;

void GL_DrawTrailQuads(const vec4_t plane, float strength)
{
    int left=glr.fd.num_trail_quads;
    if (left<=0 || !glr.fd.trail_quads || strength<=0) return;
    const trail_quad_t *q=glr.fd.trail_quads;
    GL_TrailTexture();
    GL_LoadMatrix(glr.viewmatrix);
    GL_BindArrays(VA_EFFECT);
    GL_BindTexture(TMU_TEXTURE,TEXNUM_TRAIL);
    GL_StateBits(GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE |
                 glr.fog_bits | (plane ? GLS_DEPTHTEST_DISABLE : 0));
    GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);
    while (left>0) {
        const int n=min(left,min(TESS_MAX_VERTICES/4,TESS_MAX_INDICES/6));
        vec_t *v=tess.vertices;
        glIndex_t *idx=tess.indices;
        for (int i=0;i<n;i++,q++) {
            float uv[4];
            GL_TrailUV(q->tile,uv);
            color_t color=q->color;
            color.u8[3]*=min(strength,1.f);
            for (int j=0;j<4;j++,v+=6) {
                VectorCopy(q->pos[j],v);
                if (plane) {
                    float d=DotProduct(v,plane)-plane[3];
                    VectorMA(v,-2*d,plane,v);
                }
                v[3]=uv[(j==1 || j==2) ? 2 : 0];
                v[4]=uv[j<2 ? 1 : 3];
                WN32(v+5,color.u32);
            }
            int base=4*i;
            *idx++=base; *idx++=base+1; *idx++=base+2;
            *idx++=base; *idx++=base+2; *idx++=base+3;
        }
        tess.numverts=4*n;
        tess.numindices=6*n;
        GL_DrawIndexed(SHOWTRIS_FX);
        tess.numverts=tess.numindices=0;
        left-=n;
    }
}

void GL_DrawBeams(void)
{
    vec3_t segs[2];
    color_t color;
    float width, scale;
    const entity_t *ent;

    if (!glr.ents.beams) {
        avfx_beams_render_us     = 0;
        avfx_beams_count_last    = 0;
        avfx_beams_entities_last = 0;
        return;
    }
    /* Codex P0 review #4 — gate refresh-side microsecond timer for a true
     * zero-overhead disabled mode.  TZ 2026-07-30: the gate is the union of the
     * manual diagnostic and the HUD burst; `perf_on` still owns the manual
     * storage so the manual snapshot semantics do not move. */
    const bool timing_on = R_PerfTelemetry_CpuTimingWanted();
    const bool perf_on   = R_PerfTelemetry_ManualPerfOn();
    uint64_t _t0 = timing_on ? Sys_Microseconds() : 0;

    GL_LoadMatrix(glr.viewmatrix);

    if (gl_beamstyle->integer) {
        GL_BindArrays(VA_NULLMODEL);
        scale = 0.5f;
    } else {
        GL_BindArrays(VA_EFFECT);
        scale = 1.2f;
    }

    int beam_count_local = 0;
    if (perf_on) avfx_beams_entities_last = 0;     /* incremented inside loop */
    /* P1i-F1 2026-05-22 — force-bloom state starts cleared every frame
     * so leftover batches from previous frames can't leak forced-bloom
     * into unrelated beams. */
    s_beam_batch_force_bloom = false;
    for (ent = glr.ents.beams; ent; ent = ent->next) {
        beam_count_local++;
        /* P1i-F1 — batch split: if this entity's force-bloom flag
         * differs from the accumulating batch, flush the batch under
         * the OLD state, then update the flag for the new batch. */
        const bool ent_force_bloom = !!(ent->flags & RF_AVFX_FORCE_BLOOM);
        if (ent_force_bloom != s_beam_batch_force_bloom) {
            GL_FlushBeamSegments();
            s_beam_batch_force_bloom = ent_force_bloom;
        }
        VectorCopy(ent->origin, segs[0]);
        VectorCopy(ent->oldorigin, segs[1]);

        if (ent->skinnum == -1)
            color.u32 = ent->rgba.u32;
        else
            color.u32 = d_8to24table[ent->skinnum & 0xff];
        color.u8[3] *= ent->alpha;

        width = abs((int16_t)ent->frame) * scale;

        if (ent->flags & RF_GLOW) {
            GL_DrawLightningBeam(segs[0], segs[1], color, width);
            if (perf_on) avfx_beams_entities_last++;
        } else if (gl_beamstyle->integer) {
            GL_DrawPolyBeam(segs, 1, color, width);
            if (perf_on) avfx_beams_entities_last++;
        } else {
            GL_DrawSimpleBeam(segs[0], segs[1], color, width);
            if (perf_on) avfx_beams_entities_last++;
        }
    }

    GL_FlushBeamSegments();
    /* P1i-F1 — clear force-bloom state so no other tess flush
     * (sky, sprites, etc.) inherits it accidentally. */
    s_beam_batch_force_bloom = false;
    if (timing_on) {
        const uint64_t us = Sys_Microseconds() - _t0;
        if (perf_on) {
            avfx_beams_render_us  = us;
            avfx_beams_count_last = beam_count_local;
        }
        R_PerfTelemetry_PublishProducer(Q2PX_PERF_PROD_BEAMS, us,
                                        beam_count_local);
    }
}

/* Replay only the final rail-core beam entities.  `plane == NULL` is an
 * off-screen planar capture whose reflected camera is already current; a real
 * plane reflects the same final endpoints into a puddle/water receiver. */
void GL_DrawProjectileBeamsReflection(const vec4_t plane, float strength)
{
    GL_DrawTrailQuads(plane,strength);
    if (!glr.ents.beams || strength <= 0.001f)
        return;

    vec3_t segs[2];
    color_t color;
    float scale = gl_beamstyle->integer ? 0.5f : 1.2f;
    GL_LoadMatrix(glr.viewmatrix);
    if (gl_beamstyle->integer)
        GL_BindArrays(VA_NULLMODEL);
    else
        GL_BindArrays(VA_EFFECT);

    s_beam_receiver_reflection = plane != NULL;
    s_beam_batch_force_bloom = false;
    for (const entity_t *ent = glr.ents.beams; ent; ent = ent->next) {
        if (!(ent->flags & RF_Q2PX_PROJECTILE))
            continue;
        VectorCopy(ent->origin, segs[0]);
        VectorCopy(ent->oldorigin, segs[1]);
        if (plane) {
            for (int k = 0; k < 2; k++) {
                float d = DotProduct(segs[k], plane) - plane[3];
                VectorMA(segs[k], -2.0f * d, plane, segs[k]);
            }
        }
        color.u32 = ent->skinnum == -1
                  ? ent->rgba.u32 : d_8to24table[ent->skinnum & 0xff];
        color.u8[3] *= ent->alpha * Q_clipf(strength, 0.0f, 1.0f);
        float width = abs((int16_t)ent->frame) * scale;
        if (gl_beamstyle->integer)
            GL_DrawPolyBeam(segs, 1, color, width);
        else
            GL_DrawSimpleBeam(segs[0], segs[1], color, width);
        q2px_reflection_beams_submitted++;
        q2px_reflection_beams_total++;
    }
    GL_FlushBeamSegments();
    s_beam_batch_force_bloom = false;
    s_beam_receiver_reflection = false;
}

/* Codex P0 review #5: `out_entities` instead of `out_draws` to reflect
 * what the counter actually measures (per-beam entities processed,
 * not real qglDrawArrays submissions which happen in GL_FlushBeamSegments). */
void R_AvfxBeamsPerf(uint64_t *out_us, int *out_count, int *out_entities)
{
    if (out_us)       *out_us       = avfx_beams_render_us;
    if (out_count)    *out_count    = avfx_beams_count_last;
    if (out_entities) *out_entities = avfx_beams_entities_last;
}

static void GL_FlushFlares(void)
{
    if (!tess.numindices)
        return;

    GL_BindTexture(TMU_TEXTURE, tess.texnum[TMU_TEXTURE]);
    GL_StateBits(GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE | GLS_BLEND_ADD | tess.flags);
    GL_ArrayBits(GLA_VERTEX | GLA_TC | GLA_COLOR);
    GL_DrawIndexed(SHOWTRIS_FX);

    tess.numverts = tess.numindices = 0;
    tess.texnum[TMU_TEXTURE] = 0;
    tess.flags = 0;
}

void GL_DrawFlares(void)
{
    static const byte indices[12] = { 0, 2, 3, 0, 3, 4, 0, 4, 1, 0, 1, 2 };
    static const float tcoords[10] = { 0.5f, 0.5f, 0, 1, 0, 0, 1, 0, 1, 1 };
    vec3_t up, down, left, right;
    color_t inner, outer;
    vec_t *dst_vert;
    glIndex_t *dst_indices;
    GLuint result;
    const entity_t *ent;
    const image_t *image;
    glquery_t *q;
    float scale;
    bool def;
    int i;

    if (!glr.ents.flares)
        return;

    GL_LoadMatrix(glr.viewmatrix);
    GL_BindArrays(VA_EFFECT);

    for (ent = glr.ents.flares; ent; ent = ent->next) {
        q = HashMap_Lookup(glquery_t, gl_static.queries, &ent->skinnum);
        if (!q)
            continue;

        if (q->pending && q->timestamp != com_eventTime) {
            if (gl_config.caps & QGL_CAP_QUERY_RESULT_NO_WAIT) {
                result = -1;
                qglGetQueryObjectuiv(q->query, GL_QUERY_RESULT_NO_WAIT, &result);
                if (result != -1) {
                    q->visible = result;
                    q->pending = false;
                }
            } else {
                qglGetQueryObjectuiv(q->query, GL_QUERY_RESULT_AVAILABLE, &result);
                if (result) {
                    qglGetQueryObjectuiv(q->query, GL_QUERY_RESULT, &result);
                    q->visible = result;
                    q->pending = false;
                }
            }
        }

        GL_AdvanceValue(&q->frac, q->visible, gl_flarespeed->value);
        if (!q->frac)
            continue;

        image = IMG_ForHandle(ent->skin);

        if (q_unlikely(tess.numverts + 5 > TESS_MAX_VERTICES ||
                       tess.numindices + 12 > TESS_MAX_INDICES) ||
            (tess.numindices && tess.texnum[TMU_TEXTURE] != image->texnum))
            GL_FlushFlares();

        tess.texnum[TMU_TEXTURE] = image->texnum;

        def = image->flags & IF_DEFAULT_FLARE;
        if (def)
            tess.flags |= GLS_DEFAULT_FLARE;

        scale = (25 << def) * (ent->scale * q->frac);

        if (ent->flags & RF_FLARE_LOCK_ANGLE) {
            VectorScale(glr.viewaxis[1],  scale, left);
            VectorScale(glr.viewaxis[1], -scale, right);
            VectorScale(glr.viewaxis[2], -scale, down);
            VectorScale(glr.viewaxis[2],  scale, up);
        } else {
            vec3_t dir, r, u;
            VectorSubtract(ent->origin, glr.fd.vieworg, dir);
            VectorNormalize(dir);
            MakeNormalVectors(dir, r, u);
            VectorScale(r, -scale, left);
            VectorScale(r,  scale, right);
            VectorScale(u, -scale, down);
            VectorScale(u,  scale, up);
        }

        dst_vert = tess.vertices + tess.numverts * 6;

        VectorCopy(ent->origin, dst_vert);
        VectorAdd3(ent->origin, down, left,  dst_vert +  6);
        VectorAdd3(ent->origin, up,   left,  dst_vert + 12);
        VectorAdd3(ent->origin, up,   right, dst_vert + 18);
        VectorAdd3(ent->origin, down, right, dst_vert + 24);

        for (i = 0; i < 5; i++) {
            dst_vert[i * 6 + 3] = tcoords[i * 2 + 0];
            dst_vert[i * 6 + 4] = tcoords[i * 2 + 1];
        }

        inner.u32 = ent->rgba.u32;
        inner.u8[3] = (128 + def * 32) * (ent->alpha * q->frac);
        outer.u32 = inner.u32;

        if (ent->flags & (RF_SHELL_RED | RF_SHELL_GREEN | RF_SHELL_BLUE)) {
            VectorClear(outer.u8);
            if (ent->flags & RF_SHELL_RED)
                outer.u8[0] = 255;
            if (ent->flags & RF_SHELL_GREEN)
                outer.u8[1] = 255;
            if (ent->flags & RF_SHELL_BLUE)
                outer.u8[2] = 255;
            tess.flags |= GLS_SHADE_SMOOTH;
        }

        WN32(dst_vert +  5, inner.u32);
        WN32(dst_vert + 11, outer.u32);
        WN32(dst_vert + 17, outer.u32);
        WN32(dst_vert + 23, outer.u32);
        WN32(dst_vert + 29, outer.u32);

        dst_indices = tess.indices + tess.numindices;
        for (i = 0; i < 12; i++)
            dst_indices[i] = tess.numverts + indices[i];

        tess.numverts += 5;
        tess.numindices += 12;
    }

    GL_FlushFlares();
}

#define ATTR_FLOAT(a, b, c) { a, false, b * sizeof(GLfloat), c * sizeof(GLfloat) }
#define ATTR_UBYTE(a, b, c) { a, true,  b * sizeof(GLfloat), c * sizeof(GLfloat) }

static const glVaDesc_t arraydescs[VA_TOTAL][VERT_ATTR_COUNT] = {
    [VA_SPRITE] = {
        [VERT_ATTR_POS] = ATTR_FLOAT(3, 5, 0),
        [VERT_ATTR_TC]  = ATTR_FLOAT(2, 5, 3),
    },
    [VA_EFFECT] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(3, 6, 0),
        [VERT_ATTR_TC]    = ATTR_FLOAT(2, 6, 3),
        [VERT_ATTR_COLOR] = ATTR_UBYTE(4, 6, 5),
    },
    [VA_NULLMODEL] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(3, 4, 0),
        [VERT_ATTR_COLOR] = ATTR_UBYTE(4, 4, 3),
    },
    [VA_OCCLUDE] = {
        [VERT_ATTR_POS] = ATTR_FLOAT(3, 3, 0),
    },
    [VA_POSTPROCESS] = {
        [VERT_ATTR_POS] = ATTR_FLOAT(2, 4, 0),
        [VERT_ATTR_TC]  = ATTR_FLOAT(2, 4, 2),
    },
    [VA_MESH_SHADE] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(3, VERTEX_SIZE, 0),
        [VERT_ATTR_COLOR] = ATTR_FLOAT(4, VERTEX_SIZE, 4),
    },
    [VA_MESH_FLAT] = {
        [VERT_ATTR_POS] = ATTR_FLOAT(3, 4, 0),
    },
    [VA_2D] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(2, 5, 0),
        [VERT_ATTR_TC]    = ATTR_FLOAT(2, 5, 2),
        [VERT_ATTR_COLOR] = ATTR_UBYTE(4, 5, 4),
    },
    [VA_3D] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(3, VERTEX_SIZE, 0),
        [VERT_ATTR_TC]    = ATTR_FLOAT(2, VERTEX_SIZE, 4),
        [VERT_ATTR_LMTC]  = ATTR_FLOAT(2, VERTEX_SIZE, 6),
        [VERT_ATTR_COLOR] = ATTR_UBYTE(4, VERTEX_SIZE, 3),
    },
    [VA_3D_DYNAMIC] = {
        [VERT_ATTR_POS]   = ATTR_FLOAT(3, VERTEX_SIZE, 0),
        [VERT_ATTR_TC]    = ATTR_FLOAT(2, VERTEX_SIZE, 4),
        [VERT_ATTR_LMTC]  = ATTR_FLOAT(2, VERTEX_SIZE, 6),
        [VERT_ATTR_COLOR] = ATTR_UBYTE(4, VERTEX_SIZE, 3),
    },
};

static void GL_BindArraysInternal(glVertexArray_t va, bool force)
{
    if (!force && gls.currentva == va)
        return;

    if (va != VA_NONE) {
        const GLfloat *ptr = tess.vertices;
        GLuint buffer = 0;

        if (va == VA_3D && !gl_static.world.vertices) {
            buffer = gl_static.world.buffer;
            ptr = NULL;
        } else if (!(gl_config.caps & QGL_CAP_CLIENT_VA)) {
            buffer = gl_static.vertex_buffer;
            ptr = NULL;
        }

        GL_BindBuffer(GL_ARRAY_BUFFER, buffer);
        gl_backend->array_pointers(arraydescs[va], ptr);
    }

    gls.currentva = va;
    c.vertexArrayBinds++;
}

void GL_BindArrays(glVertexArray_t va)
{
    GL_BindArraysInternal(va, false);
}

void GL_RebindArrays(glVertexArray_t va)
{
    GL_BindArraysInternal(va, true);
}

/* Custom AVFX passes own private VAOs and commonly finish on VAO 0.  Merely
 * invalidating gls.currentva does not change the real GL binding, so the next
 * alias draw can install pointers/enables on the wrong VAO.  Positions may
 * still look plausible while MESH_TC stays a constant attribute, reducing an
 * entire MD2 skin to one texel.  Cross this boundary before returning to any
 * ordinary/direct-replay entity list. */
void GL_RestoreEngineVertexArrays(void)
{
    /* array_object is deliberately 0 on the desktop CLIENT_VA backend; binding
     * zero is still the correct physical restoration there. */
    qglBindVertexArray(gl_static.array_object);
    gls.currentva = VA_NONE;
    gls.array_bits = ~(glArrayBits_t)0;
    gls.currentbuffer[GLB_VBO] = ~(GLuint)0;
    gls.currentbuffer[GLB_EBO] = ~(GLuint)0;
    GL_ArrayBits(GLA_NONE);
}

void GL_LockArrays(GLsizei count)
{
    if (gls.currentva == VA_NONE)
        return;
    if (gls.currentva == VA_3D && !gl_static.world.vertices)
        return;
    if (gl_config.caps & QGL_CAP_CLIENT_VA) {
        if (qglLockArraysEXT)
            qglLockArraysEXT(0, count);
    } else {
        const glVaDesc_t *desc = &arraydescs[gls.currentva][VERT_ATTR_POS];
        GL_BindBuffer(GL_ARRAY_BUFFER, gl_static.vertex_buffer);
        qglBufferData(GL_ARRAY_BUFFER, count * desc->stride, tess.vertices, GL_STREAM_DRAW);
    }
}

void GL_UnlockArrays(void)
{
    if (gls.currentva == VA_NONE)
        return;
    if (gls.currentva == VA_3D && !gl_static.world.vertices)
        return;
    if (!(gl_config.caps & QGL_CAP_CLIENT_VA))
        return;
    if (qglUnlockArraysEXT)
        qglUnlockArraysEXT();
}

static bool GL_ValidateDrawIndexed(const glIndex_t *indices, int numindices,
                                   int *bad_index, int *vertex_limit)
{
    int limit = tess.numverts;

    if (gls.currentva == VA_3D && !gl_static.world.vertices) {
        limit = gl_static.world.numverts;
        if (q_unlikely(limit <= 0 && gl_static.world.buffer_size)) {
            limit = (int)(gl_static.world.buffer_size /
                          (VERTEX_SIZE * sizeof(vec_t)));
        }
    }

    if (vertex_limit)
        *vertex_limit = limit;

    if (q_unlikely(!indices || numindices <= 0 || limit <= 0)) {
        if (bad_index)
            *bad_index = -1;
        return false;
    }

    for (int i = 0; i < numindices; i++) {
        if (q_unlikely(indices[i] >= (glIndex_t)limit)) {
            if (bad_index)
                *bad_index = (int)indices[i];
            return false;
        }
    }

    return true;
}

static void GL_DrawIndexedBatch(showtris_t showtris, bool *ebo_unbound)
{
    const glIndex_t *indices = tess.indices;
    int bad_index = -1;
    int vertex_limit = 0;
    static unsigned bad_index_warnings;

    Q_assert(gls.currentva != VA_NONE);

    GL_LoadUniforms();

    if ((gl_config.caps & QGL_CAP_CLIENT_VA) &&
        q_unlikely(!GL_ValidateDrawIndexed(indices, tess.numindices,
                                           &bad_index, &vertex_limit))) {
        if (bad_index_warnings < 8) {
            Com_WPrintf("GL_DrawIndexed: dropped invalid batch "
                        "(va=%d, indices=%d, verts=%d, limit=%d, bad=%d).\n",
                        gls.currentva, tess.numindices, tess.numverts,
                        vertex_limit, bad_index);
            bad_index_warnings++;
        }
        return;
    }

    GL_LockArrays(tess.numverts);

    if (gl_config.caps & QGL_CAP_CLIENT_VA) {
        if (!ebo_unbound || !*ebo_unbound) {
            GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            if (ebo_unbound)
                *ebo_unbound = true;
        }
    } else {
        GL_BindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl_static.index_buffer);
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, tess.numindices * sizeof(indices[0]), indices, GL_STREAM_DRAW);
        indices = NULL;
    }

    qglDrawElements(GL_TRIANGLES, tess.numindices, QGL_INDEX_TYPE, indices);
    c.trisDrawn += tess.numindices / 3;

    if (gl_showtris->integer & showtris)
        GL_DrawOutlines(tess.numindices, QGL_INDEX_TYPE, indices);

    GL_UnlockArrays();
}

void GL_DrawIndexed(showtris_t showtris)
{
    GL_DrawIndexedBatch(showtris, NULL);
}

void GL_InitArrays(void)
{
    if (gl_config.caps & QGL_CAP_CLIENT_VA)
        return;

    qglGenVertexArrays(1, &gl_static.array_object);
    qglBindVertexArray(gl_static.array_object);

    qglGenBuffers(1, &gl_static.index_buffer);
    qglGenBuffers(1, &gl_static.vertex_buffer);
}

void GL_ShutdownArrays(void)
{
    if (gl_config.caps & QGL_CAP_CLIENT_VA)
        return;

    qglDeleteVertexArrays(1, &gl_static.array_object);
    qglDeleteBuffers(1, &gl_static.index_buffer);
    qglDeleteBuffers(1, &gl_static.vertex_buffer);
}

static float s_surface_bloom_gain = 1.0f;

static void GL_FlushBspBatch(bool *ebo_unbound)
{
    glStateBits_t state = tess.flags;
    glArrayBits_t array = GLA_VERTEX | GLA_TC;
    uint64_t _diag_t0, _diag_t1;
    unsigned _diag_state_us = 0;
    unsigned _diag_tex_us = 0;
    unsigned _diag_draw_us = 0;
    unsigned _diag_indices = tess.numindices;
    unsigned _diag_verts = tess.numverts;
    unsigned _diag_tex0 = tess.texnum[TMU_TEXTURE];
    unsigned _diag_lm = tess.texnum[TMU_LIGHTMAP];

    if (!tess.numindices)
        return;

    float saved_bloom_source = R_BloomSource(s_surface_bloom_gain);
    _diag_t0 = Sys_Microseconds();

    if (q_unlikely(state & GLS_SKY_MASK)) {
        array = GLA_VERTEX;
    } else if (q_likely(tess.texnum[TMU_LIGHTMAP])) {
        state |= GLS_LIGHTMAP_ENABLE;
        array |= GLA_LMTC;

        if (q_unlikely(gl_lightmap->integer))
            state &= ~GLS_INTENSITY_ENABLE;

        if (tess.texnum[TMU_GLOWMAP])
            state |= GLS_GLOWMAP_ENABLE;
    }
    if (glr.framebuffer_bound && glr.framebuffer_bloom_on
     && (R_EffectiveBloom() || glr.avfx_lightning_force_post_alive
      || glr.avfx_stars_post_alive))
        state |= GLS_BLOOM_GENERATE;

    if (!(state & GLS_TEXTURE_REPLACE))
        array |= GLA_COLOR;

    if (state & GLS_SKY_MASK)
        state |= glr.fog_bits_sky;
    else
        state |= glr.fog_bits;

    /* WGL BSP tessellation — a patch batch selects the four-stage
     * VS+TCS+TES+FS permutation.  The FS is the identical generated world FS
     * (same o_color/o_bloom/o_packed_depth outputs), so lightmap / fog / bloom
     * / HDR / flashlight / volfog-MRT behaviour is unchanged. */
    const bool is_patch = (tess.primitive == GL_PRIM_PATCHES);
    const bool is_water_cpu = (tess.primitive == GL_PRIM_WATER_CPU);
    if (is_patch)
        state |= GLS_BSP_TESS;

    if (is_water_cpu)
        GL_BindArrays(VA_3D_DYNAMIC);

    /* Q2PRO-X 1.5 AVFX Surface Materials (Codex §3.1) — filter a LOCAL copy of the
     * draw state: strip bit 60 unless a complete generation is drawable. tess.flags
     * is never mutated; shader_state + GL_StateBits below use the filtered state. */
    { extern glStateBits_t R_AvfxSurfaceMaterials_FilterDrawState(glStateBits_t, bool);
      state = R_AvfxSurfaceMaterials_FilterDrawState(state, is_patch); }
    R_WorldStyle_NoteBatch(state, tess.numindices);

    glStateBits_t shader_state = GL_ShaderRuntimeStateBits(state);

    _diag_t1 = Sys_Microseconds();
    GL_StateBits(state);
    GL_ArrayBits(array);
    _diag_state_us = (unsigned)(Sys_Microseconds() - _diag_t1);

    _diag_t1 = Sys_Microseconds();
    if (state & GLS_DEFAULT_SKY) {
        GL_BindCubemap(tess.texnum[TMU_TEXTURE]);
    } else if (qglBindTextures) {
#if USE_DEBUG
        if (q_unlikely(gl_nobind->integer))
            tess.texnum[TMU_TEXTURE] = TEXNUM_DEFAULT;
#endif
        int count = 0;
        for (int i = 0; i < MAX_TMUS && tess.texnum[i]; i++) {
            if (gls.texnums[i] != tess.texnum[i]) {
                gls.texnums[i] = tess.texnum[i];
                count = i + 1;
                c.texSwitches++;
            }
        }
        if (count)
            qglBindTextures(0, count, tess.texnum);
    } else {
        for (int i = 0; i < MAX_TMUS && tess.texnum[i]; i++)
            GL_BindTexture(i, tess.texnum[i]);
    }
    _diag_tex_us = (unsigned)(Sys_Microseconds() - _diag_t1);

    /* Q2PRO-X 1.5 AVFX Surface Materials (Codex §3.1) — begin the private material
     * bind right after the legacy texture loop; no-op unless the filtered state kept
     * bit 60. `sm_ordinary` records whether the slot-14 attribute was enabled so the
     * single End boundary disables exactly it after the draw. */
    bool sm_ordinary;
    { extern bool R_AvfxSurfaceMaterials_BeginBspDraw(glStateBits_t, bool);
      sm_ordinary = R_AvfxSurfaceMaterials_BeginBspDraw(state, is_patch); }

    /* 2026-05-31 HF6 — AVFX dedicated stars stencil sky mask
     * (replaces HF3 sticky-bit approach).
     *
     * Problem with HF3 (mark sky only): once `STENCIL_OP(KEEP,KEEP,REPLACE)`
     * sets `AVFX_STENCIL_BIT_SKY` on a sky pixel, later opaque world
     * draws cover the color (depth test passes — opaque is closer)
     * but do NOT touch our stencil bit → stars pass tests `EQUAL
     * 0x01` and paints through the wall (PO wallhack screen
     * `Bugs/60/2026-05-31 18_57_53-.jpg`).
     *
     * HF5 alternative (depth-LEQUAL with z=0.9999) failed differently:
     * sky depth on ANGLE D3D11 is slightly under 1.0, so 0.9999 ≤
     * sky_depth often fails and almost no stars draw (PO screen
     * `Bugs/60/2026-05-31 19_04_42-.jpg`).
     *
     * HF6: dual-pass stencil discipline.
     *   - Sky batch:     STENCIL_OP(KEEP, KEEP, REPLACE) sets bit 0x01
     *                    on the dppass branch (visible sky pixels).
     *   - Opaque world:  STENCIL_OP(KEEP, KEEP, ZERO)    clears bit
     *                    0x01 on the dppass branch (opaque visible
     *                    pixels).  So wherever world geometry passes
     *                    its depth test (i.e. is the final visible
     *                    surface here), our bit gets zeroed even if
     *                    a sky surface set it earlier in the chain.
     *
     * In both cases stencilMask is restricted to `AVFX_STENCIL_BIT_SKY`
     * so other stencil bits (e.g. mesh shadows on bit 0xff) are
     * untouched.  After GL_DrawIndexed we lock writes (`mask=0x00`)
     * and disable the test so subsequent engine draws aren't
     * affected. */
    /* HF36 revert: restore HF6 dual-pass.  Codex round-9 binding
     * removed the opaque-world ZERO clear assuming per-frame stencil
     * clear is sufficient; in practice sky and opaque-world batches
     * are flushed in batch-state order (texture/state group), so a
     * sky batch may flush BEFORE opaque-world batches in the same
     * frame.  Without the ZERO clear, opaque-world pixels keep the
     * stencil bit set by the earlier sky batch → stars draw through
     * walls (PO confirmed wallhack regression after the round-9
     * binding code change).
     *
     * Restored: sky batch REPLACE, opaque world ZERO, both with
     * mask restricted to AVFX_STENCIL_BIT_SKY.  Tail restores FULL
     * write mask (HF36 hardening retained) so subsequent qglClear
     * cycles actually clear the stencil buffer. */
    /* PO 2026-06-06 — maintain the sky-stencil mask whenever ANY AVFX sky
     * overlay needs it (stars, M1 meteors, comets, M2 impacts), not only when
     * the stars pass is alive.  Gating on avfx_stars_pass_alive made M1 meteors
     * + comets invisible with stars OFF: their GL_EQUAL AVFX_STENCIL_BIT_SKY
     * test failed because the bit was never written to sky pixels.
     * glr.avfx_sky_stencil_alive already ORs all four overlay passes AND
     * checks stencilbits>0 (computed in R_AvfxSkyStencil_RefreshActiveKeepalive
     * before the world flush), so reuse it directly. */
    bool stars_active = R_AvfxSkyStencil_DrawTargetAvailable()
                     && glr.avfx_sky_stencil_alive;
    bool is_sky_batch = stars_active
                     && (state & (GLS_SKY_MASK | GLS_AVFX_SKY));
    bool is_world_batch = stars_active
                       && !is_sky_batch
                       && !(state & GLS_DEPTHMASK_FALSE);
    bool stencil_setup = is_sky_batch || is_world_batch;
    if (stencil_setup) {
        R_AvfxMirrorSurfaces_WorldStencil(true, is_sky_batch);
        gl_static.stencil_buffer_bit |= GL_STENCIL_BUFFER_BIT;
    }

    _diag_t1 = Sys_Microseconds();
    if (is_patch || is_water_cpu) {
        if (ebo_unbound)
            *ebo_unbound = false;
        ebo_unbound = NULL;
    }
    if (is_patch)
        Q2PX_BspTess_DrawPatchBatch(tess.indices, tess.numindices);
    else
        GL_DrawIndexedBatch(SHOWTRIS_WORLD, ebo_unbound);
    _diag_draw_us = (unsigned)(Sys_Microseconds() - _diag_t1);

    /* Q2PRO-X 1.5 AVFX Surface Materials (Codex §3.1) — the ONE restore boundary,
     * immediately after both draw branches converge: disables ONLY slot 14 (patch
     * attr is owned by the patch VAO). gls.array_bits untouched; no VA teardown. */
    { extern void R_AvfxSurfaceMaterials_EndBspDraw(bool);
      R_AvfxSurfaceMaterials_EndBspDraw(sm_ordinary); }

    if (stencil_setup) {
        /* HF36: restore FULL write mask so the next qglClear cycle
         * (state.c GL_Setup3D) actually clears stencil — clear obeys
         * the write mask. */
        R_AvfxMirrorSurfaces_WorldStencil(false, false);
    }

    if (is_water_cpu)
        GL_RebindArrays(VA_3D);

    c.batchesDrawn++;

    {
        unsigned _diag_total_us = (unsigned)(Sys_Microseconds() - _diag_t0);
        if (_diag_total_us > r_tess_diag_flush3d_long_us_last) {
            r_tess_diag_flush3d_long_us_last = _diag_total_us;
            r_tess_diag_flush3d_state_us_last = _diag_state_us;
            r_tess_diag_flush3d_tex_us_last = _diag_tex_us;
            r_tess_diag_flush3d_draw_us_last = _diag_draw_us;
            r_tess_diag_flush3d_indices_last = _diag_indices;
            r_tess_diag_flush3d_verts_last = _diag_verts;
            r_tess_diag_flush3d_array_last = array;
            r_tess_diag_flush3d_tex0_last = _diag_tex0;
            r_tess_diag_flush3d_lm_last = _diag_lm;
            r_tess_diag_flush3d_state_last = (unsigned long long)state;
            r_tess_diag_flush3d_shader_state_last = (unsigned long long)shader_state;
        }
    }

    memset(tess.texnum, 0, sizeof(tess.texnum));
    tess.numindices = 0;
    tess.numverts = 0;
    tess.flags = 0;
    tess.primitive = GL_PRIM_TRIANGLES;
    R_BloomSource(saved_bloom_source);
}

void GL_Flush3D(void)
{
    GL_FlushBspBatch(NULL);
}

static int GL_CopyVerts(const mface_t *surf, bool *ebo_unbound)
{
    int firstvert;
    int numverts = GL_FaceNumVerts(surf);

    if (tess.numverts + numverts > TESS_MAX_VERTICES)
        GL_FlushBspBatch(ebo_unbound);

    memcpy(tess.vertices + tess.numverts * VERTEX_SIZE,
           gl_static.world.vertices + surf->firstvert * VERTEX_SIZE,
           numverts * VERTEX_SIZE * sizeof(GLfloat));

    firstvert = tess.numverts;
    tess.numverts += numverts;
    return firstvert;
}

static const image_t *GL_TextureAnimation(const mtexinfo_t *tex)
{
    if (q_unlikely(tex->next)) {
        int c = glr.ent->frame % tex->numframes;
        while (c--)
            tex = tex->next;
    }

    return tex->image;
}

static void GL_DrawFace(const mface_t *surf, bool tess_overlay_only, bool *ebo_unbound)
{
    const image_t *image = GL_TextureAnimation(surf->texinfo);
    bool liqswap_to_lava = false;
    /* P3-tex — SP liquid swap: draw a former-water warp face with the REAL lava
     * image (and a former-lava face with the water image).  Bugs/67 follow-up:
     * water->lava must be per-face, not a global GLS_AVFX_WATER branch, because
     * simultaneous lava->water + water->lava swaps are independent original-BSP
     * remaps.  Former-water->lava therefore drops enhanced-water state below and
     * renders through the stock lava-ish warp/intensity path. */
    {
        image_t *swap_img = R_Q2ProX_LiquidSwapFaceImage(surf, &liqswap_to_lava);
        if (swap_img)
            image = swap_img;
    }
    const int numverts = GL_FaceNumVerts(surf);
    const bool tri_list = (surf->drawmode == SURF_DRAWMODE_TRIANGLES);
    const int numtris = tri_list ? (numverts / 3) : (numverts - 2);
    const int numindices = numtris * 3;
    glStateBits_t state = surf->statebits;
    GLuint texnum[MAX_TMUS] = { 0 };
    glIndex_t *dst_indices;
    int i, j;

    if (liqswap_to_lava) {
        state &= ~GLS_AVFX_WATER;
        state |= GLS_INTENSITY_ENABLE;
    }

    /* Surface-material distance LOD has a draw-level outer gate in addition to
     * the accepted per-fragment smooth fade.  Only mutate this local state copy:
     * immutable BSP statebits/hash chains remain camera-independent. */
    { extern glStateBits_t R_AvfxSurfaceMaterials_FilterFaceDrawState(
          glStateBits_t, const mface_t *, const vec3_t);
      state = R_AvfxSurfaceMaterials_FilterFaceDrawState(
          state, surf, glr.fd.vieworg); }

    /* AVFX Player Flashlight v2 2026-05-24 — set the world cone receiver
     * bit on ordinary BSP draws when the flashlight is active.  Per
     * Codex Q-FL2v2-7 the bit is set ONLY in the on state so off-state
     * world draws keep the v1 shader permutation byte-identical.  The
     * exclusion list (Codex Q-FL2v2-5) keeps it off AVFX material /
     * sky / accepted-AVFX-aware paths. */
    if (gls.u_block.avfx_flashlight_color_intensity[3] > 0.001f) {
        const glStateBits_t excl = GLS_AVFX_WATER | GLS_AVFX_PUDDLE
                                 | GLS_AVFX_SNOW  | GLS_AVFX_SNOW_INSTANCED
                                 | GLS_AVFX_SKY   | GLS_SKY_MASK
                                 | GLS_BLOOM_MASK | GLS_BLUR_MASK
                                 | GLS_MESH_MASK;
        if (!(state & excl))
            state |= GLS_AVFX_FLASHLIGHT_WORLD;
    }

    /* World appearance: affirmative architecture eligibility, decided at the
     * one BSP face owner (never for meshes, overlays or unknown draws).  The
     * bit keys the batch like any other state bit. */
    state |= R_WorldStyle_FaceBits(surf, state);

    texnum[TMU_TEXTURE] = image->texnum;
    if (q_likely(surf->light_m)) {
        texnum[TMU_LIGHTMAP] = lm.texnums[surf->light_m - lm.lightmaps];
        texnum[TMU_GLOWMAP ] = image->texnum2;

        if (q_unlikely(gl_lightmap->integer)) {
            texnum[TMU_TEXTURE] = TEXNUM_WHITE;
            texnum[TMU_GLOWMAP] = 0;
        }
    } else if (state & GLS_CLASSIC_SKY) {
        if (q_likely(gl_drawsky->integer)) {
            texnum[TMU_LIGHTMAP] = image->texnum2;
        } else {
            texnum[TMU_TEXTURE ] = TEXNUM_BLACK;
            state &= ~GLS_CLASSIC_SKY;
        }
    }

    /* WGL BSP tessellation uses a dedicated geometry VBO.  Solid relief draws
     * GL_PATCHES; water/lava are pre-subdivided at map load and use ordinary
     * vertex-shader GL_TRIANGLES without TCS/TES/GS stages. */
    uint32_t patch_first = 0, patch_count = 0;
    const bool has_patch = Q2PX_BspTess_FrameEffective()
        && Q2PX_BspTess_GetFaceRange(surf, &patch_first, &patch_count);
    const bool solid_patch = has_patch
        && Q2PX_BspTess_FaceNeedsUnderlay(surf);
    const int water_unique_vertices = has_patch && !solid_patch
        ? Q2PX_BspTess_LiquidUniqueVertexCount(surf) : 0;
    const bool water_single_pass = has_patch && !solid_patch
        && water_unique_vertices > 0
        && water_unique_vertices <= TESS_MAX_VERTICES
        && patch_count <= TESS_MAX_INDICES && !tess_overlay_only;
    const bool solid_overlay = solid_patch && tess_overlay_only
        && Q2PX_BspTess_ArchitectureEnabled();

    if (tess_overlay_only && !solid_overlay)
        return;

    /* Solid relief keeps its exact BSP underlay for occlusion.  Water is one
     * displaced material pass for both opaque and transparent faces.  Its
     * union-aware shore distance seals the real contour inside that geometry;
     * a second flat full-face water pass would expose authored fan triangles. */
    const bool water_geometry_source = water_single_pass;
    const bool custom_source = solid_overlay || water_geometry_source;
    const int desired_prim = !custom_source ? GL_PRIM_TRIANGLES
        : solid_overlay ? GL_PRIM_PATCHES : GL_PRIM_WATER_CPU;
    const int emit_indices = custom_source ? (int)patch_count : numindices;
    float bloom_gain = R_BloomSurfaceGain(surf, liqswap_to_lava);

    if (s_surface_bloom_gain != bloom_gain ||
        memcmp(tess.texnum, texnum, sizeof(texnum)) ||
        tess.flags != state ||
        tess.primitive != desired_prim ||
        (water_geometry_source
         && tess.numverts + water_unique_vertices > TESS_MAX_VERTICES) ||
        tess.numindices + emit_indices > TESS_MAX_INDICES)
        GL_FlushBspBatch(ebo_unbound);

    s_surface_bloom_gain = bloom_gain;
    tess.primitive = desired_prim;
    dst_indices = tess.indices + tess.numindices;

    if (water_geometry_source) {
        int firstvert = tess.numverts;
        int emitted_vertices = 0;
        int emitted = Q2PX_BspTess_EmitLiquidGeometry(
            surf, tess.vertices + firstvert * VERTEX_SIZE,
            TESS_MAX_VERTICES - firstvert, dst_indices,
            TESS_MAX_INDICES - tess.numindices, firstvert,
            &emitted_vertices);
        if (emitted != emit_indices)
            return;
        tess.numverts += emitted_vertices;
        tess.numindices += emitted;
    } else if (custom_source) {
        /* Control vertices are stored as consecutive triples per patch, so the
         * face's index range is a sequential run into the patch VBO. */
        for (i = 0; i < emit_indices; i++)
            dst_indices[i] = (glIndex_t)(patch_first + (uint32_t)i);
        tess.numindices += emit_indices;
    } else {
        if (q_unlikely(gl_static.world.vertices))
            j = GL_CopyVerts(surf, ebo_unbound);
        else
            j = surf->firstvert;

        if (tri_list) {
            for (i = 0; i < numindices; i++)
                dst_indices[i] = j + i;
        } else {
            for (i = 0; i < numtris; i++) {
                dst_indices[0] = j;
                dst_indices[1] = j + (i + 1);
                dst_indices[2] = j + (i + 2);
                dst_indices += 3;
            }
        }
        tess.numindices += numindices;
    }

    memcpy(tess.texnum, texnum, sizeof(texnum));
    tess.flags = state;

    c.facesTris += numtris;
    c.facesDrawn++;
}

void GL_ClearSolidFaces(void)
{
    for (int i = 0; i < FACE_HASH_SIZE; i++)
        faces_next[i] = &faces_head[i];
}

void GL_DrawSolidFaces(void)
{
    extern bool R_AvfxSurfaceMaterials_BeginEglOpaqueUnderlay(void);
    extern void R_AvfxSurfaceMaterials_EndEglOpaqueUnderlay(void);
    extern void R_AvfxSurfaceMaterials_BeginEglMaterialOverlay(void);
    extern void R_AvfxSurfaceMaterials_EndEglMaterialOverlay(void);
    const bool tess_overlay_pass = Q2PX_BspTess_FrameEffective()
        && Q2PX_BspTess_ArchitectureEnabled();
    // Ordinary batches in this loop keep the VAO and EBO 0 established by the first draw.
    bool ebo_unbound = false;

    /* ANGLE/D3D11 can link the five-family Surface Materials program and still
     * miscompile its untouched-receiver path: ceilings discard, lose depth and
     * expose the whole PVS like a wallhack.  Draw the exact stock BSP first so
     * opaque colour/depth are authoritative, then let the material evaluator
     * replace only equal-depth fragments without becoming a new occluder. */
    const bool egl_surfmat_underlay =
        R_AvfxSurfaceMaterials_BeginEglOpaqueUnderlay();
    if (egl_surfmat_underlay) {
        for (int i = 0; i < FACE_HASH_SIZE; i++) {
            for (const mface_t *face = faces_head[i]; face; face = face->next)
                GL_DrawFace(face, false, &ebo_unbound);
        }
        GL_FlushBspBatch(&ebo_unbound);
        R_AvfxSurfaceMaterials_EndEglOpaqueUnderlay();
        R_AvfxSurfaceMaterials_BeginEglMaterialOverlay();
        ebo_unbound = false;
    }

    /* Base pass: ordinary CPU geometry for solid patch faces, one displaced
     * pass for every eligible water face, and the unchanged CPU path for
     * ineligible faces.  Keep lists alive for the solid overlay below. */
    for (int i = 0; i < FACE_HASH_SIZE; i++) {
        for (const mface_t *face = faces_head[i]; face; face = face->next)
            GL_DrawFace(face, false, &ebo_unbound);
    }

    if (egl_surfmat_underlay) {
        GL_FlushBspBatch(&ebo_unbound);
        R_AvfxSurfaceMaterials_EndEglMaterialOverlay();
    }

    if (tess_overlay_pass) {
        /* Keep the accepted visible-face overlay first.  The bounded one-edge
         * ring is seeded only from those BSP/PVS-owned faces and is submitted
         * as patch overlay with the normal depth/back-face cull still active;
         * the flat hidden wall is never added. */
        Q2PX_BspTess_SilhouetteRingBegin();
        for (int i = 0; i < FACE_HASH_SIZE; i++) {
            for (const mface_t *face = faces_head[i]; face; face = face->next)
                Q2PX_BspTess_SilhouetteRingMarkVisible(face);
        }

        GL_FlushBspBatch(&ebo_unbound);
        /* Only this pass has an already shaded opaque BSP underlay. Permit the
         * TCS to discard brick volume whose full projected displacement is
         * below a pixel; never leak that permission to AVFX receivers. */
        const float saved_overlay = gls.u_block.bsp_tess_architecture[2];
        gls.u_block.bsp_tess_architecture[2] = 1.0f;
        gls.u_block_dirty = true;
        for (int i = 0; i < FACE_HASH_SIZE; i++) {
            for (const mface_t *face = faces_head[i]; face; face = face->next)
                GL_DrawFace(face, true, NULL);
        }

        const int silhouette_count = Q2PX_BspTess_SilhouetteRingCount();
        for (int i = 0; i < silhouette_count; i++) {
            const mface_t *face = Q2PX_BspTess_SilhouetteRingFace(i);
            if (face)
                GL_DrawFace(face, true, NULL);
        }
        GL_Flush3D();
        gls.u_block.bsp_tess_architecture[2] = saved_overlay;
        gls.u_block_dirty = true;
    }

    for (int i = 0; i < FACE_HASH_SIZE; i++)
        faces_head[i] = NULL;
}

/* A reflected sky evaluates its own clouds instead of sampling the forward
 * camera's cached sky. Texture hash order can otherwise shade that expensive
 * sky behind walls which have not written depth yet. Keep opaque ordering and
 * all material/tessellation passes intact, then draw the same sky faces against
 * their completed depth. No extra geometry or lower-quality sky is introduced. */
void GL_DrawSolidFacesSkyLast(void)
{
    mface_t *sky = NULL;
    mface_t **tail = &sky;
    for (int i = 0; i < FACE_HASH_SIZE; i++) {
        mface_t **link = &faces_head[i];
        while (*link) {
            mface_t *face = *link;
            if (face->drawflags & SURF_SKY) {
                *link = face->next;
                face->next = NULL;
                *tail = face;
                tail = &face->next;
            } else {
                link = &face->next;
            }
        }
    }
    GL_DrawSolidFaces();
    GL_Flush3D();
    R_AvfxLiquidPlanar_CostMark("world-opaque");
    bool ebo_unbound = false;
    for (const mface_t *face = sky; face; face = face->next)
        GL_DrawFace(face, false, &ebo_unbound);
    GL_FlushBspBatch(&ebo_unbound);
    R_AvfxLiquidPlanar_CostMark("world-sky-faces");
}

void GL_DrawAlphaFaces(void)
{
    if (!faces_alpha)
        return;

    glr.ent = NULL;

    GL_BindArrays(VA_3D);

    bool ebo_unbound = false;
    for (const mface_t *face = faces_alpha; face; face = face->next) {
        if (glr.ent != face->entity) {
            glr.ent = face->entity;
            GL_FlushBspBatch(&ebo_unbound);
            GL_SetEntityAxis();
            GL_RotateForEntity();
            ebo_unbound = false;
        }
        GL_DrawFace(face, false, &ebo_unbound);
    }

    faces_alpha = NULL;

    GL_FlushBspBatch(&ebo_unbound);
}

void GL_AddSolidFace(mface_t *face)
{
    /* TZ 2026-06-26 (phase 2) — record opaque (q2dm1-class) water faces for the
     * deferred water model-reflection pass.  No-op unless that feature is armed. */
    R_AvfxWaterReflectAddFace(face);
    // preserve front-to-back ordering
    face->next = NULL;
    *faces_next[face->hash] = face;
    faces_next[face->hash] = &face->next;
}

void GL_AddSolidFaceReplay(mface_t *face)
{
    if (!face)
        return;
    face->next = NULL;
    *faces_next[face->hash] = face;
    faces_next[face->hash] = &face->next;
}

void GL_AddAlphaFace(mface_t *face)
{
    /* TZ 2026-06-26 (phase 2) — record transparent (base1-class) water faces for
     * the deferred water model-reflection pass.  No-op unless that feature is
     * armed. */
    R_AvfxWaterReflectAddFace(face);
    // draw back-to-front
    face->entity = glr.ent;
    if (face && (face->statebits & GLS_AVFX_WATER_REALISTIC))
        glr.avfx_water_depth_alpha_queued = true;
    face->next = faces_alpha;
    faces_alpha = face;
}

/*
 * Bugs/91 #5/#6 — alpha-chain isolation for a NESTED world walk.
 *
 * The alpha chain is threaded through mface_t::next, i.e. through the BSP's own
 * face objects, and GL_AddAlphaFace prepends to it.  GL_DrawWorld collects the
 * forward frame's chain but GL_DrawAlphaFaces only consumes it much later (after
 * the entity passes).  Any nested world walk in between (the mirror-surface
 * reflected capture) re-adds faces that are ALREADY in that chain, and a re-add
 * writes face->next = <current head> — which makes the chain CYCLIC:
 *
 *      before:  H -> A -> B -> NULL          (H is the head)
 *      re-add A:  A->next = H, head = A  =>  A -> H -> A -> ...
 *
 * GL_DrawAlphaFaces then loops forever, submitting draws until the driver dies:
 * the PO's black-screen hang and the nvoglv64 fault are the same bug.  It only
 * fires on maps with TRANSPARENT world faces (cor_ffa_d), which is why q2dm1 —
 * whose water is opaque — looked green.
 *
 * Push snapshots the chain in order and hands the nested walk an empty one; Pop
 * discards whatever the nested walk collected and re-links the outer chain
 * exactly as it was, undoing any next/entity clobber.
 */
typedef struct { mface_t *face; entity_t *entity; } alpha_scope_entry_t;
static alpha_scope_entry_t *alpha_scope;
static int alpha_scope_count;
static int alpha_scope_cap;

void GL_PushAlphaFaceScope(void)
{
    alpha_scope_count = 0;
    for (mface_t *f = faces_alpha; f; f = f->next) {
        if (alpha_scope_count == alpha_scope_cap) {
            alpha_scope_cap = alpha_scope_cap ? alpha_scope_cap * 2 : 256;
            alpha_scope = Z_Realloc(alpha_scope, sizeof(*alpha_scope) * alpha_scope_cap);
        }
        alpha_scope[alpha_scope_count].face = f;
        alpha_scope[alpha_scope_count].entity = f->entity;
        alpha_scope_count++;
    }
    faces_alpha = NULL;
}

void GL_PopAlphaFaceScope(void)
{
    for (int i = 0; i < alpha_scope_count; i++) {
        alpha_scope[i].face->next = (i + 1 < alpha_scope_count)
                                  ? alpha_scope[i + 1].face : NULL;
        alpha_scope[i].face->entity = alpha_scope[i].entity;
    }
    faces_alpha = alpha_scope_count ? alpha_scope[0].face : NULL;
    alpha_scope_count = 0;
}
