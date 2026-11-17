/* Q2PRO-X resident Surface Objects foliage. GPL-2.0-or-later. */
#include "gl.h"
#include "avfx_foliage.h"
#include "refresh/surface_foliage.h"
#include "shared/surface_foliage.h"
#include "../client/avfx_surface_objects.h"
#include "../client/avfx.h"
#include "../client/avfx_surface_foliage.h"
#include "avfx_object_shadows.h"
#include "avfx_surface_materials.h"
#include "avfx_foliage_shader.inc"

typedef struct {GLuint vbo, ebo, vao; int indices, quality; float diversity, clumping;} mesh_t;
typedef struct {GLuint buffer; uint32_t generation;} resident_t;
static r_avfx_foliage_category_t snap[Q2PX_OBJECT_KINDS];
static mesh_t meshes[Q2PX_FOLIAGE_MESHES];
static resident_t resident[Q2PX_OBJECT_KINDS];
static GLuint program, style_texture;
static bool failed;
static unsigned uploads, submitted, batches_drawn, cpu_us;
static unsigned falling_draws, textured_draws;
static GLint loc_proj,loc_view,loc_styles,loc_time,loc_wind,loc_color,loc_eye;
static GLint loc_settings,loc_fog,loc_fog_on;
static GLint loc_kind;
static GLint loc_ll_origins,loc_ll_strength,loc_ll_meta,loc_dl_origins,loc_dl_colors,loc_dl_meta,loc_fl_origin_range,loc_fl_dir_cone,loc_fl_color_intensity,loc_fl_softness,loc_em_map_origins,loc_em_map_colors,loc_em_map_meta,loc_em_spawn_origins,loc_em_spawn_colors,loc_em_spawn_meta,loc_grass_celestial,loc_grass_light_p0,loc_grass_light_p1,loc_grass_light_p2;
static GLint loc_object_shadow,loc_diversity;
static GLint loc_color_variation,loc_falling,loc_fall_speed,loc_fall_amount,loc_ground_albedo,loc_ground_normal,loc_ground_base,loc_ground_textured;
static bool texture_failed;

bool R_AvfxFoliage_DrawWanted(void)
{
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++)
        if(k!=Q2PX_OBJECT_RUBBLE && k!=Q2PX_OBJECT_SOIL
            && (k!=Q2PX_OBJECT_LEAVES || snap[k].falling)
            && snap[k].enabled && snap[k].count && snap[k].instances)return true;
    return false;
}

bool R_AvfxFoliage_ShadowWanted(void)
{
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++)
        if(snap[k].enabled && snap[k].count && snap[k].shadow_strength>0)return true;
    return false;
}

void R_AvfxFoliage_Publish(int category, const r_avfx_foliage_category_t *data)
{
    if (category < 0 || category >= Q2PX_OBJECT_KINDS) return;
    if (data) snap[category] = *data;
    else memset(&snap[category], 0, sizeof(snap[category]));
}

static GLuint compile(GLenum type, const char *body)
{
    const char *header = gl_config.ver_es
        ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
        : "#version 330 core\n";
    GLuint shader = qglCreateShader(type);
    const char *strings[] = {header, body};
    qglShaderSource(shader, 2, strings, NULL); qglCompileShader(shader);
    GLint ok = 0; qglGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {0}; qglGetShaderInfoLog(shader, sizeof(log), NULL, log);
        Com_EPrintf("AVFX foliage shader compile failed: %s\n", log);
        qglDeleteShader(shader); return 0;
    }
    return shader;
}

static void restore(void)
{
    qglUseProgram(0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
    gls.u_block_dirty = true;
    qglActiveTexture(GL_TEXTURE0);
    gls.server_tmu = TMU_TEXTURE;
    gls.texnums[TMU_TEXTURE] = 0;
}

static bool build_program(void)
{
    if (program) return true;
    if (failed || !gl_static.use_shaders || !(gl_config.caps & QGL_CAP_INSTANCING)) return false;
    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_foliage_v1", foliage_vs, foliage_fs);
    if (!p) {
        GLuint v = compile(GL_VERTEX_SHADER, foliage_vs);
        GLuint f = v ? compile(GL_FRAGMENT_SHADER, foliage_fs) : 0;
        if (!v || !f) {if(v) qglDeleteShader(v); failed = true; return false;}
        p = qglCreateProgram(); qglAttachShader(p,v); qglAttachShader(p,f);
        GL_ShaderBinaryRetrievableHint(p); qglLinkProgram(p);
        GLint ok = 0; qglGetProgramiv(p,GL_LINK_STATUS,&ok);
        qglDeleteShader(v); qglDeleteShader(f);
        if (!ok) {
            char log[2048] = {0}; qglGetProgramInfoLog(p,sizeof(log),NULL,log);
            Com_EPrintf("AVFX foliage program link failed: %s\n",log);
            qglDeleteProgram(p); failed = true; return false;
        }
        GL_ShaderBinarySaveNamed("avfx_foliage_v1",p,foliage_vs,foliage_fs);
    }
    program = p;
#define LOC(n) loc_##n=qglGetUniformLocation(p,"u_" #n)
    LOC(proj);LOC(view);LOC(styles);LOC(time);LOC(wind);LOC(color);LOC(eye);
    LOC(settings);LOC(fog);LOC(fog_on);
    LOC(kind);LOC(ll_origins);LOC(ll_strength);LOC(ll_meta);LOC(dl_origins);LOC(dl_colors);LOC(dl_meta);LOC(fl_origin_range);LOC(fl_dir_cone);LOC(fl_color_intensity);LOC(fl_softness);LOC(em_map_origins);LOC(em_map_colors);LOC(em_map_meta);LOC(em_spawn_origins);LOC(em_spawn_colors);LOC(em_spawn_meta);
    LOC(grass_celestial);LOC(grass_light_p0);LOC(grass_light_p1);LOC(grass_light_p2);
    LOC(object_shadow);LOC(diversity);LOC(color_variation);LOC(falling);LOC(fall_speed);LOC(fall_amount);
    LOC(ground_albedo);LOC(ground_normal);LOC(ground_base);LOC(ground_textured);
#undef LOC
    qglUseProgram(p);qglUniform1i(loc_ground_albedo,2);qglUniform1i(loc_ground_normal,3);qglUseProgram(0);
    qglGenTextures(1,&style_texture); qglActiveTexture(GL_TEXTURE0);
    qglBindTexture(GL_TEXTURE_2D,style_texture);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    qglTexImage2D(GL_TEXTURE_2D,0,GL_R32F,MAX_LIGHTSTYLES,1,0,GL_RED,GL_FLOAT,NULL);
    restore(); return true;
}

static bool build_mesh(int id, int quality, float diversity, float clumping)
{
    mesh_t *m=&meshes[id];
    if(m->vao && m->quality==quality && m->diversity==diversity && m->clumping==clumping) return true;
    q2px_foliage_mesh_t *data=calloc(1,sizeof(*data));
    if (!data) {Com_WPrintf("AVFX foliage: mesh allocation failed\n");return false;}
    if(!Q2PX_FoliageBuildMesh(id/Q2PX_FOLIAGE_VARIANTS,id%Q2PX_FOLIAGE_VARIANTS,quality,diversity,clumping,data)){free(data);return false;}
    GLuint vao=0,vbo=0,ebo=0;
    qglGenVertexArrays(1,&vao);qglGenBuffers(1,&vbo);qglGenBuffers(1,&ebo);
    qglBindVertexArray(vao);
    qglBindBuffer(GL_ARRAY_BUFFER,vbo);
    qglBufferData(GL_ARRAY_BUFFER,data->num_vertices*sizeof(data->vertices[0]),data->vertices,GL_STATIC_DRAW);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER,ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER,data->num_indices*sizeof(uint16_t),data->indices,GL_STATIC_DRAW);
    const int sizes[]={3,3,4};const size_t offsets[]={0,12,24};
    for(int i=0;i<3;i++){
        qglEnableVertexAttribArray(i);qglVertexAttribDivisor(i,0);
        qglVertexAttribPointer(i,sizes[i],GL_FLOAT,GL_FALSE,sizeof(q2px_foliage_vertex_t),(void*)offsets[i]);
    }
    if(m->vao)qglDeleteVertexArrays(1,&m->vao);
    if(m->vbo)qglDeleteBuffers(1,&m->vbo);
    if(m->ebo)qglDeleteBuffers(1,&m->ebo);
    *m=(mesh_t){vbo,ebo,vao,data->num_indices,quality,diversity,clumping};
    free(data);restore();return true;
}

bool R_AvfxFoliage_Prewarm(void)
{
    if(!CL_AVFX_SurfaceObjects_Configured() || !CL_AVFX_Foliage_Configured())return false;
    if(!build_program())return false;
    const char *names[]={"cl_avfx_surface_ivy","cl_avfx_surface_ferns","cl_avfx_surface_rubble","cl_avfx_surface_soil","cl_avfx_surface_leaves"};
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++){
        cvar_t *on=Cvar_FindVar(names[k]);if(!on || !on->integer)continue;
        if(k==Q2PX_OBJECT_RUBBLE || k==Q2PX_OBJECT_SOIL) {
            unsigned albedo,normal;int base;
            if(!texture_failed && !R_AvfxSurfaceMaterials_ObjectTextures(&albedo,&normal,&base)) {
                Com_WPrintf("Surface Objects: ground material textures unavailable; stones and soil stay inert\n");
                texture_failed=true;
            }
        }
        char name[96];Q_snprintf(name,sizeof(name),"%s_quality",names[k]);
        cvar_t *q=Cvar_FindVar(name);int quality=q?Q_clip(q->integer,0,3):3;
        Q_snprintf(name,sizeof(name),"%s_diversity",names[k]);
        cvar_t *d=Cvar_FindVar(name);float diversity=d && isfinite(d->value)?Q_clipf(d->value,0,1):1;
        Q_snprintf(name,sizeof(name),"%s_clumping",names[k]);
        cvar_t *c=Cvar_FindVar(name);
        float clumping=k!=Q2PX_OBJECT_FERN && c && isfinite(c->value)?Q_clipf(c->value,0,1):0;
        for(int j=0;j<(diversity>0?Q2PX_FOLIAGE_VARIANTS:1);j++)
            if(!build_mesh(k*Q2PX_FOLIAGE_VARIANTS+j,quality,diversity,clumping))return false;
    }
    return true;
}

/* Homogeneous bounds use the actual current view/projection, including
 * reflections. No reuse of a main-camera frustum/visible list. */
static bool outside(const r_avfx_foliage_batch_t *b,const mat4_t vp)
{
    unsigned all=63;
    for(int i=0;i<8;i++){
        float x=(i&1)?b->maxs[0]:b->mins[0],y=(i&2)?b->maxs[1]:b->mins[1],z=(i&4)?b->maxs[2]:b->mins[2];
        float v[4];for(int j=0;j<4;j++)v[j]=vp[j]*x+vp[j+4]*y+vp[j+8]*z+vp[j+12];
        if(!isfinite(v[3]))return false;
        float w=v[3]+0.001f;unsigned mask=0;
        for(int j=0;j<3;j++){if(v[j]<-w)mask|=1u<<(j*2);if(v[j]>w)mask|=2u<<(j*2);}
        all&=mask;
    }
    return all!=0;
}

static bool visible(const r_avfx_foliage_batch_t *b,const mat4_t vp,const visrow_t *pvs,bool reflected)
{
    if(outside(b,vp))return false;
    /* Virtual reflected eyes can be inside solid. Fail open on source-PVS
     * uncertainty; the current reflected homogeneous frustum still applies. */
    if(reflected || !pvs || b->num_leaves<=0)return true;
    for(int i=0;i<b->num_leaves;i++){
        if(b->clusters[i]<0)continue;
        bool area=!glr.fd.areabits || b->areas[i]<0 || Q_IsBitSet(glr.fd.areabits,b->areas[i]);
        if(area && Q_IsBitSet(pvs->b,b->clusters[i]))return true;
    }
    return false;
}

static void lighting_sources(void)
{
    qglUniform4fv(loc_ll_origins,8,(const GLfloat *)gls.u_block.avfx_lightning_local_origins);
    qglUniform4fv(loc_ll_strength,8,(const GLfloat *)gls.u_block.avfx_lightning_local_strength);
    qglUniform4fv(loc_ll_meta,1,(const GLfloat *)gls.u_block.avfx_lightning_local_meta);
    qglUniform4fv(loc_dl_origins,16,(const GLfloat *)gls.u_block.gl_dynamic_local_origins);
    qglUniform4fv(loc_dl_colors,16,(const GLfloat *)gls.u_block.gl_dynamic_local_colors);
    qglUniform4fv(loc_dl_meta,1,(const GLfloat *)gls.u_block.gl_dynamic_local_meta);
    qglUniform4fv(loc_fl_origin_range,1,(const GLfloat *)gls.u_block.avfx_flashlight_origin_range);
    qglUniform4fv(loc_fl_dir_cone,1,(const GLfloat *)gls.u_block.avfx_flashlight_dir_cone);
    qglUniform4fv(loc_fl_color_intensity,1,(const GLfloat *)gls.u_block.avfx_flashlight_color_intensity);
    qglUniform4fv(loc_fl_softness,1,(const GLfloat *)gls.u_block.avfx_flashlight_softness_extras);
    qglUniform4fv(loc_em_map_origins,32,(const GLfloat *)gls.u_block.avfx_emissive_map_origins);
    qglUniform4fv(loc_em_map_colors,32,(const GLfloat *)gls.u_block.avfx_emissive_map_colors);
    qglUniform4fv(loc_em_map_meta,1,(const GLfloat *)gls.u_block.avfx_emissive_map_meta);
    qglUniform4fv(loc_em_spawn_origins,16,(const GLfloat *)gls.u_block.avfx_emissive_spawn_origins);
    qglUniform4fv(loc_em_spawn_colors,16,(const GLfloat *)gls.u_block.avfx_emissive_spawn_colors);
    qglUniform4fv(loc_em_spawn_meta,1,(const GLfloat *)gls.u_block.avfx_emissive_spawn_meta);
}

void R_AvfxFoliage_DrawFlashlight(const mat4_t vp)
{
    if(!R_AvfxFoliage_ShadowWanted() || !build_program())return;
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++){
        const r_avfx_foliage_category_t *s=&snap[k];
        if(!s->enabled || !s->count || !s->instances || s->shadow_strength<=0)continue;
        bool ready=true;
        for(int j=0;j<(s->diversity>0?Q2PX_FOLIAGE_VARIANTS:1);j++)
            if(!build_mesh(k*Q2PX_FOLIAGE_VARIANTS+j,s->quality,s->diversity,s->clumping)){ready=false;break;}
        if(!ready)continue;
        resident_t *r=&resident[k];
        if(!r->buffer)qglGenBuffers(1,&r->buffer);
        if(r->generation!=s->generation){
            qglBindBuffer(GL_ARRAY_BUFFER,r->buffer);
            qglBufferData(GL_ARRAY_BUFFER,s->count*sizeof(*s->instances),s->instances,GL_STATIC_DRAW);
            r->generation=s->generation;uploads++;
        }
        R_AvfxObjectShadows_FlashlightBegin(s->shadow_strength,program,vp);
        qglUniform1f(loc_diversity,s->diversity);
        qglUniform1f(loc_falling,0);qglUniform1f(loc_fall_speed,s->fall_speed);qglUniform1f(loc_fall_amount,s->fall_amount);
        qglUniform1f(loc_color_variation,s->color_variation);
        qglUniform1i(loc_kind,k);qglUniform1f(loc_time,glr.fd.time);qglUniform1f(loc_wind,s->wind);
        for(int i=0;i<s->num_batches;i++){
            const r_avfx_foliage_batch_t *b=&s->batches[i];
            /* Light frustum, not the player's camera/PVS. Wind-inclusive bounds.
             * Fragment cone/range and BSP shadow depth perform exact rejection. */
            if(outside(b,vp))continue;
            const mesh_t *m=&meshes[b->mesh];qglBindVertexArray(m->vao);
            qglBindBuffer(GL_ARRAY_BUFFER,r->buffer);
            for(int lane=0;lane<8;lane++){
                size_t offset=(size_t)b->first*sizeof(*s->instances)+lane*sizeof(vec4_t);
                qglEnableVertexAttribArray(3+lane);qglVertexAttribDivisor(3+lane,1);
                qglVertexAttribPointer(3+lane,4,GL_FLOAT,GL_FALSE,sizeof(*s->instances),(void*)offset);
            }
            qglDrawElementsInstanced(GL_TRIANGLES,m->indices,GL_UNSIGNED_SHORT,NULL,b->count);
            R_AvfxObjectShadows_FlashlightRecord(k+1);
            GL_GpuTimerMarkWork(1);c.batchesDrawn++;c.trisDrawn+=(m->indices/3)*b->count;
        }
        qglUniform1f(qglGetUniformLocation(program,"u_object_flashlight"),0);
    }
}

void R_AvfxFoliage_Draw(bool reflected)
{
    if (!reflected) {submitted=0;batches_drawn=0;cpu_us=0;}
    if(glr.fd.rdflags&RDF_NOWORLDMODEL)return;
    bool enabled=false;for(int k=0;k<Q2PX_OBJECT_KINDS;k++)enabled|=snap[k].enabled;
    if(!enabled)return;
    if(!build_program())return;
    unsigned t0=Sys_Microseconds();
    bool timed=GL_GpuTimerBeginScoped(GPUT_AVFX_FOLIAGE);
    mat4_t vp;GL_MultMatrix(vp,gls.proj_matrix,glr.viewmatrix);
    visrow_t pvs;const visrow_t *visibility=NULL;
    const bsp_t *bsp=gl_static.world.cache;
    if(!reflected && bsp && bsp->vis && !gl_novis->integer){
        const mleaf_t *eye=BSP_PointLeaf(bsp->nodes,glr.fd.vieworg);
        if(eye->cluster>=0){
            BSP_ClusterVis(bsp,&pvs,eye->cluster,DVIS_PVS);
            /* At water boundaries the world renderer uses the union of both
             * view clusters. Do not reject plants visible through that union. */
            if (glr.viewcluster2>=0 && glr.viewcluster2!=eye->cluster) {
                visrow_t other; BSP_ClusterVis(bsp,&other,glr.viewcluster2,DVIS_PVS);
                for(size_t i=0;i<sizeof(pvs.b);i++)pvs.b[i]|=other.b[i];
            }
            visibility=&pvs;
        }
    }
    GLfloat styles[MAX_LIGHTSTYLES];
    for(int i=0;i<MAX_LIGHTSTYLES;i++)styles[i]=glr.fd.lightstyles?(LIGHT_STYLE(i))->white:1.0f;
    qglActiveTexture(GL_TEXTURE0);qglBindTexture(GL_TEXTURE_2D,style_texture);
    qglTexSubImage2D(GL_TEXTURE_2D,0,0,0,MAX_LIGHTSTYLES,1,GL_RED,GL_FLOAT,styles);
    qglUseProgram(program); lighting_sources();
    submitted=0;batches_drawn=0;
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++){
        const r_avfx_foliage_category_t *s=&snap[k];
        if(!s->enabled || !s->count || !s->instances)continue;
        if(reflected && (k==Q2PX_OBJECT_RUBBLE || k==Q2PX_OBJECT_SOIL
            || (k==Q2PX_OBJECT_LEAVES && !s->falling)))continue;
        bool ready=true;
        for(int j=0;j<(s->diversity>0?Q2PX_FOLIAGE_VARIANTS:1);j++)
            if(!build_mesh(k*Q2PX_FOLIAGE_VARIANTS+j,s->quality,s->diversity,s->clumping)){ready=false;break;}
        if(!ready)continue;
        resident_t *r=&resident[k];
        if(!r->buffer)qglGenBuffers(1,&r->buffer);
        if(r->generation!=s->generation){
            qglBindBuffer(GL_ARRAY_BUFFER,r->buffer);
            qglBufferData(GL_ARRAY_BUFFER,s->count*sizeof(*s->instances),s->instances,GL_STATIC_DRAW);
            r->generation=s->generation;uploads++;
        }
        qglUseProgram(program);
        qglUniform1f(loc_diversity,s->diversity);
        qglUniform1f(loc_falling,0);qglUniform1f(loc_fall_speed,s->fall_speed);qglUniform1f(loc_fall_amount,s->fall_amount);
        qglUniform1f(loc_color_variation,s->color_variation);
        qglUniformMatrix4fv(loc_proj,1,GL_FALSE,gls.proj_matrix);
        qglUniformMatrix4fv(loc_view,1,GL_FALSE,glr.viewmatrix);
        qglUniform1i(loc_kind,k);qglUniform1i(loc_styles,0);qglUniform1f(loc_time,glr.fd.time);qglUniform1f(loc_wind,s->wind);
        GLfloat celestial[4];CL_AVFX_GetSurfaceObjectCelestialLighting(celestial,s->light_sky);
        qglUniform4fv(loc_grass_celestial,1,celestial);
        qglUniform4fv(loc_grass_light_p0,1,s->light_p0);
        qglUniform4fv(loc_grass_light_p1,1,s->light_p1);
        qglUniform4fv(loc_grass_light_p2,1,s->light_p2);
        qglUniform3fv(loc_color,1,s->color);qglUniform3fv(loc_eye,1,glr.fd.vieworg);
        GLfloat settings[]={s->static_strength,s->dynamic_strength,s->roughness,s->diversity};
        qglUniform1i(loc_ground_albedo,2);qglUniform1i(loc_ground_normal,3);
        qglUniform1f(loc_ground_textured,0);
        if(k==Q2PX_OBJECT_RUBBLE || k==Q2PX_OBJECT_SOIL) {
            unsigned albedo,normal;int base;
            if(texture_failed || !R_AvfxSurfaceMaterials_ObjectTextures(&albedo,&normal,&base)) {
                if(!texture_failed)Com_WPrintf("Surface Objects: ground material textures unavailable; stones and soil stay inert\n");
                texture_failed=true;continue;
            }
            GL_ForceTextureArray(2,albedo);GL_ForceTextureArray(3,normal);
            qglUniform1i(loc_ground_base,base);qglUniform1f(loc_ground_textured,1);
            qglActiveTexture(GL_TEXTURE0);qglBindTexture(GL_TEXTURE_2D,style_texture);
        }
        qglUniform4fv(loc_settings,1,settings);qglUniform4fv(loc_fog,1,gls.u_block.fog_color);
        qglUniform1f(loc_fog_on,(glr.fog_bits&GLS_FOG_GLOBAL)?1.0f:0.0f);
        R_AvfxBindSceneColorDrawBuffer_();
        qglEnable(GL_DEPTH_TEST);qglDepthFunc(GL_LEQUAL);qglDepthMask(GL_TRUE);
        qglDisable(GL_STENCIL_TEST);qglDisable(GL_BLEND);qglDisable(GL_CULL_FACE);qglDisable(GL_POLYGON_OFFSET_FILL);
        qglColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        for(int pass=s->shadow_strength>0?0:1;pass<(k==Q2PX_OBJECT_LEAVES && s->falling?3:2);pass++){
        if(reflected && k==Q2PX_OBJECT_LEAVES && pass!=2)continue;
        bool falling=pass==2;
        qglUniform1f(loc_falling,falling?1:0);
        if(falling){qglEnable(GL_BLEND);qglBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);qglDepthMask(GL_FALSE);}
        bool shadow=pass==0;
        if(shadow && !R_AvfxObjectShadows_Begin(s->shadow_strength,program))continue;
        if(!shadow)qglUniform1f(loc_object_shadow,0);
        for(int i=0;i<s->num_batches;i++){
            const r_avfx_foliage_batch_t *b=&s->batches[i];
            if(shadow){
                r_avfx_foliage_batch_t bounds=*b;
                float extent=Distance(b->mins,b->maxs)*0.45f;
                /* Projection tilt is capped at 3 heights, so displacement is
                 * at most sqrt(10) heights. Use the largest PLANT envelope,
                 * not 3x the 256-unit grouped cell; no per-frame rebuild. */
                if(k!=Q2PX_OBJECT_IVY && R_AvfxObjectShadows_SunActive())
                    extent=max(extent,b->shadow_extent*3.2f);
                for(int j=0;j<3;j++){bounds.mins[j]-=extent;bounds.maxs[j]+=extent;}
                if(!visible(&bounds,vp,visibility,reflected))continue;
            }else if(!visible(b,vp,visibility,reflected))continue;
            const mesh_t *m=&meshes[b->mesh];qglBindVertexArray(m->vao);
            qglBindBuffer(GL_ARRAY_BUFFER,r->buffer);
            for(int lane=0;lane<8;lane++){
                size_t offset=(size_t)b->first*sizeof(*s->instances)+lane*sizeof(vec4_t);
                qglEnableVertexAttribArray(3+lane);qglVertexAttribDivisor(3+lane,1);
                qglVertexAttribPointer(3+lane,4,GL_FLOAT,GL_FALSE,sizeof(*s->instances),(void*)offset);
            }
            qglDrawElementsInstanced(GL_TRIANGLES,m->indices,GL_UNSIGNED_SHORT,NULL,b->count);
            if(falling)falling_draws++;
            if(!shadow && (k==Q2PX_OBJECT_RUBBLE || k==Q2PX_OBJECT_SOIL))textured_draws++;
            if(shadow)R_AvfxObjectShadows_RecordDraw(k+1);
            GL_GpuTimerMarkWork(1);if(!shadow){submitted+=b->count;batches_drawn++;}
            c.batchesDrawn++;c.trisDrawn+=(m->indices/3)*b->count;
        }
        if(shadow)R_AvfxObjectShadows_End();
        if(falling){qglDisable(GL_BLEND);qglDepthMask(GL_TRUE);qglUniform1f(loc_falling,0);}
        }
    }
    restore();GL_StateBits(GLS_DEFAULT);
    GL_GpuTimerEndScoped(timed);cpu_us=Sys_Microseconds()-t0;
}

void R_AvfxFoliage_Shutdown(void)
{
    for(int i=0;i<Q2PX_FOLIAGE_MESHES;i++){
        if(meshes[i].vao)qglDeleteVertexArrays(1,&meshes[i].vao);
        if(meshes[i].vbo)qglDeleteBuffers(1,&meshes[i].vbo);
        if(meshes[i].ebo)qglDeleteBuffers(1,&meshes[i].ebo);
    }
    for(int i=0;i<Q2PX_OBJECT_KINDS;i++)if(resident[i].buffer)qglDeleteBuffers(1,&resident[i].buffer);
    if(program)qglDeleteProgram(program);
    if(style_texture)qglDeleteTextures(1,&style_texture);
    memset(meshes,0,sizeof(meshes));memset(resident,0,sizeof(resident));
    program=0;style_texture=0;failed=false;texture_failed=false;uploads=submitted=batches_drawn=cpu_us=0;
    falling_draws=textured_draws=0;
}

void R_AvfxFoliage_Info(void)
{
    R_AvfxObjectShadows_Info();
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++) {
        float sky[4];CL_AVFX_GetSurfaceObjectCelestialLighting(sky,snap[k].light_sky);
        Com_Printf("Object lighting %d: master=%.0f sky=(%.4f %.4f %.4f) static=%.2f min=%.2f lift=%.2f local=(%.2f %.2f %.2f %.2f)\n",
            k,snap[k].light_p0[0],sky[0],sky[1],sky[2],snap[k].light_p0[1],snap[k].light_p0[2],snap[k].light_p0[3],
            snap[k].light_p1[0],snap[k].light_p1[1],snap[k].light_p1[2],snap[k].light_p2[0]);
    }
    Com_Printf("Foliage GPU: uploads=%u submitted=%u batches=%u cpu_us=%u failed=%d\n",
               uploads,submitted,batches_drawn,cpu_us,failed);
    Com_Printf("Ground GPU: textured_draws=%u falling_draws=%u texture_failed=%d\n",textured_draws,falling_draws,texture_failed);
}
