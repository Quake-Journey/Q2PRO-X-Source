/*
 * Q2PRO-X 1.5 AVFX Surface Materials — refresh (GPU) half.
 *
 * M1 slice = MOLD on eligible static-world walls/floors. This file currently owns
 * the client->refresh snapshot seam and the lifecycle state machine; the GPU
 * resources (face-metadata RGBA32F table, two uint32 sidecar VBOs, shared GLSL
 * evaluator, prewarm case 17) land in subsequent increments. Every path here is
 * gated on `requested`; cold OFF does zero work and constructs nothing.
 */
#include "gl.h"
#include "avfx_surface_materials.h"
#include "avfx_surface_snakes.h"
#include "common/q2prox_surface_topology.h"
#include "refresh/q2prox_bsp_tess.h"
#include "common/files.h"
#include "world_style.h"
#include <libavutil/sha.h>
#include <libavutil/mem.h>

/* Pass-local material sampler units (Codex §5): TMU 3 albedo/mask array, TMU 4
 * normal/height/roughness array, TMU 5 metadata 2D. 3/4 alias mesh-only skeletal
 * units (never co-bound with a BSP material draw).  SURFMAT_TMU_* live in gl.h so
 * the shader generator binds the same units. */

/* Q2SM v1 fixed geometry (must match tools/build_avfx_surface_material_assets.py). */
#define Q2SM_DIM         512
#define Q2SM_MOLD_LAYERS 8   /* 8 selectable Mold appearance profiles */
#define Q2SM_WW_LAYERS   6   /* 6 selectable Wall-runoff appearance profiles */
#define Q2SM_GREEN_LAYERS 6  /* 6 selectable Greenery growth profiles */
#define Q2SM_CRACK_LAYERS 6  /* 6 selectable Cracks damage profiles */
#define Q2SM_BRICK_LAYERS 6  /* 6 selectable Brick masonry profiles */
#define Q2SM_CRAWLER_LAYERS 9 /* material layers for public fixed values 2..10 */
#define Q2SM_COVERINGS_LAYERS 23 /* shared basis set: old 20 + metal 3 */

/* Shader specialization slots.  Declared with the other module-wide sizes so
 * the diagnostics near the top of the file can name the table capacity. */
#define SURFMAT_SLOT_COUNT 8
#define Q2SM_MIPS        10
#define Q2SM_HEADER      128

/* Gap-free classification threshold (TZ §5.2): N.z>=0.35 floor, |N.z|<0.35 wall,
 * N.z<=-0.35 inactive ceiling/underside. */
#define Q2PX_SURFMAT_FLOOR_MIN_NZ 0.35f

/* Face-metadata record size in RGBA32F texels.  A = normal.xyz + class,
 * B = group minZ / inverse height / seed / flags, C = the group's in-plane
 * extent (u_min, u_max, v_min, v_max) in the SAME basis the shader builds from
 * the metadata normal.  Keep the shader decoders in sync. */
#define SURFMAT_META_TEXELS 3

/* First texel of the appended Drawing page directory inside the same metadata
 * texture (one texel per record).  Published to the shader so the fragment can
 * address it without a second sampler. */
static int s_meta_dir_base;
static int s_meta_fx_base;
/* Two texels per face record, two per effect, and a bounded number of resident
 * effect records.  A document with more animated groups than this presents the
 * excess as static and says so — it never loses the paint. */
#define SURFMAT_DRAW_DIR_TEXELS 2
#define SURFMAT_DRAW_FX_TEXELS  2
#define SURFMAT_DRAW_FX_MAX     64

static r_avfx_surface_materials_t s_snapshot;   /* last complete published snapshot */
static bool                       s_have;
static r_surfmat_state_t          s_state = R_SURFMAT_OFF;
static const char                *s_fail_reason;
/* True only while replaying the existing analytic wildlife over the accepted
 * snow material.  It changes a LOCAL filtered draw state and one runtime UBO
 * lane; immutable BSP face state is never touched. */
static bool                       s_snow_top_pass;

/* Face-metadata table: (numfaces+1) records x 2 RGBA32F texels, nearest/clamp,
 * addressed by texelFetch. Rebuilt only for a new topology generation. */
static GLuint    s_meta_tex;
static int       s_meta_table_w;  /* metadata texture width in texels (shader decode) */
static bool      s_programs_linked;  /* diagnostic: exact production evaluator link result */
/* Base programs are prepared per World appearance state (index 0 off, 1 on):
 * the style bit is part of their key, and toggling it must reuse an already
 * linked program instead of compiling one on the render thread. */
static bool      s_programs_ready[2];   /* runtime draw gate; never owns immutable face bits */
static uint32_t  s_programs_ready_family_mask[2];
static bool      s_programs_ready_omit_crawlers[2];
static glStateBits_t s_programs_ready_state[2];
/* Surface Coverings is intentionally compiled as its own compact replay
 * program.  Keeping its readiness separate prevents the pathological ANGLE
 * evaluator from ever re-entering the already-large ordinary world program. */
static bool      s_coverings_program_ready;
static glStateBits_t s_coverings_program_ready_state;
/* ANGLE/D3D11 compiles the large analytic Crawlers evaluator pathologically
 * slowly when it shares one fragment program with the five substrate
 * families.  Keep a second readiness lane for the exact Crawler-only replay;
 * native WGL retains the accepted single-pass compositor byte-for-byte. */
static bool      s_crawlers_program_ready;
static glStateBits_t s_crawlers_program_ready_state;
/* Water, Mold and Greenery physically follow Coverings.  ANGLE cannot compile
 * Coverings inside the large universal evaluator in acceptable time, so these
 * three affine-colour families share one ordered top-composite lane. */
static bool      s_post_program_ready;
static uint32_t  s_post_program_ready_family_mask;
static glStateBits_t s_post_program_ready_state;
/* Pass-local only.  Callers see one deep draw interface; the shader resolver
 * sees either the ordinary analytic families or the dedicated Coverings mask. */
static bool      s_coverings_replay_pass;
static bool      s_post_replay_pass;
static bool      s_crawlers_replay_pass;
/* Direct ANGLE world safety phases.  They are owned by GL_DrawSolidFaces and
 * never overlap compact family replays or loading-time warm draws. */
static bool      s_egl_opaque_underlay_pass;
static bool      s_egl_material_overlay_pass;
/* True only inside the named loading-screen BSP material draw. */
static bool      s_program_warm_draw_active;
static bool      s_program_warm_draw_bloom;
static bool      s_program_warm_force_no_depth_mrt;
static bool      s_program_warm_base_overlay;
static bool      s_program_warm_force_alpha_overlay;
static uint32_t  s_program_warm_draw_mask;
static float     s_program_warm_saved_crawler_top;
static bool surfmat_programs_ready_for_(uint32_t requested_mask);
static bool surfmat_resources_ready_(void);
/* Monotonic within one renderer session.  It arms before world registration as
 * soon as a requested snapshot is published, so accepted wall/floor faces get
 * their immutable shader-eligibility bit on the FIRST statebit bake.  Live cvar
 * toggles never clear it; renderer shutdown/backend switch does. */
static bool      s_statebits_armed;
static int       s_meta_w, s_meta_h;
static uint32_t  s_meta_topo_gen;   /* topology generation the table was built for */

/* Authoritative O(1) eligibility/class table by bsp_face_index, filled ONLY from
 * accepted Q2PX_SurfaceTopology faces (0 inactive, 1 wall, 2 floor). The one owner
 * of "is this face eligible + which class" — WantsFace, the sidecar and the metadata
 * all read it, so a face id can never mean different things (Codex §6). */
static int8_t   *s_face_class;
static int       s_face_class_n;
static uint32_t  s_class_topo_gen;   /* topology generation the class table is for */
/* Conservative world AABBs indexed exactly like s_face_class.  They let the
 * draw seam route wholly distant faces through the original BSP shader instead
 * of paying the material program merely to discover sm_lod==0 per fragment. */
static vec3_t   *s_face_mins;
static vec3_t   *s_face_maxs;

/* Ensure the authoritative class table exists for `bsp` (topology-only, no GL — safe
 * to call from statebit recompute BEFORE the metadata texture is built). One owner of
 * per-face class; WantsFace / sidecar / metadata all consume it. */
static bool surfmat_ensure_class_(const bsp_t *bsp)
{
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return false;
    const q2px_surface_topology_t *topo =
        Q2PX_SurfaceTopology_Ensure(bsp, "avfx_surface_materials");
    if (!topo)
        return false;
    if (s_face_class && s_face_mins && s_face_maxs
        && s_class_topo_gen == topo->generation
        && s_face_class_n == bsp->numfaces)
        return true;                        /* current */
    int8_t *tbl = R_Mallocz((size_t)bsp->numfaces * sizeof(int8_t));   /* 0 = inactive */
    vec3_t *mins = R_Mallocz((size_t)bsp->numfaces * sizeof(*mins));
    vec3_t *maxs = R_Mallocz((size_t)bsp->numfaces * sizeof(*maxs));
    for (int i = 0; i < topo->num_faces; i++) {
        const q2px_topo_face_t *f = &topo->faces[i];
        int bfi = f->bsp_face_index;
        if (bfi < 0 || bfi >= bsp->numfaces)
            continue;
        float nz = f->normal[2];
        /* Class 3 is the CEILING.  It used to be 0 = inactive, which meant a
      * downward face never carried the evaluator at all and could not be
      * painted on.  Every accepted family tests for 1 or 2 explicitly, so a
      * ceiling stays invisible to all of them; only Drawing asks for it. */
        tbl[bfi] = (nz >= Q2PX_SURFMAT_FLOOR_MIN_NZ) ? 2       /* floor */
                 : (nz <= -Q2PX_SURFMAT_FLOOR_MIN_NZ) ? 3      /* ceiling */
                 : 1;                                          /* wall */
        VectorCopy(f->mins, mins[bfi]);
        VectorCopy(f->maxs, maxs[bfi]);
    }
    if (s_face_class)
        Z_Free(s_face_class);
    if (s_face_mins)
        Z_Free(s_face_mins);
    if (s_face_maxs)
        Z_Free(s_face_maxs);
    s_face_class = tbl;
    s_face_mins = mins;
    s_face_maxs = maxs;
    s_face_class_n = bsp->numfaces;
    s_class_topo_gen = topo->generation;
    return true;
}


static void surfmat_free_meta_(void)
{
    if (s_meta_tex) {
        qglDeleteTextures(1, &s_meta_tex);
        if (gls.texnums[SURFMAT_TMU_METADATA] == s_meta_tex)
            gls.texnums[SURFMAT_TMU_METADATA] = 0;   /* invalidate stale cache slot */
        s_meta_tex = 0;
    }
    if (s_face_class) {
        Z_Free(s_face_class);
        s_face_class = NULL;
    }
    if (s_face_mins) {
        Z_Free(s_face_mins);
        s_face_mins = NULL;
    }
    if (s_face_maxs) {
        Z_Free(s_face_maxs);
        s_face_maxs = NULL;
    }
    s_face_class_n = 0;
    s_class_topo_gen = 0;
    s_meta_w = s_meta_h = 0;
    s_meta_topo_gen = 0;
}

/* The fragment evaluator already performs the authoritative smooth per-pixel
 * distance fade.  This coarser CPU gate handles only the strict subset for
 * which the entire original face is farther away than that fade, plus a
 * conservative allowance for the largest supported generic/Brick relief.
 * Thus it cannot introduce a hard visual cut: any face touching the transition
 * band retains the accepted evaluator and its continuous sm_lod. */
glStateBits_t R_AvfxSurfaceMaterials_FilterFaceDrawState(
    glStateBits_t state, const mface_t *surf, const vec3_t vieworg)
{
    if (!(state & GLS_AVFX_SURFACE_MATERIALS) || !surf || !s_have
        || !s_snapshot.requested || s_snapshot.debug != 0
        || !s_face_mins || !s_face_maxs || s_face_class_n <= 0)
        return state;

    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces != s_face_class_n)
        return state;

    /* Some auxiliary renderer paths own synthetic mface_t objects.  Compare
     * byte addresses first and fail open unless this is a real BSP array member. */
    uintptr_t p = (uintptr_t)surf;
    uintptr_t first = (uintptr_t)bsp->faces;
    uintptr_t last = first + (size_t)bsp->numfaces * sizeof(*bsp->faces);
    if (p < first || p >= last || (p - first) % sizeof(*bsp->faces) != 0)
        return state;
    int bfi = (int)((p - first) / sizeof(*bsp->faces));
    if (bfi < 0 || bfi >= s_face_class_n || s_face_class[bfi] == 0)
        return state;

    float d2 = 0.0f;
    for (int axis = 0; axis < 3; axis++) {
        float d = 0.0f;
        if (vieworg[axis] < s_face_mins[bfi][axis])
            d = s_face_mins[bfi][axis] - vieworg[axis];
        else if (vieworg[axis] > s_face_maxs[bfi][axis])
            d = vieworg[axis] - s_face_maxs[bfi][axis];
        d2 += d * d;
    }

    /* Pay a relief allowance only when displaced geometry is actually active.
     * Flat Mold/Water/Greenery must not inherit a permanent 128-wu dead zone
     * from disabled tessellation/Brick features. */
    float relief_allowance = 0.0f;
    if (Q2PX_BspTess_FrameEffective()) {
        if (Q2PX_BspTess_ArchitectureEnabled())
            relief_allowance += Q2PX_BspTess_Radius();
        if (R_AvfxSurfaceMaterials_BrickGeometryRequested())
            relief_allowance += 128.0f;
    }
    /* Performance/Balanced already reach zero before the nominal outer edge;
     * remove whole faces at that matching radius so LOD changes the submitted
     * material draw list, not just fragment colour.  High/Ultra keep the full
     * accepted extent.  The AABB distance test remains conservative: a face
     * crossing the radius stays on the material program. */
    float lod_draw_scale = s_snapshot.quality == 1 ? 0.86f : 1.0f;
    /* Wildlife's route-level work fade reaches exact zero at 45% of the
     * configured distance.  When Wildlife is the sole requested family, keep
     * the whole expensive Surface program off faces wholly beyond that same
     * radius.  Multi-family compositions retain their own full-distance
     * contract; this optimization must never shorten another accepted layer. */
    if (s_snapshot.requested_family_mask == SURFMAT_FAMILY_CRAWLERS)
        lod_draw_scale = 0.45f;
    float cutoff = max(s_snapshot.distance * lod_draw_scale, 256.0f)
                 + relief_allowance;
    if (d2 > cutoff * cutoff)
        state &= ~GLS_AVFX_SURFACE_MATERIALS;
    return state;
}

/* Build the RGBA32F face-metadata table from the immutable topology. Returns true
 * on success (a complete new GL texture published atomically); on failure the prior
 * table / original BSP material stays active. Loading-time only (no frame calls). */
static bool surfmat_build_meta_(const bsp_t *bsp)
{
    if (!surfmat_ensure_class_(bsp)) { s_fail_reason = "no topology"; return false; }
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    if (!topo) { s_fail_reason = "no topology"; return false; }
    if (s_meta_tex && s_meta_topo_gen == topo->generation)
        return true;                        /* already current */

    int numfaces = bsp->numfaces;
    /* checked arithmetic against the queried max texture size.
     * THREE texels per record since M6: the third carries the connected
     * coplanar group's extent PROJECTED INTO THE SURFACE BASIS, which is what
     * lets a crawler turn around at the edge of a wall instead of walking off
     * it and being clipped in half by the face boundary.
     *
     * Drawing appends ONE more texel per record AFTER that block — the sparse
     * page directory.  Appending instead of widening the stride keeps both
     * accepted decoders (the fragment evaluator and the tessellation height
     * evaluator) byte-for-byte unchanged, and costs no second sampler unit,
     * which matters because the ruling forbids a new global TMU. */
    long long records = (long long)numfaces + 1;
    /* TWO directory texels per record since the animated bundle: the second
     * carries the auxiliary page base and which effect owns the face.  The
     * bounded effect table follows the directory, so animation costs no second
     * sampler unit and no change to either accepted decoder. */
    long long texels  = records * SURFMAT_META_TEXELS
                      + records * SURFMAT_DRAW_DIR_TEXELS
                      + SURFMAT_DRAW_FX_MAX * SURFMAT_DRAW_FX_TEXELS;
    int maxsz = gl_config.max_texture_size > 0 ? gl_config.max_texture_size : 2048;
    if (records < 1 || texels > (long long)maxsz * maxsz) {
        s_fail_reason = "metadata table exceeds max texture size";
        return false;
    }
    int table_w = (int)(texels < maxsz ? texels : maxsz);
    if (table_w < 1) table_w = 1;
    int table_h = (int)((texels + table_w - 1) / table_w);
    s_meta_table_w = table_w;   /* shader linear texelFetch decode width */

    size_t floats = (size_t)table_w * (size_t)table_h * 4u;
    float *data = R_Mallocz(floats * sizeof(float));   /* zero = all-inactive */

    /* The Drawing directory starts right after the accepted records and is
     * initialised to "unpainted" (-1), so a face with no drawing costs one
     * texel fetch and an early out — never a page lookup or an atlas sample. */
    s_meta_dir_base = (int)(records * SURFMAT_META_TEXELS);
    s_meta_fx_base  = (int)(s_meta_dir_base + records * SURFMAT_DRAW_DIR_TEXELS);
    for (long long r = 0; r < records; r++) {
        float *t = data + (size_t)(s_meta_dir_base
                                   + r * SURFMAT_DRAW_DIR_TEXELS) * 4u;
        t[0] = -1.0f;                      /* unpainted */
        t[4] = -1.0f;                      /* no animated bundle */
        t[5] = -1.0f;                      /* no effect */
    }

    for (int i = 0; i < topo->num_faces; i++) {
        const q2px_topo_face_t *f = &topo->faces[i];
        int bfi = f->bsp_face_index;
        if (bfi < 0 || bfi >= numfaces || bfi >= s_face_class_n)
            continue;                       /* validated membership before index use */
        int cls = s_face_class[bfi];        /* authoritative accepted-topology class */
        if (cls == 0)
            continue;                       /* ineligible: sentinel-zero record */
        long long rec = (long long)bfi + 1;
        float gmin = f->mins[2], gmax = f->maxs[2];
        if (f->group >= 0 && f->group < topo->num_groups) {
            gmin = topo->groups[f->group].mins[2];
            gmax = topo->groups[f->group].maxs[2];
        }
        float inv_h = (cls == 1)
                    ? 1.0f / ((gmax - gmin) > 1e-6f ? (gmax - gmin) : 1e-6f) : 0.0f;
        uint32_t seed = ((uint32_t)(f->group + 1) * 2654435761u) & 0x00FFFFFFu;
        float *A = data + (size_t)(rec * SURFMAT_META_TEXELS + 0) * 4u;   /* normal.xyz, class */
        float *B = data + (size_t)(rec * SURFMAT_META_TEXELS + 1) * 4u;   /* group minZ, inv height, seed, flags */
        float *C = data + (size_t)(rec * SURFMAT_META_TEXELS + 2) * 4u;   /* in-plane group extent */
        A[0] = f->normal[0]; A[1] = f->normal[1]; A[2] = f->normal[2]; A[3] = (float)cls;
        /* B.w was a reserved zero.  It now carries the face's effective PLANE
         * DISTANCE, which Drawing needs to project a possibly displaced world
         * position back onto the original BSP plane: an anchor must mean the
         * same point whether the surface is flat or hardware-tessellated, and
         * whether it is seen directly or through a reflection.  No accepted
         * family reads this lane, so the change is pixel-neutral for them. */
        B[0] = gmin; B[1] = inv_h; B[2] = (float)seed; B[3] = f->dist;

        /* Texel C: the connected coplanar group's extent projected onto the SAME
         * (h, v) surface basis the shader derives from this normal.  Built by
         * projecting the eight corners of the group's world AABB, which is exact
         * for the axis-aligned brush faces that dominate Quake 2 geometry and
         * conservative (never smaller than the real polygon) for slanted ones.
         * A route is confined to this rectangle, so a crawler turns around at a
         * wall edge instead of walking off it and being cut in half. */
        const float *n = f->normal;
        float refv[3] = { 0.0f, 0.0f, 1.0f };
        if (!(fabsf(n[2]) < 0.90f)) { refv[0] = 1.0f; refv[1] = 0.0f; refv[2] = 0.0f; }
        float dotrn = refv[0] * n[0] + refv[1] * n[1] + refv[2] * n[2];
        float vax[3] = { refv[0] - n[0] * dotrn, refv[1] - n[1] * dotrn, refv[2] - n[2] * dotrn };
        float vlen = sqrtf(vax[0] * vax[0] + vax[1] * vax[1] + vax[2] * vax[2]);
        if (vlen > 1e-6f) { vax[0] /= vlen; vax[1] /= vlen; vax[2] /= vlen; }
        float hax[3] = { n[1] * vax[2] - n[2] * vax[1],
                         n[2] * vax[0] - n[0] * vax[2],
                         n[0] * vax[1] - n[1] * vax[0] };
        const float *bmin = f->mins, *bmax = f->maxs;
        if (f->group >= 0 && f->group < topo->num_groups) {
            bmin = topo->groups[f->group].mins;
            bmax = topo->groups[f->group].maxs;
        }
        float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
        for (int corner = 0; corner < 8; corner++) {
            float p[3] = { (corner & 1) ? bmax[0] : bmin[0],
                           (corner & 2) ? bmax[1] : bmin[1],
                           (corner & 4) ? bmax[2] : bmin[2] };
            float pu = p[0] * hax[0] + p[1] * hax[1] + p[2] * hax[2];
            float pv = p[0] * vax[0] + p[1] * vax[1] + p[2] * vax[2];
            if (pu < umin) umin = pu;
            if (pu > umax) umax = pu;
            if (pv < vmin) vmin = pv;
            if (pv > vmax) vmax = pv;
        }
        C[0] = umin; C[1] = umax; C[2] = vmin; C[3] = vmax;
    }

    GLuint tex = 0;
    qglGenTextures(1, &tex);
    /* Build on the FINAL owned unit (TMU 5) with the tracked cache, so the loading
     * seam leaves gls.texnums[] truthful — no temporary TMU-0 owner to restore. */
    GL_ForceTexture(SURFMAT_TMU_METADATA, tex);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, table_w, table_h, 0,
                  GL_RGBA, GL_FLOAT, data);
    Z_Free(data);

    /* atomic publish: free the previous generation only after the new one exists */
    if (s_meta_tex)
        qglDeleteTextures(1, &s_meta_tex);
    s_meta_tex = tex;
    s_meta_w = table_w;
    s_meta_h = table_h;
    s_meta_topo_gen = topo->generation;     /* class table already published by ensure */
    s_fail_reason = NULL;
    return true;
}

/* ==================================================================== */
/* Drawing — derived page atlas and directory                           */
/* ==================================================================== */

static GLuint   s_draw_atlas;           /* GL_TEXTURE_2D_ARRAY, RGBA8, premultiplied */
static int      s_draw_layers;
static uint32_t s_draw_revision;        /* revision currently resident on the GPU */
static uint32_t s_draw_preview_seq;     /* in-flight preview generation resident */
static uint32_t s_draw_layout_key;      /* face-record layout the atlas was built for */
static bool     s_draw_have;            /* a complete generation is resident */

/* The client's published generation for THIS frame.  The client publishes in
 * its frame function, the renderer consumes it inside the same R_RenderFrame,
 * and the client only frees/rebuilds on its next frame — so the pointer is
 * valid for exactly the window in which it is read.  Nothing is cached across
 * frames, so a stale pointer cannot survive. */
static r_avfx_drawing_pages_t s_draw_pending;
/* Latched once per 3D frame, before the world draw and before any reflection
 * capture, so every receiver in the frame animates from ONE time. */
static float s_draw_anim_time;
/* What the last FULL atlas upload cost, in microseconds, and how many layers
 * it moved.  A drawing that takes seconds to become resident is a freeze, and
 * a freeze has to be measurable before it can be argued about. */
static unsigned s_draw_upload_us;
static int      s_draw_upload_layers;
static int   s_draw_fx_resident;
static bool                   s_draw_pending_valid;

void R_AvfxSurfaceDrawing_Publish(const r_avfx_drawing_pages_t *pages)
{
    if (!pages || !pages->faces || !pages->pixels || pages->num_layers <= 0) {
        memset(&s_draw_pending, 0, sizeof(s_draw_pending));
        s_draw_pending_valid = false;
        return;
    }
    s_draw_pending = *pages;
    s_draw_pending_valid = true;
}

static void surfmat_drawing_free_(void)
{
    if (s_draw_atlas) {
        qglDeleteTextures(1, &s_draw_atlas);
        if (gls.texnum_arrays[SURFMAT_TMU_DRAWING_WORLD] == s_draw_atlas)
            gls.texnum_arrays[SURFMAT_TMU_DRAWING_WORLD] = 0;
        if (gls.texnum_arrays[SURFMAT_TMU_DRAWING_MIRROR] == s_draw_atlas)
            gls.texnum_arrays[SURFMAT_TMU_DRAWING_MIRROR] = 0;
        s_draw_atlas = 0;
    }
    s_draw_layers = 0;
    s_draw_revision = 0;
    s_draw_preview_seq = 0;
    s_draw_layout_key = 0;
    s_draw_have = false;
}

/* Box-filter one mip level of PREMULTIPLIED RGBA.  Premultiplied is exactly why
 * this is a plain average: a straight-alpha average would drag colour out of
 * transparent texels and halo every stroke edge at distance. */
static void surfmat_draw_downsample_(const uint8_t *src, int sdim,
                                     uint8_t *dst, int ddim, int layers)
{
    for (int l = 0; l < layers; l++) {
        const uint8_t *s = src + (size_t)l * sdim * sdim * 4;
        uint8_t *d = dst + (size_t)l * ddim * ddim * 4;
        for (int y = 0; y < ddim; y++) {
            for (int x = 0; x < ddim; x++) {
                int sx = x * 2, sy = y * 2;
                for (int c = 0; c < 4; c++) {
                    int a = s[((size_t)(sy)     * sdim + sx)     * 4 + c];
                    int b = s[((size_t)(sy)     * sdim + sx + 1) * 4 + c];
                    int e = s[((size_t)(sy + 1) * sdim + sx)     * 4 + c];
                    int f = s[((size_t)(sy + 1) * sdim + sx + 1) * 4 + c];
                    d[((size_t)y * ddim + x) * 4 + c] = (uint8_t)((a + b + e + f + 2) / 4);
                }
            }
        }
    }
}

/* Refresh ONE atlas layer in place: level 0 from the published pixels plus its
 * CPU-built mip pyramid.  This is what makes the LIVE stroke preview cheap:
 * while the page layout is unchanged, only the layers the brush touched are
 * re-uploaded - never a new texture object, never the whole atlas. */
static void surfmat_draw_refresh_layer_(const r_avfx_drawing_pages_t *p, int layer)
{
    static uint8_t s_mipa[(Q2DR_PAGE_DIM / 2) * (Q2DR_PAGE_DIM / 2) * 4];
    static uint8_t s_mipb[(Q2DR_PAGE_DIM / 4) * (Q2DR_PAGE_DIM / 4) * 4];

    if (layer < 0 || layer >= p->num_layers)
        return;
    const uint8_t *src = p->pixels + (size_t)layer * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM * 4;
    qglTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer,
                     Q2DR_PAGE_DIM, Q2DR_PAGE_DIM, 1,
                     GL_RGBA, GL_UNSIGNED_BYTE, src);
    int dim = Q2DR_PAGE_DIM, level = 0;
    const uint8_t *cur = src;
    uint8_t *a = s_mipa, *b = s_mipb;
    while (dim > 1) {
        int ndim = dim / 2;
        surfmat_draw_downsample_(cur, dim, a, ndim, 1);
        level++;
        qglTexSubImage3D(GL_TEXTURE_2D_ARRAY, level, 0, 0, layer,
                         ndim, ndim, 1, GL_RGBA, GL_UNSIGNED_BYTE, a);
        cur = a;
        { uint8_t *t = a; a = b; b = t; }
        dim = ndim;
    }
}

/* Build the complete atlas + directory for a new revision, then swap.  A
 * receiver sees either the previous complete revision or the new complete one;
 * the directory is never updated before its pages exist. */
/* Write `count` metadata texels starting at a LINEAR texel index.
 *
 * The first row of a span is shared with whatever precedes it, so it is
 * written as a partial segment; only the following rows may be written full
 * width.  Uploading whole rows from x = 0 once overwrote every accepted face
 * record and exploded the world (2026-08-04), which is why this is a helper
 * and not open-coded a second time. */
static void surfmat_meta_write_span_(int base, int count, const float *src)
{
    if (!s_meta_tex || s_meta_table_w <= 0 || count <= 0 || !src)
        return;

    GL_ForceTexture(SURFMAT_TMU_METADATA, s_meta_tex);

    int x0 = base % s_meta_table_w;
    int y0 = base / s_meta_table_w;
    int first = s_meta_table_w - x0;
    if (first > count)
        first = count;
    qglTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, first, 1,
                     GL_RGBA, GL_FLOAT, src);

    int remaining = count - first;
    if (remaining > 0) {
        int rows = (remaining + s_meta_table_w - 1) / s_meta_table_w;
        size_t texels = (size_t)rows * (size_t)s_meta_table_w;
        float *tail = R_Mallocz(texels * 4u * sizeof(float));
        memcpy(tail, src + (size_t)first * 4u,
               (size_t)remaining * 4u * sizeof(float));
        qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0 + 1, s_meta_table_w, rows,
                         GL_RGBA, GL_FLOAT, tail);
        Z_Free(tail);
    }
}

static void surfmat_drawing_upload_(void)
{
    const r_avfx_drawing_pages_t *p = &s_draw_pending;

    if (!s_meta_tex || s_meta_dir_base <= 0)
        return;                          /* no metadata generation to append to */

    /* LIVE PREVIEW fast path: same layout, same layer count, a bounded dirty
     * list - update those layers in the EXISTING texture and return.  The
     * directory is untouched because the layout did not move. */
    if (s_draw_have && s_draw_atlas
        && p->layout_key == s_draw_layout_key
        && p->num_layers == s_draw_layers
        && p->num_dirty >= 0 && p->dirty) {
        GL_ForceTextureArray(SURFMAT_TMU_DRAWING_WORLD, s_draw_atlas);
        for (int i = 0; i < p->num_dirty; i++)
            surfmat_draw_refresh_layer_(p, p->dirty[i]);
        s_draw_revision = p->revision;
        s_draw_preview_seq = p->preview_seq;
        return;
    }
    uint64_t up_t0 = Sys_Microseconds();
    if (p->num_layers > gl_config.max_array_texture_layers
        && gl_config.max_array_texture_layers > 0) {
        s_fail_reason = "drawing pages exceed the array-texture layer limit";
        return;                          /* fail closed: Drawing only, world intact */
    }

    GLuint tex = 0;
    qglGenTextures(1, &tex);
    GL_ForceTextureArray(SURFMAT_TMU_DRAWING_WORLD, tex);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    /* Complete CPU mip chain — no per-frame qglGenerateMipmap on a dynamic
     * document resource. */
    int dim = Q2DR_PAGE_DIM, level = 0;
    const uint8_t *cur = p->pixels;
    uint8_t *scratch = NULL, *prev_owned = NULL;
    while (dim >= 1) {
        qglTexImage3D(GL_TEXTURE_2D_ARRAY, level, GL_RGBA8, dim, dim,
                      p->num_layers, 0, GL_RGBA, GL_UNSIGNED_BYTE, cur);
        if (dim == 1)
            break;
        int ndim = dim / 2;
        scratch = R_Malloc((size_t)ndim * ndim * 4 * (size_t)p->num_layers);
        surfmat_draw_downsample_(cur, dim, scratch, ndim, p->num_layers);
        if (prev_owned)
            Z_Free(prev_owned);
        prev_owned = scratch;
        cur = scratch;
        dim = ndim;
        level++;
    }
    if (prev_owned)
        Z_Free(prev_owned);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BASE_LEVEL, 0);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, level);

    /* Directory rows go up only AFTER every page exists, so no frame can read a
     * record that points at a page which is not there yet.
     *
     * The upload covers EXACTLY the directory span and nothing else.  The
     * directory starts mid-row (base = 3 * records is not row-aligned), so the
     * first row of the span is SHARED with the tail of the accepted face
     * records.  The first version of this code uploaded whole rows from x = 0
     * and therefore overwrote every accepted metadata record on maps whose
     * table fits one row — normals, classes and plane distances all became
     * -1/0, the tessellation evaluator displaced by garbage and the whole world
     * exploded the moment the first drawing was published.  A partial first
     * segment plus full FOLLOWING rows (which contain only directory texels and
     * trailing padding) can never touch an accepted record. */
    int base = s_meta_dir_base;
    int count = (s_meta_table_w > 0) ? (p->num_faces + 1) : 0;
    if (count > 0) {
        /* One contiguous CPU image of the directory: record 0 is the sentinel,
         * record f+1 belongs to BSP face f; every texel defaults to unpainted. */
        count *= SURFMAT_DRAW_DIR_TEXELS;
        float *dirbuf = R_Mallocz((size_t)count * 4u * sizeof(float));
        for (int i = 0; i < count; i += SURFMAT_DRAW_DIR_TEXELS) {
            dirbuf[(size_t)i * 4 + 0] = -1.0f;          /* unpainted */
            dirbuf[(size_t)(i + 1) * 4 + 0] = -1.0f;    /* no bundle */
            dirbuf[(size_t)(i + 1) * 4 + 1] = -1.0f;    /* no effect */
        }
        for (int f = 0; f < p->num_faces; f++) {
            const r_avfx_drawing_face_t *rec = &p->faces[f];
            if (rec->base_layer < 0)
                continue;
            float *t = dirbuf + (size_t)(f + 1) * SURFMAT_DRAW_DIR_TEXELS * 4u;
            t[0] = (float)rec->base_layer;
            t[1] = (float)rec->tiles_u + (float)rec->tiles_v * 1024.0f;
            t[2] = (float)rec->origin_u;
            t[3] = (float)rec->origin_v;
            /* The bundle is only announced when its effect record is actually
             * resident: a face pointing at an effect the table cannot hold
             * would animate with whatever happened to be in that texel. */
            if (rec->aux_layer >= 0 && rec->effect_index >= 0
                && rec->effect_index < SURFMAT_DRAW_FX_MAX
                && rec->effect_index < p->num_effects) {
                t[4] = (float)rec->aux_layer;
                t[5] = (float)rec->effect_index;
                /* The SURFACE grid this face's animated block belongs to: its
                 * extent, and where this face's own block sits inside it.  The
                 * offset is what lets the shader recover the shared origin
                 * without a second directory. */
                t[6] = (float)(rec->origin_u - rec->aux_origin_u)
                     + (float)(rec->origin_v - rec->aux_origin_v) * 1024.0f;
                t[7] = (float)rec->aux_tiles_u
                     + (float)rec->aux_tiles_v * 1024.0f;
            }
        }

        GL_ForceTexture(SURFMAT_TMU_METADATA, s_meta_tex);

        int dir_x0 = base % s_meta_table_w;      /* NEVER rounded down to 0 */
        int dir_y0 = base / s_meta_table_w;
        int first  = s_meta_table_w - dir_x0;
        if (first > count)
            first = count;
        qglTexSubImage2D(GL_TEXTURE_2D, 0, dir_x0, dir_y0, first, 1,
                         GL_RGBA, GL_FLOAT, dirbuf);

        int remaining = count - first;
        if (remaining > 0) {
            /* Rows after the first contain only directory texels and trailing
             * padding, so full-width writes are safe there.  Pad the tail of
             * the last row with the same unpainted default. */
            int rows2 = (remaining + s_meta_table_w - 1) / s_meta_table_w;
            size_t texels2 = (size_t)rows2 * (size_t)s_meta_table_w;
            float *tail = R_Mallocz(texels2 * 4u * sizeof(float));
            for (size_t i = 0; i < texels2; i++)
                tail[i * 4 + 0] = -1.0f;
            memcpy(tail, dirbuf + (size_t)first * 4u,
                   (size_t)remaining * 4u * sizeof(float));
            qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, dir_y0 + 1,
                             s_meta_table_w, rows2,
                             GL_RGBA, GL_FLOAT, tail);
            Z_Free(tail);
        }
        /* The effect table sits after the directory in the same texture, so a
         * frame can never read parameters from one revision and pixels from
         * another.
         *
         * It is written AFTER the directory tail on purpose: that tail write is
         * full width, so it clears everything past the last directory texel in
         * its rows — which is exactly where this table lives.  Writing the
         * table first left every effect record zeroed, the flags read 0, and
         * the ink presented perfectly static while every CPU-side number said
         * animation was resident. */
        if (s_meta_fx_base > 0 && p->num_effects > 0 && p->effects) {
            int nfx = p->num_effects;
            if (nfx > SURFMAT_DRAW_FX_MAX) {
                nfx = SURFMAT_DRAW_FX_MAX;
                s_fail_reason = "more animated groups than the resident effect "
                                "table holds; the rest present static";
            }
            int fxt = nfx * SURFMAT_DRAW_FX_TEXELS;
            float *fxbuf = R_Mallocz((size_t)fxt * 4u * sizeof(float));
            for (int i = 0; i < nfx; i++) {
                const r_avfx_drawing_effect_t *e = &p->effects[i];
                float *t = fxbuf + (size_t)i * SURFMAT_DRAW_FX_TEXELS * 4u;
                t[0] = (float)e->flags;
                t[1] = e->blink_hz;
                t[2] = e->blink_depth;
                t[3] = e->deform_hz;
                t[4] = e->deform_wu;
                /* A stable fraction of a cycle, not the raw seed: the shader
                 * only ever needs a phase offset. */
                t[5] = (float)(e->phase_seed & 0xFFFFu) / 65536.0f;
            }
            surfmat_meta_write_span_(s_meta_fx_base, fxt, fxbuf);
            Z_Free(fxbuf);
        }

        Z_Free(dirbuf);
    }

    if (s_draw_atlas)
        qglDeleteTextures(1, &s_draw_atlas);
    s_draw_atlas = tex;
    s_draw_layers = p->num_layers;
    s_draw_revision = p->revision;
    s_draw_preview_seq = p->preview_seq;
    s_draw_layout_key = p->layout_key;
    s_draw_have = true;
    s_draw_upload_us = (unsigned)(Sys_Microseconds() - up_t0);
    s_draw_upload_layers = p->num_layers;
}

/* Once per 3D frame, before the world draw and before any reflection capture,
 * so every receiver in the frame reads ONE revision. */
void R_AvfxSurfaceDrawing_EnsureResources(void)
{
    if (!s_draw_pending_valid) {
        if (s_draw_have)
            surfmat_drawing_free_();     /* master off / no document: zero work */
        s_draw_anim_time = 0.0f;
        s_draw_fx_resident = 0;
        return;
    }
    /* LATCH the presentation clock here — once, before the world draw and
     * before any reflection capture.  A receiver that read the client's live
     * value instead would animate a frame ahead of the direct view. */
    s_draw_anim_time = s_draw_pending.anim_time;
    s_draw_fx_resident = s_draw_pending.num_effects < SURFMAT_DRAW_FX_MAX
                       ? s_draw_pending.num_effects : SURFMAT_DRAW_FX_MAX;
    /* "Already resident" has to be judged by what actually defines the pixels.
     *
     * The document REVISION does not move for a presentation change - turning
     * the animation preview on rebuilds the atlas with an extra animated page
     * per tagged tile, at the same revision - so a revision-only test kept the
     * old, smaller atlas resident forever: the client held 1621 pages, the GPU
     * held 845, and the ink drew from the base pages, perfectly static, until
     * the game was restarted (PO, 2026-08-05).
     *
     * The layout key is a hash over the face directory and the layer count,
     * which is exactly the thing that changes when the bundle appears. */
    if (s_draw_have && s_draw_revision == s_draw_pending.revision
        && s_draw_preview_seq == s_draw_pending.preview_seq
        && s_draw_layout_key == s_draw_pending.layout_key
        && s_draw_layers == s_draw_pending.num_layers)
        return;                          /* already resident */
    surfmat_drawing_upload_();
}

/* Renderer-side truth for the on-demand info command: how many pages are
 * resident and whether the material draw is actually ARMED.  A drawing that
 * exists on the CPU and never reaches a fragment is the failure this feature
 * is most exposed to, so it gets a direct read-out instead of a guess. */
int R_AvfxSurfaceDrawing_ResidentLayers(void)
{
    return s_draw_have ? s_draw_layers : 0;
}

/* What the ANIMATED path is actually presenting, straight from the renderer.
 * "The document has an effect group" and "a fragment can read its parameters"
 * are different claims, and only the second one puts pixels on screen. */
void R_AvfxSurfaceDrawing_AnimationInfo(int *effects, int *fx_base, float *now)
{
    if (effects) *effects = s_draw_fx_resident;
    if (fx_base) *fx_base = s_meta_fx_base;
    if (now)     *now     = s_draw_anim_time;
}

/* How many atlas layers this GPU can actually hold.  The client sizes its page
 * budget from this: building more pages than the array texture can take made
 * the upload fail closed, so the whole drawing was invisible while the CPU
 * kept rebuilding 46 MB of pages nobody would ever see (PO's q2dm3,
 * 2026-08-05). */
int R_AvfxSurfaceDrawing_MaxResidentLayers(void)
{
    return gl_config.max_array_texture_layers;
}

void R_AvfxSurfaceDrawing_UploadInfo(unsigned *us, int *layers)
{
    if (us)     *us     = s_draw_upload_us;
    if (layers) *layers = s_draw_upload_layers;
}

bool R_AvfxSurfaceMaterials_DrawArmed(void)
{
    return s_snapshot.requested
        && surfmat_programs_ready_for_(s_snapshot.requested_family_mask)
        && surfmat_resources_ready_();
}

uint32_t R_AvfxSurfaceDrawing_ResidentRevision(void)
{
    return s_draw_have ? s_draw_revision : 0u;
}

/* Ordinary-world face-id sidecar: one lazy immutable uint32 per final world
 * vertex, record = bsp_face_index+1 over VALIDATED firstvert/GL_FaceNumVerts
 * ranges; geo-round / out-of-range verts stay sentinel 0. Bound through
 * VertexAttribIPointer(GL_UNSIGNED_INT) at slot 4 only for the material draw
 * (later increment). Rebuilt at the world-upload tail so it stays aligned to
 * `gl_static.world.numverts` even when GL_RebuildLighting re-uploads. */
static GLuint s_sidecar_vbo;
static int    s_sidecar_nverts;

static void surfmat_free_sidecar_(void)
{
    if (s_sidecar_vbo) {
        GL_DeleteBuffers(1, &s_sidecar_vbo);
        s_sidecar_vbo = 0;
    }
    s_sidecar_nverts = 0;
}

static bool surfmat_build_sidecar_(const bsp_t *bsp)
{
    int nverts = gl_static.world.numverts;
    if (!bsp || !bsp->faces || nverts <= 0)
        return false;
    if (!surfmat_ensure_class_(bsp) || !s_face_class)
        return false;

    uint32_t *ids = R_Mallocz((size_t)nverts * sizeof(uint32_t));   /* 0 = sentinel */
    for (int i = 0; i < bsp->numfaces; i++) {
        if (i >= s_face_class_n || s_face_class[i] == 0)            /* accepted eligible only */
            continue;
        const mface_t *f = &bsp->faces[i];
        int fv = f->firstvert;
        int n  = GL_FaceNumVerts(f);
        if (fv < 0 || n < 3 || (long long)fv + n > nverts)          /* validated range */
            continue;
        uint32_t rec = (uint32_t)(i + 1);
        for (int v = 0; v < n; v++)
            ids[fv + v] = rec;
    }

    GLuint vbo = 0;
    qglGenBuffers(1, &vbo);
    GL_BindBuffer(GL_ARRAY_BUFFER, vbo);                            /* cache-safe */
    qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)nverts * sizeof(uint32_t),
                  ids, GL_STATIC_DRAW);
    /* Restore the known world VBO owner (not 0) so the loading seam ends with the
     * engine buffer cache + real GL state in agreement (Codex §10). */
    GL_BindBuffer(GL_ARRAY_BUFFER, gl_static.world.buffer);
    Z_Free(ids);

    surfmat_free_sidecar_();                                        /* free prior after new exists */
    s_sidecar_vbo = vbo;
    s_sidecar_nverts = nverts;
    return true;
}

/* Deep-module multi-family packer (TZ M2 §4.2).  All currently-resident valid
 * families are packed into ONE shared pair of GL_TEXTURE_2D_ARRAY objects; each
 * family owns a contiguous [layer_base, layer_base+layer_count) slice published
 * to the UBO.  There is NO second sampler pair or draw pass per family.  Loading-
 * time only (no frame calls); a family failure keeps the original BSP material and
 * never disturbs an already-valid family (family-local containment). */
static GLuint s_albedo_arr;    /* plane 0: sRGB albedo/tint + linear mask A (TMU 3)  */
static GLuint s_normal_arr;    /* plane 1: normalXY + height + roughness (TMU 4)     */
static bool   s_arrays_loaded;

/* Private family descriptor table — an INTERNAL seam, never a public registry. */
typedef struct {
    uint32_t    bit;      /* SURFMAT_FAMILY_* */
    const char *path;
    int         layers;   /* expected Q2SM layer count */
} surfmat_family_desc_t;

static const surfmat_family_desc_t s_family_desc[] = {
    { SURFMAT_FAMILY_MOLD,       "q2pro-x/avfx/surface_materials/mold_v1.avsm",       Q2SM_MOLD_LAYERS },
    { SURFMAT_FAMILY_WALL_WATER, "q2pro-x/avfx/surface_materials/wall_water_v1.avsm", Q2SM_WW_LAYERS   },
    { SURFMAT_FAMILY_GREENERY,   "q2pro-x/avfx/surface_materials/greenery_v1.avsm",   Q2SM_GREEN_LAYERS },
    { SURFMAT_FAMILY_CRACKS,     "q2pro-x/avfx/surface_materials/cracks_v1.avsm",     Q2SM_CRACK_LAYERS },
    { SURFMAT_FAMILY_BRICK,      "q2pro-x/avfx/surface_materials/brick_v1.avsm",      Q2SM_BRICK_LAYERS },
    { SURFMAT_FAMILY_CRAWLERS,   "q2pro-x/avfx/surface_materials/crawlers_v1.avsm",   Q2SM_CRAWLER_LAYERS },
    { SURFMAT_FAMILY_COVERINGS,  "q2pro-x/avfx/surface_materials/coverings_v1.avsm",  Q2SM_COVERINGS_LAYERS },
};
#define SURFMAT_NUM_FAMILIES ((int)(sizeof(s_family_desc) / sizeof(s_family_desc[0])))

static const char *surfmat_family_label_(uint32_t bit)
{
    switch (bit) {
    case SURFMAT_FAMILY_MOLD:       return "mold";
    case SURFMAT_FAMILY_WALL_WATER: return "wall water";
    case SURFMAT_FAMILY_GREENERY:   return "greenery";
    case SURFMAT_FAMILY_CRACKS:     return "cracks";
    case SURFMAT_FAMILY_BRICK:      return "brick";
    case SURFMAT_FAMILY_CRAWLERS:   return "crawlers (snakes)";
    case SURFMAT_FAMILY_COVERINGS:  return "surface coverings";
    default:                        return "unknown family";
    }
}

/* Monotonic residency within one renderer session: the resident set only GROWS
 * (a disabled family is NOT repacked/destroyed), and cleared only at Shutdown. */
static uint32_t s_resident_mask;

/* Q2PRO-X 2026-08-09 — bounded failure reporting.
 *
 * The loader fails CLOSED by design, which is correct, but it also meant a
 * missing asset produced no output at all: the 2026-08-07 beta shipped without
 * the packed arrays and the only symptom anyone could see was "the snakes are
 * gone".  The warning below is emitted once per distinct failure reason, never
 * per frame, and costs nothing while the layer is healthy. */
/* Last emitted family+reason+path tuple.  Comparing only the reason pointer
 * suppressed a second missing family that failed for the same "asset missing"
 * reason, and a successful recovery never re-armed a later recurrence. */
static char s_reported_failure[MAX_QPATH * 3];

static void surfmat_report_failure_(const char *family, const char *qpath)
{
    char key[sizeof(s_reported_failure)];

    if (!s_fail_reason)
        return;
    Q_snprintf(key, sizeof(key), "%s|%s|%s",
               family ? family : "a family", s_fail_reason,
               qpath ? qpath : "");
    if (!strcmp(s_reported_failure, key))
        return;
    Q_strlcpy(s_reported_failure, key, sizeof(s_reported_failure));
    Com_WPrintf("AVFX surface materials: %s unavailable — %s%s%s. "
                "The family stays inert; see avfx_surface_materials_info.\n",
                family ? family : "a family", s_fail_reason,
                qpath ? ": " : "", qpath ? qpath : "");
}
static int      s_total_layers;
static int      s_fam_layer_base[SURFMAT_NUM_FAMILIES] = { -1, -1, -1, -1, -1, -1, -1 };  /* -1 if not resident */
static int      s_fam_layer_count[SURFMAT_NUM_FAMILIES];

static bool surfmat_snake_material_ready_(void)
{
    return s_arrays_loaded && s_albedo_arr && s_normal_arr
        && s_fam_layer_base[5] >= 0
        && s_fam_layer_count[5] >= Q2SM_CRAWLER_LAYERS;
}

static void surfmat_free_arrays_(void)
{
    if (s_albedo_arr) {
        qglDeleteTextures(1, &s_albedo_arr);
        if (gls.texnum_arrays[SURFMAT_TMU_ALBEDO] == s_albedo_arr)
            gls.texnum_arrays[SURFMAT_TMU_ALBEDO] = 0;
        s_albedo_arr = 0;
    }
    if (s_normal_arr) {
        qglDeleteTextures(1, &s_normal_arr);
        if (gls.texnum_arrays[SURFMAT_TMU_NORMAL] == s_normal_arr)
            gls.texnum_arrays[SURFMAT_TMU_NORMAL] = 0;
        s_normal_arr = 0;
    }
    s_arrays_loaded = false;
}

static uint32_t rd_u32_(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Bytes of one family payload = 2 planes x layers x full mip pyramid. */
static size_t surfmat_family_payload_(int layers)
{
    size_t total = 0;
    for (int m = 0; m < Q2SM_MIPS; m++) {
        int d = Q2SM_DIM >> m; if (d < 1) d = 1;
        total += (size_t)2 * (size_t)layers * (size_t)d * (size_t)d * 4u;
    }
    return total;
}

/* First-layer byte pointer for (mip, plane) inside a family payload whose layers
 * are contiguous per (mip, plane) block. */
static const uint8_t *surfmat_family_mip_(const uint8_t *payload, int layers, int mip, int plane)
{
    size_t off = 0;
    for (int m = 0; m < mip; m++) {
        int d = Q2SM_DIM >> m; if (d < 1) d = 1;
        off += (size_t)2 * (size_t)layers * (size_t)d * (size_t)d * 4u;
    }
    int d = Q2SM_DIM >> mip; if (d < 1) d = 1;
    return payload + off + (size_t)plane * (size_t)layers * (size_t)d * (size_t)d * 4u;
}

/* Validate ONE family bundle fully before any GL object is created (TZ §9).
 * On success returns the payload pointer and hands the FS handle back in *file_out
 * (caller frees after upload); on failure returns NULL and sets s_fail_reason. */
static const uint8_t *surfmat_validate_family_(const surfmat_family_desc_t *d, void **file_out)
{
    *file_out = NULL;
    void *file = NULL;
    int len = FS_LoadFile(d->path, &file);
    if (len < 0 || !file) {
        s_fail_reason = "asset missing";
        surfmat_report_failure_(surfmat_family_label_(d->bit), d->path);
        return NULL;
    }

    const uint8_t *b = file;
    size_t payload = surfmat_family_payload_(d->layers);
    const char *why = NULL;
    if ((size_t)len != Q2SM_HEADER + payload)                    why = "asset size";
    else if (memcmp(b, "Q2SM", 4))                               why = "asset magic";
    else if (rd_u32_(b + 4) != 1 || rd_u32_(b + 8) != Q2SM_HEADER) why = "asset version/header";
    else if (rd_u32_(b + 12) != Q2SM_DIM || rd_u32_(b + 16) != Q2SM_DIM) why = "asset dims";
    else if (rd_u32_(b + 20) != (uint32_t)d->layers || rd_u32_(b + 24) != Q2SM_MIPS || rd_u32_(b + 28) != 2) why = "asset counts";
    else if (rd_u32_(b + 32) != 0)                              why = "asset flags";
    else if (rd_u32_(b + 36) != 1 || rd_u32_(b + 40) != 2)     why = "asset formats";
    else {
        uint64_t payload_bytes = 0;
        for (int i = 0; i < 8; i++)
            payload_bytes |= (uint64_t)b[44 + i] << (8 * i);
        bool reserved_ok = true;
        for (int i = 84; i < Q2SM_HEADER; i++)
            if (b[i]) { reserved_ok = false; break; }
        if (payload_bytes != payload)                          why = "asset payload_bytes";
        else if (!reserved_ok)                                 why = "asset reserved";
        else {
            struct AVSHA *sha = av_sha_alloc();
            if (!sha)                                          why = "sha alloc";
            else {
                uint8_t digest[32];
                av_sha_init(sha, 256);
                av_sha_update(sha, b + Q2SM_HEADER, (unsigned)payload);
                av_sha_final(sha, digest);
                av_free(sha);
                if (memcmp(digest, b + 52, 32))                why = "asset payload hash";
            }
        }
    }
    if (why) {
        s_fail_reason = why;
        surfmat_report_failure_(surfmat_family_label_(d->bit), d->path);
        FS_FreeFile(file);
        return NULL;
    }
    *file_out = file;
    return b + Q2SM_HEADER;
}

typedef struct {
    const uint8_t *payload;
    int            layers;
    int            fam_index;
} surfmat_loaded_family_t;

/* Upload one plane of the packed array: allocate total_layers per mip, then
 * glTexSubImage3D each family's contiguous slice at its base. */
static GLuint surfmat_upload_packed_(const surfmat_loaded_family_t *fams, int nf, int plane,
                                     GLenum internalfmt, glTmu_t tmu, int total_layers)
{
    GLuint tex = 0;
    qglGenTextures(1, &tex);
    GL_ForceTextureArray(tmu, tex);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if (gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY)
        qglTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY,
                         GL_SurfaceMaterialArrayAnisotropy());

    for (int m = 0; m < Q2SM_MIPS; m++) {
        int d = Q2SM_DIM >> m; if (d < 1) d = 1;
        qglTexImage3D(GL_TEXTURE_2D_ARRAY, m, internalfmt, d, d, total_layers, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        int base = 0;
        for (int f = 0; f < nf; f++) {
            const uint8_t *src = surfmat_family_mip_(fams[f].payload, fams[f].layers, m, plane);
            qglTexSubImage3D(GL_TEXTURE_2D_ARRAY, m, 0, 0, base, d, d, fams[f].layers,
                             GL_RGBA, GL_UNSIGNED_BYTE, src);
            base += fams[f].layers;
        }
    }
    return tex;
}

void R_AvfxSurfaceMaterials_UpdateTextureFiltering(void)
{
    if (!s_arrays_loaded)
        return;
    const GLfloat anisotropy = GL_SurfaceMaterialArrayAnisotropy();
    if (s_albedo_arr) {
        GL_ForceTextureArray(SURFMAT_TMU_ALBEDO, s_albedo_arr);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER,
                         GL_LINEAR_MIPMAP_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY)
            qglTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY,
                             anisotropy);
    }
    if (s_normal_arr) {
        GL_ForceTextureArray(SURFMAT_TMU_NORMAL, s_normal_arr);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER,
                         GL_LINEAR_MIPMAP_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY)
            qglTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY,
                             anisotropy);
    }
}

/* Build/extend the packed arrays so every requested family is resident (monotonic).
 * A NEW family that fails validation is simply not added (family-local); a resident
 * family that fails to reload aborts the swap and keeps the previous valid arrays.
 * Returns true if usable arrays exist afterward. */
static bool surfmat_pack_arrays_(uint32_t want_mask)
{
    uint32_t target = s_resident_mask | want_mask;
    if (s_arrays_loaded && target == s_resident_mask)
        return true;                         /* resident set already covers request */

    surfmat_loaded_family_t loaded[SURFMAT_NUM_FAMILIES];
    void   *files[SURFMAT_NUM_FAMILIES] = { 0 };
    int      nf = 0;
    uint32_t built_mask = 0;
    bool     resident_ok = true;
    for (int i = 0; i < SURFMAT_NUM_FAMILIES; i++) {
        if (!(target & s_family_desc[i].bit))
            continue;
        void *file = NULL;
        const uint8_t *payload = surfmat_validate_family_(&s_family_desc[i], &file);
        if (!payload) {
            if (s_resident_mask & s_family_desc[i].bit)
                resident_ok = false;         /* a resident family broke — do not swap */
            continue;                        /* NEW family failure -> just not added */
        }
        files[nf] = file;
        loaded[nf].payload = payload;
        loaded[nf].layers = s_family_desc[i].layers;
        loaded[nf].fam_index = i;
        built_mask |= s_family_desc[i].bit;
        nf++;
    }

    /* Keep the existing valid generation if a resident family failed, or if the
     * candidate adds nothing new beyond what is already packed. */
    if (!resident_ok || nf == 0 || (s_arrays_loaded && built_mask == s_resident_mask)) {
        for (int k = 0; k < nf; k++) FS_FreeFile(files[k]);
        return s_arrays_loaded;
    }

    int total = 0;
    for (int k = 0; k < nf; k++) total += loaded[k].layers;
    GLuint alb = surfmat_upload_packed_(loaded, nf, 0, GL_SRGB8_ALPHA8, SURFMAT_TMU_ALBEDO, total);
    GLuint nrm = surfmat_upload_packed_(loaded, nf, 1, GL_RGBA8, SURFMAT_TMU_NORMAL, total);
    for (int k = 0; k < nf; k++) FS_FreeFile(files[k]);

    surfmat_free_arrays_();                  /* free prior AFTER new exist (atomic swap) */
    s_albedo_arr = alb;
    s_normal_arr = nrm;
    s_arrays_loaded = true;
    for (int i = 0; i < SURFMAT_NUM_FAMILIES; i++) { s_fam_layer_base[i] = -1; s_fam_layer_count[i] = 0; }
    int base = 0;
    for (int k = 0; k < nf; k++) {
        s_fam_layer_base[loaded[k].fam_index] = base;
        s_fam_layer_count[loaded[k].fam_index] = loaded[k].layers;
        base += loaded[k].layers;
    }
    s_total_layers = total;
    s_resident_mask = built_mask;
    s_fail_reason = NULL;
    s_reported_failure[0] = 0;   /* a later post-recovery failure is new */
    return true;
}


/* ------------------------------------------------------------------------ */
/* Q2PRO-X 2026-08-09 — the diagnostic that was missing.                      */
/*                                                                            */
/* Until now `s_fail_reason` was set in six places and printed nowhere, and    */
/* the resident/requested masks were private, so a MISSING ASSET looked        */
/* exactly like a feature the user had switched off.  That silence is how a    */
/* packaging defect reached a live tester.                                     */
/* ------------------------------------------------------------------------ */
bool R_AvfxSurfaceMaterials_ObjectTextures(unsigned *albedo, unsigned *normal, int *base)
{
    if (!surfmat_pack_arrays_(SURFMAT_FAMILY_COVERINGS) || s_fam_layer_base[6] < 0)
        return false;
    *albedo=s_albedo_arr; *normal=s_normal_arr; *base=s_fam_layer_base[6];
    return true;
}

static void surfmat_mask_line_(const char *label, uint32_t mask)
{
    Com_Printf("  %-18s 0x%02X", label, mask);
    for (int i = 0; i < SURFMAT_NUM_FAMILIES; i++) {
        if (mask & s_family_desc[i].bit)
            Com_Printf(" %s", surfmat_family_label_(s_family_desc[i].bit));
    }
    Com_Printf("\n");
}

static int surfmat_eligible_face_count_(void)
{
    int count = 0;

    for (int i = 0; s_face_class && i < s_face_class_n; i++) {
        /* Classes 1/2 are the wall/floor lanes shared by all material
         * families.  Class 3 is the ceiling lane owned by Drawing and by
         * Surface Coverings. */
        if (s_face_class[i] == 1 || s_face_class[i] == 2)
            count++;
    }
    return count;
}

/* Surface Coverings chain diagnostic.
 *
 * Written because three separate fixes for "it only appears after a map
 * restart" each addressed one plausible link and the defect survived.  Every
 * line below is a COUNTER or a state read at the moment of the call, not a cvar
 * value: the point is to show which link of client -> snapshot -> residency ->
 * eligibility -> per-face state bit -> draw filter is actually broken, instead
 * of inferring it.  It costs nothing until the command is typed. */
static uint32_t s_cov_rebakes;          /* eligibility re-bakes performed */
static uint32_t s_cov_last_rebake_key;  /* the key that triggered the last one */
static uint32_t s_cov_publishes;        /* snapshots seen by the refresh half */
static uint32_t s_cov_prep_requests;    /* complete-readiness requests issued */
static bool surfmat_world_resources_ready_for_(uint32_t requested_mask);
/* A failed/missing resource must not reopen the loading screen every frame.
 * The latch is released after a complete generation, on disable, or when the
 * world/resource identity changes; an explicit gate toggle can still request a
 * retry through its changed callback. */
static bool        s_prep_request_latched;
static const bsp_t *s_prep_request_world;
static int         s_prep_request_nverts;
static uint32_t    s_prep_request_key;

void R_AvfxSurfaceCoverings_Info_f(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    int carry[4] = { 0, 0, 0, 0 };      /* by class: 0 none, 1 wall, 2 floor, 3 ceiling */
    int cls_total[4] = { 0, 0, 0, 0 };

    Com_Printf("AVFX surface coverings\n");
    R_AvfxEnvironment_Info();
    if (!s_have) {
        Com_Printf("  client snapshot    NONE PUBLISHED YET\n");
        return;
    }
    for (int i = 0; i < 2; i++) {
        const r_avfx_coverings_layer_t *c = &s_snapshot.coverings[i];
        Com_Printf("  layer %d (%s)\n", i, i ? "wall catalog" : "floor catalog");
        Com_Printf("    lanes            floors=%d walls=%d ceilings=%d\n",
                   c->floors ? 1 : 0, c->walls ? 1 : 0, c->ceilings ? 1 : 0);
        Com_Printf("    material         %d -> basis layer %d\n",
                   c->material, c->basis_layer);
        Com_Printf("    category         %d%s\n", c->recipe_category,
                   c->recipe_metalness > 0.0f ? " (Metal)" : "");
        Com_Printf("    alpha/coverage   %.3f / %.3f\n", c->alpha, c->coverage);
        Com_Printf("    metal optics     metal=%.3f F0=%.3f reflection=%.3f oxidation=%.3f\n",
                   c->recipe_metalness, c->recipe_conductor_strength,
                   c->recipe_reflection_strength, c->recipe_oxidation);
        Com_Printf("    metal environment shared local / analytic fallback, tier=%d draw_eligible=%d\n",
                   s_snapshot.quality, c->recipe_metalness > 0.0f &&
                   c->recipe_reflection_strength > 0.0f && c->metal_reflection > 0.0f &&
                   (c->floors || c->walls || c->ceilings) &&
                   c->alpha > 0.0f && c->coverage > 0.0f &&
                   (s_snapshot.requested_family_mask & SURFMAT_FAMILY_COVERINGS) &&
                   (s_resident_mask & SURFMAT_FAMILY_COVERINGS) &&
                   R_AvfxSurfaceMaterials_DrawArmed());
        Com_Printf("    metal controls   reflection=%.3f anisotropy=%.3f antialias=%.3f\n",
                   gls.u_block.avfx_metal_controls[i][0], gls.u_block.avfx_metal_controls[i][1],
                   gls.u_block.avfx_metal_controls[i][2]);
        Com_Printf("    uploaded optics  %.3f %.3f %.3f %.3f\n",
                   gls.u_block.avfx_surfmat_cov[i][11][3],
                   gls.u_block.avfx_surfmat_cov[i][12][3],
                   gls.u_block.avfx_surfmat_cov[i][13][3],
                   gls.u_block.avfx_surfmat_cov[i][14][3]);
        Com_Printf("    uploaded lanes   %.0f %.0f %.0f  basis=%.0f resident=%.0f\n",
                   gls.u_block.avfx_surfmat_cov[i][0][0],
                   gls.u_block.avfx_surfmat_cov[i][0][1],
                   gls.u_block.avfx_surfmat_cov[i][0][2],
                   gls.u_block.avfx_surfmat_cov[i][0][3],
                   gls.u_block.avfx_surfmat_cov[i][10][3]);
    }
    Com_Printf("  order              %d\n", s_snapshot.coverings_order);
    surfmat_mask_line_("  requested mask   ", s_snapshot.requested_family_mask);
    surfmat_mask_line_("  resident mask    ", s_resident_mask);
    Com_Printf("  coverings resident %d (layer_base=%d count=%d)\n",
               (s_resident_mask & SURFMAT_FAMILY_COVERINGS) ? 1 : 0,
               s_fam_layer_base[6], s_fam_layer_count[6]);
    Com_Printf("  state              %s\n",
               s_state == R_SURFMAT_READY ? "READY"
             : s_state == R_SURFMAT_PREPARING ? "PREPARING"
             : s_state == R_SURFMAT_FAILED ? "FAILED" : "OFF");
    Com_Printf("  basis payload      %zu resident GPU bytes (RGBA8 x2, full mips); bundle %zu bytes\n",
               surfmat_family_payload_(s_fam_layer_count[6]),
               Q2SM_HEADER + surfmat_family_payload_(Q2SM_COVERINGS_LAYERS));
    Com_Printf("  statebits armed    %d   programs ready %d\n",
               s_statebits_armed ? 1 : 0,
               surfmat_programs_ready_for_(s_snapshot.requested_family_mask) ? 1 : 0);
    Com_Printf("  face-id sidecar    vbo=%u nverts=%d (world %d)\n",
               s_sidecar_vbo, s_sidecar_nverts, gl_static.world.numverts);
    Com_Printf("  draw armed         %d (ordinary BSP path)\n",
               R_AvfxSurfaceMaterials_DrawArmed() ? 1 : 0);
    Com_Printf("  prep requests      %u\n", s_cov_prep_requests);
    Com_Printf("  publishes seen     %u   eligibility re-bakes %u (last key %08x)\n",
               s_cov_publishes, s_cov_rebakes, s_cov_last_rebake_key);
    Com_Printf("  eligibility key    %08x\n", s_snapshot.eligibility_key);

    /* The decisive number: how many BSP faces actually carry the evaluator
     * right now, per topology class.  If a lane is on and this is zero for that
     * class, the break is eligibility; if it is non-zero and nothing is drawn,
     * the break is downstream. */
    if (bsp && bsp->faces && surfmat_ensure_class_(bsp) && s_face_class) {
        for (int i = 0; i < bsp->numfaces && i < s_face_class_n; i++) {
            int cls = s_face_class[i];
            if (cls < 0 || cls > 3)
                continue;
            cls_total[cls]++;
            if (bsp->faces[i].statebits & GLS_AVFX_SURFACE_MATERIALS)
                carry[cls]++;
        }
        Com_Printf("  faces carrying the evaluator, by class:\n");
        Com_Printf("    walls   %d / %d\n", carry[1], cls_total[1]);
        Com_Printf("    floors  %d / %d\n", carry[2], cls_total[2]);
        Com_Printf("    ceiling %d / %d\n", carry[3], cls_total[3]);
    } else {
        Com_Printf("  faces              no world/class table\n");
    }
}

void R_AvfxSurfaceMaterials_Info_f(void)
{
    Com_Printf("AVFX surface materials\n");
    surfmat_mask_line_("requested:", s_snapshot.requested_family_mask);
    surfmat_mask_line_("resident:", s_resident_mask);

    /* Drawing is generated procedurally and deliberately has no asset bundle,
     * so only resource-backed families can be absent from resident_mask. */
    uint32_t missing = s_snapshot.requested_family_mask & ~s_resident_mask
                     & ~(uint32_t)SURFMAT_FAMILY_DRAWING;
    if (missing) {
        for (int i = 0; i < SURFMAT_NUM_FAMILIES; i++) {
            if (!(missing & s_family_desc[i].bit))
                continue;
            Com_Printf("  MISSING            %s -> \"%s\"\n",
                       surfmat_family_label_(s_family_desc[i].bit),
                       s_family_desc[i].path);
        }
    } else {
        Com_Printf("  missing            none\n");
    }

    {
        uint32_t ev, dropped, unknown, used;
        R_AvfxSurfaceMaterials_SlotStats(&ev, &dropped, &unknown, &used);
        Com_Printf("  spec slots         %u/%u used, %u evictions, "
                   "%u programs dropped, %u unknown-slot queries\n",
                   used, (unsigned)SURFMAT_SLOT_COUNT, ev, dropped, unknown);
    }
    Com_Printf("  failure reason     %s\n",
               s_fail_reason ? s_fail_reason : "none");
    Com_Printf("  arrays loaded      %d (albedo=%u normal=%u layers=%d)\n",
               s_arrays_loaded ? 1 : 0, s_albedo_arr, s_normal_arr,
               s_total_layers);
    Com_Printf("  evaluator linked   %d   programs ready %d "
               "(base prepared for visual simplification off/on %d/%d)\n",
               s_programs_linked ? 1 : 0,
               surfmat_programs_ready_for_(s_snapshot.requested_family_mask) ? 1 : 0,
               s_programs_ready[0] ? 1 : 0, s_programs_ready[1] ? 1 : 0);
    Com_Printf("  snake material     %s\n",
               surfmat_snake_material_ready_() ? "ready" : "NOT ready");
    Com_Printf("  state              %s\n",
               s_state == R_SURFMAT_READY     ? "READY"
             : s_state == R_SURFMAT_PREPARING ? "PREPARING"
             : s_state == R_SURFMAT_FAILED    ? "FAILED" : "inactive");
    Com_Printf("  eligible faces     %d (wall/floor)\n",
               surfmat_eligible_face_count_());
    Com_Printf("  draw integration   BSP world shader (no separate proxy draw)\n");
}

void R_AvfxSurfaceMaterials_Publish(const r_avfx_surface_materials_t *snap)
{
    /* CL_PrepRefresh publishes the snapshot before R_BeginRegistration.  Arm the
     * topology seam here rather than waiting for shader-link readiness: readiness
     * is established later during loading and is intentionally only a draw gate. */
    if (snap && snap->requested)
        s_statebits_armed = true;

    if (!snap || !snap->requested) {
        /* Cold/disabled: publish the zero-work path. Any previously built immutable
         * objects (once wired) may remain dormant, but nothing is bound/iterated. */
        if (snap)
            s_snapshot = *snap;
        else
            memset(&s_snapshot, 0, sizeof(s_snapshot));
        s_have = (snap != NULL);
        s_state = R_SURFMAT_OFF;
        s_prep_request_latched = false;
        /* Master lane -> 0 so the evaluator is a guaranteed no-op the instant the
         * mold master is turned off, even though bit 60 stays set on the faces
         * (FilterDrawState already strips the draw via `requested`; this is the
         * belt-and-suspenders uniform side). */
        gls.u_block.avfx_surfmat_params[0] = 0.0f;   /* mold master off */
        gls.u_block.avfx_surfmat_water[0]  = 0.0f;   /* wall-runoff master off */
        gls.u_block.avfx_surfmat_green[0]  = 0.0f;   /* greenery walls lane off */
        gls.u_block.avfx_surfmat_green[1]  = 0.0f;   /* greenery floors lane off */
        gls.u_block.avfx_surfmat_cracks0[0] = 0.0f;  /* cracks walls lane off */
        gls.u_block.avfx_surfmat_cracks0[1] = 0.0f;  /* cracks floors lane off */
        gls.u_block.avfx_surfmat_brick0[0]  = 0.0f;  /* brick walls lane off */
        gls.u_block.avfx_surfmat_brick0[1]  = 0.0f;  /* brick floors lane off */
        gls.u_block.avfx_surfmat_brick4[2]  = 0.0f;  /* brick geometry off */
        gls.u_block.avfx_surfmat_crawler0[0] = 0.0f; /* crawlers walls lane off */
        gls.u_block.avfx_surfmat_crawler0[1] = 0.0f; /* crawlers floors lane off */
        gls.u_block.avfx_surfmat_crawler4[3] = 0.0f; /* geometric Snake owner unavailable */
        R_AvfxSurfaceSnakes_PublishPredationUniforms();
        gls.u_block_dirty = true;
        return;
    }

    /* Re-bake per-face eligibility when the ELIGIBILITY key moves.
     *
     * `WantsFace()` answers from the PUBLISHED snapshot, so this must happen
     * here and not in the cvar callback: a callback fires before the next
     * publish and would bake the previous frame's lanes.
     *
     * The gap this closes was reported twice by the PO as "включаю — ничего,
     * перезагружаю карту — вуаля".  With one Coverings layer already on, the
     * family is resident and its program linked, so the deep module correctly
     * answers "no build required" for the SECOND layer and the loading
     * preparation — which is what used to own this recompute — never ran.  A
     * newly enabled ceiling lane then had no face carrying the evaluator until
     * the next map load.
     *
     * The key changes only when a gate actually moves, so an alpha slider costs
     * nothing here, and the walk itself is one pass writing a state bit. */
    /* Preparation is armed from the SNAPSHOT, not from a cvar callback.
     *
     * A `changed` callback only fires on the write paths that route through it.
     * The snapshot is rebuilt from the live cvars every client frame, so driving
     * the decision from here cannot miss a path — menu, console, preset load,
     * `exec`, alias or anything added later.  Three fixes for "it only appears
     * after a map restart" each patched one path; this removes the class.
     *
     * Cost when nothing changed: cheap scalar/resource tests only.  The exact
     * program lookup runs only for a changed world/resource identity or an
     * incomplete generation, never on every ready frame. */
    {
        bool identity_changed = s_prep_request_world != gl_static.world.cache
                             || s_prep_request_nverts != gl_static.world.numverts
                             || s_prep_request_key != snap->resource_key;
        bool incomplete = (snap->requested_family_mask & ~s_resident_mask
                           & ~(uint32_t)SURFMAT_FAMILY_DRAWING) != 0
                       || !surfmat_programs_ready_for_(snap->requested_family_mask)
                       || !s_statebits_armed
                       || (gl_static.world.cache
                           && gl_static.world.vertices == NULL
                           && !surfmat_world_resources_ready_for_(
                                  snap->requested_family_mask));

        if (s_prep_request_latched && !identity_changed) {
            /* The named preparation completed (or failed) since this request.
             * Success is visible directly in the concrete readiness facts;
             * failure stays latched and therefore cannot reopen the loading
             * screen or repeat asset work every frame. */
            if (!incomplete)
                s_prep_request_latched = false;
        } else if (identity_changed || incomplete) {
            bool need = R_AvfxSurfaceMaterials_NeedsPreparation(
                    snap->requested_family_mask);
            if (need) {
                extern void R_MarkAvfxRenderWarmupDirty(void);
                R_MarkAvfxRenderWarmupDirty();
                s_prep_request_latched = true;
                s_prep_request_world = gl_static.world.cache;
                s_prep_request_nverts = gl_static.world.numverts;
                s_prep_request_key = snap->resource_key;
                s_cov_prep_requests++;
            } else {
                s_prep_request_latched = false;
            }
        }
    }

    {
        static uint32_t s_last_eligibility_key;
        static bool     s_have_eligibility_key;

        if (gl_static.world.cache
            && (!s_have_eligibility_key
                || s_last_eligibility_key != snap->eligibility_key)) {
            s_last_eligibility_key = snap->eligibility_key;
            s_have_eligibility_key = true;
            s_cov_rebakes++;
            s_cov_last_rebake_key = snap->eligibility_key;
            s_snapshot = *snap;          /* WantsFace reads the CURRENT lanes */
            s_have = true;
            extern void R_RecomputeWorldSurfaceStatebits(void);
            R_RecomputeWorldSurfaceStatebits();
        }
    }

    s_snapshot = *snap;
    s_have = true;
    s_cov_publishes++;

    /* Publish the resolved mold parameters into the shared std140 block so the
     * evaluator reads THIS snapshot (never raw cvars).  x=master, y=coverage,
     * z=alpha, w=debug; table.x=metadata width, y=array layers, z=world UV
     * scale (1/mold_scale so a larger scale = larger mold cells), w=0.  Wholly
     * inert until s_programs_ready flips AND the seam keeps bit 60. */
    float sm_scale = s_snapshot.mold_scale > 1e-3f ? s_snapshot.mold_scale : 1.0f;
    /* Mold master is the MOLD FAMILY bit, not the whole subsystem: a Wall-runoff-
     * only scene (mold off) must leave the mold evaluator a guaranteed no-op. */
    bool mold_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_MOLD) != 0
                && s_fam_layer_base[0] >= 0;
    gls.u_block.avfx_surfmat_params[0] = mold_on ? 1.0f : 0.0f;   /* mold master */
    gls.u_block.avfx_surfmat_params[1] = s_snapshot.mold_coverage;
    gls.u_block.avfx_surfmat_params[2] = s_snapshot.mold_alpha;
    gls.u_block.avfx_surfmat_params[3] = (float)s_snapshot.debug;
    gls.u_block.avfx_surfmat_table[0]  = (float)(s_meta_table_w > 0 ? s_meta_table_w : 1);
    gls.u_block.avfx_surfmat_table[1]  = (float)Q2SM_MOLD_LAYERS;
    /* Colony cell + detail sizes in WORLD units (Quake units); larger colony
     * scale ⇒ larger colonies and coarser detail.  ~48u colonies read as several
     * patches per wall at scale 1. */
    gls.u_block.avfx_surfmat_table[2]  = 48.0f * sm_scale;        /* colony world size */
    gls.u_block.avfx_surfmat_table[3]  = 80.0f * sm_scale;        /* detail world size */
    gls.u_block.avfx_surfmat_mold[0]   = s_snapshot.mold_walls  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_mold[1]   = s_snapshot.mold_floors ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_mold[2]   = s_snapshot.mold_wall_height;
    gls.u_block.avfx_surfmat_mold[3]   = s_snapshot.mold_wall_fade;
    gls.u_block.avfx_surfmat_mold2[0]  = (float)s_snapshot.mold_wall_distribution;
    gls.u_block.avfx_surfmat_mold2[1]  = (float)s_snapshot.seed;
    gls.u_block.avfx_surfmat_mold2[2]  = s_snapshot.distance;
    gls.u_block.avfx_surfmat_mold2[3]  = s_snapshot.mold_coverage_softness;
    gls.u_block.avfx_surfmat_mold3[0]  = (float)s_snapshot.mold_variant;   /* 0 Auto, 1..8 */
    gls.u_block.avfx_surfmat_mold3[1]  = s_snapshot.mold_tint_r;           /* RGB tint mult */
    gls.u_block.avfx_surfmat_mold3[2]  = s_snapshot.mold_tint_g;
    gls.u_block.avfx_surfmat_mold3[3]  = s_snapshot.mold_tint_b;

    /* Wall runoff family — master requires the bit requested AND the bundle
     * resident (family-local: a missing/corrupt bundle keeps this lane at 0 so the
     * shader branch never samples an absent slice).  Publishes the packed
     * layer_base/count so the shared evaluator reads THIS family's slice. */
    bool water_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_WALL_WATER) != 0
                 && s_fam_layer_base[1] >= 0;
    gls.u_block.avfx_surfmat_water[0]  = water_on ? 1.0f : 0.0f;           /* family master */
    gls.u_block.avfx_surfmat_water[1]  = (float)(water_on ? s_fam_layer_base[1] : 0);
    gls.u_block.avfx_surfmat_water[2]  = (float)(water_on ? s_fam_layer_count[1] : 0);
    gls.u_block.avfx_surfmat_water[3]  = s_snapshot.ww_alpha;
    gls.u_block.avfx_surfmat_water2[0] = s_snapshot.ww_coverage;
    gls.u_block.avfx_surfmat_water2[1] = s_snapshot.ww_scale;
    gls.u_block.avfx_surfmat_water2[2] = s_snapshot.ww_wetness;
    gls.u_block.avfx_surfmat_water2[3] = (float)s_snapshot.ww_variant;     /* 0 Auto, 1..6 */
    gls.u_block.avfx_surfmat_water3[0] = s_snapshot.ww_speed;
    gls.u_block.avfx_surfmat_water3[1] = s_snapshot.ww_trail_length;
    gls.u_block.avfx_surfmat_water3[2] = s_snapshot.ww_droplet_balance;
    gls.u_block.avfx_surfmat_water3[3] = s_snapshot.anim_phase;            /* flow clock (not a key) */
    gls.u_block.avfx_surfmat_water4[0] = (float)s_snapshot.ww_distribution;
    gls.u_block.avfx_surfmat_water4[1] = s_snapshot.ww_wall_reach;
    gls.u_block.avfx_surfmat_water4[2] = s_snapshot.ww_wall_fade;
    /* Shared quality work-tier for BOTH families (Codex A1): 0..3 =
     * Performance/Balanced/High/Ultra.  The GLSL evaluator reads this lane and
     * scales its real bounded work (FBM octaves + spawn-cell candidates + the
     * material-normal sample), monotonically increasing.  Default High (2) keeps
     * the accepted appearance. */
    gls.u_block.avfx_surfmat_water4[3] = (float)s_snapshot.quality;

    /* Greenery family — same family-local rule as Wall runoff: the lanes only go
     * live when the family bit survived every gate AND its bundle is resident, so
     * a missing/corrupt greenery_v1.avsm can never make the evaluator sample an
     * absent slice or disturb the two accepted families.  The family master is
     * folded into BOTH class lanes, so the shader gate reads one lane per class
     * and a family-off frame costs nothing. */
    bool green_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_GREENERY) != 0
                 && s_fam_layer_base[2] >= 0;
    gls.u_block.avfx_surfmat_green[0]  = (green_on && s_snapshot.greenery_walls)  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_green[1]  = (green_on && s_snapshot.greenery_floors) ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_green[2]  = (float)(green_on ? s_fam_layer_base[2] : 0);
    gls.u_block.avfx_surfmat_green[3]  = (float)(green_on ? s_fam_layer_count[2] : 0);
    gls.u_block.avfx_surfmat_green2[0] = s_snapshot.greenery_alpha;
    gls.u_block.avfx_surfmat_green2[1] = s_snapshot.greenery_coverage;
    gls.u_block.avfx_surfmat_green2[2] = s_snapshot.greenery_coverage_softness;
    gls.u_block.avfx_surfmat_green2[3] = s_snapshot.greenery_scale;
    gls.u_block.avfx_surfmat_green3[0] = s_snapshot.greenery_thickness;
    gls.u_block.avfx_surfmat_green3[1] = s_snapshot.greenery_damp_bias;
    gls.u_block.avfx_surfmat_green3[2] = s_snapshot.greenery_foliage_motion;
    gls.u_block.avfx_surfmat_green3[3] = (float)s_snapshot.greenery_variant;  /* 0 Auto, 1..6 */
    gls.u_block.avfx_surfmat_green4[0] = s_snapshot.greenery_tint_r;
    gls.u_block.avfx_surfmat_green4[1] = s_snapshot.greenery_tint_g;
    gls.u_block.avfx_surfmat_green4[2] = s_snapshot.greenery_tint_b;
    gls.u_block.avfx_surfmat_green4[3] = (float)s_snapshot.greenery_wall_distribution;
    gls.u_block.avfx_surfmat_green5[0] = s_snapshot.greenery_wall_height;
    gls.u_block.avfx_surfmat_green5[1] = s_snapshot.greenery_wall_fade;
    /* One published phase for every path: the receiver never advances it. */
    gls.u_block.avfx_surfmat_green5[2] = s_snapshot.anim_phase;

    /* Cracks family - family-local like the two families above: the lanes only go
     * live when the family bit survived every gate AND its bundle is resident, so a
     * missing/corrupt cracks_v1.avsm can never make the evaluator sample an absent
     * slice or disturb the three accepted families.  Cracks are STATIC: no phase,
     * clock or camera value reaches these lanes. */
    bool cracks_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_CRACKS) != 0
                  && s_fam_layer_base[3] >= 0;
    gls.u_block.avfx_surfmat_cracks0[0] = (cracks_on && s_snapshot.cracks_walls)  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_cracks0[1] = (cracks_on && s_snapshot.cracks_floors) ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_cracks0[2] = (float)(cracks_on ? s_fam_layer_base[3] : 0);
    gls.u_block.avfx_surfmat_cracks0[3] = (float)(cracks_on ? s_fam_layer_count[3] : 0);
    gls.u_block.avfx_surfmat_cracks1[0] = s_snapshot.cracks_alpha;
    gls.u_block.avfx_surfmat_cracks1[1] = s_snapshot.cracks_density;
    gls.u_block.avfx_surfmat_cracks1[2] = s_snapshot.cracks_scale;
    gls.u_block.avfx_surfmat_cracks1[3] = s_snapshot.cracks_width;
    gls.u_block.avfx_surfmat_cracks2[0] = s_snapshot.cracks_depth;
    gls.u_block.avfx_surfmat_cracks2[1] = s_snapshot.cracks_branching;
    gls.u_block.avfx_surfmat_cracks2[2] = s_snapshot.cracks_chipping;
    gls.u_block.avfx_surfmat_cracks2[3] = s_snapshot.cracks_edge_softness;
    gls.u_block.avfx_surfmat_cracks3[0] = s_snapshot.cracks_cavity_darkness;
    gls.u_block.avfx_surfmat_cracks3[1] = (float)s_snapshot.cracks_variant;
    gls.u_block.avfx_surfmat_cracks3[2] = (float)s_snapshot.cracks_wall_distribution;
    gls.u_block.avfx_surfmat_cracks3[3] = s_snapshot.cracks_wall_height;
    gls.u_block.avfx_surfmat_cracks4[0] = s_snapshot.cracks_wall_fade;
    gls.u_block.avfx_surfmat_cracks4[1] = 0.0f;
    gls.u_block.avfx_surfmat_cracks4[2] = 0.0f;
    gls.u_block.avfx_surfmat_cracks4[3] = 0.0f;
    /* Brick family - family-local exactly like the four families above: the lanes
     * only go live when the family bit survived every gate AND its bundle is
     * resident, so a missing/corrupt brick_v1.avsm can never make the evaluator
     * sample an absent slice or disturb an accepted family.  Brick is STATIC: no
     * phase, clock or camera value reaches these lanes. */
    bool brick_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_BRICK) != 0
                 && s_fam_layer_base[4] >= 0;
    gls.u_block.avfx_surfmat_brick0[0] = (brick_on && s_snapshot.brick_walls)  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_brick0[1] = (brick_on && s_snapshot.brick_floors) ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_brick0[2] = (float)(brick_on ? s_fam_layer_base[4] : 0);
    gls.u_block.avfx_surfmat_brick0[3] = (float)(brick_on ? s_fam_layer_count[4] : 0);
    gls.u_block.avfx_surfmat_brick1[0] = s_snapshot.brick_alpha;
    gls.u_block.avfx_surfmat_brick1[1] = s_snapshot.brick_coverage;
    gls.u_block.avfx_surfmat_brick1[2] = s_snapshot.brick_coverage_softness;
    gls.u_block.avfx_surfmat_brick1[3] = s_snapshot.brick_scale;
    gls.u_block.avfx_surfmat_brick2[0] = s_snapshot.brick_relief;
    gls.u_block.avfx_surfmat_brick2[1] = s_snapshot.brick_mortar_width;
    gls.u_block.avfx_surfmat_brick2[2] = s_snapshot.brick_mortar_depth;
    gls.u_block.avfx_surfmat_brick2[3] = s_snapshot.brick_irregularity;
    gls.u_block.avfx_surfmat_brick3[0] = s_snapshot.brick_chipping;
    gls.u_block.avfx_surfmat_brick3[1] = s_snapshot.brick_color_variation;
    gls.u_block.avfx_surfmat_brick3[2] = (float)s_snapshot.brick_variant;
    gls.u_block.avfx_surfmat_brick3[3] = (float)s_snapshot.brick_wall_distribution;
    gls.u_block.avfx_surfmat_brick4[0] = s_snapshot.brick_wall_height;
    gls.u_block.avfx_surfmat_brick4[1] = s_snapshot.brick_wall_fade;
    gls.u_block.avfx_surfmat_brick4[2] = brick_on ? s_snapshot.brick_geometry : 0.0f;
    gls.u_block.avfx_surfmat_brick4[3] = 0.0f;   /* reserved, asserted zero */
    gls.u_block.avfx_surfmat_brick5[0] = s_snapshot.brick_tint_r;
    gls.u_block.avfx_surfmat_brick5[1] = s_snapshot.brick_tint_g;
    gls.u_block.avfx_surfmat_brick5[2] = s_snapshot.brick_tint_b;
    gls.u_block.avfx_surfmat_brick5[3] = 0.0f;
    gls.u_block.avfx_surfmat_green5[3] = 0.0f;

    /* Crawlers family - family-local exactly like the five families above: the
     * lanes only go live when the family bit survived every gate AND its bundle
     * is resident, so a missing/corrupt crawlers_v1.avsm can never make the
     * evaluator sample an absent slice or disturb an accepted family.  Crawlers
     * are the only family that both MOVES and carries a silhouette, so their
     * phase is published here and read identically by the direct view, mirrors,
     * puddles and BSP water: a receiver reads this lane, it never advances it. */
    bool crawlers_on = (s_snapshot.requested_family_mask & SURFMAT_FAMILY_CRAWLERS) != 0
                    && surfmat_snake_material_ready_();
    gls.u_block.avfx_surfmat_crawler0[0] = (crawlers_on && s_snapshot.crawlers_walls)  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_crawler0[1] = (crawlers_on && s_snapshot.crawlers_floors) ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_crawler0[2] = (float)(crawlers_on ? s_fam_layer_base[5] : 0);
    gls.u_block.avfx_surfmat_crawler0[3] = (float)(crawlers_on ? s_fam_layer_count[5] : 0);
    gls.u_block.avfx_surfmat_crawler1[0] = s_snapshot.crawlers_alpha;
    gls.u_block.avfx_surfmat_crawler1[1] = s_snapshot.crawlers_density;
    gls.u_block.avfx_surfmat_crawler1[2] = s_snapshot.crawlers_scale;
    gls.u_block.avfx_surfmat_crawler1[3] = s_snapshot.crawlers_speed;
    gls.u_block.avfx_surfmat_crawler2[0] = s_snapshot.crawlers_route_wander;
    gls.u_block.avfx_surfmat_crawler2[1] = s_snapshot.crawlers_gait_motion;
    gls.u_block.avfx_surfmat_crawler2[2] = s_snapshot.crawlers_clustering;
    gls.u_block.avfx_surfmat_crawler2[3] = (float)s_snapshot.crawlers_variant;
    gls.u_block.avfx_surfmat_crawler3[0] = s_snapshot.crawlers_tint_r;
    gls.u_block.avfx_surfmat_crawler3[1] = s_snapshot.crawlers_tint_g;
    gls.u_block.avfx_surfmat_crawler3[2] = s_snapshot.crawlers_tint_b;
    gls.u_block.avfx_surfmat_crawler3[3] = (float)s_snapshot.crawlers_wall_distribution;
    gls.u_block.avfx_surfmat_crawler4[0] = s_snapshot.crawlers_wall_height;
    gls.u_block.avfx_surfmat_crawler4[1] = s_snapshot.crawlers_wall_fade;
    gls.u_block.avfx_surfmat_crawler4[2] = s_snapshot.crawler_phase;  /* timeline, not a key */
    /* Atomic fail-open handshake.  The analytic evaluator yields all Snakes
     * only after the one geometric owner (flat + true-3D identities) has its
     * named program and current topology generation.  A compile/caps/map/scale
     * failure therefore leaves the complete analytic population visible. */
    gls.u_block.avfx_surfmat_crawler4[3] =
        R_AvfxSurfaceSnakes_Active(&s_snapshot,
                                  surfmat_snake_material_ready_()) ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_crawler5[0] = s_snapshot.crawlers_color_variation;
    gls.u_block.avfx_surfmat_crawler5[1] = s_snapshot.crawlers_size_variation;
    gls.u_block.avfx_surfmat_crawler5[2] = s_snapshot.crawlers_population;
    gls.u_block.avfx_surfmat_crawler5[3] = s_snapshot.crawlers_contrast;
    /* Drawing.  The lanes gate presentation per fragment, so a walls/floors
     * toggle is an instant uniform change and never an async statebit
     * recompute.  `w` carries the RESIDENT layer count: while nothing is
     * resident the evaluator is inert, which is also the whole cold path. */
    gls.u_block.avfx_surfmat_draw0[0] = s_snapshot.drawing_walls  ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_draw0[1] = s_snapshot.drawing_floors ? 1.0f : 0.0f;
    gls.u_block.avfx_surfmat_draw0[2] = (float)s_meta_dir_base;
    gls.u_block.avfx_surfmat_draw0[3] = s_draw_have ? (float)s_draw_layers : 0.0f;
    gls.u_block.avfx_surfmat_draw1[0] = Q2DR_PAGE_WORLD;
    gls.u_block.avfx_surfmat_draw1[1] = (float)Q2DR_PAGE_DIM;
    gls.u_block.avfx_surfmat_draw1[2] = (float)Q2DR_PAGE_GUTTER;
    gls.u_block.avfx_surfmat_draw1[3] = 1.0f;
    /* The frozen animation clock and where the effect table lives.  With no
     * resident effect record the shader's animated branch is never taken. */
    gls.u_block.avfx_surfmat_draw2[0] = s_draw_anim_time;
    gls.u_block.avfx_surfmat_draw2[1] = (float)s_meta_fx_base;
    gls.u_block.avfx_surfmat_draw2[2] = (float)s_draw_fx_resident;
    gls.u_block.avfx_surfmat_draw2[3] = s_snapshot.drawing_ceilings ? 1.0f
                                                                   : 0.0f;
    /* --- Surface Coverings: two layer instances, one evaluator -------------
     * Everything here is a uniform.  Changing Material, RGB, relief, motion,
     * order or a receiver lane writes these lanes and nothing else: no shader
     * source, no key, no upload, no residency change (TZ §13). */
    {
        const int cov_fi = 6;                 /* index in s_family_desc[] */
        bool cov_resident = (s_resident_mask & SURFMAT_FAMILY_COVERINGS) != 0
                         && s_fam_layer_base[cov_fi] >= 0;
        for (int li = 0; li < 2; li++) {
            const r_avfx_coverings_layer_t *c = &s_snapshot.coverings[li];
            vec4_t *v = gls.u_block.avfx_surfmat_cov[li];
            int basis = c->basis_layer;
            if (basis < 0) basis = 0;
            if (basis >= s_fam_layer_count[cov_fi])
                basis = s_fam_layer_count[cov_fi] > 0
                      ? s_fam_layer_count[cov_fi] - 1 : 0;
            /* A layer whose bundle is not resident is inert, not "invisible":
             * its lanes are zero, so the evaluator branch cannot be entered. */
            v[0][0] = (cov_resident && c->floors)   ? 1.0f : 0.0f;
            v[0][1] = (cov_resident && c->walls)    ? 1.0f : 0.0f;
            v[0][2] = (cov_resident && c->ceilings) ? 1.0f : 0.0f;
            v[0][3] = cov_resident
                    ? (float)(s_fam_layer_base[cov_fi] + basis) : 0.0f;
            v[1][0] = c->alpha;
            v[1][1] = c->coverage;
            v[1][2] = c->coverage_softness;
            v[1][3] = c->scale;
            v[2][0] = c->rotation;
            v[2][1] = c->stretch;
            v[2][2] = c->tint_r;
            v[2][3] = c->tint_g;
            v[3][0] = c->tint_b;
            v[3][1] = (float)c->distribution;
            v[3][2] = c->distribution_scale;
            v[3][3] = c->distribution_reach;
            v[4][0] = c->distribution_softness;
            v[4][1] = c->distribution_direction;
            v[4][2] = c->relief;
            v[4][3] = c->depth;
            v[5][0] = c->cavity;
            v[5][1] = c->roughness;
            v[5][2] = (float)c->motion_mode;
            v[5][3] = c->motion_strength;
            v[6][0] = c->motion_speed;
            v[6][1] = c->motion_scale;
            v[6][2] = c->motion_direction;
            v[6][3] = c->motion_turbulence;
            v[7][0] = c->phase;
            v[7][1] = c->recipe_scale_m;
            v[7][2] = c->recipe_contrast;
            v[7][3] = c->recipe_structure_gain;
            v[8][0] = c->recipe_breakup;
            v[8][1] = (float)c->recipe_motif;
            v[8][2] = c->recipe_motif_scale;
            v[8][3] = c->recipe_motif_amount;
            v[9][0] = c->recipe_motif_aspect;
            v[9][1] = c->recipe_height_gain;
            v[9][2] = c->recipe_normal_gain;
            v[9][3] = c->recipe_cavity_gain;
            v[10][0] = c->recipe_rough_base;
            v[10][1] = c->recipe_rough_range;
            v[10][2] = c->recipe_anisotropy;
            v[10][3] = cov_resident ? 1.0f : 0.0f;
            for (int st = 0; st < 4; st++) {
                v[11 + st][0] = c->recipe_palette[st][0];
                v[11 + st][1] = c->recipe_palette[st][1];
                v[11 + st][2] = c->recipe_palette[st][2];
                v[11 + st][3] = 0.0f;
            }
            /* Reuse the four unused components; the 15-vec4 ABI is unchanged. */
            v[11][3] = c->recipe_metalness;
            v[12][3] = c->recipe_conductor_strength;
            v[13][3] = c->recipe_reflection_strength;
            v[14][3] = c->recipe_oxidation;
            gls.u_block.avfx_metal_controls[li][0] = c->metal_reflection;
            gls.u_block.avfx_metal_controls[li][1] = c->metal_anisotropy;
            gls.u_block.avfx_metal_controls[li][2] = c->metal_antialias;
            gls.u_block.avfx_metal_controls[li][3] = 0.0f;
        }
        gls.u_block.avfx_surfmat_cov_shared[0] = (float)s_snapshot.coverings_order;
        gls.u_block.avfx_surfmat_cov_shared[1] = (float)s_snapshot.quality;
        gls.u_block.avfx_surfmat_cov_shared[2] = 0.0f;
        gls.u_block.avfx_surfmat_cov_shared[3] = 0.0f;
    }

    R_AvfxSurfaceSnakes_PublishPredationUniforms();
    gls.u_block_dirty = true;

    /* Until the packed arrays + metadata + sidecar + linked evaluator all exist for
     * this generation, never advertise READY, so no reflected/wet receiver binds a
     * partial generation. PREPARING keeps the original BSP material visible. */
    if (s_state == R_SURFMAT_OFF)
        s_state = R_SURFMAT_PREPARING;
}

const r_avfx_surface_materials_t *R_AvfxSurfaceMaterials_Snapshot(void)
{
    return s_have ? &s_snapshot : NULL;
}

/* Brick geometric relief brings its OWN tessellation requirement.  Tying it to
 * the global tessellation master would mean a user who turns on brick volume
 * sees nothing until they find an unrelated switch in another menu, which is
 * exactly the accidental-initializer trap the project forbids.  This reports
 * only what the Brick family asked for; nothing else in the tessellation
 * subsystem is switched on by it. */
bool R_AvfxSurfaceMaterials_BrickGeometryRequested(void)
{
    return s_have
        && (s_snapshot.requested_family_mask & SURFMAT_FAMILY_BRICK) != 0
        && (s_snapshot.brick_walls || s_snapshot.brick_floors)
        && s_snapshot.brick_geometry > 0.0f;
}

bool R_AvfxSurfaceMaterials_BrickGeometryWantsFace(const mface_t *surf)
{
    if (!R_AvfxSurfaceMaterials_BrickGeometryRequested() || !surf)
        return false;
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || !surfmat_ensure_class_(bsp) || !s_face_class)
        return false;

    const uintptr_t base = (uintptr_t)(const void *)bsp->faces;
    const uintptr_t ptr = (uintptr_t)(const void *)surf;
    if (ptr < base)
        return false;
    const uintptr_t off = ptr - base;
    if (off % sizeof(*bsp->faces) != 0)
        return false;
    const size_t index = (size_t)(off / sizeof(*bsp->faces));
    if (index >= (size_t)bsp->numfaces || index >= (size_t)s_face_class_n)
        return false;

    const int cls = s_face_class[index];
    return (cls == 1 && s_snapshot.brick_walls)
        || (cls == 2 && s_snapshot.brick_floors);
}

bool R_AvfxSurfaceMaterials_Requested(void)
{
    return s_have && s_snapshot.requested;
}

r_surfmat_state_t R_AvfxSurfaceMaterials_State(void)
{
    return s_state;
}

/* Specialization values.  The 3-bit key field holds a SLOT, and the slot names
 * the EXACT family mask the generated source was written for.
 *
 * Why this replaced "0 = compositor with every family compiled in" (Codex Q1,
 * 2026-08-03): MEASURED on the PO's machine, win32egl / ANGLE, q2dm1, cold
 * shader cache (doc/reports, 2026-08-04) —
 *
 *     one family requested  -> 3 world material programs, 2.34/2.45/2.56 s,
 *                              whole prewarm 17 s
 *     two families requested -> the SAME 3 programs, 61.9/62.6/64.1 s,
 *                              whole prewarm 476 s
 *
 * i.e. asking for a second family made each program 26x more expensive to
 * compile, because the compositor compiled all SEVEN evaluators regardless of
 * what was asked for.  That is the "шаг 10 из 18" freeze the PO reported: the
 * two flashlight-world variants land in the sky-composite named step, so the
 * progress bar stands still for ~2 minutes per program.
 *
 * A 7-family mask does not fit in 3 bits and every state-key bit 0..63 is
 * taken, so the field indexes a session-local table of the masks actually
 * asked for instead.  Slot 0 is permanently the all-families mask: it is the
 * always-correct overflow identity, so an exhausted table degrades to today's
 * behaviour rather than to a wrong program.  Two different masks can never
 * share a slot, hence never share a program; the on-disk binary cache is keyed
 * by the generated source itself, so it stays valid across sessions even
 * though slot numbers are allocated in first-use order. */
/* 2026-08-12, Surface Coverings: the eighth family made the old arrangement
 * unacceptable.  Slot 0 used to be permanently SURFMAT_FAMILY_ALL and an
 * exhausted table returned it, so the eighth distinct mask of a session
 * compiled the all-families evaluator — the exact 26x cost this table exists to
 * avoid, arriving silently at the worst possible moment.  Now all eight slots
 * are ordinary, and exhaustion EVICTS the least-recently-used slot that is not
 * the currently published one, dropping its compiled programs first so two
 * masks can never share a program.  The on-disk binary cache is keyed by the
 * generated source, so an evicted mask that returns is reloaded, not
 * recompiled. */
static uint32_t s_sm_slot_mask[SURFMAT_SLOT_COUNT];
static bool     s_sm_slot_used[SURFMAT_SLOT_COUNT];
static bool     s_sm_slot_omit_analytic_crawlers[SURFMAT_SLOT_COUNT];
static uint32_t s_sm_slot_lastuse[SURFMAT_SLOT_COUNT];
static uint32_t s_sm_slot_clock;
/* Diagnostics with a real sink: how many times a slot had to be evicted, and
 * how many programs that cost.  `unknown_queries` counts key->mask lookups for
 * a slot that was never allocated; production must keep it at zero. */
static uint32_t s_sm_slot_evictions;
static uint32_t s_sm_slot_dropped_programs;
static uint32_t s_sm_slot_unknown_queries;

void R_AvfxSurfaceMaterials_SlotStats(uint32_t *evictions, uint32_t *dropped,
                                      uint32_t *unknown, uint32_t *used)
{
    unsigned n = 0;
    for (unsigned i = 0; i < SURFMAT_SLOT_COUNT; i++)
        if (s_sm_slot_used[i])
            n++;
    if (evictions) *evictions = s_sm_slot_evictions;
    if (dropped)   *dropped = s_sm_slot_dropped_programs;
    if (unknown)   *unknown = s_sm_slot_unknown_queries;
    if (used)      *used = n;
}
/* A failed geometric program/route preparation selects the full analytic
 * profile for the rest of this renderer session.  Correct pixels win over the
 * compact source; a vid_restart gives the owner a clean retry. */
static bool     s_force_analytic_crawlers;

static bool surfmat_omit_analytic_crawlers_(uint32_t requested_mask)
{
    return !s_force_analytic_crawlers
        && (requested_mask & SURFMAT_FAMILY_CRAWLERS) != 0
        && R_AvfxSurfaceSnakes_OwnsCompleteCrawlerFamily(&s_snapshot);
}

/* One ownership decision for every draw/prewarm/replay seam.  A fixed Snake
 * owned completely by the geometric renderer is not also a fragment material:
 * when it is the sole requested family there is no world evaluator to compile,
 * bind or replay.  A failed geometric preparation flips the fail-open latch
 * above, so this immediately restores the accepted analytic Crawler family. */
static uint32_t surfmat_effective_analytic_mask_(uint32_t requested_mask)
{
    uint32_t mask = requested_mask & SURFMAT_FAMILY_ALL;
    if (surfmat_omit_analytic_crawlers_(mask))
        mask &= ~(uint32_t)SURFMAT_FAMILY_CRAWLERS;
    return mask;
}

/* The split is an ANGLE/D3D11 compiler workaround, not a new visual policy.
 * Native WGL keeps the accepted universal compositor (including tessellated
 * BSP patches); GLES has no tessellation and replays the two pathological
 * families over identical visible BSP geometry with depth read-only. */
static bool surfmat_split_replays_(void)
{
    return gl_config.ver_es;
}

static uint32_t surfmat_base_requested_mask_(uint32_t requested_mask)
{
    /* Crawler is a geometry-owned family in current profiles.  Merely defining
     * Q2PX_SM_OMIT_ANALYTIC_CRAWLERS left its very large evaluator in the GLSL
     * source and trusted ANGLE to remove an unreachable branch; D3D11 then spent
     * roughly two minutes compiling code that no fragment could execute.  Feed
     * the effective mask into the one resolver so omitted families are absent
     * from both the specialization key and the generated source. */
    uint32_t mask = surfmat_effective_analytic_mask_(requested_mask);
    if (surfmat_split_replays_()) {
        mask &= ~((uint32_t)SURFMAT_FAMILY_COVERINGS
                | (uint32_t)SURFMAT_FAMILY_CRAWLERS);
        /* A post split is needed only when Coverings is live.  Without it the
         * accepted five-family base compositor remains one exact pass. */
        if (requested_mask & SURFMAT_FAMILY_COVERINGS)
            mask &= ~((uint32_t)SURFMAT_FAMILY_WALL_WATER
                    | (uint32_t)SURFMAT_FAMILY_MOLD
                    | (uint32_t)SURFMAT_FAMILY_GREENERY);
    }
    return mask;
}

static uint32_t surfmat_post_requested_mask_(uint32_t requested_mask)
{
    if (!surfmat_split_replays_()
        || !(requested_mask & SURFMAT_FAMILY_COVERINGS))
        return 0;
    return surfmat_effective_analytic_mask_(requested_mask)
         & ((uint32_t)SURFMAT_FAMILY_WALL_WATER
          | (uint32_t)SURFMAT_FAMILY_MOLD
          | (uint32_t)SURFMAT_FAMILY_GREENERY);
}

static uint32_t surfmat_active_shader_mask_(void)
{
    if (!s_have || !s_snapshot.requested)
        return 0;
    if (s_coverings_replay_pass)
        return SURFMAT_FAMILY_COVERINGS;
    if (s_post_replay_pass)
        return surfmat_post_requested_mask_(s_snapshot.requested_family_mask);
    if (s_crawlers_replay_pass)
        return SURFMAT_FAMILY_CRAWLERS;
    return surfmat_base_requested_mask_(s_snapshot.requested_family_mask);
}

static bool surfmat_one_program_ready_for_(uint32_t requested_mask)
{
    requested_mask &= SURFMAT_FAMILY_ALL;
    if (!surfmat_effective_analytic_mask_(requested_mask))
        return true;
    if (requested_mask == SURFMAT_FAMILY_COVERINGS && surfmat_split_replays_())
        return s_coverings_program_ready
            && (s_coverings_program_ready_state
                & GLS_AVFX_SURFACE_MATERIALS) != 0;
    if (requested_mask == SURFMAT_FAMILY_CRAWLERS
        && surfmat_split_replays_())
        return s_crawlers_program_ready
            && (s_crawlers_program_ready_state
                & GLS_AVFX_SURFACE_MATERIALS) != 0;
    const int ws = R_WorldStyle_Active() ? 1 : 0;
    return s_programs_ready[ws]
        && (s_programs_ready_state[ws] & GLS_AVFX_SURFACE_MATERIALS) != 0
        && s_programs_ready_family_mask[ws] == requested_mask
        && s_programs_ready_omit_crawlers[ws]
           == surfmat_omit_analytic_crawlers_(requested_mask);
}

static bool surfmat_post_program_ready_for_(uint32_t requested_mask)
{
    requested_mask &= SURFMAT_FAMILY_ALL;
    return !requested_mask
        || (s_post_program_ready
            && s_post_program_ready_family_mask == requested_mask
            && (s_post_program_ready_state & GLS_AVFX_SURFACE_MATERIALS) != 0);
}

static bool surfmat_programs_ready_for_(uint32_t requested_mask)
{
    const uint32_t base = surfmat_base_requested_mask_(requested_mask);
    const bool coverings = surfmat_split_replays_()
        && (requested_mask & SURFMAT_FAMILY_COVERINGS) != 0;
    const bool crawlers = surfmat_split_replays_()
        && (surfmat_effective_analytic_mask_(requested_mask)
            & SURFMAT_FAMILY_CRAWLERS) != 0;
    const uint32_t post = surfmat_post_requested_mask_(requested_mask);
    return surfmat_one_program_ready_for_(base)
        && surfmat_post_program_ready_for_(post)
        && (!crawlers
            || surfmat_one_program_ready_for_(SURFMAT_FAMILY_CRAWLERS))
        && (!coverings
            || surfmat_one_program_ready_for_(SURFMAT_FAMILY_COVERINGS));
}

static unsigned surfmat_slot_for_profile_(uint32_t requested_mask,
                                          bool omit_analytic_crawlers)
{
    requested_mask &= SURFMAT_FAMILY_ALL;

    if (!requested_mask)
        return 0;

    s_sm_slot_clock++;
    for (unsigned i = 0; i < SURFMAT_SLOT_COUNT; i++)
        if (s_sm_slot_used[i] && s_sm_slot_mask[i] == requested_mask
            && s_sm_slot_omit_analytic_crawlers[i] == omit_analytic_crawlers) {
            s_sm_slot_lastuse[i] = s_sm_slot_clock;
            return i;
        }
    for (unsigned i = 0; i < SURFMAT_SLOT_COUNT; i++) {
        if (!s_sm_slot_used[i]) {
            s_sm_slot_used[i] = true;
            s_sm_slot_mask[i] = requested_mask;
            s_sm_slot_omit_analytic_crawlers[i] = omit_analytic_crawlers;
            s_sm_slot_lastuse[i] = s_sm_slot_clock;
            return i;
        }
    }

    /* Table exhausted.  Evict the least-recently-used slot that is NOT standing
     * for the mask the frame is currently publishing, drop the programs built
     * for it, and take it over for this exact mask.  Falling back to an
     * all-families program here is forbidden: it is the 62 s/program compile
     * that this whole table exists to prevent, and it would arrive precisely
     * when the user is switching effects. */
    uint32_t live_base = (s_have && s_snapshot.requested)
        ? surfmat_base_requested_mask_(s_snapshot.requested_family_mask) : 0u;
    uint32_t live_crawler = (surfmat_split_replays_()
                           && s_have && s_snapshot.requested
                           && (surfmat_effective_analytic_mask_(
                                   s_snapshot.requested_family_mask)
                               & SURFMAT_FAMILY_CRAWLERS))
        ? (uint32_t)SURFMAT_FAMILY_CRAWLERS : 0u;
    uint32_t live_cover = (surfmat_split_replays_()
                           && s_have && s_snapshot.requested
                           && (s_snapshot.requested_family_mask
                               & SURFMAT_FAMILY_COVERINGS))
        ? (uint32_t)SURFMAT_FAMILY_COVERINGS : 0u;
    uint32_t live_post = (s_have && s_snapshot.requested)
        ? surfmat_post_requested_mask_(s_snapshot.requested_family_mask) : 0u;
    unsigned victim = SURFMAT_SLOT_COUNT;
    for (unsigned i = 0; i < SURFMAT_SLOT_COUNT; i++) {
        if ((live_base && s_sm_slot_mask[i] == live_base)
            || (live_crawler && s_sm_slot_mask[i] == live_crawler)
            || (live_cover && s_sm_slot_mask[i] == live_cover)
            || (live_post && s_sm_slot_mask[i] == live_post))
            continue;                    /* never evict the frame's own program */
        if (victim == SURFMAT_SLOT_COUNT
            || s_sm_slot_lastuse[i] < s_sm_slot_lastuse[victim])
            victim = i;
    }
    if (victim == SURFMAT_SLOT_COUNT)
        victim = 0;                      /* every slot is the live mask: impossible,
                                          * but never index out of the table */
    s_sm_slot_dropped_programs += (uint32_t)GL_DropSurfmatSlotPrograms(victim);
    s_sm_slot_evictions++;
    s_sm_slot_mask[victim] = requested_mask;
    s_sm_slot_omit_analytic_crawlers[victim] = omit_analytic_crawlers;
    s_sm_slot_lastuse[victim] = s_sm_slot_clock;
    return victim;
}

/* The generator's side of the same seam: what the slot in an ALREADY-RESOLVED
 * state key means.  An unknown slot answers with the all-families mask, so a
 * key that somehow arrives without an allocation still produces a program that
 * draws everything it was asked for. */
uint32_t R_AvfxSurfaceMaterials_SlotFamilyMask(unsigned slot)
{
    if (slot >= SURFMAT_SLOT_COUNT || !s_sm_slot_used[slot]) {
        /* A key that arrives without an allocation is not the overflow case —
         * overflow now evicts and always allocates.  This can only be the
         * accepted `gls.state_bits = ~0` full-re-emit sentinel, which is never
         * drawn.  Answer with the all-families mask so such a program would
         * still be CORRECT if it somehow were, and count it: production keeps
         * this at zero and the contract guard asserts it. */
        s_sm_slot_unknown_queries++;
        return SURFMAT_FAMILY_ALL;
    }
    return s_sm_slot_mask[slot];
}

bool R_AvfxSurfaceMaterials_SlotOmitsAnalyticCrawlers(unsigned slot)
{
    return slot < SURFMAT_SLOT_COUNT && s_sm_slot_used[slot]
        && s_sm_slot_omit_analytic_crawlers[slot];
}

bool R_AvfxSurfaceMaterials_SlotInUse(unsigned slot)
{
    return slot < SURFMAT_SLOT_COUNT && s_sm_slot_used[slot];
}

static glStateBits_t surfmat_mode_bits_(uint32_t requested_mask)
{
    unsigned mode = surfmat_slot_for_profile_(
        requested_mask, surfmat_omit_analytic_crawlers_(requested_mask));
    return ((glStateBits_t)mode << GLS_SURFMAT_MODE_SHIFT)
         & GLS_SURFMAT_MODE_MASK;
}

uint32_t R_AvfxSurfaceMaterials_PublishedMask(void)
{
    return surfmat_active_shader_mask_();
}

/* THE resolver.  Every shader-key derivation site — the real draw, prewarm,
 * existence and capability queries, the binder, the cache lookup/save and the
 * diagnostics — passes through here, with the mask stated EXPLICITLY.  Spreading
 * the decision back over the call sites is what made "mode 0" ambiguous in the
 * first place, and a second hidden resolver inside the cache-key helper is
 * exactly what this seam exists to prevent. */
glStateBits_t R_AvfxSurfaceMaterials_ResolveShaderState(glStateBits_t raw,
                                                        uint32_t requested_mask)
{
    if (!(raw & GLS_AVFX_SURFACE_MATERIALS))
        return raw;                     /* preserve another pass-local profile */
    raw &= ~GLS_SURFMAT_MODE_MASK;
    if (!surfmat_effective_analytic_mask_(requested_mask))
        return raw & ~GLS_AVFX_SURFACE_MATERIALS;
    return raw | surfmat_mode_bits_(requested_mask);
}

/* Deep-module residency query (Codex A4): does the requested family mask need a
 * named loading preparation in the CURRENT renderer context, or is it already
 * satisfiable with uniforms only?  This must test the CURRENT world's concrete
 * draw resources too.  A resident family and a linked program still draw zero
 * pixels if the map was uploaded while the subsystem was off and therefore has
 * no face-id sidecar. */
bool R_AvfxSurfaceMaterials_NeedsPreparation(uint32_t requested_mask)
{
    if (requested_mask == 0)
        return false;                                /* nothing requested */
    if ((requested_mask & ~s_resident_mask
                        & ~(uint32_t)SURFMAT_FAMILY_DRAWING) != 0)
        return true;                                 /* a requested family is not resident */
    if (!surfmat_programs_ready_for_(requested_mask))
        return true;                                 /* evaluator not linked in this context */
    if (!s_statebits_armed)
        return true;                                 /* topology eligibility not baked yet */
    if (gl_static.world.cache && gl_static.world.vertices == NULL
        && !surfmat_world_resources_ready_for_(requested_mask))
        return true;                                 /* current map draw resources incomplete */
    if (surfmat_omit_analytic_crawlers_(requested_mask)
        && !R_AvfxSurfaceSnakes_ProfileReady(&s_snapshot))
        return true;                                 /* compact source needs its owner */
    return false;                                    /* resident + ready => uniform-only */
}

/* Per-face eligibility for the GLS_AVFX_SURFACE_MATERIALS statebit — computed from
 * the accepted topology class.  This only decides which faces CAN carry the shader
 * key; the metadata record supplies the authoritative class at draw time. */
/* Diagnostic: does THIS bsp face carry the evaluator, and what class is it?
 * "The client painted it" and "a fragment on it runs the evaluator" are
 * different claims; only the second one can put ink on a ceiling. */
void R_AvfxSurfaceDrawing_FaceState(int bsp_face, int *out_class, bool *out_armed)
{
    const bsp_t *bsp = gl_static.world.cache;

    if (out_class) *out_class = -1;
    if (out_armed) *out_armed = false;
    if (!bsp || !bsp->faces || bsp_face < 0 || bsp_face >= bsp->numfaces)
        return;
    if (!surfmat_ensure_class_(bsp) || !s_face_class
        || bsp_face >= s_face_class_n)
        return;
    if (out_class) *out_class = s_face_class[bsp_face];
    if (out_armed) *out_armed = R_AvfxSurfaceMaterials_WantsFace(&bsp->faces[bsp_face]);
}

bool R_AvfxSurfaceMaterials_WantsFace(const mface_t *surf)
{
    /* Bit 60 is immutable topology eligibility once this renderer session has
     * ever requested surface materials.  Never key it to mutable program readiness
     * or live master/walls/floors values: doing so made initial wall-only startup
     * miss the bit until the unrelated Floors toggle forced a later recompute.
     * FilterDrawState owns readiness/requested; the evaluator owns walls/floors. */
    if (!s_statebits_armed || !surf)
        return false;
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return false;
    if (!surfmat_ensure_class_(bsp) || !s_face_class)   /* topology-only, cheap, once/gen */
        return false;
    /* PROVE byte-range membership + stride alignment in the accepted face array
     * BEFORE deriving any index — foreign/submodel/generated pointers fail here
     * (Codex §6); never a raw pointer subtraction on an unproven pointer. */
    uintptr_t base = (uintptr_t)bsp->faces;
    uintptr_t p    = (uintptr_t)surf;
    if (p < base)
        return false;
    uintptr_t off = p - base;
    if (off % sizeof(mface_t) != 0)
        return false;
    size_t idx = off / sizeof(mface_t);
    if (idx >= (size_t)bsp->numfaces || idx >= (size_t)s_face_class_n)
        return false;
    int cls = s_face_class[idx];            /* authoritative accepted-topology class */
    /* Carry the shader key for ANY accepted static wall/floor face whenever the mold
     * master is requested — the wall/floor family is gated PER-FRAGMENT in the
     * evaluator (u_avfx_surfmat_mold.xy) so a menu walls/floors toggle is an instant
     * uniform change and never depends on an async statebit recompute (which raced
     * and produced stale/inverted coverage). */
    if (cls == 3) {
        /* A ceiling carries the evaluator only for the two families that own a
         * ceiling lane — Drawing and Surface Coverings — and only while that
         * lane is on.  No accepted family looks at class 3, so arming it costs
         * them nothing and changes none of their pixels. */
        return s_snapshot.drawing_ceilings
            || s_snapshot.coverings[0].ceilings
            || s_snapshot.coverings[1].ceilings;
    }
    return (cls == 1 || cls == 2);
}

/* Loading-time resource preparation (called from the named shader-prewarm step,
 * NOT the frame loop). Builds the current map's metadata generation when
 * configured; a failure keeps the original BSP material. Sidecar VBOs + shader
 * evaluator are added in later increments, so this never advertises READY yet. */
static bool surfmat_needs_arrays_(uint32_t mask);
static bool surfmat_resources_ready_(void);

void R_AvfxSurfaceMaterials_PrepareGeneration(void)
{
    if (!R_AvfxSurfaceMaterials_Requested()) {
        s_state = R_SURFMAT_OFF;
        return;
    }
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces) {
        s_state = R_SURFMAT_PREPARING;      /* no static world yet */
        return;
    }
    /* Resources: map-independent material arrays + map-keyed metadata + sidecar,
     * all from the retained final face ranges. Atomic READY additionally needs the
     * linked evaluator programs (later increment), so stay PREPARING for now. */
    bool packed = surfmat_pack_arrays_(s_snapshot.requested_family_mask);
    bool ok = (packed || !surfmat_needs_arrays_(s_snapshot.requested_family_mask))
           && surfmat_build_meta_(bsp)
           && surfmat_build_sidecar_(bsp);

    if (ok) {
        /* Decide ownership before resolving/linking the evaluator.  Initial
         * state-key prewarm may already have compiled the compact fixed-Snake
         * profile; if the geometric owner fails here, allocate and compile a
         * distinct full-analytic slot in this same loading context. */
        bool omit_crawlers = surfmat_omit_analytic_crawlers_(
            s_snapshot.requested_family_mask);
        bool snakes_ok = R_AvfxSurfaceSnakes_Prepare(&s_snapshot);
        if (omit_crawlers && !snakes_ok) {
            s_force_analytic_crawlers = true;
            Com_EPrintf("AVFX surface materials: geometric Snakes unavailable; "
                        "using complete analytic Crawlers fallback\n");
        }
        /* Do not compile a made-up representative program here.  The named
         * loading owner immediately follows this resource stage with one real
         * GL_Flush3D material batch.  That draw owns the exact production bits,
         * output layout and ANGLE backend executable; its scoped handshake below
         * is the sole place allowed to publish program readiness. */
        s_programs_linked = surfmat_programs_ready_for_(
            s_snapshot.requested_family_mask);
    }
    /* READY is diagnostic state only.  The draw seam below owns the actual
     * truth from concrete resources plus linked programs; never introduce a
     * second boolean latch that can disagree with them. */
    const bool programs_ok = surfmat_programs_ready_for_(
        s_snapshot.requested_family_mask);
    s_state = (ok && programs_ok) ? R_SURFMAT_READY
            : ok                       ? R_SURFMAT_PREPARING
            :                            R_SURFMAT_FAILED;

    /* A first mid-map cold enable arms the stable topology seam only after the
     * original world bake, so rebuild once in this loading/warmup context.  Normal
     * startup was already armed before registration; later toggles keep the bit. */
    if (ok) {
        extern void R_RecomputeWorldSurfaceStatebits(void);
        R_RecomputeWorldSurfaceStatebits();
        /* Patch geometry may already be READY because generic architecture
         * tessellation was enabled before Surface Materials.  Attach the
         * metadata lane now; Brick must not be the accidental initializer. */
        Q2PX_BspTess_RefreshSurfaceMaterialSidecar();
    }
}

bool R_AvfxSurfaceMaterials_BeginProgramWarmDraw(bool bloom_output,
                                                 uint32_t replay_family,
                                                 bool force_no_depth_mrt,
                                                 bool force_alpha_overlay)
{
    const bool post_replay = replay_family == SURFMAT_REPLAY_POST_COVERINGS;
    const bool replay = replay_family == SURFMAT_FAMILY_CRAWLERS
                     || replay_family == SURFMAT_FAMILY_COVERINGS
                     || post_replay;
    const uint32_t mask = post_replay
        ? surfmat_post_requested_mask_(s_snapshot.requested_family_mask)
        : replay ? replay_family
        : surfmat_base_requested_mask_(s_snapshot.requested_family_mask);
    if (s_program_warm_draw_active || s_coverings_replay_pass
        || s_post_replay_pass || s_crawlers_replay_pass
        || (replay && !surfmat_split_replays_())
        || !(s_snapshot.requested_family_mask & mask)
        || !surfmat_effective_analytic_mask_(mask)
        || !surfmat_resources_ready_())
        return false;
    /* The loading heartbeat may repaint while ANGLE spends tens of seconds
     * materialising this program.  A repaint can refresh a forced-post
     * keepalive between two texture batches of the SAME GL_DrawSolidFaces
     * call.  Without this latch one exact warm draw compiled both COLOR0 and
     * COLOR0+COLOR1 variants (about 90 s each on D3D11).  Snapshot the output
     * layout chosen by GL_BindFramebuffer and keep every batch in this one
     * production draw on it.  Normal gameplay never enters this scope. */
    s_program_warm_draw_bloom = bloom_output;
    s_program_warm_force_no_depth_mrt = force_no_depth_mrt;
    s_program_warm_base_overlay = !replay && surfmat_split_replays_();
    s_program_warm_force_alpha_overlay = force_alpha_overlay;
    s_program_warm_draw_mask = mask;
    s_coverings_replay_pass = replay_family == SURFMAT_FAMILY_COVERINGS;
    s_post_replay_pass = post_replay;
    s_crawlers_replay_pass = replay_family == SURFMAT_FAMILY_CRAWLERS;
    if (s_crawlers_replay_pass || s_post_replay_pass) {
        s_program_warm_saved_crawler_top =
            gls.u_block.avfx_surfmat_cracks4[1];
        gls.u_block.avfx_surfmat_cracks4[1] = s_post_replay_pass ? 2.0f : 1.0f;
        gls.u_block_dirty = true;
    }
    s_program_warm_draw_active = true;
    Com_DDPrintf("AVFX surface materials: warm draw BEGIN layout=%d mask=0x%x\n",
                 bloom_output ? 1 : 0, mask);
    return true;
}

bool R_AvfxSurfaceMaterials_EndProgramWarmDraw(glStateBits_t actual_state,
                                               bool drew_material)
{
    if (!s_program_warm_draw_active)
        return false;
    Com_DDPrintf("AVFX surface materials: warm draw END state=0x%llx\n",
                 (unsigned long long)actual_state);
    s_program_warm_draw_active = false;
    s_program_warm_draw_bloom = false;
    s_program_warm_force_no_depth_mrt = false;
    s_program_warm_base_overlay = false;
    s_program_warm_force_alpha_overlay = false;
    const uint32_t mask = s_program_warm_draw_mask;
    const bool coverings_pass = s_coverings_replay_pass;
    const bool post_pass = s_post_replay_pass;
    const bool crawlers_pass = s_crawlers_replay_pass;
    s_program_warm_draw_mask = 0;
    s_coverings_replay_pass = false;
    s_post_replay_pass = false;
    s_crawlers_replay_pass = false;
    if (crawlers_pass || post_pass) {
        gls.u_block.avfx_surfmat_cracks4[1] =
            s_program_warm_saved_crawler_top;
        gls.u_block_dirty = true;
    }

    if (!drew_material || !(actual_state & GLS_AVFX_SURFACE_MATERIALS)
        || !GL_ShaderProgramExists(actual_state)) {
        s_programs_linked = false;
        s_state = R_SURFMAT_PREPARING;
        Com_EPrintf("AVFX surface materials: exact production evaluator failed to link; "
                    "surface materials stay inert\n");
        return false;
    }

    const unsigned slot = (unsigned)((actual_state & GLS_SURFMAT_MODE_MASK)
                                     >> GLS_SURFMAT_MODE_SHIFT);
    const bool omit = surfmat_omit_analytic_crawlers_(mask);
    if (R_AvfxSurfaceMaterials_SlotFamilyMask(slot) != mask
        || R_AvfxSurfaceMaterials_SlotOmitsAnalyticCrawlers(slot) != omit) {
        s_programs_linked = false;
        s_state = R_SURFMAT_PREPARING;
        Com_EPrintf("AVFX surface materials: exact evaluator/profile mismatch; "
                    "surface materials stay inert\n");
        return false;
    }

    const bool was_ready = surfmat_one_program_ready_for_(mask);
    if (coverings_pass) {
        s_coverings_program_ready_state = actual_state;
        s_coverings_program_ready = true;
    } else if (post_pass) {
        s_post_program_ready_state = actual_state;
        s_post_program_ready_family_mask = mask;
        s_post_program_ready = true;
    } else if (crawlers_pass) {
        s_crawlers_program_ready_state = actual_state;
        s_crawlers_program_ready = true;
    } else {
        const int ws = (actual_state & GLS_WORLD_STYLE) ? 1 : 0;
        s_programs_ready_family_mask[ws] = mask;
        s_programs_ready_omit_crawlers[ws] = omit;
        s_programs_ready_state[ws] = actual_state;
        s_programs_ready[ws] = true;
    }
    s_programs_linked = surfmat_programs_ready_for_(
        s_snapshot.requested_family_mask);
    s_state = s_programs_linked ? R_SURFMAT_READY : R_SURFMAT_PREPARING;
    if (!was_ready)
        Com_Printf("AVFX surface materials: exact production evaluator LINKED, "
                   "family generation READY\n");
    return true;
}

/* Normalize the output-layout identity at the ONE shader-key seam.  Filtering
 * tess.flags alone is insufficient: state can be re-derived by binder/cache/
 * post-draw paths while the loading heartbeat repaints.  This helper is active
 * only inside the authorized real BSP warm draw; ordinary runtime state is
 * returned byte-identically. */
glStateBits_t R_AvfxSurfaceMaterials_ProgramWarmShaderState(glStateBits_t state)
{
    if (!s_program_warm_draw_active
        || !(state & GLS_AVFX_SURFACE_MATERIALS))
        return state;
    if (s_program_warm_draw_bloom)
        state |= GLS_BLOOM_GENERATE;
    else
        state &= ~GLS_BLOOM_GENERATE;
    /* The first visible EGL frame can legitimately start before a depth-MRT
     * consumer publishes its keepalive, even when the loading snapshot still
     * had that consumer alive.  ANGLE materializes those two D3D pixel-output
     * layouts independently.  The named warm draw therefore makes one exact
     * no-depth replay while the loading screen is still presented. */
    if (s_program_warm_force_no_depth_mrt)
        state &= ~GLS_AVFX_VOLFOG_DEPTH_MRT;
    return state;
}

/* Diagnostic only: -1 outside the loading-only exact production draw, 0 for
 * COLOR0, 1 for COLOR0+COLOR1.  This is read only on a rare material-program
 * cache miss, so it adds no work to ordinary draws. */
int R_AvfxSurfaceMaterials_ProgramWarmShaderLayout(void)
{
    return s_program_warm_draw_active ? (s_program_warm_draw_bloom ? 1 : 0) : -1;
}

/* Called at the tail of upload_world_surfaces() (after the final vertex
 * count/upload). Keeps the sidecar aligned to gl_static.world.numverts across
 * GL_RebuildWorldSurfaces AND the direct GL_RebuildLighting re-upload. Zero work
 * when the subsystem is not requested; frees a now-stale sidecar. */
void R_AvfxSurfaceMaterials_WorldUploaded(void)
{
    R_AvfxSurfaceSnakes_WorldUploaded();
    if (!R_AvfxSurfaceMaterials_Requested()) {
        surfmat_free_sidecar_();
        return;
    }
    const bsp_t *bsp = gl_static.world.cache;
    if (bsp && bsp->faces)
        surfmat_build_sidecar_(bsp);
}

/* Map teardown / world-buffer free: drop the map-keyed sidecar + metadata (both
 * are aligned to the world buffer / topology generation just freed). The resolved
 * snapshot and cvars are unaffected. */
void R_AvfxSurfaceMaterials_FreeWorldResources(void)
{
    R_AvfxEnvironment_Reset();
    R_AvfxSurfaceSnakes_FreeWorld();
    surfmat_free_sidecar_();
    surfmat_free_meta_();
    s_prep_request_latched = false;
    s_prep_request_world = NULL;
    s_prep_request_nverts = 0;
    if (s_state == R_SURFMAT_READY || s_state == R_SURFMAT_FAILED)
        s_state = R_SURFMAT_PREPARING;
}

/* Set true ONLY when the linked evaluator programs for the required WGL/EGL
 * permutations exist (FS increment). Until then the draw filter always strips bit
 * 60, so Begin/End do zero material work and GL_Flush3D behaves exactly as accepted. */
static bool s_slot14_divisor_set;

/* Atomic READY resources (Codex §7/§8): map-independent arrays + map-keyed metadata
 * + a sidecar aligned to the CURRENT final vertex count on the REAL world VBO (no
 * compacted client-array fallback whose GL_CopyVerts renumbering breaks global ids).
 * Program readiness is separate (s_programs_ready). */
/* Drawing is the first family that owns NO material bundle: its pixels come
 * from the per-map page atlas, not from a packed .avsm array.  Readiness was
 * written when every family brought arrays, so a Drawing-only request left
 * s_arrays_loaded false, the draw seam stripped bit 60, and the evaluator
 * never ran at all — valid strokes, zero pixels.  Require the arrays only
 * when a requested family actually samples them. */
static bool surfmat_needs_arrays_(uint32_t mask)
{
    return (mask & ~(uint32_t)SURFMAT_FAMILY_DRAWING) != 0u;
}

static bool surfmat_arrays_ok_(void)
{
    return !surfmat_needs_arrays_(s_snapshot.requested_family_mask)
        || s_arrays_loaded;
}

/* Actual current-world resource truth, parameterised by the requested mask so
 * NeedsPreparation can evaluate the new live cvars before they become the next
 * published snapshot.  The client-array fallback is excluded by the caller and
 * by the draw gate: this sidecar is an integer attribute on the real world VBO. */
static bool surfmat_world_resources_ready_for_(uint32_t requested_mask)
{
    const bsp_t *bsp = gl_static.world.cache;
    return requested_mask != 0
        && bsp && bsp->faces
        && (!surfmat_needs_arrays_(requested_mask) || s_arrays_loaded)
        && s_meta_tex
        && s_face_class
        && s_face_class_n == bsp->numfaces
        && s_sidecar_vbo
        && s_sidecar_nverts == gl_static.world.numverts;
}

static bool surfmat_resources_ready_(void)
{
    return s_snapshot.requested
        && surfmat_arrays_ok_()
        && surfmat_world_resources_ready_for_(
               s_snapshot.requested_family_mask)
        && gl_static.world.vertices == NULL;     /* real VBO, not client-array fallback */
}

/* Whether the WGL patch face-id sidecar is built + attached to the patch VAO for the
 * current generation — owned/reported by the tess module (q2prox_bsp_tess.c §4). */
static bool s_patch_sidecar_ready;
void R_AvfxSurfaceMaterials_SetPatchSidecarReady(bool ready) { s_patch_sidecar_ready = ready; }

/* Eligibility-gated record id for a patch control point's BSP face (0 = inactive).
 * The tess module fills its per-CP sidecar with this. */
uint32_t R_AvfxSurfaceMaterials_PatchFaceRecord(int bfi)
{
    if (!surfmat_ensure_class_(gl_static.world.cache) || !s_face_class)
        return 0;
    if (bfi < 0 || bfi >= s_face_class_n || s_face_class[bfi] == 0)
        return 0;
    return (uint32_t)(bfi + 1);
}

/* Strip bit 60 from a LOCAL draw-state copy unless a complete generation is drawable
 * on THIS path. tess.flags is never mutated. Shared arrays + metadata + programs are
 * required either way; ordinary needs its sidecar on the real world VBO, patch needs
 * its own attached sidecar (Codex §7/§8). */
glStateBits_t R_AvfxSurfaceMaterials_FilterDrawState(glStateBits_t state, bool is_patch)
{
    if (s_egl_opaque_underlay_pass)
        return state & ~GLS_AVFX_SURFACE_MATERIALS;
    if (!(state & GLS_AVFX_SURFACE_MATERIALS))
        return state;
    const uint32_t active_mask = surfmat_active_shader_mask_();
    if (!surfmat_effective_analytic_mask_(active_mask))
        return state & ~GLS_AVFX_SURFACE_MATERIALS;
    const bool active_program_ready = s_post_replay_pass
        ? surfmat_post_program_ready_for_(active_mask)
        : surfmat_one_program_ready_for_(active_mask);
    bool ok = (active_program_ready
               || s_program_warm_draw_active)
           && s_snapshot.requested
           && surfmat_arrays_ok_() && s_meta_tex && s_face_class
           && (is_patch ? s_patch_sidecar_ready : surfmat_resources_ready_());
    if (!ok)
        return state & ~GLS_AVFX_SURFACE_MATERIALS;   /* original BSP material */
    if (s_coverings_replay_pass || s_post_replay_pass) {
        /* Compact Coverings is a premultiplied final BSP overlay.  It preserves
         * the already-written opaque alpha marker, reads depth, never owns it,
         * and cannot leak through a later BSP model or mirror occluder. */
        state &= ~GLS_BLEND_MASK;
        state |= GLS_BLEND_PREMULT_OVER | GLS_DEPTHMASK_FALSE;
    }
    if (s_snow_top_pass || s_crawlers_replay_pass) {
        /* The snow material already owns colour below us and the original world
         * owns depth.  Replay only the wildlife silhouette with ordinary alpha
         * blending and without becoming a new occluder. */
        state &= ~GLS_BLEND_MASK;
        state |= GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE;
    }
    /* The normal EGL base evaluator is never an opaque depth owner: stock BSP
     * is drawn first, then Surface Materials replays equal-depth fragments
     * read-only.  ANGLE/D3D11 materializes that pipeline independently from the
     * opaque state.  Warm both base-overlay signatures while the preparation
     * screen is still visible; otherwise the first real scene pays the driver
     * cost behind a black handoff (depth-only surfaces use 0x1, alpha-bearing
     * surfaces use 0x9 in the low pipeline bits). */
    if (s_program_warm_base_overlay) {
        state |= GLS_DEPTHMASK_FALSE;
        if (s_program_warm_force_alpha_overlay) {
            state &= ~GLS_BLEND_MASK;
            state |= GLS_BLEND_BLEND;
        }
    }
    if (s_egl_material_overlay_pass)
        state |= GLS_DEPTHMASK_FALSE;

    /* One stable receiver program for both runtime flashlight states.  Surface
     * Materials programs are the largest world shaders in the renderer; making
     * the flashlight bit follow the current toggle caused the first press after
     * every cold start/backend switch to compile three giant variants on the
     * render thread.  Their flashlight uniforms are already a runtime no-op
     * while the light is off, so keep the capable key warm and reuse it when the
     * player toggles the light.  The EGL opaque underlay returned above with the
     * material bit stripped and therefore remains the ordinary cheap program. */
    state |= GLS_AVFX_FLASHLIGHT_WORLD;
    /* Bake the pass-local family slot into the state BEFORE GL_StateBits performs
     * its outer raw-state equality check.  Leaving the slot to the later shader
     * resolver meant two ordered EGL replays with identical ordinary bits
     * (base-alpha -> Crawlers, Coverings -> Post) looked equal to that cache, so
     * the backend callback was skipped and the preceding family's program stayed
     * physically bound.  The later central resolver remains the one authority
     * and is idempotent: it clears/reapplies this same explicit slot. */
    return R_AvfxSurfaceMaterials_ResolveShaderState(state, active_mask);
}

bool R_AvfxSurfaceMaterials_BeginEglOpaqueUnderlay(void)
{
    if (!surfmat_split_replays_() || !s_have || !s_snapshot.requested
        || s_state != R_SURFMAT_READY
        || !surfmat_base_requested_mask_(s_snapshot.requested_family_mask)
        || s_coverings_replay_pass || s_post_replay_pass || s_crawlers_replay_pass
        || s_snow_top_pass || s_program_warm_draw_active
        || s_egl_opaque_underlay_pass || s_egl_material_overlay_pass)
        return false;
    s_egl_opaque_underlay_pass = true;
    return true;
}

void R_AvfxSurfaceMaterials_EndEglOpaqueUnderlay(void)
{
    s_egl_opaque_underlay_pass = false;
}

void R_AvfxSurfaceMaterials_BeginEglMaterialOverlay(void)
{
    s_egl_material_overlay_pass = true;
}

void R_AvfxSurfaceMaterials_EndEglMaterialOverlay(void)
{
    s_egl_material_overlay_pass = false;
}

/* World appearance: the Coverings, Post, Crawlers and snow-top replays are
 * overlay layers drawn over the already styled base; they keep their colour. */
bool R_AvfxSurfaceMaterials_OverlayReplayActive(void)
{
    return s_coverings_replay_pass || s_post_replay_pass
        || s_crawlers_replay_pass || s_snow_top_pass;
}

/* Begin the private material bind for a filtered batch that kept bit 60. Returns
 * true iff the ordinary slot-14 attribute was bound (so End disables exactly it;
 * the patch attribute is owned permanently by the patch VAO). */
bool R_AvfxSurfaceMaterials_BeginBspDraw(glStateBits_t filtered_state, bool is_patch)
{
    if (!(filtered_state & GLS_AVFX_SURFACE_MATERIALS))
        return false;

    GL_BindTextureArray(SURFMAT_TMU_ALBEDO, s_albedo_arr);
    GL_BindTextureArray(SURFMAT_TMU_NORMAL, s_normal_arr);
    R_AvfxEnvironment_Bind();
    GL_BindTexture(SURFMAT_TMU_METADATA, s_meta_tex);
    /* Drawing's page atlas goes to the PASS-LOCAL world alias, bound at this
     * one seam.  Unit 7 is only ever WRITTEN as an extra MRT output by the
     * world program, so borrowing it for a sampler here cannot collide, and no
     * neighbouring pass sees a global bind it did not ask for. */
    if (s_draw_have)
        GL_BindTextureArray(SURFMAT_TMU_DRAWING_WORLD, s_draw_atlas);

    if (is_patch)
        return false;   /* patch face-id lives permanently in the dedicated patch VAO */

    GL_BindBuffer(GL_ARRAY_BUFFER, s_sidecar_vbo);
    qglVertexAttribIPointer(VERT_ATTR_SURFMAT_FACE_ID, 1, GL_UNSIGNED_INT,
                            sizeof(uint32_t), VBO_OFS(0));
    if (!s_slot14_divisor_set) {                 /* set once, never toggled per batch */
        qglVertexAttribDivisor(VERT_ATTR_SURFMAT_FACE_ID, 0);
        s_slot14_divisor_set = true;
    }
    qglEnableVertexAttribArray(VERT_ATTR_SURFMAT_FACE_ID);
    /* Restore the known ordinary world VBO binding so real GL state + engine cache
     * agree before the draw (Codex §3.2). */
    GL_BindBuffer(GL_ARRAY_BUFFER, gl_static.world.buffer);
    return true;
}

bool R_AvfxSurfaceMaterials_BindPatchMetadata(int tmu)
{
    if (!surfmat_one_program_ready_for_(surfmat_active_shader_mask_())
        || !s_snapshot.requested || !s_meta_tex
        || !s_patch_sidecar_ready || tmu < 0 || tmu >= MAX_TMUS)
        return false;
    GL_BindTexture(tmu, s_meta_tex);
    /* The receiver reads the SAME published revision as the direct view — it
     * binds the resident atlas, it never advances or rebuilds anything.  Its
     * own free local alias, because unit 7 is not free in this program. */
    if (s_draw_have)
        GL_BindTextureArray(SURFMAT_TMU_DRAWING_MIRROR, s_draw_atlas);
    return true;
}

/* The ONE restore boundary — disables ONLY slot 14 after the whole draw branch.
 * gls.array_bits is untouched (it owns standard attrs 0..3); no broad VA teardown. */
void R_AvfxSurfaceMaterials_EndBspDraw(bool ordinary_attr_bound)
{
    if (ordinary_attr_bound)
        qglDisableVertexAttribArray(VERT_ATTR_SURFMAT_FACE_ID);
}

/* Compact Surface Materials replays consume world-space BSP vertices, but the
 * direct-view seam runs after GL_DrawEntities(bmodels).  That leaves both the
 * current entity owner and the uploaded model/view transform pointing at the
 * last door/lift/rotating brush model.  Reusing that transform makes the world
 * replay orbit with the brush model and paints displaced copies into the sky
 * on ANGLE/EGL.  This is the same stale-matrix class already fixed in the snow
 * material and flat-overlay paths; keep the reset inside the replay owner so
 * direct, reflected and snow-top callers cannot diverge again. */
static void surfmat_prepare_world_replay_(void)
{
    extern const GLfloat gl_identity[16];

    glr.ent = &gl_world;
    GL_SetEntityAxis();
    GL_LoadMatrix(glr.viewmatrix);
    memcpy(gls.u_block.m_model, gl_identity, sizeof(gls.u_block.m_model));
    gls.u_block_dirty = true;
    GL_LoadUniforms();
    GL_RestoreEngineVertexArrays();
    GL_BindArrays(VA_3D);
}

void R_AvfxSurfaceMaterials_DrawCoverings(void)
{
    if (!surfmat_split_replays_())
        return;
    const bool warm = s_program_warm_draw_active
        && s_program_warm_draw_mask == SURFMAT_FAMILY_COVERINGS
        && s_coverings_replay_pass;
    if (!warm) {
        if (!s_snapshot.requested
            || !(s_snapshot.requested_family_mask & SURFMAT_FAMILY_COVERINGS)
            || !surfmat_one_program_ready_for_(SURFMAT_FAMILY_COVERINGS)
            || !surfmat_resources_ready_())
            return;
        s_coverings_replay_pass = true;
    }

    bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0) {
        if (!warm)
            s_coverings_replay_pass = false;
        return;
    }

    GL_ClearSolidFaces();
    int queued = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *face = &bsp->faces[i];
        if (face->drawframe != glr.drawframe)
            continue;
        if (face->drawflags & (SURF_NODRAW | SURF_TRANS_MASK | SURF_SKY))
            continue;
        if (!(face->statebits & GLS_AVFX_SURFACE_MATERIALS))
            continue;
        GL_AddSolidFaceReplay(face);
        queued++;
    }

    if (queued) {
        /* The base BSP (and any intervening brush models in the direct view)
         * already owns depth.  Replay identical visible geometry read-only;
         * the filtered state selects premultiplied src-over and the compact
         * Coverings-only program. */
        surfmat_prepare_world_replay_();
        qglEnable(GL_DEPTH_TEST);
        qglDepthFunc(GL_LEQUAL);
        qglDepthMask(GL_FALSE);
        GL_DrawSolidFaces();
        GL_Flush3D();
    }

    if (!warm)
        s_coverings_replay_pass = false;
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

void R_AvfxSurfaceMaterials_DrawPostCoverings(void)
{
    const uint32_t post_mask = surfmat_post_requested_mask_(
        s_snapshot.requested_family_mask);
    if (!post_mask || !s_snapshot.requested
        || !surfmat_post_program_ready_for_(post_mask)
        || !surfmat_resources_ready_())
        return;

    bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return;

    const float compositor_scope = gls.u_block.avfx_surfmat_cracks4[1];
    gls.u_block.avfx_surfmat_cracks4[1] = 2.0f;
    gls.u_block_dirty = true;
    s_post_replay_pass = true;

    GL_ClearSolidFaces();
    int queued = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *face = &bsp->faces[i];
        if (face->drawframe != glr.drawframe)
            continue;
        if (face->drawflags & (SURF_NODRAW | SURF_TRANS_MASK | SURF_SKY))
            continue;
        if (!(face->statebits & GLS_AVFX_SURFACE_MATERIALS))
            continue;
        GL_AddSolidFaceReplay(face);
        queued++;
    }

    if (queued) {
        surfmat_prepare_world_replay_();
        qglEnable(GL_DEPTH_TEST);
        qglDepthFunc(GL_LEQUAL);
        qglDepthMask(GL_FALSE);
        GL_DrawSolidFaces();
        GL_Flush3D();
    }

    s_post_replay_pass = false;
    gls.u_block.avfx_surfmat_cracks4[1] = compositor_scope;
    gls.u_block_dirty = true;
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

void R_AvfxSurfaceMaterials_DrawCrawlers(void)
{
    if (!surfmat_split_replays_()
        || !s_snapshot.requested
        || !(surfmat_effective_analytic_mask_(
                 s_snapshot.requested_family_mask)
             & SURFMAT_FAMILY_CRAWLERS)
        || !surfmat_one_program_ready_for_(SURFMAT_FAMILY_CRAWLERS)
        || !surfmat_resources_ready_())
        return;

    bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return;

    const float compositor_scope = gls.u_block.avfx_surfmat_cracks4[1];
    gls.u_block.avfx_surfmat_cracks4[1] = 1.0f;
    gls.u_block_dirty = true;
    s_crawlers_replay_pass = true;

    GL_ClearSolidFaces();
    int queued = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *face = &bsp->faces[i];
        if (face->drawframe != glr.drawframe)
            continue;
        if (face->drawflags & (SURF_NODRAW | SURF_TRANS_MASK | SURF_SKY))
            continue;
        if (!(face->statebits & GLS_AVFX_SURFACE_MATERIALS))
            continue;
        GL_AddSolidFaceReplay(face);
        queued++;
    }

    if (queued) {
        surfmat_prepare_world_replay_();
        qglEnable(GL_DEPTH_TEST);
        qglDepthFunc(GL_LEQUAL);
        qglDepthMask(GL_FALSE);
        GL_DrawSolidFaces();
        GL_Flush3D();
    }

    s_crawlers_replay_pass = false;
    gls.u_block.avfx_surfmat_cracks4[1] = compositor_scope;
    gls.u_block_dirty = true;
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

void R_AvfxSurfaceMaterials_DrawGeometry(void)
{
    bool material_ready = surfmat_snake_material_ready_();
    if (s_have && material_ready)
        R_AvfxSurfaceSnakes_Draw(&s_snapshot,
                                s_albedo_arr, s_normal_arr,
                                s_fam_layer_base[5] + s_fam_layer_count[5] - 1,
                                material_ready);
}

void R_AvfxSurfaceMaterials_DrawSnowTopWildlife(bool snow_material_visible)
{
    if (!snow_material_visible
        || !surfmat_programs_ready_for_(s_snapshot.requested_family_mask)
        || !s_snapshot.requested
        || !s_arrays_loaded || !s_meta_tex || !surfmat_resources_ready_())
        return;
    if (!(surfmat_effective_analytic_mask_(s_snapshot.requested_family_mask)
          & SURFMAT_FAMILY_CRAWLERS)
        || (!s_snapshot.crawlers_walls && !s_snapshot.crawlers_floors))
        return;

    bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return;

    /* Use the exact accepted snow-material face inventory.  Rewalking all BSP
     * faces would put creatures over surfaces that are not snow-covered; using
     * the material list also keeps the cost bounded by actual snow coverage. */
    extern int CL_AVFX_GetMaterialFaceIndices(const int **out_idx,
                                              const float **out_alpha_mul);
    const int *snow_faces = NULL;
    const int snow_count = CL_AVFX_GetMaterialFaceIndices(&snow_faces, NULL);
    if (snow_count <= 0 || !snow_faces)
        return;

    GL_ClearSolidFaces();
    int queued = 0;
    for (int i = 0; i < snow_count; i++) {
        const int fi = snow_faces[i];
        if (fi < 0 || fi >= bsp->numfaces)
            continue;
        mface_t *face = &bsp->faces[fi];
        if (face->drawframe != glr.drawframe)
            continue;
        if (face->drawflags & (SURF_NODRAW | SURF_TRANS_MASK))
            continue;
        if (!(face->statebits & GLS_AVFX_SURFACE_MATERIALS))
            continue;
        GL_AddSolidFaceReplay(face);
        queued++;
    }
    if (!queued)
        return;

    /* Disable every non-wildlife family only for this replay.  The shader still
     * runs the one canonical crawler evaluator (including captured feeder
     * identities), so roaming and corpse-bound creatures cannot diverge. */
    const float mold = gls.u_block.avfx_surfmat_params[0];
    const float water = gls.u_block.avfx_surfmat_water[0];
    const float green_w = gls.u_block.avfx_surfmat_green[0];
    const float green_f = gls.u_block.avfx_surfmat_green[1];
    const float cracks_w = gls.u_block.avfx_surfmat_cracks0[0];
    const float cracks_f = gls.u_block.avfx_surfmat_cracks0[1];
    const float compositor_scope = gls.u_block.avfx_surfmat_cracks4[1];
    const float brick_w = gls.u_block.avfx_surfmat_brick0[0];
    const float brick_f = gls.u_block.avfx_surfmat_brick0[1];
    const float brick_geo = gls.u_block.avfx_surfmat_brick4[2];

    gls.u_block.avfx_surfmat_params[0] = 0.0f;
    gls.u_block.avfx_surfmat_water[0] = 0.0f;
    gls.u_block.avfx_surfmat_green[0] = 0.0f;
    gls.u_block.avfx_surfmat_green[1] = 0.0f;
    gls.u_block.avfx_surfmat_cracks0[0] = 0.0f;
    gls.u_block.avfx_surfmat_cracks0[1] = 0.0f;
    gls.u_block.avfx_surfmat_brick0[0] = 0.0f;
    gls.u_block.avfx_surfmat_brick0[1] = 0.0f;
    gls.u_block.avfx_surfmat_brick4[2] = 0.0f;
    gls.u_block.avfx_surfmat_cracks4[1] = 1.0f;
    gls.u_block_dirty = true;
    s_snow_top_pass = true;
    s_crawlers_replay_pass = surfmat_split_replays_();

    surfmat_prepare_world_replay_();
    qglDepthFunc(GL_LEQUAL);
    qglEnable(GL_DEPTH_TEST);
    qglDepthMask(GL_FALSE);
    qglEnable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(-1.25f, -1.25f);
    /* GL_DrawSolidFaces consumes the ordinary world VA layout.  At this late
     * seam the preceding BSP-model pass may have deliberately left VA_NONE;
     * bind the owner explicitly instead of relying on stale renderer state. */
    GL_DrawSolidFaces();
    GL_Flush3D();

    s_snow_top_pass = false;
    s_crawlers_replay_pass = false;
    gls.u_block.avfx_surfmat_params[0] = mold;
    gls.u_block.avfx_surfmat_water[0] = water;
    gls.u_block.avfx_surfmat_green[0] = green_w;
    gls.u_block.avfx_surfmat_green[1] = green_f;
    gls.u_block.avfx_surfmat_cracks0[0] = cracks_w;
    gls.u_block.avfx_surfmat_cracks0[1] = cracks_f;
    gls.u_block.avfx_surfmat_brick0[0] = brick_w;
    gls.u_block.avfx_surfmat_brick0[1] = brick_f;
    gls.u_block.avfx_surfmat_brick4[2] = brick_geo;
    gls.u_block.avfx_surfmat_cracks4[1] = compositor_scope;
    gls.u_block_dirty = true;

    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LESS);
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
}

void R_AvfxSurfaceMaterials_WildlifeContact(q2px_wildlife_contact_kind_t kind,
                                            const vec3_t start,
                                            const vec3_t end,
                                            float radius, float strength,
                                            uint32_t effects)
{
    if (!s_have || !(s_snapshot.requested_family_mask & SURFMAT_FAMILY_CRAWLERS))
        return;
    bool enabled = false;
    switch (kind) {
    case Q2PX_WILDLIFE_CONTACT_WEAPON:    enabled = s_snapshot.crawlers_contact_weapons; break;
    case Q2PX_WILDLIFE_CONTACT_LAVA:      enabled = s_snapshot.crawlers_contact_lava; break;
    case Q2PX_WILDLIFE_CONTACT_METEOR:    enabled = s_snapshot.crawlers_contact_meteors; break;
    case Q2PX_WILDLIFE_CONTACT_LIGHTNING: enabled = s_snapshot.crawlers_contact_lightning; break;
    }
    if (enabled)
        R_AvfxSurfaceSnakes_Contact(kind, start, end, radius, strength,
                                    effects);
}

bool R_AvfxSurfaceMaterials_PopWildlifeEvent(r_avfx_wildlife_event_t *out)
{
    return R_AvfxSurfaceSnakes_PopEvent(out);
}

int R_AvfxSurfaceMaterials_CopySnakeSurfaceContacts(
    r_avfx_snake_surface_contact_t *out, int capacity)
{
    return R_AvfxSurfaceSnakes_CopySurfaceContacts(out, capacity);
}

/* --- local-SP Snake combat: the ONE public door into the private module ----
 *
 * The combat service deliberately does NOT re-gate on the Wildlife contact
 * booleans.  A style/contact sub-option is not a gate for a different feature
 * (Q2PRO-X: "a style sub-option is not a gate"), and the combat master plus the
 * geometric-Snake requirement already decide everything.  What it DOES require
 * is a published Surface Materials snapshot carrying the Crawlers family: with
 * no Visual Snake in the world there is nothing to fight. */
int R_AvfxSurfaceMaterials_ServiceSnakeCombat(
        const r_avfx_snake_combat_request_t *req,
        r_avfx_snake_combat_candidate_t *out, int capacity)
{
    if (!s_have || !(s_snapshot.requested_family_mask & SURFMAT_FAMILY_CRAWLERS)) {
        R_AvfxSurfaceSnakes_ResetCombat();
        return 0;
    }
    return R_AvfxSurfaceSnakes_ServiceCombat(&s_snapshot, req, out, capacity);
}

void R_AvfxSurfaceMaterials_ApplySnakeCombatOutcome(
        const q2px_snake_outcome_t *outcome)
{
    R_AvfxSurfaceSnakes_ApplyCombatOutcome(outcome);
}

void R_AvfxSurfaceMaterials_ResetSnakeCombat(void)
{
    R_AvfxSurfaceSnakes_ResetCombat();
}

void R_AvfxSurfaceMaterials_SnakeCombatInfo(int *out_services, int *out_candidates,
                                           int *out_engaged, int *out_targets,
                                           int *out_strikes, int *out_deaths,
                                           unsigned *out_service_us)
{
    R_AvfxSurfaceSnakes_CombatInfo(out_services, out_candidates, out_engaged,
                                   out_targets, out_strikes, out_deaths,
                                   out_service_us);
}

void R_AvfxSurfaceMaterials_SnakeCombatPressure(int *out_eligible,
                                               unsigned *out_pin_dropped,
                                               int *out_budget)
{
    R_AvfxSurfaceSnakes_CombatPressure(out_eligible, out_pin_dropped, out_budget);
}

void R_AvfxSurfaceMaterials_SnakeCombatStarvation(int *out_seen, int *out_starved,
                                                  float *out_worst_wu)
{
    R_AvfxSurfaceSnakes_CombatStarvation(out_seen, out_starved, out_worst_wu);
}

void R_AvfxSurfaceMaterials_Shutdown(void)
{
    R_AvfxEnvironment_Reset();
    /* Total renderer teardown / vid_restart / backend switch: the GL context (and
     * every texture/buffer/program name) dies, but this module's file-static ids
     * and latches survive the process.  Release the GL objects AND clear EVERY
     * "already built" latch, or the next map binds dead texture names and the
     * world renders black (feedback-file-static-gl-ids-must-reset-at-shutdown). */
    R_AvfxSurfaceSnakes_Shutdown();
    surfmat_free_arrays_();      /* deletes arrays + clears s_arrays_loaded */
    surfmat_free_sidecar_();     /* deletes sidecar VBO + count */
    surfmat_free_meta_();        /* deletes metadata tex + class table + gens */
    /* Residency is map-independent but context-bound: a new renderer session must
     * repack from scratch, so clear the monotonic resident set + per-family slices. */
    s_resident_mask = 0;
    s_total_layers = 0;
    for (int i = 0; i < SURFMAT_NUM_FAMILIES; i++) { s_fam_layer_base[i] = -1; s_fam_layer_count[i] = 0; }
    R_AvfxSurfaceMaterials_SetPatchSidecarReady(false);
    /* runtime draw seam strips bit 60 until relinked */
    memset(s_programs_ready, 0, sizeof(s_programs_ready));
    memset(s_programs_ready_family_mask, 0, sizeof(s_programs_ready_family_mask));
    memset(s_programs_ready_omit_crawlers, 0, sizeof(s_programs_ready_omit_crawlers));
    memset(s_programs_ready_state, 0, sizeof(s_programs_ready_state));
    s_coverings_program_ready = false;
    s_coverings_program_ready_state = 0;
    s_crawlers_program_ready = false;
    s_crawlers_program_ready_state = 0;
    s_post_program_ready = false;
    s_post_program_ready_family_mask = 0;
    s_post_program_ready_state = 0;
    s_coverings_replay_pass = false;
    s_post_replay_pass = false;
    s_crawlers_replay_pass = false;
    s_egl_opaque_underlay_pass = false;
    s_egl_material_overlay_pass = false;
    s_program_warm_draw_active = false;
    s_program_warm_draw_bloom = false;
    s_program_warm_force_no_depth_mrt = false;
    s_program_warm_base_overlay = false;
    s_program_warm_force_alpha_overlay = false;
    s_program_warm_draw_mask = 0;
    s_program_warm_saved_crawler_top = 0.0f;
    s_statebits_armed   = false; /* next renderer session arms before registration */
    s_programs_linked   = false;
    s_prep_request_latched = false;
    s_prep_request_world = NULL;
    s_prep_request_nverts = 0;
    s_prep_request_key = 0;
    /* Generator/map resets call this with a LIVE context.  Slot numbers may
     * name different family masks after this reset, so their cached programs
     * must be retired before the mapping is cleared.  Otherwise a warm draw
     * can silently reuse a linked evaluator for the previous generated scene.
     * The drop helper is bounded; drain every batch of every slot, including
     * entries left by an interrupted preparation without a published mapping.
     * On total renderer shutdown it safely sees an empty program cache. */
    for (unsigned slot = 0; slot < SURFMAT_SLOT_COUNT; slot++) {
        int dropped;
        while ((dropped = GL_DropSurfmatSlotPrograms(slot)) > 0)
            s_sm_slot_dropped_programs += (uint32_t)dropped;
    }
    memset(s_sm_slot_mask, 0, sizeof(s_sm_slot_mask));
    memset(s_sm_slot_used, 0, sizeof(s_sm_slot_used));
    memset(s_sm_slot_omit_analytic_crawlers, 0,
           sizeof(s_sm_slot_omit_analytic_crawlers));
    memset(s_sm_slot_lastuse, 0, sizeof(s_sm_slot_lastuse));
    s_sm_slot_clock = 0;
    s_slot14_divisor_set = false;
    s_snow_top_pass     = false;
    s_meta_table_w      = 0;
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    s_have = false;
    s_state = R_SURFMAT_OFF;
    s_fail_reason = NULL;
    s_reported_failure[0] = 0;
    memset(s_sm_slot_mask, 0, sizeof(s_sm_slot_mask));
    memset(s_sm_slot_used, 0, sizeof(s_sm_slot_used));
    memset(s_sm_slot_omit_analytic_crawlers, 0,
           sizeof(s_sm_slot_omit_analytic_crawlers));
    s_force_analytic_crawlers = false;
}
