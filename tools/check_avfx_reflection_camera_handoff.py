#!/usr/bin/env python3
"""Production scene handoff + actual entity/GLSL matrix functions, no GPU imitation.

Extends the mover colour/depth loop with the missing load-bearing transform:
a translated/rotated BSP leaves P*V*M in the live UBO. Reflection consumers use
WORLD-space points, so their snapshot and receiver matrix must be P*V, not P*V*M.
"""
import argparse
from pathlib import Path
import os
import subprocess
from check_avfx_mover_snapshot import generate, ROOT
from check_avfx_static_snapshot_order_contract import strip_comments, function_body


def body(source, signature):
    value = function_body(strip_comments(source), signature)
    if value is None:
        raise AssertionError('Missing production function: ' + signature)
    return value


def camera_code(src):
    code = generate(src)
    code = code.replace(' void *ent;', '')
    code = code.replace('static int gl_world;', '')
    code = code.replace('static void GL_SetEntityAxis(void) {}', '')
    code = code.replace('static void GL_RotateForEntity(void) {}', '')
    header = (ROOT/'src/refresh/gl.h').read_text(encoding='utf-8')
    shader = (ROOT/'src/refresh/shader.c').read_text(encoding='utf-8')
    code = code.replace('typedef unsigned GLenum;', '''typedef unsigned GLenum;
typedef float GLfloat, vec3_t[3];
typedef struct {unsigned model; vec3_t origin;} entity_t;
static entity_t gl_world, brush;
static struct {bool use_cubemaps, use_bmodel_skies;} gl_static;
#define BIT(n) (1u<<(n))
#define Q_assert(x) ((void)0)
enum {GL_MODELVIEW=200,GL_PROJECTION};''')
    code = code.replace('struct {int bmodels;} ents;', '''struct {int bmodels;} ents;
 entity_t *ent; vec3_t entaxis[3]; mat4_t viewmatrix,entmatrix,skymatrix[2];''')
    code = code.replace('struct {mat4_t m_avfx_reflect_vp, m_vp;',
                        'bool u_block_dirty; const float *currentmatrix; mat4_t view_matrix,proj_matrix; struct {mat4_t m_model,m_sky[2],m_avfx_reflect_vp, m_vp;')
    functions = '\nvoid GL_MultMatrix(GLfloat *restrict p, const GLfloat *restrict a, const GLfloat *restrict b)\n' + body(src,r'\bvoid\s+GL_MultMatrix\s*\(')
    functions += '\nstatic void shader_load_matrix(GLenum mode,const GLfloat *matrix)\n' + body(shader,r'\bstatic\s+void\s+shader_load_matrix\s*\(')
    functions += '''
static struct {void (*load_matrix)(GLenum,const GLfloat*);} backend={shader_load_matrix},*gl_backend=&backend;
'''
    functions += '\nstatic inline void GL_ForceMatrix(const GLfloat *matrix)\n' + body(header,r'\bstatic\s+inline\s+void\s+GL_ForceMatrix\s*\(')
    functions += '\nstatic inline void GL_LoadMatrix(const GLfloat *matrix)\n' + body(header,r'\bstatic\s+inline\s+void\s+GL_LoadMatrix\s*\(')
    functions += '\nvoid GL_RotationMatrix(GLfloat *matrix)\n' + body(src,r'\bvoid\s+GL_RotationMatrix\s*\(')
    functions += '\nvoid GL_RotateForEntity(void)\n' + body(src,r'\bvoid\s+GL_RotateForEntity\s*\(')
    functions += '''
static void GL_SetEntityAxis(void) {
 memset(glr.entaxis,0,sizeof(glr.entaxis));
 glr.entaxis[0][0]=glr.entaxis[1][1]=glr.entaxis[2][2]=1;
}
'''
    code=code.replace('static void GL_DrawWorld(void)',functions+'\nstatic void GL_DrawWorld(void)')
    code=code.replace('fb[FBO_SCENE]=10;', 'glr.ent=&gl_world; GL_LoadMatrix(glr.viewmatrix); fb[FBO_SCENE]=10;')
    code=code.replace('fb[FBO_SCENE]=20+frame;', '''
 glr.ent=&brush; brush.model=BIT(31); brush.origin[0]=frame*50;
 GL_SetEntityAxis();
 /* A moving BSP rotated 90 degrees, using actual production matrix code. */
 glr.entaxis[0][0]=0; glr.entaxis[0][1]=1;
 glr.entaxis[1][0]=-1; glr.entaxis[1][1]=0;
 GL_RotateForEntity();
 fb[FBO_SCENE]=20+frame;''')
    code=code.replace('glr.framebuffer_bound=true;', '''
 for(int k=0;k<4;k++) {gls.proj_matrix[k*5]=1;glr.viewmatrix[k*5]=1;}
 glr.framebuffer_bound=true;''')
    code=code.replace('gls.u_block.m_vp[0]=frame*10;', 'glr.viewmatrix[0]=frame*10; GL_ForceMatrix(glr.viewmatrix);')
    code=code.replace('check(glr.avfx_reflect_snapshot_valid,"snapshot not valid");', '''
 check(glr.avfx_reflect_snapshot_valid,"snapshot not valid");
 check(gls.u_block.m_vp[0]==frame*10 && gls.u_block.m_vp[12]==0,
       "mirror receiver projection inherited BSP model transform");
 check(gls.u_block.m_avfx_reflect_vp[12]==0,
       "mirror/alpha-water/puddle snapshot UV inherited BSP translation");
 check(glr.ent==&gl_world,"world-space downstream pass still owns brush entity");
''')
    code=code.replace('"opaque water previous VP mismatch");', '''"opaque water previous VP mismatch");
   check(gls.u_block.m_avfx_reflect_vp[12]==0,"opaque water previous snapshot inherited brush translation");''')
    return code.replace('Mover snapshot production-C:', 'Reflection camera production-C:')


def quality_code():
    src=(ROOT/'src/client/avfx.c').read_text(encoding='utf-8')
    mirror=(ROOT/'src/refresh/avfx_mirror_surfaces.c').read_text(encoding='utf-8')
    start=src.rfind('typedef struct {',0,src.index('float instance_fraction;'))
    end=src.index('int CL_AVFX_WaterReflectQualityTier',start)
    code=r'''
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
typedef float vec3_t[3];
typedef struct {int quality_eff;} avfx_mirror_effective_t;
#define MS_SEL_MAX 512
#define max(a,b) ((a)>(b)?(a):(b))
#define Q_clip(x,a,b) ((x)<(a)?(a):((x)>(b)?(b):(x)))
#define Q_clipf Q_clip
#define VectorSubtract(a,b,c) do {for(int i=0;i<3;i++) (c)[i]=(a)[i]-(b)[i];} while(0)
#define VectorLength(v) sqrtf((v)[0]*(v)[0]+(v)[1]*(v)[1]+(v)[2]*(v)[2])
static struct {int integer;} quality, *cl_avfx_water_model_reflection_quality=&quality;
static struct {struct {vec3_t vieworg;} refdef;} cl;
static int checks,failures;
static void check(bool ok,const char *why) {checks++;if(!ok){failures++;printf("FAIL %s\n",why);}}
'''+src[start:end]
    # Read the real compiled storage bound, never invent an Extra limit.
    import re
    limit=re.search(r'#define\s+MS_SEL_MAX\s+(\d+)',mirror)
    assert limit
    code=code.replace('#define MS_SEL_MAX 512','#define MS_SEL_MAX '+limit[1])
    for signature,pattern,source in [
        ('static int ms_plane_budget_(const avfx_mirror_effective_t *e)',r'\bstatic\s+int\s+ms_plane_budget_\s*\(',mirror),
        ('int CL_AVFX_WaterReflectQualityTier(void)',r'\bint\s+CL_AVFX_WaterReflectQualityTier\s*\(',src),
        ('float CL_AVFX_GetWaterReflectQualityFactor(const vec3_t world_pos,bool sky_object)',r'\bfloat\s+CL_AVFX_GetWaterReflectQualityFactor\s*\(',src),
        ('int CL_AVFX_WaterReflectQualityInstanceLimit(int count)',r'\bint\s+CL_AVFX_WaterReflectQualityInstanceLimit\s*\(',src),
        ('int CL_AVFX_WaterReflectPlanetReceiverLimit(void)',r'\bint\s+CL_AVFX_WaterReflectPlanetReceiverLimit\s*\(',src),
    ]:
        code+='\n'+signature+'\n'+body(source,pattern)
    return code+r'''
int main(void) {
 const int caps[5]={0,1,8,16,MS_SEL_MAX}, receivers[5]={6,10,16,24,64};
 const int instances[5]={35,50,70,85,100};
 for(int q=0;q<5;q++) {
  quality.integer=q;avfx_mirror_effective_t e={q};
  check(ms_plane_budget_(&e)==caps[q],"mirror quality capture budget changed");
  check(CL_AVFX_WaterReflectPlanetReceiverLimit()==receivers[q],"water receiver quality budget changed");
  check(CL_AVFX_WaterReflectQualityInstanceLimit(100)==instances[q],"water population budget changed");
  check(CL_AVFX_WaterReflectQualityInstanceLimit(0)==0,"empty water population gained an instance");
 }
 for(int sky=0;sky<2;sky++) for(int d=0;d<=100000;d+=100) {
  vec3_t p={(float)d,0,0};float prev=0;
  for(int q=0;q<5;q++) {
   quality.integer=q;float f=CL_AVFX_GetWaterReflectQualityFactor(p,sky);
   check(f>=prev && f<=1 && isfinite(f),"quality increase lost model visibility");
   if(q==4)check(f==1,"Extra distance-culled an ordinary/sky model");
   prev=f;
  }
 }
 printf("Reflection quality production-C: %d checks, %d failures\n",checks,failures);
 return failures?1:0;
}
'''


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--out',type=Path,required=True)
    parser.add_argument('--revision')
    args=parser.parse_args()
    src=(subprocess.run(['git','show',args.revision+':src/refresh/main.c'],cwd=ROOT,
         check=True,capture_output=True,text=True,encoding='utf-8').stdout if args.revision
         else (ROOT/'src/refresh/main.c').read_text(encoding='utf-8'))
    args.out.mkdir(parents=True,exist_ok=True)
    c=args.out/'reflection-camera.c'; exe=args.out/'reflection-camera.exe'
    c.write_text(camera_code(src),encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'gcc'),'-std=c11','-O0',str(c),'-lm','-o',str(exe)],check=True)
    result=subprocess.run([str(exe)],capture_output=True,text=True)
    (args.out/'result.txt').write_text(result.stdout+result.stderr,encoding='utf-8')
    print(result.stdout,end='')
    if result.returncode: return result.returncode
    qc=args.out/'reflection-quality.c'; qe=args.out/'reflection-quality.exe'
    qc.write_text(quality_code(),encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'gcc'),'-std=c11','-O0',str(qc),'-lm','-o',str(qe)],check=True)
    qr=subprocess.run([str(qe)],capture_output=True,text=True)
    (args.out/'quality-result.txt').write_text(qr.stdout+qr.stderr,encoding='utf-8')
    print(qr.stdout,end='')
    return qr.returncode


if __name__=='__main__': raise SystemExit(main())
