"""Exercise actual draw-local bloom ownership and postprocess texture allocation."""
import argparse
import shutil
import subprocess
from pathlib import Path
from check_player_parts_highlight import function

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--red', action='store_true',
                    help='route every glow-mapped overlay to the bucket (pre-fix); must fail')
    args = ap.parse_args()
    mesh = (ROOT / 'src/refresh/mesh.c').read_text('utf-8')
    main_c = (ROOT / 'src/refresh/main.c').read_text('utf-8')
    texture = (ROOT / 'src/refresh/texture.c').read_text('utf-8')
    gl_h = (ROOT / 'src/refresh/gl.h').read_text('utf-8')
    draw = function(mesh, 'draw_alias_mesh')
    a = draw.index('    const bool vis_bloom_overlay')
    setup = draw[a:draw.index('    uniform_mesh_color(', a)]
    a = draw.index('    Vector4Copy(saved_vis_bloom, gls.u_block.vis_bloom);')
    restore = draw[a:draw.index('    /* Cel-shading', a)]
    # Real upload must follow setup, and no new per-overlay geometry pass.
    assert draw.index(setup) < draw.index('    GL_LoadUniforms();', draw.index(setup)) < draw.index('    qglDrawElements(GL_TRIANGLES')
    bucket = function(main_c, 'vis_draw_bucket')
    a = bucket.index('    vec4_t saved_vis_bloom;')
    bucket_setup = bucket[a:bucket.index('    /* Camera VP', a)]
    a = bucket.index('    Vector4Copy(saved_vis_bloom, gls.u_block.vis_bloom);')
    bucket_restore = bucket[a:bucket.index('    r_vis_overlay_instanced_calls++;', a)]
    # Identity and equality must BOTH segregate unequal gains in a draw bucket.
    assert 'bloom_gain' in function(main_c, 'vis_bucket_compare')
    assert 'bloom_gain' in function(main_c, 'vis_bucket_keys_equal')
    assert 'ent.vis_bloom_gain   = ov->bloom_gain;' in function(main_c, 'GL_DrawVisOverlay_Single')
    # gl_modulate_group_* on the skin glow map (Codex R1, 2026-10-31): a bucket
    # shares one u_intensity2, so the routing sends non-neutral glow-mapped
    # overlays to the ordinary single path, judged by the skins the bucket binds.
    render = function(main_c, 'GL_RenderVisOverlays')
    route = render[render.index('        bool legacy_only ='):render.index('        if (legacy_only) {')]
    assert 'vis_glow_needs_group_scale(ov,' in route
    assert 'vis_resolve_tint_skin(ov, model)->texnum2' in route and 'R_SHELLTEXTURE->texnum2' in route
    assert 'if (skin->texnum2)\n        state |= GLS_GLOWMAP_ENABLE;' in bucket
    assert 'r->bloom_gain  = ov->bloom_gain * GL_ModelGroupFactor(ov->model_group);' in render
    assert 'ent.model_group    = ov->model_group;' in function(main_c, 'GL_DrawVisOverlay_Single')
    glow_route = function(main_c, 'vis_glow_needs_group_scale')
    if args.red:
        neutral = 'return glowmap && GL_ModelGroupFactor(ov->model_group) != 1.0f;'
        assert neutral in glow_route
        glow_route = glow_route.replace(neutral, '(void)ov; (void)glowmap; return false;')
    code = r'''
#include "shared/shared.h"
#include "refresh/refresh.h"
typedef int GLint;
enum { GL_TEXTURE_2D, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, GL_UNSIGNED_BYTE,
       GL_NEAREST, GL_LINEAR, GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER,
       GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE };
static struct { bool hdr_scene_incomplete,hdr_rgba16f_renderable,hdr_half_float_linear; } gl_config;
static bool hdr_requested;
static bool GL_HDRSceneActive(void){return hdr_requested && !gl_config.hdr_scene_incomplete;}
static int format, filter;
static void qglTexImage2D(int target,int level,int internal,int w,int h,int border,int fmt,int type,const void *data){format=internal;}
static void qglTexParameteri(int target,int name,int value){if(name==GL_TEXTURE_MIN_FILTER)filter=value;}
static struct {struct {vec4_t vis_bloom;float intensity2;} u_block;bool u_block_dirty;} gls;
static struct {float model_group_factor[MODEL_GROUP_COUNT];} gl_static;
static struct {const entity_t *ent;} glr;
static int checks,failures;
#define CHECK(x) do{checks++;if(!(x)){failures++;fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x);}}while(0)
'''
    code += function(texture, 'GL_PostProcFloatActive') + '\n'
    code += function(texture, 'GL_InitPostProcTexture') + '\n'
    code += function(mesh, 'fullbright_held_weapon') + '\n'
    code += function(mesh, 'q2prox_part_tint_force_white_') + '\n'
    code += function(mesh, 'player_skin_tint') + '\n'
    code += function(mesh, 'player_highlight_material') + '\n'
    # gl_modulate_group_* (2026-10-31): the same draw-local block scales the
    # highlight bloom gain and the glow-map intensity by the owner's factor
    code += function(gl_h, 'GL_ModelGroupFactor') + '\n'
    code += function(mesh, 'model_group_factor') + '\n'
    code += function(mesh, 'group_draw_scales') + '\n'
    code += 'static void alias_probe(const entity_t *ent){glr.ent=ent;gls.u_block.intensity2=0.75f;\n' + setup
    code += r'''
const float gf = GL_ModelGroupFactor(ent->model_group);
CHECK(gls.u_block.vis_bloom[0] == ((ent->flags&(RF_VIS_SHELL|RF_VIS_TINT|RF_VIS_PART_TINT))?1:0));
CHECK(gls.u_block.vis_bloom[1] == (vis_bloom_overlay?max(ent->vis_bloom_gain,0)*gf:0));
CHECK(gls.u_block.intensity2 == 0.75f*(gls.u_block.vis_bloom[3]>0.5f?1.0f:gf));
CHECK(gls.u_block.vis_bloom[3] == ((ent->flags&RF_VIS_PART_TINT)?-1.0f:(ent->bloom_category==BLOOM_PLAYERS && (ent->flags&RF_VIS_TINT) && !(ent->flags&RF_VIS_SHELL))));
CHECK(gls.u_block_dirty);
'''
    code += restore + 'CHECK(gls.u_block.vis_bloom[0]==0 && gls.u_block.vis_bloom[1]==0 && gls.u_block.intensity2==0.75f);}\n'
    code += 'static void bucket_probe(float gain){struct {float bloom_gain;} value={gain};const void *unused=NULL;(void)unused;const typeof(value) *first=&value;\n' + bucket_setup
    code += 'CHECK(gls.u_block.vis_bloom[0]==1 && gls.u_block.vis_bloom[1]==max(gain,0));\n'
    code += bucket_restore + 'CHECK(gls.u_block.vis_bloom[0]==0 && gls.u_block.vis_bloom[1]==0);}\n'
    # Glow probes keep the frame's u_intensity2 from the previous draw, so the
    # restore of one draw is what the following draw starts from.
    code += 'static float alias_glow(const entity_t *ent){glr.ent=ent;\n' + setup
    code += 'const float got=gls.u_block.intensity2;\n' + restore
    code += 'CHECK(gls.u_block.vis_bloom[0]==0 && gls.u_block.vis_bloom[1]==0 && gls.u_block.intensity2==0.75f);return got;}\n'
    code += 'static float bucket_glow(float gain){struct {float bloom_gain;} value={gain};const typeof(value) *first=&value;\n' + bucket_setup
    code += 'const float got=gls.u_block.intensity2;CHECK(gls.u_block.vis_bloom[1]==max(gain,0));\n' + bucket_restore
    code += 'CHECK(gls.u_block.vis_bloom[0]==0 && gls.u_block.vis_bloom[1]==0 && gls.u_block.intensity2==0.75f);return got;}\n'
    code += glow_route + '\n'
    code += r'''
static int glow_single,glow_bucketed,glow_zero_gain_mixed;
/* One highlighted item as GL_RenderVisOverlays routes it; the glow-map
 * intensity of its draws (single: both passes of the RF_VIS_COMBINED
 * entity; bucket: the record gain carries the factor). */
static float routed_glow(model_group_t group,float gain,bool glowmap){
 const r_vis_overlay_t ov={.model_group=group,.bloom_gain=gain,.bloom_category=BLOOM_MODELS};
 if(vis_glow_needs_group_scale(&ov,glowmap)){
  entity_t shell={.flags=RF_TRANSLUCENT|RF_VIS_SHELL,.model_group=group,.vis_bloom_gain=gain,.bloom_category=BLOOM_MODELS};
  entity_t tint=shell;tint.flags=RF_TRANSLUCENT|RF_VIS_TINT;
  const float a=alias_glow(&shell),b=alias_glow(&tint);
  CHECK(a==b);glow_single+=glowmap;return a;
 }
 glow_bucketed+=glowmap;
 return bucket_glow(ov.bloom_gain*GL_ModelGroupFactor(ov.model_group));
}
int main(void){
 entity_t held={.flags=RF_TRANSLUCENT|RF_VIS_TINT,.bloom_category=BLOOM_PLAYER_WEAPON};
 CHECK(player_highlight_material(&held)==0 && !q2prox_part_tint_force_white_(&held));
 held.vis_part_bits=1;
 CHECK(player_highlight_material(&held)==-1 && q2prox_part_tint_force_white_(&held));
 held.bloom_category=BLOOM_MODELS;
 CHECK(player_highlight_material(&held)==0 && !q2prox_part_tint_force_white_(&held));
 held.bloom_category=BLOOM_PLAYER_WEAPON;
 held.flags=RF_TRANSLUCENT|RF_VIS_TINT|RF_VIS_SHELL;
 CHECK(player_highlight_material(&held)==0 && !q2prox_part_tint_force_white_(&held));
 held.flags=RF_TRANSLUCENT;
 CHECK(player_highlight_material(&held)==0 && !q2prox_part_tint_force_white_(&held));
 gl_static.model_group_factor[MODEL_GROUP_PLAYER_CORPSES]=0.5f;
 uint64_t flags[]={0,RF_VIS_SHELL,RF_VIS_TINT,RF_VIS_PART_TINT,RF_SHELL_RED,RF_AVFX_FORCE_BLOOM,RF_VIS_TINT|RF_VIS_SHELL,RF_VIS_TINT|RF_VIS_PART_TINT};
 for(int n=0;n<q_countof(flags);n++)for(int j=0;j<3;j++)for(int player=0;player<2;player++){
  entity_t e={.flags=flags[n],.vis_bloom_gain=j*.5f,.alpha=0,.bloom_category=player?BLOOM_PLAYERS:BLOOM_MODELS};alias_probe(&e);bucket_probe(j*.5f);
  e.model_group=MODEL_GROUP_PLAYER_CORPSES;alias_probe(&e);
 }
 /* Codex R1: glow-mapped items at 0/0.5/1/2 in two groups at once, with
  * zero and non-zero bloom gain, in draw order (no reset between draws). */
 const float factors[]={0,0.5f,1,2};
 gls.u_block.intensity2=0.75f;
 for(int a=0;a<4;a++)for(int b=0;b<4;b++)for(int j=0;j<3;j++)for(int glow=0;glow<2;glow++){
  gl_static.model_group_factor[MODEL_GROUP_WEAPONS]=factors[a];
  gl_static.model_group_factor[MODEL_GROUP_ARMOR]=factors[b];
  const float gw=routed_glow(MODEL_GROUP_WEAPONS,j*.5f,glow);
  const float ga=routed_glow(MODEL_GROUP_ARMOR,j*.5f,glow);
  if(glow){
   CHECK(gw==0.75f*factors[a]);
   CHECK(ga==0.75f*factors[b]);
   glow_zero_gain_mixed+=(j==0&&a!=b);
  }
 }
 /* The neutral factor keeps glow-mapped items in the bucket. */
 CHECK(glow_bucketed==2*4*3);
 CHECK(glow_single==4*4*3*2-glow_bucketed);
 CHECK(glow_zero_gain_mixed==12);
 printf("Group glow routing: %d single, %d bucketed, %d zero-gain mixed-factor pairs\n",glow_single,glow_bucketed,glow_zero_gain_mixed);
 for(int hdr=0;hdr<2;hdr++)for(int support=0;support<2;support++)for(int linear=0;linear<2;linear++)for(int failed=0;failed<2;failed++)for(int want=0;want<2;want++){
  hdr_requested=hdr;gl_config.hdr_rgba16f_renderable=support;gl_config.hdr_half_float_linear=linear;gl_config.hdr_scene_incomplete=failed;
  GL_InitPostProcTexture(64,64,want);
  bool fp=want&&!failed&&(hdr||(support&&linear));
  CHECK(format==(fp?GL_RGBA16F:GL_RGBA));
  CHECK(filter==((fp&&!linear)?GL_NEAREST:GL_LINEAR));
 }
 printf("Visibility bloom pipeline: %d checks, %d failures\n",checks,failures);return failures?1:0;
}
'''
    args.out.mkdir(parents=True, exist_ok=True)
    c, exe = args.out / 'pipeline.c', args.out / 'pipeline.exe'
    c.write_text(code, encoding='utf-8')
    subprocess.run([shutil.which('gcc'), '-std=gnu11', '-DUSE_CLIENT=1', '-DUSE_LITTLE_ENDIAN=1', '-I', str(ROOT / 'inc'), str(c), '-o', str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    (args.out / 'result.txt').write_text(result.stdout + result.stderr, encoding='utf-8')
    print(result.stdout + result.stderr)
    if args.red:
        caught = result.returncode != 0 and 'FAIL' in result.stdout + result.stderr
        print('RED (glow routing removed):', 'caught' if caught else 'NOT caught')
        return 0 if caught else 1
    return result.returncode


if __name__ == '__main__':
    raise SystemExit(main())
