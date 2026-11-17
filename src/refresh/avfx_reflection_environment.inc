/* Map-owned reflection field. Probe positions come ONLY from the BSP, never
 * from the observer. Fixed slots survive walking, turning, teleports and visit
 * order. One array/sampler, two complete six-face banks per fixed probe. */
#define AVFX_ENV_PROBES 128
typedef struct {
    uint16_t lo[3], hi[3];
    vec3_t bounds[2];
    unsigned normal_index;
    bool valid;
} avfx_environment_receiver_t;
typedef struct {
    vec3_t origin, mins, maxs;
    int front;
    bool valid, previous;
    float published, demand;
} avfx_environment_probe_t;
static struct {
    GLuint texture[1], fbo, depth, mip_fbo[2];
    int size, face, count, active;
    bool valid, building, failed;
    unsigned generations;
    unsigned registration;
    const bsp_t *world;
    avfx_environment_probe_t probes[AVFX_ENV_PROBES];
    float published_time, next_capture;
    vec3_t grid_min;
    float grid_step;
    int grid_dims[3], grid_cells, grid_layers, needed;
    uint16_t (*grid_ids)[8];
    avfx_environment_receiver_t *receivers;
    unsigned *grid_marks, grid_generation;
    unsigned capture_count, skipped_frames;
    unsigned capture_cpu_us_last, capture_cpu_us_peak;
} avfx_env;

static void avfx_environment_upload_grid(void);

void R_AvfxEnvironment_Info(void)
{
    Com_Printf("  world environment valid=%d pending=%d faces=%d size=%d generations=%u failed=%d gpu_bytes=%u probes=%d active=%d\n",
        avfx_env.valid, avfx_env.building, avfx_env.face, avfx_env.size,
        avfx_env.generations, avfx_env.failed,
        avfx_env.texture[0] ? (unsigned)(avfx_env.count * (avfx_env.size*avfx_env.size*128-32)
            + avfx_env.size*avfx_env.size*4
            + avfx_env.grid_layers*8*((4*avfx_env.size*avfx_env.size-1)/3)) : 0, avfx_env.count, avfx_env.active);
    Com_Printf("  environment work needed=%d captured_faces=%u skipped_frames=%u grid=%dx%dx%d grid_layers=%d\n",
        avfx_env.needed,avfx_env.capture_count,avfx_env.skipped_frames,
        avfx_env.grid_dims[0],avfx_env.grid_dims[1],avfx_env.grid_dims[2],avfx_env.grid_layers);
    Com_Printf("  environment capture cpu_us_last=%u cpu_us_peak=%u (submission, not GPU time)\n",
        avfx_env.capture_cpu_us_last,avfx_env.capture_cpu_us_peak);
    for (int i = 0; i < avfx_env.count; i++) {
        const avfx_environment_probe_t *p = &avfx_env.probes[i];
        Com_Printf("    world probe %d origin=%.1f %.1f %.1f ready=%d bank=%d\n",
            i, p->origin[0], p->origin[1], p->origin[2], p->valid, p->front);
    }
}

void R_AvfxEnvironment_Reset(void)
{
    if (avfx_env.texture[0]) qglDeleteTextures(1, avfx_env.texture);
    if (avfx_env.fbo) qglDeleteFramebuffers(1, &avfx_env.fbo);
    if (avfx_env.mip_fbo[0]) qglDeleteFramebuffers(2, avfx_env.mip_fbo);
    if (avfx_env.depth) qglDeleteRenderbuffers(1, &avfx_env.depth);
    Z_Free(avfx_env.grid_ids);
    Z_Free(avfx_env.grid_marks);
    Z_Free(avfx_env.receivers);
    memset(&avfx_env, 0, sizeof(avfx_env));
    Vector4Clear(gls.u_block.avfx_environment);
    Vector4Clear(gls.u_block.avfx_environment_mins);
    Vector4Clear(gls.u_block.avfx_environment_maxs);
    memset(gls.u_block.avfx_environment_probes, 0, sizeof(gls.u_block.avfx_environment_probes));
    Vector4Clear(gls.u_block.avfx_environment_blend);
    gls.texnum_arrays[SURFMAT_TMU_ENVIRONMENT] = ~(GLuint)0;
    gls.u_block_dirty = true;
}

static bool avfx_environment_wanted(void)
{
    if (!R_AvfxSurfaceMaterials_Requested() || !R_AvfxSurfaceMaterials_DrawArmed()
        || !gl_static.world.cache || !gl_drawworld->integer
        || (glr.fd.rdflags & RDF_NOWORLDMODEL) || !gl_static.use_shaders
        || !qglFramebufferTextureLayer || !qglBlitFramebuffer)
        return false;
    for (int i = 0; i < 2; i++) {
        const vec4_t *v = gls.u_block.avfx_surfmat_cov[i];
        if (v[10][3] > 0.5f && v[11][3] > 0.0f && v[13][3] > 0.0f
            && gls.u_block.avfx_metal_controls[i][0] > 0.0f
            && v[1][0] > 0.0f && v[1][1] > 0.0f
            && (v[0][0] > 0.5f || v[0][1] > 0.5f || v[0][2] > 0.5f))
            return true;
    }
    return false;
}

void R_AvfxEnvironment_Bind(void)
{
    /* Called only at the material batch seam. Unit 8 belongs to the mutually
     * exclusive cloud post/sky pass; material programs use its array target. */
    const bool usable = avfx_env.valid && !glr.avfx_environment_capture
        && avfx_env.world == gl_static.world.cache
        && avfx_env.registration == r_registration_sequence;
    GL_BindTextureArray(SURFMAT_TMU_ENVIRONMENT,
                       usable ? avfx_env.texture[0] : 0);
    const float valid = usable ? (float)avfx_env.count : 0.0f;
    /* All receivers share these immutable world descriptors. Pack a publication
     * stamp in the otherwise unused header xyz so scoped UBO copies/restores
     * carry the cache identity too; do not walk128 probes for every BSP batch. */
    if (usable && gls.u_block.avfx_environment[0] == (float)(avfx_env.generations & 0xffffff)
        && gls.u_block.avfx_environment[1] == glr.fd.time
        && gls.u_block.avfx_environment[2] == (float)(avfx_env.registration & 0xffffff)
        && gls.u_block.avfx_environment[3] == valid)
        return;
    bool changed = gls.u_block.avfx_environment[3] != valid;
    gls.u_block.avfx_environment[3] = valid;
    if (usable) {
        changed = true;
        gls.u_block.avfx_environment[0] = (float)(avfx_env.generations & 0xffffff);
        gls.u_block.avfx_environment[1] = glr.fd.time;
        gls.u_block.avfx_environment[2] = (float)(avfx_env.registration & 0xffffff);
        changed |= gls.u_block.avfx_environment_mins[3] != (float)avfx_env.size;
        gls.u_block.avfx_environment_mins[3] = (float)avfx_env.size;
        gls.u_block.avfx_environment_maxs[3] = log2f((float)avfx_env.size);
        VectorCopy(avfx_env.grid_min,gls.u_block.avfx_environment_mins);
        for (int a = 0; a < 3; a++) gls.u_block.avfx_environment_maxs[a] = avfx_env.grid_dims[a];
        for (int i = 0; i < avfx_env.count; i++) {
            const avfx_environment_probe_t *p = &avfx_env.probes[i];
            vec4_t v[3];
            VectorCopy(p->origin, v[0]);
            VectorCopy(p->mins, v[1]);
            VectorCopy(p->maxs, v[2]);
            v[0][3] = p->valid ? 1 + i*12 + p->front*6 : 0;
            v[1][3] = p->previous ? 1 + i*12 + (1-p->front)*6 : 0;
            v[2][3] = p->valid ? Q_clipf((glr.fd.time-p->published)/0.25f,0,1) : 0;
            if (glr.fd.time < p->published) v[2][3] = 1;
            changed |= memcmp(v, gls.u_block.avfx_environment_probes[i], sizeof(v)) != 0;
            memcpy(gls.u_block.avfx_environment_probes[i], v, sizeof(v));
        }
    }
    float blend = usable ? 1 : 0;
    changed |= gls.u_block.avfx_environment_blend[0] != blend;
    gls.u_block.avfx_environment_blend[0] = blend;
    gls.u_block.avfx_environment_blend[1] = usable ? avfx_env.grid_step : 0;
    gls.u_block.avfx_environment_blend[2] = usable ? avfx_env.count*12 : 0;
    /* Especially when metal is OFF, do not upload the entire shared UBO for
     * every unrelated material batch. Published generations are immutable. */
    if (changed) gls.u_block_dirty = true;
}

static bool avfx_environment_allocate(int size)
{
    const GLuint saved_fbo = gls.framebuffer;
    avfx_env.size = size;
    qglGenTextures(1, avfx_env.texture);
    {
        GL_ForceTextureArray(SURFMAT_TMU_ENVIRONMENT, avfx_env.texture[0]);
        /* Allocate storage only. Generating an entire array mip chain here or
         * at publication filters all banks and metadata, not just new data. */
        for (int level = 0, n = size; n; level++, n >>= 1)
            qglTexImage3D(GL_TEXTURE_2D_ARRAY, level, GL_RGBA16F, n, n,
                         avfx_env.count*12+avfx_env.grid_layers,
                         0, GL_RGBA, GL_FLOAT, NULL);
        avfx_environment_upload_grid();
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    qglGenFramebuffers(1, &avfx_env.fbo);
    qglGenFramebuffers(2, avfx_env.mip_fbo);
    qglGenRenderbuffers(1, &avfx_env.depth);
    qglBindRenderbuffer(GL_RENDERBUFFER, avfx_env.depth);
    qglRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, size, size);
    qglBindRenderbuffer(GL_RENDERBUFFER, 0);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, avfx_env.fbo);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_RENDERBUFFER, avfx_env.depth);
    qglFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               avfx_env.texture[0], 0, 6);
    const GLenum color = GL_COLOR_ATTACHMENT0;
    qglDrawBuffers(1, &color);
    const bool ok = qglCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    gls.drawbuffers_dirty = true;
    if (!ok) {
        Com_EPrintf("AVFX local environment framebuffer is incomplete\n");
        R_AvfxEnvironment_Reset();
    }
    return ok;
}

/* A leaf AABB centre need not be inside its convex BSP cell. Validate every
 * candidate with the actual BSP and try deterministic interior offsets. */
static bool avfx_environment_seed(const bsp_t *bsp, const mleaf_t *leaf, vec3_t out)
{
    if ((leaf->contents[0] & CONTENTS_SOLID) || leaf->cluster < 0) return false;
    for (int sample = 0; sample < 9; sample++) {
        for (int axis = 0; axis < 3; axis++) {
            const float f = sample == 0 ? 0.5f : ((sample-1)&(1<<axis)) ? 0.25f : 0.75f;
            out[axis] = leaf->mins[axis] + (leaf->maxs[axis]-leaf->mins[axis])*f;
        }
        if (BSP_PointLeaf(bsp->nodes, out) == leaf) return true;
    }
    return false;
}

static void avfx_environment_bounds(avfx_environment_probe_t *p)
{
    /* Bounded room proxy for parallax correction. These six actual BSP rays
     * are not a visibility volume. Never use them to switch lighting off. */
    for (int axis = 0; axis < 3; axis++) {
        for (int side = 0; side < 2; side++) {
            vec3_t end;
            VectorCopy(p->origin, end);
            end[axis] += side ? 1536.0f : -1536.0f;
            lightpoint_t hit = {0};
            BSP_LightPoint(&hit, p->origin, end,
                           gl_static.world.cache->nodes, SURF_SKY);
            const float distance = hit.surf ? max(8.0f, fabsf(hit.pos[axis]
                - p->origin[axis])) : 1536.0f;
            if (side) p->maxs[axis] = p->origin[axis] + distance;
            else p->mins[axis] = p->origin[axis] - distance;
        }
    }
}

static bool avfx_environment_visible(const mnode_t *node, const vec3_t a, const vec3_t b)
{
    if (!node->plane) return !(((const mleaf_t *)node)->contents[0] & CONTENTS_SOLID);
    const float da = PlaneDiffFast(a, node->plane);
    const float db = PlaneDiffFast(b, node->plane);
    if (da >= 0 && db >= 0) return avfx_environment_visible(node->children[0],a,b);
    if (da < 0 && db < 0) return avfx_environment_visible(node->children[1],a,b);
    const float f = Q_clipf(da/(da-db),0,1);
    vec3_t mid;
    for (int i = 0; i < 3; i++) mid[i] = a[i]+f*(b[i]-a[i]);
    const int side = da < 0;
    return avfx_environment_visible(node->children[side],a,mid)
        && avfx_environment_visible(node->children[side^1],mid,b);
}

static void avfx_environment_plan(void)
{
    const bsp_t *bsp = avfx_env.world;
    if (!bsp || !bsp->nodes || !bsp->leafs || bsp->numleafs <= 0) return;
    typedef struct { vec3_t point; float weight, distance; } candidate_t;
    candidate_t *candidates = Z_Malloc((size_t)bsp->numleafs*sizeof(*candidates));
    int count = 0;
    for (int i = 0; i < bsp->numleafs; i++) {
        const mleaf_t *leaf = &bsp->leafs[i];
        candidate_t *c = &candidates[count];
        if (!avfx_environment_seed(bsp,leaf,c->point)) continue;
        float volume = 1;
        for (int axis = 0; axis < 3; axis++)
            volume *= Q_clipf(leaf->maxs[axis]-leaf->mins[axis],1,256);
        c->weight = sqrtf(sqrtf(volume));
        c->distance = 1.0e30f;
        count++;
    }
    /* Cover unobserved rooms first. A close origin across a solid wall does
     * NOT cover this candidate. Stable BSP order resolves ties. Scratch is
     * bounded by leaf count and released immediately, never per-frame work. */
    const int limit = min(AVFX_ENV_PROBES,gl_config.max_array_texture_layers/12);
    for (int slot = 0; slot < limit; slot++) {
        float best = -1;
        int selected = -1;
        for (int i = 0; i < count; i++) {
            const candidate_t *c = &candidates[i];
            if (c->distance < 128*128) continue;
            const float score = c->distance*c->weight;
            if (score > best) { best = score; selected = i; }
        }
        if (selected < 0) break;
        avfx_environment_probe_t *p = &avfx_env.probes[slot];
        VectorCopy(candidates[selected].point, p->origin);
        avfx_environment_bounds(p);
        avfx_env.count++;
        for (int i = 0; i < count; i++) {
            candidate_t *c = &candidates[i];
            vec3_t d;
            VectorSubtract(c->point,p->origin,d);
            const float distance = DotProduct(d,d);
            if (distance < c->distance && avfx_environment_visible(bsp->nodes,c->point,p->origin))
                c->distance = distance;
        }
    }
    Z_Free(candidates);
}

#include "avfx_environment_grid.inc"

static void avfx_environment_start(void)
{
    avfx_env.probes[avfx_env.active].previous = false;
    avfx_env.face = 0;
    avfx_env.building = true;
}

static void avfx_environment_capture_face(void)
{
    static const vec3_t angles[6] = {
        {0,0,0}, {0,180,0}, {0,90,0}, {0,270,0}, {-90,90,0}, {90,90,0}
    };
    static glRefdef_t saved_refdef;
    static glUniformBlock_t saved_uniforms;
    saved_refdef = glr;
    saved_uniforms = gls.u_block;
    glSkyScope_t saved_sky;
    R_SaveSkyBoxScope(&saved_sky);
    const GLuint saved_fbo = gls.framebuffer;
    GLint saved_viewport[4];
    memcpy(saved_viewport, gls.viewport, sizeof(saved_viewport));
    mat4_t saved_projection;
    memcpy(saved_projection, gls.proj_matrix, sizeof(saved_projection));

    /* Explicitly detach the pending array from the sampler before attaching
     * one of its faces. No shader may read its own render target. */
    GL_ForceTextureArray(SURFMAT_TMU_ENVIRONMENT, 0);
    glr.avfx_environment_capture = true;
    glr.avfx_mirror_model_layer = false;
    glr.framebuffer_bound = true;
    gls.u_block.avfx_environment[3] = 0.0f;
    gls.u_block.avfx_scene_reflect[2] = 0.0f;
    gls.u_block.avfx_liquid_planar[0] = 0.0f;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, avfx_env.fbo);
    qglFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               avfx_env.texture[0], 0, avfx_env.active*12
                                   + (1-avfx_env.probes[avfx_env.active].front)*6 + avfx_env.face);
    const GLenum color = GL_COLOR_ATTACHMENT0;
    qglDrawBuffers(1, &color);
    gls.drawbuffers_dirty = true;
    GL_ViewportTracked(0, 0, avfx_env.size, avfx_env.size);
    qglDisable(GL_SCISSOR_TEST);
    qglDisable(GL_BLEND);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDepthMask(GL_TRUE);
    qglStencilMask(0xff);
    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    GL_DepthRange(0.0f, 1.0f);
    GL_ClearDepth(1.0f);
    qglClearColor(0,0,0,0);
    qglClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    qglFrontFace(GL_CW); /* cubemap cameras do not reflect winding */
    R_AvfxDirtyMirrorPassCaches_();

    VectorCopy(avfx_env.probes[avfx_env.active].origin, glr.fd.vieworg);
    /* Area bits describe the PLAYER's connected area, not this fixed probe.
     * Actual BSP/depth and available architectural entities still occlude. */
    glr.fd.areabits = NULL;
    VectorCopy(angles[avfx_env.face], glr.fd.viewangles);
    glr.fd.fov_x = glr.fd.fov_y = 90;
    GL_RotateForViewer();
    GL_SetupFrustum();
    GL_Frustum(90, 90, 1);
    VectorCopy(glr.fd.vieworg, gls.u_block.vieworg);
    VectorCopy(glr.fd.vieworg, gls.u_block.avfx_volfog_camera);
    VectorCopy(glr.fd.vieworg, gls.u_block.avfx_volclouds_camera);
    VectorCopy(glr.viewaxis[0], gls.u_block.avfx_celestial_forward);
    VectorCopy(glr.viewaxis[1], gls.u_block.avfx_celestial_left);
    VectorCopy(glr.viewaxis[2], gls.u_block.avfx_celestial_up);
    gls.u_block.avfx_volclouds_pass_active[0] = 0;
    R_RotateForSky();
    memcpy(gls.u_block.m_sky, glr.skymatrix, sizeof(gls.u_block.m_sky));
    gls.u_block_dirty = true;
    mat4_t view;
    memcpy(view, glr.viewmatrix, sizeof(view));
    /* Reuse the isolated world/alpha collector scope. The cube's depth tests
     * actual BSP; no screen-space reconstruction or receiver-plane paint. */
    GL_DrawWorldReflected(view, NULL, 0, NULL, NULL);
    memcpy(glr.viewmatrix, view, sizeof(view));
    GL_ForceMatrix(glr.viewmatrix);
    GL_DrawBspModelsReflected();
    R_RestoreSkyBoxScope(&saved_sky);

    glr = saved_refdef;
    gls.u_block = saved_uniforms;
    gls.u_block_dirty = true;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_viewport[0], saved_viewport[1], saved_viewport[2], saved_viewport[3]);
    gl_backend->load_matrix(GL_PROJECTION, saved_projection);
    R_AvfxDirtyMirrorPassCaches_();
    for (int i = 0; i < MAX_TMUS; i++) gls.texnum_arrays[i] = ~(GLuint)0;
    GL_RestoreEngineVertexArrays();
    GL_ForceMatrix(glr.viewmatrix);
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);
    if (saved_fbo) R_AvfxBindSceneColorDrawBuffer_();
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglDepthMask(GL_TRUE);
    qglDisable(GL_SCISSOR_TEST);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0,0);
    if (qglBlendEquation) qglBlendEquation(GL_FUNC_ADD);
    gls.drawbuffers_dirty = true;
}

static void avfx_environment_filter_face(void)
{
    /* A new face owns only its pending-bank layer. Filter that layer now,
     * never the complete map array on every sixth frame. Distinct mip levels
     * are distinct framebuffer images (GL3 / ES3); no sampler feedback and no
     * extra shader, texture unit, CPU readback or GPU completion wait. */
    const GLuint saved_fbo = gls.framebuffer;
    const int layer = avfx_env.active*12
        + (1-avfx_env.probes[avfx_env.active].front)*6 + avfx_env.face;
    GL_BindFramebufferTracked(GL_READ_FRAMEBUFFER, avfx_env.mip_fbo[0]);
    GL_BindFramebufferTracked(GL_DRAW_FRAMEBUFFER, avfx_env.mip_fbo[1]);
    for (int level = 1, n = avfx_env.size; n > 1; level++, n >>= 1) {
        qglFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                  avfx_env.texture[0], level-1, layer);
        qglFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                  avfx_env.texture[0], level, layer);
        qglBlitFramebuffer(0, 0, n, n, 0, 0, n/2, n/2,
                           GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    gls.drawbuffers_dirty = true;
}

static void R_AvfxEnvironment_Update(void)
{
    if (!avfx_environment_wanted()) {
        if (avfx_env.texture[0] || avfx_env.failed) R_AvfxEnvironment_Reset();
        return;
    }
    static const int sizes[4] = {32,64,128,128};
    const int tier = Q_clip((int)gls.u_block.avfx_surfmat_cov_shared[1], 0, 3);
    if (avfx_env.world != gl_static.world.cache
        || avfx_env.registration != r_registration_sequence || avfx_env.size != sizes[tier]) {
        R_AvfxEnvironment_Reset();
        avfx_env.size = sizes[tier];
        avfx_env.world = gl_static.world.cache;
        avfx_env.registration = r_registration_sequence;
        avfx_environment_plan();
        if (avfx_env.count) avfx_environment_build_grid();
        avfx_env.failed = !avfx_env.count || !avfx_env.grid_cells || !avfx_environment_allocate(sizes[tier]);
        /* Allocation failure resets GL ownership; retain the failure key. */
        avfx_env.size = sizes[tier];
        avfx_env.world = gl_static.world.cache;
        avfx_env.registration = r_registration_sequence;
        avfx_env.valid = !avfx_env.failed;
    }
    if (avfx_env.failed) return; /* retry only after an explicit lifecycle change */
    avfx_environment_demand();
    if (avfx_env.building && avfx_env.probes[avfx_env.active].demand <= 0)
        avfx_env.building = false;
    if (!avfx_env.building) {
        static const float refresh[4] = {4,2,1,0.5f};
        float best = -1;
        int selected = -1;
        for (int i = 0; i < avfx_env.count; i++) {
            const avfx_environment_probe_t *p = &avfx_env.probes[i];
            if (p->demand <= 0) continue;
            const float elapsed = glr.fd.time-p->published;
            const float interval = refresh[tier]/max(0.125f,sqrtf(p->demand));
            if (p->valid && elapsed >= 0 && elapsed < interval) continue;
            const float score = (p->valid ? max(elapsed,0)/interval : 1000)+p->demand;
            if (score > best) { best = score; selected = i; }
        }
        if (selected >= 0) {
            avfx_env.active = selected;
            avfx_environment_start();
        }
    }
    if (!avfx_env.building || (glr.fd.time < avfx_env.next_capture
        && avfx_env.next_capture-glr.fd.time < 1.0f)) {
        avfx_env.skipped_frames++;
        R_AvfxEnvironment_Bind(); return;
    }
    static const float rates[4] = {12,24,48,96};
    avfx_env.next_capture = glr.fd.time+1.0f/rates[tier];
    avfx_environment_probe_t *p = &avfx_env.probes[avfx_env.active];
    const uint64_t capture_started = Sys_Microseconds();
    avfx_environment_capture_face();
    avfx_environment_filter_face();
    avfx_env.capture_count++;
    if (++avfx_env.face == 6) {
        p->previous = p->valid;
        p->front = 1-p->front;
        p->published = glr.fd.time;
        p->valid = true;
        avfx_env.building = false;
        avfx_env.generations++;
    }
    avfx_env.capture_cpu_us_last = (unsigned)(Sys_Microseconds()-capture_started);
    avfx_env.capture_cpu_us_peak = max(avfx_env.capture_cpu_us_peak,avfx_env.capture_cpu_us_last);
    R_AvfxEnvironment_Bind();
}
