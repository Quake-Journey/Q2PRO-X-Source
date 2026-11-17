#!/usr/bin/env python3
"""Execute the reflected inline-BSP owner with adversarial draw/state doubles.
No screenshot and no alias-model proxy: same entity origin/angles reach the
production BSP draw; temporary collectors/model drawframe/UBO must not leak.
"""
import argparse
from pathlib import Path
import subprocess
from check_avfx_static_snapshot_order_contract import strip_comments, function_body
ROOT=Path(__file__).resolve().parents[1]

def main():
    p=argparse.ArgumentParser(); p.add_argument('--out',type=Path,required=True); a=p.parse_args()
    src=strip_comments((ROOT/'src/refresh/world.c').read_text(encoding='utf-8'))
    body=function_body(src,r'\bvoid\s+GL_DrawBspModelsReflected\s*\(\s*void\s*\)')
    if body is None:
        print('FAIL: planar mirror scene has no inline-BSP replay owner'); return 1
    mirror=strip_comments((ROOT/'src/refresh/avfx_mirror_surfaces.c').read_text(encoding='utf-8'))
    cap=function_body(mirror,r'\bstatic\s+void\s+ms_capture_plane_\s*\(')
    assert cap.count('GL_DrawBspModelsReflected();')==1
    assert cap.index('GL_DrawWorldReflected(')<cap.index('GL_DrawBspModelsReflected();')<cap.index('glr.avfx_mirror_model_layer = true;')
    assert cap.index('VectorCopy(reflected_vieworg, glr.fd.vieworg);')<cap.index('GL_DrawBspModelsReflected();')
    assert cap.index('qglFrontFace(GL_CCW);')<cap.index('GL_DrawBspModelsReflected();')
    code=r'''
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
typedef float vec3_t[3], mat4_t[16];
typedef struct entity_s {unsigned model; vec3_t origin,angles; struct entity_s *next;} entity_t;
typedef struct {int drawframe;} mmodel_t;
typedef struct {int nummodels; mmodel_t *models;} bsp_t;
typedef struct {float data[64];} glUniformBlock_t;
static struct {
 entity_t *ent; struct {entity_t *bmodels;} ents;
 vec3_t entaxis[3]; bool entrotated; float entscale,entcullscale;
 mat4_t entmatrix,viewmatrix; bool avfx_water_depth_alpha_queued;
 unsigned avfx_bmodels_reflected, avfx_bmodels_reflected_total;
} glr;
static struct {glUniformBlock_t u_block; bool u_block_dirty;} gls;
static struct {struct {bsp_t *cache;} world;} gl_static;
#define BIT(n) (1u<<(n))
static int alpha=17,water=19,saved_alpha,draws,failures,checks,vao;
static void check(bool ok,const char *why) {checks++; if(!ok){failures++;printf("FAIL %s\n",why);}}
static void GL_PushAlphaFaceScope(void) {saved_alpha=alpha;alpha=0;}
static void GL_PopAlphaFaceScope(void) {alpha=saved_alpha;}
static int R_AvfxWaterReflectPushScope(void) {int v=water;water=0;return v;}
static void R_AvfxWaterReflectPopScope(int v) {water=v;}
static void GL_RestoreEngineVertexArrays(void) {vao=1;}
static void GL_ForceMatrix(const float *m) {(void)m;}
static void GL_LoadUniforms(void) {}
static void GL_SetEntityAxis(void) {
 glr.entaxis[0][0]=glr.ent->angles[2];glr.entrotated=true;
 glr.entscale=3;glr.entcullscale=4;
}
static void GL_DrawBspModel(mmodel_t *m) {
 check(vao==1,"engine VAO not restored");
 check(glr.ent->origin[0]==100+draws,"entity translation was replaced");
 check(glr.entaxis[0][0]==45+draws,"entity rotation not prepared");
 check(glr.viewmatrix[0]==-1,"reflected camera lost");
 ++draws; m->drawframe=99; alpha=88;water=77;
 glr.avfx_water_depth_alpha_queued=true;
 memset(glr.entmatrix,2,sizeof(glr.entmatrix));memset(&gls.u_block,1,sizeof(gls.u_block));
}
void GL_DrawBspModelsReflected(void)
''' + body + r'''
int main(void) {
 entity_t e[4]={{~1u,{100,0,0},{0,0,45},&e[1]},
 {~2u,{101,0,0},{0,0,46},&e[2]}, {~0u,{0},{0},&e[3]}, {~5u,{0},{0},NULL}};
 mmodel_t models[3]={{11},{12},{13}};bsp_t bsp={3,models};
 glr.ent=&e[3];glr.ents.bmodels=e;glr.viewmatrix[0]=-1;
 glr.entscale=5;glr.entcullscale=6;glr.entaxis[0][0]=7;
 glr.entmatrix[0]=8; gls.u_block.data[0]=9;gl_static.world.cache=&bsp;
 GL_DrawBspModelsReflected();
 check(draws==2,"valid BSP entities not replayed exactly once");
 check(models[0].drawframe==11 && models[1].drawframe==12 && models[2].drawframe==13,"forward model drawframe clobbered");
 check(alpha==17 && water==19 && !glr.avfx_water_depth_alpha_queued,"forward alpha/water collectors clobbered");
 check(glr.ent==&e[3] && glr.entscale==5 && glr.entcullscale==6 && !glr.entrotated && glr.entaxis[0][0]==7,"entity scope leaked");
 check(glr.entmatrix[0]==8 && gls.u_block.data[0]==9,"matrix/UBO scope leaked");
 check(glr.avfx_bmodels_reflected==2 && glr.avfx_bmodels_reflected_total==2,"BSP replay accounting wrong");
 glr.ents.bmodels=NULL; GL_DrawBspModelsReflected(); check(draws==2,"empty entity list drew content");
 glr.ents.bmodels=e;gl_static.world.cache=NULL;GL_DrawBspModelsReflected();check(draws==2,"no-world replay drew content");
 printf("Mover planar production-C: %d checks, %d failures\n",checks,failures);
 return failures?1:0;
}
'''
    a.out.mkdir(parents=True,exist_ok=True); c=a.out/'mover-planar.c'; exe=a.out/'mover-planar.exe'
    c.write_text(code,encoding='utf-8')
    subprocess.run(['gcc','-std=c11','-O0',str(c),'-o',str(exe)],check=True)
    return subprocess.run([str(exe)]).returncode
if __name__=='__main__': raise SystemExit(main())
