/* Shared receiver capture and union coverage; no CPU plant tessellation. */
#include "gl.h"
#include "shared/surface_foliage.h"
#include "avfx_object_shadows.h"
#include "avfx_foliage.h"
#include "../client/avfx.h"

static GLuint depth_texture, depth_fbo;
static int width, height;
static bool ready;
static vec4_t shadow_sun;
static unsigned captures, draws[Q2PX_OBJECT_KINDS+1];
static unsigned flashlight_draws[Q2PX_OBJECT_KINDS+1];

static float strength(const char *name)
{
    cvar_t *v=Cvar_FindVar(name);
    return v && isfinite(v->value)?Q_clipf(v->value,0,1):0;
}

bool R_AvfxObjectShadows_FlashlightWanted(void)
{
    if(!CL_AVFX_GetFlashlightShadowsActive() ||
       !strength("cl_avfx_flashlight_shadows") || !strength("cl_avfx_surface_objects"))
        return false;
    return (glr.fd.num_avfx_grass>0 && strength("cl_avfx_surface_grass_shadow_strength")>0)
        || R_AvfxFoliage_ShadowWanted();
}

void R_AvfxObjectShadows_FlashlightReset(void)
{
    memset(flashlight_draws,0,sizeof(flashlight_draws));
}

void R_AvfxObjectShadows_FlashlightRecord(int category)
{
    if(category>=0 && category<Q2PX_OBJECT_KINDS+1)flashlight_draws[category]++;
}

void R_AvfxObjectShadows_FlashlightMeta(vec4_t meta)
{
    /* z: atlas width multiplier; w: current plant tile valid, never last-frame
     * content after OFF. y remains the existing flashlight debug selector. */
    meta[2]=glr.avfx_flashlight_shadow_plant_atlas?2.0f:1.0f;
    unsigned any=0;for(int k=0;k<Q2PX_OBJECT_KINDS+1;k++)any|=flashlight_draws[k];
    meta[3]=R_AvfxObjectShadows_FlashlightWanted() && any;
}

bool R_AvfxObjectShadows_FlashlightBegin(float amount,GLuint program,const mat4_t vp)
{
    if(!isfinite(amount) || amount<=0)return false;
    vec4_t origin,dir,color,extras;
    CL_AVFX_GetFlashlightUBO(origin,dir,color,extras);
    qglUseProgram(program);
    qglUniform1f(qglGetUniformLocation(program,"u_object_shadow"),0);
    qglUniform1f(qglGetUniformLocation(program,"u_object_flashlight"),Q_clipf(amount,0,1));
    qglUniformMatrix4fv(qglGetUniformLocation(program,"u_object_flash_vp"),1,GL_FALSE,vp);
    qglUniform4fv(qglGetUniformLocation(program,"u_object_flash_origin"),1,origin);
    qglUniform4fv(qglGetUniformLocation(program,"u_object_flash_dir"),1,dir);
    qglEnable(GL_DEPTH_TEST);qglDepthFunc(GL_LEQUAL);qglDepthMask(GL_TRUE);
    qglDisable(GL_BLEND);qglDisable(GL_CULL_FACE);qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_POLYGON_OFFSET_FILL);qglColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    return true;
}

void R_AvfxObjectShadows_Shutdown(void)
{
    if(depth_texture)qglDeleteTextures(1,&depth_texture);
    if(depth_fbo)qglDeleteFramebuffers(1,&depth_fbo);
    depth_texture=depth_fbo=0;width=height=0;ready=false;
}

bool R_AvfxObjectShadows_SunActive(void)
{
    return shadow_sun[3]>0;
}

void R_AvfxObjectShadows_PrepareView(void)
{
    ready=false;
    memset(shadow_sun,0,sizeof(shadow_sun));
    memset(draws,0,sizeof(draws));
    if(!gl_static.use_shaders || !qglBlitFramebuffer || !R_AvfxSkyStencil_DrawTargetAvailable()
       || (glr.fd.rdflags&RDF_NOWORLDMODEL))return;
    if(!strength("cl_avfx_surface_objects"))return;
    bool wanted=(glr.fd.num_avfx_grass>0 && strength("cl_avfx_surface_grass_shadow_strength")>0)
        || R_AvfxFoliage_ShadowWanted();
    if(!wanted)return;
    /* Reuse this view's already evaluated world-space sun. Calling the client
     * celestial evaluator here would advance its smoothing and exposure twice.
     * No new sky trace, mesh upload, FBO or draw is introduced. */
    const float *sun=gls.u_block.avfx_sun_dir;
    float brightness=gls.u_block.avfx_sun_color[3];
    if(isfinite(sun[0]) && isfinite(sun[1]) && isfinite(sun[2]) &&
       isfinite(brightness) && brightness>0 && sun[2]>0){
        float length=VectorLength(sun);
        if(length>0.0001f){
            VectorScale(sun,1.0f/length,shadow_sun);
            shadow_sun[3]=Q_clipf(brightness*64.0f,0,1);
        }
    }
    GLuint target=gls.framebuffer;
    int w=gls.viewport[0]+gls.viewport[2],h=gls.viewport[1]+gls.viewport[3];
    if(w<=0 || h<=0)return;
    if(w>width || h>height || !depth_fbo){
        int capacity_w=max(w,width),capacity_h=max(h,height);
        R_AvfxObjectShadows_Shutdown();
        qglGenTextures(1,&depth_texture);qglGenFramebuffers(1,&depth_fbo);
        qglActiveTexture(GL_TEXTURE0+1);qglBindTexture(GL_TEXTURE_2D,depth_texture);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_COMPARE_MODE,GL_NONE);
        qglTexImage2D(GL_TEXTURE_2D,0,GL_DEPTH24_STENCIL8,capacity_w,capacity_h,0,GL_DEPTH_STENCIL,GL_UNSIGNED_INT_24_8,NULL);
        GL_BindFramebufferTracked(GL_FRAMEBUFFER,depth_fbo);
        qglFramebufferTexture2D(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_TEXTURE_2D,depth_texture,0);
        GLenum none=GL_NONE;qglDrawBuffers(1,&none);qglReadBuffer(GL_NONE);
        bool complete=qglCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
        GL_BindFramebufferTracked(GL_FRAMEBUFFER,target);
        if(!complete){R_AvfxObjectShadows_Shutdown();goto done;}
        width=capacity_w;height=capacity_h;
    }
    /* Match the existing single-sample D24S8 scene and planar-reflection FBOs.
     * Keep the active scissor: the reflected world may own just a subrectangle. */
    qglBindFramebuffer(GL_READ_FRAMEBUFFER,target);
    qglBindFramebuffer(GL_DRAW_FRAMEBUFFER,depth_fbo);
    qglBlitFramebuffer(0,0,w,h,0,0,w,h,GL_DEPTH_BUFFER_BIT,GL_NEAREST);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER,target);
    ready=true;
    captures++;
done:
    qglActiveTexture(GL_TEXTURE0);gls.server_tmu=TMU_TEXTURE;
    gls.texnums[1]=0;
}

void R_AvfxObjectShadows_RecordDraw(int category)
{
    if(category>=0 && category<Q2PX_OBJECT_KINDS+1)draws[category]++;
}

void R_AvfxObjectShadows_Info(void)
{
    Com_Printf("Object shadow sun: weight=%.4f direction=(%.4f %.4f %.4f)\n",
        shadow_sun[3],shadow_sun[0],shadow_sun[1],shadow_sun[2]);
    Com_Printf("Object shadows: receiver_copies=%u grass=%u ivy=%u ferns=%u ready=%d\n",
        captures,draws[0],draws[1],draws[2],ready);
    Com_Printf("Plant flashlight shadows: grass=%u ivy=%u ferns=%u atlas=%d\n",
        flashlight_draws[0],flashlight_draws[1],flashlight_draws[2],
        glr.avfx_flashlight_shadow_plant_atlas);
    Com_Printf("Ground object shadows: rubble=%u soil=%u leaves=%u flashlight_rubble=%u flashlight_soil=%u flashlight_leaves=%u\n",
        draws[3],draws[4],draws[5],flashlight_draws[3],flashlight_draws[4],flashlight_draws[5]);
}

bool R_AvfxObjectShadows_Begin(float amount,GLuint program)
{
    if(!ready || !isfinite(amount) || amount<=0)return false;
    qglUseProgram(program);
    qglUniform1f(qglGetUniformLocation(program,"u_object_shadow"),Q_clipf(amount,0,1));
    qglUniform4fv(qglGetUniformLocation(program,"u_object_shadow_sun"),1,shadow_sun);
    qglUniform1i(qglGetUniformLocation(program,"u_object_shadow_depth"),1);
    qglActiveTexture(GL_TEXTURE0+1);qglBindTexture(GL_TEXTURE_2D,depth_texture);
    R_AvfxBindSceneColorDrawBuffer_();
    qglEnable(GL_DEPTH_TEST);qglDepthFunc(GL_LEQUAL);qglDepthMask(GL_FALSE);
    qglDisable(GL_CULL_FACE);
    /* Coplanar world triangles and projected plant triangles do not have
     * identical floating-point interpolation. A fixed one-D24-step clip bias
     * cannot cover that error on sloping receivers. Match the shader's slope
     * allowance, while its UNBIASED depth still rejects holes/other planes.
     * Keep LEQUAL against the live depth to protect already drawn plants. */
    qglEnable(GL_POLYGON_OFFSET_FILL);qglPolygonOffset(-1.25f,-2.0f);
    qglEnable(GL_BLEND);qglBlendEquation(GL_FUNC_ADD);
    qglBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ZERO,GL_ONE);
    qglColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_FALSE);
    qglStencilMask(AVFX_STENCIL_OWNER_OBJECT_SHADOW);
    qglClearStencil(0);qglClear(GL_STENCIL_BUFFER_BIT);
    qglEnable(GL_STENCIL_TEST);
    qglStencilFunc(GL_EQUAL,0,AVFX_STENCIL_OWNER_OBJECT_SHADOW);
    qglStencilOp(GL_KEEP,GL_KEEP,GL_INVERT);
    return true;
}

void R_AvfxObjectShadows_End(void)
{
    qglDisable(GL_POLYGON_OFFSET_FILL);qglPolygonOffset(0.0f,0.0f);
    qglStencilMask(AVFX_STENCIL_OWNER_OBJECT_SHADOW);
    qglClearStencil(0);qglClear(GL_STENCIL_BUFFER_BIT);
    qglStencilMask(0xff);qglStencilOp(GL_KEEP,GL_KEEP,GL_KEEP);
    qglDisable(GL_STENCIL_TEST);qglDisable(GL_BLEND);
    qglBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
    qglDepthMask(GL_TRUE);qglEnable(GL_DEPTH_TEST);qglDepthFunc(GL_LEQUAL);
    qglColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    qglActiveTexture(GL_TEXTURE0);gls.server_tmu=TMU_TEXTURE;gls.texnums[1]=0;
}
