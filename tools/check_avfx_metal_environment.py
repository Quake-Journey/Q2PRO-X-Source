#!/usr/bin/env python3
"""Execute production environment ownership/publication code with counted GL I/O.

Real GL capture and complete GLSL compilation are separate runtime/GPU gates.
This fixture proves lifetime/publication, not visual quality or driver behavior.
"""
import argparse
from pathlib import Path
import os
import subprocess
import sys
from check_avfx_metal_pipeline import ROOT, block


def clip_functions():
    """Use the engine's exact typed helpers; a macro hid integer truncation."""
    source=(ROOT/'inc/shared/shared.h').read_text(encoding='utf-8')
    result=''
    for name in ('Q_clip','Q_clipf'):
        at=source.index(name+'(');begin=source.rfind('\n',0,at)+1
        result+=source[begin:source.index('{',at)]+block(source,at)+'\n'
    return result


def fixture(source):
    def fn(name):
        at=source.index(name+'(')
        begin=source.rfind('\n',0,at)+1
        return source[begin:source.index('{',at)]+block(source,at)
    state=source[source.index('#define AVFX_ENV_PROBES'):source.index('} avfx_env;')+len('} avfx_env;')]
    pre=r'''
#include <assert.h>
#include <stdbool.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define Z_Malloc malloc
#define Z_Free free
typedef unsigned GLuint;
typedef float vec3_t[3];
typedef float vec4_t[4];
typedef struct {vec3_t normal;float dist;} cplane_t;
typedef struct {unsigned edge,vert;} msurfedge_t;
typedef struct {unsigned v[2];} medge_t;
typedef struct {vec3_t point;} mvertex_t;
typedef struct {int drawflags,drawframe,cls;bool armed;int numsurfedges;msurfedge_t *firstsurfedge;cplane_t *plane;} mface_t;
typedef struct {int contents[2],cluster;vec3_t mins,maxs;int visframe,numleaffaces;mface_t **firstleafface;} mleaf_t;
typedef struct {mleaf_t *nodes;int numleafs;mleaf_t *leafs;mface_t *faces;int numfaces;medge_t *edges;mvertex_t *vertices;} bsp_t;
#define SURFMAT_TMU_ENVIRONMENT 8
#define GL_TEXTURE_2D_ARRAY 0
CLIP_FUNCTIONS
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
#define Vector4Clear(a) memset(a,0,sizeof(vec4_t))
#define VectorSubtract(a,b,c) do{for(int z=0;z<3;z++)(c)[z]=(a)[z]-(b)[z];}while(0)
#define VectorLength(v) sqrtf((v)[0]*(v)[0]+(v)[1]*(v)[1]+(v)[2]*(v)[2])
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define PlaneDiffFast(p,q) (DotProduct(p,(q)->normal)-(q)->dist)
#define DSURF_PLANEBACK 16
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define CONTENTS_SOLID 1
#define SURF_SKY 1
#define SURF_NODRAW 2
#define SURF_TRANS_MASK 4
#define SURF_WARP 8
#define GL_RGBA 0
#define GL_FLOAT 0
#define RDF_NOWORLDMODEL 1
static const mleaf_t *BSP_PointLeaf(const mleaf_t *nodes,const vec3_t p){return &nodes[p[0]>0];}
static bool avfx_environment_visible(const mleaf_t *nodes,const vec3_t a,const vec3_t b){return true;}
typedef struct {void *surf;vec3_t pos;} lightpoint_t;
static void BSP_LightPoint(lightpoint_t *hit,const vec3_t a,const vec3_t b,mleaf_t *nodes,int flags){
    hit->surf=(void*)1;VectorCopy(a,hit->pos);
    for(int i=0;i<3;i++)if(a[i]!=b[i])hit->pos[i]=b[i]>a[i]?512:-512;
}
static void init_world(bsp_t *bsp){
    static mleaf_t leafs[2]={{{0},0,{-512,-512,-512},{0,512,512}},{{0},1,{0,-512,-512},{512,512,512}}};
    static mface_t faces[2]={{0,1,2,true},{0,1,2,true}};
    static cplane_t plane={{0,0,1},-64};
    static mvertex_t vertices[]={{{-500,-500,-64}},{{500,-500,-64}},{{500,500,-64}},{{-500,500,-64}}};
    static medge_t edges[]={{{0,1}},{{1,2}},{{2,3}},{{3,0}}};
    static msurfedge_t se[]={{0,0},{1,0},{2,0},{3,0}};
    for(int i=0;i<2;i++){faces[i].plane=&plane;faces[i].numsurfedges=4;faces[i].firstsurfedge=se;}
    bsp->edges=edges;bsp->vertices=vertices;
    static mface_t *refs[2]={&faces[0],&faces[1]};
    for(int i=0;i<2;i++){leafs[i].visframe=1;leafs[i].numleaffaces=1;leafs[i].firstleafface=&refs[i];}
    bsp->nodes=bsp->leafs=leafs;bsp->numleafs=2;
    bsp->faces=faces;bsp->numfaces=2;
}
static struct {struct {bsp_t *cache;} world;bool use_shaders;} gl_static;
static struct {int max_array_texture_layers;} gl_config={2048};
static struct {struct {vec3_t vieworg;float time;int rdflags;} fd;bool avfx_environment_capture;int visframe,drawframe;} glr;
static struct {struct {vec4_t avfx_environment,avfx_environment_mins,avfx_environment_maxs,avfx_surfmat_cov_shared,avfx_environment_probes[128][3],avfx_environment_blend,avfx_surfmat_cov[2][15],avfx_metal_controls[2];} u_block;unsigned texnum_arrays[9];bool u_block_dirty;} gls;
static unsigned r_registration_sequence=1;
static uint64_t Sys_Microseconds(void){static uint64_t tick;return ++tick;}
static int allocations,deletes,captures,mips,bound;
static bool wanted=true,allocate_ok=true;
static bool box_out=false;
#define CULL_OUT 1
static int GL_CullBox(const vec3_t bounds[2]){return box_out?CULL_OUT:0;}
static void qglDeleteTextures(int n,GLuint *p){deletes+=n;}
static void qglDeleteFramebuffers(int n,GLuint *p){}
static void qglDeleteRenderbuffers(int n,GLuint *p){}
static void GL_BindTextureArray(int unit,GLuint p){bound=p;}
static void GL_ForceTextureArray(int unit,GLuint p){bound=p;}
static void qglGenerateMipmap(int target){mips++;}
static bool R_AvfxSurfaceMaterials_Requested(void){return wanted;}
static bool R_AvfxSurfaceMaterials_DrawArmed(void){return true;}
static void R_AvfxSurfaceDrawing_FaceState(int i,int *cls,bool *armed){*cls=gl_static.world.cache->faces[i].cls;*armed=gl_static.world.cache->faces[i].armed;}
static struct {int integer;} draw_cvar={1},*gl_drawworld=&draw_cvar;
static bool qglFramebufferTextureLayer=true;
static bool qglBlitFramebuffer=true;
static void qglTexSubImage3D(int a,int b,int c,int d,int e,int f,int g,int h,int i,int j,void *data){}
'''
    pre=pre.replace('CLIP_FUNCTIONS',clip_functions())
    stubs=r'''
static bool avfx_environment_allocate(int size){
    allocations++;
    if(!allocate_ok){R_AvfxEnvironment_Reset();return false;}
    avfx_env.size=size;avfx_env.texture[0]=11;
    avfx_env.fbo=13;avfx_env.depth=14;return true;
}
static void avfx_environment_capture_face(void){captures++;}
static void avfx_environment_filter_face(void){mips++;}
'''
    test=r'''
int main(void){
    bsp_t worlds[2]={0};init_world(&worlds[0]);init_world(&worlds[1]);gl_static.world.cache=&worlds[0];
    gl_static.use_shaders=true;glr.visframe=glr.drawframe=1;
    for(int i=0;i<2;i++){
        vec4_t *v=gls.u_block.avfx_surfmat_cov[i];
        v[10][3]=v[11][3]=v[13][3]=v[1][0]=v[1][1]=v[0][0]=1;
        gls.u_block.avfx_metal_controls[i][0]=1;
    }
    R_AvfxEnvironment_Update();assert(avfx_env.valid&&captures==1&&mips==1&&bound==11);
    assert(avfx_env.grid_cells>0&&avfx_env.grid_ids&&avfx_env.grid_marks);
    assert(gls.u_block.avfx_environment_probes[0][0][3]==0); // partial cube never sampled
    gls.u_block_dirty=false;R_AvfxEnvironment_Bind();assert(!gls.u_block_dirty);
    for(int i=0;i<100;i++)R_AvfxEnvironment_Update();assert(captures==1&&allocations==1); // fixed-time calls cannot bypass budget
    for(int i=0;i<4;i++){glr.fd.time+=.1f;R_AvfxEnvironment_Update();assert(!avfx_env.probes[0].valid);}
    glr.fd.time+=.1f;R_AvfxEnvironment_Update();assert(captures==6&&mips==6&&avfx_env.probes[0].valid);
    glr.fd.time+=.1f;R_AvfxEnvironment_Update();
    assert(gls.u_block.avfx_environment_probes[0][2][3]>.3f&&gls.u_block.avfx_environment_probes[0][2][3]<.5f);
    glr.avfx_environment_capture=true;R_AvfxEnvironment_Bind();assert(bound==0&&gls.u_block.avfx_environment[3]==0);
    glr.avfx_environment_capture=false;R_AvfxEnvironment_Bind();assert(bound==11);
    for(int i=0;i<20;i++){glr.fd.time+=.1f;R_AvfxEnvironment_Update();}
    assert(avfx_env.probes[0].valid&&avfx_env.probes[1].valid);
    int before_frustum=captures;box_out=true;
    glr.fd.time+=.1f;R_AvfxEnvironment_Update();
    assert(captures==before_frustum&&avfx_env.needed==0);box_out=false;
    // A forward-visible mark alone cannot request the back of an opaque wall.
    int before_backface=captures;glr.fd.vieworg[2]=-128;
    glr.fd.time+=.1f;R_AvfxEnvironment_Update();
    assert(captures==before_backface&&avfx_env.needed==0);
    glr.fd.vieworg[2]=0;
    // All receivers hidden: no new work, but completed map-owned sources survive.
    int frozen_captures=captures;glr.drawframe=2;
    for(int i=0;i<100;i++){glr.fd.time+=.1f;R_AvfxEnvironment_Update();}
    assert(captures==frozen_captures&&avfx_env.needed==0&&!avfx_env.building);
    assert(avfx_env.probes[0].valid&&avfx_env.probes[0].origin[0]==-256);
    // Live reflection controls, NOT the AVFX master: one lane keeps ownership,
    // both zero release CPU metadata and GPU storage and prevent reallocation.
    gls.u_block.avfx_metal_controls[0][0]=0;R_AvfxEnvironment_Update();assert(avfx_env.valid);
    gls.u_block.avfx_metal_controls[1][0]=0;R_AvfxEnvironment_Update();
    assert(!avfx_env.valid&&!avfx_env.grid_ids&&!avfx_env.grid_marks&&!avfx_env.receivers&&!avfx_env.texture[0]);
    int frozen_allocations=allocations;
    for(int i=0;i<100;i++)R_AvfxEnvironment_Update();assert(allocations==frozen_allocations&&captures==frozen_captures);
    gls.u_block.avfx_metal_controls[0][0]=1;glr.drawframe=1;R_AvfxEnvironment_Update();assert(avfx_env.valid);
    int old_deletes=deletes;
    wanted=false;R_AvfxEnvironment_Update();assert(!avfx_env.valid&&avfx_env.texture[0]==0);
    assert(deletes==old_deletes+1);
    wanted=true;R_AvfxEnvironment_Update();assert(avfx_env.valid);
    old_deletes=deletes;gl_static.world.cache=&worlds[1];R_AvfxEnvironment_Update();assert(avfx_env.valid&&deletes==old_deletes+1);
    glr.fd.vieworg[0]=1000;R_AvfxEnvironment_Update();assert(avfx_env.valid&&avfx_env.probes[0].origin[0]==-256);
    gls.u_block.avfx_surfmat_cov_shared[1]=3;R_AvfxEnvironment_Update();assert(avfx_env.size==128&&avfx_env.valid);
    r_registration_sequence++;allocate_ok=false;int failed_captures=captures;
    R_AvfxEnvironment_Update();assert(avfx_env.failed&&!avfx_env.valid&&captures==failed_captures);
    int failed_allocations=allocations;for(int i=0;i<100;i++)R_AvfxEnvironment_Update();assert(allocations==failed_allocations);
    wanted=false;R_AvfxEnvironment_Update();assert(!avfx_env.failed);
    wanted=true;allocate_ok=true;for(int i=0;i<12;i++)R_AvfxEnvironment_Update();assert(avfx_env.valid);
    R_AvfxEnvironment_Reset();assert(!avfx_env.texture[0]&&!avfx_env.valid);
    puts("environment lifecycle/publication PASS");return 0;
}
'''
    grid=(ROOT/'src/refresh/avfx_environment_grid.inc').read_text(encoding='utf-8')
    return pre+state+fn('avfx_environment_wanted')+fn('R_AvfxEnvironment_Reset')+fn('R_AvfxEnvironment_Bind')+stubs+''.join(fn(n) for n in (
        'avfx_environment_seed','avfx_environment_bounds','avfx_environment_plan','avfx_environment_start'))+grid+fn('R_AvfxEnvironment_Update')+test


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--out',type=Path,required=True);args=ap.parse_args()
    args.out.mkdir(parents=True,exist_ok=True)
    source=(ROOT/'src/refresh/avfx_reflection_environment.inc').read_text(encoding='utf-8')
    at=source.index('static bool avfx_environment_visible(')
    actual=source[at:source.index('{',at)]+block(source,at)
    visibility=r'''
#include <assert.h>
#include <stdbool.h>
typedef float vec3_t[3];
typedef struct {vec3_t normal;float dist;} cplane_t;
typedef struct mnode_s {cplane_t *plane;struct mnode_s *children[2];} mnode_t;
typedef struct {cplane_t *plane;int contents[2];} mleaf_t;
#define CONTENTS_SOLID 1
#define PlaneDiffFast(p,q) ((p)[0]*(q)->normal[0]+(p)[1]*(q)->normal[1]+(p)[2]*(q)->normal[2]-(q)->dist)
'''+clip_functions()+actual+r'''
int main(void){
    mleaf_t air={0},solid={0,{1,0}};
    cplane_t pa={{1,0,0},0},pb={{1,0,0},-8};
    mnode_t back={&pb,{(mnode_t*)&solid,(mnode_t*)&air}};
    mnode_t root={&pa,{(mnode_t*)&air,&back}};
    vec3_t a={-20,0,0},b={20,0,0},c={-30,0,0},inside={-4,0,0};
    assert(!avfx_environment_visible(&root,a,b));
    assert(!avfx_environment_visible(&root,b,a));
    assert(avfx_environment_visible(&root,a,c));
    assert(!avfx_environment_visible(&root,inside,inside));
    pa.normal[1]=pb.normal[1]=1; a[1]=c[1]=-20;b[1]=20;
    assert(!avfx_environment_visible(&root,a,b));
    assert(avfx_environment_visible(&root,a,c));
    return 0;}
'''
    for label,body,expected in [('visibility-green',visibility,0),
            ('visibility-red',visibility.replace('return !(((const mleaf_t *)node)->contents[0] & CONTENTS_SOLID);','return true;'),1)]:
        code=args.out/(label+'.c');exe=args.out/(label+'.exe');code.write_text(body,encoding='utf-8')
        result=subprocess.run([os.environ.get('CC', 'gcc'),'-std=gnu11','-O1',str(code),'-lm','-o',str(exe)],capture_output=True,text=True)
        assert result.returncode==0,result.stderr
        result=subprocess.run([str(exe)],capture_output=True)
        assert bool(result.returncode)==bool(expected),label
        print(label,'PASS' if not expected else 'mutation detected')
    assert source.index('R_SaveSkyBoxScope(')<source.index('GL_DrawWorldReflected(')<source.index('R_RestoreSkyBoxScope(')
    sky=(ROOT/'src/refresh/sky.c').read_text(encoding='utf-8')
    header=(ROOT/'src/refresh/gl.h').read_text(encoding='utf-8')
    end=header.index('} glSkyScope_t;')+len('} glSkyScope_t;')
    start=header.rfind('typedef struct {',0,end)
    skycode='#include <string.h>\n#include <assert.h>\ntypedef float vec3_t[3];\n'+header[start:end]
    skycode+='\nstatic float skymins[2][6],skymaxs[2][6];static vec3_t skymatrix[3];static int skyfaces;\n'
    for name in ('R_SaveSkyBoxScope','R_RestoreSkyBoxScope'):
        at=sky.index(name+'(');begin=sky.rfind('\n',0,at)+1
        skycode+=sky[begin:sky.index('{',at)]+block(sky,at)+'\n'
    skycode+='''int main(void){glSkyScope_t a={0},b={0};
    memset(skymins,3,sizeof(skymins));memset(skymaxs,4,sizeof(skymaxs));memset(skymatrix,5,sizeof(skymatrix));skyfaces=37;
    R_SaveSkyBoxScope(&a);memset(skymins,0,sizeof(skymins));memset(skymaxs,0,sizeof(skymaxs));memset(skymatrix,0,sizeof(skymatrix));skyfaces=0;
    R_RestoreSkyBoxScope(&a);R_SaveSkyBoxScope(&b);assert(!memcmp(&a,&b,sizeof(a)));return 0;}'''
    for label,body,expected in [('sky-green',skycode,0),('sky-red',skycode.replace('skyfaces = scope->faces;','skyfaces = 0;'),1)]:
        code=args.out/(label+'.c');exe=args.out/(label+'.exe');code.write_text(body,encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'gcc'),'-std=gnu11','-O1',str(code),'-lm','-o',str(exe)],check=True,capture_output=True)
        result=subprocess.run([str(exe)],capture_output=True)
        assert bool(result.returncode)==bool(expected),label
        print(label,'PASS' if not expected else 'mutation detected')
    for label,body,expected in [('green',source,0),
        ('red-partial',source.replace('if (++avfx_env.face == 6)','if (++avfx_env.face == 1)'),1),
        ('red-feedback',source.replace('&& !glr.avfx_environment_capture',''),1),
        ('red-integer-fade',source.replace('Q_clipf((glr.fd.time-p->published)', 'Q_clip((glr.fd.time-p->published)'),1),
        ('red-reupload',source.replace('const float valid =','gls.u_block_dirty = true; const float valid ='),1),
        ('red-retry',source.replace('if (avfx_env.failed) return;',''),1)]:
        code=args.out/(label+'.c');exe=args.out/(label+'.exe')
        code.write_text(fixture(body),encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'gcc'),'-std=gnu11','-O1',str(code),'-lm','-o',str(exe)],check=True,capture_output=True)
        result=subprocess.run([str(exe)],capture_output=True,text=True)
        assert bool(result.returncode)==bool(expected),(label,result.stdout,result.stderr)
        print(label,'PASS' if not expected else 'mutation detected')
    print('Capture driver/state correctness additionally requires WGL and EGL runtime logs.')
    return 0


if __name__=='__main__':sys.exit(main())
