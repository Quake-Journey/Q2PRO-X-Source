#!/usr/bin/env python3
"""Execute the production scene-order/capture C with numerical framebuffer doubles.

No renderer rewrite: extract the contiguous WORLD -> BSP -> snapshot portion
from GL_DrawSceneContent, plus the complete production capture and opaque-water
preparation functions. GL draw doubles mark colour/depth with a moving brush.
This checks content and timing, not artistic output or a GL-driver simulation.
"""
import argparse
from pathlib import Path
import subprocess
from check_avfx_static_snapshot_order_contract import strip_comments, function_body

ROOT = Path(__file__).resolve().parents[1]


def generate(src):
    src = strip_comments(src)
    body = function_body(src, r'\bstatic\s+void\s+GL_DrawSceneContent\s*\(\s*void\s*\)')
    gate = 'if (!(glr.fd.rdflags & RDF_NOWORLDMODEL) && gl_drawworld->integer)'
    world = body.index('GL_DrawWorld();')
    begin = body.rfind(gate, 0, world)
    end = body.index(gate, world)
    order = body[begin:end]
    capture = function_body(src, r'\bvoid\s+R_AvfxCaptureReflectIfNeeded\s*\(\s*void\s*\)')
    prep = function_body(src, r'\bvoid\s+R_AvfxPrepWaterReflectForOpaque\s*\(\s*void\s*\)')
    assert begin >= 0 and 'GL_DrawEntities(glr.ents.bmodels)' in order
    return r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned GLenum;
typedef float mat4_t[16];
enum { GL_READ_FRAMEBUFFER=1, GL_DRAW_FRAMEBUFFER, GL_FRAMEBUFFER,
 GL_COLOR_ATTACHMENT0, GL_COLOR_BUFFER_BIT, GL_NEAREST,
 TMU_AVFX_REFLECT_COLOR, TMU_AVFX_REFLECT_DEPTH,
 TEXNUM_PP_REFLECT_COLOR, TEXNUM_PP_REFLECT_DEPTH,
 GPUT_WORLD, GPUT_REFLECT_CAPTURE, RDF_NOWORLDMODEL=1024 };
enum { FBO_SCENE=1, FBO_DEPTH_READ, FBO_REFLECT_COLOR, FBO_REFLECT_DEPTH };
static struct {
 void *ent;
 struct {int rdflags;} fd;
 struct {int bmodels;} ents;
 bool avfx_reflect_snapshot_valid, avfx_reflect_snapshot_color_captured;
 bool avfx_scene_reflect_alive, avfx_puddle_screen_body_alive;
 bool framebuffer_bound, avfx_reflect_captured_this_frame;
 int scene_width, scene_height;
} glr;
static struct {struct {mat4_t m_avfx_reflect_vp, m_vp; float avfx_scene_reflect[4];} u_block;} gls;
static struct {int integer;} draw_world={1}, *gl_drawworld=&draw_world;
static mat4_t s_avfx_reflect_snapshot_vp;
static bool s_avfx_reflect_snapshot_have;
static uint64_t _stage_t0, r_avfx_prof_capture_us;
static unsigned s_frame_rf_world_us_pending, s_frame_rf_entities_us_pending;
static float fb[5], frame;
static unsigned read_fbo, draw_fbo, blits, world_draws, brush_draws;
static int failed, checks;
static uint64_t Sys_Microseconds(void) { return 0; }
static void GL_GpuTimerBegin(int t) {(void)t;}
static void GL_GpuTimerEnd(void) {}
static void GL_LoadUniforms(void) {}
/* The environment owns a separate target and restores the forward state;
 * its actual lifetime is executed by check_avfx_metal_environment.py. */
static void R_AvfxEnvironment_Update(void) {}
static void GL_ForceTexture(int u,int t) {(void)u;(void)t;}
static bool CL_AVFX_WaterSceneReflectWanted(void) {return true;}
static void GL_BindFramebufferTracked(unsigned target, unsigned fbo) {
 if(target!=GL_DRAW_FRAMEBUFFER) read_fbo=fbo;
 if(target!=GL_READ_FRAMEBUFFER) draw_fbo=fbo;
}
static void read_buffer(unsigned a) {(void)a;}
static void draw_buffers(int n,const GLenum *a) {(void)n;(void)a;}
static void blit(int a,int b,int c,int d,int e,int f,int g,int h,unsigned mask,unsigned filter) {
 fb[draw_fbo]=fb[read_fbo]; ++blits;
}
static void (*qglReadBuffer)(unsigned)=read_buffer;
static void (*qglDrawBuffers)(int,const GLenum*)=draw_buffers;
static void (*qglBlitFramebuffer)(int,int,int,int,int,int,int,int,unsigned,unsigned)=blit;
static void GL_DrawWorld(void) {fb[FBO_SCENE]=10; fb[FBO_DEPTH_READ]=100; ++world_draws;}
static void GL_ClassifyEntities(void) {glr.ents.bmodels=1;}
static int gl_world;
/* This original loop tests colour/depth ordering. The companion camera
 * regression replaces these doubles with the actual entity/GLSL functions. */
static void GL_SetEntityAxis(void) {}
static void GL_RotateForEntity(void) {}
static void GL_DrawEntities(int list) {
 if(list!=1) {puts("FAIL unexpected non-BSP entity capture"); ++failed;}
 if(glr.fd.rdflags & RDF_NOWORLDMODEL) return;
 fb[FBO_SCENE]=20+frame; fb[FBO_DEPTH_READ]=200+frame; ++brush_draws;
}
static void check(bool ok,const char *what) {
 ++checks; if(!ok) {++failed; printf("FAIL frame=%.0f %s\n",frame,what);}
}
void R_AvfxCaptureReflectIfNeeded(void)
''' + capture + '\nvoid R_AvfxPrepWaterReflectForOpaque(void)\n' + prep + '\nstatic void scene(void) {\n' + order + r'''
}
int main(void) {
 glr.framebuffer_bound=true; glr.scene_width=glr.scene_height=1;
 glr.avfx_scene_reflect_alive=true;
 for(int i=1;i<=3;i++) {
  frame=(float)i;
  gls.u_block.m_vp[0]=frame*10;
  R_AvfxPrepWaterReflectForOpaque();
  if(i>1) {
   check(fb[FBO_REFLECT_COLOR]==20+frame-1,"opaque water missing previous-frame BSP colour");
   check(fb[FBO_REFLECT_DEPTH]==200+frame-1,"opaque water missing previous-frame BSP depth");
   check(gls.u_block.m_avfx_reflect_vp[0]==(frame-1)*10,"opaque water previous VP mismatch");
  }
  scene();
  check(fb[FBO_REFLECT_COLOR]==20+frame,"mirror/alpha-water/puddle snapshot missing current BSP colour");
  check(fb[FBO_REFLECT_DEPTH]==200+frame,"mirror/alpha-water/puddle snapshot missing current BSP depth");
  check(gls.u_block.m_avfx_reflect_vp[0]==frame*10,"current capture VP mismatch");
  check(glr.avfx_reflect_snapshot_valid,"snapshot not valid");
 }
 check(world_draws==3 && brush_draws==3 && blits==6,"extra scene draw or capture introduced");
 glr.avfx_scene_reflect_alive=false;
 glr.avfx_puddle_screen_body_alive=true;
 frame=4; scene();
 check(fb[FBO_REFLECT_DEPTH]==204,"depth-only receiver missing BSP depth");
 check(blits==7 && !glr.avfx_reflect_snapshot_color_captured,"depth-only gate copied colour");
 glr.avfx_puddle_screen_body_alive=false;
 scene(); check(blits==7,"disabled reflection still blits");
 glr.avfx_scene_reflect_alive=true; glr.fd.rdflags=RDF_NOWORLDMODEL;
 scene(); check(blits==7,"menu preview polluted snapshot");
 printf("Mover snapshot production-C: %d checks, %d failures\n",checks,failed);
 return failed?1:0;
}
'''


def main():
    p=argparse.ArgumentParser()
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--revision')
    args=p.parse_args()
    if args.revision:
        src=subprocess.run(['git','show',args.revision+':src/refresh/main.c'],cwd=ROOT,
                           check=True,capture_output=True,text=True,encoding='utf-8').stdout
    else:
        src=(ROOT/'src/refresh/main.c').read_text(encoding='utf-8')
    args.out.mkdir(parents=True,exist_ok=True)
    c=args.out/'mover-snapshot.c'; exe=args.out/'mover-snapshot.exe'
    c.write_text(generate(src),encoding='utf-8')
    subprocess.run(['gcc','-std=c11','-O0',str(c),'-o',str(exe)],check=True)
    return subprocess.run([str(exe)]).returncode

if __name__=='__main__':
    raise SystemExit(main())
