/*
Q2PRO-X 1.6 PCE-1 - shared LIQUID planar-reflection ENGINE.

See avfx_liquid_planar.h / avfx_liquid_planar_policy.h.  The engine owns no GL
resource of its own: the reflected planar scene is rendered by the Mirror
Surfaces capture (R_AvfxMirrorSurfaces_CaptureLiquidPlane) into its reusable
target and consumed by the calling material pass before the next plane
overwrites it.  Disabled consumers never reach this file.
*/
#include "gl.h"
#include "avfx_liquid_planar.h"
#include "avfx_mirror_surfaces.h"
#include "avfx_foliage.h"
#include "gl_mirror_sample_bounds.h"
#include "refresh/q2prox_bsp_tess.h"

static int cost_requested,cost_active;
static uint64_t cost_start;
static float cost_saved_valid;
void R_AvfxLiquidPlanar_CostMark(const char *stage)
{
    static uint64_t previous;
    if (!cost_active) return;
    qglFinish();
    uint64_t now = Sys_Microseconds();
    if (stage) Com_Printf("Puddle cost stage: %s us=%llu\n", stage,
                         (unsigned long long)(now - previous));
    previous = now;
}
static bool probe_requested, probe_active;
static bool bounds_probe_requested, bounds_probe_active;

static struct {
    unsigned frame;                 /* glr.drawframe of the state below       */
    bool     surface_objects;       /* capture contents belong to the key */
    bool bounded;
    avfx_lp_sample_bounds_t bounds;
    unsigned cur_object_captures, object_captures;
    bool     valid;                 /* the target holds a liquid capture      */
    float    normal[3];
    float    dist;
    avfx_liquid_planar_diag_t diag;
    /* last-frame counters accumulate here, published at the next FrameBegin */
    unsigned cur_groups, cur_selected, cur_captures, cur_reused;
    unsigned cur_planar, cur_ssr_only, cur_rejected, cur_failed;
    bool     cur_any;
} lp;

void R_AvfxLiquidPlanar_FrameBegin(void)
{
    if (lp.cur_any)
        lp.diag.frames++;
    lp.object_captures=lp.cur_object_captures;lp.cur_object_captures=0;
    lp.diag.groups = lp.cur_groups;
    lp.diag.selected = lp.cur_selected;
    lp.diag.captures = lp.cur_captures;
    lp.diag.reused = lp.cur_reused;
    lp.diag.receivers_planar = lp.cur_planar;
    lp.diag.receivers_ssr_only = lp.cur_ssr_only;
    lp.diag.receivers_rejected = lp.cur_rejected;
    lp.diag.capture_failed = lp.cur_failed;
    lp.cur_groups = lp.cur_selected = lp.cur_captures = lp.cur_reused = 0;
    lp.cur_planar = lp.cur_ssr_only = lp.cur_rejected = lp.cur_failed = 0;
    lp.cur_any = false;
    /* a capture never survives into another frame */
    lp.valid = false;
    lp.frame = glr.drawframe;
}

avfx_lp_plan_t R_AvfxLiquidPlanar_Plan(const avfx_lp_receiver_t *recv, int n,
                                       int quality, avfx_lp_group_t *groups)
{
    const avfx_lp_plan_t plan = avfx_lp_plan(recv, n, avfx_lp_budget(quality),
                                             groups, AVFX_LP_MAX_GROUPS);
    lp.cur_any = true;
    lp.cur_groups += (unsigned)plan.groups;
    lp.cur_selected += (unsigned)plan.selected;
    lp.cur_rejected += (unsigned)plan.rejected;
    return plan;
}

bool R_AvfxLiquidPlanar_CaptureValidFor(const float normal[3], float dist)
{
    return lp.valid && lp.frame == glr.drawframe
        && avfx_lp_plane_match(normal, dist, lp.normal, lp.dist);
}

bool R_AvfxLiquidPlanar_Capture(const float normal[3], float dist,
                                const int *receiver_faces, int num_receiver_faces,
                                bool surface_objects, const avfx_lp_sample_bounds_t *sample_bounds)
{
    if(cost_active==2)return false;
    uint64_t capture_start=0;
    if(cost_active){qglFinish();capture_start=Sys_Microseconds();}
    if (R_AvfxLiquidPlanar_CaptureValidFor(normal, dist)
        && lp.surface_objects == surface_objects
        && lp.bounded == (sample_bounds != NULL)
        && (!sample_bounds || !memcmp(&lp.bounds, sample_bounds, sizeof(lp.bounds)))) {
        lp.cur_reused++;
        return true;
    }
    lp.valid = false;
    lp.frame = glr.drawframe;
    /* The mirror receiver borrows the SSR units for its own attachments.
     * Nested liquid world/water rendering must start with the forward snapshot. */
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);
    bool captured = R_AvfxMirrorSurfaces_CaptureLiquidPlane(normal, dist, receiver_faces, num_receiver_faces, surface_objects, sample_bounds);
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);
    if (!captured) {
        lp.cur_failed++;
        return false;
    }
    VectorCopy(normal, lp.normal);
    lp.dist = dist;
    lp.valid = true;
    lp.surface_objects=surface_objects;
    lp.bounded=sample_bounds!=NULL;
    if(sample_bounds)memcpy(&lp.bounds,sample_bounds,sizeof(lp.bounds));
    if(surface_objects)lp.cur_object_captures++;
    lp.cur_captures++;
    lp.diag.captures_total++;
    if(cost_active){qglFinish();Com_Printf("Puddle cost capture: mode=%d us=%llu\n",cost_active,(unsigned long long)(Sys_Microseconds()-capture_start));}
    return true;
}

bool R_AvfxLiquidPlanar_BindCapture(int tmu)
{
    /* ms_capture_plane_ ends in MIRROR receiver bindings (model colour/bloom
     * on these units). Rain SSR needs scene colour/packed depth on every batch,
     * including the final unselected-plane batch. Never trace model bloom. */
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);
    if (!lp.valid || lp.frame != glr.drawframe)
        return false;
    /* raw bind: the capture pass invalidated the texture cache, own the unit */
    gls.texnums[tmu] = ~(GLuint)0;
    GL_ForceTexture(tmu, TEXNUM_PP_MODEL_MIRROR);
    return true;
}

void R_AvfxLiquidPlanar_NoteReceivers(unsigned planar, unsigned ssr_only, unsigned rejected)
{
    lp.cur_any = true;
    lp.cur_planar += planar;
    lp.cur_ssr_only += ssr_only;
    lp.cur_rejected += rejected;
}

static void lp_publish_(bool valid, const float normal[3], float dist)
{
    gls.u_block.avfx_liquid_planar[0] = valid ? 1.0f : 0.0f;
    /* .y marks a complete scene including objects: SSR lacks those objects
     * and must not overwrite their planar image merely because it hit BSP. */
    gls.u_block.avfx_liquid_planar[1] = valid && lp.surface_objects ? 1.0f : 0.0f;
    gls.u_block.avfx_liquid_planar[2] = glr.scene_width  > 0 ? 1.0f / (float)glr.scene_width  : 0.0f;
    gls.u_block.avfx_liquid_planar[3] = glr.scene_height > 0 ? 1.0f / (float)glr.scene_height : 0.0f;
    if (valid) {
        VectorCopy(normal, gls.u_block.avfx_liquid_planar_plane);
        gls.u_block.avfx_liquid_planar_plane[3] = dist;
    } else {
        Vector4Set(gls.u_block.avfx_liquid_planar_plane, 0.0f, 0.0f, 1.0f, 0.0f);
    }
    gls.u_block_dirty = true;
}

/* Invisible or back-side puddles must not consume the bounded rain planes.
 * Previously a large puddle on an upper floor won the world-wide ranking and
 * CaptureLiquidPlane rejected it, leaving every visible puddle SSR-only. */
static bool lp_rain_receiver_visible_(const r_avfx_overlay_t *ov)
{
    vec3_t delta;
    VectorSubtract(glr.fd.vieworg,ov->origin,delta);
    if(DotProduct(ov->normal,delta)<=1.0f)return false;
    float radius=max(max(ov->extent_u_pos,ov->extent_u_neg),
                     max(ov->extent_v_pos,ov->extent_v_neg));
    for(int i=0;i<R_AVFX_FAN_N;i++)radius=max(radius,ov->fan_extents[i]);
    /* Include rectangular corners and conservative surface-relief support. */
    return GL_CullSphere(ov->origin,
        radius*1.415f+Q2PX_BspTess_WorldCullExpansion()+2.0f)!=CULL_OUT;
}

/* Each selected plane is consumed before the shared target is overwritten.
 * Ownership comes from the CPU receiver record, never from displaced fragment
 * height (legacy bodies are lifted exactly 2 wu, tessellated ones even more). */
static struct {
    avfx_lp_group_t groups[AVFX_LP_MAX_GROUPS];
    int count, selected, current;
    bool active, objects;
} rain;

void R_AvfxLiquidPlanar_RainBeginOverlays(void)
{
    extern void CL_AVFX_GetSceneReflect(float out[4]);
    static avfx_lp_receiver_t recv[16384];
    float sr[4];
    cost_active=cost_requested;cost_requested=0;
    cost_saved_valid=gls.u_block.avfx_scene_reflect[2];
    if(cost_active){qglFinish();cost_start=Sys_Microseconds();}
    if(cost_active==3){gls.u_block.avfx_scene_reflect[2]=0;gls.u_block_dirty=true;}
    probe_active=probe_requested;probe_requested=false;
    bounds_probe_active=bounds_probe_requested;bounds_probe_requested=false;
    memset(&rain,0,sizeof(rain));
    rain.current=-1;rain.active=true;
    rain.objects=Cvar_VariableInteger("cl_avfx_rain_puddle_surface_objects")!=0
        && (glr.fd.num_avfx_grass>0 || R_AvfxFoliage_DrawWanted());
    lp_publish_(false,NULL,0);
    if(glr.fd.rdflags&RDF_NOWORLDMODEL)return;
    CL_AVFX_GetSceneReflect(sr);
    if(sr[0]<=0.001f || !glr.avfx_reflect_snapshot_valid)return;
    int n=0;unsigned rejected=0;
    for(int i=0;i<glr.fd.num_avfx_overlays && n<(int)q_countof(recv);i++){
        const r_avfx_overlay_t *ov=&glr.fd.avfx_overlays[i];
        if(ov->kind!=AVFX_OVERLAY_PUDDLE)continue;
        if(!Q2PX_PuddleReflectionReceiverEligible(ov->normal)){rejected++;continue;}
        if(!lp_rain_receiver_visible_(ov))continue;
        float r=0;
        for(int j=0;j<R_AVFX_FAN_N;j++)r+=ov->fan_extents[j];
        r/=R_AVFX_FAN_N;
        VectorCopy(ov->normal,recv[n].normal);
        recv[n].dist=DotProduct(ov->normal,ov->origin);
        /* Prefer receivers occupying the view, not a huge distant floor. */
        float distance=Distance(glr.fd.vieworg,ov->origin);
        recv[n].area=3.14159265f*r*r/max(distance*distance,1.0f);
        n++;
    }
    avfx_lp_plan_t plan=R_AvfxLiquidPlanar_Plan(recv,n,(int)(sr[3]+0.5f),rain.groups);
    rain.count=plan.groups;
    /* Keep the pre-vegetation single world fallback. Additional canonical
     * planes are needed only by the separately enabled object consumer. */
    rain.selected=rain.objects ? plan.selected : min(plan.selected,1);
    R_AvfxLiquidPlanar_NoteReceivers(0,0,rejected);
}

bool R_AvfxLiquidPlanar_RainAcceptOverlay(const r_avfx_overlay_t *ov)
{
    if(!rain.active || ov->kind!=AVFX_OVERLAY_PUDDLE)return true;
    int g=avfx_lp_group_of(rain.groups,rain.count,ov->normal,
                           DotProduct(ov->normal,ov->origin));
    return rain.current<rain.selected ? g==rain.current
        : g<0 || g>=rain.selected;
}

/* Explicit console-only numeric A/B proof, no image files or frame-time
 * measurements. Read the actual shared capture before/after vegetation at the
 * exact same simulation time, camera and receiver plane. Never runs normally. */
/* A floor decal does not inherit the wave height of unrelated water/lava.
 * The renderer's actual conformance gate is authoritative, including master,
 * capability and topology generation. Keep the full old bound when displaced.
 * Flat bodies only have the two-unit normal clearance used by tess.c. */
static float lp_rain_sample_expansion_(const r_avfx_overlay_t *ov)
{
    if ((ov->flags & R_AVFX_OVERLAY_WATER_CONFORM)
        || R_AvfxOverlaySolidConformActive(ov))
        return Q2PX_BspTess_WorldCullExpansion() + 2.0f;
    return 2.0f;
}

static float *lp_probe_read_(void)
{
    if(!qglReadPixels || !FBO_MODEL_MIRROR)return NULL;
    size_t bytes=(size_t)glr.scene_width*glr.scene_height*4*sizeof(float);
    float *data=Z_Malloc(bytes);
    GLuint saved=gls.framebuffer;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER,FBO_MODEL_MIRROR);
    qglReadBuffer(GL_COLOR_ATTACHMENT0);
    qglReadPixels(0,0,glr.scene_width,glr.scene_height,GL_RGBA,GL_FLOAT,data);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER,saved);
    return data;
}

bool R_AvfxLiquidPlanar_RainNextOverlays(void)
{
    lp_publish_(false,NULL,0);
    GL_ForceTexture(TMU_AVFX_REFLECT_COLOR, TEXNUM_PP_REFLECT_COLOR);
    GL_ForceTexture(TMU_AVFX_REFLECT_DEPTH, TEXNUM_PP_REFLECT_DEPTH);
    if(!rain.active || ++rain.current>rain.selected)return false;
    if(rain.current==rain.selected)return true; /* remaining SSR-only receivers */
    const avfx_lp_group_t *group=&rain.groups[rain.current];
    static int faces[16384];int nf=0,receivers=0;
    float ndc[4]={1,1,-1,-1};bool bounded=true,sparse=true;
    static avfx_lp_sample_bounds_t samples;memset(&samples,0,sizeof(samples));
    float pad=.024f*Q_clipf(gls.u_block.avfx_reflect_distort[0],0,10);
    for(int i=0;i<glr.fd.num_avfx_overlays;i++){
        const r_avfx_overlay_t *ov=&glr.fd.avfx_overlays[i];
        if(ov->kind!=AVFX_OVERLAY_PUDDLE || !R_AvfxLiquidPlanar_RainAcceptOverlay(ov))continue;
        if(!lp_rain_receiver_visible_(ov))continue;
        receivers++;
        const float expand=lp_rain_sample_expansion_(ov);
        float ru=max(ov->extent_u_neg,ov->extent_u_pos);
        float rv=max(ov->extent_v_neg,ov->extent_v_pos);
        for(int j=0;j<R_AVFX_FAN_N;j++){
            ru=max(ru,ov->fan_extents[j]);rv=max(rv,ov->fan_extents[j]);
        }
        vec3_t mins,maxs;
        for(int a=0;a<3;a++){
            float radius=fabsf(ov->axis_u[a])*ru+fabsf(ov->axis_v[a])*rv+expand;
            mins[a]=ov->origin[a]-radius;maxs[a]=ov->origin[a]+radius;
        }
        float piece[4]={1,1,-1,-1};
        if(!mirror_sample_bounds_add_clipped(piece,gls.u_block.m_vp,mins,maxs))bounded=false;
        if(piece[0]<=piece[2] && piece[1]<=piece[3]){
            piece[0]=max(-1,piece[0]-pad);piece[1]=max(-1,piece[1]-pad);
            piece[2]=min(1,piece[2]+pad);piece[3]=min(1,piece[3]+pad);
            ndc[0]=min(ndc[0],piece[0]);ndc[1]=min(ndc[1],piece[1]);
            ndc[2]=max(ndc[2],piece[2]);ndc[3]=max(ndc[3],piece[3]);
            if(samples.count<AVFX_LP_MAX_SAMPLE_RECTS){
                if(mirror_sample_bounds_rect(piece,glr.scene_width,glr.scene_height,samples.pieces[samples.count]))samples.count++;
            }else sparse=false;
        }
        if(ov->solid_face<0)continue;
        int k=0;for(;k<nf;k++)if(faces[k]==ov->solid_face)break;
        if(k==nf && nf<(int)q_countof(faces))faces[nf++]=ov->solid_face;
    }
    /* Planar distortion can read up to two sine amplitudes at .006 UV
     * per unit. Expand NDC by twice that UV support, plus the common
     * raster/filter margin. Never lower resolution or object quality. */
    if(!sparse)samples.count=0;
    const avfx_lp_sample_bounds_t *sample_bounds=bounded && mirror_sample_bounds_rect(ndc,glr.scene_width,glr.scene_height,samples.rect)?&samples:NULL;
    float *before=NULL;
    if(bounds_probe_active && sample_bounds
        && R_AvfxLiquidPlanar_Capture(group->normal,group->dist,faces,nf,rain.objects,NULL))
        before=lp_probe_read_();
    if(!bounds_probe_active && probe_active && rain.objects
        && R_AvfxLiquidPlanar_Capture(group->normal,group->dist,faces,nf,false,sample_bounds))
        before=lp_probe_read_();
    if(R_AvfxLiquidPlanar_Capture(group->normal,group->dist,faces,nf,rain.objects,sample_bounds)
        && R_AvfxLiquidPlanar_BindCapture(TMU_AVFX_MODEL_MIRROR)){
        lp_publish_(true,group->normal,group->dist);
        R_AvfxLiquidPlanar_NoteReceivers(receivers,0,0);
    }else R_AvfxLiquidPlanar_NoteReceivers(0,receivers,0);
    if(before){
        float *after=lp_probe_read_();size_t changed=0;
        size_t pixels=(size_t)glr.scene_width*glr.scene_height;
        byte *mask=NULL;size_t compared=0;float max_delta=0;
        if(bounds_probe_active && sample_bounds){
            mask=Z_Malloc(pixels);memset(mask,0,pixels);
            unsigned count=sample_bounds->count?sample_bounds->count:1;
            for(unsigned k=0;k<count;k++){
                const int *r=sample_bounds->count?sample_bounds->pieces[k]:sample_bounds->rect;
                for(int y=r[1];y<r[1]+r[3];y++)memset(mask+(size_t)y*glr.scene_width+r[0],1,r[2]);
            }
        }
        if(after)for(size_t i=0;i<pixels;i++){
            if(mask && !mask[i])continue;
            compared++;
            float d=0;for(int k=0;k<3;k++)d+=fabsf(after[i*4+k]-before[i*4+k]);
            max_delta=max(max_delta,d);
            if(d>6.0f/255.0f)changed++;
        }
        if(bounds_probe_active)
            Com_Printf("Puddle bounds pixels: plane=%d compared=%zu changed=%zu max_delta=%.8f\n",rain.current,compared,changed,max_delta);
        else Com_Printf("Puddle vegetation pixels: plane=%d height=%.3f changed=%zu total=%zu\n",
                   rain.current,group->dist,changed,pixels);
        Z_Free(mask);Z_Free(before);Z_Free(after);
    }
    return true;
}

void R_AvfxLiquidPlanar_RainEndOverlays(void)
{
    if(cost_active){qglFinish();Com_Printf("Puddle cost overlays: mode=%d us=%llu\n",cost_active,(unsigned long long)(Sys_Microseconds()-cost_start));}
    if(cost_active==3){gls.u_block.avfx_scene_reflect[2]=cost_saved_valid;gls.u_block_dirty=true;}
    cost_active=0;
    rain.active=false;
    lp_publish_(false,NULL,0);
}

const avfx_liquid_planar_diag_t *R_AvfxLiquidPlanar_Diag(void)
{
    return &lp.diag;
}

/* Diagnostic readback of the last capture: mean colour + share of lit texels
 * over a sparse grid (console command time, desktop GL only).  A black
 * capture with a valid flag is the defect class the PO reported
 * ("blood reflects nothing"): the mean says so without any eye. */
static void lp_readback_(float mean[3], float *lit_share, int *ok)
{
    *ok = 0;
    mean[0] = mean[1] = mean[2] = 0.0f;
    *lit_share = 0.0f;
    if (!qglReadPixels || !qglReadBuffer || !FBO_MODEL_MIRROR || !lp.valid
        || glr.scene_width <= 0 || glr.scene_height <= 0)
        return;
    const size_t texels = (size_t)glr.scene_width * (size_t)glr.scene_height;
    float *buf = Z_Malloc(texels * 4 * sizeof(float));
    if (!buf)
        return;
    const GLuint saved_fbo = gls.framebuffer;
    GL_BindFramebufferTracked(GL_READ_FRAMEBUFFER, FBO_MODEL_MIRROR);
    qglReadBuffer(GL_COLOR_ATTACHMENT0);
    qglReadPixels(0, 0, glr.scene_width, glr.scene_height, GL_RGBA, GL_FLOAT, buf);
    GL_BindFramebufferTracked(GL_READ_FRAMEBUFFER, 0);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    double sum[3] = { 0, 0, 0 };
    unsigned lit = 0, count = 0;
    for (int y = 0; y < glr.scene_height; y += 16) {
        for (int x = 0; x < glr.scene_width; x += 16) {
            const float *px = buf + ((size_t)y * (size_t)glr.scene_width + (size_t)x) * 4;
            sum[0] += px[0]; sum[1] += px[1]; sum[2] += px[2];
            if (px[0] + px[1] + px[2] > 0.02f)
                lit++;
            count++;
        }
    }
    Z_Free(buf);
    if (count) {
        mean[0] = (float)(sum[0] / count); mean[1] = (float)(sum[1] / count); mean[2] = (float)(sum[2] / count);
        *lit_share = 100.0f * (float)lit / (float)count;
        *ok = 1;
    }
}

void R_AvfxLiquidPlanar_PrintInfo(void)
{
    if(!strcmp(Cmd_Argv(1),"probe_cost"))cost_requested=1;
    if(!strcmp(Cmd_Argv(1),"probe_cost_ssr"))cost_requested=2;
    if(!strcmp(Cmd_Argv(1),"probe_cost_capture"))cost_requested=3;
    if(!strcmp(Cmd_Argv(1),"probe_objects"))probe_requested=true;
    if(!strcmp(Cmd_Argv(1),"probe_bounds"))bounds_probe_requested=true;
    float mean[3], lit;
    int ok;
    lp_readback_(mean, &lit, &ok);
    Com_Printf("Puddle objects: captures=%u current_contents=%d\n",lp.object_captures,lp.surface_objects);
    Com_Printf("avfx_contact_info: liquid_planar frames=%u groups=%u selected=%u "
               "captures=%u (total %u) reused=%u planar=%u ssr_only=%u "
               "rejected=%u capture_failed=%u\n",
               lp.diag.frames, lp.diag.groups, lp.diag.selected, lp.diag.captures,
               lp.diag.captures_total, lp.diag.reused, lp.diag.receivers_planar,
               lp.diag.receivers_ssr_only, lp.diag.receivers_rejected,
               lp.diag.capture_failed);
    if (ok)
        Com_Printf("avfx_contact_info: liquid_planar capture_readback valid=%d plane=(%.2f %.2f %.2f %.1f) "
                   "mean=(%.3f %.3f %.3f) lit=%.1f%%\n", lp.valid ? 1 : 0,
                   lp.normal[0], lp.normal[1], lp.normal[2], lp.dist, mean[0], mean[1], mean[2], lit);
    else
        Com_Printf("avfx_contact_info: liquid_planar capture_readback unavailable (valid=%d)\n", lp.valid ? 1 : 0);
}
